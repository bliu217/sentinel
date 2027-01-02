#include "storage/history_summary.h"

#include "storage/format_version.h"
#include "storage/packed_data.h"

#include <sqlite3.h>

#include <map>
#include <new>
#include <ranges>
#include <stdexcept>
#include <utility>

namespace sentinel::storage {
namespace {

/** The layout `transferSummary` describes. Reading older layouts stays possible; a newer one is refused. */
constexpr std::int64_t FORMAT_VERSION = 1;

/** Ticks and names that a summary refers to by index, each saved once. */
struct References {
    std::vector<TickPosition> ticks;
    std::vector<std::string> names;
};

/** The index of `value` in `values`, to which it is added when it is new. */
template<class Value>
[[nodiscard]] std::uint64_t indexOf(std::vector<Value>& values, const Value& value) {
    const auto index = static_cast<std::uint64_t>(std::ranges::find(values, value) - values.begin());
    if (index == values.size()) values.push_back(value);
    return index;
}

/** What refers to a tick or a name of one group, as indexes into `References`. */
struct GroupReferences {
    std::uint64_t coverageTick{};
    std::uint64_t mostPrivateTick{};
    std::uint64_t mostPrivateName{};
    std::uint64_t firstTick{};
    std::uint64_t firstName{};
};

/** Collect what the groups of `summary` refer to into `references`, and answer where each group's are in it. */
[[nodiscard]] std::vector<GroupReferences> collectReferences(const HistorySummary& summary, References& references) {
    std::vector<GroupReferences> output;
    for (const SummarizedGroup& group : summary.groups) {
        GroupReferences& indexes = output.emplace_back();
        if (const auto& lowest = group.values.total.lowestCoverage) indexes.coverageTick = indexOf(references.ticks, lowest->tick);
        indexes.mostPrivateTick = indexOf(references.ticks, group.values.name->tick);
        indexes.mostPrivateName = indexOf(references.names, group.values.name->name);
        indexes.firstTick = indexOf(references.ticks, group.presence.first->tick);
        indexes.firstName = indexOf(references.names, group.presence.first->name);
    }
    return output;
}

/** Set the names and ticks of the groups of `summary` to those that `indexes` says they have in `references`. */
void resolveReferences(HistorySummary& summary, const std::vector<GroupReferences>& indexes, const References& references) {
    for (std::size_t index = 0; index < summary.groups.size(); ++index) {
        // Throws when there is no such tick or name.
        SummarizedGroup& group = summary.groups[index];
        if (auto& lowest = group.values.total.lowestCoverage) lowest->tick = references.ticks.at(indexes[index].coverageTick);
        group.values.name = {references.names.at(indexes[index].mostPrivateName), references.ticks.at(indexes[index].mostPrivateTick)};
        group.presence.first = {references.names.at(indexes[index].firstName), references.ticks.at(indexes[index].firstTick)};
    }
}

/** An integer that is usually near 0. */
template<class Stream>
void transferSmall(Stream& stream, std::int64_t& value) {
    transferDifference(stream, value, 0);
}

/** The sum of `total` as one number, which loses only rounding. */
template<class Stream, class T>
void transferSums(Stream& stream, const std::vector<MeasurementTotal<T>*>& totals) {
    std::vector<double> sums;
    for (const MeasurementTotal<T>* total : totals) sums.push_back(total->sum());
    std::vector<double*> numbers;
    for (double& sum : sums) numbers.push_back(&sum);
    transferNumbers(stream, numbers);
    for (std::size_t index = 0; index < totals.size(); ++index) {
        totals[index]->roundedSum = sums[index];
        totals[index]->lost = 0;
    }
}

/** CPU percentages of several totals. */
template<class Stream>
void transferMeasurements(Stream& stream, const std::vector<MeasurementTotal<double>*>& totals) {
    for (MeasurementTotal<double>* total : totals) transferSmall(stream, total->count);
    for (double MeasurementTotal<double>::* const value : {&MeasurementTotal<double>::minimum, &MeasurementTotal<double>::maximum}) {
        std::vector<double*> numbers;
        for (MeasurementTotal<double>* total : totals) numbers.push_back(&(total->*value));
        transferNumbers(stream, numbers);
    }
    transferSums(stream, totals);
}

/** Byte counts of several totals. */
template<class Stream>
void transferMeasurements(Stream& stream, const std::vector<MeasurementTotal<std::int64_t>*>& totals) {
    for (MeasurementTotal<std::int64_t>* total : totals) transferSmall(stream, total->count);
    for (MeasurementTotal<std::int64_t>* total : totals) transferDifference(stream, total->minimum, 0);
    for (MeasurementTotal<std::int64_t>* total : totals) transferDifference(stream, total->maximum, total->minimum);
    transferSums(stream, totals);
}

template<class Stream>
void transferReferences(Stream& stream, References& references, std::int64_t stretchUtcMilliseconds) {
    stream.transferCount(references.names);
    for (std::string& name : references.names) stream.transferText(name);
    stream.transferCount(references.ticks);
    std::int64_t previousId = 0;
    for (TickPosition& tick : references.ticks) {
        transferDifference(stream, tick.first, stretchUtcMilliseconds);
        transferNext(stream, tick.second, previousId);
    }
}

/**
 * The layout of a summary: the system's totals, then the groups', one column after another, which refer to
 * names and ticks by index. A new statistic is a new column and a new format version.
 */
template<class Stream>
void transferSummary(Stream& stream, HistorySummary& summary, std::vector<GroupReferences>& indexes, References& references,
    SummaryExtent extent) {
    transferMeasurements(stream, std::vector{&summary.system.cpuUsagePercent});
    transferMeasurements(stream, std::vector{&summary.system.memoryUsedBytes});
    if (extent == SummaryExtent::System) return;
    transferReferences(stream, references, summary.stretchUtcMilliseconds);
    stream.transferCount(summary.groups);
    indexes.resize(summary.groups.size());
    std::vector<MeasurementTotal<double>*> cpu;
    std::vector<MeasurementTotal<std::int64_t>*> bytes;
    for (SummarizedGroup& group : summary.groups) {
        transferSmall(stream, group.presence.tickCount);
        transferDifference(stream, group.values.total.savedCount, group.presence.tickCount);
        cpu.push_back(&group.values.total.cpuUsagePercent);
    }
    for (SummarizedGroup& group : summary.groups) bytes.push_back(&group.values.total.workingSetBytes);
    for (SummarizedGroup& group : summary.groups) bytes.push_back(&group.values.total.privateBytes);
    transferMeasurements(stream, cpu);
    transferMeasurements(stream, bytes);
    for (SummarizedGroup& group : summary.groups) {
        auto hasUnknownCoverage = static_cast<std::uint8_t>(group.values.total.hasUnknownCoverage);
        stream.transferByte(hasUnknownCoverage);
        group.values.total.hasUnknownCoverage = hasUnknownCoverage != 0;
    }
    for (SummarizedGroup& group : summary.groups) stream.transferPresence(group.values.total.lowestCoverage);
    for (SummarizedGroup& group : summary.groups) {
        auto& lowest = group.values.total.lowestCoverage;
        if (!lowest) continue;
        transferSmall(stream, lowest->coverage.processCount);
        transferDifference(stream, lowest->coverage.measuredProcessCount, lowest->coverage.processCount);
        // Worked out again rather than saved.
        lowest->share = static_cast<double>(lowest->coverage.measuredProcessCount)
            / static_cast<double>(lowest->coverage.processCount);
    }
    for (std::uint64_t GroupReferences::* const index : {&GroupReferences::coverageTick, &GroupReferences::mostPrivateTick,
            &GroupReferences::mostPrivateName, &GroupReferences::firstTick, &GroupReferences::firstName}) {
        for (GroupReferences& group : indexes) stream.transferUnsigned(group.*index);
    }
}

[[nodiscard]] std::int64_t checksumOf(const EncodedSummary& summary) {
    Checksum checksum;
    for (const std::int64_t value : {summary.stretchUtcMilliseconds, summary.tickCount, summary.formatVersion,
            storage::checksumOf(std::span(summary.data))}) checksum.add(value);
    return checksum.value();
}

}  // namespace

std::int64_t findStretchStart(std::int64_t utcMilliseconds) {
    const std::int64_t length = SUMMARY_STRETCH.count();
    const std::int64_t past = utcMilliseconds % length;
    return utcMilliseconds - (past < 0 ? past + length : past);
}

std::vector<HistorySummary> summarizeHistory(const TickBlock& block) {
    std::vector<HistorySummary> output;
    for (auto tick = block.ticks.begin(); tick != block.ticks.end();) {
        HistorySummary& summary = output.emplace_back();
        summary.stretchUtcMilliseconds = findStretchStart(tick->utcMilliseconds);
        ByProcessGroup<SummarizedGroup> groups;
        std::vector<Spelling<SummarizedGroup>> spellings(block.groupNames.size());
        for (; tick != block.ticks.end() && findStretchStart(tick->utcMilliseconds) == summary.stretchUtcMilliseconds; ++tick) {
            ++summary.system.tickCount;
            if (tick->system) {
                summary.system.cpuUsagePercent.add(tick->system->cpuPercent);
                summary.system.memoryUsedBytes.add(tick->system->memoryUsedBytes);
            }
            const TickPosition position{tick->utcMilliseconds, tick->id};
            for (const PackedProcessGroup& saved : tick->groups) {
                Spelling<SummarizedGroup>& spelling = spellings[saved.nameIndex];
                if (spelling.group == nullptr) {
                    const std::wstring name = telemetry::canonicalProcessGroupName(text::fromUtf8(block.groupNames[saved.nameIndex]));
                    spelling = {text::toUtf8(name), &groups[name]};
                }
                spelling.group->presence.add(spelling.name, position);
                spelling.group->values.add(spelling.name, position, valuesOf(saved));
            }
        }
        for (SummarizedGroup& group : groups | std::views::values) summary.groups.push_back(std::move(group));
    }
    return output;
}

void addToSummary(HistorySummary& summary, const HistorySummary& other) {
    summary.system.add(other.system);
    ByProcessGroup<SummarizedGroup> groups;
    for (const HistorySummary* part : {&std::as_const(summary), &other}) {
        for (const SummarizedGroup& group : part->groups) {
            SummarizedGroup& total = groups[text::fromUtf8(group.presence.first->name)];
            total.values.add(group.values);
            total.presence.add(group.presence);
        }
    }
    summary.groups.clear();
    for (SummarizedGroup& group : groups | std::views::values) summary.groups.push_back(std::move(group));
}

EncodedSummary encodeSummary(const HistorySummary& summary) {
    HistorySummary source = summary;
    References references;
    std::vector<GroupReferences> indexes = collectReferences(source, references);
    PackedDataWriter writer;
    transferSummary(writer, source, indexes, references, SummaryExtent::ProcessGroups);
    EncodedSummary encoded{.stretchUtcMilliseconds = summary.stretchUtcMilliseconds, .tickCount = summary.system.tickCount,
        .formatVersion = FORMAT_VERSION, .data = compress(writer.bytes())};
    encoded.checksum = checksumOf(encoded);
    return encoded;
}

HistorySummary decodeSummary(const EncodedSummary& encoded, SummaryExtent extent) {
    if (encoded.checksum != checksumOf(encoded)) throw SQLiteError(SQLITE_CORRUPT, "A history summary is damaged");
    if (encoded.formatVersion > FORMAT_VERSION) {
        throw SQLiteError(SQLITE_ERROR, newerFormatMessage("A history summary", encoded.formatVersion, FORMAT_VERSION));
    }
    try {
        const std::vector<std::byte> bytes = decompress(encoded.data);
        PackedDataReader reader(bytes);
        HistorySummary summary{.stretchUtcMilliseconds = encoded.stretchUtcMilliseconds,
            .system = {.tickCount = encoded.tickCount}};
        std::vector<GroupReferences> indexes;
        References references;
        transferSummary(reader, summary, indexes, references, extent);
        if (extent == SummaryExtent::ProcessGroups) {
            if (!reader.isAtEnd()) throw std::runtime_error("data after the last column");
            resolveReferences(summary, indexes, references);
        }
        return summary;
    } catch (const std::bad_alloc&) {
        throw SQLiteError(SQLITE_NOMEM, "Not enough memory to read a history summary");
    } catch (const std::exception& error) {
        throw SQLiteError(SQLITE_CORRUPT, std::string("A history summary is damaged: ") + error.what());
    }
}

}  // namespace sentinel::storage
