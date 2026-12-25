#include "channel.h"
#include "sentinel/monitoring/owner_host.h"
#include "sentinel/text_encoding.h"

#include <cstdlib>
#include <exception>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

#include <windows.h>

namespace {

/**
 * Sets an event when Windows ends the session, and holds Windows back until the owner has stopped.
 *
 * Windows announces a sign-out, restart, or shutdown only to top-level windows, so this keeps one
 * that is never shown, on a thread of its own. A message-only window would not be told.
 */
class SessionEndHandler {
public:
    SessionEndHandler()
        : stopRequested_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
          ownerStopped_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {
        if (stopRequested_ == nullptr || ownerStopped_ == nullptr) {
            throw std::runtime_error("Failed to create the session-end events");
        }
        std::promise<HWND> created;
        std::future<HWND> window = created.get_future();
        thread_ = std::jthread([this](std::promise<HWND> promise) { run(std::move(promise)); },
            std::move(created));
        window_ = window.get();
        if (window_ == nullptr) throw std::runtime_error("Failed to create the session-end window");
    }
    ~SessionEndHandler() {
        SetEvent(ownerStopped_);
        PostMessageW(window_, CLOSE_WINDOW, 0, 0);
    }
    SessionEndHandler(const SessionEndHandler&) = delete;
    SessionEndHandler& operator=(const SessionEndHandler&) = delete;
    /** Set once the session ends or, through `runOwner`, a client's `stop` asks the owner to stop. */
    [[nodiscard]] HANDLE stopRequested() const noexcept { return stopRequested_; }
private:
    static constexpr UINT CLOSE_WINDOW = WM_APP;

    void run(std::promise<HWND> created) {
        WNDCLASSW type{};
        type.lpfnWndProc = onMessage;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"SentinelBackgroundOwner";
        HWND window = nullptr;
        if (RegisterClassW(&type) != 0) {
            window = CreateWindowExW(0, type.lpszClassName, L"Sentinel", WS_OVERLAPPED, 0, 0, 0, 0,
                nullptr, nullptr, type.hInstance, nullptr);
        }
        // Set before the loop below, which is what delivers other processes' messages.
        if (window != nullptr) SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        created.set_value(window);
        if (window == nullptr) return;
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) DispatchMessageW(&message);
    }

    static LRESULT CALLBACK onMessage(HWND window, UINT message, WPARAM first, LPARAM second) {
        const auto* handler = reinterpret_cast<const SessionEndHandler*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        switch (message) {
        case WM_ENDSESSION:
            // False when the sign-out or shutdown was cancelled after all.
            if (first != FALSE && handler != nullptr) {
                SetEvent(handler->stopRequested_);
                // Windows may end the process as soon as this returns, and does so by itself after a
                // few seconds, so the wait needs no limit of its own.
                WaitForSingleObject(handler->ownerStopped_, INFINITE);
            }
            return 0;
        case WM_CLOSE:
            // A request to close, such as `taskkill` without /F, is a request to stop.
            if (handler != nullptr) SetEvent(handler->stopRequested_);
            return 0;
        case CLOSE_WINDOW:
            DestroyWindow(window);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(window, message, first, second);
        }
    }

    // Never closed, so that they last until the process exits whatever is still waiting on them.
    HANDLE stopRequested_;
    HANDLE ownerStopped_;
    HWND window_{};
    // Last, so that it has ended before the members it uses go.
    std::jthread thread_;
};

[[nodiscard]] sentinel::MonitoringConfig parseConfig(int argc, wchar_t* argv[]) {
    if (argc == 1) return {};
    if (argc != 3 || std::wstring_view(argv[1]) != L"--max-db-size-mib") {
        throw std::invalid_argument("Usage: sentinel-background [--max-db-size-mib N]");
    }
    return sentinel::monitoring::configWithDatabaseSizeCap(sentinel::text::toUtf8(argv[2]));
}

}  // namespace

/**
 * The monitoring owner without a console, for `sentinel start --background`. It has no window to
 * report to, so a failure to start goes to standard error, which that command reads.
 */
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    try {
        const sentinel::MonitoringConfig config = parseConfig(__argc, __wargv);
        // Reports the stop when it goes, by which time the host has ended the worker and pipe owner.
        const SessionEndHandler session;
        sentinel::monitoring::runOwner(config, sentinel::cli::monitoringChannel(), session.stopRequested());
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
