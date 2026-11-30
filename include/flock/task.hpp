#pragma once

#include "flock/session_ref.hpp"
#include "flock/task_attachment.hpp"
#include "flock/task_context.hpp"
#include "flock/task_interaction.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace flockv0 {
// A task is the Bot's record of work it handed to T3 Sessions. The Bot decides every next step.
enum class TaskState { open, completed, cancelled };

std::string_view taskStateName(TaskState);
std::optional<TaskState> taskStateFromName(std::string_view);

// What Flock last knew about one Session's Run. "sending" means the outcome of a send is not known yet.
enum class TaskSessionStatus { sending, running, question, finished, failed, interrupted, unknown };

std::string_view taskSessionStatusName(TaskSessionStatus);
std::optional<TaskSessionStatus> taskSessionStatusFromName(std::string_view);

struct TaskSession {
    std::int64_t id = 0;
    // The friendly destination name when a task runs on several environments.
    std::string name;
    std::string environmentId, gatewayEnvironmentId, projectId, threadId, runId, link;
    TaskSessionStatus status = TaskSessionStatus::sending;
    std::optional<Question> question{};
    std::string detail{};

    bool active() const {
        return status == TaskSessionStatus::sending || status == TaskSessionStatus::running || status == TaskSessionStatus::question;
    }
    SessionTarget target() const { return {environmentId, threadId, gatewayEnvironmentId == environmentId ? "" : gatewayEnvironmentId}; }
};

struct SessionModelSelection {
    std::string model, providerInstanceId;
};

struct TaskData {
    std::int64_t id = 0;
    TaskState state = TaskState::open;
    std::string botId, request, doneWhen;
    std::optional<std::int64_t> sourceMessageId{};
    std::optional<std::string> requester{};
    std::optional<TaskTrigger> trigger{};
    std::optional<SessionOrigin> sessionOrigin{};
    std::optional<SessionModelSelection> sessionModel{};
    std::optional<std::string> commit{};
    std::vector<TaskAttachmentRef> attachments{};
    // The closing report the Bot wrote, or why the task was cancelled.
    std::string report{};
    std::int64_t createdAt = 0;
    std::vector<TaskSession> sessions{};

    bool open() const { return state == TaskState::open; }
    bool running() const;
    // The five states a person sees: queued, running, waiting (for a person), completed and cancelled.
    std::string_view displayState() const;
    const TaskSession* session(std::int64_t id) const;
    TaskSession* session(std::int64_t id);
};

nlohmann::json taskSessionJson(const TaskSession&);
nlohmann::json taskJson(const TaskData&);
nlohmann::json taskJson(const std::vector<TaskData>&);
}
