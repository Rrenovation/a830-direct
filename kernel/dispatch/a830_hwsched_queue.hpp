// SPDX-License-Identifier: MIT
//
// a830_hwsched_queue.hpp -- SM8750 Adreno 830v2 HWSCHED per-context 4 KiB
// hardware queue (`s->queue`) encoder, timestamp wrap arithmetic, and in-flight
// selective replay ring.
//
// Hardware wire layout verified against refs/hackios-xnu-kernel-redmi-k90-annibale
// `xnu/files/bsd/dev/adreno8/adreno8_context.c` (MSG 130, 12-word header, 1012-word ring).
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace a830::dispatch {

inline constexpr uint32_t kHwQueueBytes        = 4096u;
inline constexpr uint32_t kHwQueueHeaderWords  = 12u;
inline constexpr uint32_t kHwQueueDataWords    = (kHwQueueBytes / 4u) - kHwQueueHeaderWords; // 1012
inline constexpr uint32_t kHwQueueOffDataAddr  = 4u;  // byte offset +4
inline constexpr uint32_t kHwQueueOffDataWords = 8u;  // byte offset +8
inline constexpr uint32_t kHwQueueOffReadIdx   = 20u; // byte offset +20 (GMU consumer)
inline constexpr uint32_t kHwQueueOffWriteIdx  = 24u; // byte offset +24 (Host producer)

inline constexpr uint32_t kHfiMsgIssueCmd      = 130u;
inline constexpr uint32_t kHfiCtxFlagsRb0      = 0x00101072u; // High-priority compositor (RB0)
inline constexpr uint32_t kHfiCtxFlagsRb1      = 0x00104072u; // Normal app queue (RB1)
inline constexpr uint32_t kHfiCtxNotifyBit     = (1u << 5);
inline constexpr uint32_t kGmuDoorbellRb0      = (1u << 2);
inline constexpr uint32_t kGmuDoorbellRb1      = (1u << 3);

inline constexpr uint32_t kMaxInflightPerSlot  = 16u;
inline constexpr uint32_t kMaxIbsPerIssue      = 2u; // IB1 + optional IB2

// 32-bit wrap-safe hardware timestamp comparison: true if `a` strictly precedes `b`.
inline constexpr bool hwTsBefore(uint32_t a, uint32_t b) {
    return static_cast<int32_t>(a - b) < 0;
}

inline constexpr uint32_t hwTsNext(uint32_t ts) {
    const uint32_t n = ts + 1u;
    return n == 0u ? 1u : n; // 0 is reserved for "nothing submitted"
}

struct InflightRecord {
    uint32_t hwTs      = 0u;
    uint64_t fenceSeq  = 0ULL;
    uint32_t ibCount   = 0u;
    uint32_t flags     = 0u;
    uint64_t ibIova[kMaxIbsPerIssue]{};
    uint32_t ibDwords[kMaxIbsPerIssue]{};
    uint64_t submitTsNs = 0ULL;
    bool     active    = false;
};

// Manages one HWSCHED context's 4 KiB hardware queue (`queueWords` = 1024 u32s).
// Does NOT ring the GMU doorbell itself; returns `doorbellBit` so the dispatcher
// can coalesce multiple context publications into ONE MMIO doorbell write.
class HwschedSlotQueue {
public:
    void init(uint32_t hwCtxId,
              bool isCompositorRb0,
              uint32_t *queueWords,
              uint32_t queueGmuAddr) {
        hwCtxId_      = hwCtxId;
        doorbellBit_  = isCompositorRb0 ? kGmuDoorbellRb0 : kGmuDoorbellRb1;
        ctxFlags_     = isCompositorRb0 ? kHfiCtxFlagsRb0 : kHfiCtxFlagsRb1;
        queueWords_   = queueWords;
        queueGmuAddr_ = queueGmuAddr;
        seq_          = 0u;
        lastHwTs_     = 0u;
        lastFenceSeq_ = 0ULL;
        for (uint32_t i = 0; i < kMaxInflightPerSlot; ++i) {
            inflight_[i] = InflightRecord{};
        }
        if (queueWords_) {
            for (uint32_t i = 0; i < kHwQueueHeaderWords; ++i) {
                queueWords_[i] = 0u;
            }
            queueWords_[kHwQueueOffDataAddr / 4u]  = queueGmuAddr + kHwQueueHeaderWords * 4u;
            queueWords_[kHwQueueOffDataWords / 4u] = kHwQueueDataWords;
            queueWords_[kHwQueueOffReadIdx / 4u]   = 0u;
            queueWords_[kHwQueueOffWriteIdx / 4u]  = 0u;
        }
    }

    uint32_t hwCtxId() const { return hwCtxId_; }
    uint32_t doorbellBit() const { return doorbellBit_; }
    uint32_t ctxFlags() const { return ctxFlags_; }
    uint32_t lastHwTs() const { return lastHwTs_; }
    uint64_t lastFenceSeq() const { return lastFenceSeq_; }

    uint32_t inflightCount(uint32_t hwEopTs) const {
        if (lastHwTs_ == 0u) return 0u;
        if (!hwTsBefore(hwEopTs, lastHwTs_)) return 0u;
        return lastHwTs_ - hwEopTs;
    }

    // Check available room in the 4 KiB GMU queue without spinning.
    bool hasQueueRoom(uint32_t ibCount) const {
        if (!queueWords_ || ibCount == 0u || ibCount > kMaxIbsPerIssue) {
            return false;
        }
        const uint32_t length  = 8u + ibCount * 3u;
        const uint32_t aligned = (length + 3u) & ~3u;
        const uint32_t read    = __atomic_load_n(&queueWords_[kHwQueueOffReadIdx / 4u], __ATOMIC_ACQUIRE);
        const uint32_t write   = __atomic_load_n(&queueWords_[kHwQueueOffWriteIdx / 4u], __ATOMIC_RELAXED);
        if (read >= kHwQueueDataWords || write >= kHwQueueDataWords || ((read | write) & 3u) != 0u) {
            return false;
        }
        const uint32_t freeWords = (write >= read)
            ? (kHwQueueDataWords - (write - read))
            : (read - write);
        return freeWords > aligned;
    }

    // Publish one HFI MSG 130 submission into the per-context 4 KiB hardware queue.
    // Returns assigned hardware timestamp (>0), or 0 if queue is full / invalid.
    uint32_t publish(const uint64_t *ibIovas,
                     const uint32_t *ibDwords,
                     uint32_t ibCount,
                     uint64_t fenceSeq,
                     bool notifyIrq,
                     uint64_t submitTsNs,
                     uint32_t forceHwTs = 0u) {
        if (!hasQueueRoom(ibCount)) {
            return 0u;
        }
        const uint32_t ts = forceHwTs != 0u ? forceHwTs : hwTsNext(lastHwTs_);
        uint32_t msg[8u + kMaxIbsPerIssue * 3u]{};
        const uint32_t length  = 8u + ibCount * 3u;
        const uint32_t aligned = (length + 3u) & ~3u;

        seq_ = (seq_ + 1u) & 0xFFFu;
        msg[0] = kHfiMsgIssueCmd | (length << 8) | (seq_ << 20);
        msg[1] = hwCtxId_;
        msg[2] = notifyIrq ? kHfiCtxNotifyBit : 0u;
        msg[3] = ts;
        msg[6] = ibCount;
        for (uint32_t i = 0; i < ibCount; ++i) {
            msg[8u + i * 3u + 0u] = static_cast<uint32_t>(ibIovas[i] & 0xFFFFFFFFULL);
            msg[8u + i * 3u + 1u] = static_cast<uint32_t>(ibIovas[i] >> 32);
            msg[8u + i * 3u + 2u] = ibDwords[i] * 4u;
        }

        uint32_t write = __atomic_load_n(&queueWords_[kHwQueueOffWriteIdx / 4u], __ATOMIC_RELAXED);
        for (uint32_t i = 0; i < aligned; ++i) {
            queueWords_[kHwQueueHeaderWords + write] = (i < length) ? msg[i] : 0xFAFAFAFAu;
            write = (write + 1u) % kHwQueueDataWords;
        }
        // Single release store publishes payload before GMU sees updated write_idx.
        __atomic_store_n(&queueWords_[kHwQueueOffWriteIdx / 4u], write, __ATOMIC_RELEASE);

        if (forceHwTs == 0u) {
            lastHwTs_     = ts;
            lastFenceSeq_ = fenceSeq;
            InflightRecord &rec = inflight_[ts % kMaxInflightPerSlot];
            rec = InflightRecord{
                .hwTs       = ts,
                .fenceSeq   = fenceSeq,
                .ibCount    = ibCount,
                .flags      = notifyIrq ? kHfiCtxNotifyBit : 0u,
                .submitTsNs = submitTsNs,
                .active     = true,
            };
            for (uint32_t i = 0; i < ibCount; ++i) {
                rec.ibIova[i]   = ibIovas[i];
                rec.ibDwords[i] = ibDwords[i];
            }
        }
        return ts;
    }

    // Look up highest retired 64-bit fenceSeq whose hwTs <= hwEopTs.
    uint64_t retiredFenceForEop(uint32_t hwEopTs, uint64_t prevDoneFence) {
        uint64_t best = prevDoneFence;
        for (uint32_t i = 0; i < kMaxInflightPerSlot; ++i) {
            InflightRecord &rec = inflight_[i];
            if (rec.active && !hwTsBefore(hwEopTs, rec.hwTs)) {
                if (rec.fenceSeq > best) {
                    best = rec.fenceSeq;
                }
                rec.active = false;
            }
        }
        return best;
    }

    // Reset queue pointers after GX/GMU reset while keeping `lastHwTs_` monotonic.
    void resetQueuePointers() {
        if (!queueWords_) return;
        __atomic_store_n(&queueWords_[kHwQueueOffReadIdx / 4u], 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&queueWords_[kHwQueueOffWriteIdx / 4u], 0u, __ATOMIC_RELEASE);
    }

    const InflightRecord *findInflight(uint32_t hwTs) const {
        const InflightRecord &rec = inflight_[hwTs % kMaxInflightPerSlot];
        return (rec.active && rec.hwTs == hwTs) ? &rec : nullptr;
    }

private:
    uint32_t       hwCtxId_      = 0u;
    uint32_t       doorbellBit_  = 0u;
    uint32_t       ctxFlags_     = 0u;
    uint32_t      *queueWords_   = nullptr;
    uint32_t       queueGmuAddr_ = 0u;
    uint32_t       seq_          = 0u;
    uint32_t       lastHwTs_     = 0u;
    uint64_t       lastFenceSeq_ = 0ULL;
    InflightRecord inflight_[kMaxInflightPerSlot]{};
};

} // namespace a830::dispatch
