// SPDX-License-Identifier: MIT
//
// a830_scanout_ubwc5.hpp -- M3 SM8750 DPU 12.0 UBWC 5.0 zero-copy scanout
// geometry validator, Sidecar registry, and REDMI K90 dual-VIG (x=603 seam)
// SSPP/QSEED3LITE register planner.
//
// Hardware truths verified from K90 DPU 12.0 (`MiniFramebufferDpuScale.inc`,
// `MiniFramebufferDirect.inc`, `MiniFramebufferFlip.inc`):
//   - MDSS base: 0x0AE00000, MDP offset: +0x1000, VIG0: +0x4000, VIG1: +0x6000.
//   - K90 logical iOS surface: 1206x2622 (BGRA8 or BGR10A2/'l10r').
//   - K90 physical panel:      1156x2510 (dual pipe VIG0+VIG1: 578+578 -> LM0+LM1).
//   - Exact horizontal split:  split_x = 603 (NON-16px UBWC tile aligned: 603 % 16 = 11!).
//   - CRITICAL UBWC 5.0 dual-pipe rule:
//       * BOTH VIG0 and VIG1 MUST point SRC0_ADDR (pixel) & SRC2_ADDR (meta)
//         to the SAME buffer base IOVA (NEVER offset SRC0_ADDR by split_x*4!).
//       * Right pipe VIG1 crops at x=603 via SSPP_SRC_XY=(603, 0) +
//         SSPP_OP_MODE.SPLIT_ORDER + aligned SW_PIX_EXT overfetch so the UBWC
//         5.0 tile fetcher decodes from tile x=592 cleanly without seam cracks!
#pragma once

#include "a830_ring_abi.h"
#include "a830_surface_layout.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

namespace a830::scanout {

// =========================================================================
// 1. SM8750 DPU 12.0 & REDMI K90 Display Constants
// =========================================================================
inline constexpr uint64_t kMdssPhysBase             = 0x0AE00000ULL;
inline constexpr uint32_t kMdssUbwcStatic           = 0x0144u; // Linux msm_mdss.c: REG_MDSS_UBWC_STATIC
inline constexpr uint32_t kMdssUbwcCtrl2            = 0x0150u; // Linux msm_mdss.c: REG_MDSS_UBWC_CTRL_2
inline constexpr uint32_t kMdssUbwcPredictionMode   = 0x0154u; // Linux msm_mdss.c: REG_MDSS_UBWC_PREDICTION_MODE
// SM8750 (sm8750_data, UBWC 5.0): swizzle=6, bank_spread=1, hbb=16 (3<<4), mal=32B (0<<8), macrotile=1 (1<<12)
inline constexpr uint32_t kSm8750MdssUbwcStatic     = 0x0000103Eu;
inline constexpr uint32_t kSm8750MdssUbwcCtrl2      = 4u; // qcom_ubwc_version_tag(UBWC_5_0)
inline constexpr uint32_t kSm8750MdssUbwcPredMode   = 1u; // UBWC >= 4.0 prediction_mode=1
// NativeMetal/Mesa TILE6_3+UBWC uses WZYX ([R,G,B,A]) memory order -> DPU unpack C3=A(3), C2=B(1), C1=G(0), C0=R(2)
inline constexpr uint32_t kSsppUnpackWzyxRgba       = 0x03010002u;
inline constexpr uint32_t kMdpOffset                = 0x1000u;
inline constexpr uint32_t kVig0Base                 = 0x4000u;
inline constexpr uint32_t kVig1Base                 = 0x6000u;
inline constexpr uint32_t kVig0FlushBit             = (1u << 0);
inline constexpr uint32_t kVig1FlushBit             = (1u << 1);

// DPU SMMU 32-bit IOVA window (from MiniFramebufferDirect.inc)
inline constexpr uint32_t kDpuIovaBase              = 0x80000000u;
inline constexpr uint32_t kDpuIovaLimit             = 0xC0000000u;
inline constexpr uint32_t kDpuAddrAlign             = 0x100u; // 256-byte SSPP address align

// K90 logical canvas & physical panel geometry
inline constexpr uint32_t kK90LogicalW              = 1206u;
inline constexpr uint32_t kK90LogicalH              = 2622u;
inline constexpr uint32_t kK90PanelW0               = 578u;
inline constexpr uint32_t kK90PanelW1               = 578u;
inline constexpr uint32_t kK90PanelW                = kK90PanelW0 + kK90PanelW1; // 1156
inline constexpr uint32_t kK90PanelH                = 2510u;

// DPU 12.0 SSPP register offsets (relative to MDP + pipeBase)
namespace sspp {
inline constexpr uint32_t kSrcSize                  = 0x000u;
inline constexpr uint32_t kSrcXy                    = 0x008u;
inline constexpr uint32_t kOutSize                  = 0x00Cu;
inline constexpr uint32_t kOutXy                    = 0x010u;
inline constexpr uint32_t kSrc0Addr                 = 0x014u; // UBWC pixel plane base
inline constexpr uint32_t kSrc1Addr                 = 0x018u;
inline constexpr uint32_t kSrc2Addr                 = 0x01Cu; // UBWC metadata plane base
inline constexpr uint32_t kSrc3Addr                 = 0x020u;
inline constexpr uint32_t kYStride0                 = 0x024u; // Pixel plane stride (bits 15:0)
inline constexpr uint32_t kYStride1                 = 0x028u; // Meta plane stride (bits 15:0)
inline constexpr uint32_t kSrcFormat                = 0x030u;
inline constexpr uint32_t kSrcUnpackPattern         = 0x034u;
inline constexpr uint32_t kOpMode                   = 0x038u;
inline constexpr uint32_t kUbwcStaticCtrl           = 0x044u; // Linux dpu_hw_sspp.c: SSPP_UBWC_STATIC_CTRL
inline constexpr uint32_t kFetchConfig              = 0x048u; // Linux dpu_hw_sspp.c: SSPP_FETCH_CONFIG
inline constexpr uint32_t kSwPixExtC0Lr             = 0x100u;
inline constexpr uint32_t kSwPixExtC0Tb             = 0x104u;
inline constexpr uint32_t kSwPixExtC0Req            = 0x108u;
inline constexpr uint32_t kSwPixExtC1C2Lr           = 0x110u;
inline constexpr uint32_t kSwPixExtC1C2Tb           = 0x114u;
inline constexpr uint32_t kSwPixExtC1C2Req          = 0x118u;
inline constexpr uint32_t kSwPixExtC3Lr             = 0x120u;
inline constexpr uint32_t kSwPixExtC3Tb             = 0x124u;
inline constexpr uint32_t kSwPixExtC3Req            = 0x128u;
inline constexpr uint32_t kUbwcErrorStatus          = 0x138u; // Write BIT(31) to clear; [30:0] error bits
inline constexpr uint32_t kQseed3Offset             = 0xA00u;

// SRC_FORMAT bits (SM8750 DPU 12.0)
inline constexpr uint32_t kFmtDxBit                 = (1u << 14); // 10-bit BGR10A2 ('l10r')
inline constexpr uint32_t kFmtUnpackTight           = (1u << 17);
inline constexpr uint32_t kFmtFetchTypeMask         = (3u << 30);
inline constexpr uint32_t kFmtFetchTypeLinear       = (0u << 30);
inline constexpr uint32_t kFmtFetchTypeUbwc         = (2u << 30); // DPU_FETCH_UBWC

// OP_MODE bits (Linux dpu_hw_sspp.c + K90 MiniFramebufferDpuScale.inc)
inline constexpr uint32_t kOpModeBwcEn              = (1u << 0);  // MDSS_MDP_OP_BWC_EN (UBWC enable)
inline constexpr uint32_t kOpModeSplitOrder         = (1u << 4);  // Right pipe in dual-pipe split
inline constexpr uint32_t kOpModePeOverride         = (1u << 31); // MDSS_MDP_OP_PE_OVERRIDE

// FETCH_CONFIG reset value (Linux dpu_hw_sspp.c)
inline constexpr uint32_t kFetchConfigReset         = 0x00000087u;

// QSEED3LITE phase constants
inline constexpr uint32_t kQseedPhaseShift          = 21u;
inline constexpr uint32_t kQseedPhaseUnit           = (1u << kQseedPhaseShift);
inline constexpr uint32_t kQseedPhaseInitShift      = 15u; // Signed S5.15
inline constexpr uint32_t kQseedPhaseInitQ21Rshift  = kQseedPhaseShift - kQseedPhaseInitShift;
inline constexpr uint32_t kQseedPhaseStepMask       = 0x00FFFFFFu;
inline constexpr uint32_t kQseedPhaseInitMask       = 0x001FFFFFu;
} // namespace sspp

// =========================================================================
// 2. SM8750 UBWC 5.0 Static Control & Fetch Config Packing
//    Verified verbatim against mainline Linux 6.18 `dpu_hw_sspp.c`
//    (commit 258b080dc280) + `drivers/soc/qcom/ubwc_config.c` (`sm8750_data`):
//      - SSPP_UBWC_STATIC_CTRL (+0x44) for UBWC 5.0 RGB:
//          * 8-bit RGB (BGRA8):    BIT(30) | BIT(31) = 0xC0000000
//          * 10-bit DX (BGR10A2):  BIT(30)           = 0x40000000
//      - SSPP_FETCH_CONFIG (+0x48):
//          * DPU_FETCH_CONFIG_RESET_VALUE (0x87) | ((HBB - 13) << 18)
//          * SM8750 HBB = 16 -> hbbEnc = 3 -> 0x000C0087
// =========================================================================
inline constexpr uint32_t packSm8750Ubwc5StaticCtrl(bool is10BitDx = false) {
    return is10BitDx ? (1u << 30) : ((1u << 30) | (1u << 31));
}

inline constexpr uint32_t packSm8750FetchConfig(uint32_t highestBankBit = 16u) {
    const uint32_t hbbEnc = (highestBankBit >= 13u && highestBankBit <= 17u)
                                ? (highestBankBit - 13u)
                                : 3u;
    return sspp::kFetchConfigReset | ((hbbEnc & 0x7u) << 18);
}

// =========================================================================
// 3. UBWC 5.0 Scanout Request Validator (Cold-Path Control Plane Gate)
// =========================================================================
enum class ValidateError : uint32_t {
    Ok                  = 0u,
    UnsupportedFormat   = 1u,
    InvalidDimensions   = 2u,
    BadPixelOffset      = 3u,
    BadPixelStride      = 4u,
    BadMetaStride       = 5u,
    BufferTooSmall      = 6u,
    BadDpuIova          = 7u,
};

enum class Ubwc5Format : uint32_t {
    Bgra8Unorm  = 0u, // 4 bpp, 16x4 block
    Rgba10A2    = 1u, // 4 bpp, 16x4 block
    Rgba16Float = 2u, // 8 bpp, 8x4 block
};

inline a830_surface_layout computeA830Ubwc5Layout(uint32_t width, uint32_t height, Ubwc5Format fmt) {
    a830_surface_layout out{};
    const uint32_t cpp = (fmt == Ubwc5Format::Rgba16Float) ? 8u : 4u;
    (void)a830_compute_ubwc5_layout(width, height, cpp, &out);
    return out;
}

struct Ubwc5ValidatedGeometry {
    ValidateError       error       = ValidateError::InvalidDimensions;
    Ubwc5Format         format      = Ubwc5Format::Bgra8Unorm;
    a830_surface_layout expected{};
    uint32_t            width       = 0u;
    uint32_t            height      = 0u;
    uint32_t            metaOffset  = 0u;
    uint32_t            metaStride  = 0u;
    uint32_t            pixelOffset = 0u;
    uint32_t            pixelStride = 0u;
    uint32_t            dpuIova     = 0u;
    uint64_t            totalBytes  = 0ULL;

    bool ok() const { return error == ValidateError::Ok; }
};

inline Ubwc5ValidatedGeometry validateUbwc5ScanoutReq(const A830BindUbwc5Req &req,
                                                      uint64_t boBytes,
                                                      uint32_t dpuIova) {
    Ubwc5ValidatedGeometry out{};
    if (req.format > 1u) {
        out.error = ValidateError::UnsupportedFormat;
        return out;
    }
    const Ubwc5Format fmt = (req.format == 0u)
                                     ? Ubwc5Format::Bgra8Unorm
                                     : Ubwc5Format::Rgba10A2;
    const a830_surface_layout lay = computeA830Ubwc5Layout(req.width, req.height, fmt);
    if (!lay.valid) {
        out.error = ValidateError::InvalidDimensions;
        return out;
    }
    if ((req.pixel_offset & 0xFFFu) != 0u || req.pixel_offset < lay.ubwc_layer_size) {
        out.error = ValidateError::BadPixelOffset;
        return out;
    }
    if ((req.pixel_stride & 0xFFu) != 0u || req.pixel_stride < lay.pitch) {
        out.error = ValidateError::BadPixelStride;
        return out;
    }
    if ((req.meta_stride & 0x3Fu) != 0u || req.meta_stride < lay.ubwc_pitch) {
        out.error = ValidateError::BadMetaStride;
        return out;
    }
    const uint64_t alignedH  = a830_layout_align_up_u32(req.height, 16u);
    const uint64_t reqPixSz  = a830_layout_align_up_u32(static_cast<uint32_t>(req.pixel_stride * alignedH), 4096u);
    const uint64_t minTotal  = static_cast<uint64_t>(req.pixel_offset) + reqPixSz;
    if (boBytes < minTotal) {
        out.error = ValidateError::BufferTooSmall;
        return out;
    }
    if ((dpuIova & (kDpuAddrAlign - 1u)) != 0u ||
        dpuIova < kDpuIovaBase ||
        dpuIova >= kDpuIovaLimit ||
        minTotal > static_cast<uint64_t>(kDpuIovaLimit - dpuIova)) {
        out.error = ValidateError::BadDpuIova;
        return out;
    }

    out.error       = ValidateError::Ok;
    out.format      = fmt;
    out.expected    = lay;
    out.width       = req.width;
    out.height      = req.height;
    out.metaOffset  = 0u;
    out.metaStride  = req.meta_stride;
    out.pixelOffset = req.pixel_offset;
    out.pixelStride = req.pixel_stride;
    out.dpuIova     = dpuIova;
    out.totalBytes  = minTotal;
    return out;
}

// =========================================================================
// 4. K90 Dual-Pipe (VIG0 + VIG1) UBWC 5.0 Seam Planner (x=603 Alignment)
// =========================================================================
struct PipeUbwc5RegPlan {
    uint32_t pipeBase          = 0u;   // kVig0Base or kVig1Base
    uint32_t flushBit          = 0u;   // kVig0FlushBit or kVig1FlushBit
    uint32_t srcX              = 0u;   // 0 for VIG0, 603 for VIG1
    uint32_t srcY              = 0u;
    uint32_t srcW              = 0u;
    uint32_t srcH              = 0u;
    uint32_t dstX              = 0u;   // 0 for VIG0, 578 for VIG1
    uint32_t dstY              = 0u;
    uint32_t dstW              = 0u;
    uint32_t dstH              = 0u;

    // UBWC 5.0 tile fetch alignment diagnostics for non-16px seams (e.g. x=603)
    uint32_t ubwcBlockW        = 16u;
    uint32_t ubwcTileStartX    = 0u;   // Floor(srcX, 16) -> 592 for x=603
    uint32_t ubwcTileEndX      = 0u;   // Ceil(srcX + srcW, 16)
    uint32_t ubwcLeftSkipPx    = 0u;   // srcX - ubwcTileStartX -> 11 for x=603
    uint32_t ubwcRightPadPx    = 0u;   // ubwcTileEndX - (srcX + srcW)

    // Ready-to-write DPU 12.0 SSPP register values
    uint32_t regSrcSize        = 0u;
    uint32_t regSrcXy          = 0u;
    uint32_t regOutSize        = 0u;
    uint32_t regOutXy          = 0u;
    uint32_t regSrc0Addr       = 0u;   // Pixel plane base IOVA (SAME on both pipes!)
    uint32_t regSrc2Addr       = 0u;   // Meta plane base IOVA  (SAME on both pipes!)
    uint32_t regYStride0       = 0u;   // Pixel stride
    uint32_t regYStride1       = 0u;   // Meta stride
    uint32_t regSrcFormat      = 0u;   // FETCH_TYPE=UBWC + UNPACK_TIGHT + optional DX_BIT
    uint32_t regOpMode         = 0u;   // BWC_EN | PE_OVERRIDE (+ SPLIT_ORDER on VIG1)
    uint32_t regUbwcStaticCtrl = 0u;   // SM8750 UBWC 5.0 static ctrl (+0x44)
    uint32_t regFetchConfig    = 0u;   // SM8750 HBB=16 fetch config (+0x48)
    uint32_t regSwPixExtLr     = 0u;   // 0 (no artificial edge repeat/overfetch shift)
    uint32_t regSwPixExtTb     = 0u;   // 0
    uint32_t regSwPixExtReq    = 0u;   // Exact ROI [31:16]=srcH | [15:0]=srcW
    bool     is10BitDx         = false;

    // QSEED3LITE horizontal/vertical scaler parameters
    bool     scaleEnable       = false;
    uint32_t phaseStepH        = 0u;
    uint32_t phaseStepV        = 0u;
    uint32_t initPhaseX        = 0u;   // S5.15
    uint32_t initPhaseY        = 0u;   // S5.15
};

struct DualPipeUbwc5Plan {
    bool             valid           = false;
    uint32_t         splitX          = 0u;
    bool             seamNonTileAligned = false; // True when splitX % 16 != 0 (K90: 603 % 16 == 11!)
    uint32_t         combinedFlush   = 0u;
    PipeUbwc5RegPlan pipe[2]{};      // 0 = VIG0 (left), 1 = VIG1 (right)
};

inline DualPipeUbwc5Plan planDualPipeUbwc5Scanout(const Ubwc5ValidatedGeometry &geom,
                                                  uint32_t dstW0,
                                                  uint32_t dstW1,
                                                  uint32_t dstH,
                                                  uint32_t bootSrcFormat,
                                                  uint32_t bootOpMode0,
                                                  uint32_t bootOpMode1) {
    DualPipeUbwc5Plan out{};
    const uint32_t dstW = dstW0 + dstW1;
    if (!geom.ok() || dstW0 == 0u || dstW1 == 0u || dstH == 0u) {
        return out;
    }
    if (geom.width < dstW || geom.height < dstH ||
        geom.width > dstW * 4u || geom.height > dstH * 4u) {
        return out;
    }

    const bool scaleEnable = (geom.width != dstW) || (geom.height != dstH);
    const uint32_t stepH = static_cast<uint32_t>(
        (static_cast<uint64_t>(geom.width) << sspp::kQseedPhaseShift) / dstW);
    const uint32_t stepV = static_cast<uint32_t>(
        (static_cast<uint64_t>(geom.height) << sspp::kQseedPhaseShift) / dstH);

    // Exact split calculation matching K90 MiniFramebufferDpuScale.inc:
    // For 1206x2622 -> 578+578 x 2510: (1206 * 578) % 1156 == 0 -> splitX = 603, initX1 = 0!
    uint32_t splitX = 0u;
    uint32_t initX1 = 0u;
    if ((static_cast<uint64_t>(geom.width) * dstW0) % dstW == 0ULL) {
        splitX = static_cast<uint32_t>((static_cast<uint64_t>(geom.width) * dstW0) / dstW);
        initX1 = 0u;
    } else {
        const int64_t seamPos = static_cast<int64_t>(dstW0) * static_cast<int64_t>(stepH);
        splitX = static_cast<uint32_t>(seamPos >> sspp::kQseedPhaseShift);
        const int64_t remQ21 = seamPos - (static_cast<int64_t>(splitX) << sspp::kQseedPhaseShift);
        initX1 = static_cast<uint32_t>(
            (remQ21 + (1LL << (sspp::kQseedPhaseInitQ21Rshift - 1u))) >> sspp::kQseedPhaseInitQ21Rshift);
        if (initX1 >= (1u << sspp::kQseedPhaseInitShift) && splitX + 1u < geom.width) {
            splitX++;
            initX1 = 0u;
        }
    }
    if (splitX == 0u || splitX >= geom.width) {
        return out;
    }

    // Check whether last left bilinear tap crosses splitX
    uint32_t leftW = splitX;
    if (scaleEnable) {
        const int64_t lastLeft = static_cast<int64_t>(dstW0 - 1u) * static_cast<int64_t>(stepH);
        const uint32_t lastTap = static_cast<uint32_t>(
            (lastLeft + sspp::kQseedPhaseUnit - 1LL) >> sspp::kQseedPhaseShift);
        if (lastTap >= splitX) {
            leftW = splitX + (lastTap - splitX + 1u);
            if (leftW > geom.width) leftW = geom.width;
        }
    }

    const bool is10Bit = (geom.format == Ubwc5Format::Rgba10A2);
    const uint32_t srcFmt = (bootSrcFormat & ~(sspp::kFmtDxBit | sspp::kFmtFetchTypeMask)) |
                            sspp::kFmtFetchTypeUbwc |
                            sspp::kFmtUnpackTight |
                            (is10Bit ? sspp::kFmtDxBit : 0u);
    const uint32_t ubwcCtrl  = packSm8750Ubwc5StaticCtrl(is10Bit);
    const uint32_t fetchCfg  = packSm8750FetchConfig(16u);

    // CRITICAL UBWC 5.0 RULE: identical base addresses for BOTH VIG0 and VIG1!
    const uint32_t pixelBaseIova = geom.dpuIova + geom.pixelOffset;
    const uint32_t metaBaseIova  = geom.dpuIova + geom.metaOffset;

    const uint32_t srcXs[2]   = { 0u, splitX };
    const uint32_t srcWs[2]   = { leftW, geom.width - splitX };
    const uint32_t dstXs[2]   = { 0u, dstW0 };
    const uint32_t dstWs[2]   = { dstW0, dstW1 };
    const uint32_t bases[2]   = { kVig0Base, kVig1Base };
    const uint32_t flushes[2] = { kVig0FlushBit, kVig1FlushBit };
    const uint32_t opModes[2] = {
        (bootOpMode0 & ~sspp::kOpModeSplitOrder) | sspp::kOpModeBwcEn | sspp::kOpModePeOverride,
        (bootOpMode1 |  sspp::kOpModeSplitOrder) | sspp::kOpModeBwcEn | sspp::kOpModePeOverride
    };
    const uint32_t initXs[2]  = { 0u, initX1 & sspp::kQseedPhaseInitMask };

    constexpr uint32_t kUbwcBlockW = 16u;

    for (uint32_t i = 0u; i < 2u; ++i) {
        PipeUbwc5RegPlan &p = out.pipe[i];
        p.pipeBase          = bases[i];
        p.flushBit          = flushes[i];
        p.srcX              = srcXs[i];
        p.srcY              = 0u;
        p.srcW              = srcWs[i];
        p.srcH              = geom.height;
        p.dstX              = dstXs[i];
        p.dstY              = 0u;
        p.dstW              = dstWs[i];
        p.dstH              = dstH;

        p.ubwcBlockW        = kUbwcBlockW;
        p.ubwcTileStartX    = p.srcX & ~(kUbwcBlockW - 1u);
        p.ubwcTileEndX      = a830_layout_align_up_u32(p.srcX + p.srcW, kUbwcBlockW);
        p.ubwcLeftSkipPx    = p.srcX - p.ubwcTileStartX;
        p.ubwcRightPadPx    = p.ubwcTileEndX - (p.srcX + p.srcW);

        p.regSrcSize        = (p.srcW & 0xFFFFu) | ((p.srcH & 0xFFFFu) << 16);
        p.regSrcXy          = (p.srcX & 0xFFFFu) | ((p.srcY & 0xFFFFu) << 16);
        p.regOutSize        = (p.dstW & 0xFFFFu) | ((p.dstH & 0xFFFFu) << 16);
        p.regOutXy          = (p.dstX & 0xFFFFu) | ((p.dstY & 0xFFFFu) << 16);
        p.regSrc0Addr       = pixelBaseIova;
        p.regSrc2Addr       = metaBaseIova;
        p.regYStride0       = geom.pixelStride & 0xFFFFu;
        p.regYStride1       = geom.metaStride & 0xFFFFu;
        p.regSrcFormat      = srcFmt;
        p.regOpMode         = opModes[i];
        p.regUbwcStaticCtrl = ubwcCtrl;
        p.regFetchConfig    = fetchCfg;
        p.is10BitDx         = is10Bit;

        // Verified against Linux dpu_hw_sspp.c & K90 MiniFramebufferDpuScale.inc:
        // SW_PIX_EXT LR/TB must remain 0 (non-zero LR sets left_rpt/left_ftch and
        // shifts the seam!); REQ equals exact pipe ROI. DPU 12.0 UBWC fetcher
        // internally aligns SRC_XY (x=603) down to 16px tile x=592.
        p.regSwPixExtLr     = 0u;
        p.regSwPixExtTb     = 0u;
        p.regSwPixExtReq    = p.regSrcSize;

        p.scaleEnable       = scaleEnable;
        p.phaseStepH        = stepH & sspp::kQseedPhaseStepMask;
        p.phaseStepV        = stepV & sspp::kQseedPhaseStepMask;
        p.initPhaseX        = initXs[i];
        p.initPhaseY        = 0u;
    }

    out.valid              = true;
    out.splitX             = splitX;
    out.seamNonTileAligned = (splitX % kUbwcBlockW) != 0u;
    out.combinedFlush      = kVig0FlushBit | kVig1FlushBit;
    return out;
}

// =========================================================================
// 5. Fixed-Capacity Sidecar Table (IOSurface ID -> Validated UBWC 5.0 Plan)
//    Zero heap allocation; used by A830_METHOD_BIND_UBWC5 & flip path.
// =========================================================================
struct Ubwc5SidecarEntry {
    bool                   inUse        = false;
    bool                   activeUbwc5  = true; // Current GPU-written layout (atomically switched on submit)
    uint32_t               iosurfaceId  = 0u;
    uint64_t               boHandle     = 0ULL;
    uint64_t               lastUsedSeq  = 0ULL;
    Ubwc5ValidatedGeometry geom{};
    DualPipeUbwc5Plan      k90Plan{};
};

class ScanoutUbwc5SidecarTable {
public:
    static constexpr uint32_t kCapacity = 64u;
    static constexpr uint32_t kDefaultLockFreeRetries = 64u;
    static constexpr uint32_t kEntryWords =
        static_cast<uint32_t>((sizeof(Ubwc5SidecarEntry) + sizeof(uint64_t) - 1u) / sizeof(uint64_t));

    static_assert(__is_trivially_copyable(Ubwc5SidecarEntry),
                  "Ubwc5SidecarEntry must be trivially copyable for atomic seqlock word transport");

    struct PreparedBind {
        ValidateError          error           = ValidateError::InvalidDimensions;
        uint32_t               iosurfaceId     = 0u;
        uint64_t               boHandle        = 0ULL;
        bool                   initiallyActive = true;
        Ubwc5ValidatedGeometry geom{};
        DualPipeUbwc5Plan      k90Plan{};

        bool ok() const { return error == ValidateError::Ok; }
    };

    static PreparedBind prepareBind(const A830BindUbwc5Req &req,
                                    uint64_t boBytes,
                                    uint32_t dpuIova,
                                    uint32_t bootSrcFormat,
                                    uint32_t bootOpMode0,
                                    uint32_t bootOpMode1,
                                    bool initiallyActive = true) {
        PreparedBind out{};
        if (req.iosurface_id == 0u) {
            out.error = ValidateError::InvalidDimensions;
            return out;
        }
        const Ubwc5ValidatedGeometry geom = validateUbwc5ScanoutReq(req, boBytes, dpuIova);
        if (!geom.ok()) {
            out.error = geom.error;
            return out;
        }
        DualPipeUbwc5Plan plan{};
        if (req.width == kK90LogicalW && req.height == kK90LogicalH) {
            plan = planDualPipeUbwc5Scanout(geom, kK90PanelW0, kK90PanelW1, kK90PanelH,
                                            bootSrcFormat, bootOpMode0, bootOpMode1);
        } else if ((req.width & 1u) == 0u) {
            // Native 1:1 dual-pipe split
            plan = planDualPipeUbwc5Scanout(geom, req.width / 2u, req.width / 2u, req.height,
                                            bootSrcFormat, bootOpMode0, bootOpMode1);
        }
        out.error           = ValidateError::Ok;
        out.iosurfaceId     = req.iosurface_id;
        out.boHandle        = req.bo_handle;
        out.initiallyActive = initiallyActive;
        out.geom            = geom;
        out.k90Plan         = plan;
        return out;
    }

    void reset() {
        beginWrite_();
        for (uint32_t i = 0; i < kCapacity; ++i) {
            entries_[i] = Ubwc5SidecarEntry{};
            publishSlot_(i);
        }
        seq_ = 0ULL;
        endWrite_();
    }

    // Commit a pre-validated bind inside the caller's non-preemptible writer spinlock.
    ValidateError commitPreparedBind(const PreparedBind &prep) {
        if (!prep.ok()) {
            return prep.error;
        }
        // Find existing entry, free slot, or LRU victim
        uint32_t targetIdx = kCapacity;
        uint32_t freeIdx = kCapacity;
        uint32_t lruIdx = 0u;
        for (uint32_t i = 0; i < kCapacity; ++i) {
            if (entries_[i].inUse && entries_[i].iosurfaceId == prep.iosurfaceId) {
                targetIdx = i;
                break;
            }
            if (!entries_[i].inUse && freeIdx == kCapacity) {
                freeIdx = i;
            }
            if (entries_[i].inUse && entries_[i].lastUsedSeq < entries_[lruIdx].lastUsedSeq) {
                lruIdx = i;
            }
        }
        if (targetIdx == kCapacity) {
            targetIdx = (freeIdx != kCapacity) ? freeIdx : lruIdx;
        }

        beginWrite_();
        Ubwc5SidecarEntry &target = entries_[targetIdx];
        target.inUse       = true;
        target.activeUbwc5 = prep.initiallyActive;
        target.iosurfaceId = prep.iosurfaceId;
        target.boHandle    = prep.boHandle;
        target.lastUsedSeq = ++seq_;
        target.geom        = prep.geom;
        target.k90Plan     = prep.k90Plan;
        publishSlot_(targetIdx);
        endWrite_();
        return ValidateError::Ok;
    }

    // Bind (or update) a validated UBWC 5.0 scanout surface and precompute its K90 dual-pipe plan.
    ValidateError bind(const A830BindUbwc5Req &req,
                       uint64_t boBytes,
                       uint32_t dpuIova,
                       uint32_t bootSrcFormat,
                       uint32_t bootOpMode0,
                       uint32_t bootOpMode1,
                       bool initiallyActive = true) {
        const PreparedBind prep = prepareBind(req, boBytes, dpuIova,
                                              bootSrcFormat, bootOpMode0, bootOpMode1,
                                              initiallyActive);
        return commitPreparedBind(prep);
    }

    const Ubwc5SidecarEntry *lookup(uint32_t iosurfaceId) {
        if (iosurfaceId == 0u) return nullptr;
        for (uint32_t i = 0; i < kCapacity; ++i) {
            if (entries_[i].inUse && entries_[i].activeUbwc5 && entries_[i].iosurfaceId == iosurfaceId) {
                entries_[i].lastUsedSeq = ++seq_;
                return &entries_[i];
            }
        }
        return nullptr;
    }

    // Lock-safe value copy for DPU presenter thread (caller holds writer lock).
    bool lookupCopy(uint32_t iosurfaceId, Ubwc5SidecarEntry *out) {
        if (iosurfaceId == 0u || !out) return false;
        for (uint32_t i = 0; i < kCapacity; ++i) {
            if (entries_[i].inUse && entries_[i].activeUbwc5 && entries_[i].iosurfaceId == iosurfaceId) {
                entries_[i].lastUsedSeq = ++seq_;
                *out = entries_[i];
                return true;
            }
        }
        return false;
    }

    // Query authoritative layout for ANY bound surface (active UBWC5 or deferred LINEAR).
    // Caller must hold writer lock (or single-threaded in host tests).
    bool lookupAnyCopy(uint32_t iosurfaceId, Ubwc5SidecarEntry *out) const {
        if (iosurfaceId == 0u || !out) return false;
        for (uint32_t i = 0; i < kCapacity; ++i) {
            if (entries_[i].inUse && entries_[i].iosurfaceId == iosurfaceId) {
                *out = entries_[i];
                return true;
            }
        }
        return false;
    }

    // Lock-free seqlock reader for the 120 Hz DPU flip hot path (zero mutexes, zero writes).
    // - Uses atomic uint64_t word loads (no C++ data-race UB on struct copy).
    // - Yields and bounds retries so a DPU realtime thread can never livelock.
    // - Writers must serialize via a non-preemptible spinlock around beginWrite_/endWrite_.
    bool lookupCopyLockFree(uint32_t iosurfaceId,
                            Ubwc5SidecarEntry *out,
                            uint32_t maxRetries = kDefaultLockFreeRetries,
                            bool *outContended = nullptr) const {
        if (outContended) *outContended = false;
        if (iosurfaceId == 0u || !out) return false;
        const uint32_t limit = (maxRetries == 0u) ? 1u : maxRetries;
        const uint64_t wantKey = makeSlotKey_(iosurfaceId, /*inUse=*/true, /*activeUbwc5=*/true);

        for (uint32_t attempt = 0u; attempt < limit; ++attempt) {
            const uint32_t s1 = __atomic_load_n(&seqlock_, __ATOMIC_ACQUIRE);
            if ((s1 & 1u) != 0u) {
                cpuYield_();
                continue;
            }
            bool found = false;
            Ubwc5SidecarEntry tmp{};
            for (uint32_t i = 0; i < kCapacity; ++i) {
                if (__atomic_load_n(&slotKey_[i], __ATOMIC_RELAXED) == wantKey) {
                    atomicReadEntry_(i, &tmp);
                    found = true;
                    break;
                }
            }
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            const uint32_t s2 = __atomic_load_n(&seqlock_, __ATOMIC_RELAXED);
            if (s1 == s2) {
                if (found) *out = tmp;
                return found;
            }
            cpuYield_();
        }
        if (outContended) *outContended = true;
        return false;
    }

    // Atomically toggle whether a bound scanout surface's latest GPU-rendered content is UBWC5 or Linear.
    bool setSurfaceUbwc5Active(uint32_t iosurfaceId, bool active) {
        if (iosurfaceId == 0u) return false;
        for (uint32_t i = 0; i < kCapacity; ++i) {
            if (entries_[i].inUse && entries_[i].iosurfaceId == iosurfaceId) {
                beginWrite_();
                entries_[i].activeUbwc5 = active;
                entries_[i].lastUsedSeq = ++seq_;
                publishSlot_(i);
                endWrite_();
                return true;
            }
        }
        return false;
    }

    bool unbindBySurface(uint32_t iosurfaceId) {
        for (uint32_t i = 0; i < kCapacity; ++i) {
            if (entries_[i].inUse && entries_[i].iosurfaceId == iosurfaceId) {
                beginWrite_();
                entries_[i] = Ubwc5SidecarEntry{};
                publishSlot_(i);
                endWrite_();
                return true;
            }
        }
        return false;
    }

    uint32_t unbindByBo(uint64_t boHandle) {
        uint32_t removed = 0u;
        beginWrite_();
        for (uint32_t i = 0; i < kCapacity; ++i) {
            if (entries_[i].inUse && entries_[i].boHandle == boHandle) {
                entries_[i] = Ubwc5SidecarEntry{};
                publishSlot_(i);
                removed++;
            }
        }
        endWrite_();
        return removed;
    }

    uint32_t activeCount() const {
        uint32_t n = 0u;
        for (uint32_t i = 0; i < kCapacity; ++i) {
            if (entries_[i].inUse) n++;
        }
        return n;
    }

    // Host test hook: inspect or simulate an in-progress writer (odd seqlock) for bounded-retry verification.
    uint32_t debugSeqlockValue() const {
        return __atomic_load_n(&seqlock_, __ATOMIC_ACQUIRE);
    }
    void debugBeginWriteForTest() { beginWrite_(); }
    void debugEndWriteForTest() { endWrite_(); }

private:
    static inline uint64_t makeSlotKey_(uint32_t iosurfaceId, bool inUse, bool activeUbwc5) {
        return (static_cast<uint64_t>(iosurfaceId) << 2) |
               (activeUbwc5 ? 2ULL : 0ULL) |
               (inUse ? 1ULL : 0ULL);
    }

    static inline void cpuYield_() {
#if defined(__aarch64__) || defined(__arm64__)
        __asm__ __volatile__("yield" ::: "memory");
#elif defined(__x86_64__) || defined(__i386__)
        __asm__ __volatile__("pause" ::: "memory");
#else
        __asm__ __volatile__("" ::: "memory");
#endif
    }

    void publishSlot_(uint32_t idx) {
        const Ubwc5SidecarEntry &src = entries_[idx];
        uint64_t words[kEntryWords]{};
        __builtin_memcpy(words, &src, sizeof(Ubwc5SidecarEntry));
        for (uint32_t w = 0u; w < kEntryWords; ++w) {
            __atomic_store_n(&rawSlots_[idx][w], words[w], __ATOMIC_RELAXED);
        }
        __atomic_store_n(&slotKey_[idx],
                         makeSlotKey_(src.iosurfaceId, src.inUse, src.activeUbwc5),
                         __ATOMIC_RELAXED);
    }

    void atomicReadEntry_(uint32_t idx, Ubwc5SidecarEntry *dst) const {
        uint64_t words[kEntryWords]{};
        for (uint32_t w = 0u; w < kEntryWords; ++w) {
            words[w] = __atomic_load_n(&rawSlots_[idx][w], __ATOMIC_RELAXED);
        }
        __builtin_memcpy(dst, words, sizeof(Ubwc5SidecarEntry));
    }

    void beginWrite_() {
        const uint32_t s = __atomic_load_n(&seqlock_, __ATOMIC_RELAXED);
        __atomic_store_n(&seqlock_, s + 1u, __ATOMIC_RELAXED);
        // Full store-ordering fence so odd seqlock is globally visible BEFORE any
        // subsequent relaxed atomic payload stores (RELEASE fence alone only orders
        // prior ops, not subsequent stores).
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }

    void endWrite_() {
        const uint32_t s = __atomic_load_n(&seqlock_, __ATOMIC_RELAXED);
        __atomic_store_n(&seqlock_, s + 1u, __ATOMIC_RELEASE);
    }

    Ubwc5SidecarEntry entries_[kCapacity]{};
    uint64_t          slotKey_[kCapacity]{};
    alignas(8) uint64_t rawSlots_[kCapacity][kEntryWords]{};
    uint64_t          seq_     = 0ULL;
    uint32_t          seqlock_ = 0u;
};

} // namespace a830::scanout
