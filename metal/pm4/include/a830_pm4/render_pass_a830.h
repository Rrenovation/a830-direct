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

#define A830_VSC_NUM_PIPES           UINT32_C(32)
#define A830_VSC_PAD                 UINT32_C(0x40)
#define A830_VSC_DRAW_STRM_PITCH     (UINT32_C(0x8000) + A830_VSC_PAD)   /* 32 KiB + 64 B */
#define A830_VSC_PRIM_STRM_PITCH     (UINT32_C(0x80000) + A830_VSC_PAD)  /* 512 KiB + 64 B */
#define A830_VSC_MAX_DRAW_STRM_PITCH (UINT32_C(0x40000) + A830_VSC_PAD)  /* 256 KiB + 64 B */
#define A830_VSC_MAX_PRIM_STRM_PITCH (UINT32_C(0x200000) + A830_VSC_PAD) /* 2 MiB + 64 B */

/* Serial-BR HW binning admission thresholds (single source of truth). */
#define A830_HW_BINNING_MIN_TILES UINT32_C(4)
#define A830_HW_BINNING_MIN_DRAWS UINT32_C(2)
#define A830_HW_BINNING_MIN_VERTS UINT32_C(1024)

typedef struct A830VscLayout {
    uint32_t draw_pitch;
    uint32_t prim_pitch;
    uint32_t pipe_cap; /* 16 or 32 */
    uint32_t prim_strm_offset;
    uint32_t draw_strm_offset;
    uint32_t size_buf_offset;
    uint32_t state_buf_offset;
    uint32_t draw_overflow_offset;
    uint32_t prim_overflow_offset;
    uint32_t total_bytes; /* 4 KiB page-aligned (_vscBo allocation size) */
} A830VscLayout;

static inline void a830_vsc_compute_layout_ex(uint32_t draw_pitch,
                                              uint32_t prim_pitch,
                                              uint32_t pipe_cap,
                                              A830VscLayout *out) {
    const uint32_t dp = draw_pitch ? draw_pitch : A830_VSC_DRAW_STRM_PITCH;
    const uint32_t pp = prim_pitch ? prim_pitch : A830_VSC_PRIM_STRM_PITCH;
    const uint32_t cap = (pipe_cap == 0u || pipe_cap > A830_VSC_NUM_PIPES)
                             ? A830_VSC_NUM_PIPES
                             : ((pipe_cap <= 16u) ? 16u : 32u);
    const uint32_t prim_sz = pp * cap;
    const uint32_t draw_sz = dp * cap;
    /* size_buf / state_buf stay fixed at 32 entries for CP_REG_TO_MEM(32) / CP_MEM_TO_OC_MEM(32). */
    const uint32_t sz_buf  = 4u * A830_VSC_NUM_PIPES;
    const uint32_t st_buf  = 4u * A830_VSC_NUM_PIPES;
    out->draw_pitch           = dp;
    out->prim_pitch           = pp;
    out->pipe_cap             = cap;
    out->prim_strm_offset     = 0u;
    out->draw_strm_offset     = prim_sz;
    out->size_buf_offset      = out->draw_strm_offset + draw_sz;
    out->state_buf_offset     = out->size_buf_offset + sz_buf;
    out->draw_overflow_offset = out->state_buf_offset + st_buf;
    out->prim_overflow_offset = out->draw_overflow_offset + 64u;
    out->total_bytes          = (out->prim_overflow_offset + 64u + 4095u) & ~4095u;
}

static inline void a830_vsc_compute_layout(A830VscLayout *out) {
    a830_vsc_compute_layout_ex(A830_VSC_DRAW_STRM_PITCH,
                               A830_VSC_PRIM_STRM_PITCH,
                               A830_VSC_NUM_PIPES,
                               out);
}

typedef struct A830VscConfig {
    uint32_t tile_w;
    uint32_t tile_h;
    uint32_t tiles_x;
    uint32_t tiles_y;
    uint32_t pipe_w;
    uint32_t pipe_h;
    uint32_t pipes_x;
    uint32_t pipes_y;
    uint32_t used_pipes;
    uint32_t pipe_config[A830_VSC_NUM_PIPES];
    uint32_t pipe_sizes[A830_VSC_NUM_PIPES];
} A830VscConfig;

typedef struct A830RpBinningInput {
    uint64_t vsc_bo_iova;
    uint32_t vsc_bo_size;
    uint32_t vsc_draw_pitch; /* 0 = A830_VSC_DRAW_STRM_PITCH */
    uint32_t vsc_prim_pitch; /* 0 = A830_VSC_PRIM_STRM_PITCH */
    uint32_t vsc_pipe_cap;   /* 0 = 32u (or 16u for <=16-pipe passes) */
    uint32_t total_verts;
    uint8_t  all_psos_binnable;
    uint8_t  disable_hw_binning;
    uint8_t  reserved[2];
} A830RpBinningInput;

/* 32-pipe VSC partition (Mesa 26.3.3 tu_util.cc:440-505). */
bool a830_vsc_plan_pipes(uint32_t tiles_x,
                         uint32_t tiles_y,
                         uint32_t tile_w,
                         uint32_t tile_h,
                         A830VscConfig *out);

typedef struct A830MidPassBarrierPatch {
    uint32_t word_off; /* Start word offset of the 8-dw fixed CP_NOP barrier slot. */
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
 * SYSMEM<->GMEM heuristics, and single-pass a830_pm4_plan_gmem_pass.
 * Caller may pass an uninitialized out_plan; all active fields are written here. */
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

/* Reserves a fixed 8-dword CP_NOP slot inside draw_cs for deferred GMEM/SYSMEM
 * mid-pass fb_fetch barrier patching (GMEM: 6 dw + 2-dw NOP, SYSMEM: 7 dw + 1-dw NOP). */
a830_status_t a830_rp_emit_patchable_fb_barrier_slot(
    a830_pm4_stream_t *draw_cs,
    uint32_t *out_word_off);

/* Patches GRAS_SC_CNTL.SINGLE_PRIM_MODE (GMEM=3, SYSMEM=1) and all 8-dw mid-pass
 * fb_fetch barrier slots in-place once use_gmem is resolved (fb_fetch slab VA is
 * written directly during draw recording — zero base_lo_off/load_lo_off backpatches). */
void a830_rp_patch_draw_cs(
    uint32_t *draw_cs_words,
    uint32_t draw_cs_word_count,
    uint8_t use_gmem,
    const uint32_t *sc_cntl_patch_offs,
    uint32_t sc_cntl_patch_count,
    const A830MidPassBarrierPatch *bar_patches,
    uint32_t bar_patch_count);

/* Stitches pre-pass sync, deferred SYSMEM settle, A2D D/S pre-clear sync,
 * optional Gen8 serial-BR HW-Binning pass + per-tile visibility culling,
 * GMEM multi-tile or SYSMEM rp_begin/CP_INDIRECT_BUFFER(draw_cs)/rp_end, and
 * trailing CP_SET_DRAW_STATE(DISABLE_ALL) directly into the CB's IB1 stream. */
A830EmitStatus a830_rp_stitch_ib1_with_draw_cs_ex(
    const A830DirectIb1Ops *ops,
    const A830RpPlanResult *plan,
    const A830RpPassMeta *meta,
    uint64_t draw_cs_iova,
    uint32_t draw_cs_words,
    uint32_t max_dwords_per_ib,
    const A830RpBinningInput *bin);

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
