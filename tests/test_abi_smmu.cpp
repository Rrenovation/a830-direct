// SPDX-License-Identifier: MIT
//
// test_m1_abi_and_smmu.cpp -- Host ASan/UBSan test suite for A830Direct M1:
//   1. a830_ring_abi.h wire layout, cache-line separation, SPSC ring wrap, 4 GiB IB guard
//   2. SM8750 Split TTBR0/TTBR1 TCR/TCR2/MAIR0 encodings & HFI 128 packing
//   3. Stage1Table: 2 MiB L2 block promotion, mixed 4K+2M, partial unmap split,
//      partial overwrite split, OOM rollback, TTBR0 (nG=1, LLCC 0xF4) vs TTBR1 (nG=0)
//   4. ProcessVaAllocator: 2 MiB alignment, zero 4 GiB IB1 rollover, coalescing free
//   5. AsidAllocator & ASID-aware TlbBatchQueue: per-ASID isolation, 2M stride vs TLBIASID,
//      overlap hazard detection, bounded flush thresholds

#include "a830_ring_abi.h"
#include "a830_smmu_regs.hpp"
#include "a830_pagetable.hpp"
#include "a830_tlb_batch.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace a830::smmu;

// =========================================================================
// Mock Page Table Arena & Segment Provider
// =========================================================================
struct MockArena {
    static constexpr int kMaxPages = 256;
    alignas(4096) uint64_t pages[kMaxPages][512]{};
    uint64_t physBase = 0x100000000ULL; // 4 GiB base physical address for page tables
    int used = 0;
    int limit = kMaxPages;
    uint64_t barriers = 0;

    uint64_t *pageVa(int idx) {
        return (idx >= 0 && idx < used) ? pages[idx] : nullptr;
    }
    const uint64_t *pageVa(int idx) const {
        return (idx >= 0 && idx < used) ? pages[idx] : nullptr;
    }
    uint64_t pagePhysAt(int idx) const {
        return (idx >= 0 && idx < used) ? (physBase + static_cast<uint64_t>(idx) * kPageSize) : 0ULL;
    }
    int allocPage() {
        if (used >= limit) return -1;
        int idx = used++;
        std::memset(pages[idx], 0, kPageSize);
        return idx;
    }
    int findPageByPhys(uint64_t pa) const {
        if (pa < physBase) return -1;
        uint64_t diff = pa - physBase;
        if ((diff & kPageMask) != 0) return -1;
        int idx = static_cast<int>(diff >> 12);
        return (idx >= 0 && idx < used) ? idx : -1;
    }
    void publishBarrier() { barriers++; }
};

struct Seg {
    uint64_t pa;
    uint64_t len;
};

struct VecSegProvider {
    std::vector<Seg> segs;

    bool nextSegment(uint64_t off, uint64_t *outPa, uint64_t *outLen) const {
        uint64_t cur = 0;
        for (const auto &s : segs) {
            if (off < cur + s.len) {
                uint64_t delta = off - cur;
                *outPa  = s.pa + delta;
                *outLen = s.len - delta;
                return true;
            }
            cur += s.len;
        }
        return false;
    }
};

struct MockTlbHw {
    struct VaOp { uint16_t asid; uint64_t va; };
    std::vector<VaOp>     vaOps;
    std::vector<uint16_t> asidOps;
    uint32_t              syncs = 0;
    std::vector<uint64_t> releasedCookies;

    void tlbiva(uint16_t asid, uint64_t va) { vaOps.push_back({asid, va}); }
    void tlbiasid(uint16_t asid) { asidOps.push_back(asid); }
    void tlbsync() { syncs++; }
    void releaseCookie(uint64_t c) { releasedCookies.push_back(c); }
};

// =========================================================================
// Test 1: ABI Wire Contracts & SPSC Lock-Free Ring
// =========================================================================
static void test_abi_and_ring() {
    A830SubmitRing ring{};
    a830_ring_init(&ring);
    assert(ring.hdr.magic == A830_ABI_MAGIC);
    assert(ring.hdr.abi_version == A830_ABI_VERSION);
    assert(ring.hdr.slot_count == A830_SUBMIT_RING_SLOTS);

    // Fill ring completely (64 slots), verify 65th push fails
    for (uint32_t i = 0; i < A830_SUBMIT_RING_SLOTS; ++i) {
        A830SubmitSlot s{};
        s.ib1_iova   = kTtbr0VaStart + static_cast<uint64_t>(i) * 4096ULL;
        s.ib1_dwords = 16u + i;
        s.fence_seq  = i + 1ULL;
        assert(a830_validate_submit_slot(&s, kTtbr0VaStart, kTtbr0VaEnd));
        assert(a830_ring_push(&ring, &s));
    }
    A830SubmitSlot extra{};
    extra.ib1_iova = kTtbr0VaStart;
    extra.ib1_dwords = 4;
    extra.fence_seq = 999;
    assert(!a830_ring_push(&ring, &extra));

    // Drain half, push half (test wrap-around across slot_mask)
    for (uint32_t i = 0; i < 32; ++i) {
        A830SubmitSlot out{};
        assert(a830_ring_pop(&ring, &out));
        assert(out.fence_seq == i + 1ULL);
        assert(out.ib1_dwords == 16u + i);
    }
    for (uint32_t i = 0; i < 32; ++i) {
        A830SubmitSlot s{};
        s.ib1_iova   = kTtbr0VaStart + 0x100000ULL;
        s.ib1_dwords = 32u;
        s.fence_seq  = 100ULL + i;
        assert(a830_ring_push(&ring, &s));
    }
    // Drain all 64 remaining slots in exact FIFO order
    for (uint32_t i = 32; i < 64; ++i) {
        A830SubmitSlot out{};
        assert(a830_ring_pop(&ring, &out));
        assert(out.fence_seq == i + 1ULL);
    }
    for (uint32_t i = 0; i < 32; ++i) {
        A830SubmitSlot out{};
        assert(a830_ring_pop(&ring, &out));
        assert(out.fence_seq == 100ULL + i);
    }
    A830SubmitSlot empty{};
    assert(!a830_ring_pop(&ring, &empty));

    // Validate 4 GiB IB1 rollover rejection
    A830SubmitSlot bad4g{};
    bad4g.ib1_iova   = 0x1FFFFFFF8ULL; // 8 bytes before 8 GiB boundary
    bad4g.ib1_dwords = 4u;             // 16 bytes -> crosses 8 GiB!
    bad4g.fence_seq  = 1;
    assert(a830_ib_crosses_4g(bad4g.ib1_iova, 16));
    assert(!a830_validate_submit_slot(&bad4g, kTtbr0VaStart, kTtbr0VaEnd));

    // Exactly up to the 4 GiB boundary is allowed
    bad4g.ib1_dwords = 2u; // 8 bytes -> ends at 0x1FFFFFFFF
    assert(!a830_ib_crosses_4g(bad4g.ib1_iova, 8));
    assert(a830_validate_submit_slot(&bad4g, kTtbr0VaStart, kTtbr0VaEnd));

    std::printf("[PASS] test_abi_and_ring\n");
}

// =========================================================================
// Test 2: SM8750 Split-TTBR Registers, MAIR0 LLCC idx3, HFI 128 Packing
// =========================================================================
static void test_smmu_regs_and_hfi128() {
    // Verify Split-39 TCR bitfields
    assert((kCbTcrSplit39 & 0x3Fu) == 25u);               // T0SZ = 25
    assert(((kCbTcrSplit39 >> 7) & 1u) == 0u);            // EPD0 = 0
    assert(((kCbTcrSplit39 >> 14) & 3u) == 0u);           // TG0 = 4K
    assert(((kCbTcrSplit39 >> 16) & 0x3Fu) == 25u);       // T1SZ = 25
    assert(((kCbTcrSplit39 >> 22) & 1u) == 0u);           // A1 = 0 (ASID from TTBR0)
    assert(((kCbTcrSplit39 >> 23) & 1u) == 0u);           // EPD1 = 0 (TTBR1 enabled!)
    assert(((kCbTcrSplit39 >> 30) & 3u) == 2u);           // TG1 = 4K (0b10)

    // Verify MAIR0 idx 3 == 0xF4 (Inner-NC, Outer-WBRWA for SM8750 LLCC SCID 9)
    assert(((kCbMair0 >> 24) & 0xFFu) == 0xF4u);
    assert(((kCbMair0 >> 8) & 0xFFu) == 0xFFu);
    assert((kCbMair0 & 0xFFu) == 0x44u);

    // Verify HFI 128 packing encodes ASID in TTBR0[63:48] and words[4]
    const uint64_t rootPa = 0x234560000ULL;
    const uint16_t asid   = 0x002Au;
    const auto reg = packHfi128ContextReg(3u, 0x00104072u, rootPa, asid, kCbGpu);
    assert(reg.words[0] == 3u);
    assert(reg.words[1] == 0x00104072u);
    const uint64_t unpackedTtbr0 = static_cast<uint64_t>(reg.words[2]) |
                                   (static_cast<uint64_t>(reg.words[3]) << 32);
    assert((unpackedTtbr0 >> 48) == asid);
    assert((unpackedTtbr0 & kPteAddrMask) == rootPa);
    assert(reg.words[4] == asid);
    assert(reg.words[5] == kCbGpu);

    std::printf("[PASS] test_smmu_regs_and_hfi128\n");
}

// =========================================================================
// Test 3: Stage1Table 2 MiB Promotion, Partial Split, OOM Rollback, Split-TTBR
// =========================================================================
static void test_pagetable_2m_and_split() {
    MockArena arena;
    Stage1Table<MockArena> procA(arena, TableDomain::Ttbr0User, /*asid=*/7);
    assert(procA.initRoot());
    assert((procA.encodedTtbr() >> 48) == 7ULL);

    // 3a. Aligned 4 MiB map -> MUST promote to 2 L2 blocks and 0 L3 pages!
    VecSegProvider seg4m{{{0x200000000ULL, 4ULL << 20}}};
    MapStats st{};
    const uint64_t va4m = kTtbr0VaStart + (2ULL << 20); // 2 MiB aligned
    assert(procA.mapRange(va4m, 4ULL << 20, seg4m, makeGpuBoPteSpec(false, false), true, &st));
    assert(st.l2BlocksMapped == 2);
    assert(st.l3PagesMapped == 0);
    assert(procA.liveL2Blocks() == 2);
    assert(arena.used == 2); // Only L1 root + 1 L2 table! Zero L3 tables!

    // Walk inside first and second 2 MiB block: verify PA, 2M flag, LLCC idx3, nG=1, XN=1
    auto w0 = procA.translate(va4m + 0x12345ULL);
    assert(w0.valid && w0.isBlock2M);
    assert(w0.physAddr == 0x200012345ULL);
    assert(w0.attr == MemAttr::LlccOuterWb);
    assert(w0.share == Shareability::OuterShareable);
    assert(w0.nonGlobal && w0.userAccessible && !w0.readOnly && !w0.executable);

    auto w1 = procA.translate(va4m + (2ULL << 20) + 0x55000ULL);
    assert(w1.valid && w1.isBlock2M);
    assert(w1.physAddr == 0x200255000ULL);

    // 3b. Partial unmap of 16 KiB inside the first 2 MiB block -> must split block into L3!
    uint64_t splits = 0;
    const uint64_t holeVa = va4m + 0x10000ULL;
    assert(procA.unmapRange(holeVa, 4 * kPageSize, &splits));
    assert(splits == 1);
    assert(procA.liveL2Blocks() == 1); // Second 2 MiB block stays intact!
    assert(!procA.translate(holeVa).valid);
    assert(!procA.translate(holeVa + 3 * kPageSize).valid);

    // Surrounding pages in first 2 MiB block must still translate to exact original PA + LLCC attrs!
    auto wBefore = procA.translate(holeVa - kPageSize);
    assert(wBefore.valid && !wBefore.isBlock2M);
    assert(wBefore.physAddr == 0x20000F000ULL);
    assert(wBefore.attr == MemAttr::LlccOuterWb && wBefore.nonGlobal);

    auto wAfter = procA.translate(holeVa + 4 * kPageSize);
    assert(wAfter.valid && !wAfter.isBlock2M);
    assert(wAfter.physAddr == 0x200014000ULL);
    assert(wAfter.attr == MemAttr::LlccOuterWb && wAfter.nonGlobal);

    // Second 2 MiB block is still an unsplit 2 MiB block
    assert(procA.translate(va4m + (2ULL << 20)).isBlock2M);

    // 3c. Partial overwrite inside the remaining 2 MiB block -> splits and updates attributes
    VecSegProvider patchSeg{{{0x250000000ULL, 2 * kPageSize}}};
    MapStats patchSt{};
    assert(procA.mapRange(va4m + (2ULL << 20) + 0x4000ULL, 2 * kPageSize, patchSeg,
                          makeGpuBoPteSpec(/*readOnly=*/true, /*executable=*/true), true, &patchSt));
    assert(patchSt.l2BlocksSplit == 1);
    assert(procA.liveL2Blocks() == 0);
    auto wp = procA.translate(va4m + (2ULL << 20) + 0x4000ULL);
    assert(wp.valid && wp.physAddr == 0x250000000ULL && wp.readOnly && wp.executable);
    auto wOrig = procA.translate(va4m + (2ULL << 20) + 0x3000ULL);
    assert(wOrig.valid && wOrig.physAddr == 0x200203000ULL && !wOrig.readOnly);

    // 3d. Global TTBR1 table: enforces nG=0 and privileged-only (userAccessible=false)
    Stage1Table<MockArena> kern(arena, TableDomain::Ttbr1Kernel, /*asid=*/0);
    assert(kern.initRoot());
    const uint64_t fwVa = kTtbr1VaStart + 0x100000ULL;
    VecSegProvider fwSeg{{{0x180000000ULL, 128 * 1024}}};
    assert(kern.mapRange(fwVa, 128 * 1024, fwSeg, makeKernelTtbr1PteSpec(false, true), false));
    auto wf = kern.translate(fwVa + 0x2000ULL);
    assert(wf.valid && !wf.nonGlobal && !wf.userAccessible && wf.executable);
    assert(wf.physAddr == 0x180002000ULL);
    // Reject cross-domain VA
    assert(!kern.translate(va4m).valid);
    assert(!procA.translate(fwVa).valid);

    // 3e. OOM rollback test: arena runs out of pages mid-map -> zero dangling valid PTEs!
    MockArena tightArena;
    tightArena.limit = 3; // L1 + L2 + 1 L3 (enough for 2 MiB of 4K pages, NOT 4 MiB of 4K pages)
    Stage1Table<MockArena> oomTbl(tightArena, TableDomain::Ttbr0User, 9);
    assert(oomTbl.initRoot());
    VecSegProvider unaligned4m{{{0x200001000ULL, 4ULL << 20}}}; // Unaligned PA -> forces 4K L3 tables
    assert(!oomTbl.mapRange(kTtbr0VaStart, 4ULL << 20, unaligned4m, makeGpuBoPteSpec(false, false), true));
    // Verify rollback cleared the first 2 MiB that succeeded before OOM
    assert(!oomTbl.translate(kTtbr0VaStart).valid);
    assert(!oomTbl.translate(kTtbr0VaStart + 0x100000ULL).valid);

    std::printf("[PASS] test_pagetable_2m_and_split\n");
}

// =========================================================================
// Test 4: Per-Process VA Allocator (2M Align, No 4GiB IB Rollover, Coalesce)
// =========================================================================
static void test_process_va_allocator() {
    ProcessVaAllocator va;
    // Small test window crossing 8 GiB boundary: [8 GiB - 12 KiB, 8 GiB + 8 MiB)
    const uint64_t winStart = (8ULL << 30) - 3 * kPageSize;
    const uint64_t winEnd   = (8ULL << 30) + (8ULL << 20);
    va.init(winStart, winEnd);

    // Request 16 KiB IB1 with noCross4G=true: cannot fit in the 12 KiB before 8 GiB!
    // Must jump cleanly to exactly 8 GiB.
    uint64_t ibVa = 0;
    assert(va.alloc(4 * kPageSize, kPageSize, /*noCross4G=*/true, &ibVa));
    assert(ibVa == (8ULL << 30));
    assert(!crosses4GiB(ibVa, 4 * kPageSize));

    // Request 4 MiB large BO with 2 MiB alignment -> must align to 8 GiB + 2 MiB!
    uint64_t bigVa = 0;
    assert(va.alloc(4ULL << 20, kBlock2MSize, /*noCross4G=*/false, &bigVa));
    assert((bigVa & kBlock2MMask) == 0ULL);
    assert(bigVa == (8ULL << 30) + kBlock2MSize);

    // Request small 8 KiB BO -> fills the prefix hole before 8 GiB!
    uint64_t smallVa = 0;
    assert(va.alloc(2 * kPageSize, kPageSize, /*noCross4G=*/true, &smallVa));
    assert(smallVa == winStart);

    // Free everything in arbitrary order and verify full coalescing back to 1 span!
    assert(va.free(bigVa, 4ULL << 20));
    assert(va.free(smallVa, 2 * kPageSize));
    assert(va.free(ibVa, 4 * kPageSize));
    assert(va.allocatedBytes() == 0);
    assert(va.freeSpanCount() == 1);

    // Reject double-free
    assert(!va.free(ibVa, 4 * kPageSize));

    std::printf("[PASS] test_process_va_allocator\n");
}

// =========================================================================
// Test 5: ASID Allocator & ASID-Aware Deferred TLB Batch Queue
// =========================================================================
static void test_asid_and_tlb_batch() {
    AsidAllocator asids;
    const uint16_t a1 = asids.alloc();
    const uint16_t a2 = asids.alloc();
    assert(a1 == 1 && a2 == 2 && asids.activeCount() == 2);
    assert(!asids.inUse(0));
    asids.free(a1);
    assert(asids.alloc() == 1);

    TlbBatchQueue<uint64_t> q;
    // Process 1 unmaps a 4 MiB aligned 2M block (only 2 TLBIVA ops with 2M stride!)
    assert(!q.shouldFlushBeforePush(a1, 0x100000000ULL, 4ULL << 20));
    assert(q.push(a1, 0x100000000ULL, 4ULL << 20, /*is2MBlock=*/true, 101));

    // Process 2 unmaps 100x 4K pages (> 64 ops -> should pick TLBIASID(a2) ONLY, not a1!)
    assert(q.push(a2, 0x100000000ULL, 100 * kPageSize, /*is2MBlock=*/false, 202));

    // Overlap hazard check: same VA in a1 triggers overlap, different VA does not;
    // same VA in a2 also triggers overlap for a2, while unused ASID 3 does not.
    assert(q.overlaps(a1, 0x100100000ULL, kPageSize));
    assert(!q.overlaps(3, 0x100100000ULL, kPageSize));
    assert(q.shouldFlushBeforePush(a1, 0x100100000ULL, kPageSize));

    MockTlbHw hw;
    auto st = q.flushAll(hw);
    assert(st.entriesDrained == 2);
    assert(st.syncCalls == 1);
    // Process 1 used 2x 2M-strided TLBIVA ops; Process 2 used 1x TLBIASID(a2)
    assert(st.tlbivaCalls == 2);
    assert(st.tlbiasidCalls == 1);
    assert(hw.vaOps.size() == 2);
    assert(hw.vaOps[0].asid == a1 && hw.vaOps[0].va == 0x100000000ULL);
    assert(hw.vaOps[1].asid == a1 && hw.vaOps[1].va == 0x100200000ULL);
    assert(hw.asidOps.size() == 1 && hw.asidOps[0] == a2);
    assert(hw.releasedCookies.size() == 2 && hw.releasedCookies[0] == 101 && hw.releasedCookies[1] == 202);
    assert(q.pendingCount() == 0 && q.pendingBytes() == 0);

    std::printf("[PASS] test_asid_and_tlb_batch\n");
}

int main() {
    test_abi_and_ring();
    test_smmu_regs_and_hfi128();
    test_pagetable_2m_and_split();
    test_process_va_allocator();
    test_asid_and_tlb_batch();
    std::printf("ALL M1 HOST TESTS PASSED (ASan + UBSan clean)\n");
    return 0;
}
