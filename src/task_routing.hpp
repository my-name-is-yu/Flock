#pragma once

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <utility>
#include <vector>
#include "flock/json.hpp"
#include "flock/session_ref.hpp"
#include "flock/t3.hpp"
#include "flock/types.hpp"

namespace flockv0 {

class Database;
class Policy;
class T3;
class SecretRedactor;
class SessionReadStorage;
struct TaskSession;
struct WorkSession;
namespace conversation {
struct Message;
}

struct TaskRoute {
    std::string environmentId, projectId, gatewayEnvironmentId;
};

// One place a task's work runs: a new Session in a project, or an existing Session when threadId is set.
struct RunTarget {
    std::string name;
    TaskRoute route;
    std::string threadId{};
};

using ProjectCatalog = std::variant<std::vector<T3Project>, std::string>;
Json projectChoices(const std::vector<T3Project>&, const SecretRedactor&);

struct TaskDestinations {
    std::vector<RunTarget> direct;
    std::vector<RunTarget> linked;
    std::vector<std::string> unavailable;
    std::map<std::pair<std::string, std::string>, std::vector<T3Project>> catalogs;
    // What each link lets Sessions do without asking, as T3 reports it, by linked environment and gateway.
    std::map<std::pair<std::string, std::string>, std::string> linkAccess;

    std::string access(const TaskRoute& route) const {
        const auto found = linkAccess.find({route.environmentId, route.gatewayEnvironmentId});
        return found == linkAccess.end() ? std::string{} : found->second;
    }

    const std::vector<T3Project>* projects(const TaskRoute&) const;
    void chooseProject(TaskRoute&, std::string_view project) const;
};
struct StartDestinations {
    std::vector<RunTarget> targets;
    std::string commit;
};
class TaskRouting {
public:
    TaskRouting(Database& database, const Policy& permissions, SessionReadStorage& sessionReadStorage)
        : database(database), permissions(permissions), sessionReadStorage(sessionReadStorage) {}

    std::string rememberedT3Project(std::string_view bot, std::string_view environment) const;
    void rememberT3Project(std::string_view bot, std::string_view environment, std::string_view project);
    ProjectCatalog readProjectCatalog(T3&, std::string_view bot, const TaskRoute&, bool requireConnection);
    std::set<std::string> registeredT3Environments(std::string_view bot);
    TaskRoute taskRoute(std::string_view bot, const Json& routing, std::string_view name, const TaskDestinations* linked = nullptr);
    // Where start_session sends its work: one target, or one per selected environment.
    StartDestinations startDestinations(const conversation::Message&, const Json& args, const WorkSession* selectedSession,
                                        const TaskDestinations& linked);
    // Where send_to_task starts a new Session: the named destination, or the current Session's project.
    RunTarget newSessionTarget(const conversation::Message&, const Json& args, const TaskSession* current, const TaskDestinations& linked);
    TaskDestinations discoverTaskDestinations(T3&, const conversation::Message&, bool listProjects);
    std::string defaultT3Environment(std::string_view bot, std::string_view configured, std::string_view preferred);
    // The preferred project if listed, else the remembered one if listed, else the only project, else none.
    static std::string selectT3Project(const std::vector<T3Project>&, std::string_view preferred, std::string_view remembered);
private:
    Database& database;
    const Policy& permissions;
    SessionReadStorage& sessionReadStorage;
};

Json runTargetJson(const RunTarget&);
}
