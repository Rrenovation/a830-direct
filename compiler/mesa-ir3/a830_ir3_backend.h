/* SPDX-License-Identifier: MIT */
/*
 * a830_ir3_backend.h -- Pure C11 static compiler boundary between A830Direct
 * and static Mesa `libnir.a` + `libfreedreno_ir3.a`.
 *
 * Design invariants:
 *   - ZERO Mesa Gallium (`fd6` / `pipe_context`), ZERO Vulkan (`Turnip`),
 *     ZERO `libLLVM`, ZERO dynamic dylib dependencies.
 *   - Dedicated to Qualcomm SM8750 Adreno 830v2 (0x44050001 / Gen8.0.1).
 *   - Exposes A830 performance knobs natively:
 *       * `device const` read-only buffer -> `isam` texture-cache promotion
 *       * Sparse register spill budgeting
 *       * Mandatory 32768 degenerate triangle erratum flag
 */
#ifndef A830_IR3_BACKEND_H
#define A830_IR3_BACKEND_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#define A830_IR3_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define A830_IR3_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

#define A830_IR3_ABI_VERSION          1u
#define A830_IR3_CHIP_ID_A830V2       0x44050001u
#define A830_IR3_ISA_ALIGN_BYTES      64u
#define A830_IR3_MAX_PM4_STATE_DWORDS 256u
#define A830_IR3_MAX_WAVE_SIZE        128u

enum A830Ir3Stage {
    A830_IR3_STAGE_VERTEX   = 0u,
    A830_IR3_STAGE_FRAGMENT = 1u,
    A830_IR3_STAGE_COMPUTE  = 2u,
};

enum A830Ir3Status {
    A830_IR3_OK                 = 0,
    A830_IR3_ERR_INVALID_ARG    = -1,
    A830_IR3_ERR_UNSUPPORTED    = -2,
    A830_IR3_ERR_COMPILE_FAILED = -3,
    A830_IR3_ERR_SPILL_EXCEEDED = -4,
    A830_IR3_ERR_ERRATUM_VIOL   = -5,
    A830_IR3_ERR_OOM            = -6,
};

/* Immutable A830v2 compiler options (passed once when creating static ir3_compiler). */
struct A830Ir3CompilerConfig {
    uint32_t abi_version;               /* Must be A830_IR3_ABI_VERSION */
    uint32_t chip_id;                   /* Must be A830_IR3_CHIP_ID_A830V2 */
    uint32_t preferred_wave_size;       /* 64 or 128 */
    uint32_t max_const_vec4s;           /* A830 constant file cap (default 512) */
    uint32_t max_spill_bytes;           /* Hard fail-fast cap on per-lane scratch spill */
    uint32_t enable_isam_const_promo;   /* 1 = promote read-only device const to isam */
    uint32_t enable_sparse_spill;       /* 1 = sparse register spill packing */
    uint32_t enforce_dgen_lines_quirk;  /* Must be 1 on A830v2 */
};
A830_IR3_STATIC_ASSERT(sizeof(struct A830Ir3CompilerConfig) == 32, "A830Ir3CompilerConfig size");

/* Single shader compilation request from air2nir -> static ir3 backend. */
struct A830Ir3ShaderRequest {
    uint32_t       stage;               /* enum A830Ir3Stage */
    uint32_t       is_triangle_pipe;    /* 1 for triangle render PSO */
    uint32_t       uses_fb_fetch;       /* 1 if shader reads color attachment */
    uint32_t       const_buf_mask;      /* Bitmask of `device const` slots (isam candidates) */
    uint32_t       blend_state_hash;    /* Pipeline blend/MRT key */
    uint32_t       pixel_format;        /* 0=BGRA8, 1=BGR10A2, 2=RGBA16F */
    const uint8_t *nir_or_air_bytes;    /* Serialized NIR or raw AIR bitcode */
    uint32_t       nir_or_air_len;
    uint32_t       reserved;
};

/* Compiled A830v2 machine code + pre-baked static Gen8 PM4 state block. */
struct A830Ir3CompiledShader {
    uint32_t  chip_id;                  /* Must equal A830_IR3_CHIP_ID_A830V2 */
    uint32_t  stage;                    /* enum A830Ir3Stage */
    uint32_t  instrlen_blocks;          /* In 128-byte (4-instruction) hardware units */
    uint32_t  constlen_vec4s;           /* Consumed constant vec4 registers */
    uint32_t  max_full_reg;             /* Highest R0..R47 full reg used */
    uint32_t  max_half_reg;             /* Highest HR0..HR47 half reg used */
    uint32_t  spill_bytes;              /* Per-lane scratch spill bytes */
    uint32_t  isam_promoted_mask;       /* Actual `device const` slots promoted to isam */
    uint32_t  uses_fb_fetch;            /* Confirmed FB-fetch flag (triggers CCHE barrier) */
    uint32_t  dgen_rast_mode;           /* Must be 1 (LINES) for triangle pipelines! */
    uint32_t  pm4_dwords;               /* Pre-baked static Gen8 PM4 register block len */
    uint32_t  isa_bytes;                /* Must be > 0 and 64-byte aligned */
    uint32_t *pm4_words;                /* Owned by backend; released via free_shader */
    uint8_t  *isa_code;                 /* Owned by backend; released via free_shader */
};

/* Pure C vtable allowing zero-overhead static linking of real `libfreedreno_ir3.a`
 * on arm64e or deterministic host mock backend under Linux ASan/UBSan. */
struct A830Ir3CompilerVtable {
    void *ctx;
    int32_t (*compile)(void *ctx,
                       const struct A830Ir3CompilerConfig *cfg,
                       const struct A830Ir3ShaderRequest *req,
                       struct A830Ir3CompiledShader *out);
    void (*free_shader)(void *ctx, struct A830Ir3CompiledShader *shader);
};

static inline struct A830Ir3CompilerConfig a830_ir3_default_config(void) {
    struct A830Ir3CompilerConfig c;
    c.abi_version              = A830_IR3_ABI_VERSION;
    c.chip_id                  = A830_IR3_CHIP_ID_A830V2;
    c.preferred_wave_size      = 64u;
    c.max_const_vec4s          = 512u;
    c.max_spill_bytes          = 65536u;
    c.enable_isam_const_promo  = 1u;
    c.enable_sparse_spill      = 1u;
    c.enforce_dgen_lines_quirk = 1u;
    return c;
}

static inline bool a830_ir3_validate_config(const struct A830Ir3CompilerConfig *cfg) {
    if (!cfg) return false;
    if (cfg->abi_version != A830_IR3_ABI_VERSION) return false;
    if (cfg->chip_id != A830_IR3_CHIP_ID_A830V2) return false;
    if (cfg->preferred_wave_size != 64u && cfg->preferred_wave_size != 128u) return false;
    if (cfg->enforce_dgen_lines_quirk != 1u) return false;
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* A830_IR3_BACKEND_H */
