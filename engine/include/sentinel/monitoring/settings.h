#pragma once

#include "sentinel/monitoring/client.h"
#include "sentinel/monitoring_config.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace sentinel::monitoring {

namespace detail { struct SettingsInputs; }

/** The most tracked process groups the user can choose. */
inline constexpr std::size_t MAX_TRACKED_PROCESS_GROUPS = 20;

/** What the user chose to keep across owners. */
struct SavedSettings {
    /** The database size limit, or nothing for the default. */
    std::optional<std::uint64_t> maxDatabaseSizeMiB;
    /** Canonical names, each group once, in the order they were chosen. */
    std::vector<std::wstring> trackedProcessGroups;
};

/** The settings an owner starts with, and why they are the defaults when the file did not give them. */
struct LoadedSettings {
    SavedSettings settings;
    /** What is wrong with the file, for a diagnostic. A missing file is no problem: nothing was saved yet. */
    std::optional<std::string> problem;
    /** The file may hold good settings that could not be read, so it must not be replaced. */
    bool isUnreadable{false};
};

/** Read the settings file at `file`. Never throws for a file that is missing, damaged or unreadable. */
[[nodiscard]] LoadedSettings loadSettings(const std::filesystem::path& file);

/**
 * What an owner that starts with `settings` monitors with. `maxDatabaseSizeMiB`, when given, takes the place
 * of the saved limit.
 */
[[nodiscard]] MonitoringConfig configFrom(const SavedSettings& settings,
    std::optional<std::uint64_t> maxDatabaseSizeMiB = std::nullopt);

/**
 * The owner's methods that read and change the saved settings, the only writer of their file. They need
 * neither the database nor the monitor, so they are answered whatever the monitoring state. The file is
 * written on the calling pipe thread, holding nothing that sampling or saving waits for.
 *
 * Methods, each answered with the settings as they then are:
 * - `settings {}`: `maxDatabaseSizeMiB` with the limit `saved` (null when none is), the one `inUse` by
 *   this owner, and the `default`; and `trackedProcessGroups`, by canonical name.
 * - `setMaxDatabaseSize {maxDatabaseSizeMiB}`: save the limit, which applies when an owner next starts.
 * - `trackProcessGroup {name}`, `untrackProcessGroup {name}`: change which groups every later tick saves.
 *   Names match without regard to case and by known executable alias. A name that is empty or already
 *   tracked, a group past MAX_TRACKED_PROCESS_GROUPS, and untracking a group that is not tracked are
 *   `InvalidParams`.
 * A change that cannot be saved is `Unavailable`, and leaves the settings as they were.
 */
class SettingsMethods {
public:
    /**
     * `loaded` is what `loadSettings` read from `file`, and `databaseSizeInUseMiB` the limit this owner
     * keeps to. `track` is given the tracked groups after each change to them has been saved.
     */
    SettingsMethods(std::filesystem::path file, LoadedSettings loaded, std::uint64_t databaseSizeInUseMiB,
        std::function<void(const std::vector<std::wstring>&)> track);
    SettingsMethods(std::filesystem::path file, LoadedSettings loaded, std::uint64_t databaseSizeInUseMiB,
        std::function<void(const std::vector<std::wstring>&)> track, detail::SettingsInputs inputs);
    ~SettingsMethods();
    SettingsMethods(const SettingsMethods&) = delete;
    SettingsMethods& operator=(const SettingsMethods&) = delete;
    /** Answer a settings method; nothing when `method` is not one. Safe to call from several threads. */
    [[nodiscard]] std::optional<MethodAnswer> answer(const std::string& method, const nlohmann::json& params);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sentinel::monitoring
