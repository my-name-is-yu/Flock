#include "task_records.hpp"

#include "channel_delivery_queue.hpp"
#include "database.hpp"
#include "record_decode.hpp"
#include "task_context_storage.hpp"
#include "task_interaction_storage.hpp"
#include "flock/command.hpp"
#include "flock/limits.hpp"
#include "flock/t3.hpp"
#include "flock/types.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace flockv0 {
namespace {
using namespace std::literals;

constexpr std::array taskStates{
    std::pair{TaskState::open, "open"sv},
    std::pair{TaskState::completed, "completed"sv},
    std::pair{TaskState::cancelled, "cancelled"sv},
};

constexpr std::array sessionStatuses{
    std::pair{TaskSessionStatus::sending, "sending"sv},         std::pair{TaskSessionStatus::running, "running"sv},
    std::pair{TaskSessionStatus::question, "question"sv},       std::pair{TaskSessionStatus::finished, "finished"sv},
    std::pair{TaskSessionStatus::failed, "failed"sv},           std::pair{TaskSessionStatus::interrupted, "interrupted"sv},
    std::pair{TaskSessionStatus::unknown, "unknown"sv},
};

constexpr std::array commandTools{
    std::pair{CommandTool::delegate, "delegate"sv},
    std::pair{CommandTool::start_in_session, "start_in_session"sv},
    std::pair{CommandTool::follow_up, "follow_up"sv},
    std::pair{CommandTool::answer_session_question, "answer_session_question"sv},
    std::pair{CommandTool::message_session, "message_session"sv},
};

constexpr auto taskColumns = "id,bot_id,state,request,done_when,source_message_id,trigger_data,origin_environment_id,origin_thread_id,"
                             "origin_gateway_environment_id,origin_title,created_at,data";
constexpr auto sessionColumns = "id,name,environment_id,gateway_environment_id,project_id,thread_id,run_id,link,status,data";

Json taskData(const TaskData& task) {
    Json data = Json::object();
    if (task.requester) data["requester"] = *task.requester;
    if (task.sessionModel) data["sessionModel"] = {{"model", task.sessionModel->model}, {"providerInstanceId", task.sessionModel->providerInstanceId}};
    if (task.commit) data["commit"] = *task.commit;
    if (!task.attachments.empty()) data["attachments"] = attachmentRefsJson(task.attachments);
    if (!task.report.empty()) data["report"] = task.report;
    return data;
}

TaskSession readSession(const Statement& row, std::string_view taskId) {
    const RecordDecoder decoder("task_sessions", std::to_string(row.number(0)));
    TaskSession session{.id = row.number(0),
                        .name = row.string(1),
                        .environmentId = row.string(2),
                        .gatewayEnvironmentId = row.string(3),
                        .projectId = row.string(4),
                        .threadId = row.string(5),
                        .runId = row.string(6),
                        .link = row.string(7)};
    const auto status = taskSessionStatusFromName(row.string(8));
    if (!status) decoder.fail("status", "unknown Session status");
    session.status = *status;
    const auto data = decoder.parse(row.string(9));
    decoder.decodeClosed(data, [&](const Json& value, const RecordDecoder& field) {
        if (const auto question = field.find(value, "question"); question != value.end())
            session.question = field.nested("question").decodeClosed(*question, decodeQuestion);
        session.detail = field.optional<std::string>(value, "detail").value_or("");
        return 0;
    });
    (void)taskId;
    return session;
}

Json sessionData(const TaskSession& session) {
    Json data = Json::object();
    if (session.question) data["question"] = questionJson(*session.question);
    if (!session.detail.empty()) data["detail"] = session.detail;
    return data;
}
}

std::string_view taskStateName(TaskState state) {
    return enumName(taskStates, state);
}

std::optional<TaskState> taskStateFromName(std::string_view name) {
    return enumValue(taskStates, name);
}

std::string_view commandToolName(CommandTool tool) {
    return tool == CommandTool::none ? std::string_view{} : enumName(commandTools, tool);
}

std::optional<CommandTool> commandToolFromName(std::string_view name) {
    return enumValue(commandTools, name);
}

std::string_view taskSessionStatusName(TaskSessionStatus status) {
    return enumName(sessionStatuses, status);
}

std::optional<TaskSessionStatus> taskSessionStatusFromName(std::string_view name) {
    return enumValue(sessionStatuses, name);
}

std::string_view TaskData::displayState() const {
    if (!open()) return taskStateName(state);
    const auto has = [&](auto... statuses) {
        return std::ranges::any_of(sessions, [&](const TaskSession& session) { return ((session.status == statuses) || ...); });
    };
    if (has(TaskSessionStatus::question)) return "waiting";
    if (has(TaskSessionStatus::sending, TaskSessionStatus::running)) return "running";
    return sessions.empty() ? "queued" : "waiting";
}

bool TaskData::running() const {
    return std::ranges::any_of(sessions, &TaskSession::active);
}

const TaskSession* TaskData::session(Id id) const {
    const auto found = std::ranges::find(sessions, id, &TaskSession::id);
    return found == sessions.end() ? nullptr : &*found;
}

TaskSession* TaskData::session(Id id) {
    const auto found = std::ranges::find(sessions, id, &TaskSession::id);
    return found == sessions.end() ? nullptr : &*found;
}

Json taskSessionJson(const TaskSession& session) {
    Json view{{"sessionId", session.id},
              {"environmentId", session.environmentId},
              {"projectId", session.projectId},
              {"threadId", session.threadId},
              {"runId", session.runId},
              {"link", session.link},
              {"status", taskSessionStatusName(session.status)}};
    if (!session.name.empty()) view["name"] = session.name;
    if (!session.gatewayEnvironmentId.empty() && session.gatewayEnvironmentId != session.environmentId)
        view["gatewayEnvironmentId"] = session.gatewayEnvironmentId;
    if (session.question) view["question"] = questionJson(*session.question);
    if (!session.detail.empty()) view["detail"] = session.detail;
    return view;
}

Json taskJson(const TaskData& task) {
    Json sessions = Json::array();
    for (const auto& session : task.sessions) sessions.push_back(taskSessionJson(session));
    Json view{{"id", task.id},
              {"botId", task.botId},
              {"state", taskStateName(task.state)},
              {"running", task.running()},
              {"request", task.request},
              {"doneWhen", task.doneWhen},
              {"createdAt", task.createdAt},
              {"sessions", std::move(sessions)}};
    if (!task.report.empty()) view["report"] = task.report;
    if (task.sourceMessageId) view["sourceMessageId"] = *task.sourceMessageId;
    if (task.commit) view["commit"] = *task.commit;
    return view;
}

Json taskJson(const std::vector<TaskData>& tasks) {
    Json views = Json::array();
    for (const auto& task : tasks) views.push_back(taskJson(task));
    return views;
}

Json attachmentRefsJson(const std::vector<TaskAttachmentRef>& refs) {
    Json data = Json::array();
    for (const auto& ref : refs) data.push_back({{"messageId", ref.messageId}, {"attachmentId", ref.attachmentId}});
    return data;
}

std::vector<TaskAttachmentRef> decodeAttachmentRefs(const Json& data, const RecordDecoder& row) {
    std::vector<TaskAttachmentRef> refs;
    for (const auto& item : row.array(data))
        refs.push_back(row.nested(std::to_string(refs.size())).decodeClosed(item, [](const Json& value, const RecordDecoder& entry) {
            return TaskAttachmentRef{entry.get<Id>(value, "messageId"), entry.get<std::string>(value, "attachmentId")};
        }));
    return refs;
}

SessionOrigin decodeSessionOrigin(const Json& data, const RecordDecoder& row) {
    return {{row.get<std::string>(data, "environmentId"), row.get<std::string>(data, "threadId"),
             row.optional<std::string>(data, "gatewayEnvironmentId").value_or("")},
            row.get<std::string>(data, "title")};
}

Json sessionOriginJson(const SessionOrigin& origin) {
    Json data{{"environmentId", origin.target.environmentId}, {"threadId", origin.target.threadId}, {"title", origin.title}};
    if (!origin.target.gatewayEnvironmentId.empty()) data["gatewayEnvironmentId"] = origin.target.gatewayEnvironmentId;
    return data;
}

TaskReport decodeTaskReport(Id id, const Json& data) {
    TaskReport report{.id = id};
    report.sessionId = data.value("sessionId", Id{0});
    for (auto [field, key] : {std::pair{&report.name, "name"}, {&report.environmentId, "environmentId"}, {&report.threadId, "threadId"},
                              {&report.runId, "runId"}, {&report.link, "link"}, {&report.status, "status"}, {&report.text, "report"},
                              {&report.resultRunId, "resultRunId"}, {&report.itemId, "itemId"}, {&report.detail, "detail"}})
        *field = data.value(key, std::string{});
    report.truncated = data.value("truncated", false);
    return report;
}

Id TaskRecords::insert(TaskData& task) {
    Json origin = nullptr;
    database.exec(R"SQL(
INSERT INTO tasks(bot_id,state,request,done_when,source_message_id,trigger_data,origin_environment_id,origin_thread_id,
                  origin_gateway_environment_id,origin_title,created_at,data)
VALUES(?,?,?,?,?,?,?,?,?,?,?,?)
)SQL",
                  {task.botId, taskStateName(task.state), task.request, task.doneWhen,
                   task.sourceMessageId ? Json(*task.sourceMessageId) : Json(nullptr),
                   task.trigger ? Json(taskTriggerJson(*task.trigger).dump()) : Json(nullptr),
                   task.sessionOrigin ? Json(task.sessionOrigin->target.environmentId) : Json(nullptr),
                   task.sessionOrigin ? Json(task.sessionOrigin->target.threadId) : Json(nullptr),
                   task.sessionOrigin ? Json(task.sessionOrigin->target.gatewayEnvironmentId) : Json(nullptr),
                   task.sessionOrigin ? Json(task.sessionOrigin->title) : Json(nullptr), task.createdAt, taskData(task)});
    task.id = database.last();
    return task.id;
}

std::optional<TaskData> TaskRecords::find(Id id) const {
    auto row = database.query((std::string("SELECT ") + taskColumns + " FROM tasks WHERE id=?").c_str(), {id});
    if (!row.next()) return std::nullopt;
    const RecordDecoder decoder("tasks", std::to_string(id));
    TaskData task{.id = row.number(0), .botId = row.string(1), .request = row.string(3), .doneWhen = row.string(4)};
    const auto state = taskStateFromName(row.string(2));
    if (!state) decoder.fail("state", "unknown task state");
    task.state = *state;
    if (!row.null(5)) task.sourceMessageId = row.number(5);
    if (!row.null(6)) task.trigger = decoder.nested("trigger_data").decodeClosed(decoder.parse(row.string(6)), decodeTaskTrigger);
    if (!row.null(7))
        task.sessionOrigin = SessionOrigin{{row.string(7), row.string(8), row.null(9) ? std::string{} : row.string(9)}, row.string(10)};
    task.createdAt = row.number(11);
    const auto data = decoder.parse(row.string(12));
    decoder.decodeClosed(data, [&](const Json& value, const RecordDecoder& field) {
        task.requester = field.optional<std::string>(value, "requester");
        if (const auto model = field.find(value, "sessionModel"); model != value.end())
            task.sessionModel = field.nested("sessionModel").decodeClosed(*model, [](const Json& selection, const RecordDecoder& item) {
                return SessionModelSelection{item.get<std::string>(selection, "model"), item.get<std::string>(selection, "providerInstanceId")};
            });
        task.commit = field.optional<std::string>(value, "commit");
        if (const auto files = field.find(value, "attachments"); files != value.end())
            task.attachments = decodeAttachmentRefs(*files, field.nested("attachments"));
        task.report = field.optional<std::string>(value, "report").value_or("");
        return 0;
    });
    auto sessions = database.query((std::string("SELECT ") + sessionColumns + " FROM task_sessions WHERE task_id=? ORDER BY id").c_str(), {id});
    const auto taskId = std::to_string(id);
    while (sessions.next()) task.sessions.push_back(readSession(sessions, taskId));
    return task;
}

TaskData TaskRecords::load(Id id) const {
    auto task = find(id);
    if (!task) throw Conflict("Task does not exist");
    return std::move(*task);
}

void TaskRecords::save(const TaskData& task) {
    database.exec("UPDATE tasks SET state=?,request=?,done_when=?,source_message_id=?,data=? WHERE id=?",
                  {taskStateName(task.state), task.request, task.doneWhen,
                   task.sourceMessageId ? Json(*task.sourceMessageId) : Json(nullptr), taskData(task), task.id});
    for (const auto& session : task.sessions) saveSession(task.id, session);
}

TaskSession& TaskRecords::addSession(TaskData& task, TaskSession session) {
    database.exec(R"SQL(
INSERT INTO task_sessions(task_id,name,environment_id,gateway_environment_id,project_id,thread_id,run_id,link,status,data)
VALUES(?,?,?,?,?,?,?,?,?,?)
)SQL",
                  {task.id, session.name, session.environmentId, session.gatewayEnvironmentId, session.projectId, session.threadId,
                   session.runId, session.link, taskSessionStatusName(session.status), sessionData(session)});
    session.id = database.last();
    return task.sessions.emplace_back(std::move(session));
}

void TaskRecords::saveSession(Id task, const TaskSession& session) {
    database.exec(R"SQL(
UPDATE task_sessions SET name=?,environment_id=?,gateway_environment_id=?,project_id=?,thread_id=?,run_id=?,link=?,status=?,data=?
WHERE id=? AND task_id=?
)SQL",
                  {session.name, session.environmentId, session.gatewayEnvironmentId, session.projectId, session.threadId, session.runId,
                   session.link, taskSessionStatusName(session.status), sessionData(session), session.id, task});
}

void TaskRecords::recordRun(Id task, const TaskSession& session) {
    if (session.threadId.empty() || session.runId.empty()) return;
    database.exec("INSERT OR IGNORE INTO runs(task_id,session_id,environment_id,thread_id,run_id,link) VALUES(?,?,?,?,?,?)",
                  {task, session.id, session.environmentId, session.threadId, session.runId, session.link});
}

Id TaskRecords::recordInstruction(Id task, const TaskSession& session, std::string_view text, Id messageId) {
    Json data{{"sessionId", session.id}, {"environmentId", session.environmentId}, {"threadId", session.threadId},
              {"runId", session.runId},  {"text", bounded(text, limits::messages::maxBodyBytes)}};
    if (!session.name.empty()) data["name"] = session.name;
    return database.writeJournal(task, JournalKind::instruction_delivered, data, {.messageId = messageId});
}

Id TaskRecords::recordReport(Id task, const TaskSession& session, const Observation& observed) {
    const bool missing = observed.evidence == RunEvidence::Availability::ReportUnavailable;
    auto text = missing ? std::string{} : bounded(observed.report, limits::session_evidence::maxReportBytes);
    Json data{{"sessionId", session.id},
              {"environmentId", session.environmentId},
              {"threadId", session.threadId},
              {"runId", session.runId},
              {"link", session.link},
              {"status", observed.status.empty() ? std::string(taskSessionStatusName(session.status)) : observed.status},
              {"report", text},
              {"truncated", !missing && (observed.truncated || text.size() < observed.report.size())},
              {"resultRunId", observed.resultRunId},
              {"itemId", missing ? std::string{} : observed.itemId},
              {"detail", bounded(observed.detail, 2048)}};
    if (!observed.checkedCommit.empty()) data["checkedCommit"] = observed.checkedCommit;
    if (!session.name.empty()) data["name"] = session.name;
    const RunRef run{session.threadId, session.runId, session.link, session.gatewayEnvironmentId};
    const auto status = data.at("status").get<std::string>();
    return database.writeJournal(task, JournalKind::report, data,
                                 {.run = &run,
                                  .environmentId = session.environmentId,
                                  .resultRunId = observed.resultRunId,
                                  .status = status});
}

Id TaskRecords::complete(TaskData& task, std::string report) {
    task.state = TaskState::completed;
    task.report = std::move(report);
    save(task);
    const auto id = database.writeJournal(task.id, JournalKind::completed, {{"text", task.report}}, {});
    channelDeliveries.taskUpdate(task.id, id, task.report);
    return id;
}

Id TaskRecords::cancel(TaskData& task, std::string reason) {
    task.state = TaskState::cancelled;
    task.report = std::move(reason);
    for (auto& session : task.sessions)
        if (session.active()) session.status = TaskSessionStatus::interrupted;
    save(task);
    const auto id = database.writeJournal(task.id, JournalKind::cancelled, {{"text", task.report}}, {});
    channelDeliveries.taskUpdate(task.id, id, task.report.empty() ? "The task was cancelled." : task.report);
    return id;
}

void TaskRecords::stopRuns(Id task, std::optional<Id> session, Seconds now) {
    const Json selected = session ? Json(*session) : Json(nullptr);
    database.exec(R"SQL(
UPDATE session_message_waits SET notified=1,interrupt_at=coalesce(interrupt_at,?)
WHERE task_id=? AND run_finished=0 AND (? IS NULL OR task_session_id=?)
)SQL",
                  {now, task, selected, selected});
    database.exec(R"SQL(
UPDATE session_message_sends SET interrupt_at=coalesce(interrupt_at,?)
WHERE task_session_id IN (SELECT id FROM task_sessions WHERE task_id=? AND (? IS NULL OR id=?))
)SQL",
                  {now, task, selected, selected});
}

std::optional<TaskReport> TaskRecords::latestReport(Id task, Id session) const {
    auto row = database.query("SELECT id,data FROM journal WHERE task_id=? AND kind='report' AND "
                              "(?=0 OR json_extract(data,'$.sessionId')=?) ORDER BY id DESC LIMIT 1",
                              {task, session, session});
    if (!row.next()) return std::nullopt;
    return decodeTaskReport(row.number(0), row.json(1));
}

bool TaskRecords::unconfirmedSends(Id task) const {
    return database
        .query("SELECT 1 FROM session_message_sends s JOIN task_sessions ts ON ts.id=s.task_session_id "
               "WHERE ts.task_id=? AND s.interrupt_at IS NULL LIMIT 1",
               {task})
        .next();
}
}
