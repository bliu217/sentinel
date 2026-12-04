#pragma once

#include <filesystem>

namespace sentinel::paths {

[[nodiscard]] std::filesystem::path localDataDirectory();
[[nodiscard]] std::filesystem::path databasePath();
[[nodiscard]] std::filesystem::path archiveDirectory();

}  // namespace sentinel::paths
