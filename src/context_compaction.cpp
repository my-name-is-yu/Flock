#include "flock/conversations.hpp"
#include "conversation_context_storage.hpp"

#include "attachment_storage.hpp"
#include "conversation_storage.hpp"
#include "database.hpp"
#include "secret_storage.hpp"
#include "flock/limits.hpp"
#include "journal_conversation.hpp"
#include "flock/types.hpp"
#include "flock/json.hpp"
#include "flock/secrets.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

namespace flockv0 {
using conversation_storage::identifier;
using limits::conversation_context::maxExpandedBytes;

namespace {
constexpr std::size_t maxSummaryBytes = 4'000;

std::string boundedJsonText(std::string_view text, std::size_t limit, std::size_t bytes) {
    auto prefix = bounded(text, std::min(limit, bytes));
    if (Json(prefix).dump().size() - 2 <= bytes) return prefix;

    std::size_t low = 0, high = prefix.size() - 1;
    while (low < high) {
        const auto middle = low + (high - low + 1) / 2;
        if (Json(bounded(text, middle)).dump().size() - 2 <= bytes)
            low = middle;
        else
            high = middle - 1;
    }
    return bounded(text, low);
}

unsigned char asciiLower(unsigned char value) {
    return value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value;
}

}

std::size_t ConversationContextStorage::boundExpandedContext(Json& turn) {
    std::size_t expandedBytes = 0;
    for (auto step = turn.rbegin(); step != turn.rend(); ++step) {
        auto& result = step->at("result");
        if (step->at("tool") != "expand_context" || !result.contains("messages")) continue;
        if (auto revision = result.find("_redactionRevision"); revision != result.end()) {
            (*step)["_redactionRevision"] = std::move(*revision);
            result.erase(revision);
        }
        const auto bytes = result.dump().size();
        if (expandedBytes + bytes > maxExpandedBytes) {
            result.erase("messages");
            result["evidenceOmitted"] = true;
        } else
            expandedBytes += bytes;
    }
    return expandedBytes;
}

ConversationContextStorage::ConversationContextStorage(Database& database, const SecretStorage& secretStorage,
                                                       const AttachmentStorage& attachments)
    : database_(database), secretStorage_(secretStorage), attachments_(attachments) {}

Json ConversationContextStorage::compactions(std::string_view bot, Id before, unsigned limit, Id beforeMessage) const {
    const auto scrub = secretStorage_.redactor(bot);
    auto rows = database_.query(
        "SELECT id,start_message_id,end_message_id,summary,original_count,created_at,created_by "
        "FROM conversation_compactions WHERE bot_id=? AND (?=0 OR id<?) AND (?=0 OR end_message_id<?) ORDER BY id DESC LIMIT ?",
        {bot, before, before, beforeMessage, beforeMessage, std::min(limit, 100u)});
    Json result = Json::array();
    while (rows.next())
        result.push_back({{"compactionId", rows.number(0)},
                          {"startMessageId", rows.number(1)},
                          {"endMessageId", rows.number(2)},
                          {"summary", boundedJsonText(scrub.text(rows.string(3)), maxSummaryBytes, maxExpandedBytes - 2)},
                          {"originalCount", rows.number(4)},
                          {"createdAt", rows.number(5)},
                          {"createdBy", rows.string(6)}});
    return result;
}

Json Conversations::compactions(std::string_view bot, Id before, unsigned limit) const {
    std::lock_guard lock(database_.mutex);
    return context_.compactions(bot, before, limit);
}

ConversationContextStorage::HistoryScope ConversationContextStorage::historyScope(const conversation::Message& message) const {
    const auto wake = message.routing.find("sessionWake");
    if (wake == message.routing.end() || !wake->is_object()) return {};
    if (const auto task = wake->value("taskId", Id{0})) {
        auto row = database_.query("SELECT coalesce(source_message_id,0) FROM tasks WHERE id=? AND bot_id=?", {task, message.bot});
        return {HistoryScope::Kind::task, task, row.next() ? row.number(0) : 0};
    }
    return {HistoryScope::Kind::session, 0, 0, wake->value("environmentId", std::string{}), wake->value("threadId", std::string{})};
}

Json ConversationContextStorage::conversationHistory(const conversation::Message& message, const Json& summaries,
                                                     std::size_t expandedBytes) const {
    const auto scrub = secretStorage_.redactor(message.bot);
    std::size_t remaining = limits::conversation_context::maxBytes - expandedBytes - limits::conversation_context::emptyHistoryBytes;
    Json history = Json::array();
    Id boundary = 0;
    Json summary;
    // A wake sees only its own work, which the person conversation's summary does not cover, so it ignores that boundary.
    const auto scope = historyScope(message);
    if (!summaries.empty() && scope.kind == HistoryScope::Kind::conversation) {
        const auto& saved = summaries.front();
        boundary = saved.at("endMessageId");
        summary = {{"kind", "conversation_compaction"},
                   {"compactionId", saved.at("compactionId")},
                   {"startMessageId", saved.at("startMessageId")},
                   {"endMessageId", boundary},
                   {"summary", saved.at("summary")}};
        remaining -= summary.dump().size();
    }
    std::string eligible = R"SQL(
FROM compactable_messages entry
LEFT JOIN channel_messages source ON source.message_id=entry.source_message_id
LEFT JOIN conversation_turns turn ON turn.message_id=entry.id AND entry.kind='conversation_message'
LEFT JOIN messages wm ON wm.id=entry.id AND entry.kind='conversation_message'
WHERE entry.bot_id=? AND entry.id>?
  AND (entry.kind NOT IN ('conversation_message','conversation_reply') OR entry.source_message_id<?)
  AND (?='' OR source.scope_key=?)
)SQL";
    Json filter{message.bot, boundary, message.id, message.channelScope, message.channelScope};
    // A wake sees only the history of the work that woke it; other turns see the conversation without Session reports,
    // which the Bot reads with read_result when it needs them. Concurrent work then cannot push the person's requests out.
    if (scope.kind == HistoryScope::Kind::task) {
        eligible += R"SQL(  AND (entry.task_id=? OR (entry.kind IN ('conversation_message','conversation_reply') AND (entry.source_message_id=?
    OR entry.source_message_id IN (SELECT id FROM messages WHERE bot_id=? AND json_extract(routing,'$.sessionWake.taskId')=?)
    OR entry.source_message_id IN (SELECT r.reply_to_message_id FROM journal r, json_each(r.data,'$.actions') action
      WHERE r.conversation_bot_id=? AND r.kind='conversation_reply' AND json_extract(action.value,'$.taskId')=?))))
)SQL";
        for (const Json& value : {Json(scope.taskId), Json(scope.sourceMessageId), Json(message.bot), Json(scope.taskId), Json(message.bot),
                                  Json(scope.taskId)})
            filter.push_back(value);
    } else if (scope.kind == HistoryScope::Kind::session) {
        eligible += R"SQL(  AND entry.kind IN ('conversation_message','conversation_reply') AND entry.source_message_id IN (
    SELECT id FROM messages WHERE bot_id=? AND json_extract(routing,'$.sessionWake.environmentId')=?
      AND json_extract(routing,'$.sessionWake.threadId')=?
    UNION SELECT json_extract(routing,'$.sessionWake.sourceMessageId') FROM messages WHERE bot_id=?
      AND json_extract(routing,'$.sessionWake.environmentId')=? AND json_extract(routing,'$.sessionWake.threadId')=?
    UNION SELECT message_id FROM session_message_waits WHERE bot=? AND environment=? AND thread=?)
)SQL";
        for (int i = 0; i < 3; ++i)
            for (const Json& value : {Json(message.bot), Json(scope.environmentId), Json(scope.threadId)}) filter.push_back(value);
    } else {
        eligible += "  AND entry.kind<>'report' AND json_type(wm.routing,'$.sessionWake') IS NULL\n";
    }
    // The window's oldest entry moves forward a block at a time instead of with every new entry, so consecutive turns
    // share the history prefix and the prompt cache can reuse it. The window holds between half and all of maxEntries.
    using limits::conversation_context::maxEntries;
    constexpr Id block = maxEntries / 2;
    auto counted = database_.query((std::string("SELECT count(*) ") + eligible).c_str(), filter);
    counted.next();
    const auto available = counted.number(0);
    const auto dropped = available > Id{maxEntries} ? (available - Id{maxEntries} + block - 1) / block * block : 0;
    auto window = filter;
    window.push_back(available - dropped);
    const std::size_t budget = remaining + (summary.is_null() ? 1 : 0);
    std::vector<std::size_t> sizes;
    std::size_t used = 0;
    std::string newestText;
    auto rows = database_.query(
        (std::string("SELECT entry.id,entry.task_id,entry.kind,entry.data,entry.text,turn.silent ") + eligible +
         "ORDER BY entry.id DESC LIMIT ?")
            .c_str(),
        window);
    while (rows.next()) {
        const auto kind = rows.string(2);
        const auto id = rows.number(0);
        Json entry = {{"messageId", id}, {"kind", kind}, {"text", ""}};
        const bool isReply = kind == "conversation_reply";
        bool system = false;
        if (kind == "conversation_message") {
            const auto decoded = decodeConversationMessage(id, rows.json(3));
            system = !std::holds_alternative<std::monostate>(decoded.detail);
            if (const auto* wake = std::get_if<ConversationWakeEntry>(&decoded.detail))
                entry["sessionWake"] = scrub.record(encodeConversationWake(*wake));
            else if (const auto* invite = std::get_if<ConversationInvitationEntry>(&decoded.detail))
                entry["sessionInvitation"] = scrub.record(encodeConversationInvitation(*invite));
            else if (const auto* bot = std::get_if<ConversationBotMessageEntry>(&decoded.detail))
                entry["botMessage"] = scrub.record(encodeConversationBotMessage(*bot));
            else if (const auto* automation = std::get_if<ConversationAutomationEntry>(&decoded.detail)) {
                auto fired = encodeConversationAutomation(*automation);
                fired.erase("event");
                entry["automation"] = scrub.record(std::move(fired));
            }
            if (message.channelScope.empty()) {
                auto media = attachments_.attachmentViews(id);
                if (!media.empty()) entry["attachments"] = std::move(media);
            }
            if (message.channelScope.empty() && rows.number(5)) {
                auto sends = database_.query(R"SQL(
SELECT json_extract(s.decision,'$[0].args.botId'),json_extract(s.decision,'$[0].args.text')
FROM conversation_steps s
WHERE s.message_id=? AND json_extract(s.decision,'$[0].tool')='message_bot'
  AND json_extract(s.result,'$[0].effect')='sent'
ORDER BY s.step
)SQL",
                                             {id});
                auto actions = Json::array();
                while (sends.next())
                    actions.push_back({{"tool", "message_bot"},
                                       {"effect", "sent"},
                                       {"botId", sends.string(0)},
                                       {"text", bounded(scrub.text(sends.string(1)), 2000)}});
                if (!actions.empty()) entry["actions"] = scrub.record(std::move(actions));
            }
        }
        const bool user = !system && (kind == "conversation_message");
        entry["role"] = system ? "system" : user ? "user" : isReply ? "bot" : "task";
        if (rows.number(1)) entry["taskId"] = rows.number(1);
        if (isReply) {
            const auto reply = decodeConversationReply(id, rows.json(3));
            if (!reply.actions.is_null()) entry["actions"] = scrub.record(reply.actions);
            if (!reply.suggestions.is_null()) entry["suggestions"] = scrub.record(reply.suggestions);
        }
        using namespace limits::conversation_context;
        const std::size_t limit = user ? maxUserTextBytes : isReply ? maxReplyTextBytes : maxTaskTextBytes;
        // Each entry costs its JSON plus one separator; the budget counts the separator the first entry does not need.
        const auto bytes = entry.dump().size() + 1;
        auto text = scrub.text(rows.string(4));
        if (bytes <= budget) entry["text"] = boundedJsonText(text, limit, budget - bytes);
        sizes.push_back(bytes + entry.at("text").dump().size() - 2);
        used += sizes.back();
        if (history.empty()) newestText = std::move(text);
        history.push_back(std::move(entry));
        if (used > budget) break;
    }
    // Keep the newest entries that fit. When older entries no longer fit, the oldest kept entry moves in steps of
    // byteStep entries rather than one entry per turn, so the history prefix stays the same between steps.
    std::size_t fit = 0;
    for (std::size_t total = 0; fit < sizes.size() && total + sizes[fit] <= budget; ++fit) total += sizes[fit];
    auto kept = fit;
    if (fit < sizes.size()) {
        constexpr Id byteStep = 8;
        const auto aligned = (available - Id(fit) + byteStep - 1) / byteStep * byteStep;
        if (available > aligned) kept = std::size_t(available - aligned);
    }
    if (kept == 0 && !history.empty()) {
        // Not even the newest entry fits whole: keep it with its text cut to the budget.
        auto& newest = history.front();
        newest["text"] = "";
        const auto bytes = newest.dump().size() + 1;
        if (bytes <= budget) {
            newest["text"] = boundedJsonText(newestText, budget, budget - bytes);
            kept = 1;
        }
    }
    history.erase(history.begin() + std::ptrdiff_t(kept), history.end());
    if (!summary.is_null()) history.push_back(std::move(summary));
    std::reverse(history.begin(), history.end());
    return history;
}

Json ConversationContextStorage::contextTool(std::string_view tool, const Json& args, const conversation::Message& message, int step) {
    const auto& bot = message.bot;
    const auto latest = compactions(bot, 0, 1);
    const Id boundary = latest.empty() ? 0 : latest.front().at("endMessageId").get<Id>();
    if (tool == "compact_conversation") {
        // A wake sees only its own work, so a summary written there would drop the rest of the conversation.
        if (historyScope(message).kind != HistoryScope::Kind::conversation)
            throw Conflict("Compact the conversation from a person turn; a wake sees only its own work");
        const auto end = identifier(args, "endMessageId", true);
        const auto summary = secretStorage_.redactor(bot).text(conversation_storage::text(args, "summary", maxSummaryBytes, true));
        if (summary.size() > maxSummaryBytes || Json(summary).dump().size() > maxExpandedBytes)
            throw Conflict("Escaped summary exceeds the context budget");
        if (end <= boundary || end >= message.id)
            throw Conflict("Use a boundary after the previous summary and before the current message");
        auto range = database_.query("SELECT min(id),max(id),count(*) FROM compactable_messages WHERE bot_id=? AND id<=?", {bot, end});
        range.next();
        if (range.number(1) != end) throw Conflict("Unknown conversation boundary");
        database_.exec("INSERT INTO conversation_compactions(bot_id,start_message_id,end_message_id,summary,original_count,"
                       "created_at,created_by) VALUES(?,?,?,?,?,?,?)",
                       {bot, range.number(0), end, summary, range.number(2), unixTime(), bot});
        return {{"ok", true}, {"compaction", compactions(bot, 0, 1).front()}};
    }

    Id end = std::min(boundary, message.id - 1);
    if (args.contains("compactionId")) {
        auto row = database_.query("SELECT end_message_id FROM conversation_compactions WHERE bot_id=? AND id=?",
                                   {bot, identifier(args, "compactionId", true)});
        if (!row.next()) throw Conflict("Unknown compaction");
        end = std::min(end, row.number(0));
    }
    if (args.contains("endMessageId")) end = std::min(end, identifier(args, "endMessageId", true));
    Json revision;
    const auto scrub = secretStorage_.redactor(bot, &revision);
    Id start = args.contains("startMessageId") ? identifier(args, "startMessageId", true) : 1;
    Id offset = 0;
    Id queryMessage = message.id, queryStep = step;
    auto needle = conversation_storage::text(args, "query", 512, false);
    if (args.contains("cursor")) {
        auto saved = database_.query(R"SQL(
SELECT c.message_id,c.byte_offset,c.redaction_revision,c.end_message_id,c.query_message_id,c.query_step,
       coalesce(json_extract(s.decision,'$[0].args.query'),'') AS search_query
FROM conversation_expansion_cursors c
JOIN conversation_steps s ON s.message_id=c.query_message_id AND s.step=c.query_step
WHERE c.bot_id=? AND c.id=?
)SQL",
                                     {bot, identifier(args, "cursor", true)});
        if (!saved.next() || saved.json(2) != revision)
            throw Conflict("Expansion cursor is stale or unknown. Read again from the start of the message.");
        auto originalNeedle = saved.string(6);
        if (!conversation_storage::hasText(originalNeedle)) originalNeedle.clear();
        if ((args.contains("startMessageId") && start != saved.number(0)) || (args.contains("query") && needle != originalNeedle) ||
            end < saved.number(3))
            throw Conflict("Cursor does not match the requested range or search");
        start = saved.number(0);
        offset = saved.number(1);
        end = saved.number(3);
        queryMessage = saved.number(4);
        queryStep = saved.number(5);
        needle = std::move(originalNeedle);
    }
    if (end < start) throw Conflict("No compacted messages in this range");
    auto rows = database_.query("SELECT id,kind,text FROM compactable_messages WHERE bot_id=? AND id BETWEEN ? AND ? ORDER BY id",
                                {bot, start, end});
    Json result = {{"ok", true}, {"messages", Json::array()}};
    constexpr std::size_t chunkBytes = 2000, cursorBytes = 128;
    const std::size_t limit = args.contains("limit") ? std::min<Id>(identifier(args, "limit", true), 8) : 8;
    const auto continueAt = [&](Id id, Id next) {
        auto saved = database_.query(R"SQL(
INSERT INTO conversation_expansion_cursors(bot_id,message_id,byte_offset,redaction_revision,end_message_id,query_message_id,query_step)
VALUES(?,?,?,?,?,?,?)
ON CONFLICT(bot_id,message_id,byte_offset,redaction_revision,end_message_id,query_message_id,query_step)
DO UPDATE SET byte_offset=excluded.byte_offset RETURNING id
)SQL",
                                     {bot, id, next, revision, end, queryMessage, queryStep});
        saved.next();
        result["nextCursor"] = saved.number(0);
    };
    std::size_t used = result.dump().size() + cursorBytes;
    while (rows.next()) {
        const auto body = scrub.text(rows.string(2));
        if (offset && (rows.number(0) != start || static_cast<std::size_t>(offset) >= body.size() ||
                       (static_cast<unsigned char>(body[offset]) & 0xc0) == 0x80))
            throw Conflict("Invalid UTF-8 byte offset");
        if (!needle.empty() &&
            std::search(body.begin(), body.end(), needle.begin(), needle.end(),
                        [](unsigned char lhs, unsigned char rhs) { return asciiLower(lhs) == asciiLower(rhs); }) == body.end()) {
            if (offset) throw Conflict("Cursor message does not match this search");
            continue;
        }
        if (result["messages"].size() >= limit || maxExpandedBytes - used < cursorBytes) {
            continueAt(rows.number(0), 0);
            break;
        }
        Json entry = {{"messageId", rows.number(0)}, {"kind", rows.string(1)}, {"text", ""}};
        const auto available = maxExpandedBytes - used - entry.dump().size() - 1;
        const auto tail = std::string_view(body).substr(offset);
        auto chunk = bounded(tail, chunkBytes);
        if (Json(chunk).dump().size() - 2 > available) chunk = bounded(tail, available / 6);
        entry["text"] = chunk;
        used += entry.dump().size() + 1;
        result["messages"].push_back(std::move(entry));
        const auto next = offset + static_cast<Id>(chunk.size());
        if (static_cast<std::size_t>(next) < body.size()) {
            continueAt(rows.number(0), next);
            break;
        }
        offset = 0;
    }
    result["_redactionRevision"] = std::move(revision);
    return result;
}
}
