#include "autostart_location.h"
#include "test_environment.h"

namespace sentinel::launch {

/**
 * Substitute only where the sign-in entries are kept when testing the production CLI entry point. A
 * test sets SENTINEL_TEST_REGISTRY_KEY; one that forgets to never reaches the user's own entries.
 */
std::wstring autostartRegistryKey() {
    return readTestEnvironment(L"SENTINEL_TEST_REGISTRY_KEY").value_or(L"Software\\sentinel-cli-test-unset");
}

}  // namespace sentinel::launch
