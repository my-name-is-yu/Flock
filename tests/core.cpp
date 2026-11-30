#include "support.hpp"
#include "flock/store.hpp"
#include "flock/types.hpp"


#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <sqlite3.h>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>

using namespace flockv0;
namespace {
using flockv0::test::check;

void unsupportedSchemaLeavesDatabaseIntact(const std::filesystem::path& file, int application, int version, int currentVersion) {
    {
        sqlite3* raw = nullptr;
        const auto opened = sqlite3_open(file.c_str(), &raw);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
        check(opened == SQLITE_OK, "could not open the old database fixture");
        const auto sql = "PRAGMA application_id=" + std::to_string(application) + "; PRAGMA user_version=" + std::to_string(version) +
                         "; CREATE TABLE tasks(id INTEGER PRIMARY KEY); INSERT INTO tasks VALUES(1);";
        check(sqlite3_exec(db.get(), sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
              "could not create the unsupported database fixture");
    }
    const auto contents = [&] {
        std::ifstream data(file, std::ios::binary);
        check(data.good(), "could not read the old database fixture");
        return std::string(std::istreambuf_iterator<char>(data), std::istreambuf_iterator<char>());
    };
    const auto original = contents();
    bool refused = false;
    try {
        Store store(file);
    } catch (const Conflict& error) {
        const std::string_view message = error.what();
        check(message.find("(schema version " + std::to_string(version) + ")") != message.npos &&
                  message.find("This build requires a Flock database at schema version " + std::to_string(currentVersion) + ".") !=
                      message.npos &&
                  message.find("Use --home with a new state directory") != message.npos,
              "unexpected refusal for " + file.filename().string() + ": " + error.what());
        refused = true;
    }
    check(refused, "opening unsupported state succeeded: " + file.filename().string());
    check(contents() == original && !std::filesystem::exists(file.string() + "-wal"),
          "opening unsupported state changed the original database: " + file.filename().string());
}

void checkSchemaRefusals(const std::filesystem::path& freshDatabase) {
    sqlite3* raw = nullptr;
    const auto opened = sqlite3_open_v2(freshDatabase.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    check(opened == SQLITE_OK, "could not read the fresh database fixture");
    sqlite3_stmt* query = nullptr;
    const auto prepared = sqlite3_prepare_v2(db.get(), "PRAGMA user_version", -1, &query, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> versionRow(query, sqlite3_finalize);
    check(prepared == SQLITE_OK && sqlite3_step(query) == SQLITE_ROW, "could not read the fresh database version");
    const int currentVersion = sqlite3_column_int(query, 0);
    const auto dir = freshDatabase.parent_path();
    unsupportedSchemaLeavesDatabaseIntact(dir / "unmarked.db", 0, 0, currentVersion);
    unsupportedSchemaLeavesDatabaseIntact(dir / "unrelated.db", 123, currentVersion, currentVersion);
    for (const int version : {1, 2, 6, 7, 8, 9, 10, 11, currentVersion - 1, currentVersion + 1})
        unsupportedSchemaLeavesDatabaseIntact(dir / ("version-" + std::to_string(version) + ".db"), 0x464c4f43, version, currentVersion);
}

}
int main() {
    const flockv0::test::TemporaryDirectory scratch;
    const auto path = scratch.path;
    try {
        const auto db = path / "state.db";
        Store store(db);
        checkSchemaRefusals(db);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
