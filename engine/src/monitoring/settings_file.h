#pragma once

#include <filesystem>
#include <functional>
#include <string>

namespace sentinel::monitoring::detail {

/**
 * Replace the file at `file` with `contents`, so that whenever this is interrupted the file holds either
 * all of its earlier contents or all of the new ones. Throws `std::system_error`, leaving the earlier
 * contents, when Windows refuses.
 */
void replaceSettingsFile(const std::filesystem::path& file, const std::string& contents);

/** The disk that the settings methods write to. Not a wire API. */
struct SettingsInputs {
    std::function<void(const std::filesystem::path&, const std::string&)> replaceFile{replaceSettingsFile};
};

}  // namespace sentinel::monitoring::detail
