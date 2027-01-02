#include "sentinel/mcp/server.h"
#include "sentinel/monitoring/history.h"
#include "monitoring/runtime_inputs.h"
#include "database_query.h"
#include "test_support.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using nlohmann::json;
using sentinel::mcp::Server;
using sentinel::monitoring::MonitoringClient;

namespace {

/** Records every line the server writes, and waits for the reply to one request. */
class WrittenLines {
public:
    void write(const std::string& line) {
        const std::lock_guard lock(mutex_);
        lines_.push_back(line);
        written_.notify_all();
    }
    /** The reply to request `id`, waiting up to 10 seconds for it; null if none came. */
    [[nodiscard]] json awaitReply(const json& id) {
        std::unique_lock lock(mutex_);
        json reply;
        written_.wait_for(lock, 10s, [&] { return (reply = find(id)) != nullptr; });
        return reply;
    }
    /** Whether a reply to `id` arrives within `wait`. */
    [[nodiscard]] bool hasReply(const json& id, std::chrono::milliseconds wait = 0ms) {
        std::unique_lock lock(mutex_);
        return written_.wait_for(lock, wait, [&] { return find(id) != nullptr; });
    }
    [[nodiscard]] std::vector<std::string> lines() {
        const std::lock_guard lock(mutex_);
        return lines_;
    }
private:
    [[nodiscard]] json find(const json& id) const {
        for (const std::string& line : lines_) {
            const json message = json::parse(line, nullptr, false);
            if (message.is_object() && message.contains("id") && message.at("id") == id &&
                    (message.contains("result") || message.contains("error"))) return message;
        }
        return nullptr;
    }
    std::mutex mutex_;
    std::condition_variable written_;
    std::vector<std::string> lines_;
};

namespace detail = sentinel::monitoring::detail;

/** 2026-12-09T10:15:30.250Z, when the test owner saves its tick. */
constexpr std::int64_t TICK_UTC_MS = 1'796'811'330'250;
/** 2026-12-09T10:16:00Z, what the adapter's own clock reads. */
constexpr std::int64_t ADAPTER_NOW_UTC_MS = 1'796'811'360'000;

[[nodiscard]] std::chrono::system_clock::time_point utc(std::int64_t milliseconds) {
    return std::chrono::system_clock::time_point{std::chrono::milliseconds(milliseconds)};
}

/** Persist through the production engine; only collection is replaced with a controlled pass. */
struct ControlledCollection final : detail::MonitoringEngine {
    std::unique_ptr<detail::MonitoringEngine> production;
    detail::SamplingPass pass;
    ControlledCollection(std::unique_ptr<detail::MonitoringEngine> engine, detail::SamplingPass input)
        : production(std::move(engine)), pass(std::move(input)) {}
    detail::SamplingPass collect() override { return pass; }
    sentinel::storage::WriteResult save(const detail::PendingTick& tick) override { return production->save(tick); }
    void applyRetention(std::chrono::system_clock::time_point time) override { production->applyRetention(time); }
    [[nodiscard]] bool maintainHistory(std::chrono::system_clock::time_point time, const std::function<bool()>& shouldStop) override {
        return production->maintainHistory(time, shouldStop);
    }
    void recordOwnerStart(std::chrono::system_clock::time_point time) override { production->recordOwnerStart(time); }
    void recordCleanStop(std::chrono::system_clock::time_point time) override { production->recordCleanStop(time); }
};

/**
 * A real monitoring owner on `channel`, saving one controlled sampling pass at TICK_UTC_MS to a
 * SQLite database in `directory`. `beforeStatus` runs on the owner's pipe thread before each
 * `status` answer.
 */
class TestOwner {
public:
    TestOwner(const std::wstring& channel, const std::filesystem::path& directory, detail::SamplingPass pass,
        std::function<void()> beforeStatus = {})
        : beforeStatus_(std::move(beforeStatus)),
          monitor_({}, directory / "diagnostics.log", detail::RuntimeInputs{
              .createEngine = [pass, database = directory / "sentinel.db"] {
                  return std::make_unique<ControlledCollection>(
                      detail::createWindowsEngine({}, database), pass);
              },
              .steadyNow = [] { return std::chrono::steady_clock::time_point{}; },
              .utcNow = [] { return utc(TICK_UTC_MS); },
              .subscribePower = [](detail::PowerHandler) { return detail::PowerSubscription{}; },
              .awakeNow = [] { return std::chrono::steady_clock::time_point{}; }}),
          owner_([this] {
              if (beforeStatus_) beforeStatus_();
              return monitor_.read();
          }, channel) {
        monitor_.poll();
    }
private:
    std::function<void()> beforeStatus_;
    sentinel::monitoring::Monitor monitor_;
    sentinel::monitoring::MonitoringOwner owner_;
};

/** Holds an owner's `status` answers until released, and reports when one is being held. */
class StatusGate {
public:
    ~StatusGate() { release(); }
    /** Runs on the owner's pipe thread: wait, at most 10 seconds, until released. */
    void hold() {
        std::unique_lock lock(mutex_);
        ++held_;
        changed_.notify_all();
        changed_.wait_for(lock, 10s, [this] { return isReleased_; });
    }
    /** Wait until `count` answers have been held at once or in turn. */
    [[nodiscard]] bool awaitHeld(int count) {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, 10s, [&] { return held_ >= count; });
    }
    void release() {
        const std::lock_guard lock(mutex_);
        isReleased_ = true;
        changed_.notify_all();
    }
private:
    std::mutex mutex_;
    std::condition_variable changed_;
    int held_{0};
    bool isReleased_{false};
};

/** A pass with system telemetry and no process telemetry, attempted at TICK_UTC_MS. */
[[nodiscard]] detail::SamplingPass typicalPass() {
    detail::SamplingPass pass;
    pass.system.sample = sentinel::telemetry::SystemSample{.cpuUsagePercent = 42, .memoryUsedBytes = 73,
        .memoryAvailableBytes = 27, .utcTimestamp = utc(TICK_UTC_MS)};
    pass.system.report.attemptedAt = utc(TICK_UTC_MS);
    pass.processes.report.attemptedAt = utc(TICK_UTC_MS);
    return pass;
}

/** 2026-12-09T10:00:00Z: second 0 of the history the history tests save. */
constexpr std::int64_t HISTORY_START_UTC_MS = 1'796'810'400'000;

/** The time `second` seconds into the saved history. */
[[nodiscard]] std::chrono::system_clock::time_point historyUtc(std::chrono::milliseconds second) {
    return utc(HISTORY_START_UTC_MS + second.count());
}

using sentinel::detection::EventState;
using sentinel::detection::EventType;

/** One anomaly saved in its own tick, occurring and observed `second` seconds into the history. */
struct SavedAnomaly {
    int second{};
    EventType type{};
    EventState state{};
    double value{};
    /** The process groups captured with it; none means process collection failed. */
    std::vector<std::wstring> groups;
};

void saveAnomalies(const std::filesystem::path& database, const std::vector<SavedAnomaly>& anomalies) {
    sentinel::storage::SQLiteStore store(database);
    for (const SavedAnomaly& item : anomalies) {
        const std::chrono::steady_clock::time_point steady{std::chrono::seconds(item.second)};
        const auto time = historyUtc(std::chrono::seconds(item.second));
        sentinel::attribution::AnomalyEvent event;
        event.detection = {.type = item.type, .state = item.state, .timestamp = steady, .value = item.value,
            .occurredAtUtc = time};
        event.observedAt = {steady, time};
        if (!item.groups.empty()) {
            event.processContext = sentinel::attribution::ProcessContext{.sampledAt = {steady, time}};
            for (const std::wstring& name : item.groups) {
                event.processContext->groups.push_back({.name = name, .cpuUsagePercent = 10.0,
                    .workingSetBytes = 1000, .privateBytes = 500, .processCount = 2, .measuredProcessCount = 1});
            }
        }
        store.writeTick(time, sentinel::telemetry::SystemSample{.cpuUsagePercent = item.value,
            .memoryUsedBytes = 73, .memoryAvailableBytes = 27, .utcTimestamp = time}, std::nullopt, {event});
    }
}

/**
 * A real monitoring owner on `channel` that answers status and history queries from the SQLite
 * database in `directory`. Its sampling passes run only when the test calls `passAt`, with its
 * clocks at that second of the history; the test can also refuse its saves and deliver power
 * notifications, as Windows would on suspend and resume.
 */
class HistoryOwner {
public:
    HistoryOwner(const std::wstring& channel, const std::filesystem::path& directory)
        : database_(directory / "sentinel.db"),
          monitor_({}, directory / "diagnostics.log", detail::RuntimeInputs{
              .createEngine = [this] { return std::make_unique<Engine>(*this); },
              .steadyNow = [this] { return std::chrono::steady_clock::time_point{now_}; },
              .utcNow = [this] { return historyUtc(now_); },
              .subscribePower = [this](detail::PowerHandler handler) {
                  notifyPower_ = std::move(handler);
                  return detail::PowerSubscription{};
              },
              .awakeNow = [this] { return std::chrono::steady_clock::time_point{now_}; }}),
          history_(database_, [this] { return monitor_.read().health.state; }, 1s),
          owner_([this] { return monitor_.read(); }, channel,
              [this](const std::string& method, const json& params) { return history_.answer(method, params); }) {}

    /** Run one sampling pass `second` seconds into the history, saving it unless saves are refused. */
    void passAt(std::chrono::seconds second) {
        now_ = second;
        monitor_.poll();
    }
    /** Windows announces a suspend `second` seconds into the history; no pass runs until it resumes. */
    void suspendAt(std::chrono::seconds second) {
        now_ = second;
        notifyPower_(detail::PowerEvent::Suspend);
    }
    void resumeAt(std::chrono::seconds second) {
        now_ = second;
        notifyPower_(detail::PowerEvent::Resume);
    }
    /** While true, every save fails, so the owner begins recovery. */
    bool refusesSaves{false};

private:
    /** Persist through the production engine; collection measures 42% CPU at the current second. */
    struct Engine final : detail::MonitoringEngine {
        HistoryOwner& owner;
        std::unique_ptr<detail::MonitoringEngine> production;
        explicit Engine(HistoryOwner& value)
            : owner(value), production(detail::createWindowsEngine({}, value.database_)) {}
        detail::SamplingPass collect() override {
            detail::SamplingPass pass;
            pass.system.sample = sentinel::telemetry::SystemSample{
                .timestamp = std::chrono::steady_clock::time_point{owner.now_}, .cpuUsagePercent = 42,
                .memoryUsedBytes = 73, .memoryAvailableBytes = 27, .utcTimestamp = historyUtc(owner.now_)};
            pass.system.report.attemptedAt = historyUtc(owner.now_);
            pass.processes.report.attemptedAt = historyUtc(owner.now_);
            return pass;
        }
        sentinel::storage::WriteResult save(const detail::PendingTick& tick) override {
            if (owner.refusesSaves) return {sentinel::storage::CommitOutcome::Uncommitted, "disk unavailable"};
            return production->save(tick);
        }
        void applyRetention(std::chrono::system_clock::time_point time) override { production->applyRetention(time); }
        [[nodiscard]] bool maintainHistory(std::chrono::system_clock::time_point time, const std::function<bool()>& shouldStop) override {
            return production->maintainHistory(time, shouldStop);
        }
        void recordOwnerStart(std::chrono::system_clock::time_point time) override { production->recordOwnerStart(time); }
        void recordCleanStop(std::chrono::system_clock::time_point time) override { production->recordCleanStop(time); }
    };

    std::filesystem::path database_;
    std::chrono::seconds now_{};
    detail::PowerHandler notifyPower_;
    sentinel::monitoring::Monitor monitor_;
    sentinel::monitoring::HistoryQueries history_;
    sentinel::monitoring::MonitoringOwner owner_;
};

class McpServerTest : public testing::Test {
protected:
    inline static std::atomic<unsigned> nextId{0};
    const std::wstring channel = L"mcp-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(nextId.fetch_add(1));
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / channel;
    /** The adapter's clock reads this. */
    std::chrono::system_clock::time_point adapterNow{utc(ADAPTER_NOW_UTC_MS)};
    WrittenLines written;
    std::optional<Server> server;

    void SetUp() override {
        std::filesystem::create_directories(directory);
        server.emplace(MonitoringClient(channel), [this] { return adapterNow; },
            [this](const std::string& line) { written.write(line); });
    }
    void TearDown() override {
        server.reset();
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    void send(const json& message) { server->receive(message.dump()); }
    [[nodiscard]] json request(const json& id, const std::string& method, const json& params = json::object()) {
        send({{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}});
        return written.awaitReply(id);
    }
    [[nodiscard]] json initialize(const std::string& version = "2025-11-25") {
        return request("init-" + version, "initialize", {{"protocolVersion", version},
            {"capabilities", json::object()}, {"clientInfo", {{"name", "test"}, {"version", "1"}}}});
    }
    [[nodiscard]] json callTool(const json& id, const std::string& name, const json& arguments = json::object()) {
        return request(id, "tools/call", {{"name", name}, {"arguments", arguments}});
    }
    /** The JSON in a successful tool result's single text block. */
    [[nodiscard]] static json toolJson(const json& reply) {
        const json& result = reply.at("result");
        EXPECT_FALSE(result.value("isError", false)) << result.dump();
        EXPECT_FALSE(result.contains("structuredContent"));
        EXPECT_EQ(result.at("content").size(), 1u);
        EXPECT_EQ(result.at("content").at(0).at("type"), "text");
        return json::parse(result.at("content").at(0).at("text").get<std::string>());
    }
    /** The text of an `isError` tool result. */
    [[nodiscard]] static std::string toolError(const json& reply) {
        const json& result = reply.at("result");
        EXPECT_EQ(result.value("isError", false), true) << result.dump();
        return result.at("content").at(0).at("text");
    }
};

/** The `tools/list` entry named `name`, or null when there is none. */
[[nodiscard]] json findTool(const json& tools, const std::string& name) {
    for (const json& tool : tools) {
        if (tool.at("name") == name) return tool;
    }
    return nullptr;
}

TEST_F(McpServerTest, InitializeAnswersTheCurrentVersionOrTheOneTheClientAsksForWithTheServerInstructions) {
    const json reply = initialize();
    EXPECT_EQ(reply.at("jsonrpc"), "2.0");
    const json& result = reply.at("result");
    EXPECT_EQ(result.at("protocolVersion"), "2025-11-25");
    EXPECT_EQ(result.at("capabilities"), json({{"tools", json::object()}}));
    EXPECT_EQ(result.at("serverInfo").at("name"), "sentinel");
    EXPECT_EQ(result.at("serverInfo").at("version"), "0.1.0");
    const std::string instructions = result.at("instructions");
    EXPECT_NE(instructions.find("Call `status` first"), std::string::npos) << instructions;
    EXPECT_NE(instructions.find("`gaps`"), std::string::npos) << instructions;
    EXPECT_NE(instructions.find("Suspension"), std::string::npos) << instructions;
    EXPECT_NE(instructions.find("never lag"), std::string::npos) << instructions;

    EXPECT_EQ(initialize("2025-06-18").at("result").at("protocolVersion"), "2025-06-18");
    // A version the adapter does not speak, newer or older, is answered with the one it prefers.
    EXPECT_EQ(initialize("2026-07-28").at("result").at("protocolVersion"), "2025-11-25");
    EXPECT_EQ(initialize("2024-11-05").at("result").at("protocolVersion"), "2025-11-25");
}

TEST_F(McpServerTest, ToolsListHasTheReadOnlyStatusToolTakingNoArguments) {
    static_cast<void>(initialize());
    send({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
    const json tools = request(2, "tools/list").at("result").at("tools");
    const json status = findTool(tools, "status");
    ASSERT_TRUE(status.is_object()) << tools.dump();
    EXPECT_FALSE(status.at("title").get<std::string>().empty());
    EXPECT_EQ(status.at("inputSchema"), json::parse(R"({"type":"object","additionalProperties":false})"));
    EXPECT_EQ(status.at("annotations").at("readOnlyHint"), true);
    EXPECT_EQ(status.at("annotations").at("openWorldHint"), false);
    const std::string description = status.at("description");
    for (const char* covered : {"health", "nowUtc", "RFC 3339"}) {
        EXPECT_NE(description.find(covered), std::string::npos) << covered << " in " << description;
    }
    EXPECT_FALSE(status.contains("outputSchema"));
}

TEST_F(McpServerTest, ToolsListHasTheReadOnlyAnomaliesAndGapsToolsWithTheirEvidenceRules) {
    static_cast<void>(initialize());
    const json tools = request(2, "tools/list").at("result").at("tools");
    std::vector<std::string> names;
    for (const json& tool : tools) names.push_back(tool.at("name"));
    EXPECT_EQ(names, (std::vector<std::string>{"status", "anomalies", "gaps", "systemSeries", "processGroupSeries",
        "topProcessGroups"}));
    const struct {
        const char* name;
        std::vector<std::string> required;
        std::vector<std::string> properties;
        std::vector<const char*> covered;
    } expected[]{
        {"anomalies", {"from", "to"}, {"cursor", "from", "groups", "limit", "to", "types"},
            {"half-open", "Started", "Stopped", "Occurred", "case-insensitively", "cursor.exe", "canonical",
             "`processContext` is null", "nextCursor", "RFC 3339"}},
        {"gaps", {"from", "to"}, {"cursor", "from", "limit", "to"},
            {"any part", "Recovery", "Suspension", "OwnerStopped", "OwnerInterrupted", "sign-out", "never lag",
             "recordedSince", "unexplained", "nextCursor", "RFC 3339"}},
    };
    for (const auto& tool : expected) {
        const json definition = findTool(tools, tool.name);
        ASSERT_TRUE(definition.is_object()) << tool.name;
        EXPECT_FALSE(definition.at("title").get<std::string>().empty()) << tool.name;
        EXPECT_EQ(definition.at("annotations").at("readOnlyHint"), true) << tool.name;
        EXPECT_EQ(definition.at("annotations").at("openWorldHint"), false) << tool.name;
        EXPECT_FALSE(definition.contains("outputSchema")) << tool.name;
        const json& schema = definition.at("inputSchema");
        EXPECT_EQ(schema.at("type"), "object") << tool.name;
        EXPECT_EQ(schema.at("additionalProperties"), false) << tool.name;
        EXPECT_EQ(schema.at("required").get<std::vector<std::string>>(), tool.required) << tool.name;
        std::vector<std::string> properties;
        for (const auto& [property, ignored] : schema.at("properties").items()) properties.push_back(property);
        EXPECT_EQ(properties, tool.properties) << tool.name;
        EXPECT_EQ(schema.at("properties").at("limit").at("type"), "integer") << tool.name;
        const std::string description = definition.at("description");
        for (const char* covered : tool.covered) {
            EXPECT_NE(description.find(covered), std::string::npos) << tool.name << ": " << covered << " in " << description;
        }
    }
}

TEST_F(McpServerTest, ToolsListHasTheReadOnlySeriesAndRankingToolsWithTheirEvidenceRules) {
    static_cast<void>(initialize());
    const json tools = request(2, "tools/list").at("result").at("tools");
    // What every series and ranking tool says about its statistics.
    const std::vector<const char*> everyTool{"null", "never interpolated", "`tickCount`", "`expectedTickCount`",
        "RFC 3339", "`detailDeleted`", "deleted to save space", "not time Sentinel saved nothing",
        "`beingSummarized`", "may time out"};
    // What both series tools say about their buckets.
    const std::vector<const char*> seriesTools{"start at `from`", "may be shorter", "`tickCount` 0",
        "null statistics", "`bucketSeconds`"};
    // What both process group tools say about a group's statistics and names.
    const std::vector<const char*> groupTools{"only the ticks that saved", "measured", "`lowestCoverage`",
        "cursor.exe", "vmmemWSL", "canonical"};
    const struct {
        const char* name;
        std::vector<std::string> required;
        std::vector<std::string> properties;
        std::vector<std::vector<const char*>> covered;
    } expected[]{
        {"systemSeries", {"from", "to", "bucketSeconds"}, {"bucketSeconds", "from", "to"}, {everyTool, seriesTools}},
        {"processGroupSeries", {"from", "to", "bucketSeconds", "groups"}, {"bucketSeconds", "from", "groups", "to"},
            {everyTool, seriesTools, groupTools,
                {"`unsavedGroups`", "look for the name you meant in `savedGroupNames`", "widen the range",
                 "`savedGroupCount`", "wrong name", "not busy enough", "saved nothing (check `gaps`)",
                 "never shows that the group was quiet"}}},
        {"topProcessGroups", {"from", "to", "metric", "limit"}, {"from", "limit", "metric", "to"},
            {everyTool, groupTools, {"`Cpu`", "`Memory`", "brief burst", "no ticks in the range has null statistics",
                "`CpuTime` for what used the most CPU over the range", "`Cpu` for what was heaviest while it was active",
                "`cpuPercentOfRange`", "average share of the whole machine's CPU over the range", "lower bound",
                "Check `tickCount` and `lowestCoverage` before quoting a `Cpu` rank"}}},
    };
    for (const auto& tool : expected) {
        const json definition = findTool(tools, tool.name);
        ASSERT_TRUE(definition.is_object()) << tool.name;
        EXPECT_FALSE(definition.at("title").get<std::string>().empty()) << tool.name;
        EXPECT_EQ(definition.at("annotations").at("readOnlyHint"), true) << tool.name;
        EXPECT_EQ(definition.at("annotations").at("openWorldHint"), false) << tool.name;
        EXPECT_FALSE(definition.contains("outputSchema")) << tool.name;
        const json& schema = definition.at("inputSchema");
        EXPECT_EQ(schema.at("type"), "object") << tool.name;
        EXPECT_EQ(schema.at("additionalProperties"), false) << tool.name;
        EXPECT_EQ(schema.at("required").get<std::vector<std::string>>(), tool.required) << tool.name;
        std::vector<std::string> properties;
        for (const auto& [property, ignored] : schema.at("properties").items()) properties.push_back(property);
        EXPECT_EQ(properties, tool.properties) << tool.name;
        if (schema.at("properties").contains("bucketSeconds")) {
            EXPECT_EQ(schema.at("properties").at("bucketSeconds").at("type"), "integer") << tool.name;
            EXPECT_EQ(schema.at("properties").at("bucketSeconds").at("minimum"), 1) << tool.name;
        }
        const std::string description = definition.at("description");
        for (const auto& phrases : tool.covered) {
            for (const char* covered : phrases) {
                EXPECT_NE(description.find(covered), std::string::npos) << tool.name << ": " << covered << " in " << description;
            }
        }
    }
    const json ranking = findTool(tools, "topProcessGroups").at("inputSchema").at("properties");
    EXPECT_EQ(ranking.at("limit").at("type"), "integer");
    EXPECT_EQ(ranking.at("limit").at("minimum"), 1);
    EXPECT_EQ(ranking.at("limit").at("maximum"), 100);
    EXPECT_EQ(ranking.at("metric").at("enum"), json({"Cpu", "CpuTime", "Memory"}));
}

TEST_F(McpServerTest, StatusToolReturnsTheOwnersStatusWithRfc3339TimesAndNowUtcFromTheAdapterClock) {
    const TestOwner owner(channel, directory, typicalPass());
    static_cast<void>(initialize());
    const json reply = callTool(3, "status");
    const json status = toolJson(reply);
    // Compact JSON: no indentation or spaces after separators.
    EXPECT_EQ(reply.at("result").at("content").at(0).at("text").get<std::string>().find(": "), std::string::npos);

    EXPECT_EQ(status.at("nowUtc"), "2026-12-09T10:16:00.000Z");
    EXPECT_EQ(status.at("health").at("state"), "Operating");
    EXPECT_EQ(status.at("health").at("system").at("lastSuccessUtc"), "2026-12-09T10:15:30.250Z");
    EXPECT_EQ(status.at("health").at("system").at("attemptedUtc"), "2026-12-09T10:15:30.250Z");
    EXPECT_EQ(status.at("health").at("processes").at("lastSuccessUtc"), nullptr);
    EXPECT_EQ(status.at("health").at("nextRecoveryUtc"), nullptr);
    EXPECT_EQ(status.at("snapshot").at("tickUtc"), "2026-12-09T10:15:30.250Z");
    EXPECT_EQ(status.at("snapshot").at("system").at("utc"), "2026-12-09T10:15:30.250Z");
    EXPECT_EQ(status.at("snapshot").at("system").at("cpuUsagePercent"), 42);
    EXPECT_FALSE(status.at("ownerId").get<std::string>().empty());
    // No field keeps epoch milliseconds.
    EXPECT_EQ(reply.dump().find("UtcMs"), std::string::npos) << reply.dump();
    EXPECT_EQ(reply.dump().find("utcMs"), std::string::npos) << reply.dump();
}

TEST_F(McpServerTest, WithNoOwnerTheServerStillInitializesAndStatusSaysSentinelIsNotRunningUntilItStarts) {
    EXPECT_EQ(initialize().at("result").at("protocolVersion"), "2025-11-25");
    EXPECT_TRUE(findTool(request(2, "tools/list").at("result").at("tools"), "status").is_object());
    const std::string down = toolError(callTool(3, "status"));
    EXPECT_NE(down.find("Sentinel isn't running; the user should run `sentinel start --background`"), std::string::npos) << down;
    EXPECT_NE(down.find("`sentinel autostart enable`"), std::string::npos) << down;

    const TestOwner owner(channel, directory, typicalPass());
    EXPECT_EQ(toolJson(callTool(4, "status")).at("health").at("state"), "Operating");
}

TEST_F(McpServerTest, EachOwnerRefusalBecomesAnIsErrorResultSayingWhatToDoNext) {
    static_cast<void>(initialize());
    const struct {
        const char* error;
        const char* expected;
    } refusals[]{
        {R"({"kind":"InvalidParams","message":"to must not be before from"})", "to must not be before from"},
        {R"({"kind":"Unavailable","message":"query timed out","reason":"Timeout"})", "Narrow the range"},
        {R"({"kind":"Unavailable","message":"cannot open","reason":"Unreadable"})", "This is not an empty history"},
        {R"({"kind":"TooLarge","message":"response too large"})", "Narrow the request"},
        {R"({"kind":"UnknownMethod","message":"unknown method status"})", "older than this adapter"},
        {R"({"kind":"Overloaded","message":"a kind this adapter predates"})", "older than this adapter"},
    };
    int id = 10;
    for (const auto& refusal : refusals) {
        const ScriptedOwner owner(channel, R"({"protocol":2,"error":)" + std::string(refusal.error) + "}");
        const std::string message = toolError(callTool(id++, "status"));
        if (std::string_view(refusal.expected) == "to must not be before from") {
            // The owner's own explanation reaches the agent unchanged.
            EXPECT_EQ(message, refusal.expected);
        } else {
            EXPECT_NE(message.find(refusal.expected), std::string::npos) << refusal.error << " gave " << message;
        }
    }
    const ScriptedOwner olderOwner(channel, R"({"protocol":2,"error":{"kind":"UnknownMethod","message":"x"}})");
    EXPECT_NE(toolError(callTool(id++, "status")).find("restart"), std::string::npos);
}

TEST_F(McpServerTest, UnknownToolsAndMalformedArgumentsAreJsonRpcErrorsNotToolResults) {
    const TestOwner owner(channel, directory, typicalPass());
    static_cast<void>(initialize());
    EXPECT_EQ(callTool(2, "statuses").at("error").at("code"), -32602);
    EXPECT_EQ(callTool(3, "status", {{"verbose", true}}).at("error").at("code"), -32602);
    EXPECT_EQ(request(4, "tools/call", {{"name", "status"}, {"arguments", json::array()}}).at("error").at("code"), -32602);
    EXPECT_EQ(request(5, "tools/call", {{"arguments", json::object()}}).at("error").at("code"), -32602);
    // Arguments may be left out of a tool that takes none.
    EXPECT_EQ(toolJson(request(6, "tools/call", {{"name", "status"}})).at("health").at("state"), "Operating");
}

TEST_F(McpServerTest, NoToolStopsTheOwner) {
    std::atomic<int> stops{0};
    const sentinel::monitoring::MonitoringOwner owner([] { return sentinel::monitoring::MonitoringStatus{}; }, channel,
        {}, [&] { ++stops; });
    static_cast<void>(initialize());

    const json tools = request(2, "tools/list").at("result").at("tools");

    std::vector<std::string> names;
    for (const json& tool : tools) names.push_back(tool.at("name"));
    std::ranges::sort(names);
    EXPECT_EQ(names, (std::vector<std::string>{"anomalies", "gaps", "processGroupSeries", "status", "systemSeries",
        "topProcessGroups"}));
    EXPECT_EQ(callTool(3, "stop").at("error").at("code"), -32602);
    EXPECT_EQ(stops, 0);
}

TEST_F(McpServerTest, NoToolReadsOrChangesTheSettings) {
    std::atomic<int> asked{0};
    const sentinel::monitoring::MonitoringOwner owner([] { return sentinel::monitoring::MonitoringStatus{}; }, channel,
        [&](const std::string&, const json&) -> std::optional<sentinel::monitoring::MethodAnswer> {
            ++asked;
            return json::object();
        });
    static_cast<void>(initialize());
    const json tools = request(2, "tools/list").at("result").at("tools");
    for (const json& tool : tools) {
        EXPECT_EQ(tool.at("annotations").at("readOnlyHint"), true) << tool.dump();
    }
    int id = 3;
    for (const char* method : {"settings", "setMaxDatabaseSize", "trackProcessGroup", "untrackProcessGroup"}) {
        EXPECT_EQ(callTool(id++, method, {{"name", "a.exe"}, {"maxDatabaseSizeMiB", 1}}).at("error").at("code"), -32602) << method;
        EXPECT_EQ(request(id++, method, {{"name", "a.exe"}}).at("error").at("code"), -32601) << method;
    }
    EXPECT_EQ(asked, 0);
}

TEST_F(McpServerTest, StatusOverFortyThousandCharactersIsReplacedByAdviceOnNarrowingTheRequest) {
    // Twenty selected process groups with 2,500-character names make a status of over 50,000 characters.
    detail::SamplingPass pass = typicalPass();
    pass.processes.sample.emplace();
    pass.processes.sample->time.utc = utc(TICK_UTC_MS);
    for (std::uint32_t index = 0; index < 20; ++index) {
        const bool isBusy = index < 10;
        pass.processes.sample->processes.push_back({.identity = {100 + index, 1},
            .imageName = std::wstring(2'500, static_cast<wchar_t>(L'a' + index)) + L".exe",
            .cpuUsagePercent = isBusy ? 5.0 + index : 0.0, .workingSetBytes = isBusy ? 1 : 1000u + index});
    }
    const TestOwner owner(channel, directory, pass);
    static_cast<void>(initialize());
    const std::string message = toolError(callTool(2, "status"));
    EXPECT_NE(message.find("over the 40000-character limit"), std::string::npos) << message;
    EXPECT_NE(message.find("Narrow the request"), std::string::npos) << message;
    EXPECT_LT(message.size(), 1000u);
}

/** RFC 3339 times, as the adapter writes them. */
using Times = std::vector<std::string>;

/** The `occurredUtc` of each anomaly in an `anomalies` tool result. */
[[nodiscard]] Times occurredTimes(const json& result) {
    Times times;
    for (const json& anomaly : result.at("anomalies")) times.push_back(anomaly.at("occurredUtc"));
    return times;
}

TEST_F(McpServerTest, AnomaliesToolReturnsSavedAnomaliesWithRfc3339TimesFilteredByTypeAndProcessGroupAlias) {
    saveAnomalies(directory / "sentinel.db", {{1, EventType::HighCpu, EventState::Started, 95, {L"Cursor", L"WSL"}},
        {2, EventType::HighMemory, EventState::Started, 91, {L"WSL"}},
        {3, EventType::HighCpu, EventState::Stopped, 40, {L"notepad.exe"}},
        {4, EventType::SamplingDelay, EventState::Occurred, 2500, {}},
        {5, EventType::HighMemory, EventState::Stopped, 50, {L"Cursor"}}});
    const HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    // 10:00:01Z to 10:00:05Z, the second written with a -08:00 offset: the half-open range holds seconds 1 to 4.
    const json range{{"from", "2026-12-09T10:00:01Z"}, {"to", "2026-12-09T02:00:05-08:00"}};
    const json all = toolJson(callTool(2, "anomalies", range));
    EXPECT_EQ(all.at("anomalies").at(0), json::parse(R"({"type": "HighCpu", "state": "Started", "value": 95.0,
        "occurredUtc": "2026-12-09T10:00:01.000Z", "observedUtc": "2026-12-09T10:00:01.000Z",
        "processContext": {"sampledUtc": "2026-12-09T10:00:01.000Z", "groups": [
            {"name": "Cursor", "cpuUsagePercent": 10.0, "workingSetBytes": 1000, "privateBytes": 500,
             "processCount": 2, "measuredProcessCount": 1},
            {"name": "WSL", "cpuUsagePercent": 10.0, "workingSetBytes": 1000, "privateBytes": 500,
             "processCount": 2, "measuredProcessCount": 1}]}})"));
    // Process collection failed with the sampling delay.
    EXPECT_EQ(all.at("anomalies").at(3).at("processContext"), nullptr);
    EXPECT_EQ(occurredTimes(all), (Times{"2026-12-09T10:00:01.000Z", "2026-12-09T10:00:02.000Z",
        "2026-12-09T10:00:03.000Z", "2026-12-09T10:00:04.000Z"}));
    EXPECT_EQ(all.at("nextCursor"), nullptr);
    EXPECT_TRUE(all.at("monitoringState").is_string());

    const auto filtered = [&](int id, const json& filters) {
        json arguments = range;
        arguments.update(filters);
        return toolJson(callTool(id, "anomalies", arguments));
    };
    EXPECT_EQ(occurredTimes(filtered(3, {{"types", {"HighMemory"}}})), (Times{"2026-12-09T10:00:02.000Z"}));
    EXPECT_EQ(occurredTimes(filtered(4, {{"types", {"HighCpu", "SamplingDelay"}}})),
        (Times{"2026-12-09T10:00:01.000Z", "2026-12-09T10:00:03.000Z", "2026-12-09T10:00:04.000Z"}));
    EXPECT_EQ(occurredTimes(filtered(5, {{"groups", {"vmmemWSL"}}})),
        (Times{"2026-12-09T10:00:01.000Z", "2026-12-09T10:00:02.000Z"}));
    // A group named by its executable, in any case, is answered under its canonical name.
    const json cursor = filtered(6, {{"groups", {"CURSOR.EXE"}}, {"types", {"HighCpu"}}});
    EXPECT_EQ(occurredTimes(cursor), (Times{"2026-12-09T10:00:01.000Z"}));
    EXPECT_EQ(cursor.at("anomalies").at(0).at("processContext").at("groups").at(0).at("name"), "Cursor");
}

TEST_F(McpServerTest, GapsToolReturnsRecoveryAndSuspensionGapsWithTheirCausesAndRecordedSinceInRfc3339) {
    constexpr std::chrono::seconds FORTY_MINUTES{40 * 60};
    HistoryOwner owner(channel, directory);
    owner.passAt(0s);
    owner.passAt(1s);
    owner.refusesSaves = true; // The pass at 2s is not saved yet: the owner begins recovery.
    owner.passAt(2s);
    owner.passAt(3s); // The first recovery attempt still cannot save.
    owner.refusesSaves = false;
    owner.passAt(5s); // The second attempt saves the pass from 2s, then a new pass.
    owner.passAt(6s);
    owner.suspendAt(6s);
    owner.resumeAt(6s + FORTY_MINUTES);
    owner.passAt(7s + FORTY_MINUTES);
    static_cast<void>(initialize());

    const json gaps = toolJson(callTool(2, "gaps", {{"from", "2026-12-09T10:00:00Z"}, {"to", "2026-12-09T11:00:00Z"}}));
    EXPECT_EQ(gaps, json({{"monitoringState", "Operating"}, {"recordedSince", "2026-12-09T10:00:00.000Z"},
        {"gaps", {
            {{"startUtc", "2026-12-09T10:00:02.000Z"}, {"endUtc", "2026-12-09T10:00:05.000Z"},
                {"cause", "Recovery"}},
            {{"startUtc", "2026-12-09T10:00:06.000Z"}, {"endUtc", "2026-12-09T10:40:07.000Z"},
                {"cause", "Suspension"}}}},
        {"nextCursor", nullptr}}));
    // A gap that started before the range is listed when any part of it lies in the range.
    const json during = toolJson(callTool(3, "gaps", {{"from", "2026-12-09T10:20:00Z"}, {"to", "2026-12-09T10:21:00Z"}}));
    ASSERT_EQ(during.at("gaps").size(), 1u) << during.dump();
    EXPECT_EQ(during.at("gaps").at(0).at("cause"), "Suspension");
}

/** Gap tracking begun at second 0 of the history, then each gap saved, one per second, with the tick that ended it. */
void saveGaps(const std::filesystem::path& database, int count) {
    sentinel::storage::SQLiteStore store(database);
    store.recordOwnerStart(historyUtc(0s));
    for (int index = 0; index < count; ++index) {
        const sentinel::storage::MonitoringGap gap{historyUtc(std::chrono::seconds(index) + 100ms),
            historyUtc(std::chrono::seconds(index + 1)), sentinel::storage::GapCause::Recovery};
        store.writeTick(gap.end, std::nullopt, std::nullopt, {}, gap);
    }
}

TEST_F(McpServerTest, AnomaliesAndGapsPagesHoldAtMostFiftyAndFollowingNextCursorReturnsEveryItemOnce) {
    // 120 anomalies, three sharing each second, so pages split ties.
    std::vector<SavedAnomaly> anomalies;
    for (int index = 0; index < 120; ++index) {
        anomalies.push_back({index / 3, EventType::HighCpu, EventState::Started, static_cast<double>(index), {}});
    }
    saveAnomalies(directory / "sentinel.db", anomalies);
    saveGaps(directory / "sentinel.db", 60);
    const HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    int id = 2;
    /** Every item of `tool`'s pages, following `nextCursor`, and the size of each page. */
    const auto readAllPages = [&](const std::string& tool, json arguments) {
        std::pair<std::vector<json>, std::vector<std::size_t>> paged;
        do {
            const json page = toolJson(callTool(id++, tool, arguments));
            paged.second.push_back(page.at(tool).size());
            for (const json& item : page.at(tool)) paged.first.push_back(item);
            if (page.at("nextCursor").is_null()) break;
            arguments["cursor"] = page.at("nextCursor");
        } while (paged.second.size() < 10);
        return paged;
    };
    const json range{{"from", "2026-12-09T10:00:00Z"}, {"to", "2026-12-09T11:00:00Z"}};

    const auto [found, anomalyPages] = readAllPages("anomalies", range);
    EXPECT_EQ(anomalyPages, (std::vector<std::size_t>{50, 50, 20}));
    ASSERT_EQ(found.size(), 120u);
    for (std::size_t index = 0; index < found.size(); ++index) {
        EXPECT_DOUBLE_EQ(found[index].at("value").get<double>(), static_cast<double>(index));
    }
    const auto [gaps, gapPages] = readAllPages("gaps", range);
    EXPECT_EQ(gapPages, (std::vector<std::size_t>{50, 10}));
    ASSERT_EQ(gaps.size(), 60u);
    for (std::size_t index = 0; index < gaps.size(); ++index) {
        // Gap `index` ends at second index + 1 of the history, 10:00:00Z.
        const std::size_t end = index + 1;
        EXPECT_EQ(gaps[index].at("endUtc"), std::format("2026-12-09T10:{:02}:{:02}.000Z", end / 60, end % 60));
    }

    // A limit the agent names reaches the owner.
    json limited = range;
    limited["limit"] = 7;
    EXPECT_EQ(readAllPages("gaps", limited).second, (std::vector<std::size_t>{7, 7, 7, 7, 7, 7, 7, 7, 4}));
}

/** One process group saved with a tick. */
struct SavedGroup {
    std::wstring name;
    double cpuUsagePercent{};
    std::uint64_t workingSetBytes{};
    std::uint64_t privateBytes{};
    std::size_t processCount{};
    std::size_t measuredProcessCount{};
};

/** One tick saved `second` seconds into the history, with its system CPU and the process groups it selected. */
struct SavedTick {
    int second{};
    double systemCpuUsagePercent{};
    std::vector<SavedGroup> groups;
};

void saveTicks(const std::filesystem::path& database, const std::vector<SavedTick>& ticks) {
    sentinel::storage::SQLiteStore store(database);
    for (const SavedTick& tick : ticks) {
        const auto time = historyUtc(std::chrono::seconds(tick.second));
        sentinel::telemetry::ProcessGroupSnapshot snapshot;
        snapshot.time.utc = time;
        for (const SavedGroup& group : tick.groups) {
            snapshot.groups.push_back({.name = group.name, .cpuUsagePercent = group.cpuUsagePercent,
                .workingSetBytes = group.workingSetBytes, .privateBytes = group.privateBytes,
                .processCount = group.processCount, .measuredProcessCount = group.measuredProcessCount});
        }
        store.writeTick(time, sentinel::telemetry::SystemSample{.cpuUsagePercent = tick.systemCpuUsagePercent,
            .memoryUsedBytes = 73, .memoryAvailableBytes = 27, .utcTimestamp = time}, snapshot, {});
    }
}

/** Ticks at seconds 0 to 2 of the history; Cursor is saved on the first two and WSL on the first. */
const std::vector<SavedTick> GROUP_TICKS{
    {0, 10, {{L"Cursor", 10, 100, 50, 14, 14}, {L"WSL", 5, 1000, 900, 1, 1}}},
    {1, 30, {{L"Cursor", 30, 300, 70, 14, 11}}},
    {2, 20, {}}};

/** `result` without its `monitoringState`, which the test owner's unpolled monitor decides. */
[[nodiscard]] json withoutMonitoringState(json result) {
    EXPECT_TRUE(result.at("monitoringState").is_string()) << result.dump();
    result.erase("monitoringState");
    return result;
}

TEST_F(McpServerTest, SystemSeriesReturnsBucketsOfBucketSecondsWithRfc3339EdgesAndNullStatisticsWhereNoTickWasSaved) {
    saveTicks(directory / "sentinel.db", GROUP_TICKS);
    const HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    // 10:00:00Z to 10:00:12Z in 5-second buckets, the end written with a -08:00 offset: the last bucket is shorter.
    const json series = toolJson(callTool(2, "systemSeries",
        {{"from", "2026-12-09T10:00:00Z"}, {"to", "2026-12-09T02:00:12-08:00"}, {"bucketSeconds", 5}}));
    EXPECT_EQ(withoutMonitoringState(series), json::parse(R"({"buckets": [
        {"startUtc": "2026-12-09T10:00:00.000Z", "endUtc": "2026-12-09T10:00:05.000Z", "tickCount": 3,
         "expectedTickCount": 5, "cpuUsagePercent": {"min": 10.0, "avg": 20.0, "max": 30.0},
         "memoryUsedBytes": {"min": 73, "avg": 73.0, "max": 73}},
        {"startUtc": "2026-12-09T10:00:05.000Z", "endUtc": "2026-12-09T10:00:10.000Z", "tickCount": 0,
         "expectedTickCount": 5, "cpuUsagePercent": null, "memoryUsedBytes": null},
        {"startUtc": "2026-12-09T10:00:10.000Z", "endUtc": "2026-12-09T10:00:12.000Z", "tickCount": 0,
         "expectedTickCount": 2, "cpuUsagePercent": null, "memoryUsedBytes": null}],
        "detailDeleted": [], "beingSummarized": []})"));
}

TEST_F(McpServerTest, ProcessGroupSeriesAnswersAliasesUnderCanonicalNamesWithNullStatisticsWhereTheGroupWasNotSaved) {
    saveTicks(directory / "sentinel.db", GROUP_TICKS);
    const HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    const json series = toolJson(callTool(2, "processGroupSeries", {{"from", "2026-12-09T10:00:00Z"},
        {"to", "2026-12-09T10:00:10Z"}, {"bucketSeconds", 5}, {"groups", {"cursor.exe", "vmmemWSL"}}}));
    const json emptyBucket = json::parse(R"({"startUtc": "2026-12-09T10:00:05.000Z",
        "endUtc": "2026-12-09T10:00:10.000Z", "tickCount": 0, "expectedTickCount": 5, "cpuUsagePercent": null,
        "workingSetBytes": null, "privateBytes": null, "lowestCoverage": null})");
    json expected = json::parse(R"({"groups": [
        {"name": "Cursor", "buckets": [
            {"startUtc": "2026-12-09T10:00:00.000Z", "endUtc": "2026-12-09T10:00:05.000Z", "tickCount": 2,
             "expectedTickCount": 5, "cpuUsagePercent": {"min": 10.0, "avg": 20.0, "max": 30.0},
             "workingSetBytes": {"min": 100, "avg": 200.0, "max": 300},
             "privateBytes": {"min": 50, "avg": 60.0, "max": 70},
             "lowestCoverage": {"measuredProcessCount": 11, "processCount": 14}}]},
        {"name": "WSL", "buckets": [
            {"startUtc": "2026-12-09T10:00:00.000Z", "endUtc": "2026-12-09T10:00:05.000Z", "tickCount": 1,
             "expectedTickCount": 5, "cpuUsagePercent": {"min": 5.0, "avg": 5.0, "max": 5.0},
             "workingSetBytes": {"min": 1000, "avg": 1000.0, "max": 1000},
             "privateBytes": {"min": 900, "avg": 900.0, "max": 900},
             "lowestCoverage": {"measuredProcessCount": 1, "processCount": 1}}]}],
        "detailDeleted": [], "beingSummarized": []})");
    for (json& group : expected.at("groups")) group.at("buckets").push_back(emptyBucket);
    EXPECT_EQ(withoutMonitoringState(series), expected);
}

TEST_F(McpServerTest, ProcessGroupSeriesPassesThroughTheUnsavedGroupsAndTheSavedGroupNamesToLookIn) {
    saveTicks(directory / "sentinel.db", GROUP_TICKS);
    const HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    const json series = toolJson(callTool(2, "processGroupSeries", {{"from", "2026-12-09T10:00:00Z"},
        {"to", "2026-12-09T10:00:10Z"}, {"bucketSeconds", 10}, {"groups", {"cursr.exe", "wsl"}}}));
    EXPECT_EQ(series.at("unsavedGroups"), json::array({"cursr.exe"}));
    EXPECT_EQ(series.at("savedGroupNames"), json({"Cursor", "WSL"}));
    EXPECT_EQ(series.at("savedGroupCount"), 2);
    ASSERT_EQ(series.at("groups").size(), 2u);
    EXPECT_EQ(series.at("groups").at(0).at("buckets").at(0).at("tickCount"), 0);
    EXPECT_EQ(series.at("groups").at(1).at("buckets").at(0).at("tickCount"), 1);
}

TEST_F(McpServerTest, TopProcessGroupsRanksGroupsByTheMetricUnderCanonicalNamesWithTheRangesExpectedTickCount) {
    saveTicks(directory / "sentinel.db", GROUP_TICKS);
    const HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    const json range{{"from", "2026-12-09T10:00:00Z"}, {"to", "2026-12-09T10:00:10Z"}};
    const auto ranked = [&](int id, const char* metric, int limit) {
        json arguments = range;
        arguments.update({{"metric", metric}, {"limit", limit}});
        return toolJson(callTool(id, "topProcessGroups", arguments));
    };
    const json byCpu = ranked(2, "Cpu", 5);
    EXPECT_EQ(withoutMonitoringState(byCpu), json::parse(R"({"expectedTickCount": 10, "groups": [
        {"name": "Cursor", "tickCount": 2, "cpuUsagePercent": {"min": 10.0, "avg": 20.0, "max": 30.0},
         "workingSetBytes": {"min": 100, "avg": 200.0, "max": 300},
         "privateBytes": {"min": 50, "avg": 60.0, "max": 70},
         "lowestCoverage": {"measuredProcessCount": 11, "processCount": 14}},
        {"name": "WSL", "tickCount": 1, "cpuUsagePercent": {"min": 5.0, "avg": 5.0, "max": 5.0},
         "workingSetBytes": {"min": 1000, "avg": 1000.0, "max": 1000},
         "privateBytes": {"min": 900, "avg": 900.0, "max": 900},
         "lowestCoverage": {"measuredProcessCount": 1, "processCount": 1}}],
        "detailDeleted": [], "beingSummarized": []})"));
    const json byMemory = ranked(3, "Memory", 1);
    ASSERT_EQ(byMemory.at("groups").size(), 1u) << byMemory.dump();
    EXPECT_EQ(byMemory.at("groups").at(0).at("name"), "WSL");
}

TEST_F(McpServerTest, TopProcessGroupsByCpuTimeGivesEachGroupsPercentOfTheRange) {
    saveTicks(directory / "sentinel.db", GROUP_TICKS);
    const HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    const json ranking = toolJson(callTool(2, "topProcessGroups", {{"from", "2026-12-09T10:00:00Z"},
        {"to", "2026-12-09T10:00:10Z"}, {"metric", "CpuTime"}, {"limit", 5}}));
    ASSERT_EQ(ranking.at("groups").size(), 2u) << ranking.dump();
    // Cursor's 10 % and 30 %, and WSL's 5 %, over the 10 ticks expected.
    EXPECT_EQ(ranking.at("groups").at(0).at("name"), "Cursor");
    EXPECT_EQ(ranking.at("groups").at(0).at("cpuPercentOfRange"), 4.0);
    EXPECT_EQ(ranking.at("groups").at(1).at("name"), "WSL");
    EXPECT_EQ(ranking.at("groups").at(1).at("cpuPercentOfRange"), 0.5);
}

TEST_F(McpServerTest, EveryHistoryToolAnswersTheSameBeforeWhileAndAfterTheOwnerPacksTheHistory) {
    const auto database = directory / "sentinel.db";
    std::vector<SavedTick> ticks;
    for (int second = 0; second < 1000; ++second) {
        // Halves and whole numbers, so that averages have no rounding to differ by.
        ticks.push_back({second, 0.5 * (second % 64), {{L"Cursor", 0.25 * (second % 32), 1000u + second, 500, 14, 11}}});
        if (second % 3 != 0) ticks.back().groups.push_back({L"vmmemwsl", 0.5, 2000, 900u + second % 16, 1, 1});
    }
    saveTicks(database, ticks);
    saveAnomalies(database, {{100, EventType::HighCpu, EventState::Started, 97, {L"Cursor"}},
        {500, EventType::HighCpu, EventState::Stopped, 12, {}}});
    const auto countUnpacked = [&] { return readInteger(database, "SELECT count(*) FROM ticks WHERE id<=1002"); };
    HistoryOwner owner(channel, directory);
    // Hardly more than an hour after the history began: nothing is old enough to pack.
    owner.passAt(3700s);
    static_cast<void>(initialize());
    int id = 1;
    const auto askAll = [&] {
        // Both ends, and the edges of buckets, cut through blocks.
        const json range{{"from", "2026-12-09T10:01:03Z"}, {"to", "2026-12-09T10:15:20Z"}};
        const auto ask = [&](const char* tool, const json& more) {
            json arguments = range;
            arguments.update(more);
            return withoutMonitoringState(toolJson(callTool(++id, tool, arguments)));
        };
        return json{ask("systemSeries", {{"bucketSeconds", 70}}),
            ask("processGroupSeries", {{"bucketSeconds", 70}, {"groups", {"cursor.exe", "WSL", "none"}}}),
            ask("topProcessGroups", {{"metric", "Cpu"}, {"limit", 5}}),
            ask("topProcessGroups", {{"metric", "CpuTime"}, {"limit", 5}}),
            ask("anomalies", json::object()), ask("gaps", json::object())};
    };
    const json unpacked = askAll();
    ASSERT_EQ(unpacked.at(4).at("anomalies").size(), 2u);
    ASSERT_EQ(countUnpacked(), 1002);
    std::set<std::int64_t> states;
    for (auto second = 4700s; second < 4710s; ++second) {
        owner.passAt(second);
        // The same second again: time between two passes, in which the owner packs.
        owner.passAt(second);
        states.insert(countUnpacked());
        EXPECT_EQ(askAll(), unpacked);
    }
    EXPECT_GT(states.size(), 2u) << "The history was not packed a little at a time";
    // The last run has not been over for an hour.
    EXPECT_EQ(*states.begin(), 100);
    owner.passAt(5000s);
    owner.passAt(5000s);
    EXPECT_EQ(countUnpacked(), 0);
    EXPECT_EQ(askAll(), unpacked);
}

TEST_F(McpServerTest, EveryHistoryToolAnswersOverATimeWhoseTicksWereDeletedToSaveSpace) {
    const auto database = directory / "sentinel.db";
    std::vector<SavedTick> ticks;
    for (int second = 0; second < 900; ++second) ticks.push_back({second, 20, {{L"Cursor", 10, 100, 50, 14, 14}}});
    saveTicks(database, ticks);
    saveAnomalies(database, {{100, EventType::HighCpu, EventState::Started, 97, {L"Cursor"}}});
    HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    int id = 1;
    const auto ask = [&](const char* tool, const json& more) {
        json arguments{{"from", "2026-12-09T10:00:00Z"}, {"to", "2026-12-09T10:15:00Z"}};
        arguments.update(more);
        return withoutMonitoringState(toolJson(callTool(++id, tool, arguments)));
    };
    const json groups{{"bucketSeconds", 300}, {"groups", {"Cursor"}}};
    const json ranking{{"metric", "Cpu"}, {"limit", 5}};
    std::vector<json> expected{ask("systemSeries", {{"bucketSeconds", 300}}), ask("processGroupSeries", groups),
        ask("topProcessGroups", ranking), ask("anomalies", json::object()), ask("gaps", json::object())};
    ASSERT_EQ(expected[3].at("anomalies").size(), 1u);
    ASSERT_TRUE(sentinel::storage::SQLiteStore(database).makeRoom());
    ASSERT_LT(readInteger(database, "SELECT count(*) FROM ticks"), 700);

    // 256 ticks are gone: those of 255 seconds and the one that the anomaly was saved with.
    const json deleted = json::parse(R"([{"startUtc": "2026-12-09T10:00:00.000Z", "endUtc": "2026-12-09T10:04:14.001Z"}])");
    for (std::size_t index = 0; index < 3; ++index) expected[index]["detailDeleted"] = deleted;
    EXPECT_EQ(ask("systemSeries", {{"bucketSeconds", 300}}), expected[0]);
    EXPECT_EQ(ask("processGroupSeries", groups), expected[1]);
    EXPECT_EQ(ask("topProcessGroups", ranking), expected[2]);
    EXPECT_EQ(ask("anomalies", json::object()), expected[3]);
    EXPECT_EQ(ask("gaps", json::object()), expected[4]);
    // Nothing tells which minute the ticks were in.
    const json minutes = ask("systemSeries", {{"bucketSeconds", 60}});
    EXPECT_EQ(minutes.at("detailDeleted"), deleted);
    EXPECT_EQ(minutes.at("buckets").at(0).at("tickCount"), 0);
}

TEST_F(McpServerTest, MalformedSeriesAndRankingArgumentsAreRefusedBeforeAnyOwnerCall) {
    // No owner runs: an argument the adapter let through would be answered "Sentinel isn't running".
    static_cast<void>(initialize());
    const json range{{"from", "2026-12-09T10:00:00Z"}, {"to", "2026-12-09T11:00:00+01:00"}};
    const auto with = [&](const json& base, const json& changes) {
        json arguments = range;
        arguments.update(base);
        if (!changes.is_null()) arguments.update(changes);
        return arguments;
    };
    const auto without = [&](json arguments, const char* name) {
        arguments.erase(name);
        return arguments;
    };
    const json system{{"bucketSeconds", 60}};
    const json groups{{"bucketSeconds", 60}, {"groups", {"Cursor"}}};
    const json ranking{{"metric", "Cpu"}, {"limit", 10}};
    const struct {
        const char* tool;
        json arguments;
        const char* named;
    } malformed[]{
        {"systemSeries", with(system, {{"from", "2026-12-09T10:00:00"}}), "UTC offset"},
        {"processGroupSeries", with(groups, {{"to", "2026-12-09T11:00:00"}}), "UTC offset"},
        {"topProcessGroups", with(ranking, {{"from", "2026-12-09T10:00:00"}}), "UTC offset"},
        {"systemSeries", with(system, {{"from", "yesterday"}}), "not an RFC 3339 timestamp"},
        {"systemSeries", with(system, {{"bucketSeconds", 2.5}}), "bucketSeconds"},
        {"processGroupSeries", with(groups, {{"bucketSeconds", 2.5}}), "bucketSeconds"},
        {"systemSeries", with(system, {{"bucketSeconds", "60"}}), "bucketSeconds"},
        {"systemSeries", with(system, {{"bucketSeconds", 0}}), "bucketSeconds"},
        {"systemSeries", with(system, {{"bucketSeconds", -60}}), "bucketSeconds"},
        // Too many seconds for the owner's milliseconds; it is never wrapped into a small bucket.
        {"systemSeries", with(system, {{"bucketSeconds", 9'223'372'036'854'776}}), "bucketSeconds"},
        {"systemSeries", with(system, {{"bucketSeconds", 18'446'744'073'709'551'615u}}), "bucketSeconds"},
        {"systemSeries", with(system, {{"bucketSeconds", nullptr}}), "bucketSeconds"},
        {"systemSeries", range, "`bucketSeconds` is required"},
        {"processGroupSeries", without(with(groups, {}), "bucketSeconds"), "`bucketSeconds` is required"},
        {"processGroupSeries", without(with(groups, {}), "groups"), "`groups` is required"},
        {"processGroupSeries", with(groups, {{"groups", "Cursor"}}), "groups"},
        {"processGroupSeries", with(groups, {{"groups", {"Cursor", 3}}}), "groups"},
        {"topProcessGroups", without(with(ranking, {}), "metric"), "`metric` is required"},
        {"topProcessGroups", without(with(ranking, {}), "limit"), "`limit` is required"},
        // The adapter checks only that `metric` is a string; the owner judges the name.
        {"topProcessGroups", with(ranking, {{"metric", 1}}), "`metric` must be a string"},
        {"topProcessGroups", with(ranking, {{"limit", 2.5}}), "limit"},
        {"topProcessGroups", with(ranking, {{"limit", nullptr}}), "limit"},
        {"systemSeries", with(system, {{"verbose", true}}), "verbose"},
        {"systemSeries", with(system, {{"groups", {"Cursor"}}}), "groups"},
        {"processGroupSeries", with(groups, {{"limit", 10}}), "limit"},
        {"topProcessGroups", with(ranking, {{"bucketSeconds", 60}}), "bucketSeconds"},
    };
    int id = 2;
    for (const auto& [tool, arguments, named] : malformed) {
        const json reply = callTool(id++, tool, arguments);
        ASSERT_TRUE(reply.contains("error")) << tool << " " << arguments.dump() << " gave " << reply.dump();
        EXPECT_EQ(reply.at("error").at("code"), -32602) << tool << " " << arguments.dump();
        const std::string message = reply.at("error").at("message");
        EXPECT_NE(message.find(named), std::string::npos) << tool << " " << arguments.dump() << " gave " << message;
    }
    // Well-formed arguments reach the owner, which is not running.
    for (const auto& [tool, arguments] : {std::pair{"systemSeries", with(system, {})},
             std::pair{"processGroupSeries", with(groups, {})}, std::pair{"topProcessGroups", with(ranking, {})}}) {
        EXPECT_NE(toolError(callTool(id++, tool, arguments)).find("Sentinel isn't running"), std::string::npos) << tool;
    }
}

TEST_F(McpServerTest, OwnerRefusalsOfSeriesAndRankingArgumentsReachTheAgentAsItsInvalidParamsMessage) {
    const HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    const json hour{{"from", "2026-12-09T10:00:00Z"}, {"to", "2026-12-09T11:00:00Z"}};
    const auto with = [&](const json& changes) {
        json arguments = hour;
        arguments.update(changes);
        return arguments;
    };
    // An hour of 1-second buckets is 3,600 buckets.
    EXPECT_EQ(toolError(callTool(2, "systemSeries", with({{"bucketSeconds", 1}}))),
        "The range holds 3600 buckets; at most 1000 are allowed, so choose a larger bucket");
    EXPECT_EQ(toolError(callTool(3, "processGroupSeries", with({{"bucketSeconds", 1}, {"groups", {"Cursor"}}}))),
        "The range holds 3600 buckets; at most 1000 are allowed, so choose a larger bucket");
    EXPECT_EQ(toolError(callTool(4, "systemSeries", {{"from", "2026-12-09T11:00:00Z"},
        {"to", "2026-12-09T10:00:00Z"}, {"bucketSeconds", 60}})), "to must not be earlier than from");
    std::vector<std::string> twentyOne;
    for (int index = 0; index < 21; ++index) twentyOne.push_back(std::format("group{}.exe", index));
    EXPECT_EQ(toolError(callTool(5, "processGroupSeries", with({{"bucketSeconds", 60}, {"groups", twentyOne}}))),
        "groups must be an array of 1 to 20 process group names");
    EXPECT_EQ(toolError(callTool(6, "processGroupSeries", with({{"bucketSeconds", 60}, {"groups", json::array()}}))),
        "groups must be an array of 1 to 20 process group names");
    EXPECT_EQ(toolError(callTool(7, "topProcessGroups", with({{"metric", "Disk"}, {"limit", 10}}))),
        "metric must be Cpu, CpuTime, or Memory");
    EXPECT_EQ(toolError(callTool(8, "topProcessGroups", with({{"metric", "Cpu"}, {"limit", 101}}))),
        "limit must be a whole number from 1 to 100");
}

TEST_F(McpServerTest, SeriesOverFortyThousandCharactersIsReplacedByAdviceNamingLargerBucketsASmallerRangeOrFewerGroups) {
    saveTicks(directory / "sentinel.db", GROUP_TICKS);
    const HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    // 1,000 empty one-second buckets, and 10 groups of 100, are each well over 40,000 characters.
    const json range{{"from", "2026-12-09T10:00:00Z"}, {"to", "2026-12-09T10:16:40Z"}, {"bucketSeconds", 1}};
    const std::string system = toolError(callTool(2, "systemSeries", range));
    json manyGroups = range;
    manyGroups["to"] = "2026-12-09T10:01:40Z";
    manyGroups["groups"] = json::array();
    for (int index = 0; index < 10; ++index) manyGroups["groups"].push_back(std::format("group{}.exe", index));
    const std::string groups = toolError(callTool(3, "processGroupSeries", manyGroups));
    for (const std::string& message : {system, groups}) {
        EXPECT_NE(message.find("over the 40000-character limit"), std::string::npos) << message;
        EXPECT_NE(message.find("larger buckets"), std::string::npos) << message;
        EXPECT_NE(message.find("smaller time range"), std::string::npos) << message;
        EXPECT_LT(message.size(), 1000u);
    }
    EXPECT_NE(groups.find("fewer `groups`"), std::string::npos) << groups;
    // Following the advice works.
    json larger = range;
    larger["bucketSeconds"] = 60;
    EXPECT_EQ(toolJson(callTool(4, "systemSeries", larger)).at("buckets").size(), 17u);
}

TEST_F(McpServerTest, RangeTimesMayUseLowerCaseTAndZAndAFractionPastAMillisecondRoundsUp) {
    saveAnomalies(directory / "sentinel.db", {{1, EventType::HighCpu, EventState::Started, 95, {}},
        {2, EventType::HighCpu, EventState::Stopped, 40, {}}});
    const HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    // A tenth of a microsecond past second 1 rounds up to 10:00:01.001Z, after the anomaly at second 1.
    const json range{{"from", "2026-12-09t10:00:01.0000001z"}, {"to", "2026-12-09t10:00:03z"}};
    EXPECT_EQ(occurredTimes(toolJson(callTool(2, "anomalies", range))), (Times{"2026-12-09T10:00:02.000Z"}));
}

TEST_F(McpServerTest, MalformedAnomaliesAndGapsArgumentsAreRefusedBeforeAnyOwnerCall) {
    // No owner runs: an argument the adapter let through would be answered "Sentinel isn't running".
    static_cast<void>(initialize());
    const json range{{"from", "2026-12-09T10:00:00Z"}, {"to", "2026-12-09T11:00:00+01:00"}};
    const auto with = [&](const json& changes) {
        json arguments = range;
        arguments.update(changes);
        return arguments;
    };
    const struct {
        json arguments;
        const char* named;
    } malformed[]{
        // Local times without an offset are ambiguous.
        {with({{"from", "2026-12-09T10:00:00"}}), "UTC offset"},
        {with({{"to", "2026-12-09T11:00:00.250"}}), "UTC offset"},
        {with({{"from", "yesterday"}}), "not an RFC 3339 timestamp"},
        {with({{"from", "2026-12-09"}}), "not an RFC 3339 timestamp"},
        {with({{"from", "2026-12-09T10:00:00 UTC"}}), "not an RFC 3339 timestamp"},
        {with({{"from", "2026-12-09T10:00:00+0100"}}), "not an RFC 3339 timestamp"},
        // RFC 3339's grammar separates the date and time with `T` or `t` only.
        {with({{"from", "2026-12-09 10:00:00Z"}}), "not an RFC 3339 timestamp"},
        {with({{"from", "2026-02-30T10:00:00Z"}}), "not a real date and time"},
        {with({{"from", "2026-12-09T24:00:00Z"}}), "not a real date and time"},
        // The owner's clock, like Windows', never names a leap second.
        {with({{"from", "2016-12-31T23:59:60Z"}}), "not a real date and time"},
        {with({{"from", 1'796'810'400'000}}), "RFC 3339"},
        {json{{"to", "2026-12-09T11:00:00Z"}}, "`from` is required"},
        {json{{"from", "2026-12-09T10:00:00Z"}}, "`to` is required"},
        {with({{"verbose", true}}), "verbose"},
        {with({{"limit", "50"}}), "limit"},
        {with({{"limit", 2.5}}), "limit"},
        {with({{"cursor", 7}}), "cursor"},
        // The schema types no argument as nullable: an optional one is left out, never null.
        {with({{"from", nullptr}}), "from"},
        {with({{"limit", nullptr}}), "limit"},
        {with({{"cursor", nullptr}}), "cursor"},
    };
    int id = 2;
    for (const char* tool : {"anomalies", "gaps"}) {
        for (const auto& [arguments, named] : malformed) {
            const json reply = callTool(id++, tool, arguments);
            ASSERT_TRUE(reply.contains("error")) << tool << " " << arguments.dump() << " gave " << reply.dump();
            EXPECT_EQ(reply.at("error").at("code"), -32602) << arguments.dump();
            const std::string message = reply.at("error").at("message");
            EXPECT_NE(message.find(named), std::string::npos) << arguments.dump() << " gave " << message;
        }
    }
    EXPECT_EQ(callTool(id++, "anomalies", with({{"types", "HighCpu"}})).at("error").at("code"), -32602);
    EXPECT_EQ(callTool(id++, "anomalies", with({{"groups", {"Cursor", 3}}})).at("error").at("code"), -32602);
    EXPECT_EQ(callTool(id++, "anomalies", with({{"types", nullptr}})).at("error").at("code"), -32602);
    EXPECT_EQ(callTool(id++, "anomalies", with({{"groups", nullptr}})).at("error").at("code"), -32602);
    EXPECT_EQ(callTool(id++, "gaps", with({{"types", {"HighCpu"}}})).at("error").at("code"), -32602);
    // Well-formed arguments reach the owner, which is not running.
    EXPECT_NE(toolError(callTool(id++, "gaps", range)).find("Sentinel isn't running"), std::string::npos);
}

TEST_F(McpServerTest, OwnerRefusalsOfAnomaliesAndGapsArgumentsReachTheAgentAsItsInvalidParamsMessage) {
    const HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    const json backwards{{"from", "2026-12-09T11:00:00Z"}, {"to", "2026-12-09T10:00:00Z"}};
    EXPECT_EQ(toolError(callTool(2, "anomalies", backwards)), "to must not be earlier than from");
    EXPECT_EQ(toolError(callTool(3, "gaps", backwards)), "to must not be earlier than from");
    json range{{"from", "2026-12-09T10:00:00Z"}, {"to", "2026-12-09T11:00:00Z"}};
    range["types"] = {"HighDisk"};
    EXPECT_EQ(toolError(callTool(4, "anomalies", range)), "Unknown anomaly type: HighDisk");
    range.erase("types");
    range["limit"] = 201;
    EXPECT_EQ(toolError(callTool(5, "gaps", range)), "limit must be a whole number from 1 to 200");
    range["limit"] = 5;
    range["cursor"] = "not a cursor";
    EXPECT_EQ(toolError(callTool(6, "gaps", range)), "cursor must be a nextCursor from an earlier gaps page");
}

TEST_F(McpServerTest, AnomaliesPageOverFortyThousandCharactersIsReplacedByAdviceNamingASmallerLimitOrRange) {
    // 50 anomalies, each capturing a group with a 1,000-character name, make a page of over 50,000 characters.
    std::vector<SavedAnomaly> anomalies;
    for (int index = 0; index < 50; ++index) {
        anomalies.push_back({index, EventType::HighCpu, EventState::Started, 95,
            {std::wstring(1'000, static_cast<wchar_t>(L'a' + index % 26)) + L".exe"}});
    }
    saveAnomalies(directory / "sentinel.db", anomalies);
    const HistoryOwner owner(channel, directory);
    static_cast<void>(initialize());
    json range{{"from", "2026-12-09T10:00:00Z"}, {"to", "2026-12-09T11:00:00Z"}};
    const std::string message = toolError(callTool(2, "anomalies", range));
    EXPECT_NE(message.find("over the 40000-character limit"), std::string::npos) << message;
    EXPECT_NE(message.find("smaller `limit`"), std::string::npos) << message;
    EXPECT_NE(message.find("range"), std::string::npos) << message;
    EXPECT_LT(message.size(), 1000u);
    // Following the advice works.
    range["limit"] = 10;
    EXPECT_EQ(toolJson(callTool(3, "anomalies", range)).at("anomalies").size(), 10u);
}

TEST_F(McpServerTest, OwnerTimeOutsideRfc3339YearsIsAnIsErrorResultNamingTheFieldNotAWrappedTime) {
    static_cast<void>(initialize());
    {
        // The last representable millisecond still converts.
        const ScriptedOwner owner(channel, R"({"protocol":2,"result":{"tick":{"lastUtcMs":253402300799999}}})");
        EXPECT_EQ(toolJson(callTool(2, "status")).at("tick").at("lastUtc"), "9999-12-31T23:59:59.999Z");
    }
    int id = 3;
    // Year 10000, before year 0, past the largest signed 64-bit integer, and the largest unsigned one.
    for (const char* milliseconds :
            {"253402300800000", "-62167219200001", "9223372036854775808", "18446744073709551615"}) {
        const ScriptedOwner owner(channel,
            R"({"protocol":2,"result":{"tick":{"lastUtcMs":)" + std::string(milliseconds) + "}}}");
        const std::string message = toolError(callTool(id++, "status"));
        EXPECT_NE(message.find("lastUtcMs"), std::string::npos) << milliseconds << " gave " << message;
        EXPECT_NE(message.find(milliseconds), std::string::npos) << milliseconds << " gave " << message;
    }
}

TEST_F(McpServerTest, OnlyGapsWritesRecordedSinceInRfc3339AsItIsTheOneOwnerTimeWithoutTheUtcMsSuffix) {
    static_cast<void>(initialize());
    const json range{{"from", "2026-12-09T10:00:00Z"}, {"to", "2026-12-09T11:00:00Z"}};
    const std::string answer = R"({"protocol":2,"result":{"recordedSince":1796810400000,"gaps":[],"nextCursor":null}})";
    {
        const ScriptedOwner owner(channel, answer);
        EXPECT_EQ(toolJson(callTool(2, "gaps", range)).at("recordedSince"), "2026-12-09T10:00:00.000Z");
    }
    {
        // Another tool's field of that name is not known to be a time, so it passes through unchanged.
        const ScriptedOwner owner(channel, answer);
        EXPECT_EQ(toolJson(callTool(3, "status")).at("recordedSince"), 1'796'810'400'000);
    }
    {
        const ScriptedOwner owner(channel, R"({"protocol":2,"result":{"recordedSince":null,"gaps":[]}})");
        EXPECT_EQ(toolJson(callTool(4, "gaps", range)).at("recordedSince"), nullptr);
    }
    {
        const ScriptedOwner owner(channel, R"({"protocol":2,"result":{"recordedSince":253402300800000,"gaps":[]}})");
        const std::string message = toolError(callTool(5, "gaps", range));
        EXPECT_NE(message.find("recordedSince"), std::string::npos) << message;
        EXPECT_NE(message.find("253402300800000"), std::string::npos) << message;
    }
}

TEST_F(McpServerTest, UnknownRequestsIncludingServerDiscoverAreMethodNotFoundAndPingIsAnswered) {
    static_cast<void>(initialize());
    EXPECT_EQ(request(2, "server/discover").at("error").at("code"), -32601);
    EXPECT_EQ(request(3, "resources/list").at("error").at("code"), -32601);
    EXPECT_EQ(request("four", "prompts/list").at("error").at("code"), -32601);
    EXPECT_EQ(request(5, "ping").at("result"), json::object());

    // Notifications, known or not, are never answered.
    const std::size_t before = written.lines().size();
    send({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
    send({{"jsonrpc", "2.0"}, {"method", "notifications/roots/list_changed"}});
    EXPECT_EQ(request(6, "ping").at("result"), json::object());
    EXPECT_EQ(written.lines().size(), before + 1);

    // A line that is not JSON is a parse error.
    server->receive("{not json");
    EXPECT_EQ(written.lines().size(), before + 2);
    EXPECT_EQ(json::parse(written.lines().back()).at("error").at("code"), -32700);
}

TEST_F(McpServerTest, CancelledCallGetsNoReplyEvenOnceTheOwnerAnswersItWhileOtherRequestsAreAnswered) {
    StatusGate gate;
    const TestOwner owner(channel, directory, typicalPass(), [&] { gate.hold(); });
    static_cast<void>(initialize());
    send({{"jsonrpc", "2.0"}, {"id", 7}, {"method", "tools/call"}, {"params", {{"name", "status"}}}});
    ASSERT_TRUE(gate.awaitHeld(1));
    send({{"jsonrpc", "2.0"}, {"method", "notifications/cancelled"},
        {"params", {{"requestId", 7}, {"reason", "The user stopped waiting"}}}});
    const std::size_t afterCancel = written.lines().size();
    // The owner is still holding the cancelled call: other requests are answered meanwhile.
    EXPECT_EQ(request(8, "ping").at("result"), json::object());
    EXPECT_FALSE(written.hasReply(7, 200ms));
    gate.release();

    EXPECT_EQ(toolJson(callTool(9, "status")).at("health").at("state"), "Operating");
    // Give the released call time to finish and its dropped reply time to be written.
    std::this_thread::sleep_for(500ms);
    EXPECT_EQ(request(10, "ping").at("result"), json::object());
    // After the cancel, the replies to 8, 9 and 10 are the only lines, in order: none is for 7.
    const std::vector<std::string> lines = written.lines();
    ASSERT_EQ(lines.size(), afterCancel + 3);
    for (std::size_t index = 0; index < 3; ++index) {
        EXPECT_EQ(json::parse(lines.at(afterCancel + index)).at("id"), 8 + static_cast<int>(index));
    }
}

TEST_F(McpServerTest, RequestReusingTheIdOfACallInFlightIsRefusedAndTheCancelOfThatCallStillHolds) {
    StatusGate gate;
    const TestOwner owner(channel, directory, typicalPass(), [&] { gate.hold(); });
    static_cast<void>(initialize());
    send({{"jsonrpc", "2.0"}, {"id", 7}, {"method", "tools/call"}, {"params", {{"name", "status"}}}});
    ASSERT_TRUE(gate.awaitHeld(1));
    send({{"jsonrpc", "2.0"}, {"id", 7}, {"method", "tools/call"}, {"params", {{"name", "status"}}}});
    EXPECT_EQ(written.awaitReply(7).at("error").at("code"), -32600);
    send({{"jsonrpc", "2.0"}, {"method", "notifications/cancelled"}, {"params", {{"requestId", 7}}}});
    gate.release();

    EXPECT_EQ(toolJson(callTool(8, "status")).at("health").at("state"), "Operating");
    // Give a reply that should have been dropped time to be written.
    std::this_thread::sleep_for(500ms);
    EXPECT_EQ(request(9, "ping").at("result"), json::object());
    // The refusal is the only line for id 7: neither call's result is written.
    int linesForSeven = 0;
    for (const std::string& line : written.lines()) {
        if (json::parse(line).value("id", json()) == 7) ++linesForSeven;
    }
    EXPECT_EQ(linesForSeven, 1);
}

/** `sentinel_test_mcp.exe`, the production entry point, run over real stdio pipes against `channel`. */
class AdapterProcess {
public:
    explicit AdapterProcess(const std::wstring& channel) {
        SetEnvironmentVariableW(L"SENTINEL_TEST_CHANNEL", channel.c_str());
        process_.emplace(executableDirectory() / "sentinel_test_mcp.exe");
        SetEnvironmentVariableW(L"SENTINEL_TEST_CHANNEL", nullptr);
        reader_ = std::thread([this] { process_->readLines([this](const std::string& line) { output.write(line); }); });
    }
    ~AdapterProcess() {
        process_->end();
        reader_.join();
    }
    AdapterProcess(const AdapterProcess&) = delete;
    AdapterProcess& operator=(const AdapterProcess&) = delete;

    void send(const json& message) const { process_->sendLine(message.dump()); }
    /** Close the adapter's stdin, as an MCP client does when it disconnects. */
    void closeInput() { process_->closeInput(); }
    /** How long the adapter takes to exit, up to `limit`; nothing if it is still running. */
    [[nodiscard]] std::optional<std::chrono::milliseconds> timeToExit(std::chrono::milliseconds limit) const {
        return process_->timeToExit(limit);
    }
    /** The adapter's exit code, once it has exited. */
    [[nodiscard]] std::optional<DWORD> exitCode() const { return process_->exitCode(0ms); }
    /** Everything the adapter wrote to stdout, line by line. */
    WrittenLines output;

private:
    std::optional<StdioProcess> process_;
    std::thread reader_;
};

class McpExecutableTest : public testing::Test {
protected:
    inline static std::atomic<unsigned> nextId{0};
    const std::wstring channel = L"mcp-exe-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(nextId.fetch_add(1));
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / channel;

    void SetUp() override { std::filesystem::create_directories(directory); }
    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    static void initialize(AdapterProcess& adapter) {
        adapter.send({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"}, {"params", {
            {"protocolVersion", "2025-11-25"}, {"capabilities", json::object()},
            {"clientInfo", {{"name", "test"}, {"version", "1"}}}}}});
        EXPECT_EQ(adapter.output.awaitReply(1).at("result").at("protocolVersion"), "2025-11-25");
        adapter.send({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
    }
    static void callStatus(AdapterProcess& adapter, int id) {
        adapter.send({{"jsonrpc", "2.0"}, {"id", id}, {"method", "tools/call"}, {"params", {{"name", "status"}}}});
    }
};

TEST_F(McpExecutableTest, SpawnedAdapterAnswersParallelCallsAndWritesOnlyJsonRpcLinesToStdout) {
    StatusGate gate;
    const TestOwner owner(channel, directory, typicalPass(), [&] { gate.hold(); });
    AdapterProcess adapter(channel);
    initialize(adapter);
    adapter.send({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "server/discover"}});
    EXPECT_EQ(adapter.output.awaitReply(2).at("error").at("code"), -32601);

    for (int id = 3; id <= 5; ++id) callStatus(adapter, id);
    // All three calls reach the owner before any is answered.
    EXPECT_TRUE(gate.awaitHeld(3));
    gate.release();
    for (int id = 3; id <= 5; ++id) {
        const json reply = adapter.output.awaitReply(id);
        ASSERT_TRUE(reply.contains("result")) << reply.dump();
        EXPECT_FALSE(reply.at("result").value("isError", false)) << reply.dump();
    }

    adapter.closeInput();
    ASSERT_TRUE(adapter.timeToExit(2s));
    EXPECT_EQ(adapter.exitCode(), 0u);
    const std::vector<std::string> lines = adapter.output.lines();
    EXPECT_EQ(lines.size(), 5u);
    for (const std::string& line : lines) {
        const json message = json::parse(line, nullptr, false);
        ASSERT_TRUE(message.is_object()) << line;
        EXPECT_EQ(message.at("jsonrpc"), "2.0") << line;
        EXPECT_TRUE(message.contains("id")) << line;
        EXPECT_NE(message.contains("result"), message.contains("error")) << line;
        EXPECT_EQ(line.find('\r'), std::string::npos);
    }
}

TEST_F(McpExecutableTest, SpawnedAdapterExitsWithin300MillisecondsOfStdinClosingWithACallInFlight) {
    StatusGate gate;
    const TestOwner owner(channel, directory, typicalPass(), [&] { gate.hold(); });
    AdapterProcess adapter(channel);
    initialize(adapter);
    callStatus(adapter, 2);
    ASSERT_TRUE(gate.awaitHeld(1));

    adapter.closeInput();
    const auto exited = adapter.timeToExit(2s);
    gate.release();
    ASSERT_TRUE(exited) << "The adapter did not exit";
    EXPECT_LT(*exited, 300ms);
    EXPECT_FALSE(adapter.output.hasReply(2));
}

TEST(McpExecutableLinkTest, AdapterExecutableLinksNoSqliteOrCollectorCode) {
    expectNoEngineCode("sentinel-mcp.exe");
}

}  // namespace
