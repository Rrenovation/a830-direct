// SPDX-License-Identifier: MIT
//
// test_hw_bridge.cpp -- Host ASan/UBSan verification of SM8750 hardware bridge:
//   1. Sm8750SmmuHw: Split-TTBR0/TTBR1 CB0 programming & TlbBatchQueue drain
//   2. Sm8750GpuHw: LLCC SCID 9 setup, tear-free AO counter, 8-step K90 GX/GBIF/RSCC
//      force-off, and full A830Dispatcher<Sm8750GpuHw> recovery replay
//   3. Sm8750DpuUbwc5Hw: K90 dual-VIG (x=603 seam) UBWC 5.0 + QSEED3LITE flip
#include "a830_hw_bridge.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>
#include <vector>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

using namespace a830::hw;
using namespace a830::smmu;
using namespace a830::dispatch;
using namespace a830::scanout;

struct MockSm8750Mmio {
    struct WriteRec {
        MmioRegion reg;
        uint32_t   off;
        uint32_t   val;
    };
    std::unordered_map<uint64_t, uint32_t> regs32;
    std::unordered_map<uint64_t, uint64_t> regs64;
    std::vector<WriteRec>                  writes;
    uint32_t barriers      = 0u;
    uint32_t tlbSyncCount  = 0u;
    uint32_t tlbVaCount    = 0u;
    uint32_t tlbAsidCount  = 0u;
    uint32_t doorbellCount = 0u;
    uint32_t lastDoorbell  = 0u;
    bool     simulateAoRollover = false;
    uint32_t aoHiReads     = 0u;

    static uint64_t key(MmioRegion r, uint32_t off) {
        return (static_cast<uint64_t>(r) << 32) | off;
    }

    uint32_t read32(MmioRegion r, uint32_t off) {
        if (r == MmioRegion::Gmu && off == gmu_reg::kAlwaysOnHi && simulateAoRollover) {
            aoHiReads++;
            return (aoHiReads == 1u) ? 0x00000001u : 0x00000002u;
        }
        auto it = regs32.find(key(r, off));
        return it != regs32.end() ? it->second : 0u;
    }

    void write32(MmioRegion r, uint32_t off, uint32_t v) {
        regs32[key(r, off)] = v;
        writes.push_back(WriteRec{r, off, v});

        // Hardware side-effect models matching SM8750 silicon:
        if (r == MmioRegion::Smmu) {
            const uint32_t cbOff = off & 0xFFFu;
            if (cbOff == kCbRegTlbiasid) tlbAsidCount++;
            if (cbOff == kCbRegTlbsync) {
                tlbSyncCount++;
                regs32[key(r, off + 4u)] = 0u; // TLBSTATUS idle
            }
        } else if (r == MmioRegion::Gpu) {
            if (off == gpu_reg::kRbbmGbifHalt) {
                regs32[key(r, gpu_reg::kRbbmGbifHaltAck)] = v;
            } else if (off == gpu_reg::kGbifHalt) {
                regs32[key(r, gpu_reg::kGbifHaltAck)] = v;
            }
        } else if (r == MmioRegion::Gmu) {
            if (off == gmu_reg::kHost2GmuSet) {
                doorbellCount++;
                lastDoorbell = v;
            } else if (off == gmu_reg::kGxGdscr && (v & gmu_reg::kGdscSwCollapse)) {
                regs32[key(r, gmu_reg::kGxCfgGdscr)] = gmu_reg::kGdscCfgPowerDown;
                regs32[key(r, gmu_reg::kPwrClkStatus)] = 3u; // GX power & clock off
            } else if (off == gmu_reg::kRsccControlReq && v == 1u) {
                regs32[key(MmioRegion::Rscc, rscc_reg::kRscStatus)] = rscc_reg::kAsleep;
            }
        }
    }

    void write64(MmioRegion r, uint32_t off, uint64_t v) {
        regs64[key(r, off)] = v;
        if (r == MmioRegion::Smmu && (off & 0xFFFu) == kCbRegTlbiva) {
            tlbVaCount++;
        }
    }

    void barrier() { barriers++; }
    void delayUs(uint32_t) {}
};

struct MockPlatformOps {
    std::vector<uint32_t> activatedScids;
    int32_t               gfxArcBalance  = 0;
    int32_t               gmxcArcBalance = 0;
    uint32_t              hfi128Calls    = 0u;
    uint32_t              restarts       = 0u;
    Hfi128RegisterContext lastHfi128{};

    bool activateLlccScid(uint32_t scid) {
        activatedScids.push_back(scid);
        return true;
    }
    bool voteRpmhArc(const char *rail, uint32_t level) {
        const int32_t delta = (level > 0u) ? 1 : -1;
        if (strcmp(rail, "gfx.lvl") == 0) gfxArcBalance += delta;
        if (strcmp(rail, "gmxc.lvl") == 0) gmxcArcBalance += delta;
        return true;
    }
    bool sendHfi128(const Hfi128RegisterContext &reg) {
        hfi128Calls++;
        lastHfi128 = reg;
        return true;
    }
    bool restartGmuAndCore() {
        restarts++;
        return true;
    }
};

static void test_smmu_hw_split_ttbr_and_tlb_batch() {
    MockSm8750Mmio mmio;
    Sm8750SmmuHw<MockSm8750Mmio> smmuHw(mmio, 0x20000u);

    CHECK(!smmuHw.enableCb0SplitTtbr(0x80000100ULL, 1u, 0x81000000ULL)); // Unaligned PA rejected
    CHECK(!smmuHw.enableCb0SplitTtbr(0x80000000ULL, 0u, 0x81000000ULL)); // ASID 0 rejected
    CHECK(smmuHw.enableCb0SplitTtbr(0x80000000ULL, 7u, 0x81000000ULL));

    CHECK(mmio.read32(MmioRegion::Smmu, 0x20000u + kCbRegActlr) == kCbActlrDt);
    CHECK(mmio.read32(MmioRegion::Smmu, 0x20000u + kCbRegTcr)   == kCbTcrSplit39);
    CHECK(mmio.read32(MmioRegion::Smmu, 0x20000u + kCbRegTcr2)  == kCbTcr2Split39);
    CHECK(mmio.read32(MmioRegion::Smmu, 0x20000u + kCbRegMair0) == kCbMair0);
    CHECK(mmio.read32(MmioRegion::Smmu, 0x20000u + kCbRegSctlr) == kCbSctlrOn);
    CHECK(mmio.regs64[MockSm8750Mmio::key(MmioRegion::Smmu, 0x20000u + kCbRegTtbr0)] ==
          ((7ULL << 48) | 0x80000000ULL));
    CHECK(mmio.regs64[MockSm8750Mmio::key(MmioRegion::Smmu, 0x20000u + kCbRegTtbr1)] ==
          0x81000000ULL);

    // Queue a 4 MiB huge-page unmap (2 x 2 MiB strides) -> 2 TLBIVA + 1 TLBSYNC
    TlbBatchQueue<uint64_t> q;
    CHECK(q.push(7u, 0x100200000ULL, 2u * kBlock2MSize, /*is2MBlock=*/true, 0xBEEF0001ULL));
    const uint32_t prevSyncs = mmio.tlbSyncCount;
    uint64_t releasedCookie = 0ULL;
    const auto st = smmuHw.flushTlbBatch(q, [&](uint64_t c) { releasedCookie = c; });
    CHECK(st.tlbivaCalls == 2u && st.tlbiasidCalls == 0u && st.syncCalls == 1u);
    CHECK(releasedCookie == 0xBEEF0001ULL);
    CHECK(mmio.tlbVaCount == 2u && mmio.tlbSyncCount == prevSyncs + 1u);

    printf("  [PASS] test_smmu_hw_split_ttbr_and_tlb_batch\n");
}

static void test_gpu_hw_8step_reset_llcc_and_dispatcher_integration() {
    MockSm8750Mmio mmio;
    MockPlatformOps plat;

    // Initialize RSCC TCS slots idle and GX initially UP (pwr_clk_status == 0)
    for (uint32_t t = 0; t < rscc_reg::kTcsCount; ++t) {
        mmio.regs32[MockSm8750Mmio::key(MmioRegion::Rscc, rscc_reg::tcsStatus(t))] = rscc_reg::kTcsIdle;
    }
    mmio.regs32[MockSm8750Mmio::key(MmioRegion::Gmu, gmu_reg::kPwrClkStatus)] = 0u;
    mmio.regs32[MockSm8750Mmio::key(MmioRegion::Gmu, gmu_reg::kAlwaysOnLo)]   = 0x00000042u;
    mmio.simulateAoRollover = true;

    Sm8750GpuHw<MockSm8750Mmio, MockPlatformOps> gpuHw(mmio, plat);

    // Tear-free 64-bit AO timestamp read across HI rollover
    const uint64_t ao = gpuHw.readGpuAoTs();
    CHECK(ao == ((2ULL << 32) | 0x42ULL));

    // Configure core halts & LLCC SCID 9 + 11
    CHECK(gpuHw.configureCoreHaltsAndLlcc());
    CHECK(mmio.read32(MmioRegion::Gpu, gpu_reg::kGbifScacheCntl1) == gpu_reg::kScacheCntl1Scid9);
    CHECK(mmio.read32(MmioRegion::Gpu, gpu_reg::kGbifScacheCntl0) == gpu_reg::kScacheCntl0Scid9);
    CHECK(plat.activatedScids.size() == 2u &&
          plat.activatedScids[0] == A830_LLCC_GPU_SCID &&
          plat.activatedScids[1] == A830_LLCC_GPUHTW_SCID);

    // Plug Sm8750GpuHw directly into A830Dispatcher and verify recovery replay!
    A830Dispatcher<Sm8750GpuHw<MockSm8750Mmio, MockPlatformOps>> disp(gpuHw);
    static uint32_t hwQ0[1024], hwQ1[1024];
    A830SubmitRing ring0{}, ring1{};
    a830_ring_init(&ring0);
    a830_ring_init(&ring1);
    A830HwTimestamps ts0{}, ts1{};
    A830StatPage stat0{}, stat1{};

    using Binding = A830Dispatcher<Sm8750GpuHw<MockSm8750Mmio, MockPlatformOps>>::ContextBinding;
    Binding b0{};
    b0.slot = 0u; b0.pid = 10; b0.isCompositor = true; b0.asid = 1u; b0.ttbr0RootPa = 0x80000000ULL;
    b0.submitRing = &ring0; b0.hwTimestamps = &ts0; b0.statPage = &stat0; b0.hwQueueWords = hwQ0; b0.hwQueueGmuAddr = 0x10000u;
    Binding b1{};
    b1.slot = 1u; b1.pid = 20; b1.isCompositor = false; b1.asid = 2u; b1.ttbr0RootPa = 0x81000000ULL;
    b1.submitRing = &ring1; b1.hwTimestamps = &ts1; b1.statPage = &stat1; b1.hwQueueWords = hwQ1; b1.hwQueueGmuAddr = 0x20000u;

    CHECK(disp.attachSlot(b0));
    CHECK(disp.attachSlot(b1));
    CHECK(plat.hfi128Calls == 2u);

    // Submit 1 job on RB0 (innocent) and 1 job on RB1 (guilty hang)
    A830SubmitSlot s0{}; s0.ib1_iova = 0x110000000ULL; s0.ib1_dwords = 16u; s0.fence_seq = 1ULL;
    A830SubmitSlot s1{}; s1.ib1_iova = 0x120000000ULL; s1.ib1_dwords = 16u; s1.fence_seq = 1ULL;
    CHECK(a830_ring_push(&ring0, &s0));
    CHECK(a830_ring_push(&ring1, &s1));

    const DrainResult dr = disp.drainOnce(10000ULL);
    CHECK(dr.submitted == 2u);
    CHECK(mmio.doorbellCount == 1u); // Coalesced RB0 | RB1 into 1 GMU_HOST2GMU_SET write!
    CHECK(mmio.lastDoorbell == (kGmuDoorbellRb0 | kGmuDoorbellRb1));

    // Simulate RB1 stalled mid-execution (SOP=1, EOP=0) while RB0 never started (SOP=0, EOP=0)
    ts1.sop_ts = 1u;
    ts1.eop_ts = 0u;
    ts0.sop_ts = 0u;
    ts0.eop_ts = 0u;

    const RecoveryResult rr = disp.recoverAndReplay(50000ULL);
    CHECK(rr.droppedGuilty == 1u && rr.replayed == 1u && rr.newEpoch == 1u);
    CHECK(plat.restarts == 1u);
    CHECK(plat.gfxArcBalance == 0 && plat.gmxcArcBalance == 0); // RPMh votes cleanly balanced!
    CHECK(plat.hfi128Calls == 4u); // Re-registered both surviving contexts with TTBR0/ASID
    CHECK(mmio.read32(MmioRegion::Gmu, gmu_reg::kCm3Sysreset) == 1u);

    printf("  [PASS] test_gpu_hw_8step_reset_llcc_and_dispatcher_integration\n");
}

static void test_dpu_ubwc5_dual_pipe_flip() {
    MockSm8750Mmio mmio;
    Sm8750DpuUbwc5Hw<MockSm8750Mmio> dpuHw(mmio);

    const a830_surface_layout lay = computeA830Ubwc5Layout(kK90LogicalW, kK90LogicalH, Ubwc5Format::Bgra8Unorm);
    A830BindUbwc5Req req{};
    req.iosurface_id = 1u;
    req.width        = kK90LogicalW;
    req.height       = kK90LogicalH;
    req.pixel_offset = lay.pixel_offset;
    req.pixel_stride = lay.pitch;
    req.meta_stride  = lay.ubwc_pitch;
    req.format       = 0u;

    const auto geom = validateUbwc5ScanoutReq(req, lay.total_size, 0x82000000u);
    CHECK(geom.ok());
    const auto plan = planDualPipeUbwc5Scanout(geom, kK90PanelW0, kK90PanelW1, kK90PanelH,
                                               0x000236FFu, 0u, 0u);
    CHECK(plan.valid && plan.splitX == 603u);

    CHECK(dpuHw.programDualPipeFlip(plan));

    // Verify VIG0 and VIG1 received identical base SRC0_ADDR & SRC2_ADDR and VIG1 has x=603 + SPLIT_ORDER
    const uint32_t v0 = kMdpOffset + kVig0Base;
    const uint32_t v1 = kMdpOffset + kVig1Base;
    CHECK(mmio.read32(MmioRegion::Mdss, v0 + sspp::kSrc0Addr) == 0x82000000u + lay.pixel_offset);
    CHECK(mmio.read32(MmioRegion::Mdss, v1 + sspp::kSrc0Addr) == 0x82000000u + lay.pixel_offset);
    CHECK(mmio.read32(MmioRegion::Mdss, v0 + sspp::kSrc2Addr) == 0x82000000u);
    CHECK(mmio.read32(MmioRegion::Mdss, v1 + sspp::kSrc2Addr) == 0x82000000u);
    CHECK(mmio.read32(MmioRegion::Mdss, v1 + sspp::kSrcXy) == 603u);
    CHECK((mmio.read32(MmioRegion::Mdss, v1 + sspp::kOpMode) &
           (sspp::kOpModeSplitOrder | sspp::kOpModeBwcEn | sspp::kOpModePeOverride)) ==
          (sspp::kOpModeSplitOrder | sspp::kOpModeBwcEn | sspp::kOpModePeOverride));
    CHECK(mmio.read32(MmioRegion::Mdss, v1 + sspp::kUbwcStaticCtrl) == packSm8750Ubwc5StaticCtrl(false));
    CHECK(mmio.read32(MmioRegion::Mdss, kMdssUbwcStatic) == kSm8750MdssUbwcStatic);
    CHECK(mmio.read32(MmioRegion::Mdss, kMdssUbwcCtrl2) == kSm8750MdssUbwcCtrl2);
    CHECK(mmio.read32(MmioRegion::Mdss, kMdssUbwcPredictionMode) == kSm8750MdssUbwcPredMode);
    CHECK(mmio.read32(MmioRegion::Mdss, v0 + sspp::kSrcUnpackPattern) == kSsppUnpackWzyxRgba);
    CHECK(mmio.read32(MmioRegion::Mdss, v1 + sspp::kSrcUnpackPattern) == kSsppUnpackWzyxRgba);
    CHECK(mmio.read32(MmioRegion::Mdss, v1 + sspp::kFetchConfig) == packSm8750FetchConfig(16u));
    CHECK(mmio.read32(MmioRegion::Mdss, v1 + sspp::kSwPixExtC0Lr) == 0u);
    CHECK(mmio.read32(MmioRegion::Mdss, v1 + sspp::kSwPixExtC1C2Req) == plan.pipe[1].regSrcSize);
    CHECK(mmio.read32(MmioRegion::Mdss, v1 + sspp::kSwPixExtC3Req) == plan.pipe[1].regSrcSize);
    CHECK(mmio.read32(MmioRegion::Mdss, kMdpOffset + 0x15000u + dpu_reg::kCtlFlush) ==
          (kVig0FlushBit | kVig1FlushBit | dpu_reg::kCtlFlushCtlBit));

    // Steady-state UBWC5->UBWC5 fastAddrOnly flip must write ONLY SRC0/SRC2 on VIG0/1 + CTL_FLUSH (5 writes),
    // never touching non-double-buffered MDSS top / SSPP_UBWC_STATIC_CTRL / SSPP_FETCH_CONFIG / QSEED3 mid-scanout!
    const auto geom2 = validateUbwc5ScanoutReq(req, lay.total_size, 0x84000000u);
    CHECK(geom2.ok());
    const auto plan2 = planDualPipeUbwc5Scanout(geom2, kK90PanelW0, kK90PanelW1, kK90PanelH,
                                                0x000236FFu, 0u, 0u);
    CHECK(plan2.valid);
    const size_t logBeforeFast = mmio.writes.size();
    CHECK(dpuHw.programDualPipeFlip(plan2, 0u, /*fastAddrOnly=*/true, /*writeStaticRegs=*/false));
    CHECK(mmio.writes.size() - logBeforeFast == 5u);
    CHECK(mmio.read32(MmioRegion::Mdss, v0 + sspp::kSrc0Addr) == 0x84000000u + lay.pixel_offset);
    CHECK(mmio.read32(MmioRegion::Mdss, v1 + sspp::kSrc0Addr) == 0x84000000u + lay.pixel_offset);
    CHECK(mmio.read32(MmioRegion::Mdss, v0 + sspp::kSrc2Addr) == 0x84000000u);
    CHECK(mmio.read32(MmioRegion::Mdss, v1 + sspp::kSrc2Addr) == 0x84000000u);
    for (size_t wi = logBeforeFast; wi < mmio.writes.size(); ++wi) {
        const uint32_t off = mmio.writes[wi].off;
        CHECK(off != kMdssUbwcStatic && off != kMdssUbwcCtrl2 && off != kMdssUbwcPredictionMode);
        CHECK(off != v0 + sspp::kUbwcStaticCtrl && off != v1 + sspp::kUbwcStaticCtrl);
        CHECK(off != v0 + sspp::kFetchConfig    && off != v1 + sspp::kFetchConfig);
        CHECK(off != v0 + sspp::kUbwcErrorStatus && off != v1 + sspp::kUbwcErrorStatus);
    }

    // Linear->UBWC5 re-entry (fastAddrOnly=false, writeStaticRegs=false) must reprogram double-buffered
    // pipe/QSEED3 regs WITHOUT touching non-double-buffered MDSS top / SSPP_UBWC_STATIC_CTRL / SSPP_FETCH_CONFIG!
    const size_t logBeforeReentry = mmio.writes.size();
    CHECK(dpuHw.programDualPipeFlip(plan, 0u, /*fastAddrOnly=*/false, /*writeStaticRegs=*/false));
    CHECK(mmio.writes.size() - logBeforeReentry > 5u);
    for (size_t wi = logBeforeReentry; wi < mmio.writes.size(); ++wi) {
        const uint32_t off = mmio.writes[wi].off;
        CHECK(off != kMdssUbwcStatic && off != kMdssUbwcCtrl2 && off != kMdssUbwcPredictionMode);
        CHECK(off != v0 + sspp::kUbwcStaticCtrl && off != v1 + sspp::kUbwcStaticCtrl);
        CHECK(off != v0 + sspp::kFetchConfig    && off != v1 + sspp::kFetchConfig);
        CHECK(off != v0 + sspp::kUbwcErrorStatus && off != v1 + sspp::kUbwcErrorStatus);
    }

    printf("  [PASS] test_dpu_ubwc5_dual_pipe_flip\n");
}

static void test_dpu_ubwc5_restore_and_quiesce() {
    MockSm8750Mmio mmio;
    Sm8750DpuUbwc5Hw<MockSm8750Mmio> dpuHw(mmio);
    const uint32_t v0 = kMdpOffset + kVig0Base;
    const uint32_t v1 = kMdpOffset + kVig1Base;

    auto checkWrite = [&](size_t idx, uint32_t off, uint32_t val) {
        CHECK(idx < mmio.writes.size());
        CHECK(mmio.writes[idx].reg == MmioRegion::Mdss);
        CHECK(mmio.writes[idx].off == off);
        CHECK(mmio.writes[idx].val == val);
    };

    // 1. restoreLinearAfterUbwc5(): exact 4 writes (VIG0/VIG1 SRC2_ADDR, YSTRIDE1) + 1 barrier
    mmio.writes.clear();
    mmio.barriers = 0u;
    dpuHw.restoreLinearAfterUbwc5();
    CHECK(mmio.writes.size() == 4u);
    CHECK(mmio.barriers == 1u);
    checkWrite(0u, v0 + sspp::kSrc2Addr, 0u);
    checkWrite(1u, v0 + sspp::kYStride1, 0u);
    checkWrite(2u, v1 + sspp::kSrc2Addr, 0u);
    checkWrite(3u, v1 + sspp::kYStride1, 0u);

    // 2. quiesceUbwc5(false): skip MDSS top, emit exact 10 pipe writes + 1 barrier
    mmio.writes.clear();
    mmio.barriers = 0u;
    dpuHw.quiesceUbwc5(false);
    CHECK(mmio.writes.size() == 10u);
    CHECK(mmio.barriers == 1u);
    for (uint32_t p = 0u; p < 2u; ++p) {
        const uint32_t base = (p == 0u) ? v0 : v1;
        const size_t o = p * 5u;
        checkWrite(o + 0u, base + sspp::kSrc2Addr,        0u);
        checkWrite(o + 1u, base + sspp::kYStride1,        0u);
        checkWrite(o + 2u, base + sspp::kUbwcStaticCtrl,  0u);
        checkWrite(o + 3u, base + sspp::kFetchConfig,     sspp::kFetchConfigReset);
        checkWrite(o + 4u, base + sspp::kUbwcErrorStatus, (1u << 31));
    }

    // 3. quiesceUbwc5(true, ...): restore 3 MDSS top regs first, then 10 pipe writes + 1 barrier
    mmio.writes.clear();
    mmio.barriers = 0u;
    dpuHw.quiesceUbwc5(true, 0x11223344u, 0x55667788u, 0x99AABBCCu);
    CHECK(mmio.writes.size() == 13u);
    CHECK(mmio.barriers == 1u);
    checkWrite(0u, kMdssUbwcStatic,         0x11223344u);
    checkWrite(1u, kMdssUbwcCtrl2,          0x55667788u);
    checkWrite(2u, kMdssUbwcPredictionMode, 0x99AABBCCu);
    for (uint32_t p = 0u; p < 2u; ++p) {
        const uint32_t base = (p == 0u) ? v0 : v1;
        const size_t o = 3u + p * 5u;
        checkWrite(o + 0u, base + sspp::kSrc2Addr,        0u);
        checkWrite(o + 1u, base + sspp::kYStride1,        0u);
        checkWrite(o + 2u, base + sspp::kUbwcStaticCtrl,  0u);
        checkWrite(o + 3u, base + sspp::kFetchConfig,     sspp::kFetchConfigReset);
        checkWrite(o + 4u, base + sspp::kUbwcErrorStatus, (1u << 31));
    }

    printf("  [PASS] test_dpu_ubwc5_restore_and_quiesce\n");
}

int main() {
    printf("Running SM8750 kernel/hw Bridge tests...\n");
    test_smmu_hw_split_ttbr_and_tlb_batch();
    test_gpu_hw_8step_reset_llcc_and_dispatcher_integration();
    test_dpu_ubwc5_dual_pipe_flip();
    test_dpu_ubwc5_restore_and_quiesce();
    printf("ALL SM8750 KERNEL/HW BRIDGE TESTS PASSED!\n");
    return 0;
}
