#pragma once

#include <sqlite3.h>

#include <cstdint>
#include <filesystem>
#include <string>

/** The integer `sql` answers about `database`, for what no query or tool of Sentinel tells, or -1 when it answers none. */
[[nodiscard]] inline std::int64_t readInteger(const std::filesystem::path& database, const std::string& sql) {
    sqlite3* opened = nullptr;
    sqlite3_stmt* query = nullptr;
    std::int64_t answer = -1;
    // An owner may be writing.
    if (sqlite3_open_v2(database.string().c_str(), &opened, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK
            && sqlite3_busy_timeout(opened, 5000) == SQLITE_OK
            && sqlite3_prepare_v2(opened, sql.c_str(), -1, &query, nullptr) == SQLITE_OK && sqlite3_step(query) == SQLITE_ROW) {
        answer = sqlite3_column_int64(query, 0);
    }
    sqlite3_finalize(query);
    sqlite3_close(opened);
    return answer;
}

/** How many ticks saved before `toUtcMilliseconds` are not packed. */
[[nodiscard]] inline std::int64_t countTicksInRows(const std::filesystem::path& database, std::int64_t toUtcMilliseconds) {
    return readInteger(database, "SELECT count(*) FROM ticks WHERE utc_ms<" + std::to_string(toUtcMilliseconds));
}
