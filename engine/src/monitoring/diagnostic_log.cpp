#include "diagnostic_log.h"

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>

#include <windows.h>

namespace sentinel::monitoring::detail {
namespace {

constexpr std::uintmax_t LOG_BYTES = 64 * 1024;

struct HandleCloser {
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, HandleCloser>;

[[nodiscard]] std::system_error readError(DWORD error) {
    return {static_cast<int>(error), std::system_category(), "Cannot read the diagnostic log"};
}

[[nodiscard]] std::filesystem::path rotatedPath(std::filesystem::path path, const char* suffix) {
    path += suffix;
    return path;
}

/** The file's contents, or nothing when there is no such file. */
[[nodiscard]] std::string readFile(const std::filesystem::path& path) {
    // Sharing deletion lets the owner rotate the file meanwhile, which standard streams would prevent.
    const HANDLE opened = CreateFileW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (opened == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return {};
        throw readError(error);
    }
    const Handle file(opened);
    std::string contents;
    std::array<char, 4096> chunk;
    DWORD size{};
    do {
        if (!ReadFile(file.get(), chunk.data(), static_cast<DWORD>(chunk.size()), &size, nullptr)) {
            throw readError(GetLastError());
        }
        contents.append(chunk.data(), size);
    } while (size > 0);
    return contents;
}

[[nodiscard]] std::optional<Diagnostic> parseDiagnostic(const std::string& line) {
    try {
        const nlohmann::json json = nlohmann::json::parse(line);
        Diagnostic diagnostic{.utcMs = json.at("utcMs"), .source = json.at("source"),
            .operation = json.at("operation"), .message = json.at("message"), .generation = json.at("generation")};
        if (const nlohmann::json& code = json.at("code"); !code.is_null()) diagnostic.code = code.get<std::int64_t>();
        return diagnostic;
    } catch (const nlohmann::json::exception&) {
        // Such as a line cut short when its writer was ended.
        return std::nullopt;
    }
}

}  // namespace

void appendDiagnostic(const std::filesystem::path& path, const Diagnostic& diagnostic) {
    if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path());
    // Messages from Windows may not be UTF-8; what cannot be read must not lose the rest.
    const std::string line = nlohmann::json{{"utcMs", diagnostic.utcMs}, {"source", diagnostic.source},
        {"operation", diagnostic.operation}, {"generation", diagnostic.generation},
        {"code", diagnostic.code ? nlohmann::json(*diagnostic.code) : nlohmann::json(nullptr)},
        {"message", diagnostic.message}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    if (std::filesystem::exists(path) && std::filesystem::file_size(path) + line.size() > LOG_BYTES) {
        const std::filesystem::path first = rotatedPath(path, ".1");
        const std::filesystem::path second = rotatedPath(path, ".2");
        std::filesystem::remove(second);
        if (std::filesystem::exists(first)) std::filesystem::rename(first, second);
        std::filesystem::rename(path, first);
    }
    std::ofstream output(path, std::ios::app | std::ios::binary);
    output.exceptions(std::ios::failbit | std::ios::badbit);
    output << line;
    output.flush();
}

std::vector<Diagnostic> readDiagnostics(const std::filesystem::path& path) {
    // Newest file first, so that a rotation meanwhile repeats a file in order rather than missing one.
    std::string contents = readFile(path);
    for (const char* suffix : {".1", ".2"}) contents.insert(0, readFile(rotatedPath(path, suffix)));
    std::vector<Diagnostic> diagnostics;
    std::istringstream lines(std::move(contents));
    for (std::string line; std::getline(lines, line);) {
        if (std::optional<Diagnostic> diagnostic = parseDiagnostic(line)) diagnostics.push_back(std::move(*diagnostic));
    }
    return diagnostics;
}

}  // namespace sentinel::monitoring::detail
