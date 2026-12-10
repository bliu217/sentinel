#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <stdexcept>
#include <string>

namespace sentinel::mcp::detail {

/** A `…UtcMs` value outside the years 0000 to 9999, which RFC 3339 cannot write. */
class TimeOutOfRange : public std::out_of_range {
public:
    using std::out_of_range::out_of_range;
};

/** An RFC 3339 UTC time with millisecond precision, such as `2026-12-09T10:15:30.250Z`. */
[[nodiscard]] std::string formatUtc(std::chrono::system_clock::time_point time);

/**
 * Replace every `…UtcMs` field, at any depth, with an RFC 3339 `…Utc` field; null stays null.
 * Throws `TimeOutOfRange`, naming the field and its value, for a time outside the years 0000 to
 * 9999, signed or unsigned, rather than wrapping it.
 */
[[nodiscard]] nlohmann::json convertUtcTimes(const nlohmann::json& value);

}  // namespace sentinel::mcp::detail
