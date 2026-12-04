#pragma once

#include "sentinel/telemetry/process_sample.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sentinel::telemetry {

struct ProcessGroup {
    std::wstring name;
    /** Clamped sum over measured members; unavailable only when no member was measured. */
    std::optional<double> cpuUsagePercent;
    std::uint64_t workingSetBytes{};
    std::uint64_t privateBytes{};
    std::size_t processCount{};
    /** Members with a CPU measurement on this pass; unknown for history saved before it was recorded. */
    std::optional<std::size_t> measuredProcessCount;
};

struct ProcessGroupSnapshot {
    SampleTime time{};
    std::vector<ProcessGroup> groups;
};

[[nodiscard]] std::wstring processGroupName(const std::wstring& imageName);
[[nodiscard]] ProcessGroupSnapshot aggregateProcesses(const ProcessSnapshot& snapshot);
[[nodiscard]] ProcessGroupSnapshot selectProcessGroups(
    ProcessGroupSnapshot snapshot,
    std::size_t topPerMetric,
    const std::vector<std::wstring>& pinnedGroups);

}  // namespace sentinel::telemetry
