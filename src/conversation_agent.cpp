#include "conversation_call.hpp"
#include "session_send_receipts.hpp"
#include "turn_results.hpp"
#include "channel_connectors.hpp"
#include "session_participation_records.hpp"
#include "channel_delivery_queue.hpp"
#include "conversation_messages.hpp"
#include "flock/board_inbox.hpp"
#include "task_routing.hpp"
#include "task_records.hpp"
#include "task_sends.hpp"
#include "session_read_storage.hpp"
#include "session_participation_storage.hpp"
#include "session_message_storage.hpp"
#include "secret_storage.hpp"
#include "model_calls.hpp"
#include "memory_storage.hpp"
#include "local_machine_storage.hpp"
#include "journal_storage.hpp"
#include "git_storage.hpp"
#include "conversation_tools.hpp"
#include "conversation_turns.hpp"
#include "flock/session_question.hpp"
#include "task_interaction_storage.hpp"
#include "turn_runner.hpp"
#include "channel_storage.hpp"
#include "bot_settings_storage.hpp"
#include "bot_setup_storage.hpp"
#include "tool_batch.hpp"
#include "bot_lifecycle_storage.hpp"
#include "automation_storage.hpp"
#include "attachment_storage.hpp"
#include "flock/limits.hpp"
#include "conversation_context_storage.hpp"
#include "conversation_storage.hpp"
#include "journal_conversation.hpp"
#include "record_decode.hpp"
#include "task_context_storage.hpp"
#include "task_records.hpp"
#include "task_sends.hpp"
#include "flock/types.hpp"
#include "flock/intake.hpp"
#include "flock/bot_change.hpp"
#include "flock/json.hpp"
#include "flock/model.hpp"
#include "flock/model_error.hpp"
#include "flock/decision.hpp"
#include "flock/task.hpp"
#include "flock/session_settings.hpp"
#include "database.hpp"
#include "flock/secrets.hpp"
#include "flock/board_inbox.hpp"
#include "flock/policy.hpp"
#include "workspace_internal.hpp"
#include "flock/git_host.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

namespace flockv0 {
using conversation_storage::integer;
using conversation_storage::identifier;
using conversation_storage::japanese;
using conversation_storage::text;
using conversation_storage::ToolError;
using conversation_storage::ToolHistoryCache;
using conversation_storage::keptCallKey;
using conversation_storage::liveToolCall;
using limits::messages::maxBodyBytes;

namespace {
using conversation::Message;
using conversation::PrincipalSource;

const std::vector<std::string> channelTools{"channel_edit_message", "channel_react", "channel_send_attachment", "publish_artifact",
                                            "read_channel_attachment"};

constexpr int activeTaskLimit = 12;
constexpr int terminalTaskLimit = 8;
constexpr int findLimit = 10;
constexpr std::size_t resultChunk = 6000;

struct TaskResult {
    std::string text;
    bool truncated = false;
    Json source;
};

TaskResult taskResult(Id id, std::string_view kind, const Json& data) {
    if (kind == "report") {
        auto report = decodeTaskReport(id, data);
        return {std::move(report.text),
                report.truncated,
                {{"sessionId", report.sessionId},
                 {"environmentId", report.environmentId},
                 {"threadId", report.threadId},
                 {"runId", report.resultRunId.empty() ? report.runId : report.resultRunId},
                 {"itemId", report.itemId}}};
    }
    return {field(data, "text"), false, nullptr};
}

const std::vector<std::string> turnTools{"start_task",
                                         "send_to_task",
                                         "cancel_task",
                                         "complete_task",
                                         "answer_session_question",
                                         "message_session",
                                         "invite_bot",
                                         "leave_session",
                                         "interrupt_session",
                                         "read_result",
                                         "find_tasks",
                                         "flock_session_search",
                                         "flock_session_events",
                                         "read_tool_result",
                                         "reply"};
const std::vector<std::string> webTools{"compact_conversation",
                                        "expand_context",
                                        "list_secrets",
                                        "request_secret_input",
                                        "list_connections",
                                        "check_environment_readiness",
                                        "request_bot_change",
                                        "read_memory",
                                        "memory_history",
                                        "create_schedule",
                                        "list_schedules",
                                        "remove_schedule",
                                        "create_reminder",
                                        "create_trigger"};

std::string_view modelFailureReason(ModelErrorCode code) {
    switch (code) {
    case ModelErrorCode::authentication_required: return "authentication_required";
    case ModelErrorCode::unsupported_reasoning_effort: return "unsupported_reasoning_effort";
    case ModelErrorCode::image_rejected: return "image_rejected";
    case ModelErrorCode::invalid_tool_count: return "invalid_tool_count";
    case ModelErrorCode::invalid_tool_output: return "invalid_tool_output";
    case ModelErrorCode::unavailable_tool: return "unavailable_tool";
    case ModelErrorCode::invalid_tool_arguments: return "invalid_tool_arguments";
    case ModelErrorCode::inference_failed: return "inference_failed";
    }
    return "inference_failed";
}

std::string modelFailureReply(ModelErrorCode code, bool ja) {
    if (code == ModelErrorCode::authentication_required)
        return ja ? "ChatGPTへのサインインが必要です。Flockの設定からサインインしてください。"
                  : "This Flock needs a ChatGPT sign-in. Open Flock settings and sign in to ChatGPT.";
    if (code == ModelErrorCode::image_rejected)
        return ja ? "添付画像を読み込めませんでした。別の画像に差し替えるか、画像を外して、メッセージを送り直してください。"
                  : "I couldn’t read an attached image. Replace it or remove it, then send your message again.";
    return ja ? "このBotは応答を作成できませんでした。" : "This Bot couldn’t produce a reply.";
}

std::string requestName(const TaskData& task) {
    const std::string_view request = task.request;
    return bounded(request.substr(0, request.find('\n')), 160);
}

ConversationReplyStatus effectStatus(const Json& actions) {
    using enum ConversationReplyStatus;
    auto status = done;
    for (const auto& action : actions) {
        const auto effect = field(action, "effect");
        if (effect == "interrupt_requested") return stopping;
        if (effect == "started" || effect == "answered" || (effect == "sent" && action.contains("taskId"))) status = working;
    }
    return status;
}
}

bool conversation::allowsTurnTool(const Message& message, std::string_view tool) {
    if (!message.botOrigin) return true;
    constexpr std::string_view personTools[]{botSetupTool,         "request_bot_change",   "write_memory",    "revert_memory_edit",
                                             "read_memory",        "memory_history",       "request_secret_input", "list_secrets",
                                             "compact_conversation", "create_schedule",    "list_schedules",  "remove_schedule",
                                             "create_reminder",    "create_trigger",       "workspace_write_file", "mcp_call_tool",
                                             installationSettingsTool};
    if (std::ranges::find(personTools, tool) != std::ranges::end(personTools)) return false;
    // Direct Bot messages already have a smaller tool set than Session participants.
    return !message.routing.contains("botMessage") || (!isBotTool(tool) && std::ranges::find(webTools, tool) == webTools.end());
}

std::optional<TaskData> ConversationTurns::wakeTask(const Message& message) const {
    const auto wake = message.routing.find("sessionWake");
    if (wake == message.routing.end() || !wake->contains("taskId")) return std::nullopt;
    auto task = taskRecords.find(wake->at("taskId").get<Id>());
    if (!task || task->botId != message.bot) return std::nullopt;
    return task;
}

Json ConversationTurns::taskView(const TaskData& task, bool full) const {
    const auto scrub = secretStorage.redactor(task.botId);
    const auto limit = [&](const std::string& value, std::size_t bytes) { return full ? value : bounded(value, bytes); };
    Json sessions = Json::array();
    for (const auto& session : task.sessions) {
        auto view = taskSessionJson(session);
        view.erase("link");
        if (const auto report = taskRecords.latestReport(task.id, session.id); report && full)
            view["report"] = {{"messageId", report->id}, {"status", report->status}, {"resultRunId", report->resultRunId},
                              {"excerpt", bounded(scrub.text(report->text), 8000)}};
        sessions.push_back(std::move(view));
    }
    Json view{{"taskId", task.id},
              {"state", taskStateName(task.state)},
              {"running", task.running()},
              {"request", limit(task.request, 800)},
              {"sessions", std::move(sessions)}};
    if (!task.doneWhen.empty()) view["doneWhen"] = limit(task.doneWhen, 1600);
    if (task.commit) view["commit"] = *task.commit;
    if (!task.report.empty()) view["report"] = limit(task.report, 600);
    return scrub.record(std::move(view));
}

TaskData ConversationTurns::ownTask(Id taskId, const Message& message) const {
    auto row = database.query(R"SQL(
SELECT t.id FROM tasks t LEFT JOIN channel_tasks c ON c.task_id=t.id
WHERE t.id=? AND t.bot_id=? AND (?='' OR c.scope_key=?)
)SQL",
                              {taskId, message.bot, message.channelScope, message.channelScope});
    if (row.next()) return taskRecords.load(taskId);
    throw ToolError("No task with taskId " + std::to_string(taskId));
}

Json ConversationTurns::resultReference(Id messageId, const Message& message) const {
    auto row = database.query(R"SQL(
SELECT t.id,t.state,j.kind,j.data,t.request
FROM journal j JOIN tasks t ON t.id=j.task_id
LEFT JOIN channel_tasks c ON c.task_id=t.id
WHERE j.id=? AND t.bot_id=? AND j.kind IN ('report','completed','cancelled') AND (?='' OR c.scope_key=?)
)SQL",
                              {messageId, message.bot, message.channelScope, message.channelScope});
    if (!row.next()) throw ToolError("No result with messageId " + std::to_string(messageId));
    const auto taskId = row.number(0);
    const auto kind = row.string(2);
    auto decoded = taskResult(messageId, kind, row.json(3));
    Json result = {{"taskId", taskId},
                   {"messageId", messageId},
                   {"text", std::move(decoded.text)},
                   {"kind", kind},
                   {"taskState", row.string(1)},
                   {"request", row.string(4)},
                   {"truncated", decoded.truncated}};
    if (!decoded.source.is_null()) result["run"] = std::move(decoded.source);
    return secretStorage.redactor(message.bot).record(std::move(result));
}

Json TurnRunner::conversationSteps(const Message& message, int step, std::vector<ModelImage>& images, ToolHistoryCache& cache) {
    // Every saved call is checked with one of two redactors, each built once per step. The Bot's redactor also gives the
    // redaction revision that the kept calls were checked against.
    Json revision;
    const auto botRedactor = secretStorage.redactor(message.bot, &revision);
    std::optional<SecretRedactor> sharedRedactor;
    const auto shared = [&]() -> const SecretRedactor& {
        if (!sharedRedactor) sharedRedactor.emplace(secretStorage.sharedRedactor());
        return *sharedRedactor;
    };
    const bool gitNotification = message.principalSource == PrincipalSource::gitWebhook;
    const auto callRedactor = [&](std::string_view tool, const Json& args) -> const SecretRedactor& {
        return ModelCalls::usesSharedRedactor(tool, args, gitNotification) ? shared() : botRedactor;
    };
    const auto savedArgs = [](const Json& decision) {
        auto args = decision.at("args");
        if (args.is_object() && decision["tool"] == "channel_send_attachment") args.erase("contentBase64");
        if (args.is_object() && decision["tool"] == "publish_artifact") args.erase("html");
        return args;
    };
    const auto entry = [&](const Json& decision, Json args, Json result, int savedStep, std::size_t callIndex) -> Json {
        const auto tool = field(decision, "tool");
        if ((decision.contains("rejection") && result.value("untrustedData", false)) ||
            modelArgumentsContainProtected(callRedactor(tool, args), tool, args)) {
            args = Json::object();
            result = toolFailure("Saved tool history is unavailable. Check the target before retrying.");
        }
        return {{"tool", decision.at("tool")},
                {"args", std::move(args)},
                {"result", std::move(result)},
                {"_ref", {{"messageId", message.id}, {"step", savedStep}, {"callIndex", callIndex}}}};
    };
    // A live call depends on more than its row, so it is checked again at every step.
    const auto liveEntry = [&](const ToolHistoryCache::Call& call) {
        const auto& decision = call.decision;
        auto args = savedArgs(decision);
        auto result = channelStorage.channelToolStatus(message.id, message.bot, call.result, &images);
        if (args.is_object() && args.contains("docId")) {
            const bool reading = decision.at("tool") == "read_memory" || decision.at("tool") == "memory_history";
            const auto action = reading ? Action::shared_memory_read : Action::shared_memory_write;
            const auto document = field(args, "docId");
            const auto policy = permissions;
            if (!policy.allows(conversationMessages.actor(message), action, document) ||
                policy.forbidden(message.bot, action, document)) {
                args = Json::object();
                result = {{"ok", false}, {"error", "Memory access denied"}};
            } else {
                args = shared().record(std::move(args));
                result = shared().record(std::move(result));
            }
        }
        return entry(decision, std::move(args), std::move(result), call.step, call.callIndex);
    };
    const auto saved = [&](const Json& decision, const Json& result, int savedStep, std::size_t callIndex) {
        ToolHistoryCache::Call call{.step = savedStep, .callIndex = callIndex};
        auto args = savedArgs(decision);
        call.live = liveToolCall(field(decision, "tool"), args, result);
        if (call.live) {
            call.decision = decision;
            call.result = result;
        } else {
            call.entry = entry(decision, std::move(args), result, savedStep, callIndex);
        }
        return call;
    };

    // Kept calls were checked against this redaction revision; a new protected value checks them all again.
    if (!cache.matches(message.id, revision)) cache.reset(message.id, revision);
    std::vector<ToolHistoryCache::Call> uncached;
    // A step still waiting for its result keeps it and every later step out of the cache until the result is saved.
    bool waiting = false;
    auto steps = database.query("SELECT decision,result,step FROM conversation_steps WHERE message_id=? AND step>=? AND step<? ORDER BY step",
                                {message.id, cache.nextStep(), step});
    while (steps.next()) {
        const auto savedStep = static_cast<int>(steps.number(2));
        if (steps.string(1).empty()) {
            waiting = true;
            continue;
        }
        const auto calls = steps.json(0);
        const auto results = steps.json(1);
        for (std::size_t i = 0; i < calls.size(); ++i) {
            auto call = saved(calls.at(i), results.at(i), savedStep, i + 1);
            if (waiting)
                uncached.push_back(std::move(call));
            else
                cache.add(std::move(call));
        }
        if (!waiting) cache.keepThrough(savedStep + 1);
    }
    if (!waiting) cache.keepThrough(step);

#ifndef NDEBUG
    // Debug builds check that every kept call is what checking its row again gives.
    {
        auto all = database.query("SELECT decision,result,step FROM conversation_steps WHERE message_id=? AND step<? AND result IS NOT NULL"
                                  " ORDER BY step",
                                  {message.id, cache.nextStep()});
        std::size_t index = 0;
        while (all.next()) {
            const auto calls = all.json(0);
            const auto results = all.json(1);
            for (std::size_t i = 0; i < calls.size(); ++i, ++index) {
                const auto fresh = saved(calls.at(i), results.at(i), static_cast<int>(all.number(2)), i + 1);
                const auto& kept = cache.calls().at(index);
                assert(fresh.live == kept.live && fresh.entry == kept.entry && fresh.decision == kept.decision && fresh.result == kept.result);
            }
        }
        assert(index == cache.calls().size());
    }
#endif

    Json turn = Json::array();
    const auto& calls = cache.calls();
    for (std::size_t index = 0; index < calls.size(); ++index) {
        const auto& call = calls[index];
        if (call.live) {
            turn.push_back(liveEntry(call));
        } else if (!turn.empty() && turn.back().contains(keptCallKey)) {
            turn.back()[keptCallKey][1] = index + 1; // One placeholder stands for each run of kept calls.
        } else {
            turn.push_back(call.placeholder);
        }
    }
    for (auto& call : uncached) turn.push_back(call.live ? liveEntry(call) : std::move(call.entry));
    return turn;
}

Json TurnRunner::turnInput(const Message& message, int step, Seconds now, Json machines, std::vector<ModelImage>& images,
                           const TaskDestinations& linked, ToolHistoryCache& toolHistory) {
    if (message.principalSource == PrincipalSource::gitWebhook) {
        const auto& gitEvent = message.routing.at("gitEvent");
        const auto task = taskRecords.load(gitEvent.at("taskId").get<Id>());
        const auto scrub = secretStorage.sharedRedactor();
        auto event = Json{{"kind", "conversation_turn"},
                          {"messageId", message.id},
                          {"text", message.text},
                          {"currentTime", now},
                          {"replyTo", nullptr},
                          {"turn", conversationSteps(message, step, images, toolHistory)},
                          {"gitEvent", scrub.record(gitEvent)}};
        if (auto pullRequests = gitStorage.watchedPullRequests(message); !pullRequests.empty())
            event["watchedPullRequests"] = scrub.record(std::move(pullRequests));
        return {{"task", conversationTurns.taskView(task, true)}, {"event", std::move(event)}, {"history", Json::array()}};
    }
    const auto scrub = secretStorage.redactor(message.bot);
    Json tasks = Json::array();
    std::set<Id> listed;
    const bool web = message.channelScope.empty();
    const auto summaries = web ? conversationContextStorage.compactions(message.bot, 0, 1, message.id) : Json::array();
    const Id boundary = summaries.empty() ? 0 : summaries.front().at("endMessageId").get<Id>();
    const auto addTask = [&](Id taskId) {
        if (!listed.insert(taskId).second) return;
        auto view = conversationTurns.taskView(taskRecords.load(taskId), false);
        auto latest = database.query("SELECT id,kind,data FROM journal WHERE task_id=? AND kind IN ('report','completed','cancelled')"
                                     " ORDER BY id DESC LIMIT 1",
                                     {taskId});
        if (latest.next()) {
            const auto messageId = latest.number(0);
            Json result = {{"messageId", messageId}, {"kind", latest.string(1)}};
            if (messageId > boundary) result["excerpt"] = bounded(scrub.text(taskResult(messageId, latest.string(1), latest.json(2)).text), 600);
            view["latestResult"] = std::move(result);
        }
        tasks.push_back(std::move(view));
    };
    bool moreTasks = false;
    {
        auto rows = database.query(R"SQL(
SELECT t.id FROM tasks t LEFT JOIN channel_tasks c ON c.task_id=t.id
WHERE t.bot_id=? AND t.state='open' AND (?='' OR c.scope_key=?)
ORDER BY t.id DESC LIMIT ?
)SQL",
                                   {message.bot, message.channelScope, message.channelScope, activeTaskLimit + 1});
        for (int i = 0; rows.next(); ++i) {
            if (i == activeTaskLimit) {
                moreTasks = true;
                break;
            }
            addTask(rows.number(0));
        }
    }
    {
        auto rows = database.query(R"SQL(
SELECT t.id FROM tasks t LEFT JOIN channel_tasks c ON c.task_id=t.id
WHERE t.bot_id=? AND t.state IN ('completed','cancelled') AND (?='' OR c.scope_key=?)
ORDER BY t.id DESC LIMIT ?
)SQL",
                                   {message.bot, message.channelScope, message.channelScope, terminalTaskLimit});
        while (rows.next()) addTask(rows.number(0));
    }

    Json replyTo = nullptr;
    if (message.replyTo) {
        auto row = database.query(R"SQL(
SELECT j.kind,j.task_id,j.data,m.text,original.id,original.text,original.reply_to
FROM journal j LEFT JOIN tasks t ON t.id=j.task_id
LEFT JOIN messages m ON m.id=j.id
LEFT JOIN messages original ON original.id=j.reply_to_message_id AND original.bot_id=?3
WHERE j.id=?1 AND j.id<?2 AND (j.conversation_bot_id=?3 OR t.bot_id=?3)
)SQL",
                                  {message.replyTo, message.id, message.bot});
        if (row.next()) {
            const auto kind = row.string(0);
            const Id taskId = row.number(1);
            const auto data = row.json(2);
            replyTo = {{"messageId", message.replyTo}};
            if (kind == "report" || kind == "completed" || kind == "cancelled") {
                const auto decoded = taskResult(message.replyTo, kind, data);
                replyTo.update({{"kind", "result"}, {"taskId", taskId}, {"text", bounded(decoded.text, 2000)}});
                addTask(taskId);
            } else if (kind == "conversation_reply") {
                const auto reply = decodeConversationReply(message.replyTo, data);
                replyTo.update({{"kind", "bot_message"}, {"text", bounded(reply.text, 2000)}});
                if (!reply.suggestions.is_null()) replyTo["suggestions"] = reply.suggestions;
                if (!row.null(4)) {
                    replyTo["inReplyTo"] = {{"messageId", row.number(4)}, {"text", bounded(row.string(5), maxBodyBytes)}};
                    if (row.number(6)) replyTo["inReplyTo"]["replyToMessageId"] = row.number(6);
                }
            } else if (kind == "conversation_message") {
                replyTo.update({{"kind", "user_message"}, {"text", bounded(row.string(3), 2000)}});
            } else {
                replyTo.update({{"kind", kind}, {"text", bounded(field(data, "text"), 2000)}});
            }
        } else
            replyTo = {{"messageId", message.replyTo}, {"kind", "unavailable"}};
    }

    Json environments = Json::array();
    for (const auto& [name, route, thread] : linked.direct) {
        Json choice{{"name", name.empty() ? route.environmentId : name}, {"environmentId", route.environmentId}};
        if (name.empty()) choice["default"] = true;
        if (const auto* projects = linked.projects(route); projects && !projects->empty()) {
            choice["projects"] = projectChoices(*projects, scrub);
            const auto preferred =
                route.projectId.empty() ? taskRouting.rememberedT3Project(message.bot, route.environmentId) : route.projectId;
            if (std::ranges::find(*projects, preferred, &T3Project::id) != projects->end()) choice["projectId"] = preferred;
        }
        environments.push_back(std::move(choice));
    }
    for (const auto& linkedChoice : linked.linked) {
        Json choice{{"name", scrub.text(linkedChoice.name)},
                    {"environmentId", linkedChoice.route.environmentId},
                    {"projectId", linkedChoice.route.projectId},
                    {"gatewayEnvironmentId", linkedChoice.route.gatewayEnvironmentId},
                    {"linked", true}};
        if (const auto access = linked.access(linkedChoice.route); !access.empty()) choice["access"] = access;
        environments.push_back(std::move(choice));
    }

    const auto channel = channelStorage.channelContext(message.id, message.bot, &images);
    auto turn = conversationSteps(message, step, images, toolHistory);
    const auto expandedBytes = ConversationContextStorage::boundExpandedContext(turn);
    auto history = conversationContextStorage.conversationHistory(message, summaries, expandedBytes);
    Json event{{"kind", "conversation_turn"}, {"messageId", message.id},       {"text", message.text},
               {"currentTime", now},          {"replyTo", std::move(replyTo)}, {"turn", std::move(turn)}};
    if (message.routing.contains("sessionOrigin")) event["sessionOrigin"] = message.routing.at("sessionOrigin");
    for (const auto* key : {"sessionWake", "sessionInvitation", "botMessage"})
        if (message.routing.contains(key)) event[key] = message.routing.at(key);
    if (message.routing.contains("automation") && !message.routing.contains("sessionWake"))
        event["automation"] = scrub.record(message.routing.at("automation"));
    if (const auto woken = conversationTurns.wakeTask(message)) {
        auto view = conversationTurns.taskView(*woken, true);
        view["reason"] = field(message.routing.at("sessionWake"), "reason");
        event["task"] = std::move(view);
    }
    event.update(channel);
    if (web) event["attachments"] = attachments.attachmentViews(message.id);
    Json task{{"tasks", std::move(tasks)},
              {"moreTasks", moreTasks},
              {"environments", std::move(environments)},
              {"localMachines", std::move(machines)}};
    if (!linked.unavailable.empty()) task["linkedEnvironmentIssues"] = linked.unavailable;
    return {{"task", std::move(task)}, {"event", std::move(event)}, {"history", std::move(history)}};
}

Json TurnRunner::applyTurnTool(const Message& message, int step, const Decision& decision, Seconds now, const BotTools& settings) {
    const auto& args = decision.args;
    if (!args.is_object()) throw ToolError("Tool arguments must be an object");
    const auto& tool = decision.tool;
    const auto& bot = message.bot;
    const auto& routing = message.routing;
    if (tool == "complete_task" && routing.contains("gitEvent")) return gitStorage.applyGitTaskDecision(message, decision);
    if (tool == "read_memory" || tool == "memory_history" || tool == "write_memory" || tool == "revert_memory_edit") {
        auto result = memoryStorage.conversationMemory(message, tool, args, now);
        result["ok"] = true;
        return result;
    }
    if (tool == "read_tool_result") {
        const auto sourceMessage = identifier(args, "messageId", true);
        const auto sourceStep = identifier(args, "step", true);
        const auto index = identifier(args, "callIndex", true);
        if (sourceMessage != message.id || sourceStep >= step || index > static_cast<Id>(maxToolCalls))
            throw ToolError("Unknown tool result in this turn");
        auto saved = database.query("SELECT json_extract(decision,?) FROM conversation_steps "
                                    "WHERE message_id=? AND step=? AND result IS NOT NULL",
                                    {"$[" + std::to_string(index - 1) + "].tool", message.id, sourceStep});
        if (!saved.next() || !conversation_storage::canRereadToolResult(saved.string(0)))
            throw ToolError("Unknown tool result in this turn");
        return {{"ok", true}};
    }
    if (auto result = channelStorage.channelTool(message.id, bot, decision); !result.is_null()) return result;
    if (auto result = localMachineStorage.localMachineTool(bot, message.channelScope, decision); !result.is_null()) return result;
    if (std::ranges::find(webTools, tool) != webTools.end()) {
        if (!message.channelScope.empty() && !permissions.allows(conversationMessages.actor(message), Action::bot_settings, bot))
            throw ToolError("Only someone who manages this Bot can use this action here");
        if (tool == "compact_conversation" || tool == "expand_context")
            return conversationContextStorage.contextTool(tool, args, message, step);
        const auto actor = conversationMessages.actor(message);
        auto result = botSettingsStorage.botSettingsTool(bot, message.id, settings, decision);
        if (result.is_null()) result = automationStorage.automationTool(bot, actor, routing, decision, now);
        if (result.is_null()) throw ToolError("Unknown conversation tool");
        result["ok"] = true;
        return result;
    }
    const auto openTask = [&] {
        auto task = conversationTurns.ownTask(identifier(args, "taskId", true), message);
        if (!task.open())
            throw ToolError("The task is " + std::string(taskStateName(task.state)), {{"taskId", task.id}, {"current", conversationTurns.taskView(task, false)}});
        return task;
    };
    if (tool == "complete_task") {
        auto task = openTask();
        if (message.botOrigin) {
            const auto woken = conversationTurns.wakeTask(message);
            if (!woken || woken->id != task.id) throw ToolError("This action needs a message from the person");
        }
        if (task.running() || taskRecords.unconfirmedSends(task.id))
            throw ToolError("A Session is still working on this task, or Flock is still confirming a send with T3. Wait for its report, "
                            "or cancel the task.",
                            {{"taskId", task.id}, {"current", conversationTurns.taskView(task, false)}});
        const auto learnings = args.find("learnings");
        const auto source = taskRecords.latestReport(task.id);
        const bool learnable = learnings != args.end() && source && !source->resultRunId.empty() &&
                               conversation_storage::hasText(source->text) && memoryStorage.canLearnFrom(task);
        const auto completion = taskRecords.complete(task, text(args, "report", limits::session_prompt::maxDecisionTextBytes, true));
        Json result{{"ok", true}, {"taskId", task.id}, {"effect", "completed"}};
        auto notSaved = Json::array();
        if (learnable)
            notSaved = memoryStorage.learnFromWork(task, completion, source->id, source->resultRunId, *learnings, now);
        else if (learnings != args.end())
            for (std::size_t i = 0; i < learnings->size(); ++i)
                notSaved.push_back({{"index", i}, {"reason", "This task's Session report cannot be learned from"}});
        if (!notSaved.empty()) result["learningsNotSaved"] = std::move(notSaved);
        return result;
    }
    if (tool == "cancel_task") {
        auto task = openTask();
        taskRecords.cancel(task, text(args, "reason", 2000, false));
        taskRecords.stopRuns(task.id, std::nullopt, now);
        return {{"ok", true}, {"effect", "cancelled"}, {"taskId", task.id}};
    }
    if (tool == "interrupt_session") {
        auto task = openTask();
        auto session = selectTaskSession(task, args);
        if (!session.active() || session.runId.empty())
            throw ToolError("This Session has no work in progress to stop", {{"taskId", task.id}, {"sessionId", session.id}});
        session.status = TaskSessionStatus::interrupted;
        session.question.reset();
        session.detail.clear();
        taskRecords.saveSession(task.id, session);
        taskRecords.stopRuns(task.id, session.id, now);
        return {{"ok", true}, {"effect", "interrupt_requested"}, {"taskId", task.id}, {"sessionId", session.id}};
    }
    if (tool == "read_result") {
        const auto result = conversationTurns.resultReference(identifier(args, "messageId", true), message);
        const auto& body = result.at("text").get_ref<const std::string&>();
        std::size_t offset = 0;
        if (args.contains("offset")) {
            if (!args["offset"].is_number_integer() || args["offset"].get<long double>() < 0)
                throw ToolError("offset must be a non-negative integer");
            offset = std::min<std::size_t>(args["offset"].get<std::size_t>(), body.size());
        }
        while (offset < body.size() && (static_cast<unsigned char>(body[offset]) & 0xc0) == 0x80) ++offset;
        const auto chunk = bounded(std::string_view(body).substr(offset), resultChunk);
        const auto next = offset + chunk.size();
        Json view = {{"ok", true},
                     {"messageId", result.at("messageId")},
                     {"taskId", result.at("taskId")},
                     {"request", bounded(field(result, "request"), 800)},
                     {"kind", result.at("kind")},
                     {"text", chunk},
                     {"offset", offset},
                     {"end", next >= body.size()},
                     {"truncatedWhenSaved", result.at("truncated")}};
        if (next < body.size()) view["nextOffset"] = next;
        return view;
    }
    if (tool == "find_tasks") {
        const auto viewTask = [&](const TaskData& task, bool full) {
            auto view = conversationTurns.taskView(task, full);
            auto result = database.query("SELECT id,kind FROM journal WHERE task_id=? AND kind IN ('report','completed','cancelled')"
                                         " ORDER BY id DESC LIMIT 1",
                                         {task.id});
            if (result.next()) view["latestResult"] = {{"messageId", result.number(0)}, {"kind", result.string(1)}};
            return view;
        };
        if (const auto id = identifier(args, "taskId", false))
            return {{"ok", true}, {"tasks", Json::array({viewTask(conversationTurns.ownTask(id, message), true)})}};

        const auto search = text(args, "query", 400, false);
        const auto before = identifier(args, "before", false);
        auto rows = database.query(R"SQL(
SELECT t.id FROM tasks t LEFT JOIN channel_tasks c ON c.task_id=t.id
WHERE t.bot_id=? AND (?='' OR instr(lower(t.request),lower(?))>0)
AND (?=0 OR t.id<?) AND (?='' OR c.scope_key=?) ORDER BY t.id DESC LIMIT ?
)SQL",
                                   {bot, search, search, before, before, message.channelScope, message.channelScope, findLimit + 1});
        Json found = Json::array();
        Id last = 0;
        bool more = false;
        while (rows.next()) {
            if (static_cast<int>(found.size()) == findLimit) {
                more = true;
                break;
            }
            last = rows.number(0);
            found.push_back(viewTask(taskRecords.load(last), false));
        }
        Json response = {{"ok", true}, {"tasks", std::move(found)}};
        if (more) response["before"] = last;
        return response;
    }
    throw ToolError("Unknown tool " + tool + "; use one of the provided tools");
}

bool ConversationTurns::allowsSilentFinish(const Message& message) const {
    auto sends = database.query(R"SQL(
SELECT count(*),count(*) FILTER (WHERE json_extract(result,'$[0].effect')='sent')
FROM conversation_steps WHERE message_id=? AND instr(decision,'message_bot')>0
  AND json_extract(decision,'$[0].tool')='message_bot'
)SQL",
                                {message.id});
    sends.next();
    return sends.number(0) == sends.number(1);
}

void ConversationTurns::finishTurn(const Message& message, std::optional<std::string> text, const Json& suggestions,
                                   ConversationReplyRoute route) {
    using enum ConversationReplyRoute;
    if (!text && !allowsSilentFinish(message)) throw ToolError("This turn requires a reply");
    if (route == session_access || route == access || route == channel_access || route == bot_paused) {
        auto pending = database.query(R"SQL(
SELECT step FROM conversation_steps WHERE message_id=? AND result IS NULL
  AND json_extract(effect,'$.kind') IN ('message_session','task_send')
  AND json_extract(effect,'$.sendState')='prepared'
)SQL",
                                      {message.id});
        std::vector<int> steps;
        while (pending.next()) steps.push_back(static_cast<int>(pending.number(0)));
        for (const auto step : steps)
            turnResults.save(message.id, step,
                             Json::array({secretStorage.redactor(message.bot)
                                              .record({{"ok", false},
                                                       {"delivery", "not_accepted"},
                                                       {"error", "The turn ended before the T3 Session message was sent."}})}));
    }
    const auto close = [&](const Json& replyId) {
        modelCalls.releaseModelCall(modelCalls.takeReservedConversationCall(message.id));
        database.exec("UPDATE conversation_turns SET status='done',reply_id=?,silent=? WHERE message_id=?",
                      {replyId, int{replyId.is_null()}, message.id});
        database.exec("DELETE FROM conversation_retries WHERE message_id=?", {message.id});
        turnResults.discardUnpersisted(message.id);
    };
    if (!text) {
        if (message.channelScope.empty()) {
            auto steps = database.query(
                "SELECT decision,result FROM conversation_steps WHERE message_id=? AND result IS NOT NULL ORDER BY step", {message.id});
            while (steps.next()) {
                const auto calls = steps.json(0);
                const auto results = steps.json(1);
                for (std::size_t i = 0; i < calls.size() && i < results.size(); ++i) {
                    const auto& call = calls.at(i);
                    const auto& result = results.at(i);
                    if (field(call, "tool") != "message_bot" || !result.value("ok", false) || field(result, "effect") != "sent" ||
                        !result.contains("messageId"))
                        continue;
                    const auto& args = call.at("args");
                    journalStorage.journalConversationHandoff(message.bot, message.id, field(args, "botId"),
                                                              result.at("messageId").get<Id>());
                }
            }
        }
        return close(nullptr);
    }
    Json actions = Json::array();
    std::set<Id> touched;
    Json artifacts = Json::array();
    auto steps = database.query("SELECT decision,result FROM conversation_steps WHERE message_id=? AND result IS NOT NULL"
                                " ORDER BY step",
                                {message.id});
    while (steps.next()) {
        const auto calls = steps.json(0);
        const auto results = steps.json(1);
        for (std::size_t i = 0; i < results.size(); ++i) {
            const auto& result = results.at(i);
            const bool ok = result.value("ok", false);
            if (result.contains("artifact") && channelStorage.channelToolStatus(message.id, message.bot, result).value("ok", false))
                artifacts.push_back(result.at("artifact"));
            if (!ok || !result.contains("effect")) continue;
            const auto& call = calls.at(i);
            Json action = {{"tool", call.at("tool")}, {"effect", result.at("effect")}};
            if (action.at("tool") == "message_bot") {
                const auto& sent = call.at("args");
                action["botId"] = sent.at("botId");
                action["text"] = bounded(secretStorage.redactor(message.bot).text(sent.value("text", std::string{})), 2000);
                if (result.contains("messageId")) action["messageId"] = result.at("messageId");
                if (sent.value("forward", false)) action["forwarded"] = true;
            }
            if (result.contains("taskId")) {
                action["taskId"] = result.at("taskId");
                touched.insert(result.at("taskId").get<Id>());
            }
            actions.push_back(std::move(action));
        }
    }
    if (route == error && !actions.empty()) {
        const bool ja = japanese(message.text);
        *text += ja ? "\n\nこのメッセージで実行済みの操作:" : "\n\nAlready done for this message:";
        for (const auto& action : actions) {
            *text += "\n- " + field(action, "effect") + ": ";
            if (action.contains("taskId")) *text += requestName(taskRecords.load(action.at("taskId")));
            if (action.contains("botId")) *text += field(action, "botId");
        }
    }
    std::optional<Id> linked;
    if (message.principalSource == PrincipalSource::gitWebhook)
        linked = message.routing.at("gitEvent").at("taskId").get<Id>();
    else if (touched.size() == 1)
        linked = *touched.begin();
    const auto scrub = secretStorage.redactor(message.bot);
    const ConversationReplyEntry entry{.replyToMessageId = message.id,
                                       .text = scrub.text(*text),
                                       .status = effectStatus(actions),
                                       .route = route,
                                       .actions = std::move(actions),
                                       .suggestions = suggestions.is_array() && !suggestions.empty() ? scrub.payload(suggestions) : Json(),
                                       .artifacts = artifacts.empty() ? Json() : std::move(artifacts)};
    const auto replyId = journalStorage.journalConversationReply(linked, message.bot, entry);
    if (!message.channelScope.empty() && channelConnectors.messageAuthorized(message.id, message.bot))
        channelDeliveries.reply(message.id, replyId, entry.text, entry.suggestions.is_null() ? Json::array() : entry.suggestions);
    database.exec("UPDATE journal SET task_id=? WHERE id=?", {linked ? Json(*linked) : Json(nullptr), message.id});
    close(replyId);
}

bool ConversationTurns::authorizeTurn(const Message& message) {
    if (!isNextTurn(message.id) || botLifecycle.botPaused(message.bot)) return false;
    if (message.principalSource == PrincipalSource::gitWebhook) {
        if (gitStorage.canReceiveGitWebhook(message.bot, message.routing.at("gitEvent"))) return true;
        modelCalls.releaseModelCall(modelCalls.takeReservedConversationCall(message.id));
        database.exec("UPDATE conversation_turns SET status='done' WHERE message_id=?", {message.id});
        database.exec("DELETE FROM conversation_retries WHERE message_id=?", {message.id});
        return false;
    }
    const auto wake = message.routing.find("sessionWake");
    const bool isWake = wake != message.routing.end();
    const bool stoppedWake =
        isWake && sessionParticipations.stopped(message.bot, {field(*wake, "environmentId"), field(*wake, "threadId")}, message.id);
    const bool usesSessionOrigin =
        message.principalSource == PrincipalSource::session || (isWake && message.routing.contains("sessionOrigin"));
    // A wake can be queued before a stop commits and reach this turn after it commits.
    if (stoppedWake || (usesSessionOrigin && !sessionParticipations.activeOrigin(message))) {
        finishTurn(message, "The T3 Session participation has ended.", nullptr, ConversationReplyRoute::session_access);
        return false;
    }
    if (message.principalSource == PrincipalSource::automation) return true;
    if (message.principalSource == PrincipalSource::channel) {
        if (!message.channelScope.empty() && channelConnectors.messageAuthorized(message.id, message.bot)) return true;
    } else if (permissions.allows(conversationMessages.actor(message), Action::bot_talk, message.bot))
        return true;
    if (const auto attempt = modelCalls.takeReservedConversationCall(message.id)) modelCalls.releaseModelCall(attempt);
    if (message.principalSource == PrincipalSource::channel)
        finishTurn(message, "This channel connection is no longer authorized.", nullptr, ConversationReplyRoute::channel_access);
    else
        finishTurn(message, "You no longer have permission to message this Bot.", nullptr, ConversationReplyRoute::access);
    return false;
}

void TurnRunner::runTurn(Id id, Model& model, T3& t3, const SoulLoader& soul, const std::function<Seconds()>& clock,
                         const BotTools& settings, GitHost* gitHost, const ApplyBotChangeWithModelCatalog& applyBotChange,
                         const std::function<Json()>& modelCatalog, const ReconcileBotCreation& reconcileBotCreation,
                         const IntakeResolver& intake, const PeerResolver& peers, std::stop_token shutdown, bool requireT3Connection) {
    Message message;
    {
        std::lock_guard lock(database.mutex);
        Transaction transaction(database.db);
        if (shutdown.stop_requested() || !conversationTurns.isNextTurn(id) ||
            database.query("SELECT 1 FROM conversation_retries WHERE message_id=? AND retry_at>?", {id, clock()}).next())
            return;
        message = conversationMessages.load(id);
        transaction.commit();
    }
    const auto refreshSetup = [&] {
        if (message.principalSource != PrincipalSource::web && message.principalSource != PrincipalSource::trusted) return;
        if (const auto live = botSetup.liveIntake(intake, message.bot, message.text)) {
            message.routing["environmentId"] = live->environmentId;
            message.routing["projectId"] = live->projectId;
            message.routing["config"] = live->config;
        }
    };
    const bool notification = message.principalSource == PrincipalSource::gitWebhook;
    const bool channel = !message.channelScope.empty();
    // A channel message from someone who manages the Bot gets the Bot-wide tools that work in a channel thread.
    const bool manages = !notification && message.principalSource != PrincipalSource::automation && (!channel || [&] {
        std::lock_guard lock(database.mutex);
        return permissions.allows(conversationMessages.actor(message), Action::bot_settings, message.bot);
    }());
    const bool web = manages && !channel;
    auto tools = notification ? std::vector<std::string>{"reply", "read_tool_result"} : turnTools;
    if (gitHost && notification) {
        appendGitNotificationTools(tools);
    } else if (gitHost && web) {
        if (message.botOrigin)
            appendReadOnlyGitTools(tools);
        else
            tools.insert(tools.end(), gitTools().begin(), gitTools().end());
    }
    if (web) tools.emplace_back("message_bot");
    if (manages) {
        tools.insert(tools.end(), webTools.begin(), webTools.end());
        if (channel) std::erase_if(tools, [](const auto& tool) { return tool == "compact_conversation" || tool == "expand_context"; });
    }
    if (web) tools.insert(tools.end(), botToolNames().begin(), botToolNames().end());
    const bool person = message.principalSource == PrincipalSource::web || message.principalSource == PrincipalSource::trusted;
    if (botSetup && person) tools.emplace_back(botSetupTool);
    if (botSetup.changeInstallation && web && person && [&] {
            std::lock_guard lock(database.mutex);
            return permissions.allows(conversationMessages.actor(message), Action::rules_manage, "installation");
        }())
        tools.emplace_back(installationSettingsTool);
    if (!message.channelScope.empty()) tools.insert(tools.end(), channelTools.begin(), channelTools.end());
    // One list per conversation surface, so the tools sent stay the same from turn to turn.
    // Each tool checks at execution whether it applies to this turn.
    if (notification)
        tools.insert(tools.end(), {"no_reply", "complete_task", "fix_pull_request"});
    else {
        tools.insert(tools.end(), {"no_reply", "write_memory", "revert_memory_edit"});
        if (localMachineStorage.hasMachines()) tools.emplace_back("request_local_machine_connection");
    }
    const auto catalog = tools;
    // Messages from other Bots or Sessions cannot use the tools that act for the person.
    auto permitted = tools;
    if (message.botOrigin) std::erase_if(permitted, [&](const auto& tool) { return !allowsTurnTool(message, tool); });
    const auto available = [&] {
        auto machines = notification ? Json::array() : localMachineStorage.availableMachines(message.bot);
        std::string_view followupStatus;
        if (notification) {
            const auto followup = gitHost ? gitStorage.gitPrFollowup(message, intake) : std::nullopt;
            followupStatus = !followup                                                                      ? "unavailable"
                             : followup->status == GitStorage::GitPrFollowup::Status::attempted             ? "already_requested"
                             : gitStorage.canReceiveGitWebhook(message.bot, message.routing.at("gitEvent")) ? "available"
                                                                                                            : "unavailable";
        }
        return std::tuple{permitted, std::move(machines), followupStatus};
    };
    const bool ja = japanese(message.text);
    const auto finishError = [&](std::string text) {
        std::lock_guard lock(database.mutex);
        Transaction transaction(database.db);
        if (conversationTurns.authorizeTurn(message))
            conversationTurns.finishTurn(message, std::move(text), nullptr, ConversationReplyRoute::error);
        transaction.commit();
    };
    const auto encodeCalls = [](const std::vector<ModelCall>& calls) {
        auto saved = Json::array();
        for (const auto& call : calls) {
            Json entry{{"tool", call.tool}, {"args", call.args}};
            if (!call.reason.empty()) entry["reason"] = call.reason;
            if (!call.rejection.empty()) entry["rejection"] = call.rejection;
            saved.push_back(std::move(entry));
        }
        return saved;
    };
    const auto splitCalls = [](const std::vector<ModelCall>& calls) {
        std::vector<std::vector<ModelCall>> steps;
        const bool setupDeliversItsReply = calls.size() == 2 && calls[0].tool == botSetupTool && calls[1].tool == "reply";
        if (setupDeliversItsReply) return std::vector<std::vector<ModelCall>>{calls};
        for (const auto& indexes : tool_batch::planSteps(calls)) {
            auto& step = steps.emplace_back();
            for (const auto index : indexes) step.push_back(calls[index]);
        }
        return steps;
    };
    const auto persistModelCheckpoint = [&] {
        std::lock_guard lock(database.mutex);
        const auto entry = conversationCheckpoints.find(id);
        if (entry == conversationCheckpoints.end()) return true;
        const auto& checkpoint = entry->second;
        bool effortFallback = false;
        Json rejected;
        Transaction transaction(database.db);
        const auto* completedCalls = std::get_if<std::vector<ModelCall>>(&checkpoint.outcome);
        const bool ownsTurnQueue = conversationTurns.isNextTurn(id);
        if (!ownsTurnQueue && !completedCalls) return false;
        if (!checkpoint.usage.empty())
            database.exec("UPDATE model_attempts SET usage=? WHERE id=?", {checkpoint.usage, checkpoint.attempt});
        bool hasDecision = false;
        if (!ownsTurnQueue || conversationTurns.authorizeTurn(message)) {
            if (completedCalls) {
                const auto steps = splitCalls(*completedCalls);
                database.exec("UPDATE conversation_steps SET decision=? WHERE message_id=? AND step=? AND result IS NULL",
                              {encodeCalls(steps.front()), id, checkpoint.step});
                if (sqlite3_changes(database.db))
                    for (std::size_t later = 1; later < steps.size(); ++later)
                        database.exec("INSERT INTO conversation_steps(message_id,step,decision) VALUES(?,?,?)"
                                      " ON CONFLICT(message_id,step) DO NOTHING",
                                      {id, checkpoint.step + static_cast<int>(later), encodeCalls(steps[later])});
                database.exec("DELETE FROM conversation_retries WHERE message_id=?", {id});
                hasDecision = true;
            } else {
                const auto& error = std::get<ConversationModelFailure>(checkpoint.outcome);
                Id repair = 0;
                if (checkpoint.attempt && !error.retryFrom && repairableModelOutput(error.code) &&
                    !database.query("SELECT 1 FROM conversation_model_failures WHERE message_id=? AND repair_attempt_id IS NOT NULL", {id})
                         .next()) {
                    repair = modelCalls.recordAttempt(modelCalls.messageModelScope(id), "conversation_turn", id);
                    database.exec("UPDATE conversation_turns SET reserved_attempt=? WHERE message_id=?", {repair, id});
                    database.exec("DELETE FROM conversation_retries WHERE message_id=?", {id});
                }
                // An effort the model rejects falls back to the model default once, and the person can undo the change.
                effortFallback = error.code == ModelErrorCode::unsupported_reasoning_effort && botSetup &&
                                 !message.routing.at("config").value("reasoningEffort", "").empty() &&
                                 !database
                                      .query("SELECT 1 FROM conversation_model_failures WHERE message_id=? AND reason=?",
                                             {id, modelFailureReason(error.code)})
                                      .next();
                if (checkpoint.attempt)
                    database.exec(
                        "INSERT INTO conversation_model_failures(attempt_id,message_id,step,reason,repair_attempt_id)"
                        " VALUES(?,?,?,?,?)",
                        {checkpoint.attempt, id, checkpoint.step, modelFailureReason(error.code), repair ? Json(repair) : Json(nullptr)});
                if (!repair) {
                    if (error.retryFrom)
                        conversationTurns.deferConversation(id, *error.retryFrom);
                    else if (effortFallback) {
                        rejected = message.routing.at("config");
                        database.exec("UPDATE messages SET routing=json_remove(routing,'$.config.reasoningEffort') WHERE id=?", {id});
                        message.routing["config"].erase("reasoningEffort");
                        conversationTurns.deferConversation(id, clock());
                    } else
                        conversationTurns.finishTurn(message, modelFailureReply(error.code, ja), nullptr, ConversationReplyRoute::error);
                }
            }
        }
        transaction.commit();
        conversationCheckpoints.erase(entry);
        // Clear the Bot's effort only while it still has the model and effort that were rejected.
        const auto live = effortFallback ? botSetup.liveIntake(intake, message.bot, message.text) : std::nullopt;
        if (live && live->config.value("model", "") == rejected.value("model", "") &&
            live->config.value("reasoningEffort", "") == rejected.value("reasoningEffort", "")) {
            try {
                botSetup.apply(message.bot, "effort-default:" + std::to_string(id), {{"reasoningEffort", ""}}, Json::array(), clock(), 0,
                               id);
            } catch (const std::exception&) {
            }
        }
        return hasDecision;
    };
    if (!persistModelCheckpoint()) return;
    ToolHistoryCache history;
    for (int step = 1; !shutdown.stop_requested(); ++step) {
        refreshSetup();
        if (!message.channelScope.empty()) channelStorage.deliverChannels(shutdown);
        std::vector<ModelCall> calls;
        std::string effectType;
        {
            std::lock_guard lock(database.mutex);
            Transaction transaction(database.db);
            if (!conversationTurns.authorizeTurn(message)) {
                transaction.commit();
                return;
            }
            auto row = database.query("SELECT decision,result,json_type(effect) FROM conversation_steps WHERE message_id=? AND step=?",
                                      {id, step});
            if (row.next()) {
                if (!row.string(1).empty()) continue;
                effectType = row.string(2);
                if (!row.string(0).empty()) {
                    const auto [offered, machines, followupStatus] = available();
                    bool rejectionChanged = false;
                    for (const auto& saved : row.json(0)) {
                        Decision call{saved.at("tool"), saved.at("args"), field(saved, "reason")};
                        if (auto rejection = saved.value("rejection", std::string{}); !rejection.empty())
                            calls.push_back({std::move(call), std::move(rejection)});
                        else {
                            auto checked = modelCalls.checkModelCall(message.bot, std::move(call), offered, notification);
                            rejectionChanged |= !checked.rejection.empty();
                            calls.push_back(std::move(checked));
                        }
                    }
                    if (rejectionChanged)
                        database.exec("UPDATE conversation_steps SET decision=? WHERE message_id=? AND step=? AND result IS NULL",
                                      {encodeCalls(calls), id, step});
                }
            }
            transaction.commit();
        }
        if (calls.empty()) {
            const auto now = clock();
            BotNotes botNotes;
            try {
                if (!notification) botNotes = memoryStorage.loadNotes(message.bot, soul, now);
            } catch (const StorageError&) {
                throw;
            } catch (const std::exception& error) {
                const auto diagnostic =
                    Json::parse(Json(error.what()).dump(-1, ' ', false, Json::error_handler_t::replace)).get<std::string>();
                finishError(ja ? "このBotのノートを読み込めませんでした (" + diagnostic + ")。ファイルを確認してください。"
                               : "I couldn’t read this Bot’s notes (" + diagnostic + "). Check its Role and memory.");
                return;
            }
            const auto linkedDestinations = taskRouting.discoverTaskDestinations(t3, message, true);
            ModelInput input;
            {
                std::lock_guard lock(database.mutex);
                Transaction transaction(database.db);
                if (shutdown.stop_requested()) return;
                if (!conversationTurns.authorizeTurn(message)) {
                    transaction.commit();
                    return;
                }
                auto repair = database.query(R"SQL(
SELECT f.repair_attempt_id, t.reserved_attempt IS f.repair_attempt_id, f.reason,
       EXISTS (SELECT 1 FROM conversation_retries r WHERE r.message_id=f.message_id)
FROM conversation_model_failures f JOIN conversation_turns t USING(message_id)
WHERE f.message_id=? AND f.step=? AND f.repair_attempt_id IS NOT NULL
)SQL",
                                             {id, step});
                std::string feedback;
                if (repair.next()) {
                    if (!repair.number(1) && !repair.number(3)) {
                        // A previous worker claimed the repair, but no result survived.
                        database.exec("INSERT INTO conversation_model_failures(attempt_id,message_id,step,reason) VALUES(?,?,?,?)",
                                      {repair.number(0), id, step, "repair_interrupted"});
                        conversationTurns.finishTurn(message, modelFailureReply(ModelErrorCode::inference_failed, ja), nullptr,
                                                     ConversationReplyRoute::error);
                        transaction.commit();
                        return;
                    }
                    feedback = "The previous model response was rejected before executing any of its tools. "
                               "Reason: " +
                               repair.string(2) +
                               ". Return offered tools with valid arguments. "
                               "Reply only after you have seen the results it describes.";
                }
                auto [offered, machines, followupStatus] = available();
                std::string learningRunId;
                if (const auto woken = conversationTurns.wakeTask(message); woken && memoryStorage.canLearnFrom(*woken))
                    if (const auto source = taskRecords.latestReport(woken->id); source && conversation_storage::hasText(source->text))
                        learningRunId = source->resultRunId;
                std::vector<ModelImage> images;
                auto context = turnInput(message, step, now, std::move(machines), images, linkedDestinations, history);
                if (!followupStatus.empty()) context["event"]["gitFollowupStatus"] = followupStatus;
                if (peers) {
                    auto bots = Json::array();
                    const auto actor = conversationMessages.actor(message);
                    for (const auto& peer : peers(message.bot)) {
                        if (!permissions.allows(actor, Action::bot_decide, peer.intake.botId)) continue;
                        Json bot{{"botId", peer.intake.botId}, {"name", peer.name}};
                        if (!peer.role.empty()) bot["role"] = peer.role;
                        bots.push_back(std::move(bot));
                    }
                    if (!bots.empty()) context["task"]["bots"] = std::move(bots);
                }
                if (!notification && memoryStorage.canEditFrom(message)) context["event"]["memoryVersion"] = botNotes.memoryVersion;
                if (!learningRunId.empty() && context["event"].contains("task")) context["event"]["task"]["resultRunId"] = learningRunId;
                std::vector<std::string> unavailable;
                for (const auto& tool : catalog)
                    if (std::ranges::find(offered, tool) == offered.end()) unavailable.push_back(tool);
                std::ranges::sort(unavailable);
                if (!unavailable.empty()) context["event"]["unavailableTools"] = unavailable;
                input = {.task = context.at("task"),
                         .event = context.at("event"),
                         .history = context.at("history"),
                         .notes = std::move(botNotes),
                         .tools = std::move(offered),
                         .feedback = std::move(feedback),
                         .config = message.routing.at("config"),
                         .images = std::move(images),
                         .learningRunId = learningRunId,
                         .cacheScope = Json::array({"conversation", message.bot, message.channelScope}).dump(),
                         .gitReadOnly = message.botOrigin,
                         .catalog = catalog};
                transaction.commit();
            }
            ConversationModelCheckpoint checkpoint{0, step, Json::object(), ConversationModelFailure{{}, ModelErrorCode::inference_failed}};
            try {
                sessionReadStorage.authorizeSessionHistory(message, input.event.at("turn"), t3);
                conversationTools.authorizeBotToolHistory(message.bot, id, input);
                {
                    std::lock_guard lock(database.mutex);
                    Transaction transaction(database.db);
                    if (shutdown.stop_requested()) return;
                    if (!conversationTurns.authorizeTurn(message)) {
                        transaction.commit();
                        return;
                    }
                    auto& attempt = checkpoint.attempt;
                    attempt = modelCalls.takeReservedConversationCall(id);
                    if (!attempt) attempt = modelCalls.recordAttempt(modelCalls.messageModelScope(id), "conversation_turn", id);
                    database.exec("INSERT INTO conversation_steps(message_id,step,attempt_id) VALUES(?,?,?)"
                                  " ON CONFLICT(message_id,step) DO UPDATE SET attempt_id=excluded.attempt_id",
                                  {id, step, attempt});
                    transaction.commit();
                }
                auto response = modelCalls.callModel(message.bot, model, std::move(input), &history);
                checkpoint.usage = std::move(response.usage);
                calls = std::move(response.calls);
                if (calls.empty() || calls.size() > maxToolCalls)
                    throw ModelError("Invalid Flock call count", ModelErrorCode::invalid_tool_count);
                checkpoint.outcome = calls;
            } catch (const ModelError& error) {
                if (!error.usage.empty()) checkpoint.usage = error.usage;
                checkpoint.outcome = ConversationModelFailure{error.transient ? std::optional<Seconds>{clock()} : std::nullopt, error.code};
            } catch (const StorageError&) {
                throw;
            } catch (const std::exception&) {
            }
            {
                std::lock_guard lock(database.mutex);
                conversationCheckpoints.insert_or_assign(id, std::move(checkpoint));
            }
            if (!persistModelCheckpoint()) return;
            calls = std::move(splitCalls(calls).front());
        }

        if (shutdown.stop_requested()) return;
        const auto outcome = executeConversationStep(message, step, calls, effectType, settings,
                                                     {.t3 = t3,
                                                      .clock = clock,
                                                      .gitHost = gitHost,
                                                      .applyBotChange = applyBotChange,
                                                      .modelCatalog = modelCatalog,
                                                      .reconcileBotCreation = reconcileBotCreation,
                                                      .intake = intake,
                                                      .peers = peers,
                                                      .shutdown = shutdown,
                                                      .soul = &soul,
                                                      .requireT3Connection = requireT3Connection});
        if (outcome != CallOutcome::advance) return;
    }
}
}
