#include "storage/packed_data.h"

#include <windows.h>
#include <compressapi.h>

#include <memory>
#include <type_traits>

namespace sentinel::storage {
namespace {

[[noreturn]] void throwWindowsError(const std::string& operation) {
    throw std::runtime_error(operation + " (Windows error " + std::to_string(GetLastError()) + ")");
}

// Windows gives compressors and decompressors the same handle type.
using CompressorHandle = std::unique_ptr<std::remove_pointer_t<COMPRESSOR_HANDLE>, decltype(&CloseCompressor)>;
using DecompressorHandle = std::unique_ptr<std::remove_pointer_t<DECOMPRESSOR_HANDLE>, decltype(&CloseDecompressor)>;

}  // namespace

std::vector<std::byte> compress(std::span<const std::byte> data) {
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

std::vector<std::byte> decompress(std::span<const std::byte> data) {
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

std::int64_t checksumOf(std::span<const std::byte> data) {
    Checksum checksum;
    for (const std::byte value : data) checksum.add(value);
    return checksum.value();
}

}  // namespace sentinel::storage
