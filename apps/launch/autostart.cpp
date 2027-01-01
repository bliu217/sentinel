#include "autostart.h"

#include "autostart_location.h"
#include "background_owner.h"
#include "sentinel/monitoring_config.h"
#include "sentinel/text_encoding.h"

#include <array>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#include <windows.h>
#include <shellapi.h>

namespace sentinel::launch {
namespace {

constexpr const wchar_t* VALUE_NAME = L"Sentinel";
// The longest command line Windows documents for a `Run` value.
constexpr std::size_t MAX_COMMAND_CHARACTERS = 260;

struct LocalMemoryFreer {
    void operator()(void* memory) const noexcept { LocalFree(memory); }
};

void requireSuccess(LSTATUS result, const std::string& action) {
    if (result != ERROR_SUCCESS) {
        throw std::runtime_error(action + ": " + std::system_category().message(static_cast<int>(result)));
    }
}

[[nodiscard]] std::wstring runKey() { return autostartRegistryKey() + L"\\Run"; }

/** The registered command, or nothing when there is no entry. */
[[nodiscard]] std::optional<std::wstring> readCommand() {
    const std::wstring key = runKey();
    while (true) {
        DWORD bytes{};
        LSTATUS result = RegGetValueW(HKEY_CURRENT_USER, key.c_str(), VALUE_NAME, RRF_RT_REG_SZ, nullptr,
            nullptr, &bytes);
        std::wstring command(bytes / sizeof(wchar_t) + 1, L'\0');
        if (result == ERROR_SUCCESS) {
            bytes = static_cast<DWORD>(command.size() * sizeof(wchar_t));
            result = RegGetValueW(HKEY_CURRENT_USER, key.c_str(), VALUE_NAME, RRF_RT_REG_SZ, nullptr,
                command.data(), &bytes);
        }
        if (result == ERROR_FILE_NOT_FOUND) return std::nullopt;
        // Replaced by a longer one in between.
        if (result == ERROR_MORE_DATA) continue;
        requireSuccess(result, "Cannot read the autostart entry");
        command.resize(command.find(L'\0'));
        return command;
    }
}

/** The executable and options of a command line; empty when it names none. */
[[nodiscard]] std::vector<std::wstring> splitCommand(const std::wstring& command) {
    // Of an empty command line Windows makes the path of the calling program.
    if (command.empty()) return {};
    int count{};
    const std::unique_ptr<wchar_t*, LocalMemoryFreer> arguments(CommandLineToArgvW(command.c_str(), &count));
    if (!arguments) return {};
    return {arguments.get(), arguments.get() + count};
}

[[nodiscard]] bool hasExecutable(const std::wstring& command) {
    const std::vector<std::wstring> arguments = splitCommand(command);
    std::error_code ignored;
    return !arguments.empty() && std::filesystem::is_regular_file(arguments.front(), ignored);
}

/** Whether a split command has a size limit as its only option, with any value. */
[[nodiscard]] bool hasSizeLimit(const std::vector<std::wstring>& arguments) {
    return arguments.size() == 3 && arguments[1] == DATABASE_SIZE_OPTION;
}

/** The limit in `command` that Sentinel can keep to. */
[[nodiscard]] std::optional<std::uint64_t> readSizeLimit(const std::wstring& command) {
    const std::vector<std::wstring> arguments = splitCommand(command);
    if (!hasSizeLimit(arguments)) return std::nullopt;
    try {
        return parseDatabaseSizeLimit(text::toUtf8(arguments[2]));
    } catch (const std::exception&) {
        // Not a limit, with which an owner would refuse to start.
        return std::nullopt;
    }
}

void writeCommand(const std::wstring& command) {
    requireSuccess(RegSetKeyValueW(HKEY_CURRENT_USER, runKey().c_str(), VALUE_NAME, REG_SZ, command.c_str(),
        static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t))), "Cannot write the autostart entry");
}

/**
 * Windows keeps no value until the user first turns the entry off. The value is 12 bytes: a state whose
 * lowest bit means off, and when it was turned off. States beyond those seen are not guessed at.
 */
[[nodiscard]] StartupAppsSwitch readStartupAppsSwitch() {
    const std::wstring key = autostartRegistryKey() + L"\\Explorer\\StartupApproved\\Run";
    std::array<DWORD, 3> value{};
    DWORD bytes = sizeof(value);
    const LSTATUS result = RegGetValueW(HKEY_CURRENT_USER, key.c_str(), VALUE_NAME, RRF_RT_REG_BINARY, nullptr,
        value.data(), &bytes);
    if (result == ERROR_FILE_NOT_FOUND) return StartupAppsSwitch::On;
    if (result != ERROR_SUCCESS || bytes != sizeof(value)) return StartupAppsSwitch::Unknown;
    switch (value[0]) {
    case 0:
    case 2:
    case 6:
        return StartupAppsSwitch::On;
    case 1:
    case 3:
    case 7:
        return StartupAppsSwitch::Off;
    default:
        return StartupAppsSwitch::Unknown;
    }
}

/** The command that starts this installation with `limit`. */
[[nodiscard]] std::wstring makeCommand(std::optional<std::uint64_t> limit) {
    const std::filesystem::path executable = backgroundExecutable();
    if (!std::filesystem::is_regular_file(executable)) throw MissingBackgroundExecutableError();
    std::wstring command = L"\"" + executable.wstring() + L"\"";
    if (limit) command += L" " + std::wstring(DATABASE_SIZE_OPTION) + L" " + std::to_wstring(*limit);
    if (command.size() > MAX_COMMAND_CHARACTERS) {
        throw std::runtime_error("The autostart command would be " + std::to_string(command.size()) +
            " characters, but Windows allows " + std::to_string(MAX_COMMAND_CHARACTERS) +
            "; move Sentinel to a folder with a shorter path");
    }
    return command;
}

/** Remove a limit from the registered command, if it has one, and leave the rest as it is. */
void removeSizeLimit() {
    const std::optional<std::wstring> command = readCommand();
    if (!command) return;
    const std::vector<std::wstring> arguments = splitCommand(*command);
    if (hasSizeLimit(arguments)) writeCommand(L"\"" + arguments.front() + L"\"");
}

}  // namespace

SignInEntryNotUpdatedError::SignInEntryNotUpdatedError(const std::runtime_error& reason)
    : std::runtime_error(std::string("The limit was saved, but the sign-in entry was not updated, and a limit in "
          "it would override the saved one: ") + reason.what()) {}

AutostartEntry enableAutostart() {
    std::optional<std::uint64_t> limit;
    try {
        if (const std::optional<std::wstring> earlier = readCommand()) limit = readSizeLimit(*earlier);
    } catch (const std::runtime_error&) {
        // An entry that cannot be read has no limit that works either, and is replaced.
    }
    std::wstring command = makeCommand(limit);
    writeCommand(command);
    return {.command = std::move(command), .maxDatabaseSizeMiB = limit, .hasExecutable = true,
        .startupApps = readStartupAppsSwitch()};
}

AutostartEntry enableAutostart(const std::function<void()>& saveLimit) {
    std::wstring command = makeCommand(std::nullopt);
    saveLimit();
    try {
        writeCommand(command);
    } catch (const std::runtime_error& error) {
        throw SignInEntryNotUpdatedError(error);
    }
    return {.command = std::move(command), .hasExecutable = true, .startupApps = readStartupAppsSwitch()};
}

monitoring::Response requestForUser(const std::wstring& channel, const std::string& method,
    const nlohmann::json& params, const EntryChanger& changeEntry) {
    monitoring::Response response = monitoring::MonitoringClient(channel).request(method, params);
    if (method == monitoring::SET_MAX_DATABASE_SIZE_METHOD && !response.error) {
        try {
            changeEntry(removeSizeLimit);
        } catch (const std::runtime_error& error) {
            throw SignInEntryNotUpdatedError(error);
        }
    }
    return response;
}

void disableAutostart() {
    const LSTATUS result = RegDeleteKeyValueW(HKEY_CURRENT_USER, runKey().c_str(), VALUE_NAME);
    if (result != ERROR_FILE_NOT_FOUND) requireSuccess(result, "Cannot remove the autostart entry");
}

std::optional<AutostartEntry> readAutostart() {
    std::optional<std::wstring> command = readCommand();
    if (!command) return std::nullopt;
    const bool isExecutablePresent = hasExecutable(*command);
    const std::optional<std::uint64_t> limit = readSizeLimit(*command);
    return AutostartEntry{.command = std::move(*command), .maxDatabaseSizeMiB = limit, .hasExecutable = isExecutablePresent,
        .startupApps = readStartupAppsSwitch()};
}

}  // namespace sentinel::launch
