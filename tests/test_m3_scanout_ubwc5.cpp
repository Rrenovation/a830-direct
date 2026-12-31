// SPDX-License-Identifier: MIT
//
// test_m3_scanout_ubwc5.cpp -- Host ASan/UBSan verification for M3 SM8750
// UBWC 5.0 scanout validator, Sidecar table, and K90 x=603 dual-pipe seam plan.
#include "a830_scanout_ubwc5.hpp"

#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <thread>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

using namespace a830::pm4;
using namespace a830::scanout;

static A830BindScanoutUbwc5Req makeK90Req(uint32_t sid, uint64_t boHandle, uint32_t fmt) {
    const Ubwc5Layout lay = computeA830Ubwc5Layout(
        kK90LogicalW, kK90LogicalH,
        fmt == 0u ? Ubwc5Format::Bgra8Unorm : Ubwc5Format::Rgba10A2);
    A830BindScanoutUbwc5Req r{};
    r.ctx_handle   = 1u;
    r.iosurface_id = sid;
    r.bo_handle    = boHandle;
    r.width        = kK90LogicalW;
    r.height       = kK90LogicalH;
    r.pixel_offset = lay.pixelOffset;
    r.pixel_stride = lay.pixelStride;
    r.meta_stride  = lay.metaStride;
    r.format       = fmt;
    return r;
}

static void test_ubwc5_validator_boundaries() {
    const Ubwc5Layout lay = computeA830Ubwc5Layout(kK90LogicalW, kK90LogicalH, Ubwc5Format::Bgra8Unorm);
    const A830BindScanoutUbwc5Req good = makeK90Req(100u, 0x10ULL, 0u);

    // Valid K90 BGRA8 request
    auto g = validateUbwc5ScanoutReq(good, lay.totalBytes, 0x80000000u);
    CHECK(g.ok());
    CHECK(g.pixelOffset == 86016u);
    CHECK(g.pixelStride == 4864u);
    CHECK(g.metaStride == 128u);

    // Reject unsupported format
    auto badFmt = good;
    badFmt.format = 2u;
    CHECK(validateUbwc5ScanoutReq(badFmt, lay.totalBytes, 0x80000000u).error == ValidateError::UnsupportedFormat);

    // Reject unaligned / undersized pixel_offset
    auto badOff = good;
    badOff.pixel_offset = lay.pixelOffset - 4096u;
    CHECK(validateUbwc5ScanoutReq(badOff, lay.totalBytes, 0x80000000u).error == ValidateError::BadPixelOffset);
    badOff.pixel_offset = lay.pixelOffset + 256u;
    CHECK(validateUbwc5ScanoutReq(badOff, lay.totalBytes, 0x80000000u).error == ValidateError::BadPixelOffset);

    // Reject unaligned pixel_stride & meta_stride
    auto badPixStr = good;
    badPixStr.pixel_stride = lay.pixelStride + 64u;
    CHECK(validateUbwc5ScanoutReq(badPixStr, lay.totalBytes, 0x80000000u).error == ValidateError::BadPixelStride);
    auto badMetaStr = good;
    badMetaStr.meta_stride = lay.metaStride + 16u;
    CHECK(validateUbwc5ScanoutReq(badMetaStr, lay.totalBytes, 0x80000000u).error == ValidateError::BadMetaStride);

    // Reject undersized BO
    CHECK(validateUbwc5ScanoutReq(good, lay.totalBytes - 4096u, 0x80000000u).error == ValidateError::BufferTooSmall);

    // Reject unaligned or out-of-window DPU IOVA
    CHECK(validateUbwc5ScanoutReq(good, lay.totalBytes, 0x80000080u).error == ValidateError::BadDpuIova);
    CHECK(validateUbwc5ScanoutReq(good, lay.totalBytes, 0x70000000u).error == ValidateError::BadDpuIova);
    CHECK(validateUbwc5ScanoutReq(good, lay.totalBytes, 0xBFE00000u).error == ValidateError::BadDpuIova);

    printf("  [PASS] test_ubwc5_validator_boundaries\n");
}

static void test_k90_dual_pipe_x603_seam_plan() {
    const Ubwc5Layout lay = computeA830Ubwc5Layout(kK90LogicalW, kK90LogicalH, Ubwc5Format::Bgra8Unorm);
    const A830BindScanoutUbwc5Req req = makeK90Req(200u, 0x20ULL, 0u);
    const uint32_t dpuIova = 0x81000000u;
    const auto geom = validateUbwc5ScanoutReq(req, lay.totalBytes, dpuIova);
    CHECK(geom.ok());

    const uint32_t bootFmt = 0x000236FFu; // Example BGRA8888 boot SSPP_SRC_FORMAT
    const DualPipeUbwc5Plan plan = planDualPipeUbwc5Scanout(
        geom, kK90PanelW0, kK90PanelW1, kK90PanelH, bootFmt, 0u, 0u);

    CHECK(plan.valid);
    CHECK(plan.splitX == 603u);
    CHECK(plan.seamNonTileAligned); // 603 % 16 == 11!
    CHECK(plan.combinedFlush == (kVig0FlushBit | kVig1FlushBit));

    // Left pipe VIG0: x=0..603 -> dst 0..578
    const auto &p0 = plan.pipe[0];
    CHECK(p0.pipeBase == kVig0Base);
    CHECK(p0.srcX == 0u && p0.srcW == 603u && p0.srcH == 2622u);
    CHECK(p0.dstX == 0u && p0.dstW == 578u && p0.dstH == 2510u);
    CHECK(p0.ubwcTileStartX == 0u && p0.ubwcLeftSkipPx == 0u);
    CHECK(p0.ubwcTileEndX == 608u && p0.ubwcRightPadPx == 5u);
    CHECK((p0.regOpMode & sspp::kOpModeSplitOrder) == 0u);
    CHECK(p0.scaleEnable && p0.initPhaseX == 0u);

    // Right pipe VIG1: x=603..1206 -> dst 578..1156
    const auto &p1 = plan.pipe[1];
    CHECK(p1.pipeBase == kVig1Base);
    CHECK(p1.srcX == 603u && p1.srcW == 603u && p1.srcH == 2622u);
    CHECK(p1.dstX == 578u && p1.dstW == 578u && p1.dstH == 2510u);
    // CRITICAL: tile fetch starts at x=592, skips 11 px to crop cleanly at x=603!
    CHECK(p1.ubwcTileStartX == 592u && p1.ubwcLeftSkipPx == 11u);
    CHECK(p1.ubwcTileEndX == 1216u && p1.ubwcRightPadPx == 10u);
    CHECK((p1.regOpMode & sspp::kOpModeSplitOrder) != 0u);
    CHECK(p1.scaleEnable && p1.initPhaseX == 0u);

    // CRITICAL UBWC 5.0 RULE: BOTH pipes MUST share identical base pixel & meta IOVAs!
    CHECK(p0.regSrc0Addr == dpuIova + lay.pixelOffset);
    CHECK(p1.regSrc0Addr == dpuIova + lay.pixelOffset);
    CHECK(p0.regSrc2Addr == dpuIova);
    CHECK(p1.regSrc2Addr == dpuIova);
    CHECK(p0.regYStride0 == 4864u && p1.regYStride0 == 4864u);
    CHECK(p0.regYStride1 == 128u  && p1.regYStride1 == 128u);

    // Verify UBWC fetch type, BWC_EN/PE_OVERRIDE, fetch config & static ctrl encoding
    CHECK((p0.regSrcFormat & sspp::kFmtFetchTypeMask) == sspp::kFmtFetchTypeUbwc);
    CHECK((p0.regSrcFormat & sspp::kFmtDxBit) == 0u);
    CHECK((p0.regOpMode & (sspp::kOpModeBwcEn | sspp::kOpModePeOverride)) ==
          (sspp::kOpModeBwcEn | sspp::kOpModePeOverride));
    CHECK(p0.regUbwcStaticCtrl == packSm8750Ubwc5StaticCtrl(false));
    CHECK(p0.regFetchConfig == packSm8750FetchConfig(16u));
    CHECK(p1.regSwPixExtLr == 0u && p1.regSwPixExtTb == 0u && p1.regSwPixExtReq == p1.regSrcSize);

    // Verify 10-bit BGR10A2 ('l10r') sets DX_BIT and UBWC 5.0 DX static ctrl (BIT(30) only)
    const auto req10 = makeK90Req(201u, 0x21ULL, 1u);
    const auto geom10 = validateUbwc5ScanoutReq(req10, lay.totalBytes, dpuIova);
    const auto plan10 = planDualPipeUbwc5Scanout(
        geom10, kK90PanelW0, kK90PanelW1, kK90PanelH, bootFmt, 0u, 0u);
    CHECK(plan10.valid && (plan10.pipe[0].regSrcFormat & sspp::kFmtDxBit) != 0u);
    CHECK(plan10.pipe[0].regUbwcStaticCtrl == packSm8750Ubwc5StaticCtrl(true));

    printf("  [PASS] test_k90_dual_pipe_x603_seam_plan (VIG1 tileStart=%u skip=%u, shared base IOVA=0x%x)\n",
           p1.ubwcTileStartX, p1.ubwcLeftSkipPx, p1.regSrc0Addr);
}

static void test_sidecar_table_and_lru() {
    const Ubwc5Layout lay = computeA830Ubwc5Layout(kK90LogicalW, kK90LogicalH, Ubwc5Format::Bgra8Unorm);
    ScanoutUbwc5SidecarTable tab;

    // Bind 64 surfaces to fill table completely
    for (uint32_t i = 1u; i <= ScanoutUbwc5SidecarTable::kCapacity; ++i) {
        const auto req = makeK90Req(i, 0x1000ULL + i, 0u);
        CHECK(tab.bind(req, lay.totalBytes, 0x80000000u, 0x000236FFu, 0u, 0u) == ValidateError::Ok);
    }
    CHECK(tab.activeCount() == 64u);

    // Touch surface 1 so surface 2 becomes the oldest LRU victim
    const auto *e1 = tab.lookup(1u);
    CHECK(e1 != nullptr && e1->k90Plan.valid && e1->k90Plan.splitX == 603u);

    // Inserting surface 65 must evict surface 2 (LRU), keeping surface 1
    const auto req65 = makeK90Req(65u, 0x1041ULL, 0u);
    CHECK(tab.bind(req65, lay.totalBytes, 0x82000000u, 0x000236FFu, 0u, 0u) == ValidateError::Ok);
    CHECK(tab.lookup(2u) == nullptr);
    CHECK(tab.lookup(1u) != nullptr);
    CHECK(tab.lookup(65u) != nullptr);

    // Unbind by BO handle
    CHECK(tab.unbindByBo(0x1041ULL) == 1u);
    CHECK(tab.lookup(65u) == nullptr);
    CHECK(tab.activeCount() == 63u);

    // Test deferred-active bind + lock-safe lookupCopy + atomic UBWC5<->Linear transitions
    const auto req99 = makeK90Req(99u, 0x2099ULL, 0u);
    CHECK(tab.bind(req99, lay.totalBytes, 0x83000000u, 0x000236FFu, 0u, 0u, /*initiallyActive=*/false) == ValidateError::Ok);
    Ubwc5SidecarEntry snap{};
    CHECK(!tab.lookupCopy(99u, &snap)); // inactive until GPU submits UBWC5 frame
    CHECK(tab.setSurfaceUbwc5Active(99u, true));
    CHECK(tab.lookupCopy(99u, &snap));
    CHECK(snap.iosurfaceId == 99u && snap.activeUbwc5 && snap.k90Plan.valid);
    // Toggle back to linear without evicting sidecar geometry
    CHECK(tab.setSurfaceUbwc5Active(99u, false));
    CHECK(!tab.lookupCopy(99u, &snap));
    CHECK(tab.lookup(99u) == nullptr);
    // Re-activate seamlessly on next UBWC5 submit
    CHECK(tab.setSurfaceUbwc5Active(99u, true));
    CHECK(tab.lookupCopy(99u, &snap));
    CHECK(snap.geom.width == kK90LogicalW && snap.geom.height == kK90LogicalH);

    // Verify lock-free atomic word copy matches locked snapshot
    Ubwc5SidecarEntry lfSnap{};
    bool contended = true;
    CHECK(tab.lookupCopyLockFree(99u, &lfSnap, 64u, &contended));
    CHECK(!contended);
    CHECK(lfSnap.iosurfaceId == 99u && lfSnap.activeUbwc5 && lfSnap.inUse);
    CHECK(lfSnap.geom.width == kK90LogicalW && lfSnap.geom.height == kK90LogicalH);
    CHECK(lfSnap.geom.pixelOffset == lay.pixelOffset && lfSnap.geom.pixelStride == lay.pixelStride);
    CHECK(lfSnap.k90Plan.valid && lfSnap.k90Plan.splitX == 603u);

    // Verify prepareBind + commitPreparedBind path
    const auto req101 = makeK90Req(101u, 0x2101ULL, 1u);
    const auto prep = ScanoutUbwc5SidecarTable::prepareBind(
        req101, lay.totalBytes, 0x84000000u, 0x000236FFu, 0u, 0u, /*initiallyActive=*/true);
    CHECK(prep.ok());
    CHECK(tab.commitPreparedBind(prep) == ValidateError::Ok);
    CHECK(tab.lookupCopyLockFree(101u, &lfSnap, 64u, &contended));
    CHECK(!contended && lfSnap.iosurfaceId == 101u && lfSnap.k90Plan.pipe[0].is10BitDx);

    // Verify bounded retry exits cleanly when writer is stuck in odd seqlock (no livelock)
    tab.debugBeginWriteForTest();
    CHECK((tab.debugSeqlockValue() & 1u) == 1u);
    contended = false;
    CHECK(!tab.lookupCopyLockFree(99u, &lfSnap, /*maxRetries=*/8u, &contended));
    CHECK(contended);
    tab.debugEndWriteForTest();
    CHECK((tab.debugSeqlockValue() & 1u) == 0u);
    CHECK(tab.lookupCopyLockFree(99u, &lfSnap, /*maxRetries=*/8u, &contended));
    CHECK(!contended && lfSnap.iosurfaceId == 99u);

    printf("  [PASS] test_sidecar_table_and_lru (+ deferred-active, lock-free seqlock, bounded retry)\n");
}

static void test_seqlock_concurrent_stress() {
    const Ubwc5Layout lay = computeA830Ubwc5Layout(kK90LogicalW, kK90LogicalH, Ubwc5Format::Bgra8Unorm);
    ScanoutUbwc5SidecarTable tab;
    const auto reqA = makeK90Req(777u, 0x7770ULL, 0u);
    const auto reqB = makeK90Req(888u, 0x8880ULL, 1u);
    CHECK(tab.bind(reqA, lay.totalBytes, 0x81000000u, 0x000236FFu, 0u, 0u, true) == ValidateError::Ok);
    CHECK(tab.bind(reqB, lay.totalBytes, 0x82000000u, 0x000236FFu, 0u, 0u, true) == ValidateError::Ok);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> goodReads{0};
    std::atomic<uint64_t> contendedReads{0};

    auto readerFn = [&]() {
        Ubwc5SidecarEntry snap{};
        while (!stop.load(std::memory_order_relaxed)) {
            for (uint32_t sid : {777u, 888u}) {
                bool contended = false;
                if (tab.lookupCopyLockFree(sid, &snap, 64u, &contended)) {
                    // Validate zero torn reads across all fields
                    CHECK(snap.inUse && snap.activeUbwc5 && snap.iosurfaceId == sid);
                    CHECK(snap.geom.width == kK90LogicalW && snap.geom.height == kK90LogicalH);
                    CHECK(snap.geom.pixelOffset == lay.pixelOffset);
                    CHECK(snap.geom.pixelStride == lay.pixelStride);
                    CHECK(snap.k90Plan.valid && snap.k90Plan.splitX == 603u);
                    const bool expect10 = (sid == 888u);
                    CHECK(snap.k90Plan.pipe[0].is10BitDx == expect10);
                    goodReads.fetch_add(1u, std::memory_order_relaxed);
                } else if (contended) {
                    contendedReads.fetch_add(1u, std::memory_order_relaxed);
                }
            }
        }
    };

    std::thread r1(readerFn);
    std::thread r2(readerFn);

    for (uint32_t iter = 0u; iter < 5000u; ++iter) {
        const uint32_t sid = (iter & 1u) ? 888u : 777u;
        const uint32_t fmt = (iter & 1u) ? 1u : 0u;
        const uint32_t dpuIova = 0x81000000u + ((iter & 0xFu) << 16);
        const auto req = makeK90Req(sid, 0x7000ULL + sid, fmt);
        const auto prep = ScanoutUbwc5SidecarTable::prepareBind(
            req, lay.totalBytes, dpuIova, 0x000236FFu, 0u, 0u, (iter % 3u) != 0u);
        CHECK(tab.commitPreparedBind(prep) == ValidateError::Ok);
        tab.setSurfaceUbwc5Active(sid, true);
    }

    stop.store(true, std::memory_order_relaxed);
    r1.join();
    r2.join();
    CHECK(goodReads.load() > 0u);
    printf("  [PASS] test_seqlock_concurrent_stress (goodReads=%llu contended=%llu, zero torn reads)\n",
           static_cast<unsigned long long>(goodReads.load()),
           static_cast<unsigned long long>(contendedReads.load()));
}

int main() {
    printf("Running M3 UBWC 5.0 Scanout & K90 x=603 Seam tests...\n");
    test_ubwc5_validator_boundaries();
    test_k90_dual_pipe_x603_seam_plan();
    test_sidecar_table_and_lru();
    test_seqlock_concurrent_stress();
    printf("ALL M3 UBWC 5.0 SCANOUT TESTS PASSED!\n");
    return 0;
}
