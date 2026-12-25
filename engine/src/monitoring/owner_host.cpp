#include "sentinel/monitoring/owner_host.h"

#include "closing_notice.h"
#include "sentinel/monitoring/client.h"
#include "sentinel/monitoring/history.h"
#include "sentinel/paths.h"

#include <cstddef>
#include <filesystem>
#include <stdexcept>
#include <thread>

namespace sentinel::monitoring {

MonitoringConfig configWithDatabaseSizeCap(const std::string& mebibytes) {
    MonitoringConfig config;
    std::size_t consumed = 0;
    config.maxDatabaseSizeMiB = std::stoull(mebibytes, &consumed);
    if (consumed != mebibytes.size()) throw std::invalid_argument("Invalid database size cap");
    config.validate();
    return config;
}

void runOwner(const MonitoringConfig& config, const std::wstring& channel, HANDLE stopRequested) {
    // Before the endpoint exists, so that an owner which cannot do this never answers a client first.
    std::filesystem::create_directories(paths::localDataDirectory());
    Monitor monitor(config, paths::databasePath(), paths::localDataDirectory() / "diagnostics.log");
    // History is answered on its own read-only connections, never the monitor's (ADR 0003).
    const HistoryQueries history(paths::databasePath(), [&monitor] { return monitor.state(); }, config.sampleInterval);
    MonitoringOwner owner([&monitor] { return monitor.read(); }, channel,
        [&history](const std::string& method, const nlohmann::json& params) { return history.answer(method, params); },
        [stopRequested] { SetEvent(stopRequested); });
    // The endpoint goes before the history connections, the database, and the process do.
    const detail::ClosingNotice notice(channel);
    std::jthread worker([&monitor](std::stop_token stop) { monitor.run(stop); });
    WaitForSingleObject(stopRequested, INFINITE);
    worker.request_stop();
    worker.join();
}

}  // namespace sentinel::monitoring
