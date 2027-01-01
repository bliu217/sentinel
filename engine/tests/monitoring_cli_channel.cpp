#include "channel.h"
#include "monitoring_cli_gate.h"
#include "test_environment.h"

namespace {

/**
 * Hold a CLI process between the end of `main` and its exit while the event named by
 * SENTINEL_TEST_EXIT_GATE is unset, so a test can observe an owner that is still closing.
 */
struct ExitGate {
    ~ExitGate() { waitForTestGate(L"SENTINEL_TEST_EXIT_GATE"); }
};
const ExitGate exitGate;

}  // namespace

namespace sentinel::launch {

/**
 * Substitute only the owner channel when testing the production CLI entry point, as
 * `monitoring_cli_paths.cpp` substitutes data paths. A test sets SENTINEL_TEST_CHANNEL so the CLI
 * runs, reaches, and stops that test's owner; a test that forgets to never reaches the user's own.
 */
std::wstring monitoringChannel() {
    return readTestEnvironment(L"SENTINEL_TEST_CHANNEL").value_or(L"sentinel-cli-test-unset");
}

}  // namespace sentinel::launch
