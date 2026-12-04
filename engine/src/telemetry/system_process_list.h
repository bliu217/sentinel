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
    std::uint64_t skipped{};
};

/** Decode the entry chain returned by NtQuerySystemInformation(SystemProcessInformation). */
[[nodiscard]] SystemProcessList parseSystemProcessList(std::span<const std::byte> buffer);

/** The bytes one read wrote, or the Win32 error code that explains why it failed. */
struct SystemProcessListRead {
    std::span<const std::byte> bytes;
    std::uint32_t errorCode{};
};

/** Read the system process list into a reusable 8-byte-aligned buffer, growing it as needed. */
[[nodiscard]] SystemProcessListRead readSystemProcessList(std::vector<std::uint64_t>& buffer);

}  // namespace sentinel::telemetry
