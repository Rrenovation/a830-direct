/* SPDX-License-Identifier: MIT */
/*
 * a830_ir3_smoke_tool.c -- Standalone verification binary proving static
 * Mesa `libnir.a` + `libfreedreno_ir3.a` compiles real NIR shaders to genuine
 * Qualcomm SM8750 Adreno 830v2 (0x44050001 / Gen8) machine code with ZERO
 * Gallium, ZERO Vulkan, and ZERO libLLVM.
 */
#include "a830_ir3_mesa_bridge.h"

#include <stdio.h>
#include <stdlib.h>

int main(void) {
    struct A830Ir3CompilerConfig cfg = a830_ir3_default_config();
    A830MesaIr3Context *ctx = a830_mesa_ir3_create(&cfg);
    if (!ctx) {
        fprintf(stderr, "FAIL: a830_mesa_ir3_create() failed for chip 0x%08x\n", cfg.chip_id);
        return 1;
    }

    printf("[a830-ir3-smoke] GPU=%s gen=%u chip_id=0x%08x\n",
           a830_mesa_ir3_gpu_name(ctx),
           a830_mesa_ir3_gpu_gen(ctx),
           cfg.chip_id);

    if (a830_mesa_ir3_gpu_gen(ctx) != 8u) {
        fprintf(stderr, "FAIL: expected Gen8 (A8XX), got gen=%u\n", a830_mesa_ir3_gpu_gen(ctx));
        a830_mesa_ir3_destroy(ctx);
        return 2;
    }

    struct A830MesaIr3Program prog;
    int32_t rc = a830_mesa_ir3_compile_smoke_compute(ctx, 64u, true, &prog);
    if (rc != A830_IR3_OK) {
        fprintf(stderr, "FAIL: a830_mesa_ir3_compile_smoke_compute rc=%d\n", rc);
        a830_mesa_ir3_destroy(ctx);
        return 3;
    }

    printf("[a830-ir3-smoke] compiled a830_smoke_fma:\n");
    printf("  isa_bytes=%u instrlen_blocks=%u constlen_vec4s=%u\n",
           prog.base.isa_bytes, prog.base.instrlen_blocks, prog.base.constlen_vec4s);
    printf("  max_full_reg=%u max_half_reg=%u spill_bytes=%u branchstack=%u\n",
           prog.base.max_full_reg, prog.base.max_half_reg, prog.base.spill_bytes, prog.branchstack);
    printf("  local_id_regid=0x%02x wg_id_regid=0x%02x early_preamble=%u mergedregs=%u\n",
           prog.local_id_regid, prog.wg_id_regid, prog.early_preamble, prog.mergedregs);

    if (prog.disasm_text) {
        printf("--- Adreno 830v2 Gen8 ir3 Disassembly ---\n%s\n", prog.disasm_text);
    }

    a830_mesa_ir3_free_program(&prog);

    /* Verify built-in Gen8 GPU YCbCr->RGB compute shaders (8-bit NV12 & 10-bit P010) */
    for (int is10 = 0; is10 <= 1; ++is10) {
        struct A830MesaIr3Program yuvProg;
        rc = a830_mesa_ir3_compile_yuv_to_rgb_compute(ctx, is10 != 0, false, &yuvProg);
        if (rc != A830_IR3_OK || yuvProg.base.isa_bytes == 0u || yuvProg.base.spill_bytes != 0u) {
            fprintf(stderr, "FAIL: a830_mesa_ir3_compile_yuv_to_rgb_compute(10bit=%d) rc=%d isa=%u spill=%u\n",
                    is10, rc, yuvProg.base.isa_bytes, yuvProg.base.spill_bytes);
            a830_mesa_ir3_free_program(&yuvProg);
            a830_mesa_ir3_destroy(ctx);
            return 4 + is10;
        }
        printf("[a830-ir3-smoke] compiled yuv%s->rgb: isa=%uB instrlen=%u constlen=%u regs=%u/%u spill=%u lid=0x%02x wgid=0x%02x\n",
               is10 ? "10" : "8",
               yuvProg.base.isa_bytes, yuvProg.base.instrlen_blocks, yuvProg.base.constlen_vec4s,
               yuvProg.base.max_full_reg, yuvProg.base.max_half_reg, yuvProg.base.spill_bytes,
               yuvProg.local_id_regid, yuvProg.wg_id_regid);
        a830_mesa_ir3_free_program(&yuvProg);
    }

    a830_mesa_ir3_destroy(ctx);
    printf("[a830-ir3-smoke] PASS\n");
    return 0;
}
