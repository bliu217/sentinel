#pragma once

#include "sentinel/monitoring/client.h"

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
 * - `topProcessGroups {from, to, metric, limit}`: process groups ranked by average CPU or
 *   working set over `[from, to)`, at most 100.
 * - `gaps {from, to, cursor?, limit?}`: monitoring gaps that overlap `[from, to)`, each with its
 *   start, end, and cause, in pages of `limit` as for `anomalies`, with `recordedSince`, the time
 *   gaps have been recorded since.
 * Group names match case-insensitively and by known executable alias, history saved under any
 * name of a group is that group's, and answers use canonical names.
 */
class HistoryQueries {
public:
    /** `sampleInterval` is the owner's time between sampling passes, which sets each bucket's expected ticks. */
    HistoryQueries(std::filesystem::path database, std::function<MonitoringState()> readState,
        std::chrono::milliseconds sampleInterval);
    HistoryQueries(std::filesystem::path database, std::function<MonitoringState()> readState,
        std::chrono::milliseconds sampleInterval, detail::HistoryInputs inputs);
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
