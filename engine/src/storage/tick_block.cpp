#include "storage/tick_block.h"

#include "storage/format_version.h"

#include <windows.h>
#include <compressapi.h>
#include <sqlite3.h>

#include <algorithm>
#include <bit>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace sentinel::storage {
namespace {

/** The layout `transferBlock` describes. Reading older layouts stays possible; a newer one is refused. */
constexpr std::int64_t FORMAT_VERSION = 1;

/**
 * The most a block takes unpacked, and its replay identities together in full: hundreds of times what
 * 5 minutes of ticks take. Compressed data can claim any size, and a little of it can become a lot, so
 * without a limit a damaged block could take all memory.
 */
constexpr std::size_t MAX_UNPACKED_BYTES = 64 * 1024 * 1024;

/** Appends values to the uncompressed form of a block. */
class BlockWriter {
public:
    void transferByte(std::uint8_t& value) { bytes_.push_back(static_cast<std::byte>(value)); }
    /** Seven bits per byte, lowest first; the high bit says another byte follows. */
    void transferUnsigned(std::uint64_t& value) {
        std::uint64_t rest = value;
        for (; rest >= 0x80; rest >>= 7) bytes_.push_back(static_cast<std::byte>(rest | 0x80));
        bytes_.push_back(static_cast<std::byte>(rest));
    }
    void transferText(std::string& text) {
        transferCount(text);
        const auto characters = std::as_bytes(std::span(text));
        bytes_.insert(bytes_.end(), characters.begin(), characters.end());
    }
    template<class Container>
    void transferCount(Container& container, std::size_t = 0) {
        std::uint64_t count = container.size();
        transferUnsigned(count);
    }
    /** Whether a value is present; the value itself goes in a later column. */
    template<class Value>
    void transferPresence(std::optional<Value>& value) {
        bytes_.push_back(static_cast<std::byte>(value.has_value()));
    }
    [[nodiscard]] const std::vector<std::byte>& bytes() const noexcept { return bytes_; }

private:
    std::vector<std::byte> bytes_;
};

/** Reads back what a BlockWriter wrote, never past its end. */
class BlockReader {
public:
    explicit BlockReader(std::span<const std::byte> bytes) : rest_(bytes) {}
    void transferByte(std::uint8_t& value) { value = std::to_integer<std::uint8_t>(take(1).front()); }
    void transferUnsigned(std::uint64_t& value) {
        value = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            std::uint8_t next{};
            transferByte(next);
            value |= static_cast<std::uint64_t>(next & 0x7F) << shift;
            if ((next & 0x80) == 0) return;
        }
        throw std::runtime_error("number too long");
    }
    void transferText(std::string& text) {
        transferCount(text);
        std::ranges::transform(take(text.size()), text.begin(), [](std::byte value) { return static_cast<char>(value); });
    }
    /**
     * Resize `container` to its saved size. Every element takes at least one byte of what follows, which
     * bounds it, as do the `pending` elements counted before it whose bytes also still follow.
     */
    template<class Container>
    void transferCount(Container& container, std::size_t pending = 0) {
        std::uint64_t count{};
        transferUnsigned(count);
        if (pending > rest_.size() || count > rest_.size() - pending) throw std::runtime_error("more elements than data");
        container.resize(static_cast<std::size_t>(count));
    }
    /** Make `value` present if it was, to be set by a later column. */
    template<class Value>
    void transferPresence(std::optional<Value>& value) {
        std::uint8_t isPresent{};
        transferByte(isPresent);
        if (isPresent > 1) throw std::runtime_error("neither present nor absent");
        if (isPresent == 1) value.emplace();
    }
    [[nodiscard]] bool isAtEnd() const noexcept { return rest_.empty(); }

private:
    [[nodiscard]] std::span<const std::byte> take(std::size_t count) {
        if (count > rest_.size()) throw std::runtime_error("data ends early");
        const std::span<const std::byte> taken = rest_.first(count);
        rest_ = rest_.subspan(count);
        return taken;
    }

    std::span<const std::byte> rest_;
};

// The layout below is written once, for both directions: a `Stream` is a BlockWriter, which only reads
// the values it is given, or a BlockReader, which sets them.

/** An integer as its difference from `base`, small for values near it. Every 64-bit value survives. */
template<class Stream>
void transferDifference(Stream& stream, std::int64_t& value, std::int64_t base) {
    const std::uint64_t difference = static_cast<std::uint64_t>(value) - static_cast<std::uint64_t>(base);
    // Zigzag: the sign goes to the lowest bit, so small negative differences stay short too.
    std::uint64_t zigzag = (difference << 1) ^ (0 - (difference >> 63));
    stream.transferUnsigned(zigzag);
    value = static_cast<std::int64_t>(static_cast<std::uint64_t>(base) + ((zigzag >> 1) ^ (0 - (zigzag & 1))));
}

/** An integer as its difference from the one before it, which `previous` carries. */
template<class Stream>
void transferNext(Stream& stream, std::int64_t& value, std::int64_t& previous) {
    transferDifference(stream, value, previous);
    previous = value;
}

/** Exact bits, one byte of every number before the next: the high bytes of CPU percentages repeat. */
template<class Stream>
void transferNumbers(Stream& stream, const std::vector<double*>& numbers) {
    std::vector<std::uint64_t> bits;
    bits.reserve(numbers.size());
    for (const double* number : numbers) bits.push_back(std::bit_cast<std::uint64_t>(*number));
    for (int shift = 0; shift < 64; shift += 8) {
        for (std::uint64_t& number : bits) {
            auto plane = static_cast<std::uint8_t>(number >> shift);
            stream.transferByte(plane);
            number = (number & ~(std::uint64_t{0xFF} << shift)) | (static_cast<std::uint64_t>(plane) << shift);
        }
    }
    for (std::size_t index = 0; index < numbers.size(); ++index) *numbers[index] = std::bit_cast<double>(bits[index]);
}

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

[[noreturn]] void throwWindowsError(const std::string& operation) {
    throw std::runtime_error(operation + " (Windows error " + std::to_string(GetLastError()) + ")");
}

// Windows gives compressors and decompressors the same handle type.
using CompressorHandle = std::unique_ptr<std::remove_pointer_t<COMPRESSOR_HANDLE>, decltype(&CloseCompressor)>;
using DecompressorHandle = std::unique_ptr<std::remove_pointer_t<DECOMPRESSOR_HANDLE>, decltype(&CloseDecompressor)>;

[[nodiscard]] std::vector<std::byte> compress(std::span<const std::byte> data) {
    COMPRESSOR_HANDLE created{};
    if (!CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &created)) throwWindowsError("Cannot create a compressor");
    const CompressorHandle compressor(created, &CloseCompressor);
    SIZE_T size{};
    // Without a buffer this fails, but says how large one must be.
    if (!Compress(compressor.get(), data.data(), data.size(), nullptr, 0, &size) &&
            GetLastError() != ERROR_INSUFFICIENT_BUFFER) throwWindowsError("Cannot size compressed data");
    std::vector<std::byte> output(size);
    if (!Compress(compressor.get(), data.data(), data.size(), output.data(), output.size(), &size)) {
        throwWindowsError("Cannot compress data");
    }
    output.resize(size);
    return output;
}

[[nodiscard]] std::vector<std::byte> decompress(std::span<const std::byte> data) {
    DECOMPRESSOR_HANDLE created{};
    if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &created)) {
        throwWindowsError("Cannot create a decompressor");
    }
    const DecompressorHandle decompressor(created, &CloseDecompressor);
    SIZE_T size{};
    // The compressed data starts with its original size.
    if (!Decompress(decompressor.get(), data.data(), data.size(), nullptr, 0, &size) &&
            GetLastError() != ERROR_INSUFFICIENT_BUFFER) throwWindowsError("Cannot size decompressed data");
    if (size > MAX_UNPACKED_BYTES) throw std::runtime_error("too large unpacked");
    std::vector<std::byte> output(size);
    if (!Decompress(decompressor.get(), data.data(), data.size(), output.data(), output.size(), &size)) {
        throwWindowsError("Cannot decompress data");
    }
    output.resize(size);
    return output;
}

/** FNV-1a, which any single changed byte changes. */
class Checksum {
public:
    void add(std::byte value) { hash_ = (hash_ ^ std::to_integer<std::uint64_t>(value)) * 1099511628211ULL; }
    void add(std::int64_t value) {
        for (int shift = 0; shift < 64; shift += 8) add(static_cast<std::byte>(static_cast<std::uint64_t>(value) >> shift));
    }
    [[nodiscard]] std::int64_t value() const noexcept { return static_cast<std::int64_t>(hash_); }

private:
    std::uint64_t hash_ = 14695981039346656037ULL;
};

[[nodiscard]] std::int64_t checksumOf(std::span<const std::byte> data) {
    Checksum checksum;
    for (const std::byte value : data) checksum.add(value);
    return checksum.value();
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
    BlockWriter writer;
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
        BlockReader reader(bytes);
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
