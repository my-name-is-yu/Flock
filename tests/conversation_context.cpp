#include "flock/conversation_intake.hpp"
#include "support.hpp"
#include "flock/task_list.hpp"
#include "flock/task_history.hpp"
#include "flock/notifications.hpp"
#include "flock/tasks.hpp"
#include "flock/conversations.hpp"
#include "flock/person.hpp"
#include "flock/policy_rules.hpp"
#include "flock/secret_ref.hpp"
#include "flock/secret_requests.hpp"
#include "flock/command.hpp"
#include "flock/decision.hpp"
#include "flock/json.hpp"
#include "flock/model.hpp"
#include "flock/run_ref.hpp"
#include "flock/runtime.hpp"
#include "flock/runtime_options.hpp"
#include "flock/store.hpp"
#include "flock/t3.hpp"
#include "flock/t3_command.hpp"
#include "flock/task.hpp"
#include "flock/task_interaction.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <thread>
#include <future>
#include <atomic>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <unistd.h>

using namespace flockv0;

namespace {
constexpr std::size_t maxBytes = 192'000, maxExpandedBytes = 65'536;
void require(bool value, const std::string& message) {
    if (!value) throw std::runtime_error(message);
}

struct SessionService : T3 {
    std::vector<Command> commands;
    std::set<std::string> interrupts;
    std::map<std::string, Observation> observations;
    std::map<std::string, RunRef> runs;
    bool loseReceipt = false;
    std::function<void()> onObserve;

    std::string authGeneration(const std::string&, const Json&) override { return "test"; }
    Delivery send(const Command& command) override {
        if (command.tool == CommandTool::answer_session_question)
            return {Delivery::Kind::NotAccepted, {}, "Answer definitely unsent", true};
        commands.push_back(command);
        auto suffix = std::to_string(commands.size());
        RunRef run{command.tool == CommandTool::delegate ? "thread-" + suffix : command.target.threadId, "run-" + suffix, "link-" + suffix};
        require(runs.emplace(command.actionId, run).second, "duplicate T3 dispatch");
        if (std::exchange(loseReceipt, false)) return {Delivery::Kind::Unknown, {}, {}};
        return {Delivery::Kind::Accepted, run, {}};
    }
    Delivery reconcile(const Command& command) override {
        const auto sent = std::ranges::find(commands, command.actionId, &Command::actionId);
        require(sent != commands.end() && sent->instruction == command.instruction, "reconciliation changed the dispatched instruction");
        return {Delivery::Kind::Accepted, runs.at(command.actionId), {}};
    }
    Observation observe(const std::string&, const Json&, const RunRef& run) override {
        if (auto callback = std::exchange(onObserve, {})) callback();
        return observations[run.runId];
    }
    InterruptOutcome interrupt(const std::string&, const Json&, const RunRef& run) override {
        interrupts.insert(run.runId);
        return InterruptOutcome::Requested;
    }
    void finish(std::string run, std::string report, std::string status = "completed") {
        auto& observation = observations[run];
        observation.kind = Observation::Kind::Finished;
        observation.status = std::move(status);
        observation.report = std::move(report);
    }
};

struct Bot : Model {
    Decision action;
    Json history, result;
    std::function<Decision(const ModelInput&)> conversation;
    ModelTurn decide(const ModelInput& input) override { return {{choose(input)}}; }
    Decision choose(const ModelInput& input) {
        if (input.event.at("kind") != "conversation_turn") throw std::runtime_error("Unexpected task decision: " + input.event.dump());
        history = input.history;
        if (conversation) return conversation(input);
        if (input.event.contains("sessionWake")) {
            if (input.event.contains("task") && input.event.at("turn").empty() && input.event.at("sessionWake").at("reason") == "finished")
                return {"complete_task", {{"taskId", input.event.at("task").at("taskId")}, {"report", "The work finished"}},
                        "Close the finished task"};
            return {"reply", {{"text", "The work finished"}}, "Tell the person"};
        }
        if (!action.tool.empty())
            require(std::ranges::find(input.tools, action.tool) != input.tools.end(), "tool missing from conversation runtime");
        if (input.event.at("turn").empty() && !action.tool.empty()) return action;
        if (!input.event.at("turn").empty()) result = input.event.at("turn").back().at("result");
        return {"reply", {{"text", "Received"}}, "Acknowledge the turn"};
    }
};

struct Fixture {
    flockv0::test::TemporaryDirectory scratch;
    std::filesystem::path dir;
    Bot bot;
    SessionService t3;
    int sequence = 0;
    Seconds now = unixTime();
    std::unique_ptr<Store> store;
    std::unique_ptr<Runtime> runtime;
    explicit Fixture() {
        dir = scratch.path;
        restart();
    }
    ~Fixture() {
        runtime.reset();
        store.reset();
    }
    void restart() {
        runtime.reset();
        store.reset();
        store = std::make_unique<Store>(dir / "state.db");
        RuntimeOptions options;
        options.clock = [this] { return now; };
        runtime = std::make_unique<Runtime>(*store, bot, t3, [](auto) { return std::string{}; }, options);
    }
    Id turn(std::string text, std::string tool = {}, Json args = Json::object()) {
        bot.action = {tool, args, "Execute the requested operation"};
        bot.result = nullptr;
        auto receipt = ConversationIntake(*store).receive({"owner", true}, {"bot", "", "env", "project", Json::object()},
                                                          std::to_string(++sequence), text);
        runtime->runConversations();
        return receipt.at("messageId");
    }
    Json call(std::string tool, Json args) {
        turn(tool, tool, std::move(args));
        require(bot.result.is_object() && bot.result.value("ok", false), tool + " failed: " + bot.result.dump());
        return bot.result;
    }
    Id start(std::string request) { return call("start_session", {{"request", std::move(request)}}).at("taskId"); }
    void cancel(Id task) { call("cancel_task", {{"taskId", task}, {"reason", "Not needed"}}); }
    void ticks(int count) {
        for (int i = 0; i < count; ++i) runtime->tick();
    }
};

void taskLaunchHonorsNeverAndProtectedText() {
    Fixture f;
    PolicyRules policyRules{*f.store};
    SecretRequests secretRequests{*f.store};
    const Person owner{"owner", true};
    policyRules.changeNeverRule(owner, Action::environment_launch, "env", true);
    f.turn("Start the notes", "start_session", {{"request", "Collect the release notes"}});
    require(f.bot.result.at("ok") == false && f.t3.commands.empty() && TaskList(*f.store).tasks("bot").empty(),
            "denied task launch reached T3 or saved a task");
    policyRules.changeNeverRule(owner, Action::environment_launch, "env", false);
    const std::string secret = "credential-registered-before-launch";
    secretRequests.submitSecret(owner, "bot", secretRequests.requestSecret("bot", {"release-credential"}), secret);
    f.turn("Start the notes", "start_session", {{"request", "Collect the release notes " + secret}});
    require(f.bot.result.at("ok") == false && f.t3.commands.empty(), "protected text reached a Session prompt");
    const auto task = f.start("Collect the release notes");
    require(f.t3.commands.size() == 1 && f.t3.commands[0].instruction.find("Collect the release notes") != std::string::npos &&
                Tasks(*f.store).task(task).sessions.at(0).status == TaskSessionStatus::running,
            "the allowed task did not reach T3 in the same turn");
}

void expansionRedactsBeforeSearchAndPaging() {
    Fixture f;
    const std::string secret = "secret-value-for-compaction";
    const std::string prefix(1995, 'x');
    const auto original = f.turn(prefix + secret + " tail");
    const auto compacted = f.call("compact_conversation", {{"endMessageId", original}, {"summary", "Notes: " + secret}});
    const auto compaction = compacted.at("compaction").at("compactionId");
    SecretRequests secretRequests{*f.store};
    secretRequests.submitSecret({"owner", true}, "bot", secretRequests.requestSecret("bot", {"context-credential"}), secret);
    const auto first = f.call("expand_context", {{"compactionId", compaction}, {"startMessageId", original}});
    const auto second = f.call("expand_context", {{"cursor", first.at("nextCursor")}});
    require(first.at("messages").at(0).at("text").get<std::string>() + second.at("messages").at(0).at("text").get<std::string>() ==
                prefix + "[redacted] tail",
            "paging split the protected value before redaction");
    require(f.bot.history.front().at("summary") == "Notes: [redacted]", "protected value reached the compacted model history");
    require(f.call("expand_context", {{"compactionId", compaction}, {"query", "value-for-compaction"}}).at("messages").empty(),
            "expansion search matched a fragment of the protected value");
}

void expansionRejectsStaleCursors() {
    Fixture f;
    const std::string secret = "fixture-" + std::string(64, 'k');
    const std::string instruction = " DO-NOT-PUBLISH ";
    const auto originalText = secret + std::string(1928, 'x') + "根" + instruction + std::string(2500, 'y');
    const auto original = f.turn(originalText);
    const auto saved = f.call("compact_conversation", {{"endMessageId", original}, {"summary", "Keep the instruction"}});
    const auto compaction = saved.at("compaction").at("compactionId");
    const Json range{{"compactionId", compaction}, {"startMessageId", original}, {"endMessageId", original}};
    const auto first = f.call("expand_context", range);
    auto continuation = range;
    continuation["cursor"] = first.at("nextCursor");
    f.restart();
    const auto text = [](const Json& page) { return page.at("messages").at(0).at("text").get<std::string>(); };
    const auto continued = text(f.call("expand_context", continuation));
    require(!continued.empty() && std::string_view(originalText).substr(text(first).size()).starts_with(continued),
            "An unchanged projection did not resume after restart");

    bool checked = false;
    f.bot.conversation = [&](const ModelInput& input) -> Decision {
        const auto& steps = input.event.at("turn");
        if (steps.empty()) return {"expand_context", range, "Read the first page"};
        if (steps.size() == 1) {
            SecretRequests secretRequests{*f.store};
            secretRequests.submitSecret({"owner", true}, "bot", secretRequests.requestSecret("bot", {"paging-fixture"}), secret);
            return {"expand_context", continuation, "Continue the first page"};
        }
        require(steps.at(0).at("result").at("cursorStale") == true && !steps.at(0).at("result").contains("messages") &&
                    steps.at(1).at("result").at("ok") == false,
                "A saved page was replayed after the active redaction view changed");
        checked = true;
        return {"reply", {{"text", "I will start a fresh read"}}, "Acknowledge the stale cursor"};
    };
    f.turn("Detect redaction changes within the turn");
    f.bot.conversation = {};
    require(checked, "The test did not reach the model with the stale page");
    f.turn("Continue the saved expansion", "expand_context", continuation);
    require(f.bot.result.at("ok") == false && !f.bot.result.contains("messages"),
            "A cursor from a different redaction view returned a page");
    const auto redacted = f.call("expand_context", range);
    continuation["cursor"] = redacted.at("nextCursor");
    const auto second = f.call("expand_context", continuation);
    const auto third =
        f.call("expand_context", {{"compactionId", compaction}, {"endMessageId", original}, {"cursor", second.at("nextCursor")}});
    require(text(redacted) + text(second) + text(third) ==
                    "[redacted]" + std::string(1928, 'x') + "根" + instruction + std::string(2500, 'y') &&
                redacted.at("nextCursor").is_number_integer(),
            "A fresh expansion skipped an instruction, included secret text, or embedded text in its reference");
}

void expansionCursorKeepsItsSearchRange() {
    Fixture f;
    f.turn("ALPHA evidence one");
    const auto lastMatch = f.turn("ALPHA evidence two");
    const auto boundary = f.turn("Unrelated entry at the end");
    f.call("compact_conversation", {{"endMessageId", boundary}, {"summary", "Collate the evidence"}});
    const auto first = f.call("expand_context", {{"query", "ALPHA"}, {"limit", 1}});
    const auto cursor = first.at("nextCursor");
    const auto wider = f.turn("ALPHA evidence added later");
    f.call("compact_conversation", {{"endMessageId", wider}, {"summary", "Collate the new evidence"}});
    f.turn("Continue with a smaller range", "expand_context", {{"cursor", cursor}, {"endMessageId", lastMatch}});
    require(f.bot.result.at("ok") == false, "A cursor accepted a smaller search range");
    const auto continued = f.call("expand_context", {{"cursor", cursor}});
    require(continued.at("messages").size() == 1 && continued.at("messages").at(0).at("messageId") == lastMatch &&
                !continued.contains("nextCursor"),
            "A cursor resumed a wider range or lost its search filter");
}

void overlapKeepsEachSearchFilter() {
    Fixture f;
    const auto message = f.turn("ALPHA BETA " + std::string(3000, 'x'));
    const auto end = f.turn("ALPHA detail");
    f.call("compact_conversation", {{"endMessageId", end}, {"summary", "Two searches"}});
    const auto alpha = f.call("expand_context", {{"query", "ALPHA"}});
    const auto beta = f.call("expand_context", {{"query", "BETA"}});
    require(alpha.at("messages") == beta.at("messages") && alpha.at("nextCursor") != beta.at("nextCursor"),
            "the fixture did not issue independent cursors for the overlapping search result");
    f.turn("Continue overlapping search", "expand_context", {{"cursor", alpha.at("nextCursor")}, {"query", "BETA"}});
    require(f.bot.result.at("ok") == false, "a cursor accepted a different search filter");
    const auto alphaPage = f.call("expand_context", {{"cursor", alpha.at("nextCursor")}});
    const auto betaPage = f.call("expand_context", {{"cursor", beta.at("nextCursor")}});
    require(alphaPage.at("messages").back().at("messageId") == end && betaPage.at("messages").size() == 1 &&
                betaPage.at("messages").at(0).at("messageId") == message,
            "the overlapping searches lost their own filters");
}

void freshSessionIncludesTheReferencedResult() {
    Fixture f;
    const auto sourceTask = f.start("Compare the options");
    f.t3.finish("run-1", "Option B must preserve the retry window");
    f.ticks(2);
    f.runtime->runConversations();
    const auto history = TaskHistory(*f.store).history(sourceTask);
    const auto report = std::ranges::find_if(history, [](const Json& item) { return item.at("kind") == "report"; });
    require(report != history.end() && Tasks(*f.store).task(sourceTask).state == TaskState::completed,
            "fixture did not save the source report or close its task");
    const Id task =
        f.call("start_session",
               {{"request", "Implement the chosen option"}, {"doneWhen", "Tests pass"}, {"sourceResultMessageId", report->at("id")}})
            .at("taskId");
    require(f.t3.commands.size() == 2 && f.t3.commands.back().instruction.find("Option B must preserve the retry window") != std::string::npos,
            "the new task lost the referenced result");
    f.call("send_to_task", {{"taskId", task}, {"newSession", true}, {"instruction", "Repeat checks with fresh context"}});
    const auto& next = f.t3.commands.back();
    const auto after = Tasks(*f.store).task(task);
    require(f.t3.commands.size() == 3 && next.tool == CommandTool::delegate &&
                next.instruction.find("Repeat checks with fresh context") != std::string::npos &&
                next.instruction.find("Option B must preserve the retry window") == std::string::npos,
            "the fresh Session got a result the Bot did not send");
    require(after.doneWhen == "Tests pass" && after.sessions.size() == 2 && after.sessions.back().threadId == "thread-3",
            "the fresh Session lost the task's criteria or was not added to the task");
}

void taskRequestKeepsEmbeddedNul() {
    Fixture f;
    std::string request(1, '\0');
    request += "Compare the bytes after the marker";
    const Id id = f.call("start_session", {{"request", request}, {"doneWhen", request}}).at("taskId");
    const auto task = taskJson(Tasks(*f.store).task(id));
    require(task["request"] == request && task["doneWhen"] == request, "task request changed when it was saved");
    require(f.t3.commands.size() == 1 &&
                f.t3.commands.front().instruction.find(request + "\n\nCompletion criteria:\n" + request) != std::string::npos,
            "task dispatch lost the request bytes after the marker");
}

void cancelStopsTheRunWithoutAlerts() {
    for (const auto status : {"interrupted", "failed"}) {
        Fixture f;
        const auto id = f.start("Implement feature");
        f.cancel(id);
        const auto cursor = Notifications(*f.store).notificationEventsSince(localOwner, {"bot"}, std::nullopt, {});
        f.ticks(2);
        f.t3.finish("run-1", "The Session ended", status);
        f.ticks(3);
        require(f.t3.interrupts.contains("run-1") && Tasks(*f.store).task(id).state == TaskState::cancelled,
                "cancelling did not stop the task's Run");
        const auto page = Notifications(*f.store).notificationEventsSince(localOwner, {"bot"}, cursor.through, cursor.scope);
        require(page.events.empty(), "a cancelled task alerted the person about its stopped Run");
    }
}

void sessionQuestionWakesTheBot() {
    Fixture f;
    const auto task = f.start("Ask for the output format");
    std::vector<std::string> reasons;
    Json question;
    f.bot.conversation = [&](const ModelInput& input) -> Decision {
        if (input.event.contains("sessionWake") && input.event.at("turn").empty()) {
            reasons.push_back(input.event.at("sessionWake").at("reason"));
            if (reasons.back() == "question") {
                question = input.event.at("task").at("sessions").at(0);
                return {"reply", {{"text", "Which format should it use?"}}, "Ask the person"};
            }
            return {"complete_task", {{"taskId", task}, {"report", "Used the default format"}}, "The Session finished"};
        }
        return {"reply", {{"text", "Noted"}}, "Tell the person"};
    };
    auto& run = f.t3.observations["run-1"];
    run.kind = Observation::Kind::Question;
    run.question = {"q", {{.id = "choice", .prompt = "Which format?"}}};
    f.ticks(2);
    f.runtime->runConversations();
    require(reasons == std::vector<std::string>{"question"} && question.at("status") == "question" &&
                question.at("question").dump().find("Which format?") != std::string::npos && f.t3.commands.size() == 1 &&
                Tasks(*f.store).task(task).sessions.at(0).status == TaskSessionStatus::question,
            "a Session question did not reach the Bot as the Session asked it");
    f.t3.finish("run-1", "Used the default format");
    f.ticks(3);
    f.runtime->runConversations();
    require(reasons == std::vector<std::string>{"question", "finished"} && Tasks(*f.store).task(task).state == TaskState::completed &&
                f.t3.commands.size() == 1,
            "the finished Run did not wake the conversation and close the task");
}

void scopedCompactionPages() {
    Fixture f;
    std::string original;
    // Control characters grow sixfold in JSON, so one message of ordinary size spans several evidence pages.
    while (original.size() + 16 < 15'900) original += "根\x01\x01\x01\x01\x01\x01\x01\x01";
    const Id first = f.turn(original);
    const Id end = f.turn("Boundary");
    const auto summary = f.call("compact_conversation", {{"endMessageId", end}, {"summary", "Keep the original evidence"}});
    require(summary["compaction"]["originalCount"] == 3, "summary counted messages outside its boundary");
    f.bot.action = {"expand_context", {{"compactionId", summary["compaction"]["compactionId"]}}, "Look up original evidence"};
    ConversationIntake(*f.store).receive({"owner", true}, {"other", "", "env", "project", Json::object()}, "read",
                                         "Read first Bot's evidence");
    f.runtime->runConversations();
    require(f.bot.result.at("ok") == false && f.bot.history.empty(), "compaction crossed Bot histories");
    std::string replay;
    Json args = {{"startMessageId", first}, {"endMessageId", first}, {"limit", 1}};
    while (true) {
        const auto page = f.call("expand_context", args);
        require(page.dump().size() <= maxExpandedBytes && page.at("messages").size() == 1 && page["messages"][0]["messageId"] == first,
                "escaped evidence exceeded its byte or item cap");
        const auto chunk = page["messages"][0]["text"].get<std::string>();
        require(!chunk.empty() && replay.size() + chunk.size() <= original.size(), "non-advancing evidence cursor");
        replay += chunk;
        if (!page.contains("nextCursor")) break;
        args["cursor"] = page.at("nextCursor");
    }
    require(replay == original, "UTF-8 cursor skipped or duplicated original bytes");

    int calls = 0;
    bool reviewed = false;
    f.bot.conversation = [&](const ModelInput& input) -> Decision {
        const auto& steps = input.event.at("turn");
        std::size_t expanded = 0;
        for (const auto& step : steps) {
            const auto& result = step.at("result");
            if (result.contains("messages")) expanded += result.dump().size();
        }
        require(expanded <= maxExpandedBytes && expanded + input.history.dump().size() <= maxBytes,
                "expansions accumulated beyond model context budget");
        if (steps.empty() || !steps.front()["result"].value("evidenceOmitted", false)) {
            require(++calls <= 40, "repeated expansions never left the evidence budget");
            return {"expand_context", {{"startMessageId", first}, {"endMessageId", first}}, "Read original evidence"};
        }
        require(steps.back()["result"].contains("messages"), "bounded context lost the latest requested evidence");
        reviewed = true;
        return {"reply", {{"text", "Reviewed"}}, "Finish"};
    };
    f.turn("Read several pages");
    require(calls > 1 && reviewed, "multi-step expansion did not respect the evidence budget");
}

void historyKeepsWholeEntriesWithinItsBudget() {
    Fixture f;
    std::string original;
    constexpr std::size_t filler = 15'000;
    while (original.size() + 16 < filler) original += "根拠\n\t\"\\\x01";
    const Id target = f.turn(original);
    for (std::size_t used = filler; used + filler < maxBytes; used += filler) f.turn(std::string(filler, 'x'));
    f.turn("Inspect history near its byte limit");
    const auto& history = f.bot.history;
    // Entries that no longer fit are dropped whole, so the kept history does not change between turns until the start
    // moves again.
    require(!history.empty() && history.dump().size() <= maxBytes, "history exceeded its serialized byte budget");
    require(std::ranges::none_of(history, [&](const Json& entry) { return entry["messageId"] == target; }),
            "history kept a cut copy of an entry that did not fit");
    for (const auto& entry : history)
        if (entry.value("role", "") == "user")
            require(entry.at("text").get<std::string>().size() == filler || entry.at("text") == "Inspect history near its byte limit",
                    "history cut the text of a kept entry");
}

void compactConversationAcrossRestart() {
    Fixture f;
    const std::string original = "Keep the original instruction and release checksum";
    const auto first = f.turn(original);
    const auto end = f.turn("Evidence " + std::string(3400, 'x'));
    f.turn("Newer direction");
    const auto compact = f.call("compact_conversation", {{"endMessageId", end}, {"summary", "Keep the tested revision."}});
    f.restart();
    f.turn("Inspect history");
    require(f.bot.history.front().at("compactionId") == compact["compaction"]["compactionId"] &&
                f.bot.history.front().at("startMessageId") == first && f.bot.history.front().at("endMessageId") == end &&
                f.bot.history.dump().find("Newer direction") != std::string::npos &&
                f.bot.history.dump().find(original) == std::string::npos,
            "model history does not respect compaction");
    require(Conversations(*f.store).conversation("bot").dump().find(original) != std::string::npos, "audit history was lost");
    auto expanded = f.call("expand_context", {{"query", "release checksum"}, {"limit", 100}});
    require(expanded.at("messages").size() == 1 && expanded["messages"][0]["text"] == original, "missing original evidence");
    expanded = f.call("expand_context", {{"compactionId", compact["compaction"]["compactionId"]}, {"startMessageId", end}});
    require(expanded.dump().size() <= maxExpandedBytes && expanded.contains("nextCursor") &&
                expanded.at("messages").at(0).at("messageId") == end,
            "unbounded expansion or missing cursor");
    f.turn("Invalid boundary", "compact_conversation", {{"endMessageId", first}, {"summary", "Discard coverage"}});
    require(f.bot.result.at("ok") == false, "accepted shrinking boundary");
    f.turn("Same boundary", "compact_conversation", {{"endMessageId", end}, {"summary", std::string(3200, 'z')}});
    require(f.bot.result.at("ok") == false && Conversations(*f.store).compactions("bot").size() == 1 &&
                Conversations(*f.store).compactions("bot").at(0) == compact.at("compaction"),
            "A same-boundary summary replaced the durable compaction");
    const auto nextBoundary = f.turn("New evidence to include");
    const auto advanced = f.call("compact_conversation", {{"endMessageId", nextBoundary}, {"summary", "Include newer evidence"}});
    require(advanced.at("compaction").at("endMessageId") == nextBoundary && Conversations(*f.store).compactions("bot").size() == 2,
            "a valid compaction did not advance coverage");
}
}

void wakeHistoryStaysOnItsTask() {
    Fixture f;
    const Id first = f.turn("Please compare option A", "start_session", {{"request", "Compare option A"}});
    const Id taskA = f.bot.result.at("taskId");
    f.turn("Please compare option B", "start_session", {{"request", "Compare option B"}});
    require(first > 0 && f.t3.commands.size() == 2, "fixture did not start both tasks");
    f.t3.finish("run-2", "Report B says no");
    f.ticks(3);
    f.runtime->runConversations();
    f.turn("Unrelated note about lunch");
    Json wakeHistory;
    std::string wakeScope;
    f.bot.conversation = [&](const ModelInput& input) -> Decision {
        if (input.event.contains("sessionWake") && input.event.at("turn").empty()) {
            wakeHistory = input.history;
            wakeScope = input.cacheScope;
            return {"complete_task", {{"taskId", taskA}, {"report", "A is done"}}, "Close the finished task"};
        }
        return {"reply", {{"text", "Noted"}}, "Tell the person"};
    };
    f.t3.finish("run-1", "Report A says yes");
    f.ticks(3);
    f.runtime->runConversations();
    const auto wake = wakeHistory.dump();
    require(wake.find("Please compare option A") != std::string::npos && wake.find("Report A says yes") != std::string::npos,
            "the wake lost its own task's request or report: " + wake);
    require(wake.find("Report B says no") == std::string::npos && wake.find("Please compare option B") == std::string::npos &&
                wake.find("Unrelated note about lunch") == std::string::npos,
            "the wake history carried other work: " + wake);
    require(wakeScope.find("task") != std::string::npos, "the wake shared the person conversation's cache scope");
    f.bot.conversation = {};
    f.turn("What is next?");
    const auto person = f.bot.history.dump();
    require(person.find("Unrelated note about lunch") != std::string::npos && person.find("Please compare option B") != std::string::npos,
            "the person conversation lost its own messages: " + person);
    require(person.find("Report A says yes") == std::string::npos && person.find("Report B says no") == std::string::npos,
            "the person conversation carried Session reports: " + person);
}

void wakeRunsBesidePersonTurn() {
    Fixture f;
    const auto task = f.start("Compare option A");
    std::promise<void> entered, release;
    auto released = release.get_future().share();
    std::atomic<bool> holding = false, wakeRan = false, personDone = false;
    f.bot.conversation = [&](const ModelInput& input) -> Decision {
        if (input.event.contains("sessionWake")) {
            if (!input.event.at("turn").empty()) return {"reply", {{"text", "Closed"}}, "Tell the person"};
            wakeRan = true;
            return {"complete_task", {{"taskId", task}, {"report", "A is done"}}, "Close the finished task"};
        }
        if (input.event.at("turn").empty() && !holding.exchange(true)) {
            entered.set_value();
            released.wait();
        }
        personDone = true;
        return {"reply", {{"text", "Noted"}}, "Tell the person"};
    };
    ConversationIntake(*f.store).receive({"owner", true}, {"bot", "", "env", "project", Json::object()}, "hold", "Think it over slowly");
    f.runtime->tickConcurrent();
    require(entered.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready, "the person turn did not start");
    f.t3.finish("run-1", "Report A says yes");
    for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
         Tasks(*f.store).task(task).state != TaskState::completed && std::chrono::steady_clock::now() < deadline;
         std::this_thread::sleep_for(std::chrono::milliseconds(2)))
        f.runtime->tickConcurrent();
    const bool closedWhileHeld = Tasks(*f.store).task(task).state == TaskState::completed && !personDone;
    release.set_value();
    for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5); !personDone && std::chrono::steady_clock::now() < deadline;
         std::this_thread::sleep_for(std::chrono::milliseconds(2)))
        f.runtime->tickConcurrent();
    f.runtime->requestStop();
    f.runtime.reset();
    require(wakeRan && closedWhileHeld, "a task wake waited behind an unrelated person turn");
    require(personDone, "the held person turn did not finish");
}

void wakeKeepsSharedFollowUpAndCannotCompact() {
    Fixture f;
    const auto taskA = f.start("Compare option A");
    const auto taskB = f.start("Compare option B");
    Json wakeHistory, compactResult;
    f.bot.conversation = [&](const ModelInput& input) -> Decision {
        const auto& turn = input.event.at("turn");
        if (input.event.contains("sessionWake")) {
            if (input.event.at("task").at("taskId") != taskA || f.t3.commands.size() < 4)
                return {"reply", {{"text", "Waiting"}}, "Keep the task open"};
            if (turn.empty()) {
                wakeHistory = input.history;
                return {"compact_conversation", {{"endMessageId", 1}, {"summary", "Everything so far"}}, "Shrink history"};
            }
            compactResult = turn.back().at("result");
            return {"reply", {{"text", "Done"}}, "Tell the person"};
        }
        if (turn.empty()) return {"send_to_task", {{"taskId", taskA}, {"instruction", "Use CSV"}}, "Tell A"};
        if (turn.size() == 1) return {"send_to_task", {{"taskId", taskB}, {"instruction", "Use CSV"}}, "Tell B"};
        return {"reply", {{"text", "Both will use CSV"}}, "Tell the person"};
    };
    f.t3.finish("run-1", "Report A");
    f.t3.finish("run-2", "Report B");
    f.ticks(3);
    f.runtime->runConversations();
    ConversationIntake(*f.store).receive({"owner", true}, {"bot", "", "env", "project", Json::object()}, "csv", "Both should use CSV");
    f.runtime->runConversations();
    require(f.t3.commands.size() == 4, "the follow-up did not reach both tasks");
    f.t3.finish(f.t3.runs.at(f.t3.commands.at(2).actionId).runId, "Report A with CSV");
    f.ticks(3);
    f.runtime->runConversations();
    require(wakeHistory.dump().find("Both should use CSV") != std::string::npos,
            "the wake lost a follow-up that also went to another task: " + wakeHistory.dump());
    require(compactResult.value("ok", true) == false, "a wake compacted the whole conversation: " + compactResult.dump());
}

void wakeIgnoresPersonCompaction() {
    Fixture f;
    const auto task = f.start("Compare option A");
    f.bot.conversation = [&](const ModelInput& input) -> Decision {
        if (input.event.contains("sessionWake")) return {"reply", {{"text", "Still working"}}, "Keep the task open"};
        return {"reply", {{"text", "Noted"}}, "Tell the person"};
    };
    f.t3.finish("run-1", "First report about option A");
    f.ticks(3);
    f.runtime->runConversations();
    f.bot.conversation = {};
    f.turn("Another note");
    const auto summary = f.call("compact_conversation", {{"endMessageId", f.bot.history.back().at("messageId")}, {"summary", "Earlier talk"}});
    f.call("send_to_task", {{"taskId", task}, {"instruction", "Check once more"}});
    f.t3.finish(f.t3.runs.at(f.t3.commands.back().actionId).runId, "Second report about option A");
    f.ticks(3);
    f.runtime->runConversations();
    const auto wake = f.bot.history.dump();
    require(summary.value("ok", false) && wake.find("First report about option A") != std::string::npos &&
                wake.find("Second report about option A") != std::string::npos &&
                wake.find("Earlier talk") == std::string::npos,
            "a person compaction hid a task's own history from its wake: " + wake);
}

int main() {
    try {
        taskLaunchHonorsNeverAndProtectedText();
        expansionRedactsBeforeSearchAndPaging();
        expansionRejectsStaleCursors();
        expansionCursorKeepsItsSearchRange();
        overlapKeepsEachSearchFilter();
        freshSessionIncludesTheReferencedResult();
        taskRequestKeepsEmbeddedNul();
        cancelStopsTheRunWithoutAlerts();
        sessionQuestionWakesTheBot();
        wakeHistoryStaysOnItsTask();
        wakeRunsBesidePersonTurn();
        wakeKeepsSharedFollowUpAndCannotCompact();
        wakeIgnoresPersonCompaction();
        scopedCompactionPages();
        historyKeepsWholeEntriesWithinItsBudget();
        compactConversationAcrossRestart();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
