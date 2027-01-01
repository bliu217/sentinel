#include "autostart.h"
#include "background_owner.h"
#include "channel.h"
#include "sentinel/monitoring/client.h"
#include "sentinel/monitoring/owner_host.h"
#include "sentinel/monitoring_config.h"
#include "sentinel/paths.h"
#include "sentinel/storage/archive_manager.h"
#include "sentinel/storage/sqlite_store.h"
#include "sentinel/text_encoding.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <iostream>
#include <filesystem>
#include <format>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <windows.h>

namespace {

// Windows allows a console close handler about five seconds before ending the process.
constexpr DWORD CLOSE_STOP_WAIT_MILLISECONDS = 3000;
// A reachable owner refused a query with a typed error; transport and usage failures exit with 1.
constexpr int QUERY_REFUSED = 2;
// How long `stop` waits for the owner process to exit before reporting a failure.
constexpr std::chrono::seconds STOP_WAIT{10};

// Manual-reset events that are never closed, so a handler thread can wait on them until process exit.
HANDLE g_stopRequested = nullptr;
HANDLE g_ownerStopped = nullptr;

BOOL WINAPI onConsoleCtrl(DWORD type) {
    switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
        SetEvent(g_stopRequested);
        return TRUE;
    case CTRL_CLOSE_EVENT:
        // Windows ends the process as soon as this returns, so let the owner finish its cooperative stop.
        SetEvent(g_stopRequested);
        WaitForSingleObject(g_ownerStopped, CLOSE_STOP_WAIT_MILLISECONDS);
        return TRUE;
    default:
        // Logoff and shutdown keep the default handling and read as an owner interruption.
        return FALSE;
    }
}

/** Route console stop events to the owner and report when it has fully stopped. */
class ConsoleStopHandler {
public:
    ConsoleStopHandler() {
        g_stopRequested = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_ownerStopped = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        // Ctrl+C must stop the owner even when a launcher passed down an inherited "ignore Ctrl+C" flag.
        if (g_stopRequested == nullptr || g_ownerStopped == nullptr ||
                SetConsoleCtrlHandler(nullptr, FALSE) == 0 || SetConsoleCtrlHandler(onConsoleCtrl, TRUE) == 0) {
            throw std::runtime_error("Failed to register console control handler");
        }
    }
    ~ConsoleStopHandler() {
        SetEvent(g_ownerStopped);
        SetConsoleCtrlHandler(onConsoleCtrl, FALSE);
    }
    ConsoleStopHandler(const ConsoleStopHandler&) = delete;
    ConsoleStopHandler& operator=(const ConsoleStopHandler&) = delete;
    /** Set once a console event or, through `runOwner`, a client's `stop` asks the owner to stop. */
    [[nodiscard]] HANDLE stopRequested() const noexcept { return g_stopRequested; }
};

void printUsage() {
    std::cerr << "Usage:\n"
              << "  sentinel start [--background] [--max-db-size-mib N]\n"
              << "  sentinel stop\n"
              << "  sentinel status\n"
              << "  sentinel autostart enable [--max-db-size-mib N]\n"
              << "  sentinel autostart disable\n"
              << "  sentinel autostart status\n"
              << "  sentinel query METHOD [--params JSON]\n"
              << "  sentinel archive create SLUG --name NAME\n"
              << "  sentinel archive add SLUG --from UTC --to UTC [--app EXE]... "
                 "[--events cpu,memory,collection-lag] [--include-samples]\n";
}

[[nodiscard]] std::chrono::system_clock::time_point parseUtc(const std::string& text) {
    if ((text.size() != 20 && text.size() != 24) || text[4] != '-' || text[7] != '-' ||
        text[10] != 'T' || text[13] != ':' || text[16] != ':' || text.back() != 'Z' ||
        (text.size() == 24 && text[19] != '.')) {
        throw std::invalid_argument("UTC time must be YYYY-MM-DDTHH:MM:SS[.mmm]Z");
    }
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (index == 4 || index == 7 || index == 10 || index == 13 || index == 16 ||
            index == 19 || index == text.size() - 1) continue;
        if (text[index] < '0' || text[index] > '9') throw std::invalid_argument("Invalid UTC time");
    }
    const int year = std::stoi(text.substr(0, 4));
    const unsigned month = static_cast<unsigned>(std::stoi(text.substr(5, 2)));
    const unsigned day = static_cast<unsigned>(std::stoi(text.substr(8, 2)));
    const int hour = std::stoi(text.substr(11, 2));
    const int minute = std::stoi(text.substr(14, 2));
    const int second = std::stoi(text.substr(17, 2));
    const int millisecond = text.size() == 24 ? std::stoi(text.substr(20, 3)) : 0;
    const std::chrono::year_month_day date{std::chrono::year(year), std::chrono::month(month),
        std::chrono::day(day)};
    if (!date.ok() || hour > 23 || minute > 59 || second > 59) {
        throw std::invalid_argument("Invalid UTC time");
    }
    return std::chrono::sys_days(date) + std::chrono::hours(hour) +
        std::chrono::minutes(minute) + std::chrono::seconds(second) +
        std::chrono::milliseconds(millisecond);
}

[[nodiscard]] std::string requireValue(int& index, int argc, char* argv[]) {
    if (++index >= argc) throw std::invalid_argument("Missing command option value");
    return argv[index];
}

[[nodiscard]] int archiveCommand(int argc, char* argv[]) {
    if (argc < 5) { printUsage(); return 1; }
    const std::string_view action = argv[2];
    const std::string slug = argv[3];
    std::filesystem::create_directories(sentinel::paths::archiveDirectory());
    sentinel::storage::ArchiveManager archives(sentinel::paths::archiveDirectory());
    if (action == "create") {
        if (argc != 6 || std::string_view(argv[4]) != "--name") {
            printUsage(); return 1;
        }
        archives.createProject(slug, sentinel::text::toUtf8(sentinel::text::fromAnsiCodePage(argv[5])));
        return 0;
    }
    if (action != "add") { printUsage(); return 1; }
    sentinel::storage::ArchiveSelection selection;
    bool hasFrom = false;
    bool hasTo = false;
    for (int index = 4; index < argc; ++index) {
        const std::string_view option = argv[index];
        if (option == "--from") {
            if (hasFrom) throw std::invalid_argument("Duplicate --from");
            selection.from = parseUtc(requireValue(index, argc, argv));
            hasFrom = true;
        } else if (option == "--to") {
            if (hasTo) throw std::invalid_argument("Duplicate --to");
            selection.to = parseUtc(requireValue(index, argc, argv));
            hasTo = true;
        } else if (option == "--app") {
            const std::string value = requireValue(index, argc, argv);
            selection.applications.push_back(sentinel::text::fromAnsiCodePage(value));
        } else if (option == "--events") {
            const std::string value = requireValue(index, argc, argv);
            std::size_t position = 0;
            while (position <= value.size()) {
                const std::size_t end = value.find(',', position);
                const std::string token = value.substr(position, end == std::string::npos ? end : end - position);
                if (token == "cpu") selection.eventTypes.push_back(sentinel::detection::EventType::HighCpu);
                else if (token == "memory") selection.eventTypes.push_back(sentinel::detection::EventType::HighMemory);
                else if (token == "collection-lag") selection.eventTypes.push_back(sentinel::detection::EventType::SamplingDelay);
                else throw std::invalid_argument("Unknown event filter: " + token);
                if (end == std::string::npos) break;
                position = end + 1;
            }
        } else if (option == "--include-samples") {
            selection.includeSamples = true;
        } else {
            throw std::invalid_argument("Unknown archive option: " + std::string(option));
        }
    }
    if (!hasFrom || !hasTo) throw std::invalid_argument("Archive add requires --from and --to");
    const std::filesystem::path dbPath = sentinel::paths::databasePath();
    if (!std::filesystem::exists(dbPath)) throw std::runtime_error("No Sentinel database exists yet");
    // Read-only, so exporting can neither change history nor delay a running owner's saves.
    const sentinel::storage::SQLiteReader history(dbPath);
    archives.addToProject(slug, selection, history);
    return 0;
}

/** Print the owner's raw response; a typed error exits with QUERY_REFUSED, a transport failure with 1. */
[[nodiscard]] int queryCommand(const std::string& method, const nlohmann::json& params) {
    const sentinel::monitoring::MonitoringClient client(sentinel::launch::monitoringChannel());
    const sentinel::monitoring::Response response = client.request(method, params);
    std::cout << response.raw << '\n';
    return response.error ? QUERY_REFUSED : 0;
}

[[nodiscard]] int queryCommand(int argc, char* argv[]) {
    if (argc != 3 && (argc != 5 || std::string_view(argv[3]) != "--params")) {
        printUsage(); return 1;
    }
    nlohmann::json params = nlohmann::json::object();
    if (argc == 5) {
        params = nlohmann::json::parse(
            sentinel::text::toUtf8(sentinel::text::fromAnsiCodePage(argv[4])), nullptr, false);
        if (params.is_discarded()) throw std::invalid_argument("--params must be JSON");
    }
    return queryCommand(argv[2], params);
}

[[nodiscard]] int startCommand(int argc, char* argv[]) {
    bool isBackground = false;
    std::optional<std::uint64_t> databaseSizeCap;
    for (int index = 2; index < argc; ++index) {
        const std::string_view option = argv[index];
        if (option == "--background" && !isBackground) {
            isBackground = true;
        } else if (option == "--max-db-size-mib" && !databaseSizeCap && index + 1 < argc) {
            databaseSizeCap = sentinel::parseDatabaseSizeCap(argv[++index]);
        } else {
            printUsage(); return 1;
        }
    }
    if (isBackground) {
        const sentinel::launch::OwnerLifetime lifetime =
            sentinel::launch::startBackgroundOwner(databaseSizeCap, sentinel::launch::monitoringChannel());
        std::cout << "Sentinel monitoring owner started in the background\n";
        if (lifetime == sentinel::launch::OwnerLifetime::MayEndWithCaller) {
            std::cerr << "Warning: the owner may end with this terminal, which ends everything started from it; "
                         "start it from another terminal to keep it running\n";
        }
        return 0;
    }
    // Reports the stop when it goes, by which time the host has ended the worker and pipe owner.
    const ConsoleStopHandler console;
    sentinel::monitoring::runOwner(databaseSizeCap, sentinel::launch::monitoringChannel(), console.stopRequested());
    return 0;
}

/** Ask the running owner to stop, and succeed only once its process has exited. */
[[nodiscard]] int stopCommand() {
    const sentinel::monitoring::MonitoringClient client(sentinel::launch::monitoringChannel());
    try {
        switch (client.stopOwner(STOP_WAIT)) {
        case sentinel::monitoring::StopOutcome::NotRunning:
            std::cout << "No Sentinel monitoring owner is running\n";
            return 0;
        case sentinel::monitoring::StopOutcome::Exited:
            std::cout << "Sentinel monitoring owner stopped\n";
            return 0;
        case sentinel::monitoring::StopOutcome::StillRunning:
            break;
        }
    } catch (const sentinel::monitoring::RequestError& error) {
        if (error.error().kind != sentinel::monitoring::ErrorKind::UnknownMethod) throw;
        throw std::runtime_error("The running monitoring owner is too old to understand stop; "
            "stop it with Ctrl+C in its console");
    }
    throw std::runtime_error("The monitoring owner is stopping but has not exited after " +
        std::to_string(STOP_WAIT.count()) + " seconds; it was not ended by force");
}

/** Print UTF-8 text so that a console shows it whatever its code page; redirected output stays UTF-8. */
void printText(const std::string& text) {
    std::cout.flush();
    const HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode{};
    if (!GetConsoleMode(output, &mode)) {
        std::cout << text;
        return;
    }
    const std::wstring wide = sentinel::text::fromUtf8(text);
    WriteConsoleW(output, wide.data(), static_cast<DWORD>(wide.size()), nullptr, nullptr);
}

[[nodiscard]] std::string describe(const sentinel::launch::AutostartEntry& entry) {
    using sentinel::launch::StartupAppsSwitch;
    std::string text = "Autostart: on";
    if (!entry.hasExecutable || entry.startupApps == StartupAppsSwitch::Off) {
        text += ", but monitoring will not start at sign-in";
    } else if (entry.startupApps == StartupAppsSwitch::Unknown) {
        text += ", but monitoring may not start at sign-in";
    }
    text += "\nCommand: " + sentinel::text::toUtf8(entry.command) + "\nExecutable: ";
    text += entry.hasExecutable ? "found" : "missing; run `sentinel autostart enable` from Sentinel's current folder";
    text += "\nStartup apps: ";
    switch (entry.startupApps) {
    case StartupAppsSwitch::On: return text + "on\n";
    case StartupAppsSwitch::Off: return text + "off; turn Sentinel back on in Task Manager\n";
    default: return text + "unknown; check whether Sentinel is on in Task Manager\n";
    }
}

[[nodiscard]] int autostartStatusCommand() {
    const std::optional<sentinel::launch::AutostartEntry> entry = sentinel::launch::readAutostart();
    // Printed first, so that a log that cannot be read does not hide it.
    printText(entry ? describe(*entry) : "Autostart: off\n");
    if (const std::optional<sentinel::monitoring::Diagnostic> failure = sentinel::monitoring::findAutostartFailure()) {
        const std::chrono::sys_time<std::chrono::milliseconds> time{std::chrono::milliseconds(failure->utcMs)};
        printText(std::format("Latest autostart failure: {:%FT%TZ} {}\n", time, failure->message));
    }
    return 0;
}

/** Have the running owner save `mebibytes` as the limit that owners started without the option use. */
void saveDatabaseSizeLimit(std::uint64_t mebibytes) {
    using namespace sentinel::monitoring;
    try {
        const Response response = MonitoringClient(sentinel::launch::monitoringChannel())
            .request(SET_MAX_DATABASE_SIZE_METHOD, {{"maxDatabaseSizeMiB", mebibytes}});
        if (!response.error) return;
        if (response.error->kind != ErrorKind::UnknownMethod) throw RequestError(*response.error);
        throw std::runtime_error("The running monitoring owner is too old to save a size limit, so nothing was changed; "
            "stop it, and start it again from this version");
    } catch (const NoOwnerError&) {
        throw std::runtime_error("Only a running monitoring owner can save a size limit, so nothing was changed; "
            "start Sentinel first, with `sentinel start --background`");
    }
}

[[nodiscard]] int autostartEnableCommand(int argc, char* argv[]) {
    std::optional<std::uint64_t> databaseSizeCap;
    if (argc == 5 && std::string_view(argv[3]) == "--max-db-size-mib") {
        databaseSizeCap = sentinel::parseDatabaseSizeCap(argv[4]);
    } else if (argc != 3) {
        printUsage(); return 1;
    }
    const sentinel::launch::AutostartEntry entry = databaseSizeCap ?
        sentinel::launch::enableAutostart([&] { saveDatabaseSizeLimit(*databaseSizeCap); }) :
        sentinel::launch::enableAutostart();
    switch (entry.startupApps) {
    case sentinel::launch::StartupAppsSwitch::On:
        std::cout << "Autostart is on: monitoring will start at each sign-in\n";
        break;
    case sentinel::launch::StartupAppsSwitch::Off:
        std::cout << "Autostart is registered, but Windows will not run it: Sentinel is off in Startup apps. "
                     "Only you can change that; turn it back on in Task Manager\n";
        break;
    case sentinel::launch::StartupAppsSwitch::Unknown:
        std::cout << "Autostart is registered, but Windows may not run it: Sentinel cannot tell whether it is on; "
                     "check Startup apps in Task Manager\n";
        break;
    }
    if (databaseSizeCap) {
        std::cout << "The database size limit of " << *databaseSizeCap << " MiB is saved. "
                     "It applies when monitoring next starts\n";
    } else if (entry.maxDatabaseSizeMiB) {
        std::cout << "The entry keeps its database size limit of " << *entry.maxDatabaseSizeMiB << " MiB, "
                     "which overrides the saved one at sign-in; `--max-db-size-mib` saves a limit instead\n";
    }
    std::cout << "This command did not start monitoring now; `sentinel start --background` does\n";
    return 0;
}

/** Manage the sign-in entry; no action starts or stops an owner now. */
[[nodiscard]] int autostartCommand(int argc, char* argv[]) {
    const std::string_view action = argc >= 3 ? argv[2] : "";
    if (action == "enable") return autostartEnableCommand(argc, argv);
    if (action == "status" && argc == 3) return autostartStatusCommand();
    if (action == "disable" && argc == 3) {
        sentinel::launch::disableAutostart();
        std::cout << "Autostart is off: monitoring will not start at sign-in. An owner that is running keeps running\n";
        return 0;
    }
    printUsage();
    return 1;
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        if (argc >= 2 && std::string_view(argv[1]) == "start") {
            return startCommand(argc, argv);
        }
        if (argc == 2 && std::string_view(argv[1]) == "stop") {
            return stopCommand();
        }
        if (argc == 2 && std::string_view(argv[1]) == "status") {
            return queryCommand("status", nlohmann::json::object());
        }
        if (argc >= 2 && std::string_view(argv[1]) == "autostart") {
            return autostartCommand(argc, argv);
        }
        if (argc >= 2 && std::string_view(argv[1]) == "query") {
            return queryCommand(argc, argv);
        }
        if (argc >= 2 && std::string_view(argv[1]) == "archive") {
            return archiveCommand(argc, argv);
        }
        printUsage();
        return 1;
    } catch (const std::exception& error) {
        std::cerr << "Sentinel: " << error.what() << '\n';
        return 1;
    }
}
