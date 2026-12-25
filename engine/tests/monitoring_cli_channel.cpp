#include "channel.h"

#include <windows.h>

namespace {

/**
 * Hold a CLI process between the end of `main` and its exit while the event named by
 * SENTINEL_TEST_EXIT_GATE is unset, so a test can observe an owner that is still closing.
 */
struct ExitGate {
    ~ExitGate() {
        wchar_t name[128]{};
        const DWORD length = GetEnvironmentVariableW(L"SENTINEL_TEST_EXIT_GATE", name, ARRAYSIZE(name));
        if (length == 0 || length >= ARRAYSIZE(name)) return;
        const HANDLE gate = OpenEventW(SYNCHRONIZE, FALSE, name);
        if (gate == nullptr) return;
        WaitForSingleObject(gate, 30'000);
        CloseHandle(gate);
    }
};
const ExitGate exitGate;

}  // namespace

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
