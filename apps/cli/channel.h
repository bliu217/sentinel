#pragma once

#include <string>

namespace sentinel::cli {

/** The owner channel the CLI runs and reaches: `default` in production, substituted in a test build. */
[[nodiscard]] std::wstring monitoringChannel();

}  // namespace sentinel::cli
