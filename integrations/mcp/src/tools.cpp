#include "tools.h"

#include "utc_time.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <limits>

namespace sentinel::mcp::detail {
namespace {

using Json = nlohmann::json;

/** Read-only and closed-world: a client may run every tool in parallel without confirmation. */
[[nodiscard]] Json readOnlyAnnotations() { return {{"readOnlyHint", true}, {"openWorldHint", false}}; }

[[nodiscard]] Tool statusTool() {
    return {
        .definition = {
            {"name", "status"},
            {"title", "Sentinel status"},
            {"description",
                "Sentinel's current state on this Windows machine. Returns `nowUtc`, the current UTC time, to "
                "anchor relative ranges such as \"the last hour\"; monitoring health (`Operating`, "
                "`Recovering` or `Failed`) with each source's availability and recent failures; the latest "
                "saved tick, with system CPU and memory and the selected process groups; recent diagnostics; "
                "and anomaly episodes still in progress. Times are RFC 3339 UTC. A process group's CPU covers "
                "only its `measuredProcessCount` of `processCount` members. Call this first."},
            {"inputSchema", {{"type", "object"}, {"additionalProperties", false}}},
            {"annotations", readOnlyAnnotations()}},
        .ownerParams = [](const Json&) { return Json::object(); },
        .addAdapterFields = [](Json& result, std::chrono::system_clock::time_point now) {
            result["nowUtc"] = formatUtc(now);
        }};
}

/** The page size `anomalies` and `gaps` ask the owner for when the agent names none. */
constexpr int DEFAULT_PAGE_LIMIT = 50;

/** The most anomalies or gaps the owner returns in one page; it refuses a larger `limit`. */
constexpr int OWNER_MAX_PAGE_LIMIT = 200;

/** The most buckets the owner summarises a series range in; it refuses a range that needs more. */
constexpr int OWNER_MAX_BUCKETS = 1000;

/** The most process groups `processGroupSeries` names in one request; the owner refuses more. */
constexpr int OWNER_MAX_SERIES_GROUPS = 20;

/** The most process groups `topProcessGroups` ranks; the owner refuses a larger `limit`. */
constexpr int OWNER_MAX_RANKED_GROUPS = 100;

/** The anomaly types the owner records, and the only ones `types` may name. */
constexpr std::array<const char*, 3> ANOMALY_TYPES{"HighCpu", "HighMemory", "SamplingDelay"};

/** `names` as prose for a description, such as "`A`, `B` or `C`". */
template <std::size_t Count>
[[nodiscard]] std::string codeList(const std::array<const char*, Count>& names) {
    std::string list;
    for (std::size_t index = 0; index < Count; ++index) {
        if (index > 0) list += index + 1 == Count ? " or " : ", ";
        list += std::format("`{}`", names[index]);
    }
    return list;
}

/** How to ask `anomalies` or `gaps` for a smaller page. */
constexpr const char* PAGE_NARROWING_ADVICE =
    "Ask again with a smaller `limit` or a shorter time range, and follow `nextCursor` for the rest.";

/** How a process group is named in a request and answered. */
constexpr const char* GROUP_NAMING_RULES =
    "Group names match case-insensitively and accept known executable aliases, so `cursor.exe` finds Cursor "
    "and `vmmemWSL` finds WSL; other groups are named by their executable, such as `notepad.exe`. Results "
    "always use canonical group names.";

/**
 * `tool`, refusing before its own checks any argument its input schema does not name, as that
 * schema's `additionalProperties: false` says.
 */
[[nodiscard]] Tool refusingUnknownArguments(Tool tool) {
    tool.ownerParams = [name = tool.name(),
                           properties = tool.definition.at("inputSchema").value("properties", Json::object()),
                           ownerParams = std::move(tool.ownerParams)](const Json& arguments) {
        for (const auto& [argument, value] : arguments.items()) {
            if (!properties.contains(argument)) throw InvalidArguments(name + " has no argument `" + argument + "`");
        }
        return ownerParams(arguments);
    };
    return tool;
}

/** The required argument `name`. */
[[nodiscard]] const Json& requireArgument(const Json& arguments, const std::string& name) {
    const auto value = arguments.find(name);
    if (value == arguments.end()) throw InvalidArguments("`" + name + "` is required");
    return *value;
}

/** The required RFC 3339 time `name`, as the owner's UTC milliseconds. */
[[nodiscard]] std::int64_t requireTime(const Json& arguments, const std::string& name) {
    const Json& value = requireArgument(arguments, name);
    if (!value.is_string()) throw InvalidArguments("`" + name + "` must be an RFC 3339 timestamp string");
    const std::string& text = value.get_ref<const std::string&>();
    try {
        return parseRfc3339(text).time_since_epoch().count();
    } catch (const InvalidTime& error) {
        throw InvalidArguments("`" + name + "` " + Json(text).dump() + " " + error.what());
    }
}

/** Copy the optional array of strings `name`, when given, into the owner's `params`. */
void copyStrings(const Json& arguments, const std::string& name, Json& params) {
    const auto value = arguments.find(name);
    if (value == arguments.end()) return;
    const bool isStrings = value->is_array() &&
        std::all_of(value->begin(), value->end(), [](const Json& item) { return item.is_string(); });
    if (!isStrings) throw InvalidArguments("`" + name + "` must be an array of strings");
    params[name] = *value;
}

/** `limit`, refused unless it is a whole number; the owner checks its range. */
[[nodiscard]] const Json& wholeNumberLimit(const Json& limit) {
    if (!limit.is_number_integer()) throw InvalidArguments("`limit` must be a whole number");
    return limit;
}

/**
 * Copy the paging arguments into the owner's `params`: `cursor` unchanged, and `limit`, which is
 * DEFAULT_PAGE_LIMIT when absent. The owner checks the limit's range and the cursor's meaning.
 */
void copyPaging(const Json& arguments, Json& params) {
    if (const auto cursor = arguments.find("cursor"); cursor != arguments.end()) {
        if (!cursor->is_string()) throw InvalidArguments("`cursor` must be a `nextCursor` string");
        params["cursor"] = *cursor;
    }
    params["limit"] = DEFAULT_PAGE_LIMIT;
    if (const auto limit = arguments.find("limit"); limit != arguments.end()) {
        params["limit"] = wholeNumberLimit(*limit);
    }
}

/** The owner's `from` and `to` for the RFC 3339 range in `arguments`. */
[[nodiscard]] Json rangeParams(const Json& arguments) {
    return {{"from", requireTime(arguments, "from")}, {"to", requireTime(arguments, "to")}};
}

[[nodiscard]] Json timeProperty(const std::string& role) {
    return {{"type", "string"}, {"format", "date-time"},
        {"description", role + ": an RFC 3339 timestamp with an offset, such as 2026-12-09T10:00:00Z or "
            "2026-12-09T02:00:00-08:00."}};
}

[[nodiscard]] Json cursorProperty() {
    return {{"type", "string"}, {"description", "The `nextCursor` of the previous page; omit it for the first page."}};
}

[[nodiscard]] Json limitProperty(const std::string& items) {
    return {{"type", "integer"}, {"minimum", 1}, {"maximum", OWNER_MAX_PAGE_LIMIT}, {"default", DEFAULT_PAGE_LIMIT},
        {"description", std::format("The most {} in this page, from 1 to {}; {} when omitted.", items,
            OWNER_MAX_PAGE_LIMIT, DEFAULT_PAGE_LIMIT)}};
}

[[nodiscard]] Tool anomaliesTool() {
    return {
        .definition = {
            {"name", "anomalies"},
            {"title", "Sentinel anomalies"},
            {"description",
                "Anomalies Sentinel recorded on this Windows machine whose occurrence time lies in the "
                "half-open range [`from`, `to`). Times in and out are RFC 3339; results are UTC. Each anomaly "
                "has `type` (" + codeList(ANOMALY_TYPES) + "), `state` (`Started` or `Stopped` for "
                "the start and end of a high CPU or memory episode, `Occurred` for a one-off sampling delay), "
                "`value`, `occurredUtc`, `observedUtc`, and the process groups captured at the time in "
                "`processContext`. `processContext` is null when process collection failed on that pass, which "
                "says nothing about which processes ran. `types` keeps only those types. `groups` keeps "
                "anomalies that captured any of the named process groups. " + GROUP_NAMING_RULES + " Anomalies "
                "come in occurrence order, at most `limit` per page; while `nextCursor` is not null, call again "
                "with it as `cursor` and the same other arguments for the next page."},
            {"inputSchema", {{"type", "object"},
                {"properties", {
                    {"from", timeProperty("Start of the range, inclusive")},
                    {"to", timeProperty("End of the range, exclusive")},
                    {"types", {{"type", "array"},
                        {"items", {{"type", "string"}, {"enum", ANOMALY_TYPES}}},
                        {"description", "Only anomalies of these types; every type when omitted."}}},
                    {"groups", {{"type", "array"}, {"items", {{"type", "string"}}},
                        {"description", "Only anomalies that captured any of these process groups, by name or "
                            "executable alias; every anomaly when omitted."}}},
                    {"cursor", cursorProperty()},
                    {"limit", limitProperty("anomalies")}}},
                {"required", {"from", "to"}},
                {"additionalProperties", false}}},
            {"annotations", readOnlyAnnotations()}},
        .ownerParams = [](const Json& arguments) {
            Json params = rangeParams(arguments);
            copyStrings(arguments, "types", params);
            copyStrings(arguments, "groups", params);
            copyPaging(arguments, params);
            return params;
        },
        .narrowingAdvice = PAGE_NARROWING_ADVICE};
}

[[nodiscard]] Tool gapsTool() {
    return {
        .definition = {
            {"name", "gaps"},
            {"title", "Sentinel monitoring gaps"},
            {"description",
                "Monitoring gaps: intervals in which Sentinel saved no ticks on this Windows machine, with their "
                "cause, so missing ticks are explained rather than read as an idle machine. A gap is listed when "
                "any part of it lies in the half-open range [`from`, `to`), including one that started earlier. "
                "Times in and out are RFC 3339; results are UTC. Each gap has `startUtc`, `endUtc` and `cause`: "
                "`Recovery` (Sentinel was recovering from a failure to save), `Suspension` (the machine was "
                "asleep or hibernating; this is never lag), `OwnerStopped` (Sentinel was stopped cleanly, "
                "as at a sign-out, restart or shutdown while it ran in the background) or `OwnerInterrupted` "
                "(Sentinel ended without stopping cleanly: a crash, a power loss or being ended by force, or a "
                "sign-out, restart or shutdown while it ran in a terminal or before a background one had "
                "stopped). `recordedSince` is when gap recording began: missing ticks before it are unexplained, "
                "not evidence of an idle machine; it is null when gaps have never been recorded. Gaps come in "
                "start order, at most `limit` per page; while `nextCursor` is not null, call again with it as "
                "`cursor` and the same other arguments for the next page."},
            {"inputSchema", {{"type", "object"},
                {"properties", {
                    {"from", timeProperty("Start of the range, inclusive")},
                    {"to", timeProperty("End of the range, exclusive")},
                    {"cursor", cursorProperty()},
                    {"limit", limitProperty("gaps")}}},
                {"required", {"from", "to"}},
                {"additionalProperties", false}}},
            {"annotations", readOnlyAnnotations()}},
        .ownerParams = [](const Json& arguments) {
            Json params = rangeParams(arguments);
            copyPaging(arguments, params);
            return params;
        },
        // The owner's one time without the `…UtcMs` suffix, which the generic conversion leaves alone.
        .addAdapterFields = [](Json& result, std::chrono::system_clock::time_point) {
            const auto recordedSince = result.find("recordedSince");
            if (recordedSince != result.end() && recordedSince->is_number_integer()) {
                *recordedSince = convertUtcTime("recordedSince", *recordedSince);
            }
        },
        .narrowingAdvice = PAGE_NARROWING_ADVICE};
}

/** The largest `bucketSeconds` whose milliseconds the owner's whole-millisecond clock can hold. */
constexpr std::uint64_t MAX_BUCKET_SECONDS = std::numeric_limits<std::int64_t>::max() / 1000;

/** The process group metrics `topProcessGroups` ranks by. */
constexpr std::array<const char*, 3> RANKING_METRICS{"Cpu", "CpuTime", "Memory"};

/**
 * The required `bucketSeconds`, a whole number of seconds greater than zero, as the owner's
 * `bucket` milliseconds.
 */
[[nodiscard]] std::int64_t requireBucketMillis(const Json& arguments) {
    const Json& value = requireArgument(arguments, "bucketSeconds");
    const bool isPositive = value.is_number_unsigned() ? value.get<std::uint64_t>() > 0
        : value.is_number_integer() && value.get<std::int64_t>() > 0;
    if (!isPositive) throw InvalidArguments("`bucketSeconds` must be a whole number of seconds greater than zero");
    if (value.get<std::uint64_t>() > MAX_BUCKET_SECONDS) {
        throw InvalidArguments(std::format("`bucketSeconds` must be at most {}", MAX_BUCKET_SECONDS));
    }
    return value.get<std::int64_t>() * 1000;
}

/** Copy the required array of strings `name` into the owner's `params`. */
void copyRequiredStrings(const Json& arguments, const std::string& name, Json& params) {
    static_cast<void>(requireArgument(arguments, name));
    copyStrings(arguments, name, params);
}

/** The owner's `from`, `to` and `bucket` for a series over the arguments' RFC 3339 range. */
[[nodiscard]] Json seriesParams(const Json& arguments) {
    Json params = rangeParams(arguments);
    params["bucket"] = requireBucketMillis(arguments);
    return params;
}

/** How many buckets a series range may hold. */
[[nodiscard]] std::string bucketCountRule() {
    return std::format("A range holds at most {} buckets.", OWNER_MAX_BUCKETS);
}

[[nodiscard]] Json bucketSecondsProperty() {
    return {{"type", "integer"}, {"minimum", 1},
        {"description", "Bucket length in whole seconds, such as 60 for minutes or 3600 for hours. " +
            bucketCountRule()}};
}

[[nodiscard]] Json seriesGroupsProperty() {
    return {{"type", "array"}, {"items", {{"type", "string"}}}, {"minItems", 1}, {"maxItems", OWNER_MAX_SERIES_GROUPS},
        {"description", std::format("1 to {} process group names or executable aliases, such as `Cursor`, "
            "`cursor.exe`, `vmmemWSL` or `notepad.exe`.", OWNER_MAX_SERIES_GROUPS)}};
}

/** What a process group's statistics cover. */
constexpr const char* GROUP_STATISTICS_RULES =
    "Each tick saves only the process groups its sampling pass selected (the busiest by CPU and by memory, "
    "plus any the owner is configured to always keep), so a group's statistics cover only the ticks that "
    "saved it: `tickCount` counts them. `cpuUsagePercent` is `{min, avg, max}` over the ticks on which at "
    "least one member was measured and covers only the measured members; `workingSetBytes` and "
    "`privateBytes` cover every tick that saved the group. `lowestCoverage` is "
    "`{measuredProcessCount, processCount}` of the tick with the smallest measured share of members, such "
    "as 11 of 14, or null when that is unknown.";

/** Which CPU ranking answers which question, and what each one's numbers can support. */
constexpr const char* CPU_RANKING_RULES =
    "Use `CpuTime` for what used the most CPU over the range, and `Cpu` for what was heaviest while it was "
    "active. With `CpuTime`, each group also has `cpuPercentOfRange`, its CPU sum divided by "
    "`expectedTickCount`: its average share of the whole machine's CPU over the range. It is a lower bound: "
    "ticks that did not save the group, members that were not measured, and time Sentinel saved nothing (check "
    "`gaps`) add nothing to it. It is not clamped, though: a range can hold slightly more ticks than expected, "
    "so it can slightly exceed the real share, even 100. It is null for a group never measured, and for every "
    "group when `expectedTickCount` is 0. Check `tickCount` and `lowestCoverage` before quoting a `Cpu` rank.";

/** How a series' buckets are laid out. */
constexpr const char* SERIES_BUCKET_RULES =
    "Buckets start at `from` and step by `bucketSeconds`; the last ends at `to` and may be shorter. Every "
    "bucket in the range is listed in time order with `startUtc` and `endUtc`.";

/** What a series' empty buckets and tick counts mean. */
constexpr const char* SERIES_EVIDENCE_RULES =
    "A bucket with `tickCount` 0 is listed with null statistics: values are never interpolated, so null is "
    "missing evidence, not zero. Compare `tickCount` with `expectedTickCount`, the ticks one per sampling "
    "interval would give: fewer means Sentinel saved only part of the bucket (check `gaps`); a bucket can "
    "hold one tick more.";

/** What the fields that tell how history is kept mean. */
constexpr const char* KEPT_HISTORY_RULES =
    "`detailDeleted` lists times whose single ticks were deleted to save space, not time Sentinel saved nothing. "
    "Statistics of each 5 minutes stay longer, and count only where a bucket holds all of them: use `bucketSeconds` 300 or a "
    "multiple, and a `from` on a multiple of 5 minutes. `beingSummarized` lists older times still being prepared for "
    "fast answers; a long range over them is right, but may time out.";

[[nodiscard]] Tool systemSeriesTool() {
    return {
        .definition = {
            {"name", "systemSeries"},
            {"title", "Sentinel system CPU and memory series"},
            {"description", std::string(
                "System CPU and memory on this Windows machine over the half-open range [`from`, `to`), "
                "summarised in buckets of `bucketSeconds` seconds. Times in and out are RFC 3339; results are "
                "UTC. ") + SERIES_BUCKET_RULES + " Each bucket has `tickCount`, `expectedTickCount`, and "
                "`cpuUsagePercent` and `memoryUsedBytes` as `{min, avg, max}` over its ticks with a system "
                "sample. " + SERIES_EVIDENCE_RULES + " " + KEPT_HISTORY_RULES + " " + bucketCountRule()},
            {"inputSchema", {{"type", "object"},
                {"properties", {
                    {"from", timeProperty("Start of the range, inclusive")},
                    {"to", timeProperty("End of the range, exclusive")},
                    {"bucketSeconds", bucketSecondsProperty()}}},
                {"required", {"from", "to", "bucketSeconds"}},
                {"additionalProperties", false}}},
            {"annotations", readOnlyAnnotations()}},
        .ownerParams = [](const Json& arguments) { return seriesParams(arguments); },
        .narrowingAdvice = "Ask again with larger buckets (a larger `bucketSeconds`) or a smaller time range."};
}

[[nodiscard]] Tool processGroupSeriesTool() {
    return {
        .definition = {
            {"name", "processGroupSeries"},
            {"title", "Sentinel process group series"},
            {"description", std::string(
                "Named process groups on this Windows machine over the half-open range [`from`, `to`), "
                "summarised in buckets of `bucketSeconds` seconds, one `{name, buckets}` per group in request "
                "order. Times in and out are RFC 3339; results are UTC. ") + SERIES_BUCKET_RULES + " " +
                GROUP_STATISTICS_RULES + " " + SERIES_EVIDENCE_RULES + " " + GROUP_NAMING_RULES + " Names that "
                "mean one group answer it once. For a group, `tickCount` 0 can mean a wrong name, a group not busy "
                "enough to be saved, or time Sentinel saved nothing (check `gaps`); it never shows that the group "
                "was quiet. When the range saved no tick of a requested group, the result also has "
                "`unsavedGroups`, naming those groups; `savedGroupNames`, the groups the range did save, at most "
                "100, those saved on the most ticks first; and `savedGroupCount`, how many it saved in all. Then "
                "look for the name you meant in `savedGroupNames`, or widen the range. " + KEPT_HISTORY_RULES + " " + bucketCountRule()},
            {"inputSchema", {{"type", "object"},
                {"properties", {
                    {"from", timeProperty("Start of the range, inclusive")},
                    {"to", timeProperty("End of the range, exclusive")},
                    {"bucketSeconds", bucketSecondsProperty()},
                    {"groups", seriesGroupsProperty()}}},
                {"required", {"from", "to", "bucketSeconds", "groups"}},
                {"additionalProperties", false}}},
            {"annotations", readOnlyAnnotations()}},
        .ownerParams = [](const Json& arguments) {
            Json params = seriesParams(arguments);
            copyRequiredStrings(arguments, "groups", params);
            return params;
        },
        .narrowingAdvice =
            "Ask again with larger buckets (a larger `bucketSeconds`), a smaller time range, or fewer `groups`."};
}

[[nodiscard]] Tool topProcessGroupsTool() {
    return {
        .definition = {
            {"name", "topProcessGroups"},
            {"title", "Sentinel top process groups"},
            {"description", std::string(
                "Ranks the process groups Sentinel saved on this Windows machine in the half-open range "
                "[`from`, `to`) by `metric`: `Cpu` by average CPU over the ticks on which a member was "
                "measured, `CpuTime` by the sum of the group's CPU percentages over those ticks, `Memory` by "
                "average working set. Times in are RFC 3339. Returns at most `limit` "
                "groups, highest first, ties by name, and `expectedTickCount` for the whole range, the ticks "
                "one per sampling interval would give. Each group has `name` and the statistics of one "
                "`processGroupSeries` bucket covering the whole range. ") + CPU_RANKING_RULES + " " +
                GROUP_STATISTICS_RULES + " A group "
                "with no ticks in the range has null statistics, as does any statistic without the ticks to "
                "support it; values are never interpolated, and a group never measured ranks last by `Cpu` "
                "and `CpuTime`. By `Cpu` or `Memory`, compare `tickCount` with `expectedTickCount`: a group saved on "
                "few ticks averages only those ticks, so it can rank high from a brief burst. " + GROUP_NAMING_RULES +
                " `detailDeleted` lists times whose single ticks were deleted to save space, not time Sentinel saved "
                "nothing. Statistics of each 5 minutes stay longer, and count unless the range cuts through them. "
                "`beingSummarized` lists older times still being prepared for fast answers; a long range over them is "
                "right, but may time out."},
            {"inputSchema", {{"type", "object"},
                {"properties", {
                    {"from", timeProperty("Start of the range, inclusive")},
                    {"to", timeProperty("End of the range, exclusive")},
                    {"metric", {{"type", "string"}, {"enum", RANKING_METRICS},
                        {"description", "`Cpu` ranks by average CPU while measured, `CpuTime` by total CPU over the "
                            "range, `Memory` by average working set."}}},
                    {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", OWNER_MAX_RANKED_GROUPS},
                        {"description", std::format("The most groups to return, from 1 to {}.",
                            OWNER_MAX_RANKED_GROUPS)}}}}},
                {"required", {"from", "to", "metric", "limit"}},
                {"additionalProperties", false}}},
            {"annotations", readOnlyAnnotations()}},
        .ownerParams = [](const Json& arguments) {
            Json params = rangeParams(arguments);
            const Json& metric = requireArgument(arguments, "metric");
            // The owner judges whether the string names a metric it ranks by.
            if (!metric.is_string()) throw InvalidArguments("`metric` must be a string");
            params["metric"] = metric;
            params["limit"] = wholeNumberLimit(requireArgument(arguments, "limit"));
            return params;
        },
        .narrowingAdvice = "Ask again with a smaller `limit`."};
}

}  // namespace

const std::vector<Tool>& tools() {
    static const std::vector<Tool> all{refusingUnknownArguments(statusTool()),
        refusingUnknownArguments(anomaliesTool()), refusingUnknownArguments(gapsTool()),
        refusingUnknownArguments(systemSeriesTool()), refusingUnknownArguments(processGroupSeriesTool()),
        refusingUnknownArguments(topProcessGroupsTool())};
    return all;
}

}  // namespace sentinel::mcp::detail
