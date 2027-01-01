#include "storage/anomaly_episodes.h"

#include <algorithm>
#include <iterator>
#include <utility>

namespace sentinel::storage {
namespace {

using detection::EventState;

[[nodiscard]] std::int64_t millis(std::chrono::system_clock::time_point time) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
}

[[nodiscard]] std::pair<std::int64_t, std::int64_t> orderOf(const PageCursor& position) {
    return {position.utcMilliseconds, position.id};
}

}  // namespace

void EpisodeTicks::add(std::int64_t utcMilliseconds, const telemetry::SystemSample& sample) {
    if (lowCount_ == detection::CONFIRMATION_SAMPLES) return;
    const double percent = detection::measureUsagePercent(type_, sample);
    if (end_ == EpisodeEnd::NotObserved) {
        if (detection::isHighUsage(type_, percent)) {
            lowCount_ = 0;
        } else {
            if (lowCount_ == 0) lastHeldBeforeLow_ = lastHeld_;
            if (++lowCount_ == detection::CONFIRMATION_SAMPLES) {
                // No Stopped event was saved, so these are of a later generation.
                lastHeld_ = lastHeldBeforeLow_;
                if (!lastHeld_) peak_.reset();
                return;
            }
        }
    }
    if (end_ != EpisodeEnd::Observed) lastHeld_ = utcMilliseconds;
    if (!peak_ || percent > peak_->percent) peak_ = EpisodePeak{percent, utcMilliseconds};
}

EpisodeFinder::EpisodeFinder(const EpisodeQuery& query, const std::vector<MonitoringGap>& gaps,
    std::optional<std::int64_t> firstTick)
    : query_(query), firstTick_(firstTick) {
    for (const MonitoringGap& gap : gaps) {
        (gap.cause == GapCause::Suspension ? suspensions_ : generationGaps_).push_back({millis(gap.start), millis(gap.end)});
    }
}

void EpisodeFinder::add(const EpisodeEvent& event) {
    const std::int64_t occurred = event.occurredUtcMilliseconds;
    if (event.state == EventState::Occurred) {
        keep({.type = event.type, .started = event, .end = EpisodeEnd::Observed, .position = {occurred, event.id},
            .ticks = {event.type, {occurred, occurred}, EpisodeEnd::Observed}});
        return;
    }
    std::optional<EpisodeEvent> started;
    if (const auto open = open_.find(event.type); open != open_.end()) {
        started = open->second;
        open_.erase(open);
    }
    if (event.state == EventState::Started) {
        // A generation starts an episode again only after it stopped, so one still open is of an earlier generation.
        if (started) keepUnended(*started, occurred);
        open_.emplace(event.type, event);
    } else if (started && findGenerationGap(started->occurredUtcMilliseconds, occurred) == nullptr) {
        const std::int64_t start = started->occurredUtcMilliseconds;
        keep({.type = event.type, .started = started, .stopped = event, .end = EpisodeEnd::Observed,
            .position = {start, started->id}, .ticks = {event.type, {start, occurred}, EpisodeEnd::Observed}});
    } else {
        // Events are deleted oldest first, so usually nothing of an earlier episode is left.
        if (started) keepUnended(*started, occurred);
        keepUnstarted(event);
    }
    latest_.insert_or_assign(event.type, occurred);
}

const TimeSpan* EpisodeFinder::findGenerationGap(std::int64_t fromUtcMilliseconds, std::int64_t toUtcMilliseconds) const {
    const auto gap = std::ranges::lower_bound(generationGaps_, fromUtcMilliseconds, {}, &TimeSpan::fromUtcMilliseconds);
    return gap != generationGaps_.end() && gap->fromUtcMilliseconds < toUtcMilliseconds ? &*gap : nullptr;
}

void EpisodeFinder::keepUnstarted(const EpisodeEvent& stopped) {
    const std::int64_t end = stopped.occurredUtcMilliseconds;
    // It held from before the oldest tick saved since its type's previous event and since its generation began.
    std::int64_t from = firstTick_.value_or(end);
    if (const auto latest = latest_.find(stopped.type); latest != latest_.end()) from = std::max(from, latest->second);
    const auto later = std::ranges::lower_bound(generationGaps_, end, {}, &TimeSpan::fromUtcMilliseconds);
    if (later != generationGaps_.begin()) from = std::max(from, std::prev(later)->toUtcMilliseconds);
    keep({.type = stopped.type, .stopped = stopped, .end = EpisodeEnd::Observed, .position = {INT64_MIN, stopped.id},
        .ticks = {stopped.type, {std::min(from, end), end}, EpisodeEnd::Observed}});
}

void EpisodeFinder::keepUnstarted(const LiveEpisode& live) {
    const std::int64_t from = std::max(live.startedUtcMilliseconds, firstTick_.value_or(INT64_MIN));
    // After the others without a start. There is one of each type at most.
    const std::int64_t place = INT64_MAX - static_cast<std::int64_t>(live.type);
    keep({.type = live.type, .end = EpisodeEnd::InProgress, .position = {INT64_MIN, place},
        .ticks = {live.type, {from, INT64_MAX}, EpisodeEnd::InProgress}});
}

void EpisodeFinder::keepUnended(const EpisodeEvent& started, std::int64_t nextUtcMilliseconds) {
    const std::int64_t start = started.occurredUtcMilliseconds;
    // After the clock went back, a later event says nothing about when this one's generation ended.
    std::int64_t end = nextUtcMilliseconds > start ? nextUtcMilliseconds : INT64_MAX;
    std::optional<std::int64_t> generationEnd;
    if (const TimeSpan* gap = findGenerationGap(start, end)) {
        // A gap starts at the last tick before it.
        end = gap->fromUtcMilliseconds + 1;
        const auto suspension = std::ranges::lower_bound(suspensions_, start, {}, &TimeSpan::fromUtcMilliseconds);
        if (suspension == suspensions_.end() || suspension->fromUtcMilliseconds >= end) generationEnd = gap->fromUtcMilliseconds;
    }
    keep({.type = started.type, .started = started, .end = EpisodeEnd::NotObserved, .position = {start, started.id},
        .ticks = {started.type, {start, end}, EpisodeEnd::NotObserved}, .generationEnd = generationEnd,
        .isOverlapUnsure = start < millis(query_.from)});
}

void EpisodeFinder::keep(FoundEpisode episode) {
    if (query_.after && orderOf(episode.position) <= orderOf(*query_.after)) return;
    const TimeSpan& span = episode.ticks.span();
    const bool startsInRange = span.fromUtcMilliseconds >= millis(query_.from);
    if (span.fromUtcMilliseconds >= millis(query_.to)) return;
    if (!startsInRange && span.toUtcMilliseconds <= millis(query_.from)) return;
    found_.push_back(std::move(episode));
}

std::vector<FoundEpisode> EpisodeFinder::finish(const std::vector<LiveEpisode>& live, const std::vector<LiveEpisode>& savedLive) {
    for (const LiveEpisode& episode : savedLive) {
        const bool isSelected = query_.types.empty() || std::ranges::find(query_.types, episode.type) != query_.types.end();
        const auto latest = latest_.find(episode.type);
        // Its Started event was saved, so when it is not among the events, it was deleted since.
        if (isSelected && (latest == latest_.end() || latest->second < episode.startedUtcMilliseconds)) keepUnstarted(episode);
    }
    for (const auto& [type, started] : open_) {
        const std::int64_t start = started.occurredUtcMilliseconds;
        const bool isLive = std::ranges::any_of(live, [&](const LiveEpisode& episode) {
            return episode.type == type && episode.startedUtcMilliseconds == start;
        });
        if (isLive) {
            keep({.type = type, .started = started, .end = EpisodeEnd::InProgress, .position = {start, started.id},
                .ticks = {type, {start, INT64_MAX}, EpisodeEnd::InProgress}});
        } else {
            keepUnended(started, INT64_MAX);
        }
    }
    open_.clear();
    std::ranges::sort(found_, {}, [](const FoundEpisode& episode) { return orderOf(episode.position); });
    return std::move(found_);
}

}  // namespace sentinel::storage
