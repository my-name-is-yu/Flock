#include "flock/t3_connection.hpp"
#include <sqlite3.h>
#include "support.hpp"
#include "flock/conversation_intake.hpp"
#include "flock/task_history.hpp"
#include "flock/task_intake.hpp"
#include "flock/task_list.hpp"
#include "flock/identity.hpp"
#include "flock/secret_ref.hpp"
#include "flock/local_machines.hpp"
#include "flock/tasks.hpp"
#include "flock/conversations.hpp"
#include "flock/channels.hpp"
#include "flock/board_inbox.hpp"
#include "flock/command.hpp"
#include "flock/decision.hpp"
#include "flock/intake.hpp"
#include "flock/json.hpp"
#include "flock/model.hpp"
#include "flock/person.hpp"
#include "flock/bot_access.hpp"
#include "flock/policy_rules.hpp"
#include "flock/secret_requests.hpp"
#include "flock/run_ref.hpp"
#include "flock/runtime.hpp"
#include "flock/session_ref.hpp"
#include "flock/store.hpp"
#include "flock/t3.hpp"
#include "flock/t3_command.hpp"
#include "flock/t3_session.hpp"
#include "flock/task.hpp"
#include "flock/task_interaction.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace flockv0;
namespace {
const Person root{"root", true}, owner{"fixture-user", false};
const std::string image =
    decodeAttachment("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAACklEQVR4nGNgAAAAAgABSK+kcQAAAABJRU5ErkJggg==", 128);

using flockv0::test::check;

void rejects(const std::function<void()>& action) {
    try {
        action();
    } catch (const Conflict&) {
        return;
    }
    throw std::runtime_error("Expected rejection");
}

void attachmentEncoding() {
    check(decodeAttachment("YQ==", 1) == "a" && decodeAttachment("YWI=", 2) == "ab" && decodeAttachment("YWJj", 3) == "abc",
          "Channel attachment decoding changed with padding");
    for (auto malformed : {"", "YQ", "YQ=A", "YQ==YQ==", "YR==", "YWJ="}) rejects([&] { decodeAttachment(malformed, 16); });
    rejects([] { decodeAttachment("YWI=", 1); });
}

struct Temp {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() / ("flock-channels-" + std::to_string(unixTime()) + "-" +
                                                  std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Temp() { std::filesystem::create_directory(path); }
    ~Temp() { std::filesystem::remove_all(path); }
};

struct SessionAdapter final : T3 {
    int launches = 0;
    std::function<Observation(const RunRef&)> observeRun;
    std::vector<SessionTarget> evidenceReads;
    std::string authGeneration(const std::string&, const Json&) override { return "auth"; }
    Delivery send(const Command& command) override {
        ++launches;
        const auto thread = command.tool == CommandTool::follow_up ? command.target.threadId : "thread-" + std::to_string(launches);
        return {Delivery::Kind::Accepted, {thread, "run-" + std::to_string(launches), ""}, {}};
    }
    Delivery reconcile(const Command&) override { return {}; }
    Observation observe(const std::string&, const Json&, const RunRef& run) override {
        return observeRun ? observeRun(run) : Observation{};
    }
    InterruptOutcome interrupt(const std::string&, const Json&, const RunRef&) override { return InterruptOutcome::Requested; }
    bool listBackground = false;
    std::pair<std::vector<std::string>, std::optional<Id>> projectSessions(std::string_view, std::string_view, Id,
                                                                           SessionReadDeadline) override {
        if (!listBackground) return {};
        std::vector<std::string> threads;
        for (int i = 0; i < 65; ++i) threads.push_back("background-" + std::to_string(i));
        return {std::move(threads), std::nullopt};
    }
    std::optional<SessionMetadata> sessionMetadata(const SessionTarget& target, bool, SessionReadDeadline) override {
        evidenceReads.push_back(target);
        return SessionMetadata{target.threadId, "Project", "project", "running", {}, {}, {}, false};
    }
    std::optional<SessionCounts> sessionCounts(const SessionTarget& target) override {
        evidenceReads.push_back(target);
        return SessionCounts{2, 1};
    }
};

class Script final : public Model {
public:
    std::function<Decision(const ModelInput&)> decideNext;
    ModelTurn decide(const ModelInput& input) override { return {{choose(input)}}; }
    Decision choose(const ModelInput& input) {
        if (input.event.at("kind") == "intake")
            return {"delegate", {{"instruction", "Prepare work"}, {"doneWhen", "Work is prepared"}}, "The work needs a Session"};
        return decideNext(input);
    }
};

struct RecordedTransport final : ChannelTransport {
    std::map<std::string, std::string> sent;
    std::vector<Json> effects;
    int reconciliations = 0;
    int notSentSlackReplies = 0;
    bool loseNextSlackReply = true;
    ChannelDelivery send(std::string_view key, const ChannelOrigin& origin, std::string_view action, const Json& payload) override {
        if (notSentSlackReplies > 0 && origin.kind == ChannelKind::slack && action == "reply") {
            --notSentSlackReplies;
            effects.push_back(
                {{"origin", origin.json()}, {"action", action}, {"payload", payload}, {"externalMessageId", ""}, {"idempotencyKey", key}});
            return {ChannelDelivery::State::notSent, {}};
        }
        const auto [item, inserted] = sent.emplace(key, "out-" + std::to_string(sent.size() + 1));
        check(inserted, "Duplicate outbound call");
        effects.push_back({{"origin", origin.json()},
                           {"action", action},
                           {"payload", payload},
                           {"externalMessageId", item->second},
                           {"idempotencyKey", key}});
        if (loseNextSlackReply && origin.kind == ChannelKind::slack && action == "reply") {
            loseNextSlackReply = false;
            return {};
        }
        return {ChannelDelivery::State::accepted, item->second};
    }
    ChannelDelivery reconcile(std::string_view key, const ChannelOrigin&) override {
        ++reconciliations;
        const auto found = sent.find(std::string(key));
        if (found == sent.end()) return {};
        return {ChannelDelivery::State::accepted, found->second};
    }
};

Intake intake(std::string_view bot, std::string_view text) {
    return {std::string(bot), std::string(text), "env", "project"};
}

void shareBot(Store& store, std::string_view bot) {
    BotAccess{store}.setMember(root, bot, owner.id, true);
}

void connect(Store& store, const std::shared_ptr<RecordedTransport>& transport) {
    const auto authenticate = [](auto credential, auto workspace) { return credential == "fixture-auth" && workspace == "workspace"; };
    const auto sender = [](auto workspace, auto identity) -> std::optional<ChannelSender> {
        if (workspace == "workspace" && identity == "linked-user") return ChannelSender{"release", owner.id};
        return std::nullopt;
    };
    Channels(store).connectChannel({ChannelKind::slack, channelCapabilities(ChannelKind::slack), authenticate, sender, transport});
    Channels(store).connectChannel(
        {ChannelKind::imessage, {true, false, false, false, {"image/png"}, 100}, authenticate, sender, transport});
}

Json event(std::string thread, std::string id, std::string text) {
    return {{"workspaceId", "workspace"}, {"threadRef", thread}, {"externalMessageId", id}, {"senderId", "linked-user"}, {"text", text}};
}

Decision reply(std::string text) {
    return {"reply", {{"text", text}, {"suggestions", {"Start here", "Show me more"}}}, {}};
}

Decision answerQuestion(const Json& task, std::string_view text) {
    return {"answer_task_question",
            {{"taskId", task.at("id")},
             {"waitId", task.at("wait").at("id")},
             {"revisionId", task.at("currentRevision")},
             {"generation", task.at("generation")},
             {"text", text}},
            {}};
}

Observation finished() {
    Observation result;
    result.kind = Observation::Kind::Finished;
    result.status = "completed";
    result.report = "Session report";
    return result;
}

void channels(const std::filesystem::path& database) {
    Script model;
    SessionAdapter t3;
    auto transport = std::make_shared<RecordedTransport>();
    const auto notes = [](auto) { return std::string{}; };
    const auto slack = ChannelKind::slack, imessage = ChannelKind::imessage;
    auto screenshot = event("slack-thread", "same-id", "What is in this screenshot?");
    screenshot["attachments"] =
        Json::array({{{"name", "screenshot.png"}, {"mimeType", "image/png"}, {"contentBase64", encodeAttachment(image)}}});
    const auto linkedText = event("imessage-thread", "same-id", "Hello from iMessage");
    Id attachment = 0;
    int calls = 0;
    model.decideNext = [&](const ModelInput& input) {
        ++calls;
        const auto& channel = input.event.at("channel");
        if (channel.at("channelKind") == "slack") {
            const auto& file = input.event.at("attachments").at(0);
            check(file.at("name") == "screenshot.png" && file.at("size") == image.size(), "Missing screenshot metadata");
            attachment = file.at("id");
            check(input.images.size() == 1 && input.images[0].mimeType == "image/png" &&
                      input.images[0].dataBase64 == encodeAttachment(image),
                  "Model cannot read screenshot");
        } else {
            check(input.history.empty() && !input.event.contains("earlierAttachments"), "Slack content leaked into iMessage");
        }
        return reply("Thread reply");
    };
    {
        Store store(database);
        connect(store, transport);
        shareBot(store, "release");
        rejects([&] { Channels(store).receiveChannel(slack, "bad", screenshot, intake); });
        const auto target = channelPolicyTarget({slack, "workspace", "", ""});
        PolicyRules policyRules{store};
        policyRules.changeNeverRule(root, Action::channel_read, target, true);
        rejects([&] { Channels(store).receiveChannel(slack, "fixture-auth", screenshot, intake); });
        policyRules.changeNeverRule(root, Action::channel_read, target, false);
        const auto a = Channels(store).receiveChannel(slack, "fixture-auth", screenshot, intake);
        const auto b = Channels(store).receiveChannel(imessage, "fixture-auth", linkedText, intake);
        check(a != b, "Channel keys collided");
        Runtime runtime(store, model, t3, notes);
        runtime.runConversations();
        check(calls == 2 && transport->effects.size() == 2, "Expected one reply in each channel");
        check(Channels(store).receiveChannel(slack, "fixture-auth", screenshot, intake) == a &&
                  Channels(store).receiveChannel(imessage, "fixture-auth", linkedText, intake) == b,
              "Replay changed receipts");
        auto changed = screenshot;
        changed["attachments"][0]["name"] = "other.png";
        rejects([&] { Channels(store).receiveChannel(slack, "fixture-auth", changed, intake); });
        runtime.runConversations();
        check(calls == 2 && transport->effects.size() == 2, "Replay ran model or sent another reply");
        const auto history = Conversations(store).conversation("release");
        check(history.size() == 4 && history[0]["data"]["channel"]["threadRef"] == "slack-thread",
              "Channel events did not enter conversation history");
        check(Channels(store).attachment(owner, attachment)->bytes == image && !Channels(store).attachment({"outsider", false}, attachment),
              "Attachment missing or exposed to another person");
        for (const auto& effect : transport->effects) check(effect["payload"]["suggestions"].size() == 2, "Channel reply lost suggestions");
    }
    std::this_thread::sleep_for(std::chrono::seconds(5));
    Store store(database);
    connect(store, transport);
    Channels(store).artifactBaseUrl("https://previews.example.com");
    Runtime runtime(store, model, t3, notes);
    runtime.runConversations();
    check(transport->reconciliations == 1 && transport->effects.size() == 2, "Lost reply was not reconciled on restart");

    model.decideNext = [&](const ModelInput& input) -> Decision {
        const auto& results = input.event.at("turn");
        for (const auto& entry : results) {
            const auto& result = entry.at("result");
            check(result.at("ok") == false && result.at("unsupported") == true && result.contains("reason") && !result.contains("delivery"),
                  "Expected explicit unsupported result");
        }
        switch (results.size()) {
        case 0: return {"channel_edit_message", {{"externalMessageId", "out-2"}, {"text", "Edited"}}, {}};
        case 1: return {"channel_react", {{"reaction", "thumbsup"}}, {}};
        case 2:
            return {"channel_send_attachment",
                    {{"name", "large.png"}, {"mimeType", "image/png"}, {"contentBase64", encodeAttachment(image + std::string(100, 'x'))}},
                    {}};
        case 3:
            return {"channel_send_attachment",
                    {{"name", "test.txt"}, {"mimeType", "text/plain"}, {"contentBase64", encodeAttachment("test")}},
                    {}};
        case 4: return {"publish_artifact", {{"title", "Preview"}, {"html", "<p>Preview</p>"}}, {}};
        default: return reply("Available when you’re ready.");
        }
    };
    const auto unsupported = event("imessage-thread", "unsupported", "Try the channel actions");
    Channels(store).receiveChannel(imessage, "fixture-auth", unsupported, intake);
    runtime.runConversations();
    check(transport->effects.size() == 3 && transport->effects[2]["action"] == "reply" &&
              transport->effects[2]["origin"]["threadRef"] == "imessage-thread" &&
              transport->effects[2]["payload"]["text"] == "Available when you’re ready.",
          "Unsupported actions reached transport or Flock posted its own notice");
    Channels(store).receiveChannel(imessage, "fixture-auth", unsupported, intake);
    runtime.runConversations();
    check(transport->effects.size() == 3, "The reply was repeated on replay");

    std::string artifact, attachmentPost, artifactPost;
    model.decideNext = [&](const ModelInput& input) -> Decision {
        const auto& results = input.event.at("turn");
        switch (results.size()) {
        case 0:
            check(!input.event["channel"]["sentMessages"].empty(), "Reconciled message ID missing");
            return {"channel_edit_message", {{"externalMessageId", "out-1"}, {"text", "Updated"}}, {}};
        case 1: return {"channel_react", {{"reaction", "thumbsup"}}, {}};
        case 2: return {"channel_send_attachment", {{"attachmentId", attachment}}, {}};
        case 3: return {"publish_artifact", {{"title", "Preview"}, {"html", "<p>Preview</p>"}}, {}};
        default: {
            for (const auto& entry : results) check(entry["result"]["delivery"] == "accepted", "Channel action was not sent");
            artifact = results.back()["result"]["url"];
            attachmentPost = results.at(2).at("result").at("externalMessageId");
            artifactPost = results.at(3).at("result").at("externalMessageId");
            const auto& sent = input.event.at("channel").at("sentMessages");
            check(sent.back().at("text") == "Updated", "Accepted edit is missing from sent-message context");
            return reply("Actions completed.");
        }
        }
    };
    Channels(store).receiveChannel(slack, "fixture-auth", event("slack-thread", "actions", "Perform the supported actions"), intake);
    runtime.runConversations();
    check(transport->effects.size() == 8 && transport->effects[5]["payload"]["contentBase64"] == encodeAttachment(image),
          "Supported actions or attachment payload missing");
    const auto artifactId = artifact.substr(artifact.find_last_of('/') + 1);
    check(artifact.starts_with("https://previews.example.com/") && Channels(store).artifact(artifactId)->bytes == "<p>Preview</p>",
          "Artifact publication needs an absolute URL and persisted HTML");
    model.decideNext = [&](const ModelInput& input) -> Decision {
        const auto& earlier = input.event.at("earlierAttachments");
        const auto& results = input.event.at("turn");
        check(earlier.at(0).at("id") == attachment, "Earlier screenshot was not discoverable in-thread");
        switch (results.size()) {
        case 0: {
            const auto& sent = input.event.at("channel").at("sentMessages");
            for (const auto& id : {attachmentPost, artifactPost})
                check(std::ranges::any_of(sent, [&](const Json& post) { return post.at("externalMessageId") == id; }),
                      "Accepted non-reply post is missing from sent-message context");
            return {"channel_edit_message", {{"externalMessageId", attachmentPost}, {"text", "Updated attachment"}}, {}};
        }
        case 1:
            check(results.at(0).at("result").at("delivery") == "accepted", "Attachment post edit was rejected");
            return {"channel_edit_message", {{"externalMessageId", artifactPost}, {"text", "Updated preview"}}, {}};
        case 2:
            check(results.at(1).at("result").at("delivery") == "accepted", "Artifact post edit was rejected");
            check(input.images.empty(), "Earlier screenshot was injected without selecting it");
            return {"read_channel_attachment", {{"attachmentId", attachment}}, {}};
        default:
            check(input.images.size() == 1 && input.images[0].mimeType == "image/png" &&
                      input.images[0].dataBase64 == encodeAttachment(image) && results.at(2).at("result").at("imageIncluded") == true,
                  "Earlier screenshot did not reach the model");
            return reply("I can still see the screenshot.");
        }
    };
    Channels(store).receiveChannel(slack, "fixture-auth", event("slack-thread", "followup", "Look at the screenshot again"), intake);
    runtime.runConversations();
    check(transport->effects.size() == 11, "Non-reply edits or screenshot follow-up did not reach the originating thread");
    PolicyRules policyRules{store};
    policyRules.changeNeverRule(root, Action::channel_read, channelPolicyTarget({slack, "workspace", "", ""}), true);
    check(!Channels(store).attachment(owner, attachment), "Attachment download ignored revocation");
    bool denied = false;
    model.decideNext = [&](const ModelInput& input) {
        const auto& results = input.event.at("turn");
        if (results.empty()) return Decision{"channel_send_attachment", {{"attachmentId", attachment}}, {}};
        denied = results[0]["result"]["ok"] == false;
        return reply("The screenshot is unavailable.");
    };
    Channels(store).receiveChannel(slack, "fixture-auth", event("slack-thread", "revoked", "Forward the screenshot"), intake);
    runtime.runConversations();
    check(denied && transport->effects.size() == 12, "Bot attachment reference ignored revocation");
    policyRules.changeNeverRule(root, Action::channel_use, channelPolicyTarget({slack, "workspace", "", ""}), true);
    check(!Channels(store).artifact(artifactId), "Public preview survived source channel revocation");
    check(ChannelOrigin{slack, "a:b", "c", "d"}.key() != ChannelOrigin{slack, "a", "b:c", "d"}.key(), "Dedupe delimiters collide");
}

std::vector<Json> persistedReplyPayloads(const std::filesystem::path& database) {
    sqlite3* raw = nullptr;
    check(sqlite3_open_v2(database.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK, "Could not open the channel outbox");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    sqlite3_stmt* statementRaw = nullptr;
    check(sqlite3_prepare_v2(db.get(), "SELECT payload FROM channel_deliveries WHERE operation='reply' ORDER BY rowid", -1, &statementRaw,
                             nullptr) == SQLITE_OK,
          "Could not read channel reply outbox");
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(statementRaw, sqlite3_finalize);
    std::vector<Json> result;
    while (sqlite3_step(statement.get()) == SQLITE_ROW) {
        const auto* bytes = reinterpret_cast<const char*>(sqlite3_column_text(statement.get(), 0));
        const auto size = sqlite3_column_bytes(statement.get(), 0);
        result.push_back(Json::parse(std::string(bytes, static_cast<std::size_t>(size))));
    }
    return result;
}

void markdownDelivery(const std::filesystem::path& database) {
    const std::string source = "**完了**：[結果を見る](https://example.com/result)\n\nNotify <!here> <@U123> @channel `**literal** <tag>`";
    const std::string slackText =
        "*完了*：<https://example.com/result|結果を見る>\n\nNotify &lt;!here&gt; &lt;@U123&gt; @channel `**literal** &lt;tag&gt;`";
    const std::string imessageText = "完了：結果を見る（https://example.com/result）\n\nNotify <!here> <@U123> @channel **literal** <tag>";
    Script model;
    model.decideNext = [&](const ModelInput&) { return reply(source); };
    SessionAdapter t3;
    auto transport = std::make_shared<RecordedTransport>();
    transport->loseNextSlackReply = false;
    transport->notSentSlackReplies = 1;
    const auto notes = [](auto) { return std::string{}; };
    {
        Store store(database);
        connect(store, transport);
        shareBot(store, "release");
        PolicyRules{store}.setMode(root, "full");
        Channels(store).receiveChannel(ChannelKind::slack, "fixture-auth", event("slack-markdown", "slack-markdown", "hello"), intake);
        Channels(store).receiveChannel(ChannelKind::imessage, "fixture-auth", event("imessage-markdown", "imessage-markdown", "hello"),
                                       intake);
        Runtime runtime(store, model, t3, notes);
        runtime.runConversations();
        check(transport->effects.size() == 2, "Channel replies were not both attempted");
        const auto slack =
            std::ranges::find_if(transport->effects, [](const Json& item) { return item["origin"]["threadRef"] == "slack-markdown"; });
        const auto imessage =
            std::ranges::find_if(transport->effects, [](const Json& item) { return item["origin"]["threadRef"] == "imessage-markdown"; });
        check(slack != transport->effects.end() && imessage != transport->effects.end(), "Channel-specific replies were missing");
        check(slack->at("payload").at("text") == slackText &&
                  slack->at("payload").at("deliveryMetadata") ==
                      Json({{"mrkdwn", true}, {"parse", "none"}, {"link_names", false}, {"disableAutoMentions", true}}),
              "Slack reply did not escape notification text or disable automatic mentions");
        check(imessage->at("payload").at("text") == imessageText && !imessage->at("payload").contains("deliveryMetadata"),
              "iMessage reply did not preserve plain text and link destinations");
        check(slack->at("payload").at("suggestions") == Json::array({"Start here", "Show me more"}) &&
                  imessage->at("payload").at("suggestions") == Json::array({"Start here", "Show me more"}),
              "Channel formatting changed reply suggestions");
        const auto conversation = Conversations(store).conversation("release");
        check(std::ranges::any_of(conversation,
                                  [&](const Json& item) { return item["kind"] == "conversation_reply" && item["data"]["text"] == source; }),
              "Conversation journal did not retain canonical Markdown");
    }

    const auto outbox = persistedReplyPayloads(database);
    check(outbox.size() == 2 && std::ranges::all_of(outbox,
                                                    [&](const Json& item) {
                                                        return item["text"] == source &&
                                                               item["suggestions"] == Json::array({"Start here", "Show me more"});
                                                    }),
          "Channel outbox persisted rendered text instead of canonical Markdown");
    const auto firstSlack =
        std::ranges::find_if(transport->effects, [](const Json& item) { return item["origin"]["threadRef"] == "slack-markdown"; });
    check(firstSlack != transport->effects.end() && firstSlack->at("externalMessageId") == "",
          "The retry fixture did not record a not-sent Slack attempt");
    const auto slackKey = firstSlack->at("idempotencyKey");

    std::this_thread::sleep_for(std::chrono::seconds(6));
    {
        Store reopened(database);
        connect(reopened, transport);
        Runtime runtime(reopened, model, t3, notes);
        runtime.runConversations();
        check(transport->effects.size() == 3, "The pending Slack reply was not retried after reload");
        const auto retry = transport->effects.back();
        check(retry["origin"]["threadRef"] == "slack-markdown" && retry["payload"]["text"] == slackText &&
                  retry["payload"]["deliveryMetadata"]["parse"] == "none" &&
                  retry["payload"]["suggestions"] == Json::array({"Start here", "Show me more"}) && retry["idempotencyKey"] == slackKey,
              "Reloaded retry changed Slack output, metadata, suggestions, or idempotency key");
        check(std::ranges::any_of(Conversations(reopened).conversation("release"),
                                  [&](const Json& item) { return item["kind"] == "conversation_reply" && item["data"]["text"] == source; }),
              "Reloaded conversation projection changed canonical Markdown");
    }
}

void markdownFallbackDelivery(const std::filesystem::path& database) {
    const std::string source = "Before **bold** and ``literal ` ** _ <tag> >`` after [search](https://example.com/search?q=a&lang=en)";
    const std::string expected =
        "Before bold and literal ` ** _ &lt;tag&gt; &gt; after search (https://example.com/search?q=a&amp;lang=en)";
    Script model;
    model.decideNext = [&](const ModelInput&) { return reply(source); };
    SessionAdapter t3;
    auto transport = std::make_shared<RecordedTransport>();
    transport->loseNextSlackReply = false;
    Store store(database);
    connect(store, transport);
    shareBot(store, "release");
    PolicyRules{store}.setMode(root, "full");
    Channels(store).receiveChannel(ChannelKind::slack, "fixture-auth", event("slack-code-fallback", "slack-code-fallback", "hello"),
                                   intake);
    Runtime runtime(store, model, t3, [](auto) { return std::string{}; });
    runtime.runConversations();
    check(transport->effects.size() == 1 && transport->effects[0].at("payload").at("text") == expected &&
              transport->effects[0].at("payload").at("deliveryMetadata") ==
                  Json({{"mrkdwn", false}, {"parse", "none"}, {"link_names", false}, {"disableAutoMentions", true}}),
          "Slack delivery did not send escaped fallback text with mrkdwn disabled");
}

void taskUpdates(const std::filesystem::path& database) {
    Store store(database);
    SessionAdapter t3;
    Script model;
    auto transport = std::make_shared<RecordedTransport>();
    transport->loseNextSlackReply = false;
    connect(store, transport);
    shareBot(store, "release");
    const auto channel = ChannelKind::slack;
    Runtime runtime(store, model, t3, [](auto) { return std::string{}; });
    WebIdentity(store).setWebIdentityResolver([](std::string_view person) -> std::optional<bool> {
        if (person == owner.id) return false;
        return std::nullopt;
    });
    auto original = event("private-origin", "start", "Start the private release task");
    auto publish = event("private-origin", "publish", "Publish the preview");

    model.decideNext = [&](const ModelInput& input) -> Decision {
        if (input.event.at("text") == "Publish the preview") {
            if (input.event.at("turn").empty()) return {"publish_artifact", {{"title", "test"}, {"html", "<p>test</p>"}}, {}};
            check(input.event.at("turn").at(0).at("result").at("unsupported") == true &&
                      input.event.at("turn").at(0).at("result").at("reason").get<std::string>().find("preview URL") != std::string::npos,
                  "Missing preview origin wasn't reported as unsupported");
            return reply("Preview unavailable.");
        }
        if (input.event.at("turn").empty()) return {"start_task", {{"request", "A private release task"}}, {}};
        return reply("Task started.");
    };
    Channels(store).receiveChannel(channel, "fixture-auth", publish, intake);
    runtime.runConversations();
    check(transport->effects.size() == 1 && transport->effects.at(0).at("payload").at("text") == "Preview unavailable.",
          "Publishing without a preview origin reached transport or did not explain the limitation");
    auto screenshot = event("private-origin", "screenshot", "Inspect a screenshot");
    screenshot["attachments"] =
        Json::array({{{"name", "screenshot.png"}, {"mimeType", "image/png"}, {"contentBase64", encodeAttachment(image)}}});
    const auto channelTarget = channelPolicyTarget({channel, "workspace", "", ""});
    PolicyRules policyRules{store};
    policyRules.setMode(root, "supervised");
    policyRules.changeRule(root, RuleKind::ask, Action::channel_read, channelTarget, true);
    bool inspected = false;
    auto taskModel = model.decideNext;
    model.decideNext = [&](const ModelInput& input) {
        check(input.images.empty() && input.event.at("attachments").size() == 1,
              "Ask-first exposed image bytes or hid the attachment identifier");
        inspected = true;
        return reply("I need approval to inspect it.");
    };
    Channels(store).receiveChannel(channel, "fixture-auth", screenshot, intake);
    runtime.runConversations();
    check(inspected && transport->effects.size() == 2, "Image approval was not exercised");
    policyRules.changeRule(root, RuleKind::ask, Action::channel_read, channelTarget, false);
    policyRules.setMode(root, "full");
    model.decideNext = std::move(taskModel);
    const auto receipt = Channels(store).receiveChannel(channel, "fixture-auth", original, intake);
    for (int i = 0; i < 4; ++i) runtime.tick();
    const Id taskId = TaskList(store).activeTasks("release").at(0).task.id;
    check(Tasks(store).task(taskId).task.activeRun.has_value(), "Channel task did not start a Session");
    t3.observeRun = [](const RunRef&) {
        Observation observed;
        observed.kind = Observation::Kind::Question;
        observed.question.requestId = "release-question";
        observed.question.fields = {{.id = "target",
                                     .prompt = "Which private target?",
                                     .freeform = false,
                                     .options = {{"Preview", "preview"}, {"Production", "production"}}}};
        return observed;
    };
    model.decideNext = [](const ModelInput& input) -> Decision {
        if (input.event.contains("sessionWake")) return {"no_reply", Json::object(), {}};
        return reply("Unexpected turn");
    };
    const auto target = channelPolicyTarget({channel, "workspace", "", ""});
    policyRules.setMode(root, "supervised");
    policyRules.changeRule(root, RuleKind::ask, Action::channel_post, target, true);
    for (int i = 0; i < 4; ++i) runtime.tick();
    check(transport->effects.size() == 3, "Task question sent before Ask-first approval");
    const auto items = Inbox(store).inbox(owner);
    const auto card = std::ranges::find_if(items, [](const auto& item) { return item.at("itemKind") == "policy_approval"; });
    check(card != items.end(), "Task question did not create an approval");
    Inbox(store).decideInbox(owner, {card->at("botId"), InboxKind::policy_approval, card->at("itemId"), 0, 0, 0, 0}, "allow_once");
    const auto allowed = Inbox(store).decisionHistory(owner).at(0);
    check(allowed.at("action") == "channel.post" && allowed.at("target") == card->at("target") && allowed.at("decidedByYou") == true,
          "History did not say which approval the person allowed");
    policyRules.changeRule(root, RuleKind::ask, Action::channel_post, target, false);
    runtime.tick();

    check(transport->effects.size() == 4 && transport->effects.back().at("origin").at("threadRef") == "private-origin" &&
              transport->effects.back().at("payload").at("suggestions") == Json::array({"Preview", "Production"}),
          "Task question was not delivered to the originating thread");
    policyRules.setMode(root, "full");

    model.decideNext = [&](const ModelInput& input) -> Decision {
        check(input.task.at("tasks").empty() && input.history.empty(), "Another thread received private task context");
        const auto& steps = input.event.at("turn");
        if (steps.empty()) return {"cancel_task", {{"taskId", taskId}, {"generation", Tasks(store).task(taskId).task.generation}}, {}};
        check(steps.at(0).at("result").at("ok") == false, "Another thread could address a private task by ID");
        return reply("No task in this thread.");
    };
    Channels(store).receiveChannel(channel, "fixture-auth", event("other-thread", "ask", "What is the release target?"), intake);
    runtime.runConversations();
    check(Tasks(store).task(taskId).task.state == TaskState::waiting, "Another thread cancelled a private task");

    model.decideNext = [&](const ModelInput& input) -> Decision {
        if (input.event.contains("sessionWake"))
            return input.event.at("turn").empty() ? Decision{"complete", {{"report", input.event.at("task").at("report")}}, {}}
                                                  : reply("Private release completed.");
        const auto& steps = input.event.at("turn");
        if (steps.empty()) return answerQuestion(taskJson(Tasks(store).task(taskId)), "Preview");
        check(steps.at(0).at("result").at("ok") == true, "Originating thread could not answer its question");
        return reply("Answer received.");
    };
    const auto answer = event("private-origin", "answer", "Preview");
    Channels(store).receiveChannel(channel, "fixture-auth", answer, intake);
    runtime.runConversations();
    check(Inbox(store).decisionHistory(root).at(0).at("decidedBy") == owner.id, "Channel decision lost the verified sender");
    t3.observeRun = [](const RunRef&) { return finished(); };
    for (int i = 0; i < 5; ++i) runtime.tick();
    runtime.runConversations();
    check(Tasks(store).task(taskId).task.state == TaskState::completed && transport->effects.size() == 8 &&
              transport->effects.at(6).at("origin").at("threadRef") == "private-origin" &&
              transport->effects.at(6).at("payload").at("text") == "Session report" &&
              transport->effects.back().at("origin").at("threadRef") == "private-origin" &&
              transport->effects.back().at("payload").at("text") == "Private release completed.",
          "Task completion or the Bot's follow-up was not delivered to the originating thread");
    check(Channels(store).receiveChannel(channel, "fixture-auth", original, intake) == receipt, "Task-start event changed on replay");
    Channels(store).receiveChannel(channel, "fixture-auth", answer, intake);
    runtime.runConversations();
    check(transport->effects.size() == 8, "Task replay repeated a channel update");
}

void compactedContextIsWebScoped(const std::filesystem::path& database) {
    Store store(database);
    SessionAdapter t3;
    Script model;
    auto transport = std::make_shared<RecordedTransport>();
    transport->loseNextSlackReply = false;
    connect(store, transport);
    shareBot(store, "release");
    const auto channel = ChannelKind::slack;
    Runtime runtime(store, model, t3, [](auto) { return std::string{}; });

    model.decideNext = [](const ModelInput&) { return reply("Recorded in Web"); };
    const auto original =
        ConversationIntake(store).receive(owner, intake("release", ""), "web-original", "Original Web evidence").at("messageId");
    runtime.runConversations();

    Json compaction;
    model.decideNext = [&](const ModelInput& input) -> Decision {
        const auto& steps = input.event.at("turn");
        if (steps.empty()) return {"compact_conversation", {{"endMessageId", original}, {"summary", "Web summary"}}, {}};
        compaction = steps.front().at("result").at("compaction").at("compactionId");
        return reply("Summarized in Web");
    };
    ConversationIntake(store).receive(owner, intake("release", ""), "web-summary", "Summarize the conversation");
    runtime.runConversations();
    check(compaction.is_number(), "Web compaction failed");

    bool webContext = false;
    model.decideNext = [&](const ModelInput& input) {
        webContext = input.history.at(0).at("compactionId") == compaction;
        return reply("Loaded in Web");
    };
    ConversationIntake(store).receive(owner, intake("release", ""), "web-context", "Check the summary");
    runtime.runConversations();
    check(webContext, "Web turn lost the compacted summary");

    bool channelContextIsolated = false;
    model.decideNext = [&](const ModelInput& input) -> Decision {
        check(input.history.empty(), "Channel received Bot-wide Web context");
        for (const auto* tool : {"compact_conversation", "expand_context", "continue_fresh_session"})
            check(std::ranges::find(input.tools, tool) == input.tools.end(), "Channel advertised a Web tool");
        const auto& steps = input.event.at("turn");
        if (steps.empty()) return {"expand_context", {{"compactionId", compaction}}, {}};
        channelContextIsolated = !steps.at(0).at("result").at("ok").get<bool>();
        return reply("Channel reply");
    };
    Channels(store).receiveChannel(channel, "fixture-auth", event("scope", "probe", "What is in my context?"), intake);
    runtime.runConversations();
    check(channelContextIsolated, "Channel called Web tools by ID or received Web context");
}

void managersUseBotToolsInChannels(const std::filesystem::path& database) {
    Store store(database);
    SessionAdapter t3;
    Script model;
    auto transport = std::make_shared<RecordedTransport>();
    transport->loseNextSlackReply = false;
    connect(store, transport);
    shareBot(store, "release");
    Runtime runtime(store, model, t3, [](auto) { return std::string{}; });
    bool offered = true;
    Json result;
    model.decideNext = [&](const ModelInput& input) -> Decision {
        offered = std::ranges::find(input.tools, "read_memory") != input.tools.end();
        for (const auto* webOnly : {"compact_conversation", "message_bot", "workspace_read_file"})
            check(std::ranges::find(input.tools, webOnly) == input.tools.end(), "Channel advertised a tool that works only in Flock Web");
        const auto& steps = input.event.at("turn");
        if (steps.empty()) return {"read_memory", Json::object(), {}};
        result = steps.at(0).at("result");
        return reply("Checked");
    };
    Channels(store).receiveChannel(ChannelKind::slack, "fixture-auth", event("managed", "member", "Read memory"), intake);
    runtime.runConversations();
    check(!offered && result.at("ok") == false, "A member who cannot manage the Bot used Bot-wide tools in a channel");

    sqlite3* db = nullptr;
    check(sqlite3_open(database.c_str(), &db) == SQLITE_OK, "could not open fixture database");
    const auto granted = sqlite3_exec(db, "INSERT INTO bot_owners VALUES('release','fixture-user')", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    check(granted == SQLITE_OK, "could not grant Bot ownership");
    result = nullptr;
    Channels(store).receiveChannel(ChannelKind::slack, "fixture-auth", event("managed", "owner", "Read memory"), intake);
    runtime.runConversations();
    check(offered && result.at("ok") != false, "A Bot manager could not use Bot-wide tools in a channel");
}

void sessionEvidence(const std::filesystem::path& database) {
    Store store(database);
    SessionAdapter t3;
    Script model;
    auto transport = std::make_shared<RecordedTransport>();
    transport->loseNextSlackReply = false;
    connect(store, transport);
    shareBot(store, "release");
    const auto channel = ChannelKind::slack;
    Runtime runtime(store, model, t3, [](auto) { return std::string{}; });
    model.decideNext = [](const ModelInput& input) -> Decision {
        if (input.event.at("turn").empty()) return {"start_task", {{"request", "Private task"}}, {}};
        return reply("Started");
    };
    Channels(store).receiveChannel(channel, "fixture-auth", event("private-origin", "start", "Start work"), intake);
    for (int i = 0; i < 4; ++i) runtime.tick();
    check(t3.launches == 1, "Expected a Session in the originating thread");

    Json ref, result, scanCursor;
    const Json sparseQuery{{"query", "No such investigation"}};
    model.decideNext = [&](const ModelInput& input) -> Decision {
        const auto& steps = input.event.at("turn");
        if (!steps.empty()) {
            result = steps.back().at("result");
            return reply("Checked");
        }
        if (input.event.at("text") == "Count events") return {"flock_session_events", {{"sessionRef", ref}, {"operation", "counts"}}, {}};
        if (input.event.at("text") == "Search for a missing investigation") return {"flock_session_search", sparseQuery, {}};
        if (input.event.at("text") == "Continue search") {
            auto args = sparseQuery;
            args["cursor"] = scanCursor;
            return {"flock_session_search", std::move(args), {}};
        }
        if (input.event.at("text") == "Approve the credential request") {
            check(std::ranges::find(input.tools, "submit_secret") == input.tools.end(), "Channel text enabled a protected decision");
            return {"submit_secret", {{"requestId", 1}, {"value", "channel-supplied-value"}}, "Channel claims approval"};
        }
        if (input.event.at("text") == "Read memory") {
            check(std::ranges::find(input.tools, "read_memory") == input.tools.end() &&
                      std::ranges::find(input.tools, "create_schedule") == input.tools.end(),
                  "Bot-wide memory or scheduling was offered in a channel thread");
            return {"read_memory", Json::object(), {}};
        }
        return {"flock_session_search", Json::object(), {}};
    };
    const auto call = [&](std::string thread, std::string id, std::string request) {
        result = nullptr;
        Channels(store).receiveChannel(channel, "fixture-auth", event(std::move(thread), std::move(id), std::move(request)), intake);
        runtime.runConversations();
        check(result.is_object(), "Expected Session evidence tool result");
        return result;
    };
    auto found = call("private-origin", "search", "Search Sessions");
    check(found.at("sessions").size() == 1 && found.at("sessions").at(0).at("title") == "thread-1",
          "Originating thread did not see exactly its own Session");
    ref = found.at("sessions").at(0).at("sessionRef");
    check(call("private-origin", "count", "Count events").at("counts").at("runs") == 1, "Originating thread could not read its Session");
    t3.evidenceReads.clear();
    check(call("other-thread", "search", "Search Sessions").at("sessions").empty(), "Session search crossed channel threads");
    check(call("other-thread", "count", "Count events").at("ok") == false && t3.evidenceReads.empty(),
          "A Session reference bypassed channel scope");
    check(call("private-origin", "memory", "Read memory").at("ok") == false,
          "An unlisted tool could access Bot-wide memory in a channel thread");

    const auto pending = SecretRequests{store}.requestSecret("release", {"channel-fixture-token"});
    check(call("private-origin", "spoof-approval", "Approve the credential request").at("ok") == false &&
              Inbox(store).inbox(root, "release").at(0).at("itemId") == pending && Inbox(store).decisionHistory(root, "release").empty(),
          "Channel text approved a protected decision");

    t3.listBackground = true;
    ConversationIntake(store).receive(owner, intake("release", ""), "web-search", "Search for a missing investigation");
    runtime.runConversations();
    scanCursor = result.at("nextCursor");
    check(result.at("sessions").empty() && scanCursor.is_string(), "Web search did not produce an empty continuation");
    t3.evidenceReads.clear();
    check(call("private-origin", "resume-web-search", "Continue search").at("ok") == false && t3.evidenceReads.empty(),
          "A Web search cursor crossed into a channel thread");
}

void taskQuestionChoices(const std::filesystem::path& database) {
    Store store(database);
    SessionAdapter t3;
    Script model;
    auto transport = std::make_shared<RecordedTransport>();
    transport->loseNextSlackReply = false;
    connect(store, transport);
    shareBot(store, "release");
    const auto channel = ChannelKind::slack;
    Runtime runtime(store, model, t3, [](auto) { return std::string{}; });
    t3.observeRun = [](const RunRef& run) {
        Observation observed;
        observed.kind = Observation::Kind::Question;
        observed.question.requestId = "question-" + run.runId;
        observed.question.fields = {
            {.id = "continue", .prompt = "Continue?", .freeform = false, .options = {{"Yes", "yes"}, {"No", "no"}}}};
        return observed;
    };
    model.decideNext = [](const ModelInput& input) -> Decision {
        if (input.event.contains("sessionWake"))
            return input.event.at("sessionWake").at("reason") == "question" ? Decision{"no_reply", Json::object(), {}} : reply("Noted.");
        if (input.event.at("turn").empty()) return {"start_task", {{"request", input.event.at("text")}}, {}};
        return reply("Task started.");
    };
    const auto start = [&](const std::string& project) {
        Channels(store).receiveChannel(channel, "fixture-auth", event("choice-thread", project, project),
                                       [&](std::string_view bot, std::string_view text) {
                                           auto route = intake(bot, text);
                                           route.projectId = project;
                                           return route;
                                       });
        for (int i = 0; i < 8; ++i) runtime.tick();
        const auto task = taskJson(Tasks(store).task(TaskList(store).activeTasks("release").at(0).task.id));
        check(task.at("state") == "waiting" && transport->effects.back().at("payload").at("suggestions") == Json::array({"Yes", "No"}),
              "The task question was not posted");
        return std::pair{task, transport->effects.back().at("externalMessageId")};
    };
    const auto [first, firstPost] = start("first");
    const auto [second, secondPost] = start("second");
    check(first.at("id") != second.at("id") && firstPost != secondPost &&
              Tasks(store).task(first.at("id")).task.state == TaskState::waiting,
          "Both questions must be open at the same time");
    auto answer = event("choice-thread", "answer-first", "Yes");
    answer["replyToExternalMessageId"] = firstPost;
    auto wrongThread = answer;
    wrongThread["threadRef"] = "another-thread";
    rejects([&] { Channels(store).receiveChannel(channel, "fixture-auth", wrongThread, intake); });

    const auto recordedChoice = [&](const Json& task, const Json& receipt) {
        return std::ranges::any_of(TaskHistory(store).history(task.at("id"), 0, 200), [&](const Json& event) {
            const auto& data = event.at("data");
            return event.at("kind") == "user_answer" && data.at("text") == "Yes" && data.at("messageId") == receipt.at("messageId") &&
                   data.at("waitId") == task.at("wait").at("id");
        });
    };
    model.decideNext = [&](const ModelInput& input) -> Decision {
        if (input.event.at("turn").empty()) return answerQuestion(first, "Yes");
        return reply("Done.");
    };
    const auto receipt = Channels(store).receiveChannel(channel, "fixture-auth", answer, intake);
    runtime.runConversations();
    check(recordedChoice(first, receipt) && taskJson(Tasks(store).task(second.at("id"))).at("wait") == second.at("wait"),
          "Only the selected question should receive the exact choice");
    check(Channels(store).receiveChannel(channel, "fixture-auth", answer, intake) == receipt, "Choice replay changed the receipt");
    answer["replyToExternalMessageId"] = secondPost;
    rejects([&] { Channels(store).receiveChannel(channel, "fixture-auth", answer, intake); });

    auto clarification = event("choice-thread", "clarify-second", "What happens if I say yes?");
    clarification["replyToExternalMessageId"] = secondPost;
    model.decideNext = [](const ModelInput&) {
        auto clarification = reply("The Session continues. Shall it proceed?");
        clarification.args["continuesQuestion"] = true;
        return clarification;
    };
    Channels(store).receiveChannel(channel, "fixture-auth", clarification, intake);
    runtime.runConversations();
    auto followup = event("choice-thread", "answer-clarification", "Yes");
    followup["replyToExternalMessageId"] = transport->effects.back().at("externalMessageId");

    model.decideNext = [&](const ModelInput& input) -> Decision {
        if (input.event.at("turn").empty()) return answerQuestion(second, "Yes");
        return reply("Done.");
    };
    const auto followed = Channels(store).receiveChannel(channel, "fixture-auth", followup, intake);
    runtime.runConversations();
    check(recordedChoice(second, followed) && taskJson(Tasks(store).task(second.at("id"))).at("wait").is_null(),
          "Reply to a Bot clarification could not answer its original question");
}

void local(const std::filesystem::path& database, const std::string& path) {
    Store store(database);
    shareBot(store, "release");
    shareBot(store, "peer");
    LocalMachines(store).connectLocalMachine("laptop", hostLocalMachine(owner.id));
    Script model;
    SessionAdapter t3;
    Runtime runtime(store, model, t3, [](auto) { return std::string{}; });
    int project = 0;
    std::map<std::string, Id, std::less<>> sessionTasks;
    const auto session = [&](auto bot) {
        auto route = intake(bot, "Prepare");
        route.projectId += std::to_string(++project);
        const auto task = TaskIntake(store).submit(route);
        for (int i = 0; i < 3; ++i) runtime.tick();
        auto run = Tasks(store).task(task).task.activeRun;
        check(run.has_value(), "Fixture Session did not start");
        sessionTasks[run->ref.threadId] = task;
        return std::move(run->ref);
    };
    auto a = session("release");
    const auto b = session("release"), peer = session("peer");
    const auto args = [](const RunRef& run) { return Json{{"threadId", run.threadId}, {"runId", run.runId}, {"machineId", "laptop"}}; };
    const auto request = [&](const RunRef& run) {
        auto data = args(run);
        data["rules"] = Json::array({{{"operation", "read_file"}, {"path", path}}});
        return Decision{"request_local_machine_connection", data, {}};
    };
    const auto operation = [&](const RunRef& run, std::string_view op, const std::string& file) {
        return LocalMachines(store).runLocalMachineOperation("env", run, "laptop", op, file);
    };
    unsigned count = 0;
    const auto turn = [&](auto bot, const Decision& action, bool success) {
        bool observed = false;
        model.decideNext = [&](const ModelInput& input) {
            const auto& steps = input.event.at("turn");
            if (steps.empty()) return action;
            const auto& result = steps.at(0).at("result");
            check(result.at("ok") == success, "Unexpected local operation authorization");
            observed = true;
            return reply("Chat is available");
        };
        ConversationIntake(store).receive(localOwner, intake(bot, ""), std::to_string(++count), "Local connection");
        runtime.runConversations();
        check(observed, "Local tool result was not delivered");
    };
    PolicyRules policyRules{store};
    const auto environments = policyRules.rules();
    turn("release", request(a), true);
    const auto id = LocalMachines(store).localConnections(owner).at(0).at("id").get<Id>();
    rejects([&] { LocalMachines(store).decideLocalConnection(root, id, true); });
    rejects([&] { operation(a, "read_file", path); });
    const auto originalRun = a;
    const auto sessionA = sessionTasks.at(originalRun.threadId);
    model.decideNext = [&](const ModelInput& input) {
        if (!input.event.at("turn").empty()) return reply("Queued");
        return Decision{"send_to_task",
                        {{"taskId", sessionA},
                         {"generation", Tasks(store).task(sessionA).task.generation},
                         {"instruction", "Continue in this Session"}},
                        {}};
    };
    ConversationIntake(store).receive(localOwner, intake("release", ""), std::to_string(++count), "Continue in this Session");
    runtime.runConversations();
    t3.observeRun = [&](const RunRef& run) { return run.runId == originalRun.runId ? finished() : Observation{}; };
    for (int i = 0; i < 5; ++i) runtime.tick();
    for (const auto& row : TaskList(store).activeTasks("release")) {
        const auto& active = row.task.activeRun;
        if (active && active->ref.threadId == originalRun.threadId) a = active->ref;
    }
    check(a.runId != originalRun.runId, "Fixture did not start a follow-up Run in Session A");
    LocalMachines(store).decideLocalConnection(owner, id, true);
    rejects([&] { operation(originalRun, "read_file", path); });
    check(operation(a, "read_file", path).at("text") == "fixture text", "Wrong machine data");
    rejects([&] { operation(a, "read_file", path + ".forbidden"); });
    rejects([&] { operation(a, "list_directory", path); });
    rejects([&] { operation(b, "read_file", path); });
    rejects([&] { operation(peer, "read_file", path); });
    turn("release", {"run_local_machine_operation", args(a), {}}, false);
    const auto original = path + ".original";
    std::filesystem::rename(path, original);
    std::filesystem::create_symlink(original, path);
    rejects([&] { operation(a, "read_file", path); });
    std::filesystem::remove(path);
    std::filesystem::rename(original, path);
    LocalMachines(store).disconnectLocalConnection(owner, id);
    rejects([&] { operation(a, "read_file", path); });
    turn("release", request(b), true);
    LocalMachines(store).decideLocalConnection(owner, LocalMachines(store).localConnections(owner).at(0).at("id"), false);
    rejects([&] { operation(b, "read_file", path); });
    check(policyRules.rules() == environments, "Local approval created reusable policy rules");
    T3Connections(store).connect("env", owner.id, 48123);
    bool unchanged = false;
    model.decideNext = [&](const ModelInput& input) {
        const auto& steps = input.event.at("turn");
        if (steps.empty()) return Decision{"list_connections", Json::object(), {}};
        unchanged = steps[0]["result"]["environments"] == Json::array({{{"environmentId", "env"}}});
        return reply("Chat is available");
    };
    ConversationIntake(store).receive(localOwner, intake("release", ""), std::to_string(++count), "List reusable environments");
    runtime.runConversations();
    check(unchanged, "Local connections added a reusable environment");
    check(Conversations(store).conversation("release").back()["data"]["text"] == "Chat is available", "Chat disabled after local decline");
}
}

int main() {
    try {
        attachmentEncoding();
        Temp temp;
        const auto path = temp.path / "notes";
        std::ofstream(path) << "fixture text";
        channels(temp.path / "channels.db");
        markdownDelivery(temp.path / "markdown-delivery.db");
        markdownFallbackDelivery(temp.path / "markdown-fallback.db");
        taskUpdates(temp.path / "task-updates.db");
        compactedContextIsWebScoped(temp.path / "compacted-context-scope.db");
        sessionEvidence(temp.path / "session-evidence.db");
        managersUseBotToolsInChannels(temp.path / "managers-channel-tools.db");
        taskQuestionChoices(temp.path / "task-question-choices.db");
        local(temp.path / "local.db", std::filesystem::canonical(path).string());
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
