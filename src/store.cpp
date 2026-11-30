#include "flock/bot_lifecycle.hpp"
#include "flock/digest.hpp"
#include "flock/conversation_intake.hpp"
#include "flock/web_conversation_intake.hpp"
#include "conversation_storage.hpp"
#include "flock/notifications.hpp"
#include "flock/decision_errors.hpp"
#include "flock/policy.hpp"
#include "flock/channels.hpp"
#include "flock/local_machines.hpp"
#include "flock/identity.hpp"
#include "flock/git_events.hpp"
#include "git_storage.hpp"
#include "flock/bot_memory.hpp"
#include "flock/automations.hpp"
#include "flock/board_inbox.hpp"
#include "flock/conversations.hpp"
#include "channel_storage.hpp"
#include "database.hpp"
#include "memory_storage.hpp"
#include "task_records.hpp"
#include "secret_storage.hpp"
#include "bot_lifecycle_storage.hpp"
#include "automation_storage.hpp"
#include "journal_storage.hpp"
#include "store_access.hpp"
#include "flock/limits.hpp"
#include "flock/types.hpp"
#include "flock/intake.hpp"
#include "flock/person.hpp"
#include "flock/store.hpp"
#include "flock/store_options.hpp"
#include "flock/json.hpp"
#include "flock/command.hpp"
#include "flock/task.hpp"
#include "flock/run_ref.hpp"
#include "json_fields.hpp"
#include "flock/secrets.hpp"
#include "run_ref_storage.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace flockv0 {
Seconds unixTime() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}
std::string bounded(std::string_view text, std::size_t bytes) {
    if (text.size() <= bytes) return std::string(text);
    while (bytes && (static_cast<unsigned char>(text[bytes]) & 0xc0) == 0x80) --bytes;
    return std::string(text.substr(0, bytes));
}
std::string field(const Json& j, std::string_view key) {
    const auto found = j.find(key);
    return found != j.end() && found->is_string() ? found->get<std::string>() : std::string{};
}
Id requiredInteger(const Json& data, std::string_view key, Id minimum) {
    const auto value = data.find(key);
    if (value == data.end() || !value->is_number_integer() ||
        (value->is_number_unsigned() && value->get<std::uint64_t>() > std::numeric_limits<Id>::max()) || value->get<Id>() < minimum)
        throw Conflict("Invalid " + std::string(key));
    return value->get<Id>();
}
std::string actionId() {
    std::random_device random;
    std::array<unsigned char, 16> bytes{};
    for (auto& byte : bytes) byte = random() & 0xff;
    return "flock-" + encodeHex(bytes);
}
Json runJson(const RunRef& run) {
    Json result{{"threadId", run.threadId}, {"runId", run.runId}, {"link", run.link}};
    if (!run.gatewayEnvironmentId.empty()) result["gatewayEnvironmentId"] = run.gatewayEnvironmentId;
    return result;
}

Store::Impl::Impl(Store& store, std::filesystem::path file, StoreOptions options)
    : store(store), options(std::move(options)), path(std::move(file)) {
    database.open(path);
}

Store::Store(std::filesystem::path db) : Store(std::move(db), {}) {}
Store::Store(std::filesystem::path db, StoreOptions options) : p_(std::make_unique<Impl>(*this, std::move(db), std::move(options))) {}
Store::~Store() = default;

void GitEvents::protectGitCredential(std::string value) {
    secrets_.protectGitCredential(std::move(value));
}
Database& Database::of(Store& store) {
    return StoreAccess::get(store).database;
}
ConversationIntake::ConversationIntake(Store& store) : turns_(StoreAccess::get(store).conversationTurns) {}

WebConversationIntake::WebConversationIntake(Store& store)
    : database_(Database::of(store)), turns_(StoreAccess::get(store).conversationTurns), permissions_(StoreAccess::get(store).permissions) {
}

Json ConversationIntake::receive(const Person& actor, const Intake& routing, std::string_view clientId, std::string_view text, Id replyTo,
                                 const Json& attachments) {
    return turns_.receive(
        actor, routing.botId, clientId, text, replyTo, conversation::PrincipalSource::trusted, nullptr, [&] { return routing; },
        attachments);
}

Conversations::Conversations(Store& store)
    : store_(store), database_(Database::of(store)), context_(StoreAccess::get(store).conversationContextStorage),
      memory_(StoreAccess::get(store).memoryStorage), channels_(StoreAccess::get(store).channelStorage) {}

Memory::Memory(Store& store) : database_(Database::of(store)), memory_(StoreAccess::get(store).memoryStorage) {}

Automations::Automations(Store& store)
    : database_(Database::of(store)), automation_(StoreAccess::get(store).automationStorage),
      lifecycle_(StoreAccess::get(store).botLifecycle), secrets_(StoreAccess::get(store).secretStorage),
      policy_(StoreAccess::get(store).permissions) {}

Inbox::Inbox(Store& store) : inbox_(StoreAccess::get(store).inboxStorage) {}

GitEvents::GitEvents(Store& store) : git_(StoreAccess::get(store).gitStorage), secrets_(StoreAccess::get(store).secretStorage) {}

Channels::Channels(Store& store)
    : database_(Database::of(store)), channels_(StoreAccess::get(store).channelStorage), turns_(StoreAccess::get(store).conversationTurns) {
}

LocalMachines::LocalMachines(Store& store) : machines_(StoreAccess::get(store).localMachineStorage) {}

WebIdentity::WebIdentity(Store& store)
    : database_(Database::of(store)), machines_(StoreAccess::get(store).localMachineStorage),
      identity_(StoreAccess::get(store).webIdentity) {}

Notifications::Notifications(Store& store)
    : database_(Database::of(store)), secrets_(StoreAccess::get(store).secretStorage), channels_(StoreAccess::get(store).channelStorage),
      permissions_(StoreAccess::get(store).permissions) {}

const std::filesystem::path& Store::path() const {
    return p_->path;
}

std::pair<Id, Id> Store::changeStamp() const {
    return p_->database.changeStamp();
}

Conversations::ConversationChanges Conversations::conversationChangesSince(std::optional<Id> after, std::string_view bot) const {
    std::lock_guard lock(database_.mutex);
    auto newest = database_.query("SELECT coalesce(max(id),0) FROM journal");
    newest.next();
    ConversationChanges changes{newest.number(0), {}};
    if (!after || *after >= changes.through) return changes;
    auto rows = database_.query(R"SQL(
SELECT DISTINCT m.bot_id,m.id FROM journal j JOIN messages m ON m.id=CASE j.kind
  WHEN 'conversation_reply' THEN j.reply_to_message_id ELSE j.message_id END
WHERE j.id>?1 AND j.id<=?2 AND (?3='' OR m.bot_id=?3)
  AND j.kind IN ('conversation_reply','conversation_handoff','instruction_accepted','instruction_delivered')
UNION ALL
SELECT conversation_bot_id,json_extract(data,'$.eventId') FROM journal
WHERE kind='bot_setup_undone' AND id>?1 AND id<=?2 AND (?3='' OR conversation_bot_id=?3)
ORDER BY 1,2
)SQL",
                                {*after, changes.through, bot});
    while (rows.next()) changes.messages[rows.string(0)].push_back(rows.number(1));
    return changes;
}

Notifications::NotificationEvents Notifications::notificationEventsSince(const Person& viewer, const std::vector<std::string>& bots,
                                                                         std::optional<Id> after,
                                                                         const std::map<std::string, Id>& previousScope) const {
    NotificationEvents result{after.value_or(0), Json::array(), {}, false};
    std::lock_guard lock(database_.mutex);
    Transaction snapshot(database_.db, Transaction::Mode::read);
    std::map<std::string, Id> established, newlyVisible;
    for (const auto& bot : bots) {
        if (!permissions_.allows(viewer, Action::bot_view, bot)) continue;
        const auto previous = previousScope.find(bot);
        if (after && previous != previousScope.end()) {
            result.scope.emplace(bot, previous->second);
            established.emplace(bot, std::max(*after, previous->second));
        } else {
            result.scope.emplace(bot, 0);
            newlyVisible.emplace(bot, result.through);
        }
    }
    constexpr Id pageSize = 100;
    static const std::string notificationEvents = R"SQL(
WITH visible_bots AS (SELECT key AS bot,value AS after FROM json_each(?1)),
events(id,bot,kind) AS (
SELECT j.id,b.bot,
       CASE WHEN j.conversation_route='error' THEN 'failure' ELSE 'reply' END
FROM visible_bots b JOIN journal j ON j.conversation_bot_id=b.bot AND j.id>b.after
WHERE j.kind='conversation_reply'
UNION ALL
SELECT j.id,b.bot,'failure'
FROM visible_bots b JOIN tasks t ON t.bot_id=b.bot JOIN journal j ON j.task_id=t.id AND j.id>b.after
WHERE j.conversation_bot_id IS NULL AND (
  (j.kind='report' AND (
    j.run_status IN ('failed','rolled_back')
    OR ((j.run_status='interrupted' OR (
           j.run_status='cancelled' AND j.stop_requested=0
           AND length(j.run_id)>0 AND length(j.run_thread_id)>0
        )) AND j.stop_requested IS NOT 1
        AND NOT EXISTS (
          SELECT 1 FROM journal stop
          WHERE stop.task_id=j.task_id AND stop.id<j.id AND stop.kind='interrupt_requested'
            AND (stop.run_environment_id,stop.run_thread_id,stop.run_id,stop.run_gateway_id)
            IS (j.run_environment_id,j.run_thread_id,j.run_id,j.run_gateway_id)
        ))
  ))
)
)
)SQL";
    // The global page cursor advances only over events delivered for already visible Bots.
    if (!newlyVisible.empty()) {
        static const auto baselines = notificationEvents + " SELECT bot,max(id) FROM events GROUP BY bot";
        auto rows = database_.query(baselines.c_str(), Json::array({newlyVisible}));
        while (rows.next()) {
            result.scope.at(rows.string(0)) = rows.number(1);
            if (!after) result.through = std::max(result.through, rows.number(1));
        }
    }
    static const auto page = notificationEvents + " SELECT id,bot,kind FROM events ORDER BY id LIMIT ?2";
    auto rows = database_.query(page.c_str(), Json::array({established, pageSize + 1}));
    while (rows.next()) {
        if (result.events.size() == pageSize) {
            result.more = true;
            break;
        }
        result.through = rows.number(0);
        result.events.push_back({{"id", result.through}, {"botId", rows.string(1)}, {"kind", rows.string(2)}});
    }
    return result;
}

std::optional<Notifications::BotViewStamp> Notifications::botViewStamp() const {
    std::lock_guard lock(database_.mutex);
    if (channels_.hasConnectors() || database_.query("SELECT 1 FROM protected_inputs WHERE status='fulfilled' LIMIT 1").next())
        return std::nullopt;
    return BotViewStamp{database_.changeStamp(), secrets_.gitCredentialCount()};
}

Json Conversations::botDmMessages(std::string_view bot, std::string_view peer, Id before, unsigned limit, Id from) const {
    std::lock_guard lock(database_.mutex);
    // Wake turns can inherit Bot-message routing, but only deliveries have a Bot origin in the journal.
    const auto sql = std::string(R"SQL(
SELECT j.id,j.time,j.conversation_bot_id,m.text,json_extract(j.data,'$.botMessage.forwarded')
FROM journal j JOIN messages m ON m.id=j.id
WHERE j.conversation_bot_id IN (?1,?2) AND j.kind='conversation_message'
  AND j.id BETWEEN ?3 AND ?4
  AND json_extract(j.data,'$.botMessage.fromBotId')=CASE j.conversation_bot_id WHEN ?1 THEN ?2 ELSE ?1 END
ORDER BY j.id
)SQL") + (from ? " ASC LIMIT ?5" : " DESC LIMIT ?5");
    auto rows = database_.query(sql.c_str(), {bot, peer, from, before ? before - 1 : std::numeric_limits<Id>::max(), limit});
    auto result = Json::array();
    while (rows.next()) {
        Json data{{"fromBotId", rows.string(2) == bot ? peer : bot}, {"text", rows.string(3)}};
        if (!rows.null(4)) data["forwarded"] = rows.json(4);
        result.push_back({{"id", rows.number(0)}, {"time", rows.number(1)}, {"data", std::move(data)}});
    }
    if (!from) std::reverse(result.begin(), result.end());
    return result;
}

Json Conversations::conversation(std::string_view bot, Id before, unsigned limit, ConversationEvents events, const Person* viewer) const {
    if (before == std::numeric_limits<Id>::min()) return Json::array();
    const auto through = before ? before - 1 : std::numeric_limits<Id>::max();
    std::lock_guard lock(database_.mutex);
    auto rows = database_.query(R"SQL(
WITH visible AS NOT MATERIALIZED (
  SELECT id,task_id,conversation_bot_id FROM journal
  WHERE id<=?2
    AND (?3=0 OR kind IN ('conversation_reply','report','completed'))
    AND ((conversation_bot_id IS NOT NULL AND kind NOT IN ('git_webhook','session_participation_stop','bot_setup_undone'))
      OR (conversation_bot_id IS NULL
        AND kind IN ('request','report','completed','cancelled')
        AND (kind!='request' OR json_extract(data,'$.source') IS NOT 'conversation')))
), bot_page AS (
  SELECT id FROM visible WHERE conversation_bot_id=?1 ORDER BY id DESC LIMIT ?4
), page_ids AS MATERIALIZED (
  -- A row past the page limit within one task cannot reach the combined page.
  SELECT candidate.value AS id FROM tasks t
  CROSS JOIN json_each((SELECT json_group_array(id) FROM (
    SELECT id FROM visible WHERE task_id=t.id AND conversation_bot_id IS NULL
    ORDER BY id DESC LIMIT ?4
  ))) candidate
  WHERE t.bot_id=?1
  UNION ALL SELECT id FROM bot_page
  ORDER BY id DESC LIMIT ?4
), page AS (
  SELECT j.id,j.task_id,j.time,j.kind,
    CASE WHEN j.kind='cancelled' AND t.id IS NOT NULL
         THEN json_set(j.data,'$.request',t.request) ELSE j.data END AS data
  FROM page_ids ids JOIN journal j ON j.id=ids.id
  LEFT JOIN tasks t ON j.kind='cancelled' AND j.conversation_bot_id IS NULL AND t.id=j.task_id
)
SELECT page.id,page.task_id,page.time,page.kind,
  CASE WHEN m.id IS NULL THEN page.data
  ELSE json_patch(page.data,json_object('messageId',m.id,'text',m.text,'sequence',m.sequence,
            'replyToMessageId',coalesce(m.reply_to,0),'status',coalesce(input.status,'received'),
            'imageAttachmentCount',(SELECT count(*) FROM message_attachments a
              WHERE a.message_id=m.id AND json_extract(a.metadata,'$.kind')='image'),
            'attachmentCount',(SELECT count(*) FROM message_attachments a WHERE a.message_id=m.id),
            'files',CASE WHEN ?5<>'' AND m.person_id=?5 THEN (
                SELECT json_group_array(json_object('id',CAST(a.attachment_id AS INTEGER),
                    'name',json_extract(a.metadata,'$.name'),'mimeType',json_extract(a.metadata,'$.mimeType'),
                    'sizeBytes',json_extract(a.metadata,'$.sizeBytes')))
                FROM (SELECT attachment_id,metadata FROM message_attachments WHERE message_id=m.id ORDER BY attachment_id) a
            ) END)) END,
  channel.message_id IS NOT NULL,
  CASE WHEN m.id IS NOT NULL THEN (
    SELECT CASE WHEN count(*)>0 THEN json_object('instructionAcceptedAt',min(time),'instructionDeliveredAt',min(time)) END
    FROM journal WHERE message_id=m.id AND kind='instruction_delivered'
  ) END
FROM page LEFT JOIN messages m ON m.id=page.id
LEFT JOIN conversation_input_status input ON input.message_id=m.id
LEFT JOIN channel_messages channel ON page.kind='conversation_message' AND channel.message_id=m.id
ORDER BY page.id DESC)SQL",
                                {bot, through, events == ConversationEvents::incoming ? 1 : 0, std::clamp(limit, 1u, 200u),
                                 viewer ? std::string_view(viewer->id) : std::string_view{}});
    Json result = Json::array();
    while (rows.next()) {
        Json event{{"id", rows.number(0)}, {"taskId", rows.number(1)}, {"time", rows.number(2)}, {"kind", rows.string(3)}, {"data", rows.json(4)}};
        if (event.at("kind") == "memory_remembered" || event.at("kind") == "memory_learned")
            memory_.projectMemoryNotice(bot, event.at("data"), viewer);
        if (rows.number(5))
            event["data"].update(
                channels_.channelContext(rows.number(0), bot, nullptr, viewer ? std::string_view(viewer->id) : std::string_view{}));
        if (!rows.null(6)) event["data"].merge_patch(rows.json(6));
        result.push_back(std::move(event));
    }
    std::reverse(result.begin(), result.end());
    return result;
}

} // namespace flockv0
