#pragma once

#include "flock/task_interaction.hpp"
#include "flock/json.hpp"

namespace flockv0 {
class RecordDecoder;
class SecretRedactor;

Json questionJson(const Question&);
Question decodeQuestion(const Json&, const RecordDecoder&);
void redactQuestion(Question&, const SecretRedactor&);
}
