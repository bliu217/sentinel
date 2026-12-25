#pragma once

#include <cstdint>
#include <string>

namespace sentinel::cli {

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

}  // namespace sentinel::cli
