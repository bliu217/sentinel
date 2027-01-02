#pragma once

#include "storage/history_totals.h"
#include "storage/tick_block.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

/** The saved form of a History summary: statistics of ticks that can stand in for them in long ranges. */
namespace sentinel::storage {

/**
 * A summary covers ticks saved in one stretch of this length. Stretches start at whole multiples of it since
 * 1970, so that they line up with the buckets clients ask for. Part of the format.
 */
constexpr std::chrono::milliseconds SUMMARY_STRETCH = std::chrono::minutes(5);

/** When the stretch that `utcMilliseconds` lies in starts. */
[[nodiscard]] std::int64_t findStretchStart(std::int64_t utcMilliseconds);

/** A process group over the ticks of a summary. */
struct SummarizedGroup {
    GroupTotal values;
    GroupPresence presence;
};

/**
 * The statistics of some ticks of one stretch. Several summaries can share a stretch, each of other ticks:
 * what answers about the stretch then adds them up.
 */
struct HistorySummary {
    std::int64_t stretchUtcMilliseconds{};
    SystemTotal system;
    /** Each group once, whatever names the ticks saved it under. */
    std::vector<SummarizedGroup> groups;
};

/** What `saved`, of a packed tick, has to add to a group's totals. */
[[nodiscard]] inline SavedGroupValues valuesOf(const PackedProcessGroup& saved) {
    return {saved.cpuPercent, saved.workingSetBytes, saved.privateBytes, saved.processCount, saved.measuredProcessCount};
}

/** Summarize the ticks of `block`, one summary per stretch that has any, in order of time. */
[[nodiscard]] std::vector<HistorySummary> summarizeHistory(const TickBlock& block);

/** Add the statistics of other ticks of the same stretch to `summary`. */
void addToSummary(HistorySummary& summary, const HistorySummary& other);

/** A summary as it is saved. */
struct EncodedSummary {
    std::int64_t stretchUtcMilliseconds{};
    /** How many ticks it summarizes. */
    std::int64_t tickCount{};
    /** Which layout the data has. */
    std::int64_t formatVersion{};
    /** Of everything else here. */
    std::int64_t checksum{};
    std::vector<std::byte> data;
};

/** Throws std::runtime_error when Windows cannot compress it. */
[[nodiscard]] EncodedSummary encodeSummary(const HistorySummary& summary);

/** How far into a summary to read. */
enum class SummaryExtent { System, ProcessGroups };

/**
 * Undo `encodeSummary`; groups have no meaning in the result beyond `extent`. Throws SQLiteError when the
 * summary is damaged or in a newer format.
 */
[[nodiscard]] HistorySummary decodeSummary(const EncodedSummary& encoded, SummaryExtent extent);

}  // namespace sentinel::storage
