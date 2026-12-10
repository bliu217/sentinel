#include "tool_results.h"

#include <algorithm>
#include <format>
#include <string_view>

namespace sentinel::mcp::detail {
namespace {

using Json = nlohmann::json;
using monitoring::ErrorKind;
using monitoring::ErrorReason;

constexpr std::string_view MILLISECONDS_SUFFIX = "Ms";
constexpr const char* NARROWING_ADVICE =
    "Narrow the request: a smaller time range, larger buckets, fewer process groups, or a smaller page.";

/** Whether `key` names a UTC time in epoch milliseconds: `utcMs`, or a name ending in `UtcMs`. */
[[nodiscard]] bool isUtcMilliseconds(const std::string& key) {
    return key == "utcMs" || (key.size() > 5 && key.ends_with("UtcMs"));
}

/** Replace every `…UtcMs` field, at any depth, with an RFC 3339 `…Utc` field; null stays null. */
[[nodiscard]] Json convertTimes(const Json& value) {
    if (value.is_array()) {
        Json converted = Json::array();
        for (const Json& item : value) converted.push_back(convertTimes(item));
        return converted;
    }
    if (!value.is_object()) return value;
    Json converted = Json::object();
    for (const auto& [key, item] : value.items()) {
        if (isUtcMilliseconds(key) && (item.is_number_integer() || item.is_null())) {
            converted[key.substr(0, key.size() - MILLISECONDS_SUFFIX.size())] = item.is_null() ? Json(nullptr) :
                Json(formatUtc(std::chrono::system_clock::time_point{std::chrono::milliseconds(item.get<std::int64_t>())}));
        } else {
            converted[key] = convertTimes(item);
        }
    }
    return converted;
}

/** Characters, not bytes: UTF-8 continuation bytes are not counted. */
[[nodiscard]] std::size_t countCharacters(const std::string& text) {
    return static_cast<std::size_t>(std::count_if(text.begin(), text.end(),
        [](char byte) { return (static_cast<unsigned char>(byte) & 0xC0) != 0x80; }));
}

[[nodiscard]] Json textResult(std::string text, bool isError) {
    Json result = {{"content", Json::array({{{"type", "text"}, {"text", std::move(text)}}})}};
    if (isError) result["isError"] = true;
    return result;
}

/** What an owner refusal means to the agent, and what to do next. */
[[nodiscard]] std::string explain(const monitoring::ProtocolError& error) {
    switch (error.kind) {
    case ErrorKind::InvalidParams:
        return error.message;
    case ErrorKind::Unavailable:
        if (error.reason == ErrorReason::Timeout) {
            return "Sentinel's query ran past its time limit. Narrow the range and try again.";
        }
        if (error.reason == ErrorReason::Unreadable) {
            return "Sentinel can't read its history right now. This is not an empty history; try again later. (" +
                error.message + ")";
        }
        return "Sentinel can't answer right now: " + error.message;
    case ErrorKind::TooLarge:
        return std::string("Sentinel's answer is too large to return. ") + NARROWING_ADVICE;
    case ErrorKind::UnknownMethod:
    case ErrorKind::Unrecognized:
        break;
    }
    return "The running Sentinel is older than this adapter and doesn't understand this request (" +
        error.kindName + ": " + error.message + "). The user should stop it and restart it with "
        "`sentinel start` from the build that matches this adapter.";
}

}  // namespace

std::string formatUtc(std::chrono::system_clock::time_point time) {
    return std::format("{:%FT%T}Z", std::chrono::floor<std::chrono::milliseconds>(time));
}

Json callTool(const monitoring::MonitoringClient& client, const Tool& tool, const Json& params, const UtcClock& clock) {
    try {
        const monitoring::Response response = client.request(tool.name(), params);
        if (response.error) return textResult(explain(*response.error), true);
        Json result = convertTimes(*response.result);
        if (tool.complete) tool.complete(result, clock());
        std::string text = result.dump(-1, ' ', false, Json::error_handler_t::replace);
        if (const std::size_t characters = countCharacters(text); characters > MAX_RESULT_CHARACTERS) {
            return textResult(std::format("The result is {} characters, over the {}-character limit for one "
                "tool result. {}", characters, MAX_RESULT_CHARACTERS, NARROWING_ADVICE), true);
        }
        return textResult(std::move(text), false);
    } catch (const monitoring::ConnectionError&) {
        return textResult("Sentinel isn't running; the user should run `sentinel start`. "
            "This says nothing about the machine's history.", true);
    } catch (const std::exception& error) {
        return textResult(std::string("The adapter could not complete the request: ") + error.what(), true);
    }
}

}  // namespace sentinel::mcp::detail
