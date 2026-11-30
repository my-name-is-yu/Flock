#pragma once

#include "flock/json.hpp"
#include "flock/task.hpp"
#include "flock/types.hpp"
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace flockv0 {
class Store;
class Database;
class TaskRecords;

class TaskHistory {
public:
    explicit TaskHistory(Store&);

    std::vector<TaskData> finishedTasks(std::string_view botId, Id before, unsigned limit) const;
    std::pair<Id, std::vector<TaskData>> finishedTaskChangesSince(std::string_view botId, std::optional<Id> after) const;
    // Oldest first. The cursor is an exclusive id.
    Json history(Id taskId, Id after = 0, unsigned limit = 50) const;
private:
    Database& database_;
    const TaskRecords& records_;
};
}
