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

/** Reads an episode's peak out of ticks that are given to it in order of time. */
class EpisodeTicks {
public:
    EpisodeTicks(detection::EventType type, const TimeSpan& span) : type_(type), span_(span) {}
    /** Take the system sample of a tick saved within `span`. */
    void add(std::int64_t utcMilliseconds, const telemetry::SystemSample& sample);
    [[nodiscard]] const TimeSpan& span() const noexcept { return span_; }
    [[nodiscard]] const std::optional<EpisodePeak>& peak() const noexcept { return peak_; }

private:
    detection::EventType type_;
    TimeSpan span_;
    std::optional<EpisodePeak> peak_;
};

/** An episode found in the events, whose ticks are still to be read. */
struct FoundEpisode {
    detection::EventType type{};
    std::optional<EpisodeEvent> started;
    std::optional<EpisodeEvent> stopped;
    EpisodeEnd end{};
    PageCursor position;
    EpisodeTicks ticks;
};

/** Pairs events into the episodes that a query selects. */
class EpisodeFinder {
public:
    explicit EpisodeFinder(const EpisodeQuery& query) : query_(query) {}
    /** Take the next event of a type that the query selects, in the order they were saved. */
    void add(const EpisodeEvent& event);
    /** The episodes after the query's cursor, in order of their position. */
    [[nodiscard]] std::vector<FoundEpisode> finish();

private:
    void keep(FoundEpisode episode);

    const EpisodeQuery& query_;
    /** By type, the Started event whose end was not reached yet. */
    std::map<detection::EventType, EpisodeEvent> open_;
    std::vector<FoundEpisode> found_;
};

}  // namespace sentinel::storage
