#include "fixtures.hpp"
#include "../../tests/automation_firings.hpp"
#include "../bots.hpp"
#include "flock/automations.hpp"
#include "flock/json.hpp"
#include "flock/memory_automation.hpp"
#include "flock/person.hpp"
#include "flock/store.hpp"
#include "flock/store_options.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace flockv0::app::test {
namespace {
using flockv0::test::firings;

Seconds targetTime(const Json& firing) {
    return firing.at("automation").at("targetTime").get<Seconds>();
}

void cronZonesAndCalendarEdges() {
    rejects<Conflict>([] { Cron("* * * * *", "Not/A_Zone"); }, "unknown time zone accepted");
    rejects<Conflict>([] { Cron("* * * * *", "/usr/share/zoneinfo/UTC"); }, "non-IANA zone path accepted");
    const Cron leap("0 0 29 2 *", "Etc/UTC");
    check(leap.next(utc(2096, 2, 29, 0, 0)) == utc(2104, 2, 29, 0, 0), "century leap year was not skipped");
    const Cron futureDST("30 2 * 3 0", "America/New_York");
    check(futureDST.next(utc(2040, 3, 11, 0, 0)) == utc(2040, 3, 18, 6, 30), "future DST gap was not skipped");
    const Cron halfHourFold("45 1 * * *", "Australia/Lord_Howe");
    const auto firstFold = utc(2026, 4, 4, 14, 45), secondFold = utc(2026, 4, 4, 15, 15);
    const auto folded = halfHourFold.between(firstFold, secondFold);
    check(folded.first == firstFold && folded.last == secondFold && folded.count == 2, "half-hour fall-back lost an instant");
    const Cron always("* * * * *", "Etc/UTC");
    check(always.between(0, utc(2026, 1, 1, 0, 0)).count == utc(2026, 1, 1, 0, 0) / 60 + 1, "multi-decade catch-up lost occurrences");
}

void cronIntakeAndRestart() {
    TemporaryDirectory temp;
    const auto folder = temp.path / "bots" / "release";
    auto config = botConfig();
    config["cron"] = Json::array({
        {{"id", "spring"}, {"schedule", "30 2 8 3 *"}, {"timezone", "America/New_York"}, {"request", "Gap"}},
        {{"id", "fall"}, {"schedule", "30 1 1 11 *"}, {"timezone", "America/New_York"}, {"request", "Overlap"}},
    });
    createBot(folder, config, "SOUL", "MEMORY");
    Bots bots(temp.path / "bots");
    const auto db = temp.path / "tasks.db";
    const auto report = [](std::string_view id, std::string_view error) {
        throw std::runtime_error(std::string(id) + ": " + std::string(error));
    };

    {
        Store store(db);
        bots.syncSchedules(store, utc(2026, 3, 8, 6, 0), report);
        Automations(store).fireDueAutomations(utc(2026, 3, 8, 9, 0));
        check(firings(db, "release").empty(), "nonexistent spring local time was submitted");
        Automations(store).fireDueAutomations(utc(2026, 11, 1, 5, 30));
        Automations(store).fireDueAutomations(utc(2026, 11, 1, 6, 30));
        const auto fired = firings(db, "release");
        check(fired.size() == 2, "both fall-back instants should fire exactly once");
        check(targetTime(fired[0]) == utc(2026, 11, 1, 5, 30) && targetTime(fired[1]) == utc(2026, 11, 1, 6, 30),
              "fall offsets did not produce separate UTC instants");
    }
    {
        Store store(db);
        bots.syncSchedules(store, utc(2026, 11, 1, 6, 30), report);
        Automations(store).fireDueAutomations(utc(2026, 11, 1, 6, 30));
        check(firings(db, "release").size() == 2, "duplicate scheduled UTC instant registered after restart");
        Automations(store).fireDueAutomations(utc(2027, 11, 1, 5, 35));
        check(firings(db, "release").size() == 4, "configured schedules did not retain their due time across restart");
    }
}

void invalidSessionSettingsPreserveDueTimes() {
    TemporaryDirectory temp;
    const auto home = temp.path / "bots";
    const auto folder = home / "release";
    auto config = botConfig();
    config["cron"] = Json::array({{{"id", "daily"}, {"schedule", "0 9 * * *"}, {"timezone", "Asia/Tokyo"}, {"request", "Daily check"}}});
    createBot(folder, config, "SOUL", "MEMORY");
    const Bots bots(home);
    const auto database = temp.path / "tasks.db";
    const auto start = utc(2026, 1, 1, 12, 0);
    const auto due = utc(2026, 1, 2, 0, 0);
    const auto report = [](std::string_view, std::string_view) {};
    {
        Store store(database);
        bots.syncSchedules(store, start, report);
    }
    config["session"] = {{"workspaceStrategy", {{"kind", "worktree"}}}};
    write(folder / "config.json", config.dump());
    {
        Store store(database);
        bots.syncSchedules(store, due + 3600, report);
    }
    config.erase("session");
    write(folder / "config.json", config.dump());
    Store store(database);
    bots.syncSchedules(store, due + 3600, report);
    Automations(store).fireDueAutomations(due + 3600);
    check(firings(database, "release").size() == 1 && targetTime(firings(database, "release").at(0)) == due,
          "invalid Session settings erased the original scheduled occurrence");
}

void configuredScheduleLifecycle() {
    TemporaryDirectory temp;
    const auto home = temp.path / "bots";
    const auto folder = home / "release";
    auto config = botConfig();
    const Json entry{{"id", "daily"}, {"schedule", "0 9 * * *"}, {"timezone", "Asia/Tokyo"}, {"request", "Daily check"}};
    config["cron"] = Json::array({entry});
    createBot(folder, config, "SOUL", "MEMORY");
    createBot(home / "other", botConfig(), "", "");
    const Bots bots(home);
    const Person owner{"fixture", true};
    const auto database = temp.path / "tasks.db";
    Store store(database);
    std::vector<std::string> errors;
    const auto sync = [&](Seconds now) {
        bots.syncSchedules(store, now, [&](std::string_view, std::string_view error) { errors.emplace_back(error); });
    };
    const auto schedule = [&] { return Automations(store).automations(owner, "release").at("automations").front(); };
    const auto start = utc(2026, 1, 1, 12, 0);
    const auto next = utc(2026, 1, 2, 0, 0);
    sync(start);
    const auto id = schedule().at("id").get<Id>();
    config["projectId"] = "";
    write(folder / "config.json", config.dump());
    sync(next);
    Automations(store).fireDueAutomations(next);
    check(errors.size() == 1 && schedule().at("status") == "inactive" && firings(database, "release").empty(),
          "invalid configuration left its previously stored route active");

    config["projectId"] = "repaired-project";
    write(folder / "config.json", config.dump());
    sync(next);
    Automations(store).fireDueAutomations(next);
    check(firings(database, "release").size() == 1 && firings(database, "release").at(0).at("projectId") == "repaired-project",
          "repaired config did not restore the schedule's identity and route");

    config["cron"] = Json::array();
    write(folder / "config.json", config.dump());
    sync(next);
    check(schedule().at("status") == "inactive", "omitted schedule was not deactivated");
    config["cron"] = Json::array({entry});
    write(folder / "config.json", config.dump());
    sync(next);
    Automations(store).fireDueAutomations(next);
    check(schedule().at("id") == id && schedule().at("status") == "active" && firings(database, "release").size() == 1,
          "reintroduced configuration duplicated a firing or lost its schedule ID");
    Automations(store).cancelAutomation(owner, "release", id);
    sync(next);
    check(schedule().at("status") == "canceled", "sync reactivated an explicit cancellation");

    for (const auto* removedBot : {"release", "other"}) {
        const auto routing = bots.get(removedBot).intake("");
        Automations(store).createAutomation(
            owner, routing, {{"kind", "reminder"}, {"timezone", "Asia/Tokyo"}, {"fireAt", next + 1}, {"request", "Check again"}}, next);
        Automations(store).createAutomation(owner, routing, {{"kind", "trigger"}, {"source", "deploy"}, {"request", "Deploy check"}}, next);
        std::filesystem::remove_all(home / removedBot);
    }
    sync(next);
    Automations(store).fireDueAutomations(next + 1);
    rejects<AccessDenied>([&] { Automations(store).receiveWebhook(owner, "deploy", "event-1", Json::object(), next + 1); },
                          "webhook was delivered for a removed Bot");
    check(firings(database, "release").size() == 1 && firings(database, "other").empty(), "automation for a removed Bot queued work");
}

void runSettingsChangesResyncConfiguredSchedules() {
    TemporaryDirectory temp;
    const auto home = temp.path / "bots";
    auto config = botConfig();
    config["name"] = "Customer Infrastructure Release Reviewer";
    config["avatar"] = {{"kind", "icon"}, {"icon", "star"}, {"color", "#69c9ac"}};
    config["cron"] = Json::array({
        {{"id", "daily"}, {"schedule", "0 0 * * *"}, {"timezone", "Etc/UTC"}, {"request", "Daily check"}},
        {{"id", "canceled"}, {"schedule", "0 0 * * *"}, {"timezone", "Etc/UTC"}, {"request", "Canceled check"}},
    });
    createBot(home / "release", config, "Review releases", "");
    Bots bots(home);
    const auto database = temp.path / "tasks.db";
    Store store(database);
    const auto start = utc(2026, 1, 1, 12, 0);
    const auto due = utc(2026, 1, 2, 0, 0);
    const Person owner{"fixture", true};
    std::vector<std::string> errors;
    const auto report = [&](std::string_view, std::string_view error) { errors.emplace_back(error); };
    const auto schedules = [&] { return Automations(store).automations(owner, "release").at("automations"); };
    bots.syncSchedules(store, start, report);
    for (const auto& schedule : schedules()) {
        if (schedule.at("configId") == "canceled") Automations(store).cancelAutomation(owner, "release", schedule.at("id"));
    }

    rejects<Conflict>(
        [&] {
            bots.updateRunSettings(store, "release", {{"environmentId", "new-environment"}, {"projectId", "has space"}}, due + 1, report);
        },
        "invalid workspace accepted");
    check(bots.get("release").environmentId == config.at("environmentId").get_ref<const std::string&>(),
          "invalid project partly changed the workspace");
    rejects<BotProfileError>([&] { bots.updateRunSettings(store, "release", {{"environmentId", ""}}, due + 1, report); },
                             "workspace accepted a project with no environment");
    const auto unchanged = bots.get("release");
    check(unchanged.environmentId == config.at("environmentId").get_ref<const std::string&>() &&
              unchanged.projectId == config.at("projectId").get_ref<const std::string&>() && errors.empty(),
          "rejecting an orphaned project changed the workspace or reimported schedules");

    const auto saved =
        bots.updateRunSettings(store, "release", {{"environmentId", "new-environment"}, {"projectId", "new-project"}}, due + 1, report);
    check(saved.at("name") == config.at("name") && saved.at("avatar").at("icon") == "star" && saved.at("soul") == "Review releases" &&
              errors.empty(),
          "workspace save changed an unrelated setting or failed to import schedules");
    const auto moved = bots.get("release");
    check(moved.environmentId == "new-environment" && moved.projectId == "new-project" && moved.settings.at("model") == config.at("model"),
          "workspace save failed to persist the new route or changed the model");
    const auto catalog = Json::array({{{"slug", "next-model"}, {"reasoningEfforts", {"ultra"}}}});
    rejects<BotProfileError>(
        [&] { bots.updateRunSettings(store, "release", {{"model", "next-model"}, {"reasoningEffort", "low"}}, due + 1, report, catalog); },
        "model rejected effort from outside its advertised levels");
    check(bots.get("release").settings.at("model") == config.at("model"), "rejected effort partly changed the model");
    const auto model =
        bots.updateRunSettings(store, "release", {{"model", " next-model "}, {"reasoningEffort", "ultra"}}, due + 1, report, catalog);
    check(model.at("model") == "next-model" && model.at("projectId") == "new-project",
          "model and effort save did not preserve the project");
    Automations(store).fireDueAutomations(due + 1);
    const auto fired = firings(database, "release");
    check(fired.size() == 1 && fired.at(0).at("environmentId") == "new-environment" && fired.at(0).at("projectId") == "new-project" &&
              targetTime(fired.at(0)) == due,
          "workspace save lost the due time, kept the old route, or restored a canceled schedule");
    const auto settings = fired.at(0).at("config");
    check(settings.at("model") == "next-model" && settings.at("modelProvider") == "chatgpt" && settings.at("reasoningEffort") == "ultra",
          "the scheduled firing did not use the saved planner settings");

    const auto cleared = bots.updateRunSettings(store, "release", {{"model", ""}}, due + 1, report);
    std::ifstream savedConfig(home / "release" / "config.json");
    const auto stored = Json::parse(savedConfig);
    check(!cleared.contains("model") && !stored.contains("model") && !stored.contains("modelProvider") &&
              !stored.contains("reasoningEffort") && cleared.at("environmentId") == "new-environment" &&
              cleared.at("projectId") == "new-project" && errors.size() == 1,
          "clearing the model left configuration behind or changed the destination");
    Automations(store).fireDueAutomations(due + 86400);
    check(firings(database, "release").size() == 1, "a configured schedule fired after its model was cleared");
    rejects<BotProfileError>([&] { bots.updateRunSettings(store, "release", {{"reasoningEffort", "low"}}, due + 86400, report); },
                             "a Bot saved an effort without a model");
    bots.updateRunSettings(store, "release", {{"model", "next-model"}}, due + 86400, report);

    const auto unplaced = bots.updateRunSettings(store, "release", {{"projectId", ""}}, due + 86400, report);
    check(!unplaced.contains("projectId") && unplaced.at("environmentId") == "new-environment" && errors.size() == 2,
          "clearing the project changed the environment or silently kept configured schedules active");
    Automations(store).fireDueAutomations(due + 2 * 86400);
    check(firings(database, "release").size() == 1, "a configured schedule fired after its destination was cleared");
}

void automationFiringsKeepTheirSavedRoute() {
    TemporaryDirectory temp;
    const auto home = temp.path / "bots";
    const auto folder = home / "release";
    createBot(folder, botConfig("previous-model"), "", "");
    Bots bots(home);
    const auto database = temp.path / "tasks.db";
    Store store(database);
    const Person owner{"fixture", true};
    const auto firstDue = utc(2026, 1, 2, 0, 0);
    const auto nextDue = utc(2026, 1, 3, 0, 0);
    auto saved = bots.get("release").intake("");
    saved.environmentId = "saved-environment";
    saved.projectId = "saved-project";
    const auto schedule = Automations(store).createAutomation(
        owner, saved, {{"kind", "schedule"}, {"cron", "0 0 * * *"}, {"timezone", "Etc/UTC"}, {"request", "Daily check"}}, firstDue - 60);
    const auto trigger = Automations(store).createAutomation(
        owner, saved, {{"kind", "trigger"}, {"source", "deploy"}, {"eventFilter", {{"branch", "main"}}}, {"request", "Deploy check"}},
        firstDue - 60);

    Automations(store).fireDueAutomations(firstDue);
    const auto report = [](std::string_view, std::string_view error) { throw std::runtime_error(std::string(error)); };
    bots.updateRunSettings(store, "release",
                           {{"model", "current-model"},
                            {"environmentId", "current-environment"},
                            {"projectId", "current-project"},
                            {"reasoningEffort", "low"}},
                           firstDue, report);

    Automations(store).fireDueAutomations(nextDue);
    const auto recurring = firings(database, "release").back();
    check(recurring.at("automation").at("triggerId") == schedule.at("id") && targetTime(recurring) == nextDue,
          "model change lost the next scheduled occurrence");
    const auto webhook = Automations(store).receiveWebhook(owner, "deploy", "event-1", {{"branch", "main"}}, nextDue);
    check(webhook.at("messages").size() == 1 && webhook.at("messages").at(0).at("triggerId") == trigger.at("id") &&
              webhook.at("messages").at(0).at("messageId") == firings(database, "release").back().at("messageId"),
          "model change lost the matched webhook firing");
    for (const auto& firing : firings(database, "release"))
        check(firing.at("config") == saved.config && firing.at("environmentId") == saved.environmentId &&
                  firing.at("projectId") == saved.projectId,
              "automation firing lost its saved route");

    const auto fallbackDue = utc(2026, 1, 5, 0, 0);
    write(folder / "config.json", "invalid");
    Automations(store).fireDueAutomations(fallbackDue);
    check(targetTime(firings(database, "release").back()) == fallbackDue,
          "unreadable Bot settings prevented the saved automation from firing");
}

void failedScheduleSyncLeavesWorkspaceUnchanged() {
    TemporaryDirectory temp;
    const auto home = temp.path / "bots";
    const auto database = temp.path / "tasks.db";
    auto config = botConfig();
    config["cron"] = Json::array({
        {{"id", "daily"}, {"schedule", "0 0 * * *"}, {"timezone", "Etc/UTC"}, {"request", "Daily check"}},
    });
    createBot(home / "release", config, "", "");
    Bots bots(home);
    Store store(database);
    const auto due = utc(2026, 1, 2, 0, 0);
    const auto report = [](std::string_view, std::string_view error) { throw std::runtime_error(std::string(error)); };
    bots.syncSchedules(store, due - 60, report);

    sqlite3* handle = nullptr;
    const auto opened = sqlite3_open(database.c_str(), &handle);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(handle, sqlite3_close);
    check(opened == SQLITE_OK && sqlite3_exec(connection.get(), R"SQL(
CREATE TRIGGER reject_schedule_routing BEFORE UPDATE OF routing ON automations
BEGIN SELECT RAISE(ABORT,'schedule write rejected'); END;
)SQL",
                                              nullptr, nullptr, nullptr) == SQLITE_OK,
          "could not reject the schedule route write");

    rejects<std::runtime_error>([&] { bots.updateRunSettings(store, "release", {{"projectId", "next-project"}}, due, report); },
                                "workspace save succeeded after the schedule write failed");
    Automations(store).fireDueAutomations(due);
    const auto fired = firings(database, "release");
    const auto& project = config.at("projectId").get_ref<const std::string&>();
    check(fired.size() == 1 && fired.front().at("projectId") == project && bots.get("release").projectId == project,
          "a failed schedule update published a destination that did not match the due firing");
}

}

void configuredSchedules() {
    cronZonesAndCalendarEdges();
    cronIntakeAndRestart();
    configuredScheduleLifecycle();
    runSettingsChangesResyncConfiguredSchedules();
    automationFiringsKeepTheirSavedRoute();
    failedScheduleSyncLeavesWorkspaceUnchanged();
    invalidSessionSettingsPreserveDueTimes();
}
}
