#include "flock/task_control.hpp"
#include "flock/task_history.hpp"
#include "flock/task_list.hpp"
#include "flock/tasks.hpp"

#include "bot_lifecycle_storage.hpp"
#include "database.hpp"
#include "store_access.hpp"
#include "task_records.hpp"
#include "flock/decision_errors.hpp"
#include "flock/person.hpp"
#include "flock/policy.hpp"
#include "flock/store.hpp"
#include "flock/task.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace flockv0 {
namespace {
std::vector<TaskData> loadTasks(const TaskRecords& records, Statement rows) {
    std::vector<TaskData> result;
    while (rows.next()) result.push_back(records.load(rows.number(0)));
    return result;
}
}

Tasks::Tasks(Store& store) : database_(Database::of(store)), records_(StoreAccess::get(store).taskRecords) {}

bool Tasks::hasTask(Id id) const {
    std::lock_guard lock(database_.mutex);
    return database_.query("SELECT 1 FROM tasks WHERE id=?", {id}).next();
}

TaskData Tasks::task(Id id) const {
    std::lock_guard lock(database_.mutex);
    return records_.load(id);
}

TaskList::TaskList(Store& store) : database_(Database::of(store)), records_(StoreAccess::get(store).taskRecords) {}

std::vector<TaskData> TaskList::tasks(std::string_view bot, Id before, unsigned limit) const {
    std::lock_guard lock(database_.mutex);
    return loadTasks(records_, database_.query("SELECT id FROM tasks WHERE (?='' OR bot_id=?) AND (?=0 OR id<?) ORDER BY id DESC LIMIT ?",
                                               {bot, bot, before, before, std::clamp(limit, 1u, 200u)}));
}

// Work is active until no Session of it is running; the Bot, not a task state, decides when work is done. A request with no
// Session yet is active while the Bot's turn for it runs.
#define FLOCK_ACTIVE_WORK                                                                                                    \
    "t.state='open' AND (NOT EXISTS(SELECT 1 FROM task_sessions s WHERE s.task_id=t.id) AND EXISTS(SELECT 1 FROM "           \
    "conversation_turns c WHERE c.message_id=t.source_message_id AND c.status<>'done') OR EXISTS(SELECT 1 FROM task_sessions s" \
    " WHERE s.task_id=t.id AND s.status IN ('sending','running','question','unknown')))"
#define FLOCK_HISTORY_KINDS "('report','completed','cancelled','peer_completed','session_stopped','conversation_reply')"
std::vector<TaskData> TaskList::activeTasks(std::string_view bot) const {
    std::lock_guard lock(database_.mutex);
    return loadTasks(records_, database_.query("SELECT id FROM tasks t WHERE bot_id=? AND " FLOCK_ACTIVE_WORK " ORDER BY id DESC", {bot}));
}

std::map<std::string, std::vector<TaskData>> TaskList::activeTasksByBot() const {
    std::lock_guard lock(database_.mutex);
    std::map<std::string, std::vector<TaskData>> result;
    auto rows = database_.query("SELECT id,bot_id FROM tasks t WHERE " FLOCK_ACTIVE_WORK " ORDER BY id DESC");
    while (rows.next()) result[rows.string(1)].push_back(records_.load(rows.number(0)));
    return result;
}

TaskHistory::TaskHistory(Store& store) : database_(Database::of(store)), records_(StoreAccess::get(store).taskRecords) {}

std::vector<TaskData> TaskHistory::finishedTasks(std::string_view bot, Id before, unsigned limit) const {
    std::lock_guard lock(database_.mutex);
    return loadTasks(records_, database_.query("SELECT id FROM tasks t WHERE bot_id=? AND (?=0 OR id<?)"
                                               " AND NOT (" FLOCK_ACTIVE_WORK ") ORDER BY id DESC LIMIT ?",
                                               {bot, before, before, std::clamp(limit, 1u, 200u)}));
}

std::pair<Id, std::vector<TaskData>> TaskHistory::finishedTaskChangesSince(std::string_view bot, std::optional<Id> after) const {
    std::lock_guard lock(database_.mutex);
    auto newest = database_.query("SELECT coalesce(max(id),0) FROM journal WHERE kind IN " FLOCK_HISTORY_KINDS);
    newest.next();
    const auto through = newest.number(0);
    std::vector<TaskData> tasks;
    if (after && *after < through)
        tasks = loadTasks(records_, database_.query(R"SQL(
SELECT t.id FROM tasks t WHERE t.bot_id=?3 AND t.id IN (
  SELECT j.task_id FROM journal j WHERE j.kind IN )SQL" FLOCK_HISTORY_KINDS R"SQL( AND j.id>?1 AND j.id<=?2
  UNION SELECT s.id FROM journal j JOIN tasks s ON s.source_message_id=j.reply_to_message_id
  WHERE j.kind='conversation_reply' AND j.id>?1 AND j.id<=?2)
  AND NOT ()SQL" FLOCK_ACTIVE_WORK R"SQL()
)SQL",
                                                    {*after, through, bot}));
    return {through, std::move(tasks)};
}

Json TaskHistory::history(Id taskId, Id after, unsigned limit) const {
    std::lock_guard lock(database_.mutex);
    auto rows = database_.query(R"SQL(
SELECT j.id,j.task_id,j.time,j.kind,
  CASE WHEN input.message_id IS NULL THEN j.data
       ELSE json_patch(j.data,json_object('status',input.status)) END
FROM journal j LEFT JOIN conversation_input_status input ON input.message_id=j.id
WHERE j.task_id=? AND j.id>? ORDER BY j.id LIMIT ?
)SQL",
                                {taskId, after, std::clamp(limit, 1u, 200u)});
    Json result = Json::array();
    while (rows.next())
        result.push_back(
            {{"id", rows.number(0)}, {"taskId", rows.number(1)}, {"time", rows.number(2)}, {"kind", rows.string(3)}, {"data", rows.json(4)}});
    return result;
}

TaskControl::TaskControl(Store& store) : store_(store), database_(Database::of(store)) {}

TaskData TaskControl::cancel(const Person& actor, Id taskId) {
    auto& storage = StoreAccess::get(store_);
    std::lock_guard lock(database_.mutex);
    Transaction transaction(database_.db);
    auto task = storage.taskRecords.load(taskId);
    if (!Policy(store_).allows(actor, Action::bot_decide, task.botId)) throw AccessDenied{};
    if (!task.open()) throw DecisionUnavailable{};
    storage.taskRecords.cancel(task, {});
    storage.taskRecords.stopRuns(task.id, std::nullopt, storage.policyApprovals.now());
    transaction.commit();
    return task;
}
}
