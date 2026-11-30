#pragma once

#include "flock/task.hpp"
#include "flock/types.hpp"
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace flockv0 {
class Store;
class Database;
class TaskRecords;

class TaskList {
public:
    explicit TaskList(Store&);

    // Newest first. The cursor is an exclusive id.
    std::vector<TaskData> tasks(std::string_view botId = {}, Id before = 0, unsigned limit = 50) const;
    std::vector<TaskData> activeTasks(std::string_view botId) const;
    // Open tasks, newest first, grouped by Bot ID.
    std::map<std::string, std::vector<TaskData>> activeTasksByBot() const;
private:
    Database& database_;
    const TaskRecords& records_;
};
}
