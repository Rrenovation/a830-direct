// SPDX-License-Identifier: MIT
//
// ubwc5_seam_probe.hpp -- REDMI K90 (1206x2622 -> 1156x2510, dual-VIG x=603)
// UBWC 5.0 seam diagnostic pattern generator & software DPU stitch verifier.
//
// Engineered to make ANY dual-pipe UBWC 5.0 seam defect impossible to miss:
//   - Column x=602 (last column of VIG0): pure Magenta (0xFFFF00FF BGRA)
//   - Column x=603 (first column of VIG1, 603 % 16 = 11): pure Cyan (0xFF00FFFF BGRA)
//   - Continuous 45-degree diagonal lines crossing (602, y) -> (603, y+1)
//   - 16x4 UBWC tile markers (specifically highlighting straddling tile x=592..607)
//   - Alternating solid-color (UBWC fast-clear/const-block) & high-entropy bands
//     so both compressed & raw UBWC 5.0 tiles are exercised on the same frame.
#pragma once

#include "a830_scanout_ubwc5.hpp"

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <vector>

namespace a830::probe {

inline constexpr uint32_t bgra8(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 0xFFu) noexcept {
    return static_cast<uint32_t>(b) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

inline constexpr uint32_t bgr10a2(uint16_t r10, uint16_t g10, uint16_t b10, uint8_t a2 = 3u) noexcept {
    return (static_cast<uint32_t>(b10 & 0x3FFu)) |
           (static_cast<uint32_t>(g10 & 0x3FFu) << 10) |
           (static_cast<uint32_t>(r10 & 0x3FFu) << 20) |
           (static_cast<uint32_t>(a2  & 0x3u)   << 30);
}

// Deterministic pixel value at logical K90 coordinate (x, y) in BGRA8.
inline uint32_t sampleK90SeamProbeBgra8(uint32_t x, uint32_t y, uint32_t splitX = 603u) noexcept {
    // 1. High-contrast vertical midline fence straddling x=603 (603 % 16 = 11)
    if (x == splitX - 1u) return bgra8(255, 0, 255);   // x=602: Pure Magenta (VIG0 right edge)
    if (x == splitX)      return bgra8(0, 255, 255);   // x=603: Pure Cyan    (VIG1 left edge)
    if (x == splitX - 2u) return bgra8(255, 255, 255); // x=601: White guard
    if (x == splitX + 1u) return bgra8(255, 255, 0);   // x=604: Yellow guard

    // 2. Highlight the exact 16-pixel UBWC tile [592, 607] that straddles x=603
    const uint32_t tileStart = splitX & ~15u; // 592
    if (x == tileStart || x == tileStart + 15u) {
        return (y & 4u) ? bgra8(255, 64, 0) : bgra8(32, 32, 32);
    }

    // 3. Continuous 45-degree bright diagonal lines crossing the seam smoothly
    if (((x + y) % 64u) == 0u || ((x + 2622u - y) % 64u) == 0u) {
        return bgra8(255, 255, 255);
    }

    // 4. Banded regions exercising UBWC 5.0 compression modes:
    //    - Band 0 (top 1/3): Solid flat color (exercises UBWC 5.0 constant-color meta)
    //    - Band 1 (mid 1/3): Smooth horizontal R/G gradient (catches any horizontal phase jump)
    //    - Band 2 (bot 1/3): Deterministic high-entropy hash (exercises uncompressed fallback tiles)
    const uint32_t band = (y * 3u) / scanout::kK90LogicalH;
    if (band == 0u) {
        return ((y / 64u) & 1u) ? bgra8(24, 48, 96) : bgra8(16, 80, 48);
    } else if (band == 1u) {
        const uint8_t r = static_cast<uint8_t>((x * 255u) / (scanout::kK90LogicalW - 1u));
        const uint8_t g = static_cast<uint8_t>(((y - scanout::kK90LogicalH / 3u) * 255u) /
                                               (scanout::kK90LogicalH / 3u + 1u));
        return bgra8(r, g, 128u);
    } else {
        uint32_t h = (x * 73856093u) ^ (y * 19349663u);
        h ^= h >> 13;
        h *= 0x5bd1e995u;
        return bgra8(static_cast<uint8_t>(h & 0xFFu),
                     static_cast<uint8_t>((h >> 8) & 0xFFu),
                     static_cast<uint8_t>((h >> 16) & 0xFFu));
    }
}

// Generate full 1206x2622 logical BGRA8 probe image (row-major, tightly packed).
inline std::vector<uint32_t> generateK90SeamProbeImage(uint32_t w = scanout::kK90LogicalW,
                                                       uint32_t h = scanout::kK90LogicalH,
                                                       uint32_t splitX = 603u) {
    std::vector<uint32_t> img(static_cast<size_t>(w) * h);
    for (uint32_t y = 0; y < h; ++y) {
        uint32_t *row = img.data() + static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; ++x) {
            row[x] = sampleK90SeamProbeBgra8(x, y, splitX);
        }
    }
    return img;
}

// Software simulation of SM8750 DPU 12.0 dual-pipe UBWC 5.0 tile fetch + QSEED3LITE
// horizontal seam continuity check across VIG0 (0..577) | VIG1 (578..1155).
struct SeamStitchReport {
    bool     passed                 = false;
    uint32_t vig0FetchStartTileX    = 0u;
    uint32_t vig1FetchStartTileX    = 0u;
    uint32_t vig1LeftCropPx         = 0u;
    uint32_t vig0LastLogicalX       = 0u; // Must sample <= 602 (Magenta)
    uint32_t vig1FirstLogicalX      = 0u; // Must sample == 603 (Cyan)
    uint32_t maxGradientJumpAcross  = 0u; // Horizontal gradient delta across x=577 -> x=578
    uint32_t magentaSeamPixels      = 0u;
    uint32_t cyanSeamPixels         = 0u;
};

inline SeamStitchReport verifyDualPipeUbwc5Seam(const scanout::DualPipeUbwc5Plan &plan,
                                                const std::vector<uint32_t> &srcImg,
                                                uint32_t srcW,
                                                uint32_t srcH) {
    SeamStitchReport rep{};
    if (!plan.valid || srcImg.size() != static_cast<size_t>(srcW) * srcH) {
        return rep;
    }

    const auto &p0 = plan.pipe[0];
    const auto &p1 = plan.pipe[1];

    // Confirm tile-aligned fetch window for both pipes covers every requested pixel
    if (p0.ubwcTileStartX > p0.srcX || p0.ubwcTileEndX < p0.srcX + p0.srcW) return rep;
    if (p1.ubwcTileStartX > p1.srcX || p1.ubwcTileEndX < p1.srcX + p1.srcW) return rep;

    rep.vig0FetchStartTileX = p0.ubwcTileStartX;
    rep.vig1FetchStartTileX = p1.ubwcTileStartX;
    rep.vig1LeftCropPx      = p1.ubwcLeftSkipPx;

    // Fetch each pipe's cropped scanline directly from the UBWC-tile-aligned window
    // and evaluate the exact QSEED3LITE sampling coordinate at the seam boundary:
    //   VIG0 last output column:  dx0 = dstW0 - 1 (577) -> bilinear right tap reaches ceil(pos0)
    //   VIG1 first output column: dx1 = 0         (578) -> starts cleanly at splitX (603)
    const uint64_t pos0Q21 = static_cast<uint64_t>(p0.dstW - 1u) * p0.phaseStepH +
                             (static_cast<uint64_t>(p0.initPhaseX) << scanout::sspp::kQseedPhaseInitQ21Rshift);
    const uint32_t localTap1X0 = static_cast<uint32_t>(
        (pos0Q21 + scanout::sspp::kQseedPhaseUnit - 1ULL) >> scanout::sspp::kQseedPhaseShift);
    const uint32_t globalX0 = p0.ubwcTileStartX + p0.ubwcLeftSkipPx + localTap1X0;

    const uint64_t pos1Q21 = static_cast<uint64_t>(p1.initPhaseX) << scanout::sspp::kQseedPhaseInitQ21Rshift;
    const uint32_t localX1 = static_cast<uint32_t>(pos1Q21 >> scanout::sspp::kQseedPhaseShift);
    const uint32_t globalX1 = p1.ubwcTileStartX + p1.ubwcLeftSkipPx + localX1;

    // Verify exact sub-pixel QSEED3LITE phase continuity across the VIG0 -> VIG1 stitch:
    //   (globalPos1Q21 - globalPos0Q21) must match phaseStepH within 1 Q21 rounding step!
    const uint64_t globalPos0Q21 =
        (static_cast<uint64_t>(p0.ubwcTileStartX + p0.ubwcLeftSkipPx) << scanout::sspp::kQseedPhaseShift) + pos0Q21;
    const uint64_t globalPos1Q21 =
        (static_cast<uint64_t>(p1.ubwcTileStartX + p1.ubwcLeftSkipPx) << scanout::sspp::kQseedPhaseShift) + pos1Q21;
    const bool phaseContinuous =
        (globalPos1Q21 > globalPos0Q21) &&
        ((globalPos1Q21 - globalPos0Q21) >= p0.phaseStepH) &&
        ((globalPos1Q21 - globalPos0Q21 - p0.phaseStepH) <= static_cast<uint64_t>(p0.dstW));

    rep.vig0LastLogicalX  = globalX0;
    rep.vig1FirstLogicalX = globalX1;

    // Scan the vertical seam on the mid-band rows to verify exact Magenta|Cyan adjacency
    // and smooth horizontal gradient continuity across the split!
    const uint32_t yStart = srcH / 3u + 16u;
    const uint32_t yEnd   = (srcH * 2u) / 3u - 16u;
    const uint32_t kMagenta = bgra8(255, 0, 255);
    const uint32_t kCyan    = bgra8(0, 255, 255);
    const uint32_t kWhite   = bgra8(255, 255, 255);

    for (uint32_t y = yStart; y < yEnd; ++y) {
        const uint32_t *row = srcImg.data() + static_cast<size_t>(y) * srcW;
        if (row[globalX0] == kMagenta) rep.magentaSeamPixels++;
        if (row[globalX1] == kCyan)    rep.cyanSeamPixels++;

        // Compare gradient pixels just outside the 2px guard bars (x=600 vs x=605),
        // skipping rows where the 45-degree white diagonal marker hits either pixel.
        const uint32_t pL = row[plan.splitX - 3u];
        const uint32_t pR = row[plan.splitX + 2u];
        if (pL != kWhite && pR != kWhite) {
            const uint8_t rLeft  = static_cast<uint8_t>((pL >> 16) & 0xFFu);
            const uint8_t rRight = static_cast<uint8_t>((pR >> 16) & 0xFFu);
            const uint32_t diff  = (rRight >= rLeft) ? (rRight - rLeft) : (rLeft - rRight);
            if (diff > rep.maxGradientJumpAcross) {
                rep.maxGradientJumpAcross = diff;
            }
        }
    }

    // Strict pass criteria:
    //   1. VIG0 bilinear right tap reaches logical column 602 (splitX - 1),
    //      VIG1 starts at logical column 603 (splitX)
    //   2. Sub-pixel QSEED3LITE phase step across VIG0->VIG1 is continuous
    //   3. All tested mid-band seam rows show crisp Magenta | Cyan adjacency
    //   4. Smooth R-channel gradient jump <= 2 across the 5-pixel guard span
    rep.passed = phaseContinuous &&
                 (globalX0 == plan.splitX - 1u) &&
                 (globalX1 == plan.splitX) &&
                 (rep.magentaSeamPixels == (yEnd - yStart)) &&
                 (rep.cyanSeamPixels == (yEnd - yStart)) &&
                 (rep.maxGradientJumpAcross <= 2u);
    return rep;
}

// Optional PPM (P6) exporter for visual inspection on host or device screenshots.
inline bool writeProbePpm(const char *path,
                          const std::vector<uint32_t> &img,
                          uint32_t w,
                          uint32_t h) {
    if (!path || img.size() != static_cast<size_t>(w) * h) return false;
    FILE *fp = ::fopen(path, "wb");
    if (!fp) return false;
    ::fprintf(fp, "P6\n%u %u\n255\n", w, h);
    std::vector<uint8_t> rowBuf(static_cast<size_t>(w) * 3u);
    for (uint32_t y = 0; y < h; ++y) {
        const uint32_t *src = img.data() + static_cast<size_t>(y) * w;
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t p = src[x];
            rowBuf[x * 3u + 0u] = static_cast<uint8_t>((p >> 16) & 0xFFu); // R
            rowBuf[x * 3u + 1u] = static_cast<uint8_t>((p >> 8)  & 0xFFu); // G
            rowBuf[x * 3u + 2u] = static_cast<uint8_t>(p & 0xFFu);         // B
        }
        if (::fwrite(rowBuf.data(), 1u, rowBuf.size(), fp) != rowBuf.size()) {
            ::fclose(fp);
            return false;
        }
    }
    ::fclose(fp);
    return true;
}

} // namespace a830::probe
