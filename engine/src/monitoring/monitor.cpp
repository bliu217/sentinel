#include "sentinel/monitoring/monitor.h"

#include "diagnostic_log.h"
#include "runtime_inputs.h"
#include "sentinel/detection/anomaly_detector.h"
#include "sentinel/telemetry/process_collector.h"

#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <random>
#include <system_error>
#include <utility>

namespace sentinel::monitoring {
namespace {

using SteadyClock = std::chrono::steady_clock;
using UtcClock = std::chrono::system_clock;
constexpr std::size_t DIAGNOSTIC_LIMIT = 64;
constexpr std::size_t MESSAGE_LIMIT = 2048;
constexpr std::chrono::seconds STABLE_INTERVAL{60};
constexpr std::chrono::seconds COVERAGE_INTERVAL{60};
constexpr std::chrono::hours RETENTION_INTERVAL{1};
/** The time between two steps of packing while there is more to pack: one between two sampling passes. */
constexpr std::chrono::seconds PACKING_INTERVAL{1};
/** The time until packing looks for more once it found nothing to pack. New ticks fill a block in 5 minutes. */
constexpr std::chrono::minutes PACKING_IDLE_INTERVAL{1};
/** The longest a step of packing may take before it gives up, apart from its last commit. */
constexpr std::chrono::milliseconds PACKING_STEP_LIMIT{250};
/**
 * After a step, packing rests at least this many times as long as the step took, so that a slow disk is
 * not kept busy with it.
 */
constexpr int PACKING_REST_FACTOR = 10;
/** The longest wait between two attempts while every attempt fails. */
constexpr std::chrono::minutes PACKING_RETRY_LIMIT{10};
/** How often the same failure of maintenance that is tried again and again is reported. */
constexpr std::chrono::hours REPEATED_FAILURE_INTERVAL{24};
/**
 * The longest sampling waits for a resume after a suspend, in awake time. Windows suspends within
 * seconds of announcing it and announces the resume within seconds of waking, so reaching this
 * means a resume was lost or the suspend never happened.
 */
constexpr std::chrono::minutes SUSPENSION_WAIT_LIMIT{1};
constexpr std::uint64_t BYTES_PER_MIB = 1024 * 1024;
constexpr std::chrono::seconds RECOVERY_DELAYS[]{std::chrono::seconds(1),
    std::chrono::seconds(2), std::chrono::seconds(4)};

[[nodiscard]] std::int64_t toMilliseconds(UtcClock::time_point time) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
}

[[nodiscard]] std::string createOwnerId() {
    std::random_device random;
    std::string result;
    constexpr char DIGITS[] = "0123456789abcdef";
    for (int index = 0; index < 32; ++index) result += DIGITS[random() & 15];
    return result;
}

[[nodiscard]] std::string operationName(telemetry::CollectionOperation operation) {
    switch (operation) {
    case telemetry::CollectionOperation::GetSystemTimes: return "GetSystemTimes";
    case telemetry::CollectionOperation::GlobalMemoryStatusEx: return "GlobalMemoryStatusEx";
    case telemetry::CollectionOperation::ReadProcessList: return "NtQuerySystemInformation";
    default: return "collect";
    }
}

class WindowsEngine final : public detail::MonitoringEngine {
public:
    WindowsEngine(const MonitoringConfig& config, const std::filesystem::path& databasePath)
        : database_(databasePath, config.maxDatabaseSizeMiB * BYTES_PER_MIB),
          retention_(database_, config.retentionPeriod), maintainer_(database_) {}
    [[nodiscard]] detail::SamplingPass collect() override {
        return {system_.collectDetailed(), processes_.collectDetailed()};
    }
    [[nodiscard]] storage::WriteResult save(const detail::PendingTick& tick) override {
        return database_.saveTick(tick.identity, tick.utc, tick.system, tick.processes, tick.anomalies, tick.gap);
    }
    void applyRetention(UtcClock::time_point now) override { retention_.apply(now); }
    [[nodiscard]] bool maintainHistory(UtcClock::time_point now, const std::function<bool()>& shouldStop) override {
        return maintainer_.step(now, shouldStop);
    }
    [[nodiscard]] std::optional<storage::MaintenanceFailure> takeSummaryFailure() override { return database_.takeSummaryFailure(); }
    void recordOwnerStart(UtcClock::time_point now) override { database_.recordOwnerStart(now); }
    void recordCleanStop(UtcClock::time_point now) override { database_.recordCleanStop(now); }
private:
    storage::SQLiteStore database_;
    storage::RetentionManager retention_;
    storage::HistoryMaintainer maintainer_;
    telemetry::SystemCollector system_;
    telemetry::ProcessCollector processes_;
};

void retainDiagnostic(MonitoringStatus& status, Diagnostic diagnostic) {
    if (status.diagnostics.size() == DIAGNOSTIC_LIMIT) status.diagnostics.erase(status.diagnostics.begin());
    status.diagnostics.push_back(std::move(diagnostic));
}

}  // namespace

std::unique_ptr<detail::MonitoringEngine> detail::createWindowsEngine(
    const MonitoringConfig& config, const std::filesystem::path& databasePath) {
    return std::make_unique<WindowsEngine>(config, databasePath);
}

struct Monitor::Impl {
    MonitoringConfig config;
    std::filesystem::path logPath;
    detail::RuntimeInputs inputs;
    mutable std::mutex statusMutex;
    std::mutex pollMutex;
    /** Guards `trackedProcessGroups`, and only while they are copied. */
    std::mutex trackedMutex;
    std::vector<std::wstring> trackedProcessGroups;
    MonitoringStatus status;
    std::unique_ptr<detail::MonitoringEngine> engine;
    detection::AnomalyDetector detector;
    std::optional<detail::PendingTick> pending;
    /** The episodes that `pending` starts in this generation. Guarded by `statusMutex`. */
    std::vector<EpisodeInProgress> episodesBeingSaved;
    std::optional<SteadyClock::time_point> successfulSince;
    std::optional<SteadyClock::time_point> gapStarted;
    std::optional<SteadyClock::time_point> lastCoverageReport;
    SteadyClock::time_point nextWork{};
    SteadyClock::time_point nextRetention{};
    SteadyClock::time_point nextPacking{};
    /** How many steps of packing failed since one did not. */
    int packingFailureCount{};
    /** The operations and errors `reportUnlessRepeated` reported in the last REPEATED_FAILURE_INTERVAL, and when. */
    std::map<std::pair<std::string, std::string>, SteadyClock::time_point> reportedFailures;
    /** Set while `run` runs, so that packing gives way to a stop. */
    std::stop_token stopRequest;
    std::uint64_t tickNumber{};
    std::uint64_t sequence{};
    bool hasStarted{false};
    bool allowRecoveryBaseline{false};
    /** Whether this owner's start, with the downtime before it, has been recorded in the database. */
    bool hasRecordedOwnerStart{false};
    /** Persistence failed since the last tick was saved, so the next new tick ends a recovery gap. */
    bool hasRecoveryGap{false};
    /** The latest saved tick of this owner, or its recorded start before any. */
    std::optional<UtcClock::time_point> lastSavedUtc;
    /** The machine resumed since the last tick was saved, so the next new tick ends a suspension gap. */
    bool hasSuspensionGap{false};
    /** Guards the power state, which power notifications change from a thread of their own. */
    std::mutex powerMutex;
    /** A suspend was announced and its resume has not arrived: sampling waits for it, within a limit. */
    bool isSuspended{false};
    /** Awake time at which sampling began waiting for the resume of the current suspend. */
    std::optional<SteadyClock::time_point> suspendedSinceAwake;
    /** A resume arrived that sampling has not yet acted on. */
    bool hasResumed{false};
    /** Counts power notifications, so a sampling pass can tell that one arrived while it ran. */
    std::uint64_t powerNotificationCount{};
    /** How many power notifications sampling has acted on. */
    std::uint64_t appliedPowerNotificationCount{};
    /** Declared last so it ends, and stops calling into this object, before anything else is destroyed. */
    detail::PowerSubscription powerSubscription;

    Impl(MonitoringConfig value, std::filesystem::path log, detail::RuntimeInputs runtime)
        : config(std::move(value)), logPath(std::move(log)), inputs(std::move(runtime)) {
        config.validate();
        trackedProcessGroups = config.trackedProcessGroups;
        if (!inputs.createEngine || !inputs.steadyNow || !inputs.utcNow || !inputs.subscribePower || !inputs.awakeNow) {
            throw std::invalid_argument("Monitoring requires engine, clock, and power inputs");
        }
        status.ownerId = createOwnerId();
        try {
            powerSubscription = inputs.subscribePower([this](detail::PowerEvent event) { notifyPower(event); });
        } catch (const std::system_error& error) {
            report("power", "subscribe", error.what(), error.code().value(), true);
        }
    }

    /**
     * Called from the power notification's thread; sampling acts on it at its next poll. A resume
     * counts even when its suspend was missed: the machine slept since the last tick either way.
     */
    void notifyPower(detail::PowerEvent event) {
        const std::lock_guard lock(powerMutex);
        ++powerNotificationCount;
        if (event == detail::PowerEvent::Suspend) {
            if (!std::exchange(isSuspended, true)) suspendedSinceAwake.reset();
        } else {
            isSuspended = false;
            hasResumed = true;
        }
    }

    /**
     * Act on the power notifications that arrived since the last poll. After a resume, or once a
     * suspend has waited SUSPENSION_WAIT_LIMIT of awake time for one, the time since the last tick
     * is neither a sampling delay nor unexplained: the next new tick ends a suspension gap instead.
     */
    void applyPowerNotifications() {
        bool hasResume = false;
        bool isResumeOverdue = false;
        {
            const std::lock_guard lock(powerMutex);
            appliedPowerNotificationCount = powerNotificationCount;
            hasResume = std::exchange(hasResumed, false);
            if (isSuspended) {
                const SteadyClock::time_point awake = inputs.awakeNow();
                if (!suspendedSinceAwake) suspendedSinceAwake = awake;
                isResumeOverdue = awake - *suspendedSinceAwake >= SUSPENSION_WAIT_LIMIT;
                if (isResumeOverdue) isSuspended = false;
            }
        }
        if (hasResume) {
            endSuspension();
            report("power", "resume", "Machine resumed from suspension; the time asleep is a monitoring gap, not a sampling delay");
        }
        if (isResumeOverdue) {
            endSuspension();
            report("power", "await resume", "No resume arrived within a minute of awake time after a suspend; "
                "sampling continues and the time since the last tick is a suspension gap", std::nullopt, true);
        }
    }

    void endSuspension() {
        detector.forgetPreviousSampleTime();
        hasSuspensionGap = true;
    }

    /** Whether a suspend was announced and sampling is waiting for its resume. */
    [[nodiscard]] bool isAwaitingResume() {
        const std::lock_guard lock(powerMutex);
        return isSuspended;
    }

    /**
     * Whether a power notification arrived since sampling last acted on them. A pass it overlaps
     * may span a sleep, so its timing would be read as lateness and its tick would start the gap late.
     */
    [[nodiscard]] bool hasPowerNotificationSinceApplied() {
        const std::lock_guard lock(powerMutex);
        return powerNotificationCount != appliedPowerNotificationCount;
    }

    void report(std::string source, std::string operation, std::string message,
        std::optional<std::int64_t> code = std::nullopt, bool isFailure = false) {
        Diagnostic diagnostic{toMilliseconds(inputs.utcNow()), std::move(source), std::move(operation),
            message.substr(0, MESSAGE_LIMIT), code, status.generation};
        {
            const std::lock_guard lock(statusMutex);
            if (isFailure) status.health.lastFailure = diagnostic;
            retainDiagnostic(status, diagnostic);
        }
        try {
            detail::appendDiagnostic(logPath, diagnostic);
        } catch (const std::exception& error) {
            const std::lock_guard lock(statusMutex);
            if (!status.health.hasLoggingFailure) {
                retainDiagnostic(status, {diagnostic.utcMs, "logging", "append/rotate",
                    std::string(error.what()).substr(0, MESSAGE_LIMIT), {}, status.generation});
            }
            status.health.hasLoggingFailure = true;
        }
    }

    void updateSource(SourceHealth& source, const telemetry::CollectionReport& report, bool hasSample) {
        source.report = report;
        if (report.operation != telemetry::CollectionOperation::None) {
            source.availability = Availability::Unavailable;
            ++source.consecutiveFailures;
            return;
        }
        source.consecutiveFailures = 0;
        source.availability = hasSample ? Availability::Available :
            (report.isBaseline ? Availability::Baseline : Availability::Unavailable);
        if (hasSample) source.lastSuccessUtcMs = toMilliseconds(report.attemptedAt);
    }

    void updateCollection(const detail::SamplingPass& pass) {
        {
            const std::lock_guard lock(statusMutex);
            updateSource(status.health.system, pass.system.report, pass.system.sample.has_value());
            updateSource(status.health.processes, pass.processes.report, pass.processes.sample.has_value());
        }
        if (pass.system.report.operation != telemetry::CollectionOperation::None) {
            report("system", operationName(pass.system.report.operation), "Collection failed",
                pass.system.report.errorCode, true);
        }
        if (pass.processes.report.operation != telemetry::CollectionOperation::None) {
            report("processes", operationName(pass.processes.report.operation), "Collection failed",
                pass.processes.report.errorCode, true);
        }
        const auto now = inputs.steadyNow();
        if (pass.processes.report.skipped != 0 &&
                (!lastCoverageReport || now - *lastCoverageReport >= COVERAGE_INTERVAL)) {
            lastCoverageReport = now;
            report("processes", "coverage", "Enumerated " + std::to_string(pass.processes.report.enumerated) +
                "; read " + std::to_string(pass.processes.report.read) + "; skipped " +
                std::to_string(pass.processes.report.skipped));
        }
    }

    /** The monitoring generation ended, and nobody will see its episodes end. The caller holds `statusMutex`. */
    void interruptEpisodes() {
        status.episodesInProgress.clear();
        episodesBeingSaved.clear();
    }

    void scheduleRecovery(const std::string& error, std::optional<int> code = {}) {
        engine.reset();
        successfulSince.reset();
        hasRecoveryGap = true;
        report("persistence", "save/open", error, code, true);
        const SteadyClock::time_point now = inputs.steadyNow();
        if (!gapStarted) gapStarted = now;
        {
            const std::lock_guard lock(statusMutex);
            if (!status.health.gapStartedUtcMs) status.health.gapStartedUtcMs = toMilliseconds(inputs.utcNow());
            if (status.health.recoveryAttempts == std::size(RECOVERY_DELAYS)) {
                status.health.state = MonitoringState::Failed;
                status.health.nextRecoveryUtcMs.reset();
                // No later generation will begin to say so, but this one is over.
                interruptEpisodes();
            } else {
                status.health.state = MonitoringState::Recovering;
                const std::chrono::seconds delay = RECOVERY_DELAYS[status.health.recoveryAttempts];
                nextWork = now + delay;
                status.health.nextRecoveryUtcMs = toMilliseconds(inputs.utcNow() + delay);
            }
        }
        report("recovery", "schedule", status.health.state == MonitoringState::Failed ?
            "Retry budget exhausted; explicit owner restart required" : "Collection paused until recovery attempt");
    }

    void publishPending() {
        const std::lock_guard lock(statusMutex);
        status.snapshot = SavedSnapshot{status.ownerId, pending->generation, ++sequence,
            toMilliseconds(pending->utc), pending->system, pending->processes};
        if (!lastSavedUtc || *lastSavedUtc < pending->utc) lastSavedUtc = pending->utc;
        // A pass replayed from an earlier generation cannot reopen an episode in this one.
        if (pending->generation == status.generation) trackEpisodes(pending->anomalies, pending->utc);
        episodesBeingSaved.clear();
        pending.reset();
    }

    [[nodiscard]] static EpisodeInProgress startEpisode(const detection::DetectionEvent& event, UtcClock::time_point tickUtc) {
        return {event.type, toMilliseconds(event.occurredAtUtc.value_or(tickUtc)), event.value};
    }

    /** Have readers know of the episodes that `pending` starts before the database does. */
    void announcePendingEpisodes() {
        const std::lock_guard lock(statusMutex);
        for (const attribution::AnomalyEvent& anomaly : pending->anomalies) {
            if (anomaly.detection.state != detection::EventState::Started) continue;
            episodesBeingSaved.push_back(startEpisode(anomaly.detection, pending->utc));
        }
    }

    void trackEpisodes(const std::vector<attribution::AnomalyEvent>& anomalies, UtcClock::time_point tickUtc) {
        std::vector<EpisodeInProgress>& episodes = status.episodesInProgress;
        for (const attribution::AnomalyEvent& anomaly : anomalies) {
            const detection::DetectionEvent& event = anomaly.detection;
            if (event.state == detection::EventState::Occurred) continue;
            std::erase_if(episodes, [&](const EpisodeInProgress& episode) { return episode.type == event.type; });
            if (event.state == detection::EventState::Started) {
                episodes.push_back(startEpisode(event, tickUtc));
            }
        }
    }

    [[nodiscard]] bool savePending() {
        const storage::WriteResult result = engine->save(*pending);
        reportSummaryFailure();
        if (result.outcome != storage::CommitOutcome::Committed) {
            scheduleRecovery((result.outcome == storage::CommitOutcome::Unresolved ?
                "Unresolved commit: " : "Uncommitted tick: ") + result.error, result.code);
            return false;
        }
        publishPending();
        if (!result.error.empty()) report("persistence", "reconcile", result.error, result.code, true);
        if (!result.maintenanceError.empty()) {
            report("persistence", "maintenance", result.maintenanceError, result.maintenanceCode, true);
        }
        return true;
    }

    void finishSuccessfulPass() {
        const SteadyClock::time_point now = inputs.steadyNow();
        bool hasRecovered = false;
        {
            const std::lock_guard lock(statusMutex);
            hasRecovered = status.health.state == MonitoringState::Recovering;
            if (hasRecovered && status.health.gapStartedUtcMs) {
                status.health.lastGapMilliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(now - *gapStarted).count();
                gapStarted.reset();
                status.health.gapStartedUtcMs.reset();
            }
            status.health.state = MonitoringState::Operating;
            status.health.nextRecoveryUtcMs.reset();
            if (!successfulSince) successfulSince = now;
            if (now - *successfulSince >= STABLE_INTERVAL) status.health.recoveryAttempts = 0;
        }
        if (hasRecovered) report("recovery", "complete", "New generation saved; gap ended; previous failure retained");
    }

    [[nodiscard]] std::vector<std::wstring> copyTrackedProcessGroups() {
        const std::lock_guard lock(trackedMutex);
        return trackedProcessGroups;
    }

    void collectPass() {
        const detail::SamplingPass pass = engine->collect();
        updateCollection(pass);
        const bool isRecoveryBaseline = std::exchange(allowRecoveryBaseline, false) &&
            (pass.system.report.isBaseline || pass.processes.report.isBaseline) &&
            pass.system.report.operation == telemetry::CollectionOperation::None &&
            pass.processes.report.operation == telemetry::CollectionOperation::None;
        detail::PendingTick tick;
        tick.identity = status.ownerId + ":" + std::to_string(++tickNumber);
        tick.generation = status.generation;
        tick.utc = inputs.utcNow();
        // A suspend or resume during this pass means it may span a sleep: it is discarded before the
        // detector sees it, and the next poll acts on the notification. Every time it was measured
        // at is earlier than this check, so a notification after it cannot concern this pass.
        if (hasPowerNotificationSinceApplied()) return;
        tick.system = pass.system.sample;
        if (pass.processes.sample) {
            tick.processes = telemetry::selectProcessGroups(telemetry::aggregateProcesses(*pass.processes.sample),
                config.topProcessGroupsPerMetric, copyTrackedProcessGroups());
        }
        if (tick.system) {
            const telemetry::SampleTime observedAt{tick.system->timestamp, tick.system->utcTimestamp};
            for (detection::DetectionEvent& event : detector.analyze(*tick.system)) {
                tick.anomalies.push_back(attribution::attachProcessContext(std::move(event), observedAt,
                    tick.processes ? &*tick.processes : nullptr));
            }
        }
        if (!tick.system && !tick.processes) {
            successfulSince.reset();
            if (status.health.state == MonitoringState::Recovering && !isRecoveryBaseline) {
                scheduleRecovery("Recovery produced no savable sampling pass");
            }
            return;
        }
        // The first new tick after a suspension or a persistence failure ends the gap since the last
        // saved one. A replayed tick from before the failure is saved first, so it never ends the gap.
        // When the machine also slept, the gap is a suspension: recovery accounts for seconds at most.
        const bool isEndingSuspensionGap = std::exchange(hasSuspensionGap, false);
        const bool isEndingRecoveryGap = std::exchange(hasRecoveryGap, false);
        if ((isEndingSuspensionGap || isEndingRecoveryGap) && lastSavedUtc && *lastSavedUtc < tick.utc) {
            tick.gap = storage::MonitoringGap{*lastSavedUtc, tick.utc,
                isEndingSuspensionGap ? storage::GapCause::Suspension : storage::GapCause::Recovery};
        }
        pending = std::move(tick);
        announcePendingEpisodes();
        if (savePending()) finishSuccessfulPass();
    }

    /** Prune now and schedule the next run. Throws so an engine that cannot prune at creation enters recovery. */
    void applyRetention(SteadyClock::time_point now) {
        nextRetention = now + RETENTION_INTERVAL;
        engine->applyRetention(inputs.utcNow());
        reportSummaryFailure();
    }

    /** Report that deleting ticks left some without a history summary. They still answer, so nothing else follows. */
    void reportSummaryFailure() {
        if (const auto failure = engine->takeSummaryFailure()) reportUnlessRepeated("summarizing", failure->error, failure->code);
    }

    /** Retention is maintenance: a failure is reported and retried later without recovery. */
    void applyPeriodicRetention(SteadyClock::time_point now) {
        try {
            applyRetention(now);
        } catch (const storage::SQLiteError& error) {
            report("persistence", "retention", error.what(), error.code(), true);
        } catch (const std::exception& error) {
            report("persistence", "retention", error.what(), std::nullopt, true);
        }
    }

    /**
     * Pack, shrink or summarize older history if it is due and there is time before the next sampling pass. This is
     * maintenance: a failure is reported and retried later without recovery, and a sampling pass, a
     * suspension and a stop all cut it short.
     */
    void maintainHistory(SteadyClock::time_point now) {
        if (!engine || status.health.state != MonitoringState::Operating || now < nextPacking) return;
        // What is left after a late or slow pass is for the next one.
        const SteadyClock::duration timeLeft = nextWork - now;
        if (timeLeft < config.sampleInterval / 2) return;
        // The other half is for the commit, which cannot be cut short.
        const SteadyClock::time_point deadline = now + std::min<SteadyClock::duration>(timeLeft / 2, PACKING_STEP_LIMIT);
        SteadyClock::duration rest{};
        try {
            const bool hasMore = engine->maintainHistory(inputs.utcNow(), [this, deadline] {
                return stopRequest.stop_requested() || inputs.steadyNow() >= deadline || hasPowerNotificationSinceApplied();
            });
            reportSummaryFailure();
            packingFailureCount = 0;
            rest = hasMore ? SteadyClock::duration(PACKING_INTERVAL) : PACKING_IDLE_INTERVAL;
        } catch (const storage::ShrinkFailure& error) {
            reportUnlessRepeated("shrinking", error.what(), error.code());
            rest = waitAfterPackingFailures(++packingFailureCount);
        } catch (const storage::SQLiteError& error) {
            reportUnlessRepeated("packing", error.what(), error.code());
            rest = waitAfterPackingFailures(++packingFailureCount);
        } catch (const std::exception& error) {
            reportUnlessRepeated("packing", error.what(), std::nullopt);
            rest = waitAfterPackingFailures(++packingFailureCount);
        }
        const SteadyClock::time_point finished = inputs.steadyNow();
        nextPacking = std::max(now + rest, finished + PACKING_REST_FACTOR * (finished - now));
    }

    /** Report that `operation`, which is tried again and again, failed, unless the same was reported lately. */
    void reportUnlessRepeated(const std::string& operation, const std::string& error, std::optional<int> code) {
        const SteadyClock::time_point now = inputs.steadyNow();
        std::erase_if(reportedFailures, [now](const auto& item) { return now - item.second >= REPEATED_FAILURE_INTERVAL; });
        if (reportedFailures.try_emplace({operation, error}, now).second) report("persistence", operation, error, code, true);
    }

    /** How long to wait before packing again after it failed `count` times in a row. */
    [[nodiscard]] static SteadyClock::duration waitAfterPackingFailures(int count) {
        SteadyClock::duration wait = PACKING_INTERVAL;
        for (int failure = 1; failure < count && wait < PACKING_RETRY_LIMIT; ++failure) wait *= 2;
        return std::min<SteadyClock::duration>(wait, PACKING_RETRY_LIMIT);
    }

    void poll() {
        const std::lock_guard workLock(pollMutex);
        const SteadyClock::time_point now = inputs.steadyNow();
        if (status.health.state == MonitoringState::Failed || status.health.state == MonitoringState::Stopped) return;
        applyPowerNotifications();
        if (isAwaitingResume()) return;
        if (hasStarted && now < nextWork) {
            maintainHistory(now);
            return;
        }
        nextWork = now + config.sampleInterval;
        try {
            if (!engine) {
                if (hasStarted) {
                    {
                        const std::lock_guard lock(statusMutex);
                        ++status.health.recoveryAttempts;
                        ++status.generation;
                        interruptEpisodes();
                        status.health.nextRecoveryUtcMs.reset();
                        status.health.system = {};
                        status.health.processes = {};
                    }
                    detector = {};
                    report("recovery", "recreate", "New monitoring generation; CPU baselines reset; anomaly episode continuity interrupted");
                } else {
                    hasStarted = true;
                    report(detail::OWNER_SOURCE, detail::START_OPERATION, "Monitoring started");
                }
                engine = inputs.createEngine();
                if (!hasRecordedOwnerStart) {
                    // The downtime gap ends now, so it also covers any failure to start before this.
                    const UtcClock::time_point started = inputs.utcNow();
                    engine->recordOwnerStart(started);
                    hasRecordedOwnerStart = true;
                    hasRecoveryGap = false;
                    hasSuspensionGap = false;
                    lastSavedUtc = started;
                }
                applyRetention(now);
                allowRecoveryBaseline = status.health.state == MonitoringState::Recovering;
                // Reconcile the original pending identity before collecting in the new generation.
                if (pending && !savePending()) return;
            }
            collectPass();
            if (engine && now >= nextRetention) applyPeriodicRetention(now);
        } catch (const storage::SQLiteError& error) {
            scheduleRecovery(error.what(), error.code());
        } catch (const std::exception& error) {
            scheduleRecovery(error.what());
        }
    }

    /**
     * Record this owner's clean stop so the next owner reads the downtime as stopped, not
     * interrupted. While recovering or failed there is no engine, so one is opened for it.
     */
    void recordCleanStop() {
        const std::lock_guard workLock(pollMutex);
        if (!hasStarted) return;
        try {
            if (!engine) engine = inputs.createEngine();
            engine->recordCleanStop(inputs.utcNow());
        } catch (const storage::SQLiteError& error) {
            report("persistence", "record stop", error.what(), error.code(), true);
        } catch (const std::exception& error) {
            report("persistence", "record stop", error.what(), std::nullopt, true);
        }
    }
};

Monitor::Monitor(MonitoringConfig config, std::filesystem::path databasePath,
    std::filesystem::path diagnosticLog)
    : Monitor(config, std::move(diagnosticLog), detail::RuntimeInputs{
        [config, databasePath = std::move(databasePath)] {
            return detail::createWindowsEngine(config, databasePath);
        }}) {}

Monitor::Monitor(MonitoringConfig config, std::filesystem::path diagnosticLog, detail::RuntimeInputs inputs)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(diagnosticLog), std::move(inputs))) {}

Monitor::~Monitor() = default;

void Monitor::poll() { impl_->poll(); }

void Monitor::trackProcessGroups(std::vector<std::wstring> groups) {
    const std::lock_guard lock(impl_->trackedMutex);
    impl_->trackedProcessGroups.swap(groups);
}

void Monitor::reportFailure(std::string source, std::string operation, std::string message) {
    impl_->report(std::move(source), std::move(operation), std::move(message), std::nullopt, true);
}

MonitoringStatus Monitor::read() const {
    const std::lock_guard lock(impl_->statusMutex);
    return impl_->status;
}

MonitoringState Monitor::state() const {
    const std::lock_guard lock(impl_->statusMutex);
    return impl_->status.health.state;
}

EpisodesInProgress Monitor::episodesInProgress() const {
    const std::lock_guard lock(impl_->statusMutex);
    return {impl_->status.episodesInProgress, impl_->episodesBeingSaved};
}

void Monitor::run(std::stop_token stop) {
    std::mutex waitMutex;
    std::condition_variable_any wake;
    impl_->stopRequest = stop;
    while (!stop.stop_requested()) {
        poll();
        std::unique_lock lock(waitMutex);
        wake.wait_for(lock, stop, std::chrono::milliseconds(20), [] { return false; });
    }
    impl_->recordCleanStop();
    impl_->report("owner", "stop", "Monitoring stopped cooperatively");
    const std::lock_guard lock(impl_->statusMutex);
    impl_->status.health.state = MonitoringState::Stopped;
}

}  // namespace sentinel::monitoring
