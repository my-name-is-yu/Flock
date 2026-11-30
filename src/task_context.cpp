#include "task_context_storage.hpp"
#include "record_decode.hpp"
#include "flock/types.hpp"
#include "flock/json.hpp"

#include <array>
#include <string>
#include <utility>
#include <variant>

#include <nlohmann/json.hpp>

namespace flockv0 {
namespace {
using namespace std::literals;

constexpr std::array timedKinds{
    std::pair{TimedTriggerKind::schedule, "schedule"sv},
    std::pair{TimedTriggerKind::reminder, "reminder"sv},
};

}

TaskTrigger decodeTaskTrigger(const Json& data, const RecordDecoder& row) {
    const auto id = row.get<Id>(data, "triggerId");
    const auto firedAt = row.get<Seconds>(data, "firedAt");
    const auto kind = row.get<std::string>(data, "triggerKind");
    if (kind == "webhook") {
        auto source = row.get<std::string>(data, "source");
        auto event = row.object(row.require(data, "event"), "event");
        return {id, firedAt, WebhookTaskTrigger{std::move(source), std::move(event)}};
    }
    const auto timed = enumValue(timedKinds, kind);
    if (!timed) row.fail("triggerKind", "unknown task trigger");
    const auto target = row.get<Seconds>(data, "targetTime");
    if (row.get<Seconds>(data, "coveredTo") != target) row.fail("coveredTo", "does not match targetTime");
    TimedTaskTrigger trigger{*timed,
                             target,
                             row.get<Seconds>(data, "coveredFrom"),
                             row.get<Id>(data, "occurrenceCount"),
                             row.get<std::string>(data, "timezone"),
                             row.optional<std::string>(data, "label")};
    return {id, firedAt, std::move(trigger)};
}

Json taskTriggerJson(const TaskTrigger& trigger) {
    Json data{{"triggerId", trigger.id}, {"firedAt", trigger.firedAt}};
    if (const auto* timed = std::get_if<TimedTaskTrigger>(&trigger.details)) {
        data.update({{"triggerKind", enumName(timedKinds, timed->kind)},
                     {"targetTime", timed->targetTime},
                     {"coveredFrom", timed->coveredFrom},
                     {"coveredTo", timed->targetTime},
                     {"occurrenceCount", timed->occurrenceCount},
                     {"timezone", timed->timezone}});
        if (timed->label) data["label"] = *timed->label;
    } else {
        const auto& webhook = std::get<WebhookTaskTrigger>(trigger.details);
        data.update({{"triggerKind", "webhook"}, {"source", webhook.source}, {"event", webhook.event}});
    }
    return data;
}

}
