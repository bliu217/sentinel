#include "utc_time.h"

#include <cstdint>
#include <format>
#include <string_view>

namespace sentinel::mcp::detail {
namespace {

using Json = nlohmann::json;

constexpr std::string_view MILLISECONDS_SUFFIX = "Ms";

/** 0000-01-01T00:00:00.000Z and 9999-12-31T23:59:59.999Z: the times RFC 3339 can write. */
constexpr std::int64_t EARLIEST_UTC_MS = -62'167'219'200'000;
constexpr std::int64_t LATEST_UTC_MS = 253'402'300'799'999;

/** Whether `key` names a UTC time in epoch milliseconds: `utcMs`, or a name ending in `UtcMs`. */
[[nodiscard]] bool isUtcMilliseconds(const std::string& key) {
    return key == "utcMs" || (key.size() > 5 && key.ends_with("UtcMs"));
}

/** The time `value` milliseconds after the epoch; throws `TimeOutOfRange` if RFC 3339 cannot write it. */
[[nodiscard]] std::chrono::system_clock::time_point utcTime(const std::string& key, const Json& value) {
    // An unsigned value is compared as unsigned, so one past INT64_MAX is never read as negative.
    const bool isInRange = value.is_number_unsigned() ?
        value.get<std::uint64_t>() <= static_cast<std::uint64_t>(LATEST_UTC_MS) :
        value.get<std::int64_t>() >= EARLIEST_UTC_MS && value.get<std::int64_t>() <= LATEST_UTC_MS;
    if (!isInRange) {
        throw TimeOutOfRange("`" + key + "` is " + value.dump() + ", outside the years 0000 to 9999");
    }
    return std::chrono::system_clock::time_point{std::chrono::milliseconds(value.get<std::int64_t>())};
}

}  // namespace

std::string formatUtc(std::chrono::system_clock::time_point time) {
    return std::format("{:%FT%T}Z", std::chrono::floor<std::chrono::milliseconds>(time));
}

Json convertUtcTimes(const Json& value) {
    if (value.is_array()) {
        Json converted = Json::array();
        for (const Json& item : value) converted.push_back(convertUtcTimes(item));
        return converted;
    }
    if (!value.is_object()) return value;
    Json converted = Json::object();
    for (const auto& [key, item] : value.items()) {
        if (isUtcMilliseconds(key) && (item.is_number_integer() || item.is_null())) {
            converted[key.substr(0, key.size() - MILLISECONDS_SUFFIX.size())] =
                item.is_null() ? Json(nullptr) : Json(formatUtc(utcTime(key, item)));
        } else {
            converted[key] = convertUtcTimes(item);
        }
    }
    return converted;
}

}  // namespace sentinel::mcp::detail
