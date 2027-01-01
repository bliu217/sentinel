#pragma once

#include <cstdint>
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
    bool hasExecutable{false};
    StartupAppsSwitch startupApps{StartupAppsSwitch::On};
};

/**
 * Register the `sentinel-background.exe` beside this executable to start at every sign-in, replacing
 * any earlier entry, with a database size cap already checked by `configWithDatabaseSizeCap` if one is
 * given. Throws, changing nothing, when that executable is missing, as `MissingBackgroundExecutableError`,
 * or the command is too long for Windows. The Startup apps switch is left as it is, so the returned
 * entry may still be switched off.
 */
[[nodiscard]] AutostartEntry enableAutostart(std::optional<std::uint64_t> maxDatabaseSizeMiB);

/** Remove the entry, if there is one. */
void disableAutostart();

/** The entry as registered now, or nothing when autostart is off. */
[[nodiscard]] std::optional<AutostartEntry> readAutostart();

}  // namespace sentinel::launch
