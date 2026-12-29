// SPDX-License-Identifier: MIT
//
// a830_surface_fence.hpp -- 64x4 set-associative per-surface, per-ring GPU write
// fence tracker for SM8750 Adreno 830v2 HWSCHED (RB0 compositor / RB1 apps).
//
// Prevents cross-ring Read-After-Write hazards (e.g., RB0 compositor reading an
// IOSurface still being rendered by an RB1 app) WITHOUT global pipeline stalls.
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace a830::dispatch {

struct SurfaceWriteRef {
    uint32_t slot       = 0u; // HWSCHED slot (0..15)
    uint32_t hwTs       = 0u; // Hardware EOP timestamp on `slot`
    uint64_t fenceSeq   = 0u; // 64-bit monotonic fence on `slot`
    uint32_t epoch      = 0u; // Recovery epoch when recorded
    bool     valid      = false;
};

class SurfaceFenceTable {
public:
    static constexpr uint32_t kWays  = 4u;
    static constexpr uint32_t kSets  = 64u;
    static constexpr uint32_t kSlots = kSets * kWays;

    struct Entry {
        uint64_t        surfaceId = 0ULL;
        SurfaceWriteRef lastWriter{};
        uint64_t        lruSeq    = 0ULL;
    };

    void reset() {
        for (uint32_t i = 0; i < kSlots; ++i) {
            entries_[i] = Entry{};
        }
        for (uint32_t s = 0; s < kSets; ++s) {
            evictedEpoch_[s] = 0u;
            evictedAny_[s]   = false;
        }
        lruSeq_        = 0ULL;
        recoveryEpoch_ = 0u;
    }

    // Record a GPU write targeting `surfaceId` submitted on `slot` with hardware timestamp `hwTs`.
    void recordWrite(uint64_t surfaceId, uint32_t slot, uint32_t hwTs, uint64_t fenceSeq) {
        if (surfaceId == 0ULL || hwTs == 0u) {
            return;
        }
        const uint32_t set = setFor(surfaceId);
        Entry *ways = &entries_[set * kWays];
        Entry *pick = &ways[0];

        for (uint32_t w = 0; w < kWays; ++w) {
            if (ways[w].surfaceId == surfaceId) {
                pick = &ways[w];
                break;
            }
            if (ways[w].surfaceId == 0ULL) {
                pick = &ways[w];
                break;
            }
            if (ways[w].lruSeq < pick->lruSeq) {
                pick = &ways[w];
            }
        }

        if (pick->surfaceId != 0ULL && pick->surfaceId != surfaceId) {
            evictedAny_[set]   = true;
            evictedEpoch_[set] = recoveryEpoch_;
        }

        pick->surfaceId  = surfaceId;
        pick->lastWriter = SurfaceWriteRef{
            .slot     = slot,
            .hwTs     = hwTs,
            .fenceSeq = fenceSeq,
            .epoch    = recoveryEpoch_,
            .valid    = true,
        };
        pick->lruSeq = ++lruSeq_;
    }

    // Query latest writer for `surfaceId`. If the entry is from an older recovery epoch,
    // all pre-reset writes were already retired/aborted so no wait is needed.
    SurfaceWriteRef query(uint64_t surfaceId) const {
        SurfaceWriteRef none{};
        if (surfaceId == 0ULL) {
            return none;
        }
        const uint32_t set = setFor(surfaceId);
        const Entry *ways = &entries_[set * kWays];
        for (uint32_t w = 0; w < kWays; ++w) {
            if (ways[w].surfaceId == surfaceId) {
                if (ways[w].lastWriter.valid && ways[w].lastWriter.epoch == recoveryEpoch_) {
                    return ways[w].lastWriter;
                }
                return none;
            }
        }
        return none;
    }

    // Check whether a reader on `readerSlot` needs to wait for a writer on a DIFFERENT slot.
    // Same-slot ordering is guaranteed FIFO by HWSCHED hardware.
    bool needsCrossSlotWait(uint64_t surfaceId,
                            uint32_t readerSlot,
                            SurfaceWriteRef *outWriter) const {
        const SurfaceWriteRef w = query(surfaceId);
        if (!w.valid || w.slot == readerSlot) {
            return false;
        }
        if (outWriter) {
            *outWriter = w;
        }
        return true;
    }

    void recordRecovery(uint32_t newEpoch) {
        recoveryEpoch_ = newEpoch;
    }

    uint32_t recoveryEpoch() const { return recoveryEpoch_; }
    bool     setHadEviction(uint64_t surfaceId) const {
        const uint32_t set = setFor(surfaceId);
        return evictedAny_[set] && evictedEpoch_[set] == recoveryEpoch_;
    }

private:
    static constexpr uint32_t setFor(uint64_t id) {
        return static_cast<uint32_t>((id * 0x9E3779B97F4A7C15ULL) >> 58);
    }

    Entry    entries_[kSlots]{};
    uint32_t evictedEpoch_[kSets]{};
    bool     evictedAny_[kSets]{};
    uint64_t lruSeq_        = 0ULL;
    uint32_t recoveryEpoch_ = 0u;
};

} // namespace a830::dispatch
