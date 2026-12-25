#include "channel.h"
#include "sentinel/monitoring/owner_host.h"
#include "sentinel/text_encoding.h"

#include <cstdlib>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string_view>

#include <windows.h>

namespace {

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
        const HANDLE stopRequested = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        sentinel::monitoring::runOwner(config, sentinel::cli::monitoringChannel(), stopRequested);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
