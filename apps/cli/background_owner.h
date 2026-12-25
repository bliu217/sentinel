#pragma once

#include "sentinel/monitoring_config.h"

#include <string>

namespace sentinel::cli {

/**
 * Start a monitoring owner on `channel` with the `sentinel-background.exe` beside this executable,
 * independent of this process and its terminal, keeping to the database size cap of `config`. Returns once that owner answers `status`; throws
 * with the reason when it cannot be started or does not answer.
 */
void startBackgroundOwner(const MonitoringConfig& config, const std::wstring& channel);

}  // namespace sentinel::cli
