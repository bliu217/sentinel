#pragma once

#include <string>

namespace sentinel::launch {

/**
 * The owner channel that the CLI and the desktop helper reach, and on which the CLI and
 * `sentinel-background` run an owner: `default` in production, substituted in a test build.
 */
[[nodiscard]] std::wstring monitoringChannel();

}  // namespace sentinel::launch
