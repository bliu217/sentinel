#pragma once

#include "sentinel/telemetry/system_collector.h"

#include <chrono>
#include <cstddef>
#include <optional>
#include <vector>

namespace sentinel::detection {

/** Stored in history: never renumber or reuse a value, only add new ones. */
enum class EventType {
    HighCpu = 0,
    HighMemory = 1,
    SamplingDelay = 2,
};

/** Stored in history: never renumber or reuse a value, only add new ones. */
enum class EventState {
    Started = 0,
    Stopped = 1,
    Occurred = 2,
};

struct DetectionEvent {
    EventType type{};
    EventState state{};
    std::chrono::steady_clock::time_point timestamp{};
    double value{};
    std::optional<std::chrono::system_clock::time_point> occurredAtUtc;
};

/** How many samples in a row, over or under its threshold, start or stop an episode. */
inline constexpr std::size_t CONFIRMATION_SAMPLES = 3;
/**
 * The percentage that an episode of `type` is about: of CPU or of memory in use. Throws std::invalid_argument for
 * SamplingDelay, which has none.
 */
[[nodiscard]] double measureUsagePercent(EventType type, const telemetry::SystemSample& sample);
/** Whether `percent` is high enough for an episode of `type`. Throws as `measureUsagePercent` does. */
[[nodiscard]] bool isHighUsage(EventType type, double percent);

class AnomalyDetector {
public:
    [[nodiscard]] std::vector<DetectionEvent> analyze(const telemetry::SystemSample& sample);
    /**
     * Forget when the previous sample was taken, so the next sample cannot raise a sampling delay.
     * For a resume from suspension: the time asleep is not lateness. Episodes are unaffected.
     */
    void forgetPreviousSampleTime() noexcept { previousTimestamp_.reset(); }

private:
    struct EpisodeState {
        bool active{};
        std::size_t consecutiveSamples{};
        std::chrono::steady_clock::time_point candidateTimestamp{};
        std::chrono::system_clock::time_point candidateUtc{};
        double candidateValue{};
    };

    static void updateEpisode(
        EventType type,
        bool thresholdReached,
        double value,
        std::chrono::steady_clock::time_point timestamp,
        std::chrono::system_clock::time_point utcTimestamp,
        EpisodeState& episode,
        std::vector<DetectionEvent>& events);

    EpisodeState cpuEpisode_;
    EpisodeState memoryEpisode_;
    std::optional<std::chrono::steady_clock::time_point> previousTimestamp_;
};

}  // namespace sentinel::detection
