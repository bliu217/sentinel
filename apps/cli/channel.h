#pragma once

#include <string>

namespace sentinel::cli {

/**
 * The owner channel the CLI reaches, and on which it and `sentinel-background` run an owner: `default`
 * in production, substituted in a test build.
 */
[[nodiscard]] std::wstring monitoringChannel();

}  // namespace sentinel::cli
