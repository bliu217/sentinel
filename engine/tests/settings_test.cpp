#include "monitoring/runtime_inputs.h"
#include "monitoring/settings_file.h"
#include "sentinel/monitoring/client.h"
#include "sentinel/monitoring/monitor.h"
#include "sentinel/monitoring/settings.h"
#include "test_support.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using namespace sentinel::monitoring;
using nlohmann::json;

namespace {

/**
 * An owner with its settings file in a folder of the test's own, asked over its real pipe. The test drives
 * its sampling passes, whose ten busiest process groups leave every other one out.
 */
class SettingsTest : public testing::Test {
protected:
    inline static std::atomic<unsigned> nextId{0};
    const std::wstring channel = L"settings-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(nextId.fetch_add(1));
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / (L"sentinel-" + channel);
    const std::filesystem::path file = directory / "settings.json";
    std::chrono::steady_clock::time_point now{};
    bool hasWriteFailure{false};
    std::vector<std::wstring> running;
    std::vector<detail::PendingTick> saved;
    /** Runs while a sampling pass collects. */
    std::function<void()> whileCollecting;

    struct Engine final : detail::MonitoringEngine {
        SettingsTest& test;
        explicit Engine(SettingsTest& value) : test(value) {}
        detail::SamplingPass collect() override {
            if (test.whileCollecting) test.whileCollecting();
            detail::SamplingPass pass;
            pass.processes.sample.emplace();
            const auto add = [&](const std::wstring& name, double cpu) {
                sentinel::telemetry::ProcessSample process;
                process.imageName = name;
                process.cpuUsagePercent = cpu;
                process.workingSetBytes = static_cast<std::uint64_t>(cpu * 1000);
                pass.processes.sample->processes.push_back(process);
            };
            for (int index = 0; index < 10; ++index) add(L"busy" + std::to_wstring(index) + L".exe", 5);
            for (const std::wstring& name : test.running) add(name, 0);
            return pass;
        }
        sentinel::storage::WriteResult save(const detail::PendingTick& tick) override {
            if (test.hasWriteFailure) return {sentinel::storage::CommitOutcome::Uncommitted, "disk unavailable"};
            test.saved.push_back(tick);
            return {sentinel::storage::CommitOutcome::Committed, {}, {}, {}};
        }
        void applyRetention(std::chrono::system_clock::time_point) override {}
        void recordOwnerStart(std::chrono::system_clock::time_point) override {}
        void recordCleanStop(std::chrono::system_clock::time_point) override {}
    };

    /** An owner as `runOwner` composes one, without its worker. */
    struct Owner {
        Monitor monitor;
        SettingsMethods settings;
        MonitoringOwner endpoint;
        Owner(SettingsTest& test, const LoadedSettings& loaded, sentinel::MonitoringConfig config,
            detail::SettingsInputs inputs)
            : monitor(config, test.directory / "diagnostics.log", test.runtime()),
              settings(test.file, loaded, config.maxDatabaseSizeMiB,
                  [this](const std::vector<std::wstring>& groups) { monitor.trackProcessGroups(groups); }, std::move(inputs)),
              endpoint([this] { return monitor.read(); }, test.channel,
                  [this](const std::string& method, const json& params) { return settings.answer(method, params); }) {}
    };
    std::unique_ptr<Owner> owner;

    detail::RuntimeInputs runtime() {
        return {[this] { return std::make_unique<Engine>(*this); }, [this] { return now; },
            [this] { return std::chrono::system_clock::time_point{
                std::chrono::duration_cast<std::chrono::system_clock::duration>(now.time_since_epoch())}; },
            [](detail::PowerHandler) { return detail::PowerSubscription{}; }, [this] { return now; }};
    }
    void startOwner(detail::SettingsInputs inputs = {}) {
        owner.reset();
        const LoadedSettings loaded = loadSettings(file);
        sentinel::MonitoringConfig config;
        config.trackedProcessGroups = loaded.settings.trackedProcessGroups;
        config.maxDatabaseSizeMiB = loaded.settings.maxDatabaseSizeMiB.value_or(config.maxDatabaseSizeMiB);
        owner = std::make_unique<Owner>(*this, loaded, config, std::move(inputs));
    }
    void SetUp() override {
        std::filesystem::create_directories(directory);
        startOwner();
    }
    void TearDown() override {
        owner.reset();
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    [[nodiscard]] Response ask(const std::string& method, const json& params = json::object()) const {
        return MonitoringClient(channel).request(method, params);
    }
    [[nodiscard]] json settings() const { return ask("settings").result.value_or(json()); }
    [[nodiscard]] json tracked() const { return settings().at("trackedProcessGroups"); }
    [[nodiscard]] Response track(const std::string& name) const { return ask("trackProcessGroup", {{"name", name}}); }
    [[nodiscard]] Response untrack(const std::string& name) const { return ask("untrackProcessGroup", {{"name", name}}); }
    void expectInvalid(const Response& response, const std::string& reason) const {
        ASSERT_TRUE(response.error) << response.raw;
        EXPECT_EQ(response.error->kind, ErrorKind::InvalidParams);
        EXPECT_NE(response.error->message.find(reason), std::string::npos) << response.raw;
    }
    void writeFile(const std::string& contents) const { std::ofstream(file, std::ios::binary) << contents; }
    /** Take one sampling pass, and the names of the groups its tick saved beyond the busiest. */
    std::vector<std::wstring> sample() {
        now += 1s;
        owner->monitor.poll();
        std::vector<std::wstring> names;
        for (const auto& group : saved.back().processes->groups) {
            if (!group.name.starts_with(L"busy")) names.push_back(group.name);
        }
        return names;
    }
};

using Names = std::vector<std::wstring>;

TEST_F(SettingsTest, WithNothingSavedTheSettingsAreTheDefaultsWithoutADiagnostic) {
    EXPECT_EQ(settings(), json::parse(R"({
        "maxDatabaseSizeMiB": {"saved": null, "inUse": 2048, "default": 2048}, "trackedProcessGroups": []})"));
    EXPECT_FALSE(loadSettings(file).problem);
    EXPECT_FALSE(std::filesystem::exists(file));
}

TEST_F(SettingsTest, SavedLimitIsAnsweredBesideTheLimitInUseUntilTheNextOwnerStarts) {
    const Response changed = ask("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 4096}});
    ASSERT_TRUE(changed.result) << changed.raw;
    EXPECT_EQ(changed.result->at("maxDatabaseSizeMiB"), json({{"saved", 4096}, {"inUse", 2048}, {"default", 2048}}));
    EXPECT_EQ(settings(), *changed.result);

    startOwner();
    EXPECT_EQ(settings().at("maxDatabaseSizeMiB"), json({{"saved", 4096}, {"inUse", 4096}, {"default", 2048}}));
}

TEST_F(SettingsTest, LimitsSentinelCannotKeepToAndMalformedParametersAreRefusedWithoutAChange) {
    ASSERT_TRUE(ask("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 8796093022207}}).result);
    const json before = settings();
    for (const json& size : {json(0), json(-1), json(1.5), json("5"), json(nullptr), json(8796093022208), json(json::array())}) {
        expectInvalid(ask("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", size}}), "from 1 to 8796093022207");
    }
    expectInvalid(ask("setMaxDatabaseSize"), "maxDatabaseSizeMiB is required");
    expectInvalid(ask("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 5}, {"size", 5}}), "Unknown parameter: size");
    expectInvalid(ask("trackProcessGroup", {{"group", "a.exe"}}), "Unknown parameter: group");
    expectInvalid(ask("trackProcessGroup", {{"name", 5}}), "name");
    expectInvalid(ask("untrackProcessGroup"), "name is required");
    expectInvalid(ask("settings", {{"verbose", true}}), "settings takes no parameters");
    EXPECT_EQ(settings(), before);
}

TEST_F(SettingsTest, TrackedGroupIsSavedOnEveryTickFromTheNextPassUntilItIsUntrackedInOneGeneration) {
    running = {L"Quiet.exe", L"other.exe"};
    EXPECT_EQ(sample(), Names{});

    ASSERT_TRUE(track("quiet.exe").result);
    EXPECT_EQ(sample(), Names{L"quiet.exe"});
    EXPECT_EQ(sample(), Names{L"quiet.exe"});
    running = {};
    EXPECT_EQ(sample(), Names{}) << "It is saved only while it runs";
    running = {L"Quiet.exe"};
    EXPECT_EQ(sample(), Names{L"quiet.exe"});

    ASSERT_TRUE(untrack("QUIET.EXE").result);
    EXPECT_EQ(sample(), Names{});
    const MonitoringStatus status = MonitoringClient(channel).read();
    EXPECT_EQ(status.generation, 1u);
    EXPECT_EQ(status.health.recoveryAttempts, 0u);
}

TEST_F(SettingsTest, GroupsMatchWhateverTheirCaseInAnyScriptAndByKnownExecutableAlias) {
    running = {L"Cursor.exe", L"vmmemWSL", L"\u00C4rger.exe", L"unrelated.exe"};
    EXPECT_EQ(track("CURSOR").result.value().at("trackedProcessGroups"), json({"Cursor"}));
    EXPECT_EQ(track("vmmem").result.value().at("trackedProcessGroups"), json({"Cursor", "WSL"}));
    ASSERT_TRUE(track("\xC3\xA4RGER.exe").result);
    EXPECT_EQ(sample().size(), 3u);

    for (const std::string name : {"cursor.exe", "Cursor", "wsl", "vmmemWSL.exe", "\xC3\x84rger.EXE"}) {
        expectInvalid(track(name), "already tracked");
    }
    EXPECT_EQ(tracked().size(), 3u);
    for (const std::string name : {"cursor.exe", "VMMEM", "\xC3\x84RGER.exe"}) ASSERT_TRUE(untrack(name).result) << name;
    EXPECT_EQ(tracked(), json::array());
    EXPECT_EQ(sample(), Names{});
}

TEST_F(SettingsTest, TwentyFirstGroupAnEmptyNameAndAGroupThatIsNotTrackedAreRefusedWithoutAChange) {
    for (int index = 0; index < 20; ++index) ASSERT_TRUE(track("app" + std::to_string(index) + ".exe").result);
    const json before = tracked();
    ASSERT_EQ(before.size(), 20u);

    expectInvalid(track("one-more.exe"), "At most 20");
    expectInvalid(track("app3.exe"), "already tracked");
    expectInvalid(track(""), "empty");
    expectInvalid(track(" \t"), "empty");
    expectInvalid(untrack("one-more.exe"), "not tracked");
    EXPECT_EQ(tracked(), before);

    ASSERT_TRUE(untrack("app3.exe").result);
    EXPECT_TRUE(track("one-more.exe").result);
}

TEST_F(SettingsTest, SettingsAreReadAndChangedWhileTheOwnerIsRecoveringAndFailed) {
    running = {L"quiet.exe"};
    static_cast<void>(sample());
    hasWriteFailure = true;
    now += 1s;
    owner->monitor.poll();
    ASSERT_EQ(MonitoringClient(channel).read().health.state, MonitoringState::Recovering);
    EXPECT_TRUE(ask("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 512}}).result);
    EXPECT_TRUE(track("quiet.exe").result);

    for (const auto delay : {1s, 2s, 4s}) {
        now += delay;
        owner->monitor.poll();
    }
    ASSERT_EQ(MonitoringClient(channel).read().health.state, MonitoringState::Failed);
    EXPECT_EQ(settings().at("maxDatabaseSizeMiB").at("saved"), 512);
    EXPECT_TRUE(ask("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 1024}}).result);
    EXPECT_TRUE(track("other.exe").result);

    // The next owner has what was changed in both states.
    hasWriteFailure = false;
    startOwner();
    EXPECT_EQ(settings().at("maxDatabaseSizeMiB").at("inUse"), 1024);
    EXPECT_EQ(tracked(), json({"quiet.exe", "other.exe"}));
    EXPECT_EQ(sample(), Names{L"quiet.exe"});
}

TEST_F(SettingsTest, SlowWriteOfAChangeDelaysNeitherPassesNorSavesNorReadsAndTakesEffectOnceSaved) {
    std::promise<void> writing;
    std::promise<void> release;
    startOwner({.replaceFile = [&](const std::filesystem::path& path, const std::string& contents) {
        writing.set_value();
        release.get_future().wait_for(10s);
        detail::replaceSettingsFile(path, contents);
    }});
    running = {L"quiet.exe"};
    std::future<Response> change = MonitoringClient(channel).requestAsync("trackProcessGroup", {{"name", "quiet.exe"}});
    ASSERT_EQ(writing.get_future().wait_for(5s), std::future_status::ready);

    const auto started = std::chrono::steady_clock::now();
    for (std::size_t tick = 1; tick <= 20; ++tick) {
        EXPECT_EQ(sample(), Names{});
        EXPECT_EQ(saved.size(), tick);
    }
    EXPECT_EQ(tracked(), json::array());
    EXPECT_EQ(MonitoringClient(channel).read().health.state, MonitoringState::Operating);
    EXPECT_LT(std::chrono::steady_clock::now() - started, 5s) << "Something waited for the write";
    EXPECT_EQ(change.wait_for(0s), std::future_status::timeout);

    release.set_value();
    EXPECT_TRUE(change.get().result);
    EXPECT_EQ(sample(), Names{L"quiet.exe"});
}

TEST_F(SettingsTest, ChangesAreAnsweredWithoutWaitingForASlowPass) {
    running = {L"quiet.exe"};
    std::promise<void> collecting;
    std::promise<void> release;
    whileCollecting = [&] {
        collecting.set_value();
        release.get_future().wait_for(10s);
    };
    std::future<void> pass = std::async(std::launch::async, [&] { owner->monitor.poll(); });
    ASSERT_EQ(collecting.get_future().wait_for(5s), std::future_status::ready);

    EXPECT_TRUE(track("quiet.exe").result);
    EXPECT_TRUE(ask("setMaxDatabaseSize", {{"maxDatabaseSizeMiB", 512}}).result);
    EXPECT_EQ(pass.wait_for(0s), std::future_status::timeout);

    release.set_value();
    pass.get();
    whileCollecting = {};
    EXPECT_EQ(sample(), Names{L"quiet.exe"});
}

TEST_F(SettingsTest, ChangeThatCannotBeSavedIsRefusedAndLeavesTheSettingsAndTheFileAsTheyWere) {
    running = {L"quiet.exe"};
    ASSERT_TRUE(track("before.exe").result);
    const std::string contents = readFile(file);
    {
        // Held without allowing its replacement, as some programs hold what they scan.
        const Handle held(CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        ASSERT_NE(held.get(), INVALID_HANDLE_VALUE);
        const Response refused = track("quiet.exe");
        ASSERT_TRUE(refused.error) << refused.raw;
        EXPECT_EQ(refused.error->kind, ErrorKind::Unavailable);
        EXPECT_NE(refused.error->message.find("nothing was changed"), std::string::npos) << refused.raw;
    }
    EXPECT_EQ(tracked(), json({"before.exe"}));
    EXPECT_EQ(sample(), Names{});
    EXPECT_EQ(readFile(file), contents);
    EXPECT_TRUE(track("quiet.exe").result);
}

TEST_F(SettingsTest, NewSettingsCutShortBeforeTheyReplacedTheFileAreIgnoredAndTheNextChangeIsSaved) {
    ASSERT_TRUE(track("before.exe").result);
    std::ofstream(file.wstring() + L".tmp", std::ios::binary) << R"({"formatVersion": 1, "trackedPro)";

    startOwner();
    EXPECT_FALSE(loadSettings(file).problem);
    EXPECT_EQ(tracked(), json({"before.exe"}));
    ASSERT_TRUE(track("after.exe").result);
    startOwner();
    EXPECT_EQ(tracked(), json({"before.exe", "after.exe"}));
}

TEST_F(SettingsTest, DamagedFileIsAProblemAndGivesAllDefaultsUntilAChangeReplacesIt) {
    const auto encoded = [](const json& groups, const json& size = 512, const json& version = 1) {
        return json{{"formatVersion", version}, {"maxDatabaseSizeMiB", size}, {"trackedProcessGroups", groups}}.dump();
    };
    json tooMany = json::array();
    for (int index = 0; index < 21; ++index) tooMany.push_back("app" + std::to_string(index));
    for (const std::string& contents : {std::string(), std::string("{\"formatVersion\": 1, \"maxDa"), std::string("[]"),
             std::string("{}"), std::string("\0\0\0\0", 4), std::string("{\"formatVersion\":1,\"x\":\"\xFF\"}"),
             std::string(R"({"formatVersion":1})"), encoded("a.exe"), encoded(json({5})), encoded(json({""})), encoded(tooMany),
             encoded(json({"a.exe"}), 0), encoded(json({"a.exe"}), -5), encoded(json({"a.exe"}), "512"),
             encoded(json({"a.exe"}), 512, 0), encoded(json({"a.exe"}), 512, "1")}) {
        writeFile(contents);
        const LoadedSettings loaded = loadSettings(file);
        ASSERT_TRUE(loaded.problem) << contents;
        EXPECT_NE(loaded.problem->find("damaged"), std::string::npos) << *loaded.problem;
        startOwner();
        EXPECT_EQ(settings().at("maxDatabaseSizeMiB"), json({{"saved", nullptr}, {"inUse", 2048}, {"default", 2048}})) << contents;
        EXPECT_EQ(tracked(), json::array()) << contents;
        EXPECT_EQ(readFile(file), contents);
    }

    ASSERT_TRUE(track("quiet.exe").result);
    startOwner();
    EXPECT_FALSE(loadSettings(file).problem);
    EXPECT_EQ(tracked(), json({"quiet.exe"}));
}

TEST_F(SettingsTest, FileThatCannotBeReadOrIsFromANewerSentinelIsNeverReplacedByAChange) {
    const std::string newer = R"({"formatVersion":2,"limits":{}})";
    writeFile(newer);
    startOwner();
    ASSERT_TRUE(loadSettings(file).problem);
    EXPECT_EQ(tracked(), json::array());
    const Response refused = track("quiet.exe");
    ASSERT_TRUE(refused.error) << refused.raw;
    EXPECT_EQ(refused.error->kind, ErrorKind::Unavailable);
    EXPECT_NE(refused.error->message.find("newer version"), std::string::npos) << refused.raw;
    EXPECT_EQ(readFile(file), newer);

    writeFile(R"({"formatVersion":1,"maxDatabaseSizeMiB":512,"trackedProcessGroups":["before.exe"]})");
    {
        const Handle held(CreateFileW(file.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr));
        ASSERT_NE(held.get(), INVALID_HANDLE_VALUE);
        startOwner();
        EXPECT_NE(loadSettings(file).problem.value_or("").find("cannot be read"), std::string::npos);
        EXPECT_EQ(track("quiet.exe").error.value().kind, ErrorKind::Unavailable);
    }
    // It can be read again, so the change keeps what it holds, and that is in effect too.
    running = {L"before.exe", L"quiet.exe"};
    ASSERT_TRUE(track("quiet.exe").result);
    EXPECT_EQ(tracked(), json({"before.exe", "quiet.exe"}));
    EXPECT_EQ(settings().at("maxDatabaseSizeMiB").at("saved"), 512);
    EXPECT_EQ(sample(), (Names{L"before.exe", L"quiet.exe"}));
}

TEST_F(SettingsTest, ChangesSentAtOnceAreAllKept) {
    std::vector<std::future<Response>> changes;
    for (int index = 0; index < 12; ++index) {
        changes.push_back(MonitoringClient(channel).requestAsync("trackProcessGroup",
            {{"name", "app" + std::to_string(index)}}));
    }
    for (auto& change : changes) EXPECT_TRUE(change.get().result);
    startOwner();
    EXPECT_EQ(tracked().size(), 12u);
}

}  // namespace
