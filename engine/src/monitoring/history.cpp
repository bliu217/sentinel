#include "sentinel/monitoring/history.h"

#include "method_refusal.h"
#include "runtime_inputs.h"
#include "wire_values.h"
#include "sentinel/storage/sqlite_store.h"
#include "sentinel/telemetry/process_aggregator.h"

#include <sqlite3.h>

#include <algorithm>
#include <charconv>
#include <map>
#include <ranges>
#include <set>
#include <utility>

namespace sentinel::monitoring {
namespace {

using Json = nlohmann::json;
using SteadyClock = std::chrono::steady_clock;

[[nodiscard]] ProtocolError unreadable(const std::exception& error) {
    return {ErrorKind::Unavailable, {}, std::string("History cannot be read: ") + error.what(), ErrorReason::Unreadable};
}

[[nodiscard]] ProtocolError timedOut(bool isBeingSummarized = false) {
    std::string message = "The history query exceeded its time limit";
    if (isBeingSummarized) message += "; older history in its range is still being summarized, and it will be faster after that";
    return {ErrorKind::Unavailable, {}, std::move(message), ErrorReason::Timeout};
}

/**
 * A UTC time in integer milliseconds that a `system_clock` time point holds exactly. The clock's
 * ticks are finer than a millisecond, so a time beyond its range is refused rather than wrapped.
 */
[[nodiscard]] std::chrono::system_clock::time_point requireUtc(const Json& params, const char* name) {
    using std::chrono::milliseconds;
    constexpr auto latest = std::chrono::duration_cast<milliseconds>(std::chrono::system_clock::duration::max());
    constexpr auto earliest = std::chrono::duration_cast<milliseconds>(std::chrono::system_clock::duration::min());
    const auto value = params.find(name);
    if (value == params.end() || !value->is_number_integer()) {
        refuseParams(std::string(name) + " must be a UTC time in integer milliseconds");
    }
    // An unsigned number past the signed range would otherwise read back as a negative time.
    const bool unsignedBeyond = value->is_number_unsigned()
        && value->get<std::uint64_t>() > static_cast<std::uint64_t>(latest.count());
    const milliseconds utc{value->get<std::int64_t>()};
    if (unsignedBeyond || utc < earliest || utc > latest) {
        refuseParams(std::string(name) + " must be a UTC time from " + std::to_string(earliest.count()) + " to "
            + std::to_string(latest.count()) + " milliseconds");
    }
    return std::chrono::system_clock::time_point{utc};
}

/** The half-open UTC range `[from, to)` every history method takes. */
struct UtcRange {
    std::chrono::system_clock::time_point from;
    std::chrono::system_clock::time_point to;
};

/** `from` and `to`, with `to` not earlier than `from`; any parameter but those and `others` is refused. */
[[nodiscard]] UtcRange requireRange(const Json& params, std::set<std::string> others) {
    others.insert({"from", "to"});
    requireKnownParams(params, others);
    const UtcRange range{requireUtc(params, "from"), requireUtc(params, "to")};
    if (range.to < range.from) refuseParams("to must not be earlier than from");
    return range;
}

/** An optional array of strings; absent or null reads as empty. */
[[nodiscard]] std::vector<std::string> optionalNames(const Json& params, const char* name) {
    std::vector<std::string> names;
    const auto value = params.find(name);
    if (value == params.end() || value->is_null()) return names;
    if (!value->is_array()) refuseParams(std::string(name) + " must be an array of names");
    for (const Json& item : *value) {
        if (!item.is_string() || item.get_ref<const std::string&>().empty()) {
            refuseParams(std::string(name) + " must be an array of names");
        }
        names.push_back(item.get<std::string>());
    }
    return names;
}

[[nodiscard]] std::vector<detection::EventType> parseTypes(const Json& params) {
    std::vector<detection::EventType> types;
    for (const std::string& name : optionalNames(params, "types")) {
        // The wire table reads an unknown name as its first entry, so only a name that encodes back is known.
        const auto type = Json(name).get<detection::EventType>();
        if (Json(type) != name) refuseParams("Unknown anomaly type: " + name);
        types.push_back(type);
    }
    return types;
}

/**
 * The saved group names a requested name can mean: itself, and the group a known executable
 * alias belongs to (`cursor.exe` is Cursor). Saved names are matched case-insensitively.
 */
[[nodiscard]] std::vector<std::wstring> parseGroups(const Json& params) {
    std::vector<std::wstring> groups;
    for (const std::string& name : optionalNames(params, "groups")) {
        const std::wstring requested = text::fromUtf8(name);
        groups.push_back(requested);
        groups.push_back(telemetry::processGroupName(requested));
    }
    return groups;
}

/** A page cursor as clients see it: opaque text naming the time and id of the last item sent. */
[[nodiscard]] std::string encodeCursor(const storage::PageCursor& cursor) {
    return std::to_string(cursor.utcMilliseconds) + "." + std::to_string(cursor.id);
}

/** The optional `cursor` of a paged method whose pages list `items`. */
[[nodiscard]] std::optional<storage::PageCursor> parseCursor(const Json& params, const std::string& items) {
    const auto value = params.find("cursor");
    if (value == params.end() || value->is_null()) return std::nullopt;
    const auto invalid = [&items] { refuseParams("cursor must be a nextCursor from an earlier " + items + " page"); };
    if (!value->is_string()) invalid();
    const std::string& text = value->get_ref<const std::string&>();
    const std::size_t dot = text.find('.', 1);
    if (dot == std::string::npos) invalid();
    storage::PageCursor cursor;
    const char* end = text.data() + text.size();
    const auto time = std::from_chars(text.data(), text.data() + dot, cursor.utcMilliseconds);
    const auto id = std::from_chars(text.data() + dot + 1, end, cursor.id);
    if (time.ec != std::errc{} || time.ptr != text.data() + dot || id.ec != std::errc{} || id.ptr != end) {
        invalid();
    }
    return cursor;
}

/**
 * A `limit` that is a whole number from 1 to `most`. When `absent` is given, a missing or null
 * `limit` is that number; otherwise `limit` is required.
 */
[[nodiscard]] std::int64_t boundedLimit(const Json& params, std::int64_t most,
    std::optional<std::int64_t> absent = std::nullopt) {
    const auto value = params.find("limit");
    if (absent && (value == params.end() || value->is_null())) return *absent;
    // An unsigned number past the signed range reads back as a negative limit, so it is refused below 1.
    if (value == params.end() || !value->is_number_integer() || value->get<std::int64_t>() < 1
        || value->get<std::int64_t>() > most) {
        refuseParams("limit must be a whole number from 1 to " + std::to_string(most));
    }
    return value->get<std::int64_t>();
}

/** A paged query, and the most items its page holds: the request's `limit`, or else the full page size. */
template<class Query>
struct Page {
    Query query;
    std::int64_t size;
};

/**
 * Set a paged query to start after the request's `cursor` and read one page of `items`, returning the
 * page with its size. The query reads one more than a page, which shows whether another page follows.
 */
template<class Query>
[[nodiscard]] Page<Query> selectPage(Query query, const Json& params, const std::string& items,
    std::int64_t pageSize) {
    query.after = parseCursor(params, items);
    const std::int64_t size = boundedLimit(params, pageSize, pageSize);
    query.limit = size + 1;
    return {std::move(query), size};
}

/**
 * Cut `found`, read one past a page, to `size` items. Returns the cursor after the last item kept
 * when another page follows, else null; `cursorOf` names an item's place in the paging order.
 */
template<class Item, class CursorOf>
[[nodiscard]] Json endPage(std::vector<Item>& found, std::int64_t size, CursorOf cursorOf) {
    if (!std::cmp_greater(found.size(), size)) return nullptr;
    found.resize(static_cast<std::size_t>(size));
    return encodeCursor(cursorOf(found.back()));
}

/** The process groups captured with an anomaly, or null when there are none. */
[[nodiscard]] Json encodeProcessContext(const std::optional<attribution::ProcessContext>& context) {
    if (!context) return nullptr;
    Json groups = Json::array();
    for (const telemetry::ProcessGroup& group : context->groups) groups.push_back(detail::encodeProcessGroup(group));
    return {{"sampledUtcMs", detail::millis(context->sampledAt.utc)}, {"groups", std::move(groups)}};
}

[[nodiscard]] Json encodeAnomaly(const storage::StoredAnomaly& anomaly) {
    return {{"type", anomaly.type}, {"state", anomaly.state}, {"value", anomaly.value},
        {"occurredUtcMs", anomaly.occurredUtcMilliseconds}, {"observedUtcMs", anomaly.observedUtcMilliseconds},
        {"processContext", encodeProcessContext(anomaly.processContext)}};
}

[[nodiscard]] Page<storage::AnomalyQuery> parseAnomalyQuery(const Json& params, std::int64_t pageSize) {
    const UtcRange range = requireRange(params, {"types", "groups", "cursor", "limit"});
    storage::AnomalyQuery query;
    query.from = range.from;
    query.to = range.to;
    query.types = parseTypes(params);
    query.groups = parseGroups(params);
    return selectPage(std::move(query), params, "anomalies", pageSize);
}

[[nodiscard]] Page<storage::EpisodeQuery> parseEpisodeQuery(const Json& params, std::int64_t pageSize) {
    const UtcRange range = requireRange(params, {"types", "cursor", "limit"});
    return selectPage(storage::EpisodeQuery{.from = range.from, .to = range.to, .types = parseTypes(params)},
        params, "episodes", pageSize);
}

/** `episodes` as storage knows them. */
[[nodiscard]] std::vector<storage::LiveEpisode> toStorage(const std::vector<EpisodeInProgress>& episodes) {
    std::vector<storage::LiveEpisode> live;
    for (const EpisodeInProgress& episode : episodes) live.push_back({episode.type, episode.startedUtcMs});
    return live;
}

/** An episode, or a sampling delay, which has a moment and a length instead of a start, an end and a peak. */
[[nodiscard]] Json encodeEpisode(const storage::StoredEpisode& episode) {
    if (episode.type == detection::EventType::SamplingDelay) {
        return {{"type", episode.type}, {"occurredUtcMs", episode.started->occurredUtcMilliseconds},
            {"delayMilliseconds", episode.started->value},
            {"processContext", encodeProcessContext(episode.started->processContext)}};
    }
    const auto timeOf = [](const std::optional<storage::StoredAnomaly>& event) {
        return event ? Json(event->occurredUtcMilliseconds) : Json(nullptr);
    };
    const auto contextOf = [](const std::optional<storage::StoredAnomaly>& event) {
        return event ? encodeProcessContext(event->processContext) : Json(nullptr);
    };
    return {{"type", episode.type}, {"startUtcMs", timeOf(episode.started)},
        {"startState", episode.started ? "Observed" : "NotSaved"}, {"endUtcMs", timeOf(episode.stopped)},
        {"endState", episode.end}, {"lastHeldUtcMs", detail::encodeOptional(episode.lastHeldUtcMilliseconds)},
        {"peak", episode.peak ? Json{{"percent", episode.peak->percent}, {"utcMs", episode.peak->utcMilliseconds},
            {"isPartial", episode.peak->isPartial}} : Json(nullptr)},
        {"startProcessContext", contextOf(episode.started)}, {"endProcessContext", contextOf(episode.stopped)}};
}

[[nodiscard]] Page<storage::GapQuery> parseGapQuery(const Json& params, std::int64_t pageSize) {
    const UtcRange range = requireRange(params, {"cursor", "limit"});
    return selectPage(storage::GapQuery{range.from, range.to}, params, "gaps", pageSize);
}

[[nodiscard]] Json encodeSpans(const std::vector<storage::HistorySpan>& spans) {
    Json encoded = Json::array();
    for (const storage::HistorySpan& span : spans) {
        encoded.push_back({{"startUtcMs", detail::millis(span.start)}, {"endUtcMs", detail::millis(span.end)}});
    }
    return encoded;
}

[[nodiscard]] Json encodeGap(const storage::MonitoringGap& gap) {
    return {{"startUtcMs", detail::millis(gap.start)}, {"endUtcMs", detail::millis(gap.end)}, {"cause", gap.cause}};
}

/** A whole number of milliseconds greater than zero. */
[[nodiscard]] std::chrono::milliseconds requirePositiveMillis(const Json& params, const char* name) {
    const auto value = params.find(name);
    if (value == params.end() || !value->is_number_integer() || value->get<std::int64_t>() <= 0) {
        refuseParams(std::string(name) + " must be a whole number of milliseconds greater than zero");
    }
    return std::chrono::milliseconds(value->get<std::int64_t>());
}

/** `range` split into buckets of the required `bucket` milliseconds, at most the series limit. */
[[nodiscard]] storage::BucketedRangeQuery requireBuckets(const UtcRange& range, const Json& params) {
    const storage::BucketedRangeQuery query{range.from, range.to, requirePositiveMillis(params, "bucket")};
    if (const std::int64_t count = query.bucketCount(); count > detail::HISTORY_MAX_BUCKETS) {
        refuseParams("The range holds " + std::to_string(count) + " buckets; at most "
            + std::to_string(detail::HISTORY_MAX_BUCKETS) + " are allowed, so choose a larger bucket");
    }
    return query;
}

template<class T>
[[nodiscard]] Json encodeSummary(const std::optional<storage::MeasurementSummary<T>>& summary) {
    if (!summary) return nullptr;
    return {{"min", summary->minimum}, {"avg", summary->average}, {"max", summary->maximum}};
}

/** Expected ticks are the whole sampling intervals that fit between `start` and `end`. */
[[nodiscard]] std::int64_t expectedTicks(std::chrono::system_clock::time_point start,
    std::chrono::system_clock::time_point end, std::chrono::milliseconds sampleInterval) {
    return (end - start) / sampleInterval;
}

/** A bucket's times and the ticks one per `sampleInterval` would have given it. */
template<class Bucket>
[[nodiscard]] Json encodeBucketTimes(const Bucket& bucket, std::chrono::milliseconds sampleInterval) {
    return {{"startUtcMs", detail::millis(bucket.start)}, {"endUtcMs", detail::millis(bucket.end)},
        {"expectedTickCount", expectedTicks(bucket.start, bucket.end, sampleInterval)}};
}

[[nodiscard]] Json encodeBucket(const storage::SystemBucket& bucket, std::chrono::milliseconds sampleInterval) {
    Json encoded = encodeBucketTimes(bucket, sampleInterval);
    encoded["tickCount"] = bucket.tickCount;
    encoded["cpuUsagePercent"] = encodeSummary(bucket.cpuUsagePercent);
    encoded["memoryUsedBytes"] = encodeSummary(bucket.memoryUsedBytes);
    return encoded;
}

/** A process group's statistics; `lowestCoverage` is null without ticks and when coverage is unknown. */
void encodeGroupStatistics(Json& encoded, const storage::ProcessGroupStatistics& statistics) {
    encoded["tickCount"] = statistics.tickCount;
    encoded["cpuUsagePercent"] = encodeSummary(statistics.cpuUsagePercent);
    encoded["workingSetBytes"] = encodeSummary(statistics.workingSetBytes);
    encoded["privateBytes"] = encodeSummary(statistics.privateBytes);
    encoded["lowestCoverage"] = statistics.lowestCoverage
        ? Json{{"measuredProcessCount", statistics.lowestCoverage->measuredProcessCount},
              {"processCount", statistics.lowestCoverage->processCount}}
        : Json(nullptr);
}

/**
 * `cpuPercentSum` spread over the range's expected ticks; null for a group that was never measured
 * and when no tick was expected. A range can hold a tick more than expected, so it is not clamped.
 */
[[nodiscard]] Json encodePercentOfRange(const std::optional<double>& cpuPercentSum, std::int64_t expectedTickCount) {
    if (!cpuPercentSum || expectedTickCount == 0) return nullptr;
    return *cpuPercentSum / static_cast<double>(expectedTickCount);
}

[[nodiscard]] Json encodeGroupBucket(const storage::ProcessGroupBucket& bucket,
    std::chrono::milliseconds sampleInterval) {
    Json encoded = encodeBucketTimes(bucket, sampleInterval);
    encodeGroupStatistics(encoded, bucket.statistics);
    return encoded;
}

template<std::ranges::input_range Names>
[[nodiscard]] Json encodeNames(const Names& names) {
    Json encoded = Json::array();
    for (const std::wstring& name : names) encoded.push_back(text::toUtf8(name));
    return encoded;
}

[[nodiscard]] storage::ProcessGroupMetric requireMetric(const Json& params) {
    const auto value = params.find("metric");
    if (value != params.end() && *value == "Cpu") return storage::ProcessGroupMetric::Cpu;
    if (value != params.end() && *value == "CpuTime") return storage::ProcessGroupMetric::CpuTime;
    if (value != params.end() && *value == "Memory") return storage::ProcessGroupMetric::Memory;
    refuseParams("metric must be Cpu, CpuTime, or Memory");
}

/**
 * The canonical names of the required `groups`, from one to the series limit of names, each
 * group once: names that mean the same group, such as `cursor.exe` and `Cursor`, are one group.
 */
[[nodiscard]] std::vector<std::wstring> requireGroups(const Json& params) {
    const auto value = params.find("groups");
    if (value == params.end() || !value->is_array() || value->empty()
        || std::cmp_greater(value->size(), detail::HISTORY_MAX_SERIES_GROUPS)) {
        refuseParams("groups must be an array of 1 to " + std::to_string(detail::HISTORY_MAX_SERIES_GROUPS)
            + " process group names");
    }
    std::vector<std::wstring> groups;
    for (const std::string& name : optionalNames(params, "groups")) {
        std::wstring canonical = telemetry::canonicalProcessGroupName(text::fromUtf8(name));
        if (std::ranges::find(groups, canonical) == groups.end()) groups.push_back(std::move(canonical));
    }
    return groups;
}

}  // namespace

struct HistoryQueries::Impl {
    std::filesystem::path database;
    std::function<MonitoringState()> readState;
    std::chrono::milliseconds sampleInterval;
    detail::HistoryInputs inputs;
    std::function<EpisodesInProgress()> readEpisodesInProgress;

    [[nodiscard]] bool isPast(SteadyClock::time_point deadline) const { return inputs.steadyNow() >= deadline; }

    /**
     * Answer with what `read` makes of a reader and the fields that tell how the history in `[from, to)` is kept. A
     * timeout says whether some of it still waits to be summarized.
     */
    template<class Read>
    [[nodiscard]] Json answerWithDetail(std::chrono::system_clock::time_point from, std::chrono::system_clock::time_point to,
        SteadyClock::time_point deadline, const Read& read) const {
        const auto reader = open(deadline);
        // First: what is summarized while the query runs is at worst said to wait still.
        const std::vector<storage::HistorySpan> waiting = reader->readSpansBeingSummarized(from, to);
        try {
            Json result = read(*reader);
            result["beingSummarized"] = encodeSpans(waiting);
            return result;
        } catch (const storage::SQLiteError& error) {
            if (!waiting.empty() && (error.code() == SQLITE_INTERRUPT || isPast(deadline))) throwRefusal(timedOut(true));
            throw;
        }
    }

    /**
     * Open a fresh read-only connection on which opening, every lock wait, and every read give up
     * once the query's time limit passes. SQLite failures reach `answer`, which tells a timeout apart.
     */
    [[nodiscard]] std::unique_ptr<storage::SQLiteReader> open(SteadyClock::time_point deadline) const {
        try {
            return std::make_unique<storage::SQLiteReader>(database, [this, deadline] { return isPast(deadline); });
        } catch (const storage::SQLiteError&) {
            throw;
        } catch (const std::exception& error) {
            throwRefusal(unreadable(error));
        }
    }

    [[nodiscard]] Json anomalies(const Json& params, SteadyClock::time_point deadline) const {
        const auto page = parseAnomalyQuery(params, inputs.pageSize);
        std::vector<storage::StoredAnomaly> found = open(deadline)->readAnomalies(page.query);
        Json next = endPage(found, page.size, [](const storage::StoredAnomaly& anomaly) {
            return storage::PageCursor{anomaly.occurredUtcMilliseconds, anomaly.id};
        });
        Json list = Json::array();
        for (const storage::StoredAnomaly& anomaly : found) list.push_back(encodeAnomaly(anomaly));
        return {{"monitoringState", readState()}, {"anomalies", std::move(list)}, {"nextCursor", std::move(next)}};
    }

    [[nodiscard]] Json episodes(const Json& params, SteadyClock::time_point deadline) const {
        auto page = parseEpisodeQuery(params, inputs.pageSize);
        if (readEpisodesInProgress) {
            page.query.readLive = [this] {
                const EpisodesInProgress live = readEpisodesInProgress();
                return storage::LiveEpisodes{toStorage(live.saved), toStorage(live.beingSaved)};
            };
        }
        std::vector<storage::StoredEpisode> found = open(deadline)->readEpisodes(page.query);
        Json next = endPage(found, page.size, [](const storage::StoredEpisode& episode) { return episode.position; });
        Json list = Json::array();
        for (const storage::StoredEpisode& episode : found) list.push_back(encodeEpisode(episode));
        return {{"monitoringState", readState()}, {"episodes", std::move(list)}, {"nextCursor", std::move(next)}};
    }

    [[nodiscard]] Json gaps(const Json& params, SteadyClock::time_point deadline) const {
        const auto page = parseGapQuery(params, inputs.pageSize);
        const auto reader = open(deadline);
        std::vector<storage::StoredGap> found = reader->readGaps(page.query);
        Json next = endPage(found, page.size, [](const storage::StoredGap& gap) {
            return storage::PageCursor{detail::millis(gap.gap.start), gap.id};
        });
        Json list = Json::array();
        for (const storage::StoredGap& gap : found) list.push_back(encodeGap(gap.gap));
        const auto recordedSince = reader->gapsRecordedSince();
        return {{"monitoringState", readState()},
            {"recordedSince", recordedSince ? Json(detail::millis(*recordedSince)) : Json(nullptr)},
            {"gaps", std::move(list)}, {"nextCursor", std::move(next)}};
    }

    [[nodiscard]] Json systemSeries(const Json& params, SteadyClock::time_point deadline) const {
        const storage::BucketedRangeQuery query = requireBuckets(requireRange(params, {"bucket"}), params);
        return answerWithDetail(query.from, query.to, deadline, [&](const storage::SQLiteReader& reader) -> Json {
            const storage::SystemSeriesResult found = reader.readSystemSeries(query);
            Json buckets = Json::array();
            for (const storage::SystemBucket& bucket : found.buckets) buckets.push_back(encodeBucket(bucket, sampleInterval));
            return {{"monitoringState", readState()}, {"buckets", std::move(buckets)},
                {"detailDeleted", encodeSpans(found.detailDeleted)}};
        });
    }

    [[nodiscard]] Json processGroupSeries(const Json& params, SteadyClock::time_point deadline) const {
        const UtcRange range = requireRange(params, {"bucket", "groups"});
        const storage::BucketedRangeQuery query = requireBuckets(range, params);
        const std::vector<std::wstring> requested = requireGroups(params);
        return answerWithDetail(range.from, range.to, deadline, [&](const storage::SQLiteReader& reader) {
            const storage::ProcessGroupSeriesResult found = reader.readProcessGroupSeries(query, requested);
            Json groups = Json::array();
            for (const storage::ProcessGroupSeries& series : found.series) {
                Json buckets = Json::array();
                for (const storage::ProcessGroupBucket& bucket : series.buckets) {
                    buckets.push_back(encodeGroupBucket(bucket, sampleInterval));
                }
                groups.push_back({{"name", text::toUtf8(series.name)}, {"buckets", std::move(buckets)}});
            }
            Json result{{"monitoringState", readState()}, {"groups", std::move(groups)},
                {"detailDeleted", encodeSpans(found.detailDeleted)}};
            if (!found.unsavedGroups.empty()) {
                result["unsavedGroups"] = encodeNames(found.unsavedGroups);
                result["savedGroupNames"] = encodeNames(
                    found.savedGroups | std::views::take(detail::HISTORY_MAX_SAVED_GROUP_NAMES));
                result["savedGroupCount"] = found.savedGroups.size();
            }
            return result;
        });
    }

    [[nodiscard]] Json topProcessGroups(const Json& params, SteadyClock::time_point deadline) const {
        const UtcRange range = requireRange(params, {"metric", "limit"});
        const storage::ProcessGroupRankingQuery query{range.from, range.to, requireMetric(params),
            boundedLimit(params, detail::HISTORY_MAX_RANKED_GROUPS)};
        const std::int64_t expectedTickCount = expectedTicks(range.from, range.to, sampleInterval);
        return answerWithDetail(range.from, range.to, deadline, [&](const storage::SQLiteReader& reader) -> Json {
            const storage::ProcessGroupRanking found = reader.readTopProcessGroups(query);
            Json groups = Json::array();
            for (const storage::RankedProcessGroup& group : found.groups) {
                Json encoded{{"name", text::toUtf8(group.name)}};
                encodeGroupStatistics(encoded, group.statistics);
                if (query.metric == storage::ProcessGroupMetric::CpuTime) {
                    encoded["cpuPercentOfRange"] = encodePercentOfRange(group.cpuPercentSum, expectedTickCount);
                }
                groups.push_back(std::move(encoded));
            }
            return {{"monitoringState", readState()},
                {"expectedTickCount", expectedTickCount}, {"groups", std::move(groups)},
                {"detailDeleted", encodeSpans(found.detailDeleted)}};
        });
    }
};

HistoryQueries::HistoryQueries(std::filesystem::path database, std::function<MonitoringState()> readState,
    std::chrono::milliseconds sampleInterval, std::function<EpisodesInProgress()> readEpisodesInProgress)
    : HistoryQueries(std::move(database), std::move(readState), sampleInterval, detail::HistoryInputs{},
          std::move(readEpisodesInProgress)) {}

HistoryQueries::HistoryQueries(std::filesystem::path database, std::function<MonitoringState()> readState,
    std::chrono::milliseconds sampleInterval, detail::HistoryInputs inputs, std::function<EpisodesInProgress()> readEpisodesInProgress)
    : impl_(std::make_unique<Impl>(std::move(database), std::move(readState), sampleInterval, std::move(inputs),
          std::move(readEpisodesInProgress))) {
    if (!impl_->readState || !impl_->inputs.steadyNow || impl_->inputs.pageSize < 1
        || impl_->sampleInterval <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("History queries require a state reader, a clock, a page size, and a sample interval");
    }
}

HistoryQueries::~HistoryQueries() = default;

std::optional<MethodAnswer> HistoryQueries::answer(const std::string& method, const Json& params) const {
    using Query = Json (Impl::*)(const Json&, SteadyClock::time_point) const;
    static const std::map<std::string, Query, std::less<>> queries{
        {"anomalies", &Impl::anomalies}, {"episodes", &Impl::episodes},
        {"systemSeries", &Impl::systemSeries},
        {"processGroupSeries", &Impl::processGroupSeries}, {"topProcessGroups", &Impl::topProcessGroups},
        {"gaps", &Impl::gaps}};
    const auto query = queries.find(method);
    if (query == queries.end()) return std::nullopt;
    const SteadyClock::time_point deadline = impl_->inputs.steadyNow() + impl_->inputs.timeLimit;
    try {
        Json result = ((*impl_).*(query->second))(params, deadline);
        // A query that finished only after its limit is still refused, so the limit holds end to end.
        if (impl_->isPast(deadline)) return timedOut();
        return result;
    } catch (const Refusal& refusal) {
        return refusal.error;
    } catch (const storage::SQLiteError& error) {
        // A lock wait abandoned at the limit fails as busy, and a read in progress as interrupted.
        if (error.code() == SQLITE_INTERRUPT || impl_->isPast(deadline)) return timedOut();
        return unreadable(error);
    }
}

}  // namespace sentinel::monitoring
