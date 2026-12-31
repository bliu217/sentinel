#include "autostart_location.h"

#include <windows.h>

namespace sentinel::cli {

/**
 * Substitute only where the sign-in entries are kept when testing the production CLI entry point. A
 * test sets SENTINEL_TEST_REGISTRY_KEY; one that forgets to never reaches the user's own entries.
 */
std::wstring autostartRegistryKey() {
    // The first call reports the size the value needs, including its terminator.
    const DWORD required = GetEnvironmentVariableW(L"SENTINEL_TEST_REGISTRY_KEY", nullptr, 0);
    if (required == 0) return L"Software\\sentinel-cli-test-unset";
    std::wstring key(required, L'\0');
    key.resize(GetEnvironmentVariableW(L"SENTINEL_TEST_REGISTRY_KEY", key.data(), required));
    return key;
}

}  // namespace sentinel::cli
