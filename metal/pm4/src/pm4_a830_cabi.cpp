/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 830 (Gen8, 0x44050001) C ABI bridge at the command_batch.h / pm4_a740_cabi.h seam.
 * Wraps W2's verified docs/native-metal-v2/pm4_a830/src/a830_pm4_encoder.c while enforcing
 * all Gen8 silicon invariants:
 *   - Explicit SP_GFX_BINDLESS_INVALIDATE (0xAB08) & SP_CS_BINDLESS_INVALIDATE (0xA9C0)
 *   - SP_{GFX,CS}_BINDLESS_BASE desc_size = 3 (64B)
 *   - sysmem_vpc_pos_buf_size = 65536 (PC_POS_BUF_GMEM_SIZE 0x9B17)
 *   - LRZ disabled (nolrz) & Concurrent Binning disabled (nocb) for Stages A-B
 *   - Scanout IOSurfaces forced TILE6_LINEAR; GpuPrivate RTs allow uncompressed TILE6_3
 *   - Zero a6xx/a7xx register header includes
 */

#include "a830_pm4/pm4_a830_cabi.h"
#include "a830_pm4/a830_typed_batch.hpp"
#include "a830_pm4/descriptors_a830.h"
#include "a830_pm4/gmem_a830.h"
#include "a830_pm4/layout_a830.h"
#include "a830_pm4/pm4_a830_regs_ext.h"

#define A830_PM4_NO_ADRENO_ALIASES 1
#include "a830_pm4/a830_contract.h"
#include "a830_pm4/a830_hw_regs.h"
#include "a830_pm4/a830_pm4_encoder.h"
#include "a830_pm4/a830_pvtmem.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

namespace {

constexpr uint32_t kDefaultMaxDwordsPerIb = 16384u;
constexpr uint32_t kDefaultMaxBosPerIb    = 120u;
constexpr uint32_t kDefaultMaxRelocsPerIb = 1024u;

/* fix15a 变更1 (A4 + B3a): `4 Carbon` reverted both `fix14` defaults - Case B (2 MiB off, WFI on)
 * stayed at GB7 10205, and dropping the pure-UAV `CP_WAIT_FOR_IDLE` / forcing `1x` depth-stencil to
 * SYSMEM cost WindowServer 120 Hz (33 FPS stalls, `-15%` GB7, BO requests 88 -> 549, Transient miss
 * 38 -> 112). Both behaviours are now fix13-by-default and strictly opt-in. The tables are pure
 * functions of the raw env values so the host suite can pin default / explicit / conflict. */
bool a830_env_switch_on(const char *v) { return v != nullptr && v[0] != '\0' && v[0] != '0'; }

bool a830_barrier_wfi_kept_from_env(const char *keep, const char *drop) {
    if (a830_env_switch_on(keep)) return true;    /* explicit KEEP always wins */
    if (a830_env_switch_on(drop)) return false;   /* the fix14 behaviour, opt-in only */
    return true;                                  /* fix15a default: emit WFI (fix13 parity) */
}

#ifdef A830_PM4_HOST_TEST
std::atomic<int> g_barrierWfiKept{-1}; /* -1 = unresolved (host tests mutate env) */

bool barrier_wfi_kept(void) {
    int v = g_barrierWfiKept.load(std::memory_order_acquire);
    if (v < 0) {
        v = a830_barrier_wfi_kept_from_env(std::getenv("NM_V2_A830_BARRIER_KEEP_WFI"),
                                           std::getenv("NM_V2_A830_BARRIER_DROP_WFI"))
            ? 1 : 0;
        g_barrierWfiKept.store(v, std::memory_order_release);
    }
    return v == 1;
}
#else
bool barrier_wfi_kept(void) {
    static const bool s_kept = a830_barrier_wfi_kept_from_env(
        std::getenv("NM_V2_A830_BARRIER_KEEP_WFI"),
        std::getenv("NM_V2_A830_BARRIER_DROP_WFI"));
    return s_kept;
}
#endif

struct FailSiteState {
    const char *file = nullptr;
    int line = 0;
    uint32_t cmd_index = 0u;
    uint32_t opcode = 0u;
    char detail[256]{};
};

/* Gen8 A830v2 verified defaults locked at compile time (GMEM_IB2=1, SDS=1,
 * PRUNE_MEMORYLESS=1, PVTMEM_2X=1, INDIRECT_MULTI=1). */

/* Cap thread_local retained buffers at 2 MiB (524,288 u32s) after rare oversized submits. */
static constexpr size_t kBorrowedMaxRetainedU32 = 524288u;
static constexpr uint32_t kInitialScratchDwords = 4096u; /* 16 KiB steady-state, 0 page-faults */

thread_local FailSiteState t_fail{};
thread_local std::vector<uint32_t> t_borrowed_words;
thread_local std::vector<A830IbSegmentDesc> t_borrowed_segs;
thread_local std::vector<A830ResourceToken> t_borrowed_bos;
thread_local std::vector<A830RelocEntry> t_borrowed_relocs;
thread_local std::vector<A830FenceDependency> t_borrowed_fences;
thread_local std::vector<uint32_t> t_borrowed_ib2_words;
thread_local std::vector<A830Pm4Ib2Patch> t_borrowed_ib2_patches;
thread_local bool t_borrowed_active = false;

#ifdef A830_PM4_HOST_TEST
std::atomic<uint64_t> g_gmem_emitted{0};
std::atomic<uint64_t> g_sysmem_emitted{0};
std::atomic<uint64_t> g_msaa_gmem_emitted{0};
std::atomic<uint64_t> g_fb_gmem_kept{0};
std::atomic<uint64_t> g_fb_sysmem_demoted{0};
struct A830FlexStats {
    std::atomic<uint64_t> gmem{0};
    std::atomic<uint64_t> sysmem{0};
    std::atomic<uint64_t> by_zero_draw{0};
    std::atomic<uint64_t> by_16x4{0};
    std::atomic<uint64_t> by_small_rt{0};
    std::atomic<uint64_t> by_load_low_draw{0};
    std::atomic<uint64_t> by_max_bins{0};
    std::atomic<uint64_t> by_replay_cap{0};
    std::atomic<uint64_t> by_ds_persist{0};
    std::atomic<uint64_t> by_plan_sysmem{0};
    std::atomic<uint64_t> by_ib_cap{0};
    std::atomic<uint64_t> by_plan_gmem{0};
};
A830FlexStats gFlexStats;
#define A830_PM4_STAT_INC(atom) ((atom).fetch_add(1ULL, std::memory_order_relaxed))
#else
#define A830_PM4_STAT_INC(atom) ((void)0)
#endif

static inline A830EmitStatus fail_at(A830EmitStatus st, const char *file, int line,
                                   uint32_t ci, uint32_t op, const char *msg) {
    t_fail.file = file;
    t_fail.line = line;
    t_fail.cmd_index = ci;
    t_fail.opcode = op;
    std::snprintf(t_fail.detail, sizeof(t_fail.detail), "%s (cmd=%u op=%u status=%d)",
                  msg ? msg : "emit_error", ci, op, static_cast<int>(st));
    return st;
}

static A830EmitStatus map_a830_status(a830_status_t st) {
    switch (st) {
        case A830_OK:               return A830_EMIT_OK;
        case A830_ERR_CAPACITY:     return A830_EMIT_ERR_OUT_OF_CAPACITY;
        case A830_ERR_UNSUPPORTED:  return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
        case A830_ERR_OOM:          return A830_EMIT_ERR_BOUNDS_OVERFLOW;
        case A830_ERR_INVALID_ARG:
        default:                    return A830_EMIT_ERR_INVALID_ARGUMENT;
    }
}

static bool map_nm_to_a830_pixel_format(uint16_t a830_fmt, a830_pixel_format_t *out) {
    if (!out) return false;
    switch (a830_fmt) {
        case A830_CB_FMT_A8_UNORM:               *out = A830_FMT_A8_UNORM; return true;
        case A830_CB_FMT_R8_UNORM:               *out = A830_FMT_R8_UNORM; return true;
        case A830_CB_FMT_R8_SNORM:               *out = A830_FMT_R8_SNORM; return true;
        case A830_CB_FMT_R8_UINT:                *out = A830_FMT_R8_UINT; return true;
        case A830_CB_FMT_R8_SINT:                *out = A830_FMT_R8_SINT; return true;
        case A830_CB_FMT_R16_UNORM:              *out = A830_FMT_R16_UNORM; return true;
        case A830_CB_FMT_R16_SNORM:              *out = A830_FMT_R16_SNORM; return true;
        case A830_CB_FMT_R16_UINT:               *out = A830_FMT_R16_UINT; return true;
        case A830_CB_FMT_R16_SINT:               *out = A830_FMT_R16_SINT; return true;
        case A830_CB_FMT_R16_FLOAT:              *out = A830_FMT_R16_FLOAT; return true;
        case A830_CB_FMT_RG8_UNORM:              *out = A830_FMT_RG8_UNORM; return true;
        case A830_CB_FMT_RG8_SNORM:              *out = A830_FMT_RG8_SNORM; return true;
        case A830_CB_FMT_RG8_UINT:               *out = A830_FMT_RG8_UINT; return true;
        case A830_CB_FMT_RG8_SINT:               *out = A830_FMT_RG8_SINT; return true;
        case A830_CB_FMT_B5G6R5_UNORM:           *out = A830_FMT_B5G6R5_UNORM; return true;
        case A830_CB_FMT_A1BGR5_UNORM:           *out = A830_FMT_A1BGR5_UNORM; return true;
        case A830_CB_FMT_ABGR4_UNORM:            *out = A830_FMT_ABGR4_UNORM; return true;
        case A830_CB_FMT_BGR5A1_UNORM:           *out = A830_FMT_BGR5A1_UNORM; return true;
        case A830_CB_FMT_R32_UINT:               *out = A830_FMT_R32_UINT; return true;
        case A830_CB_FMT_R32_SINT:               *out = A830_FMT_R32_SINT; return true;
        case A830_CB_FMT_R32_FLOAT:              *out = A830_FMT_R32_FLOAT; return true;
        case A830_CB_FMT_RG16_UNORM:             *out = A830_FMT_RG16_UNORM; return true;
        case A830_CB_FMT_RG16_SNORM:             *out = A830_FMT_RG16_SNORM; return true;
        case A830_CB_FMT_RG16_UINT:              *out = A830_FMT_RG16_UINT; return true;
        case A830_CB_FMT_RG16_SINT:              *out = A830_FMT_RG16_SINT; return true;
        case A830_CB_FMT_RG16_FLOAT:             *out = A830_FMT_RG16_FLOAT; return true;
        case A830_CB_FMT_RGBA8_UNORM:            *out = A830_FMT_RGBA8_UNORM; return true;
        case A830_CB_FMT_RGBA8_UNORM_SRGB:       *out = A830_FMT_RGBA8_SRGB; return true;
        case A830_CB_FMT_RGBA8_SNORM:            *out = A830_FMT_RGBA8_SNORM; return true;
        case A830_CB_FMT_RGBA8_UINT:             *out = A830_FMT_RGBA8_UINT; return true;
        case A830_CB_FMT_RGBA8_SINT:             *out = A830_FMT_RGBA8_SINT; return true;
        case A830_CB_FMT_BGRA8_UNORM:            *out = A830_FMT_BGRA8_UNORM; return true;
        case A830_CB_FMT_BGRA8_UNORM_SRGB:       *out = A830_FMT_BGRA8_SRGB; return true;
        case A830_CB_FMT_RGB10A2_UNORM:          *out = A830_FMT_RGB10A2_UNORM; return true;
        case A830_CB_FMT_RGB10A2_UINT:           *out = A830_FMT_RGB10A2_UINT; return true;
        case A830_CB_FMT_RG11B10_FLOAT:          *out = A830_FMT_RG11B10_FLOAT; return true;
        case A830_CB_FMT_BGR10A2_UNORM:          *out = A830_FMT_BGR10A2_UNORM; return true;
        case A830_CB_FMT_RG32_UINT:              *out = A830_FMT_RG32_UINT; return true;
        case A830_CB_FMT_RG32_SINT:              *out = A830_FMT_RG32_SINT; return true;
        case A830_CB_FMT_RG32_FLOAT:             *out = A830_FMT_RG32_FLOAT; return true;
        case A830_CB_FMT_RGBA16_UNORM:           *out = A830_FMT_RGBA16_UNORM; return true;
        case A830_CB_FMT_RGBA16_SNORM:           *out = A830_FMT_RGBA16_SNORM; return true;
        case A830_CB_FMT_RGBA16_UINT:            *out = A830_FMT_RGBA16_UINT; return true;
        case A830_CB_FMT_RGBA16_SINT:            *out = A830_FMT_RGBA16_SINT; return true;
        case A830_CB_FMT_RGBA16_FLOAT:           *out = A830_FMT_RGBA16_FLOAT; return true;
        case A830_CB_FMT_RGBA32_UINT:            *out = A830_FMT_RGBA32_UINT; return true;
        case A830_CB_FMT_RGBA32_SINT:            *out = A830_FMT_RGBA32_SINT; return true;
        case A830_CB_FMT_RGBA32_FLOAT:           *out = A830_FMT_RGBA32_FLOAT; return true;
        case A830_CB_FMT_DEPTH16_UNORM:          *out = A830_FMT_DEPTH16_UNORM; return true;
        case A830_CB_FMT_DEPTH32_FLOAT:          *out = A830_FMT_DEPTH32_FLOAT; return true;
        case A830_CB_FMT_STENCIL8:               *out = A830_FMT_STENCIL8; return true;
        case A830_CB_FMT_DEPTH32_FLOAT_STENCIL8: *out = A830_FMT_DEPTH32_STENCIL8; return true;
        default:                            return false;
    }
}

/* fix12 Q1: B2T/T2B block-compressed raw-block aliasing + raw-bitwidth alias for
 * unsupported (renderable-restricted) non-compressed formats. Compressed formats are
 * copied as block-sized RG32_UINT (8B block) / RGBA32_UINT (16B block) pixel aliases. */
static bool resolve_b2t_copy_format(uint16_t a830_fmt, a830_pixel_format_t *out_pf,
                                    uint32_t *out_bw, uint32_t *out_bh, uint32_t *out_block_bytes) {
    if (!out_pf || !out_bw || !out_bh || !out_block_bytes) return false;
    uint32_t bw = 1u, bh = 1u, bb = 0u;
    a830_pixel_format_t pf = A830_FMT_INVALID;
    switch (a830_fmt) {
    /* 8-byte blocks (4x4) -> RG32_UINT alias */
    case A830_CB_FMT_BC1_RGBA:
    case A830_CB_FMT_BC1_RGBA_SRGB:
    case A830_CB_FMT_BC4_R_UNORM:
    case A830_CB_FMT_BC4_R_SNORM:
    case A830_CB_FMT_EAC_R11_UNORM:
    case A830_CB_FMT_EAC_R11_SNORM:
    case A830_CB_FMT_ETC2_RGB8:
    case A830_CB_FMT_ETC2_RGB8_SRGB:
    case A830_CB_FMT_ETC2_RGB8A1:
    case A830_CB_FMT_ETC2_RGB8A1_SRGB:
        bw = 4u; bh = 4u; bb = 8u; pf = A830_FMT_RG32_UINT; break;
    /* 16-byte blocks (4x4) -> RGBA32_UINT alias */
    case A830_CB_FMT_BC2_RGBA:
    case A830_CB_FMT_BC2_RGBA_SRGB:
    case A830_CB_FMT_BC3_RGBA:
    case A830_CB_FMT_BC3_RGBA_SRGB:
    case A830_CB_FMT_BC5_RG_UNORM:
    case A830_CB_FMT_BC5_RG_SNORM:
    case A830_CB_FMT_BC6H_RGB_FLOAT:
    case A830_CB_FMT_BC6H_RGB_UFLOAT:
    case A830_CB_FMT_BC7_RGBA_UNORM:
    case A830_CB_FMT_BC7_RGBA_UNORM_SRGB:
    case A830_CB_FMT_EAC_RG11_UNORM:
    case A830_CB_FMT_EAC_RG11_SNORM:
    case A830_CB_FMT_EAC_RGBA8:
    case A830_CB_FMT_EAC_RGBA8_SRGB:
        bw = 4u; bh = 4u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    /* ASTC: all 16-byte blocks, per-footprint block width/height (sRGB/LDR/HDR) -> RGBA32_UINT alias */
    case A830_CB_FMT_ASTC_4X4_SRGB:   case A830_CB_FMT_ASTC_4X4_LDR:   case A830_CB_FMT_ASTC_4X4_HDR:
        bw = 4u; bh = 4u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_5X4_SRGB:   case A830_CB_FMT_ASTC_5X4_LDR:   case A830_CB_FMT_ASTC_5X4_HDR:
        bw = 5u; bh = 4u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_5X5_SRGB:   case A830_CB_FMT_ASTC_5X5_LDR:   case A830_CB_FMT_ASTC_5X5_HDR:
        bw = 5u; bh = 5u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_6X5_SRGB:   case A830_CB_FMT_ASTC_6X5_LDR:   case A830_CB_FMT_ASTC_6X5_HDR:
        bw = 6u; bh = 5u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_6X6_SRGB:   case A830_CB_FMT_ASTC_6X6_LDR:   case A830_CB_FMT_ASTC_6X6_HDR:
        bw = 6u; bh = 6u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_8X5_SRGB:   case A830_CB_FMT_ASTC_8X5_LDR:   case A830_CB_FMT_ASTC_8X5_HDR:
        bw = 8u; bh = 5u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_8X6_SRGB:   case A830_CB_FMT_ASTC_8X6_LDR:   case A830_CB_FMT_ASTC_8X6_HDR:
        bw = 8u; bh = 6u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_8X8_SRGB:   case A830_CB_FMT_ASTC_8X8_LDR:   case A830_CB_FMT_ASTC_8X8_HDR:
        bw = 8u; bh = 8u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_10X5_SRGB:  case A830_CB_FMT_ASTC_10X5_LDR:  case A830_CB_FMT_ASTC_10X5_HDR:
        bw = 10u; bh = 5u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_10X6_SRGB:  case A830_CB_FMT_ASTC_10X6_LDR:  case A830_CB_FMT_ASTC_10X6_HDR:
        bw = 10u; bh = 6u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_10X8_SRGB:  case A830_CB_FMT_ASTC_10X8_LDR:  case A830_CB_FMT_ASTC_10X8_HDR:
        bw = 10u; bh = 8u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_10X10_SRGB: case A830_CB_FMT_ASTC_10X10_LDR: case A830_CB_FMT_ASTC_10X10_HDR:
        bw = 10u; bh = 10u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_12X10_SRGB: case A830_CB_FMT_ASTC_12X10_LDR: case A830_CB_FMT_ASTC_12X10_HDR:
        bw = 12u; bh = 10u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    case A830_CB_FMT_ASTC_12X12_SRGB: case A830_CB_FMT_ASTC_12X12_LDR: case A830_CB_FMT_ASTC_12X12_HDR:
        bw = 12u; bh = 12u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
    /* 1-byte raw alias -> R8_UINT */
    case A830_CB_FMT_R8_UNORM_SRGB:
    case A830_CB_FMT_STENCIL8:
        bw = 1u; bh = 1u; bb = 1u; pf = A830_FMT_R8_UINT; break;
    /* 2-byte raw alias -> R16_UINT */
    case A830_CB_FMT_RG8_UNORM_SRGB:
    case A830_CB_FMT_B5G6R5_UNORM:
    case A830_CB_FMT_A1BGR5_UNORM:
    case A830_CB_FMT_ABGR4_UNORM:
    case A830_CB_FMT_BGR5A1_UNORM:
    case A830_CB_FMT_DEPTH16_UNORM:
        bw = 1u; bh = 1u; bb = 2u; pf = A830_FMT_R16_UINT; break;
    /* 4-byte raw alias -> R32_UINT */
    case A830_CB_FMT_RGBA8_UNORM_SRGB:
    case A830_CB_FMT_BGRA8_UNORM_SRGB:
    case A830_CB_FMT_RGB10A2_UNORM:
    case A830_CB_FMT_RGB10A2_UINT:
    case A830_CB_FMT_BGR10A2_UNORM:
    case A830_CB_FMT_RGB9E5_FLOAT:
    case A830_CB_FMT_RG11B10_FLOAT:
    case A830_CB_FMT_DEPTH32_FLOAT:
        bw = 1u; bh = 1u; bb = 4u; pf = A830_FMT_R32_UINT; break;
    default:
        return false;
    }
    *out_pf = pf;
    *out_bw = bw;
    *out_bh = bh;
    *out_block_bytes = bb;
    return true;
}

static a830_primitive_type_t map_prim_type(uint32_t pt) {
    switch (pt) {
        case A830_CB_PRIM_POINT_LIST:     return A830_PRIM_POINT;
        case A830_CB_PRIM_LINE_LIST:      return A830_PRIM_LINE;
        case A830_CB_PRIM_LINE_STRIP:     return A830_PRIM_LINE_STRIP;
        case A830_CB_PRIM_TRIANGLE_STRIP: return A830_PRIM_TRIANGLE_STRIP;
        case A830_CB_PRIM_TRIANGLE_LIST:
        default:                     return A830_PRIM_TRIANGLE;
    }
}

static a830_cull_mode_t map_cull_mode(uint32_t cm) {
    switch (cm) {
        case A830_CB_CULL_FRONT: return A830_CULL_FRONT;
        case A830_CB_CULL_BACK:  return A830_CULL_BACK;
        default:            return A830_CULL_NONE;
    }
}

static a830_blend_factor_t map_blend_factor(uint32_t bf) {
    if (bf <= A830_CB_BLEND_ONE_MINUS_SRC1_ALPHA) {
        return static_cast<a830_blend_factor_t>(bf);
    }
    return A830_BLEND_ONE;
}

static a830_blend_op_t map_blend_op(uint32_t op) {
    if (op <= A830_CB_BLEND_OP_MAX) {
        return static_cast<a830_blend_op_t>(op);
    }
    return A830_BLEND_OP_ADD;
}

static a830_compare_func_t map_cmp_func(uint32_t fn) {
    if (fn <= A830_CB_COMPARE_ALWAYS) {
        return static_cast<a830_compare_func_t>(fn);
    }
    return A830_COMPARE_ALWAYS;
}

/* MAPS-B1: the payload's stencil ops are already 0..7 (objc a830_v2_map_stencil_op); clamp
 * defensively like the a740 mapper, then cast (pm4-a740 sysmem_3d.cpp:3490-3495). */
static a830_stencil_op_t map_stencil_op_a830(uint32_t op) {
    return (op <= static_cast<uint32_t>(A830_STENCIL_DEC_WRAP))
               ? static_cast<a830_stencil_op_t>(op)
               : A830_STENCIL_KEEP;
}

static const A830ResourceDescriptor *find_resource_by_va(const A830ResourceDescriptor *res,
                                                       uint32_t res_count,
                                                       uint64_t va) {
    if (!res || va == 0ULL) return nullptr;
    for (uint32_t i = 0u; i < res_count; ++i) {
        const uint64_t lo = res[i].gpu_addr.va;
        const uint64_t sz = res[i].gpu_addr.size_bytes;
        if (lo != 0ULL && va >= lo && (sz == 0ULL || va < lo + sz)) {
            return &res[i];
        }
    }
    return nullptr;
}

static a830_status_t emit_gen8_silicon_invariants(a830_pm4_stream_t *stream) {
    a830_status_t st;
    /* sysmem_vpc_pos_buf_size = 65536 (Mesa freedreno_devices.py a8xx_base) */
    st = a830_pm4_emit_reg(stream, PM4_A830_REG_PC_POS_BUF_GMEM_SIZE,
                           PM4_A830_SYSMEM_VPC_POS_BUF_SIZE);
    if (st != A830_OK) return st;

    /* Stages A-B: disable concurrent binning (nocb) and hardware LRZ (nolrz) */
    st = a830_pm4_emit_reg(stream, A830_REG_PC_MODE_CNTL, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_GRAS_LRZ_CNTL, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_GRAS_LRZ_DEPTH_BUFFER_INFO, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_RB_LRZ_CNTL, 0u);
    if (st != A830_OK) return st;

    const uint32_t vis_override = 1u;
    st = a830_pm4_emit_pkt7(stream, A830_CP_SET_VISIBILITY_OVERRIDE, &vis_override, 1u);
    if (st != A830_OK) return st;

    /* Gen8 requires explicit SP_GFX/CS_BINDLESS_INVALIDATE (removed from SP_UPDATE_CNTL) */
    st = a830_pm4_emit_reg(stream, PM4_A830_REG_SP_GFX_BINDLESS_INVALIDATE,
                           PM4_A830_BINDLESS_INVALIDATE_ALL_SLOTS);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, PM4_A830_REG_SP_CS_BINDLESS_INVALIDATE,
                           PM4_A830_BINDLESS_INVALIDATE_ALL_SLOTS);
    if (st != A830_OK) return st;
    /* No RB_CCU_CNTL / RB_CCU_CACHE_CNTL write here (only static context registers), and the
     * preamble's post-RB_CCU_CACHE_CNTL WFI (a830_pm4_encoder.c:2213) just drained CCU/VPC writes.
     * Per Mesa tu_cmd_buffer.cc:796-817 only RB_CCU_CNTL changes need a dedicated WFI; emit 0 WFI here. */
    return a830_pm4_emit_reg(stream, PM4_A830_REG_SP_UPDATE_CNTL, PM4_A830_SP_UPDATE_ALL);
}

static a830_status_t emit_bindless_slot_a830(a830_pm4_stream_t *stream,
                                             bool is_compute,
                                             uint32_t slot,
                                             uint64_t va) {
    if (slot >= 8u) return A830_ERR_INVALID_ARG;
    if (va != 0ULL && (va & 0x3FULL) != 0ULL) return A830_ERR_INVALID_ARG;
    const uint64_t encoded = (va != 0ULL)
        ? pm4_a830_pack_bindless_base_desc(va, PM4_A830_BINDLESS_DESC_64B)
        : 0ULL;
    const uint32_t base_reg = is_compute
        ? PM4_A830_REG_SP_CS_BINDLESS_BASE(slot)
        : PM4_A830_REG_SP_GFX_BINDLESS_BASE(slot);
    const uint32_t inv_reg = is_compute
        ? PM4_A830_REG_SP_CS_BINDLESS_INVALIDATE
        : PM4_A830_REG_SP_GFX_BINDLESS_INVALIDATE;

    /* Gen8 (a6xx.xml:4932-4949): SP_UPDATE_CNTL only clears pending CP_LOAD_STATE6 loads
     * (VS..CS_STATE bits [5:0]). Bindless invalidation moved exclusively to
     * SP_{CS,GFX}_BINDLESS_INVALIDATE; writing SP_UPDATE_CNTL here would wipe pending
     * ST6_CONSTANTS / ST6_UBO loads queued before dispatch!
     */
    a830_status_t st = a830_pm4_emit_reg64(stream, base_reg, encoded);
    if (st != A830_OK) return st;
    return a830_pm4_emit_reg(stream, inv_reg, 1u);
}

static a830_status_t emit_load_state6_constants(a830_pm4_stream_t *stream,
                                               uint32_t stage,
                                               uint32_t dst_off_vec4,
                                               const uint8_t *bytes,
                                               uint32_t byte_len) {
    if (byte_len == 0u || !bytes) return A830_OK;
    const uint32_t vec4s = (byte_len + 15u) / 16u;
    if (dst_off_vec4 >= 512u || vec4s > 512u || dst_off_vec4 + vec4s > 512u) {
        return A830_ERR_INVALID_ARG;
    }
    const uint32_t dwords = vec4s * 4u;
    const uint32_t body_cnt = 3u + dwords;
    const enum a830_a6xx_state_block blk =
        (stage == 5u) ? A830_SB6_CS_SHADER :
        (stage == 4u) ? A830_SB6_FS_SHADER : A830_SB6_VS_SHADER;
    const uint32_t pkt_op =
        (stage == 4u || stage == 5u) ? A830_CP_LOAD_STATE6_FRAG : A830_CP_LOAD_STATE6_GEOM;
    if (!stream || !stream->words) return A830_ERR_INVALID_ARG;
    if (1u + body_cnt > stream->word_capacity ||
        stream->word_count > stream->word_capacity - (1u + body_cnt)) {
        return A830_ERR_CAPACITY;
    }
    uint32_t hdr = 0u;
    if (!a830_pm4_type7_header(pkt_op, body_cnt, &hdr)) {
        return A830_ERR_INVALID_ARG;
    }
    uint32_t *dst = stream->words + stream->word_count;
    dst[0] = hdr;
    dst[1] = a830_gen8_load_state6_0(dst_off_vec4, A830_ST6_CONSTANTS, A830_SS6_DIRECT, blk, vec4s);
    dst[2] = 0u;
    dst[3] = 0u;
    dst[3u + dwords] = 0u; /* zero trailing partial vec4 tail before memcpy */
    std::memcpy(&dst[4], bytes, byte_len);
    stream->word_count += 1u + body_cnt;
    return A830_OK;
}

static a830_status_t emit_load_state6_constants_indirect(a830_pm4_stream_t *stream,
                                                        uint32_t stage,
                                                        uint32_t dst_off_vec4,
                                                        uint64_t src_va,
                                                        uint32_t num_vec4s) {
    if (num_vec4s == 0u) return A830_OK;
    if (src_va == 0ULL || (src_va & 0x3FULL) != 0ULL ||
        (dst_off_vec4 & 3u) != 0u || (num_vec4s & 3u) != 0u ||
        dst_off_vec4 >= 512u || num_vec4s > 512u || dst_off_vec4 + num_vec4s > 512u) {
        return A830_ERR_INVALID_ARG;
    }
    const enum a830_a6xx_state_block blk =
        (stage == 5u) ? A830_SB6_CS_SHADER :
        (stage == 4u) ? A830_SB6_FS_SHADER : A830_SB6_VS_SHADER;
    const uint32_t pkt_op =
        (stage == 4u || stage == 5u) ? A830_CP_LOAD_STATE6_FRAG : A830_CP_LOAD_STATE6_GEOM;
    uint32_t pkt[3] = {
        a830_gen8_load_state6_0(dst_off_vec4, A830_ST6_CONSTANTS, A830_SS6_INDIRECT, blk, num_vec4s),
        static_cast<uint32_t>(src_va & 0xFFFFFFFFULL),
        static_cast<uint32_t>(src_va >> 32u),
    };
    return a830_pm4_emit_pkt7(stream, pkt_op, pkt, 3u);
}

static a830_status_t emit_load_state6_ubo(a830_pm4_stream_t *stream,
                                         uint32_t stage,
                                         uint32_t ubo_idx,
                                         uint64_t ubo_va,
                                         uint64_t ubo_bytes) {
    if (ubo_idx >= 16u || ubo_va == 0ULL || ubo_bytes == 0ULL || (ubo_va & 0xFULL) != 0ULL) {
        return A830_ERR_INVALID_ARG;
    }
    const enum a830_a6xx_state_block blk =
        (stage == 5u) ? A830_SB6_CS_SHADER :
        (stage == 4u) ? A830_SB6_FS_SHADER : A830_SB6_VS_SHADER;
    const uint32_t pkt_op =
        (stage == 4u || stage == 5u) ? A830_CP_LOAD_STATE6_FRAG : A830_CP_LOAD_STATE6_GEOM;
    const uint32_t vec4s = static_cast<uint32_t>(std::min<uint64_t>((ubo_bytes + 15ULL) / 16ULL, 0x7FFFULL));
    uint32_t pkt[5]{};
    pkt[0] = a830_gen8_load_state6_0(ubo_idx, A830_ST6_UBO, A830_SS6_DIRECT, blk, 1u);
    pkt[3] = pm4_a830_pack_ubo_dw0(ubo_va);
    pkt[4] = pm4_a830_pack_ubo_dw1(ubo_va, vec4s);
    return a830_pm4_emit_pkt7(stream, pkt_op, pkt, 5u);
}

static a830_status_t emit_mem_write_u32(a830_pm4_stream_t *stream,
                                        uint64_t dst_va,
                                        uint64_t size_bytes,
                                        uint32_t fill_dw) {
    if (dst_va == 0ULL || (dst_va & 3ULL) != 0ULL || size_bytes == 0ULL || (size_bytes & 3ULL) != 0ULL) {
        return A830_ERR_INVALID_ARG;
    }
    const uint64_t total_dw = size_bytes / 4ULL;
    uint64_t written = 0ULL;
    uint32_t pkt[2 + 64]{};
    while (written < total_dw) {
        const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(total_dw - written, 64ULL));
        const uint64_t cur = dst_va + written * 4ULL;
        pkt[0] = static_cast<uint32_t>(cur & 0xFFFFFFFFULL);
        pkt[1] = static_cast<uint32_t>(cur >> 32u);
        for (uint32_t k = 0u; k < chunk; ++k) pkt[2u + k] = fill_dw;
        a830_status_t st = a830_pm4_emit_pkt7(stream, A830_CP_MEM_WRITE, pkt, 2u + chunk);
        if (st != A830_OK) return st;
        written += chunk;
    }
    return A830_OK;
}

static bool populate_surface_ubwc_fields(uint16_t a830_fmt,
                                         uint16_t layout,
                                         a830_surface_desc_t *surf) {
    if (!surf || layout != A830_LAYOUT_UBWC_4 || !surf->bo || surf->bo->iova == 0ULL) {
        return true;
    }
    A830Ubwc4Layout ul{};
    const A830EmitStatus ust = a830_validate_ubwc4_surface(
        surf->bo->iova + surf->offset,
        surf->bo->size,
        (surf->bo->size != 0ULL) ? 1u : 0u,
        surf->width,
        surf->height,
        surf->stride_bytes,
        a830_fmt,
        surf->sample_count ? surf->sample_count : 1u,
        surf->mip_levels ? surf->mip_levels : 1u,
        surf->array_layers ? surf->array_layers : 1u,
        &ul);
    if (ust != A830_EMIT_OK) {
        return false;
    }
    surf->tiled                 = 1u;
    surf->ubwc                  = 1u;
    surf->stride_bytes          = ul.pixel_pitch;
    surf->ubwc_flag_pitch       = ul.flag_pitch;
    surf->ubwc_flag_array_pitch = ul.flag_layer_size;
    surf->ubwc_pixel_offset     = ul.pixel_offset;
    return true;
}

static void populate_surface_from_att(const A830RenderPassAttachmentDesc &att,
                                      uint32_t sample_count,
                                      const A830ResourceDescriptor *resources,
                                      uint32_t res_count,
                                      a830_bo_t *out_bo,
                                      a830_surface_desc_t *out_surf) {
    std::memset(out_bo, 0, sizeof(*out_bo));
    std::memset(out_surf, 0, sizeof(*out_surf));
    out_bo->handle = (att.va != 0ULL) ? 1ULL : 0ULL;
    out_bo->iova = att.va;
    out_bo->size = att.size_bytes;

    a830_pixel_format_t pf =
        (att.pixel_format == A830_CB_FMT_NONE) ? A830_FMT_INVALID : A830_FMT_RGBA8_UNORM;
    (void)map_nm_to_a830_pixel_format(att.pixel_format, &pf);

    /* Derive tiling & UBWC strictly from the attachment's real layout, never a scanout label. */
    const bool is_ubwc = (att.layout == A830_LAYOUT_UBWC_4);
    const uint32_t tiled = (att.layout == A830_LAYOUT_TILED_6_3 || is_ubwc) ? 1u : 0u;

    out_surf->bo = (att.va != 0ULL) ? out_bo : nullptr;
    out_surf->offset = 0ULL;
    out_surf->width = att.width;
    out_surf->height = att.height;
    out_surf->depth = 1u;
    out_surf->stride_bytes = att.stride_bytes;
    out_surf->format = pf;
    out_surf->sample_count = sample_count ? sample_count : 1u;
    out_surf->mip_levels = 1u;
    out_surf->array_layers = 1u;
    out_surf->tiled = tiled;
    if (is_ubwc && out_surf->bo != nullptr) {
        (void)populate_surface_ubwc_fields(att.pixel_format, att.layout, out_surf);
    }
}

static void fill_shader_from_render_payload(const A830RenderPipelinePayload &pl,
                                            const A830RenderPipelineExt2Payload *ext2,
                                            a830_ir3_shader_t *out_vs,
                                            a830_ir3_shader_t *out_fs) {
    std::memset(out_vs, 0, sizeof(*out_vs));
    std::memset(out_fs, 0, sizeof(*out_fs));

    out_vs->chip_id = PM4_A830_CHIP_ID;
    out_vs->gen = 8u;
    out_vs->stage = A830_STAGE_VERTEX;
    out_vs->instrlen = pl.vs_instrlen ? pl.vs_instrlen : 1u;
    out_vs->constlen_vec4 = pl.vs_constlen_vec4s;
    out_vs->max_full_reg = static_cast<int32_t>(pl.vs_full_regs) - 1;
    out_vs->max_half_reg = static_cast<int32_t>(pl.vs_half_regs) - 1;
    out_vs->branchstack = pl.vs_branchstack;
    out_vs->double_threadsize = false; /* A830: supports_double_threadsize = false */
    out_vs->subgroup_size = 64u;
    out_vs->merged_regs = true; /* fix6 B1: A7xx/A8xx mergedregs=true always (bit 0 of vs_flags is earlypreamble) */
    out_vs->early_preamble = false;
    out_vs->writes_pos = true;
    out_vs->uses_bindless = true;
    out_vs->output_count = std::min<uint32_t>(pl.vs_out_count + 1u, A830_MAX_IO);
    out_vs->outputs[0].slot = A830_IR3_VARYING_SLOT_POS;
    out_vs->outputs[0].regid = static_cast<uint32_t>(pl.vs_out_reg[0] & 0xFFu);
    out_vs->outputs[0].inloc = static_cast<uint32_t>(pl.pos_loc & 0xFFu);
    out_vs->outputs[0].compmask = 0xFu;
    uint32_t vs_in = 0u;
    if ((pl.vfd_vertex_regid & 0xFFu) != 0xFCu) {
        out_vs->inputs[vs_in].slot = A830_IR3_SYSVAL_VERTEX_ID;
        out_vs->inputs[vs_in].sysval = true;
        out_vs->inputs[vs_in].regid = static_cast<uint32_t>(pl.vfd_vertex_regid & 0xFFu);
        ++vs_in;
    }
    if ((pl.vfd_instance_regid & 0xFFu) != 0xFCu) {
        out_vs->inputs[vs_in].slot = A830_IR3_SYSVAL_INSTANCE_ID;
        out_vs->inputs[vs_in].sysval = true;
        out_vs->inputs[vs_in].regid = static_cast<uint32_t>(pl.vfd_instance_regid & 0xFFu);
        ++vs_in;
    }
    out_vs->input_count = vs_in;
    if (ext2) {
        out_vs->driver_params_vec4_offset = ext2->vs_driver_param_offset_vec4;
        out_vs->driver_params_words = ext2->vs_driver_param_dwords;
        out_vs->pvtmem_size = ext2->vs_pvtmem_size_per_item;
    }

    out_fs->chip_id = PM4_A830_CHIP_ID;
    out_fs->gen = 8u;
    out_fs->stage = A830_STAGE_FRAGMENT;
    out_fs->instrlen = pl.fs_instrlen ? pl.fs_instrlen : 1u;
    out_fs->constlen_vec4 = pl.fs_constlen_vec4s;
    out_fs->max_full_reg = static_cast<int32_t>(pl.fs_full_regs) - 1;
    out_fs->max_half_reg = static_cast<int32_t>(pl.fs_half_regs) - 1;
    out_fs->branchstack = pl.fs_branchstack;
    out_fs->double_threadsize = false; /* Force THREAD64 per A840/A830 trace */
    out_fs->subgroup_size = 64u;
    out_fs->merged_regs = true; /* fix6 B1: A7xx/A8xx mergedregs=true always */
    out_fs->early_preamble = false;
    out_fs->uses_bindless = true;
    out_fs->fb_fetch_mask = static_cast<uint8_t>((pl.fs_flags >> 8u) & 0xFFu);
    out_fs->uses_fb_fetch = (out_fs->fb_fetch_mask != 0u);
    out_fs->per_sample_shading = false;
    out_fs->total_in = pl.num_nonpos_var;
    out_fs->output_count = 1u;
    out_fs->outputs[0].slot = A830_IR3_FRAG_RESULT_DATA0;
    out_fs->outputs[0].regid = static_cast<uint32_t>(pl.ps_output_regid & 0xFFu);
    out_fs->outputs[0].half_precision = ((pl.fs_flags & (1u << 2u)) != 0u);
    if (ext2) {
        out_fs->pvtmem_size = ext2->fs_pvtmem_size_per_item;
    }
}

struct StageConstShadow {
    uint32_t dwords[512u * 4u]{};
    uint64_t valid_bitmap[8]{};
    uint64_t block_indirect_va[128]{};
    uint32_t max_vec4 = 0u;
};

static inline void reset_stage_const_shadow(StageConstShadow &sc) {
    if (sc.max_vec4 != 0u) {
        const uint32_t lim = std::min<uint32_t>(sc.max_vec4, 512u);
        const uint32_t bm_words = (lim + 63u) >> 6u;
        const uint32_t blk_words = (lim + 3u) >> 2u;
        std::memset(sc.valid_bitmap, 0, static_cast<size_t>(bm_words) * sizeof(uint64_t));
        std::memset(sc.block_indirect_va, 0, static_cast<size_t>(blk_words) * sizeof(uint64_t));
        sc.max_vec4 = 0u;
    }
}

struct GfxStateShadow {
    uint64_t bl_va[8]{};
    uint8_t bl_dirty_mask = 0u;
    StageConstShadow vs_const{};
    StageConstShadow fs_const{};
    uint16_t vs_ubo_mask = 0u;
    uint32_t vs_ubo_desc[16][2]{};
    uint16_t fs_ubo_mask = 0u;
    uint32_t fs_ubo_desc[16][2]{};
};

struct PassFbFetchInfo {
    bool active = false;
    uint32_t color_count = 0u;
    uint32_t valid_mask = 0u;
    uint32_t ib2_base_off = UINT32_MAX;
    uint64_t indirect_iova = 0ULL;
    uint32_t tex_desc[8][16]{};
};

static bool is_dual_src_blend_factor_a830(uint32_t bf) {
    return bf == A830_CB_BLEND_SRC1_COLOR || bf == A830_CB_BLEND_ONE_MINUS_SRC1_COLOR ||
           bf == A830_CB_BLEND_SRC1_ALPHA || bf == A830_CB_BLEND_ONE_MINUS_SRC1_ALPHA;
}

static uint32_t map_vertex_format_a830(uint32_t vfmt, bool &is_float_out,
                                       uint32_t &writemask_out, uint32_t &swap_out) {
    is_float_out = true;
    writemask_out = 0xFu;
    swap_out = static_cast<uint32_t>(A830_SWAP_WZYX);
    switch (vfmt) {
        case A830_VTX_FMT_FLOAT:             writemask_out = 0x1u; return static_cast<uint32_t>(A830_FMT6_32_FLOAT);
        case A830_VTX_FMT_FLOAT2:            writemask_out = 0x3u; return static_cast<uint32_t>(A830_FMT6_32_32_FLOAT);
        case A830_VTX_FMT_FLOAT3:            writemask_out = 0x7u; return static_cast<uint32_t>(A830_FMT6_32_32_32_FLOAT);
        case A830_VTX_FMT_FLOAT4:            writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_32_32_32_32_FLOAT);
        case A830_VTX_FMT_UCHAR4_NORM:       writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_8_8_8_8_UNORM);
        case A830_VTX_FMT_UCHAR4_NORM_BGRA:  writemask_out = 0xFu; swap_out = static_cast<uint32_t>(A830_SWAP_WXYZ); return static_cast<uint32_t>(A830_FMT6_8_8_8_8_UNORM);
        case A830_VTX_FMT_HALF:              writemask_out = 0x1u; return static_cast<uint32_t>(A830_FMT6_16_FLOAT);
        case A830_VTX_FMT_HALF2:             writemask_out = 0x3u; return static_cast<uint32_t>(A830_FMT6_16_16_FLOAT);
        case A830_VTX_FMT_HALF3:             writemask_out = 0x7u; return 0x5Au; /* FMT6_16_16_16_FLOAT */
        case A830_VTX_FMT_HALF4:             writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_16_16_16_16_FLOAT);
        case A830_VTX_FMT_UCHAR:             is_float_out = false; writemask_out = 0x1u; return static_cast<uint32_t>(A830_FMT6_8_UINT);
        case A830_VTX_FMT_UCHAR_NORM:        writemask_out = 0x1u; return static_cast<uint32_t>(A830_FMT6_8_UNORM);
        case A830_VTX_FMT_UCHAR2:            is_float_out = false; writemask_out = 0x3u; return static_cast<uint32_t>(A830_FMT6_8_8_UINT);
        case A830_VTX_FMT_UCHAR2_NORM:       writemask_out = 0x3u; return static_cast<uint32_t>(A830_FMT6_8_8_UNORM);
        case A830_VTX_FMT_UCHAR3:            is_float_out = false; writemask_out = 0x7u; return 0x23u; /* FMT6_8_8_8_UINT */
        case A830_VTX_FMT_UCHAR3_NORM:       writemask_out = 0x7u; return 0x21u; /* FMT6_8_8_8_UNORM */
        case A830_VTX_FMT_UCHAR4:            is_float_out = false; writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_8_8_8_8_UINT);
        case A830_VTX_FMT_CHAR:              is_float_out = false; writemask_out = 0x1u; return static_cast<uint32_t>(A830_FMT6_8_SINT);
        case A830_VTX_FMT_CHAR_NORM:         writemask_out = 0x1u; return static_cast<uint32_t>(A830_FMT6_8_SNORM);
        case A830_VTX_FMT_CHAR2:             is_float_out = false; writemask_out = 0x3u; return static_cast<uint32_t>(A830_FMT6_8_8_SINT);
        case A830_VTX_FMT_CHAR2_NORM:        writemask_out = 0x3u; return static_cast<uint32_t>(A830_FMT6_8_8_SNORM);
        case A830_VTX_FMT_CHAR3:             is_float_out = false; writemask_out = 0x7u; return 0x24u; /* FMT6_8_8_8_SINT */
        case A830_VTX_FMT_CHAR3_NORM:        writemask_out = 0x7u; return 0x22u; /* FMT6_8_8_8_SNORM */
        case A830_VTX_FMT_CHAR4:             is_float_out = false; writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_8_8_8_8_SINT);
        case A830_VTX_FMT_CHAR4_NORM:        writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_8_8_8_8_SNORM);
        case A830_VTX_FMT_USHORT:            is_float_out = false; writemask_out = 0x1u; return static_cast<uint32_t>(A830_FMT6_16_UINT);
        case A830_VTX_FMT_USHORT_NORM:       writemask_out = 0x1u; return static_cast<uint32_t>(A830_FMT6_16_UNORM);
        case A830_VTX_FMT_USHORT2:           is_float_out = false; writemask_out = 0x3u; return static_cast<uint32_t>(A830_FMT6_16_16_UINT);
        case A830_VTX_FMT_USHORT2_NORM:      writemask_out = 0x3u; return static_cast<uint32_t>(A830_FMT6_16_16_UNORM);
        case A830_VTX_FMT_USHORT3:           is_float_out = false; writemask_out = 0x7u; return 0x5Bu; /* FMT6_16_16_16_UINT */
        case A830_VTX_FMT_USHORT3_NORM:      writemask_out = 0x7u; return 0x58u; /* FMT6_16_16_16_UNORM */
        case A830_VTX_FMT_USHORT4:           is_float_out = false; writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_16_16_16_16_UINT);
        case A830_VTX_FMT_USHORT4_NORM:      writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_16_16_16_16_UNORM);
        case A830_VTX_FMT_SHORT:             is_float_out = false; writemask_out = 0x1u; return static_cast<uint32_t>(A830_FMT6_16_SINT);
        case A830_VTX_FMT_SHORT_NORM:        writemask_out = 0x1u; return static_cast<uint32_t>(A830_FMT6_16_SNORM);
        case A830_VTX_FMT_SHORT2:            is_float_out = false; writemask_out = 0x3u; return static_cast<uint32_t>(A830_FMT6_16_16_SINT);
        case A830_VTX_FMT_SHORT2_NORM:       writemask_out = 0x3u; return static_cast<uint32_t>(A830_FMT6_16_16_SNORM);
        case A830_VTX_FMT_SHORT3:            is_float_out = false; writemask_out = 0x7u; return 0x5Cu; /* FMT6_16_16_16_SINT */
        case A830_VTX_FMT_SHORT3_NORM:       writemask_out = 0x7u; return 0x59u; /* FMT6_16_16_16_SNORM */
        case A830_VTX_FMT_SHORT4:            is_float_out = false; writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_16_16_16_16_SINT);
        case A830_VTX_FMT_SHORT4_NORM:       writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_16_16_16_16_SNORM);
        case A830_VTX_FMT_INT:               is_float_out = false; writemask_out = 0x1u; return static_cast<uint32_t>(A830_FMT6_32_SINT);
        case A830_VTX_FMT_INT2:              is_float_out = false; writemask_out = 0x3u; return static_cast<uint32_t>(A830_FMT6_32_32_SINT);
        case A830_VTX_FMT_INT3:              is_float_out = false; writemask_out = 0x7u; return 0x73u; /* FMT6_32_32_32_SINT */
        case A830_VTX_FMT_INT4:              is_float_out = false; writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_32_32_32_32_SINT);
        case A830_VTX_FMT_UINT:              is_float_out = false; writemask_out = 0x1u; return static_cast<uint32_t>(A830_FMT6_32_UINT);
        case A830_VTX_FMT_UINT2:             is_float_out = false; writemask_out = 0x3u; return static_cast<uint32_t>(A830_FMT6_32_32_UINT);
        case A830_VTX_FMT_UINT3:             is_float_out = false; writemask_out = 0x7u; return 0x72u; /* FMT6_32_32_32_UINT */
        case A830_VTX_FMT_UINT4:             is_float_out = false; writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_32_32_32_32_UINT);
        case A830_VTX_FMT_UINT1010102_NORM:  writemask_out = 0xFu; return static_cast<uint32_t>(A830_FMT6_10_10_10_2_UNORM);
        case A830_VTX_FMT_INT1010102_NORM:   writemask_out = 0xFu; return 0x39u; /* FMT6_10_10_10_2_SNORM */
        default:                           writemask_out = 0u;   return static_cast<uint32_t>(A830_FMT6_NONE);
    }
}

struct CabiPipelineState {
    bool valid = false;
    a830_pm4_cabi_draw_state_t tmpl{};
};

struct CabiVfdState {
    uint32_t binding_count = 0u;
    uint32_t attr_count = 0u;
    uint64_t vb_va[16]{};
    uint32_t vb_size[16]{};
    uint32_t vb_stride[16]{};
    uint32_t fetch_instr[16]{};
    uint32_t fetch_step_rate[16]{};
    uint32_t dest_cntl[16]{};
};

struct TileClipRect {
    bool active = false;
    uint32_t x0 = 0u;
    uint32_t y0 = 0u;
    uint32_t x1 = 0u;
    uint32_t y1 = 0u;
};

static uint32_t build_const_spans_fixed(const StageConstShadow &sc,
                                        a830_pm4_cabi_const_span_t *out_fixed,
                                        uint32_t fixed_cap,
                                        std::vector<a830_pm4_cabi_const_span_t> &overflow) {
    uint32_t cnt = 0u;
    overflow.clear();
    auto push_span = [&](const a830_pm4_cabi_const_span_t &sp) {
        if (cnt < fixed_cap) {
            out_fixed[cnt] = sp;
        } else {
            if (cnt == fixed_cap) {
                overflow.assign(out_fixed, out_fixed + fixed_cap);
            }
            overflow.push_back(sp);
        }
        ++cnt;
    };
    if (sc.max_vec4 == 0u) return 0u;
    /* 1. Remaining indirect 4-vec4 blocks FIRST (coalesce contiguous VA blocks) */
    const uint32_t block_lim = std::min<uint32_t>((sc.max_vec4 + 3u) >> 2u, 128u);
    uint32_t b = 0u;
    while (b < block_lim) {
        if (sc.block_indirect_va[b] == 0ULL) { ++b; continue; }
        const uint32_t start_b = b;
        const uint64_t base_va = sc.block_indirect_va[b];
        ++b;
        while (b < block_lim &&
               sc.block_indirect_va[b] == base_va + static_cast<uint64_t>(b - start_b) * 64ULL) {
            ++b;
        }
        a830_pm4_cabi_const_span_t sp{};
        sp.dst_vec4 = start_b * 4u;
        sp.count_vec4 = (b - start_b) * 4u;
        sp.dwords = nullptr;
        sp.indirect_va = base_va;
        push_span(sp);
    }
    /* 2. Authoritative direct vec4 spans SECOND (always override partial blocks cleanly) */
    const uint32_t vec_lim = std::min<uint32_t>(sc.max_vec4, 512u);
    uint32_t i = 0u;
    while (i < vec_lim) {
        if (sc.valid_bitmap[i >> 6u] == 0ULL) {
            i = (i + 64u) & ~63u;
            continue;
        }
        const bool set = ((sc.valid_bitmap[i >> 6u] >> (i & 63u)) & 1ULL) != 0ULL;
        if (!set) { ++i; continue; }
        const uint32_t start = i;
        while (i < vec_lim && (((sc.valid_bitmap[i >> 6u] >> (i & 63u)) & 1ULL) != 0ULL)) {
            ++i;
        }
        a830_pm4_cabi_const_span_t sp{};
        sp.dst_vec4 = start;
        sp.count_vec4 = i - start;
        sp.dwords = &sc.dwords[start * 4u];
        sp.indirect_va = 0ULL;
        push_span(sp);
    }
    return cnt;
}

struct EmitContext {
    std::vector<uint32_t> words;
    /* fix14 §2 A4: the compute pipeline path re-programmed ten write-once-constant SP registers on
     * every pipeline change (GB7 rotates ~640 pipelines over 13,641 dispatches). They are now
     * emitted once per IB segment; any path that can rewrite them (a 3D draw, which touches
     * SP_PS_WAVE_CNTL and the bindless CS bases) clears the flag again. */
    bool sp_const_regs_emitted = false;
    std::vector<A830IbSegmentDesc> segments;
    std::vector<A830ResourceToken> bo_refs;
    std::vector<A830RelocEntry> relocs;
    std::vector<A830FenceDependency> fences;
    std::vector<uint32_t> ib2_words;
    std::vector<A830Pm4Ib2Patch> ib2_patches;
    uint32_t cur_seg_start = 0u;
    uint32_t cur_seg_bo_start = 0u;
    uint32_t cur_seg_rel_start = 0u;
    uint32_t cur_seg_flags = 0u;
    uint32_t ib_index = 0u;
    uint32_t max_dwords_per_ib = kDefaultMaxDwordsPerIb;
    uint32_t max_bos_per_ib = kDefaultMaxBosPerIb;
    uint32_t max_relocs_per_ib = kDefaultMaxRelocsPerIb;
    const A830Pm4OutputSink *sink = nullptr;
    uint32_t *cur_ib1_ptr = nullptr;
    uint64_t cur_ib1_iova = 0ULL;
    uint32_t cur_ib1_cap = 0u;
    uint32_t committed_ib1_segs = 0u;
    bool skip_reloc_tables = false;
    bool cs_uche_dirty = false;
    bool ccu_or_a2d_dirty = false;
    bool ccu_color_dirty = false;
    bool ccu_depth_dirty = false;
    /* MAPS-B5: dynamic clip state (A830_CMD_SET_VIEWPORT_SCISSOR flags + A830_CMD_SET_DEPTH_BIAS),
     * applied per draw over the PSO template; reset per pass in A830_CMD_BEGIN_PASS. */
    bool dyn_neg1_to_1_valid = false;
    uint32_t dyn_neg1_to_1 = 0u;
    bool dyn_clip_valid = false;
    bool dyn_cull_valid = false;
    uint32_t dyn_vp_xform_disable = 0u;
    uint32_t dyn_znear_clip_disable = 0u;
    uint32_t dyn_zfar_clip_disable = 0u;
    bool indirect_wfm_done = false;
    bool cp_mem_write_dirty = false;
    bool has_gpu_writes = false;
    bool in_compute_mode = false;
    /* Stage B.3 barrier coalescing state (cleared by any draw/dispatch/blit/mem-write). */
    bool barrier_ccu_cleaned = false;
    bool barrier_uche_cleaned = false;
    bool barrier_uche_invalidated = false;
    bool barrier_cche_invalidated = false;
    bool barrier_wfi_done = false;
    bool sysmem_end_flush_deferred = false;
    /* Stage B.3 O(1) open-addressing BO ref dedup per segment (epoch-cleared, zero alloc). */
    static constexpr uint32_t kBoRefHashSize = 512u;
    struct BoRefHashSlot {
        uint64_t id = 0ULL;
        uint32_t generation = 0u;
        uint32_t epoch = 0u;
    };
    BoRefHashSlot bo_ref_hash[kBoRefHashSize]{};
    uint32_t bo_ref_hash_epoch = 0u;
    bool bo_ref_hash_overflow = false;
    a830_bo_t cmd_bo{};
    a830_pm4_stream_t stream{};
    std::vector<uint32_t> scratch;
    std::vector<uint32_t> vs_imm_scratch;
    std::vector<uint32_t> fs_imm_scratch;
    std::vector<a830_pm4_cabi_const_span_t> vs_spans_overflow;
    std::vector<a830_pm4_cabi_const_span_t> fs_spans_overflow;
    std::vector<uint32_t> gmem_ib2_body;
    std::vector<A830Pm4Ib2Patch> gmem_ib2_self_patches;
    bool recording_gmem_ib2 = false;
    bool gmem_ib2_used_sds = false;
    bool a2d_uche_sync_needed = false;
    uint64_t active_sds_va = 0ULL;
    uint32_t active_sds_dwords = 0u;
    uint64_t bl_gfx_va[8]{};
    uint64_t bl_cs_va[8]{};
    GfxStateShadow gfx{};
    uint32_t pass_seq = 0u;

    void reset_for_new_batch() {
        words.clear();
        sp_const_regs_emitted = false;
        segments.clear();
        bo_refs.clear();
        relocs.clear();
        fences.clear();
        ib2_words.clear();
        ib2_patches.clear();
        cur_seg_start = 0u;
        cur_seg_bo_start = 0u;
        cur_seg_rel_start = 0u;
        cur_seg_flags = 0u;
        ib_index = 0u;
        max_dwords_per_ib = kDefaultMaxDwordsPerIb;
        max_bos_per_ib = kDefaultMaxBosPerIb;
        max_relocs_per_ib = kDefaultMaxRelocsPerIb;
        sink = nullptr;
        cur_ib1_ptr = nullptr;
        cur_ib1_iova = 0ULL;
        cur_ib1_cap = 0u;
        committed_ib1_segs = 0u;
        skip_reloc_tables = false;
        cs_uche_dirty = false;
        ccu_or_a2d_dirty = false;
        ccu_color_dirty = false;
        ccu_depth_dirty = false;
        dyn_neg1_to_1_valid = false;
        dyn_neg1_to_1 = 0u;
        dyn_clip_valid = false;
        dyn_cull_valid = false;
        dyn_vp_xform_disable = 0u;
        dyn_znear_clip_disable = 0u;
        dyn_zfar_clip_disable = 0u;
        indirect_wfm_done = false;
        cp_mem_write_dirty = false;
        has_gpu_writes = false;
        in_compute_mode = false;
        barrier_ccu_cleaned = false;
        barrier_uche_cleaned = false;
        barrier_uche_invalidated = false;
        barrier_cche_invalidated = false;
        barrier_wfi_done = false;
        sysmem_end_flush_deferred = false;
        recording_gmem_ib2 = false;
        gmem_ib2_used_sds = false;
        gmem_ib2_self_patches.clear();
        a2d_uche_sync_needed = false;
        active_sds_va = 0ULL;
        active_sds_dwords = 0u;
        std::memset(bl_gfx_va, 0, sizeof(bl_gfx_va));
        std::memset(bl_cs_va, 0, sizeof(bl_cs_va));
        gfx.bl_dirty_mask = 0xFFu;
        std::memset(gfx.bl_va, 0, sizeof(gfx.bl_va));
        reset_stage_const_shadow(gfx.vs_const);
        reset_stage_const_shadow(gfx.fs_const);
        gfx.vs_ubo_mask = 0u;
        gfx.fs_ubo_mask = 0u;
        pass_seq = 0u;
    }
};

thread_local EmitContext t_emit_ctx{};

static inline bool ensure_stream_scratch_capacity(EmitContext &ctx, uint32_t need_extra_words) {
    const uint64_t req64 = static_cast<uint64_t>(ctx.stream.word_count) + static_cast<uint64_t>(need_extra_words);
    const uint32_t eff_limit = (ctx.sink != nullptr && !ctx.recording_gmem_ib2)
        ? ctx.cur_ib1_cap
        : ctx.max_dwords_per_ib;
    if (req64 > static_cast<uint64_t>(eff_limit)) {
        return false;
    }
    const uint32_t req = static_cast<uint32_t>(req64);
    if (req <= ctx.stream.word_capacity) {
        return true;
    }
    if (!ctx.recording_gmem_ib2) {
        if (ctx.sink != nullptr) {
            return false;
        }
        uint64_t new_cap64 = std::max<uint64_t>(ctx.scratch.size(), kInitialScratchDwords);
        while (new_cap64 < req64) {
            new_cap64 = std::min<uint64_t>(new_cap64 * 2ULL, static_cast<uint64_t>(ctx.max_dwords_per_ib));
            if (new_cap64 < req64 && new_cap64 == static_cast<uint64_t>(ctx.max_dwords_per_ib)) break;
        }
        if (new_cap64 < req64) return false;
        ctx.scratch.resize(static_cast<size_t>(new_cap64));
        ctx.stream.words = ctx.scratch.data();
        ctx.stream.word_capacity = static_cast<uint32_t>(ctx.scratch.size());
    } else {
        if (ctx.sink != nullptr && ctx.stream.words != ctx.gmem_ib2_body.data()) {
            return false;
        }
        uint64_t new_cap64 = std::max<uint64_t>(ctx.gmem_ib2_body.size(), kInitialScratchDwords);
        while (new_cap64 < req64) {
            new_cap64 = std::min<uint64_t>(new_cap64 * 2ULL, static_cast<uint64_t>(ctx.max_dwords_per_ib));
            if (new_cap64 < req64 && new_cap64 == static_cast<uint64_t>(ctx.max_dwords_per_ib)) break;
        }
        if (new_cap64 < req64) return false;
        ctx.gmem_ib2_body.resize(static_cast<size_t>(new_cap64));
        ctx.stream.words = ctx.gmem_ib2_body.data();
        ctx.stream.word_capacity = static_cast<uint32_t>(ctx.gmem_ib2_body.size());
    }
    return true;
}

static inline void reset_barrier_satisfied(EmitContext &ctx) {
    ctx.barrier_ccu_cleaned = false;
    ctx.barrier_uche_cleaned = false;
    ctx.barrier_uche_invalidated = false;
    ctx.barrier_cche_invalidated = false;
    ctx.barrier_wfi_done = false;
}

static inline uint32_t bo_ref_hash_slot(const A830ResourceToken &tok, uint32_t mask) {
    uint64_t h = (tok.id * 0x9E3779B97F4A7C15ULL) ^
                 (static_cast<uint64_t>(tok.generation) * 0xBF58476D1CE4E5B9ULL);
    h ^= h >> 32u;
    return static_cast<uint32_t>(h) & mask;
}

static a830_status_t begin_segment(EmitContext &ctx, uint32_t min_dwords = 512u) {
    ctx.cur_seg_start = static_cast<uint32_t>(ctx.words.size());
    ctx.cur_seg_bo_start = static_cast<uint32_t>(ctx.bo_refs.size());
    ctx.cur_seg_rel_start = static_cast<uint32_t>(ctx.relocs.size());
    ctx.cur_seg_flags = A830_IB_SEG_REQUIRES_STATE_RESTORE;
    ctx.cs_uche_dirty = false;
    ctx.ccu_or_a2d_dirty = false;
    ctx.ccu_color_dirty = false;
    ctx.ccu_depth_dirty = false;
    ctx.stream.flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
    ctx.cp_mem_write_dirty = false;
    ctx.has_gpu_writes = false;
    ctx.in_compute_mode = false;
    reset_barrier_satisfied(ctx);
    ctx.gfx.bl_dirty_mask = 0xFFu;
    ctx.bo_ref_hash_epoch += 1u;
    if (ctx.bo_ref_hash_epoch == 0u) {
        std::memset(ctx.bo_ref_hash, 0, sizeof(ctx.bo_ref_hash));
        ctx.bo_ref_hash_epoch = 1u;
    }
    ctx.bo_ref_hash_overflow = false;
    ctx.active_sds_va = 0ULL;
    ctx.active_sds_dwords = 0u;
    if (ctx.sink != nullptr) {
        const uint32_t req_dw = std::min<uint32_t>(
            ctx.max_dwords_per_ib,
            std::max<uint32_t>(min_dwords, 256u));
        uint32_t cap_dw = 0u;
        uint64_t ib1_iova = 0ULL;
        uint32_t *ptr = ctx.sink->alloc_ib1(ctx.sink->user_ctx, req_dw, &cap_dw, &ib1_iova);
        if (!ptr || cap_dw == 0u) {
            if (ptr) {
                (void)ctx.sink->commit_ib1(ctx.sink->user_ctx, ptr, ib1_iova, 0u, 0u);
            }
            return A830_ERR_CAPACITY;
        }
        ctx.cur_ib1_ptr = ptr;
        ctx.cur_ib1_iova = ib1_iova;
        ctx.cur_ib1_cap = std::min<uint32_t>(cap_dw, ctx.max_dwords_per_ib);
        ctx.cmd_bo.handle = 1ULL;
        ctx.cmd_bo.iova = ib1_iova;
        ctx.cmd_bo.size = static_cast<uint64_t>(ctx.cur_ib1_cap) * 4ULL;
        a830_pm4_init(&ctx.stream, ptr, ctx.cur_ib1_cap, &ctx.cmd_bo, ib1_iova);
    } else {
        const uint32_t init_cap = std::min<uint32_t>(
            ctx.max_dwords_per_ib,
            std::max<uint32_t>(static_cast<uint32_t>(ctx.scratch.size()), kInitialScratchDwords));
        if (ctx.scratch.size() < init_cap) {
            ctx.scratch.resize(init_cap);
        }
        ctx.cmd_bo.handle = 1ULL;
        ctx.cmd_bo.iova = UINT64_C(0x20000000) + static_cast<uint64_t>(ctx.ib_index) * 0x100000ULL;
        ctx.cmd_bo.size = static_cast<uint64_t>(ctx.max_dwords_per_ib) * 4ULL;
        a830_pm4_init(&ctx.stream, ctx.scratch.data(), static_cast<uint32_t>(ctx.scratch.size()),
                      &ctx.cmd_bo, ctx.cmd_bo.iova);
    }
    /* Fresh IB segment: the preamble below re-programs SP_MODE_CNTL, so the hoisted compute
     * constants must be emitted again inside this segment. */
    ctx.sp_const_regs_emitted = false;
    a830_status_t st = a830_pm4_emit_preamble_a830(&ctx.stream, 0ULL, 0ULL);
    if (st != A830_OK) return st;
    return emit_gen8_silicon_invariants(&ctx.stream);
}

static A830EmitStatus flush_segment(EmitContext &ctx) {
    if (ctx.stream.word_count == 0u) {
        if (ctx.sink != nullptr && ctx.cur_ib1_ptr != nullptr) {
            (void)ctx.sink->commit_ib1(ctx.sink->user_ctx, ctx.cur_ib1_ptr, ctx.cur_ib1_iova, 0u, 0u);
            ctx.cur_ib1_ptr = nullptr;
            ctx.cur_ib1_iova = 0ULL;
            ctx.cur_ib1_cap = 0u;
        }
        return A830_EMIT_OK;
    }
    const uint32_t eff_limit = (ctx.sink != nullptr) ? ctx.cur_ib1_cap : ctx.max_dwords_per_ib;
    const bool has_uncleaned_blit =
        ((ctx.cur_seg_flags & A830_IB_SEG_CONTAINS_BLIT) != 0u) && !ctx.barrier_ccu_cleaned && ctx.ccu_or_a2d_dirty;
    const bool need_ccu_color = (ctx.ccu_color_dirty && !ctx.barrier_ccu_cleaned) || has_uncleaned_blit;
    const bool need_ccu_depth = ctx.ccu_depth_dirty && !ctx.barrier_ccu_cleaned;
    const bool need_uche = (ctx.cs_uche_dirty || ctx.cp_mem_write_dirty) && !ctx.barrier_uche_cleaned;
    if (ctx.sysmem_end_flush_deferred &&
        ctx.stream.word_count + 24u <= eff_limit &&
        ensure_stream_scratch_capacity(ctx, 24u)) {
        ctx.cur_seg_flags |= A830_IB_SEG_HAS_POST_BARRIER;
        const bool clean_c = ctx.ccu_color_dirty && !ctx.barrier_ccu_cleaned;
        const bool clean_d = ctx.ccu_depth_dirty;
        if (clean_c || clean_d || need_uche) {
            (void)a830_pm4_emit_rb_to_tpl1_barrier(&ctx.stream, clean_c, clean_d, need_uche, false);
        }
        ctx.cs_uche_dirty = false;
        ctx.cp_mem_write_dirty = false;
        ctx.ccu_or_a2d_dirty = false;
        ctx.ccu_color_dirty = false;
        ctx.a2d_uche_sync_needed = false;
        ctx.ccu_depth_dirty = false;
        ctx.stream.flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
        ctx.has_gpu_writes = false;
        ctx.sysmem_end_flush_deferred = false;
        ctx.barrier_ccu_cleaned = true;
        ctx.barrier_uche_cleaned = ctx.barrier_uche_cleaned || need_uche;
        ctx.barrier_wfi_done = true;
    } else if (!ctx.sysmem_end_flush_deferred &&
               (need_ccu_color || need_ccu_depth || need_uche) &&
               ctx.stream.word_count + 24u <= eff_limit &&
               ensure_stream_scratch_capacity(ctx, 24u)) {
        ctx.cur_seg_flags |= A830_IB_SEG_HAS_POST_BARRIER;
        (void)a830_pm4_emit_segment_end_clean(&ctx.stream, need_ccu_color, need_ccu_depth, need_uche);
        ctx.cs_uche_dirty = false;
        ctx.cp_mem_write_dirty = false;
        ctx.ccu_or_a2d_dirty = false;
        ctx.ccu_color_dirty = false;
        ctx.a2d_uche_sync_needed = false;
        ctx.ccu_depth_dirty = false;
        ctx.stream.flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
        ctx.has_gpu_writes = false;
        ctx.barrier_ccu_cleaned = true;
        ctx.barrier_uche_cleaned = ctx.barrier_uche_cleaned || need_uche;
        ctx.barrier_wfi_done = true;
    }
    if (ctx.active_sds_va != 0ULL &&
        ctx.stream.word_count + 4u <= eff_limit &&
        ensure_stream_scratch_capacity(ctx, 4u)) {
        const uint32_t dis_ds[3] = { PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL, 0u, 0u };
        (void)a830_pm4_emit_pkt7(&ctx.stream, A830_CP_SET_DRAW_STATE, dis_ds, 3u);
        ctx.active_sds_va = 0ULL;
        ctx.active_sds_dwords = 0u;
    }
    uint32_t pkt_cnt = 0u;
    static const bool sPm4Validate = []() {
        const char *e = std::getenv("NM_V2_PM4_VALIDATE");
#if defined(A830_PM4_HOST_TEST)
        return e ? (e[0] == '1') : true;
#else
        return e && e[0] == '1';
#endif
    }();
#if defined(A830_PM4_HOST_TEST)
    const bool do_validate = sPm4Validate;
#else
    const bool do_validate = sPm4Validate && (ctx.sink == nullptr);
#endif
    if (do_validate) {
        const a830_status_t vst = a830_pm4_validate(ctx.stream.words, ctx.stream.word_count, &pkt_cnt);
        if (vst != A830_OK) {
            return map_a830_status(vst);
        }
    } else {
        (void)pkt_cnt;
    }
    if (ctx.sink != nullptr) {
        uint32_t *ptr = ctx.cur_ib1_ptr;
        const uint64_t iova = ctx.cur_ib1_iova;
        const uint32_t used = ctx.stream.word_count;
        const uint32_t flags = ctx.cur_seg_flags;
        ctx.cur_ib1_ptr = nullptr;
        ctx.cur_ib1_iova = 0ULL;
        ctx.cur_ib1_cap = 0u;
        ctx.stream.word_count = 0u;
        if (ctx.sink->commit_ib1(ctx.sink->user_ctx, ptr, iova, used, flags) != 0) {
            return A830_EMIT_ERR_OUT_OF_CAPACITY;
        }
        ctx.ib_index++;
        ctx.committed_ib1_segs++;
        return A830_EMIT_OK;
    }
    ctx.words.insert(ctx.words.end(), ctx.stream.words, ctx.stream.words + ctx.stream.word_count);
    A830IbSegmentDesc seg{};
    seg.ib_index = ctx.ib_index++;
    seg.word_offset = ctx.cur_seg_start;
    seg.word_count = ctx.stream.word_count;
    seg.bo_ref_start = ctx.cur_seg_bo_start;
    seg.bo_ref_count = static_cast<uint32_t>(ctx.bo_refs.size()) - ctx.cur_seg_bo_start;
    seg.reloc_start = ctx.cur_seg_rel_start;
    seg.reloc_count = static_cast<uint32_t>(ctx.relocs.size()) - ctx.cur_seg_rel_start;
    seg.flags = ctx.cur_seg_flags;
    ctx.segments.push_back(seg);
    ctx.stream.word_count = 0u;
    return A830_EMIT_OK;
}

static void add_cmd_refs(EmitContext &ctx,
                         const A830CommandRecord &cmd,
                         const A830ResourceDescriptor *resources,
                         uint32_t res_count) {
    if (ctx.skip_reloc_tables) return;
    const uint32_t mask = EmitContext::kBoRefHashSize - 1u;
    for (uint32_t i = 0u; i < cmd.resource_count; ++i) {
        const uint32_t ridx = cmd.resource_start + i;
        if (ridx >= res_count) continue;
        const A830ResourceToken &tok = resources[ridx].token;
        if (!ctx.bo_ref_hash_overflow) {
            uint32_t idx = bo_ref_hash_slot(tok, mask);
            bool handled = false;
            for (uint32_t probe = 0u; probe < EmitContext::kBoRefHashSize; ++probe) {
                auto &slot = ctx.bo_ref_hash[idx];
                if (slot.epoch != ctx.bo_ref_hash_epoch) {
                    slot.id = tok.id;
                    slot.generation = tok.generation;
                    slot.epoch = ctx.bo_ref_hash_epoch;
                    ctx.bo_refs.push_back(tok);
                    const uint32_t cur_seg_bos = static_cast<uint32_t>(ctx.bo_refs.size()) - ctx.cur_seg_bo_start;
                    if (cur_seg_bos >= (EmitContext::kBoRefHashSize / 2u)) {
                        ctx.bo_ref_hash_overflow = true;
                    }
                    handled = true;
                    break;
                }
                if (slot.id == tok.id && slot.generation == tok.generation) {
                    handled = true;
                    break;
                }
                idx = (idx + 1u) & mask;
            }
            if (handled) continue;
            ctx.bo_ref_hash_overflow = true;
        }
        bool exists = false;
        for (uint32_t b = ctx.cur_seg_bo_start; b < ctx.bo_refs.size(); ++b) {
            if (ctx.bo_refs[b].id == tok.id && ctx.bo_refs[b].generation == tok.generation) {
                exists = true;
                break;
            }
        }
        if (!exists) ctx.bo_refs.push_back(tok);
    }
}

static A830EmitStatus ensure_room_or_split(EmitContext &ctx, uint32_t need_dwords, uint32_t new_bos) {
    if (ctx.recording_gmem_ib2) {
        return ensure_stream_scratch_capacity(ctx, need_dwords + 24u)
            ? A830_EMIT_OK
            : A830_EMIT_ERR_OUT_OF_CAPACITY;
    }
    const uint32_t cur_bos = static_cast<uint32_t>(ctx.bo_refs.size()) - ctx.cur_seg_bo_start;
    const uint32_t eff_limit = (ctx.sink != nullptr)
        ? std::min<uint32_t>(ctx.max_dwords_per_ib, ctx.stream.word_capacity)
        : ctx.max_dwords_per_ib;
    /* Stage B.3: Always reserve 24 dwords of tail headroom for flush_segment's CCU + UCHE clean. */
    if (static_cast<uint64_t>(ctx.stream.word_count) + static_cast<uint64_t>(need_dwords) + 24ULL <=
            static_cast<uint64_t>(eff_limit) &&
        cur_bos + new_bos <= ctx.max_bos_per_ib) {
        if (!ensure_stream_scratch_capacity(ctx, need_dwords + 24u)) {
            return A830_EMIT_ERR_OUT_OF_CAPACITY;
        }
        return A830_EMIT_OK;
    }
    A830EmitStatus st = flush_segment(ctx);
    if (st != A830_EMIT_OK) return st;
    const a830_status_t bst = begin_segment(ctx, need_dwords + 256u);
    if (bst != A830_OK) return map_a830_status(bst);
    if (!ensure_stream_scratch_capacity(ctx, need_dwords + 24u)) {
        return A830_EMIT_ERR_OUT_OF_CAPACITY;
    }
    return A830_EMIT_OK;
}

static A830EmitStatus flush_deferred_sysmem_if_needed(EmitContext &ctx) {
    if (!ctx.sysmem_end_flush_deferred) {
        return A830_EMIT_OK;
    }
    const A830EmitStatus rst = ensure_room_or_split(ctx, 24u, 0u);
    if (rst != A830_EMIT_OK) {
        return rst;
    }
    if (!ctx.sysmem_end_flush_deferred) {
        /* ensure_room_or_split already flushed the previous segment cleanly. */
        return A830_EMIT_OK;
    }
    const bool clean_ccu_c = ctx.ccu_color_dirty && !ctx.barrier_ccu_cleaned;
    const bool clean_ccu_d = ctx.ccu_depth_dirty;
    const bool clean_uche = (ctx.cs_uche_dirty || ctx.cp_mem_write_dirty) && !ctx.barrier_uche_cleaned;
    if (clean_ccu_c || clean_ccu_d || clean_uche || !ctx.barrier_wfi_done) {
        const a830_status_t bst = a830_pm4_emit_rb_to_tpl1_barrier(
            &ctx.stream, clean_ccu_c, clean_ccu_d, clean_uche, false);
        if (bst != A830_OK) {
            return map_a830_status(bst);
        }
    }
    ctx.cur_seg_flags |= A830_IB_SEG_HAS_POST_BARRIER;
    ctx.ccu_or_a2d_dirty = false;
    ctx.ccu_color_dirty = false;
    ctx.a2d_uche_sync_needed = false;
    ctx.ccu_depth_dirty = false;
    ctx.stream.flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
    ctx.cs_uche_dirty = false;
    ctx.cp_mem_write_dirty = false;
    ctx.has_gpu_writes = false;
    ctx.sysmem_end_flush_deferred = false;
    ctx.barrier_ccu_cleaned = true;
    ctx.barrier_uche_cleaned = ctx.barrier_uche_cleaned || clean_uche;
    ctx.barrier_wfi_done = true;
    return A830_EMIT_OK;
}

/* D-1 domain-crossing handoffs:
 * 1) CCU -> ME/UCHE (`CP_MEM_TO_MEM` / `CP_MEM_WRITE`): flush AND invalidate dirty CCU lines so
 *    subsequent CCU eviction or A2D RMW can never overwrite or shadow ME writes on shared 64B lines.
 * 2) ME/UCHE -> CCU (`a830_pm4_emit_blit_2d_surfaces` / `a830_pm4_emit_clear_2d`): clean AND
 *    invalidate UCHE whenever ME or compute dirtied UCHE/DRAM so A2D reads fresh staging data and
 *    UCHE cannot later evict stale lines over A2D's destination. Zero packets on same-domain runs. */
static A830EmitStatus flush_ccu_before_me_write(EmitContext &ctx) {
    if (!ctx.ccu_or_a2d_dirty && !ctx.ccu_depth_dirty) {
        return A830_EMIT_OK;
    }
    const A830EmitStatus rst = ensure_room_or_split(ctx, 24u, 0u);
    if (rst != A830_EMIT_OK) return rst;
    if (!ctx.ccu_or_a2d_dirty && !ctx.ccu_depth_dirty) {
        return A830_EMIT_OK;
    }
    const a830_status_t bst = a830_pm4_emit_gmem_sysmem_barrier(
        &ctx.stream, false, ctx.ccu_or_a2d_dirty, ctx.ccu_depth_dirty, false);
    if (bst != A830_OK) return map_a830_status(bst);
    ctx.cur_seg_flags |= A830_IB_SEG_HAS_POST_BARRIER;
    ctx.ccu_or_a2d_dirty = false;
    ctx.ccu_color_dirty = false;
    ctx.a2d_uche_sync_needed = false;
    ctx.ccu_depth_dirty = false;
    ctx.stream.flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
    ctx.sysmem_end_flush_deferred = false;
    ctx.barrier_ccu_cleaned = true;
    ctx.barrier_wfi_done = true;
    return A830_EMIT_OK;
}

static A830EmitStatus flush_uche_before_a2d(EmitContext &ctx) {
    if (!ctx.cp_mem_write_dirty && !ctx.cs_uche_dirty) {
        return A830_EMIT_OK;
    }
    const A830EmitStatus rst = ensure_room_or_split(ctx, 24u, 0u);
    if (rst != A830_EMIT_OK) return rst;
    if (!ctx.cp_mem_write_dirty && !ctx.cs_uche_dirty) {
        return A830_EMIT_OK;
    }
    const a830_status_t bst = a830_pm4_emit_rb_to_tpl1_barrier(
        &ctx.stream, false, false, true, true);
    if (bst != A830_OK) return map_a830_status(bst);
    ctx.cur_seg_flags |= A830_IB_SEG_HAS_POST_BARRIER;
    ctx.cp_mem_write_dirty = false;
    ctx.cs_uche_dirty = false;
    ctx.barrier_uche_cleaned = true;
    ctx.barrier_uche_invalidated = true;
    ctx.barrier_cche_invalidated = true;
    ctx.barrier_wfi_done = true;
    return A830_EMIT_OK;
}

static A830EmitStatus emit_mem_write_u32_ctx(EmitContext &ctx,
                                           uint64_t dst_va,
                                           uint64_t size_bytes,
                                           uint32_t fill_dw) {
    if (dst_va == 0ULL || (dst_va & 3ULL) != 0ULL || size_bytes == 0ULL || (size_bytes & 3ULL) != 0ULL) {
        return A830_EMIT_ERR_INVALID_ARGUMENT;
    }
    /* Fast hardware A2D fill for 64B-aligned >=4 KiB solid fills (avoids IB overflow on multi-MB fills). */
    const uint8_t b0 = static_cast<uint8_t>(fill_dw & 0xFFu);
    const bool uniform_byte = (fill_dw == (static_cast<uint32_t>(b0) * 0x01010101u));
    uint64_t cur_dst = dst_va;
    uint64_t rem = size_bytes;
    if (uniform_byte && rem >= 4096ULL) {
        const uint64_t head = (64ULL - (cur_dst & 63ULL)) & 63ULL;
        if (head > 0ULL && head <= rem) {
            const A830EmitStatus fst = flush_ccu_before_me_write(ctx);
            if (fst != A830_EMIT_OK) return fst;
            const A830EmitStatus hst = ensure_room_or_split(ctx, 24u, 0u);
            if (hst != A830_EMIT_OK) return hst;
            const a830_status_t st = emit_mem_write_u32(&ctx.stream, cur_dst, head, fill_dw);
            if (st != A830_OK) return map_a830_status(st);
            ctx.cp_mem_write_dirty = true;
            ctx.cs_uche_dirty = true;
            ctx.has_gpu_writes = true;
            cur_dst += head;
            rem -= head;
        }
        if (rem >= 4096ULL) {
            const A830EmitStatus ust = flush_uche_before_a2d(ctx);
            if (ust != A830_EMIT_OK) return ust;
        }
        const float ch = static_cast<float>(b0) / 255.0f;
        const float rgba[4] = { ch, ch, ch, ch };
        while (rem >= 4096ULL) {
            const uint32_t row_bytes = 4096u; /* 1024 RGBA8 px */
            const uint32_t height = static_cast<uint32_t>(std::min<uint64_t>(rem / row_bytes, 4096ULL));
            const uint64_t chunk_bytes = static_cast<uint64_t>(row_bytes) * static_cast<uint64_t>(height);
            const A830EmitStatus bst = ensure_room_or_split(ctx, 96u, 0u);
            if (bst != A830_EMIT_OK) return bst;
            a830_bo_t dbo{};
            dbo.handle = 1ULL;
            dbo.iova = cur_dst;
            a830_surface_desc_t surf{};
            surf.bo = &dbo;
            surf.width = row_bytes / 4u;
            surf.height = height;
            surf.stride_bytes = row_bytes;
            surf.format = A830_FMT_RGBA8_UNORM;
            surf.sample_count = 1u;
            a830_rect_t rect{0u, 0u, surf.width, surf.height};
            const a830_status_t cst = a830_pm4_emit_clear_2d(&ctx.stream, &surf, &rect, rgba);
            if (cst != A830_OK) return map_a830_status(cst);
            ctx.ccu_or_a2d_dirty = true;
            ctx.ccu_color_dirty = true;
            ctx.a2d_uche_sync_needed = true;
            ctx.has_gpu_writes = true;
            ctx.in_compute_mode = false;
            reset_barrier_satisfied(ctx);
            cur_dst += chunk_bytes;
            rem -= chunk_bytes;
        }
    }
    const uint64_t total_dw = rem / 4ULL;
    if (total_dw > 0ULL) {
        const A830EmitStatus fst = flush_ccu_before_me_write(ctx);
        if (fst != A830_EMIT_OK) return fst;
    }
    uint64_t written = 0ULL;
    uint32_t pkt[2 + 64]{};
    while (written < total_dw) {
        const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(total_dw - written, 64ULL));
        const A830EmitStatus bst = ensure_room_or_split(ctx, 4u + chunk, 0u);
        if (bst != A830_EMIT_OK) return bst;
        const uint64_t cur = cur_dst + written * 4ULL;
        pkt[0] = static_cast<uint32_t>(cur & 0xFFFFFFFFULL);
        pkt[1] = static_cast<uint32_t>(cur >> 32u);
        for (uint32_t k = 0u; k < chunk; ++k) pkt[2u + k] = fill_dw;
        const a830_status_t st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_MEM_WRITE, pkt, 2u + chunk);
        if (st != A830_OK) return map_a830_status(st);
        ctx.cp_mem_write_dirty = true;
        ctx.cs_uche_dirty = true;
        ctx.has_gpu_writes = true;
        written += chunk;
    }
    return A830_EMIT_OK;
}

static A830EmitStatus emit_mem_copy_m2m_chunked(EmitContext &ctx,
                                              uint64_t src_va,
                                              uint64_t dst_va,
                                              uint64_t size_bytes) {
    if (size_bytes > 0ULL) {
        const A830EmitStatus fst = flush_ccu_before_me_write(ctx);
        if (fst != A830_EMIT_OK) return fst;
    }
    uint64_t copied = 0ULL;
    while (copied < size_bytes) {
        const A830EmitStatus bst = ensure_room_or_split(ctx, 12u, 0u);
        if (bst != A830_EMIT_OK) return bst;
        const bool is_64 = (((src_va + copied) & 7ULL) == 0ULL) &&
                           (((dst_va + copied) & 7ULL) == 0ULL) &&
                           ((size_bytes - copied) >= 8ULL);
        const uint64_t step = is_64 ? 8ULL : 4ULL;
        const uint64_t d = dst_va + copied;
        const uint64_t s = src_va + copied;
        uint32_t pkt[5] = {
            (is_64 ? (1u << 29u) : 0u) | ((copied == 0ULL) ? (1u << 30u) : 0u),
            static_cast<uint32_t>(d & 0xFFFFFFFFULL),
            static_cast<uint32_t>(d >> 32u),
            static_cast<uint32_t>(s & 0xFFFFFFFFULL),
            static_cast<uint32_t>(s >> 32u)
        };
        const a830_status_t st = a830_pm4_emit_pkt7(&ctx.stream, PM4_A830_PKT_CP_MEM_TO_MEM, pkt, 5u);
        if (st != A830_OK) return map_a830_status(st);
        ctx.cp_mem_write_dirty = true;
        ctx.cs_uche_dirty = true;
        ctx.has_gpu_writes = true;
        copied += step;
    }
    return A830_EMIT_OK;
}

static A830EmitStatus emit_mem_copy_ctx(EmitContext &ctx,
                                      uint64_t src_va,
                                      uint64_t dst_va,
                                      uint64_t size_bytes) {
    if (src_va == 0ULL || dst_va == 0ULL || (src_va & 3ULL) != 0ULL ||
        (dst_va & 3ULL) != 0ULL || size_bytes == 0ULL || (size_bytes & 3ULL) != 0ULL) {
        return A830_EMIT_ERR_INVALID_ARGUMENT;
    }
    /* Stage B.2: Hardware A2D 2D blit for >=64B copies with matching mod-64 alignment
     * (matches pm4-a740/src/emitter.cpp:6443: RGBA32_UINT 16B/px, up to 16 MiB per blit
     * in ~70 dwords, preventing the >21 KiB CP_MEM_TO_MEM IB overflow in GB7 302/405/505).
     */
    if (size_bytes >= 64ULL && ((src_va & 63ULL) == (dst_va & 63ULL))) {
        uint64_t cur_src = src_va;
        uint64_t cur_dst = dst_va;
        uint64_t rem = size_bytes;
        const uint64_t head = (64ULL - (cur_dst & 63ULL)) & 63ULL;
        if (head > 0ULL && head <= rem) {
            const A830EmitStatus hst = emit_mem_copy_m2m_chunked(ctx, cur_src, cur_dst, head);
            if (hst != A830_EMIT_OK) return hst;
            cur_src += head;
            cur_dst += head;
            rem -= head;
        }
        if (rem >= 64ULL) {
            const A830EmitStatus ust = flush_uche_before_a2d(ctx);
            if (ust != A830_EMIT_OK) return ust;
        }
        while (rem >= 64ULL) {
            uint32_t row_bytes = 0u;
            uint32_t height = 1u;
            if (rem >= 4096ULL) {
                row_bytes = 4096u;
                height = static_cast<uint32_t>(std::min<uint64_t>(rem / 4096ULL, 4096ULL));
            } else {
                row_bytes = static_cast<uint32_t>(rem & ~63ULL);
                height = 1u;
            }
            const uint32_t width = row_bytes / 16u; /* A830_FMT_RGBA32_UINT = 16 B/px */
            const uint64_t chunk_bytes = static_cast<uint64_t>(row_bytes) * static_cast<uint64_t>(height);
            const A830EmitStatus bst = ensure_room_or_split(ctx, 112u, 0u);
            if (bst != A830_EMIT_OK) return bst;
            a830_bo_t sbo{}, dbo{};
            sbo.handle = 1ULL; sbo.iova = cur_src;
            dbo.handle = 2ULL; dbo.iova = cur_dst;
            a830_surface_desc_t ss{}, ds{};
            ss.bo = &sbo; ss.width = width; ss.height = height; ss.stride_bytes = row_bytes; ss.format = A830_FMT_RGBA32_UINT; ss.sample_count = 1u;
            ds.bo = &dbo; ds.width = width; ds.height = height; ds.stride_bytes = row_bytes; ds.format = A830_FMT_RGBA32_UINT; ds.sample_count = 1u;
            a830_rect_t r{0u, 0u, width, height};
            const a830_status_t ast = a830_pm4_emit_blit_2d_surfaces(&ctx.stream, &ss, &r, &ds, &r, false);
            if (ast != A830_OK) return map_a830_status(ast);
            ctx.ccu_or_a2d_dirty = true;
            ctx.ccu_color_dirty = true;
            ctx.a2d_uche_sync_needed = true;
            ctx.has_gpu_writes = true;
            ctx.in_compute_mode = false;
            reset_barrier_satisfied(ctx);
            cur_src += chunk_bytes;
            cur_dst += chunk_bytes;
            rem -= chunk_bytes;
        }
        if (rem > 0ULL) {
            return emit_mem_copy_m2m_chunked(ctx, cur_src, cur_dst, rem);
        }
        return A830_EMIT_OK;
    }
    return emit_mem_copy_m2m_chunked(ctx, src_va, dst_va, size_bytes);
}

/* fix16 Bug2: exact dwords one draw's CABi state emission costs. Mirrors the encoder's
 * emit_cabi_const_spans / emit_cabi_ubos / bindless re-sync packet sizes so
 * ensure_room_or_split never under-reserves. WebKit.GPU's 5624-draw sysmem batch died
 * with A830_ERR_CAPACITY (-11) because the draw path had no per-draw split at all — the
 * pass-entry estimate (4 Carbon §2d-2) only pre-flushes once, and one segment cannot
 * hold a multi-thousand-draw pass. With the default 16384-dword segment the worst legal
 * draw (512 fragmented vec4/stage constants + every bounded term below) still fits. */
static uint32_t stage_const_span_dwords(const StageConstShadow &sc, uint32_t pso_constlen)
{
    /* Same limit formula the encoder applies before emitting stage constants. */
    uint32_t limit = pso_constlen;
    if (sc.max_vec4 > limit) limit = sc.max_vec4;
    limit = (limit + 3u) & ~3u;
    if (limit < 8u) limit = 8u;
    uint32_t dw = 0u;
    /* Indirect blocks (build_const_spans part 1): one coalesced span = one 4-dword packet. */
    uint32_t b = 0u;
    while (b < 128u) {
        if (sc.block_indirect_va[b] == 0ULL) { ++b; continue; }
        const uint32_t start = b;
        const uint64_t base = sc.block_indirect_va[b];
        ++b;
        while (b < 128u && sc.block_indirect_va[b] == base + static_cast<uint64_t>(b - start) * 64ULL) ++b;
        if (start * 4u < limit) dw += 4u;
    }
    /* Direct runs (part 2): 4 dwords per vec4 + one 4-dword packet header per 128-vec4 chunk. */
    uint32_t i = 0u;
    while (i < 512u) {
        if (((sc.valid_bitmap[i >> 6u] >> (i & 63u)) & 1ULL) == 0ULL) { ++i; continue; }
        const uint32_t start = i;
        while (i < 512u && ((sc.valid_bitmap[i >> 6u] >> (i & 63u)) & 1ULL) != 0ULL) ++i;
        if (start >= limit) continue;
        uint32_t eff = i - start;
        if (start + eff > limit) eff = limit - start;
        dw += eff * 4u + 4u * ((eff + 127u) / 128u);
    }
    return dw;
}

static uint32_t estimate_draw_ib_dwords(EmitContext &ctx, const a830_draw_desc_t &draw,
                                        const CabiVfdState *vfd_st, const PassFbFetchInfo *fb_info)
{
    /* Fixed draw-state emission: SP/RB config registers, the blend state (the cabi MRT
     * synthesis always sets color_blend_mask bit 0, so the encoder's blend-on path runs),
     * depth-stencil state, VPC/PFT setup, the draw packets and the segment-tail barriers.
     * Host-measured at 333 dwords per indexed draw (pm4_a830_flex_test, 2026-12-21); 640
     * keeps a ~2x margin for the depth/VFD-less variants the variable terms below do not
     * see. The split site adds 256 more for the continuation rp_begin + the rp_end reserve
     * (fix16 R2 B2-B1/B2-NB1). Over-reserving only splits a segment earlier — never
     * under-reserving. */
    uint32_t dw = 640u;
    /* Bindless re-sync: a fresh segment marks all 8 slots dirty (begin_segment). */
    if (ctx.gfx.bl_dirty_mask != 0u) dw += 8u * 6u + 8u;
    /* UBO descriptors: emit_cabi_ubos costs 6 dwords per set slot (mask-driven). */
    dw += 6u * static_cast<uint32_t>(__builtin_popcount(ctx.gfx.vs_ubo_mask));
    if (draw.fs) dw += 6u * static_cast<uint32_t>(__builtin_popcount(ctx.gfx.fs_ubo_mask));
    /* Stage constants: exact span sizing — the only unbounded term (512-vec4/stage cap). */
    dw += stage_const_span_dwords(ctx.gfx.vs_const, draw.vs ? draw.vs->constlen_vec4 : 0u);
    if (draw.fs) dw += stage_const_span_dwords(ctx.gfx.fs_const, draw.fs->constlen_vec4);
    /* Stage textures/samplers: mask-driven; zero on today's producers, bounded for the contract. */
    dw += 64u * static_cast<uint32_t>(__builtin_popcount(draw.fs_texture_mask));
    dw += 32u * static_cast<uint32_t>(__builtin_popcount(draw.fs_sampler_mask));
    /* VFD binding/attribute fetch state (fix16 R2 B2-NB1: 5 dwords per binding and per
     * attribute plus a fixed header — the encoder's VFD emission at 16 bindings + 16
     * attributes costs 171 dwords, this reserves 176; both counts <= 16, validated at
     * bind). */
    if (vfd_st && (vfd_st->binding_count > 0u || vfd_st->attr_count > 0u)) {
        dw += 16u + 5u * vfd_st->binding_count + 5u * vfd_st->attr_count;
    }
    /* fb_fetch: per-draw sampler-base + patch bookkeeping (the IB2 block itself is
     * batch-level and resolved per segment by the patch table), plus optional
     * fb_fetch barrier + CP_SET_DRAW_STATE packet. */
    dw += 16u;
    if (fb_info && fb_info->active &&
        (fb_info->ib2_base_off != UINT32_MAX || fb_info->indirect_iova != 0ULL)) dw += 8u * 20u + 16u;
    if (!draw.is_indirect && draw.primitive_type == A830_PRIM_TRIANGLE && draw.vertex_count > 65535u) {
        const uint64_t chunks = (static_cast<uint64_t>(draw.vertex_count) + 49151ULL) / 49152ULL;
        dw += static_cast<uint32_t>(std::min<uint64_t>(chunks * 32ULL, 131072ULL));
    }
    return dw;
}

static a830_status_t emit_configured_draw_a830(EmitContext &ctx,
                                               a830_draw_desc_t &draw,
                                               const PassFbFetchInfo *fb_info,
                                               CabiPipelineState *pipe_st,
                                               const CabiVfdState *vfd_st,
                                               uint32_t pass_idx,
                                               uint32_t &draw_idx,
                                               uint8_t skip_pso_immutable = 0u,
                                               uint8_t skip_sp_config = 0u,
                                               uint64_t desired_sds_va = 0ULL,
                                               uint32_t desired_sds_dwords = 0u,
                                               bool gfx_bl_uche_write = false,
                                               uint8_t use_dirty_mask = 0u,
                                               uint32_t dirty_mask = A830_DRAW_DIRTY_ALL,
                                               uint8_t *out_lrz_changed = nullptr) {
    if (!ensure_stream_scratch_capacity(ctx, estimate_draw_ib_dwords(ctx, draw, vfd_st, fb_info) + 32u)) {
        return A830_ERR_CAPACITY;
    }
    const bool rp_use_gmem = (pipe_st && pipe_st->valid && pipe_st->tmpl.rp_use_gmem != 0u);
    uint32_t fb_ntex = 0u;
    if (draw.fs && draw.fs->uses_fb_fetch && fb_info && fb_info->active &&
        (fb_info->ib2_base_off != UINT32_MAX || fb_info->indirect_iova != 0ULL)) {
        for (uint32_t rt = 0u; rt < 8u; ++rt) {
            if ((draw.fs->fb_fetch_mask & (1u << rt)) != 0u) fb_ntex = rt + 1u;
        }
        if (fb_ntex > 8u) fb_ntex = 8u;
    }
    /* 0. Emit fb_fetch barrier BEFORE bindless updates and CP_SET_DRAW_STATE so
     *    barriers never sit between CP_SET_DRAW_STATE and CP_DRAW_* (Turnip parity). */
    const uint32_t saved_barrier = draw.memory_barrier_mask;
    const bool need_fb_barrier =
        ((saved_barrier & A830_BARRIER_FB_FETCH) != 0u) ||
        (fb_ntex > 0u && draw_idx > 0u);
    if (need_fb_barrier) {
        a830_status_t fst = a830_pm4_emit_fb_fetch_barrier(&ctx.stream, rp_use_gmem);
        if (fst != A830_OK) return fst;
        draw.memory_barrier_mask &= ~A830_BARRIER_FB_FETCH;
    }

    /* 1. Sync dirty GFX bindless bases BEFORE SP_UPDATE_CNTL (zero SP_UPDATE_CNTL here!) */
    bool wrote_bl = false;
    uint8_t dmask = ctx.gfx.bl_dirty_mask;
    while (dmask != 0u) {
        const uint32_t sl = static_cast<uint32_t>(__builtin_ctz(dmask));
        dmask &= static_cast<uint8_t>(dmask - 1u);
        if (ctx.gfx.bl_va[sl] != 0ULL) {
            if ((ctx.gfx.bl_va[sl] & 0x3FULL) != 0ULL) return A830_ERR_INVALID_ARG;
            const uint64_t encoded = pm4_a830_pack_bindless_base_desc(
                ctx.gfx.bl_va[sl], PM4_A830_BINDLESS_DESC_64B);
            a830_status_t bst = a830_pm4_emit_reg64(
                &ctx.stream, PM4_A830_REG_SP_GFX_BINDLESS_BASE(sl), encoded);
            if (bst != A830_OK) return bst;
            wrote_bl = true;
        }
    }
    if (wrote_bl) {
        a830_status_t ist = a830_pm4_emit_reg(
            &ctx.stream, PM4_A830_REG_SP_GFX_BINDLESS_INVALIDATE, 1u);
        if (ist != A830_OK) return ist;
    }
    ctx.gfx.bl_dirty_mask = 0u;

    /* 1b. Lazily bind/disable pre-baked PSO CP_SET_DRAW_STATE group 0 right before draw
     *     (strictly AFTER any fb_fetch barrier, avoiding wasted packets on culled draws). */
    if (desired_sds_va != 0ULL && desired_sds_dwords > 0u) {
        if (ctx.active_sds_va != desired_sds_va || ctx.active_sds_dwords != desired_sds_dwords) {
            const uint32_t sds_pkt[3] = {
                (desired_sds_dwords & 0xFFFFu) | (1u << 16u) /* DIRTY */ | (7u << 20u) /* BIN|GMEM|SYSMEM */,
                static_cast<uint32_t>(desired_sds_va & 0xFFFFFFFFULL),
                static_cast<uint32_t>(desired_sds_va >> 32u)
            };
            const a830_status_t sst = a830_pm4_emit_pkt7(
                &ctx.stream, A830_CP_SET_DRAW_STATE, sds_pkt, 3u);
            if (sst != A830_OK) {
                draw.memory_barrier_mask = saved_barrier;
                return sst;
            }
            ctx.active_sds_va = desired_sds_va;
            ctx.active_sds_dwords = desired_sds_dwords;
            if (ctx.recording_gmem_ib2) ctx.gmem_ib2_used_sds = true;
        }
    } else if (ctx.active_sds_va != 0ULL) {
        const uint32_t dis_g0[3] = { (1u << 17u) /* DISABLE group 0 */, 0u, 0u };
        const a830_status_t dst = a830_pm4_emit_pkt7(
            &ctx.stream, A830_CP_SET_DRAW_STATE, dis_g0, 3u);
        if (dst != A830_OK) {
            draw.memory_barrier_mask = saved_barrier;
            return dst;
        }
        ctx.active_sds_va = 0ULL;
        ctx.active_sds_dwords = 0u;
    }

    /* 2. Build CABI delayed state payload in-place on pipe_st->tmpl (eliminates 1.66 KiB
     *    stack struct copy + unconditional 16-slot VFD/UBO memcpy per draw!). */
    a830_pm4_cabi_const_span_t vs_spans_fixed[32];
    a830_pm4_cabi_const_span_t fs_spans_fixed[32];
    const uint32_t vs_span_cnt = build_const_spans_fixed(
        ctx.gfx.vs_const, vs_spans_fixed, 32u, ctx.vs_spans_overflow);
    const uint32_t fs_span_cnt = build_const_spans_fixed(
        ctx.gfx.fs_const, fs_spans_fixed, 32u, ctx.fs_spans_overflow);

    a830_pm4_cabi_draw_state_t fallback_cabi{};
    a830_pm4_cabi_draw_state_t &cabi = (pipe_st && pipe_st->valid) ? pipe_st->tmpl : fallback_cabi;
    const uint8_t saved_neg1_to_1 = cabi.depth_clip_neg1_to_1;
    const uint8_t saved_vp_xform  = cabi.vp_xform_disable;
    const uint8_t saved_znear     = cabi.znear_clip_disable;
    const uint8_t saved_zfar      = cabi.zfar_clip_disable;

    cabi.skip_pso_immutable = skip_pso_immutable;
    cabi.skip_sp_config = skip_sp_config;
    cabi.use_dirty_mask = use_dirty_mask;
    cabi.dirty_mask = dirty_mask;
    cabi.out_lrz_changed = out_lrz_changed;
    /* MAPS-B5: dynamic clip state (viewport flags / SET_DEPTH_BIAS) over the PSO template. */
    if (ctx.dyn_neg1_to_1_valid) {
        cabi.depth_clip_neg1_to_1 =
            static_cast<uint8_t>(saved_neg1_to_1 | ctx.dyn_neg1_to_1);
    }
    if (ctx.dyn_clip_valid) {
        cabi.vp_xform_disable = static_cast<uint8_t>(ctx.dyn_vp_xform_disable);
        cabi.znear_clip_disable = static_cast<uint8_t>(ctx.dyn_znear_clip_disable);
        cabi.zfar_clip_disable = static_cast<uint8_t>(ctx.dyn_zfar_clip_disable);
    }
    cabi.vs_const_spans = (vs_span_cnt == 0u)
        ? nullptr
        : ((vs_span_cnt <= 32u) ? vs_spans_fixed : ctx.vs_spans_overflow.data());
    cabi.vs_const_span_count = vs_span_cnt;
    cabi.vs_const_max_vec4 = ctx.gfx.vs_const.max_vec4;
    cabi.fs_const_spans = (fs_span_cnt == 0u)
        ? nullptr
        : ((fs_span_cnt <= 32u) ? fs_spans_fixed : ctx.fs_spans_overflow.data());
    cabi.fs_const_span_count = fs_span_cnt;
    cabi.fs_const_max_vec4 = ctx.gfx.fs_const.max_vec4;
    cabi.vs_ubo_mask = ctx.gfx.vs_ubo_mask;
    if (ctx.gfx.vs_ubo_mask != 0u) {
        uint16_t um = ctx.gfx.vs_ubo_mask;
        while (um != 0u) {
            const uint32_t u = static_cast<uint32_t>(__builtin_ctz(um));
            um &= static_cast<uint16_t>(um - 1u);
            cabi.vs_ubo_desc[u][0] = ctx.gfx.vs_ubo_desc[u][0];
            cabi.vs_ubo_desc[u][1] = ctx.gfx.vs_ubo_desc[u][1];
        }
    }
    cabi.fs_ubo_mask = ctx.gfx.fs_ubo_mask;
    if (ctx.gfx.fs_ubo_mask != 0u) {
        uint16_t um = ctx.gfx.fs_ubo_mask;
        while (um != 0u) {
            const uint32_t u = static_cast<uint32_t>(__builtin_ctz(um));
            um &= static_cast<uint16_t>(um - 1u);
            cabi.fs_ubo_desc[u][0] = ctx.gfx.fs_ubo_desc[u][0];
            cabi.fs_ubo_desc[u][1] = ctx.gfx.fs_ubo_desc[u][1];
        }
    }

    if (vfd_st && vfd_st->attr_count > 0u) {
        const uint32_t bc = std::min<uint32_t>(vfd_st->binding_count, 16u);
        const uint32_t ac = std::min<uint32_t>(vfd_st->attr_count, 16u);
        cabi.has_cabi_vfd = 1u;
        cabi.vfd_binding_count = bc;
        cabi.vfd_attr_count = ac;
        if (bc > 0u) {
            std::memcpy(cabi.vfd_vb_va, vfd_st->vb_va, bc * sizeof(uint64_t));
            std::memcpy(cabi.vfd_vb_size, vfd_st->vb_size, bc * sizeof(uint32_t));
            std::memcpy(cabi.vfd_vb_stride, vfd_st->vb_stride, bc * sizeof(uint32_t));
        }
        std::memcpy(cabi.vfd_fetch_instr, vfd_st->fetch_instr, ac * sizeof(uint32_t));
        std::memcpy(cabi.vfd_fetch_step_rate, vfd_st->fetch_step_rate, ac * sizeof(uint32_t));
        std::memcpy(cabi.vfd_dest_cntl, vfd_st->dest_cntl, ac * sizeof(uint32_t));
    } else {
        cabi.has_cabi_vfd = 0u;
        cabi.vfd_binding_count = 0u;
        cabi.vfd_attr_count = 0u;
    }

    cabi.fb_fetch_ntex = 0u;
    cabi.fb_fetch_use_indirect = 0u;
    cabi.fb_fetch_indirect_iova = 0ULL;
    cabi.out_fb_base_patch_off = nullptr;
    cabi.out_fb_load_patch_off = nullptr;
    uint32_t fb_base_patch_off = UINT32_MAX;
    uint32_t fb_load_patch_off = UINT32_MAX;
    if (fb_ntex > 0u) {
        cabi.fb_fetch_ntex = fb_ntex;
        if (fb_info->indirect_iova != 0ULL) {
            cabi.fb_fetch_indirect_iova = fb_info->indirect_iova;
        } else {
            cabi.fb_fetch_use_indirect = 1u;
            cabi.out_fb_base_patch_off = &fb_base_patch_off;
            cabi.out_fb_load_patch_off = &fb_load_patch_off;
        }
    }

    cabi.ib1_draw_breadcrumb = 0xD4A00000u | ((pass_idx & 0xFFu) << 12u) | (draw_idx & 0xFFFu);
    const a830_status_t st = a830_pm4_emit_draw_with_cabi_state(&ctx.stream, &draw, &cabi);
    cabi.depth_clip_neg1_to_1 = saved_neg1_to_1;
    cabi.vp_xform_disable     = saved_vp_xform;
    cabi.znear_clip_disable   = saved_znear;
    cabi.zfar_clip_disable    = saved_zfar;
    draw.memory_barrier_mask = saved_barrier;
    /* fix14 §2 A4: a 3D draw re-programs SP_PS_WAVE_CNTL and the bindless SP_CS_{SAMPLER,TEXMEMOBJ}
     * bases, so the hoisted compute constants are no longer guaranteed to be current. */
    if (st == A830_OK) {
        ctx.sp_const_regs_emitted = false;
        if (gfx_bl_uche_write) {
            ctx.cs_uche_dirty = true;
            ctx.barrier_uche_cleaned = false;
        }
        if (fb_ntex > 0u && fb_base_patch_off != UINT32_MAX && fb_load_patch_off != UINT32_MAX) {
            const uint32_t ib2_cnt = fb_ntex * 16u;
            if (ctx.recording_gmem_ib2) {
                /* Record self-patches inside gmem_ib2_body; relocated to ctx.ib2_words
                 * (segment_index = UINT32_MAX) once gmem_ib2_off is finalized. */
                A830Pm4Ib2Patch p_base{};
                p_base.segment_index = UINT32_MAX;
                p_base.ib1_word_offset = fb_base_patch_off;
                p_base.ib2_word_offset = fb_info->ib2_base_off;
                p_base.ib2_word_count = ib2_cnt;
                ctx.gmem_ib2_self_patches.push_back(p_base);

                A830Pm4Ib2Patch p_load{};
                p_load.segment_index = UINT32_MAX;
                p_load.ib1_word_offset = fb_load_patch_off;
                p_load.ib2_word_offset = fb_info->ib2_base_off;
                p_load.ib2_word_count = ib2_cnt;
                ctx.gmem_ib2_self_patches.push_back(p_load);
            } else {
                A830Pm4Ib2Patch p_base{};
                p_base.segment_index = ctx.ib_index;
                p_base.ib1_word_offset = fb_base_patch_off;
                p_base.ib2_word_offset = fb_info->ib2_base_off;
                p_base.ib2_word_count = ib2_cnt;
                ctx.ib2_patches.push_back(p_base);

                A830Pm4Ib2Patch p_load{};
                p_load.segment_index = ctx.ib_index;
                p_load.ib1_word_offset = fb_load_patch_off;
                p_load.ib2_word_offset = fb_info->ib2_base_off;
                p_load.ib2_word_count = ib2_cnt;
                ctx.ib2_patches.push_back(p_load);
            }
        }
        ++draw_idx;
    }
    return st;
}

static inline uint32_t typed_op_to_cb_opcode(a830::pm4::A830TypedOp op) {
    using a830::pm4::A830TypedOp;
    switch (op) {
    case A830TypedOp::Nop:                          return A830_CMD_NOP;
    case A830TypedOp::BeginPass:                    return A830_CMD_BEGIN_PASS;
    case A830TypedOp::EndPass:                      return A830_CMD_END_PASS;
    case A830TypedOp::BindRenderPipeline:           return A830_CMD_BIND_RENDER_PIPELINE;
    case A830TypedOp::SetViewportScissor:           return A830_CMD_SET_VIEWPORT_SCISSOR;
    case A830TypedOp::SetVertexBuffers:             return A830_CMD_SET_VERTEX_BUFFERS;
    case A830TypedOp::SetDepthStencilState:         return A830_CMD_SET_DEPTH_STENCIL_STATE;
    case A830TypedOp::SetBlendColor:                return A830_CMD_SET_BLEND_COLOR;
    case A830TypedOp::SetDepthBias:                 return A830_CMD_SET_DEPTH_BIAS;
    case A830TypedOp::SetGraphicsBindless:          return A830_CMD_SET_GRAPHICS_BINDLESS;
    case A830TypedOp::SetGraphicsConstantsRef:
    case A830TypedOp::SetGraphicsConstantsCopy:
    case A830TypedOp::SetGraphicsConstantsIndirect: return A830_CMD_SET_GRAPHICS_CONSTANTS;
    case A830TypedOp::SetShaderUbo:                 return A830_CMD_SET_SHADER_UBO;
    case A830TypedOp::DrawPrimitives:               return A830_CMD_DRAW_PRIMITIVES;
    case A830TypedOp::DrawIndexedPrimitives:        return A830_CMD_DRAW_INDEXED_PRIMITIVES;
    case A830TypedOp::DrawPrimitivesIndirect:       return A830_CMD_DRAW_PRIMITIVES_INDIRECT;
    case A830TypedOp::DrawIndexedPrimitivesIndirect:return A830_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT;
    case A830TypedOp::Barrier:                      return A830_CMD_BARRIER;
    case A830TypedOp::BlitFillBuffer:               return A830_CMD_BLIT_FILL_BUFFER;
    case A830TypedOp::BlitCopyBuffer:               return A830_CMD_BLIT_COPY_BUFFER;
    case A830TypedOp::BlitClearTexture:             return A830_CMD_BLIT_CLEAR_TEXTURE;
    case A830TypedOp::BlitCopyTexture:              return A830_CMD_BLIT_COPY_TEXTURE;
    case A830TypedOp::BlitCopyBufferToTexture:      return A830_CMD_BLIT_COPY_BUFFER_TO_TEXTURE;
    case A830TypedOp::BlitCopyTextureToBuffer:      return A830_CMD_BLIT_COPY_TEXTURE_TO_BUFFER;
    case A830TypedOp::BlitGenerateMipmaps:          return A830_CMD_BLIT_GENERATE_MIPMAPS;
    case A830TypedOp::WriteTimestamp:               return A830_CMD_WRITE_TIMESTAMP;
    case A830TypedOp::WaitFence:                    return A830_CMD_WAIT_FENCE;
    case A830TypedOp::SignalFence:                  return A830_CMD_SIGNAL_FENCE;
    case A830TypedOp::PresentScanout:               return A830_CMD_PRESENT_SCANOUT;
    }
    return A830_CMD_NOP;
}

struct RecordBatchSource {
    static constexpr bool kTyped = false;
    const A830CommandRecord *commands;
    const uint8_t *payload_base;
    const A830ResourceDescriptor *resources;
    uint32_t res_count;
    uint32_t cmd_count;

    uint32_t begin_ci() const { return 0u; }
    uint32_t end_ci() const { return cmd_count; }
    uint32_t opcode(uint32_t ci) const { return commands[ci].opcode; }
    const uint8_t *payload_ptr(uint32_t off) const { return payload_base + off; }
    void add_refs(EmitContext &ctx, uint32_t ci) const {
        if (!ctx.skip_reloc_tables) add_cmd_refs(ctx, commands[ci], resources, res_count);
    }
    const A830ResourceDescriptor *find_res(uint64_t va) const {
        return find_resource_by_va(resources, res_count, va);
    }
    uint32_t resource_count() const { return res_count; }
    const A830ResourceDescriptor *resource_at(uint32_t i) const { return &resources[i]; }
    uint64_t begin_pass_flags(uint32_t ci) const { return commands[ci].inline_args[2]; }
    bool load_rp_begin(uint32_t ci, A830RenderPassBeginPayload &out) const {
        if (commands[ci].payload_bytes < sizeof(A830RenderPassBeginPayload)) return false;
        std::memcpy(&out, payload_base + commands[ci].payload_offset, sizeof(out));
        return true;
    }
    uint32_t find_pass_end(uint32_t ci, A830EmitStatus &out_err, uint32_t &err_ci, const char *&err_msg) const {
        uint32_t eci = ci + 1u;
        while (eci < cmd_count && commands[eci].opcode != A830_CMD_END_PASS) {
            if (commands[eci].opcode == A830_CMD_BEGIN_PASS) {
                out_err = A830_EMIT_ERR_INVALID_ARGUMENT;
                err_ci = eci;
                err_msg = "nested pass";
                return cmd_count;
            }
            ++eci;
        }
        if (eci >= cmd_count) {
            out_err = A830_EMIT_ERR_INVALID_ARGUMENT;
            err_ci = ci;
            err_msg = "unclosed pass";
        }
        return eci;
    }
    bool load_rp_resolve(uint32_t ci, uint32_t /*r_idx*/, size_t &resolve_off,
                         A830RenderPassAttachmentDesc &out) const {
        if (resolve_off + sizeof(A830RenderPassAttachmentDesc) > commands[ci].payload_bytes) return false;
        std::memcpy(&out, payload_base + commands[ci].payload_offset + resolve_off, sizeof(out));
        resolve_off += sizeof(A830RenderPassAttachmentDesc);
        return true;
    }
    bool load_rp_sep_stencil(uint32_t ci, size_t resolve_off,
                             A830RenderPassAttachmentDesc &out) const {
        if (resolve_off + sizeof(A830RenderPassAttachmentDesc) > commands[ci].payload_bytes) return false;
        std::memcpy(&out, payload_base + commands[ci].payload_offset + resolve_off, sizeof(out));
        return true;
    }
    uint64_t scan_cmd_words_upper(uint32_t scan) const {
        return (static_cast<uint64_t>(commands[scan].payload_bytes) + 3ULL) / 4ULL + 32ULL;
    }
    void scan_pso(uint32_t scan, bool &pass_uses_fb_fetch, uint32_t &pass_fb_fetch_mask,
                  bool &pass_uses_blend, uint32_t &cur_pso_write_mask) const {
        if (commands[scan].payload_bytes < sizeof(A830RenderPipelinePayload)) return;
        A830RenderPipelinePayload spl{};
        const uint8_t *pptr = payload_base + commands[scan].payload_offset;
        std::memcpy(&spl, pptr, sizeof(spl));
        const uint32_t fbm = (spl.fs_flags >> 8u) & 0xFFu;
        if (fbm != 0u) {
            pass_uses_fb_fetch = true;
            pass_fb_fetch_mask |= fbm;
        }
        if (spl.blend_enable != 0u) pass_uses_blend = true;
        const size_t off_mrt_ext = sizeof(A830RenderPipelinePayload);
        const size_t off_link_ext = off_mrt_ext + sizeof(A830RenderPipelineMrtExtPayload);
        const size_t off_ext2 = off_link_ext + sizeof(A830RenderPipelineLinkageExtPayload);
        uint32_t raw_cm = 0u;
        if (commands[scan].payload_bytes >= off_ext2 + sizeof(A830RenderPipelineExt2Payload)) {
            A830RenderPipelineExt2Payload sext2{};
            std::memcpy(&sext2, pptr + off_ext2, sizeof(sext2));
            raw_cm = sext2.reserved0;
        }
        if (commands[scan].payload_bytes >= off_link_ext) {
            A830RenderPipelineMrtExtPayload smrt{};
            std::memcpy(&smrt, pptr + off_mrt_ext, sizeof(smrt));
            const uint32_t mc = std::min<uint32_t>(smrt.mrt_count, 8u);
            for (uint32_t mi = 0u; mi < mc; ++mi) {
                if (smrt.mrts[mi].blend_enable != 0u) pass_uses_blend = true;
                const uint32_t cm_i = (raw_cm >> (mi * 4u)) & 0xFu;
                if (smrt.mrts[mi].pixel_format != A830_CB_FMT_NONE &&
                    (smrt.mrts[mi].color_write_mask & 0xFu) != 0u &&
                    (smrt.mrts[mi].ps_output_regid != 0xFCu || cm_i != 0u)) {
                    cur_pso_write_mask |= (1u << mi);
                }
            }
        } else if ((spl.color_write_mask & 0xFu) != 0u &&
                   ((spl.ps_output_regid & 0xFFu) != 0xFCu || (raw_cm & 0xFu) != 0u)) {
            cur_pso_write_mask |= 1u;
        }
    }
    uint32_t scan_draw_count(uint32_t scan, uint32_t sop) const {
        uint32_t cmd_draws = 1u;
        if (sop == A830_CMD_DRAW_PRIMITIVES_INDIRECT) {
            cmd_draws = static_cast<uint32_t>(commands[scan].inline_args[1] >> 32u);
        } else if (sop == A830_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT) {
            cmd_draws = static_cast<uint32_t>(commands[scan].inline_args[3] >> 32u);
        }
        return cmd_draws ? cmd_draws : 1u;
    }
    bool load_pso(uint32_t ci, A830RenderPipelinePayload &pl_tmp,
                  A830RenderPipelineMrtExtPayload &mrt_tmp,
                  A830RenderPipelineLinkageExtPayload &link_tmp,
                  A830RenderPipelineExt2Payload &ext2_tmp,
                  const A830RenderPipelinePayload *&pl_ptr,
                  const A830RenderPipelineMrtExtPayload *&mrt_ptr,
                  const A830RenderPipelineLinkageExtPayload *&link_ptr,
                  const A830RenderPipelineExt2Payload *&ext2_ptr,
                  uint64_t &sds_va, uint32_t &sds_dwords) const {
        const A830CommandRecord &c = commands[ci];
        if (c.payload_bytes < sizeof(A830RenderPipelinePayload)) return false;
        const uint8_t *cur_ptr = payload_base + c.payload_offset;
        std::memcpy(&pl_tmp, cur_ptr, sizeof(pl_tmp));
        pl_ptr = &pl_tmp;
        mrt_ptr = nullptr;
        link_ptr = nullptr;
        ext2_ptr = nullptr;
        const uint32_t off_mrt = static_cast<uint32_t>(sizeof(A830RenderPipelinePayload));
        const uint32_t off_link = off_mrt + static_cast<uint32_t>(sizeof(A830RenderPipelineMrtExtPayload));
        const uint32_t off_ext2 = off_link + static_cast<uint32_t>(sizeof(A830RenderPipelineLinkageExtPayload));
        if (c.payload_bytes >= off_link) {
            std::memcpy(&mrt_tmp, cur_ptr + off_mrt, sizeof(mrt_tmp));
            mrt_ptr = &mrt_tmp;
        }
        if (c.payload_bytes >= off_ext2) {
            std::memcpy(&link_tmp, cur_ptr + off_link, sizeof(link_tmp));
            link_ptr = &link_tmp;
        }
        if (c.payload_bytes >= off_ext2 + sizeof(A830RenderPipelineExt2Payload)) {
            std::memcpy(&ext2_tmp, cur_ptr + off_ext2, sizeof(ext2_tmp));
            ext2_ptr = &ext2_tmp;
        }
        sds_va = c.inline_args[2];
        sds_dwords = static_cast<uint32_t>(c.inline_args[3] & 0xFFFFu);
        return true;
    }
    const A830ViewportScissorPayload *load_vp(uint32_t ci, A830ViewportScissorPayload &tmp) const {
        if (commands[ci].payload_bytes < sizeof(tmp)) return nullptr;
        std::memcpy(&tmp, payload_base + commands[ci].payload_offset, sizeof(tmp));
        return &tmp;
    }
    const A830DepthStencilPayload *load_ds(uint32_t ci, A830DepthStencilPayload &tmp) const {
        if (commands[ci].payload_bytes < sizeof(tmp)) return nullptr;
        std::memcpy(&tmp, payload_base + commands[ci].payload_offset, sizeof(tmp));
        return &tmp;
    }
    const A830VertexInputPayload *load_vtx(uint32_t ci, A830VertexInputPayload &tmp) const {
        if (commands[ci].payload_bytes < sizeof(tmp)) return nullptr;
        std::memcpy(&tmp, payload_base + commands[ci].payload_offset, sizeof(tmp));
        return &tmp;
    }
    void get_blend_color(uint32_t ci, float out[4]) const {
        const A830CommandRecord &c = commands[ci];
        const uint32_t r = static_cast<uint32_t>(c.inline_args[0] & 0xFFFFFFFFu);
        const uint32_t g = static_cast<uint32_t>(c.inline_args[0] >> 32u);
        const uint32_t b = static_cast<uint32_t>(c.inline_args[1] & 0xFFFFFFFFu);
        const uint32_t a = static_cast<uint32_t>(c.inline_args[1] >> 32u);
        std::memcpy(&out[0], &r, 4u);
        std::memcpy(&out[1], &g, 4u);
        std::memcpy(&out[2], &b, 4u);
        std::memcpy(&out[3], &a, 4u);
    }
    void get_gfx_bindless(uint32_t ci, uint32_t &slot, uint64_t &va, bool &uche_write) const {
        const A830CommandRecord &c = commands[ci];
        slot = static_cast<uint32_t>(c.inline_args[0]);
        va = c.inline_args[1];
        uche_write = (c.flags & A830_CMD_FLAG_REQUIRES_CACHE_FLUSH) != 0u;
    }
    void get_gfx_consts(uint32_t ci, uint32_t &stage, uint32_t &dst_off, bool &is_indirect,
                        uint64_t &src_va, uint32_t &num_vec4s,
                        const uint8_t *&data_ptr, uint32_t &data_bytes) const {
        const A830CommandRecord &c = commands[ci];
        stage = static_cast<uint32_t>(c.inline_args[0]);
        dst_off = static_cast<uint32_t>(c.inline_args[1]);
        is_indirect = (c.payload_bytes == 0u && c.inline_args[2] != 0ULL && c.inline_args[3] != 0ULL);
        src_va = c.inline_args[2];
        num_vec4s = static_cast<uint32_t>(c.inline_args[3]);
        data_ptr = payload_base + c.payload_offset;
        data_bytes = c.payload_bytes;
    }
    void get_shader_ubo(uint32_t ci, uint32_t &stage, uint32_t &idx, uint64_t &va, uint64_t &sz) const {
        const A830CommandRecord &c = commands[ci];
        stage = static_cast<uint32_t>(c.inline_args[0]);
        idx = static_cast<uint32_t>(c.inline_args[1]);
        va = c.inline_args[2];
        sz = c.inline_args[3];
    }
    void get_depth_bias(uint32_t ci, float &bias, float &slope, float &clamp,
                        uint32_t &clip_clamp, uint32_t &db_flags) const {
        const A830CommandRecord &c = commands[ci];
        const uint32_t bias_u = static_cast<uint32_t>(c.inline_args[0] & 0xFFFFFFFFu);
        const uint32_t slope_u = static_cast<uint32_t>(c.inline_args[0] >> 32u);
        const uint32_t clamp_u = static_cast<uint32_t>(c.inline_args[1] & 0xFFFFFFFFu);
        clip_clamp = static_cast<uint32_t>(c.inline_args[1] >> 32u);
        db_flags = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
        std::memcpy(&bias, &bias_u, sizeof(bias));
        std::memcpy(&slope, &slope_u, sizeof(slope));
        std::memcpy(&clamp, &clamp_u, sizeof(clamp));
    }
    void get_draw_prim(uint32_t ci, uint32_t &prim, uint32_t &vstart, uint32_t &vcnt,
                       uint32_t &icnt, uint32_t &binst) const {
        const A830CommandRecord &c = commands[ci];
        prim = static_cast<uint32_t>(c.inline_args[0]);
        vstart = static_cast<uint32_t>(c.inline_args[1] & 0xFFFFFFFFu);
        vcnt = static_cast<uint32_t>(c.inline_args[1] >> 32u);
        icnt = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
        binst = static_cast<uint32_t>(c.inline_args[2] >> 32u);
    }
    void get_draw_idx(uint32_t ci, uint64_t &idx_va, uint64_t &idx_sz, uint32_t &prim,
                      uint32_t &idx_type, uint32_t &cnt, uint32_t &icnt, int32_t &bvert,
                      uint32_t &binst, bool &has_pr, uint32_t &pr_flags, uint32_t &pr_idx) const {
        const A830CommandRecord &c = commands[ci];
        idx_va = c.inline_args[0];
        idx_sz = c.inline_args[4];
        prim = static_cast<uint32_t>(c.inline_args[1] & 0xFFFFFFFFu);
        idx_type = static_cast<uint32_t>(c.inline_args[1] >> 32u);
        cnt = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
        icnt = static_cast<uint32_t>(c.inline_args[2] >> 32u);
        bvert = static_cast<int32_t>(c.inline_args[3] & 0xFFFFFFFFu);
        binst = static_cast<uint32_t>(c.inline_args[3] >> 32u);
        has_pr = c.payload_bytes >= 8u;
        if (has_pr) {
            uint32_t pr_words[2]{};
            std::memcpy(pr_words, payload_base + c.payload_offset, 8u);
            pr_flags = pr_words[0];
            pr_idx = pr_words[1];
        } else {
            pr_flags = 0u;
            pr_idx = 0u;
        }
    }
    void get_draw_ind(uint32_t ci, uint64_t &ind_va, uint32_t &prim,
                      uint32_t &draw_cnt, uint32_t &stride) const {
        const A830CommandRecord &c = commands[ci];
        ind_va = c.inline_args[0];
        prim = static_cast<uint32_t>(c.inline_args[1] & 0xFFFFFFFFu);
        draw_cnt = static_cast<uint32_t>(c.inline_args[1] >> 32u);
        stride = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
    }
    void get_draw_idx_ind(uint32_t ci, uint64_t &idx_va, uint64_t &ind_va, uint32_t &prim,
                          uint32_t &idx_type, uint32_t &max_idx, uint32_t &draw_cnt, uint32_t &stride,
                          bool &has_pr, uint32_t &pr_flags, uint32_t &pr_idx) const {
        const A830CommandRecord &c = commands[ci];
        idx_va = c.inline_args[0];
        ind_va = c.inline_args[1];
        prim = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
        idx_type = static_cast<uint32_t>(c.inline_args[2] >> 32u);
        max_idx = static_cast<uint32_t>(c.inline_args[3] & 0xFFFFFFFFu);
        draw_cnt = static_cast<uint32_t>(c.inline_args[3] >> 32u);
        stride = static_cast<uint32_t>(c.inline_args[4] & 0xFFFFFFFFu);
        has_pr = c.payload_bytes >= 8u;
        if (has_pr) {
            uint32_t pr_words[2]{};
            std::memcpy(pr_words, payload_base + c.payload_offset, 8u);
            pr_flags = pr_words[0];
            pr_idx = pr_words[1];
        } else {
            pr_flags = 0u;
            pr_idx = 0u;
        }
    }
    void get_barrier(uint32_t ci, uint32_t &flags, uint32_t &pass_id,
                     uint64_t &src_s, uint64_t &dst_s, uint32_t &res_hints) const {
        const A830CommandRecord &c = commands[ci];
        flags = c.flags;
        pass_id = c.pass_id;
        src_s = c.inline_args[0];
        dst_s = c.inline_args[1];
        res_hints = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
    }
    void get_fill_buf(uint32_t ci, uint64_t &dst_va, uint64_t &size_bytes, uint32_t &fill_dw) const {
        const A830CommandRecord &c = commands[ci];
        dst_va = c.inline_args[0];
        size_bytes = c.inline_args[1];
        fill_dw = static_cast<uint32_t>(c.inline_args[2]);
    }
    void get_copy_buf(uint32_t ci, uint64_t &src_va, uint64_t &dst_va, uint64_t &size_bytes) const {
        const A830CommandRecord &c = commands[ci];
        src_va = c.inline_args[0];
        dst_va = c.inline_args[1];
        size_bytes = c.inline_args[2];
    }
    void get_clear_tex(uint32_t ci, uint64_t &dst_va, uint32_t &w, uint32_t &h,
                       uint32_t &stride, uint16_t &fmt, uint16_t &layout, float cf[4]) const {
        const A830CommandRecord &c = commands[ci];
        dst_va = c.inline_args[0];
        w = static_cast<uint32_t>(c.inline_args[1] & 0xFFFFFFFFu);
        h = static_cast<uint32_t>(c.inline_args[1] >> 32u);
        stride = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
        fmt = static_cast<uint16_t>((c.inline_args[2] >> 32u) & 0xFFFFu);
        layout = static_cast<uint16_t>((c.inline_args[2] >> 48u) & 0xFFFFu);
        uint32_t cw[4] = {
            static_cast<uint32_t>(c.inline_args[3] & 0xFFFFFFFFu),
            static_cast<uint32_t>(c.inline_args[3] >> 32u),
            static_cast<uint32_t>(c.inline_args[4] & 0xFFFFFFFFu),
            static_cast<uint32_t>(c.inline_args[4] >> 32u),
        };
        std::memcpy(cf, cw, sizeof(cw));
    }
    void get_copy_tex(uint32_t ci, a830::pm4::A830TypedTexCopy &out) const {
        const A830CommandRecord &c = commands[ci];
        out.srcVa = c.inline_args[0];
        out.dstVa = c.inline_args[1];
        out.copyW = static_cast<uint32_t>(c.inline_args[2] & 0xFFFFFFFFu);
        out.copyH = static_cast<uint32_t>(c.inline_args[2] >> 32u);
        out.srcStride = static_cast<uint32_t>(c.inline_args[3] & 0xFFFFFFFFu);
        out.dstStride = static_cast<uint32_t>(c.inline_args[3] >> 32u);
        out.srcFmt = static_cast<uint16_t>(c.inline_args[4] & 0xFFFFu);
        out.dstFmt = static_cast<uint16_t>((c.inline_args[4] >> 16u) & 0xFFFFu);
        out.srcLayout = static_cast<uint16_t>((c.inline_args[4] >> 32u) & 0xFFFFu);
        out.dstLayout = static_cast<uint16_t>((c.inline_args[4] >> 48u) & 0xFFFFu);
        out.extKind = 0u;
        if (c.payload_bytes >= 32u && payload_base != nullptr) {
            uint32_t re[11]{};
            const size_t copy_n = (c.payload_bytes >= sizeof(re)) ? sizeof(re) : 32u;
            std::memcpy(re, payload_base + c.payload_offset, copy_n);
            out.srcX = re[0]; out.srcY = re[1]; out.srcW = re[2]; out.srcH = re[3];
            out.dstX = re[4]; out.dstY = re[5]; out.dstW = re[6]; out.dstH = re[7];
            if (c.payload_bytes >= sizeof(re)) {
                out.extKind = 2u;
                out.dstCopyW = re[8];
                out.dstCopyH = re[9];
                out.a2dRotate = re[10];
            } else {
                out.extKind = 1u;
            }
        }
    }
    const A830BufferTextureCopyPayload *load_buf_tex_copy(uint32_t ci, A830BufferTextureCopyPayload &tmp) const {
        if (commands[ci].payload_bytes < sizeof(tmp)) return nullptr;
        std::memcpy(&tmp, payload_base + commands[ci].payload_offset, sizeof(tmp));
        return &tmp;
    }
    const A830MipmapGenPayload *load_mip_gen(uint32_t ci, A830MipmapGenPayload &tmp) const {
        if (commands[ci].payload_bytes < sizeof(tmp)) return nullptr;
        std::memcpy(&tmp, payload_base + commands[ci].payload_offset, sizeof(tmp));
        return &tmp;
    }
    void get_fence_or_ts(uint32_t ci, uint64_t &iova, uint64_t &val) const {
        iova = commands[ci].inline_args[0];
        val = commands[ci].inline_args[1];
    }
};

struct TypedBatchSource {
    static constexpr bool kTyped = true;
    const a830::pm4::A830TypedBatch *batch;
    uint32_t cmd_begin;
    uint32_t cmd_end;

    uint32_t begin_ci() const { return cmd_begin; }
    uint32_t end_ci() const { return cmd_end; }
    uint32_t opcode(uint32_t ci) const { return typed_op_to_cb_opcode(batch->command(ci).op); }
    const uint8_t *payload_ptr(uint32_t) const { return nullptr; }
    void add_refs(EmitContext &, uint32_t) const {}
    const A830ResourceDescriptor *find_res(uint64_t) const { return nullptr; }
    uint32_t resource_count() const { return 0u; }
    const A830ResourceDescriptor *resource_at(uint32_t) const { return nullptr; }
    uint64_t begin_pass_flags(uint32_t ci) const {
        return batch->renderPass(batch->command(ci).u.pass.passIdx).beginFlags;
    }
    bool load_rp_begin(uint32_t ci, A830RenderPassBeginPayload &out) const {
        out = batch->renderPass(batch->command(ci).u.pass.passIdx).rp;
        return true;
    }
    uint32_t find_pass_end(uint32_t ci, A830EmitStatus &, uint32_t &, const char *&) const {
        const uint32_t eci = batch->renderPass(batch->command(ci).u.pass.passIdx).endCmdIdx;
#if defined(A830_PM4_HOST_TEST)
        assert(eci > ci && eci < cmd_end);
        assert(batch->command(eci).op == a830::pm4::A830TypedOp::EndPass);
#endif
        return eci;
    }
    bool load_rp_resolve(uint32_t ci, uint32_t r_idx, size_t &,
                         A830RenderPassAttachmentDesc &out) const {
        const auto &p = batch->renderPass(batch->command(ci).u.pass.passIdx);
#if defined(A830_PM4_HOST_TEST)
        assert(r_idx < p.resolveCount);
#endif
        out = p.resolves[r_idx];
        return true;
    }
    bool load_rp_sep_stencil(uint32_t ci, size_t, A830RenderPassAttachmentDesc &out) const {
        const auto &p = batch->renderPass(batch->command(ci).u.pass.passIdx);
        if (!p.hasSepStencil) return false;
        out = p.sepStencil;
        return true;
    }
    uint64_t scan_cmd_words_upper(uint32_t scan) const {
        using a830::pm4::A830TypedOp;
        const auto &c = batch->command(scan);
        uint32_t pb = 0u;
        switch (c.op) {
        case A830TypedOp::SetViewportScissor:           pb = static_cast<uint32_t>(sizeof(A830ViewportScissorPayload)); break;
        case A830TypedOp::SetDepthStencilState:         pb = static_cast<uint32_t>(sizeof(A830DepthStencilPayload)); break;
        case A830TypedOp::SetVertexBuffers:             pb = static_cast<uint32_t>(sizeof(A830VertexInputPayload)); break;
        case A830TypedOp::SetGraphicsConstantsRef:      pb = ((c.u.constRef.wordCount + 3u) & ~3u) * 4u; break;
        case A830TypedOp::SetGraphicsConstantsCopy:     pb = ((c.u.constCopy.wordCount + 3u) & ~3u) * 4u; break;
        case A830TypedOp::DrawIndexedPrimitives:
        case A830TypedOp::DrawIndexedPrimitivesIndirect:
            if ((c.flags & a830::pm4::A830_TYPED_FLAG_HAS_PRIM_RESTART) != 0u) pb = 8u;
            break;
        default: break;
        }
        return (static_cast<uint64_t>(pb) + 3ULL) / 4ULL + 32ULL;
    }
    void scan_pso(uint32_t scan, bool &pass_uses_fb_fetch, uint32_t &pass_fb_fetch_mask,
                  bool &pass_uses_blend, uint32_t &cur_pso_write_mask) const {
        const auto &b = *batch->command(scan).u.pipe.bundle;
        const uint32_t fbm = (b.pl.fs_flags >> 8u) & 0xFFu;
        if (fbm != 0u) {
            pass_uses_fb_fetch = true;
            pass_fb_fetch_mask |= fbm;
        }
        if (b.pl.blend_enable != 0u) pass_uses_blend = true;
        const uint32_t raw_cm = b.ext2.reserved0;
        const uint32_t mc = std::min<uint32_t>(b.mrt.mrt_count, 8u);
        for (uint32_t mi = 0u; mi < mc; ++mi) {
            if (b.mrt.mrts[mi].blend_enable != 0u) pass_uses_blend = true;
            const uint32_t cm_i = (raw_cm >> (mi * 4u)) & 0xFu;
            if (b.mrt.mrts[mi].pixel_format != A830_CB_FMT_NONE &&
                (b.mrt.mrts[mi].color_write_mask & 0xFu) != 0u &&
                (b.mrt.mrts[mi].ps_output_regid != 0xFCu || cm_i != 0u)) {
                cur_pso_write_mask |= (1u << mi);
            }
        }
    }
    uint32_t scan_draw_count(uint32_t scan, uint32_t sop) const {
        uint32_t cmd_draws = 1u;
        if (sop == A830_CMD_DRAW_PRIMITIVES_INDIRECT) {
            cmd_draws = batch->command(scan).u.drawInd.drawCount;
        } else if (sop == A830_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT) {
            cmd_draws = batch->command(scan).u.drawIdxInd.drawCount;
        }
        return cmd_draws ? cmd_draws : 1u;
    }
    bool load_pso(uint32_t ci, A830RenderPipelinePayload &,
                  A830RenderPipelineMrtExtPayload &,
                  A830RenderPipelineLinkageExtPayload &,
                  A830RenderPipelineExt2Payload &,
                  const A830RenderPipelinePayload *&pl_ptr,
                  const A830RenderPipelineMrtExtPayload *&mrt_ptr,
                  const A830RenderPipelineLinkageExtPayload *&link_ptr,
                  const A830RenderPipelineExt2Payload *&ext2_ptr,
                  uint64_t &sds_va, uint32_t &sds_dwords) const {
        const auto &c = batch->command(ci);
        const auto *b = c.u.pipe.bundle;
#if defined(A830_PM4_HOST_TEST)
        assert(b != nullptr);
#endif
        pl_ptr = &b->pl;
        mrt_ptr = &b->mrt;
        link_ptr = &b->link;
        ext2_ptr = &b->ext2;
        sds_va = c.u.pipe.sdsIova;
        sds_dwords = c.u.pipe.sdsDwords & 0xFFFFu;
        return true;
    }
    const A830ViewportScissorPayload *load_vp(uint32_t ci, A830ViewportScissorPayload &) const {
        return &batch->viewport(batch->command(ci).u.idx.index);
    }
    const A830DepthStencilPayload *load_ds(uint32_t ci, A830DepthStencilPayload &) const {
        return &batch->depthStencil(batch->command(ci).u.idx.index);
    }
    const A830VertexInputPayload *load_vtx(uint32_t ci, A830VertexInputPayload &) const {
        return &batch->vertexInput(batch->command(ci).u.idx.index);
    }
    void get_blend_color(uint32_t ci, float out[4]) const {
        const auto &b = batch->command(ci).u.blend;
        out[0] = b.r; out[1] = b.g; out[2] = b.b; out[3] = b.a;
    }
    void get_gfx_bindless(uint32_t ci, uint32_t &slot, uint64_t &va, bool &uche_write) const {
        const auto &c = batch->command(ci);
        slot = c.aux0;
        va = c.u.bindless.descTableIova;
        uche_write = (c.flags & a830::pm4::A830_TYPED_FLAG_CACHE_FLUSH) != 0u;
    }
    void get_gfx_consts(uint32_t ci, uint32_t &stage, uint32_t &dst_off, bool &is_indirect,
                        uint64_t &src_va, uint32_t &num_vec4s,
                        const uint8_t *&data_ptr, uint32_t &data_bytes) const {
        using a830::pm4::A830TypedOp;
        const auto &c = batch->command(ci);
        stage = c.aux0;
        if (c.op == A830TypedOp::SetGraphicsConstantsIndirect) {
            is_indirect = true;
            dst_off = c.u.constInd.dstVec4Off;
            src_va = c.u.constInd.srcVa;
            num_vec4s = c.u.constInd.numVec4s;
            data_ptr = nullptr;
            data_bytes = 0u;
        } else if (c.op == A830TypedOp::SetGraphicsConstantsRef) {
            is_indirect = false;
            dst_off = c.u.constRef.dstVec4Off;
            src_va = 0ULL;
            num_vec4s = 0u;
            data_ptr = reinterpret_cast<const uint8_t *>(c.u.constRef.words);
            data_bytes = c.u.constRef.wordCount * 4u;
        } else {
            is_indirect = false;
            dst_off = c.u.constCopy.dstVec4Off;
            src_va = 0ULL;
            num_vec4s = 0u;
            data_ptr = reinterpret_cast<const uint8_t *>(batch->constWordsData(c.u.constCopy.offsetWords));
            data_bytes = c.u.constCopy.wordCount * 4u;
        }
    }
    void get_shader_ubo(uint32_t ci, uint32_t &stage, uint32_t &idx, uint64_t &va, uint64_t &sz) const {
        const auto &c = batch->command(ci);
        stage = c.aux0;
        idx = c.aux1;
        va = c.u.ubo.va;
        sz = c.u.ubo.sizeBytes;
    }
    void get_depth_bias(uint32_t ci, float &bias, float &slope, float &clamp,
                        uint32_t &clip_clamp, uint32_t &db_flags) const {
        const auto &db = batch->command(ci).u.depthBias;
        bias = db.bias;
        slope = db.slope;
        clamp = db.clamp;
        clip_clamp = db.clipClamp;
        db_flags = db.dbFlags;
    }
    void get_draw_prim(uint32_t ci, uint32_t &prim, uint32_t &vstart, uint32_t &vcnt,
                       uint32_t &icnt, uint32_t &binst) const {
        const auto &c = batch->command(ci);
        prim = c.aux0;
        vstart = c.u.draw.vertexStart;
        vcnt = c.u.draw.vertexCount;
        icnt = c.u.draw.instanceCount;
        binst = c.u.draw.baseInstance;
    }
    void get_draw_idx(uint32_t ci, uint64_t &idx_va, uint64_t &idx_sz, uint32_t &prim,
                      uint32_t &idx_type, uint32_t &cnt, uint32_t &icnt, int32_t &bvert,
                      uint32_t &binst, bool &has_pr, uint32_t &pr_flags, uint32_t &pr_idx) const {
        const auto &c = batch->command(ci);
        idx_va = c.u.drawIdx.indexIova;
        idx_sz = c.u.drawIdx.indexBufBytes;
        prim = c.aux0;
        idx_type = c.aux1;
        cnt = c.u.drawIdx.indexCount;
        icnt = c.u.drawIdx.instanceCount;
        bvert = c.u.drawIdx.baseVertex;
        binst = c.u.drawIdx.baseInstance;
        has_pr = (c.flags & a830::pm4::A830_TYPED_FLAG_HAS_PRIM_RESTART) != 0u;
        if (has_pr) {
            const auto &pr = batch->primRestart(c.aux2);
            pr_flags = pr.flags;
            pr_idx = pr.index;
        } else {
            pr_flags = 0u;
            pr_idx = 0u;
        }
    }
    void get_draw_ind(uint32_t ci, uint64_t &ind_va, uint32_t &prim,
                      uint32_t &draw_cnt, uint32_t &stride) const {
        const auto &c = batch->command(ci);
        ind_va = c.u.drawInd.indirectIova;
        prim = c.aux0;
        draw_cnt = c.u.drawInd.drawCount;
        stride = c.u.drawInd.stride;
    }
    void get_draw_idx_ind(uint32_t ci, uint64_t &idx_va, uint64_t &ind_va, uint32_t &prim,
                          uint32_t &idx_type, uint32_t &max_idx, uint32_t &draw_cnt, uint32_t &stride,
                          bool &has_pr, uint32_t &pr_flags, uint32_t &pr_idx) const {
        const auto &c = batch->command(ci);
        idx_va = c.u.drawIdxInd.indexIova;
        ind_va = c.u.drawIdxInd.indirectIova;
        prim = c.aux0;
        idx_type = c.aux1;
        max_idx = c.u.drawIdxInd.maxIndices;
        draw_cnt = c.u.drawIdxInd.drawCount;
        stride = c.u.drawIdxInd.stride;
        has_pr = (c.flags & a830::pm4::A830_TYPED_FLAG_HAS_PRIM_RESTART) != 0u;
        if (has_pr) {
            const auto &pr = batch->primRestart(c.aux2);
            pr_flags = pr.flags;
            pr_idx = pr.index;
        } else {
            pr_flags = 0u;
            pr_idx = 0u;
        }
    }
    void get_barrier(uint32_t ci, uint32_t &flags, uint32_t &pass_id,
                     uint64_t &src_s, uint64_t &dst_s, uint32_t &res_hints) const {
        const auto &c = batch->command(ci);
        flags = ((c.flags & a830::pm4::A830_TYPED_FLAG_IN_PASS) ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : A830_CMD_FLAG_SAFE_SPLIT_POINT) |
                ((c.flags & a830::pm4::A830_TYPED_FLAG_CACHE_FLUSH) ? A830_CMD_FLAG_REQUIRES_CACHE_FLUSH : 0u) |
                ((c.flags & a830::pm4::A830_TYPED_FLAG_CACHE_INVALIDATE) ? A830_CMD_FLAG_REQUIRES_CACHE_INVALIDATE : 0u);
        pass_id = c.u.barrier.passId;
        src_s = c.u.barrier.srcStages;
        dst_s = c.u.barrier.dstStages;
        res_hints = c.u.barrier.resHints;
    }
    void get_fill_buf(uint32_t ci, uint64_t &dst_va, uint64_t &size_bytes, uint32_t &fill_dw) const {
        const auto &f = batch->command(ci).u.fillBuf;
        dst_va = f.dstVa;
        size_bytes = f.sizeBytes;
        fill_dw = f.fillDw;
    }
    void get_copy_buf(uint32_t ci, uint64_t &src_va, uint64_t &dst_va, uint64_t &size_bytes) const {
        const auto &cb = batch->command(ci).u.copyBuf;
        src_va = cb.srcVa;
        dst_va = cb.dstVa;
        size_bytes = cb.sizeBytes;
    }
    void get_clear_tex(uint32_t ci, uint64_t &dst_va, uint32_t &w, uint32_t &h,
                       uint32_t &stride, uint16_t &fmt, uint16_t &layout, float cf[4]) const {
        const auto &ct = batch->texClear(batch->command(ci).u.idx.index);
        dst_va = ct.dstVa;
        w = ct.width;
        h = ct.height;
        stride = ct.strideBytes;
        fmt = ct.nmFormat;
        layout = ct.layout;
        std::memcpy(cf, ct.rgbaBits, sizeof(ct.rgbaBits));
    }
    void get_copy_tex(uint32_t ci, a830::pm4::A830TypedTexCopy &out) const {
        out = batch->texCopy(batch->command(ci).u.idx.index);
    }
    const A830BufferTextureCopyPayload *load_buf_tex_copy(uint32_t ci, A830BufferTextureCopyPayload &) const {
        return &batch->bufTexCopy(batch->command(ci).u.idx.index);
    }
    const A830MipmapGenPayload *load_mip_gen(uint32_t ci, A830MipmapGenPayload &) const {
        return &batch->mipGen(batch->command(ci).u.idx.index);
    }
    void get_fence_or_ts(uint32_t ci, uint64_t &iova, uint64_t &val) const {
        const auto &f = batch->command(ci).u.fence;
        iova = f.iova;
        val = f.value;
    }
};

template <typename CmdSource>
static A830EmitStatus replay_pass_commands_tpl(EmitContext &ctx,
                                               const A830RenderPassBeginPayload &rp_pl,
                                               const a830_render_pass_desc_t &a830_rp,
                                               const CmdSource &src,
                                               uint32_t pass_begin_ci,
                                               uint32_t pass_end_ci,
                                               const PassFbFetchInfo *fb_info,
                                               uint32_t pass_idx,
                                               const TileClipRect *tile_clip) {
    uint32_t draw_idx = 0u;
    /* fix16 R2 B2-B2: the segment the pass body executes in must carry the pass's own
     * attachment refs — the pass-entry pre-split (4 Carbon §2d-2) can flush a remnant
     * between the main loop attaching BEGIN_PASS's refs and the first draw. Deduped per
     * segment (epoch hash), so a no-split pass is unaffected. */
    src.add_refs(ctx, pass_begin_ci);
    (void)rp_pl;
    a830_draw_desc_t draw{};
    /* MT-B5: dynamic clip state is per-tile-replay — GMEM multi-tile passes call this once
     * per tile, so reset here (not just at BEGIN_PASS): Tile (0,0)'s end-of-pass
     * SET_DEPTH_BIAS / SET_VIEWPORT_SCISSOR flags must never leak onto Tile 1..N-1's
     * Draw 0. (indirect_wfm_done stays per-pass.) */
    ctx.dyn_neg1_to_1_valid = false;
    ctx.dyn_neg1_to_1 = 0u;
    ctx.dyn_clip_valid = false;
    ctx.dyn_cull_valid = false;
    ctx.dyn_vp_xform_disable = 0u;
    ctx.dyn_znear_clip_disable = 0u;
    ctx.dyn_zfar_clip_disable = 0u;
    draw.primitive_type = A830_PRIM_TRIANGLE;
    draw.instance_count = 1u;
    draw.cull_mode = A830_CULL_NONE;
    draw.winding = A830_WINDING_CW; // Metal default: MTLWindingClockwise
    /* MAPS-B1: Metal defaults — before any A830_CMD_SET_DEPTH_STENCIL_STATE the stencil faces
     * are ALWAYS/KEEP with full masks (pm4-a740 sysmem_3d.cpp:3483-3535 convention), never
     * zero-initialized FUNC_NEVER/mask-0 that would kill every fragment. */
    draw.depth_stencil.depth_compare_func = A830_COMPARE_ALWAYS;
    draw.depth_stencil.front.compare_func = A830_COMPARE_ALWAYS;
    draw.depth_stencil.front.stencil_fail_op = A830_STENCIL_KEEP;
    draw.depth_stencil.front.depth_fail_op = A830_STENCIL_KEEP;
    draw.depth_stencil.front.depth_stencil_pass_op = A830_STENCIL_KEEP;
    draw.depth_stencil.front.read_mask = 0xFFu;
    draw.depth_stencil.front.write_mask = 0xFFu;
    draw.depth_stencil.back.compare_func = A830_COMPARE_ALWAYS;
    draw.depth_stencil.back.stencil_fail_op = A830_STENCIL_KEEP;
    draw.depth_stencil.back.depth_fail_op = A830_STENCIL_KEEP;
    draw.depth_stencil.back.depth_stencil_pass_op = A830_STENCIL_KEEP;
    draw.depth_stencil.back.read_mask = 0xFFu;
    draw.depth_stencil.back.write_mask = 0xFFu;
    draw.viewport.width = static_cast<double>(a830_rp.render_width);
    draw.viewport.height = static_cast<double>(a830_rp.render_height);
    draw.viewport.zfar = 1.0;
    draw.scissor.width = a830_rp.render_width;
    draw.scissor.height = a830_rp.render_height;

    a830_ir3_shader_t vs{};
    a830_ir3_shader_t fs{};
    bool has_pipe = false;
    ctx.vs_imm_scratch.clear();
    ctx.fs_imm_scratch.clear();
    CabiPipelineState pipe_st{};
    CabiVfdState vfd_st{};
    bool has_explicit_scissor = false;
    uint32_t tile_pending_barrier_mask = 0u;
    uint32_t emitted_pso_ci = UINT32_MAX;
    uint32_t emitted_vs_max_vec4 = 0u;
    uint32_t emitted_fs_max_vec4 = 0u;
    uint32_t emitted_sp_ps_ntex = 0u;
    uint32_t emitted_fs_nsamp = 0u;
    bool emitted_flip_winding = false;
    bool emitted_pr_valid = false;
    bool emitted_pr_en = false;
    uint32_t emitted_pr_idx = 0u;
    uint32_t pending_dirty = A830_DRAW_DIRTY_ALL;
    uint64_t desired_sds_va = 0ULL;
    uint32_t desired_sds_dwords = 0u;

    auto should_skip_draw_for_tile = [&]() -> bool {
        const bool has_uav_side_effects =
            vs.num_images > 0u || vs.num_ssbos > 0u ||
            (draw.fs && (fs.num_images > 0u || fs.num_ssbos > 0u));
        /* G-P0-9: Empty 0x0 MTLScissorRect produces 0 rasterized fragments in both SYSMEM and
         * GMEM. Elide the draw completely when shaders have no SSBO/image side effects (if side
         * effects exist, a830_pm4_encoder.c emits inverted scissor (1,1)..(0,0), never 0x7FFF). */
        if (has_explicit_scissor && (draw.scissor.width == 0u || draw.scissor.height == 0u)) {
            return !has_uav_side_effects;
        }
        if (!tile_clip || !tile_clip->active || !has_explicit_scissor) return false;
        /* Never cull draws in color-less passes or if shader has SSBO/image side effects */
        if (a830_rp.color_count == 0u || has_uav_side_effects) {
            return false;
        }
        const uint64_t sx0 = draw.scissor.x;
        const uint64_t sy0 = draw.scissor.y;
        const uint64_t sx1 = sx0 + draw.scissor.width;
        const uint64_t sy1 = sy0 + draw.scissor.height;
        return (sx1 <= tile_clip->x0 || sx0 >= tile_clip->x1 ||
                sy1 <= tile_clip->y0 || sy0 >= tile_clip->y1);
    };

    /* fix16 R2 B2-B2 + R2-B2 review: the state a mid-pass split must re-attach, tracked as
     * ONE fixed active slot per state (overwritten by the latest bind) — NOT a growing
     * command history. An unbounded pass_state_cmds made reattach_bos exceed
     * kDefaultMaxBosPerIb (120) once a pass accumulated ~60 state updates, so every later
     * draw failed the BO-budget check and degenerated into 1-draw-per-segment splits.
     * Slots mirror the encoder's own state keys: bindless slot < 8, UBO stage x idx < 16,
     * indirect constants per 4-vec4 block (128 per stage; a direct span clears the blocks
     * it fully covers — direct is authoritative, same rule as block_indirect_va). */
    constexpr uint32_t kNoCi = UINT32_MAX;
    uint32_t act_pso_ci = kNoCi;
    uint32_t act_vfd_ci = kNoCi;
    uint32_t act_bl_ci[8];
    uint8_t gfx_bl_uche_write_mask = 0u;
    uint32_t act_ubo_ci[2][16];
    uint32_t act_ind_const_ci[2][128];
    for (uint32_t &v : act_bl_ci) v = kNoCi;
    for (auto &row : act_ubo_ci) { for (uint32_t &v : row) v = kNoCi; }
    for (auto &row : act_ind_const_ci) { for (uint32_t &v : row) v = kNoCi; }

    /* fix16 R2 B2-B1/B2-B2: the one sysmem mid-pass split. Before the outgoing segment
     * closes it forces the coherency clean (CCU color — draws dirty it without the cabi
     * shadow noticing — plus depth when the pass carries DS, and UCHE) through
     * flush_segment's own close-out; the fresh segment re-opens the pass as a LOAD
     * continuation (never re-clearing), re-arms the Gen8 sysmem VPC invariant, carries the
     * render-pass segment flag, and re-attaches every BO ref the pass depends on (pass
     * begin + active-slot state commands + this command). The +256 dw reservation covers the
     * continuation rp_begin (~232) and the rp_end reserve (24, B2-NB1). GMEM tile replay
     * keeps its own per-tile budget + bookends (mid-tile splits stay a hard error there),
     * so callers gate this on sysmem. */
    auto split_sysmem_midpass = [&](uint32_t need_dwords, uint32_t at_ci) -> A830EmitStatus {
        const bool sv_ccu = ctx.ccu_or_a2d_dirty;
        const bool sv_col = ctx.ccu_color_dirty;
        const bool sv_dep = ctx.ccu_depth_dirty;
        const bool sv_uche = ctx.cs_uche_dirty;
        const bool sv_gw = ctx.has_gpu_writes;
        const bool sv_bccu = ctx.barrier_ccu_cleaned;
        const bool sv_buche = ctx.barrier_uche_cleaned;
        const bool has_ds = a830_rp.depth_surface.bo != nullptr || a830_rp.stencil_surface.bo != nullptr;
        /* Mark the outgoing segment dirty so flush_segment's close-out clean runs
         * (EV_CCU_CLEAN_COLOR + DEPTH when DS + CACHE_CLEAN + WMW + WFI). */
        ctx.ccu_or_a2d_dirty = true;
        ctx.ccu_color_dirty = true;
        ctx.has_gpu_writes = true;
        if (has_ds) ctx.ccu_depth_dirty = true;
        ctx.barrier_ccu_cleaned = false;
        ctx.barrier_uche_cleaned = false;
        const uint32_t segs_before = ctx.ib_index;
        /* fix16 R2-B2: new_bos=0 — the replay loop head already added this command's refs
         * to cur_bos, so charging a re-attach estimate here would falsely halve the
         * current segment's BO budget; the BO-limit split still fires via
         * cur_bos > max_bos_per_ib inside ensure_room_or_split. */
        const A830EmitStatus st = ensure_room_or_split(ctx, need_dwords + 256u, 0u);
        if (ctx.ib_index == segs_before) {
            /* Room after all — undo the forced-clean marks. */
            ctx.ccu_or_a2d_dirty = sv_ccu;
            ctx.ccu_color_dirty = sv_col;
            ctx.ccu_depth_dirty = sv_dep;
            ctx.cs_uche_dirty = sv_uche;
            ctx.has_gpu_writes = sv_gw;
            ctx.barrier_ccu_cleaned = sv_bccu;
            ctx.barrier_uche_cleaned = sv_buche;
            return st;
        }
        if (st != A830_EMIT_OK) return st;
        emitted_pso_ci = kNoCi;
        emitted_vs_max_vec4 = 0u;
        emitted_fs_max_vec4 = 0u;
        emitted_sp_ps_ntex = 0u;
        emitted_fs_nsamp = 0u;
        emitted_pr_valid = false;
        pending_dirty = A830_DRAW_DIRTY_ALL;
        /* Fresh segment: pass flag + LOAD continuation of the pass + the Gen8 sysmem VPC
         * invariant, exactly like the pass entry (which re-clears only on LOAD_CLEAR). */
        ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_RENDER_PASS;
        a830_render_pass_desc_t cont_rp = a830_rp;
        for (uint32_t i = 0u; i < cont_rp.color_count && i < A830_MAX_COLOR_RTS; ++i) {
            if (cont_rp.color[i].surface.format != A830_FMT_INVALID) {
                cont_rp.color[i].load_action = A830_LOAD_LOAD;
            }
        }
        cont_rp.depth_load_action = A830_LOAD_LOAD;
        cont_rp.stencil_load_action = A830_LOAD_LOAD;
        a830_gmem_plan_t cont_plan{};
        cont_plan.valid = 1u;
        cont_plan.use_gmem = 0u;
        a830_status_t pst = a830_pm4_emit_render_pass_begin_planned(&ctx.stream, &cont_rp, &cont_plan);
        if (pst != A830_OK) return map_a830_status(pst);
        pst = a830_pm4_emit_reg(&ctx.stream, PM4_A830_REG_PC_POS_BUF_GMEM_SIZE, PM4_A830_SYSMEM_VPC_POS_BUF_SIZE);
        if (pst != A830_OK) return map_a830_status(pst);
        /* Re-attach the BO refs the continuation needs: pass begin (RT/DS), the ACTIVE
         * slot commands (latest PSO / VB / bindless / UBO / indirect-const per slot —
         * bounded by construction, fix16 R2-B2), and this command (e.g. an IB). */
        if constexpr (!CmdSource::kTyped) {
            if (!ctx.skip_reloc_tables) {
                src.add_refs(ctx, pass_begin_ci);
                if (act_pso_ci != kNoCi) src.add_refs(ctx, act_pso_ci);
                if (act_vfd_ci != kNoCi) src.add_refs(ctx, act_vfd_ci);
                for (uint32_t s = 0u; s < 8u; ++s) {
                    if (act_bl_ci[s] != kNoCi) src.add_refs(ctx, act_bl_ci[s]);
                }
                for (uint32_t r = 0u; r < 2u; ++r) {
                    for (uint32_t i = 0u; i < 16u; ++i) {
                        if (act_ubo_ci[r][i] != kNoCi) src.add_refs(ctx, act_ubo_ci[r][i]);
                    }
                    for (uint32_t b = 0u; b < 128u; ++b) {
                        if (act_ind_const_ci[r][b] != kNoCi) src.add_refs(ctx, act_ind_const_ci[r][b]);
                    }
                }
                src.add_refs(ctx, at_ci);
            }
        }
        return A830_EMIT_OK;
    };

    auto emit_draw_checked = [&](uint32_t at_ci, uint32_t at_op, const char *cap_tag, const char *err_tag) -> A830EmitStatus {
        if (!a830_rp.use_gmem && !ctx.recording_gmem_ib2 && !(tile_clip && tile_clip->active)) {
            const A830EmitStatus rst = split_sysmem_midpass(
                estimate_draw_ib_dwords(ctx, draw, &vfd_st, fb_info), at_ci);
            if (rst != A830_EMIT_OK) {
                return fail_at(rst, __FILE__, __LINE__, at_ci, at_op, cap_tag);
            }
        }
        uint32_t fs_ntex = 0u, fs_nsamp = 0u;
        for (uint32_t ti = 0u; ti < A830_MAX_STAGE_TEXTURES; ++ti) {
            if (draw.fs_texture_mask & (1u << ti)) fs_ntex = ti + 1u;
        }
        for (uint32_t si = 0u; si < A830_MAX_STAGE_SAMPLERS; ++si) {
            if (draw.fs_sampler_mask & (1u << si)) fs_nsamp = si + 1u;
        }
        uint32_t fb_ntex = 0u;
        if (draw.fs && draw.fs->uses_fb_fetch && fb_info && fb_info->active &&
            (fb_info->ib2_base_off != UINT32_MAX || fb_info->indirect_iova != 0ULL) &&
            draw.fs_texture_mask == 0u) {
            for (uint32_t rt = 0u; rt < 8u; ++rt) {
                if ((draw.fs->fb_fetch_mask & (1u << rt)) != 0u) fb_ntex = rt + 1u;
            }
            if (fb_ntex > 8u) fb_ntex = 8u;
        }
        const uint32_t sp_ps_ntex = (fb_ntex > fs_ntex) ? fb_ntex : fs_ntex;
        const bool same_pso = (emitted_pso_ci == act_pso_ci) && (act_pso_ci != kNoCi);
        const uint8_t skip_imm = (same_pso || desired_sds_va != 0ULL) ? 1u : 0u;
        uint32_t draw_dirty = (draw_idx == 0u) ? A830_DRAW_DIRTY_ALL : pending_dirty;
        if (!same_pso ||
            ctx.gfx.vs_const.max_vec4 > emitted_vs_max_vec4 ||
            ctx.gfx.fs_const.max_vec4 > emitted_fs_max_vec4 ||
            sp_ps_ntex != emitted_sp_ps_ntex ||
            fs_nsamp != emitted_fs_nsamp) {
            draw_dirty |= A830_DRAW_DIRTY_SP_CONFIG;
        }
        const bool flip_w = ((draw.viewport.width < 0.0) != (draw.viewport.height < 0.0));
        if (draw_idx > 0u && flip_w != emitted_flip_winding) {
            draw_dirty |= A830_DRAW_DIRTY_RAST;
        }
        bool pr_en = false;
        uint32_t pr_idx = 0u;
        if (draw.indexed != 0u) {
            if (draw.prim_restart_explicit != 0u) {
                pr_en = (draw.prim_restart_enable != 0u);
            } else {
                pr_en = (draw.primitive_type == A830_PRIM_TRIANGLE_STRIP ||
                         draw.primitive_type == A830_PRIM_LINE_STRIP);
            }
            if (pr_en) {
                pr_idx = (draw.prim_restart_explicit != 0u && draw.prim_restart_has_custom != 0u)
                             ? ((draw.index_type == 0u) ? (draw.prim_restart_custom_index & 0xFFFFu)
                                                        : draw.prim_restart_custom_index)
                             : ((draw.index_type == 0u) ? 0xFFFFu : 0xFFFFFFFFu);
            }
        }
        if (!emitted_pr_valid || pr_en != emitted_pr_en || (pr_en && pr_idx != emitted_pr_idx)) {
            draw_dirty |= A830_DRAW_DIRTY_PRIM_RESTART;
        }
        const uint8_t skip_sp = ((draw_dirty & A830_DRAW_DIRTY_SP_CONFIG) == 0u) ? 1u : 0u;
        uint8_t lrz_changed = 0u;
        const uint32_t saved_b = draw.memory_barrier_mask;
        draw.memory_barrier_mask |= tile_pending_barrier_mask;
        tile_pending_barrier_mask = 0u;
        const a830_status_t st = emit_configured_draw_a830(
            ctx, draw, fb_info, &pipe_st, &vfd_st, pass_idx, draw_idx,
            skip_imm, skip_sp, desired_sds_va, desired_sds_dwords,
            gfx_bl_uche_write_mask != 0u, 1u, draw_dirty, &lrz_changed);
        draw.memory_barrier_mask = saved_b;
        if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, at_ci, at_op, err_tag);
        pending_dirty = lrz_changed ? A830_DRAW_DIRTY_LRZ_VRS : 0u;
        emitted_pso_ci = act_pso_ci;
        emitted_vs_max_vec4 = std::max<uint32_t>(emitted_vs_max_vec4, ctx.gfx.vs_const.max_vec4);
        emitted_fs_max_vec4 = std::max<uint32_t>(emitted_fs_max_vec4, ctx.gfx.fs_const.max_vec4);
        emitted_sp_ps_ntex = sp_ps_ntex;
        emitted_fs_nsamp = fs_nsamp;
        emitted_flip_winding = flip_w;
        emitted_pr_valid = true;
        emitted_pr_en = pr_en;
        emitted_pr_idx = pr_idx;
        return A830_EMIT_OK;
    };

    for (uint32_t ci = pass_begin_ci + 1u; ci < pass_end_ci; ++ci) {
        const uint32_t opcode = src.opcode(ci);
        src.add_refs(ctx, ci);
        switch (opcode) {
            case A830_CMD_NOP: {
                if (!ensure_stream_scratch_capacity(ctx, 8u)) {
                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "nop cap");
                }
                const uint32_t zero = 0u;
                a830_status_t st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_NOP, &zero, 1u);
                if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, opcode, "nop");
                break;
            }
            case A830_CMD_BIND_RENDER_PIPELINE: {
                A830RenderPipelinePayload pl_tmp{};
                A830RenderPipelineMrtExtPayload mrt_ext_tmp{};
                A830RenderPipelineLinkageExtPayload link_ext_tmp{};
                A830RenderPipelineExt2Payload ext2_tmp{};
                const A830RenderPipelinePayload *pl_ptr = nullptr;
                const A830RenderPipelineMrtExtPayload *mrt_ext_ptr = nullptr;
                const A830RenderPipelineLinkageExtPayload *link_ext_ptr = nullptr;
                const A830RenderPipelineExt2Payload *ext2_ptr = nullptr;
                uint64_t sds_va = 0ULL;
                uint32_t sds_dwords = 0u;
                if (!src.load_pso(ci, pl_tmp, mrt_ext_tmp, link_ext_tmp, ext2_tmp,
                                  pl_ptr, mrt_ext_ptr, link_ext_ptr, ext2_ptr,
                                  sds_va, sds_dwords)) {
                    return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "short rp payload");
                }
                act_pso_ci = ci;   /* fix16 R2-B2: one active PSO slot, latest wins */
                const A830RenderPipelinePayload &pl = *pl_ptr;
                if (pl.vs_va == 0ULL || (pl.vs_va & (A830_SHADER_IOVA_ALIGN - 1u)) != 0ULL) {
                    return fail_at(A830_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, opcode, "bad vs_va align");
                }
                if (pl.fs_va != 0ULL && (pl.fs_va & (A830_SHADER_IOVA_ALIGN - 1u)) != 0ULL) {
                    return fail_at(A830_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, opcode, "bad fs_va align");
                }
                if (mrt_ext_ptr && mrt_ext_ptr->mrt_count > 8u) {
                    return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "bad mrt_count");
                }

                fill_shader_from_render_payload(pl, ext2_ptr, &vs, &fs);
                fs.per_sample_shading = (a830_rp.sample_count > 1u) && fs.uses_fb_fetch;
                /* 4 Carbon Amendment 1: reset active VFD attr count across pipeline switches (preserves vb_* slots) */
                vfd_st.attr_count = 0u;

                draw.vs = &vs;
                draw.vs_iova = pl.vs_va;
                draw.fs = (pl.fs_va != 0ULL) ? &fs : nullptr;
                draw.fs_iova = pl.fs_va;
                /* Metal dynamic cull/winding state persists across setRenderPipelineState: within a pass. */
                if (!ctx.dyn_cull_valid) {
                    draw.cull_mode = map_cull_mode(pl.cull_mode);
                    draw.winding = pl.front_facing_cw ? A830_WINDING_CW : A830_WINDING_CCW;
                }

                /* Unpack Multi-MRT (0..7) state matching sysmem_3d.cpp:1865-1898 */
                uint32_t eff_mrt_count = 0u;
                uint32_t fs_depth_regid = 0xFCu;
                uint32_t fs_smask_regid = 0xFCu;
                A830RenderPipelineMrtState mrts[8]{};
                for (uint32_t i = 0u; i < 8u; ++i) mrts[i].ps_output_regid = 0xFCu;
                if (mrt_ext_ptr) {
                    eff_mrt_count = mrt_ext_ptr->mrt_count;
                    fs_depth_regid = (mrt_ext_ptr->fs_depth_regid <= 0xFFu) ? mrt_ext_ptr->fs_depth_regid : 0xFCu;
                    fs_smask_regid = (mrt_ext_ptr->fs_smask_regid <= 0xFFu) ? mrt_ext_ptr->fs_smask_regid : 0xFCu;
                    for (uint32_t i = 0u; i < 8u; ++i) mrts[i] = mrt_ext_ptr->mrts[i];
                } else if (pl.mrt0_format != A830_CB_FMT_NONE) {
                    eff_mrt_count = 1u;
                    mrts[0].pixel_format = static_cast<uint16_t>(pl.mrt0_format);
                    mrts[0].color_write_mask = static_cast<uint8_t>(pl.color_write_mask & 0xFu);
                    mrts[0].blend_enable = pl.blend_enable ? 1u : 0u;
                    mrts[0].src_rgb_factor = static_cast<uint8_t>(pl.src_rgb_factor);
                    mrts[0].dst_rgb_factor = static_cast<uint8_t>(pl.dst_rgb_factor);
                    mrts[0].rgb_blend_op = static_cast<uint8_t>(pl.rgb_blend_op);
                    mrts[0].src_alpha_factor = static_cast<uint8_t>(pl.src_alpha_factor);
                    mrts[0].dst_alpha_factor = static_cast<uint8_t>(pl.dst_alpha_factor);
                    mrts[0].alpha_blend_op = static_cast<uint8_t>(pl.alpha_blend_op);
                    mrts[0].ps_output_regid = static_cast<uint8_t>(pl.ps_output_regid & 0xFFu);
                    mrts[0].ps_output_half = ((pl.fs_flags & (1u << 2u)) != 0u) ? 1u : 0u;
                } else {
                    eff_mrt_count = a830_rp.color_count;
                    mrts[0].ps_output_regid = static_cast<uint8_t>(pl.ps_output_regid & 0xFFu);
                    mrts[0].ps_output_half = ((pl.fs_flags & (1u << 2u)) != 0u) ? 1u : 0u;
                    mrts[0].color_write_mask = static_cast<uint8_t>(pl.color_write_mask & 0xFu);
                    mrts[0].blend_enable = pl.blend_enable ? 1u : 0u;
                    mrts[0].src_rgb_factor = static_cast<uint8_t>(pl.src_rgb_factor);
                    mrts[0].dst_rgb_factor = static_cast<uint8_t>(pl.dst_rgb_factor);
                    mrts[0].rgb_blend_op = static_cast<uint8_t>(pl.rgb_blend_op);
                    mrts[0].src_alpha_factor = static_cast<uint8_t>(pl.src_alpha_factor);
                    mrts[0].dst_alpha_factor = static_cast<uint8_t>(pl.dst_alpha_factor);
                    mrts[0].alpha_blend_op = static_cast<uint8_t>(pl.alpha_blend_op);
                }
                /* PR #92: Mask off any MRT slot i that the active render pass leaves nil
                 * (no backing BO and not memoryless, or pixel_format == A830_CB_FMT_NONE). */
                uint32_t pass_color_mask = 0u;
                const uint32_t rp_mrt_lim = std::min<uint32_t>(a830_rp.color_count, 8u);
                for (uint32_t i = 0u; i < rp_mrt_lim; ++i) {
                    const bool has_att =
                        (rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE) &&
                        (a830_rp.color[i].surface.bo != nullptr ||
                         ((a830_rp.color_surface_flags[i] & A830_SURFACE_FLAG_MEMORYLESS) != 0u));
                    if (has_att) {
                        pass_color_mask |= (1u << i);
                    }
                }
                draw.color_blend_mask = 0u;
                for (uint32_t i = 0u; i < 8u; ++i) {
                    draw.color_blend[i] = a830_color_blend_desc_t{};
                    const bool slot_backed = (pass_color_mask & (1u << i)) != 0u;
                    if (slot_backed && i < eff_mrt_count &&
                        (mrts[i].pixel_format != A830_CB_FMT_NONE || (!mrt_ext_ptr && i == 0u))) {
                        draw.color_blend[i].blend_enable = mrts[i].blend_enable ? 1u : 0u;
                        draw.color_blend[i].rgb_op = map_blend_op(mrts[i].rgb_blend_op);
                        draw.color_blend[i].alpha_op = map_blend_op(mrts[i].alpha_blend_op);
                        draw.color_blend[i].src_rgb = map_blend_factor(mrts[i].src_rgb_factor);
                        draw.color_blend[i].dst_rgb = map_blend_factor(mrts[i].dst_rgb_factor);
                        draw.color_blend[i].src_alpha = map_blend_factor(mrts[i].src_alpha_factor);
                        draw.color_blend[i].dst_alpha = map_blend_factor(mrts[i].dst_alpha_factor);
                        draw.color_blend[i].write_mask = mrts[i].color_write_mask & 0xFu;
                        draw.color_blend_mask |= (1u << i);
                    }
                }

                /* Build exact CABI linkage / MRT / PVT_MEM template (sysmem_3d.cpp parity) */
                auto sanitize_regid = [](uint32_t r) -> uint32_t { return (r <= 0xFFu) ? r : 0xFCu; };
                auto sanitize_out_regid = [](uint32_t r) -> uint32_t {
                    return (r <= 0x1FFu && (r & 0xFFu) != 0xFCu) ? (r & 0xFFu) : 0xFCu;
                };
                auto valid_regid = [](uint32_t r) -> bool { return r != 0xFCu && r <= 0xFFu; };
                auto sanitize_loc = [](uint32_t loc) -> uint32_t { return (loc <= 0xFFu) ? loc : 255u; };

                pipe_st.valid = true;
                pipe_st.tmpl = a830_pm4_cabi_draw_state_t{};
                auto &t = pipe_st.tmpl;
                t.has_cabi_linkage = 1u;
                t.has_cabi_mrt = 1u;
                t.has_cabi_pvtmem = (ext2_ptr != nullptr) ? 1u : 0u;

                const uint32_t eff_vs_out = pl.vs_out_count ? pl.vs_out_count : 1u;
                const uint32_t min_sp_out = (eff_vs_out + 1u) / 2u;
                const uint32_t min_sp_dst = (eff_vs_out + 3u) / 4u;
                t.vs_out_count = eff_vs_out;
                if (link_ext_ptr) {
                    t.sp_out_reg_count = (link_ext_ptr->sp_out_reg_count >= min_sp_out &&
                                          link_ext_ptr->sp_out_reg_count <= 16u)
                                             ? link_ext_ptr->sp_out_reg_count
                                             : std::min<uint32_t>(min_sp_out, 16u);
                    t.sp_vpc_dst_count = (link_ext_ptr->sp_vpc_dst_count >= min_sp_dst &&
                                          link_ext_ptr->sp_vpc_dst_count <= 8u)
                                             ? link_ext_ptr->sp_vpc_dst_count
                                             : std::min<uint32_t>(min_sp_dst, 8u);
                    std::memcpy(t.vs_out_reg, link_ext_ptr->vs_out_reg, sizeof(t.vs_out_reg));
                    std::memcpy(t.vs_vpc_dst, link_ext_ptr->vs_vpc_dst, sizeof(t.vs_vpc_dst));
                    std::memcpy(t.vpc_interp_mode, link_ext_ptr->vpc_interp_mode, sizeof(t.vpc_interp_mode));
                    std::memcpy(t.vpc_ps_repl_mode, link_ext_ptr->vpc_ps_repl_mode, sizeof(t.vpc_ps_repl_mode));
                    std::memcpy(t.varmask, link_ext_ptr->varmask, sizeof(t.varmask));
                    t.has_varmask = ((link_ext_ptr->flags & A830_LINK_FLAG_HAS_VARMASK) != 0u) ? 1u : 0u;
                } else {
                    t.sp_out_reg_count = std::min<uint32_t>(min_sp_out, 4u);
                    t.sp_vpc_dst_count = std::min<uint32_t>(min_sp_dst, 4u);
                    for (uint32_t i = 0u; i < 4u; ++i) {
                        t.vs_out_reg[i] = pl.vs_out_reg[i];
                        t.vs_vpc_dst[i] = pl.vs_vpc_dst[i];
                    }
                    t.has_varmask = 0u;
                }

                t.vpc_stride = pl.vpc_stride ? pl.vpc_stride : 4u;
                t.pos_loc = sanitize_loc(pl.pos_loc);
                t.psize_loc = sanitize_loc(pl.psize_loc);
                t.num_nonpos_var = pl.num_nonpos_var;
                t.has_varyings = (pl.num_nonpos_var > 0u) ? 1u : 0u;
                t.fill_mode = pl.fill_mode;
                t.clip_mask = ext2_ptr ? (ext2_ptr->clip_mask & 0xFFu) : 0u;
                t.clip_dist_03_loc = ext2_ptr ? sanitize_loc(ext2_ptr->clip_dist_03_loc) : 255u;
                t.clip_dist_47_loc = ext2_ptr ? sanitize_loc(ext2_ptr->clip_dist_47_loc) : 255u;
                t.has_psize = (ext2_ptr
                                   ? (((ext2_ptr->ext2_flags & A830_EXT2_FLAG_HAS_PSIZE) != 0u) || t.psize_loc != 255u)
                                   : (link_ext_ptr ? (t.psize_loc != 255u) : (t.psize_loc != 255u && t.psize_loc != 0u)))
                                  ? 1u : 0u;
                t.raster_discard = (ext2_ptr && ((ext2_ptr->ext2_flags & A830_EXT2_FLAG_RASTER_DISCARD) != 0u)) ? 1u : 0u;
                t.depth_clip_neg1_to_1 = (ext2_ptr && ((ext2_ptr->ext2_flags & A830_EXT2_FLAG_DEPTH_CLIP_NEG1_TO_1) != 0u)) ? 1u : 0u;
                t.alpha_to_coverage = (ext2_ptr && ((ext2_ptr->ext2_flags & A830_EXT2_FLAG_ALPHA_TO_COVERAGE) != 0u)) ? 1u : 0u;
                t.alpha_to_one = (ext2_ptr && ((ext2_ptr->ext2_flags & A830_EXT2_FLAG_ALPHA_TO_ONE) != 0u)) ? 1u : 0u;

                t.ij_regid[0] = sanitize_regid(pl.ps_ij_persp_pixel_regid);
                for (uint32_t i = 1u; i < 7u; ++i) t.ij_regid[i] = 0xFCu;
                t.face_regid = 0xFCu;
                t.samp_id_regid = 0xFCu;
                t.smask_in_regid = 0xFCu;
                t.coord_xy_regid = 0xFCu;
                t.coord_zw_regid = 0xFCu;
                t.fs_stencilref_regid = 0xFCu;
                t.layer_loc = 255u;
                t.viewport_loc = 255u;
                t.primid_loc = 255u;
                t.viewid_loc = 255u;
                t.ps_sysval_regs = pl.ps_sysval_regs;

                const bool blend_uses_dual_src =
                    ((draw.color_blend_mask & 1u) != 0u) && (mrts[0].blend_enable != 0u) &&
                    (is_dual_src_blend_factor_a830(mrts[0].src_rgb_factor) ||
                     is_dual_src_blend_factor_a830(mrts[0].dst_rgb_factor) ||
                     is_dual_src_blend_factor_a830(mrts[0].src_alpha_factor) ||
                     is_dual_src_blend_factor_a830(mrts[0].dst_alpha_factor));
                t.blend_dual_src = blend_uses_dual_src ? 1u : 0u;
                t.fs_dual_src_blend = t.blend_dual_src;

                if (link_ext_ptr) {
                    for (uint32_t i = 0u; i < 7u; ++i) {
                        t.ij_regid[i] = sanitize_regid(link_ext_ptr->fs_ij_regid[i]);
                    }
                    t.face_regid = sanitize_regid(link_ext_ptr->fs_face_regid);
                    t.samp_id_regid = sanitize_regid(link_ext_ptr->fs_sample_id_regid);
                    t.smask_in_regid = sanitize_regid(link_ext_ptr->fs_sample_mask_in_regid);
                    t.coord_xy_regid = sanitize_regid(link_ext_ptr->fs_coord_xy_regid);
                    t.coord_zw_regid = sanitize_regid(link_ext_ptr->fs_coord_zw_regid);
                    t.fs_stencilref_regid = sanitize_out_regid(link_ext_ptr->fs_stencilref_regid);
                    t.fragcoord_compmask = link_ext_ptr->fs_fragcoord_compmask & 0xFu;
                    t.frag_face = (((link_ext_ptr->flags & A830_LINK_FLAG_FRAG_FACE) != 0u) || valid_regid(t.face_regid)) ? 1u : 0u;
                    t.sample_shading = ((link_ext_ptr->flags & A830_LINK_FLAG_SAMPLE_SHADING) != 0u) ? 1u : 0u;
                    t.post_depth_cov = ((link_ext_ptr->flags & A830_LINK_FLAG_POST_DEPTH_COVERAGE) != 0u) ? 1u : 0u;
                    t.need_pixlod = ((link_ext_ptr->flags & A830_LINK_FLAG_NEED_PIXLOD) != 0u) ? 1u : 0u;
                    t.need_full_quad = ((link_ext_ptr->flags & A830_LINK_FLAG_NEED_FULL_QUAD) != 0u) ? 1u : 0u;
                    t.fs_dual_src_blend = ((link_ext_ptr->flags & A830_LINK_FLAG_DUAL_SRC_BLEND) != 0u) ? 1u : 0u;
                    t.prefetch_eoq = ((link_ext_ptr->flags & A830_LINK_FLAG_PREFETCH_END_OF_QUAD) != 0u) ? 1u : 0u;
                    t.layer_loc = sanitize_loc(link_ext_ptr->layer_loc);
                    t.viewport_loc = sanitize_loc(link_ext_ptr->viewport_loc);
                    t.primid_loc = sanitize_loc(link_ext_ptr->primid_loc);
                    t.viewid_loc = sanitize_loc(link_ext_ptr->viewid_loc);
                    uint32_t sv = 0u;
                    for (uint32_t i = 0u; i < 7u; ++i) {
                        if (valid_regid(t.ij_regid[i])) sv += (i == 3u) ? 1u : 2u;
                    }
                    if (valid_regid(t.face_regid)) sv += 1u;
                    if (valid_regid(t.samp_id_regid)) sv += 1u;
                    if (valid_regid(t.smask_in_regid)) sv += 1u;
                    if (valid_regid(t.coord_xy_regid)) sv += 2u;
                    if (valid_regid(t.coord_zw_regid)) sv += 2u;
                    t.ps_sysval_regs = sv;
                }
                if (fs.per_sample_shading) {
                    t.sample_shading = 1u;
                }
                t.force_late_z = ((link_ext_ptr && (link_ext_ptr->flags & (A830_LINK_FLAG_FORCE_LATE_Z | A830_LINK_FLAG_FS_HAS_KILL)) != 0u) ||
                                  valid_regid(fs_depth_regid) || valid_regid(fs_smask_regid) ||
                                  valid_regid(t.fs_stencilref_regid) || t.alpha_to_coverage != 0u)
                                     ? 1u : 0u;
                t.vfd_vertex_regid = sanitize_regid(pl.vfd_vertex_regid);
                t.vfd_instance_regid = sanitize_regid(pl.vfd_instance_regid);

                t.mrt_count = std::min<uint32_t>(eff_mrt_count, rp_mrt_lim);
                t.fs_depth_regid = fs_depth_regid;
                t.fs_smask_regid = fs_smask_regid;
                const uint32_t raw_const_mask = ext2_ptr ? ext2_ptr->reserved0 : 0u;
                uint32_t out_mask = 0u;
                uint32_t out_const_mask = 0u;
                for (uint32_t i = 0u; i < 8u; ++i) {
                    const uint32_t r_cm = (raw_const_mask >> (i * 4u)) & 0xFu;
                    const bool dual_src1_active =
                        (t.fs_dual_src_blend != 0u) && (i == 1u) && ((pass_color_mask & 1u) != 0u) &&
                        (mrts[1].ps_output_regid != 0xFCu || r_cm != 0u);
                    const bool active = ((draw.color_blend_mask & (1u << i)) != 0u) || dual_src1_active;
                    const uint32_t out_r = active ? sanitize_out_regid(mrts[i].ps_output_regid) : 0xFCu;
                    t.frag_out_reg[i] = out_r | ((out_r != 0xFCu && mrts[i].ps_output_half != 0u) ? (1u << 8u) : 0u);
                    if (active && (out_r != 0xFCu || r_cm != 0u)) {
                        out_mask |= (0xFu << (i * 4u));
                    }
                    if (active) {
                        out_const_mask |= (r_cm << (i * 4u));
                    }
                }
                t.out_mask = out_mask;
                t.out_const_mask = out_const_mask;

                auto maybe_promote_pvtmem_2x = [&](uint64_t pva, uint32_t per_item,
                                                   uint32_t cur_sp, uint8_t per_wave) -> uint32_t {
                    if (pva == 0ULL || per_item == 0u || per_wave == 0u) {
                        return cur_sp;
                    }
                    const uint64_t pf = a830_pvtmem_next_pow2(a830_pvtmem_align(per_item, 512ULL));
                    const uint64_t req_sp = a830_pvtmem_align(pf * 8192ULL, 4096ULL);
                    if (req_sp > 0x3FFFF000ULL || static_cast<uint32_t>(req_sp) <= cur_sp) {
                        return cur_sp;
                    }
                    const A830ResourceDescriptor *prd = src.find_res(pva);
                    if (!prd || prd->gpu_addr.size_bytes >= req_sp * 6ULL) {
                        return static_cast<uint32_t>(req_sp);
                    }
                    return cur_sp;
                };
                if (ext2_ptr) {
                    t.vs_pvtmem_va = ext2_ptr->vs_pvtmem_va;
                    t.vs_pvtmem_size_per_item = ext2_ptr->vs_pvtmem_size_per_item;
                    t.vs_pvtmem_per_wave = ((ext2_ptr->ext2_flags & A830_EXT2_FLAG_VS_PVT_PER_WAVE) != 0u) ? 1u : 0u;
                    t.vs_pvtmem_total_size = maybe_promote_pvtmem_2x(
                        t.vs_pvtmem_va, t.vs_pvtmem_size_per_item,
                        ext2_ptr->vs_pvtmem_total_size, t.vs_pvtmem_per_wave);
                    t.fs_pvtmem_va = ext2_ptr->fs_pvtmem_va;
                    t.fs_pvtmem_size_per_item = ext2_ptr->fs_pvtmem_size_per_item;
                    t.fs_pvtmem_per_wave = ((ext2_ptr->ext2_flags & A830_EXT2_FLAG_FS_PVT_PER_WAVE) != 0u) ? 1u : 0u;
                    t.fs_pvtmem_total_size = maybe_promote_pvtmem_2x(
                        t.fs_pvtmem_va, t.fs_pvtmem_size_per_item,
                        ext2_ptr->fs_pvtmem_total_size, t.fs_pvtmem_per_wave);
                }

                t.rp_sample_count = static_cast<uint8_t>(a830_rp.sample_count ? a830_rp.sample_count : 1u);
                t.rp_use_gmem = static_cast<uint8_t>(a830_rp.use_gmem ? 1u : 0u);
                t.fs_uses_uav_store = 0u; /* pl.fs_flags has no UAV-store bit in current contract */

                /* G-P1-1: Record desired pre-baked PSO CP_SET_DRAW_STATE group 0; actual
                 * packet emission is deferred to emit_configured_draw_a830() strictly AFTER
                 * any fb_fetch barrier (matching Mesa Turnip draw-time SDS emission). */
                uint32_t pso_mrt_mask = 0u;
                for (uint32_t mi = 0u; mi < std::min<uint32_t>(eff_mrt_count, 8u); ++mi) {
                    if (mrts[mi].pixel_format != A830_CB_FMT_NONE || (!mrt_ext_ptr && mi == 0u)) {
                        pso_mrt_mask |= (1u << mi);
                    }
                }
                const bool can_use_sds =
                    sds_va != 0ULL && (sds_va & 0xFULL) == 0ULL &&
                    sds_dwords > 0u &&
                    (link_ext_ptr != nullptr) &&
                    (mrt_ext_ptr != nullptr) &&
                    (pso_mrt_mask == pass_color_mask) &&
                    (eff_mrt_count <= rp_mrt_lim) &&
                    (draw.color_blend_mask == pass_color_mask) &&
                    !fs.per_sample_shading;
                desired_sds_va = can_use_sds ? sds_va : 0ULL;
                desired_sds_dwords = can_use_sds ? sds_dwords : 0u;
                emitted_pso_ci = kNoCi;
                emitted_vs_max_vec4 = 0u;
                emitted_fs_max_vec4 = 0u;
                pending_dirty |= A830_DRAW_DIRTY_PSO_SDS | A830_DRAW_DIRTY_SP_CONFIG |
                                 A830_DRAW_DIRTY_RAST | A830_DRAW_DIRTY_VIEWPORT |
                                 A830_DRAW_DIRTY_BLEND | A830_DRAW_DIRTY_DEPTH_STENCIL |
                                 A830_DRAW_DIRTY_LRZ_VRS | A830_DRAW_DIRTY_VFD;

                has_pipe = true;
                break;
            }
            case A830_CMD_SET_VIEWPORT_SCISSOR: {
                A830ViewportScissorPayload vp_tmp{};
                const A830ViewportScissorPayload *vp_ptr = src.load_vp(ci, vp_tmp);
                if constexpr (!CmdSource::kTyped) {
                    if (!vp_ptr) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "short vp");
                    }
                }
                const A830ViewportScissorPayload &vp = *vp_ptr;
                const bool prev_flip = ((draw.viewport.width < 0.0) != (draw.viewport.height < 0.0));
                const bool vp_changed =
                    draw.viewport.origin_x != static_cast<double>(vp.origin_x) ||
                    draw.viewport.origin_y != static_cast<double>(vp.origin_y) ||
                    draw.viewport.width    != static_cast<double>(vp.width) ||
                    draw.viewport.height   != static_cast<double>(vp.height) ||
                    draw.viewport.znear    != static_cast<double>(vp.znear) ||
                    draw.viewport.zfar     != static_cast<double>(vp.zfar);
                const bool sc_changed =
                    draw.scissor.x      != vp.scissor_x ||
                    draw.scissor.y      != vp.scissor_y ||
                    draw.scissor.width  != vp.scissor_w ||
                    draw.scissor.height != vp.scissor_h;
                draw.viewport.origin_x = vp.origin_x;
                draw.viewport.origin_y = vp.origin_y;
                draw.viewport.width = vp.width;
                draw.viewport.height = vp.height;
                draw.viewport.znear = vp.znear;
                draw.viewport.zfar = vp.zfar;
                draw.scissor.x = vp.scissor_x;
                draw.scissor.y = vp.scissor_y;
                draw.scissor.width = vp.scissor_w;
                draw.scissor.height = vp.scissor_h;
                const bool new_flip = ((draw.viewport.width < 0.0) != (draw.viewport.height < 0.0));
                if (vp_changed) pending_dirty |= A830_DRAW_DIRTY_VIEWPORT;
                if (sc_changed) pending_dirty |= A830_DRAW_DIRTY_SCISSOR;
                if (new_flip != prev_flip) pending_dirty |= A830_DRAW_DIRTY_RAST;
                /* MAPS-B5①: AppleMetalOpenGLRenderer openGLModeEnabled carries the GL [-1,+1]
                 * NDC Z range here (viewport flags bit 0); OR-ed over the PSO template per draw. */
                const uint32_t new_neg1 = ((vp.flags & A830_VIEWPORT_FLAG_DEPTH_CLIP_NEG1_TO_1) != 0u) ? 1u : 0u;
                if (!ctx.dyn_neg1_to_1_valid || ctx.dyn_neg1_to_1 != new_neg1) {
                    pending_dirty |= A830_DRAW_DIRTY_RAST | A830_DRAW_DIRTY_VIEWPORT;
                }
                ctx.dyn_neg1_to_1_valid = true;
                ctx.dyn_neg1_to_1 = new_neg1;
                has_explicit_scissor = true;
                break;
            }
            case A830_CMD_SET_DEPTH_STENCIL_STATE: {
                A830DepthStencilPayload ds_tmp{};
                const A830DepthStencilPayload *ds_ptr = src.load_ds(ci, ds_tmp);
                if constexpr (!CmdSource::kTyped) {
                    if (!ds_ptr) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "short ds");
                    }
                }
                const A830DepthStencilPayload &ds = *ds_ptr;
                const a830_depth_stencil_desc_t prev_ds = draw.depth_stencil;
                const uint32_t prev_rf = draw.stencil_ref_front;
                const uint32_t prev_rb = draw.stencil_ref_back;
                /* MAPS-B1: memoryless-capable attachment presence (emitter.cpp:1777-1790);
                 * the full front/back word unpack follows NativeAdrenoMetalV2.mm:906-913's
                 * a830_v2_pack_stencil_word layout ([2:0]=cmp, [6:4]=fail, [10:8]=zpass,
                 * [14:12]=zfail, [16]=valid) and pm4-a740 sysmem_3d.cpp:3483-3535. Before
                 * this, the zero-initialized faces read as FUNC_NEVER and killed every
                 * fragment of every stencil-bound 3D pass (1,685/1,685 live draws). */
                const bool has_d = (a830_rp.depth_surface.bo != nullptr) ||
                                   ((a830_rp.depth_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u &&
                                    a830_rp.depth_surface.format != A830_FMT_INVALID);
                const bool has_s = (a830_rp.stencil_surface.bo != nullptr) ||
                                   ((a830_rp.stencil_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u &&
                                    a830_rp.stencil_surface.format != A830_FMT_INVALID);
                draw.depth_stencil.depth_test_enable = has_d ? ds.depth_test_enable : 0u;
                draw.depth_stencil.depth_write_enable = has_d ? ds.depth_write_enable : 0u;
                draw.depth_stencil.depth_compare_func = map_cmp_func(ds.depth_compare_func);
                draw.depth_stencil.stencil_test_enable = has_s ? ds.stencil_enable : 0u;

                const bool front_valid = (ds.stencil_front_word & (1u << 16u)) != 0u;
                const bool back_valid = (ds.stencil_back_word & (1u << 16u)) != 0u;
                draw.depth_stencil.front.compare_func =
                    front_valid ? map_cmp_func(ds.stencil_front_word & 0x7u) : A830_COMPARE_ALWAYS;
                draw.depth_stencil.front.stencil_fail_op =
                    front_valid ? map_stencil_op_a830((ds.stencil_front_word >> 4u) & 0x7u) : A830_STENCIL_KEEP;
                draw.depth_stencil.front.depth_stencil_pass_op =
                    front_valid ? map_stencil_op_a830((ds.stencil_front_word >> 8u) & 0x7u) : A830_STENCIL_KEEP;
                draw.depth_stencil.front.depth_fail_op =
                    front_valid ? map_stencil_op_a830((ds.stencil_front_word >> 12u) & 0x7u) : A830_STENCIL_KEEP;
                draw.depth_stencil.front.read_mask = ds.stencil_read_write_mask & 0xFFu;
                draw.depth_stencil.front.write_mask = (ds.stencil_read_write_mask >> 16u) & 0xFFu;
                draw.depth_stencil.back.compare_func =
                    back_valid ? map_cmp_func(ds.stencil_back_word & 0x7u) : A830_COMPARE_ALWAYS;
                draw.depth_stencil.back.stencil_fail_op =
                    back_valid ? map_stencil_op_a830((ds.stencil_back_word >> 4u) & 0x7u) : A830_STENCIL_KEEP;
                draw.depth_stencil.back.depth_stencil_pass_op =
                    back_valid ? map_stencil_op_a830((ds.stencil_back_word >> 8u) & 0x7u) : A830_STENCIL_KEEP;
                draw.depth_stencil.back.depth_fail_op =
                    back_valid ? map_stencil_op_a830((ds.stencil_back_word >> 12u) & 0x7u) : A830_STENCIL_KEEP;
                draw.depth_stencil.back.read_mask = (ds.stencil_read_write_mask >> 8u) & 0xFFu;
                draw.depth_stencil.back.write_mask = (ds.stencil_read_write_mask >> 24u) & 0xFFu;

                draw.stencil_ref_front = ds.stencil_ref & 0xFFu;
                draw.stencil_ref_back = (ds.stencil_ref >> 8u) & 0xFFu;
                if (std::memcmp(&prev_ds, &draw.depth_stencil, sizeof(prev_ds)) != 0) {
                    pending_dirty |= A830_DRAW_DIRTY_DEPTH_STENCIL | A830_DRAW_DIRTY_LRZ_VRS;
                }
                if (prev_rf != draw.stencil_ref_front || prev_rb != draw.stencil_ref_back) {
                    pending_dirty |= A830_DRAW_DIRTY_STENCIL_REF;
                }
                break;
            }
            case A830_CMD_SET_BLEND_COLOR: {
                float prev_bc[4];
                std::memcpy(prev_bc, draw.blend_color, sizeof(prev_bc));
                src.get_blend_color(ci, draw.blend_color);
                if (std::memcmp(prev_bc, draw.blend_color, sizeof(prev_bc)) != 0) {
                    pending_dirty |= A830_DRAW_DIRTY_BLEND_CONST;
                }
                break;
            }
            case A830_CMD_SET_GRAPHICS_BINDLESS: {
                uint32_t slot = 0u;
                uint64_t va = 0ULL;
                bool uche_write = false;
                src.get_gfx_bindless(ci, slot, va, uche_write);
                if (slot >= 8u || (va != 0ULL && (va & 0x3FULL) != 0ULL)) {
                    return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "gfx bindless");
                }
                act_bl_ci[slot] = ci;
                ctx.bl_gfx_va[slot] = va;
                ctx.gfx.bl_va[slot] = va;
                ctx.gfx.bl_dirty_mask |= static_cast<uint8_t>(1u << slot);
                const uint8_t bl_bit = static_cast<uint8_t>(1u << slot);
                if (uche_write) {
                    gfx_bl_uche_write_mask |= bl_bit;
                } else {
                    gfx_bl_uche_write_mask &= static_cast<uint8_t>(~bl_bit);
                }
                break;
            }
            case A830_CMD_SET_GRAPHICS_CONSTANTS: {
                uint32_t stage = 0u, dst_off = 0u, num_vec4s = 0u, data_bytes = 0u;
                bool is_indirect = false;
                uint64_t src_va = 0ULL;
                const uint8_t *data_ptr = nullptr;
                src.get_gfx_consts(ci, stage, dst_off, is_indirect, src_va, num_vec4s, data_ptr, data_bytes);
                const uint32_t const_row = (stage == 4u) ? 1u : 0u;
                StageConstShadow &sc = (stage == 4u) ? ctx.gfx.fs_const : ctx.gfx.vs_const;
                if (is_indirect) {
                    if ((src_va & 0x3FULL) != 0ULL || (dst_off & 3u) != 0u || (num_vec4s & 3u) != 0u ||
                        dst_off >= 512u || num_vec4s > 512u || dst_off + num_vec4s > 512u) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "gfx const ind");
                    }
                    const uint32_t b0 = dst_off >> 2u;
                    const uint32_t bn = num_vec4s >> 2u;
                    for (uint32_t bi = 0u; bi < bn; ++bi) {
                        sc.block_indirect_va[b0 + bi] = src_va + static_cast<uint64_t>(bi) * 64ULL;
                        act_ind_const_ci[const_row][b0 + bi] = ci;
                    }
                    for (uint32_t k = 0u; k < num_vec4s; ++k) {
                        const uint32_t idx = dst_off + k;
                        sc.valid_bitmap[idx >> 6u] &= ~(1ULL << (idx & 63u));
                    }
                    if (dst_off + num_vec4s > sc.max_vec4) sc.max_vec4 = dst_off + num_vec4s;
                } else if (data_bytes > 0u) {
                    const uint32_t vec4s = (data_bytes + 15u) / 16u;
                    if (dst_off >= 512u || vec4s > 512u || dst_off + vec4s > 512u) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "gfx const");
                    }
                    uint8_t *dst_ptr = reinterpret_cast<uint8_t *>(&sc.dwords[dst_off * 4u]);
                    std::memcpy(dst_ptr, data_ptr, data_bytes);
                    const uint32_t tail_bytes = vec4s * 16u - data_bytes;
                    if (tail_bytes > 0u) {
                        std::memset(dst_ptr + data_bytes, 0, tail_bytes);
                    }
                    for (uint32_t k = 0u; k < vec4s; ++k) {
                        const uint32_t idx = dst_off + k;
                        sc.valid_bitmap[idx >> 6u] |= (1ULL << (idx & 63u));
                    }
                    for (uint32_t blk = dst_off >> 2u; blk <= (dst_off + vec4s - 1u) >> 2u; ++blk) {
                        if (((sc.valid_bitmap[blk >> 4u] >> ((blk & 15u) * 4u)) & 0xFULL) == 0xFULL) {
                            sc.block_indirect_va[blk] = 0ULL;
                            act_ind_const_ci[const_row][blk] = kNoCi;
                        }
                    }
                    if (dst_off + vec4s > sc.max_vec4) sc.max_vec4 = dst_off + vec4s;
                }
                break;
            }
            case A830_CMD_SET_SHADER_UBO: {
                uint32_t stage = 0u, idx = 0u;
                uint64_t va = 0ULL, sz = 0ULL;
                src.get_shader_ubo(ci, stage, idx, va, sz);
                if (idx >= 16u) {
                    static std::atomic<uint32_t> s_ubo_warn{0};
                    if (s_ubo_warn.fetch_add(1u, std::memory_order_relaxed) < 32u) {
                        std::fprintf(stderr, "[nmv2-a830-warn] stage=%u ubo_slot=%u >= 16 dropped\n", stage, idx);
                    }
                    break;
                }
                if (va == 0ULL || sz == 0ULL || (va & 0xFULL) != 0ULL) {
                    return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "gfx ubo");
                }
                act_ubo_ci[(stage == 4u) ? 1u : 0u][idx] = ci;
                const uint32_t vec4s = static_cast<uint32_t>(std::min<uint64_t>((sz + 15ULL) / 16ULL, 0x7FFFULL));
                const uint32_t dw0 = pm4_a830_pack_ubo_dw0(va);
                const uint32_t dw1 = pm4_a830_pack_ubo_dw1(va, vec4s);
                if (stage == 4u) {
                    ctx.gfx.fs_ubo_mask |= static_cast<uint16_t>(1u << idx);
                    ctx.gfx.fs_ubo_desc[idx][0] = dw0;
                    ctx.gfx.fs_ubo_desc[idx][1] = dw1;
                } else {
                    ctx.gfx.vs_ubo_mask |= static_cast<uint16_t>(1u << idx);
                    ctx.gfx.vs_ubo_desc[idx][0] = dw0;
                    ctx.gfx.vs_ubo_desc[idx][1] = dw1;
                }
                break;
            }
            case A830_CMD_SET_VERTEX_BUFFERS: {
                A830VertexInputPayload vi_tmp{};
                const A830VertexInputPayload *vi_ptr = src.load_vtx(ci, vi_tmp);
                if constexpr (!CmdSource::kTyped) {
                    if (!vi_ptr) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "short vtx input");
                    }
                }
                const A830VertexInputPayload &vi = *vi_ptr;
                if (vi.binding_count > 16u || vi.attr_count > 16u) {
                    return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "bad vtx counts");
                }
                act_vfd_ci = ci;
                CabiVfdState next_vfd{};
                next_vfd.binding_count = vi.binding_count;
                next_vfd.attr_count = vi.attr_count;
                for (uint32_t bi = 0u; bi < vi.binding_count; ++bi) {
                    const auto &b = vi.bindings[bi];
                    if (b.va == 0ULL || b.size_bytes == 0ULL) {
                        next_vfd.vb_va[bi] = 0ULL;
                        next_vfd.vb_size[bi] = 0u;
                        next_vfd.vb_stride[bi] = 0u;
                        continue;
                    }
                    next_vfd.vb_va[bi] = b.va;
                    next_vfd.vb_size[bi] = static_cast<uint32_t>(std::min<uint64_t>(b.size_bytes, 0xFFFFFFFFULL));
                    next_vfd.vb_stride[bi] = b.stride;
                }
                for (uint32_t ai = 0u; ai < vi.attr_count; ++ai) {
                    const auto &a = vi.attrs[ai];
                    const uint32_t dst_reg = a.dst_regid & 0xFFu;
                    const uint32_t shader_wrmask = (a.dst_regid >> 8u) & 0xFu;
                    if (a.buffer_index >= vi.binding_count || a.offset > 0xFFFu || (a.dst_regid & ~0xFFFu) != 0u) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "bad vtx attr");
                    }
                    if (next_vfd.vb_va[a.buffer_index] == 0ULL) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "unbound attr vb");
                    }
                    bool is_float = true;
                    uint32_t writemask = 0xFu;
                    uint32_t vswap = static_cast<uint32_t>(A830_SWAP_WZYX);
                    const uint32_t hw_vfmt = map_vertex_format_a830(a.vertex_format, is_float, writemask, vswap);
                    if (hw_vfmt == static_cast<uint32_t>(A830_FMT6_NONE)) {
                        return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "bad vtx fmt");
                    }
                    const bool instanced = (vi.bindings[a.buffer_index].step_function & 0xFFFFu) != 0u;
                    const uint32_t step_rate = (vi.bindings[a.buffer_index].step_function >> 16u) & 0xFFFFu;
                    const uint32_t eff_wrmask = (shader_wrmask != 0u) ? shader_wrmask : writemask;
                    next_vfd.fetch_instr[ai] =
                        (a.buffer_index & 0x1Fu) |
                        ((a.offset & 0xFFFu) << 5u) |
                        (instanced ? (1u << 17u) : 0u) |
                        ((hw_vfmt & 0xFFu) << 20u) |
                        ((vswap & 0x3u) << 28u) |
                        (1u << 30u) |
                        (is_float ? (1u << 31u) : 0u);
                    next_vfd.fetch_step_rate[ai] = (instanced && step_rate > 0u) ? step_rate : 1u;
                    next_vfd.dest_cntl[ai] = (eff_wrmask & 0xFu) | ((dst_reg & 0xFFu) << 4u);
                }
                if (vfd_st.binding_count != next_vfd.binding_count ||
                    vfd_st.attr_count != next_vfd.attr_count ||
                    (next_vfd.binding_count > 0u &&
                     (std::memcmp(vfd_st.vb_va, next_vfd.vb_va, next_vfd.binding_count * sizeof(uint64_t)) != 0 ||
                      std::memcmp(vfd_st.vb_size, next_vfd.vb_size, next_vfd.binding_count * sizeof(uint32_t)) != 0 ||
                      std::memcmp(vfd_st.vb_stride, next_vfd.vb_stride, next_vfd.binding_count * sizeof(uint32_t)) != 0)) ||
                    (next_vfd.attr_count > 0u &&
                     (std::memcmp(vfd_st.fetch_instr, next_vfd.fetch_instr, next_vfd.attr_count * sizeof(uint32_t)) != 0 ||
                      std::memcmp(vfd_st.fetch_step_rate, next_vfd.fetch_step_rate, next_vfd.attr_count * sizeof(uint32_t)) != 0 ||
                      std::memcmp(vfd_st.dest_cntl, next_vfd.dest_cntl, next_vfd.attr_count * sizeof(uint32_t)) != 0))) {
                    pending_dirty |= A830_DRAW_DIRTY_VFD;
                }
                vfd_st = next_vfd;
                break;
            }
            case A830_CMD_SET_DEPTH_BIAS: {
                const float prev_bias = draw.depth_bias;
                const float prev_slope = draw.depth_bias_slope_scale;
                const float prev_clamp = draw.depth_bias_clamp;
                const uint32_t prev_cull = draw.cull_mode;
                const uint32_t prev_wind = draw.winding;
                uint32_t clip_clamp = 0u, db_flags = 0u;
                src.get_depth_bias(ci, draw.depth_bias, draw.depth_bias_slope_scale,
                                   draw.depth_bias_clamp, clip_clamp, db_flags);
                if (prev_bias != draw.depth_bias ||
                    prev_slope != draw.depth_bias_slope_scale ||
                    prev_clamp != draw.depth_bias_clamp) {
                    pending_dirty |= A830_DRAW_DIRTY_RAST;
                }
                if ((db_flags & A830_DEPTH_BIAS_FLAG_HAS_CULL_STATE) != 0u) {
                    draw.cull_mode = map_cull_mode((db_flags >> A830_DEPTH_BIAS_CULL_SHIFT) & A830_DEPTH_BIAS_CULL_MASK);
                    draw.winding = ((db_flags & A830_DEPTH_BIAS_FLAG_FRONT_CW) != 0u)
                                       ? A830_WINDING_CW : A830_WINDING_CCW;
                    if (!ctx.dyn_cull_valid || prev_cull != draw.cull_mode || prev_wind != draw.winding) {
                        pending_dirty |= A830_DRAW_DIRTY_RAST;
                    }
                    ctx.dyn_cull_valid = true;
                }
                if ((db_flags & A830_DEPTH_BIAS_FLAG_APPLY_CLIP_MODE) != 0u) {
                    const bool clamp_mode = (clip_clamp != 0u);
                    const bool vpx = ((db_flags & A830_DEPTH_BIAS_FLAG_VP_XFORM_DISABLE) != 0u);
                    const uint32_t new_vpx = vpx ? 1u : 0u;
                    const uint32_t new_zn  = (clamp_mode || vpx) ? 1u : 0u;
                    const uint32_t new_zf  = (clamp_mode || vpx) ? 1u : 0u;
                    const uint32_t new_n1  = ((db_flags & A830_DEPTH_BIAS_FLAG_DEPTH_CLIP_NEG1_TO_1) != 0u) ? 1u : 0u;
                    if (!ctx.dyn_clip_valid || ctx.dyn_vp_xform_disable != new_vpx ||
                        ctx.dyn_znear_clip_disable != new_zn || ctx.dyn_zfar_clip_disable != new_zf) {
                        pending_dirty |= A830_DRAW_DIRTY_RAST;
                    }
                    if (!ctx.dyn_neg1_to_1_valid || ctx.dyn_neg1_to_1 != new_n1) {
                        pending_dirty |= A830_DRAW_DIRTY_RAST | A830_DRAW_DIRTY_VIEWPORT;
                    }
                    ctx.dyn_clip_valid = true;
                    ctx.dyn_vp_xform_disable = new_vpx;
                    ctx.dyn_znear_clip_disable = new_zn;
                    ctx.dyn_zfar_clip_disable = new_zf;
                    ctx.dyn_neg1_to_1_valid = true;
                    ctx.dyn_neg1_to_1 = new_n1;
                }
                break;
            }
            case A830_CMD_SET_FS_PREFETCH:
            case A830_CMD_SET_VISIBILITY_RESULT:
            case A830_CMD_SIGNAL_FENCE:
            case A830_CMD_WAIT_FENCE:
                break;
            case A830_CMD_DRAW_PRIMITIVES: {
                if constexpr (!CmdSource::kTyped) {
                    if (!has_pipe || !draw.vs) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "draw no pipeline");
                    }
                } else {
#if defined(A830_PM4_HOST_TEST)
                    assert(has_pipe && draw.vs);
#endif
                }
                uint32_t prim = 0u;
                src.get_draw_prim(ci, prim, draw.vertex_start, draw.vertex_count,
                                  draw.instance_count, draw.base_instance);
                draw.primitive_type = map_prim_type(prim);
                draw.base_vertex = 0;
                draw.indexed = 0u;
                draw.index_bo = nullptr;
                draw.index_offset = 0ULL;
                draw.is_indirect = 0u;
                draw.prim_restart_explicit = 0u;
                draw.indirect_draw_count = 0u;
                draw.indirect_stride = 0u;
                if (should_skip_draw_for_tile()) {
                    tile_pending_barrier_mask |= (draw.memory_barrier_mask & ~A830_BARRIER_FB_FETCH);
                    break;
                }
                if (const A830EmitStatus dst = emit_draw_checked(ci, opcode, "emit_draw capacity", "emit_draw");
                    dst != A830_EMIT_OK) {
                    return dst;
                }
                break;
            }
            case A830_CMD_DRAW_INDEXED_PRIMITIVES: {
                if constexpr (!CmdSource::kTyped) {
                    if (!has_pipe || !draw.vs) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "drawidx no pipe");
                    }
                } else {
#if defined(A830_PM4_HOST_TEST)
                    assert(has_pipe && draw.vs);
#endif
                }
                uint64_t idx_va = 0ULL, idx_sz = 0ULL;
                uint32_t prim = 0u, pr_flags = 0u, pr_idx = 0u;
                bool has_pr = false;
                src.get_draw_idx(ci, idx_va, idx_sz, prim, draw.index_type,
                                 draw.vertex_count, draw.instance_count, draw.base_vertex,
                                 draw.base_instance, has_pr, pr_flags, pr_idx);
                a830_bo_t idx_bo{};
                idx_bo.handle = 1ULL;
                idx_bo.iova = idx_va;
                idx_bo.size = idx_sz;
                draw.primitive_type = map_prim_type(prim);
                draw.vertex_start = 0u;
                draw.indexed = 1u;
                draw.index_bo = &idx_bo;
                draw.index_offset = 0ULL;
                draw.is_indirect = 0u;
                draw.indirect_draw_count = 0u;
                draw.indirect_stride = 0u;
                draw.prim_restart_explicit = 0u;
                draw.prim_restart_enable = 0u;
                draw.prim_restart_has_custom = 0u;
                draw.prim_restart_custom_index = 0u;
                if (has_pr) {
                    const bool disable_pr = (pr_flags & A830_CB_PRIM_RESTART_FLAG_DISABLE) != 0u;
                    const bool custom_pr = (pr_flags & A830_CB_PRIM_RESTART_FLAG_CUSTOM_INDEX) != 0u;
                    if (disable_pr || custom_pr) {
                        draw.prim_restart_explicit = 1u;
                        draw.prim_restart_enable = disable_pr ? 0u : 1u;
                        draw.prim_restart_has_custom = (!disable_pr && custom_pr) ? 1u : 0u;
                        draw.prim_restart_custom_index = pr_idx;
                    }
                }
                if (should_skip_draw_for_tile()) {
                    tile_pending_barrier_mask |= (draw.memory_barrier_mask & ~A830_BARRIER_FB_FETCH);
                    break;
                }
                if (const A830EmitStatus dst = emit_draw_checked(ci, opcode, "emit_draw_idx capacity", "emit_draw_idx");
                    dst != A830_EMIT_OK) {
                    return dst;
                }
                break;
            }
            case A830_CMD_DRAW_PRIMITIVES_INDIRECT: {
                if constexpr (!CmdSource::kTyped) {
                    if (!has_pipe || !draw.vs) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "drawind no pipe");
                    }
                } else {
#if defined(A830_PM4_HOST_TEST)
                    assert(has_pipe && draw.vs);
#endif
                }
                uint64_t ind_va = 0ULL;
                uint32_t prim = 0u, draw_count = 0u, stride = 0u;
                src.get_draw_ind(ci, ind_va, prim, draw_count, stride);
                draw.primitive_type = map_prim_type(prim);
                draw.vertex_start = 0u;
                draw.vertex_count = 0u;
                draw.instance_count = 0u;
                draw.base_vertex = 0;
                draw.base_instance = 0u;
                draw.indexed = 0u;
                draw.index_bo = nullptr;
                draw.index_offset = 0ULL;
                draw.is_indirect = 1u;
                draw.indirect_iova = ind_va;
                draw.indirect_offset = 0ULL;
                draw.prim_restart_explicit = 0u;
                draw.indirect_draw_count = 0u;
                draw.indirect_stride = 0u;
                if (should_skip_draw_for_tile()) {
                    tile_pending_barrier_mask |= (draw.memory_barrier_mask & ~A830_BARRIER_FB_FETCH);
                    break;
                }
                if (draw_count == 0u) break;
                if (!ctx.indirect_wfm_done) {
                    if (!a830_rp.use_gmem && !ctx.recording_gmem_ib2 && !(tile_clip && tile_clip->active)) {
                        const A830EmitStatus rst_wfm = split_sysmem_midpass(16u, ci);
                        if (rst_wfm != A830_EMIT_OK) {
                            return fail_at(rst_wfm, __FILE__, __LINE__, ci, opcode, "indirect wfm room");
                        }
                    } else if (!ensure_stream_scratch_capacity(ctx, 24u)) {
                        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "indirect wfm cap");
                    }
                    const a830_status_t wst = a830_pm4_emit_rb_to_tpl1_barrier(&ctx.stream, true, false, true, true);
                    if (wst != A830_OK) {
                        return fail_at(map_a830_status(wst), __FILE__, __LINE__, ci, opcode, "indirect wfm");
                    }
                    const a830_status_t mst = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_FOR_ME, NULL, 0u);
                    if (mst != A830_OK) {
                        return fail_at(map_a830_status(mst), __FILE__, __LINE__, ci, opcode, "indirect wait_for_me");
                    }
                    ctx.indirect_wfm_done = true;
                }
                const bool can_ind_multi = draw.vs->driver_params_words > 0u &&
                                           draw.vs->driver_params_vec4_offset < 512u &&
                                           (draw_count <= 1u || stride >= 16u);
                const uint32_t loop_cnt = can_ind_multi ? 1u : draw_count;
                for (uint32_t di = 0u; di < loop_cnt; ++di) {
                    draw.indirect_offset = can_ind_multi ? 0ULL : (static_cast<uint64_t>(di) * stride);
                    draw.indirect_draw_count = can_ind_multi ? draw_count : 1u;
                    draw.indirect_stride = can_ind_multi ? (stride ? stride : 16u) : 0u;
                    if (const A830EmitStatus dst = emit_draw_checked(ci, opcode, "emit_draw_ind capacity", "emit_draw_ind");
                        dst != A830_EMIT_OK) {
                        return dst;
                    }
                }
                break;
            }

            case A830_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT: {
                if constexpr (!CmdSource::kTyped) {
                    if (!has_pipe || !draw.vs) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "drawindi no pipe");
                    }
                } else {
#if defined(A830_PM4_HOST_TEST)
                    assert(has_pipe && draw.vs);
#endif
                }
                uint64_t idx_va = 0ULL, ind_va = 0ULL;
                uint32_t prim_type = 0u, idx_type = 0u, max_indices = 0u, draw_count = 0u, stride = 0u;
                uint32_t pr_flags = 0u, pr_idx = 0u;
                bool has_pr = false;
                src.get_draw_idx_ind(ci, idx_va, ind_va, prim_type, idx_type, max_indices, draw_count, stride,
                                     has_pr, pr_flags, pr_idx);
                if (idx_va == 0ULL || ind_va == 0ULL || max_indices == 0u) {
                    return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "drawindi args");
                }
                if (idx_type > static_cast<uint32_t>(A830_INDEX_TYPE_UINT32) ||
                    (draw_count > 1u && (stride & 3u) != 0u) ||
                    (idx_va & ((idx_type == A830_INDEX_TYPE_UINT32) ? 3ULL : 1ULL)) != 0ULL) {
                    return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "drawindi align");
                }
                a830_bo_t idx_bo{};
                idx_bo.handle = 1ULL;
                idx_bo.iova = idx_va;
                idx_bo.size = static_cast<uint64_t>(max_indices) * ((idx_type == A830_INDEX_TYPE_UINT32) ? 4u : 2u);
                draw.primitive_type = map_prim_type(prim_type);
                draw.index_type = idx_type;
                draw.vertex_start = 0u;
                draw.vertex_count = 0u;
                draw.instance_count = 0u;
                draw.base_vertex = 0;
                draw.base_instance = 0u;
                draw.indexed = 1u;
                draw.index_bo = &idx_bo;
                draw.index_offset = 0ULL;
                draw.is_indirect = 1u;
                draw.indirect_iova = ind_va;
                draw.indirect_offset = 0ULL;
                draw.indirect_draw_count = 0u;
                draw.indirect_stride = 0u;
                draw.prim_restart_explicit = 0u;
                draw.prim_restart_enable = 0u;
                draw.prim_restart_has_custom = 0u;
                draw.prim_restart_custom_index = 0u;
                if (has_pr) {
                    const bool disable_pr = (pr_flags & A830_CB_PRIM_RESTART_FLAG_DISABLE) != 0u;
                    const bool custom_pr = (pr_flags & A830_CB_PRIM_RESTART_FLAG_CUSTOM_INDEX) != 0u;
                    if (disable_pr || custom_pr) {
                        draw.prim_restart_explicit = 1u;
                        draw.prim_restart_enable = disable_pr ? 0u : 1u;
                        draw.prim_restart_has_custom = (!disable_pr && custom_pr) ? 1u : 0u;
                        draw.prim_restart_custom_index = pr_idx;
                    }
                }
                if (should_skip_draw_for_tile()) {
                    tile_pending_barrier_mask |= (draw.memory_barrier_mask & ~A830_BARRIER_FB_FETCH);
                    break;
                }
                if (draw_count == 0u) break;
                if (!ctx.indirect_wfm_done) {
                    if (!a830_rp.use_gmem && !ctx.recording_gmem_ib2 && !(tile_clip && tile_clip->active)) {
                        const A830EmitStatus rst_wfm = split_sysmem_midpass(16u, ci);
                        if (rst_wfm != A830_EMIT_OK) {
                            return fail_at(rst_wfm, __FILE__, __LINE__, ci, opcode, "indirect wfm room");
                        }
                    } else if (!ensure_stream_scratch_capacity(ctx, 24u)) {
                        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "indirect wfm cap");
                    }
                    const a830_status_t wst = a830_pm4_emit_rb_to_tpl1_barrier(&ctx.stream, true, false, true, true);
                    if (wst != A830_OK) {
                        return fail_at(map_a830_status(wst), __FILE__, __LINE__, ci, opcode, "indirect wfm");
                    }
                    const a830_status_t mst = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_FOR_ME, NULL, 0u);
                    if (mst != A830_OK) {
                        return fail_at(map_a830_status(mst), __FILE__, __LINE__, ci, opcode, "indirect wait_for_me");
                    }
                    ctx.indirect_wfm_done = true;
                }
                const bool can_ind_multi = draw.vs->driver_params_words > 0u &&
                                           draw.vs->driver_params_vec4_offset < 512u &&
                                           (draw_count <= 1u || stride >= 20u);
                const uint32_t loop_cnt = can_ind_multi ? 1u : draw_count;
                for (uint32_t di = 0u; di < loop_cnt; ++di) {
                    draw.indirect_offset = can_ind_multi ? 0ULL : (static_cast<uint64_t>(di) * stride);
                    draw.indirect_draw_count = can_ind_multi ? draw_count : 1u;
                    draw.indirect_stride = can_ind_multi ? (stride ? stride : 20u) : 0u;
                    if (const A830EmitStatus dst = emit_draw_checked(ci, opcode, "emit_draw_indi capacity", "emit_draw_indi");
                        dst != A830_EMIT_OK) {
                        return dst;
                    }
                }
                break;
            }
            case A830_CMD_BARRIER: {
                uint32_t bflags = 0u, bpass = 0u, res_hints = 0u;
                uint64_t bsrc = 0ULL, bdst = 0ULL;
                src.get_barrier(ci, bflags, bpass, bsrc, bdst, res_hints);
                const bool clean_color = (res_hints == 0u) || ((res_hints & 2u) != 0u) ||
                                         ((bsrc & A830_CB_STAGE_COLOR_OUTPUT) != 0ULL);
                const bool clean_depth = (bsrc & A830_CB_STAGE_DEPTH_STENCIL) != 0ULL;
                const bool clean_uche  = (res_hints == 0u) || ((res_hints & (1u | 4u | 8u)) != 0u);
                if (!a830_rp.use_gmem && !ctx.recording_gmem_ib2 && !(tile_clip && tile_clip->active)) {
                    const A830EmitStatus rst = split_sysmem_midpass(12u, ci);
                    if (rst != A830_EMIT_OK) {
                        return fail_at(rst, __FILE__, __LINE__, ci, opcode, "inpass barrier capacity");
                    }
                } else if (!ensure_stream_scratch_capacity(ctx, 24u)) {
                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "inpass barrier cap");
                }
                const a830_status_t bst = a830_pm4_emit_rb_to_tpl1_barrier(
                    &ctx.stream, clean_color, clean_depth, clean_uche, true);
                if (bst != A830_OK) return fail_at(map_a830_status(bst), __FILE__, __LINE__, ci, opcode, "inpass barrier");
                break;
            }
            default:
                if constexpr (!CmdSource::kTyped) {
                    return fail_at(A830_EMIT_ERR_INVALID_COMMAND_OPCODE, __FILE__, __LINE__, ci, opcode, "invalid inner cmd");
                }
                break;
        }
    }
    return A830_EMIT_OK;
}

struct A830ComputeReflection {
    uint32_t instrlen;
    uint32_t shared_size_bytes;
    uint32_t threadsize_mode;
    uint32_t flags;
    uint32_t local_id_regid;
    uint32_t linear_local_id_regid;
    uint32_t wgid_constid;
    uint32_t wgsize_constid;
    uint32_t wgoffset_constid;
    uint32_t wg_tile_width;
    uint32_t wg_tile_height;
    uint32_t ntex_nsamp_nuav;
    uint64_t pvtmem_va;
    uint32_t pvtmem_size_per_item;
    uint32_t pvtmem_hw_stack_size;
    uint32_t pvtmem_total_size;
    uint32_t pvtmem_stack_offset;
};
static_assert(sizeof(A830ComputeReflection) == 72u, "NmComputePipelineReflection ABI mismatch");

constexpr uint32_t kA830CsReflectEarlyPreamble = 1u << 0;
constexpr uint32_t kA830CsReflectBindlessTex   = 1u << 1;
constexpr uint32_t kA830CsReflectBindlessSamp  = 1u << 2;
constexpr uint32_t kA830CsReflectBindlessUav   = 1u << 3;
constexpr uint32_t kA830CsReflectBindlessUbo   = 1u << 4;
constexpr uint32_t kA830CsReflectWgZFirst      = 1u << 5;
constexpr uint32_t kA830CsReflectWiTiled       = 1u << 6;
constexpr uint32_t kA830CsReflectPvtPerWave    = 1u << 7;
constexpr uint32_t kA830CsReflectRoundRobin    = 1u << 8;

static inline bool is_valid_wie_shared_gpr(uint32_t reg) {
    /* Mesa tu_shader.cc:2227-2230 (#237.5): shared GPRs r48..r55 (0xC0..0xDF) or r63.x (0xFC). */
    return reg == 0xFCu || (reg >= 0xC0u && reg < 0xE0u);
}

struct A830ComputeState {
    struct PendingBl {
        uint32_t slot;
        uint64_t va;
    };
    struct PendingUbo {
        uint32_t idx;
        uint64_t va;
        uint64_t bytes;
    };
    struct PendingConst {
        uint32_t dst_off_vec4;
        bool is_indirect;
        uint64_t src_va;
        uint32_t num_vec4s;
        uint32_t payload_offset;
        uint32_t payload_bytes;
    };

    bool valid = false;
    bool pipeline_dirty = false;
    uint64_t cs_iova = 0ULL;
    uint32_t constlen_vec4 = 0u;
    uint32_t full_regs = 0u;
    uint32_t half_regs = 0u;
    uint32_t branchstack = 0u;
    uint32_t instrlen = 1u;
    uint32_t shared_size_bytes = 0u;
    uint32_t shared_size_blocks = 1u;
    uint32_t bindless_mask = 0xFu;
    bool early_preamble = false;
    bool wg_rast_z_first = false;
    bool workitem_rast_tiled = false;
    bool pvtmem_per_wave = false;
    bool round_robin_mode = false;
    uint32_t local_id_regid = 0xFCu;
    uint32_t linear_local_id_regid = 0xFCu;
    uint32_t wgid_constid = 0xFCu;
    uint32_t wgsize_constid = 0xFCu;
    uint32_t wgoffset_constid = 0xFCu;
    uint32_t wg_tile_width = 4u;
    uint32_t wg_tile_height = 4u;
    // Stage B.4: dirty-tracked dynamic per-dispatch SP_CS_WIE_CNTL_1 / SP_CS_WGE_CNTL state
    // (Mesa fd6_compute.cc:42-53, 143-146: WORKITEMRASTORDER_TILED + Z-first + ly-adaptive tile_h).
    bool wie_wge_emitted = false;
    bool last_eff_tiled = false;
    bool last_eff_z_first = false;
    uint32_t last_tile_h = 4u;
    uint32_t ntex = 0u;
    uint32_t nsamp = 0u;
    uint32_t nuav = 0u;
    uint64_t pvtmem_va = 0ULL;
    uint32_t pvtmem_size_per_item = 0u;
    uint32_t pvtmem_hw_stack_size = 0u;
    uint32_t pvtmem_total_size = 0u;
    uint32_t pvtmem_stack_offset = 0u;
    static constexpr uint32_t kMaxPendingBl    = 8u;
    static constexpr uint32_t kMaxPendingUbo   = 32u;
    static constexpr uint32_t kMaxPendingConst = 32u;
    PendingBl    pending_bl[kMaxPendingBl]{};
    uint32_t     pending_bl_count = 0u;
    PendingUbo   pending_ubos[kMaxPendingUbo]{};
    uint32_t     pending_ubos_count = 0u;
    PendingConst pending_consts[kMaxPendingConst]{};
    uint32_t     pending_consts_count = 0u;
};

static a830_status_t emit_compute_pipeline_state_a830(a830_pm4_stream_t *stream,
                                                      A830ComputeState &cs,
                                                      bool &sp_const_emitted) {
    /* Mesa fd6_program.cc:227 & fd6_compute.cc:38-39: !supports_double_threadsize requires
     * THREAD128 (1) on SP_CS_CNTL_0 / SP_CS_WIE_CNTL_1 / SP_CS_WGE_CNTL, THREADMODE = MULTI (0)
     * (adreno_common.xml:340-343), and SP_PS_WAVE_CNTL = 0 (a6xx.xml:4701 A8XX variant).
     */
    const uint32_t thrsz_cs = 1u;
    const uint32_t branchstack_hw = (cs.branchstack + 1u) & ~1u;
    const enum a830_a6xx_const_ram_mode cram_mode =
        (cs.constlen_vec4 > 256u) ? A830_CONSTLEN_512 :
        (cs.constlen_vec4 > 192u) ? A830_CONSTLEN_256 :
        (cs.constlen_vec4 > 128u) ? A830_CONSTLEN_192 : A830_CONSTLEN_128;

    a830_status_t st = A830_OK;

    /* fix14 §2 A4: SP_MODE_CNTL (= GL_DEMOTE 0x5, identical to the value the segment preamble
     * already programs), SP_PS_WAVE_CNTL / SP_CS_HYSTERESIS / SP_CS_VGS_CNTL / SP_CS_PROGRAM_COUNTER_OFFSET
     * are hard-wired constants here, so they only need programming once per IB segment. */
    if (!sp_const_emitted) {
        st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_MODE_CNTL,
                               PM4_A830_SP_MODE_CNTL_GL_DEMOTE);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_reg(stream, A830_REG_SP_PS_WAVE_CNTL, 0u);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_reg(stream, A830_REG_SP_CS_HYSTERESIS, 0u);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_reg(stream, A830_REG_A7XX_SP_CS_VGS_CNTL, 0u);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_CS_PROGRAM_COUNTER_OFFSET, 0u);
        if (st != A830_OK) return st;
    }

    st = a830_pm4_emit_reg(stream, PM4_A830_REG_SP_UPDATE_CNTL, PM4_A830_SP_UPDATE_CS_STATE);
    if (st != A830_OK) return st;

    /* SP_CS_CONST_CONFIG (0xA9CD) MUST enable READ_IMM_SHARED_CONSTS (bit 9) BEFORE any
     * CP_LOAD_STATE6_FRAG(SB6_CS_SHADER, ST6_CONSTANTS / ST6_UBO) uploads run!
     */
    st = a830_pm4_emit_reg(stream, PM4_A830_REG_SP_CS_CONST_CONFIG,
                           pm4_a830_pack_cs_const_config(cs.constlen_vec4, 1u, 1u));
    if (st != A830_OK) return st;

    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_CS_CONFIG,
                           a830_gen8_sp_xs_config(1u, cs.ntex, cs.nsamp, cs.nuav, cs.bindless_mask));
    if (st != A830_OK) return st;

    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_CS_CNTL_0,
                           a830_gen8_sp_cs_cntl_0(cs.half_regs, cs.full_regs, branchstack_hw,
                                                  thrsz_cs, cs.round_robin_mode ? 1u : 0u,
                                                  cs.early_preamble ? 1u : 0u, 1u /* mergedregs */));
    if (st != A830_OK) return st;

    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_CS_CNTL_1,
                           a830_gen8_sp_cs_cntl_1(cs.shared_size_blocks, cram_mode, 0u));
    if (st != A830_OK) return st;

    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_CS_INSTR_SIZE, cs.instrlen ? cs.instrlen : 1u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg64(stream, A830_REG_A6XX_SP_CS_BASE, cs.cs_iova);
    if (st != A830_OK) return st;

    const bool has_pvt = (cs.pvtmem_va != 0ULL && cs.pvtmem_total_size != 0u);
    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_CS_PVT_MEM_PARAM,
                           has_pvt ? pm4_a830_pack_pvt_mem_param(cs.pvtmem_size_per_item, cs.pvtmem_hw_stack_size) : 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg64(stream, A830_REG_A6XX_SP_CS_PVT_MEM_BASE, has_pvt ? cs.pvtmem_va : 0ULL);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_CS_PVT_MEM_SIZE,
                           has_pvt ? pm4_a830_pack_pvt_mem_size(cs.pvtmem_total_size, cs.pvtmem_per_wave ? 1u : 0u) : 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_CS_PVT_MEM_STACK_OFFSET,
                           has_pvt ? pm4_a830_pack_pvt_mem_stack_offset(cs.pvtmem_stack_offset) : 0u);
    if (st != A830_OK) return st;

    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_CS_WIE_CNTL_0,
                           a830_gen8_sp_cs_wie_cntl_0(cs.wgid_constid, cs.wgsize_constid,
                                                      cs.wgoffset_constid, cs.local_id_regid));
    if (st != A830_OK) return st;
    const uint32_t init_tile_w = cs.wg_tile_width ? cs.wg_tile_width : 4u;
    const uint32_t init_tile_h = cs.wg_tile_height ? cs.wg_tile_height : 4u;
    st = a830_pm4_emit_reg(stream, A830_REG_A7XX_SP_CS_WIE_CNTL_1,
                           a830_gen8_sp_cs_wie_cntl_1(cs.linear_local_id_regid, thrsz_cs, 0u,
                                                      cs.workitem_rast_tiled ? A830_WORKITEMRASTORDER_TILED
                                                                             : A830_WORKITEMRASTORDER_LINEAR));
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_A7XX_SP_CS_WGE_CNTL,
                           a830_gen8_sp_cs_wge_cntl(cs.linear_local_id_regid, thrsz_cs,
                                                    cs.wg_rast_z_first ? 1u : 0u,
                                                    init_tile_w, init_tile_h));
    if (st != A830_OK) return st;
    cs.wie_wge_emitted = true;
    cs.last_eff_tiled = cs.workitem_rast_tiled;
    cs.last_eff_z_first = cs.wg_rast_z_first;
    cs.last_tile_h = init_tile_h;

    if (!sp_const_emitted) {
        /* Zero-valued bindless / UAV bases: constant for the whole segment as well. */
        st = a830_pm4_emit_reg64(stream, A830_REG_A6XX_SP_CS_SAMPLER_BASE, 0ULL);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_reg64(stream, A830_REG_A6XX_SP_CS_TEXMEMOBJ_BASE, 0ULL);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_CS_TSIZE, 0u);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_reg64(stream, A830_REG_A7XX_SP_CS_UAV_BASE, 0ULL);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_CS_USIZE, 0u);
        if (st != A830_OK) return st;
        sp_const_emitted = true;
    }
    return A830_OK;
}

static bool compute_state_hw_equal(const A830ComputeState &a, const A830ComputeState &b) {
    return a.cs_iova == b.cs_iova &&
           a.constlen_vec4 == b.constlen_vec4 &&
           a.full_regs == b.full_regs &&
           a.half_regs == b.half_regs &&
           a.branchstack == b.branchstack &&
           a.instrlen == b.instrlen &&
           a.shared_size_bytes == b.shared_size_bytes &&
           a.shared_size_blocks == b.shared_size_blocks &&
           a.bindless_mask == b.bindless_mask &&
           a.early_preamble == b.early_preamble &&
           a.wg_rast_z_first == b.wg_rast_z_first &&
           a.workitem_rast_tiled == b.workitem_rast_tiled &&
           a.pvtmem_per_wave == b.pvtmem_per_wave &&
           a.round_robin_mode == b.round_robin_mode &&
           a.local_id_regid == b.local_id_regid &&
           a.linear_local_id_regid == b.linear_local_id_regid &&
           a.wgid_constid == b.wgid_constid &&
           a.wgsize_constid == b.wgsize_constid &&
           a.wgoffset_constid == b.wgoffset_constid &&
           a.wg_tile_width == b.wg_tile_width &&
           a.wg_tile_height == b.wg_tile_height &&
           a.ntex == b.ntex &&
           a.nsamp == b.nsamp &&
           a.nuav == b.nuav &&
           a.pvtmem_va == b.pvtmem_va &&
           a.pvtmem_size_per_item == b.pvtmem_size_per_item &&
           a.pvtmem_hw_stack_size == b.pvtmem_hw_stack_size &&
           a.pvtmem_total_size == b.pvtmem_total_size &&
           a.pvtmem_stack_offset == b.pvtmem_stack_offset;
}

static a830_status_t emit_compute_dispatch_body_a830(a830_pm4_stream_t *stream,
                                                     A830ComputeState &cs,
                                                     bool is_indirect,
                                                     bool need_mode_switch,
                                                     uint32_t gx, uint32_t gy, uint32_t gz,
                                                     uint32_t lx, uint32_t ly, uint32_t lz,
                                                     uint32_t llx, uint32_t lly, uint32_t llz,
                                                     uint64_t indirect_iova,
                                                     uint64_t bl_va,
                                                     const uint8_t *push_consts,
                                                     uint32_t push_const_bytes) {
    /* NOTE: NEVER emit SP_UPDATE_CNTL or SP_CS_CONST_CONFIG here; constants/UBOs uploaded
     * between BIND_COMPUTE_PIPELINE and DISPATCH_COMPUTE must survive until CP_EXEC_CS.
     * Stage B.3: Back-to-back compute dispatches skip redundant CP_SET_DRAW_STATE(DISABLE_ALL)
     * and CP_SET_MARKER(RM6_COMPUTE) when already in compute mode.
     * Stage B.4: Dynamic Mesa Turnip (fd6_compute.cc:42-53, 143-146) workitem rasterization
     * order & WGE tile height, dirty-tracked so identical back-to-back dispatches emit 0 dwords.
     * THREADSIZE stays THREAD128 (1u) per Mesa Gen8 !supports_double_threadsize invariant.
     */
    a830_status_t st = A830_OK;
    {
        const uint32_t thrsz_cs = 1u;
        const bool is_2d_or_3d = (ly > 1u || lz > 1u);
        const bool eff_tiled = cs.workitem_rast_tiled && is_2d_or_3d;
        const bool eff_z_first = cs.wg_rast_z_first && is_2d_or_3d;
        const uint32_t tile_w = cs.wg_tile_width ? cs.wg_tile_width : 4u;
        const uint32_t eff_tile_h = eff_tiled
            ? ((ly % 8u == 0u) ? 3u : (ly % 4u == 0u) ? 5u : (ly % 2u == 0u) ? 9u : 17u)
            : (cs.wg_tile_height ? cs.wg_tile_height : 4u);
        if (!cs.wie_wge_emitted ||
            eff_tiled != cs.last_eff_tiled ||
            eff_z_first != cs.last_eff_z_first ||
            eff_tile_h != cs.last_tile_h) {
            st = a830_pm4_emit_reg(
                stream, A830_REG_A7XX_SP_CS_WIE_CNTL_1,
                a830_gen8_sp_cs_wie_cntl_1(
                    cs.linear_local_id_regid, thrsz_cs, 0u,
                    eff_tiled ? A830_WORKITEMRASTORDER_TILED : A830_WORKITEMRASTORDER_LINEAR));
            if (st != A830_OK) return st;
            st = a830_pm4_emit_reg(
                stream, A830_REG_A7XX_SP_CS_WGE_CNTL,
                a830_gen8_sp_cs_wge_cntl(cs.linear_local_id_regid, thrsz_cs,
                                         eff_z_first ? 1u : 0u, tile_w, eff_tile_h));
            if (st != A830_OK) return st;
            cs.wie_wge_emitted = true;
            cs.last_eff_tiled = eff_tiled;
            cs.last_eff_z_first = eff_z_first;
            cs.last_tile_h = eff_tile_h;
        }
    }
    if (need_mode_switch) {
        const uint32_t dis_ds[3] = { PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL, 0u, 0u };
        st = a830_pm4_emit_pkt7(stream, A830_CP_SET_DRAW_STATE, dis_ds, 3u);
        if (st != A830_OK) return st;
    }

    if (push_const_bytes > 0u && push_consts) {
        st = emit_load_state6_constants(stream, 5u, 0u, push_consts, push_const_bytes);
        if (st != A830_OK) return st;
    }

    if (bl_va != 0ULL) {
        st = emit_bindless_slot_a830(stream, true, 0u, bl_va);
        if (st != A830_OK) return st;
    }

    const bool instrlen_wa = (cs.instrlen > 127u);
    const uint32_t dbg_label_w0 = PM4_A830_EV_DEBUG_LABEL;
    if (instrlen_wa) {
        st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_PS_INSTR_SIZE, cs.instrlen);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_pkt7(stream, A830_CP_EVENT_WRITE7, &dbg_label_w0, 1u);
        if (st != A830_OK) return st;
    }

    if (need_mode_switch) {
        const uint32_t marker = a830_gen8_cp_set_marker(A830_RM6_COMPUTE, 0u);
        st = a830_pm4_emit_pkt7(stream, A830_CP_SET_MARKER, &marker, 1u);
        if (st != A830_OK) return st;
    }

    if (is_indirect) {
        const uint32_t nd0 = a830_gen8_sp_cs_ndrange_0(3u, lx - 1u, ly - 1u, lz - 1u);
        st = a830_pm4_emit_reg(stream, A830_REG_A7XX_SP_CS_NDRANGE_0, nd0);
        if (st != A830_OK) return st;
        const uint32_t nd7 = a830_gen8_sp_cs_ndrange_7(lx - 1u, ly - 1u, lz - 1u);
        st = a830_pm4_emit_reg(stream, A830_REG_A7XX_SP_CS_NDRANGE_7, nd7);
        if (st != A830_OK) return st;
        const uint32_t exec_ind[4] = {
            0u,
            static_cast<uint32_t>(indirect_iova & 0xFFFFFFFFULL),
            static_cast<uint32_t>(indirect_iova >> 32u),
            a830_gen8_cp_exec_cs_indirect_3(lx - 1u, ly - 1u, lz - 1u)
        };
        st = a830_pm4_emit_pkt7(stream, A830_CP_EXEC_CS_INDIRECT, exec_ind, 4u);
    } else {
        const uint32_t gsx = (gx - 1u) * lx + llx;
        const uint32_t gsy = (gy - 1u) * ly + lly;
        const uint32_t gsz = (gz - 1u) * lz + llz;
        const uint32_t ndrange[7] = {
            a830_gen8_sp_cs_ndrange_0(3u, lx - 1u, ly - 1u, lz - 1u),
            gsx, 0u, gsy, 0u, gsz, 0u
        };
        st = a830_pm4_emit_pkt4(stream, A830_REG_A7XX_SP_CS_NDRANGE_0, ndrange, 7u);
        if (st != A830_OK) return st;

        const uint32_t kgroup[4] = {
            gx, gy, gz,
            a830_gen8_sp_cs_ndrange_7(llx - 1u, lly - 1u, llz - 1u)
        };
        st = a830_pm4_emit_pkt4(stream, A830_REG_A7XX_SP_CS_KERNEL_GROUP_X, kgroup, 4u);
        if (st != A830_OK) return st;

        const uint32_t exec_dir[4] = { 0u, gx, gy, gz };
        st = a830_pm4_emit_pkt7(stream, A830_CP_EXEC_CS, exec_dir, 4u);
    }
    if (st != A830_OK) return st;

    if (instrlen_wa) {
        st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_PS_INSTR_SIZE, 1u);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_pkt7(stream, A830_CP_EVENT_WRITE7, &dbg_label_w0, 1u);
        if (st != A830_OK) return st;
    }

    /* Stage B.2: Rely on metal-plan's hazard-scoped A830_CMD_BARRIER and flush_segment's
     * end-of-segment DRAM sync instead of nuking L2 UCHE + draining all 3 slices after every
     * CP_EXEC_CS dispatch (matches pm4-a740/src/emitter.cpp:5893-5918).
     * Emergency runtime escape hatch: A830_V2_A830_PER_DISPATCH_FLUSH=1 restores Stage A.2 flush.
     */
    static const bool sPerDispatchFlush = []() {
        const char *e = std::getenv("NM_V2_A830_PER_DISPATCH_FLUSH");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    if (sPerDispatchFlush) {
        const uint32_t ev_clean = a830_gen8_cp_event_write7(A830_EV_CACHE_CLEAN);
        st = a830_pm4_emit_pkt7(stream, A830_CP_EVENT_WRITE7, &ev_clean, 1u);
        if (st != A830_OK) return st;
        const uint32_t ev_inv = a830_gen8_cp_event_write7(A830_EV_CACHE_INVALIDATE7);
        st = a830_pm4_emit_pkt7(stream, A830_CP_EVENT_WRITE7, &ev_inv, 1u);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_pkt7(stream, A830_CP_WAIT_MEM_WRITES, nullptr, 0u);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_pkt7(stream, A830_CP_WAIT_FOR_IDLE, nullptr, 0u);
        if (st != A830_OK) return st;
        return a830_pm4_emit_pkt7(stream, A830_CP_WAIT_FOR_ME, nullptr, 0u);
    }
    return A830_OK;
}

template <typename CmdSource>
static A830EmitStatus emit_batch_core_tpl(const CmdSource &src,
                                          uint32_t fence_count,
                                          const A830FenceDependency *fences,
                                          const A830Pm4EmitConfig *config,
                                          bool borrowed,
                                          const A830Pm4OutputSink *sink,
                                          A830Pm4SegmentedResult *out_result,
                                          uint32_t *out_segment_count) {
    /* Phase 7: SM8750 UBWC 5.0 (A830_LAYOUT_UBWC_4) is enabled on A830 color surfaces. */
    if constexpr (!CmdSource::kTyped) {
        const uint32_t rcount = src.resource_count();
        for (uint32_t ri = 0u; ri < rcount; ++ri) {
            const uint16_t lay = src.resource_at(ri)->layout;
            if (lay != A830_LAYOUT_LINEAR &&
                lay != A830_LAYOUT_TILED_6_3 &&
                lay != A830_LAYOUT_UBWC_4) {
                return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ri, 0u, "unsupported surface layout");
            }
        }
    }

    EmitContext &ctx = t_emit_ctx;
    if (borrowed && !sink) {
        if (t_borrowed_words.capacity() > ctx.words.capacity()) std::swap(ctx.words, t_borrowed_words);
        if (t_borrowed_segs.capacity() > ctx.segments.capacity()) std::swap(ctx.segments, t_borrowed_segs);
        if (t_borrowed_bos.capacity() > ctx.bo_refs.capacity()) std::swap(ctx.bo_refs, t_borrowed_bos);
        if (t_borrowed_relocs.capacity() > ctx.relocs.capacity()) std::swap(ctx.relocs, t_borrowed_relocs);
        if (t_borrowed_fences.capacity() > ctx.fences.capacity()) std::swap(ctx.fences, t_borrowed_fences);
        if (t_borrowed_ib2_words.capacity() > ctx.ib2_words.capacity()) std::swap(ctx.ib2_words, t_borrowed_ib2_words);
        if (t_borrowed_ib2_patches.capacity() > ctx.ib2_patches.capacity()) std::swap(ctx.ib2_patches, t_borrowed_ib2_patches);
        t_borrowed_active = false;
    }
    ctx.reset_for_new_batch();
    ctx.sink = sink;
    struct SinkGuard {
        EmitContext &c;
        ~SinkGuard() {
            if (c.sink != nullptr && c.cur_ib1_ptr != nullptr) {
                (void)c.sink->commit_ib1(c.sink->user_ctx, c.cur_ib1_ptr, c.cur_ib1_iova, 0u, 0u);
                c.cur_ib1_ptr = nullptr;
                c.cur_ib1_iova = 0ULL;
                c.cur_ib1_cap = 0u;
            }
            c.sink = nullptr;
        }
    } sink_guard{ctx};
    if (!sink && ctx.words.capacity() < kInitialScratchDwords) {
        ctx.words.reserve(kInitialScratchDwords);
    }
    if (config) {
        if (config->max_dwords_per_ib >= 256u) ctx.max_dwords_per_ib = config->max_dwords_per_ib;
        if (config->max_bo_refs_per_ib > 0u) {
            ctx.max_bos_per_ib = std::min<uint32_t>(config->max_bo_refs_per_ib, kDefaultMaxBosPerIb);
        }
        if (config->max_relocs_per_ib > 0u) ctx.max_relocs_per_ib = config->max_relocs_per_ib;
        ctx.skip_reloc_tables = (config->flags & A830_PM4_EMIT_FLAG_NO_RELOC_TABLES) != 0u;
    }
    if (sink) {
        ctx.skip_reloc_tables = true;
    }

    if constexpr (!CmdSource::kTyped) {
        if (!ctx.skip_reloc_tables && fence_count > 0u) {
            ctx.fences.assign(fences, fences + fence_count);
        }
    } else {
        (void)fence_count;
        (void)fences;
    }
    if (begin_segment(ctx) != A830_OK) {
        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, 0u, 0u, "begin_segment");
    }

    A830ComputeState cur_cs{};

    auto flush_pending_bl_only = [&]() -> A830EmitStatus {
        for (uint32_t pi = 0u; pi < cur_cs.pending_bl_count; ++pi) {
            const auto &bl = cur_cs.pending_bl[pi];
            const a830_status_t bst = emit_bindless_slot_a830(&ctx.stream, true, bl.slot, bl.va);
            if (bst != A830_OK) return map_a830_status(bst);
        }
        cur_cs.pending_bl_count = 0u;
        return A830_EMIT_OK;
    };

    auto flush_cs_pipeline_and_pending = [&]() -> A830EmitStatus {
        if (!cur_cs.valid) return A830_EMIT_ERR_INVALID_ARGUMENT;
        if (cur_cs.pipeline_dirty) {
            const a830_status_t pst = emit_compute_pipeline_state_a830(&ctx.stream, cur_cs,
                                                                       ctx.sp_const_regs_emitted);
            if (pst != A830_OK) return map_a830_status(pst);
            cur_cs.pipeline_dirty = false;
        }
        const A830EmitStatus bl_st = flush_pending_bl_only();
        if (bl_st != A830_EMIT_OK) return bl_st;
        for (uint32_t ui = 0u; ui < cur_cs.pending_ubos_count; ++ui) {
            const auto &u = cur_cs.pending_ubos[ui];
            const a830_status_t ust = emit_load_state6_ubo(&ctx.stream, 5u, u.idx, u.va, u.bytes);
            if (ust != A830_OK) return map_a830_status(ust);
        }
        cur_cs.pending_ubos_count = 0u;
        for (uint32_t ci2 = 0u; ci2 < cur_cs.pending_consts_count; ++ci2) {
            if constexpr (!CmdSource::kTyped) {
                const auto &pc = cur_cs.pending_consts[ci2];
                const a830_status_t cst = pc.is_indirect
                    ? emit_load_state6_constants_indirect(&ctx.stream, 5u, pc.dst_off_vec4, pc.src_va, pc.num_vec4s)
                    : emit_load_state6_constants(&ctx.stream, 5u, pc.dst_off_vec4,
                                                 src.payload_ptr(pc.payload_offset), pc.payload_bytes);
                if (cst != A830_OK) return map_a830_status(cst);
            } else {
                (void)ci2;
            }
        }
        cur_cs.pending_consts_count = 0u;
        return A830_EMIT_OK;
    };

    auto ensure_room_or_split_cs = [&](uint32_t need_dwords, uint32_t new_bos,
                                       uint32_t ci_ref) -> A830EmitStatus {
        const uint32_t segs_before = ctx.ib_index;
        const A830EmitStatus est = ensure_room_or_split(ctx, need_dwords, new_bos);
        if (est != A830_EMIT_OK) return est;
        if (ctx.ib_index > segs_before) {
            if (cur_cs.valid) {
                cur_cs.pipeline_dirty = true;
                cur_cs.wie_wge_emitted = false;
            }
            for (uint32_t s = 0u; s < 8u; ++s) {
                if (ctx.bl_cs_va[s] != 0ULL && cur_cs.pending_bl_count < A830ComputeState::kMaxPendingBl) {
                    cur_cs.pending_bl[cur_cs.pending_bl_count++] = A830ComputeState::PendingBl{s, ctx.bl_cs_va[s]};
                }
            }
            src.add_refs(ctx, ci_ref);
        }
        return A830_EMIT_OK;
    };

    (void)flush_cs_pipeline_and_pending;
    (void)ensure_room_or_split_cs;

    auto emitMainBarrier = [&](const A830CommandRecord &bar, uint32_t ci) -> A830EmitStatus {
                const bool flush = (bar.flags & A830_CMD_FLAG_REQUIRES_CACHE_FLUSH) != 0u;
                const bool inv = (bar.flags & A830_CMD_FLAG_REQUIRES_CACHE_INVALIDATE) != 0u;
                const uint64_t src_s = bar.inline_args[0];
                const uint64_t dst_s = bar.inline_args[1];
                const uint32_t res_hints = static_cast<uint32_t>(bar.inline_args[2] & 0xFFFFFFFFu);
                static const bool sDisableFastSync = []() {
                    const char *e = std::getenv("NM_V2_A830_DISABLE_FAST_SYNC");
                    return e && e[0] != '\0' && e[0] != '0';
                }();
                static const bool sDisableCoalesce = []() {
                    const char *e = std::getenv("NM_V2_A830_DISABLE_BARRIER_COALESCE");
                    return e && e[0] != '\0' && e[0] != '0';
                }();

                /* Stage B.3 (WS barrier coalesce B3 adapted for A830 Gen8):
                 * 1. Pure SYSMEM RB->RB auto-hazard (pass_id == 0, COLOR/DEPTH -> COLOR/DEPTH):
                 *    Coherent in on-chip CCU; emit 0 packets (keep dirty flags for segment end).
                 * 2. Pure SYSMEM RB->TPL1/UCHE auto-hazard (COLOR/DEPTH -> VERTEX/FRAGMENT/COMPUTE):
                 *    Use lightweight hot-CCU a830_pm4_emit_rb_to_tpl1_barrier (0 CCU_INVALIDATE,
                 *    0 redundant GMEM/VPC reloads), and coalesce to 0 packets if already satisfied.
                 */
                if (!sDisableCoalesce && bar.pass_id == 0u && src_s != 0ULL && dst_s != 0ULL) {
                    constexpr uint64_t kRbSrc = static_cast<uint64_t>(A830_CB_STAGE_COLOR_OUTPUT | A830_CB_STAGE_DEPTH_STENCIL);
                    constexpr uint64_t kRbDst = static_cast<uint64_t>(A830_CB_STAGE_COLOR_OUTPUT | A830_CB_STAGE_DEPTH_STENCIL);
                    constexpr uint64_t kGfxDst = static_cast<uint64_t>(
                        A830_CB_STAGE_VERTEX | A830_CB_STAGE_FRAGMENT | A830_CB_STAGE_COLOR_OUTPUT |
                        A830_CB_STAGE_DEPTH_STENCIL | A830_CB_STAGE_COMPUTE);
                    if ((src_s & ~kRbSrc) == 0ULL) {
                        if ((dst_s & ~kRbDst) == 0ULL &&
                            !ctx.ccu_or_a2d_dirty && !ctx.has_gpu_writes && !inv) {
                            return A830_EMIT_OK;
                        }
                        if ((dst_s & ~kGfxDst) == 0ULL) {
                            // Task 3: strict domain separation (Mesa tu_cmd_buffer.cc:5829-5861 SRC_FLUSH/DST_FLUSH).
                            // Color-only RB->TPL1 never cleans depth CCU; depth-only never cleans color CCU.
                            const bool want_c = (src_s & A830_CB_STAGE_COLOR_OUTPUT) != 0ULL;
                            const bool want_d = (src_s & A830_CB_STAGE_DEPTH_STENCIL) != 0ULL;
                            const bool clean_c = want_c && (ctx.ccu_color_dirty || (ctx.ccu_or_a2d_dirty && !ctx.barrier_ccu_cleaned));
                            const bool clean_d = want_d && ctx.ccu_depth_dirty;
                            // UCHE invalidate for TPL1 consumers is only needed when new RB/A2D writes
                            // occurred since the last UCHE_INV (or WFI still pending after a barrier).
                            // Pure back-to-back duplicate RB->TPL1 with clean domain -> 0 packets.
                            const bool domain_pending = clean_c || clean_d;
                            if (!domain_pending && !ctx.cs_uche_dirty && !ctx.cp_mem_write_dirty &&
                                ctx.barrier_wfi_done && ctx.barrier_uche_invalidated) {
                                return A830_EMIT_OK;
                            }
                            ctx.cur_seg_flags |= A830_IB_SEG_HAS_POST_BARRIER;
                            if (ensure_room_or_split(ctx, 24u, 0u) != A830_EMIT_OK) {
                                return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, bar.opcode, "rb2tpl1 budget");
                            }
                            const bool need_uche_c = ctx.cs_uche_dirty || ctx.cp_mem_write_dirty;
                            const bool do_inv_u = need_uche_c ||
                                                  ((domain_pending || !ctx.barrier_wfi_done) && !ctx.barrier_uche_invalidated);
                            const a830_status_t st = a830_pm4_emit_rb_to_tpl1_barrier(
                                &ctx.stream, clean_c, clean_d, need_uche_c, do_inv_u);
                            if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "rb2tpl1");
                            if (clean_c) {
                                ctx.ccu_color_dirty = false;
                                ctx.a2d_uche_sync_needed = false;
                            }
                            if (clean_d) {
                                ctx.ccu_depth_dirty = false;
                                ctx.stream.flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
                            }
                            ctx.ccu_or_a2d_dirty = ctx.ccu_color_dirty || ctx.ccu_depth_dirty;
                            ctx.barrier_ccu_cleaned = !ctx.ccu_or_a2d_dirty;
                            if (need_uche_c) {
                                ctx.cs_uche_dirty = false;
                                ctx.cp_mem_write_dirty = false;
                                ctx.barrier_uche_cleaned = true;
                            }
                            if (do_inv_u) {
                                ctx.barrier_uche_invalidated = true;
                                ctx.barrier_cche_invalidated = true;
                            }
                            ctx.barrier_wfi_done = true;
                            ctx.sysmem_end_flush_deferred = false;
                            return A830_EMIT_OK;
                        }
                    }
                }

                const bool effective_inv = inv || ctx.has_gpu_writes || ctx.ccu_or_a2d_dirty;
                /* Coalesce back-to-back redundant barriers when cache state is already satisfied. */
                if (!sDisableCoalesce &&
                    !ctx.ccu_or_a2d_dirty && !ctx.has_gpu_writes && ctx.barrier_wfi_done &&
                    (!flush || ctx.barrier_uche_cleaned) &&
                    (!effective_inv || (ctx.barrier_uche_invalidated && ctx.barrier_cche_invalidated))) {
                    return A830_EMIT_OK;
                }

                ctx.cur_seg_flags |= A830_IB_SEG_HAS_POST_BARRIER;
                if (ensure_room_or_split(ctx, 32u, 0u) != A830_EMIT_OK) {
                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, bar.opcode, "barrier budget");
                }
                /* Stage B.3 Full A830 FastSync (matches pm4-a740/src/ib_writer.cpp:1127-1186):
                 * On Adreno 830 (UBWC OFF), SP buffer writes (stg) AND SP storage-image writes
                 * (stib) share the coherent 3 MiB L2 UCHE with SP buffer reads (ldg) AND TP
                 * texture reads (sam/isam). SP->SP hazards (including res_hints & 1u storage
                 * image -> texture, & 4u buffers, & 8u heaps, and untyped SP->SP res_hints==0)
                 * require ONLY CP_WAIT_FOR_IDLE strictly followed by CP_CCHE_INVALIDATE (0x3A) —
                 * ZERO CCU flush, ZERO EV_CACHE_CLEAN (DRAM writeback), and ZERO EV_CACHE_INVALIDATE7
                 * (3 MiB UCHE wipe)! Preserves cs_uche_dirty/ccu_or_a2d_dirty for segment end.
                 */
                constexpr uint64_t kSpUcheStages = static_cast<uint64_t>(
                    A830_CB_STAGE_COMPUTE | A830_CB_STAGE_VERTEX | A830_CB_STAGE_FRAGMENT);
                const bool sp_stages =
                    (src_s != 0ULL && ((src_s & ~kSpUcheStages) == 0ULL)) &&
                    (dst_s != 0ULL && ((dst_s & ~kSpUcheStages) == 0ULL));
                const bool is_explicit_untracked = (res_hints & 32u) != 0u;
                const bool ccu_ok_for_sp =
                    !ctx.ccu_or_a2d_dirty || (!is_explicit_untracked && !ctx.cp_mem_write_dirty);
                const bool legacy_pure_buf =
                    (src_s == 0ULL && dst_s == 0ULL) &&
                    !ctx.ccu_or_a2d_dirty && !ctx.cp_mem_write_dirty &&
                    ((res_hints & 4u) != 0u) && ((res_hints & 3u) == 0u) && ((res_hints & 16u) == 0u);
                const bool pure_uche_sp =
                    !sDisableFastSync &&
                    !ctx.cp_mem_write_dirty &&
                    ((res_hints & 16u) == 0u) &&
                    ((res_hints & 2u) == 0u) &&
                    (legacy_pure_buf ||
                     (sp_stages &&
                      ((((res_hints & 1u) == 0u) && ((res_hints & 4u) != 0u)) ||
                       (ccu_ok_for_sp && (((res_hints & (1u | 8u)) != 0u) || (res_hints == 0u))))));
                const bool indirect_clean_only =
                    !sDisableFastSync &&
                    !ctx.ccu_or_a2d_dirty && !ctx.cp_mem_write_dirty &&
                    ((res_hints & 16u) != 0u);
                if (pure_uche_sp) {
                    if (!sDisableCoalesce && !ctx.has_gpu_writes && !ctx.cs_uche_dirty &&
                        ctx.barrier_wfi_done && ctx.barrier_uche_invalidated && ctx.barrier_cche_invalidated) {
                        return A830_EMIT_OK;
                    }
                    /* fix14 §2 A4 -> fix15a 变更1: a pure SP (UAV / buffer) -> SP (UCHE) hazard needs
                     * the UCHE L2 clean + invalidate plus `CP_WAIT_MEM_WRITES`, and - fix15a ruling -
                     * still the whole-GPU `CP_WAIT_FOR_IDLE` by default (fix13 parity). Only
                     * `A830_V2_A830_BARRIER_DROP_WFI=1` omits it again; KEEP always overrides it. */
                    const bool keepWfi = barrier_wfi_kept();
                    const uint32_t ev_clean = a830_gen8_cp_event_write7(A830_EV_CACHE_CLEAN);
                    a830_status_t st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_EVENT_WRITE7, &ev_clean, 1u);
                    if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "sp bar clean");
                    const uint32_t ev_inv = a830_gen8_cp_event_write7(A830_EV_CACHE_INVALIDATE7);
                    st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_EVENT_WRITE7, &ev_inv, 1u);
                    if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "sp bar inv");
                    st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_MEM_WRITES, nullptr, 0u);
                    if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "sp bar wmw");
                    if (keepWfi) {
                        st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_FOR_IDLE, nullptr, 0u);
                        if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "sp bar wfi");
                    }
                    ctx.cs_uche_dirty = false;
                    ctx.has_gpu_writes = false;
                    ctx.barrier_uche_cleaned = true;
                    ctx.barrier_uche_invalidated = true;
                    ctx.barrier_cche_invalidated = true;
                    /* The CP pipeline was not drained, so never claim a full drain to the
                     * coalescer; only the UCHE side is known-clean now. */
                    ctx.barrier_wfi_done = keepWfi;
                    ctx.sysmem_end_flush_deferred = false;
                } else if (indirect_clean_only) {
                    /* CP PFP reads indirect dispatch/draw args outside UCHE: push dirty UCHE lines
                     * to DRAM/SLC without wiping the 3 MiB UCHE L2 (no EV_CACHE_INVALIDATE7!). */
                    a830_status_t st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_FOR_IDLE, nullptr, 0u);
                    if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "ind bar wfi");
                    if (flush || ctx.cs_uche_dirty) {
                        const uint32_t ev_clean = a830_gen8_cp_event_write7(A830_EV_CACHE_CLEAN);
                        st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_EVENT_WRITE7, &ev_clean, 1u);
                        if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "ind bar clean");
                        ctx.cs_uche_dirty = false;
                        ctx.barrier_uche_cleaned = true;
                    }
                    st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_MEM_WRITES, nullptr, 0u);
                    if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "ind bar wmw");
                    st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_FOR_ME, nullptr, 0u);
                    if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "ind bar wfme");
                    ctx.barrier_wfi_done = true;
                } else {
                    /* CRITICAL A830 invariant: NEVER emit EV_CACHE_INVALIDATE7 without preceding
                     * EV_CACHE_CLEAN while UCHE holds dirty writes (would discard uncommitted lines).
                     */
                    const bool need_clean = flush || ctx.cs_uche_dirty || effective_inv;
                    const bool need_ccu = ctx.ccu_or_a2d_dirty || ((res_hints & 1u) != 0u && flush);
                    if (need_ccu) {
                        /* Use lightweight hot-CCU barrier unless explicit invalidate is requested without graphics hints. */
                        const bool need_full_ccu_inv = ((res_hints & 16u) != 0u) || ((src_s | dst_s) & A830_CB_STAGE_HOST) != 0ULL;
                        a830_status_t st;
                        if (need_full_ccu_inv) {
                            st = a830_pm4_emit_gmem_sysmem_barrier(
                                &ctx.stream, false, true, true, need_clean || effective_inv);
                        } else {
                            st = a830_pm4_emit_rb_to_tpl1_barrier(
                                &ctx.stream, true, ctx.ccu_depth_dirty || ((src_s & A830_CB_STAGE_DEPTH_STENCIL) != 0ULL),
                                need_clean || effective_inv, effective_inv);
                        }
                        if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "barrier ccu");
                        ctx.ccu_or_a2d_dirty = false;
                        ctx.a2d_uche_sync_needed = false;
                        ctx.ccu_depth_dirty = false;
                        ctx.stream.flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
                        ctx.cs_uche_dirty = false;
                        if (effective_inv || need_full_ccu_inv) ctx.cp_mem_write_dirty = false;
                        ctx.barrier_ccu_cleaned = true;
                        ctx.ccu_color_dirty = false;
                        ctx.has_gpu_writes = false;
                        ctx.barrier_uche_cleaned = true;
                        ctx.barrier_uche_invalidated = effective_inv || need_full_ccu_inv; ctx.barrier_cche_invalidated = effective_inv || need_full_ccu_inv;
                        ctx.barrier_wfi_done = true;
                        if (effective_inv || need_full_ccu_inv) {
                            ctx.sysmem_end_flush_deferred = false;
                        }
                    } else {
                        a830_status_t st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_FOR_IDLE, nullptr, 0u);
                        if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "bar wfi");
                        if (need_clean) {
                            const uint32_t ev_clean = a830_gen8_cp_event_write7(A830_EV_CACHE_CLEAN);
                            st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_EVENT_WRITE7, &ev_clean, 1u);
                            if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "bar clean");
                        }
                        if (effective_inv) {
                            const uint32_t ev_inv = a830_gen8_cp_event_write7(A830_EV_CACHE_INVALIDATE7);
                            st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_EVENT_WRITE7, &ev_inv, 1u);
                            if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "bar inv");
                            ctx.cp_mem_write_dirty = false;
                        }
                        st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_MEM_WRITES, nullptr, 0u);
                        if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "bar wmw");
                        st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_FOR_IDLE, nullptr, 0u);
                        if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, bar.opcode, "bar wfi2");
                        ctx.cs_uche_dirty = false;
                        ctx.has_gpu_writes = false;
                        ctx.barrier_uche_cleaned = ctx.barrier_uche_cleaned || need_clean;
                        ctx.barrier_uche_invalidated = ctx.barrier_uche_invalidated || effective_inv; ctx.barrier_cche_invalidated = ctx.barrier_cche_invalidated || effective_inv;
                        ctx.barrier_wfi_done = true;
                        if (need_clean && effective_inv) {
                            ctx.sysmem_end_flush_deferred = false;
                        }
                    }
                }
                return A830_EMIT_OK;
            
        return A830_EMIT_OK;
    };

    for (uint32_t ci = src.begin_ci(); ci < src.end_ci(); ++ci) {
        const uint32_t opcode = src.opcode(ci);
        src.add_refs(ctx, ci);

        switch (opcode) {
            case A830_CMD_NOP: {
                if (!ensure_stream_scratch_capacity(ctx, 8u)) {
                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "nop cap");
                }
                const uint32_t z = 0u;
                a830_status_t st = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_NOP, &z, 1u);
                if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, opcode, "nop");
                break;
            }
            case A830_CMD_SET_COMPUTE_BINDLESS: {
                if constexpr (!CmdSource::kTyped) {
                    const A830CommandRecord &cmd = src.commands[ci];
                    const uint32_t slot = static_cast<uint32_t>(cmd.inline_args[0]);
                    const uint64_t va = cmd.inline_args[1];
                    if (slot >= 8u || (va != 0ULL && (va & 0x3FULL) != 0ULL)) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs bindless arg");
                    }
                    ctx.bl_cs_va[slot] = va;
                    ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_COMPUTE;
                    if (ensure_room_or_split_cs(64u, 1u, ci) != A830_EMIT_OK) {
                        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "cs bl budget");
                    }
                    if (cur_cs.valid) {
                        const A830EmitStatus fst = flush_cs_pipeline_and_pending();
                        if (fst != A830_EMIT_OK) return fail_at(fst, __FILE__, __LINE__, ci, cmd.opcode, "cs bl flush");
                        const a830_status_t st = emit_bindless_slot_a830(&ctx.stream, true, slot, va);
                        if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, cmd.opcode, "cs bindless");
                    } else {
                        if (cur_cs.pending_bl_count >= A830ComputeState::kMaxPendingBl) {
                            return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "cs pending bl cap");
                        }
                        cur_cs.pending_bl[cur_cs.pending_bl_count++] = A830ComputeState::PendingBl{slot, va};
                    }
                }
                break;
            }
            case A830_CMD_BIND_COMPUTE_PIPELINE: {
                if constexpr (!CmdSource::kTyped) {
                    const A830CommandRecord &cmd = src.commands[ci];
                    const A830ResourceDescriptor *resources = src.resources;
                    const uint8_t *payload_base = src.payload_base;
                    if (resources != nullptr && cmd.resource_count < 1u) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs missing res");
                    }
                    if (resources == nullptr && cmd.payload_bytes < sizeof(A830ComputeReflection)) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs missing refl");
                    }
                    const uint64_t shader_va = cmd.inline_args[0];
                    if (shader_va == 0ULL || (shader_va & 0x1FULL) != 0ULL) {
                        return fail_at(A830_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs align");
                    }
                    const uint32_t constlen_vec4 = static_cast<uint32_t>(cmd.inline_args[1]);
                    const uint32_t full_regs = static_cast<uint32_t>(cmd.inline_args[2]);
                    const uint32_t half_regs = static_cast<uint32_t>(cmd.inline_args[3]);
                    const uint32_t bstack = static_cast<uint32_t>(cmd.inline_args[4]);
                    if (constlen_vec4 > 512u || full_regs > 63u || half_regs > 63u || bstack > 63u) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs limits");
                    }

                    A830ComputeState next_cs{};
                    next_cs.cs_iova = shader_va;
                    next_cs.constlen_vec4 = constlen_vec4;
                    next_cs.full_regs = full_regs;
                    next_cs.half_regs = half_regs;
                    next_cs.branchstack = bstack;
                    const uint64_t rbytes = (resources != nullptr) ? resources[cmd.resource_start].gpu_addr.size_bytes : 0ULL;
                    next_cs.instrlen = rbytes ? static_cast<uint32_t>(std::max<uint64_t>((rbytes + 127ULL) / 128ULL, 1ULL)) : 1u;
                    next_cs.shared_size_bytes = 0u;
                    next_cs.shared_size_blocks = 1u;
                    next_cs.bindless_mask = 0xFu;
                    next_cs.early_preamble = false;
                    next_cs.wg_rast_z_first = false;
                    next_cs.workitem_rast_tiled = false;
                    next_cs.pvtmem_per_wave = false;
                    next_cs.round_robin_mode = false;
                    next_cs.local_id_regid = 0xFCu;
                    next_cs.linear_local_id_regid = 0xFCu;
                    next_cs.wgid_constid = 0xFCu;
                    next_cs.wgsize_constid = 0xFCu;
                    next_cs.wgoffset_constid = 0xFCu;
                    next_cs.wg_tile_width = 4u;
                    next_cs.wg_tile_height = 4u;
                    next_cs.ntex = 0u;
                    next_cs.nsamp = 0u;
                    next_cs.nuav = 0u;
                    next_cs.pvtmem_va = 0ULL;
                    next_cs.pvtmem_size_per_item = 0u;
                    next_cs.pvtmem_hw_stack_size = 0u;
                    next_cs.pvtmem_total_size = 0u;
                    next_cs.pvtmem_stack_offset = 0u;

                    if (cmd.payload_bytes > 0u) {
                        if (cmd.payload_bytes < sizeof(A830ComputeReflection)) {
                            return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "short cs refl");
                        }
                        A830ComputeReflection refl{};
                        std::memcpy(&refl, payload_base + cmd.payload_offset, sizeof(refl));
                        if (refl.instrlen > 0u) next_cs.instrlen = refl.instrlen;
                        if (refl.shared_size_bytes > 32768u) {
                            return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs shared > 32KiB");
                        }
                        next_cs.shared_size_bytes = refl.shared_size_bytes;
                        next_cs.shared_size_blocks = (refl.shared_size_bytes > 2048u)
                            ? ((refl.shared_size_bytes - 1u) / 1024u) : 1u;
                        next_cs.early_preamble = (refl.flags & kA830CsReflectEarlyPreamble) != 0u;
                        next_cs.bindless_mask =
                            ((refl.flags & kA830CsReflectBindlessTex)  ? (1u << 0) : 0u) |
                            ((refl.flags & kA830CsReflectBindlessSamp) ? (1u << 1) : 0u) |
                            ((refl.flags & kA830CsReflectBindlessUav)  ? (1u << 2) : 0u) |
                            ((refl.flags & kA830CsReflectBindlessUbo)  ? (1u << 3) : 0u);
                        next_cs.wg_rast_z_first = (refl.flags & kA830CsReflectWgZFirst) != 0u;
                        next_cs.workitem_rast_tiled = (refl.flags & kA830CsReflectWiTiled) != 0u;
                        next_cs.pvtmem_per_wave = (refl.flags & kA830CsReflectPvtPerWave) != 0u;
                        next_cs.round_robin_mode = (refl.flags & kA830CsReflectRoundRobin) != 0u;
                        next_cs.local_id_regid = refl.local_id_regid;
                        next_cs.linear_local_id_regid = refl.linear_local_id_regid;
                        if (!is_valid_wie_shared_gpr(refl.wgid_constid) ||
                            !is_valid_wie_shared_gpr(refl.wgsize_constid) ||
                            !is_valid_wie_shared_gpr(refl.wgoffset_constid)) {
                            return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs invalid wie gpr");
                        }
                        next_cs.wgid_constid = refl.wgid_constid;
                        next_cs.wgsize_constid = refl.wgsize_constid;
                        next_cs.wgoffset_constid = refl.wgoffset_constid;
                        if (refl.wg_tile_width > 0u) next_cs.wg_tile_width = refl.wg_tile_width;
                        if (refl.wg_tile_height > 0u) next_cs.wg_tile_height = refl.wg_tile_height;
                        next_cs.ntex = refl.ntex_nsamp_nuav & 0xFFu;
                        next_cs.nsamp = (refl.ntex_nsamp_nuav >> 8u) & 0xFFu;
                        next_cs.nuav = (refl.ntex_nsamp_nuav >> 16u) & 0xFFu;
                        if (next_cs.nsamp > 31u || next_cs.nuav > 127u) {
                            return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs tex/samp/uav limits");
                        }
                        if (refl.pvtmem_size_per_item != 0u || refl.pvtmem_total_size != 0u || refl.pvtmem_va != 0ULL) {
                            if (refl.pvtmem_va == 0ULL || refl.pvtmem_size_per_item == 0u ||
                                refl.pvtmem_total_size == 0u ||
                                (refl.pvtmem_size_per_item & 0x1FFu) != 0u ||
                                (refl.pvtmem_total_size & 0xFFFu) != 0u ||
                                (refl.pvtmem_stack_offset & 0x7FFu) != 0u ||
                                (refl.pvtmem_size_per_item >> 9u) > 0xFFu ||
                                (refl.pvtmem_total_size >> 12u) > 0x3FFFFu ||
                                (refl.pvtmem_stack_offset >> 11u) > 0x7FFFFu) {
                                return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "cs pvtmem limits");
                            }
                        }
                        next_cs.pvtmem_va = refl.pvtmem_va;
                        next_cs.pvtmem_size_per_item = refl.pvtmem_size_per_item;
                        next_cs.pvtmem_hw_stack_size = refl.pvtmem_hw_stack_size;
                        next_cs.pvtmem_total_size = refl.pvtmem_total_size;
                        next_cs.pvtmem_stack_offset = refl.pvtmem_stack_offset;
                        if (next_cs.pvtmem_va != 0ULL && next_cs.pvtmem_size_per_item != 0u &&
                            next_cs.pvtmem_per_wave) {
                            const uint64_t pf = a830_pvtmem_next_pow2(
                                a830_pvtmem_align(next_cs.pvtmem_size_per_item, 512ULL));
                            const uint64_t req_sp = a830_pvtmem_align(pf * 8192ULL, 4096ULL);
                            if (req_sp <= 0x3FFFF000ULL &&
                                static_cast<uint32_t>(req_sp) > next_cs.pvtmem_total_size) {
                                const A830ResourceDescriptor *prd = src.find_res(next_cs.pvtmem_va);
                                if (!prd || prd->gpu_addr.size_bytes >= req_sp * 6ULL) {
                                    next_cs.pvtmem_total_size = static_cast<uint32_t>(req_sp);
                                    if (next_cs.pvtmem_stack_offset < static_cast<uint32_t>(req_sp)) {
                                        next_cs.pvtmem_stack_offset = static_cast<uint32_t>(req_sp);
                                    }
                                }
                            }
                        }
                    }

                    const bool same_live_pso =
                        cur_cs.valid && !cur_cs.pipeline_dirty && ctx.in_compute_mode &&
                        compute_state_hw_equal(cur_cs, next_cs);
                    if (same_live_pso) {
                        next_cs.wie_wge_emitted = cur_cs.wie_wge_emitted;
                        next_cs.last_eff_tiled = cur_cs.last_eff_tiled;
                        next_cs.last_eff_z_first = cur_cs.last_eff_z_first;
                        next_cs.last_tile_h = cur_cs.last_tile_h;
                    }
                    std::memcpy(next_cs.pending_bl, cur_cs.pending_bl, sizeof(next_cs.pending_bl));
                    next_cs.pending_bl_count = cur_cs.pending_bl_count;
                    std::memcpy(next_cs.pending_ubos, cur_cs.pending_ubos, sizeof(next_cs.pending_ubos));
                    next_cs.pending_ubos_count = cur_cs.pending_ubos_count;
                    std::memcpy(next_cs.pending_consts, cur_cs.pending_consts, sizeof(next_cs.pending_consts));
                    next_cs.pending_consts_count = cur_cs.pending_consts_count;
                    cur_cs = next_cs;
                    cur_cs.valid = true;
                    cur_cs.pipeline_dirty = !same_live_pso;
                    ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_COMPUTE;
                    if (ensure_room_or_split_cs(same_live_pso ? 128u : 256u, 1u, ci) != A830_EMIT_OK) {
                        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "cs pipe budget");
                    }
                    const A830EmitStatus fst = flush_cs_pipeline_and_pending();
                    if (fst != A830_EMIT_OK) {
                        return fail_at(fst, __FILE__, __LINE__, ci, cmd.opcode, "cs emit pipe");
                    }
                }
                break;
            }
            case A830_CMD_DISPATCH_COMPUTE: {
                if constexpr (!CmdSource::kTyped) {
                    const A830CommandRecord &cmd = src.commands[ci];
                    const uint8_t *payload_base = src.payload_base;
                    if (ctx.sysmem_end_flush_deferred) {
                        const A830EmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                        if (dfst != A830_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, cmd.opcode, "defer sysmem flush");
                    }
                    if (!cur_cs.valid) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "dispatch no cs");
                    }
                    const uint32_t gx = static_cast<uint32_t>(cmd.inline_args[0] & 0xFFFFFFFFu);
                    const uint32_t gy = static_cast<uint32_t>(cmd.inline_args[0] >> 32u);
                    const uint32_t gz = static_cast<uint32_t>(cmd.inline_args[1] & 0xFFFFFFFFu);
                    const uint32_t raw_llx = static_cast<uint32_t>((cmd.inline_args[1] >> 32u) & 0xFFFFu);
                    const uint32_t raw_lly = static_cast<uint32_t>((cmd.inline_args[1] >> 48u) & 0xFFFFu);
                    const uint32_t lx = static_cast<uint32_t>(cmd.inline_args[2] & 0xFFFFFFFFu);
                    const uint32_t ly = static_cast<uint32_t>(cmd.inline_args[2] >> 32u);
                    const uint32_t lz = static_cast<uint32_t>(cmd.inline_args[3] & 0xFFFFFFFFu);
                    const uint32_t raw_llz = static_cast<uint32_t>((cmd.inline_args[3] >> 32u) & 0xFFFFu);
                    if ((cmd.inline_args[3] >> 48u) != 0ULL) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "dispatch llz hi");
                    }
                    const uint64_t bl_va = cmd.inline_args[4];
                    if (gx == 0u || gy == 0u || gz == 0u || lx == 0u || ly == 0u || lz == 0u ||
                        lx > 1024u || ly > 1024u || lz > 64u ||
                        static_cast<uint64_t>(lx) * static_cast<uint64_t>(ly) * static_cast<uint64_t>(lz) > 1024ULL) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "dispatch dims");
                    }
                    const uint32_t llx = raw_llx ? raw_llx : lx;
                    const uint32_t lly = raw_lly ? raw_lly : ly;
                    const uint32_t llz = raw_llz ? raw_llz : lz;
                    if (llx > lx || lly > ly || llz > lz) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "dispatch ll > l");
                    }
                    const uint64_t gsx64 = static_cast<uint64_t>(gx - 1u) * static_cast<uint64_t>(lx) + static_cast<uint64_t>(llx);
                    const uint64_t gsy64 = static_cast<uint64_t>(gy - 1u) * static_cast<uint64_t>(ly) + static_cast<uint64_t>(lly);
                    const uint64_t gsz64 = static_cast<uint64_t>(gz - 1u) * static_cast<uint64_t>(lz) + static_cast<uint64_t>(llz);
                    if (gsx64 > UINT32_MAX || gsy64 > UINT32_MAX || gsz64 > UINT32_MAX) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "dispatch gsz overflow");
                    }
                    if (bl_va != 0ULL && (bl_va & 0x3FULL) != 0ULL) {
                        return fail_at(A830_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "dispatch bl align");
                    }
                    if (bl_va != 0ULL) ctx.bl_cs_va[0] = bl_va;
                    ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_COMPUTE;

                    const uint32_t push_dwords = ((cmd.payload_bytes + 15u) / 16u) * 4u;
                    const uint32_t need_dw = 128u + (push_dwords ? (8u + push_dwords) : 0u);
                    if (ensure_room_or_split_cs(need_dw + 16u, 1u, ci) != A830_EMIT_OK) {
                        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "cs budget");
                    }
                    if (ctx.ccu_or_a2d_dirty || ctx.ccu_depth_dirty || ctx.cp_mem_write_dirty) {
                        const a830_status_t bst = a830_pm4_emit_rb_to_tpl1_barrier(
                            &ctx.stream, ctx.ccu_or_a2d_dirty, ctx.ccu_depth_dirty,
                            ctx.cp_mem_write_dirty || ctx.ccu_or_a2d_dirty, true);
                        if (bst != A830_OK) {
                            return fail_at(map_a830_status(bst), __FILE__, __LINE__, ci, cmd.opcode, "cs pre-a2d barrier");
                        }
                        ctx.cur_seg_flags |= A830_IB_SEG_HAS_POST_BARRIER;
                        ctx.ccu_or_a2d_dirty = false;
                        ctx.ccu_color_dirty = false;
                        ctx.ccu_depth_dirty = false;
                        ctx.stream.flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
                        ctx.cp_mem_write_dirty = false;
                    }
                    const A830EmitStatus fst = flush_cs_pipeline_and_pending();
                    if (fst != A830_EMIT_OK) {
                        return fail_at(fst, __FILE__, __LINE__, ci, cmd.opcode, "cs flush before disp");
                    }
                    const uint8_t *push_ptr = (cmd.payload_bytes > 0u) ? (payload_base + cmd.payload_offset) : nullptr;
                    const a830_status_t dst = emit_compute_dispatch_body_a830(
                        &ctx.stream, cur_cs, false, !ctx.in_compute_mode,
                        gx, gy, gz, lx, ly, lz, llx, lly, llz,
                        0ULL, bl_va, push_ptr, cmd.payload_bytes);
                    if (dst != A830_OK) {
                        return fail_at(map_a830_status(dst), __FILE__, __LINE__, ci, cmd.opcode, "emit_cs");
                    }
                    ctx.in_compute_mode = true;
                    ctx.cs_uche_dirty = true;
                    ctx.has_gpu_writes = true;
                    reset_barrier_satisfied(ctx);
                }
                break;
            }
            case A830_CMD_DISPATCH_COMPUTE_INDIRECT: {
                if constexpr (!CmdSource::kTyped) {
                    const A830CommandRecord &cmd = src.commands[ci];
                    const uint8_t *payload_base = src.payload_base;
                    if (ctx.sysmem_end_flush_deferred) {
                        const A830EmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                        if (dfst != A830_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, cmd.opcode, "defer sysmem flush");
                    }
                    if (!cur_cs.valid) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "ind no cs");
                    }
                    const uint64_t indirect_va = cmd.inline_args[0];
                    const uint32_t lx = static_cast<uint32_t>(cmd.inline_args[1] & 0xFFFFFFFFu);
                    const uint32_t ly = static_cast<uint32_t>(cmd.inline_args[1] >> 32u);
                    const uint32_t lz = static_cast<uint32_t>(cmd.inline_args[2] & 0xFFFFFFFFu);
                    const uint64_t bl_va = cmd.inline_args[3];
                    if (indirect_va == 0ULL || (indirect_va & 3ULL) != 0ULL) {
                        return fail_at(A830_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "ind va align");
                    }
                    if (lx == 0u || ly == 0u || lz == 0u || lx > 1024u || ly > 1024u || lz > 64u ||
                        static_cast<uint64_t>(lx) * static_cast<uint64_t>(ly) * static_cast<uint64_t>(lz) > 1024ULL) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "ind dims");
                    }
                    if (bl_va != 0ULL && (bl_va & 0x3FULL) != 0ULL) {
                        return fail_at(A830_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, cmd.opcode, "ind bl align");
                    }
                    if (bl_va != 0ULL) ctx.bl_cs_va[0] = bl_va;
                    ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_COMPUTE;

                    const uint32_t push_dwords = ((cmd.payload_bytes + 15u) / 16u) * 4u;
                    const uint32_t need_dw = 144u + (push_dwords ? (8u + push_dwords) : 0u);
                    if (ensure_room_or_split_cs(need_dw, 1u, ci) != A830_EMIT_OK) {
                        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "ind budget");
                    }
                    if (ctx.cs_uche_dirty || ctx.ccu_or_a2d_dirty || ctx.ccu_depth_dirty || ctx.cp_mem_write_dirty) {
                        const a830_status_t bst = a830_pm4_emit_rb_to_tpl1_barrier(
                            &ctx.stream, ctx.ccu_or_a2d_dirty, ctx.ccu_depth_dirty, true, true);
                        if (bst != A830_OK) {
                            return fail_at(map_a830_status(bst), __FILE__, __LINE__, ci, cmd.opcode, "ind pre-barrier");
                        }
                        (void)a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_FOR_ME, nullptr, 0u);
                        ctx.cur_seg_flags |= A830_IB_SEG_HAS_POST_BARRIER;
                        ctx.ccu_or_a2d_dirty = false;
                        ctx.ccu_color_dirty = false;
                        ctx.ccu_depth_dirty = false;
                        ctx.stream.flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
                        ctx.cp_mem_write_dirty = false;
                    }
                    const A830EmitStatus fst = flush_cs_pipeline_and_pending();
                    if (fst != A830_EMIT_OK) {
                        return fail_at(fst, __FILE__, __LINE__, ci, cmd.opcode, "ind flush");
                    }
                    const uint8_t *push_ptr = (cmd.payload_bytes > 0u) ? (payload_base + cmd.payload_offset) : nullptr;
                    const a830_status_t dst = emit_compute_dispatch_body_a830(
                        &ctx.stream, cur_cs, true, !ctx.in_compute_mode,
                        1u, 1u, 1u, lx, ly, lz, lx, ly, lz,
                        indirect_va, bl_va, push_ptr, cmd.payload_bytes);
                    if (dst != A830_OK) return fail_at(map_a830_status(dst), __FILE__, __LINE__, ci, cmd.opcode, "emit_cs_ind");
                    ctx.in_compute_mode = true;
                    ctx.cs_uche_dirty = true;
                    ctx.has_gpu_writes = true;
                    reset_barrier_satisfied(ctx);
                }
                break;
            }
            case A830_CMD_BEGIN_PASS: {
                A830RenderPassBeginPayload rp_pl{};
                if (!src.load_rp_begin(ci, rp_pl)) {
                    return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "short rp");
                }
                const uint64_t begin_flags = src.begin_pass_flags(ci);
                if ((begin_flags & A830_BEGIN_PASS_FLAG_PREPASS_RB_TO_TPL1) != 0ULL) {
                    A830CommandRecord preBar{};
                    preBar.opcode         = A830_CMD_BARRIER;
                    preBar.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT |
                                            A830_CMD_FLAG_REQUIRES_CACHE_FLUSH |
                                            A830_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
                    preBar.pass_id        = 0u;
                    preBar.inline_args[0] = static_cast<uint64_t>(A830_CB_STAGE_COLOR_OUTPUT) |
                        ((begin_flags & A830_BEGIN_PASS_FLAG_PREPASS_RB_TO_TPL1_DEPTH) != 0ULL
                            ? static_cast<uint64_t>(A830_CB_STAGE_DEPTH_STENCIL) : 0ULL);
                    preBar.inline_args[1] = static_cast<uint64_t>(A830_CB_STAGE_FRAGMENT | A830_CB_STAGE_VERTEX | A830_CB_STAGE_COMPUTE);
                    preBar.inline_args[2] = 1u;
                    const A830EmitStatus pb_st = emitMainBarrier(preBar, ci);
                    if (pb_st != A830_EMIT_OK) return pb_st;
                }
                if (rp_pl.color_count > 8u) {
                    return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "mrt > 8");
                }
                A830EmitStatus end_err = A830_EMIT_OK;
                uint32_t end_err_ci = ci;
                const char *end_err_msg = nullptr;
                const uint32_t end_ci = src.find_pass_end(ci, end_err, end_err_ci, end_err_msg);
                if constexpr (!CmdSource::kTyped) {
                    if (end_err != A830_EMIT_OK) {
                        return fail_at(end_err, __FILE__, __LINE__, end_err_ci, src.opcode(end_err_ci), end_err_msg);
                    }
                } else {
                    (void)end_err; (void)end_err_ci; (void)end_err_msg;
                }

                A830GmemTilePlan plan_check{};
                const A830EmitStatus plan_chk_st = a830_plan_gmem_tiles(&rp_pl, &plan_check);
                if (plan_chk_st == A830_EMIT_ERR_UNSUPPORTED_FEATURE) {
                    return fail_at(plan_chk_st, __FILE__, __LINE__, ci, opcode, "pass format/ubwc unsupported");
                }

                a830_render_pass_desc_t rp{};
                std::memset(&rp, 0, sizeof(rp));
                /* MAPS-B5: dynamic clip/indirect state is per-pass (pm4-a740 pstate reset). */
                ctx.dyn_neg1_to_1_valid = false;
                ctx.dyn_neg1_to_1 = 0u;
                ctx.dyn_clip_valid = false;
                ctx.dyn_cull_valid = false;
                ctx.dyn_vp_xform_disable = 0u;
                ctx.dyn_znear_clip_disable = 0u;
                ctx.dyn_zfar_clip_disable = 0u;
                ctx.indirect_wfm_done = false;
                rp.render_width = rp_pl.render_width;
                rp.render_height = rp_pl.render_height;
                rp.sample_count = rp_pl.sample_count ? rp_pl.sample_count : 1u;
                rp.use_gmem = (rp_pl.render_mode == A830_RENDER_MODE_GMEM) ? 1u : 0u;
                rp.color_count = std::min<uint32_t>(rp_pl.color_count, A830_MAX_COLOR_RTS);

                a830_bo_t cbo[A830_MAX_COLOR_RTS]{};
                a830_bo_t rbo[A830_MAX_COLOR_RTS]{};
                a830_bo_t dbo{};
                a830_bo_t sbo{};
                for (uint32_t i = 0u; i < rp.color_count; ++i) {
                    if constexpr (!CmdSource::kTyped) {
                        populate_surface_from_att(rp_pl.colors[i], rp.sample_count, src.resources, src.resource_count(), &cbo[i], &rp.color[i].surface);
                    } else {
                        populate_surface_from_att(rp_pl.colors[i], rp.sample_count, nullptr, 0u, &cbo[i], &rp.color[i].surface);
                    }
                    if (rp_pl.colors[i].layout == A830_LAYOUT_UBWC_4 &&
                        rp.color[i].surface.bo != nullptr && rp.color[i].surface.ubwc == 0u) {
                        return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "invalid color UBWC");
                    }
                    if ((rp_pl.colors[i].flags & A830_ATT_FLAG_MEMORYLESS) != 0u ||
                        (rp.color[i].surface.bo == nullptr && rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE)) {
                        rp.color_surface_flags[i] |= A830_SURFACE_FLAG_MEMORYLESS;
                    }
                    rp.color[i].load_action = static_cast<a830_load_action_t>(rp_pl.colors[i].load_action);
                    rp.color[i].store_action = static_cast<a830_store_action_t>(rp_pl.colors[i].store_action);
                    for (uint32_t k = 0u; k < 4u; ++k) {
                        std::memcpy(&rp.color[i].clear_color[k], &rp_pl.colors[i].clear_value[k], 4u);
                    }
                }
                size_t resolve_off = sizeof(A830RenderPassBeginPayload);
                uint32_t resolve_idx = 0u;
                for (uint32_t i = 0u; i < rp.color_count; ++i) {
                    if (rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE &&
                        (rp_pl.colors[i].flags & A830_ATT_FLAG_HAS_RESOLVE_TARGET) != 0u) {
                        A830RenderPassAttachmentDesc rdesc{};
                        if (!src.load_rp_resolve(ci, resolve_idx++, resolve_off, rdesc)) {
                            return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "short rp resolve");
                        }
                        if (rdesc.pixel_format != A830_CB_FMT_NONE && rdesc.va != 0ULL) {
                            if constexpr (!CmdSource::kTyped) {
                                populate_surface_from_att(rdesc, 1u, src.resources, src.resource_count(), &rbo[i], &rp.color_resolve[i]);
                            } else {
                                populate_surface_from_att(rdesc, 1u, nullptr, 0u, &rbo[i], &rp.color_resolve[i]);
                            }
                            if (rdesc.layout == A830_LAYOUT_UBWC_4 && rp.color_resolve[i].ubwc == 0u) {
                                return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "invalid resolve UBWC");
                            }
                            rp.rp_flags |= A830_RP_FLAG_HAS_RESOLVE;
                        }
                    }
                }
                A830RenderPassAttachmentDesc sep_stencil_desc{};
                bool has_sep_stencil_desc = false;
                if ((rp_pl.depth_stencil.flags & A830_ATT_FLAG_HAS_SEPARATE_STENCIL) != 0u) {
                    if (!src.load_rp_sep_stencil(ci, resolve_off, sep_stencil_desc)) {
                        if constexpr (!CmdSource::kTyped) {
                            return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "short rp sep stencil");
                        }
                    } else if (sep_stencil_desc.pixel_format != A830_CB_FMT_NONE &&
                               (sep_stencil_desc.va != 0ULL || (sep_stencil_desc.flags & A830_ATT_FLAG_MEMORYLESS) != 0u)) {
                        has_sep_stencil_desc = true;
                    }
                }
                if (rp_pl.has_depth_stencil && rp_pl.depth_stencil.pixel_format != A830_CB_FMT_NONE) {
                    if (rp_pl.depth_stencil.layout == A830_LAYOUT_UBWC_4) {
                        return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "ds UBWC unsupported");
                    }
                    if constexpr (!CmdSource::kTyped) {
                        populate_surface_from_att(rp_pl.depth_stencil, rp.sample_count, src.resources, src.resource_count(), &dbo, &rp.depth_surface);
                    } else {
                        populate_surface_from_att(rp_pl.depth_stencil, rp.sample_count, nullptr, 0u, &dbo, &rp.depth_surface);
                    }
                    rp.depth_load_action = static_cast<a830_load_action_t>(rp_pl.depth_stencil.load_action);
                    rp.depth_store_action = static_cast<a830_store_action_t>(rp_pl.depth_stencil.store_action);
                    uint32_t dc = rp_pl.depth_stencil.clear_value[0];
                    float df = 1.0f;
                    std::memcpy(&df, &dc, 4u);
                    rp.clear_depth = static_cast<double>(df);
                    if ((rp_pl.depth_stencil.flags & A830_ATT_FLAG_HAS_LRZ) != 0u &&
                        rp_pl.depth_stencil.pixel_format != A830_CB_FMT_STENCIL8) {
                        const uint64_t lva =
                            static_cast<uint64_t>(rp_pl.depth_stencil.clear_value[2]) |
                            (static_cast<uint64_t>(rp_pl.depth_stencil.clear_value[3]) << 32);
                        if (lva != 0ULL && (lva & 0xFFULL) == 0ULL) {
                            rp.lrz_va = lva;
                        }
                    }
                    if (rp_pl.depth_stencil.pixel_format == A830_CB_FMT_STENCIL8) {
                        sbo = dbo;
                        rp.stencil_surface = rp.depth_surface;
                        /* Memoryless standalone Stencil8 (va == 0) carries no BO: keep the
                         * nullptr so the encoder treats it as a GMEM plane, not a bogus BO ref. */
                        rp.stencil_surface.bo = (rp.depth_surface.bo != nullptr) ? &sbo : nullptr;
                        rp.depth_surface = {};
                        if ((rp_pl.depth_stencil.flags & A830_ATT_FLAG_HAS_STENCIL_ACTIONS) != 0u) {
                            rp.stencil_load_action = static_cast<a830_load_action_t>(
                                (rp_pl.depth_stencil.flags >> A830_ATT_FLAG_STENCIL_LOAD_SHIFT) & A830_ATT_FLAG_STENCIL_LOAD_MASK);
                            rp.stencil_store_action = static_cast<a830_store_action_t>(
                                (rp_pl.depth_stencil.flags >> A830_ATT_FLAG_STENCIL_STORE_SHIFT) & A830_ATT_FLAG_STENCIL_STORE_MASK);
                        } else {
                            rp.stencil_load_action = rp.depth_load_action;
                            rp.stencil_store_action = rp.depth_store_action;
                        }
                        rp.clear_stencil = rp_pl.stencil_clear_value;
                    } else if (has_sep_stencil_desc) {
                        if (sep_stencil_desc.layout == A830_LAYOUT_UBWC_4) {
                            return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "sep stencil UBWC unsupported");
                        }
                        if constexpr (!CmdSource::kTyped) {
                            populate_surface_from_att(sep_stencil_desc, rp.sample_count, src.resources, src.resource_count(),
                                                      &sbo, &rp.stencil_surface);
                        } else {
                            populate_surface_from_att(sep_stencil_desc, rp.sample_count, nullptr, 0u,
                                                      &sbo, &rp.stencil_surface);
                        }
                        rp.stencil_load_action = static_cast<a830_load_action_t>(sep_stencil_desc.load_action);
                        rp.stencil_store_action = static_cast<a830_store_action_t>(sep_stencil_desc.store_action);
                        rp.clear_stencil = rp_pl.stencil_clear_value;
                    }
                }

                /* MAPS-B1: memoryless DS planes carry no BO (or carry A830_ATT_FLAG_MEMORYLESS) — flag them
                 * so per-draw depth/stencil state keeps tests enabled (emitter.cpp:1777-1790). */
                if ((rp.depth_surface.bo == nullptr || (rp_pl.depth_stencil.flags & A830_ATT_FLAG_MEMORYLESS) != 0u) &&
                    rp.depth_surface.format != A830_FMT_INVALID) {
                    rp.depth_surface_flags |= A830_SURFACE_FLAG_MEMORYLESS;
                }
                if ((rp.stencil_surface.bo == nullptr ||
                     (has_sep_stencil_desc
                          ? ((sep_stencil_desc.flags & A830_ATT_FLAG_MEMORYLESS) != 0u)
                          : ((rp_pl.depth_stencil.flags & A830_ATT_FLAG_MEMORYLESS) != 0u))) &&
                    rp.stencil_surface.format != A830_FMT_INVALID) {
                    rp.stencil_surface_flags |= A830_SURFACE_FLAG_MEMORYLESS;
                }

                bool pass_uses_fb_fetch = false;
                bool pass_uses_blend = false;
                bool pass_has_subpass_scissor = false;
                uint32_t pass_fb_fetch_mask = 0u;
                uint32_t cur_pso_write_mask = 0u;
                uint32_t pass_drawn_color_mask = 0u;
                uint32_t pass_draws = 0u;
                uint64_t pass_cmd_words_upper = 0ULL;
                for (uint32_t scan = ci + 1u; scan < end_ci; ++scan) {
                    const uint32_t sop = src.opcode(scan);
                    if (sop == A830_CMD_SET_VIEWPORT_SCISSOR) {
                        pass_has_subpass_scissor = true;
                        pass_cmd_words_upper += 48ULL;
                    } else if (sop == A830_CMD_BIND_RENDER_PIPELINE) {
                        pass_cmd_words_upper += 192ULL;
                        cur_pso_write_mask = 0u;
                        src.scan_pso(scan, pass_uses_fb_fetch, pass_fb_fetch_mask,
                                     pass_uses_blend, cur_pso_write_mask);
                    } else if (sop == A830_CMD_DRAW_PRIMITIVES ||
                               sop == A830_CMD_DRAW_INDEXED_PRIMITIVES ||
                               sop == A830_CMD_DRAW_PRIMITIVES_INDIRECT ||
                               sop == A830_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT) {
                        const uint32_t cmd_draws = src.scan_draw_count(scan, sop);
                        pass_draws += cmd_draws;
                        pass_drawn_color_mask |= cur_pso_write_mask;
                        pass_cmd_words_upper += static_cast<uint64_t>(cmd_draws) * 384ULL;
                    } else {
                        pass_cmd_words_upper += src.scan_cmd_words_upper(scan);
                    }
                }
                if (pass_uses_fb_fetch) {
                    rp.rp_flags |= A830_RP_FLAG_USES_FB_FETCH;
                }
                /* G-P1-2: 6-condition sparse-slot pruning of unused MTLStorageModeMemoryless color MRTs
                 * (after pass dimensions & sample_count are locked in rp.render_width/height/sample_count):
                 * 1) A830_ATT_FLAG_MEMORYLESS (or color_surface_flags & A830_SURFACE_FLAG_MEMORYLESS);
                 * 2) store_action == DONT_CARE && no MSAA resolve target;
                 * 3) (pass_fb_fetch_mask & (1 << i)) == 0;
                 * 4) (pass_drawn_color_mask & (1 << i)) == 0;
                 * 5) Keep sparse MRT slot indices unchanged (clear slot i in-place without shifting);
                 * 6) Never prune the sole attachment of a pass unless another color or DS attachment remains. */
                {
                    const bool has_live_ds = rp_pl.has_depth_stencil &&
                                             rp_pl.depth_stencil.pixel_format != A830_CB_FMT_NONE;
                    uint32_t active_color_slots = 0u;
                    for (uint32_t i = 0u; i < rp.color_count; ++i) {
                        if (rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE) ++active_color_slots;
                    }
                    for (uint32_t i = 0u; i < rp.color_count; ++i) {
                        const bool is_memless = (rp.color_surface_flags[i] & A830_SURFACE_FLAG_MEMORYLESS) != 0u;
                        const bool has_res = (rp_pl.colors[i].flags & A830_ATT_FLAG_HAS_RESOLVE_TARGET) != 0u ||
                                             rp.color_resolve[i].bo != nullptr;
                        if (is_memless &&
                            rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE &&
                            rp.color[i].store_action == A830_STORE_DONT_CARE &&
                            !has_res &&
                            (pass_fb_fetch_mask & (1u << i)) == 0u &&
                            (pass_drawn_color_mask & (1u << i)) == 0u &&
                            (has_live_ds || active_color_slots > 1u)) {
                            rp_pl.colors[i] = A830RenderPassAttachmentDesc{};
                            rp.color[i] = a830_color_attachment_desc_t{};
                            rp.color_surface_flags[i] = 0u;
                            cbo[i] = a830_bo_t{};
                            --active_color_slots;
                        }
                    }
                }
                const uint64_t tile_replay_budget = pass_cmd_words_upper + 512ULL;
                bool pass_has_memoryless = false;
                for (uint32_t i = 0u; i < rp.color_count; ++i) {
                    if (((rp.color_surface_flags[i] & A830_SURFACE_FLAG_MEMORYLESS) != 0u ||
                         rp.color[i].surface.bo == nullptr) &&
                        rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE) {
                        pass_has_memoryless = true;
                    }
                }
                if (rp_pl.has_depth_stencil && rp_pl.depth_stencil.pixel_format != A830_CB_FMT_NONE &&
                    ((rp.depth_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u ||
                     (rp.stencil_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u ||
                     (rp.depth_surface.bo == nullptr && rp.stencil_surface.bo == nullptr))) {
                    pass_has_memoryless = true;
                }
                const uint32_t max_samples = rp.sample_count ? rp.sample_count : 1u;
                const bool has_msaa_resolve = (rp.rp_flags & A830_RP_FLAG_HAS_RESOLVE) != 0u;
                const bool has_fb_fetch = pass_uses_fb_fetch;
                (void)pass_uses_blend;
                const bool has_depth_stencil = rp_pl.has_depth_stencil &&
                                               rp_pl.depth_stencil.pixel_format != A830_CB_FMT_NONE;
                bool any_clear = false;
                for (uint32_t i = 0u; i < rp.color_count; ++i) {
                    if (rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE &&
                        rp.color[i].load_action == A830_LOAD_CLEAR) {
                        any_clear = true;
                        break;
                    }
                }
                if (!any_clear && has_depth_stencil &&
                    (rp.depth_load_action == A830_LOAD_CLEAR ||
                     rp.stencil_load_action == A830_LOAD_CLEAR)) {
                    any_clear = true;
                }
                if (rp.use_gmem != 0u) {
                    if (!pass_has_memoryless && rp.sample_count <= 1u) {
                        auto is_linear_gmem_16x4_safe = [&](const a830_surface_desc_t &s,
                                                            uint64_t declared_sz,
                                                            bool needs_4row_pad) -> bool {
                            if (!s.bo || s.bo->iova == 0ULL || s.tiled != 0u || s.width == 0u || s.height == 0u) {
                                return true;
                            }
                            a830_format_info_t finfo{};
                            if (a830_map_pixel_format(s.format, &finfo) != A830_OK || finfo.bpp == 0u) {
                                return false;
                            }
                            const uint32_t sc = s.sample_count ? s.sample_count : rp.sample_count;
                            const uint32_t cpp = finfo.bpp * (sc ? sc : 1u);
                            const uint32_t req_stride = needs_4row_pad
                                ? (((s.width + 15u) & ~15u) * cpp)
                                : (s.width * cpp);
                            if ((s.stride_bytes & 63u) != 0u || s.stride_bytes < req_stride) {
                                return false;
                            }
                            /* G-P0-10: 1x color DontCare/Clear attachments use exact pixel-clipped A2D
                             * CP_BLIT store (emit_gmem_store_cp_blit_a830) when unpadded to 16x4. */
                            const uint64_t eff_rows = needs_4row_pad
                                ? ((static_cast<uint64_t>(s.height) + 3ULL) & ~3ULL)
                                : static_cast<uint64_t>(s.height);
                            const uint64_t req_bytes = static_cast<uint64_t>(s.stride_bytes) * eff_rows;
                            if (declared_sz > 0ULL && declared_sz < req_bytes) {
                                return false;
                            }
                            if constexpr (!CmdSource::kTyped) {
                                const uint64_t va = s.bo->iova + s.offset;
                                const uint32_t rcount = src.resource_count();
                                for (uint32_t bi = 0u; bi < rcount; ++bi) {
                                    const uint64_t bva = src.resource_at(bi)->gpu_addr.va;
                                    const uint64_t bsz = src.resource_at(bi)->gpu_addr.size_bytes;
                                    if (bva != 0ULL && bsz > 0ULL && va >= bva && va < bva + bsz) {
                                        if ((va - bva) + req_bytes > bsz) {
                                            return false;
                                        }
                                        break;
                                    }
                                }
                            }
                            return true;
                        };
                        bool gmem_linear_safe = true;
                        for (uint32_t i = 0u; i < rp.color_count && gmem_linear_safe; ++i) {
                            const bool color_needs_4row = (rp.color[i].load_action == A830_LOAD_LOAD);
                            if (!is_linear_gmem_16x4_safe(rp.color[i].surface, rp_pl.colors[i].size_bytes, color_needs_4row)) {
                                gmem_linear_safe = false;
                            }
                        }
                        if (gmem_linear_safe && rp.depth_surface.bo != nullptr) {
                            if (!is_linear_gmem_16x4_safe(rp.depth_surface, rp_pl.depth_stencil.size_bytes, true)) {
                                gmem_linear_safe = false;
                            }
                        }
                        if (gmem_linear_safe && rp.stencil_surface.bo != nullptr) {
                            const uint64_t sep_sz = has_sep_stencil_desc ? sep_stencil_desc.size_bytes
                                                                        : rp_pl.depth_stencil.size_bytes;
                            if (!is_linear_gmem_16x4_safe(rp.stencil_surface, sep_sz, true)) {
                                gmem_linear_safe = false;
                            }
                        }
                        if (!gmem_linear_safe) {
                            rp.use_gmem = 0u;
                            A830_PM4_STAT_INC(gFlexStats.by_16x4);
                        }
                    }
                }
                if (rp_pl.render_mode != A830_RENDER_MODE_GMEM) {
                    A830_PM4_STAT_INC(gFlexStats.by_plan_sysmem);
                    if (has_fb_fetch && !pass_has_memoryless && max_samples <= 1u) {
                        /* Explicit SYSMEM pass with framebuffer fetch uses CCU/UCHE feedback
                         * drain in SYSMEM instead of re-entering GMEM inside plan_gmem_pass. */
                        rp.rp_flags &= ~A830_RP_FLAG_USES_FB_FETCH;
                    }
                }
                if (rp.use_gmem != 0u && !pass_has_memoryless) {
                    if (pass_draws == 0u && !has_msaa_resolve) {
                        rp.use_gmem = 0u;
                        A830_PM4_STAT_INC(gFlexStats.by_zero_draw);
                    } else if (!(max_samples > 1u || has_depth_stencil)) {
                        uint64_t target_bytes = 0ULL;
                        bool any_load = false;
                        bool all_color_linear = true;
                        for (uint32_t i = 0u; i < rp.color_count; ++i) {
                            if (rp_pl.colors[i].pixel_format == A830_CB_FMT_NONE) continue;
                            if (rp.color[i].load_action == A830_LOAD_LOAD) any_load = true;
                            if (rp_pl.colors[i].layout != A830_LAYOUT_LINEAR) all_color_linear = false;
                            a830_format_info_t finfo{};
                            if (a830_map_pixel_format(rp.color[i].surface.format, &finfo) == A830_OK && finfo.bpp > 0u) {
                                const uint64_t w = rp.color[i].surface.width ? rp.color[i].surface.width : rp.render_width;
                                const uint64_t h = rp.color[i].surface.height ? rp.color[i].surface.height : rp.render_height;
                                target_bytes += w * h * static_cast<uint64_t>(finfo.bpp);
                            }
                        }
                        const uint64_t render_pixels =
                            static_cast<uint64_t>(rp.render_width) * static_cast<uint64_t>(rp.render_height);
                        // Large (>= 2 MP, e.g. K90 1206x2622 = 3.16 MP) multi-tile Linear
                        // framebuffer-fetch passes avoid full-screen 12.6 MiB Load + 12.6 MiB
                        // Store GMEM replay across 7-10 interleaved QuartzCore compositor passes
                        // by executing directly in SYSMEM with CCU/UCHE feedback drain.
                        const bool fbf_route_sysmem =
                            has_fb_fetch && all_color_linear && (render_pixels >= 2000000ULL);
                        const bool keep_gmem_for_fbf = has_fb_fetch && !fbf_route_sysmem;
                        if (fbf_route_sysmem) {
                            rp.use_gmem = 0u;
                            rp.rp_flags &= ~A830_RP_FLAG_USES_FB_FETCH;
                            if (any_load) {
                                A830_PM4_STAT_INC(gFlexStats.by_load_low_draw);
                            } else {
                                A830_PM4_STAT_INC(gFlexStats.by_small_rt);
                            }
                        } else if (!any_load) {
                            // On Adreno 830 (12 MiB GMEM), 1206x2622 BGRA8 (12.6 MiB) is only 2 bins;
                            // reserve the high 16-draw SYSMEM gate for > 16 MiB targets.
                            const bool large_linear = all_color_linear && (target_bytes > (16ULL << 20));
                            const bool keep_gmem = keep_gmem_for_fbf ||
                                (large_linear
                                     ? (pass_draws >= 16u || (any_clear && pass_uses_blend && pass_draws >= 8u))
                                     : (pass_draws >= 2u));
                            if (!keep_gmem) {
                                rp.use_gmem = 0u;
                                A830_PM4_STAT_INC(gFlexStats.by_small_rt);
                            }
                        } else {
                            /* Load+Store passes on >= 4 MiB Linear targets (e.g. K90 1206x2622
                             * 12.6 MiB scanout re-opened 7-10x/frame for 1-14 small draws) execute
                             * directly in SYSMEM unless >= 24 draws amortize full-screen copy. */
                            const bool large_linear = all_color_linear && (target_bytes >= (4ULL << 20));
                            const bool keep_gmem = keep_gmem_for_fbf ||
                                (large_linear
                                     ? (pass_draws >= 24u)
                                     : ((target_bytes >= (4ULL << 20) && pass_uses_blend && pass_draws >= 4u) ||
                                        (target_bytes >= (4ULL << 20) && pass_draws >= 8u) ||
                                        (pass_draws >= 16u)));
                            if (!keep_gmem) {
                                rp.use_gmem = 0u;
                                A830_PM4_STAT_INC(gFlexStats.by_load_low_draw);
                            }
                        }
                    }
                }
                bool use_gmem_pass_keep = true;
                static constexpr uint32_t kGmemPassBeginWords = 256u;
                static constexpr uint32_t kGmemTileBookendWords = 384u;
                static constexpr uint32_t kGmemPassEndReserveWords = 96u;
                static constexpr uint32_t kIbPreambleAndTailGuard = 256u;
                if (rp.use_gmem != 0u) {
                    const uint64_t single_tile_budget =
                        static_cast<uint64_t>(kGmemPassBeginWords) +
                        static_cast<uint64_t>(kGmemTileBookendWords) +
                        tile_replay_budget +
                        static_cast<uint64_t>(kGmemPassEndReserveWords);
                    const uint64_t usable_ib_words =
                        (ctx.max_dwords_per_ib > kIbPreambleAndTailGuard)
                            ? static_cast<uint64_t>(ctx.max_dwords_per_ib - kIbPreambleAndTailGuard)
                            : 0ULL;
                    if (single_tile_budget > usable_ib_words) {
                        if (pass_has_memoryless || rp.sample_count > 1u ||
                            (rp.rp_flags & A830_RP_FLAG_HAS_RESOLVE) != 0u) {
                            use_gmem_pass_keep = false;
                        } else {
                            rp.use_gmem = 0u;
                            A830_PM4_STAT_INC(gFlexStats.by_ib_cap);
                        }
                    }
                }
                const bool gmem_requested_before_plan = (rp.use_gmem != 0u);
                a830_gmem_plan_t gplan{};
                a830_status_t pst = a830_pm4_plan_gmem_pass(&rp, &gplan);
                if (pst != A830_OK) {
                    return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "plan_gmem_pass");
                }
                if (gmem_requested_before_plan && !gplan.use_gmem) {
                    A830_PM4_STAT_INC(gFlexStats.by_plan_gmem);
                }
                rp.use_gmem = gplan.use_gmem ? 1u : 0u;
                static constexpr uint32_t kFlexMaxBins = 32u;
                static constexpr uint32_t kFlexMaxReplayDraws = 2400u;
                if (gplan.use_gmem && !pass_has_memoryless && max_samples == 1u) {
                    const uint32_t total_bins = gplan.nbins_x * gplan.nbins_y;
                    const bool bins_over = total_bins > kFlexMaxBins;
                    const bool replay_over =
                        (static_cast<uint64_t>(total_bins) * static_cast<uint64_t>(pass_draws)) >
                        static_cast<uint64_t>(kFlexMaxReplayDraws);
                    if (bins_over || replay_over) {
                        gplan.use_gmem = 0u;
                        rp.use_gmem = 0u;
                        if (bins_over) {
                            A830_PM4_STAT_INC(gFlexStats.by_max_bins);
                        } else {
                            A830_PM4_STAT_INC(gFlexStats.by_replay_cap);
                        }
                    }
                }
                if (gplan.use_gmem) {
                    A830_PM4_STAT_INC(gFlexStats.gmem);
                } else {
                    A830_PM4_STAT_INC(gFlexStats.sysmem);
                }
                const bool defer_this_sysmem_end = (gplan.use_gmem == 0u);
                if (defer_this_sysmem_end) {
                    rp.rp_flags |= A830_RP_FLAG_DEFER_SYSMEM_END_FLUSH;
                }
                /* 4 Carbon §2d-2: estimate pass capacity before entry to eliminate status=-11 */
                uint32_t num_tiles = 1u;
                if (gplan.use_gmem && gplan.active_bin_x1 > gplan.active_bin_x0 &&
                    gplan.active_bin_y1 > gplan.active_bin_y0) {
                    num_tiles = (gplan.active_bin_x1 - gplan.active_bin_x0) *
                                (gplan.active_bin_y1 - gplan.active_bin_y0);
                }
                /* On Adreno 830, GRAS_SC_WINDOW_SCISSOR (tile clip, per-tile IB1) and
                 * GRAS_SC_SCREEN_SCISSOR(0) (subpass scissor, per-draw IB2) are distinct HW
                 * registers that intersect natively in GRAS, and GMEM fb-fetch descriptors
                 * live at tile-invariant GMEM offsets (self-patched inside IB2 via
                 * segment_index == UINT32_MAX). Record the draw stream ONCE into IB2 instead
                 * of replaying all draws inline across every tile (2.5x smaller IB, 2.6-3.7x
                 * faster CPU encode, 1.89x faster total frame time on K90 QuartzCore!). */
                const bool want_gmem_ib2 =
                    gplan.use_gmem != 0u &&
                    use_gmem_pass_keep &&
                    config != nullptr &&
                    (config->flags & A830_PM4_EMIT_FLAG_GMEM_IB2) != 0u &&
                    (!ctx.sink || ctx.sink->alloc_ib2 != nullptr) &&
                    num_tiles >= 2u &&
                    pass_draws >= 1u &&
                    (!pass_has_subpass_scissor || num_tiles <= 16u);
                uint64_t est_dw = gplan.use_gmem
                    ? (want_gmem_ib2
                           ? (512ULL + static_cast<uint64_t>(num_tiles) * 256ULL)
                           : (static_cast<uint64_t>(num_tiles) * (256ULL + static_cast<uint64_t>(pass_draws) * 320ULL)))
                    : (512ULL + static_cast<uint64_t>(pass_draws) * 384ULL);
                /* MT-B4: a SYSMEM MSAA pass pre-clears through GMEM inside rp_begin (up to
                 * 86+ tiles ~7,500+ dw on mega-surfaces) — force a fresh segment up front so
                 * the pre-clear never starts near the 16,384-dword IB1 tail. */
                bool any_load_clear = false;
                for (uint32_t i = 0u; i < rp.color_count && i < 8u; ++i) {
                    if (rp.color[i].load_action == A830_LOAD_CLEAR) { any_load_clear = true; break; }
                }
                if (!any_load_clear && (rp.depth_load_action == A830_LOAD_CLEAR ||
                                        rp.stencil_load_action == A830_LOAD_CLEAR)) {
                    any_load_clear = true;
                }
                const bool msaa_sysmem_clear =
                    (gplan.use_gmem == 0u) && (rp.sample_count > 1u) && any_load_clear;
                const uint32_t pre_split_lim = ctx.sink ? ctx.cur_ib1_cap : ctx.max_dwords_per_ib;
                if (ctx.stream.word_count > 128u &&
                    (msaa_sysmem_clear ||
                     static_cast<uint64_t>(ctx.stream.word_count) + est_dw > static_cast<uint64_t>(pre_split_lim))) {
                    const A830EmitStatus fst = flush_segment(ctx);
                    if (fst != A830_EMIT_OK) {
                        return fail_at(fst, __FILE__, __LINE__, ci, opcode, "rp pre-split");
                    }
                    const uint32_t pre_min = static_cast<uint32_t>(
                        std::min<uint64_t>(est_dw + 256ULL, static_cast<uint64_t>(ctx.max_dwords_per_ib)));
                    const a830_status_t bst = begin_segment(ctx, pre_min);
                    if (bst != A830_OK) {
                        return fail_at(map_a830_status(bst), __FILE__, __LINE__, ci, opcode, "rp pre-split");
                    }
                }
                PassFbFetchInfo fb_info{};
                if (pass_uses_fb_fetch && rp.color_count > 0u) {
                    fb_info.active = true;
                    fb_info.color_count = rp.color_count;
                    for (uint32_t rt = 0u; rt < rp.color_count && rt < 8u; ++rt) {
                        if (gplan.use_gmem != 0u) {
                            a830_status_t fst = a830_pm4_build_fbfetch_tex_desc_for_rp(&gplan, &rp, rt, fb_info.tex_desc[rt]);
                            if (fst != A830_OK) {
                                return fail_at(map_a830_status(fst), __FILE__, __LINE__, ci, opcode, "fb_fetch gmem desc");
                            }
                            fb_info.valid_mask |= (1u << rt);
                        } else {
                            const auto &att = rp_pl.colors[rt];
                            const uint64_t rt_va = (rp.color[rt].surface.bo ? rp.color[rt].surface.bo->iova : att.va) + rp.color[rt].surface.offset;
                            if (att.pixel_format == A830_CB_FMT_NONE || rt_va == 0ULL) continue;
                            A830TextureDescParams tp{};
                            tp.gpu_va = rt_va;
                            tp.width = att.width ? att.width : rp.render_width;
                            tp.height = att.height ? att.height : rp.render_height;
                            tp.depth_or_layers = 1u;
                            tp.stride_bytes = rp.color[rt].surface.stride_bytes ? rp.color[rt].surface.stride_bytes : att.stride_bytes;
                            tp.array_pitch_bytes = 0u;
                            tp.mip_levels = 1u;
                            tp.sample_count = rp.sample_count;
                            tp.pixel_format = att.pixel_format;
                            tp.layout = att.layout;
                            tp.tex_type = (rp.sample_count > 1u) ? A830_DESC_TEX_2D_MS : A830_DESC_TEX_2D;
                            A830EmitStatus tst = a830_pack_texture_descriptor(&tp, fb_info.tex_desc[rt]);
                            if (tst != A830_EMIT_OK) {
                                return fail_at(tst, __FILE__, __LINE__, ci, opcode, "fb_fetch sysmem desc");
                            }
                            fb_info.valid_mask |= (1u << rt);
                        }
                    }
                    if (fb_info.valid_mask != 0u) {
                        uint32_t fallback_rt = 0u;
                        for (uint32_t frt = 0u; frt < 8u; ++frt) {
                            if ((fb_info.valid_mask & (1u << frt)) != 0u) {
                                fallback_rt = frt;
                                break;
                            }
                        }
                        for (uint32_t rt = 0u; rt < 8u; ++rt) {
                            if ((fb_info.valid_mask & (1u << rt)) == 0u) {
                                std::memcpy(fb_info.tex_desc[rt], fb_info.tex_desc[fallback_rt],
                                            sizeof(fb_info.tex_desc[rt]));
                            }
                        }
                        if (ctx.sink != nullptr) {
                            if (!ctx.sink->alloc_ib2) {
                                return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "sink missing alloc_ib2");
                            }
                            uint32_t fb_cap = 0u;
                            uint64_t fb_iova = 0ULL;
                            uint32_t *fb_ptr = ctx.sink->alloc_ib2(ctx.sink->user_ctx, 8u * 16u, &fb_cap, &fb_iova);
                            if (!fb_ptr || fb_cap < 8u * 16u || fb_iova == 0ULL || (fb_iova & 63ULL) != 0ULL) {
                                if (fb_ptr) (void)ctx.sink->commit_ib2(ctx.sink->user_ctx, fb_ptr, fb_iova, 0u);
                                return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "sink fb_fetch alloc_ib2");
                            }
                            std::memcpy(fb_ptr, &fb_info.tex_desc[0][0], 8u * 16u * sizeof(uint32_t));
                            if (ctx.sink->commit_ib2(ctx.sink->user_ctx, fb_ptr, fb_iova, 8u * 16u) != 0) {
                                return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "sink fb_fetch commit_ib2");
                            }
                            fb_info.indirect_iova = fb_iova;
                        } else {
                            while ((ctx.ib2_words.size() & 15u) != 0u) {
                                ctx.ib2_words.push_back(0u);
                            }
                            fb_info.ib2_base_off = static_cast<uint32_t>(ctx.ib2_words.size());
                            ctx.ib2_words.insert(ctx.ib2_words.end(),
                                                 &fb_info.tex_desc[0][0],
                                                 &fb_info.tex_desc[0][0] + 8u * 16u);
                        }
                    } else {
                        fb_info.active = false;
                    }
                }
                const uint32_t pass_idx = ctx.pass_seq++;
                std::memcpy(ctx.gfx.bl_va, ctx.bl_gfx_va, sizeof(ctx.gfx.bl_va));
                ctx.gfx.bl_dirty_mask = 0xFFu;
                ctx.gfx.vs_const = StageConstShadow{};
                ctx.gfx.fs_const = StageConstShadow{};
                ctx.gfx.vs_ubo_mask = 0u;
                ctx.gfx.fs_ubo_mask = 0u;
                /* G-P0-3: Only settle deferred SYSMEM render-pass end flush when entering GMEM or fb_fetch
                 * (true RB->TPL1 dependencies between SYSMEM passes already emit A830_CMD_BARRIER via metal-plan!). */
                if ((gplan.use_gmem != 0u || pass_uses_fb_fetch) && ctx.sysmem_end_flush_deferred) {
                    const A830EmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != A830_EMIT_OK) {
                        return fail_at(dfst, __FILE__, __LINE__, ci, opcode, "defer sysmem flush predraw");
                    }
                }
                /* Mesa 26.3.3 tu_cmd_buffer.cc:411-425: outstanding SYSMEM depth writes in CCU
                 * must be cleaned + invalidated before this pass's A2D D/S clear overwrites CCU.
                 * Color writes may stay deferred; only clear the depth-dirty bit. */
                if (gplan.use_gmem == 0u && ctx.sysmem_end_flush_deferred && ctx.ccu_depth_dirty) {
                    const uint32_t next_ds_smp = rp.depth_surface.sample_count ? rp.depth_surface.sample_count
                                                                              : (rp.sample_count ? rp.sample_count : 1u);
                    const bool a2d_d_clear = (rp.depth_surface.bo != nullptr) &&
                                             (rp.depth_load_action == A830_LOAD_CLEAR) && next_ds_smp <= 1u;
                    const bool a2d_s_clear = (rp.stencil_surface.bo != nullptr) &&
                                             (rp.stencil_load_action == A830_LOAD_CLEAR) && next_ds_smp <= 1u;
                    if (a2d_d_clear || a2d_s_clear) {
                        if (!ensure_stream_scratch_capacity(ctx, 16u)) {
                            return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "pre-depth-clear cap");
                        }
                        const a830_status_t dst_sync = a830_pm4_emit_ccu_depth_pre_clear_sync(&ctx.stream);
                        if (dst_sync != A830_OK) {
                            return fail_at(map_a830_status(dst_sync), __FILE__, __LINE__, ci, opcode, "pre-depth-clear sync");
                        }
                        ctx.cur_seg_flags |= A830_IB_SEG_HAS_POST_BARRIER;
                        ctx.ccu_depth_dirty = false;
                        ctx.stream.flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
                        ctx.barrier_wfi_done = true;
                    }
                }
                /* Publish only genuine un-barriered A2D blit, compute UCHE, ME write, or SYSMEM fb_fetch
                 * writes — never nuke 3 MiB UCHE + drain all 3 slices between independent SYSMEM passes! */
                const bool need_prepass_sync =
                    ctx.a2d_uche_sync_needed || ctx.cs_uche_dirty || ctx.cp_mem_write_dirty ||
                    (!gplan.use_gmem && pass_uses_fb_fetch &&
                     (ctx.has_gpu_writes || !ctx.barrier_uche_invalidated || !ctx.barrier_wfi_done));
                if (need_prepass_sync) {
                    const A830EmitStatus sst = ensure_room_or_split(ctx, 24u, 0u);
                    if (sst != A830_EMIT_OK) {
                        return fail_at(sst, __FILE__, __LINE__, ci, opcode, "prepass sync room");
                    }
                    if (ctx.a2d_uche_sync_needed || ctx.cs_uche_dirty || ctx.cp_mem_write_dirty ||
                        (!gplan.use_gmem && pass_uses_fb_fetch &&
                         (ctx.has_gpu_writes || !ctx.barrier_uche_invalidated || !ctx.barrier_wfi_done))) {
                        const bool clean_c = ctx.a2d_uche_sync_needed || ctx.ccu_or_a2d_dirty ||
                                             (!gplan.use_gmem && pass_uses_fb_fetch);
                        const bool clean_d = ctx.ccu_depth_dirty;
                        const bool clean_u = ctx.cs_uche_dirty || ctx.cp_mem_write_dirty || clean_c || clean_d;
                        const a830_status_t bst = a830_pm4_emit_rb_to_tpl1_barrier(
                            &ctx.stream, clean_c, clean_d, clean_u, true);
                        if (bst != A830_OK) {
                            return fail_at(map_a830_status(bst), __FILE__, __LINE__, ci, opcode, "prepass sync barrier");
                        }
                        ctx.cur_seg_flags |= A830_IB_SEG_HAS_POST_BARRIER;
                        ctx.ccu_or_a2d_dirty = false;
                        ctx.ccu_color_dirty = false;
                        ctx.a2d_uche_sync_needed = false;
                        ctx.ccu_depth_dirty = false;
                        ctx.stream.flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
                        ctx.cs_uche_dirty = false;
                        ctx.cp_mem_write_dirty = false;
                        ctx.has_gpu_writes = false;
                        ctx.sysmem_end_flush_deferred = false;
                        ctx.barrier_ccu_cleaned = ctx.barrier_ccu_cleaned || clean_c;
                        ctx.barrier_uche_cleaned = ctx.barrier_uche_cleaned || clean_u;
                        ctx.barrier_uche_invalidated = true;
                        ctx.barrier_cche_invalidated = true;
                        ctx.barrier_wfi_done = true;
                    }
                }
                const GfxStateShadow pass_entry_gfx = ctx.gfx;
                ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_RENDER_PASS;
                if (gplan.use_gmem) {
                    A830_PM4_STAT_INC(g_gmem_emitted);
                    if (rp.sample_count > 1u) A830_PM4_STAT_INC(g_msaa_gmem_emitted);
                    if (pass_uses_fb_fetch) A830_PM4_STAT_INC(g_fb_gmem_kept);
                    if (gplan.active_bin_x1 <= gplan.active_bin_x0 ||
                        gplan.active_bin_y1 <= gplan.active_bin_y0) {
                        if (!ensure_stream_scratch_capacity(ctx, 512u)) {
                            return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "rp_begin cap");
                        }
                        pst = a830_pm4_emit_render_pass_begin_planned(&ctx.stream, &rp, &gplan);
                        if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "rp_begin");
                        pst = a830_pm4_emit_render_pass_end_planned(&ctx.stream, &rp, &gplan);
                        if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "rp_end");
                    } else if (use_gmem_pass_keep) {
                        /* G-P1-1: Record pass draw-body ONCE into ctx.ib2_words and invoke via
                         * 4-dword CP_INDIRECT_BUFFER (0x3F) across all N GMEM tiles!
                         * Never emit CP_SET_DRAW_STATE(DISABLE_ALL) inside the replayed IB2;
                         * disable draw states ONCE in IB1 after all tiles finish (Turnip parity). */
                        bool use_recorded_ib2 = false;
                        bool ib2_used_sds = false;
                        bool gmem_tiles_used_sds = false;
                        uint32_t gmem_ib2_off = 0u;
                        uint64_t gmem_ib2_iova = 0ULL;
                        uint32_t gmem_ib2_cnt = 0u;
                        GfxStateShadow post_ib2_gfx = pass_entry_gfx;
                        if (want_gmem_ib2) {
                            const a830_pm4_stream_t saved_ib1_stream = ctx.stream;
                            const uint64_t saved_sds_va = ctx.active_sds_va;
                            const uint32_t saved_sds_dw = ctx.active_sds_dwords;
                            ctx.gmem_ib2_self_patches.clear();
                            ctx.recording_gmem_ib2 = true;
                            ctx.gmem_ib2_used_sds = false;
                            ctx.active_sds_va = 0ULL;
                            ctx.active_sds_dwords = 0u;

                            bool direct_ib2 = false;
                            uint32_t *direct_ib2_ptr = nullptr;
                            uint32_t direct_ib2_cap = 0u;
                            uint64_t direct_ib2_iova = 0ULL;
                            if (ctx.sink != nullptr && ctx.sink->alloc_ib2 != nullptr) {
                                const uint32_t est_ib2_dw = std::min<uint32_t>(
                                    ctx.max_dwords_per_ib,
                                    std::max<uint32_t>(256u, pass_draws * 384u + 512u));
                                direct_ib2_ptr = ctx.sink->alloc_ib2(
                                    ctx.sink->user_ctx, est_ib2_dw, &direct_ib2_cap, &direct_ib2_iova);
                                if (direct_ib2_ptr && direct_ib2_cap > 0u &&
                                    direct_ib2_iova != 0ULL && (direct_ib2_iova & 63ULL) == 0ULL) {
                                    direct_ib2 = true;
                                    a830_pm4_init(&ctx.stream, direct_ib2_ptr,
                                                  std::min<uint32_t>(direct_ib2_cap, ctx.max_dwords_per_ib),
                                                  &ctx.cmd_bo, direct_ib2_iova);
                                } else if (direct_ib2_ptr) {
                                    (void)ctx.sink->commit_ib2(ctx.sink->user_ctx, direct_ib2_ptr, direct_ib2_iova, 0u);
                                    direct_ib2_ptr = nullptr;
                                }
                            }
                            if (!direct_ib2) {
                                if (ctx.gmem_ib2_body.size() < kInitialScratchDwords) {
                                    ctx.gmem_ib2_body.resize(kInitialScratchDwords);
                                }
                                a830_pm4_init(&ctx.stream, ctx.gmem_ib2_body.data(),
                                              static_cast<uint32_t>(ctx.gmem_ib2_body.size()),
                                              &ctx.cmd_bo, ctx.cmd_bo.iova);
                            }
                            ctx.gfx = pass_entry_gfx;
                            ctx.gfx.bl_dirty_mask = 0xFFu;
                            A830EmitStatus ib2_rst = replay_pass_commands_tpl(
                                ctx, rp_pl, rp, src, ci, end_ci,
                                &fb_info, pass_idx, nullptr);
                            uint32_t rec_cnt = ctx.stream.word_count;
                            if (direct_ib2 && ib2_rst == A830_EMIT_ERR_OUT_OF_CAPACITY) {
                                (void)ctx.sink->commit_ib2(ctx.sink->user_ctx, direct_ib2_ptr, direct_ib2_iova, 0u);
                                direct_ib2 = false;
                                direct_ib2_ptr = nullptr;
                                ctx.gmem_ib2_self_patches.clear();
                                ctx.gmem_ib2_used_sds = false;
                                ctx.active_sds_va = 0ULL;
                                ctx.active_sds_dwords = 0u;
                                if (ctx.gmem_ib2_body.size() < kInitialScratchDwords) {
                                    ctx.gmem_ib2_body.resize(kInitialScratchDwords);
                                }
                                a830_pm4_init(&ctx.stream, ctx.gmem_ib2_body.data(),
                                              static_cast<uint32_t>(ctx.gmem_ib2_body.size()),
                                              &ctx.cmd_bo, ctx.cmd_bo.iova);
                                ctx.gfx = pass_entry_gfx;
                                ctx.gfx.bl_dirty_mask = 0xFFu;
                                ib2_rst = replay_pass_commands_tpl(
                                    ctx, rp_pl, rp, src, ci, end_ci,
                                    &fb_info, pass_idx, nullptr);
                                rec_cnt = ctx.stream.word_count;
                            }
                            ib2_used_sds = ctx.gmem_ib2_used_sds || (ctx.active_sds_va != 0ULL);
                            post_ib2_gfx = ctx.gfx;
                            ctx.recording_gmem_ib2 = false;
                            ctx.stream = saved_ib1_stream;
                            ctx.active_sds_va = saved_sds_va;
                            ctx.active_sds_dwords = saved_sds_dw;
                            if (ib2_rst != A830_EMIT_OK) {
                                if (direct_ib2) {
                                    (void)ctx.sink->commit_ib2(ctx.sink->user_ctx, direct_ib2_ptr, direct_ib2_iova, 0u);
                                }
                                return ib2_rst;
                            }
                            const bool fits_ib2 =
                                rec_cnt <= 0x000FFFFFu &&
                                rec_cnt + kGmemPassBeginWords + kGmemTileBookendWords + kGmemPassEndReserveWords + 64u <=
                                    ctx.max_dwords_per_ib;
                            if (direct_ib2) {
                                if (fits_ib2 && rec_cnt > 0u) {
                                    if (ctx.sink->commit_ib2(ctx.sink->user_ctx, direct_ib2_ptr, direct_ib2_iova, rec_cnt) != 0) {
                                        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "sink gmem ib2 commit");
                                    }
                                    use_recorded_ib2 = true;
                                    gmem_ib2_iova = direct_ib2_iova;
                                    gmem_ib2_cnt = rec_cnt;
                                } else {
                                    (void)ctx.sink->commit_ib2(ctx.sink->user_ctx, direct_ib2_ptr, direct_ib2_iova, 0u);
                                    if (fits_ib2 && rec_cnt == 0u) {
                                        use_recorded_ib2 = true;
                                        gmem_ib2_cnt = 0u;
                                    }
                                }
                            } else if (fits_ib2) {
                                if (ctx.sink != nullptr && ctx.sink->alloc_ib2 != nullptr) {
                                    if (rec_cnt > 0u) {
                                        uint32_t fb_cap = 0u;
                                        uint64_t fb_iova = 0ULL;
                                        uint32_t *fb_ptr = ctx.sink->alloc_ib2(ctx.sink->user_ctx, rec_cnt, &fb_cap, &fb_iova);
                                        if (!fb_ptr || fb_cap < rec_cnt || fb_iova == 0ULL || (fb_iova & 63ULL) != 0ULL) {
                                            if (fb_ptr) (void)ctx.sink->commit_ib2(ctx.sink->user_ctx, fb_ptr, fb_iova, 0u);
                                            return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "sink gmem ib2 fallback alloc");
                                        }
                                        std::memcpy(fb_ptr, ctx.gmem_ib2_body.data(), static_cast<size_t>(rec_cnt) * sizeof(uint32_t));
                                        if (ctx.sink->commit_ib2(ctx.sink->user_ctx, fb_ptr, fb_iova, rec_cnt) != 0) {
                                            return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "sink gmem ib2 fallback commit");
                                        }
                                        gmem_ib2_iova = fb_iova;
                                    }
                                    use_recorded_ib2 = true;
                                    gmem_ib2_cnt = rec_cnt;
                                } else {
                                    use_recorded_ib2 = true;
                                    gmem_ib2_cnt = rec_cnt;
                                    if (rec_cnt > 0u) {
                                        gmem_ib2_off = static_cast<uint32_t>(ctx.ib2_words.size());
                                        ctx.ib2_words.insert(ctx.ib2_words.end(),
                                                             ctx.gmem_ib2_body.data(),
                                                             ctx.gmem_ib2_body.data() + rec_cnt);
                                        for (auto sp : ctx.gmem_ib2_self_patches) {
                                            sp.ib1_word_offset += gmem_ib2_off;
                                            ctx.ib2_patches.push_back(sp);
                                        }
                                        ctx.gmem_ib2_self_patches.clear();
                                    }
                                }
                            }
                        }
                        bool gmem_pass_open = false;
                        bool seg_charged_ib2 = false;
                        for (uint32_t ty = gplan.active_bin_y0; ty < gplan.active_bin_y1; ++ty) {
                            for (uint32_t tx = gplan.active_bin_x0; tx < gplan.active_bin_x1; ++tx) {
                                const uint64_t per_tile_body = use_recorded_ib2
                                    ? (16ULL + (seg_charged_ib2 ? 0ULL : static_cast<uint64_t>(gmem_ib2_cnt + 16u)))
                                    : tile_replay_budget;
                                const uint64_t ib1_tile_words =
                                    static_cast<uint64_t>(gmem_pass_open ? 0u : kGmemPassBeginWords) +
                                    static_cast<uint64_t>(kGmemTileBookendWords) +
                                    (use_recorded_ib2 ? 16ULL : tile_replay_budget) +
                                    static_cast<uint64_t>(kGmemPassEndReserveWords) + 24ULL;
                                const uint64_t need64 =
                                    static_cast<uint64_t>(gmem_pass_open ? 0u : kGmemPassBeginWords) +
                                    static_cast<uint64_t>(kGmemTileBookendWords) +
                                    per_tile_body +
                                    static_cast<uint64_t>(kGmemPassEndReserveWords) + 24ULL;
                                const uint32_t tile_lim = ctx.sink ? ctx.cur_ib1_cap : ctx.max_dwords_per_ib;
                                if (static_cast<uint64_t>(ctx.stream.word_count) + need64 >
                                    static_cast<uint64_t>(tile_lim)) {
                                    if (gmem_pass_open) {
                                        if (!ensure_stream_scratch_capacity(ctx, kGmemPassEndReserveWords + 24u)) {
                                            return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "gmem_end_split cap");
                                        }
                                        pst = a830_pm4_emit_gmem_pass_end(&ctx.stream, &rp, &gplan);
                                        if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "gmem_pass_end_split");
                                        if (gmem_tiles_used_sds || ctx.active_sds_va != 0ULL) {
                                            const uint32_t dis_ds[3] = { PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL, 0u, 0u };
                                            (void)a830_pm4_emit_pkt7(&ctx.stream, A830_CP_SET_DRAW_STATE, dis_ds, 3u);
                                            ctx.active_sds_va = 0ULL;
                                            ctx.active_sds_dwords = 0u;
                                            gmem_tiles_used_sds = false;
                                        }
                                        gmem_pass_open = false;
                                    }
                                    const uint32_t split_need = static_cast<uint32_t>(
                                        static_cast<uint64_t>(kGmemPassBeginWords) +
                                        static_cast<uint64_t>(kGmemTileBookendWords) +
                                        (use_recorded_ib2 ? 16ULL : tile_replay_budget) +
                                        static_cast<uint64_t>(kGmemPassEndReserveWords));
                                    const A830EmitStatus sst = ensure_room_or_split(ctx, split_need, 0u);
                                    if (sst != A830_EMIT_OK) {
                                        return fail_at(sst, __FILE__, __LINE__, ci, opcode, "tile split");
                                    }
                                    ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_RENDER_PASS;
                                    seg_charged_ib2 = false;
                                    if constexpr (!CmdSource::kTyped) {
                                        if (use_recorded_ib2 && !ctx.skip_reloc_tables) {
                                            for (uint32_t rci = ci; rci < end_ci; ++rci) {
                                                src.add_refs(ctx, rci);
                                            }
                                        }
                                    }
                                }
                                if (!ensure_stream_scratch_capacity(ctx, static_cast<uint32_t>(ib1_tile_words))) {
                                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "gmem_tile cap");
                                }
                                if (!gmem_pass_open) {
                                    pst = a830_pm4_emit_gmem_pass_begin(&ctx.stream, &rp, &gplan);
                                    if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "gmem_pass_begin");
                                    gmem_pass_open = true;
                                }
                                const uint32_t seg_cnt_before = ctx.ib_index;
                                pst = a830_pm4_emit_gmem_tile_begin_fast(&ctx.stream, &rp, &gplan, tx, ty);
                                if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "tile_begin_fast");
                                if (use_recorded_ib2) {
                                    if (gmem_ib2_cnt > 0u) {
                                        if (ctx.sink != nullptr && gmem_ib2_iova != 0ULL) {
                                            const uint32_t ib_pkt[3] = {
                                                static_cast<uint32_t>(gmem_ib2_iova & 0xFFFFFFFFULL),
                                                static_cast<uint32_t>(gmem_ib2_iova >> 32),
                                                gmem_ib2_cnt
                                            };
                                            pst = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_INDIRECT_BUFFER, ib_pkt, 3u);
                                            if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "gmem_ib2_pkt");
                                        } else {
                                            const uint32_t ib2_patch_off = ctx.stream.word_count + 1u;
                                            const uint32_t ib_pkt[3] = { 0u, 0u, gmem_ib2_cnt };
                                            pst = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_INDIRECT_BUFFER, ib_pkt, 3u);
                                            if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "gmem_ib2_pkt");
                                            A830Pm4Ib2Patch p{};
                                            p.segment_index = ctx.ib_index;
                                            p.ib1_word_offset = ib2_patch_off;
                                            p.ib2_word_offset = gmem_ib2_off;
                                            p.ib2_word_count = gmem_ib2_cnt;
                                            ctx.ib2_patches.push_back(p);
                                        }
                                        seg_charged_ib2 = true;
                                        if (ib2_used_sds) gmem_tiles_used_sds = true;
                                    }
                                    ctx.gfx = post_ib2_gfx;
                                } else {
                                    ctx.gfx = pass_entry_gfx;
                                    ctx.gfx.bl_dirty_mask = 0xFFu;
                                    TileClipRect tclip{};
                                    tclip.active = true;
                                    tclip.x0 = tx * gplan.tile_w;
                                    tclip.y0 = ty * gplan.tile_h;
                                    tclip.x1 = (tx + 1u) * gplan.tile_w;
                                    tclip.y1 = (ty + 1u) * gplan.tile_h;
                                    const A830EmitStatus rst = replay_pass_commands_tpl(
                                        ctx, rp_pl, rp, src, ci, end_ci, &fb_info, pass_idx, &tclip);
                                    if (rst != A830_EMIT_OK) return rst;
                                }
                                if (ctx.ib_index != seg_cnt_before) {
                                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "mid_tile_split");
                                }
                                pst = a830_pm4_emit_gmem_tile_end_fast(&ctx.stream, &rp, &gplan, tx, ty);
                                if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "tile_end_fast");
                            }
                        }
                        if (gmem_pass_open) {
                            if (!ensure_stream_scratch_capacity(ctx, kGmemPassEndReserveWords + 24u)) {
                                return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "gmem_end cap");
                            }
                            pst = a830_pm4_emit_gmem_pass_end(&ctx.stream, &rp, &gplan);
                            if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "gmem_pass_end");
                            gmem_pass_open = false;
                        }
                        if (gmem_tiles_used_sds) {
                            /* Mark active_sds_va non-zero so the unified post-pass IB1
                             * CP_SET_DRAW_STATE(DISABLE_ALL) runs once after all tiles. */
                            if (ctx.active_sds_va == 0ULL) ctx.active_sds_va = 1ULL;
                        }
                    } else {
                        for (uint32_t ty = gplan.active_bin_y0; ty < gplan.active_bin_y1; ++ty) {
                            for (uint32_t tx = gplan.active_bin_x0; tx < gplan.active_bin_x1; ++tx) {
                                const uint32_t max_seg = (ctx.max_dwords_per_ib > 512u)
                                                             ? (ctx.max_dwords_per_ib - 384u)
                                                             : ctx.max_dwords_per_ib;
                                const uint64_t tile_est64 = 512ULL + static_cast<uint64_t>(pass_draws) * 384ULL;
                                const uint32_t tile_need = static_cast<uint32_t>(
                                    std::min<uint64_t>(tile_est64, static_cast<uint64_t>(max_seg)));
                                const uint32_t legacy_lim = ctx.sink ? ctx.cur_ib1_cap : ctx.max_dwords_per_ib;
                                if (ctx.stream.word_count > 128u &&
                                    ctx.stream.word_count + tile_need + 24u > legacy_lim) {
                                    const A830EmitStatus sst = ensure_room_or_split(ctx, tile_need, 0u);
                                    if (sst != A830_EMIT_OK) {
                                        return fail_at(sst, __FILE__, __LINE__, ci, opcode, "tile split");
                                    }
                                    ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_RENDER_PASS;
                                }
                                if (!ensure_stream_scratch_capacity(ctx, tile_need + 24u)) {
                                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "tile_begin cap");
                                }
                                pst = a830_pm4_emit_gmem_tile_begin(&ctx.stream, &rp, &gplan, tx, ty);
                                if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "tile_begin");
                                ctx.gfx = pass_entry_gfx;
                                ctx.gfx.bl_dirty_mask = 0xFFu;
                                TileClipRect tclip{};
                                tclip.active = true;
                                tclip.x0 = tx * gplan.tile_w;
                                tclip.y0 = ty * gplan.tile_h;
                                tclip.x1 = (tx + 1u) * gplan.tile_w;
                                tclip.y1 = (ty + 1u) * gplan.tile_h;
                                const A830EmitStatus rst = replay_pass_commands_tpl(
                                    ctx, rp_pl, rp, src, ci, end_ci, &fb_info, pass_idx, &tclip);
                                if (rst != A830_EMIT_OK) return rst;
                                if (!ensure_stream_scratch_capacity(ctx, 256u)) {
                                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "tile_end cap");
                                }
                                pst = a830_pm4_emit_gmem_tile_end(&ctx.stream, &rp, &gplan, tx, ty);
                                if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "tile_end");
                            }
                        }
                    }
                } else {
                    A830_PM4_STAT_INC(g_sysmem_emitted);
                    const uint32_t sys_lim = ctx.sink ? ctx.cur_ib1_cap : ctx.max_dwords_per_ib;
                    const uint32_t max_rem = (sys_lim > ctx.stream.word_count)
                        ? (sys_lim - ctx.stream.word_count)
                        : 0u;
                    const uint32_t rp_beg_need = msaa_sysmem_clear
                        ? std::min<uint32_t>(max_rem, 32768u)
                        : 512u;
                    if (ctx.sink != nullptr && !msaa_sysmem_clear &&
                        ctx.stream.word_count + rp_beg_need + 24u > sys_lim) {
                        const A830EmitStatus sst = ensure_room_or_split(ctx, rp_beg_need, 0u);
                        if (sst != A830_EMIT_OK) {
                            return fail_at(sst, __FILE__, __LINE__, ci, opcode, "sysmem rp_begin split");
                        }
                        ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_RENDER_PASS;
                    }
                    if (!ensure_stream_scratch_capacity(ctx, rp_beg_need)) {
                        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "sysmem rp_begin cap");
                    }
                    pst = a830_pm4_emit_render_pass_begin_planned(&ctx.stream, &rp, &gplan);
                    if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "rp_begin");
                    /* Re-apply Gen8 sysmem invariant at pass entry (sysmem_vpc_pos_buf_size=65536). */
                    pst = a830_pm4_emit_reg(&ctx.stream, PM4_A830_REG_PC_POS_BUF_GMEM_SIZE, PM4_A830_SYSMEM_VPC_POS_BUF_SIZE);
                    if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "vpc_pos");
                    ctx.gfx.bl_dirty_mask = 0xFFu;
                    const A830EmitStatus rst = replay_pass_commands_tpl(
                        ctx, rp_pl, rp, src, ci, end_ci, &fb_info, pass_idx, nullptr);
                    if (rst != A830_EMIT_OK) return rst;
                    if (!ensure_stream_scratch_capacity(ctx, 128u)) {
                        const A830EmitStatus sst = ensure_room_or_split(ctx, 128u, 0u);
                        if (sst != A830_EMIT_OK) {
                            return fail_at(sst, __FILE__, __LINE__, ci, opcode, "sysmem rp_end cap");
                        }
                    }
                    pst = a830_pm4_emit_render_pass_end_planned(&ctx.stream, &rp, &gplan);
                    if (pst != A830_OK) return fail_at(map_a830_status(pst), __FILE__, __LINE__, ci, opcode, "rp_end");
                }
                if (ctx.active_sds_va != 0ULL) {
                    if (ensure_stream_scratch_capacity(ctx, 8u)) {
                        const uint32_t dis_ds[3] = { PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL, 0u, 0u };
                        (void)a830_pm4_emit_pkt7(&ctx.stream, A830_CP_SET_DRAW_STATE, dis_ds, 3u);
                    }
                    ctx.active_sds_va = 0ULL;
                    ctx.active_sds_dwords = 0u;
                }
                if (defer_this_sysmem_end) {
                    const bool had_ds = (rp.depth_surface.bo != nullptr) || (rp.stencil_surface.bo != nullptr);
                    const bool had_color = (rp.color_count > 0u);
                    ctx.ccu_or_a2d_dirty = ctx.ccu_or_a2d_dirty || had_color;
                    ctx.ccu_color_dirty = ctx.ccu_color_dirty || had_color;
                    ctx.ccu_depth_dirty = ctx.ccu_depth_dirty || had_ds;
                    ctx.has_gpu_writes = true;
                    ctx.sysmem_end_flush_deferred = true;
                    ctx.in_compute_mode = false;
                    if (cur_cs.valid) cur_cs.pipeline_dirty = true;
                    ctx.barrier_ccu_cleaned = false;
                    ctx.barrier_uche_cleaned = false;
                    ctx.barrier_uche_invalidated = false;
                    ctx.barrier_cche_invalidated = false;
                    ctx.barrier_wfi_done = false;
                } else {
                    /* fix8: emit_rp_end_internal already emitted CCU_CLEAN_COLOR (+DEPTH) + EV_CACHE_CLEAN + EV_CACHE_INVALIDATE7 + WMW + WFI. */
                    ctx.ccu_or_a2d_dirty = false;
                    ctx.ccu_color_dirty = false;
                    ctx.ccu_depth_dirty = false;
                    ctx.stream.flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
                    ctx.cs_uche_dirty = false;
                    ctx.has_gpu_writes = false;
                    ctx.sysmem_end_flush_deferred = false;
                    ctx.in_compute_mode = false;
                    if (cur_cs.valid) cur_cs.pipeline_dirty = true;
                    ctx.barrier_ccu_cleaned = true;
                    ctx.barrier_uche_cleaned = true;
                    ctx.barrier_uche_invalidated = true;
                    ctx.barrier_cche_invalidated = true;
                    ctx.barrier_wfi_done = true;
                }
                std::memcpy(ctx.bl_gfx_va, ctx.gfx.bl_va, sizeof(ctx.bl_gfx_va));
                ctx.gfx.vs_const = StageConstShadow{};
                ctx.gfx.fs_const = StageConstShadow{};
                ctx.gfx.vs_ubo_mask = 0u;
                ctx.gfx.fs_ubo_mask = 0u;
                ci = end_ci;
                break;
            }
            case A830_CMD_BLIT_FILL_BUFFER: {
                if (ctx.sysmem_end_flush_deferred) {
                    const A830EmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != A830_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, opcode, "defer sysmem flush");
                }
                ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_BLIT;
                uint64_t dst_va = 0ULL, size_bytes = 0ULL;
                uint32_t fill_dw = 0u;
                src.get_fill_buf(ci, dst_va, size_bytes, fill_dw);
                const A830EmitStatus st = emit_mem_write_u32_ctx(ctx, dst_va, size_bytes, fill_dw);
                if (st != A830_EMIT_OK) return fail_at(st, __FILE__, __LINE__, ci, opcode, "fill_buf");
                reset_barrier_satisfied(ctx);
                break;
            }
            case A830_CMD_BLIT_COPY_BUFFER: {
                if (ctx.sysmem_end_flush_deferred) {
                    const A830EmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != A830_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, opcode, "defer sysmem flush");
                }
                ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_BLIT;
                uint64_t src_va = 0ULL, dst_va = 0ULL, size_bytes = 0ULL;
                src.get_copy_buf(ci, src_va, dst_va, size_bytes);
                const A830EmitStatus st = emit_mem_copy_ctx(ctx, src_va, dst_va, size_bytes);
                if (st != A830_EMIT_OK) return fail_at(st, __FILE__, __LINE__, ci, opcode, "copy_buf");
                reset_barrier_satisfied(ctx);
                break;
            }
            case A830_CMD_BLIT_CLEAR_TEXTURE: {
                if (ctx.sysmem_end_flush_deferred) {
                    const A830EmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != A830_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, opcode, "defer sysmem flush");
                }
                ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_BLIT;
                uint64_t dst_va = 0ULL;
                uint32_t w = 0u, h = 0u, stride = 0u;
                uint16_t a830_fmt = 0u, layout = 0u;
                float cf[4]{};
                src.get_clear_tex(ci, dst_va, w, h, stride, a830_fmt, layout, cf);
                a830_pixel_format_t pf = A830_FMT_RGBA8_UNORM;
                if (!map_nm_to_a830_pixel_format(a830_fmt, &pf)) {
                    return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "clear fmt");
                }
                {
                    const A830EmitStatus ust = flush_uche_before_a2d(ctx);
                    if (ust != A830_EMIT_OK) return fail_at(ust, __FILE__, __LINE__, ci, opcode, "clear uche sync");
                }
                if (ensure_room_or_split(ctx, 96u, 1u) != A830_EMIT_OK) {
                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "clear budget");
                }
                a830_bo_t dbo{};
                dbo.handle = 1ULL;
                dbo.iova = dst_va;
                a830_surface_desc_t surf{};
                surf.bo = &dbo;
                surf.width = w;
                surf.height = h;
                surf.stride_bytes = stride;
                surf.format = pf;
                surf.sample_count = 1u;
                surf.tiled = (layout == A830_LAYOUT_TILED_6_3 || layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
                if (layout == A830_LAYOUT_UBWC_4 && !populate_surface_ubwc_fields(a830_fmt, layout, &surf)) {
                    return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "clear tex UBWC invalid");
                }
                a830_rect_t rect{0u, 0u, surf.width, surf.height};
                const a830_status_t st = a830_pm4_emit_clear_2d(&ctx.stream, &surf, &rect, cf);
                if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, opcode, "clear_tex");
                ctx.ccu_or_a2d_dirty = true;
                ctx.ccu_color_dirty = true;
                ctx.a2d_uche_sync_needed = true;
                ctx.has_gpu_writes = true;
                ctx.in_compute_mode = false;
                reset_barrier_satisfied(ctx);
                break;
            }
            case A830_CMD_BLIT_COPY_TEXTURE: {
                if (ctx.sysmem_end_flush_deferred) {
                    const A830EmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != A830_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, opcode, "defer sysmem flush");
                }
                ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_BLIT;
                a830::pm4::A830TypedTexCopy tc{};
                src.get_copy_tex(ci, tc);
                const uint16_t src_nm_fmt = tc.srcFmt;
                const uint16_t dst_nm_fmt = tc.dstFmt;
                const uint16_t src_layout = tc.srcLayout;
                const uint16_t dst_layout = tc.dstLayout;
                auto alias_a2d_depth_fmt = [](a830_pixel_format_t fmt) -> a830_pixel_format_t {
                    if (fmt == A830_FMT_DEPTH16_UNORM) return A830_FMT_R16_UINT;
                    if (fmt == A830_FMT_DEPTH32_FLOAT) return A830_FMT_R32_UINT;
                    if (fmt == A830_FMT_STENCIL8) return A830_FMT_R8_UINT;
                    if (fmt == A830_FMT_R8_SNORM) return A830_FMT_R8_UNORM;
                    if (fmt == A830_FMT_RG8_SNORM) return A830_FMT_RG8_UNORM;
                    if (fmt == A830_FMT_RGBA8_SNORM) return A830_FMT_RGBA8_UNORM;
                    if (fmt == A830_FMT_R16_SNORM) return A830_FMT_R16_UNORM;
                    if (fmt == A830_FMT_RG16_SNORM) return A830_FMT_RG16_UNORM;
                    if (fmt == A830_FMT_RGBA16_SNORM) return A830_FMT_RGBA16_UNORM;
                    return fmt;
                };
                a830_pixel_format_t spf{}, dpf{};
                if (!map_nm_to_a830_pixel_format(src_nm_fmt, &spf) ||
                    !map_nm_to_a830_pixel_format(dst_nm_fmt, &dpf)) {
                    return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "copy tex fmt");
                }
                spf = alias_a2d_depth_fmt(spf);
                dpf = alias_a2d_depth_fmt(dpf);
                {
                    const A830EmitStatus ust = flush_uche_before_a2d(ctx);
                    if (ust != A830_EMIT_OK) return fail_at(ust, __FILE__, __LINE__, ci, opcode, "copy tex uche sync");
                }
                if (ensure_room_or_split(ctx, 112u, 2u) != A830_EMIT_OK) {
                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "copy tex budget");
                }
                a830_bo_t sbo{}, dbo{};
                sbo.handle = 1ULL; sbo.iova = tc.srcVa;
                dbo.handle = 2ULL; dbo.iova = tc.dstVa;
                a830_surface_desc_t ss{}, ds{};
                ss.bo = &sbo; ss.width = tc.copyW; ss.height = tc.copyH; ss.stride_bytes = tc.srcStride; ss.format = spf; ss.sample_count = 1u;
                ss.tiled = (src_layout == A830_LAYOUT_TILED_6_3 || src_layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
                ds.bo = &dbo; ds.width = tc.copyW; ds.height = tc.copyH; ds.stride_bytes = tc.dstStride; ds.format = dpf; ds.sample_count = 1u;
                ds.tiled = (dst_layout == A830_LAYOUT_TILED_6_3 || dst_layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
                a830_rect_t sr{0u, 0u, tc.copyW, tc.copyH};
                a830_rect_t dr{0u, 0u, tc.copyW, tc.copyH};
                a830_a6xx_rotation_t rot = A830_A2D_ROTATE_0;
                if (tc.extKind >= 1u) {
                    sr.x = tc.srcX; sr.y = tc.srcY; ss.width = tc.srcW; ss.height = tc.srcH;
                    dr.x = tc.dstX; dr.y = tc.dstY; ds.width = tc.dstW; ds.height = tc.dstH;
                    if (tc.extKind >= 2u) {
                        dr.width  = tc.dstCopyW;
                        dr.height = tc.dstCopyH;
                        if (tc.a2dRotate > static_cast<uint32_t>(A830_A2D_ROTATE_VFLIP)) {
                            return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "copy tex rot");
                        }
                        rot = static_cast<a830_a6xx_rotation_t>(tc.a2dRotate);
                    }
                }
                if (src_layout == A830_LAYOUT_UBWC_4 && !populate_surface_ubwc_fields(src_nm_fmt, src_layout, &ss)) {
                    return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "copy tex src UBWC invalid");
                }
                if (dst_layout == A830_LAYOUT_UBWC_4 && !populate_surface_ubwc_fields(dst_nm_fmt, dst_layout, &ds)) {
                    return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "copy tex dst UBWC invalid");
                }
                const a830_status_t st = a830_pm4_emit_blit_2d_surfaces_rot(&ctx.stream, &ss, &sr, &ds, &dr, false, true, rot);
                if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, opcode, "copy_tex");
                ctx.ccu_or_a2d_dirty = true;
                ctx.ccu_color_dirty = true;
                ctx.a2d_uche_sync_needed = true;
                ctx.has_gpu_writes = true;
                ctx.in_compute_mode = false;
                reset_barrier_satisfied(ctx);
                break;
            }
            case A830_CMD_BLIT_COPY_BUFFER_TO_TEXTURE:
            case A830_CMD_BLIT_COPY_TEXTURE_TO_BUFFER: {
                if (ctx.sysmem_end_flush_deferred) {
                    const A830EmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != A830_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, opcode, "defer sysmem flush");
                }
                ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_BLIT;
                A830BufferTextureCopyPayload cp_tmp{};
                const A830BufferTextureCopyPayload *cp_ptr = src.load_buf_tex_copy(ci, cp_tmp);
                if constexpr (!CmdSource::kTyped) {
                    if (!cp_ptr) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "short b2t");
                    }
                }
                const A830BufferTextureCopyPayload &cp = *cp_ptr;
                a830_pixel_format_t pf{};
                uint32_t b2t_bw = 1u, b2t_bh = 1u, b2t_block_bytes = 0u;
                if (!map_nm_to_a830_pixel_format(cp.pixel_format, &pf)) {
                    if (!resolve_b2t_copy_format(cp.pixel_format, &pf, &b2t_bw, &b2t_bh, &b2t_block_bytes)) {
                        return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "b2t fmt");
                    }
                }
                if (pf == A830_FMT_DEPTH16_UNORM) pf = A830_FMT_R16_UINT;
                else if (pf == A830_FMT_DEPTH32_FLOAT) pf = A830_FMT_R32_UINT;
                else if (pf == A830_FMT_STENCIL8) pf = A830_FMT_R8_UINT;
                else if (pf == A830_FMT_R8_SNORM) pf = A830_FMT_R8_UNORM;
                else if (pf == A830_FMT_RG8_SNORM) pf = A830_FMT_RG8_UNORM;
                else if (pf == A830_FMT_RGBA8_SNORM) pf = A830_FMT_RGBA8_UNORM;
                else if (pf == A830_FMT_R16_SNORM) pf = A830_FMT_R16_UNORM;
                else if (pf == A830_FMT_RG16_SNORM) pf = A830_FMT_RG16_UNORM;
                else if (pf == A830_FMT_RGBA16_SNORM) pf = A830_FMT_RGBA16_UNORM;
                if ((cp.origin_x % b2t_bw) != 0u || (cp.origin_y % b2t_bh) != 0u) {
                    return fail_at(A830_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, opcode, "b2t block origin");
                }
                const uint32_t tx_origin_x = cp.origin_x / b2t_bw;
                const uint32_t tx_origin_y = cp.origin_y / b2t_bh;
                const uint32_t tx_copy_w = (cp.copy_width + b2t_bw - 1u) / b2t_bw;
                const uint32_t tx_copy_h = (cp.copy_height + b2t_bh - 1u) / b2t_bh;
                const uint32_t tx_tex_w = (cp.tex_width + b2t_bw - 1u) / b2t_bw;
                const uint32_t tx_tex_h = (cp.tex_height + b2t_bh - 1u) / b2t_bh;
                a830_format_info_t finfo{};
                if (a830_map_pixel_format(pf, &finfo) != A830_OK || finfo.bpp == 0u) {
                    return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "b2t finfo");
                }
                const bool a2d_aligned =
                    ((cp.buf_va & 63ULL) == 0ULL) &&
                    ((cp.tex_va & 63ULL) == 0ULL) &&
                    ((cp.buf_bytes_per_row & 63u) == 0u) &&
                    ((cp.tex_bytes_per_row & 63u) == 0u);
                const uint64_t cpp64 = static_cast<uint64_t>(finfo.bpp);
                const bool tex_64b_aligned =
                    ((cp.tex_va | static_cast<uint64_t>(cp.tex_bytes_per_row)) & 63ULL) == 0ULL;
                const bool buf_pixel_aligned =
                    (cpp64 > 0ULL) && ((cpp64 & (cpp64 - 1ULL)) == 0ULL) &&
                    (((cp.buf_va | static_cast<uint64_t>(cp.buf_bytes_per_row)) & (cpp64 - 1ULL)) == 0ULL);
                if (!a2d_aligned &&
                    (cp.tex_layout == A830_LAYOUT_TILED_6_3 ||
                     cp.tex_layout == A830_LAYOUT_UBWC_4 ||
                     (cp.tex_layout == A830_LAYOUT_LINEAR && tex_64b_aligned && buf_pixel_aligned))) {
                    if (!tex_64b_aligned) {
                        return fail_at(A830_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, opcode, "b2t t63 tex align");
                    }
                    const A830EmitStatus ust = flush_uche_before_a2d(ctx);
                    if (ust != A830_EMIT_OK) return fail_at(ust, __FILE__, __LINE__, ci, opcode, "b2t row uche sync");
                    const uint32_t is_tiled = (cp.tex_layout == A830_LAYOUT_TILED_6_3 || cp.tex_layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
                    for (uint32_t row = 0u; row < tx_copy_h; ++row) {
                        const uint64_t row_va_base = cp.buf_va + static_cast<uint64_t>(row) * static_cast<uint64_t>(cp.buf_bytes_per_row);
                        const bool is_last_row = (row + 1u == tx_copy_h);
                        uint32_t done = 0u;
                        while (done < tx_copy_w) {
                            const uint64_t va = row_va_base + static_cast<uint64_t>(done) * cpp64;
                            if ((va & (cpp64 - 1ULL)) != 0ULL) {
                                return fail_at(A830_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, opcode, "b2t row va align");
                            }
                            const uint64_t aligned_va = va & ~63ULL;
                            const uint32_t x = static_cast<uint32_t>((va & 63ULL) / cpp64);
                            const bool to_tex = (opcode == A830_CMD_BLIT_COPY_BUFFER_TO_TEXTURE);
                            const uint32_t tex_x = tx_origin_x + done;
                            uint32_t seg_w = tx_copy_w - done;
                            if (seg_w > 16384u - x) seg_w = 16384u - x;
                            if (to_tex) {
                                if (tex_x >= 16384u) {
                                    return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "b2t dst x14 overflow");
                                }
                                if (seg_w > 16384u - tex_x) seg_w = 16384u - tex_x;
                            }
                            if (seg_w == 0u) {
                                return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "b2t zero segment");
                            }
                            if (ensure_room_or_split(ctx, 112u, 2u) != A830_EMIT_OK) {
                                return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "b2t row budget");
                            }
                            const uint32_t buf_pitch = static_cast<uint32_t>(
                                (((static_cast<uint64_t>(x + seg_w) * cpp64) + 63ULL) & ~63ULL));
                            a830_bo_t rbbo{}, rtbo{};
                            rbbo.handle = 1ULL; rbbo.iova = aligned_va;
                            rtbo.handle = 2ULL; rtbo.iova = cp.tex_va; rtbo.size = cp.tex_size_bytes;
                            a830_surface_desc_t rbs{}, rts{};
                            rbs.bo = &rbbo; rbs.width = x + seg_w; rbs.height = 1u; rbs.stride_bytes = buf_pitch; rbs.format = pf; rbs.sample_count = 1u;
                            rts.bo = &rtbo; rts.width = tx_tex_w; rts.height = tx_tex_h; rts.stride_bytes = cp.tex_bytes_per_row; rts.format = pf; rts.sample_count = 1u; rts.tiled = is_tiled;
                            if (cp.tex_layout == A830_LAYOUT_UBWC_4 && !populate_surface_ubwc_fields(cp.pixel_format, cp.tex_layout, &rts)) {
                                return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "b2t row UBWC invalid");
                            }
                            a830_rect_t rbr{x, 0u, seg_w, 1u};
                            a830_rect_t rtr{tex_x, tx_origin_y + row, seg_w, 1u};
                            const bool row_sync = (cp.tex_layout == A830_LAYOUT_UBWC_4) ||
                                                 (is_last_row && (done + seg_w == tx_copy_w));
                            const a830_status_t rst2 = to_tex
                                ? a830_pm4_emit_blit_2d_surfaces_ex(&ctx.stream, &rbs, &rbr, &rts, &rtr, false, row_sync)
                                : a830_pm4_emit_blit_2d_surfaces_ex(&ctx.stream, &rts, &rtr, &rbs, &rbr, false, row_sync);
                            if (rst2 != A830_OK) return fail_at(map_a830_status(rst2), __FILE__, __LINE__, ci, opcode, "b2t row blit");
                            done += seg_w;
                        }
                    }
                    ctx.ccu_or_a2d_dirty = true;
                    ctx.ccu_color_dirty = true;
                    ctx.a2d_uche_sync_needed = true;
                    ctx.has_gpu_writes = true;
                    ctx.in_compute_mode = false;
                    reset_barrier_satisfied(ctx);
                    break;
                }
                if (!a2d_aligned && cp.tex_layout == A830_LAYOUT_LINEAR) {
                    const uint64_t row_bytes = static_cast<uint64_t>(tx_copy_w) * finfo.bpp;
                    const uint64_t tex_x_off = static_cast<uint64_t>(tx_origin_x) * finfo.bpp;
                    if (((row_bytes | cp.buf_va | cp.tex_va | tex_x_off | cp.buf_bytes_per_row | cp.tex_bytes_per_row) & 3ULL) != 0ULL) {
                        return fail_at(A830_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, opcode, "b2t row align");
                    }
                    for (uint32_t row = 0u; row < tx_copy_h; ++row) {
                        const uint64_t b_row = cp.buf_va + static_cast<uint64_t>(row) * cp.buf_bytes_per_row;
                        const uint64_t t_row = cp.tex_va + static_cast<uint64_t>(tx_origin_y + row) * cp.tex_bytes_per_row + tex_x_off;
                        const A830EmitStatus rst = (opcode == A830_CMD_BLIT_COPY_BUFFER_TO_TEXTURE)
                            ? emit_mem_copy_ctx(ctx, b_row, t_row, row_bytes)
                            : emit_mem_copy_ctx(ctx, t_row, b_row, row_bytes);
                        if (rst != A830_EMIT_OK) return fail_at(rst, __FILE__, __LINE__, ci, opcode, "b2t linear row");
                    }
                    reset_barrier_satisfied(ctx);
                    break;
                }
                {
                    const A830EmitStatus ust = flush_uche_before_a2d(ctx);
                    if (ust != A830_EMIT_OK) return fail_at(ust, __FILE__, __LINE__, ci, opcode, "b2t uche sync");
                }
                if (ensure_room_or_split(ctx, 112u, 2u) != A830_EMIT_OK) {
                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "b2t budget");
                }
                a830_bo_t bbo{}, tbo{};
                bbo.handle = 1ULL; bbo.iova = cp.buf_va;
                tbo.handle = 2ULL; tbo.iova = cp.tex_va; tbo.size = cp.tex_size_bytes;
                a830_surface_desc_t bs{}, ts{};
                bs.bo = &bbo; bs.width = tx_copy_w; bs.height = tx_copy_h; bs.stride_bytes = cp.buf_bytes_per_row; bs.format = pf; bs.sample_count = 1u;
                ts.bo = &tbo; ts.width = tx_tex_w; ts.height = tx_tex_h; ts.stride_bytes = cp.tex_bytes_per_row; ts.format = pf; ts.sample_count = 1u; ts.tiled = (cp.tex_layout == A830_LAYOUT_TILED_6_3 || cp.tex_layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
                if (cp.tex_layout == A830_LAYOUT_UBWC_4 && !populate_surface_ubwc_fields(cp.pixel_format, cp.tex_layout, &ts)) {
                    return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "b2t UBWC invalid");
                }
                const bool to_tex_aligned = (opcode == A830_CMD_BLIT_COPY_BUFFER_TO_TEXTURE);
                const bool texCanOffsetFold = (cp.tex_layout == A830_LAYOUT_LINEAR && !ts.tiled && ts.ubwc == 0u);
                a830_status_t st = A830_OK;
                uint32_t x_done = 0u;
                while (x_done < tx_copy_w) {
                    const uint64_t seg_buf_va = cp.buf_va + static_cast<uint64_t>(x_done) * cpp64;
                    const uint64_t aligned_va = seg_buf_va & ~63ULL;
                    const uint32_t buf_x = static_cast<uint32_t>((seg_buf_va & 63ULL) / cpp64);
                    const uint32_t raw_tex_x = tx_origin_x + x_done;
                    uint32_t tex_rect_x = raw_tex_x;
                    uint64_t tex_off_delta = 0ULL;
                    uint32_t seg_w = tx_copy_w - x_done;
                    if (to_tex_aligned) {
                        if (raw_tex_x >= 16384u) {
                            if (!texCanOffsetFold) {
                                return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "b2t tiled dst x >= 16384");
                            }
                            const uint32_t fold_px = (cpp64 <= 4096ULL) ? (4096u / static_cast<uint32_t>(cpp64)) : 1u;
                            const uint32_t folded_tex_x = fold_px ? (raw_tex_x / fold_px) * fold_px : 0u;
                            tex_off_delta = static_cast<uint64_t>(folded_tex_x) * cpp64;
                            tex_rect_x = raw_tex_x - folded_tex_x;
                        }
                        if (tex_rect_x >= 16384u) {
                            return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "b2t dst x14 overflow");
                        }
                        if (seg_w > 16384u - tex_rect_x) seg_w = 16384u - tex_rect_x;
                    } else if (seg_w > 16384u - buf_x) {
                        seg_w = 16384u - buf_x;
                    }
                    if (seg_w == 0u) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "b2t zero segment");
                    }
                    if (ensure_room_or_split(ctx, 112u, 2u) != A830_EMIT_OK) {
                        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "b2t split budget");
                    }
                    bbo.iova = aligned_va;
                    bs.width = buf_x + seg_w;
                    a830_surface_desc_t ts_seg = ts;
                    if (tex_off_delta != 0ULL) {
                        ts_seg.offset = ts.offset + tex_off_delta;
                        ts_seg.width = tex_rect_x + seg_w;
                        ts_seg.height = tx_origin_y + tx_copy_h;
                    }
                    a830_rect_t br{buf_x, 0u, seg_w, tx_copy_h};
                    a830_rect_t tr{tex_rect_x, tx_origin_y, seg_w, tx_copy_h};
                    st = to_tex_aligned
                        ? a830_pm4_emit_blit_2d_surfaces(&ctx.stream, &bs, &br, &ts_seg, &tr, false)
                        : a830_pm4_emit_blit_2d_surfaces(&ctx.stream, &ts, &tr, &bs, &br, false);
                    if (st != A830_OK) break;
                    x_done += seg_w;
                }
                if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, opcode, "b2t/t2b");
                ctx.ccu_or_a2d_dirty = true;
                ctx.ccu_color_dirty = true;
                ctx.a2d_uche_sync_needed = true;
                ctx.has_gpu_writes = true;
                ctx.in_compute_mode = false;
                reset_barrier_satisfied(ctx);
                break;
            }
            case A830_CMD_BLIT_GENERATE_MIPMAPS: {
                if (ctx.sysmem_end_flush_deferred) {
                    const A830EmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
                    if (dfst != A830_EMIT_OK) return fail_at(dfst, __FILE__, __LINE__, ci, opcode, "defer sysmem flush");
                }
                ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_BLIT;
                A830MipmapGenPayload mp_tmp{};
                const A830MipmapGenPayload *mp_ptr = src.load_mip_gen(ci, mp_tmp);
                if constexpr (!CmdSource::kTyped) {
                    if (!mp_ptr) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, opcode, "short mip");
                    }
                }
                const A830MipmapGenPayload &mp = *mp_ptr;
                if (mp.layout != A830_LAYOUT_LINEAR || mp.mip_levels < 2u || mp.mip_levels > A830_MAX_MIP_LEVELS) {
                    return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "mipgen layout");
                }
                a830_pixel_format_t pf{};
                if (!map_nm_to_a830_pixel_format(mp.pixel_format, &pf)) {
                    return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "mipgen fmt");
                }
                A830LinearMipLayout ml{};
                const A830EmitStatus lst = a830_compute_linear_mip_layout_ex(
                    mp.width0, mp.height0, mp.pixel_format, mp.mip_levels,
                    mp.array_layers ? mp.array_layers : 1u, mp.pitch0, &ml);
                if (lst != A830_EMIT_OK) return fail_at(lst, __FILE__, __LINE__, ci, opcode, "mipgen layout calc");
                {
                    const A830EmitStatus ust = flush_uche_before_a2d(ctx);
                    if (ust != A830_EMIT_OK) return fail_at(ust, __FILE__, __LINE__, ci, opcode, "mipgen uche sync");
                }
                const uint32_t layers = mp.array_layers ? mp.array_layers : 1u;
                const uint64_t layer_stride = mp.layer_size_bytes ? mp.layer_size_bytes : ml.layer_size_bytes;
                for (uint32_t layer = 0u; layer < layers; ++layer) {
                    uint32_t sw = mp.width0;
                    uint32_t sh = mp.height0;
                    for (uint32_t lvl = 0u; lvl + 1u < mp.mip_levels; ++lvl) {
                        const uint32_t dw = (sw > 1u) ? (sw >> 1u) : 1u;
                        const uint32_t dh = (sh > 1u) ? (sh >> 1u) : 1u;
                        if (ensure_room_or_split(ctx, 128u, 1u) != A830_EMIT_OK) {
                            return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "mipgen budget");
                        }
                        a830_bo_t sbo{}, dbo{};
                        sbo.handle = 1ULL; sbo.iova = mp.base_va + layer * layer_stride + ml.level_offset[lvl];
                        dbo.handle = 2ULL; dbo.iova = mp.base_va + layer * layer_stride + ml.level_offset[lvl + 1u];
                        a830_surface_desc_t ss{}, ds{};
                        ss.bo = &sbo; ss.width = sw; ss.height = sh; ss.stride_bytes = ml.level_pitch[lvl]; ss.format = pf; ss.sample_count = 1u;
                        ds.bo = &dbo; ds.width = dw; ds.height = dh; ds.stride_bytes = ml.level_pitch[lvl + 1u]; ds.format = pf; ds.sample_count = 1u;
                        a830_rect_t sr{0u, 0u, sw, sh};
                        a830_rect_t dr{0u, 0u, dw, dh};
                        const a830_status_t bst = a830_pm4_emit_blit_2d_surfaces(&ctx.stream, &ss, &sr, &ds, &dr, true);
                        if (bst != A830_OK) return fail_at(map_a830_status(bst), __FILE__, __LINE__, ci, opcode, "mipgen blit");
                        const a830_status_t bar_st = a830_pm4_emit_gmem_sysmem_barrier(&ctx.stream, false, true, false, true);
                        if (bar_st != A830_OK) return fail_at(map_a830_status(bar_st), __FILE__, __LINE__, ci, opcode, "mipgen barrier");
                        sw = dw;
                        sh = dh;
                    }
                }
                ctx.ccu_or_a2d_dirty = true;
                ctx.ccu_color_dirty = true;
                ctx.a2d_uche_sync_needed = true;
                ctx.has_gpu_writes = true;
                ctx.in_compute_mode = false;
                reset_barrier_satisfied(ctx);
                break;
            }
            case A830_CMD_BARRIER: {
                A830CommandRecord bar{};
                bar.opcode = A830_CMD_BARRIER;
                uint32_t bflags = 0u, res_hints = 0u;
                src.get_barrier(ci, bflags, bar.pass_id, bar.inline_args[0], bar.inline_args[1], res_hints);
                bar.flags = static_cast<uint16_t>(bflags);
                bar.inline_args[2] = res_hints;
                const A830EmitStatus bst = emitMainBarrier(bar, ci);
                if (bst != A830_EMIT_OK) return bst;
                break;
            }
            case A830_CMD_WRITE_TIMESTAMP: {
                uint64_t dst_va = 0ULL, unused_val = 0ULL;
                src.get_fence_or_ts(ci, dst_va, unused_val);
                if (dst_va == 0ULL || (dst_va & 7ULL) != 0ULL) {
                    return fail_at(A830_EMIT_ERR_INVALID_ALIGNMENT, __FILE__, __LINE__, ci, opcode, "ts align");
                }
                if (ensure_room_or_split(ctx, 16u, 1u) != A830_EMIT_OK) {
                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "ts budget");
                }
                const uint32_t pkt[3] = {
                    (PM4_A830_REG_CP_ALWAYS_ON_COUNTER & 0x3FFFFu) | (2u << 18u) | (1u << 30u),
                    static_cast<uint32_t>(dst_va & 0xFFFFFFFFULL),
                    static_cast<uint32_t>(dst_va >> 32u)
                };
                const a830_status_t st = a830_pm4_emit_pkt7(&ctx.stream, PM4_A830_PKT_CP_REG_TO_MEM, pkt, 3u);
                if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, opcode, "timestamp");
                ctx.cp_mem_write_dirty = true;
                break;
            }
            case A830_CMD_SIGNAL_FENCE:
            case A830_CMD_WAIT_FENCE:
            case A830_CMD_PRESENT_SCANOUT: {
                if (ensure_room_or_split(ctx, 40u, 1u) != A830_EMIT_OK) {
                    return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, opcode, "fence/present budget");
                }
                ctx.cur_seg_flags |= A830_IB_SEG_HAS_POST_BARRIER;
                ctx.in_compute_mode = false;
                ctx.a2d_uche_sync_needed = false;
                uint64_t ev_va = 0ULL, ev_val = 0ULL;
                src.get_fence_or_ts(ci, ev_va, ev_val);
                if (opcode == A830_CMD_WAIT_FENCE && ev_va != 0ULL) {
                    if (ev_val > 0xFFFFFFFFULL) {
                        return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, ci, opcode, "wait_reg_mem >32b");
                    }
                    const uint32_t wrm[6] = {
                        5u | (1u << 4u),
                        static_cast<uint32_t>(ev_va & 0xFFFFFFFFULL),
                        static_cast<uint32_t>(ev_va >> 32u),
                        static_cast<uint32_t>(ev_val & 0xFFFFFFFFULL),
                        0xFFFFFFFFu,
                        20u,
                    };
                    const a830_status_t wst = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_REG_MEM, wrm, 6u);
                    if (wst != A830_OK) return fail_at(map_a830_status(wst), __FILE__, __LINE__, ci, opcode, "wait_reg_mem");
                }
                const a830_status_t st = a830_pm4_emit_gmem_sysmem_barrier(
                    &ctx.stream, false, true, true, true);
                if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, opcode, "fence/present");
                if (opcode == A830_CMD_SIGNAL_FENCE && ev_va != 0ULL) {
                    const uint32_t mw[4] = {
                        static_cast<uint32_t>(ev_va & 0xFFFFFFFFULL),
                        static_cast<uint32_t>(ev_va >> 32u),
                        static_cast<uint32_t>(ev_val & 0xFFFFFFFFULL),
                        static_cast<uint32_t>(ev_val >> 32u),
                    };
                    const a830_status_t mst = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_MEM_WRITE, mw, 4u);
                    if (mst != A830_OK) return fail_at(map_a830_status(mst), __FILE__, __LINE__, ci, opcode, "sig_mw");
                    const a830_status_t wst = a830_pm4_emit_pkt7(&ctx.stream, A830_CP_WAIT_MEM_WRITES, nullptr, 0u);
                    if (wst != A830_OK) return fail_at(map_a830_status(wst), __FILE__, __LINE__, ci, opcode, "sig_wmw");
                }
                break;
            }
            case A830_CMD_SET_GRAPHICS_CONSTANTS:
            case A830_CMD_SET_SHADER_UBO: {
                if constexpr (!CmdSource::kTyped) {
                    const A830CommandRecord &cmd = src.commands[ci];
                    const uint8_t *payload_base = src.payload_base;
                    if (static_cast<uint32_t>(cmd.inline_args[0]) != 5u) {
                        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, ci, cmd.opcode, "gfx outside pass");
                    }
                    ctx.cur_seg_flags |= A830_IB_SEG_CONTAINS_COMPUTE;
                    const bool is_const = (cmd.opcode == A830_CMD_SET_GRAPHICS_CONSTANTS);
                    const bool is_ind = is_const &&
                        (cmd.payload_bytes == 0u && cmd.inline_args[2] != 0ULL && cmd.inline_args[3] != 0ULL);
                    const uint32_t need_dw = is_const
                        ? (is_ind ? 16u : (16u + ((cmd.payload_bytes + 15u) / 16u) * 4u))
                        : 16u;
                    if (ensure_room_or_split_cs(need_dw, 1u, ci) != A830_EMIT_OK) {
                        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "cs const budget");
                    }
                    if (cur_cs.valid) {
                        const A830EmitStatus fst = flush_cs_pipeline_and_pending();
                        if (fst != A830_EMIT_OK) {
                            return fail_at(fst, __FILE__, __LINE__, ci, cmd.opcode, "cs const flush");
                        }
                        const a830_status_t st = is_const
                            ? (is_ind
                                ? emit_load_state6_constants_indirect(
                                      &ctx.stream, 5u, static_cast<uint32_t>(cmd.inline_args[1]),
                                      cmd.inline_args[2], static_cast<uint32_t>(cmd.inline_args[3]))
                                : emit_load_state6_constants(
                                      &ctx.stream, 5u, static_cast<uint32_t>(cmd.inline_args[1]),
                                      payload_base + cmd.payload_offset, cmd.payload_bytes))
                            : emit_load_state6_ubo(&ctx.stream, 5u, static_cast<uint32_t>(cmd.inline_args[1]),
                                                   cmd.inline_args[2], cmd.inline_args[3]);
                        if (st != A830_OK) return fail_at(map_a830_status(st), __FILE__, __LINE__, ci, cmd.opcode, "cs const/ubo");
                    } else if (is_const) {
                        if (cur_cs.pending_consts_count >= A830ComputeState::kMaxPendingConst) {
                            return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "cs pending const cap");
                        }
                        cur_cs.pending_consts[cur_cs.pending_consts_count++] = A830ComputeState::PendingConst{
                            static_cast<uint32_t>(cmd.inline_args[1]),
                            is_ind,
                            cmd.inline_args[2],
                            static_cast<uint32_t>(cmd.inline_args[3]),
                            cmd.payload_offset,
                            cmd.payload_bytes,
                        };
                    } else {
                        if (cur_cs.pending_ubos_count >= A830ComputeState::kMaxPendingUbo) {
                            return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, ci, cmd.opcode, "cs pending ubo cap");
                        }
                        cur_cs.pending_ubos[cur_cs.pending_ubos_count++] = A830ComputeState::PendingUbo{
                            static_cast<uint32_t>(cmd.inline_args[1]),
                            cmd.inline_args[2],
                            cmd.inline_args[3],
                        };
                    }
                } else {
#if defined(A830_PM4_HOST_TEST)
                    assert(false && "unexpected gfx const/ubo outside pass in kTyped");
#endif
                }
                break;
            }
            default:
                if constexpr (!CmdSource::kTyped) {
                    return fail_at(A830_EMIT_ERR_INVALID_COMMAND_OPCODE, __FILE__, __LINE__, ci, opcode, "unknown opcode");
                }
                break;
        }
    }

    if (cur_cs.pending_bl_count != 0u) {
        const A830EmitStatus bl_st = flush_pending_bl_only();
        if (bl_st != A830_EMIT_OK) {
            return fail_at(bl_st, __FILE__, __LINE__, 0u, 0u, "final cs bl flush");
        }
    }

    if (ctx.sysmem_end_flush_deferred) {
        const A830EmitStatus dfst = flush_deferred_sysmem_if_needed(ctx);
        if (dfst != A830_EMIT_OK) {
            return fail_at(dfst, __FILE__, __LINE__, 0u, 0u, "final defer sysmem flush");
        }
    }

    const A830EmitStatus fl_st = flush_segment(ctx);
    if (fl_st != A830_EMIT_OK) {
        return fail_at(fl_st, __FILE__, __LINE__, 0u, 0u, "final flush/validate");
    }

    if (sink != nullptr) {
        if (out_segment_count) *out_segment_count = ctx.committed_ib1_segs;
        return A830_EMIT_OK;
    }

    if (borrowed) {
        std::swap(t_borrowed_words, ctx.words);
        std::swap(t_borrowed_segs, ctx.segments);
        std::swap(t_borrowed_bos, ctx.bo_refs);
        std::swap(t_borrowed_relocs, ctx.relocs);
        std::swap(t_borrowed_fences, ctx.fences);
        std::swap(t_borrowed_ib2_words, ctx.ib2_words);
        std::swap(t_borrowed_ib2_patches, ctx.ib2_patches);
        t_borrowed_active = true;
        out_result->words = t_borrowed_words.empty() ? nullptr : t_borrowed_words.data();
        out_result->word_count = static_cast<uint32_t>(t_borrowed_words.size());
        out_result->segments = t_borrowed_segs.empty() ? nullptr : t_borrowed_segs.data();
        out_result->segment_count = static_cast<uint32_t>(t_borrowed_segs.size());
        out_result->bo_refs = t_borrowed_bos.empty() ? nullptr : t_borrowed_bos.data();
        out_result->bo_ref_count = static_cast<uint32_t>(t_borrowed_bos.size());
        out_result->relocs = t_borrowed_relocs.empty() ? nullptr : t_borrowed_relocs.data();
        out_result->reloc_count = static_cast<uint32_t>(t_borrowed_relocs.size());
        out_result->fences = t_borrowed_fences.empty() ? nullptr : t_borrowed_fences.data();
        out_result->fence_count = static_cast<uint32_t>(t_borrowed_fences.size());
        out_result->ib2_words = t_borrowed_ib2_words.empty() ? nullptr : t_borrowed_ib2_words.data();
        out_result->ib2_word_count = static_cast<uint32_t>(t_borrowed_ib2_words.size());
        out_result->ib2_patches = t_borrowed_ib2_patches.empty() ? nullptr : t_borrowed_ib2_patches.data();
        out_result->ib2_patch_count = static_cast<uint32_t>(t_borrowed_ib2_patches.size());
        return A830_EMIT_OK;
    }

    auto alloc_copy = [](const auto &vec, auto **out_ptr, uint32_t *out_cnt) -> bool {
        *out_cnt = static_cast<uint32_t>(vec.size());
        if (vec.empty()) {
            *out_ptr = nullptr;
            return true;
        }
        using Elem = typename std::decay<decltype(vec)>::type::value_type;
        void *mem = std::malloc(vec.size() * sizeof(Elem));
        if (!mem) return false;
        std::memcpy(mem, vec.data(), vec.size() * sizeof(Elem));
        *out_ptr = static_cast<Elem *>(mem);
        return true;
    };
    if (!alloc_copy(ctx.words, &out_result->words, &out_result->word_count) ||
        !alloc_copy(ctx.segments, &out_result->segments, &out_result->segment_count) ||
        !alloc_copy(ctx.bo_refs, &out_result->bo_refs, &out_result->bo_ref_count) ||
        !alloc_copy(ctx.relocs, &out_result->relocs, &out_result->reloc_count) ||
        !alloc_copy(ctx.fences, &out_result->fences, &out_result->fence_count) ||
        !alloc_copy(ctx.ib2_words, &out_result->ib2_words, &out_result->ib2_word_count) ||
        !alloc_copy(ctx.ib2_patches, &out_result->ib2_patches, &out_result->ib2_patch_count)) {
        std::free(out_result->words); std::free(out_result->segments);
        std::free(out_result->bo_refs); std::free(out_result->relocs);
        std::free(out_result->fences); std::free(out_result->ib2_words);
        std::free(out_result->ib2_patches);
        std::memset(out_result, 0, sizeof(*out_result));
        return A830_EMIT_ERR_OUT_OF_CAPACITY;
    }
    return A830_EMIT_OK;
}

static A830EmitStatus emit_records_core(const A830CommandBatchHeader &hdr,
                                        const A830CommandRecord *commands,
                                        const A830ResourceDescriptor *resources,
                                        const A830RelocEntry *,
                                        const A830FenceDependency *fences,
                                        const uint8_t *payload_base,
                                        const A830Pm4EmitConfig *config,
                                        bool borrowed,
                                        const A830Pm4OutputSink *sink,
                                        A830Pm4SegmentedResult *out_result,
                                        uint32_t *out_segment_count) {
    RecordBatchSource src{ commands, payload_base, resources, hdr.resource_count, hdr.command_count };
    return emit_batch_core_tpl(src, hdr.fence_count, fences, config, borrowed, sink, out_result, out_segment_count);
}

} // namespace

#if defined(A830_PM4_HOST_TEST)
/* fix15a host seams: re-resolve the cached switches after setenv(), and probe the pure tables. */
extern "C" void a830_test_reset_env_caches(void) {
    g_barrierWfiKept = -1;
}
extern "C" int a830_test_barrier_wfi_kept(void) { return barrier_wfi_kept() ? 1 : 0; }
extern "C" int a830_test_barrier_wfi_kept_from(const char *keep, const char *drop) {
    return a830_barrier_wfi_kept_from_env(keep, drop) ? 1 : 0;
}
#endif

extern "C" {

A830EmitStatus a830_pm4_emit_records_inprocess_borrowed(const A830CommandRecord *commands,
                                                         uint32_t command_count,
                                                         const uint8_t *payload,
                                                         size_t payload_bytes,
                                                         uint32_t batch_flags,
                                                         uint64_t expected_as_generation,
                                                         uint64_t batch_id,
                                                         const A830Pm4EmitConfig *config,
                                                         A830Pm4SegmentedResult *out_result) {
    t_fail = FailSiteState{};
    if (!out_result || (command_count > 0u && !commands) || (payload_bytes > 0u && !payload)) {
        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, 0u, 0u, "null records arg");
    }
    std::memset(out_result, 0, sizeof(*out_result));
    A830CommandBatchHeader hdr{};
    hdr.magic                    = A830_COMMAND_BATCH_MAGIC;
    hdr.abi_major                = A830_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor                = A830_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes             = static_cast<uint32_t>(sizeof(A830CommandBatchHeader));
    hdr.backend_kind             = A830_BACKEND_XNU_ADRENO;
    hdr.flags                    = batch_flags;
    hdr.address_space_generation = expected_as_generation;
    hdr.batch_id                 = batch_id;
    hdr.command_count            = command_count;
    hdr.commands_bytes           = command_count * static_cast<uint32_t>(sizeof(A830CommandRecord));
    hdr.payload_bytes            = static_cast<uint32_t>(payload_bytes);
    return emit_records_core(hdr, commands, nullptr, nullptr, nullptr, payload, config, true, nullptr, out_result, nullptr);
}

A830EmitStatus a830_pm4_emit_records_to_sink(
    const A830CommandRecord *cmds,
    uint32_t cmd_count,
    const uint8_t *payload_bytes,
    uint32_t payload_byte_count,
    uint32_t batch_flags,
    uint64_t batch_id,
    uint64_t address_space_generation,
    const A830Pm4EmitConfig *cfg,
    const A830Pm4OutputSink *sink,
    uint32_t *out_segment_count) {
    t_fail = FailSiteState{};
    if (out_segment_count) *out_segment_count = 0u;
    if (!sink || !sink->alloc_ib1 || !sink->commit_ib1 ||
        (sink->alloc_ib2 != nullptr && !sink->commit_ib2) ||
        (cmd_count > 0u && !cmds) || (payload_byte_count > 0u && !payload_bytes)) {
        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, 0u, 0u, "null sink arg");
    }
    A830CommandBatchHeader hdr{};
    hdr.magic                    = A830_COMMAND_BATCH_MAGIC;
    hdr.abi_major                = A830_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor                = A830_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes             = static_cast<uint32_t>(sizeof(A830CommandBatchHeader));
    hdr.backend_kind             = A830_BACKEND_XNU_ADRENO;
    hdr.flags                    = batch_flags;
    hdr.address_space_generation = address_space_generation;
    hdr.batch_id                 = batch_id;
    hdr.command_count            = cmd_count;
    hdr.commands_bytes           = cmd_count * static_cast<uint32_t>(sizeof(A830CommandRecord));
    hdr.payload_bytes            = payload_byte_count;
    return emit_records_core(hdr, cmds, nullptr, nullptr, nullptr, payload_bytes, cfg, false, sink, nullptr, out_segment_count);
}

A830EmitStatus a830_pm4_emit_fence_direct_to_sink(
    int is_wait,
    uint64_t event_iova,
    uint64_t value,
    const A830Pm4OutputSink *sink) {
    t_fail = FailSiteState{};
    if (!sink || !sink->alloc_ib1 || !sink->commit_ib1) {
        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, 0u, 0u, "null fence sink");
    }
    if (is_wait && event_iova != 0ULL && value > 0xFFFFFFFFULL) {
        return fail_at(A830_EMIT_ERR_UNSUPPORTED_FEATURE, __FILE__, __LINE__, 0u, A830_CMD_WAIT_FENCE, "wait_reg_mem >32b");
    }
    constexpr uint32_t kMaxFenceDw = 40u;
    uint32_t cap_dw = 0u;
    uint64_t ib1_iova = 0ULL;
    uint32_t *ptr = sink->alloc_ib1(sink->user_ctx, kMaxFenceDw, &cap_dw, &ib1_iova);
    if (!ptr || cap_dw < kMaxFenceDw) {
        if (ptr) (void)sink->commit_ib1(sink->user_ctx, ptr, ib1_iova, 0u, 0u);
        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, 0u,
                       is_wait ? A830_CMD_WAIT_FENCE : A830_CMD_SIGNAL_FENCE, "fence alloc");
    }
    a830_bo_t dummy_bo{};
    dummy_bo.handle = 1ULL;
    dummy_bo.iova = ib1_iova;
    dummy_bo.size = static_cast<uint64_t>(cap_dw) * 4ULL;
    a830_pm4_stream_t stream{};
    a830_pm4_init(&stream, ptr, cap_dw, &dummy_bo, ib1_iova);
    if (is_wait && event_iova != 0ULL) {
        const uint32_t wrm[6] = {
            5u | (1u << 4u),
            static_cast<uint32_t>(event_iova & 0xFFFFFFFFULL),
            static_cast<uint32_t>(event_iova >> 32u),
            static_cast<uint32_t>(value & 0xFFFFFFFFULL),
            0xFFFFFFFFu,
            20u,
        };
        const a830_status_t wst = a830_pm4_emit_pkt7(&stream, A830_CP_WAIT_REG_MEM, wrm, 6u);
        if (wst != A830_OK) {
            (void)sink->commit_ib1(sink->user_ctx, ptr, ib1_iova, 0u, 0u);
            return fail_at(map_a830_status(wst), __FILE__, __LINE__, 0u, A830_CMD_WAIT_FENCE, "wait_reg_mem");
        }
    }
    const a830_status_t st = a830_pm4_emit_gmem_sysmem_barrier(&stream, false, true, true, true);
    if (st != A830_OK) {
        (void)sink->commit_ib1(sink->user_ctx, ptr, ib1_iova, 0u, 0u);
        return fail_at(map_a830_status(st), __FILE__, __LINE__, 0u,
                       is_wait ? A830_CMD_WAIT_FENCE : A830_CMD_SIGNAL_FENCE, "fence barrier");
    }
    if (!is_wait && event_iova != 0ULL) {
        const uint32_t mw[4] = {
            static_cast<uint32_t>(event_iova & 0xFFFFFFFFULL),
            static_cast<uint32_t>(event_iova >> 32u),
            static_cast<uint32_t>(value & 0xFFFFFFFFULL),
            static_cast<uint32_t>(value >> 32u),
        };
        const a830_status_t mst = a830_pm4_emit_pkt7(&stream, A830_CP_MEM_WRITE, mw, 4u);
        if (mst != A830_OK) {
            (void)sink->commit_ib1(sink->user_ctx, ptr, ib1_iova, 0u, 0u);
            return fail_at(map_a830_status(mst), __FILE__, __LINE__, 0u, A830_CMD_SIGNAL_FENCE, "sig_mw");
        }
        const a830_status_t wst = a830_pm4_emit_pkt7(&stream, A830_CP_WAIT_MEM_WRITES, nullptr, 0u);
        if (wst != A830_OK) {
            (void)sink->commit_ib1(sink->user_ctx, ptr, ib1_iova, 0u, 0u);
            return fail_at(map_a830_status(wst), __FILE__, __LINE__, 0u, A830_CMD_SIGNAL_FENCE, "sig_wmw");
        }
    }
#if defined(A830_PM4_HOST_TEST)
    uint32_t pkt_cnt = 0u;
    const a830_status_t vst = a830_pm4_validate(stream.words, stream.word_count, &pkt_cnt);
    if (vst != A830_OK) {
        (void)sink->commit_ib1(sink->user_ctx, ptr, ib1_iova, 0u, 0u);
        return fail_at(map_a830_status(vst), __FILE__, __LINE__, 0u,
                       is_wait ? A830_CMD_WAIT_FENCE : A830_CMD_SIGNAL_FENCE, "fence validate");
    }
#endif
    const uint32_t seg_flags = A830_IB_SEG_REQUIRES_STATE_RESTORE | A830_IB_SEG_HAS_POST_BARRIER;
    if (sink->commit_ib1(sink->user_ctx, ptr, ib1_iova, stream.word_count, seg_flags) != 0) {
        return fail_at(A830_EMIT_ERR_OUT_OF_CAPACITY, __FILE__, __LINE__, 0u,
                       is_wait ? A830_CMD_WAIT_FENCE : A830_CMD_SIGNAL_FENCE, "fence commit");
    }
    return A830_EMIT_OK;
}

void a830_pm4_release_borrowed(void) {
    if (!t_borrowed_active) return;
    t_borrowed_active = false;
    t_borrowed_words.clear();
    if (t_borrowed_words.capacity() > kBorrowedMaxRetainedU32) {
        std::vector<uint32_t> shrunk;
        shrunk.reserve(kInitialScratchDwords);
        t_borrowed_words.swap(shrunk);
    }
    if (t_emit_ctx.scratch.capacity() > kBorrowedMaxRetainedU32) {
        std::vector<uint32_t> shrunk_s(kInitialScratchDwords);
        t_emit_ctx.scratch.swap(shrunk_s);
    }
    if (t_emit_ctx.gmem_ib2_body.capacity() > kBorrowedMaxRetainedU32) {
        std::vector<uint32_t> shrunk_ib2(kInitialScratchDwords);
        t_emit_ctx.gmem_ib2_body.swap(shrunk_ib2);
    }
    t_borrowed_segs.clear();
    t_borrowed_bos.clear();
    t_borrowed_relocs.clear();
    t_borrowed_fences.clear();
    t_borrowed_ib2_words.clear();
    if (t_borrowed_ib2_words.capacity() > kBorrowedMaxRetainedU32) {
        std::vector<uint32_t> shrunk2;
        shrunk2.reserve(kInitialScratchDwords);
        t_borrowed_ib2_words.swap(shrunk2);
    }
    t_borrowed_ib2_patches.clear();
}

const char *a830_pm4_last_error_detail(void) {
    return t_fail.detail;
}

int a830_pm4_take_last_failure(char *site, uint32_t cap, uint32_t *out_ci, uint32_t *out_op) {
    if (!t_fail.file && t_fail.detail[0] == '\0') {
        return 0;
    }
    if (site && cap > 0u) {
        const char *base = t_fail.file ? t_fail.file : "<unknown>";
        if (const char *slash = std::strrchr(base, '/')) base = slash + 1;
        std::snprintf(site, static_cast<size_t>(cap), "%s:%d (%s)", base, t_fail.line, t_fail.detail);
    }
    if (out_ci) *out_ci = t_fail.cmd_index;
    if (out_op) *out_op = t_fail.opcode;
    t_fail = FailSiteState{};
    return 1;
}

A830EmitStatus a830_pm4_compile_pso_draw_state(
    const A830RenderPipelinePayload *pl,
    const A830RenderPipelineMrtExtPayload *mrt_ext,
    const A830RenderPipelineLinkageExtPayload *link_ext,
    const A830RenderPipelineExt2Payload *ext2,
    uint32_t *out_words, uint32_t out_capacity_words, uint32_t *out_word_count) {
    if (!pl || !out_words || !out_word_count) return A830_EMIT_ERR_INVALID_ARGUMENT;
    /* Gen8 invariant: NEVER put SP_UPDATE_CNTL, SP_*_CONST_CONFIG, or SP_*_CONFIG inside
     * CP_SET_DRAW_STATE group 0 — CP executes group 0 lazily at CP_DRAW_* time AFTER per-draw
     * CP_LOAD_STATE6 constants/UBOs, so SP_UPDATE_CNTL inside SDS would wipe uploaded constants!
     * Bake the FULL immutable PSO register block (SP VS/FS shaders + PVT_MEM + VPC/SP/PC/GRAS/RB
     * linkage + MRT output mapping) via the exact shared a830_pm4_emit_pso_immutable_a830 helper. */
    a830_ir3_shader_t vs{}, fs{};
    fill_shader_from_render_payload(*pl, ext2, &vs, &fs);

    auto sanitize_regid = [](uint32_t r) -> uint32_t { return (r <= 0xFFu) ? r : 0xFCu; };
    auto sanitize_out_regid = [](uint32_t r) -> uint32_t {
        return (r <= 0x1FFu && (r & 0xFFu) != 0xFCu) ? (r & 0xFFu) : 0xFCu;
    };
    auto valid_regid = [](uint32_t r) -> bool { return r != 0xFCu && r <= 0xFFu; };
    auto sanitize_loc = [](uint32_t loc) -> uint32_t { return (loc <= 0xFFu) ? loc : 255u; };

    a830_pm4_cabi_draw_state_t t{};
    t.has_cabi_linkage = (link_ext != nullptr) ? 1u : 0u;
    t.has_cabi_mrt     = (mrt_ext != nullptr) ? 1u : 0u;
    t.has_cabi_pvtmem  = (ext2 != nullptr) ? 1u : 0u;

    const uint32_t eff_vs_out = pl->vs_out_count ? pl->vs_out_count : 1u;
    const uint32_t min_sp_out = (eff_vs_out + 1u) / 2u;
    const uint32_t min_sp_dst = (eff_vs_out + 3u) / 4u;
    t.vs_out_count = eff_vs_out;
    if (link_ext) {
        t.sp_out_reg_count = (link_ext->sp_out_reg_count >= min_sp_out &&
                              link_ext->sp_out_reg_count <= 16u)
                                 ? link_ext->sp_out_reg_count
                                 : std::min<uint32_t>(min_sp_out, 16u);
        t.sp_vpc_dst_count = (link_ext->sp_vpc_dst_count >= min_sp_dst &&
                              link_ext->sp_vpc_dst_count <= 8u)
                                 ? link_ext->sp_vpc_dst_count
                                 : std::min<uint32_t>(min_sp_dst, 8u);
        std::memcpy(t.vs_out_reg, link_ext->vs_out_reg, sizeof(t.vs_out_reg));
        std::memcpy(t.vs_vpc_dst, link_ext->vs_vpc_dst, sizeof(t.vs_vpc_dst));
        std::memcpy(t.vpc_interp_mode, link_ext->vpc_interp_mode, sizeof(t.vpc_interp_mode));
        std::memcpy(t.vpc_ps_repl_mode, link_ext->vpc_ps_repl_mode, sizeof(t.vpc_ps_repl_mode));
        std::memcpy(t.varmask, link_ext->varmask, sizeof(t.varmask));
        t.has_varmask = ((link_ext->flags & A830_LINK_FLAG_HAS_VARMASK) != 0u) ? 1u : 0u;
    } else {
        t.sp_out_reg_count = std::min<uint32_t>(min_sp_out, 4u);
        t.sp_vpc_dst_count = std::min<uint32_t>(min_sp_dst, 4u);
        for (uint32_t i = 0u; i < 4u; ++i) {
            t.vs_out_reg[i] = pl->vs_out_reg[i];
            t.vs_vpc_dst[i] = pl->vs_vpc_dst[i];
        }
    }

    t.vpc_stride       = pl->vpc_stride ? pl->vpc_stride : 4u;
    t.pos_loc          = sanitize_loc(pl->pos_loc);
    t.psize_loc        = sanitize_loc(pl->psize_loc);
    t.num_nonpos_var   = pl->num_nonpos_var;
    t.has_varyings     = (pl->num_nonpos_var > 0u) ? 1u : 0u;
    t.fill_mode        = pl->fill_mode;
    t.clip_mask        = ext2 ? (ext2->clip_mask & 0xFFu) : 0u;
    t.clip_dist_03_loc = ext2 ? sanitize_loc(ext2->clip_dist_03_loc) : 255u;
    t.clip_dist_47_loc = ext2 ? sanitize_loc(ext2->clip_dist_47_loc) : 255u;
    t.has_psize        = (ext2
                              ? (((ext2->ext2_flags & A830_EXT2_FLAG_HAS_PSIZE) != 0u) || t.psize_loc != 255u)
                              : (link_ext ? (t.psize_loc != 255u) : (t.psize_loc != 255u && t.psize_loc != 0u)))
                             ? 1u : 0u;

    t.ij_regid[0] = sanitize_regid(pl->ps_ij_persp_pixel_regid);
    for (uint32_t i = 1u; i < 7u; ++i) t.ij_regid[i] = 0xFCu;
    t.face_regid = 0xFCu;
    t.samp_id_regid = 0xFCu;
    t.smask_in_regid = 0xFCu;
    t.coord_xy_regid = 0xFCu;
    t.coord_zw_regid = 0xFCu;
    t.fs_stencilref_regid = 0xFCu;
    t.layer_loc = 255u;
    t.viewport_loc = 255u;
    t.primid_loc = 255u;
    t.viewid_loc = 255u;
    t.ps_sysval_regs = pl->ps_sysval_regs;

    if (link_ext) {
        for (uint32_t i = 0u; i < 7u; ++i) {
            t.ij_regid[i] = sanitize_regid(link_ext->fs_ij_regid[i]);
        }
        t.face_regid          = sanitize_regid(link_ext->fs_face_regid);
        t.samp_id_regid       = sanitize_regid(link_ext->fs_sample_id_regid);
        t.smask_in_regid      = sanitize_regid(link_ext->fs_sample_mask_in_regid);
        t.coord_xy_regid      = sanitize_regid(link_ext->fs_coord_xy_regid);
        t.coord_zw_regid      = sanitize_regid(link_ext->fs_coord_zw_regid);
        t.fs_stencilref_regid = sanitize_out_regid(link_ext->fs_stencilref_regid);
        t.fragcoord_compmask  = link_ext->fs_fragcoord_compmask & 0xFu;
        t.frag_face           = (((link_ext->flags & A830_LINK_FLAG_FRAG_FACE) != 0u) || valid_regid(t.face_regid)) ? 1u : 0u;
        t.sample_shading      = ((link_ext->flags & A830_LINK_FLAG_SAMPLE_SHADING) != 0u) ? 1u : 0u;
        t.post_depth_cov      = ((link_ext->flags & A830_LINK_FLAG_POST_DEPTH_COVERAGE) != 0u) ? 1u : 0u;
        t.need_pixlod         = ((link_ext->flags & A830_LINK_FLAG_NEED_PIXLOD) != 0u) ? 1u : 0u;
        t.need_full_quad      = ((link_ext->flags & A830_LINK_FLAG_NEED_FULL_QUAD) != 0u) ? 1u : 0u;
        t.fs_dual_src_blend   = ((link_ext->flags & A830_LINK_FLAG_DUAL_SRC_BLEND) != 0u) ? 1u : 0u;
        t.layer_loc           = sanitize_loc(link_ext->layer_loc);
        t.viewport_loc        = sanitize_loc(link_ext->viewport_loc);
        t.primid_loc          = sanitize_loc(link_ext->primid_loc);
        t.viewid_loc          = sanitize_loc(link_ext->viewid_loc);
        uint32_t sv = 0u;
        for (uint32_t i = 0u; i < 7u; ++i) {
            if (valid_regid(t.ij_regid[i])) sv += (i == 3u) ? 1u : 2u;
        }
        if (valid_regid(t.face_regid)) sv += 1u;
        if (valid_regid(t.samp_id_regid)) sv += 1u;
        if (valid_regid(t.smask_in_regid)) sv += 1u;
        if (valid_regid(t.coord_xy_regid)) sv += 2u;
        if (valid_regid(t.coord_zw_regid)) sv += 2u;
        t.ps_sysval_regs = sv;
    }

    if (mrt_ext) {
        const uint32_t eff_mrt_count = std::min<uint32_t>(mrt_ext->mrt_count, 8u);
        t.mrt_count      = eff_mrt_count;
        t.fs_depth_regid = sanitize_out_regid(mrt_ext->fs_depth_regid);
        t.fs_smask_regid = sanitize_out_regid(mrt_ext->fs_smask_regid);
        const uint32_t raw_const_mask = ext2 ? ext2->reserved0 : 0u;
        uint32_t out_mask = 0u;
        uint32_t out_const_mask = 0u;
        for (uint32_t i = 0u; i < 8u; ++i) {
            const uint32_t r_cm = (raw_const_mask >> (i * 4u)) & 0xFu;
            const bool slot_en = (i < eff_mrt_count) && (mrt_ext->mrts[i].pixel_format != A830_CB_FMT_NONE);
            const bool dual_src1 = (t.fs_dual_src_blend != 0u) && (i == 1u) && (eff_mrt_count >= 1u) &&
                                   (mrt_ext->mrts[0].pixel_format != A830_CB_FMT_NONE) &&
                                   (mrt_ext->mrts[1].ps_output_regid != 0xFCu || r_cm != 0u);
            const bool active = slot_en || dual_src1;
            const uint32_t out_r = active ? sanitize_out_regid(mrt_ext->mrts[i].ps_output_regid) : 0xFCu;
            t.frag_out_reg[i] = out_r | ((out_r != 0xFCu && mrt_ext->mrts[i].ps_output_half != 0u) ? (1u << 8u) : 0u);
            if (active && (out_r != 0xFCu || r_cm != 0u)) {
                out_mask |= (0xFu << (i * 4u));
            }
            if (active) {
                out_const_mask |= (r_cm << (i * 4u));
            }
        }
        t.out_mask       = out_mask;
        t.out_const_mask = out_const_mask;
    }

    if (ext2) {
        t.vs_pvtmem_va            = ext2->vs_pvtmem_va;
        t.vs_pvtmem_size_per_item = ext2->vs_pvtmem_size_per_item;
        t.vs_pvtmem_per_wave      = ((ext2->ext2_flags & A830_EXT2_FLAG_VS_PVT_PER_WAVE) != 0u) ? 1u : 0u;
        t.vs_pvtmem_total_size    = ext2->vs_pvtmem_total_size;
        t.fs_pvtmem_va            = ext2->fs_pvtmem_va;
        t.fs_pvtmem_size_per_item = ext2->fs_pvtmem_size_per_item;
        t.fs_pvtmem_per_wave      = ((ext2->ext2_flags & A830_EXT2_FLAG_FS_PVT_PER_WAVE) != 0u) ? 1u : 0u;
        t.fs_pvtmem_total_size    = ext2->fs_pvtmem_total_size;
    }

    uint32_t tmp[256]{};
    a830_bo_t bo{1ULL, UINT64_C(0x20000000), 1024u, nullptr, 0u, 0u, 0ULL};
    a830_pm4_stream_t st_s{};
    a830_pm4_init(&st_s, tmp, 256u, &bo, bo.iova);
    const a830_status_t est = a830_pm4_emit_pso_immutable_a830(
        &st_s, &vs, (pl->fs_va != 0ULL) ? &fs : nullptr, pl->vs_va, pl->fs_va, &t);
    if (est != A830_OK) return map_a830_status(est);
    *out_word_count = st_s.word_count;
    if (st_s.word_count > out_capacity_words) return A830_EMIT_ERR_OUT_OF_CAPACITY;
    std::memcpy(out_words, tmp, static_cast<size_t>(st_s.word_count) * sizeof(uint32_t));
    return A830_EMIT_OK;
}

void a830_pm4_get_flex_stats(A830Pm4FlexStats *out_stats) {
    if (!out_stats) return;
    std::memset(out_stats, 0, sizeof(*out_stats));
#ifdef A830_PM4_HOST_TEST
    out_stats->gmem = gFlexStats.gmem.load(std::memory_order_relaxed);
    out_stats->sysmem = gFlexStats.sysmem.load(std::memory_order_relaxed);
    out_stats->by_zero_draw = gFlexStats.by_zero_draw.load(std::memory_order_relaxed);
    out_stats->by_16x4 = gFlexStats.by_16x4.load(std::memory_order_relaxed);
    out_stats->by_small_rt = gFlexStats.by_small_rt.load(std::memory_order_relaxed);
    out_stats->by_load_low_draw = gFlexStats.by_load_low_draw.load(std::memory_order_relaxed);
    out_stats->by_max_bins = gFlexStats.by_max_bins.load(std::memory_order_relaxed);
    out_stats->by_replay_cap = gFlexStats.by_replay_cap.load(std::memory_order_relaxed);
    out_stats->by_ds_persist = gFlexStats.by_ds_persist.load(std::memory_order_relaxed);
    out_stats->by_plan_sysmem = gFlexStats.by_plan_sysmem.load(std::memory_order_relaxed);
    out_stats->by_ib_cap = gFlexStats.by_ib_cap.load(std::memory_order_relaxed);
    out_stats->by_plan_gmem = gFlexStats.by_plan_gmem.load(std::memory_order_relaxed);
#endif
}

void a830_pm4_reset_pass_emit_stats(void) {
#ifdef A830_PM4_HOST_TEST
    g_gmem_emitted.store(0ULL, std::memory_order_relaxed);
    g_sysmem_emitted.store(0ULL, std::memory_order_relaxed);
    g_msaa_gmem_emitted.store(0ULL, std::memory_order_relaxed);
    g_fb_gmem_kept.store(0ULL, std::memory_order_relaxed);
    g_fb_sysmem_demoted.store(0ULL, std::memory_order_relaxed);
    gFlexStats.gmem.store(0ULL, std::memory_order_relaxed);
    gFlexStats.sysmem.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_zero_draw.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_16x4.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_small_rt.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_load_low_draw.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_max_bins.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_replay_cap.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_ds_persist.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_plan_sysmem.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_ib_cap.store(0ULL, std::memory_order_relaxed);
    gFlexStats.by_plan_gmem.store(0ULL, std::memory_order_relaxed);
#endif
}

} // extern "C"

A830EmitStatus a830_pm4_emit_typed_batch_to_sink(
    const a830::pm4::A830TypedBatch &batch,
    uint32_t begin_cmd,
    uint32_t end_cmd,
    uint64_t address_space_generation,
    const A830Pm4EmitConfig *cfg,
    const A830Pm4OutputSink *sink,
    uint32_t *out_segment_count) {
    (void)address_space_generation;
    t_fail = FailSiteState{};
    if (out_segment_count) *out_segment_count = 0u;
    if (!sink || !sink->alloc_ib1 || !sink->commit_ib1 ||
        (sink->alloc_ib2 != nullptr && !sink->commit_ib2)) {
        return fail_at(A830_EMIT_ERR_INVALID_ARGUMENT, __FILE__, __LINE__, 0u, 0u, "null typed sink");
    }
    const uint32_t n = static_cast<uint32_t>(batch.commandCount());
    if (end_cmd > n) end_cmd = n;
    if (begin_cmd >= end_cmd) return A830_EMIT_OK;
    TypedBatchSource src{ &batch, begin_cmd, end_cmd };
    return emit_batch_core_tpl(src, 0u, nullptr, cfg, false, sink, nullptr, out_segment_count);
}
