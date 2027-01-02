/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Single source of truth for Adreno 830v2 direct-to-IB1 blit, surface/format
 * mapping, dirty-RT/UCHE barriers, and fence packet emission.
 * Zero ObjC, zero heap allocation; shared by BlitEncoder, TextureBacking, and CommandBuffer.
 */
#ifndef A830_PM4_BLIT_OPS_H
#define A830_PM4_BLIT_OPS_H

#include <stdbool.h>
#include <stdint.h>

#include "a830_pm4/a830_contract.h"
#include "a830_pm4/a830_pm4_encoder.h"
#include "a830_pm4/command_batch.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Direct-to-IB1 stream callbacks and live coherence state pointers.
 * All function and state pointers are guaranteed non-null by the owning encoder/CB. */
typedef struct A830DirectIb1Ops {
    void *ctx;
    a830_pm4_stream_t *(*ensure)(void *ctx, uint32_t min_dw);
    void (*commit)(void *ctx);
    uint8_t *ccu_color_dirty;
    uint8_t *ccu_depth_dirty;
    uint8_t *uche_dirty;
    uint8_t *in_compute_mode;
    uint8_t *sysmem_end_deferred;
} A830DirectIb1Ops;

/* Format / surface helpers (single source of truth). */
bool a830_map_nm_to_pixel_format(uint16_t a830_fmt, a830_pixel_format_t *out);
bool a830_resolve_b2t_format(uint16_t a830_fmt,
                             a830_pixel_format_t *out_pf,
                             uint32_t *out_bw,
                             uint32_t *out_bh,
                             uint32_t *out_block_bytes);
a830_pixel_format_t a830_alias_a2d_format(a830_pixel_format_t fmt);
bool a830_populate_surface_ubwc(uint16_t a830_fmt,
                                uint16_t layout,
                                a830_surface_desc_t *surf);
void a830_populate_surface_from_att(const A830RenderPassAttachmentDesc *att,
                                    uint32_t sample_count,
                                    a830_bo_t *out_bo,
                                    a830_surface_desc_t *out_surf);

/* Direct-to-IB1 coherence and blit emission primitives. */
A830EmitStatus a830_direct_settle_sysmem_end(const A830DirectIb1Ops *ops);
A830EmitStatus a830_blit_flush_uche_before_a2d(const A830DirectIb1Ops *ops);
A830EmitStatus a830_blit_emit_dirty_rt_barrier(const A830DirectIb1Ops *ops,
                                               uint8_t has_depth,
                                               uint8_t flush_uche);
A830EmitStatus a830_blit_emit_mem_copy(const A830DirectIb1Ops *ops,
                                       uint64_t src_va,
                                       uint64_t dst_va,
                                       uint64_t size_bytes);
A830EmitStatus a830_blit_emit_mem_fill(const A830DirectIb1Ops *ops,
                                       uint64_t dst_va,
                                       uint64_t size_bytes,
                                       uint8_t fill_byte);
A830EmitStatus a830_blit_emit_buf_tex(const A830DirectIb1Ops *ops,
                                      uint8_t is_b2t,
                                      const A830BufferTextureCopyPayload *cp);
A830EmitStatus a830_blit_emit_tex_copy_rot(const A830DirectIb1Ops *ops,
                                           uint64_t src_va,
                                           uint64_t dst_va,
                                           uint32_t src_x,
                                           uint32_t src_y,
                                           uint32_t src_w,
                                           uint32_t src_h,
                                           uint32_t dst_x,
                                           uint32_t dst_y,
                                           uint32_t dst_w,
                                           uint32_t dst_h,
                                           uint32_t copy_w,
                                           uint32_t copy_h,
                                           uint32_t src_stride,
                                           uint32_t dst_stride,
                                           uint16_t src_nm_fmt,
                                           uint16_t dst_nm_fmt,
                                           uint16_t src_layout,
                                           uint16_t dst_layout,
                                           uint32_t a2d_rot);
A830EmitStatus a830_blit_emit_clear_2d(const A830DirectIb1Ops *ops,
                                       uint64_t dst_va,
                                       uint32_t width,
                                       uint32_t height,
                                       uint32_t stride_bytes,
                                       uint16_t nm_fmt,
                                       uint16_t layout,
                                       const float clear_rgba[4]);
A830EmitStatus a830_blit_emit_mipgen(const A830DirectIb1Ops *ops,
                                     const A830MipmapGenPayload *mp);
A830EmitStatus a830_pm4_emit_fence_to_stream(const A830DirectIb1Ops *ops,
                                             uint8_t is_signal,
                                             uint64_t fence_va,
                                             uint64_t value,
                                             uint8_t mask32);

#ifdef __cplusplus
}
#endif

#endif /* A830_PM4_BLIT_OPS_H */
