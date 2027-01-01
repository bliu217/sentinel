#include "background_owner.h"
#include "channel.h"
#include "sentinel/monitoring/client.h"
#include "sentinel/monitoring/owner_host.h"
#include "sentinel/monitoring_config.h"
#include "sentinel/text_encoding.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <future>
#include <iostream>
#include <optional>
#include <span>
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

/** The database size limit for this run, if the options give one. */
[[nodiscard]] std::optional<std::uint64_t> parseDatabaseSizeLimit(std::span<wchar_t* const> options) {
    if (options.empty()) return std::nullopt;
    if (options.size() != 2 || std::wstring_view(options[0]) != sentinel::launch::DATABASE_SIZE_OPTION) {
        throw std::invalid_argument("Usage: sentinel-background [--max-db-size-mib N]");
    }
    return sentinel::parseDatabaseSizeLimit(sentinel::text::toUtf8(options[1]));
}

}  // namespace

/**
 * The monitoring owner without a console, for autostart, `sentinel start --background` and the desktop
 * helper. It has no window to report to, so a failure to start goes to standard error, which the latter two read. At
 * sign-in nobody does: a failure is logged for `sentinel autostart status`, and finding an owner
 * already running is not one.
 */
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    std::span<wchar_t* const> options(__wargv + 1, static_cast<std::size_t>(__argc - 1));
    const bool isLaunchedByCaller = !options.empty() &&
        std::wstring_view(options[0]) == sentinel::launch::LAUNCHED_BY_CALLER;
    if (isLaunchedByCaller) options = options.subspan(1);
    try {
        const std::optional<std::uint64_t> databaseSizeLimit = parseDatabaseSizeLimit(options);
        // Reports the stop when it goes, by which time the host has ended the worker and pipe owner.
        const SessionEndHandler session;
        sentinel::monitoring::runOwner(databaseSizeLimit, sentinel::launch::monitoringChannel(), session.stopRequested());
        return 0;
    } catch (const sentinel::monitoring::OwnerAlreadyRunningError& error) {
        if (!isLaunchedByCaller) return 0;
        std::cerr << error.what() << std::endl;
        return sentinel::launch::OWNER_ALREADY_RUNNING_EXIT_CODE;
    } catch (const std::exception& error) {
        if (!isLaunchedByCaller) sentinel::monitoring::recordAutostartFailure(error.what());
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
