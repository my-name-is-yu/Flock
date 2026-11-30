#pragma once

#include "session_send_receipt.hpp"
#include "flock/json.hpp"
#include "flock/types.hpp"

#include <map>
#include <optional>
#include <string_view>

namespace flockv0 {
class Database;
class SecretStorage;
class SessionParticipationRecords;

// What T3 answered when a turn sent a message to a Session, and the record of the Run that send started.
class SessionSendReceipts {
public:
    SessionSendReceipts(Database& database, SecretStorage& secretStorage, SessionParticipationRecords& sessionParticipations)
        : database(database), secretStorage(secretStorage), sessionParticipations(sessionParticipations) {}

    void persist(Id message, const SessionSendReceipt&, std::optional<Seconds> interruptAt = {});
    void saveResult(std::string_view bot, Id message, int step, Json result);
private:
    bool recordRun(Id message, const SessionSendReceipt&, std::optional<Seconds> interruptAt = {});

    Database& database;
    SecretStorage& secretStorage;
    SessionParticipationRecords& sessionParticipations;
};
}
