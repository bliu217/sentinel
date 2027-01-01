#pragma once

#include <cstdint>
#include <functional>
#include <optional>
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

/**
 * Register the `sentinel-background.exe` beside this executable to start at every sign-in, replacing
 * any earlier entry but keeping a database size limit in its command. Throws, changing nothing, when that
 * executable is missing, as `MissingBackgroundExecutableError`, or the command is too long for Windows.
 * The Startup apps switch is left as it is, so the returned entry may still be switched off.
 */
[[nodiscard]] AutostartEntry enableAutostart();

/**
 * The same, but without a limit in the command, because `saveLimit` saves one instead. It is called once
 * nothing but Windows refusing the change can fail; when it throws, nothing is registered.
 */
[[nodiscard]] AutostartEntry enableAutostart(const std::function<void()>& saveLimit);

/** Remove a database size limit from the registered command, if it has one, and leave the rest as it is. */
void removeAutostartSizeLimit();

/** Remove the entry, if there is one. */
void disableAutostart();

/** The entry as registered now, or nothing when autostart is off. */
[[nodiscard]] std::optional<AutostartEntry> readAutostart();

}  // namespace sentinel::launch
