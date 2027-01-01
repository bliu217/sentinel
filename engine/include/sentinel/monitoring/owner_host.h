#pragma once

#include "sentinel/monitoring/monitor.h"

#include <cstdint>
#include <optional>
#include <string>

#include <windows.h>

namespace sentinel::monitoring {

/**
 * Run this Windows user's monitoring owner on `channel`, saving to Sentinel's data directory, until
 * the event `stopRequested` is set; then stop cooperatively and record the clean stop. Returns once
 * the worker and the pipe endpoint are gone; a client's `stop` still waits for the process, so the
 * caller must then exit. A client's `stop` sets the event; the caller keeps it
 * open and adds its own reasons to set it, such as a console event. The owner uses the saved settings;
 * `maxDatabaseSizeMiB`, when given, takes the place of their database size limit for this run and is not
 * saved. Settings that cannot be read are reported as a diagnostic, and the defaults used. Throws
 * `OwnerAlreadyRunningError` if an owner is already running on the channel.
 */
void runOwner(std::optional<std::uint64_t> maxDatabaseSizeMiB, const std::wstring& channel, HANDLE stopRequested);

/**
 * Record in `diagnostics.log` why no owner could start at sign-in, when there is nobody to tell. A
 * reason that cannot be written there, such as an unusable data directory, is lost.
 */
void recordAutostartFailure(const std::string& reason) noexcept;

/** The latest failure to start at sign-in, unless an owner has started since. */
[[nodiscard]] std::optional<Diagnostic> findAutostartFailure();

}  // namespace sentinel::monitoring
