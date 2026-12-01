#include "conversation_call.hpp"
#include "session_send_receipts.hpp"
#include "turn_results.hpp"
#include "session_participation_records.hpp"
#include "conversation_messages.hpp"
#include "flock/t3_session.hpp"
#include "flock/decision_errors.hpp"
#include "session_read_storage.hpp"
#include "session_participation_storage.hpp"
#include "session_message_storage.hpp"
#include "attachment_storage.hpp"
#include "policy_approvals.hpp"
#include "git_storage.hpp"
#include "conversation_tools.hpp"
#include "conversation_turns.hpp"
#include "bot_lifecycle_storage.hpp"
#include "task_routing.hpp"
#include "task_records.hpp"
#include "task_sends.hpp"
#include "secret_storage.hpp"
#include "journal_storage.hpp"
#include "session_dispatch_lock.hpp"
#include "journal_conversation.hpp"
#include "flock/limits.hpp"
#include "conversation_storage.hpp"
#include "flock/commit_check.hpp"
#include "record_decode.hpp"
#include "task_records.hpp"
#include "task_sends.hpp"
#include "flock/types.hpp"
#include "flock/json.hpp"
#include "flock/t3.hpp"
#include "flock/t3_command.hpp"
#include "flock/decision.hpp"
#include "flock/command.hpp"
#include "flock/task.hpp"
#include "flock/run_ref.hpp"
#include "flock/session_ref.hpp"
#include "t3_credentials.hpp"
#include "database.hpp"
#include "flock/secrets.hpp"
#include "run_ref_storage.hpp"
#include "flock/policy.hpp"
#include "task_interaction_storage.hpp"
#include "workspace_internal.hpp"
#include "flock/session_settings.hpp"
#include "t3_connected_environments.hpp"
#include <sqlite3.h>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace flockv0 {
using conversation_storage::identifier;
using conversation_storage::text;
using conversation_storage::ToolError;

namespace {
// A target without a thread is a new Session: T3 names its thread, and its first Run starts at once.
SessionSendOutcome sessionSendOutcome(const SessionTarget& target, Delivery delivery) {
    using enum SessionSendOutcome::Status;
    const bool launched = target.threadId.empty() && !delivery.run.threadId.empty();
    if (delivery.kind == Delivery::Kind::Accepted && (launched || delivery.run.threadId == target.threadId) && !delivery.run.runId.empty()) {
        if (delivery.delivery == "started" || (launched && delivery.delivery != "queued")) return {Started, std::move(delivery.run), {}};
        if (delivery.delivery == "queued") return {Queued, std::move(delivery.run), {}};
    }
    const auto status = delivery.definitelyUnsent ? Unsent : delivery.kind == Delivery::Kind::NotAccepted ? NotAccepted : Unknown;
    return {status, {}, std::move(delivery.detail)};
}
}

bool SessionSendReceipts::recordRun(Id message, const SessionSendReceipt& receipt, std::optional<Seconds> interruptAt) {
    const auto& target = receipt.target;
    const auto& outcome = receipt.outcome;
    using enum SessionSendOutcome::Status;
    if (outcome.status != Started && outcome.status != Queued) return false;
    database.exec(R"SQL(
INSERT INTO session_participations(bot_id,environment_id,thread_id,person_id,state)
SELECT ?,?,?,person_id,'active' FROM t3_connector WHERE singleton=1
ON CONFLICT(bot_id,environment_id,thread_id) DO NOTHING
)SQL",
                  {receipt.bot, target.environmentId, target.threadId});
    if (receipt.launched)
        database.exec("INSERT OR IGNORE INTO session_launches(bot_id,environment_id,thread_id,gateway_environment_id,message_id) "
                      "VALUES(?,?,?,?,?)",
                      {receipt.bot, target.environmentId, target.threadId, target.gatewayEnvironmentId, message});
    database.exec("INSERT OR IGNORE INTO session_message_waits(message_id,bot,environment,thread,run,title,notified,gateway_environment,"
                  "delivery,link,interrupt_at,wake_on_end,launched) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
                  {message, receipt.bot, target.environmentId, target.threadId, outcome.run.runId, receipt.title,
                   interruptAt || !receipt.notify || sessionParticipations.stopped(receipt.bot, target, message) ? 1 : 0,
                   target.gatewayEnvironmentId, outcome.status == Queued ? "queued" : "started",
                   secretStorage.redactor(receipt.bot).text(outcome.run.link), interruptAt ? Json(*interruptAt) : Json(nullptr),
                   receipt.wakeOnEnd ? 1 : 0, receipt.launched ? 1 : 0});
    return true;
}

void SessionSendReceipts::saveResult(std::string_view bot, Id message, int step, Json result) {
    const auto results = Json::array({secretStorage.redactor(bot).record(std::move(result))});
    database.exec(R"SQL(
UPDATE conversation_steps SET result=?,effect=NULL WHERE message_id=? AND step=? AND result IS NULL
)SQL",
                  {results, message, step});
}

void SessionSendReceipts::persist(Id message, const SessionSendReceipt& receipt, std::optional<Seconds> interruptAt) {
    const auto& target = receipt.target;
    const auto& outcome = receipt.outcome;
    using enum SessionSendOutcome::Status;
    const bool accepted = recordRun(message, receipt, interruptAt);
    const bool settled = accepted || outcome.status == Unsent || (interruptAt && outcome.status == NotAccepted);
    if (settled) {
        database.exec("DELETE FROM session_message_sends WHERE action=? AND message_id=? AND coalesce(step,-1)=?",
                      {receipt.requestId, message, receipt.step});
        if (sqlite3_changes(database.db) && receipt.step >= 0) {
            database.exec(R"SQL(
UPDATE conversation_steps SET effect=NULL WHERE message_id=? AND step=?
  AND json_extract(effect,'$.kind')='message_session'
  AND json_extract(effect,'$.sendState')='sending' AND json_extract(effect,'$.requestId')=?
)SQL",
                          {message, receipt.step, receipt.requestId});
        }
    }
    if (receipt.step < 0 || interruptAt) return;
    Json result;
    if (accepted) {
        result = {{"ok", true}, {"delivery", outcome.status == Queued ? "queued" : "started"}};
        if (receipt.hasAttachments) result["attachmentDelivery"] = "accepted_by_t3";
        if (receipt.notify) result.update({{"environmentId", target.environmentId}, {"threadId", target.threadId}});
        if (receipt.notify && !receipt.wakeOnEnd) result["wakeOnFinish"] = false;
    } else {
        result = toolFailure(outcome.detail.empty() ? "Could not confirm delivery to T3" : outcome.detail);
        if (!settled) result["delivery"] = "unknown";
        if (receipt.hasAttachments) result["attachmentDelivery"] = settled ? "unsent" : "unknown";
    }
    saveResult(receipt.bot, message, receipt.step, std::move(result));
}

void SessionParticipationStorage::stopPausedBotParticipation(std::string_view bot) {
    const auto now = policyApprovals.now();
    database.exec("UPDATE session_message_waits SET notified=1,interrupt_at=coalesce(interrupt_at,?) WHERE bot=? AND run_finished=0",
                  {now, bot});
    database.exec(R"SQL(
UPDATE session_message_sends SET interrupt_at=? WHERE interrupt_at IS NULL
AND message_id IN (SELECT id FROM messages WHERE bot_id=?)
)SQL",
                  {now, bot});
}

void SessionMessageStorage::reconcilePausedSessionSends(T3& t3, std::stop_token shutdown) {
    struct Pending {
        Id message;
        Command command;
        TaskSendRecord task;
        bool stopping, wakeOnEnd;
    };
    std::vector<Pending> pending;
    {
        std::lock_guard lock(database.mutex);
        auto rows = database.query(R"SQL(
SELECT s.message_id,m.bot_id,s.environment,s.thread,s.gateway_environment,s.action,s.instruction,
       coalesce(json_array_length(step.effect,'$.attachments'),0),s.tool,s.project,coalesce(s.task_session_id,0),
       coalesce(ts.task_id,0),coalesce(s.step,-1),m.routing,coalesce(s.answer,''),s.interrupt_at IS NOT NULL,s.wake_on_end
FROM session_message_sends s JOIN messages m ON m.id=s.message_id
LEFT JOIN conversation_steps step ON step.message_id=s.message_id AND step.step=s.step
LEFT JOIN task_sessions ts ON ts.id=s.task_session_id
WHERE s.interrupt_at<=?1 OR (s.interrupt_at IS NULL AND s.retry_at<=?1) ORDER BY coalesce(s.interrupt_at,s.retry_at),s.rowid LIMIT 20
)SQL",
                                   {policyApprovals.now()});
        while (rows.next()) {
            Command command;
            command.tool = commandToolFromName(rows.string(8)).value_or(CommandTool::message_session);
            command.ownerBotId = rows.string(1);
            command.environmentId = rows.string(2);
            command.target.threadId = rows.string(3);
            command.gatewayEnvironmentId = rows.string(4);
            command.target.gatewayEnvironmentId = command.gatewayEnvironmentId;
            command.actionId = rows.string(5);
            command.instruction = rows.string(6);
            command.attachmentCount = rows.number(7);
            command.projectId = rows.string(9);
            command.config = rows.json(13).value("config", Json::object());
            // T3 lists a child launched from a Session only with its origin, so reconciliation needs it to find the Run.
            if (const auto routing = rows.json(13); command.tool == CommandTool::delegate && routing.contains("sessionOrigin"))
                command.sessionOrigin = decodeSessionOrigin(routing.at("sessionOrigin"),
                                                            {"messages", std::to_string(rows.number(0)), "routing.sessionOrigin"});
            if (const auto answer = rows.string(14); !answer.empty()) {
                const auto saved = Json::parse(answer);
                command.target.runId = saved.value("runId", "");
                command.target.link = saved.value("link", "");
                command.questionId = saved.value("questionId", "");
                command.answers = saved.value("answers", Json::object());
            }
            TaskSendRecord task{command.actionId, command.ownerBotId, rows.number(0), rows.number(11), rows.number(10),
                                static_cast<int>(rows.number(12)), command.attachmentCount > 0};
            pending.push_back({rows.number(0), std::move(command), std::move(task), rows.number(15) != 0, rows.number(16) != 0});
        }
    }
    for (const auto& [message, command, task, stopping, wakeOnEnd] : pending) {
        if (shutdown.stop_requested()) return;
        Delivery delivery;
        try {
            delivery = t3.reconcile(command);
        } catch (const std::exception&) {
        }
        std::lock_guard lock(database.mutex);
        Transaction transaction(database.db);
        const auto now = policyApprovals.now();
        if (!database.query(stopping ? "SELECT 1 FROM session_message_sends WHERE action=?1 AND message_id=?2 AND interrupt_at<=?3"
                                     : "SELECT 1 FROM session_message_sends WHERE action=?1 AND message_id=?2 AND interrupt_at IS NULL "
                                       "AND retry_at<=?3",
                            {command.actionId, message, now})
                 .next()) {
            transaction.commit();
            continue;
        }
        database.exec(stopping ? "UPDATE session_message_sends SET interrupt_at=? WHERE action=?"
                               : "UPDATE session_message_sends SET retry_at=? WHERE action=?",
                      {now + 5, command.actionId});
        if (task.sessionId) {
            // An open task's recovered Run is watched; a stopped one is interrupted.
            taskSends.settle(task, command, std::move(delivery), stopping ? std::optional<Seconds>(now) : std::nullopt);
            transaction.commit();
            continue;
        }
        auto row = database.query("SELECT coalesce(step,-1) FROM session_message_sends WHERE action=?", {command.actionId});
        row.next();
        SessionTarget target{command.environmentId, command.target.threadId, command.gatewayEnvironmentId};
        auto outcome = sessionSendOutcome(target, std::move(delivery));
        if (target.threadId.empty()) target.threadId = outcome.run.threadId;
        // A recovered launch is the Bot's new Session and is watched; any other uncertain send that is stopping is interrupted.
        const bool launch = command.tool == CommandTool::delegate;
        SessionSendReceipt receipt{command.ownerBotId, target, {}, std::move(outcome), static_cast<int>(row.number(0)), command.actionId,
                                   launch};
        receipt.launched = launch;
        receipt.wakeOnEnd = wakeOnEnd;
        receipts.persist(message, receipt, launch && !stopping ? std::nullopt : std::optional<Seconds>(now));
        transaction.commit();
    }
}

void SessionParticipationStorage::interruptPausedSessionRuns(T3& t3, std::stop_token shutdown) {
    sessionMessageStorage.reconcilePausedSessionSends(t3, shutdown);
    struct Pending {
        Id key;
        std::string environment;
        RunRef run;
    };
    std::vector<Pending> pending;
    {
        std::lock_guard lock(database.mutex);
        auto rows = database.query("SELECT rowid,environment,thread,run,gateway_environment FROM session_message_waits "
                                   "WHERE interrupt_at<=? ORDER BY interrupt_at,rowid",
                                   {policyApprovals.now()});
        while (rows.next()) pending.push_back({rows.number(0), rows.string(1), {rows.string(2), rows.string(3), {}, rows.string(4)}});
    }
    for (const auto& item : pending) {
        if (shutdown.stop_requested()) return;
        auto outcome = InterruptOutcome::NoActiveRun;
        try {
            outcome = t3.interruptSessionMessage(item.environment, item.run);
        } catch (const std::exception&) {
        }
        const bool missing = outcome == InterruptOutcome::TargetGone;
        const bool finished = outcome == InterruptOutcome::AlreadyTerminal || missing;
        std::lock_guard lock(database.mutex);
        database.exec(R"SQL(
UPDATE session_message_waits
SET interrupt_at=?,run_finished=?,session_missing=max(session_missing,?)
WHERE rowid=? AND interrupt_at IS NOT NULL AND environment=? AND gateway_environment=? AND thread=? AND run=?
)SQL",
                      {finished ? Json(nullptr) : Json(policyApprovals.now() + 5), finished ? 1 : 0, missing ? 1 : 0, item.key,
                       item.environment, item.run.gatewayEnvironmentId, item.run.threadId, item.run.runId});
    }
}

struct SessionMessageStorage::SessionSend {
    SessionSend(const conversation::Message& message, int step, const Decision& decision, std::string_view key,
                const ConversationCallContext& ctx)
        : message(message), step(step), decision(decision), key(key), ctx(ctx) {}

    const conversation::Message& message;
    int step;
    const Decision& decision;
    std::string_view key;
    const ConversationCallContext& ctx;
    Command command;
    SessionTarget target;
    Resource resource{Action::t3_send, {}};
    std::optional<GitStorage::GitPrFollowup> followup;
    bool wakeOnEnd = true;
    std::vector<TaskAttachmentRef> attachmentRefs;
    std::string title, error;
    TaskDestinations linked;

    bool fixesPullRequest() const { return decision.tool == "fix_pull_request"; }
    // start_session launches a new Session, whose thread T3 names when it accepts the launch.
    bool starts() const { return decision.tool == "start_session"; }
    bool namesSession() const { return !fixesPullRequest() && !starts(); }
    std::optional<GitStorage::GitPrFollowup> availableFollowup(GitStorage& gitStorage) const {
        auto current = gitStorage.gitPrFollowup(message, ctx.intake);
        if (!current || current->operation != followup->operation || current->session != target ||
            current->status != GitStorage::GitPrFollowup::Status::available)
            return std::nullopt;
        return current;
    }
};

namespace {
constexpr auto participationStopped = "This Bot's participation in the Session has stopped";
constexpr auto sessionUnavailable = "This Session is unavailable through your T3 connection";
constexpr auto followupUnavailable = "Automatic follow-up is unavailable for this pull request";
}

void SessionMessageStorage::saveSessionSendStep(const SessionSend& send, Json result) {
    turnResults.save(send.message.id, send.step, Json::array({secretStorage.redactor(send.message.bot).record(std::move(result))}));
}

void SessionMessageStorage::addressSessionSend(SessionSend& send) {
    const auto& message = send.message;
    const auto& decision = send.decision;
    auto& command = send.command;
    if (send.fixesPullRequest()) {
        if (message.principalSource != conversation::PrincipalSource::gitWebhook || !send.ctx.gitHost ||
            !gitStorage.canReceiveGitWebhook(message.bot, message.routing.at("gitEvent")))
            throw ToolError(followupUnavailable);
        send.followup = gitStorage.gitPrFollowup(message, send.ctx.intake);
        if (!send.followup || send.followup->status != GitStorage::GitPrFollowup::Status::available) throw ToolError(followupUnavailable);
        command.environmentId = send.followup->session.environmentId;
        command.gatewayEnvironmentId = send.followup->session.gatewayEnvironmentId;
        command.target.threadId = send.followup->session.threadId;
        command.target.gatewayEnvironmentId = send.followup->session.gatewayEnvironmentId;
        command.instruction = gitStorage.gitPrFollowupInstruction(message, *send.followup, decision);
    } else if (send.starts()) {
        const auto& args = decision.args;
        for (const auto* unsupported : {"environments", "sessionRef", "threadId"})
            if (args.contains(unsupported)) throw ToolError("start_session starts one new Session; use message_session for an existing one");
        auto [targets, commit] = taskRouting.startDestinations(message, args, nullptr, send.linked);
        if (targets.size() != 1 || !targets.front().threadId.empty()) throw ToolError("Choose one environment for the new Session");
        const auto& route = targets.front().route;
        command.environmentId = route.environmentId;
        command.projectId = route.projectId;
        if (route.gatewayEnvironmentId != route.environmentId) command.gatewayEnvironmentId = route.gatewayEnvironmentId;
        command.target.gatewayEnvironmentId = command.gatewayEnvironmentId;
        command.config = message.routing.at("config");
        if (const auto chosen = args.find("workspace"); chosen != args.end())
            command.config["session"]["workspaceStrategy"] = normalizeSessionSettings({{"workspaceStrategy", *chosen}}).at("workspaceStrategy");
        if (const auto selected = args.find("sessionModel"); selected != args.end()) {
            const auto session = normalizeSessionSettings(*selected);
            command.config["session"]["model"] = session.at("model");
            command.config["session"]["providerInstanceId"] = session.at("providerInstanceId");
        }
        // A Session that started this turn keeps its origin, so the new Session cannot act beyond what it allowed.
        if (const auto origin = message.routing.find("sessionOrigin"); origin != message.routing.end()) {
            command.sessionOrigin = decodeSessionOrigin(*origin, {"messages", std::to_string(message.id), "routing.sessionOrigin"});
            command.sessionOrigin->title = secretStorage.redactor(message.bot).text(command.sessionOrigin->title);
        }
        command.instruction = conversation_storage::text(args, "text", limits::messages::maxBodyBytes, true);
        send.attachmentRefs = attachments.selectForTask(message, args);
        if (const auto wake = args.find("wakeOnFinish"); wake != args.end()) {
            if (!wake->is_boolean()) throw ToolError("wakeOnFinish must be true or false");
            send.wakeOnEnd = wake->get<bool>();
        }
    } else {
        command.environmentId = conversation_storage::text(decision.args, "environmentId", 256, true);
        command.target.threadId = conversation_storage::text(decision.args, "threadId", 256, true);
        // A Session the Bot launched through a linked gateway is reached through that gateway again.
        if (auto launch = database.query("SELECT gateway_environment_id FROM session_launches WHERE bot_id=? AND environment_id=? AND thread_id=?",
                                         {message.bot, command.environmentId, command.target.threadId});
            launch.next()) {
            command.gatewayEnvironmentId = launch.string(0);
            command.target.gatewayEnvironmentId = command.gatewayEnvironmentId;
        }
        command.instruction = conversation_storage::text(decision.args, "text", limits::messages::maxBodyBytes, true);
        if (const auto wake = decision.args.find("wakeOnFinish"); wake != decision.args.end()) {
            if (!wake->is_boolean()) throw ToolError("wakeOnFinish must be true or false");
            send.wakeOnEnd = wake->get<bool>();
        }
    }
    if (!send.starts()) {
        const auto name = message.routing.at("config").value("botDisplayName", message.bot);
        command.instruction = name + ": " + command.instruction;
    }
    command.instruction = secretStorage.redactor(message.bot).text(command.instruction);
    if (decision.tool == "message_session" &&
        (decision.args.contains("taskId") || decision.args.contains("generation") || decision.args.contains("runId")))
        throw ToolError("Use the Session identifiers");
    send.target = {command.environmentId, command.target.threadId, command.gatewayEnvironmentId};
    send.resource = send.starts() ? Resource{Action::environment_launch, command.environmentId}
                                  : Resource{Action::t3_send, Resource::sessionRead(send.target.environmentId, send.target.threadId).target};
    if (!send.starts() && sessionParticipations.stopped(message.bot, send.target, message.id)) throw ToolError(participationStopped);
    if (permissions.forbidden(message.bot, send.resource.action, send.resource.target))
        throw ToolError(std::string(approvalError(ApprovalGate::denied)));
    if (send.namesSession() && !sessionReadStorage.connectedSessionAccess(message, send.target)) throw ToolError(sessionUnavailable);
}

std::optional<CallOutcome> SessionMessageStorage::prepareSessionSend(SessionSend& send) {
    using enum CallOutcome;
    const auto& message = send.message;
    const auto id = message.id;
    std::lock_guard lock(database.mutex);
    Transaction transaction(database.db);
    if (!conversationTurns.authorizeTurn(message)) {
        transaction.commit();
        return stop;
    }
    auto row = database.query("SELECT effect FROM conversation_steps WHERE message_id=? AND step=? AND result IS NULL", {id, send.step});
    if (!row.next()) return stop;
    if (!row.string(0).empty()) {
        // A launch interrupted by a restart may have reached T3: Flock asks T3 until it knows, then watches its Run.
        database.exec("UPDATE session_message_sends SET retry_at=? WHERE action=? AND tool='delegate' AND interrupt_at IS NULL "
                      "AND retry_at IS NULL",
                      {policyApprovals.now(), field(row.json(0), "requestId")});
        receipts.saveResult(message.bot, id, send.step,
                            {{"ok", false},
                             {"delivery", "unknown"},
                             {"error", "Flock restarted while sending this. Check the Session before sending again."},
                             {"attachments", row.json(0).value("attachments", Json::array())}});
        transaction.commit();
        return advance;
    }
    try {
        addressSessionSend(send);
    } catch (const ToolError& failure) {
        saveSessionSendStep(send, toolFailure(failure.what()));
        transaction.commit();
        return advance;
    } catch (const Conflict& failure) {
        // Invalid launch settings, such as a worktree without baseRef, go back to the Bot to correct.
        saveSessionSendStep(send, toolFailure(failure.what()));
        transaction.commit();
        return advance;
    }
    transaction.commit();
    return std::nullopt;
}

void SessionMessageStorage::probeSessionSendTarget(SessionSend& send) {
    const auto& target = send.target;
    try {
        send.command.authGeneration = send.ctx.t3.authGeneration(
            target.gatewayEnvironmentId.empty() ? target.environmentId : target.gatewayEnvironmentId, send.command.config);
        if (send.namesSession()) {
            if (const auto metadata = send.ctx.t3.sessionMetadata(target, false))
                send.title = metadata->title;
            else
                send.error = sessionUnavailable;
        }
    } catch (const std::exception&) {
        send.error = "Could not verify access to this T3 Session";
    }
}

std::optional<CallOutcome> SessionMessageStorage::approveSessionSend(SessionSend& send) {
    using enum CallOutcome;
    const auto& message = send.message;
    const auto& decision = send.decision;
    const auto& target = send.target;
    const auto id = message.id;
    std::lock_guard lock(database.mutex);
    Transaction transaction(database.db);
    if (send.ctx.shutdown.stop_requested()) return stop;
    if (!conversationTurns.authorizeTurn(message)) {
        transaction.commit();
        return stop;
    }
    const auto fail = [&](std::string_view reason) {
        saveSessionSendStep(send, toolFailure(reason));
        transaction.commit();
        return advance;
    };
    if (!send.starts() && sessionParticipations.stopped(message.bot, target, id)) return fail(participationStopped);
    if (!send.error.empty()) return fail(send.error);
    if (send.namesSession() && !sessionReadStorage.connectedSessionAccess(message, target)) return fail(sessionUnavailable);
    if (send.starts() && send.ctx.requireT3Connection &&
        !t3EnvironmentConnected(database, target.gatewayEnvironmentId.empty() ? target.environmentId : target.gatewayEnvironmentId))
        return fail("Connect this T3 environment in Flock settings before sending work.");
    auto origin = policyApprovals.policyOrigin(message);
    auto approvalOperation = std::string(send.key);
    Json policyPayload{decision.tool, decision.args, send.command.authGeneration};
    // The approval covers the resolved project, so a changed default cannot redirect an approved launch.
    if (send.starts())
        policyPayload.push_back({{"environmentId", target.environmentId}, {"projectId", send.command.projectId},
                                 {"gatewayEnvironmentId", target.gatewayEnvironmentId}});
    if (send.fixesPullRequest()) {
        const auto current = send.availableFollowup(gitStorage);
        if (!current) return fail(followupUnavailable);
        origin = current->origin;
        policyPayload = {{"pullRequest", current->target.at("url")},
                         {"diagnosis", decision.args.at("diagnosis")},
                         {"arguments", Json::array({send.command.instruction, send.command.authGeneration, target.gatewayEnvironmentId})}};
    }
    const auto gate = policyApprovals.approveAction(origin, send.resource, approvalOperation, policyPayload, policyApprovals.now());
    if (gate != ApprovalGate::allow) {
        if (gate != ApprovalGate::waiting) saveSessionSendStep(send, toolFailure(approvalError(gate)));
        transaction.commit();
        return gate == ApprovalGate::waiting ? waiting : advance;
    }
    if (!database.query("SELECT 1 FROM conversation_steps WHERE message_id=? AND step=? AND result IS NULL AND effect IS NULL",
                        {id, send.step})
             .next())
        return stop;
    const auto read = Resource::sessionRead(target.environmentId, target.threadId);
    if (!message.channelScope.empty() || !permissions.allows(message.bot, read)) send.title.clear();
    send.title = bounded(redactT3Tokens(secretStorage.redactor(message.bot).text(send.title)), 512);
    if (!send.starts())
        database.exec(R"SQL(
INSERT INTO session_participations(bot_id,environment_id,thread_id,person_id,state)
SELECT ?,?,?,person_id,'active' FROM t3_connector WHERE singleton=1
ON CONFLICT(bot_id,environment_id,thread_id) DO NOTHING
)SQL",
                      {message.bot, target.environmentId, target.threadId});
    // The approved send is recorded in the same transaction, so a restart sees either nothing or a send in progress.
    Json effect{{"kind", "message_session"}};
    if (send.fixesPullRequest()) {
        const auto current = send.availableFollowup(gitStorage);
        if (!current) {
            saveSessionSendStep(send, toolFailure(followupUnavailable));
            transaction.commit();
            return advance;
        }
        gitStorage.recordGitPrFollowup(message, *current);
    }
    try {
        if (!send.attachmentRefs.empty())
            send.command.attachments = attachments.taskAttachments(message.bot, send.attachmentRefs, secretStorage.redactor(message.bot));
        send.command.attachmentCount = send.attachmentRefs.size();
        if (send.starts())
            send.command.instruction =
                taskSends.freshSessionPrompt(message, send.ctx, send.command, send.command.instruction, policyApprovals.now());
    } catch (const Conflict& error) {
        saveSessionSendStep(send, toolFailure(error.what()));
        transaction.commit();
        return advance;
    }
    if (!send.attachmentRefs.empty()) effect["attachments"] = attachmentRefsJson(send.attachmentRefs);
    effect["sendState"] = "sending";
    effect["requestId"] = send.command.actionId;
    database.exec("UPDATE conversation_steps SET effect=? WHERE message_id=? AND step=? AND result IS NULL", {effect, id, send.step});
    database.exec(
        R"SQL(
INSERT INTO session_message_sends(action,message_id,environment,thread,gateway_environment,instruction,step,tool,project,wake_on_end)
VALUES(?,?,?,?,?,?,?,?,?,?)
)SQL",
        {send.command.actionId, id, target.environmentId, target.threadId, target.gatewayEnvironmentId, send.command.instruction,
         send.step, commandToolName(send.command.tool), send.command.projectId, send.wakeOnEnd ? 1 : 0});
    transaction.commit();
    return std::nullopt;
}

void SessionMessageStorage::deliverSessionSend(SessionSend& send) {
    const auto& message = send.message;
    Delivery receipt;
    // A new Session stages its files before launch; Flock confirms the send still stands before T3 uses them.
    const auto authorize = [&] {
        try {
            std::lock_guard lock(database.mutex);
            if (send.ctx.shutdown.stop_requested() || botLifecycle.botPaused(message.bot)) return false;
            if (permissions.forbidden(message.bot, send.resource.action, send.resource.target)) return false;
            return database.query("SELECT 1 FROM session_message_sends WHERE action=? AND interrupt_at IS NULL", {send.command.actionId}).next();
        } catch (...) {
            return false;
        }
    };
    try {
        if (permissions.forbidden(message.bot, send.resource.action, send.resource.target))
            receipt = {Delivery::Kind::NotAccepted, {}, std::string(approvalError(ApprovalGate::denied)), true};
        else if (send.starts() && !send.command.attachments.empty())
            receipt = send.ctx.t3.send(send.command, authorize);
        else
            receipt = send.ctx.t3.send(send.command);
    } catch (const std::exception&) {
        receipt.detail = "Could not confirm delivery to T3";
    }
    auto outcome = sessionSendOutcome(send.target, std::move(receipt));
    if (send.target.threadId.empty()) send.target.threadId = outcome.run.threadId;
    // If this write fails, the retried step reports an unknown delivery and the Bot checks the Session.
    std::lock_guard lock(database.mutex);
    Transaction transaction(database.db);
    const bool uncertainLaunch = send.starts() && outcome.status == SessionSendOutcome::Status::Unknown;
    SessionSendReceipt sent{message.bot, send.target, std::move(send.title), std::move(outcome), send.step, send.command.actionId,
                            !send.fixesPullRequest(), !send.attachmentRefs.empty(), send.wakeOnEnd};
    sent.launched = send.starts();
    receipts.persist(message.id, sent);
    // T3 may have launched the Session; Flock asks again until it knows, then watches the Run.
    if (uncertainLaunch)
        database.exec("UPDATE session_message_sends SET retry_at=? WHERE action=? AND interrupt_at IS NULL",
                      {policyApprovals.now() + 5, send.command.actionId});
    transaction.commit();
}

CallOutcome SessionMessageStorage::sendSessionMessage(const conversation::Message& message, int step, const Decision& decision,
                                                      std::string_view key, const ConversationCallContext& ctx) {
    SessionSend send(message, step, decision, key, ctx);
    send.command.tool = send.starts() ? CommandTool::delegate : CommandTool::message_session;
    send.command.actionId = "flock-turn-" + actionId();
    send.command.ownerBotId = message.bot;
    if (send.starts()) {
        try {
            send.linked = taskRouting.discoverTaskDestinations(ctx.t3, message, true);
        } catch (const std::exception&) {
            // Without linked destinations the Bot can still start a Session on a directly connected environment.
        }
    }
    if (const auto settled = prepareSessionSend(send)) return *settled;
    probeSessionSendTarget(send);
    const SessionDispatchFileLock dispatch(path, SessionDispatchFileLock::Mode::shared);
    if (const auto settled = approveSessionSend(send)) return *settled;
    deliverSessionSend(send);
    return CallOutcome::advance;
}

void SessionMessageStorage::wakeSessionMessages(T3& t3, std::stop_token shutdown) {
    struct Wait {
        Id key, message;
        std::string bot;
        SessionTarget target;
        std::string run, title;
        bool wakeOnEnd, launched;
    };
    std::vector<Wait> waits;
    {
        std::lock_guard lock(database.mutex);
        auto rows = database.query("SELECT rowid,message_id,bot,environment,thread,run,title,gateway_environment,wake_on_end,launched "
                                   "FROM session_message_waits WHERE notified=0 AND task_session_id IS NULL ORDER BY rowid");
        while (rows.next())
            waits.push_back({rows.number(0),
                             rows.number(1),
                             rows.string(2),
                             {rows.string(3), rows.string(4), rows.string(7)},
                             rows.string(5),
                             rows.string(6),
                             rows.number(8) != 0,
                             rows.number(9) != 0});
    }
    for (const auto& wait : waits) {
        if (shutdown.stop_requested()) return;
        const SessionDispatchFileLock dispatch(path, SessionDispatchFileLock::Mode::shared);
        const auto authorized = [&] {
            if (botLifecycle.botPaused(wait.bot) ||
                !database.query("SELECT 1 FROM session_message_waits WHERE rowid=? AND notified=0", {wait.key}).next())
                return false;
            const auto message = conversationMessages.load(wait.message);
            // A Session the Bot launched is its own work, like a task's Run, even when no person's Session access covers it.
            const bool access =
                wait.launched ? !permissions.forbidden(wait.bot, Action::environment_launch, wait.target.environmentId) &&
                                    t3EnvironmentConnected(database, wait.target.gatewayEnvironmentId.empty() ? wait.target.environmentId
                                                                                                             : wait.target.gatewayEnvironmentId)
                              : sessionReadStorage.connectedSessionAccess(message, wait.target);
            return !sessionParticipations.stopped(wait.bot, wait.target, wait.message) &&
                   (message.principalSource != conversation::PrincipalSource::session || sessionParticipations.activeOrigin(message)) &&
                   access;
        };
        // A revoked connection settles the wait silently, including on restart.
        const auto settle = [&](bool finished = false) {
            database.exec("UPDATE session_message_waits SET notified=1,run_finished=? WHERE rowid=? AND notified=0",
                          {finished ? 1 : 0, wait.key});
        };
        {
            std::lock_guard lock(database.mutex);
            if (!authorized()) {
                settle();
                continue;
            }
        }
        const auto reason = t3.sessionMessageWake(wait.target, {wait.target.threadId, wait.run, {}, wait.target.gatewayEnvironmentId});
        if (reason.empty() || shutdown.stop_requested()) continue;
        std::lock_guard lock(database.mutex);
        Transaction transaction(database.db);
        if (!authorized()) {
            settle();
            transaction.commit();
            continue;
        }
        settle(reason == "finished" || reason == "failed");
        if (!sqlite3_changes(database.db)) continue;
        // A message sent only to share information ends without another model call unless its Run needs a person.
        if (!wait.wakeOnEnd && reason != "waiting_for_person") {
            database.exec("UPDATE session_message_waits SET wake_skipped=1 WHERE rowid=?", {wait.key});
            transaction.commit();
            continue;
        }
        const auto source = conversationMessages.load(wait.message);
        auto routing = source.routing;
        routing.erase("sessionInvitation");
        Policy policy = permissions;
        auto title = wait.title;
        if (!policy.allows(wait.bot, Resource::sessionRead(wait.target.environmentId, wait.target.threadId))) title.clear();
        if (auto origin = routing.find("sessionOrigin");
            origin != routing.end() &&
            !policy.allows(wait.bot, Resource::sessionRead(field(*origin, "environmentId"), field(*origin, "threadId"))))
            (*origin)["title"] = "";
        conversationTurns.enqueueWake(source, std::move(routing),
                                      {wait.target.environmentId, wait.target.threadId, std::move(title), reason, wait.message},
                                      "session-wake:" + std::to_string(wait.key));
        transaction.commit();
    }
    taskSends.watch(t3, shutdown);
}

}
