#pragma once

#include "sentinel/monitoring/client.h"

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace sentinel::monitoring::detail {

/** A request is a method name and small parameters; larger ones are refused before sending. */
inline constexpr std::size_t MAX_REQUEST_BYTES = 64 * 1024;
inline constexpr std::size_t MAX_RESPONSE_BYTES = 4 * 1024 * 1024;

[[nodiscard]] std::string encodeRequest(const std::string& method, const nlohmann::json& params);

/** Owner side: answer one encoded request with a result or a typed error. Never throws for bad input. */
[[nodiscard]] std::string answerRequest(std::string_view request,
    const std::function<MonitoringStatus()>& readStatus);

/** Client side: throws if the text is not a protocol 2 response. */
[[nodiscard]] Response decodeResponse(std::string raw);

[[nodiscard]] MonitoringStatus decodeStatus(const nlohmann::json& result);

}  // namespace sentinel::monitoring::detail
