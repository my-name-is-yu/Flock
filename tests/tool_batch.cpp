#include "../src/tool_batch.hpp"
#include "property.hpp"
#include "support.hpp"
#include "../src/model_calls.hpp"
#include "flock/git_host.hpp"
#include "flock/workspace_tools.hpp"
#include "flock/decision.hpp"
#include "flock/json.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <set>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace flockv0;
using namespace flockv0::tool_batch;

namespace {
using flockv0::test::check;

Decision call(std::string_view tool, Json args = Json::object()) {
    return {std::string(tool), std::move(args), {}};
}

void classification() {
    using enum CallClass;
    const auto expect = [](CallClass expected, std::initializer_list<std::string_view> tools) {
        for (const auto tool : tools) check(classify(call(tool)) == expected, "Unexpected class for " + std::string(tool));
    };
    expect(parallel_read,
           {"read_result", "find_tasks", "flock_session_search", "read_tool_result", "expand_context", "list_secrets", "list_connections",
            "check_environment_readiness", "list_schedules", "workspace_read_file", "workspace_search", "web_search", "web_fetch",
            "mcp_discover", "mcp_read_resource", "skill_list", "skill_read", "inspect_attachment", "git_find_repos"});
    expect(gated_read, {"flock_session_events", "read_channel_attachment", "read_memory", "memory_history", "git_repo_info",
                        "git_pr_status", "git_commit_status", "git_read_ci_logs"});
    expect(exclusive, {"start_session",
                       "send_to_task",
                       "change_task",
                       "answer_task_question",
                       "record_task_blocker",
                       "withdraw_task_question",
                       "cancel_task",
                       "message_session",
                       "invite_bot",
                       "leave_session",
                       "interrupt_session",
                       "compact_conversation",
                       "continue_fresh_session",
                       "request_secret_input",
                       "request_bot_change",
                       "write_memory",
                       "revert_memory_edit",
                       "create_schedule",
                       "remove_schedule",
                       "create_reminder",
                       "create_trigger",
                       "channel_edit_message",
                       "channel_react",
                       "channel_send_attachment",
                       "publish_artifact",
                       "request_local_machine_connection",
                       "workspace_write_file",
                       "mcp_call_tool",
                       "git_open_pr",
                       "git_update_pr",
                       "git_request_review",
                       "git_submit_review",
                       "git_comment",
                       "unknown_tool"});
    expect(terminal, {"reply"});

    for (const auto action : {"list", "read", "list_comments"})
        check(classify(call("git_manage_issue", {{"action", action}})) == gated_read, "Git issue read must be gated");
    for (const auto action : {"create", "update", "invalid"})
        check(classify(call("git_manage_issue", {{"action", action}})) == exclusive, "Git issue write must be exclusive");
    check(classify(call("git_manage_issue")) == exclusive, "Missing Git action must default to exclusive");
}

void batchAdmission() {
    for (const auto& tool : botToolNames())
        check(batchRead(call(tool)) == (tool != "workspace_write_file" && tool != "mcp_call_tool"),
              "Incorrect Bot batch admission for " + tool);
    for (const auto tool : {"flock_session_search", "check_environment_readiness", "flock_session_events", "find_tasks", "read_result",
                            "list_schedules", "list_secrets", "list_connections", "read_tool_result", "read_memory", "memory_history"}) {
        const auto classification = classify(call(tool));
        check(batchRead(call(tool)) && (classification == CallClass::parallel_read || classification == CallClass::gated_read),
              "Incorrect conversation read batch admission for " + std::string(tool));
    }
    for (const auto& tool : gitTools()) check(!batchRead(call(tool)), "Git tool admitted to batching");
    for (const auto tool : {"expand_context", "message_session", "reply", "unknown_tool"})
        check(!batchRead(call(tool)), "Unexpected batch admission for " + std::string(tool));
}

using Steps = std::vector<StepCallIndexes>;

Steps plannedSteps(std::initializer_list<Decision> calls) {
    std::vector<ModelCall> checked;
    for (const auto& call : calls) checked.push_back({call, {}});
    return planSteps(checked);
}

void steps() {
    check(planSteps({}).empty(), "Empty batch produced steps");
    check(plannedSteps({call("flock_session_search"), call("check_environment_readiness")}) == Steps{{0, 1}},
          "Independent conversation reads must share a step");
    check(plannedSteps({call("workspace_write_file", {{"path", "src/./Readme"}}), call("workspace_read_file", {{"path", "src/README"}}),
                        call("workspace_read_file", {{"path", "src/README"}}), call("workspace_write_file", {{"path", "src/readme"}}),
                        call("workspace_read_file", {{"path", "src/other"}}), call("workspace_search", {{"query", "marker"}}),
                        call("check_environment_readiness"), call("workspace_read_file", {{"path", "src/readme"}}),
                        call("workspace_write_file", {{"path", "other"}})}) == Steps{{4, 6}, {0}, {1, 2}, {3}, {5, 7}, {8}},
          "Workspace reads must follow earlier conflicts while independent reads share the first step");
    check(plannedSteps({call("mcp_discover", {{"server", "a"}}), call("mcp_call_tool", {{"server", "a"}}),
                        call("mcp_call_tool", {{"server", "b"}}), call("mcp_read_resource", {{"server", "a"}}),
                        call("mcp_discover", {{"server", "b"}}), call("mcp_read_resource", {{"server", "c"}})}) ==
              Steps{{0, 5}, {1}, {2}, {3, 4}},
          "MCP calls must keep their order, and later reads on their servers must wait");
    check(plannedSteps({call("workspace_write_file"), call("workspace_read_file", {{"path", "ordered.txt"}}), call("reply")}) ==
              Steps{{0}, {1, 2}},
          "Invalid writes must reach validation before dependent reads, and replies must wait for model review");
}

// Regression property for 290a222: a workspace write or an MCP tool call could share a step with reads that depend on
// it, and a call with an invalid path made planning throw. For any batch, planning must not throw, the steps must cover
// every call exactly once, a changing call must run alone and in order, every call must run after each earlier call it
// conflicts with, and replies must wait in the last read step.
std::optional<std::string> foldedWorkspacePath(const Json& args) {
    if (!args.contains("path") || !args.at("path").is_string()) return std::nullopt;
    const auto& path = args.at("path").get_ref<const std::string&>();
    if (path.empty() || path.starts_with('/') || path.ends_with('/') || path.find('\0') != std::string::npos) return std::nullopt;
    std::string folded;
    std::size_t start = 0;
    while (start <= path.size()) {
        const auto end = std::min(path.find('/', start), path.size());
        const auto part = path.substr(start, end - start);
        if (part == "..") return std::nullopt;
        if (!part.empty() && part != ".") folded += (folded.empty() ? "" : "/") + part;
        start = end + 1;
    }
    for (auto& ch : folded) {
        if (static_cast<unsigned char>(ch) >= 128) return std::nullopt; // Unicode case folding is not modelled: assume a match.
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return folded;
}

bool referenceConflict(const Decision& a, const Decision& b) {
    if (a.tool.starts_with("workspace_") && b.tool.starts_with("workspace_") &&
        (a.tool == "workspace_write_file" || b.tool == "workspace_write_file")) {
        if (a.tool == "workspace_search" || b.tool == "workspace_search") return true;
        const auto left = foldedWorkspacePath(a.args), right = foldedWorkspacePath(b.args);
        return !left || !right || *left == *right;
    }
    return (a.tool == "mcp_call_tool" || b.tool == "mcp_call_tool") && a.args.contains("server") && b.args.contains("server") &&
           a.args.at("server") == b.args.at("server");
}

void stepsProperty() {
    test::forAll("tool batch steps respect conflicts", 3000, [](test::Gen& gen) {
        static const std::vector<std::string> tools = {
            "workspace_write_file", "workspace_read_file", "workspace_search", "mcp_call_tool", "mcp_read_resource", "mcp_discover",
            "find_tasks",           "read_memory",         "web_search",       "reply",         "start_session",        "write_memory"};
        static const std::vector<std::string> paths = {"a.txt",    "A.TXT",    "./a.txt", "dir/a.txt", "dir//a.txt", "Dir/./A.txt", "b",
                                                       "../a.txt", "/abs.txt", "dir/",    "",          "é.txt",      "É.TXT"};
        std::vector<ModelCall> calls;
        std::string described;
        for (auto count = gen.range(0, 10); count > 0; --count) {
            Decision decision{gen.pick(tools), Json::object(), {}};
            if (decision.tool.starts_with("workspace_") && gen.chance(0.9)) decision.args["path"] = gen.pick(paths);
            if (decision.tool.starts_with("mcp_") && gen.chance(0.9)) decision.args["server"] = std::string(1, "ab"[gen.range(0, 1)]);
            described += decision.tool + decision.args.dump() + " ";
            calls.push_back({decision, {}});
        }
        gen.note("calls", described);
        std::vector<StepCallIndexes> steps;
        try {
            steps = planSteps(calls);
        } catch (const std::exception& error) {
            throw std::logic_error(std::string("planning threw: ") + error.what());
        }
        std::vector<std::optional<std::size_t>> stepOf(calls.size());
        for (std::size_t step = 0; step < steps.size(); ++step) {
            check(!steps[step].empty(), "A planned step is empty");
            for (const auto index : steps[step]) {
                check(index < calls.size() && !stepOf[index], "A call is planned twice or does not exist");
                stepOf[index] = step;
            }
        }
        check(std::ranges::all_of(stepOf, [](const auto& step) { return step.has_value(); }), "A call was left out of the plan");
        std::optional<std::size_t> lastChangingStep, lastReadStep;
        for (std::size_t i = 0; i < calls.size(); ++i) {
            static const std::set<std::string, std::less<>> reads = {
                "workspace_read_file", "workspace_search", "mcp_read_resource", "mcp_discover", "find_tasks", "read_memory", "web_search"};
            const bool reply = calls[i].tool == "reply";
            const bool read = reads.contains(calls[i].tool);
            if (!reply && !read) {
                check(steps[*stepOf[i]].size() == 1, "A changing call shares its step");
                check(!lastChangingStep || *lastChangingStep < *stepOf[i], "Changing calls ran out of order");
                lastChangingStep = stepOf[i];
            }
            if (read) lastReadStep = std::max(lastReadStep.value_or(0), *stepOf[i]);
            for (std::size_t earlier = 0; earlier < i; ++earlier)
                if (referenceConflict(calls[earlier], calls[i]))
                    check(*stepOf[earlier] < *stepOf[i],
                          "Call " + std::to_string(i) + " runs no later than the conflicting call " + std::to_string(earlier));
        }
        for (std::size_t i = 0; i < calls.size(); ++i)
            if (calls[i].tool == "reply" && lastReadStep) check(stepOf[i] == lastReadStep, "A reply did not wait in the last read step");
    });
}

void approvalKeys() {
    check(turnCallKey(42, 3) == "turn/42/3", "Single-call approval key changed");
    check(turnCallKey(42, 3, 0) == "turn/42/3/0", "First indexed approval key changed");
    check(turnCallKey(42, 3, 2) == "turn/42/3/2", "Indexed approval keys must distinguish siblings");
}
}

int main() {
    try {
        classification();
        batchAdmission();
        steps();
        stepsProperty();
        approvalKeys();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
