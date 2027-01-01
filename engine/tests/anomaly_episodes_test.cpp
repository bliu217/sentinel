#include "sentinel/monitoring/client.h"
#include "sentinel/monitoring/history.h"
#include "sentinel/monitoring/monitor.h"
#include "sentinel/storage/sqlite_store.h"
#include "database_query.h"
#include "monitoring/runtime_inputs.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace std::chrono_literals;
using namespace sentinel::monitoring;
using nlohmann::json;
using sentinel::storage::SQLiteStore;
using std::chrono::seconds;

namespace {

/** The production engine, measuring what a test sets, whose saves a test can refuse. */
struct TestEngine final : detail::MonitoringEngine {
    std::unique_ptr<detail::MonitoringEngine> production;
    const detail::SamplingPass& pass;
    const bool& isSavingRefused;
    /** Called once a tick is committed, before the monitor learns of it. */
    const std::function<void()>& afterCommit;
    TestEngine(std::unique_ptr<detail::MonitoringEngine> engine, const detail::SamplingPass& input, const bool& isRefused,
        const std::function<void()>& committed)
        : production(std::move(engine)), pass(input), isSavingRefused(isRefused), afterCommit(committed) {}
    detail::SamplingPass collect() override { return pass; }
    sentinel::storage::WriteResult save(const detail::PendingTick& tick) override {
        if (isSavingRefused) return {sentinel::storage::CommitOutcome::Uncommitted, "disk unavailable"};
        auto result = production->save(tick);
        if (afterCommit) afterCommit();
        return result;
    }
    void applyRetention(std::chrono::system_clock::time_point time) override { production->applyRetention(time); }
    [[nodiscard]] bool packHistory(std::chrono::system_clock::time_point, const std::function<bool()>&) override { return false; }
    void recordOwnerStart(std::chrono::system_clock::time_point time) override { production->recordOwnerStart(time); }
    void recordCleanStop(std::chrono::system_clock::time_point time) override { production->recordCleanStop(time); }
};

/** Asks an owner for `episodes` of history that its own sampling passes, detector and recovery saved. */
class AnomalyEpisodesTest : public testing::Test {
protected:
    inline static std::atomic<unsigned> nextId{0};
    const std::wstring channel = L"episodes-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(nextId.fetch_add(1));
    const std::filesystem::path directory = std::filesystem::temp_directory_path() / channel;
    const std::filesystem::path database = directory / "sentinel.db";
    const sentinel::MonitoringConfig config;
    std::chrono::steady_clock::time_point now{};
    /** How far the wall clock is from `now`. */
    seconds clockOffset{};
    detail::SamplingPass pass;
    bool isSavingRefused{false};
    std::function<void()> afterCommit;
    detail::PowerHandler notifyPower;
    detail::HistoryInputs historyInputs{.timeLimit = 1min};

    struct Owner {
        Monitor monitor;
        HistoryQueries history;
        MonitoringOwner endpoint;
        Owner(AnomalyEpisodesTest& test, detail::RuntimeInputs runtime)
            : monitor(test.config, test.directory / "diagnostics.log", std::move(runtime)),
              history(test.database, [this] { return monitor.state(); }, 1s, test.historyInputs,
                  [this] { return monitor.liveEpisodes(); }),
              endpoint([this] { return monitor.read(); }, test.channel,
                  [this](const std::string& method, const json& params) { return history.answer(method, params); }) {}
    };
    /** Ends before the test's directory goes. */
    std::unique_ptr<Owner> owner;

    void SetUp() override {
        std::filesystem::create_directories(directory);
        pass.system.sample.emplace();
        pass.processes.sample.emplace();
        pass.processes.sample->processes.push_back({.identity = {42, 100}, .imageName = L"cursor.exe",
            .cpuUsagePercent = 10, .workingSetBytes = 1000, .privateBytes = 500});
        startOwner();
    }
    void TearDown() override {
        owner.reset();
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }

    /** Start an owner in place of the one that runs, if any, which ends without a clean stop. */
    void startOwner() {
        owner.reset();
        detail::RuntimeInputs runtime;
        runtime.createEngine = [this] {
            return std::make_unique<TestEngine>(detail::createWindowsEngine(config, database), pass, isSavingRefused, afterCommit);
        };
        runtime.steadyNow = [this] { return now; };
        runtime.awakeNow = [this] { return now; };
        runtime.utcNow = [this] { return utcNow(); };
        runtime.subscribePower = [this](detail::PowerHandler handler) {
            notifyPower = std::move(handler);
            return detail::PowerSubscription{};
        };
        owner = std::make_unique<Owner>(*this, std::move(runtime));
    }
    [[nodiscard]] std::chrono::system_clock::time_point utcNow() const {
        return std::chrono::system_clock::time_point{
            std::chrono::duration_cast<std::chrono::system_clock::duration>(now.time_since_epoch() + clockOffset)};
    }
    void executeSql(const char* sql) const {
        sqlite3* opened = nullptr;
        ASSERT_EQ(sqlite3_open16(database.c_str(), &opened), SQLITE_OK);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(opened, &sqlite3_close);
        ASSERT_EQ(sqlite3_exec(opened, sql, nullptr, nullptr, nullptr), SQLITE_OK) << sqlite3_errmsg(opened);
    }
    /** Run the sampling pass of `second`, measuring these percentages. */
    void passAt(int second, double cpu, std::uint64_t memory = 50) {
        now = std::chrono::steady_clock::time_point{seconds(second)};
        pass.system.sample->timestamp = now;
        pass.system.sample->utcTimestamp = utcNow();
        pass.system.sample->cpuUsagePercent = cpu;
        pass.system.sample->memoryUsedBytes = memory;
        pass.system.sample->memoryAvailableBytes = 100 - memory;
        pass.processes.sample->time = {now, utcNow()};
        owner->monitor.poll();
    }
    /** Run a sampling pass every second in `[first, last)`. */
    void passesAt(int first, int last, double cpu, std::uint64_t memory = 50) {
        for (int second = first; second < last; ++second) passAt(second, cpu, memory);
    }
    [[nodiscard]] Response request(const json& params) const { return MonitoringClient(channel).request("episodes", params); }
    /** The owner's whole answer. */
    [[nodiscard]] json answerTo(const json& params) const {
        const Response response = request(params);
        EXPECT_TRUE(response.result) << response.raw;
        return response.result.value_or(json{{"episodes", json::array()}});
    }
    /** The episodes of the range between two seconds. */
    [[nodiscard]] json episodesIn(int from, int to) const {
        return answerTo({{"from", from * 1'000}, {"to", to * 1'000}}).at("episodes");
    }
};

TEST_F(AnomalyEpisodesTest, AnEpisodeIsReturnedWholeWithItsPeakAndCapturedProcessGroups) {
    passesAt(100, 105, 20);
    passesAt(105, 110, 91);
    passAt(110, 99.5);
    passesAt(111, 120, 93);
    passesAt(120, 125, 30);

    EXPECT_EQ(answerTo({{"from", 0}, {"to", 1'000'000}}), json::parse(R"({
        "monitoringState": "Operating",
        "episodes": [{
            "type": "HighCpu",
            "startUtcMs": 105000, "startState": "Observed",
            "endUtcMs": 120000, "endState": "Observed",
            "lastHeldUtcMs": null,
            "peak": {"percent": 99.5, "utcMs": 110000},
            "startProcessContext": {"sampledUtcMs": 107000, "groups": [{"name": "Cursor", "cpuUsagePercent": 10.0,
                "workingSetBytes": 1000, "privateBytes": 500, "processCount": 1, "measuredProcessCount": 1}]},
            "endProcessContext": {"sampledUtcMs": 122000, "groups": [{"name": "Cursor", "cpuUsagePercent": 10.0,
                "workingSetBytes": 1000, "privateBytes": 500, "processCount": 1, "measuredProcessCount": 1}]}}],
        "nextCursor": null})"));
}

TEST_F(AnomalyEpisodesTest, AnEpisodeThatOverlapsTheRangeIsReturnedWholeWithThePeakOfAllItsTicks) {
    passesAt(100, 110, 20);
    passAt(110, 99); // The peak, before some of the ranges.
    passesAt(111, 120, 92);
    passesAt(120, 125, 20);
    const json whole = episodesIn(0, 1'000);
    ASSERT_EQ(whole.size(), 1u);
    EXPECT_EQ(whole[0].at("startUtcMs"), 110'000);
    EXPECT_EQ(whole[0].at("endUtcMs"), 120'000);
    EXPECT_EQ(whole[0].at("peak"), json({{"percent", 99.0}, {"utcMs", 110'000}}));

    EXPECT_EQ(episodesIn(115, 1'000), whole) << "began before the range";
    EXPECT_EQ(episodesIn(0, 112), whole) << "ended after it";
    EXPECT_EQ(episodesIn(114, 115), whole) << "both";
    EXPECT_EQ(episodesIn(119, 1'000), whole) << "its last second";
    EXPECT_EQ(episodesIn(0, 110), json::array()) << "the range ends as it starts";
    EXPECT_EQ(episodesIn(120, 1'000), json::array()) << "the range starts as it ends";
}

TEST_F(AnomalyEpisodesTest, EpisodesOfTheSameTypeStayApartAndOfDifferentTypesMayOverlap) {
    passesAt(100, 103, 95, 50);
    passesAt(103, 106, 20, 50); // The shortest time between two episodes: three samples.
    passesAt(106, 110, 96, 94);
    passAt(110, 30, 97);
    passesAt(111, 115, 30, 95);
    passesAt(115, 118, 30, 50);

    const json episodes = episodesIn(0, 1'000);
    ASSERT_EQ(episodes.size(), 3u) << episodes;
    const auto expect = [&](int index, const char* type, int start, int end, double peak, int peakAt) {
        const json& episode = episodes.at(index);
        EXPECT_EQ(episode.at("type"), type) << index;
        EXPECT_EQ(episode.at("startUtcMs"), start * 1'000) << index;
        EXPECT_EQ(episode.at("endUtcMs"), end * 1'000) << index;
        EXPECT_EQ(episode.at("peak"), json({{"percent", peak}, {"utcMs", peakAt * 1'000}})) << index;
    };
    expect(0, "HighCpu", 100, 103, 95, 100);
    expect(1, "HighCpu", 106, 110, 96, 106);
    expect(2, "HighMemory", 106, 115, 97, 110);
}

TEST_F(AnomalyEpisodesTest, ASamplingDelayIsASingleMoment) {
    passAt(100, 20);
    passAt(104, 20);
    EXPECT_EQ(episodesIn(0, 1'000), json::parse(R"([{"type": "SamplingDelay", "occurredUtcMs": 104000,
        "delayMilliseconds": 4000.0, "processContext": {"sampledUtcMs": 104000, "groups": [{"name": "Cursor",
            "cpuUsagePercent": 10.0, "workingSetBytes": 1000, "privateBytes": 500, "processCount": 1,
            "measuredProcessCount": 1}]}}])"));
    EXPECT_EQ(episodesIn(104, 105).size(), 1u);
    EXPECT_EQ(episodesIn(101, 104), json::array());
    EXPECT_EQ(episodesIn(105, 1'000), json::array());
}

/** What a client follows to read every page, `limit` episodes at a time. */
class AnomalyEpisodePagesTest : public AnomalyEpisodesTest {
protected:
    [[nodiscard]] json readAllPages(json params, int limit) const {
        json all = json::array();
        params["limit"] = limit;
        do {
            const json page = answerTo(params);
            EXPECT_LE(page.at("episodes").size(), static_cast<std::size_t>(limit));
            for (const json& episode : page.at("episodes")) all.push_back(episode);
            params["cursor"] = page.at("nextCursor");
            if (all.size() > 1'000) throw std::runtime_error("Paging never ended");
        } while (!params["cursor"].is_null());
        return all;
    }
};

TEST_F(AnomalyEpisodePagesTest, FollowingTheCursorReturnsEachEpisodeOnceWhateverTheLimit) {
    // CPU and memory episodes that start together, so pages split ties, with sampling delays between them.
    int second = 100;
    for (int episode = 0; episode < 20; ++episode) {
        passesAt(second, second + 5, 91 + episode % 5, 95);
        passesAt(second + 5, second + 10, 20, 50);
        second += 13;
    }
    const json everything{{"from", 0}, {"to", 1'000'000}};
    const json whole = answerTo(everything);
    EXPECT_TRUE(whole.at("nextCursor").is_null());
    ASSERT_EQ(whole.at("episodes").size(), 59u);
    for (const int limit : {1, 2, 7, 58, 59, 200}) {
        EXPECT_EQ(readAllPages(everything, limit), whole.at("episodes")) << limit;
    }

    json memory = everything;
    memory["types"] = {"HighMemory"};
    const json filtered = readAllPages(memory, 3);
    ASSERT_EQ(filtered.size(), 20u);
    for (const json& episode : filtered) EXPECT_EQ(episode.at("type"), "HighMemory");
    memory["types"] = {"HighCpu", "SamplingDelay"};
    EXPECT_EQ(readAllPages(memory, 200).size(), 39u);
}

TEST_F(AnomalyEpisodesTest, MalformedParametersAreRefused) {
    passAt(100, 20);
    const json range{{"from", 0}, {"to", 1'000}};
    const auto with = [&range](const char* name, json value) {
        json params = range;
        params[name] = std::move(value);
        return params;
    };
    for (const json& params : {json{{"from", 0}}, with("to", -1), with("types", "HighCpu"), with("types", {"Unknown"}),
            with("groups", {"Cursor"}), with("limit", 0), with("limit", 201), with("cursor", "x"), with("cursor", 5)}) {
        const Response response = request(params);
        ASSERT_TRUE(response.error) << params << response.raw;
        EXPECT_EQ(response.error->kind, ErrorKind::InvalidParams) << params;
    }
    EXPECT_EQ(episodesIn(0, 0), json::array());
}

/** What tells one episode from another and where it ended, without its captured process groups. */
[[nodiscard]] json outline(const json& episodes) {
    json outlines = json::array();
    for (const json& episode : episodes) {
        const json& peak = episode.at("peak");
        outlines.push_back({episode.at("startUtcMs"), episode.at("endUtcMs"), episode.at("endState"),
            episode.at("lastHeldUtcMs"), peak.is_null() ? peak : peak.at("percent")});
    }
    return outlines;
}

TEST_F(AnomalyEpisodesTest, AnEpisodeInProgressSaysSoUntilItsEndIsSaved) {
    passesAt(100, 102, 95);
    EXPECT_EQ(episodesIn(0, 1'000), json::array()); // Two samples do not confirm an episode.
    passAt(102, 97);
    EXPECT_EQ(outline(episodesIn(0, 1'000)), json::parse(R"([[100000, null, "InProgress", 102000, 97.0]])"));
    passesAt(103, 120, 92);
    passesAt(120, 122, 20); // Still not confirmed to have ended.
    const json inProgress = json::parse(R"([[100000, null, "InProgress", 121000, 97.0]])");
    EXPECT_EQ(outline(episodesIn(0, 1'000)), inProgress);
    EXPECT_EQ(outline(episodesIn(115, 1'000)), inProgress);
    EXPECT_TRUE(episodesIn(0, 1'000)[0].at("endProcessContext").is_null());
    passAt(122, 20);
    EXPECT_EQ(outline(episodesIn(0, 1'000)), json::parse(R"([[100000, 120000, "Observed", null, 97.0]])"));
}

TEST_F(AnomalyEpisodesTest, AnEpisodeIsInProgressFromTheMomentItsStartIsSaved) {
    std::vector<json> seen;
    afterCommit = [&] { seen.push_back(outline(episodesIn(0, 1'000))); };
    passesAt(100, 104, 95);
    // Also in the moment before the monitor has published the tick that started it.
    const json started = json::parse(R"([[100000, null, "InProgress", 102000, 95.0]])");
    ASSERT_EQ(seen.size(), 4u);
    EXPECT_EQ(seen[1], json::array());
    EXPECT_EQ(seen[2], started);
}

TEST_F(AnomalyEpisodesTest, AnEpisodeWhoseOwnerEndedHasNoObservedEndAndIsNotJoinedToTheNext) {
    passesAt(100, 110, 95);
    startOwner();
    passesAt(140, 150, 99);
    const json split = json::parse(R"([[100000, null, "NotObserved", 109000, 95.0],
        [140000, null, "InProgress", 149000, 99.0]])");
    EXPECT_EQ(outline(episodesIn(0, 1'000)), split);
    passesAt(150, 155, 20);
    EXPECT_EQ(outline(episodesIn(0, 1'000)), json::parse(R"([[100000, null, "NotObserved", 109000, 95.0],
        [140000, 150000, "Observed", null, 99.0]])"));
    // It overlaps what begins by the last tick it was seen on, and nothing later.
    EXPECT_EQ(episodesIn(109, 130).size(), 1u);
    EXPECT_EQ(episodesIn(110, 130), json::array());
}

TEST_F(AnomalyEpisodesTest, AnEpisodeWithoutAnObservedEndStaysSoWhenTheNextOwnerSeesNone) {
    passesAt(100, 110, 95, 95);
    startOwner();
    passesAt(140, 150, 20);
    const json ended = json::parse(R"([[100000, null, "NotObserved", 109000, 95.0], [100000, null, "NotObserved", 109000, 95.0]])");
    EXPECT_EQ(outline(episodesIn(0, 1'000)), ended);
    EXPECT_EQ(episodesIn(109, 130).size(), 2u);
    EXPECT_EQ(episodesIn(110, 130), json::array());
}

TEST_F(AnomalyEpisodesTest, AnEpisodeNeverSpansARecoveryAndIsAnsweredWhileRecoveringAndFailed) {
    passesAt(100, 110, 95);
    isSavingRefused = true;
    passAt(110, 95); // Kept, and saved once saving works again.
    ASSERT_EQ(owner->monitor.state(), MonitoringState::Recovering);
    passAt(111, 99); // The first attempt fails as well: a new generation began.
    json answer = answerTo({{"from", 0}, {"to", 1'000'000}});
    EXPECT_EQ(answer.at("monitoringState"), "Recovering");
    EXPECT_EQ(outline(answer.at("episodes")), json::parse(R"([[100000, null, "NotObserved", 109000, 95.0]])"));
    isSavingRefused = false;
    passesAt(113, 120, 99);
    ASSERT_EQ(owner->monitor.state(), MonitoringState::Operating);
    EXPECT_EQ(outline(episodesIn(0, 1'000)), json::parse(R"([[100000, null, "NotObserved", 110000, 95.0],
        [113000, null, "InProgress", 119000, 99.0]])"));

    isSavingRefused = true;
    for (const int second : {120, 121, 123, 127}) passAt(second, 99);
    answer = answerTo({{"from", 0}, {"to", 1'000'000}});
    EXPECT_EQ(answer.at("monitoringState"), "Failed");
    EXPECT_EQ(outline(answer.at("episodes")), json::parse(R"([[100000, null, "NotObserved", 110000, 95.0],
        [113000, null, "NotObserved", 119000, 99.0]])"));
}

TEST_F(AnomalyEpisodesTest, AnEpisodeGoesOnAcrossASuspension) {
    passesAt(100, 110, 95);
    notifyPower(detail::PowerEvent::Suspend);
    now = std::chrono::steady_clock::time_point{2000s};
    notifyPower(detail::PowerEvent::Resume);
    passesAt(2000, 2010, 97);
    EXPECT_EQ(outline(episodesIn(0, 10'000)), json::parse(R"([[100000, null, "InProgress", 2009000, 97.0]])"));
    passesAt(2010, 2015, 20);
    EXPECT_EQ(outline(episodesIn(500, 600)), json::parse(R"([[100000, 2010000, "Observed", null, 97.0]])"));
}

TEST_F(AnomalyEpisodesTest, AnEpisodeWithoutAnObservedEndStopsBeforeTheNextGenerationAlsoWhenTheMachineSleptMeanwhile) {
    passesAt(100, 110, 95);
    isSavingRefused = true;
    passAt(110, 95);
    notifyPower(detail::PowerEvent::Suspend);
    now = std::chrono::steady_clock::time_point{2000s};
    notifyPower(detail::PowerEvent::Resume);
    isSavingRefused = false;
    passesAt(2000, 2010, 20); // One suspension gap covers the recovery too, so only the ticks tell.
    const json gaps = MonitoringClient(channel).request("gaps", {{"from", 0}, {"to", 10'000'000}}).result->at("gaps");
    ASSERT_EQ(gaps.size(), 1u);
    ASSERT_EQ(gaps[0].at("cause"), "Suspension");
    EXPECT_EQ(outline(episodesIn(0, 10'000)), json::parse(R"([[100000, null, "NotObserved", 110000, 95.0]])"));
    EXPECT_EQ(episodesIn(1'000, 10'000), json::array());
}

TEST_F(AnomalyEpisodePagesTest, AnEpisodeWhoseStartIsNoLongerSavedSaysSoAndGivesNoTime) {
    passesAt(100, 110, 95);
    passAt(110, 99); // Deleted with the ticks before 115, so no peak any more.
    passesAt(111, 120, 92);
    passAt(120, 93.5);
    passesAt(121, 130, 92);
    passesAt(130, 140, 20);
    passesAt(140, 150, 20, 95);
    SQLiteStore(database).pruneBefore(std::chrono::system_clock::time_point{115s});

    json episodes = episodesIn(0, 1'000);
    ASSERT_EQ(episodes.size(), 2u) << episodes;
    EXPECT_FALSE(episodes[0].at("endProcessContext").is_null());
    episodes[0].erase("endProcessContext");
    EXPECT_EQ(episodes[0], json::parse(R"({"type": "HighCpu", "startUtcMs": null, "startState": "NotSaved",
        "endUtcMs": 130000, "endState": "Observed", "lastHeldUtcMs": null, "peak": {"percent": 93.5, "utcMs": 120000},
        "startProcessContext": null})"));
    EXPECT_EQ(episodes[1].at("startUtcMs"), 140'000);

    EXPECT_EQ(episodesIn(120, 125).size(), 1u);
    EXPECT_EQ(episodesIn(50, 116).size(), 1u);
    EXPECT_EQ(episodesIn(130, 135), json::array());
    EXPECT_EQ(episodesIn(50, 115), json::array()) << "nothing saved shows that it held then";
    EXPECT_EQ(readAllPages({{"from", 0}, {"to", 1'000'000}}, 1), episodesIn(0, 1'000));
}

TEST_F(AnomalyEpisodePagesTest, EpisodesInProgressWhoseStartsAreNoLongerSavedAreStillReturned) {
    passesAt(100, 110, 99, 99);
    passesAt(110, 130, 95, 93);
    SQLiteStore(database).pruneBefore(std::chrono::system_clock::time_point{115s});
    const json episodes = episodesIn(0, 1'000);
    ASSERT_EQ(episodes.size(), 2u) << episodes;
    for (const json& episode : episodes) {
        EXPECT_TRUE(episode.at("startUtcMs").is_null());
        EXPECT_EQ(episode.at("startState"), "NotSaved");
        EXPECT_EQ(episode.at("endState"), "InProgress");
        EXPECT_EQ(episode.at("lastHeldUtcMs"), 129'000);
        EXPECT_EQ(episode.at("peak"), json({{"percent", episode.at("type") == "HighCpu" ? 95.0 : 93.0}, {"utcMs", 115'000}}));
    }
    EXPECT_EQ(readAllPages({{"from", 0}, {"to", 1'000'000}}, 1), episodes);
    EXPECT_EQ(answerTo({{"from", 0}, {"to", 1'000'000}, {"types", {"HighMemory"}}}).at("episodes").size(), 1u);

    // Once the end is saved, that is how it is returned, once.
    passesAt(130, 133, 20, 93);
    const json ended = answerTo({{"from", 0}, {"to", 1'000'000}, {"types", {"HighCpu"}}}).at("episodes");
    EXPECT_EQ(outline(ended), json::parse(R"([[null, 130000, "Observed", null, 95.0]])"));
}

TEST_F(AnomalyEpisodesTest, AnEndIsNeverJoinedToTheStartOfAnEarlierGeneration) {
    passesAt(100, 110, 95);
    startOwner();
    passesAt(140, 150, 99);
    passesAt(150, 155, 20);
    // The second generation's start is lost, which leaves its end after the first one's start.
    executeSql("DELETE FROM anomalies WHERE occurred_utc_ms=140000");
    EXPECT_EQ(outline(episodesIn(0, 1'000)), json::parse(R"([[null, 150000, "Observed", null, 99.0],
        [100000, null, "NotObserved", 109000, 95.0]])"));
}

TEST_F(AnomalyEpisodesTest, ThePeakIsAbsentNotZeroOnceTheTicksAreGone) {
    passesAt(100, 110, 95);
    passesAt(110, 115, 20);
    passesAt(115, 120, 95);
    startOwner();
    passesAt(140, 145, 20);
    passesAt(145, 150, 97);
    executeSql("DELETE FROM ticks");
    // The gap after the second one still tells when it was last seen.
    EXPECT_EQ(outline(episodesIn(0, 1'000)), json::parse(R"([[100000, 110000, "Observed", null, null],
        [115000, null, "NotObserved", 119000, null], [145000, null, "InProgress", null, null]])"));
    EXPECT_EQ(episodesIn(119, 130).size(), 1u);
}

}  // namespace
