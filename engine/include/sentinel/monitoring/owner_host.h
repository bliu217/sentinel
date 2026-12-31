#pragma once

#include "sentinel/monitoring/monitor.h"
#include "sentinel/monitoring_config.h"

#include <optional>
#include <string>

#include <windows.h>

namespace sentinel::monitoring {

/**
 * The configuration for a `--max-db-size-mib` option's value, the same for each executable that can
 * be the owner. Throws `std::invalid_argument` when it is not a size Sentinel can keep to.
 */
[[nodiscard]] MonitoringConfig configWithDatabaseSizeCap(const std::string& mebibytes);

/**
 * Run this Windows user's monitoring owner on `channel`, saving to Sentinel's data directory, until
 * the event `stopRequested` is set; then stop cooperatively and record the clean stop. Returns once
 * the worker and the pipe endpoint are gone; a client's `stop` still waits for the process, so the
 * caller must then exit. A client's `stop` sets the event; the caller keeps it
 * open and adds its own reasons to set it, such as a console event. Throws
 * `OwnerAlreadyRunningError` if an owner is already running on the channel.
 */
void runOwner(const MonitoringConfig& config, const std::wstring& channel, HANDLE stopRequested);

/**
 * Record in `diagnostics.log` why no owner could start at sign-in, when there is nobody to tell. A
 * reason that cannot be written there, such as an unusable data directory, is lost.
 */
void recordAutostartFailure(const std::string& reason) noexcept;

/** The latest failure to start at sign-in, unless an owner has started since. */
[[nodiscard]] std::optional<Diagnostic> findAutostartFailure();

}  // namespace sentinel::monitoring
