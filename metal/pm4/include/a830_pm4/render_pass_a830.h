/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Single source of truth for Adreno 830v2 1-Pass Direct-to-IB render-pass
 * planning, sparse memoryless pruning, fb_fetch slab packing, draw_cs in-place
 * self-patching, and IB1 CP_INDIRECT_BUFFER(draw_cs) stitching.
 */
#ifndef A830_PM4_RENDER_PASS_A830_H
#define A830_PM4_RENDER_PASS_A830_H

#include <stdint.h>

#include "a830_pm4/a830_blit_ops.h"
#include "a830_pm4/a830_contract.h"
#include "a830_pm4/a830_pm4_encoder.h"
#include "a830_pm4/command_batch.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct A830FbFetchPatch {
    uint32_t base_lo_off; /* Word offset of SP_PS_TEXMEMOBJ_BASE low dword (or UINT32_MAX). */
    uint32_t load_lo_off; /* Word offset of CP_LOAD_STATE6_FRAG indirect low dword (or UINT32_MAX). */
    uint32_t sc_cntl_off; /* Word offset of GRAS_SC_CNTL value dword (or UINT32_MAX). */
} A830FbFetchPatch;

typedef struct A830MidPassBarrierPatch {
    uint32_t word_off; /* Start word offset of the 16-dw fixed CP_NOP barrier slot. */
} A830MidPassBarrierPatch;

typedef struct A830RpPassMeta {
    uint32_t pass_draws;
    uint32_t drawn_color_mask;
    uint32_t fb_fetch_mask;
    uint8_t  uses_fb_fetch;
    uint8_t  uses_blend;
    uint8_t  has_subpass_scissor;
    uint8_t  used_sds;
    uint8_t  has_prepass_rb_to_tpl1;
    uint8_t  prepass_rb_to_tpl1_depth;
    uint8_t  reserved[2];
    uint64_t cmd_words_upper; /* Optional upper bound; 0 defaults to pass_draws * 384. */
} A830RpPassMeta;

/* Holds planned pass descriptors and backing BO structs referenced by rp.
 * Keep at a stable address between a830_rp_build_and_plan and a830_rp_stitch_ib1_with_draw_cs. */
typedef struct A830RpPlanResult {
    A830RenderPassBeginPayload rp_pl;
    a830_render_pass_desc_t    rp;
    a830_gmem_plan_t           gplan;
    a830_bo_t                  cbo[A830_MAX_COLOR_RTS];
    a830_bo_t                  rbo[A830_MAX_COLOR_RTS];
    a830_bo_t                  dbo;
    a830_bo_t                  sbo;
    uint8_t                    use_gmem;
    uint8_t                    uses_fb_fetch;
    uint8_t                    defer_sysmem_end;
    uint8_t                    msaa_sysmem_clear;
    uint8_t                    has_memoryless;
    uint8_t                    has_resolve;
    uint8_t                    reserved[2];
    uint32_t                   num_tiles;
    uint32_t                   est_ib1_dwords;
} A830RpPlanResult;

/* Attachment mapping, 6-condition sparse memoryless pruning, 16x4 alignment check,
 * SYSMEM<->GMEM heuristics, and a830_pm4_plan_gmem_pass. */
A830EmitStatus a830_rp_build_and_plan(
    const A830RenderPassBeginPayload *in_rp_pl,
    const A830RenderPassAttachmentDesc *resolves,
    uint32_t resolve_count,
    const A830RenderPassAttachmentDesc *sep_stencil,
    const A830RpPassMeta *meta,
    uint32_t max_dwords_per_ib,
    A830RpPlanResult *out_plan);

/* Packs the 512B (8 x 16 dw) framebuffer-fetch texture descriptor slab.
 * Unused slots mirror the first valid RT descriptor. */
A830EmitStatus a830_rp_build_fbfetch_slab(
    const A830RpPlanResult *plan,
    uint32_t out_slab_dw[8 * 16],
    uint32_t *out_valid_mask);

/* Reserves a fixed 16-dword CP_NOP slot inside draw_cs for deferred GMEM/SYSMEM
 * mid-pass fb_fetch barrier patching. */
a830_status_t a830_rp_emit_patchable_fb_barrier_slot(
    a830_pm4_stream_t *draw_cs,
    uint32_t *out_word_off);

/* Patches fb_fetch descriptor VAs, GRAS_SC_CNTL.SINGLE_PRIM_MODE (GMEM=3, SYSMEM=1),
 * and all 16-dw mid-pass fb_fetch barrier slots in-place once use_gmem is resolved. */
void a830_rp_patch_draw_cs(
    uint32_t *draw_cs_words,
    uint32_t draw_cs_word_count,
    uint8_t use_gmem,
    uint64_t fb_slab_iova,
    const A830FbFetchPatch *fb_patches,
    uint32_t fb_patch_count,
    const A830MidPassBarrierPatch *bar_patches,
    uint32_t bar_patch_count);

/* Stitches pre-pass sync, deferred SYSMEM settle, A2D D/S pre-clear sync,
 * GMEM multi-tile or SYSMEM rp_begin/CP_INDIRECT_BUFFER(draw_cs)/rp_end, and
 * trailing CP_SET_DRAW_STATE(DISABLE_ALL) directly into the CB's IB1 stream. */
A830EmitStatus a830_rp_stitch_ib1_with_draw_cs(
    const A830DirectIb1Ops *ops,
    const A830RpPlanResult *plan,
    const A830RpPassMeta *meta,
    uint64_t draw_cs_iova,
    uint32_t draw_cs_words,
    uint32_t max_dwords_per_ib);

#ifdef __cplusplus
}
#endif

#endif /* A830_PM4_RENDER_PASS_A830_H */
