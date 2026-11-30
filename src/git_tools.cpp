#include "flock/git_host.hpp"
#include "flock/limits.hpp"
#include "flock/json.hpp"
#include "flock/decision.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace flockv0 {
namespace {
struct Choice {
    const char* value;
    std::string_view operation = {};
};
struct Param {
    const char* name;
    const char* type;
    const char* description;
    bool required = true;
    std::vector<Choice> choices = {};
    bool writeOnly = false;
};
struct Tool {
    const char* description;
    std::string_view operation;
    std::vector<Param> params;
    // Offered on Git notification turns, for the watched repositories of the task.
    bool notification = false;
};

const std::vector<std::pair<std::string_view, Tool>>& specs() {
    static const std::vector<std::pair<std::string_view, Tool>> tools{
        {"git_find_repos",
         {"Find accessible repositories on the connected host.",
          "read",
          {{"query", "string", "Optional case-insensitive substring of owner/repo.", false},
           {"page", "integer", "Next repository page from the previous response.", false}}}},
        {"git_repo_info", {"Read repository details using repository:read.", "read", {}}},
        {"git_open_pr",
         {"Open or recover the task's PR using repository:pr and repository:read on a separate head repository. "
          "If the result is ambiguous, call again with the same branches and a verified candidate's prNumber to link it, "
          "or omit prNumber to check for candidates again. Set associateExisting and prNumber to watch an existing open "
          "PR for the task, such as one its Session opened; its branches must match exactly.",
          "pr",
          {{"baseRef", "string", "Exact base branch."},
           {"headRepo", "string", "Head owner/repo. Omit for the base repository.", false},
           {"headRef", "string", "Exact head branch."},
           {"title", "string", "Pull request title. Required unless associateExisting is true.", false},
           {"body", "string", "Pull request description.", false},
           {"draft", "boolean", "Open as a draft.", false},
           {"prNumber", "integer", "Exact PR to associate, or a verified candidate from the previous result.", false},
           {"associateExisting", "boolean", "Watch the existing open PR given by prNumber for this task.", false},
           {"newIntent", "boolean", "Set only when explicitly asked to create a replacement after the previous PR closed.", false}}}},
        {"git_update_pr",
         {"Update title, body, base branch or open/closed state using repository:pr.",
          "pr",
          {{"prNumber", "integer", "Exact PR number."},
           {"title", "string", "New title.", false},
           {"body", "string", "New description.", false},
           {"baseRef", "string", "New base branch.", false},
           {"state", "string", "New PR state.", false, {{"open"}, {"closed"}}}}}},
        {"git_pr_status",
         {"Read PR state and head commit using repository:read.", "read", {{"prNumber", "integer", "Exact PR number."}}, true}},
        {"git_commit_status",
         {"Read commit statuses and checks using repository:read.", "read", {{"sha", "string", "Full commit SHA."}}, true}},
        {"git_read_ci_logs",
         {"Read a bounded CI job log using repository:read. Check truncated before drawing conclusions.",
          "read",
          {{"jobId", "integer", "Exact CI job ID, for example from a webhook."},
           {"maxBytes", "integer", "Byte limit, 1 to 16384. Defaults to 8192.", false}},
          true}},
        {"git_request_review",
         {"Request reviewers on the task's PR using repository:pr.",
          "pr",
          {{"prNumber", "integer", "Exact PR number."}, {"reviewers", "array", "Git host usernames."}}}},
        {"git_submit_review",
         {"Submit a review using repository:review.",
          "review",
          {{"prNumber", "integer", "Exact PR number."},
           {"verdict", "string", "Review verdict.", true, {{"approve"}, {"request_changes"}, {"comment"}}},
           {"body", "string", "Review text. Required for comment and request_changes.", false}}}},
        {"git_comment",
         {"Create or edit a PR or issue comment. To edit or retry an edit, pass its exact commentId.",
          {},
          {{"target", "string", "Kind of object to comment on.", true, {{"pr", "pr"}, {"issue", "issues"}}},
           {"number", "integer", "Exact PR or issue number."},
           {"body", "string", "Comment text."},
           {"commentId", "integer", "Exact existing comment ID. Omit only to create a new comment.", false}}}},
        {"git_manage_issue",
         {"List/read issues and comments using repository:read. Create/update using repository:issues. Use git_comment to write comments.",
          {},
          {{"action",
            "string",
            "Issue action.",
            true,
            {{"list", "read"}, {"read", "read"}, {"list_comments", "read"}, {"create", "issues"}, {"update", "issues"}}},
           {"issueNumber", "integer", "Exact issue number for operations on a single issue.", false},
           {"title", "string", "Required to create. Optional to update.", false, {}, true},
           {"body", "string", "Issue description for create or update.", false, {}, true},
           {"state", "string", "State filter for list or new state for update.", false, {{"open"}, {"closed"}, {"all"}}},
           {"labels", "array", "Labels. For update, replaces the current list.", false, {}, true},
           {"assignees", "array", "Usernames. For update, replaces the current list.", false, {}, true},
           {"page", "integer", "Start at 1 and use nextPage to continue, even when items is empty.", false}}}},
    };
    return tools;
}

const Tool* findSpec(std::string_view name) {
    const auto& tools = specs();
    const auto tool = std::ranges::find_if(tools, [&](const auto& entry) { return entry.first == name; });
    return tool != tools.end() ? &tool->second : nullptr;
}

bool supportsRead(const Tool& spec) {
    return spec.operation == "read" || std::ranges::any_of(spec.params, [](const Param& param) {
               return std::ranges::any_of(param.choices, [](const Choice& choice) { return choice.operation == "read"; });
           });
}

}

const std::vector<std::string>& gitTools() {
    static const auto names = [] {
        std::vector<std::string> result;
        for (const auto& [name, spec] : specs()) result.emplace_back(name);
        std::ranges::sort(result);
        return result;
    }();
    return names;
}
bool isGitTool(std::string_view tool) {
    return findSpec(tool) != nullptr;
}

std::string_view gitOperation(const Decision& call) {
    const auto* spec = findSpec(call.tool);
    if (!spec) return {};
    if (!spec->operation.empty()) return spec->operation;
    for (const auto& param : spec->params) {
        const auto argument = call.args.find(param.name);
        if (argument == call.args.end()) continue;
        for (const auto& choice : param.choices)
            if (!choice.operation.empty() && *argument == choice.value) return choice.operation;
    }
    return {};
}

void appendReadOnlyGitTools(std::vector<std::string>& tools) {
    for (const auto& [name, spec] : specs())
        if (supportsRead(spec)) tools.emplace_back(name);
}

void appendGitNotificationTools(std::vector<std::string>& tools) {
    for (const auto& [name, spec] : specs())
        if (spec.notification) tools.emplace_back(name);
}

bool gitNotificationTool(std::string_view name) {
    const auto* spec = findSpec(name);
    return spec && spec->notification;
}

Json gitToolSchema(std::string_view name, bool readOnly) {
    const auto* spec = findSpec(name);
    if (!spec) throw std::out_of_range("Unknown Git tool");
    if (readOnly && !supportsRead(*spec)) throw std::out_of_range("Git tool does not support reading");
    Json properties{{"host", {{"type", "string"}, {"description", "Connected Git host, for example github.com."}}}};
    Json required = {"host"};
    if (name != "git_find_repos") {
        properties["repo"] = {{"type", "string"}, {"description", "Exact owner/repo from repository discovery."}};
        required.push_back("repo");
        properties["taskId"] = {{"type", "integer"}, {"minimum", 1}, {"description", "Task owned by this Bot. Required for mutations."}};
    }
    const auto taskIdPosition = required.size();
    auto readActions = Json::array();
    auto writeActions = Json::array();
    for (const auto& param : spec->params) {
        if (readOnly && param.writeOnly) continue;
        Json property{{"type", param.type}, {"description", param.description}};
        if (property["type"] == "integer") property["minimum"] = 1;
        if (property["type"] == "array") property["items"] = {{"type", "string"}};
        for (const auto& choice : param.choices) {
            if (readOnly && !choice.operation.empty() && choice.operation != "read") continue;
            property["enum"].push_back(choice.value);
            if (choice.operation == "read")
                readActions.push_back(choice.value);
            else if (!choice.operation.empty())
                writeActions.push_back(choice.value);
        }
        properties[param.name] = std::move(property);
        if (param.required) required.push_back(param.name);
    }
    const bool mayRead = spec->operation == "read" || !readActions.empty();
    if (!readOnly && spec->operation != "read") {
        properties["reason"] = {{"type", "string"},
                                {"minLength", 1},
                                {"maxLength", limits::model::maxDecisionReasonBytes},
                                {"description", "Briefly explain the evidence for making this Git change."}};
        if (!mayRead) required.push_back("reason");
    }
    if (properties.contains("taskId") && !mayRead) required.insert(required.begin() + taskIdPosition, "taskId");
    if (name == "git_read_ci_logs") properties["maxBytes"]["maximum"] = 16384;
    if (name == "git_manage_issue") properties["page"]["maximum"] = 10000;
    Json parameters{
        {"type", "object"}, {"properties", std::move(properties)}, {"required", std::move(required)}, {"additionalProperties", false}};
    if (!readOnly && name == "git_manage_issue") {
        Json writeRequired = {"reason", "taskId"};
        parameters["oneOf"] =
            Json::array({{{"properties", {{"action", {{"enum", std::move(readActions)}}}}}, {"not", {{"required", {"reason"}}}}},
                         {{"properties", {{"action", {{"enum", std::move(writeActions)}}}}}, {"required", std::move(writeRequired)}}});
    }
    const auto* description =
        readOnly && name == "git_manage_issue" ? "List or read issues and comments using repository:read." : spec->description;
    return {{"type", "function"}, {"name", name}, {"description", description}, {"strict", false}, {"parameters", std::move(parameters)}};
}
}
