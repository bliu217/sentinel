#include "telemetry/system_process_list.h"

#include <windows.h>
#include <winternl.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>

namespace sentinel::telemetry {
namespace {

// winternl.h hides these fields inside Reserved1; their offsets are part of the published layout.
constexpr std::size_t CREATE_TIME_OFFSET = 32;
constexpr std::size_t USER_TIME_OFFSET = 40;
constexpr std::size_t KERNEL_TIME_OFFSET = 48;
static_assert(offsetof(SYSTEM_PROCESS_INFORMATION, Reserved1) + sizeof(SYSTEM_PROCESS_INFORMATION::Reserved1) ==
    KERNEL_TIME_OFFSET + sizeof(std::uint64_t));
constexpr NTSTATUS STATUS_INFO_LENGTH_MISMATCH_CODE = static_cast<NTSTATUS>(0xC0000004L);
constexpr std::size_t INITIAL_BUFFER_BYTES = 512 * 1024;
constexpr std::size_t GROWTH_SLACK_BYTES = 64 * 1024;
constexpr int MAX_READ_ATTEMPTS = 8;

[[nodiscard]] std::uint64_t readEntryTime(const std::byte* entry, std::size_t offset) noexcept {
    std::uint64_t value{};
    std::memcpy(&value, entry + offset, sizeof(value));
    return value;
}

/** Decode one entry into the list: skip the idle process, count an entry whose name lies outside as skipped. */
void decodeEntry(std::span<const std::byte> buffer, const std::byte* entry, SystemProcessList& list) {
    SYSTEM_PROCESS_INFORMATION info;
    std::memcpy(&info, entry, sizeof(info));
    const auto processId = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(info.UniqueProcessId));
    // The idle process only accounts idle time; it is not a process that uses resources.
    if (processId == 0) return;
    const auto* name = reinterpret_cast<const std::byte*>(info.ImageName.Buffer);
    const std::size_t nameBytes = info.ImageName.Length;
    const std::byte* const end = buffer.data() + buffer.size();
    const bool isNameInside = nameBytes == 0 || (name != nullptr && name >= buffer.data() && name <= end &&
        static_cast<std::size_t>(end - name) >= nameBytes);
    if (!isNameInside) {
        ++list.skipped;
        return;
    }
    std::wstring imageName(nameBytes / sizeof(wchar_t), L'\0');
    if (nameBytes != 0) std::memcpy(imageName.data(), name, imageName.size() * sizeof(wchar_t));
    list.processes.push_back(RawProcessObservation{
        .identity = {processId, readEntryTime(entry, CREATE_TIME_OFFSET)},
        .imageName = std::move(imageName),
        .cpuTime = readEntryTime(entry, USER_TIME_OFFSET) + readEntryTime(entry, KERNEL_TIME_OFFSET),
        .workingSetBytes = static_cast<std::uint64_t>(info.WorkingSetSize),
        // PagefileUsage is the commit charge GetProcessMemoryInfo reports as PrivateUsage.
        .privateBytes = static_cast<std::uint64_t>(info.PagefileUsage),
    });
}

}  // namespace

SystemProcessList parseSystemProcessList(std::span<const std::byte> buffer) {
    SystemProcessList list;
    for (std::size_t offset = 0; !buffer.empty();) {
        if (buffer.size() - offset < sizeof(SYSTEM_PROCESS_INFORMATION)) {
            ++list.skipped;
            break;
        }
        const std::byte* const entry = buffer.data() + offset;
        decodeEntry(buffer, entry, list);
        ULONG next{};
        std::memcpy(&next, entry + offsetof(SYSTEM_PROCESS_INFORMATION, NextEntryOffset), sizeof(next));
        if (next == 0 || next > buffer.size() - offset) break;
        offset += next;
    }
    return list;
}

SystemProcessListRead readSystemProcessList(std::vector<std::uint64_t>& buffer) {
    if (buffer.empty()) buffer.resize(INITIAL_BUFFER_BYTES / sizeof(std::uint64_t));
    for (int attempt = 0; attempt < MAX_READ_ATTEMPTS; ++attempt) {
        const std::size_t capacity = buffer.size() * sizeof(std::uint64_t);
        ULONG returned{};
        const NTSTATUS status = NtQuerySystemInformation(SystemProcessInformation, buffer.data(),
            static_cast<ULONG>(capacity), &returned);
        if (NT_SUCCESS(status)) {
            return {.bytes = {reinterpret_cast<const std::byte*>(buffer.data()), returned}};
        }
        if (status != STATUS_INFO_LENGTH_MISMATCH_CODE) {
            return {.errorCode = RtlNtStatusToDosError(status)};
        }
        // Processes start between calls, so leave room beyond the size just reported.
        const std::size_t needed = std::max<std::size_t>(returned, capacity) + GROWTH_SLACK_BYTES;
        if (needed > std::numeric_limits<ULONG>::max()) break;
        buffer.resize((needed + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t));
    }
    return {.errorCode = ERROR_INSUFFICIENT_BUFFER};
}

}  // namespace sentinel::telemetry
