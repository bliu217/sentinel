#include "monitoring_cli_gate.h"
#include "sentinel/paths.h"
#include "test_environment.h"

#include <windows.h>

namespace sentinel::paths {

/**
 * Substitute only the filesystem boundary when testing the production CLI entrypoint. A test sets
 * SENTINEL_TEST_DATA_DIRECTORY so that several CLI processes, such as an owner and an archive
 * command, share one data directory; otherwise each process gets its own.
 */
std::filesystem::path localDataDirectory() {
    // Hold an owner before it creates its endpoint, so a test can observe a start that takes long. Only
    // an owner asks for its data directory so early; `sentinel start --background` itself never does.
    waitForTestGate(L"SENTINEL_TEST_START_GATE");
    if (const std::optional<std::wstring> shared = readTestEnvironment(L"SENTINEL_TEST_DATA_DIRECTORY")) return *shared;
    return std::filesystem::temp_directory_path() /
        (L"sentinel-cli-test-" + std::to_wstring(GetCurrentProcessId()));
}

std::filesystem::path databasePath() { return localDataDirectory() / L"sentinel.db"; }
std::filesystem::path archiveDirectory() { return localDataDirectory() / L"investigations"; }

}  // namespace sentinel::paths
