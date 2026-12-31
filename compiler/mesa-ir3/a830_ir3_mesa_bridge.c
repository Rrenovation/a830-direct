/* SPDX-License-Identifier: MIT */
/*
 * a830_ir3_mesa_bridge.c -- Direct static link to Mesa `libnir.a` +
 * `libfreedreno_ir3.a` targeting Qualcomm SM8750 Adreno 830v2 (0x44050001).
 *
 * Compiled ONLY against our pure static Mesa ir3 archive produced by
 * `scripts/build-mesa-ir3-ios.sh` (ZERO Gallium, ZERO Vulkan, ZERO libLLVM).
 */
#ifndef HAVE_FUNC_ATTRIBUTE_PACKED
#define HAVE_FUNC_ATTRIBUTE_PACKED 1
#endif
#ifndef HAVE_FUNC_ATTRIBUTE_UNUSED
#define HAVE_FUNC_ATTRIBUTE_UNUSED 1
#endif
#ifndef MESA_DEBUG
#define MESA_DEBUG 0
#endif
#ifndef UTIL_ARCH_LITTLE_ENDIAN
#define UTIL_ARCH_LITTLE_ENDIAN 1
#endif
#ifndef UTIL_ARCH_BIG_ENDIAN
#define UTIL_ARCH_BIG_ENDIAN 0
#endif
#ifndef HAVE_PTHREAD
#define HAVE_PTHREAD 1
#endif
#ifndef HAVE_TIMESPEC_GET
#define HAVE_TIMESPEC_GET 1
#endif
#ifndef HAVE_STRUCT_TIMESPEC
#define HAVE_STRUCT_TIMESPEC 1
#endif

#include "a830_ir3_mesa_bridge.h"

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "freedreno/common/freedreno_dev_info.h"
#include "freedreno/ir3/ir3_compiler.h"
#include "freedreno/ir3/ir3_nir.h"
#include "freedreno/ir3/ir3_shader.h"
#include "util/ralloc.h"

_Static_assert(sizeof(nir_instr_type) == 1,
               "Mesa libnir.a requires HAVE_FUNC_ATTRIBUTE_PACKED=1 so ENUM_PACKED matches 1-byte enum ABI");

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct A830MesaIr3Context {
    struct A830Ir3CompilerConfig cfg;
    struct fd_dev_id             dev_id;
    const struct fd_dev_info    *dev_info;
    const char                  *gpu_name;
    struct ir3_compiler         *compiler;
};

A830MesaIr3Context *a830_mesa_ir3_create(const struct A830Ir3CompilerConfig *cfg) {
    if (!a830_ir3_validate_config(cfg)) {
        return NULL;
    }

    A830MesaIr3Context *ctx = (A830MesaIr3Context *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        return NULL;
    }

    ctx->cfg = *cfg;
    ctx->dev_id.gpu_id = 0u;
    ctx->dev_id.chip_id = (uint64_t)A830_IR3_CHIP_ID_A830V2;

    const struct fd_dev_info *info = fd_dev_info_raw(&ctx->dev_id);
    if (!info) {
        /* Try full 64-bit SM8750 chip_id encoding as fallback */
        ctx->dev_id.chip_id = 0xffff44050001ULL;
        info = fd_dev_info_raw(&ctx->dev_id);
    }
    if (!info) {
        free(ctx);
        return NULL;
    }

    ctx->dev_info = info;
    const char *name = fd_dev_name(&ctx->dev_id);
    ctx->gpu_name = name ? name : "Adreno (TM) 830";

    struct ir3_compiler_options opts;
    memset(&opts, 0, sizeof(opts));
    opts.push_ubo_with_preamble = (cfg->enable_isam_const_promo != 0u);
    opts.disable_cache          = true; /* A830Direct uses its own Seatbelt PsoBakerSession */
    opts.bindless_fb_read_descriptor = -1;
    opts.bindless_fb_read_slot       = -1;
    opts.storage_16bit          = true;
    opts.storage_8bit           = true;
    opts.lower_base_vertex      = false;
    opts.shared_push_consts     = false;

    ctx->compiler = ir3_compiler_create(NULL, &ctx->dev_id, ctx->dev_info, &opts);
    if (!ctx->compiler) {
        free(ctx);
        return NULL;
    }
    return ctx;
}

void a830_mesa_ir3_destroy(A830MesaIr3Context *ctx) {
    if (!ctx) return;
    if (ctx->compiler) {
        ir3_compiler_destroy(ctx->compiler);
        ctx->compiler = NULL;
    }
    free(ctx);
}

const char *a830_mesa_ir3_gpu_name(const A830MesaIr3Context *ctx) {
    return ctx ? ctx->gpu_name : NULL;
}

uint32_t a830_mesa_ir3_gpu_gen(const A830MesaIr3Context *ctx) {
    return (ctx && ctx->compiler) ? (uint32_t)ctx->compiler->gen : 0u;
}

const struct nir_shader_compiler_options *
a830_mesa_ir3_nir_options(const A830MesaIr3Context *ctx) {
    return (ctx && ctx->compiler) ? &ctx->compiler->nir_options : NULL;
}

static uint32_t align_up_u32(uint32_t val, uint32_t align) {
    return (val + align - 1u) & ~(align - 1u);
}

static uint32_t map_mesa_stage(mesa_shader_stage st) {
    switch (st) {
    case MESA_SHADER_VERTEX:   return A830_IR3_STAGE_VERTEX;
    case MESA_SHADER_FRAGMENT: return A830_IR3_STAGE_FRAGMENT;
    case MESA_SHADER_COMPUTE:
    case MESA_SHADER_KERNEL:   return A830_IR3_STAGE_COMPUTE;
    default:                   return A830_IR3_STAGE_COMPUTE;
    }
}

int32_t a830_mesa_ir3_compile_nir(A830MesaIr3Context *ctx,
                                  void *nir_shader_ptr,
                                  uint32_t push_consts_dwords,
                                  bool emit_disasm,
                                  struct A830MesaIr3Program *out) {
    if (!ctx || !ctx->compiler || !nir_shader_ptr || !out) {
        return A830_IR3_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    nir_shader *nir = (nir_shader *)nir_shader_ptr;

    struct ir3_shader_options sopts;
    memset(&sopts, 0, sizeof(sopts));
    /* Adreno 830 has supports_double_threadsize = false (dual-wave dispatch uses 64-lane waves). */
    sopts.api_wavesize  = IR3_SINGLE_ONLY;
    sopts.real_wavesize = IR3_SINGLE_ONLY;
    sopts.push_consts_type =
        (push_consts_dwords > 0u) ? IR3_PUSH_CONSTS_PER_STAGE : IR3_PUSH_CONSTS_NONE;
    sopts.push_consts_base   = 0u;
    sopts.push_consts_dwords = push_consts_dwords;

    if (push_consts_dwords > 0u) {
        const uint32_t push_vec4s = (push_consts_dwords + 3u) / 4u;
        ir3_const_alloc(&sopts.const_allocs, IR3_CONST_ALLOC_PUSH_CONSTS, push_vec4s, 1u);
    }

    ir3_finalize_nir(ctx->compiler, &sopts.nir_options, nir);

    struct ir3_shader *shader = ir3_shader_from_nir(ctx->compiler, nir, &sopts);
    if (!shader) {
        ralloc_free(nir);
        return A830_IR3_ERR_COMPILE_FAILED;
    }

    struct ir3_shader_key key;
    memset(&key, 0, sizeof(key));

    struct ir3_shader_variant *v = ir3_shader_create_variant(shader, &key, emit_disasm);
    if (!v || !v->bin || v->info.size == 0u) {
        ir3_shader_destroy(shader);
        return A830_IR3_ERR_COMPILE_FAILED;
    }

    if (v->pvtmem_size > ctx->cfg.max_spill_bytes) {
        ralloc_free(v);
        ir3_shader_destroy(shader);
        return A830_IR3_ERR_SPILL_EXCEEDED;
    }

    const uint32_t aligned_isa = align_up_u32(v->info.size, A830_IR3_ISA_ALIGN_BYTES);
    uint8_t *isa_copy = (uint8_t *)calloc(1u, aligned_isa);
    if (!isa_copy) {
        ralloc_free(v);
        ir3_shader_destroy(shader);
        return A830_IR3_ERR_OOM;
    }
    memcpy(isa_copy, v->bin, v->info.size);

    out->base.chip_id          = A830_IR3_CHIP_ID_A830V2;
    out->base.stage            = map_mesa_stage(v->type);
    out->base.instrlen_blocks  = v->instrlen;
    out->base.constlen_vec4s   = v->constlen;
    out->base.max_full_reg     = (uint32_t)(v->info.max_reg >= 0 ? v->info.max_reg : 0);
    out->base.max_half_reg     = (uint32_t)(v->info.max_half_reg >= 0 ? v->info.max_half_reg : 0);
    out->base.spill_bytes      = v->pvtmem_size;
    out->base.isam_promoted_mask = 0u;
    out->base.uses_fb_fetch    = (v->type == MESA_SHADER_FRAGMENT && v->fs.uses_fbfetch_output) ? 1u : 0u;
    out->base.dgen_rast_mode   = 1u; /* Mandatory A830v2 kDgenRastLines */
    out->base.isa_bytes        = aligned_isa;
    out->base.isa_code         = isa_copy;

    out->local_size[0]         = v->local_size[0];
    out->local_size[1]         = v->local_size[1];
    out->local_size[2]         = v->local_size[2];
    out->shared_size           = v->shared_size;
    out->branchstack           = ir3_shader_branchstack_hw(v);
    out->local_id_regid        = ir3_find_sysval_regid(v, SYSTEM_VALUE_LOCAL_INVOCATION_ID);
    out->wg_id_regid           = ir3_find_sysval_regid(v, SYSTEM_VALUE_WORKGROUP_ID);
    out->linear_local_id_regid = ir3_find_sysval_regid(v, SYSTEM_VALUE_LOCAL_INVOCATION_INDEX);
    out->push_consts_base_vec4 = 0u;
    out->push_consts_dwords    = push_consts_dwords;
    out->early_preamble        = v->early_preamble ? 1u : 0u;
    out->mergedregs            = v->mergedregs ? 1u : 0u;
    out->double_threadsize     = v->info.double_threadsize ? 1u : 0u;
    out->pvtmem_per_wave       = v->pvtmem_per_wave ? 1u : 0u;

    if (emit_disasm) {
        if (v->disasm_info.disasm) {
            out->disasm_text = strdup(v->disasm_info.disasm);
        } else {
            char *buf = NULL;
            size_t sz = 0u;
            FILE *mem = open_memstream(&buf, &sz);
            if (mem) {
                ir3_shader_disasm(v, v->bin, mem);
                fclose(mem);
                out->disasm_text = buf;
            }
        }
    }

    ralloc_free(v);
    ir3_shader_destroy(shader);
    return A830_IR3_OK;
}

void a830_mesa_ir3_free_program(struct A830MesaIr3Program *prog) {
    if (!prog) return;
    free(prog->base.isa_code);
    free(prog->base.pm4_words);
    free(prog->disasm_text);
    memset(prog, 0, sizeof(*prog));
}

int32_t a830_mesa_ir3_compile_smoke_compute(A830MesaIr3Context *ctx,
                                            uint32_t local_size_x,
                                            bool emit_disasm,
                                            struct A830MesaIr3Program *out) {
    if (!ctx || !ctx->compiler || !out || local_size_x == 0u || local_size_x > 1024u) {
        return A830_IR3_ERR_INVALID_ARG;
    }

    nir_builder b = nir_builder_init_simple_shader(
        MESA_SHADER_COMPUTE,
        &ctx->compiler->nir_options,
        "a830_smoke_fma");

    b.shader->info.workgroup_size[0] = (uint16_t)local_size_x;
    b.shader->info.workgroup_size[1] = 1u;
    b.shader->info.workgroup_size[2] = 1u;

    /* Compute global invocation X = workgroup_id.x * local_size_x + local_invocation_id.x */
    nir_def *wg_id    = nir_channel(&b, nir_load_workgroup_id(&b), 0);
    nir_def *local_id = nir_channel(&b, nir_load_local_invocation_id(&b), 0);
    nir_def *gid      = nir_iadd(&b, nir_imul_imm(&b, wg_id, local_size_x), local_id);

    /* Load push constants from c0..c1:
     *   dwords 0..1: src 64-bit GPU IOVA
     *   dwords 2..3: dst 64-bit GPU IOVA
     *   dword  4:    element count N
     */
    nir_def *src_lo_hi = nir_load_const_ir3(&b, 2, 32, nir_imm_int(&b, 0), .base = 0);
    nir_def *dst_lo_hi = nir_load_const_ir3(&b, 2, 32, nir_imm_int(&b, 0), .base = 2);
    nir_def *count     = nir_load_const_ir3(&b, 1, 32, nir_imm_int(&b, 0), .base = 4);

    nir_def *in_bounds = nir_ult(&b, gid, count);
    nir_push_if(&b, in_bounds);
    {
        nir_def *byte_off = nir_u2u64(&b, nir_ishl_imm(&b, gid, 2));
        nir_def *src_base = nir_pack_64_2x32(&b, src_lo_hi);
        nir_def *dst_base = nir_pack_64_2x32(&b, dst_lo_hi);

        nir_def *src_addr = nir_iadd(&b, src_base, byte_off);
        nir_def *dst_addr = nir_iadd(&b, dst_base, byte_off);

        nir_def *val = nir_load_global(&b, 1, 32, src_addr, .align_mul = 4);
        nir_def *mul = nir_imul_imm(&b, val, 3u);
        nir_def *res = nir_iadd(&b, nir_iadd_imm(&b, mul, 0xA8300000u), gid);
        nir_store_global(&b, res, dst_addr, .write_mask = 0x1, .align_mul = 4);
    }
    nir_pop_if(&b, NULL);

    return a830_mesa_ir3_compile_nir(ctx, b.shader, 8u, emit_disasm, out);
}

int32_t a830_mesa_ir3_compile_yuv_to_rgb_compute(A830MesaIr3Context *ctx,
                                                 bool is_10bit,
                                                 bool emit_disasm,
                                                 struct A830MesaIr3Program *out) {
    if (!ctx || !ctx->compiler || !out) {
        return A830_IR3_ERR_INVALID_ARG;
    }

    nir_builder b = nir_builder_init_simple_shader(
        MESA_SHADER_COMPUTE,
        &ctx->compiler->nir_options,
        is_10bit ? "a830_yuv10_to_rgba16" : "a830_yuv8_to_bgra8");

    b.shader->info.workgroup_size[0] = 16u;
    b.shader->info.workgroup_size[1] = 8u;
    b.shader->info.workgroup_size[2] = 1u;

    nir_def *wg  = nir_load_workgroup_id(&b);
    nir_def *lid = nir_load_local_invocation_id(&b);
    nir_def *gx  = nir_iadd(&b, nir_ishl_imm(&b, nir_channel(&b, wg, 0), 4), nir_channel(&b, lid, 0));
    nir_def *gy  = nir_iadd(&b, nir_ishl_imm(&b, nir_channel(&b, wg, 1), 3), nir_channel(&b, lid, 1));

    /* Push constants c0..c4 (20 dwords):
     *   c0.xy:   src_y_iova
     *   c0.zw:   src_uv_iova
     *   c1.xy:   dst_rgb_iova
     *   c1.zw:   width, height
     *   c2.xyzw: src_y_bpr, src_uv_bpr, dst_bpr, uv_max_xy
     *   c3.xyzw: float4(y_scale, y_bias, cb_bias, cr_bias)
     *   c4.xyzw: float4(r_from_cr, g_from_cb, g_from_cr, b_from_cb)
     */
    nir_def *c0_y   = nir_load_const_ir3(&b, 2, 32, nir_imm_int(&b, 0), .base = 0);
    nir_def *c0_uv  = nir_load_const_ir3(&b, 2, 32, nir_imm_int(&b, 0), .base = 2);
    nir_def *c1_dst = nir_load_const_ir3(&b, 2, 32, nir_imm_int(&b, 0), .base = 4);
    nir_def *c1_wh  = nir_load_const_ir3(&b, 2, 32, nir_imm_int(&b, 0), .base = 6);
    nir_def *c2_str = nir_load_const_ir3(&b, 4, 32, nir_imm_int(&b, 0), .base = 8);
    nir_def *c3_yb  = nir_load_const_ir3(&b, 4, 32, nir_imm_int(&b, 0), .base = 12);
    nir_def *c4_mat = nir_load_const_ir3(&b, 4, 32, nir_imm_int(&b, 0), .base = 16);

    nir_def *width  = nir_channel(&b, c1_wh, 0);
    nir_def *height = nir_channel(&b, c1_wh, 1);

    nir_def *in_bounds = nir_iand(&b, nir_ult(&b, gx, width), nir_ult(&b, gy, height));
    nir_push_if(&b, in_bounds);
    {
        nir_def *src_y_base  = nir_pack_64_2x32(&b, c0_y);
        nir_def *src_uv_base = nir_pack_64_2x32(&b, c0_uv);
        nir_def *dst_base    = nir_pack_64_2x32(&b, c1_dst);

        nir_def *y_bpr     = nir_channel(&b, c2_str, 0);
        nir_def *uv_bpr    = nir_channel(&b, c2_str, 1);
        nir_def *dst_bpr   = nir_channel(&b, c2_str, 2);
        nir_def *uv_max_xy = nir_channel(&b, c2_str, 3);

        nir_def *uv_max_x = nir_iand_imm(&b, uv_max_xy, 0xFFFFu);
        nir_def *uv_max_y = nir_ushr_imm(&b, uv_max_xy, 16);
        nir_def *ux = nir_umin(&b, nir_ushr_imm(&b, gx, 1), uv_max_x);
        nir_def *uy = nir_umin(&b, nir_ushr_imm(&b, gy, 1), uv_max_y);

        nir_def *y_f = NULL;
        nir_def *cb_f = NULL;
        nir_def *cr_f = NULL;

        if (!is_10bit) {
            /* 8-bit NV12 ('420v'/'420f'): 32-bit aligned global loads + byte extract */
            nir_def *y_off    = nir_iadd(&b, nir_imul(&b, gy, y_bpr), gx);
            nir_def *y_al_off = nir_u2u64(&b, nir_iand_imm(&b, y_off, ~3u));
            nir_def *y_shift  = nir_ishl_imm(&b, nir_iand_imm(&b, y_off, 3u), 3);
            nir_def *y_word   = nir_load_global(&b, 1, 32, nir_iadd(&b, src_y_base, y_al_off), .align_mul = 4);
            nir_def *y_u8     = nir_iand_imm(&b, nir_ushr(&b, y_word, y_shift), 0xFFu);

            nir_def *uv_off    = nir_iadd(&b, nir_imul(&b, uy, uv_bpr), nir_ishl_imm(&b, ux, 1));
            nir_def *uv_al_off = nir_u2u64(&b, nir_iand_imm(&b, uv_off, ~3u));
            nir_def *uv_shift  = nir_ishl_imm(&b, nir_iand_imm(&b, uv_off, 2u), 3);
            nir_def *uv_word   = nir_load_global(&b, 1, 32, nir_iadd(&b, src_uv_base, uv_al_off), .align_mul = 4);
            nir_def *uv_pair   = nir_ushr(&b, uv_word, uv_shift);
            nir_def *cb_u8     = nir_iand_imm(&b, uv_pair, 0xFFu);
            nir_def *cr_u8     = nir_iand_imm(&b, nir_ushr_imm(&b, uv_pair, 8), 0xFFu);

            nir_def *inv255 = nir_imm_float(&b, 1.0f / 255.0f);
            y_f  = nir_fmul(&b, nir_u2f32(&b, y_u8),  inv255);
            cb_f = nir_fmul(&b, nir_u2f32(&b, cb_u8), inv255);
            cr_f = nir_fmul(&b, nir_u2f32(&b, cr_u8), inv255);
        } else {
            /* 10-bit P010 ('x420'/'xf20'/'p010'): uint16 samples in upper 10 bits */
            nir_def *y_off    = nir_iadd(&b, nir_imul(&b, gy, y_bpr), nir_ishl_imm(&b, gx, 1));
            nir_def *y_al_off = nir_u2u64(&b, nir_iand_imm(&b, y_off, ~3u));
            nir_def *y_shift  = nir_ishl_imm(&b, nir_iand_imm(&b, y_off, 2u), 3);
            nir_def *y_word   = nir_load_global(&b, 1, 32, nir_iadd(&b, src_y_base, y_al_off), .align_mul = 4);
            nir_def *y_u16    = nir_iand_imm(&b, nir_ushr(&b, y_word, y_shift), 0xFFFFu);

            nir_def *uv_off  = nir_u2u64(&b, nir_iadd(&b, nir_imul(&b, uy, uv_bpr), nir_ishl_imm(&b, ux, 2)));
            nir_def *uv_word = nir_load_global(&b, 1, 32, nir_iadd(&b, src_uv_base, uv_off), .align_mul = 4);
            nir_def *cb_u16  = nir_iand_imm(&b, uv_word, 0xFFFFu);
            nir_def *cr_u16  = nir_ushr_imm(&b, uv_word, 16);

            nir_def *inv65535 = nir_imm_float(&b, 1.0f / 65535.0f);
            y_f  = nir_fmul(&b, nir_u2f32(&b, y_u16),  inv65535);
            cb_f = nir_fmul(&b, nir_u2f32(&b, cb_u16), inv65535);
            cr_f = nir_fmul(&b, nir_u2f32(&b, cr_u16), inv65535);
        }

        nir_def *y_scale = nir_channel(&b, c3_yb, 0);
        nir_def *y_bias  = nir_channel(&b, c3_yb, 1);
        nir_def *cb_bias = nir_channel(&b, c3_yb, 2);
        nir_def *cr_bias = nir_channel(&b, c3_yb, 3);

        nir_def *r_cr = nir_channel(&b, c4_mat, 0);
        nir_def *g_cb = nir_channel(&b, c4_mat, 1);
        nir_def *g_cr = nir_channel(&b, c4_mat, 2);
        nir_def *b_cb = nir_channel(&b, c4_mat, 3);

        nir_def *yv  = nir_fmul(&b, nir_fsub(&b, y_f, y_bias), y_scale);
        nir_def *cbv = nir_fsub(&b, cb_f, cb_bias);
        nir_def *crv = nir_fsub(&b, cr_f, cr_bias);

        nir_def *rf = nir_fsat(&b, nir_fadd(&b, yv, nir_fmul(&b, r_cr, crv)));
        nir_def *gf = nir_fsat(&b, nir_fadd(&b, nir_fadd(&b, yv, nir_fmul(&b, g_cb, cbv)),
                                            nir_fmul(&b, g_cr, crv)));
        nir_def *bf = nir_fsat(&b, nir_fadd(&b, yv, nir_fmul(&b, b_cb, cbv)));

        if (!is_10bit) {
            /* Pack BGRA8_UNORM: B | (G << 8) | (R << 16) | (0xFF << 24) */
            nir_def *s255 = nir_imm_float(&b, 255.0f);
            nir_def *half = nir_imm_float(&b, 0.5f);
            nir_def *bu   = nir_f2u32(&b, nir_fadd(&b, nir_fmul(&b, bf, s255), half));
            nir_def *gu   = nir_f2u32(&b, nir_fadd(&b, nir_fmul(&b, gf, s255), half));
            nir_def *ru   = nir_f2u32(&b, nir_fadd(&b, nir_fmul(&b, rf, s255), half));
            nir_def *bgra = nir_ior(&b,
                                    nir_ior(&b, bu, nir_ishl_imm(&b, gu, 8)),
                                    nir_ior(&b, nir_ishl_imm(&b, ru, 16), nir_imm_int(&b, (int)0xFF000000u)));
            nir_def *dst_off = nir_u2u64(&b, nir_iadd(&b, nir_imul(&b, gy, dst_bpr), nir_ishl_imm(&b, gx, 2)));
            nir_store_global(&b, bgra, nir_iadd(&b, dst_base, dst_off), .write_mask = 0x1, .align_mul = 4);
        } else {
            /* Pack RGBA16_UNORM: uvec2(R | (G << 16), B | (0xFFFF << 16)) */
            nir_def *s65535 = nir_imm_float(&b, 65535.0f);
            nir_def *half   = nir_imm_float(&b, 0.5f);
            nir_def *ru     = nir_f2u32(&b, nir_fadd(&b, nir_fmul(&b, rf, s65535), half));
            nir_def *gu     = nir_f2u32(&b, nir_fadd(&b, nir_fmul(&b, gf, s65535), half));
            nir_def *bu     = nir_f2u32(&b, nir_fadd(&b, nir_fmul(&b, bf, s65535), half));
            nir_def *rg16   = nir_ior(&b, ru, nir_ishl_imm(&b, gu, 16));
            nir_def *ba16   = nir_ior(&b, bu, nir_imm_int(&b, (int)0xFFFF0000u));
            nir_def *rgba16 = nir_vec2(&b, rg16, ba16);
            nir_def *dst_off = nir_u2u64(&b, nir_iadd(&b, nir_imul(&b, gy, dst_bpr), nir_ishl_imm(&b, gx, 3)));
            nir_store_global(&b, rgba16, nir_iadd(&b, dst_base, dst_off), .write_mask = 0x3, .align_mul = 8);
        }
    }
    nir_pop_if(&b, NULL);

    return a830_mesa_ir3_compile_nir(ctx, b.shader, 20u, emit_disasm, out);
}
