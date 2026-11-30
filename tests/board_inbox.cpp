#include "flock/conversation_intake.hpp"
#include "support.hpp"
#include "flock/task_control.hpp"
#include "flock/task_history.hpp"
#include "flock/task_list.hpp"
#include "flock/tasks.hpp"
#include "flock/secret_ref.hpp"
#include "flock/decision_errors.hpp"
#include "flock/conversations.hpp"
#include "flock/board_inbox.hpp"
#include "flock/decision.hpp"
#include "flock/intake.hpp"
#include "flock/json.hpp"
#include "flock/model.hpp"
#include "flock/person.hpp"
#include "flock/bot_access.hpp"
#include "flock/secret_requests.hpp"
#include "flock/run_ref.hpp"
#include "flock/runtime.hpp"
#include "flock/store.hpp"
#include "flock/t3.hpp"
#include "flock/t3_command.hpp"
#include "flock/task.hpp"
#include "flock/task_interaction.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <iostream>
#include <sqlite3.h>
#include <exception>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <unistd.h>

using namespace flockv0;

namespace {
const Person owner{"owner", true}, alice{"alice"}, bob{"bob"}, reader{"reader"};

using flockv0::test::check;
using flockv0::test::TemporaryDirectory;

template <class Error, class Work> void rejected(Work work, std::string_view message) {
    try {
        work();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error(std::string(message));
}

struct Database {
    sqlite3* db = nullptr;
    explicit Database(const std::filesystem::path& path) {
        check(sqlite3_open(path.c_str(), &db) == SQLITE_OK, "could not open fixture database");
    }
    ~Database() { sqlite3_close(db); }
    Id exec(const std::string& sql) {
        Id value = 0;
        const auto read = [](void* context, int count, char** fields, char**) {
            if (count && fields[0]) *static_cast<Id*>(context) = std::strtoll(fields[0], nullptr, 10);
            return 0;
        };
        if (sqlite3_exec(db, sql.c_str(), read, &value, nullptr) != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
        return value;
    }
};

Intake intake(std::string bot, std::string text, std::string project, Json config = Json::object()) {
    return {std::move(bot), std::move(text), "sandbox", std::move(project), std::move(config)};
}

Json row(const Json& rows, std::string_view key, const Json& value) {
    for (const auto& item : rows)
        if (item.at(key) == value) return item;
    throw std::runtime_error("Missing row for " + std::string(key) + " " + value.dump());
}

InboxTarget target(const Json& item) {
    return {item.at("botId"),           parseInboxKind(item.at("itemKind").get<std::string>()),
            item.at("itemId"),          item.at("waitId"),
            item.at("taskId"),          item.at("targetRevision"),
            item.at("targetGeneration")};
}

InboxTarget pending(Store& store, InboxKind kind, std::string_view bot = {}) {
    return target(row(Inbox(store).inbox(owner, bot), "itemKind", inboxKindName(kind)));
}

void exercise(const std::filesystem::path& path) {
    using enum InboxKind;
    Store store(path);
    Database db(path);
    BotAccess botAccess{store};
    SecretRequests secretRequests{store};
    botAccess.setMember(owner, "report", alice.id, true);
    botAccess.setMember(owner, "review", alice.id, true);
    botAccess.setMember(owner, "review", bob.id, true);
    botAccess.setMember(owner, "report", reader.id, true);

    const auto secret = secretRequests.requestSecret("review", {"report-credential"});
    for (const auto* kind : {"user_question", "extra_run", "deadline", "model_budget", "conversation_model_budget", "stuck",
                             "conversation_stuck", "pr_review", "pr_reconciliation", "unknown_delivery"})
        rejected<std::invalid_argument>([kind] { parseInboxKind(kind); }, "a removed inbox kind was accepted");
    const auto before = db.exec("PRAGMA data_version");
    const auto inbox = Inbox(store).inbox(alice);
    check(Inbox(store).inbox(alice) == inbox && db.exec("PRAGMA data_version") == before, "refreshing the inbox mutated SQLite");
    check(Inbox(store).inbox(alice, "private").empty() && Inbox(store).inbox(reader, "review").empty(),
          "inbox membership restrictions were ignored");
    check(inbox.size() == 1 && row(inbox, "itemKind", "protected_input").at("itemId") == secret,
          "inbox omitted a pending decision");
    check(!row(inbox, "itemKind", "protected_input").contains("conversationEventId"),
          "inbox invented an anchor for an item without a visible source");
    rejected<AccessDenied>([&] { Inbox(store).decideInbox(reader, pending(store, protected_input), "supply", {{"value", "x"}}); },
                           "a nonmember supplied a secret");
    rejected<std::invalid_argument>([&] { Inbox(store).decideInbox(owner, pending(store, protected_input), "answer", {{"text", "x"}}); },
                                    "a secret request accepted an answer");
    Inbox(store).decideInbox(owner, pending(store, protected_input), "supply", {{"value", "test-vault-value"}});
    check(Inbox(store).decisionHistory(owner).dump().find("test-vault-value") == std::string::npos, "secret was journaled");
    check(Inbox(store).inbox(owner, "review").empty(), "a supplied secret stayed pending");

    secretRequests.requestSecret("review", {"after-restart"});
}

void protectedInputSource(const std::filesystem::path& path) {
    Store store(path);
    SecretRequests secretRequests{store};
    const SecretRef ref{"report-credential"};
    const auto routing = intake("report", "Prepare the report", "question");
    const auto request = secretRequests.requestSecret("report", ref);
    const auto source = ConversationIntake(store).receive(owner, routing, "secret", "First request").at("messageId").get<Id>();
    const auto repeat = ConversationIntake(store).receive(owner, routing, "repeat", "Repeated request").at("messageId").get<Id>();
    check(secretRequests.requestSecret("report", ref, source) == request && secretRequests.requestSecret("report", ref, repeat) == request,
          "repeated protected input changed its request ID");
    const auto inbox = Inbox(store).inbox(owner, "report");
    check(inbox.size() == 1 && inbox.at(0).at("itemId") == request && inbox.at(0).at("request") == "First request" &&
              inbox.at(0).at("conversationEventId") == source,
          "protected input lost its first conversation source");
}

}

int main() {
    try {
        TemporaryDirectory directory;
        const auto path = directory.path / "state.db";
        exercise(path);
        protectedInputSource(directory.path / "protected-input.db");
        Store restarted(path);
        const auto history = Inbox(restarted).decisionHistory(alice);
        check(history.size() == 1 &&
                  row(Inbox(restarted).inbox(alice), "itemKind", "protected_input").at("prompt") == "Supply a value for after-restart",
              "restart lost pending requests or recorded decisions");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
