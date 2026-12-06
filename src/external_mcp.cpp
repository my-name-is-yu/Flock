#include "flock/bot_lifecycle.hpp"
#include "flock/digest.hpp"
#include "flock/board_inbox.hpp"
#include "flock/external_mcp.hpp"
#include "flock/bot_id.hpp"
#include "flock/policy.hpp"
#include "flock/limits.hpp"
#include "connector_credentials.hpp"
#include "store_access.hpp"
#include "flock/types.hpp"
#include "flock/intake.hpp"
#include "flock/json.hpp"
#include "flock/task.hpp"
#include "t3_credentials.hpp"
#include "database.hpp"
#include "conversation_turns.hpp"
#include "conversation_storage.hpp"
#include "flock/secrets.hpp"
#include "bot_lifecycle_storage.hpp"
#include "secret_storage.hpp"
#include "session_participation_storage.hpp"
#include "task_records.hpp"
#include <sqlite3.h>

#include <algorithm>
#include <optional>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace flockv0 {
namespace {
// Sets the result of an external request to the Bot's latest reply about it: to its messages or to a Session wake. While
// the Bot has not answered every one of those messages, the request still shows as running. `about` binds the bot, the
// source message, the answer client-ID prefix, the answer text prefix and the task.
void settleResult(Database& database, const Json& about, Json& data, const std::function<std::string(std::string_view)>& publicText) {
    constexpr auto messagesAbout = "m.bot_id=?1 AND (m.id=?2 OR (substr(m.client_message_id,1,length(?3))=?3 AND "
                                   "substr(m.text,1,length(?4))=?4) OR json_extract(m.routing,'$.sessionWake.taskId')=?5)";
    const auto pending = std::string("SELECT 1 FROM messages m JOIN conversation_turns c ON c.message_id=m.id "
                                     "WHERE c.status<>'done' AND ") + messagesAbout;
    if (database.query(pending.c_str(), about).next()) {
        if (data["status"] == "completed") data["status"] = "running";  // lint: decoder: the status set by the caller
        return;
    }
    const auto latest = std::string("SELECT r.data FROM messages m JOIN journal r ON r.kind='conversation_reply' AND "
                                    "r.reply_to_message_id=m.id WHERE ") + messagesAbout + " ORDER BY m.id DESC, r.id DESC LIMIT 1";
    auto reply = database.query(latest.c_str(), about);
    if (!reply.next() || field(reply.json(0), "text").empty()) return;
    data["result"] = {{"text", publicText(field(reply.json(0), "text"))}};
    // A request the Bot answered without starting a Session is complete once it has replied.
    if (data["status"] == "queued") data["status"] = "completed";  // lint: decoder: the status set by the caller
}
constexpr std::string_view tokenPrefix = "flock-mcp-";
constexpr std::string_view botUnavailable = "The Bot is unavailable to this connection";
constexpr std::string_view taskUnavailable = "The task is unavailable to this connection";

std::string redactConnectionTokens(std::string text) {
    return connector_credentials::redact(redactT3Tokens(std::move(text)), tokenPrefix, "[External MCP token]");
}

// The task's latest Session that started a Run.
const TaskSession* currentSession(const TaskData& task) {
    for (auto session = task.sessions.rbegin(); session != task.sessions.rend(); ++session)
        if (!session->threadId.empty()) return &*session;
    return nullptr;
}
}

ExternalMcpCredential ExternalMcp::connect(std::string_view person, const std::vector<std::string>& bots) {
    if (bots.empty()) throw Conflict("At least one Bot is required");
    auto& storage = StoreAccess::get(store_);
    std::lock_guard lock(storage.database.mutex);
    Transaction tx(storage.database.db);
    const auto actor = storage.conversationMessages.sessionActor(person);
    if (actor.id.empty()) throw Conflict("The connected person is unavailable");
    storage.secretStorage.sharedRedactor().requirePublic({person, bots});
    ExternalMcpCredential credential{actionId(), connector_credentials::bearer(tokenPrefix)};
    storage.database.exec("INSERT INTO external_mcp_connections VALUES(?,?,?)",
                          {credential.connectionId, actor.id, sha256Hex(credential.bearerToken)});
    for (const auto& bot : bots) {
        if (!Policy{store_}.allows(actor, Action::bot_decide, bot)) throw Conflict(std::string(botUnavailable));
        storage.database.exec("INSERT OR IGNORE INTO external_mcp_allowed_bots VALUES(?,?)", {credential.connectionId, bot});
    }
    tx.commit();
    return credential;
}

void ExternalMcp::disconnect(std::string_view connectionId) {
    auto& storage = StoreAccess::get(store_);
    std::lock_guard lock(storage.database.mutex);
    storage.database.exec("UPDATE external_mcp_connections SET token_digest=NULL WHERE id=? AND token_digest IS NOT NULL", {connectionId});
    if (!sqlite3_changes(storage.database.db)) throw Conflict("No active external MCP connection with this ID");
}

std::optional<ExternalMcpConnection> ExternalMcp::authenticate(std::string_view token) const {
    if (!connector_credentials::validBearer(token, tokenPrefix)) return std::nullopt;
    auto& storage = StoreAccess::get(store_);
    std::lock_guard lock(storage.database.mutex);
    auto row = storage.database.query("SELECT id,person_id FROM external_mcp_connections WHERE token_digest=?", {sha256Hex(token)});
    if (!row.next() || storage.conversationMessages.sessionActor(row.string(1)).id.empty()) return std::nullopt;
    return ExternalMcpConnection{row.string(0)};
}

Id ExternalMcp::submit(const ExternalMcpConnection& connection, std::string_view bot, std::string_view requestId, std::string_view text,
                       const IntakeResolver& intake) {
    if (!validBotId(bot) || requestId.empty() || requestId.size() > 128 ||
        requestId.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._:-") != requestId.npos ||
        redactConnectionTokens(std::string(requestId)) != requestId || text.size() > limits::mcp::maxRequestTextBytes ||
        text.find('\0') != text.npos || text.find_first_not_of(" \t\r\n") == text.npos)
        throw Conflict("Invalid task request");

    auto& storage = StoreAccess::get(store_);
    std::lock_guard lock(storage.database.mutex);
    Transaction tx(storage.database.db);
    auto grant = storage.database.query(R"SQL(
SELECT c.person_id FROM external_mcp_connections c JOIN external_mcp_allowed_bots b ON b.connection_id=c.id
WHERE c.id=? AND c.token_digest IS NOT NULL AND b.bot_id=?
)SQL",
                                        {connection.id, bot});
    if (!grant.next()) throw Conflict(std::string(botUnavailable));
    const auto actor = storage.conversationMessages.sessionActor(grant.string(0));
    if (!Policy{store_}.allows(actor, Action::bot_decide, bot)) throw Conflict(std::string(botUnavailable));

    const auto fingerprint = sha256Hex(Json::array({bot, text}).dump());
    auto receipt = storage.database.query("SELECT request_digest,task_id FROM external_mcp_receipts WHERE connection_id=? AND request_id=?",
                                          {connection.id, requestId});
    if (receipt.next()) {
        if (receipt.string(0) != fingerprint) throw Conflict("This requestId already has different arguments");
        return receipt.number(1);
    }
    if (storage.botLifecycle.botPaused(bot)) throw BotPaused{};

    const auto scrub = storage.secretStorage.sharedRedactor();
    scrub.requirePublic(requestId);
    const auto request = redactConnectionTokens(scrub.text(text));
    Intake item;
    try {
        item = intake(bot, request);
    } catch (const std::exception&) {
        throw Conflict(std::string(botUnavailable));
    }
    if (item.botId != bot) throw Conflict(std::string(botUnavailable));
    item.request = request;
    // The Bot decides how to do the work: the request opens a task and reaches the Bot as a message.
    TaskData task{.state = TaskState::open, .botId = std::string(bot), .request = request, .requester = actor.id,
                  .createdAt = unixTime()};
    storage.taskRecords.insert(task);
    const auto note = request + "\n\n(This request came from an external MCP client as task " + std::to_string(task.id) +
                      ". Work you start with start_session in this turn belongs to it. The client reads your latest reply"
                      " as the result.)";
    task.sourceMessageId = storage.conversationTurns.enqueueConversation(
        actor, item, conversation::PrincipalSource::trusted, "external-mcp/" + connection.id + "/" + std::string(requestId), note);
    storage.taskRecords.save(task);
    storage.database.exec("INSERT INTO external_mcp_receipts VALUES(?,?,?,?)", {connection.id, requestId, fingerprint, task.id});
    tx.commit();
    return task.id;
}

ExternalMcp::OwnedTask ExternalMcp::authorizeTask(const ExternalMcpConnection& connection, Id taskId) const {
    auto& storage = StoreAccess::get(store_);
    auto row = storage.database.query(R"SQL(
SELECT c.person_id,t.bot_id FROM external_mcp_receipts r
JOIN external_mcp_connections c ON c.id=r.connection_id
JOIN tasks t ON t.id=r.task_id
JOIN external_mcp_allowed_bots b ON b.connection_id=c.id AND b.bot_id=t.bot_id
WHERE r.connection_id=? AND r.task_id=? AND c.token_digest IS NOT NULL
)SQL",
                                      {connection.id, taskId});
    if (!row.next()) throw Conflict(std::string(taskUnavailable));
    auto actor = storage.conversationMessages.sessionActor(row.string(0));
    auto bot = row.string(1);
    if (!Policy{store_}.allows(actor, Action::bot_decide, bot)) throw Conflict(std::string(taskUnavailable));
    return {std::move(actor), std::move(bot)};
}

Json ExternalMcp::status(const ExternalMcpConnection& connection, Id taskId) const {
    auto& storage = StoreAccess::get(store_);
    std::lock_guard lock(storage.database.mutex);
    Transaction tx(storage.database.db, Transaction::Mode::read);
    const auto owner = authorizeTask(connection, taskId);
    const auto task = storage.taskRecords.load(taskId);
    const auto scrub = storage.secretStorage.redactor(owner.bot);
    const auto publicText = [&](std::string_view text) { return redactConnectionTokens(scrub.text(text)); };
    Json data{{"taskId", taskId},    {"bot", owner.bot},  {"status", task.displayState()},
              {"question", nullptr}, {"result", nullptr}, {"sessionRun", nullptr}};
    const auto* session = currentSession(task);
    for (const auto& item : task.sessions)
        if (task.open() && item.status == TaskSessionStatus::question && item.question) {
            std::string text;
            for (const auto& field : item.question->fields) {
                text += (text.empty() ? "" : "\n") + field.prompt;
                for (const auto& option : field.options) {
                    text += "\n- " + option.label;
                    if (!option.description.empty()) text += ": " + option.description;
                }
                if (!field.options.empty() && field.freeform) text += "\n- Or answer in your own words.";
            }
            data["question"] = {{"text", publicText(text)}};
        }
    // The client reads the Bot's latest reply about this task as the result once no Session is working.
    if (data["question"].is_null() && task.open() && !task.running() && task.sourceMessageId)
        settleResult(storage.database,
                     {owner.bot, *task.sourceMessageId, "external-mcp/" + connection.id + "/answer/",
                      "(Reply about task " + std::to_string(taskId) + " from the external MCP client.)", taskId},
                     data, publicText);
    // A request ended before Sessions became the unit keeps its saved report.
    if (!task.open() && !task.report.empty()) data["result"] = {{"text", publicText(task.report)}};
    Json run = session ? Json{{"environmentId", session->environmentId}, {"threadId", session->threadId}, {"link", session->link}}
                       : Json::object();
    const auto environment = field(run, "environmentId");
    const auto thread = field(run, "threadId");
    if (!environment.empty() && !thread.empty() && Policy{store_}.allows(owner.bot, Resource::sessionRead(environment, thread))) {
        Json session{{"environmentId", environment}, {"threadId", thread}, {"link", field(run, "link")}};
        const auto encoded = session.dump();
        if (scrub.record(session, SecretRedactor::Fields::external) == session && redactConnectionTokens(encoded) == encoded)
            data["sessionRun"] = std::move(session);
    }
    tx.commit();
    return data;
}

void ExternalMcp::answer(const ExternalMcpConnection& connection, Id taskId, std::string_view text) {
    if (text.find('\0') != text.npos || text.find_first_not_of(" \t\r\n") == text.npos) throw Conflict("Invalid task answer");
    auto& storage = StoreAccess::get(store_);
    std::lock_guard lock(storage.database.mutex);
    Transaction tx(storage.database.db);
    const auto owner = authorizeTask(connection, taskId);
    if (storage.botLifecycle.botPaused(owner.bot)) throw BotPaused{};
    const auto task = storage.taskRecords.load(taskId);
    if (!task.open()) throw Conflict("The task already ended");
    Intake route{owner.bot, {}, {}, {}};
    if (task.sourceMessageId) {
        const auto source = storage.conversationMessages.load(*task.sourceMessageId);
        route.environmentId = field(source.routing, "environmentId");
        route.projectId = field(source.routing, "projectId");
        route.config = source.routing.value("config", Json::object());
    }
    const auto answer = redactConnectionTokens(storage.secretStorage.sharedRedactor().text(text));
    storage.conversationTurns.enqueueConversation(owner.actor, route, conversation::PrincipalSource::trusted,
                                                  "external-mcp/" + connection.id + "/answer/" + actionId(),
                                                  "(Reply about task " + std::to_string(taskId) + " from the external MCP client.)\n\n" + answer);
    tx.commit();
}
}
