#pragma once

#include "sentinel/storage/sqlite_store.h"

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

namespace sentinel::storage {

struct ArchiveSelection {
    std::chrono::system_clock::time_point from;
    std::chrono::system_clock::time_point to;
    std::vector<std::wstring> applications;
    std::vector<detection::EventType> eventTypes;
    bool includeSamples{};
};

class ArchiveManager {
public:
    explicit ArchiveManager(std::filesystem::path archiveRoot);
    void createProject(const std::string& slug, const std::string& name);
    /** Append the selected history, read through `history`, to an existing project. */
    void addToProject(const std::string& slug, const ArchiveSelection& selection, const SQLiteReader& history);

private:
    [[nodiscard]] std::filesystem::path projectPath(const std::string& slug) const;

    std::filesystem::path archiveRoot_;
};

}  // namespace sentinel::storage
