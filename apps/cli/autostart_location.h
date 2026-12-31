#pragma once

#include <string>

namespace sentinel::cli {

/**
 * The key under HKEY_CURRENT_USER that holds the user's `Run` key and Startup apps switches: Windows's
 * own in production, substituted in a test build.
 */
[[nodiscard]] std::wstring autostartRegistryKey();

}  // namespace sentinel::cli
