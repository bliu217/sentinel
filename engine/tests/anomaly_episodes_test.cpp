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

void executeSql(const std::filesystem::path& database, const char* sql) {
    sqlite3* opened = nullptr;
    const int result = sqlite3_open16(database.c_str(), &opened);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(opened, &sqlite3_close);
    ASSERT_EQ(result, SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(opened, sql, nullptr, nullptr, nullptr), SQLITE_OK) << sqlite3_errmsg(opened);
}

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
    [[nodiscard]] bool maintainHistory(std::chrono::system_clock::time_point, const std::function<bool()>&) override { return false; }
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
                  [this] { return monitor.episodesInProgress(); }),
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
            "peak": {"percent": 99.5, "utcMs": 110000, "isPartial": false},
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
    EXPECT_EQ(whole[0].at("peak"), json({{"percent", 99.0}, {"utcMs", 110'000}, {"isPartial", false}}));

    EXPECT_EQ(episodesIn(115, 1'000), whole) << "began before the range";
    EXPECT_EQ(episodesIn(0, 112), whole) << "ended after it";
    EXPECT_EQ(episodesIn(114, 115), whole) << "both";
    EXPECT_EQ(episodesIn(119, 1'000), whole) << "its last second";
    EXPECT_EQ(episodesIn(0, 110), json::array()) << "the range ends as it starts";
    EXPECT_EQ(episodesIn(120, 1'000), json::array()) << "the range starts as it ends";
    EXPECT_EQ(episodesIn(115, 115), json::array()) << "an empty range";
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
        EXPECT_EQ(episode.at("peak"), json({{"percent", peak}, {"utcMs", peakAt * 1'000}, {"isPartial", false}})) << index;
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

/** Pack every whole 5 minutes of ticks that ended by `before`. */
void packBefore(SQLiteStore& store, seconds before) {
    while (const auto run = store.findPackableTicks(std::chrono::system_clock::time_point{before}, 5min)) {
        ASSERT_TRUE(store.packTicks(*run).value_or(0) > 0);
    }
}

/** Ask for episodes of a database without an owner of its own; an error answers only its kind and reason. */
[[nodiscard]] json askDirectly(const std::filesystem::path& database, const json& params,
    detail::HistoryInputs inputs = {.timeLimit = 1min}, std::function<EpisodesInProgress()> readLive = {}) {
    const HistoryQueries history(database, [] { return MonitoringState::Operating; }, 1s, std::move(inputs), std::move(readLive));
    const auto answer = history.answer("episodes", params).value();
    if (const auto* error = std::get_if<ProtocolError>(&answer)) return {{"kind", error->kind == ErrorKind::Unavailable},
        {"timeout", error->reason == ErrorReason::Timeout}, {"unreadable", error->reason == ErrorReason::Unreadable}};
    return std::get<json>(answer);
}

/** Also asks about history that is packed, for what depends on which ticks an episode has. */
class AnomalyEpisodeTicksTest : public AnomalyEpisodesTest {
protected:
    /** The outline of the episodes between two seconds, which must be the same once every tick is packed. */
    [[nodiscard]] json outlineHoweverPacked(int from, int to) {
        const auto live = owner ? owner->monitor.episodesInProgress() : EpisodesInProgress{};
        owner.reset();
        const auto packed = directory / "packed.db";
        std::filesystem::copy_file(database, packed, std::filesystem::copy_options::overwrite_existing);
        {
            SQLiteStore store(packed);
            packBefore(store, 100'000s);
        }
        EXPECT_EQ(readInteger(packed, "SELECT count(*) FROM ticks"), 0);
        const json range{{"from", from * 1'000}, {"to", to * 1'000}};
        const auto readLive = [&live] { return live; };
        const json episodes = askDirectly(database, range, {.timeLimit = 1min}, readLive).at("episodes");
        EXPECT_EQ(askDirectly(packed, range, {.timeLimit = 1min}, readLive).at("episodes"), episodes);
        return outline(episodes);
    }
    /** Fail to save the tick of `second`, which is saved once the machine has slept until `wakeUp`. */
    void recoverWhileAsleep(int second, int wakeUp) {
        isSavingRefused = true;
        passAt(second, 95);
        sleepUntil(wakeUp);
        isSavingRefused = false;
    }
    void sleepUntil(int wakeUp) {
        notifyPower(detail::PowerEvent::Suspend);
        now = std::chrono::steady_clock::time_point{seconds(wakeUp)};
        notifyPower(detail::PowerEvent::Resume);
    }
    /** Run passes in `[first, last)` that neither start nor stop an episode. */
    void unsteadyPassesAt(int first, int last) {
        for (int second = first; second < last; ++second) passAt(second, second % 2 != 0 ? 99.9 : 20);
    }
};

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

TEST_F(AnomalyEpisodesTest, AnEpisodeOfAnOwnerThatFailedHasNoObservedEndAlsoWithoutAnotherRecoveryAttempt) {
    isSavingRefused = true;
    for (const int second : {100, 101, 103}) passAt(second, 20);
    isSavingRefused = false;
    passesAt(107, 113, 95); // The last attempt works, and no other is allowed for a minute.
    ASSERT_EQ(owner->monitor.state(), MonitoringState::Operating);
    isSavingRefused = true;
    passAt(113, 95);
    ASSERT_EQ(owner->monitor.state(), MonitoringState::Failed);

    EXPECT_EQ(outline(episodesIn(0, 1'000)), json::parse(R"([[107000, null, "NotObserved", 112000, 95.0]])"));
    EXPECT_EQ(episodesIn(4'000, 5'000), json::array());
    EXPECT_EQ(MonitoringClient(channel).request("status").result->at("episodesInProgress"), json::array());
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

TEST_F(AnomalyEpisodeTicksTest, AnEpisodeTakesNothingFromAGenerationThatBeganWhileTheMachineSlept) {
    passesAt(100, 110, 95);
    recoverWhileAsleep(110, 2000);
    unsteadyPassesAt(2000, 2100); // The new generation never confirms an episode, nor that it has none.
    passesAt(2100, 2110, 20);
    EXPECT_EQ(outlineHoweverPacked(0, 10'000), json::parse(R"([[100000, null, "NotObserved", 110000, 95.0]])"));
    EXPECT_EQ(outlineHoweverPacked(1'000, 10'000), json::array());
}

TEST_F(AnomalyEpisodeTicksTest, AnEpisodeThatWentOnAfterASuspensionKeepsItsLaterTicksWhenItsEndIsLost) {
    passesAt(100, 110, 95);
    sleepUntil(2000);
    passesAt(2000, 2005, 97); // A new generation would have started an episode of its own here.
    unsteadyPassesAt(2005, 2010);
    EXPECT_EQ(outlineHoweverPacked(0, 10'000), json::parse(R"([[100000, null, "InProgress", 2009000, 99.9]])"));
    startOwner();
    passesAt(2030, 2035, 20);
    EXPECT_EQ(outlineHoweverPacked(0, 10'000), json::parse(R"([[100000, null, "NotObserved", 2009000, 99.9]])"));
}

TEST_F(AnomalyEpisodeTicksTest, AnEpisodeWithoutAnObservedEndIsOnlySaidToHaveHeldForAsLongAsIsKnown) {
    passesAt(100, 110, 95);
    sleepUntil(2000);
    unsteadyPassesAt(2000, 2010); // Of the same generation, but a recovery meanwhile would have left the same.
    startOwner();
    passesAt(2030, 2035, 20);
    EXPECT_EQ(outlineHoweverPacked(0, 10'000), json::parse(R"([[100000, null, "NotObserved", 109000, 95.0]])"));
}

TEST_F(AnomalyEpisodeTicksTest, AnObservedEpisodeStaysWholeWhenTheClockGoesBackOverIt) {
    passesAt(1100, 1120, 95);
    passesAt(1120, 1125, 20);
    clockOffset = -1000s;
    now = std::chrono::steady_clock::time_point{2105s};
    startOwner();
    passesAt(2105, 2110, 20);
    isSavingRefused = true;
    passAt(2110, 20);
    isSavingRefused = false;
    passesAt(2111, 2114, 20); // The gap of this recovery lies within the times of the episode.
    EXPECT_EQ(outlineHoweverPacked(0, 10'000), json::parse(R"([[1100000, 1120000, "Observed", null, 95.0]])"));
}

TEST_F(AnomalyEpisodeTicksTest, AnEpisodeHasNoTicksThatWereSavedAfterItAtItsTimes) {
    passesAt(1100, 1120, 95);
    passesAt(1120, 1200, 20);
    clockOffset = -100s;
    passesAt(1200, 1210, 20);
    passAt(1210, 100);
    passesAt(1211, 1215, 20);
    EXPECT_EQ(outlineHoweverPacked(0, 10'000), json::parse(R"([[1100000, 1120000, "Observed", null, 95.0]])"));
}

TEST_F(AnomalyEpisodeTicksTest, AnEpisodeHasNoTicksThatWereSavedBeforeItAtItsTimes) {
    passesAt(1100, 1105, 20);
    passAt(1105, 100); // When the episode will start.
    passesAt(1106, 1110, 20);
    passAt(1110, 100);
    passesAt(1111, 1200, 20);
    clockOffset = -100s;
    passesAt(1200, 1205, 20);
    passesAt(1205, 1215, 95);
    passesAt(1215, 1220, 20);
    EXPECT_EQ(outlineHoweverPacked(0, 1'110), json::parse(R"([[1105000, 1115000, "Observed", null, 95.0]])"));
}

TEST_F(AnomalyEpisodeTicksTest, AnEpisodeKeepsItsTicksFromBeforeAndAfterTheClockGoesBack) {
    passesAt(1100, 1120, 95);
    clockOffset = -100s;
    passesAt(1120, 1150, 99);
    const json inProgress = json::parse(R"([[1100000, null, "InProgress", 1049000, 99.0]])");
    EXPECT_EQ(outline(episodesIn(0, 10'000)), inProgress);
    EXPECT_EQ(outline(episodesIn(1'040, 1'050)), inProgress) << "where it is now";

    passesAt(1150, 1155, 20);
    const json observed = json::parse(R"([[1100000, 1050000, "Observed", null, 99.0]])");
    EXPECT_EQ(outlineHoweverPacked(0, 10'000), observed);
    for (const auto& [from, to] : {std::pair{1'020, 1'050}, std::pair{1'115, 1'200}}) {
        EXPECT_EQ(outlineHoweverPacked(from, to), observed) << from;
    }
    EXPECT_EQ(outlineHoweverPacked(1'120, 1'200), json::array());
    EXPECT_EQ(outlineHoweverPacked(0, 1'020), json::array());
}

TEST_F(AnomalyEpisodeTicksTest, AnEpisodeWhoseEndIsLostKeepsItsTicksFromAfterTheClockGoesBack) {
    passesAt(1100, 1120, 95);
    clockOffset = -100s;
    passesAt(1120, 1150, 99);
    startOwner();
    passesAt(1160, 1165, 20);
    EXPECT_EQ(outlineHoweverPacked(0, 10'000), json::parse(R"([[1100000, null, "NotObserved", 1049000, 99.0]])"));
}

TEST_F(AnomalyEpisodeTicksTest, AGapSavedAfterTheClockGoesBackDoesNotCutAnEarlierEpisodeShort) {
    passesAt(1100, 1120, 95);
    clockOffset = -1000s;
    now = std::chrono::steady_clock::time_point{2105s};
    startOwner(); // Nothing is known of the end.
    passesAt(2105, 2110, 20);
    isSavingRefused = true;
    passAt(2110, 20);
    isSavingRefused = false;
    passesAt(2111, 2114, 20);
    EXPECT_EQ(outlineHoweverPacked(0, 10'000), json::parse(R"([[1100000, null, "NotObserved", 1119000, 95.0]])"));
}

TEST_F(AnomalyEpisodeTicksTest, AnEpisodeTakesNothingFromTheNextOwnerWhenTheClockLeftNoGapBetweenThem) {
    passesAt(1000, 1100, 20);
    clockOffset = -100s;
    passesAt(1100, 1110, 95);
    startOwner();
    unsteadyPassesAt(1140, 1160);
    passesAt(1160, 1165, 20);
    ASSERT_EQ(readInteger(database, "SELECT count(*) FROM monitoring_gaps"), 0); // That time was recorded before.
    EXPECT_EQ(outlineHoweverPacked(0, 10'000), json::parse(R"([[1000000, null, "NotObserved", 1009000, 95.0]])"));
}

TEST_F(AnomalyEpisodeTicksTest, AnEndIsNotJoinedToAnEarlierStartWhenRetentionDeletedItsOwn) {
    passesAt(1100, 1110, 95);
    clockOffset = -1000s;
    now = std::chrono::steady_clock::time_point{1500s};
    startOwner();
    passesAt(1500, 1700, 97);
    passesAt(1700, 1705, 20);
    // The clock was set back, so the later start is the older one.
    SQLiteStore(database).pruneBefore(std::chrono::system_clock::time_point{600s});
    EXPECT_EQ(outlineHoweverPacked(0, 10'000), json::parse(R"([[null, 700000, "Observed", null, 97.0],
        [1100000, null, "NotObserved", 1109000, 95.0]])"));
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
        "endUtcMs": 130000, "endState": "Observed", "lastHeldUtcMs": null, "peak": {"percent": 93.5, "utcMs": 120000, "isPartial": true},
        "startProcessContext": null})"));
    EXPECT_EQ(episodes[1].at("startUtcMs"), 140'000);

    EXPECT_EQ(episodesIn(120, 125).size(), 1u);
    EXPECT_EQ(episodesIn(50, 116).size(), 1u);
    EXPECT_EQ(episodesIn(130, 135), json::array());
    EXPECT_EQ(episodesIn(50, 115), json::array()) << "nothing saved shows that it held then";
    EXPECT_EQ(readAllPages({{"from", 0}, {"to", 1'000'000}}, 1), episodesIn(0, 1'000));
}

TEST_F(AnomalyEpisodeTicksTest, AnEpisodeKeepsTheTicksThatRetentionLeftAroundItsStart) {
    passesAt(100, 101, 95);
    passAt(101, 99);
    passesAt(102, 110, 92);
    passesAt(110, 115, 20);
    SQLiteStore(database).pruneBefore(std::chrono::system_clock::time_point{101s}); // Its start is saved with second 102.
    EXPECT_EQ(outlineHoweverPacked(0, 1'000), json::parse(R"([[100000, 110000, "Observed", null, 99.0]])"));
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
        EXPECT_EQ(episode.at("peak"), json({{"percent", episode.at("type") == "HighCpu" ? 95.0 : 93.0}, {"utcMs", 115'000}, {"isPartial", true}}));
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
    executeSql(database, "DELETE FROM anomalies WHERE occurred_utc_ms=140000");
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
    executeSql(database, "DELETE FROM ticks");
    // The gap after the second one still tells when it was last seen.
    EXPECT_EQ(outline(episodesIn(0, 1'000)), json::parse(R"([[100000, 110000, "Observed", null, null],
        [115000, null, "NotObserved", 119000, null], [145000, null, "InProgress", null, null]])"));
    EXPECT_EQ(episodesIn(119, 130).size(), 1u);
}

TEST_F(AnomalyEpisodesTest, EpisodesOutliveTicksDeletedForSpaceAndLoseOnlyTheirPeaks) {
    passesAt(100, 110, 95);
    passesAt(110, 680, 20);
    passesAt(680, 690, 97);
    passesAt(690, 700, 20);
    SQLiteStore store(database);
    ASSERT_TRUE(store.makeRoom());
    ASSERT_GT(readInteger(database, "SELECT min(utc_ms) FROM ticks"), 200'000);
    EXPECT_EQ(outline(episodesIn(0, 1'000)), json::parse(R"([[100000, 110000, "Observed", null, null],
        [680000, 690000, "Observed", null, 97.0]])"));

    store.pruneBefore(std::chrono::system_clock::time_point{105s});
    // None of the ticks saved can be of the first one, so those of the time between the two are not read for it.
    while (const auto run = store.findPackableTicks(std::chrono::system_clock::time_point{670s}, 5min)) ASSERT_TRUE(store.packTicks(*run));
    ASSERT_EQ(readInteger(database, "SELECT count(*) FROM tick_blocks"), 1);
    executeSql(database, "UPDATE tick_blocks SET data=zeroblob(length(data))");
    EXPECT_EQ(outline(episodesIn(0, 1'000)), json::parse(R"([[null, 110000, "Observed", null, null],
        [680000, 690000, "Observed", null, 97.0]])"));
    EXPECT_EQ(episodesIn(105, 106).size(), 1u);
    EXPECT_EQ(episodesIn(50, 105), json::array());
}

TEST_F(AnomalyEpisodesTest, APeakSaysWhenSomeOfItsEpisodesTicksWereDeletedForSpace) {
    passesAt(100, 300, 20);
    passAt(300, 99); // The true peak, of which no tick is left.
    passesAt(301, 400, 91);
    passesAt(400, 410, 20);
    passesAt(410, 420, 95);
    const auto peaks = [this] {
        json found = json::array();
        for (const json& episode : episodesIn(0, 1'000)) found.push_back(episode.at("peak"));
        return found;
    };
    const json later{{"percent", 95.0}, {"utcMs", 410'000}, {"isPartial", false}};
    EXPECT_EQ(peaks(), json({{{"percent", 99.0}, {"utcMs", 300'000}, {"isPartial", false}}, later}));
    SQLiteStore store(database);
    ASSERT_TRUE(store.makeRoom());
    const auto oldest = readInteger(database, "SELECT min(utc_ms) FROM ticks");
    ASSERT_GT(oldest, 303'000);
    ASSERT_LT(oldest, 400'000);
    EXPECT_EQ(peaks(), json({{{"percent", 91.0}, {"utcMs", oldest}, {"isPartial", true}}, later}));
    packBefore(store, 100'000s);
    EXPECT_EQ(peaks(), json({{{"percent", 91.0}, {"utcMs", oldest}, {"isPartial", true}}, later}));
}

TEST_F(AnomalyEpisodesTest, AWholePeakIsNotPartialWhenAnOlderVersionRoundedTheStart) {
    passesAt(100, 110, 20);
    passesAt(110, 120, 95);
    passesAt(120, 125, 20);
    executeSql(database, "UPDATE anomalies SET occurred_utc_ms=occurred_utc_ms+3");
    EXPECT_EQ(episodesIn(0, 1'000).at(0).at("peak").at("isPartial"), false);
}

TEST_F(AnomalyEpisodesTest, TheSameHistoryAnswersTheSameHoweverMuchIsPacked) {
    passesAt(0, 30, 95); // Cut by retention below.
    passesAt(30, 40, 20);
    // Across blocks, its peak deep inside, beside short ones of the other type, two of them in one block.
    passesAt(40, 500, 91, 50);
    passAt(500, 99.25, 95);
    passesAt(501, 505, 91, 95);
    passesAt(505, 520, 91, 50);
    passesAt(520, 530, 92, 97);
    passesAt(530, 900, 92, 50);
    passesAt(900, 910, 20, 50);
    passesAt(910, 930, 94, 50);
    startOwner();
    passesAt(1000, 1010, 20, 50);
    passesAt(1010, 1100, 20, 92);
    clockOffset = -500s; // The clock goes back, so blocks overlap.
    passesAt(1100, 1110, 98, 50);
    passesAt(1110, 1500, 20, 50);
    passesAt(1500, 1600, 93, 50);
    const EpisodesInProgress live = owner->monitor.episodesInProgress();
    ASSERT_EQ(live.saved.size(), 1u);
    SQLiteStore(database).pruneBefore(std::chrono::system_clock::time_point{10s});
    owner.reset();

    std::vector<std::filesystem::path> databases;
    for (const int packedUntil : {0, 620, 10'000}) {
        databases.push_back(directory / (std::to_string(packedUntil) + ".db"));
        std::filesystem::copy_file(database, databases.back());
        SQLiteStore store(databases.back());
        packBefore(store, seconds(packedUntil));
        EXPECT_EQ(readInteger(databases.back(), "SELECT count(*) FROM ticks") == 0, packedUntil == 10'000);
    }
    EXPECT_GT(readInteger(databases[1], "SELECT count(*) FROM ticks"), 0);
    EXPECT_GT(readInteger(databases[1], "SELECT count(*) FROM tick_blocks"), 0);

    std::vector<json> questions;
    for (const auto& [from, to] : std::vector<std::pair<int, int>>{{0, 10'000}, {0, 5}, {20, 25}, {450, 460}, {503, 525}, {925, 950}, {930, 990}, {1'050, 2'000}}) {
        for (const json& types : {json::array(), json{"HighCpu"}, json{"HighMemory", "SamplingDelay"}}) {
            for (const int limit : {2, 200}) {
                questions.push_back({{"from", from * 1'000}, {"to", to * 1'000}, {"types", types}, {"limit", limit}});
            }
        }
    }
    const auto readLive = [&live] { return live; };
    for (const json& question : questions) {
        const json expected = askDirectly(databases[0], question, {.timeLimit = 1min}, readLive);
        ASSERT_TRUE(expected.contains("episodes")) << question << expected;
        for (const auto& other : databases) EXPECT_EQ(askDirectly(other, question, {.timeLimit = 1min}, readLive), expected) << other << question;
    }
    const json packed = askDirectly(databases[2], questions[1], {.timeLimit = 1min}, readLive).at("episodes");
    json outlined = json::array();
    for (const json& episode : packed) {
        if (episode.at("type") != "SamplingDelay") outlined.push_back(outline(json::array({episode}))[0]);
    }
    EXPECT_EQ(outlined, json::parse(R"([[null, 30000, "Observed", null, 95.0], [40000, 900000, "Observed", null, 99.25],
        [500000, 505000, "Observed", null, 95.0], [520000, 530000, "Observed", null, 97.0],
        [600000, 610000, "Observed", null, 98.0], [910000, null, "NotObserved", 929000, 94.0],
        [1000000, null, "InProgress", 1099000, 93.0], [1010000, 600000, "Observed", null, 92.0]])"));
}

/** Asks about history saved without an owner. */
class AnomalyEpisodesQueryTest : public testing::Test {
protected:
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() / ("sentinel-episodes-" + std::to_string(GetCurrentProcessId()));
    const std::filesystem::path database = directory / "sentinel.db";
    std::optional<SQLiteStore> store;

    void SetUp() override {
        std::filesystem::create_directories(directory);
        store.emplace(database);
    }
    void TearDown() override {
        store.reset();
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    /** Save the tick of `second`. An episode of high CPU starts with that of second 0. */
    void saveTick(int second, double cpu) {
        const std::chrono::system_clock::time_point utc{seconds(second)};
        std::vector<sentinel::attribution::AnomalyEvent> events;
        if (second == 0) events.push_back({.detection = {.type = sentinel::detection::EventType::HighCpu,
            .state = sentinel::detection::EventState::Started, .value = cpu, .occurredAtUtc = utc}, .observedAt = {.utc = utc}});
        store->writeTick(utc, sentinel::telemetry::SystemSample{.cpuUsagePercent = cpu,
            .memoryUsedBytes = 50, .memoryAvailableBytes = 50, .utcTimestamp = utc}, std::nullopt, events);
    }
};

TEST_F(AnomalyEpisodesQueryTest, GivesUpAtItsTimeLimitWhileUnpacking) {
    constexpr int BLOCKS = 200;
    for (int second = 0; second < 300 * BLOCKS; second += 300) {
        for (int tick = 0; tick < 3; ++tick) saveTick(second + tick, 95);
    }
    packBefore(*store, seconds(300 * BLOCKS));
    // The query's clock advances by 25 ms each time the query looks at it, so 80 looks reach the limit.
    std::int64_t readings = 0;
    const json answer = askDirectly(database, {{"from", 0}, {"to", 1'000}}, {.steadyNow = [&] {
        return std::chrono::steady_clock::time_point{25ms * readings++};
    }});
    EXPECT_EQ(answer, json({{"kind", true}, {"timeout", true}, {"unreadable", false}}));
    EXPECT_LT(readings * 25ms, 2'200ms);
}

TEST_F(AnomalyEpisodesQueryTest, ReadsEachTickWhileTicksArePackedAndRefusesDamagedOnesItNeeds) {
    for (int second = 0; second < 3'000; ++second) saveTick(second, second == 1'000 ? 99 : 95);
    int packedMeanwhile = 0;
    const json everything{{"from", 0}, {"to", 1'000}};
    const json answer = askDirectly(database, everything, {.steadyNow = [&] {
        const auto run = store->findPackableTicks(std::chrono::system_clock::time_point{3'000s}, 5min);
        if (run && store->packTicks(*run)) ++packedMeanwhile;
        return std::chrono::steady_clock::time_point{};
    }});
    const json expected = json::parse(R"([[0, null, "NotObserved", 2999000, 99.0]])");
    EXPECT_EQ(outline(answer.at("episodes")), expected);
    EXPECT_GT(packedMeanwhile, 2);
    EXPECT_EQ(outline(askDirectly(database, everything).at("episodes")), expected);

    executeSql(database, "UPDATE tick_blocks SET data=zeroblob(length(data)) WHERE first_utc_ms=600000");
    EXPECT_EQ(askDirectly(database, everything), json({{"kind", true}, {"timeout", false}, {"unreadable", true}}));
    EXPECT_EQ(askDirectly(database, {{"from", 0}, {"to", 1'000}, {"types", {"HighMemory"}}}).at("episodes"), json::array());
}

TEST_F(AnomalyEpisodesTest, ADatabaseOfAnOlderVersionIsAnsweredUnchanged) {
    passesAt(100, 110, 95);
    passesAt(110, 120, 20);
    passesAt(120, 130, 97);
    startOwner();
    passesAt(140, 145, 20);
    owner.reset();
    executeSql(database, "DROP TABLE monitoring_gaps; DROP TABLE anomaly_process_groups; DROP TABLE anomaly_process_context");
    EXPECT_EQ(outline(askDirectly(database, {{"from", 0}, {"to", 1'000'000}}).at("episodes")), json::parse(
        R"([[100000, 110000, "Observed", null, 95.0], [120000, null, "NotObserved", 129000, 97.0]])"));
    EXPECT_EQ(askDirectly(database, {{"from", 130'000}, {"to", 1'000'000}}).at("episodes"), json::array());
}

}  // namespace
