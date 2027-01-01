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
    std::uint32_t nameIndex{};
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

/** A block that is damaged, in a newer format than this version reads, or for which memory ran out. */
class TickBlockError : public SQLiteError {
public:
    using SQLiteError::SQLiteError;
};

/**
 * What describes a saved block outside its data, so blocks can be found and counted without unpacking
 * them. The same in every format, so each version can tell a newer block from a damaged one.
 */
struct TickBlockHeader {
    /** When the block's first tick was saved. */
    std::int64_t firstUtcMilliseconds{};
    std::int64_t tickCount{};
    /** Which layout the data has. */
    std::int64_t formatVersion{};
    std::int64_t dataChecksum{};
    /** Of everything above, so it shows damage without reading the data. */
    std::int64_t headerChecksum{};
    [[nodiscard]] bool operator==(const TickBlockHeader&) const = default;
};

/** A block as it is saved. */
struct EncodedTickBlock {
    TickBlockHeader header;
    std::vector<std::byte> data;
};

/** Set both checksums of `block` to match the rest of it. */
void sealTickBlock(EncodedTickBlock& block);
/** Whether `header` is as it was sealed. When it is not, even the time of its ticks is unknown. */
[[nodiscard]] bool isIntact(const TickBlockHeader& header);
/**
 * Compress `block`, which has at least one tick. Unpacks the result to check that nothing was lost,
 * because the original is deleted next. Throws std::runtime_error when Windows cannot compress it
 * or it is far larger than 5 minutes of ticks.
 */
[[nodiscard]] EncodedTickBlock encodeTickBlock(const TickBlock& block);
/** How far into a block's columns to unpack it: each value also unpacks what those before it do. */
enum class TickBlockExtent {
    /** Ids, times, and system samples. */
    SystemSamples,
    /** Process groups and when they were sampled. */
    ProcessGroups,
    /** Replay identities. */
    Everything,
};

/**
 * Undo `encodeTickBlock`. Throws TickBlockError rather than return anything but the original ticks.
 * Damaged data is found whatever the `extent`; what lies beyond it has no meaning in the result.
 */
[[nodiscard]] TickBlock decodeTickBlock(const EncodedTickBlock& encoded,
    TickBlockExtent extent = TickBlockExtent::Everything);

}  // namespace sentinel::storage
