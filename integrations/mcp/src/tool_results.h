#pragma once

#include "tools.h"

#include "sentinel/mcp/server.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <string>

namespace sentinel::mcp::detail {

/** The most characters one tool result may hold: about 10,000 tokens, Claude Code's warning threshold. */
inline constexpr std::size_t MAX_RESULT_CHARACTERS = 40'000;

/** An RFC 3339 UTC time with millisecond precision, such as `2026-12-09T10:15:30.250Z`. */
[[nodiscard]] std::string formatUtc(std::chrono::system_clock::time_point time);

/**
 * Call `tool`'s owner method with `params` and make its MCP tool result: the owner's result, with
 * every `…UtcMs` field converted to an RFC 3339 `…Utc` field and completed with the time `clock`
 * reads once the owner answers, as compact JSON in one text block. An unreachable owner, an owner
 * refusal and a result over MAX_RESULT_CHARACTERS each become an `isError` result that says what
 * to do next.
 */
[[nodiscard]] nlohmann::json callTool(const monitoring::MonitoringClient& client, const Tool& tool,
    const nlohmann::json& params, const UtcClock& clock);

}  // namespace sentinel::mcp::detail
