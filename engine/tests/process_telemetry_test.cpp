#include "sentinel/monitoring_config.h"
#include "sentinel/telemetry/process_aggregator.h"
#include "sentinel/telemetry/cpu_math.h"
#include "sentinel/telemetry/process_collector.h"
#include "sentinel/telemetry/process_math.h"
#include "sentinel/telemetry/process_tracker.h"
#include "telemetry/system_process_list.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <windows.h>
#include <winternl.h>
#include <psapi.h>
#include <tlhelp32.h>

using sentinel::telemetry::ProcessCollector;
using sentinel::telemetry::ProcessGroup;
using sentinel::telemetry::ProcessGroupSnapshot;
using sentinel::telemetry::ProcessIdentity;
using sentinel::telemetry::ProcessSample;
using sentinel::telemetry::ProcessSnapshot;
using sentinel::telemetry::ProcessTracker;
using sentinel::telemetry::RawProcessObservation;
using sentinel::telemetry::SampleTime;
using sentinel::telemetry::aggregateProcesses;
using sentinel::telemetry::processCpuUsagePercent;
using sentinel::telemetry::selectProcessGroups;

namespace {

TEST(MonitoringConfig, RejectsInvalidRuntimeSettings) {
    sentinel::MonitoringConfig config;
    EXPECT_NO_THROW(config.validate());
    config.sampleInterval = std::chrono::milliseconds::zero();
    EXPECT_THROW(config.validate(), std::invalid_argument);
    config.sampleInterval = std::chrono::milliseconds(1000);
    config.retentionPeriod = std::chrono::days::zero();
    EXPECT_THROW(config.validate(), std::invalid_argument);
    config.retentionPeriod = std::chrono::days(30);
    config.maxDatabaseSizeMiB = 0;
    EXPECT_THROW(config.validate(), std::invalid_argument);
}

RawProcessObservation raw(
    std::uint32_t pid,
    std::uint64_t created,
    std::uint64_t cpu,
    const wchar_t* image = L"Cursor.exe") {
    return RawProcessObservation{
        .identity = {pid, created},
        .imageName = image,
        .cpuTime = cpu,
        .workingSetBytes = 1024,
        .privateBytes = 512,
    };
}

ProcessSample process(
    std::uint32_t pid,
    const wchar_t* image,
    double cpu,
    std::uint64_t memory) {
    return ProcessSample{
        .identity = {pid, pid},
        .imageName = image,
        .cpuUsagePercent = cpu,
        .workingSetBytes = memory,
        .privateBytes = memory / 2,
    };
}

[[nodiscard]] bool isElevated() {
    HANDLE token{};
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == 0) return false;
    TOKEN_ELEVATION elevation{};
    DWORD size{};
    const BOOL isRead = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size);
    CloseHandle(token);
    return isRead != 0 && elevation.TokenIsElevated != 0;
}

// The published SYSTEM_PROCESS_INFORMATION layout that winternl.h hides inside Reserved1.
constexpr std::size_t CREATE_TIME_OFFSET = 32;
constexpr std::size_t USER_TIME_OFFSET = 40;
constexpr std::size_t KERNEL_TIME_OFFSET = 48;
constexpr std::size_t ENTRY_ALIGNMENT = 8;

struct ListedProcess {
    std::uintptr_t processId{};
    std::wstring imageName;
    std::uint64_t created{};
    std::uint64_t userTime{};
    std::uint64_t kernelTime{};
    std::size_t workingSet{};
    std::size_t privateBytes{};
};

/** Lay out entries the way NtQuerySystemInformation(SystemProcessInformation) returns them. */
class ProcessListBuffer {
public:
    explicit ProcessListBuffer(const std::vector<ListedProcess>& processes) {
        std::size_t total = 0;
        for (const ListedProcess& process : processes) total += entrySize(process);
        storage_.resize((total + ENTRY_ALIGNMENT - 1) / ENTRY_ALIGNMENT);
        auto* base = reinterpret_cast<std::byte*>(storage_.data());
        std::size_t offset = 0;
        for (std::size_t index = 0; index < processes.size(); ++index) {
            const ListedProcess& process = processes[index];
            std::byte* entry = base + offset;
            auto* info = reinterpret_cast<SYSTEM_PROCESS_INFORMATION*>(entry);
            const std::size_t size = entrySize(process);
            info->NextEntryOffset = index + 1 == processes.size() ? 0 : static_cast<ULONG>(size);
            std::memcpy(entry + CREATE_TIME_OFFSET, &process.created, sizeof(std::uint64_t));
            std::memcpy(entry + USER_TIME_OFFSET, &process.userTime, sizeof(std::uint64_t));
            std::memcpy(entry + KERNEL_TIME_OFFSET, &process.kernelTime, sizeof(std::uint64_t));
            info->UniqueProcessId = reinterpret_cast<HANDLE>(process.processId);
            info->WorkingSetSize = process.workingSet;
            info->PagefileUsage = process.privateBytes;
            auto* name = reinterpret_cast<wchar_t*>(entry + sizeof(SYSTEM_PROCESS_INFORMATION));
            std::memcpy(name, process.imageName.data(), process.imageName.size() * sizeof(wchar_t));
            info->ImageName.Length = static_cast<USHORT>(process.imageName.size() * sizeof(wchar_t));
            info->ImageName.MaximumLength = info->ImageName.Length;
            info->ImageName.Buffer = process.imageName.empty() ? nullptr : name;
            offset += size;
        }
        size_ = total;
    }

    [[nodiscard]] std::span<const std::byte> bytes() const {
        return {reinterpret_cast<const std::byte*>(storage_.data()), size_};
    }
    [[nodiscard]] SYSTEM_PROCESS_INFORMATION& entry(std::size_t byteOffset) {
        return *reinterpret_cast<SYSTEM_PROCESS_INFORMATION*>(reinterpret_cast<std::byte*>(storage_.data()) + byteOffset);
    }
    [[nodiscard]] static std::size_t entrySize(const ListedProcess& process) {
        const std::size_t bytes = sizeof(SYSTEM_PROCESS_INFORMATION) + process.imageName.size() * sizeof(wchar_t);
        return (bytes + ENTRY_ALIGNMENT - 1) / ENTRY_ALIGNMENT * ENTRY_ALIGNMENT;
    }

private:
    std::vector<std::uint64_t> storage_;
    std::size_t size_{};
};

}  // namespace

TEST(SystemProcessList, ReadsEveryListedProcessExceptTheIdleProcess) {
    const ProcessListBuffer buffer({
        {.processId = 0, .imageName = L""},
        {.processId = 4, .imageName = L"System", .created = 11, .userTime = 0, .kernelTime = 900,
            .workingSet = 4096, .privateBytes = 2048},
        {.processId = 9120, .imageName = L"VmmemWSL", .created = 133000000000000000ull,
            .userTime = 700, .kernelTime = 300, .workingSet = 8ull << 30, .privateBytes = 1ull << 20},
    });

    const auto list = sentinel::telemetry::parseSystemProcessList(buffer.bytes());

    EXPECT_EQ(list.skipped, 0u);
    ASSERT_EQ(list.processes.size(), 2u);
    EXPECT_EQ(list.processes[0].identity, (ProcessIdentity{4, 11}));
    EXPECT_EQ(list.processes[0].imageName, L"System");
    EXPECT_EQ(list.processes[0].cpuTime, 900u);
    EXPECT_EQ(list.processes[0].workingSetBytes, 4096u);
    EXPECT_EQ(list.processes[0].privateBytes, 2048u);
    EXPECT_EQ(list.processes[1].identity, (ProcessIdentity{9120, 133000000000000000ull}));
    EXPECT_EQ(list.processes[1].imageName, L"VmmemWSL");
    EXPECT_EQ(list.processes[1].cpuTime, 1000u);
    EXPECT_EQ(list.processes[1].workingSetBytes, 8ull << 30);
    EXPECT_EQ(list.processes[1].privateBytes, 1ull << 20);
}

TEST(SystemProcessList, CountsMalformedEntriesAsSkippedInsteadOfReadingOutsideTheList) {
    const std::vector<ListedProcess> processes{
        {.processId = 10, .imageName = L"good.exe"},
        {.processId = 11, .imageName = L"stray.exe"},
        {.processId = 12, .imageName = L"cut.exe"},
    };
    ProcessListBuffer buffer(processes);
    const std::size_t second = ProcessListBuffer::entrySize(processes[0]);
    const std::size_t third = second + ProcessListBuffer::entrySize(processes[1]);
    static const wchar_t outside[] = L"outside.exe";
    buffer.entry(second).ImageName.Buffer = const_cast<wchar_t*>(outside);
    buffer.entry(third).NextEntryOffset = 0x7fff0000;

    const auto list = sentinel::telemetry::parseSystemProcessList(buffer.bytes());

    ASSERT_EQ(list.processes.size(), 2u);
    EXPECT_EQ(list.processes[0].imageName, L"good.exe");
    EXPECT_EQ(list.processes[1].imageName, L"cut.exe");
    EXPECT_EQ(list.skipped, 1u);
}

TEST(ProcessCpuMath, DistinguishesZeroUsageFromInvalidDeltas) {
    EXPECT_EQ(processCpuUsagePercent(10, 48, 100, 200), 38.0);
    EXPECT_EQ(processCpuUsagePercent(10, 10, 100, 200), 0.0);
    EXPECT_EQ(processCpuUsagePercent(10, 60, 100, 200), 50.0);
    EXPECT_EQ(processCpuUsagePercent(10, 200, 100, 200), 100.0);
    EXPECT_FALSE(processCpuUsagePercent(10, 20, 100, 100).has_value());
    EXPECT_FALSE(processCpuUsagePercent(10, 20, 200, 100).has_value());
    EXPECT_FALSE(processCpuUsagePercent(20, 10, 100, 200).has_value());
}

TEST(ProcessCollector, SamplesItsOwnProcessAcrossTwoTicks) {
    ProcessCollector collector;
    const auto first = collector.collect();
    ASSERT_TRUE(first.has_value());
    const auto ownPid = GetCurrentProcessId();
    const auto findSelf = [&](const ProcessSnapshot& snapshot) {
        return std::find_if(snapshot.processes.begin(), snapshot.processes.end(), [&](const ProcessSample& process) {
            return process.identity.processId == ownPid;
        });
    };
    const auto firstSelf = findSelf(*first);
    ASSERT_NE(firstSelf, first->processes.end());
    EXPECT_FALSE(firstSelf->cpuUsagePercent.has_value());
    wchar_t executablePath[MAX_PATH]{};
    const DWORD pathLength = GetModuleFileNameW(nullptr, executablePath, MAX_PATH);
    ASSERT_GT(pathLength, 0u);
    ASSERT_LT(pathLength, static_cast<DWORD>(MAX_PATH));
    const std::wstring_view fullPath(executablePath, pathLength);
    const auto separator = fullPath.find_last_of(L"\\/");
    EXPECT_EQ(firstSelf->imageName, fullPath.substr(
        separator == std::wstring_view::npos ? 0 : separator + 1));

    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    ASSERT_NE(GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user), 0);
    EXPECT_EQ(firstSelf->identity.creationTime,
        sentinel::telemetry::fileTimeToU64(created.dwHighDateTime, created.dwLowDateTime));

    Sleep(20);
    const auto second = collector.collect();
    ASSERT_TRUE(second.has_value());
    const auto secondSelf = findSelf(*second);
    ASSERT_NE(secondSelf, second->processes.end());
    EXPECT_EQ(secondSelf->identity, firstSelf->identity);
    EXPECT_TRUE(secondSelf->cpuUsagePercent.has_value());
    EXPECT_GT(secondSelf->workingSetBytes, 0u);
    EXPECT_GT(second->time.utc.time_since_epoch().count(), 0);
}

TEST(ProcessCollector, OnlyTheFirstSuccessfulReadIsABaseline) {
    ProcessCollector collector;

    const auto first = collector.collectDetailed();
    ASSERT_TRUE(first.sample.has_value());
    EXPECT_TRUE(first.report.isBaseline);
    EXPECT_FALSE(first.report.hasCpuBaseline);

    // Read again at once: processes may still lack a CPU figure, which must not change the flags.
    const auto second = collector.collectDetailed();
    ASSERT_TRUE(second.sample.has_value());
    EXPECT_FALSE(second.report.isBaseline);
    EXPECT_TRUE(second.report.hasCpuBaseline);
}

// .github/ci/Invoke-TestSuite.ps1 requires this test by name.
TEST(ProcessCollector, ReadsSubstantiallyAllRunningProcessesWithoutElevation) {
    if (isElevated()) GTEST_SKIP() << "Coverage without elevation needs a non-elevated test run";
    std::vector<DWORD> processIds(4096);
    DWORD bytes{};
    ASSERT_NE(EnumProcesses(processIds.data(), static_cast<DWORD>(processIds.size() * sizeof(DWORD)), &bytes), 0);
    const auto runningExceptIdle = static_cast<double>(bytes / sizeof(DWORD) - 1);

    ProcessCollector collector;
    const auto result = collector.collectDetailed();

    ASSERT_TRUE(result.sample.has_value());
    EXPECT_EQ(result.report.operation, sentinel::telemetry::CollectionOperation::None);
    EXPECT_EQ(result.report.skipped, 0u);
    EXPECT_EQ(result.report.read, result.sample->processes.size());
    EXPECT_NEAR(static_cast<double>(result.report.read), runningExceptIdle, runningExceptIdle * 0.05);
}

// .github/ci/Invoke-TestSuite.ps1 allows this test to skip, by its name and the text of its first skip.
TEST(ProcessCollector, ReportsTheWslHostAsTheWslGroupWhenItRuns) {
    bool wslHostRunning = false;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    ASSERT_NE(snapshot, INVALID_HANDLE_VALUE);
    PROCESSENTRY32W entry{.dwSize = sizeof(PROCESSENTRY32W)};
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        if (_wcsnicmp(entry.szExeFile, L"vmmem", 5) == 0) wslHostRunning = true;
    }
    CloseHandle(snapshot);
    if (!wslHostRunning) GTEST_SKIP() << "The WSL virtual machine host is not running";
    if (isElevated()) GTEST_SKIP() << "Visibility without elevation needs a non-elevated test run";

    ProcessCollector collector;
    const auto sample = collector.collect();
    ASSERT_TRUE(sample.has_value());
    const auto grouped = aggregateProcesses(*sample);
    EXPECT_TRUE(std::any_of(grouped.groups.begin(), grouped.groups.end(), [](const ProcessGroup& group) {
        return group.name == L"WSL";
    }));
}

TEST(ProcessTracker, NewProcessNeedsBaselineAndPidReuseStartsNewBaseline) {
    ProcessTracker tracker;
    auto first = tracker.update({}, 100, {raw(42, 1, 10)});
    ASSERT_EQ(first.processes.size(), 1u);
    EXPECT_FALSE(first.processes[0].cpuUsagePercent.has_value());
    EXPECT_EQ(first.processes[0].workingSetBytes, 1024u);

    auto second = tracker.update({}, 200, {raw(42, 1, 48)});
    ASSERT_EQ(second.processes.size(), 1u);
    ASSERT_TRUE(second.processes[0].cpuUsagePercent.has_value());
    EXPECT_DOUBLE_EQ(*second.processes[0].cpuUsagePercent, 38.0);

    auto reused = tracker.update({}, 300, {raw(42, 2, 5)});
    ASSERT_EQ(reused.processes.size(), 1u);
    EXPECT_FALSE(reused.processes[0].cpuUsagePercent.has_value());
}

TEST(ProcessTracker, DisappearedProcessLosesItsBaseline) {
    ProcessTracker tracker;
    static_cast<void>(tracker.update({}, 100, {raw(7, 1, 10)}));
    static_cast<void>(tracker.update({}, 200, {}));
    auto returned = tracker.update({}, 300, {raw(7, 1, 30)});
    ASSERT_EQ(returned.processes.size(), 1u);
    EXPECT_FALSE(returned.processes[0].cpuUsagePercent.has_value());
}

TEST(ProcessTracker, InvalidDeltasRemainUnavailableAndRecoverNextTick) {
    ProcessTracker tracker;
    static_cast<void>(tracker.update({}, 100, {raw(7, 1, 10)}));

    const auto zeroSystemDelta = tracker.update({}, 100, {raw(7, 1, 20)});
    ASSERT_EQ(zeroSystemDelta.processes.size(), 1u);
    EXPECT_FALSE(zeroSystemDelta.processes[0].cpuUsagePercent.has_value());

    const auto backwardsProcessTime = tracker.update({}, 200, {raw(7, 1, 5)});
    ASSERT_EQ(backwardsProcessTime.processes.size(), 1u);
    EXPECT_FALSE(backwardsProcessTime.processes[0].cpuUsagePercent.has_value());

    const auto recovered = tracker.update({}, 300, {raw(7, 1, 5)});
    ASSERT_EQ(recovered.processes.size(), 1u);
    ASSERT_TRUE(recovered.processes[0].cpuUsagePercent.has_value());
    EXPECT_DOUBLE_EQ(*recovered.processes[0].cpuUsagePercent, 0.0);
}

TEST(ProcessTracker, FirstUpdateEstablishesTheBaseline) {
    ProcessTracker tracker;
    EXPECT_FALSE(tracker.hasBaseline());

    static_cast<void>(tracker.update({}, 100, {raw(7, 1, 10)}));
    EXPECT_TRUE(tracker.hasBaseline());
}

TEST(ProcessTracker, BaselineStaysEstablishedWhenANewProcessAppears) {
    ProcessTracker tracker;
    static_cast<void>(tracker.update({}, 100, {raw(7, 1, 10)}));

    const auto snapshot = tracker.update({}, 200, {raw(7, 1, 20), raw(8, 2, 5)});
    ASSERT_EQ(snapshot.processes.size(), 2u);
    EXPECT_FALSE(snapshot.processes[1].cpuUsagePercent.has_value());
    EXPECT_TRUE(tracker.hasBaseline());
}

TEST(ProcessTracker, BaselineStaysEstablishedWhenAPidIsReused) {
    ProcessTracker tracker;
    static_cast<void>(tracker.update({}, 100, {raw(7, 1, 10)}));

    const auto snapshot = tracker.update({}, 200, {raw(7, 2, 5)});
    ASSERT_EQ(snapshot.processes.size(), 1u);
    EXPECT_FALSE(snapshot.processes[0].cpuUsagePercent.has_value());
    EXPECT_TRUE(tracker.hasBaseline());
}

TEST(ProcessTracker, BaselineStaysEstablishedWhenInvalidDeltasLeaveNoProcessWithCpu) {
    ProcessTracker tracker;
    static_cast<void>(tracker.update({}, 100, {raw(7, 1, 10), raw(8, 2, 10)}));

    const auto zeroSystemDelta = tracker.update({}, 100, {raw(7, 1, 20), raw(8, 2, 20)});
    ASSERT_EQ(zeroSystemDelta.processes.size(), 2u);
    EXPECT_FALSE(zeroSystemDelta.processes[0].cpuUsagePercent.has_value());
    EXPECT_FALSE(zeroSystemDelta.processes[1].cpuUsagePercent.has_value());
    EXPECT_TRUE(tracker.hasBaseline());

    const auto backwardsProcessTime = tracker.update({}, 200, {raw(7, 1, 5), raw(8, 2, 5)});
    ASSERT_EQ(backwardsProcessTime.processes.size(), 2u);
    EXPECT_FALSE(backwardsProcessTime.processes[0].cpuUsagePercent.has_value());
    EXPECT_FALSE(backwardsProcessTime.processes[1].cpuUsagePercent.has_value());
    EXPECT_TRUE(tracker.hasBaseline());
}

TEST(ProcessAggregator, GroupsCursorAndWslWithoutLosingOtherProcesses) {
    ProcessSnapshot snapshot;
    snapshot.processes = {
        process(1, L"Cursor.exe", 20.0, 1024),
        process(2, L"CURSOR.EXE", 18.0, 2048),
        process(3, L"VmmemWSL.exe", 4.0, 4096),
        process(4, L"vmmem.exe", 1.0, 1024),
        process(5, L"Other.exe", 2.0, 512),
        process(6, L"vmmemWSL", 0.5, 512),
    };

    const auto grouped = aggregateProcesses(snapshot);
    ASSERT_EQ(grouped.groups.size(), 3u);
    EXPECT_EQ(grouped.groups[0].name, L"Cursor");
    EXPECT_EQ(grouped.groups[0].processCount, 2u);
    EXPECT_DOUBLE_EQ(*grouped.groups[0].cpuUsagePercent, 38.0);
    EXPECT_EQ(grouped.groups[0].workingSetBytes, 3072u);
    EXPECT_EQ(grouped.groups[1].name, L"WSL");
    EXPECT_DOUBLE_EQ(*grouped.groups[1].cpuUsagePercent, 5.5);
    EXPECT_EQ(grouped.groups[1].workingSetBytes, 5632u);
    EXPECT_EQ(grouped.groups[1].processCount, 3u);
    EXPECT_EQ(grouped.groups[2].name, L"other.exe");
}

TEST(ProcessAggregator, NewMemberLeavesGroupCpuAsTheMeasuredSum) {
    ProcessSnapshot snapshot;
    snapshot.processes = {
        process(1, L"Cursor.exe", 20.0, 1024),
        process(2, L"Cursor.exe", 18.0, 2048),
        process(3, L"Cursor.exe", 0.0, 512),
    };
    snapshot.processes[2].cpuUsagePercent.reset();

    const auto grouped = aggregateProcesses(snapshot);
    ASSERT_EQ(grouped.groups.size(), 1u);
    ASSERT_TRUE(grouped.groups[0].cpuUsagePercent.has_value());
    EXPECT_DOUBLE_EQ(*grouped.groups[0].cpuUsagePercent, 38.0);
    EXPECT_EQ(grouped.groups[0].processCount, 3u);
    EXPECT_EQ(grouped.groups[0].measuredProcessCount, 2u);
    EXPECT_EQ(grouped.groups[0].workingSetBytes, 3584u);
}

TEST(ProcessAggregator, GroupWithNoMeasuredMemberHasNoCpu) {
    ProcessSnapshot snapshot;
    snapshot.processes = {process(1, L"VmmemWSL.exe", 0.0, 4096), process(2, L"vmmem.exe", 0.0, 1024)};
    snapshot.processes[0].cpuUsagePercent.reset();
    snapshot.processes[1].cpuUsagePercent.reset();

    const auto grouped = aggregateProcesses(snapshot);
    ASSERT_EQ(grouped.groups.size(), 1u);
    EXPECT_FALSE(grouped.groups[0].cpuUsagePercent.has_value());
    EXPECT_EQ(grouped.groups[0].processCount, 2u);
    EXPECT_EQ(grouped.groups[0].measuredProcessCount, 0u);
}

TEST(ProcessAggregator, TopByCpuSelectionUsesPartialGroupCpu) {
    ProcessSnapshot snapshot;
    snapshot.processes = {
        process(1, L"Cursor.exe", 30.0, 1),
        process(2, L"Cursor.exe", 0.0, 1),
        process(3, L"busy.exe", 10.0, 1),
    };
    snapshot.processes[1].cpuUsagePercent.reset();

    const auto selected = selectProcessGroups(aggregateProcesses(snapshot), 1, {});
    ASSERT_EQ(selected.groups.size(), 1u);
    EXPECT_EQ(selected.groups[0].name, L"Cursor");
}

TEST(ProcessAggregator, RetainsTrackedGroupsAndTopCpuAndMemory) {
    ProcessGroupSnapshot snapshot;
    snapshot.groups = {
        {.name = L"Cursor", .cpuUsagePercent = 1.0, .workingSetBytes = 1},
        {.name = L"WSL", .cpuUsagePercent = 1.0, .workingSetBytes = 1},
        {.name = L"cpu.exe", .cpuUsagePercent = 50.0, .workingSetBytes = 2},
        {.name = L"memory.exe", .cpuUsagePercent = 2.0, .workingSetBytes = 100},
        {.name = L"small.exe", .cpuUsagePercent = 0.0, .workingSetBytes = 0},
    };

    const auto selected = selectProcessGroups(std::move(snapshot), 1, {L"cursor.exe", L"vmmemwsl.exe"});
    ASSERT_EQ(selected.groups.size(), 4u);
    EXPECT_EQ(selected.groups[0].name, L"Cursor");
    EXPECT_EQ(selected.groups[1].name, L"WSL");
    EXPECT_EQ(selected.groups[2].name, L"cpu.exe");
    EXPECT_EQ(selected.groups[3].name, L"memory.exe");
}

TEST(ProcessAggregator, UntrackedGroupsHaveNoSpecialTreatment) {
    ProcessGroupSnapshot snapshot;
    snapshot.groups = {
        {.name = L"Cursor", .cpuUsagePercent = 1.0, .workingSetBytes = 1},
        {.name = L"WSL", .cpuUsagePercent = 1.0, .workingSetBytes = 1},
        {.name = L"cpu.exe", .cpuUsagePercent = 50.0, .workingSetBytes = 2},
        {.name = L"memory.exe", .cpuUsagePercent = 2.0, .workingSetBytes = 100},
    };
    const auto selected = selectProcessGroups(std::move(snapshot), 1, {});
    ASSERT_EQ(selected.groups.size(), 2u);
    EXPECT_EQ(selected.groups[0].name, L"cpu.exe");
    EXPECT_EQ(selected.groups[1].name, L"memory.exe");
}
