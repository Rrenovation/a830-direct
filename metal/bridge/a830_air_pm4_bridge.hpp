// SPDX-License-Identifier: MIT
//
// a830_air_pm4_bridge.hpp -- Optional cold-path bridge converting nm_air shader
// reflection + linkage output into the A830Pm4BatchBuilder pipeline bundle.
// Isolated from a830_pm4_batch_builder.hpp so the PM4 command builder itself
// has ZERO compiler dependency.
#pragma once

#include "a830_pm4_batch_builder.hpp"
#include "air_to_nir/air_to_nir_cabi.h"

namespace a830::pm4 {

inline A830RenderPipelineBundle buildNmRenderPipelineBundle(
    uint64_t vsIova, const A830AirReflection &vs,
    uint64_t fsIova, const A830AirReflection *fs,
    const A830AirVsFsLinkage *linkage,
    uint32_t sampleCount,
    uint32_t colorCount,
    const A830RenderPipelineMrtState *mrtsIn) {
    A830RenderPipelineBundle out{};
    auto &pl   = out.pl;
    auto &mrt  = out.mrt;
    auto &link = out.link;
    auto &ext2 = out.ext2;

    pl.vs_va              = vsIova;
    pl.vs_constlen_vec4s  = vs.constlen_vec4s;
    pl.vs_instrlen        = vs.instrlen_blocks ? vs.instrlen_blocks : 1u;
    pl.vs_full_regs       = vs.full_reg_footprint;
    pl.vs_half_regs       = vs.half_reg_footprint;
    pl.vs_branchstack     = vs.branchstack;
    pl.vs_flags           = 0u; // Gen8 graphics uses wave-0 preamble
    pl.vfd_vertex_regid   = vs.vs_vertex_id_regid;
    pl.vfd_instance_regid = vs.vs_instance_id_regid;

    pl.fs_va              = fsIova;
    if (fs) {
        pl.fs_constlen_vec4s       = fs->constlen_vec4s;
        pl.fs_instrlen             = fs->instrlen_blocks ? fs->instrlen_blocks : 1u;
        pl.fs_full_regs            = fs->full_reg_footprint;
        pl.fs_half_regs            = fs->half_reg_footprint;
        pl.fs_branchstack          = fs->branchstack;
        pl.fs_flags                = ((fs->fs_mrt_half_mask & 1u) ? (1u << 2) : 0u) |
                                     ((fs->fb_fetch_mask & 0xFFu) << 8);
        pl.ps_ij_persp_pixel_regid = fs->fs_ij_regid[0];
        pl.ps_output_regid         = fs->fs_mrt_regid[0] & 0xFFu;
        pl.ps_sysval_regs          = fs->fs_sysval_regs_count;
    } else {
        pl.ps_ij_persp_pixel_regid = A830_AIR_INVALID_REGID;
        pl.ps_output_regid         = A830_AIR_INVALID_REGID;
    }

    if (linkage) {
        pl.vpc_stride     = linkage->stride_in_vpc;
        pl.pos_loc        = linkage->pos_loc;
        pl.psize_loc      = linkage->psize_loc;
        pl.num_nonpos_var = linkage->num_nonpos_var;
        pl.vs_out_count   = linkage->vs_out_count;
        for (uint32_t i = 0; i < 4u; ++i) {
            pl.vs_out_reg[i] = linkage->vs_out_reg[i];
            pl.vs_vpc_dst[i] = linkage->vs_vpc_dst[i];
        }
        link.sp_out_reg_count = linkage->sp_out_reg_count;
        link.sp_vpc_dst_count = linkage->sp_vpc_dst_count;
        link.layer_loc        = linkage->layer_loc;
        link.viewport_loc     = linkage->viewport_loc;
        link.primid_loc       = linkage->primid_loc;
        link.viewid_loc       = linkage->viewid_loc;
        std::memcpy(link.vs_out_reg,       linkage->vs_out_reg,       sizeof(link.vs_out_reg));
        std::memcpy(link.vs_vpc_dst,       linkage->vs_vpc_dst,       sizeof(link.vs_vpc_dst));
        std::memcpy(link.vpc_interp_mode,  linkage->vpc_interp_mode,  sizeof(link.vpc_interp_mode));
        std::memcpy(link.vpc_ps_repl_mode, linkage->vpc_ps_repl_mode, sizeof(link.vpc_ps_repl_mode));
        std::memcpy(link.varmask,          linkage->varmask,          sizeof(link.varmask));
        link.flags |= A830_LINK_FLAG_HAS_VARMASK;
        ext2.clip_mask       = linkage->clip_mask;
        ext2.clip_dist_03_loc = linkage->clip_dist_03_loc;
        ext2.clip_dist_47_loc = linkage->clip_dist_47_loc;
    } else {
        /* Defense-in-depth for VS-only (depth/stencil) PSOs when caller omits linkage:
         * export VS position at VPC loc 0 so VPC_VS_CNTL.POSITIONLOC is never 0xFF with
         * SP_VS_OUTPUT_REG(0) == 0 (which deadlocks Gen8 VPC + HLSQ + BR_SP). */
        const uint32_t posReg = vs.vs_pos_regid & 0xFFu;
        pl.psize_loc          = 0xFFu;
        link.layer_loc        = 0xFFu;
        link.viewport_loc     = 0xFFu;
        link.primid_loc       = 0xFFu;
        link.viewid_loc       = 0xFFu;
        ext2.clip_dist_03_loc = 0xFFu;
        ext2.clip_dist_47_loc = 0xFFu;
        if (posReg != A830_AIR_INVALID_REGID) {
            pl.pos_loc             = 0u;
            pl.vpc_stride          = 4u;
            pl.vs_out_count        = 1u;
            pl.vs_out_reg[0]       = posReg | (0xFu << 8u);
            pl.vs_vpc_dst[0]       = 0u;
            link.sp_out_reg_count  = 1u;
            link.sp_vpc_dst_count  = 1u;
            link.vs_out_reg[0]     = pl.vs_out_reg[0];
            link.vs_vpc_dst[0]     = 0u;
            link.flags            |= A830_LINK_FLAG_HAS_VARMASK;
        } else {
            pl.pos_loc             = 0xFFu;
        }
    }

    if (fs) {
        link.fs_fragcoord_compmask   = fs->fs_fragcoord_compmask;
        link.fs_face_regid           = fs->fs_face_regid;
        link.fs_sample_id_regid      = fs->fs_sample_id_regid;
        link.fs_sample_mask_in_regid = fs->fs_sample_mask_in_regid;
        link.fs_coord_xy_regid       = fs->fs_coord_xy_regid;
        link.fs_coord_zw_regid       = fs->fs_coord_zw_regid;
        link.fs_stencilref_regid     = fs->fs_stencilref_regid;
        for (uint32_t i = 0; i < 7u; ++i) link.fs_ij_regid[i] = fs->fs_ij_regid[i];
        if (fs->flags & A830_AIR_REFL_FRAG_FACE)      link.flags |= A830_LINK_FLAG_FRAG_FACE;
        if (fs->flags & A830_AIR_REFL_SAMPLE_SHADING) link.flags |= A830_LINK_FLAG_SAMPLE_SHADING;
        if (fs->flags & A830_AIR_REFL_NEED_PIXLOD)    link.flags |= A830_LINK_FLAG_NEED_PIXLOD;
        if (fs->flags & A830_AIR_REFL_NEED_FULL_QUAD) link.flags |= A830_LINK_FLAG_NEED_FULL_QUAD;
        if (fs->flags & A830_AIR_REFL_DUAL_SRC_BLEND) link.flags |= A830_LINK_FLAG_DUAL_SRC_BLEND;
        if (fs->flags & A830_AIR_REFL_NO_EARLYZ)      link.flags |= A830_LINK_FLAG_FORCE_LATE_Z;
        if (fs->flags & A830_AIR_REFL_HAS_KILL)       link.flags |= A830_LINK_FLAG_FS_HAS_KILL;
    } else {
        link.fs_face_regid           = A830_AIR_INVALID_REGID;
        link.fs_sample_id_regid      = A830_AIR_INVALID_REGID;
        link.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID;
        link.fs_coord_xy_regid       = A830_AIR_INVALID_REGID;
        link.fs_coord_zw_regid       = A830_AIR_INVALID_REGID;
        link.fs_stencilref_regid     = A830_AIR_INVALID_REGID;
        for (uint32_t i = 0; i < 7u; ++i) link.fs_ij_regid[i] = A830_AIR_INVALID_REGID;
    }

    pl.cull_mode        = A830_CB_CULL_NONE;
    pl.front_facing_cw  = 1u; // Metal default: MTLWindingClockwise
    pl.fill_mode        = 0u;
    pl.sample_count     = sampleCount ? sampleCount : 1u;
    pl.color_write_mask = 0xFu;
    pl.mrt0_format      = A830_CB_FMT_BGRA8_UNORM;

    mrt.mrt_count     = (colorCount > 8u) ? 8u : colorCount;
    mrt.fs_depth_regid = fs ? fs->fs_depth_regid : A830_AIR_INVALID_REGID;
    mrt.fs_smask_regid = fs ? fs->fs_smask_out_regid : A830_AIR_INVALID_REGID;
    for (uint32_t i = 0; i < mrt.mrt_count; ++i) {
        if (mrtsIn) {
            mrt.mrts[i] = mrtsIn[i];
        } else {
            mrt.mrts[i].pixel_format     = A830_CB_FMT_BGRA8_UNORM;
            mrt.mrts[i].color_write_mask = 0xFu;
        }
        if (fs) {
            mrt.mrts[i].ps_output_regid = static_cast<uint8_t>(fs->fs_mrt_regid[i] & 0xFFu);
            mrt.mrts[i].ps_output_half  = ((fs->fs_mrt_half_mask & (1u << i)) != 0u) ? 1u : 0u;
        } else {
            mrt.mrts[i].ps_output_regid = static_cast<uint8_t>(A830_AIR_INVALID_REGID);
        }
    }
    if (mrt.mrt_count > 0u) {
        pl.mrt0_format      = mrt.mrts[0].pixel_format;
        pl.color_write_mask = mrt.mrts[0].color_write_mask;
        pl.blend_enable     = mrt.mrts[0].blend_enable;
        pl.src_rgb_factor   = mrt.mrts[0].src_rgb_factor;
        pl.dst_rgb_factor   = mrt.mrts[0].dst_rgb_factor;
        pl.rgb_blend_op     = mrt.mrts[0].rgb_blend_op;
        pl.src_alpha_factor = mrt.mrts[0].src_alpha_factor;
        pl.dst_alpha_factor = mrt.mrts[0].dst_alpha_factor;
        pl.alpha_blend_op   = mrt.mrts[0].alpha_blend_op;
    }

    ext2.vs_driver_param_offset_vec4 = vs.vs_driver_param_offset_vec4;
    ext2.vs_driver_param_dwords      = vs.vs_driver_param_dwords;
    if (vs.flags & A830_AIR_REFL_WRITES_PSIZE) ext2.ext2_flags |= A830_EXT2_FLAG_HAS_PSIZE;
    // Wire Mesa ir3 constant-zero MRT aliased_components -> SP_PS_OUTPUT_CONST_MASK (ext2.reserved0).
    // Matches tu_shader.cc:2837-2871 and pm4_a830_cabi.cpp:2191-2210; without this, shaders writing
    // constant 0.0 to MRT channels either skip the MRT or emit uninitialized register values.
    if (fs && fs->outputs && fs->output_count > 0u) {
        uint32_t outConstMask = 0u;
        for (uint32_t oi = 0u; oi < fs->output_count; ++oi) {
            const auto &o = fs->outputs[oi];
            if (o.aliased_components != 0u && o.slot >= 4u /* FRAG_RESULT_DATA0 */ && o.location < 8u) {
                outConstMask |= ((o.aliased_components & 0xFu) << (o.location * 4u));
            }
        }
        ext2.reserved0 = outConstMask;
    }
    return out;
}
} // namespace a830::pm4
