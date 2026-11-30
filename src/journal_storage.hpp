#pragma once

#include <optional>
#include <string_view>
#include "flock/json.hpp"
#include "flock/types.hpp"

namespace flockv0 {

class ChannelDeliveryQueue;
class Database;
struct ConversationMessageEntry;
struct ConversationReplyEntry;
struct GitPrFollowupEntry;

class JournalStorage {
public:
    JournalStorage(Database& database, ChannelDeliveryQueue& channelDeliveries)
        : database(database), channelDeliveries(channelDeliveries) {}

    Id journal(Id, const GitPrFollowupEntry&);
    Id journalConversationMessage(std::string_view bot, const ConversationMessageEntry&);
    Id journalConversationHandoff(std::string_view bot, Id sourceMessage, std::string_view peerBot, Id peerMessage);
    Id journalConversationReply(std::optional<Id> task, std::string_view bot, const ConversationReplyEntry&);
private:
    Database& database;
    ChannelDeliveryQueue& channelDeliveries;
};
}
