#include "sentinel/telemetry/process_collector.h"

#include "sentinel/telemetry/cpu_math.h"
#include "telemetry/system_process_list.h"

#include <windows.h>

#include <cstdint>
#include <utility>

namespace sentinel::telemetry {
namespace {

[[nodiscard]] std::uint64_t asU64(const FILETIME& time) noexcept {
    return fileTimeToU64(time.dwHighDateTime, time.dwLowDateTime);
}

[[nodiscard]] bool readSystemCpuTime(std::uint64_t& total) noexcept {
    FILETIME kernel{};
    FILETIME user{};
    if (GetSystemTimes(nullptr, &kernel, &user) == 0) {
        return false;
    }
    total = asU64(kernel) + asU64(user);
    return true;
}

}  // namespace

std::optional<ProcessSnapshot> ProcessCollector::collect() {
    return collectDetailed().sample;
}

CollectionResult<ProcessSnapshot> ProcessCollector::collectDetailed() {
    // Serialize reads and baseline updates so concurrent callers preserve counter order.
    std::lock_guard lock(mutex_);

    CollectionResult<ProcessSnapshot> result;
    result.report.attemptedAt = std::chrono::system_clock::now();
    const SystemProcessListRead listRead = readSystemProcessList(listBuffer_);
    if (listRead.errorCode != 0) {
        result.report.operation = CollectionOperation::ReadProcessList;
        result.report.errorCode = listRead.errorCode;
        return result;
    }
    SystemProcessList list = parseSystemProcessList(listRead.bytes);
    result.report.read = list.processes.size();
    result.report.skipped = list.skipped;
    result.report.enumerated = result.report.read + result.report.skipped;
    std::uint64_t systemCpuTime{};
    if (!readSystemCpuTime(systemCpuTime)) {
        result.report.operation = CollectionOperation::GetSystemTimes;
        result.report.errorCode = GetLastError();
        return result;
    }
    const SampleTime time{std::chrono::steady_clock::now(), std::chrono::system_clock::now()};
    result.sample = tracker_.update(time, systemCpuTime, std::move(list.processes));
    result.report.hasCpuBaseline = true;
    for (const ProcessSample& process : result.sample->processes) {
        if (!process.cpuUsagePercent) result.report.hasCpuBaseline = false;
    }
    result.report.isBaseline = !result.report.hasCpuBaseline;
    return result;
}

}  // namespace sentinel::telemetry
