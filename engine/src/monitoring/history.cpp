#include "sentinel/monitoring/history.h"

#include "runtime_inputs.h"
#include "wire_values.h"
#include "sentinel/storage/sqlite_store.h"
#include "sentinel/telemetry/process_aggregator.h"

#include <sqlite3.h>

#include <charconv>
#include <set>

namespace sentinel::monitoring {
namespace {

using Json = nlohmann::json;
using SteadyClock = std::chrono::steady_clock;

/** A refusal is returned, never thrown past `answer`. */
struct Refusal {
    ProtocolError error;
};

[[noreturn]] void throwRefusal(ProtocolError error) { throw Refusal{std::move(error)}; }

[[noreturn]] void refuseParams(const std::string& message) {
    throwRefusal({ErrorKind::InvalidParams, {}, message, std::nullopt});
}

[[nodiscard]] ProtocolError unreadable(const std::exception& error) {
    return {ErrorKind::Unavailable, {}, std::string("History cannot be read: ") + error.what(), ErrorReason::Unreadable};
}

[[nodiscard]] ProtocolError timedOut() {
    return {ErrorKind::Unavailable, {}, "The history query exceeded its time limit", ErrorReason::Timeout};
}

/** Accept only the named parameters, so a misspelt one is refused rather than ignored. */
void requireKnownParams(const Json& params, const std::set<std::string>& known) {
    for (const auto& [name, value] : params.items()) {
        if (!known.contains(name)) refuseParams("Unknown parameter: " + name);
    }
}

[[nodiscard]] std::chrono::system_clock::time_point requireUtc(const Json& params, const char* name) {
    const auto value = params.find(name);
    if (value == params.end() || !value->is_number_integer()) {
        refuseParams(std::string(name) + " must be a UTC time in integer milliseconds");
    }
    return std::chrono::system_clock::time_point{std::chrono::milliseconds(value->get<std::int64_t>())};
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
        if (name == "HighCpu") types.push_back(detection::EventType::HighCpu);
        else if (name == "HighMemory") types.push_back(detection::EventType::HighMemory);
        else if (name == "SamplingDelay") types.push_back(detection::EventType::SamplingDelay);
        else refuseParams("Unknown anomaly type: " + name);
    }
    return types;
}

/**
 * The saved group names a requested name can mean: itself, the group a known executable alias
 * belongs to (`cursor.exe` is Cursor), and the group of that name as an executable (`notepad`
 * is `notepad.exe`). Saved names are matched case-insensitively.
 */
[[nodiscard]] std::vector<std::wstring> parseGroups(const Json& params) {
    std::vector<std::wstring> groups;
    for (const std::string& name : optionalNames(params, "groups")) {
        const std::wstring requested = text::fromUtf8(name);
        groups.push_back(requested);
        groups.push_back(telemetry::processGroupName(requested));
        groups.push_back(telemetry::processGroupName(requested + L".exe"));
    }
    return groups;
}

/** The cursor is opaque to clients: the occurrence time and id of the last anomaly sent. */
[[nodiscard]] std::string encodeCursor(const storage::AnomalyCursor& cursor) {
    return std::to_string(cursor.occurredUtcMilliseconds) + "." + std::to_string(cursor.id);
}

[[nodiscard]] std::optional<storage::AnomalyCursor> parseCursor(const Json& params) {
    const auto value = params.find("cursor");
    if (value == params.end() || value->is_null()) return std::nullopt;
    const auto invalid = [] { refuseParams("cursor must be a nextCursor from an earlier anomalies page"); };
    if (!value->is_string()) invalid();
    const std::string& text = value->get_ref<const std::string&>();
    const std::size_t dot = text.find('.', 1);
    if (dot == std::string::npos) invalid();
    storage::AnomalyCursor cursor;
    const char* end = text.data() + text.size();
    const auto occurred = std::from_chars(text.data(), text.data() + dot, cursor.occurredUtcMilliseconds);
    const auto id = std::from_chars(text.data() + dot + 1, end, cursor.id);
    if (occurred.ec != std::errc{} || occurred.ptr != text.data() + dot || id.ec != std::errc{} || id.ptr != end) {
        invalid();
    }
    return cursor;
}

[[nodiscard]] Json encodeAnomaly(const storage::StoredAnomaly& anomaly) {
    Json context = nullptr;
    if (anomaly.processContext) {
        Json groups = Json::array();
        for (const telemetry::ProcessGroup& group : anomaly.processContext->groups) {
            groups.push_back(detail::encodeProcessGroup(group));
        }
        context = {{"sampledUtcMs", std::chrono::duration_cast<std::chrono::milliseconds>(
            anomaly.processContext->sampledAt.utc.time_since_epoch()).count()}, {"groups", std::move(groups)}};
    }
    return {{"type", anomaly.type}, {"state", anomaly.state}, {"value", anomaly.value},
        {"occurredUtcMs", anomaly.occurredUtcMilliseconds}, {"observedUtcMs", anomaly.observedUtcMilliseconds},
        {"processContext", std::move(context)}};
}

}  // namespace

struct HistoryQueries::Impl {
    std::filesystem::path database;
    std::function<MonitoringState()> readState;
    detail::HistoryInputs inputs;

    [[nodiscard]] bool isPast(SteadyClock::time_point deadline) const { return inputs.steadyNow() >= deadline; }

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
        requireKnownParams(params, {"from", "to", "types", "groups", "cursor"});
        storage::AnomalyQuery query;
        query.from = requireUtc(params, "from");
        query.to = requireUtc(params, "to");
        if (query.to < query.from) refuseParams("to must not be earlier than from");
        query.types = parseTypes(params);
        query.groups = parseGroups(params);
        query.after = parseCursor(params);
        // One more than a page shows whether another page follows.
        query.limit = inputs.pageSize + 1;
        const auto reader = open(deadline);
        std::vector<storage::StoredAnomaly> found = reader->readAnomalies(query);
        Json next = nullptr;
        if (static_cast<std::int64_t>(found.size()) > inputs.pageSize) {
            found.resize(static_cast<std::size_t>(inputs.pageSize));
            next = encodeCursor({found.back().occurredUtcMilliseconds, found.back().id});
        }
        Json list = Json::array();
        for (const storage::StoredAnomaly& anomaly : found) list.push_back(encodeAnomaly(anomaly));
        return {{"monitoringState", readState()}, {"anomalies", std::move(list)}, {"nextCursor", std::move(next)}};
    }
};

HistoryQueries::HistoryQueries(std::filesystem::path database, std::function<MonitoringState()> readState)
    : HistoryQueries(std::move(database), std::move(readState), detail::HistoryInputs{}) {}

HistoryQueries::HistoryQueries(std::filesystem::path database, std::function<MonitoringState()> readState,
    detail::HistoryInputs inputs)
    : impl_(std::make_unique<Impl>(std::move(database), std::move(readState), std::move(inputs))) {
    if (!impl_->readState || !impl_->inputs.steadyNow || impl_->inputs.pageSize < 1) {
        throw std::invalid_argument("History queries require a state reader, a clock, and a page size");
    }
}

HistoryQueries::~HistoryQueries() = default;

std::optional<MethodAnswer> HistoryQueries::answer(const std::string& method, const Json& params) const {
    if (method != "anomalies") return std::nullopt;
    const SteadyClock::time_point deadline = impl_->inputs.steadyNow() + impl_->inputs.timeLimit;
    try {
        Json result = impl_->anomalies(params, deadline);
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
