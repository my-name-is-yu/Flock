#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>
#include "flock/decision.hpp"
#include "flock/json.hpp"
#include "flock/types.hpp"

namespace flockv0 {

class Database;
class Policy;
class BotLifecycleStorage;
class SecretStorage;
class Model;
class SecretRedactor;
struct ModelInput;
enum class ModelErrorCode;
namespace conversation_storage {
class ToolHistoryCache;
}

bool modelArgumentsContainProtected(const SecretRedactor&, std::string_view tool, const Json& args);
bool repairableModelOutput(ModelErrorCode);

struct ModelCall : Decision {
    std::string rejection;
};

struct CheckedModelTurn {
    std::vector<ModelCall> calls;
    Json usage;
};

class ModelCalls {
public:
    ModelCalls(Database& database, BotLifecycleStorage& botLifecycle, const Policy& permissions, SecretStorage& secretStorage)
        : database(database), botLifecycle(botLifecycle), permissions(permissions), secretStorage(secretStorage) {}

    std::string messageModelScope(Id messageId) const;
    Id recordAttempt(std::string_view scope, std::string_view purpose, Id messageId, Id taskId, Id eventId);
    void recordBotTool(std::string_view scope, Id messageId);
    Id takeReservedConversationCall(Id messageId);
    void releaseModelCall(Id attempt);
    // Whether a call's arguments are checked against the shared redactor rather than the Bot's own.
    static bool usesSharedRedactor(std::string_view tool, const Json& args, bool gitNotification);
    SecretRedactor modelCallRedactor(std::string_view bot, std::string_view tool, const Json& args, bool gitNotification) const;
    ModelCall checkModelCall(std::string_view bot, Decision, const std::vector<std::string>& offered, bool gitNotification);
    // A conversation turn passes the history its tool calls were kept in.
    CheckedModelTurn callModel(std::string_view bot, Model&, ModelInput, conversation_storage::ToolHistoryCache* = nullptr);
private:
    Database& database;
    BotLifecycleStorage& botLifecycle;
    const Policy& permissions;
    SecretStorage& secretStorage;
};
}
