#include "flock/runtime.hpp"
#include "flock/runtime_options.hpp"
#include "channel_storage.hpp"
#include "runtime_lifecycle.hpp"
#include "runtime_maintenance.hpp"
#include "flock/t3.hpp"
#include "flock/types.hpp"
#include "flock/store.hpp"
#include "store_access.hpp"
#include "policy_approvals.hpp"
#include "git_storage.hpp"
#include "turn_runner.hpp"
#include "conversation_turns.hpp"
#include "flock/workspace_tools.hpp"

#include <memory>
#include <utility>

namespace flockv0 {
namespace {
RuntimeOptions withDefaultBotTools(RuntimeOptions options) {
    if (!options.botTools) options.botTools = std::make_shared<BotTools>();
    return options;
}
}

struct Runtime::Impl {
    ChannelStorage& channelStorage;
    ConversationTurns& conversationTurns;
    TurnRunner& turnRunner;
    GitStorage& gitStorage;
    Model& model;
    T3& t3;
    SoulLoader soul;
    RuntimeOptions options;
    runtime::Maintenance maintenance;
    runtime::Workers workers;
    runtime::DatabaseLock lock;

    void runTurn(Id id) {
        turnRunner.runTurn(id, model, t3, soul, options.clock, *options.botTools, options.gitHost.get(), options.applyBotChange,
                           options.modelCatalog, options.reconcileBotCreation, options.intake, options.peers,
                           workers.stopToken(), options.requireT3Connection);
    }

    Impl(StoreAccess::Impl& storage, Model& m, T3& adapter, SoulLoader loader, RuntimeOptions opts)
        : channelStorage(storage.channelStorage), conversationTurns(storage.conversationTurns), turnRunner(storage.turnRunner),
          gitStorage(storage.gitStorage), model(m), t3(adapter), soul(std::move(loader)), options(withDefaultBotTools(std::move(opts))),
          maintenance(storage.database, storage.automationStorage, storage.policyApprovals, options.clock, options.automationError,
                      options.storageContention),
          workers(storage.conversationTurns, storage.sessionMessageStorage, storage.sessionParticipationStorage, channelStorage, t3,
                  maintenance),
          lock(storage.database, storage.path, storage.policyApprovals, options.clock) {}

    ~Impl() { workers.drain(); }
};

Runtime::Runtime(Store& store, Model& model, T3& t3, SoulLoader soul) : Runtime(store, model, t3, std::move(soul), {}) {}

Runtime::Runtime(Store& store, Model& model, T3& t3, SoulLoader soul, RuntimeOptions options)
    : p_(std::make_unique<Impl>(StoreAccess::get(store), model, t3, std::move(soul), std::move(options))) {}
Runtime::~Runtime() = default;
void Runtime::requestStop() {
    p_->workers.requestStop();
}
void Runtime::runConversations() {
    if (p_->workers.stopToken().stop_requested()) return;
    p_->maintenance.settleApprovals();
    p_->gitStorage.deliverGitWebhooks();
    p_->workers.wakeSessions();
    p_->channelStorage.deliverChannels(p_->workers.stopToken());
    constexpr auto messagesPerTick = 20;
    for (int i = 0; i < messagesPerTick && !p_->workers.stopToken().stop_requested(); ++i) {
        const auto pending = p_->conversationTurns.pendingConversations(1, p_->options.clock());
        if (pending.empty()) break;
        p_->runTurn(pending.front().second);
    }
    p_->channelStorage.deliverChannels(p_->workers.stopToken());
}
void Runtime::tick() {
    if (p_->workers.stopToken().stop_requested()) return;
    p_->maintenance.settleApprovals();
    p_->maintenance.fireDueAutomations();
    p_->gitStorage.deliverGitWebhooks();
    p_->workers.wakeSessions();
    for (const auto& [bot, id] : p_->conversationTurns.pendingConversations(runtime::Workers::batchLimit, p_->options.clock()))
        p_->runTurn(id);
    p_->channelStorage.deliverChannels(p_->workers.stopToken());
}
void Runtime::tickConcurrent() {
    if (p_->workers.stopToken().stop_requested()) return;
    p_->maintenance.settleApprovalsIfChanged();
    p_->workers.collectCompleted();
    p_->maintenance.fireDueAutomationsIfChanged();
    p_->maintenance.deferContendedWork("Git notifications", [&] { p_->gitStorage.deliverGitWebhooks(); });
    p_->workers.startChannels();
    p_->workers.stepSessionWake();
    p_->workers.startConversations(p_->options.clock, [impl = p_.get()](Id id) { impl->runTurn(id); });
}
} // namespace flockv0
