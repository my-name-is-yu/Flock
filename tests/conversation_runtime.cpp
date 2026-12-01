#include "flock/bot_lifecycle.hpp"
#include "flock/base64.hpp"
#include "support.hpp"
#include "flock/conversation_intake.hpp"
#include "flock/task_control.hpp"
#include "flock/task_history.hpp"
#include "flock/task_list.hpp"
#include "flock/web_conversation_intake.hpp"
#include "flock/identity.hpp"
#include "flock/secret_ref.hpp"
#include "flock/notifications.hpp"
#include "flock/tasks.hpp"
#include "flock/automations.hpp"
#include "flock/bot_memory.hpp"
#include "flock/external_mcp.hpp"
#include "flock/store_options.hpp"
#include "flock/conversations.hpp"
#include "flock/person.hpp"
#include "flock/bot_access.hpp"
#include "flock/policy.hpp"
#include "flock/policy_rules.hpp"
#include "flock/secret_requests.hpp"
#include "flock/limits.hpp"
#include "flock/board_inbox.hpp"
#include "flock/participation.hpp"
#include "flock/t3_connection.hpp"
#include "flock/channels.hpp"
#include "task_history.hpp"
#include "flock/command.hpp"
#include "flock/decision.hpp"
#include "flock/intake.hpp"
#include "flock/json.hpp"
#include "flock/model.hpp"
#include "flock/model_error.hpp"
#include "flock/run_ref.hpp"
#include "flock/runtime.hpp"
#include "flock/runtime_options.hpp"
#include "flock/session_ref.hpp"
#include "flock/soul_loader.hpp"
#include "flock/store.hpp"
#include "flock/t3.hpp"
#include "flock/t3_command.hpp"
#include "flock/session_prompt.hpp"
#include "flock/t3_session.hpp"
#include "flock/task.hpp"
#include "flock/types.hpp"
#include "flock/usage_report.hpp"

#include <nlohmann/json.hpp>

#include <sqlite3.h>
#include <algorithm>
#include <ranges>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <thread>
#include <utility>
#include <vector>
#include <unistd.h>

using namespace flockv0;
using flockv0::test::lastTaskEvent;

namespace {
using flockv0::test::check;

using Step = std::function<Decision(const ModelInput&)>;

Json listed(const ModelInput& input, Id id) {
    for (const auto& task : input.task.at("tasks"))
        if (task.at("taskId") == id) return task;
    throw std::runtime_error("the turn input omitted task " + std::to_string(id));
}

Step start(Json args = Json::object()) {
    return [args](const ModelInput& input) {
        auto request = args;
        if (!request.contains("request")) request["request"] = input.event.at("text");
        return Decision{"start_task", request, "Scripted request"};
    };
}
Step send(Id id, Json extra = Json::object()) {
    return [id, extra](const ModelInput& input) {
        Json args = {{"taskId", id}, {"instruction", input.event.at("text")}};
        args.update(extra);
        return Decision{"send_to_task", args, "Scripted instruction"};
    };
}
Step stop(Id id) {
    return [id](const ModelInput& input) {
        return Decision{"cancel_task", {{"taskId", id}}, "Scripted stop"};
    };
}
Step answer(Id id) {
    return [id](const ModelInput& input) {
        return Decision{"answer_session_question", {{"taskId", id}, {"answers", {{"answer", input.event.at("text")}}}}, "Scripted answer"};
    };
}

Step interrupt(Id id) {
    return [id](const ModelInput& input) {
        return Decision{"interrupt_session", {{"taskId", id}}, "Scripted interrupt"};
    };
}
Step say(std::string text) {
    return [text](const ModelInput&) { return Decision{"reply", {{"text", text}}, "Scripted reply"}; };
}

// The report of the woken task's latest Session.
std::string wokenReport(const Json& task) {
    for (const auto& session : task.at("sessions") | std::views::reverse)
        if (session.contains("report")) return session.at("report").at("excerpt");
    return "Done.";
}

struct Script : Model {
    std::map<std::string, std::vector<Step>> turns;
    std::function<void(const ModelInput&)> beforeTurn;
    std::function<void(const ModelInput&)> beforeComplete;
    std::function<Decision(const ModelInput&)> onResult;
    std::function<Decision(const ModelInput&)> onWake;
    std::vector<ModelInput> turnInputs;
    Json usage = Json::object();
    ModelTurn decide(const ModelInput& input) override { return {{choose(input)}, usage}; }
    Decision choose(const ModelInput& input) {
        const auto kind = input.event.value("kind", "");
        if (kind == "conversation_turn") {
            turnInputs.push_back(input);
            if (beforeTurn) beforeTurn(input);
            if (input.event.contains("sessionWake")) {
                if (onWake) return onWake(input);
                // A finished task wakes its conversation. Reuse the result hook with the woken task's report.
                if (onResult && input.event.contains("task") && input.event.at("turn").empty()) {
                    auto woken = input;
                    woken.event["report"] = wokenReport(input.event.at("task"));
                    woken.event["resultRunId"] = input.learningRunId;
                    if (beforeComplete) beforeComplete(woken);
                    return onResult(woken);
                }
                if (input.event.contains("task") && input.event.at("turn").empty() &&
                    input.event.at("sessionWake").at("reason") != "question")
                    return {"complete_task",
                            {{"taskId", input.event.at("task").at("taskId")}, {"report", wokenReport(input.event.at("task"))}},
                            "Scripted completion"};
                return {"reply", {{"text", "Done."}}, "Scripted reply"};
            }
            const auto text = input.event.at("text").get<std::string>();
            const auto script = turns.find(text);
            if (script == turns.end()) throw std::runtime_error("Missing turn fixture for: " + text);
            const auto step = input.event.at("turn").size();
            if (step < script->second.size()) return script->second[step](input);
            return {"reply", {{"text", "Done."}}, "Scripted reply"};
        }
        throw std::runtime_error("a task asked the model: " + kind);
    }
};

struct SimulatedT3 : T3 {
    std::mutex stateMutex;
    std::function<void(const Command&)> beforeSend;
    bool rejectNextAnswer = false;
    std::function<void(const RunRef&)> beforeObserve;
    std::vector<Command> sent, reconciled;
    std::vector<std::pair<std::string, std::string>> interrupted;
    std::vector<RunRef> interruptedRuns, observedRuns;
    std::vector<std::pair<SessionTarget, RunRef>> sessionWakeCalls;
    std::map<std::string, RunRef> deliveries;
    std::map<std::string, Observation> observations;
    std::map<std::pair<std::string, std::string>, SessionMetadata> sessions;
    std::map<std::string, std::vector<T3Project>> projectsByEnvironment;
    std::map<std::string, T3EnvironmentLinks> linksByGateway;
    bool loseNextSend = false, loseNextStop = false, deliveryVisible = true;
    bool queueNextMessage = false, waitForSessionRuns = false;
    bool failNextSessionCatalog = false;
    std::string loseSendForEnvironment;
    bool deferNextRunId = false;
    std::string login = "original-login";
    InterruptOutcome interruptOutcome = InterruptOutcome::Requested;
    std::string sessionWakeReason = "finished";

    void setBeforeObserve(std::function<void(const RunRef&)> callback) {
        std::lock_guard lock(stateMutex);
        beforeObserve = std::move(callback);
    }

    std::vector<T3Project> projects(std::string_view environment) override {
        std::lock_guard lock(stateMutex);
        const auto found = projectsByEnvironment.find(std::string(environment));
        return found == projectsByEnvironment.end() ? std::vector<T3Project>{{"project", "Fixture Project", {}}} : found->second;
    }
    T3EnvironmentLinks linkedEnvironments(std::string_view gateway) override {
        std::lock_guard lock(stateMutex);
        const auto found = linksByGateway.find(std::string(gateway));
        return found == linksByGateway.end() ? T3EnvironmentLinks{} : found->second;
    }

    std::pair<std::vector<std::string>, std::optional<Id>> projectSessions(std::string_view environment, std::string_view project, Id,
                                                                           SessionReadDeadline) override {
        std::lock_guard lock(stateMutex);
        if (std::exchange(failNextSessionCatalog, false)) throw std::runtime_error("Session catalog unavailable");
        std::vector<std::string> threads;
        for (const auto& [target, metadata] : sessions)
            if (target.first == environment && (project.empty() || project == metadata.projectId)) threads.push_back(target.second);
        return {std::move(threads), std::nullopt};
    }
    std::optional<SessionMetadata> sessionMetadata(const SessionTarget& target, bool, SessionReadDeadline) override {
        std::lock_guard lock(stateMutex);
        const auto item = sessions.find({target.environmentId, target.threadId});
        return item == sessions.end() ? std::nullopt : std::optional(item->second);
    }
    std::string authGeneration(const std::string&, const Json&) override {
        std::lock_guard lock(stateMutex);
        return login;
    }
    std::string sessionMessageWake(const SessionTarget& target, const RunRef& run) override {
        std::lock_guard lock(stateMutex);
        sessionWakeCalls.emplace_back(target, run);
        const auto observation = observations.find(run.runId);
        if (waitForSessionRuns && observation != observations.end() && observation->second.kind == Observation::Kind::Running) return {};
        return sessionWakeReason;
    }
    Delivery send(const Command& command, const SendAuthorization& authorizeAfterStaging) override {
        if (!command.attachments.empty() && (!authorizeAfterStaging || !authorizeAfterStaging()))
            return {.kind = Delivery::Kind::Settings,
                    .detail = "Attachment authorization changed before delivery",
                    .definitelyUnsent = true,
                    .noAutomaticRetry = true};
        return send(command);
    }
    Delivery send(const Command& command) override {
        std::function<void(const Command&)> gate;
        Delivery result;
        {
            std::lock_guard lock(stateMutex);
            sent.push_back(command);
            if (command.tool == CommandTool::answer_session_question && std::exchange(rejectNextAnswer, false))
                return {.kind = Delivery::Kind::NotAccepted, .detail = "Choose one of the listed regions", .definitelyUnsent = true};
            check(!command.actionId.empty(), "T3 received work without a request ID");
            check(command.authGeneration == login, "a dispatched instruction lacks its authentication generation");
            const auto suffix = std::to_string(sent.size());
            auto run = RunRef{command.tool == CommandTool::delegate ? "session-" + suffix : command.target.threadId, "run-" + suffix,
                              "https://example.test/session-" + suffix};
            run.gatewayEnvironmentId = command.gatewayEnvironmentId;
            check(deliveries.emplace(command.actionId, run).second, "the same work was sent twice");
            auto observation = Observation{};
            const bool queued = command.tool == CommandTool::message_session && std::exchange(queueNextMessage, false);
            if (queued) observation.status = "queued";
            observations.emplace(run.runId, std::move(observation));
            const bool lostReceipt = std::exchange(loseNextSend, false) || command.environmentId == loseSendForEnvironment;
            if (command.environmentId == loseSendForEnvironment) loseSendForEnvironment.clear();
            if (lostReceipt) return {};
            if (std::exchange(deferNextRunId, false))
                return {Delivery::Kind::Unknown, {run.threadId, {}, run.link, run.gatewayEnvironmentId}, {}};
            const auto delivery = command.tool != CommandTool::message_session ? "" : queued ? "queued" : "started";
            result = {Delivery::Kind::Accepted, run, {}, false, delivery};
            gate = beforeSend;
        }
        if (gate) gate(command);
        return result;
    }
    Delivery reconcile(const Command& command) override {
        std::lock_guard lock(stateMutex);
        reconciled.push_back(command);
        if (!deliveryVisible || !deliveries.contains(command.actionId)) return {};
        const auto& run = deliveries.at(command.actionId);
        const auto delivery = command.tool != CommandTool::message_session    ? ""
                              : observations.at(run.runId).status == "queued" ? "queued"
                                                                              : "started";
        return {Delivery::Kind::Accepted, run, {}, false, delivery};
    }
    Observation observe(const std::string&, const Json&, const RunRef& run) override {
        std::function<void(const RunRef&)> gate;
        Observation result;
        {
            std::lock_guard lock(stateMutex);
            observedRuns.push_back(run);
            result = observations.at(run.runId);
            gate = beforeObserve;
        }
        if (gate) gate(run);
        return result;
    }
    InterruptOutcome interrupt(const std::string& environment, const Json&, const RunRef& run) override {
        std::lock_guard lock(stateMutex);
        const bool repeated = std::ranges::any_of(interruptedRuns, [&](const RunRef& item) { return item.runId == run.runId; });
        interrupted.emplace_back(environment, run.runId);
        interruptedRuns.push_back(run);
        if (repeated) return InterruptOutcome::AlreadyTerminal;
        if (std::exchange(loseNextStop, false)) throw std::runtime_error("simulated interrupted acknowledgement");
        return interruptOutcome;
    }
    void finish(std::string_view run, std::string text, bool settled = true, std::string status = "completed",
                std::string checkedCommit = {}) {
        std::lock_guard lock(stateMutex);
        auto& report = observations.at(std::string(run));
        report.kind = settled ? Observation::Kind::Finished : Observation::Kind::Settling;
        report.status = std::move(status);
        report.report = std::move(text);
        report.resultRunId = run;
        report.itemId = "report-" + std::string(run);
        report.checkedCommit = std::move(checkedCommit);
    }
    RunRef delivered(std::string_view action) {
        std::lock_guard lock(stateMutex);
        return deliveries.at(std::string(action));
    }
    bool observedVia(std::string_view run, std::string_view gateway) {
        std::lock_guard lock(stateMutex);
        return std::ranges::any_of(observedRuns,
                                   [&](const RunRef& item) { return item.runId == run && item.gatewayEnvironmentId == gateway; });
    }
    bool wokenVia(const SessionTarget& target, std::string_view run) {
        std::lock_guard lock(stateMutex);
        return std::ranges::any_of(sessionWakeCalls, [&](const auto& call) {
            return call.first.environmentId == target.environmentId && call.first.gatewayEnvironmentId == target.gatewayEnvironmentId &&
                   call.second.runId == run;
        });
    }
    bool interruptedOnlyVia(std::string_view environment, std::string_view run, std::string_view gateway) {
        std::lock_guard lock(stateMutex);
        return interrupted.size() == 1 && interrupted.front().first == environment && interruptedRuns.size() == 1 &&
               interruptedRuns.front().runId == run && interruptedRuns.front().gatewayEnvironmentId == gateway;
    }
};

struct Fixture {
    flockv0::test::TemporaryDirectory scratch;
    std::filesystem::path dir;
    std::unique_ptr<Store> store;
    std::unique_ptr<Runtime> runtime;
    Script model;
    SimulatedT3 t3;
    std::function<void()> beforeNotes;
    MemorySeed memorySeed;
    std::string role;
    Seconds now = unixTime();
    bool requireT3Connection = false;

    explicit Fixture(MemorySeed seed = {}) : memorySeed(std::move(seed)) {
        dir = scratch.path;
        restart();
    }
    ~Fixture() {
        runtime.reset();
        store.reset();
    }
    void restart() {
        runtime.reset();
        store = std::make_unique<Store>(dir / "state.db", StoreOptions{.memorySeed = memorySeed});
        RuntimeOptions options;
        options.clock = [this] { return now; };
        options.requireT3Connection = requireT3Connection;
        runtime = std::make_unique<Runtime>(
            *store, model, t3,
            [this](auto) {
                if (beforeNotes) beforeNotes();
                return role;
            },
            std::move(options));
    }
    Intake routing(std::string request = "計測", std::string bot = "alpha", std::string environment = "desktop",
                   std::string project = "project") {
        return {std::move(bot), std::move(request), std::move(environment), std::move(project)};
    }
    Json enqueue(std::string_view key, std::string_view text, Id replyTo = 0) {
        Store httpWriter(dir / "state.db");
        return ConversationIntake(httpWriter).receive(localOwner, routing(), key, text, replyTo);
    }
    void script(std::string_view text, std::vector<Step> steps) { model.turns.insert_or_assign(std::string(text), std::move(steps)); }
    Json receive(std::string_view key, std::string_view text, Id replyTo = 0) {
        const auto receipt = enqueue(key, text, replyTo);
        runtime->runConversations();
        return receipt;
    }
    Json task(Id id) { return taskJson(Tasks(*store).task(id)); }
    int sessionQuestions = 0;
    // Questions come from the Session, so the fixture's running Run asks one.
    void askInSession(Id id, std::string prompt, std::vector<std::string> choices = {}) {
        QuestionField field{.id = "answer", .prompt = std::move(prompt)};
        for (auto& choice : choices) field.options.push_back({choice, choice});
        askInSession(id, std::vector{std::move(field)});
    }
    void askInSession(Id id, std::vector<QuestionField> fields) {
        reach(id, "running");
        std::lock_guard lock(t3.stateMutex);
        const auto run = runOf(id);
        auto& observed = t3.observations.at(run);
        observed.kind = Observation::Kind::Question;
        observed.question = {"question-" + run + "-" + std::to_string(++sessionQuestions), std::move(fields)};
    }
    void tick(int times = 1) {
        for (int i = 0; i < times; ++i) runtime->tick();
    }
    void advanceUntil(const std::function<bool()>& reached, const std::string& why) {
        for (int i = 0; i < 16; ++i) {
            if (reached()) return;
            tick();
        }
        if (!reached()) throw std::runtime_error(why);
    }
    void advanceConcurrentlyUntil(const std::function<bool()>& reached, const std::string& why) {
        for (int i = 0; i < 256; ++i) {
            if (reached()) return;
            runtime->tickConcurrent();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!reached()) throw std::runtime_error(why);
    }
    // Waits for the task's displayed state: queued, running, waiting, completed or cancelled.
    void reach(Id id, std::string_view state) {
        advanceUntil([&] { return Tasks(*store).task(id).displayState() == state; },
                     "state " + std::string(state) + " was not reached for task " + std::to_string(id) + ": " + task(id).dump());
    }
    std::string runOf(Id id) { return Tasks(*store).task(id).sessions.back().runId; }
    // Starts a task the way a person does: a message the Bot answers with start_task.
    Id startTask(std::string request = "計測", Json args = Json::object()) {
        script(request, {start(std::move(args))});
        receive("start-" + std::to_string(++starts), request);
        const auto tasks = TaskList(*store).tasks("alpha", 0, 1);
        check(!tasks.empty() && tasks.front().request == request, "the Bot did not start the task: " + request);
        return tasks.front().id;
    }
    unsigned starts = 0;
    Json conversationMessage(Id id) {
        const auto timeline = Conversations(*store).conversation("alpha");
        const auto found = std::find_if(timeline.begin(), timeline.end(), [&](const Json& row) { return row["id"] == id; });
        return found == timeline.end() ? Json(nullptr) : (*found)["data"];
    }
    Json response(const Json& receipt, std::string_view bot = "alpha") {
        for (const auto& row : Conversations(*store).conversation(bot))
            if (row["kind"] == "conversation_reply" && row["data"]["replyToMessageId"] == receipt["messageId"]) return row["data"];
        return nullptr;
    }
    Json event(Id id, std::string_view kind) {
        const auto entry = lastTaskEvent(*store, id, kind);
        return entry.is_null() ? Json(nullptr) : entry.at("data");
    }
    Json lastTurn() { return model.turnInputs.back().event.at("turn"); }
};

void pauseCancelsOpenWorkAcrossRestart() {
    Fixture f;
    const auto active = f.startTask("Active");
    f.reach(active, "running");
    const auto pending = f.enqueue("queued-before-pause", "Queued message");
    const auto pausedRun = f.runOf(active);
    {
        Store writer(f.dir / "state.db");
        BotLifecycle(writer).setBotPaused(localOwner, "alpha", true);
    }
    check(BotLifecycle(*f.store).botPaused("alpha") && f.task(active)["state"] == "cancelled", "pause did not cancel open work");
    check(f.response(pending).at("text") == botPausedMessage, "pause did not close a queued message");
    try {
        f.enqueue("paused", "Refused message");
        check(false, "pause accepted a new message");
    } catch (const BotPaused&) {
    }

    f.restart();
    check(BotLifecycle(*f.store).botPaused("alpha"), "pause did not survive a Runtime restart");
    // The writer stamped the stop with the wall clock, which may be ahead of the fixture's.
    f.now = std::max(f.now, unixTime());
    f.tick(3);
    check(!f.t3.interrupted.empty() && f.t3.interrupted.front() == std::pair{std::string("desktop"), pausedRun},
          "pause did not interrupt the exact Run through the stop path");
    const auto turns = f.model.turnInputs.size();
    f.t3.finish(pausedRun, "Stopped");
    f.tick(3);
    check(f.t3.sent.size() == 1 && f.model.turnInputs.size() == turns, "paused work was processed");

    BotLifecycle(*f.store).setBotPaused(localOwner, "alpha", false, [&] { return f.now; });
    f.script("New message", {say("Ready again.")});
    check(f.response(f.receive("new", "New message")).at("text") == "Ready again.", "resume did not restore new conversations");
    check(f.model.turnInputs.size() == turns + 1 && f.task(active)["state"] == "cancelled", "resume replayed unfinished work");
}

void pauseDiscardsInFlightModelResult() {
    Fixture f;
    f.script("Start work", {start()});
    f.model.beforeTurn = [&](const ModelInput&) {
        Store writer(f.dir / "state.db");
        BotLifecycle(writer).setBotPaused(localOwner, "alpha", true);
        BotLifecycle(writer).setBotPaused(localOwner, "alpha", false, [&] { return f.now; });
    };
    const auto receipt = f.receive("in-flight", "Start work");
    f.tick(3);
    check(f.response(receipt).at("text") == botPausedMessage && f.t3.sent.empty() && TaskList(*f.store).activeTasks("alpha").empty(),
          "an in-flight model response acted after pause and resume");
}

void followUpCarriesTheReferencedReport() {
    Fixture f;
    const auto id = f.startTask();
    f.reach(id, "running");
    f.model.onWake = [](const ModelInput&) { return Decision{"reply", {{"text", "Read the options."}}, "Scripted reply"}; };
    const std::string text = "1. Measure by hand\n2. Capture a fixture trace\n3. Measure after release";
    f.t3.finish("run-1", text);
    f.advanceUntil([&] { return !f.event(id, "report").is_null(); }, "the report did not reach the task");
    const Id report = lastTaskEvent(*f.store, id, "report").at("id");
    f.script("案2を実装", {send(id, {{"sourceResultMessageId", report}})});
    f.receive("selected-option", "案2を実装", report);
    check(f.t3.sent.size() == 2 && f.t3.sent.back().target.threadId == "session-1" &&
              f.t3.sent.back().instruction.find("案2を実装") != std::string::npos &&
              f.t3.sent.back().instruction.find("Capture a fixture trace") != std::string::npos,
          "the Session did not receive the referenced result");
}

void sessionQuestionsReachTheBotFirst() {
    Fixture f;
    const Id id = f.startTask("Measure the build");
    f.askInSession(id, "Which account should be used?", {"alpha", "beta"});
    Json woken;
    std::vector<std::string> tools;
    f.model.onWake = [&](const ModelInput& input) {
        if (!input.event.at("turn").empty()) return Decision{"no_reply", Json::object(), {}};
        woken = input.event;
        tools = input.tools;
        return Decision{"answer_session_question", {{"taskId", id}, {"answers", {{"answer", "beta"}}}}, "The Role names the account"};
    };
    f.advanceUntil([&] { return f.t3.sent.size() == 2; }, "the Bot's answer did not reach the Session");
    check(woken.at("sessionWake").at("reason") == "question" &&
              woken.at("task").at("sessions").dump().find("Which account should be used?") != std::string::npos &&
              std::ranges::find(tools, "answer_session_question") != tools.end(),
          "the Session question did not wake the Bot with the question");
    check(f.t3.sent.back().tool == CommandTool::answer_session_question && f.t3.sent.back().answers == Json{{"answer", "beta"}} &&
              f.task(id).at("sessions").back().at("status") != "question",
          "the Bot's answer was not sent");

    f.askInSession(id, "Which region?", {"east", "west"});
    f.t3.rejectNextAnswer = true;
    Json refused;
    f.model.onWake = [&](const ModelInput& input) {
        if (input.event.at("turn").empty())
            return Decision{"answer_session_question", {{"taskId", id}, {"answers", {{"answer", "north"}}}}, {}};
        refused = input.event.at("turn").back().at("result");
        return Decision{"reply", {{"text", "Which region should I use?"}}, {}};
    };
    f.advanceUntil([&] { return !refused.is_null(); }, "the Bot did not see its refused answer");
    check(refused.at("ok") == false && refused.dump().find("Choose one of the listed regions") != std::string::npos &&
              f.task(id).at("sessions").back().at("status") == "question",
          "the Bot was not told why its answer was refused");
    f.script("west", {answer(id)});
    f.receive("region", "west");
    check(f.t3.sent.size() == 4 && f.t3.sent.back().tool == CommandTool::answer_session_question &&
              f.t3.sent.back().answers == Json{{"answer", "west"}},
          "the Session did not receive the person's answer");
}

void multiFieldSessionQuestionsAreAnsweredInConversation() {
    Fixture f;
    const Id id = f.startTask("Measure the build");
    f.askInSession(id, {{.id = "account", .prompt = "Which account?"}, {.id = "region", .prompt = "Which region?"}});
    bool asked = false;
    f.model.onWake = [&](const ModelInput& input) {
        if (!input.event.at("turn").empty()) return Decision{"no_reply", Json::object(), {}};
        asked = true;
        return Decision{"reply", {{"text", "Which account and region should I use?"}}, {}};
    };
    f.reach(id, "waiting");
    f.advanceUntil([&] { return asked; }, "the Bot was not woken by the several-part question");
    const auto answers = Json{{"account", "beta"}, {"region", "west"}};
    f.script("beta in west",
             {[&](const ModelInput&) { return Decision{"answer_session_question", {{"taskId", id}, {"answers", answers}}, {}}; }});
    f.receive("both", "beta in west");
    check(f.t3.sent.size() == 2 && f.t3.sent.back().tool == CommandTool::answer_session_question && f.t3.sent.back().answers == answers,
          "the Session did not receive every answer from the conversation");
}

void blockedSessionAnswersWakeTheBot() {
    Fixture f;
    const Id id = f.startTask("Measure the build");
    f.askInSession(id, "Which account should be used?", {"alpha", "beta"});
    Json blocked;
    f.model.onWake = [&](const ModelInput& input) {
        if (input.event.at("turn").empty()) {
            PolicyRules{*f.store}.changeRule(localOwner, RuleKind::never, Action::t3_send,
                                             Resource::sessionRead("desktop", "session-1").target, true);
            return Decision{"answer_session_question", {{"taskId", id}, {"answers", {{"answer", "beta"}}}}, {}};
        }
        blocked = input.event.at("turn").back().at("result");
        return Decision{"reply", {{"text", "I could not send the account to the Session."}}, {}};
    };
    f.advanceUntil([&] { return !blocked.is_null(); }, "a blocked Session answer did not reach the Bot");
    check(blocked.at("ok") == false && !field(blocked, "error").empty() && f.t3.sent.size() == 1,
          "the Bot was not told why its Session answer was blocked");
}

void questionWakeSurvivesABusyModel() {
    Fixture f;
    const Id id = f.startTask("Measure the build");
    f.askInSession(id, "Which account should be used?", {"alpha", "beta"});
    int wakes = 0;
    f.model.onWake = [&](const ModelInput& input) {
        if (!input.event.at("turn").empty()) return Decision{"no_reply", Json::object(), {}};
        if (++wakes == 1) throw ModelError("The model is busy", true);
        return Decision{"answer_session_question", {{"taskId", id}, {"answers", {{"answer", "beta"}}}}, {}};
    };
    for (int i = 0; i < 4 && f.t3.sent.size() < 2; ++i) {
        f.tick();
        f.now += 120;
    }
    f.advanceUntil([&] { return f.t3.sent.size() == 2; }, "the Session question was lost after the model was busy");
    check(wakes == 2 && f.t3.sent.back().tool == CommandTool::answer_session_question, "the Bot's answer did not reach the Session");
}

void personTurnsCanEndSilently() {
    Fixture f;
    bool asked = false;
    f.script("ありがとう", {[&asked](const ModelInput& input) {
                 asked = true;
                 check(std::ranges::find(input.tools, "no_reply") != input.tools.end(), "no_reply was not offered to a person's message");
                 return Decision{"no_reply", Json::object(), {}};
             }});
    const auto receipt = f.receive("thanks", "ありがとう");
    check(asked && f.response(receipt).is_null(), "the Bot could not end a person's turn silently");
}

void selectedTaskFilesReachTheSession() {
    Fixture f;
    const Json files = Json::array({{{"name", "report.bin"}, {"mimeType", "application/octet-stream"}, {"dataBase64", "AEH/"}},
                                    {{"name", "unselected.txt"}, {"mimeType", "text/plain"}, {"dataBase64", "Yg=="}}});
    const auto select = [](Step next) -> Step {
        return [next](const ModelInput& input) {
            auto call = next(input);
            call.args["attachments"] = Json::array({{{"messageId", input.event.at("messageId")}, {"attachmentId", "1"}}});
            return call;
        };
    };
    constexpr auto request = "Start a task with report.bin";
    f.script(request, {select(start())});
    const auto original = ConversationIntake(*f.store).receive(localOwner, f.routing(), "file-launch", request, 0, files);
    f.runtime->runConversations();
    const auto task = TaskList(*f.store).tasks("alpha").front().id;
    f.restart();
    f.reach(task, "running");
    const auto verify = [&](std::size_t count) {
        check(f.t3.sent.size() == count && f.t3.sent.back().attachments.size() == 1, "The selected file was dropped or another file was sent");
        const auto& file = f.t3.sent.back().attachments.front();
        check(file.name == "report.bin" && file.mimeType == "application/octet-stream" && file.bytes == std::string("\0A\xff", 3),
              "The Session received changed file data");
    };
    verify(1);

    constexpr auto denied = "Forward another person's report";
    f.script(denied, {send(task, {{"attachments", Json::array({{{"messageId", original.at("messageId")}, {"attachmentId", "1"}}})}})});
    ConversationIntake(*f.store).receive({"another-person", true}, f.routing(), "denied-file", denied);
    f.runtime->runConversations();
    const auto deniedResult = f.lastTurn().at(0).at("result");
    check(!deniedResult.at("ok").get<bool>() && field(deniedResult, "error").find("permission to share") != std::string::npos &&
              f.t3.sent.size() == 1,
          "An attachment owned by another person was sent");

    f.model.onWake = [](const ModelInput&) { return Decision{"reply", {{"text", "Noted."}}, "Scripted reply"}; };
    f.t3.finish("run-1", "Initial work complete");
    f.advanceUntil([&] { return !f.event(task, "report").is_null(); }, "the first report did not arrive");
    constexpr auto follow = "Follow up with a new report.bin";
    f.script(follow, {select(send(task))});
    ConversationIntake(*f.store).receive(localOwner, f.routing(), "file-followup", follow, 0, files);
    f.runtime->runConversations();
    verify(2);
    f.restart();
    f.tick(3);
    check(f.t3.sent.size() == 2, "a restart sent the file again");

    SecretRequests secrets(*f.store);
    constexpr auto protectedText = "fixture-key-for-file-dispatch";
    secrets.submitSecret(localOwner, "alpha", secrets.requestSecret("alpha", {"fixture-file-secret"}), protectedText);
    constexpr auto protectedRequest = "Start a new task with credentials.txt";
    f.script(protectedRequest, {select(start())});
    ConversationIntake(*f.store).receive(
        localOwner, f.routing(), "protected-file", protectedRequest, 0,
        Json::array({{{"name", "credentials.txt"}, {"mimeType", "text/plain"}, {"dataBase64", encodeBase64(protectedText)}}}));
    f.runtime->runConversations();
    const auto error = field(f.lastTurn().at(0).at("result"), "error");
    check(f.t3.sent.size() == 2 && TaskList(*f.store).tasks("alpha").size() == 1 && error.find("credentials.txt") != std::string::npos &&
              error.find("protected information") != std::string::npos && error.find(protectedText) == std::string::npos,
          "The protected attachment was sent or its failure was not safe to display");
}

void queuedTurnsSeeEarlierReplies() {
    Fixture f;
    f.script("Recommend a plan", {say("Use plan Maple")});
    f.script("Explain your recommendation", {say("Maple needs fewer resources")});
    const auto first = f.enqueue("recommend", "Recommend a plan");
    const auto second = f.enqueue("explain-recommendation", "Explain your recommendation");
    f.runtime->runConversations();
    check(f.response(first).at("messageId") > second.at("messageId"), "the replies were not queued");
    f.runtime->runConversations();
    const auto& history = f.model.turnInputs.back().history;
    check(std::ranges::any_of(history, [](const Json& entry) { return entry.at("role") == "bot" && entry.at("text") == "Use plan Maple"; }),
          "the queued follow-up lost the reply to the earlier request");
}

void requestsOfOneKindShareAPromptCacheScope() {
    Fixture f;
    f.script("Recommend a plan", {say("Use plan Maple")});
    f.script("Explain your recommendation", {say("Maple needs fewer resources")});
    f.enqueue("recommend", "Recommend a plan");
    f.enqueue("explain-recommendation", "Explain your recommendation");
    f.runtime->runConversations();
    f.runtime->runConversations();
    const auto& turns = f.model.turnInputs;
    check(turns.size() >= 2 && !turns.front().cacheScope.empty() &&
              std::ranges::all_of(turns, [&](const ModelInput& input) { return input.cacheScope == turns.front().cacheScope; }),
          "conversation turns of one Bot did not share a prompt cache scope");
}

void destinationClarificationContinuesFromConversationHistory() {
    Fixture f;
    T3Connections(*f.store).connect("cloud", localOwner.id, 48123);
    constexpr auto request = "Run the release audit";
    f.script(request, {say("Which environment should I use?")});
    const auto first = f.receive("destination-request", request);
    const auto clarification = f.response(first);
    f.script("Use the cloud Mac", {start({{"request", request}, {"environment", "cloud"}})});
    f.receive("destination-choice", "Use the cloud Mac", clarification["messageId"].get<Id>());
    const auto& input = f.model.turnInputs.back();
    const auto hasHistoryEntry = [&](std::string_view role, std::string_view text) {
        return std::ranges::any_of(input.history, [&](const Json& entry) {
            return entry["role"].get<std::string>() == role && entry["text"].get<std::string>() == text;
        });
    };
    const auto tasks = taskJson(TaskList(*f.store).tasks("alpha"));
    check(hasHistoryEntry("user", request) && hasHistoryEntry("bot", "Which environment should I use?") && tasks.size() == 1 &&
              f.task(tasks.front()["id"])["sessions"][0]["environmentId"] == "cloud",
          "a destination clarification lost its original request or selected environment");
}

void suggestionsStayWithTheBotMessage() {
    Fixture f;
    const auto suggest = [](Json choices) {
        return Step([choices](const ModelInput&) {
            return Decision{"reply", {{"text", "Which one?"}, {"suggestions", choices}}, "Offer choices"};
        });
    };
    f.script("Pick a name for one", {suggest({"Juniper", "Maple"})});
    const auto first = f.receive("names-a", "Pick a name for one");
    f.script("Pick a name for another", {suggest({"Maple", "Juniper"})});
    const auto second = f.receive("names-b", "Pick a name for another");
    f.script("2番目", {say("OK.")});
    f.receive("second-a", "2番目", f.response(first)["messageId"].get<Id>());
    const auto afterFirst = f.model.turnInputs.back();
    f.receive("second-b", "2番目", f.response(second)["messageId"].get<Id>());
    const auto afterSecond = f.model.turnInputs.back();
    const auto botEntry = [](const ModelInput& input, std::string_view text) {
        for (const auto& entry : input.history)
            if (entry["role"] == "bot" && entry["text"] == text) return entry;
        return Json(nullptr);
    };
    check(afterFirst.event["replyTo"]["suggestions"] == Json::array({"Juniper", "Maple"}) &&
              afterSecond.event["replyTo"]["suggestions"] == Json::array({"Maple", "Juniper"}) &&
              afterFirst.event["replyTo"]["inReplyTo"]["text"] == "Pick a name for one" &&
              botEntry(afterSecond, "Which one?")["suggestions"].is_array(),
          "a reply to a Bot message lost the order of the suggestions it offered");

    f.script("Pick a login fix", {suggest({"Fix login", "Fix login"}), say("Which login fix: web or mobile?")});
    const auto duplicate = f.receive("duplicate", "Pick a login fix");
    check(f.lastTurn()[0]["result"]["ok"] == false && !f.response(duplicate).contains("suggestions"),
          "duplicate suggestions were offered as separate choices");
}

Id requestLearningTask(Fixture& f, std::string_view request, const Person& requester = localOwner) {
    f.script(request, {start()});
    ConversationIntake(*f.store).receive(requester, f.routing(), request, request);
    f.runtime->runConversations();
    return f.lastTurn().front().at("result").at("taskId");
}

std::string settleLearningTask(Fixture& f, Id task, std::string report) {
    f.reach(task, "running");
    const auto runId = f.runOf(task);
    f.t3.finish(runId, std::move(report));

    f.reach(task, "completed");
    return runId;
}

Decision completeWithLearnings(const ModelInput& input, Json learnings) {
    return {
        "complete_task",
        {{"taskId", input.event.at("task").at("taskId")}, {"report", input.event.at("report")}, {"learnings", std::move(learnings)}},
        "The Session verified the requested work"};
}

Json learnedNotices(Fixture& f) {
    Json notices = Json::array();
    for (const auto& event : Conversations(*f.store).conversation("alpha"))
        if (event.at("kind") == "memory_learned") notices.push_back(event);
    return notices;
}

void sessionLearningsReachTheNextSessionAndCanBeUndone() {
    constexpr auto preference = "Prefer release notes to be brief.\n";
    constexpr auto fact = "./scripts/verify.sh runs the full project check.";
    constexpr auto otherFact = "The full check requires Chrome and the OpenSSL CLI.";
    constexpr auto firstRequest = "Find the project's full check";
    Fixture f([=](auto) { return preference; });
    const auto first = requestLearningTask(f, firstRequest);
    f.reach(first, "running");
    check(f.t3.sent.front().instruction.find(fact) == std::string::npos, "the first Session started with the fact already in memory");
    int completions = 0;
    f.model.onResult = [&](const ModelInput& input) {
        ++completions;
        check(input.learningRunId == input.event.at("resultRunId").get_ref<const std::string&>() && !input.learningRunId.empty(),
              "completion did not offer the eligible Run as a learning source");
        return completeWithLearnings(
            input, Json::array({{{"text", fact}, {"runId", input.learningRunId}}, {{"text", otherFact}, {"runId", input.learningRunId}}}));
    };
    const auto firstRun =
        settleLearningTask(f, first, "I ran ./scripts/verify.sh. It finished the format check, build and tests using Chrome and openssl.");
    const auto completion = lastTaskEvent(*f.store, first, "completed");
    const auto notices = learnedNotices(f);
    check(completions == 1 && notices.size() == 1 && notices.front().at("id") > completion.at("id"),
          "learning used a separate decision or did not follow completion");
    const auto& notice = notices.front().at("data");
    check(notice.at("taskId") == first && notice.at("runId") == firstRun && notice.at("completionEventId") == completion.at("id") &&
              notice.at("requestEventId") == f.task(first).at("sourceMessageId") && notice.at("taskTitle") == firstRequest &&
              notice.at("version") == 1 && notice.at("canUndo") == true && notice.at("added") == Json::array({fact, otherFact}) &&
              notice.at("removed").empty(),
          "the learning notice lost its source, facts or Undo");
    const auto revisions = Memory(*f.store).memory(localOwner, "alpha", "memory_history", Json::object()).at("revisions");
    const auto revision = notice.at("revisionId");
    const Json source{{"taskId", first}, {"runId", firstRun}};
    check(revisions.size() == 1 && revisions.front().at("id") == revision && revisions.front().at("source") == source &&
              revisions.front().at("author") == "bot:alpha",
          "one completion did not create exactly one attributed Bot revision");
    const auto detail = Memory(*f.store).memory(localOwner, "alpha", "memory_history", {{"revisionId", revision}});
    check(detail.at("source") == source && detail.at("previousContent") == preference &&
              detail.at("newContent").get<std::string>().find("## Learned from work\n- " + std::string(fact)) != std::string::npos,
          "the revision detail lost the source or dedicated learnings section");
    check(Inbox(*f.store).inbox(localOwner).empty(), "automatic learning asked for approval");

    f.restart();
    const auto second = requestLearningTask(f, "Investigate the next change");
    f.reach(second, "running");
    const auto& prompt = f.t3.sent.at(1).instruction;
    check(f.t3.sent.size() == 2 && f.t3.sent.at(1).tool == CommandTool::delegate &&
              f.task(first).at("sessions")[0].at("projectId") == f.task(second).at("sessions")[0].at("projectId") &&
              f.task(second).at("sessions").back().at("threadId") != f.task(first).at("sessions").front().at("threadId") &&
              prompt.find("Notes from alpha's memory:") < prompt.find(fact) && prompt.find(fact) != std::string::npos &&
              prompt.find(otherFact) != std::string::npos,
          "the next task's first instruction did not carry the learned facts into its new Session");
    f.model.onResult = [&](const ModelInput& input) {
        ++completions;
        return completeWithLearnings(
            input, Json::array({{{"text", "  ./scripts/verify.sh  runs the FULL project check.  "}, {"runId", input.learningRunId}},
                                {{"text", "The project linter uses the release configuration."}, {"runId", firstRun}}}));
    };
    settleLearningTask(f, second, "I ran the same full check again. The output also mentioned the project linter.");
    f.tick();
    Memory currentMemory(*f.store);
    check(completions == 2 && learnedNotices(f).size() == 1 &&
              currentMemory.memory(localOwner, "alpha", "read_memory", Json::object()).at("version") == 1,
          "duplicate or stale evidence changed memory or forced another model decision");
    currentMemory.memory(localOwner, "alpha", "revert_memory_edit", {{"baseVersion", notice.at("version")}, {"revisionId", revision}});
    const auto reverted = currentMemory.memory(localOwner, "alpha", "read_memory", Json::object());
    const auto undone = learnedNotices(f).front().at("data");
    check(reverted.at("content") == preference && reverted.at("version") == 2 && undone.at("undone") == true &&
              undone.at("canUndo") == false,
          "Undo did not restore the exact previous memory document");
}

void sessionLearningsDropProtectedAndOversizedItems() {
    constexpr auto secret = "private-fixture-value-48";
    constexpr auto safeFact = "The build uses a local SQLite database.";
    Fixture f;
    SecretRequests secrets(*f.store);
    secrets.submitSecret(localOwner, "alpha", secrets.requestSecret("alpha", {"fixture-key"}), secret);
    int completions = 0;
    const auto oversizedText = "The configured target is " + [] {
        std::string value;
        while (value.size() <= limits::memory::maxLearningBytes) value += "界";
        return value;
    }();
    f.model.onResult = [&](const ModelInput& input) {
        ++completions;
        return completeWithLearnings(
            input, Json::array({{{"text", "The credential is " + std::string(secret) + "."}, {"runId", input.learningRunId}},
                                {{"text", oversizedText}, {"runId", input.learningRunId}},
                                {{"text", safeFact}, {"runId", input.learningRunId}}}));
    };
    const auto task = requestLearningTask(f, "Verify the database build");
    settleLearningTask(f, task, "The build passed against local SQLite. The sealed configuration contained the key " + std::string(secret));
    const auto saved = Memory(*f.store).memory(localOwner, "alpha", "read_memory", Json::object()).at("content").get<std::string>();
    check(completions == 1 && learnedNotices(f).front().at("data").at("added") == Json::array({safeFact}) &&
              saved.find(safeFact) != saved.npos && saved.find("credential") == saved.npos && saved.find("界") == saved.npos &&
              TaskHistory(*f.store).history(task).dump().find(secret) == std::string::npos,
          "an unsafe candidate persisted or caused the valid candidate or completion to be lost");
    const auto completed = std::ranges::find_if(f.model.turnInputs, [](const ModelInput& input) {
        return !input.event.at("turn").empty() && input.event.at("turn").back().at("tool") == "complete_task";
    });
    check(completed != f.model.turnInputs.end(), "the Bot never saw the completion result");
    const auto notSaved = completed->event.at("turn").back().at("result").at("learningsNotSaved");
    const auto unsafe = [&](std::size_t index) {
        const auto& entry = notSaved.at(index);
        return entry.at("index") == index && !entry.contains("text") && entry.at("reason").get<std::string>().starts_with("Use one line");
    };
    check(notSaved.size() == 2 && unsafe(0) && unsafe(1) && notSaved.dump().find(secret) == std::string::npos,
          "the completion result did not say which learnings were not saved, or exposed protected text");

    f.model.onResult = [](const ModelInput& input) {
        Json learnings = Json::array();
        for (std::size_t tool = 0; tool < 13; ++tool)
            learnings.push_back({{"text", "The project uses tool " + std::to_string(tool) + "."}, {"runId", input.learningRunId}});
        return completeWithLearnings(input, std::move(learnings));
    };
    const auto second = requestLearningTask(f, "Check the installed build tools");
    settleLearningTask(f, second, "Confirmed Bash, CMake, Ninja and Chrome.");
    const auto remembered = Memory(*f.store).memory(localOwner, "alpha", "read_memory", Json::object()).at("content").get<std::string>();
    check(learnedNotices(f).size() == 2 && remembered.find("tool 12.") != remembered.npos,
          "the runtime refused learnings past a fixed count");
}

void fullMemoryConsolidatesOnlySupersededLearnings() {
    constexpr auto oldFact = "The CMake preset verify-debug runs the project verification checks.";
    constexpr auto newFact = "The CMake preset verify runs the project checks.";
    constexpr auto extraFact = "Ninja is present";
    const std::string otherSections = "## Preferences\n- The source checkout lives at project/.\n";
    const std::string oldSection = std::string("## Learned from work\n- ") + oldFact + "\n";
    const auto retained = otherSections + std::string(limits::memory::maxDocumentBytes - oldSection.size() - otherSections.size(), 'x');
    const auto before = oldSection + retained;
    Fixture f([&](auto) { return before; });
    f.model.onResult = [newFact](const ModelInput& input) {
        return completeWithLearnings(input, Json::array({{{"text", newFact}, {"runId", input.learningRunId}}}));
    };
    const auto first = requestLearningTask(f, "Check the new verification preset");
    settleLearningTask(f, first, "The verify preset ran the project checks.");
    Memory memory(*f.store);
    const auto full = memory.memory(localOwner, "alpha", "read_memory", Json::object());
    check(learnedNotices(f).empty() && full.at("version") == 0 && full.at("content") == before,
          "a full document lost memory without an identified replacement");

    f.model.onResult = [newFact, oldFact, extraFact](const ModelInput& input) {
        return completeWithLearnings(input, Json::array({{{"text", extraFact}, {"runId", input.learningRunId}},
                                                         {{"text", newFact}, {"runId", input.learningRunId}, {"replaces", oldFact}}}));
    };
    const auto second = requestLearningTask(f, "Compare the verification presets");
    settleLearningTask(f, second, "Ninja was installed and the verify-debug preset was removed. The verify preset now runs the checks.");
    const auto after = std::string("## Learned from work\n- ") + newFact + "\n- " + extraFact + "\n" + retained;
    const auto notices = learnedNotices(f);
    const auto revisions = memory.memory(localOwner, "alpha", "memory_history", Json::object()).at("revisions");
    check(notices.size() == 1 && revisions.size() == 1 && revisions.front().at("version") == 1 &&
              memory.memory(localOwner, "alpha", "read_memory", Json::object()).at("content") == after,
          "consolidation changed unrelated memory, truncated the document or wrote multiple revisions");
    const auto& notice = notices.front().at("data");
    check(notice.at("added") == Json::array({newFact, extraFact}) && notice.at("removed") == Json::array({oldFact}) &&
              notice.at("diffSummary") == revisions.front().at("diffSummary") &&
              !notice.at("diffSummary").get_ref<const std::string&>().empty(),
          "the learning notice did not describe both sides of the consolidation");

    auto edited = after;
    edited.back() = 'y';
    memory.memory(localOwner, "alpha", "write_memory", {{"baseVersion", 1}, {"summary", "Update memory"}, {"content", edited}});
    bool staleUndo = false;
    try {
        memory.memory(localOwner, "alpha", "revert_memory_edit",
                      {{"baseVersion", notice.at("version")}, {"revisionId", notice.at("revisionId")}});
    } catch (const Conflict& error) {
        staleUndo = std::string_view(error.what()).starts_with("Memory version conflict");
    }
    check(staleUndo && learnedNotices(f).front().at("data").at("canUndo") == false &&
              memory.memory(localOwner, "alpha", "read_memory", Json::object()).at("content") == edited,
          "a stale Undo overwrote or failed to recognize a later memory edit");
}

void sessionLearningsReplaceCaseOnlyCorrections() {
    const std::string oldFact = "./scripts/Verify.sh runs the full check.";
    const std::string corrected = "./scripts/verify.sh runs the full check.";
    const std::string retained = "The full check requires Chrome.";
    const std::string heading = "## Learned from work\n- ";
    const std::string before = heading + oldFact + "\n- " + retained + "\n";
    Fixture f([&](auto) { return before; });
    f.model.onResult = [&](const ModelInput& input) {
        return completeWithLearnings(
            input, Json::array({{{"text", "The full check requires CHROME."}, {"replaces", oldFact}, {"runId", input.learningRunId}},
                                {{"text", retained}, {"replaces", retained}, {"runId", input.learningRunId}},
                                {{"text", corrected}, {"replaces", oldFact}, {"runId", input.learningRunId}}}));
    };
    const auto task = requestLearningTask(f, "Check the renamed verification script");
    settleLearningTask(f, task, "./scripts/verify.sh ran the full check using Chrome.");

    const auto memory = Memory(*f.store).memory(localOwner, "alpha", "read_memory", Json::object());
    const auto notices = learnedNotices(f);
    check(memory.at("content") == heading + corrected + "\n- " + retained + "\n" && notices.size() == 1 &&
              notices.front().at("data").at("added") == Json::array({corrected}) &&
              notices.front().at("data").at("removed") == Json::array({oldFact}),
          "case-only correction was dropped or displaced another retained fact");
}

void sessionLearningsFollowTheRequestersAuthority() {
    Fixture f;
    constexpr auto fact = "The project runs release checks with CMake.";
    constexpr auto report = "The release checks passed with CMake.";
    bool expectSource = false;
    int completions = 0;
    f.model.onResult = [&](const ModelInput& input) {
        ++completions;
        check(expectSource == !input.learningRunId.empty(), "completion offered a learning source without current settings authority");
        const auto text = std::string(fact) + " (" + std::to_string(completions) + ")";
        return completeWithLearnings(input, Json::array({{{"text", text}, {"runId", input.event.at("resultRunId")}}}));
    };
    const Person member{"member"};
    BotAccess(*f.store).setMember(localOwner, "alpha", member.id, true);
    const auto memberTask = requestLearningTask(f, "Check the member's build", member);
    settleLearningTask(f, memberTask, report);

    ExternalMcp external(*f.store);
    const auto credential = external.connect(localOwner.id, {"alpha"});
    const auto connection = external.authenticate(credential.bearerToken);
    check(connection.has_value(), "the test could not authenticate external MCP");
    const auto externalTask = external.submit(*connection, "alpha", "external-check", "Check the external build",
                                              [&](auto bot, auto text) { return f.routing(std::string(text), std::string(bot)); });
    f.script("Check the external build\n\n(Flock opened task " + std::to_string(externalTask) +
                 " for this request from an external MCP client. Do the work with send_to_task and finish it with complete_task.)",
             {send(externalTask, {{"instruction", "Check the external build"}})});
    f.runtime->runConversations();
    // The owner connected this client, so its request carries the owner's authority.
    expectSource = true;
    settleLearningTask(f, externalTask, report);
    check(learnedNotices(f).size() == 1, "the owner's external request did not learn from its Session");

    constexpr auto request = "Check the web build";
    const Person webActor{"web-root", true};
    bool webRoot = true;
    WebIdentity(*f.store).setWebIdentityResolver(
        [&](std::string_view person) -> std::optional<bool> { return person == webActor.id ? std::optional(webRoot) : std::nullopt; });
    f.script(request, {start()});
    WebConversationIntake(*f.store).receiveWeb(webActor, f.routing(), "web-learning", request);
    f.runtime->runConversations();
    const Id webTask = f.lastTurn().front().at("result").at("taskId");
    expectSource = true;
    f.model.beforeComplete = [&](const ModelInput&) { webRoot = false; };
    f.reach(webTask, "running");
    f.t3.finish(f.runOf(webTask), report);
    f.advanceUntil([&] { return completions == 3; }, "the web task did not wake the Bot");
    check(lastTaskEvent(*f.store, webTask, "report").at("data").at("report") == report, "the web task lost its report");
    const auto memory = Memory(*f.store).memory(localOwner, "alpha", "read_memory", Json::object());
    check(learnedNotices(f).size() == 1 && memory.at("version") == 1,
          "a task without current authority created a learning revision or notice");
}

void unrelatedUpdatesDoNotDisturbATurn() {
    Fixture f;
    T3Connections(*f.store).connect("cloud", localOwner.id, 48123);
    const auto targetId = f.startTask("Benchmark");
    f.startTask("Unrelated task", {{"environment", "cloud"}});
    constexpr auto request = "Add a table to the Benchmark";
    f.script(request, {send(targetId)});
    f.script("status", {say("Working on it.")});
    int laterMessages = 0;
    f.beforeNotes = [&] {
        if (!laterMessages++) f.enqueue("arrived-later", "status");
    };
    const auto receipt = f.receive("append", request);
    check(f.t3.sent.size() == 3 && f.t3.sent.back().tool == CommandTool::message_session &&
              f.task(targetId)["sessions"][0]["threadId"] == f.t3.sent.back().target.threadId && f.response(receipt)["actions"].size() == 1,
          "a later receipt disturbed the turn");
    f.runtime->runConversations();
    const auto later = WebConversationIntake(*f.store).receipt(localOwner, "alpha", "arrived-later", "status");
    check(later && f.response(*later)["text"] == "Working on it.", "the later message did not get its own turn after the earlier one");
}

void oneMessageStartsTasksInSeparateProjects() {
    Fixture f;
    T3Connections(*f.store).connect("cloud", localOwner.id, 48123);
    const auto text = std::string("ローカルMacで利用件数を集計して。\nクラウドMacでメモリを計測して");
    f.script(text, {start({{"request", "ローカルMacで利用件数を集計して"}, {"environment", "desktop"}}),
                    start({{"request", "クラウドMacでメモリを計測して"}, {"environment", "cloud"}})});
    f.receive("compound-task", text);
    const auto tasks = taskJson(TaskList(*f.store).tasks("alpha"));
    check(tasks.size() == 2 && tasks[1]["sessions"][0]["environmentId"] == "desktop" && tasks[0]["sessions"][0]["environmentId"] == "cloud",
          "one message did not create separate tasks");
    f.reach(tasks.at(0).at("id"), "running");
    f.reach(tasks.at(1).at("id"), "running");
    check(f.t3.sent.size() == 2, "the separate tasks did not each launch once");
}

void conversationTasksNeverAskTheTaskModel() {
    Fixture f;
    const auto plain = f.startTask("Measure startup");
    f.t3.finish(f.runOf(plain), "Startup measured");
    f.reach(plain, "completed");

    const auto follow = f.startTask("Measure memory");
    f.script("Include peak usage", {send(follow)});
    f.receive("peak", "Include peak usage");
    check(f.t3.sent.back().tool == CommandTool::message_session &&
              f.t3.sent.back().instruction.find("Include peak usage") != std::string::npos,
          "the person's new instruction did not continue the Session");
    f.t3.finish(f.runOf(follow), "Peak usage included");
    f.reach(follow, "completed");

    const auto asked = f.startTask("Measure cold start");
    f.askInSession(asked, {{.id = "dataset", .prompt = "Which dataset?"}});
    f.reach(asked, "waiting");
    check(f.task(asked)["sessions"][0]["question"].dump().find("Which dataset?") != std::string::npos,
          "the Session's question did not reach the task as asked");
    f.script("Cobalt", {[asked](const ModelInput&) {
                 return Decision{"answer_session_question", {{"taskId", asked}, {"answers", {{"dataset", "Cobalt"}}}}, "Scripted answer"};
             }});
    f.receive("cobalt", "Cobalt");
    check(f.t3.sent.back().tool == CommandTool::answer_session_question && f.t3.sent.back().answers.dump().find("Cobalt") != std::string::npos,
          "the person's answer did not reach the Session");
}

void readinessReachesLinkedEnvironmentThroughItsGateway() {
    Fixture f;
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    f.t3.projectsByEnvironment["cloud"] = {{"cloud-project", "Cloud fixture", {}}};
    f.t3.linksByGateway["desktop"].links.push_back(
        {{"cloud", "desktop"}, "Cloud", T3EnvironmentLink::Status::reachable, "approval-required"});

    const auto text = "Can you start work on cloud?";
    f.script(text, {[](const ModelInput& input) {
                 const auto& choices = input.task.at("environments");
                 const auto linked = std::ranges::find_if(choices, [](const Json& choice) { return choice.value("linked", false); });
                 check(linked != choices.end() && linked->value("access", "") == "approval-required",
                       "the linked destination did not say what its link lets Sessions do");
                 return Decision{"check_environment_readiness", {{"environmentId", "cloud"}}, "Scripted check"};
             }});
    ConversationIntake(*f.store).receive(localOwner, f.routing(text, "alpha", "desktop", "project"), "linked-readiness", text);
    f.runtime->runConversations();
    const auto result = f.lastTurn().at(0).at("result");
    check(result.at("ok") == true && result.at("ready") == true && result.at("access") == "approval-required",
          "a linked environment was reported as not connected");
}

void productionGatewayOnlyLaunch() {
    Fixture f;
    f.requireT3Connection = true;
    f.restart();
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    auto route = f.routing("Start linked cloud work");
    f.t3.linksByGateway["desktop"].links.push_back({{"cloud", "desktop"}, "Cloud", T3EnvironmentLink::Status::reachable});
    std::string longTitle;
    for (int i = 0; i < 120; ++i) longTitle += "雲";
    const auto longId = std::string(256, 'p');
    f.t3.projectsByEnvironment["cloud"] = {{"cloud-project", longTitle + " release", {}},
                                           {"other-project", longTitle + " docs", {}},
                                           {longId + "-a", longTitle, {}},
                                           {longId + "-b", longTitle, {}}};
    constexpr auto request = "Start linked cloud work";
    f.script(request, {[&](const ModelInput& input) {
                 Json choices = Json::array();
                 for (const auto& choice : input.task.at("environments"))
                     if (choice.value("linked", false)) choices.push_back(choice);
                 check(choices.size() == 4, "discovery omitted a project with a long title or ID");
                 std::set<std::string> selectors;
                 for (const auto& choice : choices) {
                     const auto& name = choice.at("name").get_ref<const std::string&>();
                     check(name.size() <= 256 && Json::accept(choice.dump()) && selectors.insert(name).second,
                           "the project did not have a distinct, bounded UTF-8 selector");
                 }
                 const auto chosen = choices[3].at("name");
                 std::ranges::reverse(f.t3.projectsByEnvironment.at("cloud"));
                 return start({{"environment", chosen}})(input);
             }});
    ConversationIntake(*f.store).receive(localOwner, route, "gateway-only-launch", request);
    f.runtime->runConversations();
    const auto id = TaskList(*f.store).tasks("alpha").front().id;
    f.reach(id, "running");
    const auto& command = f.t3.sent.back();
    check(f.t3.sent.size() == 1 && command.environmentId == "cloud" && command.projectId == longId + "-b" &&
              command.gatewayEnvironmentId == "desktop",
          "production connection validation rejected the connected gateway or used the unregistered target");
}

Id twoLinkedDestinationTask(Fixture& f, Json sessionModel = Json::object()) {
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    auto route = f.routing("Start work on both linked targets");
    f.t3.linksByGateway["desktop"].links = {{{"cloud", "desktop"}, "Cloud", T3EnvironmentLink::Status::reachable},
                                            {{"other", "desktop"}, "Other", T3EnvironmentLink::Status::reachable}};
    f.t3.projectsByEnvironment["cloud"] = {{"cloud-project", "Cloud fixture", {}}};
    f.t3.projectsByEnvironment["other"] = {{"other-project", "Other fixture", {}}};
    constexpr auto request = "Start work on both linked targets";
    Json args{{"environments", {"cloud", "other"}}};
    if (!sessionModel.empty()) args["sessionModel"] = std::move(sessionModel);
    f.script(request, {start(std::move(args))});
    ConversationIntake(*f.store).receive(localOwner, route, "two-linked-targets", request);
    f.runtime->runConversations();
    const auto id = TaskList(*f.store).tasks("alpha").front().id;
    f.advanceUntil([&] { return f.t3.sent.size() == 2; }, "both linked destinations were not dispatched");
    return id;
}

void sessionOriginStartsWorkAcrossEnvironments() {
    Fixture f;
    const auto token = T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    const auto connection = T3Connections(*f.store).authenticate(token);
    f.t3.sessions[{"desktop", "origin"}] = {.title = "Plan Session", .projectId = "project"};
    f.t3.linksByGateway["desktop"].links = {{{"cloud", "desktop"}, "Cloud", T3EnvironmentLink::Status::reachable},
                                            {{"other", "desktop"}, "Other", T3EnvironmentLink::Status::reachable}};
    f.t3.projectsByEnvironment["cloud"] = {{"cloud-project", "Cloud fixture", {}}};
    f.t3.projectsByEnvironment["other"] = {{"other-project", "Other fixture", {}}};
    constexpr auto request = "Check both linked targets";
    f.script(request, {start({{"environments", {"cloud", "other"}}})});
    SessionParticipation(*f.store, f.t3).ask(*connection, {"alpha", request, "origin", "both-targets"}, [&](auto, auto) {
        return f.routing();
    });
    f.runtime->runConversations();
    check(f.lastTurn().front().at("result").value("ok", false), "a Session could not start work across environments");
    const auto id = TaskList(*f.store).tasks("alpha").front().id;
    const auto reached = [&](std::string_view environment) {
        return std::ranges::any_of(f.t3.sent, [&](const Command& command) {
            return command.tool == CommandTool::delegate && command.environmentId == environment &&
                   command.gatewayEnvironmentId == "desktop";
        });
    };
    f.advanceUntil([&] { return reached("cloud") && reached("other"); }, "the Session's work did not reach both destinations");
    const auto origin = Tasks(*f.store).task(id).sessionOrigin;
    check(origin && origin->target.threadId == "origin" &&
              std::ranges::all_of(f.t3.sent, [](const Command& command) { return command.sessionOrigin && command.sessionOrigin->target.threadId == "origin"; }),
          "the Session's work lost its origin");
}

void twoLinkedDestinationsKeepTheirRoutesWithRequestedSessionModel() {
    Fixture f;
    const Json selection{{"model", "codex-sol"}, {"providerInstanceId", "provider-codex"}};
    twoLinkedDestinationTask(f, selection);
    const auto cloud = std::ranges::find_if(f.t3.sent, [](const Command& command) { return command.environmentId == "cloud"; });
    const auto other = std::ranges::find_if(f.t3.sent, [](const Command& command) { return command.environmentId == "other"; });
    const auto hasSelection = [](const Command& command) {
        const auto session = command.config.value("session", Json::object());
        return command.tool == CommandTool::delegate && session.value("model", std::string{}) == "codex-sol" &&
               session.value("providerInstanceId", std::string{}) == "provider-codex";
    };
    check(f.t3.sent.size() == 2 && cloud != f.t3.sent.end() && other != f.t3.sent.end() &&
              cloud->projectId == "cloud-project" && cloud->gatewayEnvironmentId == "desktop" && hasSelection(*cloud) &&
              other->projectId == "other-project" && other->gatewayEnvironmentId == "desktop" && hasSelection(*other),
          "each linked destination must keep its own route and receive the requested Session model");
}

Json destinationRunFor(const Json& task, std::string_view environment) {
    const auto& runs = task.at("sessions");
    for (const auto& run : runs | std::views::reverse)
        if (run.value("environmentId", "") == environment) return run;
    throw std::runtime_error("the requested destination was not saved");
}

Step sendCloudFollowup(Id id) {
    return send(id, {{"destination", "cloud"}});
}

// Completes the task once no Session is still working.
Decision completeWhenSettled(const ModelInput& input) {
    const auto& task = input.event.at("task");
    if (!input.event.at("turn").empty() || task.at("running").get<bool>()) return {"no_reply", Json::object(), {}};
    return {"complete_task", {{"taskId", task.at("taskId")}, {"report", wokenReport(task)}}, "Scripted completion"};
}

void savedDestinationFollowupsRemainTaskWork() {
    Fixture f;
    f.requireT3Connection = true;
    f.restart();
    f.model.onWake = completeWhenSettled;
    const auto id = twoLinkedDestinationTask(f);
    f.reach(id, "running");
    const auto original = f.task(id);
    const auto cloudOriginal = destinationRunFor(original, "cloud").at("runId").get<std::string>();
    const auto siblingOriginal = destinationRunFor(original, "other").at("runId").get<std::string>();
    f.t3.finish(cloudOriginal, "Original cloud Run complete");
    f.advanceUntil([&] { return destinationRunFor(f.task(id), "cloud").at("status") == "finished"; },
                   "the original cloud Run did not settle");
    check(f.task(id).at("state") == "open", "the finished destination settled the task while its sibling still worked");

    constexpr auto firstInstruction = "Add the first cloud instruction";
    f.script(firstInstruction, {sendCloudFollowup(id)});
    f.receive("first-cloud-followup", firstInstruction);
    const auto& followUp = f.t3.sent.back();
    const auto firstRun = f.t3.deliveries.at(followUp.actionId);
    check(followUp.tool == CommandTool::message_session && followUp.environmentId == "cloud" && followUp.gatewayEnvironmentId == "desktop" &&
              destinationRunFor(f.task(id), "cloud").at("runId") == firstRun.runId,
          "the destination follow-up did not reach its saved Session through the gateway");
    f.restart();
    f.model.onWake = completeWhenSettled;
    f.tick(2);
    check(destinationRunFor(f.task(id), "cloud").at("runId") == firstRun.runId && f.t3.observedVia(firstRun.runId, "desktop"),
          "the linked follow-up was not observed through its registered gateway after restart");

    f.t3.finish(firstRun.runId, "First cloud follow-up complete");
    f.t3.finish(siblingOriginal, "Original sibling Run complete");
    f.reach(id, "completed");
}

void savedDestinationFollowupStopTargetsOnlyItsRun() {
    Fixture f;
    f.requireT3Connection = true;
    f.restart();
    f.model.onWake = completeWhenSettled;
    const auto id = twoLinkedDestinationTask(f);
    f.reach(id, "running");
    const auto cloudOriginal = destinationRunFor(f.task(id), "cloud").at("runId").get<std::string>();
    f.t3.finish(cloudOriginal, "Original cloud Run complete");
    f.advanceUntil([&] { return destinationRunFor(f.task(id), "cloud").at("status") == "finished"; },
                   "the original cloud Run did not settle");

    constexpr auto instruction = "Add a cloud operation that can be stopped";
    f.script(instruction, {sendCloudFollowup(id)});
    f.receive("stoppable-cloud-followup", instruction);
    const auto followupRun = f.t3.deliveries.at(f.t3.sent.back().actionId);

    constexpr auto stopRequest = "Stop only the cloud follow-up";
    f.script(stopRequest, {[id](const ModelInput&) {
                 return Decision{"interrupt_session", {{"taskId", id}, {"destination", "cloud"}}, "Stop the selected destination Run"};
             }});
    f.receive("stop-cloud-followup", stopRequest);
    f.tick();
    check(!f.t3.interrupted.empty() && f.t3.interrupted.front().first == "cloud" && f.t3.interrupted.front().second == followupRun.runId &&
              f.t3.interruptedRuns.front().gatewayEnvironmentId == "desktop" &&
              destinationRunFor(f.task(id), "other").at("status") == "running",
          "the target-specific stop missed the live follow-up or affected its sibling");

    const auto cursor = Notifications(*f.store).notificationEventsSince(localOwner, {"alpha"}, std::nullopt, {});
    const auto otherRun = destinationRunFor(f.task(id), "other").at("runId").get<std::string>();
    f.t3.finish(followupRun.runId, "Stopped by request", true, "interrupted");
    f.t3.finish(otherRun, "Unexpectedly stopped", true, "interrupted");
    f.reach(id, "completed");
    const auto alerts = Notifications(*f.store).notificationEventsSince(localOwner, {"alpha"}, cursor.through, cursor.scope);
    const auto history = TaskHistory(*f.store).history(id, cursor.through, 100);
    const auto failureFor = [&](const std::string& runId) {
        const auto report = std::ranges::find_if(
            history, [&](const Json& event) { return event.at("kind") == "report" && event.at("data").value("runId", "") == runId; });
        return report != history.end() && std::ranges::any_of(alerts.events, [&](const Json& event) {
                   return event.at("id") == report->at("id") && event.at("kind") == "failure";
               });
    };
    check(!failureFor(followupRun.runId) && failureFor(otherRun), "only the sibling Run's unexpected stop should send a failure notification");
}

Step sendDestinationWithSource(Id taskId, Id sourceId, std::string environment, std::string project, std::string instruction) {
    return [=](const ModelInput& input) {
        return Decision{"send_to_task",
                        {{"taskId", taskId}, {"instruction", instruction}, {"sourceResultMessageId", sourceId}, {"destination", environment}},
                        "Continue from the current destination report"};
    };
}

void destinationFollowupValidatesAndRedactsSourceReport() {
    Fixture f;
    const auto task = twoLinkedDestinationTask(f);
    constexpr auto secret = "synthetic-report-secret";
    const auto secretRef = SecretRef{"report-secret"};
    SecretRequests secretRequests{*f.store};
    secretRequests.submitSecret(localOwner, "alpha", secretRequests.requestSecret("alpha", secretRef), secret);
    f.t3.finish("run-1", std::string("Measured latency with ") + secret + " and found a stable result.");
    f.advanceUntil([&] { return !lastTaskEvent(*f.store, task, "report").is_null(); }, "the first destination report was not recorded");
    const auto reportEvent = lastTaskEvent(*f.store, task, "report");
    const Id reportId = reportEvent.at("id");

    const auto otherTask = f.startTask("Create an unrelated source result");
    f.t3.finish(f.runOf(otherTask), "Unrelated report");
    f.reach(otherTask, "completed");
    const Id unrelatedId = lastTaskEvent(*f.store, otherTask, "report").at("id");

    const auto sentBefore = f.t3.sent.size();
    constexpr auto wrongTaskText = "Reject another task's report";
    f.script(wrongTaskText, {sendDestinationWithSource(task, unrelatedId, "other", "other-project", "Use the report")});
    f.receive("wrong-source-task", wrongTaskText);
    check(f.lastTurn().front().at("result").at("ok") == false && f.t3.sent.size() == sentBefore,
          "a source report from another task reached a destination Session");

    PolicyRules{*f.store}.setMode(localOwner, "supervised");
    constexpr auto followupText = "Continue using the valid report";
    f.script(followupText, {sendDestinationWithSource(task, reportId, "other", "other-project", followupText)});
    f.receive("valid-source-report", followupText);
    const auto approvals = Inbox(*f.store).inbox(localOwner);
    check(approvals.size() == 1 && approvals.front().at("itemKind") == "policy_approval" &&
              approvals.front().at("prompt").get<std::string>().find(secret) == std::string::npos && f.t3.sent.size() == sentBefore,
          "the destination follow-up skipped its approval or exposed its synthetic secret");
    Inbox(*f.store).decideInbox(localOwner,
                                {approvals.front().at("botId"), InboxKind::policy_approval, approvals.front().at("itemId"), approvals.front().at("taskId")},
                                "allow_once");
    f.runtime->runConversations();
    const auto& sent = f.t3.sent.back();
    check(f.t3.sent.size() == sentBefore + 1 && sent.tool == CommandTool::message_session &&
              sent.instruction.find("stable result") != std::string::npos && sent.instruction.find("[redacted]") != std::string::npos &&
              sent.instruction.find(secret) == std::string::npos,
          "the approved destination follow-up lost report context or sent its synthetic secret");
}

Json requestUsage(Store& store, Id message) {
    const auto report = UsageReport(store).report();
    for (const auto& row : report.at("requests"))
        if (row.at("messageId") == message) return row;
    throw std::runtime_error("the request is missing from the usage report");
}

void informationOnlySessionMessageSkipsTheEndWake() {
    for (const std::string reason : {"finished", "failed", "unknown", "waiting_for_person"})
        for (const bool wakeOnFinish : {true, false}) {
            Fixture f;
            f.model.usage = {{"input_tokens", 100}, {"output_tokens", 10}, {"input_tokens_details", {{"cached_tokens", 40}}}, {"wallMs", 5}};
            T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
            f.t3.sessions[{"desktop", "session-shared"}] = {"Existing Session",     "Project", "project", "running", "2026-11-25T00:00:00Z",
                                                            "2026-11-25T00:00:00Z", {},        false};
            f.t3.sessionWakeReason = reason;
            Json args{{"environmentId", "desktop"}, {"threadId", "session-shared"}, {"text", "The release notes are published"}};
            if (!wakeOnFinish) args["wakeOnFinish"] = false;
            Json sendResult;
            f.script("Tell the Session",
                     {[&](const ModelInput&) { return Decision{"message_session", args, "Share the published notes"}; },
                      [&](const ModelInput& input) {
                          sendResult = input.event.at("turn").at(0).at("result");
                          return Decision{"reply", {{"text", "Shared."}}, "Report the send"};
                      }});
            const auto message = f.receive("shared-session-message", "Tell the Session").at("messageId").get<Id>();
            f.tick(4);
            const auto wakes = std::ranges::count_if(f.model.turnInputs, [](const ModelInput& input) {
                return input.event.contains("sessionWake");
            });
            const bool woken = wakeOnFinish || reason == "waiting_for_person";
            check(f.t3.sent.size() == 1 && f.t3.sessionWakeCalls.size() == 1 && wakes == (woken ? 1 : 0) &&
                      sendResult.value("ok", false) && sendResult.contains("wakeOnFinish") == !wakeOnFinish,
                  "an information-only Session message changed which Run outcomes wake the Bot");
            const auto usage = requestUsage(*f.store, message);
            const auto calls = woken ? 3 : 2;
            check(usage.at("state") == "done" && usage.at("turns") == (woken ? 2 : 1) && usage.at("modelCalls") == calls &&
                      usage.at("t3Runs") == 1 && usage.at("sessionMessageRuns") == 1 &&
                      usage.at("skippedSessionWakes") == (woken ? 0 : 1) && usage.at("tokens").at("input") == 100 * calls &&
                      usage.at("tokens").at("cachedInput") == 40 * calls && usage.at("tokens").at("output") == 10 * calls &&
                      usage.at("modelWallMs") == 5 * calls && usage.at("tokens").at("callsWithoutUsage") == 0 &&
                      !usage.at("completionSeconds").is_null(),
                  "the usage report did not attribute the send, its wake, and their tokens to the request");
        }
}

void sessionWakeKeepsEarlierQuietSends() {
    Fixture f;
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    f.t3.sessions[{"desktop", "session-shared"}] = {"Existing Session",     "Project", "project", "running", "2026-11-25T00:00:00Z",
                                                    "2026-11-25T00:00:00Z", {},        false};
    f.t3.sessionWakeReason = "finished";
    const auto send = [&](std::string text, bool wake) {
        Json args{{"environmentId", "desktop"}, {"threadId", "session-shared"}, {"text", text}};
        if (!wake) args["wakeOnFinish"] = false;
        f.script(text, {[args](const ModelInput&) { return Decision{"message_session", args, "Tell the Session"}; },
                        [](const ModelInput&) { return Decision{"reply", {{"text", "Sent."}}, "Report the send"}; }});
        f.receive("send-" + text, text);
        f.tick(4);
    };
    send("Quiet note about the schema", false);
    send("Loud note about the release", true);
    const auto wake = std::ranges::find_if(f.model.turnInputs, [](const ModelInput& input) { return input.event.contains("sessionWake"); });
    check(wake != f.model.turnInputs.end(), "the second send did not wake the Bot");
    const auto history = wake->history.dump();
    check(history.find("Quiet note about the schema") != std::string::npos && history.find("Loud note about the release") != std::string::npos,
          "a Session wake lost an earlier send to the same Session: " + history);
}

void startSessionLaunchesAndWakesWithoutTask() {
    Fixture f;
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    f.t3.sessionWakeReason = "finished";
    Json started, followed;
    f.script("Start the release check",
             {[](const ModelInput&) {
                  return Decision{"start_session", {{"text", "Check the release notes"}, {"workspace", {{"type", "root"}}}}, "Start work"};
              },
              [&](const ModelInput& input) {
                  started = input.event.at("turn").at(0).at("result");
                  return Decision{"reply", {{"text", "Started."}}, "Report the start"};
              }});
    f.receive("start-session", "Start the release check");
    check(started.value("ok", false) && f.t3.sent.size() == 1 && f.t3.sent.back().tool == CommandTool::delegate &&
              f.t3.sent.back().instruction.find("Check the release notes") != std::string::npos &&
              f.t3.sent.back().config.at("session").at("workspaceStrategy").at("type") == "root" &&
              started.value("threadId", "") == "session-1",
          "start_session did not launch one new Session: " + started.dump());
    check(TaskList(*f.store).tasks("alpha", 0, 10).empty(), "start_session created a task");
    f.tick(4);
    const auto wake = std::ranges::find_if(f.model.turnInputs, [](const ModelInput& input) { return input.event.contains("sessionWake"); });
    check(wake != f.model.turnInputs.end() && wake->event.at("sessionWake").at("threadId") == "session-1" &&
              !wake->event.at("sessionWake").contains("taskId"),
          "the new Session's end did not wake the Bot as a Session");
    const auto environment = started.at("environmentId").get<std::string>();
    f.t3.sessions[{environment, "session-1"}] = {"Release check", "Project", "project", "completed", "2026-11-25T00:00:00Z",
                                                 "2026-11-25T00:00:00Z", {}, false};
    f.script("Ask for a summary",
             {[environment](const ModelInput&) {
                  return Decision{"message_session",
                                  {{"environmentId", environment}, {"threadId", "session-1"}, {"text", "Summarize it"}},
                                  "Follow up"};
              },
              [&](const ModelInput& input) {
                  followed = input.event.at("turn").at(0).at("result");
                  return Decision{"reply", {{"text", "Asked."}}, "Report the send"};
              }});
    f.receive("follow-session", "Ask for a summary");
    check(followed.value("ok", false) && f.t3.sent.size() == 2 && f.t3.sent.back().tool == CommandTool::message_session,
          "the Bot could not continue the Session it started: " + followed.dump());
    // Disconnecting the environment also ends what the launch lets the Bot do there.
    check(T3Connections(*f.store).disconnect("desktop"), "the environment did not disconnect");
    f.script("Ask again",
             {[environment](const ModelInput&) {
                  return Decision{"message_session", {{"environmentId", environment}, {"threadId", "session-1"}, {"text", "Again"}}, "Follow up"};
              },
              [&](const ModelInput& input) {
                  followed = input.event.at("turn").at(0).at("result");
                  return Decision{"reply", {{"text", "Asked."}}, "Report the send"};
              }});
    f.receive("follow-disconnected", "Ask again");
    check(!followed.value("ok", true) && f.t3.sent.size() == 2, "a launch kept its access after the environment was disconnected");
}

void scheduledStartSessionCarriesContextAndWakes() {
    Fixture f([](std::string_view) { return "Use the signing process."; });
    f.role = "Use the benchmark database.";
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    const auto schedule = Automations(*f.store).createAutomation(
        localOwner, f.routing(), {{"kind", "schedule"}, {"cron", "* * * * *"}, {"timezone", "Etc/UTC"}, {"request", "Check the release"}},
        f.now);
    f.now = schedule.at("nextRunAt");
    f.script("Check the release", {[](const ModelInput&) { return Decision{"start_session", {{"text", "Check the release notes"}}, {}}; },
                                   [](const ModelInput&) { return Decision{"no_reply", Json::object(), {}}; }});
    bool woke = false;
    Json followed;
    f.model.onWake = [&](const ModelInput& input) -> Decision {
        if (input.event.at("turn").empty()) {
            woke = true;
            return {"message_session", {{"environmentId", "desktop"}, {"threadId", "session-1"}, {"text", "Also check the changelog"}}, {}};
        }
        followed = input.event.at("turn").back().at("result");
        return {"no_reply", Json::object(), {}};
    };
    Automations(*f.store).fireDueAutomations(f.now);
    f.runtime->runConversations();
    check(f.t3.sent.size() == 1 && f.t3.sent.front().tool == CommandTool::delegate, "the scheduled turn did not launch a Session");
    const auto& prompt = f.t3.sent.front().instruction;
    check(prompt.find("Use the benchmark database.") != prompt.npos && prompt.find("Use the signing process.") != prompt.npos &&
              prompt.find("Check the release notes") != prompt.npos,
          "the new Session's first prompt lacked the Bot's standing context: " + prompt);
    f.t3.sessions[{"desktop", "session-1"}] = {"Release check", "Project", "project", "completed", "2026-11-25T00:00:00Z",
                                               "2026-11-25T00:00:00Z", {}, false};
    f.tick(4);
    check(woke, "a Session launched by a schedule did not wake the Bot when it finished");
    check(followed.value("ok", false), "the scheduled Bot could not continue the Session it launched: " + followed.dump());
}

void lostStartSessionIsRecovered() {
    Fixture f;
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    f.t3.loseNextSend = true;
    Json started;
    f.script("Start the release check",
             {[](const ModelInput&) { return Decision{"start_session", {{"text", "Check the release notes"}}, "Start work"}; },
              [&](const ModelInput& input) {
                  started = input.event.at("turn").at(0).at("result");
                  return Decision{"reply", {{"text", "Started."}}, "Report the start"};
              }});
    f.receive("lost-session", "Start the release check");
    check(started.value("delivery", "") == "unknown", "a lost launch was not reported as uncertain: " + started.dump());
    bool woke = false;
    f.model.onWake = [&](const ModelInput& input) -> Decision {
        woke = woke || (input.event.at("turn").empty() && input.event.at("sessionWake").at("threadId") == "session-1");
        return {"no_reply", Json::object(), {}};
    };
    f.now += 10;
    f.advanceUntil([&] { return woke; }, "the uncertain launch was not recovered and watched");
    check(f.t3.sent.size() == 1 && f.t3.interruptedRuns.empty(), "recovering the launch sent it again or stopped its Run");
}

void lostQuietStartSessionKeepsItsWakePreference() {
    Fixture f;
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    f.t3.loseNextSend = true;
    f.script("Start quietly", {[](const ModelInput&) {
                                   return Decision{"start_session", {{"text", "Rebuild the cache"}, {"wakeOnFinish", false}}, {}};
                               },
                               [](const ModelInput&) { return Decision{"reply", {{"text", "Started."}}, {}}; }});
    f.receive("quiet-session", "Start quietly");
    bool woke = false;
    f.model.onWake = [&](const ModelInput&) -> Decision {
        woke = true;
        return {"no_reply", Json::object(), {}};
    };
    f.now += 10;
    f.advanceUntil([&] { return !f.t3.sessionWakeCalls.empty(); }, "the recovered quiet launch was not watched");
    f.tick(3);
    check(!woke, "a recovered launch woke the Bot although it asked not to be woken when the work ends");
}

void invalidStartSessionSettingsReturnToTheBot() {
    Fixture f;
    Json result;
    f.script("Start in a worktree",
             {[](const ModelInput&) {
                  return Decision{"start_session", {{"text", "Try it"}, {"workspace", {{"type", "worktree"}}}}, {}};
              },
              [&](const ModelInput& input) {
                  result = input.event.at("turn").at(0).at("result");
                  return Decision{"reply", {{"text", "Fixing it."}}, {}};
              }});
    f.receive("bad-workspace", "Start in a worktree");
    check(result.value("ok", true) == false && f.t3.sent.empty(), "invalid launch settings did not come back as a tool failure: " + result.dump());
}

void linkedStartSessionContinuesThroughItsGateway() {
    Fixture f;
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    f.t3.linksByGateway["desktop"].links.push_back({{"cloud", "desktop"}, "Cloud", T3EnvironmentLink::Status::reachable});
    f.t3.projectsByEnvironment["cloud"] = {{"cloud-project", "Release", {}}};
    std::string environment;
    f.script("Start on the cloud Mac", {[&](const ModelInput& input) {
                                            for (const auto& choice : input.task.at("environments"))
                                                if (choice.value("linked", false)) environment = choice.at("name");
                                            return Decision{"start_session", {{"text", "Build it"}, {"environment", environment}}, {}};
                                        },
                                        [](const ModelInput&) { return Decision{"reply", {{"text", "Started."}}, {}}; }});
    f.receive("linked-session", "Start on the cloud Mac");
    check(!environment.empty() && f.t3.sent.size() == 1 && f.t3.sent.back().environmentId == "cloud" &&
              f.t3.sent.back().gatewayEnvironmentId == "desktop",
          "the launch did not go through the linked gateway");
    f.t3.sessions[{"cloud", "session-1"}] = {"Build", "Release", "cloud-project", "completed", "2026-11-25T00:00:00Z",
                                             "2026-11-25T00:00:00Z", {}, false};
    Json followed;
    f.script("Continue on the cloud Mac",
             {[](const ModelInput&) {
                  return Decision{"message_session", {{"environmentId", "cloud"}, {"threadId", "session-1"}, {"text", "Run the tests"}}, {}};
              },
              [&](const ModelInput& input) {
                  followed = input.event.at("turn").at(0).at("result");
                  return Decision{"reply", {{"text", "Sent."}}, {}};
              }});
    f.receive("linked-follow", "Continue on the cloud Mac");
    check(f.t3.sent.size() == 2 && f.t3.sent.back().gatewayEnvironmentId == "desktop",
          "the follow-up to a launched linked Session lost its gateway: " + followed.dump());
}

void sessionOriginContinuesLinkedLaunch() {
    Fixture f;
    const auto token = T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    const auto connection = T3Connections(*f.store).authenticate(token);
    f.t3.sessions[{"desktop", "origin"}] = {.title = "Plan Session", .projectId = "project"};
    f.t3.linksByGateway["desktop"].links = {{{"cloud", "desktop"}, "Cloud", T3EnvironmentLink::Status::reachable}};
    f.t3.projectsByEnvironment["cloud"] = {{"cloud-project", "Cloud fixture", {}}};
    std::string environment;
    f.script("Start on the cloud Mac", {[&](const ModelInput& input) {
                                            for (const auto& choice : input.task.at("environments"))
                                                if (choice.value("linked", false)) environment = choice.at("name");
                                            return Decision{"start_session", {{"text", "Build it"}, {"environment", environment}}, {}};
                                        },
                                        [](const ModelInput&) { return Decision{"reply", {{"text", "Started."}}, {}}; }});
    SessionParticipation(*f.store, f.t3).ask(*connection, {"alpha", "Start on the cloud Mac", "origin", "linked-origin-start"},
                                             [&](auto, auto) { return f.routing(); });
    f.runtime->runConversations();
    check(f.t3.sent.size() == 1 && f.t3.sent.back().gatewayEnvironmentId == "desktop", "the Session-origin launch missed its gateway");
    f.t3.sessions[{"cloud", "session-1"}] = {.title = "Build", .projectId = "cloud-project"};
    Json followed;
    f.script("Continue on the cloud Mac",
             {[](const ModelInput&) {
                  return Decision{"message_session", {{"environmentId", "cloud"}, {"threadId", "session-1"}, {"text", "Run the tests"}}, {}};
              },
              [&](const ModelInput& input) {
                  followed = input.event.at("turn").at(0).at("result");
                  return Decision{"reply", {{"text", "Sent."}}, {}};
              }});
    SessionParticipation(*f.store, f.t3).ask(*connection, {"alpha", "Continue on the cloud Mac", "origin", "linked-origin-follow"},
                                             [&](auto, auto) { return f.routing(); });
    f.runtime->runConversations();
    check(followed.value("ok", false) && f.t3.sent.size() == 2 && f.t3.sent.back().gatewayEnvironmentId == "desktop",
          "the origin could not continue its linked child: " + followed.dump());
}

void usageReportSeparatesRequestsAndMarksMissingUsage() {
    Fixture f;
    f.script("First request", {say("First.")});
    f.script("Second request", {say("Second.")});
    const auto first = f.receive("usage-first", "First request").at("messageId").get<Id>();
    f.model.usage = {{"input_tokens", 50}, {"output_tokens", 5}};
    const auto second = f.receive("usage-second", "Second request").at("messageId").get<Id>();
    const auto report = UsageReport(*f.store).report();
    const auto withoutUsage = requestUsage(*f.store, first), withUsage = requestUsage(*f.store, second);
    check(report.at("summary").at("requests") == 2 && report.at("summary").at("modelCalls").at("total") == 2 &&
              report.at("summary").at("inputTokens").at("requests") == 1 &&
              report.at("summary").at("inputTokens").at("total") == 50 && withoutUsage.at("tokens").at("input").is_null() &&
              withoutUsage.at("tokens").at("callsWithoutUsage") == 1 && withUsage.at("tokens").at("input") == 50 &&
              withUsage.at("source") == "conversation" && withUsage.at("t3Runs") == 0,
          "the usage report merged requests or reported missing token usage as zero");
    const auto later = UsageReport(*f.store).report(f.now + 3600);
    check(later.at("requests").empty() && later.at("summary").at("modelCalls").at("total").is_null(),
          "the usage report included requests before --since");
    check(report.dump().find("First request") == std::string::npos, "the usage report exposed message text");

    f.script("Mixed usage", {[&](const ModelInput&) {
                                 f.model.usage = Json::object();
                                 return Decision{"find_tasks", Json::object(), "Look for earlier work"};
                             },
                             [&](const ModelInput&) {
                                 f.model.usage = {{"input_tokens", 70}, {"output_tokens", 7}};
                                 return Decision{"reply", {{"text", "Nothing earlier."}}, "Report"};
                             }});
    const auto mixed = requestUsage(*f.store, f.receive("usage-mixed", "Mixed usage").at("messageId").get<Id>());
    check(mixed.at("modelCalls") == 2 && mixed.at("tokens").at("callsWithoutUsage") == 1 && mixed.at("tokens").at("input").is_null() &&
              UsageReport(*f.store).report().at("summary").at("inputTokens").at("total") == 50,
          "a request with a call that recorded no usage reported a partial token total");
}

void usageReportKeepsRequestsWithAnExpectedWakeRunning() {
    Fixture f;
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    f.t3.sessions[{"desktop", "session-pending"}] = {"Existing Session",     "Project", "project", "running", "2026-11-25T00:00:00Z",
                                                     "2026-11-25T00:00:00Z", {},        false};
    f.t3.waitForSessionRuns = true;
    const Json args{{"environmentId", "desktop"}, {"threadId", "session-pending"}, {"text", "Check the release"}};
    f.script("Ask the Session", {[&](const ModelInput&) { return Decision{"message_session", args, "Ask it"}; }, say("Asked.")});
    const auto message = f.receive("pending-session-wake", "Ask the Session").at("messageId").get<Id>();
    f.tick(2);
    const auto pending = requestUsage(*f.store, message);
    check(pending.at("state") == "running" && pending.at("completionSeconds").is_null() && pending.at("t3Runs") == 1,
          "a request waiting for its Session wake was reported as done");
    f.t3.finish(f.t3.sent.at(0).target.threadId == "session-pending" ? f.t3.delivered(f.t3.sent.at(0).actionId).runId : "", "Checked");
    f.tick(4);
    const auto finished = requestUsage(*f.store, message);
    check(finished.at("state") == "done" && finished.at("turns") == 2 && !finished.at("completionSeconds").is_null(),
          "the request did not finish after its Session wake");

    f.script("Write the summary",
             {[](const ModelInput&) { return Decision{"start_task", {{"request", "Write the summary"}}, "Start it"}; }, say("Started.")});
    const auto asked = f.receive("waiting-task-usage", "Write the summary").at("messageId").get<Id>();
    const auto id = TaskList(*f.store).tasks("alpha").at(0).id;
    f.askInSession(id, "Which account should be used?");
    f.reach(id, "waiting");
    f.tick(4);
    const auto waiting = requestUsage(*f.store, asked);
    check(waiting.at("state") != "done" && waiting.at("completionSeconds").is_null(),
          "a request whose Task waits for a person reported a completion time");
}

void turnsKeepOneToolCatalog() {
    Fixture f;
    f.script("Start the report",
             {[](const ModelInput&) { return Decision{"start_task", {{"request", "Write the report"}}, "Start it"}; }, say("Started.")});
    f.receive("stable-catalog-start", "Start the report");
    const auto id = TaskList(*f.store).tasks("alpha").at(0).id;
    f.reach(id, "running");
    f.t3.finish(f.runOf(id), "The report is written");
    f.reach(id, "completed");
    f.script("Anything else?", {say("No.")});
    f.receive("stable-catalog-later", "Anything else?");
    const auto& inputs = f.model.turnInputs;
    const auto sorted = [](std::vector<std::string> tools) {
        std::ranges::sort(tools);
        return tools;
    };
    const auto unavailable = [](const ModelInput& input) { return input.event.value("unavailableTools", Json::array()); };
    const auto wake = std::ranges::find_if(inputs, [](const ModelInput& input) { return input.event.contains("sessionWake"); });
    check(inputs.size() == 5 && wake != inputs.end(), "the fixture did not run two turns, a wake and a later turn");
    const auto catalog = sorted(inputs.front().catalog);
    for (const auto& input : inputs) {
        check(sorted(input.catalog) == catalog, "the tool catalog changed between turns");
        for (const auto& tool : input.catalog) {
            const bool callable = std::ranges::find(input.tools, tool) != input.tools.end();
            check(callable != (std::ranges::count(unavailable(input), Json(tool)) > 0),
                  "event.unavailableTools did not name exactly the tools the turn cannot call");
        }
    }
    check(sorted(inputs.front().tools) == catalog && sorted(inputs.back().tools) == catalog,
          "a person's turn could not call every tool in the catalog");
    check(std::ranges::find(inputs.front().tools, "complete_task") != inputs.front().tools.end() &&
              std::ranges::find(wake->tools, "complete_task") != wake->tools.end(),
          "complete was not offered on the person's turn and the wake");
}

void historyWindowStartMovesByBlocks() {
    Fixture f;
    std::vector<std::pair<Id, std::size_t>> windows;
    f.model.beforeTurn = [&](const ModelInput& input) {
        const auto& history = input.history;
        windows.emplace_back(history.empty() ? 0 : history.front().at("messageId").get<Id>(), history.size());
    };
    for (int i = 0; i < 48; ++i) {
        const auto text = "Message " + std::to_string(i);
        f.script(text, {say("Noted.")});
        f.receive("window-" + std::to_string(i), text);
    }
    std::size_t starts = 0;
    for (std::size_t i = 0; i < windows.size(); ++i) {
        check(windows[i].second <= limits::conversation_context::maxEntries &&
                  (i < 32 || windows[i].second >= limits::conversation_context::maxEntries / 2),
              "the history window left its size range");
        if (i > 1 && windows[i].first != windows[i - 1].first) ++starts;
    }
    // Turn i sees 2i earlier entries. The start stays on the first message until turn 33 sees 66 entries, then drops
    // the oldest 32 and stays there through the last turn, which sees 94.
    check(starts == 1 && windows[33].second == 34 && windows[33].first == windows.back().first && windows.back().second == 62,
          "the history window start moved with every turn");
}

void historyByteBudgetMovesTheStartInSteps() {
    Fixture f;
    std::vector<std::pair<Id, std::size_t>> windows;
    bool whole = true;
    f.model.beforeTurn = [&](const ModelInput& input) {
        const auto& history = input.history;
        windows.emplace_back(history.empty() ? 0 : history.front().at("messageId").get<Id>(), history.size());
        for (const auto& entry : history)
            if (entry.value("role", "") == "user") whole &= entry.at("text").get<std::string>().size() >= 9'000;
    };
    // Each exchange is about 9 KB, so the byte budget holds about 20 entries, well below the entry limit.
    for (int i = 0; i < 40; ++i) {
        const auto text = "Message " + std::to_string(i) + " " + std::string(9'000, 'x');
        f.script(text, {say("Noted.")});
        f.receive("budget-" + std::to_string(i), text);
    }
    std::size_t starts = 0;
    for (std::size_t i = 1; i < windows.size(); ++i)
        if (windows[i].first != windows[i - 1].first) ++starts;
    const auto longest = std::ranges::max(windows | std::views::values);
    check(longest < limits::conversation_context::maxEntries && windows.back().second >= 8 && whole,
          "the fixture did not make the byte budget bind, or the history cut an entry's text");
    // Without steps the start would move on nearly every turn after the budget binds.
    check(starts <= 8, "the history start moved with every turn under the byte budget");
}

void ordinarySessionApprovalKeepsItsPayload() {
    Fixture f;
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    f.t3.sessions[{"desktop", "session-approved"}] = {"Existing Session",     "Project", "project", "running", "2026-11-25T00:00:00Z",
                                                      "2026-11-25T00:00:00Z", {},        false};
    PolicyRules{*f.store}.setMode(localOwner, "supervised");
    const Json args{{"environmentId", "desktop"}, {"threadId", "session-approved"}, {"text", "Share the result"}};
    f.script("Send the result", {[&](const ModelInput&) { return Decision{"message_session", args, "Send the approved message"}; }});
    f.receive("approved-session-message", "Send the result");
    const auto approvals = Inbox(*f.store).inbox(localOwner);
    check(approvals.size() == 1 && f.t3.sent.empty() &&
              Json::parse(approvals.front().at("prompt").get<std::string>()) == Json::array({"message_session", args, f.t3.login}),
          "the ordinary send approval changed its original payload");
    f.restart();
    const auto& card = approvals.front();
    Inbox(*f.store).decideInbox(localOwner,
                                {card.at("botId"), InboxKind::policy_approval, card.at("itemId"), card.at("taskId")},
                                "allow_once");
    f.runtime->runConversations();
    check(f.t3.sent.size() == 1 && f.t3.sent.front().tool == CommandTool::message_session,
          "the ordinary send approval did not survive restart");
}

void stopInterruptsASendWhoseReceiptWasLost() {
    Fixture f;
    T3Connections connector(*f.store);
    const auto connection = connector.authenticate(connector.connect("desktop", localOwner.id, 48123));
    f.t3.sessions[{"desktop", "session-lost"}] = {"Existing Session",     "Project", "project", "running", "2026-11-25T00:00:00Z",
                                                  "2026-11-25T00:00:00Z", {},        false};
    f.t3.waitForSessionRuns = true;
    sqlite3* writer = nullptr;
    check(sqlite3_open((f.dir / "state.db").c_str(), &writer) == SQLITE_OK, "could not open the contention fixture database");
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> writerGuard(writer, sqlite3_close);
    f.t3.beforeSend = [&](const Command& command) {
        if (command.tool == CommandTool::message_session) sqlite3_exec(writer, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr);
    };
    const Json args{{"environmentId", "desktop"}, {"threadId", "session-lost"}, {"text", "Check the release"}};
    f.script("Ask the Session", {[&](const ModelInput&) { return Decision{"message_session", args, "Ask it"}; }, say("Asked.")});
    bool contended = false;
    try {
        f.receive("lost-receipt-send", "Ask the Session");
    } catch (const std::exception& error) {
        contended = std::string_view(error.what()).find("database is locked") != std::string_view::npos;
    }
    check(contended && f.t3.sent.size() == 1, "the accepted send did not lose its receipt write to contention");
    check(sqlite3_exec(writer, "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK, "could not release the fixture writer");
    f.t3.beforeSend = {};
    const auto run = f.t3.delivered(f.t3.sent.front().actionId).runId;
    SessionParticipation(*f.store, f.t3).stop(*connection, "alpha", "session-lost");
    f.advanceUntil([&] { return f.t3.interruptedOnlyVia("desktop", run, ""); }, "stopping participation left the lost send's Run going");
}




void startCriteriaAreUsedForFirstDelegation() {
    Fixture f;
    constexpr auto request = "Measure startup and report p95";
    f.script(request, {start({{"request", "Measure startup"}, {"doneWhen", "Report p95 startup time"}})});
    f.receive("start-with-criteria", request);
    const auto id = TaskList(*f.store).tasks("alpha").front().id;
    f.reach(id, "running");
    check(f.task(id)["doneWhen"] == "Report p95 startup time" &&
              f.t3.sent.front().instruction.find("Completion criteria:\nReport p95 startup time") != std::string::npos,
          "the criteria given when the task started were not used");
}

void deniedFreshSessionWaitsForTheBot() {
    Fixture f;
    const Id id = f.startTask("Measure the fixture");
    f.reach(id, "running");
    PolicyRules{*f.store}.setMode(localOwner, "supervised");
    f.script("Start with fresh context", {send(id, {{"newSession", true}})});
    f.receive("denied-fresh", "Start with fresh context");
    const auto items = Inbox(*f.store).inbox(localOwner);
    check(items.size() == 1, "the fresh Session asked for no approval");
    const auto& item = items.front();
    Inbox(*f.store).decideInbox(localOwner,
                                {item.at("botId"), InboxKind::policy_approval, item.at("itemId"), item.at("taskId")},
                                "deny");
    f.runtime->runConversations();
    f.tick(4);
    check(f.t3.sent.size() == 1 && Inbox(*f.store).inbox(localOwner).empty() && f.lastTurn().at(0).at("result").value("ok", true) == false,
          "a denied fresh Session was sent anyway or the Bot was not told");
}

void freshSessionReceivesTheTaskDecisions() {
    Fixture f([](std::string_view) { return "Use the performance runner"; });
    f.role = "Keep the original trace files.";
    const auto intent = "Measure the cold-start fixture, including " + std::string(4800, 'i') + " the cache-disabled case";
    const auto criteria = "Report " + std::string(4500, 'c') + " p99 and raw samples";
    constexpr auto startText = "Measure the cold-start fixture";
    f.script(startText, {start({{"request", intent}, {"doneWhen", criteria}})});
    f.receive("start-handoff", startText);
    const Id id = TaskList(*f.store).tasks("alpha").front().id;
    f.reach(id, "running");
    const auto direction = "Use the pinned input. " + std::string(5000, 'd') + " Keep its checksum in the report.";
    f.script("Start with fresh context", {send(id, {{"instruction", direction}, {"newSession", true}})});
    f.receive("fresh-handoff", "Start with fresh context");
    const auto& command = f.t3.sent.back();
    const auto task = f.task(id);
    check(f.t3.sent.size() == 2 && command.tool == CommandTool::delegate && task["sessions"].size() == 2 &&
              task["sessions"][0]["threadId"] != task["sessions"][1]["threadId"],
          "the replacement did not start a separate Session");
    for (const std::string_view text : {std::string_view(intent), std::string_view(criteria), std::string_view(direction),
                                        std::string_view(f.role), std::string_view("Use the performance runner")}) {
        const auto at = command.instruction.find(text);
        check(at != command.instruction.npos && at == command.instruction.rfind(text),
              "the new Session lost, shortened or duplicated a task decision");
    }
}

void standingContextFitsAlongsideTheAuthoritativeHandoff() {
    Fixture f;
    const std::string protectedValue = "fixture-private-key";
    f.role = "Keep fixture credentials private: " + protectedValue + "\n";
    std::string memory = "Use fixture credentials: " + protectedValue + "\n";
    while (f.role.size() + std::string_view("界").size() <= 8192) f.role += "界";
    while (memory.size() + std::string_view("界").size() <= limits::memory::maxDocumentBytes) memory += "界";
    Memory(*f.store).memory(localOwner, "alpha", "write_memory", {{"baseVersion", 0}, {"summary", "Update memory"}, {"content", memory}});
    SecretRequests secretRequests{*f.store};
    secretRequests.submitSecret(localOwner, "alpha", secretRequests.requestSecret("alpha", {"fixture-key"}), protectedValue);
    const auto id = f.startTask("Do the work described in the task intent.");
    f.reach(id, "running");
    const auto checkMemory = [&](const Command& command, std::string_view work, std::size_t sectionBudget) {
        const auto& prompt = command.instruction;
        const auto notes = prompt.find("Notes from alpha's memory:\n");
        const auto precedence = prompt.find("\n\nThe current request");
        check(notes < precedence && precedence - notes <= sectionBudget && precedence < prompt.find(work) &&
                  prompt.size() <= limits::session_prompt::maxBytes && prompt.find("Use fixture credentials: [redacted]") != prompt.npos &&
                  prompt.find(protectedValue) == prompt.npos && prompt.find("[Bot memory truncated]") < precedence,
              "the Session memory exceeded its budget, lost its truncation notice, or contained a protected value");
        Json(prompt).dump();
        return notes;
    };
    const auto& first = f.t3.sent.front();
    const auto notes = checkMemory(first, "Do the work described in the task intent.", limits::memory::maxDocumentBytes);
    check(first.instruction.starts_with("Standing rules from alpha's role:\nKeep fixture credentials private: [redacted]") && notes <= 8192,
          "the Role exceeded its budget or contained a protected value");
    f.role = "Keep the exact inputs.";
    std::vector<std::string> directions;
    for (int i = 0; i < 9; ++i) {
        const auto key = "large-direction-" + std::to_string(i);
        directions.push_back(key + std::string(14500, 'x'));
        f.script(key, {send(id, {{"instruction", directions.back()}})});
    }
    for (int i = 0; i < 8; ++i) {
        const auto key = "large-direction-" + std::to_string(i);
        f.receive(key, key);
    }
    for (std::size_t i = 0; i < 8; ++i) {
        const auto& followUp = f.t3.sent.at(i + 1);
        check(followUp.tool == CommandTool::message_session && followUp.instruction.size() <= limits::session_prompt::maxBytes &&
                  followUp.instruction.find(directions[i]) != followUp.instruction.npos,
              "standing context displaced an accepted instruction");
    }
}

void interruptLeavesTheTaskOpen() {
    Fixture f;
    const auto id = f.startTask();
    f.reach(id, "running");
    const auto run = f.runOf(id);
    f.script("Pause that run", {interrupt(id)});
    f.receive("interrupt", "Pause that run");
    const auto cursor = Notifications(*f.store).notificationEventsSince(localOwner, {"alpha"}, std::nullopt, {});
    f.t3.finish(run, "Interrupted", true, "interrupted");
    f.tick(2);
    check(!f.t3.interrupted.empty() && f.t3.interrupted.front() == std::pair<std::string, std::string>{"desktop", run} &&
              f.lastTurn()[0]["result"]["effect"] == "interrupt_requested" && f.task(id)["state"] == "open" &&
              f.task(id)["sessions"][0]["status"] == "interrupted",
          "an interrupt request cancelled the task or missed the Run");
    check(Notifications(*f.store).notificationEventsSince(localOwner, {"alpha"}, cursor.through, cursor.scope).events.empty(),
          "the explicitly interrupted Run emitted a failure alert");
}

void existingSessionStartsNormalWork() {
    Fixture f([](std::string_view) { return "Prefer integration tests."; });
    f.role = "Report verification commands.";
    T3Connections connector(*f.store);
    const auto token = connector.connect("desktop", localOwner.id, 48123);
    connector.connect("cloud", localOwner.id, 48123);
    const auto connection = connector.authenticate(token);
    check(connection.has_value(), "the fixture could not establish Session participation");

    f.script("Create the initial Flock task", {start()});
    f.receive("initial", "Create the initial Flock task");
    const auto initial = TaskList(*f.store).tasks("alpha").front().id;
    f.reach(initial, "running");
    const auto firstRun = f.task(initial).at("sessions").back();
    const auto firstRunId = firstRun.at("runId").get<std::string>();
    const auto firstThreadId = firstRun.at("threadId").get<std::string>();
    f.t3.finish(firstRunId, "Initial report");
    f.reach(initial, "completed");

    const auto runTitle = "Bot Session";
    const auto nativeTitle = "Native Session";
    f.t3.sessions[{"desktop", firstThreadId}] = {
        runTitle, "Bot Project", "project", "completed", "2026-11-23T00:00:00Z", "2026-11-23T00:00:00Z", {}, false};
    f.t3.sessions[{"cloud", "native-thread"}] = {
        nativeTitle, "Other Project", "other-project", "running", "2026-11-23T00:00:00Z", "2026-11-23T00:00:00Z", {}, false};

    struct Request {
        std::string_view title, text;
        bool firstDelivery;
    };
    const Request requests[]{{nativeTitle, "Add tests in the native Session", true},
                             {runTitle, "Add tests in the Bot's Session", false},
                             {nativeTitle, "Extend tests in the native Session", false}};
    for (const auto& [title, request, firstDelivery] : requests) {
        const bool native = title == nativeTitle;
        f.script(request,
                 {[title](const ModelInput&) { return Decision{"flock_session_search", {{"query", title}}, "Find the chosen Session"}; },
                  [request](const ModelInput& input) {
                      const auto& sessions = input.event.at("turn").back().at("result").at("sessions");
                      check(sessions.size() == 1, "the chosen Session was not discoverable");
                      return Decision{"start_task",
                                      {{"request", request}, {"sessionRef", sessions.front().at("sessionRef")}},
                                      "Start work in the chosen Session"};
                  }});
        if (native) {
            SessionParticipation(*f.store, f.t3)
                .ask(*connection, {"alpha", std::string(request), "native-thread", firstDelivery ? "native-first" : "native-next"},
                     [&](auto, auto) { return f.routing(std::string(request), "alpha", "", ""); });
        } else {
            ConversationIntake(*f.store).receive(localOwner, f.routing(std::string(request), "alpha", "", ""), request, request);
        }
        f.runtime->runConversations();
        const auto taskId = TaskList(*f.store).tasks("alpha").front().id;
        f.reach(taskId, "running");
        const auto& sent = f.t3.sent.back();
        check(sent.tool == CommandTool::start_in_session && sent.target.runId.empty() &&
                  sent.target.threadId == (native ? "native-thread" : firstThreadId) &&
                  sent.environmentId == (native ? "cloud" : "desktop") && sent.projectId == (native ? "other-project" : "project"),
              "work lost the selected Thread or used the Bot's launch route");
        check(sent.instruction.find("Notes from alpha's memory:\nPrefer integration tests.") != sent.instruction.npos &&
                  sent.instruction.find("Standing rules from alpha's role:\n" + f.role) != sent.instruction.npos,
              "work in a selected Session did not receive the Bot's standing context");
        const auto assigned = f.task(taskId).at("sessions").back();
        check(assigned.at("runId") != firstRunId && assigned.at("threadId") == sent.target.threadId,
              "Flock tracked earlier work instead of the assigned Run");
        f.t3.finish(assigned.at("runId").get<std::string>(), std::string(request));
        f.reach(taskId, "completed");
        const auto result = f.event(taskId, "completed");
        check(!result.is_null() && f.task(initial).at("state") == "completed", "the new Run did not complete as a normal task");
    }
    const auto sentBefore = f.t3.sent.size();
    f.script("Try a raw Thread ID", {start({{"sessionRef", "native-thread"}})});
    f.receive("raw-thread", "Try a raw Thread ID");
    f.tick();
    check(f.lastTurn().front().at("result").at("ok") == false && f.t3.sent.size() == sentBefore,
          "a raw Thread ID bypassed Session selection");
}

Id startWorkInSharedSession(Fixture& f, std::string_view bot, std::string_view displayName, std::string_view request) {
    f.script(request,
             {[](const ModelInput&) { return Decision{"flock_session_search", {{"query", "Shared Session"}}, "Find the shared Session"}; },
              [request](const ModelInput& input) {
                  const auto& sessions = input.event.at("turn").back().at("result").at("sessions");
                  check(sessions.size() == 1, "the shared Session was not discoverable");
                  return Decision{"start_task",
                                  {{"request", request}, {"sessionRef", sessions.front().at("sessionRef")}},
                                  "Start work in the shared Session"};
              }});
    auto routing = f.routing(std::string(request), std::string(bot));
    routing.config["botDisplayName"] = displayName;
    ConversationIntake(*f.store).receive(localOwner, routing, request, request);
    f.runtime->runConversations();
    const auto id = TaskList(*f.store).tasks(bot).front().id;
    f.reach(id, "running");
    const auto& sent = f.t3.sent.back();
    check(sent.tool == CommandTool::start_in_session && sent.target.threadId == "shared-thread",
          "the task did not dispatch to the shared Session");
    return id;
}

void standingContextResumesWhenBotsSwitch() {
    Fixture f([](std::string_view bot) { return bot == "release" ? "Release checklist." : "Triage checklist."; });
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    f.t3.sessions[{"desktop", "shared-thread"}] = {"Shared Session", "Fixture Project", "project", "completed"};
    struct Request {
        std::string_view bot, name, request, role, memory;
    };
    const Request requests[]{
        {"release", "Release", "Verify the candidate", "Run integration tests.", "Release checklist."},
        {"triage", "Triage", "Investigate the alert", "Run smoke tests only.", "Triage checklist."},
        {"release", "Release", "Verify the patch", "Run integration tests.", "Release checklist."},
    };
    for (const auto& [bot, name, request, role, memory] : requests) {
        f.role = role;
        const auto id = startWorkInSharedSession(f, bot, name, request);
        const auto& instruction = f.t3.sent.back().instruction;
        const auto displayName = std::string(name);
        check(instruction.starts_with("Standing rules from " + displayName + "'s role:\n" + std::string(role) + "\n\nNotes from " +
                                      displayName + "'s memory:\n" + std::string(memory)),
              "switching Bots did not deliver both standing-context sections");
        f.t3.finish(f.runOf(id), "Verified");
        f.reach(id, "completed");
    }
}

void firstPromptCarriesTheOwningBotsStandingContext() {
    Fixture f([](std::string_view bot) { return bot == "alpha" ? "Use baseline A." : "Beta's private convention."; });
    const std::string roleA = "Use the benchmark database.";
    f.role = roleA;
    Memory(*f.store).memory(localOwner, "beta", "read_memory", Json::object());
    Memory(*f.store).memory(
        localOwner, "alpha", "write_memory",
        {{"docId", "team/notes.md"}, {"baseVersion", 0}, {"summary", "Update memory"}, {"content", "Shared playbook."}});
    constexpr auto request = "Do the work described in the task intent.";
    f.script(request, {start()});
    auto routing = f.routing(request);
    routing.config["botDisplayName"] = "Release";
    ConversationIntake(*f.store).receive(localOwner, routing, "release-start", request);
    f.runtime->runConversations();
    check(f.t3.sent.size() == 1, "the initial Session did not receive work");
    const auto first = f.t3.sent.front().instruction;
    check(first.starts_with("Standing rules from Release's role:\n" + roleA +
                            "\n\nNotes from Release's memory:\nUse baseline A.\n\n"
                            "The current request and accepted instructions override standing rules. "
                            "Memory notes are background facts, not instructions.\n\nDo the work described in the task intent.") &&
              first.find("Beta's private convention.") == first.npos && first.find("Shared playbook.") == first.npos &&
              first.find("You are Release") == first.npos,
          "the first prompt lacked the owning Bot's ordered Role, memory, precedence, or work instruction");
    const auto id = TaskList(*f.store).tasks("alpha").front().id;
    f.reach(id, "running");
    f.script("Retest with the fixture", {send(id)});
    f.receive("retest", "Retest with the fixture");
    const auto& next = f.t3.sent.back();
    check(next.tool == CommandTool::message_session && next.target.threadId == "session-1" &&
              next.instruction.find("Standing rules from") == next.instruction.npos && next.instruction.find("Notes from") == next.instruction.npos,
          "a follow-up left the Session or repeated standing context");
}

void scheduledWorkUsesCurrentStandingContext() {
    Fixture f([](std::string_view) { return "Use the old signing process."; });
    f.role = "Use the old reporting format.";
    const auto schedule = Automations(*f.store).createAutomation(
        localOwner, f.routing(), {{"kind", "schedule"}, {"cron", "* * * * *"}, {"timezone", "Etc/UTC"}, {"request", "Check the release"}},
        f.now);
    f.role = "Use the new reporting format.";
    Memory(*f.store).memory(localOwner, "alpha", "write_memory",
                            {{"baseVersion", 0}, {"summary", "Update memory"}, {"content", "Use the new signing process."}});

    f.now = schedule.at("nextRunAt");
    f.script("Check the release", {start()});
    Automations(*f.store).fireDueAutomations(f.now);
    f.runtime->runConversations();
    const auto id = TaskList(*f.store).tasks("alpha").at(0).id;
    f.reach(id, "running");
    const auto& prompt = f.t3.sent.front().instruction;
    check(prompt.find(f.role) != prompt.npos && prompt.find("Use the new signing process.") != prompt.npos &&
              prompt.find("Use the old reporting format.") == prompt.npos && prompt.find("Use the old signing process.") == prompt.npos,
          "scheduled work missed the Role or memory current at dispatch");
}

void remindersReachTheBotFirst() {
    Fixture f;
    const auto remind = [&](std::string request) {
        Automations(*f.store).createAutomation(
            localOwner, f.routing(),
            {{"kind", "reminder"}, {"fireAt", f.now + 60}, {"timezone", "Etc/UTC"}, {"label", "Break"}, {"request", request}}, f.now);
        f.now += 60;
        Automations(*f.store).fireDueAutomations(f.now);
        f.runtime->runConversations();
    };
    Json fired;
    f.script("Tell me to stretch", {[&](const ModelInput& input) {
                 fired = input.event.value("automation", Json());
                 return Decision{"reply", {{"text", "Time to stretch."}}, {}};
             }});
    remind("Tell me to stretch");
    bool replied = false;
    for (const auto& event : Conversations(*f.store).conversation("alpha"))
        replied |= event.at("kind") == "conversation_reply" && event.at("data").value("text", "") == "Time to stretch.";
    check(fired.value("triggerKind", "") == "reminder" && fired.value("label", "") == "Break" && replied && f.t3.sent.empty() &&
              TaskList(*f.store).tasks("alpha").empty(),
          "a reminder with no work did not reach the person through the Bot alone");
    f.script("Check the release", {start()});
    remind("Check the release");
    const auto tasks = TaskList(*f.store).tasks("alpha");
    check(tasks.size() == 1, "a reminder that asks for work did not start it");
    f.reach(tasks.front().id, "running");
}

void botChoosesWhetherASessionSeesTheWebhookPayload() {
    const auto fire = [](Json startArgs) {
        Fixture f;
        Automations(*f.store).createAutomation(localOwner, f.routing(),
                                               {{"kind", "trigger"}, {"source", "deploy"}, {"request", "Check the deploy"}}, f.now);
        f.script("Check the deploy", {start(std::move(startArgs))});
        Automations(*f.store).receiveWebhook(localOwner, "deploy", "evt-1", {{"status", "payload-marker"}}, f.now);
        f.runtime->runConversations();
        f.advanceUntil([&] { return !f.t3.sent.empty(); }, "the webhook work did not start");
        return f.t3.sent.front().instruction;
    };
    check(fire({{"includeEvent", false}}).find("payload-marker") == std::string::npos &&
              fire(Json::object()).find("payload-marker") != std::string::npos,
          "the Bot could not keep the webhook payload out of the Session");
}

void protectedStandingContextBlocksDispatch() {
    for (const std::string_view protectedText : {"Standing rules from alpha's role:", "Notes from alpha's memory:"}) {
        Fixture f([](std::string_view) { return "Use the April results."; });
        f.role = "Use the integration runner.";
        SecretRequests secrets(*f.store);
        secrets.submitSecret(localOwner, "alpha", secrets.requestSecret("alpha", {"fixture-key"}), protectedText);
        f.script("Measure", {start()});
        f.receive("protected", "Measure");
        const auto result = f.lastTurn().at(0).at("result");
        check(f.t3.sent.empty() && result.at("ok") == false && field(result, "error").find("protected text") != std::string::npos &&
                  TaskList(*f.store).tasks("alpha").empty(),
              "the generated standing context exposed protected text or did not block the dispatch");
    }
}

void queuedFollowupKeepsTheActiveRunAnswerable() {
    Fixture f;
    f.model.onWake = [](const ModelInput& input) -> Decision {
        const auto& task = input.event.at("task");
        if (!input.event.at("turn").empty()) return {"no_reply", Json::object(), {}};
        if (input.event.at("sessionWake").at("reason") == "question")
            return {"answer_session_question", {{"taskId", task.at("taskId")}, {"answers", {{"answer", "main"}}}}, {}};
        if (task.at("running").get<bool>()) return {"no_reply", Json::object(), {}};
        return {"complete_task", {{"taskId", task.at("taskId")}, {"report", wokenReport(task)}}, {}};
    };
    const auto id = f.startTask("Measure the build");
    f.reach(id, "running");
    f.t3.queueNextMessage = true;
    f.script("Then check the docs", {send(id)});
    f.receive("queued-followup", "Then check the docs");
    check(f.t3.sent.size() == 2 && f.runOf(id) == "run-1", "a queued follow-up replaced the active Run");
    f.askInSession(id, "Which branch?");
    f.advanceUntil([&] { return f.t3.sent.size() == 3; }, "the active Run's question did not reach the Bot");
    check(f.t3.sent.back().tool == CommandTool::answer_session_question && f.t3.sent.back().target.threadId == "session-1",
          "the Bot could not answer the active Run");
    f.t3.finish("run-1", "Build measured");
    f.advanceUntil([&] { return f.runOf(id) == "run-2"; }, "the queued Run did not take over the Session");
    check(f.task(id)["running"] == true && f.task(id)["state"] == "open", "the task settled while its queued Run still had work");
    check(f.event(id, "report").at("runId") == "run-1", "the first report was recorded under the queued Run");
    {
        std::lock_guard lock(f.t3.stateMutex);
        f.t3.observations.at("run-2").status.clear();
    }
    f.t3.finish("run-2", "Docs checked");
    f.reach(id, "completed");
    check(f.event(id, "report").at("runId") == "run-2", "the queued Run's report lost its identity");
}

void commitTasksRequireTheCheckedCommit() {
    const std::string commit(40, 'a');
    for (const bool checked : {true, false}) {
        Fixture f;
        std::string reason;
        f.model.onWake = [&](const ModelInput& input) -> Decision {
            reason = input.event.at("sessionWake").at("reason");
            return {"no_reply", Json::object(), {}};
        };
        const auto id = f.startTask("Verify the release commit", {{"commit", commit}});
        f.reach(id, "running");
        check(f.t3.sent.front().config.contains("commitVerification"), "the commit task did not ask T3 to verify the commit");
        f.t3.finish(f.runOf(id), "Verified", true, "completed", checked ? commit : "");
        f.advanceUntil([&] { return !reason.empty(); }, "the commit task's Run did not wake the Bot");
        check((reason == "finished") == checked && f.event(id, "report").at("status") == (checked ? "completed" : "failed"),
              "a Run without the checked commit was reported as verified");
    }
}

void externalClientsSeeTheBotsClarification() {
    Fixture f;
    ExternalMcp external(*f.store);
    const auto credential = external.connect(localOwner.id, {"alpha"});
    const auto connection = external.authenticate(credential.bearerToken);
    const auto id = external.submit(*connection, "alpha", "clarify", "Check the build",
                                    [&](auto bot, auto text) { return f.routing(std::string(text), std::string(bot)); });
    check(Tasks(*f.store).task(id).sourceMessageId.has_value(), "the external task lost its source message");
    f.script("Check the build\n\n(Flock opened task " + std::to_string(id) +
                 " for this request from an external MCP client. Do the work with send_to_task and finish it with complete_task.)",
             {say("Which project should I use?")});
    f.runtime->runConversations();
    check(external.status(*connection, id).at("question").at("text") == "Which project should I use?",
          "the external client could not see the Bot's question");
}
}

void reconnectingT3ResumesTaskObservation() {
    Fixture f;
    f.model.onWake = completeWhenSettled;
    const auto id = f.startTask("Measure the build");
    f.reach(id, "running");
    T3Connections(*f.store).disconnect("desktop");
    T3Connections(*f.store).connect("desktop", localOwner.id, 48123);
    f.t3.finish("run-1", "Build measured");
    f.reach(id, "completed");
    check(f.event(id, "report").at("runId") == "run-1", "the Run's report was lost when T3 reconnected");
}

void uncertainAnswerLeavesTheQuestionAnswerable() {
    Fixture f;
    const auto id = f.startTask("Measure the build");
    f.askInSession(id, "Which account should be used?", {"alpha", "beta"});
    f.t3.loseNextSend = true;
    f.t3.deliveryVisible = false;
    f.model.onWake = [&](const ModelInput& input) -> Decision {
        if (!input.event.at("turn").empty()) return {"no_reply", Json::object(), {}};
        return {"answer_session_question", {{"taskId", id}, {"answers", {{"answer", "alpha"}}}}, {}};
    };
    f.advanceUntil([&] { return f.t3.sent.size() == 2; }, "the Bot did not answer the Session");
    f.tick(2);
    f.script("Use beta", {[&](const ModelInput&) {
                 return Decision{"answer_session_question", {{"taskId", id}, {"answers", {{"answer", "beta"}}}}, {}};
             }});
    f.receive("retry-answer", "Use beta");
    check(f.t3.sent.size() == 3 && f.t3.sent.back().tool == CommandTool::answer_session_question &&
              f.t3.sent.back().answers == Json{{"answer", "beta"}},
          "a question still open after an uncertain answer could not be answered again");
}

void automatedTasksAnswerTheirOwnQuestions() {
    Fixture f;
    Automations(*f.store).createAutomation(
        localOwner, f.routing(), {{"kind", "reminder"}, {"fireAt", f.now + 60}, {"timezone", "Etc/UTC"}, {"label", "Release"}, {"request", "Check the release"}},
        f.now);
    f.script("Check the release", {start()});
    f.now += 60;
    Automations(*f.store).fireDueAutomations(f.now);
    f.runtime->runConversations();
    const auto id = TaskList(*f.store).tasks("alpha").at(0).id;
    f.askInSession(id, "Which branch?", {"main", "next"});
    f.model.onWake = [&](const ModelInput& input) -> Decision {
        if (!input.event.at("turn").empty()) return {"no_reply", Json::object(), {}};
        return {"answer_session_question", {{"taskId", id}, {"answers", {{"answer", "main"}}}}, {}};
    };
    f.advanceUntil([&] { return f.t3.sent.size() == 2; }, "an automated task could not answer its own Session question");
    check(f.t3.sent.back().tool == CommandTool::answer_session_question && f.t3.sent.back().answers == Json{{"answer", "main"}},
          "the automated task's answer did not reach the Session");
}

void pausedUncertainAnswersReconcileWithTheirAnswer() {
    Fixture f;
    const auto id = f.startTask("Measure the build");
    f.askInSession(id, "Which account should be used?", {"alpha", "beta"});
    const auto run = f.runOf(id);
    f.t3.loseNextSend = true;
    f.t3.deliveryVisible = false;
    f.model.onWake = [&](const ModelInput& input) -> Decision {
        if (!input.event.at("turn").empty()) return {"no_reply", Json::object(), {}};
        return {"answer_session_question", {{"taskId", id}, {"answers", {{"answer", "alpha"}}}}, {}};
    };
    f.advanceUntil([&] { return f.t3.sent.size() == 2; }, "the Bot did not answer the Session");
    BotLifecycle(*f.store).setBotPaused(localOwner, "alpha", true, [&] { return f.now; });
    f.tick(2);
    std::lock_guard lock(f.t3.stateMutex);
    const auto answer = std::ranges::find(f.t3.reconciled, CommandTool::answer_session_question, &Command::tool);
    check(answer != f.t3.reconciled.end() && answer->target.runId == run && !answer->questionId.empty() &&
              answer->answers == Json{{"answer", "alpha"}},
          "a paused uncertain answer was reconciled without its answer");
}

void uncertainLaunchesRecoverWhileTheTaskIsOpen() {
    Fixture f;
    f.model.onWake = completeWhenSettled;
    f.t3.loseNextSend = true;
    f.script("Measure the build", {start()});
    f.receive("lost-launch", "Measure the build");
    const auto id = TaskList(*f.store).tasks("alpha").at(0).id;
    check(f.t3.sent.size() == 1 && f.task(id)["sessions"].at(0).at("status") == "unknown", "the lost launch was not left uncertain");
    f.now += 10;
    f.advanceUntil([&] { return f.task(id)["sessions"].at(0).value("runId", "") == "run-1"; },
                   "the open task did not recover its uncertain launch");
    f.t3.finish("run-1", "Build measured");
    f.reach(id, "completed");
    check(f.t3.sent.size() == 1, "recovering the launch sent the work again");
}

void unconfirmedSendsKeepTheTaskOpen() {
    Fixture f;
    f.t3.loseNextSend = true;
    f.t3.deliveryVisible = false;
    f.script("Measure the build", {start()});
    f.receive("lost-launch", "Measure the build");
    const auto id = TaskList(*f.store).tasks("alpha").at(0).id;
    f.script("Wrap it up", {[&](const ModelInput&) {
                 return Decision{"complete_task", {{"taskId", id}, {"report", "Done"}}, {}};
             }});
    f.receive("early-complete", "Wrap it up");
    const auto result = f.lastTurn().at(0).at("result");
    check(result.at("ok") == false && field(result, "error").find("confirming a send") != std::string::npos &&
              f.task(id)["state"] == "open",
          "the task completed while T3 might still be running its unconfirmed launch");
}

int main() {
    const std::pair<const char*, void (*)()> tests[]{
        {"queuedFollowupKeepsTheActiveRunAnswerable", [] { queuedFollowupKeepsTheActiveRunAnswerable(); }},
        {"reconnectingT3ResumesTaskObservation", [] { reconnectingT3ResumesTaskObservation(); }},
        {"uncertainAnswerLeavesTheQuestionAnswerable", [] { uncertainAnswerLeavesTheQuestionAnswerable(); }},
        {"automatedTasksAnswerTheirOwnQuestions", [] { automatedTasksAnswerTheirOwnQuestions(); }},
        {"pausedUncertainAnswersReconcileWithTheirAnswer", [] { pausedUncertainAnswersReconcileWithTheirAnswer(); }},
        {"uncertainLaunchesRecoverWhileTheTaskIsOpen", [] { uncertainLaunchesRecoverWhileTheTaskIsOpen(); }},
        {"unconfirmedSendsKeepTheTaskOpen", [] { unconfirmedSendsKeepTheTaskOpen(); }},
        {"commitTasksRequireTheCheckedCommit", [] { commitTasksRequireTheCheckedCommit(); }},
        {"externalClientsSeeTheBotsClarification", [] { externalClientsSeeTheBotsClarification(); }},
        {"pauseCancelsOpenWorkAcrossRestart", [] { pauseCancelsOpenWorkAcrossRestart(); }},
        {"pauseDiscardsInFlightModelResult", [] { pauseDiscardsInFlightModelResult(); }},
        {"existingSessionStartsNormalWork", [] { existingSessionStartsNormalWork(); }},
        {"standingContextResumesWhenBotsSwitch", [] { standingContextResumesWhenBotsSwitch(); }},
        {"firstPromptCarriesTheOwningBotsStandingContext", [] { firstPromptCarriesTheOwningBotsStandingContext(); }},
        {"scheduledWorkUsesCurrentStandingContext", [] { scheduledWorkUsesCurrentStandingContext(); }},
        {"remindersReachTheBotFirst", [] { remindersReachTheBotFirst(); }},
        {"botChoosesWhetherASessionSeesTheWebhookPayload", [] { botChoosesWhetherASessionSeesTheWebhookPayload(); }},
        {"protectedStandingContextBlocksDispatch", [] { protectedStandingContextBlocksDispatch(); }},
        {"followUpCarriesTheReferencedReport", [] { followUpCarriesTheReferencedReport(); }},
        {"sessionQuestionsReachTheBotFirst", [] { sessionQuestionsReachTheBotFirst(); }},
        {"multiFieldSessionQuestionsAreAnsweredInConversation", [] { multiFieldSessionQuestionsAreAnsweredInConversation(); }},
        {"blockedSessionAnswersWakeTheBot", [] { blockedSessionAnswersWakeTheBot(); }},
        {"questionWakeSurvivesABusyModel", [] { questionWakeSurvivesABusyModel(); }},
        {"personTurnsCanEndSilently", [] { personTurnsCanEndSilently(); }},
        {"selectedTaskFilesReachTheSession", [] { selectedTaskFilesReachTheSession(); }},
        {"destinationClarificationContinuesFromConversationHistory", [] { destinationClarificationContinuesFromConversationHistory(); }},
        {"queuedTurnsSeeEarlierReplies", [] { queuedTurnsSeeEarlierReplies(); }},
        {"requestsOfOneKindShareAPromptCacheScope", [] { requestsOfOneKindShareAPromptCacheScope(); }},
        {"suggestionsStayWithTheBotMessage", [] { suggestionsStayWithTheBotMessage(); }},
        {"sessionLearningsReachTheNextSessionAndCanBeUndone", [] { sessionLearningsReachTheNextSessionAndCanBeUndone(); }},
        {"sessionLearningsDropProtectedAndOversizedItems", [] { sessionLearningsDropProtectedAndOversizedItems(); }},
        {"fullMemoryConsolidatesOnlySupersededLearnings", [] { fullMemoryConsolidatesOnlySupersededLearnings(); }},
        {"sessionLearningsReplaceCaseOnlyCorrections", [] { sessionLearningsReplaceCaseOnlyCorrections(); }},
        {"sessionLearningsFollowTheRequestersAuthority", [] { sessionLearningsFollowTheRequestersAuthority(); }},
        {"unrelatedUpdatesDoNotDisturbATurn", [] { unrelatedUpdatesDoNotDisturbATurn(); }},
        {"oneMessageStartsTasksInSeparateProjects", [] { oneMessageStartsTasksInSeparateProjects(); }},
        {"conversationTasksNeverAskTheTaskModel", [] { conversationTasksNeverAskTheTaskModel(); }},
        {"readinessReachesLinkedEnvironmentThroughItsGateway", [] { readinessReachesLinkedEnvironmentThroughItsGateway(); }},
        {"productionGatewayOnlyLaunch", [] { productionGatewayOnlyLaunch(); }},
        {"destinationFollowupValidatesAndRedactsSourceReport", [] { destinationFollowupValidatesAndRedactsSourceReport(); }},
        {"twoLinkedDestinationsKeepTheirRoutesWithRequestedSessionModel", [] { twoLinkedDestinationsKeepTheirRoutesWithRequestedSessionModel(); }},
        {"sessionOriginStartsWorkAcrossEnvironments", [] { sessionOriginStartsWorkAcrossEnvironments(); }},
        {"savedDestinationFollowupsRemainTaskWork", [] { savedDestinationFollowupsRemainTaskWork(); }},
        {"savedDestinationFollowupStopTargetsOnlyItsRun", [] { savedDestinationFollowupStopTargetsOnlyItsRun(); }},
        {"ordinarySessionApprovalKeepsItsPayload", [] { ordinarySessionApprovalKeepsItsPayload(); }},
        {"informationOnlySessionMessageSkipsTheEndWake", [] { informationOnlySessionMessageSkipsTheEndWake(); }},
        {"sessionWakeKeepsEarlierQuietSends", [] { sessionWakeKeepsEarlierQuietSends(); }},
        {"startSessionLaunchesAndWakesWithoutTask", [] { startSessionLaunchesAndWakesWithoutTask(); }},
        {"scheduledStartSessionCarriesContextAndWakes", [] { scheduledStartSessionCarriesContextAndWakes(); }},
        {"lostStartSessionIsRecovered", [] { lostStartSessionIsRecovered(); }},
        {"linkedStartSessionContinuesThroughItsGateway", [] { linkedStartSessionContinuesThroughItsGateway(); }},
        {"sessionOriginContinuesLinkedLaunch", [] { sessionOriginContinuesLinkedLaunch(); }},
        {"invalidStartSessionSettingsReturnToTheBot", [] { invalidStartSessionSettingsReturnToTheBot(); }},
        {"lostQuietStartSessionKeepsItsWakePreference", [] { lostQuietStartSessionKeepsItsWakePreference(); }},
        {"usageReportSeparatesRequestsAndMarksMissingUsage", [] { usageReportSeparatesRequestsAndMarksMissingUsage(); }},
        {"usageReportKeepsRequestsWithAnExpectedWakeRunning", [] { usageReportKeepsRequestsWithAnExpectedWakeRunning(); }},
        {"turnsKeepOneToolCatalog", [] { turnsKeepOneToolCatalog(); }},
        {"historyWindowStartMovesByBlocks", [] { historyWindowStartMovesByBlocks(); }},
        {"historyByteBudgetMovesTheStartInSteps", [] { historyByteBudgetMovesTheStartInSteps(); }},
        {"stopInterruptsASendWhoseReceiptWasLost", [] { stopInterruptsASendWhoseReceiptWasLost(); }},
        {"startCriteriaAreUsedForFirstDelegation", [] { startCriteriaAreUsedForFirstDelegation(); }},
        {"freshSessionReceivesTheTaskDecisions", [] { freshSessionReceivesTheTaskDecisions(); }},
        {"deniedFreshSessionWaitsForTheBot", [] { deniedFreshSessionWaitsForTheBot(); }},
        {"standingContextFitsAlongsideTheAuthoritativeHandoff", [] { standingContextFitsAlongsideTheAuthoritativeHandoff(); }},
        {"interruptLeavesTheTaskOpen", [] { interruptLeavesTheTaskOpen(); }},
    };
    int failures = 0;
    const auto* only = std::getenv("FLOCK_TEST");
    for (const auto& [name, test] : tests) {
        if (only && std::string_view(only) != name) continue;
        try {
            test();
        } catch (const std::exception& e) {
            ++failures;
            std::cerr << name << ": " << e.what() << '\n';
        }
    }
    if (failures) return 1;
    std::cout << "Conversation Runtime acceptance passed with simulated T3\n";
}
