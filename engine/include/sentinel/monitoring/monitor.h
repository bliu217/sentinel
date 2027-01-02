#pragma once

#include "sentinel/detection/anomaly_detector.h"
#include "sentinel/monitoring_config.h"
#include "sentinel/telemetry/collection_result.h"
#include "sentinel/telemetry/system_collector.h"
#include "sentinel/telemetry/process_aggregator.h"

#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace sentinel::monitoring {

enum class MonitoringState { Starting, Operating, Recovering, Failed, Stopped };
enum class Availability { Unavailable, Baseline, Available };

/** Independent health for the latest collection attempt, not the saved snapshot. */
struct SourceHealth {
    Availability availability{Availability::Unavailable};
    std::optional<std::int64_t> lastSuccessUtcMs;
    std::uint64_t consecutiveFailures{};
    telemetry::CollectionReport report;
};

struct Diagnostic {
    std::int64_t utcMs{};
    std::string source;
    std::string operation;
    std::string message;
    std::optional<std::int64_t> code;
    std::uint64_t generation{};
};

/** A single saved sampling pass. Missing sources never use older values. */
struct SavedSnapshot {
    std::string ownerId;
    std::uint64_t generation{};
    std::uint64_t sequence{};
    std::int64_t tickUtcMs{};
    std::optional<telemetry::SystemSample> system;
    std::optional<telemetry::ProcessGroupSnapshot> processes;
};

struct MonitoringHealth {
    MonitoringState state{MonitoringState::Starting};
    SourceHealth system;
    SourceHealth processes;
    std::uint32_t recoveryAttempts{};
    std::optional<std::int64_t> nextRecoveryUtcMs;
    std::optional<std::int64_t> gapStartedUtcMs;
    std::optional<std::int64_t> lastGapMilliseconds;
    std::optional<Diagnostic> lastFailure;
    bool hasLoggingFailure{false};
};

/** A saved Started event whose Stopped event has not been saved in the current generation. */
struct EpisodeInProgress {
    detection::EventType type{};
    std::int64_t startedUtcMs{};
    double valueAtStart{};
};

/** The anomaly episodes an owner sees in progress, also while the tick that started one is being saved. */
struct EpisodesInProgress {
    /** As `MonitoringStatus::episodesInProgress`. */
    std::vector<EpisodeInProgress> saved;
    /** Their Started event may be in the database already, though the monitor does not know it yet. */
    std::vector<EpisodeInProgress> beingSaved;
};

/** Copyable values suitable for a WebView2 or MCP bridge. */
struct MonitoringStatus {
    std::string ownerId;
    std::uint64_t generation{1};
    MonitoringHealth health;
    std::optional<SavedSnapshot> snapshot;
    std::vector<Diagnostic> diagnostics;
    /** Empty after a new monitoring generation begins: episodes never span generations. */
    std::vector<EpisodeInProgress> episodesInProgress;
};

namespace detail { struct RuntimeInputs; }

/** Reusable sampling, publication, diagnostics, and bounded recovery lifecycle. */
class Monitor {
public:
    explicit Monitor(MonitoringConfig config, std::filesystem::path databasePath,
        std::filesystem::path diagnosticLog);
    Monitor(MonitoringConfig config, std::filesystem::path diagnosticLog,
        detail::RuntimeInputs inputs);
    ~Monitor();
    Monitor(const Monitor&) = delete;
    Monitor& operator=(const Monitor&) = delete;
    /** Run until cooperative stop, including while recovering or failed. */
    void run(std::stop_token stop);
    /** Perform due work; useful when an embedding host owns its event loop. */
    void poll();
    /**
     * Save these process groups on every tick from the next sampling pass on, in place of those tracked
     * before. Callable from any thread: it waits for neither collection nor storage, nor holds them up.
     */
    void trackProcessGroups(std::vector<std::wstring> groups);
    /** Report a failure outside sampling as a diagnostic, in UTF-8. Call it before monitoring starts. */
    void reportFailure(std::string source, std::string operation, std::string message);
    /** Obtain an independent consistent copy without waiting for collection/storage. */
    [[nodiscard]] MonitoringStatus read() const;
    /** The current monitoring state alone, without copying the snapshot and diagnostics. */
    [[nodiscard]] MonitoringState state() const;
    /** The episodes in progress, without copying the rest of the status. */
    [[nodiscard]] EpisodesInProgress episodesInProgress() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sentinel::monitoring
