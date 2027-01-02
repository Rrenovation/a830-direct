/* SPDX-License-Identifier: MIT */
/*
 * a830_contract.h — Canonical cross-module ABI for NativeAdrenoMetalV2
 *
 * Shared contract across:
 *   1. air_to_nir  (Apple AIR / metallib -> NIR + reflection metadata)
 *   2. ir3_gen8    (NIR -> Adreno Gen8 A830 ir3 machine code + register metadata)
 *   3. pm4_a830    (Direct PM4 Type4/Type7 command stream + A830DirectService ABI)
 *   4. metal_spi   (Objective-C++ ARC Metal SPI + A830DirectMetal.bundle)
 *
 * Target Hardware: Qualcomm Snapdragon 8 Elite (SM8750) Adreno 830v2 Gen8
 *   chip_id: 0x44050001 / 0xFFFF44050000 ("qcom,adreno-gpu-gen8-0-1")
 *   OS:      REDMI K90 / iOS 26 arm64e (A830DirectService)
 */

#ifndef A830_CONTRACT_H
#define A830_CONTRACT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/* Hardware, ABI & Capacity Constants                                         */
/* -------------------------------------------------------------------------- */

#define A830_CHIP_ID      0x44050001ULL
#define A830_CHIP_ID_ALT  0xFFFF44050000ULL
#define A830_GEN          8u

#define A830_MAX_BINDINGS      32u
#define A830_MAX_IO            34u
#define A830_MAX_COLOR_RTS     8u
#define A830_MAX_UBO_RANGES    32u
#define A830_UBO_BINDING_DRIVER_PARAMS 0xFFFFFFFFu /* Mesa ir3 driver_params_ubo range (not an app buffer) */
#define A830_MAX_VERTEX_BUFS   8u
#define A830_MAX_STAGE_BUFFERS 31u
#define A830_MAX_STAGE_TEXTURES 16u
#define A830_MAX_FUNC_CONSTANTS 64u
#define A830_PM4_GMEM_BYTES   (12u * 1024u * 1024u) /* 12 MiB Adreno 830 GMEM */
#define A830_CONTRACT_REVISION  4u
#define A830_MAX_STAGE_SAMPLERS 16u
#define A830_BARRIER_BUFFERS    (1u << 0)
#define A830_BARRIER_TEXTURES   (1u << 1)
#define A830_BARRIER_FB_FETCH    (1u << 2) /* Stage C-C3 2b (Q3): fb_fetch read-after-write CCU color barrier */
#define A830_MAX_ERROR_MSG     256u

/* Surface / attachment flags (additive M3; bit 0 reserved for UBWC in pm4_a830) */
#define A830_SURFACE_FLAG_MEMORYLESS (1u << 1) /* MTLStorageModeMemoryless (no backing BO) */
#define A830_SURFACE_FLAG_TRANSIENT  (1u << 2) /* transient render target */

/* Render pass flags (additive M3) */
#define A830_RP_FLAG_ALLOW_GMEM      (1u << 0) /* enable GMEM binning planner */
#define A830_RP_FLAG_TILE_CULL       (1u << 1) /* enable A8XX render-area tile cull */
#define A830_RP_FLAG_HAS_RESOLVE     (1u << 2) /* pass contains MSAA resolve */
#define A830_RP_FLAG_HAS_QUERIES     (1u << 3) /* pass contains occlusion/timestamp queries */
#define A830_RP_FLAG_SECONDARY       (1u << 4) /* secondary / non-primary command buffer */
#define A830_RP_FLAG_USES_FB_FETCH   (1u << 5) /* Stage C-C3: framebuffer fetch (WS) forces GMEM binning */
#define A830_RP_FLAG_DEFER_SYSMEM_END_FLUSH (1u << 6) /* fix10 Q3b: defer SYSMEM rp_end UCHE clean/inv+WMW+WFI */

/* -------------------------------------------------------------------------- */
/* Status & Core Enumerations                                                 */
/* -------------------------------------------------------------------------- */

typedef enum a830_status {
    A830_OK              = 0,
    A830_ERR_INVALID_ARG = 1,
    A830_ERR_UNSUPPORTED = 2,
    A830_ERR_PARSE       = 3,
    A830_ERR_COMPILE     = 4,
    A830_ERR_OOM         = 5,
    A830_ERR_CAPACITY    = 6,
    A830_ERR_TRANSPORT   = 7,
    A830_ERR_TIMEOUT     = 8,
    A830_ERR_GPU_FAULT   = 9,
    A830_ERR_NOT_READY   = 10
} a830_status_t;

typedef enum a830_stage {
    A830_STAGE_VERTEX   = 0,
    A830_STAGE_FRAGMENT = 1,
    A830_STAGE_COMPUTE  = 2
} a830_stage_t;

/* Values match Apple MTLPixelFormat constants for supported formats. */
typedef enum a830_pixel_format {
    A830_FMT_INVALID         = 0,
    A830_FMT_A8_UNORM        = 1,
    A830_FMT_R8_UNORM        = 10,
    A830_FMT_R8_SNORM        = 12,
    A830_FMT_R8_UINT         = 13,
    A830_FMT_R8_SINT         = 14,
    A830_FMT_R16_UNORM       = 20,
    A830_FMT_R16_SNORM       = 22,
    A830_FMT_R16_UINT        = 23,
    A830_FMT_R16_SINT        = 24,
    A830_FMT_R16_FLOAT       = 25,
    A830_FMT_RG8_UNORM       = 30,
    A830_FMT_RG8_SNORM       = 32,
    A830_FMT_RG8_UINT        = 33,
    A830_FMT_RG8_SINT        = 34,
    A830_FMT_B5G6R5_UNORM    = 40,
    A830_FMT_A1BGR5_UNORM    = 41,
    A830_FMT_ABGR4_UNORM     = 42,
    A830_FMT_BGR5A1_UNORM    = 43,
    A830_FMT_R32_UINT        = 53,
    A830_FMT_R32_SINT        = 54,
    A830_FMT_R32_FLOAT       = 55,
    A830_FMT_RG16_UNORM      = 60,
    A830_FMT_RG16_SNORM      = 62,
    A830_FMT_RG16_UINT       = 63,
    A830_FMT_RG16_SINT       = 64,
    A830_FMT_RG16_FLOAT      = 65,
    A830_FMT_RGBA8_UNORM     = 70,
    A830_FMT_RGBA8_SRGB      = 71,
    A830_FMT_RGBA8_SNORM     = 72,
    A830_FMT_RGBA8_UINT      = 73,
    A830_FMT_RGBA8_SINT      = 74,
    A830_FMT_BGRA8_UNORM     = 80,
    A830_FMT_BGRA8_SRGB      = 81,
    A830_FMT_RGB10A2_UNORM   = 90,
    A830_FMT_RGB10A2_UINT    = 91,
    A830_FMT_RG11B10_FLOAT   = 92,
    A830_FMT_BGR10A2_UNORM   = 94,
    A830_FMT_RG32_UINT       = 103,
    A830_FMT_RG32_SINT       = 104,
    A830_FMT_RG32_FLOAT      = 105,
    A830_FMT_RGBA16_UNORM    = 110,
    A830_FMT_RGBA16_SNORM    = 112,
    A830_FMT_RGBA16_UINT     = 113,
    A830_FMT_RGBA16_SINT     = 114,
    A830_FMT_RGBA16_FLOAT    = 115,
    A830_FMT_RGBA32_UINT     = 123,
    A830_FMT_RGBA32_SINT     = 124,
    A830_FMT_RGBA32_FLOAT    = 125,
    A830_FMT_DEPTH16_UNORM   = 250,
    A830_FMT_DEPTH32_FLOAT   = 252,
    A830_FMT_STENCIL8        = 253,
    A830_FMT_DEPTH32_STENCIL8 = 260,
    /* Stage C C.4 (§3.2): XR10 extended-range formats (Apple MTLPixelFormat
     * parity). Tail-append; existing values untouched. */
    A830_FMT_BGRA10_XR        = 552,
    A830_FMT_BGRA10_XR_SRGB   = 553,
    A830_FMT_BGR10_XR         = 554,
    A830_FMT_BGR10_XR_SRGB    = 555,
    /* fix14 §1A.2: Adreno 830 TPL1 native ASTC 2D (LDR / sRGB / HDR), all 14 standard block
     * sizes. Values keep exact `MTLPixelFormat` / `A830_CB_FMT_ASTC_*` parity (186..200 sRGB,
     * 204..218 LDR, 222..236 HDR) so the same numeric format id flows through ObjC -> Rust ->
     * pm4-a830 without a second translation table. Every ASTC block is 16 bytes. */
    A830_FMT_ASTC_4X4_SRGB    = 186,
    A830_FMT_ASTC_5X4_SRGB    = 187,
    A830_FMT_ASTC_5X5_SRGB    = 188,
    A830_FMT_ASTC_6X5_SRGB    = 189,
    A830_FMT_ASTC_6X6_SRGB    = 190,
    A830_FMT_ASTC_8X5_SRGB    = 192,
    A830_FMT_ASTC_8X6_SRGB    = 193,
    A830_FMT_ASTC_8X8_SRGB    = 194,
    A830_FMT_ASTC_10X5_SRGB   = 195,
    A830_FMT_ASTC_10X6_SRGB   = 196,
    A830_FMT_ASTC_10X8_SRGB   = 197,
    A830_FMT_ASTC_10X10_SRGB  = 198,
    A830_FMT_ASTC_12X10_SRGB  = 199,
    A830_FMT_ASTC_12X12_SRGB  = 200,
    A830_FMT_ASTC_4X4_LDR     = 204,
    A830_FMT_ASTC_5X4_LDR     = 205,
    A830_FMT_ASTC_5X5_LDR     = 206,
    A830_FMT_ASTC_6X5_LDR     = 207,
    A830_FMT_ASTC_6X6_LDR     = 208,
    A830_FMT_ASTC_8X5_LDR     = 210,
    A830_FMT_ASTC_8X6_LDR     = 211,
    A830_FMT_ASTC_8X8_LDR     = 212,
    A830_FMT_ASTC_10X5_LDR    = 213,
    A830_FMT_ASTC_10X6_LDR    = 214,
    A830_FMT_ASTC_10X8_LDR    = 215,
    A830_FMT_ASTC_10X10_LDR   = 216,
    A830_FMT_ASTC_12X10_LDR   = 217,
    A830_FMT_ASTC_12X12_LDR   = 218,
    A830_FMT_ASTC_4X4_HDR     = 222,
    A830_FMT_ASTC_5X4_HDR     = 223,
    A830_FMT_ASTC_5X5_HDR     = 224,
    A830_FMT_ASTC_6X5_HDR     = 225,
    A830_FMT_ASTC_6X6_HDR     = 226,
    A830_FMT_ASTC_8X5_HDR     = 228,
    A830_FMT_ASTC_8X6_HDR     = 229,
    A830_FMT_ASTC_8X8_HDR     = 230,
    A830_FMT_ASTC_10X5_HDR    = 231,
    A830_FMT_ASTC_10X6_HDR    = 232,
    A830_FMT_ASTC_10X8_HDR    = 233,
    A830_FMT_ASTC_10X10_HDR   = 234,
    A830_FMT_ASTC_12X10_HDR   = 235,
    A830_FMT_ASTC_12X12_HDR   = 236
} a830_pixel_format_t;

/* Stage C C.4 (§3.2): XR10 lowering class (air2ir3 FORMATS.md §2/§3 parity).
 * 0 = native (no XR lowering), 1 = BGR32 (554), 2 = BGRA64 (552),
 * 5 = sRGB XR (553/555: compiler refuses direct NIR lowering -> RGBA16Float
 * shadow + conversion blit). */
typedef enum a830_xr_class {
    A830_XR_CLASS_NATIVE = 0,
    A830_XR_CLASS_BGR32  = 1,
    A830_XR_CLASS_BGRA64 = 2,
    A830_XR_CLASS_SRGB   = 5
} a830_xr_class_t;

typedef enum a830_load_action {
    A830_LOAD_DONT_CARE = 0,
    A830_LOAD_LOAD      = 1,
    A830_LOAD_CLEAR     = 2
} a830_load_action_t;

typedef enum a830_store_action {
    A830_STORE_DONT_CARE           = 0,
    A830_STORE_STORE               = 1,
    A830_STORE_MULTISAMPLE_RESOLVE = 2,
    A830_STORE_STORE_AND_RESOLVE   = 3
} a830_store_action_t;

typedef enum a830_primitive_type {
    A830_PRIM_POINT          = 0,
    A830_PRIM_LINE           = 1,
    A830_PRIM_LINE_STRIP     = 2,
    A830_PRIM_TRIANGLE       = 3,
    A830_PRIM_TRIANGLE_STRIP = 4
} a830_primitive_type_t;

typedef enum a830_cull_mode {
    A830_CULL_NONE  = 0,
    A830_CULL_FRONT = 1,
    A830_CULL_BACK  = 2
} a830_cull_mode_t;

typedef enum a830_winding {
    A830_WINDING_CW  = 0,
    A830_WINDING_CCW = 1
} a830_winding_t;

typedef enum a830_binding_kind {
    A830_BIND_CONST_BUFFER  = 0,
    A830_BIND_DEVICE_BUFFER = 1,
    A830_BIND_TEXTURE_2D    = 2,
    A830_BIND_SAMPLER       = 3,
    A830_BIND_VERTEX_ATTR   = 4
} a830_binding_kind_t;

typedef enum a830_io_semantic {
    A830_SEM_POSITION        = 0,
    A830_SEM_VARYING         = 1,
    A830_SEM_COLOR           = 2,
    A830_SEM_DEPTH           = 3,
    A830_SEM_VERTEX_ID       = 4,
    A830_SEM_INSTANCE_ID     = 5,
    A830_SEM_THREAD_POS_GRID = 6,
    A830_SEM_THREADGROUP_POS = 7,
    A830_SEM_THREAD_POS_TG   = 8
} a830_io_semantic_t;

typedef enum a830_interp_mode {
    A830_INTERP_SMOOTH        = 0,
    A830_INTERP_NOPERSPECTIVE = 1,
    A830_INTERP_FLAT          = 2
} a830_interp_mode_t;

typedef enum a830_filter {
    A830_FILTER_NEAREST = 0,
    A830_FILTER_LINEAR  = 1
} a830_filter_t;

typedef enum a830_mip_filter {
    A830_MIP_FILTER_NONE    = 0,
    A830_MIP_FILTER_NEAREST = 1,
    A830_MIP_FILTER_LINEAR  = 2
} a830_mip_filter_t;

typedef enum a830_address_mode {
    A830_ADDR_CLAMP_TO_EDGE = 0,
    A830_ADDR_REPEAT        = 1,
    A830_ADDR_MIRROR_REPEAT = 2,
    A830_ADDR_CLAMP_TO_ZERO = 3,
    /* Stage C C.2 (AGX-RULING-StageC-C2 ruling point 3): AIR address code 0 is
     * linked with w0[57:56] border_color. AIR address codes >= 4 are rejected
     * upstream (A830_ERR_UNSUPPORTED); MirrorClampToEdge is abolished. */
    A830_ADDR_CLAMP_TO_OPAQUE_BLACK = 4, /* border (0,0,0,1) -> A8XX fast-border 1 */
    A830_ADDR_CLAMP_TO_OPAQUE_WHITE = 5  /* border (1,1,1,1) -> A8XX fast-border 3 */
} a830_address_mode_t;

typedef enum a830_compare_func {
    A830_COMPARE_NEVER         = 0,
    A830_COMPARE_LESS          = 1,
    A830_COMPARE_EQUAL         = 2,
    A830_COMPARE_LESS_EQUAL    = 3,
    A830_COMPARE_GREATER       = 4,
    A830_COMPARE_NOT_EQUAL     = 5,
    A830_COMPARE_GREATER_EQUAL = 6,
    A830_COMPARE_ALWAYS        = 7
} a830_compare_func_t;

typedef enum a830_stencil_op {
    A830_STENCIL_KEEP      = 0,
    A830_STENCIL_ZERO      = 1,
    A830_STENCIL_REPLACE   = 2,
    A830_STENCIL_INC_CLAMP = 3,
    A830_STENCIL_DEC_CLAMP = 4,
    A830_STENCIL_INVERT    = 5,
    A830_STENCIL_INC_WRAP  = 6,
    A830_STENCIL_DEC_WRAP  = 7
} a830_stencil_op_t;

typedef enum a830_blend_op {
    A830_BLEND_OP_ADD              = 0,
    A830_BLEND_OP_SUBTRACT         = 1,
    A830_BLEND_OP_REVERSE_SUBTRACT = 2,
    A830_BLEND_OP_MIN              = 3,
    A830_BLEND_OP_MAX              = 4
} a830_blend_op_t;

typedef enum a830_blend_factor {
    A830_BLEND_ZERO                    = 0,
    A830_BLEND_ONE                     = 1,
    A830_BLEND_SRC_COLOR               = 2,
    A830_BLEND_ONE_MINUS_SRC_COLOR     = 3,
    A830_BLEND_SRC_ALPHA               = 4,
    A830_BLEND_ONE_MINUS_SRC_ALPHA     = 5,
    A830_BLEND_DST_COLOR               = 6,
    A830_BLEND_ONE_MINUS_DST_COLOR     = 7,
    A830_BLEND_DST_ALPHA               = 8,
    A830_BLEND_ONE_MINUS_DST_ALPHA     = 9,
    A830_BLEND_SRC_ALPHA_SATURATED     = 10,
    A830_BLEND_CONSTANT_COLOR          = 11,
    A830_BLEND_ONE_MINUS_CONST_COLOR   = 12,
    A830_BLEND_CONSTANT_ALPHA          = 13,
    A830_BLEND_ONE_MINUS_CONST_ALPHA   = 14,
    /* fix16: SRC1 (dual-source) factors — parity with A830BlendFactor 15..18
     * (schema command_batch.h) and A830's A830_FACTOR_SRC1_* (20..23). The
     * Metal layer and pm4_a830 cabi already pass these through; the encoder
     * used to reject them, failing whole batches (QQ/ANGLE, MyGo Music). */
    A830_BLEND_SRC1_COLOR              = 15,
    A830_BLEND_ONE_MINUS_SRC1_COLOR    = 16,
    A830_BLEND_SRC1_ALPHA              = 17,
    A830_BLEND_ONE_MINUS_SRC1_ALPHA    = 18
} a830_blend_factor_t;

/* -------------------------------------------------------------------------- */
/* AIR -> NIR Module & Reflection Descriptors                                 */
/* -------------------------------------------------------------------------- */

typedef struct a830_binding_desc {
    a830_binding_kind_t kind;
    uint32_t metal_index;
    uint32_t addr_space;   /* 1=device, 2=constant, 3=threadgroup */
    uint32_t size_bytes;
    uint32_t align_bytes;
    uint32_t access_mask;  /* bit0=read, bit1=write */
} a830_binding_desc_t;

typedef struct a830_io_desc {
    a830_io_semantic_t semantic;
    uint32_t location;
    uint32_t components;
    a830_interp_mode_t interp;
} a830_io_desc_t;

/* Stage C C.2: inline constexpr sampler reflection (AIR w0/w1 -> decoded
 * sampler state + pre-encoded A8XX_TEX_SAMP_0..3). The a8xx_tex_samp[4] slot
 * is filled at bind time by pm4_a830 / metal_spi via
 * a830_pm4_pack_samp_desc_a830 (air_to_nir does not depend on pm4_a830). */
typedef struct a830_constexpr_sampler_desc {
    uint32_t slot;             /* assigned S# slot in 0..15 */
    uint64_t air_word0;        /* raw AIR 64-bit sampler word0 */
    uint64_t air_word1;        /* raw AIR 64-bit sampler word1 (0 for 1-word form) */
    uint64_t unique_id;        /* big-endian first 8B of SHA-256("AIRSAMP1"||w0||w1) */
    uint32_t a8xx_tex_samp[4]; /* pre-encoded A8XX_TEX_SAMP_0..3 */
    uint8_t  present;          /* 1 if valid */
    uint8_t  reserved[3];
} a830_constexpr_sampler_desc_t;

typedef struct a830_nir_module {
    void *nir_shader; /* struct nir_shader* (Mesa NIR) or NULL in reflection-only mode */
    a830_stage_t stage;
    char entry_name[128];
    a830_binding_desc_t bindings[A830_MAX_BINDINGS];
    uint32_t binding_count;
    a830_io_desc_t inputs[A830_MAX_IO];
    uint32_t input_count;
    a830_io_desc_t outputs[A830_MAX_COLOR_RTS + 8u];
    uint32_t output_count;
    uint32_t workgroup_size[3];
    uint32_t shared_mem_bytes;
    char error[A830_MAX_ERROR_MSG];
    /* Stage C C.2 additive tail: inline constexpr sampler reflection */
    a830_constexpr_sampler_desc_t constexpr_samplers[A830_MAX_STAGE_SAMPLERS];
    uint32_t constexpr_sampler_count;
    uint32_t constexpr_sampler_mask; /* bitmask (1u << slot) of allocated constexpr slots */
    uint64_t constexpr_set_id;       /* first 8B of SHA-256(big-endian unique_id || u8 slot) */
    /* Stage C C.4 (§3.2): draw-time XR10 format classes (tail-append after
     * the C.2 fields). tex_class[i] = class of texture T# i (0 = native);
     * rt_class[i] = class of colour attachment i (0 = native). Mirrors the
     * air2ir3 CACHE-FORMAT key material (tex_class[16] / rt blend classes). */
    uint8_t tex_classes[A830_MAX_STAGE_TEXTURES];
    uint8_t rt_classes[A830_MAX_COLOR_RTS];
    /* Stage C-C3 (AGX-RULING-StageC-C3 §3.1): air.render_target framebuffer-fetch
     * reflection. Bit n of fb_fetch_mask = color(n) read via WS fb-fetch. */
    uint8_t uses_fb_fetch;
    uint8_t fb_fetch_mask;
} a830_nir_module_t;

/* -------------------------------------------------------------------------- */
/* NIR -> ir3 Gen8 Compiled Shader Contract                                   */
/* -------------------------------------------------------------------------- */

typedef struct a830_ir3_const_range {
    uint32_t binding;
    uint32_t src_begin_bytes;
    uint32_t src_end_bytes;
    uint32_t dst_vec4_offset;
} a830_ir3_const_range_t;

typedef struct a830_ir3_io_reg {
    uint32_t slot;
    uint32_t regid;
    uint32_t compmask;
    uint32_t inloc;
    bool sysval;
    bool half_precision;
} a830_ir3_io_reg_t;

#define A830_MAX_SAMPLER_PREFETCH 4u

typedef struct a830_fs_prefetch_cmd {
    uint8_t  src;
    uint8_t  bindless;
    uint8_t  samp_id;
    uint8_t  tex_id;
    uint16_t samp_bindless_id;
    uint16_t tex_bindless_id;
    uint8_t  dst;
    uint8_t  wrmask;
    uint8_t  half_precision;
    uint8_t  tex_opc; /* 0 = OPC_SAM -> A830_TEX_PREFETCH_SAM (1) */
} a830_fs_prefetch_cmd_t;

typedef struct a830_ir3_shader {
    uint64_t chip_id;
    uint32_t gen;
    a830_stage_t stage;
    char entry_name[128];

    uint32_t *binary_dwords;
    uint32_t binary_bytes;
    uint32_t code_dwords;
    uint32_t instrlen;
    uint32_t constlen_vec4;

    int32_t max_full_reg;
    int32_t max_half_reg;
    uint32_t branchstack;
    uint32_t branchstack_hw;
    uint32_t pvtmem_size;
    uint32_t subgroup_size;
    bool pvtmem_per_wave;
    bool merged_regs;
    bool double_threadsize;
    bool early_preamble;
    bool writes_pos;
    bool need_full_quad;
    bool need_pixlod;

    a830_ir3_const_range_t ubo_ranges[A830_MAX_UBO_RANGES];
    uint32_t ubo_range_count;
    uint32_t imm_offset_vec4;
    uint32_t *imm_values;
    uint32_t imm_words;
    uint32_t driver_params_vec4_offset;
    uint32_t driver_params_words;

    a830_ir3_io_reg_t inputs[A830_MAX_IO];
    uint32_t input_count;
    a830_ir3_io_reg_t outputs[A830_MAX_IO];
    uint32_t output_count;
    uint32_t total_in;
    uint32_t output_size;

    uint32_t workgroup_size[3];
    uint32_t shared_mem_bytes;

    uint32_t num_textures;
    uint32_t num_samplers;
    uint32_t num_ssbos;
    uint32_t num_images;
    bool uses_bindless;
    bool uses_fb_fetch;      /* Stage C-C3: framebuffer fetch consumer (ir3) */
    uint8_t fb_fetch_mask;   /* Stage C-C3: bit n = color(n) fb-read */
    uint8_t fs_prefetch_count;
    uint8_t fs_prefetch_end_of_quad;
    a830_fs_prefetch_cmd_t fs_prefetch[A830_MAX_SAMPLER_PREFETCH];
    bool per_sample_shading; /* Stage C-C3: set when uses_fb_fetch && MSAA (air2ir3 library.cpp:330-337) */
    uint32_t cs_const_local_size_vec4;
    uint32_t cs_const_num_workgroups_vec4;

    char *disasm;
    char error[A830_MAX_ERROR_MSG];
} a830_ir3_shader_t;

/* -------------------------------------------------------------------------- */
/* Buffer Object (BO) & Memory Contract                                       */
/* -------------------------------------------------------------------------- */

#define A830_BO_FLAG_CPU_READ      (1u << 0)
#define A830_BO_FLAG_CPU_WRITE     (1u << 1)
#define A830_BO_FLAG_GPU_READ      (1u << 2)
#define A830_BO_FLAG_GPU_WRITE     (1u << 3)
#define A830_BO_FLAG_WRITE_COMBINE (1u << 4)
#define A830_BO_FLAG_CONTIGUOUS    (1u << 5)
#define A830_BO_FLAG_IMPORTED      (1u << 6)
#define A830_BO_FLAG_GPU_PRIVATE   (1u << 7)
#define A830_BO_FLAG_CMDSTREAM     (1u << 8)
#define A830_BO_FLAG_SHADER        (1u << 9)

typedef struct a830_bo {
    uint64_t handle;         /* NativeAdreno ABI handle (nonzero when live) */
    uint64_t iova;           /* Mapped GPU SMMU VA (4 KiB aligned) */
    uint64_t size;           /* Page-aligned byte size */
    void *cpu_ptr;           /* CPU mapping (or imported caller pointer) */
    uint32_t cpu_map_token;  /* BoCpuMap token when kernel-allocated & CPU-mapped */
    uint32_t flags;          /* A830_BO_FLAG_* */
    uint64_t last_fence;     /* Last submitted CP fence referencing this BO */
} a830_bo_t;

/* -------------------------------------------------------------------------- */
/* Geometry, Surface, RenderPass, Draw, Blit & PM4 Stream Contracts           */
/* -------------------------------------------------------------------------- */

typedef struct a830_rect {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} a830_rect_t;

typedef struct a830_viewport {
    double origin_x;
    double origin_y;
    double width;
    double height;
    double znear;
    double zfar;
} a830_viewport_t;

typedef struct a830_surface_desc {
    const a830_bo_t *bo;
    uint64_t offset;              /* Byte offset within BO (e.g. IOSurface plane offset) */
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t stride_bytes;        /* Row stride in bytes */
    a830_pixel_format_t format;   /* Pixel format */
    uint32_t sample_count;        /* 1 for M1 */
    uint32_t mip_levels;
    uint32_t array_layers;
    uint32_t tiled;               /* 0=linear (M1), 1=tiled/UBWC (M3+) */
    uint32_t flags;
    /* Phase 7 SM8750 UBWC 5.0 additive tail fields (zero-init = uncompressed): */
    uint32_t ubwc;                  /* 1 = SM8750 UBWC 5.0 (TILE6_3 + lossless flag plane) */
    uint32_t ubwc_flag_pitch;       /* Flag buffer row pitch in bytes (64B aligned) */
    uint32_t ubwc_flag_array_pitch; /* Flag buffer plane size in bytes (4KiB aligned) */
    uint64_t ubwc_pixel_offset;     /* Byte offset from BO+offset (flag base) to pixel plane */
} a830_surface_desc_t;

typedef struct a830_color_attachment_desc {
    a830_surface_desc_t surface;
    a830_load_action_t load_action;
    a830_store_action_t store_action;
    float clear_color[4];
} a830_color_attachment_desc_t;

typedef enum a830_const_type {
    A830_CONST_INVALID = 0,
    A830_CONST_BOOL    = 1,
    A830_CONST_I32     = 2,
    A830_CONST_U32     = 3,
    A830_CONST_F32     = 4,
    A830_CONST_F16     = 5
} a830_const_type_t;

typedef struct a830_func_constant {
    uint32_t index;
    a830_const_type_t type;
    uint32_t size;
    union {
        uint32_t b;
        int32_t i32;
        uint32_t u32;
        float f32;
        uint16_t f16;
        uint64_t u64;
        uint8_t bytes[16];
    } value;
    char name[64];
} a830_func_constant_t;

typedef struct a830_gmem_plan {
    uint32_t valid;
    uint32_t use_gmem;
    uint32_t tile_cull_enabled;
    uint32_t tile_w;
    uint32_t tile_h;
    uint32_t nbins_x;
    uint32_t nbins_y;
    uint32_t active_bin_x0;
    uint32_t active_bin_y0;
    uint32_t active_bin_x1;
    uint32_t active_bin_y1;
    uint32_t color_gmem_offset[A830_MAX_COLOR_RTS];
    uint32_t color_gmem_cpp[A830_MAX_COLOR_RTS];
    uint32_t depth_gmem_offset;
    uint32_t depth_gmem_cpp;
    uint32_t stencil_gmem_offset;
    uint32_t stencil_gmem_cpp;
    uint32_t gmem_bytes_used;
    uint32_t sysmem_fallback_reason;
    a830_rect_t render_area;
} a830_gmem_plan_t;

typedef struct a830_transport_stats {
    uint64_t bo_alloc_count;
    uint64_t bo_free_count;
    uint64_t bo_cache_hits;
    uint64_t bo_cache_misses;
    uint64_t bo_cache_evictions;
    uint64_t bo_async_retired;
    uint64_t bo_cached_bytes;
    uint32_t bo_cached_count;
    uint32_t fence_page_mapped;
    uint32_t last_fence_epoch;
    uint32_t last_retired_fence;
    uint64_t fence_fast_polls;
    uint64_t fence_iokit_waits;
    uint64_t fence_epoch_resyncs;
    uint64_t display_hold_acquires;
    uint64_t display_hold_releases;
    uint64_t display_hold_abandons;
    uint64_t display_hold_tickets_issued;
} a830_transport_stats_t;

typedef struct a830_render_pass_desc {
    a830_color_attachment_desc_t color[A830_MAX_COLOR_RTS];
    uint32_t color_count;
    a830_surface_desc_t depth_surface;
    a830_load_action_t depth_load_action;
    a830_store_action_t depth_store_action;
    double clear_depth;
    a830_surface_desc_t stencil_surface;
    a830_load_action_t stencil_load_action;
    a830_store_action_t stencil_store_action;
    uint32_t clear_stencil;
    uint32_t render_width;
    uint32_t render_height;
    uint32_t use_gmem;            /* 0=sysmem direct (M1), 1=GMEM binning (M3+) */
    /* M3 additive tail fields (zero-init preserves M1/M2 defaults): */
    uint32_t rp_flags;            /* A830_RP_FLAG_* */
    uint32_t color_surface_flags[A830_MAX_COLOR_RTS]; /* A830_SURFACE_FLAG_* */
    uint32_t depth_surface_flags;   /* A830_SURFACE_FLAG_* */
    uint32_t stencil_surface_flags; /* A830_SURFACE_FLAG_* */
    a830_surface_desc_t color_resolve[A830_MAX_COLOR_RTS];
    uint32_t has_render_area;     /* 1 = clamp GMEM binning / tile cull to render_area */
    a830_rect_t render_area;
    uint32_t sample_count;        /* 0 or 1 = 1x, >1 = MSAA */
    /* Stage C-C3 2b (AGX-RULING-StageC-C3-2b Q4) additive tail (zero-init = 0ULL):
     * IOVA of the 4096B fb-fetch bindless descriptor BO; 0 = caller supplied none. */
    uint64_t fbfetch_desc_bo_iova;
    /* Phase 8 Gen8 A830 HW LRZ additive tail (zero-init = 0ULL = disabled):
     * 4KiB-aligned GPU VA of 2x LRZ + fd_lrzfc_layout<A8XX> buffer. */
    uint64_t lrz_va;
} a830_render_pass_desc_t;

typedef struct a830_bound_buffer {
    uint64_t iova;
    uint64_t size;
    const void *inline_data;      /* Optional inline bytes (setVertexBytes/setFragmentBytes) */
    uint32_t inline_size;
    uint32_t flags;
} a830_bound_buffer_t;

typedef struct a830_bound_texture {
    a830_surface_desc_t surface;
    uint32_t sampler_index;
    uint32_t flags;
} a830_bound_texture_t;

typedef struct a830_sampler_desc {
    a830_filter_t min_filter;
    a830_filter_t mag_filter;
    a830_mip_filter_t mip_filter;
    a830_address_mode_t s_addr;
    a830_address_mode_t t_addr;
    a830_address_mode_t r_addr;
    uint32_t max_anisotropy;
    uint32_t normalized_coords; /* 1=normalized [0,1] (default), 0=unnormalized */
    float lod_min_clamp;
    float lod_max_clamp;
    a830_compare_func_t compare_func;
    /* Stage C C.2 additive tail (AGX-RULING-StageC-C2 ruling point 1): inline
     * constexpr sampler / compare / fast-border state. Zero-init preserves the
     * pre-C.2 API-sampler behaviour (lod_bias=0, reduction=average, border=(0,0,0,0)). */
    uint8_t border_color;     /* 0=transparent_black, 1=opaque_black, 2=opaque_white */
    uint8_t unnorm_coords;    /* 0=normalized, 1=pixel */
    uint8_t compare_enable;   /* 0=off, 1=compare_func active */
    uint8_t reduction_mode;   /* 0=weighted_avg, 1=min, 2=max */
    float   lod_bias;         /* IEEE fp16->f32 from AIR w1[15:0]; 0.0f for 1-word sampler */
} a830_sampler_desc_t;

typedef struct a830_stencil_face_desc {
    a830_compare_func_t compare_func;
    a830_stencil_op_t stencil_fail_op;
    a830_stencil_op_t depth_fail_op;
    a830_stencil_op_t depth_stencil_pass_op;
    uint32_t read_mask;
    uint32_t write_mask;
} a830_stencil_face_desc_t;

typedef struct a830_depth_stencil_desc {
    uint32_t depth_test_enable;
    uint32_t depth_write_enable;
    a830_compare_func_t depth_compare_func;
    uint32_t stencil_test_enable;
    a830_stencil_face_desc_t front;
    a830_stencil_face_desc_t back;
} a830_depth_stencil_desc_t;

typedef struct a830_color_blend_desc {
    uint32_t blend_enable;
    a830_blend_op_t rgb_op;
    a830_blend_op_t alpha_op;
    a830_blend_factor_t src_rgb;
    a830_blend_factor_t dst_rgb;
    a830_blend_factor_t src_alpha;
    a830_blend_factor_t dst_alpha;
    uint32_t write_mask; /* RGBA bitmask [0..15]; 0 defaults to 0xF when color_blend_mask bit unset */
} a830_color_blend_desc_t;

typedef struct a830_draw_desc {
    a830_primitive_type_t primitive_type;
    uint32_t vertex_start;
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t base_instance;
    int32_t base_vertex;
    uint32_t indexed;             /* 0=non-indexed, 1=indexed */
    uint32_t index_type;          /* 0=uint16, 1=uint32 */
    const a830_bo_t *index_bo;
    uint64_t index_offset;
    a830_cull_mode_t cull_mode;
    a830_winding_t winding;
    a830_viewport_t viewport;
    a830_rect_t scissor;
    const a830_ir3_shader_t *vs;
    const a830_ir3_shader_t *fs;
    uint64_t vs_iova;             /* Mapped GPU VA of VS machine code */
    uint64_t fs_iova;             /* Mapped GPU VA of FS machine code */
    a830_bound_buffer_t vs_buffers[A830_MAX_STAGE_BUFFERS];
    uint32_t vs_buffer_mask;
    a830_bound_buffer_t fs_buffers[A830_MAX_STAGE_BUFFERS];
    uint32_t fs_buffer_mask;
    a830_bound_texture_t fs_textures[A830_MAX_STAGE_TEXTURES];
    uint32_t fs_texture_mask;
    a830_sampler_desc_t fs_samplers[A830_MAX_STAGE_SAMPLERS];
    uint32_t fs_sampler_mask;
    a830_depth_stencil_desc_t depth_stencil;
    uint32_t stencil_ref_front;
    uint32_t stencil_ref_back;
    a830_color_blend_desc_t color_blend[A830_MAX_COLOR_RTS];
    uint32_t color_blend_mask; /* bit i = color_blend[i] explicitly configured */
    float blend_color[4];
    uint64_t descriptor_bo_iova; /* optional 64B-aligned GPU VA for A8xx TEX_MEMOBJ/TEX_SAMP */
    void *descriptor_bo_cpu;     /* optional CPU mapping of descriptor_bo_iova */
    uint32_t descriptor_bo_size;
    /* M3 additive tail fields: */
    uint32_t draw_flags;
    float depth_bias;
    float depth_bias_slope_scale;
    float depth_bias_clamp;
    uint32_t is_indirect;
    uint64_t indirect_iova;
    uint64_t indirect_offset;
    uint32_t memory_barrier_mask; /* A830_BARRIER_* before draw */
    uint32_t visibility_mode;     /* 0=disabled, 1=boolean, 2=counting */
    uint64_t visibility_iova;
    uint64_t visibility_offset;
    /* Wave 4 additive tail fields (zero-init preserves baseline defaults): */
    uint32_t guardband_horz;          /* 0 = compute from viewport.width; else 9-bit adj */
    uint32_t guardband_vert;          /* 0 = compute from viewport.height; else 9-bit adj */
    uint8_t  has_explicit_guardband;  /* 1 = use guardband_horz / guardband_vert */
    uint8_t  prim_restart_explicit;   /* 1 = use prim_restart_enable / prim_restart_index */
    uint8_t  prim_restart_enable;     /* 0 = disabled, 1 = enabled */
    uint8_t  prim_restart_has_custom; /* 1 = use prim_restart_custom_index */
    uint32_t prim_restart_custom_index;
    uint32_t indirect_draw_count;     /* >0 = emit single CP_DRAW_INDIRECT_MULTI when VS uses dp */
    uint32_t indirect_stride;
} a830_draw_desc_t;

typedef struct a830_compute_dispatch_desc {
    const a830_ir3_shader_t *cs;
    uint64_t cs_iova;
    a830_bound_buffer_t buffers[A830_MAX_STAGE_BUFFERS];
    uint32_t buffer_mask;
    a830_bound_texture_t textures[A830_MAX_STAGE_TEXTURES];
    uint32_t texture_mask;
    a830_sampler_desc_t samplers[A830_MAX_STAGE_SAMPLERS];
    uint32_t sampler_mask;
    uint32_t threadgroups[3];
    uint32_t threads_per_tg[3];
    uint32_t threadgroup_mem_bytes;
    uint64_t descriptor_bo_iova;
    void *descriptor_bo_cpu;
    uint32_t descriptor_bo_size;
    uint32_t memory_barrier_mask; /* A830_BARRIER_* before dispatch */
    /* M3 additive tail fields: */
    uint32_t is_indirect;
    uint64_t indirect_iova;
    uint64_t indirect_offset;
    uint32_t threads_per_grid[3];
} a830_compute_dispatch_desc_t;

typedef enum a830_blit_op {
    A830_BLIT_FILL_BUFFER        = 0,
    A830_BLIT_COPY_BUFFER        = 1,
    A830_BLIT_COPY_BUFFER_TO_TEX = 2,
    A830_BLIT_COPY_TEX_TO_BUFFER = 3,
    A830_BLIT_COPY_TEX           = 4
} a830_blit_op_t;

typedef struct a830_blit_desc {
    a830_blit_op_t op;
    const a830_bo_t *src_bo;
    uint64_t src_offset;
    uint32_t src_stride;
    const a830_bo_t *dst_bo;
    uint64_t dst_offset;
    uint32_t dst_stride;
    uint64_t size_bytes;
    a830_rect_t src_rect;
    a830_rect_t dst_rect;
    uint32_t fill_value;
    uint32_t flags;
} a830_blit_desc_t;

/* B6-3a barrier coalescing: five-state barrier tracking bits stored in
 * a830_pm4_stream_t::barrier_state (additive tail field). Zero-init means
 * "nothing proven coherent" which is exactly the pre-B6-3a baseline behavior.
 * CCU_GMEM_REGION is an implementation addition (current RB_CCU_CACHE_CNTL
 * region) needed to skip region switches; the five upstream states are the
 * other bits (air2ir3 IbWriter barrier_coalesce semantics). */
#define A830_BARRIER_STATE_CCU_FLUSHED      (1u << 0)
#define A830_BARRIER_STATE_UCHE_FLUSHED     (1u << 1)
#define A830_BARRIER_STATE_CCU_INVALIDATED  (1u << 2)
#define A830_BARRIER_STATE_UCHE_INVALIDATED (1u << 3)
#define A830_BARRIER_STATE_WFI_DONE              (1u << 4)
#define A830_BARRIER_STATE_CCU_GMEM_REGION       (1u << 5)
#define A830_BARRIER_STATE_SYSMEM_CARVEOUT_READY (1u << 6)

typedef struct a830_pm4_stream {
    uint32_t *words;
    uint32_t word_count;
    uint32_t word_capacity;
    uint64_t iova;                /* Mapped GPU VA if backed by cmdstream BO */
    const a830_bo_t *bo;
    uint32_t packet_count;
    uint32_t flags;
    /* B6-3a additive tail fields (zero-init = baseline behavior): */
    uint32_t barrier_state;       /* A830_BARRIER_STATE_* five-state tracking */
    uint32_t mrt_zero_mask;       /* MRT slots known-zero (B4 dirty-mask skip) */
    /* Phase 8 Gen8 A830 HW LRZ per-pass tracking (zero-init = disabled): */
    uint8_t  lrz_valid;           /* 1 = LRZ initialized & active for current RP */
    uint8_t  lrz_dir;             /* 0=unset, 1=LESS, 2=GREATER */
    uint8_t  lrz_write_disabled;  /* 1 = LRZ write disabled for rest of RP */
    uint8_t  lrz_depth_fmt;       /* a830_a6xx_depth_format */
    uint8_t  lrz_clear_dir;       /* 1=LESS (clear 1.0), 2=GREATER (clear 0.0) */
} a830_pm4_stream_t;

#ifdef __cplusplus
}
#endif

#endif /* A830_CONTRACT_H */
