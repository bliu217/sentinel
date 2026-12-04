#include "sentinel/paths.h"

#include <windows.h>

namespace sentinel::paths {

/**
 * Substitute only the filesystem boundary when testing the production CLI entrypoint. A test sets
 * SENTINEL_TEST_DATA_DIRECTORY so that several CLI processes, such as an owner and an archive
 * command, share one data directory; otherwise each process gets its own.
 */
std::filesystem::path localDataDirectory() {
    std::wstring shared(MAX_PATH, L'\0');
    const DWORD length = GetEnvironmentVariableW(L"SENTINEL_TEST_DATA_DIRECTORY", shared.data(),
        static_cast<DWORD>(shared.size()));
    if (length > 0 && length < shared.size()) {
        shared.resize(length);
        return shared;
    }
    return std::filesystem::temp_directory_path() /
        (L"sentinel-cli-test-" + std::to_wstring(GetCurrentProcessId()));
}

std::filesystem::path databasePath() { return localDataDirectory() / L"sentinel.db"; }
std::filesystem::path archiveDirectory() { return localDataDirectory() / L"investigations"; }

}  // namespace sentinel::paths
