#include "storage/anomaly_episodes.h"

#include "storage/tick_block.h"
#include "storage/utc_milliseconds.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iterator>
#include <utility>

namespace sentinel::storage {
namespace {

using detection::CONFIRMATION_SAMPLES;
using detection::EventState;

/** Longer than a tick is saved after its system sample was measured. When it takes longer still, only reading does too. */
constexpr std::int64_t SAVE_DELAY_MILLISECONDS = 10'000;

/** How far the start that an older version saved can be from when its sample was measured. Less than the time between two. */
constexpr std::int64_t START_ROUNDING_MILLISECONDS = 100;

[[nodiscard]] std::pair<std::int64_t, std::int64_t> orderOf(const PageCursor& position) {
    return {position.utcMilliseconds, position.id};
}

[[nodiscard]] std::pair<std::int64_t, std::int64_t> positionOf(const FoundEpisode& episode) { return orderOf(episode.position); }

/** The first of `gaps` that starts at `utcMilliseconds` or later. */
[[nodiscard]] std::vector<TimeSpan>::const_iterator findFrom(const std::vector<TimeSpan>& gaps, std::int64_t utcMilliseconds) {
    return std::ranges::lower_bound(gaps, utcMilliseconds, {}, &TimeSpan::fromUtcMilliseconds);
}

/** The time that `spans` cover together, in order. Those close to each other become one, and empty ones go. */
[[nodiscard]] std::vector<TimeSpan> mergeSpans(std::vector<TimeSpan> spans) {
    std::erase_if(spans, [](const TimeSpan& span) { return span.fromUtcMilliseconds >= span.toUtcMilliseconds; });
    std::ranges::sort(spans, {}, &TimeSpan::fromUtcMilliseconds);
    std::vector<TimeSpan> merged;
    for (const TimeSpan& span : spans) {
        // Less than a block apart, they can share one, and the ticks between are few.
        if (!merged.empty() && span.fromUtcMilliseconds - TICK_BLOCK_LENGTH.count() <= merged.back().toUtcMilliseconds) {
            merged.back().toUtcMilliseconds = std::max(merged.back().toUtcMilliseconds, span.toUtcMilliseconds);
        } else {
            merged.push_back(span);
        }
    }
    return merged;
}

/** Hands each tick, given in order of time, to the episodes whose span it is in. */
class EpisodeTickSorter {
public:
    explicit EpisodeTickSorter(std::span<FoundEpisode* const> episodes) : waiting_(episodes.begin(), episodes.end()) {
        std::ranges::sort(waiting_, std::ranges::greater{}, &EpisodeTickSorter::firstOf);
    }
    void add(const EpisodeTick& tick) {
        while (!waiting_.empty() && firstOf(waiting_.back()) <= tick.utcMilliseconds) {
            current_.push_back(waiting_.back());
            waiting_.pop_back();
        }
        std::erase_if(current_, [&tick](const FoundEpisode* episode) {
            return episode->ticks.bounds().span.toUtcMilliseconds <= tick.utcMilliseconds;
        });
        for (FoundEpisode* episode : current_) episode->ticks.add(tick);
    }

private:
    [[nodiscard]] static std::int64_t firstOf(const FoundEpisode* episode) {
        return episode->ticks.bounds().span.fromUtcMilliseconds;
    }

    /** Those that start later, the next one last. */
    std::vector<FoundEpisode*> waiting_;
    /** Few: episodes of one type seldom overlap. */
    std::vector<FoundEpisode*> current_;
};

/** At the usual time between ticks, twice as long as they take. */
constexpr std::int64_t SEARCHED_MILLISECONDS_PER_TICK = 2'000;

/**
 * Where the ticks of `episodes` are if the clock was set back once during each: some follow its start, and the others
 * precede its last tick, by no more than their number tells. Nothing for an episode of which too little is known.
 */
[[nodiscard]] std::vector<TimeSpan> guessSpans(std::span<FoundEpisode* const> episodes) {
    std::vector<TimeSpan> spans;
    for (const FoundEpisode* episode : episodes) {
        const EpisodeBounds& bounds = episode->ticks.bounds();
        if (!bounds.started || !bounds.lastTickUtcMilliseconds) continue;
        const std::int64_t start = bounds.started->anomaly.occurredUtcMilliseconds;
        const std::int64_t last = *bounds.lastTickUtcMilliseconds + SAVE_DELAY_MILLISECONDS;
        const std::int64_t length = (bounds.lastTickId - bounds.started->tickId + 1) * SEARCHED_MILLISECONDS_PER_TICK + SAVE_DELAY_MILLISECONDS;
        spans.push_back({start, start + length});
        spans.push_back({last - length, last});
    }
    return mergeSpans(std::move(spans));
}

/** Sort ticks that are in order of time, and so nearly in order of their ids: only the clock set back mixes them. */
void sortById(std::vector<EpisodeTick>& ticks) {
    std::vector<EpisodeTick> late;
    std::int64_t highest = INT64_MIN;
    std::erase_if(ticks, [&](const EpisodeTick& tick) {
        const bool isLate = tick.id < highest;
        if (isLate) late.push_back(tick);
        else highest = tick.id;
        return isLate;
    });
    std::ranges::sort(late, {}, &EpisodeTick::id);
    const auto middle = static_cast<std::ptrdiff_t>(ticks.size());
    ticks.insert(ticks.end(), late.begin(), late.end());
    std::ranges::inplace_merge(ticks, ticks.begin() + middle, {}, &EpisodeTick::id);
}

/** The ticks within `spans` in order of their ids. */
[[nodiscard]] std::vector<EpisodeTick> readById(const TickSource& source, const std::vector<TimeSpan>& spans, bool withOwners = false) {
    std::vector<EpisodeTick> ticks;
    if (!spans.empty()) source(spans, withOwners, [&ticks](const EpisodeTick& tick) { ticks.push_back(tick); });
    sortById(ticks);
    return ticks;
}

/** Have `episodes` read all ticks within `spans` again, and return those that still miss some. */
[[nodiscard]] std::vector<FoundEpisode*> readAgainWithin(const std::vector<TimeSpan>& spans, std::span<FoundEpisode* const> episodes,
    const TickSource& source, std::int64_t firstTickUtcMilliseconds) {
    const std::vector<EpisodeTick> ticks = readById(source, spans);
    std::vector<FoundEpisode*> incomplete;
    for (FoundEpisode* episode : episodes) {
        episode->ticks.readAgain(ticks);
        if (!episode->ticks.isComplete(firstTickUtcMilliseconds)) incomplete.push_back(episode);
    }
    return incomplete;
}

/**
 * After the clock was set back, no gap tells of an owner that ended, but each tick tells which owner saved it. Have
 * those of `episodes` whose end was not observed give up the ticks of a later owner.
 */
void leaveOutLaterOwners(std::span<FoundEpisode* const> episodes, const TickSource& source) {
    std::vector<FoundEpisode*> unended;
    std::vector<TimeSpan> ends;
    for (FoundEpisode* episode : episodes) {
        const EpisodeTicks& ticks = episode->ticks;
        if (ticks.bounds().end != EpisodeEnd::NotObserved || !ticks.lastId()) continue;
        unended.push_back(episode);
        const std::int64_t start = ticks.bounds().started->anomaly.occurredUtcMilliseconds;
        ends.push_back({start, start + SAVE_DELAY_MILLISECONDS});
        ends.push_back({*ticks.lastHeld(), *ticks.lastHeld() + 1});
    }
    const std::vector<EpisodeTick> found = readById(source, mergeSpans(std::move(ends)), true);
    const auto ownerOf = [&found](std::int64_t id) {
        const auto tick = std::ranges::lower_bound(found, id, {}, &EpisodeTick::id);
        return tick != found.end() && tick->id == id ? tick->owner : 0;
    };
    for (FoundEpisode* episode : unended) {
        const int first = ownerOf(episode->ticks.bounds().started->tickId);
        const int last = ownerOf(*episode->ticks.lastId());
        if (first == 0 || last == 0 || first == last) continue;
        const TimeSpan times = *episode->ticks.times();
        episode->ticks.readAgain(readById(source, {{times.fromUtcMilliseconds, times.toUtcMilliseconds + 1}}, true));
    }
}

}  // namespace

GenerationGaps::GenerationGaps(const std::vector<MonitoringGap>& gaps) {
    for (const MonitoringGap& gap : gaps) {
        const TimeSpan span{millis(gap.start), millis(gap.end)};
        all_.push_back(span);
        (gap.cause == GapCause::Suspension ? suspensions_ : ends_).push_back(span);
    }
}

const TimeSpan* GenerationGaps::findEnd(std::int64_t fromUtcMilliseconds, std::int64_t toUtcMilliseconds) const {
    const auto gap = findFrom(ends_, fromUtcMilliseconds);
    return gap != ends_.end() && gap->fromUtcMilliseconds < toUtcMilliseconds ? &*gap : nullptr;
}

std::optional<std::int64_t> GenerationGaps::findBeginning(std::int64_t utcMilliseconds) const {
    const auto later = findFrom(ends_, utcMilliseconds);
    return later == ends_.begin() ? std::nullopt : std::optional(std::prev(later)->toUtcMilliseconds);
}

bool GenerationGaps::hasSuspension(std::int64_t fromUtcMilliseconds, std::int64_t toUtcMilliseconds) const {
    const auto gap = findFrom(suspensions_, fromUtcMilliseconds);
    return gap != suspensions_.end() && gap->fromUtcMilliseconds < toUtcMilliseconds;
}

bool GenerationGaps::canSeparate(std::int64_t utcMilliseconds, std::int64_t nextUtcMilliseconds) const {
    if (nextUtcMilliseconds < utcMilliseconds) return true;
    // A gap starts at the last tick before it, or later if that time was accounted for already.
    const auto gap = findFrom(all_, utcMilliseconds);
    return gap != all_.end() && gap->toUtcMilliseconds <= nextUtcMilliseconds;
}

void EpisodeTicks::add(const EpisodeTick& tick) {
    Reading& state = reading_;
    if (state.isOver || tick.id > bounds_.lastTickId) return;
    if (bounds_.started && !state.hasBegun) {
        if (!begin(tick)) return;
    } else {
        // Of an earlier time at which the clock showed the same.
        if (bounds_.started && tick.id <= bounds_.started->tickId) return;
        if (state.lastId && tick.id <= *state.lastId) {
            state.isOutOfOrder = true;
            return;
        }
        const bool isNext = state.lastId && tick.id == *state.lastId + 1;
        if (!isNext && bounds_.started) state.isMissingTicks = true;
        if (!isNext && !bounds_.started) {
            // Its Started event went with its tick, so the episode's own ticks all come after the last one missing.
            state = Reading{.firstUtcMilliseconds = tick.utcMilliseconds, .isOutOfOrder = state.isOutOfOrder};
        } else if (bounds_.end == EpisodeEnd::NotObserved && state.lastOwner != 0 && tick.owner != 0 && tick.owner != state.lastOwner) {
            takeHeld();
            state.isOver = true;
            return;
        } else if (bounds_.end == EpisodeEnd::NotObserved && gaps_->canSeparate(state.lastUtcMilliseconds, tick.utcMilliseconds)) {
            state.canBeLaterGeneration = true;
        }
        hold(tick);
    }
    state.lastId = tick.id;
    state.lastUtcMilliseconds = tick.utcMilliseconds;
    state.lastOwner = tick.owner;
}

bool EpisodeTicks::begin(const EpisodeTick& tick) {
    Reading& state = reading_;
    const EpisodeEvent& started = *bounds_.started;
    if (tick.id < started.tickId) {
        if (state.lastId && tick.id <= *state.lastId) return false;
        state.lastId = tick.id;
        hold(tick);
        return false;
    }
    if (tick.id == started.tickId) {
        hold(tick);
        const std::int64_t start = started.anomaly.occurredUtcMilliseconds;
        // Not the first one when retention has reached it.
        const auto first = std::ranges::find_if(state.held, [start](const Sample& sample) { return sample.measuredUtcMilliseconds >= start; });
        state.isMissingTicks = std::ranges::none_of(state.held, [start](const Sample& sample) {
            return std::abs(sample.measuredUtcMilliseconds - start) <= START_ROUNDING_MILLISECONDS;
        });
        state.held.erase(state.held.begin(), first);
    } else {
        state.held.clear();
        state.isMissingTicks = true;
        hold(tick);
    }
    state.hasBegun = true;
    return true;
}

void EpisodeTicks::hold(const EpisodeTick& tick) {
    Reading& state = reading_;
    if (!tick.system) return;
    state.held.push_back({.id = tick.id, .utcMilliseconds = tick.utcMilliseconds, .measuredUtcMilliseconds = millis(tick.system->utcTimestamp),
        .percent = detection::measureUsagePercent(bounds_.type, *tick.system),
        .canBeLaterGeneration = std::exchange(state.canBeLaterGeneration, false)});
    if (state.held.size() > CONFIRMATION_SAMPLES) {
        // Until its ticks begin, they are of before it.
        if (!bounds_.started || state.hasBegun) take(state.held.front());
        state.held.erase(state.held.begin());
    }
}

void EpisodeTicks::take(const Sample& sample) {
    Reading& state = reading_;
    if (state.isOver) return;
    Findings& found = state.found;
    if (bounds_.end == EpisodeEnd::NotObserved) {
        if (sample.canBeLaterGeneration) {
            if (!state.certain) state.certain = found;
            state.highCount = 0;
        }
        if (detection::isHighUsage(bounds_.type, sample.percent)) {
            state.lowCount = 0;
            // A later generation would have started an episode of its own, and that event would be saved.
            if (++state.highCount >= CONFIRMATION_SAMPLES && bounds_.isEveryEventSaved) state.certain.reset();
        } else {
            state.highCount = 0;
            if (state.lowCount == 0) state.beforeLow = found;
            if (++state.lowCount == CONFIRMATION_SAMPLES) {
                // The episode's own generation would have stopped it, so these are of a later one.
                state.isOver = true;
                if (!state.certain) found = state.beforeLow;
                return;
            }
        }
    }
    const std::int64_t utc = sample.utcMilliseconds;
    found.lastHeld = utc;
    if (!found.peak || sample.percent > found.peak->percent) found.peak = EpisodePeak{sample.percent, utc};
    if (!found.times) found.times = TimeSpan{utc, utc};
    found.lastId = sample.id;
    found.times->fromUtcMilliseconds = std::min(found.times->fromUtcMilliseconds, utc);
    found.times->toUtcMilliseconds = std::max(found.times->toUtcMilliseconds, utc);
}

void EpisodeTicks::takeHeld() {
    for (const Sample& sample : reading_.held) take(sample);
    reading_.held.clear();
}

void EpisodeTicks::finish() {
    Reading& state = reading_;
    if (bounds_.started && !state.hasBegun) {
        state = {};
        return;
    }
    if (bounds_.next) {
        const auto first = std::ranges::find(state.held, bounds_.next->anomaly.occurredUtcMilliseconds, &Sample::measuredUtcMilliseconds);
        state.held.erase(first, state.held.end());
    }
    takeHeld();
    state.endsAtGap = state.certain.has_value();
    if (state.certain) state.found = *std::exchange(state.certain, std::nullopt);
}

void EpisodeTicks::readAgain(std::span<const EpisodeTick> ticks) {
    reading_ = {};
    const std::int64_t known = bounds_.started ? bounds_.started->tickId : bounds_.lastTickId;
    auto first = std::ranges::lower_bound(ticks, known, {}, &EpisodeTick::id);
    if (bounds_.started) {
        for (std::size_t samples = 1; first != ticks.begin() && samples < CONFIRMATION_SAMPLES;) {
            if ((--first)->system) ++samples;
        }
    } else {
        while (first != ticks.end() && first != ticks.begin() && std::prev(first)->id == first->id - 1) --first;
    }
    for (; first != ticks.end() && first->id <= bounds_.lastTickId && !reading_.isOver; ++first) add(*first);
    finish();
}

bool EpisodeTicks::isComplete(std::int64_t firstTickUtcMilliseconds) const {
    const Reading& state = reading_;
    if (state.isOutOfOrder) return false;
    // All its ticks were deleted for space.
    if (bounds_.end == EpisodeEnd::Observed && bounds_.span.toUtcMilliseconds <= firstTickUtcMilliseconds) return true;
    if (!bounds_.started) return isAtLastTick() && state.firstUtcMilliseconds == firstTickUtcMilliseconds;
    if (bounds_.started->anomaly.occurredUtcMilliseconds < firstTickUtcMilliseconds) return true;
    return hasEveryTick();
}

bool EpisodeTicks::hasEveryTick() const {
    const Reading& state = reading_;
    // An episode's start is saved with one of its own ticks, and deleted with that or later.
    return bounds_.started && state.hasBegun && !state.isMissingTicks && (isAtLastTick() || state.isOver || state.endsAtGap);
}

std::optional<EpisodePeak> EpisodeTicks::peak() const {
    std::optional<EpisodePeak> peak = reading_.found.peak;
    if (peak) peak->isPartial = !hasEveryTick();
    return peak;
}

std::optional<std::int64_t> EpisodeTicks::lastHeld() const {
    return bounds_.end == EpisodeEnd::Observed ? std::nullopt : reading_.found.lastHeld;
}

std::optional<std::int64_t> FoundEpisode::findLastHeld() const {
    return ticks.lastHeld() ? ticks.lastHeld() : generationEnd;
}

bool FoundEpisode::overlaps(const TimeSpan& range) const {
    std::int64_t first = INT64_MAX;
    std::int64_t last = INT64_MIN;
    const auto include = [&](std::int64_t utcMilliseconds) {
        first = std::min(first, utcMilliseconds);
        last = std::max(last, utcMilliseconds);
    };
    if (const auto& times = ticks.times()) {
        include(times->fromUtcMilliseconds);
        include(times->toUtcMilliseconds);
    } else if (generationEnd) {
        include(ticks.bounds().started->anomaly.occurredUtcMilliseconds);
        include(*generationEnd);
    }
    return first < range.toUtcMilliseconds && last >= range.fromUtcMilliseconds;
}

EpisodeFinder::EpisodeFinder(const EpisodeQuery& query, SavedHistory history)
    : query_(query), range_{millis(query.from), millis(query.to)}, history_(std::move(history)), gaps_(history_.gaps) {}

void EpisodeFinder::add(const EpisodeEvent& event) {
    const detection::EventType type = event.anomaly.type;
    const std::int64_t occurred = event.anomaly.occurredUtcMilliseconds;
    if (event.anomaly.state == EventState::Occurred) {
        // A single moment, without ticks of its own.
        const PageCursor position{occurred, event.anomaly.id};
        if (isInRange({occurred, occurred + 1}) && canBeOnPage(position)) {
            keep({.position = position, .ticks = {{.type = type, .started = event}, gaps_}});
        }
        return;
    }
    std::optional<EpisodeEvent> started;
    if (const auto open = open_.find(type); open != open_.end()) {
        started = open->second;
        open_.erase(open);
    }
    if (event.anomaly.state == EventState::Started) {
        // A generation starts an episode again only after it stopped, so one still open is of an earlier generation.
        if (started) keepUnended(*started, event);
        open_.emplace(type, event);
    } else if (started && isEveryEventSaved(started->anomaly.id, event.anomaly.id)) {
        // A generation stops only an episode it started, whatever the times of the two.
        keepObserved(*started, event);
    } else {
        // Another Started event can have been deleted between them. Events are deleted in order of time, which
        // leaves an earlier one only after the clock was set back.
        if (started) keepUnended(*started, event);
        keepUnstarted(event);
    }
    latest_.insert_or_assign(type, occurred);
}

bool EpisodeFinder::isEveryEventSaved(std::int64_t fromId, std::int64_t toId) const {
    const auto& deleted = history_.eventsBeforeDeleted;
    const auto next = std::ranges::lower_bound(deleted, fromId);
    return next == deleted.end() || *next >= toId;
}

void EpisodeFinder::keepObserved(const EpisodeEvent& started, const EpisodeEvent& stopped) {
    const std::int64_t start = started.anomaly.occurredUtcMilliseconds;
    const std::int64_t end = stopped.anomaly.occurredUtcMilliseconds;
    const PageCursor position{start, started.anomaly.id};
    // After the clock was set back, only the ticks tell how late it got before that.
    const bool isOverlapUnsure = end <= start;
    if (!canBeOnPage(position) || (!isOverlapUnsure && !isInRange({start, end}))) return;
    keep({.stopped = stopped, .position = position,
        .ticks = {{.type = started.anomaly.type, .end = EpisodeEnd::Observed,
            .span = {std::min(start, end), std::max(start, stopped.anomaly.observedUtcMilliseconds) + SAVE_DELAY_MILLISECONDS},
            .started = started, .next = stopped, .lastTickId = stopped.tickId,
            .lastTickUtcMilliseconds = stopped.anomaly.observedUtcMilliseconds, .isEveryEventSaved = true}, gaps_},
        .isOverlapUnsure = isOverlapUnsure});
}

void EpisodeFinder::keepUnstarted(const EpisodeEvent& stopped) {
    const std::int64_t end = stopped.anomaly.occurredUtcMilliseconds;
    // It held from before the oldest history saved since its type's previous event and since its generation began.
    std::int64_t from = history_.firstUtcMilliseconds.value_or(end);
    if (const auto latest = latest_.find(stopped.anomaly.type); latest != latest_.end()) from = std::max(from, latest->second);
    if (const auto beginning = gaps_.findBeginning(end)) from = std::max(from, *beginning);
    const PageCursor position{INT64_MIN, stopped.anomaly.id};
    if (!isInRange({std::min(from, end), end}) || !canBeOnPage(position)) return;
    keep({.stopped = stopped, .position = position,
        .ticks = {{.type = stopped.anomaly.type, .end = EpisodeEnd::Observed,
            .span = {history_.firstTickUtcMilliseconds.value_or(end), stopped.anomaly.observedUtcMilliseconds + SAVE_DELAY_MILLISECONDS},
            .next = stopped, .lastTickId = stopped.tickId}, gaps_}});
}

void EpisodeFinder::keepUnstarted(const LiveEpisode& live) {
    const TimeSpan span{std::max(live.startedUtcMilliseconds, history_.firstUtcMilliseconds.value_or(INT64_MIN)), INT64_MAX};
    // After the others without a start. There is one of each type at most.
    const PageCursor position{INT64_MIN, INT64_MAX - static_cast<std::int64_t>(live.type)};
    if (!isInRange(span) || !canBeOnPage(position)) return;
    keep({.position = position, .ticks = {{.type = live.type, .end = EpisodeEnd::InProgress, .span = span,
        .lastTickId = history_.lastTickId}, gaps_}});
}

void EpisodeFinder::keepUnended(const EpisodeEvent& started, const std::optional<EpisodeEvent>& next) {
    const std::int64_t start = started.anomaly.occurredUtcMilliseconds;
    const PageCursor position{start, started.anomaly.id};
    if (start >= range_.toUtcMilliseconds || !canBeOnPage(position)) return;
    TimeSpan span{start, INT64_MAX};
    // After the clock was set back, a later event says nothing about when this one's generation ended.
    std::int64_t nextOccurred = INT64_MAX;
    if (next && next->anomaly.occurredUtcMilliseconds > start) {
        nextOccurred = next->anomaly.occurredUtcMilliseconds;
        span.toUtcMilliseconds = next->anomaly.observedUtcMilliseconds + SAVE_DELAY_MILLISECONDS;
    }
    std::optional<std::int64_t> generationEnd;
    if (const TimeSpan* gap = gaps_.findEnd(start, nextOccurred)) {
        // Far enough to see that the gap follows the episode's ticks.
        span.toUtcMilliseconds = std::min(span.toUtcMilliseconds, gap->toUtcMilliseconds + TICK_BLOCK_LENGTH.count());
        // A gap starts at the last tick before it.
        if (!gaps_.hasSuspension(start, gap->fromUtcMilliseconds + 1)) generationEnd = gap->fromUtcMilliseconds;
    }
    keep({.position = position,
        .ticks = {{.type = started.anomaly.type, .end = EpisodeEnd::NotObserved, .span = span, .started = started, .next = next,
            .lastTickId = next ? next->tickId : history_.lastTickId,
            .lastTickUtcMilliseconds = next ? std::optional(next->anomaly.observedUtcMilliseconds) : history_.lastTickUtcMilliseconds,
            .isEveryEventSaved = isEveryEventSaved(started.anomaly.id, next ? next->anomaly.id : INT64_MAX)}, gaps_},
        .generationEnd = generationEnd, .isOverlapUnsure = start < range_.fromUtcMilliseconds});
}

bool EpisodeFinder::canBeOnPage(const PageCursor& position) const {
    return (!query_.after || orderOf(position) > orderOf(*query_.after)) && (!lastOnPage_ || orderOf(position) <= orderOf(*lastOnPage_));
}

bool EpisodeFinder::isInRange(const TimeSpan& span) const {
    return span.fromUtcMilliseconds < range_.toUtcMilliseconds
        && (span.fromUtcMilliseconds >= range_.fromUtcMilliseconds || span.toUtcMilliseconds > range_.fromUtcMilliseconds);
}

void EpisodeFinder::keep(FoundEpisode episode) {
    if (episode.isOverlapUnsure) {
        unsure_.push_back(std::move(episode));
        return;
    }
    found_.push_back(std::move(episode));
    const auto limit = static_cast<std::size_t>(std::max<std::int64_t>(query_.limit, 1));
    // Not at every one past the limit, as finding the last one on the page looks at all.
    if (found_.size() < 2 * limit) return;
    const auto last = found_.begin() + static_cast<std::ptrdiff_t>(limit) - 1;
    std::ranges::nth_element(found_, last, {}, positionOf);
    lastOnPage_ = last->position;
    found_.erase(std::next(last), found_.end());
}

std::vector<FoundEpisode> EpisodeFinder::finish(const LiveSightings& live) {
    for (const LiveEpisode& episode : live.before.saved) {
        const bool isSelected = query_.types.empty() || std::ranges::find(query_.types, episode.type) != query_.types.end();
        const auto latest = latest_.find(episode.type);
        // Its Started event was saved, so when it is not among the events, it was deleted since.
        if (isSelected && (latest == latest_.end() || latest->second < episode.startedUtcMilliseconds)) keepUnstarted(episode);
    }
    for (const auto& [type, started] : open_) {
        const std::int64_t start = started.anomaly.occurredUtcMilliseconds;
        // An episode that was in progress when the events were read is in one of these: it takes several sampling
        // passes to start one and end it again.
        const bool isLive = std::ranges::any_of(
            std::initializer_list<const std::vector<LiveEpisode>*>{&live.before.saved, &live.before.beingSaved, &live.after.saved, &live.after.beingSaved},
            [&](const std::vector<LiveEpisode>* episodes) {
                return std::ranges::any_of(*episodes, [&](const LiveEpisode& episode) {
                    return episode.type == started.anomaly.type && episode.startedUtcMilliseconds == start;
                });
            });
        if (!isLive) {
            keepUnended(started, std::nullopt);
            continue;
        }
        // After the clock was set back, it goes on at times before its start.
        const TimeSpan span{std::min(start, history_.lastTickUtcMilliseconds.value_or(start)), INT64_MAX};
        const PageCursor position{start, started.anomaly.id};
        if (!isInRange(span) || !canBeOnPage(position)) continue;
        keep({.position = position, .ticks = {{.type = type, .end = EpisodeEnd::InProgress,
            .span = {start, INT64_MAX}, .started = started, .lastTickId = history_.lastTickId,
            .lastTickUtcMilliseconds = history_.lastTickUtcMilliseconds}, gaps_}});
    }
    open_.clear();
    std::ranges::move(unsure_, std::back_inserter(found_));
    unsure_.clear();
    std::ranges::sort(found_, {}, positionOf);
    return std::move(found_);
}

void readEpisodeTicks(std::span<FoundEpisode* const> episodes, const TickSource& source,
    std::optional<std::int64_t> firstTickUtcMilliseconds) {
    std::vector<TimeSpan> spans;
    for (const FoundEpisode* episode : episodes) spans.push_back(episode->ticks.bounds().span);
    spans = mergeSpans(std::move(spans));
    if (spans.empty() || !firstTickUtcMilliseconds) return;
    EpisodeTickSorter sorter(episodes);
    source(spans, false, [&sorter](const EpisodeTick& tick) { sorter.add(tick); });
    std::vector<FoundEpisode*> incomplete;
    for (FoundEpisode* episode : episodes) {
        if (episode->ticks.bounds().lastTickId == 0) continue; // A single moment, without ticks.
        episode->ticks.finish();
        if (!episode->ticks.isComplete(*firstTickUtcMilliseconds)) incomplete.push_back(episode);
    }
    // The clock was set back during these.
    const std::vector<TimeSpan> guessed = guessSpans(incomplete);
    // Of a long episode that is everything, which is read below.
    if (!guessed.empty() && guessed.front().fromUtcMilliseconds > *firstTickUtcMilliseconds) {
        incomplete = readAgainWithin(guessed, incomplete, source, *firstTickUtcMilliseconds);
    }
    // The ticks still missing can be anywhere, or deleted.
    if (!incomplete.empty()) {
        static_cast<void>(readAgainWithin({{*firstTickUtcMilliseconds, INT64_MAX}}, incomplete, source, *firstTickUtcMilliseconds));
    }
    leaveOutLaterOwners(episodes, source);
}

}  // namespace sentinel::storage
