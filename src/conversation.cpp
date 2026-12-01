#include "flock/bot_lifecycle.hpp"
#include "conversation_messages.hpp"
#include "flock/web_conversation_intake.hpp"
#include "local_machine_storage.hpp"
#include "database.hpp"
#include "flock/policy.hpp"
#include "secret_storage.hpp"
#include "journal_storage.hpp"
#include "conversation_turns.hpp"
#include "attachment_storage.hpp"
#include "bot_lifecycle_storage.hpp"
#include "flock/limits.hpp"
#include "conversation_storage.hpp"
#include "journal_conversation.hpp"
#include "task_records.hpp"
#include "flock/types.hpp"
#include "flock/intake.hpp"
#include "flock/person.hpp"
#include "flock/json.hpp"
#include "flock/task.hpp"
#include "flock/session_ref.hpp"
#include "flock/secrets.hpp"
#include "channel_storage.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace flockv0 {
using conversation_storage::hasText;
using limits::messages::maxBodyBytes;

namespace {
bool reservedMessageId(std::string_view id) {
    return id.starts_with("channel:") || id.starts_with("session-wake:") || id.starts_with("session-ask:") ||
           id.starts_with("session-invite:") || id.starts_with("bot-message:") || id.starts_with("task-wake:");
}

Json receiptRow(const Statement& row, std::string_view text, Id replyTo) {
    if (row.string(1) != text || row.number(2) != replyTo) throw Conflict("This client message ID already has different content");
    return {{"messageId", row.number(0)}, {"status", "received"}};
}
}

std::optional<Json> ConversationTurns::messageReceipt(const Person& actor, std::string_view bot, std::string_view clientId,
                                                      std::string_view text, Id replyTo, const Json& attachments) const {
    auto row = database.query("SELECT id,text,coalesce(reply_to,0) FROM messages WHERE bot_id=? AND person_id=? AND client_message_id=?",
                              {bot, actor.id, clientId});
    if (!row.next()) return std::nullopt;
    auto stored = database.query("SELECT payload FROM message_attachments WHERE message_id=? ORDER BY attachment_id", {row.number(0)});
    auto media = Json::array();
    while (stored.next()) media.push_back(stored.json(0));
    if (media != attachments) throw Conflict("This client message ID already has different attachments");
    return receiptRow(row, secretStorage.redactor(bot).text(std::string(text)), replyTo);
}

std::optional<Json> WebConversationIntake::receipt(const Person& actor, std::string_view bot, std::string_view clientId,
                                                   std::string_view text, Id replyTo, const Json& attachments) const {
    std::lock_guard lock(database_.mutex);
    if (reservedMessageId(clientId)) throw Conflict("This client message ID is reserved");
    if (!permissions_.allows(actor, Action::bot_talk, bot)) throw AccessDenied{};
    return turns_.messageReceipt(actor, bot, clientId, text, replyTo, attachments);
}

Json WebConversationIntake::receiveWeb(const Person& actor, const Intake& routing, std::string_view clientId, std::string_view text,
                                       Id replyTo, const Json& attachments) {
    return turns_.receive(
        actor, routing.botId, clientId, text, replyTo, conversation::PrincipalSource::web, nullptr, [&] { return routing; }, attachments);
}

Json ConversationTurns::receive(const Person& actor, std::string_view bot, std::string_view clientId, std::string_view text, Id replyTo,
                                conversation::PrincipalSource source, const VerifiedChannelMessage* channel,
                                const std::function<Intake()>& route, const Json& attachments) {
    if (!channel && reservedMessageId(clientId)) throw Conflict("This client message ID is reserved");
    if (bot.empty() || !hasText(clientId) || clientId.size() > (channel ? 2048u : 256u) || !hasText(text) || text.size() > maxBodyBytes ||
        replyTo < 0)
        throw Conflict("Bot, client message ID and nonempty text are required");
    Json receipt;
    {
        std::lock_guard lock(database.mutex);
        Transaction transaction(database.db);
        if (!permissions.allows(actor, Action::bot_decide, bot)) throw AccessDenied{};
        const auto existing = messageReceipt(actor, bot, clientId, text, replyTo, attachments);
        if (existing)
            receipt = *existing;
        else {
            if (botLifecycle.botPaused(bot)) throw BotPaused{};
            const auto routing = route();
            if (routing.botId != bot) throw Conflict("Invalid Bot conversation route");
            const auto id = enqueueConversation(actor, routing, source, clientId, text, replyTo);
            this->attachments.saveAttachments(id, attachments);
            receipt = {{"messageId", id}, {"status", "received"}};
        }
        if (channel) channelStorage.saveChannelMessage(receipt.at("messageId"), bot, *channel, existing.has_value());
        transaction.commit();
    }
    return receipt;
}

Id ConversationTurns::enqueueConversation(const Person& actor, const Intake& routing, conversation::PrincipalSource source,
                                          std::string_view clientId, std::string_view text, Id replyTo, const SessionOrigin* origin,
                                          const ConversationInvitationEntry* invitation, const ConversationBotMessageEntry* botMessage) {
    if (botLifecycle.botPaused(routing.botId)) throw BotPaused{};
    if (!routing.config.is_object()) throw Conflict("Invalid Bot conversation route");
    Json saved{{"environmentId", routing.environmentId}, {"projectId", routing.projectId}, {"config", routing.config}};
    const auto scrub = secretStorage.redactor(routing.botId);
    if (origin) {
        saved["sessionOrigin"] = {
            {"environmentId", origin->target.environmentId}, {"threadId", origin->target.threadId}, {"title", scrub.text(origin->title)}};
    } else if (replyTo && (source == conversation::PrincipalSource::trusted || source == conversation::PrincipalSource::web)) {
        auto previous = database.query(R"SQL(
SELECT t.origin_environment_id,t.origin_thread_id,t.origin_gateway_environment_id,t.origin_title,
       json_extract(m.routing,'$.sessionOrigin'),json_extract(m.routing,'$.sessionInvitationDepth')
FROM journal j
LEFT JOIN conversation_turns turn ON turn.reply_id=j.id
LEFT JOIN tasks t ON t.id=j.task_id AND t.bot_id=?2
JOIN messages m ON m.id=coalesce(turn.message_id,t.source_message_id,j.id)
WHERE j.id=?1 AND m.bot_id=?2 AND m.person_id=?3
  AND (t.origin_environment_id IS NOT NULL OR json_type(m.routing,'$.sessionOrigin')='object')
)SQL",
                                       {replyTo, routing.botId, actor.id});
        if (previous.next()) {
            auto inherited = previous.null(0)
                                 ? previous.json(4)
                                 : sessionOriginJson({{previous.string(0), previous.string(1), previous.string(2)}, previous.string(3)});
            inherited["title"] = scrub.text(field(inherited, "title"));
            saved["sessionOrigin"] = std::move(inherited);
            if (const auto depth = previous.number(5)) saved["sessionInvitationDepth"] = depth;
        }
    }
    ConversationMessageEntry event;
    if (invitation) {
        auto publicInvitation = *invitation;
        publicInvitation.environmentId = scrub.text(publicInvitation.environmentId);
        publicInvitation.threadId = scrub.text(publicInvitation.threadId);
        publicInvitation.title = scrub.text(publicInvitation.title);
        publicInvitation.inviterBotId = scrub.text(publicInvitation.inviterBotId);
        publicInvitation.inviterName = scrub.text(publicInvitation.inviterName);
        publicInvitation.note = scrub.text(publicInvitation.note);
        saved["sessionInvitation"] = encodeConversationInvitation(publicInvitation);
        saved["sessionInvitationDepth"] = publicInvitation.depth;
        event.detail = std::move(publicInvitation);
    } else if (botMessage) {
        auto publicMessage = *botMessage;
        publicMessage.fromBotId = scrub.text(publicMessage.fromBotId);
        publicMessage.fromName = scrub.text(publicMessage.fromName);
        if (publicMessage.forwarded) publicMessage.forwarded->text = scrub.text(publicMessage.forwarded->text);
        saved["botMessage"] = encodeConversationBotMessage(publicMessage);
        event.detail = std::move(publicMessage);
    }
    scrub.requirePublic({routing.botId, actor.id, clientId, saved});
    const auto id = journalStorage.journalConversationMessage(routing.botId, event);
    database.exec(R"SQL(
INSERT INTO messages(id,bot_id,client_message_id,sequence,reply_to,text,routing,person_id,person_root,principal_source)
SELECT ?,?,?,coalesce(max(sequence),0)+1,?,?,?,?,?,? FROM messages WHERE bot_id=?
)SQL",
                  {id, routing.botId, clientId, replyTo ? Json(replyTo) : Json(nullptr), scrub.text(std::string(text)), saved, actor.id,
                   source == conversation::PrincipalSource::trusted && actor.adminRoot ? 1 : 0, static_cast<int>(source), routing.botId});
    database.exec("INSERT INTO conversation_turns(message_id,status) VALUES(?,'running')", {id});
    return id;
}

Id ConversationTurns::enqueueWake(const conversation::Message& source, Json routing, const ConversationWakeEntry& wake,
                                  std::string_view clientId) {
    routing["sessionWake"] = encodeConversationWake(wake);
    const auto id = journalStorage.journalConversationMessage(source.bot, {wake});
    database.exec(R"SQL(
INSERT INTO messages(id,bot_id,client_message_id,sequence,reply_to,text,routing,person_id,person_root,principal_source)
SELECT ?,?,?,coalesce(max(sequence),0)+1,?,'',?,?,?,? FROM messages WHERE bot_id=?
)SQL",
                  {id, source.bot, clientId, source.id, routing, source.admittedActor.id, source.admittedActor.adminRoot ? 1 : 0,
                   static_cast<int>(source.principalSource), source.bot});
    database.exec(R"SQL(
INSERT INTO channel_messages(message_id,event_key,scope_key,origin,sender_id,person_id)
SELECT ?,?,scope_key,origin,sender_id,person_id FROM channel_messages WHERE message_id=?
)SQL",
                  {id, clientId, source.id});
    database.exec("INSERT INTO conversation_turns(message_id,status) VALUES(?,'running')", {id});
    return id;
}

namespace {
// A Bot runs one turn at a time in each context: the person conversation, one task's wakes, or one Session's wakes.
// A wake also waits for the turn that started its work.
std::string turnLane(std::string_view m) {
    const std::string r = std::string(m) + ".routing";
    return "CASE WHEN json_type(" + r + ",'$.sessionWake') IS NULL THEN ''"
           " WHEN coalesce(json_extract(" + r + ",'$.sessionWake.taskId'),0)>0 THEN 't'||json_extract(" + r + ",'$.sessionWake.taskId')"
           " ELSE 's'||coalesce(json_extract(" + r + ",'$.sessionWake.environmentId'),'')||char(31)||"
           "coalesce(json_extract(" + r + ",'$.sessionWake.threadId'),'') END";
}

std::string turnBlocked(std::string_view m) {
    return "EXISTS (SELECT 1 FROM conversation_turns bt CROSS JOIN messages bm ON bm.id=bt.message_id"
           " WHERE bt.status='running' AND bt.message_id<" + std::string(m) + ".id AND bm.bot_id=" + std::string(m) + ".bot_id AND (" +
           turnLane("bm") + "=" + turnLane(m) + " OR bm.id=json_extract(" + std::string(m) + ".routing,'$.sessionWake.sourceMessageId')))";
}
}

std::vector<std::pair<std::string, Id>> ConversationTurns::pendingConversations(unsigned limit, Seconds now) const {
    std::lock_guard lock(database.mutex);
    static const auto sql = "SELECT m.bot_id||char(31)||" + turnLane("m") +
                            ",m.id FROM conversation_turns t CROSS JOIN messages m ON m.id=t.message_id"
                            " LEFT JOIN conversation_retries r ON r.message_id=m.id"
                            " WHERE t.status='running' AND (r.retry_at IS NULL OR r.retry_at<=?) AND NOT " +
                            turnBlocked("m") + " ORDER BY m.id LIMIT ?";
    auto next = database.query(sql.c_str(), {now, limit});
    std::vector<std::pair<std::string, Id>> result;
    while (next.next()) result.emplace_back(next.string(0), next.number(1));
    return result;
}

bool ConversationTurns::isNextTurn(Id id) const {
    static const auto sql =
        "SELECT 1 FROM conversation_turns t CROSS JOIN messages m ON m.id=t.message_id WHERE m.id=? AND t.status='running' AND NOT " +
        turnBlocked("m");
    return database.query(sql.c_str(), {id}).next();
}

void ConversationTurns::deferConversation(Id id, Seconds now) {
    // Consecutive failures back off by 1, 2, 4, 8, 16, 32, then at most 60 seconds.
    database.exec(R"SQL(
INSERT INTO conversation_retries(message_id,failures,retry_at) VALUES(?,1,?+1)
ON CONFLICT(message_id) DO UPDATE SET
  failures=min(failures+1,7), retry_at=?+min(1 << failures,60)
)SQL",
                  {id, now, now});
}

}
