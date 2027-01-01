#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>

namespace sentinel::launch {

/** Nothing can be launched or registered because `backgroundExecutable` is not there. */
class MissingBackgroundExecutableError : public std::runtime_error {
public:
    MissingBackgroundExecutableError() : std::runtime_error(
        "sentinel-background.exe is missing; it must be in the same folder as this executable") {}
};

/** The new owner ended before it answered, for the reason in `what()`. */
class OwnerEndedError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/** The new owner has not answered in the time allowed. It was left alone, so it may still start. */
class OwnerNotAnsweringError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/** The absolute path of the `sentinel-background.exe` beside this executable, whether or not it exists. */
[[nodiscard]] std::filesystem::path backgroundExecutable();

/**
 * First option of a `sentinel-background` that `startBackgroundOwner` launches, for whichever program:
 * someone is reading why it fails. Without it, the start is one at sign-in. Its text names the CLI, which
 * was once the only such program, and must stay: a `sentinel-background` of another version would refuse
 * any other text, and log that as a failed start at sign-in.
 */
inline constexpr const wchar_t* LAUNCHED_BY_CALLER = L"--launched-by-cli";

/** Exit code of a `sentinel-background` launched that way when an owner is already running; others fail with 1. */
inline constexpr int OWNER_ALREADY_RUNNING_EXIT_CODE = 2;

/** The option of `sentinel-background` that limits the database size for one run. */
inline constexpr const wchar_t* DATABASE_SIZE_OPTION = L"--max-db-size-mib";

/** What the life of a background owner depends on. */
enum class OwnerLifetime {
    /** Nothing here is known to end it with the process that started it. */
    Independent,
    /** It could not leave this process's job, which Windows ends when whatever holds it, such as a terminal, does. */
    MayEndWithCaller
};

/**
 * Start a monitoring owner on `channel` with the `sentinel-background.exe` beside this executable,
 * independent of this process and, where Windows allows it, of its terminal. It keeps to
 * `maxDatabaseSizeMiB`, already checked by `parseDatabaseSizeLimit`, for this run, or to its saved limit
 * when none is given. Returns once that owner answers `status`.
 * Otherwise throws `OwnerAlreadyRunningError`, `MissingBackgroundExecutableError`, `OwnerEndedError`,
 * `OwnerNotAnsweringError`, or, when Windows does not run the executable, another `std::runtime_error`.
 */
[[nodiscard]] OwnerLifetime startBackgroundOwner(std::optional<std::uint64_t> maxDatabaseSizeMiB,
    const std::wstring& channel);

}  // namespace sentinel::launch
