#pragma once

#include "sentinel/storage/sqlite_store.h"

#include <cstdint>
#include <map>
#include <optional>
#include <vector>

/** Makes whole anomaly episodes of the events and ticks that SQLiteReader reads, without touching the database. */
namespace sentinel::storage {

/** A saved anomaly event without its captured process groups. */
struct EpisodeEvent {
    std::int64_t id{};
    detection::EventType type{};
    detection::EventState state{};
    double value{};
    std::int64_t occurredUtcMilliseconds{};
    std::int64_t observedUtcMilliseconds{};
};

/** The time from `fromUtcMilliseconds` until `toUtcMilliseconds`. */
struct TimeSpan {
    std::int64_t fromUtcMilliseconds{};
    std::int64_t toUtcMilliseconds{};
};

/** Reads an episode's peak, and when it was last seen, out of ticks that are given to it in order of time. */
class EpisodeTicks {
public:
    /**
     * The episode's ticks are among those saved within `span`. When its end was not observed, ticks of the next
     * monitoring generation can follow them there. They begin no later than where the detector would have
     * stopped the episode, had its generation gone on.
     */
    EpisodeTicks(detection::EventType type, const TimeSpan& span, EpisodeEnd end) : type_(type), span_(span), end_(end) {}
    /** Take the system sample of a tick saved within `span`. */
    void add(std::int64_t utcMilliseconds, const telemetry::SystemSample& sample);
    [[nodiscard]] const TimeSpan& span() const noexcept { return span_; }
    [[nodiscard]] const std::optional<EpisodePeak>& peak() const noexcept { return peak_; }
    /** The last tick on which the episode still held, when its end is not Observed. */
    [[nodiscard]] const std::optional<std::int64_t>& lastHeld() const noexcept { return lastHeld_; }

private:
    detection::EventType type_;
    TimeSpan span_;
    EpisodeEnd end_;
    std::optional<EpisodePeak> peak_;
    std::optional<std::int64_t> lastHeld_;
    /** `lastHeld_` before the latest run of samples under the threshold, and how long that run is. */
    std::optional<std::int64_t> lastHeldBeforeLow_;
    std::size_t lowCount_{};
};

/** An episode found in the events, whose ticks are still to be read. */
struct FoundEpisode {
    detection::EventType type{};
    std::optional<EpisodeEvent> started;
    std::optional<EpisodeEvent> stopped;
    EpisodeEnd end{};
    PageCursor position;
    EpisodeTicks ticks;
    /** The last tick of its monitoring generation, when its end was not observed and the gap after that tells. */
    std::optional<std::int64_t> generationEnd;
    /** It began before the query's range, and only its ticks tell whether it lasted until then. */
    bool isOverlapUnsure{};
};

/** Pairs events into the episodes that a query selects. */
class EpisodeFinder {
public:
    /** `gaps` are all that are saved, in order of time, and `firstTick` is when the oldest saved tick was. */
    EpisodeFinder(const EpisodeQuery& query, const std::vector<MonitoringGap>& gaps, std::optional<std::int64_t> firstTick);
    /** Take the next event of a type that the query selects, in the order they were saved. */
    void add(const EpisodeEvent& event);
    /**
     * The episodes after the query's cursor, in order of their position. `live` is what the owner saw in
     * progress at any time around the reading of the events, and `savedLive` what was in progress, with its
     * Started event saved, before it.
     */
    [[nodiscard]] std::vector<FoundEpisode> finish(const std::vector<LiveEpisode>& live, const std::vector<LiveEpisode>& savedLive);

private:
    /** The first gap after which a later generation began, among those starting in the given time; null without any. */
    [[nodiscard]] const TimeSpan* findGenerationGap(std::int64_t fromUtcMilliseconds, std::int64_t toUtcMilliseconds) const;
    /** Keep an episode whose Started event is no longer saved. */
    void keepUnstarted(const EpisodeEvent& stopped);
    void keepUnstarted(const LiveEpisode& live);
    /** Keep an episode whose generation ended before its Stopped event, and before its type's next event. */
    void keepUnended(const EpisodeEvent& started, std::int64_t nextUtcMilliseconds);
    /** Keep `episode` if the query selects it. */
    void keep(FoundEpisode episode);

    const EpisodeQuery& query_;
    std::optional<std::int64_t> firstTick_;
    /** The gaps that end a monitoring generation. */
    std::vector<TimeSpan> generationGaps_;
    /** The gaps that may hide the end of one, as a suspension while the owner was recovering does. */
    std::vector<TimeSpan> suspensions_;
    /** By type, the Started event whose end was not reached yet. */
    std::map<detection::EventType, EpisodeEvent> open_;
    /** By type, when the latest event so far occurred. */
    std::map<detection::EventType, std::int64_t> latest_;
    std::vector<FoundEpisode> found_;
};

}  // namespace sentinel::storage
