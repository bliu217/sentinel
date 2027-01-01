#include "storage/anomaly_episodes.h"

#include <algorithm>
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

EpisodeFinder::EpisodeFinder(const EpisodeQuery& query, const std::vector<MonitoringGap>& gaps) : query_(query) {
    for (const MonitoringGap& gap : gaps) {
        (gap.cause == GapCause::Suspension ? suspensions_ : generationGaps_).push_back({millis(gap.start), millis(gap.end)});
    }
}

void EpisodeFinder::add(const EpisodeEvent& event) {
    const std::int64_t occurred = event.occurredUtcMilliseconds;
    if (event.state == EventState::Occurred) {
        keep({.type = event.type, .started = event, .end = EpisodeEnd::Observed, .position = {occurred, event.id},
            .ticks = {event.type, {occurred, occurred}, EpisodeEnd::Observed}});
    } else if (event.state == EventState::Started) {
        // A generation starts an episode again only after it stopped, so an open one is of an earlier generation.
        if (const auto open = open_.find(event.type); open != open_.end()) keepUnended(open->second, occurred);
        open_.insert_or_assign(event.type, event);
    } else if (const auto open = open_.find(event.type); open != open_.end()) {
        const EpisodeEvent started = open->second;
        open_.erase(open);
        keep({.type = event.type, .started = started, .stopped = event, .end = EpisodeEnd::Observed,
            .position = {started.occurredUtcMilliseconds, started.id},
            .ticks = {event.type, {started.occurredUtcMilliseconds, occurred}, EpisodeEnd::Observed}});
    }
}

void EpisodeFinder::keepUnended(const EpisodeEvent& started, std::int64_t nextUtcMilliseconds) {
    const std::int64_t start = started.occurredUtcMilliseconds;
    std::int64_t end = nextUtcMilliseconds;
    std::optional<std::int64_t> generationEnd;
    const auto gap = std::ranges::lower_bound(generationGaps_, start, {}, &TimeSpan::fromUtcMilliseconds);
    if (gap != generationGaps_.end() && gap->fromUtcMilliseconds < end) {
        // A gap starts at the last tick before it.
        end = gap->fromUtcMilliseconds + 1;
        const auto suspension = std::ranges::lower_bound(suspensions_, start, {}, &TimeSpan::fromUtcMilliseconds);
        if (suspension == suspensions_.end() || suspension->fromUtcMilliseconds >= end) generationEnd = gap->fromUtcMilliseconds;
    }
    const std::int64_t from = millis(query_.from);
    keep({.type = started.type, .started = started, .end = EpisodeEnd::NotObserved, .position = {start, started.id},
        .ticks = {started.type, {start, end}, EpisodeEnd::NotObserved}, .generationEnd = generationEnd,
        .isOverlapUnsure = start < from});
}

void EpisodeFinder::keep(FoundEpisode episode) {
    if (query_.after && orderOf(episode.position) <= orderOf(*query_.after)) return;
    const TimeSpan& span = episode.ticks.span();
    const bool startsInRange = span.fromUtcMilliseconds >= millis(query_.from);
    if (span.fromUtcMilliseconds >= millis(query_.to)) return;
    if (!startsInRange && span.toUtcMilliseconds <= millis(query_.from)) return;
    found_.push_back(std::move(episode));
}

std::vector<FoundEpisode> EpisodeFinder::finish(const std::vector<LiveEpisode>& live) {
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
