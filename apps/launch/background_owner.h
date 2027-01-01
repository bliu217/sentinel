#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace sentinel::launch {

/** Why nothing can be launched or registered when `backgroundExecutable` is not there. */
inline constexpr const char* MISSING_BACKGROUND_EXECUTABLE =
    "sentinel-background.exe is missing; it must be in the same folder as this executable";

/** The absolute path of the `sentinel-background.exe` beside this executable, whether or not it exists. */
[[nodiscard]] std::filesystem::path backgroundExecutable();

/**
 * First option of a `sentinel-background` that `startBackgroundOwner` launches: someone is reading why
 * it fails. Without it, the start is one at sign-in.
 */
inline constexpr const wchar_t* LAUNCHED_BY_CLI = L"--launched-by-cli";

/** What the life of a background owner depends on. */
enum class OwnerLifetime {
    /** Nothing here is known to end it with the terminal. */
    Independent,
    /** It could not leave this process's job, which Windows ends when whatever holds it, such as the terminal, does. */
    MayEndWithTerminal
};

/**
 * Start a monitoring owner on `channel` with the `sentinel-background.exe` beside this executable,
 * independent of this process and, where Windows allows it, of its terminal, keeping to a database
 * size cap already checked by `configWithDatabaseSizeCap`. Returns once that owner answers `status`;
 * throws with the reason when one is already running or it cannot be started or does not answer.
 */
[[nodiscard]] OwnerLifetime startBackgroundOwner(std::uint64_t maxDatabaseSizeMiB, const std::wstring& channel);

}  // namespace sentinel::launch
