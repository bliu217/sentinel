#include "tool_results.h"

#include "utc_time.h"

#include <algorithm>
#include <format>
#include <string>

namespace sentinel::mcp::detail {
namespace {

using Json = nlohmann::json;
using monitoring::ErrorKind;
using monitoring::ErrorReason;

constexpr const char* NARROWING_ADVICE =
    "Narrow the request: a smaller time range, larger buckets, fewer process groups, or a smaller page.";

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

/** How to ask `tool` for a smaller result. */
[[nodiscard]] std::string narrowingAdvice(const Tool& tool) {
    return tool.narrowingAdvice.empty() ? NARROWING_ADVICE : tool.narrowingAdvice;
}

/** What an owner refusal of `tool`'s request means to the agent, and what to do next. */
[[nodiscard]] std::string explain(const Tool& tool, const monitoring::ProtocolError& error) {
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
        return "Sentinel's answer is too large to return. " + narrowingAdvice(tool);
    case ErrorKind::UnknownMethod:
    case ErrorKind::Unrecognized:
        break;
    }
    return "The running Sentinel is older than this adapter and doesn't understand this request (" +
        error.kindName + ": " + error.message + "). The user should stop it and restart it with "
        "`sentinel start` from the build that matches this adapter.";
}

}  // namespace

Json runTool(const monitoring::MonitoringClient& client, const Tool& tool, const Json& params, const UtcClock& clock) {
    try {
        const monitoring::Response response = client.request(tool.name(), params);
        if (response.error) return textResult(explain(tool, *response.error), true);
        Json result = convertUtcTimes(*response.result);
        if (tool.addAdapterFields) tool.addAdapterFields(result, clock());
        std::string text = result.dump(-1, ' ', false, Json::error_handler_t::replace);
        if (const std::size_t characters = countCharacters(text); characters > MAX_RESULT_CHARACTERS) {
            return textResult(std::format("The result is {} characters, over the {}-character limit for one "
                "tool result. {}", characters, MAX_RESULT_CHARACTERS, narrowingAdvice(tool)), true);
        }
        return textResult(std::move(text), false);
    } catch (const monitoring::ConnectionError&) {
        return textResult("Sentinel isn't running; the user should run `sentinel start --background`, and "
            "`sentinel autostart enable` to have it start at every sign-in from then on. "
            "This says nothing about the machine's history.", true);
    } catch (const TimeOutOfRange& error) {
        return textResult(std::string("Sentinel answered with a time that can't be written in RFC 3339 (") +
            error.what() + "). The running Sentinel or its history is faulty; this is not a real time.", true);
    } catch (const std::exception& error) {
        return textResult(std::string("The adapter could not complete the request: ") + error.what(), true);
    }
}

}  // namespace sentinel::mcp::detail
