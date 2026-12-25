#pragma once

#include "sentinel/monitoring_config.h"

#include <string>

#include <windows.h>

namespace sentinel::monitoring {

/**
 * Run this Windows user's monitoring owner on `channel`, saving to Sentinel's data directory, until
 * the event `stopRequested` is set; then stop cooperatively and record the clean stop. Returns once
 * the worker and the pipe endpoint are gone; a client's `stop` still waits for the process, so the
 * caller must then exit. A client's `stop` sets the event; the caller keeps it
 * open and adds its own reasons to set it, such as a console event. Throws if an owner is already
 * running on the channel.
 */
void runOwner(const MonitoringConfig& config, const std::wstring& channel, HANDLE stopRequested);

}  // namespace sentinel::monitoring
