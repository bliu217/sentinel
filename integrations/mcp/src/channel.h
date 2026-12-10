#pragma once

#include <string>

namespace sentinel::mcp {

/** The owner channel the adapter talks to: `default` in production, substituted in a test build. */
[[nodiscard]] std::wstring monitoringChannel();

}  // namespace sentinel::mcp
