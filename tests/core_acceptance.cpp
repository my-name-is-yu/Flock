#include "flock/bot_lifecycle.hpp"
#include "support.hpp"
#include "flock/conversation_intake.hpp"
#include "flock/task_control.hpp"
#include "flock/task_history.hpp"
#include "flock/task_list.hpp"
#include "flock/notifications.hpp"
#include "flock/secret_ref.hpp"
#include "flock/tasks.hpp"
#include "flock/automations.hpp"
#include "flock/conversations.hpp"
#include "flock/board_inbox.hpp"
#include "flock/t3_connection.hpp"
#include "task_history.hpp"
#include "flock/command.hpp"
#include "flock/decision.hpp"
#include "flock/intake.hpp"
#include "flock/json.hpp"
#include "flock/model.hpp"
#include "flock/model_error.hpp"
#include "flock/person.hpp"
#include "flock/bot_access.hpp"
#include "flock/policy_rules.hpp"
#include "flock/secret_requests.hpp"
#include "flock/run_ref.hpp"
#include "flock/run_report.hpp"
#include "flock/runtime.hpp"
#include "flock/runtime_options.hpp"
#include "flock/store.hpp"
#include "flock/store_options.hpp"
#include "flock/t3.hpp"
#include "flock/t3_command.hpp"
#include "flock/t3_session.hpp"
#include "flock/task.hpp"
#include "flock/task_interaction.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iostream>
#include <map>
#include <thread>
#include <utility>
#include <sqlite3.h>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include <unistd.h>

using namespace flockv0;
using flockv0::test::lastTaskEvent;

namespace {
using flockv0::test::check;

struct Script : Model {
    std::function<Decision(const ModelInput&)> script;
    int calls = 0;
    ModelTurn decide(const ModelInput& input) override {
        ++calls;
        return {{script(input)}};
    }
};

struct SimulatedT3 : T3 {
    int launches = 0, follows = 0, selectedStarts = 0, replies = 0, interrupts = 0, reconciles = 0, reads = 0, polls = 0;
    std::string generation = "same-oauth-session";
    bool loseAcknowledgement = false;
    bool delayLaunchRunId = false;
    bool failNextAnswerRead = false;
    bool hasReconciledRun = true;
    std::optional<Delivery> nextAnswerOutcome, nextWorkOutcome, reconciledAnswerOutcome;
    Delivery unconfirmedDelivery;
    std::string expectedBranch = "main";
    std::map<std::string, Observation> runs;
    std::map<std::string, RunRef> assignments;
    std::vector<Command> seen, recovery;
    std::vector<ReadRequest> readRequests;
    std::vector<Excerpt> historyPages;
    std::function<void()> beforeRead;
    std::function<void()> beforeAttachmentAuthorization;
    std::vector<RunRef> interruptedRuns;
    std::map<std::string, std::vector<T3Project>, std::less<>> projectsByEnvironment;
    std::function<void()> onPreflight;
    std::function<bool(const Command&)> rejectWork;
    std::function<void()> beforeWorkAcknowledgement;
    std::vector<T3Project> projects(std::string_view environment) override {
        const auto found = projectsByEnvironment.find(environment);
        return found == projectsByEnvironment.end() ? std::vector<T3Project>{{"p", "Fixture project", {}}} : found->second;
    }
    std::string authGeneration(const std::string&, const Json&) override { return generation; }
    std::optional<Delivery> preflight(const Command&) override {
        if (onPreflight) onPreflight();
        return std::nullopt;
    }
    Delivery send(const Command& cmd, const SendAuthorization& authorizeAfterStaging) override {
        if (cmd.attachments.empty()) return send(cmd);
        if (auto callback = std::exchange(beforeAttachmentAuthorization, {})) callback();
        if (!authorizeAfterStaging())
            return {.kind = Delivery::Kind::Settings,
                    .detail = "Attachment authorization changed before delivery",
                    .definitelyUnsent = true,
                    .noAutomaticRetry = true};
        return send(cmd);
    }
    Delivery send(const Command& cmd) override {
        seen.push_back(cmd);
        check(cmd.authGeneration == generation, "OAuth generation missing from committed send");
        if (cmd.tool == CommandTool::answer_session_question) {
            if (std::exchange(failNextAnswerRead, false)) return {Delivery::Kind::Unknown, {}, "T3 question read failed", true};
            if (auto outcome = std::exchange(nextAnswerOutcome, std::nullopt)) return *outcome;
            ++replies;
            check(cmd.questionId == "branch-question" && cmd.answers["branch"] == expectedBranch, "wrong T3 answer");
            runs.at(cmd.target.runId) = {};
            if (std::exchange(loseAcknowledgement, false)) return {};
            return {Delivery::Kind::Accepted, cmd.target, {}};
        }
        check(cmd.instruction.find("[Flock action ID: " + cmd.actionId + "]") != std::string::npos, "missing full action marker");
        if (auto outcome = std::exchange(nextWorkOutcome, std::nullopt)) return *outcome;
        if (rejectWork && rejectWork(cmd))
            return {Delivery::Kind::NotAccepted, {}, "The provisioned specialist worktree does not match the saved commit", true};
        const auto serial = launches + follows + selectedStarts + 1;
        RunRef run{"thread-" + std::to_string(launches + 1), "run-" + std::to_string(serial), "https://t3.test/thread"};
        if (cmd.tool == CommandTool::delegate)
            ++launches;
        else {
            if (cmd.tool == CommandTool::start_in_session) {
                check(!cmd.target.threadId.empty() && cmd.target.runId.empty(), "invalid selected Session target");
                ++selectedStarts;
            } else {
                check(cmd.tool == CommandTool::message_session && !cmd.target.threadId.empty(), "invalid follow-up target");
                ++follows;
            }
            run.threadId = cmd.target.threadId;
        }
        runs.emplace(run.runId, Observation{});
        check(assignments.emplace(cmd.actionId, run).second, "duplicated action");
        if (auto callback = std::exchange(beforeWorkAcknowledgement, {})) callback();
        if (std::exchange(loseAcknowledgement, false)) return {};
        if (cmd.tool == CommandTool::delegate && std::exchange(delayLaunchRunId, false))
            return {Delivery::Kind::Unknown, {run.threadId, {}, run.link}, "Run ID pending"};
        return {Delivery::Kind::Accepted, run, {}};
    }
    Delivery reconcile(const Command& cmd) override {
        ++reconciles;
        recovery.push_back(cmd);
        if (cmd.tool == CommandTool::answer_session_question) {
            if (reconciledAnswerOutcome) return *reconciledAnswerOutcome;
            if (runs.at(cmd.target.runId).kind == Observation::Kind::Running) return {Delivery::Kind::Accepted, {}, {}};
        }
        if (!hasReconciledRun || !assignments.contains(cmd.actionId)) return unconfirmedDelivery;
        return {Delivery::Kind::Accepted, assignments.at(cmd.actionId), {}};
    }
    Observation observe(const std::string&, const Json&, const RunRef& ref) override {
        ++polls;
        return runs.at(ref.runId);
    }
    InterruptOutcome interrupt(const std::string&, const Json&, const RunRef& ref) override {
        check(runs.contains(ref.runId), "interrupted unrelated Run");
        // Like T3, a repeated interrupt finds the Run already stopped.
        if (std::ranges::find(interruptedRuns, ref.runId, &RunRef::runId) != interruptedRuns.end()) return InterruptOutcome::AlreadyTerminal;
        interruptedRuns.push_back(ref);
        ++interrupts;
        return InterruptOutcome::Requested;
    }
    Excerpt read(const ReadRequest& req) override {
        const bool reported =
            std::any_of(runs.begin(), runs.end(), [&](const auto& entry) { return entry.second.resultRunId == req.runId; });
        const bool knownSession = req.wholeSession && req.runId.empty() && std::ranges::any_of(assignments, [&](const auto& entry) {
                                      return entry.second.threadId == req.threadId;
                                  });
        check(knownSession || (!req.runId.empty() && (runs.contains(req.runId) || reported)), "read unrelated Session or Run");
        readRequests.push_back(req);
        ++reads;
        if (beforeRead) beforeRead();
        if (!historyPages.empty()) return historyPages.at(reads - 1);
        return {reads == 1 ? "commit wanted, updates enabled" : "RSS 25 MiB",
                req.threadId,
                req.runId,
                "item-" + std::to_string(reads),
                "next",
                100,
                reads == 1};
    }
    void question(std::string run) {
        runs.at(run).kind = Observation::Kind::Question;
        runs.at(run).question = {"branch-question",
                                 {{.id = "branch",
                                   .prompt = "Which branch?",
                                   .freeform = false,
                                   .options = {{"Main branch", "main"}, {"Development branch", "dev"}}}}};
    }
    void external(std::string run) {
        runs.at(run).kind = Observation::Kind::ExternalInput;
        runs.at(run).status = "Approval is waiting in T3";
    }
    void finish(std::string run, std::string status = "completed", bool settled = true) {
        auto& observation = runs.at(run);
        observation.kind = settled ? Observation::Kind::Finished : Observation::Kind::Settling;
        observation.status = std::move(status);
        observation.report = "checked";
        observation.resultRunId = observation.status == "failed" ? run : run + "-result";
        observation.itemId = "final-answer";
    }
};

struct Fixture {
    flockv0::test::TemporaryDirectory scratch;
    std::filesystem::path directory;
    std::unique_ptr<Store> store;
    std::unique_ptr<Runtime> runtime;
    SimulatedT3 t3;
    Script model;
    Seconds now = unixTime();
    bool requireT3Connection;
    IntakeResolver intake;
    Id taskId = 0;
    std::vector<Json> wakes;

    explicit Fixture(bool requireConnection = false) : requireT3Connection(requireConnection) {
        directory = scratch.path;
        restart();
    }
    ~Fixture() {
        runtime.reset();
        store.reset();
    }
    void restart() {
        runtime.reset();
        store = std::make_unique<Store>(directory / "state.db", StoreOptions{.memorySeed = [](std::string_view) { return std::string{}; }});
        RuntimeOptions options{[&] { return now; }};
        options.requireT3Connection = requireT3Connection;
        options.intake = intake;
        runtime = std::make_unique<Runtime>(*store, model, t3, [](std::string_view) { return std::string{}; }, std::move(options));
    }
    Json say(std::string_view key, std::string_view text) {
        const auto routing = intake ? intake("alpha", text) : Intake{"alpha", "", "e", "p"};
        auto receipt = ConversationIntake(*store).receive(localOwner, routing, std::string(key), std::string(text));
        runtime->runConversations();
        return receipt;
    }
    // Starts a task with start_session in the turn of one message, and returns the start result.
    Json start(Json args = Json::object(), std::string_view text = "Check the release") {
        Json result;
        auto previous = model.script;
        model.script = [&](const ModelInput& input) -> Decision {
            const auto& turn = input.event.at("turn");
            if (!turn.empty()) {
                result = turn.back().at("result");
                return {"reply", {{"text", "Started."}}, "Tell the person"};
            }
            args["request"] = input.event.at("text");
            return {"start_session", args, "Start the work"};
        };
        say("start-" + std::to_string(++starts), text);
        model.script = previous;
        if (result.contains("taskId")) taskId = result.at("taskId");
        return result;
    }
    // Answers every wake with the given decision, and records the wakes.
    void onWake(std::function<Decision(const Json& event)> decide) {
        model.script = [this, decide](const ModelInput& input) -> Decision {
            const auto& event = input.event;
            if (!event.at("turn").empty()) return {"no_reply", Json::object(), "Nothing to add"};
            check(event.contains("sessionWake"), "unexpected conversation turn: " + event.dump());
            wakes.push_back(event);
            return decide(event);
        };
    }
    void pump(int rounds = 4) {
        for (int i = 0; i < rounds; ++i) {
            now += 5;
            runtime->tick();
            runtime->runConversations();
        }
    }
    TaskData task() { return Tasks(*store).task(taskId); }
    int logs(std::string_view kind) {
        auto log = TaskHistory(*store).history(taskId, 0, 200);
        return static_cast<int>(std::count_if(log.begin(), log.end(), [&](const Json& j) { return j["kind"] == kind; }));
    }
    unsigned starts = 0;
};

Decision completeTask(const Json& event, std::string report = "Verified the fixture") {
    return {"complete_task", {{"taskId", event.at("task").at("taskId")}, {"report", std::move(report)}}, "The report answers the request"};
}

void runtimeDatabaseLockIsExclusive() {
    Fixture f;
    bool excluded = false;
    try {
        Runtime other(*f.store, f.model, f.t3, [](std::string_view) { return std::string{}; });
    } catch (const Conflict&) {
        excluded = true;
    }
    check(excluded, "Two Runtimes acquired the same database lock");
    f.restart();
}

void conversationTaskLaunchesItsRequest() {
    Fixture f;
    const auto started = f.start({{"doneWhen", "Confirm the signature"}});
    const auto task = f.task();
    check(started.value("ok", false) && task.doneWhen == "Confirm the signature" && task.sourceMessageId &&
              task.running() && f.t3.launches == 1 && f.t3.seen.front().instruction.find("Check the release") != std::string::npos &&
              (!f.t3.seen.front().config.contains("session") || !f.t3.seen.front().config.at("session").contains("model")),
          "the conversation task did not launch its request with the saved criterion and source: " + started.dump());
}

void conversationTaskUsesRequestedSessionModel() {
    Fixture f;
    const Json botSession{{"model", "bot-default-model"}, {"providerInstanceId", "provider-default"}, {"runtimeMode", "auto"}};
    f.intake = [botSession](std::string_view bot, std::string_view request) {
        return Intake{std::string(bot), std::string(request), "e", "p", {{"session", botSession}}};
    };
    f.restart();
    f.start({{"sessionModel", {{"model", "codex-sol"}, {"providerInstanceId", "provider-codex"}}}}, "Use Codex Sol");
    const auto session = f.t3.seen.back().config.value("session", Json::object());
    check(f.t3.seen.back().tool == CommandTool::delegate && session.value("model", "") == "codex-sol" &&
              session.value("providerInstanceId", "") == "provider-codex" && session.value("runtimeMode", "") == "auto",
          "the requested Session model was not used for its T3 launch: " + session.dump());
    f.start({}, "Use Bot defaults");
    const auto defaults = f.t3.seen.back().config.value("session", Json::object());
    check(f.t3.launches == 2 && defaults.value("model", "") == "bot-default-model" &&
              defaults.value("providerInstanceId", "") == "provider-default",
          "a task that omitted sessionModel did not use the unchanged Bot defaults: " + defaults.dump());
}

void botChoosesAWorktreeForParallelWork() {
    Fixture f;
    const Json shared{{"type", "root"}};
    f.intake = [shared](std::string_view bot, std::string_view request) {
        return Intake{std::string(bot), std::string(request), "e", "p", {{"session", {{"workspaceStrategy", shared}}}}};
    };
    f.restart();
    f.start({}, "First change");
    check(f.t3.seen.back().config.at("session").at("workspaceStrategy") == shared, "a task without a choice lost the Bot's setting");
    const Json worktree{{"type", "worktree"}, {"baseRef", "main"}};
    const auto second = f.start({{"workspace", worktree}}, "Second change in parallel");
    check(second.value("ok", false) && f.t3.launches == 2 && f.t3.seen.back().config.at("session").at("workspaceStrategy") == worktree,
          "the Bot's worktree choice did not reach the new Session: " + second.dump());
    f.onWake([&](const Json& event) -> Decision {
        return {"send_to_task",
                {{"taskId", event.at("task").at("taskId")}, {"instruction", "Try again apart"}, {"newSession", true}, {"workspace", worktree}},
                "Start fresh"};
    });
    f.t3.finish("run-1");
    f.pump();
    check(f.t3.launches == 3 && f.t3.seen.back().config.at("session").at("workspaceStrategy") == worktree,
          "a new Session for an open task did not use the Bot's worktree choice");
    const auto invalid = f.start({{"workspace", {{"type", "worktree"}}}}, "Missing base");
    check(!invalid.value("ok", true) && f.t3.launches == 3, "a worktree without baseRef reached T3: " + invalid.dump());
}

void sessionWakeLeavesTheTaskToTheBot() {
    struct Scenario {
        const char* status;
        bool modelFails;
    };
    for (const auto& [status, modelFails] : {Scenario{"completed", false}, Scenario{"failed", false}, Scenario{"completed", true}}) {
        Fixture f;
        f.start();
        f.onWake([&](const Json&) -> Decision {
            if (modelFails) throw ModelError("The model is unavailable", false);
            return {"reply", {{"text", "Here is the Session result."}}, "Report the result"};
        });
        f.t3.finish("run-1", status);
        f.pump();
        const auto task = f.task();
        check(f.wakes.size() == 1 && f.wakes.front().at("sessionWake").at("reason") == (std::string_view(status) == "completed" ? "finished" : "failed") &&
                  f.wakes.front().at("task").at("sessions").at(0).at("report").at("excerpt") == "checked",
              "the Bot was not woken once with the Session report");
        check(f.logs("report") == 1 && task.open() && task.displayState() == "waiting" && f.logs("completed") == 0,
              "a reply or a failed wake closed the task without the Bot's complete_task");
    }
}

void botCompletesTheTask() {
    Fixture f;
    f.start();
    f.onWake([](const Json& event) { return completeTask(event); });
    f.t3.finish("run-1");
    f.pump();
    check(f.task().state == TaskState::completed && f.task().report == "Verified the fixture" && f.logs("completed") == 1,
          "complete_task did not close the task with its report");
}

void unavailableReportStillWakesTheBot() {
    Fixture f;
    f.start();
    f.onWake([](const Json& event) { return completeTask(event, "No report"); });
    f.t3.finish("run-1");
    f.t3.runs.at("run-1").evidence = RunEvidence::Availability::ReportUnavailable;
    f.pump(6);
    check(f.wakes.size() == 1 && f.t3.polls >= 3 && f.task().state == TaskState::completed && f.logs("report") == 1,
          "an unreadable report kept the Bot from closing the task");
}

void wakeTurnInstructionBecomesOneFollowUp() {
    Fixture f;
    f.start();
    f.onWake([&](const Json& event) -> Decision {
        if (f.wakes.size() > 1) return completeTask(event);
        return {"send_to_task", {{"taskId", event.at("task").at("taskId")}, {"instruction", "Run the tests too"}}, "Ask for more"};
    });
    f.t3.finish("run-1");
    f.pump();
    check(f.t3.follows == 1 && f.task().running() && f.t3.seen.back().tool == CommandTool::message_session &&
              f.t3.seen.back().instruction.find("Run the tests too") != std::string::npos,
          "an instruction sent from the wake turn did not reach the Session as one follow-up: " + taskJson(f.task()).dump() +
              " follows=" + std::to_string(f.t3.follows) + " seen=" + std::to_string(f.t3.seen.size()) +
              " wakes=" + std::to_string(f.wakes.size()));
    f.t3.finish("run-2");
    f.pump();
    check(f.task().state == TaskState::completed && f.t3.follows == 1, "the follow-up's end did not reach the Bot");
}

void refusedFollowUpIsLeftToTheBot() {
    Fixture f;
    f.start();
    Json result;
    f.t3.finish("run-1");
    f.t3.rejectWork = [](const Command& cmd) { return cmd.tool == CommandTool::message_session; };
    f.model.script = [&](const ModelInput& input) -> Decision {
        const auto& turn = input.event.at("turn");
        if (!turn.empty()) {
            result = turn.back().at("result");
            return {"no_reply", Json::object(), "Nothing more"};
        }
        return {"send_to_task", {{"taskId", input.event.at("task").at("taskId")}, {"instruction", "Run the tests too"}}, "Ask for more"};
    };
    f.pump(6);
    check(!result.value("ok", true) && f.t3.follows == 0 && f.t3.seen.size() == 2 && f.task().open(),
          "a refused follow-up was retried by Flock instead of being reported to the Bot: " + result.dump());
}

void sessionQuestionReachesTheBot() {
    Fixture f;
    f.start();
    Json answered;
    f.model.script = [&](const ModelInput& input) -> Decision {
        const auto& event = input.event;
        if (!event.at("turn").empty()) {
            answered = event.at("turn").back().at("result");
            return {"no_reply", Json::object(), "Nothing more"};
        }
        f.wakes.push_back(event);
        return {"answer_session_question", {{"taskId", event.at("task").at("taskId")}, {"answers", {{"branch", "main"}}}}, "Answer it"};
    };
    f.t3.question("run-1");
    f.pump(2);
    check(f.wakes.size() == 1 && f.wakes.front().at("sessionWake").at("reason") == "question" &&
              f.wakes.front().at("task").at("sessions").at(0).at("question").dump().find("Which branch?") != std::string::npos,
          "the Session question did not wake the Bot with the question");
    check(answered.value("ok", false) && f.t3.replies == 1 && f.task().running(), "the Bot's answer did not reach the Session");
}

void t3InputWakesTheBot() {
    Fixture f;
    f.start();
    f.onWake([](const Json&) -> Decision { return {"reply", {{"text", "Please approve it in T3."}}, "Tell the person"}; });
    f.t3.external("run-1");
    f.pump(2);
    const auto task = f.task();
    check(f.wakes.size() == 1 && f.wakes.front().at("sessionWake").at("reason") == "needs_t3_input" &&
              task.sessions.at(0).status == TaskSessionStatus::question && task.sessions.at(0).detail == "Approval is waiting in T3",
          "input only T3 can take did not wake the Bot");
    f.pump(2);
    check(f.wakes.size() == 1, "the same T3 input woke the Bot again");
}

void lostReceiptIsReportedNotResent() {
    Fixture f;
    f.t3.loseAcknowledgement = true;
    const auto started = f.start();
    f.pump(4);
    const auto task = f.task();
    // The Bot hears that delivery is unconfirmed; Flock then asks T3 and recovers the Run without launching again.
    check(!started.value("ok", true) && started.value("delivery", "") == "unknown" && f.t3.launches == 1 && f.t3.reconciles >= 1 &&
              task.sessions.at(0).status == TaskSessionStatus::running && task.sessions.at(0).runId == "run-1",
          "a lost receipt was resent, hidden from the Bot, or not recovered: " + started.dump() + " " + taskJson(task).dump());
}

void cancelStopsTheRun() {
    Fixture f;
    f.start();
    TaskControl(*f.store).cancel(localOwner, f.taskId);
    f.pump(2);
    check(f.task().state == TaskState::cancelled && f.t3.interrupts == 1 && f.t3.interruptedRuns.at(0).runId == "run-1",
          "cancelling did not stop the task's Run");
    f.t3.finish("run-1", "interrupted");
    f.pump(2);
    check(f.t3.interrupts >= 1 && f.wakes.empty(), "a cancelled task woke the Bot");
}

void botCancelStopsTheRun() {
    Fixture f;
    f.start();
    Json result;
    f.model.script = [&](const ModelInput& input) -> Decision {
        if (!input.event.at("turn").empty()) {
            result = input.event.at("turn").back().at("result");
            return {"reply", {{"text", "Stopped."}}, "Tell the person"};
        }
        return {"cancel_task", {{"taskId", f.taskId}, {"reason", "The person asked to stop"}}, "Stop"};
    };
    f.say("stop", "Stop it");
    f.pump(2);
    check(result.value("ok", false) && f.task().state == TaskState::cancelled && f.t3.interrupts == 1,
          "cancel_task did not close the task and stop its Run: " + result.dump());
}

void pauseDuringPreflightPreventsSend() {
    Fixture f;
    f.t3.onPreflight = [&] {
        Store settings(f.directory / "state.db");
        BotLifecycle(settings).setBotPaused(localOwner, "alpha", true);
    };
    const auto started = f.start();
    check(started.is_null() && f.t3.seen.empty() && TaskList(*f.store).tasks("alpha").empty(),
          "a send in preflight survived a pause: " + started.dump());
}

void disconnectBlocksSending() {
    Fixture f(true);
    Store settingsStore(f.directory / "state.db");
    T3Connections connections(settingsStore);
    connections.connect("e", localOwner.id, 4173);
    f.t3.onPreflight = [&] { connections.disconnect("e"); };
    const auto refused = f.start();
    check(!refused.value("ok", true) && f.t3.seen.empty() && TaskList(*f.store).tasks("alpha").empty(),
          "a disconnect during preflight admitted a T3 send: " + refused.dump());
    f.t3.onPreflight = {};
    connections.connect("e", localOwner.id, 4173);
    check(f.start().value("ok", false) && f.t3.launches == 1, "reconnecting did not permit a new send");
}

void neverBlocksLaunch() {
    Fixture f;
    PolicyRules{*f.store}.changeNeverRule(localOwner, Action::environment_launch, "e", true);
    const auto refused = f.start();
    check(!refused.value("ok", true) && f.t3.launches == 0 && TaskList(*f.store).tasks("alpha").empty(),
          "a Never rule allowed a launch: " + refused.dump());
}

void supervisedLaunchWaitsForApproval() {
    for (const auto* decision : {"allow_once", "deny"}) {
        Fixture f;
        PolicyRules{*f.store}.setMode(localOwner, "supervised");
        Json result;
        f.model.script = [&](const ModelInput& input) -> Decision {
            const auto& turn = input.event.at("turn");
            if (!turn.empty()) {
                result = turn.back().at("result");
                return {"reply", {{"text", "Done."}}, "Tell the person"};
            }
            return {"start_session", {{"request", "Build the release"}}, "Start"};
        };
        f.say("supervised", "Build the release");
        const auto items = Inbox(*f.store).inbox(localOwner);
        check(items.size() == 1 && f.t3.launches == 0 && TaskList(*f.store).tasks("alpha").empty(),
              "a supervised launch started or saved a task before approval");
        const auto& item = items.at(0);
        Inbox(*f.store).decideInbox(localOwner,
                                    {item.at("botId"), InboxKind::policy_approval, item.at("itemId"), item.at("taskId")},
                                    decision);
        f.runtime->runConversations();
        const bool allowed = std::string_view(decision) == "allow_once";
        check(result.value("ok", !allowed) == allowed && f.t3.launches == (allowed ? 1 : 0) &&
                  TaskList(*f.store).tasks("alpha").size() == (allowed ? 1u : 0u),
              std::string("the approval decision did not decide the launch: ") + decision + " " + result.dump());
    }
}
}

int main() {
    for (const auto& [name, run] : std::vector<std::pair<const char*, void (*)()>>{
             {"exclusive Runtime database lock", runtimeDatabaseLockIsExclusive},
             {"conversation task launches its request", conversationTaskLaunchesItsRequest},
             {"conversation task uses its requested Session model", conversationTaskUsesRequestedSessionModel},
             {"the Bot chooses a worktree for parallel work", botChoosesAWorktreeForParallelWork},
             {"Session wake leaves the task to the Bot", sessionWakeLeavesTheTaskToTheBot},
             {"the Bot completes the task", botCompletesTheTask},
             {"an unavailable report still wakes the Bot", unavailableReportStillWakesTheBot},
             {"wake turn instruction becomes one follow-up", wakeTurnInstructionBecomesOneFollowUp},
             {"a refused follow-up is left to the Bot", refusedFollowUpIsLeftToTheBot},
             {"Session question reaches the Bot", sessionQuestionReachesTheBot},
             {"T3 input wakes the Bot", t3InputWakesTheBot},
             {"lost receipt is reported and recovered, not resent", lostReceiptIsReportedNotResent},
             {"cancel stops the Run", cancelStopsTheRun},
             {"cancel_task stops the Run", botCancelStopsTheRun},
             {"pause during preflight prevents a send", pauseDuringPreflightPreventsSend},
             {"disconnect blocks sending", disconnectBlocksSending},
             {"Never blocks a launch", neverBlocksLaunch},
             {"supervised launch waits for approval", supervisedLaunchWaitsForApproval},
         }) {
        try {
            run();
            std::cout << "PASS " << name << '\n';
        } catch (const std::exception& e) {
            std::cerr << "FAIL " << name << ": " << e.what() << '\n';
            return 1;
        }
    }
}
