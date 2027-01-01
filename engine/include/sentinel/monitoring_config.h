#pragma once

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

namespace sentinel {

/** The largest database size limit Sentinel can keep to, whose bytes a signed 64-bit integer still counts. */
inline constexpr std::uint64_t MAX_DATABASE_SIZE_LIMIT_MIB =
    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / (1024 * 1024));

[[nodiscard]] constexpr bool isValidDatabaseSizeLimit(std::uint64_t mebibytes) {
    return mebibytes >= 1 && mebibytes <= MAX_DATABASE_SIZE_LIMIT_MIB;
}

/** A `--max-db-size-mib` option's value. Throws `std::invalid_argument` when it is not a size Sentinel can keep to. */
[[nodiscard]] inline std::uint64_t parseDatabaseSizeLimit(const std::string& text) {
    std::uint64_t mebibytes{};
    const char* const end = text.data() + text.size();
    const auto [parsed, error] = std::from_chars(text.data(), end, mebibytes);
    if (error != std::errc{} || parsed != end || !isValidDatabaseSizeLimit(mebibytes)) {
        throw std::invalid_argument("Invalid database size limit");
    }
    return mebibytes;
}

struct MonitoringConfig {
    std::chrono::milliseconds sampleInterval{1000};
    std::size_t topProcessGroupsPerMetric{10};
    std::vector<std::wstring> trackedProcessGroups;
    std::chrono::days retentionPeriod{30};
    std::uint64_t maxDatabaseSizeMiB{2048};

    void validate() const {
        if (sampleInterval <= std::chrono::milliseconds::zero())
            throw std::invalid_argument("Sample interval must be greater than zero");
        if (retentionPeriod <= std::chrono::days::zero())
            throw std::invalid_argument("Retention period must be greater than zero");
        if (!isValidDatabaseSizeLimit(maxDatabaseSizeMiB))
            throw std::invalid_argument("Invalid database size limit");
    }
};

}  // namespace sentinel
