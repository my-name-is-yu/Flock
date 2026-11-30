#include "t3_connected_environments.hpp"
#include "task_routing.hpp"
#include "flock/types.hpp"
#include "flock/t3.hpp"
#include "flock/task.hpp"
#include "database.hpp"
#include "flock/secrets.hpp"
#include "flock/policy.hpp"
#include "session_participation_storage.hpp"

#include <algorithm>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

namespace flockv0 {
std::string TaskRouting::rememberedT3Project(std::string_view bot, std::string_view environment) const {
    auto row = database.query("SELECT project_id FROM bot_t3_projects WHERE bot_id=? AND environment_id=?", {bot, environment});
    return row.next() ? row.string(0) : std::string{};
}

void TaskRouting::rememberT3Project(std::string_view bot, std::string_view environment, std::string_view project) {
    database.exec("INSERT INTO bot_t3_projects VALUES(?,?,?) ON CONFLICT(bot_id,environment_id) "
                  "DO UPDATE SET project_id=excluded.project_id",
                  {bot, environment, project});
}

ProjectCatalog TaskRouting::readProjectCatalog(T3& t3, std::string_view bot, const TaskRoute& route, bool requireConnection) {
    const auto& environment = route.environmentId;
    const auto& gateway = route.gatewayEnvironmentId.empty() ? environment : route.gatewayEnvironmentId;
    {
        std::lock_guard lock(database.mutex);
        if (requireConnection && !t3EnvironmentConnected(database, gateway))
            return "Connect this T3 environment under Connections in Flock settings.";
        if (!permissions.allows(bot, Action::environment_inspect, environment) ||
            permissions.forbidden(bot, Action::environment_launch, environment))
            return "Flock cannot use this T3 environment under the current permissions.";
    }
    try {
        auto projects = t3.projects(T3EnvironmentRoute{environment, gateway});
        const auto scrub = permissions.secretRedactor(bot);
        std::erase_if(projects, [&](const T3Project& project) { return project.id.empty() || scrub.text(project.id) != project.id; });
        return projects;
    } catch (const std::exception&) {
        return "Flock couldn’t list projects. Check the T3 connection in Flock settings.";
    }
}

Json projectChoices(const std::vector<T3Project>& projects, const SecretRedactor& scrub) {
    auto choices = Json::array();
    std::map<std::string, int> titles;
    for (const auto& project : projects) {
        auto title = bounded(scrub.text(project.title), 140);
        ++titles[title];
        choices.push_back({{"projectId", project.id}, {"title", std::move(title)}});
    }
    for (std::size_t i = 0; i < projects.size(); ++i) {
        auto& choice = choices.at(i);
        if (titles.at(field(choice, "title")) > 1 && !projects[i].directory.empty())
            choice["directory"] = bounded(scrub.text(projects[i].directory), 256);
    }
    return choices;
}

std::string TaskRouting::selectT3Project(const std::vector<T3Project>& projects, std::string_view preferred, std::string_view remembered) {
    for (const auto id : {preferred, remembered})
        if (std::ranges::find(projects, id, &T3Project::id) != projects.end()) return std::string(id);
    return projects.size() == 1 ? projects.front().id : std::string{};
}
}
