#include "channel.h"
#include "sentinel/mcp/server.h"

#include <fcntl.h>
#include <io.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>

/**
 * `sentinel-mcp.exe`: an MCP server over stdio, launched by an MCP client such as Claude Code.
 * stdout carries only MCP messages, one per line; diagnostics go to stderr.
 */
int wmain() {
    // Binary mode: a line ends in "\n" alone, and no byte of a message is translated.
    static_cast<void>(_setmode(_fileno(stdin), _O_BINARY));
    static_cast<void>(_setmode(_fileno(stdout), _O_BINARY));
    try {
        sentinel::mcp::Server server(sentinel::monitoring::MonitoringClient(sentinel::mcp::monitoringChannel()),
            [] { return std::chrono::system_clock::now(); },
            [](const std::string& line) {
                std::fwrite(line.data(), 1, line.size(), stdout);
                std::fputc('\n', stdout);
                std::fflush(stdout);
            });
        std::string line;
        while (std::getline(std::cin, line)) server.receive(line);
        // The client has gone: abandon calls in flight and exit at once, without waiting for the owner.
        std::fflush(stdout);
        std::_Exit(0);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "sentinel-mcp: %s\n", error.what());
        return 1;
    }
}
