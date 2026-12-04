#pragma once

#include "sentinel/telemetry/process_sample.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace sentinel::telemetry {

/** Every process in one system process list, as decoded from SystemProcessInformation. */
struct SystemProcessList {
    /** Every listed process except the idle process (process ID 0), which only accounts idle time. */
    std::vector<RawProcessObservation> processes;
    /** Listed entries that could not be decoded without reading outside the list. */
    std::uint64_t unreadable{};
};

/** Decode the entry chain returned by NtQuerySystemInformation(SystemProcessInformation). */
[[nodiscard]] SystemProcessList parseSystemProcessList(std::span<const std::byte> buffer);

/**
 * Read the system process list into a reusable 8-byte-aligned buffer, growing it as needed.
 * Returns the bytes written, or the Win32 error code that explains the failure.
 */
struct SystemProcessListRead {
    std::span<const std::byte> bytes;
    std::uint32_t errorCode{};
};
[[nodiscard]] SystemProcessListRead readSystemProcessList(std::vector<std::uint64_t>& buffer);

}  // namespace sentinel::telemetry
