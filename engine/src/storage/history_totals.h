#pragma once

#include "sentinel/storage/sqlite_store.h"
#include "sentinel/telemetry/process_aggregator.h"
#include "sentinel/text_encoding.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

/**
 * What a history query adds up of the ticks it reads. A total can also be added to another, as if it had been
 * given the other's ticks itself: where one of several equal ticks decides an answer, the earliest does,
 * whatever order they are added in.
 */
namespace sentinel::storage {

/** A tick's place in history: its time, then its id. */
using TickPosition = std::pair<std::int64_t, std::int64_t>;

/** Totals one measurement. */
template<class T>
struct MeasurementTotal {
    std::int64_t count{};
    /** No meaning while `count` is 0, nor has `maximum`. */
    T minimum{};
    T maximum{};
    double roundedSum{};
    /** What rounding has left out of `roundedSum`. */
    double lost{};

    void add(T value) {
        minimum = count == 0 ? value : std::min(minimum, value);
        maximum = count == 0 ? value : std::max(maximum, value);
        ++count;
        addToSum(static_cast<double>(value));
    }
    void add(const MeasurementTotal& other) {
        if (other.count == 0) return;
        minimum = count == 0 ? other.minimum : std::min(minimum, other.minimum);
        maximum = count == 0 ? other.maximum : std::max(maximum, other.maximum);
        count += other.count;
        addToSum(other.roundedSum);
        lost += other.lost;
    }
    [[nodiscard]] double sum() const { return roundedSum + lost; }
    /** Absent when nothing was added. */
    [[nodiscard]] std::optional<MeasurementSummary<T>> summarize() const {
        if (count == 0) return std::nullopt;
        return MeasurementSummary<T>{minimum, sum() / static_cast<double>(count), maximum};
    }

private:
    /**
     * Neumaier's compensated sum, as SQLite's TOTAL uses, so a long run of ticks does not build up
     * a plain sum's rounding. The average itself is still rounded.
     */
    void addToSum(double added) {
        const double sum = roundedSum + added;
        lost += std::abs(roundedSum) >= std::abs(added) ? (roundedSum - sum) + added : (added - sum) + roundedSum;
        roundedSum = sum;
    }
};

/** Totals the system samples of ticks. */
struct SystemTotal {
    /** With or without a system sample. */
    std::int64_t tickCount{};
    MeasurementTotal<double> cpuUsagePercent;
    MeasurementTotal<std::int64_t> memoryUsedBytes;

    void add(const SystemTotal& other) {
        tickCount += other.tickCount;
        cpuUsagePercent.add(other.cpuUsagePercent);
        memoryUsedBytes.add(other.memoryUsedBytes);
    }
};

/** What one tick saved of a process group, without the group's name. */
struct SavedGroupValues {
    std::optional<double> cpuPercent;
    std::int64_t workingSetBytes{};
    std::int64_t privateBytes{};
    std::int64_t processCount{};
    std::optional<std::int64_t> measuredProcessCount;
};

/** A process group's coverage on one tick that saved members of it. */
struct CoverageOfTick {
    ProcessGroupCoverage coverage;
    TickPosition tick;
    /** Of the members, those measured. */
    double share{};
};

/** Totals what ticks saved of a process group. */
struct ProcessGroupTotal {
    /** How often the group was saved: twice on a tick that saved it under two aliases. */
    std::int64_t savedCount{};
    MeasurementTotal<double> cpuUsagePercent;
    MeasurementTotal<std::int64_t> workingSetBytes;
    MeasurementTotal<std::int64_t> privateBytes;
    bool hasUnknownCoverage{};
    /** Absent when no tick of known coverage saved members. Of equal shares, the earliest tick's. */
    std::optional<CoverageOfTick> lowestCoverage;

    /** Add what the tick at `tick` saved of the group. */
    void add(const SavedGroupValues& saved, const TickPosition& tick) {
        ++savedCount;
        // A pass on which no member was measured counts toward memory but not CPU.
        if (saved.cpuPercent) cpuUsagePercent.add(*saved.cpuPercent);
        workingSetBytes.add(saved.workingSetBytes);
        privateBytes.add(saved.privateBytes);
        if (!saved.measuredProcessCount) hasUnknownCoverage = true;
        // A tick without members has no measured share, so it is never the lowest.
        else if (saved.processCount > 0) addCoverage({*saved.measuredProcessCount, saved.processCount}, tick);
    }
    void add(const ProcessGroupTotal& other) {
        savedCount += other.savedCount;
        cpuUsagePercent.add(other.cpuUsagePercent);
        workingSetBytes.add(other.workingSetBytes);
        privateBytes.add(other.privateBytes);
        hasUnknownCoverage |= other.hasUnknownCoverage;
        if (other.lowestCoverage) addCoverage(other.lowestCoverage->coverage, other.lowestCoverage->tick);
    }
    [[nodiscard]] ProcessGroupStatistics summarize() const {
        return {.tickCount = savedCount, .cpuUsagePercent = cpuUsagePercent.summarize(),
            .workingSetBytes = workingSetBytes.summarize(), .privateBytes = privateBytes.summarize(),
            // A tick of unknown coverage could have been the lowest, so then the lowest is unknown.
            .lowestCoverage = hasUnknownCoverage || !lowestCoverage ? std::nullopt : std::optional(lowestCoverage->coverage)};
    }
    /** The ticks' CPU percentages added up; absent when none had one. */
    [[nodiscard]] std::optional<double> cpuPercentSum() const {
        return cpuUsagePercent.count == 0 ? std::nullopt : std::optional(cpuUsagePercent.sum());
    }

private:
    void addCoverage(const ProcessGroupCoverage& coverage, const TickPosition& tick) {
        const double share = static_cast<double>(coverage.measuredProcessCount)
            / static_cast<double>(coverage.processCount);
        if (lowestCoverage) {
            if (share > lowestCoverage->share) return;
            if (share == lowestCoverage->share && tick >= lowestCoverage->tick) return;
        }
        lowestCoverage = {coverage, tick, share};
    }
};

/**
 * A name of a process group, and the tick that gave it. Spellings that differ only in case beyond ASCII are
 * one group but have different canonical names, so an answer picks one. The choice means nothing, but
 * clients have always seen it.
 */
struct NameOfTick {
    /** Canonical, as UTF-8. */
    std::string name;
    TickPosition tick;
};

/** Counts the ticks that saved a process group, each once however many of its aliases it was saved under. */
struct GroupPresence {
    std::int64_t tickCount{};
    /** The earliest tick's. Absent before the first tick. */
    std::optional<NameOfTick> first;

    /** Count the tick at `tick`, which saved the group as `name`. Calls for one tick come one after another. */
    void add(const std::string& name, const TickPosition& tick) {
        if (lastTick_ == tick) return;
        lastTick_ = tick;
        ++tickCount;
        if (!first || tick < first->tick) first = {name, tick};
    }
    /** Add what was counted of other ticks. */
    void add(const GroupPresence& other) {
        tickCount += other.tickCount;
        if (other.first && (!first || other.first->tick < first->tick)) first = other.first;
    }

private:
    std::optional<TickPosition> lastTick_;
};

/** A process group over the ticks of a range. */
struct GroupTotal {
    ProcessGroupTotal total;
    /** From the tick with the most private bytes, the earliest when several have it. Absent before the first tick. */
    std::optional<NameOfTick> name;

    void add(const std::string& savedName, const TickPosition& tick, const SavedGroupValues& saved) {
        if (isNamedBy(saved.privateBytes, tick)) name = {savedName, tick};
        total.add(saved, tick);
    }
    void add(const GroupTotal& other) {
        if (other.name && isNamedBy(other.total.privateBytes.maximum, other.name->tick)) name = other.name;
        total.add(other.total);
    }

private:
    [[nodiscard]] bool isNamedBy(std::int64_t privateBytes, const TickPosition& tick) const {
        if (!name || privateBytes > total.privateBytes.maximum) return true;
        // The tick first: ticks are mostly added in order, so that is hardly ever true and costs least.
        return tick < name->tick && privateBytes == total.privateBytes.maximum;
    }
};

/**
 * Compare text as Windows compares file names: ordinal, ignoring case across all of Unicode, never ignoring
 * accents. Negative, zero and positive mean less, equal and greater.
 */
[[nodiscard]] inline int compareOrdinalIgnoringCase(std::wstring_view left, std::wstring_view right) {
    if (left.empty() || right.empty()) return static_cast<int>(!left.empty()) - static_cast<int>(!right.empty());
    // CSTR_LESS_THAN, CSTR_EQUAL, and CSTR_GREATER_THAN are 1, 2, and 3.
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
        right.data(), static_cast<int>(right.size()), TRUE) - CSTR_EQUAL;
}

/** Order names as `compareOrdinalIgnoringCase` does. */
struct OrderIgnoringCase {
    [[nodiscard]] bool operator()(const std::wstring& left, const std::wstring& right) const {
        return compareOrdinalIgnoringCase(left, right) < 0;
    }
};

/**
 * Values by process group. What was saved under any alias of a group is that group's, and group
 * names compare ignoring case, as Windows file names do.
 */
template<class Value>
using ByProcessGroup = std::map<std::wstring, Value, OrderIgnoringCase>;

/**
 * Remembers, per saved name, the value found for its group. The group is worked out once per distinct
 * saved name, because doing so for everything saved would dominate a long read.
 */
template<class Value>
class GroupValueBySavedName {
public:
    /**
     * The value for the UTF-8 name `saved`, from `find(canonicalName)` when the name is new.
     * It stays where it is as more names are read.
     */
    template<class Find>
    [[nodiscard]] const Value& findValue(std::string_view saved, const Find& find) {
        if (const auto known = values_.find(saved); known != values_.end()) return known->second;
        return values_.emplace(std::string(saved), find(telemetry::canonicalProcessGroupName(text::fromUtf8(saved))))
            .first->second;
    }

private:
    struct Hash {
        using is_transparent = void;
        [[nodiscard]] std::size_t operator()(std::string_view name) const noexcept {
            return std::hash<std::string_view>{}(name);
        }
    };
    std::unordered_map<std::string, Value, Hash, std::equal_to<>> values_;
};

}  // namespace sentinel::storage
