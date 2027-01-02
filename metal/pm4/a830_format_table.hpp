// SPDX-License-Identifier: MIT
//
// a830_format_table.hpp -- Compile-time data-driven Adreno 830v2 (Gen8) pixel
// format capability table and pure texture backing/layout planner.
//
// Zero IOKit / ObjC dependencies so the entire table and planner compile and
// unit-test directly on Linux host under ASan/UBSan -Werror.
#pragma once

#include "../../abi/a830_ring_abi.h"
#include "a830_pm4/resource_contract.h"

#include <cstdint>

namespace a830::pm4 {

// =========================================================================
// 1. Format Capability Bitmask (Adreno 830v2 / SM8750 DPU 12.0)
// =========================================================================
enum A830FormatCaps : uint32_t {
    A830_FMT_CAP_NONE           = 0u,
    A830_FMT_CAP_SAMPLE         = (1u << 0), // TPL1 texture sampling
    A830_FMT_CAP_RENDER         = (1u << 1), // RB color or depth/stencil render target
    A830_FMT_CAP_TILED63        = (1u << 2), // TILE6_3 private macrotile layout
    A830_FMT_CAP_UBWC5          = (1u << 3), // Private UBWC 5.0 compression
    A830_FMT_CAP_SCANOUT_UBWC5  = (1u << 4), // SM8750 DPU 12.0 UBWC 5.0 direct scanout
    A830_FMT_CAP_A2D_ROTATE     = (1u << 5), // Hardware A2D rotated resolve
    A830_FMT_CAP_RGB2P_8        = (1u << 6), // Apple 2-plane 8-bit RGB IOSurface (540/542)
    A830_FMT_CAP_RGB2P_10       = (1u << 7), // Apple 2-plane 10-bit RGB IOSurface (543/544)
    A830_FMT_CAP_YUV_BIPLANAR   = (1u << 8), // Biplanar YCbCr IOSurface (500/501/502/505)
    A830_FMT_CAP_DEPTH_STENCIL  = (1u << 9), // Depth/stencil format
    A830_FMT_CAP_COMPRESSED     = (1u << 10),// Block-compressed (BC / ETC2 / EAC / ASTC)
    A830_FMT_CAP_BUFFER_LINEAR  = (1u << 11),// Valid for linear MTLBuffer-backed textures
};

struct A830FormatDesc {
    uint32_t mtlFormat;
    uint16_t nmFormat;
    uint8_t  bpp;            // Bytes per pixel (or bytes per compressed block)
    uint8_t  blockW;         // 1 for uncompressed, 4..12 for compressed
    uint8_t  blockH;         // 1 for uncompressed, 4..12 for compressed
    uint16_t linearRowAlign; // TPL1/RB linear pitch alignment (64 B on A830)
    uint16_t iboRowAlign;    // IBO ShaderWrite pitch alignment (max(64, 16 * bpp))
    uint32_t caps;
    bool     known;          // True if explicitly described in table
};

namespace detail {

constexpr uint16_t kA830LinearAlign = 64u;

constexpr uint16_t iboAlignForBpp(uint8_t bpp, bool compressed) {
    if (compressed) return kA830LinearAlign;
    const uint16_t v = static_cast<uint16_t>(bpp) * 16u;
    return (v > kA830LinearAlign) ? v : kA830LinearAlign;
}

constexpr A830FormatDesc makeUncomp(uint32_t mtlFmt, uint16_t nmFmt, uint8_t bpp, uint32_t caps) {
    return A830FormatDesc{
        mtlFmt, nmFmt, bpp, 1u, 1u,
        kA830LinearAlign, iboAlignForBpp(bpp, false),
        caps, true
    };
}

constexpr A830FormatDesc makeComp(uint32_t mtlFmt, uint16_t nmFmt, uint8_t bpp, uint8_t bw, uint8_t bh) {
    return A830FormatDesc{
        mtlFmt, nmFmt, bpp, bw, bh,
        kA830LinearAlign, kA830LinearAlign,
        A830_FMT_CAP_SAMPLE | A830_FMT_CAP_COMPRESSED | A830_FMT_CAP_BUFFER_LINEAR,
        true
    };
}

inline constexpr uint32_t kCapColorRt =
    A830_FMT_CAP_SAMPLE | A830_FMT_CAP_RENDER | A830_FMT_CAP_TILED63 |
    A830_FMT_CAP_UBWC5 | A830_FMT_CAP_A2D_ROTATE | A830_FMT_CAP_BUFFER_LINEAR;

inline constexpr uint32_t kCapColorScanout =
    kCapColorRt | A830_FMT_CAP_SCANOUT_UBWC5;

inline constexpr uint32_t kCapColorNoUbwc =
    A830_FMT_CAP_SAMPLE | A830_FMT_CAP_RENDER | A830_FMT_CAP_TILED63 |
    A830_FMT_CAP_A2D_ROTATE | A830_FMT_CAP_BUFFER_LINEAR;

inline constexpr uint32_t kCapColorSampleOnly =
    A830_FMT_CAP_SAMPLE | A830_FMT_CAP_BUFFER_LINEAR;

inline constexpr uint32_t kCapDepthOnly =
    A830_FMT_CAP_SAMPLE | A830_FMT_CAP_RENDER | A830_FMT_CAP_TILED63 |
    A830_FMT_CAP_UBWC5 | A830_FMT_CAP_DEPTH_STENCIL;

inline constexpr uint32_t kCapDepthStencilNoTile =
    A830_FMT_CAP_SAMPLE | A830_FMT_CAP_RENDER | A830_FMT_CAP_DEPTH_STENCIL;

inline constexpr uint32_t kCapDepthStencilTile =
    A830_FMT_CAP_SAMPLE | A830_FMT_CAP_RENDER | A830_FMT_CAP_TILED63 | A830_FMT_CAP_DEPTH_STENCIL;

} // namespace detail

// Compile-time lookup table for Apple Metal MTLPixelFormat -> Adreno 830v2 capabilities.
constexpr A830FormatDesc lookupA830Format(uint32_t mtlFmt) {
    using namespace detail;
    switch (mtlFmt) {
    case 0:   return A830FormatDesc{ 0u, A830_CB_FMT_NONE, 4u, 1u, 1u, kA830LinearAlign, kA830LinearAlign, A830_FMT_CAP_NONE, false };

    // 8-bit single channel
    case 1:   return makeUncomp(1u,  A830_CB_FMT_A8_UNORM,      1u, kCapColorRt);
    case 10:  return makeUncomp(10u, A830_CB_FMT_R8_UNORM,      1u, kCapColorRt);
    case 11:  return makeUncomp(11u, A830_CB_FMT_R8_UNORM_SRGB, 1u, kCapColorRt);
    case 12:  return makeUncomp(12u, A830_CB_FMT_R8_SNORM,      1u, kCapColorRt);
    case 13:  return makeUncomp(13u, A830_CB_FMT_R8_UINT,       1u, kCapColorRt);
    case 14:  return makeUncomp(14u, A830_CB_FMT_R8_SINT,       1u, kCapColorRt);

    // 16-bit
    case 20:  return makeUncomp(20u, A830_CB_FMT_R16_UNORM,     2u, kCapColorRt);
    case 22:  return makeUncomp(22u, A830_CB_FMT_R16_SNORM,     2u, kCapColorRt);
    case 23:  return makeUncomp(23u, A830_CB_FMT_R16_UINT,      2u, kCapColorRt);
    case 24:  return makeUncomp(24u, A830_CB_FMT_R16_SINT,      2u, kCapColorRt);
    case 25:  return makeUncomp(25u, A830_CB_FMT_R16_FLOAT,     2u, kCapColorRt);
    case 30:  return makeUncomp(30u, A830_CB_FMT_RG8_UNORM,     2u, kCapColorRt);
    case 31:  return makeUncomp(31u, A830_CB_FMT_RG8_UNORM_SRGB,2u, kCapColorRt);
    case 32:  return makeUncomp(32u, A830_CB_FMT_RG8_SNORM,     2u, kCapColorRt);
    case 33:  return makeUncomp(33u, A830_CB_FMT_RG8_UINT,      2u, kCapColorRt);
    case 34:  return makeUncomp(34u, A830_CB_FMT_RG8_SINT,      2u, kCapColorRt);
    case 40:  return makeUncomp(40u, A830_CB_FMT_B5G6R5_UNORM,  2u, kCapColorRt);
    case 41:  return makeUncomp(41u, A830_CB_FMT_A1BGR5_UNORM,  2u, kCapColorRt);
    case 42:  return makeUncomp(42u, A830_CB_FMT_ABGR4_UNORM,   2u, kCapColorRt);
    case 43:  return makeUncomp(43u, A830_CB_FMT_BGR5A1_UNORM,  2u, kCapColorRt);

    // 32-bit
    case 53:  return makeUncomp(53u, A830_CB_FMT_R32_UINT,      4u, kCapColorRt);
    case 54:  return makeUncomp(54u, A830_CB_FMT_R32_SINT,      4u, kCapColorRt);
    case 55:  return makeUncomp(55u, A830_CB_FMT_R32_FLOAT,     4u, kCapColorRt);
    case 60:  return makeUncomp(60u, A830_CB_FMT_RG16_UNORM,    4u, kCapColorRt);
    case 62:  return makeUncomp(62u, A830_CB_FMT_RG16_SNORM,    4u, kCapColorRt);
    case 63:  return makeUncomp(63u, A830_CB_FMT_RG16_UINT,     4u, kCapColorRt);
    case 64:  return makeUncomp(64u, A830_CB_FMT_RG16_SINT,     4u, kCapColorRt);
    case 65:  return makeUncomp(65u, A830_CB_FMT_RG16_FLOAT,    4u, kCapColorRt);
    case 70:  return makeUncomp(70u, A830_CB_FMT_RGBA8_UNORM,   4u, kCapColorRt);
    case 71:  return makeUncomp(71u, A830_CB_FMT_RGBA8_UNORM_SRGB, 4u, kCapColorRt);
    case 72:  return makeUncomp(72u, A830_CB_FMT_RGBA8_SNORM,   4u, kCapColorRt);
    case 73:  return makeUncomp(73u, A830_CB_FMT_RGBA8_UINT,    4u, kCapColorRt);
    case 74:  return makeUncomp(74u, A830_CB_FMT_RGBA8_SINT,    4u, kCapColorRt);
    case 80:  return makeUncomp(80u, A830_CB_FMT_BGRA8_UNORM,      4u, kCapColorScanout);
    case 81:  return makeUncomp(81u, A830_CB_FMT_BGRA8_UNORM_SRGB, 4u, kCapColorScanout);
    case 90:  return makeUncomp(90u, A830_CB_FMT_RGB10A2_UNORM, 4u, kCapColorRt);
    case 91:  return makeUncomp(91u, A830_CB_FMT_RGB10A2_UINT,  4u, kCapColorRt);
    case 92:  return makeUncomp(92u, A830_CB_FMT_RG11B10_FLOAT, 4u, kCapColorRt);
    case 93:  return makeUncomp(93u, A830_CB_FMT_RGB9E5_FLOAT,  4u, kCapColorSampleOnly);
    case 94:  return makeUncomp(94u, A830_CB_FMT_BGR10A2_UNORM, 4u, kCapColorRt);

    // 64-bit
    case 103: return makeUncomp(103u, A830_CB_FMT_RG32_UINT,    8u, kCapColorRt);
    case 104: return makeUncomp(104u, A830_CB_FMT_RG32_SINT,    8u, kCapColorRt);
    case 105: return makeUncomp(105u, A830_CB_FMT_RG32_FLOAT,   8u, kCapColorRt);
    case 110: return makeUncomp(110u, A830_CB_FMT_RGBA16_UNORM, 8u, kCapColorRt);
    case 112: return makeUncomp(112u, A830_CB_FMT_RGBA16_SNORM, 8u, kCapColorRt);
    case 113: return makeUncomp(113u, A830_CB_FMT_RGBA16_UINT,  8u, kCapColorRt);
    case 114: return makeUncomp(114u, A830_CB_FMT_RGBA16_SINT,  8u, kCapColorRt);
    case 115: return makeUncomp(115u, A830_CB_FMT_RGBA16_FLOAT, 8u, kCapColorRt);

    // 128-bit
    case 123: return makeUncomp(123u, A830_CB_FMT_RGBA32_UINT,  16u, kCapColorRt);
    case 124: return makeUncomp(124u, A830_CB_FMT_RGBA32_SINT,  16u, kCapColorRt);
    case 125: return makeUncomp(125u, A830_CB_FMT_RGBA32_FLOAT, 16u, kCapColorRt);

    // BC1..BC7
    case 130: return makeComp(130u, A830_CB_FMT_BC1_RGBA,        8u,  4u, 4u);
    case 131: return makeComp(131u, A830_CB_FMT_BC1_RGBA_SRGB,   8u,  4u, 4u);
    case 132: return makeComp(132u, A830_CB_FMT_BC2_RGBA,        16u, 4u, 4u);
    case 133: return makeComp(133u, A830_CB_FMT_BC2_RGBA_SRGB,   16u, 4u, 4u);
    case 134: return makeComp(134u, A830_CB_FMT_BC3_RGBA,        16u, 4u, 4u);
    case 135: return makeComp(135u, A830_CB_FMT_BC3_RGBA_SRGB,   16u, 4u, 4u);
    case 140: return makeComp(140u, A830_CB_FMT_BC4_R_UNORM,     8u,  4u, 4u);
    case 141: return makeComp(141u, A830_CB_FMT_BC4_R_SNORM,     8u,  4u, 4u);
    case 142: return makeComp(142u, A830_CB_FMT_BC5_RG_UNORM,    16u, 4u, 4u);
    case 143: return makeComp(143u, A830_CB_FMT_BC5_RG_SNORM,    16u, 4u, 4u);
    case 150: return makeComp(150u, A830_CB_FMT_BC6H_RGB_FLOAT,  16u, 4u, 4u);
    case 151: return makeComp(151u, A830_CB_FMT_BC6H_RGB_UFLOAT, 16u, 4u, 4u);
    case 152: return makeComp(152u, A830_CB_FMT_BC7_RGBA_UNORM,  16u, 4u, 4u);
    case 153: return makeComp(153u, A830_CB_FMT_BC7_RGBA_UNORM_SRGB, 16u, 4u, 4u);

    // EAC / ETC2
    case 170: return makeComp(170u, A830_CB_FMT_EAC_R11_UNORM,   8u,  4u, 4u);
    case 172: return makeComp(172u, A830_CB_FMT_EAC_R11_SNORM,   8u,  4u, 4u);
    case 174: return makeComp(174u, A830_CB_FMT_EAC_RG11_UNORM,  16u, 4u, 4u);
    case 176: return makeComp(176u, A830_CB_FMT_EAC_RG11_SNORM,  16u, 4u, 4u);
    case 178: return makeComp(178u, A830_CB_FMT_EAC_RGBA8,       16u, 4u, 4u);
    case 179: return makeComp(179u, A830_CB_FMT_EAC_RGBA8_SRGB,  16u, 4u, 4u);
    case 180: return makeComp(180u, A830_CB_FMT_ETC2_RGB8,       8u,  4u, 4u);
    case 181: return makeComp(181u, A830_CB_FMT_ETC2_RGB8_SRGB,  8u,  4u, 4u);
    case 182: return makeComp(182u, A830_CB_FMT_ETC2_RGB8A1,     8u,  4u, 4u);
    case 183: return makeComp(183u, A830_CB_FMT_ETC2_RGB8A1_SRGB,8u,  4u, 4u);

    // ASTC sRGB
    case 186: return makeComp(186u, A830_CB_FMT_ASTC_4X4_SRGB,   16u, 4u,  4u);
    case 187: return makeComp(187u, A830_CB_FMT_ASTC_5X4_SRGB,   16u, 5u,  4u);
    case 188: return makeComp(188u, A830_CB_FMT_ASTC_5X5_SRGB,   16u, 5u,  5u);
    case 189: return makeComp(189u, A830_CB_FMT_ASTC_6X5_SRGB,   16u, 6u,  5u);
    case 190: return makeComp(190u, A830_CB_FMT_ASTC_6X6_SRGB,   16u, 6u,  6u);
    case 192: return makeComp(192u, A830_CB_FMT_ASTC_8X5_SRGB,   16u, 8u,  5u);
    case 193: return makeComp(193u, A830_CB_FMT_ASTC_8X6_SRGB,   16u, 8u,  6u);
    case 194: return makeComp(194u, A830_CB_FMT_ASTC_8X8_SRGB,   16u, 8u,  8u);
    case 195: return makeComp(195u, A830_CB_FMT_ASTC_10X5_SRGB,  16u, 10u, 5u);
    case 196: return makeComp(196u, A830_CB_FMT_ASTC_10X6_SRGB,  16u, 10u, 6u);
    case 197: return makeComp(197u, A830_CB_FMT_ASTC_10X8_SRGB,  16u, 10u, 8u);
    case 198: return makeComp(198u, A830_CB_FMT_ASTC_10X10_SRGB, 16u, 10u, 10u);
    case 199: return makeComp(199u, A830_CB_FMT_ASTC_12X10_SRGB, 16u, 12u, 10u);
    case 200: return makeComp(200u, A830_CB_FMT_ASTC_12X12_SRGB, 16u, 12u, 12u);

    // ASTC LDR
    case 204: return makeComp(204u, A830_CB_FMT_ASTC_4X4_LDR,    16u, 4u,  4u);
    case 205: return makeComp(205u, A830_CB_FMT_ASTC_5X4_LDR,    16u, 5u,  4u);
    case 206: return makeComp(206u, A830_CB_FMT_ASTC_5X5_LDR,    16u, 5u,  5u);
    case 207: return makeComp(207u, A830_CB_FMT_ASTC_6X5_LDR,    16u, 6u,  5u);
    case 208: return makeComp(208u, A830_CB_FMT_ASTC_6X6_LDR,    16u, 6u,  6u);
    case 210: return makeComp(210u, A830_CB_FMT_ASTC_8X5_LDR,    16u, 8u,  5u);
    case 211: return makeComp(211u, A830_CB_FMT_ASTC_8X6_LDR,    16u, 8u,  6u);
    case 212: return makeComp(212u, A830_CB_FMT_ASTC_8X8_LDR,    16u, 8u,  8u);
    case 213: return makeComp(213u, A830_CB_FMT_ASTC_10X5_LDR,   16u, 10u, 5u);
    case 214: return makeComp(214u, A830_CB_FMT_ASTC_10X6_LDR,   16u, 10u, 6u);
    case 215: return makeComp(215u, A830_CB_FMT_ASTC_10X8_LDR,   16u, 10u, 8u);
    case 216: return makeComp(216u, A830_CB_FMT_ASTC_10X10_LDR,  16u, 10u, 10u);
    case 217: return makeComp(217u, A830_CB_FMT_ASTC_12X10_LDR,  16u, 12u, 10u);
    case 218: return makeComp(218u, A830_CB_FMT_ASTC_12X12_LDR,  16u, 12u, 12u);

    // ASTC HDR
    case 222: return makeComp(222u, A830_CB_FMT_ASTC_4X4_HDR,    16u, 4u,  4u);
    case 223: return makeComp(223u, A830_CB_FMT_ASTC_5X4_HDR,    16u, 5u,  4u);
    case 224: return makeComp(224u, A830_CB_FMT_ASTC_5X5_HDR,    16u, 5u,  5u);
    case 225: return makeComp(225u, A830_CB_FMT_ASTC_6X5_HDR,    16u, 6u,  5u);
    case 226: return makeComp(226u, A830_CB_FMT_ASTC_6X6_HDR,    16u, 6u,  6u);
    case 228: return makeComp(228u, A830_CB_FMT_ASTC_8X5_HDR,    16u, 8u,  5u);
    case 229: return makeComp(229u, A830_CB_FMT_ASTC_8X6_HDR,    16u, 8u,  6u);
    case 230: return makeComp(230u, A830_CB_FMT_ASTC_8X8_HDR,    16u, 8u,  8u);
    case 231: return makeComp(231u, A830_CB_FMT_ASTC_10X5_HDR,   16u, 10u, 5u);
    case 232: return makeComp(232u, A830_CB_FMT_ASTC_10X6_HDR,   16u, 10u, 6u);
    case 233: return makeComp(233u, A830_CB_FMT_ASTC_10X8_HDR,   16u, 10u, 8u);
    case 234: return makeComp(234u, A830_CB_FMT_ASTC_10X10_HDR,  16u, 10u, 10u);
    case 235: return makeComp(235u, A830_CB_FMT_ASTC_12X10_HDR,  16u, 12u, 10u);
    case 236: return makeComp(236u, A830_CB_FMT_ASTC_12X12_HDR,  16u, 12u, 12u);

    // Packed 422
    case 240: return makeUncomp(240u, A830_CB_FMT_GBGR422, 4u, kCapColorSampleOnly);
    case 241: return makeUncomp(241u, A830_CB_FMT_BGRG422, 4u, kCapColorSampleOnly);

    // Depth / Stencil
    case 250: return makeUncomp(250u, A830_CB_FMT_DEPTH16_UNORM,           2u, kCapDepthOnly);
    case 252: return makeUncomp(252u, A830_CB_FMT_DEPTH32_FLOAT,           4u, kCapDepthOnly);
    case 253: return makeUncomp(253u, A830_CB_FMT_STENCIL8,                1u, kCapDepthOnly);
    case 255: return makeUncomp(255u, A830_CB_FMT_DEPTH32_FLOAT_STENCIL8,  4u, kCapDepthStencilNoTile);
    case 260: return makeUncomp(260u, A830_CB_FMT_DEPTH32_FLOAT_STENCIL8,  8u, kCapDepthStencilTile);
    case 261: return makeUncomp(261u, A830_CB_FMT_STENCIL8,                8u, kCapDepthStencilNoTile);
    case 262: return makeUncomp(262u, A830_CB_FMT_STENCIL8,                4u, kCapDepthStencilNoTile);

    // Apple biplanar YCbCr
    case 500: return makeUncomp(500u, A830_CB_FMT_YCBCR_420V, 4u, A830_FMT_CAP_SAMPLE | A830_FMT_CAP_YUV_BIPLANAR);
    case 501: return makeUncomp(501u, A830_CB_FMT_YCBCR_420F, 4u, A830_FMT_CAP_SAMPLE | A830_FMT_CAP_YUV_BIPLANAR);
    case 502: return makeUncomp(502u, A830_CB_FMT_YCBCR_P010, 4u, A830_FMT_CAP_SAMPLE | A830_FMT_CAP_YUV_BIPLANAR);
    case 505: return makeUncomp(505u, A830_CB_FMT_YCBCR_P010, 4u, A830_FMT_CAP_SAMPLE | A830_FMT_CAP_YUV_BIPLANAR);

    // Apple private 2-plane RGB+A IOSurface formats
    case 540: return makeUncomp(540u, A830_CB_FMT_BGRA8_UNORM,  4u, A830_FMT_CAP_SAMPLE | A830_FMT_CAP_RENDER | A830_FMT_CAP_RGB2P_8);
    case 542: return makeUncomp(542u, A830_CB_FMT_BGRA8_UNORM,  4u, A830_FMT_CAP_SAMPLE | A830_FMT_CAP_RENDER | A830_FMT_CAP_RGB2P_8);
    case 543: return makeUncomp(543u, A830_CB_FMT_RGBA16_UNORM, 8u, A830_FMT_CAP_SAMPLE | A830_FMT_CAP_RENDER | A830_FMT_CAP_RGB2P_10);
    case 544: return makeUncomp(544u, A830_CB_FMT_RGBA16_UNORM, 8u, A830_FMT_CAP_SAMPLE | A830_FMT_CAP_RENDER | A830_FMT_CAP_RGB2P_10);

    // Apple extended-range (XR) & private linear buffer-backed formats
    case 550: return makeUncomp(550u, A830_CB_FMT_BGRA8_UNORM,  4u, kCapColorNoUbwc);
    case 551: return makeUncomp(551u, A830_CB_FMT_BGRA8_UNORM,  4u, kCapColorNoUbwc);
    case 552: return makeUncomp(552u, A830_CB_FMT_RGBA16_FLOAT, 8u, kCapColorRt);
    case 553: return makeUncomp(553u, A830_CB_FMT_RGBA16_FLOAT, 8u, kCapColorRt);
    case 554: return makeUncomp(554u, A830_CB_FMT_BGR10A2_UNORM,4u, kCapColorRt);
    case 555: return makeUncomp(555u, A830_CB_FMT_BGR10A2_UNORM,4u, kCapColorRt);
    case 576: return makeUncomp(576u, A830_CB_FMT_RG8_UNORM,    2u, kCapColorNoUbwc);
    case 578: return makeUncomp(578u, A830_CB_FMT_BGRA8_UNORM,  4u, kCapColorNoUbwc);

    default:
        return A830FormatDesc{
            mtlFmt, A830_CB_FMT_BGRA8_UNORM, 4u, 1u, 1u,
            kA830LinearAlign, kA830LinearAlign,
            A830_FMT_CAP_SAMPLE | A830_FMT_CAP_RENDER,
            false
        };
    }
}

struct A830YuvFourccDesc {
    uint16_t nmFormat;
    uint8_t  plane0Bpp;
    uint8_t  plane1Bpp;
    bool     is10Bit;
    bool     fullRange;
};

constexpr A830YuvFourccDesc a830LookupYuvFourcc(uint32_t fourcc) {
    switch (fourcc) {
    case 0x34323066u: return { A830_CB_FMT_YCBCR_420F, 1u, 2u, false, true  }; /* '420f' */
    case 0x34323076u: return { A830_CB_FMT_YCBCR_420V, 1u, 2u, false, false }; /* '420v' */
    case 0x78343230u: return { A830_CB_FMT_YCBCR_P010, 2u, 4u, true,  false }; /* 'x420' */
    case 0x78663230u: return { A830_CB_FMT_YCBCR_P010, 2u, 4u, true,  true  }; /* 'xf20' */
    case 0x70303130u: return { A830_CB_FMT_YCBCR_P010, 2u, 4u, true,  false }; /* 'p010' */
    default:          return { A830_CB_FMT_NONE,       0u, 0u, false, false };
    }
}

constexpr uint16_t a830ResolveYuvFourccNmFormat(uint32_t fourcc) {
    return a830LookupYuvFourcc(fourcc).nmFormat;
}

// Compute YCbCr -> RGB push-constant coefficients (c3, c4) for the Adreno 830 GPU
// compute converter. Matches ITU-R BT.601 (code 0/5/6), BT.709 (1), BT.2020 (9/10)
// and Apple Metal's IOSurface YCbCr semantics (annibalemetal_yuv.inc).
constexpr void a830ComputeYuvColorMatrix(uint32_t ituMatrixCode,
                                         bool fullRange,
                                         bool is10Bit,
                                         float outC3[4],
                                         float outC4[4]) {
    // Base full-range Kr, Kb weights by ITU-R matrix code point:
    //   1       = BT.709  (Kr=0.2126, Kb=0.0722)
    //   9, 10   = BT.2020 (Kr=0.2627, Kb=0.0593)
    //   default = BT.601  (0, 5, 6: Kr=0.2990, Kb=0.1140)
    float rCr = 1.40200000f;
    float gCb = -0.34413629f;
    float gCr = -0.71413629f;
    float bCb = 1.77200000f;
    if (ituMatrixCode == 1u) {
        rCr = 1.57480000f;
        gCb = -0.18732427f;
        gCr = -0.46812427f;
        bCb = 1.85560000f;
    } else if (ituMatrixCode == 9u || ituMatrixCode == 10u) {
        rCr = 1.47460000f;
        gCb = -0.16455313f;
        gCr = -0.57135313f;
        bCb = 1.88140000f;
    }

    float yScale = 1.0f;
    float yBias  = 0.0f;
    float cBias  = 128.0f / 255.0f;
    float cScale = 1.0f;
    if (!is10Bit) {
        cBias = 128.0f / 255.0f;
        if (!fullRange) {
            yScale = 255.0f / 219.0f;
            yBias  = 16.0f / 255.0f;
            cScale = 255.0f / 224.0f;
        }
    } else {
        // Apple P010 ('x420'/'xf20'/'p010'): 10-bit values in MSBs [15:6] of uint16.
        cBias = 32768.0f / 65535.0f;
        if (!fullRange) {
            yScale = 65535.0f / 56064.0f; // (940 - 64) << 6 = 56064
            yBias  = 4096.0f / 65535.0f;  // 64 << 6 = 4096
            cScale = 65535.0f / 57344.0f; // (960 - 64) << 6 = 57344
        } else {
            yScale = 65535.0f / 65472.0f; // 1023 << 6 = 65472
            cScale = 65535.0f / 65472.0f;
        }
    }

    outC3[0] = yScale;
    outC3[1] = yBias;
    outC3[2] = cBias;
    outC3[3] = cBias;
    outC4[0] = rCr * cScale;
    outC4[1] = gCb * cScale;
    outC4[2] = gCr * cScale;
    outC4[3] = bCb * cScale;
}

// =========================================================================
// 2. Pure Data-Driven Texture Backing & Hardware Layout Planner
//    Outputs directly in Adreno 830's two orthogonal hardware fields
//    (`tileMode`: A830_TILE_LINEAR / A830_TILE_6_3, `ubwc`: bool).
// =========================================================================
enum class A830PlannedAdapter : uint8_t {
    None            = 0u,
    CpuLinearStride = 1u, // Generic 1-plane TPL1 64B row/offset alignment adapter
    CpuRgb2p        = 2u, // Apple 2-plane RGB+A (540/542/543/544, no color matrix)
    GpuRotate       = 3u, // Hardware A2D rotated resolve
    GpuYuvToRgb     = 4u, // Hardware GPU compute YCbCr (420v/420f/x420/xf20/p010) -> RGB
};

// Metal enum numeric values (so this header stays free of ObjC / Metal SDK headers)
inline constexpr uint32_t kMtlStorageModeShared     = 0u;
inline constexpr uint32_t kMtlStorageModePrivate    = 2u;
inline constexpr uint32_t kMtlStorageModeMemoryless = 3u;

inline constexpr uint32_t kMtlTexType2D             = 2u;
inline constexpr uint32_t kMtlTexType2DMultisample  = 4u;

inline constexpr uint32_t kMtlUsageShaderRead       = (1u << 0);
inline constexpr uint32_t kMtlUsageShaderWrite      = (1u << 1);
inline constexpr uint32_t kMtlUsageRenderTarget     = (1u << 2);

inline constexpr uint32_t kMtlFmtBgra8Unorm         = 80u;

struct A830TexturePlanInput {
    uint32_t mtlFormat                 = 0u;
    uint32_t width                     = 0u;
    uint32_t height                    = 0u;
    uint32_t mipLevels                 = 1u;
    uint32_t sampleCount               = 1u;
    uint32_t arrayLength               = 1u;
    uint32_t textureType               = kMtlTexType2D;
    uint32_t storageMode               = kMtlStorageModeShared;
    uint32_t usage                     = 0u;
    uint32_t rotation                  = 0u; // 0=0, 1=90CW, 2=180, 3=270CW
    bool     allowGpuOptimizedContents = true;
    bool     framebufferOnly           = false;

    // IOSurface fields (ignored when hasIOSurface == false)
    bool     hasIOSurface              = false;
    uint32_t physWidth                 = 0u; // Physical IOSurface width (0 => equals width)
    uint32_t physHeight                = 0u; // Physical IOSurface height (0 => equals height)
    uint32_t plane                     = 0u;
    uint32_t planeCount                = 0u;
    uint32_t fourcc                    = 0u;
    uint32_t surfaceBytesPerRow        = 0u;
    uint32_t plane1BytesPerRow         = 0u;
    uint64_t planeOffset               = 0ULL;
    uint64_t plane1Offset              = 0ULL;
    uint32_t kernelLayoutModifier      = A830_MOD_LINEAR;

    // Hardware/runtime capability gates (NO process names or context-role heuristics!)
    bool     deviceUbwc5Capable        = false;
    bool     kernelSurfaceUbwc5Capable = false; // Issued objectively by MiniIOSurface (A830_MOD_CAP_UBWC5)
    bool     forceUbwc5Env             = false;
    bool     disableTiled63Env         = false;
    bool     disableUbwc5Env           = false;
    bool     disableIOSurfaceUbwc5Env  = false;
};

struct A830TexturePlanResult {
    uint16_t           effectiveNmFormat    = A830_CB_FMT_NONE;
    uint32_t           tileMode             = A830_TILE_LINEAR; // enum a830_tile_mode
    bool               ubwc                 = false;
    bool               memoryless           = false;
    A830PlannedAdapter adapter              = A830PlannedAdapter::None;
    uint32_t           reqRowAlign          = 64u;
    uint32_t           plannedBpr           = 0u;
    uint32_t           plannedPlane1Bpr     = 0u;
    uint64_t           plannedPlane1Offset  = 0ULL;
    uint8_t            outBpp               = 4u;
    bool               requireLinearImport  = false; // Pass A830_IMPORT_REQUIRE_LINEAR to kernel IMPORT_IOSURFACE
    bool               ubwcEligible         = false; // IOSurface can zero-copy write UBWC5 on full Clear/overwrite
    bool               isCombinedYuv        = false;
};

constexpr A830TexturePlanResult a830PlanTextureBacking(const A830TexturePlanInput &in) {
    const A830FormatDesc fmt = lookupA830Format(in.mtlFormat);
    A830TexturePlanResult res{};
    res.effectiveNmFormat = fmt.nmFormat;
    res.outBpp            = fmt.bpp;
    res.reqRowAlign       = fmt.linearRowAlign;

    const bool needsIboAlign = (in.usage == 0u) || ((in.usage & kMtlUsageShaderWrite) != 0u);
    if (needsIboAlign && fmt.iboRowAlign > res.reqRowAlign) {
        res.reqRowAlign = fmt.iboRowAlign;
    }

    const uint32_t rowBlocks = (in.width + fmt.blockW - 1u) / fmt.blockW;
    const uint32_t defaultPrivateBpr = ((rowBlocks * fmt.bpp) + 255u) & ~255u;

    // 1. Memoryless render target (GMEM-only, zero DRAM backing -> bo.iova == 0)
    if (!in.hasIOSurface && in.storageMode == kMtlStorageModeMemoryless) {
        res.memoryless = true;
        res.tileMode   = A830_TILE_LINEAR;
        res.ubwc       = false;
        res.adapter    = A830PlannedAdapter::None;
        res.plannedBpr = defaultPrivateBpr;
        return res;
    }

    // 2. IOSurface-backed texture (cross-process / display / video / camera)
    if (in.hasIOSurface) {
        // 2a. Rotated swapchain / IOSurface -> hardware A2D rotated adapter
        if (in.rotation >= 1u && in.rotation <= 3u) {
            res.requireLinearImport = true;
            res.adapter             = A830PlannedAdapter::GpuRotate;
            res.plannedBpr          = ((in.width * fmt.bpp) + 63u) & ~63u;
            return res;
        }

        // 2b. Apple 2-plane RGB+A (540/542 -> BGRA8, 543/544 -> RGBA16_UNORM)
        if (in.planeCount == 2u && in.plane == 0u &&
            (fmt.caps & (A830_FMT_CAP_RGB2P_8 | A830_FMT_CAP_RGB2P_10)) != 0u) {
            const bool is10Bit = (fmt.caps & A830_FMT_CAP_RGB2P_10) != 0u;
            const uint32_t align = is10Bit ? 128u : 64u;
            res.effectiveNmFormat   = is10Bit ? A830_CB_FMT_RGBA16_UNORM : A830_CB_FMT_BGRA8_UNORM;
            res.outBpp              = is10Bit ? 8u : 4u;
            res.requireLinearImport = true;
            res.adapter             = A830PlannedAdapter::CpuRgb2p;
            res.reqRowAlign         = align;
            res.plannedBpr          = ((in.width * res.outBpp) + align - 1u) & ~(align - 1u);
            return res;
        }

        // 2c. Combined biplanar YCbCr (NV12/P010 plane 0 carrying Y+UV).
        const A830YuvFourccDesc yuv = a830LookupYuvFourcc(in.fourcc);
        const bool isYuvCandidate =
            (in.planeCount == 2u && in.plane == 0u && yuv.nmFormat != A830_CB_FMT_NONE &&
             (((fmt.caps & A830_FMT_CAP_YUV_BIPLANAR) != 0u) || in.mtlFormat == kMtlFmtBgra8Unorm));
        if (isYuvCandidate) {
            const uint32_t align  = yuv.is10Bit ? 128u : detail::kA830LinearAlign;
            const uint8_t  outBpp = yuv.is10Bit ? 8u : 4u;
            res.effectiveNmFormat   = yuv.is10Bit ? A830_CB_FMT_RGBA16_UNORM : A830_CB_FMT_BGRA8_UNORM;
            res.outBpp              = outBpp;
            res.isCombinedYuv       = true;
            res.requireLinearImport = true;
            res.adapter             = A830PlannedAdapter::GpuYuvToRgb;
            res.reqRowAlign         = align;
            res.plannedBpr          = ((in.width * outBpp) + (align - 1u)) & ~(align - 1u);
            res.plannedPlane1Bpr    = 0u;
            res.plannedPlane1Offset = 0ULL;
            return res;
        }

        const bool dimsMatchPhys = (in.physWidth == 0u || in.width == in.physWidth) &&
                                   (in.physHeight == 0u || in.height == in.physHeight);
        const bool singlePlane2d = (in.plane == 0u && in.planeCount <= 1u &&
                                    in.planeOffset == 0ULL &&
                                    in.textureType == kMtlTexType2D &&
                                    in.sampleCount == 1u &&
                                    in.mipLevels == 1u &&
                                    in.arrayLength == 1u &&
                                    dimsMatchPhys);
        const bool ubwc5Enabled  = !in.disableIOSurfaceUbwc5Env && !in.disableUbwc5Env &&
                                   !in.disableTiled63Env && in.deviceUbwc5Capable;
        const bool fmtUbwc5      = (fmt.caps & A830_FMT_CAP_SCANOUT_UBWC5) != 0u;
        // Metal usage==0 (MTLTextureUsageUnknown) permits ShaderWrite/incompatible views later -> LINEAR!
        const bool allowUbwcUsage = (in.usage != 0u) && ((in.usage & kMtlUsageShaderWrite) == 0u);
        const bool canUseUbwc5    = singlePlane2d && ubwc5Enabled && fmtUbwc5 && allowUbwcUsage;

        const bool kernelIsUbwc5  = a830_mod_is_ubwc5(in.kernelLayoutModifier);
        const bool surfaceCapUbwc5 =
            in.kernelSurfaceUbwc5Capable || a830_mod_cap_ubwc5(in.kernelLayoutModifier);

        if (!canUseUbwc5) {
            res.requireLinearImport = true;
        }

        // 2d. Kernel authoritative UBWC 5.0 modifier (cross-process GPU consumer/producer):
        //     adopt directly when caller usage/geometry is UBWC5-compatible.
        if (canUseUbwc5 && kernelIsUbwc5) {
            res.tileMode     = A830_TILE_6_3;
            res.ubwc         = true;
            res.ubwcEligible = surfaceCapUbwc5 || in.forceUbwc5Env;
            res.adapter      = A830PlannedAdapter::None;
            res.plannedBpr   = in.surfaceBytesPerRow;
            return res;
        }

        // 2e. Linear stride/offset alignment check (hardware TPL1=64B, IBO=max(64,16*bpp))
        const bool misalignedBpr = (in.surfaceBytesPerRow & (res.reqRowAlign - 1u)) != 0u;
        const bool misalignedOff = (in.planeOffset & 63ULL) != 0ULL;
        if (in.plane1Offset == 0ULL && (misalignedBpr || misalignedOff)) {
            res.requireLinearImport = true;
            res.adapter             = A830PlannedAdapter::CpuLinearStride;
            res.plannedBpr          = (in.surfaceBytesPerRow + res.reqRowAlign - 1u) & ~(res.reqRowAlign - 1u);
            return res;
        }

        // 2f. Model B transparent UBWC 5.0 eligibility:
        //     Currently LINEAR in kernel; eligible opaque render targets promote zero-copy
        //     to UBWC 5.0 on full-surface Clear/overwrite without any double-copy repack.
        const bool isRt = ((in.usage & kMtlUsageRenderTarget) != 0u);
        if (canUseUbwc5 && isRt &&
            (surfaceCapUbwc5 || in.forceUbwc5Env) &&
            (in.framebufferOnly || in.forceUbwc5Env)) {
            res.ubwcEligible = true;
        }

        res.tileMode   = A830_TILE_LINEAR;
        res.ubwc       = false;
        res.adapter    = A830PlannedAdapter::None;
        res.plannedBpr = in.surfaceBytesPerRow;
        return res;
    }

    // 3. Private / Shared non-IOSurface texture (fixed once at creation time!)
    //    Depth/Stencil render targets (D16, D32F, S8, D32F_S8): TILE6_3 even for <32px and Shared.
    const bool isDsTiled63Fmt = (in.mtlFormat == 250u || in.mtlFormat == 252u ||
                                 in.mtlFormat == 253u || in.mtlFormat == 260u);
    if (isDsTiled63Fmt &&
        (((in.usage & kMtlUsageRenderTarget) != 0u) || in.usage == 0u) &&
        !in.disableTiled63Env) {
        res.tileMode   = A830_TILE_6_3;
        res.ubwc       = false;
        res.plannedBpr = defaultPrivateBpr;
        return res;
    }

    const bool allowUbwcUsage = (in.usage != 0u) && ((in.usage & kMtlUsageShaderWrite) == 0u);
    const bool isPrivate2d = (in.storageMode == kMtlStorageModePrivate) &&
                             (in.mipLevels == 1u) &&
                             (in.width >= 32u && in.height >= 32u) &&
                             ((in.usage & kMtlUsageRenderTarget) != 0u) &&
                             allowUbwcUsage;

    if (!in.disableUbwc5Env && !in.disableTiled63Env && in.deviceUbwc5Capable &&
        isPrivate2d &&
        in.textureType == kMtlTexType2D &&
        in.sampleCount == 1u &&
        in.arrayLength == 1u &&
        in.allowGpuOptimizedContents &&
        (fmt.caps & A830_FMT_CAP_UBWC5) != 0u) {
        res.tileMode   = A830_TILE_6_3;
        res.ubwc       = true;
        res.plannedBpr = defaultPrivateBpr;
        return res;
    }

    if (!in.disableTiled63Env &&
        isPrivate2d &&
        (in.textureType == kMtlTexType2D || in.textureType == kMtlTexType2DMultisample) &&
        (fmt.caps & A830_FMT_CAP_TILED63) != 0u) {
        res.tileMode   = A830_TILE_6_3;
        res.ubwc       = false;
        res.plannedBpr = defaultPrivateBpr;
        return res;
    }

    res.tileMode   = A830_TILE_LINEAR;
    res.ubwc       = false;
    res.plannedBpr = defaultPrivateBpr;
    return res;
}

} // namespace a830::pm4
