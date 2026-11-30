#include "board_inbox_routes.hpp"
#include "flock/bot_id.hpp"
#include "flock/decision_errors.hpp"
#include "http.hpp"
#include "views.hpp"
#include "flock/board_inbox.hpp"
#include "flock/task_control.hpp"
#include "flock/task_target.hpp"
#include "flock/json.hpp"
#include "flock/person.hpp"
#include "flock/policy.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace flockv0::web {
namespace {
using httplib::Request;
using httplib::Response;

std::string parameter(const Request& request, const char* name) {
    if (request.get_param_value_count(name) > 1) throw std::invalid_argument("Repeated query parameter");
    return request.get_param_value(name);
}

Id targetId(const Json& body, const char* field, Id minimum = 0) {
    const auto& value = body.at(field);
    if (!value.is_number_integer() || (value.is_number_unsigned() && value.get<std::uint64_t>() > std::numeric_limits<Id>::max()) ||
        value.get<Id>() < minimum)
        throw std::invalid_argument("Invalid decision target");
    return value.get<Id>();
}

void setBotNames(Json& rows, Store& store, const WebCallbacks& callbacks) {
    if (rows.empty()) return;
    std::map<std::string, std::string, std::less<>> names;
    for (const auto& bot : callbacks.bots()) names.emplace(field(bot, "id"), field(bot, "name"));
    for (auto& row : rows) {
        const auto& id = row.at("botId").get_ref<const std::string&>();
        const auto name = names.find(id);
        if (name != names.end() && !name->second.empty()) row["botName"] = Policy{store}.redactSecrets(id, name->second);
    }
}
}

void boardInboxRoutes(httplib::Server& server, Store& store, const WebCallbacks& callbacks) {
    const auto get = [&](const char* path, const char* key, auto project) {
        server.Get(path, [&store, &callbacks, key, project](const Request& req, Response& res) {
            const auto actor = person(callbacks, req);
            try {
                const auto bot = parameter(req, "bot");
                if (req.has_param("bot") && !validBotId(bot)) return error(res, 400, "invalid_bot");
                auto rows = project(actor, bot);
                setBotNames(rows, store, callbacks);
                reply(res, 200, {{key, std::move(rows)}});
            } catch (const std::invalid_argument&) {
                error(res, 400, "invalid_filter");
            }
        });
    };
    get("/api/inbox", "items", [&store](const Person& actor, const std::string& bot) { return Inbox(store).inbox(actor, bot); });
    get("/api/inbox/history", "decisions",
        [&store](const Person& actor, const std::string& bot) { return Inbox(store).decisionHistory(actor, bot); });

    server.Post("/api/inbox/decide", [&store, &callbacks](const Request& req, Response& res) {
        if (req.body.size() > maxStandardPayload) return error(res, 413, "payload_too_large");
        try {
            const auto body = Json::parse(req.body);
            const auto kind = parseInboxKind(body.at("itemKind").get<std::string>());
            const InboxTarget target{body.at("botId").get<std::string>(),
                                     kind,
                                     targetId(body, "itemId", 1),
                                     targetId(body, "waitId"),
                                     targetId(body, "taskId"),
                                     targetId(body, "targetRevision"),
                                     targetId(body, "targetGeneration")};
            if (!validBotId(target.botId)) return error(res, 400, "invalid_bot");
            const auto actor = person(callbacks, req);
            const auto decision = body.at("decision").get<std::string>();
            const auto data = body.value("data", Json::object());
            // The person's answer goes to the Bot as their reply to its question.
            if (kind == InboxKind::user_question && decision == "answer" && canReceiveMessages(callbacks) &&
                target.itemId == target.waitId && data.is_object() && data.contains("text") && data.at("text").is_string()) {
                const TaskTarget task{target.botId, target.taskId, target.waitId, target.targetRevision, target.targetGeneration};
                if (const auto anchor = TaskControl(store).answerAnchor(actor, task)) {
                    personMessage(store, callbacks, actor, target.botId, data.at("text"),
                                  answerMessageId(target.taskId, target.waitId, data.at("text").get<std::string>()), anchor);
                    return reply(res, 200, {{"accepted", true}});
                }
            }
            Inbox(store).decideInbox(actor, target, decision, data);
            reply(res, 200, {{"accepted", true}});
        } catch (const Json::exception&) {
            error(res, 400, "invalid_input");
        } catch (const std::invalid_argument&) {
            error(res, 400, "invalid_input");
        } catch (const AccessDenied& e) {
            error(res, 403, "access_denied", e.what());
        } catch (const RequestChanged& e) {
            error(res, 409, "request_changed", e.what());
        } catch (const DecisionUnavailable& e) {
            error(res, 409, "already_closed", e.what());
        } catch (const Conflict&) {
            error(res, 409, "decision_conflict");
        }
    });
}
}
