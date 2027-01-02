/* SPDX-License-Identifier: MIT */
/*
 * a830_pm4_a2d.c — Adreno 830 (Gen8, 0x44050001) A2D clear & blit engine emitters.
 */

#include "a830_pm4_encoder_internal.h"

A830_PM4_INTERNAL a830_status_t a830_pm4i_emit_clear_2d_raw_ex(a830_pm4_stream_t *stream,
                                          const a830_surface_desc_t *surface,
                                          const a830_format_info_t *finfo,
                                          const a830_rect_t *rect,
                                          const uint32_t clear_dw[4],
                                          bool in_sysmem_rp) {
    if (!surface || !finfo || !clear_dw) {
        return A830_ERR_INVALID_ARG;
    }

    a830_rect_t r;
    if (rect) {
        r = *rect;
    } else {
        r.x = 0u;
        r.y = 0u;
        r.width = surface->width;
        r.height = surface->height;
    }
    if (r.width == 0u || r.height == 0u ||
        r.x >= surface->width || r.y >= surface->height ||
        r.width > surface->width - r.x || r.height > surface->height - r.y) {
        return A830_ERR_INVALID_ARG;
    }

    uint64_t dst_va = surface_pixel_iova(surface);
    uint64_t dst_flag_va = surface_flag_iova(surface);
    uint32_t dst_flag_pitch = surface_flag_pitch_reg(surface);
    const bool dst_ubwc = (surface->ubwc != 0u && !finfo->is_depth);
    /* A830 hardware forbids TILE6_LINEAR on depth/stencil surfaces in sysmem */
    enum a830_a6xx_tile_mode tile = (surface->tiled || dst_ubwc || finfo->is_depth)
                                        ? A830_TILE6_3
                                        : A830_TILE6_LINEAR;

    uint32_t b6_mode = a830_pm4_ws_gmem_mode();
    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 72u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    if (!(b6_mode >= 8u &&
          (stream->barrier_state & A830_BARRIER_STATE_SYSMEM_CARVEOUT_READY) != 0u &&
          (stream->barrier_state & A830_BARRIER_STATE_CCU_GMEM_REGION) == 0u)) {
        emit_ccu_cntl_fast(&p, stream, false);
    }
    emit_marker_fast(&p, A830_RM6_BLIT2DSCALE, false);
    emit_window_scissor_fast(&p, 0u, 0u, surface->width - 1u, surface->height - 1u);
    emit_window_offset_fast(&p, 0u, 0u);

    emit_reg_fast(&p, A830_REG_A6XX_RB_A2D_PIXEL_CNTL, 0u);

    uint32_t blt_cntl = (1u << 7) |
                        (((uint32_t)finfo->fmt & 0xFFu) << 8) |
                        (0xFu << 20) |
                        (((uint32_t)finfo->r2d_ifmt & 0x7u) << 24);
    emit_reg_fast(&p, A830_REG_A6XX_RB_A2D_BLT_CNTL, blt_cntl);
    emit_reg_fast(&p, A830_REG_GRAS_A2D_BLT_CNTL, blt_cntl);
    emit_reg_fast(&p, A830_REG_TPL1_A2D_BLT_CNTL, ((uint32_t)A830_TEX_2D & 0x7u) << 29);

    uint32_t sp_a2d = pack_sp_a2d_output_info_a830((uint32_t)finfo->fmt, finfo);
    emit_reg_fast(&p, A830_REG_A7XX_SP_A2D_OUTPUT_INFO, sp_a2d);

    enum a830_a3xx_color_swap eff_dst_swap =
        (tile != A830_TILE6_LINEAR) ? A830_SWAP_WZYX : finfo->swap;
    uint32_t dst_info = ((uint32_t)finfo->fmt & 0xFFu) |
                        (((uint32_t)tile & 0x3u) << 8) |
                        (((uint32_t)eff_dst_swap & 0x3u) << 10) |
                        (dst_ubwc ? (1u << 12) : 0u) |
                        (finfo->is_srgb ? (1u << 13) : 0u);
    uint32_t dst_regs[4] = {
        dst_info,
        (uint32_t)(dst_va & 0xFFFFFFFFu),
        (uint32_t)(dst_va >> 32),
        (surface->stride_bytes >> 6) & 0xFFFFu
    };
    emit_pkt4_fast(&p, A830_REG_A6XX_RB_A2D_DEST_BUFFER_INFO, dst_regs, 4u);
    uint32_t dst_flags[3] = {
        dst_ubwc ? (uint32_t)(dst_flag_va & 0xFFFFFFFFu) : 0u,
        dst_ubwc ? (uint32_t)(dst_flag_va >> 32) : 0u,
        dst_ubwc ? dst_flag_pitch : 0u
    };
    emit_pkt4_fast(&p, A830_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE, dst_flags, 3u);
    emit_pkt4_fast(&p, A830_REG_A6XX_RB_A2D_CLEAR_COLOR_DW0, clear_dw, 4u);
    uint32_t coords[2] = {
        a830_gen8_pack_xy14(r.x, r.y),
        a830_gen8_pack_xy14(r.x + r.width - 1u, r.y + r.height - 1u)
    };
    emit_pkt4_fast(&p, A830_REG_GRAS_A2D_DEST_TL, coords, 2u);
    emit_pkt7_1_fast(&p, A830_CP_BLIT, (uint32_t)A830_BLIT_OP_SCALE);

    if (in_sysmem_rp && b6_mode >= 8u) {
        if (finfo->is_depth || surface->format == A830_FMT_STENCIL8) {
            emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
            emit_event7_fast(&p, A830_EV_CCU_CLEAN_DEPTH);
            emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_DEPTH);
            if (surface->format == A830_FMT_STENCIL8) {
                emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_COLOR);
            }
        } else {
            emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
            emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_COLOR);
        }
        emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
        b6_on_wfi(stream);
        blk.p = p;
        a830_pm4_end_block(stream, &blk);
        return A830_OK;
    }

    emit_event7_fast(&p, A830_EV_CCU_RESOLVE_CLEAN);
    emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
    emit_event7_fast(&p, A830_EV_CCU_CLEAN_DEPTH);
    emit_event7_fast(&p, A830_EV_CACHE_CLEAN);
    emit_event7_fast(&p, A830_EV_CACHE_INVALIDATE7);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_MEM_WRITES);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

static a830_status_t emit_clear_2d_raw(a830_pm4_stream_t *stream,
                                       const a830_surface_desc_t *surface,
                                       const a830_format_info_t *finfo,
                                       const a830_rect_t *rect,
                                       const uint32_t clear_dw[4]) {
    return a830_pm4i_emit_clear_2d_raw_ex(stream, surface, finfo, rect, clear_dw, false);
}


a830_status_t a830_pm4_emit_clear_2d(a830_pm4_stream_t *stream,
                                     const a830_surface_desc_t *surface,
                                     const a830_rect_t *rect,
                                     const float clear_color[4]) {
    a830_format_info_t finfo;
    a830_status_t st = a830_pm4i_validate_surface(surface, &finfo);
    if (st != A830_OK || finfo.is_depth || !clear_color) {
        return A830_ERR_INVALID_ARG;
    }

    uint32_t clear_dw[4];
    pack_r2d_clear_color(&finfo, clear_color, clear_dw);
    return emit_clear_2d_raw(stream, surface, &finfo, rect, clear_dw);
}

a830_status_t a830_pm4_emit_blit_2d_surfaces_rot(a830_pm4_stream_t *stream,
                                                 const a830_surface_desc_t *src,
                                                 const a830_rect_t *src_rect,
                                                 const a830_surface_desc_t *dst,
                                                 const a830_rect_t *dst_rect,
                                                 bool linear_filter,
                                                 bool emit_post_sync,
                                                 a830_a6xx_rotation_t rotate) {
    if ((uint32_t)rotate > (uint32_t)A830_A2D_ROTATE_VFLIP) return A830_ERR_INVALID_ARG;
    a830_format_info_t sinfo, dinfo;
    a830_status_t st = a830_pm4i_validate_surface(src, &sinfo);
    if (st != A830_OK || sinfo.is_depth) return A830_ERR_INVALID_ARG;
    st = a830_pm4i_validate_surface(dst, &dinfo);
    if (st != A830_OK || dinfo.is_depth) return A830_ERR_INVALID_ARG;

    a830_rect_t sr = src_rect ? *src_rect : (a830_rect_t){ 0u, 0u, src->width, src->height };
    a830_rect_t dr = dst_rect ? *dst_rect : (a830_rect_t){ 0u, 0u, dst->width, dst->height };
    if (sr.width == 0u || sr.height == 0u || dr.width == 0u || dr.height == 0u ||
        sr.x >= src->width || sr.y >= src->height ||
        sr.width > src->width - sr.x || sr.height > src->height - sr.y ||
        dr.x >= dst->width || dr.y >= dst->height ||
        dr.width > dst->width - dr.x || dr.height > dst->height - dr.y) {
        return A830_ERR_INVALID_ARG;
    }
    /* A6XX DEST_BR is 14-bit (a6xx.xml:1419 a6xx_reg_xy, max index 0x3FFF => span <= 16384).
     * Overflow-safe subtraction checks dx+width <= 16384 and dy+height <= 16384. */
    if (dr.x >= 16384u || dr.y >= 16384u ||
        dr.width > 16384u - dr.x || dr.height > 16384u - dr.y) {
        return A830_ERR_INVALID_ARG;
    }

    uint64_t src_va = surface_pixel_iova(src);
    uint64_t dst_va = surface_pixel_iova(dst);
    uint64_t src_flag_va = surface_flag_iova(src);
    uint64_t dst_flag_va = surface_flag_iova(dst);
    uint32_t dst_flag_pitch = surface_flag_pitch_reg(dst);
    const bool src_ubwc = (src->ubwc != 0u);
    const bool dst_ubwc = (dst->ubwc != 0u);
    enum a830_a6xx_tile_mode stile = (src->tiled || src_ubwc) ? A830_TILE6_3 : A830_TILE6_LINEAR;
    enum a830_a6xx_tile_mode dtile = (dst->tiled || dst_ubwc) ? A830_TILE6_3 : A830_TILE6_LINEAR;

    pm4_block_t blk;
    st = a830_pm4_begin_block(stream, 80u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    if (!(a830_pm4_ws_gmem_mode() >= 8u &&
          (stream->barrier_state & A830_BARRIER_STATE_SYSMEM_CARVEOUT_READY) != 0u &&
          (stream->barrier_state & A830_BARRIER_STATE_CCU_GMEM_REGION) == 0u)) {
        emit_ccu_cntl_fast(&p, stream, false);
    }
    emit_marker_fast(&p, A830_RM6_BLIT2DSCALE, false);
    emit_window_scissor_fast(&p, 0u, 0u, dst->width - 1u, dst->height - 1u);
    emit_window_offset_fast(&p, 0u, 0u);
    emit_reg_fast(&p, A830_REG_A6XX_RB_A2D_PIXEL_CNTL, 0u);

    enum a830_a3xx_color_swap eff_src_swap =
        (stile != A830_TILE6_LINEAR) ? A830_SWAP_WZYX : sinfo.swap;
    enum a830_a3xx_color_swap eff_dst_swap =
        (dtile != A830_TILE6_LINEAR) ? A830_SWAP_WZYX : dinfo.swap;

    uint32_t blt_cntl = ((uint32_t)rotate & 0x7u) |
                        (((uint32_t)dinfo.fmt & 0xFFu) << 8) |
                        (0xFu << 20) |
                        (((uint32_t)dinfo.r2d_ifmt & 0x7u) << 24);
    emit_reg_fast(&p, A830_REG_A6XX_RB_A2D_BLT_CNTL, blt_cntl);
    emit_reg_fast(&p, A830_REG_GRAS_A2D_BLT_CNTL, blt_cntl);
    emit_reg_fast(&p, A830_REG_TPL1_A2D_BLT_CNTL, ((uint32_t)A830_TEX_2D & 0x7u) << 29);

    uint32_t sp_a2d = pack_sp_a2d_output_info_a830((uint32_t)sinfo.fmt, &dinfo);
    emit_reg_fast(&p, A830_REG_A7XX_SP_A2D_OUTPUT_INFO, sp_a2d);

    enum a830_a6xx_format src_hw_fmt =
        (sinfo.fmt == A830_FMT6_10_10_10_2_UNORM_DEST) ? A830_FMT6_10_10_10_2_UNORM : sinfo.fmt;
    uint32_t src_info = ((uint32_t)src_hw_fmt & 0xFFu) |
                        (((uint32_t)stile & 0x3u) << 8) |
                        (((uint32_t)eff_src_swap & 0x3u) << 10) |
                        (src_ubwc ? (1u << 12) : 0u) |
                        (sinfo.is_srgb ? (1u << 13) : 0u) |
                        (linear_filter ? (1u << 16) : 0u) |
                        (1u << 20) | (1u << 22);
    uint32_t src_regs[5] = {
        src_info,
        (src->width & 0x7FFFu) | ((src->height & 0x7FFFu) << 15),
        (uint32_t)(src_va & 0xFFFFFFFFu),
        (uint32_t)(src_va >> 32),
        ((src->stride_bytes >> 6) & 0xFFFFu) << 9
    };
    emit_pkt4_fast(&p, A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO, src_regs, 5u);
    uint32_t src_flags[3] = {
        src_ubwc ? (uint32_t)(src_flag_va & 0xFFFFFFFFu) : 0u,
        src_ubwc ? (uint32_t)(src_flag_va >> 32) : 0u,
        src_ubwc ? ((src->ubwc_flag_pitch >> 6) & 0xFFu) : 0u
    };
    emit_pkt4_fast(&p, A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE, src_flags, 3u);

    uint32_t dst_info = ((uint32_t)dinfo.fmt & 0xFFu) |
                        (((uint32_t)dtile & 0x3u) << 8) |
                        (((uint32_t)eff_dst_swap & 0x3u) << 10) |
                        (dst_ubwc ? (1u << 12) : 0u) |
                        (dinfo.is_srgb ? (1u << 13) : 0u);
    uint32_t dst_regs[4] = {
        dst_info,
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

    uint32_t src_coords[6] = {
        (sr.x & 0x1FFFFu) << 8,
        ((sr.x + sr.width - 1u) & 0x1FFFFu) << 8,
        (sr.y & 0x1FFFFu) << 8,
        ((sr.y + sr.height - 1u) & 0x1FFFFu) << 8,
        a830_gen8_pack_xy14(dr.x, dr.y),
        a830_gen8_pack_xy14(dr.x + dr.width - 1u, dr.y + dr.height - 1u)
    };
    emit_pkt4_fast(&p, A830_REG_GRAS_A2D_SRC_XMIN, src_coords, 6u);
    emit_pkt7_1_fast(&p, A830_CP_BLIT, (uint32_t)A830_BLIT_OP_SCALE);

    if (emit_post_sync) {
        emit_event7_fast(&p, A830_EV_CCU_RESOLVE_CLEAN);
        emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
        emit_event7_fast(&p, A830_EV_CCU_CLEAN_DEPTH);
        emit_event7_fast(&p, A830_EV_CACHE_CLEAN);
        emit_event7_fast(&p, A830_EV_CACHE_INVALIDATE7);
        emit_pkt7_0_fast(&p, A830_CP_WAIT_MEM_WRITES);
        emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    }
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

a830_status_t a830_pm4_emit_blit_2d_surfaces_ex(a830_pm4_stream_t *stream,
                                                const a830_surface_desc_t *src,
                                                const a830_rect_t *src_rect,
                                                const a830_surface_desc_t *dst,
                                                const a830_rect_t *dst_rect,
                                                bool linear_filter,
                                                bool emit_post_sync) {
    return a830_pm4_emit_blit_2d_surfaces_rot(stream, src, src_rect, dst, dst_rect,
                                              linear_filter, emit_post_sync, A830_A2D_ROTATE_0);
}

a830_status_t a830_pm4_emit_blit_2d_surfaces(a830_pm4_stream_t *stream,
                                             const a830_surface_desc_t *src,
                                             const a830_rect_t *src_rect,
                                             const a830_surface_desc_t *dst,
                                             const a830_rect_t *dst_rect,
                                             bool linear_filter) {
    return a830_pm4_emit_blit_2d_surfaces_ex(stream, src, src_rect, dst, dst_rect, linear_filter, true);
}

a830_status_t a830_pm4_emit_blit_2d(a830_pm4_stream_t *stream, const a830_blit_desc_t *blit) {
    if (!blit || !blit->dst_bo || blit->dst_bo->iova == 0u) {
        return A830_ERR_INVALID_ARG;
    }

    if (blit->op == A830_BLIT_FILL_BUFFER) {
        if (blit->size_bytes == 0u || (blit->size_bytes % 4u) != 0u ||
            (blit->dst_offset % 64u) != 0u) {
            return A830_ERR_INVALID_ARG;
        }
        uint32_t texels = (uint32_t)(blit->size_bytes / 4u);
        uint32_t width = (texels <= 1024u) ? texels : 1024u;
        uint32_t height = (texels + width - 1u) / width;
        uint32_t stride = ((width * 4u + 63u) & ~63u);
        a830_surface_desc_t dst_surf = {
            .bo = blit->dst_bo,
            .offset = blit->dst_offset,
            .width = width,
            .height = height,
            .depth = 1u,
            .stride_bytes = stride,
            .format = A830_FMT_RGBA8_UNORM,
            .sample_count = 1u,
            .mip_levels = 1u,
            .array_layers = 1u,
        };
        float rgba[4] = {
            (float)(blit->fill_value & 0xFFu) / 255.0f,
            (float)((blit->fill_value >> 8) & 0xFFu) / 255.0f,
            (float)((blit->fill_value >> 16) & 0xFFu) / 255.0f,
            (float)((blit->fill_value >> 24) & 0xFFu) / 255.0f
        };
        return a830_pm4_emit_clear_2d(stream, &dst_surf, NULL, rgba);
    }

    if (!blit->src_bo || blit->src_bo->iova == 0u) {
        return A830_ERR_INVALID_ARG;
    }

    if (blit->op == A830_BLIT_COPY_BUFFER) {
        if (blit->size_bytes == 0u || (blit->src_offset % 64u) != 0u ||
            (blit->dst_offset % 64u) != 0u || (blit->size_bytes % 64u) != 0u) {
            return A830_ERR_INVALID_ARG;
        }
        uint32_t texels = (uint32_t)(blit->size_bytes / 4u);
        uint32_t width = (texels <= 1024u) ? texels : 1024u;
        uint32_t height = texels / width;
        uint32_t stride = width * 4u;
        a830_surface_desc_t s = {
            .bo = blit->src_bo, .offset = blit->src_offset,
            .width = width, .height = height, .depth = 1u,
            .stride_bytes = stride, .format = A830_FMT_RGBA8_UNORM,
            .sample_count = 1u, .mip_levels = 1u, .array_layers = 1u
        };
        a830_surface_desc_t d = s;
        d.bo = blit->dst_bo;
        d.offset = blit->dst_offset;
        return a830_pm4_emit_blit_2d_surfaces(stream, &s, NULL, &d, NULL, false);
    }

    if (blit->src_rect.width == 0u || blit->src_rect.height == 0u ||
        blit->dst_rect.width == 0u || blit->dst_rect.height == 0u) {
        return A830_ERR_INVALID_ARG;
    }

    uint32_t s_stride = blit->src_stride ? blit->src_stride : ((blit->src_rect.width * 4u + 63u) & ~63u);
    uint32_t d_stride = blit->dst_stride ? blit->dst_stride : ((blit->dst_rect.width * 4u + 63u) & ~63u);

    a830_surface_desc_t s = {
        .bo = blit->src_bo, .offset = blit->src_offset,
        .width = blit->src_rect.x + blit->src_rect.width,
        .height = blit->src_rect.y + blit->src_rect.height,
        .depth = 1u, .stride_bytes = s_stride,
        .format = A830_FMT_BGRA8_UNORM,
        .sample_count = 1u, .mip_levels = 1u, .array_layers = 1u
    };
    a830_surface_desc_t d = {
        .bo = blit->dst_bo, .offset = blit->dst_offset,
        .width = blit->dst_rect.x + blit->dst_rect.width,
        .height = blit->dst_rect.y + blit->dst_rect.height,
        .depth = 1u, .stride_bytes = d_stride,
        .format = A830_FMT_BGRA8_UNORM,
        .sample_count = 1u, .mip_levels = 1u, .array_layers = 1u
    };
    return a830_pm4_emit_blit_2d_surfaces(stream, &s, &blit->src_rect, &d, &blit->dst_rect, false);
}

