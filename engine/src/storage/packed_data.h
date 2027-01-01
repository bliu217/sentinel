#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

/** What the compressed forms of older history, blocks and summaries, are written and read with (ADR 0009). */
namespace sentinel::storage {

/**
 * The most packed data takes unpacked: hundreds of times what 5 minutes of ticks take. Compressed data can
 * claim any size, and a little of it can become a lot, so without a limit damaged data could take all memory.
 */
constexpr std::size_t MAX_UNPACKED_BYTES = 64 * 1024 * 1024;

/** Appends values to the uncompressed form of packed data. */
class PackedDataWriter {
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

/** Reads back what a PackedDataWriter wrote, never past its end. */
class PackedDataReader {
public:
    explicit PackedDataReader(std::span<const std::byte> bytes) : rest_(bytes) {}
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

// Each layout is written once, for both directions: its `Stream` is a PackedDataWriter, which only reads the
// values it is given, or a PackedDataReader, which sets them.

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

[[nodiscard]] std::int64_t checksumOf(std::span<const std::byte> data);

/** Compress `data`. Throws std::runtime_error when Windows cannot. */
[[nodiscard]] std::vector<std::byte> compress(std::span<const std::byte> data);
/** Undo `compress`. Throws std::runtime_error when Windows cannot or the result would be too large. */
[[nodiscard]] std::vector<std::byte> decompress(std::span<const std::byte> data);

}  // namespace sentinel::storage
