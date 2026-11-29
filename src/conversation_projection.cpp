#include "workspace_internal.hpp"
#include "conversation_storage.hpp"
#include "flock/json.hpp"
#include "flock/secrets.hpp"

#include <algorithm>
#include <cstddef>
#include <cassert>
#include <map>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace flockv0::conversation_storage {
namespace {
// The production bridge embeds the context JSON in an input_text string.
constexpr std::size_t toolHistoryWireBytes = 768 * 1024;

// Counts what Json::dump would write without building the string. Every step of a turn sizes the whole tool history
// again, so allocating each entry's text made long turns spend most of their time here.
class WireByteCounter final : public nlohmann::detail::output_adapter_protocol<char> {
public:
    void write_character(char c) override { count(c); }
    void write_characters(const char* s, std::size_t length) override {
        for (std::size_t i = 0; i < length; ++i) count(s[i]);
    }
    std::size_t bytes = 0;
private:
    // dump already escaped control bytes; the outer string escapes its quotes and backslashes.
    void count(char c) { bytes += c == '"' || c == '\\' ? 2 : 1; }
};

std::size_t wireBytes(const Json& value) {
    const auto counter = std::make_shared<WireByteCounter>();
    nlohmann::detail::serializer<Json>(counter, ' ', Json::error_handler_t::replace).dump(value, false, false, 0);
    return counter->bytes;
}

using CallRef = std::pair<Id, Id>;
CallRef callRef(const Json& data) {
    return {integer(data, "step"), integer(data, "callIndex")};
}

Json omitted(const Json& entry) {
    const auto& source = entry.at("result");
    const auto& tool = entry.at("tool").get_ref<const std::string&>();
    Json result{{"evidenceOmitted", true}};
    for (const auto* key :
         {"ok", "notRun", "untrustedData", "accessRevoked", "unsupported", "cursorStale", "stale", "applied", "taskId", "waitId"}) {
        const auto value = source.find(key);
        if (value != source.end() && (value->is_boolean() || value->is_number_integer())) result[key] = *value;
    }
    for (const auto* key : {"delivery", "error"}) {
        const auto value = field(source, key);
        if (!value.empty()) result[key] = bounded(value, 128);
    }
    if (canRereadToolResult(tool)) result["resultRef"] = entry.at("_ref");
    Json compact{{"tool", tool}, {"step", entry.at("step")}, {"callIndex", entry.at("callIndex")}, {"result", std::move(result)}};
    if (tool == "expand_context" && wireBytes(entry.at("args")) <= 4096) {
        compact["args"] = entry.at("args");
        return compact;
    }
    compact["args"] = Json::object();
    if (!entry.at("args").empty()) compact["argumentsOmitted"] = true;
    return compact;
}

ToolHistoryCache::Projected measured(const Json& entry, const SecretRedactor& scrub) {
    ToolHistoryCache::Projected projected;
    auto full = scrub.record(entry);
    full["step"] = full.at("_ref").at("step");
    full["callIndex"] = full.at("_ref").at("callIndex");
    projected.compact = omitted(full);
    projected.compactBytes = wireBytes(projected.compact);
    full.erase("_ref");
    projected.fullBytes = wireBytes(full);
    projected.full = std::move(full);
    return projected;
}

#ifndef NDEBUG
bool sameProjection(const ToolHistoryCache::Projected& a, const ToolHistoryCache::Projected& b) {
    return a.full == b.full && a.compact == b.compact && a.fullBytes == b.fullBytes && a.compactBytes == b.compactBytes;
}
#endif
}

void ToolHistoryCache::reset(Id messageId, const Json& revision) {
    *this = {};
    messageId_ = messageId;
    revision_ = revision;
}

std::size_t ToolHistoryCache::add(Call call) {
    const auto index = calls_.size();
    byRef_.emplace(std::pair<Id, Id>{call.step, static_cast<Id>(call.callIndex)}, index);
    if (!call.live)
        call.placeholder = {{"tool", call.entry.at("tool")},
                            {"args", Json::object()},
                            {"result", Json::object()},
                            {keptCallKey, Json::array({index, index + 1})}};
    calls_.push_back(std::move(call));
    return index;
}

ToolHistoryCache::Projected& ToolHistoryCache::projected(std::size_t index, const Json& revision, const SecretRedactor& scrub) {
    if (projectedRevision_ != revision) {
        for (auto& call : calls_) call.projected.reset();
        projectedRevision_ = revision;
    }
    auto& call = calls_.at(index);
    if (call.live) throw std::logic_error("A live tool call has no kept projection");
    if (!call.projected || call.projected->lent) call.projected = measured(call.entry, scrub);
    // Debug builds check that the kept form is what measuring the call again gives.
    assert(sameProjection(*call.projected, measured(call.entry, scrub)));
    return *call.projected;
}

void ToolHistoryCache::lend(std::size_t index, std::size_t position, bool whole) {
    calls_.at(index).projected->lent = true;
    loans_.push_back({index, position, whole});
}

void ToolHistoryCache::reclaim(Json& turn) noexcept {
    for (const auto& loan : loans_) {
        if (!turn.is_array() || loan.position >= turn.size() || !calls_[loan.index].projected) continue;
        auto& projected = *calls_[loan.index].projected;
        (loan.whole ? projected.full : projected.compact) = std::move(turn[loan.position]);
        projected.lent = false;
    }
    loans_.clear();
}

bool liveToolCall(std::string_view tool, const Json& args, const Json& result) {
    if (args.is_object() && args.contains("docId")) return true;
    if (!result.is_object()) return true;
    if (result.contains("readAttachmentId") || result.contains("deliveryId")) return true;
    if (tool == "expand_context" || tool == "read_tool_result" || tool == "inspect_attachment" || tool == "flock_session_search" ||
        tool == "flock_session_events")
        return true;
    return isBotTool(tool) && result.value("untrustedData", false);
}

void projectToolHistory(Json& turn, const Json& redactionRevision, const SecretRedactor& scrub, ToolHistoryCache* cache) {
    // One item per tool call: a live entry of the turn, or a kept call that a placeholder stands for.
    struct Item {
        Json* live = nullptr;
        ToolHistoryCache::Projected* kept = nullptr;
        std::size_t index = 0;
    };
    std::vector<Item> items;
    if (cache) cache->beginLoans();
    for (auto& entry : turn) {
        const auto range = entry.find(keptCallKey);
        if (range == entry.end()) {
            items.push_back({.live = &entry});
            continue;
        }
        if (!cache) throw std::logic_error("A kept tool call needs its turn's history");
        for (auto index = range->at(0).get<std::size_t>(); index < range->at(1).get<std::size_t>(); ++index)
            items.push_back({.kept = &cache->projected(index, redactionRevision, scrub), .index = index});
    }
    // read_tool_result reads an earlier call of the turn. Live calls are few and indexed here; a kept call is found in
    // the history, and is earlier when its reference is smaller.
    std::map<CallRef, const Json*> sources;
    const auto source = [&](const CallRef& wanted, const CallRef& reader) -> const Json* {
        if (const auto live = sources.find(wanted); live != sources.end()) return live->second;
        if (!cache || !(wanted < reader)) return nullptr;
        const auto index = cache->find(wanted.first, wanted.second);
        if (!index || cache->calls().at(*index).live) return nullptr;
        return &cache->projected(*index, redactionRevision, scrub).full;
    };
    for (auto& item : items) {
        if (!item.live) continue;
        auto& entry = *item.live;
        const auto& tool = entry.at("tool");
        auto& result = entry.at("result");
        if (tool == "expand_context") {
            if (result.value("ok", false) &&
                (!entry.contains("_redactionRevision") || entry.at("_redactionRevision") != redactionRevision)) {
                result = {{"ok", false},
                          {"evidenceOmitted", true},
                          {"cursorStale", true},
                          {"error", "Redaction changed. Start a new expand_context read."}};
            }
            entry.erase("_redactionRevision");
        } else if (tool == "read_tool_result") {
            if (!result.value("ok", false)) continue;
            const auto* found = source(callRef(entry.at("args")), callRef(entry.at("_ref")));
            if (!found) {
                result = toolFailure("Tool result is unavailable");
                continue;
            }
            const auto& record = *found;
            result = {{"ok", true}, {"tool", record.at("tool")}, {"args", record.at("args")}, {"result", record.at("result")}};
            if (record.at("result").value("untrustedData", false)) result["untrustedData"] = true;
        } else {
            sources.emplace(callRef(entry.at("_ref")), &entry);
        }
    }

    // Every entry is first counted compact; then the newest entries that fit are counted whole. Only the chosen form
    // of each entry is built, and a kept call is lent rather than copied.
    std::vector<Json> compacts(items.size());
    std::vector<std::size_t> compactBytes(items.size());
    std::size_t used = 2;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (const auto* kept = items[i].kept) {
            compactBytes[i] = kept->compactBytes;
        } else {
            auto& entry = *items[i].live;
            entry["step"] = entry.at("_ref").at("step");
            entry["callIndex"] = entry.at("_ref").at("callIndex");
            compacts[i] = omitted(entry);
            compactBytes[i] = wireBytes(compacts[i]);
        }
        used += compactBytes[i] + 1;
    }
    std::vector<bool> whole(items.size());
    for (std::size_t i = items.size(); i > 0; --i) {
        const auto base = used - compactBytes[i - 1];
        std::size_t bytes = 0;
        if (const auto* kept = items[i - 1].kept) {
            bytes = kept->fullBytes;
        } else {
            auto& full = *items[i - 1].live;
            full.erase("_ref");
            bytes = wireBytes(full);
        }
        if (bytes <= toolHistoryWireBytes && base <= toolHistoryWireBytes - bytes) {
            used = base + bytes;
            whole[i - 1] = true;
        }
    }
    auto projection = Json::array();
    projection.get_ref<Json::array_t&>().reserve(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (auto* kept = items[i].kept) {
            projection.push_back(std::move(whole[i] ? kept->full : kept->compact));
            cache->lend(items[i].index, i, whole[i]);
        } else {
            projection.push_back(whole[i] ? std::move(*items[i].live) : std::move(compacts[i]));
        }
    }
    turn = std::move(projection);
}
}
