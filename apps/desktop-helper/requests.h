#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace sentinel::desktop {

/** Writes one whole reply line, without its line ending. Called from several threads at once. */
using LineWriter = std::function<void(const std::string& line)>;

/**
 * Carry out one request line from the desktop app and reply to it; the README's "Desktop helper"
 * section is the contract. A request that waits for the owner is carried out on a thread of its own,
 * which may still run and write after this returns. Every failure becomes an error reply.
 */
void handleRequest(std::string_view line, const LineWriter& write) noexcept;

}  // namespace sentinel::desktop
