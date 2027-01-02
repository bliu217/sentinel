#include "sentinel/monitoring/client.h"
#include "sentinel/monitoring/history.h"
#include "monitoring/runtime_inputs.h"
#include "database_query.h"
#include "test_support.h"
#include "sentinel/text_encoding.h"

#include <gtest/gtest.h>
#include <windows.h>
#include <aclapi.h>
#include <winioctl.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <filesystem>
#include <format>
#include <fstream>
#include <system_error>
#include <thread>
#include <utility>

using namespace std::chrono_literals;
using namespace sentinel::monitoring;

namespace {

class ChildProcess {
public:
    explicit ChildProcess(std::wstring command, bool hasConsole = false,
        std::function<void(DWORD)> beforeRun = {}) {
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESHOWWINDOW;
        startup.wShowWindow = SW_HIDE;
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE,
                (hasConsole ? CREATE_NEW_CONSOLE : CREATE_NO_WINDOW) | (beforeRun ? CREATE_SUSPENDED : 0),
                nullptr, nullptr, &startup, &process_)) throw std::runtime_error("Cannot start test child");
        if (beforeRun) {
            try {
                beforeRun(process_.dwProcessId);
                if (ResumeThread(process_.hThread) == static_cast<DWORD>(-1)) {
                    throw std::runtime_error("Cannot resume test child");
                }
            } catch (...) {
                TerminateProcess(process_.hProcess, 99);
                WaitForSingleObject(process_.hProcess, 2000);
                CloseHandle(process_.hThread);
                CloseHandle(process_.hProcess);
                throw;
            }
        }
        CloseHandle(process_.hThread);
    }
    ~ChildProcess() {
        if (WaitForSingleObject(process_.hProcess, 0) != WAIT_OBJECT_0) {
            TerminateProcess(process_.hProcess, 99);
            WaitForSingleObject(process_.hProcess, 2000);
        }
        CloseHandle(process_.hProcess);
    }
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;
    [[nodiscard]] DWORD getId() const noexcept { return process_.dwProcessId; }
    [[nodiscard]] bool hasExited() const { return WaitForSingleObject(process_.hProcess, 0) == WAIT_OBJECT_0; }
    /** Begin ending the process by force, without waiting for it to exit. */
    void kill() const { TerminateProcess(process_.hProcess, 99); }
    [[nodiscard]] DWORD wait() const {
        if (WaitForSingleObject(process_.hProcess, 5000) != WAIT_OBJECT_0) throw std::runtime_error("Test child timed out");
        DWORD code{};
        GetExitCodeProcess(process_.hProcess, &code);
        return code;
    }
private:
    PROCESS_INFORMATION process_{};
};

/** Point every `sentinel_test_cli` started while this lives at one shared data directory. */
class SharedCliDataDirectory {
public:
    explicit SharedCliDataDirectory(const std::filesystem::path& directory) {
        SetEnvironmentVariableW(L"SENTINEL_TEST_DATA_DIRECTORY", directory.c_str());
    }
    ~SharedCliDataDirectory() { SetEnvironmentVariableW(L"SENTINEL_TEST_DATA_DIRECTORY", nullptr); }
    SharedCliDataDirectory(const SharedCliDataDirectory&) = delete;
    SharedCliDataDirectory& operator=(const SharedCliDataDirectory&) = delete;
};

/** Point every `sentinel_test_cli` started while this lives at one owner channel. */
class CliChannel {
public:
    explicit CliChannel(const std::wstring& channel) {
        SetEnvironmentVariableW(L"SENTINEL_TEST_CHANNEL", channel.c_str());
    }
    ~CliChannel() { SetEnvironmentVariableW(L"SENTINEL_TEST_CHANNEL", nullptr); }
    CliChannel(const CliChannel&) = delete;
    CliChannel& operator=(const CliChannel&) = delete;
};

[[nodiscard]] DWORD runCli(const std::wstring& arguments) {
    return ChildProcess(quote(executableDirectory() / "sentinel_test_cli.exe") + L" " + arguments).wait();
}

/** Persist through the production engine; only collection is replaced with a controlled pass. */
struct ControlledCollection final : detail::MonitoringEngine {
    std::unique_ptr<detail::MonitoringEngine> production;
    const detail::SamplingPass& pass;
    ControlledCollection(std::unique_ptr<detail::MonitoringEngine> engine, const detail::SamplingPass& input)
        : production(std::move(engine)), pass(input) {}
    detail::SamplingPass collect() override { return pass; }
    sentinel::storage::WriteResult save(const detail::PendingTick& tick) override { return production->save(tick); }
    void applyRetention(std::chrono::system_clock::time_point time) override { production->applyRetention(time); }
    [[nodiscard]] std::optional<sentinel::storage::MaintenanceFailure> takeSummaryFailure() override {
        return production->takeSummaryFailure();
    }
    [[nodiscard]] bool maintainHistory(std::chrono::system_clock::time_point time, const std::function<bool()>& shouldStop) override {
        return production->maintainHistory(time, shouldStop);
    }
    void recordOwnerStart(std::chrono::system_clock::time_point time) override { production->recordOwnerStart(time); }
    void recordCleanStop(std::chrono::system_clock::time_point time) override { production->recordCleanStop(time); }
};

class MonitoringTest : public testing::Test {
protected:
    inline static std::atomic<unsigned> nextId{0};
    const std::wstring channel = L"test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(nextId.fetch_add(1));
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / channel;
    std::chrono::steady_clock::time_point now{};
    /** How long the machine has slept: the awake clock is `now` without it. */
    std::chrono::steady_clock::duration asleep{};
    bool hasWriteFailure{false};
    bool hasOpenFailure{false};
    bool hasMaintenanceFailure{false};
    bool hasUnresolvedCommit{false};
    detail::SamplingPass pass;
    std::vector<detail::PendingTick> saved;
    /** Delivers a power notification to the monitor, as Windows would on suspend or resume. */
    detail::PowerHandler notifyPower;
    /** What the engine does when asked to maintain history; nothing, and with nothing left to do, when absent. */
    std::function<bool(std::chrono::system_clock::time_point, const std::function<bool()>&)> packing;
    struct Engine : detail::MonitoringEngine {
        MonitoringTest& test;
        explicit Engine(MonitoringTest& value) : test(value) {}
        detail::SamplingPass collect() override { return test.pass; }
        sentinel::storage::WriteResult save(const detail::PendingTick& tick) override {
            if (test.hasWriteFailure) return {sentinel::storage::CommitOutcome::Uncommitted, "disk unavailable"};
            if (test.hasUnresolvedCommit) return {sentinel::storage::CommitOutcome::Unresolved, "commit unknown"};
            test.saved.push_back(tick);
            return {sentinel::storage::CommitOutcome::Committed, {}, {},
                test.hasMaintenanceFailure ? "maintenance unavailable" : ""};
        }
        void applyRetention(std::chrono::system_clock::time_point) override {}
        [[nodiscard]] bool maintainHistory(std::chrono::system_clock::time_point time, const std::function<bool()>& shouldStop) override {
            return test.packing && test.packing(time, shouldStop);
        }
        void recordOwnerStart(std::chrono::system_clock::time_point) override {}
        void recordCleanStop(std::chrono::system_clock::time_point) override {}
    };
    detail::RuntimeInputs inputs() {
        return {[this]() -> std::unique_ptr<detail::MonitoringEngine> {
            if (hasOpenFailure) throw std::runtime_error("open database failed");
            return std::make_unique<Engine>(*this);
        }, [this] { return now; }, [this] {
            return std::chrono::system_clock::time_point{std::chrono::duration_cast<std::chrono::system_clock::duration>(now.time_since_epoch())};
        }, [this](detail::PowerHandler handler) {
            notifyPower = std::move(handler);
            return detail::PowerSubscription{};
        }, [this] { return now - asleep; }};
    }
    void SetUp() override {
        std::filesystem::create_directories(directory);
        pass.system.sample = sentinel::telemetry::SystemSample{.cpuUsagePercent = 42,
            .memoryUsedBytes = 73, .memoryAvailableBytes = 27};
    }
    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    /** One anomaly saved in its own tick, occurring and observed at `second`. */
    struct SavedAnomaly {
        int second{};
        sentinel::detection::EventType type{};
        sentinel::detection::EventState state{};
        double value{};
        std::vector<std::wstring> groups;
    };
    static void saveAnomalies(const std::filesystem::path& database, const std::vector<SavedAnomaly>& anomalies) {
        sentinel::storage::SQLiteStore store(database);
        for (const SavedAnomaly& item : anomalies) {
            const std::chrono::steady_clock::time_point steady{std::chrono::seconds(item.second)};
            const std::chrono::system_clock::time_point utc{std::chrono::seconds(item.second)};
            sentinel::attribution::AnomalyEvent event;
            event.detection = {.type = item.type, .state = item.state, .timestamp = steady, .value = item.value,
                .occurredAtUtc = utc};
            event.observedAt = {steady, utc};
            if (!item.groups.empty()) {
                event.processContext = sentinel::attribution::ProcessContext{.sampledAt = {steady, utc}};
                for (const std::wstring& name : item.groups) {
                    event.processContext->groups.push_back({.name = name, .cpuUsagePercent = 10.0,
                        .workingSetBytes = 1000, .privateBytes = 500, .processCount = 2, .measuredProcessCount = 1});
                }
            }
            store.writeTick(utc, sentinel::telemetry::SystemSample{.cpuUsagePercent = item.value,
                .memoryUsedBytes = 73, .memoryAvailableBytes = 27, .utcTimestamp = utc}, std::nullopt, {event});
        }
    }
    /** One tick saved at `utcMs`, with a system sample unless `cpuUsagePercent` is absent. */
    struct SavedSystemTick {
        std::int64_t utcMs{};
        std::optional<double> cpuUsagePercent;
        std::uint64_t memoryUsedBytes{};
    };
    static void saveSystemTicks(const std::filesystem::path& database, const std::vector<SavedSystemTick>& ticks) {
        sentinel::storage::SQLiteStore store(database);
        for (const SavedSystemTick& tick : ticks) {
            const std::chrono::system_clock::time_point utc{std::chrono::milliseconds(tick.utcMs)};
            std::optional<sentinel::telemetry::SystemSample> system;
            if (tick.cpuUsagePercent) {
                system = sentinel::telemetry::SystemSample{.cpuUsagePercent = *tick.cpuUsagePercent,
                    .memoryUsedBytes = tick.memoryUsedBytes, .memoryAvailableBytes = 1000, .utcTimestamp = utc};
            }
            store.writeTick(utc, system, std::nullopt, {});
        }
    }
    /** One process group as a tick saved it; coverage is unknown when `measured` is absent. */
    struct SavedGroup {
        std::wstring name;
        std::optional<double> cpuUsagePercent;
        std::uint64_t workingSetBytes{};
        std::uint64_t privateBytes{};
        std::size_t processCount{};
        std::optional<std::size_t> measured;
    };
    /** One tick saved at `utcMs` with the process groups its sampling pass selected. */
    struct SavedGroupTick {
        std::int64_t utcMs{};
        std::vector<SavedGroup> groups;
    };
    static void saveGroupTicks(const std::filesystem::path& database, const std::vector<SavedGroupTick>& ticks) {
        sentinel::storage::SQLiteStore store(database);
        for (const SavedGroupTick& tick : ticks) {
            const std::chrono::system_clock::time_point utc{std::chrono::milliseconds(tick.utcMs)};
            sentinel::telemetry::ProcessGroupSnapshot snapshot;
            snapshot.time.utc = utc;
            for (const SavedGroup& group : tick.groups) {
                snapshot.groups.push_back({.name = group.name, .cpuUsagePercent = group.cpuUsagePercent,
                    .workingSetBytes = group.workingSetBytes, .privateBytes = group.privateBytes,
                    .processCount = group.processCount, .measuredProcessCount = group.measured});
            }
            store.writeTick(utc, sentinel::telemetry::SystemSample{.cpuUsagePercent = 50, .memoryUsedBytes = 73,
                .memoryAvailableBytes = 27, .utcTimestamp = utc}, snapshot, {});
        }
    }
    /** Answer history methods from `history` beside the monitor's status. */
    [[nodiscard]] static MethodHandler historyMethods(const HistoryQueries& history) {
        return [&history](const std::string& method, const nlohmann::json& params) {
            return history.answer(method, params);
        };
    }
    /** An owner's answer over the pipe for `groups` of `database`, in one bucket over `[0, to)`. */
    [[nodiscard]] nlohmann::json readProcessGroupSeries(const std::filesystem::path& database, int to,
        nlohmann::json groups) {
        Monitor monitor({}, directory / "diagnostics.log", inputs());
        const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
        MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
        const Response response = MonitoringClient(channel).request("processGroupSeries",
            {{"from", 0}, {"to", to}, {"bucket", to}, {"groups", std::move(groups)}});
        EXPECT_TRUE(response.result) << response.raw;
        return response.result.value_or(nlohmann::json::object());
    }
};

TEST_F(MonitoringTest, ClientReadsOnlySavedPassAndKeepsIndependentCopies) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    EXPECT_FALSE(client.read().snapshot);
    monitor.poll();
    auto first = client.read();
    ASSERT_TRUE(first.snapshot);
    ASSERT_TRUE(first.snapshot->system);
    EXPECT_DOUBLE_EQ(first.snapshot->system->cpuUsagePercent, 42);
    EXPECT_FALSE(first.snapshot->processes);
    EXPECT_EQ(first.snapshot->sequence, 1u);
    first.snapshot->system->cpuUsagePercent = 0;
    EXPECT_DOUBLE_EQ(client.readAsync().get().snapshot->system->cpuUsagePercent, 42);
    EXPECT_THROW(MonitoringOwner duplicate([&] { return monitor.read(); }, channel), std::runtime_error);
}

TEST_F(MonitoringTest, StatusRequestReturnsHealthSnapshotAndDiagnosticsWithEnumsAsNames) {
    pass.processes.report.operation = sentinel::telemetry::CollectionOperation::ReadProcessList;
    pass.processes.report.errorCode = ERROR_ACCESS_DENIED;
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    monitor.poll();

    const Response response = MonitoringClient(channel).request("status");
    ASSERT_FALSE(response.error);
    ASSERT_TRUE(response.result);
    const auto envelope = nlohmann::json::parse(response.raw);
    EXPECT_EQ(envelope.at("protocol"), 2);
    EXPECT_FALSE(envelope.contains("error"));
    const nlohmann::json& status = *response.result;
    EXPECT_EQ(status.at("health").at("state"), "Operating");
    EXPECT_EQ(status.at("health").at("system").at("availability"), "Available");
    EXPECT_EQ(status.at("health").at("system").at("operation"), "None");
    EXPECT_EQ(status.at("health").at("processes").at("availability"), "Unavailable");
    EXPECT_EQ(status.at("health").at("processes").at("operation"), "ReadProcessList");
    EXPECT_EQ(status.at("health").at("processes").at("errorCode").get<DWORD>(), ERROR_ACCESS_DENIED);
    EXPECT_EQ(status.at("snapshot").at("system").at("cpuUsagePercent"), 42);
    EXPECT_EQ(status.at("snapshot").at("sequence"), 1);
    EXPECT_TRUE(std::any_of(status.at("diagnostics").begin(), status.at("diagnostics").end(),
        [](const nlohmann::json& item) { return item.at("operation") == "NtQuerySystemInformation"; }));

    const MonitoringStatus typed = MonitoringClient(channel).readAsync().get();
    EXPECT_EQ(typed.health.processes.report.operation, sentinel::telemetry::CollectionOperation::ReadProcessList);
    EXPECT_EQ(typed.ownerId, status.at("ownerId").get<std::string>());
    EXPECT_EQ(MonitoringClient(channel).requestAsync("status").get().result->at("ownerId").get<std::string>(), typed.ownerId);
}

TEST_F(MonitoringTest, ReachableOwnerRefusesUnknownMethodsAndMalformedParamsWithTypedErrors) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    monitor.poll();
    const MonitoringClient client(channel);

    const Response unknown = client.request("statuses");
    ASSERT_TRUE(unknown.error);
    EXPECT_FALSE(unknown.result);
    EXPECT_EQ(unknown.error->kind, ErrorKind::UnknownMethod);
    EXPECT_EQ(nlohmann::json::parse(unknown.raw).at("error").at("kind"), "UnknownMethod");

    for (const nlohmann::json& params : {nlohmann::json::array({1}), nlohmann::json("all"),
            nlohmann::json{{"limit", 5}}}) {
        const Response malformed = client.request("status", params);
        ASSERT_TRUE(malformed.error) << params.dump();
        EXPECT_EQ(malformed.error->kind, ErrorKind::InvalidParams) << params.dump();
        EXPECT_FALSE(malformed.error->message.empty());
        EXPECT_EQ(nlohmann::json::parse(malformed.raw).at("error").at("kind"), "InvalidParams");
    }
    // A refused request leaves the owner serving the next one.
    EXPECT_EQ(client.read().snapshot->sequence, 1u);
}

TEST_F(MonitoringTest, StatusOverTheResponseLimitIsRefusedAsTooLarge) {
    // Twenty selected groups with 250,000-character names make a status of about 5 MB.
    pass.processes.sample.emplace();
    for (std::uint32_t index = 0; index < 20; ++index) {
        const bool isBusy = index < 10;
        pass.processes.sample->processes.push_back({.identity = {100 + index, 1},
            .imageName = std::wstring(250'000, static_cast<wchar_t>(L'a' + index)) + L".exe",
            .cpuUsagePercent = isBusy ? 5.0 + index : 0.0, .workingSetBytes = isBusy ? 1 : 1000u + index});
    }
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    monitor.poll();
    ASSERT_EQ(monitor.read().snapshot->processes->groups.size(), 20u);

    const Response response = MonitoringClient(channel).request("status");
    ASSERT_TRUE(response.error);
    EXPECT_EQ(response.error->kind, ErrorKind::TooLarge);
    EXPECT_LT(response.raw.size(), 1024u);
    EXPECT_THROW(static_cast<void>(MonitoringClient(channel).read()), RequestError);
}

TEST_F(MonitoringTest, OwnerRefusesAnOversizedRequestAsTooLargeWithoutReadingIt) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    monitor.poll();
    // The shared client refuses oversized params before sending, so announce one by hand.
    EXPECT_THROW(static_cast<void>(MonitoringClient(channel).request("status",
        {{"padding", std::string(70'000, 'x')}})), std::invalid_argument);
    const std::wstring name = pipeName(channel);
    const HANDLE pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(pipe, INVALID_HANDLE_VALUE);
    std::uint32_t size = 64 * 1024 + 1;
    DWORD transferred{};
    ASSERT_TRUE(WriteFile(pipe, &size, sizeof(size), &transferred, nullptr));
    size = 0;
    ASSERT_TRUE(ReadFile(pipe, &size, sizeof(size), &transferred, nullptr));
    ASSERT_GT(size, 0u);
    std::string response(size, '\0');
    ASSERT_TRUE(ReadFile(pipe, response.data(), size, &transferred, nullptr));
    const std::byte acknowledgement{};
    static_cast<void>(WriteFile(pipe, &acknowledgement, 1, &transferred, nullptr));
    CloseHandle(pipe);
    const auto refusal = nlohmann::json::parse(response);
    EXPECT_EQ(refusal.at("protocol"), 2);
    EXPECT_EQ(refusal.at("error").at("kind"), "TooLarge");
    EXPECT_FALSE(refusal.at("error").at("message").get<std::string>().empty());
    // The refusal leaves the owner serving the next request.
    EXPECT_EQ(MonitoringClient(channel).read().snapshot->sequence, 1u);
}

TEST_F(MonitoringTest, UnreachableOwnerIsAConnectionErrorNeverATypedError) {
    const MonitoringClient client(channel);
    EXPECT_THROW(static_cast<void>(client.request("status")), ConnectionError);
    EXPECT_THROW(static_cast<void>(client.request("statuses")), ConnectionError);
    EXPECT_THROW(static_cast<void>(client.requestAsync("status").get()), ConnectionError);
    EXPECT_THROW(static_cast<void>(client.read()), ConnectionError);
}

TEST_F(MonitoringTest, ClientSendsOneVersionedRequestAndIgnoresUnknownResponseFields) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    monitor.poll();
    nlohmann::json status;
    {
        // Capture a real status result, then answer from a scripted owner with fields this client predates.
        MonitoringOwner owner([&] { return monitor.read(); }, channel);
        status = *MonitoringClient(channel).request("status").result;
    }
    status["futureSummary"] = {{"anything", 1}};
    status["health"]["futureHealth"] = "Degraded";
    status["snapshot"]["system"]["futureMetric"] = 7;
    const nlohmann::json response{{"protocol", 2}, {"result", status}, {"elapsedMs", 3}};
    {
        ScriptedOwner scripted(channel, response.dump());
        const MonitoringStatus read = MonitoringClient(channel).read();
        EXPECT_EQ(read.ownerId, status.at("ownerId").get<std::string>());
        EXPECT_EQ(read.health.state, MonitoringState::Operating);
        EXPECT_DOUBLE_EQ(read.snapshot->system->cpuUsagePercent, 42);
        const nlohmann::json request = nlohmann::json::parse(scripted.request());
        EXPECT_EQ(request, (nlohmann::json{{"protocol", 2}, {"method", "status"}, {"params", nlohmann::json::object()}}));
    }
    const nlohmann::json refusal{{"protocol", 2}, {"error", {{"kind", "Unavailable"}, {"message", "History is busy"},
        {"reason", "Timeout"}, {"retryAfterMs", 50}}}};
    {
        ScriptedOwner scripted(channel, refusal.dump());
        const Response refused = MonitoringClient(channel).request("anything", {{"from", 0}});
        ASSERT_TRUE(refused.error);
        EXPECT_EQ(refused.error->kind, ErrorKind::Unavailable);
        EXPECT_EQ(refused.error->kindName, "Unavailable");
        EXPECT_EQ(refused.error->reason, ErrorReason::Timeout);
        // A reason added by a newer owner is still typed, as Unrecognized.
        nlohmann::json newer = refusal;
        newer["error"]["reason"] = "Overloaded";
        ScriptedOwner later(channel + L"-newer", newer.dump());
        EXPECT_EQ(MonitoringClient(channel + L"-newer").request("anything").error->reason, ErrorReason::Unrecognized);
        EXPECT_EQ(refused.raw, refusal.dump());
        EXPECT_EQ(nlohmann::json::parse(scripted.request()).at("params"), (nlohmann::json{{"from", 0}}));
    }
    {
        ScriptedOwner scripted(channel, refusal.dump());
        try {
            static_cast<void>(MonitoringClient(channel).read());
            ADD_FAILURE() << "A refused status must throw";
        } catch (const RequestError& error) {
            EXPECT_EQ(error.error().kind, ErrorKind::Unavailable);
        }
    }
}

TEST_F(MonitoringTest, ErrorKindAddedByANewerOwnerIsStillATypedErrorNotAConnectionError) {
    const nlohmann::json refusal{{"protocol", 2}, {"error", {{"kind", "RateLimited"},
        {"message", "Too many requests"}, {"retryAfterMs", 50}}}};
    {
        ScriptedOwner scripted(channel, refusal.dump());
        const Response refused = MonitoringClient(channel).request("status");
        ASSERT_TRUE(refused.error);
        EXPECT_FALSE(refused.result);
        EXPECT_EQ(refused.error->kind, ErrorKind::Unrecognized);
        EXPECT_EQ(refused.error->kindName, "RateLimited");
        EXPECT_EQ(refused.error->message, "Too many requests");
        EXPECT_EQ(refused.raw, refusal.dump());
    }
    {
        ScriptedOwner scripted(channel, refusal.dump());
        try {
            static_cast<void>(MonitoringClient(channel).read());
            ADD_FAILURE() << "A refused status must throw";
        } catch (const RequestError& error) {
            EXPECT_EQ(error.error().kind, ErrorKind::Unrecognized);
            EXPECT_EQ(error.error().kindName, "RateLimited");
        }
    }
}

TEST_F(MonitoringTest, StatusListsEpisodesInProgressUntilANewGenerationBegins) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    const MonitoringClient client(channel);
    const auto collectAt = [&](int second, double cpu) {
        now = std::chrono::steady_clock::time_point{std::chrono::seconds(second)};
        pass.system.sample->timestamp = now;
        pass.system.sample->utcTimestamp = std::chrono::system_clock::time_point{std::chrono::seconds(second)};
        pass.system.sample->cpuUsagePercent = cpu;
        monitor.poll();
    };
    collectAt(0, 10);
    collectAt(1, 95);
    collectAt(2, 97);
    EXPECT_TRUE(client.read().episodesInProgress.empty()); // Two high samples do not confirm an episode.
    collectAt(3, 99);
    const MonitoringStatus confirmed = client.read();
    ASSERT_EQ(confirmed.episodesInProgress.size(), 1u);
    EXPECT_EQ(confirmed.episodesInProgress[0].type, sentinel::detection::EventType::HighCpu);
    EXPECT_EQ(confirmed.episodesInProgress[0].startedUtcMs, 1000);
    EXPECT_DOUBLE_EQ(confirmed.episodesInProgress[0].valueAtStart, 95);
    const nlohmann::json listed = client.request("status").result->at("episodesInProgress");
    EXPECT_EQ(listed, nlohmann::json::parse(R"([{"type":"HighCpu","startedUtcMs":1000,"valueAtStart":95.0}])"));

    hasWriteFailure = true;
    collectAt(4, 99);
    ASSERT_EQ(client.read().health.state, MonitoringState::Recovering);
    hasWriteFailure = false;
    collectAt(5, 99); // Still high, but the recovered generation has not confirmed anything.
    const MonitoringStatus recovered = client.read();
    ASSERT_EQ(recovered.health.state, MonitoringState::Operating);
    EXPECT_EQ(recovered.generation, 2u);
    EXPECT_TRUE(recovered.episodesInProgress.empty());
    EXPECT_EQ(client.request("status").result->at("episodesInProgress"), nlohmann::json::array());
    for (const auto& tick : saved) {
        for (const auto& event : tick.anomalies) {
            EXPECT_NE(event.detection.state, sentinel::detection::EventState::Stopped) << "No episode ending is invented";
        }
    }

    collectAt(6, 99);
    collectAt(7, 99);
    const MonitoringStatus restarted = client.read();
    ASSERT_EQ(restarted.episodesInProgress.size(), 1u);
    EXPECT_EQ(restarted.episodesInProgress[0].startedUtcMs, 5000);
    collectAt(8, 10);
    collectAt(9, 10);
    collectAt(10, 10);
    EXPECT_TRUE(client.read().episodesInProgress.empty()); // A confirmed stop ends the episode.
}

TEST_F(MonitoringTest, SourceWarmupFailureAndRecoveryRemainDistinctFromSavedData) {
    pass.system.sample.reset();
    pass.system.report.isBaseline = true;
    pass.system.report.hasCpuBaseline = true;
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    monitor.poll();
    EXPECT_EQ(client.read().health.system.availability, Availability::Baseline);
    EXPECT_FALSE(client.read().snapshot);
    pass.system.report.isBaseline = false;
    pass.system.report.operation = sentinel::telemetry::CollectionOperation::GlobalMemoryStatusEx;
    pass.system.report.errorCode = ERROR_ACCESS_DENIED;
    for (int second = 1; second <= 2; ++second) {
        now += 1s;
        monitor.poll();
    }
    auto failed = client.read();
    EXPECT_EQ(failed.health.system.consecutiveFailures, 2u);
    EXPECT_EQ(failed.health.system.report.errorCode, ERROR_ACCESS_DENIED);
    EXPECT_FALSE(failed.health.system.lastSuccessUtcMs);
    pass.system = {};
    pass.system.sample = sentinel::telemetry::SystemSample{.cpuUsagePercent = 12};
    pass.system.report.attemptedAt = std::chrono::system_clock::time_point{3s};
    pass.processes.sample.emplace();
    pass.processes.sample->time.utc = std::chrono::system_clock::time_point{3s};
    pass.processes.report.enumerated = 20;
    pass.processes.report.read = 18;
    pass.processes.report.skipped = 2;
    now += 1s;
    monitor.poll();
    auto recovered = client.read();
    EXPECT_EQ(recovered.health.system.consecutiveFailures, 0u);
    EXPECT_EQ(recovered.health.system.lastSuccessUtcMs, 3000);
    EXPECT_EQ(recovered.health.processes.report.skipped, 2u);
    ASSERT_TRUE(recovered.snapshot->processes);
    pass.processes.sample.reset();
    pass.processes.report.operation = sentinel::telemetry::CollectionOperation::ReadProcessList;
    now += 1s;
    monitor.poll();
    EXPECT_FALSE(client.read().snapshot->processes);
    EXPECT_TRUE(client.read().health.lastFailure);
}

TEST_F(MonitoringTest, RecoveryKeepsSavedSnapshotAndUsesOneTwoFourSecondBudget) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    monitor.poll();
    const auto original = client.read();
    hasWriteFailure = true;
    now += 1s;
    monitor.poll();
    EXPECT_EQ(client.read().health.state, MonitoringState::Recovering);
    EXPECT_EQ(client.read().snapshot->sequence, original.snapshot->sequence);
    EXPECT_EQ(client.read().health.nextRecoveryUtcMs, 2000);
    now += 999ms;
    monitor.poll();
    EXPECT_EQ(client.read().health.recoveryAttempts, 0u);
    now += 1ms;
    monitor.poll();
    EXPECT_EQ(client.read().health.recoveryAttempts, 1u);
    EXPECT_EQ(client.read().generation, 2u);
    EXPECT_EQ(client.read().snapshot->generation, 1u);
    EXPECT_EQ(client.read().health.nextRecoveryUtcMs, 4000);
    hasOpenFailure = true;
    now += 2s;
    monitor.poll();
    EXPECT_EQ(client.read().health.recoveryAttempts, 2u);
    EXPECT_EQ(client.read().health.nextRecoveryUtcMs, 8000);
    now += 3999ms;
    monitor.poll();
    EXPECT_EQ(client.read().health.state, MonitoringState::Recovering);
    now += 1ms;
    monitor.poll();
    auto exhausted = client.read();
    EXPECT_EQ(exhausted.health.state, MonitoringState::Failed);
    EXPECT_EQ(exhausted.health.recoveryAttempts, 3u);
    EXPECT_EQ(exhausted.snapshot->ownerId, original.ownerId);
    EXPECT_EQ(exhausted.snapshot->tickUtcMs, original.snapshot->tickUtcMs);
    now += 100s;
    hasWriteFailure = false;
    hasOpenFailure = false;
    monitor.poll();
    EXPECT_EQ(client.read().health.state, MonitoringState::Failed);
}

TEST_F(MonitoringTest, BriefRecoveriesDoNotReplenishBudgetButSixtySavedSecondsDo) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    monitor.poll();
    for (int attempt = 0; attempt < 3; ++attempt) {
        hasWriteFailure = true;
        now += 1s;
        monitor.poll();
        const auto oldSequence = client.read().snapshot->sequence;
        hasWriteFailure = false;
        now += std::chrono::seconds(1 << attempt);
        monitor.poll();
        const auto recovered = client.read();
        EXPECT_EQ(recovered.health.state, MonitoringState::Operating);
        EXPECT_EQ(recovered.health.recoveryAttempts, attempt + 1u);
        EXPECT_EQ(recovered.snapshot->generation, attempt + 2u);
        EXPECT_GT(recovered.snapshot->sequence, oldSequence);
        EXPECT_TRUE(recovered.health.lastFailure);
        EXPECT_EQ(recovered.health.lastGapMilliseconds, 1000 * (1 << attempt));
    }
    for (int second = 1; second <= 59; ++second) {
        now += 1s;
        monitor.poll();
    }
    EXPECT_EQ(client.read().health.recoveryAttempts, 3u);
    now += 1s;
    monitor.poll();
    EXPECT_EQ(client.read().health.recoveryAttempts, 0u);
    hasWriteFailure = true;
    now += 1s;
    monitor.poll();
    EXPECT_EQ(client.read().health.state, MonitoringState::Recovering);
}

TEST_F(MonitoringTest, FourthBriefFailureExhaustsBudgetEvenAfterSuccessfulReopens) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    monitor.poll();
    for (int attempt = 0; attempt < 3; ++attempt) {
        hasWriteFailure = true;
        now += 1s;
        monitor.poll();
        hasWriteFailure = false;
        now += std::chrono::seconds(1 << attempt);
        monitor.poll();
    }
    hasWriteFailure = true;
    now += 1s;
    monitor.poll();
    EXPECT_EQ(client.read().health.state, MonitoringState::Failed);
    EXPECT_EQ(client.read().health.recoveryAttempts, 3u);
}

TEST_F(MonitoringTest, RecoveryWithoutSavableCollectionExhaustsBudgetAndKeepsHealthReadable) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    monitor.poll();
    hasWriteFailure = true;
    now += 1s;
    monitor.poll();
    hasWriteFailure = false;
    pass.system.sample.reset();
    pass.system.report.operation = sentinel::telemetry::CollectionOperation::GetSystemTimes;
    pass.processes.report.operation = sentinel::telemetry::CollectionOperation::ReadProcessList;
    now += 1s;
    monitor.poll();
    const auto first = client.read();
    EXPECT_EQ(first.health.state, MonitoringState::Recovering);
    EXPECT_EQ(first.health.recoveryAttempts, 1u);
    EXPECT_EQ(first.health.nextRecoveryUtcMs, 4000);
    ASSERT_TRUE(first.snapshot);
    EXPECT_EQ(first.snapshot->generation, 1u); // Only the old pending pass was saved.
    now += 1999ms;
    monitor.poll();
    EXPECT_EQ(client.read().generation, first.generation);
    now += 1ms;
    monitor.poll();
    EXPECT_EQ(client.read().health.nextRecoveryUtcMs, 8000);
    now += 4s;
    monitor.poll();
    const auto failed = client.read();
    EXPECT_EQ(failed.health.state, MonitoringState::Failed);
    EXPECT_EQ(failed.health.recoveryAttempts, 3u);
    EXPECT_EQ(failed.snapshot->sequence, first.snapshot->sequence);
    EXPECT_FALSE(failed.health.nextRecoveryUtcMs);
}

TEST_F(MonitoringTest, RecoveryAllowsOneBaselinePassButRequiresANewSavedPass) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    monitor.poll();
    hasWriteFailure = true;
    now += 1s;
    monitor.poll();
    hasWriteFailure = false;
    pass.system.sample.reset();
    pass.system.report.isBaseline = true;
    now += 1s;
    monitor.poll();
    const auto baseline = client.read();
    EXPECT_EQ(baseline.health.state, MonitoringState::Recovering);
    EXPECT_EQ(baseline.health.system.availability, Availability::Baseline);
    EXPECT_FALSE(baseline.health.nextRecoveryUtcMs);
    EXPECT_EQ(baseline.health.recoveryAttempts, 1u);
    EXPECT_EQ(baseline.snapshot->generation, 1u);
    pass.system.report = {};
    pass.system.sample = sentinel::telemetry::SystemSample{.cpuUsagePercent = 12};
    now += 1s;
    monitor.poll();
    const auto recovered = client.read();
    EXPECT_EQ(recovered.health.state, MonitoringState::Operating);
    EXPECT_EQ(recovered.generation, 2u);
    EXPECT_EQ(recovered.snapshot->generation, 2u);
    EXPECT_EQ(recovered.health.recoveryAttempts, 1u);
    EXPECT_EQ(recovered.health.lastGapMilliseconds, 2000);
}

TEST_F(MonitoringTest, RepeatedBaselineOnlyPassesCannotKeepOneRecoveryAttemptAlive) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    monitor.poll();
    hasWriteFailure = true;
    now += 1s;
    monitor.poll();
    hasWriteFailure = false;
    pass.system.sample.reset();
    pass.system.report.isBaseline = true;
    now += 1s;
    monitor.poll();
    EXPECT_FALSE(client.read().health.nextRecoveryUtcMs);
    now += 1s;
    monitor.poll();
    EXPECT_EQ(client.read().health.nextRecoveryUtcMs, 5000);
    EXPECT_EQ(client.read().health.recoveryAttempts, 1u);
}

TEST_F(MonitoringTest, RealSqliteRecoveryReplaysOnceAndDoesNotInventAnEpisodeEnding) {
    struct SqliteEngine final : detail::MonitoringEngine {
        sentinel::storage::SQLiteStore store;
        const detail::SamplingPass& pass;
        bool& loseAcknowledgement;
        SqliteEngine(const std::filesystem::path& path, const detail::SamplingPass& input, bool& lose)
            : store(path), pass(input), loseAcknowledgement(lose) {}
        detail::SamplingPass collect() override { return pass; }
        sentinel::storage::WriteResult save(const detail::PendingTick& tick) override {
            auto result = store.saveTick(tick.identity, tick.utc, tick.system, tick.processes, tick.anomalies);
            if (result.outcome == sentinel::storage::CommitOutcome::Committed && loseAcknowledgement) {
                loseAcknowledgement = false;
                return {sentinel::storage::CommitOutcome::Unresolved, "commit acknowledgement lost"};
            }
            return result;
        }
        void applyRetention(std::chrono::system_clock::time_point) override {}
        [[nodiscard]] bool maintainHistory(std::chrono::system_clock::time_point, const std::function<bool()>&) override { return false; }
        void recordOwnerStart(std::chrono::system_clock::time_point time) override { store.recordOwnerStart(time); }
        void recordCleanStop(std::chrono::system_clock::time_point time) override { store.recordCleanStop(time); }
    };
    const auto database = directory / "sentinel.db";
    bool loseAcknowledgement = false;
    auto runtime = inputs();
    runtime.createEngine = [&] { return std::make_unique<SqliteEngine>(database, pass, loseAcknowledgement); };
    Monitor monitor({}, directory / "diagnostics.log", std::move(runtime));
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    pass.processes.sample.emplace();
    pass.processes.sample->processes.push_back({.identity = {42, 100}, .imageName = L"Cursor.exe",
        .cpuUsagePercent = 10, .workingSetBytes = 1000});
    const auto collectAt = [&](int second, double cpu) {
        now = std::chrono::steady_clock::time_point{std::chrono::seconds(second)};
        pass.system.sample->timestamp = now;
        pass.system.sample->utcTimestamp = std::chrono::system_clock::time_point{std::chrono::seconds(second)};
        pass.system.sample->cpuUsagePercent = cpu;
        pass.processes.sample->time = {now, pass.system.sample->utcTimestamp};
        monitor.poll();
    };
    collectAt(0, 97);
    collectAt(1, 97);
    loseAcknowledgement = true;
    collectAt(2, 97); // The high-CPU start commits, but its acknowledgement is lost.
    ASSERT_EQ(client.read().health.state, MonitoringState::Recovering);
    EXPECT_EQ(client.read().snapshot->tickUtcMs, 1000);
    collectAt(3, 10);
    ASSERT_EQ(client.read().health.state, MonitoringState::Operating);
    EXPECT_EQ(client.read().snapshot->generation, 2u);
    collectAt(4, 10);
    collectAt(5, 10); // A new generation must not invent the old episode's end.
    collectAt(6, 97);
    collectAt(7, 97);
    collectAt(8, 97);
    sentinel::storage::SQLiteStore reader(database);
    const auto ticks = reader.readTicks(std::chrono::system_clock::time_point{},
        std::chrono::system_clock::time_point{9s});
    ASSERT_EQ(ticks.size(), 9u);
    unsigned starts = 0;
    unsigned stops = 0;
    for (const auto& tick : ticks) {
        ASSERT_TRUE(tick.processContext);
        EXPECT_EQ(tick.processContext->groups.size(), 1u);
        for (const auto& event : tick.anomalies) {
            if (event.type != sentinel::detection::EventType::HighCpu) continue;
            if (event.state == sentinel::detection::EventState::Started) ++starts;
            if (event.state == sentinel::detection::EventState::Stopped) ++stops;
        }
    }
    EXPECT_EQ(starts, 2u);
    EXPECT_EQ(stops, 0u);
    const auto status = client.read();
    EXPECT_TRUE(std::any_of(status.diagnostics.begin(), status.diagnostics.end(),
        [](const Diagnostic& item) {
            return item.operation == "recreate" && item.message.find("continuity interrupted") != std::string::npos;
        }));
}

TEST_F(MonitoringTest, OperatingOwnerAppliesRetentionHourlyWithoutRestarting) {
    sentinel::MonitoringConfig config;
    config.retentionPeriod = std::chrono::days(1);
    const auto database = directory / "sentinel.db";
    auto runtime = inputs();
    runtime.createEngine = [&] {
        return std::make_unique<ControlledCollection>(detail::createWindowsEngine(config, database), pass);
    };
    Monitor monitor(config, directory / "diagnostics.log", std::move(runtime));
    const auto pollAt = [&](std::chrono::minutes elapsed) {
        now = std::chrono::steady_clock::time_point{elapsed};
        monitor.poll();
        ASSERT_EQ(monitor.read().health.state, MonitoringState::Operating);
    };
    const auto savedMinutes = [&] {
        sentinel::storage::SQLiteStore reader(database);
        std::vector<std::int64_t> minutes;
        for (const auto& tick : reader.readTicks(std::chrono::system_clock::time_point{},
                std::chrono::system_clock::time_point{std::chrono::days(3)})) {
            minutes.push_back(std::chrono::duration_cast<std::chrono::minutes>(
                std::chrono::milliseconds(tick.utcMilliseconds)).count());
        }
        return minutes;
    };
    constexpr std::chrono::minutes DAY = std::chrono::days(1);
    pollAt(0min);
    pollAt(30min);
    EXPECT_EQ(savedMinutes(), (std::vector<std::int64_t>{0, 30}));
    pollAt(DAY + 10min); // An hour has passed: the tick from minute 0 expires.
    EXPECT_EQ(savedMinutes(), (std::vector<std::int64_t>{30, 1450}));
    pollAt(DAY + 50min); // Minute 30 has expired, but retention is not due again yet.
    EXPECT_EQ(savedMinutes(), (std::vector<std::int64_t>{30, 1450, 1490}));
    pollAt(DAY + 70min);
    EXPECT_EQ(savedMinutes(), (std::vector<std::int64_t>{1450, 1490, 1510}));
    const MonitoringStatus status = monitor.read();
    EXPECT_EQ(status.generation, 1u);
    EXPECT_EQ(status.snapshot->sequence, 5u);
    EXPECT_FALSE(std::any_of(status.diagnostics.begin(), status.diagnostics.end(),
        [](const Diagnostic& item) { return item.source == "recovery"; }));
}

TEST_F(MonitoringTest, OwnerPacksHistoryOlderThanAnHourBetweenPassesAndTheNextOwnerGoesOn) {
    const auto database = directory / "sentinel.db";
    std::vector<SavedGroupTick> ticks;
    for (int second = 0; second < 1500; ++second) {
        ticks.push_back({second * 1000, {{L"Cursor", second % 40 / 3.0, 1000u + second, 500, 3, 2}, {L"wsl", 5, 90, 80, 1, 1}}});
    }
    saveGroupTicks(database, ticks);
    const auto read = [&] {
        const sentinel::storage::SQLiteReader reader(database);
        return reader.readTicks(std::chrono::system_clock::time_point{}, std::chrono::system_clock::time_point{1500s},
            INT64_MIN, 0, 10'000);
    };
    const auto countUnpacked = [&] { return countTicksInRows(database, 1500 * 1000); };
    const auto original = read();
    ASSERT_EQ(original.size(), 1500u);
    const auto runOwner = [&](int first, int seconds) {
        auto runtime = inputs();
        runtime.createEngine = [&] {
            return std::make_unique<ControlledCollection>(detail::createWindowsEngine({}, database), pass);
        };
        Monitor monitor({}, directory / "diagnostics.log", std::move(runtime));
        for (int second = first; second < first + seconds; ++second) {
            now = std::chrono::steady_clock::time_point{std::chrono::seconds(second)};
            const auto before = monitor.read().snapshot ? monitor.read().snapshot->sequence : 0;
            monitor.poll();
            EXPECT_EQ(monitor.read().snapshot->sequence, before + 1);
            now += 20ms;
            monitor.poll();
        }
        EXPECT_EQ(monitor.read().health.state, MonitoringState::Operating);
        EXPECT_FALSE(monitor.read().health.lastFailure);
    };
    // At 01:20:00, the ticks up to 00:20:00 are older than an hour: four blocks of them.
    runOwner(4810, 2);
    EXPECT_EQ(countUnpacked(), 900);
    runOwner(4812, 5);
    EXPECT_EQ(countUnpacked(), 300);
    const auto packed = read();
    ASSERT_EQ(packed.size(), original.size());
    for (std::size_t index = 0; index < packed.size(); ++index) {
        EXPECT_EQ(packed[index].id, original[index].id);
        EXPECT_EQ(packed[index].utcMilliseconds, original[index].utcMilliseconds);
        ASSERT_EQ(packed[index].processContext->groups.size(), 2u);
        EXPECT_EQ(packed[index].processContext->groups[0].cpuUsagePercent, original[index].processContext->groups[0].cpuUsagePercent);
    }
    // The rest follows once it is old enough.
    runOwner(5200, 2);
    EXPECT_EQ(countUnpacked(), 0);
}

TEST_F(MonitoringTest, PackingWaitsForTimeBetweenPassesAndForMonitoringToOperate) {
    int steps = 0;
    packing = [&](auto, const auto&) { ++steps; return true; };
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const auto pollAt = [&](std::chrono::milliseconds time) {
        now = std::chrono::steady_clock::time_point{time};
        monitor.poll();
    };
    pollAt(0ms);
    EXPECT_EQ(steps, 0) << "A pass and packing share no poll, so a stop between them is noticed";
    pollAt(20ms);
    pollAt(40ms);
    EXPECT_EQ(steps, 1) << "One step between two passes";
    pollAt(1000ms);
    EXPECT_EQ(saved.size(), 2u);
    pollAt(1600ms);
    EXPECT_EQ(steps, 1) << "Too close to the next pass";
    pollAt(2000ms);
    pollAt(2020ms);
    EXPECT_EQ(steps, 2);
    hasWriteFailure = true;
    pollAt(3000ms);
    EXPECT_EQ(monitor.read().health.state, MonitoringState::Recovering);
    pollAt(3100ms);
    EXPECT_EQ(steps, 2);
    hasWriteFailure = false;
    pollAt(4000ms);
    EXPECT_EQ(monitor.read().health.state, MonitoringState::Operating);
    notifyPower(detail::PowerEvent::Suspend);
    pollAt(4100ms);
    EXPECT_EQ(steps, 2);
}

TEST_F(MonitoringTest, PackingWithNothingLeftToDoLooksAgainAMinuteLater) {
    int steps = 0;
    packing = [&](auto, const auto&) { ++steps; return false; };
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    for (int second = 0; second < 61; ++second) {
        now = std::chrono::steady_clock::time_point{std::chrono::seconds(second)};
        monitor.poll();
        now += 20ms;
        monitor.poll();
        EXPECT_EQ(steps, second < 60 ? 1 : 2);
    }
}

TEST_F(MonitoringTest, ASlowPackingStepIsToldToStopWellBeforeTheNextPassAndIsFollowedByALongerRest) {
    std::chrono::milliseconds stoppedAfter{};
    int steps = 0;
    packing = [&](auto, const std::function<bool()>& shouldStop) {
        ++steps;
        for (stoppedAfter = 0ms; !shouldStop(); stoppedAfter += 10ms) now += 10ms;
        now += 100ms; // Its last commit cannot be stopped.
        return true;
    };
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    monitor.poll();
    now += 20ms;
    monitor.poll();
    ASSERT_EQ(steps, 1);
    EXPECT_GE(stoppedAfter, 100ms);
    EXPECT_LE(stoppedAfter, 500ms);
    // It took at least 200 ms, so the next step is at least 2 seconds later.
    for (int second = 1; second <= 2; ++second) {
        now = std::chrono::steady_clock::time_point{std::chrono::seconds(second)};
        monitor.poll();
        now += 20ms;
        monitor.poll();
        EXPECT_EQ(steps, 1);
    }
    EXPECT_EQ(saved.size(), 3u);
}

TEST_F(MonitoringTest, AStopCutsPackingShort) {
    std::promise<void> isPacking;
    packing = [&](auto, const std::function<bool()>& shouldStop) {
        isPacking.set_value();
        while (!shouldStop()) std::this_thread::sleep_for(1ms);
        return true;
    };
    // The monitor's clock stands still, so only the stop can end this step.
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    std::jthread worker([&](std::stop_token token) { monitor.run(token); });
    isPacking.get_future().get();
    worker.request_stop();
    worker.join();
    EXPECT_EQ(monitor.read().health.state, MonitoringState::Stopped);
}

TEST_F(MonitoringTest, ASuspendCutsPackingShort) {
    bool isStopped = false;
    packing = [&](auto, const std::function<bool()>& shouldStop) {
        EXPECT_FALSE(shouldStop());
        notifyPower(detail::PowerEvent::Suspend);
        isStopped = shouldStop();
        return true;
    };
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    monitor.poll();
    monitor.poll();
    EXPECT_TRUE(isStopped);
}

TEST_F(MonitoringTest, APackingFailureIsReportedOnceADayAndRetriedWithoutInterruptingMonitoring) {
    std::vector<std::int64_t> attempts;
    const auto utcSeconds = [](std::chrono::system_clock::time_point time) {
        return std::chrono::duration_cast<std::chrono::seconds>(time.time_since_epoch()).count();
    };
    std::function<bool()> attempt = []() -> bool { throw sentinel::storage::SQLiteError(SQLITE_IOERR, "disk I/O error"); };
    packing = [&](std::chrono::system_clock::time_point time, const auto&) {
        attempts.push_back(utcSeconds(time));
        return attempt();
    };
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const auto runUntil = [&](int second) {
        for (; now < std::chrono::steady_clock::time_point{std::chrono::seconds(second)}; now += 980ms) {
            monitor.poll();
            now += 20ms;
            monitor.poll();
        }
    };
    const auto reported = [&] {
        std::vector<Diagnostic> found;
        for (const Diagnostic& item : monitor.read().diagnostics) {
            if (item.operation == "packing" || item.operation == "shrinking") found.push_back(item);
        }
        return found;
    };
    runUntil(3600);
    EXPECT_EQ((std::vector(attempts.begin(), attempts.begin() + 6)), (std::vector<std::int64_t>{0, 1, 3, 7, 15, 31}));
    EXPECT_EQ(attempts.back() - attempts.at(attempts.size() - 2), 600);
    ASSERT_EQ(reported().size(), 1u);
    EXPECT_EQ(reported().front().source, "persistence");
    EXPECT_EQ(reported().front().code, SQLITE_IOERR);
    EXPECT_EQ(monitor.read().health.lastFailure->operation, "packing");
    EXPECT_EQ(monitor.read().health.state, MonitoringState::Operating);
    EXPECT_EQ(monitor.read().generation, 1u);
    EXPECT_EQ(monitor.read().snapshot->sequence, 3600u);

    // The same while deleting for space instead says that it was that.
    attempt = []() -> bool { throw sentinel::storage::ShrinkFailure("disk I/O error", SQLITE_IOERR); };
    runUntil(4300);
    ASSERT_EQ(reported().size(), 2u);
    EXPECT_EQ(reported().back().operation, "shrinking");
    EXPECT_EQ(reported().back().code, SQLITE_IOERR);

    // Another failure is news; then packing works, and the first failure comes back.
    attempt = []() -> bool { throw std::runtime_error("Cannot compress data"); };
    runUntil(5000);
    ASSERT_EQ(reported().size(), 3u);
    EXPECT_FALSE(reported().back().code);
    attempt = [] { return true; };
    runUntil(5700);
    const std::size_t before = attempts.size();
    runUntil(5710);
    EXPECT_EQ(attempts.size(), before + 10);
    attempt = []() -> bool { throw sentinel::storage::SQLiteError(SQLITE_IOERR, "disk I/O error"); };
    runUntil(6700);
    EXPECT_EQ(reported().size(), 3u);
    now += 24h;
    runUntil(6700 + 24 * 3600 + 700);
    EXPECT_EQ(reported().size(), 4u);
}

namespace {

void executeSql(const std::filesystem::path& database, const char* sql) {
    sqlite3* opened{};
    const int result = sqlite3_open16(database.c_str(), &opened);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(opened, &sqlite3_close);
    ASSERT_EQ(result, SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db.get(), sql, nullptr, nullptr, nullptr), SQLITE_OK) << sqlite3_errmsg(db.get());
}

/** Have every save of a history summary in `database` fail. */
void refuseSummaries(const std::filesystem::path& database) {
    executeSql(database, "CREATE TRIGGER failure BEFORE INSERT ON history_summaries "
        "BEGIN SELECT RAISE(ABORT,'no summary'); END");
}

/** The failures of `operation` that `monitor` still holds. */
[[nodiscard]] std::vector<Diagnostic> failuresOf(const Monitor& monitor, const std::string& operation) {
    std::vector<Diagnostic> found;
    for (const Diagnostic& item : monitor.read().diagnostics) {
        if (item.source == "persistence" && item.operation == operation) found.push_back(item);
    }
    return found;
}

}  // namespace

TEST_F(MonitoringTest, AFailureToSaveAHistorySummaryIsReportedAndLeavesMonitoringAndTheTicksAsTheyWere) {
    const auto database = directory / "sentinel.db";
    std::vector<SavedGroupTick> ticks;
    for (int second = 0; second < 300; ++second) ticks.push_back({second * 1000, {{L"Cursor", 5, 1000, 500, 3, 2}}});
    saveGroupTicks(database, ticks);
    {
        // Gives the database its tables of packed history.
        sentinel::storage::SQLiteStore store(database);
        const auto run = store.findPackableTicks(std::chrono::system_clock::time_point{300s}, 150s);
        ASSERT_EQ(store.packTicks(run.value()), 150);
    }
    refuseSummaries(database);
    auto runtime = inputs();
    runtime.createEngine = [&] {
        return std::make_unique<ControlledCollection>(detail::createWindowsEngine({}, database), pass);
    };
    Monitor monitor({}, directory / "diagnostics.log", std::move(runtime));
    for (int second = 4100; second < 4110; ++second) {
        now = std::chrono::steady_clock::time_point{std::chrono::seconds(second)};
        monitor.poll();
        now += 20ms;
        monitor.poll();
    }
    const MonitoringStatus status = monitor.read();
    EXPECT_EQ(status.health.state, MonitoringState::Operating);
    EXPECT_EQ(status.generation, 1u);
    EXPECT_EQ(status.snapshot->sequence, 10u);
    ASSERT_TRUE(status.health.lastFailure);
    EXPECT_EQ(status.health.lastFailure->source, "persistence");
    EXPECT_EQ(status.health.lastFailure->operation, "packing");
    EXPECT_NE(status.health.lastFailure->message.find("no summary"), std::string::npos) << status.health.lastFailure->message;
    EXPECT_EQ(countTicksInRows(database, 300 * 1000), 150);
}

TEST_F(MonitoringTest, TheOwnerSummarizesHistoryOfAnOlderVersionAndReportsOnceWhenItCannot) {
    const auto database = directory / "sentinel.db";
    std::vector<SavedGroupTick> ticks;
    for (int second = 0; second < 900; ++second) ticks.push_back({second * 1000, {{L"Cursor", 5, 1000, 500, 3, 2}}});
    saveGroupTicks(database, ticks);
    {
        sentinel::storage::SQLiteStore store(database);
        while (const auto run = store.findPackableTicks(std::chrono::system_clock::time_point{900s}, 300s)) {
            ASSERT_EQ(store.packTicks(*run), 300);
        }
    }
    executeSql(database, "DELETE FROM history_summaries");
    const auto countSummarized = [&] { return readInteger(database, "SELECT coalesce(sum(tick_count),0) FROM history_summaries"); };
    const auto startAt = [&](int second) {
        now = std::chrono::steady_clock::time_point{std::chrono::seconds(second)};
        auto runtime = inputs();
        runtime.createEngine = [&] {
            return std::make_unique<ControlledCollection>(detail::createWindowsEngine({}, database), pass);
        };
        return std::make_unique<Monitor>(sentinel::MonitoringConfig{}, directory / "diagnostics.log", std::move(runtime));
    };
    const auto runUntil = [&](Monitor& monitor, int second) {
        for (; now < std::chrono::steady_clock::time_point{std::chrono::seconds(second)}; now += 980ms) {
            monitor.poll();
            now += 20ms;
            monitor.poll();
        }
    };
    refuseSummaries(database);
    {
        const auto monitor = startAt(2000);
        runUntil(*monitor, 2010);
        const MonitoringStatus status = monitor->read();
        EXPECT_EQ(status.health.state, MonitoringState::Operating);
        EXPECT_EQ(status.snapshot->sequence, 10u);
        EXPECT_EQ(failuresOf(*monitor, "summarizing").size(), 1u);
        EXPECT_EQ(failuresOf(*monitor, "packing").size(), 0u);
        EXPECT_EQ(countSummarized(), 0);
    }
    executeSql(database, "DROP TRIGGER failure");
    const auto monitor = startAt(2020);
    runUntil(*monitor, 2022);
    // One block between two passes at most.
    EXPECT_EQ(countSummarized(), 600);
    runUntil(*monitor, 2030);
    EXPECT_EQ(countSummarized(), 900);
    EXPECT_EQ(failuresOf(*monitor, "summarizing").size(), 0u);
}

TEST_F(MonitoringTest, AnOwnerStartsAlsoWhenTheRestOfABlockCannotBeSummarized) {
    const auto database = directory / "sentinel.db";
    std::vector<SavedGroupTick> ticks;
    for (int second = 0; second < 300; ++second) ticks.push_back({second * 1000, {{L"Cursor", 5, 1000, 500, 3, 2}}});
    saveGroupTicks(database, ticks);
    {
        sentinel::storage::SQLiteStore store(database);
        const auto run = store.findPackableTicks(std::chrono::system_clock::time_point{300s}, 300s);
        ASSERT_EQ(store.packTicks(run.value()), 300);
    }
    sentinel::MonitoringConfig config;
    config.retentionPeriod = std::chrono::days(1);
    const auto startAt = [&](std::chrono::seconds time) {
        now = std::chrono::steady_clock::time_point{time};
        auto runtime = inputs();
        runtime.createEngine = [&] {
            return std::make_unique<ControlledCollection>(detail::createWindowsEngine(config, database), pass);
        };
        auto monitor = std::make_unique<Monitor>(config, directory / "diagnostics.log", std::move(runtime));
        monitor->poll();
        return monitor;
    };
    const auto countPackedTicks = [&] { return readInteger(database, "SELECT sum(tick_count) FROM tick_blocks"); };

    // Ticks that cannot be deleted are still a failure to start.
    executeSql(database, "CREATE TRIGGER broken BEFORE INSERT ON tick_blocks BEGIN SELECT RAISE(ABORT,'no block'); END");
    const auto broken = startAt(24h + 150s);
    EXPECT_EQ(broken->read().health.state, MonitoringState::Recovering);
    EXPECT_EQ(failuresOf(*broken, "summarizing").size(), 0u);
    EXPECT_EQ(countPackedTicks(), 300);
    executeSql(database, "DROP TRIGGER broken");

    refuseSummaries(database);
    const auto monitor = startAt(24h + 150s);
    EXPECT_EQ(monitor->read().health.state, MonitoringState::Operating);
    ASSERT_TRUE(monitor->read().snapshot);
    EXPECT_EQ(monitor->read().snapshot->sequence, 1u);
    EXPECT_EQ(monitor->read().generation, 1u);
    EXPECT_EQ(countPackedTicks(), 150);
    const auto failures = failuresOf(*monitor, "summarizing");
    ASSERT_EQ(failures.size(), 1u);
    EXPECT_NE(failures.front().message.find("no summary"), std::string::npos) << failures.front().message;
    EXPECT_TRUE(failures.front().code);
}

TEST_F(MonitoringTest, ASaveIntoAFullDatabaseMakesRoomAlsoWhenTheRestOfABlockCannotBeSummarized) {
    const auto database = directory / "sentinel.db";
    std::vector<SavedGroupTick> ticks;
    for (int second = 0; second < 900; ++second) ticks.push_back({second * 1000, {{L"Cursor", 5, 1000, 500, 3, 2}}});
    saveGroupTicks(database, ticks);
    {
        sentinel::storage::SQLiteStore store(database);
        while (const auto run = store.findPackableTicks(std::chrono::system_clock::time_point{900s}, 300s)) {
            ASSERT_EQ(store.packTicks(*run), 300);
        }
    }
    refuseSummaries(database);
    // Leaves no page free of the 1 MiB that the owner may use.
    executeSql(database, "PRAGMA incremental_vacuum; PRAGMA max_page_count=256; CREATE TABLE filler(data BLOB);"
        "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<(256-(SELECT page_count FROM pragma_page_count))) "
        "INSERT INTO filler SELECT randomblob(4000) FROM n");
    ASSERT_EQ(readInteger(database, "PRAGMA page_count"), 256);
    sentinel::MonitoringConfig config;
    config.maxDatabaseSizeMiB = 1;
    auto runtime = inputs();
    runtime.createEngine = [&] {
        return std::make_unique<ControlledCollection>(detail::createWindowsEngine(config, database), pass);
    };
    Monitor monitor(config, directory / "diagnostics.log", std::move(runtime));
    // Each time there is no room, the oldest 256 ticks go, which twice cuts a block.
    for (std::uint64_t saves = 1; readInteger(database, "SELECT count(*) FROM tick_blocks") > 1; ++saves) {
        ASSERT_LT(saves, 1000u);
        now = std::chrono::steady_clock::time_point{std::chrono::seconds(4100 + saves)};
        monitor.poll();
        ASSERT_EQ(monitor.read().health.state, MonitoringState::Operating) << monitor.read().health.lastFailure->message;
        ASSERT_EQ(monitor.read().snapshot->sequence, saves);
    }
    EXPECT_EQ(monitor.read().generation, 1u);
    const auto failures = failuresOf(monitor, "summarizing");
    // Not once for every block that is cut.
    ASSERT_EQ(failures.size(), 1u);
    EXPECT_NE(failures.front().message.find("no summary"), std::string::npos) << failures.front().message;
}

TEST_F(MonitoringTest, MaintenanceFailuresPublishButUnresolvedCommitsDoNot) {
    hasMaintenanceFailure = true;
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    monitor.poll();
    auto committed = client.read();
    ASSERT_TRUE(committed.snapshot);
    EXPECT_EQ(committed.health.state, MonitoringState::Operating);
    EXPECT_EQ(committed.health.lastFailure->operation, "maintenance");
    hasUnresolvedCommit = true;
    now += 1s;
    monitor.poll();
    EXPECT_EQ(client.read().snapshot->sequence, committed.snapshot->sequence);
    EXPECT_EQ(client.read().health.state, MonitoringState::Recovering);
    hasUnresolvedCommit = false;
    hasMaintenanceFailure = false;
    now += 1s;
    monitor.poll();
    EXPECT_EQ(client.read().health.state, MonitoringState::Operating);
    EXPECT_EQ(saved.at(1).identity, committed.ownerId + ":2");
}

TEST_F(MonitoringTest, DiagnosticsStayBoundedAndRotate) {
    pass.system.sample.reset();
    pass.system.report.operation = sentinel::telemetry::CollectionOperation::GetSystemTimes;
    pass.system.report.errorCode = 5;
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    for (int second = 0; second < 1800; ++second) {
        now += 1s;
        monitor.poll();
    }
    const auto status = client.read();
    EXPECT_EQ(status.diagnostics.size(), 64u);
    EXPECT_EQ(status.diagnostics.back().code, 5);
    EXPECT_TRUE(std::filesystem::exists(directory / "diagnostics.log.1"));
    EXPECT_TRUE(std::filesystem::exists(directory / "diagnostics.log.2"));
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        EXPECT_LE(entry.file_size(), 64 * 1024u);
    }
}

TEST_F(MonitoringTest, PersistenceFailureEvidenceSurvivesEngineRecreationInHistoryAndLog) {
    const auto log = directory / "diagnostics.log";
    Monitor monitor({}, log, inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    monitor.poll();
    hasWriteFailure = true;
    now += 1s;
    monitor.poll();
    const auto failed = client.read();
    ASSERT_TRUE(failed.health.lastFailure);
    EXPECT_EQ(failed.health.lastFailure->message, "Uncommitted tick: disk unavailable");
    {
        std::ifstream input(log);
        std::string line;
        bool hasFailure = false;
        while (std::getline(input, line)) {
            const auto record = nlohmann::json::parse(line);
            if (record.at("operation") == "save/open") {
                hasFailure = true;
                EXPECT_EQ(record.at("source"), "persistence");
                EXPECT_EQ(record.at("utcMs"), 1000);
                EXPECT_EQ(record.at("generation"), 1);
            }
        }
        EXPECT_TRUE(hasFailure);
    }
    hasWriteFailure = false;
    now += 1s;
    monitor.poll();
    const auto recovered = client.read();
    EXPECT_EQ(recovered.health.state, MonitoringState::Operating);
    EXPECT_EQ(recovered.generation, 2u);
    ASSERT_TRUE(recovered.health.lastFailure);
    EXPECT_EQ(recovered.health.lastFailure->utcMs, failed.health.lastFailure->utcMs);
    EXPECT_TRUE(std::any_of(recovered.diagnostics.begin(), recovered.diagnostics.end(),
        [](const Diagnostic& item) { return item.operation == "save/open" && item.generation == 1; }));
}

TEST_F(MonitoringTest, RoutineProcessExclusionsDoNotCrowdOutActionableDiagnostics) {
    pass.system.sample.reset();
    pass.system.report.operation = sentinel::telemetry::CollectionOperation::GetSystemTimes;
    pass.system.report.errorCode = ERROR_ACCESS_DENIED;
    pass.processes.sample.emplace();
    pass.processes.report.enumerated = 20;
    pass.processes.report.read = 18;
    pass.processes.report.skipped = 2;
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    monitor.poll();
    pass.system.report = {};
    for (int second = 1; second <= 120; ++second) {
        now += 1s;
        monitor.poll();
    }
    const auto status = client.read();
    EXPECT_EQ(status.health.processes.report.skipped, 2u);
    EXPECT_EQ(std::count_if(status.diagnostics.begin(), status.diagnostics.end(),
        [](const Diagnostic& item) { return item.operation == "coverage"; }), 3);
    EXPECT_TRUE(std::any_of(status.diagnostics.begin(), status.diagnostics.end(),
        [](const Diagnostic& item) { return item.source == "system" && item.code == ERROR_ACCESS_DENIED; }));
}

TEST_F(MonitoringTest, LoggingFailureIsVisibleWithoutHidingPersistenceFailure) {
    Monitor monitor({}, directory, inputs()); // A directory cannot be opened as a log file.
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    hasWriteFailure = true;
    monitor.poll();
    auto failed = client.read();
    EXPECT_TRUE(failed.health.hasLoggingFailure);
    EXPECT_EQ(failed.health.state, MonitoringState::Recovering);
    EXPECT_EQ(failed.health.lastFailure->source, "persistence");
    hasWriteFailure = false;
    now += 1s;
    monitor.poll();
    auto recovered = client.read();
    EXPECT_TRUE(recovered.health.hasLoggingFailure);
    EXPECT_TRUE(recovered.health.lastFailure);
    EXPECT_GT(recovered.diagnostics.size(), failed.diagnostics.size());
}

TEST_F(MonitoringTest, DatabaseOpenFailureExposesAvailableSqliteCode) {
    const auto database = directory / "blocked.db";
    std::filesystem::create_directory(database);
    Monitor monitor({}, database, directory / "diagnostics.log");
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    monitor.poll();
    const auto status = MonitoringClient(channel).read();
    EXPECT_EQ(status.health.state, MonitoringState::Recovering);
    ASSERT_TRUE(status.health.lastFailure);
    EXPECT_EQ(status.health.lastFailure->operation, "save/open");
    EXPECT_EQ(status.health.lastFailure->code, SQLITE_CANTOPEN);
    EXPECT_FALSE(status.snapshot);
}

TEST_F(MonitoringTest, MaintenanceFailureExposesAvailableCodeWithoutLosingSavedTelemetry) {
    struct MaintenanceEngine final : detail::MonitoringEngine {
        sentinel::storage::SQLiteStore store;
        explicit MaintenanceEngine(const std::filesystem::path& database)
            : store(database, 0, [](sentinel::storage::WriteStage stage) {
                if (stage == sentinel::storage::WriteStage::Maintenance) {
                    throw sentinel::storage::SQLiteError(SQLITE_IOERR, "injected maintenance I/O failure");
                }
            }) {}
        detail::SamplingPass collect() override {
            detail::SamplingPass pass;
            pass.system.sample = sentinel::telemetry::SystemSample{.cpuUsagePercent = 42};
            return pass;
        }
        sentinel::storage::WriteResult save(const detail::PendingTick& tick) override {
            return store.saveTick(tick.identity, tick.utc, tick.system, tick.processes, tick.anomalies);
        }
        void applyRetention(std::chrono::system_clock::time_point) override {}
        [[nodiscard]] bool maintainHistory(std::chrono::system_clock::time_point, const std::function<bool()>&) override { return false; }
        void recordOwnerStart(std::chrono::system_clock::time_point time) override { store.recordOwnerStart(time); }
        void recordCleanStop(std::chrono::system_clock::time_point time) override { store.recordCleanStop(time); }
    };
    auto runtime = inputs();
    runtime.createEngine = [&] { return std::make_unique<MaintenanceEngine>(directory / "sentinel.db"); };
    Monitor monitor({}, directory / "diagnostics.log", std::move(runtime));
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    monitor.poll();
    const auto status = MonitoringClient(channel).read();
    EXPECT_EQ(status.health.state, MonitoringState::Operating);
    ASSERT_TRUE(status.snapshot);
    EXPECT_EQ(status.snapshot->system->cpuUsagePercent, 42);
    ASSERT_TRUE(status.health.lastFailure);
    EXPECT_EQ(status.health.lastFailure->operation, "maintenance");
    EXPECT_EQ(status.health.lastFailure->code, SQLITE_IOERR);
}

TEST_F(MonitoringTest, SimultaneousReadersAndDisconnectDoNotOwnMonitoring) {
    EXPECT_THROW(static_cast<void>(MonitoringClient(channel).read()), ConnectionError);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    {
        MonitoringOwner owner([&] { return monitor.read(); }, channel);
        monitor.poll();
        std::vector<std::future<MonitoringStatus>> readers;
        for (int index = 0; index < 16; ++index) readers.push_back(MonitoringClient(channel).readAsync());
        for (auto& reader : readers) EXPECT_EQ(reader.get().snapshot->sequence, 1u);
        now += 1s;
        monitor.poll();
        EXPECT_EQ(MonitoringClient(channel).read().snapshot->sequence, 2u);
    }
    EXPECT_THROW(static_cast<void>(MonitoringClient(channel).read()), ConnectionError);
    MonitoringOwner replacement([&] { return monitor.read(); }, channel);
    EXPECT_EQ(MonitoringClient(channel).read().snapshot->sequence, 2u);
}

TEST_F(MonitoringTest, CooperativeStopInterruptsRecoveryWithoutWaitingForBackoff) {
    hasWriteFailure = true;
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    std::jthread worker([&](std::stop_token stop) { monitor.run(stop); });
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (client.read().health.state == MonitoringState::Starting &&
            std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    EXPECT_EQ(client.read().health.state, MonitoringState::Recovering);
    const auto start = std::chrono::steady_clock::now();
    worker.request_stop();
    worker.join();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
    EXPECT_EQ(client.read().health.state, MonitoringState::Stopped);
}

TEST_F(MonitoringTest, PipeHasProtectedDaclGrantingOnlyCurrentUser) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    HANDLE token{};
    ASSERT_TRUE(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token));
    DWORD size{};
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<std::byte> user(size);
    ASSERT_TRUE(GetTokenInformation(token, TokenUser, user.data(), size, &size));
    CloseHandle(token);
    const PSID userSid = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
    const std::wstring name = pipeName(channel);
    const HANDLE pipe = CreateFileW(name.c_str(), GENERIC_READ | READ_CONTROL, 0, nullptr,
        OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    ASSERT_NE(pipe, INVALID_HANDLE_VALUE);
    PSECURITY_DESCRIPTOR descriptor{};
    PACL dacl{};
    const DWORD result = GetSecurityInfo(pipe, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION,
        nullptr, nullptr, &dacl, nullptr, &descriptor);
    CloseHandle(pipe);
    ASSERT_EQ(result, ERROR_SUCCESS);
    ASSERT_NE(dacl, nullptr);
    EXPECT_EQ(dacl->AceCount, 1);
    void* rawAce{};
    ASSERT_TRUE(GetAce(dacl, 0, &rawAce));
    const auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(rawAce);
    EXPECT_EQ(ace->Header.AceType, ACCESS_ALLOWED_ACE_TYPE);
    EXPECT_TRUE(EqualSid(const_cast<DWORD*>(&ace->SidStart), userSid));
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision{};
    ASSERT_TRUE(GetSecurityDescriptorControl(descriptor, &control, &revision));
    EXPECT_NE(control & SE_DACL_PROTECTED, 0);
    LocalFree(descriptor);
    // Abandon connections before reading; the endpoint must continue serving real clients.
    for (int index = 0; index < 100; ++index) {
        const HANDLE abandoned = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
            nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (abandoned != INVALID_HANDLE_VALUE) CloseHandle(abandoned);
        else WaitNamedPipeW(name.c_str(), 10);
    }
    EXPECT_EQ(MonitoringClient(channel).read().health.state, MonitoringState::Starting);
}

TEST_F(MonitoringTest, SeparateOwnerServesMultipleClientsAndReleasesOwnershipOnStop) {
    const std::wstring eventName = L"Local\\Sentinel-stop-" + channel;
    const HANDLE stop = CreateEventW(nullptr, TRUE, FALSE, eventName.c_str());
    ASSERT_NE(stop, nullptr);
    {
        ChildProcess child(quote(executableDirectory() / "sentinel_test_owner.exe") + L" " +
            quote(directory) + L" " + channel + L" " + eventName);
        MonitoringClient client(channel);
        std::optional<MonitoringStatus> status;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            try { status = client.read(); if (status->snapshot) break; }
            catch (const ConnectionError&) {}
            std::this_thread::sleep_for(10ms);
        }
        ASSERT_TRUE(status);
        ASSERT_TRUE(status->snapshot);
        std::vector<std::future<MonitoringStatus>> readers;
        for (int index = 0; index < 8; ++index) readers.push_back(client.readAsync());
        for (auto& reader : readers) EXPECT_EQ(reader.get().ownerId, status->ownerId);
        EXPECT_THROW(MonitoringOwner duplicate([] { return MonitoringStatus{}; }, channel), std::runtime_error);
        const auto oldSequence = status->snapshot->sequence;
        const auto progressDeadline = std::chrono::steady_clock::now() + 3s;
        while (client.read().snapshot->sequence == oldSequence &&
                std::chrono::steady_clock::now() < progressDeadline) std::this_thread::sleep_for(10ms);
        EXPECT_GT(client.read().snapshot->sequence, oldSequence);
        SetEvent(stop);
        EXPECT_EQ(child.wait(), 0u);
    }
    CloseHandle(stop);
    EXPECT_THROW(static_cast<void>(MonitoringClient(channel).read()), ConnectionError);
    MonitoringOwner replacement([] { return MonitoringStatus{}; }, channel);
    EXPECT_EQ(MonitoringClient(channel).read().health.state, MonitoringState::Starting);
}

TEST_F(MonitoringTest, RealStatusCommandsReadOwnerAndDuplicateStartIsRejected) {
    const CliChannel cliChannel(channel);
    const SharedCliDataDirectory shared(directory);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    monitor.poll();
    std::vector<std::unique_ptr<ChildProcess>> clients;
    for (int index = 0; index < 4; ++index) clients.push_back(std::make_unique<ChildProcess>(
        quote(executableDirectory() / "sentinel_test_cli.exe") + L" status"));
    for (const auto& client : clients) EXPECT_EQ(client->wait(), 0u);
    EXPECT_EQ(runCli(L"start"), 1u);
    now += 1s;
    monitor.poll();
    EXPECT_EQ(MonitoringClient(channel).read().snapshot->sequence, 2u);
}

TEST_F(MonitoringTest, StatusReportsMeasuredMembersOfEachProcessGroup) {
    // A new Cursor helper has no CPU measurement yet; the group still reports its measured member.
    pass.processes.sample.emplace();
    pass.processes.sample->processes = {
        {.identity = {42, 100}, .imageName = L"Cursor.exe", .cpuUsagePercent = 10, .workingSetBytes = 1000},
        {.identity = {43, 200}, .imageName = L"Cursor.exe", .cpuUsagePercent = std::nullopt, .workingSetBytes = 500}};
    const CliChannel cliChannel(channel);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    monitor.poll();

    const auto status = MonitoringClient(channel).read();
    ASSERT_TRUE(status.snapshot);
    ASSERT_TRUE(status.snapshot->processes);
    ASSERT_EQ(status.snapshot->processes->groups.size(), 1u);
    const auto& cursor = status.snapshot->processes->groups[0];
    EXPECT_EQ(cursor.name, L"Cursor");
    ASSERT_TRUE(cursor.cpuUsagePercent);
    EXPECT_DOUBLE_EQ(*cursor.cpuUsagePercent, 10.0);
    EXPECT_EQ(cursor.processCount, 2u);
    EXPECT_EQ(cursor.measuredProcessCount, 1u);

    const auto output = directory / "status.json";
    ChildProcess command(L"cmd.exe /d /c \"" + quote(executableDirectory() / "sentinel_test_cli.exe") +
        L" status > " + quote(output) + L"\"");
    ASSERT_EQ(command.wait(), 0u);
    std::ifstream printed(output);
    const auto json = nlohmann::json::parse(printed);
    EXPECT_EQ(json.at("protocol"), 2);
    const auto& group = json.at("result").at("snapshot").at("processes").at("groups").at(0);
    EXPECT_EQ(group.at("name"), "Cursor");
    EXPECT_EQ(group.at("processCount"), 2);
    EXPECT_EQ(group.at("measuredProcessCount"), 1);
}

TEST_F(MonitoringTest, RealStatusCommandsReadDuringRecoveryAndAfterBudgetExhaustion) {
    const CliChannel cliChannel(channel);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    MonitoringOwner owner([&] { return monitor.read(); }, channel);
    MonitoringClient client(channel);
    monitor.poll();
    const auto original = client.read();
    const auto readWithStatusProcesses = [&] {
        std::vector<std::unique_ptr<ChildProcess>> clients;
        for (int index = 0; index < 4; ++index) clients.push_back(std::make_unique<ChildProcess>(
            quote(executableDirectory() / "sentinel_test_cli.exe") + L" status"));
        std::vector<std::future<MonitoringStatus>> reads;
        for (int index = 0; index < 4; ++index) reads.push_back(client.readAsync());
        for (const auto& process : clients) EXPECT_EQ(process->wait(), 0u);
        for (auto& read : reads) EXPECT_EQ(read.get().ownerId, original.ownerId);
    };
    hasWriteFailure = true;
    now += 1s;
    monitor.poll();
    readWithStatusProcesses();
    EXPECT_EQ(client.read().health.state, MonitoringState::Recovering);
    EXPECT_EQ(client.read().snapshot->sequence, original.snapshot->sequence);
    hasWriteFailure = false;
    now += 1s;
    monitor.poll();
    EXPECT_EQ(client.read().health.state, MonitoringState::Operating);
    EXPECT_EQ(client.read().snapshot->generation, 2u);
    readWithStatusProcesses();
    const auto recovered = client.read();
    hasWriteFailure = true;
    now += 1s;
    monitor.poll();
    now += 2s;
    monitor.poll();
    now += 4s;
    monitor.poll();
    readWithStatusProcesses();
    EXPECT_EQ(client.read().health.state, MonitoringState::Failed);
    EXPECT_EQ(client.read().snapshot->sequence, recovered.snapshot->sequence);
}

TEST_F(MonitoringTest, ProductionCliEntryPointStopsOnCtrlCAndCanRestart) {
    const CliChannel cliChannel(channel);
    for (int restart = 0; restart < 3; ++restart) {
        const bool duringRecovery = restart == 1;
        ChildProcess child(quote(executableDirectory() / "sentinel_test_cli.exe") + L" start", true,
            [duringRecovery](DWORD id) {
                if (duringRecovery) {
                    std::filesystem::create_directories(std::filesystem::temp_directory_path() /
                        (L"sentinel-cli-test-" + std::to_wstring(id)) / "sentinel.db");
                }
            });
        std::optional<MonitoringStatus> status;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            try {
                status = MonitoringClient(channel).read();
                if (duringRecovery ? status->health.state == MonitoringState::Recovering :
                        status->snapshot.has_value()) break;
            }
            catch (const ConnectionError&) {}
            std::this_thread::sleep_for(10ms);
        }
        ASSERT_TRUE(status);
        if (duringRecovery) {
            ASSERT_EQ(status->health.state, MonitoringState::Recovering);
            EXPECT_FALSE(status->snapshot);
        } else {
            ASSERT_TRUE(status->snapshot);
        }
        EXPECT_EQ(runCli(L"status"), 0u);
        ChildProcess interrupt(quote(executableDirectory() / "sentinel_test_owner.exe") + L" --interrupt " +
            std::to_wstring(child.getId()));
        EXPECT_EQ(interrupt.wait(), 0u);
        EXPECT_EQ(child.wait(), 0u);
        EXPECT_THROW(static_cast<void>(MonitoringClient(channel).read()), ConnectionError);
        std::filesystem::remove_all(std::filesystem::temp_directory_path() /
            (L"sentinel-cli-test-" + std::to_wstring(child.getId())));
    }
}

TEST_F(MonitoringTest, ProductionCliEntryPointStopsCleanlyWhenItsConsoleCloses) {
    const CliChannel cliChannel(channel);
    for (int restart = 0; restart < 2; ++restart) {
        ChildProcess child(quote(executableDirectory() / "sentinel_test_cli.exe") + L" start", true);
        const std::filesystem::path dataDirectory = std::filesystem::temp_directory_path() /
            (L"sentinel-cli-test-" + std::to_wstring(child.getId()));
        std::optional<MonitoringStatus> status;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            try { status = MonitoringClient(channel).read(); if (status->snapshot) break; }
            catch (const ConnectionError&) {}
            std::this_thread::sleep_for(10ms);
        }
        ASSERT_TRUE(status);
        ASSERT_TRUE(status->snapshot);
        ChildProcess close(quote(executableDirectory() / "sentinel_test_owner.exe") + L" --close-console " +
            std::to_wstring(child.getId()));
        EXPECT_EQ(close.wait(), 0u);
        // Windows ends the process itself after a close event, so only the evidence is asserted.
        static_cast<void>(child.wait());
        EXPECT_THROW(static_cast<void>(MonitoringClient(channel).read()), ConnectionError);
        std::ifstream log(dataDirectory / "diagnostics.log");
        const std::string contents{std::istreambuf_iterator<char>(log), std::istreambuf_iterator<char>()};
        log.close();
        EXPECT_NE(contents.find("Monitoring stopped cooperatively"), std::string::npos) << contents;
        std::error_code ignored;
        std::filesystem::remove_all(dataDirectory, ignored);
    }
}

TEST_F(MonitoringTest, ProductionCliQueryAndStatusPrintTheVersionTwoStatus) {
    const CliChannel cliChannel(channel);
    const SharedCliDataDirectory shared(directory);
    const auto cli = [&](const std::wstring& arguments, const std::string& name) {
        const auto output = directory / name;
        ChildProcess command(L"cmd.exe /d /c \"" + quote(executableDirectory() / "sentinel_test_cli.exe") + L" " +
            arguments + L" > " + quote(output) + L"\"");
        const DWORD code = command.wait();
        return std::pair{code, readFile(output)};
    };
    const auto [unreachableCode, unreachable] = cli(L"query status", "unreachable.json");
    EXPECT_EQ(unreachableCode, 1u);
    EXPECT_TRUE(unreachable.empty()) << unreachable;
    {
        ChildProcess owner(quote(executableDirectory() / "sentinel_test_cli.exe") + L" start", true);
        std::optional<MonitoringStatus> status;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            try { status = MonitoringClient(channel).read(); if (status->snapshot) break; }
            catch (const ConnectionError&) {}
            std::this_thread::sleep_for(10ms);
        }
        ASSERT_TRUE(status);
        ASSERT_TRUE(status->snapshot);

        for (const auto& [arguments, name] : {std::pair{L"query status", "query.json"},
                std::pair{L"query status --params {}", "query-params.json"}, std::pair{L"status", "status.json"}}) {
            const auto [code, printed] = cli(arguments, name);
            ASSERT_EQ(code, 0u) << printed;
            const auto json = nlohmann::json::parse(printed);
            EXPECT_EQ(json.at("protocol"), 2);
            const auto& result = json.at("result");
            EXPECT_EQ(result.at("ownerId"), status->ownerId);
            EXPECT_EQ(result.at("health").at("state"), "Operating");
            EXPECT_TRUE(result.at("health").at("system").at("availability").is_string());
            EXPECT_TRUE(result.at("health").at("processes").at("operation").is_string());
            EXPECT_GE(result.at("snapshot").at("sequence").get<std::uint64_t>(), status->snapshot->sequence);
            EXPECT_TRUE(result.at("diagnostics").is_array());
            EXPECT_TRUE(result.at("episodesInProgress").is_array());
        }

        const auto [unknownCode, unknown] = cli(L"query statuses", "unknown.json");
        EXPECT_EQ(unknownCode, 2u);
        EXPECT_EQ(nlohmann::json::parse(unknown).at("error").at("kind"), "UnknownMethod");
        const auto [invalidCode, invalid] = cli(L"query status --params [1]", "invalid.json");
        EXPECT_EQ(invalidCode, 2u);
        EXPECT_EQ(nlohmann::json::parse(invalid).at("error").at("kind"), "InvalidParams");
        const auto [notJsonCode, notJson] = cli(L"query status --params not-json", "not-json.json");
        EXPECT_EQ(notJsonCode, 1u);
        EXPECT_TRUE(notJson.empty()) << notJson;

        ChildProcess interrupt(quote(executableDirectory() / "sentinel_test_owner.exe") + L" --interrupt " +
            std::to_wstring(owner.getId()));
        EXPECT_EQ(interrupt.wait(), 0u);
        EXPECT_EQ(owner.wait(), 0u);
    }
}

TEST_F(MonitoringTest, ProductionCliArchiveWorksWithNoOwnerAndLeavesTheDatabaseUnchanged) {
    const auto database = directory / "sentinel.db";
    {
        sentinel::storage::SQLiteStore store(database);
        for (int second = 12; second < 15; ++second) {
            const std::chrono::system_clock::time_point utc{std::chrono::seconds(second)};
            store.writeTick(utc, sentinel::telemetry::SystemSample{.cpuUsagePercent = 42,
                .memoryUsedBytes = 73, .memoryAvailableBytes = 27, .utcTimestamp = utc}, std::nullopt, {});
        }
    }
    const std::string before = readFile(database);
    const SharedCliDataDirectory shared(directory);

    ASSERT_EQ(runCli(L"archive create incident --name Incident"), 0u);
    ASSERT_EQ(runCli(L"archive add incident --from 1970-01-01T00:00:12Z --to 1970-01-01T00:00:14Z "
        L"--include-samples"), 0u);

    std::ifstream samples(directory / "investigations" / "incident" / "samples.jsonl");
    std::string line;
    int count = 0;
    while (std::getline(samples, line)) ++count;
    EXPECT_EQ(count, 2);
    EXPECT_EQ(readFile(database), before);
}

TEST_F(MonitoringTest, ProductionCliArchiveAddWhileOwnerSavesKeepsOwnerOperating) {
    const CliChannel cliChannel(channel);
    const SharedCliDataDirectory shared(directory);
    ChildProcess owner(quote(executableDirectory() / "sentinel_test_cli.exe") + L" start", true);
    std::optional<MonitoringStatus> status;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        try { status = MonitoringClient(channel).read(); if (status->snapshot) break; }
        catch (const ConnectionError&) {}
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_TRUE(status);
    ASSERT_TRUE(status->snapshot);
    const std::uint64_t firstSequence = status->snapshot->sequence;

    ASSERT_EQ(runCli(L"archive create live --name Live"), 0u);
    // Export repeatedly across several of the owner's saves.
    const auto exportUntil = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < exportUntil) {
        ASSERT_EQ(runCli(L"archive add live --from 2000-01-01T00:00:00Z --to 2100-01-01T00:00:00Z "
            L"--include-samples"), 0u);
    }

    const MonitoringStatus after = MonitoringClient(channel).read();
    EXPECT_EQ(after.health.state, MonitoringState::Operating);
    EXPECT_EQ(after.generation, status->generation);
    ASSERT_TRUE(after.snapshot);
    EXPECT_GT(after.snapshot->sequence, firstSequence);
    for (const Diagnostic& diagnostic : after.diagnostics) {
        EXPECT_NE(diagnostic.source, "persistence") << diagnostic.operation << ": " << diagnostic.message;
    }
    EXPECT_GT(std::filesystem::file_size(directory / "investigations" / "live" / "samples.jsonl"), 0u);

    ChildProcess interrupt(quote(executableDirectory() / "sentinel_test_owner.exe") + L" --interrupt " +
        std::to_wstring(owner.getId()));
    EXPECT_EQ(interrupt.wait(), 0u);
    EXPECT_EQ(owner.wait(), 0u);
}

TEST_F(MonitoringTest, ProductionCliArchiveAddGivesTheSameRecordsBeforeWhileAndAfterTheOwnerPacks) {
    const auto database = directory / "sentinel.db";
    const std::int64_t end = std::chrono::duration_cast<std::chrono::milliseconds>(
        (std::chrono::system_clock::now() - 2h).time_since_epoch()).count();
    std::vector<SavedGroupTick> ticks;
    for (int second = 0; second < 1200; ++second) {
        ticks.push_back({end - 1'200'000 + second * 1000, {{L"Cursor", second % 40 / 3.0, 1000u + second, 500, 3, 2}}});
    }
    saveGroupTicks(database, ticks);
    const CliChannel cliChannel(channel);
    const SharedCliDataDirectory shared(directory);
    const auto format = [](std::int64_t utcMs) {
        const std::chrono::sys_time<std::chrono::seconds> time{std::chrono::seconds(utcMs / 1000)};
        return std::format(L"{:%Y-%m-%dT%H:%M:%SZ}", time);
    };
    // Both ends cut through a block.
    const std::wstring selection = L" --from " + format(end - 1'100'000) + L" --to " + format(end - 50'000) + L" --include-samples";
    const auto add = [&](const std::wstring& project) {
        EXPECT_EQ(runCli(L"archive add " + project + selection), 0u);
        return readFile(directory / "investigations" / project / "samples.jsonl");
    };
    const auto addToNew = [&](const std::wstring& project) {
        EXPECT_EQ(runCli(L"archive create " + project + L" --name Copy"), 0u);
        return add(project);
    };
    const std::string unpacked = addToNew(L"before");
    ASSERT_EQ(std::ranges::count(unpacked, '\n'), 1050);

    ChildProcess owner(quote(executableDirectory() / "sentinel_test_cli.exe") + L" start", true);
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    int copies = 0;
    while (countTicksInRows(database, end) != 0 && std::chrono::steady_clock::now() < deadline) {
        EXPECT_TRUE(addToNew(L"while-" + std::to_wstring(copies++)) == unpacked);
    }
    EXPECT_GT(copies, 1);
    EXPECT_EQ(countTicksInRows(database, end), 0);
    EXPECT_TRUE(addToNew(L"after") == unpacked);
    // What was added before packing is not added again.
    EXPECT_TRUE(add(L"before") == unpacked);
    EXPECT_TRUE(add(L"while-0") == unpacked);

    const MonitoringStatus status = MonitoringClient(channel).read();
    EXPECT_EQ(status.health.state, MonitoringState::Operating);
    for (const Diagnostic& diagnostic : status.diagnostics) {
        EXPECT_NE(diagnostic.source, "persistence") << diagnostic.operation << ": " << diagnostic.message;
    }
    ChildProcess interrupt(quote(executableDirectory() / "sentinel_test_owner.exe") + L" --interrupt " +
        std::to_wstring(owner.getId()));
    EXPECT_EQ(interrupt.wait(), 0u);
    EXPECT_EQ(owner.wait(), 0u);
}

using sentinel::detection::EventState;
using sentinel::detection::EventType;

TEST_F(MonitoringTest, AnomaliesQueryReturnsSavedAnomaliesInRangeWithProcessGroupsAndMonitoringState) {
    const auto database = directory / "sentinel.db";
    saveAnomalies(database, {{10, EventType::HighCpu, EventState::Started, 95, {L"Cursor", L"WSL"}},
        {20, EventType::HighMemory, EventState::Started, 91, {}},
        {30, EventType::HighCpu, EventState::Stopped, 40, {L"Cursor"}},
        {40, EventType::SamplingDelay, EventState::Occurred, 2500, {}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    monitor.poll();

    // The range is half-open on the time each anomaly occurred.
    const Response response = MonitoringClient(channel).request("anomalies", {{"from", 15'000}, {"to", 40'000}});
    ASSERT_FALSE(response.error) << response.raw;
    EXPECT_EQ(*response.result, nlohmann::json::parse(R"({
        "monitoringState": "Operating",
        "anomalies": [
            {"type": "HighMemory", "state": "Started", "value": 91.0, "occurredUtcMs": 20000,
             "observedUtcMs": 20000, "processContext": null},
            {"type": "HighCpu", "state": "Stopped", "value": 40.0, "occurredUtcMs": 30000,
             "observedUtcMs": 30000, "processContext": {"sampledUtcMs": 30000, "groups": [
                {"name": "Cursor", "cpuUsagePercent": 10.0, "workingSetBytes": 1000, "privateBytes": 500,
                 "processCount": 2, "measuredProcessCount": 1}]}}],
        "nextCursor": null})"));
}

TEST_F(MonitoringTest, AnomaliesQueryFiltersByTypeAndByProcessGroupAliasAnswersInCanonicalNames) {
    const auto database = directory / "sentinel.db";
    saveAnomalies(database, {{1, EventType::HighCpu, EventState::Started, 95, {L"Cursor", L"WSL"}},
        {2, EventType::HighMemory, EventState::Started, 91, {L"WSL"}},
        {3, EventType::HighCpu, EventState::Stopped, 40, {L"notepad.exe"}},
        {4, EventType::SamplingDelay, EventState::Occurred, 2500, {}},
        {5, EventType::HighMemory, EventState::Stopped, 50, {L"Cursor"}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);
    const auto occurred = [&](nlohmann::json params) {
        params["from"] = 0;
        params["to"] = 10'000;
        const Response response = client.request("anomalies", params);
        EXPECT_FALSE(response.error) << response.raw;
        std::vector<std::int64_t> seconds;
        if (!response.result) return seconds;
        for (const auto& anomaly : response.result->at("anomalies")) {
            seconds.push_back(anomaly.at("occurredUtcMs").get<std::int64_t>() / 1000);
        }
        return seconds;
    };
    using Seconds = std::vector<std::int64_t>;
    EXPECT_EQ(occurred({}), (Seconds{1, 2, 3, 4, 5}));
    EXPECT_EQ(occurred({{"types", {"HighMemory"}}}), (Seconds{2, 5}));
    EXPECT_EQ(occurred({{"types", {"HighCpu", "SamplingDelay"}}}), (Seconds{1, 3, 4}));
    EXPECT_EQ(occurred({{"groups", {"cursor.exe"}}}), (Seconds{1, 5}));
    EXPECT_EQ(occurred({{"groups", {"CURSOR"}}}), (Seconds{1, 5}));
    EXPECT_EQ(occurred({{"groups", {"wsl"}}}), (Seconds{1, 2}));
    EXPECT_EQ(occurred({{"groups", {"VmmemWSL.exe"}}}), (Seconds{1, 2}));
    EXPECT_EQ(occurred({{"groups", {"NOTEPAD.EXE"}}}), (Seconds{3}));
    // Only known executable aliases stand for a group: a bare name is not its executable.
    EXPECT_EQ(occurred({{"groups", {"notepad"}}}), Seconds{});
    EXPECT_EQ(occurred({{"groups", {"cursor.exe", "notepad.exe"}}}), (Seconds{1, 3, 5}));
    EXPECT_EQ(occurred({{"groups", {"cursor"}}, {"types", {"HighMemory"}}}), (Seconds{5}));
    EXPECT_EQ(occurred({{"groups", {"code.exe"}}}), Seconds{});

    // A group matched through an alias is still answered by its canonical name.
    const Response aliased = client.request("anomalies", {{"from", 0}, {"to", 10'000}, {"groups", {"CURSOR.EXE"}}});
    ASSERT_TRUE(aliased.result) << aliased.raw;
    const auto& groups = aliased.result->at("anomalies").at(0).at("processContext").at("groups");
    EXPECT_EQ(groups.at(0).at("name"), "Cursor");
    EXPECT_EQ(groups.at(1).at("name"), "WSL");
}

TEST_F(MonitoringTest, AnomaliesQueryMatchesNonAsciiProcessGroupNamesCaseInsensitively) {
    const auto database = directory / "sentinel.db";
    saveAnomalies(database, {{1, EventType::HighCpu, EventState::Started, 95, {L"\u00c9diteur.exe"}},
        {2, EventType::HighCpu, EventState::Started, 95, {L"\u041f\u0440\u0438\u0432\u0435\u0442.exe"}},
        {3, EventType::HighCpu, EventState::Started, 95, {L"editeur.exe"}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const auto occurred = [&](const std::wstring& group) {
        const Response response = MonitoringClient(channel).request("anomalies",
            {{"from", 0}, {"to", 10'000}, {"groups", {sentinel::text::toUtf8(group)}}});
        EXPECT_TRUE(response.result) << response.raw;
        std::vector<std::int64_t> seconds;
        if (!response.result) return seconds;
        for (const auto& anomaly : response.result->at("anomalies")) {
            seconds.push_back(anomaly.at("occurredUtcMs").get<std::int64_t>() / 1000);
        }
        return seconds;
    };
    using Seconds = std::vector<std::int64_t>;
    // Letters outside ASCII that differ only in case still match.
    EXPECT_EQ(occurred(L"\u00e9DITEUR.EXE"), Seconds{1});
    EXPECT_EQ(occurred(L"\u043f\u0420\u0418\u0412\u0415\u0422.EXE"), Seconds{2});
    // Case folding never strips accents: an unaccented name is a different group.
    EXPECT_EQ(occurred(L"EDITEUR.EXE"), Seconds{3});
}

TEST_F(MonitoringTest, AnomaliesQueryPagesOf200ReturnEveryAnomalyInTheRangeExactlyOnce) {
    // 448 anomalies in range, four sharing each occurrence second, so pages split ties.
    std::vector<SavedAnomaly> anomalies;
    for (int index = 0; index < 456; ++index) {
        anomalies.push_back({100 + index / 4, EventType::HighCpu, EventState::Started, static_cast<double>(index), {}});
    }
    const auto database = directory / "sentinel.db";
    saveAnomalies(database, anomalies);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);

    std::vector<double> values;
    std::vector<std::size_t> pageSizes;
    nlohmann::json cursor = nullptr;
    do {
        // The range excludes the last two seconds: values 448 to 455.
        const Response page = client.request("anomalies", {{"from", 100'000}, {"to", 212'000}, {"cursor", cursor}});
        ASSERT_TRUE(page.result) << page.raw;
        pageSizes.push_back(page.result->at("anomalies").size());
        for (const auto& anomaly : page.result->at("anomalies")) values.push_back(anomaly.at("value").get<double>());
        cursor = page.result->at("nextCursor");
        ASSERT_LE(pageSizes.size(), 4u);
    } while (!cursor.is_null());

    EXPECT_EQ(pageSizes, (std::vector<std::size_t>{200, 200, 48}));
    ASSERT_EQ(values.size(), 448u);
    for (std::size_t index = 0; index < values.size(); ++index) EXPECT_DOUBLE_EQ(values[index], static_cast<double>(index));

    // A range of exactly one page has no next page.
    const Response exact = client.request("anomalies", {{"from", 100'000}, {"to", 150'000}});
    ASSERT_TRUE(exact.result) << exact.raw;
    EXPECT_EQ(exact.result->at("anomalies").size(), 200u);
    EXPECT_TRUE(exact.result->at("nextCursor").is_null());
}

/** Every item a paged method returned, and the size of each page it came in. */
struct Paged {
    std::vector<nlohmann::json> items;
    std::vector<std::size_t> pageSizes;
};

/** Follow `nextCursor` through every page of `method`, asking for each page's `limit` in turn; the last repeats. */
[[nodiscard]] Paged readAllPages(const MonitoringClient& client, const std::string& method, nlohmann::json params,
    const std::vector<std::optional<int>>& limits) {
    Paged paged;
    nlohmann::json cursor = nullptr;
    do {
        const std::optional<int> limit = limits.at(std::min(paged.pageSizes.size(), limits.size() - 1));
        params["cursor"] = cursor;
        if (limit) params["limit"] = *limit;
        else params.erase("limit");
        const Response page = client.request(method, params);
        if (!page.result) throw std::runtime_error(page.raw);
        const auto& items = page.result->at(method);
        paged.pageSizes.push_back(items.size());
        for (const auto& item : items) paged.items.push_back(item);
        cursor = page.result->at("nextCursor");
        if (paged.pageSizes.size() > 1'000) throw std::runtime_error("Paging never ended");
    } while (!cursor.is_null());
    return paged;
}

TEST_F(MonitoringTest, AnomaliesQueryPagesOfTheRequestedLimitReturnEveryAnomalyExactlyOnce) {
    // 123 anomalies, three sharing each occurrence second, so pages split ties; 120 of them lie in the range.
    std::vector<SavedAnomaly> anomalies;
    for (int index = 0; index < 123; ++index) {
        anomalies.push_back({100 + index / 3, EventType::HighCpu, EventState::Started, static_cast<double>(index), {}});
    }
    const auto database = directory / "sentinel.db";
    saveAnomalies(database, anomalies);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);
    // The range excludes the last second: values 120 to 122.
    const nlohmann::json range{{"from", 100'000}, {"to", 140'000}};
    const auto values = [](const Paged& paged) {
        std::vector<double> found;
        for (const auto& anomaly : paged.items) found.push_back(anomaly.at("value").get<double>());
        return found;
    };
    std::vector<double> expected(120);
    for (std::size_t index = 0; index < expected.size(); ++index) expected[index] = static_cast<double>(index);

    const Paged ones = readAllPages(client, "anomalies", range, {1});
    EXPECT_EQ(ones.pageSizes, std::vector<std::size_t>(120, 1));
    EXPECT_EQ(values(ones), expected);

    const Paged fifties = readAllPages(client, "anomalies", range, {50});
    EXPECT_EQ(fifties.pageSizes, (std::vector<std::size_t>{50, 50, 20}));
    EXPECT_EQ(values(fifties), expected);

    const Paged unlimited = readAllPages(client, "anomalies", range, {std::nullopt});
    EXPECT_EQ(unlimited.pageSizes, std::vector<std::size_t>{120});
    EXPECT_EQ(values(unlimited), expected);

    // A limit may change from page to page, even mid-tie, and still every anomaly comes once.
    const Paged changing = readAllPages(client, "anomalies", range, {1, 50, 7, std::nullopt, 2});
    EXPECT_EQ(changing.pageSizes, (std::vector<std::size_t>{1, 50, 7, 62}));
    EXPECT_EQ(values(changing), expected);
}

TEST_F(MonitoringTest, AnomaliesQueryAnswersSavedHistoryWhileRecoveringAndFailedWithTheMonitoringState) {
    const auto database = directory / "sentinel.db";
    saveAnomalies(database, {{1, EventType::HighCpu, EventState::Started, 95, {L"Cursor"}},
        {2, EventType::HighCpu, EventState::Stopped, 40, {L"Cursor"}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);
    const auto query = [&] {
        const Response response = client.request("anomalies", {{"from", 0}, {"to", 10'000}, {"groups", {"cursor.exe"}}});
        EXPECT_TRUE(response.result) << response.raw;
        return response.result.value_or(nlohmann::json::object());
    };
    monitor.poll();
    EXPECT_EQ(query().at("monitoringState"), "Operating");

    hasWriteFailure = true; // Injected persistence failure: every save is refused.
    now += 1s;
    monitor.poll();
    ASSERT_EQ(monitor.read().health.state, MonitoringState::Recovering);
    const nlohmann::json recovering = query();
    EXPECT_EQ(recovering.at("monitoringState"), "Recovering");
    EXPECT_EQ(recovering.at("anomalies").size(), 2u);

    for (const auto delay : {1s, 2s, 4s}) {
        now += delay;
        monitor.poll();
    }
    ASSERT_EQ(monitor.read().health.state, MonitoringState::Failed);
    const nlohmann::json failed = query();
    EXPECT_EQ(failed.at("monitoringState"), "Failed");
    ASSERT_EQ(failed.at("anomalies").size(), 2u);
    EXPECT_EQ(failed.at("anomalies").at(1).at("processContext").at("groups").at(0).at("name"), "Cursor");
}

TEST_F(MonitoringTest, AnomaliesQueryIsUnavailableNotEmptyWhenTheReadConnectionCannotOpen) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    monitor.poll();
    const auto expectUnavailable = [&](const std::filesystem::path& database, const char* situation) {
        const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
        MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
        const Response response = MonitoringClient(channel).request("anomalies", {{"from", 0}, {"to", 10'000}});
        ASSERT_TRUE(response.error) << situation << ": " << response.raw;
        EXPECT_FALSE(response.result) << situation;
        EXPECT_EQ(response.error->kind, ErrorKind::Unavailable) << situation;
        EXPECT_EQ(response.error->reason, ErrorReason::Unreadable) << situation;
        EXPECT_FALSE(response.error->message.empty()) << situation;
        // The owner keeps serving status beside an unreadable history.
        EXPECT_EQ(MonitoringClient(channel).read().health.state, MonitoringState::Operating) << situation;
    };
    expectUnavailable(directory / "missing.db", "no database file");
    std::filesystem::create_directories(directory / "directory.db");
    expectUnavailable(directory / "directory.db", "a directory where the database belongs");
    std::ofstream(directory / "garbage.db", std::ios::binary) << std::string(8192, 'x');
    expectUnavailable(directory / "garbage.db", "a file that is not a database");
    // A read-only connection never creates the database it could not open.
    EXPECT_FALSE(std::filesystem::exists(directory / "missing.db"));
}

TEST_F(MonitoringTest, AnomaliesQueryPastItsTimeLimitIsUnavailableWithTimeoutWhileSamplingContinues) {
    const auto database = directory / "sentinel.db";
    std::vector<SavedAnomaly> anomalies;
    for (int index = 0; index < 300; ++index) {
        anomalies.push_back({index, EventType::HighCpu, EventState::Started, 95, {L"Cursor", L"WSL"}});
    }
    saveAnomalies(database, anomalies);
    const sentinel::MonitoringConfig config;
    auto runtime = inputs();
    runtime.createEngine = [&] {
        return std::make_unique<ControlledCollection>(detail::createWindowsEngine(config, database), pass);
    };
    Monitor monitor(config, directory / "diagnostics.log", std::move(runtime));
    // The query clock: its first reading starts the query. Any later reading, taken while the query
    // runs, waits until the test has sampled, then reports three seconds later: past the two-second limit.
    std::mutex clockMutex;
    std::condition_variable clockChanged;
    bool isQueryWaiting = false;
    bool isReleased = false;
    int readings = 0;
    const std::chrono::steady_clock::time_point queryStart{1h};
    detail::HistoryInputs historyInputs;
    historyInputs.steadyNow = [&] {
        std::unique_lock lock(clockMutex);
        if (readings++ == 0) return queryStart;
        isQueryWaiting = true;
        clockChanged.notify_all();
        clockChanged.wait(lock, [&] { return isReleased; });
        return queryStart + 3s;
    };
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s, std::move(historyInputs));
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    monitor.poll();
    ASSERT_EQ(monitor.read().health.state, MonitoringState::Operating);
    const std::uint64_t sequence = monitor.read().snapshot->sequence;

    std::future<Response> query = MonitoringClient(channel).requestAsync("anomalies", {{"from", 0}, {"to", 1'000'000}});
    {
        std::unique_lock lock(clockMutex);
        ASSERT_TRUE(clockChanged.wait_for(lock, 5s, [&] { return isQueryWaiting; })) << "The query never ran";
    }
    // Sampling passes run and save on schedule while the query is still in progress.
    for (int passes = 1; passes <= 3; ++passes) {
        now += 1s;
        monitor.poll();
        const MonitoringStatus status = monitor.read();
        EXPECT_EQ(status.health.state, MonitoringState::Operating);
        EXPECT_EQ(status.snapshot->sequence, sequence + passes);
        EXPECT_EQ(status.snapshot->tickUtcMs, passes * 1000);
    }
    {
        const std::lock_guard lock(clockMutex);
        isReleased = true;
    }
    clockChanged.notify_all();

    const Response response = query.get();
    ASSERT_TRUE(response.error) << response.raw;
    EXPECT_FALSE(response.result);
    EXPECT_EQ(response.error->kind, ErrorKind::Unavailable);
    EXPECT_EQ(response.error->reason, ErrorReason::Timeout);
    EXPECT_EQ(nlohmann::json::parse(response.raw).at("error").at("reason"), "Timeout");
    // The owner saved all four of its passes, beside the four earlier anomaly ticks in that range.
    const sentinel::storage::SQLiteReader reader(database);
    EXPECT_EQ(reader.readTicks(std::chrono::system_clock::time_point{}, std::chrono::system_clock::time_point{4s}).size(), 8u);
}

TEST_F(MonitoringTest, AnomaliesQueryOnALockedDatabaseTimesOutWithinItsLimitNotTheLockWait) {
    const auto database = directory / "sentinel.db";
    saveAnomalies(database, {{1, EventType::HighCpu, EventState::Started, 95, {L"Cursor"}}});
    // Another connection holds an exclusive write lock, which blocks every reader until released.
    sqlite3* holder = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &holder), SQLITE_OK);
    const auto closeHolder = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>(holder, &sqlite3_close);
    ASSERT_EQ(sqlite3_exec(holder, "PRAGMA locking_mode=EXCLUSIVE; BEGIN EXCLUSIVE; "
        "CREATE TABLE lock_holder(value INTEGER);", nullptr, nullptr, nullptr), SQLITE_OK) << sqlite3_errmsg(holder);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    detail::HistoryInputs historyInputs;
    historyInputs.timeLimit = 300ms;
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s, std::move(historyInputs));
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));

    const auto started = std::chrono::steady_clock::now();
    const Response response = MonitoringClient(channel).request("anomalies", {{"from", 0}, {"to", 10'000}});
    const auto elapsed = std::chrono::steady_clock::now() - started;
    ASSERT_TRUE(response.error) << response.raw;
    EXPECT_EQ(response.error->kind, ErrorKind::Unavailable);
    EXPECT_EQ(response.error->reason, ErrorReason::Timeout) << response.raw;
    // The lock wait is held to the query's limit, far below SQLite's own lock wait or the client's answer wait.
    EXPECT_LT(elapsed, 1500ms);
}

/** Run `sentinel_test_cli` with `arguments`, returning its exit code and everything it printed to stdout. */
[[nodiscard]] std::pair<DWORD, std::string> runCliPrinting(const std::wstring& arguments,
    const std::filesystem::path& output,
    const std::filesystem::path& executable = executableDirectory() / "sentinel_test_cli.exe") {
    SECURITY_ATTRIBUTES inheritable{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    const HANDLE file = CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inheritable, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot create CLI output file");
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdOutput = file;
    startup.hStdError = file;
    std::wstring command = quote(executable) + L" " + arguments;
    PROCESS_INFORMATION process{};
    const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
        nullptr, nullptr, &startup, &process);
    CloseHandle(file);
    if (!started) throw std::runtime_error("Cannot start the CLI");
    CloseHandle(process.hThread);
    DWORD code = 99;
    if (WaitForSingleObject(process.hProcess, 20'000) == WAIT_OBJECT_0) GetExitCodeProcess(process.hProcess, &code);
    else TerminateProcess(process.hProcess, 99);
    CloseHandle(process.hProcess);
    return {code, readFile(output)};
}

/** Quote JSON as one command-line argument, as the C runtime splits it. */
[[nodiscard]] std::wstring jsonArgument(const nlohmann::json& value) {
    std::wstring argument = L"\"";
    for (const char character : value.dump()) {
        if (character == '"') argument += L"\\\"";
        else argument += static_cast<wchar_t>(character);
    }
    return argument + L"\"";
}

TEST_F(MonitoringTest, ProductionCliQueryAnomaliesReadsTheRunningOwnersDatabaseFilteredByTypeAndGroupAlias) {
    const CliChannel cliChannel(channel);
    // History the owner saved an hour ago, recent enough to survive its startup retention.
    const int hourAgo = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()) - 3600;
    saveAnomalies(directory / "sentinel.db", {{hourAgo, EventType::HighCpu, EventState::Started, 95, {L"Cursor", L"WSL"}},
        {hourAgo + 1, EventType::HighMemory, EventState::Started, 91, {L"Cursor"}},
        {hourAgo + 2, EventType::HighCpu, EventState::Stopped, 40, {L"notepad.exe"}},
        {hourAgo + 3, EventType::HighCpu, EventState::Stopped, 45, {L"Cursor"}},
        {hourAgo + 4, EventType::HighMemory, EventState::Stopped, 60, {L"notepad.exe"}},
        {hourAgo + 5, EventType::HighMemory, EventState::Started, 92, {L"notepad.exe"}},
        {hourAgo + 6, EventType::HighMemory, EventState::Stopped, 61, {L"notepad.exe"}}});
    const SharedCliDataDirectory shared(directory);
    ChildProcess owner(quote(executableDirectory() / "sentinel_test_cli.exe") + L" start", true);
    std::optional<MonitoringStatus> status;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        try { status = MonitoringClient(channel).read(); if (status->snapshot) break; }
        catch (const ConnectionError&) {}
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_TRUE(status);
    ASSERT_TRUE(status->snapshot);
    const std::int64_t from = std::int64_t{hourAgo} * 1000;
    const nlohmann::json range{{"from", from}, {"to", from + 10'000}};

    nlohmann::json filtered = range;
    filtered["types"] = {"HighCpu"};
    filtered["groups"] = {"cursor.exe"};
    const auto [code, printed] = runCliPrinting(L"query anomalies --params " + jsonArgument(filtered),
        directory / "filtered.json");
    ASSERT_EQ(code, 0u) << printed;
    const auto json = nlohmann::json::parse(printed);
    EXPECT_EQ(json.at("protocol"), 2);
    const auto& result = json.at("result");
    EXPECT_EQ(result.at("monitoringState"), "Operating");
    EXPECT_TRUE(result.at("nextCursor").is_null());
    const auto& anomalies = result.at("anomalies");
    ASSERT_EQ(anomalies.size(), 2u) << printed;
    EXPECT_EQ(anomalies.at(0).at("occurredUtcMs"), from);
    EXPECT_EQ(anomalies.at(0).at("type"), "HighCpu");
    EXPECT_EQ(anomalies.at(0).at("state"), "Started");
    EXPECT_EQ(anomalies.at(0).at("processContext").at("groups").at(0).at("name"), "Cursor");
    EXPECT_EQ(anomalies.at(0).at("processContext").at("groups").at(1).at("name"), "WSL");
    EXPECT_EQ(anomalies.at(1).at("occurredUtcMs"), from + 3000);
    EXPECT_EQ(anomalies.at(1).at("state"), "Stopped");

    const auto [allCode, all] = runCliPrinting(L"query anomalies --params " + jsonArgument(range),
        directory / "all.json");
    ASSERT_EQ(allCode, 0u) << all;
    EXPECT_EQ(nlohmann::json::parse(all).at("result").at("anomalies").size(), 7u);

    nlohmann::json whole = range;
    whole["types"] = {"HighMemory"};
    const auto [episodesCode, episodes] = runCliPrinting(L"query episodes --params " + jsonArgument(whole),
        directory / "episodes.json");
    ASSERT_EQ(episodesCode, 0u) << episodes;
    const auto memory = nlohmann::json::parse(episodes).at("result").at("episodes");
    ASSERT_EQ(memory.size(), 2u) << episodes;
    EXPECT_EQ(memory.at(0).at("startUtcMs"), from + 1000);
    EXPECT_EQ(memory.at(0).at("endUtcMs"), from + 4000);
    EXPECT_EQ(memory.at(1).at("startUtcMs"), from + 5000);

    // A limit of 5 pages the same range, and the next page continues where the first ended.
    nlohmann::json limited = range;
    limited["limit"] = 5;
    const auto [firstCode, first] = runCliPrinting(L"query anomalies --params " + jsonArgument(limited),
        directory / "first.json");
    ASSERT_EQ(firstCode, 0u) << first;
    const auto firstPage = nlohmann::json::parse(first).at("result");
    ASSERT_EQ(firstPage.at("anomalies").size(), 5u) << first;
    EXPECT_EQ(firstPage.at("anomalies").at(4).at("occurredUtcMs"), from + 4000);
    ASSERT_TRUE(firstPage.at("nextCursor").is_string()) << first;
    limited["cursor"] = firstPage.at("nextCursor");
    const auto [secondCode, second] = runCliPrinting(L"query anomalies --params " + jsonArgument(limited),
        directory / "second.json");
    ASSERT_EQ(secondCode, 0u) << second;
    const auto secondPage = nlohmann::json::parse(second).at("result");
    ASSERT_EQ(secondPage.at("anomalies").size(), 2u) << second;
    EXPECT_EQ(secondPage.at("anomalies").at(0).at("occurredUtcMs"), from + 5000);
    EXPECT_EQ(secondPage.at("anomalies").at(1).at("occurredUtcMs"), from + 6000);
    EXPECT_TRUE(secondPage.at("nextCursor").is_null());

    const auto [invalidCode, invalid] = runCliPrinting(L"query anomalies --params " +
        jsonArgument({{"from", from}}), directory / "invalid.json");
    EXPECT_EQ(invalidCode, 2u);
    EXPECT_EQ(nlohmann::json::parse(invalid).at("error").at("kind"), "InvalidParams");

    ChildProcess interrupt(quote(executableDirectory() / "sentinel_test_owner.exe") + L" --interrupt " +
        std::to_wstring(owner.getId()));
    EXPECT_EQ(interrupt.wait(), 0u);
    EXPECT_EQ(owner.wait(), 0u);
}

TEST_F(MonitoringTest, ProductionCliQuerySystemSeriesBucketsTheRunningOwnersSavedTicks) {
    const CliChannel cliChannel(channel);
    // Ticks the owner saved an hour ago, recent enough to survive its startup retention.
    const std::int64_t from = (std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count() - 3600) * 1000;
    saveSystemTicks(directory / "sentinel.db", {{from, 10, 100}, {from + 1'000, 20, 200}, {from + 2'000, 60, 600},
        {from + 7'000, 40, 400}});
    const SharedCliDataDirectory shared(directory);
    ChildProcess owner(quote(executableDirectory() / "sentinel_test_cli.exe") + L" start", true);
    std::optional<MonitoringStatus> status;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        try { status = MonitoringClient(channel).read(); if (status->snapshot) break; }
        catch (const ConnectionError&) {}
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_TRUE(status);
    ASSERT_TRUE(status->snapshot);

    // The production owner samples once a second, so each 5-second bucket expects five ticks.
    const auto [code, printed] = runCliPrinting(L"query systemSeries --params " +
        jsonArgument({{"from", from}, {"to", from + 15'000}, {"bucket", 5'000}}), directory / "series.json");
    ASSERT_EQ(code, 0u) << printed;
    const auto json = nlohmann::json::parse(printed);
    EXPECT_EQ(json.at("protocol"), 2);
    const auto& result = json.at("result");
    EXPECT_EQ(result.at("monitoringState"), "Operating");
    const auto& buckets = result.at("buckets");
    ASSERT_EQ(buckets.size(), 3u) << printed;
    EXPECT_EQ(buckets.at(0).at("startUtcMs"), from);
    EXPECT_EQ(buckets.at(0).at("tickCount"), 3);
    EXPECT_EQ(buckets.at(0).at("expectedTickCount"), 5);
    EXPECT_EQ(buckets.at(0).at("cpuUsagePercent"), nlohmann::json({{"min", 10.0}, {"avg", 30.0}, {"max", 60.0}}));
    EXPECT_EQ(buckets.at(0).at("memoryUsedBytes"), nlohmann::json({{"min", 100}, {"avg", 300.0}, {"max", 600}}));
    EXPECT_EQ(buckets.at(1).at("tickCount"), 1);
    EXPECT_EQ(buckets.at(1).at("cpuUsagePercent").at("avg"), 40.0);
    EXPECT_EQ(buckets.at(2).at("tickCount"), 0);
    EXPECT_TRUE(buckets.at(2).at("cpuUsagePercent").is_null());
    EXPECT_TRUE(buckets.at(2).at("memoryUsedBytes").is_null());

    const auto [tooManyCode, tooMany] = runCliPrinting(L"query systemSeries --params " +
        jsonArgument({{"from", from}, {"to", from + 86'400'000}, {"bucket", 1'000}}), directory / "too-many.json");
    EXPECT_EQ(tooManyCode, 2u);
    EXPECT_EQ(nlohmann::json::parse(tooMany).at("error").at("kind"), "InvalidParams");

    ChildProcess interrupt(quote(executableDirectory() / "sentinel_test_owner.exe") + L" --interrupt " +
        std::to_wstring(owner.getId()));
    EXPECT_EQ(interrupt.wait(), 0u);
    EXPECT_EQ(owner.wait(), 0u);
}

TEST_F(MonitoringTest, ProductionCliQueriesProcessGroupSeriesAndTopProcessGroupsFromTheRunningOwnersSavedTicks) {
    const CliChannel cliChannel(channel);
    // Ticks the owner saved an hour ago, recent enough to survive its startup retention.
    const std::int64_t from = (std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count() - 3600) * 1000;
    saveGroupTicks(directory / "sentinel.db", {
        {from, {{L"Cursor", 10, 9000, 900, 14, 14}, {L"WSL", 50, 5000, 500, 1, 1}}},
        {from + 1'000, {{L"Cursor", 30, 7000, 700, 14, 11}, {L"WSL", 30, 3000, 300, 1, 1}}}});
    const SharedCliDataDirectory shared(directory);
    ChildProcess owner(quote(executableDirectory() / "sentinel_test_cli.exe") + L" start", true);
    std::optional<MonitoringStatus> status;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < deadline) {
        try { status = MonitoringClient(channel).read(); if (status->snapshot) break; }
        catch (const ConnectionError&) {}
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_TRUE(status);
    ASSERT_TRUE(status->snapshot);

    // Asked for by executable alias, answered under canonical names.
    const auto [seriesCode, seriesPrinted] = runCliPrinting(L"query processGroupSeries --params " +
        jsonArgument({{"from", from}, {"to", from + 10'000}, {"bucket", 5'000}, {"groups", {"cursor.exe", "vmmemwsl"}}}),
        directory / "group-series.json");
    ASSERT_EQ(seriesCode, 0u) << seriesPrinted;
    const auto series = nlohmann::json::parse(seriesPrinted).at("result");
    EXPECT_EQ(series.at("monitoringState"), "Operating");
    ASSERT_EQ(series.at("groups").size(), 2u) << seriesPrinted;
    const auto& cursor = series.at("groups").at(0);
    EXPECT_EQ(cursor.at("name"), "Cursor");
    EXPECT_EQ(cursor.at("buckets").at(0).at("tickCount"), 2);
    EXPECT_EQ(cursor.at("buckets").at(0).at("expectedTickCount"), 5);
    EXPECT_EQ(cursor.at("buckets").at(0).at("cpuUsagePercent"), nlohmann::json({{"min", 10.0}, {"avg", 20.0}, {"max", 30.0}}));
    EXPECT_EQ(cursor.at("buckets").at(0).at("lowestCoverage"),
        nlohmann::json({{"measuredProcessCount", 11}, {"processCount", 14}}));
    EXPECT_EQ(cursor.at("buckets").at(1).at("tickCount"), 0);
    EXPECT_EQ(series.at("groups").at(1).at("name"), "WSL");
    EXPECT_EQ(series.at("groups").at(1).at("buckets").at(0).at("workingSetBytes").at("avg"), 4000.0);

    const auto ranked = [&](const char* metric) {
        const auto [code, printed] = runCliPrinting(L"query topProcessGroups --params " +
            jsonArgument({{"from", from}, {"to", from + 10'000}, {"metric", metric}, {"limit", 2}}),
            directory / "top.json");
        EXPECT_EQ(code, 0u) << printed;
        const auto json = nlohmann::json::parse(printed);
        std::vector<std::string> names;
        for (const auto& group : json.at("result").at("groups")) names.push_back(group.at("name"));
        return names;
    };
    EXPECT_EQ(ranked("Cpu"), (std::vector<std::string>{"WSL", "Cursor"}));
    EXPECT_EQ(ranked("Memory"), (std::vector<std::string>{"Cursor", "WSL"}));

    const auto [badCode, bad] = runCliPrinting(L"query topProcessGroups --params " +
        jsonArgument({{"from", from}, {"to", from + 10'000}, {"metric", "Disk"}, {"limit", 2}}), directory / "bad.json");
    EXPECT_EQ(badCode, 2u);
    EXPECT_EQ(nlohmann::json::parse(bad).at("error").at("kind"), "InvalidParams");

    ChildProcess interrupt(quote(executableDirectory() / "sentinel_test_owner.exe") + L" --interrupt " +
        std::to_wstring(owner.getId()));
    EXPECT_EQ(interrupt.wait(), 0u);
    EXPECT_EQ(owner.wait(), 0u);
}

TEST_F(MonitoringTest, AnomaliesPageOverTheFourMebibyteResponseLimitIsRefusedAsTooLarge) {
    // Twenty anomalies, each capturing a group with a 250,000-character name: about 5 MB as one page.
    std::vector<SavedAnomaly> anomalies;
    for (int index = 0; index < 20; ++index) {
        anomalies.push_back({index, EventType::HighCpu, EventState::Started, 95,
            {std::wstring(250'000, static_cast<wchar_t>(L'a' + index))}});
    }
    const auto database = directory / "sentinel.db";
    saveAnomalies(database, anomalies);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);

    const Response whole = client.request("anomalies", {{"from", 0}, {"to", 20'000}});
    ASSERT_TRUE(whole.error) << whole.raw.substr(0, 200);
    EXPECT_EQ(whole.error->kind, ErrorKind::TooLarge);
    EXPECT_LT(whole.raw.size(), 1024u);
    // A narrower range fits and is answered.
    const Response narrower = client.request("anomalies", {{"from", 0}, {"to", 10'000}});
    ASSERT_TRUE(narrower.result) << narrower.error->message;
    EXPECT_EQ(narrower.result->at("anomalies").size(), 10u);
    EXPECT_LT(narrower.raw.size(), 4u * 1024 * 1024);
}

TEST_F(MonitoringTest, ClientWaitsBeyondTheHistoryTimeLimitForTheOwnersAnswer) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    // A history answer may take up to its two-second limit plus encoding; the client must still receive it.
    MonitoringOwner owner([&] { return monitor.read(); }, channel,
        [](const std::string&, const nlohmann::json&) -> std::optional<MethodAnswer> {
            std::this_thread::sleep_for(2500ms);
            return nlohmann::json{{"answered", true}};
        });
    const Response response = MonitoringClient(channel).request("slow");
    ASSERT_TRUE(response.result) << response.raw;
    EXPECT_EQ(response.result->at("answered"), true);
}

TEST_F(MonitoringTest, AnomaliesQueryRefusesMalformedParamsWithInvalidParams) {
    const auto database = directory / "sentinel.db";
    saveAnomalies(database, {{1, EventType::HighCpu, EventState::Started, 95, {}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);
    const nlohmann::json range{{"from", 0}, {"to", 10'000}};
    const auto with = [&](const char* name, nlohmann::json value) {
        nlohmann::json params = range;
        params[name] = std::move(value);
        return params;
    };
    for (const nlohmann::json& params : {nlohmann::json::object(), nlohmann::json{{"from", 0}},
            nlohmann::json{{"to", 10'000}}, with("from", "yesterday"), with("to", 1.5),
            with("from", 20'000), with("types", "HighCpu"), with("types", {"HighCPU"}), with("types", {1}),
            with("groups", "cursor"), with("groups", {""}), with("groups", {7}), with("cursor", 5),
            with("cursor", "page-two"), with("cursor", "1.2.3"), with("pageSize", 10),
            with("to", 2'000'000'000'000'000), with("from", -2'000'000'000'000'000),
            with("from", 18'446'744'073'709'551'611ULL)}) {
        const Response response = client.request("anomalies", params);
        ASSERT_TRUE(response.error) << params.dump();
        EXPECT_EQ(response.error->kind, ErrorKind::InvalidParams) << params.dump();
        EXPECT_FALSE(response.error->message.empty());
    }
    // Optional filters may be sent as null or empty, meaning no filter.
    const Response unfiltered = client.request("anomalies", {{"from", 0}, {"to", 10'000}, {"types", nullptr},
        {"groups", nlohmann::json::array()}, {"cursor", nullptr}});
    ASSERT_TRUE(unfiltered.result) << unfiltered.raw;
    EXPECT_EQ(unfiltered.result->at("anomalies").size(), 1u);
    // An owner without history still refuses the method as unknown.
    MonitoringOwner plain([&] { return monitor.read(); }, channel + L"-plain");
    EXPECT_EQ(MonitoringClient(channel + L"-plain").request("anomalies", range).error->kind, ErrorKind::UnknownMethod);
}

TEST_F(MonitoringTest, SystemSeriesQueryReturnsCpuAndMemoryMinimumAverageAndMaximumPerBucketWithMonitoringState) {
    const auto database = directory / "sentinel.db";
    // Two 3-second buckets from 10 s; ticks outside [10 s, 16 s) belong to neither.
    saveSystemTicks(database, {{9'000, 99, 9999}, {10'000, 10, 100}, {11'000, 20, 300}, {12'000, 60, 200},
        {13'000, 30, 400}, {14'500, 50, 800}, {16'000, 99, 9999}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    monitor.poll();

    const Response response = MonitoringClient(channel).request("systemSeries",
        {{"from", 10'000}, {"to", 16'000}, {"bucket", 3'000}});
    ASSERT_FALSE(response.error) << response.raw;
    EXPECT_EQ(*response.result, nlohmann::json::parse(R"({
        "monitoringState": "Operating",
        "buckets": [
            {"startUtcMs": 10000, "endUtcMs": 13000, "tickCount": 3, "expectedTickCount": 3,
             "cpuUsagePercent": {"min": 10.0, "avg": 30.0, "max": 60.0},
             "memoryUsedBytes": {"min": 100, "avg": 200.0, "max": 300}},
            {"startUtcMs": 13000, "endUtcMs": 16000, "tickCount": 2, "expectedTickCount": 3,
             "cpuUsagePercent": {"min": 30.0, "avg": 40.0, "max": 50.0},
             "memoryUsedBytes": {"min": 400, "avg": 600.0, "max": 800}}],
        "detailDeleted": [], "beingSummarized": []})"));
}

TEST_F(MonitoringTest, SystemSeriesQueryReportsPartialAndEmptyBucketsWithoutInterpolating) {
    const auto database = directory / "sentinel.db";
    // A 2-second sampling interval: a full 10-second bucket holds five ticks.
    saveSystemTicks(database, {{0, 10, 100}, {2'000, 10, 100}, {4'000, 20, 200}, {6'000, 20, 200},
        {8'000, 40, 400},
        // Nothing in [10 s, 20 s); a tick without a system sample counts but adds no statistics.
        {21'000, 70, 700}, {23'000, std::nullopt, 0},
        {31'000, std::nullopt, 0}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 2s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));

    const Response response = MonitoringClient(channel).request("systemSeries",
        {{"from", 0}, {"to", 35'000}, {"bucket", 10'000}});
    ASSERT_FALSE(response.error) << response.raw;
    // The last bucket ends at `to`, so it expects only the ticks its five seconds could hold.
    EXPECT_EQ(response.result->at("buckets"), nlohmann::json::parse(R"([
        {"startUtcMs": 0, "endUtcMs": 10000, "tickCount": 5, "expectedTickCount": 5,
         "cpuUsagePercent": {"min": 10.0, "avg": 20.0, "max": 40.0},
         "memoryUsedBytes": {"min": 100, "avg": 200.0, "max": 400}},
        {"startUtcMs": 10000, "endUtcMs": 20000, "tickCount": 0, "expectedTickCount": 5,
         "cpuUsagePercent": null, "memoryUsedBytes": null},
        {"startUtcMs": 20000, "endUtcMs": 30000, "tickCount": 2, "expectedTickCount": 5,
         "cpuUsagePercent": {"min": 70.0, "avg": 70.0, "max": 70.0},
         "memoryUsedBytes": {"min": 700, "avg": 700.0, "max": 700}},
        {"startUtcMs": 30000, "endUtcMs": 35000, "tickCount": 1, "expectedTickCount": 2,
         "cpuUsagePercent": null, "memoryUsedBytes": null}])"));
}

TEST_F(MonitoringTest, SystemSeriesQueryRefusesMoreThan1000BucketsAndMalformedParamsWithInvalidParams) {
    const auto database = directory / "sentinel.db";
    saveSystemTicks(database, {{0, 10, 100}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);
    const auto series = [](std::int64_t from, std::int64_t to, nlohmann::json bucket) {
        return nlohmann::json{{"from", from}, {"to", to}, {"bucket", std::move(bucket)}};
    };

    // Exactly 1,000 buckets is answered, the last one shorter than the rest.
    const Response most = client.request("systemSeries", series(0, 999'500, 1'000));
    ASSERT_TRUE(most.result) << most.raw.substr(0, 200);
    EXPECT_EQ(most.result->at("buckets").size(), 1000u);
    EXPECT_EQ(most.result->at("buckets").back().at("endUtcMs"), 999'500);
    // A time far from now keeps its exact milliseconds.
    const Response distant = client.request("systemSeries", series(0, 900'000'000'000'000, 1'000'000'000'000));
    ASSERT_TRUE(distant.result) << distant.raw.substr(0, 200);
    EXPECT_EQ(distant.result->at("buckets").size(), 900u);
    EXPECT_EQ(distant.result->at("buckets").back().at("endUtcMs"), 900'000'000'000'000);
    // One millisecond more needs a 1,001st bucket.
    for (const nlohmann::json& params : {series(0, 1'000'001, 1'000), series(0, 86'400'000, 60'000),
            series(INT64_MIN, INT64_MAX, INT64_MAX)}) {
        const Response tooMany = client.request("systemSeries", params);
        ASSERT_TRUE(tooMany.error) << params.dump();
        EXPECT_EQ(tooMany.error->kind, ErrorKind::InvalidParams) << params.dump();
        EXPECT_FALSE(tooMany.error->message.empty());
    }

    nlohmann::json unknown = series(0, 10'000, 1'000);
    unknown["groups"] = {"cursor"};
    for (const nlohmann::json& params : {nlohmann::json::object(), nlohmann::json{{"from", 0}, {"to", 10'000}},
            series(0, 10'000, 0), series(0, 10'000, -1'000), series(0, 10'000, 1.5), series(0, 10'000, "1m"),
            series(10'000, 0, 1'000), nlohmann::json{{"from", "0"}, {"to", 10'000}, {"bucket", 1'000}}, unknown,
            // Beyond the times the owner can represent, rather than read as some other time.
            series(0, 2'000'000'000'000'000, 1'000'000'000'000),
            series(-2'000'000'000'000'000, 0, 1'000'000'000'000)}) {
        const Response response = client.request("systemSeries", params);
        ASSERT_TRUE(response.error) << params.dump();
        EXPECT_EQ(response.error->kind, ErrorKind::InvalidParams) << params.dump();
    }
    // An empty range has no buckets.
    const Response empty = client.request("systemSeries", series(5'000, 5'000, 1'000));
    ASSERT_TRUE(empty.result) << empty.raw;
    EXPECT_TRUE(empty.result->at("buckets").empty());
}

TEST_F(MonitoringTest, SystemSeriesQueryAnswersWhileRecoveringAndFailedAndIsUnavailableWhenUnreadable) {
    const auto database = directory / "sentinel.db";
    saveSystemTicks(database, {{0, 10, 100}, {1'000, 30, 300}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);
    const nlohmann::json range{{"from", 0}, {"to", 2'000}, {"bucket", 2'000}};
    const auto query = [&] {
        const Response response = client.request("systemSeries", range);
        EXPECT_TRUE(response.result) << response.raw;
        return response.result.value_or(nlohmann::json::object());
    };
    monitor.poll();
    EXPECT_EQ(query().at("monitoringState"), "Operating");

    hasWriteFailure = true; // Injected persistence failure: every save is refused.
    now += 1s;
    monitor.poll();
    ASSERT_EQ(monitor.read().health.state, MonitoringState::Recovering);
    EXPECT_EQ(query().at("monitoringState"), "Recovering");
    for (const auto delay : {1s, 2s, 4s}) {
        now += delay;
        monitor.poll();
    }
    ASSERT_EQ(monitor.read().health.state, MonitoringState::Failed);
    const nlohmann::json failed = query();
    EXPECT_EQ(failed.at("monitoringState"), "Failed");
    EXPECT_EQ(failed.at("buckets").at(0).at("tickCount"), 2);
    EXPECT_EQ(failed.at("buckets").at(0).at("cpuUsagePercent").at("avg"), 20.0);

    // A database that cannot be read is Unavailable, never a series of empty buckets.
    const HistoryQueries missing(directory / "missing.db", [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner missingOwner([&] { return monitor.read(); }, channel + L"-missing", historyMethods(missing));
    const Response unreadable = MonitoringClient(channel + L"-missing").request("systemSeries", range);
    ASSERT_TRUE(unreadable.error) << unreadable.raw;
    EXPECT_EQ(unreadable.error->kind, ErrorKind::Unavailable);
    EXPECT_EQ(unreadable.error->reason, ErrorReason::Unreadable);
}

TEST_F(MonitoringTest, ProcessGroupSeriesReturnsPerBucketStatisticsAndLowestCoverageForNamedGroupsUnderCanonicalNames) {
    const auto database = directory / "sentinel.db";
    // Two 3-second buckets from 10 s; ticks outside [10 s, 16 s) and unrequested groups are ignored.
    saveGroupTicks(database, {
        {9'000, {{L"Cursor", 99, 9999, 9999, 14, 14}}},
        {10'000, {{L"Cursor", 10, 100, 50, 14, 14}, {L"WSL", 5, 1000, 900, 1, 1}, {L"other.exe", 90, 1, 1, 1, 1}}},
        {11'000, {{L"Cursor", 20, 300, 70, 14, 11}, {L"other.exe", 90, 1, 1, 1, 1}}},
        {12'000, {{L"Cursor", 30, 200, 60, 12, 12}, {L"WSL", 15, 3000, 1100, 1, 1}}},
        {14'000, {{L"Cursor", 40, 400, 80, 10, 9}}},
        {16'000, {{L"Cursor", 99, 9999, 9999, 14, 1}, {L"WSL", 99, 9999, 9999, 1, 1}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    monitor.poll();

    // An executable alias and a name in another case both answer under the canonical name.
    const Response response = MonitoringClient(channel).request("processGroupSeries",
        {{"from", 10'000}, {"to", 16'000}, {"bucket", 3'000}, {"groups", {"CURSOR.EXE", "wsl"}}});
    ASSERT_FALSE(response.error) << response.raw;
    EXPECT_EQ(*response.result, nlohmann::json::parse(R"({
        "monitoringState": "Operating",
        "groups": [
            {"name": "Cursor", "buckets": [
                {"startUtcMs": 10000, "endUtcMs": 13000, "tickCount": 3, "expectedTickCount": 3,
                 "cpuUsagePercent": {"min": 10.0, "avg": 20.0, "max": 30.0},
                 "workingSetBytes": {"min": 100, "avg": 200.0, "max": 300},
                 "privateBytes": {"min": 50, "avg": 60.0, "max": 70},
                 "lowestCoverage": {"measuredProcessCount": 11, "processCount": 14}},
                {"startUtcMs": 13000, "endUtcMs": 16000, "tickCount": 1, "expectedTickCount": 3,
                 "cpuUsagePercent": {"min": 40.0, "avg": 40.0, "max": 40.0},
                 "workingSetBytes": {"min": 400, "avg": 400.0, "max": 400},
                 "privateBytes": {"min": 80, "avg": 80.0, "max": 80},
                 "lowestCoverage": {"measuredProcessCount": 9, "processCount": 10}}]},
            {"name": "WSL", "buckets": [
                {"startUtcMs": 10000, "endUtcMs": 13000, "tickCount": 2, "expectedTickCount": 3,
                 "cpuUsagePercent": {"min": 5.0, "avg": 10.0, "max": 15.0},
                 "workingSetBytes": {"min": 1000, "avg": 2000.0, "max": 3000},
                 "privateBytes": {"min": 900, "avg": 1000.0, "max": 1100},
                 "lowestCoverage": {"measuredProcessCount": 1, "processCount": 1}},
                {"startUtcMs": 13000, "endUtcMs": 16000, "tickCount": 0, "expectedTickCount": 3,
                 "cpuUsagePercent": null, "workingSetBytes": null, "privateBytes": null,
                 "lowestCoverage": null}]}],
        "detailDeleted": [], "beingSummarized": []})"));
}

TEST_F(MonitoringTest, ProcessGroupSeriesCountsPassesWithoutMeasuredMembersButLeavesThemOutOfCpu) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {
        {0, {{L"Cursor", 10, 100, 10, 3, 1}}},
        // Every member new: no CPU, but the pass ran and its memory was read.
        {1'000, {{L"Cursor", std::nullopt, 400, 40, 3, 0}}},
        {2'000, {{L"Cursor", 30, 100, 10, 3, 2}}},
        {3'000, {{L"Cursor", std::nullopt, 200, 20, 2, 0}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));

    const Response response = MonitoringClient(channel).request("processGroupSeries",
        {{"from", 0}, {"to", 4'000}, {"bucket", 3'000}, {"groups", {"Cursor"}}});
    ASSERT_FALSE(response.error) << response.raw;
    EXPECT_EQ(response.result->at("groups").at(0).at("buckets"), nlohmann::json::parse(R"([
        {"startUtcMs": 0, "endUtcMs": 3000, "tickCount": 3, "expectedTickCount": 3,
         "cpuUsagePercent": {"min": 10.0, "avg": 20.0, "max": 30.0},
         "workingSetBytes": {"min": 100, "avg": 200.0, "max": 400},
         "privateBytes": {"min": 10, "avg": 20.0, "max": 40},
         "lowestCoverage": {"measuredProcessCount": 0, "processCount": 3}},
        {"startUtcMs": 3000, "endUtcMs": 4000, "tickCount": 1, "expectedTickCount": 1,
         "cpuUsagePercent": null,
         "workingSetBytes": {"min": 200, "avg": 200.0, "max": 200},
         "privateBytes": {"min": 20, "avg": 20.0, "max": 20},
         "lowestCoverage": {"measuredProcessCount": 0, "processCount": 2}}])"));
}

TEST_F(MonitoringTest, ProcessGroupSeriesReportsCoverageUnknownForHistorySavedBeforeMeasuredMemberCounts) {
    const auto database = directory / "sentinel.db";
    // Rows saved before measured-member counts existed have none.
    saveGroupTicks(database, {
        {0, {{L"WSL", 10, 100, 10, 1, std::nullopt}}},
        {1'000, {{L"WSL", 20, 100, 10, 1, std::nullopt}}},
        // A bucket mixing old and new rows: the old row's coverage could be the lowest.
        {2'000, {{L"WSL", 30, 100, 10, 1, std::nullopt}}},
        {3'000, {{L"WSL", 40, 100, 10, 4, 1}}},
        {4'000, {{L"WSL", 50, 100, 10, 4, 3}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));

    const Response response = MonitoringClient(channel).request("processGroupSeries",
        {{"from", 0}, {"to", 6'000}, {"bucket", 2'000}, {"groups", {"vmmemWSL", "Never-Saved.exe"}}});
    ASSERT_FALSE(response.error) << response.raw;
    const auto& groups = response.result->at("groups");
    ASSERT_EQ(groups.size(), 2u) << response.raw;
    EXPECT_EQ(groups.at(0).at("name"), "WSL");
    const auto& buckets = groups.at(0).at("buckets");
    EXPECT_EQ(buckets.at(0).at("tickCount"), 2);
    EXPECT_TRUE(buckets.at(0).at("lowestCoverage").is_null()) << buckets.at(0);
    EXPECT_EQ(buckets.at(0).at("cpuUsagePercent").at("avg"), 15.0);
    EXPECT_EQ(buckets.at(1).at("tickCount"), 2);
    EXPECT_TRUE(buckets.at(1).at("lowestCoverage").is_null()) << buckets.at(1);
    EXPECT_EQ(buckets.at(2).at("lowestCoverage"), nlohmann::json({{"measuredProcessCount", 3}, {"processCount", 4}}));
    // A group the range never saved has empty buckets under the name grouping gives it.
    EXPECT_EQ(groups.at(1).at("name"), "never-saved.exe");
    for (const auto& bucket : groups.at(1).at("buckets")) {
        EXPECT_EQ(bucket.at("tickCount"), 0);
        EXPECT_TRUE(bucket.at("cpuUsagePercent").is_null());
        EXPECT_TRUE(bucket.at("lowestCoverage").is_null());
    }
}

TEST_F(MonitoringTest, ProcessGroupSeriesAnswersEachGroupOnceAndRefusesMalformedParamsWithInvalidParams) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {{0, {{L"Cursor", 10, 100, 10, 1, 1}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);
    const auto series = [](nlohmann::json groups, std::int64_t to = 10'000) {
        return nlohmann::json{{"from", 0}, {"to", to}, {"bucket", 1'000}, {"groups", std::move(groups)}};
    };

    // Names that mean one group answer it once.
    const Response repeated = client.request("processGroupSeries", series({"cursor.exe", "Cursor", "CURSOR"}));
    ASSERT_TRUE(repeated.result) << repeated.raw;
    ASSERT_EQ(repeated.result->at("groups").size(), 1u);
    EXPECT_EQ(repeated.result->at("groups").at(0).at("name"), "Cursor");

    nlohmann::json unknown = series({"Cursor"});
    unknown["metric"] = "Cpu";
    nlohmann::json withoutGroups = series({"Cursor"});
    withoutGroups.erase("groups");
    nlohmann::json withoutBucket = series({"Cursor"});
    withoutBucket.erase("bucket");
    for (const nlohmann::json& params : {withoutGroups, series(nlohmann::json::array()), series("Cursor"),
            series({""}), series({7}), withoutBucket, series({"Cursor"}, 1'000'001), unknown,
            nlohmann::json{{"from", 10'000}, {"to", 0}, {"bucket", 1'000}, {"groups", {"Cursor"}}}}) {
        const Response response = client.request("processGroupSeries", params);
        ASSERT_TRUE(response.error) << params.dump();
        EXPECT_EQ(response.error->kind, ErrorKind::InvalidParams) << params.dump();
        EXPECT_FALSE(response.error->message.empty());
    }

    // At most 20 names in one request.
    nlohmann::json twenty = nlohmann::json::array();
    for (int index = 0; index < 20; ++index) twenty.push_back("group" + std::to_string(index) + ".exe");
    const Response atLimit = client.request("processGroupSeries", series(twenty));
    ASSERT_TRUE(atLimit.result) << atLimit.raw;
    EXPECT_EQ(atLimit.result->at("groups").size(), 20u);
    twenty.push_back("cursor.exe");
    const Response overLimit = client.request("processGroupSeries", series(twenty));
    ASSERT_TRUE(overLimit.error);
    EXPECT_EQ(overLimit.error->kind, ErrorKind::InvalidParams);
}

TEST_F(MonitoringTest, ProcessGroupSeriesMatchesRowsSavedUnderAnyAliasOfTheGroupAndAnswersTheCanonicalName) {
    const auto database = directory / "sentinel.db";
    // One group saved under several of its executable aliases.
    saveGroupTicks(database, {
        {0, {{L"vmmemwsl", 10, 100, 10, 1, 1}}},
        {1'000, {{L"vmmem.exe", 20, 200, 20, 1, 1}}},
        {2'000, {{L"WSL", 30, 300, 30, 1, 1}}},
        {3'000, {{L"VmmemWSL.exe", 40, 400, 40, 2, 1}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);

    for (const char* requested : {"VMMEM", "vmmemwsl", "wsl"}) {
        const Response response = client.request("processGroupSeries",
            {{"from", 0}, {"to", 4'000}, {"bucket", 4'000}, {"groups", {requested}}});
        ASSERT_TRUE(response.result) << requested << ": " << response.raw;
        const auto& group = response.result->at("groups").at(0);
        EXPECT_EQ(group.at("name"), "WSL") << requested;
        EXPECT_EQ(group.at("buckets").at(0).at("tickCount"), 4) << requested;
        EXPECT_EQ(group.at("buckets").at(0).at("cpuUsagePercent"),
            nlohmann::json({{"min", 10.0}, {"avg", 25.0}, {"max", 40.0}})) << requested;
        EXPECT_EQ(group.at("buckets").at(0).at("lowestCoverage"),
            nlohmann::json({{"measuredProcessCount", 1}, {"processCount", 2}})) << requested;
    }
}

TEST_F(MonitoringTest, ProcessGroupSeriesGivesNoCoverageForTicksThatSavedTheGroupWithoutMembers) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {
        {0, {{L"Cursor", std::nullopt, 100, 10, 0, 0}}},
        {1'000, {{L"Cursor", 10, 100, 10, 4, 1}}},
        {2'000, {{L"Cursor", std::nullopt, 100, 10, 0, 0}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));

    const Response response = MonitoringClient(channel).request("processGroupSeries",
        {{"from", 0}, {"to", 4'000}, {"bucket", 2'000}, {"groups", {"Cursor"}}});
    ASSERT_TRUE(response.result) << response.raw;
    const auto& buckets = response.result->at("groups").at(0).at("buckets");
    // A member-less tick has no measured share, so it never stands in for the lowest.
    EXPECT_EQ(buckets.at(0).at("lowestCoverage"), nlohmann::json({{"measuredProcessCount", 1}, {"processCount", 4}}));
    EXPECT_EQ(buckets.at(1).at("tickCount"), 1);
    EXPECT_TRUE(buckets.at(1).at("lowestCoverage").is_null()) << buckets.at(1);
}

TEST_F(MonitoringTest, TopProcessGroupsRanksRowsSavedUnderAliasesAsOneCanonicalGroup) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {
        {0, {{L"vmmemwsl", 10, 900, 90, 1, 1}, {L"chrome.exe", 30, 500, 50, 4, 4}}},
        {1'000, {{L"WSL", 50, 900, 90, 1, 1}, {L"Chrome.EXE", 30, 500, 50, 4, 2}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));

    const Response response = MonitoringClient(channel).request("topProcessGroups",
        {{"from", 0}, {"to", 2'000}, {"metric", "Cpu"}, {"limit", 10}});
    ASSERT_TRUE(response.result) << response.raw;
    const auto& groups = response.result->at("groups");
    ASSERT_EQ(groups.size(), 2u) << response.raw;
    // WSL averages 30 over both ticks and chrome.exe 30: tied, so by name.
    EXPECT_EQ(groups.at(0).at("name"), "chrome.exe");
    EXPECT_EQ(groups.at(0).at("tickCount"), 2);
    EXPECT_EQ(groups.at(0).at("lowestCoverage"), nlohmann::json({{"measuredProcessCount", 2}, {"processCount", 4}}));
    EXPECT_EQ(groups.at(1).at("name"), "WSL");
    EXPECT_EQ(groups.at(1).at("tickCount"), 2);
    EXPECT_EQ(groups.at(1).at("cpuUsagePercent"), nlohmann::json({{"min", 10.0}, {"avg", 30.0}, {"max", 50.0}}));
}

TEST_F(MonitoringTest, TopProcessGroupsRanksGroupsByAverageCpuAndByAverageWorkingSetOverTheRange) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {
        {0, {{L"Cursor", 50, 100, 10, 2, 2}, {L"chrome.exe", 10, 900, 90, 8, 8},
            {L"WSL", std::nullopt, 500, 50, 2, 0}, {L"code.exe", std::nullopt, 50, 5, 1, 0}}},
        {1'000, {{L"Cursor", 30, 100, 10, 2, 2}, {L"chrome.exe", 20, 700, 70, 8, 6},
            {L"WSL", std::nullopt, 500, 50, 2, 0}}},
        {2'000, {{L"Cursor", 40, 100, 10, 2, 1}, {L"WSL", 5, 500, 50, 2, 1}}},
        // Outside the range: would otherwise put chrome.exe first by both measures.
        {10'000, {{L"chrome.exe", 99, 99'999, 99, 8, 8}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    monitor.poll();
    const MonitoringClient client(channel);
    const auto top = [&](const char* metric, int limit) {
        const Response response = client.request("topProcessGroups",
            {{"from", 0}, {"to", 10'000}, {"metric", metric}, {"limit", limit}});
        EXPECT_TRUE(response.result) << response.raw;
        return response.result.value_or(nlohmann::json::object());
    };
    const auto names = [](const nlohmann::json& result) {
        std::vector<std::string> list;
        for (const auto& group : result.at("groups")) list.push_back(group.at("name"));
        return list;
    };

    // Average CPU over the passes that measured a member: Cursor 40, chrome.exe 15, WSL 5; code.exe never had CPU.
    const nlohmann::json byCpu = top("Cpu", 10);
    EXPECT_EQ(byCpu.at("monitoringState"), "Operating");
    EXPECT_EQ(byCpu.at("expectedTickCount"), 10);
    EXPECT_EQ(names(byCpu), (std::vector<std::string>{"Cursor", "chrome.exe", "WSL", "code.exe"}));
    EXPECT_EQ(byCpu.at("groups").at(2), nlohmann::json::parse(R"({
        "name": "WSL", "tickCount": 3,
        "cpuUsagePercent": {"min": 5.0, "avg": 5.0, "max": 5.0},
        "workingSetBytes": {"min": 500, "avg": 500.0, "max": 500},
        "privateBytes": {"min": 50, "avg": 50.0, "max": 50},
        "lowestCoverage": {"measuredProcessCount": 0, "processCount": 2}})"));
    EXPECT_TRUE(byCpu.at("groups").at(3).at("cpuUsagePercent").is_null());
    // Average working set: chrome.exe 800, WSL 500, Cursor 100, code.exe 50; the limit keeps the first three.
    const nlohmann::json byMemory = top("Memory", 3);
    EXPECT_EQ(names(byMemory), (std::vector<std::string>{"chrome.exe", "WSL", "Cursor"}));
    EXPECT_EQ(byMemory.at("groups").at(0).at("lowestCoverage"),
        nlohmann::json({{"measuredProcessCount", 6}, {"processCount", 8}}));
    EXPECT_EQ(byMemory.at("groups").at(0).at("tickCount"), 2);
}

/** The `topProcessGroups` result for `[from, to)`; a failure and no groups when it is refused. */
[[nodiscard]] nlohmann::json rankGroups(const HistoryQueries& history, std::int64_t from, std::int64_t to,
    const char* metric, int limit = 10) {
    const auto answer = history.answer("topProcessGroups",
        {{"from", from}, {"to", to}, {"metric", metric}, {"limit", limit}});
    if (answer && std::holds_alternative<nlohmann::json>(*answer)) return std::get<nlohmann::json>(*answer);
    ADD_FAILURE() << "topProcessGroups refused " << metric;
    return {{"expectedTickCount", nullptr}, {"groups", nlohmann::json::array()}};
}

[[nodiscard]] std::vector<std::string> rankedNames(const nlohmann::json& ranking) {
    std::vector<std::string> names;
    for (const auto& group : ranking.at("groups")) names.push_back(group.at("name"));
    return names;
}

TEST_F(MonitoringTest, TopProcessGroupsRanksSteadyUseAboveABriefBurstByCpuTimeAndBelowItByCpu) {
    const auto database = directory / "sentinel.db";
    // Over ten ticks: burst.exe saved on two at 90 %, steady.exe on all ten at 30 %.
    std::vector<SavedGroupTick> ticks;
    for (int index = 0; index < 10; ++index) {
        ticks.push_back({index * 1'000, {{L"steady.exe", 30, 100, 10, 1, 1}}});
        if (index < 2) ticks.back().groups.push_back({L"burst.exe", 90, 100, 10, 1, 1});
    }
    // Outside the range: would otherwise put burst.exe first by CPU time.
    ticks.push_back({10'000, {{L"burst.exe", 99, 100, 10, 1, 1}}});
    ticks.push_back({11'000, {{L"burst.exe", 99, 100, 10, 1, 1}}});
    saveGroupTicks(database, ticks);
    const HistoryQueries history(database, [] { return MonitoringState::Operating; }, 1s);

    const nlohmann::json byCpu = rankGroups(history, 0, 10'000, "Cpu");
    EXPECT_EQ(rankedNames(byCpu), (std::vector<std::string>{"burst.exe", "steady.exe"}));
    const nlohmann::json byCpuTime = rankGroups(history, 0, 10'000, "CpuTime");
    EXPECT_EQ(byCpuTime.at("expectedTickCount"), 10);
    ASSERT_EQ(rankedNames(byCpuTime), (std::vector<std::string>{"steady.exe", "burst.exe"}));
    // 10 ticks at 30 % and 2 at 90 %, each over the 10 ticks expected. The other statistics are the ones `Cpu` gives.
    EXPECT_EQ(byCpuTime.at("groups").at(0), nlohmann::json::parse(R"({
        "name": "steady.exe", "tickCount": 10, "cpuPercentOfRange": 30.0,
        "cpuUsagePercent": {"min": 30.0, "avg": 30.0, "max": 30.0},
        "workingSetBytes": {"min": 100, "avg": 100.0, "max": 100},
        "privateBytes": {"min": 10, "avg": 10.0, "max": 10},
        "lowestCoverage": {"measuredProcessCount": 1, "processCount": 1}})"));
    EXPECT_EQ(byCpuTime.at("groups").at(1).at("cpuPercentOfRange"), 18.0);
}

TEST_F(MonitoringTest, TopProcessGroupsByCpuTimeRanksButGivesNoPercentOfARangeShorterThanOneSamplingInterval) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {{0, {{L"idle.exe", 1, 100, 10, 1, 1}, {L"never.exe", std::nullopt, 100, 10, 1, 0},
        {L"busy.exe", 50, 100, 10, 1, 1}}}});
    const HistoryQueries history(database, [] { return MonitoringState::Operating; }, 1s);

    const nlohmann::json ranking = rankGroups(history, 0, 999, "CpuTime");
    EXPECT_EQ(ranking.at("expectedTickCount"), 0);
    ASSERT_EQ(rankedNames(ranking), (std::vector<std::string>{"busy.exe", "idle.exe", "never.exe"}));
    for (const auto& group : ranking.at("groups")) EXPECT_TRUE(group.at("cpuPercentOfRange").is_null()) << group;
}

TEST_F(MonitoringTest, TopProcessGroupsByCpuTimeAddsNothingForUnmeasuredTicksAndRanksNeverMeasuredGroupsLast) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {
        {0, {{L"partly.exe", 20, 100, 10, 2, 1}, {L"zero.exe", 0, 100, 10, 1, 1},
            {L"never.exe", std::nullopt, 900, 90, 1, 0}, {L"also-never.exe", std::nullopt, 900, 90, 1, 0}}},
        {1'000, {{L"partly.exe", std::nullopt, 100, 10, 2, 0}, {L"never.exe", std::nullopt, 900, 90, 1, 0}}},
        {2'000, {{L"partly.exe", 5, 100, 10, 2, 2}}}});
    const HistoryQueries history(database, [] { return MonitoringState::Operating; }, 1s);

    const nlohmann::json ranking = rankGroups(history, 0, 5'000, "CpuTime");
    ASSERT_EQ(rankedNames(ranking),
        (std::vector<std::string>{"partly.exe", "zero.exe", "also-never.exe", "never.exe"}));
    // 20 % and 5 % over 5 expected ticks; the tick that measured no member still counts as a tick.
    EXPECT_EQ(ranking.at("groups").at(0).at("cpuPercentOfRange"), 5.0);
    EXPECT_EQ(ranking.at("groups").at(0).at("tickCount"), 3);
    // A measured 0 % is a number, above the groups no tick ever measured.
    EXPECT_EQ(ranking.at("groups").at(1).at("cpuPercentOfRange"), 0.0);
    EXPECT_TRUE(ranking.at("groups").at(2).at("cpuPercentOfRange").is_null());
    EXPECT_TRUE(ranking.at("groups").at(3).at("cpuPercentOfRange").is_null());
}

TEST_F(MonitoringTest, TopProcessGroupsByCpuTimeCountsAliasesTowardTheirGroupAndCutsTiesByNameIgnoringCase) {
    const auto database = directory / "sentinel.db";
    // WSL sums 60 over two aliases, neither of which would lead alone. Cursor and beta.exe tie at 40.
    saveGroupTicks(database, {
        {0, {{L"vmmemwsl", 30, 100, 10, 1, 1}, {L"Cursor", 40, 100, 10, 1, 1}, {L"beta.exe", 10, 100, 10, 1, 1}}},
        {1'000, {{L"WSL", 30, 100, 10, 1, 1}, {L"beta.exe", 30, 100, 10, 1, 1}}}});
    const HistoryQueries history(database, [] { return MonitoringState::Operating; }, 1s);

    const nlohmann::json ranking = rankGroups(history, 0, 4'000, "CpuTime");
    ASSERT_EQ(rankedNames(ranking), (std::vector<std::string>{"WSL", "beta.exe", "Cursor"}));
    EXPECT_EQ(ranking.at("groups").at(0).at("cpuPercentOfRange"), 15.0);
    EXPECT_EQ(ranking.at("groups").at(0).at("tickCount"), 2);
    EXPECT_EQ(ranking.at("groups").at(1).at("cpuPercentOfRange"), 10.0);
    EXPECT_EQ(ranking.at("groups").at(2).at("cpuPercentOfRange"), 10.0);
    EXPECT_EQ(rankedNames(rankGroups(history, 0, 4'000, "CpuTime", 2)), (std::vector<std::string>{"WSL", "beta.exe"}));
}

TEST_F(MonitoringTest, TopProcessGroupsByCpuTimeAddsBothRowsOfAGroupSavedUnderTwoAliasesOnOneTick) {
    const auto database = directory / "sentinel.db";
    // WSL's two rows sum 50, above busy.exe's 40; neither row would lead alone.
    saveGroupTicks(database, {{0, {{L"vmmemwsl", 30, 100, 10, 1, 1}, {L"WSL", 20, 100, 10, 1, 1},
        {L"busy.exe", 40, 100, 10, 1, 1}}}});
    const HistoryQueries history(database, [] { return MonitoringState::Operating; }, 1s);

    const nlohmann::json ranking = rankGroups(history, 0, 2'000, "CpuTime");
    ASSERT_EQ(rankedNames(ranking), (std::vector<std::string>{"WSL", "busy.exe"}));
    EXPECT_EQ(ranking.at("groups").at(0).at("cpuPercentOfRange"), 25.0);
}

TEST_F(MonitoringTest, TopProcessGroupsByCpuTimeDoesNotClampThePercentOfARangeHoldingMoreTicksThanExpected) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {{0, {{L"busy.exe", 90, 100, 10, 1, 1}}}, {1'000, {{L"busy.exe", 90, 100, 10, 1, 1}}}});
    const HistoryQueries history(database, [] { return MonitoringState::Operating; }, 1s);

    const nlohmann::json ranking = rankGroups(history, 0, 1'001, "CpuTime");
    EXPECT_EQ(ranking.at("expectedTickCount"), 1);
    ASSERT_EQ(rankedNames(ranking), (std::vector<std::string>{"busy.exe"}));
    EXPECT_EQ(ranking.at("groups").at(0).at("cpuPercentOfRange"), 180.0);
}

TEST_F(MonitoringTest, TopProcessGroupsGivesThePercentOfTheRangeOnlyByCpuTime) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {{0, {{L"Cursor", 10, 100, 10, 1, 1}, {L"never.exe", std::nullopt, 100, 10, 1, 0}}}});
    const HistoryQueries history(database, [] { return MonitoringState::Operating; }, 1s);

    for (const auto& [metric, isGiven] : {std::pair{"Cpu", false}, std::pair{"Memory", false}, std::pair{"CpuTime", true}}) {
        const nlohmann::json ranking = rankGroups(history, 0, 1'000, metric);
        ASSERT_EQ(ranking.at("groups").size(), 2u) << metric;
        for (const auto& group : ranking.at("groups")) {
            EXPECT_EQ(group.contains("cpuPercentOfRange"), isGiven) << metric << ": " << group;
        }
    }
}

TEST_F(MonitoringTest, TopProcessGroupsByCpuTimeReadsTheRangeOnceAndGivesUpAtItsTimeLimit) {
    const auto database = directory / "sentinel.db";
    std::vector<SavedGroupTick> ticks;
    for (int index = 0; index < 500; ++index) {
        SavedGroupTick tick{index * 1'000, {}};
        for (int group = 0; group < 40; ++group) {
            tick.groups.push_back({L"app" + std::to_wstring(group) + L".exe", 1, 100, 10, 1, 1});
        }
        ticks.push_back(std::move(tick));
    }
    saveGroupTicks(database, ticks);
    // SQLite has the query check its clock at a steady rate of work, so the checks measure how much was read.
    std::int64_t checks = 0;
    std::chrono::milliseconds step{0};
    detail::HistoryInputs historyInputs;
    historyInputs.steadyNow = [&] { return std::chrono::steady_clock::time_point{step * checks++}; };
    const HistoryQueries history(database, [] { return MonitoringState::Operating; }, 1s, std::move(historyInputs));
    const nlohmann::json ranking{{"from", 0}, {"to", 500'000}, {"metric", "CpuTime"}, {"limit", 10}};

    const auto series = history.answer("processGroupSeries",
        {{"from", 0}, {"to", 500'000}, {"bucket", 500'000}, {"groups", {"app1.exe"}}});
    ASSERT_TRUE(series && std::holds_alternative<nlohmann::json>(*series));
    const std::int64_t oneRead = std::exchange(checks, 0);
    EXPECT_GT(oneRead, 50);
    const auto ranked = history.answer("topProcessGroups", ranking);
    ASSERT_TRUE(ranked && std::holds_alternative<nlohmann::json>(*ranked));
    const std::int64_t rankingRead = std::exchange(checks, 0);
    EXPECT_LT(rankingRead, oneRead * 5 / 4);

    // Now each check takes 25 ms, so the read runs past the limit.
    step = 25ms;
    const auto past = history.answer("topProcessGroups", ranking);
    ASSERT_TRUE(past && std::holds_alternative<ProtocolError>(*past));
    EXPECT_EQ(std::get<ProtocolError>(*past).kind, ErrorKind::Unavailable);
    EXPECT_EQ(std::get<ProtocolError>(*past).reason, ErrorReason::Timeout);
    // It gave up at the limit rather than reading the range to its end first.
    EXPECT_LT(checks, rankingRead);
    EXPECT_LT(step * checks, 2'500ms);
}

TEST_F(MonitoringTest, TopProcessGroupsRefusesMalformedParamsWithInvalidParamsAndRanksNothingInAnEmptyRange) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {{0, {{L"Cursor", 10, 100, 10, 1, 1}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);
    const nlohmann::json valid{{"from", 0}, {"to", 10'000}, {"metric", "Cpu"}, {"limit", 5}};
    const auto with = [&](const char* name, nlohmann::json value) {
        nlohmann::json params = valid;
        params[name] = std::move(value);
        return params;
    };
    const auto without = [&](const char* name) {
        nlohmann::json params = valid;
        params.erase(name);
        return params;
    };

    // The most a ranking returns is 100 groups.
    ASSERT_TRUE(client.request("topProcessGroups", with("limit", 100)).result);
    for (const nlohmann::json& params : {without("metric"), without("limit"), without("from"), with("metric", "cpu"),
            with("metric", "WorkingSet"), with("metric", 0), with("limit", 0), with("limit", 101), with("limit", 1.5),
            with("limit", "5"), with("groups", {"Cursor"}), with("from", 20'000)}) {
        const Response response = client.request("topProcessGroups", params);
        ASSERT_TRUE(response.error) << params.dump();
        EXPECT_EQ(response.error->kind, ErrorKind::InvalidParams) << params.dump();
        EXPECT_FALSE(response.error->message.empty());
    }
    const Response empty = client.request("topProcessGroups", with("from", 10'000));
    ASSERT_TRUE(empty.result) << empty.raw;
    EXPECT_TRUE(empty.result->at("groups").empty());
    EXPECT_EQ(empty.result->at("expectedTickCount"), 0);
}

TEST_F(MonitoringTest, ProcessGroupSeriesAnswersSeveralGroupsFromOneRequestInTheOrderRequested) {
    const auto database = directory / "sentinel.db";
    // Four 1-second buckets: none of the groups is in every one, and the second holds only an unrequested group.
    saveGroupTicks(database, {
        {0, {{L"vmmemwsl", 10, 100, 10, 1, 1}, {L"Chrome.EXE", 1, 700, 70, 4, 3}, {L"other.exe", 90, 1, 1, 1, 1}}},
        {1'000, {{L"other.exe", 90, 1, 1, 1, 1}}},
        {2'000, {{L"chrome.exe", 3, 900, 90, 2, 2}, {L"Cursor", 20, 300, 30, 2, 2}, {L"WSL", 30, 300, 30, 1, 1}}},
        {3'000, {{L"cursor.exe", 40, 500, 50, 1, 1}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));

    const Response response = MonitoringClient(channel).request("processGroupSeries", {{"from", 0}, {"to", 4'000},
        {"bucket", 1'000}, {"groups", {"VMMEM.EXE", "never-saved.exe", "cursor.exe", "CHROME.exe", "wsl"}}});
    ASSERT_TRUE(response.result) << response.raw;
    const auto& groups = response.result->at("groups");
    // `wsl` means the group `VMMEM.EXE` already asked for.
    ASSERT_EQ(groups.size(), 4u) << response.raw;
    const auto expectGroup = [&](std::size_t index, const char* name, const nlohmann::json& tickCounts,
        const nlohmann::json& averageWorkingSets) {
        const auto& group = groups.at(index);
        EXPECT_EQ(group.at("name"), name);
        nlohmann::json actualCounts = nlohmann::json::array();
        nlohmann::json actualAverages = nlohmann::json::array();
        for (const auto& bucket : group.at("buckets")) {
            EXPECT_EQ(bucket.at("startUtcMs"), actualCounts.size() * 1'000) << name;
            const auto& workingSet = bucket.at("workingSetBytes");
            actualCounts.push_back(bucket.at("tickCount"));
            actualAverages.push_back(workingSet.is_null() ? nlohmann::json(nullptr) : workingSet.at("avg"));
        }
        EXPECT_EQ(actualCounts, tickCounts) << name;
        EXPECT_EQ(actualAverages, averageWorkingSets) << name;
    };
    expectGroup(0, "WSL", {1, 0, 1, 0}, {100.0, nullptr, 300.0, nullptr});
    expectGroup(1, "never-saved.exe", {0, 0, 0, 0}, {nullptr, nullptr, nullptr, nullptr});
    expectGroup(2, "Cursor", {0, 0, 1, 1}, {nullptr, nullptr, 300.0, 500.0});
    expectGroup(3, "chrome.exe", {1, 0, 1, 0}, {700.0, nullptr, 900.0, nullptr});
    EXPECT_EQ(groups.at(3).at("buckets").at(0).at("lowestCoverage"),
        nlohmann::json({{"measuredProcessCount", 3}, {"processCount", 4}}));
}

TEST_F(MonitoringTest, ProcessGroupSeriesListsUnsavedGroupsAndTheSavedGroupNamesWhenARequestedGroupWasNotSaved) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {
        {0, {{L"chrome.exe", 10, 100, 10, 1, 1}, {L"WSL", 10, 100, 10, 1, 1}}},
        {1'000, {{L"chrome.exe", 10, 100, 10, 1, 1}, {L"Cursor", 10, 100, 10, 1, 1}}},
        // Outside the range, so not saved in it.
        {5'000, {{L"chrom.exe", 10, 100, 10, 1, 1}, {L"late.exe", 10, 100, 10, 1, 1}}}});

    const nlohmann::json mixed = readProcessGroupSeries(database, 5'000, {"Chrom.exe", "CHROME.exe"});
    EXPECT_EQ(mixed.at("unsavedGroups"), nlohmann::json::array({"chrom.exe"}));
    // chrome.exe was saved on the most ticks; Cursor and WSL tie, so by name.
    EXPECT_EQ(mixed.at("savedGroupNames"), nlohmann::json({"chrome.exe", "Cursor", "WSL"}));
    EXPECT_EQ(mixed.at("savedGroupCount"), 3);
    // The unsaved group still has its empty buckets, in its place.
    EXPECT_EQ(mixed.at("groups"), nlohmann::json::parse(R"([
        {"name": "chrom.exe", "buckets": [
            {"startUtcMs": 0, "endUtcMs": 5000, "tickCount": 0, "expectedTickCount": 5, "cpuUsagePercent": null,
             "workingSetBytes": null, "privateBytes": null, "lowestCoverage": null}]},
        {"name": "chrome.exe", "buckets": [
            {"startUtcMs": 0, "endUtcMs": 5000, "tickCount": 2, "expectedTickCount": 5,
             "cpuUsagePercent": {"min": 10.0, "avg": 10.0, "max": 10.0},
             "workingSetBytes": {"min": 100, "avg": 100.0, "max": 100},
             "privateBytes": {"min": 10, "avg": 10.0, "max": 10},
             "lowestCoverage": {"measuredProcessCount": 1, "processCount": 1}}]}])"));

    // Every requested group was saved, one of them requested by an alias: none of the three fields.
    const nlohmann::json allSaved = readProcessGroupSeries(database, 5'000, {"chrome.exe", "cursor.exe"});
    for (const char* field : {"unsavedGroups", "savedGroupNames", "savedGroupCount"}) EXPECT_FALSE(allSaved.contains(field));
    EXPECT_TRUE(allSaved.contains("monitoringState"));
    EXPECT_EQ(allSaved.at("groups").size(), 2u);
}

TEST_F(MonitoringTest, ProcessGroupSeriesJudgesUnsavedGroupsByGroupNotSpellingAndCountsEachTickOfAGroupOnce) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {
        // Three aliases of WSL on one tick are one tick of WSL, fewer than chrome.exe's two.
        {0, {{L"vmmem", 10, 100, 10, 1, 1}, {L"chrome.exe", 10, 100, 10, 1, 1}, {L"vmmemWSL.exe", 10, 100, 10, 1, 1},
            {L"WSL", 10, 100, 10, 1, 1}}},
        // Saved, though no member was measured.
        {1'000, {{L"Chrome.EXE", 10, 100, 10, 1, 1}, {L"idle.exe", std::nullopt, 100, 10, 1, 0},
            {L"Cursor", 10, 100, 10, 1, 1}}}});

    // Aliases, letter case, and a group no pass measured are all saved.
    const nlohmann::json allSaved = readProcessGroupSeries(database, 2'000, {"CURSOR.exe", "vmmemwsl", "IDLE.exe"});
    for (const char* field : {"unsavedGroups", "savedGroupNames", "savedGroupCount"}) {
        EXPECT_FALSE(allSaved.contains(field)) << field << " in " << allSaved;
    }

    // Unsaved groups come once each, in request order, even in two spellings `groups` answers separately.
    const nlohmann::json unsaved = readProcessGroupSeries(database, 2'000,
        {"zoom.exe", "\xC3\xA9" "diteur.exe", "wsl", "\xC3\x89" "diteur.exe", "ZOOM.exe", "absent.exe"});
    EXPECT_EQ(unsaved.at("unsavedGroups"), nlohmann::json({"zoom.exe", "\xC3\xA9" "diteur.exe", "absent.exe"}));
    EXPECT_EQ(unsaved.at("groups").size(), 5u);
    EXPECT_EQ(unsaved.at("savedGroupNames"), nlohmann::json({"chrome.exe", "Cursor", "idle.exe", "WSL"}));
    EXPECT_EQ(unsaved.at("savedGroupCount"), 4);
}

TEST_F(MonitoringTest, ProcessGroupSeriesListsNoSavedGroupsWhenTheRangeSavedNone) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {{0, {}}, {9'000, {{L"Cursor", 10, 100, 10, 1, 1}}}});
    // A database from before process groups were saved.
    const auto legacy = directory / "legacy.db";
    { sentinel::storage::SQLiteStore created(legacy); }
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(legacy.c_str(), &db), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(db, "DROP TABLE tick_process_groups", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);
    for (const auto& path : {database, legacy}) {
        const HistoryQueries history(path, [] { return MonitoringState::Operating; }, 1s);
        const auto answer = history.answer("processGroupSeries",
            {{"from", 0}, {"to", 5'000}, {"bucket", 5'000}, {"groups", {"WSL", "cursor.exe"}}});
        ASSERT_TRUE(answer);
        ASSERT_TRUE(std::holds_alternative<nlohmann::json>(*answer)) << path;
        const auto& result = std::get<nlohmann::json>(*answer);
        EXPECT_EQ(result.at("unsavedGroups"), nlohmann::json({"WSL", "Cursor"})) << path;
        EXPECT_EQ(result.at("savedGroupNames"), nlohmann::json::array()) << path;
        EXPECT_EQ(result.at("savedGroupCount"), 0) << path;
        ASSERT_EQ(result.at("groups").size(), 2u) << path;
        EXPECT_EQ(result.at("groups").at(1).at("buckets").at(0).at("tickCount"), 0) << path;
    }
}

TEST_F(MonitoringTest, ProcessGroupSeriesListsThe100GroupsSavedOnTheMostTicksAndCountsThemAll) {
    const auto database = directory / "sentinel.db";
    // app1000.exe to app1119.exe, saved in reverse name order on one tick; the last two by name are on more.
    const auto name = [](int index) { return "app" + std::to_string(1'000 + index) + ".exe"; };
    SavedGroupTick everyGroup{0, {}};
    for (int index = 119; index >= 0; --index) {
        everyGroup.groups.push_back({sentinel::text::fromUtf8(name(index)), 1, 100, 10, 1, 1});
    }
    saveGroupTicks(database, {everyGroup,
        {1'000, {{L"app1118.exe", 1, 100, 10, 1, 1}, {L"app1119.exe", 1, 100, 10, 1, 1}}},
        {2'000, {{L"APP1119.exe", 1, 100, 10, 1, 1}}}});
    const HistoryQueries history(database, [] { return MonitoringState::Operating; }, 1s);

    const auto answer = history.answer("processGroupSeries",
        {{"from", 0}, {"to", 3'000}, {"bucket", 3'000}, {"groups", {"missing.exe"}}});
    ASSERT_TRUE(answer);
    ASSERT_TRUE(std::holds_alternative<nlohmann::json>(*answer));
    const auto& result = std::get<nlohmann::json>(*answer);
    std::vector<std::string> expected{"app1119.exe", "app1118.exe"};
    for (int index = 0; index < 98; ++index) expected.push_back(name(index));
    EXPECT_EQ(result.at("savedGroupNames").get<std::vector<std::string>>(), expected);
    EXPECT_EQ(result.at("savedGroupCount"), 120);
}

TEST_F(MonitoringTest, ProcessGroupSeriesReadsTheRangeOnceWhetherOrNotAGroupWasSaved) {
    const auto database = directory / "sentinel.db";
    std::vector<SavedGroupTick> ticks;
    for (int index = 0; index < 300; ++index) {
        SavedGroupTick tick{index * 1'000, {}};
        for (int group = 0; group < 20; ++group) {
            tick.groups.push_back({L"app" + std::to_wstring(group) + L".exe", 1, 100, 10, 1, 1});
        }
        ticks.push_back(std::move(tick));
    }
    saveGroupTicks(database, ticks);
    // SQLite has the query check its clock at a steady rate of work, so the checks measure how much was read.
    std::int64_t checks = 0;
    detail::HistoryInputs historyInputs;
    historyInputs.steadyNow = [&] { ++checks; return std::chrono::steady_clock::time_point{}; };
    const HistoryQueries history(database, [] { return MonitoringState::Operating; }, 1s, std::move(historyInputs));
    const auto countChecks = [&](const char* method, nlohmann::json params) {
        params.update({{"from", 0}, {"to", 300'000}});
        checks = 0;
        const auto answer = history.answer(method, params);
        EXPECT_TRUE(answer && std::holds_alternative<nlohmann::json>(*answer)) << method;
        return checks;
    };
    // The ranking reads the same rows of the range, once.
    const std::int64_t oneRead = countChecks("topProcessGroups", {{"metric", "Cpu"}, {"limit", 1}});
    EXPECT_GT(oneRead, 50);
    const std::int64_t allSaved = countChecks("processGroupSeries", {{"bucket", 300'000}, {"groups", {"app1.exe"}}});
    EXPECT_LT(allSaved, oneRead * 5 / 4);
    EXPECT_EQ(countChecks("processGroupSeries",
        {{"bucket", 300'000}, {"groups", {"app1.exe", "missing.exe", "absent.exe"}}}), allSaved);
}

TEST_F(MonitoringTest, ProcessGroupQueriesTreatNamesThatDifferOnlyInCaseBeyondAsciiAsOneGroup) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {
        // Saved out of time order, as after the clock is set back.
        {1'000, {{L"\u00e9diteur.exe", 10, 100, 30, 1, 1}}},
        {0, {{L"\u00c9diteur.exe", 30, 300, 10, 1, 1}}},
        // An accent is never ignored: another group.
        {2'000, {{L"editeur.exe", 5, 50, 50, 1, 1}}},
        {3'000, {{L"\u00c9diteur.exe", 20, 200, 30, 1, 1}}},
        {4'000, {{L"\u00c9diteur.exe", 20, 200, 40, 1, 1}, {L"\u00e9diteur.exe", 20, 200, 40, 1, 1}}},
        {5'000, {{L"\u00e9diteur.exe", 20, 200, 50, 1, 1}, {L"\u00c9diteur.exe", 20, 200, 20, 1, 1}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);

    // Each requested spelling is answered, with every row of the group.
    const Response series = client.request("processGroupSeries", {{"from", 0}, {"to", 3'000}, {"bucket", 3'000},
        {"groups", {"\xC3\xA9" "diteur.exe", "\xC3\x89" "diteur.exe", "EDITEUR.exe"}}});
    ASSERT_TRUE(series.result) << series.raw;
    const auto& groups = series.result->at("groups");
    ASSERT_EQ(groups.size(), 3u) << series.raw;
    EXPECT_EQ(groups.at(0).at("name"), "\xC3\xA9" "diteur.exe");
    EXPECT_EQ(groups.at(1).at("name"), "\xC3\x89" "diteur.exe");
    EXPECT_EQ(groups.at(2).at("name"), "editeur.exe");
    EXPECT_EQ(groups.at(0).at("buckets").at(0).at("tickCount"), 2);
    EXPECT_EQ(groups.at(1).at("buckets"), groups.at(0).at("buckets"));
    EXPECT_EQ(groups.at(2).at("buckets").at(0).at("tickCount"), 1);

    const Response top = client.request("topProcessGroups",
        {{"from", 0}, {"to", 3'000}, {"metric", "Cpu"}, {"limit", 10}});
    ASSERT_TRUE(top.result) << top.raw;
    ASSERT_EQ(top.result->at("groups").size(), 2u) << top.raw;
    EXPECT_EQ(top.result->at("groups").at(0).at("tickCount"), 2);
    EXPECT_EQ(top.result->at("groups").at(0).at("cpuUsagePercent").at("avg"), 20.0);
    EXPECT_EQ(top.result->at("groups").at(1).at("name"), "editeur.exe");

    // A ranked group is spelled as in its row with the most private bytes, the earliest when several have it.
    const std::string upper = "\xC3\x89" "diteur.exe";
    const std::string lower = "\xC3\xA9" "diteur.exe";
    for (const char* metric : {"Cpu", "Memory"}) {
        std::vector<std::string> names;
        for (int to = 1'000; to <= 6'000; to += 1'000) {
            const Response ranked = client.request("topProcessGroups",
                {{"from", 0}, {"to", to}, {"metric", metric}, {"limit", 1}});
            ASSERT_TRUE(ranked.result) << ranked.raw;
            names.push_back(ranked.result->at("groups").at(0).at("name"));
        }
        EXPECT_EQ(names, (std::vector<std::string>{upper, lower, lower, lower, upper, lower})) << metric;
    }
}

TEST_F(MonitoringTest, ProcessGroupQueriesTakeLowestCoverageFromTheSmallestMeasuredShareOfMembers) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {
        // 9 of 12 is a smaller share than 1 of 1 or 5 of 6, though more members were measured.
        {0, {{L"Cursor", 10, 100, 10, 1, 1}, {L"WSL", 10, 100, 10, 2, 1}, {L"old.exe", 10, 100, 10, 2, 1},
            {L"gone.exe", std::nullopt, 100, 10, 0, 0}}},
        {1'000, {{L"Cursor", 10, 100, 10, 12, 9}, {L"WSL", std::nullopt, 100, 10, 0, 0},
            // Saved before measured-member counts: its coverage could be lower still.
            {L"old.exe", 10, 100, 10, 2, std::nullopt}}},
        {2'000, {{L"Cursor", 10, 100, 10, 6, 5}, {L"WSL", 10, 100, 10, 3, 2}, {L"old.exe", 10, 100, 10, 2, 2}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);
    const std::map<std::string, nlohmann::json> expected{
        {"Cursor", {{"measuredProcessCount", 9}, {"processCount", 12}}},
        // The tick that saved WSL without members is never its lowest.
        {"WSL", {{"measuredProcessCount", 1}, {"processCount", 2}}},
        {"old.exe", nullptr}, {"gone.exe", nullptr}};

    const Response series = client.request("processGroupSeries", {{"from", 0}, {"to", 3'000}, {"bucket", 3'000},
        {"groups", {"Cursor", "WSL", "old.exe", "gone.exe"}}});
    ASSERT_TRUE(series.result) << series.raw;
    ASSERT_EQ(series.result->at("groups").size(), expected.size()) << series.raw;
    for (const auto& group : series.result->at("groups")) {
        EXPECT_EQ(group.at("buckets").at(0).at("lowestCoverage"), expected.at(group.at("name"))) << group;
    }
    const Response top = client.request("topProcessGroups",
        {{"from", 0}, {"to", 3'000}, {"metric", "Cpu"}, {"limit", 10}});
    ASSERT_TRUE(top.result) << top.raw;
    ASSERT_EQ(top.result->at("groups").size(), expected.size()) << top.raw;
    for (const auto& group : top.result->at("groups")) {
        EXPECT_EQ(group.at("lowestCoverage"), expected.at(group.at("name"))) << group;
    }
}

TEST_F(MonitoringTest, TopProcessGroupsBreaksTiesByNameIgnoringCaseAndRanksNeverMeasuredGroupsLastByCpu) {
    const auto database = directory / "sentinel.db";
    // beta.exe and Cursor average exactly the same CPU, over different numbers of ticks: sums of 0.5
    // are exact, so only their names can order them.
    std::vector<SavedGroupTick> ticks;
    for (int index = 0; index < 10; ++index) {
        ticks.push_back({index * 1'000, {{L"Cursor", 0.5, 100, 10, 1, 1}}});
        if (index < 6) ticks.back().groups.push_back({L"beta.exe", 0.5, 100, 10, 1, 1});
    }
    ticks.front().groups.push_back({L"zeta.exe", 0.0, 900, 90, 1, 1});
    ticks.front().groups.push_back({L"WSL", std::nullopt, 999, 90, 1, 0});
    ticks.front().groups.push_back({L"alpha.exe", std::nullopt, 100, 10, 1, 0});
    saveGroupTicks(database, ticks);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const auto rank = [&](const char* metric, int limit) {
        const Response response = MonitoringClient(channel).request("topProcessGroups",
            {{"from", 0}, {"to", 10'000}, {"metric", metric}, {"limit", limit}});
        EXPECT_TRUE(response.result) << response.raw;
        std::vector<std::string> names;
        if (response.result) {
            for (const auto& group : response.result->at("groups")) names.push_back(group.at("name"));
        }
        return names;
    };

    // A measured 0% still ranks above a group no pass ever measured.
    EXPECT_EQ(rank("Cpu", 10), (std::vector<std::string>{"beta.exe", "Cursor", "zeta.exe", "alpha.exe", "WSL"}));
    EXPECT_EQ(rank("Memory", 10), (std::vector<std::string>{"WSL", "zeta.exe", "alpha.exe", "beta.exe", "Cursor"}));
    // A limit cuts a tie by name too.
    EXPECT_EQ(rank("Cpu", 1), (std::vector<std::string>{"beta.exe"}));
}

TEST_F(MonitoringTest, ProcessGroupQueriesPastTheirTimeLimitGiveUpAndAreUnavailableWithTimeout) {
    const auto database = directory / "sentinel.db";
    std::vector<SavedGroupTick> ticks;
    for (int index = 0; index < 500; ++index) {
        SavedGroupTick tick{index * 1'000, {}};
        for (int group = 0; group < 40; ++group) {
            tick.groups.push_back({L"app" + std::to_wstring(group) + L".exe", 1, 100, 10, 1, 1});
        }
        ticks.push_back(std::move(tick));
    }
    saveGroupTicks(database, ticks);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    // The query clock advances only as the query checks it, so reading many rows takes longer than the limit.
    std::atomic<std::int64_t> readings{0};
    detail::HistoryInputs historyInputs;
    historyInputs.steadyNow = [&] { return std::chrono::steady_clock::time_point{25ms * readings++}; };
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s, std::move(historyInputs));
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    for (const auto& [method, extra] : {
            std::pair{"processGroupSeries", nlohmann::json{{"bucket", 500'000}, {"groups", {"app1.exe", "app2.exe"}}}},
            std::pair{"processGroupSeries", nlohmann::json{{"bucket", 500'000}, {"groups", {"missing.exe"}}}},
            std::pair{"topProcessGroups", nlohmann::json{{"metric", "Cpu"}, {"limit", 10}}}}) {
        nlohmann::json params{{"from", 0}, {"to", 5'000}};
        params.update(extra);
        readings = 0;
        const Response within = MonitoringClient(channel).request(method, params);
        EXPECT_TRUE(within.result) << method << ": " << within.raw;

        params["to"] = 500'000;
        readings = 0;
        const Response past = MonitoringClient(channel).request(method, params);
        ASSERT_TRUE(past.error) << method;
        EXPECT_EQ(past.error->kind, ErrorKind::Unavailable) << method;
        EXPECT_EQ(past.error->reason, ErrorReason::Timeout) << method;
        // It gave up at the limit rather than reading the range to its end first.
        EXPECT_LT(25ms * readings.load(), 2'500ms) << method;
    }
}

TEST_F(MonitoringTest, ProcessGroupQueriesAnswerWhileFailedAndAreUnavailableWhenUnreadable) {
    const auto database = directory / "sentinel.db";
    saveGroupTicks(database, {{0, {{L"Cursor", 10, 100, 10, 1, 1}}}, {1'000, {{L"Cursor", 30, 300, 30, 1, 1}}}});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const nlohmann::json series{{"from", 0}, {"to", 2'000}, {"bucket", 2'000}, {"groups", {"Cursor"}}};
    const nlohmann::json top{{"from", 0}, {"to", 2'000}, {"metric", "Memory"}, {"limit", 1}};
    monitor.poll();
    hasWriteFailure = true; // Injected persistence failure: every save is refused.
    for (const auto delay : {1s, 1s, 2s, 4s}) {
        now += delay;
        monitor.poll();
    }
    ASSERT_EQ(monitor.read().health.state, MonitoringState::Failed);

    const Response failedSeries = MonitoringClient(channel).request("processGroupSeries", series);
    ASSERT_TRUE(failedSeries.result) << failedSeries.raw;
    EXPECT_EQ(failedSeries.result->at("monitoringState"), "Failed");
    EXPECT_EQ(failedSeries.result->at("groups").at(0).at("buckets").at(0).at("cpuUsagePercent").at("avg"), 20.0);
    const Response failedTop = MonitoringClient(channel).request("topProcessGroups", top);
    ASSERT_TRUE(failedTop.result) << failedTop.raw;
    EXPECT_EQ(failedTop.result->at("monitoringState"), "Failed");
    EXPECT_EQ(failedTop.result->at("groups").at(0).at("name"), "Cursor");

    // A database that cannot be read is Unavailable, never empty buckets or an empty ranking.
    const HistoryQueries missing(directory / "missing.db", [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner missingOwner([&] { return monitor.read(); }, channel + L"-missing", historyMethods(missing));
    for (const auto& [method, params] : {std::pair{"processGroupSeries", series}, std::pair{"topProcessGroups", top}}) {
        const Response unreadable = MonitoringClient(channel + L"-missing").request(method, params);
        ASSERT_TRUE(unreadable.error) << method << ": " << unreadable.raw;
        EXPECT_EQ(unreadable.error->kind, ErrorKind::Unavailable) << method;
        EXPECT_EQ(unreadable.error->reason, ErrorReason::Unreadable) << method;
    }
}

/** The production engine with collection controlled and every save refused while `refuseSaves` holds. */
struct ProductionEngineWithFailingSaves final : detail::MonitoringEngine {
    std::unique_ptr<detail::MonitoringEngine> production;
    const detail::SamplingPass& pass;
    const bool& refuseSaves;
    ProductionEngineWithFailingSaves(std::unique_ptr<detail::MonitoringEngine> engine,
        const detail::SamplingPass& input, const bool& refuse)
        : production(std::move(engine)), pass(input), refuseSaves(refuse) {}
    /** Runs while a sampling pass collects, before the pass is returned. */
    std::function<void()> whileCollecting;
    detail::SamplingPass collect() override {
        if (whileCollecting) whileCollecting();
        return pass;
    }
    sentinel::storage::WriteResult save(const detail::PendingTick& tick) override {
        if (refuseSaves) return {sentinel::storage::CommitOutcome::Uncommitted, "disk unavailable"};
        return production->save(tick);
    }
    void applyRetention(std::chrono::system_clock::time_point time) override { production->applyRetention(time); }
    [[nodiscard]] bool maintainHistory(std::chrono::system_clock::time_point time, const std::function<bool()>& shouldStop) override {
        return production->maintainHistory(time, shouldStop);
    }
    void recordOwnerStart(std::chrono::system_clock::time_point time) override { production->recordOwnerStart(time); }
    void recordCleanStop(std::chrono::system_clock::time_point time) override { production->recordCleanStop(time); }
};

TEST_F(MonitoringTest, GapsQueryReturnsOneRecoveryGapCoveringTheIntervalWithoutSavedTicks) {
    const auto database = directory / "sentinel.db";
    const sentinel::MonitoringConfig config;
    auto runtime = inputs();
    runtime.createEngine = [&] {
        return std::make_unique<ProductionEngineWithFailingSaves>(detail::createWindowsEngine(config, database), pass,
            hasWriteFailure);
    };
    Monitor monitor(config, directory / "diagnostics.log", std::move(runtime));
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const auto pollAt = [&](std::chrono::seconds second) {
        now = std::chrono::steady_clock::time_point{second};
        monitor.poll();
    };
    pollAt(0s);
    pollAt(1s);
    hasWriteFailure = true; // Injected persistence failure: the pass at 2s is not saved yet.
    pollAt(2s);
    ASSERT_EQ(monitor.read().health.state, MonitoringState::Recovering);
    pollAt(3s); // The first recovery attempt still cannot save.
    ASSERT_EQ(monitor.read().health.state, MonitoringState::Recovering);
    hasWriteFailure = false;
    pollAt(5s); // The second attempt saves the pass from 2s, then a new pass.
    ASSERT_EQ(monitor.read().health.state, MonitoringState::Operating);
    pollAt(6s);

    const MonitoringClient client(channel);
    const Response series = client.request("systemSeries", {{"from", 0}, {"to", 7'000}, {"bucket", 1'000}});
    ASSERT_TRUE(series.result) << series.raw;
    std::vector<std::int64_t> ticks;
    for (const auto& bucket : series.result->at("buckets")) ticks.push_back(bucket.at("tickCount").get<std::int64_t>());
    ASSERT_EQ(ticks, (std::vector<std::int64_t>{1, 1, 1, 0, 0, 1, 1}));

    // No tick was saved after the one at 2s until 5s, and the gap says why.
    const Response gaps = client.request("gaps", {{"from", 0}, {"to", 7'000}});
    ASSERT_TRUE(gaps.result) << gaps.raw;
    EXPECT_EQ(*gaps.result, nlohmann::json::parse(R"({
        "monitoringState": "Operating",
        "recordedSince": 0,
        "gaps": [{"startUtcMs": 2000, "endUtcMs": 5000, "cause": "Recovery"}],
        "nextCursor": null})"));
}

/** Gap tracking begun at 0, then each gap saved with the tick that ended it. */
void saveGaps(const std::filesystem::path& database, const std::vector<sentinel::storage::MonitoringGap>& gaps) {
    sentinel::storage::SQLiteStore store(database);
    store.recordOwnerStart(std::chrono::system_clock::time_point{});
    for (const sentinel::storage::MonitoringGap& gap : gaps) store.writeTick(gap.end, std::nullopt, std::nullopt, {}, gap);
}

[[nodiscard]] sentinel::storage::MonitoringGap gapBetween(std::int64_t startMs, std::int64_t endMs,
    sentinel::storage::GapCause cause = sentinel::storage::GapCause::Recovery) {
    return {std::chrono::system_clock::time_point{std::chrono::milliseconds(startMs)},
        std::chrono::system_clock::time_point{std::chrono::milliseconds(endMs)}, cause};
}

TEST_F(MonitoringTest, GapsQueryReturnsGapsOverlappingTheRangeAndRefusesMalformedParams) {
    const auto database = directory / "sentinel.db";
    using sentinel::storage::GapCause;
    saveGaps(database, {gapBetween(1'000, 3'000), gapBetween(5'000, 8'000, GapCause::OwnerStopped),
        gapBetween(10'000, 12'000, GapCause::OwnerInterrupted)});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    monitor.poll();
    const MonitoringClient client(channel);
    const auto starts = [&](std::int64_t from, std::int64_t to) {
        const Response response = client.request("gaps", {{"from", from}, {"to", to}});
        EXPECT_TRUE(response.result) << response.raw;
        std::vector<std::int64_t> found;
        if (!response.result) return found;
        for (const auto& gap : response.result->at("gaps")) found.push_back(gap.at("startUtcMs").get<std::int64_t>());
        return found;
    };
    using Starts = std::vector<std::int64_t>;
    // A gap is listed when any part of it lies in the half-open range, even one starting before it.
    EXPECT_EQ(starts(2'000, 6'000), (Starts{1'000, 5'000}));
    EXPECT_EQ(starts(0, 20'000), (Starts{1'000, 5'000, 10'000}));
    EXPECT_EQ(starts(11'000, 11'001), Starts{10'000});
    EXPECT_EQ(starts(3'000, 5'000), Starts{});
    EXPECT_EQ(starts(8'000, 10'000), Starts{});
    EXPECT_EQ(starts(6'000, 6'000), Starts{});

    const Response stopped = client.request("gaps", {{"from", 4'000}, {"to", 9'000}});
    ASSERT_TRUE(stopped.result) << stopped.raw;
    EXPECT_EQ(stopped.result->at("gaps"), nlohmann::json::parse(
        R"([{"startUtcMs": 5000, "endUtcMs": 8000, "cause": "OwnerStopped"}])"));

    for (const nlohmann::json& params : {nlohmann::json{{"from", 0}}, nlohmann::json{{"to", 10}},
            nlohmann::json{{"from", 10}, {"to", 0}}, nlohmann::json{{"from", "0"}, {"to", 10}},
            nlohmann::json{{"from", 0}, {"to", 10}, {"cause", "Recovery"}},
            nlohmann::json{{"from", 0}, {"to", 10}, {"cursor", 5}},
            nlohmann::json{{"from", 0}, {"to", 10}, {"cursor", "not-a-cursor"}},
            nlohmann::json{{"from", 0}, {"to", 9'223'372'036'854'775'807LL}}}) {
        const Response refused = client.request("gaps", params);
        ASSERT_TRUE(refused.error) << params.dump() << ": " << refused.raw;
        EXPECT_EQ(refused.error->kind, ErrorKind::InvalidParams) << params.dump();
    }
}

TEST_F(MonitoringTest, GapsQueryPagesOf200ReturnEveryGapInTheRangeExactlyOnce) {
    std::vector<sentinel::storage::MonitoringGap> gaps;
    for (std::int64_t index = 0; index < 205; ++index) gaps.push_back(gapBetween(index * 10 + 1, index * 10 + 9));
    const auto database = directory / "sentinel.db";
    saveGaps(database, gaps);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);

    std::vector<std::int64_t> starts;
    std::vector<std::size_t> pageSizes;
    nlohmann::json cursor = nullptr;
    do {
        const Response page = client.request("gaps", {{"from", 0}, {"to", 1'000'000}, {"cursor", cursor}});
        ASSERT_TRUE(page.result) << page.raw;
        EXPECT_EQ(page.result->at("recordedSince"), 0);
        pageSizes.push_back(page.result->at("gaps").size());
        for (const auto& gap : page.result->at("gaps")) starts.push_back(gap.at("startUtcMs").get<std::int64_t>());
        cursor = page.result->at("nextCursor");
        ASSERT_LE(pageSizes.size(), 3u);
    } while (!cursor.is_null());

    EXPECT_EQ(pageSizes, (std::vector<std::size_t>{200, 5}));
    ASSERT_EQ(starts.size(), 205u);
    for (std::size_t index = 0; index < starts.size(); ++index) {
        EXPECT_EQ(starts[index], static_cast<std::int64_t>(index) * 10 + 1);
    }
}

TEST_F(MonitoringTest, GapsQueryPagesOfTheRequestedLimitReturnEveryGapExactlyOnce) {
    // 110 gaps, the first starting before the range, so the range overlaps 101 of them: starts 1 to 1,001.
    std::vector<sentinel::storage::MonitoringGap> gaps;
    for (std::int64_t index = 0; index < 110; ++index) gaps.push_back(gapBetween(index * 10 + 1, index * 10 + 9));
    const auto database = directory / "sentinel.db";
    saveGaps(database, gaps);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);
    const nlohmann::json range{{"from", 5}, {"to", 1'002}};
    const auto starts = [](const Paged& paged) {
        std::vector<std::int64_t> found;
        for (const auto& gap : paged.items) found.push_back(gap.at("startUtcMs").get<std::int64_t>());
        return found;
    };
    std::vector<std::int64_t> expected;
    for (std::int64_t index = 0; index <= 100; ++index) expected.push_back(index * 10 + 1);

    const Paged ones = readAllPages(client, "gaps", range, {1});
    EXPECT_EQ(ones.pageSizes, std::vector<std::size_t>(101, 1));
    EXPECT_EQ(starts(ones), expected);

    const Paged fifties = readAllPages(client, "gaps", range, {50});
    EXPECT_EQ(fifties.pageSizes, (std::vector<std::size_t>{50, 50, 1}));
    EXPECT_EQ(starts(fifties), expected);

    const Paged unlimited = readAllPages(client, "gaps", range, {std::nullopt});
    EXPECT_EQ(unlimited.pageSizes, std::vector<std::size_t>{101});
    EXPECT_EQ(starts(unlimited), expected);

    // A limit may change from page to page and still every gap comes once.
    const Paged changing = readAllPages(client, "gaps", range, {50, 1, std::nullopt});
    EXPECT_EQ(changing.pageSizes, (std::vector<std::size_t>{50, 1, 50}));
    EXPECT_EQ(starts(changing), expected);
}

TEST_F(MonitoringTest, GapsQueryPagesSplittingGapsThatShareAStartTimeReturnEveryGapExactlyOnce) {
    // Seven gaps, three sharing each start time, told apart by their end times.
    std::vector<sentinel::storage::MonitoringGap> gaps;
    std::vector<std::int64_t> expected;
    for (std::int64_t index = 0; index < 7; ++index) {
        const std::int64_t end = 10'000 + index * 10;
        gaps.push_back(gapBetween(1'000 + index / 3 * 1'000, end));
        expected.push_back(end);
    }
    const auto database = directory / "sentinel.db";
    saveGaps(database, gaps);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);
    const auto ends = [](const Paged& paged) {
        std::vector<std::int64_t> found;
        for (const auto& gap : paged.items) found.push_back(gap.at("endUtcMs").get<std::int64_t>());
        return found;
    };

    // Pages of two end inside each run of three gaps that share a start.
    const Paged twos = readAllPages(client, "gaps", {{"from", 0}, {"to", 20'000}}, {2});
    EXPECT_EQ(twos.pageSizes, (std::vector<std::size_t>{2, 2, 2, 1}));
    EXPECT_EQ(ends(twos), expected);
}

TEST_F(MonitoringTest, PagedHistoryQueriesRefuseALimitOutsideOneTo200WithInvalidParams) {
    const auto database = directory / "sentinel.db";
    saveAnomalies(database, {{1, EventType::HighCpu, EventState::Started, 95, {}}});
    saveGaps(database, {gapBetween(1'000, 3'000)});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    const MonitoringClient client(channel);
    for (const std::string method : {"anomalies", "gaps"}) {
        for (const nlohmann::json& limit : {nlohmann::json(0), nlohmann::json(201), nlohmann::json(-1),
                nlohmann::json(1.5), nlohmann::json(5.0), nlohmann::json("5"), nlohmann::json::array({5}),
                nlohmann::json(true), nlohmann::json(18'446'744'073'709'551'615ULL)}) {
            const Response refused = client.request(method, {{"from", 0}, {"to", 10'000}, {"limit", limit}});
            ASSERT_TRUE(refused.error) << method << " " << limit.dump() << ": " << refused.raw;
            EXPECT_EQ(refused.error->kind, ErrorKind::InvalidParams) << method << " " << limit.dump();
            EXPECT_EQ(refused.error->message, "limit must be a whole number from 1 to 200") << method;
        }
        // The bounds themselves, and null for no limit, are accepted.
        for (const nlohmann::json& limit : {nlohmann::json(1), nlohmann::json(200), nlohmann::json(nullptr)}) {
            const Response accepted = client.request(method, {{"from", 0}, {"to", 10'000}, {"limit", limit}});
            ASSERT_TRUE(accepted.result) << method << " " << limit.dump() << ": " << accepted.raw;
            EXPECT_EQ(accepted.result->at(method).size(), 1u) << method << " " << limit.dump();
        }
    }
}

TEST_F(MonitoringTest, GapsQueryAnswersWhileFailedAndIsUnavailableWhenUnreadable) {
    const auto database = directory / "sentinel.db";
    saveGaps(database, {gapBetween(1'000, 3'000)});
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    monitor.poll();
    hasWriteFailure = true; // Injected persistence failure: every save is refused.
    for (const auto delay : {1s, 1s, 2s, 4s}) {
        now += delay;
        monitor.poll();
    }
    ASSERT_EQ(monitor.read().health.state, MonitoringState::Failed);
    const Response failed = MonitoringClient(channel).request("gaps", {{"from", 0}, {"to", 10'000}});
    ASSERT_TRUE(failed.result) << failed.raw;
    EXPECT_EQ(failed.result->at("monitoringState"), "Failed");
    EXPECT_EQ(failed.result->at("gaps").size(), 1u);

    // A database that cannot be read is Unavailable, never an empty list of gaps.
    const HistoryQueries missing(directory / "missing.db", [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner missingOwner([&] { return monitor.read(); }, channel + L"-missing", historyMethods(missing));
    const Response unreadable = MonitoringClient(channel + L"-missing").request("gaps", {{"from", 0}, {"to", 10'000}});
    ASSERT_TRUE(unreadable.error) << unreadable.raw;
    EXPECT_EQ(unreadable.error->kind, ErrorKind::Unavailable);
    EXPECT_EQ(unreadable.error->reason, ErrorReason::Unreadable);
}

TEST_F(MonitoringTest, GapsQueryIsUnavailableWhenAStoredGapCauseIsUnknown) {
    const auto database = directory / "sentinel.db";
    saveGaps(database, {gapBetween(1'000, 3'000)});
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &db), SQLITE_OK);
    // A cause this version does not know, as a later version or a damaged file could store.
    ASSERT_EQ(sqlite3_exec(db, "INSERT INTO monitoring_gaps(start_utc_ms,end_utc_ms,cause) VALUES(5000,6000,7);",
        nullptr, nullptr, nullptr), SQLITE_OK) << sqlite3_errmsg(db);
    sqlite3_close(db);
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));

    // Never reported as some known cause: the answer is Unavailable, not a guess.
    const Response unknown = MonitoringClient(channel).request("gaps", {{"from", 0}, {"to", 10'000}});
    ASSERT_TRUE(unknown.error) << unknown.raw;
    EXPECT_EQ(unknown.error->kind, ErrorKind::Unavailable);
    EXPECT_EQ(unknown.error->reason, ErrorReason::Unreadable);
}

TEST_F(MonitoringTest, CleanStopThatCannotOpenTheDatabaseIsReportedAndTheNextOwnerSeesAnInterruptedGap) {
    const auto database = directory / "sentinel.db";
    const sentinel::MonitoringConfig config;
    const auto ownerInputs = [&] {
        auto runtime = inputs();
        runtime.createEngine = [&]() -> std::unique_ptr<detail::MonitoringEngine> {
            if (hasOpenFailure) throw std::runtime_error("open database failed");
            return std::make_unique<ProductionEngineWithFailingSaves>(detail::createWindowsEngine(config, database),
                pass, hasWriteFailure);
        };
        return runtime;
    };
    {
        Monitor first(config, directory / "diagnostics.log", ownerInputs());
        now = std::chrono::steady_clock::time_point{0s};
        first.poll();
        now = std::chrono::steady_clock::time_point{1s};
        first.poll();
        hasWriteFailure = true; // Injected persistence failure: the owner closes its engine and recovers.
        now = std::chrono::steady_clock::time_point{2s};
        first.poll();
        ASSERT_EQ(first.read().health.state, MonitoringState::Recovering);
        hasWriteFailure = false;
        hasOpenFailure = true; // Injected open failure: the stop cannot reach the database.
        std::stop_source stop;
        stop.request_stop();
        first.run(stop.get_token());
        const auto failure = first.read().health.lastFailure;
        ASSERT_TRUE(failure);
        EXPECT_EQ(failure->operation, "record stop");
        EXPECT_EQ(failure->message, "open database failed");
        hasOpenFailure = false;
    }
    Monitor second(config, directory / "diagnostics.log", ownerInputs());
    now = std::chrono::steady_clock::time_point{10s};
    second.poll();
    ASSERT_EQ(second.read().health.state, MonitoringState::Operating);
    const HistoryQueries history(database, [&] { return second.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return second.read(); }, channel, historyMethods(history));

    // The stop was never recorded, so the downtime cannot be called a clean stop.
    const Response gaps = MonitoringClient(channel).request("gaps", {{"from", 0}, {"to", 30'000}});
    ASSERT_TRUE(gaps.result) << gaps.raw;
    EXPECT_EQ(gaps.result->at("gaps"), nlohmann::json::parse(
        R"([{"startUtcMs": 1000, "endUtcMs": 10000, "cause": "OwnerInterrupted"}])"));
}

TEST_F(MonitoringTest, DowntimeAfterAnOwnerThatSavedNoTickStartsWhereTheEarlierGapEnded) {
    const auto database = directory / "sentinel.db";
    const sentinel::MonitoringConfig config;
    const auto ownerInputs = [&] {
        auto runtime = inputs();
        runtime.createEngine = [&] {
            return std::make_unique<ProductionEngineWithFailingSaves>(detail::createWindowsEngine(config, database),
                pass, hasWriteFailure);
        };
        return runtime;
    };
    const auto stopCleanly = [](Monitor& monitor) {
        std::stop_source stop;
        stop.request_stop();
        monitor.run(stop.get_token());
    };
    {
        Monitor first(config, directory / "diagnostics.log", ownerInputs());
        now = std::chrono::steady_clock::time_point{0s};
        first.poll();
        now = std::chrono::steady_clock::time_point{1s};
        first.poll();
        ASSERT_EQ(first.read().health.state, MonitoringState::Operating);
        stopCleanly(first);
    }
    {
        Monitor second(config, directory / "diagnostics.log", ownerInputs());
        hasWriteFailure = true; // Injected persistence failure: this owner never saves a tick.
        now = std::chrono::steady_clock::time_point{10s};
        second.poll();
        ASSERT_EQ(second.read().health.state, MonitoringState::Recovering);
        stopCleanly(second);
        hasWriteFailure = false;
    }
    Monitor third(config, directory / "diagnostics.log", ownerInputs());
    now = std::chrono::steady_clock::time_point{20s};
    third.poll();
    ASSERT_EQ(third.read().health.state, MonitoringState::Operating);
    const HistoryQueries history(database, [&] { return third.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return third.read(); }, channel, historyMethods(history));

    // Together the gaps cover the last tick to the third start once, without overlapping.
    const Response gaps = MonitoringClient(channel).request("gaps", {{"from", 0}, {"to", 30'000}});
    ASSERT_TRUE(gaps.result) << gaps.raw;
    EXPECT_EQ(gaps.result->at("gaps"), nlohmann::json::parse(R"([
        {"startUtcMs": 1000, "endUtcMs": 10000, "cause": "OwnerStopped"},
        {"startUtcMs": 10000, "endUtcMs": 20000, "cause": "OwnerStopped"}])"));
}

TEST_F(MonitoringTest, OwnerDowntimeIsAStoppedGapAfterACleanStopAndAnInterruptedGapOtherwise) {
    const auto database = directory / "sentinel.db";
    const sentinel::MonitoringConfig config;
    const auto ownerInputs = [&] {
        auto runtime = inputs();
        runtime.createEngine = [&] {
            return std::make_unique<ProductionEngineWithFailingSaves>(detail::createWindowsEngine(config, database),
                pass, hasWriteFailure);
        };
        return runtime;
    };
    const auto pollAt = [&](Monitor& monitor, std::chrono::seconds second) {
        now = std::chrono::steady_clock::time_point{second};
        monitor.poll();
        ASSERT_EQ(monitor.read().health.state, MonitoringState::Operating);
    };
    {
        Monitor first(config, directory / "diagnostics.log", ownerInputs());
        pollAt(first, 0s);
        pollAt(first, 1s);
        // A cooperative stop, as Ctrl+C or closing the console requests.
        std::jthread worker([&](std::stop_token stop) { first.run(stop); });
        worker.request_stop();
    }
    {
        // Ends without a cooperative stop, as a crash, power loss, or Windows shutdown would.
        Monitor second(config, directory / "diagnostics.log", ownerInputs());
        pollAt(second, 10s);
        pollAt(second, 11s);
    }
    Monitor third(config, directory / "diagnostics.log", ownerInputs());
    pollAt(third, 20s);
    const HistoryQueries history(database, [&] { return third.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return third.read(); }, channel, historyMethods(history));

    const Response gaps = MonitoringClient(channel).request("gaps", {{"from", 0}, {"to", 30'000}});
    ASSERT_TRUE(gaps.result) << gaps.raw;
    EXPECT_EQ(*gaps.result, nlohmann::json::parse(R"({
        "monitoringState": "Operating",
        "recordedSince": 0,
        "gaps": [{"startUtcMs": 1000, "endUtcMs": 10000, "cause": "OwnerStopped"},
                 {"startUtcMs": 11000, "endUtcMs": 20000, "cause": "OwnerInterrupted"}],
        "nextCursor": null})"));
}

TEST_F(MonitoringTest, GapsOfADatabaseCreatedBeforeGapTrackingAreRecordedSinceTheUpgradeWithNoneBefore) {
    const auto database = directory / "sentinel.db";
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open16(database.c_str(), &db), SQLITE_OK);
    // History saved by an owner from before gap tracking, ending at 3s and resumed long after.
    ASSERT_EQ(sqlite3_exec(db,
        "CREATE TABLE ticks (id INTEGER PRIMARY KEY AUTOINCREMENT, utc_ms INTEGER NOT NULL,"
        "system_utc_ms INTEGER, cpu_percent REAL, memory_used_bytes INTEGER,"
        "memory_available_bytes INTEGER, process_utc_ms INTEGER, replay_identity TEXT);"
        "CREATE TABLE anomalies (id INTEGER PRIMARY KEY AUTOINCREMENT, tick_id INTEGER NOT NULL,"
        "event_type INTEGER NOT NULL, state INTEGER NOT NULL, value REAL NOT NULL,"
        "occurred_utc_ms INTEGER NOT NULL, observed_utc_ms INTEGER NOT NULL);"
        "CREATE TABLE metadata(key TEXT PRIMARY KEY, value TEXT NOT NULL) WITHOUT ROWID;"
        "INSERT INTO metadata VALUES('store_id','before-gaps');"
        "INSERT INTO ticks(utc_ms) VALUES(1000),(2000),(3000);",
        nullptr, nullptr, nullptr), SQLITE_OK) << sqlite3_errmsg(db);
    sqlite3_close(db);
    const sentinel::MonitoringConfig config;
    auto runtime = inputs();
    runtime.createEngine = [&] {
        return std::make_unique<ProductionEngineWithFailingSaves>(detail::createWindowsEngine(config, database), pass,
            hasWriteFailure);
    };
    Monitor monitor(config, directory / "diagnostics.log", std::move(runtime));
    const HistoryQueries history(database, [&] { return monitor.read().health.state; }, 1s);
    MonitoringOwner owner([&] { return monitor.read(); }, channel, historyMethods(history));
    now = std::chrono::steady_clock::time_point{100s}; // The upgraded owner starts.
    monitor.poll();
    now += 1s;
    monitor.poll();
    ASSERT_EQ(monitor.read().health.state, MonitoringState::Operating);

    // The downtime from 3s to 100s predates gap tracking, so it is not backfilled as a gap.
    const Response gaps = MonitoringClient(channel).request("gaps", {{"from", 0}, {"to", 200'000}});
    ASSERT_TRUE(gaps.result) << gaps.raw;
    EXPECT_EQ(*gaps.result, nlohmann::json::parse(R"({
        "monitoringState": "Operating", "recordedSince": 100000, "gaps": [], "nextCursor": null})"));
}

TEST_F(MonitoringTest, ProductionCliOwnerRestartAfterCtrlCIsAStoppedGapAndAfterBeingKilledAnInterruptedGap) {
    const CliChannel cliChannel(channel);
    const SharedCliDataDirectory shared(directory);
    const auto startOwner = [&] {
        auto owner = std::make_unique<ChildProcess>(quote(executableDirectory() / "sentinel_test_cli.exe") + L" start",
            true);
        std::optional<MonitoringStatus> status;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            try { status = MonitoringClient(channel).read(); if (status->snapshot) break; }
            catch (const ConnectionError&) {}
            std::this_thread::sleep_for(10ms);
        }
        EXPECT_TRUE(status && status->snapshot) << "The owner never saved a tick";
        return owner;
    };
    {
        const auto first = startOwner();
        ChildProcess interrupt(quote(executableDirectory() / "sentinel_test_owner.exe") + L" --interrupt " +
            std::to_wstring(first->getId()));
        ASSERT_EQ(interrupt.wait(), 0u);
        ASSERT_EQ(first->wait(), 0u);
    }
    {
        const auto second = startOwner();
        // Ending the process gives the owner no chance to stop cooperatively.
        const HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, second->getId());
        ASSERT_NE(process, nullptr);
        EXPECT_TRUE(TerminateProcess(process, 99));
        EXPECT_EQ(WaitForSingleObject(process, 5000), WAIT_OBJECT_0);
        CloseHandle(process);
    }
    const auto third = startOwner();

    const std::int64_t utcNow = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const auto [code, printed] = runCliPrinting(L"query gaps --params " +
        jsonArgument({{"from", utcNow - 3'600'000}, {"to", utcNow + 3'600'000}}), directory / "gaps.json");
    ASSERT_EQ(code, 0u) << printed;
    const nlohmann::json response = nlohmann::json::parse(printed);
    const auto& result = response.at("result");
    EXPECT_EQ(result.at("monitoringState"), "Operating");
    const auto& gaps = result.at("gaps");
    ASSERT_EQ(gaps.size(), 2u) << printed;
    EXPECT_EQ(gaps.at(0).at("cause"), "OwnerStopped");
    EXPECT_EQ(gaps.at(1).at("cause"), "OwnerInterrupted");
    // Gap tracking began with the first owner, and each gap runs from a last saved tick to the next owner's start.
    EXPECT_LE(result.at("recordedSince").get<std::int64_t>(), gaps.at(0).at("startUtcMs").get<std::int64_t>());
    EXPECT_LT(gaps.at(0).at("startUtcMs").get<std::int64_t>(), gaps.at(0).at("endUtcMs").get<std::int64_t>());
    EXPECT_LT(gaps.at(0).at("endUtcMs").get<std::int64_t>(), gaps.at(1).at("startUtcMs").get<std::int64_t>());
    EXPECT_LT(gaps.at(1).at("startUtcMs").get<std::int64_t>(), gaps.at(1).at("endUtcMs").get<std::int64_t>());
    EXPECT_LE(gaps.at(1).at("endUtcMs").get<std::int64_t>(), utcNow);

    // With a limit of 1, the gaps come one page each.
    const auto [firstCode, first] = runCliPrinting(L"query gaps --params " + jsonArgument(
        {{"from", utcNow - 3'600'000}, {"to", utcNow + 3'600'000}, {"limit", 1}}), directory / "first-gap.json");
    ASSERT_EQ(firstCode, 0u) << first;
    const auto firstPage = nlohmann::json::parse(first).at("result");
    ASSERT_EQ(firstPage.at("gaps").size(), 1u) << first;
    EXPECT_EQ(firstPage.at("gaps").at(0), gaps.at(0));
    ASSERT_TRUE(firstPage.at("nextCursor").is_string()) << first;
    const auto [secondCode, second] = runCliPrinting(L"query gaps --params " + jsonArgument(
        {{"from", utcNow - 3'600'000}, {"to", utcNow + 3'600'000}, {"limit", 1},
            {"cursor", firstPage.at("nextCursor")}}), directory / "second-gap.json");
    ASSERT_EQ(secondCode, 0u) << second;
    const auto secondPage = nlohmann::json::parse(second).at("result");
    ASSERT_EQ(secondPage.at("gaps").size(), 1u) << second;
    EXPECT_EQ(secondPage.at("gaps").at(0), gaps.at(1));
    EXPECT_TRUE(secondPage.at("nextCursor").is_null());

    ChildProcess interrupt(quote(executableDirectory() / "sentinel_test_owner.exe") + L" --interrupt " +
        std::to_wstring(third->getId()));
    EXPECT_EQ(interrupt.wait(), 0u);
    EXPECT_EQ(third->wait(), 0u);
}

/** An owner saving to a real database, with collection, clocks, and power notifications controlled. */
class SuspensionTest : public MonitoringTest {
protected:
    const std::filesystem::path database = directory / "sentinel.db";
    const sentinel::MonitoringConfig config;
    struct Running {
        Monitor monitor;
        HistoryQueries history;
        MonitoringOwner owner;
        Running(SuspensionTest& test, detail::RuntimeInputs runtime)
            : monitor(test.config, test.directory / "diagnostics.log", std::move(runtime)),
              history(test.database, [this] { return monitor.read().health.state; }, 1s),
              owner([this] { return monitor.read(); }, test.channel, historyMethods(history)) {}
    };
    /** Stopped before the test directory is removed, so nothing holds the database open. */
    std::unique_ptr<Running> running;
    const MonitoringClient client{channel};

    void SetUp() override {
        MonitoringTest::SetUp();
        auto runtime = inputs();
        runtime.createEngine = [this] {
            auto engine = std::make_unique<ProductionEngineWithFailingSaves>(
                detail::createWindowsEngine(config, database), pass, hasWriteFailure);
            engine->whileCollecting = [this] {
                if (std::exchange(hasSleepDuringNextCollection, false)) sleepDuringCollection();
            };
            return engine;
        };
        running = std::make_unique<Running>(*this, std::move(runtime));
    }
    void TearDown() override {
        running.reset();
        MonitoringTest::TearDown();
    }
    /** The next pass's collection spans a 40-minute sleep, and its sample is measured after the wake. */
    bool hasSleepDuringNextCollection{false};
    void setTime(std::chrono::seconds second) { now = std::chrono::steady_clock::time_point{second}; }
    void sleepDuringCollection();
    /** Set the clocks to `second` and run one sampling pass then, measuring `cpu` system CPU. */
    void passAt(std::chrono::seconds second, double cpu = 42) {
        setTime(second);
        pass.system.sample->timestamp = now;
        pass.system.sample->utcTimestamp = std::chrono::system_clock::time_point{second};
        pass.system.sample->cpuUsagePercent = cpu;
        running->monitor.poll();
    }
    [[nodiscard]] nlohmann::json resultOf(const std::string& method, std::chrono::seconds to) const {
        const Response response = client.request(method, {{"from", 0}, {"to", to / 1ms}});
        EXPECT_TRUE(response.result) << response.raw;
        return response.result.value_or(nlohmann::json{});
    }
};

constexpr std::chrono::seconds FORTY_MINUTES{40 * 60};

void SuspensionTest::sleepDuringCollection() {
    notifyPower(detail::PowerEvent::Suspend);
    const auto woke = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()) + FORTY_MINUTES;
    setTime(woke);
    pass.system.sample->timestamp = now;
    pass.system.sample->utcTimestamp = std::chrono::system_clock::time_point{woke};
    notifyPower(detail::PowerEvent::Resume);
}

TEST_F(SuspensionTest, SuspensionIsRecordedAsASuspensionGapAndTheFirstPassAfterResumeRaisesNoSamplingDelay) {
    passAt(0s);
    passAt(1s);
    notifyPower(detail::PowerEvent::Suspend);
    passAt(2s); // Windows asks for no more work once it announces a suspend, so this pass saves nothing.
    setTime(1s + FORTY_MINUTES);
    notifyPower(detail::PowerEvent::Resume);
    passAt(1s + FORTY_MINUTES);
    passAt(2s + FORTY_MINUTES);

    EXPECT_EQ(resultOf("gaps", 10s + FORTY_MINUTES), nlohmann::json::parse(R"({
        "monitoringState": "Operating",
        "recordedSince": 0,
        "gaps": [{"startUtcMs": 1000, "endUtcMs": 2401000, "cause": "Suspension"}],
        "nextCursor": null})"));
    EXPECT_EQ(resultOf("anomalies", 10s + FORTY_MINUTES).at("anomalies"), nlohmann::json::array());
    EXPECT_EQ(client.read().generation, 1u);
}

TEST_F(SuspensionTest, LatePassOnAnAwakeMachineStillRaisesASamplingDelayIncludingAfterAResume) {
    passAt(0s);
    passAt(1s);
    passAt(1s + FORTY_MINUTES); // Late without any suspension: the machine or Sentinel ran late.
    notifyPower(detail::PowerEvent::Suspend);
    setTime(2s + 2 * FORTY_MINUTES);
    notifyPower(detail::PowerEvent::Resume);
    passAt(2s + 2 * FORTY_MINUTES);
    passAt(3s + 2 * FORTY_MINUTES);
    passAt(13s + 2 * FORTY_MINUTES); // Late again once awake: resuming excuses only the first pass.

    const nlohmann::json anomalies = resultOf("anomalies", 20s + 2 * FORTY_MINUTES).at("anomalies");
    ASSERT_EQ(anomalies.size(), 2u) << anomalies;
    EXPECT_EQ(anomalies[0].at("type"), "SamplingDelay");
    EXPECT_EQ(anomalies[0].at("occurredUtcMs"), 2'401'000);
    EXPECT_DOUBLE_EQ(anomalies[0].at("value").get<double>(), 2'400'000.0);
    EXPECT_EQ(anomalies[1].at("type"), "SamplingDelay");
    EXPECT_EQ(anomalies[1].at("occurredUtcMs"), 4'813'000);
    EXPECT_DOUBLE_EQ(anomalies[1].at("value").get<double>(), 10'000.0);
    // The late pass is a sampling delay, not a gap; only the suspension is a gap.
    const nlohmann::json gaps = resultOf("gaps", 20s + 2 * FORTY_MINUTES).at("gaps");
    EXPECT_EQ(gaps, nlohmann::json::parse(R"([{"startUtcMs": 2401000, "endUtcMs": 4802000, "cause": "Suspension"}])"));
}

TEST_F(SuspensionTest, EpisodesInProgressAndTheMonitoringGenerationAreUnchangedAcrossASuspension) {
    passAt(0s, 95);
    passAt(1s, 96);
    passAt(2s, 97);
    const MonitoringStatus before = client.read();
    ASSERT_EQ(before.episodesInProgress.size(), 1u);
    ASSERT_EQ(before.generation, 1u);

    notifyPower(detail::PowerEvent::Suspend);
    setTime(2s + FORTY_MINUTES);
    notifyPower(detail::PowerEvent::Resume);
    passAt(3s + FORTY_MINUTES, 10);
    const MonitoringStatus after = client.read();
    EXPECT_EQ(after.generation, 1u);
    ASSERT_EQ(after.episodesInProgress.size(), 1u);
    EXPECT_EQ(after.episodesInProgress[0].type, sentinel::detection::EventType::HighCpu);
    EXPECT_EQ(after.episodesInProgress[0].startedUtcMs, 0);
    EXPECT_DOUBLE_EQ(after.episodesInProgress[0].valueAtStart, 95);

    // The same episode continues: two more low passes confirm its end, in the same generation.
    passAt(4s + FORTY_MINUTES, 10);
    passAt(5s + FORTY_MINUTES, 10);
    const MonitoringStatus ended = client.read();
    EXPECT_TRUE(ended.episodesInProgress.empty());
    EXPECT_EQ(ended.generation, 1u);
    EXPECT_EQ(resultOf("anomalies", 10s + FORTY_MINUTES).at("anomalies"), nlohmann::json::parse(R"([
        {"type": "HighCpu", "state": "Started", "value": 95.0, "occurredUtcMs": 0,
         "observedUtcMs": 2000, "processContext": null},
        {"type": "HighCpu", "state": "Stopped", "value": 10.0, "occurredUtcMs": 2403000,
         "observedUtcMs": 2405000, "processContext": null}])"));
}

TEST_F(SuspensionTest, SuspensionWhileRecoveringIsRecordedAsOneSuspensionGap) {
    passAt(0s);
    passAt(1s);
    hasWriteFailure = true; // The pass at 2s is not saved yet.
    passAt(2s);
    ASSERT_EQ(client.read().health.state, MonitoringState::Recovering);
    notifyPower(detail::PowerEvent::Suspend);
    setTime(2s + FORTY_MINUTES);
    notifyPower(detail::PowerEvent::Resume);
    hasWriteFailure = false;
    passAt(2s + FORTY_MINUTES); // Recovery saves the pass from 2s, then the first pass after resume.
    ASSERT_EQ(client.read().health.state, MonitoringState::Operating);

    // Recovery accounts for seconds at most; the machine sleeping accounts for the rest.
    EXPECT_EQ(resultOf("gaps", 10s + FORTY_MINUTES).at("gaps"), nlohmann::json::parse(R"([
        {"startUtcMs": 2000, "endUtcMs": 2402000, "cause": "Suspension"}])"));
    EXPECT_EQ(resultOf("anomalies", 10s + FORTY_MINUTES).at("anomalies"), nlohmann::json::array());
}

TEST_F(SuspensionTest, ResumeWhoseSuspendWasMissedIsStillASuspensionGapWithNoSamplingDelay) {
    passAt(0s);
    passAt(1s);
    setTime(1s + FORTY_MINUTES); // The machine slept, but its suspend notification never arrived.
    notifyPower(detail::PowerEvent::Resume);
    passAt(1s + FORTY_MINUTES);
    passAt(2s + FORTY_MINUTES);

    EXPECT_EQ(resultOf("gaps", 10s + FORTY_MINUTES).at("gaps"), nlohmann::json::parse(R"([
        {"startUtcMs": 1000, "endUtcMs": 2401000, "cause": "Suspension"}])"));
    EXPECT_EQ(resultOf("anomalies", 10s + FORTY_MINUTES).at("anomalies"), nlohmann::json::array());
}

TEST_F(SuspensionTest, SuspendWithoutAResumePausesSamplingForAtMostAMinuteAwakeAndIsReported) {
    passAt(0s);
    passAt(1s);
    notifyPower(detail::PowerEvent::Suspend);
    asleep = FORTY_MINUTES; // The machine slept and woke, but its resume notification never arrived.
    passAt(1s + FORTY_MINUTES);
    passAt(60s + FORTY_MINUTES); // 59 seconds awake since the paused pass: still waiting for the resume.
    ASSERT_FALSE(client.read().health.lastFailure);
    passAt(61s + FORTY_MINUTES); // A minute awake without a resume: sampling continues.
    passAt(62s + FORTY_MINUTES);

    const MonitoringStatus status = client.read();
    EXPECT_EQ(status.health.state, MonitoringState::Operating);
    ASSERT_TRUE(status.health.lastFailure);
    EXPECT_EQ(status.health.lastFailure->source, "power");
    EXPECT_EQ(status.health.lastFailure->operation, "await resume");
    EXPECT_EQ(resultOf("gaps", 70s + FORTY_MINUTES).at("gaps"), nlohmann::json::parse(R"([
        {"startUtcMs": 1000, "endUtcMs": 2461000, "cause": "Suspension"}])"));
    EXPECT_EQ(resultOf("anomalies", 70s + FORTY_MINUTES).at("anomalies"), nlohmann::json::array());
}

TEST_F(SuspensionTest, PassRunningWhenTheMachineSleepsRaisesNoSamplingDelayAndTheGapStartsBeforeTheSleep) {
    passAt(0s);
    passAt(1s);
    hasSleepDuringNextCollection = true;
    passAt(2s); // Suspend, sleep, and resume all arrive while this pass collects.
    passAt(3s + FORTY_MINUTES);

    EXPECT_EQ(resultOf("gaps", 10s + FORTY_MINUTES).at("gaps"), nlohmann::json::parse(R"([
        {"startUtcMs": 1000, "endUtcMs": 2403000, "cause": "Suspension"}])"));
    EXPECT_EQ(resultOf("anomalies", 10s + FORTY_MINUTES).at("anomalies"), nlohmann::json::array());
}

TEST_F(MonitoringTest, OwnerSubscribedToRealWindowsPowerNotificationsKeepsOperatingWithoutAFailure) {
    auto runtime = inputs();
    runtime.subscribePower = detail::subscribeToWindowsPower;
    {
        Monitor monitor({}, directory / "diagnostics.log", std::move(runtime));
        monitor.poll();
        const MonitoringStatus status = monitor.read();
        EXPECT_EQ(status.health.state, MonitoringState::Operating);
        EXPECT_FALSE(status.health.lastFailure) << status.health.lastFailure->message;
    }
}

TEST_F(MonitoringTest, OwnerThatCannotSubscribeToPowerNotificationsKeepsMonitoringAndReportsIt) {
    auto runtime = inputs();
    runtime.subscribePower = [](detail::PowerHandler) -> detail::PowerSubscription {
        throw std::system_error(ERROR_ACCESS_DENIED, std::system_category(), "PowerRegisterSuspendResumeNotification");
    };
    Monitor monitor({}, directory / "diagnostics.log", std::move(runtime));
    monitor.poll();

    const MonitoringStatus status = monitor.read();
    EXPECT_EQ(status.health.state, MonitoringState::Operating);
    EXPECT_EQ(saved.size(), 1u);
    ASSERT_TRUE(status.health.lastFailure);
    EXPECT_EQ(status.health.lastFailure->source, "power");
    EXPECT_EQ(status.health.lastFailure->code, ERROR_ACCESS_DENIED);
}

/** The production CLI entry point as separate processes, on this test's own channel and data directory. */
class CliStopTest : public MonitoringTest {
protected:
    const CliChannel cliChannel{channel};
    const SharedCliDataDirectory cliDirectory{directory};

    /** Run a CLI command to its end; its exit code, and everything it printed. */
    [[nodiscard]] std::pair<DWORD, std::string> cli(const std::wstring& arguments) const {
        return runCliPrinting(arguments, directory / "output.txt");
    }
    /** Start an owner in its own console and wait until its status satisfies `isReady`. */
    [[nodiscard]] std::unique_ptr<ChildProcess> startOwner(
        const std::function<bool(const MonitoringStatus&)>& isReady =
            [](const MonitoringStatus& status) { return status.snapshot.has_value(); },
        std::chrono::seconds limit = 5s) const {
        auto owner = std::make_unique<ChildProcess>(
            quote(executableDirectory() / "sentinel_test_cli.exe") + L" start", true);
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < deadline) {
            try { if (isReady(MonitoringClient(channel).read())) return owner; }
            catch (const ConnectionError&) {}
            std::this_thread::sleep_for(10ms);
        }
        ADD_FAILURE() << "The owner never became ready";
        return owner;
    }
    /** Send an owner Ctrl+C, or Ctrl+Break, in its own console. */
    static void interruptOwner(const ChildProcess& owner, const std::wstring& interruption = L"--interrupt") {
        const ChildProcess interrupt(quote(executableDirectory() / "sentinel_test_owner.exe") + L" " + interruption +
            L" " + std::to_wstring(owner.getId()));
        EXPECT_EQ(interrupt.wait(), 0u);
    }
    /** Wait until no owner answers on the channel. */
    [[nodiscard]] bool waitUntilUnreachable() const {
        const std::wstring name = pipeName(channel);
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (!WaitNamedPipeW(name.c_str(), 1) && GetLastError() == ERROR_FILE_NOT_FOUND) return true;
            std::this_thread::yield();
        }
        return false;
    }
    /** The causes of every recorded gap, oldest first, as the running owner answers them. */
    [[nodiscard]] std::vector<std::string> gapCauses() const {
        const std::int64_t utcNow = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const Response response = MonitoringClient(channel).request("gaps",
            {{"from", utcNow - 3'600'000}, {"to", utcNow + 3'600'000}});
        EXPECT_TRUE(response.result) << response.raw;
        std::vector<std::string> causes;
        if (response.result) for (const auto& gap : response.result->at("gaps")) causes.push_back(gap.at("cause"));
        return causes;
    }
};

TEST_F(CliStopTest, StopReturnsOnceTheOwnerProcessHasExitedAndTheNextOwnerRecordsAnOwnerStoppedGap) {
    const auto owner = startOwner();

    const auto [code, printed] = cli(L"stop");

    EXPECT_TRUE(owner->hasExited());
    EXPECT_EQ(code, 0u) << printed;
    EXPECT_NE(printed.find("stopped"), std::string::npos) << printed;
    ASSERT_EQ(owner->wait(), 0u);
    const auto next = startOwner();
    EXPECT_EQ(gapCauses(), std::vector<std::string>{"OwnerStopped"});
    EXPECT_EQ(cli(L"stop").first, 0u);
}

TEST_F(CliStopTest, StopWithNoOwnerRunningSaysSoAndSucceeds) {
    const auto [code, printed] = cli(L"stop");
    EXPECT_EQ(code, 0u) << printed;
    EXPECT_NE(printed.find("No Sentinel monitoring owner is running"), std::string::npos) << printed;
}

TEST_F(CliStopTest, StopFailsAfterTenSecondsWhenTheOwnerDoesNotExitAndNeverEndsIt) {
    // This test's own process serves the endpoint and never exits, so ending the owner would end the test.
    const ScriptedOwner owner(channel, R"({"protocol":2,"result":{}})");
    const auto started = std::chrono::steady_clock::now();

    const auto [code, printed] = cli(L"stop");

    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_EQ(code, 1u) << printed;
    EXPECT_NE(printed.find("has not exited after 10 seconds"), std::string::npos) << printed;
    // The CLI counts in system ticks, which are up to 16 ms coarse.
    EXPECT_GE(elapsed, 9900ms);
    EXPECT_LT(elapsed, 15s);
}

TEST_F(CliStopTest, StopOfAnOwnerTooOldToUnderstandItSaysToUseCtrlCAndFails) {
    // What an owner older than `stop` answers to any method it does not know.
    const ScriptedOwner owner(channel,
        R"({"protocol":2,"error":{"kind":"UnknownMethod","message":"Unknown method: stop"}})");

    const auto [code, printed] = cli(L"stop");

    EXPECT_EQ(code, 1u) << printed;
    EXPECT_NE(printed.find("Ctrl+C in its console"), std::string::npos) << printed;
    EXPECT_EQ(nlohmann::json::parse(owner.request()),
        nlohmann::json::parse(R"({"protocol":2,"method":"stop","params":{}})"));
}

TEST_F(CliStopTest, StopWorksWhileTheOwnerIsRecovering) {
    // A directory where the database belongs makes every attempt to open it fail.
    std::filesystem::create_directories(directory / "sentinel.db");
    const auto owner = startOwner([](const MonitoringStatus& status) {
        return status.health.state == MonitoringState::Recovering;
    });

    const auto [code, printed] = cli(L"stop");

    EXPECT_TRUE(owner->hasExited());
    EXPECT_EQ(code, 0u) << printed;
    EXPECT_EQ(owner->wait(), 0u);
}

TEST_F(CliStopTest, StopOfAFailedOwnerIsACleanStopSoTheNextOwnerRecordsAnOwnerStoppedGap) {
    // An earlier owner that ended without a clean stop, so only this owner's stop can make the gap clean.
    const auto database = directory / "sentinel.db";
    {
        const auto minuteAgo = std::chrono::system_clock::now() - 1min;
        sentinel::storage::SQLiteStore store(database);
        store.recordOwnerStart(minuteAgo);
        store.writeTick(minuteAgo + 1s, sentinel::telemetry::SystemSample{.cpuUsagePercent = 42,
            .memoryUsedBytes = 73, .memoryAvailableBytes = 27, .utcTimestamp = minuteAgo + 1s}, std::nullopt, {});
    }
    // A directory where the database belongs exhausts the owner's recovery attempts after seven seconds.
    std::filesystem::rename(database, directory / "aside.db");
    std::filesystem::create_directory(database);
    const auto owner = startOwner([](const MonitoringStatus& status) {
        return status.health.state == MonitoringState::Failed;
    }, 20s);
    std::filesystem::remove(database);
    std::filesystem::rename(directory / "aside.db", database);

    const auto [code, printed] = cli(L"stop");

    EXPECT_TRUE(owner->hasExited());
    EXPECT_EQ(code, 0u) << printed;
    EXPECT_EQ(owner->wait(), 0u);
    const auto next = startOwner();
    EXPECT_EQ(gapCauses(), std::vector<std::string>{"OwnerStopped"});
    EXPECT_EQ(cli(L"stop").first, 0u);
}

TEST_F(CliStopTest, SeveralStopsAtOnceAllSucceedOnceTheOwnerHasExited) {
    for (int round = 0; round < 5; ++round) {
        const auto owner = startOwner();
        std::vector<std::future<std::pair<DWORD, std::string>>> stops;
        for (int index = 0; index < 6; ++index) stops.push_back(std::async(std::launch::async, [&, index] {
            auto result = runCliPrinting(L"stop", directory / ("stop-" + std::to_string(index) + ".txt"));
            EXPECT_TRUE(owner->hasExited()) << "stop returned first, printing: " << result.second;
            return result;
        }));
        for (auto& stop : stops) {
            const auto [code, printed] = stop.get();
            EXPECT_EQ(code, 0u) << printed;
        }
        EXPECT_EQ(owner->wait(), 0u);
    }
}

TEST_F(CliStopTest, StopWaitsForAnOwnerThatNoLongerAnswersButHasNotExited) {
    const Gate gate(EXIT_GATE, channel);
    const auto owner = startOwner();
    gate.stopApplying();
    interruptOwner(*owner);
    ASSERT_TRUE(waitUntilUnreachable());

    EXPECT_EQ(MonitoringClient(channel).stopOwner(300ms), StopOutcome::StillRunning);
    auto stop = std::async(std::launch::async, [&] {
        auto result = cli(L"stop");
        EXPECT_TRUE(owner->hasExited());
        return result;
    });
    // Long enough for the command to have started and found the owner, also on a busy machine.
    EXPECT_EQ(stop.wait_for(2s), std::future_status::timeout);
    EXPECT_FALSE(owner->hasExited());
    gate.open();

    const auto [code, printed] = stop.get();
    EXPECT_EQ(code, 0u) << printed;
    EXPECT_NE(printed.find("stopped"), std::string::npos) << printed;
    EXPECT_EQ(MonitoringClient(channel).stopOwner(300ms), StopOutcome::NotRunning);
}

TEST_F(CliStopTest, StopOfAnOwnerStartedWhileAnEarlierOneClosesWaitsForBoth) {
    const Gate gate(EXIT_GATE, channel);
    const auto earlier = startOwner();
    gate.stopApplying();
    interruptOwner(*earlier);
    ASSERT_TRUE(waitUntilUnreachable());
    const auto next = startOwner();

    auto stop = std::async(std::launch::async, [&] {
        auto result = cli(L"stop");
        EXPECT_TRUE(earlier->hasExited());
        EXPECT_TRUE(next->hasExited());
        return result;
    });
    EXPECT_EQ(next->wait(), 0u);
    EXPECT_EQ(stop.wait_for(300ms), std::future_status::timeout);
    gate.open();

    const auto [code, printed] = stop.get();
    EXPECT_EQ(code, 0u) << printed;
}

TEST_F(CliStopTest, StopWaitsForAProcessWindowsIsEndingAfterItsEndpointHasGone) {
    // An owner that is killed says nothing first, so only the state of its process shows it is still there.
    for (int round = 0; round < 10; ++round) {
        const auto owner = startOwner();
        owner->kill();
        ASSERT_TRUE(waitUntilUnreachable());
        EXPECT_EQ(MonitoringClient(channel).stopOwner(5s), StopOutcome::NotRunning);
        EXPECT_TRUE(owner->hasExited());
    }
}

TEST_F(CliStopTest, OwnerStillStopsOnCtrlCAndCtrlBreakAndRejectsADuplicate) {
    for (const std::wstring& interruption : {std::wstring(L"--interrupt"), std::wstring(L"--break")}) {
        const auto owner = startOwner();
        const auto [code, printed] = cli(L"start");
        EXPECT_EQ(code, 1u) << printed;
        EXPECT_NE(printed.find("already running"), std::string::npos) << printed;
        interruptOwner(*owner, interruption);
        EXPECT_EQ(owner->wait(), 0u);
    }
    const auto next = startOwner();
    EXPECT_EQ(gapCauses(), (std::vector<std::string>{"OwnerStopped", "OwnerStopped"}));
    EXPECT_EQ(cli(L"stop").first, 0u);
}

/**
 * An owner that `sentinel start --background` left running, found through its endpoint because no
 * test process is its parent. It is ended with the test if nothing stopped it before.
 */
class BackgroundOwner {
public:
    explicit BackgroundOwner(const std::wstring& channel) {
        const std::wstring name = pipeName(channel);
        const HANDLE pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) throw std::runtime_error("No background owner serves the test's channel");
        GetNamedPipeServerProcessId(pipe, &id_);
        process_ = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, id_);
        CloseHandle(pipe);
        if (process_ == nullptr) throw std::runtime_error("Cannot open the background owner");
    }
    ~BackgroundOwner() {
        if (!hasExited()) kill();
        CloseHandle(process_);
    }
    BackgroundOwner(const BackgroundOwner&) = delete;
    BackgroundOwner& operator=(const BackgroundOwner&) = delete;
    [[nodiscard]] DWORD getId() const noexcept { return id_; }
    [[nodiscard]] bool hasExited() const { return WaitForSingleObject(process_, 0) == WAIT_OBJECT_0; }
    [[nodiscard]] bool waitForExit() const { return WaitForSingleObject(process_, 5000) == WAIT_OBJECT_0; }
    void kill() const {
        TerminateProcess(process_, 99);
        WaitForSingleObject(process_, 5000);
    }
    [[nodiscard]] std::filesystem::path executable() const {
        std::wstring path(32768, L'\0');
        DWORD size = static_cast<DWORD>(path.size());
        if (!QueryFullProcessImageNameW(process_, 0, path.data(), &size)) return {};
        path.resize(size);
        return path;
    }
    /** Its top-level windows, visible or not. */
    [[nodiscard]] std::vector<HWND> windows() const {
        struct Search { DWORD id; std::vector<HWND> found; } search{id_, {}};
        EnumWindows([](HWND window, LPARAM parameter) -> BOOL {
            auto& target = *reinterpret_cast<Search*>(parameter);
            DWORD owner{};
            GetWindowThreadProcessId(window, &owner);
            if (owner == target.id) target.found.push_back(window);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&search));
        return search.found;
    }
    /** Send a message to each of its top-level windows, as Windows does; whether all answered it with TRUE. */
    [[nodiscard]] bool send(UINT message, WPARAM first, LPARAM second) const {
        const std::vector<HWND> targets = windows();
        // Windows sends session-end messages to top-level windows alone, so without one it says nothing.
        bool isAccepted = !targets.empty();
        for (const HWND window : targets) {
            DWORD_PTR result{};
            if (!SendMessageTimeoutW(window, message, first, second, SMTO_NORMAL, 5000, &result) || !result) {
                isAccepted = false;
            }
        }
        return isAccepted;
    }
private:
    DWORD id_{};
    HANDLE process_{};
};

/**
 * The production CLI and background entry points, installed side by side in a folder of this test's
 * own as `sentinel.exe` and `sentinel-background.exe`, on its own channel and data directory.
 */
class BackgroundOwnerTest : public CliStopTest {
protected:
    // A space and a letter beyond ASCII, as an install folder under a user's name can have.
    const std::filesystem::path installation = directory / L"Sentinel \u00e9";
    const std::filesystem::path backgroundExecutable = installation / "sentinel-background.exe";
    const std::int64_t hourAgo = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count() - 3'600'000;

    void SetUp() override {
        CliStopTest::SetUp();
        std::filesystem::create_directories(installation);
        std::filesystem::copy_file(executableDirectory() / "sentinel_test_cli.exe", installation / "sentinel.exe");
        std::filesystem::copy_file(executableDirectory() / "sentinel_test_background.exe", backgroundExecutable);
    }
    void TearDown() override {
        // Stop an owner that a failed test left without a `BackgroundOwner`.
        try { static_cast<void>(MonitoringClient(channel).stopOwner(5s)); } catch (const std::exception&) {}
        CliStopTest::TearDown();
    }
    /** Wait until the owner has saved a tick, and so recorded its start and any gap before it. */
    [[nodiscard]] bool waitUntilOperating() const {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            try { if (MonitoringClient(channel).read().snapshot) return true; }
            catch (const ConnectionError&) {}
            std::this_thread::sleep_for(10ms);
        }
        return false;
    }
    [[nodiscard]] std::pair<DWORD, std::string> installedCli(const std::wstring& arguments) const {
        return runCliPrinting(arguments, directory / "installed-output.txt", installation / "sentinel.exe");
    }
    /** What the running owner answers to a settings method, which it must carry out. */
    [[nodiscard]] nlohmann::json settings(const std::string& method = "settings",
        const nlohmann::json& params = nlohmann::json::object()) const {
        const Response response = MonitoringClient(channel).request(method, params);
        EXPECT_TRUE(response.result) << response.raw;
        return response.result.value_or(nlohmann::json());
    }
    /** The size limit in use by the owner that `start` starts, which is then stopped. */
    [[nodiscard]] nlohmann::json limitInUseAfter(const std::function<void()>& start) const {
        start();
        EXPECT_TRUE(waitUntilOperating());
        nlohmann::json limit = settings().at("maxDatabaseSizeMiB").at("inUse");
        EXPECT_EQ(installedCli(L"stop").first, 0u);
        return limit;
    }
    /** Save 150 ticks from the last hour, about 3 MiB, which only a size cap can remove. */
    void saveHistoryBeyondACap() const {
        std::vector<SavedGroupTick> ticks;
        for (int tick = 0; tick < 150; ++tick) {
            SavedGroupTick history{.utcMs = hourAgo + tick * 1000};
            for (int group = 0; group < 200; ++group) {
                history.groups.push_back({.name = L"group-with-a-long-name-to-fill-the-database-" + std::to_wstring(group),
                    .cpuUsagePercent = 1.0, .workingSetBytes = 1000, .privateBytes = 500, .processCount = 1, .measured = 1});
            }
            ticks.push_back(std::move(history));
        }
        saveGroupTicks(directory / "sentinel.db", ticks);
    }
    /** How many ticks of that history the running owner still has. */
    [[nodiscard]] int countSavedTicks() const {
        const Response response = MonitoringClient(channel).request("systemSeries",
            {{"from", hourAgo}, {"to", hourAgo + 150'000}, {"bucket", 150'000}});
        EXPECT_TRUE(response.result) << response.raw;
        return response.result ? response.result->at("buckets").at(0).at("tickCount").get<int>() : -1;
    }
    /** Run `sentinel start --background` from a shell held in `job`; its exit code, and everything it printed. */
    [[nodiscard]] std::pair<DWORD, std::string> startInTerminalWithin(const Job& job) const {
        const std::filesystem::path output = directory / "job-output.txt";
        const ChildProcess terminal(L"cmd.exe /d /c \"" + quote(installation / "sentinel.exe") +
            L" start --background >" + quote(output) + L" 2>&1\"", false, [&job](DWORD id) { job.add(id); });
        const DWORD code = terminal.wait();
        return {code, readFile(output)};
    }
};

/** The Windows subsystem that an executable's header names, which decides whether it gets a console. */
[[nodiscard]] WORD readSubsystem(const std::filesystem::path& executable) {
    std::ifstream input(executable, std::ios::binary);
    input.exceptions(std::ios::failbit | std::ios::badbit | std::ios::eofbit);
    IMAGE_DOS_HEADER start{};
    input.read(reinterpret_cast<char*>(&start), sizeof(start));
    input.seekg(start.e_lfanew);
    IMAGE_NT_HEADERS headers{};
    input.read(reinterpret_cast<char*>(&headers), sizeof(headers));
    if (start.e_magic != IMAGE_DOS_SIGNATURE || headers.Signature != IMAGE_NT_SIGNATURE) {
        throw std::runtime_error("Not a Windows executable");
    }
    return headers.OptionalHeader.Subsystem;
}

TEST(ProductionExecutableTest, BackgroundOwnerIsAWindowsProgramAndTheCliAConsoleOne) {
    // The other tests run a build of the same entry point with its own flags, so they say nothing of these.
    EXPECT_EQ(readSubsystem(executableDirectory() / "sentinel-background.exe"), IMAGE_SUBSYSTEM_WINDOWS_GUI);
    EXPECT_EQ(readSubsystem(executableDirectory() / "sentinel.exe"), IMAGE_SUBSYSTEM_WINDOWS_CUI);
}

TEST_F(BackgroundOwnerTest, StartReturnsOnceAnOwnerWithNoWindowAnswersAndStopStopsIt) {
    const auto [code, printed] = installedCli(L"start --background");

    ASSERT_EQ(code, 0u) << printed;
    EXPECT_NE(printed.find("started in the background"), std::string::npos) << printed;
    // Read once, without retrying: the command has already seen the owner answer.
    EXPECT_NO_THROW(static_cast<void>(MonitoringClient(channel).read()));
    const BackgroundOwner owner(channel);
    EXPECT_TRUE(std::filesystem::equivalent(owner.executable(), backgroundExecutable)) << owner.executable();
    for (const HWND window : owner.windows()) EXPECT_FALSE(IsWindowVisible(window));
    // Holding on to the caller's output would leave a script that reads it to the end waiting.
    EXPECT_TRUE(std::filesystem::remove(directory / "installed-output.txt"));

    const auto [stopCode, stopPrinted] = installedCli(L"stop");
    EXPECT_EQ(stopCode, 0u) << stopPrinted;
    EXPECT_TRUE(owner.hasExited());
}

TEST_F(BackgroundOwnerTest, StartSaysAnOwnerIsAlreadyRunningAndFailsLeavingItRunning) {
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    const BackgroundOwner owner(channel);

    for (const std::wstring& duplicate : {std::wstring(L"start --background"), std::wstring(L"start")}) {
        const auto [code, printed] = installedCli(duplicate);
        EXPECT_EQ(code, 1u) << printed;
        EXPECT_NE(printed.find("already running"), std::string::npos) << printed;
    }

    EXPECT_FALSE(owner.hasExited());
    EXPECT_EQ(installedCli(L"stop").first, 0u);
    const auto foreground = startOwner();
    const auto [code, printed] = installedCli(L"start --background");
    EXPECT_EQ(code, 1u) << printed;
    EXPECT_NE(printed.find("already running"), std::string::npos) << printed;
    EXPECT_EQ(installedCli(L"stop").first, 0u);
}

TEST_F(BackgroundOwnerTest, StartNamesAMissingOrUnusableExecutableAndFails) {
    std::filesystem::remove(backgroundExecutable);
    const auto [missingCode, missing] = installedCli(L"start --background");
    EXPECT_EQ(missingCode, 1u) << missing;
    EXPECT_NE(missing.find("sentinel-background.exe is missing"), std::string::npos) << missing;

    std::ofstream(backgroundExecutable) << "not a program";
    const auto [unusableCode, unusable] = installedCli(L"start --background");
    EXPECT_EQ(unusableCode, 1u) << unusable;
    EXPECT_NE(unusable.find("Cannot start sentinel-background.exe: "), std::string::npos) << unusable;
}

TEST_F(BackgroundOwnerTest, StartSaysAnOwnerIsAlreadyRunningAlsoWhenTheExecutableIsMissingOrUnusable) {
    const auto owner = startOwner();

    std::filesystem::remove(backgroundExecutable);
    const auto [missingCode, missing] = installedCli(L"start --background");
    EXPECT_EQ(missingCode, 1u) << missing;
    EXPECT_NE(missing.find("already running"), std::string::npos) << missing;

    std::ofstream(backgroundExecutable) << "not a program";
    const auto [unusableCode, unusable] = installedCli(L"start --background");
    EXPECT_EQ(unusableCode, 1u) << unusable;
    EXPECT_NE(unusable.find("already running"), std::string::npos) << unusable;

    EXPECT_FALSE(owner->hasExited());
    EXPECT_EQ(installedCli(L"stop").first, 0u);
}

TEST_F(BackgroundOwnerTest, StartReportsWhyTheOwnerCouldNotStartAndFails) {
    // A file where the data directory belongs, so the owner cannot create it.
    std::ofstream(directory / "occupied") << "a file";
    const SharedCliDataDirectory occupied(directory / "occupied");

    const auto [code, printed] = installedCli(L"start --background");

    EXPECT_EQ(code, 1u) << printed;
    EXPECT_NE(printed.find("occupied"), std::string::npos) << printed;
    EXPECT_THROW(static_cast<void>(MonitoringClient(channel).read()), ConnectionError);
}

TEST_F(BackgroundOwnerTest, DatabaseSizeCapReachesTheBackgroundOwner) {
    saveHistoryBeyondACap();

    // Retention runs before the first save, so by then an uncapped owner has kept everything.
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    ASSERT_TRUE(waitUntilOperating());
    EXPECT_EQ(countSavedTicks(), 150);
    ASSERT_EQ(installedCli(L"stop").first, 0u);

    const auto [code, printed] = installedCli(L"start --background --max-db-size-mib 1");
    ASSERT_EQ(code, 0u) << printed;
    ASSERT_TRUE(waitUntilOperating());
    EXPECT_LT(countSavedTicks(), 150);
    ASSERT_EQ(installedCli(L"stop").first, 0u);

    const auto [reorderedCode, reordered] = installedCli(L"start --max-db-size-mib 1 --background");
    EXPECT_EQ(reorderedCode, 0u) << reordered;
}

TEST_F(BackgroundOwnerTest, InvalidDatabaseSizeCapIsRefusedAlikeByEachWayToStart) {
    for (const std::wstring& cap : {L"0", L"-1", L"abc", L"5x", L"1.5", L"8796093022208", L"99999999999999999999"}) {
        const auto [foregroundCode, foreground] = installedCli(L"start --max-db-size-mib " + cap);
        EXPECT_EQ(foregroundCode, 1u) << foreground;
        const auto [code, printed] = installedCli(L"start --background --max-db-size-mib " + cap);
        EXPECT_EQ(code, 1u) << printed;
        EXPECT_EQ(printed, foreground);
        // Autostart runs the background executable directly, so it checks the cap itself.
        const auto [directCode, direct] = runCliPrinting(L"--max-db-size-mib " + cap,
            directory / "direct-output.txt", backgroundExecutable);
        EXPECT_EQ(directCode, 1u) << direct;
        EXPECT_EQ("Sentinel: " + direct, foreground);
    }
    for (const std::wstring& arguments : {L"--background --max-db-size-mib", L"--background --background",
             L"--max-db-size-mib 1 --max-db-size-mib 1", L"--background --unknown"}) {
        const auto [code, printed] = installedCli(L"start " + arguments);
        EXPECT_EQ(code, 1u) << printed;
        EXPECT_NE(printed.find("Usage:"), std::string::npos) << arguments << printed;
    }
    EXPECT_EQ(runCliPrinting(L"--unknown", directory / "direct-output.txt", backgroundExecutable).first, 1u);
    EXPECT_THROW(static_cast<void>(MonitoringClient(channel).read()), ConnectionError);
}

TEST_F(BackgroundOwnerTest, SessionEndIsACleanStopRecordedBeforeWindowsMayEndTheOwner) {
    for (const LPARAM reason : {LPARAM{0}, static_cast<LPARAM>(ENDSESSION_LOGOFF)}) {
        ASSERT_EQ(installedCli(L"start --background").first, 0u);
        const BackgroundOwner owner(channel);
        ASSERT_TRUE(waitUntilOperating());

        EXPECT_TRUE(owner.send(WM_QUERYENDSESSION, 0, reason));
        // Windows may end the process as soon as the owner has handled this message.
        static_cast<void>(owner.send(WM_ENDSESSION, TRUE, reason));
        owner.kill();
    }
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    const BackgroundOwner next(channel);
    ASSERT_TRUE(waitUntilOperating());
    EXPECT_EQ(gapCauses(), (std::vector<std::string>{"OwnerStopped", "OwnerStopped"}));
}

TEST_F(BackgroundOwnerTest, OwnerExitsByItselfAfterTheSessionEndMessage) {
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    const BackgroundOwner owner(channel);
    static_cast<void>(owner.send(WM_ENDSESSION, TRUE, ENDSESSION_LOGOFF));
    EXPECT_TRUE(owner.waitForExit());
}

TEST_F(BackgroundOwnerTest, CancelledSessionEndLeavesTheOwnerRunning) {
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    const BackgroundOwner owner(channel);

    EXPECT_TRUE(owner.send(WM_QUERYENDSESSION, 0, 0));
    static_cast<void>(owner.send(WM_ENDSESSION, FALSE, 0));

    ASSERT_TRUE(waitUntilOperating());
    EXPECT_FALSE(owner.hasExited());
}

TEST_F(BackgroundOwnerTest, OwnerThatWindowsEndsFirstIsAnInterruptedGap) {
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    {
        const BackgroundOwner owner(channel);
        ASSERT_TRUE(waitUntilOperating());
        EXPECT_TRUE(owner.send(WM_QUERYENDSESSION, 0, 0));
        owner.kill();
    }
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    const BackgroundOwner next(channel);
    ASSERT_TRUE(waitUntilOperating());
    EXPECT_EQ(gapCauses(), std::vector<std::string>{"OwnerInterrupted"});
}

TEST_F(BackgroundOwnerTest, RequestToCloseIsACleanStop) {
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    {
        const BackgroundOwner owner(channel);
        ASSERT_TRUE(waitUntilOperating());
        static_cast<void>(owner.send(WM_CLOSE, 0, 0));
        EXPECT_TRUE(owner.waitForExit());
    }
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    const BackgroundOwner next(channel);
    ASSERT_TRUE(waitUntilOperating());
    EXPECT_EQ(gapCauses(), std::vector<std::string>{"OwnerStopped"});
}

TEST_F(BackgroundOwnerTest, OwnerKeepsRunningAfterItsTerminalCloses) {
    const ChildProcess terminal(L"cmd.exe /d /k \"" + quote(installation / "sentinel.exe") + L" start --background\"", true);
    ASSERT_TRUE(waitUntilOperating());
    const BackgroundOwner owner(channel);

    const ChildProcess close(quote(executableDirectory() / "sentinel_test_owner.exe") + L" --close-console " +
        std::to_wstring(terminal.getId()));
    ASSERT_EQ(close.wait(), 0u);
    static_cast<void>(terminal.wait());

    std::this_thread::sleep_for(500ms);
    EXPECT_FALSE(owner.hasExited());
    EXPECT_EQ(installedCli(L"stop").first, 0u);
    EXPECT_TRUE(owner.hasExited());
}

TEST_F(BackgroundOwnerTest, OwnerLeavesAndOutlivesAJobThatEndsWhatItHolds) {
    Job job(JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK);
    const auto [code, printed] = startInTerminalWithin(job);
    ASSERT_EQ(code, 0u) << printed;
    EXPECT_EQ(printed.find("Warning"), std::string::npos) << printed;
    const BackgroundOwner owner(channel);

    job.close();

    std::this_thread::sleep_for(500ms);
    EXPECT_FALSE(owner.hasExited());
}

TEST_F(BackgroundOwnerTest, StartWarnsWhenTheOwnerCannotLeaveAJobThatWillEndIt) {
    Job job(JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE);
    const auto [code, printed] = startInTerminalWithin(job);
    ASSERT_EQ(code, 0u) << printed;
    EXPECT_NE(printed.find("started in the background"), std::string::npos) << printed;
    EXPECT_NE(printed.find("Warning: the owner may end with this terminal"), std::string::npos) << printed;
    const BackgroundOwner owner(channel);
    EXPECT_FALSE(owner.hasExited());

    job.close();

    EXPECT_TRUE(owner.waitForExit());
}

TEST_F(BackgroundOwnerTest, StartDoesNotWarnInAJobTheOwnerCannotLeaveButThatEndsNothing) {
    const Job job(0);
    const auto [code, printed] = startInTerminalWithin(job);
    EXPECT_EQ(code, 0u) << printed;
    EXPECT_NE(printed.find("started in the background"), std::string::npos) << printed;
    EXPECT_EQ(printed.find("Warning"), std::string::npos) << printed;
}

TEST_F(BackgroundOwnerTest, StartWaitsForASlowOwnerToAnswer) {
    const Gate gate(START_GATE, channel);
    auto start = std::async(std::launch::async, [&] { return installedCli(L"start --background"); });
    EXPECT_EQ(start.wait_for(1s), std::future_status::timeout);

    gate.open();

    const auto [code, printed] = start.get();
    EXPECT_EQ(code, 0u) << printed;
    EXPECT_NO_THROW(static_cast<void>(MonitoringClient(channel).read()));
}

TEST_F(BackgroundOwnerTest, StartFailsAfterTenSecondsWhenTheOwnerDoesNotAnswer) {
    const Gate gate(START_GATE, channel);
    const auto started = std::chrono::steady_clock::now();

    const auto [code, printed] = installedCli(L"start --background");

    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_EQ(code, 1u) << printed;
    EXPECT_NE(printed.find("has not answered after 10 seconds"), std::string::npos) << printed;
    EXPECT_GE(elapsed, 9900ms);
    EXPECT_LT(elapsed, 15s);
    // Let the owner go on, so that the fixture can stop it.
    gate.open();
    EXPECT_TRUE(waitUntilOperating());
}

TEST_F(BackgroundOwnerTest, SavedSettingsSurviveOwnersAndAStartCommandsLimitAppliesToThatRunOnly) {
    saveHistoryBeyondACap();
    const auto startInBackground = [&](const std::wstring& options = L"") {
        EXPECT_EQ(installedCli(L"start --background" + options).first, 0u);
    };
    std::unique_ptr<ChildProcess> process;
    EXPECT_EQ(limitInUseAfter([&] {
        startInBackground();
        EXPECT_EQ(settings("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 512}}).at("maxDatabaseSizeMiB"),
            nlohmann::json({{"saved", 512}, {"inUse", 2048}, {"default", 2048}}));
        static_cast<void>(settings("trackProcessGroup", {{"name", "Cursor.exe"}}));
    }), 2048);

    EXPECT_EQ(limitInUseAfter([&] { startInBackground(L" --max-db-size-mib 64"); }), 64);
    EXPECT_EQ(limitInUseAfter([&] { startInBackground(); }), 512);
    EXPECT_EQ(limitInUseAfter([&] { process = startOwner(); }), 512);
    // As at sign-in, when nobody reads what it prints.
    EXPECT_EQ(limitInUseAfter([&] { process = std::make_unique<ChildProcess>(quote(backgroundExecutable)); }), 512);
    EXPECT_EQ(limitInUseAfter([&] {
        process = std::make_unique<ChildProcess>(quote(installation / "sentinel.exe") + L" start --max-db-size-mib 64", true);
    }), 64);

    startInBackground();
    ASSERT_TRUE(waitUntilOperating());
    EXPECT_EQ(countSavedTicks(), 150);
    EXPECT_EQ(settings("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 1}}), nlohmann::json::parse(R"({
        "maxDatabaseSizeMiB": {"saved": 1, "inUse": 512, "default": 2048}, "trackedProcessGroups": ["Cursor"]})"));
    ASSERT_EQ(installedCli(L"stop").first, 0u);
    startInBackground();
    ASSERT_TRUE(waitUntilOperating());
    // The saved limit is kept to, not only reported.
    EXPECT_LT(countSavedTicks(), 150);
}

TEST_F(BackgroundOwnerTest, TrackingAQuietGroupSavesItWithoutARestartOrANewGeneration) {
    // A copy of this size and idleness is never among the busiest: it only waits at a gate.
    const std::filesystem::path quiet = installation / "Quiet-Group.exe";
    std::filesystem::copy_file(executableDirectory() / "sentinel_test_background.exe", quiet);
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    ASSERT_TRUE(waitUntilOperating());
    const Gate gate(START_GATE, channel);
    const ChildProcess running(quote(quiet));
    const std::string ownerId = MonitoringClient(channel).read().ownerId;
    const auto isSaved = [&] {
        const MonitoringStatus status = MonitoringClient(channel).read();
        return std::ranges::any_of(status.snapshot->processes->groups,
            [](const auto& group) { return group.name == L"quiet-group.exe"; });
    };
    std::this_thread::sleep_for(2500ms);
    EXPECT_FALSE(isSaved());

    static_cast<void>(settings("trackProcessGroup", {{"name", "QUIET-GROUP.EXE"}}));

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!isSaved() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(50ms);
    EXPECT_TRUE(isSaved());
    const MonitoringStatus status = MonitoringClient(channel).read();
    EXPECT_EQ(status.ownerId, ownerId);
    EXPECT_EQ(status.generation, 1u);
}

TEST_F(BackgroundOwnerTest, DamagedSettingsFileIsReportedAndMonitoringStartsWithDefaults) {
    std::ofstream(directory / "settings.json") << R"({"formatVersion": 1, "maxDatabaseSizeMiB": 5)";

    ASSERT_EQ(installedCli(L"start --background").first, 0u);

    ASSERT_TRUE(waitUntilOperating());
    const MonitoringStatus status = MonitoringClient(channel).read();
    EXPECT_EQ(status.health.state, MonitoringState::Operating);
    const auto reported = std::ranges::find(status.diagnostics, "settings", &Diagnostic::source);
    ASSERT_NE(reported, status.diagnostics.end());
    EXPECT_NE(reported->message.find("settings.json is damaged"), std::string::npos) << reported->message;
    ASSERT_TRUE(status.health.lastFailure);
    EXPECT_EQ(status.health.lastFailure->source, "settings");
    // A second start, which is refused, does not report it again.
    EXPECT_EQ(installedCli(L"start --background").first, 1u);
    const std::string log = readFile(directory / "diagnostics.log");
    EXPECT_NE(log.find("settings.json is damaged"), std::string::npos);
    EXPECT_EQ(log.find("settings.json is damaged"), log.rfind("settings.json is damaged"));
    EXPECT_EQ(settings().at("maxDatabaseSizeMiB"), nlohmann::json({{"saved", nullptr}, {"inUse", 2048}, {"default", 2048}}));
}

/** Makes whoever opens `file` to read it wait until this goes. */
class HeldFile {
public:
    explicit HeldFile(const std::filesystem::path& file)
        : broken_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
          file_(CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
              OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr)) {
        operation_.hEvent = broken_.get();
        // Windows holds up an open that breaks this lock until its holder answers, which this never does.
        if (DeviceIoControl(file_.get(), FSCTL_REQUEST_OPLOCK_LEVEL_1, nullptr, 0, nullptr, 0, nullptr, &operation_) ||
            GetLastError() != ERROR_IO_PENDING) throw std::runtime_error("Cannot hold the file");
    }
    ~HeldFile() {
        file_.reset();
        WaitForSingleObject(broken_.get(), 5000);
    }
    HeldFile(const HeldFile&) = delete;
    HeldFile& operator=(const HeldFile&) = delete;
private:
    Handle broken_;
    OVERLAPPED operation_{};
    Handle file_;
};

TEST_F(BackgroundOwnerTest, OwnerReadsTheSettingsOnlyOnceNoOtherOwnerCanStillChangeThem) {
    std::ofstream(directory / "settings.json")
        << R"({"formatVersion": 1, "maxDatabaseSizeMiB": 512, "trackedProcessGroups": []})";
    const std::wstring ownership = L"Global\\Sentinel-" + currentUserSid() + L"-" + channel;
    std::unique_ptr<ChildProcess> owner;
    {
        const HeldFile settingsFile(directory / "settings.json");
        owner = std::make_unique<ChildProcess>(quote(backgroundExecutable));
        // The owner cannot get past reading the settings, so it is the only owner by then, or too late.
        bool isOwner = false;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!isOwner && std::chrono::steady_clock::now() < deadline) {
            isOwner = Handle(OpenMutexW(SYNCHRONIZE, FALSE, ownership.c_str())) != nullptr;
            std::this_thread::sleep_for(10ms);
        }
        EXPECT_TRUE(isOwner) << "It reads settings that an earlier owner may still change";
        EXPECT_THROW(static_cast<void>(MonitoringClient(channel).read()), NoOwnerError) << "The file was not held";
    }
    ASSERT_TRUE(waitUntilOperating());
    EXPECT_EQ(settings().at("maxDatabaseSizeMiB").at("inUse"), 512);
}

TEST_F(BackgroundOwnerTest, OwnerKilledWhileItSavesSettingsLeavesTheOldOrTheNewOnesWhole) {
    for (int round = 0; round < 8; ++round) {
        ASSERT_EQ(installedCli(L"start --background").first, 0u);
        const BackgroundOwner owner(channel);
        const std::uint64_t first = settings().at("maxDatabaseSizeMiB").at("inUse");
        EXPECT_EQ(MonitoringClient(channel).read().health.lastFailure, std::nullopt);
        std::atomic<std::uint64_t> answered{first};
        std::atomic<std::uint64_t> sent{first};
        std::thread changing([&] {
            try {
                while (true) {
                    const std::uint64_t next = ++sent;
                    if (!MonitoringClient(channel).request("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", next}}).result) return;
                    answered = next;
                }
            } catch (const ConnectionError&) {}
        });
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (answered == first && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(1ms);
        // At a different point of a later change in each round.
        std::this_thread::sleep_for(round * 3ms);
        owner.kill();
        changing.join();

        // Whole, and no older than the last change that was answered.
        const nlohmann::json kept = nlohmann::json::parse(readFile(directory / "settings.json"));
        EXPECT_GT(answered, first);
        EXPECT_GE(kept.at("maxDatabaseSizeMiB"), answered.load());
        EXPECT_LE(kept.at("maxDatabaseSizeMiB"), sent.load());
    }
}

/**
 * `sentinel autostart` with a registry location of this test's own in place of the user's
 * `Software\Microsoft\Windows\CurrentVersion`, so it never reads or writes the real sign-in entries.
 */
class AutostartTest : public BackgroundOwnerTest {
protected:
    const std::wstring registry = L"Software\\sentinel-" + channel;
    const std::wstring runKey = registry + L"\\Run";
    const std::wstring startupAppsKey = registry + L"\\Explorer\\StartupApproved\\Run";

    void SetUp() override {
        SetEnvironmentVariableW(L"SENTINEL_TEST_REGISTRY_KEY", registry.c_str());
        BackgroundOwnerTest::SetUp();
    }
    void TearDown() override {
        BackgroundOwnerTest::TearDown();
        SetEnvironmentVariableW(L"SENTINEL_TEST_REGISTRY_KEY", nullptr);
        RegDeleteTreeW(HKEY_CURRENT_USER, registry.c_str());
    }
    /** The command Windows would run at sign-in; empty when there is none. */
    [[nodiscard]] std::optional<std::wstring> registeredCommand() const {
        wchar_t value[1024]{};
        DWORD size = sizeof(value);
        const LSTATUS result = RegGetValueW(HKEY_CURRENT_USER, runKey.c_str(), L"Sentinel", RRF_RT_REG_SZ,
            nullptr, value, &size);
        if (result == ERROR_FILE_NOT_FOUND) return std::nullopt;
        EXPECT_EQ(result, ERROR_SUCCESS);
        return value;
    }
    /** Store the entry's Startup apps switch as Windows does: a state, then when it was turned off. */
    void setStartupAppsSwitch(const std::vector<BYTE>& value) const {
        ASSERT_EQ(RegSetKeyValueW(HKEY_CURRENT_USER, startupAppsKey.c_str(), L"Sentinel", REG_BINARY,
            value.data(), static_cast<DWORD>(value.size())), ERROR_SUCCESS);
    }
    [[nodiscard]] std::vector<BYTE> startupAppsSwitch() const {
        std::vector<BYTE> value(64);
        DWORD size = static_cast<DWORD>(value.size());
        if (RegGetValueW(HKEY_CURRENT_USER, startupAppsKey.c_str(), L"Sentinel", RRF_RT_REG_BINARY, nullptr,
                value.data(), &size) != ERROR_SUCCESS) return {};
        value.resize(size);
        return value;
    }
    /** What `sentinel autostart status` prints; it always succeeds. */
    [[nodiscard]] std::string status() const {
        const auto [code, printed] = installedCli(L"autostart status");
        EXPECT_EQ(code, 0u) << printed;
        return printed;
    }
    /** Run the registered command as Windows does at sign-in, with nothing to print to. */
    [[nodiscard]] std::unique_ptr<ChildProcess> signIn() const {
        const std::optional<std::wstring> command = registeredCommand();
        if (!command) throw std::runtime_error("Autostart is off");
        return std::make_unique<ChildProcess>(*command);
    }
    /** The diagnostics recorded in the data directory's current log. */
    [[nodiscard]] std::vector<nlohmann::json> diagnostics() const {
        std::ifstream log(directory / "diagnostics.log");
        std::vector<nlohmann::json> found;
        for (std::string line; std::getline(log, line);) found.push_back(nlohmann::json::parse(line));
        return found;
    }
    void registerCommand(const std::wstring& command) const { registerSignInCommand(registry, command); }
};

TEST_F(AutostartTest, EnableRegistersTheBackgroundExecutableAndDisableRemovesItLeavingTheSessionAlone) {
    const auto [code, printed] = installedCli(L"autostart enable");

    EXPECT_EQ(code, 0u) << printed;
    EXPECT_EQ(registeredCommand(), quote(backgroundExecutable));
    DWORD values{};
    HKEY opened{};
    ASSERT_EQ(RegOpenKeyExW(HKEY_CURRENT_USER, runKey.c_str(), 0, KEY_QUERY_VALUE, &opened), ERROR_SUCCESS);
    const std::unique_ptr<HKEY__, decltype(&RegCloseKey)> run(opened, &RegCloseKey);
    RegQueryInfoKeyW(run.get(), nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &values, nullptr, nullptr, nullptr,
        nullptr);
    EXPECT_EQ(values, 1u);
    EXPECT_THROW(static_cast<void>(MonitoringClient(channel).read()), ConnectionError);

    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    const BackgroundOwner owner(channel);
    const auto [disableCode, disabled] = installedCli(L"autostart disable");
    EXPECT_EQ(disableCode, 0u) << disabled;
    EXPECT_EQ(registeredCommand(), std::nullopt);
    EXPECT_FALSE(owner.hasExited());
}

TEST_F(AutostartTest, DisableSucceedsWhenThereIsNothingToRemove) {
    // Without the key, and then with the key but no value in it.
    const auto [code, printed] = installedCli(L"autostart disable");
    EXPECT_EQ(code, 0u) << printed;
    ASSERT_EQ(installedCli(L"autostart enable").first, 0u);
    EXPECT_EQ(installedCli(L"autostart disable").first, 0u);
    EXPECT_EQ(installedCli(L"autostart disable").first, 0u);
}

TEST_F(AutostartTest, EnableWithALimitHasTheRunningOwnerSaveItAndLeavesItOutOfTheCommand) {
    // From an earlier version, whose limit would override the saved one at sign-in.
    registerCommand(L"\"C:\\earlier\\sentinel-background.exe\" --max-db-size-mib 256");
    ASSERT_EQ(installedCli(L"start --background").first, 0u);

    const auto [code, printed] = installedCli(L"autostart enable --max-db-size-mib 512");

    EXPECT_EQ(code, 0u) << printed;
    EXPECT_NE(printed.find("512 MiB"), std::string::npos) << printed;
    EXPECT_EQ(registeredCommand(), quote(backgroundExecutable));
    EXPECT_EQ(settings().at("maxDatabaseSizeMiB"), nlohmann::json({{"saved", 512}, {"inUse", 2048}, {"default", 2048}}));
    EXPECT_EQ(installedCli(L"stop").first, 0u);
    std::unique_ptr<ChildProcess> started;
    EXPECT_EQ(limitInUseAfter([&] { started = signIn(); }), 512);
}

TEST_F(AutostartTest, EnableWithALimitButNoOwnerIsRefusedWithoutAnyChangeAndWithoutALimitStillWorks) {
    const auto expectRefused = [&](const std::optional<std::wstring>& command) {
        const auto [code, printed] = installedCli(L"autostart enable --max-db-size-mib 512");
        EXPECT_EQ(code, 1u) << printed;
        EXPECT_NE(printed.find("start --background"), std::string::npos) << printed;
        EXPECT_EQ(registeredCommand(), command);
        EXPECT_FALSE(std::filesystem::exists(directory / "settings.json"));
    };
    expectRefused(std::nullopt);

    ASSERT_EQ(installedCli(L"autostart enable").first, 0u);
    EXPECT_EQ(registeredCommand(), quote(backgroundExecutable));
    expectRefused(quote(backgroundExecutable));
    registerCommand(quote(backgroundExecutable) + L" --max-db-size-mib 64");
    expectRefused(quote(backgroundExecutable) + L" --max-db-size-mib 64");
}

TEST_F(AutostartTest, EnableWithALimitChangesNothingWhenTheOwnerCannotSaveItOrTheEntryCannotBeMade) {
    registerCommand(L"earlier");
    {
        const ScriptedOwner tooOld(channel, R"({"protocol":2,"error":{"kind":"UnknownMethod","message":"Unknown method"}})");
        const auto [code, printed] = installedCli(L"autostart enable --max-db-size-mib 512");
        EXPECT_EQ(code, 1u) << printed;
        EXPECT_NE(printed.find("too old"), std::string::npos) << printed;
        EXPECT_EQ(registeredCommand(), L"earlier");
    }
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    std::filesystem::rename(backgroundExecutable, installation / "moved.exe");
    const auto [code, printed] = installedCli(L"autostart enable --max-db-size-mib 512");
    EXPECT_EQ(code, 1u) << printed;
    EXPECT_NE(printed.find("sentinel-background.exe is missing"), std::string::npos) << printed;
    EXPECT_EQ(registeredCommand(), L"earlier");
    EXPECT_EQ(settings().at("maxDatabaseSizeMiB").at("saved"), nullptr);
}

TEST_F(AutostartTest, EnableSaysTheLimitWasSavedWhenTheEntryCannotThenBeChanged) {
    const std::wstring earlier = L"\"C:\\earlier\\sentinel-background.exe\" --max-db-size-mib 64";
    registerCommand(earlier);
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    const ReadOnlySignInEntry entry(registry);

    const auto [code, printed] = installedCli(L"autostart enable --max-db-size-mib 512");

    EXPECT_EQ(code, 1u) << printed;
    EXPECT_NE(printed.find("The limit was saved"), std::string::npos) << printed;
    EXPECT_NE(printed.find("sign-in entry was not updated"), std::string::npos) << printed;
    EXPECT_NE(printed.find("Cannot write the autostart entry"), std::string::npos) << printed;
    EXPECT_EQ(registeredCommand(), earlier);
    EXPECT_EQ(settings().at("maxDatabaseSizeMiB").at("saved"), 512);
}

TEST_F(AutostartTest, QueryThatChangesTheLimitRemovesOneFromTheSignInEntryAndARefusedOrFailedOneDoesNot) {
    const std::wstring path = L"\"C:\\another folder\\sentinel-background.exe\"";
    const std::wstring withLimit = path + L" --max-db-size-mib 64";
    registerCommand(withLimit);
    const auto setLimit = [&](int mebibytes) {
        return installedCli(L"query setMaxDatabaseSize --params " + jsonArgument({{"maxDatabaseSizeMiB", mebibytes}}));
    };
    EXPECT_EQ(setLimit(512).first, 1u) << "No owner is running";
    EXPECT_EQ(registeredCommand(), withLimit);
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    EXPECT_EQ(setLimit(0).first, 2u) << "The owner refuses it";
    EXPECT_EQ(installedCli(L"query settings").first, 0u);
    EXPECT_EQ(registeredCommand(), withLimit);

    const auto [code, printed] = setLimit(512);

    EXPECT_EQ(code, 0u) << printed;
    EXPECT_EQ(nlohmann::json::parse(printed).at("result"), settings());
    EXPECT_EQ(settings().at("maxDatabaseSizeMiB").at("saved"), 512);
    EXPECT_EQ(registeredCommand(), path);
}

TEST_F(AutostartTest, QueryThatSavesTheLimitButCannotRemoveOneFromTheSignInEntrySaysSoAndFails) {
    const std::wstring withLimit = quote(backgroundExecutable) + L" --max-db-size-mib 64";
    registerCommand(withLimit);
    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    const ReadOnlySignInEntry entry(registry);

    const auto [code, printed] = installedCli(L"query setMaxDatabaseSize --params " +
        jsonArgument({{"maxDatabaseSizeMiB", 512}}));

    EXPECT_EQ(code, 1u) << printed;
    EXPECT_NE(printed.find("The limit was saved"), std::string::npos) << printed;
    EXPECT_NE(printed.find("sign-in entry was not updated"), std::string::npos) << printed;
    EXPECT_EQ(registeredCommand(), withLimit);
    EXPECT_EQ(settings().at("maxDatabaseSizeMiB").at("saved"), 512);
}

TEST_F(AutostartTest, EnableAgainReplacesTheCommandButKeepsTheLimitOfAnEarlierVersion) {
    registerCommand(L"\"C:\\earlier\\sentinel-background.exe\" --max-db-size-mib 512");
    const auto [code, printed] = installedCli(L"autostart enable");
    EXPECT_EQ(code, 0u) << printed;
    EXPECT_NE(printed.find("512 MiB"), std::string::npos) << printed;
    EXPECT_EQ(registeredCommand(), quote(backgroundExecutable) + L" --max-db-size-mib 512");

    // Anything else is not a limit that works, so it goes.
    for (const std::wstring& options : {L" --max-db-size-mib 0", L" --max-db-size-mib", L" --unknown 5", L""}) {
        registerCommand(L"\"C:\\earlier\\sentinel-background.exe\"" + options);
        ASSERT_EQ(installedCli(L"autostart enable").first, 0u);
        EXPECT_EQ(registeredCommand(), quote(backgroundExecutable)) << options;
    }
}

TEST_F(AutostartTest, EnableChangesNothingWhenItIsRefused) {
    registerCommand(L"\"C:\\earlier\\sentinel-background.exe\"");
    const auto expectRefused = [&](const std::wstring& arguments, const std::string& reason) {
        const auto [code, printed] = installedCli(L"autostart " + arguments);
        EXPECT_EQ(code, 1u) << printed;
        EXPECT_NE(printed.find(reason), std::string::npos) << printed;
        EXPECT_EQ(registeredCommand(), L"\"C:\\earlier\\sentinel-background.exe\"");
    };

    for (const std::wstring& cap : {L"0", L"-1", L"abc", L"5x", L"99999999999999999999"}) {
        expectRefused(L"enable --max-db-size-mib " + cap, "Sentinel: ");
    }
    for (const std::wstring& arguments : {L"enable --max-db-size-mib", L"enable --unknown", L"disable now",
             L"enable --max-db-size-mib 1 --max-db-size-mib 1", L"status now", L"", L"other"}) {
        expectRefused(arguments, "Usage:");
    }
    std::filesystem::remove(backgroundExecutable);
    expectRefused(L"enable", "sentinel-background.exe is missing");
}

TEST_F(AutostartTest, EnableRefusesACommandLongerThanTheTwoHundredSixtyCharactersWindowsAllows) {
    // The quoted path comes to exactly 260 characters in the first folder.
    const std::size_t folderLength = 260 - std::wstring(L"\"\\sentinel-background.exe\"").size();
    const std::wstring parent = (directory / L"").wstring();
    ASSERT_LT(parent.size(), folderLength);
    const std::filesystem::path fits = parent + std::wstring(folderLength - parent.size(), L'a');
    const std::filesystem::path tooLong = fits.wstring() + L"a";
    for (const auto& folder : {fits, tooLong}) {
        std::filesystem::create_directory(folder);
        std::filesystem::copy_file(executableDirectory() / "sentinel_test_cli.exe", folder / "sentinel.exe");
        std::ofstream(folder / "sentinel-background.exe") << "only its presence matters";
    }
    const auto enableFrom = [&](const std::filesystem::path& folder) {
        return runCliPrinting(L"autostart enable", directory / "output.txt", folder / "sentinel.exe");
    };

    const auto [code, printed] = enableFrom(fits);
    EXPECT_EQ(code, 0u) << printed;
    ASSERT_TRUE(registeredCommand());
    EXPECT_EQ(registeredCommand()->size(), 260u);

    const auto [longCode, refused] = enableFrom(tooLong);
    EXPECT_EQ(longCode, 1u) << refused;
    EXPECT_NE(refused.find("260"), std::string::npos) << refused;
    EXPECT_EQ(registeredCommand(), quote(fits / "sentinel-background.exe"));
}

TEST_F(AutostartTest, StatusSaysWhetherAutostartIsOnWithItsCommandAndWhetherTheExecutableExists) {
    EXPECT_EQ(status(), "Autostart: off\r\n");

    // As an earlier version registered it.
    registerCommand(quote(backgroundExecutable) + L" --max-db-size-mib 512");
    const std::string command = "\"" + sentinel::text::toUtf8(backgroundExecutable.wstring()) + "\" --max-db-size-mib 512";
    EXPECT_EQ(status(), "Autostart: on\r\nCommand: " + command + "\r\nExecutable: found\r\nStartup apps: on\r\n");

    std::filesystem::remove(backgroundExecutable);
    const std::string missing = status();
    EXPECT_NE(missing.find("Autostart: on, but monitoring will not start at sign-in"), std::string::npos) << missing;
    EXPECT_NE(missing.find("Command: " + command), std::string::npos) << missing;
    EXPECT_NE(missing.find("Executable: missing"), std::string::npos) << missing;

    ASSERT_EQ(installedCli(L"autostart disable").first, 0u);
    EXPECT_EQ(status(), "Autostart: off\r\n");
}

TEST_F(AutostartTest, StatusReportsAnEntryWithNoCommand) {
    registerCommand(L"");
    const std::string printed = status();
    EXPECT_NE(printed.find("Executable: missing"), std::string::npos) << printed;
}

TEST_F(AutostartTest, StatusAndEnableSayWhenStartupAppsHasTheEntryOffAndNeverChangeThatSwitch) {
    // As Task Manager stores an entry turned off, with the time it was. The first is from Windows 10.0.26300.
    const std::vector<std::vector<BYTE>> offValues{{1, 0, 0, 0, 0x69, 0xC6, 0xED, 0x00, 0x64, 0x99, 0xDD, 0x01},
        {3, 0, 0, 0, 0x10, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0x01},
        {7, 0, 0, 0, 0x10, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0x01}};
    for (const std::vector<BYTE>& off : offValues) {
        SCOPED_TRACE("state " + std::to_string(off[0]));
        ASSERT_EQ(installedCli(L"autostart enable").first, 0u);
        setStartupAppsSwitch(off);

        const std::string printed = status();
        EXPECT_NE(printed.find("Autostart: on, but monitoring will not start at sign-in"), std::string::npos) << printed;
        EXPECT_NE(printed.find("Startup apps: off"), std::string::npos) << printed;
        EXPECT_NE(printed.find("Task Manager"), std::string::npos) << printed;

        registerCommand(L"earlier");
        const auto [code, enabled] = installedCli(L"autostart enable");
        EXPECT_EQ(code, 0u) << enabled;
        EXPECT_EQ(registeredCommand(), quote(backgroundExecutable));
        EXPECT_NE(enabled.find("turn it back on in Task Manager"), std::string::npos) << enabled;
        EXPECT_EQ(enabled.find("Autostart is on"), std::string::npos) << enabled;

        EXPECT_EQ(installedCli(L"autostart disable").first, 0u);
        EXPECT_EQ(startupAppsSwitch(), off);
    }
}

TEST_F(AutostartTest, StatusAndEnableSayWhenStartupAppsHasTheEntryBackOnAndNeverChangeThatSwitch) {
    ASSERT_EQ(installedCli(L"autostart enable").first, 0u);
    // As Windows stores an entry turned back on. State 0 is from Windows 10.0.26300.
    for (const BYTE state : {BYTE{0}, BYTE{2}, BYTE{6}}) {
        SCOPED_TRACE("state " + std::to_string(state));
        const std::vector<BYTE> on{state, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        setStartupAppsSwitch(on);

        const std::string printed = status();
        EXPECT_NE(printed.find("Autostart: on\r\n"), std::string::npos) << printed;
        EXPECT_NE(printed.find("Startup apps: on"), std::string::npos) << printed;

        const auto [code, enabled] = installedCli(L"autostart enable");
        EXPECT_EQ(code, 0u) << enabled;
        EXPECT_NE(enabled.find("Autostart is on"), std::string::npos) << enabled;
        EXPECT_EQ(startupAppsSwitch(), on);
    }
}

TEST_F(AutostartTest, StatusReportsAStartupAppsValueItDoesNotRecogniseAsUnknown) {
    ASSERT_EQ(installedCli(L"autostart enable").first, 0u);
    const std::vector<std::vector<BYTE>> unknowns{{}, {3}, {8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {3, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}};
    for (const std::vector<BYTE>& value : unknowns) {
        setStartupAppsSwitch(value);
        const std::string printed = status();
        EXPECT_NE(printed.find("Autostart: on, but monitoring may not start at sign-in"), std::string::npos) << printed;
        EXPECT_NE(printed.find("Startup apps: unknown"), std::string::npos) << printed;
        const auto [code, enabled] = installedCli(L"autostart enable");
        EXPECT_EQ(code, 0u) << enabled;
        EXPECT_NE(enabled.find("check Startup apps in Task Manager"), std::string::npos) << enabled;
        EXPECT_EQ(startupAppsSwitch(), value);
    }
    const DWORD number = 3;
    ASSERT_EQ(RegSetKeyValueW(HKEY_CURRENT_USER, startupAppsKey.c_str(), L"Sentinel", REG_DWORD, &number,
        sizeof(number)), ERROR_SUCCESS);
    EXPECT_NE(status().find("Startup apps: unknown"), std::string::npos);
}

/** Takes the channel's endpoint without being an owner, so that a real owner cannot create its own. */
class OccupiedEndpoint {
public:
    explicit OccupiedEndpoint(const std::wstring& channel)
        : pipe_(CreateNamedPipeW(pipeName(channel).c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
              PIPE_TYPE_BYTE | PIPE_WAIT, 1, 0, 0, 0, nullptr)) {
        if (pipe_ == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot take the endpoint");
    }
    ~OccupiedEndpoint() { CloseHandle(pipe_); }
    OccupiedEndpoint(const OccupiedEndpoint&) = delete;
    OccupiedEndpoint& operator=(const OccupiedEndpoint&) = delete;
private:
    HANDLE pipe_;
};

TEST_F(AutostartTest, TheRegisteredCommandStartsAnOwnerThatStopsWithSentinelStopAndALimitItContainsKeepsWorking) {
    saveHistoryBeyondACap();
    const auto countTicksAfterSignIn = [&] {
        const auto started = signIn();
        // Retention runs before the first save, so by then the cap has taken effect.
        EXPECT_TRUE(waitUntilOperating());
        const BackgroundOwner owner(channel);
        EXPECT_EQ(owner.getId(), started->getId());
        for (const HWND window : owner.windows()) EXPECT_FALSE(IsWindowVisible(window));
        const int count = countSavedTicks();
        EXPECT_EQ(installedCli(L"stop").first, 0u);
        EXPECT_EQ(started->wait(), 0u);
        return count;
    };

    ASSERT_EQ(installedCli(L"autostart enable").first, 0u);
    EXPECT_EQ(countTicksAfterSignIn(), 150);
    registerCommand(quote(backgroundExecutable) + L" --max-db-size-mib 1");
    const int capped = countTicksAfterSignIn();
    EXPECT_GE(capped, 0);
    EXPECT_LT(capped, 150);
}

TEST_F(AutostartTest, AFailedStartAtSignInIsLoggedAndReportedUntilAnOwnerStarts) {
    ASSERT_EQ(installedCli(L"autostart enable").first, 0u);
    EXPECT_EQ(status().find("Latest autostart failure"), std::string::npos);
    {
        const OccupiedEndpoint occupied(channel);
        // It ends by itself, so it shows nothing that waits for the user.
        EXPECT_EQ(signIn()->wait(), 1u);
    }
    ASSERT_EQ(diagnostics().size(), 1u);
    const nlohmann::json failure = diagnostics().front();
    EXPECT_EQ(failure.at("source"), "autostart");
    EXPECT_EQ(failure.at("operation"), "start");
    const std::string reason = failure.at("message");
    EXPECT_NE(reason.find("monitoring pipe"), std::string::npos) << reason;
    const std::string printed = status();
    EXPECT_NE(printed.find("Latest autostart failure: 20"), std::string::npos) << printed;
    EXPECT_NE(printed.find(reason), std::string::npos) << printed;

    // A later one takes its place, and turning autostart off does not hide it.
    registerCommand(quote(backgroundExecutable) + L" --max-db-size-mib 0");
    EXPECT_EQ(signIn()->wait(), 1u);
    ASSERT_EQ(installedCli(L"autostart disable").first, 0u);
    const std::string latest = status();
    EXPECT_NE(latest.find("Autostart: off"), std::string::npos) << latest;
    EXPECT_NE(latest.find("Invalid database size limit"), std::string::npos) << latest;
    EXPECT_EQ(latest.find(reason), std::string::npos) << latest;

    ASSERT_EQ(installedCli(L"start --background").first, 0u);
    ASSERT_TRUE(waitUntilOperating());
    EXPECT_EQ(status(), "Autostart: off\r\n");
    ASSERT_EQ(installedCli(L"stop").first, 0u);
    EXPECT_EQ(status(), "Autostart: off\r\n");
}

TEST_F(AutostartTest, FindingAnOwnerRunningAtSignInIsNotAFailure) {
    ASSERT_EQ(installedCli(L"autostart enable").first, 0u);
    const auto owner = startOwner();

    EXPECT_EQ(signIn()->wait(), 0u);
    const auto [code, printed] = runCliPrinting(L"", directory / "direct-output.txt", backgroundExecutable);

    EXPECT_EQ(code, 0u);
    EXPECT_EQ(printed, "");
    EXPECT_FALSE(owner->hasExited());
    for (const nlohmann::json& diagnostic : diagnostics()) EXPECT_NE(diagnostic.at("source"), "autostart");
    EXPECT_EQ(status().find("Latest autostart failure"), std::string::npos);
    EXPECT_EQ(installedCli(L"stop").first, 0u);
}

TEST_F(AutostartTest, AFailedStartByCommandIsReportedThereAndIsNotAnAutostartFailure) {
    const OccupiedEndpoint occupied(channel);
    const auto [code, printed] = installedCli(L"start --background");
    EXPECT_EQ(code, 1u) << printed;
    EXPECT_NE(printed.find("monitoring pipe"), std::string::npos) << printed;
    EXPECT_EQ(status(), "Autostart: off\r\n");
}

TEST_F(AutostartTest, StatusFindsAFailureInARotatedLogAndSkipsLinesItCannotRead) {
    const auto line = [](const char* source, const char* message) {
        return nlohmann::json{{"utcMs", 1'790'000'000'000}, {"source", source}, {"operation", "start"},
            {"generation", 0}, {"code", nullptr}, {"message", message}}.dump() + "\n";
    };
    std::ofstream(directory / "diagnostics.log.2") << line("autostart", "an old failure") << line("owner", "started");
    EXPECT_EQ(status(), "Autostart: off\r\n");

    std::ofstream(directory / "diagnostics.log.1") << line("autostart", "the latest failure");
    std::ofstream(directory / "diagnostics.log") << line("power", "unrelated") << "{\"utcMs\":1\n[]\n{}\n";
    EXPECT_EQ(status(), "Autostart: off\r\nLatest autostart failure: 2026-09-21T14:13:20.000Z the latest failure\r\n");

    std::ofstream(directory / "diagnostics.log", std::ios::app) << line("owner", "started");
    EXPECT_EQ(status(), "Autostart: off\r\n");
}

TEST_F(AutostartTest, StatusStillReportsTheEntryWhenTheDiagnosticLogCannotBeRead) {
    ASSERT_EQ(installedCli(L"autostart enable").first, 0u);
    const std::string entry = status();
    // Windows denies access to a folder opened as a file.
    std::filesystem::create_directory(directory / "diagnostics.log");

    const auto [code, printed] = installedCli(L"autostart status");

    EXPECT_EQ(code, 1u) << printed;
    EXPECT_TRUE(printed.starts_with(entry + "Sentinel: Cannot read the diagnostic log")) << printed;
}

TEST_F(MonitoringTest, StopGivesUpAtItsDeadlineWhetherTheOwnerIsBusyOrNeverAnswers) {
    const std::wstring name = pipeName(channel);
    const HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1,
        4096, 4096, 0, nullptr);
    ASSERT_NE(pipe, INVALID_HANDLE_VALUE);
    const auto timeStop = [&] {
        const auto started = std::chrono::steady_clock::now();
        EXPECT_THROW(static_cast<void>(MonitoringClient(channel).stopOwner(300ms)), ConnectionError);
        return std::chrono::steady_clock::now() - started;
    };

    // The endpoint takes the request and never answers it.
    EXPECT_LT(timeStop(), 1500ms);
    // Its only instance still belongs to the client that has left.
    EXPECT_LT(timeStop(), 1500ms);
    CloseHandle(pipe);
}

TEST_F(MonitoringTest, OwnerAnswersStopBeforeItBeginsToStop) {
    Monitor monitor({}, directory / "diagnostics.log", inputs());
    std::promise<void> stopRequested;
    auto stopping = stopRequested.get_future();
    MonitoringOwner owner([&] { return monitor.read(); }, channel, {}, [&] { stopRequested.set_value(); });
    const std::wstring name = pipeName(channel);
    const HANDLE pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    ASSERT_NE(pipe, INVALID_HANDLE_VALUE);
    std::string request = R"({"protocol":2,"method":"stop"})";
    std::uint32_t size = static_cast<std::uint32_t>(request.size());
    DWORD transferred{};
    ASSERT_TRUE(WriteFile(pipe, &size, sizeof(size), &transferred, nullptr));
    ASSERT_TRUE(WriteFile(pipe, request.data(), size, &transferred, nullptr));

    // The client holds back its acknowledgement, and the owner does not stop while the answer is unread.
    EXPECT_EQ(stopping.wait_for(300ms), std::future_status::timeout);
    ASSERT_TRUE(ReadFile(pipe, &size, sizeof(size), &transferred, nullptr));
    std::string response(size, '\0');
    ASSERT_TRUE(ReadFile(pipe, response.data(), size, &transferred, nullptr));
    EXPECT_EQ(nlohmann::json::parse(response), nlohmann::json::parse(R"({"protocol":2,"result":{}})"));
    const std::byte acknowledgement{};
    ASSERT_TRUE(WriteFile(pipe, &acknowledgement, 1, &transferred, nullptr));
    EXPECT_EQ(stopping.wait_for(5s), std::future_status::ready);
    CloseHandle(pipe);
}

TEST_F(MonitoringTest, StopIsRefusedWithParametersAndIsUnknownToAnOwnerThatCannotStop) {
    std::atomic<int> stops{0};
    {
        MonitoringOwner owner([] { return MonitoringStatus{}; }, channel, {}, [&] { ++stops; });
        const Response refused = MonitoringClient(channel).request("stop", {{"force", true}});
        ASSERT_TRUE(refused.error) << refused.raw;
        EXPECT_EQ(refused.error->kind, ErrorKind::InvalidParams);
    }
    EXPECT_EQ(stops, 0);
    MonitoringOwner owner([] { return MonitoringStatus{}; }, channel);
    const Response unknown = MonitoringClient(channel).request("stop");
    ASSERT_TRUE(unknown.error) << unknown.raw;
    EXPECT_EQ(unknown.error->kind, ErrorKind::UnknownMethod);
}

}  // namespace
