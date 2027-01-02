/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Single source of truth for Adreno 830v2 PSO unpacking, SDS compilation, and VFD format mapping. */

#include "a830_pm4/pso_sds_a830.h"

#define A830_PM4_NO_ADRENO_ALIASES 1
#include "a830_pm4/a830_hw_regs.h"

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

static inline uint32_t sanitize_regid(uint32_t r) {
    return (r <= 0xFFu) ? r : 0xFCu;
}

static inline uint32_t sanitize_out_regid(uint32_t r) {
    return (r <= 0x1FFu && (r & 0xFFu) != 0xFCu) ? (r & 0xFFu) : 0xFCu;
}

static inline bool valid_regid(uint32_t r) {
    return r != 0xFCu && r <= 0xFFu;
}

static inline uint32_t sanitize_loc(uint32_t loc) {
    return (loc <= 0xFFu) ? loc : 255u;
}

} // namespace

extern "C" {

void a830_pso_fill_draw_template(
    const A830RenderPipelinePayload *pl,
    const A830RenderPipelineMrtExtPayload *mrt_ext,
    const A830RenderPipelineLinkageExtPayload *link_ext,
    const A830RenderPipelineExt2Payload *ext2,
    a830_ir3_shader_t *out_vs,
    a830_ir3_shader_t *out_fs,
    a830_pso_draw_template_t *out_pso) {
    std::memset(out_vs, 0, sizeof(*out_vs));
    std::memset(out_fs, 0, sizeof(*out_fs));
    std::memset(out_pso, 0, sizeof(*out_pso));

    out_vs->chip_id = PM4_A830_CHIP_ID;
    out_vs->gen = 8u;
    out_vs->stage = A830_STAGE_VERTEX;
    out_vs->instrlen = pl->vs_instrlen ? pl->vs_instrlen : 1u;
    out_vs->constlen_vec4 = pl->vs_constlen_vec4s;
    out_vs->max_full_reg = static_cast<int32_t>(pl->vs_full_regs) - 1;
    out_vs->max_half_reg = static_cast<int32_t>(pl->vs_half_regs) - 1;
    out_vs->branchstack = pl->vs_branchstack;
    out_vs->double_threadsize = false; /* A830: supports_double_threadsize = false */
    out_vs->subgroup_size = 64u;
    out_vs->merged_regs = true; /* A8xx mergedregs=true always (bit 0 of vs_flags is earlypreamble) */
    out_vs->early_preamble = ((pl->vs_flags & 1u) != 0u);
    out_vs->writes_pos = true;
    out_vs->uses_bindless = true;
    out_vs->output_count = std::min<uint32_t>(pl->vs_out_count + 1u, A830_MAX_IO);
    out_vs->outputs[0].slot = A830_IR3_VARYING_SLOT_POS;
    out_vs->outputs[0].regid = static_cast<uint32_t>(pl->vs_out_reg[0] & 0xFFu);
    out_vs->outputs[0].inloc = static_cast<uint32_t>(pl->pos_loc & 0xFFu);
    out_vs->outputs[0].compmask = 0xFu;
    uint32_t vs_in = 0u;
    if ((pl->vfd_vertex_regid & 0xFFu) != 0xFCu) {
        out_vs->inputs[vs_in].slot = A830_IR3_SYSVAL_VERTEX_ID;
        out_vs->inputs[vs_in].sysval = true;
        out_vs->inputs[vs_in].regid = static_cast<uint32_t>(pl->vfd_vertex_regid & 0xFFu);
        ++vs_in;
    }
    if ((pl->vfd_instance_regid & 0xFFu) != 0xFCu) {
        out_vs->inputs[vs_in].slot = A830_IR3_SYSVAL_INSTANCE_ID;
        out_vs->inputs[vs_in].sysval = true;
        out_vs->inputs[vs_in].regid = static_cast<uint32_t>(pl->vfd_instance_regid & 0xFFu);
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
    out_fs->instrlen = pl->fs_instrlen ? pl->fs_instrlen : 1u;
    out_fs->constlen_vec4 = pl->fs_constlen_vec4s;
    out_fs->max_full_reg = static_cast<int32_t>(pl->fs_full_regs) - 1;
    out_fs->max_half_reg = static_cast<int32_t>(pl->fs_half_regs) - 1;
    out_fs->branchstack = pl->fs_branchstack;
    out_fs->double_threadsize = false; /* Force THREAD64 per A830 trace */
    out_fs->subgroup_size = 64u;
    out_fs->merged_regs = true;
    out_fs->early_preamble = ((pl->fs_flags & 1u) != 0u);
    out_fs->uses_bindless = true;
    out_fs->fb_fetch_mask = static_cast<uint8_t>((pl->fs_flags >> 8u) & 0xFFu);
    out_fs->uses_fb_fetch = (out_fs->fb_fetch_mask != 0u);
    out_fs->per_sample_shading = false;
    out_fs->total_in = pl->num_nonpos_var;
    out_fs->output_count = 1u;
    out_fs->outputs[0].slot = A830_IR3_FRAG_RESULT_DATA0;
    out_fs->outputs[0].regid = static_cast<uint32_t>(pl->ps_output_regid & 0xFFu);
    out_fs->outputs[0].half_precision = ((pl->fs_flags & (1u << 2u)) != 0u);
    if (ext2) {
        out_fs->pvtmem_size = ext2->fs_pvtmem_size_per_item;
    }

    a830_pso_draw_template_t &t = *out_pso;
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
    t.raster_discard       = (ext2 && ((ext2->ext2_flags & A830_EXT2_FLAG_RASTER_DISCARD) != 0u)) ? 1u : 0u;
    t.depth_clip_neg1_to_1 = (ext2 && ((ext2->ext2_flags & A830_EXT2_FLAG_DEPTH_CLIP_NEG1_TO_1) != 0u)) ? 1u : 0u;
    t.alpha_to_coverage    = (ext2 && ((ext2->ext2_flags & A830_EXT2_FLAG_ALPHA_TO_COVERAGE) != 0u)) ? 1u : 0u;
    t.alpha_to_one         = (ext2 && ((ext2->ext2_flags & A830_EXT2_FLAG_ALPHA_TO_ONE) != 0u)) ? 1u : 0u;

    t.ij_regid[0] = sanitize_regid(pl->ps_ij_persp_pixel_regid);
    for (uint32_t i = 1u; i < 7u; ++i) t.ij_regid[i] = 0xFCu;
    t.face_regid = 0xFCu;
    t.samp_id_regid = 0xFCu;
    t.smask_in_regid = 0xFCu;
    t.coord_xy_regid = 0xFCu;
    t.coord_zw_regid = 0xFCu;
    t.fs_stencilref_regid = 0xFCu;
    t.fs_depth_regid = 0xFCu;
    t.fs_smask_regid = 0xFCu;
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
        t.prefetch_eoq        = ((link_ext->flags & A830_LINK_FLAG_PREFETCH_END_OF_QUAD) != 0u) ? 1u : 0u;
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

    t.force_late_z = ((link_ext && (link_ext->flags & (A830_LINK_FLAG_FORCE_LATE_Z | A830_LINK_FLAG_FS_HAS_KILL)) != 0u) ||
                      valid_regid(t.fs_depth_regid) || valid_regid(t.fs_smask_regid) ||
                      valid_regid(t.fs_stencilref_regid) || t.alpha_to_coverage != 0u)
                         ? 1u : 0u;
    t.vfd_vertex_regid   = sanitize_regid(pl->vfd_vertex_regid);
    t.vfd_instance_regid = sanitize_regid(pl->vfd_instance_regid);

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
}

void a830_pso_fill_shaders_and_draw_state(
    const A830RenderPipelinePayload *pl,
    const A830RenderPipelineMrtExtPayload *mrt_ext,
    const A830RenderPipelineLinkageExtPayload *link_ext,
    const A830RenderPipelineExt2Payload *ext2,
    a830_ir3_shader_t *out_vs,
    a830_ir3_shader_t *out_fs,
    a830_pm4_cabi_draw_state_t *out_state) {
    a830_pso_draw_template_t tpl{};
    a830_pso_fill_draw_template(pl, mrt_ext, link_ext, ext2, out_vs, out_fs, &tpl);
    std::memset(out_state, 0, sizeof(*out_state));
    out_state->has_cabi_linkage = tpl.has_cabi_linkage;
    out_state->has_cabi_mrt     = tpl.has_cabi_mrt;
    out_state->has_cabi_pvtmem  = tpl.has_cabi_pvtmem;
    out_state->vs_out_count     = tpl.vs_out_count;
    out_state->sp_out_reg_count = tpl.sp_out_reg_count;
    out_state->sp_vpc_dst_count = tpl.sp_vpc_dst_count;
    std::memcpy(out_state->vs_out_reg, tpl.vs_out_reg, sizeof(out_state->vs_out_reg));
    std::memcpy(out_state->vs_vpc_dst, tpl.vs_vpc_dst, sizeof(out_state->vs_vpc_dst));
    out_state->vpc_stride       = tpl.vpc_stride;
    out_state->pos_loc          = tpl.pos_loc;
    out_state->psize_loc        = tpl.psize_loc;
    out_state->num_nonpos_var   = tpl.num_nonpos_var;
    out_state->clip_mask        = tpl.clip_mask;
    out_state->clip_dist_03_loc = tpl.clip_dist_03_loc;
    out_state->clip_dist_47_loc = tpl.clip_dist_47_loc;
    out_state->layer_loc        = tpl.layer_loc;
    out_state->viewport_loc     = tpl.viewport_loc;
    out_state->primid_loc       = tpl.primid_loc;
    out_state->viewid_loc       = tpl.viewid_loc;
    out_state->fill_mode        = tpl.fill_mode;
    std::memcpy(out_state->vpc_interp_mode, tpl.vpc_interp_mode, sizeof(out_state->vpc_interp_mode));
    std::memcpy(out_state->vpc_ps_repl_mode, tpl.vpc_ps_repl_mode, sizeof(out_state->vpc_ps_repl_mode));
    std::memcpy(out_state->varmask, tpl.varmask, sizeof(out_state->varmask));
    std::memcpy(out_state->ij_regid, tpl.ij_regid, sizeof(out_state->ij_regid));
    out_state->face_regid           = tpl.face_regid;
    out_state->samp_id_regid        = tpl.samp_id_regid;
    out_state->smask_in_regid       = tpl.smask_in_regid;
    out_state->coord_xy_regid       = tpl.coord_xy_regid;
    out_state->coord_zw_regid       = tpl.coord_zw_regid;
    out_state->fragcoord_compmask   = tpl.fragcoord_compmask;
    out_state->ps_sysval_regs       = tpl.ps_sysval_regs;
    out_state->vfd_vertex_regid     = tpl.vfd_vertex_regid;
    out_state->vfd_instance_regid   = tpl.vfd_instance_regid;
    out_state->has_varmask          = tpl.has_varmask;
    out_state->has_psize            = tpl.has_psize;
    out_state->raster_discard       = tpl.raster_discard;
    out_state->depth_clip_neg1_to_1 = tpl.depth_clip_neg1_to_1;
    out_state->has_varyings         = tpl.has_varyings;
    out_state->frag_face            = tpl.frag_face;
    out_state->sample_shading       = tpl.sample_shading;
    out_state->post_depth_cov       = tpl.post_depth_cov;
    out_state->need_pixlod          = tpl.need_pixlod;
    out_state->need_full_quad       = tpl.need_full_quad;
    out_state->force_late_z         = tpl.force_late_z;
    out_state->prefetch_eoq         = tpl.prefetch_eoq;
    out_state->alpha_to_coverage    = tpl.alpha_to_coverage;
    out_state->alpha_to_one         = tpl.alpha_to_one;
    out_state->blend_dual_src       = tpl.blend_dual_src;
    out_state->fs_dual_src_blend    = tpl.fs_dual_src_blend;
    out_state->mrt_count            = tpl.mrt_count;
    std::memcpy(out_state->frag_out_reg, tpl.frag_out_reg, sizeof(out_state->frag_out_reg));
    out_state->out_mask                = tpl.out_mask;
    out_state->out_const_mask          = tpl.out_const_mask;
    out_state->fs_depth_regid          = tpl.fs_depth_regid;
    out_state->fs_smask_regid          = tpl.fs_smask_regid;
    out_state->fs_stencilref_regid     = tpl.fs_stencilref_regid;
    out_state->vs_pvtmem_va            = tpl.vs_pvtmem_va;
    out_state->vs_pvtmem_size_per_item = tpl.vs_pvtmem_size_per_item;
    out_state->vs_pvtmem_per_wave      = tpl.vs_pvtmem_per_wave;
    out_state->vs_pvtmem_total_size    = tpl.vs_pvtmem_total_size;
    out_state->fs_pvtmem_va            = tpl.fs_pvtmem_va;
    out_state->fs_pvtmem_size_per_item = tpl.fs_pvtmem_size_per_item;
    out_state->fs_pvtmem_per_wave      = tpl.fs_pvtmem_per_wave;
    out_state->fs_pvtmem_total_size    = tpl.fs_pvtmem_total_size;
    out_state->fs_uses_uav_store       = tpl.fs_uses_uav_store;
}

A830EmitStatus a830_pso_apply_fs_prefetch(
    a830_ir3_shader_t *fs,
    a830_pso_draw_template_t *pso,
    const A830FsPrefetchPayload *pf) {
    if (fs) {
        fs->fs_prefetch_count = 0u;
        fs->fs_prefetch_end_of_quad = 0u;
    }
    if (pso) {
        pso->fs_prefetch_count = 0u;
        pso->prefetch_eoq = 0u;
    }
    if (!pf || pf->count == 0u) return A830_EMIT_OK;
    if (pf->count > A830_MAX_SAMPLER_PREFETCH) return A830_EMIT_ERR_INVALID_ARGUMENT;
    const uint8_t n = static_cast<uint8_t>(pf->count);
    const uint8_t eoq = pf->end_of_quad ? 1u : 0u;
    for (uint8_t i = 0u; i < n; ++i) {
        const A830FsPrefetchCmd &src = pf->cmds[i];
        if (src.dst > 0x3Fu || src.samp_id > 7u || src.tex_id > 7u ||
            (src.cmd != 0u && src.cmd != A830_TEX_PREFETCH_SAM)) {
            return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
        }
        a830_fs_prefetch_cmd_t dst{};
        dst.src = src.src;
        dst.bindless = src.bindless ? 1u : 0u;
        dst.samp_id = src.samp_id;
        dst.tex_id = src.tex_id;
        dst.samp_bindless_id = src.samp_bindless_id;
        dst.tex_bindless_id = src.tex_bindless_id;
        dst.dst = src.dst;
        dst.wrmask = src.wrmask;
        dst.half_precision = src.half_precision ? 1u : 0u;
        dst.tex_opc = src.cmd;
        if (fs) fs->fs_prefetch[i] = dst;
        if (pso) pso->fs_prefetch[i] = dst;
    }
    if (fs) {
        fs->fs_prefetch_count = n;
        fs->fs_prefetch_end_of_quad = eoq;
    }
    if (pso) {
        pso->fs_prefetch_count = n;
        pso->prefetch_eoq = eoq;
    }
    return A830_EMIT_OK;
}

A830EmitStatus a830_pm4_compile_pso_draw_state_ex(
    const A830RenderPipelinePayload *pl,
    const A830RenderPipelineMrtExtPayload *mrt_ext,
    const A830RenderPipelineLinkageExtPayload *link_ext,
    const A830RenderPipelineExt2Payload *ext2,
    const A830FsPrefetchPayload *pf,
    const A830VfdDestPayload *vfd_dest,
    uint32_t *out_words,
    uint32_t out_capacity_words,
    uint32_t *out_word_count) {
    if (!pl || !out_words || !out_word_count || (vfd_dest && vfd_dest->count > 32u)) {
        return A830_EMIT_ERR_INVALID_ARGUMENT;
    }
    /* Gen8 invariant: NEVER put SP_UPDATE_CNTL, SP_*_CONST_CONFIG, or SP_*_CONFIG inside
     * CP_SET_DRAW_STATE group 0 — CP executes group 0 lazily at CP_DRAW_* time AFTER per-draw
     * CP_LOAD_STATE6 constants/UBOs, so SP_UPDATE_CNTL inside SDS would wipe uploaded constants!
     * Bake the FULL immutable PSO register block via a830_pm4_emit_pso_immutable_direct. */
    a830_ir3_shader_t vs{}, fs{};
    a830_pso_draw_template_t tpl{};
    a830_pso_fill_draw_template(pl, mrt_ext, link_ext, ext2, &vs, &fs, &tpl);
    if (pf) {
        const A830EmitStatus pst = a830_pso_apply_fs_prefetch(&fs, &tpl, pf);
        if (pst != A830_EMIT_OK) return pst;
    }

    uint32_t tmp[320]{};
    a830_bo_t bo{1ULL, UINT64_C(0x20000000), 1280u, nullptr, 0u, 0u, 0ULL};
    a830_pm4_stream_t st_s{};
    a830_pm4_init(&st_s, tmp, 320u, &bo, bo.iova);
    a830_status_t est = a830_pm4_emit_pso_immutable_direct(
        &st_s, &vs, (pl->fs_va != 0ULL) ? &fs : nullptr, pl->vs_va, pl->fs_va, &tpl);
    if (est != A830_OK) return map_status(est);

    if (vfd_dest) {
        if (vfd_dest->count > 0u) {
            est = a830_pm4_emit_pkt4(&st_s, A830_REG_A6XX_VFD_DEST_CNTL_INSTR(0),
                                     vfd_dest->dest_cntl, vfd_dest->count);
            if (est != A830_OK) return map_status(est);
        }
        const uint32_t vtx_r = sanitize_regid(tpl.vfd_vertex_regid);
        const uint32_t inst_r = sanitize_regid(tpl.vfd_instance_regid);
        const uint32_t sideband_cnt = ((vtx_r != 0xFCu) ? 1u : 0u) +
                                      ((inst_r != 0xFCu) ? 1u : 0u);
        est = a830_pm4_emit_reg(&st_s, A830_REG_PC_VS_INPUT_CNTL,
                                a830_gen8_pc_vs_input_cntl(vfd_dest->count, sideband_cnt));
        if (est != A830_OK) return map_status(est);
        const uint32_t vfd_sys[6] = {
            vtx_r | (inst_r << 8) | 0xFCFC0000u,
            0x0000FCFCu,
            0xFCFCFCFCu,
            0x000000FCu,
            0x0000FCFCu,
            (tpl.primid_loc != 255u) ? 1u : 0u
        };
        est = a830_pm4_emit_pkt4(&st_s, A830_REG_A6XX_VFD_CNTL_1, vfd_sys, 6u);
        if (est != A830_OK) return map_status(est);
    }

    *out_word_count = st_s.word_count;
    if (st_s.word_count > out_capacity_words) return A830_EMIT_ERR_OUT_OF_CAPACITY;
    std::memcpy(out_words, tmp, static_cast<size_t>(st_s.word_count) * sizeof(uint32_t));
    return A830_EMIT_OK;
}

A830EmitStatus a830_pm4_compile_pso_draw_state(
    const A830RenderPipelinePayload *pl,
    const A830RenderPipelineMrtExtPayload *mrt_ext,
    const A830RenderPipelineLinkageExtPayload *link_ext,
    const A830RenderPipelineExt2Payload *ext2,
    uint32_t *out_words,
    uint32_t out_capacity_words,
    uint32_t *out_word_count) {
    return a830_pm4_compile_pso_draw_state_ex(
        pl, mrt_ext, link_ext, ext2, nullptr, nullptr, out_words, out_capacity_words, out_word_count);
}

A830EmitStatus a830_pm4_compile_binning_vs_sds(
    const A830BinningVsPayload *bs,
    uint32_t *out_words,
    uint32_t out_capacity_words,
    uint32_t *out_word_count) {
    if (!bs || bs->bs_va == 0ULL || bs->bs_vfd_dest_count > 32u || !out_words || !out_word_count) {
        return A830_EMIT_ERR_INVALID_ARGUMENT;
    }
    uint32_t tmp[128]{};
    a830_bo_t bo{1ULL, UINT64_C(0x20000000), 1024u, nullptr, 0u, 0u, 0ULL};
    a830_pm4_stream_t st_s{};
    a830_pm4_init(&st_s, tmp, 128u, &bo, bo.iova);

    const uint32_t full_fp = bs->bs_full_regs;
    const uint32_t half_fp = bs->bs_half_regs;
    const uint32_t instrlen = bs->bs_instrlen ? bs->bs_instrlen : 1u;
    const uint32_t merged = 1u; /* A8xx mergedregs=1 always */
    const uint32_t early_p = ((bs->bs_flags & 1u) != 0u) ? 1u : 0u;
    const uint32_t bs_hw = bs->bs_branchstack;

    a830_status_t st = a830_pm4_emit_reg(
        &st_s, A830_REG_A6XX_SP_VS_CNTL_0,
        a830_gen8_sp_vs_cntl_0(half_fp, full_fp, bs_hw, merged, early_p));
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_A6XX_SP_VS_INSTR_SIZE, instrlen);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_A6XX_SP_VS_PROGRAM_COUNTER_OFFSET, 0u);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg64(&st_s, A830_REG_A6XX_SP_VS_BASE, bs->bs_va);
    if (st != A830_OK) return map_status(st);

    const uint8_t pvt_pw = ((bs->bs_flags & (1u << 2)) != 0u) ? 1u : 0u;
    uint32_t pvt_param = 0u, pvt_sz = 0u, pvt_stack = 0u;
    uint64_t pvt_base = 0ULL;
    a830_pm4_encode_cabi_pvtmem(bs->bs_pvtmem_va, bs->bs_pvtmem_size_per_item,
                                bs->bs_pvtmem_total_size, pvt_pw,
                                &pvt_param, &pvt_base, &pvt_sz, &pvt_stack);
    st = a830_pm4_emit_reg(&st_s, A830_REG_A6XX_SP_VS_PVT_MEM_PARAM, pvt_param);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg64(&st_s, A830_REG_A6XX_SP_VS_PVT_MEM_BASE, pvt_base);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_A6XX_SP_VS_PVT_MEM_SIZE, pvt_sz);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_A6XX_SP_VS_PVT_MEM_STACK_OFFSET, pvt_stack);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_A7XX_SP_VS_VGS_CNTL, 0u);
    if (st != A830_OK) return map_status(st);

    /* Binning pass disables FS entirely (tu6_emit_vpc with fs == NULL). */
    st = a830_pm4_emit_reg(&st_s, A830_REG_A6XX_SP_PS_CNTL_0, 0u);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_A7XX_SP_PS_CONST_CONFIG, 0u);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_A6XX_SP_PS_CONFIG, 0u);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_RB_PS_CNTL, 0u);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_A7XX_SP_RENDER_CNTL, 1u /* fs_disable */);
    if (st != A830_OK) return map_status(st);

    /* Minimal VS -> VPC -> PC linkage for binning pass (pos/psize/layer/viewport/clip only). */
    st = a830_pm4_emit_reg(&st_s, A830_REG_VPC_SO_MAPPING_WPTR, 0u);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_VPC_SO_CNTL, 0u);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_PC_DGEN_SO_CNTL, 0u);
    if (st != A830_OK) return map_status(st);

    const uint32_t out_reg_cnt = std::clamp<uint32_t>(bs->bs_sp_out_reg_count, 1u, 4u);
    const uint32_t vpc_dst_cnt = std::clamp<uint32_t>(bs->bs_sp_vpc_dst_count, 1u, 2u);
    st = a830_pm4_emit_pkt4(&st_s, A830_REG_A6XX_SP_VS_OUTPUT_REG(0), bs->bs_vs_out_reg, out_reg_cnt);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_pkt4(&st_s, A830_REG_A6XX_SP_VS_VPC_DEST_REG(0), bs->bs_vs_vpc_dst, vpc_dst_cnt);
    if (st != A830_OK) return map_status(st);

    const uint32_t eff_stride = bs->bs_vpc_stride ? bs->bs_vpc_stride : 4u;
    const uint32_t eff_out = bs->bs_vs_out_count ? bs->bs_vs_out_count : 1u;
    const uint32_t pos_loc = sanitize_loc(bs->bs_pos_loc);
    const uint32_t psize_loc = sanitize_loc(bs->bs_psize_loc);
    const uint32_t c03_loc = sanitize_loc(bs->bs_clip_dist_03_loc);
    const uint32_t c47_loc = sanitize_loc(bs->bs_clip_dist_47_loc);
    const uint32_t layer_loc = sanitize_loc(bs->bs_layer_loc);
    const uint32_t vp_loc = sanitize_loc(bs->bs_viewport_loc);
    const uint32_t clip_mask = bs->bs_clip_mask & 0xFFu;

    st = a830_pm4_emit_reg(&st_s, A830_REG_VPC_VS_CNTL,
                           (eff_stride & 0xFFu) | (pos_loc << 8) | (psize_loc << 16));
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_VPC_VS_CLIP_CULL_CNTL,
                           clip_mask | (c03_loc << 8) | (c47_loc << 16));
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_VPC_VS_SIV_CNTL,
                           layer_loc | (vp_loc << 8) | (0xFFu << 16));
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_GRAS_SU_VS_SIV_CNTL,
                           ((layer_loc != 255u) ? 1u : 0u) |
                           ((vp_loc != 255u) ? (1u << 1) : 0u));
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_A6XX_SP_VS_OUTPUT_CNTL, eff_out & 0x3Fu);
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_VPC_PS_CNTL, (0xFFu << 8) | (0xFFu << 24));
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_PC_VS_CNTL,
                           (eff_stride & 0xFFu) |
                           ((psize_loc != 255u) ? (1u << 8) : 0u) |
                           ((layer_loc != 255u) ? (1u << 9) : 0u) |
                           ((vp_loc != 255u) ? (1u << 10) : 0u) |
                           (clip_mask << 16));
    if (st != A830_OK) return map_status(st);
    st = a830_pm4_emit_reg(&st_s, A830_REG_PC_PS_CNTL, 0u);
    if (st != A830_OK) return map_status(st);

    /* Remap VFD_DEST_CNTL_INSTR(0..N-1), PC_VS_INPUT_CNTL, and VFD_CNTL_1 for bs
     * (Mesa tu6_emit_vfd_dest: pruned attributes encode compmask=0, regid=0xFC -> 0xFC0). */
    if (bs->bs_vfd_dest_count > 0u) {
        st = a830_pm4_emit_pkt4(&st_s, A830_REG_A6XX_VFD_DEST_CNTL_INSTR(0),
                                bs->bs_vfd_dest_cntl, bs->bs_vfd_dest_count);
        if (st != A830_OK) return map_status(st);
    }
    const uint32_t vtx_r = sanitize_regid(bs->bs_vtx_regid);
    const uint32_t inst_r = sanitize_regid(bs->bs_inst_regid);
    const uint32_t bs_sideband_cnt = ((vtx_r != 0xFCu) ? 1u : 0u) +
                                     ((inst_r != 0xFCu) ? 1u : 0u);
    st = a830_pm4_emit_reg(&st_s, A830_REG_PC_VS_INPUT_CNTL,
                           a830_gen8_pc_vs_input_cntl(bs->bs_vfd_dest_count, bs_sideband_cnt));
    if (st != A830_OK) return map_status(st);
    const uint32_t vfd_sys[6] = {
        vtx_r | (inst_r << 8) | 0xFCFC0000u,
        0x0000FCFCu,
        0xFCFCFCFCu,
        0x000000FCu,
        0x0000FCFCu,
        0u
    };
    st = a830_pm4_emit_pkt4(&st_s, A830_REG_A6XX_VFD_CNTL_1, vfd_sys, 6u);
    if (st != A830_OK) return map_status(st);

    *out_word_count = st_s.word_count;
    if (st_s.word_count > out_capacity_words) return A830_EMIT_ERR_OUT_OF_CAPACITY;
    std::memcpy(out_words, tmp, static_cast<size_t>(st_s.word_count) * sizeof(uint32_t));
    return A830_EMIT_OK;
}

a830_status_t a830_pm4_emit_dual_sds_packet(
    a830_pm4_stream_t *stream,
    uint64_t g0_iova,
    uint32_t g0_dwords,
    uint64_t g1_iova,
    uint32_t g1_dwords) {
    if (g1_iova != 0ULL && g1_dwords > 0u) {
        const uint32_t pkt[6] = {
            a830_gen8_set_draw_state_0(g0_dwords, 0u,
                                       A830_CP_SET_DRAW_STATE_DIRTY |
                                       A830_CP_SET_DRAW_STATE_GMEM |
                                       A830_CP_SET_DRAW_STATE_SYSMEM),
            static_cast<uint32_t>(g0_iova & 0xFFFFFFFFULL),
            static_cast<uint32_t>(g0_iova >> 32u),
            a830_gen8_set_draw_state_0(g1_dwords, 1u,
                                       A830_CP_SET_DRAW_STATE_DIRTY |
                                       A830_CP_SET_DRAW_STATE_BINNING),
            static_cast<uint32_t>(g1_iova & 0xFFFFFFFFULL),
            static_cast<uint32_t>(g1_iova >> 32u),
        };
        return a830_pm4_emit_pkt7(stream, A830_CP_SET_DRAW_STATE, pkt, 6u);
    }
    const uint32_t pkt[6] = {
        a830_gen8_set_draw_state_0(g0_dwords, 0u,
                                   A830_CP_SET_DRAW_STATE_DIRTY |
                                   A830_CP_SET_DRAW_STATE_GMEM |
                                   A830_CP_SET_DRAW_STATE_SYSMEM |
                                   A830_CP_SET_DRAW_STATE_BINNING),
        static_cast<uint32_t>(g0_iova & 0xFFFFFFFFULL),
        static_cast<uint32_t>(g0_iova >> 32u),
        a830_gen8_set_draw_state_0(0u, 1u, A830_CP_SET_DRAW_STATE_DISABLE),
        0u,
        0u,
    };
    return a830_pm4_emit_pkt7(stream, A830_CP_SET_DRAW_STATE, pkt, 6u);
}

uint32_t a830_map_vertex_format_vfd_ex(uint32_t vfmt,
                                       bool *out_is_float,
                                       uint32_t *out_writemask,
                                       uint32_t *out_swap) {
    bool is_float = true;
    uint32_t wm = 0xFu;
    uint32_t swap = static_cast<uint32_t>(A830_SWAP_WZYX);
    uint32_t hw = static_cast<uint32_t>(A830_FMT6_NONE);
    switch (vfmt) {
        case A830_VTX_FMT_FLOAT:             wm = 0x1u; hw = static_cast<uint32_t>(A830_FMT6_32_FLOAT); break;
        case A830_VTX_FMT_FLOAT2:            wm = 0x3u; hw = static_cast<uint32_t>(A830_FMT6_32_32_FLOAT); break;
        case A830_VTX_FMT_FLOAT3:            wm = 0x7u; hw = static_cast<uint32_t>(A830_FMT6_32_32_32_FLOAT); break;
        case A830_VTX_FMT_FLOAT4:            wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_32_32_32_32_FLOAT); break;
        case A830_VTX_FMT_UCHAR4_NORM:       wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_8_8_8_8_UNORM); break;
        case A830_VTX_FMT_UCHAR4_NORM_BGRA:  wm = 0xFu; swap = static_cast<uint32_t>(A830_SWAP_WXYZ); hw = static_cast<uint32_t>(A830_FMT6_8_8_8_8_UNORM); break;
        case A830_VTX_FMT_HALF:              wm = 0x1u; hw = static_cast<uint32_t>(A830_FMT6_16_FLOAT); break;
        case A830_VTX_FMT_HALF2:             wm = 0x3u; hw = static_cast<uint32_t>(A830_FMT6_16_16_FLOAT); break;
        case A830_VTX_FMT_HALF3:             wm = 0x7u; hw = 0x5Au; /* FMT6_16_16_16_FLOAT */ break;
        case A830_VTX_FMT_HALF4:             wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_16_16_16_16_FLOAT); break;
        case A830_VTX_FMT_UCHAR:             is_float = false; wm = 0x1u; hw = static_cast<uint32_t>(A830_FMT6_8_UINT); break;
        case A830_VTX_FMT_UCHAR_NORM:        wm = 0x1u; hw = static_cast<uint32_t>(A830_FMT6_8_UNORM); break;
        case A830_VTX_FMT_UCHAR2:            is_float = false; wm = 0x3u; hw = static_cast<uint32_t>(A830_FMT6_8_8_UINT); break;
        case A830_VTX_FMT_UCHAR2_NORM:       wm = 0x3u; hw = static_cast<uint32_t>(A830_FMT6_8_8_UNORM); break;
        case A830_VTX_FMT_UCHAR3:            is_float = false; wm = 0x7u; hw = 0x23u; /* FMT6_8_8_8_UINT */ break;
        case A830_VTX_FMT_UCHAR3_NORM:       wm = 0x7u; hw = 0x21u; /* FMT6_8_8_8_UNORM */ break;
        case A830_VTX_FMT_UCHAR4:            is_float = false; wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_8_8_8_8_UINT); break;
        case A830_VTX_FMT_CHAR:              is_float = false; wm = 0x1u; hw = static_cast<uint32_t>(A830_FMT6_8_SINT); break;
        case A830_VTX_FMT_CHAR_NORM:         wm = 0x1u; hw = static_cast<uint32_t>(A830_FMT6_8_SNORM); break;
        case A830_VTX_FMT_CHAR2:             is_float = false; wm = 0x3u; hw = static_cast<uint32_t>(A830_FMT6_8_8_SINT); break;
        case A830_VTX_FMT_CHAR2_NORM:        wm = 0x3u; hw = static_cast<uint32_t>(A830_FMT6_8_8_SNORM); break;
        case A830_VTX_FMT_CHAR3:             is_float = false; wm = 0x7u; hw = 0x24u; /* FMT6_8_8_8_SINT */ break;
        case A830_VTX_FMT_CHAR3_NORM:        wm = 0x7u; hw = 0x22u; /* FMT6_8_8_8_SNORM */ break;
        case A830_VTX_FMT_CHAR4:             is_float = false; wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_8_8_8_8_SINT); break;
        case A830_VTX_FMT_CHAR4_NORM:        wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_8_8_8_8_SNORM); break;
        case A830_VTX_FMT_USHORT:            is_float = false; wm = 0x1u; hw = static_cast<uint32_t>(A830_FMT6_16_UINT); break;
        case A830_VTX_FMT_USHORT_NORM:       wm = 0x1u; hw = static_cast<uint32_t>(A830_FMT6_16_UNORM); break;
        case A830_VTX_FMT_USHORT2:           is_float = false; wm = 0x3u; hw = static_cast<uint32_t>(A830_FMT6_16_16_UINT); break;
        case A830_VTX_FMT_USHORT2_NORM:      wm = 0x3u; hw = static_cast<uint32_t>(A830_FMT6_16_16_UNORM); break;
        case A830_VTX_FMT_USHORT3:           is_float = false; wm = 0x7u; hw = 0x5Bu; /* FMT6_16_16_16_UINT */ break;
        case A830_VTX_FMT_USHORT3_NORM:      wm = 0x7u; hw = 0x58u; /* FMT6_16_16_16_UNORM */ break;
        case A830_VTX_FMT_USHORT4:           is_float = false; wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_16_16_16_16_UINT); break;
        case A830_VTX_FMT_USHORT4_NORM:      wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_16_16_16_16_UNORM); break;
        case A830_VTX_FMT_SHORT:             is_float = false; wm = 0x1u; hw = static_cast<uint32_t>(A830_FMT6_16_SINT); break;
        case A830_VTX_FMT_SHORT_NORM:        wm = 0x1u; hw = static_cast<uint32_t>(A830_FMT6_16_SNORM); break;
        case A830_VTX_FMT_SHORT2:            is_float = false; wm = 0x3u; hw = static_cast<uint32_t>(A830_FMT6_16_16_SINT); break;
        case A830_VTX_FMT_SHORT2_NORM:       wm = 0x3u; hw = static_cast<uint32_t>(A830_FMT6_16_16_SNORM); break;
        case A830_VTX_FMT_SHORT3:            is_float = false; wm = 0x7u; hw = 0x5Cu; /* FMT6_16_16_16_SINT */ break;
        case A830_VTX_FMT_SHORT3_NORM:       wm = 0x7u; hw = 0x59u; /* FMT6_16_16_16_SNORM */ break;
        case A830_VTX_FMT_SHORT4:            is_float = false; wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_16_16_16_16_SINT); break;
        case A830_VTX_FMT_SHORT4_NORM:       wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_16_16_16_16_SNORM); break;
        case A830_VTX_FMT_INT:               is_float = false; wm = 0x1u; hw = static_cast<uint32_t>(A830_FMT6_32_SINT); break;
        case A830_VTX_FMT_INT2:              is_float = false; wm = 0x3u; hw = static_cast<uint32_t>(A830_FMT6_32_32_SINT); break;
        case A830_VTX_FMT_INT3:              is_float = false; wm = 0x7u; hw = 0x73u; /* FMT6_32_32_32_SINT */ break;
        case A830_VTX_FMT_INT4:              is_float = false; wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_32_32_32_32_SINT); break;
        case A830_VTX_FMT_UINT:              is_float = false; wm = 0x1u; hw = static_cast<uint32_t>(A830_FMT6_32_UINT); break;
        case A830_VTX_FMT_UINT2:             is_float = false; wm = 0x3u; hw = static_cast<uint32_t>(A830_FMT6_32_32_UINT); break;
        case A830_VTX_FMT_UINT3:             is_float = false; wm = 0x7u; hw = 0x72u; /* FMT6_32_32_32_UINT */ break;
        case A830_VTX_FMT_UINT4:             is_float = false; wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_32_32_32_32_UINT); break;
        case A830_VTX_FMT_UINT1010102_NORM:  wm = 0xFu; hw = static_cast<uint32_t>(A830_FMT6_10_10_10_2_UNORM); break;
        case A830_VTX_FMT_INT1010102_NORM:   wm = 0xFu; hw = 0x39u; /* FMT6_10_10_10_2_SNORM */ break;
        default:                             wm = 0u;   hw = static_cast<uint32_t>(A830_FMT6_NONE); break;
    }
    if (out_is_float) *out_is_float = is_float;
    if (out_writemask) *out_writemask = wm;
    if (out_swap) *out_swap = swap;
    return hw;
}

uint32_t a830_map_vertex_format_vfd(uint32_t vfmt, bool *out_is_float) {
    return a830_map_vertex_format_vfd_ex(vfmt, out_is_float, nullptr, nullptr);
}

} // extern "C"
