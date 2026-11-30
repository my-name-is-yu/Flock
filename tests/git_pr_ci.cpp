#include "flock/bot_lifecycle.hpp"
#include "flock/conversation_intake.hpp"
#include "flock/task_history.hpp"
#include "flock/task_intake.hpp"
#include "fake_git.hpp"
#include "fake_git_sessions.hpp"
#include "flock/secret_ref.hpp"
#include "flock/tasks.hpp"
#include "flock/git_events.hpp"
#include "flock/conversations.hpp"
#include "flock/board_inbox.hpp"
#include "model.hpp"
#include "flock/decision.hpp"
#include "flock/json.hpp"
#include "flock/model.hpp"
#include "flock/model_error.hpp"
#include "flock/person.hpp"
#include "flock/policy_rules.hpp"
#include "flock/secret_requests.hpp"
#include "flock/runtime.hpp"
#include "flock/store.hpp"
#include "flock/task.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>

#include <fstream>
#include <iostream>
#include <map>
#include <sqlite3.h>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace git_fixture;

void testGitPrFollowup();

namespace {
constexpr auto fixtureReason = "Use the verified fixture evidence";

ModelTurn decodeCall(const Json& request, std::string_view tool, const Json& args) {
    const Json call{{"type", "function_call"}, {"namespace", "flock"}, {"status", "completed"}, {"name", tool}, {"arguments", args.dump()}};
    return app::responseDecision(Json::array({call}), request);
}

class Script final : public Model {
public:
    std::map<std::string, Decision> calls;
    Json results = Json::object();
    unsigned notifications = 0;
    bool openAfterSession = false;
    bool associateExisting = false;
    bool allowAmbiguousOpen = false;
    bool checkOriginatingSession = false;
    std::function<void()> onNotification;
    Id readJob = 81;
    std::string readRepo;
    std::function<void()> beforeTaskWait;
    std::function<Decision(const ModelInput&)> rawNotification;

    ModelTurn decide(const ModelInput& input) override {
        if (rawNotification && input.event.contains("gitEvent")) return {{rawNotification(input)}};
        auto request = app::responseRequest(input);
        auto next = choose(input);
        const auto operation = gitOperation(next);
        if (recordsTaskDecisionReason(next.tool) || (!operation.empty() && operation != "read")) next.args["reason"] = fixtureReason;
        return decodeCall(request, next.tool, next.args);
    }
private:
    Decision choose(const ModelInput& input) {
        const auto& event = input.event;
        const auto& steps = event.at("turn");
        if (event.contains("sessionWake")) {
            if (openAfterSession && steps.empty()) {
                auto args = openArgs();
                args["taskId"] = event.at("task").at("taskId");
                if (associateExisting) {
                    args.erase("title");
                    args.update({{"associateExisting", true}, {"prNumber", 1}});
                }
                return {"git_open_pr", std::move(args), {}};
            }
            if (!steps.empty() && steps.back().at("tool") == "git_open_pr") {
                results["session-pr"] = steps.back().at("result");
                if (!results["session-pr"].value("ok", false) && allowAmbiguousOpen &&
                    results["session-pr"].value("status", "") == "ambiguous")
                    return {"wait_for_event", {{"note", "Waiting for the PR operation to resolve"}, {"checkAgainAfterMinutes", 5}}, {}};
                if (!results["session-pr"].value("ok", false) && associateExisting)
                    return {"complete", {{"report", "The existing PR could not be safely associated."}}, "PR association was unavailable"};
                check(results["session-pr"].value("ok", false), "task PR open failed: " + results["session-pr"].dump());
            }
            if (!steps.empty() && steps.back().at("tool") != "git_open_pr") return {"reply", {{"text", "Waiting for review."}}, {}};
            if (openAfterSession) {
                if (beforeTaskWait) beforeTaskWait();
                return {"wait_for_event", {{"note", "Waiting for review"}, {"checkAgainAfterMinutes", 5}}, {}};
            }
            return {"complete", {{"report", "Change prepared and checked"}}, {}};
        }
        if (event.contains("gitEvent")) {
            const auto& gitEvent = event.at("gitEvent");
            if (steps.empty()) {
                ++notifications;
                if (onNotification) onNotification();
                check(input.task.contains("request") && input.task.contains("doneWhen") && input.history.empty(),
                      "Notification did not receive the owning task's context");
                if (checkOriginatingSession)
                    check(gitEvent.at("run").at("threadId") == "thread-project", "Webhook lost its originating Session");
                const std::vector<std::string> expected{"reply",           "read_tool_result", "git_pr_status", "git_commit_status",
                                                        "git_read_ci_logs", "no_reply",         "complete",      "wait_for_event",
                                                        "fix_pull_request"};
                check(input.tools == expected, "Webhook supplied unexpected tools or changed their order");
                if (gitEvent.at("jobId") == 81)
                    return {"git_read_ci_logs",
                            {{"host", gitEvent.at("host")},
                             {"repo", readRepo.empty() ? gitEvent.at("repo") : Json(readRepo)},
                             {"jobId", readJob},
                             {"maxBytes", 32}},
                            {}};
                return {"reply", {{"text", "Git notification received."}}, {}};
            }
            results["log"] = steps.at(0).at("result");
            if (results.at("log").value("ok", true) == false)
                return {"reply", {{"text", "Refused: " + results.at("log").value("error", std::string{})}}, {}};
            const auto& log = results.at("log").at("data");
            check(log.at("truncated") == true && log.at("text").get<std::string>().size() == 32, "CI excerpt is not explicitly bounded");
            return {"reply", {{"text", "CI failed. " + log.at("text").get<std::string>()}}, {}};
        }
        const auto name = event.at("text").get<std::string>();
        if (steps.empty()) return calls.at(name);
        results[name] = steps.at(0).at("result");
        return {"reply", {{"text", "Git tool result recorded"}}, {}};
    }
};

Json invoke(Store& store, Runtime& runtime, Script& model, std::string id, std::string tool, Json args) {
    model.calls.insert_or_assign(id, Decision{std::move(tool), std::move(args), {}});
    ConversationIntake(store).receive(localOwner, intake(), id, id);
    runtime.runConversations();
    if (!model.results.contains(id)) throw std::runtime_error("No result for " + id);
    return model.results.at(id);
}

Id startTask(Store& store, Runtime& runtime, Script& model, std::string key) {
    return invoke(store, runtime, model, std::move(key), "start_task", {{"request", "Ship the tested change"}}).at("taskId").get<Id>();
}

bool recordedMutationReason(const Json& history, std::string_view tool) {
    return std::ranges::any_of(history, [&](const Json& event) {
        if (event.at("kind") != "git_mutation") return false;
        const auto& data = event.at("data");
        const auto& result = data.at("result");
        return data.at("tool") == tool && result.value("status", "") == "pending" && result.value("reason", "") == fixtureReason;
    });
}

Json persistence(const std::filesystem::path& db, std::string_view operationId) {
    sqlite3* raw = nullptr;
    check(sqlite3_open_v2(db.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK, "could not read fixture database");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, sqlite3_close);
    sqlite3_stmt* stmt = nullptr;
    check(sqlite3_prepare_v2(raw,
                             "SELECT json_object('status',status,'refs',json_array(host,base_repo,base_ref,head_repo,head_ref),"
                             "'taskId',task_id,'botId',bot_id,'prNumber',pr_number) FROM git_pr_operations WHERE operation_id=?",
                             -1, &stmt, nullptr) == SQLITE_OK,
          "could not query PR operations");
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(stmt, sqlite3_finalize);
    sqlite3_bind_text(stmt, 1, operationId.data(), static_cast<int>(operationId.size()), SQLITE_TRANSIENT);
    check(sqlite3_step(stmt) == SQLITE_ROW, "PR operation was missing before the host call");
    return Json::parse(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)));
}

std::string watchedPrUrl(const std::filesystem::path& db) {
    sqlite3* raw = nullptr;
    check(sqlite3_open_v2(db.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK, "could not read fixture database");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, sqlite3_close);
    sqlite3_stmt* stmt = nullptr;
    check(sqlite3_prepare_v2(raw, "SELECT url FROM git_pr_watches", -1, &stmt, nullptr) == SQLITE_OK, "could not query PR watches");
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(stmt, sqlite3_finalize);
    check(sqlite3_step(stmt) == SQLITE_ROW, "no pull request is watched");
    std::string url = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
    check(sqlite3_step(stmt) == SQLITE_DONE, "more than one pull request is watched");
    return url;
}

unsigned watchedPrCount(const std::filesystem::path& db) {
    sqlite3* raw = nullptr;
    check(sqlite3_open_v2(db.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK, "could not read PR watches");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, sqlite3_close);
    sqlite3_stmt* stmt = nullptr;
    check(sqlite3_prepare_v2(raw, "SELECT count(*) FROM git_pr_watches", -1, &stmt, nullptr) == SQLITE_OK, "could not count PR watches");
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(stmt, sqlite3_finalize);
    check(sqlite3_step(stmt) == SQLITE_ROW, "could not read PR watch count");
    return static_cast<unsigned>(sqlite3_column_int(stmt, 0));
}

void deletePrWatch(const std::filesystem::path& db, std::string_view host, std::string_view repo, Id pr) {
    sqlite3* raw = nullptr;
    check(sqlite3_open_v2(db.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "could not open PR watches");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, sqlite3_close);
    sqlite3_stmt* stmt = nullptr;
    check(sqlite3_prepare_v2(raw, "DELETE FROM git_pr_watches WHERE host=? AND repo=? AND pr_number=?", -1, &stmt, nullptr) == SQLITE_OK,
          "could not prepare PR watch deletion");
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(stmt, sqlite3_finalize);
    sqlite3_bind_text(stmt, 1, host.data(), static_cast<int>(host.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, repo.data(), static_cast<int>(repo.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 3, pr);
    check(sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(raw) == 1, "could not delete the PR watch");
}

void setTaskState(const std::filesystem::path& db, Id task, std::string_view state) {
    sqlite3* raw = nullptr;
    check(sqlite3_open_v2(db.c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "could not open task state");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, sqlite3_close);
    sqlite3_stmt* stmt = nullptr;
    check(sqlite3_prepare_v2(raw, "UPDATE tasks SET state=? WHERE id=?", -1, &stmt, nullptr) == SQLITE_OK,
          "could not prepare task state update");
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(stmt, sqlite3_finalize);
    sqlite3_bind_text(stmt, 1, state.data(), static_cast<int>(state.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, task);
    check(sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(raw) == 1, "could not update task state");
}

void freshPrSchema() {
    TemporaryDirectory directory;
    const auto path = directory.path / "fresh.db";
    Store store(path);
    sqlite3* raw = nullptr;
    check(sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK, "could not open fresh database");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(raw, sqlite3_close);
    sqlite3_stmt* stmt = nullptr;
    const auto prepared = sqlite3_prepare_v2(raw, R"SQL(
SELECT NOT EXISTS (SELECT 1 FROM sqlite_schema WHERE name IN ('pr_review_items','git_review_receipts'))
   AND NOT EXISTS (SELECT 1 FROM pragma_table_info('journal') WHERE name='pr_review_item_id')
   AND EXISTS (SELECT 1 FROM pragma_table_info('git_pr_operations') WHERE name='candidates')
)SQL",
                                             -1, &stmt, nullptr);
    check(prepared == SQLITE_OK, "could not query fresh PR schema: " + std::string(sqlite3_errmsg(raw)));
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(stmt, sqlite3_finalize);
    check(sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) == 1, "Fresh DB has incorrect PR operation or journal storage");
}

void runner(bool associateExisting = false, bool updateCursorRace = false) {
    TemporaryDirectory directory;
    const auto path = directory.path / "state.db";
    auto host = std::make_shared<FakeHost>();
    Sessions sessions;
    Script script;
    script.openAfterSession = true;
    script.checkOriginatingSession = true;
    script.associateExisting = associateExisting;
    const auto prUrl = std::string("https://") + repositoryTarget + "/pull/1";
    if (associateExisting) {
        const GitRepository repo{hostName, repoName};
        host->prs.push_back({{{repo, repo, "main", "change"}, 1, prUrl, "", sha}, "Opened in T3", FakeHost::State::open});
    }
    const auto expectedNotifications = updateCursorRace ? 6U : 3U;
    std::string currentHeadSha = sha;
    Id task, other;
    {
        Store store(path);
        Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
        task = startTask(store, runtime, script, "ship");
        for (int i = 0; i < 8; ++i) runtime.tick();
        if (associateExisting) {
            check(Tasks(store).task(task).task.state == TaskState::completed,
                  "An unbound T3-created PR did not leave the task unassociated");
            check(script.results.at("session-pr").at("status") == "unassociated" && watchedPrCount(path) == 0 && host->createCalls == 0 &&
                      host->prReadCalls == 0 && host->hostCalls == 0,
                  "A matching unbound PR was attached or read from the host");
            return;
        }
        check(Tasks(store).task(task).task.state == TaskState::external_waiting,
              "Session-to-PR flow did not wait: " + TaskHistory(store).history(task).dump());
        check(host->createCalls == (associateExisting ? 0 : 1) && host->hostCalls == 0, "Unexpected write to the Git host");
        other = TaskIntake(store).submit(intake("other", "other-project"));
        check(script.results.at("session-pr").at("prNumber") == 1, "task did not receive the PR number");
        auto association = openArgs();
        association.erase("title");
        association.update({{"taskId", task}, {"prNumber", 1}, {"associateExisting", true}});
        const auto reused = invoke(store, runtime, script, "reuse-trusted-pr", "git_open_pr", association);
        check(reused.value("ok", false) && reused.value("status", "") == "associated" && reused.value("reused", false),
              "A trusted task-owned PR link was not reused");
        const GitPrTarget matchingTarget{{hostName, repoName}, {hostName, repoName}, "main", "change"};
        host->prs.push_back(
            {{matchingTarget, 2, "https://" + std::string(repositoryTarget) + "/pull/2", "", sha}, "Unbound PR", FakeHost::State::open});
        association["prNumber"] = 2;
        const auto rejected = invoke(store, runtime, script, "reject-unbound-pr", "git_open_pr", association);
        check(!rejected.value("ok", false) && rejected.value("status", "") == "unassociated" && watchedPrCount(path) == 1 &&
                  host->prReadCalls == 0,
              "A matching unbound PR was associated with the task");
        check(historyCount(store, task, "git_mutation") == 2, "PR operation history must include intent and result");
        check(recordedMutationReason(TaskHistory(store).history(task), "git_open_pr"), "PR creation lost its rationale in task history");
        if (updateCursorRace) {
            const std::string newSha(40, 'b');
            host->onPrStateUpdate = [&](std::string_view) {
                check(GitEvents(store).receiveGitWebhook(
                          {hostName, "ci-during-update", repoName, "ci", "completed", {}, sha, "CI during PR update", 81}),
                      "Old-head CI event during PR update was rejected");
                check(GitEvents(store).receiveGitWebhook(
                          {hostName, "new-ci-during-update", repoName, "ci", "completed", {}, newSha, "New-head CI during PR update", 81}),
                      "New-head CI event during PR update was rejected");
                host->result["headSha"] = newSha;
            };
            auto update = Json{{"host", hostName}, {"repo", repoName}, {"prNumber", 1}, {"state", "open"}, {"taskId", task}};
            check(invoke(store, runtime, script, "update-existing-watch", "git_update_pr", update).at("ok").get<bool>(),
                  "Existing PR update failed");
            for (int attempt = 0; attempt < 3; ++attempt) runtime.runConversations();
            currentHeadSha = newSha;
            check(script.notifications == 1 && historyCount(store, task, "git_webhook") == 1,
                  "Old-head CI was not delivered or an unconfirmed future head was inferred");
            check(GitEvents(store).receiveGitWebhook(
                      {hostName, "confirm-new-head", repoName, "pull_request", "synchronize", {1}, newSha, "Head synchronized", 0}),
                  "Could not confirm the new PR head");
            for (int attempt = 0; attempt < 3; ++attempt) runtime.runConversations();
            check(script.notifications == 3 && historyCount(store, task, "git_webhook") == 3,
                  "A confirmed new head did not release its pending CI event");
        }
        check(historyCount(store, task, "report") == 1, "Session result missing");
        check(Inbox(store).inbox(localOwner, "owner").empty(), "Opening a PR appeared in Needs you");
        check(GitEvents(store).receiveGitWebhook(
                  {hostName, "ci-before-restart", repoName, "ci", "completed", {1}, currentHeadSha, "test job failed", 81}),
              "CI event was rejected before restart");
        check(script.notifications <= (updateCursorRace ? 3U : 0U) && historyCount(store, task, "git_webhook") == script.notifications,
              "Webhook delivery ran unexpectedly during intake");
    }
    {
        Store store(path);
        const auto otherHistory = TaskHistory(store).history(other);
        Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
        check(!GitEvents(store).receiveGitWebhook(
                  {hostName, "ci-before-restart", "org/other", "ci", "completed", {2}, sha, "changed duplicate", 81}),
              "same host and delivery ID inserted twice");
        check(GitEvents(store).receiveGitWebhook({hostName, "wrong-pr", repoName, "ci", "completed", {2}, sha, "wrong PR", 81}),
              "unmatched webhook was not recorded");
        check(GitEvents(store).receiveGitWebhook({hostName, "wrong-repo", "org/other", "ci", "completed", {1}, sha, "wrong repo", 81}),
              "unmatched repository event was not recorded");
        for (int i = 0; i < 3; ++i) runtime.runConversations();
        check(script.notifications == (updateCursorRace ? 4U : 1U) && host->logCalls == (updateCursorRace ? 3 : 1) &&
                  historyCount(store, task, "git_webhook") == (updateCursorRace ? 4U : 1U),
              "CI event did not wake exactly the persistent PR owner: notifications=" + std::to_string(script.notifications) +
                  ", logs=" + std::to_string(host->logCalls) + ", history=" + std::to_string(historyCount(store, task, "git_webhook")));
        check(TaskHistory(store).history(other) == otherHistory &&
                  Conversations(store).conversation("other").dump().find("CI failed") == std::string::npos,
              "unrelated task was woken");
        check(TaskHistory(store).history(task).dump().find("CI failed. linker: missing symbol") != std::string::npos,
              "CI report is missing from the owning task");
        check(GitEvents(store).receiveGitWebhook({hostName, "review", repoName, "review", "submitted", {1}, sha, "Approved", 0}),
              "review rejected");
        check(
            GitEvents(store).receiveGitWebhook({hostName, "scan", repoName, "code_scan", "appeared", {}, currentHeadSha, "Scan result", 0}),
            "scan rejected");
        runtime.runConversations();
        runtime.runConversations();
        check(Inbox(store).inbox(localOwner, "owner").empty() && Inbox(store).decisionHistory(localOwner, "owner").empty(),
              "Review or code scanning appeared in Needs you or History");
        const auto delivered = historyCount(store, task, "git_webhook");
        check(script.notifications == expectedNotifications && delivered == expectedNotifications,
              "webhooks were delivered more than once: notifications=" + std::to_string(script.notifications) +
                  ", history=" + std::to_string(delivered) + ", expected=" + std::to_string(expectedNotifications));

        if (!updateCursorRace) {
            const auto sibling = TaskIntake(store).submit(intake());
            auto args = openArgs("sibling-change");
            args["taskId"] = sibling;
            check(invoke(store, runtime, script, "watch-sibling", "git_open_pr", args).at("prNumber") == 3,
                  "Could not create a second watch at the same commit");
            check(GitEvents(store).receiveGitWebhook({hostName, "shared-commit", repoName, "ci", "completed", {}, sha, "Shared SHA", 81}),
                  "CI event with a shared SHA was not saved");
            runtime.runConversations();
            check(script.notifications == expectedNotifications && historyCount(store, sibling, "git_webhook") == 0,
                  "A SHA-only CI event woke a task without an unambiguous watch");
        }
    }
}

void trustedReceiptAssociation() {
    TemporaryDirectory directory;
    const auto path = directory.path / "state.db";
    auto host = std::make_shared<FakeHost>();
    Sessions sessions;
    Script script;
    script.openAfterSession = true;
    Store store(path);
    Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
    const auto task = startTask(store, runtime, script, "ship");
    for (int i = 0; i < 8; ++i) runtime.tick();
    check(Tasks(store).task(task).task.state == TaskState::external_waiting && watchedPrCount(path) == 1,
          "Trusted PR receipt fixture did not create its initial watch");
    deletePrWatch(path, hostName, repoName, 1);
    check(GitEvents(store).receiveGitWebhook(
              {hostName, "advance-before-restoration", repoName, "ci", "completed", {99}, sha, "Unmatched cursor advance", 0}),
          "Could not advance the webhook cursor before restoring the watch");
    const std::string newSha(40, 'b');
    host->prs.front().pr.headSha = newSha;
    host->onPrRead = [&] {
        check(
            GitEvents(store).receiveGitWebhook({hostName, "old-head-during-read", repoName, "ci", "completed", {}, sha, "Old-head CI", 81}),
            "Could not enqueue old-head CI during PR association");
        check(GitEvents(store).receiveGitWebhook(
                  {hostName, "new-head-during-read", repoName, "ci", "completed", {}, newSha, "New-head CI", 81}),
              "Could not enqueue new-head CI during PR association");
    };

    auto args = openArgs();
    args.erase("title");
    args.update({{"taskId", task}, {"prNumber", 1}, {"associateExisting", true}});
    const auto associated = invoke(store, runtime, script, "restore-trusted-pr", "git_open_pr", args);
    check(associated.value("ok", false) && associated.value("status", "") == "associated" && !associated.value("reused", false) &&
              host->prReadCalls == 1 && watchedPrCount(path) == 1,
          "A trusted receipt without a watch did not restore its PR association");
    for (int attempt = 0; attempt < 3; ++attempt) runtime.runConversations();
    check(script.notifications == 1 && historyCount(store, task, "git_webhook") == 1,
          "Receipt restoration overwrote the earlier head seen during the PR read");
    check(GitEvents(store).receiveGitWebhook(
              {hostName, "confirm-associated-head", repoName, "pull_request", "synchronize", {1}, newSha, "Head synchronized", 0}),
          "Could not confirm the associated PR head");
    for (int attempt = 0; attempt < 3; ++attempt) runtime.runConversations();
    check(script.notifications == 3 && historyCount(store, task, "git_webhook") == 3,
          "An explicit association head transition did not release the queued CI event");
}

void recoveredHeadCursor() {
    TemporaryDirectory directory;
    const auto path = directory.path / "state.db";
    auto host = std::make_shared<FakeHost>();
    host->create = FakeHost::Create::lostResponse;
    Sessions sessions;
    Script script;
    script.openAfterSession = true;
    script.allowAmbiguousOpen = true;
    Store store(path);
    Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
    const auto task = startTask(store, runtime, script, "ship");
    for (int i = 0; i < 8; ++i) runtime.tick();
    check(Tasks(store).task(task).task.state == TaskState::external_waiting &&
              script.results.at("session-pr").value("status", "") == "ambiguous",
          "Lost-create fixture did not keep its task waiting");

    check(GitEvents(store).receiveGitWebhook({hostName, "before-watch", repoName, "ci", "completed", {99}, sha, "Before watch", 81}),
          "Could not advance the webhook cursor before update");
    const auto update = Json{{"host", hostName}, {"repo", repoName}, {"prNumber", 1}, {"state", "open"}, {"taskId", task}};
    const auto attached = invoke(store, runtime, script, "attach-after-lost-create", "git_update_pr", update);
    check(attached.value("watchAttached", false), "PR update did not attach the existing watch");

    const std::string newSha(40, 'b');
    host->prs.front().pr.headSha = newSha;
    check(GitEvents(store).receiveGitWebhook(
              {hostName, "new-head-before-recovery", repoName, "ci", "completed", {}, newSha, "New-head CI", 81}),
          "Could not enqueue CI for the advanced head");
    runtime.runConversations();
    check(script.notifications == 0, "An unknown new head was delivered before recovery");

    auto args = openArgs();
    args["taskId"] = task;
    const auto recovered = invoke(store, runtime, script, "recover-after-update", "git_open_pr", args);
    check(recovered.value("status", "") == "created" && recovered.value("prNumber", 0) == 1, "The existing PR operation did not recover");
    for (int attempt = 0; attempt < 3; ++attempt) runtime.runConversations();
    check(script.notifications == 0 && historyCount(store, task, "git_webhook") == 0,
          "Recovery inferred a new head from an ordinary PR read");
    check(GitEvents(store).receiveGitWebhook(
              {hostName, "confirm-recovered-head", repoName, "pull_request", "synchronize", {1}, newSha, "Head synchronized", 0}),
          "Could not confirm the recovered PR head");
    for (int attempt = 0; attempt < 3; ++attempt) runtime.runConversations();
    check(script.notifications == 2 && historyCount(store, task, "git_webhook") == 2,
          "An explicit recovered-head transition did not release the queued CI event");
}

void invalidWebhookMetadata() {
    TemporaryDirectory directory;
    Store store(directory.path / "state.db");
    const GitWebhook valid{hostName, "metadata", repoName, "ci", "completed", {1}, sha, "Finished"};
    const auto rejects = [&](std::string_view name, auto change) {
        auto event = valid;
        change(event);
        bool invalid = false;
        try {
            GitEvents(store).receiveGitWebhook(event);
        } catch (const std::invalid_argument&) {
            invalid = true;
        }
        check(invalid, "Accepted webhook with " + std::string(name));
    };
    rejects("an invalid digest", [](auto& event) { event.payloadDigest = std::string(64, 'g'); });
    rejects("an unknown kind", [](auto& event) { event.kind = "other"; });
    rejects("a negative job ID", [](auto& event) { event.jobId = -1; });
    rejects("an invalid head SHA", [](auto& event) { event.headSha = std::string(40, 'g'); });
    rejects("an invalid PR number", [](auto& event) { event.prNumbers = {0}; });
    rejects("no PR number or head SHA", [](auto& event) {
        event.prNumbers.clear();
        event.headSha.clear();
    });
    check(GitEvents(store).receiveGitWebhook(valid), "Rejected valid webhook metadata");
}

void ordinaryHeadSnapshotDoesNotBackfillShaOnlyEvent() {
    TemporaryDirectory directory;
    const auto path = directory.path / "state.db";
    auto host = std::make_shared<FakeHost>();
    Sessions sessions;
    Script script;
    script.openAfterSession = true;
    Store store(path);
    Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
    const auto task = startTask(store, runtime, script, "ship");
    for (int i = 0; i < 8; ++i) runtime.tick();
    check(Tasks(store).task(task).task.state == TaskState::external_waiting, "PR watch fixture did not start");

    const std::string laterSha(40, 'b');
    check(GitEvents(store).receiveGitWebhook({hostName, "early-later-head-ci", repoName, "ci", "completed", {}, laterSha, "Early CI", 81}),
          "Could not enqueue SHA-only CI before the PR reached that head");
    host->result["headSha"] = laterSha;
    const auto update = Json{{"host", hostName}, {"repo", repoName}, {"prNumber", 1}, {"state", "open"}, {"taskId", task}};
    check(invoke(store, runtime, script, "observe-later-head", "git_update_pr", update).at("ok").get<bool>(),
          "Could not record the ordinary PR read snapshot");
    runtime.runConversations();
    check(script.notifications == 0 && historyCount(store, task, "git_webhook") == 0,
          "A later ordinary PR snapshot retroactively matched an earlier SHA-only CI event");

    check(GitEvents(store).receiveGitWebhook(
              {hostName, "confirmed-later-head", repoName, "pull_request", "synchronize", {1}, laterSha, "Head synchronized", 0}),
          "Could not confirm the PR head transition");
    runtime.runConversations();
    check(script.notifications == 2 && historyCount(store, task, "git_webhook") == 2,
          "An explicit head synchronization did not release the queued CI and sync events");
}

void nonmatchingSnapshotKeepsShaOnlyCiWithOtherWatch() {
    TemporaryDirectory directory;
    Store store(directory.path / "state.db");
    auto host = std::make_shared<FakeHost>();
    Sessions sessions;
    Script script;
    Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
    const auto first = TaskIntake(store).submit(intake());
    auto args = openArgs();
    args["taskId"] = first;
    const auto firstOpen = invoke(store, runtime, script, "watch-first-at-old-head", "git_open_pr", args);
    check(firstOpen.value("prNumber", 0) == 1, "Could not create the old-head watch: " + firstOpen.dump());

    const std::string secondHead(40, 'b');
    const std::string interveningHead(40, 'c');
    host->createHeadSha = secondHead;
    const auto second = TaskIntake(store).submit(intake());
    args = openArgs("second-change");
    args["taskId"] = second;
    const auto secondOpen = invoke(store, runtime, script, "watch-second-at-ci-head", "git_open_pr", args);
    check(secondOpen.value("prNumber", 0) == 2, "Could not create the matching-head watch: " + secondOpen.dump());
    setTaskState(directory.path / "state.db", second, "deciding");

    check(GitEvents(store).receiveGitWebhook(
              {hostName, "ci-before-conflicting-read", repoName, "ci", "completed", {}, secondHead, "Second-head CI", 81}),
          "Could not enqueue the SHA-only CI event");
    check(GitEvents(store).receiveGitWebhook(
              {hostName, "advance-before-conflicting-read", repoName, "ci", "completed", {99}, sha, "Unmatched cursor advance", 0}),
          "Could not advance the webhook cursor");
    host->result["headSha"] = interveningHead;
    const auto update = Json{{"host", hostName}, {"repo", repoName}, {"prNumber", 1}, {"state", "open"}, {"taskId", first}};
    check(invoke(store, runtime, script, "record-intervening-head", "git_update_pr", update).value("ok", false),
          "Could not record the intervening ordinary head snapshot");
    check(GitEvents(store).receiveGitWebhook(
              {hostName, "sync-back-to-ci-head", repoName, "pull_request", "synchronize", {1}, secondHead, "Synced old head", 0}),
          "Could not enqueue the later head synchronization");
    setTaskState(directory.path / "state.db", second, "external_waiting");
    for (int attempt = 0; attempt < 3; ++attempt) runtime.runConversations();

    check(historyCount(store, first, "git_webhook") == 1 && historyCount(store, second, "git_webhook") == 1,
          "A later synchronization crossed an intervening head snapshot instead of delivering CI only to its watch: first=" +
              std::to_string(historyCount(store, first, "git_webhook")) +
              ", second=" + std::to_string(historyCount(store, second, "git_webhook")));
}

void webhookHeadPeriods() {
    TemporaryDirectory directory;
    Store store(directory.path / "state.db");
    auto host = std::make_shared<FakeHost>();
    Script script;
    Sessions sessions;
    Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
    const auto first = TaskIntake(store).submit(intake());
    auto args = openArgs();
    args["taskId"] = first;
    check(invoke(store, runtime, script, "watch-first", "git_open_pr", args).at("prNumber") == 1, "could not create first watch");

    const std::string newSha(40, 'b');
    check(GitEvents(store).receiveGitWebhook({hostName, "original-job", repoName, "ci", "completed", {}, sha, "Original head", 0}),
          "could not enqueue original job");
    check(GitEvents(store).receiveGitWebhook({hostName, "early-job", repoName, "ci", "completed", {}, newSha, "New head", 0}),
          "could not enqueue early job");
    runtime.runConversations();
    check(historyCount(store, first, "git_webhook") == 1, "Early job was routed before synchronization");
    check(GitEvents(store).receiveGitWebhook({hostName, "queued-old-job", repoName, "ci", "completed", {}, sha, "Queued old job", 0}),
          "could not enqueue a job before synchronization");
    check(GitEvents(store).receiveGitWebhook({hostName, "first-sync", repoName, "pull_request", "synchronize", {1}, newSha, "New head", 0}),
          "could not enqueue synchronization");

    const auto second = TaskIntake(store).submit(intake());
    args = openArgs("other-change");
    args["taskId"] = second;
    check(invoke(store, runtime, script, "watch-second", "git_open_pr", args).at("prNumber") == 2, "could not create second watch");
    check(historyCount(store, first, "git_webhook") == 4, "The old or early job was lost across synchronization");
    check(GitEvents(store).receiveGitWebhook({hostName, "reused-head-job", repoName, "ci", "completed", {}, sha, "Reused head", 0}),
          "could not enqueue job on reused head");
    runtime.runConversations();
    check(historyCount(store, first, "git_webhook") == 4 && historyCount(store, second, "git_webhook") == 1,
          "A superseded head prevented the current watch from receiving a SHA-only job");
    check(GitEvents(store).receiveGitWebhook(
              {hostName, "return-to-head", repoName, "pull_request", "synchronize", {1}, sha, "Original head", 0}),
          "could not enqueue return to original head");
    runtime.runConversations();
    check(historyCount(store, first, "git_webhook") == 5 && historyCount(store, second, "git_webhook") == 1,
          "A SHA-only delivery was routed again when another watch moved to the same head");
}

void pausedGitNotifications() {
    TemporaryDirectory directory;
    const auto path = directory.path / "state.db";
    auto host = std::make_shared<FakeHost>();
    Script script;
    script.openAfterSession = true;
    Sessions sessions;
    Id task;
    {
        Store store(path);
        Runtime runtime(store, script, sessions, {}, options(host));
        task = startTask(store, runtime, script, "ship");
        for (int i = 0; i < 8; ++i) runtime.tick();
        check(Tasks(store).task(task).task.state == TaskState::external_waiting && host->createCalls == 1,
              "Git notification fixture did not start its watch");
        BotLifecycle(store).setBotPaused(localOwner, "owner", true);
        runtime.tick();
        check(Tasks(store).task(task).task.state == TaskState::cancelled, "Pausing the Bot did not cancel its waiting task");
        check(GitEvents(store).receiveGitWebhook({hostName, "paused-delivery", repoName, "comment", "created", {1}, sha, "Paused", 0}),
              "Paused delivery was not acknowledged");
        runtime.runConversations();
        check(script.notifications == 0 && historyCount(store, task, "git_webhook") == 0, "A Git webhook woke a paused Bot");
        check(GitEvents(store).receiveGitWebhook({hostName, "paused-backlog", repoName, "ci", "completed", {}, sha, "Backlog", 0}),
              "Paused backlog delivery was not acknowledged");
    }
    {
        Store restarted(path);
        Runtime runtime(restarted, script, sessions, {}, options(host));
        BotLifecycle(restarted).setBotPaused(localOwner, "owner", false);
        runtime.runConversations();
        check(script.notifications == 0 && historyCount(restarted, task, "git_webhook") == 0,
              "Resume backfilled a Git webhook received during the pause");
        check(GitEvents(restarted).receiveGitWebhook({hostName, "after-resume", repoName, "ci", "completed", {}, sha, "Active", 0}),
              "New delivery was not acknowledged");
        runtime.runConversations();
        check(script.notifications == 0 && historyCount(restarted, task, "git_webhook") == 0,
              "A webhook woke the cancelled task after its Bot resumed");
    }
}

void webhookDeliveryResumesAfterAnIdlePoll() {
    TemporaryDirectory directory;
    const auto path = directory.path / "state.db";
    Store store(path), receiver(path);
    auto host = std::make_shared<FakeHost>();
    Script script;
    script.openAfterSession = true;
    Sessions sessions;
    Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
    const auto task = startTask(store, runtime, script, "ship");
    host->inspect = [&](const GitContext&, const GitOpenPr&) {
        check(GitEvents(receiver).receiveGitWebhook({hostName, "early-ci", repoName, "ci", "completed", {}, sha, "Early head", 0}),
              "Could not receive a webhook while the PR was opening");
    };
    script.beforeTaskWait = [&] {
        check(historyCount(store, task, "git_webhook") == 0, "An early event was delivered before the waiting decision");
    };
    for (int i = 0; i < 8; ++i) runtime.tick();
    runtime.runConversations();
    check(historyCount(store, task, "git_webhook") == 1, "A new watch did not receive the previously unmatched event");
    runtime.runConversations();

    constexpr unsigned queued = 101;
    for (unsigned i = 0; i < queued; ++i)
        check(GitEvents(receiver).receiveGitWebhook(
                  {hostName, "queued-" + std::to_string(i), repoName, "ci", "completed", {1}, sha, "Queued job", 0}),
              "Could not receive a webhook on another connection");
    for (int i = 0; i < 3; ++i) runtime.runConversations();
    check(historyCount(store, task, "git_webhook") == queued + 1, "Delivery lost or repeated events across connections or batches");
}

void selectCandidateInSameTurn() {
    class CandidateModel final : public Model {
    public:
        Script fallback;
        FakeHost& host;
        Json args = openArgs();
        std::string linkedUrl;
        unsigned calls = 0;

        explicit CandidateModel(FakeHost& host) : host(host) {}
        ModelTurn decide(const ModelInput& input) override {
            if (input.event.at("kind") != "conversation_turn") return fallback.decide(input);
            const auto& steps = input.event.at("turn");
            ++calls;
            if (steps.size() == 1) {
                check(steps.back().at("result").at("candidates").empty(), "The lost response reported unverified candidates");
                auto extra = host.prs.front();
                extra.pr.number = 2;
                extra.pr.url = "https://github.com/org/flock/pull/2";
                host.prs.push_back(std::move(extra));
            }
            if (steps.size() == 2) {
                const auto& candidates = steps.back().at("result").at("candidates");
                check(candidates.size() == 2 && candidates.at(1) == Json{{"prNumber", 2}, {"url", host.prs.at(1).pr.url}, {"headSha", sha}},
                      "The Bot did not receive verified candidate details");
                args["prNumber"] = 99;
            }
            if (steps.size() == 3) {
                const auto& invalid = steps.back().at("result");
                check(invalid.at("ok") == false && invalid.at("error") == "The PR is not a verified candidate for this operation",
                      "The Bot linked a number outside the candidates");
                args["prNumber"] = steps.at(1).at("result").at("candidates").at(1).at("prNumber");
            }
            if (steps.size() == 4) {
                const auto& result = steps.back().at("result");
                check(result.at("ok") == true && result.at("prNumber") == 2, "The Bot could not link the verified candidate");
                linkedUrl = result.at("url").get<std::string>();
                return {{{"reply", {{"text", "Opened " + linkedUrl}}, {}}}};
            }
            auto call = args;
            call["reason"] = fixtureReason;
            return decodeCall(app::responseRequest(input), "git_open_pr", call);
        }
    };
    TemporaryDirectory directory;
    const auto path = directory.path / "state.db";
    Store store(path);
    auto host = std::make_shared<FakeHost>();
    host->create = FakeHost::Create::lostResponse;
    CandidateModel model(*host);
    Sessions sessions;
    Runtime runtime(store, model, sessions, [](std::string_view) { return std::string{}; }, options(host));
    model.args["taskId"] = TaskIntake(store).submit(intake());
    ConversationIntake(store).receive(localOwner, intake(), "open-and-link", "Open a PR");
    runtime.runConversations();
    check(model.calls == 5 && host->createCalls == 1 && host->lookupCalls == 1 && watchedPrUrl(path) == model.linkedUrl &&
              Conversations(store).conversation("owner").dump().find(model.linkedUrl) != std::string::npos,
          "Ambiguous creation did not resolve in the originating turn");
    check(Inbox(store).inbox(localOwner, "owner").empty() && Inbox(store).decisionHistory(localOwner, "owner").empty(),
          "Ambiguous creation appeared in Needs you or History");
}

void recovery(FakeHost::State state, bool losesRequest, bool multipleMatches = false, bool wrongCorrelation = false) {
    TemporaryDirectory directory;
    const auto path = directory.path / "state.db";
    auto host = std::make_shared<FakeHost>();
    host->create = losesRequest ? FakeHost::Create::lostRequest : FakeHost::Create::lostResponse;
    host->state = state;
    Sessions sessions;
    Script script;
    Id task;
    std::string operationId;
    {
        Store store(path);
        task = TaskIntake(store).submit(intake());
        Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
        host->inspect = [&](const GitContext& context, const GitOpenPr& request) {
            operationId = request.operationId;
            const auto pending = persistence(path, operationId);
            check(pending.at("status") == "pending" && pending.at("taskId") == context.taskId && pending.at("botId") == context.botId &&
                      pending.at("refs") == Json::array({hostName, repoName, "main", repoName, "change"}),
                  "create fired before durable operation intent");
        };
        auto args = openArgs();
        args["taskId"] = task;
        const auto lost = invoke(store, runtime, script, "lost", "git_open_pr", args);
        check(lost.at("status") == "ambiguous" && persistence(path, operationId).at("status") == "ambiguous",
              "lost response was not recorded unresolved");
    }
    host->inspect = {};
    const auto repo = GitRepository::parse(hostName, repoName);
    host->prs.push_back(
        {{{repo, repo, "main", "unrelated"}, 4, "https://github.com/org/flock/pull/4", operationId, sha}, "Change", FakeHost::State::open});
    host->prs.push_back(
        {{{repo, repo, "old", "change"}, 5, "https://github.com/org/flock/pull/5", operationId, sha}, "Change", FakeHost::State::closed});
    for (const auto collisionState : {FakeHost::State::open, FakeHost::State::closed, FakeHost::State::merged}) {
        const auto number = static_cast<Id>(host->prs.size() + 10);
        host->prs.push_back(
            {{{repo, repo, "main", "change"}, number, "https://github.com/org/flock/pull/" + std::to_string(number), "", sha},
             "Change",
             collisionState});
    }
    if (wrongCorrelation) host->prs.front().pr.operationId = "someone-elses-operation";
    if (multipleMatches) {
        auto extra = host->prs.front();
        extra.pr.number = 6;
        extra.pr.url = "https://github.com/org/flock/pull/6";
        host->prs.push_back(std::move(extra));
    }
    {
        Store store(path);
        Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
        auto args = openArgs();
        args["taskId"] = task;
        const auto recovered = invoke(store, runtime, script, "retry", "git_open_pr", args);
        check(host->createCalls == 1 && host->lookupCalls == 1, "retry attempted a second create");
        if (losesRequest || multipleMatches || wrongCorrelation) {
            check(recovered.at("status") == "ambiguous" && !recovered.contains("prNumber"), "unverified PR was adopted");
            const auto& candidates = recovered.at("candidates");
            if (multipleMatches) {
                check(candidates.size() == 2, "Only exact correlations should be candidates");
                args["prNumber"] = 1;
                const auto repoTarget = repo.resource();
                PolicyRules rules(store);
                rules.changeRule(localOwner, RuleKind::never, Action::repository_pr, repoTarget, true);
                check(invoke(store, runtime, script, "denied-selection", "git_open_pr", args).at("error") == "Repository access denied",
                      "A verified candidate bypassed current repository policy");
                rules.changeRule(localOwner, RuleKind::never, Action::repository_pr, repoTarget, false);

                const auto other = TaskIntake(store).submit(intake());
                check(invoke(store, runtime, script, "claim-candidate", "git_request_review",
                             {{"host", hostName}, {"repo", repoName}, {"taskId", other}, {"prNumber", 1}, {"reviewers", {"alice"}}})
                              .at("watchAttached") == true,
                      "The competing task could not watch the candidate");
                check(invoke(store, runtime, script, "already-watched", "git_open_pr", args).at("error") ==
                          "The PR already belongs to another task",
                      "A verified candidate was linked after another task acquired its watch");
                args["prNumber"] = 6;
                rules.setMode(localOwner, "supervised");
                rules.changeRule(localOwner, RuleKind::ask, Action::repository_pr, repoTarget, true);
                check(invoke(store, runtime, script, "link-candidate", "git_open_pr", args).at("prNumber") == 6 &&
                          persistence(path, operationId).at("prNumber") == 6 && host->createCalls == 1 && host->lookupCalls == 1,
                      "Selecting a verified PR did not link the original operation");
                check(invoke(store, runtime, script, "repeat-selection", "git_open_pr", args).at("prNumber") == 6 &&
                          host->createCalls == 1 && host->lookupCalls == 1,
                      "Repeating a selection did not return the linked PR");
            } else {
                check(candidates.empty(), "A ref or title collision was offered for linking");
            }
        } else {
            check(recovered.at("status") == "created" && recovered.at("prNumber") == 1 &&
                      recovered.at("url") == "https://github.com/org/flock/pull/1" && recovered.at("operationId") == operationId &&
                      persistence(path, operationId).at("prNumber") == 1,
                  "the original PR was not recovered");
            check(watchedPrUrl(path) == recovered.at("url").get<std::string>(), "recovered pull request is not watched");
            args["prNumber"] = 1;
            check(invoke(store, runtime, script, "select-unoffered-pr", "git_open_pr", args).at("ok") == false,
                  "A PR that was never offered as a candidate could be selected");
        }
        check(Inbox(store).inbox(localOwner, "owner").empty() && Inbox(store).decisionHistory(localOwner, "owner").empty(),
              "PR recovery appeared in Needs you or History");
    }
}

void accessAndActions() {
    TemporaryDirectory directory;
    Store store(directory.path / "state.db");
    auto host = std::make_shared<FakeHost>();
    Script script;
    Sessions sessions;
    const auto task = TaskIntake(store).submit(intake());
    const auto other = TaskIntake(store).submit(intake("other"));
    Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
    const std::vector<std::pair<std::string, Json>> commands{
        {"git_repo_info", Json::object()},
        {"git_open_pr", openArgs()},
        {"git_update_pr", {{"prNumber", 1}, {"title", "Changed"}}},
        {"git_pr_status", {{"prNumber", 1}}},
        {"git_commit_status", {{"sha", sha}}},
        {"git_read_ci_logs", {{"jobId", 81}, {"maxBytes", 32}}},
        {"git_request_review", {{"prNumber", 1}, {"reviewers", {"alice"}}}},
        {"git_submit_review", {{"prNumber", 1}, {"verdict", "approve"}}},
        {"git_comment", {{"target", "pr"}, {"number", 1}, {"body", "Initial"}}},
        {"git_comment", {{"target", "pr"}, {"number", 1}, {"body", "Updated"}, {"commentId", 101}}},
        {"git_manage_issue", {{"action", "list"}}},
        {"git_manage_issue", {{"action", "read"}, {"issueNumber", 2}}},
        {"git_manage_issue", {{"action", "list_comments"}, {"issueNumber", 2}}},
        {"git_manage_issue", {{"action", "create"}, {"title", "Follow-up"}, {"labels", {"bug"}}, {"assignees", {"alice"}}}},
        {"git_manage_issue", {{"action", "update"}, {"issueNumber", 2}, {"state", "closed"}, {"labels", Json::array()}}},
    };
    PolicyRules policyRules{store};
    for (auto action : {Action::repository_pr, Action::repository_issues})
        policyRules.changeNeverRule(localOwner, action, repositoryTarget, true);
    auto readOnly = openArgs();
    readOnly["taskId"] = task;
    check(invoke(store, runtime, script, "read-is-not-pr", "git_open_pr", readOnly).at("ok") == false && host->createCalls == 0,
          "repository read or write allowed PR creation");
    const auto deniedIssueComment =
        invoke(store, runtime, script, "read-is-not-issues", "git_comment",
               {{"host", hostName}, {"repo", repoName}, {"taskId", task}, {"target", "issue"}, {"number", 2}, {"body", "Comment"}});
    check(deniedIssueComment.at("ok") == false && host->hostCalls == 0, "repository read or write allowed an issue comment");
    const auto deniedIssueUpdate =
        invoke(store, runtime, script, "read-is-not-issue-update", "git_manage_issue",
               {{"host", hostName}, {"repo", repoName}, {"taskId", task}, {"action", "update"}, {"issueNumber", 2}, {"state", "closed"}});
    check(deniedIssueUpdate.at("error") == "Repository access denied" && host->hostCalls == 0,
          "repository read or write allowed an issue update");
    for (auto action : {Action::repository_pr, Action::repository_issues})
        policyRules.changeNeverRule(localOwner, action, repositoryTarget, false);
    for (auto action :
         {Action::repository_read, Action::repository_write, Action::repository_pr, Action::repository_issues, Action::repository_review})
        policyRules.changeNeverRule(localOwner, action, "github.com/*/private", true);
    auto argsFor = [task](Json args, std::string repo) {
        args.update({{"host", hostName}, {"repo", std::move(repo)}, {"taskId", task}});
        return args;
    };
    int counter = 0;
    for (const auto& [tool, args] : commands) {
        const auto denied = invoke(store, runtime, script, "denied-" + std::to_string(++counter), tool, argsFor(args, "org/private"));
        check(denied.at("ok") == false && denied.at("error") == "Repository access denied", "blocked repo reached Git host");
    }
    check(host->hostCalls == 0 && host->createCalls == 0 && host->logCalls == 0, "denied call reached adapter");
    host->upstreamPermitted = false;
    check(invoke(store, runtime, script, "upstream-denied", "git_repo_info", argsFor(Json::object(), repoName)).at("ok") == false &&
              host->hostCalls == 0,
          "upstream permission was ignored");
    host->upstreamPermitted = true;
    const auto find = invoke(store, runtime, script, "find", "git_find_repos", {{"host", hostName}, {"query", "FLOCK"}});
    check(find.at("repos") == Json::array({repoName}), "repository discovery exposed ungranted repositories");
    const auto repoTarget = GitRepository{hostName, repoName}.resource();
    policyRules.setMode(localOwner, "supervised");
    policyRules.changeRule(localOwner, RuleKind::ask, Action::repository_read, repoTarget, true);
    const auto askFirst = invoke(store, runtime, script, "ask-first-repos", "git_find_repos", {{"host", hostName}, {"query", "FLOCK"}});
    check(askFirst.at("repos").empty(), "Discovery exposed a repository requiring approval");
    policyRules.changeRule(localOwner, RuleKind::ask, Action::repository_read, repoTarget, false);
    policyRules.setMode(localOwner, "full");
    const auto later =
        invoke(store, runtime, script, "later-repos", "git_find_repos", {{"host", hostName}, {"query", "FLOCK"}, {"page", 11}});
    check(later.at("repos").empty() && later.at("nextPage") == 12, "An empty filtered page lost the GitHub continuation");
    const auto last = invoke(store, runtime, script, "last-repos", "git_find_repos",
                             {{"host", hostName}, {"query", "FLOCK"}, {"page", later.at("nextPage")}});
    check(last.at("repos") == Json::array({repoName}) && last.at("nextPage").is_null(),
          "Repository discovery could not reach a later page");
    const auto tasklessIssueWrite = invoke(store, runtime, script, "taskless-issue-write", "git_manage_issue",
                                           {{"host", hostName}, {"repo", repoName}, {"action", "create"}, {"title", "Change"}});
    check(tasklessIssueWrite.at("error") == "Select an owned task for the Git mutation" && host->hostCalls == 0,
          "issue mutation did not require an owned task");
    const auto tasklessIssueRead = invoke(store, runtime, script, "taskless-issue-read", "git_manage_issue",
                                          {{"host", hostName}, {"repo", repoName}, {"action", "list"}});
    check(tasklessIssueRead.at("ok") == true && host->hostCalls == 1, "issue listing unexpectedly required a task");
    auto foreign = argsFor(openArgs("foreign"), repoName);
    foreign["taskId"] = other;
    check(invoke(store, runtime, script, "foreign-task", "git_open_pr", foreign).at("ok") == false && host->createCalls == 0,
          "another Bot's task was mutated");
    auto cross = argsFor(openArgs("cross"), repoName);
    cross["headRepo"] = "fork/private";
    check(invoke(store, runtime, script, "cross-repo", "git_open_pr", cross).at("ok") == false && host->createCalls == 0,
          "blocked fork was used");
    const auto fork = GitRepository{hostName, "fork/public"}.resource();
    cross["headRepo"] = "fork/public";
    policyRules.changeRule(localOwner, RuleKind::ask, Action::repository_read, fork, true);
    policyRules.changeRule(localOwner, RuleKind::allow, Action::repository_pr, repoTarget, true);
    policyRules.setMode(localOwner, "supervised");
    check(invoke(store, runtime, script, "cross-repo-head-ask", "git_open_pr", cross).at("error") == "Head repository read access denied" &&
              host->createCalls == 0,
          "A base PR Allow bypassed the fork's Ask-first read rule");
    policyRules.setMode(localOwner, "full");
    for (const auto& [tool, args] : commands) {
        const auto name = "allowed-" + std::to_string(++counter);
        const auto result = invoke(store, runtime, script, name, tool, argsFor(args, repoName));
        check(result.at("ok") == true, "allowed action failed: " + tool + " " + result.dump());
    }
    for (auto [label, args] :
         std::vector<std::pair<std::string, Json>>{{"create", {{"action", "create"}, {"title", "Requires a task"}}},
                                                   {"update", {{"action", "update"}, {"issueNumber", 2}, {"state", "open"}}}}) {
        args.update({{"host", hostName}, {"repo", repoName}});
        const auto calls = host->hostCalls;
        check(invoke(store, runtime, script, "missing-task-" + label, "git_manage_issue", args).at("ok") == false &&
                  host->hostCalls == calls,
              "conversation issue mutation ran without a task");
    }
    check(invoke(store, runtime, script, "read-without-task", "git_manage_issue",
                 {{"host", hostName}, {"repo", repoName}, {"action", "read"}, {"issueNumber", 2}})
                  .at("ok") == true,
          "conversation issue read required a task");
    const auto duplicate = invoke(store, runtime, script, "retry-comment-create", "git_comment",
                                  argsFor({{"target", "pr"}, {"number", 1}, {"body", "Initial"}}, repoName));
    check(duplicate.at("data").at("id") == 101 && host->comments == 1, "repeated comment creation posted a duplicate");
    auto edit = argsFor({{"target", "pr"}, {"number", 1}, {"body", "Updated"}, {"commentId", 101}}, repoName);
    const auto retry = invoke(store, runtime, script, "retry-edit", "git_comment", edit);
    check(retry.at("data").at("id") == 101 && host->comments == 1 && host->edits == 2, "comment edit retry duplicated a comment");
    check(historyCount(store, task, "git_mutation") == 18 && historyCount(store, other, "git_mutation") == 0,
          "Git mutations were not recorded on the owning task");
    check(recordedMutationReason(TaskHistory(store).history(task, 0, 200), "git_update_pr"),
          "PR update lost its rationale in task history");

    const auto review = invoke(store, runtime, script, "review-existing-pr", "git_request_review",
                               argsFor({{"prNumber", 20}, {"reviewers", {"alice"}}}, repoName));
    check(review.at("ok") == true && review.at("watchAttached") == true, "Review request did not watch the existing PR");
    check(GitEvents(store).receiveGitWebhook({hostName, "existing-pr-review", repoName, "review", "submitted", {20}, sha, "Approved", 0}),
          "Could not enqueue a review for the existing PR");
    runtime.runConversations();
    check(script.notifications == 1 && historyCount(store, task, "git_webhook") == 1 && historyCount(store, other, "git_webhook") == 0,
          "Review result did not go to the requesting task");
}

void newAttempts() {
    TemporaryDirectory directory;
    Store store(directory.path / "state.db");
    auto host = std::make_shared<FakeHost>();
    Script script;
    Sessions sessions;
    Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
    const auto originalTask = TaskIntake(store).submit(intake());
    auto args = openArgs();
    args["taskId"] = originalTask;
    host->create = FakeHost::Create::rejected;
    const auto failed = invoke(store, runtime, script, "definite-rejection", "git_open_pr", args);
    check(failed.at("status") == "failed", "Definite rejection was treated as unknown");
    host->create = FakeHost::Create::success;
    const auto created = invoke(store, runtime, script, "fresh-attempt", "git_open_pr", args);
    check(created.at("prNumber") == 1 && created.at("operationId") != failed.at("operationId") && host->createCalls == 2,
          "A fresh request could not recover from a definitive rejection");

    auto comment = Json{{"taskId", originalTask}, {"host", hostName}, {"repo", repoName},
                        {"target", "pr"},         {"number", 1},      {"body", "Update requested"}};
    host->rejectComment = true;
    check(invoke(store, runtime, script, "comment-rejected", "git_comment", comment).at("status") == "failed",
          "Definite comment rejection was not recorded");
    host->rejectComment = false;
    check(invoke(store, runtime, script, "comment-retried", "git_comment", comment).at("ok") == true && host->comments == 1,
          "A fresh comment request could not retry a definitive rejection");

    host->prs.front().state = FakeHost::State::merged;
    args["taskId"] = TaskIntake(store).submit(intake());
    const auto next = invoke(store, runtime, script, "replacement-pr", "git_open_pr", args);
    check(next.at("prNumber") == 2 && host->createCalls == 3, "Branch pair was locked after the previous task's PR merged");
}

void redaction() {
    TemporaryDirectory directory;
    const auto path = directory.path / "state.db";
    Store store(path);
    auto host = std::make_shared<FakeHost>();
    Script script;
    Sessions sessions;
    Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
    const std::string credential = "fixture-pr-credential-value";
    const std::string secret = "fixture-protected-other-bot-value";
    GitEvents(store).protectGitCredential(credential);
    SecretRequests secretRequests{store};
    const auto input = secretRequests.requestSecret("other", {"example"});
    secretRequests.submitSecret(localOwner, "other", input, secret);
    const auto task = TaskIntake(store).submit(intake());
    host->result["description"] = credential + " " + secret;
    host->result[credential] = secret;
    const auto repo = Json{{"host", hostName}, {"repo", repoName}};
    const auto details = invoke(store, runtime, script, "details", "git_repo_info", repo).dump();
    check(details.find(secret) == details.npos && details.find(credential) == details.npos && details.find("[redacted]") != details.npos,
          "Repository output exposed secrets");
    host->log = {"build error " + credential.substr(0, 12), true};
    auto args = repo;
    args.update({{"jobId", 81}, {"maxBytes", 32}});
    const auto log = invoke(store, runtime, script, "redacted-log", "git_read_ci_logs", args).at("data");
    check(log.at("text") == "build error [redacted]" && log.at("truncated") == true, "Log byte limit exposed a partial credential");

    auto open = openArgs();
    open["taskId"] = task;
    check(invoke(store, runtime, script, "open-pr", "git_open_pr", open).at("ok") == true, "Could not create watch");
    check(GitEvents(store).receiveGitWebhook(
              {hostName, "secret-event", repoName, "review", "submitted", {1}, sha, credential + " " + secret, 0}),
          "Webhook with redactable content was rejected");
    runtime.runConversations();
    for (const auto& content : {TaskHistory(store).history(task).dump(), Inbox(store).inbox(localOwner, "owner").dump()})
        check(content.find(secret) == content.npos && content.find(credential) == content.npos, "Webhook output exposed secrets");
    for (const auto& file : {path.string(), path.string() + "-wal"}) {
        std::ifstream database(file, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(database)), {});
        check(bytes.find(secret) == bytes.npos && bytes.find(credential) == bytes.npos, "Raw webhook content was persisted");
    }
}

void notificationCannotControlASession() {
    TemporaryDirectory directory;
    Store store(directory.path / "state.db");
    auto host = std::make_shared<FakeHost>();
    Script script;
    Sessions sessions;
    Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
    const auto task = TaskIntake(store).submit(intake());
    for (int i = 0; i < 8 && Tasks(store).task(task).task.state != TaskState::running; ++i) runtime.tick();
    check(Tasks(store).task(task).task.state == TaskState::running, "Session did not start");
    auto args = openArgs();
    args["taskId"] = task;
    check(invoke(store, runtime, script, "create-watch", "git_open_pr", args).at("ok") == true, "Could not create watch");

    Json results;
    script.rawNotification = [&](const ModelInput& input) {
        const auto& steps = input.event.at("turn");
        if (steps.empty()) {
            check(std::ranges::find(input.tools, "message_session") == input.tools.end(), "Session write was offered in a notification");
            return Decision{"message_session",
                            {{"taskId", task}, {"generation", Tasks(store).task(task).task.generation}, {"text", "Act on the webhook"}},
                            {}};
        }
        if (steps.size() == 1) {
            check(std::ranges::find(input.tools, "write_memory") == input.tools.end(), "Memory write was offered in a notification");
            return Decision{"write_memory", {{"baseVersion", 0}, {"content", "Injected"}, {"summary", "Injected"}}, {}};
        }
        results = steps;
        return Decision{"reply", {{"text", "Git notification received."}}, {}};
    };
    check(GitEvents(store).receiveGitWebhook({hostName, "session-effect", repoName, "comment", "created", {1}, sha, "A comment", 0}),
          "Could not enqueue comment");
    runtime.runConversations();
    check(results.size() == 2 && results.at(0).at("result").at("ok") == false && results.at(1).at("result").at("ok") == false &&
              sessions.sessionSends.empty(),
          "A generic model executed a Session or memory write that the notification did not offer");
}

void notificationEvidenceAndRevocation() {
    TemporaryDirectory directory;
    Store store(directory.path / "state.db");
    auto host = std::make_shared<FakeHost>();
    Script script;
    Sessions sessions;
    Runtime runtime(store, script, sessions, [](std::string_view) { return std::string{}; }, options(host));
    // The notified job passed; the Bot reads another job of the same pull request.
    script.readJob = 82;
    host->jobLogs.emplace(82, host->log);
    const auto task = TaskIntake(store).submit(intake());
    auto args = openArgs();
    args["taskId"] = task;
    check(invoke(store, runtime, script, "create-watch", "git_open_pr", args).at("ok") == true, "Could not create watch");
    check(GitEvents(store).receiveGitWebhook({hostName, "failed-job", repoName, "ci", "completed", {1}, sha, "A job failed", 81}),
          "Could not enqueue job");
    runtime.runConversations();
    const auto history = TaskHistory(store).history(task);
    const auto event = std::find_if(history.begin(), history.end(), [](const Json& row) { return row.at("kind") == "git_webhook"; });
    check(event != history.end() && event->at("data").at("jobId") == 81 && event->at("data").at("headSha") == sha &&
              event->at("data").at("prNumber") == 1,
          "The Git delivery lost its job, head, or pull request");
    check(history.dump().find("CI failed. linker: missing symbol") != std::string::npos, "The reporting turn lost its CI log evidence");

    script.readRepo = "org/other";
    check(GitEvents(store).receiveGitWebhook({hostName, "failed-job-again", repoName, "ci", "completed", {1}, sha, "A job failed", 81}),
          "Could not enqueue second job");
    runtime.runConversations();
    check(TaskHistory(store).history(task).dump().find("Refused: Git notification tools must use a watched repository") !=
              std::string::npos,
          "A notification turn read a repository the task does not watch");
    script.readRepo.clear();

    script.onNotification = [&] { PolicyRules{store}.changeNeverRule(localOwner, Action::repository_read, repositoryTarget, true); };
    const auto replies = historyCount(store, task, "conversation_reply");
    check(GitEvents(store).receiveGitWebhook({hostName, "revoked-turn", repoName, "comment", "created", {1}, sha, "An update", 0}),
          "Could not enqueue new event");
    runtime.runConversations();
    check(script.notifications == 3 && historyCount(store, task, "conversation_reply") == replies,
          "A queued notification posted a reply after adding a Never rule");
    check(GitEvents(store).receiveGitWebhook({hostName, "revoked-event", repoName, "comment", "created", {1}, sha, "Another update", 0}),
          "Could not enqueue event after revocation");
    runtime.runConversations();
    check(historyCount(store, task, "git_webhook") == 3, "A blocked repository received another task event");
}

void schemas() {
    ModelInput input{.task = Json::object(),
                     .event = {{"kind", "conversation_turn"}},
                     .history = Json::array(),
                     .notes = {},
                     .tools = gitTools(),
                     .feedback = {},
                     .config = intake().config};
    const auto request = app::responseRequest(input);
    const auto functions = request.at("tools").at(0).at("tools");
    check(functions.size() == 11, "missing Git model schemas");
    for (const auto& function : functions) {
        const auto& schema = function.at("parameters");
        check(schema.at("additionalProperties") == false && schema.at("properties").contains("host"), "unscoped Git schema");
        if (function.at("name") == "git_read_ci_logs") {
            check(schema.at("properties").at("maxBytes").at("maximum") == 16384 &&
                      std::ranges::find(schema.at("required"), "jobId") != schema.at("required").end(),
                  "incorrect log schema");
            check(!schema.at("properties").contains("reason"), "Git log read still offers a rationale");
        }
        if (function.at("name") == "git_comment") {
            check(schema.at("properties").at("commentId").at("type") == "integer" &&
                      schema.at("properties").at("target").at("enum") == Json::array({"pr", "issue"}),
                  "incorrect comment schema");
            check(std::ranges::find(schema.at("required"), "reason") != schema.at("required").end(),
                  "Git comment schema does not require a rationale");
        }
        if (function.at("name") == "git_manage_issue") {
            for (const auto* action : {"list", "read", "list_comments", "create", "update"}) {
                const auto& conditions = schema.at("oneOf");
                const auto matching = [&](const Json& branch) {
                    const auto& actions = branch.at("properties").at("action").at("enum");
                    return std::ranges::find(actions, action) != actions.end();
                };
                check(std::ranges::count_if(conditions, matching) == 1, "issue schema action did not match exactly one branch");
                const auto branch = std::ranges::find_if(conditions, matching);
                const auto required = branch->value("required", Json::array());
                const bool mutates = std::string_view(action) == "create" || std::string_view(action) == "update";
                for (const auto* key : {"taskId", "reason"})
                    check((std::ranges::find(required, key) != required.end()) == mutates,
                          "issue schema requires the wrong fields for this action");
            }
        }
    }

    const Json list{{"host", hostName}, {"repo", repoName}, {"action", "list"}};
    const auto read = decodeCall(request, "git_manage_issue", list).calls.at(0);
    check(read.args == list && read.reason.empty(), "reasonless issue listing did not decode");

    const Json create{{"host", hostName}, {"repo", repoName}, {"action", "create"}, {"title", "Follow-up"}, {"taskId", 1}};
    bool rejected = false;
    try {
        decodeCall(request, "git_manage_issue", create);
    } catch (const ModelError& error) {
        rejected = error.code == ModelErrorCode::invalid_tool_arguments;
    }
    check(rejected, "issue creation decoded without a required rationale");
    auto withReason = create;
    withReason["reason"] = fixtureReason;
    const auto write = decodeCall(request, "git_manage_issue", withReason).calls.at(0);
    check(write.args == create && write.reason == fixtureReason, "issue creation lost its rationale when decoded");
}
}

int main() {
    try {
        freshPrSchema();
        schemas();
        runner();
        runner(true);
        trustedReceiptAssociation();
        recoveredHeadCursor();
        runner(false, true);
        invalidWebhookMetadata();
        ordinaryHeadSnapshotDoesNotBackfillShaOnlyEvent();
        nonmatchingSnapshotKeepsShaOnlyCiWithOtherWatch();
        webhookHeadPeriods();
        pausedGitNotifications();
        webhookDeliveryResumesAfterAnIdlePoll();
        selectCandidateInSameTurn();
        recovery(FakeHost::State::open, false);
        recovery(FakeHost::State::closed, false);
        recovery(FakeHost::State::merged, false);
        recovery(FakeHost::State::open, true);
        recovery(FakeHost::State::open, false, true);
        recovery(FakeHost::State::open, false, false, true);
        accessAndActions();
        newAttempts();
        redaction();
        notificationCannotControlASession();
        notificationEvidenceAndRevocation();
        testGitPrFollowup();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
