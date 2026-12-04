#pragma once

#include "sentinel/telemetry/process_sample.h"
#include "sentinel/telemetry/process_tracker.h"
#include "sentinel/telemetry/collection_result.h"

#include <cstdint>
#include <mutex>
#include <optional>
#include <vector>

namespace sentinel::telemetry {

class ProcessCollector {
public:
    [[nodiscard]] std::optional<ProcessSnapshot> collect();
    /** Return one aggregate coverage report alongside the sampled processes. */
    [[nodiscard]] CollectionResult<ProcessSnapshot> collectDetailed();

private:
    std::mutex mutex_;
    ProcessTracker tracker_;
    /** Reused system process list buffer, so a steady pass allocates nothing for the read. */
    std::vector<std::uint64_t> listBuffer_;
};

}  // namespace sentinel::telemetry
