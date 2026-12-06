#pragma once

#include <functional>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "conversation_checkpoint.hpp"
#include "flock/bot_change.hpp"
#include "flock/intake.hpp"
#include "flock/json.hpp"
#include "flock/soul_loader.hpp"
#include "flock/types.hpp"

namespace flockv0 {
class Policy;

class Database;
class AttachmentStorage;
class BotLifecycleStorage;
class ChannelStorage;
class ChannelConnectors;
class ChannelDeliveryQueue;
class ConversationMessages;
class TurnResults;
class GitStorage;
class JournalStorage;
class ModelCalls;
class SecretStorage;
class SessionParticipationRecords;
class TaskRecords;
enum class ConversationReplyRoute;
struct ConversationBotMessageEntry;
struct ConversationWakeEntry;
struct ConversationInvitationEntry;
struct Person;
struct SessionOrigin;
struct TaskData;
struct VerifiedChannelMessage;
namespace conversation {
struct Message;
enum class PrincipalSource;
}

class ConversationTurns {
public:
    ConversationTurns(Database& database, AttachmentStorage& attachments, BotLifecycleStorage& botLifecycle, ChannelStorage& channelStorage,
                      GitStorage& gitStorage, Policy& permissions, JournalStorage& journalStorage, ModelCalls& modelCalls,
                      SecretStorage& secretStorage, TaskRecords& taskRecords,
                      ConversationMessages& conversationMessages, ChannelDeliveryQueue& channelDeliveries,
                      SessionParticipationRecords& sessionParticipations, ChannelConnectors& channelConnectors, TurnResults& turnResults)
        : database(database), attachments(attachments), botLifecycle(botLifecycle), channelStorage(channelStorage), gitStorage(gitStorage),
          permissions(permissions), journalStorage(journalStorage), modelCalls(modelCalls), secretStorage(secretStorage),
          taskRecords(taskRecords), conversationMessages(conversationMessages),
          channelDeliveries(channelDeliveries), sessionParticipations(sessionParticipations), channelConnectors(channelConnectors),
          turnResults(turnResults) {}

    Json receive(const Person&, std::string_view botId, std::string_view clientMessageId, std::string_view text, Id replyToMessageId,
                 conversation::PrincipalSource, const VerifiedChannelMessage*, const std::function<Intake()>&, const Json& attachments);
    Id enqueueConversation(const Person&, const Intake&, conversation::PrincipalSource, std::string_view clientId, std::string_view text,
                           Id replyTo = 0, const SessionOrigin* origin = nullptr, const ConversationInvitationEntry* invitation = nullptr,
                           const ConversationBotMessageEntry* botMessage = nullptr);
    // Starts a turn for the Bot that sent `source`, in the same conversation and with the same authority.
    Id enqueueWake(const conversation::Message& source, Json routing, const ConversationWakeEntry&, std::string_view clientId);
    std::optional<Json> messageReceipt(const Person&, std::string_view bot, std::string_view clientId, std::string_view text, Id replyTo,
                                       const Json& attachments) const;
    // Turns ready to run, keyed by the Bot and context they run in; each key runs one turn at a time.
    std::vector<std::pair<std::string, Id>> pendingConversations(unsigned limit, Seconds now) const;
    bool isNextTurn(Id messageId) const;
    bool authorizeTurn(const conversation::Message&);
    // What the Bot sees of a task: its request, Sessions and latest reports.
    Json taskView(const TaskData& task, bool full) const;
    // The task a wake reports on.
    std::optional<TaskData> wakeTask(const conversation::Message&) const;
    bool allowsSilentFinish(const conversation::Message&) const;
    void finishTurn(const conversation::Message&, std::optional<std::string> text, const Json& suggestions, ConversationReplyRoute route);
    TaskData ownTask(Id taskId, const conversation::Message&) const;
    // The task and task Session of the Session this Bot started in args' environmentId and threadId.
    std::pair<TaskData, Id> ownTaskSession(const conversation::Message&, const Json& args) const; // lint: json-boundary: tool args
    std::optional<std::pair<Id, Id>> findTaskSession(const conversation::Message&, std::string_view environment,
                                                     std::string_view thread) const;
    Json resultReference(Id messageId, const conversation::Message&) const;
    void deferConversation(Id, Seconds now);
private:
    Database& database;
    AttachmentStorage& attachments;
    BotLifecycleStorage& botLifecycle;
    ChannelStorage& channelStorage;
    GitStorage& gitStorage;
    Policy& permissions;
    JournalStorage& journalStorage;
    ModelCalls& modelCalls;
    SecretStorage& secretStorage;
    TaskRecords& taskRecords;
    ConversationMessages& conversationMessages;
    ChannelDeliveryQueue& channelDeliveries;
    SessionParticipationRecords& sessionParticipations;
    ChannelConnectors& channelConnectors;
    TurnResults& turnResults;
};
}
