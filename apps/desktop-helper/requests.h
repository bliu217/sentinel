#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace sentinel::desktop {

/**
 * Takes one whole reply line, without its line ending. Called from several threads at once, including the
 * one that reads requests, so it must not wait for the app to read the line.
 */
using LineWriter = std::function<void(const std::string& line)>;

/**
 * Carry out one request line from the desktop app and reply to it; the README's "Desktop helper"
 * section is the contract. Whatever may take time is carried out on another thread, which may still run
 * and write after this returns: each query and start on one of its own, and the autostart commands on one
 * that they share. Every failure becomes an error reply.
 */
void handleRequest(std::string_view line, const LineWriter& write) noexcept;

}  // namespace sentinel::desktop
