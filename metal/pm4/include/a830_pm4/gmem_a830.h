/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 830 (0x44050001) GMEM tile planner & surface helpers (12 MiB GMEM / 0x9CC000 usable). */
#ifndef A830_PM4_GMEM_A830_H
#define A830_PM4_GMEM_A830_H

#include <stdint.h>

#include "a830_pm4/command_batch.h"
#include "a830_pm4/resource_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

#define A830_PM4_GMEM_TOTAL_BYTES        UINT32_C(0x00C00000) /* 12 MiB */
#define A830_PM4_GMEM_USABLE_BYTES       UINT32_C(0x009CC000) /* 0x9CC000 */
#define A830_PM4_GMEM_COLOR_CCU_OFFSET   UINT32_C(0x009D8000)
#define A830_PM4_GMEM_DEPTH_CCU_OFFSET   UINT32_C(0x009CC000)
#define A830_PM4_GMEM_OFFSET_ALIGN       UINT32_C(16384)
#define A830_PM4_GMEM_TILE_ALIGN_W       UINT32_C(32)
#define A830_PM4_GMEM_TILE_ALIGN_H       UINT32_C(16)
#define A830_PM4_GMEM_RESOLVE_ALIGN_W    UINT32_C(16)
#define A830_PM4_GMEM_RESOLVE_ALIGN_H    UINT32_C(4)

#define A830_VSC_MAX_PIPES           UINT32_C(32)

typedef struct A830VscPlan {
    uint32_t pipe_w;
    uint32_t pipe_h;
    uint32_t pipe_count_x;
    uint32_t pipe_count_y;
    uint32_t used_pipes;
    uint32_t prim_strm_pitch;
    uint32_t draw_strm_pitch;
    uint32_t prim_offset;
    uint32_t draw_offset;
    uint32_t size_offset;
    uint32_t pipe_config[A830_VSC_MAX_PIPES];
    uint32_t pipe_sizes[A830_VSC_MAX_PIPES];
} A830VscPlan;

typedef struct A830GmemTilePlan {
    uint32_t bin_w;
    uint32_t bin_h;
    uint32_t tile_count_x;
    uint32_t tile_count_y;
    uint32_t total_tiles;
    uint32_t color0_gmem_offset;
    uint32_t depth_gmem_offset;
    uint32_t stencil_gmem_offset;
    uint32_t gmem_bytes_used;
    uint32_t color0_cpp;
    uint32_t depth_cpp;
    uint32_t resolve_w_aligned;
    uint32_t resolve_h_aligned;
    uint32_t color_count;
    uint32_t color_gmem_offset[8];
    uint32_t color_cpp[8];
} A830GmemTilePlan;

int a830_gmem_blit_can_resolve(uint16_t pixel_format);
A830EmitStatus a830_plan_gmem_tiles(const A830RenderPassBeginPayload *rp,
                                     A830GmemTilePlan *out_plan);
A830EmitStatus a830_plan_gmem_tiles_ex(const A830RenderPassBeginPayload *rp,
                                        const A830RenderPassAttachmentDesc *resolve_color0,
                                        A830GmemTilePlan *out_plan);
A830EmitStatus a830_plan_gmem_tiles_mrt(const A830RenderPassBeginPayload *rp,
                                         const A830RenderPassAttachmentDesc *resolve_colors,
                                         uint32_t resolve_mask,
                                         A830GmemTilePlan *out_plan);
A830EmitStatus a830_plan_gmem_tiles_mrt_for_chip(uint32_t chip_id,
                                                  const A830RenderPassBeginPayload *rp,
                                                  const A830RenderPassAttachmentDesc *resolve_colors,
                                                  uint32_t resolve_mask,
                                                  A830GmemTilePlan *out_plan);
A830EmitStatus a830_plan_gmem_tiles_mrt_for_chip_ex(uint32_t chip_id,
                                                     const A830RenderPassBeginPayload *rp,
                                                     const A830RenderPassAttachmentDesc *resolve_colors,
                                                     uint32_t resolve_mask,
                                                     const A830RenderPassAttachmentDesc *sep_stencil,
                                                     A830GmemTilePlan *out_plan);
int a830_gmem_color_store_uses_cp_blit(const A830RenderPassAttachmentDesc *att,
                                          uint32_t sample_count,
                                          uint32_t render_w,
                                          uint32_t render_h);

#ifdef __cplusplus
}
#endif

#endif /* A830_PM4_GMEM_A830_H */
