#include "utc_time.h"

#include <cstdint>
#include <format>
#include <string_view>

namespace sentinel::mcp::detail {
namespace {

using Json = nlohmann::json;

constexpr std::string_view MILLISECONDS_SUFFIX = "Ms";

/** Whether `key` names a UTC time in epoch milliseconds: `utcMs`, or a name ending in `UtcMs`. */
[[nodiscard]] bool isUtcMilliseconds(const std::string& key) {
    return key == "utcMs" || (key.size() > 5 && key.ends_with("UtcMs"));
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
            converted[key.substr(0, key.size() - MILLISECONDS_SUFFIX.size())] = item.is_null() ? Json(nullptr) :
                Json(formatUtc(std::chrono::system_clock::time_point{std::chrono::milliseconds(item.get<std::int64_t>())}));
        } else {
            converted[key] = convertUtcTimes(item);
        }
    }
    return converted;
}

}  // namespace sentinel::mcp::detail
