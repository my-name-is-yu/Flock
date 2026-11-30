#include "http_session_fixture.hpp"
#include "flock/json.hpp"
#include "flock/person.hpp"
#include "flock/bot_access.hpp"
#include "flock/secret_ref.hpp"
#include "flock/secret_requests.hpp"
#include "flock/store.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>

namespace flockv0::http_test {
void boardInboxEndpoints(const std::filesystem::path& path) {
    Store store(path);
    const Person owner{"owner", true};
    BotAccess access{store};
    access.setMember(owner, "release", "reviewer", true);
    access.setMember(owner, "release", "reader", true);
    SecretRequests secrets{store};
    const auto request = secrets.requestSecret("release", SecretRef{"release-token"});
    secrets.requestSecret("triage", SecretRef{"triage-token"});
    auto cb = callbacks();
    cb.authenticate = [](std::string_view authorization) -> Person {
        if (authorization == "Bearer reviewer") return {"reviewer"};
        if (authorization == "Bearer reader") return {"reader"};
        return {};
    };
    cb.resolveIdentity = [](std::string_view person) -> std::optional<bool> {
        if (person == "reviewer" || person == "reader") return false;
        return std::nullopt;
    };
    auto server = startWeb(store, 0, cb);
    Browser browser(*server);
    Browser::checked(browser.client.Get("/api/inbox"), 401);
    browser.client.set_default_headers({{"Authorization", "Bearer reviewer"}});
    const auto js = browser.client.Get("/board-inbox.js");
    const auto css = browser.client.Get("/board-inbox.css");
    check(js && js->status == 200 && css && css->status == 200, "inbox assets were not embedded");
    Browser::checked(browser.client.Get("/api/board"), 404);
    const auto inbox = browser.get("/api/inbox").at("items");
    check(inbox.size() == 1 && inbox.at(0).at("itemKind") == "protected_input" && inbox.at(0).at("itemId") == request &&
              inbox.at(0).at("botName") == "Release" && browser.get("/api/inbox?bot=release").at("items") == inbox &&
              browser.get("/api/inbox?bot=triage").at("items").empty() && browser.get("/api/inbox/history").at("decisions").empty(),
          "inbox GET did not list only the visible request");
    auto supply = inbox.at(0);
    supply["decision"] = "supply";
    supply["data"] = {{"value", "release-secret-value"}};
    auto origin = browser.headers();
    origin.erase("Origin");
    Browser::checked(browser.client.Post("/api/inbox/decide", origin, supply.dump(), "application/json"), 403);
    origin.emplace("Origin", "https://example.invalid");
    Browser::checked(browser.client.Post("/api/inbox/decide", origin, supply.dump(), "application/json"), 403);
    origin = browser.headers();
    origin.erase("X-Flock-Action");
    Browser::checked(browser.client.Post("/api/inbox/decide", origin, supply.dump(), "application/json"), 403);
    auto stale = supply;
    stale["targetGeneration"] = 1;
    check(browser.post("/api/inbox/decide", stale, 409).at("error") == "request_changed", "HTTP did not report a changed target");
    stale.erase("targetRevision");
    browser.post("/api/inbox/decide", stale, 400);
    browser.client.set_default_headers({{"Authorization", "Bearer reader"}});
    access.setMember(owner, "release", "reader", false);
    check(browser.post("/api/inbox/decide", supply, 403).at("error") == "access_denied", "a nonmember supplied the secret");
    browser.client.set_default_headers({{"Authorization", "Bearer reviewer"}});
    browser.post("/api/inbox/decide", supply);
    check(browser.post("/api/inbox/decide", supply, 409).at("error") == "already_closed", "the supplied request was still actionable");
    const auto decisions = browser.get("/api/inbox/history").at("decisions");
    check(browser.get("/api/inbox").at("items").empty() && decisions.size() == 1 && decisions.at(0).at("decidedBy") == "reviewer" &&
              decisions.dump().find("release-secret-value") == std::string::npos,
          "supplying the secret did not leave exactly one redacted decision");
}
}
