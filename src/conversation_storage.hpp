#pragma once

#include "flock/types.hpp"
#include "flock/person.hpp"
#include "flock/json.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace flockv0::conversation {
enum class PrincipalSource { gitWebhook = 0, trusted = 1, web = 2, channel = 3, session = 4, automation = 5 };

struct QuestionAnchor {
    Id messageId, taskId;
};

struct Message {
    Id id = 0, replyTo = 0;
    std::string bot, text, channelScope;
    Json routing;
    Person admittedActor;
    PrincipalSource principalSource = PrincipalSource::gitWebhook;
    std::optional<QuestionAnchor> question;
    // Set when the message came from a Bot or a Session and not from the person.
    bool botOrigin = false;
};

// Whether a turn for this message may use the tool. Changes that need the person's own request are refused to other origins.
bool allowsTurnTool(const Message&, std::string_view tool);
}

namespace flockv0 {
class SecretRedactor;
}

namespace flockv0::conversation_storage {
// The saved tool calls of one running turn. Without it every step reads, checks, redacts and measures the whole
// history again, so a turn costs the square of its length. Each step now handles only the calls saved since the last.
//
// A call is kept when it depends only on its saved row and the redaction revision: it reaches the turn as a
// placeholder, and projectToolHistory puts back its redacted form. A call that a later check reads or rewrites
// (memory permissions, channel delivery, attachments, Session and Bot tool access, context reads) stays live: it is
// checked again at every step, as before. Lives for one runTurn, so a restart or another worker starts from the rows.
class ToolHistoryCache {
public:
    struct Projected {
        Json full, compact;
        std::size_t fullBytes = 0, compactBytes = 0;
        bool lent = false; // full or compact is in the model's input until reclaim.
    };
    struct Call {
        int step = 0;
        std::size_t callIndex = 0;
        bool live = false;
        Json decision, result; // A live call as saved.
        Json entry;            // A kept call as the turn shows it before redaction.
        Json placeholder;      // What the turn carries for a kept call until projectToolHistory.
        std::optional<Projected> projected;
    };

    // Starts over when the turn or the redaction revision changes: kept calls were checked against those values.
    void reset(Id messageId, const Json& revision);
    bool matches(Id messageId, const Json& revision) const { return messageId_ == messageId && revision_ == revision; }
    int nextStep() const { return nextStep_; }
    void keepThrough(int step) { nextStep_ = step; }
    std::size_t add(Call call);
    const std::vector<Call>& calls() const { return calls_; }
    std::optional<std::size_t> find(Id step, Id callIndex) const {
        const auto found = byRef_.find({step, callIndex});
        return found == byRef_.end() ? std::nullopt : std::optional{found->second};
    }
    // The redacted call and its sizes, measured once for each redaction revision.
    Projected& projected(std::size_t index, const Json& revision, const SecretRedactor&);
    // The model's input borrows each kept call instead of copying it: a long turn's history is large. projectToolHistory
    // lends the chosen form, and reclaim takes it back from the input after the model call. A call that is not
    // reclaimed, after an error for example, is measured again at the next step.
    void beginLoans() { loans_.clear(); }
    void lend(std::size_t index, std::size_t position, bool whole);
    void reclaim(Json& turn) noexcept;
private:
    struct Loan {
        std::size_t index, position;
        bool whole;
    };
    std::vector<Loan> loans_;
    std::map<std::pair<Id, Id>, std::size_t> byRef_;
    Id messageId_ = 0;
    Json revision_, projectedRevision_;
    int nextStep_ = 0;
    std::vector<Call> calls_;
};

// Marks a run of kept calls in the turn, as [first, end) indexes into the history. The entry has an empty tool, args
// and result, so every check that runs before projectToolHistory passes over it.
constexpr std::string_view keptCallKey = "_kept";
// Whether a later check may read or rewrite the call, so that it must be checked again at every step.
bool liveToolCall(std::string_view tool, const Json& args, const Json& result);
void projectToolHistory(Json& turn, const Json& redactionRevision, const SecretRedactor&, ToolHistoryCache*);
inline bool japanese(std::string_view text) {
    return std::ranges::any_of(text, [](unsigned char byte) { return byte == 0xe3 || (byte >= 0xe4 && byte <= 0xe9); });
}

inline bool canRereadToolResult(std::string_view tool) {
    return !tool.empty() && tool != "read_tool_result" && tool != "expand_context";
}

inline bool hasText(std::string_view value) {
    return value.find_first_not_of(" \r\n\t") != std::string_view::npos;
}

struct ToolError : std::runtime_error {
    Json details;
    explicit ToolError(const std::string& message, Json extra = Json::object()) : std::runtime_error(message), details(std::move(extra)) {}
};

inline std::string text(const Json& args, std::string_view key, std::size_t limit, bool required) {
    const auto value = args.find(key);
    if (value == args.end() || value->is_null()) {
        if (required) throw ToolError(std::string(key) + " is required");
        return {};
    }
    if (!value->is_string()) throw ToolError(std::string(key) + " must be a string");
    auto result = value->get<std::string>();
    if (!hasText(result)) {
        if (required) throw ToolError(std::string(key) + " must not be empty");
        return {};
    }
    if (result.size() > limit) throw ToolError(std::string(key) + " exceeds " + std::to_string(limit) + " bytes");
    return result;
}

inline Id identifier(const Json& args, std::string_view key, bool required, Id minimum = 1) {
    const auto value = args.find(key);
    if (value == args.end() || value->is_null()) {
        if (required) throw ToolError(std::string(key) + " is required");
        return 0;
    }
    if (!value->is_number_integer() || (value->is_number_unsigned() && value->get<std::uint64_t>() > std::numeric_limits<Id>::max()) ||
        value->get<Id>() < minimum)
        throw ToolError(std::string(key) + (minimum > 0 ? " must be a positive integer" : " must be a non-negative integer"));
    return value->get<Id>();
}

inline Id integer(const Json& data, std::string_view key) {
    const auto value = data.find(key);
    return value != data.end() && value->is_number_integer() ? value->get<Id>() : 0;
}

}
