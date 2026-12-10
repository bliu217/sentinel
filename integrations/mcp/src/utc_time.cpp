#include "utc_time.h"

#include <cstdint>
#include <format>
#include <optional>
#include <string_view>

namespace sentinel::mcp::detail {
namespace {

using Json = nlohmann::json;

constexpr std::string_view MILLISECONDS_SUFFIX = "Ms";

/** 0000-01-01T00:00:00.000Z and 9999-12-31T23:59:59.999Z: the times RFC 3339 can write. */
constexpr std::int64_t EARLIEST_UTC_MS = -62'167'219'200'000;
constexpr std::int64_t LATEST_UTC_MS = 253'402'300'799'999;

/**
 * The name an RFC 3339 field takes in place of `key`, when `key` names a UTC time in epoch
 * milliseconds: `utcMs`, or a name ending in `UtcMs`, loses its `Ms`; `gaps`' `recordedSince`, the
 * one owner time without the suffix, keeps its name. Nothing for any other key.
 */
[[nodiscard]] std::optional<std::string> rfc3339Name(const std::string& key) {
    if (key == "recordedSince") return key;
    if (key == "utcMs" || (key.size() > 5 && key.ends_with("UtcMs"))) {
        return key.substr(0, key.size() - MILLISECONDS_SUFFIX.size());
    }
    return std::nullopt;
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

/** Reads an RFC 3339 timestamp left to right. */
class Rfc3339Reader {
public:
    explicit Rfc3339Reader(std::string_view text) : text_(text) {}
    [[nodiscard]] bool isAtEnd() const { return at_ == text_.size(); }
    /** The next `count` characters as a whole number, if they are all digits. */
    [[nodiscard]] int number(std::size_t count) {
        if (text_.size() - at_ < count) refuse();
        int value = 0;
        for (const char digit : text_.substr(at_, count)) {
            if (digit < '0' || digit > '9') refuse();
            value = value * 10 + (digit - '0');
        }
        at_ += count;
        return value;
    }
    /** Consume the next character if it is one of `choices`; returns it, or nothing. */
    [[nodiscard]] char next(std::string_view choices) {
        if (isAtEnd() || choices.find(text_[at_]) == std::string_view::npos) return '\0';
        return text_[at_++];
    }
    void require(std::string_view choices) {
        if (next(choices) == '\0') refuse();
    }
    /** Fractional seconds after the `.`: whole milliseconds, rounded up past the third digit. */
    [[nodiscard]] std::chrono::milliseconds fraction() {
        const std::size_t start = at_;
        int milliseconds = 0;
        bool hasRemainder = false;
        for (; !isAtEnd() && text_[at_] >= '0' && text_[at_] <= '9'; ++at_) {
            const int digit = text_[at_] - '0';
            if (at_ - start < 3) milliseconds = milliseconds * 10 + digit;
            else hasRemainder = hasRemainder || digit != 0;
        }
        if (at_ == start) refuse();
        for (std::size_t place = at_ - start; place < 3; ++place) milliseconds *= 10;
        return std::chrono::milliseconds(milliseconds + (hasRemainder ? 1 : 0));
    }
    [[noreturn]] static void refuse() {
        throw InvalidTime("is not an RFC 3339 timestamp such as 2026-12-09T10:15:30Z");
    }
private:
    std::string_view text_;
    std::size_t at_{0};
};

}  // namespace

std::chrono::sys_time<std::chrono::milliseconds> parseRfc3339(std::string_view text) {
    using namespace std::chrono;
    Rfc3339Reader reader(text);
    const int yearNumber = reader.number(4);
    reader.require("-");
    const int monthNumber = reader.number(2);
    reader.require("-");
    const int dayNumber = reader.number(2);
    reader.require("Tt ");
    const int hour = reader.number(2);
    reader.require(":");
    const int minute = reader.number(2);
    reader.require(":");
    const int second = reader.number(2);
    const milliseconds fraction = reader.next(".") != '\0' ? reader.fraction() : milliseconds(0);
    if (reader.isAtEnd()) {
        throw InvalidTime("has no UTC offset, so its time zone is ambiguous; add Z for UTC or the local offset, "
            "such as +02:00");
    }
    minutes offset{0};
    if (const char sign = reader.next("Zz+-"); sign == '+' || sign == '-') {
        const int offsetHours = reader.number(2);
        reader.require(":");
        const int offsetMinutes = reader.number(2);
        if (offsetHours > 23 || offsetMinutes > 59) throw InvalidTime("has an offset that is not a real one");
        offset = hours(offsetHours) + minutes(offsetMinutes);
        if (sign == '-') offset = -offset;
    } else if (sign == '\0') {
        Rfc3339Reader::refuse();
    }
    if (!reader.isAtEnd()) Rfc3339Reader::refuse();
    const year_month_day date{year(yearNumber), month(static_cast<unsigned>(monthNumber)),
        day(static_cast<unsigned>(dayNumber))};
    // A leap second (:60) is refused: the owner's clock, like Windows', never names one.
    if (!date.ok() || hour > 23 || minute > 59 || second > 59) {
        throw InvalidTime("is not a real date and time");
    }
    return sys_days(date) + hours(hour) + minutes(minute) + seconds(second) + fraction - offset;
}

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
        if (const auto name = rfc3339Name(key); name && (item.is_number_integer() || item.is_null())) {
            converted[*name] = item.is_null() ? Json(nullptr) : Json(formatUtc(utcTime(key, item)));
        } else {
            converted[key] = convertUtcTimes(item);
        }
    }
    return converted;
}

}  // namespace sentinel::mcp::detail
