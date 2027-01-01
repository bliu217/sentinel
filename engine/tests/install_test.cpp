#include "sentinel/monitoring/client.h"
#include "sentinel/text_encoding.h"
#include "current_user_sid.h"

#include <gtest/gtest.h>
#include <windows.h>
#include <sddl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace sentinel::monitoring;

namespace {

constexpr std::array EXECUTABLES{
    L"sentinel.exe", L"sentinel-background.exe", L"sentinel-desktop-helper.exe", L"sentinel-mcp.exe"};

struct HandleCloser {
    void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, HandleCloser>;

struct LocalFreer {
    void operator()(void* memory) const noexcept { LocalFree(memory); }
};

const std::filesystem::path BUILD_DIRECTORY(SENTINEL_BUILD_DIRECTORY);
const std::filesystem::path TEST_CLI = BUILD_DIRECTORY / "sentinel_test_cli.exe";

[[nodiscard]] std::wstring quote(const std::filesystem::path& path) { return L"\"" + path.wstring() + L"\""; }

/** Set an environment variable for the processes a test starts, restoring it afterwards. */
class EnvironmentVariable {
public:
    EnvironmentVariable(const wchar_t* name, const std::wstring& value) : name_(name) {
        std::wstring previous(32767, L'\0');
        previous.resize(GetEnvironmentVariableW(name, previous.data(), static_cast<DWORD>(previous.size())));
        if (!previous.empty()) previous_ = std::move(previous);
        SetEnvironmentVariableW(name, value.c_str());
    }
    ~EnvironmentVariable() { SetEnvironmentVariableW(name_, previous_ ? previous_->c_str() : nullptr); }
    EnvironmentVariable(const EnvironmentVariable&) = delete;
    EnvironmentVariable& operator=(const EnvironmentVariable&) = delete;
private:
    const wchar_t* name_;
    std::optional<std::wstring> previous_;
};

struct Result {
    DWORD code{};
    std::string printed;
};

[[nodiscard]] std::string readFile(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot read " + path.string());
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void writeFile(const std::filesystem::path& path, const std::string& contents) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << contents;
}

/** The value of `name` in the CMake cache of `build`, or nothing. */
[[nodiscard]] std::string readCacheEntry(const std::filesystem::path& build, const std::string& name) {
    std::ifstream input(build / "CMakeCache.txt");
    for (std::string line; std::getline(input, line);) {
        if (line.starts_with(name + ":")) return line.substr(line.find('=') + 1);
    }
    return {};
}

/** An MCP adapter running from an install folder, as one that a client keeps connected. */
class ConnectedAdapter {
public:
    explicit ConnectedAdapter(const std::filesystem::path& executable) {
        Handle childInput;
        Handle childOutput;
        createPipe(childInput, input_);
        createPipe(output_, childOutput);
        SetHandleInformation(input_.get(), HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(output_.get(), HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = childInput.get();
        startup.hStdOutput = childOutput.get();
        PROCESS_INFORMATION started{};
        if (!CreateProcessW(executable.c_str(), nullptr, nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                &startup, &started)) throw std::runtime_error("Cannot start the adapter");
        const Handle thread(started.hThread);
        process_.reset(started.hProcess);
    }
    ~ConnectedAdapter() { disconnect(); }
    ConnectedAdapter(const ConnectedAdapter&) = delete;
    ConnectedAdapter& operator=(const ConnectedAdapter&) = delete;
    /** Whether the adapter still answers its client. */
    [[nodiscard]] bool answers() const {
        const std::string request = R"({"jsonrpc":"2.0","id":1,"method":"ping"})" "\n";
        DWORD transferred{};
        if (!WriteFile(input_.get(), request.data(), static_cast<DWORD>(request.size()), &transferred, nullptr)) return false;
        std::string answer;
        char character{};
        while (ReadFile(output_.get(), &character, 1, &transferred, nullptr) && transferred == 1 && character != '\n') {
            answer += character;
        }
        return answer.find("\"id\":1") != std::string::npos;
    }
    /** Close its input, on which it exits, as when its client ends. */
    void disconnect() {
        input_.reset();
        if (WaitForSingleObject(process_.get(), 5000) != WAIT_OBJECT_0) {
            TerminateProcess(process_.get(), 99);
            WaitForSingleObject(process_.get(), 5000);
        }
    }
private:
    /** Create a pipe whose two ends a child process inherits. */
    static void createPipe(Handle& readEnd, Handle& writeEnd) {
        SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        HANDLE createdRead{};
        HANDLE createdWrite{};
        if (!CreatePipe(&createdRead, &createdWrite, &inheritable, 0)) {
            throw std::runtime_error("Cannot create the adapter's pipes");
        }
        readEnd.reset(createdRead);
        writeEnd.reset(createdWrite);
    }
    Handle input_;
    Handle output_;
    Handle process_;
};

/** The production install rules, run into a folder of this test's own and against its own owner channel. */
class InstallTest : public testing::Test {
protected:
    const std::wstring channel = L"install-test-" + std::to_wstring(GetCurrentProcessId());
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / (L"sentinel-" + channel);
    // A space, a letter beyond ASCII, and a bracket, all of which a user's folder can have.
    const std::filesystem::path prefix = directory / L"Sentinel \u00e9 [1]" / L"bin";
    const EnvironmentVariable cliChannel{L"SENTINEL_TEST_CHANNEL", channel};

    void SetUp() override {
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
    }
    void TearDown() override { std::filesystem::remove_all(directory); }

    /** Run CMake to its end; its exit code, and everything it printed. */
    [[nodiscard]] Result cmake(const std::wstring& arguments) const {
        const std::filesystem::path output = directory / "output.txt";
        SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        Handle file(CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inheritable, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL, nullptr));
        if (file.get() == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot create the output file");
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdOutput = file.get();
        startup.hStdError = file.get();
        std::wstring command = quote(SENTINEL_CMAKE_COMMAND) + L" " + arguments;
        PROCESS_INFORMATION started{};
        const BOOL isStarted = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
            nullptr, directory.c_str(), &startup, &started);
        file.reset();
        if (!isStarted) throw std::runtime_error("Cannot start CMake");
        const Handle thread(started.hThread);
        const Handle process(started.hProcess);
        if (WaitForSingleObject(process.get(), 60'000) != WAIT_OBJECT_0) {
            TerminateProcess(process.get(), 99);
            throw std::runtime_error("CMake timed out");
        }
        Result result;
        GetExitCodeProcess(process.get(), &result.code);
        result.printed = readFile(output);
        return result;
    }
    /**
     * Install this build with `cmake --install`, run in `directory`. The command is given a build directory
     * of this test's own, which runs this build's rules after substituting only `cli`, the CLI that says
     * whether an owner is running. Without `target` the default folder is used.
     */
    [[nodiscard]] Result install(const std::optional<std::filesystem::path>& target,
        const std::filesystem::path& cli = TEST_CLI) const {
        const std::filesystem::path rules = directory / "rules";
        const auto bracketed = [](const std::filesystem::path& path) {
            return "[[" + sentinel::text::toUtf8(path.generic_wstring()) + "]]";
        };
        writeFile(rules / "cmake_install.cmake", "set(SENTINEL_INSTALL_CLI " + bracketed(cli) + ")\n"
            "include(" + bracketed(BUILD_DIRECTORY / "cmake_install.cmake") + ")\n");
        return cmake(L"--install " + quote(rules) + L" --config " SENTINEL_CONFIGURATION +
            (target ? L" --prefix " + quote(*target) : std::wstring()));
    }
    /**
     * Install into `prefix`, and let each event happen once the owner check with its number, from 1, has its
     * answer but before the install gets it. The test CLI still answers every check.
     */
    [[nodiscard]] Result installWhile(const std::map<int, std::function<void()>>& eventAfterCheck) const {
        // It leaves a file for each check answered, and waits up to about 20 seconds while its hold file is there.
        const std::filesystem::path stage = directory / "stage";
        std::filesystem::remove_all(stage);
        writeFile(stage / "status.cmd",
            "@echo off\r\n"
            "\"%SENTINEL_TEST_CLI%\" %*\r\n"
            "set code=%errorlevel%\r\n"
            "set check=1\r\n"
            ":count\r\n"
            "if exist \"%~dp0answered-%check%\" set /a check+=1 & goto count\r\n"
            "echo.>\"%~dp0answered-%check%\"\r\n"
            "for /l %%i in (1,1,20) do if exist \"%~dp0hold-%check%\" ping -n 2 127.0.0.1 >nul\r\n"
            "exit /b %code%\r\n");
        for (const auto& [check, event] : eventAfterCheck) writeFile(stage / ("hold-" + std::to_string(check)), "");
        const EnvironmentVariable cli(L"SENTINEL_TEST_CLI", TEST_CLI.wstring());
        std::future<Result> installing =
            std::async(std::launch::async, [&] { return install(prefix, stage / "status.cmd"); });
        for (const auto& [check, event] : eventAfterCheck) {
            while (!std::filesystem::exists(stage / ("answered-" + std::to_string(check)))) {
                if (installing.wait_for(std::chrono::milliseconds(20)) == std::future_status::ready) {
                    ADD_FAILURE() << "The install ended before check " << check;
                    return installing.get();
                }
            }
            event();
            std::filesystem::remove(stage / ("hold-" + std::to_string(check)));
        }
        return installing.get();
    }
    /** Every file and folder below `root`, by relative path. */
    [[nodiscard]] static std::vector<std::wstring> listTree(const std::filesystem::path& root) {
        std::vector<std::wstring> found;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
            found.push_back(std::filesystem::relative(entry.path(), root).generic_wstring());
        }
        std::sort(found.begin(), found.end());
        return found;
    }
    /** The renamed copies of `sentinel-mcp.exe` in the install folder. */
    [[nodiscard]] std::vector<std::filesystem::path> listOldAdapters() const {
        std::vector<std::filesystem::path> found;
        for (const auto& entry : std::filesystem::directory_iterator(prefix)) {
            if (entry.path().filename().wstring().starts_with(L"sentinel-mcp.exe.old-")) found.push_back(entry.path());
        }
        return found;
    }
    /** Whether `target` holds the executables of this build and nothing else. */
    static void expectOnlyThisBuildIn(const std::filesystem::path& target) {
        EXPECT_EQ(listTree(target), (std::vector<std::wstring>{L"sentinel-background.exe",
            L"sentinel-desktop-helper.exe", L"sentinel-mcp.exe", L"sentinel.exe"}));
        for (const wchar_t* name : EXECUTABLES) {
            EXPECT_TRUE(readFile(target / name) == readFile(BUILD_DIRECTORY / name)) << std::filesystem::path(name);
        }
    }
};

TEST_F(InstallTest, InstallsTheFourExecutablesAndNothingElseIntoTheGivenPrefix) {
    const Result result = install(prefix);

    ASSERT_EQ(result.code, 0u) << result.printed;
    expectOnlyThisBuildIn(prefix);
}

TEST_F(InstallTest, WhileAnOwnerIsRunningItChangesNothingAndNamesSentinelStop) {
    const MonitoringOwner owner([] { return MonitoringStatus{}; }, channel);

    const Result fresh = install(prefix);

    EXPECT_NE(fresh.code, 0u) << fresh.printed;
    EXPECT_NE(fresh.printed.find("sentinel stop"), std::string::npos) << fresh.printed;
    EXPECT_FALSE(std::filesystem::exists(prefix.parent_path()));

    // An earlier version, with a copy left over from an upgrade that this one must not clean up either.
    for (const wchar_t* name : EXECUTABLES) writeFile(prefix / name, "earlier version");
    writeFile(prefix / "sentinel-mcp.exe.old-20260101T000000Z", "even earlier version");
    const std::vector<std::wstring> before = listTree(prefix);

    const Result upgrade = install(prefix);

    EXPECT_NE(upgrade.code, 0u) << upgrade.printed;
    EXPECT_NE(upgrade.printed.find("sentinel stop"), std::string::npos) << upgrade.printed;
    EXPECT_EQ(listTree(prefix), before);
    for (const wchar_t* name : EXECUTABLES) EXPECT_TRUE(readFile(prefix / name) == "earlier version");
}

TEST_F(InstallTest, OwnerThatStartsWhileItCopiesIsRefusedBeforeAnythingIsReplaced) {
    std::optional<MonitoringOwner> owner;
    const auto startOwner = [&] { owner.emplace([] { return MonitoringStatus{}; }, channel); };

    const Result fresh = installWhile({{1, startOwner}});

    EXPECT_NE(fresh.code, 0u) << fresh.printed;
    EXPECT_NE(fresh.printed.find("sentinel stop"), std::string::npos) << fresh.printed;
    EXPECT_FALSE(std::filesystem::exists(prefix.parent_path()));

    owner.reset();
    for (const wchar_t* name : EXECUTABLES) writeFile(prefix / name, "earlier version");
    const std::vector<std::wstring> before = listTree(prefix);
    // Held without permission to rename it, so trying to replace anything would fail for that reason instead.
    const Handle held(CreateFileW((prefix / "sentinel.exe").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, 0, nullptr));
    ASSERT_NE(held.get(), INVALID_HANDLE_VALUE);

    const Result upgrade = installWhile({{1, startOwner}});

    EXPECT_NE(upgrade.code, 0u) << upgrade.printed;
    EXPECT_NE(upgrade.printed.find("sentinel stop"), std::string::npos) << upgrade.printed;
    EXPECT_EQ(listTree(prefix), before);
    for (const wchar_t* name : EXECUTABLES) EXPECT_TRUE(readFile(prefix / name) == "earlier version");
}

TEST_F(InstallTest, OwnerThatStartsWhileItReplacesIsRefusedAndEverythingIsPutBack) {
    std::optional<MonitoringOwner> owner;
    const auto startOwner = [&] { owner.emplace([] { return MonitoringStatus{}; }, channel); };

    const Result fresh = installWhile({{2, startOwner}});

    EXPECT_NE(fresh.code, 0u) << fresh.printed;
    EXPECT_NE(fresh.printed.find("sentinel stop"), std::string::npos) << fresh.printed;
    EXPECT_FALSE(std::filesystem::exists(prefix.parent_path()));

    owner.reset();
    for (const wchar_t* name : EXECUTABLES) writeFile(prefix / name, "earlier version");
    writeFile(prefix / "sentinel-mcp.exe.old-20260101T000000Z", "even earlier version");
    const std::vector<std::wstring> before = listTree(prefix);

    const Result upgrade = installWhile({{2, startOwner}});

    EXPECT_NE(upgrade.code, 0u) << upgrade.printed;
    EXPECT_NE(upgrade.printed.find("sentinel stop"), std::string::npos) << upgrade.printed;
    EXPECT_EQ(listTree(prefix), before);
    for (const wchar_t* name : EXECUTABLES) EXPECT_TRUE(readFile(prefix / name) == "earlier version");
}

TEST_F(InstallTest, RefusalPutsTheEarlierAdapterBackEvenWhenAClientAlreadyRunsTheNewOne) {
    for (const wchar_t* name : EXECUTABLES) writeFile(prefix / name, "earlier version");
    std::optional<MonitoringOwner> owner;
    std::optional<ConnectedAdapter> adapter;

    const Result refused = installWhile({
        {2, [&] { owner.emplace([] { return MonitoringStatus{}; }, channel); }},
        {3, [&] { adapter.emplace(prefix / "sentinel-mcp.exe"); }},
    });

    EXPECT_NE(refused.code, 0u) << refused.printed;
    for (const wchar_t* name : EXECUTABLES) EXPECT_TRUE(readFile(prefix / name) == "earlier version");
    ASSERT_TRUE(adapter);
    EXPECT_TRUE(adapter->answers());
    // The running file itself cannot be deleted yet, which the refusal says.
    EXPECT_EQ(listTree(prefix).size(), EXECUTABLES.size() + 1);
    EXPECT_NE(refused.printed.find("sentinel-mcp.exe.new-"), std::string::npos) << refused.printed;

    adapter->disconnect();
    owner.reset();
    const Result next = install(prefix);
    ASSERT_EQ(next.code, 0u) << next.printed;
    expectOnlyThisBuildIn(prefix);
}

TEST_F(InstallTest, WhenItCannotTellWhetherAnOwnerIsRunningItChangesNothingAndSaysSo) {
    // An endpoint that refuses everyone: something serves the channel, but it cannot be asked.
    PSECURITY_DESCRIPTOR converted{};
    ASSERT_TRUE(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P", SDDL_REVISION_1, &converted, nullptr));
    const std::unique_ptr<void, LocalFreer> refuseEveryone(converted);
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), refuseEveryone.get(), FALSE};
    const Handle endpoint(CreateNamedPipeW((L"\\\\.\\pipe\\Sentinel-" + currentUserSid() + L"-" + channel).c_str(),
        PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE, 1, 0, 0, 0, &attributes));
    ASSERT_NE(endpoint.get(), INVALID_HANDLE_VALUE);

    const Result result = install(prefix);

    EXPECT_NE(result.code, 0u) << result.printed;
    EXPECT_NE(result.printed.find("Cannot tell whether a Sentinel monitoring owner is running"), std::string::npos)
        << result.printed;
    EXPECT_FALSE(std::filesystem::exists(prefix.parent_path()));
}

TEST_F(InstallTest, UpgradeReplacesTheEarlierExecutablesAndLeavesOtherFilesAlone) {
    for (const wchar_t* name : EXECUTABLES) writeFile(prefix / name, "earlier version");
    writeFile(prefix / "notes.txt", "mine");
    writeFile(prefix / "sentinel.exe.config", "mine");

    const Result result = install(prefix);

    ASSERT_EQ(result.code, 0u) << result.printed;
    EXPECT_EQ(readFile(prefix / "notes.txt"), "mine");
    EXPECT_EQ(readFile(prefix / "sentinel.exe.config"), "mine");
    std::filesystem::remove(prefix / "notes.txt");
    std::filesystem::remove(prefix / "sentinel.exe.config");
    expectOnlyThisBuildIn(prefix);
}

TEST_F(InstallTest, RelativePrefixIsBelowTheFolderTheCommandRunsInAndItsOldCopiesAreDeleted) {
    const std::filesystem::path relative = std::filesystem::path(L"Tools [1]") / "Sentinel";
    writeFile(directory / relative / "sentinel.exe", "earlier version");
    writeFile(directory / relative / "sentinel-mcp.exe.old-20260101T000000Z", "even earlier version");

    const Result result = install(relative);

    ASSERT_EQ(result.code, 0u) << result.printed;
    expectOnlyThisBuildIn(directory / relative);
}

TEST_F(InstallTest, AdapterInUseIsRenamedAndKeepsRunningAndIsDeletedByALaterInstallOnceUnused) {
    // Another build of the adapter stands in for the earlier version.
    const std::string earlier = readFile(BUILD_DIRECTORY / "sentinel_test_mcp.exe");
    const std::string current = readFile(BUILD_DIRECTORY / "sentinel-mcp.exe");
    ASSERT_FALSE(earlier == current);
    writeFile(prefix / "sentinel-mcp.exe", earlier);
    ConnectedAdapter first(prefix / "sentinel-mcp.exe");
    ASSERT_TRUE(first.answers());

    const Result upgrade = install(prefix);

    ASSERT_EQ(upgrade.code, 0u) << upgrade.printed;
    EXPECT_TRUE(readFile(prefix / "sentinel-mcp.exe") == current);
    ASSERT_EQ(listOldAdapters().size(), 1u);
    EXPECT_TRUE(readFile(listOldAdapters().front()) == earlier);
    EXPECT_TRUE(first.answers());

    ConnectedAdapter second(prefix / "sentinel-mcp.exe");
    ASSERT_TRUE(second.answers());
    const Result next = install(prefix);

    ASSERT_EQ(next.code, 0u) << next.printed;
    EXPECT_EQ(listOldAdapters().size(), 2u);
    EXPECT_TRUE(first.answers());
    EXPECT_TRUE(second.answers());

    first.disconnect();
    second.disconnect();
    const Result last = install(prefix);
    ASSERT_EQ(last.code, 0u) << last.printed;
    expectOnlyThisBuildIn(prefix);
}

TEST_F(InstallTest, FailureHalfwayPutsEveryEarlierExecutableBack) {
    for (const wchar_t* name : EXECUTABLES) writeFile(prefix / name, "earlier version");
    const std::vector<std::wstring> before = listTree(prefix);
    {
        // Held without permission to rename it, unlike a running program. It is the last to be replaced.
        const Handle held(CreateFileW((prefix / "sentinel-mcp.exe").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, 0, nullptr));
        ASSERT_NE(held.get(), INVALID_HANDLE_VALUE);

        const Result result = install(prefix);

        EXPECT_NE(result.code, 0u) << result.printed;
        EXPECT_NE(result.printed.find("sentinel-mcp.exe"), std::string::npos) << result.printed;
        EXPECT_EQ(listTree(prefix), before);
        for (const wchar_t* name : EXECUTABLES) EXPECT_TRUE(readFile(prefix / name) == "earlier version");
    }
    const Result retry = install(prefix);
    ASSERT_EQ(retry.code, 0u) << retry.printed;
    expectOnlyThisBuildIn(prefix);
}

TEST_F(InstallTest, DefaultFolderIsProgramsSentinelOfThePersonInstalling) {
    if (readCacheEntry(BUILD_DIRECTORY, "CMAKE_INSTALL_PREFIX") !=
            readCacheEntry(BUILD_DIRECTORY, "SENTINEL_DEFAULT_INSTALL_PREFIX")) {
        GTEST_SKIP() << "This build was configured with an install prefix of its own";
    }
    // Not the person who configured this build, whose real install folder must stay untouched.
    const std::filesystem::path localAppData = directory / "Local App Data";
    const EnvironmentVariable person(L"LOCALAPPDATA", localAppData);
    {
        // Refused while it says where it would install, so a wrong folder shows before anything is written.
        const MonitoringOwner owner([] { return MonitoringStatus{}; }, channel);
        const Result refused = install(std::nullopt);
        ASSERT_NE(refused.code, 0u) << refused.printed;
        ASSERT_NE(refused.printed.find((localAppData / "Programs/Sentinel").generic_string()), std::string::npos)
            << refused.printed;
    }

    const Result result = install(std::nullopt);

    ASSERT_EQ(result.code, 0u) << result.printed;
    expectOnlyThisBuildIn(localAppData / "Programs" / "Sentinel");
}

/** Configures a project that has only Sentinel's name and default install folder, and never installs it. */
class InstallPrefixTest : public InstallTest {
protected:
    const std::filesystem::path source = directory / "source";
    const std::filesystem::path build = directory / "build";
    const EnvironmentVariable person{L"LOCALAPPDATA", L"C:\\Users\\someone\\AppData\\Local"};
    const EnvironmentVariable programFiles{L"ProgramFiles", L"C:\\Program Files"};
    const EnvironmentVariable programFilesX86{L"ProgramFiles(x86)", L"C:\\Program Files (x86)"};

    void writeProject(const std::string& beforeProject) const {
        writeFile(source / "CMakeLists.txt",
            "cmake_minimum_required(VERSION 3.21)\n" + beforeProject + "\nproject(sentinel LANGUAGES NONE)\n");
    }
    void SetUp() override {
        InstallTest::SetUp();
        writeProject(includeDefaultPrefix);
    }
    /** Configure the project and return the install prefix it then has. */
    [[nodiscard]] std::string configure(const std::wstring& arguments = {}) const {
        const Result result = cmake(L"-S " + quote(source) + L" -B " + quote(build) +
            L" -G " + quote(readCacheEntry(BUILD_DIRECTORY, "CMAKE_GENERATOR")) +
            L" -DCMAKE_MAKE_PROGRAM=" + quote(readCacheEntry(BUILD_DIRECTORY, "CMAKE_MAKE_PROGRAM")) + L" " + arguments);
        EXPECT_EQ(result.code, 0u) << result.printed;
        return readCacheEntry(build, "CMAKE_INSTALL_PREFIX");
    }

    const std::string includeDefaultPrefix = "include(\"" + readCacheEntry(BUILD_DIRECTORY, "sentinel_SOURCE_DIR") +
        "/cmake/DefaultInstallPrefix.cmake\")";
    static constexpr const char* DEFAULT_PREFIX = "C:/Users/someone/AppData/Local/Programs/Sentinel";
};

TEST_F(InstallPrefixTest, IsTheUsersProgramsFolderUnlessOneIsGiven) {
    EXPECT_EQ(configure(), DEFAULT_PREFIX);
    EXPECT_EQ(configure(), DEFAULT_PREFIX);
    EXPECT_EQ(configure(L"-DCMAKE_INSTALL_PREFIX=D:/Tools/Sentinel"), "D:/Tools/Sentinel");
    EXPECT_EQ(configure(), "D:/Tools/Sentinel");
}

TEST_F(InstallPrefixTest, GivenPrefixIsKeptEvenWhenItIsTheFolderCMakeWouldChoose) {
    EXPECT_EQ(configure(L"\"-DCMAKE_INSTALL_PREFIX=C:/Program Files/sentinel\""), "C:/Program Files/sentinel");
    EXPECT_EQ(configure(), "C:/Program Files/sentinel");
}

TEST_F(InstallPrefixTest, BuildDirectoryFromBeforeSentinelHadADefaultGetsIt) {
    // CMake then chose a folder below Program Files, which only an administrator can write.
    writeProject("");
    const std::string chosenByCMake = configure();
    ASSERT_TRUE(chosenByCMake.starts_with("C:/Program Files")) << chosenByCMake;

    writeProject(includeDefaultPrefix);
    EXPECT_EQ(configure(), DEFAULT_PREFIX);
}

}  // namespace
