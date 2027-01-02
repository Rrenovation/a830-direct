/* SPDX-License-Identifier: MIT */
/*
 * a830_pm4_3d.c — Adreno 830 (Gen8, 0x44050001) 3D graphics pipeline, state,
 * linkage, VFD, fb-fetch barrier, and direct/indirect draw emitters.
 */

#include "a830_pm4_encoder_internal.h"

static uint32_t calc_a830_guardband_adj(float offset, float scale) {
    float abs_s = fabsf(scale);
    if (!(abs_s > 1.0f)) {
        return 0x1FFu;
    }
    /* A8XX guardband limit is [-32768, 32767]. Max safe ratio inside guardband: */
    const float gb_max = 32767.0f;
    float max_extent = gb_max - fabsf(offset);
    if (max_extent < abs_s) {
        return 0u;
    }
    float ratio = max_extent / abs_s;
    if (!(ratio > 1.0f)) {
        return 0u;
    }
    float lg = log2f(ratio);
    if (lg <= 0.0f) return 0u;
    uint32_t fx = (uint32_t)(lg * 64.0f); /* 3.6 fixed point */
    return (fx > 0x1FFu) ? 0x1FFu : fx;
}


static enum a830_pc_di_primtype map_prim_type(uint32_t prim_type, bool *out_ok) {
    *out_ok = true;
    switch (prim_type) {
    case A830_PRIM_POINT:          return A830_DI_PT_POINTLIST;
    case A830_PRIM_LINE:           return A830_DI_PT_LINELIST;
    case A830_PRIM_LINE_STRIP:     return A830_DI_PT_LINESTRIP;
    case A830_PRIM_TRIANGLE:       return A830_DI_PT_TRILIST;
    case A830_PRIM_TRIANGLE_STRIP: return A830_DI_PT_TRISTRIP;
    default:
        *out_ok = false;
        return A830_DI_PT_NONE;
    }
}

/* -------------------------------------------------------------------------- */
/* Public Packet Framing & Validator                                          */
/* -------------------------------------------------------------------------- */


static inline uint8_t u32_to_enum_u8(uint32_t v) {
    return (v <= 254u) ? (uint8_t)v : 0xFFu;
}

static void pack_pso_template_from_cabi(const a830_pm4_cabi_draw_state_t *cabi,
                                        a830_pso_draw_template_t *out) {
    memset(out, 0, sizeof(*out));
    out->vs_const_spans       = cabi->vs_const_spans;
    out->vs_const_span_count  = cabi->vs_const_span_count;
    out->vs_const_max_vec4    = cabi->vs_const_max_vec4;
    out->fs_const_spans       = cabi->fs_const_spans;
    out->fs_const_span_count  = cabi->fs_const_span_count;
    out->fs_const_max_vec4    = cabi->fs_const_max_vec4;
    out->vs_ubo_mask          = cabi->vs_ubo_mask;
    if (cabi->vs_ubo_mask != 0u) memcpy(out->vs_ubo_desc, cabi->vs_ubo_desc, sizeof(out->vs_ubo_desc));
    out->fs_ubo_mask          = cabi->fs_ubo_mask;
    if (cabi->fs_ubo_mask != 0u) memcpy(out->fs_ubo_desc, cabi->fs_ubo_desc, sizeof(out->fs_ubo_desc));
    out->fb_fetch_ntex        = cabi->fb_fetch_ntex;
    out->fb_fetch_use_indirect = cabi->fb_fetch_use_indirect;
    out->has_cabi_linkage     = cabi->has_cabi_linkage;
    out->has_cabi_mrt         = cabi->has_cabi_mrt;
    out->has_cabi_pvtmem      = cabi->has_cabi_pvtmem;
    if (cabi->has_cabi_linkage) {
        out->vs_out_count       = cabi->vs_out_count;
        out->sp_out_reg_count   = cabi->sp_out_reg_count;
        out->sp_vpc_dst_count   = cabi->sp_vpc_dst_count;
        memcpy(out->vs_out_reg, cabi->vs_out_reg, sizeof(out->vs_out_reg));
        memcpy(out->vs_vpc_dst, cabi->vs_vpc_dst, sizeof(out->vs_vpc_dst));
        out->vpc_stride         = cabi->vpc_stride;
        out->pos_loc            = cabi->pos_loc;
        out->psize_loc          = cabi->psize_loc;
        out->num_nonpos_var     = cabi->num_nonpos_var;
        out->clip_mask          = cabi->clip_mask;
        out->clip_dist_03_loc   = cabi->clip_dist_03_loc;
        out->clip_dist_47_loc   = cabi->clip_dist_47_loc;
        out->layer_loc          = cabi->layer_loc;
        out->viewport_loc       = cabi->viewport_loc;
        out->primid_loc         = cabi->primid_loc;
        out->viewid_loc         = cabi->viewid_loc;
        out->fill_mode          = cabi->fill_mode;
        memcpy(out->vpc_interp_mode, cabi->vpc_interp_mode, sizeof(out->vpc_interp_mode));
        memcpy(out->vpc_ps_repl_mode, cabi->vpc_ps_repl_mode, sizeof(out->vpc_ps_repl_mode));
        memcpy(out->varmask, cabi->varmask, sizeof(out->varmask));
        memcpy(out->ij_regid, cabi->ij_regid, sizeof(out->ij_regid));
        out->face_regid         = cabi->face_regid;
        out->samp_id_regid      = cabi->samp_id_regid;
        out->smask_in_regid     = cabi->smask_in_regid;
        out->coord_xy_regid     = cabi->coord_xy_regid;
        out->coord_zw_regid     = cabi->coord_zw_regid;
        out->fragcoord_compmask = cabi->fragcoord_compmask;
        out->ps_sysval_regs     = cabi->ps_sysval_regs;
        out->vfd_vertex_regid   = cabi->vfd_vertex_regid;
        out->vfd_instance_regid = cabi->vfd_instance_regid;
        out->has_varmask        = cabi->has_varmask;
        out->has_psize          = cabi->has_psize;
        out->raster_discard     = cabi->raster_discard;
        out->depth_clip_neg1_to_1 = cabi->depth_clip_neg1_to_1;
        out->has_varyings       = cabi->has_varyings;
        out->frag_face          = cabi->frag_face;
        out->sample_shading     = cabi->sample_shading;
        out->post_depth_cov     = cabi->post_depth_cov;
        out->need_pixlod        = cabi->need_pixlod;
        out->need_full_quad     = cabi->need_full_quad;
        out->force_late_z       = cabi->force_late_z;
        out->prefetch_eoq       = cabi->prefetch_eoq;
        out->alpha_to_coverage  = cabi->alpha_to_coverage;
        out->alpha_to_one       = cabi->alpha_to_one;
        out->blend_dual_src     = cabi->blend_dual_src;
        out->fs_dual_src_blend  = cabi->fs_dual_src_blend;
    }
    if (cabi->has_cabi_mrt) {
        out->mrt_count          = cabi->mrt_count;
        memcpy(out->frag_out_reg, cabi->frag_out_reg, sizeof(out->frag_out_reg));
        out->out_mask           = cabi->out_mask;
        out->out_const_mask     = cabi->out_const_mask;
        out->fs_depth_regid     = cabi->fs_depth_regid;
        out->fs_smask_regid     = cabi->fs_smask_regid;
        out->fs_stencilref_regid = cabi->fs_stencilref_regid;
    }
    if (cabi->has_cabi_pvtmem) {
        out->vs_pvtmem_va            = cabi->vs_pvtmem_va;
        out->vs_pvtmem_size_per_item = cabi->vs_pvtmem_size_per_item;
        out->vs_pvtmem_total_size    = cabi->vs_pvtmem_total_size;
        out->vs_pvtmem_per_wave      = cabi->vs_pvtmem_per_wave;
        out->fs_pvtmem_va            = cabi->fs_pvtmem_va;
        out->fs_pvtmem_size_per_item = cabi->fs_pvtmem_size_per_item;
        out->fs_pvtmem_total_size    = cabi->fs_pvtmem_total_size;
        out->fs_pvtmem_per_wave      = cabi->fs_pvtmem_per_wave;
    }
    out->fs_uses_uav_store = cabi->fs_uses_uav_store;
}

static void pack_draw_fast_from_desc(const a830_draw_desc_t *draw, a830_draw_fast_t *out) {
    memset(out, 0, sizeof(*out));
    out->viewport                 = draw->viewport;
    out->index_offset             = draw->index_offset;
    out->index_bo                 = draw->index_bo;
    out->vs                       = draw->vs;
    out->fs                       = draw->fs;
    out->vs_iova                  = draw->vs_iova;
    out->fs_iova                  = draw->fs_iova;
    out->indirect_iova            = draw->indirect_iova;
    out->indirect_offset          = draw->indirect_offset;
    out->visibility_iova          = draw->visibility_iova;
    out->visibility_offset        = draw->visibility_offset;
    out->scissor                  = draw->scissor;
    out->color_blend_mask         = draw->color_blend_mask;
    if (draw->color_blend_mask != 0u) {
        for (uint32_t i = 0u; i < A830_MAX_COLOR_RTS; ++i) {
            if ((draw->color_blend_mask & (1u << i)) == 0u) continue;
            out->color_blend[i].blend_enable = draw->color_blend[i].blend_enable ? 1u : 0u;
            out->color_blend[i].rgb_op       = u32_to_enum_u8((uint32_t)draw->color_blend[i].rgb_op);
            out->color_blend[i].alpha_op     = u32_to_enum_u8((uint32_t)draw->color_blend[i].alpha_op);
            out->color_blend[i].src_rgb      = u32_to_enum_u8((uint32_t)draw->color_blend[i].src_rgb);
            out->color_blend[i].dst_rgb      = u32_to_enum_u8((uint32_t)draw->color_blend[i].dst_rgb);
            out->color_blend[i].src_alpha    = u32_to_enum_u8((uint32_t)draw->color_blend[i].src_alpha);
            out->color_blend[i].dst_alpha    = u32_to_enum_u8((uint32_t)draw->color_blend[i].dst_alpha);
            out->color_blend[i].write_mask   = (uint8_t)(draw->color_blend[i].write_mask & 0xFu);
        }
    }
    out->depth_stencil.depth_test_enable   = draw->depth_stencil.depth_test_enable ? 1u : 0u;
    out->depth_stencil.depth_write_enable  = draw->depth_stencil.depth_write_enable ? 1u : 0u;
    out->depth_stencil.depth_compare_func  = u32_to_enum_u8((uint32_t)draw->depth_stencil.depth_compare_func);
    out->depth_stencil.stencil_test_enable = draw->depth_stencil.stencil_test_enable ? 1u : 0u;
    if (draw->depth_stencil.stencil_test_enable != 0u) {
        out->depth_stencil.front.compare_func          = u32_to_enum_u8((uint32_t)draw->depth_stencil.front.compare_func);
        out->depth_stencil.front.stencil_fail_op       = u32_to_enum_u8((uint32_t)draw->depth_stencil.front.stencil_fail_op);
        out->depth_stencil.front.depth_fail_op         = u32_to_enum_u8((uint32_t)draw->depth_stencil.front.depth_fail_op);
        out->depth_stencil.front.depth_stencil_pass_op = u32_to_enum_u8((uint32_t)draw->depth_stencil.front.depth_stencil_pass_op);
        out->depth_stencil.front.read_mask             = (uint8_t)(draw->depth_stencil.front.read_mask & 0xFFu);
        out->depth_stencil.front.write_mask            = (uint8_t)(draw->depth_stencil.front.write_mask & 0xFFu);
        out->depth_stencil.back.compare_func           = u32_to_enum_u8((uint32_t)draw->depth_stencil.back.compare_func);
        out->depth_stencil.back.stencil_fail_op        = u32_to_enum_u8((uint32_t)draw->depth_stencil.back.stencil_fail_op);
        out->depth_stencil.back.depth_fail_op          = u32_to_enum_u8((uint32_t)draw->depth_stencil.back.depth_fail_op);
        out->depth_stencil.back.depth_stencil_pass_op  = u32_to_enum_u8((uint32_t)draw->depth_stencil.back.depth_stencil_pass_op);
        out->depth_stencil.back.read_mask              = (uint8_t)(draw->depth_stencil.back.read_mask & 0xFFu);
        out->depth_stencil.back.write_mask             = (uint8_t)(draw->depth_stencil.back.write_mask & 0xFFu);
    }
    memcpy(out->blend_color, draw->blend_color, sizeof(out->blend_color));
    out->vertex_start              = draw->vertex_start;
    out->vertex_count              = draw->vertex_count;
    out->instance_count            = draw->instance_count;
    out->base_instance             = draw->base_instance;
    out->base_vertex               = draw->base_vertex;
    out->stencil_ref_front         = draw->stencil_ref_front;
    out->stencil_ref_back          = draw->stencil_ref_back;
    out->draw_flags                = draw->draw_flags;
    out->depth_bias                = draw->depth_bias;
    out->depth_bias_slope_scale    = draw->depth_bias_slope_scale;
    out->depth_bias_clamp          = draw->depth_bias_clamp;
    out->memory_barrier_mask       = draw->memory_barrier_mask;
    out->visibility_mode           = draw->visibility_mode;
    out->guardband_horz            = draw->guardband_horz;
    out->guardband_vert            = draw->guardband_vert;
    out->prim_restart_custom_index = draw->prim_restart_custom_index;
    out->indirect_draw_count       = draw->indirect_draw_count;
    out->indirect_stride           = draw->indirect_stride;
    out->primitive_type            = u32_to_enum_u8((uint32_t)draw->primitive_type);
    out->indexed                   = draw->indexed ? 1u : 0u;
    out->index_type                = (uint8_t)(draw->index_type & 0xFFu);
    out->cull_mode                 = u32_to_enum_u8((uint32_t)draw->cull_mode);
    out->winding                   = u32_to_enum_u8((uint32_t)draw->winding);
    out->is_indirect               = draw->is_indirect ? 1u : 0u;
    out->has_explicit_guardband    = draw->has_explicit_guardband;
    out->prim_restart_explicit     = draw->prim_restart_explicit;
    out->prim_restart_enable       = draw->prim_restart_enable;
    out->prim_restart_has_custom   = draw->prim_restart_has_custom;
}

static a830_status_t emit_draw_blend_state(a830_pm4_stream_t *stream,
                                           const a830_draw_fast_t *draw,
                                           const a830_pso_draw_template_t *pso,
                                           const a830_draw_dyn_state_t *dyn,
                                           uint32_t dirty) {
    const bool emit_blend = (dirty & A830_DRAW_DIRTY_BLEND) != 0u;
    const bool emit_bconst = (dirty & A830_DRAW_DIRTY_BLEND_CONST) != 0u;
    if (!emit_blend && !emit_bconst) return A830_OK;
    a830_status_t st;
    if (!emit_blend) {
        if (draw->color_blend_mask != 0u) {
            pm4_block_t blk;
            st = a830_pm4_begin_block(stream, 8u, &blk);
            if (st != A830_OK) return st;
            uint32_t *p = blk.p;
            uint32_t bconst[4] = {
                f32_bits(draw->blend_color[0]),
                f32_bits(draw->blend_color[1]),
                f32_bits(draw->blend_color[2]),
                f32_bits(draw->blend_color[3])
            };
            emit_pkt4_fast(&p, A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32, bconst, 4u);
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
        }
        return A830_OK;
    }
    uint32_t dual_src = (pso && pso->has_cabi_linkage && pso->blend_dual_src) ? 1u : 0u;
    uint32_t a2c      = (pso && pso->has_cabi_linkage && pso->alpha_to_coverage) ? 1u : 0u;
    uint32_t a2o      = (pso && pso->has_cabi_linkage && pso->alpha_to_one) ? 1u : 0u;
    const uint32_t eff_samples = (dyn->rp_sample_count > 1u) ? (uint32_t)dyn->rp_sample_count : 1u;
    const uint32_t eff_sample_mask = (eff_samples > 1u && eff_samples <= 8u) ? ((1u << eff_samples) - 1u) : 0xFFFFu;
    const uint32_t inactive_mrt_w0 = (pso && pso->has_cabi_mrt) ? 0u : (0xFu << 7);
    uint32_t mrt_ctrls[A830_MAX_COLOR_RTS][2];
    uint32_t sp_mrts[A830_MAX_COLOR_RTS];
    uint32_t blend_enable_mask = 0u;
    if (draw->color_blend_mask != 0u) {
        for (uint32_t i = 0; i < A830_MAX_COLOR_RTS; i++) {
            if (draw->color_blend_mask & (1u << i)) {
                const a830_color_blend_compact_t *cb = &draw->color_blend[i];
                bool ok = false;
                enum a830_a3xx_rb_blend_opcode rgb_op = map_blend_op(cb->rgb_op, &ok);
                if (!ok) return A830_ERR_INVALID_ARG;
                enum a830_a3xx_rb_blend_opcode alpha_op = map_blend_op(cb->alpha_op, &ok);
                if (!ok) return A830_ERR_INVALID_ARG;
                enum a830_rb_factor src_rgb = map_blend_factor(cb->src_rgb, &ok);
                if (!ok) return A830_ERR_INVALID_ARG;
                enum a830_rb_factor dst_rgb = map_blend_factor(cb->dst_rgb, &ok);
                if (!ok) return A830_ERR_INVALID_ARG;
                enum a830_rb_factor src_a = map_blend_factor(cb->src_alpha, &ok);
                if (!ok) return A830_ERR_INVALID_ARG;
                enum a830_rb_factor dst_a = map_blend_factor(cb->dst_alpha, &ok);
                if (!ok) return A830_ERR_INVALID_ARG;

                uint32_t en = (cb->blend_enable != 0u) ? 1u : 0u;
                uint32_t wmask = cb->write_mask & 0xFu;
                if (en) blend_enable_mask |= (1u << i);

                mrt_ctrls[i][0] = a830_gen8_rb_mrt_control(en, en, 0u, 0u, wmask);
                mrt_ctrls[i][1] = a830_gen8_rb_mrt_blend_control(src_rgb, rgb_op, dst_rgb,
                                                                 src_a, alpha_op, dst_a);
                sp_mrts[i] = a830_gen8_sp_mrt_blend_cntl(en, en, wmask);
            } else {
                mrt_ctrls[i][0] = inactive_mrt_w0;
                mrt_ctrls[i][1] = 0u;
                sp_mrts[i] = inactive_mrt_w0;
            }
        }
    }

    pm4_block_t blk;
    st = a830_pm4_begin_block(stream, 56u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    if (draw->color_blend_mask == 0u) {
        emit_reg_fast(&p, A830_REG_A6XX_RB_BLEND_CNTL,
                      a830_gen8_rb_blend_cntl(0u, 0u, dual_src, a2c, a2o, eff_sample_mask));
        emit_reg_fast(&p, A830_REG_A6XX_SP_BLEND_CNTL,
                      a830_gen8_sp_blend_cntl(0u, 0u, dual_src, a2c, a2o));
        uint32_t mrt_ctrl[2] = { inactive_mrt_w0, 0u };
        for (uint32_t i = 0; i < A830_MAX_COLOR_RTS; i++) {
            emit_pkt4_fast(&p, A830_REG_A6XX_RB_MRT_CONTROL(i), mrt_ctrl, 2u);
            emit_reg_fast(&p, A830_REG_SP_MRT_BLEND_CNTL(i), inactive_mrt_w0);
        }
    } else {
        uint32_t bconst[4] = {
            f32_bits(draw->blend_color[0]),
            f32_bits(draw->blend_color[1]),
            f32_bits(draw->blend_color[2]),
            f32_bits(draw->blend_color[3])
        };
        emit_pkt4_fast(&p, A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32, bconst, 4u);
        emit_reg_fast(&p, A830_REG_A6XX_RB_BLEND_CNTL,
                      a830_gen8_rb_blend_cntl(blend_enable_mask, 1u, dual_src, a2c, a2o, eff_sample_mask));
        emit_reg_fast(&p, A830_REG_A6XX_SP_BLEND_CNTL,
                      a830_gen8_sp_blend_cntl(blend_enable_mask, 1u, dual_src, a2c, a2o));
        for (uint32_t i = 0; i < A830_MAX_COLOR_RTS; i++) {
            emit_pkt4_fast(&p, A830_REG_A6XX_RB_MRT_CONTROL(i), mrt_ctrls[i], 2u);
            emit_reg_fast(&p, A830_REG_SP_MRT_BLEND_CNTL(i), sp_mrts[i]);
        }
    }
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

static a830_status_t emit_draw_depth_stencil_state(a830_pm4_stream_t *stream,
                                                   const a830_draw_fast_t *draw,
                                                   bool extra_late_z,
                                                   uint32_t dirty) {
    const bool emit_ds = (dirty & A830_DRAW_DIRTY_DEPTH_STENCIL) != 0u;
    const bool emit_sref = (dirty & A830_DRAW_DIRTY_STENCIL_REF) != 0u;
    if (!emit_ds && !emit_sref) return A830_OK;
    const a830_depth_stencil_compact_t *ds = &draw->depth_stencil;
    a830_status_t st;
    if (!emit_ds) {
        if (ds->stencil_test_enable != 0u) {
            pm4_block_t blk;
            st = a830_pm4_begin_block(stream, 4u, &blk);
            if (st != A830_OK) return st;
            uint32_t *p = blk.p;
            emit_reg_fast(&p, A830_REG_A6XX_RB_STENCIL_REF_CNTL,
                          a830_gen8_rb_stencil_ref(draw->stencil_ref_front, draw->stencil_ref_back));
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
        }
        return A830_OK;
    }
    bool late_z = (draw->fs && draw->fs->writes_pos) || extra_late_z;
    bool ds_active = (ds->depth_test_enable != 0u) ||
                     (ds->depth_write_enable != 0u) ||
                     (ds->stencil_test_enable != 0u);

    if (!ds_active) {
        pm4_block_t blk;
        st = a830_pm4_begin_block(stream, 16u, &blk);
        if (st != A830_OK) return st;
        uint32_t *p = blk.p;
        emit_reg_fast(&p, A830_REG_A6XX_RB_DEPTH_CNTL, (1u << 5) | (1u << 8));
        emit_reg_fast(&p, A830_REG_GRAS_SU_DEPTH_CNTL, 0u);
        emit_reg_fast(&p, A830_REG_GRAS_SU_DEPTH_PLANE_CNTL, late_z ? A830_LATE_Z : A830_EARLY_Z);
        emit_reg_fast(&p, A830_REG_A6XX_RB_DEPTH_PLANE_CNTL, late_z ? A830_LATE_Z : A830_EARLY_Z);
        emit_reg_fast(&p, A830_REG_A6XX_RB_STENCIL_CNTL, 0u);
        emit_reg_fast(&p, A830_REG_GRAS_SU_STENCIL_CNTL, 0u);
        blk.p = p;
        a830_pm4_end_block(stream, &blk);
        return A830_OK;
    }

    bool ok = false;
    enum a830_adreno_compare_func zfunc = (ds->depth_test_enable != 0u)
                                             ? map_compare_func(ds->depth_compare_func, &ok)
                                             : A830_FUNC_ALWAYS;
    if (ds->depth_test_enable != 0u && !ok) return A830_ERR_INVALID_ARG;

    enum a830_adreno_compare_func f_func = A830_FUNC_ALWAYS;
    enum a830_a3xx_stencil_op f_fail = A830_STENCIL6_KEEP;
    enum a830_a3xx_stencil_op f_zpass = A830_STENCIL6_KEEP;
    enum a830_a3xx_stencil_op f_zfail = A830_STENCIL6_KEEP;
    enum a830_adreno_compare_func b_func = A830_FUNC_ALWAYS;
    enum a830_a3xx_stencil_op b_fail = A830_STENCIL6_KEEP;
    enum a830_a3xx_stencil_op b_zpass = A830_STENCIL6_KEEP;
    enum a830_a3xx_stencil_op b_zfail = A830_STENCIL6_KEEP;

    if (ds->stencil_test_enable != 0u) {
        f_func = map_compare_func(ds->front.compare_func, &ok);
        if (!ok) return A830_ERR_INVALID_ARG;
        f_fail = map_stencil_op(ds->front.stencil_fail_op, &ok);
        if (!ok) return A830_ERR_INVALID_ARG;
        f_zpass = map_stencil_op(ds->front.depth_stencil_pass_op, &ok);
        if (!ok) return A830_ERR_INVALID_ARG;
        f_zfail = map_stencil_op(ds->front.depth_fail_op, &ok);
        if (!ok) return A830_ERR_INVALID_ARG;

        b_func = map_compare_func(ds->back.compare_func, &ok);
        if (!ok) return A830_ERR_INVALID_ARG;
        b_fail = map_stencil_op(ds->back.stencil_fail_op, &ok);
        if (!ok) return A830_ERR_INVALID_ARG;
        b_zpass = map_stencil_op(ds->back.depth_stencil_pass_op, &ok);
        if (!ok) return A830_ERR_INVALID_ARG;
        b_zfail = map_stencil_op(ds->back.depth_fail_op, &ok);
        if (!ok) return A830_ERR_INVALID_ARG;
    }

    uint32_t z_test = ((ds->depth_test_enable != 0u) || (ds->depth_write_enable != 0u)) ? 1u : 0u;
    uint32_t z_write = (ds->depth_write_enable != 0u) ? 1u : 0u;
    uint32_t z_read = (ds->depth_test_enable != 0u &&
                       zfunc != A830_FUNC_NEVER &&
                       zfunc != A830_FUNC_ALWAYS) ? 1u : 0u;

    /* Preserve A8XX O_DEPTH_01_CLAMP_EN (bit 8) and Z_CLAMP_ENABLE (bit 5) */
    uint32_t rb_depth = a830_gen8_rb_depth_cntl(z_test, z_write, zfunc, 1u, z_read, 0u, 1u);
    uint32_t s_en = (ds->stencil_test_enable != 0u) ? 1u : 0u;
    uint32_t rb_stencil = s_en
                              ? a830_gen8_rb_stencil_cntl(1u, 1u, 1u,
                                                          f_func, f_fail, f_zpass, f_zfail,
                                                          b_func, b_fail, b_zpass, b_zfail)
                              : 0u;

    pm4_block_t blk;
    st = a830_pm4_begin_block(stream, 24u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    emit_reg_fast(&p, A830_REG_A6XX_RB_DEPTH_CNTL, rb_depth);
    emit_reg_fast(&p, A830_REG_GRAS_SU_DEPTH_CNTL, a830_gen8_gras_su_depth_cntl(z_test));
    emit_reg_fast(&p, A830_REG_GRAS_SU_DEPTH_PLANE_CNTL, late_z ? A830_LATE_Z : A830_EARLY_Z);
    emit_reg_fast(&p, A830_REG_A6XX_RB_DEPTH_PLANE_CNTL, late_z ? A830_LATE_Z : A830_EARLY_Z);
    emit_reg_fast(&p, A830_REG_A6XX_RB_STENCIL_CNTL, rb_stencil);
    emit_reg_fast(&p, A830_REG_GRAS_SU_STENCIL_CNTL, a830_gen8_gras_su_stencil_cntl(s_en));
    if (s_en) {
        uint32_t s_regs[3] = {
            a830_gen8_rb_stencil_ref(draw->stencil_ref_front, draw->stencil_ref_back),
            a830_gen8_rb_stencil_mask(ds->front.read_mask, ds->back.read_mask),
            a830_gen8_rb_stencil_mask(ds->front.write_mask, ds->back.write_mask)
        };
        emit_pkt4_fast(&p, A830_REG_A6XX_RB_STENCIL_REF_CNTL, s_regs, 3u);
    }
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

static a830_status_t emit_cabi_const_spans(a830_pm4_stream_t *stream,
                                           enum a830_a6xx_state_block sb,
                                           uint32_t pkt_op,
                                           const a830_pm4_cabi_const_span_t *spans,
                                           uint32_t span_count,
                                           uint32_t limit_vec4)
{
    if (!spans || span_count == 0u) return A830_OK;
    for (uint32_t i = 0u; i < span_count; i++) {
        const a830_pm4_cabi_const_span_t *sp = &spans[i];
        if (sp->count_vec4 == 0u) continue;
        if (sp->dst_vec4 >= 512u || sp->count_vec4 > 512u || sp->dst_vec4 + sp->count_vec4 > 512u) {
            return A830_ERR_INVALID_ARG;
        }
        if (sp->dst_vec4 >= limit_vec4) continue;
        uint32_t eff_cnt = sp->count_vec4;
        if (sp->dst_vec4 + eff_cnt > limit_vec4) eff_cnt = limit_vec4 - sp->dst_vec4;
        if (eff_cnt == 0u) continue;
        if (sp->indirect_va != 0ULL) {
            if ((sp->indirect_va & 0x3FULL) != 0ULL || (sp->dst_vec4 & 3u) != 0u || (eff_cnt & 3u) != 0u) {
                return A830_ERR_INVALID_ARG;
            }
            pm4_block_t blk;
            a830_status_t st = a830_pm4_begin_block(stream, 4u, &blk);
            if (st != A830_OK) return st;
            uint32_t pkt[3] = {
                a830_gen8_load_state6_0(sp->dst_vec4, A830_ST6_CONSTANTS, A830_SS6_INDIRECT, sb, eff_cnt),
                (uint32_t)(sp->indirect_va & 0xFFFFFFFFULL),
                (uint32_t)(sp->indirect_va >> 32)
            };
            emit_pkt7_fast(&blk.p, pkt_op, pkt, 3u);
            a830_pm4_end_block(stream, &blk);
        } else if (sp->dwords != NULL) {
            uint32_t rem = eff_cnt;
            uint32_t off = 0u;
            while (rem > 0u) {
                uint32_t chunk = (rem > 128u) ? 128u : rem;
                uint32_t payload_dw = 3u + chunk * 4u;
#ifdef A830_PM4_HOST_TEST
                if (pkt_op > 127u || payload_dw > 0x3FFFu) {
                    fprintf(stderr, "PM4 emit_cabi_const_spans invalid op=%u cnt=%u\n", pkt_op, payload_dw);
                    abort();
                }
#endif
                a830_status_t st = stream_reserve(stream, 1u + payload_dw);
                if (st != A830_OK) return st;
                uint32_t *p = stream->words + stream->word_count;
                p[0] = pm4_type7_hdr_fast(pkt_op, payload_dw);
                p[1] = a830_gen8_load_state6_0(sp->dst_vec4 + off, A830_ST6_CONSTANTS, A830_SS6_DIRECT, sb, chunk);
                p[2] = 0u;
                p[3] = 0u;
                memcpy(p + 4, sp->dwords + off * 4u, (size_t)chunk * 16u);
                stream->word_count += 1u + payload_dw;
                off += chunk;
                rem -= chunk;
            }
        }
    }
    return A830_OK;
}

static a830_status_t emit_cabi_ubos(a830_pm4_stream_t *stream,
                                    enum a830_a6xx_state_block sb,
                                    uint32_t pkt_op,
                                    uint16_t ubo_mask,
                                    const uint32_t ubo_desc[16][2])
{
    if (ubo_mask == 0u) return A830_OK;
    for (uint32_t slot = 0u; slot < 16u; slot++) {
        if ((ubo_mask & (uint16_t)(1u << slot)) == 0u) continue;
        uint32_t pkt[5] = {
            a830_gen8_load_state6_0(slot, A830_ST6_UBO, A830_SS6_DIRECT, sb, 1u),
            0u, 0u,
            ubo_desc[slot][0],
            ubo_desc[slot][1]
        };
        a830_status_t st = a830_pm4_emit_pkt7(stream, pkt_op, pkt, 5u);
        if (st != A830_OK) return st;
    }
    return A830_OK;
}


static a830_status_t emit_pso_sp_regs_a830(a830_pm4_stream_t *stream,
                                           const a830_ir3_shader_t *vs,
                                           const a830_ir3_shader_t *fs,
                                           uint64_t vs_iova,
                                           uint64_t fs_iova,
                                           const a830_pso_draw_template_t *pso) {
    a830_status_t st;
    uint32_t vs_pvt_param = 0u, vs_pvt_sz = 0u, vs_pvt_stack = 0u;
    uint64_t vs_pvt_base = 0ULL;
    if (pso && pso->has_cabi_pvtmem) {
        encode_cabi_pvtmem_a830(pso->vs_pvtmem_va, pso->vs_pvtmem_size_per_item,
                                pso->vs_pvtmem_total_size, pso->vs_pvtmem_per_wave,
                                &vs_pvt_param, &vs_pvt_base, &vs_pvt_sz, &vs_pvt_stack);
    } else {
        st = a830_pvtmem_encode(vs->pvtmem_size, vs->pvtmem_per_wave, A830_STAGE_VERTEX,
                                0ULL, &vs_pvt_param, &vs_pvt_base, &vs_pvt_sz, &vs_pvt_stack);
        if (st != A830_OK) return st;
    }

    uint32_t fs_pvt_param = 0u, fs_pvt_sz = 0u, fs_pvt_stack = 0u;
    uint64_t fs_pvt_base = 0ULL;
    if (fs) {
        if (pso && pso->has_cabi_pvtmem) {
            encode_cabi_pvtmem_a830(pso->fs_pvtmem_va, pso->fs_pvtmem_size_per_item,
                                    pso->fs_pvtmem_total_size, pso->fs_pvtmem_per_wave,
                                    &fs_pvt_param, &fs_pvt_base, &fs_pvt_sz, &fs_pvt_stack);
        } else {
            st = a830_pvtmem_encode(fs->pvtmem_size, fs->pvtmem_per_wave, A830_STAGE_FRAGMENT,
                                    0ULL, &fs_pvt_param, &fs_pvt_base, &fs_pvt_sz, &fs_pvt_stack);
            if (st != A830_OK) return st;
        }
    }

    pm4_block_t blk;
    st = a830_pm4_begin_block(stream, 56u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;

    uint32_t vs_half_fp = (vs->max_half_reg >= 0) ? (uint32_t)(vs->max_half_reg + 1) : 0u;
    uint32_t vs_full_fp = (vs->max_full_reg >= 0) ? (uint32_t)(vs->max_full_reg + 1) : 0u;
    uint32_t vs_instrlen = vs->instrlen ? vs->instrlen : ((vs->code_dwords + 31u) / 32u);
    if (vs_instrlen == 0u) vs_instrlen = 1u;
    uint32_t vs_merged = pso ? 1u : (vs->merged_regs ? 1u : 0u);
    emit_reg_fast(&p, A830_REG_A6XX_SP_VS_CNTL_0,
                  a830_gen8_sp_vs_cntl_0(vs_half_fp, vs_full_fp,
                                         shader_branchstack_hw(vs), vs_merged,
                                         vs->early_preamble ? 1u : 0u));
    emit_reg_fast(&p, A830_REG_A6XX_SP_VS_INSTR_SIZE, vs_instrlen);
    emit_reg_fast(&p, A830_REG_A6XX_SP_VS_PROGRAM_COUNTER_OFFSET, 0u);
    emit_reg64_fast(&p, A830_REG_A6XX_SP_VS_BASE, vs_iova);
    emit_pvtmem_regs_fast(&p,
                          A830_REG_A6XX_SP_VS_PVT_MEM_PARAM,
                          A830_REG_A6XX_SP_VS_PVT_MEM_BASE,
                          A830_REG_A6XX_SP_VS_PVT_MEM_SIZE,
                          A830_REG_A6XX_SP_VS_PVT_MEM_STACK_OFFSET,
                          vs_pvt_param, vs_pvt_base, vs_pvt_sz, vs_pvt_stack);
    emit_reg_fast(&p, A830_REG_A7XX_SP_VS_VGS_CNTL, 0u);

    if (fs) {
        uint32_t fs_half_fp = (fs->max_half_reg >= 0) ? (uint32_t)(fs->max_half_reg + 1) : 0u;
        uint32_t fs_full_fp = (fs->max_full_reg >= 0) ? (uint32_t)(fs->max_full_reg + 1) : 0u;
        uint32_t fs_instrlen = fs->instrlen ? fs->instrlen : ((fs->code_dwords + 31u) / 32u);
        if (fs_instrlen == 0u) fs_instrlen = 1u;

        uint32_t non_pos_var = 0u;
        for (uint32_t i = 0; i < fs->input_count && i < A830_MAX_IO; i++) {
            if (!fs->inputs[i].sysval && fs->inputs[i].slot != A830_IR3_VARYING_SLOT_POS) {
                non_pos_var++;
            }
        }
        bool has_varyings = (pso && pso->has_cabi_linkage)
                                ? (pso->has_varyings != 0u)
                                : ((non_pos_var > 0u) || (fs->total_in > 0u));
        uint32_t fs_full_quad = (pso && pso->has_cabi_linkage)
                                    ? (pso->need_full_quad ? 1u : 0u)
                                    : (fs->need_full_quad ? 1u : 0u);
        uint32_t fs_pixlod    = (pso && pso->has_cabi_linkage)
                                    ? (pso->need_pixlod ? 1u : 0u)
                                    : (fs->need_pixlod ? 1u : 0u);
        uint32_t fs_merged    = pso ? 1u : (fs->merged_regs ? 1u : 0u);

        emit_reg_fast(&p, A830_REG_A6XX_SP_PS_CNTL_0,
                      a830_gen8_sp_ps_cntl_0(fs_half_fp, fs_full_fp,
                                             shader_branchstack_hw(fs), fs->double_threadsize,
                                             has_varyings ? 1u : 0u,
                                             fs_full_quad, fs_pixlod,
                                             fs->early_preamble ? 1u : 0u, fs_merged));
        emit_reg_fast(&p, A830_REG_RB_PS_CNTL,
                      (fs_pixlod ? 1u : 0u) | (fs_full_quad ? (1u << 1) : 0u));
        emit_reg_fast(&p, A830_REG_A6XX_SP_PS_INSTR_SIZE, fs_instrlen);
        emit_reg_fast(&p, A830_REG_A6XX_SP_PS_PROGRAM_COUNTER_OFFSET, 0u);
        emit_reg64_fast(&p, A830_REG_A6XX_SP_PS_BASE, fs_iova);
        emit_pvtmem_regs_fast(&p,
                              A830_REG_A6XX_SP_PS_PVT_MEM_PARAM,
                              A830_REG_A6XX_SP_PS_PVT_MEM_BASE,
                              A830_REG_A6XX_SP_PS_PVT_MEM_SIZE,
                              A830_REG_A6XX_SP_PS_PVT_MEM_STACK_OFFSET,
                              fs_pvt_param, fs_pvt_base, fs_pvt_sz, fs_pvt_stack);
        emit_reg_fast(&p, A830_REG_A7XX_SP_SP_VGS_CNTL_PS, 0u);
        emit_reg_fast(&p, A830_REG_A7XX_SP_RENDER_CNTL, 0u);
    } else {
        emit_reg_fast(&p, A830_REG_A6XX_SP_PS_CNTL_0, 0u);
        emit_reg_fast(&p, A830_REG_RB_PS_CNTL, 0u);
        emit_reg_fast(&p, A830_REG_A7XX_SP_RENDER_CNTL, 1u /* fs_disable */);
    }
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

/* Emit SP_PS_INITIAL_TEX_LOAD_{CNTL,CMD} + INDEX_CMD (Mesa tu_shader.cc:2628-2655).
 * Upstream compiler/PSO validation guarantees count <= A830_MAX_SAMPLER_PREFETCH (max 11 dw). */
static inline void emit_fs_initial_tex_prefetch_fast(uint32_t **pp,
                                                     const a830_ir3_shader_t *fs,
                                                     const a830_pso_draw_template_t *cabi,
                                                     uint32_t ij0,
                                                     bool any_ij_valid) {
    const a830_fs_prefetch_cmd_t *pf = NULL;
    uint32_t count = 0u;
    uint32_t eoq = 0u;
    if (cabi && cabi->fs_prefetch_count > 0u) {
        pf = cabi->fs_prefetch;
        count = cabi->fs_prefetch_count;
        eoq = cabi->prefetch_eoq ? 1u : 0u;
    } else if (fs && fs->fs_prefetch_count > 0u) {
        pf = fs->fs_prefetch;
        count = fs->fs_prefetch_count;
        eoq = fs->fs_prefetch_end_of_quad ? 1u : 0u;
    }
#ifdef A830_PM4_HOST_TEST
    if (count > A830_MAX_SAMPLER_PREFETCH) {
        fprintf(stderr, "PM4 emit_fs_initial_tex_prefetch_fast invalid count=%u\n", count);
        abort();
    }
#endif
    const uint32_t ij_write_dis = (count > 0u) ? ((ij0 == 0xFCu) ? 1u : 0u)
                                               : (any_ij_valid ? 0u : 1u);
    uint32_t load_vals[1u + A830_MAX_SAMPLER_PREFETCH];
    load_vals[0] = a830_gen8_sp_ps_initial_tex_load_cntl(count, ij_write_dis, eoq);
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t cmd = (pf[i].tex_opc == 0u) ? A830_TEX_PREFETCH_SAM : pf[i].tex_opc;
        load_vals[1u + i] = a830_gen8_sp_ps_initial_tex_load_cmd(
            pf[i].src, pf[i].samp_id, pf[i].tex_id, pf[i].dst,
            pf[i].wrmask, pf[i].half_precision, pf[i].bindless, cmd);
    }
    emit_pkt4_fast(pp, A830_REG_A6XX_SP_PS_INITIAL_TEX_LOAD_CNTL, load_vals, 1u + count);
    if (count > 0u) {
        uint32_t idx_vals[A830_MAX_SAMPLER_PREFETCH];
        for (uint32_t i = 0u; i < count; ++i) {
            idx_vals[i] = a830_gen8_sp_ps_initial_tex_index_cmd(
                pf[i].samp_bindless_id, pf[i].tex_bindless_id);
        }
        emit_pkt4_fast(pp, A830_REG_A7XX_SP_PS_INITIAL_TEX_INDEX_CMD(0), idx_vals, count);
    }
}

static a830_status_t emit_pso_linkage_mrt_a830(a830_pm4_stream_t *stream,
                                               const a830_ir3_shader_t *fs,
                                               const a830_pso_draw_template_t *cabi) {
    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 156u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;

    emit_reg_fast(&p, A830_REG_VPC_SO_MAPPING_WPTR, 0u);
    emit_reg_fast(&p, A830_REG_VPC_SO_CNTL, 0u);
    emit_reg_fast(&p, A830_REG_PC_DGEN_SO_CNTL, 0u);
    emit_pkt4_fast(&p, A830_REG_VPC_VARYING_INTERP_MODE(0), cabi->vpc_interp_mode, 8u);
    emit_pkt4_fast(&p, A830_REG_VPC_VARYING_REPLACE_MODE(0), cabi->vpc_ps_repl_mode, 8u);

    uint32_t sp_out_cnt = cabi->sp_out_reg_count;
    if (sp_out_cnt == 0u) sp_out_cnt = 1u;
    if (sp_out_cnt > 16u) sp_out_cnt = 16u;
    uint32_t sp_dst_cnt = cabi->sp_vpc_dst_count;
    if (sp_dst_cnt == 0u) sp_dst_cnt = 1u;
    if (sp_dst_cnt > 8u) sp_dst_cnt = 8u;
    emit_pkt4_fast(&p, A830_REG_A6XX_SP_VS_OUTPUT_REG(0), cabi->vs_out_reg, sp_out_cnt);
    emit_pkt4_fast(&p, A830_REG_A6XX_SP_VS_VPC_DEST_REG(0), cabi->vs_vpc_dst, sp_dst_cnt);

    uint32_t eff_stride = cabi->vpc_stride ? cabi->vpc_stride : 4u;
    uint32_t eff_vs_out = cabi->vs_out_count ? cabi->vs_out_count : 1u;
    uint32_t en_var     = (fs && cabi->has_varyings) ? 1u : 0u;

    emit_reg_fast(&p, A830_REG_VPC_VS_CNTL,
                  (eff_stride & 0xFFu) |
                  ((cabi->pos_loc & 0xFFu) << 8) |
                  ((cabi->psize_loc & 0xFFu) << 16));
    emit_reg_fast(&p, A830_REG_VPC_VS_CLIP_CULL_CNTL,
                  (cabi->clip_mask & 0xFFu) |
                  ((cabi->clip_dist_03_loc & 0xFFu) << 8) |
                  ((cabi->clip_dist_47_loc & 0xFFu) << 16));
    emit_reg_fast(&p, A830_REG_VPC_VS_SIV_CNTL,
                  (cabi->layer_loc & 0xFFu) |
                  ((cabi->viewport_loc & 0xFFu) << 8) |
                  (0xFFu << 16));
    emit_reg_fast(&p, A830_REG_GRAS_SU_VS_SIV_CNTL,
                  ((cabi->layer_loc != 255u) ? 1u : 0u) |
                  ((cabi->viewport_loc != 255u) ? (1u << 1) : 0u));
    emit_reg_fast(&p, A830_REG_A6XX_SP_VS_OUTPUT_CNTL, eff_vs_out & 0x3Fu);
    emit_reg_fast(&p, A830_REG_VPC_PS_CNTL,
                  (cabi->num_nonpos_var & 0xFFu) |
                  ((cabi->primid_loc & 0xFFu) << 8) |
                  (en_var << 16) |
                  ((cabi->viewid_loc & 0xFFu) << 24));
    emit_reg_fast(&p, A830_REG_PC_VS_CNTL,
                  (eff_stride & 0xFFu) |
                  (cabi->has_psize ? (1u << 8) : 0u) |
                  ((cabi->layer_loc != 255u) ? (1u << 9) : 0u) |
                  ((cabi->viewport_loc != 255u) ? (1u << 10) : 0u) |
                  ((cabi->clip_mask & 0xFFu) << 16));
    emit_reg_fast(&p, A830_REG_PC_PS_CNTL, (cabi->primid_loc != 255u) ? 1u : 0u);

    uint32_t vm[4] = { 0u, 0u, 0u, 0u };
    if (cabi->has_varmask) {
        vm[0] = cabi->varmask[0];
        vm[1] = cabi->varmask[1];
        vm[2] = cabi->varmask[2];
        vm[3] = cabi->varmask[3];
    } else {
        uint32_t nvar = (cabi->num_nonpos_var < 128u) ? cabi->num_nonpos_var : 128u;
        for (uint32_t k = 0u; k < nvar; k++) {
            vm[k >> 5u] |= (1u << (k & 31u));
        }
    }
    uint32_t lm_disable[4] = { ~vm[0], ~vm[1], ~vm[2], ~vm[3] };
    emit_pkt4_fast(&p, A830_REG_VPC_VARYING_LM_TRANSFER_CNTL(0), lm_disable, 4u);

    uint32_t ij0 = cabi->ij_regid[0] & 0xFFu;
    uint32_t ij1 = cabi->ij_regid[1] & 0xFFu;
    uint32_t ij2 = cabi->ij_regid[2] & 0xFFu;
    uint32_t ij3 = cabi->ij_regid[3] & 0xFFu;
    uint32_t ij4 = cabi->ij_regid[4] & 0xFFu;
    uint32_t ij5 = cabi->ij_regid[5] & 0xFFu;
    uint32_t ij6 = cabi->ij_regid[6] & 0xFFu;
    uint32_t face_r    = cabi->face_regid & 0xFFu;
    uint32_t samp_r    = cabi->samp_id_regid & 0xFFu;
    uint32_t smask_r   = cabi->smask_in_regid & 0xFFu;
    uint32_t cxy_r     = cabi->coord_xy_regid & 0xFFu;
    uint32_t czw_r     = cabi->coord_zw_regid & 0xFFu;

    bool any_ij_valid = (ij0 != 0xFCu) || (ij1 != 0xFCu) || (ij2 != 0xFCu) ||
                        (ij3 != 0xFCu) || (ij4 != 0xFCu) || (ij5 != 0xFCu) ||
                        (ij6 != 0xFCu);
    emit_fs_initial_tex_prefetch_fast(&p, fs, cabi, ij0, any_ij_valid);
    emit_reg_fast(&p, A830_REG_A7XX_SP_LB_PARAM_LIMIT, 0x7u);
    emit_reg_fast(&p, A830_REG_RB_LB_PARAM_LIMIT, 0x7u);

    uint32_t prog_id[4] = {
        a830_gen8_sp_reg_prog_id_0(face_r, samp_r, smask_r, ij3),
        a830_gen8_sp_reg_prog_id_1(ij0, ij4, ij2, ij5),
        a830_gen8_sp_reg_prog_id_2(ij1, ij6, cxy_r, czw_r),
        a830_gen8_sp_reg_prog_id_3(0xFCu, 0xFCu)
    };
    emit_pkt4_fast(&p, A830_REG_A7XX_SP_REG_PROG_ID_0, prog_id, 4u);
    emit_reg_fast(&p, A830_REG_A7XX_SP_PS_CNTL_1,
                  a830_gen8_sp_ps_cntl_1(cabi->ps_sysval_regs, 1u, 1u));
    emit_reg_fast(&p, A830_REG_SP_PS_WAVE_CNTL, a830_gen8_sp_ps_wave_cntl(en_var));

    uint32_t sample_sh   = (cabi->sample_shading || samp_r != 0xFCu || ij1 != 0xFCu || ij6 != 0xFCu) ? 1u : 0u;
    uint32_t fcoord_mode = sample_sh ? 3u : 0u;
    uint32_t faceness    = (cabi->frag_face || face_r != 0xFCu) ? 1u : 0u;
    uint32_t sampleid_en = (samp_r != 0xFCu) ? 1u : 0u;
    uint32_t smask_en    = (smask_r != 0xFCu) ? 1u : 0u;
    uint32_t crhw_en     = (ij3 != 0xFCu) ? 1u : 0u;
    uint32_t ij_pp       = (ij0 != 0xFCu) ? 1u : 0u;
    uint32_t ij_pc       = (ij2 != 0xFCu) ? 1u : 0u;
    uint32_t ij_ps       = (ij1 != 0xFCu) ? 1u : 0u;
    uint32_t ij_lp       = ((ij4 != 0xFCu) || (crhw_en && !sample_sh)) ? 1u : 0u;
    uint32_t ij_lc       = (ij5 != 0xFCu) ? 1u : 0u;
    uint32_t ij_ls       = ((ij6 != 0xFCu) || (crhw_en && sample_sh)) ? 1u : 0u;
    uint32_t fcmask      = cabi->fragcoord_compmask & 0xFu;

    emit_reg_fast(&p, A830_REG_GRAS_CL_INTERP_CNTL,
                  a830_gen8_gras_cl_interp_cntl(
                      ij_pp, ij_pc, ij_ps, ij_lp, ij_lc, ij_ls,
                      fcmask, faceness, crhw_en));
    emit_reg_fast(&p, A830_REG_A6XX_RB_INTERP_CNTL,
                  a830_gen8_rb_interp_cntl(
                      ij_pp, ij_pc, ij_ps, ij_lp, ij_lc, ij_ls,
                      fcmask, en_var));
    emit_reg_fast(&p, A830_REG_A6XX_RB_PS_INPUT_CNTL,
                  a830_gen8_rb_ps_input_cntl(
                      smask_en, cabi->post_depth_cov ? 1u : 0u,
                      faceness, sampleid_en, fcoord_mode, crhw_en, 0u));
    emit_reg_fast(&p, A830_REG_A6XX_RB_PS_SAMPLEFREQ_CNTL, sample_sh);
    emit_reg_fast(&p, A830_REG_GRAS_LRZ_PS_INPUT_CNTL,
                  a830_gen8_gras_lrz_ps_input_cntl(sampleid_en, fcoord_mode));
    emit_reg_fast(&p, A830_REG_A6XX_GRAS_LRZ_PS_SAMPLEFREQ_CNTL, sample_sh);

    if (cabi->has_cabi_mrt) {
        uint32_t d_reg = cabi->fs_depth_regid & 0xFFu;
        uint32_t m_reg = cabi->fs_smask_regid & 0xFFu;
        uint32_t s_reg = cabi->fs_stencilref_regid & 0xFFu;
        emit_reg_fast(&p, A830_REG_A6XX_SP_PS_OUTPUT_CNTL,
                      (cabi->fs_dual_src_blend ? 1u : 0u) |
                      (d_reg << 8) | (m_reg << 16) | (s_reg << 24));
        emit_pkt4_fast(&p, A830_REG_A6XX_SP_PS_OUTPUT_REG(0), cabi->frag_out_reg, 8u);
        emit_reg_fast(&p, A830_REG_A6XX_SP_PS_OUTPUT_MASK, cabi->out_mask);
        emit_reg_fast(&p, A830_REG_A7XX_SP_PS_OUTPUT_CONST_CNTL,
                      (cabi->out_const_mask != 0u) ? 1u : 0u);
        emit_reg_fast(&p, A830_REG_A7XX_SP_PS_OUTPUT_CONST_MASK, cabi->out_const_mask);
        emit_reg_fast(&p, A830_REG_A6XX_RB_PS_OUTPUT_CNTL,
                      (cabi->fs_dual_src_blend ? 1u : 0u) |
                      ((d_reg != 0xFCu) ? (1u << 1) : 0u) |
                      ((m_reg != 0xFCu) ? (1u << 2) : 0u) |
                      ((s_reg != 0xFCu) ? (1u << 3) : 0u));
        emit_reg_fast(&p, A830_REG_A6XX_RB_PS_OUTPUT_MASK, cabi->out_mask);
        emit_reg_fast(&p, A830_REG_A6XX_SP_PS_MRT_CNTL, cabi->mrt_count & 0xFu);
        emit_reg_fast(&p, A830_REG_A6XX_RB_PS_MRT_CNTL, cabi->mrt_count & 0xFu);
    }
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

a830_status_t a830_pm4_emit_fb_fetch_barrier(a830_pm4_stream_t *stream,
                                             bool use_gmem) {
    if (!stream) return A830_ERR_INVALID_ARG;
    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 8u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    if (use_gmem) {
        emit_event7_fast(&p, A830_EV_DEBUG_LABEL);
        emit_event7_fast(&p, A830_EV_SUBPASS_SLICE_FENCE);
        emit_event7_fast(&p, A830_EV_DEBUG_LABEL);
    } else {
        emit_event7_fast(&p, A830_EV_CCU_FLUSH_COLOR);
        emit_event7_fast(&p, A830_EV_CACHE_CLEAN);
        emit_event7_fast(&p, A830_EV_CACHE_INVALIDATE7);
        emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    }
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

a830_status_t a830_pm4_emit_pso_immutable_direct(a830_pm4_stream_t *stream,
                                                 const a830_ir3_shader_t *vs,
                                                 const a830_ir3_shader_t *fs,
                                                 uint64_t vs_iova,
                                                 uint64_t fs_iova,
                                                 const a830_pso_draw_template_t *pso) {
    if (!stream || !vs || !pso) return A830_ERR_INVALID_ARG;
    a830_status_t st = emit_pso_sp_regs_a830(stream, vs, fs, vs_iova, fs_iova, pso);
    if (st != A830_OK) return st;
    if (pso->has_cabi_linkage) {
        st = emit_pso_linkage_mrt_a830(stream, fs, pso);
        if (st != A830_OK) return st;
    }
    return A830_OK;
}

a830_status_t a830_pm4_emit_pso_immutable_a830(a830_pm4_stream_t *stream,
                                               const a830_ir3_shader_t *vs,
                                               const a830_ir3_shader_t *fs,
                                               uint64_t vs_iova,
                                               uint64_t fs_iova,
                                               const a830_pm4_cabi_draw_state_t *cabi) {
    if (!stream || !vs || !cabi) return A830_ERR_INVALID_ARG;
    a830_pso_draw_template_t pso;
    pack_pso_template_from_cabi(cabi, &pso);
    return a830_pm4_emit_pso_immutable_direct(stream, vs, fs, vs_iova, fs_iova, &pso);
}

static a830_status_t emit_draw_core(a830_pm4_stream_t *stream,
                                    const a830_draw_fast_t *draw,
                                    const a830_pso_draw_template_t *pso,
                                    const a830_draw_dyn_state_t *dyn,
                                    const a830_draw_desc_t *legacy_draw) {
    if (dyn->out_sc_cntl_patch_off) {
        *dyn->out_sc_cntl_patch_off = UINT32_MAX;
    }
    if (!draw || !draw->vs ||
        draw->vs_iova == 0u || (draw->vs_iova & (A830_SHADER_IOVA_ALIGN - 1u)) != 0u) {
        return A830_ERR_INVALID_ARG;
    }
    if (draw->is_indirect) {
        if (draw->indirect_iova == 0u ||
            draw->indirect_iova > UINT64_MAX - draw->indirect_offset ||
            ((draw->indirect_iova + draw->indirect_offset) & 3ULL) != 0ULL) {
            return A830_ERR_INVALID_ARG;
        }
    } else {
        if (draw->vertex_count == 0u || draw->instance_count == 0u) {
            return A830_ERR_INVALID_ARG;
        }
    }
    if (draw->fs && (draw->fs_iova == 0u ||
                     (draw->fs_iova & (A830_SHADER_IOVA_ALIGN - 1u)) != 0u)) {
        return A830_ERR_INVALID_ARG;
    }
    if (legacy_draw && !draw->fs &&
        (legacy_draw->fs_texture_mask != 0u || legacy_draw->fs_sampler_mask != 0u)) {
        return A830_ERR_INVALID_ARG;
    }
    if (!chip_id_supported(draw->vs->chip_id)) {
        return A830_ERR_UNSUPPORTED;
    }
    if (draw->fs && !chip_id_supported(draw->fs->chip_id)) {
        return A830_ERR_UNSUPPORTED;
    }
    bool vs_pvt_missing =
        ((pso && pso->has_cabi_pvtmem && pso->vs_pvtmem_size_per_item > 0u && pso->vs_pvtmem_va == 0ULL) ||
         (draw->vs && draw->vs->pvtmem_size > 0u &&
          (!pso || !pso->has_cabi_pvtmem || pso->vs_pvtmem_va == 0ULL)));
    bool fs_pvt_missing =
        ((pso && pso->has_cabi_pvtmem && pso->fs_pvtmem_size_per_item > 0u && pso->fs_pvtmem_va == 0ULL) ||
         (draw->fs && draw->fs->pvtmem_size > 0u &&
          (!pso || !pso->has_cabi_pvtmem || pso->fs_pvtmem_va == 0ULL)));
    if (vs_pvt_missing || fs_pvt_missing) {
        static uint32_t s_pvt_skip = 0u;
        if (s_pvt_skip < 32u) {
            s_pvt_skip++;
            fprintf(stderr, "[nmv2-pm4-err] draw skipped: vs_pvt=%u fs_pvt=%u with PVT_MEM_BASE=0\n",
                    (pso && pso->has_cabi_pvtmem) ? pso->vs_pvtmem_size_per_item
                                                  : (draw->vs ? draw->vs->pvtmem_size : 0u),
                    (pso && pso->has_cabi_pvtmem) ? pso->fs_pvtmem_size_per_item
                                                  : (draw->fs ? draw->fs->pvtmem_size : 0u));
        }
        return A830_OK;
    }

    if (draw->indexed && (!draw->index_bo || draw->index_bo->iova == 0u)) {
        return A830_ERR_INVALID_ARG;
    }

    bool prim_ok = false;
    enum a830_pc_di_primtype di_prim = map_prim_type(draw->primitive_type, &prim_ok);
    if (!prim_ok) {
        return A830_ERR_UNSUPPORTED;
    }

    b6_state_clear(stream, B6_CCU_DIRTY_BITS);

    a830_status_t st;

    if (draw->memory_barrier_mask & A830_BARRIER_FB_FETCH) {
        st = a830_pm4_emit_fb_fetch_barrier(stream, dyn->rp_use_gmem != 0u);
        if (st != A830_OK) return st;
    }

    /* 1. Rasterization, depth bias (poly offset), viewport & scissor (A8XX offsets) */
    bool has_poly_offset = (draw->depth_bias != 0.0f ||
                            draw->depth_bias_slope_scale != 0.0f ||
                            draw->depth_bias_clamp != 0.0f);
    bool flip_winding = ((draw->viewport.width < 0.0) != (draw->viewport.height < 0.0));
    bool eff_cw = (draw->winding == A830_WINDING_CW);
    if (flip_winding) eff_cw = !eff_cw;
    uint32_t su_cntl = a830_gen8_gras_su_cntl(
        draw->cull_mode == A830_CULL_FRONT ? 1u : 0u,
        draw->cull_mode == A830_CULL_BACK  ? 1u : 0u,
        eff_cw ? 1u : 0u,
        1u, /* linehalfwidth 1.0px */
        has_poly_offset ? 1u : 0u);
    uint32_t poly_regs[3] = {
        f32_bits(draw->depth_bias_slope_scale),
        f32_bits(draw->depth_bias),
        f32_bits(draw->depth_bias_clamp)
    };
    bool neg1_to_1 = (pso && pso->has_cabi_linkage && pso->depth_clip_neg1_to_1 != 0u);
    bool vp_xform_dis = (pso && pso->has_cabi_linkage && dyn->vp_xform_disable != 0u);
    bool znear_dis = (pso && pso->has_cabi_linkage && dyn->znear_clip_disable != 0u);
    bool zfar_dis = (pso && pso->has_cabi_linkage && dyn->zfar_clip_disable != 0u);
    uint32_t cl_cntl = (vp_xform_dis ? 0u : (1u << 5))
                     | (neg1_to_1 ? 0u : (1u << 6))
                     | (1u << 7)
                     | (znear_dis ? (1u << 1) : 0u)
                     | (zfar_dis ? (1u << 2) : 0u)
                     | (vp_xform_dis ? ((1u << 0) | (1u << 8) | (1u << 9)) : 0u);
    uint32_t poly_mode = (pso && pso->has_cabi_linkage && pso->fill_mode == 1u)
                             ? 1u
                             : (uint32_t)A830_POLYMODE6_TRIANGLES;
    uint32_t rast_stream = (pso && pso->has_cabi_linkage && pso->raster_discard) ? (1u << 2) : 0u;
    uint32_t single_prim_mode = 0u;
    bool draw_fb_fetch = (draw->fs && draw->fs->uses_fb_fetch) || (pso && pso->fb_fetch_ntex > 0u);
    bool draw_uav_store = (pso && pso->fs_uses_uav_store != 0u);
    if (draw_uav_store || (draw_fb_fetch && dyn->rp_use_gmem == 0u)) {
        single_prim_mode = 1u;
    } else if (draw_fb_fetch) {
        single_prim_mode = 3u;
    }

    float xscale = (float)(draw->viewport.width * 0.5);
    float yscale = -(float)(draw->viewport.height * 0.5);
    float xoff   = (float)draw->viewport.origin_x + xscale;
    float yoff   = (float)draw->viewport.origin_y + (float)(draw->viewport.height * 0.5);
    float znear  = (float)draw->viewport.znear;
    float zfar   = (float)draw->viewport.zfar;
    float zscale = neg1_to_1 ? (0.5f * (zfar - znear)) : (zfar - znear);
    float zoff   = neg1_to_1 ? (0.5f * (znear + zfar)) : znear;
    uint32_t vp_regs[6] = {
        f32_bits(xoff), f32_bits(xscale),
        f32_bits(yoff), f32_bits(yscale),
        f32_bits(zoff), f32_bits(zscale)
    };
    float zmin = (znear < zfar) ? znear : zfar;
    float zmax = (znear > zfar) ? znear : zfar;
    uint32_t zclamp[2] = { f32_bits(zmin), f32_bits(zmax) };
    uint32_t gbh = draw->has_explicit_guardband ? (draw->guardband_horz & 0x1FFu)
                                                : calc_a830_guardband_adj(xoff, xscale);
    uint32_t gbv = draw->has_explicit_guardband ? (draw->guardband_vert & 0x1FFu)
                                                : calc_a830_guardband_adj(yoff, yscale);

    uint32_t sc_x1 = draw->scissor.x;
    uint32_t sc_y1 = draw->scissor.y;
    uint32_t sc_x2 = (draw->scissor.width > 0u) ? (sc_x1 + draw->scissor.width - 1u) : 0u;
    uint32_t sc_y2 = (draw->scissor.height > 0u) ? (sc_y1 + draw->scissor.height - 1u) : 0u;
    if (draw->scissor.width == 0u || draw->scissor.height == 0u) {
        sc_x1 = 1u;
        sc_y1 = 1u;
        sc_x2 = 0u;
        sc_y2 = 0u;
    }
    uint32_t sc_regs[2] = {
        a830_gen8_pack_xy16(sc_x1, sc_y1),
        a830_gen8_pack_xy16(sc_x2, sc_y2)
    };

    const float vp_ox = (float)draw->viewport.origin_x;
    const float vp_oy = (float)draw->viewport.origin_y;
    const float vp_w  = (float)draw->viewport.width;
    const float vp_h  = (float)draw->viewport.height;
    const float vp_x0 = (vp_w >= 0.0f) ? vp_ox : (vp_ox + vp_w);
    const float vp_x1 = (vp_w >= 0.0f) ? (vp_ox + vp_w) : vp_ox;
    const float vp_y0 = (vp_h >= 0.0f) ? vp_oy : (vp_oy + vp_h);
    const float vp_y1 = (vp_h >= 0.0f) ? (vp_oy + vp_h) : vp_oy;
    uint32_t vp_min_x = 1u, vp_min_y = 1u, vp_max_x = 0u, vp_max_y = 0u;
    if (vp_w != 0.0f && vp_h != 0.0f &&
        ceilf(vp_x1) > 0.0f && ceilf(vp_y1) > 0.0f &&
        floorf(vp_x0) <= 32767.0f && floorf(vp_y0) <= 32767.0f) {
        const float fx0 = floorf(vp_x0);
        const float fy0 = floorf(vp_y0);
        const float cx1 = ceilf(vp_x1);
        const float cy1 = ceilf(vp_y1);
        const uint32_t min_x = (fx0 <= 0.0f) ? 0u : (uint32_t)fx0;
        const uint32_t min_y = (fy0 <= 0.0f) ? 0u : (uint32_t)fy0;
        const uint32_t max_x = ((cx1 >= 32768.0f) ? 32768u : (uint32_t)cx1) - 1u;
        const uint32_t max_y = ((cy1 >= 32768.0f) ? 32768u : (uint32_t)cy1) - 1u;
        if (max_x >= min_x && max_y >= min_y) {
            vp_min_x = min_x;
            vp_min_y = min_y;
            vp_max_x = max_x;
            vp_max_y = max_y;
        }
    }
    uint32_t vp_sc_regs[2] = {
        a830_gen8_pack_xy16(vp_min_x, vp_min_y),
        a830_gen8_pack_xy16(vp_max_x, vp_max_y)
    };

    uint32_t draw_eff_samples = (dyn->rp_sample_count > 1u) ? (uint32_t)dyn->rp_sample_count : 1u;
    enum a830_a3xx_msaa_samples draw_msaa = map_msaa_samples_u32(draw_eff_samples);
    uint32_t draw_dest_msaa = ((uint32_t)draw_msaa & 0x3u) | ((draw_eff_samples <= 1u) ? (1u << 2) : 0u);

    const uint32_t dirty = (dyn->use_dirty_mask != 0u)
                               ? dyn->dirty_mask
                               : A830_DRAW_DIRTY_ALL;
    const bool emit_rast = (dirty & A830_DRAW_DIRTY_RAST) != 0u;
    const bool emit_vp   = (dirty & A830_DRAW_DIRTY_VIEWPORT) != 0u;
    const bool emit_sc   = (dirty & A830_DRAW_DIRTY_SCISSOR) != 0u;
    const bool emit_msaa = (dirty & A830_DRAW_DIRTY_MSAA) != 0u;

    pm4_block_t blk;
    uint32_t *p = NULL;
    if (emit_rast || emit_vp || emit_sc || emit_msaa) {
        st = a830_pm4_begin_block(stream, 80u, &blk);
        if (st != A830_OK) return st;
        p = blk.p;
        if (emit_rast) {
            emit_reg_fast(&p, A830_REG_GRAS_SU_CNTL, su_cntl);
            emit_pkt4_fast(&p, A830_REG_GRAS_SU_POLY_OFFSET_SCALE, poly_regs, 3u);
            emit_reg_fast(&p, A830_REG_GRAS_SU_STEREO_CNTL, 0u);
            emit_reg_fast(&p, A830_REG_GRAS_CL_CNTL, cl_cntl);
            emit_reg_fast(&p, A830_REG_VPC_RAST_CNTL, poly_mode);
            emit_reg_fast(&p, A830_REG_PC_DGEN_RAST_CNTL, poly_mode);
            emit_reg_fast(&p, A830_REG_GRAS_RAST_CNTL, poly_mode);
            emit_reg_fast(&p, A830_REG_VPC_PS_RAST_CNTL, poly_mode);
            emit_reg_fast(&p, A830_REG_VPC_RAST_STREAM_CNTL, rast_stream);
            emit_reg_fast(&p, A830_REG_A7XX_RB_RENDER_CNTL, draw->fs ? 0u : (1u << 7));
            emit_reg_fast(&p, A830_REG_GRAS_SU_RENDER_CNTL, 0u);
            emit_reg_fast(&p, A830_REG_PC_DGEN_SU_CONSERVATIVE_RAS_CNTL, 0u);
            emit_reg_fast(&p, A830_REG_GRAS_SU_CONSERVATIVE_RAS_CNTL, 0u);
            if (dyn->out_sc_cntl_patch_off && draw_fb_fetch && !draw_uav_store) {
                *dyn->out_sc_cntl_patch_off = (uint32_t)(p - stream->words) + 1u;
            }
            emit_reg_fast(&p, A830_REG_GRAS_SC_CNTL, a830_gen8_gras_sc_cntl(single_prim_mode, 0u));
        }
        if (emit_vp) {
            emit_pkt4_fast(&p, A830_REG_GRAS_CL_VIEWPORT(0), vp_regs, 6u);
            emit_pkt4_fast(&p, A830_REG_GRAS_CL_VIEWPORT_ZCLAMP(0), zclamp, 2u);
            emit_reg_fast(&p, A830_REG_RB_VIEWPORT_ZCLAMP_MIN(0), zclamp[0]);
            emit_reg_fast(&p, A830_REG_RB_VIEWPORT_ZCLAMP_MAX(0), zclamp[1]);
            emit_reg_fast(&p, A830_REG_GRAS_CL_GUARDBAND_CLIP_ADJ, (gbh & 0x1FFu) | ((gbv & 0x1FFu) << 10u));
        }
        if (emit_sc) {
            emit_pkt4_fast(&p, A830_REG_GRAS_SC_SCREEN_SCISSOR(0), sc_regs, 2u);
        }
        if (emit_vp) {
            emit_pkt4_fast(&p, A830_REG_GRAS_SC_VIEWPORT_SCISSOR(0), vp_sc_regs, 2u);
        }
        if (emit_msaa) {
            emit_reg_fast(&p, A830_REG_A6XX_TPL1_RAS_MSAA_CNTL, (uint32_t)draw_msaa);
            emit_reg_fast(&p, A830_REG_A6XX_TPL1_DEST_MSAA_CNTL, draw_dest_msaa);
            emit_reg_fast(&p, A830_REG_GRAS_SC_RAS_MSAA_CNTL, (uint32_t)draw_msaa);
            emit_reg_fast(&p, A830_REG_GRAS_SC_DEST_MSAA_CNTL, draw_dest_msaa);
            emit_reg_fast(&p, A830_REG_A6XX_RB_RAS_MSAA_CNTL, (uint32_t)draw_msaa);
            emit_reg_fast(&p, A830_REG_A6XX_RB_DEST_MSAA_CNTL, draw_dest_msaa);
        }
        blk.p = p;
        a830_pm4_end_block(stream, &blk);
    }

    st = emit_draw_blend_state(stream, draw, pso, dyn, dirty);
    if (st != A830_OK) return st;

    bool extra_late_z = (pso && pso->has_cabi_linkage && pso->force_late_z != 0u);
    st = emit_draw_depth_stencil_state(stream, draw, extra_late_z, dirty);
    if (st != A830_OK) return st;

    /* 2. LRZ + VRS + optional SP config registers */
    const a830_ir3_shader_t *vs = draw->vs;
    const a830_ir3_shader_t *fs = draw->fs;

    uint32_t vs_constlen = vs->constlen_vec4;
    if (pso && pso->vs_const_max_vec4 > vs_constlen) vs_constlen = pso->vs_const_max_vec4;
    vs_constlen = (vs_constlen + 3u) & ~3u;
    if (pso && vs_constlen < 8u) vs_constlen = 8u;
    if (vs_constlen > 508u) vs_constlen = 508u;

    uint32_t fs_constlen = fs ? fs->constlen_vec4 : 0u;
    if (fs && pso && pso->fs_const_max_vec4 > fs_constlen) fs_constlen = pso->fs_const_max_vec4;
    if (fs) {
        fs_constlen = (fs_constlen + 3u) & ~3u;
        if (pso && fs_constlen < 4u) fs_constlen = 4u;
        if (vs_constlen + fs_constlen > 512u) fs_constlen = 512u - vs_constlen;
    }

    uint32_t fs_ntex = 0u;
    uint32_t fs_nsamp = 0u;
    if (legacy_draw) {
        for (uint32_t i = 0; i < A830_MAX_STAGE_TEXTURES; i++) {
            if (legacy_draw->fs_texture_mask & (1u << i)) fs_ntex = i + 1u;
        }
        for (uint32_t i = 0; i < A830_MAX_STAGE_SAMPLERS; i++) {
            if (legacy_draw->fs_sampler_mask & (1u << i)) fs_nsamp = i + 1u;
        }
    }
    bool has_fs_tex = (fs_ntex > 0u || fs_nsamp > 0u);
    uint32_t fb_ntex = (pso && pso->fb_fetch_ntex <= 8u && fs_ntex == 0u)
                       ? pso->fb_fetch_ntex : 0u;
    uint32_t sp_ps_ntex = (fb_ntex > fs_ntex) ? fb_ntex : fs_ntex;
    const bool emit_sp_cfg = (dyn->use_dirty_mask != 0u)
                                 ? ((dirty & A830_DRAW_DIRTY_SP_CONFIG) != 0u)
                                 : (dyn->skip_sp_config == 0u);
    const bool skip_pso_imm = (pso != NULL) &&
                              ((dyn->skip_pso_immutable != 0u) ||
                               ((dyn->use_dirty_mask != 0u) && ((dirty & A830_DRAW_DIRTY_PSO_SDS) == 0u)));

    const uint8_t prev_lrz_valid = stream->lrz_valid;
    const uint8_t prev_lrz_dir   = stream->lrz_dir;
    const uint8_t prev_lrz_wdis  = stream->lrz_write_disabled;
    const bool need_lrz_eval = (stream->lrz_valid != 0u) &&
        ((dirty & (A830_DRAW_DIRTY_LRZ_VRS | A830_DRAW_DIRTY_DEPTH_STENCIL |
                   A830_DRAW_DIRTY_BLEND | A830_DRAW_DIRTY_PSO_SDS)) != 0u);
    bool draw_use_lrz = false;
    uint8_t want_dir = 0u;
    bool lrz_w = false;
    enum a830_adreno_compare_func hw_zfunc = A830_FUNC_ALWAYS;
    if (need_lrz_eval) {
        const a830_depth_stencil_compact_t *ds = &draw->depth_stencil;
        const bool z_test  = (ds->depth_test_enable != 0u);
        const bool z_write = (ds->depth_write_enable != 0u);
        const bool late_z  = extra_late_z || (draw->fs && draw->fs->writes_pos);
        bool any_blend = false;
        for (uint32_t bi = 0u; bi < A830_MAX_COLOR_RTS; ++bi) {
            if ((draw->color_blend_mask & (1u << bi)) != 0u && draw->color_blend[bi].blend_enable != 0u) {
                any_blend = true;
                break;
            }
        }
        draw_use_lrz = z_test && !ds->stencil_test_enable && !late_z;
        bool cmp_ok = false;
        hw_zfunc = map_compare_func(ds->depth_compare_func, &cmp_ok);
        if (draw_use_lrz && cmp_ok) {
            switch (ds->depth_compare_func) {
            case A830_COMPARE_LESS:
            case A830_COMPARE_LESS_EQUAL:
                want_dir = 1u;
                break;
            case A830_COMPARE_GREATER:
            case A830_COMPARE_GREATER_EQUAL:
                want_dir = 2u;
                break;
            case A830_COMPARE_EQUAL:
            case A830_COMPARE_NEVER:
                draw_use_lrz = false;
                break;
            default:
                if (z_write) stream->lrz_valid = 0u;
                draw_use_lrz = false;
                break;
            }
            if (draw_use_lrz) {
                const uint8_t active_dir = (stream->lrz_dir != 0u) ? stream->lrz_dir : stream->lrz_clear_dir;
                if (active_dir != 0u && want_dir != active_dir) {
                    if (z_write) stream->lrz_valid = 0u;
                    draw_use_lrz = false;
                }
            }
            if (draw_use_lrz) {
                if (z_write && any_blend) stream->lrz_write_disabled = 1u;
                lrz_w = z_write && (stream->lrz_write_disabled == 0u);
                if (stream->lrz_dir == 0u && lrz_w) stream->lrz_dir = want_dir;
            }
        } else if (z_write && (ds->stencil_test_enable || late_z)) {
            stream->lrz_write_disabled = 1u;
        }
    }
    const bool lrz_mutated = (stream->lrz_valid != prev_lrz_valid) ||
                             (stream->lrz_dir != prev_lrz_dir) ||
                             (stream->lrz_write_disabled != prev_lrz_wdis);
    if (lrz_mutated && dyn->out_lrz_changed) {
        *dyn->out_lrz_changed = 1u;
    }
    const bool emit_vrs_regs = (dirty & A830_DRAW_DIRTY_LRZ_VRS) != 0u;
    const bool emit_lrz_regs = emit_vrs_regs || lrz_mutated;
    if (emit_lrz_regs || emit_vrs_regs || emit_sp_cfg) {
        st = a830_pm4_begin_block(stream, 48u, &blk);
        if (st != A830_OK) return st;
        p = blk.p;
        if (emit_lrz_regs) {
            if (draw_use_lrz && stream->lrz_valid != 0u) {
                const uint32_t lrz_cntl =
                    1u |
                    (lrz_w ? (1u << 1) : 0u) |
                    ((want_dir == 2u) ? (1u << 2) : 0u) |
                    (draw->depth_stencil.depth_write_enable ? (1u << 4) : 0u) |
                    (((uint32_t)want_dir & 0x3u) << 6) |
                    (((uint32_t)hw_zfunc & 0x7u) << 11);
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_CNTL, lrz_cntl);
                emit_reg_fast(&p, A830_REG_A7XX_GRAS_LRZ_CNTL2, (1u << 1));
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_DEPTH_BUFFER_INFO, (uint32_t)stream->lrz_depth_fmt);
                emit_reg_fast(&p, A830_REG_A6XX_RB_LRZ_CNTL, 1u);
            } else {
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_CNTL, 0u);
                emit_reg_fast(&p, A830_REG_A7XX_GRAS_LRZ_CNTL2, 0u);
                emit_reg_fast(&p, A830_REG_GRAS_LRZ_DEPTH_BUFFER_INFO, 0u);
                emit_reg_fast(&p, A830_REG_A6XX_RB_LRZ_CNTL, 0u);
            }
        }
        if (emit_vrs_regs) {
            emit_reg_fast(&p, A830_REG_A6XX_RB_VRS_CONFIG, 0u);
            emit_reg_fast(&p, A830_REG_A7XX_SP_VRS_CONFIG, 0u);
            emit_reg_fast(&p, A830_REG_GRAS_VRS_CONFIG, 0u);
        }
        if (emit_sp_cfg) {
            emit_reg_fast(&p, A830_REG_SP_UPDATE_CNTL,
                          A830_GEN8_SP_UPDATE_CNTL_VS_STATE |
                          (fs ? A830_GEN8_SP_UPDATE_CNTL_FS_STATE : 0u));
            emit_reg_fast(&p, A830_REG_A7XX_SP_VS_CONST_CONFIG, a830_gen8_sp_const_config(vs_constlen, 1u));
            emit_reg_fast(&p, A830_REG_A7XX_SP_HS_CONST_CONFIG, 0u);
            emit_reg_fast(&p, A830_REG_A7XX_SP_DS_CONST_CONFIG, 0u);
            emit_reg_fast(&p, A830_REG_A7XX_SP_GS_CONST_CONFIG, 0u);
            emit_reg_fast(&p, A830_REG_A7XX_SP_PS_CONST_CONFIG,
                          fs ? a830_gen8_sp_const_config(fs_constlen, 1u) : 0u);
            uint32_t vs_bindless = vs->uses_bindless ? 0xFu : 0u;
            emit_reg_fast(&p, A830_REG_A6XX_SP_VS_CONFIG,
                          a830_gen8_sp_xs_config(1u, 0u, 0u, 0u, vs_bindless));
            emit_reg_fast(&p, A830_REG_A6XX_SP_HS_CONFIG, 0u);
            emit_reg_fast(&p, A830_REG_A6XX_SP_DS_CONFIG, 0u);
            emit_reg_fast(&p, A830_REG_A6XX_SP_GS_CONFIG, 0u);
            uint32_t fs_bindless = (fs && fs->uses_bindless) ? 0xFu : 0u;
            emit_reg_fast(&p, A830_REG_A6XX_SP_PS_CONFIG,
                          fs ? a830_gen8_sp_xs_config(1u, sp_ps_ntex, fs_nsamp, 0u, fs_bindless) : 0u);
        }
        blk.p = p;
        a830_pm4_end_block(stream, &blk);
    }

    if (!skip_pso_imm) {
        st = emit_pso_sp_regs_a830(stream, vs, fs, draw->vs_iova, draw->fs_iova, pso);
        if (st != A830_OK) return st;
    }

    if (pso) {
        st = emit_cabi_ubos(stream, A830_SB6_VS_SHADER, A830_CP_LOAD_STATE6_GEOM,
                            pso->vs_ubo_mask, pso->vs_ubo_desc);
        if (st != A830_OK) return st;
        if (fs) {
            st = emit_cabi_ubos(stream, A830_SB6_FS_SHADER, A830_CP_LOAD_STATE6_FRAG,
                                pso->fs_ubo_mask, pso->fs_ubo_desc);
            if (st != A830_OK) return st;
        }
        st = emit_cabi_const_spans(stream, A830_SB6_VS_SHADER, A830_CP_LOAD_STATE6_GEOM,
                                   pso->vs_const_spans, pso->vs_const_span_count, vs_constlen);
        if (st != A830_OK) return st;
        if (fs) {
            st = emit_cabi_const_spans(stream, A830_SB6_FS_SHADER, A830_CP_LOAD_STATE6_FRAG,
                                       pso->fs_const_spans, pso->fs_const_span_count, fs_constlen);
            if (st != A830_OK) return st;
        }
    }
    if (legacy_draw) {
        st = a830_pm4i_emit_shader_const_ranges(stream, vs, legacy_draw->vs_buffers, legacy_draw->vs_buffer_mask, legacy_draw, NULL);
        if (st != A830_OK) return st;
        if (fs) {
            st = a830_pm4i_emit_shader_const_ranges(stream, fs, legacy_draw->fs_buffers, legacy_draw->fs_buffer_mask, legacy_draw, NULL);
            if (st != A830_OK) return st;
        }
        if (has_fs_tex) {
            st = a830_pm4i_emit_stage_tex_samp(stream, A830_STAGE_FRAGMENT,
                                     legacy_draw->fs_textures, legacy_draw->fs_texture_mask,
                                     legacy_draw->fs_samplers, legacy_draw->fs_sampler_mask,
                                     legacy_draw->descriptor_bo_iova, legacy_draw->descriptor_bo_cpu,
                                     legacy_draw->descriptor_bo_size,
                                     NULL, NULL, NULL);
            if (st != A830_OK) return st;
        }
    } else if (!draw->is_indirect && vs->driver_params_words > 0u) {
        uint32_t vtx_off = draw->indexed ? (uint32_t)draw->base_vertex : draw->vertex_start;
        st = a830_pm4i_emit_vs_driver_params(stream, vs, vtx_off,
                                             draw->base_instance, draw->indexed,
                                             &draw->viewport);
        if (st != A830_OK) return st;
    }
    if (pso && fs && fb_ntex > 0u) {
        uint32_t ntex = fb_ntex;
        if (dyn->fb_fetch_indirect_iova != 0ULL) {
            if (dyn->emit_fb_fetch_indirect != 0u) {
                uint64_t fva = dyn->fb_fetch_indirect_iova;
                st = a830_pm4_begin_block(stream, 16u, &blk);
                if (st != A830_OK) return st;
                p = blk.p;
                emit_reg64_fast(&p, A830_REG_A6XX_SP_PS_SAMPLER_BASE, 0ULL);
                emit_reg64_fast(&p, A830_REG_A6XX_SP_PS_TEXMEMOBJ_BASE, fva);
                emit_reg_fast(&p, A830_REG_A6XX_SP_PS_TSIZE, ntex & 0xFFu);
                uint32_t pkt[3] = {
                    a830_gen8_load_state6_0(0u, A830_ST6_CONSTANTS, A830_SS6_INDIRECT, A830_SB6_FS_TEX, ntex),
                    (uint32_t)(fva & 0xFFFFFFFFULL),
                    (uint32_t)(fva >> 32)
                };
                emit_pkt7_fast(&p, A830_CP_LOAD_STATE6_FRAG, pkt, 3u);
                blk.p = p;
                a830_pm4_end_block(stream, &blk);
            }
        } else if (pso->fb_fetch_use_indirect) {
            st = a830_pm4_begin_block(stream, 16u, &blk);
            if (st != A830_OK) return st;
            p = blk.p;
            emit_reg64_fast(&p, A830_REG_A6XX_SP_PS_SAMPLER_BASE, 0ULL);
            uint32_t base_lo_off = (uint32_t)(p - stream->words) + 1u;
            emit_reg64_fast(&p, A830_REG_A6XX_SP_PS_TEXMEMOBJ_BASE, 0ULL);
            emit_reg_fast(&p, A830_REG_A6XX_SP_PS_TSIZE, ntex & 0xFFu);
            uint32_t load_lo_off = (uint32_t)(p - stream->words) + 2u;
            uint32_t pkt[3] = {
                a830_gen8_load_state6_0(0u, A830_ST6_CONSTANTS, A830_SS6_INDIRECT, A830_SB6_FS_TEX, ntex),
                0u,
                0u
            };
            emit_pkt7_fast(&p, A830_CP_LOAD_STATE6_FRAG, pkt, 3u);
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
            if (dyn->out_fb_base_patch_off) *dyn->out_fb_base_patch_off = base_lo_off;
            if (dyn->out_fb_load_patch_off) *dyn->out_fb_load_patch_off = load_lo_off;
        } else if (dyn->fb_fetch_tex_desc_direct) {
            uint32_t payload_dw = 3u + ntex * 16u;
#ifdef A830_PM4_HOST_TEST
            if (payload_dw > 0x3FFFu) {
                fprintf(stderr, "PM4 fb_fetch direct payload overflow cnt=%u\n", payload_dw);
                abort();
            }
#endif
            st = a830_pm4_begin_block(stream, 9u + payload_dw, &blk);
            if (st != A830_OK) return st;
            p = blk.p;
            emit_reg64_fast(&p, A830_REG_A6XX_SP_PS_SAMPLER_BASE, 0ULL);
            emit_reg64_fast(&p, A830_REG_A6XX_SP_PS_TEXMEMOBJ_BASE, 0ULL);
            emit_reg_fast(&p, A830_REG_A6XX_SP_PS_TSIZE, ntex & 0xFFu);
            p[0] = pm4_type7_hdr_fast(A830_CP_LOAD_STATE6_FRAG, payload_dw);
            p[1] = a830_gen8_load_state6_0(0u, A830_ST6_CONSTANTS, A830_SS6_DIRECT, A830_SB6_FS_TEX, ntex);
            p[2] = 0u;
            p[3] = 0u;
            memcpy(p + 4, dyn->fb_fetch_tex_desc_direct, (size_t)ntex * 16u * sizeof(uint32_t));
            blk.p = p + 1u + payload_dw;
            a830_pm4_end_block(stream, &blk);
        }
    }

    if (pso && pso->has_cabi_linkage) {
        if ((dirty & A830_DRAW_DIRTY_PRIM_RESTART) != 0u) {
            st = a830_pm4_begin_block(stream, 8u, &blk);
            if (st != A830_OK) return st;
            p = blk.p;
            emit_prim_restart_fast(&p, draw);
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
        }
        if (!skip_pso_imm) {
            st = emit_pso_linkage_mrt_a830(stream, fs, pso);
            if (st != A830_OK) return st;
        }

        if ((dirty & A830_DRAW_DIRTY_VFD) != 0u) {
            uint32_t vtx_regid  = pso->vfd_vertex_regid & 0xFFu;
            uint32_t inst_regid = pso->vfd_instance_regid & 0xFFu;
            const a830_vfd_state_t *vfd = dyn->vfd;
            uint32_t attr_cnt   = (vfd && vfd->attr_count <= A830_MAX_VFD_BINDINGS)
                                      ? vfd->attr_count : 0u;
            st = a830_pm4_begin_block(stream, 192u, &blk);
            if (st != A830_OK) return st;
            p = blk.p;
            if (attr_cnt > 0u) {
                uint32_t bind_cnt = (vfd->binding_count <= A830_MAX_VFD_BINDINGS)
                                        ? vfd->binding_count : A830_MAX_VFD_BINDINGS;
                for (uint32_t bi = 0u; bi < bind_cnt; bi++) {
                    if (vfd->vb_va[bi] == 0ULL) continue;
                    uint32_t vb_regs[4] = {
                        (uint32_t)(vfd->vb_va[bi] & 0xFFFFFFFFu),
                        (uint32_t)(vfd->vb_va[bi] >> 32),
                        vfd->vb_size[bi],
                        vfd->vb_stride[bi]
                    };
                    emit_pkt4_fast(&p, A830_REG_A6XX_VFD_VERTEX_BUFFER_BASE(bi), vb_regs, 4u);
                }
                for (uint32_t ai = 0u; ai < attr_cnt; ai++) {
                    uint32_t fetch[2] = {
                        vfd->fetch_instr[ai],
                        vfd->fetch_step_rate[ai]
                    };
                    emit_pkt4_fast(&p, A830_REG_A6XX_VFD_FETCH_INSTR_INSTR(ai), fetch, 2u);
                    if (!skip_pso_imm) {
                        emit_reg_fast(&p, A830_REG_A6XX_VFD_DEST_CNTL_INSTR(ai), vfd->dest_cntl[ai]);
                    }
                }
            }
            emit_reg_fast(&p, A830_REG_A6XX_VFD_CNTL_0, (attr_cnt & 0x3Fu) | ((attr_cnt & 0x3Fu) << 8));
            if (!skip_pso_imm) {
                uint32_t sideband_cnt = ((vtx_regid != 0xFCu) ? 1u : 0u) +
                                        ((inst_regid != 0xFCu) ? 1u : 0u);
                emit_reg_fast(&p, A830_REG_PC_VS_INPUT_CNTL, a830_gen8_pc_vs_input_cntl(attr_cnt, sideband_cnt));
                uint32_t vfd_sys[6] = {
                    vtx_regid | (inst_regid << 8) | 0xFCFC0000u,
                    0x0000FCFCu,
                    0xFCFCFCFCu,
                    0x000000FCu,
                    0x0000FCFCu,
                    (pso->primid_loc != 255u) ? 1u : 0u
                };
                emit_pkt4_fast(&p, A830_REG_A6XX_VFD_CNTL_1, vfd_sys, 6u);
            }
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
        }
    } else if (legacy_draw) {
    /* 4. VS -> VPC -> PS Linkage */
    uint32_t link_regid[32] = { 0 };
    uint32_t link_mask[32]  = { 0 };
    uint32_t link_loc[32]   = { 0 };
    uint32_t link_cnt = 0u;
    uint32_t max_loc  = 0u;
    uint32_t pos_loc  = 0xFFu;
    uint32_t psize_loc = 0xFFu;

    uint32_t interp_modes[8]  = { 0 };
    uint32_t replace_modes[8] = { 0 };

    if (fs) {
        for (uint32_t fi = 0; fi < fs->input_count && fi < A830_MAX_IO; fi++) {
            const a830_ir3_io_reg_t *fin = &fs->inputs[fi];
            if (fin->sysval || fin->slot == A830_IR3_VARYING_SLOT_POS ||
                fin->slot == A830_IR3_VARYING_SLOT_PSIZ) continue;

            for (uint32_t vi = 0; vi < vs->output_count && vi < A830_MAX_IO; vi++) {
                const a830_ir3_io_reg_t *vout = &vs->outputs[vi];
                if (vout->slot == fin->slot) {
                    if (link_cnt >= 32u) break;
                    uint32_t mask = (fin->compmask & 0xFu)
                                        ? (fin->compmask & 0xFu)
                                        : (vout->compmask ? (vout->compmask & 0xFu) : 0xFu);
                    uint32_t loc = (fin->inloc < 128u) ? fin->inloc : max_loc;
                    link_regid[link_cnt] = vout->regid & 0xFFu;
                    link_mask[link_cnt]  = mask;
                    link_loc[link_cnt]   = loc;

                    uint32_t ncomp = 0u;
                    for (uint32_t b = 0; b < 4u; b++) {
                        if (mask & (1u << b)) {
                            ncomp++;
                        }
                    }
                    /* Smooth interpolation leaves interp_modes entries 0. */
                    if (loc + ncomp > max_loc) {
                        max_loc = loc + ncomp;
                    }
                    link_cnt++;
                    break;
                }
            }
        }
    }
    uint32_t non_pos_link_cnt = link_cnt;

    for (uint32_t vi = 0; vi < vs->output_count && vi < A830_MAX_IO; vi++) {
        const a830_ir3_io_reg_t *vout = &vs->outputs[vi];
        if (vout->slot == A830_IR3_VARYING_SLOT_POS && link_cnt < 32u) {
            pos_loc = max_loc;
            link_regid[link_cnt] = vout->regid & 0xFFu;
            link_mask[link_cnt]  = 0xFu;
            link_loc[link_cnt]   = pos_loc;
            max_loc += 4u;
            link_cnt++;
        } else if (vout->slot == A830_IR3_VARYING_SLOT_PSIZ && link_cnt < 32u) {
            psize_loc = max_loc;
            link_regid[link_cnt] = vout->regid & 0xFFu;
            link_mask[link_cnt]  = 0x1u;
            link_loc[link_cnt]   = psize_loc;
            max_loc += 1u;
            link_cnt++;
        }
    }

    /* Hardware requires at least 1 SP output entry */
    if (link_cnt == 0u) {
        pos_loc = 0u;
        link_regid[0] = 0u;
        link_mask[0]  = 0xFu;
        link_loc[0]   = 0u;
        max_loc       = 4u;
        link_cnt      = 1u;
    }

    st = a830_pm4_emit_reg(stream, A830_REG_VPC_SO_MAPPING_WPTR, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_VPC_SO_CNTL, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_PC_DGEN_SO_CNTL, 0u);
    if (st != A830_OK) return st;

    uint32_t interp_words = (max_loc > 0u) ? ((max_loc * 2u + 31u) / 32u) : 1u;
    if (interp_words > 8u) interp_words = 8u;
    st = a830_pm4_emit_pkt4(stream, A830_REG_VPC_VARYING_INTERP_MODE(0), interp_modes, interp_words);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_pkt4(stream, A830_REG_VPC_VARYING_REPLACE_MODE(0), replace_modes, interp_words);
    if (st != A830_OK) return st;

    uint32_t sp_out_cnt = (link_cnt + 1u) / 2u;
    uint32_t sp_dst_cnt = (link_cnt + 3u) / 4u;
    uint32_t sp_out[16];
    uint32_t sp_dst[8];
    memset(sp_out, 0, (size_t)sp_out_cnt * sizeof(uint32_t));
    memset(sp_dst, 0, (size_t)sp_dst_cnt * sizeof(uint32_t));
    for (uint32_t i = 0; i < link_cnt; i++) {
        uint32_t half_val = (link_regid[i] & 0xFFu) | ((link_mask[i] & 0xFu) << 8);
        sp_out[i / 2u] |= (half_val << ((i & 1u) * 16u));
        sp_dst[i / 4u] |= ((link_loc[i] & 0xFFu) << ((i & 3u) * 8u));
    }

    st = a830_pm4_emit_pkt4(stream, A830_REG_A6XX_SP_VS_OUTPUT_REG(0), sp_out, sp_out_cnt);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_pkt4(stream, A830_REG_A6XX_SP_VS_VPC_DEST_REG(0), sp_dst, sp_dst_cnt);
    if (st != A830_OK) return st;

    st = a830_pm4_emit_reg(stream, A830_REG_VPC_VS_CNTL,
                           (max_loc & 0xFFu) |
                           ((pos_loc & 0xFFu) << 8) |
                           ((psize_loc & 0xFFu) << 16));
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_VPC_VS_CLIP_CULL_CNTL, 0xFFFF00u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_VPC_VS_SIV_CNTL, 0xFFFFFFu);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_GRAS_SU_VS_SIV_CNTL, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_VS_OUTPUT_CNTL, link_cnt & 0x3Fu);
    if (st != A830_OK) return st;

    uint32_t nonpos_count = (fs && fs->total_in > 0u) ? fs->total_in : ((pos_loc != 0xFFu) ? pos_loc : 0u);
    st = a830_pm4_emit_reg(stream, A830_REG_VPC_PS_CNTL,
                           (nonpos_count & 0xFFu) |
                           (0xFFu << 8) /* primidloc */ |
                           ((nonpos_count > 0u) ? (1u << 16) : 0u) |
                           (0xFFu << 24) /* viewidloc */);
    if (st != A830_OK) return st;
    st = a830_pm4_begin_block(stream, 8u, &blk);
    if (st != A830_OK) return st;
    p = blk.p;
    emit_prim_restart_fast(&p, draw);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    st = a830_pm4_emit_reg(stream, A830_REG_PC_VS_CNTL,
                           (max_loc & 0xFFu) | ((psize_loc != 0xFFu) ? (1u << 8) : 0u));
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_PC_PS_CNTL, 0u);
    if (st != A830_OK) return st;

    /* A8XX FS input, interpolation & local-memory transfer state (tu6_emit_fs_inputs<A8XX>) */
    uint32_t face_regid          = 0xFCu;
    uint32_t samp_id_regid       = 0xFCu;
    uint32_t smask_in_regid      = 0xFCu;
    uint32_t coord_regid         = 0xFCu;
    uint32_t zwcoord_regid       = 0xFCu;
    uint32_t shading_rate_regid  = 0xFCu;
    uint32_t ij_persp_pixel      = 0xFCu;
    uint32_t ij_persp_sample     = 0xFCu;
    uint32_t ij_persp_centroid   = 0xFCu;
    uint32_t ij_persp_center_rhw = 0xFCu;
    uint32_t ij_linear_pixel     = 0xFCu;
    uint32_t ij_linear_centroid  = 0xFCu;
    uint32_t ij_linear_sample    = 0xFCu;
    uint32_t fragcoord_mask      = 0u;
    uint32_t varmask[4]          = { 0u, 0u, 0u, 0u };

    if (fs) {
        for (uint32_t i = 0u; i < fs->input_count && i < A830_MAX_IO; i++) {
            const a830_ir3_io_reg_t *fin = &fs->inputs[i];
            if (fin->sysval) {
                uint32_t regid = fin->regid & 0xFFu;
                switch (fin->slot) {
                case A830_IR3_SYSVAL_FRONT_FACE:
                    face_regid = regid;
                    break;
                case A830_IR3_SYSVAL_SAMPLE_ID:
                    samp_id_regid = regid;
                    break;
                case A830_IR3_SYSVAL_SAMPLE_MASK_IN:
                    smask_in_regid = regid;
                    break;
                case A830_IR3_SYSVAL_FRAG_COORD:
                    coord_regid = regid;
                    if (regid != 0xFCu) {
                        fragcoord_mask |= (fin->compmask & 0xFu);
                    }
                    break;
                case A830_IR3_SYSVAL_FRAG_SHADING_RATE:
                    shading_rate_regid = regid;
                    break;
                case A830_IR3_SYSVAL_BARYCENTRIC_PERSP_PIXEL:
                    ij_persp_pixel = regid;
                    break;
                case A830_IR3_SYSVAL_BARYCENTRIC_PERSP_SAMPLE:
                    ij_persp_sample = regid;
                    break;
                case A830_IR3_SYSVAL_BARYCENTRIC_PERSP_CENTROID:
                    ij_persp_centroid = regid;
                    break;
                case A830_IR3_SYSVAL_BARYCENTRIC_PERSP_CENTER_RHW:
                    ij_persp_center_rhw = regid;
                    break;
                case A830_IR3_SYSVAL_BARYCENTRIC_LINEAR_PIXEL:
                    ij_linear_pixel = regid;
                    break;
                case A830_IR3_SYSVAL_BARYCENTRIC_LINEAR_CENTROID:
                    ij_linear_centroid = regid;
                    break;
                case A830_IR3_SYSVAL_BARYCENTRIC_LINEAR_SAMPLE:
                    ij_linear_sample = regid;
                    break;
                default:
                    break;
                }
            } else if (fin->slot != A830_IR3_VARYING_SLOT_POS &&
                       fin->slot != A830_IR3_VARYING_SLOT_PSIZ &&
                       fin->inloc < 128u) {
                uint32_t cm = fin->compmask & 0xFu;
                uint32_t last_bit = 0u;
                for (uint32_t b = 0u; b < 4u; b++) {
                    if (cm & (1u << b)) {
                        last_bit = b + 1u;
                    }
                }
                for (uint32_t j = 0u; j < last_bit; j++) {
                    uint32_t comploc = fin->inloc + j;
                    if (comploc < 128u) {
                        varmask[comploc / 32u] |= (1u << (comploc % 32u));
                    }
                }
            }
        }
        if (coord_regid != 0xFCu) {
            zwcoord_regid = (coord_regid + 2u) & 0xFFu;
        }
        for (uint32_t i = 0u; i < non_pos_link_cnt; i++) {
            uint32_t ncomp = 0u;
            for (uint32_t b = 0u; b < 4u; b++) {
                if (link_mask[i] & (1u << b)) {
                    ncomp++;
                }
            }
            for (uint32_t j = 0u; j < ncomp; j++) {
                uint32_t comploc = link_loc[i] + j;
                if (comploc < 128u) {
                    varmask[comploc / 32u] |= (1u << (comploc % 32u));
                }
            }
        }
    }

    uint32_t lm_disable[4] = { ~varmask[0], ~varmask[1], ~varmask[2], ~varmask[3] };
    st = a830_pm4_emit_pkt4(stream, A830_REG_VPC_VARYING_LM_TRANSFER_CNTL(0), lm_disable, 4u);
    if (st != A830_OK) return st;

    bool any_ij_valid = (ij_persp_pixel != 0xFCu) || (ij_persp_sample != 0xFCu) ||
                        (ij_persp_centroid != 0xFCu) || (ij_persp_center_rhw != 0xFCu) ||
                        (ij_linear_pixel != 0xFCu) || (ij_linear_centroid != 0xFCu) ||
                        (ij_linear_sample != 0xFCu);
    {
        pm4_block_t pf_blk;
        st = a830_pm4_begin_block(stream, 11u, &pf_blk);
        if (st != A830_OK) return st;
        emit_fs_initial_tex_prefetch_fast(&pf_blk.p, fs, NULL, ij_persp_pixel, any_ij_valid);
        a830_pm4_end_block(stream, &pf_blk);
    }

    st = a830_pm4_emit_reg(stream, A830_REG_A7XX_SP_LB_PARAM_LIMIT, 0x7u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_RB_LB_PARAM_LIMIT, 0x7u);
    if (st != A830_OK) return st;

    uint32_t prog_id[4] = {
        a830_gen8_sp_reg_prog_id_0(face_regid, samp_id_regid, smask_in_regid, ij_persp_center_rhw),
        a830_gen8_sp_reg_prog_id_1(ij_persp_pixel, ij_linear_pixel, ij_persp_centroid, ij_linear_centroid),
        a830_gen8_sp_reg_prog_id_2(ij_persp_sample, ij_linear_sample, coord_regid, zwcoord_regid),
        a830_gen8_sp_reg_prog_id_3(0xFCu, shading_rate_regid)
    };
    st = a830_pm4_emit_pkt4(stream, A830_REG_A7XX_SP_REG_PROG_ID_0, prog_id, 4u);
    if (st != A830_OK) return st;

    uint32_t sysval_regs = 0u;
    if (ij_persp_pixel      != 0xFCu) sysval_regs += 2u;
    if (ij_persp_sample     != 0xFCu) sysval_regs += 2u;
    if (ij_persp_centroid   != 0xFCu) sysval_regs += 2u;
    if (ij_persp_center_rhw != 0xFCu) sysval_regs += 1u;
    if (ij_linear_pixel     != 0xFCu) sysval_regs += 2u;
    if (ij_linear_centroid  != 0xFCu) sysval_regs += 2u;
    if (ij_linear_sample    != 0xFCu) sysval_regs += 2u;
    if (face_regid          != 0xFCu) sysval_regs += 1u;
    if (samp_id_regid       != 0xFCu) sysval_regs += 1u;
    if (smask_in_regid      != 0xFCu) sysval_regs += 1u;
    if (shading_rate_regid  != 0xFCu) sysval_regs += 1u;
    if (coord_regid         != 0xFCu) sysval_regs += 2u;
    if (zwcoord_regid       != 0xFCu) sysval_regs += 2u;

    st = a830_pm4_emit_reg(stream, A830_REG_A7XX_SP_PS_CNTL_1,
                           a830_gen8_sp_ps_cntl_1(sysval_regs, 1u, 1u));
    if (st != A830_OK) return st;

    uint32_t fs_varyings = (fs && (non_pos_link_cnt > 0u || fs->total_in > 0u)) ? 1u : 0u;
    st = a830_pm4_emit_reg(stream, A830_REG_SP_PS_WAVE_CNTL,
                           a830_gen8_sp_ps_wave_cntl(fs_varyings));
    if (st != A830_OK) return st;

    uint32_t sample_shading = (samp_id_regid != 0xFCu ||
                               ij_persp_sample != 0xFCu ||
                               ij_linear_sample != 0xFCu) ? 1u : 0u;
    uint32_t fragcoord_mode = sample_shading ? 3u : 0u;
    uint32_t faceness       = (face_regid != 0xFCu) ? 1u : 0u;
    uint32_t sampleid_en    = (samp_id_regid != 0xFCu) ? 1u : 0u;
    uint32_t samplemask_en  = (smask_in_regid != 0xFCu) ? 1u : 0u;
    uint32_t center_rhw_en  = (ij_persp_center_rhw != 0xFCu) ? 1u : 0u;
    uint32_t foveation_en   = (shading_rate_regid != 0xFCu) ? 1u : 0u;
    uint32_t ij_persp_px    = (ij_persp_pixel != 0xFCu) ? 1u : 0u;
    uint32_t ij_persp_cen   = (ij_persp_centroid != 0xFCu) ? 1u : 0u;
    uint32_t ij_persp_smp   = (ij_persp_sample != 0xFCu) ? 1u : 0u;
    uint32_t ij_lin_px      = ((ij_linear_pixel != 0xFCu) ||
                               (center_rhw_en && !sample_shading)) ? 1u : 0u;
    uint32_t ij_lin_cen     = (ij_linear_centroid != 0xFCu) ? 1u : 0u;
    uint32_t ij_lin_smp     = ((ij_linear_sample != 0xFCu) ||
                               (center_rhw_en && sample_shading)) ? 1u : 0u;

    st = a830_pm4_emit_reg(stream, A830_REG_GRAS_CL_INTERP_CNTL,
                           a830_gen8_gras_cl_interp_cntl(
                               ij_persp_px, ij_persp_cen, ij_persp_smp,
                               ij_lin_px, ij_lin_cen, ij_lin_smp,
                               fragcoord_mask, faceness, center_rhw_en));
    if (st != A830_OK) return st;

    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_RB_INTERP_CNTL,
                           a830_gen8_rb_interp_cntl(
                               ij_persp_px, ij_persp_cen, ij_persp_smp,
                               ij_lin_px, ij_lin_cen, ij_lin_smp,
                               fragcoord_mask, fs_varyings));
    if (st != A830_OK) return st;

    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_RB_PS_INPUT_CNTL,
                           a830_gen8_rb_ps_input_cntl(
                               samplemask_en, 0u, faceness, sampleid_en,
                               fragcoord_mode, center_rhw_en, foveation_en));
    if (st != A830_OK) return st;

    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_RB_PS_SAMPLEFREQ_CNTL, sample_shading);
    if (st != A830_OK) return st;

    st = a830_pm4_emit_reg(stream, A830_REG_GRAS_LRZ_PS_INPUT_CNTL,
                           a830_gen8_gras_lrz_ps_input_cntl(sampleid_en, fragcoord_mode));
    if (st != A830_OK) return st;

    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_GRAS_LRZ_PS_SAMPLEFREQ_CNTL, sample_shading);
    if (st != A830_OK) return st;

    /* Fragment shader outputs */
    uint32_t frag_out_regids[8];
    for (uint32_t i = 0; i < 8u; i++) frag_out_regids[i] = 0xFCu;
    uint32_t out_count = 0u;
    uint32_t posz_regid = 0xFCu;
    uint32_t render_components = 0u;

    if (fs) {
        for (uint32_t i = 0; i < fs->output_count && i < A830_MAX_IO; i++) {
            const a830_ir3_io_reg_t *fout = &fs->outputs[i];
            if (fout->slot == A830_IR3_FRAG_RESULT_DEPTH) {
                posz_regid = fout->regid & 0xFFu;
            } else if (fout->slot == A830_IR3_FRAG_RESULT_COLOR) {
                frag_out_regids[0] = (fout->regid & 0xFFu) |
                                     (fout->half_precision ? (1u << 8) : 0u);
                render_components |= 0xFu;
                if (out_count < 1u) out_count = 1u;
            } else if (fout->slot >= A830_IR3_FRAG_RESULT_DATA0 &&
                       fout->slot < A830_IR3_FRAG_RESULT_DATA0 + A830_MAX_COLOR_RTS) {
                uint32_t rt = fout->slot - A830_IR3_FRAG_RESULT_DATA0;
                frag_out_regids[rt] = (fout->regid & 0xFFu) |
                                      (fout->half_precision ? (1u << 8) : 0u);
                render_components |= (0xFu << (rt * 4u));
                if (rt + 1u > out_count) out_count = rt + 1u;
            }
        }
    }
    if (out_count == 0u && fs) {
        out_count = 1u;
        frag_out_regids[0] = 0u;
        render_components = 0xFu;
    }

    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_PS_OUTPUT_CNTL,
                           (posz_regid << 8) | (0xFCu << 16) | (0xFCu << 24));
    if (st != A830_OK) return st;
    if (out_count > 0u) {
        st = a830_pm4_emit_pkt4(stream, A830_REG_A6XX_SP_PS_OUTPUT_REG(0), frag_out_regids, out_count);
        if (st != A830_OK) return st;
    }
    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_SP_PS_OUTPUT_MASK, render_components);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_A7XX_SP_PS_OUTPUT_CONST_CNTL, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_A7XX_SP_PS_OUTPUT_CONST_MASK, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_RB_PS_OUTPUT_CNTL,
                           (posz_regid != 0xFCu)
                               ? A830_A6XX_RB_PS_OUTPUT_CNTL_FRAG_WRITES_Z
                               : 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_RB_PS_OUTPUT_MASK, render_components);
    if (st != A830_OK) return st;

    /* 5. VFD sysvals (vertex_id / instance_id) + generic vertex attributes */
    uint32_t vtx_regid  = 0xFCu;
    uint32_t inst_regid = 0xFCu;
    uint32_t attr_cnt   = 0u;

    for (uint32_t i = 0; i < vs->input_count && i < A830_MAX_IO; i++) {
        const a830_ir3_io_reg_t *vin = &vs->inputs[i];
        if (vin->sysval) {
            if (vin->slot == A830_IR3_SYSVAL_VERTEX_ID ||
                vin->slot == A830_IR3_SYSVAL_VERTEX_ID_ZERO_BASE) {
                vtx_regid = vin->regid & 0xFFu;
            } else if (vin->slot == A830_IR3_SYSVAL_INSTANCE_ID ||
                       vin->slot == A830_IR3_SYSVAL_INSTANCE_INDEX) {
                inst_regid = vin->regid & 0xFFu;
            }
        } else {
            uint32_t vb_slot = (vin->slot >= A830_IR3_VERT_ATTRIB_GENERIC0)
                                   ? (vin->slot - A830_IR3_VERT_ATTRIB_GENERIC0)
                                   : vin->slot;
            if (vb_slot < A830_MAX_STAGE_BUFFERS &&
                (legacy_draw->vs_buffer_mask & (1u << vb_slot)) &&
                legacy_draw->vs_buffers[vb_slot].iova != 0u) {
                const a830_bound_buffer_t *vb = &legacy_draw->vs_buffers[vb_slot];
                uint32_t vb_stride = (vb->flags != 0u) ? (vb->flags & 0xFFFFu) : 16u;
                uint32_t vb_regs[4] = {
                    (uint32_t)(vb->iova & 0xFFFFFFFFu),
                    (uint32_t)(vb->iova >> 32),
                    (uint32_t)(vb->size & 0xFFFFFFFFu),
                    vb_stride
                };
                st = a830_pm4_emit_pkt4(stream, A830_REG_A6XX_VFD_VERTEX_BUFFER_BASE(vb_slot),
                                        vb_regs, 4u);
                if (st != A830_OK) return st;

                uint32_t fetch[2] = {
                    (vb_slot & 0x1Fu) |
                    (((uint32_t)A830_FMT6_32_32_32_32_FLOAT & 0xFFu) << 20) |
                    (1u << 30) | (1u << 31),
                    0u
                };
                st = a830_pm4_emit_pkt4(stream, A830_REG_A6XX_VFD_FETCH_INSTR_INSTR(attr_cnt),
                                        fetch, 2u);
                if (st != A830_OK) return st;
                st = a830_pm4_emit_reg(stream, A830_REG_A6XX_VFD_DEST_CNTL_INSTR(attr_cnt),
                                       (vin->compmask ? (vin->compmask & 0xFu) : 0xFu) |
                                       ((vin->regid & 0xFFu) << 4));
                if (st != A830_OK) return st;
                attr_cnt++;
            }
        }
    }

    st = a830_pm4_emit_reg(stream, A830_REG_A6XX_VFD_CNTL_0,
                           (attr_cnt & 0x3Fu) | ((attr_cnt & 0x3Fu) << 8));
    if (st != A830_OK) return st;
    uint32_t sideband_cnt = ((vtx_regid != 0xFCu) ? 1u : 0u) +
                            ((inst_regid != 0xFCu) ? 1u : 0u);
    st = a830_pm4_emit_reg(stream, A830_REG_PC_VS_INPUT_CNTL,
                           a830_gen8_pc_vs_input_cntl(attr_cnt, sideband_cnt));
    if (st != A830_OK) return st;
    uint32_t vfd_sys[6] = {
        (vtx_regid & 0xFFu) | ((inst_regid & 0xFFu) << 8) | 0xFCFC0000u,
        0x0000FCFCu,
        0xFCFCFCFCu,
        0x000000FCu,
        0x0000FCFCu,
        0u
    };
    st = a830_pm4_emit_pkt4(stream, A830_REG_A6XX_VFD_CNTL_1, vfd_sys, 6u);
    if (st != A830_OK) return st;
    }
    uint32_t vtx_offset = draw->indexed ? (uint32_t)draw->base_vertex : draw->vertex_start;
    const bool use_ind_multi = draw->is_indirect &&
                               draw->vs &&
                               draw->vs->driver_params_words > 0u &&
                               draw->vs->driver_params_vec4_offset < 512u;

    if (draw->is_indirect) {
        st = a830_pm4_begin_block(stream, 24u, &blk);
        if (st != A830_OK) return st;
        p = blk.p;
        emit_reg_fast(&p, A830_REG_A6XX_VFD_INDEX_OFFSET, vtx_offset);
        emit_reg_fast(&p, A830_REG_A6XX_VFD_INSTANCE_START_OFFSET, draw->base_instance);
        if (dyn->ib1_draw_breadcrumb != 0u) {
            emit_pkt7_1_fast(&p, A830_CP_NOP, dyn->ib1_draw_breadcrumb);
        }
        uint64_t ind_va = draw->indirect_iova + draw->indirect_offset;
        uint32_t draw_cnt = (draw->indirect_draw_count > 0u) ? draw->indirect_draw_count : 1u;
        if (draw->indexed) {
            enum a830_a4xx_index_size isz = (draw->index_type == 0u)
                                                ? A830_INDEX4_SIZE_16_BIT
                                                : A830_INDEX4_SIZE_32_BIT;
            uint32_t elem_sz = (draw->index_type == 0u) ? 2u : 4u;
            uint64_t ib_va = draw->index_bo->iova + draw->index_offset;
            uint32_t max_indices = 0xFFFFFFFFu;
            if (draw->index_bo->size > draw->index_offset) {
                uint64_t avail_elems = (draw->index_bo->size - draw->index_offset) / elem_sz;
                max_indices = (avail_elems > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)avail_elems;
            }
            uint32_t dc0 = a830_gen8_drawcall_0(di_prim, A830_DI_SRC_SEL_DMA, A830_USE_VISIBILITY, isz);
            if (use_ind_multi) {
                uint32_t stride = (draw->indirect_stride >= 20u) ? draw->indirect_stride : 20u;
                uint32_t w1 = 4u | ((draw->vs->driver_params_vec4_offset & 0x1FFu) << 8u);
                uint32_t pkt[9] = {
                    dc0, w1, draw_cnt,
                    (uint32_t)(ib_va & 0xFFFFFFFFu), (uint32_t)(ib_va >> 32), max_indices,
                    (uint32_t)(ind_va & 0xFFFFFFFFu), (uint32_t)(ind_va >> 32), stride
                };
                emit_pkt7_fast(&p, A830_CP_DRAW_INDIRECT_MULTI, pkt, 9u);
            } else {
                uint32_t pkt[6] = {
                    dc0,
                    (uint32_t)(ib_va & 0xFFFFFFFFu), (uint32_t)(ib_va >> 32), max_indices,
                    (uint32_t)(ind_va & 0xFFFFFFFFu), (uint32_t)(ind_va >> 32)
                };
                emit_pkt7_fast(&p, A830_CP_DRAW_INDX_INDIRECT, pkt, 6u);
            }
        } else {
            uint32_t dc0 = a830_gen8_drawcall_0(di_prim, A830_DI_SRC_SEL_AUTO_INDEX,
                                                A830_USE_VISIBILITY, A830_INDEX4_SIZE_32_BIT);
            if (use_ind_multi) {
                uint32_t stride = (draw->indirect_stride >= 16u) ? draw->indirect_stride : 16u;
                uint32_t w1 = 2u | ((draw->vs->driver_params_vec4_offset & 0x1FFu) << 8u);
                uint32_t pkt[6] = {
                    dc0, w1, draw_cnt,
                    (uint32_t)(ind_va & 0xFFFFFFFFu), (uint32_t)(ind_va >> 32), stride
                };
                emit_pkt7_fast(&p, A830_CP_DRAW_INDIRECT_MULTI, pkt, 6u);
            } else {
                uint32_t pkt[3] = {
                    dc0, (uint32_t)(ind_va & 0xFFFFFFFFu), (uint32_t)(ind_va >> 32)
                };
                emit_pkt7_fast(&p, A830_CP_DRAW_INDIRECT, pkt, 3u);
            }
        }
        blk.p = p;
        a830_pm4_end_block(stream, &blk);
        return A830_OK;
    } else if (draw->indexed) {
        enum a830_a4xx_index_size isz = (draw->index_type == 0u)
                                            ? A830_INDEX4_SIZE_16_BIT
                                            : A830_INDEX4_SIZE_32_BIT;
        uint32_t elem_sz = (draw->index_type == 0u) ? 2u : 4u;
        uint64_t ib_va = draw->index_bo->iova + draw->index_offset;
        uint32_t max_indices = draw->vertex_count + draw->vertex_start;
        if (draw->index_bo->size > draw->index_offset) {
            uint64_t avail_elems = (draw->index_bo->size - draw->index_offset) / elem_sz;
            max_indices = (avail_elems > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)avail_elems;
        }
        uint32_t dc0 = a830_gen8_drawcall_0(di_prim, A830_DI_SRC_SEL_DMA, A830_USE_VISIBILITY, isz);
        if ((dyn->rp_use_gmem != 0u || dyn->use_dirty_mask != 0u) &&
            draw->primitive_type == A830_PRIM_TRIANGLE &&
            draw->vertex_count > 65535u) {
            st = a830_pm4_begin_block(stream, 8u, &blk);
            if (st != A830_OK) return st;
            p = blk.p;
            emit_reg_fast(&p, A830_REG_A6XX_VFD_INDEX_OFFSET, vtx_offset);
            emit_reg_fast(&p, A830_REG_A6XX_VFD_INSTANCE_START_OFFSET, draw->base_instance);
            if (dyn->ib1_draw_breadcrumb != 0u) emit_pkt7_1_fast(&p, A830_CP_NOP, dyn->ib1_draw_breadcrumb);
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
            uint32_t done = 0u;
            while (done < draw->vertex_count) {
                uint32_t chunk = draw->vertex_count - done;
                if (chunk > 49152u) chunk = 49152u;
                st = a830_pm4_begin_block(stream, 8u, &blk);
                if (st != A830_OK) return st;
                uint32_t pkt[7] = {
                    dc0, draw->instance_count, chunk, draw->vertex_start + done,
                    (uint32_t)(ib_va & 0xFFFFFFFFu), (uint32_t)(ib_va >> 32), max_indices
                };
                emit_pkt7_fast(&blk.p, A830_CP_DRAW_INDX_OFFSET, pkt, 7u);
                a830_pm4_end_block(stream, &blk);
                done += chunk;
            }
            return A830_OK;
        }
        st = a830_pm4_begin_block(stream, 16u, &blk);
        if (st != A830_OK) return st;
        p = blk.p;
        emit_reg_fast(&p, A830_REG_A6XX_VFD_INDEX_OFFSET, vtx_offset);
        emit_reg_fast(&p, A830_REG_A6XX_VFD_INSTANCE_START_OFFSET, draw->base_instance);
        if (dyn->ib1_draw_breadcrumb != 0u) emit_pkt7_1_fast(&p, A830_CP_NOP, dyn->ib1_draw_breadcrumb);
        uint32_t pkt[7] = {
            dc0, draw->instance_count, draw->vertex_count, draw->vertex_start,
            (uint32_t)(ib_va & 0xFFFFFFFFu), (uint32_t)(ib_va >> 32), max_indices
        };
        emit_pkt7_fast(&p, A830_CP_DRAW_INDX_OFFSET, pkt, 7u);
        blk.p = p;
        a830_pm4_end_block(stream, &blk);
        return A830_OK;
    } else {
        uint32_t dc0 = a830_gen8_drawcall_0(di_prim, A830_DI_SRC_SEL_AUTO_INDEX,
                                            A830_USE_VISIBILITY, A830_INDEX4_SIZE_32_BIT);
        if ((dyn->rp_use_gmem != 0u || dyn->use_dirty_mask != 0u) &&
            draw->primitive_type == A830_PRIM_TRIANGLE &&
            draw->vertex_count > 65535u) {
            st = a830_pm4_begin_block(stream, 8u, &blk);
            if (st != A830_OK) return st;
            p = blk.p;
            emit_reg_fast(&p, A830_REG_A6XX_VFD_INDEX_OFFSET, vtx_offset);
            emit_reg_fast(&p, A830_REG_A6XX_VFD_INSTANCE_START_OFFSET, draw->base_instance);
            if (dyn->ib1_draw_breadcrumb != 0u) emit_pkt7_1_fast(&p, A830_CP_NOP, dyn->ib1_draw_breadcrumb);
            blk.p = p;
            a830_pm4_end_block(stream, &blk);
            uint32_t done = 0u;
            while (done < draw->vertex_count) {
                uint32_t chunk = draw->vertex_count - done;
                if (chunk > 49152u) chunk = 49152u;
                uint32_t cur_vstart = draw->vertex_start + done;
                st = a830_pm4_begin_block(stream, 4u, &blk);
                if (st != A830_OK) return st;
                emit_reg_fast(&blk.p, A830_REG_A6XX_VFD_INDEX_OFFSET, cur_vstart);
                a830_pm4_end_block(stream, &blk);
                if (draw->vs && draw->vs->driver_params_words > 0u) {
                    st = a830_pm4i_emit_vs_driver_params(stream, draw->vs, cur_vstart,
                                                         draw->base_instance, draw->indexed,
                                                         &draw->viewport);
                    if (st != A830_OK) return st;
                }
                st = a830_pm4_begin_block(stream, 4u, &blk);
                if (st != A830_OK) return st;
                uint32_t pkt[3] = { dc0, draw->instance_count, chunk };
                emit_pkt7_fast(&blk.p, A830_CP_DRAW_INDX_OFFSET, pkt, 3u);
                a830_pm4_end_block(stream, &blk);
                done += chunk;
            }
            return A830_OK;
        }
        st = a830_pm4_begin_block(stream, 12u, &blk);
        if (st != A830_OK) return st;
        p = blk.p;
        emit_reg_fast(&p, A830_REG_A6XX_VFD_INDEX_OFFSET, vtx_offset);
        emit_reg_fast(&p, A830_REG_A6XX_VFD_INSTANCE_START_OFFSET, draw->base_instance);
        if (dyn->ib1_draw_breadcrumb != 0u) emit_pkt7_1_fast(&p, A830_CP_NOP, dyn->ib1_draw_breadcrumb);
        uint32_t pkt[3] = { dc0, draw->instance_count, draw->vertex_count };
        emit_pkt7_fast(&p, A830_CP_DRAW_INDX_OFFSET, pkt, 3u);
        blk.p = p;
        a830_pm4_end_block(stream, &blk);
        return A830_OK;
    }
}

void a830_pm4_encode_cabi_pvtmem(uint64_t va, uint32_t per_item,
                                 uint32_t total_sp, uint8_t per_wave,
                                 uint32_t *out_param, uint64_t *out_base,
                                 uint32_t *out_sz, uint32_t *out_stack) {
    encode_cabi_pvtmem_a830(va, per_item, total_sp, per_wave,
                            out_param, out_base, out_sz, out_stack);
}

a830_status_t a830_pm4_emit_draw_direct(a830_pm4_stream_t *stream,
                                        const a830_draw_fast_t *draw,
                                        const a830_pso_draw_template_t *pso,
                                        const a830_draw_dyn_state_t *dyn) {
    return emit_draw_core(stream, draw, pso, dyn, NULL);
}

a830_status_t a830_pm4_emit_draw_with_cabi_state(a830_pm4_stream_t *stream,
                                                 const a830_draw_desc_t *draw,
                                                 const a830_pm4_cabi_draw_state_t *cabi) {
    if (!draw) return A830_ERR_INVALID_ARG;
    a830_draw_fast_t fast;
    pack_draw_fast_from_desc(draw, &fast);
    a830_draw_dyn_state_t dyn;
    memset(&dyn, 0, sizeof(dyn));
    if (!cabi) {
        return emit_draw_core(stream, &fast, NULL, &dyn, draw);
    }
    a830_pso_draw_template_t pso;
    pack_pso_template_from_cabi(cabi, &pso);
    a830_vfd_state_t vfd;
    if (cabi->has_cabi_vfd && cabi->vfd_attr_count > 0u) {
        vfd.binding_count = cabi->vfd_binding_count;
        vfd.attr_count    = cabi->vfd_attr_count;
        memcpy(vfd.vb_va, cabi->vfd_vb_va, sizeof(vfd.vb_va));
        memcpy(vfd.vb_size, cabi->vfd_vb_size, sizeof(vfd.vb_size));
        memcpy(vfd.vb_stride, cabi->vfd_vb_stride, sizeof(vfd.vb_stride));
        memcpy(vfd.fetch_instr, cabi->vfd_fetch_instr, sizeof(vfd.fetch_instr));
        memcpy(vfd.fetch_step_rate, cabi->vfd_fetch_step_rate, sizeof(vfd.fetch_step_rate));
        memcpy(vfd.dest_cntl, cabi->vfd_dest_cntl, sizeof(vfd.dest_cntl));
        dyn.vfd = &vfd;
    }
    dyn.fb_fetch_indirect_iova   = cabi->fb_fetch_indirect_iova;
    dyn.emit_fb_fetch_indirect   = (cabi->fb_fetch_indirect_iova != 0ULL) ? 1u : 0u;
    dyn.out_lrz_changed          = cabi->out_lrz_changed;
    dyn.out_sc_cntl_patch_off    = cabi->out_sc_cntl_patch_off;
    dyn.out_fb_base_patch_off    = cabi->out_fb_base_patch_off;
    dyn.out_fb_load_patch_off    = cabi->out_fb_load_patch_off;
    dyn.fb_fetch_tex_desc_direct = (cabi->fb_fetch_ntex > 0u && !cabi->fb_fetch_use_indirect &&
                                    cabi->fb_fetch_indirect_iova == 0ULL)
                                       ? &cabi->fb_fetch_tex_desc[0][0]
                                       : NULL;
    dyn.dirty_mask               = cabi->dirty_mask;
    dyn.ib1_draw_breadcrumb      = cabi->ib1_draw_breadcrumb;
    dyn.use_dirty_mask           = cabi->use_dirty_mask;
    dyn.rp_sample_count          = cabi->rp_sample_count;
    dyn.rp_use_gmem              = cabi->rp_use_gmem;
    dyn.vp_xform_disable         = cabi->vp_xform_disable;
    dyn.znear_clip_disable       = cabi->znear_clip_disable;
    dyn.zfar_clip_disable        = cabi->zfar_clip_disable;
    dyn.skip_pso_immutable       = cabi->skip_pso_immutable;
    dyn.skip_sp_config           = cabi->skip_sp_config;
    return emit_draw_core(stream, &fast, &pso, &dyn, draw);
}
a830_status_t a830_pm4_emit_draw(a830_pm4_stream_t *stream, const a830_draw_desc_t *draw) {
    return a830_pm4_emit_draw_with_cabi_state(stream, draw, NULL);
}

