#pragma once

#include "flock/json.hpp"

#include <nlohmann/json.hpp>

#include <sqlite3.h>

#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace flockv0::test {
// The schedule, reminder and webhook firings handed to a Bot, oldest first: each message's ID, saved request and route,
// with the fired trigger under "automation".
inline Json firings(const std::filesystem::path& database, std::string_view bot) {
    sqlite3* handle = nullptr;
    const auto opened = sqlite3_open_v2(database.c_str(), &handle, SQLITE_OPEN_READONLY, nullptr);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> connection(handle, sqlite3_close);
    if (opened != SQLITE_OK) throw std::logic_error("could not open the fixture database");
    sqlite3_stmt* raw = nullptr;
    if (sqlite3_prepare_v2(connection.get(), "SELECT id,text,routing FROM messages WHERE bot_id=? AND principal_source=5 ORDER BY id", -1,
                           &raw, nullptr) != SQLITE_OK)
        throw std::logic_error(sqlite3_errmsg(connection.get()));
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
    sqlite3_bind_text(raw, 1, bot.data(), static_cast<int>(bot.size()), SQLITE_TRANSIENT);
    Json found = Json::array();
    while (sqlite3_step(raw) == SQLITE_ROW) {
        auto firing = Json::parse(reinterpret_cast<const char*>(sqlite3_column_text(raw, 2)));
        firing["messageId"] = sqlite3_column_int64(raw, 0);
        firing["request"] = reinterpret_cast<const char*>(sqlite3_column_text(raw, 1));
        found.push_back(std::move(firing));
    }
    return found;
}
}
