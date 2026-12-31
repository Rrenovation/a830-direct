/* SPDX-License-Identifier: MIT */
/*
 * a830_ir3_mesa_bridge.h -- C11 bridge from A830Direct directly to static
 * Mesa `libnir.a` + `libfreedreno_ir3.a` (Adreno 830v2 / 0x44050001 ONLY).
 *
 * ZERO Mesa Gallium, ZERO Vulkan/Turnip, ZERO libLLVM.
 */
#ifndef A830_IR3_MESA_BRIDGE_H
#define A830_IR3_MESA_BRIDGE_H

#include "a830_ir3_backend.h"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct A830MesaIr3Context A830MesaIr3Context;

/* Extended A830v2 hardware launch metadata extracted directly from
 * `struct ir3_shader_variant` after static `ir3_compile_shader_nir()`. */
struct A830MesaIr3Program {
    struct A830Ir3CompiledShader base;       /* ISA bytes, instrlen, constlen, regs, spill */
    uint32_t                     local_size[3];
    uint32_t                     shared_size;
    uint32_t                     branchstack;
    uint32_t                     local_id_regid;
    uint32_t                     wg_id_regid;
    uint32_t                     linear_local_id_regid;
    uint32_t                     push_consts_base_vec4;
    uint32_t                     push_consts_dwords;
    uint8_t                      early_preamble;
    uint8_t                      mergedregs;
    uint8_t                      double_threadsize;
    uint8_t                      pvtmem_per_wave;
    char                        *disasm_text; /* Optional NUL-terminated ir3 disasm (heap owned) */
};

/* Create a static Adreno 830v2 (0x44050001 / Gen8) ir3 compiler context.
 * Returns NULL if chip_id != 0x44050001 or Mesa dev_info lacks A830. */
A830MesaIr3Context *a830_mesa_ir3_create(const struct A830Ir3CompilerConfig *cfg);

void a830_mesa_ir3_destroy(A830MesaIr3Context *ctx);

/* Return the resolved Mesa GPU name (e.g. "Adreno (TM) 830") and gen (8). */
const char *a830_mesa_ir3_gpu_name(const A830MesaIr3Context *ctx);
uint32_t    a830_mesa_ir3_gpu_gen(const A830MesaIr3Context *ctx);

/* Compile an already-constructed `nir_shader *` (opaque void * to avoid pulling
 * Mesa NIR headers into ObjC++/C++ callers that don't need them).
 * Ownership of `nir_shader_ptr` is transferred to Mesa ir3 (freed on exit). */
int32_t a830_mesa_ir3_compile_nir(A830MesaIr3Context *ctx,
                                  void *nir_shader_ptr,
                                  uint32_t push_consts_dwords,
                                  bool emit_disasm,
                                  struct A830MesaIr3Program *out);

void a830_mesa_ir3_free_program(struct A830MesaIr3Program *prog);

/* Built-in end-to-end smoke shader (constructed via real Mesa nir_builder):
 *   kernel void a830_smoke_fma(device const uint32_t *src [[buffer(0)]],
 *                              device       uint32_t *dst [[buffer(1)]],
 *                              uint32_t               tid [[thread_position_in_grid]])
 *   {
 *       dst[tid] = src[tid] * 3u + 0xA8300000u + tid;
 *   }
 *
 * Buffer 0 (src 64-bit IOVA) is passed in push const c0.xy (dwords 0..1).
 * Buffer 1 (dst 64-bit IOVA) is passed in push const c0.zw (dwords 2..3).
 * Buffer count (N elements)  is passed in push const c1.x  (dword 4).
 */
int32_t a830_mesa_ir3_compile_smoke_compute(A830MesaIr3Context *ctx,
                                            uint32_t local_size_x,
                                            bool emit_disasm,
                                            struct A830MesaIr3Program *out);

/* Built-in Adreno 830v2 GPU compute YCbCr (NV12 / P010) -> linear RGB converter.
 *   Workgroup size: 16x8x1 (128 threads, THREAD128).
 *   Push constants c0..c4 (20 dwords):
 *     c0.xy (0..1):   src_y_iova   (64-bit plane 0 VA, any 4B-aligned stride)
 *     c0.zw (2..3):   src_uv_iova  (64-bit plane 1 VA, any 4B-aligned stride)
 *     c1.xy (4..5):   dst_rgb_iova (64-bit output RGB VA, 64B/128B aligned)
 *     c1.zw (6..7):   width, height
 *     c2.xyzw (8..11): src_y_bpr, src_uv_bpr, dst_bpr, (uv_max_x | (uv_max_y << 16))
 *     c3.xyzw (12..15): float4(y_scale, y_bias, cb_bias, cr_bias)
 *     c4.xyzw (16..19): float4(r_from_cr, g_from_cb, g_from_cr, b_from_cb)
 *   !is_10bit: 8-bit 420v/420f -> BGRA8_UNORM (4 B/px)
 *    is_10bit: 10-bit x420/xf20/p010 -> RGBA16_UNORM (8 B/px)
 */
int32_t a830_mesa_ir3_compile_yuv_to_rgb_compute(A830MesaIr3Context *ctx,
                                                 bool is_10bit,
                                                 bool emit_disasm,
                                                 struct A830MesaIr3Program *out);

#ifdef __cplusplus
}
#endif

#endif /* A830_IR3_MESA_BRIDGE_H */
