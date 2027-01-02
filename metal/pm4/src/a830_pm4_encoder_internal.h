/* SPDX-License-Identifier: MIT */
/*
 * a830_pm4_encoder_internal.h — Private internal header shared across the
 * 5 Adreno 830 (Gen8, 0x44050001) PM4 encoder engine modules:
 *   a830_pm4_core.c, a830_pm4_a2d.c, a830_pm4_gmem.c,
 *   a830_pm4_3d.c, a830_pm4_compute.c.
 *
 * NOT part of include/ public API. All hot R1 block-fast primitives and small
 * pure helpers stay static inline; env caches and large cross-TU helpers use
 * A830_PM4_INTERNAL (hidden visibility) with single definitions in core/a2d.
 */
#ifndef A830_PM4_ENCODER_INTERNAL_H
#define A830_PM4_ENCODER_INTERNAL_H

#include "a830_pm4/a830_pm4_encoder.h"
#include "a830_pm4/a830_pvtmem.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#define A830_PM4_INTERNAL __attribute__((visibility("hidden")))
#else
#define A830_PM4_INTERNAL
#endif

#define B6_CCU_DIRTY_BITS (A830_BARRIER_STATE_CCU_FLUSHED | \
                           A830_BARRIER_STATE_CCU_INVALIDATED | \
                           A830_BARRIER_STATE_WFI_DONE)

/* Cross-TU internal large helpers (defined in core.c / a2d.c). */
A830_PM4_INTERNAL a830_status_t a830_pm4i_validate_surface(const a830_surface_desc_t *surf,
                                                           a830_format_info_t *out_fmt);
A830_PM4_INTERNAL a830_status_t a830_pm4i_emit_const_load_direct_bytes(a830_pm4_stream_t *stream,
                                                                       uint32_t stage,
                                                                       uint32_t dst_vec4,
                                                                       uint32_t size_vec4,
                                                                       const void *src_bytes,
                                                                       uint32_t copy_bytes);
A830_PM4_INTERNAL a830_status_t a830_pm4i_emit_vs_driver_params(a830_pm4_stream_t *stream,
                                                                const a830_ir3_shader_t *shader,
                                                                uint32_t vtx_offset,
                                                                uint32_t base_instance,
                                                                uint8_t indexed,
                                                                const a830_viewport_t *viewport);
A830_PM4_INTERNAL a830_status_t a830_pm4i_emit_shader_const_ranges(a830_pm4_stream_t *stream,
                                                                   const a830_ir3_shader_t *shader,
                                                                   const a830_bound_buffer_t *buffers,
                                                                   uint32_t buffer_mask,
                                                                   const a830_draw_desc_t *draw,
                                                                   const a830_compute_dispatch_desc_t *disp);
A830_PM4_INTERNAL a830_status_t a830_pm4i_emit_stage_tex_samp(a830_pm4_stream_t *stream,
                                                              uint32_t stage,
                                                              const a830_bound_texture_t *textures,
                                                              uint32_t tex_mask,
                                                              const a830_sampler_desc_t *samplers,
                                                              uint32_t samp_mask,
                                                              uint64_t descriptor_bo_iova,
                                                              void *descriptor_bo_cpu,
                                                              uint32_t descriptor_bo_size,
                                                              uint32_t *out_ntex,
                                                              uint32_t *out_nsamp,
                                                              uint32_t *out_used_bytes);
A830_PM4_INTERNAL a830_status_t a830_pm4i_emit_clear_2d_raw_ex(a830_pm4_stream_t *stream,
                                                               const a830_surface_desc_t *surface,
                                                               const a830_format_info_t *finfo,
                                                               const a830_rect_t *rect,
                                                               const uint32_t clear_dw[4],
                                                               bool in_sysmem_rp);

/* B6-3a barrier state trackers (hot inline). */
static inline void b6_state_set(a830_pm4_stream_t *s, uint32_t bits) {
    if (s != NULL) s->barrier_state |= bits;
}
static inline void b6_state_clear(a830_pm4_stream_t *s, uint32_t bits) {
    if (s != NULL) s->barrier_state &= ~bits;
}

/* Event-level state transitions (air2ir3 barrier_coalesce semantics): */
static inline void b6_on_ccu_clean(a830_pm4_stream_t *s) {
    /* A fresh clean supersedes older invalidations; writeback in flight. */
    b6_state_set(s, A830_BARRIER_STATE_CCU_FLUSHED);
    b6_state_clear(s, A830_BARRIER_STATE_CCU_INVALIDATED |
                       A830_BARRIER_STATE_WFI_DONE);
}
static inline void b6_on_ccu_inv(a830_pm4_stream_t *s) {
    b6_state_set(s, A830_BARRIER_STATE_CCU_INVALIDATED);
}
static inline void b6_on_uche_clean(a830_pm4_stream_t *s) {
    b6_state_set(s, A830_BARRIER_STATE_UCHE_FLUSHED);
    b6_state_clear(s, A830_BARRIER_STATE_UCHE_INVALIDATED);
}
static inline void b6_on_uche_inv(a830_pm4_stream_t *s) {
    b6_state_set(s, A830_BARRIER_STATE_UCHE_INVALIDATED);
}
static inline void b6_on_wfi(a830_pm4_stream_t *s) {
    b6_state_set(s, A830_BARRIER_STATE_WFI_DONE);
}


static inline uint32_t f32_bits(float v) {
    uint32_t u = 0;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static inline uint32_t f32_to_f16_rtz(float v) {
    uint32_t x = f32_bits(v);
    uint32_t sign = (x >> 16) & 0x8000u;
    uint32_t abs_x = x & 0x7FFFFFFFu;

    if (abs_x > 0x7F800000u) {
        return sign | 0x7E00u; /* NaN */
    }
    if (abs_x >= 0x47800000u) {
        return sign | 0x7C00u; /* Infinity or overflow to Inf */
    }
    if (abs_x < 0x38800000u) {
        if (abs_x < 0x33000000u) {
            return sign; /* Flush subnormal underflow to zero */
        }
        uint32_t exp = abs_x >> 23;
        uint32_t mant = 0x00800000u | (abs_x & 0x007FFFFFu);
        uint32_t shift = 126u - exp;
        if (shift >= 24u) {
            return sign;
        }
        return sign | (mant >> shift);
    }
    return sign | (((abs_x - 0x38000000u) >> 13) & 0x7FFFu);
}

static inline float clamp01(float v) {
    if (v <= 0.0f) return 0.0f;
    if (v >= 1.0f) return 1.0f;
    return v;
}

static inline float linear_to_srgb(float v) {
    float c = clamp01(v);
    if (c <= 0.0031308f) {
        return c * 12.92f;
    }
    return 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}

static inline uint32_t pack_unorm8(float v) {
    float c = clamp01(v);
    uint32_t r = (uint32_t)(c * 255.0f + 0.5f);
    return (r > 255u) ? 255u : r;
}


static inline bool is_kmd_protected_a830_range(uint32_t reg, uint32_t count) {
    /* On gen8+, KMD blocks CP_PROTECT ranges: [0x0000..0x08FF] (incl. CP regs),
     * [0x0E00..0x0FFF] (UCHE/CCHE global), and [0x8E00..0x8EFF] (CP_PROTECT_NORDWR). */
    if (count == 0u) return false;
    const uint32_t hi = reg + count - 1u;
    return (reg <= 0x08FFu) ||
           (reg <= 0x0FFFu && hi >= 0x0E00u) ||
           (reg <= 0x8EFFu && hi >= 0x8E00u);
}

static inline a830_status_t stream_reserve(const a830_pm4_stream_t *stream, uint32_t extra_words) {
    if (!stream || !stream->words) {
        return A830_ERR_INVALID_ARG;
    }
    if (extra_words > stream->word_capacity ||
        stream->word_count > stream->word_capacity - extra_words) {
        return A830_ERR_CAPACITY;
    }
    return A830_OK;
}

static inline uint32_t pm4_odd_parity_fast(uint32_t x) {
    return (uint32_t)(__builtin_parity(x) ^ 1);
}

static inline uint32_t pm4_type4_hdr_fast(uint32_t reg, uint32_t count) {
    return 0x40000000u |
           count |
           (pm4_odd_parity_fast(count) << 7) |
           (reg << 8) |
           (pm4_odd_parity_fast(reg) << 27);
}

static inline uint32_t pm4_type7_hdr_fast(uint32_t op, uint32_t count) {
    return 0x70000000u |
           count |
           (pm4_odd_parity_fast(count) << 15) |
           (op << 16) |
           (pm4_odd_parity_fast(op) << 23);
}

typedef struct pm4_block {
    uint32_t *p;
#ifdef A830_PM4_HOST_TEST
    uint32_t *start;
    uint32_t max_dw;
#endif
} pm4_block_t;

static inline a830_status_t a830_pm4_begin_block(a830_pm4_stream_t *stream,
                                                 uint32_t max_dw,
                                                 pm4_block_t *blk) {
    a830_status_t st = stream_reserve(stream, max_dw);
    if (st != A830_OK) return st;
    blk->p = stream->words + stream->word_count;
#ifdef A830_PM4_HOST_TEST
    blk->start = blk->p;
    blk->max_dw = max_dw;
#endif
    return A830_OK;
}

static inline void a830_pm4_end_block(a830_pm4_stream_t *stream, const pm4_block_t *blk) {
#ifdef A830_PM4_HOST_TEST
    if (blk->p < blk->start || (uint32_t)(blk->p - blk->start) > blk->max_dw) {
        fprintf(stderr, "PM4 block overflow: wrote=%td max=%u\n",
                blk->p - blk->start, blk->max_dw);
        abort();
    }
#endif
    stream->word_count = (uint32_t)(blk->p - stream->words);
}

static inline void emit_reg_fast(uint32_t **pp, uint32_t reg, uint32_t val) {
#ifdef A830_PM4_HOST_TEST
    if (reg > 0x3FFFFu || is_kmd_protected_a830_range(reg, 1u)) {
        fprintf(stderr, "PM4 emit_reg_fast invalid/protected reg=0x%x\n", reg);
        abort();
    }
#endif
    uint32_t *p = *pp;
    p[0] = pm4_type4_hdr_fast(reg, 1u);
    p[1] = val;
    *pp = p + 2;
}

static inline void emit_reg64_fast(uint32_t **pp, uint32_t reg_lo, uint64_t val64) {
#ifdef A830_PM4_HOST_TEST
    if (reg_lo > 0x3FFFEu || is_kmd_protected_a830_range(reg_lo, 2u)) {
        fprintf(stderr, "PM4 emit_reg64_fast invalid/protected reg=0x%x\n", reg_lo);
        abort();
    }
#endif
    uint32_t *p = *pp;
    p[0] = pm4_type4_hdr_fast(reg_lo, 2u);
    p[1] = (uint32_t)(val64 & 0xFFFFFFFFu);
    p[2] = (uint32_t)(val64 >> 32);
    *pp = p + 3;
}

static inline void emit_pkt4_fast(uint32_t **pp, uint32_t reg, const uint32_t *vals, uint32_t count) {
#ifdef A830_PM4_HOST_TEST
    if (reg > 0x3FFFFu || count == 0u || count > 127u ||
        (count - 1u) > (0x3FFFFu - reg) || is_kmd_protected_a830_range(reg, count)) {
        fprintf(stderr, "PM4 emit_pkt4_fast invalid/protected reg=0x%x count=%u\n", reg, count);
        abort();
    }
#endif
    uint32_t *p = *pp;
    p[0] = pm4_type4_hdr_fast(reg, count);
    memcpy(p + 1, vals, (size_t)count * sizeof(uint32_t));
    *pp = p + 1u + count;
}

static inline void emit_pkt7_0_fast(uint32_t **pp, uint32_t op) {
#ifdef A830_PM4_HOST_TEST
    if (op > 127u) {
        fprintf(stderr, "PM4 emit_pkt7_0_fast invalid op=0x%x\n", op);
        abort();
    }
#endif
    uint32_t *p = *pp;
    p[0] = pm4_type7_hdr_fast(op, 0u);
    *pp = p + 1;
}

static inline void emit_pkt7_fast(uint32_t **pp, uint32_t op, const uint32_t *vals, uint32_t count) {
#ifdef A830_PM4_HOST_TEST
    if (op > 127u || count > 0x3FFFu) {
        fprintf(stderr, "PM4 emit_pkt7_fast invalid op=0x%x count=%u\n", op, count);
        abort();
    }
#endif
    uint32_t *p = *pp;
    p[0] = pm4_type7_hdr_fast(op, count);
    if (count > 0u) memcpy(p + 1, vals, (size_t)count * sizeof(uint32_t));
    *pp = p + 1u + count;
}

static inline void emit_pkt7_1_fast(uint32_t **pp, uint32_t op, uint32_t w0) {
#ifdef A830_PM4_HOST_TEST
    if (op > 127u) {
        fprintf(stderr, "PM4 emit_pkt7_1_fast invalid op=0x%x\n", op);
        abort();
    }
#endif
    uint32_t *p = *pp;
    p[0] = pm4_type7_hdr_fast(op, 1u);
    p[1] = w0;
    *pp = p + 2;
}

static inline void emit_event7_fast(uint32_t **pp, enum a830_vgt_event_type ev) {
    emit_pkt7_1_fast(pp, A830_CP_EVENT_WRITE7, a830_gen8_cp_event_write7(ev));
}

static inline void emit_marker_fast(uint32_t **pp, enum a830_gen8_marker mode, bool uses_gmem) {
    emit_pkt7_1_fast(pp, A830_CP_SET_MARKER, a830_gen8_cp_set_marker(mode, uses_gmem ? 1u : 0u));
}

static inline void emit_thread_control_fast(uint32_t **pp, enum a830_cp_thread th) {
    uint32_t cb_dis = (th == A830_CP_SET_THREAD_BR) ? 1u : 0u;
    emit_pkt7_1_fast(pp, A830_CP_THREAD_CONTROL, a830_gen8_cp_thread_control(th, cb_dis, 0u));
}

static inline void emit_vpc_gmem_carveout_fast(uint32_t **pp, a830_pm4_stream_t *stream, bool gmem) {
    emit_thread_control_fast(pp, A830_CP_SET_THREAD_BOTH);
    uint32_t attr_sz   = gmem ? A830_GMEM_VPC_ATTR_SIZE    : A830_SYSMEM_VPC_ATTR_SIZE;
    uint32_t attr_off  = gmem ? A830_GMEM_VPC_ATTR_OFFSET  : A830_SYSMEM_VPC_ATTR_OFFSET;
    uint32_t pos_sz    = gmem ? A830_GMEM_VPC_POS_SIZE     : A830_SYSMEM_VPC_POS_SIZE;
    uint32_t pos_off   = gmem ? A830_GMEM_VPC_POS_OFFSET   : A830_SYSMEM_VPC_POS_OFFSET;
    uint32_t bv_sz     = gmem ? A830_GMEM_VPC_BV_POS_SIZE  : A830_SYSMEM_VPC_BV_POS_SIZE;
    uint32_t bv_off    = gmem ? A830_GMEM_VPC_BV_POS_OFFSET: A830_SYSMEM_VPC_BV_POS_OFFSET;
    uint32_t vpc_regs[6] = { attr_sz, attr_off, pos_sz, pos_off, bv_sz, bv_off };
    emit_pkt4_fast(pp, A830_REG_VPC_ATTR_BUF_GMEM_SIZE, vpc_regs, 6u);
    uint32_t pc_regs[3] = { attr_sz, pos_sz, bv_sz };
    emit_pkt4_fast(pp, A830_REG_PC_ATTR_BUF_GMEM_SIZE, pc_regs, 3u);
    emit_thread_control_fast(pp, A830_CP_SET_THREAD_BR);
    if (!gmem) b6_state_set(stream, A830_BARRIER_STATE_SYSMEM_CARVEOUT_READY);
    else b6_state_clear(stream, A830_BARRIER_STATE_SYSMEM_CARVEOUT_READY);
}

static inline void emit_ccu_cntl_fast(uint32_t **pp, a830_pm4_stream_t *stream, bool gmem) {
    uint32_t ccu = gmem
        ? a830_gen8_rb_ccu_cache_cntl(A830_GMEM_COLOR_CCU_OFFSET, A830_CCU_CACHE_SIZE_EIGHTH,
                                      A830_GMEM_DEPTH_CCU_OFFSET, A830_CCU_CACHE_SIZE_FULL)
        : a830_gen8_rb_ccu_cache_cntl(A830_SYSMEM_COLOR_CCU_OFFSET, A830_CCU_CACHE_SIZE_FULL,
                                      A830_SYSMEM_DEPTH_CCU_OFFSET, A830_CCU_CACHE_SIZE_FULL);
    emit_reg_fast(pp, A830_REG_RB_CCU_CACHE_CNTL, ccu);
    if (gmem) b6_state_set(stream, A830_BARRIER_STATE_CCU_GMEM_REGION);
    else b6_state_clear(stream, A830_BARRIER_STATE_CCU_GMEM_REGION);
}

static inline void emit_window_scissor_fast(uint32_t **pp,
                                            uint32_t x1, uint32_t y1,
                                            uint32_t x2, uint32_t y2) {
    uint32_t win[2] = { a830_gen8_pack_xy14(x1, y1), a830_gen8_pack_xy14(x2, y2) };
    emit_pkt4_fast(pp, A830_REG_GRAS_SC_WINDOW_SCISSOR_TL, win, 2u);
    emit_pkt4_fast(pp, A830_REG_GRAS_A2D_SCISSOR_TL, win, 2u);
}

static inline void emit_window_offset_fast(uint32_t **pp, uint32_t x1, uint32_t y1) {
    uint32_t xy = a830_gen8_pack_xy14(x1, y1);
    emit_reg_fast(pp, A830_REG_A6XX_RB_WINDOW_OFFSET, xy);
    emit_reg_fast(pp, A830_REG_A6XX_RB_RESOLVE_WINDOW_OFFSET, xy);
    emit_reg_fast(pp, A830_REG_SP_WINDOW_OFFSET, xy);
    emit_reg_fast(pp, A830_REG_A6XX_TPL1_WINDOW_OFFSET, xy);
    emit_reg_fast(pp, A830_REG_A7XX_TPL1_A2D_WINDOW_OFFSET, xy);
}

static inline void emit_bin_size_a830_fast(uint32_t **pp,
                                           uint32_t binw,
                                           uint32_t binh,
                                           enum a830_a6xx_render_mode mode,
                                           bool lrz_write_dis) {
    uint32_t bin_val = a830_gen8_rb_cntl(binw, binh, mode, lrz_write_dis ? 1u : 0u);
    uint32_t bin_sz  = a830_gen8_pack_bin_size(binw, binh);
    uint32_t dim15   = a830_gen8_pack_dim15(binw, binh);
    emit_reg_fast(pp, A830_REG_GRAS_SC_BIN_CNTL, bin_val);
    emit_reg_fast(pp, A830_REG_RB_CNTL, bin_val);
    emit_reg_fast(pp, A830_REG_TPL1_BIN_SIZE, bin_sz);
    emit_reg_fast(pp, A830_REG_TPL1_A2D_BIN_SIZE, bin_sz);
    emit_reg_fast(pp, A830_REG_SP_BIN_SIZE, bin_sz);
    uint32_t mrt_dims[8] = { dim15, dim15, dim15, dim15, dim15, dim15, dim15, dim15 };
    emit_pkt4_fast(pp, A830_REG_RB_MRT_GMEM_DIMENSION(0), mrt_dims, 8u);
    uint32_t dsr_dim[3] = { dim15, dim15, dim15 };
    emit_pkt4_fast(pp, A830_REG_RB_DEPTH_GMEM_DIMENSION, dsr_dim, 3u);
    emit_reg_fast(pp, A830_REG_RB_RESOLVE_CNTL_3, bin_sz);
}

static inline void emit_prim_restart_fast(uint32_t **pp, const a830_draw_fast_t *draw) {
    bool use_prim_restart = false;
    if (draw->indexed != 0u) {
        if (draw->prim_restart_explicit != 0u) {
            use_prim_restart = (draw->prim_restart_enable != 0u);
        } else {
            use_prim_restart = (draw->primitive_type == A830_PRIM_TRIANGLE_STRIP ||
                                draw->primitive_type == A830_PRIM_LINE_STRIP);
        }
    }
    const uint32_t pc_cntl_val = use_prim_restart ? 1u : 0u;
    emit_reg_fast(pp, A830_REG_VPC_PC_CNTL, pc_cntl_val);
    emit_reg_fast(pp, A830_REG_PC_CNTL, pc_cntl_val);
    if (use_prim_restart) {
        const uint32_t restart_idx = (draw->prim_restart_explicit != 0u && draw->prim_restart_has_custom != 0u)
            ? ((draw->index_type == 0u) ? (draw->prim_restart_custom_index & 0xFFFFu) : draw->prim_restart_custom_index)
            : ((draw->index_type == 0u) ? 0xFFFFu : 0xFFFFFFFFu);
        emit_reg_fast(pp, A830_REG_PC_RESTART_INDEX, restart_idx);
    }
}

static inline uint64_t surface_iova(const a830_surface_desc_t *surf) {
    if (!surf || !surf->bo || !surf->bo->iova) {
        return 0u;
    }
    return surf->bo->iova + surf->offset;
}

static inline uint64_t surface_pixel_iova(const a830_surface_desc_t *surf) {
    uint64_t base = surface_iova(surf);
    return (base != 0ULL && surf->ubwc != 0u) ? (base + surf->ubwc_pixel_offset) : base;
}

static inline uint64_t surface_flag_iova(const a830_surface_desc_t *surf) {
    return (surf && surf->ubwc != 0u) ? surface_iova(surf) : 0ULL;
}

static inline uint32_t surface_flag_pitch_reg(const a830_surface_desc_t *surf) {
    return (surf && surf->ubwc != 0u)
        ? a830_a6xx_flag_buffer_pitch(surf->ubwc_flag_pitch, surf->ubwc_flag_array_pitch)
        : 0u;
}


static inline uint32_t pack_d32_clear(float v) {
    if (!(v > 0.0f) || v < 0x1p-126f) {
        return f32_bits(0.0f);
    }
    return f32_bits(v);
}

static inline uint32_t pack_depth_clear_for_fmt(uint32_t fmt, float v) {
    if (fmt == A830_FMT_DEPTH16_UNORM) {
        float c = clamp01(v);
        uint32_t u = (uint32_t)(c * 65535.0f + 0.5f);
        return (u > 65535u) ? 65535u : u;
    }
    return pack_d32_clear(v);
}

/* Mesa freedreno_util.h fd_calc_guardband(offset, scale, is_a8xx=true):
 * Computes 9-bit 3.6 fixed-point log2 guardband clip scale so offscreen giant
 * vector geometry (Maps) is clipped before rasterizer 16-bit fixed-point overflow. */

static inline bool chip_id_supported(uint64_t chip_id) {
#ifdef A830_PM4_HOST_TEST
    return chip_id == 0u ||
           chip_id == A830_CHIP_ID ||
           chip_id == A830_CHIP_ID_ALT;
#else
    (void)chip_id;
    return true;
#endif
}

static inline uint32_t find_sysval_regid(const a830_ir3_shader_t *shader, uint32_t slot) {
    if (!shader) {
        return 0xFCu;
    }
    for (uint32_t i = 0; i < shader->input_count && i < A830_MAX_IO; i++) {
        if (shader->inputs[i].sysval && shader->inputs[i].slot == slot) {
            return shader->inputs[i].regid & 0xFFu;
        }
    }
    return 0xFCu;
}

static inline uint32_t shader_branchstack_hw(const a830_ir3_shader_t *s) {
    /* Adreno Gen8 pairs branchstack entries; round odd counts up to an even boundary. */
    return s->branchstack_hw ? s->branchstack_hw : ((s->branchstack + 1u) & ~1u);
}

static inline enum a830_adreno_compare_func map_compare_func(uint32_t fn, bool *out_ok) {
    if (fn <= A830_FUNC_ALWAYS) {
        *out_ok = true;
        return (enum a830_adreno_compare_func)fn;
    }
    *out_ok = false;
    return A830_FUNC_ALWAYS;
}

static inline enum a830_a3xx_stencil_op map_stencil_op(uint32_t op, bool *out_ok) {
    if (op <= A830_STENCIL6_DECR_WRAP) {
        *out_ok = true;
        return (enum a830_a3xx_stencil_op)op;
    }
    *out_ok = false;
    return A830_STENCIL6_KEEP;
}

static inline enum a830_a3xx_rb_blend_opcode map_blend_op(uint32_t op, bool *out_ok) {
    if (op <= A830_BLEND_MAX_DST_SRC) {
        *out_ok = true;
        return (enum a830_a3xx_rb_blend_opcode)op;
    }
    *out_ok = false;
    return A830_BLEND_DST_PLUS_SRC;
}

static inline enum a830_rb_factor map_blend_factor(uint32_t factor, bool *out_ok) {
    *out_ok = true;
    switch (factor) {
    case A830_BLEND_ZERO:                  return A830_FACTOR_ZERO;
    case A830_BLEND_ONE:                   return A830_FACTOR_ONE;
    case A830_BLEND_SRC_COLOR:             return A830_FACTOR_SRC_COLOR;
    case A830_BLEND_ONE_MINUS_SRC_COLOR:   return A830_FACTOR_ONE_MINUS_SRC_COLOR;
    case A830_BLEND_SRC_ALPHA:             return A830_FACTOR_SRC_ALPHA;
    case A830_BLEND_ONE_MINUS_SRC_ALPHA:   return A830_FACTOR_ONE_MINUS_SRC_ALPHA;
    case A830_BLEND_DST_COLOR:             return A830_FACTOR_DST_COLOR;
    case A830_BLEND_ONE_MINUS_DST_COLOR:   return A830_FACTOR_ONE_MINUS_DST_COLOR;
    case A830_BLEND_DST_ALPHA:             return A830_FACTOR_DST_ALPHA;
    case A830_BLEND_ONE_MINUS_DST_ALPHA:   return A830_FACTOR_ONE_MINUS_DST_ALPHA;
    case A830_BLEND_SRC_ALPHA_SATURATED:   return A830_FACTOR_SRC_ALPHA_SATURATE;
    case A830_BLEND_CONSTANT_COLOR:        return A830_FACTOR_CONSTANT_COLOR;
    case A830_BLEND_ONE_MINUS_CONST_COLOR: return A830_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case A830_BLEND_CONSTANT_ALPHA:        return A830_FACTOR_CONSTANT_ALPHA;
    case A830_BLEND_ONE_MINUS_CONST_ALPHA: return A830_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    /* fix16: SRC1 dual-source factors (contract 15..18 -> rb_factor 20..23,
     * A830 regs + Mesa Turnip parity). Without these the switch fell to
     * default and every draw with an SRC1 factor failed the whole batch
     * (QQ/ANGLE Electron, MyGo Music, Skia subpixel text: status=-1). */
    case A830_BLEND_SRC1_COLOR:            return A830_FACTOR_SRC1_COLOR;
    case A830_BLEND_ONE_MINUS_SRC1_COLOR:  return A830_FACTOR_ONE_MINUS_SRC1_COLOR;
    case A830_BLEND_SRC1_ALPHA:            return A830_FACTOR_SRC1_ALPHA;
    case A830_BLEND_ONE_MINUS_SRC1_ALPHA:  return A830_FACTOR_ONE_MINUS_SRC1_ALPHA;
    default:
        *out_ok = false;
        return A830_FACTOR_ZERO;
    }
}


static inline void pack_r2d_clear_color(const a830_format_info_t *finfo,
                                 const float clear_color[4],
                                 uint32_t out_dw[4]) {
    memset(out_dw, 0, sizeof(uint32_t) * 4u);
    if (!finfo || !clear_color) {
        return;
    }

    if (finfo->r2d_ifmt == A830_R2D_UNORM8 || finfo->r2d_ifmt == A830_R2D_UNORM8_SRGB) {
        for (uint32_t i = 0; i < 4u; i++) {
            float val = clear_color[i];
            if (finfo->is_srgb && i < 3u) {
                val = linear_to_srgb(val);
            }
            out_dw[i] = pack_unorm8(val);
        }
    } else if (finfo->r2d_ifmt == A830_R2D_FLOAT16) {
        for (uint32_t i = 0; i < 4u; i++) {
            out_dw[i] = f32_to_f16_rtz(clear_color[i]);
        }
    } else {
        for (uint32_t i = 0; i < 4u; i++) {
            out_dw[i] = f32_bits(clear_color[i]);
        }
    }
}

static inline uint32_t pack_clear_unorm_bits(float v, uint32_t bits) {
    const float max_val = (float)((1u << bits) - 1u);
    const uint32_t u = (uint32_t)(clamp01(v) * max_val + 0.5f);
    return u;
}

static inline uint32_t pack_clear_snorm_bits(float v, uint32_t bits) {
    const float max_val = (float)((1u << (bits - 1u)) - 1u);
    float c = v;
    if (c > 1.0f) c = 1.0f;
    if (c < -1.0f) c = -1.0f;
    const int32_t s = (int32_t)(c * max_val + (c >= 0.0f ? 0.5f : -0.5f));
    return (uint32_t)s & ((1u << bits) - 1u);
}

static inline uint32_t pack_clear_uint_bits(float v, uint32_t bits) {
    if (bits == 32u) return f32_bits(v);
    const float max_val = (float)((1u << bits) - 1u);
    float c = v;
    if (!(c > 0.0f)) c = 0.0f; /* also maps NaN to 0 without UB */
    if (c > max_val) c = max_val;
    return ((uint32_t)c) & ((1u << bits) - 1u);
}

static inline uint32_t pack_clear_sint_bits(float v, uint32_t bits) {
    if (bits == 32u) return f32_bits(v);
    const float max_val = (float)((1u << (bits - 1u)) - 1u);
    const float min_val = (float)(-(1 << (bits - 1u)));
    float c = v;
    if (!(c >= min_val)) c = min_val; /* also maps NaN to min_val without UB */
    if (c > max_val) c = max_val;
    return ((uint32_t)(int32_t)c) & ((1u << bits) - 1u);
}

/* Mesa 26.3.3 tu_clear_blit.cc:2214-2298 pack_blit_event_clear_value (PACK_F packed texel,
 * NOT R2D one-channel-per-dword). Channel component widths & encoding are taken from the
 * real FMT6 format so R16_UNORM (bpp/4==0 used to emit 0), RGB10A2 (0x37), 16F, SNORM & ints
 * are all packed at their native bit widths (sRGB converts only RGB channels to gamma). */

static inline uint32_t pack_sp_a2d_output_info_a830(uint32_t src_fmt_hw,
                                             const a830_format_info_t *dst_info) {
    uint32_t color_fmt = (uint32_t)dst_info->fmt;
    if (color_fmt == A830_FMT6_10_10_10_2_UNORM_DEST) {
        color_fmt = A830_FMT6_16_16_16_16_FLOAT;
    }
    const uint32_t half = (src_fmt_hw == A830_FMT6_16_FLOAT ||
                           src_fmt_hw == A830_FMT6_16_16_FLOAT ||
                           src_fmt_hw == A830_FMT6_16_16_16_16_FLOAT ||
                           src_fmt_hw == A830_FMT6_11_11_10_FLOAT) ? 1u : 0u;
    return half |
           (((uint32_t)dst_info->a2d_out_type & 0x3u) << 1) |
           ((color_fmt & 0xFFu) << 3) |
           (dst_info->is_srgb ? (1u << 11) : 0u) |
           (0xFu << 12);
}



static inline void pack_buffer_uav_desc_a830(uint64_t iova,
                                      uint64_t size_bytes,
                                      uint32_t out_dw[A830_TEX_DESC_DWORDS]) {
    memset(out_dw, 0, sizeof(uint32_t) * A830_TEX_DESC_DWORDS);
    uint64_t elements = size_bytes / 4u;
    if (elements == 0u) elements = 1u;
    if (elements > 0xFFFFFFFFULL) elements = 0xFFFFFFFFULL;
    uint32_t el = (uint32_t)elements;
    out_dw[0] = (uint32_t)(iova & 0xFFFFFFFFu);
    out_dw[1] = ((uint32_t)(iova >> 32) & 0x1FFFFu) |
                (((uint32_t)A830_TEX_BUFFER & 0x7u) << 17) |
                (1u << 20); /* STRUCTSIZETEXELS = 1 */
    out_dw[2] = el;
    out_dw[3] = a830_gen8_tex_memobj_3(A830_FMT6_32_UINT, A830_SWAP_WZYX,
                                       A830_GEN8_SWIZ_X, A830_GEN8_SWIZ_Y,
                                       A830_GEN8_SWIZ_Z, A830_GEN8_SWIZ_W);
    out_dw[4] = a830_gen8_tex_memobj_4(A830_TILE6_LINEAR, 0u, 0u, 0u, 0u, 0u);
}


static inline a830_status_t emit_const_load_direct(a830_pm4_stream_t *stream,
                                                   uint32_t stage,
                                                   uint32_t dst_vec4,
                                                   uint32_t size_vec4,
                                                   const uint32_t *dwords) {
    if (size_vec4 == 0u || !dwords) {
        return A830_OK;
    }
    return a830_pm4i_emit_const_load_direct_bytes(stream, stage, dst_vec4, size_vec4,
                                        dwords, size_vec4 * 16u);
}


static inline void fill_cs_driver_params(const a830_ir3_shader_t *shader,
                                  const a830_compute_dispatch_desc_t *disp,
                                  uint32_t dp[16]) {
    if (!shader || !disp) {
        memset(dp, 0, sizeof(uint32_t) * 16u);
        return;
    }
    uint32_t sg = shader->subgroup_size ? shader->subgroup_size
                                        : (shader->double_threadsize ? 128u : 64u);
    uint32_t sg_shift = 0u;
    while ((1u << sg_shift) < sg && sg_shift < 10u) {
        sg_shift++;
    }
    /* Matches Mesa struct ir3_driver_params_cs (4 vec4s = 64 bytes) */
    dp[0]  = disp->threadgroups[0];
    dp[1]  = disp->threadgroups[1];
    dp[2]  = disp->threadgroups[2];
    dp[3]  = 3u; /* work_dim */
    dp[4]  = 0u; dp[5] = 0u; dp[6] = 0u;
    dp[7]  = sg;
    dp[8]  = disp->threads_per_tg[0];
    dp[9]  = disp->threads_per_tg[1];
    dp[10] = disp->threads_per_tg[2];
    dp[11] = sg_shift;
    dp[12] = 0u; dp[13] = 0u; dp[14] = 0u; dp[15] = 0u;
}

static inline void fill_vs_driver_params(const a830_draw_desc_t *draw, uint32_t dp[40]) {
    dp[0] = 0u;
    if (!draw) {
        memset(dp + 1, 0, sizeof(uint32_t) * 39u);
        return;
    }
    /* Matches Mesa struct ir3_driver_params_vs (40 dwords = 160 bytes) */
    dp[1] = draw->indexed ? (uint32_t)draw->base_vertex : draw->vertex_start;
    dp[2] = draw->base_instance;
    dp[3] = draw->vertex_count;
    dp[4] = draw->indexed ? 0xFFFFFFFFu : 0u;
    memset(dp + 5, 0, sizeof(uint32_t) * 35u);
}

/* Emit bindful A6XX_UBO descriptors (ST6_UBO, A6xx..A8xx) so dynamic-offset
 * nir_load_ubo -> nir_lower_ubo_vec4 -> ldc reads valid UBO base/size slots.
 * Matches Mesa fd6_const.cc:fd6_emit_ubos() & a6xx_descriptors.xml:A6XX_UBO. */

static inline enum a830_a3xx_msaa_samples map_msaa_samples_u32(uint32_t samples) {
    if (samples >= 8u) return A830_MSAA_EIGHT;
    if (samples >= 4u) return A830_MSAA_FOUR;
    if (samples >= 2u) return A830_MSAA_TWO;
    return A830_MSAA_ONE;
}


static inline void emit_pvtmem_regs_fast(uint32_t **pp,
                                         uint32_t reg_param, uint32_t reg_base,
                                         uint32_t reg_size, uint32_t reg_stack,
                                         uint32_t param, uint64_t base,
                                         uint32_t sz, uint32_t stack) {
    emit_reg_fast(pp, reg_param, param);
    emit_reg64_fast(pp, reg_base, base);
    emit_reg_fast(pp, reg_size, sz);
    emit_reg_fast(pp, reg_stack, stack);
}


static inline void encode_cabi_pvtmem_a830(uint64_t va, uint32_t per_item,
                                           uint32_t total_sp, uint8_t per_wave,
                                           uint32_t *out_param, uint64_t *out_base,
                                           uint32_t *out_sz, uint32_t *out_stack) {
    uint32_t param = 0u, sz = 0u, stack = 0u;
    uint64_t base = 0ULL;
    if (per_item > 0u && va != 0ULL) {
        uint32_t eff_total_sp = total_sp;
        if (eff_total_sp == 0u) {
            uint64_t pf = a830_pvtmem_next_pow2(a830_pvtmem_align(per_item, 512ULL));
            uint64_t slots = (per_wave != 0u) ? 8192ULL : 4096ULL;
            uint64_t req_sp = a830_pvtmem_align(pf * slots, 4096ULL);
            if (req_sp <= 0x3FFFF000ULL) {
                eff_total_sp = (uint32_t)req_sp;
            }
        }
        /* 4 Carbon §2a: ceiling shifts to prevent small-size truncation to 0 */
        param = ((per_item + 511u) >> 9u) & 0xFFu;
        base  = va;
        sz    = (((eff_total_sp + 4095u) >> 12u) & 0x3FFFFu) | (per_wave ? (1u << 31) : 0u);
        stack = ((eff_total_sp + 2047u) >> 11u) & 0x7FFFFu;
    }
    *out_param = param;
    *out_base  = base;
    *out_sz    = sz;
    *out_stack = stack;
}


#endif /* A830_PM4_ENCODER_INTERNAL_H */
