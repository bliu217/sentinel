#pragma once

#include "sentinel/telemetry/process_sample.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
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
/**
 * The group a caller means by `requested`: an image name or known executable alias names its
 * group, and a group's own name in any case names it as grouping spells it (`cursor` is Cursor).
 */
[[nodiscard]] std::wstring canonicalProcessGroupName(const std::wstring& requested);
/** Whether two canonical names mean one group: they do whatever their case, in any script. */
[[nodiscard]] bool isSameProcessGroupName(std::wstring_view left, std::wstring_view right);
[[nodiscard]] ProcessGroupSnapshot aggregateProcesses(const ProcessSnapshot& snapshot);
/**
 * Keep the `topPerMetric` busiest groups by CPU and by working set, and those of `trackedGroups`, which
 * are matched as `canonicalProcessGroupName` and `isSameProcessGroupName` do.
 */
[[nodiscard]] ProcessGroupSnapshot selectProcessGroups(
    ProcessGroupSnapshot snapshot,
    std::size_t topPerMetric,
    const std::vector<std::wstring>& trackedGroups);

}  // namespace sentinel::telemetry
