#include "channel.h"

#include <windows.h>

namespace sentinel::mcp {

/**
 * Substitute only the owner channel when testing the production adapter entry point, as
 * `monitoring_cli_paths.cpp` substitutes data paths: a test sets SENTINEL_TEST_CHANNEL so the
 * adapter talks to that test's owner and never to the user's own.
 */
std::wstring monitoringChannel() {
    // The first call reports the size the value needs, including its terminator.
    const DWORD required = GetEnvironmentVariableW(L"SENTINEL_TEST_CHANNEL", nullptr, 0);
    if (required == 0) return L"sentinel-mcp-test-unset";
    std::wstring channel(required, L'\0');
    channel.resize(GetEnvironmentVariableW(L"SENTINEL_TEST_CHANNEL", channel.data(), required));
    return channel;
}

}  // namespace sentinel::mcp
