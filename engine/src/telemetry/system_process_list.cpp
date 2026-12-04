#include "telemetry/system_process_list.h"

#include <windows.h>
#include <winternl.h>

#include <cstring>
#include <limits>
#include <string>

namespace sentinel::telemetry {
namespace {

// winternl.h hides these fields inside Reserved1; their offsets are part of the published layout.
constexpr std::size_t createTimeOffset = 32;
constexpr std::size_t userTimeOffset = 40;
constexpr std::size_t kernelTimeOffset = 48;
static_assert(offsetof(SYSTEM_PROCESS_INFORMATION, Reserved1) + sizeof(SYSTEM_PROCESS_INFORMATION::Reserved1) ==
    kernelTimeOffset + sizeof(std::uint64_t));

constexpr NTSTATUS statusInfoLengthMismatch = static_cast<NTSTATUS>(0xC0000004L);
constexpr std::size_t initialBufferBytes = 512 * 1024;
constexpr std::size_t growthSlackBytes = 64 * 1024;
constexpr int maxReadAttempts = 8;

[[nodiscard]] std::uint64_t readU64(const std::byte* entry, std::size_t offset) noexcept {
    std::uint64_t value{};
    std::memcpy(&value, entry + offset, sizeof(value));
    return value;
}

}  // namespace

SystemProcessList parseSystemProcessList(std::span<const std::byte> buffer) {
    SystemProcessList list;
    const std::byte* const begin = buffer.data();
    const std::byte* const end = begin + buffer.size();
    std::size_t offset = 0;
    for (;;) {
        if (buffer.size() - offset < sizeof(SYSTEM_PROCESS_INFORMATION)) {
            ++list.unreadable;
            break;
        }
        const std::byte* const entry = begin + offset;
        SYSTEM_PROCESS_INFORMATION info;
        std::memcpy(&info, entry, sizeof(info));

        const auto processId = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(info.UniqueProcessId));
        const auto* name = reinterpret_cast<const std::byte*>(info.ImageName.Buffer);
        const std::size_t nameBytes = info.ImageName.Length;
        const bool nameInside = nameBytes == 0 ||
            (name != nullptr && name >= begin && name <= end && static_cast<std::size_t>(end - name) >= nameBytes);
        if (processId == 0) {
            // The idle process only accounts idle time; it is not a process that uses resources.
        } else if (!nameInside) {
            ++list.unreadable;
        } else {
            std::wstring imageName(nameBytes / sizeof(wchar_t), L'\0');
            if (nameBytes != 0) std::memcpy(imageName.data(), name, imageName.size() * sizeof(wchar_t));
            list.processes.push_back(RawProcessObservation{
                .identity = {processId, readU64(entry, createTimeOffset)},
                .imageName = std::move(imageName),
                .cpuTime = readU64(entry, userTimeOffset) + readU64(entry, kernelTimeOffset),
                .workingSetBytes = static_cast<std::uint64_t>(info.WorkingSetSize),
                // PagefileUsage is the commit charge GetProcessMemoryInfo reports as PrivateUsage.
                .privateBytes = static_cast<std::uint64_t>(info.PagefileUsage),
            });
        }
        if (info.NextEntryOffset == 0 || info.NextEntryOffset > buffer.size() - offset) break;
        offset += info.NextEntryOffset;
    }
    return list;
}

SystemProcessListRead readSystemProcessList(std::vector<std::uint64_t>& buffer) {
    if (buffer.empty()) buffer.resize(initialBufferBytes / sizeof(std::uint64_t));
    for (int attempt = 0; attempt < maxReadAttempts; ++attempt) {
        const std::size_t capacity = buffer.size() * sizeof(std::uint64_t);
        ULONG returned{};
        const NTSTATUS status = NtQuerySystemInformation(SystemProcessInformation, buffer.data(),
            static_cast<ULONG>(capacity), &returned);
        if (NT_SUCCESS(status)) {
            return {.bytes = {reinterpret_cast<const std::byte*>(buffer.data()), returned}};
        }
        if (status != statusInfoLengthMismatch) {
            return {.errorCode = RtlNtStatusToDosError(status)};
        }
        // Processes start between calls, so leave room beyond the size just reported.
        const std::size_t needed = std::max<std::size_t>(returned, capacity) + growthSlackBytes;
        if (needed > std::numeric_limits<ULONG>::max()) break;
        buffer.resize((needed + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t));
    }
    return {.errorCode = ERROR_INSUFFICIENT_BUFFER};
}

}  // namespace sentinel::telemetry
