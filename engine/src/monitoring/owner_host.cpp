#include "sentinel/monitoring/owner_host.h"

#include "closing_notice.h"
#include "diagnostic_log.h"
#include "sentinel/monitoring/client.h"
#include "sentinel/monitoring/history.h"
#include "sentinel/monitoring/settings.h"
#include "sentinel/monitoring_config.h"
#include "sentinel/paths.h"

#include <chrono>
#include <exception>
#include <filesystem>
#include <thread>
#include <utility>
#include <vector>

namespace sentinel::monitoring {
namespace {

[[nodiscard]] std::filesystem::path diagnosticLogPath() { return paths::localDataDirectory() / "diagnostics.log"; }

}  // namespace

void runOwner(std::optional<std::uint64_t> maxDatabaseSizeMiB, const std::wstring& channel, HANDLE stopRequested) {
    // Before the endpoint exists, so that an owner which cannot do this never answers a client first.
    std::filesystem::create_directories(paths::localDataDirectory());
    const std::filesystem::path settingsPath = paths::localDataDirectory() / "settings.json";
    const LoadedSettings loaded = loadSettings(settingsPath);
    MonitoringConfig config;
    config.trackedProcessGroups = loaded.settings.trackedProcessGroups;
    config.maxDatabaseSizeMiB =
        maxDatabaseSizeMiB.value_or(loaded.settings.maxDatabaseSizeMiB.value_or(config.maxDatabaseSizeMiB));
    Monitor monitor(config, paths::databasePath(), diagnosticLogPath());
    SettingsMethods settings(settingsPath, loaded, config.maxDatabaseSizeMiB,
        [&monitor](const std::vector<std::wstring>& groups) { monitor.trackProcessGroups(groups); });
    // History is answered on its own read-only connections, never the monitor's (ADR 0003).
    const HistoryQueries history(paths::databasePath(), [&monitor] { return monitor.state(); }, config.sampleInterval);
    MonitoringOwner owner([&monitor] { return monitor.read(); }, channel,
        [&history, &settings](const std::string& method, const nlohmann::json& params) {
            std::optional<MethodAnswer> answer = history.answer(method, params);
            return answer ? std::move(answer) : settings.answer(method, params);
        },
        [stopRequested] { SetEvent(stopRequested); });
    // Not before this is known to be the only owner, whose log a start that is refused must not write to.
    if (loaded.problem) monitor.reportFailure("settings", "read", *loaded.problem);
    // The endpoint goes before the history connections, the database, and the process do.
    const detail::ClosingNotice notice(channel);
    std::jthread worker([&monitor](std::stop_token stop) { monitor.run(stop); });
    WaitForSingleObject(stopRequested, INFINITE);
    worker.request_stop();
    worker.join();
}

void recordAutostartFailure(const std::string& reason) noexcept {
    try {
        const auto now = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
        detail::appendDiagnostic(diagnosticLogPath(), {.utcMs = now.time_since_epoch().count(),
            .source = detail::AUTOSTART_SOURCE, .operation = detail::START_OPERATION, .message = reason});
    } catch (const std::exception&) {}
}

std::optional<Diagnostic> findAutostartFailure() {
    std::optional<Diagnostic> failure;
    // By their order in the log rather than their times, which a corrected clock can put out of order.
    for (Diagnostic& diagnostic : detail::readDiagnostics(diagnosticLogPath())) {
        if (diagnostic.operation != detail::START_OPERATION) continue;
        if (diagnostic.source == detail::AUTOSTART_SOURCE) failure = std::move(diagnostic);
        else if (diagnostic.source == detail::OWNER_SOURCE) failure.reset();
    }
    return failure;
}

}  // namespace sentinel::monitoring
