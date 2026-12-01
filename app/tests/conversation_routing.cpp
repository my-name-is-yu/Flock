#include "flock/t3_connection.hpp"
#include "flock/conversation_intake.hpp"
#include "flock/task.hpp"
#include "flock/task_list.hpp"
#include "fixtures.hpp"
#include "../../tests/task_fixture.hpp"
#include "../bots.hpp"
#include "flock/tasks.hpp"
#include "flock/conversations.hpp"
#include "flock/decision.hpp"
#include "flock/intake.hpp"
#include "flock/json.hpp"
#include "flock/model.hpp"
#include "flock/model_error.hpp"
#include "flock/person.hpp"
#include "flock/run_ref.hpp"
#include "flock/runtime.hpp"
#include "flock/store.hpp"
#include "flock/t3.hpp"
#include "flock/t3_command.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace flockv0::app::test {
namespace {
struct RoutingModel final : Model {
    Decision action;
    Json receipt;
    Json offeredEnvironments = Json::array();

    ModelTurn decide(const ModelInput& input) override {
        if (input.event.at("kind") != "conversation_turn")
            throw std::runtime_error("Unexpected model call: " + input.event.dump());
        const auto& turn = input.event.at("turn");
        if (turn.empty()) {
            offeredEnvironments = input.task.value("environments", Json::array());
            return {{action}};
        }
        receipt = turn.back().at("result");
        return {{{"reply", {{"text", "I recorded the result."}}, "Finish the conversation."}}};
    }
};

struct RejectedModel final : Model {
    explicit RejectedModel(ModelErrorCode code) : code(code) {}
    ModelErrorCode code;
    int calls = 0;
    ModelTurn decide(const ModelInput&) override {
        ++calls;
        throw ModelError("private provider detail", code);
    }
};

struct RoutingT3 final : T3 {
    std::vector<Command> commands;
    std::string authGeneration(const std::string&, const Json&) override { return "test-auth"; }
    std::vector<T3Project> projects(std::string_view environment) override {
        if (environment == "env-canonical") return {{"project-canonical", "Local", {}}};
        if (environment == "cloud-env") return {{"cloud-project", "Cloud", {}}};
        return {{"mini-project", "Mini", {}}, {"remembered-project", "Remembered", {}}};
    }
    Delivery send(const Command& command) override {
        commands.push_back(command);
        return {Delivery::Kind::Accepted, {"thread", "run", "link"}, {}};
    }
    Delivery reconcile(const Command&) override { throw std::runtime_error("Unexpected reconcile"); }
    Observation observe(const std::string&, const Json&, const RunRef&) override { return {}; }
    InterruptOutcome interrupt(const std::string&, const Json&, const RunRef&) override {
        throw std::runtime_error("Unexpected interrupt");
    }
};

Intake pinnedBot(const TemporaryDirectory& temp) {
    auto config = botConfig();
    const auto folder = temp.path / "bots";
    createBot(folder / "release", config, "Verify revisions.", "");
    return Bots(folder).get("release").intake("");
}

Json sessionRoutes(const TaskData& task) {
    auto routes = Json::array();
    for (const auto& session : task.sessions)
        routes.push_back({{"name", session.name}, {"environmentId", session.environmentId}, {"projectId", session.projectId}});
    return routes;
}

void parallelDestinations() {
    TemporaryDirectory temp;
    const auto intake = pinnedBot(temp);
    RoutingModel model;
    RoutingT3 t3;
    Store store(temp.path / "state.db");
    T3Connections(store).connect("mini-env", localOwner.id, 48123);
    Runtime runtime(store, model, t3, [](std::string_view) { return std::string{}; });
    model.action = {"start_session",
                    {{"request", "Verify the release"},
                     {"environments", {{{"environment", "mini-env"}, {"projectId", "mini-project"}}, "env-canonical"}},
                     {"commit", std::string(40, 'A')}},
                    "Use the requested destinations."};
    ConversationIntake(store).receive(localOwner, intake, "parallel-verification", "Verify the release on both Macs");
    runtime.runConversations();
    const auto tasks = TaskList(store).tasks();
    check(tasks.size() == 1 && t3.commands.size() == 2, "one conversation request must start one task with a Session per destination");
    const auto& task = tasks.front();
    const Json expected =
        Json::array({{{"name", "mini-env"}, {"environmentId", "mini-env"}, {"projectId", "mini-project"}},
                     {{"name", "env-canonical"}, {"environmentId", "env-canonical"}, {"projectId", "project-canonical"}}});
    check(sessionRoutes(task) == expected && task.commit == std::string(40, 'a'),
          "the task must keep the selected canonical routes and normalized SHA");

    const Json mini = {{"environment", "mini-env"}, {"projectId", "mini-project"}};
    model.action.args["environments"] = Json::array({mini, mini});
    ConversationIntake(store).receive(localOwner, intake, "duplicate-environment", "Verify again on both Macs");
    runtime.runConversations();
    check(TaskList(store).tasks().size() == 1 && t3.commands.size() == 2, "two selections for one route must not create a parallel task");

    model.action.args = {
        {"request", "Verify on the Mini"}, {"environment", "mini-env"}, {"projectId", "mini-project"}, {"commit", std::string(40, 'a')}};
    ConversationIntake(store).receive(localOwner, intake, "single-verification", "Verify on the Mini");
    runtime.runConversations();
    const auto singleNamed = Tasks(store).task(model.receipt.at("taskId"));
    check(model.receipt.value("ok", false) && singleNamed.commit == std::string(40, 'a') && singleNamed.sessions.size() == 1 &&
              singleNamed.sessions.front().environmentId == "mini-env" && singleNamed.sessions.front().projectId == "mini-project",
          "a single named destination must keep optional verification and its route");
    model.action.args = {{"request", "Verify on the Mini"},
                         {"environments", Json::array({{{"environment", "mini-env"}, {"projectId", "mini-project"}}})}};
    ConversationIntake(store).receive(localOwner, intake, "single-array", "Verify on the Mini");
    runtime.runConversations();
    const auto singleArray = Tasks(store).task(model.receipt.at("taskId"));
    check(singleArray.sessions.size() == 1 && singleArray.sessions.front().environmentId == "mini-env" &&
              singleArray.sessions.front().projectId == "mini-project",
          "a one-item environments list must route like a named single destination");
}

void genericDestinationCounts() {
    TemporaryDirectory temp;
    const auto intake = pinnedBot(temp);
    RoutingModel model;
    RoutingT3 t3;
    Store store(temp.path / "state.db");
    T3Connections(store).connect("mini-env", localOwner.id, 48123);
    T3Connections(store).connect("cloud-env", localOwner.id, 48123);
    Runtime runtime(store, model, t3, [](std::string_view) { return std::string{}; });
    model.action = {"start_session",
                    {{"request", "Run on the Mini"}, {"environments", {{{"environment", "mini-env"}, {"projectId", "mini-project"}}}}},
                    "Use the one selected destination."};
    ConversationIntake(store).receive(localOwner, intake, "single-route-work", "Run this on the Mini");
    runtime.runConversations();
    auto tasks = TaskList(store).tasks();
    check(tasks.size() == 1, "one destination must create one conversation task");
    check(tasks.front().sessions.size() == 1 && !tasks.front().commit, "ordinary one-destination work must not require commit verification");

    model.action.args = {{"request", "Run on all three"},
                         {"environments", {{{"environment", "mini-env"}, {"projectId", "mini-project"}}, "env-canonical", "cloud-env"}}};
    ConversationIntake(store).receive(localOwner, intake, "three-route-work", "Run this on all three destinations");
    runtime.runConversations();
    tasks = TaskList(store).tasks();
    check(tasks.size() == 2, "three destinations must remain one additional conversation task");
    check(tasks.front().sessions.size() == 3 && !tasks.front().commit,
          "ordinary multi-destination work must start every route without a SHA policy");
}

void manyConnectedDestinations() {
    TemporaryDirectory temp;
    RoutingModel model;
    RoutingT3 t3;
    Store store(temp.path / "state.db");
    Json selected = Json::array();
    Json expected = Json::array();
    for (int i = 0; i < 17; ++i) {
        const auto environment = "environment-" + std::to_string(i);
        T3Connections(store).connect(environment, localOwner.id, 48123);
        selected.push_back({{"environment", environment}, {"projectId", "mini-project"}});
        expected.push_back({{"name", environment}, {"environmentId", environment}, {"projectId", "mini-project"}});
    }
    const auto intake = pinnedBot(temp);
    Runtime runtime(store, model, t3, [](std::string_view) { return std::string{}; });
    model.action = {
        "start_session", {{"request", "Verify on every destination"}, {"environments", selected}}, "Use all selected destinations."};
    ConversationIntake(store).receive(localOwner, intake, "seventeen-destinations", "Verify on all 17 destinations");
    runtime.runConversations();
    bool allOptionsOffered = model.offeredEnvironments.size() >= 17;
    for (const auto& selection : selected)
        allOptionsOffered &= std::ranges::any_of(model.offeredEnvironments,
                                                 [&](const auto& choice) { return choice.at("name") == selection.at("environment"); });
    check(allOptionsOffered, "all 17 connected environments must be offered as choices to one request");
    const auto tasks = TaskList(store).tasks();
    check(tasks.size() == 1, "one request across 17 destinations must create one task");
    check(sessionRoutes(tasks.front()) == expected && t3.commands.size() == 17,
          "one request must start all 17 selected destinations without dropping any");
}

void moveWithProject(std::string_view project, bool explicitProject, bool sameEnvironment = false) {
    TemporaryDirectory temp;
    auto intake = pinnedBot(temp);
    intake.request = "Verify the release";
    if (sameEnvironment) {
        intake.environmentId = "mini-env";
        intake.projectId = "remembered-project";
    }
    const auto database = temp.path / "state.db";
    Store store(database);
    sqlite3* raw = nullptr;
    const auto opened = sqlite3_open(database.c_str(), &raw);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    check(opened == SQLITE_OK && sqlite3_exec(db.get(), "INSERT INTO bot_t3_projects VALUES('release','mini-env','remembered-project')",
                                              nullptr, nullptr, nullptr) == SQLITE_OK,
          "could not save the previous Mini project");

    RoutingModel model;
    RoutingT3 t3;
    T3Connections(store).connect("mini-env", localOwner.id, 48123);
    Runtime runtime(store, model, t3, [](std::string_view) { return std::string{}; });
    const auto id = flockv0::test::saveTask(store, "release", "Verify the release");
    model.action = {"send_to_task",
                    {{"taskId", id}, {"instruction", "Move verification to the Mini"}, {"environment", "mini-env"}},
                    "Use the requested Mini destination."};
    if (explicitProject) model.action.args["projectId"] = project;
    ConversationIntake(store).receive(localOwner, intake, "move-to-mini", "Move verification to the Mini");
    runtime.runConversations();
    check(model.receipt.value("ok", false), "send_to_task rejected the named destination: " + model.receipt.dump());
    check(t3.commands.size() == 1 && t3.commands.front().environmentId == "mini-env" && t3.commands.front().projectId == project,
          "the move did not use the requested or remembered project");
}

void modelFailureGivesGuidance(ModelErrorCode code, std::string_view guidance) {
    TemporaryDirectory temp;
    const auto intake = pinnedBot(temp);
    RejectedModel model(code);
    RoutingT3 t3;
    Store store(temp.path / "state.db");
    Runtime runtime(store, model, t3, [](std::string_view) { return std::string{}; });
    ConversationIntake(store).receive(localOwner, intake, "rejected-model-request", "Check the release");
    runtime.runConversations();
    const auto events = Conversations(store).conversation("release");
    const auto reply = std::ranges::find_if(events, [](const Json& event) { return event.value("kind", "") == "conversation_reply"; });
    check(reply != events.end() && model.calls == 1, "a permanent model failure did not finish the turn immediately");
    const auto& data = reply->at("data");
    const auto& text = data.at("text").get_ref<const std::string&>();
    check(data.at("route") == "error" && text.find(guidance) != text.npos && text.find("private provider detail") == text.npos,
          "the conversation did not report the model error with safe guidance");
}
}

void pinnedConversationDestinations() {
    parallelDestinations();
    genericDestinationCounts();
    manyConnectedDestinations();
    moveWithProject("mini-project", true);
    moveWithProject("remembered-project", false);
    moveWithProject("mini-project", true, true);
    modelFailureGivesGuidance(ModelErrorCode::authentication_required, "Open Flock settings");
    modelFailureGivesGuidance(ModelErrorCode::unsupported_reasoning_effort, "couldn’t produce a reply");
    modelFailureGivesGuidance(ModelErrorCode::image_rejected, "Replace it or remove it");
}
}
