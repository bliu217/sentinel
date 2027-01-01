#include "channel.h"
#include "monitoring_cli_gate.h"
#include "test_environment.h"

#include <crtdbg.h>

#include <cstdlib>

namespace {

/**
 * Hold a CLI or background process between the end of `main` and its exit while the event named by
 * SENTINEL_TEST_EXIT_GATE is unset, so a test can observe an owner that is still closing. The desktop
 * helper never returns from `main`, so this does not hold it.
 */
struct ExitGate {
    ~ExitGate() { waitForTestGate(L"SENTINEL_TEST_EXIT_GATE"); }
};
const ExitGate exitGate;

}  // namespace

namespace sentinel::launch {

/**
 * Substitute only the owner channel when testing the production CLI, background and desktop helper entry
 * points, as `monitoring_cli_paths.cpp` substitutes data paths. A test sets SENTINEL_TEST_CHANNEL so that
 * they run, reach, start, and stop that test's owner; a test that forgets to never reaches the user's own.
 */
std::wstring monitoringChannel() {
    // With SENTINEL_TEST_CRASH set, fail a check of the Debug runtime, which a Release build does not
    // have, and then abort: each shows a dialog unless the process has turned it off.
    if (readTestEnvironment(L"SENTINEL_TEST_CRASH")) {
        _ASSERTE(!"Crash for a test");
        std::abort();
    }
    return readTestEnvironment(L"SENTINEL_TEST_CHANNEL").value_or(L"sentinel-cli-test-unset");
}

}  // namespace sentinel::launch
