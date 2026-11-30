#pragma once

#include "flock/bot_change.hpp"
#include "flock/intake.hpp"
#include "flock/json.hpp"
#include "flock/soul_loader.hpp"
#include "flock/types.hpp"
#include <functional>
#include <stop_token>

namespace flockv0 {
class GitHost;
class T3;

enum class CallOutcome { advance, waiting, stop, finished };
struct ConversationCallContext {
    T3& t3;
    const std::function<Seconds()>& clock;
    GitHost* gitHost;
    const ApplyBotChangeWithModelCatalog& applyBotChange;
    const std::function<Json()>& modelCatalog;
    const ReconcileBotCreation& reconcileBotCreation;
    const IntakeResolver& intake;
    const PeerResolver& peers;
    std::stop_token shutdown;
    const SoulLoader* soul = nullptr;
    bool requireT3Connection = false;
};
}
