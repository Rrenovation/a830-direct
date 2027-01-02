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

/* Bakes the full immutable PSO register block (SP VS/FS shaders + PVT_MEM +
 * VPC/SP/PC/GRAS/RB linkage + SP_PS_INITIAL_TEX prefetch + MRT output mapping)
 * for CP_SET_DRAW_STATE group 0. */
A830EmitStatus a830_pm4_compile_pso_draw_state_ex(
    const A830RenderPipelinePayload *pl,
    const A830RenderPipelineMrtExtPayload *mrt_ext,
    const A830RenderPipelineLinkageExtPayload *link_ext,
    const A830RenderPipelineExt2Payload *ext2,
    const A830FsPrefetchPayload *pf,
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
