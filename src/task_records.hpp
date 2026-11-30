#pragma once

#include "flock/json.hpp"
#include "flock/session_ref.hpp"
#include "flock/task.hpp"
#include "flock/types.hpp"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace flockv0 {
class ChannelDeliveryQueue;
class Database;
class RecordDecoder;
struct Observation;

Json attachmentRefsJson(const std::vector<TaskAttachmentRef>&);
std::vector<TaskAttachmentRef> decodeAttachmentRefs(const Json&, const RecordDecoder&);
SessionOrigin decodeSessionOrigin(const Json&, const RecordDecoder&);
Json sessionOriginJson(const SessionOrigin&);

// A Run's end as the task's history records it.
struct TaskReport {
    Id id = 0, sessionId = 0;
    std::string name, environmentId, threadId, runId, link, status, text, resultRunId, itemId, detail;
    bool truncated = false;
};

TaskReport decodeTaskReport(Id id, const Json& data);

// Saves tasks, their Sessions and their history. Callers hold the database mutex.
class TaskRecords {
public:
    TaskRecords(Database& database, ChannelDeliveryQueue& channelDeliveries) : database(database), channelDeliveries(channelDeliveries) {}

    Id insert(TaskData&);
    TaskData load(Id) const;
    std::optional<TaskData> find(Id) const;
    void save(const TaskData&);
    TaskSession& addSession(TaskData&, TaskSession);
    void saveSession(Id task, const TaskSession&);
    // The task and Session that own a T3 thread, if a task started it.
    void recordRun(Id task, const TaskSession&);

    Id recordInstruction(Id task, const TaskSession&, std::string_view text, Id messageId);
    Id recordReport(Id task, const TaskSession&, const Observation&);
    Id complete(TaskData&, std::string report);
    Id cancel(TaskData&, std::string reason);
    // Asks Flock's interrupt loop to stop the task's Runs, or one Session's, and stops watching them.
    void stopRuns(Id task, std::optional<Id> session, Seconds now);
    std::optional<TaskReport> latestReport(Id task, Id session = 0) const;
    // Whether T3 may have received a send for the task that Flock has not confirmed yet.
    bool unconfirmedSends(Id task) const;
private:
    Database& database;
    ChannelDeliveryQueue& channelDeliveries;
};
}
