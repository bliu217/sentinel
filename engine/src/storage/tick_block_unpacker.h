#pragma once

#include "storage/tick_block.h"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>

namespace sentinel::storage {

/**
 * How many helper threads all queries of this process may have together, by how many logical processors it
 * may use and how many queries are running. Only processors left over when each query and sampling have one
 * get a helper, so that helpers do not compete with a sampling pass or a save, which no reader may delay
 * (ADR 0003).
 */
[[nodiscard]] int limitHelpers(int processorCount, int queryCount);

/** How many helpers were asked for and are not done. */
[[nodiscard]] int countHelpers() noexcept;

/**
 * Unpacks the blocks of one query in the order they were added. The thread that asks for them does its
 * share, and helpers, threads of a Windows thread pool, unpack those it has not reached. It never waits for
 * a helper to start, so without any, because others have them all or Windows has no thread to give, it only
 * takes longer.
 */
class TickBlockUnpacker {
public:
    /**
     * With `mayUseHelpers` false, every block is unpacked when it is taken. Helpers come from the process's
     * own pool, or from that of `pool`.
     */
    TickBlockUnpacker(TickBlockExtent extent, bool mayUseHelpers, PTP_CALLBACK_ENVIRON pool = nullptr);
    /** Waits for the blocks being unpacked, but not for those not begun, nor for helpers that never started. */
    ~TickBlockUnpacker();
    TickBlockUnpacker(const TickBlockUnpacker&) = delete;
    TickBlockUnpacker& operator=(const TickBlockUnpacker&) = delete;

    void add(EncodedTickBlock block);
    /** How many blocks were added and not taken yet. */
    [[nodiscard]] std::size_t size() const;
    /** Take the first block, of which there must be one. Throws TickBlockError when it is unreadable. */
    [[nodiscard]] TickBlock take();

private:
    struct Block {
        EncodedTickBlock encoded;
        TickBlock unpacked;
        /** Why it could not be unpacked. */
        std::exception_ptr error;
        bool isBegun{};
        bool isDone{};
    };

    /** Unpack the first block nobody has begun, or return false when there is none. */
    bool unpackOne();
    /** Ask for a helper unless this process has all it may. */
    void startHelper();
    /** What a helper does: unpack blocks until none are left to begin or there are too many helpers. */
    void help() noexcept;
    static void CALLBACK runHelper(PTP_CALLBACK_INSTANCE, void* unpacker, PTP_WORK) noexcept;

    TickBlockExtent extent_;
    bool mayUseHelpers_;
    /** Asks for helpers; null when there are to be none or Windows could not create it. */
    PTP_WORK work_{};
    /** Helpers asked for and not done, each of which counts toward the limit. */
    std::atomic<int> helperCount_{0};
    /** Guards `blocks_`. Whoever set a block's `isBegun` alone unpacks it, until `isDone` is set. */
    mutable std::mutex mutex_;
    std::condition_variable blockDone_;
    std::deque<std::shared_ptr<Block>> blocks_;
};

}  // namespace sentinel::storage
