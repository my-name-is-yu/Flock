// Fixed bugs turned into properties: each case generalises the input that once failed to the whole input space the
// fix covers, so a regression anywhere in that space fails, not only at the example that was reported.
#include "../src/runtime_task_decisions.hpp"
#include "../src/task_records.hpp"
#include "../src/task_routing.hpp"
#include "flock/decision.hpp"
#include "flock/file_descriptor.hpp"
#include "flock/private_files.hpp"
#include "flock/t3.hpp"
#include "flock/task.hpp"
#include "flock/types.hpp"
#include "property.hpp"
#include "support.hpp"

#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <exception>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

using namespace flockv0;
using flockv0::test::check;
using flockv0::test::forAll;
using flockv0::test::Gen;
using flockv0::test::TemporaryDirectory;

namespace {
// 290a222: a task took a pending destination's project even when it belonged to another environment, and was queued
// without a project when none could be chosen. selectT3Project must pick the preferred project if the environment
// lists it, else the remembered one if listed, else the only project, and otherwise nothing: never an unlisted ID.
void projectSelectionStaysInTheCatalog() {
    forAll("T3 project selection stays in the catalog", 3000, [](Gen& gen) {
        const std::vector<std::string> ids = {"alpha", "beta", "gamma", "delta", ""};
        std::vector<T3Project> projects;
        for (auto count = gen.range(0, 4); count > 0; --count) projects.push_back({gen.pick(ids), "Title", "/work"});
        const auto preferred = gen.pick(ids), remembered = gen.pick(ids);
        std::string listed;
        for (const auto& project : projects) listed += project.id + ",";
        gen.note("projects", listed);
        gen.note("preferred", preferred);
        gen.note("remembered", remembered);
        const auto has = [&](const std::string& id) { return std::ranges::find(projects, id, &T3Project::id) != projects.end(); };
        const auto selected = TaskRouting::selectT3Project(projects, preferred, remembered);
        const auto expected = has(preferred) ? preferred : has(remembered) ? remembered : projects.size() == 1 ? projects.front().id : "";
        check(selected == expected, "selectT3Project chose " + selected + " instead of " + expected);
        check(selected.empty() || has(selected), "selectT3Project chose a project the environment does not list");
    });
}

// 36f1644: a task continued in a fresh Session launched with the Session defaults saved on the task instead of the
// Bot's current ones. After applyLaunchDefaults the launch keys equal the current defaults exactly (absent when the
// defaults leave them out), every other setting is kept, and an empty session object is dropped.
void launchDefaultsReplaceSavedOnes() {
    forAll("launch defaults replace saved Session settings", 3000, [](Gen& gen) {
        const std::vector<std::string> keys = {"model", "providerInstanceId", "workspaceStrategy", "reasoning", "other"};
        const auto randomObject = [&] {
            auto object = Json::object();
            for (const auto& key : keys)
                if (gen.chance(0.5)) object[key] = gen.chance(0.8) ? Json("v" + std::to_string(gen.range(0, 3))) : Json(nullptr);
            return object;
        };
        TaskData task;
        if (gen.chance(0.9)) task.config["session"] = gen.chance(0.9) ? randomObject() : Json("not an object");
        if (gen.chance(0.5)) task.config["keep"] = true;
        const auto before = task.config;
        const auto defaults = randomObject();
        gen.note("config", before.dump());
        gen.note("defaults", defaults.dump());
        runtime::TaskDecisions::applyLaunchDefaults(task, defaults);
        const auto session = task.config.value("session", Json::object());
        for (const auto* key : {"model", "providerInstanceId", "workspaceStrategy"})
            check(defaults.contains(key) ? session.contains(key) && session.at(key) == defaults.at(key) : !session.contains(key),
                  std::string("The launch used a stale ") + key);
        const auto saved = before.value("session", Json::object());
        if (saved.is_object())
            for (const auto& [key, value] : saved.items())
                if (key != "model" && key != "providerInstanceId" && key != "workspaceStrategy")
                    check(session.contains(key) && session.at(key) == value, "applyLaunchDefaults dropped the setting " + key);
        check(!task.config.contains("session") || !task.config.at("session").empty(), "An empty session object was kept");
        check(task.config.value("keep", false) == before.value("keep", false), "applyLaunchDefaults changed another task setting");
    });
}

// 649e38f: wake turns set a wait_for_event deadline from the wall clock instead of the runtime clock. The deadline must
// be exactly the clock that was passed in plus the delay, for any clock value, and out-of-range delays and notes that
// are blank, multi-line or over 240 bytes must be refused without touching the task.
void externalWaitFollowsTheGivenClock() {
    forAll("external wait follows the given clock", 3000, [](Gen& gen) {
        TaskData task;
        task.pendingInstructions.push_back({.messageId = 1, .step = 1, .text = "leftover"});
        const auto now = gen.range(-4'000'000'000LL, 9'000'000'000LL);
        const auto minutes = gen.range(minExternalCheckMinutes - 10, maxExternalCheckMinutes + 10);
        std::string note;
        switch (gen.range(0, 4)) {
        case 0: note = ""; break;
        case 1: note = "  \t "; break;
        case 2: note = "line\nbreak"; break;
        case 3: note = std::string(static_cast<std::size_t>(gen.range(230, 250)), 'x'); break;
        default: note = "Waiting for the release"; break;
        }
        Json args{{"note", note}, {"checkAgainAfterMinutes", minutes}};
        if (gen.chance(0.05)) args["checkAgainAfterMinutes"] = "60";
        gen.note("args", args.dump());
        gen.note("now", std::to_string(now));
        const bool validNote =
            note.size() <= 240 && note.find_first_not_of(" \t") != std::string::npos && note.find('\n') == std::string::npos;
        const bool validDelay = args.at("checkAgainAfterMinutes").is_number_integer() && minutes >= minExternalCheckMinutes &&
                                minutes <= maxExternalCheckMinutes;
        bool refused = false;
        try {
            waitForExternalEvent(task, args, now);
        } catch (const Conflict&) {
            refused = true;
        }
        check(refused == !(validNote && validDelay), "waitForExternalEvent accepted or refused the wrong arguments");
        if (refused) {
            check(task.state == TaskState::queued && task.pendingInstructions.size() == 1, "A refused wait changed the task");
            return;
        }
        check(task.externalCheckAt == now + 60 * minutes, "The external wait deadline did not follow the given clock");
        check(task.state == TaskState::external_waiting && task.waitingNote == note && task.pendingInstructions.empty(),
              "The external wait did not record its note");
    });
}

// 749e59e: private files were written with the mode asked for at creation, which the process umask can reduce, so
// settings and secrets saved under a restrictive umask could not be read back. Under every umask, the published file
// must be mode 0600, pass ownerOnly, and read back the bytes written.
void privateFilesSurviveEveryUmask() {
    TemporaryDirectory temp;
    const FileDescriptor directory(open(temp.path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    check(directory.get() >= 0, "Could not open the scratch directory");
    for (mode_t mask = 0; mask <= 0777; ++mask) {
        const auto bytes = "secret " + std::to_string(mask);
        const auto inherited = umask(mask);
        const bool replaced = replacePrivateFile(directory.get(), ".private.tmp", "private", bytes);
        umask(inherited);
        const auto where = " under umask " + std::to_string(mask);
        check(replaced, "A private file could not be saved" + where);
        struct stat info{};
        check(stat((temp.path / "private").c_str(), &info) == 0 && (info.st_mode & 07777) == 0600,
              "A private file is not mode 0600" + where);
        const FileDescriptor file(open((temp.path / "private").c_str(), O_RDONLY | O_CLOEXEC));
        check(file.get() >= 0 && ownerOnly(file.get(), false), "A private file is not owner-only" + where);
        std::ifstream input(temp.path / "private");
        check(std::string(std::istreambuf_iterator<char>(input), {}) == bytes, "A private file did not read back" + where);
        check(!std::filesystem::exists(temp.path / ".private.tmp"), "A private file left its staging file" + where);
    }
}
}

int main() {
    try {
        projectSelectionStaysInTheCatalog();
        launchDefaultsReplaceSavedOnes();
        externalWaitFollowsTheGivenClock();
        privateFilesSurviveEveryUmask();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "bug properties passed\n";
}
