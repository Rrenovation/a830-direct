/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Single source of truth for Adreno 830v2 direct-to-IB1 blit, surface/format
 * helpers, dirty-RT/UCHE barriers, and fence emission.
 */

#include "a830_pm4/a830_blit_ops.h"

#include "a830_pm4/descriptors_a830.h"
#include "a830_pm4/layout_a830.h"

#define A830_PM4_NO_ADRENO_ALIASES 1
#include "a830_pm4/a830_hw_regs.h"
#include "a830_pm4/pm4_a830_regs_ext.h"

#include <algorithm>
#include <cstring>

namespace {

static inline A830EmitStatus map_status(a830_status_t st) {
    switch (st) {
        case A830_OK:              return A830_EMIT_OK;
        case A830_ERR_CAPACITY:    return A830_EMIT_ERR_OUT_OF_CAPACITY;
        case A830_ERR_UNSUPPORTED: return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
        case A830_ERR_OOM:         return A830_EMIT_ERR_BOUNDS_OVERFLOW;
        case A830_ERR_INVALID_ARG:
        default:                   return A830_EMIT_ERR_INVALID_ARGUMENT;
    }
}

static a830_status_t emit_mem_write_u32_raw(a830_pm4_stream_t *stream,
                                            uint64_t dst_va,
                                            uint64_t size_bytes,
                                            uint32_t fill_dw) {
    const uint64_t total_dw = size_bytes / 4ULL;
    uint64_t written = 0ULL;
    uint32_t pkt[2 + 64]{};
    while (written < total_dw) {
        const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(total_dw - written, 64ULL));
        const uint64_t cur = dst_va + written * 4ULL;
        pkt[0] = static_cast<uint32_t>(cur & 0xFFFFFFFFULL);
        pkt[1] = static_cast<uint32_t>(cur >> 32u);
        for (uint32_t k = 0u; k < chunk; ++k) pkt[2u + k] = fill_dw;
        const a830_status_t st = a830_pm4_emit_pkt7(stream, A830_CP_MEM_WRITE, pkt, 2u + chunk);
        if (st != A830_OK) return st;
        written += chunk;
    }
    return A830_OK;
}

static A830EmitStatus flush_ccu_before_me_write(const A830DirectIb1Ops *ops) {
    const bool clean_c = (*ops->ccu_color_dirty != 0u);
    const bool clean_d = (*ops->ccu_depth_dirty != 0u);
    if (!clean_c && !clean_d) {
        return A830_EMIT_OK;
    }
    a830_pm4_stream_t *s = ops->ensure(ops->ctx, 24u);
    if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
    const a830_status_t bst = a830_pm4_emit_gmem_sysmem_barrier(s, false, clean_c, clean_d, false);
    if (bst != A830_OK) return map_status(bst);
    *ops->ccu_color_dirty = 0u;
    *ops->ccu_depth_dirty = 0u;
    *ops->sysmem_end_deferred = 0u;
    s->flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
    ops->commit(ops->ctx);
    return A830_EMIT_OK;
}

static A830EmitStatus emit_mem_copy_m2m_chunked(const A830DirectIb1Ops *ops,
                                                uint64_t src_va,
                                                uint64_t dst_va,
                                                uint64_t size_bytes) {
    if (size_bytes > 0ULL) {
        const A830EmitStatus fst = flush_ccu_before_me_write(ops);
        if (fst != A830_EMIT_OK) return fst;
    }
    uint64_t copied = 0ULL;
    while (copied < size_bytes) {
        a830_pm4_stream_t *s = ops->ensure(ops->ctx, 12u);
        if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
        const bool is_64 = (((src_va + copied) & 7ULL) == 0ULL) &&
                           (((dst_va + copied) & 7ULL) == 0ULL) &&
                           ((size_bytes - copied) >= 8ULL);
        const uint64_t step = is_64 ? 8ULL : 4ULL;
        const uint64_t d = dst_va + copied;
        const uint64_t src = src_va + copied;
        const uint32_t pkt[5] = {
            (is_64 ? (1u << 29u) : 0u) | ((copied == 0ULL) ? (1u << 30u) : 0u),
            static_cast<uint32_t>(d & 0xFFFFFFFFULL),
            static_cast<uint32_t>(d >> 32u),
            static_cast<uint32_t>(src & 0xFFFFFFFFULL),
            static_cast<uint32_t>(src >> 32u),
        };
        const a830_status_t st = a830_pm4_emit_pkt7(s, PM4_A830_PKT_CP_MEM_TO_MEM, pkt, 5u);
        if (st != A830_OK) return map_status(st);
        ops->commit(ops->ctx);
        *ops->uche_dirty = 1u;
        copied += step;
    }
    return A830_EMIT_OK;
}

} // namespace

extern "C" {

bool a830_map_nm_to_pixel_format(uint16_t a830_fmt, a830_pixel_format_t *out) {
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
        default:                                 return false;
    }
}

bool a830_resolve_b2t_format(uint16_t a830_fmt,
                             a830_pixel_format_t *out_pf,
                             uint32_t *out_bw,
                             uint32_t *out_bh,
                             uint32_t *out_block_bytes) {
    uint32_t bw = 1u, bh = 1u, bb = 0u;
    a830_pixel_format_t pf = A830_FMT_INVALID;
    switch (a830_fmt) {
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
        case A830_CB_FMT_R8_UNORM_SRGB:
        case A830_CB_FMT_STENCIL8:
            bw = 1u; bh = 1u; bb = 1u; pf = A830_FMT_R8_UINT; break;
        case A830_CB_FMT_RG8_UNORM_SRGB:
        case A830_CB_FMT_B5G6R5_UNORM:
        case A830_CB_FMT_A1BGR5_UNORM:
        case A830_CB_FMT_ABGR4_UNORM:
        case A830_CB_FMT_BGR5A1_UNORM:
        case A830_CB_FMT_DEPTH16_UNORM:
            bw = 1u; bh = 1u; bb = 2u; pf = A830_FMT_R16_UINT; break;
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

a830_pixel_format_t a830_alias_a2d_format(a830_pixel_format_t fmt) {
    switch (fmt) {
        case A830_FMT_DEPTH16_UNORM: return A830_FMT_R16_UINT;
        case A830_FMT_DEPTH32_FLOAT: return A830_FMT_R32_UINT;
        case A830_FMT_STENCIL8:      return A830_FMT_R8_UINT;
        case A830_FMT_R8_SNORM:      return A830_FMT_R8_UNORM;
        case A830_FMT_RG8_SNORM:     return A830_FMT_RG8_UNORM;
        case A830_FMT_RGBA8_SNORM:   return A830_FMT_RGBA8_UNORM;
        case A830_FMT_R16_SNORM:     return A830_FMT_R16_UNORM;
        case A830_FMT_RG16_SNORM:    return A830_FMT_RG16_UNORM;
        case A830_FMT_RGBA16_SNORM:  return A830_FMT_RGBA16_UNORM;
        default:                     return fmt;
    }
}

bool a830_populate_surface_ubwc(uint16_t a830_fmt,
                                uint16_t layout,
                                a830_surface_desc_t *surf) {
    if (layout != A830_LAYOUT_UBWC_4 || !surf->bo || surf->bo->iova == 0ULL) {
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

void a830_populate_surface_from_att(const A830RenderPassAttachmentDesc *att,
                                    uint32_t sample_count,
                                    a830_bo_t *out_bo,
                                    a830_surface_desc_t *out_surf) {
    std::memset(out_bo, 0, sizeof(*out_bo));
    std::memset(out_surf, 0, sizeof(*out_surf));
    out_bo->handle = (att->va != 0ULL) ? 1ULL : 0ULL;
    out_bo->iova = att->va;
    out_bo->size = att->size_bytes;

    a830_pixel_format_t pf =
        (att->pixel_format == A830_CB_FMT_NONE) ? A830_FMT_INVALID : A830_FMT_RGBA8_UNORM;
    (void)a830_map_nm_to_pixel_format(att->pixel_format, &pf);

    const bool is_ubwc = (att->layout == A830_LAYOUT_UBWC_4);
    const uint32_t tiled = (att->layout == A830_LAYOUT_TILED_6_3 || is_ubwc) ? 1u : 0u;

    out_surf->bo = (att->va != 0ULL) ? out_bo : nullptr;
    out_surf->offset = 0ULL;
    out_surf->width = att->width;
    out_surf->height = att->height;
    out_surf->depth = 1u;
    out_surf->stride_bytes = att->stride_bytes;
    out_surf->format = pf;
    out_surf->sample_count = sample_count ? sample_count : 1u;
    out_surf->mip_levels = 1u;
    out_surf->array_layers = 1u;
    out_surf->tiled = tiled;
    if (is_ubwc && out_surf->bo != nullptr) {
        (void)a830_populate_surface_ubwc(att->pixel_format, att->layout, out_surf);
    }
}

A830EmitStatus a830_direct_settle_sysmem_end(const A830DirectIb1Ops *ops) {
    if (*ops->sysmem_end_deferred == 0u) {
        return A830_EMIT_OK;
    }
    const bool clean_c = (*ops->ccu_color_dirty != 0u);
    const bool clean_d = (*ops->ccu_depth_dirty != 0u);
    const bool clean_u = (*ops->uche_dirty != 0u);
    a830_pm4_stream_t *s = ops->ensure(ops->ctx, 24u);
    if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
    if (*ops->sysmem_end_deferred != 0u) {
        const a830_status_t bst = a830_pm4_emit_rb_to_tpl1_barrier(
            s, clean_c, clean_d, clean_u, false);
        if (bst != A830_OK) return map_status(bst);
        ops->commit(ops->ctx);
    }
    *ops->ccu_color_dirty = 0u;
    *ops->ccu_depth_dirty = 0u;
    *ops->uche_dirty = 0u;
    *ops->sysmem_end_deferred = 0u;
    s->flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
    return A830_EMIT_OK;
}

A830EmitStatus a830_blit_flush_uche_before_a2d(const A830DirectIb1Ops *ops) {
    if (*ops->uche_dirty == 0u) {
        return A830_EMIT_OK;
    }
    a830_pm4_stream_t *s = ops->ensure(ops->ctx, 24u);
    if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
    if (*ops->uche_dirty == 0u) {
        return A830_EMIT_OK;
    }
    const a830_status_t bst = a830_pm4_emit_rb_to_tpl1_barrier(s, false, false, true, true);
    if (bst != A830_OK) return map_status(bst);
    *ops->uche_dirty = 0u;
    ops->commit(ops->ctx);
    return A830_EMIT_OK;
}

A830EmitStatus a830_blit_emit_dirty_rt_barrier(const A830DirectIb1Ops *ops,
                                               uint8_t has_depth,
                                               uint8_t flush_uche) {
    const bool clean_c = (*ops->ccu_color_dirty != 0u);
    const bool clean_d = (has_depth != 0u) && (*ops->ccu_depth_dirty != 0u);
    const bool clean_u = (flush_uche != 0u) && (*ops->uche_dirty != 0u);
    if (!clean_c && !clean_d && !clean_u && (*ops->sysmem_end_deferred == 0u)) {
        return A830_EMIT_OK;
    }
    a830_pm4_stream_t *s = ops->ensure(ops->ctx, 24u);
    if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
    const a830_status_t bst = a830_pm4_emit_rb_to_tpl1_barrier(
        s, clean_c, clean_d, clean_u, true);
    if (bst != A830_OK) return map_status(bst);
    if (clean_c) *ops->ccu_color_dirty = 0u;
    if (clean_d) {
        *ops->ccu_depth_dirty = 0u;
        s->flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
    }
    if (clean_u) *ops->uche_dirty = 0u;
    *ops->sysmem_end_deferred = 0u;
    ops->commit(ops->ctx);
    return A830_EMIT_OK;
}

A830EmitStatus a830_blit_emit_mem_copy(const A830DirectIb1Ops *ops,
                                       uint64_t src_va,
                                       uint64_t dst_va,
                                       uint64_t size_bytes) {
    if (src_va == 0ULL || dst_va == 0ULL || (src_va & 3ULL) != 0ULL ||
        (dst_va & 3ULL) != 0ULL || size_bytes == 0ULL || (size_bytes & 3ULL) != 0ULL) {
        return A830_EMIT_ERR_INVALID_ARGUMENT;
    }
    const A830EmitStatus dfst = a830_direct_settle_sysmem_end(ops);
    if (dfst != A830_EMIT_OK) return dfst;

    if (size_bytes >= 64ULL && ((src_va & 63ULL) == (dst_va & 63ULL))) {
        uint64_t cur_src = src_va;
        uint64_t cur_dst = dst_va;
        uint64_t rem = size_bytes;
        const uint64_t head = (64ULL - (cur_dst & 63ULL)) & 63ULL;
        if (head > 0ULL && head <= rem) {
            const A830EmitStatus hst = emit_mem_copy_m2m_chunked(ops, cur_src, cur_dst, head);
            if (hst != A830_EMIT_OK) return hst;
            cur_src += head;
            cur_dst += head;
            rem -= head;
        }
        if (rem >= 64ULL) {
            const A830EmitStatus ust = a830_blit_flush_uche_before_a2d(ops);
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
            const uint32_t width = row_bytes / 16u; /* RGBA32_UINT = 16 B/px */
            const uint64_t chunk_bytes = static_cast<uint64_t>(row_bytes) * static_cast<uint64_t>(height);
            a830_pm4_stream_t *s = ops->ensure(ops->ctx, 112u);
            if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
            a830_bo_t sbo{}, dbo{};
            sbo.handle = 1ULL; sbo.iova = cur_src;
            dbo.handle = 2ULL; dbo.iova = cur_dst;
            a830_surface_desc_t ss{}, ds{};
            ss.bo = &sbo; ss.width = width; ss.height = height; ss.stride_bytes = row_bytes;
            ss.format = A830_FMT_RGBA32_UINT; ss.sample_count = 1u;
            ds.bo = &dbo; ds.width = width; ds.height = height; ds.stride_bytes = row_bytes;
            ds.format = A830_FMT_RGBA32_UINT; ds.sample_count = 1u;
            a830_rect_t r{0u, 0u, width, height};
            const a830_status_t ast = a830_pm4_emit_blit_2d_surfaces(s, &ss, &r, &ds, &r, false);
            if (ast != A830_OK) return map_status(ast);
            ops->commit(ops->ctx);
            *ops->ccu_color_dirty = 1u;
            *ops->in_compute_mode = 0u;
            cur_src += chunk_bytes;
            cur_dst += chunk_bytes;
            rem -= chunk_bytes;
        }
        if (rem > 0ULL) {
            return emit_mem_copy_m2m_chunked(ops, cur_src, cur_dst, rem);
        }
        return A830_EMIT_OK;
    }
    return emit_mem_copy_m2m_chunked(ops, src_va, dst_va, size_bytes);
}

A830EmitStatus a830_blit_emit_mem_fill(const A830DirectIb1Ops *ops,
                                       uint64_t dst_va,
                                       uint64_t size_bytes,
                                       uint8_t fill_byte) {
    if (dst_va == 0ULL || (dst_va & 3ULL) != 0ULL || size_bytes == 0ULL || (size_bytes & 3ULL) != 0ULL) {
        return A830_EMIT_ERR_INVALID_ARGUMENT;
    }
    const A830EmitStatus dfst = a830_direct_settle_sysmem_end(ops);
    if (dfst != A830_EMIT_OK) return dfst;

    const uint32_t fill_dw = static_cast<uint32_t>(fill_byte) * 0x01010101u;
    uint64_t cur_dst = dst_va;
    uint64_t rem = size_bytes;
    if (rem >= 4096ULL) {
        const uint64_t head = (64ULL - (cur_dst & 63ULL)) & 63ULL;
        if (head > 0ULL && head <= rem) {
            const A830EmitStatus fst = flush_ccu_before_me_write(ops);
            if (fst != A830_EMIT_OK) return fst;
            a830_pm4_stream_t *s = ops->ensure(ops->ctx, 24u);
            if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
            const a830_status_t st = emit_mem_write_u32_raw(s, cur_dst, head, fill_dw);
            if (st != A830_OK) return map_status(st);
            ops->commit(ops->ctx);
            *ops->uche_dirty = 1u;
            cur_dst += head;
            rem -= head;
        }
        if (rem >= 4096ULL) {
            const A830EmitStatus ust = a830_blit_flush_uche_before_a2d(ops);
            if (ust != A830_EMIT_OK) return ust;
        }
        const float ch = static_cast<float>(fill_byte) / 255.0f;
        const float rgba[4] = { ch, ch, ch, ch };
        while (rem >= 4096ULL) {
            const uint32_t row_bytes = 4096u;
            const uint32_t height = static_cast<uint32_t>(std::min<uint64_t>(rem / row_bytes, 4096ULL));
            const uint64_t chunk_bytes = static_cast<uint64_t>(row_bytes) * static_cast<uint64_t>(height);
            a830_pm4_stream_t *s = ops->ensure(ops->ctx, 96u);
            if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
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
            const a830_status_t cst = a830_pm4_emit_clear_2d(s, &surf, &rect, rgba);
            if (cst != A830_OK) return map_status(cst);
            ops->commit(ops->ctx);
            *ops->ccu_color_dirty = 1u;
            *ops->in_compute_mode = 0u;
            cur_dst += chunk_bytes;
            rem -= chunk_bytes;
        }
    }
    const uint64_t total_dw = rem / 4ULL;
    if (total_dw > 0ULL) {
        const A830EmitStatus fst = flush_ccu_before_me_write(ops);
        if (fst != A830_EMIT_OK) return fst;
    }
    uint64_t written = 0ULL;
    uint32_t pkt[2 + 64]{};
    while (written < total_dw) {
        const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(total_dw - written, 64ULL));
        a830_pm4_stream_t *s = ops->ensure(ops->ctx, 4u + chunk);
        if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
        const uint64_t cur = cur_dst + written * 4ULL;
        pkt[0] = static_cast<uint32_t>(cur & 0xFFFFFFFFULL);
        pkt[1] = static_cast<uint32_t>(cur >> 32u);
        for (uint32_t k = 0u; k < chunk; ++k) pkt[2u + k] = fill_dw;
        const a830_status_t st = a830_pm4_emit_pkt7(s, A830_CP_MEM_WRITE, pkt, 2u + chunk);
        if (st != A830_OK) return map_status(st);
        ops->commit(ops->ctx);
        *ops->uche_dirty = 1u;
        written += chunk;
    }
    return A830_EMIT_OK;
}

A830EmitStatus a830_blit_emit_buf_tex(const A830DirectIb1Ops *ops,
                                      uint8_t is_b2t,
                                      const A830BufferTextureCopyPayload *cp) {
    const A830EmitStatus dfst = a830_direct_settle_sysmem_end(ops);
    if (dfst != A830_EMIT_OK) return dfst;

    a830_pixel_format_t pf{};
    uint32_t b2t_bw = 1u, b2t_bh = 1u, b2t_block_bytes = 0u;
    if (!a830_map_nm_to_pixel_format(cp->pixel_format, &pf)) {
        if (!a830_resolve_b2t_format(cp->pixel_format, &pf, &b2t_bw, &b2t_bh, &b2t_block_bytes)) {
            return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
        }
    }
    pf = a830_alias_a2d_format(pf);
    if ((cp->origin_x % b2t_bw) != 0u || (cp->origin_y % b2t_bh) != 0u) {
        return A830_EMIT_ERR_INVALID_ALIGNMENT;
    }
    const uint32_t tx_origin_x = cp->origin_x / b2t_bw;
    const uint32_t tx_origin_y = cp->origin_y / b2t_bh;
    const uint32_t tx_copy_w = (cp->copy_width + b2t_bw - 1u) / b2t_bw;
    const uint32_t tx_copy_h = (cp->copy_height + b2t_bh - 1u) / b2t_bh;
    const uint32_t tx_tex_w = (cp->tex_width + b2t_bw - 1u) / b2t_bw;
    const uint32_t tx_tex_h = (cp->tex_height + b2t_bh - 1u) / b2t_bh;
    a830_format_info_t finfo{};
    if (a830_map_pixel_format(pf, &finfo) != A830_OK || finfo.bpp == 0u) {
        return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    const bool to_tex = (is_b2t != 0u);
    const bool a2d_aligned =
        ((cp->buf_va & 63ULL) == 0ULL) &&
        ((cp->tex_va & 63ULL) == 0ULL) &&
        ((cp->buf_bytes_per_row & 63u) == 0u) &&
        ((cp->tex_bytes_per_row & 63u) == 0u);
    const uint64_t cpp64 = static_cast<uint64_t>(finfo.bpp);
    const bool tex_64b_aligned =
        ((cp->tex_va | static_cast<uint64_t>(cp->tex_bytes_per_row)) & 63ULL) == 0ULL;
    const bool buf_pixel_aligned =
        (cpp64 > 0ULL) && ((cpp64 & (cpp64 - 1ULL)) == 0ULL) &&
        (((cp->buf_va | static_cast<uint64_t>(cp->buf_bytes_per_row)) & (cpp64 - 1ULL)) == 0ULL);

    if (!a2d_aligned &&
        (cp->tex_layout == A830_LAYOUT_TILED_6_3 ||
         cp->tex_layout == A830_LAYOUT_UBWC_4 ||
         (cp->tex_layout == A830_LAYOUT_LINEAR && tex_64b_aligned && buf_pixel_aligned))) {
        if (!tex_64b_aligned) {
            return A830_EMIT_ERR_INVALID_ALIGNMENT;
        }
        const A830EmitStatus ust = a830_blit_flush_uche_before_a2d(ops);
        if (ust != A830_EMIT_OK) return ust;
        const uint32_t is_tiled = (cp->tex_layout == A830_LAYOUT_TILED_6_3 ||
                                   cp->tex_layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
        for (uint32_t row = 0u; row < tx_copy_h; ++row) {
            const uint64_t row_va_base = cp->buf_va +
                static_cast<uint64_t>(row) * static_cast<uint64_t>(cp->buf_bytes_per_row);
            const bool is_last_row = (row + 1u == tx_copy_h);
            uint32_t done = 0u;
            while (done < tx_copy_w) {
                const uint64_t va = row_va_base + static_cast<uint64_t>(done) * cpp64;
                if ((va & (cpp64 - 1ULL)) != 0ULL) {
                    return A830_EMIT_ERR_INVALID_ALIGNMENT;
                }
                const uint64_t aligned_va = va & ~63ULL;
                const uint32_t x = static_cast<uint32_t>((va & 63ULL) / cpp64);
                const uint32_t tex_x = tx_origin_x + done;
                uint32_t seg_w = tx_copy_w - done;
                if (seg_w > 16384u - x) seg_w = 16384u - x;
                if (to_tex) {
                    if (tex_x >= 16384u) return A830_EMIT_ERR_INVALID_ARGUMENT;
                    if (seg_w > 16384u - tex_x) seg_w = 16384u - tex_x;
                }
                if (seg_w == 0u) return A830_EMIT_ERR_INVALID_ARGUMENT;
                a830_pm4_stream_t *s = ops->ensure(ops->ctx, 112u);
                if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
                const uint32_t buf_pitch = static_cast<uint32_t>(
                    (((static_cast<uint64_t>(x + seg_w) * cpp64) + 63ULL) & ~63ULL));
                a830_bo_t rbbo{}, rtbo{};
                rbbo.handle = 1ULL; rbbo.iova = aligned_va;
                rtbo.handle = 2ULL; rtbo.iova = cp->tex_va; rtbo.size = cp->tex_size_bytes;
                a830_surface_desc_t rbs{}, rts{};
                rbs.bo = &rbbo; rbs.width = x + seg_w; rbs.height = 1u;
                rbs.stride_bytes = buf_pitch; rbs.format = pf; rbs.sample_count = 1u;
                rts.bo = &rtbo; rts.width = tx_tex_w; rts.height = tx_tex_h;
                rts.stride_bytes = cp->tex_bytes_per_row; rts.format = pf;
                rts.sample_count = 1u; rts.tiled = is_tiled;
                if (cp->tex_layout == A830_LAYOUT_UBWC_4 &&
                    !a830_populate_surface_ubwc(cp->pixel_format, cp->tex_layout, &rts)) {
                    return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
                }
                a830_rect_t rbr{x, 0u, seg_w, 1u};
                a830_rect_t rtr{tex_x, tx_origin_y + row, seg_w, 1u};
                const bool row_sync = (cp->tex_layout == A830_LAYOUT_UBWC_4) ||
                                      (is_last_row && (done + seg_w == tx_copy_w));
                const a830_status_t rst = to_tex
                    ? a830_pm4_emit_blit_2d_surfaces_ex(s, &rbs, &rbr, &rts, &rtr, false, row_sync)
                    : a830_pm4_emit_blit_2d_surfaces_ex(s, &rts, &rtr, &rbs, &rbr, false, row_sync);
                if (rst != A830_OK) return map_status(rst);
                ops->commit(ops->ctx);
                done += seg_w;
            }
        }
        *ops->ccu_color_dirty = 1u;
        *ops->in_compute_mode = 0u;
        return A830_EMIT_OK;
    }

    if (!a2d_aligned && cp->tex_layout == A830_LAYOUT_LINEAR) {
        const uint64_t row_bytes = static_cast<uint64_t>(tx_copy_w) * finfo.bpp;
        const uint64_t tex_x_off = static_cast<uint64_t>(tx_origin_x) * finfo.bpp;
        if (((row_bytes | cp->buf_va | cp->tex_va | tex_x_off |
              cp->buf_bytes_per_row | cp->tex_bytes_per_row) & 3ULL) != 0ULL) {
            return A830_EMIT_ERR_INVALID_ALIGNMENT;
        }
        for (uint32_t row = 0u; row < tx_copy_h; ++row) {
            const uint64_t b_row = cp->buf_va + static_cast<uint64_t>(row) * cp->buf_bytes_per_row;
            const uint64_t t_row = cp->tex_va +
                static_cast<uint64_t>(tx_origin_y + row) * cp->tex_bytes_per_row + tex_x_off;
            const A830EmitStatus rst = to_tex
                ? a830_blit_emit_mem_copy(ops, b_row, t_row, row_bytes)
                : a830_blit_emit_mem_copy(ops, t_row, b_row, row_bytes);
            if (rst != A830_EMIT_OK) return rst;
        }
        return A830_EMIT_OK;
    }

    const A830EmitStatus ust = a830_blit_flush_uche_before_a2d(ops);
    if (ust != A830_EMIT_OK) return ust;

    a830_bo_t bbo{}, tbo{};
    bbo.handle = 1ULL; bbo.iova = cp->buf_va;
    tbo.handle = 2ULL; tbo.iova = cp->tex_va; tbo.size = cp->tex_size_bytes;
    a830_surface_desc_t bs{}, ts{};
    bs.bo = &bbo; bs.width = tx_copy_w; bs.height = tx_copy_h;
    bs.stride_bytes = cp->buf_bytes_per_row; bs.format = pf; bs.sample_count = 1u;
    ts.bo = &tbo; ts.width = tx_tex_w; ts.height = tx_tex_h;
    ts.stride_bytes = cp->tex_bytes_per_row; ts.format = pf; ts.sample_count = 1u;
    ts.tiled = (cp->tex_layout == A830_LAYOUT_TILED_6_3 ||
                cp->tex_layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
    if (cp->tex_layout == A830_LAYOUT_UBWC_4 &&
        !a830_populate_surface_ubwc(cp->pixel_format, cp->tex_layout, &ts)) {
        return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    const bool tex_can_offset_fold = (cp->tex_layout == A830_LAYOUT_LINEAR && !ts.tiled && ts.ubwc == 0u);
    uint32_t x_done = 0u;
    while (x_done < tx_copy_w) {
        const uint64_t seg_buf_va = cp->buf_va + static_cast<uint64_t>(x_done) * cpp64;
        const uint64_t aligned_va = seg_buf_va & ~63ULL;
        const uint32_t buf_x = static_cast<uint32_t>((seg_buf_va & 63ULL) / cpp64);
        const uint32_t raw_tex_x = tx_origin_x + x_done;
        uint32_t tex_rect_x = raw_tex_x;
        uint64_t tex_off_delta = 0ULL;
        uint32_t seg_w = tx_copy_w - x_done;
        if (to_tex) {
            if (raw_tex_x >= 16384u) {
                if (!tex_can_offset_fold) return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
                const uint32_t fold_px = (cpp64 <= 4096ULL) ? (4096u / static_cast<uint32_t>(cpp64)) : 1u;
                const uint32_t folded_tex_x = fold_px ? (raw_tex_x / fold_px) * fold_px : 0u;
                tex_off_delta = static_cast<uint64_t>(folded_tex_x) * cpp64;
                tex_rect_x = raw_tex_x - folded_tex_x;
            }
            if (tex_rect_x >= 16384u) return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
            if (seg_w > 16384u - tex_rect_x) seg_w = 16384u - tex_rect_x;
        } else if (seg_w > 16384u - buf_x) {
            seg_w = 16384u - buf_x;
        }
        if (seg_w == 0u) return A830_EMIT_ERR_INVALID_ARGUMENT;
        a830_pm4_stream_t *s = ops->ensure(ops->ctx, 112u);
        if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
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
        const a830_status_t st = to_tex
            ? a830_pm4_emit_blit_2d_surfaces(s, &bs, &br, &ts_seg, &tr, false)
            : a830_pm4_emit_blit_2d_surfaces(s, &ts, &tr, &bs, &br, false);
        if (st != A830_OK) return map_status(st);
        ops->commit(ops->ctx);
        x_done += seg_w;
    }
    *ops->ccu_color_dirty = 1u;
    *ops->in_compute_mode = 0u;
    return A830_EMIT_OK;
}

A830EmitStatus a830_blit_emit_tex_copy_rot(const A830DirectIb1Ops *ops,
                                           uint64_t src_va,
                                           uint64_t dst_va,
                                           uint32_t src_x,
                                           uint32_t src_y,
                                           uint32_t src_w,
                                           uint32_t src_h,
                                           uint32_t dst_x,
                                           uint32_t dst_y,
                                           uint32_t dst_w,
                                           uint32_t dst_h,
                                           uint32_t copy_w,
                                           uint32_t copy_h,
                                           uint32_t src_stride,
                                           uint32_t dst_stride,
                                           uint16_t src_nm_fmt,
                                           uint16_t dst_nm_fmt,
                                           uint16_t src_layout,
                                           uint16_t dst_layout,
                                           uint32_t a2d_rot) {
    if (a2d_rot > static_cast<uint32_t>(A830_A2D_ROTATE_VFLIP)) {
        return A830_EMIT_ERR_INVALID_ARGUMENT;
    }
    const A830EmitStatus dfst = a830_direct_settle_sysmem_end(ops);
    if (dfst != A830_EMIT_OK) return dfst;

    a830_pixel_format_t spf{}, dpf{};
    if (!a830_map_nm_to_pixel_format(src_nm_fmt, &spf) ||
        !a830_map_nm_to_pixel_format(dst_nm_fmt, &dpf)) {
        return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    spf = a830_alias_a2d_format(spf);
    dpf = a830_alias_a2d_format(dpf);

    const A830EmitStatus ust = a830_blit_flush_uche_before_a2d(ops);
    if (ust != A830_EMIT_OK) return ust;

    a830_pm4_stream_t *s = ops->ensure(ops->ctx, 112u);
    if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;

    a830_bo_t sbo{}, dbo{};
    sbo.handle = 1ULL; sbo.iova = src_va;
    dbo.handle = 2ULL; dbo.iova = dst_va;
    a830_surface_desc_t ss{}, ds{};
    ss.bo = &sbo; ss.width = src_w; ss.height = src_h;
    ss.stride_bytes = src_stride; ss.format = spf; ss.sample_count = 1u;
    ss.tiled = (src_layout == A830_LAYOUT_TILED_6_3 || src_layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
    ds.bo = &dbo; ds.width = dst_w; ds.height = dst_h;
    ds.stride_bytes = dst_stride; ds.format = dpf; ds.sample_count = 1u;
    ds.tiled = (dst_layout == A830_LAYOUT_TILED_6_3 || dst_layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;

    if (src_layout == A830_LAYOUT_UBWC_4 &&
        !a830_populate_surface_ubwc(src_nm_fmt, src_layout, &ss)) {
        return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    if (dst_layout == A830_LAYOUT_UBWC_4 &&
        !a830_populate_surface_ubwc(dst_nm_fmt, dst_layout, &ds)) {
        return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
    }

    const bool rot_swap = (a2d_rot == A830_A2D_ROTATE_90 || a2d_rot == A830_A2D_ROTATE_270);
    a830_rect_t sr{src_x, src_y, copy_w, copy_h};
    a830_rect_t dr{dst_x, dst_y, rot_swap ? copy_h : copy_w, rot_swap ? copy_w : copy_h};
    const a830_status_t st = a830_pm4_emit_blit_2d_surfaces_rot(
        s, &ss, &sr, &ds, &dr, false, true, static_cast<a830_a6xx_rotation_t>(a2d_rot));
    if (st != A830_OK) return map_status(st);
    ops->commit(ops->ctx);
    *ops->ccu_color_dirty = 1u;
    *ops->in_compute_mode = 0u;
    return A830_EMIT_OK;
}

A830EmitStatus a830_blit_emit_clear_2d(const A830DirectIb1Ops *ops,
                                       uint64_t dst_va,
                                       uint32_t width,
                                       uint32_t height,
                                       uint32_t stride_bytes,
                                       uint16_t nm_fmt,
                                       uint16_t layout,
                                       const float clear_rgba[4]) {
    const A830EmitStatus dfst = a830_direct_settle_sysmem_end(ops);
    if (dfst != A830_EMIT_OK) return dfst;

    a830_pixel_format_t pf{};
    if (!a830_map_nm_to_pixel_format(nm_fmt, &pf)) {
        return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    const A830EmitStatus ust = a830_blit_flush_uche_before_a2d(ops);
    if (ust != A830_EMIT_OK) return ust;

    a830_pm4_stream_t *s = ops->ensure(ops->ctx, 96u);
    if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;

    a830_bo_t dbo{};
    dbo.handle = 1ULL;
    dbo.iova = dst_va;
    a830_surface_desc_t surf{};
    surf.bo = &dbo;
    surf.width = width;
    surf.height = height;
    surf.stride_bytes = stride_bytes;
    surf.format = pf;
    surf.sample_count = 1u;
    surf.tiled = (layout == A830_LAYOUT_TILED_6_3 || layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
    if (layout == A830_LAYOUT_UBWC_4 && !a830_populate_surface_ubwc(nm_fmt, layout, &surf)) {
        return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    a830_rect_t rect{0u, 0u, surf.width, surf.height};
    const a830_status_t st = a830_pm4_emit_clear_2d(s, &surf, &rect, clear_rgba);
    if (st != A830_OK) return map_status(st);
    ops->commit(ops->ctx);
    *ops->ccu_color_dirty = 1u;
    *ops->in_compute_mode = 0u;
    return A830_EMIT_OK;
}

A830EmitStatus a830_blit_emit_mipgen(const A830DirectIb1Ops *ops,
                                     const A830MipmapGenPayload *mp) {
    const A830EmitStatus dfst = a830_direct_settle_sysmem_end(ops);
    if (dfst != A830_EMIT_OK) return dfst;

    if (mp->layout != A830_LAYOUT_LINEAR || mp->mip_levels < 2u || mp->mip_levels > A830_MAX_MIP_LEVELS) {
        return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    a830_pixel_format_t pf{};
    if (!a830_map_nm_to_pixel_format(mp->pixel_format, &pf)) {
        return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    A830LinearMipLayout ml{};
    const uint32_t layers = mp->array_layers ? mp->array_layers : 1u;
    const A830EmitStatus lst = a830_compute_linear_mip_layout_ex(
        mp->width0, mp->height0, mp->pixel_format, mp->mip_levels,
        layers, mp->pitch0, &ml);
    if (lst != A830_EMIT_OK) return lst;

    const A830EmitStatus ust = a830_blit_flush_uche_before_a2d(ops);
    if (ust != A830_EMIT_OK) return ust;

    const uint64_t layer_stride = mp->layer_size_bytes ? mp->layer_size_bytes : ml.layer_size_bytes;
    for (uint32_t layer = 0u; layer < layers; ++layer) {
        uint32_t sw = mp->width0;
        uint32_t sh = mp->height0;
        for (uint32_t lvl = 0u; lvl + 1u < mp->mip_levels; ++lvl) {
            const uint32_t dw = (sw > 1u) ? (sw >> 1u) : 1u;
            const uint32_t dh = (sh > 1u) ? (sh >> 1u) : 1u;
            a830_pm4_stream_t *s = ops->ensure(ops->ctx, 128u);
            if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
            a830_bo_t sbo{}, dbo{};
            sbo.handle = 1ULL; sbo.iova = mp->base_va + layer * layer_stride + ml.level_offset[lvl];
            dbo.handle = 2ULL; dbo.iova = mp->base_va + layer * layer_stride + ml.level_offset[lvl + 1u];
            a830_surface_desc_t ss{}, ds{};
            ss.bo = &sbo; ss.width = sw; ss.height = sh;
            ss.stride_bytes = ml.level_pitch[lvl]; ss.format = pf; ss.sample_count = 1u;
            ds.bo = &dbo; ds.width = dw; ds.height = dh;
            ds.stride_bytes = ml.level_pitch[lvl + 1u]; ds.format = pf; ds.sample_count = 1u;
            a830_rect_t sr{0u, 0u, sw, sh};
            a830_rect_t dr{0u, 0u, dw, dh};
            const a830_status_t bst = a830_pm4_emit_blit_2d_surfaces(s, &ss, &sr, &ds, &dr, true);
            if (bst != A830_OK) return map_status(bst);
            const a830_status_t bar_st = a830_pm4_emit_gmem_sysmem_barrier(s, false, true, false, true);
            if (bar_st != A830_OK) return map_status(bar_st);
            ops->commit(ops->ctx);
            sw = dw;
            sh = dh;
        }
    }
    *ops->ccu_color_dirty = 1u;
    *ops->in_compute_mode = 0u;
    return A830_EMIT_OK;
}

A830EmitStatus a830_pm4_emit_fence_to_stream(const A830DirectIb1Ops *ops,
                                             uint8_t is_signal,
                                             uint64_t fence_va,
                                             uint64_t value,
                                             uint8_t mask32) {
    if (!is_signal && fence_va != 0ULL && !mask32 && value > 0xFFFFFFFFULL) {
        return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
    }
    a830_pm4_stream_t *s = ops->ensure(ops->ctx, 40u);
    if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
    if (!is_signal && fence_va != 0ULL) {
        const uint32_t wrm[6] = {
            5u | (1u << 4u),
            static_cast<uint32_t>(fence_va & 0xFFFFFFFFULL),
            static_cast<uint32_t>(fence_va >> 32u),
            static_cast<uint32_t>(value & 0xFFFFFFFFULL),
            0xFFFFFFFFu,
            20u,
        };
        const a830_status_t wst = a830_pm4_emit_pkt7(s, A830_CP_WAIT_REG_MEM, wrm, 6u);
        if (wst != A830_OK) return map_status(wst);
    }
    const a830_status_t st = a830_pm4_emit_gmem_sysmem_barrier(s, false, true, true, true);
    if (st != A830_OK) return map_status(st);
    if (is_signal && fence_va != 0ULL) {
        const uint32_t mw[4] = {
            static_cast<uint32_t>(fence_va & 0xFFFFFFFFULL),
            static_cast<uint32_t>(fence_va >> 32u),
            static_cast<uint32_t>(value & 0xFFFFFFFFULL),
            mask32 ? 0u : static_cast<uint32_t>(value >> 32u),
        };
        const a830_status_t mst = a830_pm4_emit_pkt7(s, A830_CP_MEM_WRITE, mw, 4u);
        if (mst != A830_OK) return map_status(mst);
        const a830_status_t wst = a830_pm4_emit_pkt7(s, A830_CP_WAIT_MEM_WRITES, nullptr, 0u);
        if (wst != A830_OK) return map_status(wst);
    }
    *ops->ccu_color_dirty = 0u;
    *ops->ccu_depth_dirty = 0u;
    *ops->uche_dirty = 0u;
    *ops->sysmem_end_deferred = 0u;
    s->flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
    ops->commit(ops->ctx);
    return A830_EMIT_OK;
}

} // extern "C"
