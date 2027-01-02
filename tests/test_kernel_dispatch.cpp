// SPDX-License-Identifier: MIT
//
// test_m1_dispatch.cpp -- Host ASan/UBSan test suite for A830Direct M1 dispatch:
//   1. SurfaceFenceTable: cross-slot RAW hazard, same-slot bypass, LRU eviction, epoch reset
//   2. HwschedSlotQueue: exact MSG 130 4 KiB hardware queue layout, padding, wrap-around
//   3. A830Dispatcher: RB0 priority, single coalesced GMU doorbell, zero-syscall EOP retire
//   4. Cross-slot IOSurface hazard deferral WITHOUT stalling unrelated contexts
//   5. Adaptive poll -> sleep Dekker transition & doorbell wake
//   6. Selective recovery replay, per-process TTBR0/ASID re-registration, 3-strike PID ban

#include "a830_dispatcher.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace a830::dispatch;
using namespace a830::smmu;

struct MockHw {
    std::vector<uint32_t>              doorbells;
    std::vector<Hfi128RegisterContext> registered;
    uint32_t                           resets     = 0u;
    uint64_t                           aoTs       = 1000000ULL;
    uint32_t                           freqMhz    = 832u;
    bool                               resetOk    = true;

    void ringDoorbell(uint32_t bitMask) { doorbells.push_back(bitMask); }
    uint64_t readGpuAoTs() { return aoTs; }
    uint32_t currentFreqMhz() { return freqMhz; }
    bool registerContext(const Hfi128RegisterContext &reg) {
        registered.push_back(reg);
        return true;
    }
    bool forceOffAndRestart() {
        resets++;
        return resetOk;
    }
};

struct TestContextFixture {
    A830SubmitRing   ring{};
    A830HwTimestamps ts{};
    A830StatPage     stat{};
    uint32_t         hwQueue[kHwQueueBytes / 4u]{};

    A830Dispatcher<MockHw>::ContextBinding makeBinding(uint32_t slot,
                                                       int32_t pid,
                                                       bool isComp,
                                                       uint16_t asid,
                                                       uint64_t ttbr0Pa) {
        a830_ring_init(&ring);
        return A830Dispatcher<MockHw>::ContextBinding{
            .slot           = slot,
            .pid            = pid,
            .isCompositor   = isComp,
            .asid           = asid,
            .ttbr0RootPa    = ttbr0Pa,
            .vaStart        = kTtbr0VaStart,
            .vaEnd          = kTtbr0VaEnd,
            .submitRing     = &ring,
            .hwTimestamps   = &ts,
            .statPage       = &stat,
            .hwQueueWords   = hwQueue,
            .hwQueueGmuAddr = 0x60000000u + slot * 0x1000u,
        };
    }
};

static bool pushSlot(A830SubmitRing &ring,
                     uint64_t ib1Iova,
                     uint32_t ib1Dwords,
                     uint64_t fence,
                     uint64_t targetSurf = 0ULL,
                     uint32_t waitSurf = 0u) {
    A830SubmitSlot s{};
    s.ib1_iova          = ib1Iova;
    s.ib1_dwords        = ib1Dwords;
    s.fence_seq         = fence;
    s.target_surface_id = targetSurf;
    s.wait_surface_id   = waitSurf;
    s.flags             = A830_SUBMIT_NOTIFY_IRQ | (waitSurf ? A830_SUBMIT_HAS_WAIT_SURFACE : 0u);
    return a830_ring_push(&ring, &s);
}

// =========================================================================
// Test 1: SurfaceFenceTable
// =========================================================================
static void test_surface_fence() {
    SurfaceFenceTable tbl;
    tbl.reset();

    tbl.recordWrite(0x1001ULL, /*slot=*/1u, /*hwTs=*/5u, /*fence=*/50ULL);
    SurfaceWriteRef w{};
    // Same slot does NOT need cross-slot wait
    assert(!tbl.needsCrossSlotWait(0x1001ULL, 1u, &w));
    // Different slot (compositor slot 0) DOES need cross-slot wait
    assert(tbl.needsCrossSlotWait(0x1001ULL, 0u, &w));
    assert(w.valid && w.slot == 1u && w.hwTs == 5u && w.fenceSeq == 50ULL);

    // Unrelated surface has no wait
    assert(!tbl.needsCrossSlotWait(0x9999ULL, 0u, &w));

    // Epoch advance clears stale pre-recovery entries
    tbl.recordRecovery(1u);
    assert(!tbl.needsCrossSlotWait(0x1001ULL, 0u, &w));

    std::printf("[PASS] test_surface_fence\n");
}

// =========================================================================
// Test 2: HwschedSlotQueue MSG 130 Layout & Wrap-Around
// =========================================================================
static void test_hwsched_queue() {
    uint32_t qmem[kHwQueueBytes / 4u]{};
    HwschedSlotQueue q;
    q.init(/*hwCtxId=*/1u, /*isCompositorRb0=*/true, qmem, 0x60010000u);

    assert(qmem[kHwQueueOffDataAddr / 4u] == 0x60010000u + kHwQueueHeaderWords * 4u);
    assert(qmem[kHwQueueOffDataWords / 4u] == kHwQueueDataWords);
    assert(q.doorbellBit() == kGmuDoorbellRb0);

    // Publish 1-IB submission: length = 8 + 3 = 11, aligned = 12 (word 11 padded 0xFAFAFAFA)
    uint64_t ibs1[1]{ 0x100002000ULL };
    uint32_t dws1[1]{ 64u };
    const uint32_t ts1 = q.publish(ibs1, dws1, 1u, 10ULL, true, 1000ULL);
    assert(ts1 == 1u);
    assert(qmem[kHwQueueOffWriteIdx / 4u] == 12u);
    const uint32_t hdr0 = qmem[kHwQueueHeaderWords + 0u];
    assert((hdr0 & 0xFFu) == kHfiMsgIssueCmd);
    assert(((hdr0 >> 8) & 0xFFu) == 11u);
    assert(qmem[kHwQueueHeaderWords + 1u] == 1u);         // hw_ctx_id
    assert(qmem[kHwQueueHeaderWords + 2u] == kHfiCtxNotifyBit);
    assert(qmem[kHwQueueHeaderWords + 3u] == 1u);         // hw_ts
    assert(qmem[kHwQueueHeaderWords + 6u] == 1u);         // ib_count
    assert(qmem[kHwQueueHeaderWords + 8u] == 0x00002000u);
    assert(qmem[kHwQueueHeaderWords + 9u] == 0x00000001u);
    assert(qmem[kHwQueueHeaderWords + 10u] == 256u);      // 64 dwords = 256 bytes
    assert(qmem[kHwQueueHeaderWords + 11u] == 0xFAFAFAFAu);

    // Advance GMU read index and stress ring wrap-around across 1012 words
    for (uint32_t i = 0; i < 200u; ++i) {
        qmem[kHwQueueOffReadIdx / 4u] = qmem[kHwQueueOffWriteIdx / 4u];
        uint64_t ibs2[2]{ 0x100004000ULL, 0x100008000ULL };
        uint32_t dws2[2]{ 16u, 32u };
        const uint32_t ts = q.publish(ibs2, dws2, 2u, 20ULL + i, false, 2000ULL + i);
        assert(ts == 2u + i);
    }
    assert(qmem[kHwQueueOffWriteIdx / 4u] < kHwQueueDataWords);

    // Verify wrap-safe timestamp ordering across 0xFFFFFFFF -> 1
    assert(hwTsBefore(0xFFFFFFFFu, 1u));
    assert(!hwTsBefore(1u, 0xFFFFFFFFu));
    assert(hwTsNext(0xFFFFFFFFu) == 1u);

    std::printf("[PASS] test_hwsched_queue\n");
}

// =========================================================================
// Test 3: Coalesced Doorbell, RB0 Priority & Zero-Syscall EOP Retire
// =========================================================================
static void test_dispatcher_priority_and_coalescing() {
    MockHw hw;
    A830Dispatcher<MockHw> disp(hw);

    TestContextFixture comp, appA;
    assert(disp.attachSlot(comp.makeBinding(0u, 39, true,  1u, 0x100000000ULL)));
    assert(disp.attachSlot(appA.makeBinding(1u, 500, false, 2u, 0x200000000ULL)));
    assert(hw.registered.size() == 2);

    // Push 1 submission to compositor and 2 to appA
    assert(pushSlot(comp.ring, 0x100001000ULL, 16u, 1ULL));
    assert(pushSlot(appA.ring, 0x100002000ULL, 32u, 10ULL));
    assert(pushSlot(appA.ring, 0x100003000ULL, 32u, 11ULL));

    const auto r = disp.drainOnce(1000000ULL);
    assert(r.submitted == 3u && r.deferred == 0u && r.rejected == 0u);
    // Single coalesced doorbell covering BOTH RB0 and RB1!
    assert(hw.doorbells.size() == 1);
    assert(hw.doorbells[0] == (kGmuDoorbellRb0 | kGmuDoorbellRb1));

    // Simulate GPU retiring hardware EOP timestamps directly into s->timestamps
    comp.ts.eop_ts = 1u;
    appA.ts.eop_ts = 2u;
    (void)disp.drainOnce(1010000ULL);
    assert(comp.stat.done_fence == 1ULL);
    assert(appA.stat.done_fence == 11ULL);

    std::printf("[PASS] test_dispatcher_priority_and_coalescing\n");
}

// =========================================================================
// Test 4: Cross-Slot Surface RAW Deferral Without Stalling Unrelated App
// =========================================================================
static void test_cross_slot_surface_hazard() {
    MockHw hw;
    A830Dispatcher<MockHw> disp(hw);

    TestContextFixture comp, appA, appB;
    assert(disp.attachSlot(comp.makeBinding(0u, 39,  true,  1u, 0x100000000ULL)));
    assert(disp.attachSlot(appA.makeBinding(1u, 500, false, 2u, 0x200000000ULL)));
    assert(disp.attachSlot(appB.makeBinding(2u, 600, false, 3u, 0x300000000ULL)));

    // Step 1: App A writes IOSurface 0x42
    assert(pushSlot(appA.ring, 0x100010000ULL, 32u, 1ULL, /*targetSurf=*/0x42ULL));
    auto r1 = disp.drainOnce(1000ULL);
    assert(r1.submitted == 1u);
    assert(appA.ring.hdr.hw_submitted_ts == 1u);

    // Step 2: Compositor reads IOSurface 0x42 (still in flight on App A!) AND App B writes 0x99
    assert(pushSlot(comp.ring, 0x100020000ULL, 16u, 1ULL, 0ULL, /*waitSurf=*/0x42u));
    assert(pushSlot(appB.ring, 0x100030000ULL, 16u, 1ULL, /*targetSurf=*/0x99ULL));
    auto r2 = disp.drainOnce(2000ULL);
    // Compositor deferred, App B submitted immediately (NO global stall!)
    assert(r2.deferred == 1u);
    assert(r2.submitted == 1u);
    assert(comp.ring.hdr.hw_submitted_ts == 0u);
    assert(appB.ring.hdr.hw_submitted_ts == 1u);

    // Step 3: App A retires hardware EOP=1 -> Compositor's stashed submission fires immediately!
    appA.ts.eop_ts = 1u;
    auto r3 = disp.drainOnce(3000ULL);
    assert(r3.deferred == 0u);
    assert(r3.submitted == 1u);
    assert(comp.ring.hdr.hw_submitted_ts == 1u);
    assert(r3.doorbellMask == kGmuDoorbellRb0);

    std::printf("[PASS] test_cross_slot_surface_hazard\n");
}

// =========================================================================
// Test 5: Adaptive Poll -> Sleep Transition & Doorbell Wake
// =========================================================================
static void test_adaptive_poll_sleep_wake() {
    MockHw hw;
    A830Dispatcher<MockHw> disp(hw);
    disp.setAdaptivePollNs(250000ULL); // 250 us

    TestContextFixture comp;
    assert(disp.attachSlot(comp.makeBinding(0u, 39, true, 1u, 0x100000000ULL)));

    // Submit at t = 1,000,000 ns -> active POLLING (0 syscall submit)
    assert(pushSlot(comp.ring, 0x100001000ULL, 16u, 1ULL));
    auto r1 = disp.drainOnce(1000000ULL);
    assert(r1.submitted == 1u && !r1.enteredSleep && !disp.isSleeping());
    assert(comp.stat.kmd_state == A830_KMD_POLLING);

    // Still within 250 us window -> stays POLLING
    auto r2 = disp.drainOnce(1200000ULL);
    assert(!r2.enteredSleep && !disp.isSleeping());
    assert(comp.stat.kmd_state == A830_KMD_POLLING);

    // Past 250 us idle -> enters SLEEPING and exposes A830_KMD_SLEEPING to userspace
    auto r3 = disp.drainOnce(1300000ULL);
    assert(r3.enteredSleep && disp.isSleeping());
    assert(comp.stat.kmd_state == A830_KMD_SLEEPING);

    // Userspace sees SLEEPING -> pushes + rings doorbell -> immediately back to POLLING
    assert(pushSlot(comp.ring, 0x100001000ULL, 16u, 2ULL));
    disp.wakeFromDoorbell(1400000ULL);
    assert(!disp.isSleeping() && comp.stat.kmd_state == A830_KMD_POLLING);
    auto r4 = disp.drainOnce(1400000ULL);
    assert(r4.submitted == 1u);

    std::printf("[PASS] test_adaptive_poll_sleep_wake\n");
}

// =========================================================================
// Test 6: Selective Recovery Replay, Per-Process TTBR0 Re-Reg & 3-Strike Ban
// =========================================================================
static void test_selective_recovery_and_pid_ban() {
    MockHw hw;
    A830Dispatcher<MockHw> disp(hw);

    TestContextFixture comp, appA;
    assert(disp.attachSlot(comp.makeBinding(0u, 39,  true,  1u, 0x100000000ULL)));
    assert(disp.attachSlot(appA.makeBinding(1u, 500, false, 2u, 0x200000000ULL)));

    // App A pushes 3 submissions (ts 1, 2, 3); Compositor pushes 1 (ts 1)
    assert(pushSlot(appA.ring, 0x100010000ULL, 16u, 1ULL));
    assert(pushSlot(appA.ring, 0x100020000ULL, 16u, 2ULL));
    assert(pushSlot(appA.ring, 0x100030000ULL, 16u, 3ULL));
    assert(pushSlot(comp.ring, 0x100040000ULL, 16u, 1ULL));
    auto d = disp.drainOnce(1000000ULL);
    assert(d.submitted == 4u);

    // Hardware state at hang: App A finished ts=1, started ts=2 and hung (sop=2, eop=1).
    // Compositor ts=1 had not started yet (sop=0, eop=0 -> innocent!).
    appA.ts.sop_ts = 2u;
    appA.ts.eop_ts = 1u;
    comp.ts.sop_ts = 0u;
    comp.ts.eop_ts = 0u;

    hw.registered.clear();
    auto rec1 = disp.recoverAndReplay(2000000ULL);
    assert(hw.resets == 1u);
    assert(rec1.newEpoch == 1u);
    assert(rec1.droppedGuilty == 1u);  // Only App A ts=2 dropped!
    assert(rec1.replayed == 2u);       // App A ts=3 + Compositor ts=1 replayed!
    assert(rec1.bannedPids == 0u);
    assert(comp.stat.recovery_epoch == 1u && appA.stat.recovery_epoch == 1u);
    assert(appA.ts.eop_ts == 2u);      // Dropped guilty ts=2 marked completed so app unblocks

    // Verify per-process TTBR0 + ASID re-registration via HFI 128
    assert(hw.registered.size() == 2);
    assert(hw.registered[0].words[4] == 1u); // ASID 1 (compositor)
    assert(hw.registered[1].words[4] == 2u); // ASID 2 (App A)
    const uint64_t appTtbr0 = static_cast<uint64_t>(hw.registered[1].words[2]) |
                              (static_cast<uint64_t>(hw.registered[1].words[3]) << 32);
    assert((appTtbr0 & kPteAddrMask) == 0x200000000ULL);
    assert((appTtbr0 >> 48) == 2ULL);

    // Strike 2 & Strike 3 on App A (PID 500) within 60 s -> PID 500 banned & isolated!
    comp.ts.eop_ts = 1u;
    appA.ts.sop_ts = 3u;
    appA.ts.eop_ts = 2u;
    auto rec2 = disp.recoverAndReplay(3000000ULL);
    assert(rec2.bannedPids == 0u && !disp.isPidBanned(500));

    assert(pushSlot(appA.ring, 0x100050000ULL, 16u, 4ULL));
    assert(disp.drainOnce(4000000ULL).submitted == 1u);
    appA.ts.sop_ts = 4u;
    appA.ts.eop_ts = 3u;
    auto rec3 = disp.recoverAndReplay(5000000ULL);
    assert(rec3.bannedPids == 1u);
    assert(disp.isPidBanned(500));
    assert(appA.stat.kmd_state == A830_KMD_FAULTED);

    // Compositor (PID 39) hung 3 times -> MUST remain exempt and NEVER banned!
    for (uint32_t k = 0; k < 3u; ++k) {
        assert(pushSlot(comp.ring, 0x100060000ULL, 16u, 10ULL + k));
        assert(disp.drainOnce(6000000ULL + k * 100000ULL).submitted == 1u);
        comp.ts.sop_ts = comp.ring.hdr.hw_submitted_ts;
        comp.ts.eop_ts = comp.ring.hdr.hw_submitted_ts - 1u;
        (void)disp.recoverAndReplay(6050000ULL + k * 100000ULL);
    }
    assert(!disp.isPidBanned(39));
    assert(comp.stat.kmd_state == A830_KMD_POLLING);

    std::printf("[PASS] test_selective_recovery_and_pid_ban\n");
}

int main() {
    test_surface_fence();
    test_hwsched_queue();
    test_dispatcher_priority_and_coalescing();
    test_cross_slot_surface_hazard();
    test_adaptive_poll_sleep_wake();
    test_selective_recovery_and_pid_ban();
    std::printf("ALL M1 DISPATCH HOST TESTS PASSED (ASan + UBSan clean)\n");
    return 0;
}
