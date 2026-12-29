// SPDX-License-Identifier: MIT
//
// draw_overhead_bench.cpp -- Host CPU recording & zero-syscall submit
// microbenchmark for A830Direct M2.
//
// Measures:
//   1. Pure InlineRenderEncoder CPU draw recording latency (ns/draw)
//   2. Full K90 1206x2622 UBWC 5.0 render pass (100 draws + GMEM 1x2 IB1 +
//      SPSC ring commit + A830Dispatcher HWSCHED drain)
//   3. InlineComputeEncoder CPU dispatch latency (ns/dispatch)
//
// Target from roadmap.md: < 1.5 us (1500 ns) per draw/dispatch on ARM64;
// host x86_64/ARM64 should be orders of magnitude lower (~10-80 ns/draw).
#include "inline_encoder.hpp"
#include "a830_dispatcher.hpp"

#include <chrono>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

using namespace a830::pm4;
using namespace a830::runtime;
using namespace a830::dispatch;

struct BenchHw {
    uint64_t doorbells = 0ULL;
    uint64_t aoTs      = 1ULL;

    void ringDoorbell(uint32_t) { doorbells++; }
    uint64_t readGpuAoTs() { return aoTs++; }
    uint32_t currentFreqMhz() { return 1100u; }
    bool registerContext(const a830::smmu::Hfi128RegisterContext &) { return true; }
    bool forceOffAndRestart() { return true; }
};

static inline uint64_t nowNs() {
    using clk = std::chrono::steady_clock;
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(clk::now().time_since_epoch()).count());
}

int main() {
    constexpr uint32_t kPasses         = 2000u;
    constexpr uint32_t kDrawsPerPass   = 100u;
    constexpr uint32_t kTotalDraws     = kPasses * kDrawsPerPass;
    constexpr uint32_t kArenaDwords    = 1u << 16; // 256 KiB pinned IB ring

    static uint32_t ibMem[kArenaDwords];
    static uint32_t hwQueueWords[1024];

    IbRingArena arena(ibMem, 0x120000000ULL, kArenaDwords);

    A830SubmitRing ring{};
    a830_ring_init(&ring);
    A830HwTimestamps hwTs{};
    A830StatPage stat{};
    BenchHw hw{};
    A830Dispatcher<BenchHw> disp(hw);

    A830Dispatcher<BenchHw>::ContextBinding b{};
    b.slot           = 0u;
    b.pid            = 42;
    b.isCompositor   = true;
    b.asid           = 1u;
    b.ttbr0RootPa    = 0x80000000ULL;
    b.submitRing     = &ring;
    b.hwTimestamps   = &hwTs;
    b.statPage       = &stat;
    b.hwQueueWords   = hwQueueWords;
    b.hwQueueGmuAddr = 0x10000u;
    if (!disp.attachSlot(b)) {
        fprintf(stderr, "attachSlot failed\n");
        return 1;
    }

    A830CommandQueue queue(&ring, &hwTs, &stat, [&](uint32_t) {
        disp.wakeFromDoorbell(nowNs());
    });

    PrebakedPsoHeader psoA{};
    psoA.magic         = kPrebakedPsoMagic;
    psoA.chipId        = kChipIdA830v2;
    psoA.pm4Dwords     = 32u;
    psoA.flags         = kPsoFlagTrianglePipeline;
    psoA.pm4BlockIova  = 0x11000100ULL;
    psoA.dgenRastMode  = kDgenRastLines;

    PrebakedPsoHeader psoB = psoA;
    psoB.pm4BlockIova      = 0x11000200ULL;

    RenderPassConfig cfg{};
    cfg.gmem.width           = 1206u;
    cfg.gmem.height          = 2622u;
    cfg.gmem.colorBytesPerPx = 4u;
    cfg.colorTargetIova      = 0x30000000ULL;
    cfg.colorTargetStride    = 4864u;
    cfg.colorTargetUbwc5     = true;
    cfg.storeColor           = true;

    volatile uint64_t sink = 0ULL;

    // ---------------------------------------------------------------------
    // Benchmark 1: Pure InlineRenderEncoder CPU draw recording
    // ---------------------------------------------------------------------
    uint64_t totalIb1Dw = 0ULL;
    uint64_t totalIb2Dw = 0ULL;
    const uint64_t t0 = nowNs();
    for (uint32_t p = 0; p < kPasses; ++p) {
        IbSlice ib1 = arena.allocate(128u);
        IbSlice ib2 = arena.allocate(1536u);
        InlineRenderEncoder enc;
        enc.begin(cfg, ib1, ib2);
        enc.setViewport(Viewport{0.f, 0.f, 1206.f, 2622.f, 0.f, 1.f});
        enc.setScissorRect(ScissorRect{0u, 0u, 1206u, 2622u});

        for (uint32_t d = 0; d < kDrawsPerPass; ++d) {
            if ((d & 7u) == 0u) {
                enc.setRenderPipelineState((d & 8u) ? psoB : psoA);
            }
            enc.setVertexBuffer(0u, 0x12000000ULL + static_cast<uint64_t>(d) * 256ULL);
            if (d & 1u) {
                enc.drawIndexedPrimitives(kPrimTriList, 36u, 1u, 0x14000000ULL, 144u, true);
            } else {
                enc.drawPrimitives(kPrimTriList, 6u, 1u);
            }
        }
        EncodedRenderPass out = enc.endEncoding();
        totalIb1Dw += out.ib1Dwords;
        totalIb2Dw += out.ib2Dwords;
        sink += out.ib1Dwords + out.ib2Dwords;
    }
    const uint64_t t1 = nowNs();
    const double encodeNsPerDraw = static_cast<double>(t1 - t0) / static_cast<double>(kTotalDraws);

    // ---------------------------------------------------------------------
    // Benchmark 2: Full End-to-End (Encode + SPSC Commit + Dispatcher Drain)
    // ---------------------------------------------------------------------
    arena.reset();
    uint32_t fakeHwTs = 0u;
    const uint64_t t2 = nowNs();
    for (uint32_t p = 0; p < kPasses; ++p) {
        IbSlice ib1 = arena.allocate(128u);
        IbSlice ib2 = arena.allocate(1536u);
        InlineRenderEncoder enc;
        enc.begin(cfg, ib1, ib2);
        enc.setRenderPipelineState(psoA);
        for (uint32_t d = 0; d < kDrawsPerPass; ++d) {
            enc.setVertexBuffer(0u, 0x12000000ULL + static_cast<uint64_t>(d) * 256ULL);
            enc.drawPrimitives(kPrimTriList, 6u, 1u);
        }
        EncodedRenderPass out = enc.endEncoding();
        CommitResult cr = queue.commit(out.ib1Iova, out.ib1Dwords, out.ib2Iova, out.ib2Dwords,
                                       A830_SUBMIT_UBWC5_SCANOUT, 0u, 0ULL, 1ULL, 0ULL);
        if (!cr.ok) {
            fprintf(stderr, "commit failed at pass %u\n", p);
            return 1;
        }
        disp.drainOnce(1000ULL);
        // Simulate immediate GMU queue consumption + GPU EOP completion so
        // both the 4 KiB s->queue and 12-deep inflight window stay open.
        hwQueueWords[kHwQueueOffReadIdx / 4u] = hwQueueWords[kHwQueueOffWriteIdx / 4u];
        fakeHwTs++;
        hwTs.sop_ts = fakeHwTs;
        hwTs.eop_ts = fakeHwTs;
        sink += cr.fenceSeq;
    }
    const uint64_t t3 = nowNs();
    const double e2eNsPerDraw = static_cast<double>(t3 - t2) / static_cast<double>(kTotalDraws);
    const double e2eNsPerPass = static_cast<double>(t3 - t2) / static_cast<double>(kPasses);

    // ---------------------------------------------------------------------
    // Benchmark 3: Pure InlineComputeEncoder CPU dispatch recording
    // ---------------------------------------------------------------------
    PrebakedPsoHeader csPso{};
    csPso.magic        = kPrebakedPsoMagic;
    csPso.chipId       = kChipIdA830v2;
    csPso.pm4Dwords    = 16u;
    csPso.pm4BlockIova = 0x11000300ULL;

    arena.reset();
    const uint64_t t4 = nowNs();
    for (uint32_t p = 0; p < kPasses; ++p) {
        IbSlice ib1 = arena.allocate(1024u);
        InlineComputeEncoder cenc;
        cenc.begin(ib1);
        cenc.setComputePipelineState(csPso);
        for (uint32_t d = 0; d < kDrawsPerPass; ++d) {
            cenc.setBuffer(0u, 0x15000000ULL + static_cast<uint64_t>(d) * 64ULL);
            cenc.dispatchThreadgroups(16u, 16u, 1u);
        }
        EncodedComputePass cout = cenc.endEncoding();
        sink += cout.ib1Dwords;
    }
    const uint64_t t5 = nowNs();
    const double computeNsPerDispatch = static_cast<double>(t5 - t4) / static_cast<double>(kTotalDraws);

    printf("===================================================================\n");
    printf("A830Direct M2 Host CPU Recording Microbenchmark (-O3)\n");
    printf("  Target budget: < 1500.0 ns/draw (0 syscalls/submit while awake)\n");
    printf("-------------------------------------------------------------------\n");
    printf("  Render encode only    : %7.2f ns/draw  (%.2f M draws/s, avg %.1f IB2 dw/draw, %.0f IB1 dw/pass)\n",
           encodeNsPerDraw, 1000.0 / encodeNsPerDraw,
           static_cast<double>(totalIb2Dw) / static_cast<double>(kTotalDraws),
           static_cast<double>(totalIb1Dw) / static_cast<double>(kPasses));
    printf("  Render E2E (+SPSC+KMD): %7.2f ns/draw  (%.2f us/pass of %u draws, syscalls=%llu)\n",
           e2eNsPerDraw, e2eNsPerPass / 1000.0, kDrawsPerPass,
           static_cast<unsigned long long>(queue.totalDoorbellSyscalls()));
    printf("  Compute encode only   : %7.2f ns/disp  (%.2f M dispatches/s)\n",
           computeNsPerDispatch, 1000.0 / computeNsPerDispatch);
    printf("  GMU doorbells coalesc : %llu for %u passes (1:1)\n",
           static_cast<unsigned long long>(hw.doorbells), kPasses);
    printf("===================================================================\n");
    (void)sink;
    return (encodeNsPerDraw < 1500.0 && e2eNsPerDraw < 1500.0 && computeNsPerDispatch < 1500.0) ? 0 : 1;
}
