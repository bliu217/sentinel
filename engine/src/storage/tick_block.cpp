#include "storage/tick_block.h"

#include "storage/format_version.h"
#include "storage/packed_data.h"

#include <sqlite3.h>

#include <algorithm>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>

namespace sentinel::storage {
namespace {

/** The layout `transferBlock` describes. Reading older layouts stays possible; a newer one is refused. */
constexpr std::int64_t FORMAT_VERSION = 1;

template<class Stream>
void transferSystemSamples(Stream& stream, const std::vector<PackedTick*>& ticks) {
    for (PackedTick* tick : ticks) transferDifference(stream, tick->system->utcMilliseconds, tick->utcMilliseconds);
    std::int64_t previous = 0;
    for (PackedTick* tick : ticks) transferNext(stream, tick->system->memoryUsedBytes, previous);
    // Used and available memory add up to the installed memory, which hardly ever changes.
    previous = 0;
    for (PackedTick* tick : ticks) {
        const auto used = static_cast<std::uint64_t>(tick->system->memoryUsedBytes);
        auto total = static_cast<std::int64_t>(used + static_cast<std::uint64_t>(tick->system->memoryAvailableBytes));
        transferNext(stream, total, previous);
        tick->system->memoryAvailableBytes = static_cast<std::int64_t>(static_cast<std::uint64_t>(total) - used);
    }
    std::vector<double*> cpu;
    for (PackedTick* tick : ticks) cpu.push_back(&tick->system->cpuPercent);
    transferNumbers(stream, cpu);
}

/** Every group of every tick, in order. Measurements are differences from the same group's last one. */
template<class Stream>
void transferGroups(Stream& stream, const std::vector<PackedProcessGroup*>& groups, std::size_t nameCount) {
    for (PackedProcessGroup* group : groups) {
        std::uint64_t nameIndex = group->nameIndex;
        stream.transferUnsigned(nameIndex);
        if (nameIndex >= nameCount) throw std::runtime_error("unknown group name");
        group->nameIndex = static_cast<std::uint32_t>(nameIndex);
    }
    for (PackedProcessGroup* group : groups) stream.transferPresence(group->cpuPercent);
    for (PackedProcessGroup* group : groups) stream.transferPresence(group->measuredProcessCount);
    for (std::int64_t PackedProcessGroup::* const value : {&PackedProcessGroup::workingSetBytes,
            &PackedProcessGroup::privateBytes, &PackedProcessGroup::processCount}) {
        std::vector<std::int64_t> previous(nameCount);
        for (PackedProcessGroup* group : groups) transferNext(stream, group->*value, previous[group->nameIndex]);
    }
    for (PackedProcessGroup* group : groups) {
        if (group->measuredProcessCount) transferDifference(stream, *group->measuredProcessCount, group->processCount);
    }
    std::vector<double*> cpu;
    for (PackedProcessGroup* group : groups) {
        if (group->cpuPercent) cpu.push_back(&*group->cpuPercent);
    }
    transferNumbers(stream, cpu);
}

/** Identities of one owner differ only in their last digits, so each keeps only what the one before it lacks. */
template<class Stream>
void transferIdentities(Stream& stream, const std::vector<PackedTick*>& ticks) {
    std::string previous;
    std::size_t totalLength = 0;
    for (PackedTick* tick : ticks) {
        std::string& identity = *tick->replayIdentity;
        std::uint64_t shared = std::ranges::mismatch(previous, identity).in1 - previous.begin();
        stream.transferUnsigned(shared);
        if (shared > previous.size()) throw std::runtime_error("identity shares more than there is");
        std::string rest = identity.substr(std::min<std::size_t>(shared, identity.size()));
        stream.transferText(rest);
        identity = previous.substr(0, static_cast<std::size_t>(shared)) + rest;
        previous = identity;
        totalLength += identity.size();
        if (totalLength > MAX_UNPACKED_BYTES) throw std::runtime_error("identities too long");
    }
}

/**
 * The layout of a block, one column after another: group names; tick ids, times, and which data
 * each tick has; system samples; process groups; replay identities. A new measurement is a new column and a new
 * format version, under which blocks without it still read. Columns beyond `extent` are not reached.
 */
template<class Stream>
void transferBlock(Stream& stream, TickBlock& block, TickBlockExtent extent = TickBlockExtent::Everything) {
    stream.transferCount(block.groupNames);
    for (std::string& name : block.groupNames) stream.transferText(name);
    stream.transferCount(block.ticks);
    std::int64_t previous = 0;
    for (PackedTick& tick : block.ticks) transferNext(stream, tick.id, previous);
    previous = 0;
    for (PackedTick& tick : block.ticks) transferNext(stream, tick.utcMilliseconds, previous);
    for (PackedTick& tick : block.ticks) stream.transferPresence(tick.system);
    for (PackedTick& tick : block.ticks) stream.transferPresence(tick.processUtcMilliseconds);
    for (PackedTick& tick : block.ticks) stream.transferPresence(tick.replayIdentity);
    std::vector<PackedTick*> withSystem;
    std::vector<PackedTick*> withProcesses;
    std::vector<PackedTick*> withIdentity;
    for (PackedTick& tick : block.ticks) {
        if (tick.system) withSystem.push_back(&tick);
        if (tick.processUtcMilliseconds) withProcesses.push_back(&tick);
        if (tick.replayIdentity) withIdentity.push_back(&tick);
    }
    transferSystemSamples(stream, withSystem);
    if (extent == TickBlockExtent::SystemSamples) return;
    for (PackedTick* tick : withProcesses) transferDifference(stream, *tick->processUtcMilliseconds, tick->utcMilliseconds);
    std::vector<PackedProcessGroup*> groups;
    for (PackedTick* tick : withProcesses) {
        stream.transferCount(tick->groups, groups.size());
        for (PackedProcessGroup& group : tick->groups) groups.push_back(&group);
    }
    transferGroups(stream, groups, block.groupNames.size());
    if (extent == TickBlockExtent::ProcessGroups) return;
    transferIdentities(stream, withIdentity);
}

[[nodiscard]] std::int64_t checksumOf(const TickBlockHeader& header) {
    Checksum checksum;
    for (const std::int64_t value : {header.firstUtcMilliseconds, header.tickCount, header.formatVersion,
            header.dataChecksum}) checksum.add(value);
    return checksum.value();
}

}  // namespace

void sealTickBlock(EncodedTickBlock& block) {
    block.header.dataChecksum = checksumOf(block.data);
    block.header.headerChecksum = checksumOf(block.header);
}

bool isIntact(const TickBlockHeader& header) { return header.headerChecksum == checksumOf(header); }

EncodedTickBlock encodeTickBlock(const TickBlock& block) {
    PackedDataWriter writer;
    TickBlock source = block;
    transferBlock(writer, source);
    if (writer.bytes().size() > MAX_UNPACKED_BYTES) throw std::runtime_error("Too much history for one block");
    EncodedTickBlock encoded{.header = {.firstUtcMilliseconds = block.ticks.front().utcMilliseconds,
        .tickCount = static_cast<std::int64_t>(block.ticks.size()), .formatVersion = FORMAT_VERSION},
        .data = compress(writer.bytes())};
    sealTickBlock(encoded);
    if (decodeTickBlock(encoded) != block) throw std::runtime_error("Packed ticks would not read back unchanged");
    return encoded;
}

TickBlock decodeTickBlock(const EncodedTickBlock& encoded, TickBlockExtent extent) {
    const TickBlockHeader& header = encoded.header;
    // Checked first: a version that only looks newer because it is damaged is damage.
    if (!isIntact(header)) throw TickBlockError(SQLITE_CORRUPT, "A block of packed history is damaged");
    if (header.formatVersion > FORMAT_VERSION) {
        throw TickBlockError(SQLITE_ERROR, newerFormatMessage("A block of packed history", header.formatVersion, FORMAT_VERSION));
    }
    if (header.formatVersion != FORMAT_VERSION || header.dataChecksum != checksumOf(encoded.data)) {
        throw TickBlockError(SQLITE_CORRUPT, "A block of packed history is damaged");
    }
    try {
        const std::vector<std::byte> bytes = decompress(encoded.data);
        PackedDataReader reader(bytes);
        TickBlock block;
        transferBlock(reader, block, extent);
        if (extent == TickBlockExtent::Everything && !reader.isAtEnd()) throw std::runtime_error("data after the last column");
        return block;
    } catch (const std::runtime_error& error) {
        throw TickBlockError(SQLITE_CORRUPT, std::string("A block of packed history is damaged: ") + error.what());
    } catch (const std::bad_alloc&) {
        throw TickBlockError(SQLITE_NOMEM, "Not enough memory to unpack a block of packed history");
    }
}

}  // namespace sentinel::storage
