// SPDX-License-Identifier: MIT
//
// a830_tlb_batch.hpp -- 16-bit ASID allocator and ASID-aware bounded deferred
// SMMU CB0 TLB invalidation queue for SM8750 Adreno 830v2.
//
// Eliminates per-BO synchronous TLB storms while preserving strict cross-ASID
// isolation (flushing Process A never invalidates Process B or global TTBR1).
#pragma once

#include "a830_smmu_regs.hpp"
#include <stdint.h>
#include <stddef.h>

namespace a830::smmu {

// =========================================================================
// 1. Lightweight 16-bit ASID Allocator (ASID 0 reserved; allocates 1..kMaxAsid)
// =========================================================================
class AsidAllocator {
public:
    static constexpr uint16_t kMaxAsid = 255u; // Ample for concurrent iOS GPU clients

    AsidAllocator() {
        for (uint32_t i = 0; i < kWords; ++i) bitmap_[i] = 0ULL;
        bitmap_[0] = 1ULL; // Reserve ASID 0
    }

    uint16_t alloc() {
        for (uint32_t i = 1; i <= kMaxAsid; ++i) {
            const uint32_t w = i >> 6;
            const uint64_t b = 1ULL << (i & 63u);
            if ((bitmap_[w] & b) == 0ULL) {
                bitmap_[w] |= b;
                active_++;
                return static_cast<uint16_t>(i);
            }
        }
        return 0u; // Exhausted
    }

    void free(uint16_t asid) {
        if (asid == 0u || asid > kMaxAsid) return;
        const uint32_t w = asid >> 6;
        const uint64_t b = 1ULL << (asid & 63u);
        if ((bitmap_[w] & b) != 0ULL) {
            bitmap_[w] &= ~b;
            active_--;
        }
    }

    bool     inUse(uint16_t asid) const {
        if (asid == 0u || asid > kMaxAsid) return false;
        return (bitmap_[asid >> 6] & (1ULL << (asid & 63u))) != 0ULL;
    }
    uint32_t activeCount() const { return active_; }

private:
    static constexpr uint32_t kWords = (kMaxAsid + 64u) / 64u;
    uint64_t bitmap_[kWords]{};
    uint32_t active_ = 0;
};

// =========================================================================
// 2. ASID-Aware Bounded Deferred TLB Invalidation Queue
// =========================================================================
// Design:
//   - Buffers up to 32 unmaps or 64 MiB before requiring a flush.
//   - Detects VA overlap within the SAME ASID so VA reuse forces an early flush.
//   - On flush, emits per-ASID TLBIVA (using 2 MiB stride for aligned 2 MiB blocks,
//     4 KiB stride for small ranges <= 64 pages) or falls back to per-ASID TLBIASID
//     (never global TLBIALLNSNH, preserving other processes & global TTBR1 entries).
template <typename CookieT = void *>
class TlbBatchQueue {
public:
    static constexpr uint32_t kMaxEntries      = 32u;
    static constexpr uint64_t kMaxDeferredBytes = 64ULL << 20; // 64 MiB
    static constexpr uint64_t kVaFlushMaxOps   = 64ULL;        // <= 64 TLBIVA ops per ASID before TLBIASID

    struct Entry {
        uint16_t asid      = 0;
        bool     is2MBlock = false;
        uint64_t iova      = 0;
        uint64_t bytes     = 0;
        CookieT  cookie{};
    };

    struct FlushStats {
        uint32_t entriesDrained = 0;
        uint32_t tlbivaCalls    = 0;
        uint32_t tlbiasidCalls  = 0;
        uint32_t syncCalls      = 0;
    };

    bool overlaps(uint16_t asid, uint64_t iova, uint64_t bytes) const {
        if (!bytes) return false;
        const uint64_t end = (bytes > UINT64_MAX - iova) ? UINT64_MAX : (iova + bytes);
        for (uint32_t i = 0; i < count_; ++i) {
            if (entries_[i].asid != asid) continue;
            const uint64_t eStart = entries_[i].iova;
            const uint64_t eEnd   = eStart + entries_[i].bytes;
            if (iova < eEnd && eStart < end) {
                return true;
            }
        }
        return false;
    }

    bool shouldFlushBeforePush(uint16_t asid, uint64_t iova, uint64_t bytes) const {
        if (count_ >= kMaxEntries) return true;
        if (bytes >= kMaxDeferredBytes) return true;
        if (totalBytes_ + bytes >= kMaxDeferredBytes) return true;
        return overlaps(asid, iova, bytes);
    }

    bool push(uint16_t asid, uint64_t iova, uint64_t bytes, bool is2MBlock, CookieT cookie = {}) {
        if (count_ >= kMaxEntries || !bytes || !asid) {
            return false;
        }
        entries_[count_] = Entry{
            .asid      = asid,
            .is2MBlock = is2MBlock,
            .iova      = iova,
            .bytes     = bytes,
            .cookie    = cookie,
        };
        count_++;
        totalBytes_ += bytes;
        return true;
    }

    // Flush all pending invalidations grouped per ASID.
    // HardwareOps concept:
    //   void tlbiva(uint16_t asid, uint64_t va);
    //   void tlbiasid(uint16_t asid);
    //   void tlbsync();
    //   void releaseCookie(CookieT cookie);
    template <typename HardwareOps>
    FlushStats flushAll(HardwareOps &hw) {
        FlushStats st{};
        if (count_ == 0) {
            return st;
        }

        // Collect unique ASIDs present in this batch
        uint16_t uniqueAsids[kMaxEntries]{};
        uint32_t uniqueCount = 0;
        for (uint32_t i = 0; i < count_; ++i) {
            const uint16_t a = entries_[i].asid;
            bool seen = false;
            for (uint32_t u = 0; u < uniqueCount; ++u) {
                if (uniqueAsids[u] == a) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                uniqueAsids[uniqueCount++] = a;
            }
        }

        // For each ASID independently, decide between fine TLBIVA ops vs per-ASID TLBIASID.
        for (uint32_t u = 0; u < uniqueCount; ++u) {
            const uint16_t a = uniqueAsids[u];
            uint64_t estOps = 0;
            for (uint32_t i = 0; i < count_; ++i) {
                if (entries_[i].asid != a) continue;
                estOps += opsForEntry(entries_[i]);
            }

            if (estOps <= kVaFlushMaxOps) {
                for (uint32_t i = 0; i < count_; ++i) {
                    if (entries_[i].asid != a) continue;
                    const uint64_t stride = strideForEntry(entries_[i]);
                    const uint64_t end    = entries_[i].iova + entries_[i].bytes;
                    for (uint64_t va = entries_[i].iova; va < end; va += stride) {
                        hw.tlbiva(a, va);
                        st.tlbivaCalls++;
                    }
                }
            } else {
                hw.tlbiasid(a);
                st.tlbiasidCalls++;
            }
        }

        // Single TLB sync covers the entire drained batch.
        hw.tlbsync();
        st.syncCalls = 1;

        for (uint32_t i = 0; i < count_; ++i) {
            hw.releaseCookie(entries_[i].cookie);
            entries_[i] = Entry{};
        }
        st.entriesDrained = count_;
        count_      = 0;
        totalBytes_ = 0;
        return st;
    }

    uint32_t pendingCount() const { return count_; }
    uint64_t pendingBytes() const { return totalBytes_; }

private:
    static uint64_t strideForEntry(const Entry &e) {
        if (e.is2MBlock && ((e.iova | e.bytes) & kBlock2MMask) == 0ULL) {
            return kBlock2MSize;
        }
        return kPageSize;
    }

    static uint64_t opsForEntry(const Entry &e) {
        const uint64_t stride = strideForEntry(e);
        return (e.bytes + stride - 1ULL) / stride;
    }

    Entry    entries_[kMaxEntries]{};
    uint32_t count_      = 0;
    uint64_t totalBytes_ = 0;
};

} // namespace a830::smmu
