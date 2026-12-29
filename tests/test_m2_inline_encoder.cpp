// SPDX-License-Identifier: MIT
//
// test_m2_inline_encoder.cpp -- End-to-end host verification (ASan + UBSan) of:
//   1. IbRingArena 4 GiB safety, alignment, wraparound, and trimLast
//   2. InlineRenderEncoder: PSO deduplication, A830 CCHE FB-fetch auto-barrier,
//      K90 1206x2622 1x2 GMEM bin loop + UBWC 5.0 resolve shell
//   3. InlineComputeEncoder: direct-to-IB1 CP_EXEC_CS + memoryBarrier
//   4. Full Userspace Encoder -> SPSC SubmitRing -> A830Dispatcher ->
//      HWSCHED 4 KiB s->queue -> Zero-Syscall EOP -> EpochReclaimPool round-trip!
#include "inline_encoder.hpp"
#include "a830_dispatcher.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

using namespace a830::pm4;
using namespace a830::runtime;
using namespace a830::dispatch;

struct MockHw {
    uint32_t doorbells = 0u;
    uint32_t lastMask  = 0u;
    uint64_t aoTs      = 10000ULL;
    uint32_t freqMhz   = 1100u;

    void ringDoorbell(uint32_t mask) {
        doorbells++;
        lastMask = mask;
    }
    uint64_t readGpuAoTs() { return aoTs++; }
    uint32_t currentFreqMhz() { return freqMhz; }
    bool registerContext(const a830::smmu::Hfi128RegisterContext &) { return true; }
    bool forceOffAndRestart() { return true; }
};

static PrebakedPsoHeader makeValidTriPso(uint64_t iova, bool fbFetch = false) {
    PrebakedPsoHeader h{};
    h.magic         = kPrebakedPsoMagic;
    h.chipId        = kChipIdA830v2;
    h.pm4Dwords     = 24u;
    h.flags         = kPsoFlagTrianglePipeline | (fbFetch ? kPsoFlagUsesFbFetch : 0u);
    h.shaderIsaIova = 0x12000000ULL;
    h.pm4BlockIova  = iova;
    h.dgenRastMode  = kDgenRastLines;
    return h;
}

static void test_ib_ring_arena() {
    static uint32_t backing[4096];
    IbRingArena arena;

    // Must reject 4 GiB boundary crossing
    CHECK(!arena.init(backing, 0xFFFFFF00ULL, 4096u));
    // Must reject unaligned IOVA
    CHECK(!arena.init(backing, 0x10000004ULL, 4096u));

    CHECK(arena.init(backing, 0x10000000ULL, 4096u));
    IbSlice s1 = arena.allocate(100u);
    CHECK(s1.valid());
    CHECK(s1.iova == 0x10000000ULL);
    CHECK(s1.capacityDwords == 112u); // 16-dword aligned

    arena.trimLast(s1, 20u);
    CHECK(arena.usedDwords() == 32u); // Trimmed down to 2 cache lines

    IbSlice s2 = arena.allocate(4080u);
    CHECK(s2.valid());
    CHECK(s2.iova == 0x10000000ULL); // Wrapped cleanly to 0

    printf("  [PASS] test_ib_ring_arena\n");
}

static void test_inline_render_encoder_k90_gmem() {
    static uint32_t ibMem[8192];
    IbRingArena arena(ibMem, 0x120000000ULL, 8192u);

    IbSlice ib1 = arena.allocate(512u);
    IbSlice ib2 = arena.allocate(2048u);

    RenderPassConfig cfg{};
    cfg.gmem.width           = 1206u;
    cfg.gmem.height          = 2622u;
    cfg.gmem.colorBytesPerPx = 4u;
    cfg.colorTargetIova      = 0x30000000ULL;
    cfg.colorTargetStride    = 4864u;
    cfg.colorTargetUbwc5     = true;
    cfg.storeColor           = true;

    InlineRenderEncoder enc;
    CHECK(enc.begin(cfg, ib1, ib2));

    // Reject broken PSO missing A830 degenerate triangle erratum
    PrebakedPsoHeader badPso = makeValidTriPso(0x11000000ULL);
    badPso.dgenRastMode = kDgenRastTriangles;
    CHECK(!enc.setRenderPipelineState(badPso));

    PrebakedPsoHeader pso1 = makeValidTriPso(0x11000100ULL, false);
    PrebakedPsoHeader psoFb = makeValidTriPso(0x11000200ULL, true);

    CHECK(enc.setRenderPipelineState(pso1));
    CHECK(enc.setRenderPipelineState(pso1)); // Deduplicated!
    enc.setViewport(Viewport{0.f, 0.f, 1206.f, 2622.f, 0.f, 1.f});
    enc.setViewport(Viewport{0.f, 0.f, 1206.f, 2622.f, 0.f, 1.f}); // Deduplicated!
    enc.setScissorRect(ScissorRect{0u, 0u, 1206u, 2622u});
    enc.setVertexBuffer(0u, 0x13000000ULL, 0u);
    enc.setVertexBuffer(0u, 0x13000000ULL, 0u); // Deduplicated!
    enc.drawPrimitives(kPrimTriList, 6u, 1u);

    // Switch to FB-fetch PSO and issue 2 draws -> must auto-insert CCHE barriers
    CHECK(enc.setRenderPipelineState(psoFb));
    enc.drawPrimitives(kPrimTriStrip, 4u, 1u);
    enc.drawIndexedPrimitives(kPrimTriList, 36u, 2u, 0x14000000ULL, 144u, true);

    EncodedRenderPass pass = enc.endEncoding();
    CHECK(pass.valid);
    CHECK(pass.drawCount == 3u);
    CHECK(pass.psoSwitches == 2u); // Duplicate bind skipped
    CHECK(pass.fbBarriers == 2u);  // Auto-inserted before both FB-fetch draws
    CHECK(!pass.binPlan.useSysmem);
    CHECK(pass.binPlan.numBinsX == 1u && pass.binPlan.numBinsY == 2u); // K90 1x2 bins!

    // Verify IB2 contains A8xx CCHE invalidate event (0x2D)
    bool foundCche = false;
    for (uint32_t i = 0; i < pass.ib2Dwords; ++i) {
        if (ib2.cpuPtr[i] == static_cast<uint32_t>(kEvCcheInvalidate)) {
            foundCche = true;
            break;
        }
    }
    CHECK(foundCche);

    // Verify IB1 chains IB2 three times: 1 binning pass + 2 GMEM tile passes
    uint32_t ib2Chains = 0u;
    const uint32_t ibHdr = pkt7Header(kCpIndirectBuffer, 3u);
    for (uint32_t i = 0; i + 3u < pass.ib1Dwords; ++i) {
        if (ib1.cpuPtr[i] == ibHdr &&
            ib1.cpuPtr[i + 1u] == static_cast<uint32_t>(pass.ib2Iova) &&
            ib1.cpuPtr[i + 3u] == pass.ib2Dwords) {
            ib2Chains++;
        }
    }
    CHECK(ib2Chains == 3u);

    printf("  [PASS] test_inline_render_encoder_k90_gmem (ib1=%u dw, ib2=%u dw, chains=%u)\n",
           pass.ib1Dwords, pass.ib2Dwords, ib2Chains);
}

static void test_inline_compute_and_full_roundtrip() {
    static uint32_t ibMem[4096];
    static uint32_t hwQueueWords[1024];
    IbRingArena arena(ibMem, 0x122000000ULL, 4096u);

    A830SubmitRing ring{};
    a830_ring_init(&ring);
    A830HwTimestamps hwTs{};
    A830StatPage stat{};

    MockHw hw{};
    A830Dispatcher<MockHw> disp(hw);

    A830Dispatcher<MockHw>::ContextBinding b{};
    b.slot           = 0u;
    b.pid            = 100;
    b.isCompositor   = true;
    b.asid           = 1u;
    b.ttbr0RootPa    = 0x80000000ULL;
    b.submitRing     = &ring;
    b.hwTimestamps   = &hwTs;
    b.statPage       = &stat;
    b.hwQueueWords   = hwQueueWords;
    b.hwQueueGmuAddr = 0x10000u;
    CHECK(disp.attachSlot(b));

    uint32_t doorbellCalls = 0u;
    A830CommandQueue queue(&ring, &hwTs, &stat, [&](uint32_t) {
        doorbellCalls++;
        disp.wakeFromDoorbell(50000ULL);
    });

    // 1. Encode a compute pass directly into IB1
    PrebakedPsoHeader csPso{};
    csPso.magic        = kPrebakedPsoMagic;
    csPso.chipId       = kChipIdA830v2;
    csPso.pm4Dwords    = 16u;
    csPso.pm4BlockIova = 0x21000000ULL;

    IbSlice csIb = arena.allocate(256u);
    InlineComputeEncoder cenc;
    CHECK(cenc.begin(csIb));
    CHECK(cenc.setComputePipelineState(csPso));
    CHECK(cenc.setComputePipelineState(csPso)); // Deduplicated
    cenc.setBuffer(0u, 0x23000000ULL);
    cenc.setBuffer(1u, 0x24000000ULL);
    cenc.dispatchThreadgroups(32u, 16u, 1u);
    cenc.memoryBarrier();
    cenc.dispatchThreadgroups(16u, 16u, 1u);
    EncodedComputePass cpass = cenc.endEncoding();
    CHECK(cpass.valid && cpass.dispatchCount == 2u && cpass.psoSwitches == 1u);
    arena.trimLast(csIb, cpass.ib1Dwords);

    // 2. Commit while KMD is POLLING -> ZERO syscalls!
    CommitResult c1 = queue.commit(cpass.ib1Iova, cpass.ib1Dwords, 0ULL, 0u,
                                   A830_SUBMIT_UBWC5_SCANOUT, 0u, 0ULL, 99ULL, 1000ULL);
    CHECK(c1.ok && !c1.rangDoorbell && c1.fenceSeq == 1ULL);
    CHECK(doorbellCalls == 0u);
    CHECK(queue.deferRelease(c1.fenceSeq, 0xCAFE0001ULL));

    // 3. Dispatcher consumes SPSC ring -> publishes MSG 130 into 4 KiB HWSCHED s->queue
    DrainResult d1 = disp.drainOnce(10000ULL);
    CHECK(d1.submitted == 1u && d1.rejected == 0u);
    CHECK(hw.doorbells == 1u);
    CHECK(hwQueueWords[kHwQueueOffWriteIdx / 4u] > 0u);
    CHECK((hwQueueWords[kHwQueueHeaderWords] & 0xFFu) == kHfiMsgIssueCmd);

    // 4. Simulate GPU retiring hwTs = 1 -> zero-syscall completion + EpochReclaimPool release
    hwTs.sop_ts = 1u;
    hwTs.eop_ts = 1u;
    disp.drainOnce(20000ULL);
    CHECK(queue.completedHwTs() == 1u);
    CHECK(queue.completedFence() == 1ULL);

    uint64_t releasedHandle = 0ULL;
    uint32_t reclaimed = queue.reclaimCompleted([&](uint64_t h) { releasedHandle = h; });
    CHECK(reclaimed == 1u && releasedHandle == 0xCAFE0001ULL);

    // 5. Let KMD enter SLEEPING after 250 us idle -> next commit MUST ring doorbell ONCE
    DrainResult dSleep = disp.drainOnce(300000ULL);
    CHECK(dSleep.enteredSleep && disp.isSleeping());

    CommitResult c2 = queue.commit(cpass.ib1Iova, cpass.ib1Dwords);
    CHECK(c2.ok && c2.rangDoorbell && c2.fenceSeq == 2ULL);
    CHECK(doorbellCalls == 1u && !disp.isSleeping());

    // Subsequent commit while awake -> back to 0 syscalls!
    CommitResult c3 = queue.commit(cpass.ib1Iova, cpass.ib1Dwords);
    CHECK(c3.ok && !c3.rangDoorbell && c3.fenceSeq == 3ULL);
    CHECK(doorbellCalls == 1u);

    printf("  [PASS] test_inline_compute_and_full_roundtrip (0-syscall awake, 1 wake doorbell)\n");
}

int main() {
    printf("Running M2 Inline Encoder & End-to-End Ring tests...\n");
    test_ib_ring_arena();
    test_inline_render_encoder_k90_gmem();
    test_inline_compute_and_full_roundtrip();
    printf("ALL M2 INLINE ENCODER TESTS PASSED!\n");
    return 0;
}
