#include "flock/bot_access.hpp"
#include "flock/environment.hpp"
#include "flock/policy_rules.hpp"
#include "flock/bot_lifecycle.hpp"
#include "flock/conversation_intake.hpp"
#include "flock/task_control.hpp"
#include "flock/task_history.hpp"
#include "flock/task_list.hpp"
#include "bots.hpp"
#include "bot_skills.hpp"
#include "demo.hpp"
#include "chatgpt_web.hpp"
#include "model.hpp"
#include "git_github.hpp"
#include "flock/settings_access.hpp"
#include "settings_connections.hpp"
#include "settings_system.hpp"
#include "t3_connection_setup.hpp"
#include "flock/tasks.hpp"
#include "flock/git_events.hpp"
#include "flock/bot_change.hpp"
#include "flock/bot_profile.hpp"
#include "flock/external_mcp.hpp"
#include "flock/identity.hpp"
#include "flock/intake.hpp"
#include "flock/json.hpp"
#include "flock/model_error.hpp"
#include "flock/person.hpp"
#include "flock/policy.hpp"
#include "flock/runtime.hpp"
#include "flock/runtime_options.hpp"
#include "flock/soul_loader.hpp"
#include "flock/store.hpp"
#include "flock/store_options.hpp"
#include "flock/t3.hpp"
#include "flock/t3_connection.hpp"
#include "flock/t3_mcp.hpp"
#include "flock/task.hpp"
#include "flock/types.hpp"
#include "flock/usage_report.hpp"
#include "flock/web.hpp"
#include "flock/task_target.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace flockv0::app {
namespace {
constexpr std::string_view usage = R"(Usage: flock [--home DIRECTORY] COMMAND

  run [--fixed] [--no-web] [--port PORT]
  bots
  rules list
  mode [full|supervised]
  rules add allow|ask|never ACTION TARGET
  rules remove allow|ask|never ACTION TARGET
  message BOT TEXT
  tasks [BOT] [--before ID] [--limit N]
  status TASK
  history TASK [--after ID] [--limit N]
  usage [--since UNIX_SECONDS]
  answer TASK WAIT REVISION GENERATION TEXT
  cancel TASK [WAIT REVISION GENERATION]
  t3 connect [MCP_URL] [--port PORT]
  t3 reconnect ENVIRONMENT [--port PORT]
  t3 disconnect ENVIRONMENT
  external-mcp connect PERSON BOT [BOT ...]
  external-mcp disconnect CONNECTION_ID
  model login [--print-url] [--reconsent]
  model status
  model models

State defaults to $FLOCK_HOME or ~/.config/flock. Quote messages and answers
containing spaces. Run --fixed uses local demo adapters for both model and T3.
)";

class Arguments {
public:
    Arguments(int argc, char** argv) : remaining_(argc - 1), next_(argv + 1) {}
    bool empty() const { return remaining_ == 0; }
    std::string_view peek() const { return empty() ? std::string_view{} : *next_; }
    std::string pop(std::string_view what) {
        if (empty()) throw Conflict("Expected " + std::string(what));
        --remaining_;
        return *next_++;
    }
    void end() const {
        if (!empty()) throw Conflict("Unexpected argument: " + std::string(peek()));
    }
private:
    int remaining_;
    char** next_;
};

Id integer(std::string_view input, std::string_view name, Id lower = 1, Id upper = INT64_MAX) {
    Id value = 0;
    const auto [end, error] = std::from_chars(input.data(), input.data() + input.size(), value);
    if (error != std::errc{} || end != input.data() + input.size() || value < lower || value > upper)
        throw Conflict("Invalid " + std::string(name));
    return value;
}

Id number(Arguments& args, std::string_view name, Id lower = 1, Id upper = INT64_MAX) {
    return integer(args.pop(name), name, lower, upper);
}

std::filesystem::path homePath(Arguments& args) {
    if (args.peek() == "--home") {
        args.pop("--home");
        const auto path = args.pop("Flock home");
        if (path.empty()) throw Conflict("Flock home must not be empty");
        return std::filesystem::absolute(path);
    }
    if (const auto* configured = std::getenv(environment::home); configured && *configured) return std::filesystem::absolute(configured);
    if (const auto* home = std::getenv("HOME"); home && *home) return std::filesystem::path(home) / ".config" / "flock";
    throw Conflict("Set FLOCK_HOME or provide --home DIRECTORY");
}

Store openStore(const std::filesystem::path& home) {
    return Store(home / "flock.sqlite3");
}

Json activeBotCards(Store& store, Json cards) {
    const BotLifecycle lifecycle(store);
    cards.erase(std::remove_if(cards.begin(), cards.end(),
                               [&](const Json& card) { return lifecycle.botDeleted(card.at("id").get_ref<const std::string&>()); }),
                cards.end());
    return cards;
}

void print(const Json& value) {
    std::cout << value.dump(2, ' ', false, Json::error_handler_t::replace) << '\n';
}

int modelCommand(Arguments& args, const std::filesystem::path& home) {
    ChatGPTModel model(home / "credentials" / "chatgpt");
    const auto action = args.pop("model command");
    if (action == "login") {
        bool printUrl = false, reconsent = false;
        while (!args.empty()) {
            const auto option = args.pop("login option");
            if (option == "--print-url")
                printUrl = true;
            else if (option == "--reconsent")
                reconsent = true;
            else
                throw Conflict("Unknown model login option: " + option);
        }
        const auto result = model.login(printUrl, reconsent);
        print(result);
        if (!result.value("planUsage", false)) {
            std::cerr << "Use 'flock model login --reconsent' to grant ChatGPT plan usage.\n";
            return 1;
        }
    } else if (action == "status") {
        args.end();
        print(model.status());
    } else if (action == "models") {
        args.end();
        print(model.models());
    } else
        throw Conflict("Unknown model command: " + action);
    return 0;
}

int t3Command(Arguments& args, const std::filesystem::path& home) {
    const auto action = args.pop("T3 command");
    if (action != "connect" && action != "reconnect" && action != "disconnect") throw Conflict("Unknown T3 command");
    if (action == "disconnect") {
        const auto environment = args.pop("canonical environment ID");
        args.end();
        auto store = openStore(home);
        disconnectT3(store, environment);
        print({{"environmentId", environment}, {"connected", false}});
        return 0;
    }
    using Source = T3ConnectRequest::Source;
    T3ConnectRequest request{Source::Local, {}};
    if (action == "reconnect")
        request = {Source::Saved, args.pop("canonical environment ID")};
    else if (!args.peek().empty() && !args.peek().starts_with("--")) {
        request = {Source::Url, args.pop("T3 connection URL")};
        validateT3McpUrl(request.value);
    }
    unsigned port = 0;
    while (!args.empty()) {
        const auto flag = args.pop("T3 connection option");
        if (flag == "--port")
            port = static_cast<unsigned>(number(args, "port", 1, 65535));
        else
            throw Conflict("Unknown T3 connection option: " + flag);
    }
    const auto result = connectT3(home, request, port, [](const std::string& authorization) {
        std::cerr << "Open this URL in your browser to authorize Flock's T3 connection.\n" << authorization << '\n';
    });
    if (result.portChanged)
        std::cerr << "Flock Session tools use Web port " << result.port << ". Restart 'flock run' if it is already running.\n";
    print({{"environmentId", result.environmentId},
           {"connected", true},
           {"port", result.port},
           {"configuredProviders", result.configuredProviders}});
    return 0;
}

int externalMcpCommand(Arguments& args, const std::filesystem::path& home, const Bots& bots) {
    const auto action = args.pop("external MCP command");
    if (action == "connect") {
        const auto person = args.pop("Flock person");
        std::vector<std::string> authorizedBots;
        do {
            const auto bot = args.pop("Bot ID");
            bots.get(bot);
            authorizedBots.emplace_back(bot);
        } while (!args.empty());
        auto store = openStore(home);
        const SettingsAccess access(store, std::getenv(environment::webIdentitiesFile));
        const auto credential = ExternalMcp(store).connect(person, authorizedBots);
        print({{"connectionId", credential.connectionId}, {"bearerToken", credential.bearerToken}});
    } else if (action == "disconnect") {
        const auto id = args.pop("external MCP connection ID");
        args.end();
        auto store = openStore(home);
        ExternalMcp(store).disconnect(id);
        print({{"connectionId", id}, {"connected", false}});
    } else
        throw Conflict("Unknown external MCP command");
    return 0;
}

// Whether a settings view shows a saved value that the running Flock does not use yet.
bool unapplied(const Json& view) {
    if (!view.is_object()) return false;
    for (const auto& [key, value] : view.items()) {
        if (key == "pending"
                ? value == true || (value.is_object() && std::ranges::any_of(value, [](const Json& item) { return item == true; }))
                : unapplied(value))
            return true;
    }
    return false;
}

volatile std::sig_atomic_t stopRequested = 0;
void requestStop(int) {
    stopRequested = 1;
}

void daemon(Arguments& args, const std::filesystem::path& home, Bots& bots) {
    bool fixed = false, web = true;
    std::optional<unsigned> port;
    while (!args.empty()) {
        const auto option = args.pop("run option");
        if (option == "--fixed")
            fixed = true;
        else if (option == "--no-web")
            web = false;
        else if (option == "--port")
            port = static_cast<unsigned>(number(args, "port", 0, 65535));
        else
            throw Conflict("Unknown run option: " + option);
    }
    const IntakeResolver intake = [&](std::string_view botId, std::string_view request) { return bots.get(botId).intake(request); };
    std::function<Json()> setupModelCatalog;
    const auto reportSchedule = [](std::string_view id, std::string_view error) {
        std::cerr << "Flock Bot " << id << ": " << error << '\n';
    };
    const auto loadSetupModelCatalog = [&] {
        try {
            return setupModelCatalog();
        } catch (const ModelError&) {
            return Json::array();
        }
    };
    unsigned boundPort = 0;
    std::atomic<bool> portChange = true;
    for (bool reload = true; reload && !stopRequested;) {
        // A saved setting rebuilds the running Flock instead of waiting for a restart.
        RuntimeOptions options;
        std::atomic<bool> reloadRequested = false;
        std::atomic<bool> skillsChanged = false;
        ChangeInstallationSettings changeInstallation;
        Store store(home / "flock.sqlite3", {.memorySeed = [&](std::string_view id) { return bots.initialMemory(id); },
                                             .saveBotSetup =
                                                 [&](Store& target, std::string_view id, const BotSetupEdit& edit, const Json& catalog) {
                                                     bots.saveSetup(&target, id, edit, options.clock(), reportSchedule, catalog,
                                                                    edit.image ? std::optional(*edit.image) : std::nullopt);
                                                     skillsChanged = true;
                                                 },
                                             .botSetupCatalog = loadSetupModelCatalog,
                                             .changeInstallationSettings =
                                                 [&](const Person& actor, std::string_view section, const Json& change) {
                                                     return changeInstallation(actor, section, change);
                                                 }});
        // A launch with an automatic port keeps the port it got when settings rebuild Flock.
        SettingsSystem system(home, port == 0u && boundPort ? std::optional(boundPort) : port);
        const auto startedAt =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        SettingsConnections connections(home);
        SettingsAccess access(store, std::getenv(environment::webIdentitiesFile));
        const auto identities = access.identities();
        const auto syncBotSkills = [&] {
            if (web && !fixed) syncT3BotSkills(home, store, bots, identities.resolveRoot);
        };
        const auto savedPort = T3Connections(store).port();
        if (savedPort && !web)
            std::cerr << "Warning: Flock Session tools cannot reach Flock in headless mode. Start 'flock run' with Web enabled.\n";
        if (const auto token = connections.githubToken(); !token.empty()) {
            options.gitHost = makeGitHubHost(token);
            GitEvents(store).protectGitCredential(token);
        }
        std::unique_ptr<Model> model;
        std::unique_ptr<T3> t3;
        std::optional<ChatGPTWeb> chatgptWeb;
        if (fixed) {
            model = makeDemoModel();
            t3 = makeDemoT3();
        } else {
            auto chatgpt = std::make_unique<ChatGPTModel>(home / "credentials" / "chatgpt");
            chatgptWeb.emplace(*chatgpt, access);
            model = std::move(chatgpt);
            t3 = makeT3Mcp(home / "credentials" / "t3");
        }
        options.requireT3Connection = !fixed;
        options.botTools = connections.loadTools();
        options.peers = [&](std::string_view botId) { return bots.peers(store, botId); };
        options.automationError = [](std::string_view error) { std::cerr << "Unable to fire automations: " << error << '\n'; };
        options.storageContention = [](std::string_view error) { std::cerr << "Flock storage busy: " << error << '\n'; };
        options.intake = intake;
        options.modelCatalog = loadSetupModelCatalog;
        const SoulLoader soul = [&](std::string_view botId) { return bots.soul(botId); };
        options.applyBotChange = [&](const BotChange& change, const Json& catalog) {
            bots.apply(change, catalog);
            skillsChanged = true;
        };
        options.reconcileBotCreation = [&](const BotChange& change) { return bots.reconcileCreation(change); };
        std::optional<Runtime> runtime;
        runtime.emplace(store, *model, *t3, soul, options);
        bots.syncSchedules(store, options.clock(), reportSchedule);
        WebCallbacks callbacks{
            [&] { return activeBotCards(store, bots.cards()); },
            intake,
            [&](const Person& creator, const Json& profile, const std::optional<AvatarImage>& image) {
                const auto catalog = profile.is_object() ? loadSetupModelCatalog() : Json::array();
                auto created = BotAccess{store}.createOwnedBot(creator, [&](const auto& publishOwned) {
                    return bots.create(
                        profile, image, publishOwned,
                        [&](auto bot, auto environment, auto project) {
                            BotAccess{store}.rememberProjectAssignment(creator, bot, environment, project);
                        },
                        catalog);
                });
                syncBotSkills();
                return created;
            },
            {},
            [&](std::string_view botId) { return bots.avatarImage(botId); },
            identities.authenticate,
            options.clock,
        };
        callbacks.resolveIdentity = identities.resolveRoot;
        callbacks.configuredPerson = identities.resolvePerson;
        callbacks.identityRequired = [&access] { return access.enabled(); };
        connections.configureChannels(store, callbacks);
        callbacks.sessionT3 = t3.get();
        callbacks.demoMode = fixed;
        callbacks.botDeleted = syncBotSkills;
        if (chatgptWeb)
            chatgptWeb->configure(callbacks);
        else {
            callbacks.modelStatus = [] { return Json{{"connected", true}, {"demo", true}}; };
            callbacks.modelCatalog = [] { return Json::array({{{"slug", "demo"}, {"displayName", "Demo"}}}); };
        }
        setupModelCatalog = callbacks.modelCatalog;
        callbacks.updateBot = [&](const Person& editor, std::string_view botId, const Json& profile,
                                  const std::optional<AvatarImage>& image) {
            const auto catalog = field(profile, "reasoningEffort").empty() ? Json::array() : loadSetupModelCatalog();
            if (profile.contains("sessionModel") || profile.contains("workspaceStrategy"))
                return bots.saveSetup(&store, botId, {profile, {}}, options.clock(), reportSchedule, catalog);
            if (botRunSettingCount(profile))
                return bots.updateRunSettings(store, botId, profile, options.clock(), reportSchedule, catalog, &editor);
            auto saved = bots.updateProfile(botId, profile, image);
            if (profile.contains("name")) syncBotSkills();
            return saved;
        };
        callbacks.installationSettings = [&](const Person& actor) {
            auto availableConnections = connections.view();
            availableConnections.at("channels")["canManageHost"] = actor == localOwner;
            return Json{{"startedAt", startedAt},
                        {"access", access.view(actor)},
                        {"system", system.view(T3Connections(store).port())},
                        {"connections", std::move(availableConnections)}};
        };
        callbacks.changeInstallationSettings = [&](const Person& actor, std::string_view section, const Json& args) {
            if (section == "access") return access.change(actor, args);
            if (section == "channels" && actor != localOwner) {
                const auto action = args.value("action", "");
                if (action == "saveMachine" || action == "removeMachine" || (action == "options" && args.contains("sessionCredential")))
                    throw AccessDenied{};
            }
            auto result = section == "system" ? system.change(args, T3Connections(store).port()) : connections.change(section, args);
            if (unapplied(result) && result.is_object()) {
                reloadRequested = true;
                if (section == "system" && args.contains("port")) portChange = true;
                unsigned target = 0;
                try {
                    if (portChange)
                        target = SettingsSystem(home, port == 0u && boundPort ? std::optional(boundPort) : port)
                                     .startupPort(T3Connections(store).port());
                } catch (const std::exception&) {
                }
                result["reload"] = {{"startedAt", startedAt}, {"port", target ? target : boundPort}};
            }
            return result;
        };
        changeInstallation = callbacks.changeInstallationSettings;
        callbacks.botChannels = [&](std::string_view bot) { return connections.botChannels(bot); };
        callbacks.changeBotChannel = [&](std::string_view bot, const Json& args) {
            auto result = connections.changeBotChannel(bot, args, store);
            if (unapplied(connections.view())) reloadRequested = true;
            return result;
        };
        T3WebSetup t3Setup(home);
        t3Setup.configure(callbacks, store, !fixed);
        std::mutex remoteUrlMutex;
        std::string remoteUrl;
        callbacks.remoteSessionMcpUrl = [&] {
            std::lock_guard lock(remoteUrlMutex);
            return remoteUrl;
        };
        const auto remoteCallbacks = callbacks;
        std::unique_ptr<WebServer> server, remoteServer;
        if (web) {
            callbacks.githubWebhookSecret = connections.githubWebhookSecret();
            // Only a port save moves Flock. Other settings rebuild it on the port it already serves.
            const auto chosenPort = portChange || !boundPort ? system.startupPort(savedPort) : 0u;
            const auto firstPort = chosenPort ? chosenPort : boundPort;
            portChange = false;
            const auto onBound = [&](unsigned bound) {
                boundPort = bound;
                rebindT3Port(store, bound);
                system.listenerStarted(bound);
                t3Setup.listeningOn(bound);
            };
            try {
                server = startWeb(store, firstPort, callbacks, onBound);
            } catch (const std::exception&) {
                const auto recovery = system.recoveryPort(savedPort);
                if (!recovery || *recovery == firstPort) throw;
                std::cerr << "Could not apply the saved Web port. Starting Flock on its previous port.\n";
                server = startWeb(store, *recovery, std::move(callbacks), onBound);
            }
            syncBotSkills();
            std::cout << "Flock Web UI at http://127.0.0.1:" << server->port() << std::endl;
            if (const auto& address = system.remoteAddress()) {
                try {
                    remoteServer = startRemoteSessionMcp(store, *address, server->port(), remoteCallbacks);
                    std::lock_guard lock(remoteUrlMutex);
                    remoteUrl = remoteSessionMcpUrl(*address, server->port());
                    std::cout << "Flock Session tools for other computers at " << remoteUrl << std::endl;
                } catch (const std::exception& error) {
                    std::cerr << error.what() << ". Check the address for other computers in Flock settings.\n";
                }
            }
        }
        std::signal(SIGINT, requestStop);
        std::signal(SIGTERM, requestStop);
        if (!web) std::cout << "Flock Runtime is running in headless mode." << std::endl;

        while (!stopRequested && !reloadRequested) {
            if (skillsChanged.exchange(false)) syncBotSkills();
            runtime->tickConcurrent();
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        // Finish the running work while the Web listener still serves, then rebuild.
        runtime->requestStop();
        runtime.reset();
        reload = reloadRequested;
    }
}

void operate(const std::filesystem::path& home, const std::string& operation, Arguments& args) {
    const auto task = number(args, "task ID");
    auto store = openStore(home);
    const auto status = Tasks(store).task(task);
    auto target = TaskTarget::from(status.task, 0);
    if (operation != "cancel" || !args.empty()) {
        target.waitId = number(args, "wait ID");
        target.revision = number(args, "revision ID", 0);
        target.generation = number(args, "generation", 0);
    }
    Json details = Json::object();
    if (operation == "answer") details["text"] = args.pop("answer");
    args.end();

    TaskControl(store).operate(localOwner, target, operation, details);
    print(taskJson(Tasks(store).task(task)));
}

void taskCommand(const std::filesystem::path& home, const std::string& command, Arguments& args) {
    Id task = 0, cursor = 0;
    unsigned limit = 50;
    std::string bot;
    if (command == "history")
        task = number(args, "task ID");
    else if (!args.empty() && !args.peek().starts_with("--"))
        bot = args.pop("Bot ID");
    while (!args.empty()) {
        const auto flag = args.pop("pagination option");
        if ((command == "history" && flag == "--after") || (command == "tasks" && flag == "--before"))
            cursor = number(args, "cursor", 0);
        else if (flag == "--limit")
            limit = static_cast<unsigned>(number(args, "limit", 1, 200));
        else
            throw Conflict("Unknown pagination option: " + flag);
    }
    auto store = openStore(home);
    if (command == "history") {
        if (!Tasks(store).hasTask(task)) throw Conflict("Task does not exist");
        print(TaskHistory(store).history(task, cursor, limit));
    } else
        print(taskJson(TaskList(store).tasks(bot, cursor, limit)));
}

void rulesCommand(const std::filesystem::path& home, Arguments& args) {
    const auto command = args.pop("rules command");
    auto store = openStore(home);
    PolicyRules rules{store};
    if (command == "list") {
        args.end();
    } else {
        if (command != "add" && command != "remove") throw Conflict("Unknown rules command");
        const auto kind = parseRuleKind(args.pop("rule kind"));
        if (!kind) throw Conflict("Unknown rule kind");
        const auto action = parseAction(args.pop("policy action"));
        if (!action) throw Conflict("Unknown policy action");
        const auto target = args.pop("target");
        args.end();
        rules.changeRule(localOwner, *kind, *action, target, command == "add");
    }
    print(rules.rules());
}

int runCli(Arguments& args) {
    if (args.empty() || args.peek() == "--help" || args.peek() == "-h") {
        std::cout << usage;
        return 0;
    }
    const auto home = homePath(args);
    const auto command = args.pop("command");
    if (command == "--help" || command == "-h") {
        std::cout << usage;
        return 0;
    }
    if (command == "model") return modelCommand(args, home);
    if (command == "t3") return t3Command(args, home);
    Bots bots(home / "bots");
    if (command == "external-mcp") return externalMcpCommand(args, home, bots);
    if (command == "bots") {
        args.end();
        auto cards = bots.cards();
        if (std::filesystem::exists(home / "flock.sqlite3")) {
            auto store = openStore(home);
            cards = activeBotCards(store, std::move(cards));
        }
        print(cards);
    } else if (command == "run")
        daemon(args, home, bots);
    else if (command == "rules")
        rulesCommand(home, args);
    else if (command == "mode") {
        auto store = openStore(home);
        if (!args.empty()) {
            const auto mode = args.pop("mode");
            args.end();
            PolicyRules{store}.setMode(localOwner, mode);
        }
        std::cout << Policy{store}.mode() << '\n';
    } else if (command == "message") {
        const auto botId = args.pop("Bot ID");
        const auto message = args.pop("message");
        args.end();
        Intake intake;
        try {
            intake = bots.get(botId).intake(message);
        } catch (const std::exception&) {
            const auto known = bots.ids();
            if (std::ranges::find(known, botId) == known.end()) throw;
            // A known Bot can accept messages before its Session settings are complete.
            intake.botId = botId;
            intake.request = message;
        }
        auto store = openStore(home);
        print(ConversationIntake(store).receive(localOwner, intake, actionId(), message));
    } else if (command == "status") {
        const auto id = number(args, "task ID");
        args.end();
        auto store = openStore(home);
        print(taskJson(Tasks(store).task(id)));
    } else if (command == "usage") {
        Seconds since = 0;
        if (args.peek() == "--since") {
            args.pop("--since");
            since = number(args, "--since", 0);
        }
        args.end();
        auto store = openStore(home);
        print(UsageReport(store).report(since));
    } else if (command == "history" || command == "tasks")
        taskCommand(home, command, args);
    else if (command == "answer" || command == "cancel")
        operate(home, command, args);
    else
        throw Conflict("Unknown command: " + command + ". Run 'flock --help'.");
    return 0;
}
}
}

int main(int argc, char** argv) {
    // ChatGPT's in-process TLS transport must not write session keys to disk.
    unsetenv("SSLKEYLOGFILE");
    try {
        flockv0::app::Arguments args(argc, argv);
        return flockv0::app::runCli(args);
    } catch (const std::exception& error) {
        std::cerr << "flock: " << error.what() << '\n';
        return 1;
    }
}
