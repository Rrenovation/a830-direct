// SPDX-License-Identifier: MIT
//
// epoch_pool.hpp -- Lock-free single-queue Epoch Deferred Reclamation Pool.
//
// Eliminates per-draw Objective-C ARC atomic retain/release contention on the
// Metal encoding hot path: resources bound during encoding are released in a
// single batch once the hardware EOP timestamp passes their retirement fence.
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace a830::runtime {

template <typename HandleT, uint32_t Capacity = 4096u>
class EpochReclaimPool {
    static_assert((Capacity & (Capacity - 1u)) == 0u && Capacity >= 16u,
                  "Capacity must be a power of two >= 16");

public:
    struct Item {
        uint64_t retireFence = 0ULL;
        HandleT  handle{};
    };

    void reset() {
        head_ = 0u;
        tail_ = 0u;
    }

    uint32_t pending() const { return tail_ - head_; }
    bool     full() const { return pending() >= Capacity; }

    // Enqueue a resource to be released once GPU `done_fence >= retireFence`.
    // Assumes monotonically non-decreasing `retireFence` per queue.
    bool defer(uint64_t retireFence, HandleT handle) {
        if (full()) {
            return false;
        }
        ring_[tail_ & kMask] = Item{retireFence, handle};
        tail_++;
        return true;
    }

    // Batch-reclaim all entries whose `retireFence <= completedFence`.
    // Invokes `releaseFn(handle)` on each retired entry. Returns count reclaimed.
    template <typename ReleaseFn>
    uint32_t reclaim(uint64_t completedFence, ReleaseFn &&releaseFn) {
        uint32_t count = 0u;
        while (head_ != tail_) {
            Item &it = ring_[head_ & kMask];
            if (it.retireFence > completedFence) {
                break;
            }
            HandleT h = it.handle;
            it = Item{};
            head_++;
            releaseFn(h);
            count++;
        }
        return count;
    }

    // Force-drain everything (e.g., on context teardown after GPU idle).
    template <typename ReleaseFn>
    uint32_t drainAll(ReleaseFn &&releaseFn) {
        return reclaim(UINT64_MAX, static_cast<ReleaseFn &&>(releaseFn));
    }

private:
    static constexpr uint32_t kMask = Capacity - 1u;
    Item     ring_[Capacity]{};
    uint32_t head_ = 0u;
    uint32_t tail_ = 0u;
};

} // namespace a830::runtime
