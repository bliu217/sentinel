#include "storage/tick_block_unpacker.h"

#include <gtest/gtest.h>
#include <windows.h>

#include <bit>
#include <future>
#include <memory>
#include <system_error>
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

/** How many helpers this process may have. */
[[nodiscard]] int helpersHere() {
    DWORD_PTR usable{};
    DWORD_PTR present{};
    EXPECT_TRUE(GetProcessAffinityMask(GetCurrentProcess(), &usable, &present));
    return limitHelpers(std::popcount(usable));
}

const std::vector<std::int64_t> ONE_TO_SIX{1, 2, 3, 4, 5, 6};

TEST(TickBlockUnpacker, GivesBlocksInOrderWithAndWithoutHelpers) {
    for (const bool mayUseHelpers : {true, false}) {
        TickBlockUnpacker unpacker(TickBlockExtent::Everything, mayUseHelpers);
        EXPECT_EQ(unpackIds(unpacker, 6), ONE_TO_SIX);
    }
}

TEST(TickBlockUnpacker, UnpacksByItselfWhenNoThreadCanStart) {
    int attempts = 0;
    const auto failToStart = [&attempts](const std::function<void()>&) -> std::future<void> {
        ++attempts;
        throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
    };
    // More often than there are helpers: a failed start must not use one up.
    for (int query = 0; query < 20; ++query) {
        TickBlockUnpacker unpacker(TickBlockExtent::Everything, true, failToStart);
        EXPECT_EQ(unpackIds(unpacker, 6), ONE_TO_SIX);
    }
    EXPECT_EQ(attempts >= 20, helpersHere() > 0);
}

TEST(TickBlockUnpacker, LimitsTheHelpersOfAllQueriesTogether) {
    int started = 0;
    // Counts a helper and runs it only when it is waited for, so each keeps its place until then.
    const auto startLater = [&started](std::function<void()> work) {
        ++started;
        return std::async(std::launch::deferred, std::move(work));
    };
    std::vector<std::unique_ptr<TickBlockUnpacker>> queries;
    for (int query = 0; query < 4; ++query) {
        queries.push_back(std::make_unique<TickBlockUnpacker>(TickBlockExtent::Everything, true, startLater));
        EXPECT_EQ(unpackIds(*queries.back(), 6), ONE_TO_SIX);
    }
    const int limit = helpersHere();
    EXPECT_EQ(started, limit);
    // Their places are free again once the queries end.
    queries.clear();
    TickBlockUnpacker next(TickBlockExtent::Everything, true, startLater);
    EXPECT_EQ(unpackIds(next, 6), ONE_TO_SIX);
    EXPECT_EQ(started > limit, limit > 0);
}

TEST(TickBlockUnpacker, LeavesProcessorsToSamplingAndToEachQuery) {
    // Four queries at once and sampling take five.
    EXPECT_EQ(limitHelpers(0), 0);
    EXPECT_EQ(limitHelpers(2), 0);
    EXPECT_EQ(limitHelpers(5), 0);
    EXPECT_EQ(limitHelpers(8), 3);
    EXPECT_EQ(limitHelpers(16), 5);
    EXPECT_EQ(limitHelpers(128), 5);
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
