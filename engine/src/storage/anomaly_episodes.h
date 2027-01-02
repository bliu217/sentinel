#pragma once

#include "sentinel/storage/sqlite_store.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

/**
 * Makes whole anomaly episodes of the events and ticks that SQLiteReader reads, without touching the database.
 *
 * The clock can be set back, so times alone do not say what belongs together. Ids do: ticks and events get theirs in
 * the order they are saved, one after the other, and only deleting leaves ids out. Times say where to look for an
 * episode's ticks, and ids whether they were all there.
 */
namespace sentinel::storage {

/** A saved anomaly event, without its captured process groups. */
struct EpisodeEvent {
    /** The tick it was saved with: the one that confirmed it. */
    std::int64_t tickId{};
    StoredAnomaly anomaly;
};

/** What an episode needs of a saved tick. */
struct EpisodeTick {
    std::int64_t id{};
    std::int64_t utcMilliseconds{};
    std::optional<telemetry::SystemSample> system;
    /** Which owner saved it, as a number that means the same within one read, or 0 when that is unknown or was not asked for. */
    int owner{};
};

/** The time from `fromUtcMilliseconds` until `toUtcMilliseconds`. */
struct TimeSpan {
    std::int64_t fromUtcMilliseconds{};
    std::int64_t toUtcMilliseconds{};
};

/** What is known of the whole history before any block is unpacked. */
struct SavedHistory {
    /** Every gap, in order of time. */
    std::vector<MonitoringGap> gaps;
    /** When the oldest tick was saved, by its time; absent without ticks. */
    std::optional<std::int64_t> firstTickUtcMilliseconds;
    /** From when on history is saved: earlier than the oldest tick when ticks were deleted for space. Absent without history. */
    std::optional<std::int64_t> firstUtcMilliseconds;
    /** The highest id a tick was given, and when that tick was saved unless it is packed or gone. */
    std::int64_t lastTickId{};
    std::optional<std::int64_t> lastTickUtcMilliseconds;
    /** In order, the ids of events whose next one was deleted, though later ones may still be saved. */
    std::vector<std::int64_t> eventsBeforeDeleted;
};

/** The gaps in history, by what they say about monitoring generations. */
class GenerationGaps {
public:
    /** `gaps` are in order of time. */
    explicit GenerationGaps(const std::vector<MonitoringGap>& gaps);
    /** The first gap after which a later generation began, among those starting in the given time; null without any. */
    [[nodiscard]] const TimeSpan* findEnd(std::int64_t fromUtcMilliseconds, std::int64_t toUtcMilliseconds) const;
    /** When the last generation known to begin after a gap that started before `utcMilliseconds` did so. */
    [[nodiscard]] std::optional<std::int64_t> findBeginning(std::int64_t utcMilliseconds) const;
    /** Whether a suspension, which can hide a recovery, started in the given time. */
    [[nodiscard]] bool hasSuspension(std::int64_t fromUtcMilliseconds, std::int64_t toUtcMilliseconds) const;
    /**
     * Whether a generation can have ended between two ticks saved one after the other at these times: there is a gap of
     * any cause between them, or the clock was set back, after which gaps are not always saved.
     */
    [[nodiscard]] bool canSeparate(std::int64_t utcMilliseconds, std::int64_t nextUtcMilliseconds) const;

private:
    std::vector<TimeSpan> all_;
    std::vector<TimeSpan> ends_;
    std::vector<TimeSpan> suspensions_;
};

/** Which ticks an episode has. */
struct EpisodeBounds {
    detection::EventType type{};
    EpisodeEnd end{};
    /** When they were saved, unless the clock was set back meanwhile. */
    TimeSpan span;
    /** Its Started event, when saved. */
    std::optional<EpisodeEvent> started;
    /** The next event of its type: its Stopped event, or one of a later generation. */
    std::optional<EpisodeEvent> next;
    /** The tick of `next`, or else the last one saved, and when it was, unless it is packed or gone. */
    std::int64_t lastTickId{};
    std::optional<std::int64_t> lastTickUtcMilliseconds;
    /** Whether every event from `started` to `next` is saved, so that one which is not there never was. */
    bool isEveryEventSaved{};
};

/**
 * Reads an episode's peak, and when it was last seen, out of ticks. Give it those of its span in order of time, or if
 * `isComplete` then says that is not enough, `readAgain` all there are.
 */
class EpisodeTicks {
public:
    EpisodeTicks(EpisodeBounds bounds, const GenerationGaps& gaps) : bounds_(std::move(bounds)), gaps_(&gaps) {}
    /** Take a tick, which need not be one of the episode's. */
    void add(const EpisodeTick& tick);
    /** Every tick of the span was added. */
    void finish();
    /** Start over with all saved ticks, in order of their ids. */
    void readAgain(std::span<const EpisodeTick> ticks);
    /**
     * Whether the ticks added were all that are saved of the episode, in the order they were saved. They are not when
     * the clock was set back during it. Those from before the oldest tick of history are known to be deleted.
     */
    [[nodiscard]] bool isComplete(std::int64_t firstTickUtcMilliseconds) const;

    [[nodiscard]] const EpisodeBounds& bounds() const noexcept { return bounds_; }
    [[nodiscard]] std::optional<EpisodePeak> peak() const;
    /** The last tick on which the episode is known to have held, when its end is not Observed. */
    [[nodiscard]] std::optional<std::int64_t> lastHeld() const;
    /** The id of the last of its ticks; null without any. */
    [[nodiscard]] const std::optional<std::int64_t>& lastId() const noexcept { return reading_.found.lastId; }
    /** From the earliest to the latest time of its ticks, which is not its first and last one after the clock was set back. */
    [[nodiscard]] const std::optional<TimeSpan>& times() const noexcept { return reading_.found.times; }

private:
    struct Sample {
        std::int64_t id{};
        std::int64_t utcMilliseconds{};
        /** When it was measured, a little before its tick was saved. Events have this time. */
        std::int64_t measuredUtcMilliseconds{};
        double percent{};
        /** The episode's generation can have ended between the sample before this one and it. */
        bool canBeLaterGeneration{};
    };
    struct Findings {
        std::optional<EpisodePeak> peak;
        std::optional<std::int64_t> lastHeld;
        std::optional<TimeSpan> times;
        std::optional<std::int64_t> lastId;
    };
    struct Reading {
        Findings found;
        /** What was found before the first place where the generation can have ended, until it is known to have gone on. */
        std::optional<Findings> certain;
        /**
         * The latest samples, not in `found` yet. An event is saved with the last of the samples that confirm it, so
         * only then is it known that they are the first ones of an episode, or no longer its own.
         */
        std::vector<Sample> held;
        /** What was found before the latest run of samples under the threshold, and how long that run is. */
        Findings beforeLow;
        std::size_t lowCount{};
        /** Since a place where the generation can have ended. */
        std::size_t highCount{};
        /** The latest tick that counted, and the first one of those that follow each other up to it. */
        std::optional<std::int64_t> lastId;
        std::int64_t lastUtcMilliseconds{};
        std::int64_t firstUtcMilliseconds{};
        int lastOwner{};
        bool hasBegun{};
        bool canBeLaterGeneration{};
        /** A later generation is known to have begun. */
        bool isOver{};
        /** Nothing disproved that the generation ended where it could have. */
        bool endsAtGap{};
        bool isOutOfOrder{};
        bool isMissingTicks{};
    };

    /** Take a tick of an episode whose first samples may not be known yet. Returns whether its ticks have begun. */
    [[nodiscard]] bool begin(const EpisodeTick& tick);
    void hold(const EpisodeTick& tick);
    void takeHeld();
    /** Move a sample that is the episode's into `found`. */
    void take(const Sample& sample);
    [[nodiscard]] bool isAtLastTick() const { return reading_.lastId == bounds_.lastTickId; }
    /** Whether the ticks added go from the episode's first to its last one, without any missing. */
    [[nodiscard]] bool hasEveryTick() const;

    EpisodeBounds bounds_;
    const GenerationGaps* gaps_;
    Reading reading_;
};

/** An episode found in the events, whose ticks are still to be read. */
struct FoundEpisode {
    /** Its Started event is in the bounds of its ticks. */
    std::optional<EpisodeEvent> stopped;
    PageCursor position;
    EpisodeTicks ticks;
    /** The last tick of its monitoring generation, when its end was not observed and the gap after that tells. */
    std::optional<std::int64_t> generationEnd;
    /** Only its ticks tell whether it overlaps the query's range. */
    bool isOverlapUnsure{};

    /** When an episode whose end is not Observed was last seen: on its last tick, or else as far as gaps tell. */
    [[nodiscard]] std::optional<std::int64_t> findLastHeld() const;
    /** Whether it overlaps `range`, by its events and the ticks read. */
    [[nodiscard]] bool overlaps(const TimeSpan& range) const;
};

/** The episodes the owner saw in progress before and after the events were read. */
struct LiveSightings {
    LiveEpisodes before;
    LiveEpisodes after;
};

/** Pairs events into the episodes that a query selects. */
class EpisodeFinder {
public:
    EpisodeFinder(const EpisodeQuery& query, SavedHistory history);
    EpisodeFinder(const EpisodeFinder&) = delete;
    EpisodeFinder& operator=(const EpisodeFinder&) = delete;
    /** Take the next event of a type that the query selects, in the order they were saved. */
    void add(const EpisodeEvent& event);
    /** The episodes after the query's cursor, in order of their position. They refer to this finder. */
    [[nodiscard]] std::vector<FoundEpisode> finish(const LiveSightings& live);

private:
    /** Whether every event between two that are saved is saved as well. */
    [[nodiscard]] bool isEveryEventSaved(std::int64_t fromId, std::int64_t toId) const;
    void keepObserved(const EpisodeEvent& started, const EpisodeEvent& stopped);
    /** Keep an episode whose Started event is no longer saved. */
    void keepUnstarted(const EpisodeEvent& stopped);
    void keepUnstarted(const LiveEpisode& live);
    /** Keep an episode whose generation ended before its Stopped event, and before its type's next event, if any. */
    void keepUnended(const EpisodeEvent& started, const std::optional<EpisodeEvent>& next);
    /** Whether an episode at `position` can be on the page. Asked first, as most of a long history is not. */
    [[nodiscard]] bool canBeOnPage(const PageCursor& position) const;
    /** Whether an episode that held during `span` overlaps the range. */
    [[nodiscard]] bool isInRange(const TimeSpan& span) const;
    /** Keep an episode that the query selects, unless only its ticks tell, and let go of those past the page. */
    void keep(FoundEpisode episode);

    const EpisodeQuery& query_;
    TimeSpan range_;
    SavedHistory history_;
    GenerationGaps gaps_;
    /** By type, the Started event whose end was not reached yet. */
    std::map<detection::EventType, EpisodeEvent> open_;
    /** By type, when the latest event so far occurred. */
    std::map<detection::EventType, std::int64_t> latest_;
    /** Those that overlap the range: the first ones so far, at least as many as the page takes. */
    std::vector<FoundEpisode> found_;
    /** Those that only their ticks can tell of, which are few. */
    std::vector<FoundEpisode> unsure_;
    /** No episode after this one is on the page. */
    std::optional<PageCursor> lastOnPage_;
};

/**
 * Gives the ticks saved within `spans`, which are in order of time and apart from each other, to `use` in order of time.
 * Telling which owner saved each takes longer, so it is done only on request.
 */
using TickSource = std::function<void(const std::vector<TimeSpan>& spans, bool withOwners, const std::function<void(const EpisodeTick&)>& use)>;

/** Have `episodes` read their ticks from `source`, each tick once however many episodes it belongs to. */
void readEpisodeTicks(std::span<FoundEpisode* const> episodes, const TickSource& source, std::optional<std::int64_t> firstTickUtcMilliseconds);

}  // namespace sentinel::storage
