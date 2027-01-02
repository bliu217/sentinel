#pragma once

#include "sentinel/monitoring/client.h"
#include "sentinel/monitoring/monitor.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace sentinel::monitoring {

namespace detail { struct HistoryInputs; }

/**
 * The owner's answers to history queries (ADR 0003). Each query opens its own read-only
 * connection to the owner's database, separate from collection and saving, so a query never
 * delays a sampling pass or a save. Every result includes the current monitoring state, and
 * queries are answered while Recovering or Failed whenever the database can be read; otherwise
 * the answer is `Unavailable`. A query that runs past its time limit is `Unavailable` with
 * reason `Timeout`.
 *
 * Methods:
 * - `anomalies {from, to, types?, groups?, cursor?, limit?}`: anomalies that occurred in the UTC
 *   millisecond range `[from, to)`, with their captured process groups, in pages of `limit`,
 *   from 1 to 200 and 200 when absent.
 * - `episodes {from, to, types?, cursor?, limit?}`: whole anomaly episodes that overlap `[from, to)`, in
 *   pages as for `anomalies`, each with its start, null when no longer saved, its end, null when still in
 *   progress or not observed, which `endState` tells apart, the highest percentage of its saved ticks, null
 *   without any and marked as partial when some were deleted, and the process groups captured at either end. A sampling delay is a single moment.
 * - `systemSeries {from, to, bucket}`: system CPU and memory minimum, average, and maximum per
 *   bucket of `bucket` milliseconds over `[from, to)`, at most 1,000 buckets, each with its tick
 *   count and the ticks one per `sampleInterval` would have given. A bucket without ticks has
 *   null statistics.
 * - `processGroupSeries {from, to, bucket, groups}`: the same buckets per named process group,
 *   at most 20 names, with CPU over the passes on which a member was measured, working set and
 *   private bytes, and the bucket's lowest member coverage, null when unknown. When a requested
 *   group was saved on no tick in the range, the answer also has `unsavedGroups`, the names of those
 *   groups in request order; `savedGroupNames`, the groups the range did save, at most 100, those
 *   saved on the most ticks first and ties by name; and `savedGroupCount`, how many groups it
 *   saved in all. All three are absent when every requested group was saved.
 * - `topProcessGroups {from, to, metric, limit}`: process groups ranked over `[from, to)`, at most
 *   100, by `metric`: `Cpu`, average CPU over the ticks that measured the group; `CpuTime`, the sum
 *   of its CPU percentages over those ticks; or `Memory`, average working set. By `CpuTime` each
 *   group also has `cpuPercentOfRange`, that sum over the range's expected ticks: a lower bound on
 *   its average share of the machine's CPU, null when it was never measured or no tick was expected.
 *   It is not clamped: a range can hold slightly more ticks than expected, so it can slightly
 *   exceed the real share, even 100.
 * - `gaps {from, to, cursor?, limit?}`: monitoring gaps that overlap `[from, to)`, each with its
 *   start, end, and cause, in pages of `limit` as for `anomalies`, with `recordedSince`, the time
 *   gaps have been recorded since.
 * Series and rankings over more than 24 hours are answered from history summaries where they can stand in for
 * ticks, which makes them faster and changes nothing else. A series needs `from` and `bucket` to be multiples
 * of 5 minutes for that.
 *
 * They also have two lists of `{startUtcMs, endUtcMs}`: `detailDeleted`, recorded time whose ticks were deleted to
 * save space, of which a summary of each 5 minutes is left until it must go too, and is in the bucket that holds all
 * of them; and, for more than 24 hours, `beingSummarized`, older time in whole 5 minutes that takes longer to read until
 * the owner has summarized it. A `Timeout` over such time says so in its message.
 *
 * Group names match case-insensitively and by known executable alias, history saved under any
 * name of a group is that group's, and answers use canonical names.
 */
class HistoryQueries {
public:
    /**
     * `sampleInterval` is the owner's time between sampling passes, which sets each bucket's expected ticks.
     * `readEpisodesInProgress` is the monitor's `episodesInProgress`; without it, `episodes` finds none in progress.
     */
    HistoryQueries(std::filesystem::path database, std::function<MonitoringState()> readState,
        std::chrono::milliseconds sampleInterval, std::function<EpisodesInProgress()> readEpisodesInProgress = {});
    HistoryQueries(std::filesystem::path database, std::function<MonitoringState()> readState,
        std::chrono::milliseconds sampleInterval, detail::HistoryInputs inputs,
        std::function<EpisodesInProgress()> readEpisodesInProgress = {});
    ~HistoryQueries();
    HistoryQueries(const HistoryQueries&) = delete;
    HistoryQueries& operator=(const HistoryQueries&) = delete;
    /** Answer a history method; nothing when `method` is not one. Safe to call from several threads. */
    [[nodiscard]] std::optional<MethodAnswer> answer(const std::string& method,
        const nlohmann::json& params) const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sentinel::monitoring
