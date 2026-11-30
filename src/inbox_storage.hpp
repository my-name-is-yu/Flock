#pragma once

#include "flock/json.hpp"

#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace flockv0 {
class Database;
class Policy;
class SecretStorage;
struct InboxTarget;
struct Person;
enum class InboxKind;

class PolicyApprovals;
class InboxStorage {
public:
    InboxStorage(Database& database, SecretStorage& secretStorage, Policy& permissions, PolicyApprovals& policyApprovals)
        : database(database), secretStorage(secretStorage), permissions(permissions), policyApprovals(policyApprovals) {}

    Json inbox(const Person&, std::string_view bot) const;
    void decideInbox(const Person&, const InboxTarget&, std::string_view decision, const Json& data);
private:
    std::vector<std::string> visibleBoardBots(const Person&, std::string_view bot) const;

    Database& database;
    SecretStorage& secretStorage;
    Policy& permissions;
    PolicyApprovals& policyApprovals;
};
}
