/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Single source of truth for Adreno 830v2 PSO shader metadata unpacking,
 * CP_SET_DRAW_STATE (SDS) immutable register baking, and VFD vertex format mapping.
 */
#ifndef A830_PM4_PSO_SDS_A830_H
#define A830_PM4_PSO_SDS_A830_H

#include <stdbool.h>
#include <stdint.h>

#include "a830_pm4/a830_contract.h"
#include "a830_pm4/a830_pm4_encoder.h"
#include "a830_pm4/command_batch.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Unpacks the A830RenderPipelinePayload quartet into ir3 shader headers and the
 * compact read-only a830_pso_draw_template_t (single source of truth). */
void a830_pso_fill_draw_template(
    const A830RenderPipelinePayload *pl,
    const A830RenderPipelineMrtExtPayload *mrt_ext,
    const A830RenderPipelineLinkageExtPayload *link_ext,
    const A830RenderPipelineExt2Payload *ext2,
    a830_ir3_shader_t *out_vs,
    a830_ir3_shader_t *out_fs,
    a830_pso_draw_template_t *out_pso);

/* Thin wrapper populating legacy a830_pm4_cabi_draw_state_t via a830_pso_fill_draw_template. */
void a830_pso_fill_shaders_and_draw_state(
    const A830RenderPipelinePayload *pl,
    const A830RenderPipelineMrtExtPayload *mrt_ext,
    const A830RenderPipelineLinkageExtPayload *link_ext,
    const A830RenderPipelineExt2Payload *ext2,
    a830_ir3_shader_t *out_vs,
    a830_ir3_shader_t *out_fs,
    a830_pm4_cabi_draw_state_t *out_state);

/* Applies optional FS initial texture prefetch metadata (reusing A830FsPrefetchPayload
 * without altering the 64-byte A830RenderPipelineExt2Payload ABI). */
A830EmitStatus a830_pso_apply_fs_prefetch(
    a830_ir3_shader_t *fs,
    a830_pso_draw_template_t *pso,
    const A830FsPrefetchPayload *pf);

/* Per-PSO full VS VFD destination mapping baked into Group 0 (GMEM|SYSMEM) SDS
 * (aligned with Mesa tu6_emit_vfd_dest so draw_cs VFD dirty updates never clobber Group 1). */
typedef struct A830VfdDestPayload {
    uint32_t count;          /* 0..32; 1:1 with draw_cs VFD_FETCH_INSTR_INSTR(0..count-1) */
    uint32_t dest_cntl[32];  /* (compmask & 0xF) | (regid << 4) */
} A830VfdDestPayload;

/* Bakes the full immutable PSO register block (SP VS/FS shaders + PVT_MEM +
 * VPC/SP/PC/GRAS/RB linkage + SP_PS_INITIAL_TEX prefetch + MRT output mapping +
 * optional VFD_DEST_CNTL_INSTR / PC_VS_INPUT_CNTL / VFD_CNTL_1..6) for
 * CP_SET_DRAW_STATE group 0. */
A830EmitStatus a830_pm4_compile_pso_draw_state_ex(
    const A830RenderPipelinePayload *pl,
    const A830RenderPipelineMrtExtPayload *mrt_ext,
    const A830RenderPipelineLinkageExtPayload *link_ext,
    const A830RenderPipelineExt2Payload *ext2,
    const A830FsPrefetchPayload *pf,
    const A830VfdDestPayload *vfd_dest,
    uint32_t *out_words,
    uint32_t out_capacity_words,
    uint32_t *out_word_count);

A830EmitStatus a830_pm4_compile_pso_draw_state(
    const A830RenderPipelinePayload *pl,
    const A830RenderPipelineMrtExtPayload *mrt_ext,
    const A830RenderPipelineLinkageExtPayload *link_ext,
    const A830RenderPipelineExt2Payload *ext2,
    uint32_t *out_words,
    uint32_t out_capacity_words,
    uint32_t *out_word_count);

/* Group 1 (BINNING) VS SDS payload compiled from A830AirReflection::bs_*. */
typedef struct A830BinningVsPayload {
    uint64_t bs_va;
    uint32_t bs_instrlen;
    uint32_t bs_constlen_vec4s;
    uint32_t bs_full_regs;
    uint32_t bs_half_regs;
    uint32_t bs_branchstack;
    uint32_t bs_flags; /* bit 0=early_preamble, bit 1=merged_regs, bit 2=pvtmem_per_wave, bit 4=matches_vs_vfd */
    uint32_t bs_pvtmem_size_per_item;
    uint32_t bs_pvtmem_total_size;
    uint64_t bs_pvtmem_va;
    uint32_t bs_vtx_regid;
    uint32_t bs_inst_regid;
    uint32_t bs_vs_out_count;
    uint32_t bs_sp_out_reg_count;
    uint32_t bs_sp_vpc_dst_count;
    uint32_t bs_vs_out_reg[4];
    uint32_t bs_vs_vpc_dst[2];
    uint32_t bs_vpc_stride;
    uint32_t bs_pos_loc;
    uint32_t bs_psize_loc;
    uint32_t bs_clip_mask;
    uint32_t bs_clip_dist_03_loc;
    uint32_t bs_clip_dist_47_loc;
    uint32_t bs_layer_loc;
    uint32_t bs_viewport_loc;
    uint32_t bs_vfd_dest_count;    /* 1:1 with draw_cs VFD_DEST_CNTL_INSTR(0..N-1), max 32 */
    uint32_t bs_vfd_dest_cntl[32]; /* (compmask & 0xF) | (regid << 4); pruned = 0xFC0 */
} A830BinningVsPayload;

/* Compiles Group 1 (BINNING) VS_BINNING SDS register block (SP_VS_* + FS disabled +
 * minimal VPC + VFD_DEST_CNTL_INSTR + PC_VS_INPUT_CNTL + VFD_CNTL_1). Caller may place
 * it immediately after Group 0 in _pm4Bo. */
A830EmitStatus a830_pm4_compile_binning_vs_sds(
    const A830BinningVsPayload *bs,
    uint32_t *out_words,
    uint32_t out_capacity_words,
    uint32_t *out_word_count);

/* Emits single 6-dw CP_SET_DRAW_STATE binding Group 0 (GMEM|SYSMEM) + Group 1 (BINNING).
 * When g1 == 0, binds Group 0 (GMEM|SYSMEM|BINNING) and explicitly disables Group 1. */
a830_status_t a830_pm4_emit_dual_sds_packet(
    a830_pm4_stream_t *stream,
    uint64_t g0_iova,
    uint32_t g0_dwords,
    uint64_t g1_iova,
    uint32_t g1_dwords);

/* Maps A830_VTX_FMT_* to A8XX VFD hardware format (FMT6_*). */
uint32_t a830_map_vertex_format_vfd(uint32_t vfmt, bool *out_is_float);

/* Extended VFD mapping also returning component writemask and swap order. */
uint32_t a830_map_vertex_format_vfd_ex(uint32_t vfmt,
                                       bool *out_is_float,
                                       uint32_t *out_writemask,
                                       uint32_t *out_swap);

#ifdef __cplusplus
}
#endif

#endif /* A830_PM4_PSO_SDS_A830_H */
