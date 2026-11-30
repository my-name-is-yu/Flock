#include "flock/usage_report.hpp"
#include "database.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace flockv0 {
namespace {
struct Request {
    Id root = 0;
    std::string bot, source;
    Seconds startedAt = 0;
    std::optional<Seconds> lastReplyAt;
    bool running = false, waiting = false;
    Id turns = 0, modelCalls = 0, botToolUnits = 0, usageMissing = 0;
    Id inputTokens = 0, cachedInputTokens = 0, outputTokens = 0, modelWallMs = 0;
    Id toolCalls = 0, modelFailures = 0, repairs = 0;
    Id tasks = 0, taskRuns = 0, sessionMessageRuns = 0, skippedSessionWakes = 0;
};

std::string sourceName(Id principal, bool botMessage) {
    if (botMessage) return "bot_message";
    switch (principal) {
    case 0: return "git_notification";
    case 3: return "channel";
    case 4: return "session";
    case 5: return "automation";
    default: return "conversation";
    }
}

Id tokenCount(const Json& usage, std::string_view key) {
    const auto found = usage.find(key);
    return found != usage.end() && found->is_number_integer() ? found->get<Id>() : 0;
}

bool hasTokenCounts(const Json& usage) {
    return usage.is_object() && (usage.contains("input_tokens") || usage.contains("output_tokens"));
}

// Nearest-rank percentiles over the requests that have the value.
Json distribution(std::vector<Id> values) {
    Json result = {{"requests", values.size()}};
    if (values.empty()) {
        result["total"] = result["median"] = result["p95"] = nullptr;
        return result;
    }
    std::ranges::sort(values);
    Id total = 0;
    for (const auto value : values) total += value;
    const auto rank = [&](std::size_t percent) { return values[(values.size() * percent + 99) / 100 - 1]; };
    result["total"] = total;
    result["median"] = rank(50);
    result["p95"] = rank(95);
    return result;
}
}

UsageReport::UsageReport(Store& store) : database_(Database::of(store)) {}

Json UsageReport::report(Seconds since) const {
    std::lock_guard lock(database_.mutex);
    Transaction snapshot(database_.db, Transaction::Mode::read);
    std::map<Id, Id> rootOf;
    std::map<Id, Request> requests;
    auto messages = database_.query(R"SQL(
SELECT m.id,m.bot_id,m.principal_source,j.time,
  coalesce(json_extract(m.routing,'$.sessionWake.sourceMessageId'),i.source_message_id),
  json_type(m.routing,'$.botMessage') IS NOT NULL,t.status
FROM messages m JOIN journal j ON j.id=m.id
LEFT JOIN session_invitations i ON i.message_id=m.id
LEFT JOIN conversation_turns t ON t.message_id=m.id
ORDER BY m.id
)SQL");
    while (messages.next()) {
        const auto id = messages.number(0);
        const auto source = messages.null(4) ? 0 : messages.number(4);
        // Model budgets follow the same ancestry; an ancestor always precedes the message it started.
        const auto ancestor = source && source < id ? rootOf.find(source) : rootOf.end();
        const auto root = ancestor == rootOf.end() ? id : ancestor->second;
        rootOf[id] = root;
        if (root == id) {
            if (messages.number(3) < since) continue;
            auto& request = requests[id];
            request.root = id;
            request.bot = messages.string(1);
            request.source = sourceName(messages.number(2), messages.number(5) != 0);
            request.startedAt = messages.number(3);
        }
        const auto found = requests.find(root);
        if (found == requests.end()) continue;
        ++found->second.turns;
        const auto status = messages.null(6) ? std::string{} : messages.string(6);
        found->second.running |= status == "running";
        found->second.waiting |= status == "policy_waiting";
    }
    const auto requestFor = [&](Id message) -> Request* {
        const auto root = rootOf.find(message);
        if (root == rootOf.end()) return nullptr;
        const auto found = requests.find(root->second);
        return found == requests.end() ? nullptr : &found->second;
    };
    Id unattributedAttempts = 0;
    auto attempts = database_.query("SELECT message_id,purpose,usage FROM model_attempts ORDER BY id");
    while (attempts.next()) {
        auto* request = attempts.null(0) ? nullptr : requestFor(attempts.number(0));
        if (!request) {
            unattributedAttempts += attempts.null(0);
            continue;
        }
        if (attempts.string(1) == "bot_tool") {
            ++request->botToolUnits;
            continue;
        }
        ++request->modelCalls;
        const auto usage = attempts.null(2) ? Json(nullptr) : attempts.json(2);
        if (!hasTokenCounts(usage)) {
            ++request->usageMissing;
        } else {
            request->inputTokens += tokenCount(usage, "input_tokens");
            request->outputTokens += tokenCount(usage, "output_tokens");
            const auto details = usage.find("input_tokens_details");
            if (details != usage.end() && details->is_object()) request->cachedInputTokens += tokenCount(*details, "cached_tokens");
        }
        if (usage.is_object()) request->modelWallMs += tokenCount(usage, "wallMs");
    }
    auto steps = database_.query(R"SQL(
SELECT message_id,coalesce(sum(json_array_length(decision)),0) FROM conversation_steps
WHERE decision IS NOT NULL GROUP BY message_id
)SQL");
    while (steps.next())
        if (auto* request = requestFor(steps.number(0))) request->toolCalls += steps.number(1);
    auto failures = database_.query(R"SQL(
SELECT message_id,count(*),count(repair_attempt_id) FROM conversation_model_failures GROUP BY message_id
)SQL");
    while (failures.next())
        if (auto* request = requestFor(failures.number(0))) {
            request->modelFailures += failures.number(1);
            request->repairs += failures.number(2);
        }
    auto replies = database_.query(R"SQL(
SELECT reply_to_message_id,max(time) FROM journal
WHERE kind='conversation_reply' AND reply_to_message_id IS NOT NULL GROUP BY reply_to_message_id
)SQL");
    while (replies.next())
        if (auto* request = requestFor(replies.number(0)))
            request->lastReplyAt = std::max(request->lastReplyAt.value_or(0), replies.number(1));
    // A Run is counted once by its identity. Session message receipts come first: a later send to a saved destination
    // replaces the Run ID in runs, so only its receipt keeps the earlier Run, attributed to the message that sent it.
    std::set<std::tuple<std::string, std::string, std::string>> seenRuns;
    auto sends = database_.query(R"SQL(
SELECT message_id,environment,thread,run,wake_on_end,notified,wake_skipped FROM session_message_waits ORDER BY rowid
)SQL");
    while (sends.next()) {
        auto* request = requestFor(sends.number(0));
        if (!seenRuns.emplace(sends.string(1), sends.string(2), sends.string(3)).second || !request) continue;
        ++request->sessionMessageRuns;
        const bool wakeOnEnd = sends.number(4) != 0;
        // A wake that is still expected means the request has more turns to come.
        if (wakeOnEnd && sends.number(5) == 0) request->running = true;
        if (sends.number(6) != 0) ++request->skippedSessionWakes;
    }
    auto runs = database_.query(R"SQL(
SELECT t.source_message_id,r.environment_id,r.thread_id,r.run_id FROM runs r JOIN tasks t ON t.id=r.task_id
WHERE t.source_message_id IS NOT NULL AND r.cancelled_before_start=0 ORDER BY r.rowid
)SQL");
    while (runs.next())
        if (seenRuns.emplace(runs.string(1), runs.string(2), runs.string(3)).second)
            if (auto* request = requestFor(runs.number(0))) ++request->taskRuns;
    auto tasks = database_.query("SELECT source_message_id,state FROM tasks WHERE source_message_id IS NOT NULL");
    while (tasks.next())
        if (auto* request = requestFor(tasks.number(0))) {
            ++request->tasks;
            const auto state = tasks.string(1);
            if (state == "waiting" || state == "external_waiting")
                request->waiting = true;
            else if (state != "completed" && state != "cancelled")
                request->running = true;
        }

    auto rows = Json::array();
    std::map<std::string, std::vector<Id>> metrics;
    std::map<std::string, Id> bySource;
    for (const auto& [id, request] : requests) {
        const auto state = request.running ? "running" : request.waiting ? "waiting" : "done";
        Json completion = nullptr;
        if (!request.running && !request.waiting && request.lastReplyAt) completion = std::max<Seconds>(0, *request.lastReplyAt - request.startedAt);
        // Token totals are reported only when every model call recorded its usage; a partial sum would understate cost.
        const bool tokensKnown = request.modelCalls > 0 && request.usageMissing == 0;
        Json row = {{"messageId", id},
                    {"bot", request.bot},
                    {"source", request.source},
                    {"state", state},
                    {"startedAt", request.startedAt},
                    {"completionSeconds", completion},
                    {"turns", request.turns},
                    {"modelCalls", request.modelCalls},
                    {"modelFailures", request.modelFailures},
                    {"repairs", request.repairs},
                    {"toolCalls", request.toolCalls},
                    {"botToolUnits", request.botToolUnits},
                    {"tokens",
                     {{"input", tokensKnown ? Json(request.inputTokens) : Json(nullptr)},
                      {"cachedInput", tokensKnown ? Json(request.cachedInputTokens) : Json(nullptr)},
                      {"output", tokensKnown ? Json(request.outputTokens) : Json(nullptr)},
                      {"callsWithoutUsage", request.usageMissing}}},
                    {"modelWallMs", tokensKnown ? Json(request.modelWallMs) : Json(nullptr)},
                    {"tasks", request.tasks},
                    {"t3Runs", request.taskRuns + request.sessionMessageRuns},
                    {"sessionMessageRuns", request.sessionMessageRuns},
                    {"skippedSessionWakes", request.skippedSessionWakes}};
        rows.push_back(std::move(row));
        ++bySource[request.source];
        for (const auto& [name, value] : std::initializer_list<std::pair<const char*, Id>>{
                 {"turns", request.turns},
                 {"modelCalls", request.modelCalls},
                 {"repairs", request.repairs},
                 {"toolCalls", request.toolCalls},
                 {"botToolUnits", request.botToolUnits},
                 {"t3Runs", request.taskRuns + request.sessionMessageRuns},
                 {"skippedSessionWakes", request.skippedSessionWakes}})
            metrics[name].push_back(value);
        if (tokensKnown) {
            metrics["inputTokens"].push_back(request.inputTokens);
            metrics["cachedInputTokens"].push_back(request.cachedInputTokens);
            metrics["outputTokens"].push_back(request.outputTokens);
            metrics["modelWallMs"].push_back(request.modelWallMs);
        }
        if (!completion.is_null()) metrics["completionSeconds"].push_back(completion.get<Id>());
    }
    Json summary = {{"requests", requests.size()}, {"bySource", bySource}};
    for (const auto* name : {"turns", "modelCalls", "repairs", "toolCalls", "botToolUnits", "inputTokens", "cachedInputTokens",
                             "outputTokens", "modelWallMs", "t3Runs", "skippedSessionWakes", "completionSeconds"})
        summary[name] = distribution(metrics[name]);
    summary["unattributedModelCalls"] = unattributedAttempts;
    snapshot.commit();
    return {{"since", since},
            {"summary", std::move(summary)},
            {"requests", std::move(rows)},
            {"missing",
             {"T3 Worker token usage", "time spent waiting for the model budget",
              "token totals of requests with a model call that recorded no usage",
              "completion time of requests that are still running or end without a reply"}}};
}
}
