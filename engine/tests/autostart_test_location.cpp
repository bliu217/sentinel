#include "autostart_location.h"
#include "monitoring_cli_gate.h"
#include "test_environment.h"

namespace sentinel::launch {

/**
 * Substitute only where the sign-in entries are kept when testing the production CLI and desktop helper
 * entry points. A test sets SENTINEL_TEST_REGISTRY_KEY; one that forgets to never reaches the user's own
 * entries. Every autostart command asks for this, so the event named by SENTINEL_TEST_AUTOSTART_GATE can
 * hold one up, as an entry on an unresponsive network path would.
 */
std::wstring autostartRegistryKey() {
    waitForTestGate(L"SENTINEL_TEST_AUTOSTART_GATE");
    return readTestEnvironment(L"SENTINEL_TEST_REGISTRY_KEY").value_or(L"Software\\sentinel-cli-test-unset");
}

}  // namespace sentinel::launch
