#pragma once

#include "../src/store_access.hpp"

#include "flock/intake.hpp"
#include "flock/store.hpp"
#include "flock/t3.hpp"
#include "flock/task.hpp"
#include "flock/types.hpp"

#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace flockv0::test {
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

// Records the latest Session's report and closes the task the way the Bot's complete_task does. Returns the completion's id.
inline Id completeTask(Store& store, Id id, std::string report) {
    auto& impl = StoreAccess::get(store);
    std::lock_guard lock(impl.database.mutex);
    auto task = impl.taskRecords.load(id);
    if (!task.sessions.empty()) {
        auto& session = task.sessions.back();
        Observation observed{.kind = Observation::Kind::Finished, .status = "completed", .report = report, .resultRunId = session.runId};
        impl.taskRecords.recordReport(id, session, observed);
        session.status = TaskSessionStatus::finished;
        impl.taskRecords.saveSession(id, session);
    }
    return impl.taskRecords.complete(task, std::move(report));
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

// Cancels a task the way the Bot's cancel_task does, without stopping Runs. Returns the cancellation's id.
inline Id cancelTask(Store& store, Id id, std::string reason) {
    auto& impl = StoreAccess::get(store);
    std::lock_guard lock(impl.database.mutex);
    auto task = impl.taskRecords.load(id);
    return impl.taskRecords.cancel(task, std::move(reason));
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
