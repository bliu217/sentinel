#include "database_query.h"
#include "monitoring/runtime_inputs.h"
#include "monitoring/wire_values.h"
#include "sentinel/monitoring/history.h"
#include "sentinel/storage/archive_manager.h"
#include "sentinel/storage/sqlite_store.h"
#include "sentinel/telemetry/process_aggregator.h"
#include "sentinel/text_encoding.h"
#include "storage/history_summary.h"
#include "storage/packed_data.h"
#include "storage/tick_block.h"

#include <nlohmann/json.hpp>
#include <gtest/gtest.h>
#include <sqlite3.h>
#include <windows.h>
#include <compressapi.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <tuple>

using namespace std::chrono_literals;

namespace {

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        static std::atomic<unsigned> next{0};
        path = std::filesystem::temp_directory_path() /
            ("sentinel-persistence-" + std::to_string(GetCurrentProcessId()) + "-" +
             std::to_string(next.fetch_add(1)));
        std::filesystem::create_directories(path);
    }
    ~TemporaryDirectory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    std::filesystem::path path;
};

[[nodiscard]] std::chrono::system_clock::time_point at(int seconds) {
    return std::chrono::system_clock::time_point{std::chrono::seconds(seconds)};
}

[[nodiscard]] sentinel::telemetry::SystemSample system(int seconds) {
    return sentinel::telemetry::SystemSample{
        .timestamp = std::chrono::steady_clock::time_point{std::chrono::seconds(seconds)},
        .cpuUsagePercent = 97.2,
        .memoryUsedBytes = 73,
        .memoryAvailableBytes = 27,
        .utcTimestamp = at(seconds)};
}

[[nodiscard]] sentinel::telemetry::ProcessSnapshot processes(int seconds) {
    sentinel::telemetry::ProcessSnapshot snapshot;
    snapshot.time = {std::chrono::steady_clock::time_point{std::chrono::seconds(seconds)}, at(seconds)};
    snapshot.processes = {
        {.identity = {4812, 100}, .imageName = L"Cursor.exe", .cpuUsagePercent = 68.3,
            .workingSetBytes = 1532 * 1024 * 1024ULL, .privateBytes = 500},
        {.identity = {4812, 200}, .imageName = L"VmmemWSL.exe", .cpuUsagePercent = std::nullopt,
            .workingSetBytes = 1000, .privateBytes = 900}};
    return snapshot;
}

[[nodiscard]] sentinel::telemetry::ProcessGroupSnapshot selectedProcessGroups(int seconds) {
    return sentinel::telemetry::selectProcessGroups(
        sentinel::telemetry::aggregateProcesses(processes(seconds)), 10, {});
}

[[nodiscard]] sentinel::attribution::AnomalyEvent event(int observedSecond, int occurredSecond) {
    sentinel::attribution::AnomalyEvent value;
    value.detection = {
        .type = sentinel::detection::EventType::HighCpu,
        .state = sentinel::detection::EventState::Started,
        .timestamp = std::chrono::steady_clock::time_point{std::chrono::seconds(occurredSecond)},
        .value = 97.2};
    value.observedAt = {
        std::chrono::steady_clock::time_point{std::chrono::seconds(observedSecond)}, at(observedSecond)};
    return value;
}

[[nodiscard]] sentinel::attribution::AnomalyEvent attributedEvent(int observedSecond, int occurredSecond) {
    auto value = event(observedSecond, occurredSecond);
    value.processContext = sentinel::attribution::ProcessContext{
        .sampledAt = {std::chrono::steady_clock::time_point{std::chrono::seconds(11)}, at(11)},
        .groups = {
            {.name = L"Cursor", .cpuUsagePercent = 38.0, .workingSetBytes = 3000,
                .privateBytes = 2000, .processCount = 2},
            {.name = L"WSL", .cpuUsagePercent = std::nullopt, .workingSetBytes = 6000,
                .privateBytes = 5000, .processCount = 1}}};
    return value;
}

[[nodiscard]] std::vector<nlohmann::json> lines(const std::filesystem::path& path) {
    std::ifstream input(path);
    std::vector<nlohmann::json> output;
    std::string line;
    while (std::getline(input, line)) output.push_back(nlohmann::json::parse(line));
    return output;
}

[[nodiscard]] std::string contents(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

struct CloseConnection {
    void operator()(sqlite3* db) const noexcept { sqlite3_close(db); }
};
using Connection = std::unique_ptr<sqlite3, CloseConnection>;

struct FinalizeStatement {
    void operator()(sqlite3_stmt* statement) const noexcept { sqlite3_finalize(statement); }
};
using PreparedStatement = std::unique_ptr<sqlite3_stmt, FinalizeStatement>;

/** Open `database`, or fail the test and return nothing. */
[[nodiscard]] Connection openConnection(const std::filesystem::path& database) {
    sqlite3* db = nullptr;
    const int result = sqlite3_open16(database.c_str(), &db);
    // SQLite also returns a connection to close when it could not open the file.
    Connection connection(db);
    EXPECT_EQ(result, SQLITE_OK);
    if (result != SQLITE_OK) connection.reset();
    return connection;
}

/** Run `sql` on its own connection, enforcing foreign keys as the owner does. */
void executeSql(const std::filesystem::path& database, const char* sql) {
    const Connection db = openConnection(database);
    ASSERT_NE(db, nullptr);
    ASSERT_EQ(sqlite3_exec(db.get(), "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db.get(), sql, nullptr, nullptr, nullptr), SQLITE_OK) << sqlite3_errmsg(db.get());
}

/** Pack the oldest whole run of ticks, as the owner does, and return how many it packed: 0 when there is none. */
std::int64_t packOldestTicks(sentinel::storage::SQLiteStore& store, std::chrono::system_clock::time_point before,
    const std::function<bool()>& shouldStop = {}) {
    const auto run = store.findPackableTicks(before, sentinel::storage::TICK_BLOCK_LENGTH, shouldStop);
    return run ? store.packTicks(*run, shouldStop).value() : 0;
}

/** Have `store` delete what it must to fit its size cap, all at once. */
void shrinkToCap(sentinel::storage::SQLiteStore& store) {
    while (store.shrinkOnce()) {}
}

[[nodiscard]] std::int64_t countRows(const std::filesystem::path& database, const std::string& tableAndFilter) {
    return readInteger(database, "SELECT count(*) FROM " + tableAndFilter);
}

/**
 * Call `check` with each beginning of a write-ahead `log` that an owner stopped at some instant can
 * leave: after a whole frame, and halfway through the next.
 */
template<class Check>
void forEachInterruptedLog(const std::string& log, Check check) {
    // The log is a 32-byte header, then frames of a 24-byte header and a page.
    const auto byteAt = [&log](std::size_t index) { return static_cast<unsigned char>(log.at(index)); };
    const std::size_t pageSize = byteAt(8) << 24 | byteAt(9) << 16 | byteAt(10) << 8 | byteAt(11);
    const std::size_t frameSize = 24 + pageSize;
    const std::size_t frames = (log.size() - 32) / frameSize;
    ASSERT_GT(frames, 3u);
    for (std::size_t frame = 0; frame <= frames; ++frame) {
        for (const std::size_t torn : {std::size_t{0}, frameSize / 2}) {
            SCOPED_TRACE(std::to_string(frame) + " frames and " + std::to_string(torn) + " bytes");
            check(log.substr(0, 32 + frame * frameSize + torn));
        }
    }
}

/** That `read` refuses what it finds with an error that contains `reason`. */
template<class Read>
void expectRefusedAs(const std::string& reason, Read read) {
    try {
        read();
        ADD_FAILURE() << "Not refused";
    } catch (const sentinel::storage::SQLiteError& error) {
        EXPECT_NE(std::string(error.what()).find(reason), std::string::npos) << error.what();
    }
}

/** That `open` refuses what it finds as written by a newer Sentinel. */
template<class Open>
void expectRefusedAsNewer(Open open) { expectRefusedAs("newer version of Sentinel", open); }

/** No query reaches a row whose owner is gone, so orphans are looked for in the tables themselves. */
void expectNoOrphans(const std::filesystem::path& database) {
    EXPECT_EQ(countRows(database, "anomaly_process_context WHERE anomaly_id NOT IN (SELECT id FROM anomalies)"), 0);
    EXPECT_EQ(countRows(database, "anomaly_process_groups WHERE anomaly_id NOT IN (SELECT id FROM anomalies)"), 0);
}

/** Every saved anomaly with its captured process groups, in order, as comparable JSON. */
[[nodiscard]] nlohmann::json allAnomalies(const std::filesystem::path& database, int toSecond = 1000) {
    const sentinel::storage::SQLiteReader reader(database);
    nlohmann::json output = nlohmann::json::array();
    for (const auto& anomaly : reader.readAnomalies({.from = at(0), .to = at(toSecond), .limit = 1000})) {
        nlohmann::json context;
        if (anomaly.processContext) {
            context = {{"sampled", anomaly.processContext->sampledAt.utc.time_since_epoch().count()},
                {"groups", nlohmann::json::array()}};
            for (const auto& group : anomaly.processContext->groups) {
                context["groups"].push_back({sentinel::text::toUtf8(group.name),
                    group.cpuUsagePercent ? nlohmann::json(*group.cpuUsagePercent) : nlohmann::json(nullptr),
                    group.workingSetBytes, group.privateBytes, group.processCount,
                    group.measuredProcessCount ? nlohmann::json(*group.measuredProcessCount) : nlohmann::json(nullptr)});
            }
        }
        output.push_back({{"id", anomaly.id}, {"type", static_cast<int>(anomaly.type)}, {"state", static_cast<int>(anomaly.state)},
            {"value", anomaly.value}, {"occurred", anomaly.occurredUtcMilliseconds},
            {"observed", anomaly.observedUtcMilliseconds}, {"context", context}});
    }
    return output;
}

/**
 * A database as the last release that deleted anomalies through their tick's foreign key left it,
 * still unconverted. Its ids have holes, and both the newest tick and the newest anomaly ids ever
 * used, 9 and 40, are already deleted.
 */
void createDatabaseWithCascadingAnomalies(const std::filesystem::path& database) {
    executeSql(database,
        "PRAGMA auto_vacuum=INCREMENTAL; PRAGMA journal_mode=WAL;"
        "CREATE TABLE ticks (id INTEGER PRIMARY KEY AUTOINCREMENT, utc_ms INTEGER NOT NULL, system_utc_ms INTEGER,"
        "cpu_percent REAL, memory_used_bytes INTEGER, memory_available_bytes INTEGER,"
        "process_utc_ms INTEGER, replay_identity TEXT);"
        "CREATE INDEX ticks_utc ON ticks(utc_ms,id);"
        "CREATE UNIQUE INDEX ticks_identity ON ticks(replay_identity);"
        "CREATE TABLE tick_process_groups (tick_id INTEGER NOT NULL REFERENCES ticks(id) ON DELETE CASCADE,"
        "group_order INTEGER NOT NULL, group_name TEXT NOT NULL, cpu_percent REAL,"
        "working_set_bytes INTEGER NOT NULL, private_bytes INTEGER NOT NULL,"
        "process_count INTEGER NOT NULL, measured_process_count INTEGER, PRIMARY KEY(tick_id,group_order));"
        "CREATE TABLE anomalies (id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "tick_id INTEGER NOT NULL REFERENCES ticks(id) ON DELETE CASCADE,"
        "event_type INTEGER NOT NULL, state INTEGER NOT NULL, value REAL NOT NULL,"
        "occurred_utc_ms INTEGER NOT NULL, observed_utc_ms INTEGER NOT NULL);"
        "CREATE INDEX anomalies_tick ON anomalies(tick_id);"
        "CREATE TABLE anomaly_process_context (anomaly_id INTEGER PRIMARY KEY REFERENCES anomalies(id)"
        " ON DELETE CASCADE, sampled_utc_ms INTEGER NOT NULL);"
        "CREATE TABLE anomaly_process_groups (anomaly_id INTEGER NOT NULL REFERENCES anomalies(id) ON DELETE CASCADE,"
        "group_order INTEGER NOT NULL, group_name TEXT NOT NULL, cpu_percent REAL,"
        "working_set_bytes INTEGER NOT NULL, private_bytes INTEGER NOT NULL,"
        "process_count INTEGER NOT NULL, measured_process_count INTEGER, PRIMARY KEY(anomaly_id,group_order));"
        "CREATE TABLE monitoring_gaps (id INTEGER PRIMARY KEY AUTOINCREMENT, start_utc_ms INTEGER NOT NULL,"
        "end_utc_ms INTEGER NOT NULL, cause INTEGER NOT NULL);"
        "CREATE TABLE metadata(key TEXT PRIMARY KEY, value TEXT NOT NULL) WITHOUT ROWID;"
        "INSERT INTO metadata VALUES('store_id','released-store');"
        "INSERT INTO ticks VALUES(3,12000,12000,97.2,73,27,12000,'owner:3'),(4,13000,13000,95,73,27,NULL,'owner:4'),"
        "(7,14000,NULL,NULL,NULL,NULL,14000,'owner:7'),(9,15000,NULL,NULL,NULL,NULL,NULL,'owner:9');"
        "INSERT INTO tick_process_groups VALUES(3,0,'Cursor',38,3000,2000,3,2),(7,0,'WSL',NULL,6000,5000,1,0);"
        "INSERT INTO anomalies VALUES(5,3,0,0,97.2,10000,12000),(6,3,1,0,91.5,10000,12000),"
        "(11,4,2,2,3.25,13000,13000),(12,7,0,1,12.5,13500,14000),(40,9,0,0,99,15000,15000);"
        "INSERT INTO anomaly_process_context VALUES(5,11000),(12,14000);"
        "INSERT INTO anomaly_process_groups VALUES(5,0,'Cursor',38,3000,2000,3,2),(5,1,'WSL',NULL,6000,5000,1,NULL),"
        "(12,0,'Cursor',1.5,3100,2100,3,3);"
        "DELETE FROM ticks WHERE id=9;");
}

/** What `allAnomalies` reads from that database. */
[[nodiscard]] nlohmann::json releasedAnomalies() {
    return nlohmann::json::parse(R"([
        {"id":5,"type":0,"state":0,"value":97.2,"occurred":10000,"observed":12000,
         "context":{"sampled":110000000,"groups":[["Cursor",38.0,3000,2000,3,2],["WSL",null,6000,5000,1,null]]}},
        {"id":6,"type":1,"state":0,"value":91.5,"occurred":10000,"observed":12000,"context":null},
        {"id":11,"type":2,"state":2,"value":3.25,"occurred":13000,"observed":13000,"context":null},
        {"id":12,"type":0,"state":1,"value":12.5,"occurred":13500,"observed":14000,
         "context":{"sampled":140000000,"groups":[["Cursor",1.5,3100,2100,3,3]]}}])");
}

/** That a started owner's database no longer loses anomalies with a tick's row, and never lost any. */
void expectConverted(const std::filesystem::path& database) {
    EXPECT_EQ(allAnomalies(database), releasedAnomalies());
    EXPECT_EQ(countRows(database, "anomalies WHERE (id,tick_id) IN (VALUES(5,3),(6,3),(11,4),(12,7))"), 4);
    executeSql(database, "DELETE FROM ticks");
    EXPECT_EQ(allAnomalies(database), releasedAnomalies());
}

[[nodiscard]] std::chrono::system_clock::time_point atMilliseconds(std::int64_t milliseconds) {
    return std::chrono::system_clock::time_point{std::chrono::milliseconds(milliseconds)};
}

/** Apply `change` to the only block of `database`, leaving it with checksums that match. */
template<class Change>
void rewriteBlock(const std::filesystem::path& database, Change change) {
    const Connection db = openConnection(database);
    ASSERT_TRUE(db);
    sqlite3_stmt* prepared = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db.get(), "SELECT first_utc_ms,tick_count,format_version,data FROM tick_blocks",
        -1, &prepared, nullptr), SQLITE_OK);
    const PreparedStatement row(prepared);
    ASSERT_EQ(sqlite3_step(row.get()), SQLITE_ROW);
    const auto* data = static_cast<const std::byte*>(sqlite3_column_blob(row.get(), 3));
    sentinel::storage::EncodedTickBlock block{.header = {.firstUtcMilliseconds = sqlite3_column_int64(row.get(), 0),
        .tickCount = sqlite3_column_int64(row.get(), 1), .formatVersion = sqlite3_column_int64(row.get(), 2)},
        .data = {data, data + sqlite3_column_bytes(row.get(), 3)}};
    ASSERT_EQ(sqlite3_step(row.get()), SQLITE_DONE);
    change(block);
    sentinel::storage::sealTickBlock(block);
    ASSERT_EQ(sqlite3_prepare_v2(db.get(), "UPDATE tick_blocks SET first_utc_ms=?1,tick_count=?2,format_version=?3,"
        "data_checksum=?4,header_checksum=?5,data=?6", -1, &prepared, nullptr), SQLITE_OK);
    const PreparedStatement update(prepared);
    const auto& header = block.header;
    int column = 0;
    for (const std::int64_t value : {header.firstUtcMilliseconds, header.tickCount, header.formatVersion,
            header.dataChecksum, header.headerChecksum}) {
        ASSERT_EQ(sqlite3_bind_int64(update.get(), ++column, value), SQLITE_OK);
    }
    ASSERT_EQ(sqlite3_bind_blob64(update.get(), ++column, block.data.data(), block.data.size(), SQLITE_STATIC), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(update.get()), SQLITE_DONE) << sqlite3_errmsg(db.get());
}

/** A block of `tickCount` ticks whose unpacked data is `layout`, with checksums that match. */
[[nodiscard]] sentinel::storage::EncodedTickBlock craftBlock(const std::string& layout, std::int64_t tickCount) {
    sentinel::storage::EncodedTickBlock block{.header = {.tickCount = tickCount, .formatVersion = 1}};
    COMPRESSOR_HANDLE compressor{};
    EXPECT_TRUE(CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &compressor));
    SIZE_T size = layout.size() + 65'536;
    block.data.resize(size);
    EXPECT_TRUE(Compress(compressor, layout.data(), layout.size(), block.data.data(), size, &size));
    CloseCompressor(compressor);
    block.data.resize(size);
    sentinel::storage::sealTickBlock(block);
    return block;
}

/** `value` in the block layout's variable-length form. */
[[nodiscard]] std::string variableLength(std::uint64_t value) {
    std::string output;
    for (; value >= 0x80; value >>= 7) output += static_cast<char>(value | 0x80);
    return output + static_cast<char>(value);
}

/** Process groups as comparable JSON, with CPU as its exact bits. */
[[nodiscard]] nlohmann::json exactGroups(const std::vector<sentinel::telemetry::ProcessGroup>& groups) {
    nlohmann::json output = nlohmann::json::array();
    for (const auto& group : groups) {
        output.push_back({sentinel::text::toUtf8(group.name),
            group.cpuUsagePercent ? nlohmann::json(std::bit_cast<std::uint64_t>(*group.cpuUsagePercent)) : nlohmann::json(),
            group.workingSetBytes, group.privateBytes, group.processCount,
            group.measuredProcessCount ? nlohmann::json(*group.measuredProcessCount) : nlohmann::json()});
    }
    return output;
}

/** Everything read back of each tick, its anomalies included, as comparable JSON. */
[[nodiscard]] nlohmann::json exactTicks(const std::vector<sentinel::storage::StoredTick>& ticks) {
    nlohmann::json output = nlohmann::json::array();
    for (const auto& tick : ticks) {
        nlohmann::json record{{"id", tick.id}, {"utc", tick.utcMilliseconds}, {"anomalies", nlohmann::json::array()}};
        if (tick.system) {
            record["system"] = {std::bit_cast<std::uint64_t>(tick.system->cpuUsagePercent), tick.system->memoryUsedBytes,
                tick.system->memoryAvailableBytes, tick.system->utcTimestamp.time_since_epoch().count()};
        }
        if (tick.processContext) {
            record["processes"] = {tick.processContext->time.utc.time_since_epoch().count(),
                exactGroups(tick.processContext->groups)};
        }
        for (const auto& anomaly : tick.anomalies) {
            nlohmann::json event{anomaly.id, static_cast<int>(anomaly.type), static_cast<int>(anomaly.state),
                std::bit_cast<std::uint64_t>(anomaly.value), anomaly.occurredUtcMilliseconds,
                anomaly.observedUtcMilliseconds};
            if (anomaly.processContext) {
                event.push_back(anomaly.processContext->sampledAt.utc.time_since_epoch().count());
                event.push_back(exactGroups(anomaly.processContext->groups));
            }
            record["anomalies"].push_back(event);
        }
        output.push_back(record);
    }
    return output;
}

/** Every tick of `database`, read one page after another through a read-only connection. */
[[nodiscard]] nlohmann::json allTicks(const std::filesystem::path& database, std::int64_t pageSize = 256) {
    const sentinel::storage::SQLiteReader reader(database);
    nlohmann::json output = nlohmann::json::array();
    std::int64_t afterUtc = INT64_MIN;
    std::int64_t afterId = 0;
    for (;;) {
        const auto page = reader.readTicks(at(0), at(1'000'000), afterUtc, afterId, pageSize);
        if (page.empty()) return output;
        for (const auto& tick : exactTicks(page)) output.push_back(tick);
        afterUtc = page.back().utcMilliseconds;
        afterId = page.back().id;
    }
}

/**
 * Save one tick per second in `[first, last)`, with every kind of value a tick can hold or lack.
 * The tick of second `n` has the identity `owner:n`, and every 50th has anomalies.
 */
void saveVariedTicks(sentinel::storage::SQLiteStore& store, int first, int last) {
    for (int second = first; second < last; ++second) {
        const auto number = static_cast<std::uint64_t>(second);
        const auto utc = at(second) + std::chrono::milliseconds(second * 37 % 90);
        std::optional<sentinel::telemetry::SystemSample> sample;
        if (second % 7 != 0) {
            sample = {.cpuUsagePercent = second % 5 == 0 ? 0.0 : 100.0 / (second % 11 + 3),
                .memoryUsedBytes = 9'000'000'000ULL + number * 7'919 % 100'000 * 4096,
                .memoryAvailableBytes = second % 13 == 0 ? UINT64_MAX : 8'000'000'000ULL,
                .utcTimestamp = utc - std::chrono::milliseconds(second % 3)};
        }
        std::optional<sentinel::telemetry::ProcessGroupSnapshot> processes;
        if (second % 11 != 0) {
            processes.emplace();
            processes->time.utc = utc + std::chrono::milliseconds(second % 4);
            // A tick can save process data without any group.
            if (second % 17 != 0) {
                processes->groups = {
                    {.name = L"Cursor", .cpuUsagePercent = 1.0 / 3 * (second % 9), .workingSetBytes = 3'000'000 + number,
                        .privateBytes = UINT64_MAX - number, .processCount = 12, .measuredProcessCount = 11},
                    {.name = L"\u8BB0\u4E8B\u672C.exe", .cpuUsagePercent = std::nullopt, .workingSetBytes = 5,
                        .privateBytes = 0, .processCount = 1, .measuredProcessCount = 0},
                    {.name = L"\u0421\u043F\u0443\u0442\u043D\u0438\u043A \U0001F680", .cpuUsagePercent = 5e-324,
                        .workingSetBytes = 1ULL << 40, .privateBytes = 77, .processCount = 3,
                        .measuredProcessCount = std::nullopt},
                    {.name = L"", .cpuUsagePercent = 99.99999999999999, .workingSetBytes = 0, .privateBytes = 1,
                        .processCount = 0, .measuredProcessCount = 0}};
                std::ranges::rotate(processes->groups, processes->groups.begin() + second % 4);
                if (second % 6 == 0) processes->groups.pop_back();
            }
        }
        std::vector<sentinel::attribution::AnomalyEvent> anomalies;
        if (second % 50 == 0) anomalies = {attributedEvent(second, second - 2), event(second, second - 1)};
        const auto saved = store.saveTick("owner:" + std::to_string(second), utc, sample, processes, anomalies);
        ASSERT_EQ(saved.outcome, sentinel::storage::CommitOutcome::Committed) << saved.error;
    }
}

}  // namespace

TEST(SQLiteStore, OwnerDatabaseUsesWriteAheadLoggingWithNormalSynchronisation) {
    TemporaryDirectory directory;
    sentinel::storage::SQLiteStore store(directory.path / "sentinel.db");
    const sentinel::storage::JournalSettings settings = store.journalSettings();
    EXPECT_EQ(settings.mode, "wal");
    EXPECT_EQ(settings.synchronous, sentinel::storage::Synchronous::Normal);
}

TEST(SQLiteStore, RollbackJournalDatabaseConvertsToWriteAheadLoggingWithItsHistory) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        store.writeTick(at(12), system(12), selectedProcessGroups(12), {event(12, 10)});
    }
    // Return the file to the rollback journal that earlier versions used.
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "PRAGMA journal_mode=DELETE", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);

    sentinel::storage::SQLiteStore upgraded(database);
    EXPECT_EQ(upgraded.journalSettings().mode, "wal");
    const auto ticks = upgraded.readTicks(at(12), at(13));
    ASSERT_EQ(ticks.size(), 1u);
    EXPECT_EQ(ticks[0].anomalies.size(), 1u);
}

TEST(SQLiteStore, StoredEventTypesAndStatesKeepTheirMeaning) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    { sentinel::storage::SQLiteStore created(database); }
    // History already on disk: these integers are a storage contract, not an enum order.
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db,
        "INSERT INTO ticks(id,utc_ms) VALUES(1,12000);"
        "INSERT INTO anomalies(tick_id,event_type,state,value,occurred_utc_ms,observed_utc_ms) VALUES"
        "(1,0,0,90,12000,12000),(1,1,1,80,12000,12000),(1,2,2,3,12000,12000);",
        nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);

    sentinel::storage::SQLiteStore store(database);
    const auto ticks = store.readTicks(at(12), at(13));
    ASSERT_EQ(ticks.size(), 1u);
    ASSERT_EQ(ticks[0].anomalies.size(), 3u);
    using sentinel::detection::EventState;
    using sentinel::detection::EventType;
    EXPECT_EQ(ticks[0].anomalies[0].type, EventType::HighCpu);
    EXPECT_EQ(ticks[0].anomalies[0].state, EventState::Started);
    EXPECT_EQ(ticks[0].anomalies[1].type, EventType::HighMemory);
    EXPECT_EQ(ticks[0].anomalies[1].state, EventState::Stopped);
    EXPECT_EQ(ticks[0].anomalies[2].type, EventType::SamplingDelay);
    EXPECT_EQ(ticks[0].anomalies[2].state, EventState::Occurred);
}

TEST(SQLiteStore, UpgradedDatabaseRecordsGapsSinceTheFirstOwnerStartWithoutBackfill) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        // History from before gap tracking: no owner start was ever recorded.
        store.writeTick(at(1), system(1), std::nullopt, {});
        store.writeTick(at(2), system(2), std::nullopt, {});
    }
    {
        sentinel::storage::SQLiteStore upgraded(database);
        upgraded.recordOwnerStart(at(50));
    }
    const sentinel::storage::SQLiteReader reader(database);
    EXPECT_EQ(reader.gapsRecordedSince(), at(50));
    EXPECT_TRUE(reader.readGaps({at(0), at(100), std::nullopt, 10}).empty());
}

TEST(SQLiteStore, StoredGapCausesKeepTheirMeaning) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    { sentinel::storage::SQLiteStore created(database); }
    // Gaps already on disk: these integers are a storage contract, not an enum order.
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db,
        "INSERT INTO monitoring_gaps(start_utc_ms,end_utc_ms,cause) VALUES(1000,2000,0),(3000,4000,1),(5000,6000,2),(7000,8000,3);",
        nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);

    const sentinel::storage::SQLiteReader reader(database);
    const auto gaps = reader.readGaps({at(0), at(10), std::nullopt, 10});
    ASSERT_EQ(gaps.size(), 4u);
    using sentinel::storage::GapCause;
    EXPECT_EQ(gaps[0].gap.cause, GapCause::Recovery);
    EXPECT_EQ(gaps[1].gap.cause, GapCause::OwnerStopped);
    EXPECT_EQ(gaps[2].gap.cause, GapCause::OwnerInterrupted);
    EXPECT_EQ(gaps[3].gap.cause, GapCause::Suspension);
}

TEST(SQLiteStore, GapsBeforeRetentionDisappearWithTheirTicksAndRecordedSinceAdvances) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    using sentinel::storage::GapCause;
    using sentinel::storage::MonitoringGap;
    {
        sentinel::storage::SQLiteStore store(database);
        store.recordOwnerStart(at(0));
        store.writeTick(at(1), system(1), std::nullopt, {});
        store.writeTick(at(5), system(5), std::nullopt, {}, MonitoringGap{at(1), at(5), GapCause::Recovery});
        store.writeTick(at(6), system(6), std::nullopt, {});
        store.writeTick(at(10), system(10), std::nullopt, {}, MonitoringGap{at(6), at(10), GapCause::Recovery});
        // A day's retention, applied a day after 7s: ticks before 7s expire.
        sentinel::storage::RetentionManager retention(store, std::chrono::days(1));
        retention.apply(at(7) + std::chrono::days(1));
        EXPECT_EQ(countRows(database, "ticks"), 1);
    }
    const sentinel::storage::SQLiteReader reader(database);
    EXPECT_EQ(reader.gapsRecordedSince(), at(7));
    // The gap that ended before the cutoff is gone; the one spanning it keeps its part from the cutoff on.
    const auto gaps = reader.readGaps({at(0), at(20), std::nullopt, 10});
    ASSERT_EQ(gaps.size(), 1u);
    EXPECT_EQ(gaps[0].gap.start, at(7));
    EXPECT_EQ(gaps[0].gap.end, at(10));
    EXPECT_EQ(gaps[0].gap.cause, GapCause::Recovery);
}

TEST(SQLiteStore, RetentionThatRemovesEveryTickRemovesItsGapsAndTheNextGapStartsAtRecordedSince) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    using sentinel::storage::GapCause;
    using sentinel::storage::MonitoringGap;
    {
        sentinel::storage::SQLiteStore store(database);
        store.recordOwnerStart(at(0));
        store.writeTick(at(1), system(1), std::nullopt, {});
        store.writeTick(at(5), system(5), std::nullopt, {}, MonitoringGap{at(1), at(5), GapCause::Recovery});
        // A day's retention, applied a day after 8s: every tick expires.
        sentinel::storage::RetentionManager retention(store, std::chrono::days(1));
        retention.apply(at(8) + std::chrono::days(1));
        ASSERT_EQ(countRows(database, "ticks"), 0);
        store.recordOwnerStart(at(20));
    }
    const sentinel::storage::SQLiteReader reader(database);
    EXPECT_EQ(reader.gapsRecordedSince(), at(8));
    // Only the downtime since the retention cutoff remains, and no gap starts before recordedSince.
    const auto gaps = reader.readGaps({at(0), at(30), std::nullopt, 10});
    ASSERT_EQ(gaps.size(), 1u);
    EXPECT_EQ(gaps[0].gap.start, at(8));
    EXPECT_EQ(gaps[0].gap.end, at(20));
    EXPECT_EQ(gaps[0].gap.cause, GapCause::OwnerInterrupted);
}

TEST(SQLiteStore, TheSizeCapDeletesTicksButNoGapAndLeavesRecordedSinceAsItWas) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    using sentinel::storage::GapCause;
    using sentinel::storage::MonitoringGap;
    {
        sentinel::storage::SQLiteStore store(database, 128 * 1024);
        store.recordOwnerStart(at(0));
        // Every tenth tick ends a five-second recovery gap.
        for (int second = 1; second <= 400; ++second) {
            std::optional<MonitoringGap> gap;
            if (second % 10 == 0) gap = MonitoringGap{at(second - 5), at(second), GapCause::Recovery};
            store.writeTick(at(second), system(second), selectedProcessGroups(second), {}, gap);
        }
        ASSERT_LT(countRows(database, "ticks"), 400);
    }
    const sentinel::storage::SQLiteReader reader(database);
    const auto oldest = reader.readTicks(at(0), at(500), INT64_MIN, 0, 1);
    ASSERT_EQ(oldest.size(), 1u);
    ASSERT_GT(oldest[0].utcMilliseconds, 10'000) << "The cap removed no tick that ended a gap";
    EXPECT_EQ(reader.gapsRecordedSince(), at(0));
    const auto gaps = reader.readGaps({at(0), at(500), std::nullopt, 100});
    ASSERT_EQ(gaps.size(), 40u);
    for (int index = 0; index < 40; ++index) {
        EXPECT_EQ(gaps[static_cast<std::size_t>(index)].gap.start, at(index * 10 + 5));
        EXPECT_EQ(gaps[static_cast<std::size_t>(index)].gap.end, at(index * 10 + 10));
    }
}

TEST(SQLiteStore, ReplayingStableIdentityAfterReopenKeepsOneTickAndAnomaly) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        const auto result = store.saveTick("owner:1", at(12), system(12),
            selectedProcessGroups(12), {attributedEvent(12, 10)});
        EXPECT_EQ(result.outcome, sentinel::storage::CommitOutcome::Committed);
    }
    sentinel::storage::SQLiteStore reopened(database);
    EXPECT_EQ(reopened.saveTick("owner:1", at(12), system(12),
        selectedProcessGroups(12), {attributedEvent(12, 10)}).outcome,
        sentinel::storage::CommitOutcome::Committed);
    const auto ticks = reopened.readTicks(at(10), at(14));
    ASSERT_EQ(ticks.size(), 1u);
    EXPECT_EQ(ticks.front().anomalies.size(), 1u);
    ASSERT_TRUE(ticks.front().processContext);
    EXPECT_EQ(ticks.front().processContext->groups.size(), 2u);
}

TEST(SQLiteStore, ReportsRollbackAndReconcilesFailureAfterCommit) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    for (const auto stage : {sentinel::storage::WriteStage::BeforeCommit,
            sentinel::storage::WriteStage::AfterCommit, sentinel::storage::WriteStage::Maintenance}) {
        sentinel::storage::SQLiteStore store(database, 0, [stage](auto actual) {
            if (actual == stage) throw std::runtime_error("injected write failure");
        });
        const auto result = store.saveTick("tick", at(12), system(12), std::nullopt, {event(12, 10)});
        EXPECT_EQ(result.outcome, stage == sentinel::storage::WriteStage::BeforeCommit
            ? sentinel::storage::CommitOutcome::Uncommitted : sentinel::storage::CommitOutcome::Committed);
        if (stage == sentinel::storage::WriteStage::Maintenance) EXPECT_FALSE(result.maintenanceError.empty());
    }
    sentinel::storage::SQLiteStore reopened(database);
    EXPECT_EQ(countRows(database, "ticks"), 1);
    EXPECT_EQ(reopened.saveTick("tick", at(12), system(12), std::nullopt, {event(12, 10)}).outcome,
        sentinel::storage::CommitOutcome::Committed);
    EXPECT_EQ(reopened.readTicks(at(10), at(14)).front().anomalies.size(), 1u);
}

TEST(SQLiteStore, RetainsOriginalSqliteFailureCodeAfterRollback) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sqlite3* connection = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &connection), SQLITE_OK);
    const int setup = sqlite3_exec(connection,
        "CREATE TRIGGER reject_tick BEFORE INSERT ON ticks BEGIN "
        "SELECT RAISE(ABORT, 'injected constraint failure'); END;", nullptr, nullptr, nullptr);
    sqlite3_close(connection);
    ASSERT_EQ(setup, SQLITE_OK);
    const auto result = store.saveTick("rejected", at(12), system(12), std::nullopt, {});
    EXPECT_EQ(result.outcome, sentinel::storage::CommitOutcome::Uncommitted);
    EXPECT_EQ(result.code, SQLITE_CONSTRAINT);
    EXPECT_TRUE(store.readTicks(at(10), at(14)).empty());
}

TEST(SQLiteStore, PersistsSelectedProcessGroupsAndEventTimingAcrossRestart) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        store.writeTick(at(12), system(12), selectedProcessGroups(12), {event(12, 10)});
        store.writeTick(at(13), std::nullopt, selectedProcessGroups(13), {});
    }
    sentinel::storage::SQLiteStore reopened(database);
    const auto ticks = reopened.readTicks(at(10), at(14));
    ASSERT_EQ(ticks.size(), 2u);
    ASSERT_TRUE(ticks[0].system);
    ASSERT_TRUE(ticks[0].processContext);
    ASSERT_EQ(ticks[0].processContext->groups.size(), 2u);
    EXPECT_EQ(ticks[0].processContext->time.utc, at(12));
    EXPECT_EQ(ticks[0].processContext->groups[0].name, L"Cursor");
    EXPECT_EQ(ticks[0].processContext->groups[1].name, L"WSL");
    EXPECT_FALSE(ticks[0].processContext->groups[1].cpuUsagePercent);
    ASSERT_EQ(ticks[0].anomalies.size(), 1u);
    EXPECT_EQ(ticks[0].anomalies[0].occurredUtcMilliseconds, 10000);
    EXPECT_EQ(ticks[0].anomalies[0].observedUtcMilliseconds, 12000);
    EXPECT_FALSE(ticks[1].system);
    EXPECT_TRUE(ticks[1].processContext);
}

TEST(SQLiteStore, WritesDefaultTopTenPerMetricWithoutRawProcessRows) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::telemetry::ProcessGroupSnapshot grouped;
    grouped.time.utc = at(12);
    grouped.groups.push_back({.name = L"Cursor", .cpuUsagePercent = 0.0,
        .workingSetBytes = 0, .processCount = 2});
    grouped.groups.push_back({.name = L"WSL", .cpuUsagePercent = 0.0,
        .workingSetBytes = 0, .processCount = 1});
    for (int index = 0; index < 24; ++index) {
        grouped.groups.push_back({.name = L"group" + std::to_wstring(index),
            .cpuUsagePercent = static_cast<double>(24 - index),
            .workingSetBytes = static_cast<std::uint64_t>(index + 1), .processCount = 1});
    }
    const auto selected = sentinel::telemetry::selectProcessGroups(grouped, 10, {L"Cursor", L"WSL"});
    ASSERT_EQ(selected.groups.size(), 22u);
    {
        sentinel::storage::SQLiteStore store(database);
        store.writeTick(at(12), system(12), selected, {});
    }
    sentinel::storage::SQLiteStore reopened(database);
    const auto ticks = reopened.readTicks(at(12), at(13));
    ASSERT_EQ(ticks.size(), 1u);
    ASSERT_TRUE(ticks[0].processContext);
    ASSERT_EQ(ticks[0].processContext->groups.size(), 22u);
    EXPECT_EQ(ticks[0].processContext->groups.front().name, L"Cursor");
    EXPECT_EQ(ticks[0].processContext->groups.back().name, L"group23");
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &db), SQLITE_OK);
    sqlite3_stmt* query = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db,
        "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='process_samples'",
        -1, &query, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_step(query), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int(query, 0), 0);
    sqlite3_finalize(query);
    sqlite3_close(db);
}

TEST(SQLiteStore, ReadsLegacyPidRowsAsSelectedGroups) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    { sentinel::storage::SQLiteStore store(database); }
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db,
        "CREATE TABLE process_samples (tick_id INTEGER NOT NULL REFERENCES ticks(id) ON DELETE CASCADE,"
        "pid INTEGER NOT NULL, creation_time INTEGER NOT NULL, image_name TEXT NOT NULL,"
        "cpu_percent REAL, working_set_bytes INTEGER NOT NULL, private_bytes INTEGER NOT NULL);"
        "INSERT INTO ticks(utc_ms,process_utc_ms) VALUES(12000,12000);"
        "INSERT INTO process_samples VALUES(1,4812,100,'Cursor.exe',20,1000,500);"
        "INSERT INTO process_samples VALUES(1,4813,200,'Cursor.exe',18,2000,700);",
        nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);
    sentinel::storage::SQLiteStore reopened(database);
    const auto ticks = reopened.readTicks(at(12), at(13));
    ASSERT_EQ(ticks.size(), 1u);
    ASSERT_TRUE(ticks[0].processContext);
    ASSERT_EQ(ticks[0].processContext->groups.size(), 1u);
    EXPECT_EQ(ticks[0].processContext->groups[0].name, L"Cursor");
    EXPECT_DOUBLE_EQ(*ticks[0].processContext->groups[0].cpuUsagePercent, 38.0);
    EXPECT_EQ(ticks[0].processContext->groups[0].workingSetBytes, 3000u);
    EXPECT_EQ(ticks[0].processContext->groups[0].processCount, 2u);
    // Per-process rows keep each member's CPU, so their measured count is known, not unknown.
    EXPECT_EQ(ticks[0].processContext->groups[0].measuredProcessCount, 2u);
}

TEST(SQLiteStore, MeasuredMemberCountsSurviveSaveAndReopen) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::telemetry::ProcessGroupSnapshot groups;
    groups.time.utc = at(12);
    groups.groups = {{.name = L"Cursor", .cpuUsagePercent = 38.0, .workingSetBytes = 3000,
        .privateBytes = 2000, .processCount = 3, .measuredProcessCount = 2}};
    auto anomaly = event(12, 10);
    anomaly.processContext = sentinel::attribution::ProcessContext{.sampledAt = groups.time, .groups = groups.groups};
    {
        sentinel::storage::SQLiteStore store(database);
        store.writeTick(at(12), system(12), groups, {anomaly});
    }

    sentinel::storage::SQLiteStore reopened(database);
    const auto ticks = reopened.readTicks(at(12), at(13));
    ASSERT_EQ(ticks.size(), 1u);
    ASSERT_TRUE(ticks[0].processContext);
    ASSERT_EQ(ticks[0].processContext->groups.size(), 1u);
    EXPECT_EQ(ticks[0].processContext->groups[0].processCount, 3u);
    EXPECT_EQ(ticks[0].processContext->groups[0].measuredProcessCount, 2u);
    ASSERT_EQ(ticks[0].anomalies.size(), 1u);
    ASSERT_TRUE(ticks[0].anomalies[0].processContext);
    EXPECT_EQ(ticks[0].anomalies[0].processContext->groups[0].measuredProcessCount, 2u);
}

TEST(SQLiteStore, GroupsSavedBeforeMeasuredCountsReadAsCoverageUnknown) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &db), SQLITE_OK);
    // The process group tables as they were before measured-member counts were recorded.
    ASSERT_EQ(sqlite3_exec(db,
        "CREATE TABLE ticks (id INTEGER PRIMARY KEY AUTOINCREMENT, utc_ms INTEGER NOT NULL,"
        "system_utc_ms INTEGER, cpu_percent REAL, memory_used_bytes INTEGER,"
        "memory_available_bytes INTEGER, process_utc_ms INTEGER, replay_identity TEXT);"
        "CREATE TABLE tick_process_groups (tick_id INTEGER NOT NULL REFERENCES ticks(id) ON DELETE CASCADE,"
        "group_order INTEGER NOT NULL, group_name TEXT NOT NULL, cpu_percent REAL,"
        "working_set_bytes INTEGER NOT NULL, private_bytes INTEGER NOT NULL,"
        "process_count INTEGER NOT NULL, PRIMARY KEY(tick_id,group_order));"
        "CREATE TABLE anomalies (id INTEGER PRIMARY KEY AUTOINCREMENT, tick_id INTEGER NOT NULL "
        "REFERENCES ticks(id) ON DELETE CASCADE, event_type INTEGER NOT NULL, state INTEGER NOT NULL,"
        "value REAL NOT NULL, occurred_utc_ms INTEGER NOT NULL, observed_utc_ms INTEGER NOT NULL);"
        "CREATE TABLE anomaly_process_context (anomaly_id INTEGER PRIMARY KEY REFERENCES anomalies(id) "
        "ON DELETE CASCADE, sampled_utc_ms INTEGER NOT NULL);"
        "CREATE TABLE anomaly_process_groups (anomaly_id INTEGER NOT NULL REFERENCES anomalies(id) "
        "ON DELETE CASCADE, group_order INTEGER NOT NULL, group_name TEXT NOT NULL, cpu_percent REAL,"
        "working_set_bytes INTEGER NOT NULL, private_bytes INTEGER NOT NULL,"
        "process_count INTEGER NOT NULL, PRIMARY KEY(anomaly_id,group_order));"
        "INSERT INTO ticks(utc_ms,process_utc_ms) VALUES(12000,12000);"
        "INSERT INTO tick_process_groups VALUES(1,0,'Cursor',38,3000,2000,3);"
        "INSERT INTO anomalies VALUES(1,1,0,0,97.2,10000,12000);"
        "INSERT INTO anomaly_process_context VALUES(1,11000);"
        "INSERT INTO anomaly_process_groups VALUES(1,0,'Cursor',38,3000,2000,3);",
        nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);

    sentinel::storage::SQLiteStore upgraded(database);
    const auto ticks = upgraded.readTicks(at(12), at(13));
    ASSERT_EQ(ticks.size(), 1u);
    ASSERT_TRUE(ticks[0].processContext);
    ASSERT_EQ(ticks[0].processContext->groups.size(), 1u);
    EXPECT_EQ(ticks[0].processContext->groups[0].processCount, 3u);
    EXPECT_FALSE(ticks[0].processContext->groups[0].measuredProcessCount.has_value());
    ASSERT_EQ(ticks[0].anomalies.size(), 1u);
    ASSERT_TRUE(ticks[0].anomalies[0].processContext);
    EXPECT_FALSE(ticks[0].anomalies[0].processContext->groups[0].measuredProcessCount.has_value());
}

TEST(SQLiteReader, ReadsAnUnmigratedDatabaseWithoutChangingIt) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &db), SQLITE_OK);
    // A database saved before measured-member counts, which only an owner would migrate.
    ASSERT_EQ(sqlite3_exec(db,
        "CREATE TABLE ticks (id INTEGER PRIMARY KEY AUTOINCREMENT, utc_ms INTEGER NOT NULL,"
        "system_utc_ms INTEGER, cpu_percent REAL, memory_used_bytes INTEGER,"
        "memory_available_bytes INTEGER, process_utc_ms INTEGER, replay_identity TEXT);"
        "CREATE TABLE tick_process_groups (tick_id INTEGER NOT NULL, group_order INTEGER NOT NULL,"
        "group_name TEXT NOT NULL, cpu_percent REAL, working_set_bytes INTEGER NOT NULL,"
        "private_bytes INTEGER NOT NULL, process_count INTEGER NOT NULL, PRIMARY KEY(tick_id,group_order));"
        "CREATE TABLE anomalies (id INTEGER PRIMARY KEY AUTOINCREMENT, tick_id INTEGER NOT NULL,"
        "event_type INTEGER NOT NULL, state INTEGER NOT NULL, value REAL NOT NULL,"
        "occurred_utc_ms INTEGER NOT NULL, observed_utc_ms INTEGER NOT NULL);"
        "CREATE TABLE anomaly_process_context (anomaly_id INTEGER PRIMARY KEY, sampled_utc_ms INTEGER NOT NULL);"
        "CREATE TABLE anomaly_process_groups (anomaly_id INTEGER NOT NULL, group_order INTEGER NOT NULL,"
        "group_name TEXT NOT NULL, cpu_percent REAL, working_set_bytes INTEGER NOT NULL,"
        "private_bytes INTEGER NOT NULL, process_count INTEGER NOT NULL, PRIMARY KEY(anomaly_id,group_order));"
        "CREATE TABLE metadata(key TEXT PRIMARY KEY, value TEXT NOT NULL);"
        "INSERT INTO metadata VALUES('store_id','legacy-store');"
        "INSERT INTO ticks(utc_ms,process_utc_ms) VALUES(12000,12000);"
        "INSERT INTO tick_process_groups VALUES(1,0,'Cursor',38,3000,2000,3);"
        "INSERT INTO anomalies VALUES(1,1,0,0,97.2,10000,12000);"
        "INSERT INTO anomaly_process_context VALUES(1,11000);"
        "INSERT INTO anomaly_process_groups VALUES(1,0,'Cursor',38,3000,2000,3);",
        nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);
    const std::string before = contents(database);

    {
        const sentinel::storage::SQLiteReader reader(database);
        EXPECT_EQ(reader.storeId(), "legacy-store");
        const auto ticks = reader.readTicks(at(12), at(13));
        ASSERT_EQ(ticks.size(), 1u);
        ASSERT_TRUE(ticks[0].processContext);
        ASSERT_EQ(ticks[0].processContext->groups.size(), 1u);
        EXPECT_EQ(ticks[0].processContext->groups[0].processCount, 3u);
        EXPECT_FALSE(ticks[0].processContext->groups[0].measuredProcessCount.has_value());
        ASSERT_EQ(ticks[0].anomalies.size(), 1u);
        ASSERT_TRUE(ticks[0].anomalies[0].processContext);
        EXPECT_FALSE(ticks[0].anomalies[0].processContext->groups[0].measuredProcessCount.has_value());
        // Summarised, the group keeps its statistics and its coverage reads as unknown.
        const auto series = reader.readProcessGroupSeries({at(12), at(13), std::chrono::seconds(1)}, {L"cursor"}).series;
        ASSERT_EQ(series.size(), 1u);
        EXPECT_EQ(series[0].name, L"cursor");
        ASSERT_EQ(series[0].buckets.size(), 1u);
        EXPECT_EQ(series[0].buckets[0].statistics.tickCount, 1);
        ASSERT_TRUE(series[0].buckets[0].statistics.cpuUsagePercent);
        EXPECT_EQ(series[0].buckets[0].statistics.cpuUsagePercent->average, 38.0);
        EXPECT_FALSE(series[0].buckets[0].statistics.lowestCoverage);
        const auto top = reader.readTopProcessGroups({at(12), at(13), sentinel::storage::ProcessGroupMetric::Cpu, 5}).groups;
        ASSERT_EQ(top.size(), 1u);
        EXPECT_EQ(top[0].name, L"Cursor");
        EXPECT_EQ(top[0].statistics.tickCount, 1);
        EXPECT_FALSE(top[0].statistics.lowestCoverage);
        // No owner has tracked gaps here yet, so none is invented for the history before.
        EXPECT_TRUE(reader.readGaps({at(0), at(20), std::nullopt, 10}).empty());
        EXPECT_FALSE(reader.gapsRecordedSince());
    }
    EXPECT_EQ(contents(database), before);
}

TEST(SQLiteReader, AnswersProcessGroupQueriesWithEmptyBucketsAndNoRankingFromADatabaseThatNeverSavedGroups) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &db), SQLITE_OK);
    // A database saved before process groups were, which only an owner would migrate.
    ASSERT_EQ(sqlite3_exec(db,
        "CREATE TABLE ticks (id INTEGER PRIMARY KEY AUTOINCREMENT, utc_ms INTEGER NOT NULL);"
        "CREATE TABLE metadata(key TEXT PRIMARY KEY, value TEXT NOT NULL);"
        "INSERT INTO metadata VALUES('store_id','legacy-store');"
        "INSERT INTO ticks(utc_ms) VALUES(12000);", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);

    const sentinel::storage::SQLiteReader reader(database);
    const auto [series, unsavedGroups, savedGroups, detailDeleted] =
        reader.readProcessGroupSeries({at(12), at(15), std::chrono::seconds(2)}, {L"cursor", L"WSL"});
    EXPECT_EQ(unsavedGroups, (std::vector<std::wstring>{L"Cursor", L"WSL"}));
    EXPECT_TRUE(savedGroups.empty());
    EXPECT_TRUE(detailDeleted.empty());
    ASSERT_EQ(series.size(), 2u);
    for (const auto& [name, buckets] : series) {
        ASSERT_EQ(buckets.size(), 2u);
        EXPECT_EQ(buckets[0].start, at(12));
        EXPECT_EQ(buckets[0].end, at(14));
        EXPECT_EQ(buckets[1].start, at(14));
        EXPECT_EQ(buckets[1].end, at(15));
        for (const auto& bucket : buckets) {
            EXPECT_EQ(bucket.statistics.tickCount, 0);
            EXPECT_FALSE(bucket.statistics.cpuUsagePercent);
            EXPECT_FALSE(bucket.statistics.workingSetBytes);
            EXPECT_FALSE(bucket.statistics.privateBytes);
            EXPECT_FALSE(bucket.statistics.lowestCoverage);
        }
    }
    EXPECT_TRUE(reader.readTopProcessGroups({at(12), at(15), sentinel::storage::ProcessGroupMetric::Cpu, 5}).groups.empty());
}

TEST(SQLiteReader, ReadsTicksLeftInTheLogByAnInterruptedOwnerWithoutChangingFiles) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    { sentinel::storage::SQLiteStore created(database); }
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &db), SQLITE_OK);
    // Close as an interrupted owner would: the last tick stays in the write-ahead log, never checkpointed.
    ASSERT_EQ(sqlite3_db_config(db, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO ticks(utc_ms) VALUES(12000);", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);
    auto log = database;
    log += "-wal";
    ASSERT_GT(std::filesystem::file_size(log), 0u);
    const std::string databaseBefore = contents(database);
    const std::string logBefore = contents(log);

    {
        const sentinel::storage::SQLiteReader reader(database);
        EXPECT_EQ(reader.readTicks(at(12), at(13)).size(), 1u);
    }
    EXPECT_EQ(contents(database), databaseBefore);
    EXPECT_EQ(contents(log), logBefore);
}

TEST(SQLiteReader, ReadsAPerProcessDatabaseThatPredatesProcessGroupTables) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &db), SQLITE_OK);
    // The schema from before process groups and anomaly context were stored.
    ASSERT_EQ(sqlite3_exec(db,
        "CREATE TABLE ticks (id INTEGER PRIMARY KEY AUTOINCREMENT, utc_ms INTEGER NOT NULL,"
        "system_utc_ms INTEGER, cpu_percent REAL, memory_used_bytes INTEGER,"
        "memory_available_bytes INTEGER, process_utc_ms INTEGER);"
        "CREATE TABLE process_samples (tick_id INTEGER NOT NULL, pid INTEGER NOT NULL,"
        "creation_time INTEGER NOT NULL, image_name TEXT NOT NULL, cpu_percent REAL,"
        "working_set_bytes INTEGER NOT NULL, private_bytes INTEGER NOT NULL);"
        "CREATE TABLE anomalies (id INTEGER PRIMARY KEY AUTOINCREMENT, tick_id INTEGER NOT NULL,"
        "event_type INTEGER NOT NULL, state INTEGER NOT NULL, value REAL NOT NULL,"
        "occurred_utc_ms INTEGER NOT NULL, observed_utc_ms INTEGER NOT NULL);"
        "CREATE TABLE metadata(key TEXT PRIMARY KEY, value TEXT NOT NULL);"
        "INSERT INTO metadata VALUES('store_id','per-process-store');"
        "INSERT INTO ticks(utc_ms,process_utc_ms) VALUES(12000,12000);"
        "INSERT INTO process_samples VALUES(1,4812,100,'Cursor.exe',20,1000,500);"
        "INSERT INTO anomalies VALUES(1,1,0,0,97.2,10000,12000);",
        nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);
    const std::string before = contents(database);

    {
        const sentinel::storage::SQLiteReader reader(database);
        const auto ticks = reader.readTicks(at(12), at(13));
        ASSERT_EQ(ticks.size(), 1u);
        ASSERT_TRUE(ticks[0].processContext);
        ASSERT_EQ(ticks[0].processContext->groups.size(), 1u);
        EXPECT_EQ(ticks[0].processContext->groups[0].name, L"Cursor");
        ASSERT_EQ(ticks[0].anomalies.size(), 1u);
        EXPECT_FALSE(ticks[0].anomalies[0].processContext);
    }
    EXPECT_EQ(contents(database), before);
}

TEST(SQLiteReader, AsksForAnOwnerStartWhenAnOlderOwnerWasInterruptedMidSave) {
    TemporaryDirectory directory;
    const auto live = directory.path / "live";
    const auto copy = directory.path / "copy";
    std::filesystem::create_directories(live);
    std::filesystem::create_directories(copy);
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16((live / "sentinel.db").c_str(), &db), SQLITE_OK);
    // Unsynced, so the journal header is complete as soon as the save starts.
    ASSERT_EQ(sqlite3_exec(db, "PRAGMA journal_mode=DELETE; PRAGMA synchronous=OFF;"
        "CREATE TABLE metadata(key TEXT PRIMARY KEY, value TEXT NOT NULL);"
        "INSERT INTO metadata VALUES('store_id','rollback-store');"
        "BEGIN; INSERT INTO metadata VALUES('pending','save');", nullptr, nullptr, nullptr), SQLITE_OK);
    // Capture the files mid-save, as an older rollback-journal owner would leave them when interrupted.
    std::filesystem::copy_file(live / "sentinel.db", copy / "sentinel.db");
    std::filesystem::copy_file(live / "sentinel.db-journal", copy / "sentinel.db-journal");
    sqlite3_close(db);
    const std::string before = contents(copy / "sentinel.db");

    try {
        const sentinel::storage::SQLiteReader reader(copy / "sentinel.db");
        FAIL() << "A read-only reader cannot recover an interrupted save";
    } catch (const sentinel::storage::SQLiteError& error) {
        EXPECT_NE(std::string(error.what()).find("start Sentinel"), std::string::npos) << error.what();
    }
    EXPECT_EQ(contents(copy / "sentinel.db"), before);
}

TEST(SQLiteReader, NeverCreatesADatabase) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    EXPECT_THROW(sentinel::storage::SQLiteReader reader(database), sentinel::storage::SQLiteError);
    EXPECT_FALSE(std::filesystem::exists(database));
}

TEST(SQLiteStore, PersistsAnomalyContextIndependentlyOfTickProcessGroups) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        store.writeTick(at(12), system(12), selectedProcessGroups(12),
            {attributedEvent(12, 10), event(12, 10)});
    }
    sentinel::storage::SQLiteStore reopened(database);
    const auto ticks = reopened.readTicks(at(12), at(13));
    ASSERT_EQ(ticks.size(), 1u);
    ASSERT_EQ(ticks[0].anomalies.size(), 2u);
    ASSERT_TRUE(ticks[0].anomalies[0].processContext);
    const auto& context = *ticks[0].anomalies[0].processContext;
    EXPECT_EQ(context.sampledAt.utc, at(11));
    ASSERT_EQ(context.groups.size(), 2u);
    EXPECT_EQ(context.groups[0].name, L"Cursor");
    EXPECT_DOUBLE_EQ(*context.groups[0].cpuUsagePercent, 38.0);
    EXPECT_EQ(context.groups[0].workingSetBytes, 3000u);
    EXPECT_EQ(context.groups[0].privateBytes, 2000u);
    EXPECT_EQ(context.groups[0].processCount, 2u);
    EXPECT_EQ(context.groups[1].name, L"WSL");
    EXPECT_FALSE(context.groups[1].cpuUsagePercent);
    EXPECT_FALSE(ticks[0].anomalies[1].processContext);
}

TEST(SQLiteStore, RemovingOnlyATicksRowKeepsItsAnomaliesTheirOrderCapturedGroupsAndTickId) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        store.writeTick(at(12), system(12), selectedProcessGroups(12), {attributedEvent(12, 10), event(12, 10)});
    }
    const nlohmann::json before = allAnomalies(database);
    ASSERT_EQ(before.size(), 2u);
    ASSERT_EQ(before[0]["context"]["groups"].size(), 2u);

    executeSql(database, "DELETE FROM ticks");
    EXPECT_EQ(allAnomalies(database), before);

    sentinel::storage::SQLiteStore store(database);
    EXPECT_EQ(allAnomalies(database), before);
    // A tick saved later never takes the removed tick's id, and so never its anomalies.
    store.writeTick(at(13), system(13), std::nullopt, {});
    const auto later = store.readTicks(at(13), at(14));
    ASSERT_EQ(later.size(), 1u);
    EXPECT_EQ(later[0].id, 2);
    EXPECT_TRUE(later[0].anomalies.empty());
    // The anomalies still name the tick they were detected on: with its row back, they are its again.
    executeSql(database, "INSERT INTO ticks(id,utc_ms) VALUES(1,12000)");
    const auto restored = store.readTicks(at(12), at(13));
    ASSERT_EQ(restored.size(), 1u);
    ASSERT_EQ(restored[0].anomalies.size(), 2u);
    EXPECT_EQ(restored[0].anomalies[0].id, before[0]["id"]);
    EXPECT_EQ(restored[0].anomalies[1].id, before[1]["id"]);
}

TEST(SQLiteStore, RetentionDeletesAnomaliesWithTheirTicksAndLeavesNoOrphans) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    store.writeTick(at(20), system(20), selectedProcessGroups(20), {attributedEvent(20, 19), event(20, 20)});
    // Each of these was observed on the other side of the cutoff from its tick, which alone decides.
    store.writeTick(at(29), system(29), selectedProcessGroups(29), {attributedEvent(31, 31)});
    store.writeTick(at(30), system(30), selectedProcessGroups(30), {attributedEvent(29, 28)});
    ASSERT_EQ(allAnomalies(database).size(), 4u);

    store.pruneBefore(at(30));
    EXPECT_EQ(countRows(database, "ticks"), 1);
    const nlohmann::json kept = allAnomalies(database);
    ASSERT_EQ(kept.size(), 1u);
    EXPECT_EQ(kept[0]["observed"], 29000);
    EXPECT_EQ(kept[0]["context"]["groups"].size(), 2u);
    EXPECT_EQ(countRows(database, "anomaly_process_context"), 1);
    EXPECT_EQ(countRows(database, "anomaly_process_groups"), 2);
    EXPECT_EQ(countRows(database, "anomalies WHERE tick_id NOT IN (SELECT id FROM ticks)"), 0);
    expectNoOrphans(database);
}

TEST(SQLiteStore, WhenAnomaliesAloneReachTheSizeCapTheOldestGoAfterAllButTheLatestTickAndLeaveNoOrphans) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database, 128 * 1024);
    for (int second = 1; second <= 400; ++second) {
        store.writeTick(at(second), system(second), selectedProcessGroups(second), {attributedEvent(second, second)});
    }
    const std::int64_t ticks = countRows(database, "ticks");
    ASSERT_LT(ticks, 100);
    // One anomaly was saved per tick. Those left are the newest, and outnumber the ticks.
    const nlohmann::json kept = allAnomalies(database);
    const auto count = static_cast<std::int64_t>(kept.size());
    ASSERT_LT(count, 400);
    EXPECT_GT(count, ticks + 100);
    EXPECT_EQ(kept.front()["observed"], (400 - count + 1) * 1000);
    EXPECT_EQ(kept.back()["observed"], 400'000);
    EXPECT_EQ(countRows(database, "anomaly_process_context"), count);
    EXPECT_EQ(countRows(database, "anomaly_process_groups"), count * 2);
    expectNoOrphans(database);
}

TEST(SQLiteStore, AnomaliesThatOutlivedTheirTicksRowSurviveTheSizeCapAndExpireByRetention) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database, 128 * 1024);
    for (const int second : {10, 20, 30}) {
        store.writeTick(at(second), system(second), std::nullopt, {attributedEvent(second, second)});
    }
    const nlohmann::json saved = allAnomalies(database);
    ASSERT_EQ(saved.size(), 3u);
    executeSql(database, "DELETE FROM ticks");

    // The size cap removes ticks far newer than these anomalies, which are still inside retention.
    for (int second = 101; second <= 500; ++second) {
        store.writeTick(at(second), system(second), selectedProcessGroups(second), {});
    }
    ASSERT_LT(countRows(database, "ticks"), 400);
    EXPECT_EQ(allAnomalies(database), saved);

    store.pruneBefore(at(20));
    EXPECT_EQ(allAnomalies(database), nlohmann::json::array({saved[1], saved[2]}));
    EXPECT_EQ(countRows(database, "anomaly_process_context"), 2);
    EXPECT_EQ(countRows(database, "anomaly_process_groups"), 4);
}

TEST(SQLiteStore, ExistingDatabaseConvertsWithEveryAnomalyIdAndCapturedGroupUnchanged) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    createDatabaseWithCascadingAnomalies(database);
    { sentinel::storage::SQLiteStore converted(database); }
    expectConverted(database);

    // Starting again changes nothing, and ids stay unique forever, even those deleted before the conversion.
    sentinel::storage::SQLiteStore store(database);
    store.writeTick(at(20), system(20), selectedProcessGroups(20), {attributedEvent(20, 20)});
    const auto saved = store.readTicks(at(20), at(21));
    ASSERT_EQ(saved.size(), 1u);
    EXPECT_EQ(saved[0].id, 10);
    ASSERT_EQ(saved[0].anomalies.size(), 1u);
    EXPECT_EQ(saved[0].anomalies[0].id, 41);
    // Captured groups still go with their anomaly.
    store.pruneBefore(at(20));
    EXPECT_EQ(allAnomalies(database).size(), 1u);
    EXPECT_EQ(countRows(database, "anomalies WHERE tick_id NOT IN (SELECT id FROM ticks)"), 0);
    expectNoOrphans(database);
}

TEST(SQLiteStore, DatabaseAtItsSizeCapConvertsWithNothingLostAndThenStaysWithinTheCap) {
    constexpr int capBytes = 128 * 1024;
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    createDatabaseWithCascadingAnomalies(database);
    {
        // Fill it as its owner did, until SQLite itself refuses to pass the cap.
        const Connection db = openConnection(database);
        ASSERT_NE(db, nullptr);
        ASSERT_EQ(sqlite3_exec(db.get(), "PRAGMA max_page_count=32", nullptr, nullptr, nullptr), SQLITE_OK);
        int result = SQLITE_OK;
        for (int second = 101; result == SQLITE_OK && second < 1000; ++second) {
            const std::string time = std::to_string(second * 1000);
            result = sqlite3_exec(db.get(), ("INSERT INTO ticks(utc_ms) VALUES(" + time + ");"
                "INSERT INTO anomalies(tick_id,event_type,state,value,occurred_utc_ms,observed_utc_ms) "
                "SELECT max(id),0,0,97.2," + time + "," + time + " FROM ticks;").c_str(), nullptr, nullptr, nullptr);
        }
        ASSERT_EQ(result, SQLITE_FULL);
    }
    // No page is left for the conversion's second copy of the anomalies.
    ASSERT_EQ(std::filesystem::file_size(database), static_cast<std::uintmax_t>(capBytes));
    ASSERT_EQ(countRows(database, "pragma_freelist_count WHERE freelist_count>0"), 0);
    const nlohmann::json anomalies = allAnomalies(database);
    const std::int64_t ticks = countRows(database, "ticks");
    ASSERT_GT(anomalies.size(), 100u);

    { sentinel::storage::SQLiteStore converted(database, capBytes); }
    EXPECT_EQ(allAnomalies(database), anomalies);
    EXPECT_EQ(countRows(database, "ticks"), ticks);
    EXPECT_EQ(countRows(database, "pragma_foreign_key_list('anomalies')"), 0);
    EXPECT_LE(std::filesystem::file_size(database), static_cast<std::uintmax_t>(capBytes));

    {
        sentinel::storage::SQLiteStore store(database, capBytes);
        for (int second = 1001; second <= 1400; ++second) {
            store.writeTick(at(second), system(second), selectedProcessGroups(second), {attributedEvent(second, second)});
        }
        EXPECT_EQ(store.readTicks(at(1400), at(1401)).size(), 1u);
    }
    EXPECT_LE(std::filesystem::file_size(database), static_cast<std::uintmax_t>(capBytes));
    expectNoOrphans(database);
}

TEST(SQLiteStore, ConversionInterruptedAtAnyPointIsFinishedByTheNextStart) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    createDatabaseWithCascadingAnomalies(database);
    const std::string original = contents(database);
    std::string log;
    {
        sentinel::storage::SQLiteStore converting(database);
        // Nothing is checkpointed while the owner runs, so everything it wrote is in the log, in order.
        ASSERT_EQ(contents(database), original);
        log = contents(directory.path / "sentinel.db-wal");
    }
    forEachInterruptedLog(log, [&](const std::string& written) {
        const auto interrupted = directory.path / "interrupted";
        std::filesystem::remove_all(interrupted);
        std::filesystem::create_directories(interrupted);
        std::ofstream(interrupted / "sentinel.db", std::ios::binary) << original;
        std::ofstream(interrupted / "sentinel.db-wal", std::ios::binary) << written;
        EXPECT_EQ(allAnomalies(interrupted / "sentinel.db"), releasedAnomalies());
        { sentinel::storage::SQLiteStore restarted(interrupted / "sentinel.db"); }
        expectConverted(interrupted / "sentinel.db");
    });
}

TEST(SQLiteReader, ReadsADatabaseNotYetConvertedWithoutChangingIt) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    createDatabaseWithCascadingAnomalies(database);
    const std::string before = contents(database);
    EXPECT_EQ(allAnomalies(database), releasedAnomalies());
    {
        const sentinel::storage::SQLiteReader reader(database);
        const auto ticks = reader.readTicks(at(0), at(100));
        ASSERT_EQ(ticks.size(), 3u);
        ASSERT_EQ(ticks[0].anomalies.size(), 2u);
        EXPECT_EQ(ticks[0].anomalies[0].id, 5);
        EXPECT_EQ(ticks[0].anomalies[1].id, 6);
        EXPECT_EQ(ticks[1].anomalies.size(), 1u);
        EXPECT_EQ(ticks[2].anomalies.size(), 1u);
    }
    EXPECT_EQ(contents(database), before);
}

TEST(SQLiteStore, AnomaliesQueriesAndArchivesAnswerTheSameBeforeAndAfterConversion) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    createDatabaseWithCascadingAnomalies(database);
    const auto query = [&database](const nlohmann::json& params) {
        const sentinel::monitoring::HistoryQueries history(database,
            [] { return sentinel::monitoring::MonitoringState::Operating; }, 5s);
        const auto answer = history.answer("anomalies", params);
        return answer && std::holds_alternative<nlohmann::json>(*answer)
            ? std::get<nlohmann::json>(*answer) : nlohmann::json();
    };
    const std::vector<nlohmann::json> questions = {
        {{"from", 0}, {"to", 20'000}},
        {{"from", 0}, {"to", 20'000}, {"limit", 1}},
        {{"from", 0}, {"to", 20'000}, {"types", {"HighCpu"}}, {"groups", {"cursor.exe"}}},
        {{"from", 10'000}, {"to", 13'500}}};
    sentinel::storage::ArchiveManager archive(directory.path / "archive");
    const auto addToArchive = [&](const std::string& project) {
        archive.createProject(project, project);
        const sentinel::storage::SQLiteReader history(database);
        archive.addToProject(project, {.from = at(0), .to = at(100), .includeSamples = true}, history);
    };
    std::vector<nlohmann::json> before;
    for (const auto& question : questions) before.push_back(query(question));
    addToArchive("before");

    { sentinel::storage::SQLiteStore converted(database); }

    EXPECT_EQ(before[0].at("anomalies").size(), 4u);
    EXPECT_FALSE(before[1].at("nextCursor").is_null());
    EXPECT_EQ(before[2].at("anomalies").size(), 2u);
    EXPECT_EQ(before[3].at("anomalies").size(), 3u);
    for (std::size_t index = 0; index < questions.size(); ++index) {
        EXPECT_EQ(query(questions[index]), before[index]) << questions[index];
    }
    addToArchive("after");
    for (const char* file : {"anomalies.jsonl", "samples.jsonl"}) {
        const std::string saved = contents(directory.path / "archive" / "before" / file);
        EXPECT_FALSE(saved.empty());
        EXPECT_EQ(contents(directory.path / "archive" / "after" / file), saved);
    }
    // Record ids survive too, so adding converted history again repeats nothing.
    const sentinel::storage::SQLiteReader history(database);
    archive.addToProject("before", {.from = at(0), .to = at(100), .includeSamples = true}, history);
    EXPECT_EQ(lines(directory.path / "archive" / "before" / "anomalies.jsonl").size(), 4u);
    EXPECT_EQ(lines(directory.path / "archive" / "before" / "samples.jsonl").size(), 3u);
}

TEST(SQLiteStore, KeepsCandidateUtcWhenWallClockChangesBeforeConfirmation) {
    TemporaryDirectory directory;
    sentinel::storage::SQLiteStore store(directory.path / "sentinel.db");
    sentinel::detection::AnomalyDetector detector;
    auto first = system(10);
    auto second = system(11);
    auto third = system(12);
    first.utcTimestamp = at(100);
    second.utcTimestamp = at(101);
    third.utcTimestamp = at(200);
    EXPECT_TRUE(detector.analyze(first).empty());
    EXPECT_TRUE(detector.analyze(second).empty());
    const auto detections = detector.analyze(third);
    ASSERT_EQ(detections.size(), 1u);
    sentinel::attribution::AnomalyEvent stored;
    stored.detection = detections[0];
    stored.observedAt = {third.timestamp, third.utcTimestamp};
    store.writeTick(at(200), third, std::nullopt, {stored});
    const auto ticks = store.readTicks(at(200), at(201));
    ASSERT_EQ(ticks.size(), 1u);
    ASSERT_EQ(ticks[0].anomalies.size(), 1u);
    EXPECT_EQ(ticks[0].anomalies[0].occurredUtcMilliseconds, 100000);
    EXPECT_EQ(ticks[0].anomalies[0].observedUtcMilliseconds, 200000);
}

TEST(SQLiteStore, PrunesCompleteOldTicksAndRespectsHalfOpenQueries) {
    TemporaryDirectory directory;
    sentinel::storage::SQLiteStore store(directory.path / "sentinel.db");
    store.writeTick(at(1), system(1), selectedProcessGroups(1), {event(1, 1)});
    store.writeTick(at(2), system(2), selectedProcessGroups(2), {});
    store.pruneBefore(at(2));
    EXPECT_EQ(countRows(directory.path / "sentinel.db", "ticks"), 1);
    EXPECT_TRUE(store.readTicks(at(1), at(2)).empty());
    const auto remaining = store.readTicks(at(2), at(3));
    ASSERT_EQ(remaining.size(), 1u);
    EXPECT_TRUE(remaining[0].anomalies.empty());
}

TEST(SQLiteStore, AppliesThirtyDayRetention) {
    TemporaryDirectory directory;
    sentinel::storage::SQLiteStore store(directory.path / "sentinel.db");
    const auto now = at(40 * 24 * 60 * 60);
    store.writeTick(now - 31 * 24h, system(1), std::nullopt, {event(1, 1)});
    store.writeTick(now - 30 * 24h, system(2), std::nullopt, {});
    sentinel::storage::RetentionManager retention(store, std::chrono::days(30));
    retention.apply(now);
    EXPECT_EQ(countRows(directory.path / "sentinel.db", "ticks"), 1);
}

TEST(SQLiteStore, UsesConfiguredRetention) {
    TemporaryDirectory directory;
    sentinel::storage::SQLiteStore store(directory.path / "sentinel.db");
    const auto now = at(40 * 24 * 60 * 60);
    store.writeTick(now - 8 * 24h, system(1), std::nullopt, {});
    store.writeTick(now - 7 * 24h, system(2), std::nullopt, {});
    sentinel::storage::RetentionManager retention(store, std::chrono::days(7));
    retention.apply(now);
    EXPECT_EQ(countRows(directory.path / "sentinel.db", "ticks"), 1);
}

TEST(SQLiteStore, SizeCapKeepsNewestAndRejectsOversizedTick) {
    TemporaryDirectory directory;
    sentinel::storage::SQLiteStore store(directory.path / "sentinel.db", 128 * 1024);
    for (int second = 1; second <= 400; ++second) {
        store.writeTick(at(second), system(second), selectedProcessGroups(second), {});
    }
    EXPECT_LE(std::filesystem::file_size(directory.path / "sentinel.db"), 128u * 1024u);
    EXPECT_LT(countRows(directory.path / "sentinel.db", "ticks"), 400);
    const auto latest = store.readTicks(at(400), at(401));
    ASSERT_EQ(latest.size(), 1u);
    auto huge = selectedProcessGroups(401);
    huge.groups[0].name = std::wstring(100000, L'x');
    EXPECT_THROW(store.writeTick(at(401), system(401), huge, {}), std::exception);
    EXPECT_TRUE(store.readTicks(at(400), at(401)).size() == 1u);
}

TEST(TickPacking, PackedTicksReadBackExactly) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveVariedTicks(store, 1000, 1400);
    const nlohmann::json saved = allTicks(database);
    ASSERT_EQ(saved.size(), 400u);

    EXPECT_EQ(packOldestTicks(store, at(1301)), 300);

    EXPECT_EQ(countRows(database, "ticks"), 100);
    EXPECT_EQ(allTicks(database), saved);
    EXPECT_EQ(allTicks(database, 7), saved);
    EXPECT_EQ(exactTicks(store.readTicks(at(0), at(2000), INT64_MIN, 0, 1000)), saved);
}

TEST(TickPacking, PacksOnlyWholeRunsThatEndedInTime) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    EXPECT_EQ(packOldestTicks(store, at(100'000)), 0);
    // Saved at 1000, 1299.999, 1300 and 1700 seconds: the first five minutes hold the first two.
    for (const std::int64_t milliseconds : {1'000'000, 1'299'999, 1'300'000, 1'700'000}) {
        store.writeTick(atMilliseconds(milliseconds), std::nullopt, std::nullopt, {});
    }
    const nlohmann::json saved = allTicks(database);
    EXPECT_EQ(packOldestTicks(store, atMilliseconds(1'299'999)), 0);
    EXPECT_EQ(countRows(database, "ticks"), 4);
    EXPECT_EQ(packOldestTicks(store, at(1300)), 2);
    EXPECT_EQ(packOldestTicks(store, at(1599)), 0);
    EXPECT_EQ(packOldestTicks(store, at(1600)), 1);
    EXPECT_EQ(packOldestTicks(store, at(2000)), 1);
    EXPECT_EQ(packOldestTicks(store, at(100'000)), 0);
    EXPECT_EQ(allTicks(database), saved);
}

TEST(TickPacking, RetryingASaveWhoseTickWasPackedSavesNothingMore) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    nlohmann::json saved;
    {
        sentinel::storage::SQLiteStore store(database);
        saveVariedTicks(store, 1000, 1020);
        saved = allTicks(database);
        ASSERT_EQ(packOldestTicks(store, at(2000)), 20);
        saveVariedTicks(store, 1000, 1020);
        EXPECT_EQ(allTicks(database), saved);
    }
    sentinel::storage::SQLiteStore reopened(database);
    saveVariedTicks(reopened, 1000, 1020);
    EXPECT_EQ(allTicks(database), saved);
    EXPECT_EQ(countRows(database, "anomalies"), 2);
    // Another tick of the same moment is not a retry, and no packed id is used again.
    ASSERT_EQ(reopened.saveTick("other:1", at(1010), std::nullopt, std::nullopt, {}).outcome,
        sentinel::storage::CommitOutcome::Committed);
    const auto ticks = reopened.readTicks(at(0), at(2000));
    ASSERT_EQ(ticks.size(), 21u);
    EXPECT_EQ(std::ranges::max(ticks, {}, &sentinel::storage::StoredTick::id).id, 21);
}

TEST(TickPacking, ARetryIsRecognisedInAnIntactBlockBesideADamagedOne) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    const auto save = [&store](const std::string& identity, int second) {
        return store.saveTick(identity, at(second), system(second), std::nullopt, {}).outcome;
    };
    constexpr auto committed = sentinel::storage::CommitOutcome::Committed;
    // The clock moves back, so two blocks cover the same time.
    for (int second = 1000; second < 1100; ++second) ASSERT_EQ(save("first:" + std::to_string(second), second), committed);
    ASSERT_EQ(packOldestTicks(store, at(2000)), 100);
    for (int second = 1010; second < 1100; ++second) ASSERT_EQ(save("second:" + std::to_string(second), second), committed);
    ASSERT_EQ(packOldestTicks(store, at(2000)), 90);
    executeSql(database, "CREATE TABLE intact AS SELECT * FROM tick_blocks");
    // The data alone, the time it is found by, and a time that hides it.
    for (const std::string damage : {"data=x'00'", "first_utc_ms=first_utc_ms+1", "first_utc_ms=5000000"}) {
        SCOPED_TRACE(damage);
        executeSql(database, ("UPDATE tick_blocks SET " + damage + " WHERE id=1").c_str());
        EXPECT_EQ(save("second:1050", 1050), committed);
        EXPECT_EQ(countRows(database, "ticks"), 0);
        // Whether the damaged block holds this one cannot be known. Saving it, perhaps twice, beats losing it.
        EXPECT_EQ(save("first:1050", 1050), committed);
        EXPECT_EQ(countRows(database, "ticks"), 1);
        executeSql(database, "DELETE FROM ticks; DELETE FROM tick_blocks; INSERT INTO tick_blocks SELECT * FROM intact");
    }
}

TEST(TickPacking, TicksWithPerProcessRowsStayUnpacked) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    for (int second = 12; second < 20; ++second) store.writeTick(at(second), system(second), std::nullopt, {});
    // As an old version saved them: the first and the fifth tick have per-process rows.
    executeSql(database,
        "CREATE TABLE process_samples (tick_id INTEGER NOT NULL REFERENCES ticks(id) ON DELETE CASCADE,"
        "pid INTEGER NOT NULL, creation_time INTEGER NOT NULL, image_name TEXT NOT NULL,"
        "cpu_percent REAL, working_set_bytes INTEGER NOT NULL, private_bytes INTEGER NOT NULL);"
        "CREATE INDEX processes_tick ON process_samples(tick_id);"
        "UPDATE ticks SET process_utc_ms=utc_ms WHERE id IN (1,5);"
        "INSERT INTO process_samples VALUES(1,4812,100,'Cursor.exe',20,1000,500),(5,4812,100,'Cursor.exe',18,2000,700);");
    const nlohmann::json saved = allTicks(database);
    EXPECT_EQ(packOldestTicks(store, at(1000)), 6);
    EXPECT_EQ(packOldestTicks(store, at(1000)), 0);
    EXPECT_EQ(countRows(database, "ticks WHERE id IN (1,5)"), 2);
    EXPECT_EQ(countRows(database, "process_samples"), 2);
    EXPECT_EQ(allTicks(database), saved);
}

TEST(TickPacking, HistorySavedByAnOlderVersionPacksUnchanged) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    createDatabaseWithCascadingAnomalies(database);
    // Saved before retries were recognised by identity.
    executeSql(database, "UPDATE ticks SET replay_identity=NULL WHERE id=3");
    const nlohmann::json saved = allTicks(database);
    sentinel::storage::SQLiteStore store(database);
    EXPECT_EQ(packOldestTicks(store, at(1000)), 3);
    EXPECT_EQ(allTicks(database), saved);
    EXPECT_EQ(allAnomalies(database), releasedAnomalies());
    // Id 9 was used by a tick already deleted, so the next one is 10.
    store.writeTick(at(500), std::nullopt, std::nullopt, {});
    EXPECT_EQ(store.readTicks(at(500), at(501)).at(0).id, 10);
}

TEST(TickPacking, TicksStayInOrderWhenTheClockMovedBackwards) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    const auto save = [&store](std::int64_t first, std::int64_t last, std::int64_t step) {
        for (std::int64_t time = first; time < last; time += step) {
            store.writeTick(atMilliseconds(time), system(static_cast<int>(time / 1000)), std::nullopt, {});
        }
    };
    save(1'000'000, 1'400'000, 2'000);
    ASSERT_GT(packOldestTicks(store, at(1300)), 0);
    // The clock moves back twice, into time that is already packed, and ticks share times.
    save(1'100'000, 1'500'000, 3'000);
    ASSERT_GT(packOldestTicks(store, at(1400)), 0);
    save(1'050'000, 1'450'000, 5'000);
    std::vector<std::pair<std::int64_t, std::int64_t>> expected;
    std::int64_t id = 0;
    for (const auto& [first, last, step] : {std::tuple{1'000'000, 1'400'000, 2'000}, {1'100'000, 1'500'000, 3'000},
            {1'050'000, 1'450'000, 5'000}}) {
        for (int time = first; time < last; time += step) expected.emplace_back(time, ++id);
    }
    std::ranges::sort(expected);
    const auto expectInOrder = [&](std::int64_t pageSize) {
        std::vector<std::pair<std::int64_t, std::int64_t>> read;
        for (const auto& tick : allTicks(database, pageSize)) read.emplace_back(tick.at("utc"), tick.at("id"));
        EXPECT_EQ(read, expected);
    };
    for (const std::int64_t pageSize : {1, 10, 256, 1000}) expectInOrder(pageSize);
    while (packOldestTicks(store, at(2000)) != 0) {}
    ASSERT_EQ(countRows(database, "ticks"), 0);
    ASSERT_GT(countRows(database, "tick_blocks a JOIN tick_blocks b ON a.id<b.id "
        "AND abs(a.first_utc_ms-b.first_utc_ms)<100000"), 0);
    for (const std::int64_t pageSize : {1, 10, 256, 1000}) expectInOrder(pageSize);
}

TEST(TickPacking, AFailureWhilePackingLeavesEveryTickOnceAndPackingWorksAfterwards) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveVariedTicks(store, 1000, 1700);
    const nlohmann::json saved = allTicks(database);
    ASSERT_EQ(packOldestTicks(store, at(1301)), 300);
    for (const char* failure : {
            "CREATE TRIGGER failure BEFORE DELETE ON ticks WHEN OLD.id=301 BEGIN SELECT RAISE(ABORT,'injected'); END",
            "CREATE TRIGGER failure BEFORE DELETE ON ticks WHEN OLD.id=450 BEGIN SELECT RAISE(ABORT,'injected'); END",
            "CREATE TRIGGER failure AFTER DELETE ON ticks WHEN OLD.id=600 BEGIN SELECT RAISE(ROLLBACK,'injected'); END",
            "CREATE TRIGGER failure BEFORE INSERT ON tick_blocks BEGIN SELECT RAISE(ABORT,'injected'); END",
            "CREATE TRIGGER failure AFTER INSERT ON tick_blocks BEGIN SELECT RAISE(ABORT,'injected'); END",
            "CREATE TRIGGER failure BEFORE INSERT ON history_summaries BEGIN SELECT RAISE(ABORT,'injected'); END",
            // The second of the two that these ticks get.
            "CREATE TRIGGER failure AFTER INSERT ON history_summaries WHEN NEW.stretch_utc_ms=1500000 "
            "BEGIN SELECT RAISE(ABORT,'injected'); END"}) {
        SCOPED_TRACE(failure);
        const std::int64_t summaries = countRows(database, "history_summaries");
        executeSql(database, failure);
        EXPECT_THROW(static_cast<void>(packOldestTicks(store, at(1700))), sentinel::storage::SQLiteError);
        EXPECT_EQ(countRows(database, "ticks"), 400);
        EXPECT_EQ(countRows(database, "history_summaries"), summaries);
        EXPECT_EQ(allTicks(database), saved);
        executeSql(database, "DROP TRIGGER failure");
    }
    EXPECT_EQ(packOldestTicks(store, at(1700)), 300);
    EXPECT_EQ(allTicks(database), saved);
}

TEST(TickPacking, PackingInterruptedAtAnyPointLeavesEveryTickOnce) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        saveVariedTicks(store, 1000, 1060);
    }
    const nlohmann::json saved = allTicks(database);
    const std::string original = contents(database);
    std::string log;
    {
        sentinel::storage::SQLiteStore packing(database);
        ASSERT_EQ(packOldestTicks(packing, at(2000)), 60);
        // Nothing is checkpointed yet, so everything packing wrote is in the log, in order.
        ASSERT_EQ(contents(database), original);
        log = contents(directory.path / "sentinel.db-wal");
    }
    int unpacked = 0;
    int packed = 0;
    forEachInterruptedLog(log, [&](const std::string& written) {
        const auto interrupted = directory.path / "interrupted";
        std::filesystem::remove_all(interrupted);
        std::filesystem::create_directories(interrupted);
        std::ofstream(interrupted / "sentinel.db", std::ios::binary) << original;
        std::ofstream(interrupted / "sentinel.db-wal", std::ios::binary) << written;
        EXPECT_EQ(allTicks(interrupted / "sentinel.db"), saved);
        const std::int64_t rows = countRows(interrupted / "sentinel.db", "ticks");
        EXPECT_TRUE(rows == 0 || rows == 60) << rows;
        // The table comes with the first summary.
        EXPECT_EQ(countRows(interrupted / "sentinel.db", "sqlite_master WHERE name='history_summaries'"), rows == 0 ? 1 : 0);
        if (rows == 0) EXPECT_EQ(countRows(interrupted / "sentinel.db", "history_summaries WHERE tick_count=60"), 1);
        ++(rows == 0 ? packed : unpacked);
        sentinel::storage::SQLiteStore restarted(interrupted / "sentinel.db");
        EXPECT_EQ(packOldestTicks(restarted, at(2000)), rows);
        EXPECT_EQ(allTicks(interrupted / "sentinel.db"), saved);
    });
    EXPECT_GT(unpacked, 0);
    EXPECT_GT(packed, 0);
}

namespace {

/** What the gaps of `database` say, and since when it has recorded them, as comparable JSON. */
[[nodiscard]] nlohmann::json allGaps(const std::filesystem::path& database) {
    const sentinel::storage::SQLiteReader reader(database);
    nlohmann::json output = nlohmann::json::array();
    const auto since = reader.gapsRecordedSince();
    output.push_back(since ? nlohmann::json(since->time_since_epoch().count()) : nlohmann::json());
    for (const auto& gap : reader.readGaps({at(0), at(1'000'000), std::nullopt, 1000})) {
        output.push_back({gap.id, gap.gap.start.time_since_epoch().count(), gap.gap.end.time_since_epoch().count(),
            static_cast<int>(gap.gap.cause)});
    }
    return output;
}

/** Every tick, anomaly and gap of `database`. */
[[nodiscard]] nlohmann::json allHistory(const std::filesystem::path& database) {
    return {{"ticks", allTicks(database)}, {"anomalies", allAnomalies(database, 1'000'000)}, {"gaps", allGaps(database)}};
}

/**
 * Save one tick per second in `[first, last)` whose measurements compress badly, so that a small
 * database fills. Each depends on its second alone, and every 50th has anomalies.
 */
void saveNoisyTicks(sentinel::storage::SQLiteStore& store, int first, int last) {
    for (int second = first; second < last; ++second) {
        std::mt19937_64 random(static_cast<std::uint64_t>(second));
        const auto percent = [&random] { return static_cast<double>(random() >> 11) / (1ULL << 53) * 100.0; };
        auto sample = system(second);
        sample.cpuUsagePercent = percent();
        sentinel::telemetry::ProcessGroupSnapshot processes;
        processes.time.utc = at(second);
        for (const wchar_t* name : {L"Cursor", L"WSL", L"chrome", L"code", L"explorer", L"System"}) {
            processes.groups.push_back({.name = name, .cpuUsagePercent = percent(), .workingSetBytes = random() >> 24,
                .privateBytes = random() >> 24, .processCount = 3, .measuredProcessCount = 2});
        }
        std::vector<sentinel::attribution::AnomalyEvent> anomalies;
        if (second % 50 == 0) anomalies = {attributedEvent(second, second - 2), event(second, second - 1)};
        store.writeTick(at(second), sample, processes, anomalies);
    }
}

void packEverything(sentinel::storage::SQLiteStore& store, const std::filesystem::path& database) {
    while (packOldestTicks(store, at(1'000'000)) != 0) {}
    ASSERT_EQ(countRows(database, "ticks"), 0);
}

/** Which copies of a block's description are damaged: the one in its row, the one in the index, or both. */
enum class Damaged { Row, IndexEntry, Both };

/** Apply `change`, the rest of an UPDATE, to the descriptions of packed blocks in the copies `damaged` names. */
void damageDescriptions(const std::filesystem::path& database, Damaged damaged, const std::string& change) {
    const std::string update = "UPDATE tick_blocks SET " + change + ";";
    const std::string columns = "(first_utc_ms,tick_count,format_version,data_checksum,header_checksum)";
    const std::string restore = "UPDATE tick_blocks SET " + columns + "=(SELECT first_utc_ms,tick_count,format_version,"
        "data_checksum,header_checksum FROM intact WHERE intact.id=tick_blocks.id);";
    executeSql(database, "CREATE TABLE intact AS SELECT * FROM tick_blocks;"
        "CREATE TABLE hidden AS SELECT * FROM sqlite_master WHERE name='tick_blocks_header'");
    if (damaged != Damaged::Row) executeSql(database, update.c_str());
    if (damaged != Damaged::Both) {
        // Hidden from SQLite, the index is not kept up with the table.
        executeSql(database, "PRAGMA writable_schema=ON; DELETE FROM sqlite_master WHERE name='tick_blocks_header'");
        executeSql(database, (damaged == Damaged::Row ? update : restore).c_str());
        executeSql(database, "PRAGMA writable_schema=ON; INSERT INTO sqlite_master SELECT * FROM hidden");
    }
    executeSql(database, "DROP TABLE intact; DROP TABLE hidden");
}

}  // namespace

namespace {

/** Have `maintainer` do all there is to do at `now`. */
void stepUntilDone(sentinel::storage::HistoryMaintainer& maintainer, std::chrono::system_clock::time_point now) {
    for (int step = 0; maintainer.step(now); ++step) ASSERT_LT(step, 10'000) << "Packing does not end";
}

/** Move what the write-ahead log holds into the database file, and return how large that then is. */
[[nodiscard]] std::uintmax_t checkpointedSize(const std::filesystem::path& database) {
    executeSql(database, "PRAGMA wal_checkpoint(TRUNCATE)");
    return std::filesystem::file_size(database);
}

[[nodiscard]] std::uintmax_t logSize(const std::filesystem::path& database) {
    return std::filesystem::file_size(database.string() + "-wal");
}

/** A stop condition that holds from its `checks`th check on, as when that is how far a slow disk gets in time. */
[[nodiscard]] std::function<bool()> stopAfter(int checks) {
    // Shared, as whoever keeps a copy of the condition goes on counting.
    return [left = std::make_shared<int>(checks)] { return (*left)-- <= 0; };
}

/** While this lives, connections that SQLite opens write to a disk that can be full. */
class DiskThatFills {
public:
    DiskThatFills() {
        isFull = false;
        windows_ = sqlite3_vfs_find(nullptr);
        vfs_ = *windows_;
        vfs_.zName = "disk-that-fills";
        vfs_.pAppData = windows_;
        vfs_.xOpen = open;
        EXPECT_EQ(sqlite3_vfs_register(&vfs_, 1), SQLITE_OK);
    }
    ~DiskThatFills() {
        sqlite3_vfs_unregister(&vfs_);
        sqlite3_vfs_register(windows_, 1);
    }
    DiskThatFills(const DiskThatFills&) = delete;
    DiskThatFills& operator=(const DiskThatFills&) = delete;
    static inline bool isFull = false;

private:
    /** Open as Windows does, and put `write` in between. */
    static int open(sqlite3_vfs* vfs, const char* name, sqlite3_file* file, int flags, int* openedFlags) {
        auto* const windows = static_cast<sqlite3_vfs*>(vfs->pAppData);
        const int result = windows->xOpen(windows, name, file, flags, openedFlags);
        if (result == SQLITE_OK) {
            original_ = file->pMethods;
            methods_ = *original_;
            methods_.xWrite = write;
            file->pMethods = &methods_;
        }
        return result;
    }
    /** SQLite's Windows VFS answers ERROR_DISK_FULL with SQLITE_FULL. */
    static int write(sqlite3_file* file, const void* data, int size, sqlite3_int64 offset) {
        return isFull ? SQLITE_FULL : original_->xWrite(file, data, size, offset);
    }
    static inline const sqlite3_io_methods* original_ = nullptr;
    static inline sqlite3_io_methods methods_{};
    sqlite3_vfs* windows_{};
    sqlite3_vfs vfs_{};
};

}  // namespace

TEST(HistoryMaintainer, PacksTicksOlderThanAnHourOneBlockAtATime) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    saveVariedTicks(store, 1200, 2100);
    const nlohmann::json saved = allTicks(database);

    EXPECT_FALSE(maintainer.step(at(1500) + 1h));
    EXPECT_EQ(countRows(database, "ticks"), 900);
    EXPECT_TRUE(maintainer.step(at(2099) + 1h));
    EXPECT_EQ(countRows(database, "ticks"), 600);
    EXPECT_TRUE(maintainer.step(at(2099) + 1h));
    EXPECT_EQ(countRows(database, "ticks"), 300);
    EXPECT_FALSE(maintainer.step(at(2099) + 1h));
    EXPECT_EQ(countRows(database, "ticks"), 300);
    EXPECT_EQ(allTicks(database), saved);
}

TEST(HistoryMaintainer, GivesTheSpaceItFreesBackToTheFile) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    saveNoisyTicks(store, 1000, 4000);
    const std::uintmax_t unpacked = checkpointedSize(database);
    stepUntilDone(maintainer, at(1'000'000));
    EXPECT_EQ(readInteger(database, "PRAGMA freelist_count"), 0);
    // Without waiting for a save to empty the write-ahead log.
    EXPECT_LT(std::filesystem::file_size(database), unpacked / 2);
}

TEST(HistoryMaintainer, PassesOverTicksItCannotPackAndRetriesThemAnHourLater) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    saveVariedTicks(store, 1200, 2100);
    const nlohmann::json saved = allTicks(database);
    executeSql(database, "CREATE TRIGGER failure BEFORE DELETE ON ticks WHEN OLD.id=450 "
        "BEGIN SELECT RAISE(ABORT,'injected'); END");
    const auto now = at(1'000'000);

    EXPECT_TRUE(maintainer.step(now));
    EXPECT_THROW(static_cast<void>(maintainer.step(now)), sentinel::storage::SQLiteError);
    EXPECT_TRUE(maintainer.step(now));
    EXPECT_FALSE(maintainer.step(now + 59min));
    EXPECT_EQ(countRows(database, "ticks WHERE id BETWEEN 301 AND 600"), 300);
    EXPECT_EQ(countRows(database, "ticks"), 300);
    EXPECT_EQ(allTicks(database), saved);

    EXPECT_THROW(static_cast<void>(maintainer.step(now + 1h)), sentinel::storage::SQLiteError);
    executeSql(database, "DROP TRIGGER failure");
    EXPECT_FALSE(maintainer.step(now + 119min));
    EXPECT_TRUE(maintainer.step(now + 2h));
    EXPECT_EQ(countRows(database, "ticks"), 0);
    EXPECT_EQ(allTicks(database), saved);
}

TEST(HistoryMaintainer, TicksThatKeepFailingNeverKeepNewerOnesWaiting) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    // Each more than 5 minutes from the next, so a run of its own.
    executeSql(database, "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<60) "
        "INSERT INTO ticks(utc_ms) SELECT i*400000 FROM n;"
        "CREATE TABLE attempts(tick_id INTEGER);"
        "CREATE TRIGGER failure BEFORE DELETE ON ticks WHEN OLD.id<=40 "
        "BEGIN SELECT RAISE(FAIL,'injected'); END");
    sentinel::storage::HistoryMaintainer maintainer(store);
    auto now = at(1'000'000);
    const auto runFor = [&](std::chrono::hours time) {
        int failures = 0;
        for (const auto end = now + time; now < end;) {
            try {
                now += maintainer.step(now) ? 1s : 60s;
            } catch (const sentinel::storage::SQLiteError&) {
                ++failures;
                // The longest the owner waits after a failure.
                now += 10min;
            }
        }
        return failures;
    };
    runFor(8h);
    EXPECT_EQ(countRows(database, "ticks WHERE id>40"), 0);
    EXPECT_EQ(countRows(database, "ticks"), 40);
    // Newer ticks go first while the others are tried again and again.
    executeSql(database, "INSERT INTO ticks(utc_ms) VALUES(30000000)");
    EXPECT_GT(runFor(1h), 0);
    EXPECT_EQ(countRows(database, "ticks"), 40);
    executeSql(database, "DROP TRIGGER failure");
    EXPECT_EQ(runFor(2h), 0);
    EXPECT_EQ(countRows(database, "ticks"), 0);
}

TEST(HistoryMaintainer, PacksFewerTicksAtATimeWhenCutShortAndThenWholeBlocksAgain) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    saveVariedTicks(store, 1000, 1600);
    nlohmann::json saved = allTicks(database);
    // Enough checks for about 50 ticks, never for the 300 of a whole block.
    for (int step = 0; maintainer.step(at(1'000'000), stopAfter(150)); ++step) ASSERT_LT(step, 200);
    EXPECT_EQ(countRows(database, "ticks"), 0);
    EXPECT_EQ(allTicks(database), saved);

    saveVariedTicks(store, 2000, 5000);
    saved = allTicks(database);
    stepUntilDone(maintainer, at(1'000'000));
    EXPECT_EQ(allTicks(database), saved);
    // Only the first few blocks are still short. A block of 5 minutes holds a tick more or less than 300.
    EXPECT_GE(countRows(database, "tick_blocks WHERE tick_count>=295"), 7);
}

TEST(HistoryMaintainer, KeepsTheLogShortWhileStepsAreCutShortSoNoSaveHasToEmptyIt) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    std::uintmax_t largest = 0;
    for (int second = 1000; second < 1600; ++second) {
        saveVariedTicks(store, second, second + 1);
        // Enough checks to empty the log, but not for any block.
        try { static_cast<void>(maintainer.step(at(1'000'000), stopAfter(1))); } catch (const sentinel::storage::SQLiteError&) {}
        largest = std::max(largest, logSize(database));
    }
    // A save would empty it at about 4 MiB.
    EXPECT_LT(largest, 2u * 1024 * 1024);
}

TEST(HistoryMaintainer, DoesNotMakeTheLogLongerWhileAReaderKeepsItFromBeingEmptied) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    saveNoisyTicks(store, 1000, 10'000);
    {
        const Connection reader = openConnection(database);
        ASSERT_EQ(sqlite3_exec(reader.get(), "BEGIN; SELECT count(*) FROM ticks", nullptr, nullptr, nullptr), SQLITE_OK);
        const std::uintmax_t before = logSize(database);
        for (int step = 0; step < 60; ++step) static_cast<void>(maintainer.step(at(1'000'000)));
        EXPECT_LT(logSize(database), before + 4u * 1024 * 1024);
        EXPECT_GT(countRows(database, "ticks"), 0);
    }
    stepUntilDone(maintainer, at(1'000'000));
    EXPECT_EQ(countRows(database, "ticks"), 0);
}

TEST(HistoryMaintainer, LeavesCleaningUpToTheNextStepWhenToldToStop) {
    TemporaryDirectory directory;
    const auto original = directory.path / "original.db";
    {
        sentinel::storage::SQLiteStore store(original);
        // Two runs.
        saveNoisyTicks(store, 1000, 1100);
        saveNoisyTicks(store, 1400, 1410);
    }
    /** How many pages a step packed but told to stop left to return. */
    std::set<std::int64_t> pagesLeft;
    // Told at the first check, then at the second, and so on, until a step is done before it is told.
    for (int checks = 0;; ++checks) {
        ASSERT_LT(checks, 10'000);
        const auto database = directory.path / ("sentinel" + std::to_string(checks) + ".db");
        std::filesystem::copy_file(original, database);
        sentinel::storage::SQLiteStore store(database);
        sentinel::storage::HistoryMaintainer maintainer(store);
        const std::string before = contents(database);
        bool isTold = false;
        const auto shouldStop = stopAfter(checks);
        EXPECT_TRUE(maintainer.step(at(1'000'000), [&] { return isTold = shouldStop(); }));
        // Told only once it was done.
        if (std::filesystem::file_size(database) < before.size()) break;
        EXPECT_TRUE(isTold);
        EXPECT_TRUE(contents(database) == before) << "It emptied the log after being told to stop";
        if (countRows(database, "ticks") == 110) continue;
        ASSERT_EQ(countRows(database, "ticks"), 10);
        pagesLeft.insert(readInteger(database, "PRAGMA freelist_count"));
        EXPECT_TRUE(maintainer.step(at(1'000'000), [isFirst = true]() mutable { return std::exchange(isFirst, false); }));
        EXPECT_EQ(countRows(database, "ticks"), 10) << "It went on packing before it had cleaned up";
        EXPECT_TRUE(maintainer.step(at(1'000'000)));
        EXPECT_EQ(countRows(database, "ticks"), 0);
        EXPECT_EQ(readInteger(database, "PRAGMA freelist_count"), 0);
        EXPECT_LT(std::filesystem::file_size(database), before.size());
    }
    // Told before returning any page, between two, and after the last.
    EXPECT_GE(pagesLeft.size(), 3u);
    EXPECT_TRUE(pagesLeft.contains(0));
}

TEST(HistoryMaintainer, DoesNotEmptyTheLogOnceItIsToldToStopAfterReturningFreedSpace) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    saveNoisyTicks(store, 1000, 1100);
    static_cast<void>(checkpointedSize(database));
    const std::string before = contents(database);
    // Another connection sees the block once it is committed, and then the free pages until all are returned.
    const auto isAllReturned = [&] {
        return countRows(database, "ticks") == 0 && readInteger(database, "PRAGMA freelist_count") == 0;
    };
    EXPECT_TRUE(maintainer.step(at(1'000'000), isAllReturned));
    EXPECT_TRUE(isAllReturned());
    EXPECT_TRUE(contents(database) == before);
    EXPECT_FALSE(maintainer.step(at(1'000'000)));
    EXPECT_FALSE(contents(database) == before);
}

TEST(HistoryMaintainer, PacksFewerTicksAfterEmptyingTheLogTookTooLong) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    saveNoisyTicks(store, 1200, 1800);
    static_cast<void>(checkpointedSize(database));
    const std::uintmax_t before = std::filesystem::file_size(database);
    // Time runs out while the log is emptied, which nothing can cut short.
    EXPECT_TRUE(maintainer.step(at(1'000'000), [&] { return std::filesystem::file_size(database) < before; }));
    EXPECT_EQ(countRows(database, "ticks"), 300);
    stepUntilDone(maintainer, at(1'000'000));
    EXPECT_EQ(countRows(database, "ticks"), 0);
    EXPECT_EQ(countRows(database, "tick_blocks WHERE tick_count=150"), 2);

    // The same when saves made the log long before the step. Runs are whole again by now.
    saveNoisyTicks(store, 2100, 2400);
    static_cast<void>(checkpointedSize(database));
    saveNoisyTicks(store, 2400, 2500);
    const std::string saved = contents(database);
    EXPECT_TRUE(maintainer.step(at(1'000'000), [&] { return contents(database) != saved; }));
    EXPECT_EQ(countRows(database, "ticks"), 400);
    EXPECT_TRUE(maintainer.step(at(1'000'000)));
    EXPECT_TRUE(maintainer.step(at(1'000'000)));
    EXPECT_EQ(countRows(database, "ticks"), 250);
}

TEST(HistoryMaintainer, CommittingABlockNeverEmptiesTheLogHoweverLongAndTheNextSaveDoes) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    // Five minutes of them make a block of over 4 MiB, as their names cannot be compressed.
    executeSql(database, "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<10000) "
        "INSERT INTO ticks(id,utc_ms,process_utc_ms) SELECT i,1000000+i*20,1000000+i*20 FROM n;"
        "INSERT INTO tick_process_groups(tick_id,group_order,group_name,working_set_bytes,private_bytes,process_count) "
        "SELECT id,0,hex(randomblob(500)),1,1,1 FROM ticks;");
    static_cast<void>(checkpointedSize(database));
    const std::string before = contents(database);
    const auto run = store.findPackableTicks(at(10'000), sentinel::storage::TICK_BLOCK_LENGTH);
    ASSERT_EQ(store.packTicks(run.value()), 10'000);
    EXPECT_GT(logSize(database), 4u * 1024 * 1024);
    EXPECT_TRUE(contents(database) == before);
    saveVariedTicks(store, 2000, 2001);
    EXPECT_FALSE(contents(database) == before);
}

TEST(HistoryMaintainer, PacksTicksSavedAfterTheClockMovedBackwardsBeforeThoseItPassedOver) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    saveVariedTicks(store, 1000, 1900);
    stepUntilDone(maintainer, at(1'000'000));
    saveVariedTicks(store, 200, 500);
    // Recorded in the future, as it turns out: not older than an hour until then.
    saveVariedTicks(store, 900'000, 900'010);
    const nlohmann::json saved = allTicks(database);
    stepUntilDone(maintainer, at(600) + 1h + 1min);
    EXPECT_EQ(countRows(database, "ticks"), 10);
    EXPECT_EQ(allTicks(database), saved);
}

TEST(HistoryMaintainer, GivesUpWheneverItIsToldToStopAndLeavesEveryTickOnce) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveVariedTicks(store, 1000, 1100);
    const nlohmann::json saved = allTicks(database);
    std::int64_t packed = 0;
    int checks = 0;
    // Told at the first check, then at the second, and so on, until it packs before it is told.
    for (; packed == 0; ++checks) {
        ASSERT_LT(checks, 10'000);
        int left = checks;
        try {
            packed = packOldestTicks(store, at(2000), [&left] { return left-- <= 0; });
        } catch (const sentinel::storage::SQLiteError& error) {
            ASSERT_EQ(error.code(), SQLITE_INTERRUPT) << error.what();
            ASSERT_EQ(countRows(database, "ticks"), 100);
            ASSERT_EQ(countRows(database, "tick_process_groups WHERE tick_id NOT IN (SELECT id FROM ticks)"), 0);
        }
    }
    EXPECT_GT(checks, 5);
    EXPECT_EQ(packed, 100);
    EXPECT_EQ(allTicks(database), saved);
}

TEST(HistoryMaintainer, ReportsTicksThatNeverGetPackedInTheTimeGivenAndGoesOnToNewerOnes) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    saveVariedTicks(store, 1000, 1600);
    const auto now = at(1'000'000);
    const auto isCutShort = [&] {
        try { return maintainer.step(now, stopAfter(3)); } catch (const sentinel::storage::SQLiteError&) { return false; }
    };
    int steps = 0;
    while (isCutShort()) ASSERT_LT(++steps, 15);
    EXPECT_GE(steps, 9);
    EXPECT_EQ(countRows(database, "ticks"), 600);
    stepUntilDone(maintainer, now);
    const std::int64_t passedOver = countRows(database, "ticks");
    EXPECT_GT(passedOver, 0);
    EXPECT_EQ(countRows(database, "ticks WHERE id<=" + std::to_string(passedOver)), passedOver);
    stepUntilDone(maintainer, now + 1h);
    EXPECT_EQ(countRows(database, "ticks"), 0);
    // Saving is never cut short.
    saveVariedTicks(store, 1600, 1610);
}

TEST(HistoryMaintainer, DoesNotWaitForAnotherConnectionThatIsWriting) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    saveVariedTicks(store, 1000, 1100);
    {
        const Connection other = openConnection(database);
        ASSERT_EQ(sqlite3_exec(other.get(), "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
        const auto start = std::chrono::steady_clock::now();
        EXPECT_THROW(static_cast<void>(maintainer.step(at(2000) + 1h)), sentinel::storage::SQLiteError);
        // A connection otherwise waits 5 seconds.
        EXPECT_LT(std::chrono::steady_clock::now() - start, 4s);
    }
    EXPECT_TRUE(maintainer.step(at(2000) + 1h));
    EXPECT_EQ(countRows(database, "ticks"), 0);
}

TEST(HistoryMaintainer, LooksThroughALongPastOfPerProcessRowsAlsoWhenCutShort) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    executeSql(database,
        "CREATE TABLE process_samples (tick_id INTEGER NOT NULL REFERENCES ticks(id) ON DELETE CASCADE,"
        "pid INTEGER NOT NULL, creation_time INTEGER NOT NULL, image_name TEXT NOT NULL,"
        "cpu_percent REAL, working_set_bytes INTEGER NOT NULL, private_bytes INTEGER NOT NULL);"
        "CREATE INDEX processes_tick ON process_samples(tick_id);"
        "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<20000) "
        "INSERT INTO ticks(id,utc_ms,process_utc_ms) SELECT i,1000000+i*1000,1000000+i*1000 FROM n;"
        "INSERT INTO process_samples SELECT id,4812,100,'Cursor.exe',20,1000,500 FROM ticks;");
    saveVariedTicks(store, 22'000, 22'010);
    const nlohmann::json saved = allTicks(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    for (int step = 0; maintainer.step(at(1'000'000), stopAfter(40)); ++step) {
        ASSERT_LT(step, 200) << "It looks through the same rows again and again";
    }
    EXPECT_EQ(countRows(database, "ticks"), 20'000);
    EXPECT_EQ(allTicks(database), saved);
}

TEST(HistoryMaintainer, PacksADatabaseAtItsSizeCapWithoutDeletingATick) {
    constexpr std::uintmax_t capBytes = 2 * 1024 * 1024;
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database, capBytes);
    sentinel::storage::HistoryMaintainer maintainer(store);
    int end = 1000;
    // Until saving had to delete the oldest ticks: then the database is at its cap.
    for (; end == 1000 || store.readTicks(at(1000), at(1001)).size() == 1; end += 10) saveNoisyTicks(store, end, end + 10);
    while (readInteger(database, "PRAGMA page_count") < static_cast<std::int64_t>(capBytes / 4096)) {
        saveNoisyTicks(store, end, end + 1);
        ++end;
    }
    const nlohmann::json saved = allHistory(database);
    ASSERT_GT(saved.at("ticks").size(), 1000u);

    stepUntilDone(maintainer, at(1'000'000));
    EXPECT_EQ(countRows(database, "ticks"), 0);
    EXPECT_EQ(allHistory(database), saved);
    EXPECT_LE(checkpointedSize(database), capBytes / 2);

    // The cap benefits: as many ticks again fit without deleting one.
    const auto first = saved.at("ticks").front();
    saveNoisyTicks(store, end, end + 500);
    EXPECT_EQ(allTicks(database).front(), first);
    EXPECT_LE(checkpointedSize(database), capBytes);
}

TEST(HistoryMaintainer, AFullDiskIsAFailureAlsoWhenTheDatabaseIsAtItsSizeCap) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    const DiskThatFills disk;
    { sentinel::storage::SQLiteStore store(database); saveNoisyTicks(store, 1000, 1400); }
    const nlohmann::json saved = allTicks(database);
    sentinel::storage::SQLiteStore store(database, std::filesystem::file_size(database));
    sentinel::storage::HistoryMaintainer maintainer(store);
    DiskThatFills::isFull = true;
    try {
        static_cast<void>(maintainer.step(at(100'000)));
        ADD_FAILURE() << "A full disk was not reported";
    } catch (const sentinel::storage::SQLiteError& error) {
        EXPECT_EQ(error.code(), SQLITE_FULL);
    }
    DiskThatFills::isFull = false;
    EXPECT_EQ(allTicks(database), saved);
    stepUntilDone(maintainer, at(100'000) + 1h);
    EXPECT_EQ(countRows(database, "ticks"), 0);
    EXPECT_EQ(allTicks(database), saved);
}

TEST(HistoryMaintainer, LoneTicksThatNeedMoreSpacePackedWaitForNewerOnesToMakeIt) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        // The first few are far enough apart to be a block each.
        for (int second = 1000; second < 3000; second += 400) saveNoisyTicks(store, second, second + 1);
        saveNoisyTicks(store, 3000, 3400);
    }
    const nlohmann::json saved = allTicks(database);
    // Not a page to spare.
    const std::uintmax_t capBytes = std::filesystem::file_size(database);
    sentinel::storage::SQLiteStore store(database, capBytes);
    sentinel::storage::HistoryMaintainer maintainer(store);
    ASSERT_TRUE(maintainer.step(at(100'000)));
    ASSERT_EQ(countRows(database, "ticks"), 405) << "The first tick did not need more space";
    stepUntilDone(maintainer, at(100'000));
    EXPECT_GT(countRows(database, "ticks"), 0);
    EXPECT_EQ(allTicks(database), saved);
    stepUntilDone(maintainer, at(100'000) + 1h);
    EXPECT_EQ(countRows(database, "ticks"), 0);
    EXPECT_EQ(allTicks(database), saved);
    EXPECT_LE(checkpointedSize(database), capBytes);
}

TEST(PackedHistoryDeletion, RetentionLeavesTheSameHistoryAsWithUnpackedTicks) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    using sentinel::storage::GapCause;
    using sentinel::storage::MonitoringGap;
    {
        sentinel::storage::SQLiteStore store(database);
        store.recordOwnerStart(at(900));
        saveVariedTicks(store, 1000, 1700);
        // Each was observed on the other side of a cutoff below from its tick, which alone decides.
        store.writeTick(at(1750), system(1750), selectedProcessGroups(1750), {attributedEvent(1770, 1770)},
            MonitoringGap{at(1699), at(1750), GapCause::Recovery});
        store.writeTick(at(1765), system(1765), selectedProcessGroups(1765), {attributedEvent(1100, 1099), event(1755, 1754)});
        store.writeTick(at(2400), system(2400), std::nullopt, {event(2400, 2400)},
            MonitoringGap{at(1765), at(2400), GapCause::Suspension});
    }
    const std::string original = contents(database);
    const auto copy = [&](const std::string& name) {
        std::filesystem::create_directories(directory.path / name);
        std::ofstream(directory.path / name / "sentinel.db", std::ios::binary) << original;
        return directory.path / name / "sentinel.db";
    };
    const auto rows = copy("rows");
    const auto blocks = copy("blocks");
    const auto halfPacked = copy("half-packed");
    sentinel::storage::SQLiteStore unpacked(rows);
    sentinel::storage::SQLiteStore packed(blocks);
    sentinel::storage::SQLiteStore partly(halfPacked);
    packEverything(packed, blocks);
    ASSERT_GT(packOldestTicks(partly, at(1301)), 0);
    ASSERT_EQ(allHistory(blocks), allHistory(rows));
    // Before the first tick, through a block, at its edges, past an anomaly, between blocks, and past everything.
    for (const std::int64_t cutoff : {999'000, 1'000'090, 1'150'000, 1'150'001, 1'299'000, 1'300'010, 1'350'500, 1'760'000, 2'000'000,
            2'400'000, 2'400'001}) {
        SCOPED_TRACE(cutoff);
        for (auto* store : {&unpacked, &packed, &partly}) store->pruneBefore(atMilliseconds(cutoff));
        EXPECT_EQ(allHistory(blocks), allHistory(rows));
        EXPECT_EQ(allHistory(halfPacked), allHistory(rows));
        EXPECT_EQ(countRows(blocks, "anomaly_process_groups"), countRows(rows, "anomaly_process_groups"));
    }
    EXPECT_TRUE(allTicks(blocks).empty());
    EXPECT_EQ(countRows(blocks, "tick_blocks"), 0);
}

TEST(PackedHistoryDeletion, TheSizeCapHoldsForADatabaseMostlyOfBlocksAndDeletesTheOldestHistory) {
    constexpr std::uintmax_t capBytes = 640 * 1024;
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    const auto reference = directory.path / "reference" / "sentinel.db";
    sentinel::storage::SQLiteStore uncapped(reference);
    sentinel::storage::SQLiteStore store(database, capBytes);
    for (auto* each : {&uncapped, &store}) each->recordOwnerStart(at(900));
    const auto save = [](sentinel::storage::SQLiteStore& to, int second, int last) {
        saveNoisyTicks(to, second, last - 1);
        // Every batch ends a gap.
        to.writeTick(at(last - 1), system(last - 1), std::nullopt, {event(last - 1, last - 1)},
            sentinel::storage::MonitoringGap{at(last - 2), at(last - 1), sentinel::storage::GapCause::Recovery});
    };
    constexpr int batch = 100;
    constexpr int end = 5000;
    std::int64_t mostBlocks = 0;
    for (int second = 1000; second < end; second += batch) {
        save(uncapped, second, second + batch);
        save(store, second, second + batch);
        while (packOldestTicks(store, at(second)) != 0) {}
        mostBlocks = std::max(mostBlocks, countRows(database, "tick_blocks"));
        EXPECT_EQ(store.readTicks(at(second + batch - 1), at(second + batch)).size(), 1u);
    }
    executeSql(database, "PRAGMA wal_checkpoint(TRUNCATE)");
    EXPECT_LE(std::filesystem::file_size(database), capBytes);
    ASSERT_GT(mostBlocks, 3);
    const nlohmann::json kept = allTicks(database);
    ASSERT_GT(kept.size(), 1000u);
    ASSERT_LT(kept.size(), static_cast<std::size_t>(end - 1000)) << "The cap removed nothing";
    ASSERT_GT(countRows(database, "ticks"), 0);
    // It makes room a little at a time, not a whole packed past at once.
    EXPECT_GT(countRows(database, "tick_blocks"), 3);

    // The ticks left are those retention would have left at the oldest one. Nothing else is gone.
    EXPECT_EQ(allAnomalies(database), allAnomalies(reference));
    EXPECT_EQ(allGaps(database), allGaps(reference));
    uncapped.pruneBefore(atMilliseconds(kept.front().at("utc")));
    EXPECT_EQ(kept, allTicks(reference));
}

TEST(PackedHistoryDeletion, ASaveThatFindsADatabaseFullOfBlocksDeletesTheOldestTicksAndSucceeds) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        saveNoisyTicks(store, 1000, 1300);
        packEverything(store, database);
        // The clock moved back, so the oldest ticks are spread over two blocks.
        saveNoisyTicks(store, 1100, 3000);
        packEverything(store, database);
    }
    { const sentinel::storage::SQLiteStore trimmed(database); }
    const nlohmann::json saved = allTicks(database);
    const std::uintmax_t size = std::filesystem::file_size(database);
    ASSERT_GT(size, 128u * 1024);
    ASSERT_EQ(readInteger(database, "PRAGMA freelist_count"), 0);

    sentinel::storage::SQLiteStore store(database, size);
    auto groups = selectedProcessGroups(4000);
    groups.groups[0].name = std::wstring(8000, L'x');
    const auto result = store.saveTick("new", at(4000), system(4000), groups, {event(4000, 4000)});
    EXPECT_EQ(result.outcome, sentinel::storage::CommitOutcome::Committed) << result.error;
    EXPECT_EQ(result.maintenanceError, "");
    nlohmann::json left = allTicks(database);
    ASSERT_GT(left.size(), 1000u);
    EXPECT_EQ(left.back().at("utc"), 4'000'000);
    left.erase(left.size() - 1);
    EXPECT_EQ(left, nlohmann::json(std::vector<nlohmann::json>(saved.end() - static_cast<std::ptrdiff_t>(left.size()), saved.end())));
    EXPECT_LT(left.size(), saved.size());
    executeSql(database, "PRAGMA wal_checkpoint(TRUNCATE)");
    EXPECT_LE(std::filesystem::file_size(database), size);
}

TEST(PackedHistoryDeletion, CuttingABlockOfAFullDatabaseSucceedsAlsoWhenTheRestTakesMoreSpace) {
    std::mt19937_64 random(1);
    const auto textOf = [&random](std::size_t length, std::size_t letters) {
        std::string text;
        while (text.size() < length) text += static_cast<char>('0' + random() % letters);
        return text;
    };
    // Compression codes each 64 KiB of data apart, with short codes for the letters common in it. Here
    // the second tick's few letters fill that much after the first tick's; without the first tick, some
    // of the third's many letters move in among them, where their codes are long.
    const std::string first = textOf(2000, 4);
    const std::string second = textOf(64 * 1024 - 2100, 4);
    const std::string third = textOf(26'000, 64);
    int grown = 0;
    // The space taken grows by whole pages, so which lengths need another one depends on the rest.
    for (std::size_t length = 20'000; length < 26'000; length += 400) {
        SCOPED_TRACE(length);
        TemporaryDirectory directory;
        const auto database = directory.path / "sentinel.db";
        {
            sentinel::storage::SQLiteStore store(database);
            int time = 1000;
            for (const std::string& identity : {first, second, third.substr(0, length)}) {
                ASSERT_EQ(store.saveTick(identity, at(time), system(time), std::nullopt, {}).outcome,
                    sentinel::storage::CommitOutcome::Committed);
                ++time;
            }
            ASSERT_EQ(packOldestTicks(store, at(2000)), 3);
            // More than the smallest cap.
            executeSql(database, "CREATE TABLE filler AS SELECT randomblob(150000)");
        }
        { const sentinel::storage::SQLiteStore trimmed(database); }
        ASSERT_EQ(readInteger(database, "PRAGMA freelist_count"), 0);
        const std::uintmax_t size = std::filesystem::file_size(database);
        nlohmann::json expected = allTicks(database);
        expected.erase(0);
        const std::int64_t dataSize = readInteger(database, "SELECT length(data) FROM tick_blocks");
        {
            sentinel::storage::SQLiteStore full(database, size);
            EXPECT_NO_THROW(full.pruneBefore(at(1001)));
        }
        EXPECT_EQ(allTicks(database), expected);
        EXPECT_GT(readInteger(database, "SELECT length(data) FROM tick_blocks"), dataSize);
        if (std::filesystem::file_size(database) <= size) continue;
        ++grown;
        // The owner enforces the cap right after retention, and the latest tick is still kept.
        sentinel::storage::SQLiteStore store(database, size);
        shrinkToCap(store);
        EXPECT_EQ(allTicks(database), nlohmann::json::array({expected.back()}));
        executeSql(database, "PRAGMA wal_checkpoint(TRUNCATE)");
        EXPECT_LE(std::filesystem::file_size(database), size);
    }
    EXPECT_GT(grown, 0) << "No rest needed another page";
}

TEST(PackedHistoryDeletion, TheSizeCapAlwaysKeepsTheLatestTick) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        saveNoisyTicks(store, 1000, 1700);
        packEverything(store, database);
        executeSql(database, "CREATE TABLE filler AS SELECT randomblob(150000)");
    }
    const nlohmann::json saved = allTicks(database);
    sentinel::storage::SQLiteStore store(database, 128 * 1024);
    EXPECT_THROW(shrinkToCap(store), std::runtime_error);
    EXPECT_EQ(allTicks(database), nlohmann::json::array({saved.back()}));
}

TEST(PackedHistoryDeletion, AnOwnerStartedWhenEveryTickIsPackedRecordsItsDowntimeAsAGap) {
    using sentinel::storage::GapCause;
    for (const bool isCleanStop : {true, false}) {
        SCOPED_TRACE(isCleanStop);
        TemporaryDirectory directory;
        const auto database = directory.path / "sentinel.db";
        const auto save = [](sentinel::storage::SQLiteStore& store, int first, int last) {
            for (int second = first; second < last; second += 10) store.writeTick(at(second), system(second), std::nullopt, {});
        };
        {
            sentinel::storage::SQLiteStore store(database);
            store.recordOwnerStart(at(990));
            save(store, 1000, 1260);
            ASSERT_EQ(packOldestTicks(store, at(2000)), 26);
            // The clock moved back: this block starts later than the first, but ends earlier.
            save(store, 1100, 1200);
            ASSERT_EQ(packOldestTicks(store, at(2000)), 10);
            ASSERT_EQ(countRows(database, "ticks"), 0);
            if (isCleanStop) store.recordCleanStop(at(1255));
        }
        sentinel::storage::SQLiteStore next(database);
        next.recordOwnerStart(at(5000));
        const auto gaps = sentinel::storage::SQLiteReader(database).readGaps({at(0), at(10'000), std::nullopt, 10});
        ASSERT_EQ(gaps.size(), 1u);
        EXPECT_EQ(gaps[0].gap.start, at(1250));
        EXPECT_EQ(gaps[0].gap.end, at(5000));
        EXPECT_EQ(gaps[0].gap.cause, isCleanStop ? GapCause::OwnerStopped : GapCause::OwnerInterrupted);
    }
}

TEST(PackedHistoryDeletion, AnOwnerStartsAlsoWhenTheLastBlockCannotBeRead) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        store.recordOwnerStart(at(990));
        saveVariedTicks(store, 1000, 1500);
        packEverything(store, database);
    }
    executeSql(database, "UPDATE tick_blocks SET data=x'00' WHERE first_utc_ms>1200000");
    sentinel::storage::SQLiteStore next(database);
    next.recordOwnerStart(at(5000));
    const auto gaps = sentinel::storage::SQLiteReader(database).readGaps({at(0), at(10'000), std::nullopt, 10});
    ASSERT_EQ(gaps.size(), 1u);
    // The block's first tick is the last whose time is still known.
    EXPECT_EQ(gaps[0].gap.start, atMilliseconds(readInteger(database, "SELECT max(first_utc_ms) FROM tick_blocks")));
    EXPECT_EQ(gaps[0].gap.end, at(5000));
}

TEST(PackedHistoryDeletion, AFailureWhileCuttingABlockLeavesAllHistoryOnceAndDeletingWorksAfterwards) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    store.recordOwnerStart(at(990));
    saveVariedTicks(store, 1000, 1700);
    ASSERT_EQ(packOldestTicks(store, at(1301)), 300);
    ASSERT_EQ(packOldestTicks(store, at(1601)), 300);
    const nlohmann::json saved = allHistory(database);
    for (const char* failure : {
            "CREATE TRIGGER failure BEFORE DELETE ON anomalies WHEN OLD.tick_id=351 BEGIN SELECT RAISE(ABORT,'injected'); END",
            "CREATE TRIGGER failure BEFORE DELETE ON tick_blocks WHEN OLD.id=2 BEGIN SELECT RAISE(ABORT,'injected'); END",
            "CREATE TRIGGER failure AFTER DELETE ON tick_blocks WHEN OLD.id=2 BEGIN SELECT RAISE(ROLLBACK,'injected'); END",
            "CREATE TRIGGER failure BEFORE INSERT ON tick_blocks BEGIN SELECT RAISE(ABORT,'injected'); END",
            "CREATE TRIGGER failure AFTER INSERT ON tick_blocks BEGIN SELECT RAISE(ABORT,'injected'); END",
            "CREATE TRIGGER failure BEFORE INSERT ON metadata BEGIN SELECT RAISE(ABORT,'injected'); END"}) {
        SCOPED_TRACE(failure);
        executeSql(database, failure);
        EXPECT_THROW(store.pruneBefore(at(1450)), sentinel::storage::SQLiteError);
        EXPECT_EQ(allHistory(database), saved);
        executeSql(database, "DROP TRIGGER failure");
    }
    store.pruneBefore(at(1450));
    const auto& ticks = saved.at("ticks");
    EXPECT_EQ(allTicks(database), nlohmann::json(std::vector<nlohmann::json>(ticks.begin() + 450, ticks.end())));
}

TEST(PackedHistoryDeletion, CuttingABlockInterruptedAtAnyPointLeavesEveryRemainingTickOnce) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        saveVariedTicks(store, 1000, 1060);
        packEverything(store, database);
    }
    { const sentinel::storage::SQLiteStore trimmed(database); }
    const nlohmann::json saved = allTicks(database);
    const nlohmann::json kept(std::vector<nlohmann::json>(saved.begin() + 20, saved.end()));
    const std::string original = contents(database);
    std::string log;
    {
        sentinel::storage::SQLiteStore store(database);
        store.pruneBefore(at(1020));
        ASSERT_EQ(contents(database), original);
        log = contents(directory.path / "sentinel.db-wal");
    }
    int whole = 0;
    int cut = 0;
    forEachInterruptedLog(log, [&](const std::string& written) {
        const auto interrupted = directory.path / "interrupted";
        std::filesystem::remove_all(interrupted);
        std::filesystem::create_directories(interrupted);
        std::ofstream(interrupted / "sentinel.db", std::ios::binary) << original;
        std::ofstream(interrupted / "sentinel.db-wal", std::ios::binary) << written;
        const nlohmann::json left = allTicks(interrupted / "sentinel.db");
        EXPECT_TRUE(left == saved || left == kept);
        ++(left == saved ? whole : cut);
        sentinel::storage::SQLiteStore restarted(interrupted / "sentinel.db");
        restarted.pruneBefore(at(1020));
        EXPECT_EQ(allTicks(interrupted / "sentinel.db"), kept);
    });
    EXPECT_GT(whole, 0);
    EXPECT_GT(cut, 0);
}

TEST(PackedHistoryDeletion, RetentionDeletesAnUnreadableBlockOnceAllItsTicksMustHaveExpired) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveVariedTicks(store, 1000, 1700);
    packEverything(store, database);
    const nlohmann::json saved = allTicks(database);
    executeSql(database, "UPDATE tick_blocks SET data=x'00' WHERE id=1");
    const std::int64_t first = readInteger(database, "SELECT first_utc_ms FROM tick_blocks WHERE id=1");
    // Until then, nobody can tell which of its ticks should be left.
    store.pruneBefore(atMilliseconds(first + 299'999));
    EXPECT_EQ(countRows(database, "tick_blocks WHERE id=1"), 1);
    EXPECT_EQ(store.readTicks(at(1302), at(1700), INT64_MIN, 0, 1000).size(), 398u);
    store.pruneBefore(atMilliseconds(first + 300'000));
    EXPECT_EQ(countRows(database, "tick_blocks WHERE id=1"), 0);
    EXPECT_EQ(allTicks(database), nlohmann::json(std::vector<nlohmann::json>(saved.begin() + 300, saved.end())));
    // The anomalies of its ticks went by the time they were observed.
    EXPECT_EQ(allAnomalies(database, 1290).size(), 0u);
}

TEST(PackedHistoryDeletion, RetentionDeletesABlockWhoseDescriptionIsDamagedOnceAllItsTicksMustHaveExpired) {
    for (const auto& [damaged, damage] : {std::pair{Damaged::IndexEntry, "first_utc_ms=1"}, {Damaged::IndexEntry, "first_utc_ms=9000000"},
            {Damaged::IndexEntry, "tick_count=2"}, {Damaged::IndexEntry, "header_checksum=0"}, {Damaged::Row, "first_utc_ms=1"},
            {Damaged::Row, "header_checksum=0"}}) {
        SCOPED_TRACE(std::to_string(static_cast<int>(damaged)) + damage);
        TemporaryDirectory directory;
        const auto database = directory.path / "sentinel.db";
        sentinel::storage::SQLiteStore store(database);
        store.writeTick(at(5000), system(5000), std::nullopt, {event(5000, 5000)});
        ASSERT_EQ(packOldestTicks(store, at(10'000)), 1);
        // The clock moved back, so a block packed later holds earlier ticks.
        store.writeTick(at(1000), system(1000), std::nullopt, {event(1000, 1000)});
        ASSERT_EQ(packOldestTicks(store, at(10'000)), 1);
        store.writeTick(at(6000), system(6000), std::nullopt, {event(6000, 6000)});
        // Unreadable data too, or retention would know each tick of the block.
        damageDescriptions(database, damaged, std::string("data=x'00',") + damage + " WHERE id=1");
        expectRefusedAs("damaged", [&] { static_cast<void>(store.readTicks(at(5000), at(5001))); });
        store.pruneBefore(atMilliseconds(5'299'999));
        EXPECT_EQ(countRows(database, "tick_blocks WHERE id=2"), 0);
        EXPECT_EQ(countRows(database, "tick_blocks WHERE id=1"), 1);
        EXPECT_EQ(allAnomalies(database, 10'000).size(), 2u);
        store.pruneBefore(atMilliseconds(5'300'000));
        EXPECT_EQ(countRows(database, "tick_blocks"), 0);
        EXPECT_EQ(store.readTicks(at(0), at(10'000)).size(), 1u);
        EXPECT_EQ(allAnomalies(database, 10'000).size(), 1u);
    }
}

TEST(PackedHistoryDeletion, ABlockWhoseAgeIsNowhereIntactIsKept) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveVariedTicks(store, 1000, 1020);
    packEverything(store, database);
    damageDescriptions(database, Damaged::Both, "first_utc_ms=1");
    store.pruneBefore(at(900'000));
    EXPECT_EQ(countRows(database, "tick_blocks"), 1);
    expectRefusedAs("damaged", [&] { static_cast<void>(store.readTicks(at(0), at(1))); });
}

TEST(PackedHistoryDeletion, DeletingABlockKeepsTheOnlyIntactDescriptionOfEveryOther) {
    for (const Damaged damaged : {Damaged::Row, Damaged::IndexEntry}) {
        SCOPED_TRACE(static_cast<int>(damaged));
        TemporaryDirectory directory;
        const auto database = directory.path / "sentinel.db";
        sentinel::storage::SQLiteStore store(database);
        saveVariedTicks(store, 1000, 1700);
        packEverything(store, database);
        const nlohmann::json saved = allTicks(database);
        damageDescriptions(database, damaged, "first_utc_ms=first_utc_ms+5000000");
        // SQLite deletes no block that its index describes differently.
        store.pruneBefore(at(1350));
        EXPECT_EQ(countRows(database, "tick_blocks"), 2);
        EXPECT_EQ(allTicks(database), nlohmann::json(std::vector<nlohmann::json>(saved.begin() + 350, saved.end())));
        EXPECT_EQ(readInteger(database, "SELECT count(*) FROM pragma_integrity_check WHERE integrity_check<>'ok'"), 0);
        store.pruneBefore(at(1650));
        EXPECT_EQ(allTicks(database), nlohmann::json(std::vector<nlohmann::json>(saved.begin() + 650, saved.end())));
    }
}

TEST(PackedHistoryDeletion, RepairingTheIndexOfAFullDatabaseMayTakeMoreSpace) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        saveNoisyTicks(store, 1000, 1700);
        packEverything(store, database);
    }
    // The index lacks most blocks.
    executeSql(database, "CREATE TABLE hidden AS SELECT * FROM sqlite_master WHERE name='tick_blocks_header';"
        "PRAGMA writable_schema=ON; DELETE FROM sqlite_master WHERE name='tick_blocks_header'");
    executeSql(database, "UPDATE tick_blocks SET first_utc_ms=1 WHERE id=1;"
        "INSERT INTO tick_blocks(first_utc_ms,tick_count,format_version,data_checksum,header_checksum,data) "
        "WITH RECURSIVE copy(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM copy WHERE n<1000) "
        "SELECT first_utc_ms,tick_count,format_version,data_checksum,header_checksum,x'00' FROM tick_blocks,copy WHERE id=3");
    executeSql(database, "PRAGMA writable_schema=ON; INSERT INTO sqlite_master SELECT * FROM hidden");
    executeSql(database, "DROP TABLE hidden");
    { const sentinel::storage::SQLiteStore trimmed(database); }
    ASSERT_EQ(readInteger(database, "PRAGMA freelist_count"), 0);
    sentinel::storage::SQLiteStore full(database, std::filesystem::file_size(database));
    full.pruneBefore(at(1300));
    EXPECT_EQ(countRows(database, "tick_blocks NOT INDEXED"), 1002);
    EXPECT_EQ(countRows(database, "tick_blocks INDEXED BY tick_blocks_header"), 1002);
}

TEST(PackedHistoryDeletion, RetentionTellsWhichAnomaliesHaveAPackedTickWithoutUnpackingIt) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    // Every anomaly was observed long before its tick's time, and the clock moved back between two of them.
    for (const int second : {3000, 9000, 6000, 7000}) {
        store.writeTick(at(second), system(second), std::nullopt, {event(second / 10, second / 10)});
    }
    executeSql(database, "DELETE FROM ticks WHERE utc_ms=7000000");
    packEverything(store, database);
    ASSERT_EQ(countRows(database, "tick_blocks"), 3);
    // Now unpacking can tell nothing.
    executeSql(database, "UPDATE tick_blocks SET data=x'00'");
    store.pruneBefore(at(2000));
    std::vector<std::int64_t> observed;
    for (const auto& anomaly : allAnomalies(database)) observed.push_back(anomaly.at("observed"));
    EXPECT_EQ(observed, (std::vector<std::int64_t>{300'000, 600'000, 900'000}));
}

TEST(PackedHistoryDeletion, TheSizeCapDeletesUnreadableBlocksInTheirTurn) {
    for (const auto& [damaged, damage] : {std::pair{Damaged::Both, "data=randomblob(length(data)) WHERE id<=3"},
            {Damaged::Both, "data=randomblob(length(data))"}, {Damaged::IndexEntry, "data=randomblob(length(data)),first_utc_ms=1 WHERE id<=3"},
            {Damaged::IndexEntry, "data=randomblob(length(data)),first_utc_ms=9000000"}, {Damaged::Row, "data=randomblob(length(data)),first_utc_ms=1"}}) {
        SCOPED_TRACE(std::to_string(static_cast<int>(damaged)) + damage);
        TemporaryDirectory directory;
        const auto database = directory.path / "sentinel.db";
        {
            sentinel::storage::SQLiteStore store(database);
            saveNoisyTicks(store, 1000, 2500);
            packEverything(store, database);
        }
        damageDescriptions(database, damaged, damage);
        { const sentinel::storage::SQLiteStore trimmed(database); }
        sentinel::storage::SQLiteStore store(database, std::filesystem::file_size(database));
        // Too large for the space that is left.
        auto groups = selectedProcessGroups(3000);
        groups.groups[0].name = std::wstring(8000, L'x');
        EXPECT_EQ(store.saveTick("new", at(3000), system(3000), groups, {}).outcome,
            sentinel::storage::CommitOutcome::Committed);
        EXPECT_EQ(countRows(database, "tick_blocks WHERE id=1"), 0);
        EXPECT_EQ(countRows(database, "tick_blocks"), 4);
        EXPECT_EQ(countRows(database, "ticks"), 1);
    }
}

TEST(PackedHistoryDeletion, TheSizeCapKeepsTheLatestReadableTickBesideAnUnreadableBlock) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        saveNoisyTicks(store, 1000, 1600);
        packEverything(store, database);
        // The second block could hold ticks later than these.
        for (const int second : {1310, 1320}) store.writeTick(at(second), system(second), std::nullopt, {});
    }
    executeSql(database, "UPDATE tick_blocks SET data=x'00'; CREATE TABLE filler AS SELECT randomblob(150000)");
    sentinel::storage::SQLiteStore store(database, 128 * 1024);
    EXPECT_THROW(shrinkToCap(store), std::runtime_error);
    EXPECT_EQ(countRows(database, "ticks"), 1);
    EXPECT_EQ(countRows(database, "ticks WHERE utc_ms=1320000"), 1);
}

TEST(TickPacking, ADamagedBlockIsAnErrorAndTicksOutsideItStillRead) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveVariedTicks(store, 1000, 1400);
    ASSERT_EQ(packOldestTicks(store, at(1301)), 300);
    sentinel::storage::ArchiveManager archive(directory.path / "archive");
    archive.createProject("incident", "Incident");
    executeSql(database, "CREATE TABLE intact AS SELECT * FROM tick_blocks");
    const std::int64_t size = readInteger(database, "SELECT length(data) FROM tick_blocks");
    ASSERT_GT(size, 1000);
    std::vector<std::string> damages = {"data=x''", "data=substr(data,1,length(data)-1)", "data=data||x'00'", "data=zeroblob(length(data))",
        "data=(SELECT randomblob(length(data)))"};
    for (std::int64_t offset = 1; offset <= size; offset += offset < 64 ? 1 : 211) {
        // One byte changed.
        const std::string position = std::to_string(offset);
        damages.push_back("data=CAST(substr(data,1," + position + "-1)||CASE substr(data," + position + ",1) WHEN x'00' THEN x'01' "
            "ELSE x'00' END||substr(data," + position + "+1) AS BLOB)");
    }
    for (const std::string& damage : damages) {
        SCOPED_TRACE(damage);
        executeSql(database, ("UPDATE tick_blocks SET " + damage).c_str());
        const sentinel::storage::SQLiteReader reader(database);
        EXPECT_THROW(static_cast<void>(reader.readTicks(at(1200), at(1202))), sentinel::storage::SQLiteError);
        EXPECT_THROW(static_cast<void>(reader.readTicks(at(0), at(2000))), sentinel::storage::SQLiteError);
        EXPECT_EQ(reader.readTicks(at(1302), at(1400)).size(), 98u);
        executeSql(database, "DELETE FROM tick_blocks; INSERT INTO tick_blocks SELECT * FROM intact");
    }
    executeSql(database, "UPDATE tick_blocks SET data=x'00'");
    const sentinel::storage::SQLiteReader reader(database);
    EXPECT_THROW(archive.addToProject("incident", {.from = at(0), .to = at(2000), .includeSamples = true}, reader),
        sentinel::storage::SQLiteError);
    // Saving goes on even at a time the damaged block covers.
    EXPECT_EQ(store.saveTick("later", at(1100), std::nullopt, std::nullopt, {}).outcome,
        sentinel::storage::CommitOutcome::Committed);
}

TEST(TickPacking, ABlockWhoseDescriptionIsDamagedFailsEveryRead) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveVariedTicks(store, 1000, 1700);
    ASSERT_EQ(packOldestTicks(store, at(1301)), 300);
    ASSERT_EQ(packOldestTicks(store, at(1601)), 300);
    executeSql(database, "CREATE TABLE intact AS SELECT * FROM tick_blocks");
    std::vector<std::string> damages = {"first_utc_ms=5000000", "first_utc_ms=first_utc_ms+1000", "first_utc_ms=first_utc_ms-1000000",
        "first_utc_ms=-first_utc_ms", "tick_count=tick_count-1", "format_version=0", "format_version=2", "data_checksum=data_checksum+1",
        "header_checksum=header_checksum+1"};
    // One bit changed.
    for (int bit = 0; bit < 62; ++bit) {
        const std::string mask = std::to_string(std::int64_t{1} << bit);
        damages.push_back("first_utc_ms=(first_utc_ms|" + mask + ")-(first_utc_ms&" + mask + ")");
    }
    for (const std::string& damage : damages) {
        SCOPED_TRACE(damage);
        executeSql(database, ("UPDATE tick_blocks SET " + damage + " WHERE id=1").c_str());
        const sentinel::storage::SQLiteReader reader(database);
        // Inside the block, at its edge, in the next block, among the rows after both, and everything. Nobody can tell
        // which of these the damaged block belongs to.
        for (const auto& [from, to] : {std::pair{1200, 1202}, {1000, 1001}, {1400, 1401}, {1650, 1660}, {0, 10'000}}) {
            SCOPED_TRACE(from);
            expectRefusedAs("damaged", [&] { static_cast<void>(reader.readTicks(at(from), at(to))); });
        }
        EXPECT_EQ(store.saveTick(damage, at(1800), std::nullopt, std::nullopt, {}).outcome,
            sentinel::storage::CommitOutcome::Committed);
        executeSql(database, "DELETE FROM tick_blocks; INSERT INTO tick_blocks SELECT * FROM intact");
    }
}

TEST(TickPacking, ABlockThatTheIndexAndTheTableDescribeDifferentlyIsNeverReadWrongly) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        saveVariedTicks(store, 1000, 1700);
        ASSERT_EQ(packOldestTicks(store, at(1301)), 300);
        ASSERT_EQ(packOldestTicks(store, at(1601)), 300);
    }
    damageDescriptions(database, Damaged::Row, "first_utc_ms=5000000 WHERE id=1");
    ASSERT_EQ(readInteger(database, "SELECT max(first_utc_ms) FROM tick_blocks NOT INDEXED"), 5'000'000);
    ASSERT_LT(readInteger(database, "SELECT max(first_utc_ms) FROM tick_blocks INDEXED BY tick_blocks_header"), 2'000'000);
    const sentinel::storage::SQLiteReader reader(database);
    expectRefusedAs("damaged", [&] { static_cast<void>(reader.readTicks(at(1200), at(1202))); });
    // The index still tells where the block belongs.
    EXPECT_EQ(reader.readTicks(at(1400), at(1600)).size(), 200u);
    EXPECT_TRUE(reader.readTicks(at(5000), at(5001)).empty());
}

TEST(TickPacking, RefusesABlockInANewerFormat) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveVariedTicks(store, 1000, 1020);
    ASSERT_EQ(packOldestTicks(store, at(2000)), 20);
    rewriteBlock(database, [](auto& block) { ++block.header.formatVersion; });
    const sentinel::storage::SQLiteReader reader(database);
    expectRefusedAsNewer([&] { static_cast<void>(reader.readTicks(at(0), at(2000))); });
    // Its time can be trusted, so it is no obstacle elsewhere.
    EXPECT_TRUE(reader.readTicks(at(1301), at(2000)).empty());
}

TEST(TickBlock, RefusesDataThatClaimsMoreThanABlockHolds) {
    using sentinel::storage::decodeTickBlock;
    using sentinel::storage::TickBlockError;
    const std::string none(1, '\0');
    // No names and no ticks: what the cases below start from does decode.
    EXPECT_TRUE(decodeTickBlock(craftBlock(none + none, 0)).ticks.empty());

    // The compressed data starts with a header that gives its unpacked size in bytes 8 to 15 and its
    // chunk size, here 1 MiB, in bytes 16 to 23. Byte 6 is a check of the header: one of its values is right.
    for (const std::uint64_t claimed : {1ULL << 30, 1ULL << 45, UINT64_MAX / 2, UINT64_MAX}) {
        auto block = craftBlock(none + none, 0);
        for (std::size_t index = 0; index < 8; ++index) {
            block.data.at(8 + index) = static_cast<std::byte>(claimed >> (8 * index));
            block.data.at(16 + index) = static_cast<std::byte>((1ULL << 20) >> (8 * index));
        }
        for (int check = 0; check < 256; ++check) {
            SCOPED_TRACE(std::to_string(claimed) + " " + std::to_string(check));
            block.data[6] = static_cast<std::byte>(check);
            sentinel::storage::sealTickBlock(block);
            EXPECT_THROW(static_cast<void>(decodeTickBlock(block)), TickBlockError);
        }
    }

    const std::vector<std::pair<std::string, std::string>> layouts = {
        {"more names than data", variableLength(1ULL << 60)},
        {"a name longer than the data", variableLength(1) + variableLength(1ULL << 60)},
        {"more ticks than data", none + variableLength(1ULL << 60)},
        {"a number without an end", std::string(20, '\xFF')},
        {"data after the last column", none + none + none},
    };
    for (const auto& [name, layout] : layouts) {
        SCOPED_TRACE(name);
        EXPECT_THROW(static_cast<void>(decodeTickBlock(craftBlock(layout, 1))), TickBlockError);
    }
}

TEST(TickBlock, RefusesDataThatWouldTakeFarMoreMemoryThanItsSize) {
    using sentinel::storage::decodeTickBlock;
    using sentinel::storage::TickBlockError;
    const auto peakMemory = [] {
        PROCESS_MEMORY_COUNTERS counters{};
        EXPECT_TRUE(GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)));
        return counters.PeakPagefileUsage;
    };
    // No names, and 100 ticks without system samples.
    constexpr int ticks = 100;
    const std::string absent(ticks, '\0');
    const std::string present(ticks, '\1');
    const std::string start = std::string(1, '\0') + variableLength(ticks) + absent + absent + absent;
    // Every tick claims the same 200,000 bytes as its own process groups.
    constexpr int groups = 200'000;
    std::string manyGroups = start + present + absent + absent;
    for (int tick = 0; tick < ticks; ++tick) manyGroups += variableLength(groups);
    manyGroups += std::string(groups, '\0');
    // Every identity repeats the first one, of 8 MB.
    constexpr std::size_t length = 8'000'000;
    std::string longIdentities = start + absent + present + variableLength(0) + variableLength(length) + std::string(length, 'x');
    for (int tick = 1; tick < ticks; ++tick) longIdentities += variableLength(length) + variableLength(0);
    for (const std::string& layout : {manyGroups, longIdentities}) {
        const auto block = craftBlock(layout, ticks);
        const SIZE_T before = peakMemory();
        EXPECT_THROW(static_cast<void>(decodeTickBlock(block)), TickBlockError);
        EXPECT_LT(peakMemory() - before, 250'000'000u);
    }
}

TEST(SQLiteStore, RefusesADatabaseInANewerFormatWithoutChangingIt) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    { sentinel::storage::SQLiteStore store(database); }
    EXPECT_EQ(countRows(database, "pragma_user_version WHERE user_version=1"), 1);
    executeSql(database, "PRAGMA journal_mode=DELETE; PRAGMA user_version=2");
    const std::string before = contents(database);
    expectRefusedAsNewer([&] { sentinel::storage::SQLiteStore store(database); });
    expectRefusedAsNewer([&] { sentinel::storage::SQLiteReader reader(database); });
    EXPECT_EQ(contents(database), before);
}

TEST(SQLiteReader, ReadsEachTickOnceWhileTicksArePacked) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    constexpr int blocks = 150;
    for (int block = 0; block < blocks; ++block) {
        for (int tick = 0; tick < 3; ++tick) store.writeTick(at(block * 300 + tick), system(1), std::nullopt, {});
    }
    std::atomic<bool> isPacked{false};
    std::thread maintainer([&] {
        try {
            while (packOldestTicks(store, at(1'000'000)) != 0) {}
        } catch (const std::exception& error) {
            ADD_FAILURE() << error.what();
        }
        isPacked = true;
    });
    const sentinel::storage::SQLiteReader reader(database);
    bool wasPacked = false;
    for (int read = 0; !wasPacked; ++read) {
        wasPacked = isPacked;
        const auto ticks = reader.readTicks(at(0), at(1'000'000), INT64_MIN, 0, 1000);
        EXPECT_EQ(ticks.size(), 3u * blocks) << "read " << read;
    }
    maintainer.join();
    EXPECT_EQ(countRows(database, "ticks"), 0);
}

TEST(ArchiveManager, AddsTheSameRecordsFromUnpackedHalfPackedAndPackedHistory) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveVariedTicks(store, 1000, 1900);
    sentinel::storage::ArchiveManager archive(directory.path / "archive");
    const std::vector<sentinel::storage::ArchiveSelection> selections = {
        {.from = at(0), .to = at(2000), .includeSamples = true},
        // Both ends cut through a block, once everything is packed.
        {.from = at(1123), .to = at(1777), .includeSamples = true},
        {.from = at(1100), .to = at(1200), .applications = {L"cursor.exe", L"\u8BB0\u4E8B\u672C.exe"},
            .eventTypes = {sentinel::detection::EventType::HighCpu}, .includeSamples = true}};
    const auto addAll = [&](const std::string& state) {
        const sentinel::storage::SQLiteReader history(database);
        for (std::size_t index = 0; index < selections.size(); ++index) {
            const std::string project = state + "-" + std::to_string(index);
            archive.createProject(project, project);
            archive.addToProject(project, selections[index], history);
        }
    };
    const auto expectSameAsUnpacked = [&](const std::string& state) {
        for (std::size_t index = 0; index < selections.size(); ++index) {
            for (const char* file : {"anomalies.jsonl", "samples.jsonl"}) {
                SCOPED_TRACE(state + "-" + std::to_string(index) + " " + file);
                const auto folder = [&](const std::string& name) {
                    return directory.path / "archive" / (name + "-" + std::to_string(index)) / file;
                };
                const std::string unpacked = contents(folder("unpacked"));
                EXPECT_FALSE(unpacked.empty());
                EXPECT_TRUE(contents(folder(state)) == unpacked);
            }
        }
    };
    addAll("unpacked");
    EXPECT_EQ(lines(directory.path / "archive" / "unpacked-0" / "samples.jsonl").size(), 900u);
    EXPECT_EQ(lines(directory.path / "archive" / "unpacked-1" / "samples.jsonl").size(), 654u);
    EXPECT_EQ(lines(directory.path / "archive" / "unpacked-0" / "anomalies.jsonl").size(), 36u);

    ASSERT_EQ(packOldestTicks(store, at(1301)), 300);
    addAll("half-packed");
    expectSameAsUnpacked("half-packed");
    while (packOldestTicks(store, at(3000)) != 0) {}
    ASSERT_EQ(countRows(database, "ticks"), 0);
    addAll("packed");
    expectSameAsUnpacked("packed");

    // What was added before packing is recognised after it.
    const std::string added = contents(directory.path / "archive" / "half-packed-0" / "samples.jsonl");
    const sentinel::storage::SQLiteReader history(database);
    for (std::size_t index = 0; index < selections.size(); ++index) {
        archive.addToProject("unpacked-" + std::to_string(index), selections[index], history);
        archive.addToProject("half-packed-" + std::to_string(index), selections[index], history);
    }
    EXPECT_TRUE(contents(directory.path / "archive" / "unpacked-0" / "samples.jsonl") == added);
    expectSameAsUnpacked("half-packed");
    expectSameAsUnpacked("packed");
}

/** What `database` answers a history query; an error answers only its kind and reason. */
[[nodiscard]] nlohmann::json askHistory(const std::filesystem::path& database, const std::string& method,
    const nlohmann::json& params, sentinel::monitoring::detail::HistoryInputs inputs = {.timeLimit = 1min}) {
    const sentinel::monitoring::HistoryQueries history(database,
        [] { return sentinel::monitoring::MonitoringState::Operating; }, 1s, std::move(inputs));
    const auto answer = history.answer(method, params);
    if (!answer) return nullptr;
    if (const auto* error = std::get_if<sentinel::monitoring::ProtocolError>(&*answer)) {
        return {{"error", error->kind}, {"reason", error->reason ? nlohmann::json(*error->reason) : nlohmann::json()}};
    }
    return std::get<nlohmann::json>(*answer);
}

/** `answer` without the fields that tell how history is kept, rather than what it says. */
[[nodiscard]] nlohmann::json withoutDetailFields(nlohmann::json answer) {
    answer.erase("detailDeleted");
    answer.erase("beingSummarized");
    return answer;
}

/** Averages may differ by rounding alone: ticks are added up in another grouping. Everything else is equal. */
void expectSameAnswer(const nlohmann::json& actual, const nlohmann::json& expected) {
    const nlohmann::json values = actual.flatten();
    const nlohmann::json expectedValues = expected.flatten();
    ASSERT_EQ(values.size(), expectedValues.size());
    for (const auto& [path, value] : expectedValues.items()) {
        ASSERT_TRUE(values.contains(path)) << path;
        if (value.is_number() && (path.ends_with("/avg") || path.ends_with("/cpuPercentOfRange"))) {
            const double average = value.get<double>();
            EXPECT_NEAR(values.at(path).get<double>(), average, std::abs(average) * 1e-13) << path;
        } else {
            EXPECT_EQ(values.at(path), value) << path;
        }
    }
}

/** The process groups of the tick of `second` for history queries, in every way the answers depend on. */
[[nodiscard]] std::vector<sentinel::telemetry::ProcessGroup> queriedGroups(int second) {
    const auto number = static_cast<std::uint64_t>(second);
    std::vector<sentinel::telemetry::ProcessGroup> groups = {
        // One group under several names and cases, whose CPU was sometimes not measured.
        {.name = std::array{L"Cursor", L"cursor.exe", L"CURSOR.EXE"}[number % 3],
            .cpuUsagePercent = second % 5 == 0 ? std::nullopt : std::optional(100.0 / (second % 13 + 7)),
            .workingSetBytes = 3'000'000 + number * 7'919 % 4'096, .privateBytes = 2'000'000 + number * 31 % 1'024,
            .processCount = 12, .measuredProcessCount = second % 5 == 0 ? 0 : 11 - number % 3},
        // Two spellings of one group beyond ASCII, often with the most private bytes: the earliest names it in
        // a ranking. Equal shares of members measured: the earliest is the lowest coverage.
        {.name = number % 2 == 0 ? L"\u00c9diteur.exe" : L"\u00e9diteur.exe", .cpuUsagePercent = 1.0 / 3,
            .workingSetBytes = 400, .privateBytes = 50 + number % 2 * (number % 3), .processCount = 2 + number % 4 * 2,
            .measuredProcessCount = 1 + number % 4},
        // Saved without a count of measured members on some ticks: coverage unknown.
        {.name = L"old.exe", .cpuUsagePercent = 2, .workingSetBytes = 300, .privateBytes = 7, .processCount = 2,
            .measuredProcessCount = second % 100 == 0 ? std::nullopt : std::optional<std::size_t>(1)},
        {.name = L"idle.exe", .cpuUsagePercent = std::nullopt, .workingSetBytes = 200, .privateBytes = 5,
            .processCount = 1, .measuredProcessCount = 0}};
    // A second row of one group on the same tick.
    if (second % 4 == 0) groups.push_back({.name = L"vmmemwsl", .cpuUsagePercent = 3, .workingSetBytes = 100,
        .privateBytes = 1, .processCount = 1, .measuredProcessCount = 1});
    if (second % 6 == 0) groups.push_back({.name = L"WSL", .cpuUsagePercent = 4, .workingSetBytes = 90,
        .privateBytes = 1, .processCount = 1, .measuredProcessCount = 1});
    // Groups of a few ticks, so some ranges cut them out of a block that holds them.
    if (second < 1010) groups.push_back({.name = L"first.exe", .workingSetBytes = 1, .processCount = 0, .measuredProcessCount = 0});
    if (second >= 1110 && second < 1115) groups.push_back({.name = L"brief.exe", .cpuUsagePercent = 99,
        .workingSetBytes = 9'000'000, .privateBytes = 1, .processCount = 1, .measuredProcessCount = 1});
    return groups;
}

/** Save ticks for history queries, one per second in `[first, last)` except for a minute without any. */
void saveQueriedTicks(sentinel::storage::SQLiteStore& store, int first, int last, std::chrono::milliseconds offset) {
    for (int second = first; second < last; ++second) {
        if (second >= 1430 && second < 1490) continue;
        const auto number = static_cast<std::uint64_t>(second);
        const auto utc = at(second) + offset;
        std::optional<sentinel::telemetry::SystemSample> sample;
        if (second % 7 != 0) {
            sample = {.cpuUsagePercent = 100.0 / (second % 11 + 3), .memoryUsedBytes = 9'000'000'000 + number * 7'919 % 4'096,
                .memoryAvailableBytes = 8'000'000'000, .utcTimestamp = utc};
        }
        std::optional<sentinel::telemetry::ProcessGroupSnapshot> processes;
        if (second % 17 != 0) processes = {.time = {.utc = utc}, .groups = queriedGroups(second)};
        store.writeTick(utc, sample, processes, {});
    }
}

/**
 * Databases in `directory` that hold the same history, by how much of it is packed. The clock went back
 * once, so "interleaved" has ticks that are not packed between packed ones, and "packed" has blocks that overlap.
 * In "owner-packed", packed as the owner does, no block spans two of the stretches that summaries cover.
 */
[[nodiscard]] std::map<std::string, std::filesystem::path> saveHistoryInEveryForm(const std::filesystem::path& directory) {
    std::map<std::string, std::filesystem::path> databases;
    for (const std::string state : {"unpacked", "half-packed", "interleaved", "packed", "owner-packed"}) {
        const auto database = databases[state] = directory / (state + ".db");
        sentinel::storage::SQLiteStore store(database);
        const auto packAll = [&store] { while (packOldestTicks(store, at(10'000)) != 0) {} };
        saveQueriedTicks(store, 1000, 1900, 0ms);
        if (state == "interleaved" || state == "packed") packAll();
        saveQueriedTicks(store, 1150, 1400, 500ms);
        if (state == "packed") packAll();
        if (state == "half-packed") EXPECT_GT(packOldestTicks(store, at(1301)), 300);
        if (state == "owner-packed") {
            sentinel::storage::HistoryMaintainer maintainer(store);
            stepUntilDone(maintainer, at(10'000));
        }
        EXPECT_EQ(countRows(database, "ticks") == 0, state.ends_with("packed") && state != "unpacked" && state != "half-packed");
    }
    EXPECT_GT(countRows(databases["packed"], "tick_blocks a JOIN tick_blocks b ON a.id<b.id "
        "AND abs(a.first_utc_ms-b.first_utc_ms)<300000"), 0);
    return databases;
}

/** Ask every form of one history `questions`, a method with its parameters each, and expect equal answers. */
void expectSameAnswersInEveryForm(const std::map<std::string, std::filesystem::path>& databases,
    const std::vector<std::pair<std::string, nlohmann::json>>& questions) {
    for (const auto& [method, params] : questions) {
        const nlohmann::json expected = withoutDetailFields(askHistory(databases.at("unpacked"), method, params));
        ASSERT_FALSE(expected.contains("error")) << method << params;
        for (const auto& [state, database] : databases) {
            SCOPED_TRACE(state + " " + method + " " + params.dump());
            expectSameAnswer(withoutDetailFields(askHistory(database, method, params)), expected);
        }
    }
}

/** Everything; both ends and some buckets cutting through blocks; inside one block; no ticks; an empty range. */
const std::vector<nlohmann::json> QUERIED_RANGES = {{{"from", 0}, {"to", 2'000'000}},
    {{"from", 1'123'450}, {"to", 1'777'001}}, {{"from", 1'200'000}, {"to", 1'201'000}},
    {{"from", 1'435'000}, {"to", 1'480'000}}, {{"from", 1'200'000}, {"to", 1'200'000}}};

TEST(PackedHistory, SystemSeriesAnswersTheSameHoweverMuchIsPacked) {
    TemporaryDirectory directory;
    const auto databases = saveHistoryInEveryForm(directory.path);
    std::vector<std::pair<std::string, nlohmann::json>> questions;
    for (nlohmann::json params : QUERIED_RANGES) {
        for (const int bucket : {7'000, 170'000, 5'000'000}) {
            params["bucket"] = bucket;
            questions.emplace_back("systemSeries", params);
        }
    }
    expectSameAnswersInEveryForm(databases, questions);

    const nlohmann::json everything = askHistory(databases.at("packed"), "systemSeries",
        {{"from", 1'000'000}, {"to", 1'900'000}, {"bucket", 30'000}}).at("buckets");
    // 30 seconds with a tick every half second, then 30 seconds of the minute without ticks.
    EXPECT_EQ(everything.at(6).at("tickCount"), 60);
    EXPECT_EQ(everything.at(6).at("cpuUsagePercent").at("max"), 100.0 / 3);
    EXPECT_EQ(everything.at(15).at("tickCount"), 0);
    EXPECT_TRUE(everything.at(15).at("cpuUsagePercent").is_null());
}

TEST(PackedHistory, ProcessGroupSeriesAnswersTheSameHoweverMuchIsPacked) {
    TemporaryDirectory directory;
    const auto databases = saveHistoryInEveryForm(directory.path);
    std::vector<std::pair<std::string, nlohmann::json>> questions;
    for (nlohmann::json params : QUERIED_RANGES) {
        for (const int bucket : {7'000, 170'000, 5'000'000}) {
            params["bucket"] = bucket;
            params["groups"] = {"cursor", "vmmem.exe", "\xC3\x89" "DITEUR.exe", "OLD.exe", "idle.exe", "first.exe"};
            questions.emplace_back("processGroupSeries", params);
            params["groups"] = {"Cursor.exe", "never.exe", "brief.exe"};
            questions.emplace_back("processGroupSeries", params);
        }
    }
    expectSameAnswersInEveryForm(databases, questions);

    // From a range that starts just after its last tick, in the same block.
    const nlohmann::json answer = askHistory(databases.at("packed"), "processGroupSeries",
        {{"from", 1'115'000}, {"to", 1'125'000}, {"bucket", 5'000}, {"groups", {"brief.exe", "CURSOR"}}});
    EXPECT_EQ(answer.at("unsavedGroups"), nlohmann::json({"brief.exe"}));
    EXPECT_EQ(answer.at("savedGroupNames"), nlohmann::json({"Cursor", "idle.exe", "old.exe", "\xC3\xA9" "diteur.exe", "WSL"}));
    const nlohmann::json& cursor = answer.at("groups").at(1);
    EXPECT_EQ(cursor.at("name"), "Cursor");
    // Seconds 1115 to 1119: no CPU at 1115, and the fewest measured at 1115 too.
    EXPECT_EQ(cursor.at("buckets").at(0).at("tickCount"), 5);
    EXPECT_EQ(cursor.at("buckets").at(0).at("cpuUsagePercent").at("max"), 100.0 / 7);
    EXPECT_EQ(cursor.at("buckets").at(0).at("lowestCoverage"), nlohmann::json({{"measuredProcessCount", 0}, {"processCount", 12}}));
}

TEST(PackedHistory, TopProcessGroupsAnswersTheSameHoweverMuchIsPacked) {
    TemporaryDirectory directory;
    const auto databases = saveHistoryInEveryForm(directory.path);
    std::vector<std::pair<std::string, nlohmann::json>> questions;
    for (nlohmann::json params : QUERIED_RANGES) {
        for (const char* metric : {"Cpu", "CpuTime", "Memory"}) {
            for (const int limit : {2, 100}) {
                params["metric"] = metric;
                params["limit"] = limit;
                questions.emplace_back("topProcessGroups", params);
            }
        }
    }
    // Short ranges where equal ticks compete to name a group, some starting with a tick from after the clock went back.
    for (int from = 1'100'500; from < 1'500'000; from += 23'000) {
        questions.emplace_back("topProcessGroups",
            nlohmann::json{{"from", from}, {"to", from + 2'000}, {"metric", "Memory"}, {"limit", 100}});
    }
    expectSameAnswersInEveryForm(databases, questions);

    const auto rank = [&](int from, int to) {
        const nlohmann::json answer = askHistory(databases.at("packed"), "topProcessGroups",
            {{"from", from}, {"to", to}, {"metric", "Cpu"}, {"limit", 2}});
        std::vector<std::string> names;
        for (const auto& group : answer.at("groups")) names.push_back(group.at("name"));
        return names;
    };
    EXPECT_EQ(rank(1'110'000, 1'115'000), (std::vector<std::string>{"brief.exe", "Cursor"}));
    EXPECT_EQ(rank(1'115'000, 1'120'000), (std::vector<std::string>{"Cursor", "WSL"}));
}

/** Each query that reads ticks, over `[from, to)` seconds. */
[[nodiscard]] std::vector<std::pair<std::string, nlohmann::json>> askEverythingOf(int from, int to) {
    const nlohmann::json range = {{"from", from * 1'000}, {"to", to * 1'000}};
    const auto with = [&range](nlohmann::json params) {
        params.update(range);
        return params;
    };
    return {{"systemSeries", with({{"bucket", 1'000'000'000}})},
        {"processGroupSeries", with({{"bucket", 1'000'000'000}, {"groups", {"Cursor"}}})},
        {"topProcessGroups", with({{"metric", "Cpu"}, {"limit", 1}})}};
}

/** How many ticks an answer to one of `askEverythingOf` counted: of the system, or of its only group. */
[[nodiscard]] nlohmann::json countedTicks(const std::string& method, const nlohmann::json& answer) {
    if (answer.contains("error")) return answer;
    if (method == "systemSeries") return answer.at("buckets").at(0).at("tickCount");
    const nlohmann::json& group = answer.at("groups").at(0);
    return method == "topProcessGroups" ? group.at("tickCount") : group.at("buckets").at(0).at("tickCount");
}

/** Save 3 ticks with system data and Cursor in every 5 minutes, `runs` times. */
void saveSparseTicks(sentinel::storage::SQLiteStore& store, int runs) {
    for (int run = 0; run < runs; ++run) {
        for (int tick = 0; tick < 3; ++tick) {
            store.writeTick(at(run * 300 + tick), system(1), sentinel::telemetry::ProcessGroupSnapshot{.time = {.utc = at(1)},
                .groups = {{.name = L"Cursor", .cpuUsagePercent = 1, .processCount = 1, .measuredProcessCount = 1}}}, {});
        }
    }
}

TEST(PackedHistory, QueriesGiveUpAtTheirTimeLimitWhileUnpacking) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveSparseTicks(store, 200);
    while (packOldestTicks(store, at(1'000'000)) != 0) {}
    // The query clock advances by 25 ms each time the query looks at it, so 80 looks reach the limit.
    std::int64_t readings = 0;
    const auto ask = [&](const std::string& method, const nlohmann::json& params) {
        readings = 0;
        return askHistory(database, method, params, {.steadyNow = [&] {
            return std::chrono::steady_clock::time_point{25ms * readings++};
        }});
    };
    for (const auto& [method, params] : askEverythingOf(0, 3'000)) {
        EXPECT_EQ(countedTicks(method, ask(method, params)), 30) << method;
    }
    for (const auto& [method, params] : askEverythingOf(0, 60'000)) {
        EXPECT_EQ(ask(method, params), nlohmann::json({{"error", "Unavailable"}, {"reason", "Timeout"}})) << method;
        // It gave up at the limit rather than unpacking everything first.
        EXPECT_LT(readings * 25ms, 2'200ms) << method;
    }

    // Reading ticks stops too.
    bool shouldStop = false;
    const sentinel::storage::SQLiteReader reader(database, [&shouldStop] { return shouldStop; });
    EXPECT_EQ(reader.readTicks(at(0), at(300)).size(), 3u);
    shouldStop = true;
    EXPECT_THROW(static_cast<void>(reader.readTicks(at(0), at(300))), sentinel::storage::SQLiteError);
}

TEST(PackedHistory, QueriesThatNeedADamagedBlockAreUnavailableAsUnreadable) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveSparseTicks(store, 4);
    for (int block = 0; block < 3; ++block) ASSERT_EQ(packOldestTicks(store, at(1'000)), 3);
    executeSql(database, "CREATE TABLE intact AS SELECT * FROM tick_blocks");
    const nlohmann::json unreadable{{"error", "Unavailable"}, {"reason", "Unreadable"}};
    const auto expectFromEachQuery = [&](int from, int to, const nlohmann::json& expected) {
        for (const auto& [method, params] : askEverythingOf(from, to)) {
            EXPECT_EQ(countedTicks(method, askHistory(database, method, params)), expected) << method << params;
        }
    };
    expectFromEachQuery(0, 2'000, 12);
    for (const std::string damage : {"data=x''", "data=substr(data,1,length(data)-1)", "data=zeroblob(length(data))",
            "data=CAST(substr(data,1,length(data)-1)||x'5A' AS BLOB)", "data=5"}) {
        SCOPED_TRACE(damage);
        executeSql(database, ("UPDATE tick_blocks SET " + damage + " WHERE id=2").c_str());
        // Alone, between intact blocks and ticks that are not packed, and cut through.
        expectFromEachQuery(300, 600, unreadable);
        expectFromEachQuery(0, 2'000, unreadable);
        expectFromEachQuery(301, 302, unreadable);
        expectFromEachQuery(0, 300, 3);
        expectFromEachQuery(600, 2'000, 6);
        executeSql(database, "DELETE FROM tick_blocks; INSERT INTO tick_blocks SELECT * FROM intact");
    }
    // A damaged description leaves unknown which range the block belongs to.
    executeSql(database, "UPDATE tick_blocks SET first_utc_ms=first_utc_ms+5000000 WHERE id=2");
    expectFromEachQuery(300, 600, unreadable);
    expectFromEachQuery(900, 2'000, unreadable);
}

TEST(PackedHistory, QueriesCountEachTickOnceWhileTicksArePacked) {
    constexpr int runs = 400;
    for (const auto& [method, params] : askEverythingOf(0, 1'000'000)) {
        SCOPED_TRACE(method);
        TemporaryDirectory directory;
        const auto database = directory.path / "sentinel.db";
        sentinel::storage::SQLiteStore store(database);
        saveSparseTicks(store, runs);
        for (int run = 0; run < runs / 2; ++run) ASSERT_EQ(packOldestTicks(store, at(1'000'000)), 3);
        // The query looks at its clock while it reads, each time here to find that more ticks were packed meanwhile.
        int packedMeanwhile = 0;
        const nlohmann::json answer = askHistory(database, method, params, {.steadyNow = [&] {
            if (packOldestTicks(store, at(1'000'000)) != 0) ++packedMeanwhile;
            return std::chrono::steady_clock::time_point{};
        }});
        EXPECT_EQ(countedTicks(method, answer), 3 * runs);
        EXPECT_GT(packedMeanwhile, 10);
    }
}

namespace {

/** Make the ticks in every block of `database` unreadable, so that only its summaries can answer for them. */
void damageEveryBlock(const std::filesystem::path& database) { executeSql(database, "UPDATE tick_blocks SET data=x''"); }

constexpr std::int64_t HOUR = 3'600'000;

/**
 * Questions over more than 24 hours that the history of `saveHistoryInEveryForm` lies in, whose buckets, if any,
 * line up with the 5-minute stretches that history summaries cover.
 */
[[nodiscard]] std::vector<std::pair<std::string, nlohmann::json>> askOverLongRange(std::int64_t from, std::int64_t to) {
    std::vector<std::pair<std::string, nlohmann::json>> questions;
    for (const std::int64_t bucket : {std::int64_t{300'000}, 100 * HOUR}) {
        nlohmann::json params{{"from", from}, {"to", to}, {"bucket", bucket}};
        questions.emplace_back("systemSeries", params);
        params["groups"] = {"cursor", "vmmem.exe", "\xC3\x89" "DITEUR.exe", "OLD.exe", "idle.exe", "first.exe"};
        questions.emplace_back("processGroupSeries", params);
        params["groups"] = {"Cursor.exe", "never.exe", "brief.exe"};
        questions.emplace_back("processGroupSeries", params);
    }
    for (const char* metric : {"Cpu", "CpuTime", "Memory"}) {
        for (const int limit : {2, 100}) {
            questions.emplace_back("topProcessGroups",
                nlohmann::json{{"from", from}, {"to", to}, {"metric", metric}, {"limit", limit}});
        }
    }
    return questions;
}

}  // namespace

TEST(HistorySummaries, AnswerALongRangeAsItsTicksDo) {
    TemporaryDirectory directory;
    const auto databases = saveHistoryInEveryForm(directory.path);
    const auto questions = askOverLongRange(0, 25 * HOUR);
    expectSameAnswersInEveryForm(databases, questions);

    std::vector<nlohmann::json> expected;
    for (const auto& [method, params] : questions) expected.push_back(askHistory(databases.at("unpacked"), method, params));
    for (const char* state : {"interleaved", "packed", "owner-packed"}) {
        damageEveryBlock(databases.at(state));
        for (std::size_t index = 0; index < questions.size(); ++index) {
            const auto& [method, params] = questions[index];
            SCOPED_TRACE(std::string(state) + " " + method + " " + params.dump());
            expectSameAnswer(askHistory(databases.at(state), method, params), expected[index]);
        }
    }
}

TEST(HistorySummaries, TicksAnswerForTheEndsOfALongRangeThatCutThroughAStretch) {
    TemporaryDirectory directory;
    const auto databases = saveHistoryInEveryForm(directory.path);
    for (const auto& [from, to] : std::vector<std::pair<std::int64_t, std::int64_t>>{{1'123'450, 1'123'450 + 25 * HOUR},
            {1'200'000, 1'200'000 + 25 * HOUR}, {-25 * HOUR, 1'777'001}, {-25 * HOUR, 1'500'000}, {-25 * HOUR, 1'350'000}}) {
        expectSameAnswersInEveryForm(databases, askOverLongRange(from, to));
    }
}

TEST(HistorySummaries, TicksAnswerForADayOrLessAndForBucketsThatDoNotLineUpWithFiveMinutes) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveSparseTicks(store, 4);
    while (packOldestTicks(store, at(1'000'000)) != 0) {}
    damageEveryBlock(database);
    const nlohmann::json unreadable{{"error", "Unavailable"}, {"reason", "Unreadable"}};
    for (const auto& [method, params] : askEverythingOf(0, 86'400)) EXPECT_EQ(askHistory(database, method, params), unreadable);
    for (const auto& [method, params] : askEverythingOf(0, 86'401)) {
        EXPECT_EQ(countedTicks(method, askHistory(database, method, params)), 12);
        if (method == "topProcessGroups") continue;
        nlohmann::json misaligned = params;
        misaligned["bucket"] = 400'000;
        EXPECT_EQ(askHistory(database, method, misaligned), unreadable);
        misaligned["bucket"] = 600'000;
        EXPECT_EQ(countedTicks(method, askHistory(database, method, misaligned)), 6);
        misaligned["from"] = -60'000;
        EXPECT_EQ(askHistory(database, method, misaligned), unreadable);
    }
}

TEST(HistorySummaries, TicksAnswerWhereNoSummaryOfThemCanBeRead) {
    TemporaryDirectory directory;
    const auto databases = saveHistoryInEveryForm(directory.path);
    const auto database = databases.at("packed");
    executeSql(database, "CREATE TABLE intact AS SELECT * FROM history_summaries");
    const nlohmann::json range{{"from", 0}, {"to", 25 * HOUR}};
    const auto with = [&range](nlohmann::json params) { params.update(range); return params; };
    const std::vector<std::pair<std::string, nlohmann::json>> questions{{"systemSeries", with({{"bucket", 300'000}})},
        {"processGroupSeries", with({{"bucket", 300'000}, {"groups", {"Cursor", "WSL"}}})},
        {"topProcessGroups", with({{"metric", "CpuTime"}, {"limit", 100}})}};
    for (const std::string change : {
            "DELETE FROM history_summaries",
            // One of the two that a block over two stretches has.
            "DELETE FROM history_summaries WHERE stretch_utc_ms=1200000",
            // Left behind by an older version, which deleted their block, whose id then went to another.
            "UPDATE history_summaries SET block_checksum=block_checksum+1",
            "UPDATE history_summaries SET data=x''", "UPDATE history_summaries SET data=zeroblob(length(data))",
            "UPDATE history_summaries SET stretch_utc_ms=stretch_utc_ms+300000", "UPDATE history_summaries SET tick_count=tick_count+1",
            "UPDATE history_summaries SET format_version=99"}) {
        SCOPED_TRACE(change);
        executeSql(database, change.c_str());
        expectSameAnswersInEveryForm({{"unpacked", databases.at("unpacked")}, {"packed", database}}, questions);
        executeSql(database, "DELETE FROM history_summaries; INSERT INTO history_summaries SELECT * FROM intact");
    }
}

TEST(HistorySummaries, TicksAnswerForHistoryPackedBeforeThereWereSummariesAndWhatIsPackedNextHasThem) {
    TemporaryDirectory directory;
    const auto databases = saveHistoryInEveryForm(directory.path);
    const auto database = databases.at("packed");
    executeSql(database, "DROP TABLE history_summaries");
    const auto questions = askOverLongRange(0, 25 * HOUR);
    expectSameAnswersInEveryForm(databases, questions);
    for (const auto& [state, path] : databases) {
        sentinel::storage::SQLiteStore store(path);
        store.pruneBefore(at(1333));
        saveQueriedTicks(store, 2000, 2400, 0ms);
        if (state == "packed") while (packOldestTicks(store, at(10'000)) != 0) {}
    }
    EXPECT_GT(countRows(database, "history_summaries WHERE stretch_utc_ms>=1800000"), 1);
    expectSameAnswersInEveryForm(databases, questions);
}

TEST(HistorySummaries, DeletingTicksLeavesSummariesOfExactlyThoseKept) {
    TemporaryDirectory directory;
    const auto databases = saveHistoryInEveryForm(directory.path);
    for (const auto& [state, database] : databases) {
        sentinel::storage::SQLiteStore store(database);
        store.pruneBefore(at(1333));
    }
    const auto questions = askOverLongRange(0, 25 * HOUR);
    expectSameAnswersInEveryForm(databases, questions);
    for (const char* state : {"packed", "owner-packed"}) {
        const auto database = databases.at(state);
        EXPECT_EQ(countRows(database, "history_summaries WHERE block_id NOT IN (SELECT id FROM tick_blocks)"), 0);
        // What is left of a block that was cut has a summary again.
        damageEveryBlock(database);
        EXPECT_FALSE(askHistory(database, questions.front().first, questions.front().second).contains("error"));
    }
}

TEST(HistorySummaries, AnswerAsTicksDoForHistoriesMadeUpAtRandom) {
    const std::array names{L"Cursor", L"CURSOR.EXE", L"vmmem", L"WSL", L"\u00c9diteur.exe", L"\u00e9diteur.exe", L"a.exe"};
    std::int64_t summaries = 0;
    for (unsigned seed = 1; seed <= 16; ++seed) {
        SCOPED_TRACE("seed " + std::to_string(seed));
        std::mt19937 random(seed);
        // The library's distributions may differ from one version of it to the next.
        const auto pick = [&random](std::int64_t low, std::int64_t high) { return low + static_cast<std::int64_t>(random() % (high - low + 1)); };
        TemporaryDirectory directory;
        const std::map<std::string, std::filesystem::path> databases{{"unpacked", directory.path / "unpacked.db"},
            {"packed", directory.path / "packed.db"}};
        sentinel::storage::SQLiteStore unpacked(databases.at("unpacked"));
        sentinel::storage::SQLiteStore packed(databases.at("packed"));
        std::int64_t utc = pick(1'000'000, 1'400'000);
        for (int phase = 0; phase < 3; ++phase) {
            for (std::int64_t left = pick(20, 80); left > 0; --left) {
                const std::int64_t step = pick(0, 99);
                // Mostly on by seconds; else the same time again, just before or at the next stretch, or back.
                if (step < 85) utc += pick(1000, 25'000);
                else if (step < 95) utc += pick(0, 1) * ((utc / 300'000 + 1) * 300'000 - utc - pick(0, 1));
                else utc = std::max<std::int64_t>(0, utc - pick(0, 900'000));
                std::optional<sentinel::telemetry::SystemSample> sample;
                if (pick(0, 9) != 0) sample = {.cpuUsagePercent = static_cast<double>(pick(0, 100'000)) / 1009,
                    .memoryUsedBytes = static_cast<std::uint64_t>(pick(1, 1'000'000'000)), .utcTimestamp = atMilliseconds(utc)};
                sentinel::telemetry::ProcessGroupSnapshot processes{.time = {.utc = atMilliseconds(utc)}};
                for (const wchar_t* name : names) {
                    if (pick(0, 1) == 0) continue;
                    // Few different values, so that equal ticks often decide an answer.
                    const auto members = static_cast<std::size_t>(pick(0, 3));
                    processes.groups.push_back({.name = name,
                        .cpuUsagePercent = pick(0, 3) == 0 ? std::nullopt : std::optional(static_cast<double>(pick(0, 9000)) / 97),
                        .workingSetBytes = static_cast<std::uint64_t>(pick(0, 1'000'000)),
                        .privateBytes = static_cast<std::uint64_t>(pick(0, 3)), .processCount = members,
                        .measuredProcessCount = pick(0, 100) == 0 ? std::nullopt
                            : std::optional(static_cast<std::size_t>(pick(0, static_cast<std::int64_t>(members))))});
                }
                for (auto* store : {&unpacked, &packed}) store->writeTick(atMilliseconds(utc), sample, processes, {});
            }
            const auto before = atMilliseconds(utc + pick(-300'000, 900'000));
            while (const auto run = packed.findPackableTicks(before, std::chrono::milliseconds(pick(20'000, 300'000)))) {
                ASSERT_GT(packed.packTicks(*run).value_or(0), 0);
            }
        }
        if (pick(0, 2) == 0) executeSql(databases.at("packed"), "DELETE FROM history_summaries WHERE id%4=1");
        const auto cutoff = atMilliseconds(pick(700'000, 1'500'000));
        for (auto* store : {&unpacked, &packed}) store->pruneBefore(cutoff);
        summaries += countRows(databases.at("packed"), "history_summaries");

        const std::int64_t from = pick(0, 6) * 300'000;
        nlohmann::json series{{"from", from}, {"to", from + 25 * HOUR + pick(0, 300'000)}, {"bucket", 300'000 * pick(3, 12)}};
        std::vector<std::pair<std::string, nlohmann::json>> questions{{"systemSeries", series}};
        series["groups"] = {"cursor", "wsl", "\xC3\x89" "diteur.exe", "a.exe", "never.exe"};
        questions.emplace_back("processGroupSeries", series);
        // Its end cuts through the history, maybe through a stretch.
        const std::int64_t to = utc - pick(0, 1'500'000);
        questions.emplace_back("topProcessGroups",
            nlohmann::json{{"from", to - 25 * HOUR}, {"to", to}, {"metric", "CpuTime"}, {"limit", 100}});
        expectSameAnswersInEveryForm(databases, questions);
    }
    EXPECT_GT(summaries, 50);
}

TEST(HistorySummaries, ASummaryWithDataAfterItsLastColumnIsRefused) {
    namespace storage = sentinel::storage;
    const storage::HistorySummary summary{.stretchUtcMilliseconds = 1'200'000, .system = {.tickCount = 3}};
    /** `summary` as saved, with `extra` after its data and a checksum that matches. */
    const auto encodeWith = [&summary](const std::vector<std::byte>& extra) {
        storage::EncodedSummary encoded = storage::encodeSummary(summary);
        std::vector<std::byte> bytes = storage::decompress(encoded.data);
        bytes.insert(bytes.end(), extra.begin(), extra.end());
        encoded.data = storage::compress(bytes);
        storage::Checksum checksum;
        for (const std::int64_t value : {encoded.stretchUtcMilliseconds, encoded.tickCount, encoded.formatVersion,
                storage::checksumOf(std::span<const std::byte>(encoded.data))}) checksum.add(value);
        encoded.checksum = checksum.value();
        return encoded;
    };
    EXPECT_EQ(storage::decodeSummary(encodeWith({}), storage::SummaryExtent::ProcessGroups).system.tickCount, 3);
    EXPECT_THROW(static_cast<void>(storage::decodeSummary(encodeWith({std::byte{0}}), storage::SummaryExtent::ProcessGroups)),
        storage::SQLiteError);
}

TEST(HistorySummaries, TicksAnswerForTheRestOfABlockThatCannotBeSummarized) {
    TemporaryDirectory directory;
    auto databases = saveHistoryInEveryForm(directory.path);
    databases.erase("half-packed");
    databases.erase("interleaved");
    const auto questions = askOverLongRange(0, 25 * HOUR);
    int cutoff = 1100;
    for (const std::string failure : {"BEFORE DELETE ON history_summaries BEGIN SELECT RAISE(ABORT,'injected'); END",
            "BEFORE INSERT ON history_summaries BEGIN SELECT RAISE(ABORT,'injected'); END",
            "AFTER INSERT ON history_summaries BEGIN SELECT RAISE(ABORT,'injected'); END"}) {
        SCOPED_TRACE(failure);
        // Cuts a block again each time.
        cutoff += 20;
        for (const auto& [state, database] : databases) {
            SCOPED_TRACE(state);
            sentinel::storage::SQLiteStore store(database);
            const bool hasBlocks = state != "unpacked";
            if (hasBlocks) executeSql(database, ("CREATE TRIGGER failure " + failure).c_str());
            EXPECT_NO_THROW(store.pruneBefore(at(cutoff)));
            const auto reported = store.takeSummaryFailure();
            ASSERT_EQ(reported.has_value(), hasBlocks);
            if (reported) {
                EXPECT_NE(reported->error.find("injected"), std::string::npos) << reported->error;
                EXPECT_EQ(reported->code, SQLITE_CONSTRAINT);
                executeSql(database, "DROP TRIGGER failure");
            }
            EXPECT_FALSE(store.takeSummaryFailure());
        }
        expectSameAnswersInEveryForm(databases, questions);
    }
    // One that ends the whole transaction is a failure to delete.
    const auto database = databases.at("packed");
    const nlohmann::json saved = allTicks(database);
    sentinel::storage::SQLiteStore store(database);
    executeSql(database, "CREATE TRIGGER failure BEFORE INSERT ON history_summaries BEGIN SELECT RAISE(ROLLBACK,'injected'); END");
    EXPECT_THROW(store.pruneBefore(at(cutoff + 20)), sentinel::storage::SQLiteError);
    EXPECT_FALSE(store.takeSummaryFailure());
    EXPECT_EQ(allTicks(database), saved);
}

TEST(HistorySummaries, QueriesGiveUpAtTheirTimeLimitWhileAddingThemUp) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveSparseTicks(store, 300);
    while (packOldestTicks(store, at(1'000'000)) != 0) {}
    for (const auto& [method, params] : askEverythingOf(0, 90'000)) {
        std::int64_t readings = 0;
        // As when each look at the clock came 25 ms after the one before.
        EXPECT_EQ(askHistory(database, method, params, {.steadyNow = [&] {
            return std::chrono::steady_clock::time_point{25ms * readings++};
        }}), nlohmann::json({{"error", "Unavailable"}, {"reason", "Timeout"}})) << method;
        EXPECT_LT(readings * 25ms, 2'200ms) << method;
    }
}

TEST(HistorySummaries, TheEarliestOfEqualTicksDecidesAlsoWhenTheClockMovedBackwardsAfterALaterOneWasPacked) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    // One group beyond ASCII, with equal private bytes and an equal share of members measured.
    const auto save = [&store](int second, const wchar_t* name, std::size_t members) {
        store.writeTick(at(second), std::nullopt, sentinel::telemetry::ProcessGroupSnapshot{.time = {.utc = at(second)},
            .groups = {{.name = name, .workingSetBytes = members, .privateBytes = 7, .processCount = members,
                .measuredProcessCount = members / 2}}}, {});
    };
    // So the block that holds them starts before the tick that is saved after the clock moved.
    save(1000, L"other.exe", 1);
    save(1190, L"\u00e9diteur.exe", 4);
    save(1191, L"\u00c9DITEUR.exe", 8);
    const auto expectTheEarliest = [&](const std::string& name, int members) {
        const nlohmann::json range{{"from", 0}, {"to", 25 * HOUR}};
        nlohmann::json ranking = range;
        ranking.update({{"metric", "Memory"}, {"limit", 1}});
        const nlohmann::json group = askHistory(database, "topProcessGroups", ranking).at("groups").at(0);
        EXPECT_EQ(group.at("name"), name);
        EXPECT_EQ(group.at("lowestCoverage").at("processCount"), members);
        nlohmann::json series = range;
        series.update({{"bucket", 100 * HOUR}, {"groups", {"\xC3\x89" "diteur.exe", "never.exe"}}});
        const nlohmann::json answer = askHistory(database, "processGroupSeries", series);
        EXPECT_EQ(answer.at("savedGroupNames"), nlohmann::json({name, "other.exe"}));
        EXPECT_EQ(answer.at("groups").at(0).at("buckets").at(0).at("lowestCoverage").at("processCount"), members);
    };
    while (packOldestTicks(store, at(10'000)) != 0) {}
    expectTheEarliest("\xC3\xA9" "diteur.exe", 4);
    save(1100, L"\u00c9diteur.exe", 2);
    expectTheEarliest("\xC3\x89" "diteur.exe", 2);
    while (packOldestTicks(store, at(10'000)) != 0) {}
    ASSERT_EQ(countRows(database, "ticks"), 0);
    expectTheEarliest("\xC3\x89" "diteur.exe", 2);
}

TEST(HistorySummaries, TicksWithPerProcessRowsCountBesideSummaries) {
    TemporaryDirectory directory;
    std::map<std::string, std::filesystem::path> databases;
    for (const std::string state : {"unpacked", "packed"}) {
        const auto database = databases[state] = directory.path / (state + ".db");
        sentinel::storage::SQLiteStore store(database);
        saveQueriedTicks(store, 1000, 1400, 0ms);
        // As an old version saved them, in the middle of ticks that can be packed.
        executeSql(database, "CREATE TABLE process_samples (tick_id INTEGER NOT NULL REFERENCES ticks(id) ON DELETE CASCADE,"
            "pid INTEGER NOT NULL, creation_time INTEGER NOT NULL, image_name TEXT NOT NULL,"
            "cpu_percent REAL, working_set_bytes INTEGER NOT NULL, private_bytes INTEGER NOT NULL);"
            "INSERT INTO process_samples SELECT id,4812,100,'Cursor.exe',20,1000,500 FROM ticks WHERE id BETWEEN 100 AND 250");
        if (state == "packed") while (packOldestTicks(store, at(10'000)) != 0) {}
        EXPECT_EQ(countRows(database, "ticks"), state == "packed" ? 151 : 400);
    }
    expectSameAnswersInEveryForm(databases, askOverLongRange(0, 25 * HOUR));
}

TEST(HistorySummaries, TheOwnerSavesOnePerFiveMinutesWhateverTheSecondItsTicksBeganAt) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    saveVariedTicks(store, 1000, 2410);
    stepUntilDone(maintainer, at(1'000'000));
    ASSERT_EQ(countRows(database, "ticks"), 0);
    // From second 1000 to 1200, then whole stretches, then from 2400 to 2410.
    EXPECT_EQ(countRows(database, "history_summaries"), 6);
    EXPECT_EQ(countRows(database, "history_summaries WHERE tick_count=300 AND stretch_utc_ms IN (1200000,1500000,1800000,2100000)"), 4);
}

namespace {

/** When the oldest tick still saved was saved. */
[[nodiscard]] std::int64_t findOldestTick(const std::filesystem::path& database) {
    return sentinel::storage::SQLiteReader(database).readTicks(at(0), at(1'000'000), INT64_MIN, 0, 1).at(0).utcMilliseconds;
}

/** Have the size limit delete the oldest ticks of `database` until none before `second` is left. */
void deleteForSpaceUntil(const std::filesystem::path& database, int second) {
    // Larger than the smallest cap there can be, whatever little the ticks take.
    executeSql(database, "CREATE TABLE IF NOT EXISTS ballast AS SELECT zeroblob(200000) data");
    while (findOldestTick(database) < second * 1000) {
        const std::int64_t oldest = findOldestTick(database);
        { const sentinel::storage::SQLiteStore trimmed(database); }
        sentinel::storage::SQLiteStore store(database, checkpointedSize(database) - 4096);
        shrinkToCap(store);
        ASSERT_FALSE(store.takeSummaryFailure());
        ASSERT_GT(findOldestTick(database), oldest);
    }
}

}  // namespace

TEST(KeptHistory, LongRangesAnswerTheSameAfterTheSizeLimitDeletedTicksAndSayWhereDetailIsGone) {
    TemporaryDirectory directory;
    const auto databases = saveHistoryInEveryForm(directory.path);
    const auto reference = directory.path / "reference.db";
    std::filesystem::copy_file(databases.at("unpacked"), reference);
    const auto questions = askOverLongRange(0, 25 * HOUR);
    for (const auto& [state, database] : databases) {
        SCOPED_TRACE(state);
        // Through what is the first block or the first rows, and into the last one.
        for (const int second : {1100, 1600}) {
            deleteForSpaceUntil(database, second);
            for (const auto& [method, params] : questions) {
                SCOPED_TRACE(std::to_string(second) + " " + method + " " + params.dump());
                const nlohmann::json answer = askHistory(database, method, params);
                expectSameAnswer(withoutDetailFields(answer), withoutDetailFields(askHistory(reference, method, params)));
                // Nothing was recorded before second 1000, which is inside a stretch.
                ASSERT_EQ(answer.value("detailDeleted", nlohmann::json::array()).size(), 1u);
                EXPECT_EQ(answer["detailDeleted"][0].at("startUtcMs"), 1'000'000);
                const std::int64_t end = answer["detailDeleted"][0].at("endUtcMs");
                // Just after the last tick deleted, which is at most a second before the oldest one left.
                EXPECT_LE(end, findOldestTick(database));
                EXPECT_GE(end, findOldestTick(database) - 1000);
                EXPECT_EQ(askHistory(reference, method, params).value("detailDeleted", nlohmann::json()), nlohmann::json::array());
            }
        }
        EXPECT_EQ(countRows(database, "tick_process_groups WHERE tick_id NOT IN (SELECT id FROM ticks)"), 0);
    }
}

TEST(KeptHistory, GapsAndAnomaliesOutliveTicksDeletedForSpaceAndRecordedSinceStays) {
    for (const bool isPacked : {false, true}) {
        SCOPED_TRACE(isPacked);
        TemporaryDirectory directory;
        const auto database = directory.path / "sentinel.db";
        nlohmann::json saved;
        {
            sentinel::storage::SQLiteStore store(database);
            store.recordOwnerStart(at(900));
            saveVariedTicks(store, 1000, 1700);
            store.writeTick(at(1750), system(1750), selectedProcessGroups(1750), {attributedEvent(1750, 1740)},
                sentinel::storage::MonitoringGap{at(1699), at(1750), sentinel::storage::GapCause::Recovery});
            saveVariedTicks(store, 1800, 2200);
            if (isPacked) packEverything(store, database);
            saved = allHistory(database);
        }
        deleteForSpaceUntil(database, 1800);
        EXPECT_EQ(allAnomalies(database, 1'000'000), saved.at("anomalies"));
        EXPECT_EQ(allGaps(database), saved.at("gaps"));

        // Retention deletes them by their own age, and what was captured with them.
        sentinel::storage::SQLiteStore store(database);
        store.pruneBefore(at(1740));
        EXPECT_EQ(sentinel::storage::SQLiteReader(database).gapsRecordedSince(), at(1740));
        const nlohmann::json left = allAnomalies(database, 1'000'000);
        ASSERT_FALSE(left.empty());
        for (const auto& anomaly : left) EXPECT_GE(anomaly.at("observed"), 1'740'000);
        store.pruneBefore(at(10'000));
        for (const char* table : {"ticks", "tick_blocks", "history_summaries", "monitoring_gaps", "anomalies",
                "anomaly_process_context", "anomaly_process_groups", "tick_process_groups", "packed_anomaly_ticks"}) {
            EXPECT_EQ(countRows(database, table), 0) << table;
        }
        EXPECT_EQ(sentinel::storage::SQLiteReader(database).gapsRecordedSince(), at(10'000));
    }
}

namespace {

/** A database in `directory` as a version without history summaries left it, 300 ticks to a block. */
[[nodiscard]] std::filesystem::path savePackedWithoutSummaries(const std::filesystem::path& directory, int last = 2500) {
    const auto database = directory / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        saveVariedTicks(store, 1000, last);
        packEverything(store, database);
    }
    executeSql(database, "DROP TABLE history_summaries");
    return database;
}

/** What `beingSummarized` of a day-long `systemSeries` says of `database`. */
[[nodiscard]] nlohmann::json beingSummarized(const std::filesystem::path& database) {
    return askHistory(database, "systemSeries", {{"from", 0}, {"to", 25 * HOUR}, {"bucket", 300'000}})
        .value("beingSummarized", nlohmann::json());
}

/** The ticks that the summaries of `database` hold. */
[[nodiscard]] std::int64_t countSummarizedTicks(const std::filesystem::path& database) {
    return readInteger(database, "SELECT coalesce(sum(tick_count),0) FROM history_summaries");
}

/** What `detailDeleted` says of `database` between two times. */
[[nodiscard]] nlohmann::json detailDeleted(const std::filesystem::path& database, std::int64_t from = 0, std::int64_t to = 1000 * HOUR) {
    return askHistory(database, "systemSeries", {{"from", from}, {"to", to}, {"bucket", 1000 * HOUR}}).at("detailDeleted");
}

/** Delete ticks, then summaries, then anomalies, until nothing but the latest tick may go. */
void deleteAllThatMayGo(sentinel::storage::SQLiteStore& store) {
    while (store.makeRoom()) {}
}

/** Three times that an owner recorded, with what it saved of the times between them, the last one deleted in part. */
void saveHistoryWithGaps(sentinel::storage::SQLiteStore& store) {
    using sentinel::storage::GapCause;
    store.recordOwnerStart(at(995));
    saveVariedTicks(store, 1000, 1010); // From 1000.010 to 1009.073.
    store.writeTick(at(2000), system(2000), selectedProcessGroups(2000), {},
        sentinel::storage::MonitoringGap{atMilliseconds(1'009'073), at(2000), GapCause::Recovery});
    saveVariedTicks(store, 2001, 2010); // To 2009.083.
    store.writeTick(at(3000), system(3000), selectedProcessGroups(3000), {},
        sentinel::storage::MonitoringGap{atMilliseconds(2'009'083), at(3000), GapCause::Suspension});
    saveVariedTicks(store, 3001, 3300);
}

}  // namespace

TEST(KeptHistory, TimeNeverRecordedIsNotMarkedAsDeletedDetailAndADamagedSummaryIsNotReadAsNone) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveHistoryWithGaps(store);
    EXPECT_EQ(detailDeleted(database), nlohmann::json::array());
    ASSERT_TRUE(store.makeRoom());
    // 256 ticks are gone: ten of each time before the last, and those of the last up to 3235.085.
    const nlohmann::json expected = nlohmann::json::parse(R"([{"startUtcMs": 1000010, "endUtcMs": 1009073},
        {"startUtcMs": 2000000, "endUtcMs": 2009083}, {"startUtcMs": 3000000, "endUtcMs": 3235086}])");
    const nlohmann::json series{{"bucket", 300'000}, {"groups", {"Cursor"}}};
    const nlohmann::json ranking{{"metric", "Cpu"}, {"limit", 5}};
    const auto ask = [&](const char* method, nlohmann::json params, std::int64_t from, std::int64_t to) {
        params.update({{"from", from}, {"to", to}});
        return askHistory(database, method, params);
    };
    for (const auto& [method, params] : {std::pair{"processGroupSeries", series}, std::pair{"topProcessGroups", ranking},
            std::pair{"systemSeries", nlohmann::json{{"bucket", 300'000}}}}) {
        SCOPED_TRACE(method);
        EXPECT_EQ(ask(method, params, 0, 9'000'000).at("detailDeleted"), expected);
        // Cut off at the ends of the range.
        EXPECT_EQ(ask(method, params, 1'005'000, 2'003'000).at("detailDeleted"),
            nlohmann::json::parse(R"([{"startUtcMs": 1005000, "endUtcMs": 1009073}, {"startUtcMs": 2000000, "endUtcMs": 2003000}])"));
        EXPECT_EQ(ask(method, params, 1'010'000, 2'000'000).at("detailDeleted"), nlohmann::json::array());
        EXPECT_EQ(ask(method, params, 3'240'000, 3'300'000).at("detailDeleted"), nlohmann::json::array());
    }
    // Ten ticks a stretch before the last, and some of the last.
    EXPECT_EQ(ask("systemSeries", {{"bucket", 3'000'000}}, 0, 3'000'000).at("buckets")[0].at("tickCount"), 20);
    EXPECT_EQ(ask("systemSeries", {{"bucket", 300'000}}, 3'000'000, 3'300'000).at("buckets")[0].at("tickCount"), 300);

    executeSql(database, "UPDATE history_summaries SET data=x'' WHERE stretch_utc_ms=900000");
    EXPECT_EQ(ask("topProcessGroups", ranking, 0, 9'000'000).at("reason"), "Unreadable");
    EXPECT_FALSE(ask("topProcessGroups", ranking, 1'200'000, 9'000'000).contains("error"));
}

TEST(KeptHistory, DeletedDetailStaysMarkedOnceItsSummariesAreGoneTooUntilRetentionReachesIt) {
    for (const bool isPacked : {false, true}) {
        SCOPED_TRACE(isPacked);
        TemporaryDirectory directory;
        const auto database = directory.path / "sentinel.db";
        sentinel::storage::SQLiteStore store(database);
        saveHistoryWithGaps(store);
        if (isPacked) packEverything(store, database);
        deleteAllThatMayGo(store);
        ASSERT_EQ(countRows(database, "history_summaries WHERE block_id IS NULL"), 0);
        // All but the tick at 3299.023.
        EXPECT_EQ(detailDeleted(database), nlohmann::json::parse(R"([{"startUtcMs": 1000010, "endUtcMs": 1009073},
            {"startUtcMs": 2000000, "endUtcMs": 2009083}, {"startUtcMs": 3000000, "endUtcMs": 3298077}])"));

        store.pruneBefore(at(2005));
        EXPECT_EQ(detailDeleted(database), nlohmann::json::parse(
            R"([{"startUtcMs": 2005000, "endUtcMs": 2009083}, {"startUtcMs": 3000000, "endUtcMs": 3298077}])"));
        store.pruneBefore(at(3299));
        EXPECT_EQ(detailDeleted(database), nlohmann::json::array());
    }
}

TEST(KeptHistory, DeletedDetailIsMarkedAlsoWhenItsBlockCouldNotBeReadToSummarizeIt) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    store.recordOwnerStart(at(1000));
    saveVariedTicks(store, 1000, 1300);
    packEverything(store, database);
    executeSql(database, "DELETE FROM history_summaries");
    damageEveryBlock(database);
    saveVariedTicks(store, 1300, 1302);
    deleteAllThatMayGo(store);
    ASSERT_EQ(countRows(database, "tick_blocks"), 0);
    EXPECT_EQ(detailDeleted(database), nlohmann::json::parse(R"([{"startUtcMs": 1000010, "endUtcMs": 1300041}])"));
}

TEST(KeptHistory, TimeThatTheClockSkippedIsNotMarkedAsLongAsSummariesTell) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    store.recordOwnerStart(at(1000));
    saveVariedTicks(store, 1000, 1100);
    // Set forward, which leaves no gap.
    saveVariedTicks(store, 5000, 5200);
    ASSERT_TRUE(store.makeRoom());
    const nlohmann::json deleted = detailDeleted(database);
    ASSERT_EQ(deleted.size(), 2u) << deleted;
    EXPECT_EQ(deleted[0], nlohmann::json({{"startUtcMs", 1'000'010}, {"endUtcMs", 1'200'000}}));
    // Within 5 minutes, nothing tells when the first tick was.
    EXPECT_EQ(deleted[1].at("startUtcMs"), 4'800'000);
}

TEST(KeptHistory, HistoryOfAnOlderVersionIsSummarizedALittleAtATimeAndTheNextOwnerGoesOn) {
    TemporaryDirectory directory;
    const auto database = savePackedWithoutSummaries(directory.path);
    const nlohmann::json ticks = allTicks(database);
    const auto questions = askOverLongRange(0, 25 * HOUR);
    std::vector<nlohmann::json> expected;
    for (const auto& [method, params] : questions) expected.push_back(withoutDetailFields(askHistory(database, method, params)));
    EXPECT_EQ(beingSummarized(database), nlohmann::json::parse(R"([{"startUtcMs": 900000, "endUtcMs": 2400000}])"));
    {
        sentinel::storage::SQLiteStore store(database);
        sentinel::storage::HistoryMaintainer maintainer(store);
        // Cut short at ever later points, as by sampling passes; whatever a step did not finish is undone.
        const auto countTicksOf = [&](const char* filter) {
            return readInteger(database, std::string("SELECT sum(tick_count) FROM tick_blocks WHERE ") + filter);
        };
        int interruptions = 0;
        for (int checks = 1; countTicksOf("id<=2") != countSummarizedTicks(database); ++checks) {
            ASSERT_LT(checks, 100);
            const std::int64_t before = countSummarizedTicks(database);
            EXPECT_TRUE(maintainer.step(at(1'000'000), stopAfter(checks)));
            if (countSummarizedTicks(database) == before) ++interruptions;
            EXPECT_EQ(countSummarizedTicks(database), countTicksOf("id IN (SELECT block_id FROM history_summaries)"));
        }
        EXPECT_GT(interruptions, 0);
    }
    EXPECT_EQ(beingSummarized(database), nlohmann::json::parse(R"([{"startUtcMs": 1500000, "endUtcMs": 2400000}])"));
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    stepUntilDone(maintainer, at(1'000'000));
    EXPECT_FALSE(store.takeSummaryFailure());
    EXPECT_EQ(countSummarizedTicks(database), static_cast<std::int64_t>(ticks.size()));
    EXPECT_EQ(beingSummarized(database), nlohmann::json::array());
    EXPECT_EQ(allTicks(database), ticks);
    // Only the summaries can answer now.
    damageEveryBlock(database);
    for (std::size_t index = 0; index < questions.size(); ++index) {
        const auto& [method, params] = questions[index];
        SCOPED_TRACE(method + " " + params.dump());
        expectSameAnswer(withoutDetailFields(askHistory(database, method, params)), expected[index]);
    }
}

TEST(KeptHistory, SummarizingOrDeletingForSpaceInterruptedAtAnyPointNeitherLosesNorDoublesATick) {
    TemporaryDirectory directory;
    for (const bool isDeleting : {false, true}) {
        SCOPED_TRACE(isDeleting);
        const auto folder = directory.path / (isDeleting ? "deleting" : "summarizing");
        const auto database = savePackedWithoutSummaries(folder, 1290);
        if (isDeleting) {
            // The rows of the next ticks are in the stretch that the block's last ones are in.
            sentinel::storage::SQLiteStore store(database);
            sentinel::storage::HistoryMaintainer maintainer(store);
            stepUntilDone(maintainer, at(1'000'000));
            saveVariedTicks(store, 1290, 1295);
        }
        { const sentinel::storage::SQLiteStore trimmed(database); }
        const nlohmann::json day{{"from", 0}, {"to", 25 * HOUR}};
        std::vector<std::pair<std::string, nlohmann::json>> questions{{"systemSeries", day}, {"topProcessGroups", day}};
        questions[0].second["bucket"] = HOUR;
        questions[1].second.update({{"metric", "CpuTime"}, {"limit", 100}});
        std::vector<nlohmann::json> expected;
        for (const auto& [method, params] : questions) expected.push_back(withoutDetailFields(askHistory(database, method, params)));
        const std::string original = contents(database);
        const auto doWork = [&](sentinel::storage::SQLiteStore& store) {
            sentinel::storage::HistoryMaintainer maintainer(store);
            if (isDeleting) ASSERT_TRUE(store.makeRoom());
            else static_cast<void>(maintainer.step(at(1'000'000)));
        };
        std::string log;
        {
            sentinel::storage::SQLiteStore store(database);
            doWork(store);
            ASSERT_EQ(contents(database), original);
            log = contents(folder / "sentinel.db-wal");
        }
        std::set<std::string> states;
        forEachInterruptedLog(log, [&](const std::string& written) {
            const auto interrupted = directory.path / "interrupted";
            std::filesystem::remove_all(interrupted);
            std::filesystem::create_directories(interrupted);
            const auto left = interrupted / "sentinel.db";
            std::ofstream(left, std::ios::binary) << original;
            std::ofstream(interrupted / "sentinel.db-wal", std::ios::binary) << written;
            const auto expectAnswers = [&] {
                for (std::size_t index = 0; index < questions.size(); ++index) {
                    const auto& [method, params] = questions[index];
                    SCOPED_TRACE(method + " " + params.dump());
                    expectSameAnswer(withoutDetailFields(askHistory(left, method, params)), expected[index]);
                }
            };
            expectAnswers();
            states.insert(beingSummarized(left).dump() + std::to_string(allTicks(left).size()));
            sentinel::storage::SQLiteStore restarted(left);
            doWork(restarted);
            expectAnswers();
        });
        EXPECT_EQ(states.size(), 2u);
    }
}

TEST(KeptHistory, TheSizeLimitHoldsAndDeletesTicksBeforeSummariesAndTheOldestSummariesFirst) {
    constexpr std::uintmax_t capBytes = 256 * 1024;
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database, capBytes);
    store.recordOwnerStart(at(0));
    bool hasDeletedSummaries = false;
    // One tick in every 5 minutes, whose summary takes more space than the tick did.
    for (int tick = 0; tick < 1000; ++tick) {
        const int second = tick * 300 + 7;
        saveNoisyTicks(store, second, second + 1);
        ASSERT_LE(checkpointedSize(database), capBytes) << tick;
        if (hasDeletedSummaries || readInteger(database, "SELECT coalesce(min(stretch_utc_ms),0) FROM history_summaries") == 0) continue;
        EXPECT_EQ(countRows(database, "ticks"), 1);
        hasDeletedSummaries = true;
    }
    ASSERT_TRUE(hasDeletedSummaries);
    // The oldest went first: from the oldest summary kept to the latest tick, every stretch still has its answer.
    const std::int64_t firstKept = readInteger(database, "SELECT min(stretch_utc_ms) FROM history_summaries WHERE block_id IS NULL");
    EXPECT_EQ(countRows(database, "history_summaries WHERE block_id IS NULL"), (findOldestTick(database) - 7'000 - firstKept) / 300'000);
    // All of it is marked, with and without a summary.
    EXPECT_EQ(detailDeleted(database), nlohmann::json::array({{{"startUtcMs", 7'000}, {"endUtcMs", findOldestTick(database) - 300'000 + 1}}}));
    const sentinel::storage::SQLiteReader reader(database);
    EXPECT_EQ(reader.gapsRecordedSince(), at(0));
    EXPECT_EQ(reader.readTicks(at(0), at(1'000'000), INT64_MIN, 0, 1000).back().utcMilliseconds, (999 * 300 + 7) * 1000LL);
}

TEST(KeptHistory, TicksThatCannotBeSummarizedStayUntilASaveNeedsTheirRoom) {
    constexpr std::uintmax_t capBytes = 256 * 1024;
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        store.recordOwnerStart(at(999));
        saveNoisyTicks(store, 1000, 2500);
        packEverything(store, database);
        saveNoisyTicks(store, 2500, 2600);
    }
    { const sentinel::storage::SQLiteStore trimmed(database); }
    ASSERT_GT(checkpointedSize(database), capBytes);
    executeSql(database, "CREATE TRIGGER failure BEFORE INSERT ON history_summaries BEGIN SELECT RAISE(ABORT,'no summary'); END;"
        "CREATE TRIGGER failure2 BEFORE UPDATE ON history_summaries BEGIN SELECT RAISE(ABORT,'no summary'); END");
    const nlohmann::json saved = allHistory(database);
    sentinel::storage::SQLiteStore store(database, capBytes);
    shrinkToCap(store);
    ASSERT_TRUE(store.takeSummaryFailure());
    EXPECT_EQ(allHistory(database), saved);
    for (int second = 2600; allTicks(database).front() == saved.at("ticks").front(); ++second) {
        ASSERT_LT(second, 3600);
        saveNoisyTicks(store, second, second + 1);
        EXPECT_EQ(store.readTicks(at(second), at(second + 1)).size(), 1u);
    }
    EXPECT_TRUE(store.takeSummaryFailure());
    EXPECT_EQ(countRows(database, "history_summaries WHERE block_id IS NULL"), 0);
    EXPECT_EQ(detailDeleted(database), nlohmann::json::array({{{"startUtcMs", 1'000'000}, {"endUtcMs", findOldestTick(database) - 999}}}));

    executeSql(database, "DROP TRIGGER failure; DROP TRIGGER failure2");
    shrinkToCap(store);
    EXPECT_FALSE(store.takeSummaryFailure());
    EXPECT_LE(checkpointedSize(database), capBytes);
}

TEST(KeptHistory, ABlockThatCannotBeSummarizedIsPassedOverAndTriedAgainAfterAnHour) {
    TemporaryDirectory directory;
    const auto database = savePackedWithoutSummaries(directory.path);
    sentinel::storage::SQLiteStore store(database);
    sentinel::storage::HistoryMaintainer maintainer(store);
    ASSERT_TRUE(maintainer.step(at(1'000'000)));
    executeSql(database, "CREATE TRIGGER failure BEFORE INSERT ON history_summaries WHEN NEW.stretch_utc_ms=1500000 "
        "BEGIN SELECT RAISE(ABORT,'no summary'); END");
    stepUntilDone(maintainer, at(1'000'000));
    const auto failure = store.takeSummaryFailure();
    ASSERT_TRUE(failure);
    EXPECT_NE(failure->error.find("no summary"), std::string::npos) << failure->error;
    const auto waiting = beingSummarized(database);
    ASSERT_EQ(waiting.size(), 1u);
    EXPECT_LE(waiting[0].at("endUtcMs").get<std::int64_t>() - waiting[0].at("startUtcMs").get<std::int64_t>(), 600'000);

    executeSql(database, "DROP TRIGGER failure");
    EXPECT_FALSE(maintainer.step(at(1'000'000) + 59min));
    EXPECT_EQ(beingSummarized(database), waiting);
    stepUntilDone(maintainer, at(1'000'000) + 1h);
    EXPECT_EQ(beingSummarized(database), nlohmann::json::array());
    EXPECT_FALSE(store.takeSummaryFailure());
}

TEST(KeptHistory, UnpackedHistoryOfAnOlderVersionIsSaidToWaitForItsSummariesAlsoWhenAQueryTimesOut) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveVariedTicks(store, 1000, 1400);
    saveVariedTicks(store, 2000, 2010);
    saveVariedTicks(store, 20'000, 20'010);
    EXPECT_EQ(beingSummarized(database),
        nlohmann::json::parse(R"([{"startUtcMs": 900000, "endUtcMs": 1500000}, {"startUtcMs": 1800000, "endUtcMs": 2100000}])"));
    // Ticks answer up to a day, which none of this delays.
    EXPECT_EQ(askHistory(database, "systemSeries", {{"from", 0}, {"to", 24 * HOUR}, {"bucket", HOUR}}).at("beingSummarized"), nlohmann::json::array());

    const auto askUntilLate = [&](int readings) {
        auto clock = std::make_shared<int>(0);
        const sentinel::monitoring::HistoryQueries history(database, [] { return sentinel::monitoring::MonitoringState::Operating; }, 1s,
            {.steadyNow = [clock, readings] { return std::chrono::steady_clock::time_point{std::chrono::seconds(++*clock > readings ? 100 : 0)}; },
             .timeLimit = 1s});
        const auto answer = history.answer("systemSeries", {{"from", 0}, {"to", 25 * HOUR}, {"bucket", HOUR}});
        const auto* error = std::get_if<sentinel::monitoring::ProtocolError>(&*answer);
        return error == nullptr ? std::string() : error->message;
    };
    std::set<std::string> messages;
    for (int readings = 1;; ++readings) {
        const std::string message = askUntilLate(readings);
        if (message.empty()) break;
        ASSERT_LT(readings, 10'000);
        messages.insert(message);
    }
    EXPECT_TRUE(messages.contains("The history query exceeded its time limit; older history in its range is still being "
        "summarized, and it will be faster after that"));

    sentinel::storage::HistoryMaintainer maintainer(store);
    stepUntilDone(maintainer, at(20'010));
    EXPECT_EQ(beingSummarized(database), nlohmann::json::array());
}

TEST(KeptHistory, ALoweredSizeLimitIsReachedALittleAtATimeAndGivesWayToSampling) {
    constexpr std::uintmax_t capBytes = 512 * 1024;
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        saveNoisyTicks(store, 1000, 6000);
    }
    sentinel::storage::SQLiteStore store(database, capBytes);
    const std::int64_t saved = countRows(database, "ticks");
    sentinel::storage::RetentionManager retention(store, std::chrono::days(30));
    retention.apply(at(6000));
    EXPECT_EQ(countRows(database, "ticks"), saved - 256);
    saveNoisyTicks(store, 6000, 6001);
    EXPECT_EQ(countRows(database, "ticks"), saved + 1 - 2 * 256);
    sentinel::storage::HistoryMaintainer maintainer(store);
    EXPECT_TRUE(maintainer.step(at(6001), stopAfter(1)));
    EXPECT_EQ(countRows(database, "ticks"), saved + 1 - 2 * 256);
    const std::uintmax_t size = checkpointedSize(database);
    ASSERT_GT(size, capBytes);
    while (store.isOverCap()) ASSERT_TRUE(maintainer.step(at(6001), stopAfter(200)) || !store.isOverCap());
    EXPECT_LE(checkpointedSize(database), capBytes);
    EXPECT_EQ(askHistory(database, "topProcessGroups", {{"from", 0}, {"to", 25 * HOUR}, {"metric", "Cpu"}, {"limit", 1}})
        .at("groups")[0].at("tickCount"), 5001);
}

TEST(KeptHistory, FailingToDeleteForSpaceBetweenSavesIsToldFromFailingToPackAndLosesNothing) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        saveNoisyTicks(store, 1000, 2000);
    }
    executeSql(database, "CREATE TRIGGER failure BEFORE DELETE ON ticks BEGIN SELECT RAISE(ABORT,'cannot delete'); END");
    const nlohmann::json saved = allHistory(database);
    sentinel::storage::SQLiteStore store(database, 256 * 1024);
    sentinel::storage::HistoryMaintainer maintainer(store);
    try {
        static_cast<void>(maintainer.step(at(1'000'000)));
        ADD_FAILURE() << "Did not fail";
    } catch (const sentinel::storage::ShrinkFailure& failure) {
        EXPECT_NE(std::string(failure.what()).find("cannot delete"), std::string::npos) << failure.what();
        EXPECT_EQ(failure.code(), SQLITE_CONSTRAINT);
    }
    EXPECT_EQ(allHistory(database), saved);
}

TEST(KeptHistory, AnOwnerThatStartsAfterItsOlderTicksWereDeletedRecordsTheGapSinceTheLatest) {
    using sentinel::storage::GapCause;
    for (const bool isPacked : {false, true}) {
        SCOPED_TRACE(isPacked);
        TemporaryDirectory directory;
        const auto database = directory.path / "sentinel.db";
        {
            sentinel::storage::SQLiteStore store(database);
            store.recordOwnerStart(at(900));
            saveVariedTicks(store, 1000, 1700);
            if (isPacked) packEverything(store, database);
            while (store.makeRoom()) {}
            // That goes on to delete the summaries, too.
            EXPECT_EQ(countRows(database, "history_summaries WHERE block_id IS NULL"), 0);
        }
        const nlohmann::json ticks = allTicks(database);
        ASSERT_EQ(ticks.size(), 1u);
        sentinel::storage::SQLiteStore store(database);
        store.recordOwnerStart(at(5000));
        const auto gaps = sentinel::storage::SQLiteReader(database).readGaps({at(0), at(10'000), std::nullopt, 10});
        ASSERT_EQ(gaps.size(), 1u);
        EXPECT_EQ(gaps[0].gap.start, atMilliseconds(ticks[0].at("utc")));
        EXPECT_EQ(gaps[0].gap.end, at(5000));
        EXPECT_EQ(gaps[0].gap.cause, GapCause::OwnerInterrupted);
    }
}

TEST(ArchiveManager, WritesFilteredJsonlAndDeduplicatesRepeatedAdds) {
    TemporaryDirectory directory;
    sentinel::storage::SQLiteStore store(directory.path / "sentinel.db");
    store.writeTick(at(12), system(12), selectedProcessGroups(12), {attributedEvent(12, 10)});
    const sentinel::storage::SQLiteReader history(directory.path / "sentinel.db");
    sentinel::storage::ArchiveManager archive(directory.path / "archive");
    archive.createProject("cursor-investigation", "Cursor lag investigation");
    sentinel::storage::ArchiveSelection selection{
        .from = at(12), .to = at(13), .applications = {L"CURSOR.EXE"},
        .eventTypes = {sentinel::detection::EventType::HighCpu}, .includeSamples = true};
    archive.addToProject("cursor-investigation", selection, history);
    archive.addToProject("cursor-investigation", selection, history);
    const auto project = directory.path / "archive" / "cursor-investigation";
    const auto anomalies = lines(project / "anomalies.jsonl");
    const auto samples = lines(project / "samples.jsonl");
    ASSERT_EQ(anomalies.size(), 1u);
    ASSERT_EQ(samples.size(), 1u);
    EXPECT_EQ(anomalies[0]["event_type"], "cpu_anomaly");
    EXPECT_EQ(anomalies[0]["timestamp"], "1970-01-01T00:00:10.000Z");
    ASSERT_EQ(anomalies[0]["processes"].size(), 1u);
    EXPECT_EQ(anomalies[0]["process_sampled_at"], "1970-01-01T00:00:11.000Z");
    EXPECT_EQ(anomalies[0]["processes"][0]["name"], "Cursor");
    EXPECT_EQ(anomalies[0]["processes"][0]["cpu_percent"], 38.0);
    EXPECT_EQ(anomalies[0]["processes"][0]["working_set_bytes"], 3000);
    EXPECT_EQ(anomalies[0]["processes"][0]["process_count"], 2);
    ASSERT_EQ(samples[0]["processes"].size(), 1u);
    EXPECT_EQ(samples[0]["processes"][0]["name"], "Cursor");
    EXPECT_FALSE(samples[0]["processes"][0].contains("pid"));
    EXPECT_EQ(samples[0]["system"]["cpu_percent"], 97.2);
    const auto manifest = nlohmann::json::parse(std::ifstream(project / "manifest.json"));
    EXPECT_EQ(manifest["contains"], nlohmann::json::array({"cpu_anomaly"}));
    EXPECT_EQ(manifest["files"]["samples"], "samples.jsonl");
}

TEST(ArchiveManager, AddsAnomaliesWhoseTicksWereDeletedForSpaceOnceAndTheTicksThatAreLeft) {
    TemporaryDirectory directory;
    const auto database = directory.path / "sentinel.db";
    sentinel::storage::SQLiteStore store(database);
    saveVariedTicks(store, 1000, 1400);
    sentinel::storage::ArchiveManager archive(directory.path / "archive");
    const sentinel::storage::ArchiveSelection selection{.from = at(1040), .to = at(1390), .includeSamples = true};
    const auto add = [&](const std::string& project) {
        archive.createProject(project, project);
        for (int repetition = 0; repetition < 2; ++repetition) {
            archive.addToProject(project, selection, sentinel::storage::SQLiteReader(database));
        }
        return directory.path / "archive" / project;
    };
    const auto before = add("before");
    ASSERT_TRUE(store.makeRoom());
    ASSERT_GT(findOldestTick(database), 1'100'000);
    const auto after = add("after");

    // Without its tick an anomaly has no system sample, but still has what it captured itself.
    std::map<std::string, nlohmann::json> expected;
    for (const nlohmann::json& anomaly : lines(before / "anomalies.jsonl")) expected[anomaly.at("record_id")] = anomaly;
    ASSERT_GE(expected.size(), 12u);
    const auto anomalies = lines(after / "anomalies.jsonl");
    EXPECT_EQ(anomalies.size(), expected.size());
    int withoutSystem = 0;
    for (nlohmann::json anomaly : anomalies) {
        nlohmann::json& original = expected.at(anomaly.at("record_id"));
        if (anomaly.at("system").is_null() && !original.at("system").is_null()) {
            ++withoutSystem;
            anomaly["system"] = original.at("system");
        }
        EXPECT_EQ(anomaly, original);
    }
    EXPECT_GT(withoutSystem, 0);
    const auto samples = lines(after / "samples.jsonl");
    const auto samplesBefore = lines(before / "samples.jsonl");
    ASSERT_FALSE(samples.empty());
    ASSERT_LT(samples.size(), samplesBefore.size());
    EXPECT_TRUE(std::equal(samples.rbegin(), samples.rend(), samplesBefore.rbegin()));
}

TEST(ArchiveManager, ExportsStoredAnomalyContextRatherThanTickContext) {
    TemporaryDirectory directory;
    sentinel::storage::SQLiteStore store(directory.path / "sentinel.db");
    store.writeTick(at(12), system(12), selectedProcessGroups(12), {attributedEvent(12, 10)});
    const sentinel::storage::SQLiteReader history(directory.path / "sentinel.db");
    sentinel::storage::ArchiveManager archive(directory.path / "archive");
    archive.createProject("incident", "Incident");
    archive.addToProject("incident", {.from = at(12), .to = at(13), .includeSamples = true}, history);
    const auto project = directory.path / "archive" / "incident";
    const auto anomalies = lines(project / "anomalies.jsonl");
    const auto samples = lines(project / "samples.jsonl");
    ASSERT_EQ(anomalies.size(), 1u);
    ASSERT_EQ(samples.size(), 1u);
    ASSERT_EQ(anomalies[0]["processes"].size(), 2u);
    EXPECT_EQ(anomalies[0]["processes"][0]["name"], "Cursor");
    EXPECT_EQ(anomalies[0]["processes"][1]["name"], "WSL");
    EXPECT_TRUE(anomalies[0]["processes"][1]["cpu_percent"].is_null());
    EXPECT_FALSE(anomalies[0]["processes"][0].contains("pid"));
    ASSERT_EQ(samples[0]["processes"].size(), 2u);
    EXPECT_EQ(samples[0]["processes"][0]["name"], "Cursor");
}

TEST(ArchiveManager, RepairsUncommittedTailBeforeAppend) {
    TemporaryDirectory directory;
    sentinel::storage::SQLiteStore store(directory.path / "sentinel.db");
    store.writeTick(at(12), system(12), selectedProcessGroups(12), {event(12, 10)});
    const sentinel::storage::SQLiteReader history(directory.path / "sentinel.db");
    sentinel::storage::ArchiveManager archive(directory.path / "archive");
    archive.createProject("incident", "Incident");
    const sentinel::storage::ArchiveSelection selection{.from = at(12), .to = at(13)};
    archive.addToProject("incident", selection, history);
    const auto anomalyPath = directory.path / "archive" / "incident" / "anomalies.jsonl";
    {
        std::ofstream output(anomalyPath, std::ios::app);
        output << "partial broken line";
    }
    archive.addToProject("incident", selection, history);
    EXPECT_EQ(lines(anomalyPath).size(), 1u);
}

TEST(ArchiveManager, DifferentApplicationSelectionsKeepTheirDistinctProcessViews) {
    TemporaryDirectory directory;
    sentinel::storage::SQLiteStore store(directory.path / "sentinel.db");
    store.writeTick(at(12), system(12), selectedProcessGroups(12), {event(12, 10)});
    const sentinel::storage::SQLiteReader history(directory.path / "sentinel.db");
    sentinel::storage::ArchiveManager archive(directory.path / "archive");
    archive.createProject("incident", "Incident");
    sentinel::storage::ArchiveSelection cursor{.from = at(12), .to = at(13),
        .applications = {L"cursor.exe"}, .includeSamples = true};
    sentinel::storage::ArchiveSelection wsl{.from = at(12), .to = at(13),
        .applications = {L"vmmemwsl.exe"}, .includeSamples = true};
    archive.addToProject("incident", cursor, history);
    archive.addToProject("incident", wsl, history);
    const auto project = directory.path / "archive" / "incident";
    const auto samples = lines(project / "samples.jsonl");
    ASSERT_EQ(samples.size(), 2u);
    EXPECT_EQ(samples[0]["processes"][0]["name"], "Cursor");
    EXPECT_EQ(samples[1]["processes"][0]["name"], "WSL");
}
