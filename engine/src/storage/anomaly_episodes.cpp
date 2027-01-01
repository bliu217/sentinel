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
    const double percent = detection::measureUsagePercent(type_, sample);
    if (!peak_ || percent > peak_->percent) peak_ = EpisodePeak{percent, utcMilliseconds};
}

void EpisodeFinder::add(const EpisodeEvent& event) {
    const std::int64_t occurred = event.occurredUtcMilliseconds;
    if (event.state == EventState::Occurred) {
        keep({.type = event.type, .started = event, .end = EpisodeEnd::Observed, .position = {occurred, event.id},
            .ticks = {event.type, {occurred, occurred}}});
    } else if (event.state == EventState::Started) {
        open_.insert_or_assign(event.type, event);
    } else if (const auto open = open_.find(event.type); open != open_.end()) {
        const EpisodeEvent started = open->second;
        open_.erase(open);
        keep({.type = event.type, .started = started, .stopped = event, .end = EpisodeEnd::Observed,
            .position = {started.occurredUtcMilliseconds, started.id},
            .ticks = {event.type, {started.occurredUtcMilliseconds, occurred}}});
    }
}

void EpisodeFinder::keep(FoundEpisode episode) {
    if (query_.after && orderOf(episode.position) <= orderOf(*query_.after)) return;
    const TimeSpan& span = episode.ticks.span();
    const bool startsInRange = span.fromUtcMilliseconds >= millis(query_.from);
    if (span.fromUtcMilliseconds >= millis(query_.to)) return;
    if (!startsInRange && span.toUtcMilliseconds <= millis(query_.from)) return;
    found_.push_back(std::move(episode));
}

std::vector<FoundEpisode> EpisodeFinder::finish() {
    std::ranges::sort(found_, {}, [](const FoundEpisode& episode) { return orderOf(episode.position); });
    return std::move(found_);
}

}  // namespace sentinel::storage
