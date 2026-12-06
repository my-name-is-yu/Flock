#pragma once

#include "flock/json.hpp"
#include "flock/model.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>

#include <ranges>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace flockv0::test {
// The first Session of a task view the Bot sees.
inline Json sessionOf(const Json& task, Json args) {  // lint: json-boundary: the Bot's tool arguments
    const auto& session = task.at("sessions").at(0);
    args["environmentId"] = session.at("environmentId");
    args["threadId"] = session.at("threadId");
    return args;
}

// The identifiers the Bot uses for one of a task's Sessions, as it sees them in this turn: the Session on `destination`
// (an environmentId or destination name), or the latest one. The Session tools take them instead of a task.
inline Json sessionIn(  // lint: json-boundary: tool args
    const ModelInput& input, Id taskId, std::string_view destination = {}, Json args = Json::object()) {  // lint: json-boundary: tool args
    std::vector<Json> tasks = input.task.value("tasks", Json::array());  // lint: json-boundary: the Bot's view
    if (input.event.contains("task")) tasks.push_back(input.event.at("task"));
    for (const auto& task : tasks) {
        if (task.at("taskId") != taskId) continue;
        for (const auto& session : task.at("sessions") | std::views::reverse)
            if (destination.empty() || session.value("environmentId", "") == destination || session.value("name", "") == destination) {
                args["environmentId"] = session.at("environmentId");
                args["threadId"] = session.at("threadId");
                return args;
            }
    }
    throw std::runtime_error("the Bot does not see that task's Session");
}
}
