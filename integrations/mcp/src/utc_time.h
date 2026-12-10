#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <stdexcept>
#include <string>
#include <string_view>

namespace sentinel::mcp::detail {

/** An owner time in epoch milliseconds outside the years 0000 to 9999, which RFC 3339 cannot write. */
class TimeOutOfRange : public std::out_of_range {
public:
    using std::out_of_range::out_of_range;
};

/** Text that is not an RFC 3339 timestamp with an offset; the message says what is wrong. */
class InvalidTime : public std::invalid_argument {
public:
    using std::invalid_argument::invalid_argument;
};

/**
 * The time an RFC 3339 timestamp names, such as `2026-12-09T10:15:30Z` or
 * `2026-12-09T02:15:30.5-08:00`, rounded up to a whole millisecond so a half-open range of whole
 * milliseconds keeps its meaning. The offset is required: a time without one is ambiguous. Throws
 * `InvalidTime` for text that does not parse, names no offset, or names no real date and time.
 */
[[nodiscard]] std::chrono::sys_time<std::chrono::milliseconds> parseRfc3339(std::string_view text);

/** An RFC 3339 UTC time with millisecond precision, such as `2026-12-09T10:15:30.250Z`. */
[[nodiscard]] std::string formatUtc(std::chrono::system_clock::time_point time);

/**
 * The owner's field `key`, a UTC time in epoch milliseconds, as RFC 3339 UTC text; null stays
 * null. Throws `TimeOutOfRange`, naming `key` and its value, as `convertUtcTimes` does.
 */
[[nodiscard]] nlohmann::json convertUtcTime(const std::string& key, const nlohmann::json& value);

/**
 * Replace every `…UtcMs` field, at any depth, with an RFC 3339 `…Utc` field; null stays null.
 * Throws `TimeOutOfRange`, naming the field and its value, for a time outside the years 0000 to
 * 9999, signed or unsigned, rather than wrapping it.
 */
[[nodiscard]] nlohmann::json convertUtcTimes(const nlohmann::json& value);

}  // namespace sentinel::mcp::detail
