#include "sentinel/storage/sqlite_store.h"

#include "storage/anomaly_episodes.h"
#include "storage/format_version.h"
#include "storage/history_summary.h"
#include "storage/history_totals.h"
#include "storage/tick_block.h"
#include "storage/tick_block_unpacker.h"
#include "storage/utc_milliseconds.h"
#include "sentinel/telemetry/process_aggregator.h"
#include "sentinel/text_encoding.h"

#include <sqlite3.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace sentinel::storage {
namespace {

using Clock = std::chrono::system_clock;

class SizeCapTooSmall : public std::runtime_error {
    using std::runtime_error::runtime_error;
};

class SqliteError : public SQLiteError {
public:
    SqliteError(sqlite3* db, const std::string& operation)
        : SQLiteError(sqlite3_errcode(db), operation + ": " + sqlite3_errmsg(db)) {}
};

class Statement {
public:
    Statement(sqlite3* db, const char* sql) : db_(db) {
        if (sqlite3_prepare_v2(db, sql, -1, &statement_, nullptr) != SQLITE_OK) {
            throw SqliteError(db, "prepare statement");
        }
    }
    ~Statement() { sqlite3_finalize(statement_); }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    [[nodiscard]] sqlite3_stmt* get() const noexcept { return statement_; }
    void bind(std::int32_t index, std::int64_t value) {
        if (sqlite3_bind_int64(statement_, index, value) != SQLITE_OK) throw SqliteError(db_, "bind integer");
    }
    void bind(std::int32_t index, double value) {
        if (sqlite3_bind_double(statement_, index, value) != SQLITE_OK) throw SqliteError(db_, "bind number");
    }
    void bind(std::int32_t index, const std::string& value) {
        if (sqlite3_bind_text(statement_, index, value.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK) {
            throw SqliteError(db_, "bind text");
        }
    }
    void bind(std::int32_t index, std::span<const std::byte> value) {
        if (sqlite3_bind_blob64(statement_, index, value.data(), value.size(), SQLITE_TRANSIENT) != SQLITE_OK) {
            throw SqliteError(db_, "bind data");
        }
    }
    /** Bind a named parameter, such as `:from`, which the statement must have. */
    template<class Value>
    void bind(const char* name, const Value& value) {
        const int index = sqlite3_bind_parameter_index(statement_, name);
        if (index == 0) throw SQLiteError(SQLITE_RANGE, std::string("Bind unknown parameter ") + name);
        bind(index, value);
    }
    void stepDone() {
        if (sqlite3_step(statement_) != SQLITE_DONE) throw SqliteError(db_, "execute statement");
    }
    /** Read a UTF-8 text column of the current row as UTF-16; NULL reads as empty text. */
    [[nodiscard]] std::wstring readWideText(int column) const {
        return text::fromUtf8(readText(column));
    }
    /** An integer column of the current row, or nothing when it is NULL. */
    [[nodiscard]] std::optional<std::int64_t> readOptionalInteger(int column) const {
        if (sqlite3_column_type(statement_, column) == SQLITE_NULL) return std::nullopt;
        return sqlite3_column_int64(statement_, column);
    }
    /** A number column of the current row, or nothing when it is NULL. */
    [[nodiscard]] std::optional<double> readOptionalNumber(int column) const {
        if (sqlite3_column_type(statement_, column) == SQLITE_NULL) return std::nullopt;
        return sqlite3_column_double(statement_, column);
    }
    /** A UTF-8 text column of the current row; NULL reads as empty text. */
    [[nodiscard]] std::string readText(int column) const {
        const char* value = reinterpret_cast<const char*>(sqlite3_column_text(statement_, column));
        return value != nullptr ? value : "";
    }
    [[nodiscard]] bool stepRow() {
        const int result = sqlite3_step(statement_);
        if (result == SQLITE_ROW) return true;
        if (result == SQLITE_DONE) return false;
        throw SqliteError(db_, "read statement");
    }
    void reset() {
        if (sqlite3_reset(statement_) != SQLITE_OK) throw SqliteError(db_, "reset statement");
        sqlite3_clear_bindings(statement_);
    }

private:
    sqlite3* db_;
    sqlite3_stmt* statement_{};
};

void execute(sqlite3* db, const char* sql) {
    char* message = nullptr;
    const int result = sqlite3_exec(db, sql, nullptr, nullptr, &message);
    if (result != SQLITE_OK) {
        sqlite3_free(message);
        throw SqliteError(db, "execute SQL");
    }
}

[[nodiscard]] std::int64_t scalar(sqlite3* db, const char* sql) {
    Statement query(db, sql);
    if (!query.stepRow()) throw std::runtime_error("Missing SQLite scalar result");
    return sqlite3_column_int64(query.get(), 0);
}

#define TICK_BLOCK_HEADER_COLUMNS "first_utc_ms,tick_count,format_version,data_checksum,header_checksum"

/** The SQL function that says whether TICK_BLOCK_HEADER_COLUMNS, its arguments, are as they were saved. */
#define INTACT_HEADER_FUNCTION "is_intact_tick_block_header"

/** `isIntact` as an SQLite function. */
void answerIntactHeader(sqlite3_context* context, int, sqlite3_value** values) {
    const TickBlockHeader header{.firstUtcMilliseconds = sqlite3_value_int64(values[0]), .tickCount = sqlite3_value_int64(values[1]),
        .formatVersion = sqlite3_value_int64(values[2]), .dataChecksum = sqlite3_value_int64(values[3]),
        .headerChecksum = sqlite3_value_int64(values[4])};
    sqlite3_result_int(context, isIntact(header) ? 1 : 0);
}

/** Give a connection INTACT_HEADER_FUNCTION, which reading packed ticks takes. */
void addIntactHeaderFunction(sqlite3* db) {
    if (sqlite3_create_function_v2(db, INTACT_HEADER_FUNCTION, 5, SQLITE_UTF8 | SQLITE_DETERMINISTIC, nullptr,
            answerIntactHeader, nullptr, nullptr, nullptr) != SQLITE_OK) {
        throw SqliteError(db, "Register block header check");
    }
}

/** After a checkpoint, a write-ahead log that grew past this is truncated back to it. */
constexpr std::uint64_t WAL_SIZE_LIMIT_BYTES = 4ULL * 1024 * 1024;
/** How long a connection waits for another connection's lock before failing. */
constexpr int BUSY_TIMEOUT_MILLISECONDS = 5000;

/** Run a `PRAGMA journal_mode` query or assignment and return the resulting mode. */
[[nodiscard]] std::string journalMode(sqlite3* db, const char* sql) {
    Statement query(db, sql);
    if (!query.stepRow()) throw std::runtime_error("Missing SQLite journal mode");
    return reinterpret_cast<const char*>(sqlite3_column_text(query.get(), 0));
}

/**
 * The layout of the whole database, kept as its `user_version`. 0 is every database from before it was
 * recorded; 1 may hold packed ticks. Raise it for a change that older versions would misread.
 */
constexpr std::int64_t DATABASE_FORMAT_VERSION = 1;

/** Read the database's format version, or throw when it is newer than this version understands. Never writes. */
[[nodiscard]] std::int64_t readFormatVersion(sqlite3* db) {
    const std::int64_t version = scalar(db, "PRAGMA user_version");
    if (version > DATABASE_FORMAT_VERSION) {
        throw SQLiteError(SQLITE_ERROR, newerFormatMessage("The Sentinel database", version, DATABASE_FORMAT_VERSION));
    }
    return version;
}

/** Read the store id, or nothing when this database has none yet. Never writes. */
[[nodiscard]] std::optional<std::string> readStoreId(sqlite3* db) {
    if (scalar(db, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name='metadata'") == 0) {
        return std::nullopt;
    }
    Statement query(db, "SELECT value FROM metadata WHERE key='store_id'");
    if (!query.stepRow()) return std::nullopt;
    return std::string(reinterpret_cast<const char*>(sqlite3_column_text(query.get(), 0)));
}

[[nodiscard]] bool hasColumn(sqlite3* db, const std::string& table, const std::string& column) {
    const std::string sql = "PRAGMA table_info(" + table + ")";
    Statement columns(db, sql.c_str());
    while (columns.stepRow()) {
        const char* name = reinterpret_cast<const char*>(sqlite3_column_text(columns.get(), 1));
        if (column == name) return true;
    }
    return false;
}

/** Group rows saved before measured-member counts existed keep NULL: coverage unknown. */
void addMeasuredProcessCount(sqlite3* db, const std::string& table) {
    if (hasColumn(db, table, "measured_process_count")) return;
    const std::string sql = "ALTER TABLE " + table + " ADD COLUMN measured_process_count INTEGER";
    execute(db, sql.c_str());
}

/** No foreign key on `tick_id`: an anomaly outlives its tick's row (ADR 0009). */
#define ANOMALY_TABLE_DEFINITION \
    "(id INTEGER PRIMARY KEY AUTOINCREMENT, tick_id INTEGER NOT NULL," \
    "event_type INTEGER NOT NULL, state INTEGER NOT NULL, value REAL NOT NULL," \
    "occurred_utc_ms INTEGER NOT NULL, observed_utc_ms INTEGER NOT NULL)"

#define ANOMALY_COLUMNS "id,tick_id,event_type,state,value,occurred_utc_ms,observed_utc_ms"

/**
 * Replace an older version's anomaly table, whose foreign key deleted anomalies with their tick's
 * row, by one without it, keeping every row: SQLite cannot drop a foreign key in place. The caller
 * runs this in a transaction, so an interruption leaves the old table to convert at the next start,
 * and with foreign keys not enforced, so dropping the old table spares the captured process groups.
 * It then recreates the table's index, which is dropped too.
 */
void detachAnomaliesFromTicks(sqlite3* db) {
    if (scalar(db, "SELECT count(*) FROM pragma_foreign_key_list('anomalies')") == 0) return;
    execute(db, "CREATE TABLE anomalies_detached " ANOMALY_TABLE_DEFINITION ";"
        "INSERT INTO anomalies_detached(" ANOMALY_COLUMNS ") SELECT " ANOMALY_COLUMNS " FROM anomalies;"
        // Ids already used by deleted anomalies must stay used: investigations know anomalies by id.
        "DELETE FROM sqlite_sequence WHERE name='anomalies_detached';"
        "INSERT INTO sqlite_sequence(name,seq) SELECT 'anomalies_detached',seq FROM sqlite_sequence "
        "WHERE name='anomalies';"
        "DROP TABLE anomalies;"
        "ALTER TABLE anomalies_detached RENAME TO anomalies;");
}

/** Bind one process group row; the owner id is a tick id or an anomaly id. */
void bindProcessGroup(Statement& statement, std::int64_t ownerId, std::size_t order,
    const telemetry::ProcessGroup& group) {
    statement.bind(1, ownerId);
    statement.bind(2, static_cast<std::int64_t>(order));
    statement.bind(3, text::toUtf8(group.name));
    if (group.cpuUsagePercent) statement.bind(4, *group.cpuUsagePercent);
    statement.bind(5, static_cast<std::int64_t>(group.workingSetBytes));
    statement.bind(6, static_cast<std::int64_t>(group.privateBytes));
    statement.bind(7, static_cast<std::int64_t>(group.processCount));
    if (group.measuredProcessCount) statement.bind(8, static_cast<std::int64_t>(*group.measuredProcessCount));
    statement.stepDone();
    statement.reset();
}

#define PROCESS_GROUP_COLUMNS \
    "group_name,cpu_percent,working_set_bytes,private_bytes,process_count,measured_process_count"

/** The columns of PROCESS_GROUP_COLUMNS, in order. */
struct ProcessGroupColumn {
    enum : int { NAME, CPU, WORKING_SET, PRIVATE, MEMBERS, MEASURED };
};

/** Read a row whose columns are PROCESS_GROUP_COLUMNS, in order. */
[[nodiscard]] telemetry::ProcessGroup readProcessGroup(const Statement& statement) {
    using Column = ProcessGroupColumn;
    sqlite3_stmt* const row = statement.get();
    telemetry::ProcessGroup group;
    group.name = statement.readWideText(Column::NAME);
    group.cpuUsagePercent = statement.readOptionalNumber(Column::CPU);
    group.workingSetBytes = static_cast<std::uint64_t>(sqlite3_column_int64(row, Column::WORKING_SET));
    group.privateBytes = static_cast<std::uint64_t>(sqlite3_column_int64(row, Column::PRIVATE));
    group.processCount = static_cast<std::size_t>(sqlite3_column_int64(row, Column::MEMBERS));
    if (const auto measured = statement.readOptionalInteger(Column::MEASURED)) {
        group.measuredProcessCount = static_cast<std::size_t>(*measured);
    }
    return group;
}

/** Metadata keys: when gap tracking began (UTC ms), and the time the last owner stopped cleanly (UTC ms). */
constexpr const char* GAPS_RECORDED_SINCE = "gaps_recorded_since_utc_ms";
constexpr const char* CLEAN_STOP_UTC_MS = "owner_clean_stop_utc_ms";

/** A metadata value saved as integer text, or nothing when the key is absent. */
[[nodiscard]] std::optional<std::int64_t> readMetadataInteger(sqlite3* db, const char* key) {
    Statement query(db, "SELECT CAST(value AS INTEGER) FROM metadata WHERE key=?1");
    query.bind(1, std::string(key));
    if (!query.stepRow()) return std::nullopt;
    return sqlite3_column_int64(query.get(), 0);
}

void writeMetadataInteger(sqlite3* db, const char* key, std::int64_t value) {
    Statement write(db, "INSERT OR REPLACE INTO metadata(key,value) VALUES(?1,?2)");
    write.bind(1, std::string(key));
    write.bind(2, std::to_string(value));
    write.stepDone();
}

void deleteMetadata(sqlite3* db, const char* key) {
    Statement remove(db, "DELETE FROM metadata WHERE key=?1");
    remove.bind(1, std::string(key));
    remove.stepDone();
}

/**
 * Metadata keys (UTC ms) that tell of ticks deleted for space once nothing else does: when the first of them was saved,
 * just after the last one, and up to when some have no history summary left.
 */
constexpr const char* DETAIL_DELETED_FROM = "detail_deleted_from_utc_ms";
constexpr const char* DETAIL_DELETED_UNTIL = "detail_deleted_until_utc_ms";
constexpr const char* DETAIL_UNSUMMARIZED_UNTIL = "detail_unsummarized_until_utc_ms";

/** Have `key` hold `utcMilliseconds` unless it holds a later time. */
void advanceMetadataTime(sqlite3* db, const char* key, std::int64_t utcMilliseconds) {
    if (readMetadataInteger(db, key).value_or(INT64_MIN) < utcMilliseconds) writeMetadataInteger(db, key, utcMilliseconds);
}

/** Note that ticks saved in `span` were deleted for space. */
void noteDeletedDetail(sqlite3* db, const TimeSpan& span) {
    if (readMetadataInteger(db, DETAIL_DELETED_FROM).value_or(INT64_MAX) > span.fromUtcMilliseconds) {
        writeMetadataInteger(db, DETAIL_DELETED_FROM, span.fromUtcMilliseconds);
    }
    advanceMetadataTime(db, DETAIL_DELETED_UNTIL, span.toUtcMilliseconds);
}

/** Forget what was deleted for space before `cutoffUtcMilliseconds`. */
void forgetDeletedDetailBefore(sqlite3* db, std::int64_t cutoffUtcMilliseconds) {
    const auto until = readMetadataInteger(db, DETAIL_DELETED_UNTIL);
    if (!until) return;
    if (*until > cutoffUtcMilliseconds) {
        advanceMetadataTime(db, DETAIL_DELETED_FROM, cutoffUtcMilliseconds);
    } else {
        for (const char* key : {DETAIL_DELETED_FROM, DETAIL_DELETED_UNTIL, DETAIL_UNSUMMARIZED_UNTIL}) deleteMetadata(db, key);
    }
}

void insertGap(sqlite3* db, std::int64_t startUtcMilliseconds, std::int64_t endUtcMilliseconds, GapCause cause) {
    Statement gap(db, "INSERT INTO monitoring_gaps(start_utc_ms,end_utc_ms,cause) VALUES(?1,?2,?3)");
    gap.bind(1, startUtcMilliseconds);
    gap.bind(2, endUtcMilliseconds);
    gap.bind(3, static_cast<std::int64_t>(cause));
    gap.stepDone();
}

/**
 * A stored gap cause. A value this version does not know fails the read rather than passing
 * as some known cause.
 */
[[nodiscard]] GapCause readGapCause(std::int64_t stored) {
    switch (stored) {
    case static_cast<std::int64_t>(GapCause::Recovery):
    case static_cast<std::int64_t>(GapCause::OwnerStopped):
    case static_cast<std::int64_t>(GapCause::OwnerInterrupted):
    case static_cast<std::int64_t>(GapCause::Suspension):
        return static_cast<GapCause>(stored);
    default:
        throw SQLiteError(SQLITE_ERROR, "Unknown stored monitoring gap cause " + std::to_string(stored));
    }
}

/**
 * Record the part of a gap not already explained. History before gap tracking, or since removed
 * to make room, keeps no part of a gap, and time an earlier gap covers is not covered twice: after
 * an owner that saved no tick, the next gap starts where the latest one ended. Nothing is
 * recorded when no part is left, so a gap always covers some time.
 */
void insertRecordedGap(sqlite3* db, std::int64_t startUtcMilliseconds, std::int64_t endUtcMilliseconds,
    GapCause cause) {
    const std::int64_t recordedSince = readMetadataInteger(db, GAPS_RECORDED_SINCE).value_or(INT64_MIN);
    std::int64_t start = std::max(startUtcMilliseconds, recordedSince);
    Statement latestEnd(db, "SELECT max(end_utc_ms) FROM monitoring_gaps");
    if (latestEnd.stepRow() && sqlite3_column_type(latestEnd.get(), 0) != SQLITE_NULL) {
        start = std::max(start, sqlite3_column_int64(latestEnd.get(), 0));
    }
    if (start < endUtcMilliseconds) insertGap(db, start, endUtcMilliseconds, cause);
}

/** Run `work` in one immediate transaction, rolled back if it throws. */
template<class Work>
void inTransaction(sqlite3* db, Work&& work) {
    execute(db, "BEGIN IMMEDIATE");
    try {
        work();
        execute(db, "COMMIT");
    } catch (...) {
        if (sqlite3_get_autocommit(db) == 0) {
            try { execute(db, "ROLLBACK"); } catch (...) {}
        }
        throw;
    }
}

/** Forward SQLite's progress callback to a stop condition; nonzero interrupts. */
int checkStop(void* shouldStop) {
    return (*static_cast<std::function<bool()>*>(shouldStop))() ? 1 : 0;
}

/** SQLite virtual machine steps between stop checks. */
constexpr int STOP_CHECK_INSTRUCTIONS = 1000;

/** While it exists, a connection does not wait for another one's lock. */
class NoLockWait {
public:
    explicit NoLockWait(sqlite3* db) : db_(db) { sqlite3_busy_timeout(db_, 0); }
    ~NoLockWait() { sqlite3_busy_timeout(db_, BUSY_TIMEOUT_MILLISECONDS); }
    NoLockWait(const NoLockWait&) = delete;
    NoLockWait& operator=(const NoLockWait&) = delete;

private:
    sqlite3* db_;
};

/** While it exists, SQLite gives up work on a connection with `SQLITE_INTERRUPT` once `shouldStop` returns true. */
class StopCondition {
public:
    StopCondition(sqlite3* db, const std::function<bool()>& shouldStop) : db_(db), shouldStop_(shouldStop) {
        if (shouldStop_) sqlite3_progress_handler(db_, STOP_CHECK_INSTRUCTIONS, checkStop, &shouldStop_);
    }
    ~StopCondition() { sqlite3_progress_handler(db_, 0, nullptr, nullptr); }
    StopCondition(const StopCondition&) = delete;
    StopCondition& operator=(const StopCondition&) = delete;

    /** Give up here as SQLite does as it works. */
    void check() const {
        if (shouldStop_ && shouldStop_()) throw SQLiteError(SQLITE_INTERRUPT, "Work on older history was stopped");
    }

private:
    sqlite3* db_;
    std::function<bool()> shouldStop_;
};

/** While it exists, a flag is not set. */
class FlagCleared {
public:
    explicit FlagCleared(bool& flag) : flag_(flag) { flag_ = false; }
    ~FlagCleared() { flag_ = true; }
    FlagCleared(const FlagCleared&) = delete;
    FlagCleared& operator=(const FlagCleared&) = delete;

private:
    bool& flag_;
};

/** Why ticks are deleted, which decides what of them stays. */
enum class DeletionReason {
    /** They are older than history is kept: their anomalies and summaries go too. */
    Age,
    /** To save space: their anomalies stay, and so do summaries of them. */
    Space,
};

/**
 * Delete the ticks up to and including position `last`, packed or not. A block
 * that holds later ticks too is replaced by one without the deleted ticks. A block that cannot be
 * read goes once `last` is past every tick it could hold. The caller runs this in a transaction.
 * Returns why history summaries could not be kept up to date, if so; none that is wrong is ever used. When
 * ticks were deleted for space, some of them then have no summary.
 */
[[nodiscard]] std::optional<MaintenanceFailure> deleteTicksThrough(sqlite3* db, TickPosition last, DeletionReason reason);

/** Delete the summaries without ticks whose whole stretch is before `cutoffUtcMilliseconds`. Returns why it failed, if so. */
[[nodiscard]] std::optional<MaintenanceFailure> deleteTicklessSummariesBefore(sqlite3* db, std::int64_t cutoffUtcMilliseconds);

/** Delete a few of the oldest summaries without ticks. Returns whether there were any. */
[[nodiscard]] bool deleteOldestTicklessSummaries(sqlite3* db);

/** Delete a few of the oldest anomalies whose tick is gone. Returns whether there were any. */
[[nodiscard]] bool deleteOldestTicklessAnomalies(sqlite3* db);

/** How many ticks the size cap deletes at a time. */
constexpr std::int64_t DELETED_AT_ONCE = 256;
/** How many summaries, or anomalies, it deletes at a time once no more ticks can go. */
constexpr std::int64_t KEPT_ROWS_DELETED_AT_ONCE = 16;
/** A database no more than this over its cap is shrunk in one go, which takes a few deletions. */
constexpr std::uint64_t NEAR_CAP_BYTES = 128 * 1024;

/**
 * The position through which to delete the oldest `count` ticks, packed or not, or as many as there
 * are before the latest one, which always stays. Nothing when no tick may be deleted. A block that
 * cannot be read counts as `tickCount` ticks at the last position they could have.
 */
[[nodiscard]] std::optional<TickPosition> findLastOfOldest(sqlite3* db, std::int64_t count);

/** When the oldest tick was saved, packed or not, or nothing when there is none. */
[[nodiscard]] std::optional<std::int64_t> findFirstTickTime(sqlite3* db);

/**
 * When the latest tick was saved, packed or not, or nothing when there is none. Of a block that
 * cannot be read, only the time of its first tick is known.
 */
[[nodiscard]] std::optional<std::int64_t> findLastTickTime(sqlite3* db);

/** Delete the anomalies observed before `cutoffUtcMilliseconds` whose tick is gone, without unpacking any block. */
void deleteTicklessAnomaliesBefore(sqlite3* db, std::int64_t cutoffUtcMilliseconds);

/**
 * Whether the tick that `identity` was given to, saved at `tickUtc`, is in the database, packed or not.
 * A tick in a damaged block counts as not saved.
 */
[[nodiscard]] bool isTickSaved(sqlite3* db, const std::string& identity, Clock::time_point tickUtc);

[[nodiscard]] std::string newStoreId() {
    std::random_device source;
    constexpr char digits[] = "0123456789abcdef";
    std::string id;
    id.reserve(32);
    for (int index = 0; index < 32; ++index) id += digits[source() & 15];
    return id;
}

}  // namespace

SQLiteStore::SQLiteStore(const std::filesystem::path& path, std::uint64_t maxBytes,
    std::function<void(WriteStage)> writeCheckpoint)
    : maxBytes_(maxBytes), writeCheckpoint_(std::move(writeCheckpoint)) {
    if (maxBytes != 0 && maxBytes < 128 * 1024) {
        throw std::invalid_argument("SQLite size cap must be at least 128 KiB");
    }
    std::filesystem::create_directories(path.parent_path());
    if (sqlite3_open16(path.c_str(), &db_) != SQLITE_OK) {
        const int code = db_ != nullptr ? sqlite3_errcode(db_) : SQLITE_NOMEM;
        const std::string detail = db_ != nullptr ? sqlite3_errmsg(db_) : "open failed";
        sqlite3_close(db_);
        db_ = nullptr;
        throw SQLiteError(code, "Open SQLite database: " + detail);
    }
    try {
        execute(db_, ("PRAGMA busy_timeout=" + std::to_string(BUSY_TIMEOUT_MILLISECONDS) + ";").c_str());
        addIntactHeaderFunction(db_);
        // Checked before anything is changed.
        const std::int64_t formatVersion = readFormatVersion(db_);
        // Foreign keys are enforced once the schema is current: SQLite ignores the setting inside a
        // transaction, and replacing a table while they are enforced deletes what refers to it.
        execute(db_, "PRAGMA foreign_keys=OFF; PRAGMA auto_vacuum=INCREMENTAL;");
        // Write-ahead logging lets readers run beside the owner's commits. Normal sync can lose the last
        // commits on power loss but never corrupts the database.
        // A lock fails as an SQLite error above; an unsupported filesystem instead keeps the old mode.
        if (const std::string mode = journalMode(db_, "PRAGMA journal_mode=WAL"); mode != "wal") {
            throw SQLiteError(SQLITE_ERROR, "Unable to switch SQLite database to write-ahead logging; "
                "journal mode remains " + mode);
        }
        execute(db_, ("PRAGMA synchronous=NORMAL; PRAGMA journal_size_limit=" +
            std::to_string(WAL_SIZE_LIMIT_BYTES) + ";").c_str());
        // Takes the place of SQLite's automatic checkpoint.
        sqlite3_wal_hook(db_, finishCommit, this);
        execute(db_, "BEGIN IMMEDIATE");
        execute(db_, "CREATE TABLE IF NOT EXISTS ticks ("
            "id INTEGER PRIMARY KEY AUTOINCREMENT, utc_ms INTEGER NOT NULL, system_utc_ms INTEGER,"
            "cpu_percent REAL, memory_used_bytes INTEGER, memory_available_bytes INTEGER,"
            "process_utc_ms INTEGER);");
        execute(db_, "CREATE INDEX IF NOT EXISTS ticks_utc ON ticks(utc_ms,id);");
        if (!hasColumn(db_, "ticks", "replay_identity")) execute(db_, "ALTER TABLE ticks ADD COLUMN replay_identity TEXT");
        execute(db_, "CREATE UNIQUE INDEX IF NOT EXISTS ticks_identity ON ticks(replay_identity)");
        execute(db_, "CREATE TABLE IF NOT EXISTS tick_process_groups ("
            "tick_id INTEGER NOT NULL REFERENCES ticks(id) ON DELETE CASCADE,"
            "group_order INTEGER NOT NULL, group_name TEXT NOT NULL, cpu_percent REAL,"
            "working_set_bytes INTEGER NOT NULL, private_bytes INTEGER NOT NULL,"
            "process_count INTEGER NOT NULL, PRIMARY KEY(tick_id,group_order));");
        addMeasuredProcessCount(db_, "tick_process_groups");
        execute(db_, "CREATE TABLE IF NOT EXISTS anomalies " ANOMALY_TABLE_DEFINITION);
        detachAnomaliesFromTicks(db_);
        execute(db_, "CREATE INDEX IF NOT EXISTS anomalies_tick ON anomalies(tick_id);");
        execute(db_, "CREATE TABLE IF NOT EXISTS anomaly_process_context ("
            "anomaly_id INTEGER PRIMARY KEY REFERENCES anomalies(id) ON DELETE CASCADE,"
            "sampled_utc_ms INTEGER NOT NULL);");
        execute(db_, "CREATE TABLE IF NOT EXISTS anomaly_process_groups ("
            "anomaly_id INTEGER NOT NULL REFERENCES anomalies(id) ON DELETE CASCADE,"
            "group_order INTEGER NOT NULL, group_name TEXT NOT NULL, cpu_percent REAL,"
            "working_set_bytes INTEGER NOT NULL, private_bytes INTEGER NOT NULL,"
            "process_count INTEGER NOT NULL, PRIMARY KEY(anomaly_id,group_order));");
        addMeasuredProcessCount(db_, "anomaly_process_groups");
        // Gaps are rare, so they are read without an index, which also keeps the smallest size cap usable.
        execute(db_, "CREATE TABLE IF NOT EXISTS monitoring_gaps ("
            "id INTEGER PRIMARY KEY AUTOINCREMENT, start_utc_ms INTEGER NOT NULL, end_utc_ms INTEGER NOT NULL,"
            "cause INTEGER NOT NULL);");
        execute(db_, "CREATE TABLE IF NOT EXISTS metadata(key TEXT PRIMARY KEY, value TEXT NOT NULL) WITHOUT ROWID;");
        bool hasRowIdMetadata = false;
        {
            Statement schema(db_, "SELECT sql FROM sqlite_master WHERE name='metadata'");
            if (schema.stepRow()) {
                const std::string sql = reinterpret_cast<const char*>(sqlite3_column_text(schema.get(), 0));
                hasRowIdMetadata = sql.find("WITHOUT ROWID") == std::string::npos;
            }
        }
        if (hasRowIdMetadata) {
            execute(db_, "CREATE TABLE metadata_compact(key TEXT PRIMARY KEY,value TEXT NOT NULL) WITHOUT ROWID;"
                "INSERT INTO metadata_compact SELECT key,value FROM metadata; DROP TABLE metadata;"
                "ALTER TABLE metadata_compact RENAME TO metadata;");
        }
        if (std::optional<std::string> existingId = readStoreId(db_)) {
            storeId_ = std::move(*existingId);
        } else {
            storeId_ = newStoreId();
            Statement insertId(db_, "INSERT INTO metadata(key,value) VALUES('store_id',?1)");
            insertId.bind(1, storeId_);
            insertId.stepDone();
        }
        if (formatVersion != DATABASE_FORMAT_VERSION) {
            execute(db_, ("PRAGMA user_version=" + std::to_string(DATABASE_FORMAT_VERSION)).c_str());
        }
        execute(db_, "COMMIT");
        execute(db_, "PRAGMA foreign_keys=ON");
        execute(db_, "PRAGMA incremental_vacuum");
        if (maxBytes_ != 0) {
            const std::uint64_t pages = maxBytes_ / static_cast<std::uint64_t>(scalar(db_, "PRAGMA page_size;"));
            const std::string cap = "PRAGMA max_page_count=" + std::to_string(pages) + ";";
            execute(db_, cap.c_str());
            if (static_cast<std::uint64_t>(scalar(db_, "PRAGMA max_page_count;")) < pages) {
                throw std::runtime_error("Unable to configure SQLite size cap");
            }
        }
    } catch (...) {
        sqlite3_close(db_);
        db_ = nullptr;
        throw;
    }
}

SQLiteStore::~SQLiteStore() { sqlite3_close(db_); }

void SQLiteStore::writeTick(
    Clock::time_point tickUtc,
    const std::optional<telemetry::SystemSample>& system,
    const std::optional<telemetry::ProcessGroupSnapshot>& processContext,
    const std::vector<attribution::AnomalyEvent>& anomalies, const std::optional<MonitoringGap>& gap) {
    const WriteResult result = saveTick(newStoreId(), tickUtc, system, processContext, anomalies, gap);
    if (result.outcome != CommitOutcome::Committed) throw std::runtime_error(result.error);
}

WriteResult SQLiteStore::saveTick(const std::string& identity, Clock::time_point tickUtc,
    const std::optional<telemetry::SystemSample>& system,
    const std::optional<telemetry::ProcessGroupSnapshot>& processContext,
    const std::vector<attribution::AnomalyEvent>& anomalies, const std::optional<MonitoringGap>& gap) {
    WriteResult result;
    try {
        if (identity.empty()) throw std::invalid_argument("Tick identity must not be empty");
        if (isTickSaved(db_, identity, tickUtc)) {
            result.outcome = CommitOutcome::Committed;
        } else {
            std::uint64_t estimatedBytes = 512 + 128 * anomalies.size();
            if (processContext) {
                for (const telemetry::ProcessGroup& group : processContext->groups) {
                    estimatedBytes += 128 + group.name.size() * 4;
                }
            }
            for (const attribution::AnomalyEvent& anomaly : anomalies) {
                if (!anomaly.processContext) continue;
                for (const telemetry::ProcessGroup& group : anomaly.processContext->groups) {
                    estimatedBytes += 128 + group.name.size() * 4;
                }
            }
            if (maxBytes_ != 0 && estimatedBytes > maxBytes_ / 2) {
                throw std::runtime_error("A single tick is too large for the SQLite size cap");
            }
            for (;;) {
                try {
                    inTransaction(db_, [&] {
                        writeTickOnce(identity, tickUtc, system, processContext, anomalies, gap);
                        if (writeCheckpoint_) writeCheckpoint_(WriteStage::BeforeCommit);
                    });
                    break;
                } catch (const SqliteError& error) {
                    // A full database makes room by removing the oldest ticks, then tries again.
                    if (error.code() != SQLITE_FULL || deleteOldest(SpaceFor::Save) != SpaceMade::Some) throw;
                }
            }
            result.outcome = CommitOutcome::Committed;
            // After the clock moved backwards, a new tick can precede those that packing has dealt with.
            packFrom_ = std::min(packFrom_, std::pair{millis(tickUtc), INT64_MIN});
            if (writeCheckpoint_) writeCheckpoint_(WriteStage::AfterCommit);
        }
    } catch (const std::exception& error) {
        result.error = error.what();
        // Cleanup and receipt reads can replace SQLite's connection error state.
        // The exception captured the code at the failing operation.
        if (const auto* sqliteError = dynamic_cast<const SQLiteError*>(&error)) {
            result.code = sqliteError->code();
        }
        try {
            // A failed COMMIT may still have committed. Reconcile the receipt before publishing.
            if (sqlite3_get_autocommit(db_) == 0) throw std::runtime_error("Rollback unresolved");
            result.outcome = isTickSaved(db_, identity, tickUtc) ? CommitOutcome::Committed : CommitOutcome::Uncommitted;
        } catch (...) {
            result.outcome = CommitOutcome::Unresolved;
        }
    }
    if (result.outcome != CommitOutcome::Committed) return result;
    try {
        if (writeCheckpoint_) writeCheckpoint_(WriteStage::Maintenance);
        shrinkBriefly();
    } catch (const std::exception& error) {
        result.maintenanceError = error.what();
        if (const auto* sqliteError = dynamic_cast<const SQLiteError*>(&error)) {
            result.maintenanceCode = sqliteError->code();
        }
    }
    return result;
}

void SQLiteStore::writeTickOnce(
    const std::string& identity, Clock::time_point tickUtc,
    const std::optional<telemetry::SystemSample>& system,
    const std::optional<telemetry::ProcessGroupSnapshot>& processContext,
    const std::vector<attribution::AnomalyEvent>& anomalies, const std::optional<MonitoringGap>& gap) {
        Statement tick(db_, "INSERT INTO ticks(utc_ms,system_utc_ms,cpu_percent,memory_used_bytes,"
            "memory_available_bytes,process_utc_ms,replay_identity) VALUES(?1,?2,?3,?4,?5,?6,?7)");
        tick.bind(1, millis(tickUtc));
        if (system) {
            tick.bind(2, millis(system->utcTimestamp));
            tick.bind(3, system->cpuUsagePercent);
            tick.bind(4, static_cast<std::int64_t>(system->memoryUsedBytes));
            tick.bind(5, static_cast<std::int64_t>(system->memoryAvailableBytes));
        }
        if (processContext) tick.bind(6, millis(processContext->time.utc));
        tick.bind(7, identity);
        tick.stepDone();
        const std::int64_t tickId = sqlite3_last_insert_rowid(db_);
        Statement processGroup(db_, "INSERT INTO tick_process_groups(tick_id,group_order,"
            PROCESS_GROUP_COLUMNS ") VALUES(?1,?2,?3,?4,?5,?6,?7,?8)");
        if (processContext) {
            for (std::size_t index = 0; index < processContext->groups.size(); ++index) {
                bindProcessGroup(processGroup, tickId, index, processContext->groups[index]);
            }
        }
        Statement event(db_, "INSERT INTO anomalies(tick_id,event_type,state,value,occurred_utc_ms,"
            "observed_utc_ms) VALUES(?1,?2,?3,?4,?5,?6)");
        Statement context(db_, "INSERT INTO anomaly_process_context VALUES(?1,?2)");
        Statement group(db_, "INSERT INTO anomaly_process_groups(anomaly_id,group_order,"
            PROCESS_GROUP_COLUMNS ") VALUES(?1,?2,?3,?4,?5,?6,?7,?8)");
        for (const attribution::AnomalyEvent& item : anomalies) {
            const auto elapsed = item.observedAt.steady - item.detection.timestamp;
            const auto occurred = item.detection.occurredAtUtc.value_or(
                item.observedAt.utc - std::chrono::duration_cast<Clock::duration>(elapsed));
            event.bind(1, tickId);
            event.bind(2, static_cast<std::int64_t>(item.detection.type));
            event.bind(3, static_cast<std::int64_t>(item.detection.state));
            event.bind(4, item.detection.value);
            event.bind(5, millis(occurred));
            event.bind(6, millis(item.observedAt.utc));
            event.stepDone();
            if (item.processContext) {
                const std::int64_t anomalyId = sqlite3_last_insert_rowid(db_);
                context.bind(1, anomalyId);
                context.bind(2, millis(item.processContext->sampledAt.utc));
                context.stepDone();
                context.reset();
                for (std::size_t index = 0; index < item.processContext->groups.size(); ++index) {
                    bindProcessGroup(group, anomalyId, index, item.processContext->groups[index]);
                }
            }
            event.reset();
        }
        if (gap) insertRecordedGap(db_, millis(gap->start), millis(gap->end), gap->cause);
}

void SQLiteStore::recordOwnerStart(Clock::time_point now) {
    inTransaction(db_, [&] {
        const std::int64_t started = millis(now);
        const std::optional<std::int64_t> recordedSince = readMetadataInteger(db_, GAPS_RECORDED_SINCE);
        if (!recordedSince) {
            // Gap tracking begins here; history saved before it is never given gaps.
            writeMetadataInteger(db_, GAPS_RECORDED_SINCE, started);
        } else {
            const std::int64_t last = findLastTickTime(db_).value_or(INT64_MIN);
            insertRecordedGap(db_, last, started, readMetadataInteger(db_, CLEAN_STOP_UTC_MS)
                ? GapCause::OwnerStopped : GapCause::OwnerInterrupted);
        }
        // This owner has not stopped; only its own clean stop can record one.
        deleteMetadata(db_, CLEAN_STOP_UTC_MS);
    });
}

void SQLiteStore::recordCleanStop(Clock::time_point now) {
    writeMetadataInteger(db_, CLEAN_STOP_UTC_MS, millis(now));
}

void SQLiteStore::forgetGapsBefore(std::int64_t cutoffUtcMilliseconds) {
    Statement remove(db_, "DELETE FROM monitoring_gaps WHERE end_utc_ms<=?1");
    remove.bind(1, cutoffUtcMilliseconds);
    remove.stepDone();
    Statement clip(db_, "UPDATE monitoring_gaps SET start_utc_ms=?1 WHERE start_utc_ms<?1");
    clip.bind(1, cutoffUtcMilliseconds);
    clip.stepDone();
    if (const auto recordedSince = readMetadataInteger(db_, GAPS_RECORDED_SINCE);
            recordedSince && *recordedSince < cutoffUtcMilliseconds) {
        writeMetadataInteger(db_, GAPS_RECORDED_SINCE, cutoffUtcMilliseconds);
    }
}

void SQLiteStore::pruneBefore(Clock::time_point cutoff) {
    std::optional<MaintenanceFailure> summaryFailure;
    inTransaction(db_, [&] {
        summaryFailure = deleteTicksThrough(db_, {millis(cutoff) - 1, INT64_MAX}, DeletionReason::Age);
        // What no longer has a tick goes by its own time.
        deleteTicklessAnomaliesBefore(db_, millis(cutoff));
        const auto failureToDelete = deleteTicklessSummariesBefore(db_, millis(cutoff));
        if (!summaryFailure) summaryFailure = failureToDelete;
        forgetGapsBefore(millis(cutoff));
        forgetDeletedDetailBefore(db_, millis(cutoff));
    });
    noteSummaryFailure(std::move(summaryFailure));
    execute(db_, "PRAGMA incremental_vacuum;");
}

void SQLiteStore::noteSummaryFailure(std::optional<MaintenanceFailure> failure) {
    if (!failure) return;
    summaryFailure_ = std::move(failure);
    hasMissedSummaries_ = true;
}

SQLiteStore::SpaceMade SQLiteStore::deleteOldest(SpaceFor purpose, const std::function<bool()>& shouldStop) {
    /** Thrown to keep ticks that could not be summarized. */
    struct NotSummarized {};
    bool isDeleted = false;
    std::optional<MaintenanceFailure> summaryFailure;
    std::optional<NoLockWait> noLockWait;
    std::optional<FlagCleared> quickCommit;
    if (shouldStop) {
        noLockWait.emplace(db_);
        quickCommit.emplace(canCommitEmptyLog_);
    }
    try {
        inTransaction(db_, [&] {
            const StopCondition stop(db_, shouldStop);
            if (const std::optional<TickPosition> last = findLastOfOldest(db_, DELETED_AT_ONCE)) {
                summaryFailure = deleteTicksThrough(db_, *last, DeletionReason::Space);
                // Only a save may cost ticks that leave nothing behind.
                if (summaryFailure && purpose == SpaceFor::Limit) throw NotSummarized{};
                isDeleted = true;
            } else {
                // Gaps always stay: all there ever are take hardly any space.
                isDeleted = deleteOldestTicklessSummaries(db_) || deleteOldestTicklessAnomalies(db_);
            }
        });
    } catch (const NotSummarized&) {
    }
    const bool isRefused = summaryFailure && !isDeleted;
    noteSummaryFailure(std::move(summaryFailure));
    if (!isDeleted) return isRefused ? SpaceMade::NotYet : SpaceMade::None;
    // Deleting from blocks may have passed the cap for a moment. Left in the file, the space it freed
    // would still count as used, and `shrinkOnce` would delete more than it needs to.
    execute(db_, "PRAGMA incremental_vacuum;");
    return SpaceMade::Some;
}

std::uint64_t SQLiteStore::allocatedBytes() const {
    const std::int64_t pages = scalar(db_, "PRAGMA page_count;");
    const std::int64_t pageSize = scalar(db_, "PRAGMA page_size;");
    return static_cast<std::uint64_t>(pages * pageSize);
}

bool SQLiteStore::isOverCap() const { return maxBytes_ != 0 && allocatedBytes() > maxBytes_; }

void SQLiteStore::shrinkBriefly() {
    const bool isNearCap = allocatedBytes() <= maxBytes_ + NEAR_CAP_BYTES;
    while (shrinkOnce() && isNearCap) {}
}

bool SQLiteStore::shrinkOnce(const std::function<bool()>& shouldStop) {
    if (maxBytes_ == 0) return false;
    bool canGoOn = false;
    if (isOverCap()) {
        const SpaceMade made = deleteOldest(SpaceFor::Limit, shouldStop);
        if (made == SpaceMade::None) throw SizeCapTooSmall("SQLite size cap cannot hold the latest tick");
        canGoOn = made == SpaceMade::Some && isOverCap();
    }
    const std::uint64_t pages = maxBytes_ /
        static_cast<std::uint64_t>(scalar(db_, "PRAGMA page_size;"));
    // While the database is larger, SQLite takes that size instead, so it never grows.
    const std::string cap = "PRAGMA max_page_count=" + std::to_string(pages) + ";";
    execute(db_, cap.c_str());
    return canGoOn;
}

JournalSettings SQLiteStore::journalSettings() const {
    return {journalMode(db_, "PRAGMA journal_mode"),
        static_cast<Synchronous>(scalar(db_, "PRAGMA synchronous"))};
}

namespace {

/** Select columns read by readProcessGroup; groups saved before measured counts read as coverage unknown. */
[[nodiscard]] std::string processGroupQuery(sqlite3* db, const std::string& table, const char* owner) {
    const std::string measured = hasColumn(db, table, "measured_process_count") ? "measured_process_count" : "NULL";
    return "SELECT group_name,cpu_percent,working_set_bytes,private_bytes,process_count," + measured +
        " FROM " + table + " WHERE " + owner + "=?1 ORDER BY group_order";
}

[[nodiscard]] bool hasTable(sqlite3* db, const std::string& table) {
    Statement query(db, "SELECT count(*) FROM sqlite_master WHERE type='table' AND name=?1");
    query.bind(1, table);
    return query.stepRow() && sqlite3_column_int64(query.get(), 0) != 0;
}

/** Prepare a query of `table`, or nothing when an older database never had it: its rows read as none. */
[[nodiscard]] std::unique_ptr<Statement> prepareIfTableExists(sqlite3* db, const std::string& table,
    const std::string& sql) {
    return hasTable(db, table) ? std::make_unique<Statement>(db, sql.c_str()) : nullptr;
}

/** The captured process context of one saved anomaly; read-only connections may lack these tables. */
class AnomalyContextReader {
public:
    explicit AnomalyContextReader(sqlite3* db)
        : context_(prepareIfTableExists(db, "anomaly_process_context",
              "SELECT sampled_utc_ms FROM anomaly_process_context WHERE anomaly_id=?1")),
          groups_(prepareIfTableExists(db, "anomaly_process_groups",
              processGroupQuery(db, "anomaly_process_groups", "anomaly_id"))) {}

    void read(StoredAnomaly& stored) {
        if (!context_) return;
        context_->bind(1, stored.id);
        if (context_->stepRow()) {
            stored.processContext.emplace();
            stored.processContext->sampledAt.utc = fromMillis(sqlite3_column_int64(context_->get(), 0));
            if (groups_) {
                groups_->bind(1, stored.id);
                while (groups_->stepRow()) stored.processContext->groups.push_back(readProcessGroup(*groups_));
                groups_->reset();
            }
        }
        context_->reset();
    }

private:
    std::unique_ptr<Statement> context_;
    std::unique_ptr<Statement> groups_;
};

/** Read an anomaly row whose first six columns are id, type, state, value, occurred, observed. */
[[nodiscard]] StoredAnomaly readAnomalyRow(const Statement& statement) {
    sqlite3_stmt* const row = statement.get();
    return StoredAnomaly{
        .id = sqlite3_column_int64(row, 0),
        .type = static_cast<detection::EventType>(sqlite3_column_int(row, 1)),
        .state = static_cast<detection::EventState>(sqlite3_column_int(row, 2)),
        .value = sqlite3_column_double(row, 3),
        .occurredUtcMilliseconds = sqlite3_column_int64(row, 4),
        .observedUtcMilliseconds = sqlite3_column_int64(row, 5)};
}

/** Read a block's header from a row that has TICK_BLOCK_HEADER_COLUMNS in order from `column` on. */
[[nodiscard]] TickBlockHeader readTickBlockHeader(const Statement& statement, int column) {
    sqlite3_stmt* const row = statement.get();
    return {.firstUtcMilliseconds = sqlite3_column_int64(row, column), .tickCount = sqlite3_column_int64(row, column + 1),
        .formatVersion = sqlite3_column_int64(row, column + 2), .dataChecksum = sqlite3_column_int64(row, column + 3),
        .headerChecksum = sqlite3_column_int64(row, column + 4)};
}

/** What the block index says about one block. */
struct TickBlockEntry {
    std::int64_t id{};
    TickBlockHeader header;
};

/**
 * Give up reading packed history once `shouldStop` returns true, for each block: SQLite asks only as it works
 * itself, and next to unpacking a block or adding up a summary, loading one is hardly any work.
 */
void throwIfStopped(const std::function<bool()>* shouldStop) {
    if (shouldStop != nullptr && (*shouldStop)()) throw SQLiteError(SQLITE_INTERRUPT, "Unpacking history was stopped");
}

/** Reads packed ticks; a database without blocks has none. */
class TickBlockReader {
public:
    /** With `shouldStop`, which must outlive the reader, unpacking gives up once it returns true. */
    explicit TickBlockReader(sqlite3* db, const std::function<bool()>* shouldStop = nullptr)
        : db_(db), shouldStop_(shouldStop),
        header_(prepareIfTableExists(db, "tick_blocks",
            "SELECT " TICK_BLOCK_HEADER_COLUMNS " FROM tick_blocks WHERE id=?1")) {}

    /**
     * The blocks that may hold ticks at or after `fromUtcMilliseconds` and before `toUtcMilliseconds`,
     * in order of their first tick. Only as true as the headers: what is read from these blocks counts
     * for nothing until `checkHeaders` has returned for the same range.
     */
    [[nodiscard]] std::vector<TickBlockEntry> find(std::int64_t fromUtcMilliseconds, std::int64_t toUtcMilliseconds) const {
        std::vector<TickBlockEntry> found;
        if (!header_) return found;
        Statement entries = scanHeaders(" WHERE first_utc_ms>?1 AND first_utc_ms<?2");
        entries.bind(1, fromUtcMilliseconds - TICK_BLOCK_LENGTH.count());
        entries.bind(2, toUtcMilliseconds);
        while (entries.stepRow()) {
            found.push_back(readEntry(entries));
            if (!isIntact(found.back().header)) throwDamaged();
        }
        return found;
    }

    /**
     * Throws TickBlockError when any block's header is damaged, whatever the range: its ticks could belong
     * anywhere. So this reads every header, from the index alone. It throws too when other blocks than the
     * `foundCount` that `find` gave say they belong to the range.
     */
    void checkHeaders(std::int64_t fromUtcMilliseconds, std::int64_t toUtcMilliseconds, std::size_t foundCount) const {
        if (!header_) return;
        // Checked inside SQLite: handing thousands of headers over one by one takes twice as long.
        Statement count(db_, "SELECT count(*) FROM tick_blocks INDEXED BY tick_blocks_header "
            "WHERE (first_utc_ms>?1 AND first_utc_ms<?2) OR NOT " INTACT_HEADER_FUNCTION "(" TICK_BLOCK_HEADER_COLUMNS ")");
        count.bind(1, fromUtcMilliseconds - TICK_BLOCK_LENGTH.count());
        count.bind(2, toUtcMilliseconds);
        if (!count.stepRow() || std::cmp_not_equal(sqlite3_column_int64(count.get(), 0), foundCount)) throwDamaged();
    }

    /** The blocks whose index entries say they may hold a tick saved at `utcMilliseconds`, right or wrong. */
    [[nodiscard]] std::vector<TickBlockEntry> findUnverified(std::int64_t utcMilliseconds) const {
        std::vector<TickBlockEntry> found;
        if (!header_) return found;
        Statement entries = scanHeaders(" WHERE first_utc_ms>?1 AND first_utc_ms<=?2");
        entries.bind(1, utcMilliseconds - TICK_BLOCK_LENGTH.count());
        entries.bind(2, utcMilliseconds);
        while (entries.stepRow()) found.push_back(readEntry(entries));
        return found;
    }

    /**
     * The blocks whose age is known, in order of their first tick. The index and the row each hold
     * a block's header, so a block expires also when one of them is damaged. Nothing else tells its age: after
     * the clock moved backwards, a block packed later can hold earlier ticks. Reads of ticks use `find`.
     */
    [[nodiscard]] std::vector<TickBlockEntry> findDated() const {
        std::vector<TickBlockEntry> found;
        if (!header_) return found;
        Statement entries = scanHeaders();
        while (entries.stepRow()) {
            TickBlockEntry entry = readEntry(entries);
            if (!isIntact(entry.header)) entry.header = readRowHeader(entry.id);
            if (isIntact(entry.header)) found.push_back(entry);
        }
        std::ranges::stable_sort(found, {}, [](const TickBlockEntry& entry) { return entry.header.firstUtcMilliseconds; });
        return found;
    }

    /** The header in the row of block `id`, intact or not. One that is not intact when there is no such row. */
    [[nodiscard]] TickBlockHeader readRowHeader(std::int64_t id) const {
        Statement row(db_, "SELECT " TICK_BLOCK_HEADER_COLUMNS " FROM tick_blocks NOT INDEXED WHERE id=?1");
        row.bind(1, id);
        return row.stepRow() ? readTickBlockHeader(row, 0) : TickBlockHeader{};
    }

    /** Unpack a block that was found. Throws TickBlockError when it is unreadable. */
    [[nodiscard]] TickBlock read(const TickBlockEntry& entry) { return decodeTickBlock(load(entry)); }

    /** Read a block that was found without unpacking it. Throws TickBlockError when its record is damaged. */
    [[nodiscard]] EncodedTickBlock load(const TickBlockEntry& entry) {
        throwIfStopped(shouldStop_);
        header_->reset();
        header_->bind(1, entry.id);
        if (!header_->stepRow()) throwDamaged();
        EncodedTickBlock encoded{.header = readTickBlockHeader(*header_, 0)};
        // The index keeps its own copy, by which the block was found.
        if (encoded.header != entry.header) throwDamaged();
        // Straight into place: as a column of the query above, the data would be read and then copied.
        sqlite3_blob* opened = nullptr;
        const int result = sqlite3_blob_open(db_, "main", "tick_blocks", "data", entry.id, 0, &opened);
        const std::unique_ptr<sqlite3_blob, decltype(&sqlite3_blob_close)> data(opened, &sqlite3_blob_close);
        // What is there is not data at all.
        if (result == SQLITE_ERROR) throwDamaged();
        if (result != SQLITE_OK) throw SqliteError(db_, "open data");
        encoded.data.resize(static_cast<std::size_t>(sqlite3_blob_bytes(data.get())));
        if (sqlite3_blob_read(data.get(), encoded.data.data(), static_cast<int>(encoded.data.size()), 0) != SQLITE_OK) {
            throw SqliteError(db_, "read data");
        }
        return encoded;
    }

    /** As `read`, or nothing when the block is unreadable. Has at least one tick, as every saved block does. */
    [[nodiscard]] std::optional<TickBlock> readIfReadable(const TickBlockEntry& entry) {
        try {
            TickBlock block = read(entry);
            return block.ticks.empty() ? std::nullopt : std::optional(std::move(block));
        } catch (const TickBlockError&) {
            return std::nullopt;
        }
    }

private:
    /** The index entries of the blocks that `filter` selects, in order of their first tick, for `readEntry`. */
    [[nodiscard]] Statement scanHeaders(const std::string& filter = "") const {
        return Statement(db_, ("SELECT id," TICK_BLOCK_HEADER_COLUMNS " FROM tick_blocks INDEXED BY tick_blocks_header" +
            filter + " ORDER BY first_utc_ms").c_str());
    }
    [[nodiscard]] static TickBlockEntry readEntry(const Statement& entries) {
        return {sqlite3_column_int64(entries.get(), 0), readTickBlockHeader(entries, 1)};
    }
    [[noreturn]] static void throwDamaged() {
        throw TickBlockError(SQLITE_CORRUPT, "The record of a block of packed history is damaged");
    }

    sqlite3* db_;
    const std::function<bool()>* shouldStop_;
    std::unique_ptr<Statement> header_;
};

bool isTickSaved(sqlite3* db, const std::string& identity, Clock::time_point tickUtc) {
    Statement row(db, "SELECT id FROM ticks WHERE replay_identity=?1");
    row.bind(1, identity);
    if (row.stepRow()) return true;
    // A retry has its tick's time, so only blocks around that time can hold it. A tick just collected has none.
    TickBlockReader blocks(db);
    for (const TickBlockEntry& entry : blocks.findUnverified(millis(tickUtc))) {
        try {
            const TickBlock block = blocks.read(entry);
            if (std::ranges::find(block.ticks, identity, &PackedTick::replayIdentity) != block.ticks.end()) return true;
        } catch (const TickBlockError&) {
            // Old history that cannot be read must not stop new history from being saved, so a retried
            // tick that only this block holds is saved again. The blocks after it can still hold the tick.
        }
    }
    return false;
}

/** Comes after every tick. */
constexpr TickPosition END_OF_HISTORY{INT64_MAX, INT64_MAX};

[[nodiscard]] telemetry::SystemSample unpackSystemSample(const PackedSystemSample& sample) {
    return {.cpuUsagePercent = sample.cpuPercent,
        .memoryUsedBytes = static_cast<std::uint64_t>(sample.memoryUsedBytes),
        .memoryAvailableBytes = static_cast<std::uint64_t>(sample.memoryAvailableBytes),
        .utcTimestamp = fromMillis(sample.utcMilliseconds)};
}

/** Take `tick` out of its block, whose group names are `names`. Its anomalies are not in the block. */
[[nodiscard]] StoredTick unpackTick(const PackedTick& tick, const std::vector<std::string>& names) {
    StoredTick output{.id = tick.id, .utcMilliseconds = tick.utcMilliseconds};
    if (tick.system) output.system = unpackSystemSample(*tick.system);
    if (tick.processUtcMilliseconds) {
        output.processContext.emplace();
        output.processContext->time.utc = fromMillis(*tick.processUtcMilliseconds);
        for (const PackedProcessGroup& group : tick.groups) {
            output.processContext->groups.push_back({.name = text::fromUtf8(names[group.nameIndex]), .cpuUsagePercent = group.cpuPercent,
                .workingSetBytes = static_cast<std::uint64_t>(group.workingSetBytes),
                .privateBytes = static_cast<std::uint64_t>(group.privateBytes),
                .processCount = static_cast<std::size_t>(group.processCount),
                .measuredProcessCount = group.measuredProcessCount});
        }
    }
    return output;
}

/** A tick as its block holds it. It lasts until the PackedTickReader that gave it is asked for another. */
struct TakenTick {
    const PackedTick& tick;
    /** Of the tick's block. */
    const std::vector<std::string>& groupNames;
    /** Which of the blocks read it is in, counting from 0. */
    std::size_t block{};
};

/** Takes in one summary in place of the ticks it was made from. */
using SummarySink = std::function<void(const HistorySummary&)>;

/** An EncodedSummary's columns, in the order `readEncodedSummary` reads them. */
#define SUMMARY_COLUMNS "stretch_utc_ms,tick_count,format_version,checksum,data"

[[nodiscard]] EncodedSummary readEncodedSummary(const Statement& summaries) {
    sqlite3_stmt* const row = summaries.get();
    EncodedSummary summary{.stretchUtcMilliseconds = sqlite3_column_int64(row, 0), .tickCount = sqlite3_column_int64(row, 1),
        .formatVersion = sqlite3_column_int64(row, 2), .checksum = sqlite3_column_int64(row, 3)};
    const auto* data = static_cast<const std::byte*>(sqlite3_column_blob(row, 4));
    summary.data.assign(data, data + sqlite3_column_bytes(row, 4));
    return summary;
}

/** Add what of a stretch is in `[from, to)` to `spans`, which are in order and before it. */
void addStretch(std::vector<HistorySpan>& spans, std::int64_t stretchUtcMilliseconds, std::int64_t fromUtcMilliseconds,
    std::int64_t toUtcMilliseconds) {
    const HistorySpan span{fromMillis(std::max(stretchUtcMilliseconds, fromUtcMilliseconds)),
        fromMillis(std::min(stretchUtcMilliseconds + SUMMARY_STRETCH.count(), toUtcMilliseconds))};
    if (!spans.empty() && spans.back().end >= span.start) spans.back().end = span.end;
    else spans.push_back(span);
}

/** What of `spans`, which are in order and may overlap, is in `[from, to)` and in no monitoring gap. */
[[nodiscard]] std::vector<HistorySpan> leaveOutGaps(sqlite3* db, const std::vector<TimeSpan>& spans, std::int64_t fromUtcMilliseconds,
    std::int64_t toUtcMilliseconds) {
    std::vector<HistorySpan> recorded;
    std::vector<TimeSpan> gaps;
    // Gaps are few, and an older database has none.
    const auto rows = spans.empty() ? nullptr : prepareIfTableExists(db, "monitoring_gaps",
        "SELECT start_utc_ms,end_utc_ms FROM monitoring_gaps WHERE start_utc_ms<?1 AND end_utc_ms>?2 ORDER BY start_utc_ms");
    if (rows) {
        rows->bind(1, toUtcMilliseconds);
        rows->bind(2, fromUtcMilliseconds);
        while (rows->stepRow()) gaps.push_back({sqlite3_column_int64(rows->get(), 0), sqlite3_column_int64(rows->get(), 1)});
    }
    /** Everything before it is dealt with. */
    std::int64_t position = fromUtcMilliseconds;
    auto gap = gaps.begin();
    const auto addUntil = [&recorded, &position](std::int64_t end) {
        if (position >= end) return;
        if (!recorded.empty() && recorded.back().end == fromMillis(position)) recorded.back().end = fromMillis(end);
        else recorded.push_back({fromMillis(position), fromMillis(end)});
        position = end;
    };
    for (const TimeSpan& span : spans) {
        position = std::max(position, span.fromUtcMilliseconds);
        const std::int64_t end = std::min(span.toUtcMilliseconds, toUtcMilliseconds);
        for (; gap != gaps.end() && gap->fromUtcMilliseconds < end; ++gap) {
            addUntil(gap->fromUtcMilliseconds);
            position = std::max(position, gap->toUtcMilliseconds);
        }
        addUntil(end);
    }
    return recorded;
}

/**
 * The parts of `[from, to)` whose ticks were deleted for space, given the `stretches` of the summaries left of such ticks
 * there, in order. Each of these was recorded, if only in part. Of time without a summary only gaps tell whether it was,
 * and before gaps were recorded nothing does.
 */
[[nodiscard]] std::vector<HistorySpan> findDeletedDetail(sqlite3* db, const std::vector<std::int64_t>& stretches,
    std::int64_t fromUtcMilliseconds, std::int64_t toUtcMilliseconds) {
    const auto deletedFrom = readMetadataInteger(db, DETAIL_DELETED_FROM);
    const auto deletedUntil = readMetadataInteger(db, DETAIL_DELETED_UNTIL);
    std::vector<TimeSpan> spans;
    for (const std::int64_t stretch : stretches) {
        TimeSpan span{stretch, stretch + SUMMARY_STRETCH.count()};
        const auto isInside = [span](const std::optional<std::int64_t>& time) {
            return time && *time > span.fromUtcMilliseconds && *time < span.toUtcMilliseconds;
        };
        if (isInside(deletedFrom)) span.fromUtcMilliseconds = *deletedFrom;
        if (isInside(deletedUntil)) span.toUtcMilliseconds = *deletedUntil;
        spans.push_back(span);
    }
    const auto unsummarizedUntil = readMetadataInteger(db, DETAIL_UNSUMMARIZED_UNTIL);
    const auto gapsRecordedSince = readMetadataInteger(db, GAPS_RECORDED_SINCE);
    if (unsummarizedUntil && gapsRecordedSince && deletedFrom && deletedUntil) {
        spans.push_back({std::max(*deletedFrom, *gapsRecordedSince), std::min(*unsummarizedUntil, *deletedUntil)});
    }
    std::ranges::sort(spans, {}, &TimeSpan::fromUtcMilliseconds);
    return leaveOutGaps(db, spans, fromUtcMilliseconds, toUtcMilliseconds);
}

/**
 * Read the summaries of ticks deleted for space whose stretches overlap `[from, to)`, and return where in the range ticks
 * were deleted, as `findDeletedDetail` does. Gives `add` each summary whose whole stretch is in the range; of a
 * stretch that an end of the range cuts through, nothing tells which ticks were in it. Throws when one is damaged,
 * as nothing else has its answer.
 */
[[nodiscard]] std::vector<HistorySpan> readTicklessSummaries(sqlite3* db, std::int64_t fromUtcMilliseconds,
    std::int64_t toUtcMilliseconds, SummaryExtent extent, const std::function<bool()>* shouldStop, const SummarySink& add) {
    // An empty range overlaps nothing.
    if (fromUtcMilliseconds >= toUtcMilliseconds) return {};
    std::vector<std::int64_t> stretches;
    const auto summaries = prepareIfTableExists(db, "history_summaries", "SELECT " SUMMARY_COLUMNS " FROM history_summaries "
        "WHERE stretch_utc_ms>?1 AND stretch_utc_ms<?2 AND +block_id IS NULL ORDER BY stretch_utc_ms");
    if (!summaries) return findDeletedDetail(db, stretches, fromUtcMilliseconds, toUtcMilliseconds);
    const std::int64_t length = SUMMARY_STRETCH.count();
    summaries->bind(1, fromUtcMilliseconds - length);
    summaries->bind(2, toUtcMilliseconds);
    while (summaries->stepRow()) {
        throwIfStopped(shouldStop);
        const EncodedSummary encoded = readEncodedSummary(*summaries);
        const std::int64_t start = encoded.stretchUtcMilliseconds;
        stretches.push_back(start);
        if (start >= fromUtcMilliseconds && start + length <= toUtcMilliseconds) add(decodeSummary(encoded, extent));
    }
    return findDeletedDetail(db, stretches, fromUtcMilliseconds, toUtcMilliseconds);
}

/** Reads the summaries saved with blocks; a database without any has none. */
class SummaryReader {
public:
    explicit SummaryReader(sqlite3* db)
        : summaries_(prepareIfTableExists(db, "history_summaries",
              "SELECT " SUMMARY_COLUMNS " FROM history_summaries "
              "WHERE block_id=?1 AND block_checksum=?2 ORDER BY stretch_utc_ms")) {}

    /**
     * The summaries of the block `entry` describes, or nothing unless they can stand in for all its ticks in
     * `[from, to)`: they can be read, hold every tick once, and cover no time outside the range.
     */
    [[nodiscard]] std::vector<HistorySummary> readInPlaceOf(const TickBlockEntry& entry, std::int64_t fromUtcMilliseconds,
        std::int64_t toUtcMilliseconds, SummaryExtent extent) {
        std::vector<HistorySummary> summaries;
        std::int64_t missingTicks = entry.header.tickCount;
        for (const EncodedSummary& encoded : load(entry)) {
            if (encoded.stretchUtcMilliseconds < fromUtcMilliseconds) return {};
            if (encoded.stretchUtcMilliseconds > toUtcMilliseconds - SUMMARY_STRETCH.count()) return {};
            try {
                summaries.push_back(decodeSummary(encoded, extent));
            } catch (const SQLiteError&) {
                // Its ticks still have the answer.
                return {};
            }
            missingTicks -= encoded.tickCount;
        }
        return missingTicks == 0 ? std::move(summaries) : std::vector<HistorySummary>{};
    }

private:
    [[nodiscard]] std::vector<EncodedSummary> load(const TickBlockEntry& entry) {
        std::vector<EncodedSummary> output;
        if (!summaries_) return output;
        summaries_->reset();
        summaries_->bind(1, entry.id);
        summaries_->bind(2, entry.header.headerChecksum);
        while (summaries_->stepRow()) output.push_back(readEncodedSummary(*summaries_));
        return output;
    }

    std::unique_ptr<Statement> summaries_;
};

/** How many blocks a query of a whole range loads before it needs them, so that helpers have some to unpack. */
constexpr std::size_t BLOCKS_LOADED_AHEAD = 16;

/** Which packed ticks a PackedTickReader reads: those saved in `[from, to)` after the position `after`. */
struct PackedTickRange {
    std::int64_t fromUtcMilliseconds{};
    std::int64_t toUtcMilliseconds{};
    TickPosition after{INT64_MIN, 0};
    TickBlockExtent extent{};
    /** Whether all of them will be read, rather than some first ones: then blocks are unpacked ahead. */
    bool isReadToEnd{};
    /**
     * When not empty, blocks that hold no tick of these spans may be left out. The spans are in order of time,
     * and apart from each other. Ticks around them, from the same blocks, are still read.
     */
    std::vector<TimeSpan> wanted{};
};

/** Reads packed ticks in order, unpacking each block when its time comes or, to read all, a little before. */
class PackedTickReader {
public:
    /**
     * With `addSummary`, blocks whose summaries can stand in for them are given to it here and not read.
     * What it was given counts for nothing when this throws.
     */
    PackedTickReader(sqlite3* db, const PackedTickRange& range, const std::function<bool()>* shouldStop,
        const SummarySink& addSummary = {})
        : range_(range), blocks_(db, shouldStop),
          found_(blocks_.find(firstWanted(range), range.toUtcMilliseconds)),
          unpacker_(range.extent, range.isReadToEnd) {
        const std::size_t foundCount = found_.size();
        if (!range.wanted.empty()) leaveOutUnwanted();
        if (addSummary) takeSummaries(db, shouldStop, addSummary);
        // First, so that helpers unpack these while this thread checks every header, which takes a while.
        if (range.isReadToEnd) loadAhead(BLOCKS_LOADED_AHEAD);
        blocks_.checkHeaders(firstWanted(range), range.toUtcMilliseconds, foundCount);
    }

    /**
     * Take the next tick if it comes before `position`. Unpacks every block that could hold one that
     * does, and throws TickBlockError when such a block is unreadable.
     */
    [[nodiscard]] std::optional<TakenTick> takeBefore(TickPosition position) {
        leaveTakenTick();
        for (;;) {
            const auto earliest = std::ranges::min_element(unpacked_, {}, &UnpackedBlock::position);
            const bool hasTick = earliest != unpacked_.end();
            // A block that starts later than the next tick so far holds nothing that precedes it.
            const std::int64_t reached = hasTick ? std::min(position.first, earliest->position().first) : position.first;
            if (next_ < found_.size() && found_[next_].header.firstUtcMilliseconds <= reached) {
                unpackNextBlock();
                continue;
            }
            if (!hasTick || earliest->position() >= position) return std::nullopt;
            taken_ = static_cast<std::size_t>(earliest - unpacked_.begin());
            return TakenTick{earliest->contents.ticks[earliest->next], earliest->contents.groupNames, earliest->block};
        }
    }
    /** Whether `takeBefore`, which last gave nothing, has nothing more to give for any position. */
    [[nodiscard]] bool isAtEnd() const noexcept { return unpacked_.empty() && next_ == found_.size(); }

private:
    /** A block with ticks left to take: those from `next` to before `end`. */
    struct UnpackedBlock {
        TickBlock contents;
        /** Index into `found_`. */
        std::size_t block{};
        std::size_t next{};
        std::size_t end{};
        /** Of the next tick. */
        [[nodiscard]] TickPosition position() const { return {contents.ticks[next].utcMilliseconds, contents.ticks[next].id}; }
    };

    [[nodiscard]] static std::int64_t firstWanted(const PackedTickRange& range) {
        return std::max(range.fromUtcMilliseconds, range.after.first);
    }
    void leaveOutUnwanted() {
        std::erase_if(found_, [this](const TickBlockEntry& entry) {
            const std::int64_t first = entry.header.firstUtcMilliseconds;
            const auto next = std::ranges::upper_bound(range_.wanted, first, {}, &TimeSpan::toUtcMilliseconds);
            return next == range_.wanted.end() || next->fromUtcMilliseconds >= first + TICK_BLOCK_LENGTH.count();
        });
    }
    /** Give `addSummary` the summaries of every block that they can stand in for, and leave the other blocks to read. */
    void takeSummaries(sqlite3* db, const std::function<bool()>* shouldStop, const SummarySink& addSummary) {
        const SummaryExtent extent = range_.extent == TickBlockExtent::SystemSamples
            ? SummaryExtent::System : SummaryExtent::ProcessGroups;
        SummaryReader reader(db);
        std::vector<TickBlockEntry> unsummarized;
        for (const TickBlockEntry& entry : found_) {
            throwIfStopped(shouldStop);
            const std::vector<HistorySummary> summaries = reader.readInPlaceOf(entry, range_.fromUtcMilliseconds,
                range_.toUtcMilliseconds, extent);
            if (summaries.empty()) unsummarized.push_back(entry);
            for (const HistorySummary& summary : summaries) addSummary(summary);
        }
        found_ = std::move(unsummarized);
    }
    /** Have `count` blocks loaded, or those that are left. SQLite stays on this thread; only unpacking goes to others. */
    void loadAhead(std::size_t count) {
        while (unpacker_.size() < count && next_ + unpacker_.size() < found_.size()) {
            unpacker_.add(blocks_.load(found_[next_ + unpacker_.size()]));
        }
    }
    void leaveTakenTick() {
        if (!taken_) return;
        const auto block = unpacked_.begin() + static_cast<std::ptrdiff_t>(*taken_);
        if (++block->next == block->end) unpacked_.erase(block);
        taken_.reset();
    }
    void unpackNextBlock() {
        loadAhead(range_.isReadToEnd ? BLOCKS_LOADED_AHEAD : 1);
        UnpackedBlock unpacked{.contents = unpacker_.take(), .block = next_};
        ++next_;
        // Ticks are in order in their block, so those wanted are together.
        const std::vector<PackedTick>& ticks = unpacked.contents.ticks;
        const auto first = std::ranges::partition_point(ticks, [this](const PackedTick& tick) {
            return tick.utcMilliseconds < range_.fromUtcMilliseconds
                || TickPosition{tick.utcMilliseconds, tick.id} <= range_.after;
        });
        const auto last = std::partition_point(first, ticks.end(),
            [this](const PackedTick& tick) { return tick.utcMilliseconds < range_.toUtcMilliseconds; });
        unpacked.next = static_cast<std::size_t>(first - ticks.begin());
        unpacked.end = static_cast<std::size_t>(last - ticks.begin());
        if (first != last) unpacked_.push_back(std::move(unpacked));
    }

    PackedTickRange range_;
    TickBlockReader blocks_;
    /** In order of their first tick. They can overlap, because the clock can move backwards. */
    std::vector<TickBlockEntry> found_;
    /** Index into `found_` of the first block not unpacked yet. */
    std::size_t next_{};
    /** Has the blocks loaded so far from `next_` on. */
    TickBlockUnpacker unpacker_;
    /** More than one only where blocks overlap. */
    std::vector<UnpackedBlock> unpacked_;
    /** Index into `unpacked_` of the block whose next tick was taken, which is left only when another is asked for. */
    std::optional<std::size_t> taken_;
};

#define TICK_COLUMNS "id,utc_ms,system_utc_ms,cpu_percent,memory_used_bytes,memory_available_bytes,process_utc_ms"

/** The columns of TICK_COLUMNS, in order, and the one `gatherTicks` reads after them. */
struct TickColumn {
    enum : int { ID, UTC, SYSTEM_UTC, CPU, MEMORY_USED, MEMORY_AVAILABLE, PROCESS_UTC, REPLAY_IDENTITY };
};

/** The system sample of a row whose columns are TICK_COLUMNS, or nothing when the tick has none. */
[[nodiscard]] std::optional<telemetry::SystemSample> readSystemSample(const Statement& ticks) {
    using Column = TickColumn;
    const auto systemUtc = ticks.readOptionalInteger(Column::SYSTEM_UTC);
    if (!systemUtc) return std::nullopt;
    sqlite3_stmt* const row = ticks.get();
    return telemetry::SystemSample{
        .cpuUsagePercent = sqlite3_column_double(row, Column::CPU),
        .memoryUsedBytes = static_cast<std::uint64_t>(sqlite3_column_int64(row, Column::MEMORY_USED)),
        .memoryAvailableBytes = static_cast<std::uint64_t>(sqlite3_column_int64(row, Column::MEMORY_AVAILABLE)),
        .utcTimestamp = fromMillis(*systemUtc)};
}

/** Reads the rows of ticks that are not packed. Read-only connections may lack tables later versions added. */
class TickRowReader {
public:
    explicit TickRowReader(sqlite3* db)
        : groups_(prepareIfTableExists(db, "tick_process_groups", processGroupQuery(db, "tick_process_groups", "tick_id"))),
          legacyProcesses_(prepareIfTableExists(db, "process_samples",
              "SELECT pid,creation_time,image_name,cpu_percent,working_set_bytes,private_bytes "
              "FROM process_samples WHERE tick_id=?1 ORDER BY pid,creation_time")) {}

    /** Read the current row of `ticks`, whose columns are TICK_COLUMNS, and its process groups. */
    [[nodiscard]] StoredTick read(const Statement& ticks) {
        using Column = TickColumn;
        sqlite3_stmt* const row = ticks.get();
        StoredTick tick;
        tick.id = sqlite3_column_int64(row, Column::ID);
        tick.utcMilliseconds = sqlite3_column_int64(row, Column::UTC);
        tick.system = readSystemSample(ticks);
        if (const auto processUtc = ticks.readOptionalInteger(Column::PROCESS_UTC)) {
            tick.processContext.emplace();
            tick.processContext->time.utc = fromMillis(*processUtc);
            if (groups_) {
                groups_->bind(1, tick.id);
                while (groups_->stepRow()) tick.processContext->groups.push_back(readProcessGroup(*groups_));
                groups_->reset();
            }
            if (tick.processContext->groups.empty() && legacyProcesses_) readLegacyProcesses(tick);
        }
        return tick;
    }

private:
    /** Group the per-process rows an old version saved for `tick`, if any. */
    void readLegacyProcesses(StoredTick& tick) {
        telemetry::ProcessSnapshot legacy;
        legacy.time = tick.processContext->time;
        legacyProcesses_->bind(1, tick.id);
        while (legacyProcesses_->stepRow()) {
            sqlite3_stmt* const row = legacyProcesses_->get();
            telemetry::ProcessSample item;
            item.identity.processId = static_cast<std::uint32_t>(sqlite3_column_int64(row, 0));
            item.identity.creationTime = static_cast<std::uint64_t>(sqlite3_column_int64(row, 1));
            item.imageName = legacyProcesses_->readWideText(2);
            if (sqlite3_column_type(row, 3) != SQLITE_NULL) item.cpuUsagePercent = sqlite3_column_double(row, 3);
            item.workingSetBytes = static_cast<std::uint64_t>(sqlite3_column_int64(row, 4));
            item.privateBytes = static_cast<std::uint64_t>(sqlite3_column_int64(row, 5));
            legacy.processes.push_back(std::move(item));
        }
        legacyProcesses_->reset();
        if (!legacy.processes.empty()) *tick.processContext = telemetry::aggregateProcesses(legacy);
    }

    std::unique_ptr<Statement> groups_;
    std::unique_ptr<Statement> legacyProcesses_;
};

/**
 * Makes every read on a connection see the database as it was at the first one, so a tick packed in
 * between is neither missed nor read twice. Statements must be gone before it ends.
 */
class ReadSnapshot {
public:
    explicit ReadSnapshot(sqlite3* db) : db_(db) { execute(db, "BEGIN"); }
    ~ReadSnapshot() {
        // A failed read may have ended the transaction already.
        if (sqlite3_get_autocommit(db_) == 0) sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr);
    }
    ReadSnapshot(const ReadSnapshot&) = delete;
    ReadSnapshot& operator=(const ReadSnapshot&) = delete;

private:
    sqlite3* db_;
};

/** Read one page of ticks, packed or not, without writing, so it serves both the owner and read-only connections. */
[[nodiscard]] std::vector<StoredTick> readStoredTicks(sqlite3* db,
    Clock::time_point from, Clock::time_point to, TickPosition after, std::int64_t limit,
    const std::function<bool()>* shouldStop = nullptr) {
    std::vector<StoredTick> output;
    const ReadSnapshot snapshot(db);
    Statement ticks(db, "SELECT " TICK_COLUMNS " FROM ticks WHERE utc_ms>=?1 AND utc_ms<?2 "
        "AND (utc_ms>?3 OR (utc_ms=?3 AND id>?4)) ORDER BY utc_ms,id LIMIT ?5");
    ticks.bind(1, millis(from));
    ticks.bind(2, millis(to));
    ticks.bind(3, after.first);
    ticks.bind(4, after.second);
    ticks.bind(5, limit);
    TickRowReader rows(db);
    PackedTickReader packedTicks(db, {.fromUtcMilliseconds = millis(from), .toUtcMilliseconds = millis(to),
        .after = after, .extent = TickBlockExtent::ProcessGroups}, shouldStop);
    Statement anomalies(db, "SELECT id,event_type,state,value,occurred_utc_ms,observed_utc_ms "
        "FROM anomalies WHERE tick_id=?1 ORDER BY id");
    AnomalyContextReader context(db);
    bool hasRow = ticks.stepRow();
    // As in SQLite, a negative limit means none.
    while (limit < 0 || std::cmp_less(output.size(), limit)) {
        const TickPosition row = hasRow
            ? TickPosition{sqlite3_column_int64(ticks.get(), TickColumn::UTC), sqlite3_column_int64(ticks.get(), TickColumn::ID)}
            : END_OF_HISTORY;
        if (const auto packed = packedTicks.takeBefore(row)) {
            output.push_back(unpackTick(packed->tick, packed->groupNames));
        } else if (hasRow) {
            output.push_back(rows.read(ticks));
            hasRow = ticks.stepRow();
        } else {
            break;
        }
        StoredTick& tick = output.back();
        anomalies.bind(1, tick.id);
        while (anomalies.stepRow()) {
            tick.anomalies.push_back(readAnomalyRow(anomalies));
            context.read(tick.anomalies.back());
        }
        anomalies.reset();
    }
    return output;
}

/**
 * A condition on `ticks` that keeps those with per-process rows from an old version out of blocks, which
 * hold process groups only. It is empty for a database without such rows.
 */
[[nodiscard]] std::string packableCondition(sqlite3* db) {
    if (!hasTable(db, "process_samples")) return "";
    return " AND NOT EXISTS (SELECT 1 FROM process_samples p WHERE p.tick_id=ticks.id)";
}

/** An expression on `tick_blocks` that tells whether a block lacks summaries of some of its ticks. */
[[nodiscard]] std::string unsummarizedCondition(sqlite3* db) {
    if (!hasTable(db, "history_summaries")) return "1";
    return "tick_count<>(SELECT coalesce(sum(s.tick_count),0) FROM history_summaries s "
        "WHERE s.block_id=tick_blocks.id AND s.block_checksum=tick_blocks.header_checksum)";
}

/** Gather into one block the ticks that have rows and meet `condition`, in which ?1 is `first` and ?2 is `second`. */
[[nodiscard]] TickBlock gatherTicks(sqlite3* db, const std::string& condition, std::int64_t first, std::int64_t second) {
    TickBlock block;
    std::unordered_map<std::string, std::uint32_t> names;
    Statement ticks(db, ("SELECT " TICK_COLUMNS ",replay_identity FROM ticks WHERE " + condition + " ORDER BY utc_ms,id").c_str());
    ticks.bind(1, first);
    ticks.bind(2, second);
    Statement groups(db, "SELECT " PROCESS_GROUP_COLUMNS " FROM tick_process_groups WHERE tick_id=?1 ORDER BY group_order");
    while (ticks.stepRow()) {
        sqlite3_stmt* const row = ticks.get();
        PackedTick tick{.id = sqlite3_column_int64(row, TickColumn::ID),
            .utcMilliseconds = sqlite3_column_int64(row, TickColumn::UTC)};
        if (const auto systemUtc = ticks.readOptionalInteger(TickColumn::SYSTEM_UTC)) {
            tick.system = PackedSystemSample{*systemUtc, sqlite3_column_double(row, TickColumn::CPU),
                sqlite3_column_int64(row, TickColumn::MEMORY_USED), sqlite3_column_int64(row, TickColumn::MEMORY_AVAILABLE)};
        }
        tick.processUtcMilliseconds = ticks.readOptionalInteger(TickColumn::PROCESS_UTC);
        if (sqlite3_column_type(row, TickColumn::REPLAY_IDENTITY) != SQLITE_NULL) {
            tick.replayIdentity = ticks.readText(TickColumn::REPLAY_IDENTITY);
        }
        if (tick.processUtcMilliseconds) groups.bind(1, tick.id);
        while (tick.processUtcMilliseconds && groups.stepRow()) {
            using Column = ProcessGroupColumn;
            sqlite3_stmt* const groupRow = groups.get();
            const auto [name, isNew] = names.try_emplace(groups.readText(Column::NAME), static_cast<std::uint32_t>(names.size()));
            if (isNew) block.groupNames.push_back(name->first);
            tick.groups.push_back({.nameIndex = name->second, .cpuPercent = groups.readOptionalNumber(Column::CPU),
                .workingSetBytes = sqlite3_column_int64(groupRow, Column::WORKING_SET),
                .privateBytes = sqlite3_column_int64(groupRow, Column::PRIVATE),
                .processCount = sqlite3_column_int64(groupRow, Column::MEMBERS),
                .measuredProcessCount = groups.readOptionalInteger(Column::MEASURED)});
        }
        groups.reset();
        block.ticks.push_back(std::move(tick));
    }
    return block;
}

/** Create the tables of blocks that do not exist yet. */
void createBlockTables(sqlite3* db) {
    execute(db, "CREATE TABLE IF NOT EXISTS tick_blocks ("
        "id INTEGER PRIMARY KEY, first_utc_ms INTEGER NOT NULL, tick_count INTEGER NOT NULL,"
        "format_version INTEGER NOT NULL, data_checksum INTEGER NOT NULL, header_checksum INTEGER NOT NULL,"
        "data BLOB NOT NULL);"
        // Holds whole headers, so a read can check every block's without touching the table.
        "CREATE INDEX IF NOT EXISTS tick_blocks_header ON tick_blocks(" TICK_BLOCK_HEADER_COLUMNS ");"
        // The packed ticks that have anomalies, so that finding these never needs unpacking.
        "CREATE TABLE IF NOT EXISTS packed_anomaly_ticks (tick_id INTEGER PRIMARY KEY, block_id INTEGER NOT NULL);"
        "CREATE INDEX IF NOT EXISTS packed_anomaly_ticks_block ON packed_anomaly_ticks(block_id);");
}

/** Create the table of history summaries if it does not exist yet. */
void createSummaryTable(sqlite3* db) {
    // The checksum, of the block's header, tells a block's summaries from those left behind when it was cut, or
    // deleted and its id used again: an older version does not know this table, and deleting them can fail.
    // Both are null in the summary of ticks that were deleted for space, which are in no block. A stretch has one at
    // most, unless one is damaged.
    execute(db, "CREATE TABLE IF NOT EXISTS history_summaries ("
        "id INTEGER PRIMARY KEY, stretch_utc_ms INTEGER NOT NULL, tick_count INTEGER NOT NULL,"
        "block_id INTEGER, block_checksum INTEGER, format_version INTEGER NOT NULL, checksum INTEGER NOT NULL,"
        "data BLOB NOT NULL);"
        "CREATE INDEX IF NOT EXISTS history_summaries_block ON history_summaries(block_id);"
        // Finds those without ticks by time.
        "CREATE INDEX IF NOT EXISTS history_summaries_stretch ON history_summaries(stretch_utc_ms,block_id);");
}

/** Bind `header` to the first five parameters, in the order of TICK_BLOCK_HEADER_COLUMNS. */
void bindHeader(Statement& statement, const TickBlockHeader& header) {
    statement.bind(1, header.firstUtcMilliseconds);
    statement.bind(2, header.tickCount);
    statement.bind(3, header.formatVersion);
    statement.bind(4, header.dataChecksum);
    statement.bind(5, header.headerChecksum);
}

/** Save `block` as a new block, or as block `id`, which must not exist. Returns its id. */
std::int64_t insertTickBlock(sqlite3* db, const EncodedTickBlock& block, std::optional<std::int64_t> id = std::nullopt) {
    Statement insert(db, "INSERT INTO tick_blocks(" TICK_BLOCK_HEADER_COLUMNS ",data,id) VALUES(?1,?2,?3,?4,?5,?6,?7)");
    bindHeader(insert, block.header);
    insert.bind(6, std::span(block.data));
    if (id) insert.bind(7, *id);
    insert.stepDone();
    return id.value_or(sqlite3_last_insert_rowid(db));
}

[[nodiscard]] std::vector<EncodedSummary> encodeSummaries(const TickBlock& block) {
    std::vector<EncodedSummary> encoded;
    for (const HistorySummary& summary : summarizeHistory(block)) encoded.push_back(encodeSummary(summary));
    return encoded;
}

/** Save `summaries` as those of the block `entry` describes, or as those of ticks that are gone. */
void insertSummaries(sqlite3* db, const std::optional<TickBlockEntry>& entry, const std::vector<EncodedSummary>& summaries) {
    Statement insert(db, "INSERT INTO history_summaries(stretch_utc_ms,tick_count,block_id,block_checksum,"
        "format_version,checksum,data) VALUES(?1,?2,?3,?4,?5,?6,?7)");
    for (const EncodedSummary& summary : summaries) {
        insert.bind(1, summary.stretchUtcMilliseconds);
        insert.bind(2, summary.tickCount);
        if (entry) {
            insert.bind(3, entry->id);
            insert.bind(4, entry->header.headerChecksum);
        }
        insert.bind(5, summary.formatVersion);
        insert.bind(6, summary.checksum);
        insert.bind(7, std::span(summary.data));
        insert.stepDone();
        insert.reset();
    }
}

/**
 * Do `work` on history summaries within the caller's transaction. When it fails, undo it and return why: ticks
 * have every answer that summaries have, so the transaction can go on without. Throws when the failure ended
 * the transaction too.
 */
template<class Work>
[[nodiscard]] std::optional<MaintenanceFailure> tryOnSummaries(sqlite3* db, const Work& work) {
    std::optional<MaintenanceFailure> failure;
    execute(db, "SAVEPOINT summaries");
    try {
        work();
    } catch (const std::exception& error) {
        if (sqlite3_get_autocommit(db) != 0) throw;
        const auto* sqliteError = dynamic_cast<const SQLiteError*>(&error);
        // Told to stop, which is no failure.
        if (sqliteError != nullptr && sqliteError->code() == SQLITE_INTERRUPT) throw;
        failure = MaintenanceFailure{error.what(), sqliteError ? std::optional(sqliteError->code()) : std::nullopt};
        execute(db, "ROLLBACK TO summaries");
    }
    execute(db, "RELEASE summaries");
    return failure;
}

/** Save `summary`, of ticks that are about to go or gone, together with what is kept of its stretch already. */
void keepSummary(sqlite3* db, HistorySummary summary) {
    std::vector<std::int64_t> merged;
    {
        Statement kept(db, "SELECT " SUMMARY_COLUMNS ",id FROM history_summaries WHERE stretch_utc_ms=?1 AND +block_id IS NULL");
        kept.bind(1, summary.stretchUtcMilliseconds);
        while (kept.stepRow()) {
            try {
                addToSummary(summary, decodeSummary(readEncodedSummary(kept), SummaryExtent::ProcessGroups));
                merged.push_back(sqlite3_column_int64(kept.get(), 5));
            } catch (const SQLiteError& error) {
                // One that cannot be read stays as it is.
                if (error.code() == SQLITE_NOMEM) throw;
            }
        }
    }
    Statement remove(db, "DELETE FROM history_summaries WHERE id=?1");
    for (const std::int64_t id : merged) {
        remove.reset();
        remove.bind(1, id);
        remove.stepDone();
    }
    insertSummaries(db, std::nullopt, {encodeSummary(summary)});
}

[[nodiscard]] TickPosition positionOf(const PackedTick& tick) { return {tick.utcMilliseconds, tick.id}; }

/** The last position a tick of the block `header` describes can have, known without reading it. */
[[nodiscard]] TickPosition lastPossiblePosition(const TickBlockHeader& header) {
    return {header.firstUtcMilliseconds + TICK_BLOCK_LENGTH.count() - 1, INT64_MAX};
}

/** Take the ticks up to and including `last` out of `block`, and the group names only they had. */
void removeTicksThrough(TickBlock& block, TickPosition last) {
    std::erase_if(block.ticks, [last](const PackedTick& tick) { return positionOf(tick) <= last; });
    std::vector<std::string> names;
    std::vector<std::optional<std::uint32_t>> newIndexes(block.groupNames.size());
    for (PackedTick& tick : block.ticks) {
        for (PackedProcessGroup& group : tick.groups) {
            std::optional<std::uint32_t>& index = newIndexes[group.nameIndex];
            if (!index) {
                index = static_cast<std::uint32_t>(names.size());
                names.push_back(block.groupNames[group.nameIndex]);
            }
            group.nameIndex = *index;
        }
    }
    block.groupNames = std::move(names);
}

/** The latest tick that can be read, packed or not, or nothing when there is none. */
[[nodiscard]] std::optional<TickPosition> findLatestReadable(sqlite3* db) {
    std::optional<TickPosition> latest;
    Statement row(db, "SELECT utc_ms,id FROM ticks ORDER BY utc_ms DESC,id DESC LIMIT 1");
    if (row.stepRow()) latest = {sqlite3_column_int64(row.get(), 0), sqlite3_column_int64(row.get(), 1)};
    TickBlockReader blocks(db);
    // Blocks can overlap, so the one that starts last need not hold the latest tick.
    for (const TickBlockEntry& entry : blocks.findDated() | std::views::reverse) {
        if (latest && lastPossiblePosition(entry.header) <= *latest) break;
        if (const auto block = blocks.readIfReadable(entry)) {
            latest = std::max(latest, std::optional(positionOf(block->ticks.back())));
        }
    }
    return latest;
}

std::optional<TickPosition> findLastOfOldest(sqlite3* db, std::int64_t count) {
    const auto wanted = static_cast<std::size_t>(count);
    std::vector<TickPosition> positions;
    Statement rows(db, "SELECT utc_ms,id FROM ticks ORDER BY utc_ms,id LIMIT ?1");
    rows.bind(1, count);
    while (rows.stepRow()) {
        positions.emplace_back(sqlite3_column_int64(rows.get(), 0), sqlite3_column_int64(rows.get(), 1));
    }
    std::ranges::sort(positions);
    TickBlockReader blocks(db);
    const std::vector<TickBlockEntry> entries = blocks.findDated();
    for (const TickBlockEntry& entry : entries) {
        // Blocks come in order of time, so no other holds one of the oldest.
        if (positions.size() >= wanted && entry.header.firstUtcMilliseconds > positions[wanted - 1].first) break;
        if (const std::optional<TickBlock> block = blocks.readIfReadable(entry)) {
            for (const PackedTick& tick : block->ticks) positions.push_back(positionOf(tick));
        } else {
            positions.insert(positions.end(), static_cast<std::size_t>(std::clamp<std::int64_t>(entry.header.tickCount, 1, count)),
                lastPossiblePosition(entry.header));
        }
        std::ranges::sort(positions);
    }
    if (positions.empty()) return std::nullopt;
    // The latest tick stays. When none can be read, that is the last block.
    const TickPosition kept = findLatestReadable(db).value_or(
        entries.empty() ? positions.back() : lastPossiblePosition(entries.back().header));
    const std::size_t deleted = std::min<std::size_t>(wanted, std::ranges::lower_bound(positions, kept) - positions.begin());
    return deleted == 0 ? std::nullopt : std::optional(positions[deleted - 1]);
}

/** The time `sql` answers, or nothing when it answers NULL. */
[[nodiscard]] std::optional<std::int64_t> readTime(sqlite3* db, const char* sql) {
    Statement query(db, sql);
    return query.stepRow() ? query.readOptionalInteger(0) : std::nullopt;
}

std::optional<std::int64_t> findFirstTickTime(sqlite3* db) {
    std::optional<std::int64_t> first = readTime(db, "SELECT min(utc_ms) FROM ticks");
    const std::vector<TickBlockEntry> blocks = TickBlockReader(db).findDated();
    if (!blocks.empty()) {
        const std::int64_t firstPacked = blocks.front().header.firstUtcMilliseconds;
        first = std::min(first.value_or(firstPacked), firstPacked);
    }
    return first;
}

std::optional<std::int64_t> findLastTickTime(sqlite3* db) {
    const std::optional<TickPosition> latest = findLatestReadable(db);
    std::optional<std::int64_t> last = latest ? std::optional(latest->first) : std::nullopt;
    // Every block holds a tick saved when it starts, whether it can be read or not.
    const std::vector<TickBlockEntry> blocks = TickBlockReader(db).findDated();
    if (!blocks.empty()) last = std::max(last, std::optional(blocks.back().header.firstUtcMilliseconds));
    return last;
}

/**
 * While it exists, lets the database grow past its size cap. What is left of a block can compress worse
 * than the whole did, and a repaired index can be larger, both by little, but a full database has no page
 * to spare, and deleting must work there. `shrinkOnce` shrinks the database again.
 */
class SizeLimitLift {
public:
    explicit SizeLimitLift(sqlite3* db) : db_(db), pages_(scalar(db, "PRAGMA max_page_count")) {
        execute(db, "PRAGMA max_page_count=4294967294");
    }
    // SQLite takes the size the database has by now when that is larger.
    ~SizeLimitLift() {
        sqlite3_exec(db_, ("PRAGMA max_page_count=" + std::to_string(pages_)).c_str(), nullptr, nullptr, nullptr);
    }
    SizeLimitLift(const SizeLimitLift&) = delete;
    SizeLimitLift& operator=(const SizeLimitLift&) = delete;
    /** The limit that is lifted. */
    [[nodiscard]] std::int64_t pages() const noexcept { return pages_; }

private:
    sqlite3* db_;
    std::int64_t pages_;
};

/** Whether the block index has the header that the row of each of `entries` has. */
[[nodiscard]] bool isIndexCurrent(sqlite3* db, std::span<const TickBlockEntry> entries) {
    Statement indexed(db, "SELECT 1 FROM tick_blocks t NOT INDEXED JOIN tick_blocks i INDEXED BY tick_blocks_header "
        "ON i.id=t.id AND (i.first_utc_ms,i.tick_count,i.format_version,i.data_checksum,i.header_checksum)="
        "(t.first_utc_ms,t.tick_count,t.format_version,t.data_checksum,t.header_checksum) WHERE t.id=?1");
    for (const TickBlockEntry& entry : entries) {
        indexed.reset();
        indexed.bind(1, entry.id);
        if (!indexed.stepRow()) return false;
    }
    return true;
}

/** Make the block index and the rows agree again, keeping the intact header of each block where either has one. */
void repairBlockIndex(sqlite3* db) {
    TickBlockReader blocks(db);
    // Found before the index is rebuilt from the rows, as it can hold the only intact header of a block.
    const std::vector<TickBlockEntry> entries = blocks.findDated();
    execute(db, "REINDEX tick_blocks_header");
    Statement restore(db, "UPDATE tick_blocks SET (" TICK_BLOCK_HEADER_COLUMNS ")=(?1,?2,?3,?4,?5) WHERE id=?6");
    for (const TickBlockEntry& entry : entries) {
        if (isIntact(blocks.readRowHeader(entry.id))) continue;
        restore.reset();
        bindHeader(restore, entry.header);
        restore.bind(6, entry.id);
        restore.stepDone();
    }
}

/** What is to stay of ticks that are deleted for space. */
struct KeptSummaries {
    std::vector<HistorySummary> summaries;
    /** The blocks that go whole and whose own summaries stay as they are. */
    std::vector<std::int64_t> blockIds;
    /** Just after the last tick that can have been in a block without summaries that cannot be read, if there is one. */
    std::optional<std::int64_t> unsummarizedUntil;
};

/** Work out the summaries of the ticks up to and including `last`. A block that cannot be read has none but its own. */
[[nodiscard]] KeptSummaries summarizeTicksThrough(sqlite3* db, TickPosition last) {
    KeptSummaries kept;
    const auto keepThoseOf = [&kept](const TickBlock& ticks) {
        std::ranges::move(summarizeHistory(ticks), std::back_inserter(kept.summaries));
    };
    keepThoseOf(gatherTicks(db, "(utc_ms,id)<=(?1,?2)", last.first, last.second));
    TickBlockReader blocks(db);
    SummaryReader saved(db);
    /** The stretches of the summaries of `blockIds`. */
    std::set<std::int64_t> stretches;
    const auto isStretchKept = [db, &stretches](const HistorySummary& summary) {
        if (stretches.contains(summary.stretchUtcMilliseconds)) return true;
        Statement others(db, "SELECT 1 FROM history_summaries WHERE stretch_utc_ms=?1 AND +block_id IS NULL");
        others.bind(1, summary.stretchUtcMilliseconds);
        return others.stepRow();
    };
    for (const TickBlockEntry& entry : blocks.findDated()) {
        if (entry.header.firstUtcMilliseconds > last.first) break;
        std::optional<TickBlock> block;
        if (lastPossiblePosition(entry.header) > last) {
            block = blocks.readIfReadable(entry);
            if (!block) continue;
            if (positionOf(block->ticks.back()) > last) {
                std::erase_if(block->ticks, [last](const PackedTick& tick) { return positionOf(tick) > last; });
                keepThoseOf(*block);
                continue;
            }
        }
        std::vector<HistorySummary> own = saved.readInPlaceOf(entry, INT64_MIN, INT64_MAX, SummaryExtent::ProcessGroups);
        if (own.empty()) {
            if (!block) block = blocks.readIfReadable(entry);
            if (block) keepThoseOf(*block);
            else kept.unsummarizedUntil = lastPossiblePosition(entry.header).first + 1;
        } else if (std::ranges::any_of(own, isStretchKept)) {
            std::ranges::move(own, std::back_inserter(kept.summaries));
        } else {
            kept.blockIds.push_back(entry.id);
            for (const HistorySummary& summary : own) stretches.insert(summary.stretchUtcMilliseconds);
        }
    }
    return kept;
}

std::optional<MaintenanceFailure> deleteTicksThrough(sqlite3* db, TickPosition last, DeletionReason reason) {
    const bool isForSpace = reason == DeletionReason::Space;
    // Summaries of what goes can take more space than it gave back, if it was little.
    const SizeLimitLift lift(db);
    KeptSummaries kept;
    std::optional<MaintenanceFailure> failureToKeep;
    std::int64_t firstDeleted = last.first;
    if (isForSpace) {
        firstDeleted = std::min(firstDeleted, readTime(db, "SELECT min(utc_ms) FROM ticks").value_or(firstDeleted));
        createBlockTables(db);
        failureToKeep = tryOnSummaries(db, [&] {
            createSummaryTable(db);
            kept = summarizeTicksThrough(db, last);
        });
    }
    /** Save and note what is to stay of the ticks deleted for space. Returns `failure`, or else why saving failed, if so. */
    const auto finish = [&](std::optional<MaintenanceFailure> failure) {
        if (!isForSpace) return failure;
        const auto failureToSave = tryOnSummaries(db, [&] {
            for (HistorySummary& summary : kept.summaries) keepSummary(db, std::move(summary));
        });
        if (!failure) failure = failureToSave;
        noteDeletedDetail(db, {firstDeleted, last.first + 1});
        if (failure) kept.unsummarizedUntil = last.first + 1;
        if (kept.unsummarizedUntil) advanceMetadataTime(db, DETAIL_UNSUMMARIZED_UNTIL, *kept.unsummarizedUntil);
        return failure;
    };
    /** Delete the anomalies whose tick's id `ticks` selects, which for space stay. Their captured process groups go too. */
    const auto deleteAnomaliesOf = [&](const char* ticks, const auto&... values) {
        if (isForSpace) return;
        Statement remove(db, (std::string("DELETE FROM anomalies WHERE tick_id IN (") + ticks + ")").c_str());
        int parameter = 0;
        (remove.bind(++parameter, values), ...);
        remove.stepDone();
    };
    deleteAnomaliesOf("SELECT id FROM ticks WHERE (utc_ms,id)<=(?1,?2)", last.first, last.second);
    Statement removeRows(db, "DELETE FROM ticks WHERE (utc_ms,id)<=(?1,?2)");
    removeRows.bind(1, last.first);
    removeRows.bind(2, last.second);
    removeRows.stepDone();
    TickBlockReader blocks(db);
    const auto findExpiring = [&blocks, last] {
        std::vector<TickBlockEntry> entries = blocks.findDated();
        std::erase_if(entries, [last](const TickBlockEntry& entry) { return entry.header.firstUtcMilliseconds > last.first; });
        return entries;
    };
    /** The blocks that may hold ticks to delete. */
    std::vector<TickBlockEntry> expiring = findExpiring();
    if (expiring.empty()) return finish(std::move(failureToKeep));
    firstDeleted = std::min(firstDeleted, expiring.front().header.firstUtcMilliseconds);
    createBlockTables(db);
    // SQLite deletes no block that its index describes differently, as it can after damage to either.
    if (!isIndexCurrent(db, expiring)) {
        repairBlockIndex(db);
        expiring = findExpiring();
    }
    const auto deleteWhere = [db](const char* tableAndFilter, std::int64_t id) {
        Statement remove(db, (std::string("DELETE FROM ") + tableAndFilter).c_str());
        remove.bind(1, id);
        remove.stepDone();
    };
    /** What is left of a block that holds later ticks too. */
    struct RestOfBlock {
        std::int64_t id{};
        TickBlock ticks;
        EncodedTickBlock encoded;
    };
    std::vector<RestOfBlock> rests;
    /** The blocks whose row goes, those with a rest included. */
    std::vector<std::int64_t> deletedIds;
    for (const TickBlockEntry& entry : expiring) {
        /** The block when it also holds later ticks; otherwise all of it goes. */
        std::optional<TickBlock> block;
        // Only a block that can hold later ticks needs unpacking.
        if (lastPossiblePosition(entry.header) > last) {
            block = blocks.readIfReadable(entry);
            if (!block || positionOf(block->ticks.front()) > last) continue;
            if (positionOf(block->ticks.back()) <= last) block.reset();
        }
        if (block) {
            for (const PackedTick& tick : block->ticks) {
                if (positionOf(tick) > last) break;
                deleteAnomaliesOf("?1", tick.id);
                deleteWhere("packed_anomaly_ticks WHERE tick_id=?1", tick.id);
            }
            removeTicksThrough(*block, last);
            EncodedTickBlock encoded = encodeTickBlock(*block);
            rests.push_back({entry.id, std::move(*block), std::move(encoded)});
        } else {
            deleteAnomaliesOf("SELECT tick_id FROM packed_anomaly_ticks WHERE block_id=?1", entry.id);
            deleteWhere("packed_anomaly_ticks WHERE block_id=?1", entry.id);
        }
        deleteWhere("tick_blocks WHERE id=?1", entry.id);
        deletedIds.push_back(entry.id);
    }
    const auto failureToDelete = tryOnSummaries(db, [&] {
        createSummaryTable(db);
        Statement detach(db, "UPDATE history_summaries SET block_id=NULL,block_checksum=NULL "
            "WHERE block_id=?1 AND block_checksum=?2");
        for (const TickBlockEntry& entry : expiring) {
            if (std::ranges::find(kept.blockIds, entry.id) == kept.blockIds.end()) continue;
            detach.reset();
            detach.bind(1, entry.id);
            detach.bind(2, entry.header.headerChecksum);
            detach.stepDone();
        }
        for (const std::int64_t id : deletedIds) deleteWhere("history_summaries WHERE block_id=?1", id);
    });
    // Saved last, into the space just freed. Updating the blocks instead would need space for both.
    for (const RestOfBlock& rest : rests) insertTickBlock(db, rest.encoded, rest.id);
    const auto failureToSave = tryOnSummaries(db, [&] {
        for (const RestOfBlock& rest : rests) insertSummaries(db, TickBlockEntry{rest.id, rest.encoded.header}, encodeSummaries(rest.ticks));
    });
    const auto failureToStay = finish(failureToKeep ? std::move(failureToKeep) : failureToDelete);
    return failureToStay ? failureToStay : failureToSave;
}

/** A condition on `anomalies` that selects those whose tick is gone, packed or not. */
[[nodiscard]] std::string ticklessCondition(sqlite3* db) {
    std::string condition = "NOT EXISTS (SELECT 1 FROM ticks t WHERE t.id=anomalies.tick_id)";
    if (hasTable(db, "packed_anomaly_ticks")) {
        condition += " AND NOT EXISTS (SELECT 1 FROM packed_anomaly_ticks p WHERE p.tick_id=anomalies.tick_id)";
    }
    return condition;
}

void deleteTicklessAnomaliesBefore(sqlite3* db, std::int64_t cutoffUtcMilliseconds) {
    Statement remove(db, ("DELETE FROM anomalies WHERE observed_utc_ms<?1 AND " + ticklessCondition(db)).c_str());
    remove.bind(1, cutoffUtcMilliseconds);
    remove.stepDone();
}

bool deleteOldestTicklessAnomalies(sqlite3* db) {
    Statement remove(db, ("DELETE FROM anomalies WHERE id IN (SELECT id FROM anomalies WHERE " + ticklessCondition(db) +
        " ORDER BY observed_utc_ms,id LIMIT ?1)").c_str());
    remove.bind(1, KEPT_ROWS_DELETED_AT_ONCE);
    remove.stepDone();
    return sqlite3_changes(db) != 0;
}

/**
 * Selects summaries that no block has: those of ticks deleted for space, and those an older version left behind
 * when it cut or deleted their block.
 */
constexpr const char* TICKLESS_SUMMARY = "(+block_id IS NULL OR NOT EXISTS (SELECT 1 FROM tick_blocks b "
    "WHERE b.id=block_id AND b.header_checksum=block_checksum))";

/**
 * Delete the summaries that `filter`, with its parameter ?1, selects of those no block has. Returns the start of the
 * latest stretch among them, or nothing when there were none.
 */
[[nodiscard]] std::optional<std::int64_t> deleteTicklessSummaries(sqlite3* db, const std::string& filter, std::int64_t value) {
    std::optional<std::int64_t> last;
    if (!hasTable(db, "history_summaries")) return last;
    // For the index that an older version did not make.
    const SizeLimitLift lift(db);
    createBlockTables(db);
    createSummaryTable(db);
    Statement remove(db, (std::string("DELETE FROM history_summaries WHERE id IN (SELECT id FROM history_summaries WHERE ") +
        TICKLESS_SUMMARY + filter + ") RETURNING stretch_utc_ms").c_str());
    remove.bind(1, value);
    while (remove.stepRow()) last = std::max(last, std::optional(sqlite3_column_int64(remove.get(), 0)));
    return last;
}

std::optional<MaintenanceFailure> deleteTicklessSummariesBefore(sqlite3* db, std::int64_t cutoffUtcMilliseconds) {
    return tryOnSummaries(db, [&] {
        static_cast<void>(deleteTicklessSummaries(db, " AND stretch_utc_ms<=?1", cutoffUtcMilliseconds - SUMMARY_STRETCH.count()));
    });
}

bool deleteOldestTicklessSummaries(sqlite3* db) {
    const auto last = deleteTicklessSummaries(db, " ORDER BY stretch_utc_ms LIMIT ?1", KEPT_ROWS_DELETED_AT_ONCE);
    if (last) advanceMetadataTime(db, DETAIL_UNSUMMARIZED_UNTIL, *last + SUMMARY_STRETCH.count());
    return last.has_value();
}

/** Text compared as `compareOrdinalIgnoringCase` does. SQLite's own NOCASE folds only ASCII letters. */
constexpr const char* ORDINAL_NOCASE = "ORDINAL_NOCASE";

/** `compareOrdinalIgnoringCase` as an SQLite collation of UTF-16 text. */
int collateOrdinalIgnoringCase(void*, int leftBytes, const void* left, int rightBytes, const void* right) {
    const auto view = [](const void* value, int bytes) {
        return std::wstring_view(static_cast<const wchar_t*>(value), static_cast<std::size_t>(bytes) / sizeof(wchar_t));
    };
    return compareOrdinalIgnoringCase(view(left, leftBytes), view(right, rightBytes));
}

/** Read one page of anomalies by occurrence time without writing. */
[[nodiscard]] std::vector<StoredAnomaly> readStoredAnomalies(sqlite3* db, const AnomalyQuery& query) {
    std::vector<StoredAnomaly> output;
    const bool hasGroupTable = hasTable(db, "anomaly_process_groups");
    // An older database without captured groups has no anomaly that involves a named group.
    if (!query.groups.empty() && !hasGroupTable) return output;
    std::string sql = "SELECT a.id,a.event_type,a.state,a.value,a.occurred_utc_ms,a.observed_utc_ms "
        "FROM anomalies a WHERE a.occurred_utc_ms>=?1 AND a.occurred_utc_ms<?2 "
        "AND (a.occurred_utc_ms>?3 OR (a.occurred_utc_ms=?3 AND a.id>?4))";
    int parameter = 5;
    const auto placeholders = [&parameter](std::size_t count) {
        std::string list;
        for (std::size_t index = 0; index < count; ++index) {
            list += (index == 0 ? "?" : ",?") + std::to_string(parameter++);
        }
        return list;
    };
    if (!query.types.empty()) sql += " AND a.event_type IN (" + placeholders(query.types.size()) + ")";
    if (!query.groups.empty()) {
        sql += " AND EXISTS (SELECT 1 FROM anomaly_process_groups g WHERE g.anomaly_id=a.id "
            "AND g.group_name COLLATE " + std::string(ORDINAL_NOCASE) + " IN ("
            + placeholders(query.groups.size()) + "))";
    }
    sql += " ORDER BY a.occurred_utc_ms,a.id LIMIT ?" + std::to_string(parameter);
    Statement anomalies(db, sql.c_str());
    anomalies.bind(1, millis(query.from));
    anomalies.bind(2, millis(query.to));
    anomalies.bind(3, query.after ? query.after->utcMilliseconds : INT64_MIN);
    anomalies.bind(4, query.after ? query.after->id : std::int64_t{0});
    int next = 5;
    for (const detection::EventType type : query.types) anomalies.bind(next++, static_cast<std::int64_t>(type));
    for (const std::wstring& group : query.groups) anomalies.bind(next++, text::toUtf8(group));
    anomalies.bind(next, query.limit);
    AnomalyContextReader context(db);
    while (anomalies.stepRow()) {
        output.push_back(readAnomalyRow(anomalies));
        context.read(output.back());
    }
    return output;
}

/** How long a stoppable reader sleeps between attempts to take a lock another connection holds. */
constexpr int LOCK_RETRY_MILLISECONDS = 5;

/** Retry a held lock until the reader's stop condition holds; zero gives up with `SQLITE_BUSY`. */
int retryUnlessStopped(void* shouldStop, int) {
    if (checkStop(shouldStop) != 0) return 0;
    sqlite3_sleep(LOCK_RETRY_MILLISECONDS);
    return 1;
}

/** Swap the packable ticks of `run` for one block, and return how many they are. */
[[nodiscard]] std::int64_t packRun(sqlite3* db, const TickRun& run, const StopCondition& stop) {
    const TickBlock block = gatherTicks(db, "utc_ms>=?1 AND utc_ms<?2" + packableCondition(db),
        run.firstUtcMilliseconds, run.endUtcMilliseconds);
    if (block.ticks.empty()) return 0;
    stop.check();
    const EncodedTickBlock encoded = encodeTickBlock(block);
    const std::vector<EncodedSummary> summaries = encodeSummaries(block);
    // The rows go first, so a database at its size cap has room for the block. Only the rows:
    // the ticks' anomalies stay, and no foreign key takes them along.
    Statement remove(db, "DELETE FROM ticks WHERE id=?1");
    for (const PackedTick& tick : block.ticks) {
        // On a slow disk each can take long.
        stop.check();
        remove.bind(1, tick.id);
        remove.stepDone();
        remove.reset();
    }
    // Created when first needed: a database without blocks gains no pages it may have no room for.
    createBlockTables(db);
    createSummaryTable(db);
    const std::int64_t blockId = insertTickBlock(db, encoded);
    insertSummaries(db, TickBlockEntry{blockId, encoded.header}, summaries);
    Statement note(db, "INSERT INTO packed_anomaly_ticks(tick_id,block_id) "
        "SELECT DISTINCT tick_id,?2 FROM anomalies WHERE tick_id=?1");
    for (const PackedTick& tick : block.ticks) {
        stop.check();
        note.bind(1, tick.id);
        note.bind(2, blockId);
        note.stepDone();
        note.reset();
    }
    stop.check();
    return encoded.header.tickCount;
}

/** Thrown to roll back a block that takes the database past its size cap. */
struct NoRoomForBlock {};

/** The write-ahead log pages at which a save empties the log, as SQLite does by default: about 4 MiB. */
constexpr int LOG_PAGE_LIMIT = 1000;
/** The write-ahead log pages from which packing empties the log: few, as on a slow disk that takes long. */
constexpr int LONG_LOG_PAGES = 125;
/** `PRAGMA auto_vacuum` of a database that gives pages back when asked. One from an old version may not. */
constexpr std::int64_t INCREMENTAL_AUTO_VACUUM = 2;

/** Ticks newer than this stay as they are. */
constexpr std::chrono::hours RECENT_HISTORY{1};
/** How long ticks that could not be packed are left before they are tried again. */
constexpr std::chrono::hours PASSED_OVER_INTERVAL{1};
/** How often blocks left without summaries after a failure are looked for again. */
constexpr std::chrono::hours MISSED_SUMMARIES_INTERVAL{1};
/** Packing that is cut short this many times in a row has failed. */
constexpr int CUT_SHORT_LIMIT = 10;
/** The most times a run is halved: to about 9 seconds. Shorter blocks would save little space. */
constexpr int MOST_HALVINGS = 5;
/** Packing this many runs in a row in time makes the next ones twice as long again. */
constexpr int RUNS_BEFORE_LONGER = 2;

}  // namespace

int SQLiteStore::finishCommit(void* store, sqlite3* db, const char*, int logPages) {
    auto& self = *static_cast<SQLiteStore*>(store);
    self.logPages_ = logPages;
    // The commit is done, whatever becomes of this. What stays in the log is moved after a later one.
    if (logPages >= LOG_PAGE_LIMIT && self.canCommitEmptyLog_) sqlite3_wal_checkpoint(db, nullptr);
    return SQLITE_OK;
}

std::optional<TickRun> SQLiteStore::findPackableTicks(Clock::time_point before, std::chrono::milliseconds length,
    const std::function<bool()>& shouldStop) {
    const StopCondition stop(db_, shouldStop);
    Statement ticks(db_, ("SELECT utc_ms,id,1" + packableCondition(db_) + " FROM ticks WHERE (utc_ms,id)>=(?1,?2) "
        "ORDER BY utc_ms,id").c_str());
    ticks.bind(1, packFrom_.first);
    ticks.bind(2, packFrom_.second);
    while (ticks.stepRow()) {
        // Moved on at every row, so a long past of per-process rows is looked through only once, also
        // when that is cut short.
        packFrom_ = {sqlite3_column_int64(ticks.get(), 0), sqlite3_column_int64(ticks.get(), 1)};
        if (packFrom_.first + TICK_BLOCK_LENGTH.count() > millis(before)) break;
        if (sqlite3_column_int(ticks.get(), 2) != 0) return TickRun{packFrom_.first, packFrom_.first + length.count()};
    }
    return std::nullopt;
}

std::optional<std::int64_t> SQLiteStore::packTicks(const TickRun& run, const std::function<bool()>& shouldStop) {
    const NoLockWait noLockWait(db_);
    const FlagCleared quickCommit(canCommitEmptyLog_);
    // Lifted to tell a database at its cap from a full disk, which SQLite reports alike.
    const SizeLimitLift lift(db_);
    std::int64_t packed = 0;
    try {
        inTransaction(db_, [&] {
            // Gone before the transaction ends, which must not be cut short.
            const StopCondition stop(db_, shouldStop);
            packed = packRun(db_, run, stop);
            if (scalar(db_, "PRAGMA page_count") > lift.pages()) throw NoRoomForBlock{};
        });
    } catch (const NoRoomForBlock&) {
        return std::nullopt;
    }
    return packed;
}

bool SQLiteStore::findUnsummarizedBlock(const std::function<bool()>& shouldStop) {
    if (!hasTable(db_, "tick_blocks")) return false;
    const StopCondition stop(db_, shouldStop);
    Statement blocks(db_, ("SELECT first_utc_ms,id," + unsummarizedCondition(db_) + " FROM tick_blocks INDEXED BY tick_blocks_header "
        "WHERE (first_utc_ms,id)>=(?1,?2) ORDER BY first_utc_ms,id").c_str());
    blocks.bind(1, lastSearchedBlock_.first);
    blocks.bind(2, lastSearchedBlock_.second);
    while (blocks.stepRow()) {
        lastSearchedBlock_ = {sqlite3_column_int64(blocks.get(), 0), sqlite3_column_int64(blocks.get(), 1)};
        if (sqlite3_column_int(blocks.get(), 2) != 0) return true;
    }
    // Every new block gets its summaries when it is made.
    lastSearchedBlock_ = {INT64_MAX, INT64_MAX};
    return false;
}

bool SQLiteStore::summarizeBlock(const std::function<bool()>& shouldStop) {
    const NoLockWait noLockWait(db_);
    const FlagCleared quickCommit(canCommitEmptyLog_);
    const SizeLimitLift lift(db_);
    try {
        inTransaction(db_, [&] {
            const StopCondition stop(db_, shouldStop);
            TickBlockReader blocks(db_);
            const TickBlockEntry entry{lastSearchedBlock_.second, blocks.readRowHeader(lastSearchedBlock_.second)};
            const std::optional<TickBlock> block = blocks.readIfReadable(entry);
            // Nothing can be made of one that cannot be read.
            if (!block) return;
            stop.check();
            const std::vector<EncodedSummary> summaries = encodeSummaries(*block);
            createSummaryTable(db_);
            Statement remove(db_, "DELETE FROM history_summaries WHERE block_id=?1");
            remove.bind(1, entry.id);
            remove.stepDone();
            insertSummaries(db_, entry, summaries);
            stop.check();
            if (scalar(db_, "PRAGMA page_count") > lift.pages()) throw NoRoomForBlock{};
        });
    } catch (const NoRoomForBlock&) {
        return false;
    }
    passFoundBlock();
    return true;
}

void SQLiteStore::passFoundBlock(std::optional<MaintenanceFailure> failure) {
    ++lastSearchedBlock_.second;
    noteSummaryFailure(std::move(failure));
}

bool SQLiteStore::makeRoom(const std::function<bool()>& shouldStop) { return deleteOldest(SpaceFor::Limit, shouldStop) == SpaceMade::Some; }

bool SQLiteStore::hasMissedSummaries() const noexcept { return hasMissedSummaries_; }

void SQLiteStore::findMissedSummaries() {
    lastSearchedBlock_ = {INT64_MIN, INT64_MIN};
    hasMissedSummaries_ = false;
}

void SQLiteStore::leaveUnpacked(const TickRun& run) {
    packFrom_ = std::max(packFrom_, std::pair{run.endUtcMilliseconds, INT64_MIN});
}

bool SQLiteStore::returnFreedSpace(const std::function<bool()>& shouldStop) {
    if (scalar(db_, "PRAGMA auto_vacuum") != INCREMENTAL_AUTO_VACUUM || scalar(db_, "PRAGMA freelist_count") == 0) return true;
    const NoLockWait noLockWait(db_);
    const FlagCleared quickCommit(canCommitEmptyLog_);
    // Returns one page each time it is stepped. Ending it before it is done keeps what it did.
    Statement shrink(db_, "PRAGMA incremental_vacuum");
    do {
        if (shouldStop && shouldStop()) {
            shrink.reset();
            return false;
        }
    } while (shrink.stepRow());
    return true;
}

void SQLiteStore::emptyLog() {
    int logged = 0;
    int moved = 0;
    const int result = sqlite3_wal_checkpoint_v2(db_, nullptr, SQLITE_CHECKPOINT_PASSIVE, &logged, &moved);
    // Another connection is emptying it.
    if (result == SQLITE_BUSY) return;
    if (result != SQLITE_OK) throw SqliteError(db_, "empty the write-ahead log");
    if (moved == logged) logPages_ = 0;
}

bool SQLiteStore::isLogLong() const noexcept { return logPages_ >= LONG_LOG_PAGES; }

bool HistoryMaintainer::step(Clock::time_point now, const std::function<bool()>& shouldStop) {
    if (cleanUpFirst(shouldStop)) return true;
    if (store_.isOverCap() && shrink(shouldStop)) return true;
    std::optional<TickRun> run;
    try {
        run = findRun(now, shouldStop);
    } catch (const SQLiteError& error) {
        // The next step looks on from there.
        if (error.code() == SQLITE_INTERRUPT) return true;
        throw;
    }
    if (!run) return summarizeNext(now, shouldStop);
    pack(*run, now, shouldStop);
    return true;
}

bool HistoryMaintainer::cleanUpFirst(const std::function<bool()>& shouldStop) {
    if (!isCleanupDue_ && !store_.isLogLong()) return false;
    // Were it to fail for good, packing would still go on.
    isCleanupDue_ = false;
    isCleanupDue_ = !cleanUp(shouldStop);
    // On a slow disk it has the step to itself: what time is left would not do for packing. While a reader
    // keeps the log long, nothing is packed, which would make it longer still.
    return isCleanupDue_ || store_.isLogLong() || halvings_ != 0;
}

void HistoryMaintainer::pack(const TickRun& run, Clock::time_point now, const std::function<bool()>& shouldStop) {
    try {
        if (!store_.packTicks(run, shouldStop)) {
            // A few ticks on their own can take more space packed, which a database at its cap does not have.
            // Newer ticks make that space when they are packed, so this is no failure.
            passOver(run, now);
            return;
        }
    } catch (const SQLiteError& error) {
        // Another connection's lock says nothing about these ticks.
        if (error.code() == SQLITE_BUSY) throw;
        if (error.code() == SQLITE_INTERRUPT) {
            shortenRuns();
            if (++cutShortCount_ < CUT_SHORT_LIMIT) return;
            cutShortCount_ = 0;
            passOver(run, now);
            throw SQLiteError(SQLITE_INTERRUPT, "Packing older history does not finish in the time between sampling passes");
        }
        passOver(run, now);
        throw;
    } catch (...) {
        passOver(run, now);
        throw;
    }
    removePassedOver(run);
    cutShortCount_ = 0;
    if (halvings_ == 0) {
        isCleanupDue_ = !cleanUp(shouldStop);
    } else {
        // On a slow disk it waits for a step of its own.
        isCleanupDue_ = true;
        if (++packedInTimeCount_ == RUNS_BEFORE_LONGER) {
            packedInTimeCount_ = 0;
            --halvings_;
        }
    }
}

bool HistoryMaintainer::shrink(const std::function<bool()>& shouldStop) {
    bool hasShrunk = false;
    try {
        while (store_.shrinkOnce(shouldStop)) {
            hasShrunk = true;
            if (shouldStop && shouldStop()) break;
        }
    } catch (const SizeCapTooSmall&) {
        // Saving reports it. Packing may still make room.
    } catch (const SQLiteError& error) {
        // Saves go on making room, however little time there is between them.
        if (error.code() != SQLITE_INTERRUPT) throw ShrinkFailure(error.what(), error.code());
        hasShrunk = true;
    } catch (const std::exception& error) {
        throw ShrinkFailure(error.what(), std::nullopt);
    }
    return hasShrunk;
}

bool HistoryMaintainer::summarizeNext(Clock::time_point now, const std::function<bool()>& shouldStop) {
    const auto leaveFailed = [this](const std::exception& error, std::optional<int> code) {
        summaryCutShortCount_ = 0;
        store_.passFoundBlock(MaintenanceFailure{error.what(), code});
    };
    try {
        if (!store_.findUnsummarizedBlock(shouldStop)) {
            // A clock that moved backwards says nothing about how long ago it was.
            if (!summarizedAt_ || now < *summarizedAt_) summarizedAt_ = now;
            if (now - *summarizedAt_ >= MISSED_SUMMARIES_INTERVAL) {
                summarizedAt_ = now;
                if (store_.hasMissedSummaries()) {
                    store_.findMissedSummaries();
                    return true;
                }
            }
            return false;
        }
        // Without room the oldest history makes some, as for a tick. The block may be in it.
        if (!store_.summarizeBlock(shouldStop) && !store_.makeRoom(shouldStop)) store_.passFoundBlock();
        summaryCutShortCount_ = 0;
    } catch (const SQLiteError& error) {
        // Another connection's lock says nothing about this block.
        if (error.code() == SQLITE_BUSY) throw;
        // The next step tries again.
        if (error.code() == SQLITE_INTERRUPT && ++summaryCutShortCount_ < CUT_SHORT_LIMIT) return true;
        leaveFailed(error, error.code());
    } catch (const std::exception& error) {
        leaveFailed(error, std::nullopt);
    }
    return true;
}

std::optional<TickRun> HistoryMaintainer::findRun(Clock::time_point now, const std::function<bool()>& shouldStop) {
    const std::chrono::milliseconds length = TICK_BLOCK_LENGTH / (1 << halvings_);
    /** A block of one stretch needs only one summary. */
    const auto endWithStretch = [](const TickRun& run) {
        return TickRun{run.firstUtcMilliseconds,
            std::min(run.endUtcMilliseconds, findStretchStart(run.firstUtcMilliseconds) + SUMMARY_STRETCH.count())};
    };
    if (const auto found = store_.findPackableTicks(now - RECENT_HISTORY, length, shouldStop)) return endWithStretch(*found);
    if (passedOver_.empty()) return std::nullopt;
    const auto& [run, failedAt] = passedOver_.front();
    // A clock that moved backwards says nothing about how long ago it was.
    if (now >= failedAt && now - failedAt < PASSED_OVER_INTERVAL) return std::nullopt;
    return endWithStretch({run.firstUtcMilliseconds,
        std::min(run.endUtcMilliseconds, run.firstUtcMilliseconds + length.count())});
}

void HistoryMaintainer::passOver(const TickRun& run, Clock::time_point now) {
    removePassedOver(run);
    store_.leaveUnpacked(run);
    passedOver_.push_back({run, now});
}

void HistoryMaintainer::removePassedOver(const TickRun& run) {
    for (PassedOverRun& item : passedOver_) {
        if (item.run.firstUtcMilliseconds == run.firstUtcMilliseconds) item.run.firstUtcMilliseconds = run.endUtcMilliseconds;
    }
    std::erase_if(passedOver_, [](const PassedOverRun& item) {
        return item.run.firstUtcMilliseconds >= item.run.endUtcMilliseconds;
    });
}

void HistoryMaintainer::shortenRuns() {
    packedInTimeCount_ = 0;
    halvings_ = std::min(halvings_ + 1, MOST_HALVINGS);
}

bool HistoryMaintainer::cleanUp(const std::function<bool()>& shouldStop) {
    const auto isStopped = [&shouldStop] { return shouldStop && shouldStop(); };
    const auto emptyLog = [&] {
        store_.emptyLog();
        // How much the runs before it wrote all over the file decides how long that takes.
        if (isStopped()) shortenRuns();
    };
    if (isStopped()) return false;
    // First, as giving space back makes it longer.
    if (store_.isLogLong()) emptyLog();
    if (!store_.returnFreedSpace(shouldStop) || isStopped()) return false;
    emptyLog();
    return true;
}

std::vector<StoredTick> SQLiteStore::readTicks(
    Clock::time_point from, Clock::time_point to,
    std::int64_t afterUtcMilliseconds, std::int64_t afterId, std::int64_t limit) const {
    return readStoredTicks(db_, from, to, {afterUtcMilliseconds, afterId}, limit);
}

SQLiteReader::SQLiteReader(const std::filesystem::path& path, std::function<bool()> shouldStop) {
    // Read-only: no file creation, schema migration, vacuum, or write of any kind. One thread at a time uses
    // a reader, so SQLite need not lock its connection for each column read, which adds up over a long read.
    if (sqlite3_open_v2(text::toUtf8(path.wstring()).c_str(), &db_, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, nullptr) != SQLITE_OK) {
        const int code = db_ != nullptr ? sqlite3_errcode(db_) : SQLITE_NOMEM;
        const std::string detail = db_ != nullptr ? sqlite3_errmsg(db_) : "open failed";
        sqlite3_close(db_);
        db_ = nullptr;
        throw SQLiteError(code, "Open SQLite database read-only: " + detail);
    }
    try {
        sqlite3_extended_result_codes(db_, 1);
        if (sqlite3_create_collation_v2(db_, ORDINAL_NOCASE, SQLITE_UTF16LE, nullptr, collateOrdinalIgnoringCase,
                nullptr) != SQLITE_OK) {
            throw SqliteError(db_, "Register ordinal case-insensitive collation");
        }
        addIntactHeaderFunction(db_);
        if (shouldStop) {
            // Installed before the first read, so opening and every lock wait are held to the stop condition.
            shouldStop_ = std::make_unique<std::function<bool()>>(std::move(shouldStop));
            sqlite3_progress_handler(db_, STOP_CHECK_INSTRUCTIONS, checkStop, shouldStop_.get());
            sqlite3_busy_handler(db_, retryUnlessStopped, shouldStop_.get());
        } else {
            execute(db_, ("PRAGMA busy_timeout=" + std::to_string(BUSY_TIMEOUT_MILLISECONDS) + ";").c_str());
        }
        try {
            static_cast<void>(readFormatVersion(db_));
            storeId_ = readStoreId(db_).value_or("");
        } catch (const SQLiteError& error) {
            // An interrupted rollback-journal save must be rolled back, which only a writer can do.
            if (error.code() == SQLITE_READONLY_ROLLBACK || error.code() == SQLITE_READONLY_RECOVERY) {
                throw SQLiteError(error.code(), "The Sentinel database has an interrupted save to recover; "
                    "start Sentinel once, then retry");
            }
            throw;
        }
        if (storeId_.empty()) {
            throw SQLiteError(SQLITE_ERROR, "The Sentinel database has no store id; start Sentinel once first");
        }
    } catch (...) {
        sqlite3_close(db_);
        db_ = nullptr;
        throw;
    }
}

SQLiteReader::~SQLiteReader() { sqlite3_close(db_); }

std::vector<StoredTick> SQLiteReader::readTicks(
    Clock::time_point from, Clock::time_point to,
    std::int64_t afterUtcMilliseconds, std::int64_t afterId, std::int64_t limit) const {
    return readStoredTicks(db_, from, to, {afterUtcMilliseconds, afterId}, limit, shouldStop_.get());
}

std::vector<StoredAnomaly> SQLiteReader::readAnomalies(const AnomalyQuery& query) const {
    return readStoredAnomalies(db_, query);
}

std::vector<StoredAnomaly> SQLiteReader::readTicklessAnomalies(Clock::time_point from, Clock::time_point to,
    std::int64_t afterId, std::int64_t limit) const {
    std::vector<StoredAnomaly> output;
    Statement anomalies(db_, ("SELECT id,event_type,state,value,occurred_utc_ms,observed_utc_ms FROM anomalies "
        "WHERE observed_utc_ms>=?1 AND observed_utc_ms<?2 AND id>?3 AND " + ticklessCondition(db_) + " ORDER BY id LIMIT ?4").c_str());
    anomalies.bind(1, millis(from));
    anomalies.bind(2, millis(to));
    anomalies.bind(3, afterId);
    anomalies.bind(4, limit);
    AnomalyContextReader context(db_);
    while (anomalies.stepRow()) {
        output.push_back(readAnomalyRow(anomalies));
        context.read(output.back());
    }
    return output;
}

// The bucket rule lives here and in the constants and functions just below: bucket `n` starts
// `n * bucket` after `from`, so a tick at `utc` falls in bucket `(utc - from) / bucket`, and the last
// bucket ends at `to`. Arithmetic is in milliseconds, where any span between two representable times fits.
std::int64_t BucketedRangeQuery::bucketCount() const {
    const std::int64_t span = millis(to) - millis(from);
    return span / bucket.count() + (span % bucket.count() != 0 ? 1 : 0);
}

namespace {

/** Every bucket of `query` in time order, each still empty. */
template<class Bucket>
[[nodiscard]] std::vector<Bucket> layOutBuckets(const BucketedRangeQuery& query) {
    const std::int64_t from = millis(query.from);
    const std::int64_t to = millis(query.to);
    const std::int64_t length = query.bucket.count();
    std::vector<Bucket> output(static_cast<std::size_t>(query.bucketCount()));
    for (std::size_t index = 0; index < output.size(); ++index) {
        const std::int64_t start = from + static_cast<std::int64_t>(index) * length;
        output[index].start = Clock::time_point{std::chrono::milliseconds(start)};
        output[index].end = Clock::time_point{std::chrono::milliseconds(to - start > length ? start + length : to)};
    }
    return output;
}

/** The bucket a tick `t` falls in, by the rule `BucketedRangeQuery` states. */
constexpr const char* BUCKET_OF_TICK = "(t.utc_ms-:from)/:bucket";

/** The index of the bucket of `query` that a tick in its range falls in: `BUCKET_OF_TICK` for a packed tick. */
[[nodiscard]] std::size_t findBucket(const BucketedRangeQuery& query, std::int64_t utcMilliseconds) {
    return static_cast<std::size_t>((utcMilliseconds - millis(query.from)) / query.bucket.count());
}

/**
 * The index of the bucket of `query` that every tick of a stretch in its range falls in, or nothing when a
 * bucket's edge cuts through the stretch.
 */
[[nodiscard]] std::optional<std::size_t> findBucketOfStretch(const BucketedRangeQuery& query, std::int64_t stretchUtcMilliseconds) {
    const std::size_t bucket = findBucket(query, stretchUtcMilliseconds);
    return bucket == findBucket(query, stretchUtcMilliseconds + SUMMARY_STRETCH.count() - 1) ? std::optional(bucket) : std::nullopt;
}

/** Bind `query`'s range and bucket length to `:from`, `:to`, and `:bucket`. */
void bindBuckets(Statement& statement, const BucketedRangeQuery& query) {
    statement.bind(":from", millis(query.from));
    statement.bind(":to", millis(query.to));
    statement.bind(":bucket", query.bucket.count());
}

/** Only longer ranges are answered from history summaries. */
constexpr std::chrono::hours LONGEST_RANGE_OF_TICKS{24};
/** Ticks are packed and summarized soon after they are an hour old. Those this much older than the latest wait for it. */
constexpr std::chrono::milliseconds SUMMARIZING_DELAY = RECENT_HISTORY + std::chrono::minutes(15);

[[nodiscard]] bool isLongRange(Clock::time_point from, Clock::time_point to) { return to - from > LONGEST_RANGE_OF_TICKS; }

/** Whether the ticks that a summary covers always fall in one bucket of `query`, or outside its range. */
[[nodiscard]] bool isLinedUpWithStretches(const BucketedRangeQuery& query) {
    const auto isStretchStart = [](std::int64_t milliseconds) { return milliseconds % SUMMARY_STRETCH.count() == 0; };
    return query.bucketCount() == 1 || (isStretchStart(millis(query.from)) && isStretchStart(query.bucket.count()));
}

[[nodiscard]] bool canUseSummaries(const BucketedRangeQuery& query) {
    return isLongRange(query.from, query.to) && isLinedUpWithStretches(query);
}

/** The columns `groupRowsSql` answers, in order. */
struct GroupRowColumn {
    enum : int { TICK, UTC, NAME, CPU, WORKING_SET, PRIVATE, MEASURED, MEMBERS };
};

/**
 * One row per saved process group row `g` of the ticks `t` in `[:from, :to)` that are not packed, in
 * order of their ticks. Rows are summarised in C++: grouping this many in SQLite takes several times
 * as long as reading them.
 */
[[nodiscard]] std::string groupRowsSql(sqlite3* db) {
    // NULL where a database predates measured-member counts: coverage unknown.
    const std::string measured = hasColumn(db, "tick_process_groups", "measured_process_count")
        ? "g.measured_process_count" : "NULL";
    return "SELECT t.id,t.utc_ms,g.group_name,g.cpu_percent,g.working_set_bytes,g.private_bytes," + measured
        // CROSS JOIN makes SQLite read tick by tick, over the time index, which already is in this order.
        + ",g.process_count FROM ticks t CROSS JOIN tick_process_groups g ON g.tick_id=t.id "
        "WHERE t.utc_ms>=:from AND t.utc_ms<:to ORDER BY t.utc_ms,t.id";
}

/** One process group saved on a tick that is not packed: the current row of a `groupRowsSql` statement. */
class GroupRow {
public:
    explicit GroupRow(const Statement& rows) : row_(rows.get()) {}
    [[nodiscard]] TickPosition tick() const {
        return {sqlite3_column_int64(row_, GroupRowColumn::UTC), sqlite3_column_int64(row_, GroupRowColumn::TICK)};
    }
    /** Lasts until the statement moves on. */
    [[nodiscard]] std::string_view name() const {
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(row_, GroupRowColumn::NAME));
        return {text != nullptr ? text : "", static_cast<std::size_t>(sqlite3_column_bytes(row_, GroupRowColumn::NAME))};
    }
    /** Each column takes time to read, so only ask for it when needed. */
    [[nodiscard]] SavedGroupValues saved() const {
        using Column = GroupRowColumn;
        SavedGroupValues group{.workingSetBytes = sqlite3_column_int64(row_, Column::WORKING_SET),
            .privateBytes = sqlite3_column_int64(row_, Column::PRIVATE),
            .processCount = sqlite3_column_int64(row_, Column::MEMBERS)};
        if (sqlite3_column_type(row_, Column::CPU) != SQLITE_NULL) group.cpuPercent = sqlite3_column_double(row_, Column::CPU);
        if (sqlite3_column_type(row_, Column::MEASURED) != SQLITE_NULL) {
            group.measuredProcessCount = sqlite3_column_int64(row_, Column::MEASURED);
        }
        return group;
    }

private:
    sqlite3_stmt* row_;
};

/** One process group saved on a packed tick, with what `readSavedGroups` gives of a GroupRow. */
class PackedGroup {
public:
    PackedGroup(const PackedTick& tick, const PackedProcessGroup& saved) : tick_(tick), saved_(saved) {}
    [[nodiscard]] TickPosition tick() const { return {tick_.utcMilliseconds, tick_.id}; }
    [[nodiscard]] SavedGroupValues saved() const { return valuesOf(saved_); }

private:
    const PackedTick& tick_;
    const PackedProcessGroup& saved_;
};

/** Takes in one group of a summary, for the group's `Value`, with when the summary's stretch starts. */
template<class Value>
using SummarizedGroupSink = std::function<void(const Value&, const SummarizedGroup&, std::int64_t stretchUtcMilliseconds)>;

/**
 * Read every process group saved on the ticks in `[from, to)`, packed or not, tick by tick in order of
 * time, then id. Calls `find(canonicalName)` once per saved name for its group's `Value`, then
 * `add(value, group)` with a GroupRow or a PackedGroup. Every value lasts until the read ends.
 * Gives `addSummary` the groups of summaries first: those of ticks that were deleted for space and, when `canUseSummaries`,
 * those that can stand in for ticks. Returns where ticks were deleted for space, as `readTicklessSummaries` does.
 * A database older than saved process groups never saved any.
 */
template<class Value, class Find, class Add>
[[nodiscard]] std::vector<HistorySpan> readSavedGroups(sqlite3* db, std::int64_t fromUtcMilliseconds, std::int64_t toUtcMilliseconds,
    const std::function<bool()>* shouldStop, const Find& find, const Add& add,
    const SummarizedGroupSink<Value>& addSummary, bool canUseSummaries) {
    const ReadSnapshot snapshot(db);
    if (!hasTable(db, "tick_process_groups")) return {};
    Statement rows(db, groupRowsSql(db).c_str());
    rows.bind(":from", fromUtcMilliseconds);
    rows.bind(":to", toUtcMilliseconds);
    GroupValueBySavedName<Value> values;
    const auto addGroups = [&](const HistorySummary& summary) {
        for (const SummarizedGroup& group : summary.groups) {
            addSummary(values.findValue(group.presence.first->name, find), group, summary.stretchUtcMilliseconds);
        }
    };
    std::vector<HistorySpan> deleted = readTicklessSummaries(db, fromUtcMilliseconds, toUtcMilliseconds,
        SummaryExtent::ProcessGroups, shouldStop, addGroups);
    PackedTickReader packedTicks(db, {.fromUtcMilliseconds = fromUtcMilliseconds, .toUtcMilliseconds = toUtcMilliseconds,
        .extent = TickBlockExtent::ProcessGroups, .isReadToEnd = true}, shouldStop,
        canUseSummaries ? SummarySink(addGroups) : SummarySink());
    // Per block, then per name of the block. Null until a tick in the range has the name: others may not.
    std::vector<std::vector<const Value*>> packedValues;
    const auto addPackedBefore = [&](TickPosition position) {
        while (const auto packed = packedTicks.takeBefore(position)) {
            if (packed->block >= packedValues.size()) packedValues.resize(packed->block + 1);
            std::vector<const Value*>& known = packedValues[packed->block];
            known.resize(packed->groupNames.size());
            for (const PackedProcessGroup& group : packed->tick.groups) {
                const Value*& value = known[group.nameIndex];
                if (value == nullptr) value = &values.findValue(packed->groupNames[group.nameIndex], find);
                add(*value, PackedGroup(packed->tick, group));
            }
        }
    };
    while (rows.stepRow()) {
        const GroupRow group(rows);
        // Nearly always true from the first row on, as the packed ticks are older.
        if (!packedTicks.isAtEnd()) addPackedBefore(group.tick());
        add(values.findValue(group.name(), find), group);
    }
    addPackedBefore(END_OF_HISTORY);
    return deleted;
}

/** A process group saved in the range of a series. */
struct SavedGroup {
    /** The group's totals per bucket; null when nobody requested it. */
    std::vector<ProcessGroupTotal>* requestedTotals{};
    GroupPresence presence;
};

/** The names of `saved`, those saved on the most ticks first, ties by name. */
[[nodiscard]] std::vector<std::wstring> orderByTickCount(const ByProcessGroup<SavedGroup>& saved) {
    std::vector<const GroupPresence*> ordered;
    for (const auto& [name, group] : saved) ordered.push_back(&group.presence);
    // The groups are in name order, so a stable sort leaves ties by name.
    std::ranges::stable_sort(ordered, std::ranges::greater{}, &GroupPresence::tickCount);
    std::vector<std::wstring> names;
    for (const GroupPresence* group : ordered) names.push_back(text::fromUtf8(group->first->name));
    return names;
}

}  // namespace

ProcessGroupSeriesResult SQLiteReader::readProcessGroupSeries(const BucketedRangeQuery& query,
    const std::vector<std::wstring>& groups) const {
    ProcessGroupSeriesResult result;
    using BucketTotals = std::vector<ProcessGroupTotal>;
    ByProcessGroup<BucketTotals> totals;
    // Each of `groups`' entry in `totals`, in the order requested. Names of one group share its entry.
    std::vector<const ByProcessGroup<BucketTotals>::value_type*> requestedGroups;
    for (const std::wstring& group : groups) {
        result.series.push_back({group, layOutBuckets<ProcessGroupBucket>(query)});
        requestedGroups.push_back(&*totals.try_emplace(telemetry::canonicalProcessGroupName(group),
            static_cast<std::size_t>(query.bucketCount())).first);
    }
    ByProcessGroup<SavedGroup> saved;
    const auto addSummary = [&query](const Spelling<SavedGroup>& spelling, const SummarizedGroup& group, std::int64_t stretchUtcMilliseconds) {
        spelling.group->presence.add(group.presence);
        if (spelling.group->requestedTotals == nullptr) return;
        const auto bucket = findBucketOfStretch(query, stretchUtcMilliseconds);
        if (bucket) spelling.group->requestedTotals->at(*bucket).add(group.values.total);
    };
    result.detailDeleted = readSavedGroups<Spelling<SavedGroup>>(db_, millis(query.from), millis(query.to), shouldStop_.get(),
        [&](const std::wstring& name) {
            const auto requested = totals.find(name);
            return Spelling<SavedGroup>{text::toUtf8(name),
                &saved.try_emplace(name, requested == totals.end() ? nullptr : &requested->second).first->second};
        },
        [&query](const Spelling<SavedGroup>& spelling, const auto& group) {
            const TickPosition tick = group.tick();
            spelling.group->presence.add(spelling.name, tick);
            if (spelling.group->requestedTotals == nullptr) return;
            spelling.group->requestedTotals->at(findBucket(query, tick.first)).add(group.saved(), tick);
        },
        addSummary, canUseSummaries(query));
    for (std::size_t index = 0; index < result.series.size(); ++index) {
        const auto& [name, bucketTotals] = *requestedGroups[index];
        std::vector<ProcessGroupBucket>& buckets = result.series[index].buckets;
        std::ranges::transform(buckets, bucketTotals, buckets.begin(),
            [](ProcessGroupBucket bucket, const ProcessGroupTotal& total) {
                bucket.statistics = total.summarize();
                return bucket;
            });
        const bool isListed = std::ranges::find(result.unsavedGroups, name) != result.unsavedGroups.end();
        if (!saved.contains(name) && !isListed) result.unsavedGroups.push_back(name);
    }
    result.savedGroups = orderByTickCount(saved);
    return result;
}

ProcessGroupRanking SQLiteReader::readTopProcessGroups(const ProcessGroupRankingQuery& query) const {
    ProcessGroupRanking result;
    std::vector<RankedProcessGroup>& ranked = result.groups;
    if (query.limit < 1) return result;
    ByProcessGroup<GroupTotal> totals;
    result.detailDeleted = readSavedGroups<Spelling<GroupTotal>>(db_, millis(query.from), millis(query.to), shouldStop_.get(),
        [&totals](const std::wstring& name) { return Spelling<GroupTotal>{text::toUtf8(name), &totals[name]}; },
        [](const Spelling<GroupTotal>& spelling, const auto& group) {
            spelling.group->add(spelling.name, group.tick(), group.saved());
        },
        [](const Spelling<GroupTotal>& spelling, const SummarizedGroup& group, std::int64_t) { spelling.group->add(group.values); },
        isLongRange(query.from, query.to));
    for (const auto& [firstName, group] : totals) {
        ranked.push_back({text::fromUtf8(group.name->name), group.total.summarize(), group.total.cpuPercentSum()});
    }
    const auto rankedValue = [metric = query.metric](const RankedProcessGroup& group) -> std::optional<double> {
        const ProcessGroupStatistics& statistics = group.statistics;
        if (metric == ProcessGroupMetric::Memory) return statistics.workingSetBytes->average;
        if (metric == ProcessGroupMetric::CpuTime) return group.cpuPercentSum;
        return statistics.cpuUsagePercent ? std::optional(statistics.cpuUsagePercent->average) : std::nullopt;
    };
    // The groups are in name order, so a stable sort leaves ties by name. Absent orders below every
    // number, so a group that never had a measured member ranks after every group that did.
    std::ranges::stable_sort(ranked, std::ranges::greater{}, rankedValue);
    if (std::cmp_greater(ranked.size(), query.limit)) ranked.resize(static_cast<std::size_t>(query.limit));
    return result;
}

namespace {

/** Read a gap whose start, end and cause are three columns from `column` on. */
[[nodiscard]] MonitoringGap readGap(const Statement& gaps, int column) {
    sqlite3_stmt* const row = gaps.get();
    return {fromMillis(sqlite3_column_int64(row, column)), fromMillis(sqlite3_column_int64(row, column + 1)),
        readGapCause(sqlite3_column_int64(row, column + 2))};
}

/** Every gap, in order of time; none when the database predates them. */
[[nodiscard]] std::vector<MonitoringGap> readAllGaps(sqlite3* db) {
    std::vector<MonitoringGap> output;
    const auto gaps = prepareIfTableExists(db, "monitoring_gaps",
        "SELECT start_utc_ms,end_utc_ms,cause FROM monitoring_gaps ORDER BY start_utc_ms,id");
    while (gaps && gaps->stepRow()) output.push_back(readGap(*gaps, 0));
    return output;
}

/** ` WHERE event_type IN (...)` for `types`, or nothing when empty, which selects every type. */
[[nodiscard]] std::string typeCondition(const std::vector<detection::EventType>& types) {
    std::string list;
    for (const detection::EventType type : types) {
        list += (list.empty() ? "" : ",") + std::to_string(static_cast<int>(type));
    }
    return list.empty() ? "" : " WHERE event_type IN (" + list + ")";
}

/** Give `finder` every event that `query` may need, in the order they were saved, which the clock cannot change. */
void readEpisodeEvents(sqlite3* db, const EpisodeQuery& query, EpisodeFinder& finder) {
    Statement events(db, ("SELECT id,event_type,state,value,occurred_utc_ms,observed_utc_ms,tick_id FROM anomalies" +
        typeCondition(query.types) + " ORDER BY id").c_str());
    while (events.stepRow()) finder.add({sqlite3_column_int64(events.get(), 6), readAnomalyRow(events)});
}

/** The highest id that a row of `table` was ever given, deleted or not, or 0 when it never had any. */
[[nodiscard]] std::int64_t readLastId(sqlite3* db, const std::string& table) {
    Statement query(db, "SELECT seq FROM sqlite_sequence WHERE name=?1");
    query.bind(1, table);
    return query.stepRow() ? sqlite3_column_int64(query.get(), 0) : 0;
}

/** As `SavedHistory::eventsBeforeDeleted`. Deleting the oldest leaves none, so there seldom are any. */
[[nodiscard]] std::vector<std::int64_t> findEventsBeforeDeleted(sqlite3* db) {
    std::vector<std::int64_t> output;
    Statement saved(db, "SELECT count(*),min(id),max(id) FROM anomalies");
    if (!saved.stepRow() || sqlite3_column_int64(saved.get(), 0) == 0) return output;
    const std::int64_t last = sqlite3_column_int64(saved.get(), 2);
    if (sqlite3_column_int64(saved.get(), 0) != last - sqlite3_column_int64(saved.get(), 1) + 1) {
        Statement events(db, "SELECT id FROM anomalies a WHERE id<?1 "
            "AND NOT EXISTS (SELECT 1 FROM anomalies b WHERE b.id=a.id+1) ORDER BY id");
        events.bind(1, last);
        while (events.stepRow()) output.push_back(sqlite3_column_int64(events.get(), 0));
    }
    if (last < readLastId(db, "anomalies")) output.push_back(last);
    return output;
}

/** As `SavedHistory::firstUtcMilliseconds`, given when the oldest tick was saved. */
[[nodiscard]] std::optional<std::int64_t> findFirstSavedTime(sqlite3* db, std::optional<std::int64_t> firstTickUtcMilliseconds) {
    if (!hasTable(db, "history_summaries")) return firstTickUtcMilliseconds;
    const auto firstKept = readTime(db, "SELECT min(stretch_utc_ms) FROM history_summaries WHERE +block_id IS NULL");
    if (!firstKept) return firstTickUtcMilliseconds;
    // A summary does not tell when in its stretch the first tick was. Age deletes ticks and gaps to the same time.
    const std::int64_t first = std::max(*firstKept, readMetadataInteger(db, GAPS_RECORDED_SINCE).value_or(*firstKept));
    return std::min(first, firstTickUtcMilliseconds.value_or(first));
}

[[nodiscard]] SavedHistory readSavedHistory(sqlite3* db) {
    const std::optional<std::int64_t> firstTick = findFirstTickTime(db);
    return {.gaps = readAllGaps(db), .firstTickUtcMilliseconds = firstTick, .firstUtcMilliseconds = findFirstSavedTime(db, firstTick),
        .lastTickId = readLastId(db, "ticks"),
        .lastTickUtcMilliseconds = readTime(db, "SELECT utc_ms FROM ticks WHERE id=(SELECT seq FROM sqlite_sequence WHERE name='ticks')"),
        .eventsBeforeDeleted = findEventsBeforeDeleted(db)};
}

/** Numbers owners, by the replay identities they gave their ticks: each starts with the owner's id and a colon. */
class OwnerNumbers {
public:
    /** The same number for the same owner, from 1 on, or 0 when `replayIdentity` names none. */
    [[nodiscard]] int find(std::string_view replayIdentity) {
        const std::size_t length = replayIdentity.find(':');
        if (length == std::string_view::npos) return 0;
        const std::string_view owner = replayIdentity.substr(0, length);
        const auto known = numbers_.find(owner);
        return known != numbers_.end() ? known->second
            : numbers_.emplace(std::string(owner), static_cast<int>(numbers_.size()) + 1).first->second;
    }

private:
    std::map<std::string, int, std::less<>> numbers_;
};

/** Give the ticks saved within `spans`, packed or not, to `use`, as a `TickSource` does. */
void readTicksWithin(sqlite3* db, const std::function<bool()>* shouldStop, const std::vector<TimeSpan>& spans, bool withOwners,
    const std::function<void(const EpisodeTick&)>& use) {
    OwnerNumbers owners;
    PackedTickReader packedTicks(db, {.fromUtcMilliseconds = spans.front().fromUtcMilliseconds,
        .toUtcMilliseconds = spans.back().toUtcMilliseconds,
        .extent = withOwners ? TickBlockExtent::Everything : TickBlockExtent::SystemSamples, .isReadToEnd = true, .wanted = spans}, shouldStop);
    const auto usePackedBefore = [&](TickPosition position) {
        while (const auto packed = packedTicks.takeBefore(position)) {
            const PackedTick& tick = packed->tick;
            use({tick.id, tick.utcMilliseconds, tick.system ? std::optional(unpackSystemSample(*tick.system)) : std::nullopt,
                withOwners && tick.replayIdentity ? owners.find(*tick.replayIdentity) : 0});
        }
    };
    const bool hasIdentities = withOwners && hasColumn(db, "ticks", "replay_identity");
    Statement rows(db, (std::string("SELECT " TICK_COLUMNS ",") + (hasIdentities ? "replay_identity" : "NULL") +
        " FROM ticks WHERE utc_ms>=?1 AND utc_ms<?2 ORDER BY utc_ms,id").c_str());
    for (const TimeSpan& span : spans) {
        rows.bind(1, span.fromUtcMilliseconds);
        rows.bind(2, span.toUtcMilliseconds);
        while (rows.stepRow()) {
            sqlite3_stmt* const row = rows.get();
            const TickPosition position{sqlite3_column_int64(row, TickColumn::UTC), sqlite3_column_int64(row, TickColumn::ID)};
            if (!packedTicks.isAtEnd()) usePackedBefore(position);
            use({position.second, position.first, readSystemSample(rows),
                hasIdentities ? owners.find(rows.readText(TickColumn::REPLAY_IDENTITY)) : 0});
        }
        rows.reset();
        usePackedBefore({span.toUtcMilliseconds, INT64_MIN});
    }
}

}  // namespace

std::vector<StoredEpisode> SQLiteReader::readEpisodes(const EpisodeQuery& query) const {
    std::vector<StoredEpisode> output;
    // An empty range overlaps nothing.
    if (query.from >= query.to) return output;
    const auto readLive = [&query] { return query.readLive ? query.readLive() : LiveEpisodes{}; };
    LiveSightings live{.before = readLive()};
    const ReadSnapshot snapshot(db_);
    const SavedHistory history = readSavedHistory(db_);
    EpisodeFinder finder(query, history);
    readEpisodeEvents(db_, query, finder);
    live.after = readLive();
    std::vector<FoundEpisode> found = finder.finish(live);
    const auto readTicksOf = [&](bool isOverlapUnsure) {
        std::vector<FoundEpisode*> episodes;
        for (FoundEpisode& episode : found) {
            if (episode.isOverlapUnsure == isOverlapUnsure) episodes.push_back(&episode);
        }
        readEpisodeTicks(episodes, std::bind_front(readTicksWithin, db_, shouldStop_.get()), history.firstTickUtcMilliseconds);
    };
    readTicksOf(true);
    const TimeSpan range{millis(query.from), millis(query.to)};
    std::erase_if(found, [&range](const FoundEpisode& episode) { return episode.isOverlapUnsure && !episode.overlaps(range); });
    if (std::cmp_greater(found.size(), query.limit)) found.erase(found.begin() + static_cast<std::ptrdiff_t>(query.limit), found.end());
    readTicksOf(false);
    AnomalyContextReader context(db_);
    const auto readEvent = [&context](const std::optional<EpisodeEvent>& event) -> std::optional<StoredAnomaly> {
        if (!event) return std::nullopt;
        StoredAnomaly stored = event->anomaly;
        context.read(stored);
        return stored;
    };
    for (const FoundEpisode& episode : found) {
        const EpisodeBounds& bounds = episode.ticks.bounds();
        output.push_back({.type = bounds.type, .started = readEvent(bounds.started), .stopped = readEvent(episode.stopped),
            .end = bounds.end, .lastHeldUtcMilliseconds = episode.findLastHeld(), .peak = episode.ticks.peak(), .position = episode.position});
    }
    return output;
}

std::vector<StoredGap> SQLiteReader::readGaps(const GapQuery& query) const {
    std::vector<StoredGap> output;
    // An empty range overlaps nothing, and a database older than gap tracking has no gaps.
    if (query.from >= query.to || !hasTable(db_, "monitoring_gaps")) return output;
    Statement gaps(db_, "SELECT id,start_utc_ms,end_utc_ms,cause FROM monitoring_gaps "
        "WHERE start_utc_ms<:to AND end_utc_ms>:from "
        "AND (start_utc_ms>:after_start OR (start_utc_ms=:after_start AND id>:after_id)) "
        "ORDER BY start_utc_ms,id LIMIT :limit");
    gaps.bind(":from", millis(query.from));
    gaps.bind(":to", millis(query.to));
    gaps.bind(":after_start", query.after ? query.after->utcMilliseconds : INT64_MIN);
    gaps.bind(":after_id", query.after ? query.after->id : std::int64_t{0});
    gaps.bind(":limit", query.limit);
    while (gaps.stepRow()) {
        output.push_back({sqlite3_column_int64(gaps.get(), 0), readGap(gaps, 1)});
    }
    return output;
}

std::optional<Clock::time_point> SQLiteReader::gapsRecordedSince() const {
    const std::optional<std::int64_t> recordedSince = readMetadataInteger(db_, GAPS_RECORDED_SINCE);
    if (!recordedSince) return std::nullopt;
    return fromMillis(*recordedSince);
}

std::vector<HistorySpan> SQLiteReader::readSpansBeingSummarized(Clock::time_point from, Clock::time_point to) const {
    std::vector<HistorySpan> spans;
    if (!isLongRange(from, to)) return spans;
    const ReadSnapshot snapshot(db_);
    std::set<std::int64_t> stretches;
    const auto isWithin = [&](std::int64_t stretch) { return stretch + SUMMARY_STRETCH.count() > millis(from) && stretch < millis(to); };
    if (hasTable(db_, "tick_blocks")) {
        Statement blocks(db_, ("SELECT first_utc_ms FROM tick_blocks INDEXED BY tick_blocks_header "
            "WHERE first_utc_ms>?1 AND first_utc_ms<?2 AND " + unsummarizedCondition(db_)).c_str());
        blocks.bind(1, millis(from) - SUMMARY_STRETCH.count());
        blocks.bind(2, millis(to));
        while (blocks.stepRow()) stretches.insert(findStretchStart(sqlite3_column_int64(blocks.get(), 0)));
    }
    // Ticks from an old version that saved every process are never summarized unless they are deleted, and come before all others.
    std::int64_t next = millis(from);
    if (hasTable(db_, "process_samples")) {
        next = std::max(next, scalar(db_, "SELECT coalesce((SELECT utc_ms+1 FROM ticks "
            "WHERE id=(SELECT max(tick_id) FROM process_samples)),-9223372036854775808)"));
    }
    const std::int64_t end = std::min(millis(to), scalar(db_, "SELECT coalesce(max(utc_ms),0) FROM ticks") - SUMMARIZING_DELAY.count());
    Statement ticks(db_, "SELECT min(utc_ms) FROM ticks WHERE utc_ms>=?1 AND utc_ms<?2");
    for (;;) {
        ticks.reset();
        ticks.bind(1, next);
        ticks.bind(2, end);
        if (!ticks.stepRow()) break;
        const auto found = ticks.readOptionalInteger(0);
        if (!found) break;
        const std::int64_t stretch = findStretchStart(*found);
        stretches.insert(stretch);
        next = stretch + SUMMARY_STRETCH.count();
    }
    for (const std::int64_t stretch : stretches | std::views::filter(isWithin)) addStretch(spans, stretch, millis(from), millis(to));
    return spans;
}

SystemSeriesResult SQLiteReader::readSystemSeries(const BucketedRangeQuery& query) const {
    SystemSeriesResult result{.buckets = layOutBuckets<SystemBucket>(query)};
    std::vector<SystemBucket>& output = result.buckets;
    std::vector<SystemTotal> totals(output.size());
    const ReadSnapshot snapshot(db_);
    const auto addSummary = [&](const HistorySummary& summary) {
        const auto bucket = findBucketOfStretch(query, summary.stretchUtcMilliseconds);
        if (bucket) totals.at(*bucket).add(summary.system);
    };
    result.detailDeleted = readTicklessSummaries(db_, millis(query.from), millis(query.to), SummaryExtent::System,
        shouldStop_.get(), addSummary);
    // First, so that helpers unpack while this thread reads the rows.
    PackedTickReader packedTicks(db_, {.fromUtcMilliseconds = millis(query.from), .toUtcMilliseconds = millis(query.to),
        .extent = TickBlockExtent::SystemSamples, .isReadToEnd = true}, shouldStop_.get(),
        canUseSummaries(query) ? SummarySink(addSummary) : SummarySink());
    // Added up here: grouping the rows in SQLite takes longer than reading them.
    Statement rows(db_, (std::string("SELECT ") + BUCKET_OF_TICK + ",cpu_percent,memory_used_bytes "
        "FROM ticks t WHERE t.utc_ms>=:from AND t.utc_ms<:to").c_str());
    bindBuckets(rows, query);
    while (rows.stepRow()) {
        sqlite3_stmt* const row = rows.get();
        SystemTotal& total = totals.at(static_cast<std::size_t>(sqlite3_column_int64(row, 0)));
        ++total.tickCount;
        // NULL on ticks without a system sample.
        if (sqlite3_column_type(row, 1) == SQLITE_NULL) continue;
        total.cpuUsagePercent.add(sqlite3_column_double(row, 1));
        total.memoryUsedBytes.add(sqlite3_column_int64(row, 2));
    }
    while (const auto packed = packedTicks.takeBefore(END_OF_HISTORY)) {
        SystemTotal& total = totals.at(findBucket(query, packed->tick.utcMilliseconds));
        ++total.tickCount;
        if (!packed->tick.system) continue;
        total.cpuUsagePercent.add(packed->tick.system->cpuPercent);
        total.memoryUsedBytes.add(packed->tick.system->memoryUsedBytes);
    }
    std::ranges::transform(output, totals, output.begin(), [](SystemBucket bucket, const SystemTotal& total) {
        bucket.tickCount = total.tickCount;
        bucket.cpuUsagePercent = total.cpuUsagePercent.summarize();
        bucket.memoryUsedBytes = total.memoryUsedBytes.summarize();
        return bucket;
    });
    return result;
}

void RetentionManager::apply(Clock::time_point now) {
    store_.pruneBefore(now - retentionPeriod_);
    store_.shrinkBriefly();
}

}  // namespace sentinel::storage
