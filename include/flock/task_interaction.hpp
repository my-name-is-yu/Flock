#pragma once

#include "flock/decision.hpp"

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace flockv0 {
struct QuestionOption {
    std::string label, value, description{};
};

struct QuestionField {
    std::string id, prompt{}, header{};
    bool required = true, multiple = false, freeform = true;
    std::vector<QuestionOption> options{};
    std::optional<std::string> initialAnswer{};
};

struct Question {
    std::string requestId;
    std::vector<QuestionField> fields{};
};

struct TaskDecision : Decision {
    nlohmann::json usage = nlohmann::json::object();
    std::int64_t attemptId = 0;
    std::string rejection{};
    std::optional<nlohmann::json> setup{};
};
}
