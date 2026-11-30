#pragma once

#include "../src/store_access.hpp"

#include "flock/store.hpp"
#include "flock/task.hpp"
#include "flock/types.hpp"

#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace flockv0::test {
// Saves a task the way a Bot turn's start_task does, for tests that need one without running a turn.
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

// A running Session in one T3 thread.
inline TaskSession runningSession(std::string environment, std::string thread, std::string run, std::string project = "project") {
    return {.environmentId = std::move(environment), .projectId = std::move(project), .threadId = std::move(thread), .runId = std::move(run),
            .status = TaskSessionStatus::running};
}
}
