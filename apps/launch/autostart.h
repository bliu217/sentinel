#pragma once

#include "sentinel/monitoring/client.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>

namespace sentinel::launch {

/** Whether Windows lets a sign-in entry run, as Startup apps in Task Manager or Settings shows it. */
enum class StartupAppsSwitch {
    On,
    Off,
    /** Windows does not document how it stores the switch, and this value is not one Sentinel knows. */
    Unknown
};

/** The entry that starts the monitoring owner whenever the user signs in. */
struct AutostartEntry {
    /** The command line exactly as registered. */
    std::wstring command;
    /**
     * The database size limit in the command, as earlier versions registered it, when it is one Sentinel
     * can keep to. An owner started at sign-in uses it instead of the saved limit.
     */
    std::optional<std::uint64_t> maxDatabaseSizeMiB;
    bool hasExecutable{false};
    StartupAppsSwitch startupApps{StartupAppsSwitch::On};
};

/** The owner saved a database size limit, but the sign-in entry, where another would override it, could not be changed. */
class SignInEntryNotUpdatedError : public std::runtime_error {
public:
    explicit SignInEntryNotUpdatedError(const std::runtime_error& reason);
};

/**
 * Register the `sentinel-background.exe` beside this executable to start at every sign-in, replacing
 * any earlier entry but keeping a database size limit in its command. Throws, changing nothing, when that
 * executable is missing, as `MissingBackgroundExecutableError`, or the command is too long for Windows.
 * The Startup apps switch is left as it is, so the returned entry may still be switched off.
 */
[[nodiscard]] AutostartEntry enableAutostart();

/**
 * The same, but without a limit in the command, because `saveLimit` saves one instead. It is called once
 * nothing but Windows refusing the change can fail, which throws `SignInEntryNotUpdatedError`; when
 * `saveLimit` throws, nothing is registered.
 */
[[nodiscard]] AutostartEntry enableAutostart(const std::function<void()>& saveLimit);

/** Carries out a change of the sign-in entry and returns, or throws what it throws, once that is done. */
using EntryChanger = std::function<void(const std::function<void()>& change)>;

/**
 * Send the owner on `channel` a request of the user's, as `MonitoringClient::request` does. Once the owner
 * has saved a new database size limit for it, also remove a limit from the sign-in entry, which would
 * override the saved one, and leave the rest of the entry as it is. Any other request, and a change that is
 * refused or fails, leaves the entry alone. A caller that changes the entry from several threads gives
 * `changeEntry` to do so one at a time. Throws `SignInEntryNotUpdatedError` when the limit was saved but
 * the one in the entry could not be removed.
 */
[[nodiscard]] monitoring::Response requestForUser(const std::wstring& channel, const std::string& method,
    const nlohmann::json& params, const EntryChanger& changeEntry = [](const auto& change) { change(); });

/** Remove the entry, if there is one. */
void disableAutostart();

/** The entry as registered now, or nothing when autostart is off. */
[[nodiscard]] std::optional<AutostartEntry> readAutostart();

}  // namespace sentinel::launch
