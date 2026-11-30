#pragma once

#include "flock/types.hpp"

namespace flockv0 {
class Store;
class Database;
struct Person;
struct TaskData;

// What a person can do to a task outside its Bot conversation.
class TaskControl {
public:
    explicit TaskControl(Store&);

    // Cancels an open task and stops its Runs.
    TaskData cancel(const Person&, Id taskId);
private:
    Store& store_;
    Database& database_;
};
}
