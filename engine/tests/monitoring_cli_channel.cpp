#include "channel.h"

#include <windows.h>

namespace sentinel::cli {

/**
 * Substitute only the owner channel when testing the production CLI entry point, as
 * `monitoring_cli_paths.cpp` substitutes data paths. A test sets SENTINEL_TEST_CHANNEL so the CLI
 * runs, reaches, and stops that test's owner; a test that forgets to never reaches the user's own.
 */
std::wstring monitoringChannel() {
    // The first call reports the size the value needs, including its terminator.
    const DWORD required = GetEnvironmentVariableW(L"SENTINEL_TEST_CHANNEL", nullptr, 0);
    if (required == 0) return L"sentinel-cli-test-unset";
    std::wstring channel(required, L'\0');
    channel.resize(GetEnvironmentVariableW(L"SENTINEL_TEST_CHANNEL", channel.data(), required));
    return channel;
}

}  // namespace sentinel::cli
