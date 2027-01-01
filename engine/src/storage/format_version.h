#pragma once

#include <cstdint>
#include <string>

namespace sentinel::storage {

/** The error for `subject` being in format `found` when this version reads formats up to `supported`. */
[[nodiscard]] inline std::string newerFormatMessage(const std::string& subject, std::int64_t found, std::int64_t supported) {
    return subject + " was written by a newer version of Sentinel (format " + std::to_string(found) +
        "; this version reads up to " + std::to_string(supported) + ")";
}

}  // namespace sentinel::storage
