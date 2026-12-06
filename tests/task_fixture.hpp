#pragma once

#include "../src/store_access.hpp"

#include "flock/intake.hpp"
#include "flock/store.hpp"
#include "flock/t3.hpp"
#include "flock/task.hpp"
#include "flock/tasks.hpp"
#include "flock/types.hpp"

#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace flockv0::test {
// The environmentId and threadId that address one of a task's Sessions in message_session and the other Session tools.
inline nlohmann::json sessionArgs(Store& store, Id taskId, std::size_t index = 0, nlohmann::json extra = nlohmann::json::object()) {
    const auto task = Tasks(store).task(taskId);
    const auto& session = task.sessions.at(index);
    extra["environmentId"] = session.environmentId;
    extra["threadId"] = session.threadId;
    return extra;
}

// Saves a task the way a Bot turn's start_session does, for tests that need one without running a turn.
inline Id saveTask(Store& store, TaskData task, std::vector<TaskSession> sessions = {}) {
    auto& impl = StoreAccess::get(store);
    std::lock_guard lock(impl.database.mutex);
    if (!task.createdAt) task.createdAt = unixTime();
    impl.taskRecords.insert(task);
    for (auto& session : sessions) {
        const auto& saved = impl.taskRecords.addSession(task, std::move(session));
        impl.taskRecords.recordRun(task.id, saved);
    }
    return task.id;
}

inline Id saveTask(Store& store, std::string bot, std::string request, std::vector<TaskSession> sessions = {}) {
    return saveTask(store, TaskData{.botId = std::move(bot), .request = std::move(request)}, std::move(sessions));
}

// Records the latest Session's report and marks it finished. Returns the report's id.
inline Id finishTask(Store& store, Id id, std::string report) {
    auto& impl = StoreAccess::get(store);
    std::lock_guard lock(impl.database.mutex);
    auto task = impl.taskRecords.load(id);
    if (!task.sessions.empty()) {
        auto& session = task.sessions.back();
        Observation observed{.kind = Observation::Kind::Finished, .status = "completed", .report = report, .resultRunId = session.runId};
        const auto reportId = impl.taskRecords.recordReport(id, session, observed);
        session.status = TaskSessionStatus::finished;
        impl.taskRecords.saveSession(id, session);
        return reportId;
    }
    return 0;
}

// Cancels the task the way a person's Stop does.
inline void cancelTask(Store& store, Id id, std::string reason = "Stopped") {
    auto& impl = StoreAccess::get(store);
    std::lock_guard lock(impl.database.mutex);
    auto task = impl.taskRecords.load(id);
    impl.taskRecords.cancel(task, std::move(reason));
}

// Adds a Session to a saved task the way a send does once T3 accepts it.
inline void addSession(Store& store, Id id, TaskSession session) {
    auto& impl = StoreAccess::get(store);
    std::lock_guard lock(impl.database.mutex);
    auto task = impl.taskRecords.load(id);
    const auto& saved = impl.taskRecords.addSession(task, std::move(session));
    impl.taskRecords.recordRun(task.id, saved);
}

// Records what T3 reported for the task's latest Session, without changing the task.
inline Id reportSession(Store& store, Id id, const Observation& observed) {
    auto& impl = StoreAccess::get(store);
    std::lock_guard lock(impl.database.mutex);
    const auto task = impl.taskRecords.load(id);
    return impl.taskRecords.recordReport(id, task.sessions.back(), observed);
}

// Records the message a task came from, with its routing, without starting a turn for it.
inline Id sourceMessage(Store& store, const Intake& routing) {
    auto& impl = StoreAccess::get(store);
    std::lock_guard lock(impl.database.mutex);
    const auto id = impl.database.writeJournal(
        {.bot = routing.botId, .kind = JournalKind::conversation_message, .time = unixTime()}, Json::object());
    impl.database.exec(R"SQL(
INSERT INTO messages(id,bot_id,client_message_id,sequence,reply_to,text,routing,person_id,person_root,principal_source)
SELECT ?,?,?,coalesce(max(sequence),0)+1,NULL,?,?,'local-owner',1,1 FROM messages WHERE bot_id=?
)SQL",
                       {id, routing.botId, "fixture/" + std::to_string(id), routing.request,
                        Json{{"environmentId", routing.environmentId}, {"projectId", routing.projectId}, {"config", routing.config}},
                        routing.botId});
    return id;
}

// A running Session in one T3 thread.
inline TaskSession runningSession(std::string environment, std::string thread, std::string run, std::string project = "project") {
    return {.environmentId = std::move(environment), .projectId = std::move(project), .threadId = std::move(thread), .runId = std::move(run),
            .status = TaskSessionStatus::running};
}
}
