#pragma once

#include "sentinel/monitoring/monitor.h"

#include <filesystem>
#include <vector>

namespace sentinel::monitoring::detail {

/** What a diagnostic is about when an owner began monitoring. */
inline constexpr const char* OWNER_SOURCE = "owner";
/** What a diagnostic is about when a start at sign-in failed, which leaves no owner to report it. */
inline constexpr const char* AUTOSTART_SOURCE = "autostart";
inline constexpr const char* START_OPERATION = "start";

/**
 * Append to the JSONL log at `path`, rotating it to `.1` and `.2` so that three finite files are kept.
 * Deliberately independent of SQLite. Throws when the diagnostic cannot be written.
 */
void appendDiagnostic(const std::filesystem::path& path, const Diagnostic& diagnostic);

/**
 * Everything the log at `path` and its rotated files still hold, in the order it was written, without
 * hindering an owner that writes to them. Lines that are not whole diagnostics are skipped.
 */
[[nodiscard]] std::vector<Diagnostic> readDiagnostics(const std::filesystem::path& path);

}  // namespace sentinel::monitoring::detail
