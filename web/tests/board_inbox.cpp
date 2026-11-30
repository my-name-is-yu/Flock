#include "flock/conversation_intake.hpp"
#include "flock/conversations.hpp"
#include "flock/task_history.hpp"
#include "flock/task_intake.hpp"
#include "http_session_fixture.hpp"
#include "flock/tasks.hpp"
#include "flock/task_control.hpp"
#include "flock/task_target.hpp"
#include "flock/json.hpp"
#include "flock/person.hpp"
#include "flock/bot_access.hpp"
#include "flock/runtime.hpp"
#include "flock/store.hpp"
#include "flock/task.hpp"
#include "flock/task_interaction.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>
#include <string_view>

namespace flockv0::http_test {
void boardInboxEndpoints(const std::filesystem::path& path) {
    Store store(path);
    const Person owner{"owner", true};
    BotAccess access{store};
    access.setMember(owner, "release", "reviewer", true);
    access.setMember(owner, "release", "reader", true);
    const auto release = TaskIntake(store).submit({"release", "Draft notes", "local-env", "release"});
    TaskIntake(store).submit({"triage", "Private request", "linked env", "triage"});
    FixedModel model;
    FixedT3 t3;
    Runtime runtime(store, model, t3, {});
    tick(runtime, 3);
    t3.observations["thread-release"].kind = Observation::Kind::Question;
    t3.observations["thread-release"].question = scopeQuestion();
    tick(runtime, 2);
    const auto before = taskJson(Tasks(store).task(release));
    const auto history = TaskHistory(store).history(release);
    for (int i = 0; i < 40; ++i)
        ConversationIntake(store).receive(owner, {"release", "unused", "local-env", "release"}, "new-" + std::to_string(i),
                                          "Later message");
    auto cb = callbacks();
    cb.authenticate = [](std::string_view authorization) -> Person {
        if (authorization == "Bearer reviewer") return {"reviewer"};
        if (authorization == "Bearer reader") return {"reader"};
        return {};
    };
    cb.resolveIdentity = [](std::string_view person) -> std::optional<bool> {
        if (person == "reviewer" || person == "reader") return false;
        return std::nullopt;
    };
    auto server = startWeb(store, 0, cb);
    Browser browser(*server);
    Browser::checked(browser.client.Get("/api/inbox"), 401);
    browser.client.set_default_headers({{"Authorization", "Bearer reviewer"}});
    const auto js = browser.client.Get("/board-inbox.js");
    const auto css = browser.client.Get("/board-inbox.css");
    check(js && js->status == 200 && css && css->status == 200, "inbox assets were not embedded");
    Browser::checked(browser.client.Get("/api/board"), 404);
    const auto inbox = browser.get("/api/inbox").at("items");
    check(inbox.size() == 1 && inbox.at(0).at("itemKind") == "user_question" && inbox.at(0).at("botName") == "Release" &&
              inbox.at(0).at("choices").size() == 2 && inbox.at(0).at("prompt") == "利用者向けの変更だけを載せますか？" &&
              browser.get("/api/inbox?bot=release").at("items") == inbox && browser.get("/api/inbox?bot=triage").at("items").empty() &&
              taskJson(Tasks(store).task(release)) == before && TaskHistory(store).history(release) == history &&
              browser.get("/api/inbox/history").at("decisions").empty(),
          "inbox GET failed to preserve the question or changed storage");
    auto answer = inbox.at(0);
    answer["decision"] = "answer";
    answer["data"] = {{"text", "すべて"}};
    auto origin = browser.headers();
    origin.erase("Origin");
    Browser::checked(browser.client.Post("/api/inbox/decide", origin, answer.dump(), "application/json"), 403);
    origin.emplace("Origin", "https://example.invalid");
    Browser::checked(browser.client.Post("/api/inbox/decide", origin, answer.dump(), "application/json"), 403);
    origin = browser.headers();
    origin.erase("X-Flock-Action");
    Browser::checked(browser.client.Post("/api/inbox/decide", origin, answer.dump(), "application/json"), 403);
    auto stale = answer;
    stale["targetGeneration"] = answer.at("targetGeneration").get<Id>() + 1;
    check(browser.post("/api/inbox/decide", stale, 409).at("error") == "request_changed", "HTTP did not report a changed target");
    stale.erase("targetRevision");
    browser.post("/api/inbox/decide", stale, 400);
    browser.client.set_default_headers({{"Authorization", "Bearer reader"}});
    const auto waitAnchor = inbox.at(0).at("conversationEventId").get<Id>();
    const auto cursor = "&before=" + std::to_string(waitAnchor + 1);
    const auto latest = browser.get("/api/conversation?bot=release");
    const auto source = browser.get("/api/conversation?bot=release" + cursor).at("events");
    check(latest.at("olderBefore") > waitAnchor && source.front().at("kind") == "request" && source.back().at("id") == waitAnchor &&
              source.back().at("kind") == "waiting" && source.back().at("data").at("text") == inbox.at(0).at("prompt"),
          "view-only reader could not load the older question with its surrounding history");
    Browser::checked(browser.client.Get("/api/conversation?bot=triage" + cursor), 403);
    access.setMember(owner, "release", "reader", false);
    check(browser.post("/api/inbox/decide", answer, 403).at("error") == "access_denied" && taskJson(Tasks(store).task(release)) == before &&
              TaskHistory(store).history(release) == history,
          "denied Inbox decision advanced the request");
    browser.client.set_default_headers({{"Authorization", "Bearer reviewer"}});
    browser.post("/api/inbox/decide", answer);
    Json answered;
    for (const auto& event : Conversations(store).conversation("release"))
        if (event.at("kind") == "conversation_message" && event.at("data").value("text", "") == "すべて") answered = event.at("data");
    check(!answered.is_null() && answered.value("replyToMessageId", Id{}) == waitAnchor && taskJson(Tasks(store).task(release)) == before &&
              browser.post("/api/inbox/decide", answer).at("accepted") == true,
          "a card answer did not reach the Bot as the person's reply to its question");
    const Json fromConversation = {{"botId", answer.at("botId")},
                                   {"taskId", answer.at("taskId")},
                                   {"waitId", answer.at("waitId")},
                                   {"targetRevision", answer.at("targetRevision")},
                                   {"targetGeneration", answer.at("targetGeneration")},
                                   {"operation", "answer"},
                                   {"text", "利用者向けのみ"}};
    // A new answer while the question is still open is another reply, so the Bot can ask for clarification first.
    browser.post("/api/operations", fromConversation);
    unsigned replies = 0;
    for (const auto& event : Conversations(store).conversation("release"))
        replies += event.at("kind") == "conversation_message" && event.at("data").value("replyToMessageId", Id{}) == waitAnchor;
    check(replies == 2, "a second card answer to an open question did not reach the Bot");
    // The Bot answers the task with the person's reply.
    TaskControl(store).operate(
        {"reviewer"}, {"release", answer.at("taskId"), answer.at("waitId"), answer.at("targetRevision"), answer.at("targetGeneration")},
        "answer", {{"text", "すべて"}});
    check(browser.post("/api/inbox/decide", answer, 409).at("error") == "already_closed", "the closed decision was still actionable");
    const auto decisions = browser.get("/api/inbox/history").at("decisions");
    check(browser.get("/api/inbox").at("items").empty() && decisions.size() == 1 && decisions.at(0).at("decidedBy") == "reviewer",
          "answering the same wait through both HTTP routes did not leave exactly one decision");
}
}
