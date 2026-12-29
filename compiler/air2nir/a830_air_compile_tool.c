/* SPDX-License-Identifier: MIT */
/*
 * a830_air_compile_tool.c -- Host/iOS CLI verifying zero-libLLVM Apple Metal
 * AIR bitcode -> real Mesa NIR -> pure static Mesa ir3 Adreno 830v2 Gen8 ISA.
 *
 * Usage: a830-air-compile <file.air|file.metallib> [entry_name]
 */
#include "a830_air_to_nir.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <file.air|file.metallib> [entry_name]\n", argv[0]);
        return 2;
    }

    FILE *fp = fopen(argv[1], "rb");
    if (!fp) {
        perror("fopen");
        return 1;
    }
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz <= 0 || fsz > (64L << 20)) {
        fclose(fp);
        fprintf(stderr, "invalid file size %ld\n", fsz);
        return 1;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf || fread(buf, 1, (size_t)fsz, fp) != (size_t)fsz) {
        fclose(fp);
        free(buf);
        fprintf(stderr, "fread failed\n");
        return 1;
    }
    fclose(fp);

    struct A830Ir3CompilerConfig cfg = a830_ir3_default_config();
    A830MesaIr3Context *ctx = a830_mesa_ir3_create(&cfg);
    if (!ctx) {
        free(buf);
        fprintf(stderr, "a830_mesa_ir3_create failed\n");
        return 1;
    }

    const char *entry = (argc >= 3) ? argv[2] : NULL;
    struct A830AirCompileResult res;
    int32_t rc = a830_air_compile_to_ir3(ctx, buf, (size_t)fsz, entry, 64u, 1u, 1u, true, &res);
    free(buf);

    if (rc != A830_IR3_OK) {
        fprintf(stderr, "FAIL: a830_air_compile_to_ir3 rc=%d\n", rc);
        a830_mesa_ir3_destroy(ctx);
        return 3;
    }

    printf("[a830-air-compile] PASS! GPU=%s gen=%u\n",
           a830_mesa_ir3_gpu_name(ctx), a830_mesa_ir3_gpu_gen(ctx));
    printf("  buf_mask=0x%x const_buf_mask=0x%x max_slot=%u\n",
           res.buffer_slot_mask, res.const_buf_mask, res.max_buffer_slot);
    printf("  isa=%uB instrlen=%u constlen=%u max_reg=%u max_half=%u branchstack=%u local_id=0x%02x wg_id=0x%02x\n",
           res.prog.base.isa_bytes, res.prog.base.instrlen_blocks, res.prog.base.constlen_vec4s,
           res.prog.base.max_full_reg, res.prog.base.max_half_reg, res.prog.branchstack,
           res.prog.local_id_regid, res.prog.wg_id_regid);
    if (res.prog.disasm_text) {
        printf("--- Adreno 830v2 Gen8 ir3 Disassembly (from Apple AIR, ZERO libLLVM) ---\n%s\n",
               res.prog.disasm_text);
    }

    a830_air_free_result(&res);
    a830_mesa_ir3_destroy(ctx);
    return 0;
}
