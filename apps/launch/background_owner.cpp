#include "background_owner.h"

#include "sentinel/monitoring/client.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <windows.h>

namespace sentinel::launch {
namespace {

// How long a new owner may take to answer before the command reports a failure.
constexpr std::chrono::seconds ANSWER_WAIT{10};
constexpr DWORD POLL_MILLISECONDS = 20;

struct HandleCloser {
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, HandleCloser>;

[[nodiscard]] std::runtime_error windowsError(const std::string& action, DWORD error) {
    return std::runtime_error(action + ": " + std::system_category().message(static_cast<int>(error)));
}

/**
 * Whether Windows ends every process in this process's job once the job's last handle closes. Of nested
 * jobs Windows describes only the innermost, so one further out that does so goes unnoticed.
 */
[[nodiscard]] bool isJobEndedOnClose() {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    return QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &limits, sizeof(limits), nullptr) &&
        (limits.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) != 0;
}

/** A startup attribute that lets a new process inherit one handle and no other. */
class InheritOnly {
public:
    explicit InheritOnly(HANDLE handle) : handle_(handle) {
        SIZE_T size{};
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        buffer_.resize(size);
        if (!InitializeProcThreadAttributeList(get(), 1, 0, &size)) {
            throw windowsError("Cannot prepare the background owner", GetLastError());
        }
        if (!UpdateProcThreadAttribute(get(), 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &handle_, sizeof(handle_),
                nullptr, nullptr)) {
            const DWORD error = GetLastError();
            DeleteProcThreadAttributeList(get());
            throw windowsError("Cannot prepare the background owner", error);
        }
    }
    ~InheritOnly() { DeleteProcThreadAttributeList(get()); }
    InheritOnly(const InheritOnly&) = delete;
    InheritOnly& operator=(const InheritOnly&) = delete;
    [[nodiscard]] LPPROC_THREAD_ATTRIBUTE_LIST get() noexcept {
        return reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer_.data());
    }
private:
    HANDLE handle_;
    std::vector<std::byte> buffer_;
};

/** A `sentinel-background.exe` this process launched, and the pipe on which it says why it failed. */
class BackgroundProcess {
public:
    BackgroundProcess(const std::filesystem::path& executable, const std::wstring& arguments) {
        SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        HANDLE read{};
        HANDLE write{};
        if (!CreatePipe(&read, &write, &inheritable, 0)) {
            throw windowsError("Cannot prepare the background owner", GetLastError());
        }
        failure_ = Handle(read);
        const Handle childError(write);
        // Only its standard error: the caller's other handles, such as redirected output, stay the caller's.
        InheritOnly inherited(childError.get());
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        // It shows no window, so Windows must not show a busy cursor while waiting for one.
        startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_FORCEOFFFEEDBACK;
        startup.StartupInfo.hStdError = childError.get();
        startup.lpAttributeList = inherited.get();
        std::wstring command = L"\"" + executable.wstring() + L"\" " + arguments;
        PROCESS_INFORMATION started{};
        const auto create = [&](DWORD flags) {
            // Its own folder as the current directory, so it does not keep the terminal's folder in use.
            return CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                flags | EXTENDED_STARTUPINFO_PRESENT, nullptr, executable.parent_path().c_str(),
                &startup.StartupInfo, &started) ? ERROR_SUCCESS : GetLastError();
        };
        // Leave a job that would end the owner along with its terminal, unless the job forbids it.
        DWORD error = create(CREATE_BREAKAWAY_FROM_JOB);
        if (error == ERROR_ACCESS_DENIED) {
            error = create(0);
            // It is then in the same job as this process.
            if (isJobEndedOnClose()) lifetime_ = OwnerLifetime::MayEndWithCaller;
        }
        if (error != ERROR_SUCCESS) {
            if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
                throw MissingBackgroundExecutableError();
            }
            throw windowsError("Cannot start sentinel-background.exe", error);
        }
        CloseHandle(started.hThread);
        process_ = Handle(started.hProcess);
        id_ = started.dwProcessId;
    }
    [[nodiscard]] DWORD getId() const noexcept { return id_; }
    [[nodiscard]] OwnerLifetime getLifetime() const noexcept { return lifetime_; }
    [[nodiscard]] bool waitForExit(DWORD milliseconds) const {
        return WaitForSingleObject(process_.get(), milliseconds) == WAIT_OBJECT_0;
    }
    /** Throw why it failed, once it has exited: what it printed, or else its exit code. */
    [[noreturn]] void throwFailure() const {
        DWORD code{};
        GetExitCodeProcess(process_.get(), &code);
        if (code == OWNER_ALREADY_RUNNING_EXIT_CODE) throw monitoring::OwnerAlreadyRunningError();
        std::string text;
        std::array<char, 512> chunk;
        DWORD size{};
        while (ReadFile(failure_.get(), chunk.data(), static_cast<DWORD>(chunk.size()), &size, nullptr) && size > 0) {
            text.append(chunk.data(), size);
        }
        text.erase(text.find_last_not_of("\r\n") + 1);
        throw OwnerEndedError(!text.empty() ? text :
            "The background monitoring owner ended while starting, with exit code " + std::to_string(code));
    }
private:
    Handle failure_;
    Handle process_;
    DWORD id_{};
    OwnerLifetime lifetime_{OwnerLifetime::Independent};
};

[[nodiscard]] bool isAnyOwnerAnswering(const monitoring::MonitoringClient& client) {
    try {
        static_cast<void>(client.request("status"));
        return true;
    } catch (const monitoring::ConnectionError&) {
        return false;
    }
}

[[nodiscard]] BackgroundProcess launch(const std::wstring& arguments, const monitoring::MonitoringClient& client) {
    try {
        return BackgroundProcess(backgroundExecutable(), arguments);
    } catch (const std::runtime_error&) {
        // A new owner reports this itself, but none was launched to do so.
        if (isAnyOwnerAnswering(client)) throw monitoring::OwnerAlreadyRunningError();
        throw;
    }
}

}  // namespace

std::filesystem::path backgroundExecutable() {
    std::wstring path(32768, L'\0');
    const DWORD size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (size == 0 || size == path.size()) throw std::runtime_error("Cannot locate the Sentinel executable");
    path.resize(size);
    return std::filesystem::path(path).replace_filename(L"sentinel-background.exe");
}

OwnerLifetime startBackgroundOwner(std::optional<std::uint64_t> maxDatabaseSizeMiB, const std::wstring& channel) {
    const monitoring::MonitoringClient client(channel);
    std::wstring arguments = LAUNCHED_BY_CALLER;
    if (maxDatabaseSizeMiB) {
        arguments += L" " + std::wstring(DATABASE_SIZE_OPTION) + L" " + std::to_wstring(*maxDatabaseSizeMiB);
    }
    const BackgroundProcess owner = launch(arguments, client);
    const auto deadline = std::chrono::steady_clock::now() + ANSWER_WAIT;
    while (std::chrono::steady_clock::now() < deadline) {
        // Another owner may be the one answering, while the new one is about to be refused.
        if (client.isOwnerAnswering(owner.getId())) return owner.getLifetime();
        if (owner.waitForExit(POLL_MILLISECONDS)) owner.throwFailure();
    }
    throw OwnerNotAnsweringError("The background monitoring owner has not answered after " +
        std::to_string(ANSWER_WAIT.count()) + " seconds; it may still start, so check `sentinel status`");
}

}  // namespace sentinel::launch
