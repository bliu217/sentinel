#include "channel.h"
#include "sentinel/monitoring/owner_host.h"

#include <exception>
#include <iostream>

#include <windows.h>

/**
 * The monitoring owner without a console, for `sentinel start --background`. It has no window to
 * report to, so a failure to start goes to standard error, which that command reads.
 */
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    try {
        const HANDLE stopRequested = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        sentinel::monitoring::runOwner({}, sentinel::cli::monitoringChannel(), stopRequested);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
