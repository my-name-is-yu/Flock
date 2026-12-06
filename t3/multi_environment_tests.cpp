#include "flock/conversation_intake.hpp"
#include "../tests/support.hpp"
#include "flock/task_control.hpp"
#include "flock/task_history.hpp"
#include "flock/task_list.hpp"
#include "internal.hpp"
#include "flock/tasks.hpp"
#include "flock/board_inbox.hpp"
#include "flock/intake.hpp"
#include "flock/json.hpp"
#include "flock/model.hpp"
#include "flock/person.hpp"
#include "flock/policy_action.hpp"
#include "flock/policy_rules.hpp"
#include "flock/run_ref.hpp"
#include "flock/runtime.hpp"
#include "flock/runtime_options.hpp"
#include "flock/store.hpp"
#include "flock/t3.hpp"
#include "flock/t3_connection.hpp"
#include "flock/t3_mcp.hpp"
#include "flock/task.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace flockv0;
using flockv0::t3detail::http;

namespace {
constexpr auto bot = "release";
constexpr auto request = "Verify the release fixture";
constexpr auto holdLocal = "Hold the local project";
constexpr auto threadId = "shared-thread";
constexpr auto runId = "shared-run";

using flockv0::test::check;

struct Endpoint {
    std::string name, origin;

    std::string id() const { return "env-" + name; }
    std::string project() const { return "project-" + name; }
    std::string link() const { return origin + "/" + id() + "/" + threadId; }

    void configure(const Json& settings) const {
        check(http(origin + "/fixture", "POST", {{"Content-Type", "application/json"}}, settings.dump()).status == 200,
              "could not configure the " + name + " fixture");
    }

    Json effects(const char* tool) const {
        const auto response = http(origin + "/fixture/effects", "GET");
        check(response.status == 200, "could not read the " + name + " effects");
        return Json::parse(response.body).value(tool, Json::array());
    }

    std::vector<std::string> routedTargets() const {
        const auto response = http(origin + "/fixture/routes", "GET");
        check(response.status == 200, "could not read routed target IDs");
        return Json::parse(response.body).get<std::vector<std::string>>();
    }

    void login(const std::filesystem::path& directory) const {
        const auto signedIn =
            loginT3(directory, id(), origin + "/mcp", [&](const auto& authorization) { configure({{"authorization", authorization}}); });
        check(signedIn.environmentId == id() && signedIn.operate, "did not connect " + name);
    }
};

struct Script final : Model {
    explicit Script(std::string sha) : commit(std::move(sha)) {}

    std::string commit;
    Json startResult, sendResult, cancelResult;
    Id taskId = 0;
    bool parallel = true, linkedOnly = false, nativeLinked = false, nativeGatewayOptionsSeen = false;
    std::string nativeTargetEnvironment, nativeProject, nativeGateway, nativeChoice;
    std::vector<std::string> wakeReasons;

    ModelTurn decide(const ModelInput& input) override {
        const auto& event = input.event;
        check(event.at("kind") == "conversation_turn", "unexpected model event: " + event.dump());
        const auto& turn = event.at("turn");
        const auto text = event.value("text", "");
        if (event.contains("sessionWake")) {
            if (!turn.empty()) return {{{"no_reply", Json::object(), "Nothing more to say"}}};
            wakeReasons.push_back(event.at("sessionWake").value("reason", ""));
            const auto& task = event.at("task");
            if (task.at("state") != "open") return {{{"no_reply", Json::object(), "The task is closed"}}};
            const bool active = std::ranges::any_of(task.at("sessions"), [](const Json& session) {
                const auto status = session.value("status", "");
                return status == "sending" || status == "running" || status == "question";
            });
            if (active) return {{{"no_reply", Json::object(), "Wait for the other destinations"}}};
            return {{{"complete_task", {{"taskId", task.at("taskId")}, {"report", "Done."}}, "Every destination settled"}}};
        }
        if (!turn.empty()) {
            const auto& result = turn.back().at("result");
            if (text == request) {
                startResult = result;
                if (result.contains("taskId")) taskId = result.at("taskId");
            } else if (text.starts_with("Send")) {
                sendResult = result;
            } else if (text == "Stop") {
                cancelResult = result;
            }
            return {{{"reply", {{"text", "I have the fixture request."}}, "End this turn"}}};
        }
        if (text == "Send instruction to Mini")
            return {{{"send_to_task",
                      {{"taskId", taskId}, {"destination", linkedOnly ? nativeChoice : "env-mini"}, {"instruction", "Check the Mini result"}},
                      "Send to Mini"}}};
        if (text == "Send linked instruction")
            return {{{"send_to_task", {{"taskId", taskId}, {"instruction", "Check the Mini result"}}, "Send to the linked target"}}};
        if (text == "Stop") return {{{"cancel_task", {{"taskId", taskId}}, "Stop the task"}}};
        check(text == request, "unexpected fixture message: " + text);
        Json args{{"request", request}};
        if (nativeLinked) {
            for (const auto& choice : input.task.at("environments")) {
                if (!choice.value("linked", false) || choice.value("environmentId", "") != nativeTargetEnvironment) continue;
                const auto gateway = choice.value("gatewayEnvironmentId", "");
                if (gateway == nativeGateway) nativeChoice = choice.at("name");
                if (gateway == nativeTargetEnvironment) nativeGatewayOptionsSeen = !nativeChoice.empty() || nativeGatewayOptionsSeen;
            }
            nativeGatewayOptionsSeen = nativeGatewayOptionsSeen && !nativeChoice.empty();
        }
        if (linkedOnly) {
            const auto& choices = input.task.at("environments");
            const auto linked = std::ranges::find_if(choices, [](const Json& choice) { return choice.value("linked", false); });
            check(linked != choices.end(), "the gateway did not list Mini");
            check(linked->value("access", "") == "approval-required", "the gateway's link access was not read");
            nativeChoice = linked->at("name");
        }
        if (parallel) {
            args["environments"] = nativeLinked || linkedOnly ? Json::array({nativeChoice}) : Json::array({"env-local", "env-mini"});
            if (!commit.empty()) args["commit"] = commit;
        }
        return {{{"start_session", std::move(args), "Run the release verification"}}};
    }
};

struct Scenario {
    const Endpoint& local;
    const Endpoint& mini;
    Script model;
    Store store;
    std::unique_ptr<T3> adapter;
    std::atomic<Seconds> now{unixTime()};
    Runtime runtime;
    Id taskId = 0;

    Scenario(const Endpoint& local, const Endpoint& mini, const std::filesystem::path& directory, const std::string& commit,
             std::string_view name)
        : local(local), mini(mini), model(commit), store(directory.parent_path() / (std::string(name) + ".db")),
          adapter(makeT3Mcp(directory)), runtime(store, model, *adapter, {}, RuntimeOptions{[&] { return now.load(); }}) {}

    void say(std::string_view key, std::string_view text, const Intake& routing) {
        ConversationIntake(store).receive(localOwner, routing, std::string(key), std::string(text));
        runtime.runConversations();
    }
    void say(std::string_view key, std::string_view text) { say(key, text, {bot, {}, local.id(), local.project()}); }

    void started() {
        taskId = model.taskId;
        check(taskId != 0 && model.startResult.value("ok", false), "conversation could not start the verification: " + model.startResult.dump());
    }

    void start(bool parallel = true, bool loseMiniReply = false) {
        model.parallel = parallel;
        T3Connections connections(store);
        connections.connect(local.id(), localOwner.id, 3210);
        connections.connect(mini.id(), localOwner.id, 3210);
        local.configure({{"multiReset", true}, {"multiSingle", !parallel}, {"multiCommit", model.commit}});
        mini.configure({{"multiReset", true}, {"multiHoldLaunchReply", loseMiniReply}, {"multiCommit", model.commit}});
        say("start-fixture", request);
        started();
    }

    void startLinkedMini(bool forwardingUnavailable = false) {
        model.linkedOnly = true;
        T3Connections(store).connect(local.id(), localOwner.id, 3210);
        local.configure(
            {{"multiReset", true},
             {"multiSingle", true},
             {"multiCommit", model.commit},
             {"multiExpectedTarget", mini.id()},
             {"multiLinkedEnvironments",
              Json::array({{{"environmentId", mini.id()}, {"label", "Mini"}, {"status", "reachable"}, {"access", "approval-required"}}})},
             {"multiForwardingUnavailable", forwardingUnavailable}});
        mini.configure({{"multiReset", true}, {"multiHoldLaunchReply", false}, {"multiCommit", model.commit}});
        say("linked-fixture", request);
        if (!forwardingUnavailable) started();
        taskId = model.taskId;
    }

    void startNativeLinked(bool dropLaunchReply = false) {
        model.nativeLinked = true;
        model.nativeTargetEnvironment = mini.id();
        model.nativeProject = mini.project();
        model.nativeGateway = local.id();
        T3Connections connections(store);
        connections.connect(local.id(), localOwner.id, 3210);
        connections.connect(mini.id(), localOwner.id, 3210);
        local.configure(
            {{"multiReset", true},
             {"multiSingle", true},
             {"multiCommit", model.commit},
             {"multiExpectedTarget", mini.id()},
             {"multiProject", mini.project()},
             {"multiDropLaunchReply", dropLaunchReply},
             {"multiLinkedEnvironments", Json::array({{{"environmentId", mini.id()}, {"label", "Mini"}, {"status", "reachable"}}})}});
        mini.configure(
            {{"multiReset", true},
             {"multiSingle", true},
             {"multiCommit", model.commit},
             {"multiLinkedEnvironments", Json::array({{{"environmentId", mini.id()}, {"label", "Mini"}, {"status", "reachable"}}})}});
        say("native-linked-fixture", request, {bot, {}, local.id(), local.project(), Json::object()});
        taskId = model.taskId;
        check(taskId != 0 && model.nativeGatewayOptionsSeen,
              "the model must receive distinct gateway choices for the same linked target: " + model.startResult.dump());
    }

    TaskData task() { return Tasks(store).task(taskId); }

    static const TaskSession* session(const TaskData& task, const Endpoint& endpoint) {
        const auto found = std::ranges::find(task.sessions, endpoint.id(), &TaskSession::environmentId);
        return found == task.sessions.end() ? nullptr : &*found;
    }
    static std::string status(const TaskData& task, const Endpoint& endpoint) {
        const auto* found = session(task, endpoint);
        return found ? std::string(taskSessionStatusName(found->status)) : std::string{};
    }

    template <class Predicate> void advanceUntil(Predicate done, std::string_view detail) {
        using namespace std::chrono_literals;
        const auto end = std::chrono::steady_clock::now() + 8s;
        for (int tick = 0; std::chrono::steady_clock::now() < end; ++tick) {
            if (done(task())) return;
            if (tick % 10 == 0) ++now;
            runtime.tickConcurrent();
            std::this_thread::sleep_for(10ms);
        }
        throw std::runtime_error(std::string(detail) + ": " + taskJson(task()).dump());
    }

    void awaitBothRunning() {
        advanceUntil([&](const TaskData& snapshot) { return status(snapshot, local) == "running" && status(snapshot, mini) == "running"; },
                     "both environments must start before either Run settles");
        checkLaunches();
    }

    void checkLaunches() {
        const auto localLaunches = local.effects("t3_thread_launch");
        const auto miniLaunches = mini.effects("t3_thread_launch");
        check(localLaunches.size() == 1 && miniLaunches.size() == 1 &&
                  localLaunches.at(0).at("clientRequestId") != miniLaunches.at(0).at("clientRequestId"),
              "each environment must accept exactly one distinct launch");
    }

    // The Session report saved for one destination.
    Json report(const Endpoint& endpoint) {
        Json found;
        for (const auto& event : TaskHistory(store).history(taskId))
            if (event.at("kind") == "report" && event.at("data").value("environmentId", "") == endpoint.id()) found = event.at("data");
        return found;
    }

    void checkSession(const Endpoint& endpoint, std::string_view expected) {
        const auto snapshot = task();
        const auto* found = session(snapshot, endpoint);
        check(found && found->projectId == endpoint.project() && taskSessionStatusName(found->status) == expected &&
                  found->threadId == threadId && found->runId == runId && found->link == endpoint.link(),
              "incorrect per-environment Session: " + taskJson(snapshot).dump());
        if (expected == "finished" || expected == "failed") {
            const auto saved = report(endpoint);
            check(saved.value("status", "") == (expected == "finished" ? "completed" : "failed"), "a Session report lost its status");
            if (expected == "finished")
                check(saved.value("report", "") == endpoint.id() + " verification completed", "a success report was lost");
        }
    }
};

void normal(Scenario& fixture) {
    fixture.start();
    fixture.awaitBothRunning();
    fixture.local.configure({{"multiStatus", "completed"}});
    fixture.advanceUntil([&](const TaskData& task) { return Scenario::status(task, fixture.local) == "finished"; },
                         "the local Run should finish first");
    check(fixture.task().open(), "one finished destination closed the task");
    fixture.mini.configure({{"multiStatus", "completed"}});
    fixture.advanceUntil([](const TaskData& task) { return task.state == TaskState::completed; },
                         "the Bot should complete the task once both Runs finish");
    check(TaskList(fixture.store).tasks(bot).size() == 1 && fixture.task().report == "Done.",
          "the original request must hold both outcomes and the Bot's report");
    fixture.checkSession(fixture.local, "finished");
    fixture.checkSession(fixture.mini, "finished");
    check(fixture.local.effects("t3_thread_send").empty() && fixture.mini.effects("t3_thread_send").empty(),
          "finishing the task sent another message");
}

void partial(Scenario& fixture) {
    fixture.start();
    fixture.awaitBothRunning();
    fixture.mini.configure({{"multiDisconnected", true}});
    fixture.local.configure({{"multiStatus", "completed"}});
    fixture.advanceUntil(
        [&](const TaskData& task) {
            return Scenario::status(task, fixture.local) == "finished" && Scenario::status(task, fixture.mini) == "running";
        },
        "disconnected Mini must not suppress the local report");
    check(fixture.task().open(), "a disconnected Run is not settled");
    fixture.mini.configure({{"multiDisconnected", false}, {"multiStatus", "failed"}});
    fixture.advanceUntil([](const TaskData& task) { return task.state == TaskState::completed; }, "both outcomes should settle");
    fixture.checkSession(fixture.local, "finished");
    fixture.checkSession(fixture.mini, "failed");
    fixture.checkLaunches();
}

void supervised(Scenario& fixture) {
    PolicyRules{fixture.store}.setMode(localOwner, "supervised");
    fixture.model.parallel = true;
    T3Connections connections(fixture.store);
    connections.connect(fixture.local.id(), localOwner.id, 3210);
    connections.connect(fixture.mini.id(), localOwner.id, 3210);
    fixture.local.configure({{"multiReset", true}, {"multiCommit", fixture.model.commit}});
    fixture.mini.configure({{"multiReset", true}, {"multiCommit", fixture.model.commit}});
    fixture.say("start-fixture", request);
    const auto pending = [&] {
        std::vector<Json> cards;
        for (const auto& item : Inbox(fixture.store).inbox(localOwner, bot))
            if (item.at("status") == "pending") cards.push_back(item);
        return cards;
    };
    check(!pending().empty() && fixture.local.effects("t3_thread_launch").empty() && fixture.mini.effects("t3_thread_launch").empty(),
          "a Run started before its approval");
    for (int round = 0; round < 4 && !pending().empty(); ++round) {
        for (const auto& item : pending())
            Inbox(fixture.store)
                .decideInbox(localOwner,
                             {item.at("botId"), InboxKind::policy_approval, item.at("itemId"), item.at("taskId")},
                             "allow_once");
        fixture.runtime.runConversations();
    }
    fixture.started();
    fixture.awaitBothRunning();
    fixture.local.configure({{"multiStatus", "completed"}});
    fixture.mini.configure({{"multiStatus", "completed"}});
    fixture.advanceUntil([](const TaskData& task) { return task.state == TaskState::completed; }, "both approved Runs should settle");
}

void stop(Scenario& fixture) {
    fixture.start();
    fixture.awaitBothRunning();
    fixture.mini.configure({{"multiDisconnected", true}});
    TaskControl(fixture.store).cancel(localOwner, fixture.taskId);
    check(fixture.task().state == TaskState::cancelled, "stopping did not close the task at once");
    fixture.advanceUntil([&](const TaskData&) { return !fixture.local.effects("t3_thread_interrupt").empty(); },
                         "the connected Run should be interrupted");
    check(fixture.mini.effects("t3_thread_interrupt").empty(), "a disconnected environment was reported interrupted");
    fixture.mini.configure({{"multiDisconnected", false}});
    fixture.advanceUntil([&](const TaskData&) { return !fixture.mini.effects("t3_thread_interrupt").empty(); },
                         "the Mini should be interrupted after reconnecting");
    const Json assigned{{"threadId", threadId}, {"runId", runId}};
    for (const auto* endpoint : {&fixture.local, &fixture.mini})
        for (const auto& interrupt : endpoint->effects("t3_thread_interrupt"))
            check(interrupt == assigned, "stop must target exactly the assigned Run in each saved environment");
    const auto task = fixture.task();
    check(Scenario::status(task, fixture.local) == "interrupted" && Scenario::status(task, fixture.mini) == "interrupted",
          "the original request should keep each stop outcome");
    fixture.checkLaunches();
}

void single(const Endpoint& local, const Endpoint& mini, const std::filesystem::path& directory, const std::string& commit) {
    Id taskId;
    {
        Scenario fixture(local, mini, directory, commit, "single");
        fixture.start(false);
        fixture.advanceUntil([&](const TaskData& task) { return Scenario::status(task, local) == "running"; }, "single Run did not start");
        taskId = fixture.taskId;
    }
    Scenario fixture(local, mini, directory, commit, "single");
    fixture.taskId = taskId;
    fixture.local.configure({{"multiStatus", "completed"}});
    fixture.advanceUntil([](const TaskData& task) { return task.state == TaskState::completed; },
                         "the restarted Bot did not complete the single Run");
    check(fixture.local.effects("t3_thread_launch").size() == 1 && fixture.mini.effects("t3_thread_launch").empty(),
          "start_session without destinations must use only the default environment");
}

void sendToOneDestination(const Endpoint& local, const Endpoint& mini, const std::filesystem::path& directory) {
    Scenario fixture(local, mini, directory, {}, "send-one-destination");
    fixture.start();
    fixture.awaitBothRunning();
    fixture.local.configure({{"multiStatus", "completed"}});
    fixture.advanceUntil([&](const TaskData& task) { return Scenario::status(task, local) == "finished"; },
                         "the local destination must finish before messaging Mini");
    const auto miniTarget = Resource::sessionRead(mini.id(), threadId).target;
    PolicyRules{fixture.store}.changeNeverRule(localOwner, Action::t3_send, miniTarget, true);
    fixture.say("policy-denied-follow-up-fixture", "Send instruction to Mini");
    check(!fixture.model.sendResult.value("ok", true) && mini.effects("t3_thread_send").empty(),
          "a follow-up to a saved Session must still obey the T3 send policy");
    PolicyRules{fixture.store}.changeNeverRule(localOwner, Action::t3_send, miniTarget, false);
    fixture.say("follow-up-fixture", "Send instruction to Mini");
    check(fixture.model.sendResult.value("ok", false),
          "send_to_task did not deliver the selected destination message: " + fixture.model.sendResult.dump());
    const auto miniMessages = mini.effects("t3_thread_send");
    check(local.effects("t3_thread_send").empty() && miniMessages.size() == 1 &&
              miniMessages.front().at("message").get<std::string>().find("Check the Mini result") != std::string::npos &&
              TaskList(fixture.store).tasks(bot).size() == 1 && Scenario::status(fixture.task(), local) == "finished",
          "the instruction must go only to Mini without relaunching or changing Local's result");
    fixture.checkLaunches();
}

void linkedTargetUsesGateway(const Endpoint& local, const Endpoint& mini, const std::filesystem::path& directory) {
    Scenario fixture(local, mini, directory, {}, "linked-target");
    fixture.startLinkedMini();
    fixture.advanceUntil([&](const TaskData& task) { return Scenario::status(task, mini) == "running"; },
                         "the linked target should launch through its gateway");
    const auto expectedTargetLink = local.origin + "/" + mini.id() + "/" + threadId;
    const auto launched = fixture.task();
    check(Scenario::session(launched, mini)->link == expectedTargetLink,
          "a linked launch URL must use the target environment, not its credential gateway");
    fixture.say("linked-send-fixture", "Send linked instruction");
    check(fixture.model.sendResult.value("ok", false) && local.effects("t3_thread_send").size() == 1 && mini.effects("t3_thread_send").empty(),
          "a linked-target follow-up must use the gateway credential: " + fixture.model.sendResult.dump());
    fixture.say("linked-stop-fixture", "Stop");
    fixture.advanceUntil([&](const TaskData&) { return !local.effects("t3_thread_interrupt").empty(); },
                         "the linked target stop should dispatch through the gateway");
    const auto task = fixture.task();
    const auto* session = Scenario::session(task, mini);
    const auto routed = local.routedTargets();
    check(fixture.model.cancelResult.value("ok", false) && task.state == TaskState::cancelled &&
              session->gatewayEnvironmentId == local.id() && session->link == expectedTargetLink &&
              local.effects("t3_thread_launch").size() == 1 && mini.effects("t3_thread_launch").empty() &&
              mini.effects("t3_thread_send").empty() && mini.effects("t3_thread_interrupt").empty() && !routed.empty() &&
              std::ranges::all_of(routed, [&](const auto& target) { return target == mini.id(); }),
          "linked launch, follow-up, and stop must use gateway credentials while keeping the target ID");
}

void linkedForwardingUnavailable(const Endpoint& local, const Endpoint& mini, const std::filesystem::path& directory) {
    Scenario fixture(local, mini, directory, {}, "linked-forwarding-unavailable");
    fixture.startLinkedMini(true);
    const auto routed = local.routedTargets();
    check(!fixture.model.startResult.value("ok", true) &&
              fixture.model.startResult.dump().find("This T3 connection cannot forward to linked environments") != std::string::npos &&
              local.effects("t3_thread_launch").size() == 1 && mini.effects("t3_thread_launch").empty() && !routed.empty() &&
              std::ranges::all_of(routed, [&](const auto& target) { return target == mini.id(); }),
          "a forwarding gate must be reported to the Bot and must not route to another target: " + fixture.model.startResult.dump());
}

void resumeNativeLinkedRoute(const Endpoint& local, const Endpoint& mini, const std::filesystem::path& directory) {
    Scenario resumed(local, mini, directory, {}, "native-linked-restart");
    const auto tasks = TaskList(resumed.store).tasks(bot);
    check(tasks.size() == 1, "the native linked task must survive process restart");
    resumed.taskId = resumed.model.taskId = tasks.front().id;
    const Intake changedContext{bot, {}, mini.id(), mini.project(), Json::object()};
    resumed.say("native-linked-restart-followup", "Send linked instruction", changedContext);
    check(resumed.model.sendResult.value("ok", false) && local.effects("t3_thread_send").size() == 1 && mini.effects("t3_thread_send").empty(),
          "after restart and a changed client context, follow-up must use the saved gateway and target");
    resumed.say("native-linked-restart-stop", "Stop", changedContext);
    resumed.advanceUntil([&](const TaskData&) { return !local.effects("t3_thread_interrupt").empty(); },
                         "the saved linked Run should be interrupted through its original gateway");
    const auto task = resumed.task();
    const auto* session = Scenario::session(task, mini);
    const auto routed = local.routedTargets();
    check(resumed.model.cancelResult.value("ok", false) && task.state == TaskState::cancelled && session &&
              session->gatewayEnvironmentId == local.id() &&
              session->link == local.origin + "/" + mini.id() + "/" + session->threadId &&
              local.effects("t3_thread_launch").size() == 1 && mini.effects("t3_thread_launch").empty() &&
              mini.effects("t3_thread_send").empty() && mini.effects("t3_thread_interrupt").empty() && !routed.empty() &&
              std::ranges::all_of(routed, [&](const auto& target) { return target == mini.id(); }),
          "restart must keep the exact gateway and target without rerouting");
}

void nativeLinkedUnknownAcceptance(const Endpoint& local, const Endpoint& mini, const std::filesystem::path& directory) {
    Scenario fixture(local, mini, directory, {}, "native-linked-unknown-acceptance");
    fixture.startNativeLinked(true);
    const auto uncertain = fixture.task();
    const auto* session = Scenario::session(uncertain, mini);
    check(!fixture.model.startResult.value("ok", true) && fixture.model.startResult.value("delivery", "") == "unknown" && session &&
              session->status == TaskSessionStatus::unknown && session->gatewayEnvironmentId == local.id(),
          "a linked launch with a lost reply should stay uncertain on its saved gateway: " + fixture.model.startResult.dump());
    for (int tick = 0; tick < 30; ++tick) {
        ++fixture.now;
        fixture.runtime.tickConcurrent();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    fixture.say("native-linked-unknown-stop", "Stop", {bot, {}, mini.id(), mini.project(), Json::object()});
    const auto routed = local.routedTargets();
    check(fixture.model.cancelResult.value("ok", false) && fixture.task().state == TaskState::cancelled &&
              local.effects("t3_thread_launch").size() == 1 && mini.effects("t3_thread_launch").empty() && !routed.empty() &&
              std::ranges::all_of(routed, [&](const auto& target) { return target == mini.id(); }),
          "an uncertain linked launch must never be sent again, or through another gateway");
}

void recover(Scenario& fixture) {
    const auto originals = TaskList(fixture.store).tasks(bot);
    check(originals.size() == 1, "a restart must keep the original request");
    fixture.taskId = originals.at(0).id;
    fixture.runtime.runConversations();
    const auto task = fixture.task();
    check(Scenario::status(task, fixture.local) == "running" && Scenario::status(task, fixture.mini) == "unknown" &&
              fixture.model.startResult.value("delivery", "") == "unknown",
          "the Bot must learn that the Mini launch is unconfirmed after a restart: " + taskJson(task).dump());
    // While the task is open, Flock asks T3 again and recovers the Mini launch without sending it twice.
    fixture.advanceUntil([&](const TaskData& task) { return Scenario::status(task, fixture.mini) == "running"; },
                         "the open task should recover the Mini launch T3 accepted");
    fixture.local.configure({{"multiStatus", "completed"}});
    fixture.mini.configure({{"multiStatus", "completed"}});
    fixture.advanceUntil([](const TaskData& task) { return task.state == TaskState::completed; },
                         "the Bot should close the task once both Runs finish");
    fixture.checkSession(fixture.local, "finished");
    fixture.checkSession(fixture.mini, "finished");
    fixture.checkLaunches();
}
}

int main(int argc, char** argv) {
    try {
        check(argc == 6, "expected two fixture URLs, credential directory, commit and phase");
        const Endpoint local{"local", argv[1]}, mini{"mini", argv[2]};
        const std::filesystem::path directory = argv[3];
        const std::string commit = argv[4];
        const std::string_view phase = argv[5];
        if (phase == "linked-routes") {
            local.login(directory);
            mini.login(directory);
            linkedTargetUsesGateway(local, mini, directory);
            nativeLinkedUnknownAcceptance(local, mini, directory);
            return 0;
        }
        if (phase == "native-start") {
            Scenario fixture(local, mini, directory, commit, "native-linked-restart");
            fixture.startNativeLinked();
            fixture.advanceUntil([&](const TaskData& task) { return Scenario::status(task, mini) == "running"; },
                                 "the selected native linked target should start through its gateway");
            const auto task = fixture.task();
            const auto* selected = Scenario::session(task, mini);
            check(selected->gatewayEnvironmentId == local.id() && selected->projectId == mini.project(),
                  "the selected linked destination must persist its exact gateway, target, and project: " + taskJson(task).dump());
        } else if (phase == "native-resume") {
            resumeNativeLinkedRoute(local, mini, directory);
        } else if (phase == "native-unknown") {
            nativeLinkedUnknownAcceptance(local, mini, directory);
        } else if (phase == "normal") {
            local.login(directory);
            mini.login(directory);
            for (const auto& [name, scenario] : std::initializer_list<std::pair<const char*, void (*)(Scenario&)>>{
                     {"normal", normal}, {"partial", partial}, {"supervised", supervised}, {"stop", stop}}) {
                Scenario fixture(local, mini, directory, commit, name);
                scenario(fixture);
            }
            linkedTargetUsesGateway(local, mini, directory);
            linkedForwardingUnavailable(local, mini, directory);
            sendToOneDestination(local, mini, directory);
            single(local, mini, directory, commit);
        } else {
            Scenario fixture(local, mini, directory, commit, "recovery");
            if (phase == "crash") {
                fixture.start(true, true);
                fixture.advanceUntil([](const TaskData&) { return false; }, "expected Flock to be killed before launch reply");
            } else {
                check(phase == "recover", "unknown fixture phase");
                recover(fixture);
            }
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
