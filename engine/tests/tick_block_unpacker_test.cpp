#include "storage/tick_block_unpacker.h"

#include <gtest/gtest.h>
#include <windows.h>

#include <bit>
#include <chrono>
#include <memory>
#include <vector>

namespace {

using namespace sentinel::storage;

/** A block of one tick with the id `id`. */
[[nodiscard]] EncodedTickBlock blockOf(std::int64_t id) {
    return encodeTickBlock({.ticks = {{.id = id, .utcMilliseconds = id * 1'000}}});
}

/** Add blocks with the ids 1 to `count`, and take the ids of all of them. */
[[nodiscard]] std::vector<std::int64_t> unpackIds(TickBlockUnpacker& unpacker, std::int64_t count) {
    for (std::int64_t id = 1; id <= count; ++id) unpacker.add(blockOf(id));
    std::vector<std::int64_t> ids;
    while (unpacker.size() != 0) ids.push_back(unpacker.take().ticks.at(0).id);
    return ids;
}

/** How many logical processors this process may use. */
[[nodiscard]] int processorsHere() {
    DWORD_PTR usable{};
    DWORD_PTR present{};
    EXPECT_TRUE(GetProcessAffinityMask(GetCurrentProcess(), &usable, &present));
    return std::popcount(usable);
}

/** A Windows thread pool whose only thread is busy until this is destroyed, so it has none to give. */
class ExhaustedPool {
public:
    ExhaustedPool() {
        SetThreadpoolThreadMaximum(pool_, 1);
        InitializeThreadpoolEnvironment(&environment_);
        SetThreadpoolCallbackPool(&environment_, pool_);
        occupied_ = CreateThreadpoolWork([](PTP_CALLBACK_INSTANCE, void* self, PTP_WORK) {
            auto& pool = *static_cast<ExhaustedPool*>(self);
            SetEvent(pool.busy_);
            WaitForSingleObject(pool.release_, INFINITE);
        }, this, &environment_);
        SubmitThreadpoolWork(occupied_);
        WaitForSingleObject(busy_, INFINITE);
    }
    ~ExhaustedPool() {
        SetEvent(release_);
        WaitForThreadpoolWorkCallbacks(occupied_, FALSE);
        CloseThreadpoolWork(occupied_);
        CloseThreadpool(pool_);
        CloseHandle(busy_);
        CloseHandle(release_);
    }
    ExhaustedPool(const ExhaustedPool&) = delete;
    ExhaustedPool& operator=(const ExhaustedPool&) = delete;
    [[nodiscard]] PTP_CALLBACK_ENVIRON environment() { return &environment_; }

private:
    PTP_POOL pool_{CreateThreadpool(nullptr)};
    TP_CALLBACK_ENVIRON environment_{};
    HANDLE busy_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    HANDLE release_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    PTP_WORK occupied_{};
};

const std::vector<std::int64_t> ONE_TO_SIX{1, 2, 3, 4, 5, 6};

TEST(TickBlockUnpacker, GivesBlocksInOrderWithAndWithoutHelpers) {
    for (const bool mayUseHelpers : {true, false}) {
        TickBlockUnpacker unpacker(TickBlockExtent::Everything, mayUseHelpers);
        EXPECT_EQ(unpackIds(unpacker, 6), ONE_TO_SIX);
    }
}

TEST(TickBlockUnpacker, UnpacksByItselfWhenWindowsHasNoThreadToGive) {
    ExhaustedPool pool;
    {
        TickBlockUnpacker unpacker(TickBlockExtent::Everything, true, pool.environment());
        EXPECT_EQ(unpackIds(unpacker, 6), ONE_TO_SIX);
        // Asked for, as far as there are processors, but none came.
        EXPECT_EQ(countHelpers(), limitHelpers(processorsHere(), 1));
    }
    // What never started is not waited for, and does not count against later queries.
    EXPECT_EQ(countHelpers(), 0);
}

TEST(TickBlockUnpacker, LimitsTheHelpersOfAllQueriesTogether) {
    ExhaustedPool pool;
    std::vector<std::unique_ptr<TickBlockUnpacker>> queries;
    for (int query = 1; query <= 4; ++query) {
        queries.push_back(std::make_unique<TickBlockUnpacker>(TickBlockExtent::Everything, true, pool.environment()));
        EXPECT_EQ(unpackIds(*queries.back(), 6), ONE_TO_SIX);
        EXPECT_LE(countHelpers(), limitHelpers(processorsHere(), 1));
    }
    queries.clear();
    EXPECT_EQ(countHelpers(), 0);
}

TEST(TickBlockUnpacker, HelpersUnpackWhatNobodyHasTaken) {
    if (limitHelpers(processorsHere(), 1) == 0) GTEST_SKIP() << "Too few processors for a helper";
    TickBlockUnpacker unpacker(TickBlockExtent::Everything, true);
    for (std::int64_t id = 1; id <= 6; ++id) unpacker.add(blockOf(id));
    // Each helper leaves only when there is nothing more to begin.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (countHelpers() != 0 && std::chrono::steady_clock::now() < deadline) Sleep(1);
    EXPECT_EQ(countHelpers(), 0);
    EXPECT_EQ(unpacker.take().ticks.at(0).id, 1);
}

TEST(TickBlockUnpacker, LeavesAProcessorToSamplingAndToEachQuery) {
    EXPECT_EQ(limitHelpers(0, 1), 0);
    EXPECT_EQ(limitHelpers(2, 1), 0);
    EXPECT_EQ(limitHelpers(4, 1), 2);
    EXPECT_EQ(limitHelpers(4, 2), 1);
    EXPECT_EQ(limitHelpers(4, 4), 0);
    EXPECT_EQ(limitHelpers(8, 4), 3);
    EXPECT_EQ(limitHelpers(16, 4), 5);
    EXPECT_EQ(limitHelpers(128, 1), 5);
}

TEST(TickBlockUnpacker, ReportsADamagedBlockInItsTurn) {
    for (const bool mayUseHelpers : {true, false}) {
        TickBlockUnpacker unpacker(TickBlockExtent::Everything, mayUseHelpers);
        unpacker.add(blockOf(1));
        EncodedTickBlock damaged = blockOf(2);
        damaged.data.pop_back();
        unpacker.add(std::move(damaged));
        unpacker.add(blockOf(3));
        EXPECT_EQ(unpacker.take().ticks.at(0).id, 1);
        EXPECT_THROW(static_cast<void>(unpacker.take()), TickBlockError);
        EXPECT_EQ(unpacker.take().ticks.at(0).id, 3);
    }
}

}  // namespace
