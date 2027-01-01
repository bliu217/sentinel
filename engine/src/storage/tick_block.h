#pragma once

#include "sentinel/storage/sqlite_store.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/**
 * The lossless compressed form of a run of older ticks (ADR 0009). The store decides
 * which ticks a block holds, and keeps an `EncodedTickBlock` as one row.
 */
namespace sentinel::storage {

/** All ticks of a block were saved less than this after its first one. Part of the format: readers find blocks by it. */
constexpr std::chrono::milliseconds TICK_BLOCK_LENGTH = std::chrono::minutes(5);

/** One process group of a packed tick, holding its saved values as SQLite does. */
struct PackedProcessGroup {
    /** Index into `TickBlock::groupNames`. */
    std::uint32_t name{};
    std::optional<double> cpuPercent;
    std::int64_t workingSetBytes{};
    std::int64_t privateBytes{};
    std::int64_t processCount{};
    std::optional<std::int64_t> measuredProcessCount;
    [[nodiscard]] bool operator==(const PackedProcessGroup&) const = default;
};

struct PackedSystemSample {
    std::int64_t utcMilliseconds{};
    double cpuPercent{};
    std::int64_t memoryUsedBytes{};
    std::int64_t memoryAvailableBytes{};
    [[nodiscard]] bool operator==(const PackedSystemSample&) const = default;
};

struct PackedTick {
    std::int64_t id{};
    std::int64_t utcMilliseconds{};
    std::optional<PackedSystemSample> system;
    /** When the process groups were sampled; absent when the tick has no process data. */
    std::optional<std::int64_t> processUtcMilliseconds;
    /** In saved order. */
    std::vector<PackedProcessGroup> groups;
    /** What a retried save is recognised by; absent for ticks saved before it was recorded. */
    std::optional<std::string> replayIdentity;
    [[nodiscard]] bool operator==(const PackedTick&) const = default;
};

/** The ticks of one block, ordered by time, then id. Their anomalies stay in the anomaly tables. */
struct TickBlock {
    /** Each saved group name once, as UTF-8. */
    std::vector<std::string> groupNames;
    std::vector<PackedTick> ticks;
    [[nodiscard]] bool operator==(const TickBlock&) const = default;
};

/** A block that is damaged, or in a newer format than this version reads. */
class TickBlockError : public SQLiteError {
public:
    using SQLiteError::SQLiteError;
};

/** A block as it is saved. What is outside `data` lets a block be found and counted without unpacking it. */
struct EncodedTickBlock {
    /** When the block's first tick was saved. */
    std::int64_t firstUtcMilliseconds{};
    std::int64_t tickCount{};
    /** Which layout `data` has. */
    std::int64_t formatVersion{};
    /** Of the time, the count, and `data`. */
    std::int64_t checksum{};
    std::vector<std::byte> data;
};

/**
 * Compress `block`, which has at least one tick. Unpacks the result to check that nothing was lost,
 * because the original is deleted next. Throws std::runtime_error when Windows cannot compress it.
 */
[[nodiscard]] EncodedTickBlock encodeTickBlock(const TickBlock& block);
/** Undo `encodeTickBlock`. Throws TickBlockError rather than return anything but the original ticks. */
[[nodiscard]] TickBlock decodeTickBlock(const EncodedTickBlock& encoded);

}  // namespace sentinel::storage
