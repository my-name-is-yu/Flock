#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <variant>

namespace flockv0 {
enum class TimedTriggerKind { schedule, reminder };

struct TimedTaskTrigger {
    TimedTriggerKind kind;
    std::int64_t targetTime, coveredFrom, occurrenceCount;
    std::string timezone;
    std::optional<std::string> label;
};

struct WebhookTaskTrigger {
    std::string source;
    nlohmann::json event;
};

struct TaskTrigger {
    std::int64_t id, firedAt;
    std::variant<TimedTaskTrigger, WebhookTaskTrigger> details;
};
}
