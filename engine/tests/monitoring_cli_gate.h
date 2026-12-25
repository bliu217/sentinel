#pragma once

#include <windows.h>

/**
 * Hold this process while the event named by the environment variable `variable` is unset, for at most
 * 30 seconds, so a test can observe it there. Returns at once when no test asked for that.
 */
inline void waitForTestGate(const wchar_t* variable) {
    wchar_t name[128]{};
    const DWORD length = GetEnvironmentVariableW(variable, name, ARRAYSIZE(name));
    if (length == 0 || length >= ARRAYSIZE(name)) return;
    const HANDLE gate = OpenEventW(SYNCHRONIZE, FALSE, name);
    if (gate == nullptr) return;
    WaitForSingleObject(gate, 30'000);
    CloseHandle(gate);
}
