#include "sentinel/monitoring/client.h"

#include <windows.h>
#include <thread>

namespace {

// Console-control exit codes; an attach failure reports ATTACH_FAILURE_BASE + the Win32 error.
constexpr int INTERRUPT_NOT_SENT = 6;
constexpr int CONSOLE_WINDOW_MISSING = 7;
constexpr int CLOSE_NOT_POSTED = 8;
constexpr int ATTACH_FAILURE_BASE = 1000;

}  // namespace

/** Separate-process fixture; no test controls are added to the product CLI. */
int wmain(int argc, wchar_t* argv[]) {
    if (argc == 3 && (std::wstring_view(argv[1]) == L"--interrupt" || std::wstring_view(argv[1]) == L"--break")) {
        const DWORD event = std::wstring_view(argv[1]) == L"--break" ? CTRL_BREAK_EVENT : CTRL_C_EVENT;
        const DWORD processId = static_cast<DWORD>(std::stoul(argv[2]));
        FreeConsole();
        if (!AttachConsole(processId)) return ATTACH_FAILURE_BASE + static_cast<int>(GetLastError());
        // Ctrl+C can simply be ignored here; Ctrl+Break ends this helper too unless a handler takes it.
        SetConsoleCtrlHandler(nullptr, TRUE);
        SetConsoleCtrlHandler([](DWORD) -> BOOL { return TRUE; }, TRUE);
        const BOOL sent = GenerateConsoleCtrlEvent(event, 0);
        Sleep(100);
        FreeConsole();
        return sent ? 0 : INTERRUPT_NOT_SENT;
    }
    if (argc == 3 && std::wstring_view(argv[1]) == L"--close-console") {
        // Close the target's console window, as a user would, without staying attached to it.
        const DWORD processId = static_cast<DWORD>(std::stoul(argv[2]));
        FreeConsole();
        if (!AttachConsole(processId)) return ATTACH_FAILURE_BASE + static_cast<int>(GetLastError());
        const HWND window = GetConsoleWindow();
        FreeConsole();
        if (window == nullptr) return CONSOLE_WINDOW_MISSING;
        return PostMessageW(window, WM_CLOSE, 0, 0) ? 0 : CLOSE_NOT_POSTED;
    }
    if (argc != 4) return 2;
    const HANDLE stop = OpenEventW(SYNCHRONIZE, FALSE, argv[3]);
    if (!stop) return 3;
    try {
        const std::filesystem::path directory(argv[1]);
        sentinel::monitoring::Monitor monitor({}, directory / "sentinel.db", directory / "diagnostics.log");
        sentinel::monitoring::MonitoringOwner owner([&] { return monitor.read(); }, argv[2]);
        std::jthread worker([&](std::stop_token token) { monitor.run(token); });
        WaitForSingleObject(stop, INFINITE);
        worker.request_stop();
        worker.join();
    } catch (const std::exception&) {
        CloseHandle(stop);
        return 4;
    }
    CloseHandle(stop);
    return 0;
}
