#include "sentinel/monitoring/settings.h"

#include "settings_file.h"
#include "sentinel/monitoring_config.h"
#include "sentinel/telemetry/process_aggregator.h"
#include "sentinel/text_encoding.h"

#include <algorithm>
#include <cerrno>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <windows.h>

namespace sentinel::monitoring {
namespace {

using Json = nlohmann::json;

/** Raised only when a file could no longer be understood by an older Sentinel. */
constexpr int FORMAT_VERSION = 1;

/** A refusal is returned, never thrown past `answer`. */
struct Refusal {
    ProtocolError error;
};

[[noreturn]] void refuse(ErrorKind kind, std::string message) {
    throw Refusal{{kind, {}, std::move(message), std::nullopt}};
}

/** An exception's message as UTF-8: one with a path or Windows's own text is in the ANSI code page. */
[[nodiscard]] std::string describe(const std::exception& error) {
    return text::toUtf8(text::fromAnsiCodePage(error.what()));
}

[[nodiscard]] std::uint64_t defaultDatabaseSizeMiB() { return MonitoringConfig{}.maxDatabaseSizeMiB; }

/** A size limit that Sentinel can keep to, or nothing when `value` is not one. */
[[nodiscard]] std::optional<std::uint64_t> parseDatabaseSize(const Json& value) {
    if (!value.is_number_unsigned()) return std::nullopt;
    const auto mebibytes = value.get<std::uint64_t>();
    return isValidDatabaseSizeLimit(mebibytes) ? std::optional(mebibytes) : std::nullopt;
}

[[nodiscard]] auto findGroup(std::vector<std::wstring>& groups, const std::wstring& name) {
    return std::ranges::find_if(groups,
        [&](const std::wstring& group) { return telemetry::isSameProcessGroupName(group, name); });
}

[[nodiscard]] Json encodeGroups(const std::vector<std::wstring>& groups) {
    Json names = Json::array();
    for (const std::wstring& group : groups) names.push_back(text::toUtf8(group));
    return names;
}

[[nodiscard]] std::string encodeFile(const SavedSettings& settings) {
    return Json{{"formatVersion", FORMAT_VERSION},
        {"maxDatabaseSizeMiB", settings.maxDatabaseSizeMiB ? Json(*settings.maxDatabaseSizeMiB) : Json(nullptr)},
        {"trackedProcessGroups", encodeGroups(settings.trackedProcessGroups)}}.dump(2) + "\n";
}

/** The settings a file of this format holds, or nothing when it is damaged. */
[[nodiscard]] std::optional<SavedSettings> decodeFile(const Json& json) {
    SavedSettings settings;
    const auto size = json.find("maxDatabaseSizeMiB");
    const auto groups = json.find("trackedProcessGroups");
    if (size == json.end() || groups == json.end() || !groups->is_array()) return std::nullopt;
    if (!size->is_null()) {
        settings.maxDatabaseSizeMiB = parseDatabaseSize(*size);
        if (!settings.maxDatabaseSizeMiB) return std::nullopt;
    }
    for (const Json& item : *groups) {
        if (!item.is_string()) return std::nullopt;
        // Named again as this version names it, by which two groups saved earlier may be one.
        std::wstring name = telemetry::canonicalProcessGroupName(text::fromUtf8(item.get<std::string>()));
        if (name.empty()) return std::nullopt;
        if (findGroup(settings.trackedProcessGroups, name) == settings.trackedProcessGroups.end()) {
            settings.trackedProcessGroups.push_back(std::move(name));
        }
    }
    if (settings.trackedProcessGroups.size() > MAX_TRACKED_PROCESS_GROUPS) return std::nullopt;
    return settings;
}

[[nodiscard]] LoadedSettings unreadable(const std::string& reason) {
    return {.problem = "The saved settings cannot be read, so the defaults are in use: " + reason, .isUnreadable = true};
}

/** The file's contents, or nothing when there is no such file. Throws `std::system_error` when it cannot be read. */
[[nodiscard]] std::optional<std::string> readFile(const std::filesystem::path& file) {
    if (!std::filesystem::exists(file)) return std::nullopt;
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::system_error(errno, std::generic_category(), "Cannot open settings.json");
    std::string contents{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    if (input.bad()) throw std::system_error(EIO, std::generic_category(), "Cannot read settings.json");
    return contents;
}

/** Accept only the parameter `name`, and require it. */
[[nodiscard]] const Json& requireOnly(const Json& params, const char* name) {
    for (const auto& [given, value] : params.items()) {
        if (given != name) refuse(ErrorKind::InvalidParams, "Unknown parameter: " + given);
    }
    const auto value = params.find(name);
    if (value == params.end()) refuse(ErrorKind::InvalidParams, std::string(name) + " is required");
    return *value;
}

/** The group that `name` in `params` means, by its canonical name. */
[[nodiscard]] std::wstring requireGroup(const Json& params) {
    const Json& value = requireOnly(params, "name");
    if (!value.is_string()) refuse(ErrorKind::InvalidParams, "name must be a process group's name");
    const std::wstring name = text::fromUtf8(value.get<std::string>());
    if (name.find_first_not_of(L" \t") == std::wstring::npos) {
        refuse(ErrorKind::InvalidParams, "The process group's name is empty");
    }
    return telemetry::canonicalProcessGroupName(name);
}

void setMaxDatabaseSize(SavedSettings& settings, const Json& params) {
    settings.maxDatabaseSizeMiB = parseDatabaseSize(requireOnly(params, "maxDatabaseSizeMiB"));
    if (!settings.maxDatabaseSizeMiB) {
        refuse(ErrorKind::InvalidParams, "maxDatabaseSizeMiB must be a whole number of mebibytes from 1 to " +
            std::to_string(MAX_DATABASE_SIZE_LIMIT_MIB));
    }
}

void trackProcessGroup(SavedSettings& settings, const Json& params) {
    std::vector<std::wstring>& groups = settings.trackedProcessGroups;
    std::wstring name = requireGroup(params);
    if (findGroup(groups, name) != groups.end()) {
        refuse(ErrorKind::InvalidParams, text::toUtf8(name) + " is already tracked");
    }
    if (groups.size() == MAX_TRACKED_PROCESS_GROUPS) {
        refuse(ErrorKind::InvalidParams, "At most " + std::to_string(MAX_TRACKED_PROCESS_GROUPS) +
            " process groups can be tracked; stop tracking one first");
    }
    groups.push_back(std::move(name));
}

void untrackProcessGroup(SavedSettings& settings, const Json& params) {
    const std::wstring name = requireGroup(params);
    const auto found = findGroup(settings.trackedProcessGroups, name);
    if (found == settings.trackedProcessGroups.end()) {
        refuse(ErrorKind::InvalidParams, text::toUtf8(name) + " is not tracked");
    }
    settings.trackedProcessGroups.erase(found);
}

}  // namespace

void detail::replaceSettingsFile(const std::filesystem::path& file, const std::string& contents) {
    const auto require = [](BOOL isDone, const char* action) {
        if (!isDone) throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), action);
    };
    std::filesystem::path temporary = file;
    temporary += L".tmp";
    {
        const HANDLE opened = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        require(opened != INVALID_HANDLE_VALUE, "Cannot create settings.json.tmp");
        const std::unique_ptr<void, decltype(&CloseHandle)> output(opened, &CloseHandle);
        DWORD written{};
        require(WriteFile(output.get(), contents.data(), static_cast<DWORD>(contents.size()), &written, nullptr),
            "Cannot write settings.json.tmp");
        // Before it takes the file's place, so that a power loss cannot leave that empty.
        require(FlushFileBuffers(output.get()), "Cannot write settings.json.tmp");
    }
    require(MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH),
        "Cannot replace settings.json");
}

LoadedSettings loadSettings(const std::filesystem::path& file) {
    try {
        const std::optional<std::string> contents = readFile(file);
        if (!contents) return {};
        const Json json = Json::parse(*contents, nullptr, false);
        const auto version = json.is_object() ? json.find("formatVersion") : json.end();
        if (version != json.end() && version->is_number_unsigned()) {
            if (*version > FORMAT_VERSION) return unreadable("a newer version of Sentinel wrote settings.json");
            if (*version == FORMAT_VERSION) {
                if (std::optional<SavedSettings> settings = decodeFile(json)) return {.settings = std::move(*settings)};
            }
        }
        return {.problem = "settings.json is damaged, so the default settings are in use; "
            "the next change to the settings replaces it"};
    } catch (const std::system_error& error) {
        return unreadable(describe(error));
    }
}

struct SettingsMethods::Impl {
    const std::filesystem::path file;
    const std::uint64_t databaseSizeInUseMiB;
    const std::function<void(const std::vector<std::wstring>&)> track;
    const detail::SettingsInputs inputs;
    /** Held by a change until it is saved, so that changes happen one at a time. */
    std::mutex changing;
    /** Guarded by `changing`. */
    bool isUnreadable;
    /** Guards `settings`, never while the file is written, so that they can be read meanwhile. */
    std::mutex reading;
    SavedSettings settings;

    Impl(std::filesystem::path path, LoadedSettings loaded, std::uint64_t databaseSize,
        std::function<void(const std::vector<std::wstring>&)> tracker, detail::SettingsInputs runtime)
        : file(std::move(path)), databaseSizeInUseMiB(databaseSize), track(std::move(tracker)),
          inputs(std::move(runtime)), isUnreadable(loaded.isUnreadable), settings(std::move(loaded.settings)) {
        if (!track || !inputs.replaceFile) throw std::invalid_argument("Settings require a tracker and a file writer");
    }

    [[nodiscard]] SavedSettings read() {
        const std::lock_guard lock(reading);
        return settings;
    }

    [[nodiscard]] Json encode() {
        const SavedSettings now = read();
        return {{"maxDatabaseSizeMiB", {
                {"saved", now.maxDatabaseSizeMiB ? Json(*now.maxDatabaseSizeMiB) : Json(nullptr)},
                {"inUse", databaseSizeInUseMiB}, {"default", defaultDatabaseSizeMiB()}}},
            {"trackedProcessGroups", encodeGroups(now.trackedProcessGroups)}};
    }

    void adopt(SavedSettings next) {
        track(next.trackedProcessGroups);
        const std::lock_guard lock(reading);
        settings = std::move(next);
    }

    /** Save the settings as `edit` changes them, and only then put them into effect. */
    void change(void (*edit)(SavedSettings&, const Json&), const Json& params) {
        const std::lock_guard lock(changing);
        if (isUnreadable) {
            // What kept the file from being read at the start may have passed.
            LoadedSettings loaded = loadSettings(file);
            if (loaded.isUnreadable) {
                refuse(ErrorKind::Unavailable, "Nothing was changed, to keep the settings in the file. " + *loaded.problem);
            }
            isUnreadable = false;
            adopt(std::move(loaded.settings));
        }
        SavedSettings next = read();
        edit(next, params);
        try {
            inputs.replaceFile(file, encodeFile(next));
        } catch (const std::system_error& error) {
            refuse(ErrorKind::Unavailable, "The settings could not be saved, so nothing was changed: " + describe(error));
        }
        adopt(std::move(next));
    }
};

SettingsMethods::SettingsMethods(std::filesystem::path file, LoadedSettings loaded, std::uint64_t databaseSizeInUseMiB,
    std::function<void(const std::vector<std::wstring>&)> track)
    : SettingsMethods(std::move(file), std::move(loaded), databaseSizeInUseMiB, std::move(track), detail::SettingsInputs{}) {}

SettingsMethods::SettingsMethods(std::filesystem::path file, LoadedSettings loaded, std::uint64_t databaseSizeInUseMiB,
    std::function<void(const std::vector<std::wstring>&)> track, detail::SettingsInputs inputs)
    : impl_(std::make_unique<Impl>(std::move(file), std::move(loaded), databaseSizeInUseMiB, std::move(track),
          std::move(inputs))) {}

SettingsMethods::~SettingsMethods() = default;

std::optional<MethodAnswer> SettingsMethods::answer(const std::string& method, const Json& params) {
    try {
        if (method == "settings") {
            if (!params.empty()) refuse(ErrorKind::InvalidParams, "settings takes no parameters");
        } else if (method == SET_MAX_DATABASE_SIZE_METHOD) {
            impl_->change(setMaxDatabaseSize, params);
        } else if (method == "trackProcessGroup") {
            impl_->change(trackProcessGroup, params);
        } else if (method == "untrackProcessGroup") {
            impl_->change(untrackProcessGroup, params);
        } else {
            return std::nullopt;
        }
        return impl_->encode();
    } catch (const Refusal& refusal) {
        return refusal.error;
    }
}

}  // namespace sentinel::monitoring
