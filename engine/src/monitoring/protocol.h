#pragma once

#include "sentinel/monitoring/client.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace sentinel::monitoring::detail {

/**
 * A request is a method name and small parameters. The client refuses a larger one
 * before connecting (`std::invalid_argument`), so the owner never sees it; a request
 * from any other writer that announces a larger size gets `TooLarge` without its body
 * being read.
 */
inline constexpr std::size_t MAX_REQUEST_BYTES = 64 * 1024;
inline constexpr std::size_t MAX_RESPONSE_BYTES = 4 * 1024 * 1024;

/** The owner's time limit for one history query, beyond which it answers `Unavailable` with reason `Timeout`. */
inline constexpr std::chrono::milliseconds HISTORY_TIME_LIMIT{2000};
/** How long a client waits for an answer to begin: a history query's limit, then time to encode and send it. */
inline constexpr std::chrono::milliseconds ANSWER_WAIT = HISTORY_TIME_LIMIT + std::chrono::milliseconds{3000};
/** The most anomalies or gaps in one history page. */
inline constexpr std::int64_t HISTORY_PAGE_SIZE = 200;
/** The most buckets in one series; a request for more is `InvalidParams`. */
inline constexpr std::int64_t HISTORY_MAX_BUCKETS = 1000;
/** The most process groups one ranking returns; a larger `limit` is `InvalidParams`. */
inline constexpr std::int64_t HISTORY_MAX_RANKED_GROUPS = 100;
/** The most process group names one `processGroupSeries` request names; more is `InvalidParams`. */
inline constexpr std::int64_t HISTORY_MAX_SERIES_GROUPS = 20;
/** The most saved group names a `processGroupSeries` answer lists beside a group the range never saved. */
inline constexpr std::size_t HISTORY_MAX_SAVED_GROUP_NAMES = 100;

[[nodiscard]] std::string encodeRequest(const std::string& method, const nlohmann::json& params);

/** One encoded response, and whether it accepts a request to stop, which begins only once it is sent. */
struct Answer {
    std::string response;
    bool isStopAccepted{false};
};

/**
 * Owner side: answer one encoded request with a result or a typed error. `status` is answered
 * from `readStatus`, and `stop` is accepted when the owner `canStop`; any other method is answered
 * from `methods`, when set. Never throws for bad input.
 */
[[nodiscard]] Answer answerRequest(std::string_view request,
    const std::function<MonitoringStatus()>& readStatus, bool canStop, const MethodHandler& methods);

/** Owner side: the `TooLarge` refusal of a request longer than MAX_REQUEST_BYTES. */
[[nodiscard]] std::string refuseOversizedRequest();

/** Client side: throws if the text is not a protocol 2 response. */
[[nodiscard]] Response decodeResponse(std::string raw);

[[nodiscard]] MonitoringStatus decodeStatus(const nlohmann::json& result);

}  // namespace sentinel::monitoring::detail
