// SPDX-License-Identifier: MIT
//
// test_m3_ubwc5_seam_probe.cpp -- Host ASan/UBSan verification of K90
// 1206x2622 -> 1156x2510 dual-VIG (x=603) UBWC 5.0 seam probe & negative tests
// proving the verifier immediately catches a 1-pixel seam shift or drop.
#include "ubwc5_seam_probe.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

using namespace a830::pm4;
using namespace a830::scanout;
using namespace a830::probe;

int main() {
    printf("Running M3 K90 UBWC 5.0 x=603 Seam Probe tests...\n");

    const Ubwc5Layout lay = computeA830Ubwc5Layout(kK90LogicalW, kK90LogicalH, Ubwc5Format::Bgra8Unorm);
    A830BindScanoutUbwc5Req req{};
    req.iosurface_id = 1u;
    req.width        = kK90LogicalW;
    req.height       = kK90LogicalH;
    req.pixel_offset = lay.pixelOffset;
    req.pixel_stride = lay.pixelStride;
    req.meta_stride  = lay.metaStride;
    req.format       = 0u;

    const auto geom = validateUbwc5ScanoutReq(req, lay.totalBytes, 0x80000000u);
    CHECK(geom.ok());
    const auto plan = planDualPipeUbwc5Scanout(geom, kK90PanelW0, kK90PanelW1, kK90PanelH,
                                               0x000236FFu, 0u, 0u);
    CHECK(plan.valid && plan.splitX == 603u && plan.seamNonTileAligned);

    const auto img = generateK90SeamProbeImage(kK90LogicalW, kK90LogicalH, plan.splitX);
    CHECK(img.size() == static_cast<size_t>(kK90LogicalW) * kK90LogicalH);

    // 1. Healthy K90 plan MUST pass with exact 602|603 Magenta|Cyan adjacency
    const auto goodRep = verifyDualPipeUbwc5Seam(plan, img, kK90LogicalW, kK90LogicalH);
    CHECK(goodRep.passed);
    CHECK(goodRep.vig0FetchStartTileX == 0u);
    CHECK(goodRep.vig1FetchStartTileX == 592u);
    CHECK(goodRep.vig1LeftCropPx == 11u);
    CHECK(goodRep.vig0LastLogicalX == 602u);
    CHECK(goodRep.vig1FirstLogicalX == 603u);
    CHECK(goodRep.maxGradientJumpAcross <= 2u);

    // 2. Negative test: simulate wrong VIG1 leftSkip (e.g., 12 instead of 11 -> skips column 603!)
    DualPipeUbwc5Plan badPlan = plan;
    badPlan.pipe[1].ubwcLeftSkipPx = 12u;
    const auto badRep = verifyDualPipeUbwc5Seam(badPlan, img, kK90LogicalW, kK90LogicalH);
    CHECK(!badRep.passed);
    CHECK(badRep.vig1FirstLogicalX == 604u); // Immediately caught!

    // 3. Verify PPM export on a small crop (fast under ASan)
    const char *tmpPpm = "/tmp/a830_seam_probe_test.ppm";
    const auto smallImg = generateK90SeamProbeImage(64u, 32u, 32u);
    CHECK(writeProbePpm(tmpPpm, smallImg, 64u, 32u));
    ::unlink(tmpPpm);

    printf("  [PASS] K90 1206x2622 seam probe (602|603 clean, 1px slip caught)\n");
    printf("ALL M3 UBWC 5.0 SEAM PROBE TESTS PASSED!\n");
    return 0;
}
