/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 830 (Gen8, 0x44050001) Bindless Descriptor & Uncompressed Layout Packer.
 * Enforces:
 *   - A8XX_TEX_MEMOBJ DESC_BUFFER for up to 2 GiB SSBOs (DW2=NUM_ELEMENTS, DW4..15=0)
 *   - A6XX_UBO 2-dword constant descriptor (DW0..1, DW2..15=0)
 *   - A8XX shifted texture swizzle table (IDENTITY=0, ZERO=1, ONE=2, X=3..W=6)
 *   - TILE6_LINEAR scanout + uncompressed macrotiled TILE6_3 (ubwc = false)
 */

#include "a830_surface_layout.h"
#include "a830_pm4/descriptors_a830.h"
#include "a830_pm4/layout_a830.h"
#include "a830_pm4/pm4_a830_regs_ext.h"

#define NMV2_PM4_NO_ADRENO_ALIASES 1
#include "a830_pm4/nmv2_a830_regs.h"

#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>

namespace {

static inline uint32_t align_up_u32(uint32_t v, uint32_t align) {
    return (v + align - 1u) & ~(align - 1u);
}

static inline uint64_t align_up_u64(uint64_t v, uint64_t align) {
    return (v + align - 1ULL) & ~(align - 1ULL);
}

static inline uint32_t ceil_div_u32(uint32_t a, uint32_t b) {
    return (a + b - 1u) / b;
}

static inline uint32_t ctz_u32(uint32_t v) {
    return v ? static_cast<uint32_t>(__builtin_ctz(v)) : 0u;
}

static inline uint32_t log2_ceil_u32(uint32_t v) {
    if (v <= 1u) return 0u;
    return 32u - static_cast<uint32_t>(__builtin_clz(v - 1u));
}

static inline uint32_t ufixed_from_float(float val, uint32_t int_bits, uint32_t frac_bits) {
    if (!std::isfinite(val) || val <= 0.0f) return 0u;
    const float max_val = static_cast<float>((1u << int_bits) - 1u);
    const float clamped = (val > max_val) ? max_val : val;
    const float scaled = clamped * static_cast<float>(1u << frac_bits);
    const uint32_t mask = (1u << (int_bits + frac_bits)) - 1u;
    return static_cast<uint32_t>(scaled + 0.5f) & mask;
}

struct A830FmtMapping {
    uint32_t hw_fmt;
    enum nmv2_a3xx_color_swap swap;
    uint32_t cpp;
    uint8_t bw;
    uint8_t bh;
    bool srgb;
    bool is_bc;
    bool is_ycbcr_2plane;
    bool is_depth;
    bool is_r8g8;
};

static inline A830FmtMapping make_fmt(uint32_t hw_fmt,
                                      enum nmv2_a3xx_color_swap swap,
                                      uint32_t cpp,
                                      uint8_t bw,
                                      uint8_t bh,
                                      bool srgb,
                                      bool is_bc,
                                      bool is_ycbcr,
                                      bool is_depth,
                                      bool is_r8g8) {
    return A830FmtMapping{hw_fmt, swap, cpp, bw, bh, srgb, is_bc, is_ycbcr, is_depth, is_r8g8};
}

static bool map_pixel_format_a830(uint16_t fmt, uint16_t layout, A830FmtMapping *out) {
    if (!out) return false;
    *out = make_fmt(PM4_A830_FMT_NONE, NMV2_SWAP_WZYX, 0u, 1u, 1u, false, false, false, false, false);
    switch (fmt) {
        case NM_FMT_A8_UNORM:          *out = make_fmt(PM4_A830_FMT_A8_UNORM, NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R8_UNORM:          *out = make_fmt(PM4_A830_FMT_8_UNORM, NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R8_UNORM_SRGB:     *out = make_fmt(PM4_A830_FMT_8_UNORM, NMV2_SWAP_WZYX, 1u, 1u, 1u, true,  false, false, false, false); return true;
        case NM_FMT_R8_SNORM:          *out = make_fmt(PM4_A830_FMT_8_SNORM, NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R8_UINT:           *out = make_fmt(PM4_A830_FMT_8_UINT,  NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R8_SINT:           *out = make_fmt(PM4_A830_FMT_8_SINT,  NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_STENCIL8:          *out = make_fmt(PM4_A830_FMT_8_UINT,  NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, false, true,  false); return true;

        case NM_FMT_DEPTH16_UNORM:     *out = make_fmt(PM4_A830_FMT_16_UNORM, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, true,  false); return true;
        case NM_FMT_R16_UNORM:         *out = make_fmt(PM4_A830_FMT_16_UNORM, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R16_SNORM:         *out = make_fmt(PM4_A830_FMT_16_SNORM, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R16_UINT:          *out = make_fmt(PM4_A830_FMT_16_UINT,  NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R16_SINT:          *out = make_fmt(PM4_A830_FMT_16_SINT,  NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R16_FLOAT:         *out = make_fmt(PM4_A830_FMT_16_FLOAT, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, false); return true;

        case NM_FMT_RG8_UNORM:         *out = make_fmt(PM4_A830_FMT_8_8_UNORM, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, true); return true;
        case NM_FMT_RG8_UNORM_SRGB:    *out = make_fmt(PM4_A830_FMT_8_8_UNORM, NMV2_SWAP_WZYX, 2u, 1u, 1u, true,  false, false, false, true); return true;
        case NM_FMT_RG8_SNORM:         *out = make_fmt(PM4_A830_FMT_8_8_SNORM, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, true); return true;
        case NM_FMT_RG8_UINT:          *out = make_fmt(PM4_A830_FMT_8_8_UINT,  NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, true); return true;
        case NM_FMT_RG8_SINT:          *out = make_fmt(PM4_A830_FMT_8_8_SINT,  NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, false, false, true); return true;

        case NM_FMT_B5G6R5_UNORM:      *out = make_fmt(PM4_A830_FMT_5_6_5_UNORM, NMV2_SWAP_WXYZ, 2u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_A1BGR5_UNORM:
            *out = (layout == NM_LAYOUT_LINEAR)
                ? make_fmt(PM4_A830_FMT_1_5_5_5_UNORM, NMV2_SWAP_WXYZ, 2u, 1u, 1u, false, false, false, false, false)
                : make_fmt(PM4_A830_FMT_5_5_5_1_UNORM, NMV2_SWAP_XYZW, 2u, 1u, 1u, false, false, false, false, false);
            return true;
        case NM_FMT_ABGR4_UNORM:       *out = make_fmt(PM4_A830_FMT_4_4_4_4_UNORM, NMV2_SWAP_XYZW, 2u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_BGR5A1_UNORM:      *out = make_fmt(PM4_A830_FMT_5_5_5_1_UNORM, NMV2_SWAP_WXYZ, 2u, 1u, 1u, false, false, false, false, false); return true;

        case NM_FMT_R32_UINT:          *out = make_fmt(PM4_A830_FMT_32_UINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R32_SINT:          *out = make_fmt(PM4_A830_FMT_32_SINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_R32_FLOAT:         *out = make_fmt(PM4_A830_FMT_32_FLOAT, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_DEPTH32_FLOAT:     *out = make_fmt(PM4_A830_FMT_32_FLOAT, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, true,  false); return true;
        case NM_FMT_DEPTH32_FLOAT_STENCIL8:
            *out = make_fmt(PM4_A830_FMT_32_FLOAT, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, true, false); return true;

        case NM_FMT_RG16_UNORM:        *out = make_fmt(PM4_A830_FMT_16_16_UNORM, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG16_SNORM:        *out = make_fmt(PM4_A830_FMT_16_16_SNORM, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG16_UINT:         *out = make_fmt(PM4_A830_FMT_16_16_UINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG16_SINT:         *out = make_fmt(PM4_A830_FMT_16_16_SINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG16_FLOAT:        *out = make_fmt(PM4_A830_FMT_16_16_FLOAT, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;

        case NM_FMT_RGBA8_UNORM:       *out = make_fmt(PM4_A830_FMT_8_8_8_8_UNORM, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA8_UNORM_SRGB:  *out = make_fmt(PM4_A830_FMT_8_8_8_8_UNORM, NMV2_SWAP_WZYX, 4u, 1u, 1u, true,  false, false, false, false); return true;
        case NM_FMT_RGBA8_SNORM:       *out = make_fmt(PM4_A830_FMT_8_8_8_8_SNORM, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA8_UINT:        *out = make_fmt(PM4_A830_FMT_8_8_8_8_UINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA8_SINT:        *out = make_fmt(PM4_A830_FMT_8_8_8_8_SINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_BGRA8_UNORM:       *out = make_fmt(PM4_A830_FMT_8_8_8_8_UNORM, NMV2_SWAP_WXYZ, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_BGRA8_UNORM_SRGB:  *out = make_fmt(PM4_A830_FMT_8_8_8_8_UNORM, NMV2_SWAP_WXYZ, 4u, 1u, 1u, true,  false, false, false, false); return true;
        case NM_FMT_RGB10A2_UNORM:     *out = make_fmt(PM4_A830_FMT_10_10_10_2_UNORM, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGB10A2_UINT:      *out = make_fmt(PM4_A830_FMT_10_10_10_2_UINT,  NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_BGR10A2_UNORM:     *out = make_fmt(PM4_A830_FMT_10_10_10_2_UNORM, NMV2_SWAP_WXYZ, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG11B10_FLOAT:     *out = make_fmt(PM4_A830_FMT_11_11_10_FLOAT, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGB9E5_FLOAT:      *out = make_fmt(PM4_A830_FMT_9_9_9_E5_FLOAT, NMV2_SWAP_WZYX, 4u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_GBGR422:           *out = make_fmt(PM4_A830_FMT_G8R8B8R8_422_UNORM, NMV2_SWAP_WZYX, 4u, 2u, 1u, false, false, false, false, false); return true;
        case NM_FMT_BGRG422:           *out = make_fmt(PM4_A830_FMT_R8G8R8B8_422_UNORM, NMV2_SWAP_WZYX, 4u, 2u, 1u, false, false, false, false, false); return true;

        case NM_FMT_RG32_UINT:         *out = make_fmt(PM4_A830_FMT_32_32_UINT,  NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG32_SINT:         *out = make_fmt(PM4_A830_FMT_32_32_SINT,  NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RG32_FLOAT:        *out = make_fmt(PM4_A830_FMT_32_32_FLOAT, NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA16_UNORM:      *out = make_fmt(PM4_A830_FMT_16_16_16_16_UNORM, NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA16_SNORM:      *out = make_fmt(PM4_A830_FMT_16_16_16_16_SNORM, NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA16_UINT:       *out = make_fmt(PM4_A830_FMT_16_16_16_16_UINT,  NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA16_SINT:       *out = make_fmt(PM4_A830_FMT_16_16_16_16_SINT,  NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA16_FLOAT:      *out = make_fmt(PM4_A830_FMT_16_16_16_16_FLOAT, NMV2_SWAP_WZYX, 8u, 1u, 1u, false, false, false, false, false); return true;

        case NM_FMT_RGBA32_UINT:       *out = make_fmt(PM4_A830_FMT_32_32_32_32_UINT,  NMV2_SWAP_WZYX, 16u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA32_SINT:       *out = make_fmt(PM4_A830_FMT_32_32_32_32_SINT,  NMV2_SWAP_WZYX, 16u, 1u, 1u, false, false, false, false, false); return true;
        case NM_FMT_RGBA32_FLOAT:      *out = make_fmt(PM4_A830_FMT_32_32_32_32_FLOAT, NMV2_SWAP_WZYX, 16u, 1u, 1u, false, false, false, false, false); return true;

        case NM_FMT_BC1_RGBA:          *out = make_fmt(PM4_A830_FMT_DXT1,            NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC1_RGBA_SRGB:     *out = make_fmt(PM4_A830_FMT_DXT1,            NMV2_SWAP_WZYX, 8u,  4u, 4u, true,  true, false, false, false); return true;
        case NM_FMT_BC2_RGBA:          *out = make_fmt(PM4_A830_FMT_DXT3,            NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC2_RGBA_SRGB:     *out = make_fmt(PM4_A830_FMT_DXT3,            NMV2_SWAP_WZYX, 16u, 4u, 4u, true,  true, false, false, false); return true;
        case NM_FMT_BC3_RGBA:          *out = make_fmt(PM4_A830_FMT_DXT5,            NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC3_RGBA_SRGB:     *out = make_fmt(PM4_A830_FMT_DXT5,            NMV2_SWAP_WZYX, 16u, 4u, 4u, true,  true, false, false, false); return true;
        case NM_FMT_BC4_R_UNORM:       *out = make_fmt(PM4_A830_FMT_RGTC1_UNORM_FAST, NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC4_R_SNORM:       *out = make_fmt(PM4_A830_FMT_RGTC1_SNORM_FAST, NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC5_RG_UNORM:      *out = make_fmt(PM4_A830_FMT_RGTC2_UNORM_FAST, NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC5_RG_SNORM:      *out = make_fmt(PM4_A830_FMT_RGTC2_SNORM_FAST, NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC6H_RGB_FLOAT:    *out = make_fmt(PM4_A830_FMT_BPTC_FLOAT,      NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC6H_RGB_UFLOAT:   *out = make_fmt(PM4_A830_FMT_BPTC_UFLOAT,     NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC7_RGBA_UNORM:    *out = make_fmt(PM4_A830_FMT_BPTC,            NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_BC7_RGBA_UNORM_SRGB:*out= make_fmt(PM4_A830_FMT_BPTC,            NMV2_SWAP_WZYX, 16u, 4u, 4u, true,  true, false, false, false); return true;

        case NM_FMT_EAC_R11_UNORM:     *out = make_fmt(PM4_A830_FMT_ETC2_R11_UNORM,  NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_EAC_R11_SNORM:     *out = make_fmt(PM4_A830_FMT_ETC2_R11_SNORM,  NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_EAC_RG11_UNORM:    *out = make_fmt(PM4_A830_FMT_ETC2_RG11_UNORM, NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_EAC_RG11_SNORM:    *out = make_fmt(PM4_A830_FMT_ETC2_RG11_SNORM, NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_EAC_RGBA8:         *out = make_fmt(PM4_A830_FMT_ETC2_RGBA8,      NMV2_SWAP_WZYX, 16u, 4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_EAC_RGBA8_SRGB:    *out = make_fmt(PM4_A830_FMT_ETC2_RGBA8,      NMV2_SWAP_WZYX, 16u, 4u, 4u, true,  true, false, false, false); return true;
        case NM_FMT_ETC2_RGB8:         *out = make_fmt(PM4_A830_FMT_ETC2_RGB8,       NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_ETC2_RGB8_SRGB:    *out = make_fmt(PM4_A830_FMT_ETC2_RGB8,       NMV2_SWAP_WZYX, 8u,  4u, 4u, true,  true, false, false, false); return true;
        case NM_FMT_ETC2_RGB8A1:       *out = make_fmt(PM4_A830_FMT_ETC2_RGB8A1,     NMV2_SWAP_WZYX, 8u,  4u, 4u, false, true, false, false, false); return true;
        case NM_FMT_ETC2_RGB8A1_SRGB:  *out = make_fmt(PM4_A830_FMT_ETC2_RGB8A1,     NMV2_SWAP_WZYX, 8u,  4u, 4u, true,  true, false, false, false); return true;

        case NM_FMT_ASTC_4X4_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_4x4,   NMV2_SWAP_WZYX, 16u, 4u,  4u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_5X4_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_5x4,   NMV2_SWAP_WZYX, 16u, 5u,  4u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_5X5_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_5x5,   NMV2_SWAP_WZYX, 16u, 5u,  5u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_6X5_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_6x5,   NMV2_SWAP_WZYX, 16u, 6u,  5u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_6X6_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_6x6,   NMV2_SWAP_WZYX, 16u, 6u,  6u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_8X5_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_8x5,   NMV2_SWAP_WZYX, 16u, 8u,  5u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_8X6_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_8x6,   NMV2_SWAP_WZYX, 16u, 8u,  6u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_8X8_SRGB:     *out = make_fmt(PM4_A830_FMT_ASTC_8x8,   NMV2_SWAP_WZYX, 16u, 8u,  8u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_10X5_SRGB:    *out = make_fmt(PM4_A830_FMT_ASTC_10x5,  NMV2_SWAP_WZYX, 16u, 10u, 5u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_10X6_SRGB:    *out = make_fmt(PM4_A830_FMT_ASTC_10x6,  NMV2_SWAP_WZYX, 16u, 10u, 6u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_10X8_SRGB:    *out = make_fmt(PM4_A830_FMT_ASTC_10x8,  NMV2_SWAP_WZYX, 16u, 10u, 8u,  true, true, false, false, false); return true;
        case NM_FMT_ASTC_10X10_SRGB:   *out = make_fmt(PM4_A830_FMT_ASTC_10x10, NMV2_SWAP_WZYX, 16u, 10u, 10u, true, true, false, false, false); return true;
        case NM_FMT_ASTC_12X10_SRGB:   *out = make_fmt(PM4_A830_FMT_ASTC_12x10, NMV2_SWAP_WZYX, 16u, 12u, 10u, true, true, false, false, false); return true;
        case NM_FMT_ASTC_12X12_SRGB:   *out = make_fmt(PM4_A830_FMT_ASTC_12x12, NMV2_SWAP_WZYX, 16u, 12u, 12u, true, true, false, false, false); return true;

        case NM_FMT_ASTC_4X4_LDR: case NM_FMT_ASTC_4X4_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_4x4,   NMV2_SWAP_WZYX, 16u, 4u,  4u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_5X4_LDR: case NM_FMT_ASTC_5X4_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_5x4,   NMV2_SWAP_WZYX, 16u, 5u,  4u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_5X5_LDR: case NM_FMT_ASTC_5X5_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_5x5,   NMV2_SWAP_WZYX, 16u, 5u,  5u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_6X5_LDR: case NM_FMT_ASTC_6X5_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_6x5,   NMV2_SWAP_WZYX, 16u, 6u,  5u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_6X6_LDR: case NM_FMT_ASTC_6X6_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_6x6,   NMV2_SWAP_WZYX, 16u, 6u,  6u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_8X5_LDR: case NM_FMT_ASTC_8X5_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_8x5,   NMV2_SWAP_WZYX, 16u, 8u,  5u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_8X6_LDR: case NM_FMT_ASTC_8X6_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_8x6,   NMV2_SWAP_WZYX, 16u, 8u,  6u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_8X8_LDR: case NM_FMT_ASTC_8X8_HDR:     *out = make_fmt(PM4_A830_FMT_ASTC_8x8,   NMV2_SWAP_WZYX, 16u, 8u,  8u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_10X5_LDR: case NM_FMT_ASTC_10X5_HDR:   *out = make_fmt(PM4_A830_FMT_ASTC_10x5,  NMV2_SWAP_WZYX, 16u, 10u, 5u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_10X6_LDR: case NM_FMT_ASTC_10X6_HDR:   *out = make_fmt(PM4_A830_FMT_ASTC_10x6,  NMV2_SWAP_WZYX, 16u, 10u, 6u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_10X8_LDR: case NM_FMT_ASTC_10X8_HDR:   *out = make_fmt(PM4_A830_FMT_ASTC_10x8,  NMV2_SWAP_WZYX, 16u, 10u, 8u,  false, true, false, false, false); return true;
        case NM_FMT_ASTC_10X10_LDR: case NM_FMT_ASTC_10X10_HDR: *out = make_fmt(PM4_A830_FMT_ASTC_10x10, NMV2_SWAP_WZYX, 16u, 10u, 10u, false, true, false, false, false); return true;
        case NM_FMT_ASTC_12X10_LDR: case NM_FMT_ASTC_12X10_HDR: *out = make_fmt(PM4_A830_FMT_ASTC_12x10, NMV2_SWAP_WZYX, 16u, 12u, 10u, false, true, false, false, false); return true;
        case NM_FMT_ASTC_12X12_LDR: case NM_FMT_ASTC_12X12_HDR: *out = make_fmt(PM4_A830_FMT_ASTC_12x12, NMV2_SWAP_WZYX, 16u, 12u, 12u, false, true, false, false, false); return true;

        case NM_FMT_YCBCR_420V:
        case NM_FMT_YCBCR_420F:
            *out = make_fmt(PM4_A830_FMT_R8_G8B8_2PLANE_420_UNORM, NMV2_SWAP_WZYX, 1u, 1u, 1u, false, false, true, false, false); return true;
        case NM_FMT_YCBCR_P010:
            *out = make_fmt(PM4_A830_FMT_P010, NMV2_SWAP_WZYX, 2u, 1u, 1u, false, false, true, false, false); return true;
        default:
            return false;
    }
}

static void format_default_swizzle_a830(uint16_t fmt, enum nmv2_a8xx_tex_swiz base[4]) {
    /* Exact match to Mesa 85fda3b36405 fdl6_format_swiz() & descriptors_a740.cpp:600-672:
     * Force SWIZ_W = ONE on all non-alpha formats (R*, RG*, B5G6R5, RG11B10, RGB9E5,
     * Depth/Stencil, BC4/5/6H, EAC_R11/RG11, ETC2_RGB8*), and (Z, X, Y, ONE) on 4:2:2.
     */
    base[0] = NMV2_A8XX_SWIZ_X;
    base[1] = NMV2_A8XX_SWIZ_Y;
    base[2] = NMV2_A8XX_SWIZ_Z;
    base[3] = NMV2_A8XX_SWIZ_W;
    switch (fmt) {
        case NM_FMT_R8_UNORM:
        case NM_FMT_R8_UNORM_SRGB:
        case NM_FMT_R8_SNORM:
        case NM_FMT_R8_UINT:
        case NM_FMT_R8_SINT:
        case NM_FMT_STENCIL8:
        case NM_FMT_R16_UNORM:
        case NM_FMT_R16_SNORM:
        case NM_FMT_DEPTH16_UNORM:
        case NM_FMT_R16_UINT:
        case NM_FMT_R16_SINT:
        case NM_FMT_R16_FLOAT:
        case NM_FMT_B5G6R5_UNORM:
        case NM_FMT_R32_UINT:
        case NM_FMT_R32_SINT:
        case NM_FMT_R32_FLOAT:
        case NM_FMT_DEPTH32_FLOAT:
        case NM_FMT_DEPTH32_FLOAT_STENCIL8:
        case NM_FMT_RG8_UNORM:
        case NM_FMT_RG8_UNORM_SRGB:
        case NM_FMT_RG8_SNORM:
        case NM_FMT_RG8_UINT:
        case NM_FMT_RG8_SINT:
        case NM_FMT_RG16_UNORM:
        case NM_FMT_RG16_SNORM:
        case NM_FMT_RG16_UINT:
        case NM_FMT_RG16_SINT:
        case NM_FMT_RG16_FLOAT:
        case NM_FMT_RG32_UINT:
        case NM_FMT_RG32_SINT:
        case NM_FMT_RG32_FLOAT:
        case NM_FMT_RG11B10_FLOAT:
        case NM_FMT_RGB9E5_FLOAT:
        case NM_FMT_BC4_R_UNORM:
        case NM_FMT_BC4_R_SNORM:
        case NM_FMT_BC5_RG_UNORM:
        case NM_FMT_BC5_RG_SNORM:
        case NM_FMT_BC6H_RGB_FLOAT:
        case NM_FMT_BC6H_RGB_UFLOAT:
        case NM_FMT_EAC_R11_UNORM:
        case NM_FMT_EAC_R11_SNORM:
        case NM_FMT_EAC_RG11_UNORM:
        case NM_FMT_EAC_RG11_SNORM:
        case NM_FMT_ETC2_RGB8:
        case NM_FMT_ETC2_RGB8_SRGB:
            base[3] = NMV2_A8XX_SWIZ_ONE;
            break;
        case NM_FMT_GBGR422:
        case NM_FMT_BGRG422:
            base[0] = NMV2_A8XX_SWIZ_Z;
            base[1] = NMV2_A8XX_SWIZ_X;
            base[2] = NMV2_A8XX_SWIZ_Y;
            base[3] = NMV2_A8XX_SWIZ_ONE;
            break;
        default:
            break;
    }
}

static enum nmv2_a8xx_tex_swiz map_tex_swizzle_a830(uint8_t s,
                                                    const enum nmv2_a8xx_tex_swiz base[4],
                                                    uint32_t channel) {
    switch (s) {
        case NM_A740_SWIZ_ZERO:  return NMV2_A8XX_SWIZ_ZERO;
        case NM_A740_SWIZ_ONE:   return NMV2_A8XX_SWIZ_ONE;
        case NM_A740_SWIZ_RED:   return base[0];
        case NM_A740_SWIZ_GREEN: return base[1];
        case NM_A740_SWIZ_BLUE:  return base[2];
        case NM_A740_SWIZ_ALPHA: return base[3];
        case NM_A740_SWIZ_DEFAULT:
        default:
            return base[channel & 3u];
    }
}

static float clamp_f32(float v, float lo, float hi) {
    if (!std::isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static enum nmv2_a6xx_tex_type map_tex_type_a830(uint32_t t, bool *is_cube_out) {
    if (is_cube_out) *is_cube_out = (t == NM_A740_TEX_CUBE);
    switch (t) {
        case NM_A740_TEX_1D:       return NMV2_TEX_1D;
        case NM_A740_TEX_CUBE:     return NMV2_TEX_CUBE;
        case NM_A740_TEX_3D:       return NMV2_TEX_3D;
        case NM_A740_TEX_BUFFER:   return NMV2_TEX_BUFFER;
        case NM_A740_TEX_2D:
        case NM_A740_TEX_2D_ARRAY:
        case NM_A740_TEX_2D_MS:
        default:                   return NMV2_TEX_2D;
    }
}

static enum nmv2_a6xx_tex_clamp map_addr_mode_a830(uint32_t m) {
    switch (m) {
        case NM_A740_ADDR_REPEAT:          return NMV2_TEX_REPEAT;
        case NM_A740_ADDR_MIRROR_REPEAT:   return NMV2_TEX_MIRROR_REPEAT;
        case NM_A740_ADDR_CLAMP_TO_BORDER: return NMV2_TEX_CLAMP_TO_BORDER;
        case NM_A740_ADDR_MIRROR_CLAMP:    return NMV2_TEX_MIRROR_CLAMP;
        default:                           return NMV2_TEX_CLAMP_TO_EDGE;
    }
}

static enum nmv2_a6xx_tex_aniso map_aniso_a830(uint32_t max_aniso) {
    if (max_aniso >= 16u) return NMV2_TEX_ANISO_16;
    if (max_aniso >= 8u)  return NMV2_TEX_ANISO_8;
    if (max_aniso >= 4u)  return NMV2_TEX_ANISO_4;
    if (max_aniso >= 2u)  return NMV2_TEX_ANISO_2;
    return NMV2_TEX_ANISO_1;
}

static bool map_tex_filter_a830(uint32_t filter, bool use_aniso, enum nmv2_a6xx_tex_filter *out) {
    switch (filter) {
        case NM_A740_FILTER_NEAREST: *out = NMV2_TEX_NEAREST; return true;
        case NM_A740_FILTER_LINEAR:  *out = use_aniso ? NMV2_TEX_ANISO : NMV2_TEX_LINEAR; return true;
        case NM_A740_FILTER_CUBIC:   *out = NMV2_TEX_CUBIC; return true;
        default:                     return false;
    }
}

static enum nmv2_adreno_compare_func map_compare_a830(uint32_t fn) {
    switch (fn) {
        case NM_COMPARE_NEVER:         return NMV2_FUNC_NEVER;
        case NM_COMPARE_LESS:          return NMV2_FUNC_LESS;
        case NM_COMPARE_EQUAL:         return NMV2_FUNC_EQUAL;
        case NM_COMPARE_LESS_EQUAL:    return NMV2_FUNC_LEQUAL;
        case NM_COMPARE_GREATER:       return NMV2_FUNC_GREATER;
        case NM_COMPARE_NOT_EQUAL:     return NMV2_FUNC_NOTEQUAL;
        case NM_COMPARE_GREATER_EQUAL: return NMV2_FUNC_GEQUAL;
        default:                       return NMV2_FUNC_ALWAYS;
    }
}

static enum nmv2_a3xx_msaa_samples map_samples_a830(uint32_t s) {
    switch (s) {
        case 0u:
        case 1u: return NMV2_MSAA_ONE;
        case 2u: return NMV2_MSAA_TWO;
        case 4u: return NMV2_MSAA_FOUR;
        case 8u: return NMV2_MSAA_EIGHT;
        default: return NMV2_MSAA_ONE;
    }
}

} // namespace

extern "C" {

NmEmitStatus nm_a830_pack_buffer_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                            uint32_t out_dwords[16]) {
    if (!out_dwords || gpu_va == 0ULL || size_bytes == 0ULL) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    /* a8xx_descriptors.xml: A8XX_TEX_MEMOBJ DESC_BUFFER supports 2 GiB (0x40000000 16-bit elements),
     * storage_16bit=true, and zeroed DW4..DW15 (no A7xx DW7/8/11/12 emulation words).
     * Match descriptors_a740.cpp:794: round up to 4-byte granularity when 4B-aligned so 8/16-bit
     * lowered 32-bit SSBO atomic RMW on non-4B-multiple tail buffers never clips.
     */
    const uint64_t max_elems = UINT64_C(0x40000000);
    const uint64_t raw_elems = ((gpu_va & 3ULL) == 0ULL)
        ? (((size_bytes + 3ULL) / 4ULL) * 2ULL)
        : ((size_bytes + 1ULL) / 2ULL);
    const uint32_t num_elements = static_cast<uint32_t>(raw_elems > max_elems ? max_elems : raw_elems);

    std::memset(out_dwords, 0, sizeof(uint32_t) * 16u);
    out_dwords[0] = pm4_a830_pack_memobj_buf_dw0(gpu_va);
    out_dwords[1] = pm4_a830_pack_memobj_buf_dw1(gpu_va, 1u);
    out_dwords[2] = num_elements;
    out_dwords[3] = pm4_a830_pack_memobj_buf_dw3(
        PM4_A830_FMT_16_UINT,
        static_cast<uint32_t>(NMV2_SWAP_WZYX),
        PM4_A830_SWIZ_X, PM4_A830_SWIZ_Y, PM4_A830_SWIZ_Z, PM4_A830_SWIZ_W);
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_pack_ubo_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                         uint32_t out_dwords[16]) {
    if (!out_dwords || gpu_va == 0ULL || (gpu_va & 0xFULL) != 0ULL || size_bytes == 0ULL) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    const uint64_t vec4s_64 = (size_bytes + 15ULL) / 16ULL;
    const uint32_t vec4s = (vec4s_64 > 0x7FFFULL) ? 0x7FFFu : static_cast<uint32_t>(vec4s_64);
    std::memset(out_dwords, 0, sizeof(uint32_t) * 16u);
    out_dwords[0] = pm4_a830_pack_ubo_dw0(gpu_va);
    out_dwords[1] = pm4_a830_pack_ubo_dw1(gpu_va, vec4s);
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_compute_linear_mip_layout(uint32_t width0, uint32_t height0,
                                               uint16_t pixel_format, uint32_t mip_levels,
                                               uint32_t array_layers,
                                               NmA830LinearMipLayout *out_layout) {
    return nm_a830_compute_linear_mip_layout_ex(
        width0, height0, pixel_format, mip_levels, array_layers, 0u, out_layout);
}

NmEmitStatus nm_a830_compute_linear_mip_layout_ex(uint32_t width0, uint32_t height0,
                                                  uint16_t pixel_format, uint32_t mip_levels,
                                                  uint32_t array_layers, uint32_t pitch0_override,
                                                  NmA830LinearMipLayout *out_layout) {
    if (!out_layout || width0 == 0u || height0 == 0u ||
        mip_levels == 0u || mip_levels > NM_A740_MAX_MIP_LEVELS || array_layers == 0u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    A830FmtMapping fm{};
    if (!map_pixel_format_a830(pixel_format, NM_LAYOUT_LINEAR, &fm) || fm.is_ycbcr_2plane) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    const uint32_t nbx0 = fm.is_bc ? ceil_div_u32(width0, fm.bw) : width0;
    const uint64_t min_row0 = align_up_u64(static_cast<uint64_t>(nbx0) * fm.cpp, 64ULL);
    if (pitch0_override != 0u) {
        if ((pitch0_override & 63u) != 0u || static_cast<uint64_t>(pitch0_override) < min_row0) {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
    }
    const uint64_t pitch0 = (pitch0_override != 0u) ? static_cast<uint64_t>(pitch0_override) : min_row0;

    std::memset(out_layout, 0, sizeof(*out_layout));
    out_layout->width0 = width0;
    out_layout->height0 = height0;
    out_layout->mip_levels = mip_levels;
    out_layout->array_layers = array_layers;
    out_layout->cpp = fm.cpp;
    out_layout->pitchalign_shift = 6u;

    /* Adreno Gen6-Gen8 TPL1 hardware computes linear mip level pitch strictly from
     * level-0 TEX_LINE_OFFSET (`pitch0`), matching Mesa fdl_pitch():
     *   pitch(lvl) = align(u_minify(pitch0, lvl), 1 << pitchalign_shift)
     * Recomputing lvl>=1 from align(w * cpp, 64) under-sizes the mip chain whenever
     * pitch0 > w0 * cpp (e.g. 256B-aligned row pitch) or pitch0/2^lvl is not 64B-aligned,
     * causing TPL1 SMMU out-of-bounds faults on higher mip levels.
     */
    uint64_t cur_off = 0ULL;
    uint32_t w = width0;
    uint32_t h = height0;
    for (uint32_t lvl = 0u; lvl < mip_levels; ++lvl) {
        uint32_t nby = fm.is_bc ? ceil_div_u32(h, fm.bh) : h;
        // Mesa fd6_layout.c:280-288, 322: only the last linear mip level aligns nblocksy to 4
        // rows to tolerate 16x4 blit over-fetch; earlier levels keep exact nblocksy.
        if (lvl + 1u == mip_levels) {
            nby = (nby + 3u) & ~3u;
        }
        const uint64_t shifted = (lvl < 64u) ? (pitch0 >> lvl) : 0ULL;
        const uint64_t minified_pitch = (shifted > 0ULL) ? shifted : 1ULL;
        const uint64_t pitch = align_up_u64(minified_pitch, 64ULL);
        const uint64_t lvl_bytes = pitch * static_cast<uint64_t>(nby);
        if (pitch > UINT32_MAX || cur_off > UINT32_MAX || lvl_bytes > UINT32_MAX) {
            return NM_EMIT_ERR_BOUNDS_OVERFLOW;
        }
        out_layout->level_offset[lvl] = static_cast<uint32_t>(cur_off);
        out_layout->level_pitch[lvl] = static_cast<uint32_t>(pitch);
        out_layout->level_size[lvl] = static_cast<uint32_t>(lvl_bytes);
        cur_off += lvl_bytes;
        w = (w > 1u) ? (w >> 1u) : 1u;
        h = (h > 1u) ? (h >> 1u) : 1u;
    }

    const uint64_t layer_aligned = (array_layers > 1u)
        ? align_up_u64(cur_off, 4096ULL)
        : cur_off;
    if (layer_aligned > UINT32_MAX) {
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    }
    out_layout->layer_size_bytes = static_cast<uint32_t>(layer_aligned);
    out_layout->total_bo_bytes = layer_aligned * static_cast<uint64_t>(array_layers);
    return NM_EMIT_OK;
}

/* SM8750 / Adreno 830v2 Gen8 UBWC 5.0 layout (Mesa 26.3.3 fdl/fd6_layout.c).
 * Single-sample, single-mip, single-layer 2D color surfaces (cpp in {4, 8, 16}, w >= 16, h >= 16):
 *   - Flag buffer at offset 0 (4 KiB aligned size)
 *   - Macrotiled TILE6_3 pixel plane immediately following at pixel_offset = flag_total_bytes
 *   - Pixel pitch aligned to 1 << (ctz(cpp) + 6): 256B (cpp=4), 512B (cpp=8), 1024B (cpp=16)
 */
NmEmitStatus nm_a830_compute_ubwc4_layout(uint32_t width, uint32_t height,
                                          uint16_t pixel_format, uint32_t sample_count,
                                          uint32_t mip_levels, uint32_t layers,
                                          NmA830Ubwc4Layout *out_layout) {
    if (out_layout) std::memset(out_layout, 0, sizeof(*out_layout));
    if (!out_layout || width < NM_A740_UBWC_MIN_WIDTH || height < NM_A740_UBWC_MIN_WIDTH ||
        width > 16384u || height > 16384u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    const uint32_t samples = sample_count ? sample_count : 1u;
    const uint32_t mips = mip_levels ? mip_levels : 1u;
    const uint32_t nlayers = layers ? layers : 1u;
    if (samples != 1u || mips != 1u || nlayers != 1u) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }

    A830FmtMapping fm{};
    if (!map_pixel_format_a830(pixel_format, NM_LAYOUT_UBWC_4, &fm) ||
        fm.is_bc || fm.is_ycbcr_2plane || fm.is_depth || fm.is_r8g8) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    if (fm.cpp != 4u && fm.cpp != 8u && fm.cpp != 16u) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }

    a830_surface_layout core{};
    if (!a830_compute_ubwc5_layout(width, height, fm.cpp, &core) || !core.valid) {
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    }

    out_layout->block_width = core.block_width;
    out_layout->block_height = core.block_height;
    out_layout->cpp = core.cpp;
    out_layout->pitchalign_rel = core.pitch_align_rel;
    out_layout->pixel_pitch = core.pitch;
    out_layout->pixel_height_aligned = core.height_aligned;
    out_layout->pixel_layer_size = core.layer_size;
    out_layout->pixel_offset = core.pixel_offset;
    out_layout->flag_pitch = core.ubwc_pitch;
    out_layout->flag_height_aligned = a830_layout_align_up_u32(
        core.blocks_h, A830_UBWC5_FLAG_HEIGHT_ALIGN);
    out_layout->flag_layer_size = core.ubwc_layer_size;
    out_layout->flag_total_bytes = core.ubwc_layer_size;
    out_layout->flag_logw = log2_ceil_u32(core.blocks_w);
    out_layout->flag_logh = log2_ceil_u32(core.blocks_h);
    out_layout->flag_pitch_reg_val = nmv2_a6xx_flag_buffer_pitch(core.ubwc_pitch, core.ubwc_layer_size);
    out_layout->total_bo_bytes = core.total_size;
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_validate_ubwc4_surface(uint64_t bo_va, uint64_t size_bytes,
                                            uint32_t check_size, uint32_t width,
                                            uint32_t height, uint32_t stride_bytes,
                                            uint16_t pixel_format, uint32_t sample_count,
                                            uint32_t mip_levels, uint32_t layers,
                                            NmA830Ubwc4Layout *out_layout) {
    if (bo_va == 0ULL || (bo_va & (NM_A740_UBWC_BASE_ALIGN - 1u)) != 0ULL) {
        return NM_EMIT_ERR_INVALID_ALIGNMENT;
    }
    NmA830Ubwc4Layout tmp{};
    NmA830Ubwc4Layout *dst = out_layout ? out_layout : &tmp;
    NmEmitStatus st = nm_a830_compute_ubwc4_layout(
        width, height, pixel_format, sample_count, mip_levels, layers, dst);
    if (st != NM_EMIT_OK) return st;
    const uint32_t pitch_align_bytes = 1u << (dst->pitchalign_rel + 6u);
    if (stride_bytes != 0u) {
        if (stride_bytes < dst->pixel_pitch || (stride_bytes % pitch_align_bytes) != 0u) {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
        const uint64_t eff_pix_layer = align_up_u64(
            static_cast<uint64_t>(dst->pixel_height_aligned) * stride_bytes,
            NM_A740_UBWC_BASE_ALIGN);
        if (eff_pix_layer > UINT32_MAX) return NM_EMIT_ERR_BOUNDS_OVERFLOW;
        dst->pixel_pitch = stride_bytes;
        dst->pixel_layer_size = static_cast<uint32_t>(eff_pix_layer);
        dst->total_bo_bytes = dst->pixel_offset + eff_pix_layer;
    }
    if (check_size != 0u && size_bytes < dst->total_bo_bytes) {
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    }
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_compute_tiled63_layout(uint32_t width, uint32_t height,
                                            uint16_t pixel_format, uint32_t sample_count,
                                            uint32_t layers, NmA830Tiled63Layout *out_layout) {
    if (!out_layout || width == 0u || height == 0u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    const uint32_t samples = sample_count ? sample_count : 1u;
    const uint32_t nlayers = layers ? layers : 1u;
    if (samples != 1u && samples != 2u && samples != 4u && samples != 8u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    A830FmtMapping fm{};
    if (!map_pixel_format_a830(pixel_format, NM_LAYOUT_TILED_6_3, &fm) || fm.is_ycbcr_2plane) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    if (fm.is_bc && samples > 1u) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }

    const uint32_t cpp = fm.cpp * samples;
    const uint32_t cpp_shift = ctz_u32(cpp);
    uint32_t pitchalign_rel = cpp_shift;
    uint32_t height_align = 16u;
    if ((fm.is_r8g8 && samples == 1u) || cpp == 1u) {
        pitchalign_rel = 1u;
        height_align = 32u;
    } else if (cpp == 2u) {
        pitchalign_rel = 2u;
    }
    const uint32_t pitch_align_bytes = 1u << (pitchalign_rel + 6u);
    const uint32_t nbx = fm.is_bc ? ceil_div_u32(width, fm.bw) : width;
    const uint32_t nby = fm.is_bc ? ceil_div_u32(height, fm.bh) : height;
    const uint64_t pitch_64 = align_up_u64(static_cast<uint64_t>(nbx) * cpp, pitch_align_bytes);
    if (pitch_64 > 0x3FFFC0ULL) {
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    }
    const uint32_t pitch = static_cast<uint32_t>(pitch_64);
    const uint32_t h_aligned = align_up_u32(align_up_u32(nby, height_align), 4u);
    uint64_t layer_size = align_up_u64(
        static_cast<uint64_t>(h_aligned) * pitch,
        NM_A830_SURFACE_BASE_ALIGN);
    if (pixel_format == NM_FMT_DEPTH32_FLOAT_STENCIL8) {
        NmA830Tiled63Layout st_l{};
        NmEmitStatus sst = nm_a830_compute_tiled63_layout(width, height, NM_FMT_STENCIL8, samples, 1u, &st_l);
        if (sst != NM_EMIT_OK) return sst;
        layer_size += static_cast<uint64_t>(st_l.layer_size);
    }
    if (layer_size > UINT32_MAX) {
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    }

    out_layout->cpp = cpp;
    out_layout->pitchalign_rel = pitchalign_rel;
    out_layout->pitch_align_bytes = pitch_align_bytes;
    out_layout->height_align = height_align;
    out_layout->pixel_pitch = pitch;
    out_layout->pixel_height_aligned = h_aligned;
    out_layout->layer_size = static_cast<uint32_t>(layer_size);
    out_layout->total_bo_bytes = layer_size * static_cast<uint64_t>(nlayers);
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_validate_tiled63_surface(uint64_t bo_va, uint64_t size_bytes,
                                              uint32_t check_size, uint32_t width,
                                              uint32_t height, uint32_t stride_bytes,
                                              uint16_t pixel_format, uint32_t sample_count,
                                              uint32_t layers, NmA830Tiled63Layout *out_layout) {
    if (bo_va == 0ULL || (bo_va & (NM_A830_SURFACE_BASE_ALIGN - 1u)) != 0ULL) {
        return NM_EMIT_ERR_INVALID_ALIGNMENT;
    }
    NmA830Tiled63Layout tmp{};
    NmA830Tiled63Layout *dst = out_layout ? out_layout : &tmp;
    NmEmitStatus st = nm_a830_compute_tiled63_layout(
        width, height, pixel_format, sample_count, layers, dst);
    if (st != NM_EMIT_OK) return st;
    if (stride_bytes < dst->pixel_pitch || (stride_bytes % dst->pitch_align_bytes) != 0u) {
        return NM_EMIT_ERR_INVALID_ALIGNMENT;
    }
    uint64_t effective_layer = align_up_u64(
        static_cast<uint64_t>(dst->pixel_height_aligned) * stride_bytes,
        NM_A830_SURFACE_BASE_ALIGN);
    if (pixel_format == NM_FMT_DEPTH32_FLOAT_STENCIL8) {
        NmA830Tiled63Layout st_l{};
        NmEmitStatus sst = nm_a830_compute_tiled63_layout(width, height, NM_FMT_STENCIL8, sample_count, 1u, &st_l);
        if (sst != NM_EMIT_OK) return sst;
        effective_layer += static_cast<uint64_t>(st_l.layer_size);
    }
    if (effective_layer > UINT32_MAX) return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    const uint32_t nlayers = layers ? layers : 1u;
    const uint64_t total_req = effective_layer * static_cast<uint64_t>(nlayers);
    dst->pixel_pitch = stride_bytes;
    dst->layer_size = static_cast<uint32_t>(effective_layer);
    dst->total_bo_bytes = total_req;
    if (check_size != 0u && size_bytes < total_req) {
        return NM_EMIT_ERR_BOUNDS_OVERFLOW;
    }
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_compute_d32s8_stencil_plane(uint32_t width, uint32_t height,
                                                 uint32_t depth_stride_bytes, uint32_t sample_count,
                                                 uint64_t *out_stencil_offset,
                                                 NmA830Tiled63Layout *out_stencil_layout) {
    if (!out_stencil_offset || width == 0u || height == 0u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    NmA830Tiled63Layout d_layout{};
    NmEmitStatus st = nm_a830_compute_tiled63_layout(
        width, height, NM_FMT_DEPTH32_FLOAT, sample_count, 1u, &d_layout);
    if (st != NM_EMIT_OK) return st;
    if (depth_stride_bytes != 0u) {
        if (depth_stride_bytes < d_layout.pixel_pitch ||
            (depth_stride_bytes % d_layout.pitch_align_bytes) != 0u) {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
    } else {
        depth_stride_bytes = d_layout.pixel_pitch;
    }
    const uint64_t depth_plane_bytes = align_up_u64(
        static_cast<uint64_t>(d_layout.pixel_height_aligned) * depth_stride_bytes,
        NM_A830_SURFACE_BASE_ALIGN);
    NmA830Tiled63Layout s_layout{};
    st = nm_a830_compute_tiled63_layout(width, height, NM_FMT_STENCIL8, sample_count, 1u, &s_layout);
    if (st != NM_EMIT_OK) return st;
    *out_stencil_offset = depth_plane_bytes;
    if (out_stencil_layout) *out_stencil_layout = s_layout;
    return NM_EMIT_OK;
}

// Compute Mesa fd6_layout.c:255-343 slice.size0 progression for mip level `level`.
// `min3dSize` carries the sticky min_3d_layer_size stop-shrinking state (in/out).
static inline uint64_t a830MesaMipSliceSize(uint32_t pitch0, uint64_t pitchAlignBytes,
                                           uint32_t height0, uint32_t heightAlign,
                                           bool isBc, uint32_t bh,
                                           uint32_t level, uint32_t mipLevels,
                                           bool is3D, uint64_t *baseSize0, uint64_t *min3dSize) {
    const uint64_t shPitch = (level < 32u) ? (static_cast<uint64_t>(pitch0) >> level) : 0ULL;
    const uint64_t pitch = align_up_u64((shPitch > 0ULL) ? shPitch : 1ULL, pitchAlignBytes);
    uint32_t h = height0 >> level;
    if (h == 0u) h = 1u;
    uint32_t nby = isBc ? ceil_div_u32(h, bh) : h;
    if (heightAlign > 1u) nby = align_up_u32(nby, heightAlign);
    if (level + 1u == mipLevels) nby = align_up_u32(nby, 4u);
    const uint64_t rowBytes = static_cast<uint64_t>(nby) * pitch;
    if (!is3D) return rowBytes;
    if (level == 0u) {
        const uint64_t sz0 = align_up_u64(rowBytes, 4096ULL);
        *baseSize0 = sz0;
        return sz0;
    }
    if (*min3dSize != 0ULL) return *min3dSize;

    // fd6_layout.c:303-321: slice.size0 = u_minify(slices[0].size0, level * 2) (max(1, size0 >> (level*2)));
    // stop shrinking on pitch halving / size / page-alignment floors.
    uint64_t size0 = (*baseSize0 >> (level * 2u)) > 1ULL ? (*baseSize0 >> (level * 2u)) : 1ULL;
    const uint64_t prevPitchShift = (level - 1u < 32u) ? (static_cast<uint64_t>(pitch0) >> (level - 1u)) : 0ULL;
    const uint64_t prevPitch = align_up_u64((prevPitchShift > 0ULL) ? prevPitchShift : 1ULL, pitchAlignBytes);
    if (pitch != prevPitch / 2ULL) {
        size0 = rowBytes;
        *min3dSize = size0;
    }
    if (size0 < rowBytes) {
        size0 = rowBytes;
        *min3dSize = size0;
    }
    const uint64_t alignedSize0 = align_up_u64(size0, 4096ULL);
    if (alignedSize0 != size0) {
        size0 = alignedSize0;
        *min3dSize = size0;
    }
    return size0;
}

NmEmitStatus nm_a830_pack_texture_descriptor(const NmA830TextureDescParams *params,
                                             uint32_t out_dwords[16]) {
    return nm_a830_pack_texture_descriptor_ex(params, nullptr, 0.0f, out_dwords);
}

NmEmitStatus nm_a830_pack_texture_descriptor_ex(const NmA830TextureDescParams *params,
                                                const uint8_t swizzle_rgba[4],
                                                float min_lod_clamp,
                                                uint32_t out_dwords[16]) {
    if (!params || !out_dwords || params->gpu_va == 0ULL) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    if (params->layout != NM_LAYOUT_LINEAR &&
        params->layout != NM_LAYOUT_TILED_6_3 &&
        params->layout != NM_LAYOUT_UBWC_4) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    A830FmtMapping fm{};
    if (!map_pixel_format_a830(params->pixel_format, params->layout, &fm)) {
        return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
    }

    enum nmv2_a8xx_tex_swiz base_swiz[4];
    format_default_swizzle_a830(params->pixel_format, base_swiz);
    /* fix9 (4 Carbon Q3 / SnapMetal a750_3d.cpp:1163-1176):
     * On Adreno Gen7/Gen8 TPL1, sampling native FMT6_A8_UNORM (0x02) can return 0 in .w.
     * Remap TPL1 texture sampling of A8_UNORM to FMT6_8_UNORM (0x03) + WZYX + base swizzle
     * (ZERO, ZERO, ZERO, X) before composing upper TextureView swizzles (ALPHA -> X).
     * Escape hatch: NATIVE_METAL_A8_NATIVE_FMT=1 restores FMT6_A8_UNORM.
     */
    static const bool sA8NativeFmt = []() {
        const char *e = std::getenv("NATIVE_METAL_A8_NATIVE_FMT");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    if (!sA8NativeFmt && params->pixel_format == NM_FMT_A8_UNORM) {
        fm.hw_fmt = PM4_A830_FMT_8_UNORM;
        fm.swap = NMV2_SWAP_WZYX;
        base_swiz[0] = NMV2_A8XX_SWIZ_ZERO;
        base_swiz[1] = NMV2_A8XX_SWIZ_ZERO;
        base_swiz[2] = NMV2_A8XX_SWIZ_ZERO;
        base_swiz[3] = NMV2_A8XX_SWIZ_X;
    }
    const uint8_t default_swiz[4] = {0u, 0u, 0u, 0u};
    const uint8_t *swz = swizzle_rgba ? swizzle_rgba : default_swiz;
    const enum nmv2_a8xx_tex_swiz sx = map_tex_swizzle_a830(swz[0], base_swiz, 0u);
    const enum nmv2_a8xx_tex_swiz sy = map_tex_swizzle_a830(swz[1], base_swiz, 1u);
    const enum nmv2_a8xx_tex_swiz sz = map_tex_swizzle_a830(swz[2], base_swiz, 2u);
    const enum nmv2_a8xx_tex_swiz sw = map_tex_swizzle_a830(swz[3], base_swiz, 3u);

    /* Typed texture buffer (MTLTextureTypeTextureBuffer) -> A8XX_TEX_MEMOBJ DESC_BUFFER:
     * a8xx_descriptors.xml:47-69 uses byte-aligned INSTANCE_DESC_BASE_LO/HI (DW0..1),
     * TYPE=TEX_BUFFER & STRUCTSIZETEXELS=1 (DW1), contiguous 32-bit NUM_ELEMENTS (DW2),
     * FMT/SWAP/SWIZ (DW3), and zeroed DW4..15.
     */
    if (params->tex_type == NM_A740_TEX_BUFFER) {
        const uint32_t samples = params->sample_count ? params->sample_count : 1u;
        const uint32_t mips = params->mip_levels ? params->mip_levels : 1u;
        if (fm.is_ycbcr_2plane || fm.is_bc || fm.cpp == 0u ||
            params->layout != NM_LAYOUT_LINEAR || samples > 1u || mips > 1u) {
            return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
        }
        if ((params->gpu_va % fm.cpp) != 0ULL) {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
        const uint32_t elements = params->width;
        if (elements == 0u) {
            return NM_EMIT_ERR_INVALID_ARGUMENT;
        }
        std::memset(out_dwords, 0, sizeof(uint32_t) * 16u);
        out_dwords[0] = pm4_a830_pack_memobj_buf_dw0(params->gpu_va);
        out_dwords[1] = pm4_a830_pack_memobj_buf_dw1(params->gpu_va, 1u);
        out_dwords[2] = elements;
        out_dwords[3] = pm4_a830_pack_memobj_buf_dw3(
            fm.hw_fmt, static_cast<uint32_t>(fm.swap),
            static_cast<uint32_t>(sx), static_cast<uint32_t>(sy),
            static_cast<uint32_t>(sz), static_cast<uint32_t>(sw));
        return NM_EMIT_OK;
    }

    if (params->width == 0u || params->height == 0u || params->width > 16384u ||
        params->height > 16384u || params->depth_or_layers == 0u || params->mip_levels == 0u ||
        params->mip_levels > NM_A740_MAX_MIP_LEVELS) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    if ((params->gpu_va & 63ULL) != 0ULL) {
        return NM_EMIT_ERR_INVALID_ALIGNMENT;
    }

    uint32_t pitch = params->stride_bytes;
    uint32_t pitchalign = 0u; /* log2(align_bytes) - 6: 0 => 64B linear alignment */
    uint32_t min_slice_sz = 0u;
    uint32_t array_pitch = params->array_pitch_bytes;
    const bool is_ubwc = (params->layout == NM_LAYOUT_UBWC_4);
    NmA830Ubwc4Layout ubwc{};
    uint64_t pixel_va = params->gpu_va;
    uint64_t flag_va = 0ULL;
    const enum nmv2_a6xx_tile_mode tile_mode =
        (params->layout == NM_LAYOUT_TILED_6_3 || is_ubwc) ? NMV2_TILE6_3 : NMV2_TILE6_LINEAR;

    bool is_cube = false;
    const enum nmv2_a6xx_tex_type hw_type = map_tex_type_a830(params->tex_type, &is_cube);
    if (is_cube && (params->depth_or_layers % 6u) != 0u) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    const uint32_t hw_depth = is_cube
        ? ((params->depth_or_layers / 6u) > 0u ? (params->depth_or_layers / 6u) : 1u)
        : params->depth_or_layers;
    const bool single_layer_2d =
        params->depth_or_layers <= 1u &&
        params->tex_type != NM_A740_TEX_3D && params->tex_type != NM_A740_TEX_CUBE;
    if (array_pitch != 0u && (array_pitch & 0xFFFu) != 0u) {
        if (single_layer_2d) {
            array_pitch = 0u;
        } else {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
    }

    if (is_ubwc) {
        NmEmitStatus st = nm_a830_validate_ubwc4_surface(
            params->gpu_va, 0ULL, 0u, params->width, params->height, params->stride_bytes,
            params->pixel_format, params->sample_count, params->mip_levels,
            params->depth_or_layers, &ubwc);
        if (st != NM_EMIT_OK) return st;
        flag_va = params->gpu_va;
        pixel_va = params->gpu_va + ubwc.pixel_offset;
        pitch = ubwc.pixel_pitch;
        pitchalign = ubwc.pitchalign_rel;
        if (array_pitch == 0u) array_pitch = ubwc.pixel_layer_size;
        min_slice_sz = 0u;
    } else if (params->layout == NM_LAYOUT_TILED_6_3) {
        NmA830Tiled63Layout t63{};
        NmEmitStatus st = nm_a830_validate_tiled63_surface(
            params->gpu_va, 0ULL, 0u, params->width, params->height, params->stride_bytes,
            params->pixel_format, params->sample_count, params->depth_or_layers, &t63);
        if (st != NM_EMIT_OK) return st;
        pitch = t63.pixel_pitch;
        pitchalign = t63.pitchalign_rel;
        const bool is3D = (hw_type == NMV2_TEX_3D);
        if (array_pitch == 0u || is3D) {
            const uint32_t heightAlign = ((fm.is_r8g8 && params->sample_count <= 1u) || t63.cpp == 1u) ? 32u : 16u;
            uint64_t pyramidBytes = 0ULL;
            uint64_t baseSize0 = 0ULL;
            uint64_t min3dSize = 0ULL;
            uint32_t firstSliceSize = t63.layer_size;
            uint32_t lastSliceSize = t63.layer_size;
            for (uint32_t lvl = 0u; lvl < params->mip_levels; ++lvl) {
                const uint64_t sz = a830MesaMipSliceSize(t63.pixel_pitch, t63.pitch_align_bytes,
                                                        static_cast<uint32_t>(params->height),
                                                        heightAlign, fm.is_bc, fm.bh,
                                                        lvl, params->mip_levels, is3D,
                                                        &baseSize0, &min3dSize);
                if (lvl == 0u) firstSliceSize = static_cast<uint32_t>(sz);
                lastSliceSize = static_cast<uint32_t>(sz);
                pyramidBytes += sz;
                if (pyramidBytes > UINT32_MAX) return NM_EMIT_ERR_BOUNDS_OVERFLOW;
            }
            /* Mesa fd6_view.cc:234,435 (fdl_layer_stride): 2D layer_first array pitch =
             * align(sum(mip size0), 4096); 3D non-layer_first array pitch = slices[0].size0. */
            if (array_pitch == 0u) {
                array_pitch = is3D ? firstSliceSize : static_cast<uint32_t>(align_up_u64(pyramidBytes, 4096ULL));
            }
            /* Mesa fd6_view.cc:443: MIN_ARRAY_SLIZE_OFFSET (DW7[27:24], shr=12) is only set for 3D,
             * and takes the LAST mip level's slices[mip_levels - 1].size0 (never hardcoded 4096). */
            min_slice_sz = is3D ? lastSliceSize : 0u;
        }
    } else {
        if (pitch == 0u) {
            const uint32_t nbx = fm.is_bc ? ceil_div_u32(params->width, fm.bw) : params->width;
            pitch = align_up_u32(nbx * fm.cpp, 64u);
        }
        if ((pitch & 63u) != 0u) {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
        if (array_pitch == 0u) {
            if (!fm.is_ycbcr_2plane && params->mip_levels > 1u) {
                NmA830LinearMipLayout mip_l{};
                if (nm_a830_compute_linear_mip_layout_ex(
                        params->width, params->height, params->pixel_format,
                        params->mip_levels, params->depth_or_layers, pitch, &mip_l) == NM_EMIT_OK) {
                    array_pitch = mip_l.layer_size_bytes;
                }
            }
            if (array_pitch == 0u) {
                const uint32_t nby = fm.is_bc ? ceil_div_u32(params->height, fm.bh) : params->height;
                array_pitch = align_up_u32(pitch * nby, 4096u);
            }
        }
        min_slice_sz = 0u;
        if (hw_type == NMV2_TEX_3D) {
            uint64_t baseSize0 = 0ULL;
            uint64_t min3dSize = 0ULL;
            for (uint32_t lvl = 0u; lvl < params->mip_levels; ++lvl) {
                const uint64_t sz = a830MesaMipSliceSize(pitch, 64ULL,
                                                        static_cast<uint32_t>(params->height),
                                                        1u, fm.is_bc, fm.bh,
                                                        lvl, params->mip_levels, true,
                                                        &baseSize0, &min3dSize);
                if (lvl == 0u && array_pitch == 0u) array_pitch = static_cast<uint32_t>(sz);
                if (lvl + 1u == params->mip_levels) min_slice_sz = static_cast<uint32_t>(sz);
            }
        }
    }

    /* Mesa fd6_format_table.c:392-397 (fd6_pipe2swap): CCU/A2D always uses WZYX when tiled,
     * so TPL1 MUST also use WZYX on TILE6_3/UBWC to prevent R<->B swap on BGRA8 textures.
     */
    const enum nmv2_a3xx_color_swap eff_swap =
        (tile_mode != NMV2_TILE6_LINEAR) ? NMV2_SWAP_WZYX : fm.swap;
    /* Mesa fd6_layout.c:163-173 & freedreno_layout.h:266-273: compute_tiled63_layout / UBWC5
     * never fall back to linear for narrow textures or mip tails, so TILE_ALL must be 1. */
    const uint32_t tile_all = (tile_mode == NMV2_TILE6_3) ? 1u : 0u;
    /* Mesa a8xx_descriptors.xml:96 & fd6_gmem.cc:464: TEX_LINE_OFFSET is in BITS (pitch * 8)! */
    const uint32_t tex_line_offset_bits = pitch * 8u;

    std::memset(out_dwords, 0, sizeof(uint32_t) * 16u);
    out_dwords[0] = nmv2_a8xx_tex_memobj_0(pixel_va);
    out_dwords[1] = nmv2_a8xx_tex_memobj_1(pixel_va, hw_type, hw_depth);
    out_dwords[2] = nmv2_a8xx_tex_memobj_2(
        params->width, params->height, map_samples_a830(params->sample_count));
    out_dwords[3] = nmv2_a8xx_tex_memobj_3(
        static_cast<enum nmv2_a6xx_format>(fm.hw_fmt), eff_swap, sx, sy, sz, sw);
    out_dwords[4] = nmv2_a8xx_tex_memobj_4(
        tile_mode, is_ubwc ? 1u : 0u, 0u, tile_all, fm.srgb ? 1u : 0u,
        fm.is_ycbcr_2plane ? params->plane1_gpu_va : flag_va);

    if (fm.is_ycbcr_2plane) {
        if (params->plane1_gpu_va == 0ULL || (params->plane1_gpu_va & 63ULL) != 0ULL ||
            params->plane1_stride_bytes == 0u || (params->plane1_stride_bytes & 63u) != 0u) {
            return NM_EMIT_ERR_INVALID_ALIGNMENT;
        }
        /* DW5: BASE_U_HI for multiplanar (UV_PITCH is in DW9[26:17]) */
        out_dwords[5] = static_cast<uint32_t>((params->plane1_gpu_va >> 32u) & 0x1FFFFULL);
        out_dwords[6] = nmv2_a8xx_tex_memobj_6(tex_line_offset_bits, pitchalign, 0u);
        out_dwords[7] =
            ((params->chroma_midpoint_x & 0x3u) << 24u) |
            ((params->chroma_midpoint_y & 0x3u) << 26u);
        out_dwords[8] = static_cast<uint32_t>(((params->plane1_gpu_va >> 6u) & 0x03FFFFFFULL) << 6u);
        out_dwords[9] =
            static_cast<uint32_t>((params->plane1_gpu_va >> 32u) & 0x1FFFFULL) |
            (((params->plane1_stride_bytes >> 6u) & 0x3FFu) << 17u);
    } else {
        out_dwords[5] = is_ubwc
            ? nmv2_a8xx_tex_memobj_5(flag_va, ubwc.flag_pitch, 0u, 0u)
            : 0u;
        out_dwords[6] = nmv2_a8xx_tex_memobj_6(
            tex_line_offset_bits, pitchalign, params->mip_levels - 1u);
        out_dwords[7] = nmv2_a8xx_tex_memobj_7(array_pitch, 0u, min_slice_sz);
        out_dwords[8] = is_ubwc
            ? nmv2_a8xx_tex_memobj_8(ubwc.flag_layer_size, ubwc.flag_logw, ubwc.flag_logh)
            : 0u;
        const uint32_t min_lod_bits = ufixed_from_float(min_lod_clamp, 4u, 8u);
        out_dwords[9] = (min_lod_bits & 0xFFFu) << 19u;
    }
    return NM_EMIT_OK;
}

NmEmitStatus nm_a830_pack_sampler_descriptor(const NmA830SamplerDescParams *params,
                                             uint32_t out_dwords[16]) {
    if (!params || !out_dwords) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    std::memset(out_dwords, 0, sizeof(uint32_t) * 16u);
    const bool use_aniso = (params->max_anisotropy > 1u && !params->unnormalized_coords);
    enum nmv2_a6xx_tex_filter mag = NMV2_TEX_NEAREST;
    enum nmv2_a6xx_tex_filter min = NMV2_TEX_NEAREST;
    if (!map_tex_filter_a830(params->mag_filter, use_aniso, &mag) ||
        !map_tex_filter_a830(params->min_filter, use_aniso, &min)) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    const bool aniso_active = (mag == NMV2_TEX_ANISO || min == NMV2_TEX_ANISO);
    const uint32_t mip_linear = (params->mip_filter == NM_A740_MIP_LINEAR) ? 1u : 0u;
    const uint32_t mip_dis = (params->mip_filter == NM_A740_MIP_NONE) ? 1u : 0u;
    const enum nmv2_a6xx_fast_border_color fbc =
        (params->border_color == NM_A740_BORDER_OPAQUE_WHITE) ? NMV2_BORDER_COLOR_1_1_1_1 :
        (params->border_color == NM_A740_BORDER_OPAQUE_BLACK) ? NMV2_BORDER_COLOR_0_0_0_1 :
                                                                NMV2_BORDER_COLOR_0_0_0_0;

    /* Clamp LOD fields strictly to 12-bit 4.8 ufixed [0, 4095/256] and 13-bit s4.8 [-16, 4095/256]
     * (Mesa tu_sampler.cc:110-111); without clamping, 16.0f/FLT_MAX wraps to 0!
     * For MIP_NONE or unnormalized coordinates, clamp [min_lod, max_lod] to [0.0, 0.25]
     * (Snapintosh a8xx_sampler.c:91-93 & descriptors_a740.cpp:1234).
     */
    constexpr float kMaxLodU48 = 4095.0f / 256.0f;
    float lod_min = clamp_f32(params->lod_min_clamp, 0.0f, kMaxLodU48);
    float lod_max = clamp_f32(params->lod_max_clamp, 0.0f, kMaxLodU48);
    if (params->mip_filter == NM_A740_MIP_NONE || params->unnormalized_coords != 0u) {
        lod_min = 0.0f;
        lod_max = 0.25f;
    } else if (lod_max < lod_min) {
        lod_max = lod_min;
    }
    const float lod_bias = clamp_f32(params->lod_bias, -16.0f, kMaxLodU48);

    out_dwords[0] = nmv2_a8xx_tex_samp_0(
        mip_linear, mip_dis, mag, min,
        map_addr_mode_a830(params->addr_s),
        map_addr_mode_a830(params->addr_t),
        map_addr_mode_a830(params->addr_r),
        lod_bias,
        aniso_active ? map_aniso_a830(params->max_anisotropy) : NMV2_TEX_ANISO_1);
    out_dwords[1] = nmv2_a8xx_tex_samp_1(
        lod_max, lod_min,
        NMV2_REDUCTION_MODE_AVERAGE,
        params->compare_enable ? map_compare_a830(params->compare_func) : NMV2_FUNC_NEVER,
        params->chroma_linear ? 1u : 0u,
        0u,
        params->unnormalized_coords ? 1u : 0u);
    out_dwords[2] = nmv2_a8xx_tex_samp_2(1u, fbc, 0u);
    out_dwords[3] = nmv2_a8xx_tex_samp_3();
    return NM_EMIT_OK;
}

/* --- Drop-in nm_a740_* C ABI aliases for UniXNU-NativeMetal integration --- */
NmEmitStatus nm_a740_pack_buffer_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                            uint32_t out_dwords[16]) {
    return nm_a830_pack_buffer_descriptor(gpu_va, size_bytes, out_dwords);
}

NmEmitStatus nm_a740_pack_ubo_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                         uint32_t out_dwords[16]) {
    return nm_a830_pack_ubo_descriptor(gpu_va, size_bytes, out_dwords);
}

NmEmitStatus nm_a740_compute_linear_mip_layout(uint32_t width0, uint32_t height0,
                                               uint16_t pixel_format, uint32_t mip_levels,
                                               uint32_t array_layers,
                                               NmA740LinearMipLayout *out_layout) {
    return nm_a830_compute_linear_mip_layout(width0, height0, pixel_format, mip_levels,
                                             array_layers, out_layout);
}

NmEmitStatus nm_a740_compute_linear_mip_layout_ex(uint32_t width0, uint32_t height0,
                                                  uint16_t pixel_format, uint32_t mip_levels,
                                                  uint32_t array_layers, uint32_t pitch0_override,
                                                  NmA740LinearMipLayout *out_layout) {
    return nm_a830_compute_linear_mip_layout_ex(width0, height0, pixel_format, mip_levels,
                                                array_layers, pitch0_override, out_layout);
}

NmEmitStatus nm_a740_compute_ubwc4_layout(uint32_t width, uint32_t height,
                                          uint16_t pixel_format, uint32_t sample_count,
                                          uint32_t mip_levels, uint32_t layers,
                                          NmA740Ubwc4Layout *out_layout) {
    return nm_a830_compute_ubwc4_layout(width, height, pixel_format, sample_count,
                                        mip_levels, layers, out_layout);
}

NmEmitStatus nm_a740_validate_ubwc4_surface(uint64_t bo_va, uint64_t size_bytes,
                                            uint32_t check_size, uint32_t width,
                                            uint32_t height, uint32_t stride_bytes,
                                            uint16_t pixel_format, uint32_t sample_count,
                                            uint32_t mip_levels, uint32_t layers,
                                            NmA740Ubwc4Layout *out_layout) {
    return nm_a830_validate_ubwc4_surface(bo_va, size_bytes, check_size, width, height,
                                          stride_bytes, pixel_format, sample_count,
                                          mip_levels, layers, out_layout);
}

NmEmitStatus nm_a740_compute_tiled63_layout(uint32_t width, uint32_t height,
                                            uint16_t pixel_format, uint32_t sample_count,
                                            uint32_t layers, NmA740Tiled63Layout *out_layout) {
    return nm_a830_compute_tiled63_layout(width, height, pixel_format, sample_count,
                                          layers, out_layout);
}

NmEmitStatus nm_a740_validate_tiled63_surface(uint64_t bo_va, uint64_t size_bytes,
                                              uint32_t check_size, uint32_t width,
                                              uint32_t height, uint32_t stride_bytes,
                                              uint16_t pixel_format, uint32_t sample_count,
                                              uint32_t layers, NmA740Tiled63Layout *out_layout) {
    return nm_a830_validate_tiled63_surface(bo_va, size_bytes, check_size, width, height,
                                            stride_bytes, pixel_format, sample_count,
                                            layers, out_layout);
}

NmEmitStatus nm_a740_compute_d32s8_stencil_plane(uint32_t width, uint32_t height,
                                                 uint32_t depth_stride_bytes, uint32_t sample_count,
                                                 uint64_t *out_stencil_offset,
                                                 NmA740Tiled63Layout *out_stencil_layout) {
    return nm_a830_compute_d32s8_stencil_plane(width, height, depth_stride_bytes, sample_count,
                                               out_stencil_offset, out_stencil_layout);
}

NmEmitStatus nm_a740_pack_texture_descriptor(const NmA740TextureDescParams *params,
                                             uint32_t out_dwords[16]) {
    return nm_a830_pack_texture_descriptor(params, out_dwords);
}

NmEmitStatus nm_a740_pack_texture_descriptor_ex(const NmA740TextureDescParams *params,
                                                const uint8_t swizzle_rgba[4],
                                                float min_lod_clamp,
                                                uint32_t out_dwords[16]) {
    return nm_a830_pack_texture_descriptor_ex(params, swizzle_rgba, min_lod_clamp, out_dwords);
}

NmEmitStatus nm_a830_pack_null_texture_descriptor(uint32_t out_dwords[16]) {
    if (!out_dwords) {
        return NM_EMIT_ERR_INVALID_ARGUMENT;
    }
    std::memset(out_dwords, 0, sizeof(uint32_t) * 16u);
    // Gen8 A8XX_TEX_MEMOBJ DESC_BUFFER null descriptor (a8xx_descriptors.xml:44-70):
    // BASE=0, TYPE=TEX_BUFFER, STRUCTSIZETEXELS=1, NUM_ELEMENTS=0, FMT_8_8_8_8_UNORM,
    // SWAP=WZYX, A8XX shifted SWIZ_ZERO (1) x4 -> returns (0,0,0,0) & resinfo=0 with 0 memory reads.
    out_dwords[0] = pm4_a830_pack_memobj_buf_dw0(0ULL);
    out_dwords[1] = pm4_a830_pack_memobj_buf_dw1(0ULL, 1u);
    out_dwords[2] = 0u;
    out_dwords[3] = pm4_a830_pack_memobj_buf_dw3(
        PM4_A830_FMT_8_8_8_8_UNORM,
        static_cast<uint32_t>(NMV2_SWAP_WZYX),
        PM4_A830_SWIZ_ZERO, PM4_A830_SWIZ_ZERO,
        PM4_A830_SWIZ_ZERO, PM4_A830_SWIZ_ZERO);
    return NM_EMIT_OK;
}

NmEmitStatus nm_a740_pack_null_texture_descriptor(uint32_t out_dwords[16]) {
    return nm_a830_pack_null_texture_descriptor(out_dwords);
}

NmEmitStatus nm_a740_pack_sampler_descriptor(const NmA740SamplerDescParams *params,
                                             uint32_t out_dwords[16]) {
    return nm_a830_pack_sampler_descriptor(params, out_dwords);
}

} // extern "C"
