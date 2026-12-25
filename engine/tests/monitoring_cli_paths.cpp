#include "sentinel/paths.h"

#include <windows.h>

namespace {

/**
 * Hold an owner before it creates its endpoint while the event named by SENTINEL_TEST_START_GATE is
 * unset, so a test can observe a start that takes long. Only an owner asks for its data directory
 * so early; `sentinel start --background` itself never does.
 */
void waitForStartGate() {
    wchar_t name[128]{};
    const DWORD length = GetEnvironmentVariableW(L"SENTINEL_TEST_START_GATE", name, ARRAYSIZE(name));
    if (length == 0 || length >= ARRAYSIZE(name)) return;
    const HANDLE gate = OpenEventW(SYNCHRONIZE, FALSE, name);
    if (gate == nullptr) return;
    WaitForSingleObject(gate, 30'000);
    CloseHandle(gate);
}

}  // namespace

namespace sentinel::paths {

/**
 * Substitute only the filesystem boundary when testing the production CLI entrypoint. A test sets
 * SENTINEL_TEST_DATA_DIRECTORY so that several CLI processes, such as an owner and an archive
 * command, share one data directory; otherwise each process gets its own.
 */
std::filesystem::path localDataDirectory() {
    waitForStartGate();
    // The first call reports the size the value needs, including its terminator.
    const DWORD required = GetEnvironmentVariableW(L"SENTINEL_TEST_DATA_DIRECTORY", nullptr, 0);
    if (required > 0) {
        std::wstring shared(required, L'\0');
        shared.resize(GetEnvironmentVariableW(L"SENTINEL_TEST_DATA_DIRECTORY", shared.data(), required));
        return shared;
    }
    return std::filesystem::temp_directory_path() /
        (L"sentinel-cli-test-" + std::to_wstring(GetCurrentProcessId()));
}

std::filesystem::path databasePath() { return localDataDirectory() / L"sentinel.db"; }
std::filesystem::path archiveDirectory() { return localDataDirectory() / L"investigations"; }

}  // namespace sentinel::paths
