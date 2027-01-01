#include "crash.h"
#include "requests.h"

#include <fcntl.h>
#include <io.h>

#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>

/**
 * `sentinel-desktop-helper.exe`: lets the desktop app reach the monitoring owner, start it, and manage
 * autostart (ADR 0008). Requests arrive on stdin and replies leave on stdout, one JSON object per line.
 */
int wmain() {
    sentinel::desktop::endSilentlyOnCrash();
    // Binary mode: a line ends in "\n" alone, and no byte of a message is translated.
    static_cast<void>(_setmode(_fileno(stdin), _O_BINARY));
    static_cast<void>(_setmode(_fileno(stdout), _O_BINARY));
    // Held while a whole line is written, and from the last request until exit.
    static std::mutex stdoutWriter;
    const auto write = [](const std::string& line) {
        const std::lock_guard lock(stdoutWriter);
        std::fwrite(line.data(), 1, line.size(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
    };
    std::string line;
    while (std::getline(std::cin, line)) sentinel::desktop::handleRequest(line, write);
    // The app has gone: abandon requests in flight and exit at once, without waiting for the owner.
    // The lock is never released, so no request finishing now can write part of a line before exit.
    stdoutWriter.lock();
    std::_Exit(0);
}
