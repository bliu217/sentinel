#include "sentinel/storage/archive_manager.h"
#include "sentinel/text_encoding.h"
#include "storage/utc_milliseconds.h"

#include <nlohmann/json.hpp>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cwctype>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

namespace sentinel::storage {
namespace {

using Json = nlohmann::json;

class ArchiveLock {
public:
    explicit ArchiveLock(const std::filesystem::path& root) {
        std::filesystem::create_directories(root);
        const std::filesystem::path path = root / ".archive.lock";
        handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) throw std::runtime_error("Another archive operation is active");
    }
    ~ArchiveLock() { if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_); }
    ArchiveLock(const ArchiveLock&) = delete;
    ArchiveLock& operator=(const ArchiveLock&) = delete;

private:
    HANDLE handle_{INVALID_HANDLE_VALUE};
};

[[nodiscard]] std::wstring lower(std::wstring value) {
    std::transform(value.begin(), value.end(), value.begin(), [](wchar_t character) {
        return static_cast<wchar_t>(std::towlower(character));
    });
    return value;
}

[[nodiscard]] std::string isoTime(std::int64_t milliseconds) {
    const std::time_t seconds = static_cast<std::time_t>(milliseconds / 1000);
    std::tm utc{};
    if (gmtime_s(&utc, &seconds) != 0) throw std::runtime_error("Invalid UTC timestamp");
    std::ostringstream output;
    output << std::put_time(&utc, "%Y-%m-%dT%H:%M:%S") << '.'
           << std::setw(3) << std::setfill('0') << (milliseconds % 1000) << 'Z';
    return output.str();
}

[[nodiscard]] const char* eventName(detection::EventType type) {
    switch (type) {
    case detection::EventType::HighCpu: return "cpu_anomaly";
    case detection::EventType::HighMemory: return "memory_anomaly";
    case detection::EventType::SamplingDelay: return "collection_lag";
    }
    throw std::runtime_error("Unknown event type");
}

[[nodiscard]] const char* stateName(detection::EventState state) {
    switch (state) {
    case detection::EventState::Started: return "started";
    case detection::EventState::Stopped: return "stopped";
    case detection::EventState::Occurred: return "occurred";
    }
    throw std::runtime_error("Unknown event state");
}

[[nodiscard]] Json systemJson(const std::optional<telemetry::SystemSample>& sample) {
    if (!sample) return nullptr;
    const double total = static_cast<double>(sample->memoryUsedBytes) +
        static_cast<double>(sample->memoryAvailableBytes);
    return Json{{"timestamp", isoTime(millis(sample->utcTimestamp))},
        {"cpu_percent", sample->cpuUsagePercent},
        {"memory_percent", total > 0 ? 100.0 * static_cast<double>(sample->memoryUsedBytes) / total : 0.0},
        {"memory_used_bytes", sample->memoryUsedBytes},
        {"memory_available_bytes", sample->memoryAvailableBytes}};
}

[[nodiscard]] bool matchesApp(const telemetry::ProcessGroup& group, const ArchiveSelection& selection) {
    if (selection.applications.empty()) return true;
    const std::wstring name = lower(group.name);
    return std::any_of(selection.applications.begin(), selection.applications.end(), [&](const auto& app) {
        return name == lower(telemetry::processGroupName(app));
    });
}

[[nodiscard]] Json processGroupsJson(
    const std::vector<telemetry::ProcessGroup>& processGroups, const ArchiveSelection& selection) {
    Json groups = Json::array();
    for (const telemetry::ProcessGroup& group : processGroups) {
        if (!matchesApp(group, selection)) continue;
        groups.push_back(Json{{"name", text::toUtf8(group.name)},
            {"cpu_percent", group.cpuUsagePercent ? Json(*group.cpuUsagePercent) : Json(nullptr)},
            {"working_set_bytes", group.workingSetBytes},
            {"private_bytes", group.privateBytes},
            {"process_count", group.processCount},
            {"measured_process_count", group.measuredProcessCount ?
                Json(*group.measuredProcessCount) : Json(nullptr)}});
    }
    return groups;
}

[[nodiscard]] std::string applicationKey(const ArchiveSelection& selection) {
    std::vector<std::string> names;
    for (const std::wstring& app : selection.applications) names.push_back(text::toUtf8(lower(app)));
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    std::string result;
    for (const std::string& name : names) result += ":" + std::to_string(name.size()) + ":" + name;
    return result;
}

[[nodiscard]] bool eventMatches(const StoredAnomaly& event, const ArchiveSelection& selection) {
    if (!selection.eventTypes.empty() &&
        std::find(selection.eventTypes.begin(), selection.eventTypes.end(), event.type) == selection.eventTypes.end()) {
        return false;
    }
    if (selection.applications.empty()) return true;
    if (!event.processContext) return false;
    return std::any_of(event.processContext->groups.begin(), event.processContext->groups.end(),
        [&](const auto& group) { return matchesApp(group, selection); });
}

/** The record of `event`. `system` is the sample of its tick, if that is still saved and had one. */
[[nodiscard]] Json anomalyJson(const std::optional<telemetry::SystemSample>& system, const StoredAnomaly& event,
    const ArchiveSelection& selection, const std::string& storeId) {
    return Json{{"record_id", storeId + ":anomaly:" + std::to_string(event.id) +
            applicationKey(selection)},
        {"timestamp", isoTime(event.occurredUtcMilliseconds)},
        {"observed_at", isoTime(event.observedUtcMilliseconds)},
        {"event_type", eventName(event.type)},
        {"state", stateName(event.state)},
        {"severity", event.state == detection::EventState::Stopped ? "info" : "warning"},
        {"value", event.value},
        {"system", systemJson(system)},
        {"process_sampled_at", event.processContext ?
            Json(isoTime(millis(event.processContext->sampledAt.utc))) : Json(nullptr)},
        {"processes", event.processContext ?
            processGroupsJson(event.processContext->groups, selection) : Json::array()}};
}

[[nodiscard]] Json sampleJson(const StoredTick& tick, const ArchiveSelection& selection,
    const std::string& storeId) {
    return Json{{"record_id", storeId + ":tick:" + std::to_string(tick.id) +
            applicationKey(selection)},
        {"timestamp", isoTime(tick.utcMilliseconds)},
        {"system", systemJson(tick.system)},
        {"process_sampled_at", tick.processContext ?
            Json(isoTime(millis(tick.processContext->time.utc))) : Json(nullptr)},
        {"processes", tick.processContext ?
            processGroupsJson(tick.processContext->groups, selection) : Json::array()}};
}

void flushDurable(const std::filesystem::path& path) {
    const HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot flush archive file");
    const BOOL flushed = FlushFileBuffers(handle);
    CloseHandle(handle);
    if (flushed == 0) throw std::runtime_error("Cannot flush archive file");
}

void writeManifest(const std::filesystem::path& path, const Json& manifest) {
    const std::filesystem::path temporary = path.parent_path() / "manifest.json.tmp";
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output << manifest.dump(2) << '\n';
        output.flush();
        if (!output) throw std::runtime_error("Failed to write project manifest");
    }
    flushDurable(temporary);
    if (std::filesystem::exists(path)) {
        if (MoveFileExW(temporary.c_str(), path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
            throw std::runtime_error("Failed to replace project manifest (Windows error " +
                std::to_string(GetLastError()) + ")");
        }
    } else {
        std::filesystem::rename(temporary, path);
    }
}

[[nodiscard]] Json readManifest(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Project manifest is missing");
    Json manifest = Json::parse(input);
    if (manifest.at("schema_version") != 1) throw std::runtime_error("Unsupported project manifest version");
    return manifest;
}

void recoverFile(const std::filesystem::path& path, std::uint64_t committed) {
    if (!std::filesystem::exists(path)) {
        if (committed != 0) throw std::runtime_error("Committed archive file is missing");
        return;
    }
    const std::uint64_t length = std::filesystem::file_size(path);
    if (length < committed) throw std::runtime_error("Archive file is shorter than its committed length");
    if (length > committed) std::filesystem::resize_file(path, committed);
}

[[nodiscard]] std::unordered_set<std::string> existingIds(const std::filesystem::path& path) {
    std::unordered_set<std::string> ids;
    if (!std::filesystem::exists(path)) return ids;
    std::ifstream input(path, std::ios::binary);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty()) ids.insert(Json::parse(line).at("record_id").get<std::string>());
    }
    if (!input.eof()) throw std::runtime_error("Failed to read archive records");
    return ids;
}

void appendLine(std::ofstream& output, const Json& record, std::unordered_set<std::string>& ids) {
    const std::string id = record.at("record_id").get<std::string>();
    if (ids.insert(id).second) output << record.dump() << '\n';
    if (!output) throw std::runtime_error("Failed to append archive record");
}

}  // namespace

ArchiveManager::ArchiveManager(std::filesystem::path archiveRoot)
    : archiveRoot_(std::move(archiveRoot)) {}

std::filesystem::path ArchiveManager::projectPath(const std::string& slug) const {
    if (slug.empty() || slug.size() > 64 || slug.front() == '-' || slug.back() == '-' ||
        !std::all_of(slug.begin(), slug.end(), [](unsigned char character) {
            return std::islower(character) || std::isdigit(character) || character == '-';
        })) {
        throw std::invalid_argument("Project slug must use lowercase letters, digits, and internal hyphens");
    }
    const std::filesystem::path path = archiveRoot_ / slug;
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        throw std::invalid_argument("Archive project cannot be a link");
    }
    return path;
}

void ArchiveManager::createProject(const std::string& slug, const std::string& name) {
    if (name.empty()) throw std::invalid_argument("Project name cannot be empty");
    ArchiveLock lock(archiveRoot_);
    const std::filesystem::path project = projectPath(slug);
    if (std::filesystem::exists(project)) throw std::runtime_error("Project already exists");
    std::filesystem::create_directory(project);
    Json manifest{{"schema_version", 1}, {"project", name},
        {"created_at", isoTime(millis(std::chrono::system_clock::now()))},
        {"applications", Json::array()}, {"contains", Json::array()},
        {"files", Json::object()}, {"committed_bytes", Json::object()}};
    writeManifest(project / "manifest.json", manifest);
}

void ArchiveManager::addToProject(const std::string& slug, const ArchiveSelection& selection,
    const SQLiteReader& history) {
    if (selection.from >= selection.to) throw std::invalid_argument("Archive time range must be increasing");
    ArchiveLock lock(archiveRoot_);
    const std::filesystem::path project = projectPath(slug);
    Json manifest = readManifest(project / "manifest.json");
    const std::filesystem::path anomaliesPath = project / "anomalies.jsonl";
    const std::filesystem::path samplesPath = project / "samples.jsonl";
    recoverFile(anomaliesPath, manifest["committed_bytes"].value("anomalies", 0ULL));
    recoverFile(samplesPath, manifest["committed_bytes"].value("samples", 0ULL));
    std::unordered_set<std::string> anomalyIds = existingIds(anomaliesPath);
    std::unordered_set<std::string> sampleIds = existingIds(samplesPath);
    std::ofstream anomalyOutput(anomaliesPath, std::ios::binary | std::ios::app);
    if (!anomalyOutput) throw std::runtime_error("Cannot open anomaly archive");
    std::ofstream sampleOutput;
    if (selection.includeSamples) {
        sampleOutput.open(samplesPath, std::ios::binary | std::ios::app);
        if (!sampleOutput) throw std::runtime_error("Cannot open sample archive");
    }
    const auto addAnomaly = [&](const std::optional<telemetry::SystemSample>& system, const StoredAnomaly& event) {
        if (!eventMatches(event, selection)) return;
        appendLine(anomalyOutput, anomalyJson(system, event, selection, history.storeId()), anomalyIds);
        const std::string type = eventName(event.type);
        if (std::find(manifest["contains"].begin(), manifest["contains"].end(), type) ==
            manifest["contains"].end()) manifest["contains"].push_back(type);
    };
    std::int64_t cursorUtc = INT64_MIN;
    std::int64_t cursorId = 0;
    for (;;) {
        const std::vector<StoredTick> page = history.readTicks(selection.from, selection.to, cursorUtc, cursorId);
        if (page.empty()) break;
        for (const StoredTick& tick : page) {
            if (selection.includeSamples) {
                appendLine(sampleOutput, sampleJson(tick, selection, history.storeId()), sampleIds);
            }
            for (const StoredAnomaly& event : tick.anomalies) addAnomaly(tick.system, event);
        }
        cursorUtc = page.back().utcMilliseconds;
        cursorId = page.back().id;
    }
    // Last, so that this has those whose tick was deleted to save space only meanwhile.
    for (std::int64_t afterId = 0;;) {
        const std::vector<StoredAnomaly> page = history.readTicklessAnomalies(selection.from, selection.to, afterId);
        if (page.empty()) break;
        for (const StoredAnomaly& event : page) addAnomaly(std::nullopt, event);
        afterId = page.back().id;
    }
    anomalyOutput.flush();
    if (!anomalyOutput) throw std::runtime_error("Failed to flush anomaly archive");
    anomalyOutput.close();
    flushDurable(anomaliesPath);
    if (selection.includeSamples) {
        sampleOutput.flush();
        if (!sampleOutput) throw std::runtime_error("Failed to flush sample archive");
        sampleOutput.close();
        flushDurable(samplesPath);
    }
    for (const std::wstring& app : selection.applications) {
        const std::string name = text::toUtf8(lower(app));
        if (std::find(manifest["applications"].begin(), manifest["applications"].end(), name) ==
            manifest["applications"].end()) manifest["applications"].push_back(name);
    }
    manifest["files"]["anomalies"] = "anomalies.jsonl";
    manifest["committed_bytes"]["anomalies"] = std::filesystem::file_size(anomaliesPath);
    if (selection.includeSamples) {
        manifest["files"]["samples"] = "samples.jsonl";
        manifest["committed_bytes"]["samples"] = std::filesystem::file_size(samplesPath);
    }
    writeManifest(project / "manifest.json", manifest);
}

}  // namespace sentinel::storage
