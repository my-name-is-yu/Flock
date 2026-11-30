#pragma once

#include "flock/task_context.hpp"
#include "flock/json.hpp"

namespace flockv0 {
class RecordDecoder;

TaskTrigger decodeTaskTrigger(const Json&, const RecordDecoder&);
Json taskTriggerJson(const TaskTrigger&);
}
