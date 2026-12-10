#include "tools.h"

#include "utc_time.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>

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

/** The required RFC 3339 time `name`, as the owner's UTC milliseconds. */
[[nodiscard]] std::int64_t requireTime(const Json& arguments, const std::string& name) {
    const auto value = arguments.find(name);
    if (value == arguments.end()) throw InvalidArguments("`" + name + "` is required");
    if (!value->is_string()) throw InvalidArguments("`" + name + "` must be an RFC 3339 timestamp string");
    const std::string& text = value->get_ref<const std::string&>();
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
        if (!limit->is_number_integer()) throw InvalidArguments("`limit` must be a whole number");
        params["limit"] = *limit;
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
                "anomalies that captured any of the named process groups: names match case-insensitively and "
                "accept known executable aliases, so `cursor.exe` finds Cursor and `vmmemWSL` finds WSL; other "
                "groups are named by their executable, such as `notepad.exe`. Results always use canonical "
                "group names. Anomalies come in occurrence order, at most `limit` per page; while `nextCursor` "
                "is not null, call again with it as `cursor` and the same other arguments for the next page."},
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
                "asleep or hibernating; this is never lag), `OwnerStopped` (Sentinel was stopped cleanly) or "
                "`OwnerInterrupted` (Sentinel ended without stopping, as at logoff, shutdown, a crash or power "
                "loss). `recordedSince` is when gap recording began: missing ticks before it are unexplained, "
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

}  // namespace

const std::vector<Tool>& tools() {
    static const std::vector<Tool> all{refusingUnknownArguments(statusTool()),
        refusingUnknownArguments(anomaliesTool()), refusingUnknownArguments(gapsTool())};
    return all;
}

}  // namespace sentinel::mcp::detail
