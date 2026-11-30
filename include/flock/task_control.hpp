#pragma once

#include "flock/json.hpp"
#include "flock/types.hpp"
#include <nlohmann/json.hpp>
#include <string_view>

namespace flockv0 {
class Store;
class Database;
class TaskOperations;
struct Person;
struct TaskTarget;

class TaskControl {
public:
    explicit TaskControl(Store&);

    void operate(const Person&, const TaskTarget&, std::string_view operation, const Json& data = Json::object());
    // The Bot's question message that a person's answer to this wait replies to, or 0 when the answer cannot go through the Bot.
    Id answerAnchor(const Person&, const TaskTarget&);
private:
    Database& database_;
    TaskOperations& operations_;
};
}
