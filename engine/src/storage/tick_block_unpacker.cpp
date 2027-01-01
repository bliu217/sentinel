#include "storage/tick_block_unpacker.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <utility>

namespace sentinel::storage {
namespace {

/**
 * The most helpers worth having: more hardly make an hour of history faster. Sampling is safe from them
 * because `limitHelpers` leaves it a processor, and not because they are few or give way to it. Measured
 * beside four 7-day queries: with 16 processors, 5 helpers left passes and saves as long as they were
 * without any. With 4 processors, even 3 made a pass take 28 ms instead of 12. Running them below normal
 * priority avoided that too, but a helper kept waiting by busy programs could then hold up its query, or
 * sampling itself while it holds the lock of the heap.
 */
constexpr int MAX_HELPERS = 5;

/** How many queries the owner answers at once at most, each on a pipe server thread of its own. */
constexpr int MAX_QUERIES = 4;

std::atomic<int> helperCount{0};

/** The logical processors this process may use, or 0 when Windows does not say. */
[[nodiscard]] int countProcessors() {
    DWORD_PTR usable{};
    DWORD_PTR present{};
    return GetProcessAffinityMask(GetCurrentProcess(), &usable, &present) ? std::popcount(usable) : 0;
}

/** One of the places that `limitHelpers` allows this process, held until this is destroyed. */
class HelperPlace {
public:
    /** Null when every place is taken. */
    [[nodiscard]] static std::shared_ptr<HelperPlace> take() {
        static const int limit = limitHelpers(countProcessors());
        int taken = helperCount.load();
        do {
            if (taken >= limit) return nullptr;
        } while (!helperCount.compare_exchange_weak(taken, taken + 1));
        return std::shared_ptr<HelperPlace>(new HelperPlace);
    }
    ~HelperPlace() { --helperCount; }
    HelperPlace(const HelperPlace&) = delete;
    HelperPlace& operator=(const HelperPlace&) = delete;

private:
    HelperPlace() = default;
};

[[nodiscard]] bool isFinished(const std::future<void>& helper) {
    return helper.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

}  // namespace

int limitHelpers(int processorCount) {
    constexpr int SAMPLING = 1;
    return std::clamp(processorCount - MAX_QUERIES - SAMPLING, 0, MAX_HELPERS);
}

std::future<void> startThread(std::function<void()> work) { return std::async(std::launch::async, std::move(work)); }

TickBlockUnpacker::TickBlockUnpacker(TickBlockExtent extent, bool mayUseHelpers, ThreadStarter starter)
    : extent_(extent), mayUseHelpers_(mayUseHelpers), starter_(std::move(starter)) {}

TickBlockUnpacker::~TickBlockUnpacker() {
    {
        const std::lock_guard lock(mutex_);
        blocks_.clear();
    }
    for (std::future<void>& helper : helpers_) helper.wait();
}

void TickBlockUnpacker::add(EncodedTickBlock block) {
    auto added = std::make_shared<Block>();
    added->encoded = std::move(block);
    {
        const std::lock_guard lock(mutex_);
        blocks_.push_back(std::move(added));
    }
    if (mayUseHelpers_) startHelper();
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
    std::erase_if(helpers_, isFinished);
    std::shared_ptr<HelperPlace> place = HelperPlace::take();
    if (!place) return;
    try {
        helpers_.push_back(starter_([this, place]() mutable {
            while (unpackOne()) {}
            place.reset();
        }));
    } catch (const std::exception&) {
        // No thread to be had, so `take` unpacks the blocks. History is no less readable for it.
    }
}

}  // namespace sentinel::storage
