#pragma once

#include "flock/json.hpp"
#include "flock/t3.hpp"
#include "flock/types.hpp"

#include <filesystem>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace flockv0 {
class AttachmentStorage;
class BotLifecycleStorage;
class ConversationMessages;
class ConversationTurns;
class Database;
class Transaction;
class MemoryStorage;
class Policy;
class PolicyApprovals;
class SecretStorage;
class SessionParticipationRecords;
class SessionReadStorage;
class TaskRecords;
class TaskRouting;
class TurnResults;
enum class CallOutcome;
struct Command;
struct ConversationCallContext;
struct Decision;
struct TaskData;
struct TaskSession;
namespace conversation {
struct Message;
}

// A task send that T3 may have received: a row of session_message_sends that names a task Session.
struct TaskSendRecord {
    std::string requestId, bot;
    Id messageId = 0, taskId = 0, sessionId = 0;
    int step = -1;
    bool hasAttachments = false;
};

// The Session a tool call names: by sessionId, by destination name, or the task's only Session.
const TaskSession& selectTaskSession(const TaskData&, const Json& args);

// Sends a task's work to T3 Sessions in the tool call, and reports each Run's end back to the Bot.
class TaskSends {
public:
    TaskSends(Database& database, BotLifecycleStorage& botLifecycle, ConversationTurns& conversationTurns,
              ConversationMessages& conversationMessages, TurnResults& turnResults, const Policy& permissions,
              const std::filesystem::path& path, PolicyApprovals& policyApprovals, SecretStorage& secretStorage,
              SessionParticipationRecords& sessionParticipations, SessionReadStorage& sessionReadStorage, AttachmentStorage& attachments,
              TaskRecords& taskRecords, TaskRouting& taskRouting, MemoryStorage& memoryStorage)
        : database(database), botLifecycle(botLifecycle), conversationTurns(conversationTurns), conversationMessages(conversationMessages),
          turnResults(turnResults), permissions(permissions), path(path), policyApprovals(policyApprovals), secretStorage(secretStorage),
          sessionParticipations(sessionParticipations), sessionReadStorage(sessionReadStorage), attachments(attachments),
          taskRecords(taskRecords), taskRouting(taskRouting), memoryStorage(memoryStorage) {}

    // start_task, send_to_task and answer_session_question.
    CallOutcome send(const conversation::Message&, int step, const Decision&, std::string_view key, const ConversationCallContext&);
    // Saves what T3 answered for one Session. Returns the Session's part of the tool result.
    Json settle(const TaskSendRecord&, const Command&, Delivery, std::optional<Seconds> interruptAt = {});
    // Checks the task Runs Flock watches and wakes the Bot when one ends or asks a question.
    void watch(T3&, std::stop_token);
    // The first prompt of a new Session: the owning Bot's Role and memory, then the work.
    std::string freshSessionPrompt(const conversation::Message&, const ConversationCallContext&, const Command&, std::string_view work,
                                   Seconds now) const;
private:
    struct Target;
    struct Send;
    std::optional<CallOutcome> prepare(Send&);
    void address(Send&);
    void probe(Send&);
    std::optional<CallOutcome> approve(Send&);
    std::optional<CallOutcome> start(Send&, Transaction&);
    void deliver(Send&);
    std::string workPrompt(const Send&, const Target&, Seconds now) const;
    void fail(const Send&, Json result);

    Database& database;
    BotLifecycleStorage& botLifecycle;
    ConversationTurns& conversationTurns;
    ConversationMessages& conversationMessages;
    TurnResults& turnResults;
    const Policy& permissions;
    const std::filesystem::path& path;
    PolicyApprovals& policyApprovals;
    SecretStorage& secretStorage;
    SessionParticipationRecords& sessionParticipations;
    SessionReadStorage& sessionReadStorage;
    AttachmentStorage& attachments;
    TaskRecords& taskRecords;
    TaskRouting& taskRouting;
    MemoryStorage& memoryStorage;
    // How many times each watched Run was rechecked for a report T3 had not saved yet.
    std::map<Id, int> retries;
};
}
