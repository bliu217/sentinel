#include "storage/tick_block_unpacker.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <utility>

namespace sentinel::storage {
namespace {

/**
 * The most helpers worth having: more hardly make an hour of history faster. Sampling is safe from them
 * because `limitHelpers` leaves it a processor, and not because they are few or give way to it. Measured
 * beside four 7-day queries on 4 processors, 3 helpers made a pass take 28 ms instead of 12, so then there
 * are none. Beside one such query, which gets 2, a pass took 7 ms, against 5.5 ms beside none. Running them
 * below normal priority would protect sampling too, but a helper kept waiting by busy programs could then
 * hold up its query, or sampling itself while it holds the lock of the heap.
 */
constexpr int MAX_HELPERS = 5;

/** Of all queries together. */
std::atomic<int> allHelperCount{0};
/** How many unpackers that may use helpers there are: one for each query that reads a range of ticks. */
std::atomic<int> runningQueryCount{0};

/** The logical processors this process may use, or 0 when Windows does not say. */
[[nodiscard]] int countProcessors() {
    DWORD_PTR usable{};
    DWORD_PTR present{};
    return GetProcessAffinityMask(GetCurrentProcess(), &usable, &present) ? std::popcount(usable) : 0;
}

[[nodiscard]] int currentLimit() {
    static const int processorCount = countProcessors();
    return limitHelpers(processorCount, runningQueryCount.load());
}

/** Count one more helper, unless there are as many as there may be. */
[[nodiscard]] bool reserveHelper() {
    int count = allHelperCount.load();
    do {
        if (count >= currentLimit()) return false;
    } while (!allHelperCount.compare_exchange_weak(count, count + 1));
    return true;
}

}  // namespace

int limitHelpers(int processorCount, int queryCount) {
    constexpr int SAMPLING = 1;
    return std::clamp(processorCount - queryCount - SAMPLING, 0, MAX_HELPERS);
}

int countHelpers() noexcept { return allHelperCount.load(); }

TickBlockUnpacker::TickBlockUnpacker(TickBlockExtent extent, bool mayUseHelpers, PTP_CALLBACK_ENVIRON pool)
    : extent_(extent), mayUseHelpers_(mayUseHelpers) {
    if (!mayUseHelpers_) return;
    ++runningQueryCount;
    work_ = CreateThreadpoolWork(&runHelper, this, pool);
}

TickBlockUnpacker::~TickBlockUnpacker() {
    {
        const std::lock_guard lock(mutex_);
        blocks_.clear();
    }
    if (work_ != nullptr) {
        // Cancels helpers that have not started, and waits for the others.
        WaitForThreadpoolWorkCallbacks(work_, TRUE);
        CloseThreadpoolWork(work_);
    }
    // Those cancelled.
    allHelperCount -= helperCount_.load();
    if (mayUseHelpers_) --runningQueryCount;
}

void TickBlockUnpacker::add(EncodedTickBlock block) {
    auto added = std::make_shared<Block>();
    added->encoded = std::move(block);
    {
        const std::lock_guard lock(mutex_);
        blocks_.push_back(std::move(added));
    }
    startHelper();
}

std::size_t TickBlockUnpacker::size() const {
    const std::lock_guard lock(mutex_);
    return blocks_.size();
}

TickBlock TickBlockUnpacker::take() {
    std::unique_lock lock(mutex_);
    const std::shared_ptr<Block> first = blocks_.front();
    while (!first->isDone) {
        lock.unlock();
        const bool hasUnpacked = unpackOne();
        lock.lock();
        if (!hasUnpacked) blockDone_.wait(lock, [&first] { return first->isDone; });
    }
    blocks_.pop_front();
    if (first->error) std::rethrow_exception(first->error);
    return std::move(first->unpacked);
}

bool TickBlockUnpacker::unpackOne() {
    std::shared_ptr<Block> block;
    {
        const std::lock_guard lock(mutex_);
        for (const std::shared_ptr<Block>& candidate : blocks_) {
            if (candidate->isBegun) continue;
            block = candidate;
            block->isBegun = true;
            break;
        }
    }
    if (!block) return false;
    try {
        block->unpacked = decodeTickBlock(block->encoded, extent_);
    } catch (...) {
        block->error = std::current_exception();
    }
    {
        const std::lock_guard lock(mutex_);
        block->isDone = true;
    }
    blockDone_.notify_one();
    return true;
}

void TickBlockUnpacker::startHelper() {
    if (work_ == nullptr || !reserveHelper()) return;
    ++helperCount_;
    // Cannot fail. It does not say whether a thread will come, and nothing depends on that.
    SubmitThreadpoolWork(work_);
}

void CALLBACK TickBlockUnpacker::runHelper(PTP_CALLBACK_INSTANCE, void* unpacker, PTP_WORK) noexcept {
    static_cast<TickBlockUnpacker*>(unpacker)->help();
}

void TickBlockUnpacker::help() noexcept {
    // Another query may have started since, and needs a processor.
    while (countHelpers() <= currentLimit() && unpackOne()) {}
    --helperCount_;
    --allHelperCount;
}

}  // namespace sentinel::storage
