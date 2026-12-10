#pragma once

#include "sentinel/monitoring/client.h"

#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace sentinel::mcp {

/** The adapter's own UTC clock, which stamps `nowUtc` into `status`. */
using UtcClock = std::function<std::chrono::system_clock::time_point()>;

/**
 * Writes one complete outgoing JSON-RPC message, without its line ending. The server calls it
 * from several threads, but never twice at once.
 */
using LineWriter = std::function<void(const std::string& line)>;

/**
 * An MCP server, speaking JSON-RPC one message per line, whose tools translate to the monitoring
 * owner's methods. Each `tools/call` is its own owner request on its own thread, so replies can
 * be written in any order. The server never starts or stops the owner: when none is running,
 * every tool says so. Destruction waits for calls in flight; a process that must exit at once
 * does not destroy it.
 */
class Server {
public:
    Server(monitoring::MonitoringClient client, UtcClock clock, LineWriter write);
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    /** Handle one incoming line: a request, a notification, or a response from the client. */
    void receive(std::string_view line);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sentinel::mcp
