#pragma once

#include "storage/tick_block.h"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <vector>

namespace sentinel::storage {

/**
 * How many helper threads all queries of this process have together, by how many logical processors it
 * may use. Only processors left over when each query the owner answers at once and sampling have one get
 * a helper, so that helpers never compete with a sampling pass or a save, which no reader may delay (ADR 0003).
 */
[[nodiscard]] int limitHelpers(int processorCount);

/** Runs `work` on another thread, or throws when it cannot. The result says when it is done. */
using ThreadStarter = std::function<std::future<void>(std::function<void()> work)>;

[[nodiscard]] std::future<void> startThread(std::function<void()> work);

/**
 * Unpacks the blocks of one query in the order they were added. The thread that asks for them does its
 * share, and helper threads unpack those it has not reached. Without helpers, because others have them
 * all or none can start, it only takes longer.
 */
class TickBlockUnpacker {
public:
    /** With `mayUseHelpers` false, every block is unpacked when it is taken. */
    TickBlockUnpacker(TickBlockExtent extent, bool mayUseHelpers, ThreadStarter starter = startThread);
    /** Waits for the blocks being unpacked, but not for those not begun. */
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
    /** Start a helper unless this process has all it may. */
    void startHelper();

    TickBlockExtent extent_;
    bool mayUseHelpers_;
    ThreadStarter starter_;
    /** Guards `blocks_`. Whoever set a block's `isBegun` alone unpacks it, until `isDone` is set. */
    mutable std::mutex mutex_;
    std::condition_variable blockDone_;
    std::deque<std::shared_ptr<Block>> blocks_;
    std::vector<std::future<void>> helpers_;
};

}  // namespace sentinel::storage
