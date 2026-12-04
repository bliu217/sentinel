#include "sentinel/telemetry/process_aggregator.h"

#include <algorithm>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace sentinel::telemetry {
namespace {

[[nodiscard]] std::wstring lower(std::wstring text) {
    std::transform(text.begin(), text.end(), text.begin(), [](wchar_t character) {
        return static_cast<wchar_t>(std::towlower(character));
    });
    return text;
}

}  // namespace

std::wstring processGroupName(const std::wstring& imageName) {
    // The system process list names the WSL virtual machine host without an extension.
    static const std::unordered_map<std::wstring, std::wstring> CANONICAL_NAMES{
        {L"cursor.exe", L"Cursor"},
        {L"vmmemwsl", L"WSL"}, {L"vmmemwsl.exe", L"WSL"}, {L"vmmem", L"WSL"}, {L"vmmem.exe", L"WSL"}};
    std::wstring normalized = lower(imageName);
    const auto canonical = CANONICAL_NAMES.find(normalized);
    return canonical == CANONICAL_NAMES.end() ? normalized : canonical->second;
}

ProcessGroupSnapshot aggregateProcesses(const ProcessSnapshot& snapshot) {
    ProcessGroupSnapshot result{.time = snapshot.time};
    std::unordered_map<std::wstring, std::size_t> indexes;
    for (const ProcessSample& process : snapshot.processes) {
        const std::wstring name = processGroupName(process.imageName);
        const auto [position, inserted] = indexes.try_emplace(name, result.groups.size());
        if (inserted) {
            result.groups.push_back(ProcessGroup{.name = name, .measuredProcessCount = 0});
        }
        ProcessGroup& group = result.groups[position->second];
        if (process.cpuUsagePercent.has_value()) {
            group.cpuUsagePercent = group.cpuUsagePercent.value_or(0.0) + *process.cpuUsagePercent;
            ++*group.measuredProcessCount;
        }
        group.workingSetBytes += process.workingSetBytes;
        group.privateBytes += process.privateBytes;
        ++group.processCount;
    }
    for (ProcessGroup& group : result.groups) {
        if (group.cpuUsagePercent) {
            group.cpuUsagePercent = std::clamp(*group.cpuUsagePercent, 0.0, 100.0);
        }
    }
    std::sort(result.groups.begin(), result.groups.end(), [](const auto& left, const auto& right) {
        return left.name < right.name;
    });
    return result;
}

ProcessGroupSnapshot selectProcessGroups(ProcessGroupSnapshot snapshot, std::size_t topPerMetric,
    const std::vector<std::wstring>& pinnedGroups) {
    const std::size_t count = std::min(topPerMetric, snapshot.groups.size());
    std::unordered_set<std::wstring> keep;
    for (const auto& name : pinnedGroups) keep.insert(lower(processGroupName(name)));

    auto byCpu = snapshot.groups;
    std::sort(byCpu.begin(), byCpu.end(), [](const auto& left, const auto& right) {
        const double leftCpu = left.cpuUsagePercent.value_or(-1.0);
        const double rightCpu = right.cpuUsagePercent.value_or(-1.0);
        return leftCpu == rightCpu ? left.name < right.name : leftCpu > rightCpu;
    });
    for (std::size_t index = 0; index < count; ++index) {
        keep.insert(lower(byCpu[index].name));
    }

    auto byMemory = snapshot.groups;
    std::sort(byMemory.begin(), byMemory.end(), [](const auto& left, const auto& right) {
        return left.workingSetBytes == right.workingSetBytes
                   ? left.name < right.name
                   : left.workingSetBytes > right.workingSetBytes;
    });
    for (std::size_t index = 0; index < count; ++index) {
        keep.insert(lower(byMemory[index].name));
    }

    std::erase_if(snapshot.groups, [&](const ProcessGroup& group) {
        return !keep.contains(lower(group.name));
    });
    return snapshot;
}

}  // namespace sentinel::telemetry
