#include "flock/bot_lifecycle.hpp"
#include "flock/bot_access.hpp"
#include "flock/policy.hpp"
#include "flock/policy_rules.hpp"
#include "flock/board_inbox.hpp"
#include "flock/secret_requests.hpp"
#include "flock/conversation_intake.hpp"
#include "flock/task_control.hpp"
#include "flock/task_history.hpp"
#include "flock/task_list.hpp"
#include "bots.hpp"
#include "flock/secret_ref.hpp"
#include "demo.hpp"
#include "model.hpp"
#include "settings_file.hpp"
#include "tests/fixtures.hpp"
#include "../tests/task_history.hpp"
#include "flock/tasks.hpp"
#include "flock/automations.hpp"
#include "flock/bot_memory.hpp"
#include "flock/conversations.hpp"
#include "flock/bot_change.hpp"
#include "flock/bot_profile.hpp"
#include "flock/avatar_style.hpp"
#include "flock/command.hpp"
#include "flock/decision.hpp"
#include "flock/intake.hpp"
#include "flock/json.hpp"
#include "flock/session_read.hpp"
#include "flock/model.hpp"
#include "flock/model_error.hpp"
#include "flock/person.hpp"
#include "flock/run_ref.hpp"
#include "flock/runtime.hpp"
#include "flock/runtime_options.hpp"
#include "flock/store.hpp"
#include "flock/store_options.hpp"
#include "flock/t3.hpp"
#include "flock/t3_command.hpp"
#include "flock/task.hpp"
#include "flock/types.hpp"
#include "flock/workspace_tools.hpp"

#include <nlohmann/json.hpp>

#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace flockv0;
using namespace flockv0::app;
using namespace flockv0::app::test;
using flockv0::test::lastTaskEvent;

namespace flockv0::app {
void sessionConversationDispatch(Store&, const Json&);
}

namespace {
class NotesModel final : public Model {
public:
    ModelTurn decide(const ModelInput& input) override { return {{choose(input)}}; }
    Decision choose(const ModelInput& input) {
        const auto& event = input.event;
        if (event.contains("sessionWake"))
            return event.at("turn").empty()
                       ? Decision{"complete_task", {{"taskId", event.at("task").at("taskId")}, {"report", "Checked"}}, "The work finished"}
                       : Decision{"no_reply", Json::object(), "Closed"};
        if (event.at("turn").empty()) return {"start_session", {{"request", event.at("text")}}, "Start the requested work"};
        return {"no_reply", Json::object(), "Started"};
    }
};

class NotesT3 : public T3 {
public:
    std::vector<Command> commands;
    bool finished = false;
    std::string authGeneration(const std::string&, const Json&) override { return "test-auth"; }
    Delivery send(const Command& command) override {
        commands.push_back(command);
        return {Delivery::Kind::Accepted, {"thread-" + command.actionId, "run-" + command.actionId, "link"}, {}};
    }
    Delivery reconcile(const Command&) override { throw std::runtime_error("Unexpected reconcile"); }
    Observation observe(const std::string&, const Json&, const RunRef&) override {
        Observation result;
        if (finished) {
            result.kind = Observation::Kind::Finished;
            result.status = "completed";
            result.report = "Returned evidence for the original criterion";
        }
        return result;
    }
    InterruptOutcome interrupt(const std::string&, const Json&, const RunRef&) override { return InterruptOutcome::Requested; }
};

void notesAndRoutingOnRestart() {
    TemporaryDirectory temp;
    const auto folder = temp.path / "bots";
    const auto db = temp.path / "tasks.db";
    createBot(folder / "first", botConfig(), "First version", "First memory");
    createBot(folder / "second", botConfig(), "Second version", "Second-only memory");
    const Bots bots(folder);
    const auto soul = [&](std::string_view bot) { return bots.soul(bot); };
    const auto seed = [&](std::string_view bot) { return bots.initialMemory(bot); };
    NotesModel model;
    NotesT3 t3;
    Id firstId;
    {
        Store store(db, {.memorySeed = seed});
        Runtime runtime(store, model, t3, soul);
        ConversationIntake(store).receive(localOwner, bots.get("first").intake(""), "first", "Request for first Bot");
        runtime.runConversations();
        check(t3.commands.size() == 1, "the first Bot did not start its Session");
        firstId = TaskList(store).tasks("first").at(0).id;
        const auto& launched = t3.commands[0];
        check(launched.environmentId == "env-canonical" && launched.projectId == "project-canonical" &&
                  launched.instruction.find("First version") != std::string::npos,
              "intake must preserve canonical IDs and the Bot's role");
        check(launched.config["session"]["model"] == "child-model" &&
                  launched.config["session"]["providerInstanceId"] == "child-provider" &&
                  launched.config["session"]["runtimeMode"] == "auto" &&
                  launched.config["session"]["workspaceStrategy"]["baseRef"] == "origin/main",
              "child settings must survive intake");
    }

    createBot(folder / "first", botConfig("new-model"), "New SOUL would now ask for something different", "First updated memory");
    t3.finished = true;
    {
        Store store(db, {.memorySeed = seed});
        Runtime runtime(store, model, t3, soul);
        for (int i = 0; i < 6 && Tasks(store).task(firstId).open(); ++i) runtime.tick();
        check(Tasks(store).task(firstId).state == TaskState::completed, "first Bot did not complete after restart");
        ConversationIntake(store).receive(localOwner, bots.get("second").intake(""), "second", "Request for second Bot");
        runtime.runConversations();
        check(t3.commands.size() == 2 && t3.commands[1].ownerBotId == "second" &&
                  t3.commands[1].instruction.find("Second version") != std::string::npos &&
                  t3.commands[1].instruction.find("Second-only memory") != std::string::npos &&
                  t3.commands[1].instruction.find("First") == std::string::npos,
              "second Bot's notes must remain independent");
    }
    rejects<Conflict>([&] { bots.get("../first"); }, "path traversal accepted as Bot ID");
}

const std::string& requestText(const Json& request) {
    return request.at("input").at(0).at("content").at(0).at("text").get_ref<const std::string&>();
}

void peersUseBotOwnership() {
    TemporaryDirectory temp;
    const Bots bots(temp.path);
    Store store(temp.path / "state.db");
    BotAccess access(store);
    createBot(temp.path / "release", botConfig(), "Own releases", "Release-only memory");
    access.setOwner(localOwner, "release");
    auto verifier = botConfig("verification-model");
    verifier["name"] = "Verifier";
    verifier["environmentId"] = "verification-environment";
    verifier["projectId"] = "verification-project";
    verifier["session"]["runtimeMode"] = "approval-required";
    createBot(temp.path / "verifier", verifier, "Verify changes", "Verifier-only memory");

    access.setOwner(localOwner, "verifier");
    access.setOwner(localOwner, "missing");
    createBot(temp.path / "external", botConfig(), "", "");
    access.setOwner({"another-owner"}, "external");
    access.setMember(localOwner, "external", localOwner.id, true);
    createBot(temp.path / "unowned", botConfig(), "", "");

    const auto peers = bots.peers(store, "release");
    check(peers.size() == 1 && peers[0].name == "Verifier" && peers[0].intake.botId == "verifier",
          "only available Bots of the same owner are peers");
    const auto& intake = peers[0].intake;
    check(intake.environmentId == "verification-environment" && intake.projectId == "verification-project" &&
              intake.config["model"] == "verification-model" && intake.config["session"]["runtimeMode"] == "approval-required",
          "receiver must use its own route and settings");
    const auto reverse = bots.peers(store, "verifier");
    check(reverse.size() == 1 && reverse.front().intake.botId == "release" && bots.peers(store, "unowned").empty(),
          "same-owner peer discovery must work in both directions and require recorded ownership");

    verifier.erase("environmentId");
    verifier.erase("projectId");
    write(temp.path / "verifier" / "config.json", verifier.dump());
    const auto automatic = bots.peers(store, "release");
    check(automatic.size() == 1 && automatic[0].intake.botId == "verifier" && automatic[0].intake.environmentId.empty() &&
              automatic[0].intake.projectId.empty(),
          "an allowed peer disappeared when using automatic routing");

    BotLifecycle lifecycle(store);
    lifecycle.setBotPaused(localOwner, "verifier", true);
    check(bots.peers(store, "release").empty(), "paused Bots must be excluded from peers");
    lifecycle.setBotPaused(localOwner, "verifier", false);
    check(bots.peers(store, "release").size() == 1, "resumed Bots must reappear as peers");
    lifecycle.deleteBot(localOwner, "verifier");
    check(bots.peers(store, "release").empty(), "deleted Bots must be excluded even if their files remain");
}

void removedBotConfigKeysAreRejected() {
    TemporaryDirectory temp;
    const Bots bots(temp.path);
    for (const auto key : {"allowedBots", "conversationEnvironments", "services", "mcpServers"}) {
        auto config = botConfig();
        config[key] = nullptr;
        createBot(temp.path / "release", config, "", "");
        try {
            bots.get("release");
        } catch (const Conflict& error) {
            check(std::string_view(error.what()).find(key) != std::string_view::npos, "removed setting was missing from the error");
            continue;
        }
        throw std::runtime_error(std::string("was accepted as a Bot setting: ") + key);
    }
}

void responseContract() {
    ModelInput input{
        {{"tasks", Json::array()}},
        {{"kind", "conversation_turn"}, {"text", "Check the release"}, {"turn", Json::array()}},
        Json::array({{{"text", "Older turn"}}}),
        {"New SOUL", "Current MEMORY"},
        {"reply", "start_session", "complete_task", "cancel_task"},
        {{"modelProvider", "chatgpt"}, {"model", "fixture-slug"}, {"secret", "must-stay-local"}},
    };
    const auto request = responseRequest(input);
    check(!request.contains("reasoning"), "Model default sent a reasoning override");
    input.config["reasoningEffort"] = "low";
    check(responseRequest(input).at("reasoning") == Json{{"effort", "low"}}, "Configured reasoning effort was not sent");
    input.config["reasoningEffort"] = "";
    check(!responseRequest(input).contains("reasoning"), "Cleared reasoning effort was still sent");
    input.config.erase("reasoningEffort");
    check(request["model"] == "fixture-slug" && request["store"] == false && request["stream"] == true &&
              request["tool_choice"] == "required" && request["parallel_tool_calls"] == true,
          "request policy");
    const auto& tool = request["tools"].at(0);
    check(tool["type"] == "namespace" && tool["name"] == "flock" && tool["tools"].size() == 4, "only allowed tools grouped in namespace");
    check(request.dump().find("must-stay-local") == std::string::npos, "adapter config leaked into the prompt");
    check(!request.contains("prompt_cache_key"), "A request without a cache scope sent a prompt cache key");
    auto scoped = input;
    scoped.cacheScope = R"(["conversation","scope-must-stay-local"])";
    const auto key = responseRequest(scoped).at("prompt_cache_key").get<std::string>();
    check(key.size() == 64 && key.find_first_not_of("0123456789abcdef") == std::string::npos &&
              responseRequest(scoped).at("prompt_cache_key") == key,
          "The prompt cache key was not a stable SHA-256 digest");
    check(responseRequest(scoped).dump().find("scope-must-stay-local") == std::string::npos, "The cache scope leaked into the request");
    scoped.cacheScope = R"(["conversation","another-bot"])";
    check(responseRequest(scoped).at("prompt_cache_key") != key, "Different cache scopes shared a prompt cache key");
    check(nlohmann::ordered_json::parse(requestText(request)) == nlohmann::ordered_json{{"soul", input.notes.soul},
                                                                                        {"memory", input.notes.memory},
                                                                                        {"history", input.history},
                                                                                        {"task", input.task},
                                                                                       
                                                                                        {"event", input.event}},
          "model context content or order changed");
    std::ranges::reverse(input.tools);
    check(responseRequest(input) == request, "tool input order changed the provider request");
    {
        auto special = input;
        special.event["sessionOrigin"] = {{"environmentId", "desktop"}, {"threadId", "session-1"}};
        special.event["sessionInvitation"] = {{"botId", "beta"}, {"note", "Help with the release"}};
        special.tools.emplace_back("update_bot_setup");
        special.catalog = special.tools;
        auto plain = special;
        plain.event.erase("sessionOrigin");
        plain.event.erase("sessionInvitation");
        plain.tools.pop_back();
        check(responseRequest(special).at("instructions") == responseRequest(plain).at("instructions"),
              "conversation instructions changed with the event or the offered tools");
    }

    input.tools = {"start_session",
                   "send_to_task",
                   "answer_session_question",
                   "cancel_task",
                   "complete_task",
                   "message_session",
                   "invite_bot",
                   "message_bot",
                   "leave_session",
                   "interrupt_session",
                   "read_result",
                   "find_tasks",
                   "reply",
                   "compact_conversation",
                   "expand_context",
                   "list_secrets",
                   "request_secret_input",
                   "list_connections",
                   "check_environment_readiness",
                   "request_bot_change",
                   "update_bot_setup",
                   "read_memory",
                   "write_memory",
                   "revert_memory_edit",
                   "memory_history",
                   "create_schedule",
                   "list_schedules",
                   "remove_schedule",
                   "create_reminder",
                   "create_trigger",
                   "flock_session_search",
                   "flock_session_events"};
    input.event = {{"kind", "conversation_turn"}, {"text", "Create a sales report in CSV format"}, {"turn", Json::array()}};
    const auto turn = responseRequest(input);
    const auto modelCall = [](std::string_view tool, const Json& args) {
        return Json::array(
            {{{"type", "function_call"}, {"name", tool}, {"namespace", "flock"}, {"status", "completed"}, {"arguments", args.dump()}}});
    };
    const auto rejected = [](const Json& output, const Json& request) { return responseDecision(output, request).rejections.contains(0); };
    check(rejected(modelCall("start_session", {{"request", "Start work"}, {"reason", "Extra"}}), turn),
          "Conversation routing accepted an undeclared rationale");
    const Json searchArgs{{"query", "staging"}, {"project", "Release"}, {"fromTime", "2026-11-21T00:00:00Z"}, {"limit", 2}};
    const Json eventArgs{{"sessionRef", "opaque-session"}, {"operation", "get_attachment"}, {"attachmentRef", "opaque-attachment"}};
    check(responseDecision(modelCall("flock_session_search", searchArgs), turn).calls.at(0).args.at("project") == "Release" &&
              responseDecision(modelCall("flock_session_events", eventArgs), turn).calls.at(0).args.at("attachmentRef") ==
                  "opaque-attachment",
          "model Session calls were not decoded using the live schemas");
    auto batchInput = input;
    batchInput.tools = {"flock_session_search", "reply"};
    batchInput.tools.push_back("check_environment_readiness");
    const auto batchRequest = responseRequest(batchInput);
    check(batchRequest.at("parallel_tool_calls") == true, "A conversation turn did not allow several calls in one response");
    auto mixedCalls = modelCall("flock_session_search", searchArgs);
    mixedCalls.push_back(modelCall("check_environment_readiness", Json::object()).front());
    const auto mixed = responseDecision(mixedCalls, batchRequest);
    check(mixed.calls.size() == 2 && mixed.calls[0].tool == "flock_session_search" &&
              mixed.calls[1].tool == "check_environment_readiness" && mixed.rejections.empty(),
          "Mixed Session and readiness reads were not decoded in order");
    mixedCalls.push_back(modelCall("start_session", {{"request", "Start work"}}).front());
    mixedCalls.push_back(modelCall("reply", {{"unexpected", "Sensitive data"}}).front());
    const auto partial = responseDecision(mixedCalls, batchRequest);
    check(partial.calls.size() == 4 && partial.rejections.size() == 2 && partial.rejections.contains(2) && partial.rejections.contains(3) &&
              partial.calls[2].args.empty() && partial.calls[3].args.empty(),
          "Invalid batch calls were not rejected individually");
    auto malformed = mixedCalls;
    malformed[1]["status"] = "incomplete";
    rejects<ModelError>([&] { responseDecision(malformed, batchRequest); }, "Malformed output was accepted in a batch");
    const auto firstCall = mixedCalls.front();
    while (mixedCalls.size() <= flockv0::maxToolCalls) mixedCalls.push_back(firstCall);
    rejects<ModelError>([&] { responseDecision(mixedCalls, batchRequest); }, "Oversized batch was accepted");
    auto spoofed = eventArgs;
    spoofed["botId"] = "someone-else";
    check(rejected(modelCall("flock_session_events", spoofed), turn), "model Session calls can override the authenticated Bot");
    check(turn.dump().find("must-stay-local") == std::string::npos, "conversation adapter config leaked into the prompt");
    input.tools.clear();
    input.tools = {"channel_react"};
    input.images = {{1, {}, "image/png", "YQ=="}};
    const auto channelRequest = responseRequest(input);
    const auto content = channelRequest.at("input").at(0).at("content");
    check(content.at(0).at("type") == "input_text" && content.at(1).at("type") == "input_image" &&
              content.at(1).at("image_url") == "data:image/png;base64,YQ==",
          "Screenshot did not enter the Responses image input");
    input.images.clear();

    const Json call = {{"type", "function_call"},
                       {"name", "complete_task"},
                       {"namespace", "flock"},
                       {"status", "completed"},
                       {"arguments", R"({"reason":"Evidence provided","report":"Done","taskId":3})"}};
    input.tools = {"complete_task"};
    const auto completeRequest = responseRequest(input);
    for (const auto* key : {"namespace", "status"}) {
        auto incomplete = call;
        incomplete.erase(key);
        rejects<ModelError>([&] { responseDecision(Json::array({incomplete}), completeRequest); }, "missing provider qualifier");
        incomplete[key] = nullptr;
        rejects<ModelError>([&] { responseDecision(Json::array({incomplete}), completeRequest); }, "null provider qualifier");
    }
    check(rejected(Json::array({call}), batchRequest), "state-invalid tool accepted");
    rejects<ModelError>([&] { responseDecision(Json::array(), completeRequest); }, "missing tool accepted");
}

void oversizedRequestStopsBeforeAccessingCredentials() {
    TemporaryDirectory temp;
    const auto credentials = temp.path / "credentials";
    ChatGPTModel model(credentials);
    const ModelInput input{
        Json::object(), {{"kind", "conversation_turn"}, {"text", std::string(1'250'000, '\x01')}}, Json::array(), {}, {"reply"},
        botConfig()};
    rejects<ModelError>([&] { model.decide(input); }, "Oversized escaped request reached the transport");
    check(!std::filesystem::exists(credentials), "An oversized request accessed the credentials");
}

void missingChatGPTSignInIsTyped() {
    TemporaryDirectory temp;
    ChatGPTModel model(temp.path / "credentials");
    auto config = botConfig();
    config["modelProvider"] = "chatgpt";
    const ModelInput input{Json::object(), {{"kind", "conversation_turn"}, {"text", "Check the release"}}, Json::array(), {}, {"reply"},
                           config};
    try {
        model.decide(input);
        throw std::runtime_error("missing ChatGPT credentials were accepted");
    } catch (const ModelError& error) {
        check(error.code == ModelErrorCode::authentication_required, "missing ChatGPT credentials were not classified as sign-in required");
    }
}

void botCreationCollisionIsRecoverable() {
    struct CreationModel final : Model {
        Json result;
        ModelTurn decide(const ModelInput& input) override {
            const auto& turn = input.event.at("turn");
            if (!turn.empty()) {
                result = turn.back().at("result");
                return {{{"reply", {{"text", "Finished"}}, {}}}};
            }
            return {{{"request_bot_change", {{"operation", "create_bot"}, {"targetBotId", "Target"}, {"name", "Target Bot"}}, {}}}};
        }
    } model;
    TemporaryDirectory temp;
    const auto directory = temp.path / "bots";
    const auto target = directory / "Target";
    std::filesystem::create_directories(target);
    Bots bots(directory);
    Store store(temp.path / "state.db");
    const Person creator{"creator", false};
    BotAccess{store}.setOwner(creator, "Source");
    NotesT3 t3;
    RuntimeOptions options;
    options.applyBotChange = [&](const BotChange& change, const Json& catalog) { bots.apply(change, catalog); };
    Runtime runtime(store, model, t3, [](std::string_view) { return std::string{}; }, options);
    int sequence = 0;
    const auto create = [&] {
        ConversationIntake(store).receive(creator, Intake{"Source", "", "env", "project"}, std::to_string(++sequence), "Create a Bot");
        runtime.runConversations();
        return model.result;
    };
    for (const auto config : {"{", R"({"creationRequest":7})", R"({"creationRequest":"different"})"}) {
        std::ofstream(target / "config.json") << config;
        const auto result = create();
        check(result.at("ok") == false && result.dump().find("Target Bot already exists") != std::string::npos,
              "Existing Bot did not produce a collision tool error");
    }
    std::filesystem::remove_all(target);
    check(create().at("status") == "applied", "Collision left a creation intent blocking the next request");
}

void conversationCreatedBotAvatars() {
    struct CreationModel final : Model {
        Json args, result;
        ModelTurn decide(const ModelInput& input) override {
            const auto& turn = input.event.at("turn");
            if (!turn.empty()) {
                result = turn.back().at("result");
                return {{{"reply", {{"text", "Finished"}}, {}}}};
            }
            return {{{"request_bot_change", args, {}}}};
        }
    } model;
    TemporaryDirectory temp;
    Bots bots(temp.path / "bots");
    Store store(temp.path / "state.db");
    const Person creator{"creator", false};
    BotAccess{store}.setOwner(creator, "Source");
    NotesT3 t3;
    RuntimeOptions options;
    const Json modelCatalog = Json::array({
        {{"slug", "runtime-catalog-slug"}, {"displayName", "6.1 Terra"}, {"reasoningEfforts", Json::array({"medium"})}},
    });
    std::promise<void> databaseReadFinished;
    auto databaseReadFuture = databaseReadFinished.get_future();
    std::thread databaseReadProbe;
    std::exception_ptr databaseReadError;
    bool checkedCatalogCallback = false;
    bool databaseAvailableDuringCatalog = false;
    std::promise<void> databaseReadStarted;
    auto databaseReadStartedFuture = databaseReadStarted.get_future();
    options.modelCatalog = [&] {
        if (!checkedCatalogCallback) {
            checkedCatalogCallback = true;
            databaseReadProbe = std::thread([&] {
                databaseReadStarted.set_value();
                try {
                    static_cast<void>(Policy{store}.mode());
                } catch (...) {
                    databaseReadError = std::current_exception();
                }
                databaseReadFinished.set_value();
            });
            databaseReadStartedFuture.wait();
            databaseAvailableDuringCatalog =
                databaseReadFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
        }
        return modelCatalog;
    };
    options.applyBotChange = [&](const BotChange& change, const Json& catalog) { bots.apply(change, catalog); };
    Runtime runtime(store, model, t3, [](std::string_view) { return std::string{}; }, options);
    int sequence = 0;
    const auto create = [&](std::string_view target, const Json& avatar) {
        model.result = nullptr;
        model.args = {{"operation", "create_bot"}, {"targetBotId", target}, {"name", "New Bot"}};
        if (!avatar.is_null()) model.args["avatar"] = avatar;
        ConversationIntake(store).receive(creator, Intake{"Source", "", "env", "project"}, std::to_string(++sequence), "Create a Bot");
        runtime.runConversations();
        return model.result;
    };
    const auto stored = [&](std::string_view id) {
        for (const auto& card : bots.cards())
            if (card.at("id") == id) return card.at("avatar");
        return Json{};
    };
    const auto iconResult = create("icon-bot", {{"kind", "icon"}, {"icon", "compass"}, {"color", "#929dee"}});
    if (databaseReadProbe.joinable()) databaseReadProbe.join();
    if (databaseReadError) std::rethrow_exception(databaseReadError);
    check(checkedCatalogCallback && databaseAvailableDuringCatalog, "Bot catalog lookup blocked concurrent database access");
    check(iconResult.at("status") == "applied" && stored("icon-bot") == Json{{"kind", "icon"}, {"icon", "compass"}, {"color", "#929dee"}},
          "Conversation creation did not save the requested icon avatar");
    const auto iconBot = bots.get("icon-bot");
    check(iconBot.settings.at("model") == "runtime-catalog-slug" && iconBot.settings.at("reasoningEffort") == "medium",
          "A Bot created through the conversation tool did not receive the catalog default");
    const auto rejected = create("invalid-bot", {{"kind", "upload"}});
    check(rejected.at("ok") == false && stored("invalid-bot").is_null() && !Policy{store}.allows(creator, Action::bot_settings, "invalid-bot"),
          "An invalid avatar created a Bot");
    PolicyRules{store}.setMode(localOwner, "supervised");
    const auto invalid = create("supervised-bot", {{"kind", "icon"}});
    check(invalid == Json{{"ok", false}, {"error", "Unsupported avatar icon"}} && Inbox{store}.inbox(creator).empty(),
          "An invalid avatar in supervised mode must return a tool error without requesting approval");
    create("supervised-bot", {{"kind", "icon"}, {"icon", "compass"}});
    check(Inbox{store}.inbox(creator).size() == 1 && stored("supervised-bot").is_null(),
          "A valid avatar in supervised mode must request approval before creating the Bot");
}

void conversationBotChangeCatalogExceptionHoldsLock() {
    struct CreationModel final : Model {
        ModelTurn decide(const ModelInput&) override {
            return {{{"request_bot_change", {{"operation", "create_bot"}, {"targetBotId", "uncertain-bot"}, {"name", "Uncertain Bot"}}, {}}}};
        }
    } model;
    TemporaryDirectory temp;
    Bots bots(temp.path / "bots");
    Store store(temp.path / "state.db");
    const Person creator{"creator", false};
    BotAccess{store}.setOwner(creator, "Source");
    NotesT3 t3;
    RuntimeOptions options;
    const auto now = unixTime();
    std::promise<void> probeStarted;
    auto probeStartedFuture = probeStarted.get_future();
    std::promise<void> probeFinished;
    auto probeFinishedFuture = probeFinished.get_future();
    std::thread databaseReadProbe;
    std::exception_ptr databaseReadError;
    bool checkCatchLock = false;
    bool databaseReadBlockedInCatch = false;
    options.clock = [&] {
        if (checkCatchLock) {
            checkCatchLock = false;
            databaseReadProbe = std::thread([&] {
                probeStarted.set_value();
                try {
                    static_cast<void>(Policy{store}.mode());
                } catch (...) {
                    databaseReadError = std::current_exception();
                }
                probeFinished.set_value();
            });
            probeStartedFuture.wait();
            databaseReadBlockedInCatch =
                probeFinishedFuture.wait_for(std::chrono::seconds(1)) == std::future_status::timeout;
        }
        return now;
    };
    options.modelCatalog = [&]() -> Json {
        checkCatchLock = true;
        throw BotCreationUncertain{};
    };
    options.applyBotChange = [&](const BotChange& change, const Json& catalog) { bots.apply(change, catalog); };
    Runtime runtime(store, model, t3, [](std::string_view) { return std::string{}; }, options);
    ConversationIntake(store).receive(creator, Intake{"Source", "", "env", "project"}, "catalog-error", "Create a Bot");
    runtime.runConversations();
    const bool probeWasStarted = databaseReadProbe.joinable();
    if (databaseReadProbe.joinable()) databaseReadProbe.join();
    if (databaseReadError) std::rethrow_exception(databaseReadError);
    check(probeWasStarted && databaseReadBlockedInCatch, "A catalog callback exception reached the Bot creation catch without its database lock");
    check(bots.cards().empty(), "An uncertain catalog callback published a Bot");
}

void botProfilesAndAvatars() {
    TemporaryDirectory temp;
    Bots bots(temp.path / "bots");

    {
        Store store(temp.path / "creation.db");
        SecretRequests secrets{store};
        const Person creator{"bot-creator", false};
        const Json profile{{"name", "Blue Lake"}, {"avatar", {{"kind", "shape"}, {"example", "sprout"}, {"color", "#69c9ac"}}}};
        secrets.submitSecret(localOwner, "secrets", secrets.requestSecret("secrets", {"creation-fixture"}), "blue-lake");
        bool rejected = false;
        try {
            BotAccess{store}.createOwnedBot(creator, [&](const auto& publish) { return bots.create(profile, std::nullopt, publish); });
        } catch (const Conflict&) {
            rejected = true;
        }
        check(rejected && bots.cards().empty() && !std::filesystem::exists(temp.path / "bots" / ".flock-issued-ids" / "blue-lake") &&
                  !Policy{store}.allows(creator, Action::bot_settings, "blue-lake"),
              "Rejected owner registration left a profile, issued ID, or owner");
    }

    // Create a Bot with role template and shape avatar without execution settings.
    const auto created = bots.create({
        {"name", "Scout"},
        {"role", "reviewer"},
        {"avatar", {{"kind", "shape"}, {"example", "sprout"}, {"color", "#69c9ac"}}},
    });
    check(created.at("id") == "scout" && created.at("name") == "Scout" && created.at("role") == "reviewer" &&
              created.at("avatar").at("kind") == "shape" && created.at("avatar").at("example") == "sprout" &&
              created.at("avatar").at("color") == "#69c9ac" && !created.at("soul").get<std::string>().empty(),
          "created Bot did not persist name, role starter SOUL, and shape avatar");

    // Duplicate name generates a unique slug ID; non-ASCII name falls back safely.
    const auto duplicate = bots.create({
        {"name", "Scout"},
        {"role", "custom"},
        {"avatar", {{"kind", "icon"}, {"icon", "sparkles"}, {"color", "#929dee"}}},
    });
    check(duplicate.at("id") == "scout-2" && duplicate.at("soul").get<std::string>().empty() &&
              duplicate.at("avatar").at("kind") == "icon" && duplicate.at("avatar").at("icon") == "sparkles",
          "duplicate Bot slug or icon avatar failed");
    Store store(temp.path / "scheduler.db");
    bots.syncSchedules(store, utc(2026, 11, 21, 0, 0), [](std::string_view id, std::string_view err) {
        throw std::runtime_error(std::string(id) + ": " + std::string(err));
    });
    Automations(store).fireDueAutomations(utc(2026, 11, 21, 0, 2));

    // Upload a valid PNG avatar, preserve it on name-only edit, replace with GIF, then switch to icon.
    const std::string pngBytes = std::string("\x89PNG\r\n\x1a\n", 8) + std::string(16, '\x01');
    const std::string gifBytes("GIF89a\x01\x00\x01\x00\x00\x00\x00;", 14);
    const auto uploaded = bots.updateProfile("scout",
                                             {
                                                 {"name", "Scout Prime"},
                                                 {"avatar", {{"kind", "upload"}, {"filename", "../dir/photo.png"}, {"color", "#75b8e8"}}},
                                             },
                                             AvatarImage{pngBytes});
    check(uploaded.at("name") == "Scout Prime" && uploaded.at("avatar").at("kind") == "upload" &&
              uploaded.at("avatar").at("filename") == "photo.png" && !uploaded.at("avatar").at("version").get<std::string>().empty(),
          "uploaded PNG avatar metadata was not saved");
    const auto savedPng = bots.avatarImage("scout");
    check(savedPng && savedPng->format().contentType == "image/png" && savedPng->bytes() == pngBytes,
          "stored PNG bytes did not match upload");

    // Rename without re-uploading keeps the existing image.
    const auto renamed = bots.updateProfile("scout",
                                            {
                                                {"name", "Scout Renamed"},
                                                {"avatar", {{"kind", "upload"}, {"color", "#75b8e8"}}},
                                            },
                                            std::nullopt);
    check(renamed.at("name") == "Scout Renamed" && renamed.at("avatar").at("version") == uploaded.at("avatar").at("version"),
          "renaming Bot lost existing uploaded image");

    const auto described = bots.updateProfile("scout", {
                                                           {"soul", " \tScouts new releases.\n"},
                                                           {"originalSoul", created.at("soul")},
                                                       });
    check(described.at("soul") == "Scouts new releases." && bots.soul("scout") == "Scouts new releases." &&
              described.at("name") == "Scout Renamed" && described.at("avatar").at("version") == uploaded.at("avatar").at("version"),
          "role update failed to save the text or changed the name or avatar");
    const auto cleared = bots.updateProfile("scout", {{"soul", " \n\t"}, {"originalSoul", described.at("soul")}});
    check(cleared.at("soul") == "" && !std::filesystem::exists(temp.path / "bots" / "scout" / "SOUL.md"),
          "clearing a Bot role left SOUL.md behind");

    // Existing execution config stays intact when editing profile.
    createBot(temp.path / "bots" / "release", botConfig(), "Release soul", "Release memory");
    bots.updateProfile("release", {
                                      {"name", "Release Bot"},
                                      {"avatar", {{"kind", "icon"}, {"icon", "compass"}, {"color", "#eec767"}}},
                                  });
    const auto loaded = bots.get("release");
    check(loaded.name == "Release Bot" && loaded.environmentId == "env-canonical" && loaded.projectId == "project-canonical",
          "editing profile altered existing Bot execution configuration");
    check(std::ranges::any_of(bots.cards(),
                              [](const Json& card) { return card.at("id") == "release" && card.at("avatar").at("icon") == "compass"; }),
          "updated Bot card did not retain its icon");

    // A save that would exceed the config read limit fails before the file changes.
    const auto bigDir = temp.path / "bots" / "big";
    std::filesystem::create_directories(bigDir);
    const auto bigText = Json{{"name", "Big"}, {"notes", std::string(128 * 1024 - 40, 'x')}}.dump();
    {
        std::ofstream(bigDir / "config.json") << bigText;
    }
    rejects<Conflict>(
        [&] { bots.updateProfile("big", {{"name", "Big"}, {"avatar", {{"kind", "icon"}, {"icon", "compass"}, {"color", "#eec767"}}}}); },
        "oversized config save accepted");
    std::ifstream bigFile(bigDir / "config.json");
    check(std::string(std::istreambuf_iterator<char>(bigFile), {}) == bigText, "rejected save changed config.json");
}

void pullRequestSettings() {
    TemporaryDirectory temp;
    const auto root = temp.path / "bots";
    const auto folder = root / "release";
    const auto config = botConfig();
    createBot(folder, config, "Review releases", "");
    Bots bots(root);
    check(bots.get("release").settings.value("fixPullRequests", true), "PR follow-ups did not default to on");

    const auto saved = bots.updateProfile("release", {{"fixPullRequests", false}});
    check(saved.at("fixPullRequests") == false && saved.at("soul") == "Review releases", "turning off PR follow-ups lost the Bot role");
    std::ifstream file(folder / "config.json");
    auto expected = config;
    expected["fixPullRequests"] = false;
    auto persisted = Json::parse(file);
    check(persisted.at("setupChanges").at("fixPullRequests").at("by") == "person", "PR follow-up attribution was not saved");
    persisted.erase("setupChanges");
    check(persisted == expected && Bots(root).get("release").settings.at("fixPullRequests") == false,
          "the PR setting was not persisted or an unrelated setting changed");

    expected["fixPullRequests"] = true;
    write(folder / "config.json", expected.dump());
    check(bots.get("release").settings.at("fixPullRequests") == true, "the current PR setting was not read from config");
    expected["fixPullRequests"] = "false";
    write(folder / "config.json", expected.dump());
    rejects<Conflict>([&] { bots.get("release"); }, "a non-boolean PR setting was accepted");
}

void savedSettingsStayReadableUnderARestrictiveUmask() {
    TemporaryDirectory temp;
    const auto path = temp.path / "settings.json";
    const auto inherited = umask(0477);
    try {
        app::writeSettingsFile(path, {{"port", 4100}});
    } catch (...) {
        umask(inherited);
        throw;
    }
    umask(inherited);
    check(app::readSettingsFile(path).at("port") == 4100, "settings saved under a restrictive umask could not be read back");
}
}

int main() {
    try {
        configuredSchedules();
        pinnedConversationDestinations();
        notesAndRoutingOnRestart();
        peersUseBotOwnership();
        removedBotConfigKeysAreRejected();
        responseContract();
        oversizedRequestStopsBeforeAccessingCredentials();
        missingChatGPTSignInIsTyped();
        {
            TemporaryDirectory temp;
            Store store(temp.path / "state.db");
            sessionConversationDispatch(store, botConfig());
        }
        botCreationCollisionIsRecoverable();
        conversationCreatedBotAvatars();
        conversationBotChangeCatalogExceptionHoldsLock();
        botProfilesAndAvatars();
        pullRequestSettings();
        savedSettingsStayReadableUnderARestrictiveUmask();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
