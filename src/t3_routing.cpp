#include "task_routing.hpp"
#include "flock/digest.hpp"
#include "flock/limits.hpp"
#include "conversation_storage.hpp"
#include "flock/types.hpp"
#include "flock/json.hpp"
#include "flock/t3.hpp"
#include "flock/task.hpp"
#include "database.hpp"
#include "flock/secrets.hpp"
#include "flock/policy.hpp"
#include "session_read_storage.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

#include <nlohmann/json.hpp>

namespace flockv0 {
namespace {
constexpr std::size_t maxEnvironmentSelectorBytes = 256;

std::string linkedSelector(std::string_view label, std::string_view title, const TaskRoute& route) {
    constexpr std::string_view separator = " — ";
    const auto key = Json::array({route.environmentId, route.projectId, route.gatewayEnvironmentId}).dump();
    const auto selector = " [" + sha256Hex(key).substr(0, 24) + "]";
    const auto identity = " (" + route.environmentId + " via " + route.gatewayEnvironmentId + ")";
    const auto project = " (" + route.projectId + ")";
    const auto remaining = maxEnvironmentSelectorBytes - selector.size();
    const auto fixedBytes = identity.size() + separator.size() + project.size();
    if (fixedBytes > remaining) return bounded(title, remaining) + selector;

    const auto shortTitle = bounded(title, remaining - fixedBytes);
    auto name = bounded(label, remaining - fixedBytes - shortTitle.size()) + identity;
    return name.append(separator).append(shortTitle).append(project).append(selector);
}

std::string verifiedCommit(std::string commit) {
    if (commit.empty()) return commit;
    if ((commit.size() != 40 && commit.size() != 64) || commit.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
        throw conversation_storage::ToolError("Supply a full commit SHA to verify");
    std::ranges::transform(commit, commit.begin(), [](char ch) { return ch >= 'A' && ch <= 'F' ? static_cast<char>(ch - 'A' + 'a') : ch; });
    return commit;
}
}

std::set<std::string> TaskRouting::registeredT3Environments(std::string_view bot) {
    std::set<std::string> result;
    auto& policy = permissions;
    auto rows = database.query("SELECT environment_id FROM t3_connected_environments");
    while (rows.next()) {
        auto id = rows.string(0);
        if (policy.allows(bot, Action::environment_inspect, id) && !policy.forbidden(bot, Action::environment_launch, id))
            result.insert(std::move(id));
    }
    return result;
}

namespace {
auto catalogKey(const TaskRoute& route) {
    return std::pair{route.environmentId, route.gatewayEnvironmentId.empty() ? route.environmentId : route.gatewayEnvironmentId};
}
}

const std::vector<T3Project>* TaskDestinations::projects(const TaskRoute& route) const {
    const auto catalog = catalogs.find(catalogKey(route));
    return catalog == catalogs.end() ? nullptr : &catalog->second;
}

void TaskDestinations::chooseProject(TaskRoute& route, std::string_view project) const {
    if (project.empty()) return;
    const auto* listed = projects(route);
    if ((!listed || std::ranges::find(*listed, project, &T3Project::id) == listed->end()) &&
        !std::ranges::any_of(linked, [&](const RunTarget& choice) {
            return catalogKey(choice.route) == catalogKey(route) && choice.route.projectId == project;
        }))
        throw conversation_storage::ToolError("Choose a listed projectId for the selected T3 environment.");
    route.projectId = project;
}

TaskDestinations TaskRouting::discoverTaskDestinations(T3& t3, const conversation::Message& message, bool listProjects) {
    const auto& bot = message.bot;
    std::set<std::string> gateways;
    {
        std::lock_guard lock(database.mutex);
        gateways = registeredT3Environments(bot);
    }
    TaskDestinations result;
    const auto scrub = permissions.secretRedactor(bot);
    std::set<std::tuple<std::string, std::string, std::string>> seenRoutes;
    for (const auto& gateway : gateways) {
        T3EnvironmentLinks links;
        try {
            links = t3.linkedEnvironments(gateway);
        } catch (const std::exception&) {
            links.unavailable = "Flock couldn’t list linked environments through T3 gateway " + gateway + ".";
        }
        if (!links.unavailable.empty()) {
            result.unavailable.push_back(scrub.text(links.unavailable));
            continue;
        }
        for (const auto& link : links.links) {
            const auto& target = link.route.environmentId;
            if (link.route.gatewayEnvironmentId != gateway || target.empty()) {
                result.unavailable.push_back(scrub.text("T3 returned an invalid linked-environment identity for gateway " + gateway + "."));
                continue;
            }
            if (link.status != T3EnvironmentLink::Status::reachable) {
                const auto status = link.status == T3EnvironmentLink::Status::expired ? "expired" : "unreachable";
                result.unavailable.push_back(scrub.text("Linked target " + link.label + " via " + gateway + " is " + status + "."));
                continue;
            }
            bool permitted = false;
            {
                std::lock_guard lock(database.mutex);
                auto& policy = permissions;
                permitted =
                    policy.allows(bot, Action::environment_inspect, target) && !policy.forbidden(bot, Action::environment_launch, target);
            }
            if (!permitted) continue;
            if (!link.access.empty()) result.linkAccess[{target, gateway}] = scrub.text(link.access);
            try {
                auto projects = t3.projects(link.route);
                if (projects.empty()) {
                    result.unavailable.push_back(
                        scrub.text("No available T3 projects were found for linked target " + link.label + " via " + gateway + "."));
                    continue;
                }
                for (const auto& project : projects) {
                    if (project.id.empty() || !seenRoutes.emplace(target, project.id, gateway).second) continue;
                    scrub.requirePublic({target, project.id, gateway});
                    TaskRoute route{target, project.id, gateway};
                    auto name = linkedSelector(scrub.text(link.label), scrub.text(project.title), route);
                    result.linked.push_back({std::move(name), std::move(route)});
                }
            } catch (const std::exception&) {
                result.unavailable.push_back(scrub.text("Flock couldn’t list projects for linked target " + link.label +
                                                        " through gateway " + gateway + ". Check linked-environment access in T3."));
            }
        }
    }
    if (!listProjects) return result;

    std::map<std::pair<std::string, std::string>, TaskRoute> routes;
    {
        std::lock_guard lock(database.mutex);
        const auto& routing = message.routing;
        const auto add = [&](TaskRoute route) {
            if (route.environmentId.empty()) return;
            auto key = catalogKey(route);
            routes.try_emplace(std::move(key), std::move(route));
        };
        const auto defaultRoute = taskRoute(bot, routing, {});
        if (!defaultRoute.environmentId.empty()) {
            result.direct.push_back({{}, defaultRoute});
            add(defaultRoute);
        }
        for (const auto& gateway : gateways) {
            if (gateway == defaultRoute.environmentId) continue;
            TaskRoute route{gateway, {}, gateway};
            result.direct.push_back({gateway, route});
            add(std::move(route));
        }
    }
    for (const auto& [key, route] : routes) {
        auto catalog = readProjectCatalog(t3, bot, route, false);
        if (auto* projects = std::get_if<std::vector<T3Project>>(&catalog)) result.catalogs.emplace(key, std::move(*projects));
    }
    return result;
}

std::string TaskRouting::defaultT3Environment(std::string_view bot, std::string_view configured, std::string_view preferred) {
    if (!configured.empty()) return std::string(configured);
    const auto connected = registeredT3Environments(bot);
    if (connected.contains(std::string(preferred))) return std::string(preferred);
    return connected.size() == 1 ? *connected.begin() : std::string{};
}

TaskRoute TaskRouting::taskRoute(std::string_view bot, const Json& routing, std::string_view name, const TaskDestinations* linked) {
    using conversation_storage::ToolError;
    const auto configured = field(routing, "environmentId");
    const auto directRoute = [&](std::string environment) {
        auto project = environment == configured ? field(routing, "projectId") : std::string{};
        return TaskRoute{environment, std::move(project), environment};
    };
    if (name.empty())
        return directRoute(defaultT3Environment(bot, configured, field(routing.value("sessionOrigin", Json::object()), "environmentId")));
    const auto connected = registeredT3Environments(bot);
    if (name == configured || connected.contains(std::string(name))) return directRoute(std::string(name));
    if (!linked) return {};

    const TaskRoute* discovered = nullptr;
    for (const auto& choice : linked->linked) {
        if (choice.name == name) {
            discovered = &choice.route;
            break;
        }
        if (choice.route.environmentId != name) continue;
        if (discovered) throw ToolError("This T3 environment has more than one linked route. Choose a specific destination name.");
        discovered = &choice.route;
    }
    if (!discovered) return {};
    if (!connected.contains(discovered->gatewayEnvironmentId))
        throw ToolError("The selected T3 gateway is no longer connected. Flock will not switch gateways.");
    auto& policy = permissions;
    if (!policy.allows(bot, Action::environment_inspect, discovered->environmentId) ||
        policy.forbidden(bot, Action::environment_launch, discovered->environmentId))
        throw ToolError("Flock cannot launch in the linked target under the current permissions.");
    return *discovered;
}

namespace {
std::string unavailableDestination(const TaskDestinations& linked, std::string_view environment) {
    if (environment.empty()) return "Choose a connected T3 environment to start work. Use task.environments or connect T3 in Settings.";
    if (linked.unavailable.empty()) return "Unknown environment " + std::string(environment) + "; use one of task.environments";
    return "The linked destination is unavailable through its T3 gateway. Check the link and gateway; Flock will not use a different environment.";
}
}

StartDestinations TaskRouting::startDestinations(const conversation::Message& message, const Json& args, const WorkSession* selectedSession,
                                                 const TaskDestinations& linked) {
    using conversation_storage::text;
    using conversation_storage::ToolError;
    const auto& bot = message.bot;
    const auto& routing = message.routing;
    const auto environment = text(args, "environment", maxEnvironmentSelectorBytes, false);
    const auto sessionRef = text(args, "sessionRef", 128, false);
    const auto project = text(args, "projectId", 1024, args.contains("projectId"));
    StartDestinations destinations;
    const auto routeForName = [&](std::string_view name) { return taskRoute(bot, routing, name, &linked); };
    const auto resolveProject = [&](TaskRoute& route, std::string_view name) {
        if (route.projectId.empty()) route.projectId = rememberedT3Project(bot, route.environmentId);
        if (route.projectId.empty())
            if (const auto* projects = linked.projects(route); projects && projects->size() == 1) route.projectId = projects->front().id;
        if (route.projectId.empty()) throw ToolError("Choose a listed projectId for " + std::string(name) + ".");
    };
    destinations.commit = verifiedCommit(text(args, "commit", 64, false));
    if (const auto environments = args.find("environments"); environments != args.end()) {
        if (!environment.empty() || !project.empty() || !sessionRef.empty() || selectedSession)
            throw ToolError("Choose either multiple environments or a single destination for this request");
        if (!environments->is_array() || environments->empty()) throw ToolError("Choose one or more names or IDs from task.environments");
        std::set<std::pair<std::string, std::string>> selected;
        for (const auto& choice : *environments) {
            const auto selection = choice.is_object() ? choice : Json{{"environment", choice}};
            if (selection.size() != (selection.contains("projectId") ? 2 : 1))
                throw ToolError("Use environment and projectId to select a destination.");
            const auto name = text(selection, "environment", maxEnvironmentSelectorBytes, true);
            const auto selectedProject = text(selection, "projectId", 1024, selection.contains("projectId"));
            auto route = routeForName(name);
            if (route.environmentId.empty()) throw ToolError(unavailableDestination(linked, name));
            linked.chooseProject(route, selectedProject);
            resolveProject(route, name);
            if (!selected.emplace(route.environmentId, route.projectId).second)
                throw ToolError("Choose each environment and project only once");
            if (!selectedProject.empty()) rememberT3Project(bot, route.environmentId, route.projectId);
            destinations.targets.push_back({name, std::move(route)});
        }
        if (destinations.targets.size() == 1) destinations.targets.front().name.clear();
        return destinations;
    }
    if (!sessionRef.empty() && (!selectedSession || !sessionReadStorage.permitsWorkSession(message, *selectedSession)))
        throw ToolError("The selected T3 Session is unavailable. Search for it again and check its connection.");
    if (selectedSession) {
        if (!environment.empty() || !project.empty())
            throw ToolError("A selected T3 Session fixes the destination. Omit environment and projectId.");
        permissions.secretRedactor(bot).requirePublic(selectedSession->target.threadId);
        destinations.targets.push_back(
            {{}, {selectedSession->target.environmentId, selectedSession->projectId, selectedSession->target.gatewayEnvironmentId},
             selectedSession->target.threadId});
        return destinations;
    }
    auto route = environment.empty() ? taskRoute(bot, routing, environment) : routeForName(environment);
    if (route.environmentId.empty()) throw ToolError(unavailableDestination(linked, environment));
    linked.chooseProject(route, project);
    resolveProject(route, environment.empty() ? route.environmentId : environment);
    if (!project.empty()) rememberT3Project(bot, route.environmentId, route.projectId);
    destinations.targets.push_back({{}, std::move(route)});
    return destinations;
}

RunTarget TaskRouting::newSessionTarget(const conversation::Message& message, const Json& args, const TaskSession* current,
                                        const TaskDestinations& linked) {
    using conversation_storage::text;
    using conversation_storage::ToolError;
    const auto environment = text(args, "environment", maxEnvironmentSelectorBytes, false);
    const auto project = text(args, "projectId", 1024, args.contains("projectId"));
    RunTarget target;
    if (current) target = {current->name, {current->environmentId, current->projectId, current->gatewayEnvironmentId}};
    if (!environment.empty()) {
        target = {{}, taskRoute(message.bot, message.routing, environment, &linked)};
        if (target.route.environmentId.empty()) throw ToolError(unavailableDestination(linked, environment));
    } else if (!current) {
        target.route = taskRoute(message.bot, message.routing, {});
        if (target.route.environmentId.empty()) throw ToolError(unavailableDestination(linked, {}));
    }
    linked.chooseProject(target.route, project);
    if (target.route.projectId.empty()) {
        const auto* projects = linked.projects(target.route);
        target.route.projectId = projects ? selectT3Project(*projects, {}, rememberedT3Project(message.bot, target.route.environmentId))
                                          : rememberedT3Project(message.bot, target.route.environmentId);
        if (target.route.projectId.empty())
            throw ToolError(projects && projects->empty() ? "Add or unarchive a project in the selected T3 environment."
                                                          : "Choose a listed projectId for the selected T3 environment.",
                            projects ? Json{{"projects", projectChoices(*projects, permissions.secretRedactor(message.bot))}} : Json::object());
    }
    if (!project.empty()) rememberT3Project(message.bot, target.route.environmentId, target.route.projectId);
    permissions.secretRedactor(message.bot).requirePublic({target.route.environmentId, target.route.projectId, target.route.gatewayEnvironmentId});
    return target;
}

Json runTargetJson(const RunTarget& target) {
    const auto& [environment, project, gateway] = target.route;
    Json data{{"name", target.name}, {"environmentId", environment}, {"projectId", project}};
    if (!gateway.empty() && gateway != environment) data["gatewayEnvironmentId"] = gateway;
    if (!target.threadId.empty()) data["threadId"] = target.threadId;
    return data;
}

}
