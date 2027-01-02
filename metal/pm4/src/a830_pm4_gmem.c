/* SPDX-License-Identifier: MIT */
/*
 * a830_pm4_gmem.c — Adreno 830 (Gen8, 0x44050001) GMEM planner, resolve/store,
 * fb-fetch descriptors, SYSMEM MSAA pre-clear/resolve, and render pass begin/end.
 */

#include "a830_pm4_encoder_internal.h"

static void pack_gmem_clear_color(const a830_format_info_t *finfo,
                                  const float clear_color[4],
                                  uint32_t out_dw[4]) {
    memset(out_dw, 0, sizeof(uint32_t) * 4u);

    float c[4] = { clear_color[0], clear_color[1], clear_color[2], clear_color[3] };
    if (finfo->is_srgb) {
        for (uint32_t i = 0; i < 3u; i++) c[i] = linear_to_srgb(c[i]);
    }

    const uint32_t fmt = (uint32_t)finfo->fmt;
    if (fmt == A830_FMT6_10_10_10_2_UNORM_DEST || fmt == A830_FMT6_10_10_10_2_UNORM) {
        const uint32_t r = pack_clear_unorm_bits(c[0], 10u);
        const uint32_t g = pack_clear_unorm_bits(c[1], 10u);
        const uint32_t b = pack_clear_unorm_bits(c[2], 10u);
        const uint32_t a = pack_clear_unorm_bits(c[3], 2u);
        out_dw[0] = r | (g << 10u) | (b << 20u) | (a << 30u);
        return;
    }
    if (fmt == A830_FMT6_10_10_10_2_UINT) {
        out_dw[0] = pack_clear_uint_bits(c[0], 10u) |
                    (pack_clear_uint_bits(c[1], 10u) << 10u) |
                    (pack_clear_uint_bits(c[2], 10u) << 20u) |
                    (pack_clear_uint_bits(c[3], 2u) << 30u);
        return;
    }

    switch (fmt) {
    case A830_FMT6_A8_UNORM:
        out_dw[0] = pack_clear_unorm_bits(c[3], 8u);
        return;

    case A830_FMT6_8_UNORM:
    case A830_FMT6_8_8_UNORM:
    case A830_FMT6_8_8_8_8_UNORM:
        for (uint32_t i = 0; i < finfo->bpp && i < 4u; i++) {
            out_dw[0] |= pack_clear_unorm_bits(c[i], 8u) << (8u * i);
        }
        return;

    case A830_FMT6_8_SNORM:
    case A830_FMT6_8_8_SNORM:
    case A830_FMT6_8_8_8_8_SNORM:
        for (uint32_t i = 0; i < finfo->bpp && i < 4u; i++) {
            out_dw[0] |= pack_clear_snorm_bits(c[i], 8u) << (8u * i);
        }
        return;

    case A830_FMT6_8_UINT:
    case A830_FMT6_8_8_UINT:
    case A830_FMT6_8_8_8_8_UINT:
        for (uint32_t i = 0; i < finfo->bpp && i < 4u; i++) {
            out_dw[0] |= pack_clear_uint_bits(c[i], 8u) << (8u * i);
        }
        return;

    case A830_FMT6_8_SINT:
    case A830_FMT6_8_8_SINT:
    case A830_FMT6_8_8_8_8_SINT:
        for (uint32_t i = 0; i < finfo->bpp && i < 4u; i++) {
            out_dw[0] |= pack_clear_sint_bits(c[i], 8u) << (8u * i);
        }
        return;

    case A830_FMT6_4_4_4_4_UNORM: {
        uint32_t w = 0u;
        for (uint32_t i = 0; i < 4u; i++) w |= pack_clear_unorm_bits(c[i], 4u) << (4u * i);
        out_dw[0] = w;
        return;
    }
    case A830_FMT6_5_6_5_UNORM:
        out_dw[0] = pack_clear_unorm_bits(c[0], 5u) |
                    (pack_clear_unorm_bits(c[1], 6u) << 5u) |
                    (pack_clear_unorm_bits(c[2], 5u) << 11u);
        return;
    case A830_FMT6_5_5_5_1_UNORM:
        out_dw[0] = pack_clear_unorm_bits(c[0], 5u) |
                    (pack_clear_unorm_bits(c[1], 5u) << 5u) |
                    (pack_clear_unorm_bits(c[2], 5u) << 10u) |
                    (pack_clear_unorm_bits(c[3], 1u) << 15u);
        return;
    case A830_FMT6_1_5_5_5_UNORM:
        out_dw[0] = pack_clear_unorm_bits(c[3], 1u) |
                    (pack_clear_unorm_bits(c[2], 5u) << 1u) |
                    (pack_clear_unorm_bits(c[1], 5u) << 6u) |
                    (pack_clear_unorm_bits(c[0], 5u) << 11u);
        return;

    case A830_FMT6_16_UNORM:
    case A830_FMT6_16_16_UNORM:
    case A830_FMT6_16_16_16_16_UNORM: {
        const uint32_t comps = (fmt == A830_FMT6_16_UNORM) ? 1u : (fmt == A830_FMT6_16_16_UNORM ? 2u : 4u);
        for (uint32_t i = 0; i < comps; i++) {
            out_dw[i >> 1u] |= pack_clear_unorm_bits(c[i], 16u) << (16u * (i & 1u));
        }
        return;
    }
    case A830_FMT6_16_SNORM:
    case A830_FMT6_16_16_SNORM:
    case A830_FMT6_16_16_16_16_SNORM: {
        const uint32_t comps = (fmt == A830_FMT6_16_SNORM) ? 1u : (fmt == A830_FMT6_16_16_SNORM ? 2u : 4u);
        for (uint32_t i = 0; i < comps; i++) {
            out_dw[i >> 1u] |= pack_clear_snorm_bits(c[i], 16u) << (16u * (i & 1u));
        }
        return;
    }
    case A830_FMT6_16_FLOAT:
    case A830_FMT6_16_16_FLOAT:
    case A830_FMT6_16_16_16_16_FLOAT: {
        const uint32_t comps = (fmt == A830_FMT6_16_FLOAT) ? 1u : (fmt == A830_FMT6_16_16_FLOAT ? 2u : 4u);
        for (uint32_t i = 0; i < comps; i++) {
            out_dw[i >> 1u] |= (f32_to_f16_rtz(c[i]) & 0xFFFFu) << (16u * (i & 1u));
        }
        return;
    }
    case A830_FMT6_16_UINT:
    case A830_FMT6_16_16_UINT:
    case A830_FMT6_16_16_16_16_UINT: {
        const uint32_t comps = (fmt == A830_FMT6_16_UINT) ? 1u : (fmt == A830_FMT6_16_16_UINT ? 2u : 4u);
        for (uint32_t i = 0; i < comps; i++) {
            out_dw[i >> 1u] |= pack_clear_uint_bits(c[i], 16u) << (16u * (i & 1u));
        }
        return;
    }
    case A830_FMT6_16_SINT:
    case A830_FMT6_16_16_SINT:
    case A830_FMT6_16_16_16_16_SINT: {
        const uint32_t comps = (fmt == A830_FMT6_16_SINT) ? 1u : (fmt == A830_FMT6_16_16_SINT ? 2u : 4u);
        for (uint32_t i = 0; i < comps; i++) {
            out_dw[i >> 1u] |= pack_clear_sint_bits(c[i], 16u) << (16u * (i & 1u));
        }
        return;
    }

    default:
        break;
    }

    /* 32-bit FLOAT / UINT / SINT and depth formats: one 32-bit channel per dword. */
    if (finfo->is_depth) {
        out_dw[0] = (fmt == A830_FMT6_16_UNORM) ? pack_clear_unorm_bits(c[0], 16u) : f32_bits(c[0]);
        return;
    }
    const uint32_t dwords = (finfo->bpp / 4u < 4u) ? (finfo->bpp / 4u) : 4u;
    for (uint32_t i = 0; i < dwords; i++) {
        if (finfo->a2d_out_type == A830_OUTPUT_IFMT_2D_UINT) {
            out_dw[i] = pack_clear_uint_bits(c[i], 32u);
        } else if (finfo->a2d_out_type == A830_OUTPUT_IFMT_2D_SINT) {
            out_dw[i] = pack_clear_sint_bits(c[i], 32u);
        } else {
            out_dw[i] = f32_bits(c[i]);
        }
    }
}

/* Mesa 26.3.3 tu_clear_blit.cc:748-764 (r2d_setup_common) for SP_A2D_OUTPUT_INFO:
 *  - color_format: FMT6_10_10_10_2_UNORM_DEST (0x37) is mapped to FMT6_16_16_16_16_FLOAT
 *    (0x62) for SP only; RB_A2D_DEST_BUFFER_INFO keeps 0x37.
 *  - half_precision: strictly from the SOURCE format being 16F or R11G11B10_FLOAT
 *    (A830_FMT6_16_FLOAT / 16_16_FLOAT / 16_16_16_16_FLOAT / 11_11_10_FLOAT), NEVER from
 *    RGB10A2_UNORM whose R2D conversion uses FLOAT16 lanes (so source 10-bit UNORM -> 0). */

static inline bool rp_color_slot_is_empty(const a830_render_pass_desc_t *desc, uint32_t i) {
    return desc->color[i].surface.bo == NULL &&
           (desc->color_surface_flags[i] & A830_SURFACE_FLAG_MEMORYLESS) == 0u &&
           desc->color[i].surface.format == A830_FMT_INVALID &&
           desc->color_resolve[i].bo == NULL;
}

static bool rp_has_memoryless_attachment(const a830_render_pass_desc_t *desc) {
    if (!desc) return false;
    for (uint32_t i = 0; i < desc->color_count && i < A830_MAX_COLOR_RTS; i++) {
        if ((desc->color_surface_flags[i] & A830_SURFACE_FLAG_MEMORYLESS) != 0u) {
            return true;
        }
    }
    if ((desc->depth_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u) {
        return true;
    }
    if ((desc->stencil_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u) {
        return true;
    }
    return false;
}

static bool rp_prefers_gmem_m3(const a830_render_pass_desc_t *desc) {
    if (!desc) return false;
    /* Stage C-C3 (AGX-RULING-StageC-C3 §3.5): framebuffer fetch reads GMEM in-shader
     * via bindless fb-read; GMEM binning is mandatory, never sysmem. */
    if ((desc->rp_flags & A830_RP_FLAG_USES_FB_FETCH) != 0u) {
        return true;
    }
    if (desc->use_gmem != 0u || (desc->rp_flags & A830_RP_FLAG_ALLOW_GMEM) != 0u) {
        return true;
    }
    if (rp_has_memoryless_attachment(desc)) {
        return true;
    }
    for (uint32_t i = 0; i < desc->color_count && i < A830_MAX_COLOR_RTS; i++) {
        if (rp_color_slot_is_empty(desc, i)) continue;
        if ((desc->color_surface_flags[i] & A830_SURFACE_FLAG_TRANSIENT) != 0u &&
            desc->color[i].load_action != A830_LOAD_LOAD &&
            desc->color[i].store_action != A830_STORE_STORE) {
            return true;
        }
    }
    if ((desc->depth_surface_flags & A830_SURFACE_FLAG_TRANSIENT) != 0u &&
        desc->depth_load_action != A830_LOAD_LOAD &&
        desc->depth_store_action != A830_STORE_STORE) {
        return true;
    }
    if ((desc->stencil_surface_flags & A830_SURFACE_FLAG_TRANSIENT) != 0u &&
        desc->stencil_load_action != A830_LOAD_LOAD &&
        desc->stencil_store_action != A830_STORE_STORE) {
        return true;
    }
    return false;
}

static a830_status_t validate_rp_attachment(const a830_surface_desc_t *surf,
                                            uint32_t surf_flags,
                                            a830_load_action_t load_act,
                                            a830_store_action_t store_act,
                                            bool has_resolve_target,
                                            bool expect_depth,
                                            bool expect_stencil,
                                            uint32_t fallback_w,
                                            uint32_t fallback_h,
                                            a830_format_info_t *out_fmt,
                                            bool *out_has_backing) {
    if (!surf || !out_fmt || !out_has_backing) {
        return A830_ERR_INVALID_ARG;
    }
    if (surf->bo != NULL) {
        if (surf->bo->iova == 0u) {
            return A830_ERR_INVALID_ARG;
        }
        a830_status_t st = a830_pm4i_validate_surface(surf, out_fmt);
        if (st != A830_OK) {
            return st;
        }
        *out_has_backing = true;
    } else {
        /* 0052: Only memoryless attachments are permitted without backing BO,
         * and they cannot LOAD from or STORE directly into a missing backing BO. */
        if ((surf_flags & A830_SURFACE_FLAG_MEMORYLESS) == 0u) {
            return A830_ERR_INVALID_ARG;
        }
        if (load_act == A830_LOAD_LOAD || store_act == A830_STORE_STORE ||
            store_act == A830_STORE_STORE_AND_RESOLVE) {
            return A830_ERR_INVALID_ARG;
        }
        if (store_act == A830_STORE_MULTISAMPLE_RESOLVE && !has_resolve_target) {
            /* Allowed in planning if resolve target is attached or deferred,
             * wait: for color attachments we require valid resolve format if provided. */
            (void)has_resolve_target;
        }
        uint32_t eff_w = surf->width ? surf->width : fallback_w;
        uint32_t eff_h = surf->height ? surf->height : fallback_h;
        if (eff_w == 0u || eff_h == 0u) {
            return A830_ERR_INVALID_ARG;
        }
        a830_status_t st = a830_map_pixel_format(surf->format, out_fmt);
        if (st != A830_OK) {
            return st;
        }
        *out_has_backing = false;
    }

    if (expect_stencil) {
        if (surf->format != A830_FMT_STENCIL8) return A830_ERR_INVALID_ARG;
    } else if (expect_depth) {
        if (!out_fmt->is_depth || surf->format == A830_FMT_STENCIL8) return A830_ERR_INVALID_ARG;
    } else {
        if (out_fmt->is_depth) return A830_ERR_INVALID_ARG;
    }
    return A830_OK;
}

#define A830_GMEM_ALIGN_BYTES 24576ULL /* 6 CCUs * 4096 B = (1<<3) * 96 * 32 */

static inline uint64_t a830_align_up_gmem_a830(uint64_t bytes) {
    return ((bytes + A830_GMEM_ALIGN_BYTES - 1ULL) / A830_GMEM_ALIGN_BYTES) *
           A830_GMEM_ALIGN_BYTES;
}

static inline uint32_t a830_calc_arr_pitch_div64(const a830_surface_desc_t *surf,
                                                 enum a830_a6xx_tile_mode tile,
                                                 uint32_t cpp,
                                                 bool is_rg8_1x) {
    (void)tile;
    /* ARRAY_PITCH = align(pitch * align(height, H), 4096) >> 6 with H = 32 for cpp==1 or
     * RG8 1x, else H = 16 (Mesa fd6_layout.c:84-86 height alignment; 4KiB slice granularity). */
    const uint64_t h_align = (cpp == 1u || is_rg8_1x) ? 32ULL : 16ULL;
    const uint64_t h = ((uint64_t)surf->height + h_align - 1ULL) & ~(h_align - 1ULL);
    uint64_t bytes = (uint64_t)surf->stride_bytes * h;
    bytes = (bytes + 4095ULL) & ~4095ULL;
    return (uint32_t)(bytes >> 6);
}

static a830_status_t emit_rb_resolve_attachment(a830_pm4_stream_t *stream,
                                                enum a830_a6xx_blit_event_type op_type,
                                                const a830_surface_desc_t *sys_surf,
                                                const a830_format_info_t *sys_info,
                                                uint32_t gmem_offset,
                                                enum a830_a3xx_msaa_samples gmem_samples,
                                                uint32_t x0,
                                                uint32_t y0,
                                                uint32_t x1,
                                                uint32_t y1,
                                                bool is_depth,
                                                uint32_t clear_mask,
                                                uint32_t buffer_id,
                                                const uint32_t clear_dw[4]) {
    if (!stream || !sys_info || x1 < x0 || y1 < y0) {
        return A830_ERR_INVALID_ARG;
    }
    if (op_type != A830_BLIT_EVENT_CLEAR &&
        (!sys_surf || !sys_surf->bo || sys_surf->bo->iova == 0u)) {
        return A830_ERR_INVALID_ARG;
    }
    /* B6-3b (agy ruling D5): defensive RB_RESOLVE_OPERATION.BUFFER_ID slot
     * validation — color RTs occupy 0..7, depth 8, separate stencil 9
     * (a6xx.xml RB_RESOLVE_OPERATION BUFFER_ID; turnip tu_clear_blit.cc
     * concurrent-resolve groups keep .last = 0, so `last` stays 0 here).
     * STENCIL8 is the only is_depth-side format mapping to FMT6_8_UINT/bpp1
     * (a830_map_pixel_format); depth formats map to FMT6_32_FLOAT. */
    if (is_depth) {
        bool stencil_fmt = (sys_info->fmt == A830_FMT6_8_UINT && sys_info->bpp == 1u);
        uint32_t required_slot = stencil_fmt ? A830_GEN8_RB_RESOLVE_BUFFER_ID_STENCIL
                                             : A830_GEN8_RB_RESOLVE_BUFFER_ID_DEPTH;
        if (buffer_id != required_slot) {
            return A830_ERR_INVALID_ARG;
        }
    } else if (buffer_id > 7u) {
        return A830_ERR_INVALID_ARG;
    }

    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 32u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    uint32_t cntl012[3] = {
        0u,
        a830_gen8_pack_xy14(x0, y0),
        a830_gen8_pack_xy14(x1, y1)
    };
    emit_pkt4_fast(&p, A830_REG_A6XX_RB_RESOLVE_CNTL_0, cntl012, 3u);
    emit_reg_fast(&p, A830_REG_RB_RESOLVE_GMEM_BUFFER_CNTL, 0u);

    uint32_t gmem_regs[2] = {
        a830_gen8_rb_resolve_gmem_buffer_info(gmem_samples),
        gmem_offset
    };
    emit_pkt4_fast(&p, A830_REG_A6XX_RB_RESOLVE_GMEM_BUFFER_INFO, gmem_regs, 2u);

    const bool sys_ubwc = (!is_depth && sys_surf != NULL && sys_surf->ubwc != 0u);
    enum a830_a6xx_tile_mode tile = (is_depth || (sys_surf && (sys_surf->tiled || sys_ubwc)))
                                        ? A830_TILE6_3
                                        : A830_TILE6_LINEAR;
    enum a830_a3xx_color_swap res_swap = (tile == A830_TILE6_3) ? A830_SWAP_WZYX : sys_info->swap;
    enum a830_a3xx_msaa_samples sys_samples = sys_surf ? map_msaa_samples_u32(sys_surf->sample_count) : A830_MSAA_ONE;
    uint64_t va = sys_surf ? surface_pixel_iova(sys_surf) : 0ULL;
    uint64_t flag_va = sys_ubwc ? surface_flag_iova(sys_surf) : 0ULL;
    uint32_t flag_pitch = sys_ubwc ? surface_flag_pitch_reg(sys_surf) : 0u;
    uint32_t pitch = sys_surf ? ((sys_surf->stride_bytes >> 6) & 0xFFFFu) : 0u;
    uint32_t sys_samples_n = (sys_surf && sys_surf->sample_count) ? sys_surf->sample_count : 1u;
    uint32_t sys_cpp = sys_info->bpp * sys_samples_n;
    const bool sys_rg8_1x = (sys_info->fmt == A830_FMT6_8_8_UNORM ||
                             sys_info->fmt == A830_FMT6_8_8_SNORM ||
                             sys_info->fmt == A830_FMT6_8_8_UINT ||
                             sys_info->fmt == A830_FMT6_8_8_SINT) && sys_samples_n == 1u;
    uint32_t arr_pitch = sys_surf ? a830_calc_arr_pitch_div64(sys_surf, tile, sys_cpp, sys_rg8_1x) : 0u;

    uint32_t sys_regs[8] = {
        a830_gen8_rb_resolve_system_buffer_info(tile, sys_ubwc ? 1u : 0u, sys_samples, res_swap, sys_info->fmt, 0u),
        (uint32_t)(va & 0xFFFFFFFFu),
        (uint32_t)(va >> 32),
        pitch,
        arr_pitch,
        (uint32_t)(flag_va & 0xFFFFFFFFu),
        (uint32_t)(flag_va >> 32),
        flag_pitch
    };
    emit_pkt4_fast(&p, A830_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO, sys_regs, 8u);

    if (clear_dw && (op_type == A830_BLIT_EVENT_CLEAR || op_type == A830_BLIT_EVENT_STORE_AND_CLEAR)) {
        emit_pkt4_fast(&p, A830_REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0, clear_dw, 4u);
    }

    bool is_int_fmt = (sys_info->a2d_out_type == A830_OUTPUT_IFMT_2D_UINT ||
                       sys_info->a2d_out_type == A830_OUTPUT_IFMT_2D_SINT);
    uint32_t sample0 = ((is_depth || is_int_fmt) && op_type != A830_BLIT_EVENT_CLEAR) ? 1u : 0u;
    uint32_t op_depth = (is_depth && op_type != A830_BLIT_EVENT_CLEAR) ? 1u : 0u;
    emit_reg_fast(&p, A830_REG_A6XX_RB_RESOLVE_OPERATION,
                  a830_gen8_rb_resolve_operation(op_type, sample0, op_depth,
                                                 clear_mask, 0u, buffer_id));
    emit_event7_fast(&p, A830_EV_CCU_RESOLVE);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

static bool a830_blit_can_resolve(uint32_t pixel_format) {
    switch (pixel_format) {
    case A830_FMT_A8_UNORM:
    case A830_FMT_R8_UNORM:
    case A830_FMT_RGBA8_UNORM:
    case A830_FMT_RGBA8_SRGB:
    case A830_FMT_BGRA8_UNORM:
    case A830_FMT_BGRA8_SRGB:
    case A830_FMT_RGB10A2_UNORM:
    case A830_FMT_BGR10A2_UNORM:
        return true;
    default:
        return false;
    }
}

static bool a830_surf_can_align_16x4(const a830_surface_desc_t *s, uint32_t bpp,
                                     uint32_t ax2, uint32_t ay2) {
    if (!s || !s->bo || s->bo->iova == 0u || bpp == 0u) return false;
    if (s->tiled != 0u) return true;
    uint64_t row_need = (uint64_t)(ax2 + 1u) * (uint64_t)bpp;
    if (s->stride_bytes < row_need) return false;
    return s->bo->size >= s->offset + (uint64_t)ay2 * (uint64_t)s->stride_bytes + row_need;
}

static a830_status_t emit_gmem_store_cp_blit_a830(a830_pm4_stream_t *stream,
                                                  const a830_surface_desc_t *dst_surf,
                                                  const a830_format_info_t *dst_info,
                                                  uint32_t gmem_offset,
                                                  uint32_t gmem_tile_w,
                                                  uint32_t gmem_cpp,
                                                  enum a830_a3xx_msaa_samples gmem_samples,
                                                  uint32_t wx,
                                                  uint32_t wy,
                                                  uint32_t rx0,
                                                  uint32_t ry0,
                                                  uint32_t rx1,
                                                  uint32_t ry1) {
    if (!stream || !dst_surf || !dst_info || !dst_surf->bo || dst_surf->bo->iova == 0u ||
        rx1 < rx0 || ry1 < ry0 || gmem_tile_w == 0u || gmem_cpp == 0u) {
        return A830_ERR_INVALID_ARG;
    }
    uint32_t gmem_pitch_bytes = gmem_tile_w * gmem_cpp;
    if ((gmem_pitch_bytes & 63u) != 0u) {
        return A830_ERR_INVALID_ARG;
    }
    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 80u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    emit_marker_fast(&p, A830_RM6_BLIT2DSCALE, false);
    emit_reg_fast(&p, A830_REG_A7XX_TPL1_A2D_WINDOW_OFFSET, a830_gen8_pack_xy14(wx, wy));
    emit_reg_fast(&p, A830_REG_A6XX_RB_A2D_PIXEL_CNTL, 0u);

    const bool dst_ubwc = (dst_surf->ubwc != 0u);
    enum a830_a6xx_tile_mode dtile = (dst_surf->tiled || dst_ubwc) ? A830_TILE6_3 : A830_TILE6_LINEAR;
    enum a830_a3xx_color_swap eff_dst_swap =
        (dtile != A830_TILE6_LINEAR) ? A830_SWAP_WZYX : dst_info->swap;
    bool is_int_fmt = (dst_info->a2d_out_type == A830_OUTPUT_IFMT_2D_UINT ||
                       dst_info->a2d_out_type == A830_OUTPUT_IFMT_2D_SINT);

    uint32_t blt_cntl = (((uint32_t)dst_info->fmt & 0xFFu) << 8) |
                        (0xFu << 20) |
                        (((uint32_t)dst_info->r2d_ifmt & 0x7u) << 24);
    emit_reg_fast(&p, A830_REG_A6XX_RB_A2D_BLT_CNTL, blt_cntl);
    emit_reg_fast(&p, A830_REG_GRAS_A2D_BLT_CNTL, blt_cntl);
    emit_reg_fast(&p, A830_REG_TPL1_A2D_BLT_CNTL, ((uint32_t)A830_TEX_2D & 0x7u) << 29);

    uint32_t sp_a2d = pack_sp_a2d_output_info_a830((uint32_t)dst_info->fmt, dst_info);
    emit_reg_fast(&p, A830_REG_A7XX_SP_A2D_OUTPUT_INFO, sp_a2d);

    enum a830_a6xx_format src_hw_fmt =
        (dst_info->fmt == A830_FMT6_10_10_10_2_UNORM_DEST) ? A830_FMT6_10_10_10_2_UNORM : dst_info->fmt;
    uint32_t samples_avg = (!is_int_fmt && !dst_info->is_depth) ? (1u << 18) : 0u;
    uint32_t src_info = ((uint32_t)src_hw_fmt & 0xFFu) |
                        (((uint32_t)A830_TILE6_2 & 0x3u) << 8) |
                        (((uint32_t)A830_SWAP_WZYX & 0x3u) << 10) |
                        (dst_info->is_srgb ? (1u << 13) : 0u) |
                        (((uint32_t)gmem_samples & 0x3u) << 14) |
                        samples_avg |
                        (1u << 20) | (1u << 22);
    uint64_t gmem_va = (uint64_t)gmem_offset;
    uint32_t src_regs[5] = {
        src_info,
        (dst_surf->width & 0x7FFFu) | ((dst_surf->height & 0x7FFFu) << 15),
        (uint32_t)(gmem_va & 0xFFFFFFFFu),
        (uint32_t)(gmem_va >> 32),
        ((gmem_pitch_bytes >> 6) & 0xFFFFu) << 9
    };
    emit_pkt4_fast(&p, A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO, src_regs, 5u);
    uint32_t zero_flags[3] = { 0u, 0u, 0u };
    emit_pkt4_fast(&p, A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE, zero_flags, 3u);

    uint64_t dst_va = surface_pixel_iova(dst_surf);
    uint64_t dst_flag_va = surface_flag_iova(dst_surf);
    uint32_t dst_flag_pitch = surface_flag_pitch_reg(dst_surf);
    uint32_t dst_info_val = ((uint32_t)dst_info->fmt & 0xFFu) |
                            (((uint32_t)dtile & 0x3u) << 8) |
                            (((uint32_t)eff_dst_swap & 0x3u) << 10) |
                            (dst_ubwc ? (1u << 12) : 0u) |
                            (dst_info->is_srgb ? (1u << 13) : 0u);
    uint32_t dst_regs[4] = {
        dst_info_val,
        (uint32_t)(dst_va & 0xFFFFFFFFu),
        (uint32_t)(dst_va >> 32),
        (dst_surf->stride_bytes >> 6) & 0xFFFFu
    };
    emit_pkt4_fast(&p, A830_REG_A6XX_RB_A2D_DEST_BUFFER_INFO, dst_regs, 4u);
    uint32_t dst_flags[3] = {
        dst_ubwc ? (uint32_t)(dst_flag_va & 0xFFFFFFFFu) : 0u,
        dst_ubwc ? (uint32_t)(dst_flag_va >> 32) : 0u,
        dst_ubwc ? dst_flag_pitch : 0u
    };
    emit_pkt4_fast(&p, A830_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE, dst_flags, 3u);

    uint32_t coords[6] = {
        (rx0 & 0x1FFFFu) << 8,
        (rx1 & 0x1FFFFu) << 8,
        (ry0 & 0x1FFFFu) << 8,
        (ry1 & 0x1FFFFu) << 8,
        a830_gen8_pack_xy14(rx0, ry0),
        a830_gen8_pack_xy14(rx1, ry1)
    };
    emit_pkt4_fast(&p, A830_REG_GRAS_A2D_SRC_XMIN, coords, 6u);
    emit_event7_fast(&p, A830_EV_CACHE_INVALIDATE7);
    emit_event7_fast(&p, A830_EV_CCU_RESOLVE_CLEAN);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    b6_on_wfi(stream);
    emit_pkt7_1_fast(&p, A830_CP_BLIT, (uint32_t)A830_BLIT_OP_SCALE);

    /* MAPS-B4: `CP_BLIT` reads GMEM at `gmem_offset = 0` asynchronously; without this fence the
     * same tile's depth `EV_CCU_RESOLVE` (or the next tile's `BLIT_EVENT_CLEAR` + 3D draw)
     * overwrites `gmem_offset = 0` with the clear colour while the BLIT is still reading it, and
     * the teardown `CCU_INVALIDATE_COLOR` discards the edge tile's unflushed Color CCU rows —
     * which blanks multi-tile GMEM passes (Maps 173 multi-tile MSAA, Torchlight 3D). Always on
     * unconditionally (edge tiles only). */
    emit_event7_fast(&p, A830_EV_CCU_RESOLVE_CLEAN);
    emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
    b6_on_ccu_clean(stream);
    emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_COLOR);
    b6_on_ccu_inv(stream);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    b6_on_wfi(stream);

    emit_reg_fast(&p, A830_REG_A7XX_TPL1_A2D_WINDOW_OFFSET, 0u);

    /* Q1 ③: restore BIN_RESOLVE marker for subsequent MRT/depth resolves in this tile. */
    emit_marker_fast(&p, A830_RM6_BIN_RESOLVE, true);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

a830_status_t a830_pm4_plan_gmem_pass(const a830_render_pass_desc_t *desc,
                                      a830_gmem_plan_t *out_plan) {
    if (!desc || !out_plan || desc->color_count > A830_MAX_COLOR_RTS ||
        desc->render_width == 0u || desc->render_height == 0u) {
        return A830_ERR_INVALID_ARG;
    }
    memset(out_plan, 0, sizeof(*out_plan));

    bool depth_present = (desc->depth_surface.bo != NULL) ||
                         ((desc->depth_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u &&
                          desc->depth_surface.format != A830_FMT_INVALID);
    bool stencil_present = (desc->stencil_surface.bo != NULL) ||
                           ((desc->stencil_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u &&
                            desc->stencil_surface.format != A830_FMT_INVALID);
    bool any_live_color = false;
    for (uint32_t i = 0; i < desc->color_count; i++) {
        if (!rp_color_slot_is_empty(desc, i)) {
            any_live_color = true;
            break;
        }
    }
    if (!any_live_color && !depth_present && !stencil_present) {
        return A830_ERR_INVALID_ARG;
    }

    a830_format_info_t rt_info[A830_MAX_COLOR_RTS];
    a830_format_info_t dinfo, sinfo;
    memset(rt_info, 0, sizeof(rt_info));
    memset(&dinfo, 0, sizeof(dinfo));
    memset(&sinfo, 0, sizeof(sinfo));

    bool any_missing_backing = false;
    bool has_memoryless = rp_has_memoryless_attachment(desc);
    uint32_t eff_samples = desc->sample_count ? desc->sample_count : 1u;
    bool has_resolve_action = ((desc->rp_flags & A830_RP_FLAG_HAS_RESOLVE) != 0u);

    for (uint32_t i = 0; i < desc->color_count; i++) {
        if (rp_color_slot_is_empty(desc, i)) continue;
        bool has_res_target = (desc->color_resolve[i].bo != NULL);
        if (has_res_target) {
            a830_format_info_t rinfo;
            a830_status_t rst = a830_pm4i_validate_surface(&desc->color_resolve[i], &rinfo);
            if (rst != A830_OK || rinfo.is_depth) {
                return A830_ERR_INVALID_ARG;
            }
            has_resolve_action = true;
        }
        if (desc->color[i].store_action == A830_STORE_MULTISAMPLE_RESOLVE ||
            desc->color[i].store_action == A830_STORE_STORE_AND_RESOLVE) {
            has_resolve_action = true;
        }
        bool backing = false;
        a830_status_t st = validate_rp_attachment(&desc->color[i].surface,
                                                  desc->color_surface_flags[i],
                                                  desc->color[i].load_action,
                                                  desc->color[i].store_action,
                                                  has_res_target,
                                                  false, false,
                                                  desc->render_width, desc->render_height,
                                                  &rt_info[i], &backing);
        if (st != A830_OK) {
            return st;
        }
        if (!backing) {
            any_missing_backing = true;
        }
        if (desc->color[i].surface.sample_count > eff_samples) {
            eff_samples = desc->color[i].surface.sample_count;
        }
    }

    if (depth_present) {
        bool dbacking = false;
        a830_status_t st = validate_rp_attachment(&desc->depth_surface,
                                                  desc->depth_surface_flags,
                                                  desc->depth_load_action,
                                                  desc->depth_store_action,
                                                  false, true, false,
                                                  desc->render_width, desc->render_height,
                                                  &dinfo, &dbacking);
        if (st != A830_OK) {
            return st;
        }
        if (!dbacking) {
            any_missing_backing = true;
        }
        if (desc->depth_surface.sample_count > eff_samples) {
            eff_samples = desc->depth_surface.sample_count;
        }
    } else if (desc->depth_load_action == A830_LOAD_CLEAR) {
        return A830_ERR_INVALID_ARG;
    }

    if (stencil_present) {
        bool sbacking = false;
        a830_status_t st = validate_rp_attachment(&desc->stencil_surface,
                                                  desc->stencil_surface_flags,
                                                  desc->stencil_load_action,
                                                  desc->stencil_store_action,
                                                  false, false, true,
                                                  desc->render_width, desc->render_height,
                                                  &sinfo, &sbacking);
        if (st != A830_OK) {
            return st;
        }
        if (!sbacking) {
            any_missing_backing = true;
        }
        if (desc->stencil_surface.sample_count > eff_samples) {
            eff_samples = desc->stencil_surface.sample_count;
        }
    } else if (desc->stencil_load_action == A830_LOAD_CLEAR && !depth_present) {
        return A830_ERR_INVALID_ARG;
    }

    /* Compute overflow-safe int64_t clamped render_area (0053) */
    int64_t ix0 = 0;
    int64_t iy0 = 0;
    int64_t ix1 = (int64_t)desc->render_width;
    int64_t iy1 = (int64_t)desc->render_height;
    if (desc->has_render_area != 0u) {
        int64_t ra_x0 = (int64_t)desc->render_area.x;
        int64_t ra_y0 = (int64_t)desc->render_area.y;
        int64_t ra_x1 = ra_x0 + (int64_t)desc->render_area.width;
        int64_t ra_y1 = ra_y0 + (int64_t)desc->render_area.height;
        if (ra_x0 > ix0) ix0 = ra_x0;
        if (ra_y0 > iy0) iy0 = ra_y0;
        if (ra_x1 < ix1) ix1 = ra_x1;
        if (ra_y1 < iy1) iy1 = ra_y1;
    }
    bool has_intersection = (ix1 > ix0 && iy1 > iy0);
    if (has_intersection) {
        out_plan->render_area.x = (uint32_t)ix0;
        out_plan->render_area.y = (uint32_t)iy0;
        out_plan->render_area.width = (uint32_t)(ix1 - ix0);
        out_plan->render_area.height = (uint32_t)(iy1 - iy0);
    }

    if (!rp_prefers_gmem_m3(desc)) {
        out_plan->valid = 1u;
        out_plan->use_gmem = 0u;
        out_plan->sysmem_fallback_reason = 1u; /* GMEM not enabled */
        return A830_OK;
    }

    /* fix8: A830 GMEM resolve writes/loads in 16x4 CCU blocks; demote unpadded
     * backed LINEAR attachments to SYSMEM (memoryless attachments have bo==NULL
     * and are never intercepted). */
    if (!any_missing_backing && !has_memoryless &&
        (desc->sample_count <= 1u) &&
        (desc->rp_flags & A830_RP_FLAG_HAS_RESOLVE) == 0u) {
        bool linear_16x4_ok = true;
        for (uint32_t i = 0u; i < desc->color_count && linear_16x4_ok; i++) {
            const a830_surface_desc_t *s = &desc->color[i].surface;
            if (s->bo != NULL && surface_iova(s) != 0ULL && !s->tiled) {
                uint32_t csamp = s->sample_count ? s->sample_count : eff_samples;
                if (eff_samples > csamp) csamp = eff_samples;
                uint32_t cpp = rt_info[i].bpp * csamp;
                const bool exact_store_ok = (csamp <= 1u) && (desc->color[i].load_action != A830_LOAD_LOAD);
                uint32_t req_stride = exact_store_ok ? (s->width * cpp) : (((s->width + 15u) & ~15u) * cpp);
                uint64_t req_bytes = exact_store_ok
                    ? ((uint64_t)(s->height > 0u ? (s->height - 1u) : 0u) * (uint64_t)s->stride_bytes + (uint64_t)req_stride)
                    : ((uint64_t)s->stride_bytes * (((uint64_t)s->height + 3ULL) & ~3ULL));
                if ((s->stride_bytes & 63u) != 0u || s->stride_bytes < req_stride ||
                    (s->bo->size > 0ULL && (s->offset > s->bo->size || req_bytes > s->bo->size - s->offset))) {
                    linear_16x4_ok = false;
                }
            }
            const a830_surface_desc_t *rs = &desc->color_resolve[i];
            if (linear_16x4_ok && rs->bo != NULL && surface_iova(rs) != 0ULL && !rs->tiled) {
                a830_format_info_t rinfo;
                if (a830_pm4i_validate_surface(rs, &rinfo) == A830_OK) {
                    uint32_t rcpp = rinfo.bpp * (rs->sample_count ? rs->sample_count : 1u);
                    uint32_t req_stride = ((rs->width + 15u) & ~15u) * rcpp;
                    uint64_t req_bytes = (uint64_t)rs->stride_bytes * (((uint64_t)rs->height + 3ULL) & ~3ULL);
                    if ((rs->stride_bytes & 63u) != 0u || rs->stride_bytes < req_stride ||
                        (rs->bo->size > 0ULL && (rs->offset > rs->bo->size || req_bytes > rs->bo->size - rs->offset))) {
                        linear_16x4_ok = false;
                    }
                }
            }
        }
        if (linear_16x4_ok && depth_present && desc->depth_surface.bo != NULL &&
            surface_iova(&desc->depth_surface) != 0ULL && !desc->depth_surface.tiled) {
            const a830_surface_desc_t *s = &desc->depth_surface;
            uint32_t dsamp = s->sample_count ? s->sample_count : eff_samples;
            if (eff_samples > dsamp) dsamp = eff_samples;
            uint32_t cpp = dinfo.bpp * dsamp;
            uint32_t req_stride = ((s->width + 15u) & ~15u) * cpp;
            uint64_t req_bytes = (uint64_t)s->stride_bytes * (((uint64_t)s->height + 3ULL) & ~3ULL);
            if ((s->stride_bytes & 63u) != 0u || s->stride_bytes < req_stride ||
                (s->bo->size > 0ULL && (s->offset > s->bo->size || req_bytes > s->bo->size - s->offset))) {
                linear_16x4_ok = false;
            }
        }
        if (linear_16x4_ok && stencil_present && desc->stencil_surface.bo != NULL &&
            surface_iova(&desc->stencil_surface) != 0ULL && !desc->stencil_surface.tiled) {
            const a830_surface_desc_t *s = &desc->stencil_surface;
            uint32_t ssamp = s->sample_count ? s->sample_count : eff_samples;
            if (eff_samples > ssamp) ssamp = eff_samples;
            uint32_t cpp = sinfo.bpp * ssamp;
            uint32_t req_stride = ((s->width + 15u) & ~15u) * cpp;
            uint64_t req_bytes = (uint64_t)s->stride_bytes * (((uint64_t)s->height + 3ULL) & ~3ULL);
            if ((s->stride_bytes & 63u) != 0u || s->stride_bytes < req_stride ||
                (s->bo->size > 0ULL && (s->offset > s->bo->size || req_bytes > s->bo->size - s->offset))) {
                linear_16x4_ok = false;
            }
        }
        if (!linear_16x4_ok) {
            out_plan->valid = 1u;
            out_plan->use_gmem = 0u;
            out_plan->sysmem_fallback_reason = 3u; /* LINEAR attachment not 16x4 CCU-safe */
            return A830_OK;
        }
    }

    /* Adreno 830 12 MiB GMEM (0x9CC000 usable): first check if the whole RT aligned
     * to A830's 96x32 (or 192x32 for 1 Bpp) hardware bin granularity fits in a single
     * 1x1 tile; otherwise pick the largest fitting bin from k_cand_w/k_cand_h so phone
     * displays (1206x2622) stay 2-4 tiles and narrow tall targets avoid extra splits. */
    static const uint32_t k_cand_w[31] = { 1344u, 1248u, 1152u, 1344u, 1152u,  960u,
                                           1248u, 1248u, 1344u,
                                            960u,  768u,  768u,  576u,  768u,  576u, 384u, 576u,
                                            288u,  384u,  384u,  288u,  192u,  192u, 288u,  192u,
                                             96u,  192u,   96u,   96u,   96u,   96u };
    static const uint32_t k_cand_h[31] = { 1312u, 1312u, 1312u, 1024u, 1024u, 1024u,
                                            896u,  672u,  608u,
                                            512u,  512u,  384u,  512u,  256u,  384u, 512u, 256u,
                                            512u,  256u,  128u,  256u,  512u,  256u, 128u,  128u,
                                            256u,   64u,  128u,   96u,   64u,   32u };

    /* B6-3b (agy ruling D6a): min single-pixel byte count across all
     * GMEM-resident attachments (tu_pass.h min_cpp semantics). The candidate
     * loop enforces (tw * min_cpp) % 64 == 0 (64B pitch alignment); with
     * min_cpp == 1 (Stencil8 / R8-type attachment) that forces tw % 192 == 0,
     * excluding 96 and 288. */
    uint32_t min_cpp = 0u;
    for (uint32_t i = 0u; i < desc->color_count; i++) {
        if (rp_color_slot_is_empty(desc, i)) continue;
        uint32_t csamp = desc->color[i].surface.sample_count
                             ? desc->color[i].surface.sample_count
                             : eff_samples;
        if (eff_samples > csamp) csamp = eff_samples;
        uint32_t cpp = rt_info[i].bpp * csamp;
        if (min_cpp == 0u || cpp < min_cpp) min_cpp = cpp;
    }
    if (depth_present) {
        uint32_t dsamp = desc->depth_surface.sample_count
                             ? desc->depth_surface.sample_count
                             : eff_samples;
        if (eff_samples > dsamp) dsamp = eff_samples;
        uint32_t cpp = dinfo.bpp * dsamp;
        if (min_cpp == 0u || cpp < min_cpp) min_cpp = cpp;
    }
    if (stencil_present) {
        uint32_t ssamp = desc->stencil_surface.sample_count
                             ? desc->stencil_surface.sample_count
                             : eff_samples;
        if (eff_samples > ssamp) ssamp = eff_samples;
        uint32_t cpp = sinfo.bpp * ssamp;
        if (min_cpp == 0u || cpp < min_cpp) min_cpp = cpp;
    }
    if (min_cpp == 0u) min_cpp = 4u; /* no attachments: conservative default (ruling) */

    bool found_bin = false;
    uint32_t chosen_w = 0u;
    uint32_t chosen_h = 0u;
    uint64_t chosen_used = 0u;
    uint32_t tmp_coff[A830_MAX_COLOR_RTS];
    uint32_t tmp_ccpp[A830_MAX_COLOR_RTS];
    uint32_t tmp_doff = 0u, tmp_dcpp = 0u;
    uint32_t tmp_soff = 0u, tmp_scpp = 0u;

    /* Index 0 tests an exact 1x1 aligned single-tile bin (e.g. 192x192 3-MRT+DS
     * = 624 KiB -> 1 tile instead of 192x128 + 192x64 = 2 tiles); indices 1..31
     * scan k_cand_w/k_cand_h for multi-tile render targets. */
    uint32_t single_align_w = (min_cpp == 1u) ? 192u : 96u;
    uint32_t single_w = ((desc->render_width + single_align_w - 1u) / single_align_w) * single_align_w;
    uint32_t single_h = ((desc->render_height + 31u) / 32u) * 32u;
    if (single_w == 0u) single_w = single_align_w;
    if (single_h == 0u) single_h = 32u;

    for (uint32_t c = 0u; c <= 31u; c++) {
        uint32_t tw, th;
        if (c == 0u) {
            if (single_w > 1344u || single_h > 1312u) continue;
            tw = single_w;
            th = single_h;
        } else {
            tw = k_cand_w[c - 1u];
            th = k_cand_h[c - 1u];
        }
        /* B6-3b (agy ruling D6a): 64B pitch alignment filter — with min_cpp == 1
         * this forces tw % 192 == 0 (skips 96 and 288); cpp >= 2 keeps all
         * candidate widths (96/192/288/384 all 64B-aligned). */
        if (((tw * min_cpp) % 64u) != 0u) continue;
        /* fix11 B1: when any effective attachment has gmem_cpp == 1 (1x A8/R8),
         * enforce tile_w multiple of lcm(96, 64) = 192 explicitly so every
         * (tile_w * gmem_cpp) stays 64B pitch-aligned. */
        if (min_cpp == 1u && (tw % 192u) != 0u) continue;
        if (c > 0u) {
            /* Multi-tile candidate guards: avoid oversized bins on tiny targets. */
            if (desc->render_width <= 96u && tw > 96u && ((96u * min_cpp) % 64u) == 0u) continue;
            if (desc->render_width <= 192u && tw > 192u) continue;
            if (desc->render_height <= 32u && th > 32u && ((96u * min_cpp) % 64u) == 0u) continue;
            if (desc->render_height <= 64u && th > 64u) continue;
            if (desc->render_width <= 384u && tw > 384u) continue;
            if (desc->render_height <= 256u && th > 256u) continue;
            const uint64_t rt_pixels = (uint64_t)desc->render_width * (uint64_t)desc->render_height;
            if ((tw > 960u || th > 512u) && rt_pixels <= 1048576ULL) continue;
            if (desc->render_width <= 960u && tw > 960u) continue;
            if (desc->render_height <= 512u && th > 512u) continue;
            if (desc->render_height <= 1024u && th > 1024u) continue;
        }

        uint64_t pixels = (uint64_t)tw * (uint64_t)th;
        uint64_t off = 0u;
        memset(tmp_coff, 0, sizeof(tmp_coff));
        memset(tmp_ccpp, 0, sizeof(tmp_ccpp));
        tmp_doff = 0u;
        tmp_dcpp = 0u;
        tmp_soff = 0u;
        tmp_scpp = 0u;

        bool overflow = false;
        for (uint32_t i = 0; i < desc->color_count; i++) {
            if (rp_color_slot_is_empty(desc, i)) continue;
            uint32_t csamp = desc->color[i].surface.sample_count
                                 ? desc->color[i].surface.sample_count
                                 : eff_samples;
            if (eff_samples > csamp) csamp = eff_samples;
            uint32_t cpp = rt_info[i].bpp * csamp;
            uint64_t bytes = pixels * (uint64_t)cpp;
            uint64_t abytes = a830_align_up_gmem_a830(bytes);
            if (off > UINT64_MAX - abytes) {
                overflow = true;
                break;
            }
            tmp_coff[i] = (uint32_t)off;
            tmp_ccpp[i] = cpp;
            off += abytes;
        }
        if (!overflow && depth_present) {
            uint32_t dsamp = desc->depth_surface.sample_count
                                 ? desc->depth_surface.sample_count
                                 : eff_samples;
            if (eff_samples > dsamp) dsamp = eff_samples;
            uint32_t dcpp = dinfo.bpp * dsamp;
            uint64_t bytes = pixels * (uint64_t)dcpp;
            uint64_t abytes = a830_align_up_gmem_a830(bytes);
            if (off > UINT64_MAX - abytes) {
                overflow = true;
            } else {
                tmp_doff = (uint32_t)off;
                tmp_dcpp = dcpp;
                off += abytes;
            }
        }
        if (!overflow && stencil_present) {
            uint32_t ssamp = desc->stencil_surface.sample_count
                                 ? desc->stencil_surface.sample_count
                                 : eff_samples;
            if (eff_samples > ssamp) ssamp = eff_samples;
            uint32_t scpp = sinfo.bpp * ssamp;
            uint64_t bytes = pixels * (uint64_t)scpp;
            uint64_t abytes = a830_align_up_gmem_a830(bytes);
            if (off > UINT64_MAX - abytes) {
                overflow = true;
            } else {
                tmp_soff = (uint32_t)off;
                tmp_scpp = scpp;
                off += abytes;
            }
        }

        /* Cap GMEM attachments below the A830 CCU/VPC carveout (0x9CC000) */
        if (!overflow && off <= (uint64_t)A830_GMEM_DEPTH_CCU_OFFSET) {
            found_bin = true;
            chosen_w = tw;
            chosen_h = th;
            chosen_used = off;
            break;
        }
    }

    if (!found_bin) {
        /* 0052: memoryless attachments without backing BO cannot spill to sysmem */
        if (any_missing_backing || has_memoryless) {
            memset(out_plan, 0, sizeof(*out_plan));
            return A830_ERR_CAPACITY;
        }
        out_plan->valid = 1u;
        out_plan->use_gmem = 0u;
        out_plan->sysmem_fallback_reason = 2u; /* GMEM footprint exceeds usable GMEM */
        return A830_OK;
    }

    out_plan->valid = 1u;
    out_plan->use_gmem = 1u;
    out_plan->tile_w = chosen_w;
    out_plan->tile_h = chosen_h;
    out_plan->nbins_x = (desc->render_width + chosen_w - 1u) / chosen_w;
    out_plan->nbins_y = (desc->render_height + chosen_h - 1u) / chosen_h;
    for (uint32_t i = 0; i < desc->color_count; i++) {
        out_plan->color_gmem_offset[i] = tmp_coff[i];
        out_plan->color_gmem_cpp[i] = tmp_ccpp[i];
    }
    out_plan->depth_gmem_offset = tmp_doff;
    out_plan->depth_gmem_cpp = tmp_dcpp;
    out_plan->stencil_gmem_offset = tmp_soff;
    out_plan->stencil_gmem_cpp = tmp_scpp;
    out_plan->gmem_bytes_used = (uint32_t)chosen_used;
    out_plan->sysmem_fallback_reason = 0u;

    /* 0053 A8XX render-area tile cull: strictly single-sampled, color-only,
     * no resolve, no queries, no secondary cmdbuf, valid render_area. */
    bool can_tile_cull = ((desc->rp_flags & A830_RP_FLAG_TILE_CULL) != 0u) &&
                         (eff_samples <= 1u) &&
                         !depth_present &&
                         !stencil_present &&
                         !has_resolve_action &&
                         ((desc->rp_flags & A830_RP_FLAG_HAS_QUERIES) == 0u) &&
                         ((desc->rp_flags & A830_RP_FLAG_SECONDARY) == 0u) &&
                         (desc->has_render_area != 0u);

    if (can_tile_cull) {
        out_plan->tile_cull_enabled = 1u;
        if (!has_intersection) {
            out_plan->active_bin_x0 = 0u;
            out_plan->active_bin_y0 = 0u;
            out_plan->active_bin_x1 = 0u;
            out_plan->active_bin_y1 = 0u;
        } else {
            uint32_t ax0 = (uint32_t)(ix0 / (int64_t)chosen_w);
            uint32_t ay0 = (uint32_t)(iy0 / (int64_t)chosen_h);
            uint32_t ax1 = (uint32_t)((ix1 + (int64_t)chosen_w - 1) / (int64_t)chosen_w);
            uint32_t ay1 = (uint32_t)((iy1 + (int64_t)chosen_h - 1) / (int64_t)chosen_h);
            if (ax1 > out_plan->nbins_x) ax1 = out_plan->nbins_x;
            if (ay1 > out_plan->nbins_y) ay1 = out_plan->nbins_y;
            out_plan->active_bin_x0 = ax0;
            out_plan->active_bin_y0 = ay0;
            out_plan->active_bin_x1 = ax1;
            out_plan->active_bin_y1 = ay1;
        }
    } else {
        out_plan->tile_cull_enabled = 0u;
        out_plan->active_bin_x0 = 0u;
        out_plan->active_bin_y0 = 0u;
        out_plan->active_bin_x1 = out_plan->nbins_x;
        out_plan->active_bin_y1 = out_plan->nbins_y;
    }

    return A830_OK;
}

/* ==========================================================================
 * Stage C-C3 2a (AGX-RULING-StageC-C3-MEMOBJ.md §1): GMEM fb-fetch bindless
 * texture descriptor (A8XX_TEX_MEMOBJ_0..7 + desc[8..15]=0).
 *
 * Key ruled truths (never guessed; cross-checked fd6_gmem.cc / tu_clear_blit.cc):
 *  - base_addr = color_gmem_offset[rt_idx]; gmem_base_iova (0x04000000) is
 *    deliberately NOT added (A8XX TILE6_2 TPL1 addresses GMEM by pure internal
 *    byte offset; adding 0x04000000 would read 64MiB out of bounds).
 *  - width/height = full render surface (ir3 fb-read uses full-screen fragcoord,
 *    not tile_w/tile_h).
 *  - swap forced WZYX(0); swiz = (X,Y,Z,W); tile_mode = TILE6_2; flag_en/prt_en/
 *    tile_all = 0; srgb from rt_info; tex_line_offset_bits = tile_w*cpp*8.
 * ========================================================================== */
void a830_pm4_build_fbfetch_tex_desc(const a830_gmem_plan_t *plan,
                                     const a830_render_pass_desc_t *desc,
                                     const a830_format_info_t *rt_info,
                                     uint32_t eff_samples,
                                     uint32_t rt_idx,
                                     uint32_t out_dw[16])
{
    const a830_surface_desc_t *surf = &desc->color[rt_idx].surface;
    const uint64_t base_addr = (uint64_t)plan->color_gmem_offset[rt_idx];
    const uint32_t depth = (surf->array_layers > 0u) ? surf->array_layers : 1u;
    const uint32_t rt_samples = (surf->sample_count != 0u) ? surf->sample_count : eff_samples;
    const enum a830_a3xx_msaa_samples msaa =
        (rt_samples >= 8u) ? A830_MSAA_EIGHT :
        (rt_samples >= 4u) ? A830_MSAA_FOUR  :
        (rt_samples >= 2u) ? A830_MSAA_TWO   : A830_MSAA_ONE;
    const uint32_t tex_line_bits = plan->tile_w * plan->color_gmem_cpp[rt_idx] * 8u;

    memset(out_dw, 0, sizeof(uint32_t) * 16u); /* desc[8..15] = 0 */
    if (plan->color_gmem_cpp[rt_idx] == 0u || surf->format == A830_FMT_INVALID) {
        return;
    }
    /* G-P0-10: A8_UNORM stores alpha in channel X in GMEM (WZYX), so fb_fetch must swizzle (0,0,0,X). */
    const bool is_a8 = (surf->format == A830_FMT_A8_UNORM);
    const enum a830_gen8_tex_swiz swz_r = is_a8 ? A830_GEN8_SWIZ_ZERO : A830_GEN8_SWIZ_X;
    const enum a830_gen8_tex_swiz swz_g = is_a8 ? A830_GEN8_SWIZ_ZERO : A830_GEN8_SWIZ_Y;
    const enum a830_gen8_tex_swiz swz_b = is_a8 ? A830_GEN8_SWIZ_ZERO : A830_GEN8_SWIZ_Z;
    const enum a830_gen8_tex_swiz swz_a = is_a8 ? A830_GEN8_SWIZ_X    : A830_GEN8_SWIZ_W;
    out_dw[0] = a830_gen8_tex_memobj_0(base_addr);
    out_dw[1] = a830_gen8_tex_memobj_1(base_addr, A830_TEX_2D, depth);
    out_dw[2] = a830_gen8_tex_memobj_2(desc->render_width, desc->render_height, msaa);
    /* Mesa fdl/fd6_format_table.c:209-210: TPL1 texture sampling uses FMT6_10_10_10_2_UNORM
     * (0x36) while RB RT/resolve uses _DEST (0x37). */
    const enum a830_a6xx_format fbfmt =
        (rt_info[rt_idx].fmt == A830_FMT6_10_10_10_2_UNORM_DEST) ?
            A830_FMT6_10_10_10_2_UNORM : rt_info[rt_idx].fmt;
    out_dw[3] = a830_gen8_tex_memobj_3(fbfmt, A830_SWAP_WZYX,
                                       swz_r, swz_g, swz_b, swz_a);
    out_dw[4] = a830_gen8_tex_memobj_4(A830_TILE6_2, 0u, 0u, 0u,
                                       rt_info[rt_idx].is_srgb ? 1u : 0u, 0ULL);
    out_dw[5] = a830_gen8_tex_memobj_5(0ULL, 0u, 0u, 0u);
    out_dw[6] = a830_gen8_tex_memobj_6(tex_line_bits, 0u, 0u);
    out_dw[7] = a830_gen8_tex_memobj_7(0u, 0u, 0u);
}

a830_status_t a830_pm4_build_fbfetch_desc_table(const a830_gmem_plan_t *plan,
                                                const a830_render_pass_desc_t *desc,
                                                const a830_format_info_t *rt_info,
                                                uint32_t eff_samples,
                                                uint32_t out_table_dwords[1008u])
{
    /* G-P0-1: Only zero unused prefix once and populate fb-read slots 55..62 (512 B active). */
    memset(out_table_dwords, 0, sizeof(uint32_t) * (55u * 16u));
    memset(&out_table_dwords[55u * 16u], 0, sizeof(uint32_t) * (8u * 16u));
    for (uint32_t rt = 0u; rt < desc->color_count && rt < A830_MAX_COLOR_RTS; rt++) {
        if (plan->color_gmem_cpp[rt] == 0u || desc->color[rt].surface.format == A830_FMT_INVALID) {
            continue;
        }
        a830_pm4_build_fbfetch_tex_desc(plan, desc, rt_info, eff_samples, rt,
                                        &out_table_dwords[(55u + rt) * 16u]);
    }
    return A830_OK;
}

a830_status_t a830_pm4_emit_fbfetch_bindless(a830_pm4_stream_t *stream,
                                             uint64_t desc_bo_iova)
{
    /* PKT4(SP_GFX_BINDLESS_BASE(4)=0xAB12, 2): DESC_SIZE=64B(3) in low 2 bits. */
    uint32_t base_dw[2];
    base_dw[0] = (uint32_t)((desc_bo_iova & ~0x3ULL) | A830_A6XX_BINDLESS_DESC_64B);
    base_dw[1] = (uint32_t)(desc_bo_iova >> 32);
    a830_status_t st = a830_pm4_emit_pkt4(stream,
                                          A830_REG_A7XX_SP_GFX_BINDLESS_BASE(4u),
                                          base_dw, 2u);
    if (st != A830_OK) return st;
    /* PKT4(SP_GFX_BINDLESS_INVALIDATE=0xAB08, 1) = 1 : flush descriptor cache. */
    return a830_pm4_emit_reg(stream, A830_REG_SP_GFX_BINDLESS_INVALIDATE, 1u);
}

a830_status_t a830_pm4_build_fbfetch_tex_desc_for_rp(const a830_gmem_plan_t *plan,
                                                     const a830_render_pass_desc_t *desc,
                                                     uint32_t rt_idx,
                                                     uint32_t out_dw[16])
{
    if (!plan || !desc || !out_dw || rt_idx >= desc->color_count || rt_idx >= A830_MAX_COLOR_RTS) {
        return A830_ERR_INVALID_ARG;
    }
    /* G-P0-10: Sparse nil / Memoryless MRT slot yields an all-zero descriptor instead of failing the pass. */
    if (desc->color[rt_idx].surface.format == A830_FMT_INVALID || plan->color_gmem_cpp[rt_idx] == 0u) {
        memset(out_dw, 0, sizeof(uint32_t) * 16u);
        return A830_OK;
    }
    a830_format_info_t rt_info[A830_MAX_COLOR_RTS];
    memset(rt_info, 0, sizeof(rt_info));
    if (desc->color[rt_idx].surface.bo != NULL) {
        a830_status_t vst = a830_pm4i_validate_surface(&desc->color[rt_idx].surface, &rt_info[rt_idx]);
        if (vst != A830_OK) return vst;
    } else {
        a830_status_t fst = a830_map_pixel_format(desc->color[rt_idx].surface.format, &rt_info[rt_idx]);
        if (fst != A830_OK) return fst;
    }
    const uint32_t eff_samples = (desc->sample_count != 0u) ? desc->sample_count : 1u;
    a830_pm4_build_fbfetch_tex_desc(plan, desc, rt_info, eff_samples, rt_idx, out_dw);
    return A830_OK;
}
static bool gmem_tile_clipped_rect(const a830_render_pass_desc_t *desc,
                                   const a830_gmem_plan_t *plan,
                                   uint32_t tile_x,
                                   uint32_t tile_y,
                                   uint32_t *out_wx,
                                   uint32_t *out_wy,
                                   uint32_t *out_rx0,
                                   uint32_t *out_ry0,
                                   uint32_t *out_rx1,
                                   uint32_t *out_ry1) {
    uint32_t bin_w = plan->tile_w ? plan->tile_w : 96u;
    uint32_t bin_h = plan->tile_h ? plan->tile_h : 32u;
    uint64_t wx = (uint64_t)tile_x * (uint64_t)bin_w;
    uint64_t wy = (uint64_t)tile_y * (uint64_t)bin_h;
    if (wx >= desc->render_width || wy >= desc->render_height) {
        *out_wx = *out_wy = *out_rx0 = *out_ry0 = *out_rx1 = *out_ry1 = 0u;
        return false;
    }

    uint64_t tx0 = wx;
    uint64_t ty0 = wy;
    uint64_t tx1 = wx + (uint64_t)bin_w - 1ULL;
    uint64_t ty1 = wy + (uint64_t)bin_h - 1ULL;
    if (tx1 >= desc->render_width) tx1 = (uint64_t)desc->render_width - 1ULL;
    if (ty1 >= desc->render_height) ty1 = (uint64_t)desc->render_height - 1ULL;

    if (plan->tile_cull_enabled) {
        if (plan->render_area.width == 0u || plan->render_area.height == 0u) {
            *out_wx = *out_wy = *out_rx0 = *out_ry0 = *out_rx1 = *out_ry1 = 0u;
            return false;
        }
        uint64_t ax0 = (uint64_t)plan->render_area.x;
        uint64_t ay0 = (uint64_t)plan->render_area.y;
        uint64_t ax1 = ax0 + (uint64_t)plan->render_area.width - 1ULL;
        uint64_t ay1 = ay0 + (uint64_t)plan->render_area.height - 1ULL;
        if (ax0 > tx1 || ay0 > ty1 || ax1 < tx0 || ay1 < ty0) {
            *out_wx = *out_wy = *out_rx0 = *out_ry0 = *out_rx1 = *out_ry1 = 0u;
            return false;
        }
    }

    *out_wx = (uint32_t)wx;
    *out_wy = (uint32_t)wy;
    *out_rx0 = (uint32_t)tx0;
    *out_ry0 = (uint32_t)ty0;
    *out_rx1 = (uint32_t)tx1;
    *out_ry1 = (uint32_t)ty1;
    return true;
}

/* B6-3a: state-aware pass/tile-begin barrier. Replaces the unconditional
 * a830_pm4_emit_gmem_sysmem_barrier(stream, use_gmem, true, true, false) in
 * emit_rp_begin_internal. mode<7: baseline bytes. mode>=7: skip CCU
 * clean/invalidate events proven redundant by barrier_state (B3, in-pass and
 * out-of-pass); mode>=8: full skip when the target region is already coherent
 * (the draw_idx==0 skip) and a single trailing WFI instead of WMW+WFI+WFME
 * (B4). The CCU region switch itself is never skipped unless the whole
 * barrier is skipped (region already matches and coherent). */
static a830_status_t emit_pass_begin_barrier(a830_pm4_stream_t *stream, bool use_gmem) {
    uint32_t s = stream->barrier_state;
    bool ccu_coherent = (s & A830_BARRIER_STATE_CCU_FLUSHED) != 0u &&
                        (s & A830_BARRIER_STATE_CCU_INVALIDATED) != 0u &&
                        (s & A830_BARRIER_STATE_WFI_DONE) != 0u;
    bool region_ok = use_gmem ? ((s & A830_BARRIER_STATE_CCU_GMEM_REGION) != 0u)
                              : ((s & A830_BARRIER_STATE_CCU_GMEM_REGION) == 0u);
    bool skip_inv = (s & A830_BARRIER_STATE_CCU_INVALIDATED) != 0u &&
                    (s & A830_BARRIER_STATE_WFI_DONE) != 0u;
    a830_status_t st;

    if (!use_gmem &&
        (s & A830_BARRIER_STATE_SYSMEM_CARVEOUT_READY) != 0u &&
        (s & A830_BARRIER_STATE_CCU_GMEM_REGION) == 0u) {
        /* Phase 7 SYSMEM Turbo: already in SYSMEM CCU & VPC carveout. */
        return A830_OK;
    }

    if (ccu_coherent && region_ok) {
        return A830_OK; /* fully redundant: zero packets (B4 draw_idx==0 skip) */
    }

    pm4_block_t blk;
    st = a830_pm4_begin_block(stream, 32u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;

    if (!ccu_coherent) {
        emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
        b6_on_ccu_clean(stream);
        emit_event7_fast(&p, A830_EV_CCU_CLEAN_DEPTH);
        b6_on_ccu_clean(stream);
    }
    if (!skip_inv) {
        emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_COLOR);
        b6_on_ccu_inv(stream);
        emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_DEPTH);
        b6_on_ccu_inv(stream);
    }

    /* B4: single trailing WFI (subsumes WMW for preceding clean/inv writeback). */
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    b6_on_wfi(stream);

    emit_ccu_cntl_fast(&p, stream, use_gmem);
    emit_vpc_gmem_carveout_fast(&p, stream, use_gmem);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

typedef enum {
    A830_GMEM_PHASE_PASS_ONLY = 1, /* Pass/Segment 级单次进入与退出 GMEM（含 SYSMEM） */
    A830_GMEM_PHASE_TILE_FAST = 2, /* Per-Tile 轻量 bin 渲染与并发 resolve */
} a830_gmem_phase_t;

/* MAPS-B2/B3 helpers (AUDIT-LIVE-MAPS-PM4-BLACKSCREEN \u00a73 Fixes 2/3). */

/* MAPS-B2: one A2D `BLIT_OP_SCALE` resolve of an MSAA SYSMEM source into its 1x target,
 * mirroring pm4-a740 sysmem_3d.cpp:1596-1797 `emit_sysmem_msaa_resolve` with the A830
 * register packing of `emit_gmem_store_cp_blit_a830` above (Mesa tu_clear_blit.cc
 * store_cp_blit / fd6_view.cc). The caller owns the pre/post CCU sync. */
static a830_status_t emit_sysmem_msaa_resolve_blit_a830(a830_pm4_stream_t *stream,
                                                        const a830_surface_desc_t *src,
                                                        const a830_format_info_t *sinfo,
                                                        const a830_surface_desc_t *dst,
                                                        const a830_format_info_t *dinfo,
                                                        uint32_t rw, uint32_t rh,
                                                        uint32_t samples) {
    if (!stream || !src || !src->bo || src->bo->iova == 0u ||
        !dst || !dst->bo || dst->bo->iova == 0u ||
        !sinfo || !dinfo || rw == 0u || rh == 0u || samples < 2u) {
        return A830_ERR_INVALID_ARG;
    }
    uint64_t src_va = surface_pixel_iova(src);
    uint64_t dst_va = surface_pixel_iova(dst);
    uint64_t dst_flag_va = surface_flag_iova(dst);
    uint32_t dst_flag_pitch = surface_flag_pitch_reg(dst);
    const bool dst_ubwc = (dst->ubwc != 0u);
    if ((src_va & 0x3FULL) != 0u || (dst_va & 0x3FULL) != 0u) {
        return A830_ERR_INVALID_ARG;
    }
    /* MT-B2: rect must fit both surfaces (GRAS_A2D_DEST_BR OOB-SMMU guard). */
    if (rw > src->width || rh > src->height || rw > dst->width || rh > dst->height) {
        return A830_ERR_INVALID_ARG;
    }
    enum a830_a6xx_tile_mode stile = src->tiled ? A830_TILE6_3 : A830_TILE6_LINEAR;
    enum a830_a6xx_tile_mode dtile = (dst->tiled || dst_ubwc) ? A830_TILE6_3 : A830_TILE6_LINEAR;
    /* Mesa fd6_pipe2swap: tiled always WZYX; linear preserves the format swap. */
    enum a830_a3xx_color_swap src_swap = (stile != A830_TILE6_LINEAR) ? A830_SWAP_WZYX : sinfo->swap;
    enum a830_a3xx_color_swap dst_swap = (dtile != A830_TILE6_LINEAR) ? A830_SWAP_WZYX : dinfo->swap;
    bool is_int_fmt = (sinfo->a2d_out_type == A830_OUTPUT_IFMT_2D_UINT ||
                       sinfo->a2d_out_type == A830_OUTPUT_IFMT_2D_SINT);

    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 64u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    emit_marker_fast(&p, A830_RM6_BLIT2DSCALE, false);
    /* MT-B2: defensive A2D window scissor/offset (emit_clear_2d_raw parity). */
    emit_window_scissor_fast(&p, 0u, 0u, rw - 1u, rh - 1u);
    emit_window_offset_fast(&p, 0u, 0u);
    emit_reg_fast(&p, A830_REG_A6XX_RB_A2D_PIXEL_CNTL, 0u);
    uint32_t blt_cntl = (((uint32_t)dinfo->fmt & 0xFFu) << 8) |
                        (0xFu << 20) |
                        (((uint32_t)dinfo->r2d_ifmt & 0x7u) << 24);
    emit_reg_fast(&p, A830_REG_A6XX_RB_A2D_BLT_CNTL, blt_cntl);
    emit_reg_fast(&p, A830_REG_GRAS_A2D_BLT_CNTL, blt_cntl);
    emit_reg_fast(&p, A830_REG_TPL1_A2D_BLT_CNTL,
                  ((uint32_t)A830_TEX_2D & 0x7u) << 29);
    uint32_t sp_a2d = pack_sp_a2d_output_info_a830((uint32_t)sinfo->fmt, dinfo);
    emit_reg_fast(&p, A830_REG_A7XX_SP_A2D_OUTPUT_INFO, sp_a2d);

    /* SRC = the MSAA surface; SAMPLES_AVERAGE only for non-integer formats
     * (Mesa tu_clear_blit.cc:6052-6053: pure-integer resolves pick sample 0). MT-B2: TPL1
     * source uses FMT6_10_10_10_2_UNORM (0x36) where RB/A2D dest carries the RB-only _DEST
     * (0x37) — macOS EDR BGR10A2 CAMetalLayer (reference :2436-2437 / :2911). */
    enum a830_a6xx_format src_hw_fmt =
        (sinfo->fmt == A830_FMT6_10_10_10_2_UNORM_DEST) ? A830_FMT6_10_10_10_2_UNORM : sinfo->fmt;
    uint32_t samples_avg = !is_int_fmt ? (1u << 18) : 0u;
    uint32_t src_info = ((uint32_t)src_hw_fmt & 0xFFu) |
                        (((uint32_t)stile & 0x3u) << 8) |
                        (((uint32_t)src_swap & 0x3u) << 10) |
                        (sinfo->is_srgb ? (1u << 13) : 0u) |
                        (((uint32_t)map_msaa_samples_u32(samples) & 0x3u) << 14) |
                        samples_avg |
                        (1u << 20) | (1u << 22);
    uint32_t src_regs[5] = {
        src_info,
        (src->width & 0x7FFFu) | ((src->height & 0x7FFFu) << 15),
        (uint32_t)(src_va & 0xFFFFFFFFu),
        (uint32_t)(src_va >> 32),
        ((src->stride_bytes >> 6) & 0xFFFFu) << 9
    };
    emit_pkt4_fast(&p, A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO, src_regs, 5u);
    uint32_t zero_flags[3] = { 0u, 0u, 0u };
    emit_pkt4_fast(&p, A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE, zero_flags, 3u);

    /* DEST = the 1x resolve target (the SAMPLES field stays 0 = MSAA_ONE). */
    uint32_t dst_info_val = ((uint32_t)dinfo->fmt & 0xFFu) |
                            (((uint32_t)dtile & 0x3u) << 8) |
                            (((uint32_t)dst_swap & 0x3u) << 10) |
                            (dst_ubwc ? (1u << 12) : 0u) |
                            (dinfo->is_srgb ? (1u << 13) : 0u);
    uint32_t dst_regs[4] = {
        dst_info_val,
        (uint32_t)(dst_va & 0xFFFFFFFFu),
        (uint32_t)(dst_va >> 32),
        (dst->stride_bytes >> 6) & 0xFFFFu
    };
    emit_pkt4_fast(&p, A830_REG_A6XX_RB_A2D_DEST_BUFFER_INFO, dst_regs, 4u);
    uint32_t dst_flags[3] = {
        dst_ubwc ? (uint32_t)(dst_flag_va & 0xFFFFFFFFu) : 0u,
        dst_ubwc ? (uint32_t)(dst_flag_va >> 32) : 0u,
        dst_ubwc ? dst_flag_pitch : 0u
    };
    emit_pkt4_fast(&p, A830_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE, dst_flags, 3u);

    uint32_t coords[6] = {
        0u,
        ((rw - 1u) & 0x1FFFFu) << 8,
        0u,
        ((rh - 1u) & 0x1FFFFu) << 8,
        a830_gen8_pack_xy14(0u, 0u),
        a830_gen8_pack_xy14(rw - 1u, rh - 1u)
    };
    emit_pkt4_fast(&p, A830_REG_GRAS_A2D_SRC_XMIN, coords, 6u);

    emit_pkt7_1_fast(&p, A830_CP_BLIT, (uint32_t)A830_BLIT_OP_SCALE);
    emit_reg_fast(&p, A830_REG_A7XX_TPL1_A2D_WINDOW_OFFSET, 0u);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

/* MAPS-B2: per-color-attachment SYSMEM MSAA resolve driver for `emit_rp_end_internal`'s
 * !use_gmem branch. Live forensics: without it the CAMetalLayer IOSurface addresses appeared
 * 0 times in batch_0002..0016.pm4 \u2014 a 4x MSAA SYSMEM pass never wrote a byte to the present
 * target, so the screen kept its initial all-zero black. */
static a830_status_t emit_sysmem_msaa_resolves_a830(a830_pm4_stream_t *stream,
                                                    const a830_render_pass_desc_t *desc) {
    const uint32_t eff = desc->sample_count ? desc->sample_count : 1u;
    bool any = false;
    for (uint32_t i = 0u; i < desc->color_count; i++) {
        a830_store_action_t sa = desc->color[i].store_action;
        if (sa != A830_STORE_MULTISAMPLE_RESOLVE && sa != A830_STORE_STORE_AND_RESOLVE) continue;
        const a830_surface_desc_t *cs = &desc->color[i].surface;
        const a830_surface_desc_t *rs = &desc->color_resolve[i];
        if (!cs->bo || cs->bo->iova == 0u || !rs->bo || rs->bo->iova == 0u) continue;
        uint32_t smp = cs->sample_count ? cs->sample_count : eff;
        if (smp <= 1u && eff <= 1u) continue;
        any = true;
        break;
    }
    if (!any) return A830_OK;

    /* MT-B1 pre-sync: the A830 UCHE iron law — EV_CACHE_CLEAN *before* EV_CACHE_INVALIDATE7,
     * or the invalidate discards uncommitted dirty L2 lines; then the CCU resolve-clean plus a
     * full ME drain (WMW + WFI, a830_pm4_emit_rb_to_tpl1_barrier parity) so TPL1 sees the prior
     * SYSMEM 3D renders (or a previous pass's Store). */
    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 16u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    emit_event7_fast(&p, A830_EV_CACHE_CLEAN);
    b6_on_uche_clean(stream);
    emit_event7_fast(&p, A830_EV_CACHE_INVALIDATE7);
    b6_on_uche_inv(stream);
    emit_event7_fast(&p, A830_EV_CCU_RESOLVE_CLEAN);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_MEM_WRITES);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    b6_on_wfi(stream);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);

    for (uint32_t i = 0u; i < desc->color_count; i++) {
        a830_store_action_t sa = desc->color[i].store_action;
        if (sa != A830_STORE_MULTISAMPLE_RESOLVE && sa != A830_STORE_STORE_AND_RESOLVE) continue;
        const a830_surface_desc_t *cs = &desc->color[i].surface;
        const a830_surface_desc_t *rs = &desc->color_resolve[i];
        if (!cs->bo || cs->bo->iova == 0u || !rs->bo || rs->bo->iova == 0u) continue;
        uint32_t smp = cs->sample_count ? cs->sample_count : eff;
        if (smp <= 1u && eff <= 1u) continue;
        a830_format_info_t sinfo, dinfo;
        st = a830_pm4i_validate_surface(cs, &sinfo);
        if (st != A830_OK) return st;
        st = a830_pm4i_validate_surface(rs, &dinfo);
        if (st != A830_OK) return st;
        if (sinfo.fmt != dinfo.fmt) return A830_ERR_INVALID_ARG;
        st = emit_sysmem_msaa_resolve_blit_a830(stream, cs, &sinfo, rs, &dinfo,
                                                desc->render_width, desc->render_height, smp);
        if (st != A830_OK) return st;
    }

    /* MT-B1 post-sync: full writeback — CCU clean + UCHE clean + WMW + WFI — so the resolved
     * CAMetalLayer IOSurface is coherent in DRAM/SLC even when defer_end == true skips the
     * pass-end tail's own EV_CACHE_CLEAN + WMW. */
    st = a830_pm4_begin_block(stream, 8u, &blk);
    if (st != A830_OK) return st;
    p = blk.p;
    emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
    b6_on_ccu_clean(stream);
    emit_event7_fast(&p, A830_EV_CACHE_CLEAN);
    b6_on_uche_clean(stream);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_MEM_WRITES);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    b6_on_wfi(stream);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

/* MAPS-B3: SYSMEM MSAA pre-clear through GMEM. A2D CP_BLIT cannot write dst.samples > 1
 * (Mesa fd6_view.cc:560-566, tu_clear_blit.cc:5310; pm4-a740 sysmem_3d.cpp:676-681 refuses
 * the same shape), so a 1x A2D clear of a 4x surface leaves 3/4 stale samples (live
 * forensics: depth kept 0.0f instead of 1.0f, stencil 0x00 instead of 0x80). This runs the
 * same empty-body chunk loop the flex replay uses (pass begin + per-tile begin/end fast +
 * pass end) with LOAD_CLEAR + STORE, so every sample macro-block reaches SYSMEM through
 * the hardware CCU resolve. Returns A830_ERR_UNSUPPORTED when GMEM planning is impossible;
 * the caller then applies the linear width\u00d7samples A2D fallback or refuses TILE6_3 MSAA. */
static a830_status_t emit_sysmem_msaa_preclear_a830(a830_pm4_stream_t *stream,
                                                    const a830_render_pass_desc_t *desc) {
    a830_render_pass_desc_t cdesc = *desc;
    /* The pre-clear is its own GMEM cycle regardless of the outer pass's SYSMEM mode. */
    cdesc.use_gmem = 1u;
    /* MT-B3: sanitize to CLEAR-only. A `cdesc = *desc` copy keeps the non-CLEAR attachments'
     * store actions and resolve targets, so the pre-clear would write uninitialized GMEM
     * garbage into LOAD_DONT_CARE/LOAD_LOAD surfaces or resolve them before any draw ran. */
    memset(cdesc.color_resolve, 0, sizeof(cdesc.color_resolve));
    cdesc.rp_flags &= ~(A830_RP_FLAG_HAS_RESOLVE | A830_RP_FLAG_USES_FB_FETCH);
    for (uint32_t i = 0u; i < cdesc.color_count; i++) {
        if (rp_color_slot_is_empty(&cdesc, i)) continue;
        if (cdesc.color[i].load_action != A830_LOAD_CLEAR) {
            cdesc.color[i].load_action = A830_LOAD_DONT_CARE;
            cdesc.color[i].store_action = A830_STORE_DONT_CARE;
        } else if (cdesc.color[i].surface.bo != NULL && cdesc.color[i].surface.bo->iova != 0u) {
            cdesc.color[i].store_action = A830_STORE_STORE;
        } else {
            cdesc.color[i].store_action = A830_STORE_DONT_CARE;   /* memoryless: nothing to write back */
        }
    }
    if (cdesc.depth_load_action != A830_LOAD_CLEAR) {
        cdesc.depth_load_action = A830_LOAD_DONT_CARE;
        cdesc.depth_store_action = A830_STORE_DONT_CARE;
        memset(&cdesc.depth_surface, 0, sizeof(cdesc.depth_surface));
        cdesc.depth_surface_flags = 0u;
    } else if (cdesc.depth_surface.bo != NULL && cdesc.depth_surface.bo->iova != 0u) {
        cdesc.depth_store_action = A830_STORE_STORE;
    } else {
        cdesc.depth_store_action = A830_STORE_DONT_CARE;
    }
    if (cdesc.stencil_load_action != A830_LOAD_CLEAR) {
        cdesc.stencil_load_action = A830_LOAD_DONT_CARE;
        cdesc.stencil_store_action = A830_STORE_DONT_CARE;
        memset(&cdesc.stencil_surface, 0, sizeof(cdesc.stencil_surface));
        cdesc.stencil_surface_flags = 0u;
    } else if (cdesc.stencil_surface.bo != NULL && cdesc.stencil_surface.bo->iova != 0u) {
        cdesc.stencil_store_action = A830_STORE_STORE;
    } else {
        cdesc.stencil_store_action = A830_STORE_DONT_CARE;
    }
    a830_gmem_plan_t plan;
    a830_status_t st = a830_pm4_plan_gmem_pass(&cdesc, &plan);
    if (st != A830_OK) return st;
    if (!plan.valid || !plan.use_gmem) return A830_ERR_UNSUPPORTED;
    /* MT-B4: refuse with 0 bytes emitted when the tile loop would not fit the current IB1
     * segment (the caller then applies the linear width-samples fallback or errors out). */
    const uint64_t need_dw = 256ULL + (uint64_t)plan.nbins_x * (uint64_t)plan.nbins_y * 224ULL;
    const uint64_t room_dw = (stream->word_capacity >= stream->word_count)
                                 ? ((uint64_t)stream->word_capacity - (uint64_t)stream->word_count)
                                 : 0ULL;
    if (need_dw > room_dw) return A830_ERR_UNSUPPORTED;
    st = a830_pm4_emit_gmem_pass_begin(stream, &cdesc, &plan);
    if (st != A830_OK) return st;
    for (uint32_t ty = 0u; ty < plan.nbins_y; ty++) {
        for (uint32_t tx = 0u; tx < plan.nbins_x; tx++) {
            st = a830_pm4_emit_gmem_tile_begin_fast(stream, &cdesc, &plan, tx, ty);
            if (st != A830_OK) return st;
            st = a830_pm4_emit_gmem_tile_end_fast(stream, &cdesc, &plan, tx, ty);
            if (st != A830_OK) return st;
        }
    }
    st = a830_pm4_emit_gmem_pass_end(stream, &cdesc, &plan);
    if (st != A830_OK) return st;
    return A830_OK;
}

static a830_status_t emit_rp_begin_internal(a830_pm4_stream_t *stream,
                                            const a830_render_pass_desc_t *desc,
                                            const a830_gmem_plan_t *plan,
                                            uint32_t tile_x,
                                            uint32_t tile_y,
                                            bool allow_resolve,
                                            a830_gmem_phase_t gphase) {
    if (!stream || !desc || !plan || !plan->valid ||
        desc->color_count > A830_MAX_COLOR_RTS ||
        desc->render_width == 0u || desc->render_height == 0u) {
        return A830_ERR_INVALID_ARG;
    }

    bool depth_present = (desc->depth_surface.bo != NULL) ||
                         ((desc->depth_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u &&
                          desc->depth_surface.format != A830_FMT_INVALID);
    bool stencil_present = (desc->stencil_surface.bo != NULL) ||
                           ((desc->stencil_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u &&
                            desc->stencil_surface.format != A830_FMT_INVALID);
    bool any_live_color = false;
    for (uint32_t i = 0; i < desc->color_count; i++) {
        if (!rp_color_slot_is_empty(desc, i)) {
            any_live_color = true;
            break;
        }
    }
    if (!any_live_color && !depth_present && !stencil_present) {
        return A830_ERR_INVALID_ARG;
    }

    a830_format_info_t rt_info[A830_MAX_COLOR_RTS];
    bool rt_has_backing[A830_MAX_COLOR_RTS];
    if (desc->color_count > 0u && rp_color_slot_is_empty(desc, 0u)) {
        rt_info[0].fmt = (enum a830_a6xx_format)0;
    }
    for (uint32_t i = 0; i < desc->color_count; i++) {
        if (rp_color_slot_is_empty(desc, i)) {
            rt_has_backing[i] = false;
            continue;
        }
        a830_status_t st = validate_rp_attachment(&desc->color[i].surface,
                                                  desc->color_surface_flags[i],
                                                  desc->color[i].load_action,
                                                  desc->color[i].store_action,
                                                  desc->color_resolve[i].bo != NULL,
                                                  false, false,
                                                  desc->render_width, desc->render_height,
                                                  &rt_info[i], &rt_has_backing[i]);
        if (st != A830_OK) {
            return st;
        }
        if (!plan->use_gmem && !rt_has_backing[i]) {
            return A830_ERR_INVALID_ARG;
        }
    }

    a830_format_info_t dinfo;
    bool depth_has_backing = false;
    if (depth_present) {
        a830_status_t st = validate_rp_attachment(&desc->depth_surface,
                                                  desc->depth_surface_flags,
                                                  desc->depth_load_action,
                                                  desc->depth_store_action,
                                                  false, true, false,
                                                  desc->render_width, desc->render_height,
                                                  &dinfo, &depth_has_backing);
        if (st != A830_OK) {
            return st;
        }
        if (!plan->use_gmem && !depth_has_backing) {
            return A830_ERR_INVALID_ARG;
        }
    } else if (desc->depth_load_action == A830_LOAD_CLEAR) {
        return A830_ERR_INVALID_ARG;
    }

    a830_format_info_t sinfo;
    bool stencil_has_backing = false;
    if (stencil_present) {
        a830_status_t st = validate_rp_attachment(&desc->stencil_surface,
                                                  desc->stencil_surface_flags,
                                                  desc->stencil_load_action,
                                                  desc->stencil_store_action,
                                                  false, false, true,
                                                  desc->render_width, desc->render_height,
                                                  &sinfo, &stencil_has_backing);
        if (st != A830_OK) {
            return st;
        }
        if (!plan->use_gmem && !stencil_has_backing) {
            return A830_ERR_INVALID_ARG;
        }
    } else if (desc->stencil_load_action == A830_LOAD_CLEAR && !depth_present) {
        return A830_ERR_INVALID_ARG;
    }

    a830_status_t st;
    bool use_gmem = (plan->use_gmem != 0u);
    if (!use_gmem) {
        /* MAPS-B3: sample-aware clears. A2D CP_BLIT cannot write dst.samples > 1 (Mesa
         * fd6_view.cc:560-566, tu_clear_blit.cc:5310; pm4-a740 sysmem_3d.cpp:676-681 refuses
         * the same shape), so a 1x A2D clear of an MSAA surface leaves 3/4 stale samples
         * (live forensics: depth kept 0.0f instead of 1.0f, stencil 0x00 instead of 0x80).
         * MSAA clears pre-clear through GMEM (empty-body LOAD_CLEAR -> STORE chunk loop, full
         * sample coverage via the hardware CCU resolve); when GMEM planning is impossible the
         * TILE6_LINEAR fallback widens the A2D rect by the sample count, and TILE6_3 MSAA is
         * refused rather than silently half-cleared. */
        const uint32_t eff_s = desc->sample_count ? desc->sample_count : 1u;
        bool any_msaa_clear = false;
        for (uint32_t i = 0; i < desc->color_count; i++) {
            if (rp_color_slot_is_empty(desc, i)) continue;
            uint32_t smp_i = desc->color[i].surface.sample_count ? desc->color[i].surface.sample_count : eff_s;
            if (desc->color[i].load_action == A830_LOAD_CLEAR && smp_i > 1u) { any_msaa_clear = true; break; }
        }
        if (!any_msaa_clear && depth_has_backing && desc->depth_load_action == A830_LOAD_CLEAR) {
            uint32_t smp_d = desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_s;
            if (smp_d > 1u) any_msaa_clear = true;
        }
        if (!any_msaa_clear && stencil_has_backing && desc->stencil_load_action == A830_LOAD_CLEAR) {
            uint32_t smp_s = desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_s;
            if (smp_s > 1u) any_msaa_clear = true;
        }
        bool gmem_precleared = false;
        if (any_msaa_clear) {
            st = emit_sysmem_msaa_preclear_a830(stream, desc);
            if (st == A830_OK) {
                gmem_precleared = true;   /* every CLEAR attachment (1x and MSAA) is done */
            } else if (st != A830_ERR_UNSUPPORTED) {
                return st;
            }
        }
        /* Ensure SYSMEM CCU & VPC carveout is established ONCE before the first A2D clear. */
        st = emit_pass_begin_barrier(stream, false);
        if (st != A830_OK) return st;
        /* Mesa 26.3.3 tu_cmd_buffer.cc:411-425: if a prior SYSMEM pass left deferred depth
         * writes in CCU, clean + invalidate CCU depth BEFORE this pass's A2D D/S clear. */
        const bool needs_a2d_ds_clear =
            (depth_has_backing && desc->depth_load_action == A830_LOAD_CLEAR && !gmem_precleared) ||
            (stencil_has_backing && desc->stencil_load_action == A830_LOAD_CLEAR && !gmem_precleared);
        if (needs_a2d_ds_clear && (stream->flags & A830_STREAM_INTERNAL_DEFER_DEPTH) != 0u) {
            st = a830_pm4_emit_ccu_depth_pre_clear_sync(stream);
            if (st != A830_OK) return st;
        }
        /* Perform A2D sysmem clears prior to entering RM6_DIRECT_RENDER (skipped for the
         * attachments the GMEM pre-clear already covered). */
        for (uint32_t i = 0; i < desc->color_count; i++) {
            if (rp_color_slot_is_empty(desc, i)) continue;
            if (desc->color[i].load_action != A830_LOAD_CLEAR || gmem_precleared) continue;
            uint32_t smp = desc->color[i].surface.sample_count ? desc->color[i].surface.sample_count : eff_s;
            a830_rect_t area = { 0u, 0u, desc->render_width, desc->render_height };
            if (area.width > desc->color[i].surface.width) area.width = desc->color[i].surface.width;
            if (area.height > desc->color[i].surface.height) area.height = desc->color[i].surface.height;
            uint32_t cclear_dw[4] = { 0u, 0u, 0u, 0u };
            pack_r2d_clear_color(&rt_info[i], desc->color[i].clear_color, cclear_dw);
            if (smp > 1u) {
                if (desc->color[i].surface.tiled || desc->color[i].surface.ubwc) return A830_ERR_UNSUPPORTED;
                uint32_t cw = (desc->render_width < desc->color[i].surface.width)
                                  ? desc->render_width : desc->color[i].surface.width;
                if ((uint64_t)cw * smp > 16384u) return A830_ERR_UNSUPPORTED;
                /* MAPS-B3 fallback: clear through a width-scaled view of the same BO — the
                 * MSAA-linear row footprint is width*samples pixels at 1x cpp, and the raw
                 * clear bounds-checks against surface->width. */
                a830_surface_desc_t ms_view = desc->color[i].surface;
                ms_view.width = cw * smp;
                a830_rect_t wide = { 0u, 0u, cw * smp, area.height };
                st = a830_pm4i_emit_clear_2d_raw_ex(stream, &ms_view, &rt_info[i], &wide, cclear_dw, true);
            } else {
                st = a830_pm4i_emit_clear_2d_raw_ex(stream, &desc->color[i].surface, &rt_info[i],
                                          &area, cclear_dw, true);
            }
            if (st != A830_OK) return st;
        }
        if (depth_has_backing && desc->depth_load_action == A830_LOAD_CLEAR && !gmem_precleared) {
            uint32_t smp = desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_s;
            if (smp > 1u) return A830_ERR_UNSUPPORTED;   /* TILE6_3 MSAA: no legal 1x A2D clear */
            a830_rect_t area = { 0u, 0u, desc->render_width, desc->render_height };
            if (area.width > desc->depth_surface.width) area.width = desc->depth_surface.width;
            if (area.height > desc->depth_surface.height) area.height = desc->depth_surface.height;
            uint32_t dclear[4] = { pack_depth_clear_for_fmt(desc->depth_surface.format, (float)desc->clear_depth), 0u, 0u, 0u };
            st = a830_pm4i_emit_clear_2d_raw_ex(stream, &desc->depth_surface, &dinfo, &area, dclear, true);
            if (st != A830_OK) return st;
        }
        if (stencil_has_backing && desc->stencil_load_action == A830_LOAD_CLEAR && !gmem_precleared) {
            uint32_t smp = desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_s;
            if (smp > 1u) return A830_ERR_UNSUPPORTED;
            a830_rect_t area = { 0u, 0u, desc->render_width, desc->render_height };
            if (area.width > desc->stencil_surface.width) area.width = desc->stencil_surface.width;
            if (area.height > desc->stencil_surface.height) area.height = desc->stencil_surface.height;
            uint32_t sclear[4] = { desc->clear_stencil & 0xFFu, 0u, 0u, 0u };
            st = a830_pm4i_emit_clear_2d_raw_ex(stream, &desc->stencil_surface, &sinfo, &area, sclear, true);
            if (st != A830_OK) return st;
        }
    }

    uint32_t bin_w = use_gmem ? (plan->tile_w ? plan->tile_w : 96u) : 0u;
    uint32_t bin_h = use_gmem ? (plan->tile_h ? plan->tile_h : 32u) : 0u;

    uint32_t wx = 0u, wy = 0u;
    uint32_t sc_x1 = 0u, sc_y1 = 0u;
    uint32_t sc_x2 = desc->render_width - 1u;
    uint32_t sc_y2 = desc->render_height - 1u;
    bool has_tile_rect = true;

    if (use_gmem) {
        has_tile_rect = gmem_tile_clipped_rect(desc, plan, tile_x, tile_y,
                                               &wx, &wy, &sc_x1, &sc_y1, &sc_x2, &sc_y2);
        if (!has_tile_rect) {
            wx = 0u;
            wy = 0u;
            sc_x1 = 0u;
            sc_y1 = 0u;
            sc_x2 = 0u;
            sc_y2 = 0u;
        }
    }

    uint32_t eff_samples = desc->sample_count ? desc->sample_count : 1u;

    if (use_gmem && gphase == A830_GMEM_PHASE_TILE_FAST) {
        /* P2 Step 1 (4 Carbon): Per-Tile lightweight begin (Pass-level CCU/VPC/bin/MRT/DS
         * state already active from a830_pm4_emit_gmem_pass_begin). */
        pm4_block_t blk;
        st = a830_pm4_begin_block(stream, 24u, &blk);
        if (st != A830_OK) return st;
        uint32_t *p = blk.p;
        emit_marker_fast(&p, A830_RM6_BIN_RENDER_START, true);
        emit_window_scissor_fast(&p, sc_x1, sc_y1, sc_x2, sc_y2);
        emit_window_offset_fast(&p, wx, wy);
        blk.p = p;
        a830_pm4_end_block(stream, &blk);
        goto gmem_tile_clear_load;
    }

    /* Program CCU + VPC/PC carveout BEFORE RM6_BIN_RENDER_START so no
     * CP_THREAD_CONTROL(BOTH) switch occurs inside the GMEM marker window
     * (matches Turnip tu6_tile_render_begin -> tu6_emit_tile_select).
     * B6-3a: state-aware (mode>=7) — see emit_pass_begin_barrier. */
    st = emit_pass_begin_barrier(stream, use_gmem);
    if (st != A830_OK) return st;

    {
        pm4_block_t blk;
        st = a830_pm4_begin_block(stream, 256u, &blk);
        if (st != A830_OK) return st;
        uint32_t *p = blk.p;

        uint32_t rb_buf_cntl = use_gmem ? 0u : 0x3FFu; /* GMEM = 0, Sysmem = Z | S | RT0..RT7 */
        emit_reg_fast(&p, A830_REG_A7XX_RB_BUFFER_CNTL, rb_buf_cntl);
        emit_reg_fast(&p, A830_REG_A7XX_RB_CLEAR_TARGET,
                      use_gmem ? (uint32_t)A830_CLEAR_MODE_GMEM : (uint32_t)A830_CLEAR_MODE_SYSMEM);
        emit_pkt7_1_fast(&p, A830_CP_SKIP_IB2_ENABLE_GLOBAL, 0u);

        if (!use_gmem || gphase != A830_GMEM_PHASE_PASS_ONLY) {
            emit_marker_fast(&p,
                             use_gmem ? A830_RM6_BIN_RENDER_START : A830_RM6_DIRECT_RENDER,
                             use_gmem);
        }

        emit_bin_size_a830_fast(&p, bin_w, bin_h, A830_RENDERING_PASS, true);
        if (use_gmem) {
            emit_reg_fast(&p, A830_REG_VSC_BIN_SIZE, a830_gen8_pack_bin_size(bin_w, bin_h));
        }

        if (!use_gmem || gphase != A830_GMEM_PHASE_PASS_ONLY) {
            emit_window_scissor_fast(&p, sc_x1, sc_y1, sc_x2, sc_y2);
            emit_window_offset_fast(&p, wx, wy);
        }

        emit_pkt7_1_fast(&p, A830_CP_SET_VISIBILITY_OVERRIDE, 1u);
        emit_pkt7_1_fast(&p, A830_CP_SET_MODE, 0u);
        emit_reg_fast(&p, A830_REG_GRAS_BIN_FOVEAT, 0u);
        emit_reg_fast(&p, A830_REG_RB_BIN_FOVEAT, 0u);

        enum a830_a3xx_msaa_samples msaa = map_msaa_samples_u32(eff_samples);
        uint32_t dest_msaa_val = ((uint32_t)msaa & 0x3u) | ((eff_samples <= 1u) ? (1u << 2) : 0u);
        emit_reg_fast(&p, A830_REG_A6XX_RB_RAS_MSAA_CNTL, (uint32_t)msaa);
        emit_reg_fast(&p, A830_REG_A6XX_RB_DEST_MSAA_CNTL, dest_msaa_val);
        emit_reg_fast(&p, A830_REG_GRAS_SC_RAS_MSAA_CNTL, (uint32_t)msaa);
        emit_reg_fast(&p, A830_REG_GRAS_SC_DEST_MSAA_CNTL, dest_msaa_val);
        emit_reg_fast(&p, A830_REG_A6XX_TPL1_RAS_MSAA_CNTL, (uint32_t)msaa);
        emit_reg_fast(&p, A830_REG_A6XX_TPL1_DEST_MSAA_CNTL, dest_msaa_val);
        emit_reg_fast(&p, A830_REG_GRAS_SC_MSAA_SAMPLE_POS_CNTL, 0u);
        emit_reg_fast(&p, A830_REG_A6XX_RB_MSAA_SAMPLE_POS_CNTL, 0u);

        /* Program color MRTs 0..7 (B6-3a dirty-mask skips known-zero dead slots). */
        uint32_t srgb_mask = 0u;
        uint32_t live_mrt_mask = 0u;
        uint32_t b6_old_zero_mask = stream->mrt_zero_mask;
        uint32_t color_flag_regs[24];
        bool any_rt_ubwc = false;
        for (uint32_t i = 0; i < A830_MAX_COLOR_RTS; i++) {
            if (i < desc->color_count && !rp_color_slot_is_empty(desc, i)) {
                live_mrt_mask |= (1u << i);
                const a830_surface_desc_t *surf = &desc->color[i].surface;
                const bool rt_ubwc = (rt_has_backing[i] && surf->ubwc != 0u);
                uint64_t va = rt_has_backing[i] ? surface_pixel_iova(surf) : 0ULL;
                enum a830_a6xx_tile_mode tile = (rt_has_backing[i] && (surf->tiled || rt_ubwc)) ? A830_TILE6_3 : A830_TILE6_LINEAR;
                enum a830_a3xx_color_swap mrt_swap = (tile == A830_TILE6_3) ? A830_SWAP_WZYX : rt_info[i].swap;
                uint32_t buf_info = a830_gen8_rb_mrt_buf_info_ubwc(rt_info[i].fmt, tile, mrt_swap, rt_ubwc ? 1u : 0u);
                uint32_t pitch = rt_has_backing[i] ? ((surf->stride_bytes >> 6) & 0xFFFFu) : 0u;
                uint32_t rt_samples_n = surf->sample_count ? surf->sample_count : eff_samples;
                uint32_t rt_cpp = rt_info[i].bpp * rt_samples_n;
                const bool rt_rg8_1x = (rt_info[i].fmt == A830_FMT6_8_8_UNORM ||
                                        rt_info[i].fmt == A830_FMT6_8_8_SNORM ||
                                        rt_info[i].fmt == A830_FMT6_8_8_UINT ||
                                        rt_info[i].fmt == A830_FMT6_8_8_SINT) && rt_samples_n == 1u;
                uint32_t arr_pitch = rt_has_backing[i] ? a830_calc_arr_pitch_div64(surf, tile, rt_cpp, rt_rg8_1x) : 0u;
                uint32_t mrt_regs[6] = {
                    buf_info,
                    pitch,
                    arr_pitch,
                    (uint32_t)(va & 0xFFFFFFFFu),
                    (uint32_t)(va >> 32),
                    use_gmem ? plan->color_gmem_offset[i] : 0u
                };
                emit_pkt4_fast(&p, A830_REG_A6XX_RB_MRT_BUF_INFO(i), mrt_regs, 6u);
                if (rt_ubwc) {
                    if (!any_rt_ubwc) {
                        memset(color_flag_regs, 0, sizeof(color_flag_regs));
                        any_rt_ubwc = true;
                    }
                    uint64_t fva = surface_flag_iova(surf);
                    color_flag_regs[i * 3u + 0u] = (uint32_t)(fva & 0xFFFFFFFFu);
                    color_flag_regs[i * 3u + 1u] = (uint32_t)(fva >> 32);
                    color_flag_regs[i * 3u + 2u] = surface_flag_pitch_reg(surf);
                }
                emit_reg_fast(&p, A830_REG_A6XX_SP_PS_MRT_REG(i),
                              a830_gen8_sp_ps_mrt_reg(rt_info[i].fmt, 0u, 0u));
                if (rt_info[i].is_srgb) {
                    srgb_mask |= (1u << i);
                }
            } else {
                if ((b6_old_zero_mask & (1u << i)) != 0u) {
                    continue;
                }
                uint32_t zeros[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
                emit_pkt4_fast(&p, A830_REG_A6XX_RB_MRT_BUF_INFO(i), zeros, 6u);
                emit_reg_fast(&p, A830_REG_A6XX_SP_PS_MRT_REG(i), 0u);
            }
        }
        stream->mrt_zero_mask = (~live_mrt_mask) & 0xFFu;

        emit_reg_fast(&p, A830_REG_GRAS_LRZ_MRT_BUFFER_INFO_0,
                      (desc->color_count > 0u) ? ((uint32_t)rt_info[0].fmt & 0xFFu) : 0u);
        emit_reg_fast(&p, A830_REG_A6XX_RB_DITHER_CNTL, 0u);
        emit_reg_fast(&p, A830_REG_A7XX_SP_DITHER_CNTL, 0u);
        emit_reg_fast(&p, A830_REG_A6XX_RB_SRGB_CNTL, srgb_mask);
        emit_reg_fast(&p, A830_REG_A6XX_SP_SRGB_CNTL, srgb_mask);
        emit_reg_fast(&p, A830_REG_GRAS_CL_ARRAY_SIZE, 0u);
        emit_reg_fast(&p, A830_REG_A6XX_RB_PS_MRT_CNTL, desc->color_count & 0xFu);
        emit_reg_fast(&p, A830_REG_A6XX_SP_PS_MRT_CNTL, desc->color_count & 0xFu);

        /* Depth/stencil binding (A830 requires TILE6_3 on depth/stencil surfaces) */
        if (depth_present) {
            enum a830_a6xx_tile_mode dtile = A830_TILE6_3;
            enum a830_a6xx_depth_format hw_dfmt =
                (desc->depth_surface.format == A830_FMT_DEPTH16_UNORM) ? A830_DEPTH6_16 : A830_DEPTH6_32;
            uint64_t zva = depth_has_backing ? surface_iova(&desc->depth_surface) : 0ULL;
            uint32_t z_pitch = depth_has_backing ? ((desc->depth_surface.stride_bytes >> 6) & 0x3FFFu) : 0u;
            const uint32_t z_samp = desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_samples;
            const uint32_t z_cpp = dinfo.bpp * z_samp;
            const uint64_t z_ha = (z_cpp == 1u) ? 32ULL : 16ULL;
            uint32_t z_ah = (uint32_t)(((uint64_t)desc->depth_surface.height + z_ha - 1ULL) & ~(z_ha - 1ULL));
            uint32_t z_arr = depth_has_backing
                                 ? (uint32_t)(((((uint64_t)desc->depth_surface.stride_bytes * (uint64_t)z_ah) + 4095ULL) & ~4095ULL) >> 6)
                                 : 0u;
            uint32_t d_regs[6] = {
                (uint32_t)hw_dfmt | (((uint32_t)dtile & 0x3u) << 5),
                z_pitch,
                z_arr,
                (uint32_t)(zva & 0xFFFFFFFFu),
                (uint32_t)(zva >> 32),
                use_gmem ? plan->depth_gmem_offset : 0u
            };
            emit_pkt4_fast(&p, A830_REG_A6XX_RB_DEPTH_BUFFER_INFO, d_regs, 6u);
            emit_reg_fast(&p, A830_REG_GRAS_SU_DEPTH_BUFFER_INFO, (uint32_t)hw_dfmt);
        } else if (stencil_present) {
            uint32_t d_regs[6] = {
                (uint32_t)A830_DEPTH6_32 | (((uint32_t)A830_TILE6_3 & 0x3u) << 5),
                0u, 0u, 0u, 0u, 0u
            };
            emit_pkt4_fast(&p, A830_REG_A6XX_RB_DEPTH_BUFFER_INFO, d_regs, 6u);
            emit_reg_fast(&p, A830_REG_GRAS_SU_DEPTH_BUFFER_INFO, (uint32_t)A830_DEPTH6_32);
        } else {
            uint32_t dz[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
            emit_pkt4_fast(&p, A830_REG_A6XX_RB_DEPTH_BUFFER_INFO, dz, 6u);
            emit_reg_fast(&p, A830_REG_GRAS_SU_DEPTH_BUFFER_INFO, A830_DEPTH6_NONE);
        }

        if (stencil_present) {
            enum a830_a6xx_tile_mode stile = A830_TILE6_3;
            uint64_t sva = stencil_has_backing ? surface_iova(&desc->stencil_surface) : 0ULL;
            uint32_t s_pitch = stencil_has_backing ? ((desc->stencil_surface.stride_bytes >> 6) & 0xFFFu) : 0u;
            const uint32_t s_samp = desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_samples;
            const uint32_t s_cpp = sinfo.bpp * s_samp;
            const bool s_rg8_1x = (sinfo.fmt == A830_FMT6_8_8_UNORM || sinfo.fmt == A830_FMT6_8_8_SNORM ||
                                   sinfo.fmt == A830_FMT6_8_8_UINT || sinfo.fmt == A830_FMT6_8_8_SINT) && s_samp == 1u;
            const uint64_t s_ha = (s_cpp == 1u || s_rg8_1x) ? 32ULL : 16ULL;
            uint32_t s_ah = (uint32_t)(((uint64_t)desc->stencil_surface.height + s_ha - 1ULL) & ~(s_ha - 1ULL));
            uint32_t s_arr = stencil_has_backing
                                 ? (uint32_t)(((((uint64_t)desc->stencil_surface.stride_bytes * (uint64_t)s_ah) + 4095ULL) & ~4095ULL) >> 6)
                                 : 0u;
            uint32_t s_regs[6] = {
                1u /* SEPARATE_STENCIL */ | (((uint32_t)stile & 0x3u) << 2),
                s_pitch,
                s_arr,
                (uint32_t)(sva & 0xFFFFFFFFu),
                (uint32_t)(sva >> 32),
                use_gmem ? plan->stencil_gmem_offset : 0u
            };
            emit_pkt4_fast(&p, A830_REG_A6XX_RB_STENCIL_BUFFER_INFO, s_regs, 6u);
        } else {
            emit_reg_fast(&p, A830_REG_A6XX_RB_STENCIL_BUFFER_INFO, 0u);
        }

        /* Program UBWC 5.0 color flag buffer base/pitch registers (0 for non-UBWC slots). */
        uint32_t depth_flag_zeros[3] = { 0u, 0u, 0u };
        emit_pkt4_fast(&p, A830_REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE, depth_flag_zeros, 3u);
        if (any_rt_ubwc) {
            emit_pkt4_fast(&p, A830_REG_A6XX_RB_COLOR_FLAG_BUFFER(0), color_flag_regs, 24u);
        } else {
            p[0] = pm4_type4_hdr_fast(A830_REG_A6XX_RB_COLOR_FLAG_BUFFER(0), 24u);
            memset(p + 1, 0, 24u * sizeof(uint32_t));
            p += 25;
        }

        /* Phase 8: Mesa 26.3.3 bit-exact Gen8 A830 HW LRZ setup on 1x LOAD_CLEAR depth passes. */
        const bool is_lrz_first_tile = (!use_gmem) || (gphase == A830_GMEM_PHASE_PASS_ONLY);
        if (is_lrz_first_tile) {
            stream->lrz_valid          = 0u;
            stream->lrz_dir            = 0u;
            stream->lrz_write_disabled = 0u;
            stream->lrz_depth_fmt      = 0u;
            stream->lrz_clear_dir      = 0u;
            static int s_lrz_dis_cached = -1;
            int lrz_dis_val = __atomic_load_n(&s_lrz_dis_cached, __ATOMIC_RELAXED);
            if (lrz_dis_val < 0) {
                const char *e = getenv("A830_DISABLE_LRZ");
                lrz_dis_val = (e != NULL && e[0] == '1') ? 1 : 0;
                __atomic_store_n(&s_lrz_dis_cached, lrz_dis_val, __ATOMIC_RELAXED);
            }
            const bool lrz_disabled_env = (lrz_dis_val != 0);
            const bool lrz_clear_ok = (desc->clear_depth == 0.0 || desc->clear_depth == 1.0);
            a830_lrz_layout_t lrz_lay;
            if (!lrz_disabled_env && depth_present && !stencil_present &&
                desc->lrz_va != 0ULL && (desc->lrz_va & 0xFFULL) == 0ULL &&
                desc->sample_count <= 1u && desc->depth_load_action == A830_LOAD_CLEAR &&
                lrz_clear_ok &&
                a830_compute_lrz_layout(desc->render_width, desc->render_height, 1u, &lrz_lay)) {
                enum a830_a6xx_depth_format hw_dfmt =
                    (desc->depth_surface.format == A830_FMT_DEPTH16_UNORM) ? A830_DEPTH6_16 : A830_DEPTH6_32;
                uint64_t lrz_va    = desc->lrz_va;
                uint64_t lrz_fc_va = lrz_va + (uint64_t)lrz_lay.lrz_fc_offset;
                uint32_t lrz_base[2] = { (uint32_t)(lrz_va & 0xFFFFFFFFu), (uint32_t)(lrz_va >> 32) };
                uint32_t lrz_fc[2]   = { (uint32_t)(lrz_fc_va & 0xFFFFFFFFu), (uint32_t)(lrz_fc_va >> 32) };
                uint32_t lrz_pitch_reg =
                    (((lrz_lay.lrz_pitch * 2u) >> 6) & 0xFFu) |
                    ((((lrz_lay.lrz_layer_size) >> 8) & 0x7FFFFu) << 10);
                uint32_t lrz_cb_cntl = (((lrz_lay.lrz_buffer_size) >> 8) & 0xFFFFFFu) << 8;
                emit_pkt4_fast(&p, A830_REG_GRAS_LRZ_BUFFER_BASE, lrz_base, 2u);
                emit_pkt4_fast(&p, A830_REG_A6XX_GRAS_LRZ_FAST_CLEAR_BUFFER_BASE, lrz_fc, 2u);
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_BUFFER_PITCH, lrz_pitch_reg);
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_DEPTH_BUFFER_INFO, (uint32_t)hw_dfmt);
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_CB_CNTL, lrz_cb_cntl);
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_BUFFER_SLICE_PITCH,
                              lrz_lay.lrz_slice_pitch & ~0xFFu);
                emit_reg_fast(&p, A830_REG_A6XX_GRAS_LRZ_VIEW_INFO, 0u);
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_DEPTH_CLEAR, f32_bits((float)desc->clear_depth));
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_CNTL, 1u);
                emit_reg_fast(&p, A830_REG_A7XX_GRAS_LRZ_CNTL2, (1u << 1));
                emit_event7_fast(&p, A830_EV_LRZ_CLEAR);
                emit_reg_fast(&p, A830_REG_A6XX_RB_LRZ_CNTL, 1u);
                stream->lrz_valid     = 1u;
                stream->lrz_depth_fmt = (uint8_t)hw_dfmt;
                stream->lrz_clear_dir = (desc->clear_depth == 0.0) ? 2u : 1u;
            } else {
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_CNTL, 0u);
                emit_reg_fast(&p, A830_REG_A7XX_GRAS_LRZ_CNTL2, 0u);
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_DEPTH_BUFFER_INFO, 0u);
                emit_reg_fast(&p, A830_REG_A6XX_RB_LRZ_CNTL, 0u);
            }
        } else {
            emit_reg_fast(&p, A830_REG_GRAS_LRZ_CNTL, 0u);
            emit_reg_fast(&p, A830_REG_A7XX_GRAS_LRZ_CNTL2, 0u);
            emit_reg_fast(&p, A830_REG_A6XX_RB_LRZ_CNTL, 0u);
        }

        blk.p = p;
        a830_pm4_end_block(stream, &blk);
    }

    /* Stage C-C3 2b (AGX-RULING-StageC-C3-2b Q4): fb-fetch bindless set-4 base +
     * descriptor-cache invalidate at GMEM render-pass begin (Pass-invariant). */
    if (use_gmem && gphase == A830_GMEM_PHASE_PASS_ONLY) {
        if ((desc->rp_flags & A830_RP_FLAG_USES_FB_FETCH) != 0u &&
            desc->fbfetch_desc_bo_iova != 0ULL) {
            st = a830_pm4_emit_fbfetch_bindless(stream, desc->fbfetch_desc_bo_iova);
            if (st != A830_OK) return st;
        }
        return A830_OK;
    }

gmem_tile_clear_load:
    /* GMEM Clear / Load RB_RESOLVE passes when active tile rect is non-empty */
    if (use_gmem && allow_resolve && has_tile_rect) {
        bool emitted_resolve = false;
        uint32_t bin_max_x = wx + (plan->tile_w ? plan->tile_w : 96u) - 1u;
        uint32_t bin_max_y = wy + (plan->tile_h ? plan->tile_h : 32u) - 1u;
        uint32_t cl_x1 = sc_x1 & ~15u;
        uint32_t cl_y1 = sc_y1 & ~3u;
        uint32_t cl_x2 = ((sc_x2 + 16u) & ~15u) - 1u;
        uint32_t cl_y2 = ((sc_y2 + 4u) & ~3u) - 1u;
        if (cl_x1 < wx) cl_x1 = wx;
        if (cl_y1 < wy) cl_y1 = wy;
        if (cl_x2 > bin_max_x) cl_x2 = bin_max_x;
        if (cl_y2 > bin_max_y) cl_y2 = bin_max_y;
        for (uint32_t i = 0; i < desc->color_count; i++) {
            if (rp_color_slot_is_empty(desc, i)) continue;
            const a830_surface_desc_t *csurf = &desc->color[i].surface;
            enum a830_a3xx_msaa_samples gmsaa = map_msaa_samples_u32(
                csurf->sample_count ? csurf->sample_count : eff_samples);
            if (desc->color[i].load_action == A830_LOAD_CLEAR) {
                uint32_t cdw[4] = { 0u, 0u, 0u, 0u };
                pack_gmem_clear_color(&rt_info[i], desc->color[i].clear_color, cdw);
                st = emit_rb_resolve_attachment(stream, A830_BLIT_EVENT_CLEAR,
                                                rt_has_backing[i] ? csurf : NULL, &rt_info[i],
                                                plan->color_gmem_offset[i], gmsaa,
                                                cl_x1, cl_y1, cl_x2, cl_y2,
                                                false, 0xFu, i, cdw);
                if (st != A830_OK) return st;
                emitted_resolve = true;
            } else if (desc->color[i].load_action == A830_LOAD_LOAD && rt_has_backing[i]) {
                uint32_t csamp = csurf->sample_count ? csurf->sample_count : eff_samples;
                if (eff_samples > csamp) csamp = eff_samples;
                const bool load_cl = a830_surf_can_align_16x4(csurf, rt_info[i].bpp * csamp, cl_x2, cl_y2);
                st = emit_rb_resolve_attachment(stream, A830_BLIT_EVENT_LOAD,
                                                csurf, &rt_info[i],
                                                plan->color_gmem_offset[i], gmsaa,
                                                load_cl ? cl_x1 : sc_x1, load_cl ? cl_y1 : sc_y1,
                                                load_cl ? cl_x2 : sc_x2, load_cl ? cl_y2 : sc_y2,
                                                false, 0xFu, i, NULL);
                if (st != A830_OK) return st;
                emitted_resolve = true;
            }
        }
        if (depth_present) {
            enum a830_a3xx_msaa_samples dmsaa = map_msaa_samples_u32(
                desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_samples);
            if (desc->depth_load_action == A830_LOAD_CLEAR) {
                uint32_t ddw[4] = { pack_depth_clear_for_fmt(desc->depth_surface.format, (float)desc->clear_depth), 0u, 0u, 0u };
                st = emit_rb_resolve_attachment(stream, A830_BLIT_EVENT_CLEAR,
                                                depth_has_backing ? &desc->depth_surface : NULL, &dinfo,
                                                plan->depth_gmem_offset, dmsaa,
                                                cl_x1, cl_y1, cl_x2, cl_y2,
                                                true, 0xFu, A830_GEN8_RB_RESOLVE_BUFFER_ID_DEPTH, ddw);
                if (st != A830_OK) return st;
                emitted_resolve = true;
            } else if (desc->depth_load_action == A830_LOAD_LOAD && depth_has_backing) {
                uint32_t dsamp = desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_samples;
                if (eff_samples > dsamp) dsamp = eff_samples;
                const bool load_cl = a830_surf_can_align_16x4(&desc->depth_surface, dinfo.bpp * dsamp, cl_x2, cl_y2);
                st = emit_rb_resolve_attachment(stream, A830_BLIT_EVENT_LOAD,
                                                &desc->depth_surface, &dinfo,
                                                plan->depth_gmem_offset, dmsaa,
                                                load_cl ? cl_x1 : sc_x1, load_cl ? cl_y1 : sc_y1,
                                                load_cl ? cl_x2 : sc_x2, load_cl ? cl_y2 : sc_y2,
                                                true, 0xFu, A830_GEN8_RB_RESOLVE_BUFFER_ID_DEPTH, NULL);
                if (st != A830_OK) return st;
                emitted_resolve = true;
            }
        }
        if (stencil_present) {
            enum a830_a3xx_msaa_samples smsaa = map_msaa_samples_u32(
                desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_samples);
            if (desc->stencil_load_action == A830_LOAD_CLEAR) {
                uint32_t sdw[4] = { desc->clear_stencil & 0xFFu, 0u, 0u, 0u };
                st = emit_rb_resolve_attachment(stream, A830_BLIT_EVENT_CLEAR,
                                                stencil_has_backing ? &desc->stencil_surface : NULL, &sinfo,
                                                plan->stencil_gmem_offset, smsaa,
                                                cl_x1, cl_y1, cl_x2, cl_y2,
                                                true, 0xFu, A830_GEN8_RB_RESOLVE_BUFFER_ID_STENCIL, sdw);
                if (st != A830_OK) return st;
                emitted_resolve = true;
            } else if (desc->stencil_load_action == A830_LOAD_LOAD && stencil_has_backing) {
                uint32_t ssamp = desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_samples;
                if (eff_samples > ssamp) ssamp = eff_samples;
                const bool load_cl = a830_surf_can_align_16x4(&desc->stencil_surface, sinfo.bpp * ssamp, cl_x2, cl_y2);
                st = emit_rb_resolve_attachment(stream, A830_BLIT_EVENT_LOAD,
                                                &desc->stencil_surface, &sinfo,
                                                plan->stencil_gmem_offset, smsaa,
                                                load_cl ? cl_x1 : sc_x1, load_cl ? cl_y1 : sc_y1,
                                                load_cl ? cl_x2 : sc_x2, load_cl ? cl_y2 : sc_y2,
                                                true, 0xFu, A830_GEN8_RB_RESOLVE_BUFFER_ID_STENCIL, NULL);
                if (st != A830_OK) return st;
                emitted_resolve = true;
            }
        }
        if (emitted_resolve) {
            pm4_block_t blk;
            st = a830_pm4_begin_block(stream, 8u, &blk);
            if (st != A830_OK) return st;
            uint32_t *p = blk.p;
            emit_event7_fast(&p, A830_EV_CCU_END_RESOLVE_GROUP);
            if (gphase == A830_GMEM_PHASE_TILE_FAST) {
                /* P2 Step 1 Q1 (4 Carbon): KMD RB_CCU_CNTL=0x68 handles RB/CCU unresolve
                 * interlock via 0x1f; only fb_fetch (TPL1 direct GMEM txf) needs 0x1a+WFI. */
                if ((desc->rp_flags & A830_RP_FLAG_USES_FB_FETCH) != 0u) {
                    emit_event7_fast(&p, A830_EV_CCU_RESOLVE_CLEAN);
                    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
                    b6_on_wfi(stream);
                }
            } else {
                emit_event7_fast(&p, A830_EV_CCU_RESOLVE_CLEAN);
            }
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
        }
    }

    if (gphase == A830_GMEM_PHASE_TILE_FAST) {
        return A830_OK;
    }

    /* Stage C-C3 2b (AGX-RULING-StageC-C3-2b Q4): fb-fetch bindless set-4 base +
     * descriptor-cache invalidate at GMEM render-pass/tile begin (legacy path). */
    if (use_gmem && (desc->rp_flags & A830_RP_FLAG_USES_FB_FETCH) != 0u &&
        desc->fbfetch_desc_bo_iova != 0ULL) {
        st = a830_pm4_emit_fbfetch_bindless(stream, desc->fbfetch_desc_bo_iova);
        if (st != A830_OK) return st;
    }

    return A830_OK;
}

static a830_status_t emit_rp_end_internal(a830_pm4_stream_t *stream,
                                          const a830_render_pass_desc_t *desc,
                                          const a830_gmem_plan_t *plan,
                                          uint32_t tile_x,
                                          uint32_t tile_y,
                                          bool allow_resolve,
                                          a830_gmem_phase_t gphase) {
    if (!stream || !desc || !plan || !plan->valid ||
        desc->color_count > A830_MAX_COLOR_RTS) {
        return A830_ERR_INVALID_ARG;
    }
    a830_status_t st;
    bool depth_present = (desc->depth_surface.bo != NULL) ||
                         ((desc->depth_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u &&
                          desc->depth_surface.format != A830_FMT_INVALID);
    bool stencil_present = (desc->stencil_surface.bo != NULL) ||
                           ((desc->stencil_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u &&
                            desc->stencil_surface.format != A830_FMT_INVALID);

    if (plan->use_gmem) {
        if (gphase == A830_GMEM_PHASE_PASS_ONLY) {
            pm4_block_t blk;
            st = a830_pm4_begin_block(stream, 8u, &blk);
            if (st != A830_OK) return st;
            uint32_t *p = blk.p;
            emit_event7_fast(&p, A830_EV_CCU_RESOLVE_CLEAN);
            b6_on_ccu_clean(stream);
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
            goto gmem_pass_sysmem_teardown;
        }

        uint32_t eff_samples = desc->sample_count ? desc->sample_count : 1u;
        uint32_t wx = 0u, wy = 0u, rx0 = 0u, ry0 = 0u, rx1 = 0u, ry1 = 0u;
        bool has_tile_rect = allow_resolve &&
                             gmem_tile_clipped_rect(desc, plan, tile_x, tile_y,
                                                    &wx, &wy, &rx0, &ry0, &rx1, &ry1);
        /* B6-3a: hoisted so the trailing CCU_RESOLVE_CLEAN can be skipped
         * (mode>=8) when this pass-end emitted no resolve work at all. */
        bool resolved_any = false;
        bool emitted_ccu_resolve = false;

        {
            pm4_block_t blk;
            st = a830_pm4_begin_block(stream, 8u, &blk);
            if (st != A830_OK) return st;
            uint32_t *p = blk.p;
            emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
            b6_on_ccu_clean(stream);
            if (depth_present || stencil_present) {
                emit_event7_fast(&p, A830_EV_CCU_CLEAN_DEPTH);
                b6_on_ccu_clean(stream);
            }
            emit_marker_fast(&p, A830_RM6_BIN_RESOLVE, true);
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
        }

        if (has_tile_rect) {
            bool is_unaligned_16x4 = (((rx0 & 15u) | (ry0 & 3u) |
                                       ((rx1 + 1u) & 15u) | ((ry1 + 1u) & 3u)) != 0u);
            uint32_t bin_max_x = wx + (plan->tile_w ? plan->tile_w : 96u) - 1u;
            uint32_t bin_max_y = wy + (plan->tile_h ? plan->tile_h : 32u) - 1u;
            uint32_t al_x1 = rx0 & ~15u;
            uint32_t al_y1 = ry0 & ~3u;
            uint32_t al_x2 = ((rx1 + 16u) & ~15u) - 1u;
            uint32_t al_y2 = ((ry1 + 4u) & ~3u) - 1u;
            if (al_x1 < wx) al_x1 = wx;
            if (al_y1 < wy) al_y1 = wy;
            if (al_x2 > bin_max_x) al_x2 = bin_max_x;
            if (al_y2 > bin_max_y) al_y2 = bin_max_y;
            for (uint32_t i = 0; i < desc->color_count; i++) {
                if (rp_color_slot_is_empty(desc, i)) continue;
                const a830_surface_desc_t *csurf = &desc->color[i].surface;
                a830_store_action_t sa = desc->color[i].store_action;
                enum a830_a3xx_msaa_samples gmsaa = map_msaa_samples_u32(
                    csurf->sample_count ? csurf->sample_count : eff_samples);

                if ((sa == A830_STORE_STORE || sa == A830_STORE_STORE_AND_RESOLVE) &&
                    csurf->bo != NULL && csurf->bo->iova != 0u) {
                    a830_format_info_t finfo;
                    st = a830_pm4i_validate_surface(csurf, &finfo);
                    if (st != A830_OK) return st;
                    const bool surf_padded_16x4 = a830_surf_can_align_16x4(csurf, finfo.bpp, al_x2, al_y2);
                    /* Mesa 26.3.3 tu_clear_blit.cc:6125 parity: tiled/UBWC5 surfaces are always
                     * 16x16-padded in DRAM, so full-edge tiles (rx1+1==width / ry1+1==height)
                     * resolve cleanly via aligned RB_RESOLVE across ALL tiles without mixing
                     * RB_RESOLVE (interior tiles) and Color-CCU A2D CP_BLIT (right/bottom edge). */
                    const bool tiled_edge_fits_pad =
                        (csurf->tiled != 0u || csurf->ubwc != 0u) &&
                        ((rx0 & 15u) == 0u) && ((ry0 & 3u) == 0u) &&
                        ((((rx1 + 1u) & 15u) == 0u) || ((rx1 + 1u) == csurf->width)) &&
                        ((((ry1 + 1u) & 3u) == 0u) || ((ry1 + 1u) == csurf->height)) &&
                        surf_padded_16x4;
                    const bool need_cp_blit =
                        ((is_unaligned_16x4 && !tiled_edge_fits_pad) || !surf_padded_16x4) &&
                        csurf->sample_count <= 1u && eff_samples <= 1u;
                    if (need_cp_blit) {
                        st = emit_gmem_store_cp_blit_a830(stream, csurf, &finfo,
                                                          plan->color_gmem_offset[i], plan->tile_w,
                                                          plan->color_gmem_cpp[i], gmsaa, wx, wy,
                                                          rx0, ry0, rx1, ry1);
                        if (st != A830_OK) return st;
                        resolved_any = true;
                    } else {
                        uint32_t csamp = csurf->sample_count ? csurf->sample_count : eff_samples;
                        if (eff_samples > csamp) csamp = eff_samples;
                        const bool use_al = is_unaligned_16x4 &&
                            a830_surf_can_align_16x4(csurf, finfo.bpp * csamp, al_x2, al_y2);
                        st = emit_rb_resolve_attachment(stream, A830_BLIT_EVENT_STORE,
                                                        csurf, &finfo,
                                                        plan->color_gmem_offset[i], gmsaa,
                                                        use_al ? al_x1 : rx0, use_al ? al_y1 : ry0,
                                                        use_al ? al_x2 : rx1, use_al ? al_y2 : ry1,
                                                        false, 0xFu, i, NULL);
                        if (st != A830_OK) return st;
                        resolved_any = true;
                        emitted_ccu_resolve = true;
                    }
                }
                if ((sa == A830_STORE_MULTISAMPLE_RESOLVE || sa == A830_STORE_STORE_AND_RESOLVE) &&
                    desc->color_resolve[i].bo != NULL && desc->color_resolve[i].bo->iova != 0u) {
                    a830_format_info_t rinfo;
                    st = a830_pm4i_validate_surface(&desc->color_resolve[i], &rinfo);
                    if (st != A830_OK) return st;
                    const a830_surface_desc_t *rsurf = &desc->color_resolve[i];
                    const bool r_padded_16x4 = a830_surf_can_align_16x4(rsurf, rinfo.bpp, al_x2, al_y2);
                    const bool r_tiled_edge_fits_pad =
                        (rsurf->tiled != 0u || rsurf->ubwc != 0u) &&
                        ((rx0 & 15u) == 0u) && ((ry0 & 3u) == 0u) &&
                        ((((rx1 + 1u) & 15u) == 0u) || ((rx1 + 1u) == rsurf->width)) &&
                        ((((ry1 + 1u) & 3u) == 0u) || ((ry1 + 1u) == rsurf->height)) &&
                        r_padded_16x4;
                    const bool use_cp_blit = (is_unaligned_16x4 && !r_tiled_edge_fits_pad) ||
                                             !a830_blit_can_resolve(rsurf->format);
                    if (use_cp_blit) {
                        st = emit_gmem_store_cp_blit_a830(stream, rsurf, &rinfo,
                                                          plan->color_gmem_offset[i], plan->tile_w,
                                                          plan->color_gmem_cpp[i], gmsaa, wx, wy,
                                                          rx0, ry0, rx1, ry1);
                        if (st != A830_OK) return st;
                        resolved_any = true;
                    } else {
                        const bool use_al = is_unaligned_16x4 && r_tiled_edge_fits_pad;
                        st = emit_rb_resolve_attachment(stream, A830_BLIT_EVENT_STORE,
                                                        rsurf, &rinfo,
                                                        plan->color_gmem_offset[i], gmsaa,
                                                        use_al ? al_x1 : rx0, use_al ? al_y1 : ry0,
                                                        use_al ? al_x2 : rx1, use_al ? al_y2 : ry1,
                                                        false, 0xFu, i, NULL);
                        if (st != A830_OK) return st;
                        resolved_any = true;
                        emitted_ccu_resolve = true;
                    }
                }
            }

            if (desc->depth_surface.bo != NULL && desc->depth_surface.bo->iova != 0u &&
                desc->depth_store_action != A830_STORE_DONT_CARE) {
                a830_format_info_t dinfo;
                st = a830_pm4i_validate_surface(&desc->depth_surface, &dinfo);
                if (st != A830_OK) return st;
                enum a830_a3xx_msaa_samples dmsaa = map_msaa_samples_u32(
                    desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_samples);
                uint32_t dsamp = desc->depth_surface.sample_count ? desc->depth_surface.sample_count : eff_samples;
                if (eff_samples > dsamp) dsamp = eff_samples;
                const bool use_al_d = is_unaligned_16x4 &&
                    a830_surf_can_align_16x4(&desc->depth_surface, dinfo.bpp * dsamp, al_x2, al_y2);
                st = emit_rb_resolve_attachment(stream, A830_BLIT_EVENT_STORE,
                                                &desc->depth_surface, &dinfo,
                                                plan->depth_gmem_offset, dmsaa,
                                                use_al_d ? al_x1 : rx0,
                                                use_al_d ? al_y1 : ry0,
                                                use_al_d ? al_x2 : rx1,
                                                use_al_d ? al_y2 : ry1,
                                                true, 0xFu, A830_GEN8_RB_RESOLVE_BUFFER_ID_DEPTH, NULL);
                if (st != A830_OK) return st;
                resolved_any = true;
                emitted_ccu_resolve = true;
            }

            if (desc->stencil_surface.bo != NULL && desc->stencil_surface.bo->iova != 0u &&
                desc->stencil_store_action != A830_STORE_DONT_CARE) {
                a830_format_info_t sinfo;
                st = a830_pm4i_validate_surface(&desc->stencil_surface, &sinfo);
                if (st != A830_OK) return st;
                enum a830_a3xx_msaa_samples smsaa = map_msaa_samples_u32(
                    desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_samples);
                uint32_t ssamp = desc->stencil_surface.sample_count ? desc->stencil_surface.sample_count : eff_samples;
                if (eff_samples > ssamp) ssamp = eff_samples;
                const bool use_al_s = is_unaligned_16x4 &&
                    a830_surf_can_align_16x4(&desc->stencil_surface, sinfo.bpp * ssamp, al_x2, al_y2);
                st = emit_rb_resolve_attachment(stream, A830_BLIT_EVENT_STORE,
                                                &desc->stencil_surface, &sinfo,
                                                plan->stencil_gmem_offset, smsaa,
                                                use_al_s ? al_x1 : rx0,
                                                use_al_s ? al_y1 : ry0,
                                                use_al_s ? al_x2 : rx1,
                                                use_al_s ? al_y2 : ry1,
                                                true, 0xFu, A830_GEN8_RB_RESOLVE_BUFFER_ID_STENCIL, NULL);
                if (st != A830_OK) return st;
                resolved_any = true;
                emitted_ccu_resolve = true;
            }

            if (emitted_ccu_resolve) {
                pm4_block_t blk;
                st = a830_pm4_begin_block(stream, 8u, &blk);
                if (st != A830_OK) return st;
                uint32_t *p = blk.p;
                emit_event7_fast(&p, A830_EV_CCU_END_RESOLVE_GROUP);
                blk.p = p;
                a830_pm4_end_block(stream, &blk);
            }
        }

        if (gphase == A830_GMEM_PHASE_TILE_FAST) {
            pm4_block_t blk;
            st = a830_pm4_begin_block(stream, 8u, &blk);
            if (st != A830_OK) return st;
            uint32_t *p = blk.p;
            if ((desc->rp_flags & A830_RP_FLAG_USES_FB_FETCH) != 0u) {
                emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
                b6_on_wfi(stream);
            }
            emit_marker_fast(&p, A830_RM6_BIN_RENDER_END, false);
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
            return A830_OK;
        }

        {
            pm4_block_t blk;
            st = a830_pm4_begin_block(stream, 8u, &blk);
            if (st != A830_OK) return st;
            uint32_t *p = blk.p;
            if (resolved_any) {
                emit_event7_fast(&p, A830_EV_CCU_RESOLVE_CLEAN);
                b6_on_ccu_clean(stream);
            }
            emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
            b6_on_wfi(stream);
            emit_marker_fast(&p, A830_RM6_BIN_RENDER_END, false);
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
        }

gmem_pass_sysmem_teardown:
        {
            pm4_block_t blk;
            st = a830_pm4_begin_block(stream, 80u, &blk);
            if (st != A830_OK) return st;
            uint32_t *p = blk.p;
            emit_pkt7_1_fast(&p, A830_CP_SET_VISIBILITY_OVERRIDE, 1u);
            emit_pkt7_1_fast(&p, A830_CP_SET_MODE, 0u);
            emit_bin_size_a830_fast(&p, 0u, 0u, A830_RENDERING_PASS, true);
            emit_reg_fast(&p, A830_REG_VSC_BIN_SIZE, 0u);
            emit_window_offset_fast(&p, 0u, 0u);
            emit_reg_fast(&p, A830_REG_A7XX_RB_BUFFER_CNTL, 0x3FFu);
            emit_reg_fast(&p, A830_REG_A7XX_RB_CLEAR_TARGET, 0u);

            emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_COLOR);
            b6_on_ccu_inv(stream);
            emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_DEPTH);
            b6_on_ccu_inv(stream);
            emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
            b6_on_wfi(stream);
            emit_ccu_cntl_fast(&p, stream, false);
            emit_vpc_gmem_carveout_fast(&p, stream, false);
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
        }
    } else {
        const bool defer_end = ((desc->rp_flags & A830_RP_FLAG_DEFER_SYSMEM_END_FLUSH) != 0u);
        bool has_msaa_res = false;
        const uint32_t eff_s = desc->sample_count ? desc->sample_count : 1u;
        for (uint32_t i = 0u; i < desc->color_count; i++) {
            a830_store_action_t sa = desc->color[i].store_action;
            if ((sa == A830_STORE_MULTISAMPLE_RESOLVE || sa == A830_STORE_STORE_AND_RESOLVE) &&
                desc->color[i].surface.bo != NULL && desc->color_resolve[i].bo != NULL) {
                uint32_t smp = desc->color[i].surface.sample_count ? desc->color[i].surface.sample_count : eff_s;
                if (smp > 1u || eff_s > 1u) { has_msaa_res = true; break; }
            }
        }
        {
            pm4_block_t blk;
            st = a830_pm4_begin_block(stream, 8u, &blk);
            if (st != A830_OK) return st;
            uint32_t *p = blk.p;
            emit_pkt7_1_fast(&p, A830_CP_SKIP_IB2_ENABLE_GLOBAL, 0u);
            if (!defer_end || has_msaa_res) {
                emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
                if (!defer_end) {
                    b6_on_ccu_clean(stream);
                    stream->flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
                }
                if (depth_present || stencil_present) {
                    emit_event7_fast(&p, A830_EV_CCU_CLEAN_DEPTH);
                    if (!defer_end) b6_on_ccu_clean(stream);
                }
            } else if (depth_present || stencil_present) {
                stream->flags |= A830_STREAM_INTERNAL_DEFER_DEPTH;
            }
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
        }
        if (has_msaa_res) {
            st = emit_sysmem_msaa_resolves_a830(stream, desc);
            if (st != A830_OK) return st;
        }
        if (defer_end) {
            if (stream->lrz_valid != 0u) {
                pm4_block_t blk;
                st = a830_pm4_begin_block(stream, 16u, &blk);
                if (st != A830_OK) return st;
                uint32_t *p = blk.p;
                emit_event7_fast(&p, A830_EV_LRZ_CACHE_FLUSH);
                emit_event7_fast(&p, A830_EV_LRZ_CACHE_INVALIDATE);
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_CNTL, 0u);
                emit_reg_fast(&p, A830_REG_A7XX_GRAS_LRZ_CNTL2, 0u);
                emit_reg_fast(&p, A830_REG_A6XX_RB_LRZ_CNTL, 0u);
                blk.p = p;
                a830_pm4_end_block(stream, &blk);
                stream->lrz_valid = 0u;
            }
            return A830_OK;
        }
    }

    {
        pm4_block_t blk;
        st = a830_pm4_begin_block(stream, 24u, &blk);
        if (st != A830_OK) return st;
        uint32_t *p = blk.p;
        if (stream->lrz_valid != 0u) {
            emit_event7_fast(&p, A830_EV_LRZ_CACHE_FLUSH);
            emit_event7_fast(&p, A830_EV_LRZ_CACHE_INVALIDATE);
            emit_reg_fast(&p, A830_REG_GRAS_LRZ_CNTL, 0u);
            emit_reg_fast(&p, A830_REG_A7XX_GRAS_LRZ_CNTL2, 0u);
            emit_reg_fast(&p, A830_REG_A6XX_RB_LRZ_CNTL, 0u);
            stream->lrz_valid = 0u;
        }
        emit_event7_fast(&p, A830_EV_CACHE_CLEAN);
        b6_on_uche_clean(stream);
        emit_event7_fast(&p, A830_EV_CACHE_INVALIDATE7);
        b6_on_uche_inv(stream);
        emit_pkt7_0_fast(&p, A830_CP_WAIT_MEM_WRITES);
        emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
        b6_on_wfi(stream);
        blk.p = p;
        a830_pm4_end_block(stream, &blk);
    }
    return A830_OK;
}

a830_status_t a830_pm4_emit_gmem_tile_begin(a830_pm4_stream_t *stream,
                                            const a830_render_pass_desc_t *desc,
                                            const a830_gmem_plan_t *plan,
                                            uint32_t tile_x,
                                            uint32_t tile_y) {
    if (!stream || !desc || !plan || !plan->valid) {
        return A830_ERR_INVALID_ARG;
    }
    if (plan->use_gmem) {
        if (tile_x >= plan->nbins_x || tile_y >= plan->nbins_y) {
            return A830_ERR_INVALID_ARG;
        }
        a830_status_t st = emit_rp_begin_internal(stream, desc, plan, 0u, 0u, false,
                                                  A830_GMEM_PHASE_PASS_ONLY);
        if (st != A830_OK) return st;
        return emit_rp_begin_internal(stream, desc, plan, tile_x, tile_y, true,
                                      A830_GMEM_PHASE_TILE_FAST);
    }
    if (tile_x != 0u || tile_y != 0u) {
        return A830_ERR_INVALID_ARG;
    }
    return emit_rp_begin_internal(stream, desc, plan, 0u, 0u, false,
                                  A830_GMEM_PHASE_PASS_ONLY);
}

a830_status_t a830_pm4_emit_gmem_tile_end(a830_pm4_stream_t *stream,
                                          const a830_render_pass_desc_t *desc,
                                          const a830_gmem_plan_t *plan,
                                          uint32_t tile_x,
                                          uint32_t tile_y) {
    if (!stream || !desc || !plan || !plan->valid) {
        return A830_ERR_INVALID_ARG;
    }
    if (plan->use_gmem) {
        if (tile_x >= plan->nbins_x || tile_y >= plan->nbins_y) {
            return A830_ERR_INVALID_ARG;
        }
        a830_status_t st = emit_rp_end_internal(stream, desc, plan, tile_x, tile_y, true,
                                                A830_GMEM_PHASE_TILE_FAST);
        if (st != A830_OK) return st;
        return emit_rp_end_internal(stream, desc, plan, 0u, 0u, false,
                                    A830_GMEM_PHASE_PASS_ONLY);
    }
    if (tile_x != 0u || tile_y != 0u) {
        return A830_ERR_INVALID_ARG;
    }
    return emit_rp_end_internal(stream, desc, plan, 0u, 0u, false,
                                A830_GMEM_PHASE_PASS_ONLY);
}

a830_status_t a830_pm4_emit_gmem_pass_begin(a830_pm4_stream_t *stream,
                                            const a830_render_pass_desc_t *desc,
                                            const a830_gmem_plan_t *plan) {
    if (!stream || !desc || !plan || !plan->valid || !plan->use_gmem) {
        return A830_ERR_INVALID_ARG;
    }
    return emit_rp_begin_internal(stream, desc, plan, 0u, 0u, false,
                                  A830_GMEM_PHASE_PASS_ONLY);
}

a830_status_t a830_pm4_emit_gmem_tile_begin_fast(a830_pm4_stream_t *stream,
                                                 const a830_render_pass_desc_t *desc,
                                                 const a830_gmem_plan_t *plan,
                                                 uint32_t tile_x,
                                                 uint32_t tile_y) {
    if (!stream || !desc || !plan || !plan->valid || !plan->use_gmem) {
        return A830_ERR_INVALID_ARG;
    }
    if (tile_x >= plan->nbins_x || tile_y >= plan->nbins_y) {
        return A830_ERR_INVALID_ARG;
    }
    return emit_rp_begin_internal(stream, desc, plan, tile_x, tile_y, true,
                                  A830_GMEM_PHASE_TILE_FAST);
}

a830_status_t a830_pm4_emit_gmem_tile_end_fast(a830_pm4_stream_t *stream,
                                               const a830_render_pass_desc_t *desc,
                                               const a830_gmem_plan_t *plan,
                                               uint32_t tile_x,
                                               uint32_t tile_y) {
    if (!stream || !desc || !plan || !plan->valid || !plan->use_gmem) {
        return A830_ERR_INVALID_ARG;
    }
    if (tile_x >= plan->nbins_x || tile_y >= plan->nbins_y) {
        return A830_ERR_INVALID_ARG;
    }
    return emit_rp_end_internal(stream, desc, plan, tile_x, tile_y, true,
                                A830_GMEM_PHASE_TILE_FAST);
}

a830_status_t a830_pm4_emit_gmem_pass_end(a830_pm4_stream_t *stream,
                                          const a830_render_pass_desc_t *desc,
                                          const a830_gmem_plan_t *plan) {
    if (!stream || !desc || !plan || !plan->valid || !plan->use_gmem) {
        return A830_ERR_INVALID_ARG;
    }
    return emit_rp_end_internal(stream, desc, plan, 0u, 0u, false,
                                A830_GMEM_PHASE_PASS_ONLY);
}

a830_status_t a830_pm4_emit_render_pass_begin_planned(a830_pm4_stream_t *stream,
                                                      const a830_render_pass_desc_t *desc,
                                                      const a830_gmem_plan_t *plan) {
    if (!stream || !desc || !plan || !plan->valid) {
        return A830_ERR_INVALID_ARG;
    }
    bool has_active_bins = (plan->active_bin_x1 > plan->active_bin_x0 &&
                            plan->active_bin_y1 > plan->active_bin_y0);
    if (plan->use_gmem && has_active_bins) {
        a830_status_t st = emit_rp_begin_internal(stream, desc, plan, 0u, 0u, false,
                                                  A830_GMEM_PHASE_PASS_ONLY);
        if (st != A830_OK) return st;
        return emit_rp_begin_internal(stream, desc, plan,
                                      plan->active_bin_x0, plan->active_bin_y0, true,
                                      A830_GMEM_PHASE_TILE_FAST);
    }
    return emit_rp_begin_internal(stream, desc, plan, 0u, 0u, false,
                                  A830_GMEM_PHASE_PASS_ONLY);
}

a830_status_t a830_pm4_emit_render_pass_end_planned(a830_pm4_stream_t *stream,
                                                    const a830_render_pass_desc_t *desc,
                                                    const a830_gmem_plan_t *plan) {
    if (!stream || !desc || !plan || !plan->valid) {
        return A830_ERR_INVALID_ARG;
    }
    bool has_active_bins = (plan->active_bin_x1 > plan->active_bin_x0 &&
                            plan->active_bin_y1 > plan->active_bin_y0);
    if (plan->use_gmem && has_active_bins) {
        a830_status_t st = emit_rp_end_internal(stream, desc, plan,
                                                plan->active_bin_x0, plan->active_bin_y0, true,
                                                A830_GMEM_PHASE_TILE_FAST);
        if (st != A830_OK) return st;
        return emit_rp_end_internal(stream, desc, plan, 0u, 0u, false,
                                    A830_GMEM_PHASE_PASS_ONLY);
    }
    return emit_rp_end_internal(stream, desc, plan, 0u, 0u, false,
                                A830_GMEM_PHASE_PASS_ONLY);
}

a830_status_t a830_pm4_emit_render_pass_begin(a830_pm4_stream_t *stream,
                                              const a830_render_pass_desc_t *desc) {
    a830_gmem_plan_t plan;
    a830_status_t st = a830_pm4_plan_gmem_pass(desc, &plan);
    if (st != A830_OK) {
        return st;
    }
    return a830_pm4_emit_render_pass_begin_planned(stream, desc, &plan);
}

a830_status_t a830_pm4_emit_render_pass_end(a830_pm4_stream_t *stream,
                                            const a830_render_pass_desc_t *desc) {
    a830_gmem_plan_t plan;
    a830_status_t st = a830_pm4_plan_gmem_pass(desc, &plan);
    if (st != A830_OK) {
        return st;
    }
    return a830_pm4_emit_render_pass_end_planned(stream, desc, &plan);
}

/* Mesa 26.3.3 tu_cmd_buffer.cc:3261, 2782-2805 serial-BR binning pass setup. */
a830_status_t a830_pm4_emit_bin_size_window_binning(a830_pm4_stream_t *stream,
                                                    uint32_t render_w,
                                                    uint32_t render_h,
                                                    uint32_t bin_w,
                                                    uint32_t bin_h) {
    if (!stream || render_w == 0u || render_h == 0u || bin_w == 0u || bin_h == 0u) {
        return A830_ERR_INVALID_ARG;
    }
    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 64u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    emit_thread_control_fast(&p, A830_CP_SET_THREAD_BR);
    emit_bin_size_a830_fast(&p, bin_w, bin_h, A830_BINNING_PASS, true);
    emit_window_scissor_fast(&p, 0u, 0u, render_w - 1u, render_h - 1u);
    emit_marker_fast(&p, A830_RM6_BIN_VISIBILITY, false);
    emit_pkt7_1_fast(&p, A830_CP_SET_VISIBILITY_OVERRIDE, 1u);
    emit_pkt7_1_fast(&p, A830_CP_SET_MODE, 1u);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    emit_reg_fast(&p, A830_REG_A6XX_VFD_RENDER_MODE, A830_BINNING_PASS);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

