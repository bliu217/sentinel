#pragma once

#include <chrono>
#include <cstdint>

/** History keeps UTC times as whole milliseconds since the Unix epoch. */
namespace sentinel::storage {

[[nodiscard]] inline std::int64_t millis(std::chrono::system_clock::time_point time) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
}

[[nodiscard]] inline std::chrono::system_clock::time_point fromMillis(std::int64_t value) {
    return std::chrono::system_clock::time_point{std::chrono::milliseconds(value)};
}

}  // namespace sentinel::storage
