#include "sentinel/monitoring/client.h"
#include "sentinel/text_encoding.h"
#include "test_support.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <windows.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using namespace sentinel::monitoring;
using nlohmann::json;

namespace {

struct LocalFreer {
    void operator()(void* memory) const noexcept { LocalFree(memory); }
};

/** A desktop helper run over real stdio pipes, as Electron's main process runs it. */
class HelperProcess {
public:
    explicit HelperProcess(const std::filesystem::path& executable, const Job* job = nullptr)
        : process_(executable, job), reader_([this] { readReplies(); }) {}
    ~HelperProcess() {
        process_.end();
        reader_.join();
    }
    HelperProcess(const HelperProcess&) = delete;
    HelperProcess& operator=(const HelperProcess&) = delete;

    void sendLine(const std::string& text) const { process_.sendLine(text); }
    void send(const json& request) const { sendLine(request.dump()); }
    /** The first reply not yet taken whose id is `id`, waiting up to `wait` for it; null if none came. */
    [[nodiscard]] json awaitReply(const json& id, std::chrono::milliseconds wait = 15s) {
        std::unique_lock lock(mutex_);
        json reply;
        changed_.wait_for(lock, wait, [&] {
            const auto found = std::find_if(replies_.begin(), replies_.end(),
                [&](const json& item) { return item.at("id") == id; });
            if (found == replies_.end()) return hasEnded_;
            reply = *found;
            replies_.erase(found);
            return true;
        });
        return reply;
    }
    /** Send a request under an id of its own and return its reply. */
    [[nodiscard]] json ask(json request) {
        const std::string id = "request-" + std::to_string(++lastId_);
        request["id"] = id;
        send(request);
        return awaitReply(id);
    }
    /** Close the helper's stdin, as when the app ends. */
    void closeInput() { process_.closeInput(); }
    /** The exit code, if the helper exits within `limit`. */
    [[nodiscard]] std::optional<DWORD> exitCode(std::chrono::milliseconds limit) const { return process_.exitCode(limit); }
private:
    void readReplies() {
        process_.readLines([this](const std::string& line) {
            json reply = json::parse(line, nullptr, false);
            // Every line is a reply: an object with an id, and either a result or an error.
            if (!reply.is_object() || !reply.contains("id") || reply.contains("result") == reply.contains("error")) {
                ADD_FAILURE() << "Not a reply: " << line;
                return;
            }
            const std::lock_guard lock(mutex_);
            replies_.push_back(std::move(reply));
            changed_.notify_all();
        });
        const std::lock_guard lock(mutex_);
        hasEnded_ = true;
        changed_.notify_all();
    }
    StdioProcess process_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<json> replies_;
    bool hasEnded_{false};
    int lastId_{0};
    // Last, so that it starts once the members it uses exist.
    std::thread reader_;
};

/**
 * A desktop that is never shown, in the user's own window station, where a dialog of a process started on it
 * disturbs nobody. While it lives, processes that this one starts show no error reporting of Windows either,
 * which would appear on the user's desktop.
 */
class HiddenDesktop {
public:
    explicit HiddenDesktop(std::wstring name) : name_(std::move(name)),
        errorMode_(SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX)),
        desktop_(CreateDesktopW(name_.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr)) {}
    ~HiddenDesktop() {
        if (desktop_ != nullptr) CloseDesktop(desktop_);
        SetErrorMode(errorMode_);
    }
    HiddenDesktop(const HiddenDesktop&) = delete;
    HiddenDesktop& operator=(const HiddenDesktop&) = delete;
    /**
     * Whether a dialog would stay on it. In a window station without a screen, as of a service, the C runtime
     * shows its dialogs on the user's desktop instead.
     */
    [[nodiscard]] bool isUsable() const {
        USEROBJECTFLAGS station{};
        return desktop_ != nullptr && GetUserObjectInformationW(GetProcessWindowStation(), UOI_FLAGS, &station,
            sizeof(station), nullptr) && (station.dwFlags & WSF_VISIBLE) != 0;
    }
    [[nodiscard]] const std::wstring& name() const noexcept { return name_; }
private:
    std::wstring name_;
    UINT errorMode_;
    HDESK desktop_;
};

/** The kind of a reply's error, prefixed with who reported it, such as `helper:NotRunning`; empty for a result. */
[[nodiscard]] std::string errorOf(const json& reply) {
    if (!reply.is_object() || !reply.contains("error")) return {};
    const json& error = reply.at("error");
    EXPECT_FALSE(error.at("message").get<std::string>().empty()) << reply.dump();
    return error.at("source").get<std::string>() + ":" + error.at("kind").get<std::string>();
}

/**
 * The production helper, CLI and background entry points, installed side by side in a folder of this
 * test's own, on its own channel, data directory and registry location.
 */
class DesktopHelperTest : public testing::Test {
protected:
    const std::wstring channel = L"desktop-helper-test-" + std::to_wstring(GetCurrentProcessId());
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / (L"sentinel-" + channel);
    // A space and a letter beyond ASCII, as an install folder under a user's name can have.
    const std::filesystem::path installation = directory / L"Sentinel \u00e9";
    const std::filesystem::path backgroundExecutable = installation / "sentinel-background.exe";
    const std::wstring registry = L"Software\\sentinel-" + channel;
    std::unique_ptr<HelperProcess> helper;

    void SetUp() override {
        SetEnvironmentVariableW(L"SENTINEL_TEST_CHANNEL", channel.c_str());
        SetEnvironmentVariableW(L"SENTINEL_TEST_DATA_DIRECTORY", directory.c_str());
        SetEnvironmentVariableW(L"SENTINEL_TEST_REGISTRY_KEY", registry.c_str());
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(installation);
        for (const auto& [built, installed] : {std::pair{"sentinel_test_cli.exe", "sentinel.exe"},
                 std::pair{"sentinel_test_background.exe", "sentinel-background.exe"},
                 std::pair{"sentinel_test_desktop_helper.exe", "sentinel-desktop-helper.exe"}}) {
            std::filesystem::copy_file(executableDirectory() / built, installation / installed);
        }
        restartHelper();
    }
    /** Run a new helper, with the environment as it is now and optionally in a job. */
    void restartHelper(const Job* job = nullptr) {
        helper.reset();
        helper = std::make_unique<HelperProcess>(installation / "sentinel-desktop-helper.exe", job);
    }
    void TearDown() override {
        helper.reset();
        // Stop an owner that the helper started, which is no child of this test.
        try { static_cast<void>(MonitoringClient(channel).stopOwner(5s)); } catch (const std::exception&) {}
        RegDeleteTreeW(HKEY_CURRENT_USER, registry.c_str());
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    /** What `sentinel query` prints for a method, against the same owner. */
    [[nodiscard]] json queryWithCli(const std::string& method) const {
        const std::filesystem::path output = directory / "output.txt";
        {
            SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
            const Handle file(CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inheritable, CREATE_ALWAYS,
                FILE_ATTRIBUTE_NORMAL, nullptr));
            STARTUPINFOW startup{};
            startup.cb = sizeof(startup);
            startup.dwFlags = STARTF_USESTDHANDLES;
            startup.hStdOutput = file.get();
            std::wstring command = quote(installation / "sentinel.exe") + L" query " + sentinel::text::fromUtf8(method);
            PROCESS_INFORMATION started{};
            if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                    &startup, &started)) throw std::runtime_error("Cannot start the CLI");
            const Handle thread(started.hThread);
            const Handle process(started.hProcess);
            if (WaitForSingleObject(process.get(), 10'000) != WAIT_OBJECT_0) {
                TerminateProcess(process.get(), 99);
                throw std::runtime_error("The CLI timed out");
            }
        }
        return json::parse(readFile(output));
    }
    /** Store the sign-in entry's Startup apps switch as Windows does: a state, then when it was turned off. */
    void setStartupAppsSwitch(BYTE state) const {
        const BYTE value[12]{state, 0, 0, 0, 0x69, 0xC6, 0xED, 0x00, 0x64, 0x99, 0xDD, 0x01};
        ASSERT_EQ(RegSetKeyValueW(HKEY_CURRENT_USER, (registry + L"\\Explorer\\StartupApproved\\Run").c_str(),
            L"Sentinel", REG_BINARY, value, sizeof(value)), ERROR_SUCCESS);
    }
    /** The command Windows would run at sign-in; empty when there is none. */
    [[nodiscard]] std::wstring registeredCommand() const {
        wchar_t value[1024]{};
        DWORD size = sizeof(value);
        static_cast<void>(RegGetValueW(HKEY_CURRENT_USER, (registry + L"\\Run").c_str(), L"Sentinel", RRF_RT_REG_SZ,
            nullptr, value, &size));
        return value;
    }
    /** Put `command` in the sign-in entry, as a version of Sentinel did. */
    void registerCommand(const std::wstring& command) const {
        ASSERT_EQ(RegSetKeyValueW(HKEY_CURRENT_USER, (registry + L"\\Run").c_str(), L"Sentinel", REG_SZ, command.c_str(),
            static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t))), ERROR_SUCCESS);
    }
    /** Ask the owner for one of its methods through the helper. */
    [[nodiscard]] json query(const std::string& method, const json& params = json::object()) const {
        return helper->ask({{"command", "query"}, {"method", method}, {"params", params}});
    }
};

TEST_F(DesktopHelperTest, QueryRepliesWithTheSameResultOrTypedErrorAsSentinelQuery) {
    MonitoringStatus status;
    status.ownerId = "owner \xC3\xA9";
    status.health.state = MonitoringState::Failed;
    json received;
    const MonitoringOwner owner([&] { return status; }, channel,
        [&](const std::string& method, const json& params) -> std::optional<MethodAnswer> {
            if (method == "echo") return received = params;
            if (method == "numbers") return json{{"large", 9'223'372'036'854'775'807}, {"fraction", 0.1}, {"none", nullptr}};
            if (method == "late") {
                return ProtocolError{.kind = ErrorKind::Unavailable, .message = "too slow", .reason = ErrorReason::Timeout};
            }
            if (method == "picky") return ProtocolError{.kind = ErrorKind::InvalidParams, .message = "from is required"};
            return std::nullopt;
        });

    for (const std::string method : {"status", "numbers"}) {
        const json reply = query(method);
        ASSERT_TRUE(reply.contains("result")) << reply.dump();
        EXPECT_EQ(reply.at("result"), queryWithCli(method).at("result"));
    }
    // A monitoring failure is the owner's answer, not a failure to reach it.
    EXPECT_EQ(query("status").at("result").at("health").at("state"), "Failed");

    for (const std::string method : {"late", "picky", "unheardOf"}) {
        json error = query(method).at("error");
        EXPECT_EQ(error.at("source"), "owner");
        error.erase("source");
        EXPECT_EQ(error, queryWithCli(method).at("error"));
    }

    const json params{{"from", 1}, {"groups", {"\xC3\xA9.exe"}}};
    EXPECT_EQ(query("echo", params).at("result"), params);
    EXPECT_EQ(received, params);
    // Parameters may be left out, as on the command line.
    EXPECT_EQ(helper->ask({{"command", "query"}, {"method", "echo"}}).at("result"), json::object());
}

TEST_F(DesktopHelperTest, QueryPassesOnAnErrorKindAndFieldsThatOnlyANewerOwnerKnows) {
    const ScriptedOwner owner(channel,
        R"({"protocol":2,"error":{"kind":"Busy","message":"try later","retryAfterMs":500},"extra":1})");

    EXPECT_EQ(query("status").at("error"),
        json({{"source", "owner"}, {"kind", "Busy"}, {"message", "try later"}, {"retryAfterMs", 500}}));
}

TEST_F(DesktopHelperTest, QueryTellsNoOwnerRunningApartFromAnOwnerThatCannotBeReached) {
    EXPECT_EQ(errorOf(query("status")), "helper:NotRunning");

    {
        // An endpoint that refuses everyone: something serves the channel, but it cannot be asked.
        PSECURITY_DESCRIPTOR converted{};
        ASSERT_TRUE(ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P", SDDL_REVISION_1, &converted, nullptr));
        const std::unique_ptr<void, LocalFreer> refuseEveryone(converted);
        SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), refuseEveryone.get(), FALSE};
        const Handle endpoint(CreateNamedPipeW(pipeName(channel).c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE, 1, 0, 0,
            0, &attributes));
        ASSERT_NE(endpoint.get(), INVALID_HANDLE_VALUE);
        EXPECT_EQ(errorOf(query("status")), "helper:ConnectionFailed");
    }
    {
        const ScriptedOwner owner(channel, "not JSON");
        EXPECT_EQ(errorOf(query("status")), "helper:ConnectionFailed");
    }
    const MonitoringOwner owner([] { return MonitoringStatus{}; }, channel);
    // Over the protocol's request limit, so it is refused before the owner is asked.
    EXPECT_EQ(errorOf(query("anomalies", {{"cursor", std::string(70'000, 'x')}})), "helper:RequestTooLarge");
    EXPECT_TRUE(query("status").contains("result"));
}

TEST_F(DesktopHelperTest, SlowQueryDoesNotHoldUpAStatusRequestAndEachReplyRepeatsItsId) {
    std::promise<void> release;
    const std::shared_future<void> released = release.get_future().share();
    const MonitoringOwner owner([] { return MonitoringStatus{}; }, channel,
        [&](const std::string&, const json&) -> std::optional<MethodAnswer> {
            released.wait_for(5s);
            return json("slow");
        });

    helper->send({{"id", 7}, {"command", "query"}, {"method", "topProcessGroups"}});
    helper->send({{"id", "status-1"}, {"command", "query"}, {"method", "status"}});

    EXPECT_TRUE(helper->awaitReply("status-1", 3s).contains("result"));
    EXPECT_EQ(helper->awaitReply(7, 0ms), nullptr);
    release.set_value();
    EXPECT_EQ(helper->awaitReply(7), json({{"id", 7}, {"result", "slow"}}));
}

TEST_F(DesktopHelperTest, MalformedAndUnknownRequestsGetAnErrorReplyAndTheHelperGoesOn) {
    const MonitoringOwner owner([] { return MonitoringStatus{}; }, channel);
    const std::string tooDeep = R"({"id":1,"command":"query","method":"status","params":)" +
        std::string(100'000, '[') + std::string(100'000, ']') + "}";
    // Without a usable id, the reply has none to repeat.
    for (const std::string& line : {std::string(), std::string("not JSON"), std::string("[]"), std::string("42"),
             std::string("{\"id\":1,\"command\":\"\xFF\"}"), std::string(R"({"id":1,"command":"query")"),
             std::string(R"({"command":"query","method":"status"})"), std::string(R"({"id":null,"command":"query"})"),
             std::string(R"({"id":1.5,"command":"query"})"), std::string(R"({"id":{},"command":"query"})"), tooDeep}) {
        helper->sendLine(line);
        EXPECT_EQ(errorOf(helper->awaitReply(nullptr)), "helper:InvalidRequest") << line.substr(0, 80);
    }
    EXPECT_EQ(errorOf(helper->ask(json::object())), "helper:InvalidRequest");
    EXPECT_EQ(errorOf(helper->ask({{"command", 5}})), "helper:InvalidRequest");
    EXPECT_EQ(errorOf(helper->ask({{"command", "query"}})), "helper:InvalidRequest");
    EXPECT_EQ(errorOf(helper->ask({{"command", "query"}, {"method", 5}})), "helper:InvalidRequest");
    EXPECT_EQ(errorOf(helper->ask({{"command", "restart"}})), "helper:UnknownCommand");
    // Parameters are the owner's to judge, as with `sentinel query`.
    EXPECT_EQ(errorOf(helper->ask({{"command", "query"}, {"method", "status"}, {"params", 5}})), "owner:InvalidParams");

    EXPECT_TRUE(query("status").contains("result"));
}

TEST_F(DesktopHelperTest, StoppingTheOwnerIsRefusedWithoutAskingIt) {
    std::atomic<bool> isStopRequested{false};
    const MonitoringOwner owner([] { return MonitoringStatus{}; }, channel, {}, [&] { isStopRequested = true; });

    EXPECT_EQ(errorOf(query("stop")), "helper:StopNotAllowed");
    EXPECT_EQ(errorOf(helper->ask({{"command", "stop"}})), "helper:StopNotAllowed");

    // Answered after the owner would have acted on either.
    EXPECT_TRUE(query("status").contains("result"));
    EXPECT_FALSE(isStopRequested);
}

TEST_F(DesktopHelperTest, HelperExitsWhenItsInputClosesWithoutWaitingForARequestInFlight) {
    std::promise<void> asked;
    std::promise<void> release;
    const MonitoringOwner owner([] { return MonitoringStatus{}; }, channel,
        [&](const std::string&, const json&) -> std::optional<MethodAnswer> {
            asked.set_value();
            release.get_future().wait_for(5s);
            return json::object();
        });
    helper->send({{"id", 1}, {"command", "query"}, {"method", "gaps"}});
    ASSERT_EQ(asked.get_future().wait_for(5s), std::future_status::ready);

    helper->closeInput();

    EXPECT_EQ(helper->exitCode(2s), 0u);
    release.set_value();
    EXPECT_TRUE(MonitoringClient(channel).request("status").result);
}

TEST_F(DesktopHelperTest, HelperExitsSoonAfterItsInputClosesWhenTheAppNeitherReadsNorClosesItsOutput) {
    const MonitoringOwner owner([] { return MonitoringStatus{}; }, channel,
        [](const std::string&, const json&) -> std::optional<MethodAnswer> { return json(std::string(100'000, 'x')); });
    const std::string largeReply = json{{"id", 1}, {"command", "query"}, {"method", "gaps"}}.dump();
    // Refused as soon as it is read, without a thread of its own. Either reply is more than the pipe holds.
    const std::string refused = json{{"id", std::string(100'000, 'x')}, {"command", "stop"}}.dump();
    for (const std::string& request : {largeReply, refused}) {
        StdioProcess unread(installation / "sentinel-desktop-helper.exe");
        unread.sendLine(request);
        // Time for a reply to be stuck half-written.
        std::this_thread::sleep_for(500ms);
        EXPECT_FALSE(unread.timeToExit(0ms));

        unread.closeInput();

        // Not 0: the app was left part of a line.
        EXPECT_EQ(unread.exitCode(4s), 1u) << request.substr(0, 80);
    }
}

TEST_F(DesktopHelperTest, RepliesReadyWhenTheInputClosesAreAllWrittenInFullBeforeTheHelperExits) {
    constexpr int COUNT = 200;
    for (int id = 0; id < COUNT; ++id) helper->send({{"id", id}, {"command", "stop"}, {"padding", std::string(1000, 'x')}});

    helper->closeInput();

    EXPECT_EQ(helper->exitCode(5s), 0u);
    for (int id = 0; id < COUNT; ++id) EXPECT_EQ(errorOf(helper->awaitReply(id)), "helper:StopNotAllowed") << id;
}

TEST_F(DesktopHelperTest, HelperThatAbortsExitsWithAnotherCodeInsteadOfShowingADialog) {
    const HiddenDesktop desktop(L"sentinel-" + channel);
    // Without one, a helper that did show a dialog would show it to the user.
    if (!desktop.isUsable()) GTEST_SKIP() << "No hidden desktop can be made here";
    SetEnvironmentVariableW(L"SENTINEL_TEST_CRASH", L"1");
    StdioProcess crashing(installation / "sentinel-desktop-helper.exe", nullptr, desktop.name());
    SetEnvironmentVariableW(L"SENTINEL_TEST_CRASH", nullptr);

    crashing.sendLine(R"({"id":1,"command":"query","method":"status"})");

    // What `abort` exits with when it neither shows a dialog nor reports the crash to Windows.
    EXPECT_EQ(crashing.exitCode(10s), 3u);
}

TEST_F(DesktopHelperTest, StartRepliesOnceTheOwnerAnswersAndTheOwnerOutlivesTheHelper) {
    EXPECT_EQ(errorOf(query("status")), "helper:NotRunning");

    const json started = helper->ask({{"command", "start"}});

    ASSERT_TRUE(started.contains("result")) << started.dump();
    // Asked once, without retrying: the helper has already seen the owner answer.
    const json status = query("status");
    ASSERT_TRUE(status.contains("result")) << status.dump();
    EXPECT_EQ(errorOf(helper->ask({{"command", "start"}})), "helper:AlreadyRunning");

    helper->closeInput();
    EXPECT_EQ(helper->exitCode(2s), 0u);
    std::this_thread::sleep_for(500ms);
    EXPECT_EQ(MonitoringClient(channel).read().ownerId, status.at("result").at("ownerId").get<std::string>());
}

TEST_F(DesktopHelperTest, OfTwoStartsAtOnceOneStartsTheOwnerAndTheOtherFindsItRunning) {
    helper->send({{"id", 1}, {"command", "start"}});
    helper->send({{"id", 2}, {"command", "start"}});
    std::vector<std::string> outcomes{errorOf(helper->awaitReply(1)), errorOf(helper->awaitReply(2))};
    std::sort(outcomes.begin(), outcomes.end());
    EXPECT_EQ(outcomes, (std::vector<std::string>{"", "helper:AlreadyRunning"}));
    EXPECT_TRUE(query("status").contains("result"));
}

TEST_F(DesktopHelperTest, StartTellsAMissingExecutableFromAnUnusableOneAndEitherFromARunningOwner) {
    const auto start = [&] { return errorOf(helper->ask({{"command", "start"}})); };
    std::filesystem::remove(backgroundExecutable);
    EXPECT_EQ(start(), "helper:MissingExecutable");
    {
        const MonitoringOwner owner([] { return MonitoringStatus{}; }, channel);
        EXPECT_EQ(start(), "helper:AlreadyRunning");
    }
    std::ofstream(backgroundExecutable) << "not a program";
    EXPECT_EQ(start(), "helper:LaunchFailed");
    EXPECT_EQ(errorOf(query("status")), "helper:NotRunning");
}

TEST_F(DesktopHelperTest, StartSaysWhyTheOwnerEndedWithoutAnswering) {
    // A file where the data directory belongs, so the owner cannot create it.
    const std::filesystem::path occupied = directory / L"occupied \u00e9";
    std::ofstream(occupied) << "a file";
    SetEnvironmentVariableW(L"SENTINEL_TEST_DATA_DIRECTORY", occupied.c_str());
    restartHelper();

    const json reply = helper->ask({{"command", "start"}});

    EXPECT_EQ(errorOf(reply), "helper:OwnerEnded");
    EXPECT_NE(reply.dump().find("occupied \xC3\xA9"), std::string::npos) << reply.dump();
}

TEST_F(DesktopHelperTest, StartGivesUpOnAnOwnerThatDoesNotAnswerWhileOtherRequestsAreAnswered) {
    const Gate gate(START_GATE, channel);
    restartHelper();
    helper->send({{"id", "start"}, {"command", "start"}});

    EXPECT_EQ(errorOf(query("status")), "helper:NotRunning");
    EXPECT_EQ(helper->awaitReply("start", 0ms), nullptr);
    EXPECT_EQ(errorOf(helper->awaitReply("start")), "helper:NotAnswering");

    // It was left alone, and may still start.
    gate.open();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (query("status").contains("error") && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(20ms);
    }
    EXPECT_TRUE(query("status").contains("result"));
}

TEST_F(DesktopHelperTest, StartSaysWhenTheOwnerMayEndWithWhatStartedTheHelper) {
    const Job harmless(0);
    restartHelper(&harmless);
    EXPECT_EQ(helper->ask({{"command", "start"}}).at("result"), json({{"mayEndWithCaller", false}}));
    EXPECT_EQ(MonitoringClient(channel).stopOwner(5s), StopOutcome::Exited);

    const Job deadly(JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE);
    restartHelper(&deadly);
    EXPECT_EQ(helper->ask({{"command", "start"}}).at("result"), json({{"mayEndWithCaller", true}}));
}

TEST_F(DesktopHelperTest, OwnerLeavesAndOutlivesAJobThatEndsTheHelper) {
    Job job(JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK);
    restartHelper(&job);
    EXPECT_EQ(helper->ask({{"command", "start"}}).at("result"), json({{"mayEndWithCaller", false}}));
    const std::string ownerId = MonitoringClient(channel).read().ownerId;

    job.close();

    // Its input is still open, so only the job can have ended it.
    EXPECT_TRUE(helper->exitCode(2s));
    std::this_thread::sleep_for(500ms);
    EXPECT_EQ(MonitoringClient(channel).read().ownerId, ownerId);
}

TEST_F(DesktopHelperTest, AutostartIsReadEnabledAndDisabledWithoutStartingAnOwner) {
    const auto ask = [&](const char* command) { return helper->ask({{"command", command}}); };
    const json off{{"entry", nullptr}};
    EXPECT_EQ(ask("autostartStatus").at("result"), off);
    EXPECT_EQ(ask("autostartDisable").at("result"), off);

    json on{{"entry", {{"command", sentinel::text::toUtf8(quote(backgroundExecutable))}, {"hasExecutable", true},
        {"startupApps", "On"}}}};
    EXPECT_EQ(ask("autostartEnable").at("result"), on);
    EXPECT_EQ(registeredCommand(), quote(backgroundExecutable));
    EXPECT_EQ(ask("autostartStatus").at("result"), on);
    EXPECT_EQ(errorOf(query("status")), "helper:NotRunning");

    std::filesystem::remove(backgroundExecutable);
    on["entry"]["hasExecutable"] = false;
    EXPECT_EQ(ask("autostartStatus").at("result"), on);
    EXPECT_EQ(errorOf(ask("autostartEnable")), "helper:MissingExecutable");

    EXPECT_EQ(ask("autostartDisable").at("result"), off);
    EXPECT_EQ(registeredCommand(), L"");
    EXPECT_EQ(ask("autostartStatus").at("result"), off);
}

TEST_F(DesktopHelperTest, AutostartSaysWhenStartupAppsHasItOffOrInAStateSentinelDoesNotKnow) {
    for (const auto& [state, name] : {std::pair{BYTE{1}, "Off"}, std::pair{BYTE{3}, "Off"}, std::pair{BYTE{2}, "On"},
             std::pair{BYTE{8}, "Unknown"}}) {
        setStartupAppsSwitch(state);
        for (const char* command : {"autostartEnable", "autostartStatus"}) {
            const json reply = helper->ask({{"command", command}});
            EXPECT_EQ(reply.at("result").at("entry").at("startupApps"), name) << reply.dump();
        }
    }
    EXPECT_EQ(helper->ask({{"command", "autostartDisable"}}).at("result").at("entry"), nullptr);
}

TEST_F(DesktopHelperTest, AutostartChangesHappenInTheOrderTheyAreSent) {
    for (int round = 0; round < 50; ++round) {
        helper->send({{"id", 2 * round}, {"command", "autostartEnable"}});
        helper->send({{"id", 2 * round + 1}, {"command", "autostartDisable"}});
    }
    EXPECT_EQ(helper->ask({{"command", "autostartStatus"}}).at("result").at("entry"), nullptr);
}

TEST_F(DesktopHelperTest, SlowAutostartCommandHoldsUpOnlyLaterAutostartCommands) {
    const MonitoringOwner owner([] { return MonitoringStatus{}; }, channel);
    const Gate gate(AUTOSTART_GATE, channel);
    restartHelper();
    helper->send({{"id", "enable"}, {"command", "autostartEnable"}});
    helper->send({{"id", "disable"}, {"command", "autostartDisable"}});
    helper->send({{"id", "status"}, {"command", "query"}, {"method", "status"}});

    EXPECT_TRUE(helper->awaitReply("status", 3s).contains("result"));
    EXPECT_EQ(helper->awaitReply("enable", 0ms), nullptr);
    EXPECT_EQ(helper->awaitReply("disable", 0ms), nullptr);

    gate.open();
    EXPECT_TRUE(helper->awaitReply("enable").at("result").at("entry").is_object());
    EXPECT_EQ(helper->awaitReply("disable").at("result").at("entry"), nullptr);
    EXPECT_EQ(registeredCommand(), L"");
}

TEST_F(DesktopHelperTest, AutostartThatCannotBeChangedSaysWhy) {
    // The executable's path is the longest that Windows allows a file, 259 characters, so that in quotes
    // it is one longer than Windows allows the command of a sign-in entry.
    const std::wstring name = L"sentinel-background.exe";
    const std::wstring parent = (directory / L"").wstring();
    const std::filesystem::path deep = parent + std::wstring(259 - parent.size() - 1 - name.size(), L'a');
    std::filesystem::create_directory(deep);
    std::filesystem::copy_file(installation / "sentinel-desktop-helper.exe", deep / "helper.exe");
    std::ofstream(deep / name) << "only its presence matters";
    HelperProcess moved(deep / "helper.exe");

    const json reply = moved.ask({{"command", "autostartEnable"}});

    EXPECT_EQ(errorOf(reply), "helper:AutostartFailed");
    EXPECT_NE(reply.dump().find("260"), std::string::npos) << reply.dump();
    EXPECT_EQ(registeredCommand(), L"");
}

TEST_F(DesktopHelperTest, SettingsAreReadAndChangedThroughTheRunningOwnerWithItsRefusals) {
    EXPECT_EQ(errorOf(query("settings")), "helper:NotRunning");
    EXPECT_EQ(errorOf(query("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 512}})), "helper:NotRunning");
    ASSERT_TRUE(helper->ask({{"command", "start"}}).contains("result"));

    EXPECT_EQ(query("trackProcessGroup", {{"name", "cursor.exe"}}).at("result").at("trackedProcessGroups"), json({"Cursor"}));
    EXPECT_EQ(errorOf(query("trackProcessGroup", {{"name", "CURSOR"}})), "owner:InvalidParams");
    EXPECT_EQ(errorOf(query("trackProcessGroup", {{"name", ""}})), "owner:InvalidParams");
    const json changed = query("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 512}});
    EXPECT_EQ(changed.at("result").at("maxDatabaseSizeMiB"), json({{"saved", 512}, {"inUse", 2048}, {"default", 2048}}));
    EXPECT_EQ(query("settings").at("result"), changed.at("result"));
    EXPECT_EQ(registeredCommand(), L"");

    // A start by the helper names no limit of its own, so it uses the saved one.
    ASSERT_EQ(MonitoringClient(channel).stopOwner(5s), StopOutcome::Exited);
    ASSERT_TRUE(helper->ask({{"command", "start"}}).contains("result"));
    EXPECT_EQ(query("settings").at("result").at("maxDatabaseSizeMiB").at("inUse"), 512);
    EXPECT_EQ(query("untrackProcessGroup", {{"name", "Cursor"}}).at("result").at("trackedProcessGroups"), json::array());
}

TEST_F(DesktopHelperTest, ChangingTheLimitRemovesOneFromAnExistingSignInCommandAndNothingElseDoes) {
    const std::wstring path = L"\"C:\\another folder\\sentinel-background.exe\"";
    const std::wstring withLimit = path + L" --max-db-size-mib 64";
    registerCommand(withLimit);
    EXPECT_EQ(errorOf(query("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 512}})), "helper:NotRunning");
    ASSERT_TRUE(helper->ask({{"command", "start"}}).contains("result"));
    EXPECT_EQ(errorOf(query("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 0}})), "owner:InvalidParams");
    EXPECT_TRUE(query("trackProcessGroup", {{"name", "a.exe"}}).contains("result"));
    EXPECT_EQ(registeredCommand(), withLimit);

    EXPECT_TRUE(query("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 512}}).contains("result"));
    EXPECT_EQ(registeredCommand(), path);

    // Enabling again is no change of the limit.
    registerCommand(withLimit);
    EXPECT_TRUE(helper->ask({{"command", "autostartEnable"}}).contains("result"));
    EXPECT_EQ(registeredCommand(), quote(backgroundExecutable) + L" --max-db-size-mib 64");

    // Without one of Sentinel's limits there is nothing to remove.
    registerCommand(path + L" --other 64");
    EXPECT_TRUE(query("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 256}}).contains("result"));
    EXPECT_EQ(registeredCommand(), path + L" --other 64");
}

TEST_F(DesktopHelperTest, LimitThatWasSavedButStaysInTheSignInCommandIsAnAutostartFailure) {
    registerCommand(quote(backgroundExecutable) + L" --max-db-size-mib 64");
    ASSERT_TRUE(helper->ask({{"command", "start"}}).contains("result"));
    HKEY opened{};
    ASSERT_EQ(RegOpenKeyExW(HKEY_CURRENT_USER, (registry + L"\\Run").c_str(), 0, READ_CONTROL | WRITE_DAC, &opened),
        ERROR_SUCCESS);
    const std::unique_ptr<HKEY__, decltype(&RegCloseKey)> key(opened, &RegCloseKey);
    const auto allow = [&](const wchar_t* policy) {
        PSECURITY_DESCRIPTOR converted{};
        EXPECT_TRUE(ConvertStringSecurityDescriptorToSecurityDescriptorW(policy, SDDL_REVISION_1, &converted, nullptr));
        const std::unique_ptr<void, LocalFreer> descriptor(converted);
        EXPECT_EQ(RegSetKeySecurity(key.get(), DACL_SECURITY_INFORMATION, descriptor.get()), ERROR_SUCCESS);
    };
    allow(L"D:P(A;;KR;;;WD)");

    const json reply = query("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 512}});

    allow(L"D:P(A;;KA;;;WD)");
    EXPECT_EQ(errorOf(reply), "helper:AutostartFailed");
    EXPECT_NE(reply.dump().find("The limit was saved"), std::string::npos) << reply.dump();
    EXPECT_EQ(query("settings").at("result").at("maxDatabaseSizeMiB").at("saved"), 512);
}

TEST(DesktopHelperLinkTest, HelperLinksNoSqliteOrCollectorCode) {
    expectNoEngineCode("sentinel-desktop-helper.exe");
}

}  // namespace
