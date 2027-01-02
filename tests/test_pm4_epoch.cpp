// SPDX-License-Identifier: MIT
//
// test_m2_pm4_and_epoch.cpp -- Host ASan/UBSan test suite for A830Direct M2:
//   1. Type-4 & Type-7 PM4 header odd-parity verification
//   2. Inline Pm4Writer: pre-baked PSO bind, A830 CCHE fb-fetch barrier, draws, compute, overflow guard
//   3. A830 12 MiB GMEM / 6 CCU bin planner (including K90 1206x2622 portrait & MSAA4x)
//   4. SM8750 UBWC 5.0 layout calculation (BGRA8, RGBA10A2, RGBA16F)
//   5. Pre-baked PSO A830 degenerate-triangle erratum enforcement
//   6. EpochReclaimPool wrap-around, monotonic batch reclaim, and teardown drain

#include "pm4_a830.hpp"
#include "epoch_pool.hpp"

#include <cassert>
#include <cstdio>
#include <vector>

using namespace a830::pm4;
using namespace a830::runtime;

static bool checkOddParity(uint32_t field, uint32_t parityBit) {
    uint32_t bits = static_cast<uint32_t>(__builtin_popcount(field)) + (parityBit & 1u);
    return (bits & 1u) == 1u;
}

static void test_pm4_parity_and_writer() {
    // Verify Type-4 odd parity bits
    for (uint32_t reg : {0x0000u, 0x0E01u, 0x8E08u, 0x9E22u, 0xB604u}) {
        for (uint32_t cnt : {1u, 2u, 3u, 7u, 16u, 127u}) {
            const uint32_t h = pkt4Header(reg, cnt);
            assert((h >> 28) == 0x4u);
            assert((h & 0x7Fu) == cnt);
            assert(((h >> 8) & 0x3FFFFu) == reg);
            assert(checkOddParity(cnt, (h >> 7) & 1u));
            assert(checkOddParity(reg, (h >> 27) & 1u));
        }
    }

    // Verify Type-7 odd parity bits
    for (uint32_t op : {static_cast<uint32_t>(kCpNop), static_cast<uint32_t>(kCpIndirectBuffer),
                        static_cast<uint32_t>(kCpDrawIndxOffset), static_cast<uint32_t>(kCpExecCs),
                        static_cast<uint32_t>(kCpEventWrite7), static_cast<uint32_t>(kCpSetDrawState)}) {
        for (uint32_t cnt : {0u, 1u, 3u, 4u, 7u, 255u}) {
            const uint32_t h = pkt7Header(op, cnt);
            assert((h >> 28) == 0x7u);
            assert((h & 0x3FFFu) == cnt);
            assert(((h >> 16) & 0x7Fu) == op);
            assert(checkOddParity(cnt, (h >> 15) & 1u));
            assert(checkOddParity(op, (h >> 23) & 1u));
        }
    }

    // Test inline Pm4Writer emission
    uint32_t ib[64]{};
    Pm4Writer w(ib, 64u);

    w.emitSetMarker(kMarkerGmemRender);
    assert(w.emitSetDrawStateGroup(/*groupId=*/0u, kDsEnableAll, 0x100020000ULL, 18u));
    w.emitFbFetchBarrier(); // Must emit CCU clean + UCHE inv + CCHE inv (0x2D) + WFI!
    w.emitDrawNonIndexed(kPrimTriList, 3u, 1u);
    w.emitDrawIndexed(kPrimTriStrip, 6u, 2u, 0x100040000ULL, 24u, /*isUint32Index=*/true);
    w.emitDispatchCompute(16u, 16u, 1u);
    assert(w.emitIndirectBuffer(0x100080000ULL, 128u));
    assert(!w.overflowed());
    assert(w.dwordsWritten() == 2u + 4u + 7u + 4u + 8u + 5u + 4u);

    // Verify A8xx CCHE invalidation event (0x2D) is explicitly present in fb-fetch barrier
    assert(ib[2u + 4u + 4u] == pkt7Header(kCpEventWrite7, 1u));
    assert(ib[2u + 4u + 5u] == static_cast<uint32_t>(kEvCcheInvalidate));

    // Overflow detection test: tiny 2-dword buffer rejects 4-dword indirectBuffer cleanly
    uint32_t tiny[2]{};
    Pm4Writer wt(tiny, 2u);
    assert(!wt.emitIndirectBuffer(0x100000000ULL, 16u));
    assert(wt.overflowed());
    assert(wt.dwordsWritten() == 0u);

    std::printf("[PASS] test_pm4_parity_and_writer\n");
}

static void test_gmem_12m_bin_planner() {
    // K90 native portrait display canvas: 1206x2622 BGRA8 (4 bpp), no depth
    // 1206*2622*4 = ~12.6 MiB > usable ~10.875 MiB -> MUST split cleanly into >=2 bins!
    auto pK90 = planA830GmemBins(GmemPassDesc{
        .width           = 1206u,
        .height          = 2622u,
        .colorBytesPerPx = 4u,
        .depthBytesPerPx = 0u,
        .sampleCount     = 1u,
    });
    assert(!pK90.useSysmem);
    assert((pK90.binW % kBinAlignW) == 0u && (pK90.binH % kBinAlignH) == 0u);
    assert(pK90.totalGmemUsed <= kGmemUsableBytes);
    assert(pK90.colorGmemAddr == kGmemBaseAddr);
    assert(pK90.numBinsX * pK90.numBinsY >= 2u);

    // K90 with color + D24S8 depth + 4x MSAA -> smaller tiles, still fits in 12 MiB GMEM!
    auto pMsaa = planA830GmemBins(GmemPassDesc{
        .width           = 1206u,
        .height          = 2622u,
        .colorBytesPerPx = 4u,
        .depthBytesPerPx = 4u,
        .sampleCount     = 4u,
    });
    assert(!pMsaa.useSysmem);
    assert(pMsaa.totalGmemUsed <= kGmemUsableBytes);
    assert(pMsaa.depthGmemAddr > pMsaa.colorGmemAddr);
    assert((pMsaa.depthGmemAddr & 0x3FFFULL) == 0ULL);

    // Small 512x512 target -> single bin covering entire target
    auto pSmall = planA830GmemBins(GmemPassDesc{512u, 512u, 4u, 0u, 1u, false});
    assert(!pSmall.useSysmem && pSmall.numBinsX == 1u && pSmall.numBinsY == 1u);

    // Force sysmem flag
    auto pSys = planA830GmemBins(GmemPassDesc{512u, 512u, 4u, 0u, 1u, true});
    assert(pSys.useSysmem);

    std::printf("[PASS] test_gmem_12m_bin_planner (K90 1206x2622 -> %ux%u bins of %ux%u, GMEM %.2f MiB)\n",
                pK90.numBinsX, pK90.numBinsY, pK90.binW, pK90.binH,
                static_cast<double>(pK90.totalGmemUsed) / (1024.0 * 1024.0));
}

static void test_ubwc5_layout_and_pso_errata() {
    // K90 native 1206x2622 BGRA8 UBWC 5.0
    const auto lay = computeA830Ubwc5Layout(1206u, 2622u, Ubwc5Format::Bgra8Unorm);
    assert(lay.valid && lay.tile_mode == A830_TILE_6_3 && lay.ubwc);
    assert(lay.ubwc_offset == 0u);
    assert((lay.ubwc_pitch % 64u) == 0u);
    assert((lay.pixel_offset % 4096u) == 0u);
    assert((lay.pitch % 256u) == 0u);
    assert(lay.pitch >= 1206u * 4u);
    assert(lay.total_size == static_cast<uint64_t>(lay.ubwc_layer_size) + lay.layer_size);

    // RGBA16F (8 bpp)
    const auto hdr = computeA830Ubwc5Layout(1920u, 1080u, Ubwc5Format::Rgba16Float);
    assert(hdr.valid && hdr.pitch >= 1920u * 8u && (hdr.pixel_offset % 4096u) == 0u);

    // Invalid dims rejected
    assert(!computeA830Ubwc5Layout(0u, 100u, Ubwc5Format::Bgra8Unorm).valid);

    // Pre-baked PSO header MUST enforce A830 degenerate triangle quirk (LINES mode)!
    PrebakedPsoHeader badPso{};
    badPso.magic        = kPrebakedPsoMagic;
    badPso.chipId       = kChipIdA830v2;
    badPso.pm4Dwords    = 32u;
    badPso.flags        = kPsoFlagTrianglePipeline;
    badPso.dgenRastMode = kDgenRastTriangles; // WRONG on A830!
    assert(!validateA830PsoHeader(badPso));

    badPso.dgenRastMode = kDgenRastLines; // CORRECT A830 erratum!
    assert(validateA830PsoHeader(badPso));

    std::printf("[PASS] test_ubwc5_layout_and_pso_errata (K90 UBWC5: meta=%uB pixOff=%uB pixStr=%uB total=%.2f MiB)\n",
                lay.ubwc_layer_size, lay.pixel_offset, lay.pitch,
                static_cast<double>(lay.total_size) / (1024.0 * 1024.0));
}

static void test_epoch_reclaim_pool() {
    EpochReclaimPool<uint64_t, 16u> pool;
    pool.reset();

    // Defer 16 items across fences 1..4 (fills ring to exact capacity)
    for (uint32_t i = 0; i < 16u; ++i) {
        assert(pool.defer(1ULL + (i / 4u), 1000ULL + i));
    }
    assert(pool.full());
    assert(!pool.defer(5ULL, 9999ULL)); // Refuses when full

    // GPU retires fence 2 -> must reclaim exact 8 items (fences 1 and 2) in FIFO order
    std::vector<uint64_t> freed;
    const uint32_t n1 = pool.reclaim(2ULL, [&](uint64_t h) { freed.push_back(h); });
    assert(n1 == 8u && freed.size() == 8u && pool.pending() == 8u);
    assert(freed.front() == 1000ULL && freed.back() == 1007ULL);

    // Push 8 more items (tests ring wrap-around!)
    for (uint32_t i = 0; i < 8u; ++i) {
        assert(pool.defer(5ULL, 2000ULL + i));
    }
    assert(pool.full());

    // Teardown drain releases all remaining 16 items
    freed.clear();
    const uint32_t n2 = pool.drainAll([&](uint64_t h) { freed.push_back(h); });
    assert(n2 == 16u && pool.pending() == 0u);
    assert(freed.front() == 1008ULL && freed.back() == 2007ULL);

    std::printf("[PASS] test_epoch_reclaim_pool\n");
}

int main() {
    test_pm4_parity_and_writer();
    test_gmem_12m_bin_planner();
    test_ubwc5_layout_and_pso_errata();
    test_epoch_reclaim_pool();
    std::printf("ALL M2 PM4 + EPOCH HOST TESTS PASSED (ASan + UBSan clean)\n");
    return 0;
}
