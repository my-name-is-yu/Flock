#include "conversation_messages.hpp"
#include "conversation_storage.hpp"
#include "database.hpp"
#include "web_identity_state.hpp"
#include "flock/policy.hpp"

#include <exception>
#include <optional>
#include <string>

namespace flockv0 {
using conversation::Message;
using conversation::PrincipalSource;

Message ConversationMessages::load(Id id) const {
    auto row = database.query(R"SQL(
SELECT m.reply_to,m.bot_id,m.text,c.scope_key,m.routing,m.person_id,m.person_root,m.principal_source FROM messages m
LEFT JOIN channel_messages c ON c.message_id=m.id WHERE m.id=?
)SQL",
                              {id});
    if (!row.next()) throw Conflict("Conversation message is missing");
    Message message{id,
                    row.number(0),
                    row.string(1),
                    row.string(2),
                    row.string(3),
                    row.json(4),
                    {row.string(5), row.number(6) != 0},
                    static_cast<PrincipalSource>(row.number(7))};
    message.botOrigin = botOrigin(message);
    return message;
}

bool ConversationMessages::botOrigin(const Message& message) const {
    if (message.principalSource == PrincipalSource::automation) return true;
    const auto* routing = &message.routing;
    Json parentRouting;
    auto id = message.id;
    while (true) {
        if (routing->contains("botMessage") || routing->contains("sessionInvitation")) return true;
        const auto wake = routing->find("sessionWake");
        if (wake == routing->end()) return false;
        // Wakes inherit their stored source. A person's reply remains their own message.
        const auto source = conversation_storage::integer(*wake, "sourceMessageId");
        if (source <= 0 || source >= id) return true;
        auto parent = database.query("SELECT routing FROM messages WHERE id=? AND bot_id=? AND person_id=?",
                                     {source, message.bot, message.admittedActor.id});
        if (!parent.next()) return true;
        parentRouting = parent.json(0);
        routing = &parentRouting;
        id = source;
    }
}

Person ConversationMessages::actor(const Message& message) const {
    const auto& admitted = message.admittedActor;
    switch (message.principalSource) {
    case PrincipalSource::trusted: return admitted;
    case PrincipalSource::channel: return {admitted.id, false};
    case PrincipalSource::gitWebhook:
    case PrincipalSource::automation: return {};
    case PrincipalSource::session: {
        try {
            return sessionActor(admitted.id);
        } catch (const std::exception&) {
            return {};
        }
    }
    case PrincipalSource::web: {
        if (!webIdentity.resolve) return {};
        try {
            if (const auto root = webIdentity.resolve(admitted.id)) return {admitted.id, *root};
        } catch (const std::exception&) {
            return {};
        }
        return {};
    }
    }
    return {};
}

Person ConversationMessages::sessionActor(std::string_view person) const {
    if (webIdentity.resolve) {
        if (const auto root = webIdentity.resolve(person)) return {std::string(person), *root};
    } else if (person == localOwner.id && !permissions.requiresIdentity())
        return localOwner;
    return {};
}
}
