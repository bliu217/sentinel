#include "sentinel/monitoring/owner_host.h"

#include "closing_notice.h"
#include "diagnostic_log.h"
#include "sentinel/monitoring/client.h"
#include "sentinel/monitoring/history.h"
#include "sentinel/paths.h"

#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <stdexcept>
#include <thread>
#include <utility>

namespace sentinel::monitoring {
namespace {

[[nodiscard]] std::filesystem::path diagnosticLogPath() { return paths::localDataDirectory() / "diagnostics.log"; }

}  // namespace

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
    Monitor monitor(config, paths::databasePath(), diagnosticLogPath());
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
