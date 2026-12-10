#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <string>

namespace sentinel::mcp::detail {

/** An RFC 3339 UTC time with millisecond precision, such as `2026-12-09T10:15:30.250Z`. */
[[nodiscard]] std::string formatUtc(std::chrono::system_clock::time_point time);

/** Replace every `…UtcMs` field, at any depth, with an RFC 3339 `…Utc` field; null stays null. */
[[nodiscard]] nlohmann::json convertUtcTimes(const nlohmann::json& value);

}  // namespace sentinel::mcp::detail
