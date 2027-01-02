#pragma once

#include "sentinel/attribution/anomaly_event.h"
#include "sentinel/telemetry/process_sample.h"
#include "sentinel/telemetry/system_collector.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

struct sqlite3;

namespace sentinel::storage {

/** Preserve the SQLite result code when opening or maintaining a store throws. */
class SQLiteError : public std::runtime_error {
public:
    SQLiteError(int code, const std::string& message) : std::runtime_error(message), code_(code) {}
    [[nodiscard]] int code() const noexcept { return code_; }
private:
    int code_;
};

/** Deleting history to fit the size cap failed, with the SQLite result code when SQLite refused it. */
class ShrinkFailure : public std::runtime_error {
public:
    ShrinkFailure(const std::string& message, std::optional<int> code) : std::runtime_error(message), code_(code) {}
    [[nodiscard]] std::optional<int> code() const noexcept { return code_; }
private:
    std::optional<int> code_;
};

enum class CommitOutcome { Committed, Uncommitted, Unresolved };
enum class WriteStage { BeforeCommit, AfterCommit, Maintenance };

/** A maintenance error never changes a known committed outcome. */
struct WriteResult {
    CommitOutcome outcome{CommitOutcome::Uncommitted};
    std::string error;
    std::optional<int> code;
    std::string maintenanceError;
    std::optional<int> maintenanceCode;
};

/** Why some maintenance could not be done, with the SQLite result code when SQLite refused it. */
struct MaintenanceFailure {
    std::string error;
    std::optional<int> code;
};

/** SQLite's own `PRAGMA synchronous` levels. */
enum class Synchronous { Off = 0, Normal = 1, Full = 2, Extra = 3 };

/** How a connection journals and syncs its writes. */
struct JournalSettings {
    std::string mode;
    Synchronous synchronous{};
};

struct StoredAnomaly {
    std::int64_t id{};
    detection::EventType type{};
    detection::EventState state{};
    double value{};
    std::int64_t occurredUtcMilliseconds{};
    std::int64_t observedUtcMilliseconds{};
    std::optional<attribution::ProcessContext> processContext;
};

/** Ticks that follow each other: those saved from `firstUtcMilliseconds` until `endUtcMilliseconds`. */
struct TickRun {
    std::int64_t firstUtcMilliseconds{};
    std::int64_t endUtcMilliseconds{};
};

struct StoredTick {
    std::int64_t id{};
    std::int64_t utcMilliseconds{};
    std::optional<telemetry::SystemSample> system;
    std::optional<telemetry::ProcessGroupSnapshot> processContext;
    std::vector<StoredAnomaly> anomalies;
};

/**
 * Where a page ends: the time and id of its last item. Pages are ordered by that time, then id:
 * an anomaly's occurrence time, or a gap's start time.
 */
struct PageCursor {
    std::int64_t utcMilliseconds{};
    std::int64_t id{};
};

/** Anomalies that occurred in `[from, to)`, optionally of some types or involving some process groups. */
struct AnomalyQuery {
    std::chrono::system_clock::time_point from;
    std::chrono::system_clock::time_point to;
    /** Empty selects every type. */
    std::vector<detection::EventType> types;
    /**
     * Captured process group names, matched ignoring case as Windows file names are (any
     * script, accents kept); empty selects every anomaly.
     */
    std::vector<std::wstring> groups;
    /** Start after this anomaly; absent starts at `from`. */
    std::optional<PageCursor> after;
    /** The most anomalies to read; the caller sets its page size. */
    std::int64_t limit{};
};

/** How an anomaly episode ended, as far as history can tell. */
enum class EpisodeEnd {
    /** Its Stopped event was saved. */
    Observed,
    /** It has not ended: the running owner still sees it. */
    InProgress,
    /** Its monitoring generation ended first, so nobody saw when it stopped. */
    NotObserved,
};

/** The highest percentage measured in an episode, and when: the earliest time if more than one had it. */
struct EpisodePeak {
    double percent{};
    std::int64_t utcMilliseconds{};
    /** Some ticks of the episode were deleted, so it may have been higher. */
    bool isPartial{};
};

/** One whole anomaly episode, or one sampling delay, which is a single moment: its `started` alone. */
struct StoredEpisode {
    detection::EventType type{};
    /** Its Started event, or Occurred for a sampling delay; absent when that is no longer saved. */
    std::optional<StoredAnomaly> started;
    /** Its Stopped event; present exactly when an episode's `end` is Observed. */
    std::optional<StoredAnomaly> stopped;
    EpisodeEnd end{};
    /** The last saved tick on which it is known to have held, when its end is not Observed; absent when that is unknown. */
    std::optional<std::int64_t> lastHeldUtcMilliseconds;
    /** Over those of its ticks that are still saved with a system sample; absent without any. */
    std::optional<EpisodePeak> peak;
    /** Its place in the order of pages. */
    PageCursor position;
};

/** An episode that the running owner sees in progress. */
struct LiveEpisode {
    detection::EventType type{};
    std::int64_t startedUtcMilliseconds{};
};

struct LiveEpisodes {
    /** Those whose Started event was saved. */
    std::vector<LiveEpisode> saved;
    /** Those whose Started event is being saved: it may be in the database already. */
    std::vector<LiveEpisode> beingSaved;
};

/** Whole episodes that overlap `[from, to)`, and sampling delays that occurred in it. */
struct EpisodeQuery {
    std::chrono::system_clock::time_point from;
    std::chrono::system_clock::time_point to;
    /** Empty selects every type. */
    std::vector<detection::EventType> types;
    /**
     * Which episodes the owner of the database sees in progress at the moment it is called; without it, none.
     * Only the owner can tell them from those whose end was not observed.
     */
    std::function<LiveEpisodes()> readLive;
    /** Start after this episode; absent starts at the first one. */
    std::optional<PageCursor> after;
    /** The most episodes to read; the caller sets its page size. */
    std::int64_t limit{};
};

/**
 * The range `[from, to)` split into buckets that ticks are summarised per. Buckets start at
 * `from` and step by `bucket`; the last one ends at `to`, so it may be shorter. Times are whole
 * milliseconds, `from <= to`, and `bucket` is positive.
 */
struct BucketedRangeQuery {
    std::chrono::system_clock::time_point from;
    std::chrono::system_clock::time_point to;
    std::chrono::milliseconds bucket{};
    /** How many buckets cover the range; none when `from == to`. */
    [[nodiscard]] std::int64_t bucketCount() const;
};

/** The minimum, average, and maximum of one system measurement over the ticks that had it. */
template<class T>
struct MeasurementSummary {
    T minimum{};
    double average{};
    T maximum{};
};

/** One bucket of a system series; summaries are absent when none of its ticks, if any, had a system sample. */
struct SystemBucket {
    std::chrono::system_clock::time_point start;
    std::chrono::system_clock::time_point end;
    std::int64_t tickCount{};
    std::optional<MeasurementSummary<double>> cpuUsagePercent;
    std::optional<MeasurementSummary<std::int64_t>> memoryUsedBytes;
};

/** How many of a process group's members had a CPU measurement on one sampling pass. */
struct ProcessGroupCoverage {
    std::int64_t measuredProcessCount{};
    std::int64_t processCount{};
};

/**
 * One process group summarised over the ticks that saved it. CPU covers only the ticks on which
 * at least one member was measured; memory covers every one of them. Summaries are absent when no
 * tick qualifies.
 */
struct ProcessGroupStatistics {
    /** Ticks that saved the group, whether or not any member was measured. */
    std::int64_t tickCount{};
    std::optional<MeasurementSummary<double>> cpuUsagePercent;
    std::optional<MeasurementSummary<std::int64_t>> workingSetBytes;
    std::optional<MeasurementSummary<std::int64_t>> privateBytes;
    /**
     * The tick with the smallest measured share of members; absent without a tick that saved
     * members, or when any tick was saved before measured-member counts were recorded, so
     * coverage is unknown.
     */
    std::optional<ProcessGroupCoverage> lowestCoverage;
};

/** The part `[start, end)` of history. */
struct HistorySpan {
    std::chrono::system_clock::time_point start;
    std::chrono::system_clock::time_point end;
};

/** A system series over a range. */
struct SystemSeriesResult {
    std::vector<SystemBucket> buckets;
    /**
     * The parts of the range that were recorded and whose ticks were deleted to save space, in order. A summary is kept of
     * each 5 minutes until it must go too, and is in the bucket that holds all of them: one that a bucket's edge, or an
     * end of the range, cuts through is in none. Of time before gaps were recorded, only these summaries tell, in
     * whole 5 minutes.
     */
    std::vector<HistorySpan> detailDeleted;
};

struct ProcessGroupBucket {
    std::chrono::system_clock::time_point start;
    std::chrono::system_clock::time_point end;
    ProcessGroupStatistics statistics;
};

/** One requested process group's buckets, in time order. */
struct ProcessGroupSeries {
    /** The group as the request named it. */
    std::wstring name;
    std::vector<ProcessGroupBucket> buckets;
};

/** The requested process groups' series over a range, and which groups the range saved. */
struct ProcessGroupSeriesResult {
    std::vector<ProcessGroupSeries> series;
    /** Canonical names of the requested groups saved on no tick in the range, each group once, in request order. */
    std::vector<std::wstring> unsavedGroups;
    /**
     * Canonical names of every group saved in the range, each group once: those saved on the most
     * ticks first, ties by name ignoring case.
     */
    std::vector<std::wstring> savedGroups;
    /** As `SystemSeriesResult::detailDeleted`. */
    std::vector<HistorySpan> detailDeleted;
};

/** What a ranking orders process groups by, highest first. */
enum class ProcessGroupMetric {
    /** Average CPU over the ticks that measured the group. */
    Cpu,
    /** Average working set over the ticks that saved the group. */
    Memory,
    /** The sum of the group's CPU percentages, `RankedProcessGroup::cpuPercentSum`. */
    CpuTime,
};

/** Process groups saved in `[from, to)`, ranked by `metric`. */
struct ProcessGroupRankingQuery {
    std::chrono::system_clock::time_point from;
    std::chrono::system_clock::time_point to;
    ProcessGroupMetric metric{};
    /** The most groups to return. */
    std::int64_t limit{};
};

struct RankedProcessGroup {
    /** The group's canonical name, as grouping spells it. */
    std::wstring name;
    ProcessGroupStatistics statistics;
    /**
     * The group's saved CPU percentages of the whole machine, added up over the ticks on which at
     * least one member was measured; absent when no tick measured one.
     */
    std::optional<double> cpuPercentSum;
};

struct ProcessGroupRanking {
    std::vector<RankedProcessGroup> groups;
    /** As `SystemSeriesResult::detailDeleted`, for a single bucket. */
    std::vector<HistorySpan> detailDeleted;
};

/**
 * Why the monitoring owner saved no ticks for a while. These integers are stored, so each value
 * keeps its meaning however the list is reordered.
 */
enum class GapCause {
    /** Persistence failed and the owner was recovering. */
    Recovery = 0,
    /** No owner ran after the previous owner stopped cleanly. */
    OwnerStopped = 1,
    /**
     * No owner ran after the previous owner ended without a clean stop: a crash, a power loss, or being
     * ended by force, which includes a sign-out or shutdown that Windows did not let it stop for.
     */
    OwnerInterrupted = 2,
    /** The machine was asleep or hibernating. */
    Suspension = 3,
};

/** A monitoring gap: from the last tick saved before it to the time saving resumed. */
struct MonitoringGap {
    std::chrono::system_clock::time_point start;
    std::chrono::system_clock::time_point end;
    GapCause cause{};
};

struct StoredGap {
    std::int64_t id{};
    MonitoringGap gap;
};

/** Gaps that overlap `[from, to)`: they start before `to` and end after `from`. */
struct GapQuery {
    std::chrono::system_clock::time_point from;
    std::chrono::system_clock::time_point to;
    /** Start after this gap; absent starts at the first overlapping gap. */
    std::optional<PageCursor> after;
    /** The most gaps to read; the caller sets its page size. */
    std::int64_t limit{};
};

class SQLiteStore {
public:
    /**
     * Open or create the database at `path`, keeping it within `maxBytes`; 0 means no cap. A cap
     * must be at least 128 KiB, so the schema and one tick fit beside it: the minimum rose from
     * 64 KiB when the monitoring gaps table was added.
     */
    explicit SQLiteStore(const std::filesystem::path& path, std::uint64_t maxBytes = 2ULL * 1024 * 1024 * 1024,
        std::function<void(WriteStage)> writeCheckpoint = {});
    ~SQLiteStore();
    SQLiteStore(const SQLiteStore&) = delete;
    SQLiteStore& operator=(const SQLiteStore&) = delete;

    /**
     * Save or reconcile one stable identity, including across connection reopen. A `gap` that
     * ended with this tick is saved in the same transaction, so it is recorded exactly when the tick is.
     */
    [[nodiscard]] WriteResult saveTick(const std::string& identity,
        std::chrono::system_clock::time_point tickUtc,
        const std::optional<telemetry::SystemSample>& system,
        const std::optional<telemetry::ProcessGroupSnapshot>& processContext,
        const std::vector<attribution::AnomalyEvent>& anomalies,
        const std::optional<MonitoringGap>& gap = std::nullopt);

    void writeTick(
        std::chrono::system_clock::time_point tickUtc,
        const std::optional<telemetry::SystemSample>& system,
        const std::optional<telemetry::ProcessGroupSnapshot>& processContext,
        const std::vector<attribution::AnomalyEvent>& anomalies,
        const std::optional<MonitoringGap>& gap = std::nullopt);
    /**
     * Record that a monitoring owner started at `now`. The first owner start on a database begins
     * gap tracking there: earlier history is never given gaps. Otherwise the time since the last
     * saved tick, packed or not, is recorded as an OwnerStopped gap when the previous owner recorded a
     * clean stop, and as OwnerInterrupted when it did not.
     */
    void recordOwnerStart(std::chrono::system_clock::time_point now);
    /** Record that the monitoring owner stopped cleanly, so the next owner start reads its downtime as OwnerStopped. */
    void recordCleanStop(std::chrono::system_clock::time_point now);
    /**
     * Delete ticks before `cutoff`, packed or not, with their anomalies, the anomalies observed before it
     * whose tick is already gone, and the gaps that ended by then; a gap spanning the cutoff keeps only its
     * part from the cutoff on. Gaps are then recorded since no earlier than `cutoff`. A block that spans the
     * cutoff is packed again without the deleted ticks, which can take the database slightly past its cap
     * until `shrinkOnce`. A block that cannot be read is deleted with its anomalies once every tick it
     * could hold is before `cutoff`. Its description is saved twice, in its row and in an index; only
     * when both are damaged is its age unknown, and the block never deleted. Damage to one is repaired from
     * the other when it stands in the way of deleting.
     *
     * History summaries whose ticks are gone are deleted once all of their 5 minutes are before `cutoff`.
     *
     * What is left of a block that is cut gets new history summaries. Failing to save these does not stop the
     * deletion: `takeSummaryFailure` tells of it, and queries read the ticks instead.
     */
    void pruneBefore(std::chrono::system_clock::time_point cutoff);
    /**
     * When the database is larger than its cap, delete a few of the oldest ticks, packed or not, and keep a history
     * summary of them. Returns whether there is more to delete that can be deleted now. Their anomalies and every gap stay
     * until `pruneBefore`. When only the latest tick is left, a few of the oldest summaries without ticks go instead,
     * and after those the oldest anomalies without ticks. Throws when the database does not fit even then.
     *
     * Blocks that cannot be read go in their turn, as `pruneBefore` describes, and leave the summaries saved with them.
     * Ticks that could be summarized but for a failure are not deleted: then this returns false before the database
     * fits, and `takeSummaryFailure` tells why. The database still does not grow.
     *
     * With `shouldStop` it gives way as `packTicks` does.
     */
    bool shrinkOnce(const std::function<bool()>& shouldStop = {});
    /**
     * `shrinkOnce` until the database fits its cap, but only one time when it is far over it, as when that was lowered.
     * Saving a tick does this too, so neither holds up sampling.
     */
    void shrinkBriefly();
    /** Whether the database is larger than its cap, as when the cap was lowered. */
    [[nodiscard]] bool isOverCap() const;
    /**
     * The oldest run of ticks that can be packed, at most `length` long, or nothing when there is none.
     * `length` is at most 5 minutes. Only ticks whose 5 minutes ended by `before` count, so no tick from then
     * on is packed, and packing each run as it is found does not leave small blocks. Ticks with per-process
     * rows from old versions cannot be packed, nor are those of a run given to `leaveUnpacked` found again.
     *
     * Throws `SQLITE_INTERRUPT` soon after `shouldStop` returns true. The next call then looks on from there.
     */
    [[nodiscard]] std::optional<TickRun> findPackableTicks(std::chrono::system_clock::time_point before,
        std::chrono::milliseconds length, const std::function<bool()>& shouldStop = {});
    /**
     * Pack the ticks of `run` that still have rows into one losslessly compressed block (ADR 0009), save the
     * history summary of each 5-minute stretch they are in, and return how many ticks they are, or nothing when
     * they would need more space packed than the size cap leaves. Packed ticks keep their ids and anomalies and
     * read back unchanged. Without success every tick stays as it was, and no summary is saved.
     *
     * Packing gives way: it throws `SQLITE_INTERRUPT` soon after `shouldStop` returns true, and
     * `SQLITE_BUSY` at once when another connection is writing. Only the commit that ends it is not cut
     * short. It adds to the write-ahead log and never empties it: that is for `emptyLog`.
     */
    [[nodiscard]] std::optional<std::int64_t> packTicks(const TickRun& run, const std::function<bool()>& shouldStop = {});
    /** Have `findPackableTicks` go on after `run`, which `packTicks` can still pack. */
    void leaveUnpacked(const TickRun& run);
    /**
     * Find the next block of packed ticks that lacks history summaries, as those an older version made do. Returns
     * false when there is none left. Blocks with summaries are looked through only once.
     */
    [[nodiscard]] bool findUnsummarizedBlock(const std::function<bool()>& shouldStop = {});
    /**
     * Save the history summaries of the block found, and go on after it. Without any for a block that cannot be read.
     * Returns false when they need more space than the size cap leaves. Gives way as `packTicks` does, and without
     * success leaves everything as it was.
     */
    [[nodiscard]] bool summarizeBlock(const std::function<bool()>& shouldStop = {});
    /** Have `findUnsummarizedBlock` go on after the block found, and `takeSummaryFailure` tell of `failure` if there is one. */
    void passFoundBlock(std::optional<MaintenanceFailure> failure = std::nullopt);
    /** Whether a failure left a block without history summaries that `findUnsummarizedBlock` does not find. */
    [[nodiscard]] bool hasMissedSummaries() const noexcept;
    /** Have `findUnsummarizedBlock` begin again with the oldest block. */
    void findMissedSummaries();
    /**
     * Delete a little of the oldest history although the database fits its cap, as `shrinkOnce` describes. Returns
     * whether it did. Gives way as `packTicks` does.
     */
    [[nodiscard]] bool makeRoom(const std::function<bool()>& shouldStop = {});
    /**
     * Shrink the database file by the space that deleting and packing freed, page by page until `shouldStop`
     * returns true. Returns whether none is left that can be returned. Saving reuses what is.
     */
    [[nodiscard]] bool returnFreedSpace(const std::function<bool()>& shouldStop = {});
    /**
     * Move what the write-ahead log holds into the database file, as far as readers allow, without waiting for
     * them. Cannot be cut short, and takes longer the more the log holds.
     */
    void emptyLog();
    /**
     * Whether the write-ahead log is long enough to be worth emptying. Otherwise the save that makes it about
     * 4 MiB long empties it, which can take long on a slow disk.
     */
    [[nodiscard]] bool isLogLong() const noexcept;
    [[nodiscard]] std::vector<StoredTick> readTicks(
        std::chrono::system_clock::time_point from,
        std::chrono::system_clock::time_point to,
        std::int64_t afterUtcMilliseconds = INT64_MIN,
        std::int64_t afterId = 0,
        std::int64_t limit = 256) const;
    /**
     * The last failure to keep history summaries up to date, while ticks were deleted by retention, for the size
     * cap or to make room for a save, or as given to `passFoundBlock`, or nothing when there was none since the last call.
     */
    [[nodiscard]] std::optional<MaintenanceFailure> takeSummaryFailure() { return std::exchange(summaryFailure_, std::nullopt); }
    [[nodiscard]] const std::string& storeId() const noexcept { return storeId_; }
    /** Report how this owner connection journals and syncs its writes. */
    [[nodiscard]] JournalSettings journalSettings() const;

private:
    enum class SpaceFor { Save, Limit };
    enum class SpaceMade {
        Some,
        /** Nothing that may go is left. */
        None,
        /** What is next to go could not be summarized. */
        NotYet,
    };
    /** Delete a little of the oldest history as `shrinkOnce` describes. For a save, also ticks that cannot be summarized. */
    [[nodiscard]] SpaceMade deleteOldest(SpaceFor purpose, const std::function<bool()>& shouldStop = {});
    /** Have `takeSummaryFailure` tell of `failure`, if there is one. */
    void noteSummaryFailure(std::optional<MaintenanceFailure> failure);
    /** Forget gaps before `cutoffUtcMilliseconds` and advance the time gaps are recorded since to it. */
    void forgetGapsBefore(std::int64_t cutoffUtcMilliseconds);
    [[nodiscard]] std::uint64_t allocatedBytes() const;
    /** SQLite's write-ahead log hook: note how long the log is after a commit, and empty one that is too long. */
    static int finishCommit(void* store, sqlite3* db, const char* schema, int logPages);
    void writeTickOnce(
        const std::string& identity, std::chrono::system_clock::time_point tickUtc,
        const std::optional<telemetry::SystemSample>& system,
        const std::optional<telemetry::ProcessGroupSnapshot>& processContext,
        const std::vector<attribution::AnomalyEvent>& anomalies,
        const std::optional<MonitoringGap>& gap);

    sqlite3* db_{};
    std::uint64_t maxBytes_{};
    std::string storeId_;
    std::function<void(WriteStage)> writeCheckpoint_;
    std::optional<MaintenanceFailure> summaryFailure_;
    bool hasMissedSummaries_{};
    /** The first tick's time and the id of the block `findUnsummarizedBlock` last looked at: the one found, if it found one. */
    std::pair<std::int64_t, std::int64_t> lastSearchedBlock_{INT64_MIN, INT64_MIN};
    /** The time and id from which to look for ticks to pack: every earlier one is packed, or not to be found. */
    std::pair<std::int64_t, std::int64_t> packFrom_{INT64_MIN, INT64_MIN};
    /** How many pages the write-ahead log held after the last commit, or 0 once all of it was moved. */
    int logPages_{};
    /** Unset while a commit must be quick, and so leave a long log alone. */
    bool canCommitEmptyLog_{true};
};

/**
 * A read-only connection to an existing database. It never creates, migrates, vacuums, or writes the
 * database, so it cannot change history or delay the owner's commits, and it works whether or not an
 * owner runs. Beside a write-ahead-logged database it may leave SQLite's empty -wal and -shm side
 * files, which the next owner reuses. A database an older owner left mid-save is refused until an
 * owner has started and rolled that save back.
 */
class SQLiteReader {
public:
    /**
     * Open `path` read-only. With `shouldStop`, every wait and read on this connection, opening
     * and unpacking included, gives up once it returns true: a lock wait throws an `SQLiteError` with
     * code `SQLITE_BUSY`, and work in progress one with code `SQLITE_INTERRUPT`. Without it, a lock
     * is waited for up to five seconds.
     *
     * Whatever reads ticks reads them packed or not, each once even while ticks are being packed. It throws
     * `SQLiteError` when a block it needs is damaged or in a newer format, or when any block is damaged so
     * that the time of its ticks is unknown.
     *
     * Series and rankings over more than 24 hours use the history summaries saved with packed ticks instead of
     * these ticks, where a whole block lies in the range, and a series only when its buckets line up with the
     * summaries' 5-minute stretches. The answer is the same, except for how averages and sums are rounded.
     * It then needs no block that a summary stands in for, so damage to such a block's ticks goes unnoticed.
     *
     * Only one thread at a time may use a reader.
     */
    explicit SQLiteReader(const std::filesystem::path& path, std::function<bool()> shouldStop = {});
    ~SQLiteReader();
    SQLiteReader(const SQLiteReader&) = delete;
    SQLiteReader& operator=(const SQLiteReader&) = delete;

    /**
     * One page of the ticks saved in `[from, to)`, in order of time, then id, after the given position.
     */
    [[nodiscard]] std::vector<StoredTick> readTicks(
        std::chrono::system_clock::time_point from,
        std::chrono::system_clock::time_point to,
        std::int64_t afterUtcMilliseconds = INT64_MIN,
        std::int64_t afterId = 0,
        std::int64_t limit = 256) const;
    /** One page of anomalies in occurrence order, each with its captured process groups. */
    [[nodiscard]] std::vector<StoredAnomaly> readAnomalies(const AnomalyQuery& query) const;
    /**
     * One page of the anomalies observed in `[from, to)` whose tick was deleted to save space, which no tick read has,
     * in order of their ids after `afterId`.
     */
    [[nodiscard]] std::vector<StoredAnomaly> readTicklessAnomalies(std::chrono::system_clock::time_point from,
        std::chrono::system_clock::time_point to, std::int64_t afterId = 0, std::int64_t limit = 256) const;
    /**
     * One page of whole episodes in order of their start, with their captured process groups and their peaks,
     * which are read from the ticks. An episode keeps its place in that order as it goes on and ends.
     */
    [[nodiscard]] std::vector<StoredEpisode> readEpisodes(const EpisodeQuery& query) const;
    /** Every bucket of the range in time order, those without ticks included; the caller bounds `bucketCount`. */
    [[nodiscard]] SystemSeriesResult readSystemSeries(const BucketedRangeQuery& query) const;
    /**
     * The parts of `[from, to)` whose ticks still wait for a history summary, in whole 5 minutes, in order: reading a
     * long range takes longer there. Always empty for a range of up to 24 hours, which no summary answers.
     */
    [[nodiscard]] std::vector<HistorySpan> readSpansBeingSummarized(std::chrono::system_clock::time_point from,
        std::chrono::system_clock::time_point to) const;
    /**
     * The series of each of `groups`, in the order named and laid out as `readSystemSeries` lays them
     * out, from one read of the range however many groups are named. A group is any name of it,
     * its canonical name or a known executable alias, in any case; what was saved under any of those
     * names is the group's. The same read finds which groups the range saved.
     */
    [[nodiscard]] ProcessGroupSeriesResult readProcessGroupSeries(
        const BucketedRangeQuery& query, const std::vector<std::wstring>& groups) const;
    /**
     * The highest-ranked process groups of the range, ties broken by name. Whatever was saved under
     * any name of one group ranks as that group.
     */
    [[nodiscard]] ProcessGroupRanking readTopProcessGroups(const ProcessGroupRankingQuery& query) const;
    /**
     * One page of the gaps overlapping the query's range, ordered by start time. A stored cause
     * this version does not know throws `SQLiteError` rather than reading as a known one.
     */
    [[nodiscard]] std::vector<StoredGap> readGaps(const GapQuery& query) const;
    /**
     * Since when gaps have been recorded: no gap is recorded before it. Absent until a monitoring
     * owner that records gaps has started on this database.
     */
    [[nodiscard]] std::optional<std::chrono::system_clock::time_point> gapsRecordedSince() const;
    [[nodiscard]] const std::string& storeId() const noexcept { return storeId_; }

private:
    sqlite3* db_{};
    std::string storeId_;
    std::unique_ptr<std::function<bool()>> shouldStop_;
};

class RetentionManager {
public:
    RetentionManager(SQLiteStore& store, std::chrono::days retentionPeriod)
        : store_(store), retentionPeriod_(retentionPeriod) {}
    /** Delete history older than the retention period before `now`, then have the database fit its size cap or come closer to it. */
    void apply(std::chrono::system_clock::time_point now);

private:
    SQLiteStore& store_;
    std::chrono::days retentionPeriod_;
};

/**
 * Keeps history small, a little at a time, for the owner to call between sampling passes: shrinks a database that is
 * larger than its cap, packs the ticks older than an hour, and summarizes the history that an older version packed.
 */
class HistoryMaintainer {
public:
    explicit HistoryMaintainer(SQLiteStore& store) : store_(store) {}
    /**
     * Pack at most one block of the ticks older than an hour at `now`, all of one 5-minute stretch that a history
     * summary covers, and give the space it freed back to the file. Soon after `shouldStop` returns true it gives
     * up, to go on at the next call, and packs fewer ticks at a time until calls have been long enough for a while.
     * Returns whether there may be more to do; otherwise a call is worth it once more ticks have aged or the
     * write-ahead log has grown.
     *
     * Deletes the oldest history first, for as long as it may, when the database is larger than its cap. With nothing
     * to pack, it summarizes one block that has no history summaries. That goes on where it was, also in another
     * process. A failure is for `SQLiteStore::takeSummaryFailure` to tell, and the block is tried again after an hour.
     *
     * Throws `ShrinkFailure` when deleting fails; what it deleted before that stays deleted. Throws another exception when
     * packing fails or never gets done in the time given. Every tick is then still saved as it was. The next calls go on with newer ticks. Ticks that failed are tried again after an hour, once there
     * are no newer ones to pack, so they never keep those waiting.
     */
    [[nodiscard]] bool step(std::chrono::system_clock::time_point now, const std::function<bool()>& shouldStop = {});

private:
    /** Ticks that could not be packed, and when that was. */
    struct PassedOverRun {
        TickRun run;
        std::chrono::system_clock::time_point failedAt;
    };

    /** The next ticks to pack: new ones first, then the first of `passedOver_` if it is due. */
    [[nodiscard]] std::optional<TickRun> findRun(std::chrono::system_clock::time_point now, const std::function<bool()>& shouldStop);
    /** Leave `run` unpacked until it is its turn again. */
    void passOver(const TickRun& run, std::chrono::system_clock::time_point now);
    /** Finish what earlier steps or saves left to clean up. Returns whether that took this step. */
    [[nodiscard]] bool cleanUpFirst(const std::function<bool()>& shouldStop);
    /** Pack `run`, or pass it over when that fails. */
    void pack(const TickRun& run, std::chrono::system_clock::time_point now, const std::function<bool()>& shouldStop);
    /** Delete history while the database is over its cap. Returns whether it deleted any. */
    [[nodiscard]] bool shrink(const std::function<bool()>& shouldStop);
    /** Summarize one block that lacks it. Returns whether there may be more to do. */
    [[nodiscard]] bool summarizeNext(std::chrono::system_clock::time_point now, const std::function<bool()>& shouldStop);
    /** Forget that the ticks of `run` were passed over. */
    void removePassedOver(const TickRun& run);
    /** Have the next runs be half as long, as a step took longer than it may. */
    void shortenRuns();
    /** Return the space that packing freed and empty the log. Returns whether `shouldStop` left time to. */
    [[nodiscard]] bool cleanUp(const std::function<bool()>& shouldStop);

    SQLiteStore& store_;
    /** The runs passed over, in the order they failed. */
    std::deque<PassedOverRun> passedOver_;
    /** The last block packed still needs `cleanUp`. */
    bool isCleanupDue_{};
    /** How many times 5 minutes were halved for the length of a run, so that packing one fits a call. */
    int halvings_{};
    /** How many runs in a row were packed in time since their length last changed. */
    int packedInTimeCount_{};
    /** How many times in a row packing ran out of time. */
    int cutShortCount_{};
    /** The same for summarizing a block. */
    int summaryCutShortCount_{};
    /** When blocks without summaries were last looked for from the oldest on, and none were left. */
    std::optional<std::chrono::system_clock::time_point> summarizedAt_;
};

}  // namespace sentinel::storage
