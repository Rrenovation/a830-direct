// SPDX-License-Identifier: MIT
//
// ib_arena.hpp -- Standalone O(1) pinned-BO indirect buffer ring slice allocator
// (4 GiB IB1 boundary safe, zero locks, zero heap allocation).
#pragma once

#include "a830_ring_abi.h"

#include <stdint.h>

namespace a830::runtime {

// =========================================================================
// 2. O(1) Pinned-BO Indirect Buffer Ring Arena (Never Crosses 4 GiB)
// =========================================================================
struct IbSlice {
    uint32_t *cpuPtr         = nullptr;
    uint64_t  iova           = 0ULL;
    uint32_t  capacityDwords = 0u;
    bool      valid() const { return cpuPtr != nullptr && capacityDwords > 0u; }
};

class IbRingArena {
public:
    static constexpr uint32_t kAlignDwords = 16u; // 64-byte cache line alignment

    IbRingArena() = default;
    IbRingArena(uint32_t *cpuBase, uint64_t iovaBase, uint32_t capacityDwords) {
        init(cpuBase, iovaBase, capacityDwords);
    }

    bool init(uint32_t *cpuBase, uint64_t iovaBase, uint32_t capacityDwords) {
        if (!cpuBase || capacityDwords < kAlignDwords || (iovaBase & 63ULL) != 0ULL) {
            return false;
        }
        // Ensure entire arena resides within a single 4 GiB IB1 block.
        if (a830_ib_crosses_4g(iovaBase, static_cast<uint64_t>(capacityDwords) * 4ULL)) {
            return false;
        }
        cpuBase_        = cpuBase;
        iovaBase_       = iovaBase;
        capacityDwords_ = capacityDwords & ~(kAlignDwords - 1u);
        cursorDwords_   = 0u;
        return true;
    }

    void reset() { cursorDwords_ = 0u; }

    uint32_t usedDwords() const { return cursorDwords_; }
    uint32_t capacityDwords() const { return capacityDwords_; }

    // Reserve a contiguous slice for an encoder; wraps cleanly to 0 if tail is short.
    // Callers reclaim/reset on frame boundary or ring fence retirement.
    IbSlice allocate(uint32_t dwords) {
        if (!cpuBase_ || dwords == 0u || dwords > capacityDwords_) {
            return IbSlice{};
        }
        const uint32_t aligned = (dwords + kAlignDwords - 1u) & ~(kAlignDwords - 1u);
        if (aligned > capacityDwords_) {
            return IbSlice{};
        }
        if (cursorDwords_ + aligned > capacityDwords_) {
            cursorDwords_ = 0u;
        }
        const uint32_t off = cursorDwords_;
        cursorDwords_ += aligned;
        return IbSlice{
            cpuBase_ + off,
            iovaBase_ + static_cast<uint64_t>(off) * 4ULL,
            aligned
        };
    }

    // Trim an unused tail of the MOST RECENT allocation to maximize arena density.
    void trimLast(const IbSlice &slice, uint32_t usedDwords) {
        if (!cpuBase_ || !slice.valid()) return;
        const uint32_t sliceOff = static_cast<uint32_t>(slice.cpuPtr - cpuBase_);
        if (sliceOff + slice.capacityDwords != cursorDwords_) {
            return; // Not the latest allocation
        }
        const uint32_t usedAligned =
            ((usedDwords ? usedDwords : 1u) + kAlignDwords - 1u) & ~(kAlignDwords - 1u);
        if (usedAligned <= slice.capacityDwords) {
            cursorDwords_ = sliceOff + usedAligned;
        }
    }

private:
    uint32_t *cpuBase_        = nullptr;
    uint64_t  iovaBase_       = 0ULL;
    uint32_t  capacityDwords_ = 0u;
    uint32_t  cursorDwords_   = 0u;
};

} // namespace a830::runtime
