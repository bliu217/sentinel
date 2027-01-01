#pragma once

#include "current_user_sid.h"

#include <gtest/gtest.h>
#include <windows.h>
#include <sddl.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

/** What several test executables need to run Sentinel's own executables and to stand in for an owner. */

struct HandleCloser {
    void operator()(HANDLE handle) const noexcept {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
};
using Handle = std::unique_ptr<void, HandleCloser>;

/** The directory of this test binary, where the build writes every executable. */
[[nodiscard]] inline std::filesystem::path executableDirectory() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return std::filesystem::path(path).parent_path();
}

[[nodiscard]] inline std::wstring quote(const std::filesystem::path& path) { return L"\"" + path.wstring() + L"\""; }

/** The contents of a file, which must exist. */
[[nodiscard]] inline std::string readFile(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot read " + path.string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

/** The endpoint of the owner on `channel`, for tests that serve or reach it without the shared client. */
[[nodiscard]] inline std::wstring pipeName(const std::wstring& channel) {
    return L"\\\\.\\pipe\\Sentinel-" + currentUserSid() + L"-" + channel;
}

/** A hand-written owner endpoint on `channel` that answers one request with a fixed response. */
class ScriptedOwner {
public:
    ScriptedOwner(const std::wstring& channel, std::string response)
        : name_(pipeName(channel)),
          pipe_(CreateNamedPipeW(name_.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
              PIPE_TYPE_BYTE | PIPE_WAIT, 1, 0, 0, 0, nullptr)),
          server_([this, response = std::move(response)] { serve(response); }) {}
    ~ScriptedOwner() {
        // Release a server still waiting because the client never connected.
        const Handle unblock(CreateFileW(name_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
            nullptr));
        server_.join();
    }
    ScriptedOwner(const ScriptedOwner&) = delete;
    ScriptedOwner& operator=(const ScriptedOwner&) = delete;
    /** The request as the client sent it; valid after the client has its response. */
    [[nodiscard]] const std::string& request() const { return request_; }
private:
    void serve(const std::string& response) {
        if (!ConnectNamedPipe(pipe_.get(), nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) return;
        std::uint32_t size{};
        DWORD transferred{};
        if (!ReadFile(pipe_.get(), &size, sizeof(size), &transferred, nullptr)) return;
        request_.resize(size);
        if (!ReadFile(pipe_.get(), request_.data(), size, &transferred, nullptr)) return;
        size = static_cast<std::uint32_t>(response.size());
        WriteFile(pipe_.get(), &size, sizeof(size), &transferred, nullptr);
        WriteFile(pipe_.get(), response.data(), size, &transferred, nullptr);
        std::byte acknowledgement{};
        static_cast<void>(ReadFile(pipe_.get(), &acknowledgement, 1, &transferred, nullptr));
        DisconnectNamedPipe(pipe_.get());
    }
    std::wstring name_;
    Handle pipe_;
    std::string request_;
    std::thread server_;
};

/** Where a test can hold the owners it starts: before their endpoint exists, or once they have closed. */
inline constexpr const wchar_t* START_GATE = L"SENTINEL_TEST_START_GATE";
inline constexpr const wchar_t* EXIT_GATE = L"SENTINEL_TEST_EXIT_GATE";
/** Where a test can hold a process that reads or changes the sign-in entry, as an unresponsive path in it does. */
inline constexpr const wchar_t* AUTOSTART_GATE = L"SENTINEL_TEST_AUTOSTART_GATE";

/** Processes started while this lives wait at the gate that `variable` names until it opens. */
class Gate {
public:
    Gate(const wchar_t* variable, const std::wstring& channel) : variable_(variable) {
        const std::wstring name = L"Local\\" + std::wstring(variable) + L"-" + channel;
        event_.reset(CreateEventW(nullptr, TRUE, FALSE, name.c_str()));
        SetEnvironmentVariableW(variable_, name.c_str());
    }
    ~Gate() { open(); stopApplying(); }
    Gate(const Gate&) = delete;
    Gate& operator=(const Gate&) = delete;
    void open() const { SetEvent(event_.get()); }
    /** Leave processes started from now on, such as `sentinel stop`, to run freely. */
    void stopApplying() const { SetEnvironmentVariableW(variable_, nullptr); }
private:
    const wchar_t* variable_;
    Handle event_;
};

/** A job such as some terminals and editors keep what they start in. */
class Job {
public:
    explicit Job(DWORD limitFlags) : handle_(CreateJobObjectW(nullptr, nullptr)) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = limitFlags;
        if (!SetInformationJobObject(handle_.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
            throw std::runtime_error("Cannot create a job");
        }
    }
    void add(DWORD processId) const {
        const Handle process(OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, processId));
        if (!AssignProcessToJobObject(handle_.get(), process.get())) {
            throw std::runtime_error("Cannot put a process in the job");
        }
    }
    /** Close its only handle, as when whatever holds the job ends. */
    void close() { handle_.reset(); }
private:
    Handle handle_;
};

/** A windowless process run over real stdio pipes, which exits when its standard input closes. */
class StdioProcess {
public:
    /** Start `executable`, in `job` if one is given, and on the desktop named `desktop` instead of this process's. */
    explicit StdioProcess(const std::filesystem::path& executable, const Job* job = nullptr,
        std::wstring desktop = {}) {
        Handle childInput;
        Handle childOutput;
        createPipe(childInput, input_);
        createPipe(output_, childOutput);
        // Only the child's ends are inherited.
        SetHandleInformation(input_.get(), HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(output_.get(), HANDLE_FLAG_INHERIT, 0);
        SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        const Handle nul(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, 0, nullptr));
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = childInput.get();
        startup.hStdOutput = childOutput.get();
        startup.hStdError = nul.get();
        if (!desktop.empty()) startup.lpDesktop = desktop.data();
        PROCESS_INFORMATION started{};
        if (!CreateProcessW(executable.c_str(), nullptr, nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                nullptr, nullptr, &startup, &started)) throw std::runtime_error("Cannot start " + executable.string());
        const Handle thread(started.hThread);
        process_.reset(started.hProcess);
        try {
            if (job != nullptr) job->add(started.dwProcessId);
        } catch (...) {
            TerminateProcess(process_.get(), 99);
            throw;
        }
        ResumeThread(thread.get());
    }
    ~StdioProcess() { end(); }
    StdioProcess(const StdioProcess&) = delete;
    StdioProcess& operator=(const StdioProcess&) = delete;

    void sendLine(const std::string& text) const {
        const std::string line = text + "\n";
        DWORD transferred{};
        ASSERT_TRUE(WriteFile(input_.get(), line.data(), static_cast<DWORD>(line.size()), &transferred, nullptr));
    }
    /** Pass on each line the process prints, also a last one it did not finish, until it ends. */
    void readLines(const std::function<void(std::string)>& onLine) const {
        std::string pending;
        std::array<char, 4096> chunk{};
        DWORD size{};
        while (ReadFile(output_.get(), chunk.data(), static_cast<DWORD>(chunk.size()), &size, nullptr) && size > 0) {
            pending.append(chunk.data(), size);
            for (std::size_t end; (end = pending.find('\n')) != std::string::npos; pending.erase(0, end + 1)) {
                onLine(pending.substr(0, end));
            }
        }
        if (!pending.empty()) onLine(std::move(pending));
    }
    /** Close its standard input, as when whatever started it ends. */
    void closeInput() { input_.reset(); }
    /** How long the process takes to exit, up to `limit`; nothing if it is still running. */
    [[nodiscard]] std::optional<std::chrono::milliseconds> timeToExit(std::chrono::milliseconds limit) const {
        const auto start = std::chrono::steady_clock::now();
        if (WaitForSingleObject(process_.get(), static_cast<DWORD>(limit.count())) != WAIT_OBJECT_0) return std::nullopt;
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    }
    /** The exit code, if the process exits within `limit`. */
    [[nodiscard]] std::optional<DWORD> exitCode(std::chrono::milliseconds limit) const {
        if (!timeToExit(limit)) return std::nullopt;
        DWORD code{};
        GetExitCodeProcess(process_.get(), &code);
        return code;
    }
    /** Close its standard input, and end it by force if it does not then exit. */
    void end() {
        closeInput();
        if (!timeToExit(std::chrono::seconds(2))) TerminateProcess(process_.get(), 99);
    }
private:
    /** Create a pipe whose two ends a child process inherits. */
    static void createPipe(Handle& readEnd, Handle& writeEnd) {
        SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        HANDLE createdRead{};
        HANDLE createdWrite{};
        if (!CreatePipe(&createdRead, &createdWrite, &inheritable, 0)) {
            throw std::runtime_error("Cannot create the pipes of a test process");
        }
        readEnd.reset(createdRead);
        writeEnd.reset(createdWrite);
    }
    Handle input_;
    Handle output_;
    Handle process_;
};

/** Put `command` in the sign-in entry at the test's own `registry` location, as a version of Sentinel did. */
inline void registerSignInCommand(const std::wstring& registry, const std::wstring& command) {
    ASSERT_EQ(RegSetKeyValueW(HKEY_CURRENT_USER, (registry + L"\\Run").c_str(), L"Sentinel", REG_SZ, command.c_str(),
        static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t))), ERROR_SUCCESS);
}

/** While this lives, Windows lets the existing sign-in entry at the test's own `registry` location be read, but not changed. */
class ReadOnlySignInEntry {
public:
    explicit ReadOnlySignInEntry(const std::wstring& registry) {
        HKEY opened{};
        if (RegOpenKeyExW(HKEY_CURRENT_USER, (registry + L"\\Run").c_str(), 0, WRITE_DAC, &opened) != ERROR_SUCCESS) {
            throw std::runtime_error("Cannot open the test's sign-in entry");
        }
        key_.reset(opened);
        allow(L"D:P(A;;KR;;;WD)");
    }
    ~ReadOnlySignInEntry() { allow(L"D:P(A;;KA;;;WD)"); }
    ReadOnlySignInEntry(const ReadOnlySignInEntry&) = delete;
    ReadOnlySignInEntry& operator=(const ReadOnlySignInEntry&) = delete;
private:
    void allow(const wchar_t* policy) const {
        PSECURITY_DESCRIPTOR descriptor{};
        EXPECT_TRUE(ConvertStringSecurityDescriptorToSecurityDescriptorW(policy, SDDL_REVISION_1, &descriptor, nullptr));
        EXPECT_EQ(RegSetKeySecurity(key_.get(), DACL_SECURITY_INFORMATION, descriptor), ERROR_SUCCESS);
        LocalFree(descriptor);
    }
    struct KeyCloser {
        void operator()(HKEY key) const noexcept { RegCloseKey(key); }
    };
    std::unique_ptr<HKEY__, KeyCloser> key_;
};

/** Check that the built `executable`, which must never open `sentinel.db`, links no engine code. */
inline void expectNoEngineCode(const std::filesystem::path& executable) {
    const std::string engineUser = readFile(executableDirectory() / "sentinel.exe");
    const std::string checked = readFile(executableDirectory() / executable);
    EXPECT_FALSE(checked.empty());
    // SQLite's file header and one of its error messages, and the process collector's system call:
    // only engine code has them.
    for (const char* marker : {"SQLite format 3", "database disk image is malformed", "NtQuerySystemInformation"}) {
        EXPECT_NE(engineUser.find(marker), std::string::npos) << marker << " marks engine code";
        EXPECT_EQ(checked.find(marker), std::string::npos) << marker;
    }
}
