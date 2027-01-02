#pragma once

#include "protocol.h"
#include "sentinel/monitoring_config.h"
#include "sentinel/storage/sqlite_store.h"
#include "sentinel/telemetry/process_sample.h"

#include <filesystem>
#include <functional>
#include <memory>

namespace sentinel::monitoring::detail {

struct SamplingPass {
    telemetry::CollectionResult<telemetry::SystemSample> system;
    telemetry::CollectionResult<telemetry::ProcessSnapshot> processes;
};

struct PendingTick {
    std::string identity;
    std::uint64_t generation{};
    std::chrono::system_clock::time_point utc;
    std::optional<telemetry::SystemSample> system;
    std::optional<telemetry::ProcessGroupSnapshot> processes;
    std::vector<attribution::AnomalyEvent> anomalies;
    /** The recovery gap this tick ends, saved with it. */
    std::optional<storage::MonitoringGap> gap;
};

/** One boundary for external collection and persistence inputs. Not a wire API. */
class MonitoringEngine {
public:
    virtual ~MonitoringEngine() = default;
    [[nodiscard]] virtual SamplingPass collect() = 0;
    [[nodiscard]] virtual storage::WriteResult save(const PendingTick& tick) = 0;
    /** Remove saved history older than the retention period, measured back from `now`. */
    virtual void applyRetention(std::chrono::system_clock::time_point now) = 0;
    /**
     * The last failure to keep history summaries up to date, while `save` or `applyRetention` deleted ticks or as
     * `maintainHistory` made them, or nothing when there was none since the last call.
     */
    [[nodiscard]] virtual std::optional<storage::MaintenanceFailure> takeSummaryFailure() { return std::nullopt; }
    /**
     * Do a little of what keeps history small: delete the oldest when the database is over its size cap, pack history
     * older than an hour at `now`, or summarize what an older version packed. Gives up soon after `shouldStop` returns
     * true. Returns whether there may be more to do. Throws `ShrinkFailure` when deleting fails and another exception
     * when packing does. What failed changed nothing, but something deleted before it in the same call stays deleted.
     */
    [[nodiscard]] virtual bool maintainHistory(std::chrono::system_clock::time_point now,
        const std::function<bool()>& shouldStop) = 0;
    /** Record that this owner started at `now`, with the downtime since the last saved tick as a gap. */
    virtual void recordOwnerStart(std::chrono::system_clock::time_point now) = 0;
    /** Record that this owner stopped cleanly at `now`. */
    virtual void recordCleanStop(std::chrono::system_clock::time_point now) = 0;
};

/** The production engine: Windows collectors and the SQLite store at `databasePath`. */
[[nodiscard]] std::unique_ptr<MonitoringEngine> createWindowsEngine(
    const MonitoringConfig& config, const std::filesystem::path& databasePath);

/** A Windows power notification: the machine is about to sleep or hibernate, or has resumed from it. */
enum class PowerEvent { Suspend, Resume };
/** Receives power notifications, possibly on a thread of the system's choosing. */
using PowerHandler = std::function<void(PowerEvent)>;
/** One Windows power-notification registration. */
struct PowerRegistration;
/**
 * Ends a power-notification registration. Once it returns, the registration's handler is not
 * running and is never called again.
 */
struct EndPowerRegistration {
    void operator()(PowerRegistration* registration) const noexcept;
};
/** The single owner of a power-notification subscription; destroying it ends the subscription. */
using PowerSubscription = std::unique_ptr<PowerRegistration, EndPowerRegistration>;

/**
 * Subscribe to the machine's suspend and resume notifications without a window. Throws
 * std::system_error when Windows refuses the subscription.
 */
[[nodiscard]] PowerSubscription subscribeToWindowsPower(PowerHandler handler);

/** The machine's awake time: like a steady clock, but it does not advance during sleep or hibernation. */
[[nodiscard]] std::chrono::steady_clock::time_point awakeTimeNow() noexcept;

struct RuntimeInputs {
    std::function<std::unique_ptr<MonitoringEngine>()> createEngine;
    std::function<std::chrono::steady_clock::time_point()> steadyNow{
        [] { return std::chrono::steady_clock::now(); }};
    std::function<std::chrono::system_clock::time_point()> utcNow{
        [] { return std::chrono::system_clock::now(); }};
    std::function<PowerSubscription(PowerHandler)> subscribePower{subscribeToWindowsPower};
    /** Bounds how long sampling waits for a resume, counting only time the machine was awake. */
    std::function<std::chrono::steady_clock::time_point()> awakeNow{awakeTimeNow};
};

/** Clock and limits for history queries. Not a wire API. */
struct HistoryInputs {
    std::function<std::chrono::steady_clock::time_point()> steadyNow{
        [] { return std::chrono::steady_clock::now(); }};
    std::chrono::milliseconds timeLimit{HISTORY_TIME_LIMIT};
    std::int64_t pageSize{HISTORY_PAGE_SIZE};
};

}  // namespace sentinel::monitoring::detail
