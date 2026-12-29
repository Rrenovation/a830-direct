// SPDX-License-Identifier: MIT
//
// ubwc5_seam_probe.cpp -- Standalone CLI generator & verifier for K90
// 1206x2622 -> 1156x2510 dual-VIG (x=603) UBWC 5.0 seam calibration.
//
// Usage:
//   ubwc5_seam_probe [--dump-ppm /path/to/k90_seam_probe.ppm]
#include "ubwc5_seam_probe.hpp"

#include <stdio.h>
#include <string.h>

using namespace a830::pm4;
using namespace a830::scanout;
using namespace a830::probe;

int main(int argc, char **argv) {
    const char *ppmPath = nullptr;
    for (int i = 1; i + 1 < argc; ++i) {
        if (strcmp(argv[i], "--dump-ppm") == 0) {
            ppmPath = argv[i + 1];
        }
    }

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
    const auto plan = planDualPipeUbwc5Scanout(geom, kK90PanelW0, kK90PanelW1, kK90PanelH,
                                               0x000236FFu, 0u, 0u);
    const auto img  = generateK90SeamProbeImage(kK90LogicalW, kK90LogicalH, plan.splitX);
    const auto rep  = verifyDualPipeUbwc5Seam(plan, img, kK90LogicalW, kK90LogicalH);

    printf("K90 UBWC 5.0 Dual-Pipe Seam Probe (%ux%u -> %u+%ux%u, split_x=%u)\n",
           kK90LogicalW, kK90LogicalH, kK90PanelW0, kK90PanelW1, kK90PanelH, plan.splitX);
    printf("  UBWC5 layout : meta=%uB (stride=%u), pixOff=%uB (stride=%u), total=%.2f MiB\n",
           lay.metaSize, lay.metaStride, lay.pixelOffset, lay.pixelStride,
           static_cast<double>(lay.totalBytes) / (1024.0 * 1024.0));
    printf("  VIG0/VIG1    : tileStart=(%u, %u), VIG1 leftSkip=%u, seamCols=(%u|%u), gradJump=%u -> %s\n",
           rep.vig0FetchStartTileX, rep.vig1FetchStartTileX, rep.vig1LeftCropPx,
           rep.vig0LastLogicalX, rep.vig1FirstLogicalX, rep.maxGradientJumpAcross,
           rep.passed ? "PASS" : "FAIL");

    if (ppmPath) {
        if (!writeProbePpm(ppmPath, img, kK90LogicalW, kK90LogicalH)) {
            fprintf(stderr, "Failed to write PPM to %s\n", ppmPath);
            return 1;
        }
        printf("  Wrote diagnostic PPM: %s\n", ppmPath);
    }
    return rep.passed ? 0 : 1;
}
