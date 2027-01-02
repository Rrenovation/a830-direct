/* SPDX-License-Identifier: MIT */
/*
 * a830_hw_regs.h — Hardware-verified Adreno 830 (Gen8, 0x44050001) PM4
 * opcodes, GPU event IDs, register offsets, and bitfield encoders.
 *
 * Cross-verified against Mesa Turnip generated XML headers for A8XX:
 *   adreno_pm4.xml.h, a6xx.xml.h, a6xx_enums.xml.h, adreno_common.xml.h,
 *   a6xx-pack.xml.h, freedreno_devices.py, fd6_gmem_cache.h, freedreno_gpu_event.h.
 */

#ifndef A830_REGS_H
#define A830_REGS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/* Adreno 830 Hardware Constants                                              */
/* -------------------------------------------------------------------------- */

#define A830_GPU_CHIP_ID              0x44050001u
#define A830_GPU_CHIP_ID_ALT          0xFFFF44050000ULL
#define A830_NUM_CCU                  6u
#define A830_PM4_GMEM_BYTES               (12u * 1024u * 1024u) /* 0x00C00000 */
#define A830_SHADER_IOVA_ALIGN        128u /* SP_*_BASE 128-byte burst aligned */
#define A830_SURFACE_PITCH_ALIGN      64u  /* RB_*_PITCH / TPL1_A2D_PITCH >> 6 */
#define A830_CONSTLEN_ALIGN_VEC4      4u   /* A7XX/A8XX SP_*_CONST_CONFIG >> 2 */

/* Precomputed A830 (num_ccu = 6, GMEM = 12 MiB) carveouts from fd6_calc_gmem_cache_offsets */
#define A830_SYSMEM_DEPTH_CCU_OFFSET  0x00870000u /* 256 KiB * 6 */
#define A830_SYSMEM_COLOR_CCU_OFFSET  0x009F0000u /* 128 KiB * 6 */
#define A830_SYSMEM_VPC_POS_SIZE      65536u
#define A830_SYSMEM_VPC_POS_OFFSET    0x00AB0000u
#define A830_SYSMEM_VPC_ATTR_SIZE     131072u
#define A830_SYSMEM_VPC_ATTR_OFFSET   0x00B10000u
#define A830_SYSMEM_VPC_BV_POS_SIZE   32768u
#define A830_SYSMEM_VPC_BV_POS_OFFSET 0x00BD0000u

#define A830_GMEM_DEPTH_CCU_OFFSET    0x009CC000u /* 256 KiB * 6, usable GMEM = 10,272,768B */
#define A830_GMEM_COLOR_CCU_OFFSET    0x00B4C000u /* 16 KiB * 6 (EIGHTH) */
#define A830_GMEM_VPC_POS_SIZE        24576u
#define A830_GMEM_VPC_POS_OFFSET      0x00B64000u
#define A830_GMEM_VPC_ATTR_SIZE       49152u
#define A830_GMEM_VPC_ATTR_OFFSET     0x00B88000u
#define A830_GMEM_VPC_BV_POS_SIZE     32768u
#define A830_GMEM_VPC_BV_POS_OFFSET   0x00BD0000u

/* -------------------------------------------------------------------------- */
/* PM4 Type-7 Opcodes (adreno_pm4.xml.h: enum adreno_pm4_type3_packets)      */
/* -------------------------------------------------------------------------- */

enum a830_pm4_opcode {
    A830_CP_NOP                      = 0x10u, /* 16 */
    A830_CP_WAIT_MEM_WRITES          = 0x12u, /* 18 */
    A830_CP_WAIT_FOR_ME              = 0x13u, /* 19 */
    A830_CP_WAIT_TIMESTAMP           = 0x14u, /* 20 */
    A830_CP_THREAD_CONTROL           = 0x17u, /* 23 */
    A830_CP_BV_BR_COUNT_OPS          = 0x1Bu, /* 27 */
    A830_CP_SKIP_IB2_ENABLE_GLOBAL   = 0x1Du, /* 29 */
    A830_CP_SKIP_IB2_ENABLE_LOCAL    = 0x23u, /* 35 (adreno_pm4.xml:500) */
    A830_CP_WAIT_FOR_IDLE            = 0x26u, /* 38 */
    A830_CP_DRAW_INDIRECT            = 0x28u, /* 40 */
    A830_CP_DRAW_INDX_INDIRECT       = 0x29u, /* 41 */
    A830_CP_DRAW_INDIRECT_MULTI      = 0x2Au, /* 42 */
    A830_CP_BLIT                     = 0x2Cu, /* 44 */
    A830_CP_SET_BIN_DATA5_OFFSET     = 0x2Eu, /* 46 */
    A830_CP_SET_BIN_DATA5            = 0x2Fu, /* 47 */
    A830_CP_LOAD_STATE6_GEOM         = 0x32u, /* 50 */
    A830_CP_EXEC_CS                  = 0x33u, /* 51 */
    A830_CP_LOAD_STATE6_FRAG         = 0x34u, /* 52 */
    A830_CP_LOAD_STATE6              = 0x36u, /* 54 */
    A830_CP_DRAW_INDX_OFFSET         = 0x38u, /* 56 */
    A830_CP_REG_TEST                 = 0x39u, /* 57 (adreno_pm4.xml:524) */
    A830_CP_CCHE_INVALIDATE          = 0x3Au, /* 58 */
    A830_CP_WAIT_REG_MEM             = 0x3Cu, /* 60 */
    A830_CP_MEM_WRITE                = 0x3Du, /* 61 */
    A830_CP_REG_TO_MEM               = 0x3Eu, /* 62 (adreno_pm4.xml:302) */
    A830_CP_INDIRECT_BUFFER          = 0x3Fu, /* 63 */
    A830_CP_EXEC_CS_INDIRECT         = 0x41u, /* 65 */
    A830_CP_SET_DRAW_STATE           = 0x43u, /* 67 */
    A830_CP_COND_WRITE5              = 0x45u, /* 69 (adreno_pm4.xml:311) */
    A830_CP_EVENT_WRITE7             = 0x46u, /* 70 (A7xx/A8xx) */
    A830_CP_COND_REG_EXEC            = 0x47u, /* 71 */
    A830_CP_MEM_TO_OC_MEM            = 0x49u, /* 73 (adreno_pm4.xml:652) */
    A830_CP_SET_PSEUDO_REG           = 0x56u, /* 86 (adreno_pm4.xml:485) */
    A830_CP_CONTEXT_REG_BUNCH        = 0x5Cu, /* 92 */
    A830_CP_NON_CONTEXT_REG_BUNCH    = 0x5Du, /* 93 */
    A830_CP_SET_MODE                 = 0x63u, /* 99 */
    A830_CP_SET_VISIBILITY_OVERRIDE  = 0x64u, /* 100 */
    A830_CP_SET_MARKER               = 0x65u  /* 101 */
};

/* -------------------------------------------------------------------------- */
/* PM4 Enums (adreno_pm4.xml.h, adreno_common.xml.h, a6xx_enums.xml.h)        */
/* -------------------------------------------------------------------------- */

enum a830_vgt_event_type {
    A830_EV_DUMMY_EVENT              = 1u,
    A830_EV_RB_DONE_TS               = 22u,
    A830_EV_CCU_INVALIDATE_DEPTH     = 24u, /* 0x18 */
    A830_EV_CCU_INVALIDATE_COLOR     = 25u, /* 0x19 */
    A830_EV_CCU_RESOLVE_CLEAN        = 26u, /* 0x1a (A7xx/A8xx blit clean) */
    A830_EV_CCU_FLUSH_DEPTH          = 28u, /* 0x1c */
    A830_EV_CCU_FLUSH_COLOR          = 29u, /* 0x1d */
    A830_EV_CCU_RESOLVE              = 30u, /* 0x1e */
    A830_EV_CCU_END_RESOLVE_GROUP    = 31u, /* 0x1f */
    A830_EV_CCU_CLEAN_DEPTH          = 32u, /* 0x20 */
    A830_EV_CCU_CLEAN_COLOR          = 33u, /* 0x21 */
    A830_EV_LRZ_CLEAR                = 37u, /* 0x25 */
    A830_EV_LRZ_CACHE_FLUSH          = 38u, /* 0x26 */
    A830_EV_LRZ_CACHE_INVALIDATE     = 40u, /* 0x28 */
    A830_EV_VSC_BINNING_START        = 44u, /* 0x2c */
    A830_EV_VSC_BINNING_END          = 45u, /* 0x2d */
    A830_EV_CACHE_CLEAN              = 49u, /* 0x31 (CHANGED vs A6xx!) */
    A830_EV_CACHE_FLUSH7             = 50u, /* 0x32 */
    A830_EV_CACHE_INVALIDATE7        = 51u, /* 0x33 */
    A830_EV_SUBPASS_SLICE_FENCE      = 54u, /* 0x36 (A8XX- GMEM subpass/fb_fetch slice fence) */
    A830_EV_DEBUG_LABEL              = 63u  /* 0x3f (A6XX- label bookend for A8XX SUBPASS_SLICE_FENCE) */
};

enum a830_gen8_marker {
    A830_RM6_DIRECT_RENDER           = 1u,
    A830_RM6_BIN_VISIBILITY          = 2u,
    A830_RM6_BIN_DIRECT              = 3u,
    A830_RM6_BIN_RENDER_START        = 4u,
    A830_RM6_BIN_END_OF_DRAWS        = 5u,
    A830_RM6_BIN_RESOLVE             = 6u,
    A830_RM6_BIN_RENDER_END          = 7u,
    A830_RM6_COMPUTE                 = 8u,
    A830_RM6_BLIT2DSCALE             = 12u,
    A830_RM7_BIN_VISIBILITY_END      = 15u, /* adreno_pm4.xml:1840 */
    A830_RM8_DEPTH_PASS_START        = 32u,
    A830_RM8_DEPTH_PASS_END          = 33u,
    A830_RM8_SET_RENDER_TARGET       = 34u,
    A830_RM8_PGMEM_ON                = 35u,
    A830_RM8_PGMEM_OFF               = 36u
};

enum a830_cp_thread {
    A830_CP_SET_THREAD_BR            = 1u,
    A830_CP_SET_THREAD_BV            = 2u,
    A830_CP_SET_THREAD_BOTH          = 3u
};

/* adreno_pm4.xml:1924-1926 */
enum a830_cp_pseudo_reg {
    A830_PSEUDO_VSC_PIPE_DATA_DRAW_BASE = 8u,
    A830_PSEUDO_VSC_SIZE_BASE           = 9u,
    A830_PSEUDO_VSC_PIPE_DATA_PRIM_BASE = 10u,
};

/* adreno_pm4.xml:1102-1111 (CP_SET_DRAW_STATE word 0) */
#define A830_CP_SET_DRAW_STATE_DIRTY       (UINT32_C(1) << 16)
#define A830_CP_SET_DRAW_STATE_DISABLE     (UINT32_C(1) << 17)
#define A830_CP_SET_DRAW_STATE_DISABLE_ALL (UINT32_C(1) << 18)
#define A830_CP_SET_DRAW_STATE_BINNING     (UINT32_C(1) << 20)
#define A830_CP_SET_DRAW_STATE_GMEM        (UINT32_C(1) << 21)
#define A830_CP_SET_DRAW_STATE_SYSMEM      (UINT32_C(1) << 22)
#define A830_CP_SET_DRAW_STATE_GROUP_ID(g) (((uint32_t)(g) & 0x3Fu) << 24)

/* adreno_pm4.xml:1219, 1496-1515, 1975-1980, 2010-2038 */
#define A830_CP_SET_BIN_DATA5_ABS_MASK     (UINT32_C(1) << 28)
#define A830_COND_WRITE_GE                 UINT32_C(5)
#define A830_POLL_REGISTER                 UINT32_C(0)
#define A830_COND_WRITE_MEMORY             (UINT32_C(1) << 8)
#define A830_REG_TEST_SOURCE_OC_MEM        (UINT32_C(1) << 18)
#define A830_REG_TEST_SKIP_WFM             (UINT32_C(1) << 25)
#define A830_COND_EXEC_PRED_TEST           (UINT32_C(1) << 28)
#define A830_COND_EXEC_SKIP_WFM            (UINT32_C(1) << 23)

#define A830_CP_THREAD_CONTROL_CONCURRENT_BIN_DISABLE (1u << 27)
#define A830_CP_THREAD_CONTROL_SYNC_THREADS           (1u << 31)

enum a830_cp_blit_cmd {
    A830_BLIT_OP_FILL                = 0u,
    A830_BLIT_OP_COPY                = 1u,
    A830_BLIT_OP_SCALE               = 3u
};

enum a830_event_write_dst {
    A830_EV_DST_RAM                  = 0u,
    A830_EV_DST_ONCHIP               = 1u
};

enum a830_a6xx_blit_event_type {
    A830_BLIT_EVENT_STORE            = 0u,
    A830_BLIT_EVENT_STORE_AND_CLEAR  = 1u,
    A830_BLIT_EVENT_CLEAR            = 2u,
    A830_BLIT_EVENT_LOAD             = 3u
};

enum a830_a7xx_blit_clear_mode {
    A830_CLEAR_MODE_SYSMEM           = 0u,
    A830_CLEAR_MODE_GMEM             = 1u
};

enum a830_a6xx_format {
    A830_FMT6_A8_UNORM               = 2u,
    A830_FMT6_8_UNORM                = 3u,
    A830_FMT6_8_SNORM                = 4u,
    A830_FMT6_8_UINT                 = 5u,
    A830_FMT6_8_SINT                 = 6u,
    A830_FMT6_4_4_4_4_UNORM          = 8u,
    A830_FMT6_5_5_5_1_UNORM          = 10u,
    A830_FMT6_1_5_5_5_UNORM          = 12u,
    A830_FMT6_5_6_5_UNORM            = 14u,
    A830_FMT6_8_8_UNORM              = 15u,
    A830_FMT6_8_8_SNORM              = 16u,
    A830_FMT6_8_8_UINT               = 17u,
    A830_FMT6_8_8_SINT               = 18u,
    A830_FMT6_16_UNORM               = 21u,
    A830_FMT6_16_SNORM               = 22u,
    A830_FMT6_16_FLOAT               = 23u,
    A830_FMT6_16_UINT                = 24u,
    A830_FMT6_16_SINT                = 25u,
    A830_FMT6_8_8_8_8_UNORM          = 48u,
    A830_FMT6_8_8_8_8_SNORM          = 50u,
    A830_FMT6_8_8_8_8_UINT           = 51u,
    A830_FMT6_8_8_8_8_SINT           = 52u,
    A830_FMT6_10_10_10_2_UNORM       = 54u,
    A830_FMT6_10_10_10_2_UNORM_DEST  = 55u,
    A830_FMT6_10_10_10_2_UINT        = 58u,
    A830_FMT6_11_11_10_FLOAT         = 66u,
    A830_FMT6_16_16_UNORM            = 67u,
    A830_FMT6_16_16_SNORM            = 68u,
    A830_FMT6_16_16_FLOAT            = 69u,
    A830_FMT6_16_16_UINT             = 70u,
    A830_FMT6_16_16_SINT             = 71u,
    A830_FMT6_32_FLOAT               = 74u,
    A830_FMT6_32_UINT                = 75u,
    A830_FMT6_32_SINT                = 76u,
    A830_FMT6_16_16_16_16_UNORM      = 96u,
    A830_FMT6_16_16_16_16_SNORM      = 97u,
    A830_FMT6_16_16_16_16_FLOAT      = 98u,
    A830_FMT6_16_16_16_16_UINT       = 99u,
    A830_FMT6_16_16_16_16_SINT       = 100u,
    A830_FMT6_32_32_FLOAT            = 103u,
    A830_FMT6_32_32_UINT             = 104u,
    A830_FMT6_32_32_SINT             = 105u,
    A830_FMT6_32_32_32_FLOAT         = 116u,
    A830_FMT6_32_32_32_32_FLOAT      = 130u,
    A830_FMT6_32_32_32_32_UINT       = 131u,
    A830_FMT6_32_32_32_32_SINT       = 132u,
    /* fix14 §1A.2: ASTC 2D block formats (a6xx.xml `hz_format`/`tex_fmt` 0xC1..0xCE), same
     * numbering the A830 descriptor builder uses (PM4_A830_FMT_ASTC_*). */
    A830_FMT6_ASTC_4x4               = 0xC1u,
    A830_FMT6_ASTC_5x4               = 0xC2u,
    A830_FMT6_ASTC_5x5               = 0xC3u,
    A830_FMT6_ASTC_6x5               = 0xC4u,
    A830_FMT6_ASTC_6x6               = 0xC5u,
    A830_FMT6_ASTC_8x5               = 0xC6u,
    A830_FMT6_ASTC_8x6               = 0xC7u,
    A830_FMT6_ASTC_8x8               = 0xC8u,
    A830_FMT6_ASTC_10x5              = 0xC9u,
    A830_FMT6_ASTC_10x6              = 0xCAu,
    A830_FMT6_ASTC_10x8              = 0xCBu,
    A830_FMT6_ASTC_10x10             = 0xCCu,
    A830_FMT6_ASTC_12x10             = 0xCDu,
    A830_FMT6_ASTC_12x12             = 0xCEu,
    A830_FMT6_NONE                   = 255u
};

enum a830_a6xx_depth_format {
    A830_DEPTH6_NONE                 = 0u,
    A830_DEPTH6_16                   = 1u,
    A830_DEPTH6_24_8                 = 2u,
    A830_DEPTH6_32                   = 4u
};

enum a830_a6xx_tile_mode {
    A830_TILE6_LINEAR                = 0u,
    A830_TILE6_2                     = 2u,
    A830_TILE6_3                     = 3u
};

enum a830_a3xx_color_swap {
    A830_SWAP_WZYX                   = 0u, /* RGBA memory order */
    A830_SWAP_WXYZ                   = 1u, /* BGRA memory order */
    A830_SWAP_ZYXW                   = 2u,
    A830_SWAP_XYZW                   = 3u
};

enum a830_a6xx_2d_ifmt {
    A830_R2D_UNORM8                  = 0u,
    A830_R2D_UNORM8_SRGB             = 1u,
    A830_R2D_SNORM8                  = 2u,
    A830_R2D_FLOAT16                 = 3u,
    A830_R2D_FLOAT32                 = 4u,
    A830_R2D_INT8                    = 5u,
    A830_R2D_INT16                   = 6u,
    A830_R2D_INT32                   = 7u
};

enum a830_a6xx_sp_a2d_ifmt_type {
    A830_OUTPUT_IFMT_2D_FLOAT        = 0u,
    A830_OUTPUT_IFMT_2D_SINT         = 1u,
    A830_OUTPUT_IFMT_2D_UINT         = 2u
};

enum a830_a6xx_tex_type {
    A830_TEX_1D                      = 0u,
    A830_TEX_2D                      = 1u,
    A830_TEX_CUBE                    = 2u,
    A830_TEX_3D                      = 3u,
    A830_TEX_BUFFER                  = 4u,
    A830_TEX_IMG_BUFFER              = 5u
};

enum a830_a6xx_render_mode {
    A830_RENDERING_PASS              = 0u,
    A830_BINNING_PASS                = 1u
};

enum a830_a6xx_polygon_mode {
    A830_POLYMODE6_POINTS            = 1u,
    A830_POLYMODE6_LINES             = 2u,
    A830_POLYMODE6_TRIANGLES         = 3u
};

enum a830_a6xx_ccu_cache_size {
    A830_CCU_CACHE_SIZE_FULL         = 0u,
    A830_CCU_CACHE_SIZE_HALF         = 1u,
    A830_CCU_CACHE_SIZE_QUARTER      = 2u,
    A830_CCU_CACHE_SIZE_EIGHTH       = 3u
};

enum a830_pc_di_primtype {
    A830_DI_PT_NONE                  = 0u,
    A830_DI_PT_POINTLIST_PSIZE       = 1u,
    A830_DI_PT_LINELIST              = 2u,
    A830_DI_PT_LINESTRIP             = 3u,
    A830_DI_PT_TRILIST               = 4u,
    A830_DI_PT_TRIFAN                = 5u,
    A830_DI_PT_TRISTRIP              = 6u,
    A830_DI_PT_RECTLIST              = 8u,
    A830_DI_PT_POINTLIST             = 9u
};

enum a830_pc_di_src_sel {
    A830_DI_SRC_SEL_DMA              = 0u,
    A830_DI_SRC_SEL_IMMEDIATE        = 1u,
    A830_DI_SRC_SEL_AUTO_INDEX       = 2u,
    A830_DI_SRC_SEL_AUTO_XFB         = 3u
};

enum a830_pc_di_vis_cull_mode {
    A830_IGNORE_VISIBILITY           = 0u,
    A830_USE_VISIBILITY              = 1u
};

enum a830_a4xx_index_size {
    A830_INDEX4_SIZE_8_BIT           = 0u,
    A830_INDEX4_SIZE_16_BIT          = 1u,
    A830_INDEX4_SIZE_32_BIT          = 2u
};

enum a830_a6xx_state_block {
    A830_SB6_VS_TEX                  = 0u,
    A830_SB6_FS_TEX                  = 4u,
    A830_SB6_CS_TEX                  = 5u,
    A830_SB6_VS_SHADER               = 8u,
    A830_SB6_HS_SHADER               = 9u,
    A830_SB6_DS_SHADER               = 10u,
    A830_SB6_GS_SHADER               = 11u,
    A830_SB6_FS_SHADER               = 12u,
    A830_SB6_CS_SHADER               = 13u,
    A830_SB6_UAV                     = 14u,
    A830_SB6_CS_UAV                  = 15u
};

enum a830_a6xx_state_type {
    A830_ST6_SHADER                  = 0u,
    A830_ST6_CONSTANTS               = 1u,
    A830_ST6_UBO                     = 2u,
    A830_ST6_UAV                     = 3u
};

enum a830_a6xx_state_src {
    A830_SS6_DIRECT                  = 0u,
    A830_SS6_BINDLESS                = 1u,
    A830_SS6_INDIRECT                = 2u,
    A830_SS6_UBO                     = 3u
};

enum a830_a6xx_isam_mode {
    A830_ISAMMODE_CL                 = 1u,
    A830_ISAMMODE_GL                 = 2u
};

enum a830_adreno_compare_func {
    A830_FUNC_NEVER                  = 0u,
    A830_FUNC_LESS                   = 1u,
    A830_FUNC_EQUAL                  = 2u,
    A830_FUNC_LEQUAL                 = 3u,
    A830_FUNC_GREATER                = 4u,
    A830_FUNC_NOTEQUAL               = 5u,
    A830_FUNC_GEQUAL                 = 6u,
    A830_FUNC_ALWAYS                 = 7u
};

/* M2 Stencil, Blend, Texture/Sampler & Compute Enums (Mesa cecc0e9 XML) */
enum a830_a3xx_stencil_op {
    A830_STENCIL6_KEEP               = 0u,
    A830_STENCIL6_ZERO               = 1u,
    A830_STENCIL6_REPLACE            = 2u,
    A830_STENCIL6_INCR_CLAMP         = 3u,
    A830_STENCIL6_DECR_CLAMP         = 4u,
    A830_STENCIL6_INVERT             = 5u,
    A830_STENCIL6_INCR_WRAP          = 6u,
    A830_STENCIL6_DECR_WRAP          = 7u
};

enum a830_a3xx_rb_blend_opcode {
    A830_BLEND_DST_PLUS_SRC          = 0u,
    A830_BLEND_SRC_MINUS_DST         = 1u,
    A830_BLEND_DST_MINUS_SRC         = 2u,
    A830_BLEND_MIN_DST_SRC           = 3u,
    A830_BLEND_MAX_DST_SRC           = 4u
};

enum a830_rb_factor {
    A830_FACTOR_ZERO                     = 0u,
    A830_FACTOR_ONE                      = 1u,
    A830_FACTOR_SRC_COLOR                = 4u,
    A830_FACTOR_ONE_MINUS_SRC_COLOR      = 5u,
    A830_FACTOR_SRC_ALPHA                = 6u,
    A830_FACTOR_ONE_MINUS_SRC_ALPHA      = 7u,
    A830_FACTOR_DST_COLOR                = 8u,
    A830_FACTOR_ONE_MINUS_DST_COLOR      = 9u,
    A830_FACTOR_DST_ALPHA                = 10u,
    A830_FACTOR_ONE_MINUS_DST_ALPHA      = 11u,
    A830_FACTOR_CONSTANT_COLOR           = 12u,
    A830_FACTOR_ONE_MINUS_CONSTANT_COLOR = 13u,
    A830_FACTOR_CONSTANT_ALPHA           = 14u,
    A830_FACTOR_ONE_MINUS_CONSTANT_ALPHA = 15u,
    A830_FACTOR_SRC_ALPHA_SATURATE       = 16u,
    A830_FACTOR_SRC1_COLOR               = 20u,
    A830_FACTOR_ONE_MINUS_SRC1_COLOR     = 21u,
    A830_FACTOR_SRC1_ALPHA               = 22u,
    A830_FACTOR_ONE_MINUS_SRC1_ALPHA     = 23u
};

enum a830_a6xx_tex_filter {
    A830_TEX_NEAREST                 = 0u,
    A830_TEX_LINEAR                  = 1u,
    A830_TEX_ANISO                   = 2u,
    A830_TEX_CUBIC                   = 3u
};

enum a830_a6xx_tex_clamp {
    A830_TEX_REPEAT                  = 0u,
    A830_TEX_CLAMP_TO_EDGE           = 1u,
    A830_TEX_MIRROR_REPEAT           = 2u,
    A830_TEX_CLAMP_TO_BORDER         = 3u,
    A830_TEX_MIRROR_CLAMP            = 4u
};

enum a830_a6xx_tex_aniso {
    A830_TEX_ANISO_1                 = 0u,
    A830_TEX_ANISO_2                 = 1u,
    A830_TEX_ANISO_4                 = 2u,
    A830_TEX_ANISO_8                 = 3u,
    A830_TEX_ANISO_16                = 4u
};

enum a830_a6xx_reduction_mode {
    A830_REDUCTION_MODE_AVERAGE      = 0u,
    A830_REDUCTION_MODE_MIN          = 1u,
    A830_REDUCTION_MODE_MAX          = 2u
};

enum a830_a6xx_fast_border_color {
    A830_BORDER_COLOR_0_0_0_0        = 0u,
    A830_BORDER_COLOR_0_0_0_1        = 1u,
    A830_BORDER_COLOR_1_1_1_0        = 2u,
    A830_BORDER_COLOR_1_1_1_1        = 3u
};

enum a830_gen8_tex_swiz {
    A830_GEN8_SWIZ_IDENTITY          = 0u,
    A830_GEN8_SWIZ_ZERO              = 1u,
    A830_GEN8_SWIZ_ONE               = 2u,
    A830_GEN8_SWIZ_X                 = 3u,
    A830_GEN8_SWIZ_Y                 = 4u,
    A830_GEN8_SWIZ_Z                 = 5u,
    A830_GEN8_SWIZ_W                 = 6u
};

enum a830_a3xx_msaa_samples {
    A830_MSAA_ONE                    = 0u,
    A830_MSAA_TWO                    = 1u,
    A830_MSAA_FOUR                   = 2u,
    A830_MSAA_EIGHT                  = 3u
};

enum a830_a6xx_const_ram_mode {
    A830_CONSTLEN_128                = 0u,
    A830_CONSTLEN_192                = 1u,
    A830_CONSTLEN_256                = 2u,
    A830_CONSTLEN_512                = 3u
};

enum a830_a7xx_workitem_rast_order {
    A830_WORKITEMRASTORDER_LINEAR    = 0u,
    A830_WORKITEMRASTORDER_TILED     = 1u
};

enum a830_a6xx_ztest_mode {
    A830_EARLY_Z                     = 0u,
    A830_LATE_Z                      = 1u,
    A830_EARLY_Z_LATE_Z              = 2u,
    A830_INVALID_ZTEST               = 3u
};

#define A830_TEX_DESC_DWORDS        16u
#define A830_SAMP_DESC_DWORDS       4u
#define A830_CS_SHARED_MEM_MAX      32768u
#define A830_CS_MAX_THREADS_PER_TG  1024u

/* -------------------------------------------------------------------------- */
/* Verified A8XX (Gen8) & Shared A6XX/A7XX Register Offsets (dword addresses) */
/* -------------------------------------------------------------------------- */

/* GRAS (A8XX-relocated blocks verified against a6xx.xml.h) */
#define A830_REG_GRAS_CL_INTERP_CNTL                0x00008080u
#define A830_REG_GRAS_LRZ_CB_CNTL                   0x00008101u
#define A830_REG_GRAS_LRZ_PS_INPUT_CNTL             0x00008102u
#define A830_REG_GRAS_LRZ_MRT_BUFFER_INFO_0         0x00008103u
#define A830_REG_GRAS_LRZ_BUFFER_BASE               0x00008104u
#define A830_REG_A6XX_GRAS_LRZ_FAST_CLEAR_BUFFER_BASE    0x00008106u
#define A830_REG_GRAS_LRZ_BUFFER_PITCH              0x00008108u
#define A830_REG_A7XX_GRAS_LRZ_CNTL                      0x00008100u
#define A830_REG_A6XX_GRAS_LRZ_PS_SAMPLEFREQ_CNTL        0x00008109u
#define A830_REG_A6XX_GRAS_LRZ_VIEW_INFO                 0x0000810Au
#define A830_REG_A7XX_GRAS_LRZ_CNTL2                     0x0000810Bu
#define A830_REG_GRAS_LRZ_DEPTH_CLEAR               0x0000810Du
#define A830_REG_GRAS_LRZ_DEPTH_BUFFER_INFO         0x0000810Fu
#define A830_REG_GRAS_LRZ_BUFFER_SLICE_PITCH        0x00008110u
#define A830_REG_A7XX_GRAS_LRZ_DEPTH_BUFFER_INFO         0x00008113u
#define A830_REG_GRAS_SU_DEPTH_CNTL                 0x00008086u
#define A830_REG_GRAS_SU_STENCIL_CNTL               0x00008087u
#define A830_REG_GRAS_SU_RENDER_CNTL                0x00008088u
#define A830_REG_GRAS_SU_DEPTH_PLANE_CNTL           0x00008089u
#define A830_REG_GRAS_SU_POLY_OFFSET_SCALE          0x0000808Au
#define A830_REG_GRAS_SU_POLY_OFFSET_OFFSET         0x0000808Bu
#define A830_REG_GRAS_SU_POLY_OFFSET_OFFSET_CLAMP   0x0000808Cu
#define A830_REG_GRAS_SU_DEPTH_BUFFER_INFO          0x0000808Du
#define A830_REG_VSC_BIN_SIZE                       0x00000C02u
#define A830_REG_VSC_SIZE_BASE                      0x00000C03u
#define A830_REG_VSC_EXPANDED_BIN_CNTL              0x00000C06u
#define A830_REG_VSC_PIPE_CONFIG_REG(i)             (0x00000C10u + (uint32_t)(i))
#define A830_REG_VSC_PIPE_DATA_PRIM_BASE            0x00000C30u
#define A830_REG_VSC_PIPE_DATA_PRIM_STRIDE          0x00000C32u
#define A830_REG_VSC_PIPE_DATA_PRIM_LENGTH          0x00000C33u
#define A830_REG_VSC_PIPE_DATA_DRAW_BASE            0x00000C34u
#define A830_REG_VSC_PIPE_DATA_DRAW_STRIDE          0x00000C36u
#define A830_REG_VSC_PIPE_DATA_DRAW_LENGTH          0x00000C37u
#define A830_REG_VSC_CHANNEL_VISIBILITY(i)          (0x00000C38u + (uint32_t)(i))
#define A830_REG_VSC_PIPE_DATA_PRIM_SIZE(i)         (0x00000C58u + (uint32_t)(i))
#define A830_REG_VSC_PIPE_DATA_DRAW_SIZE(i)         (0x00000C78u + (uint32_t)(i))
#define A830_REG_VSC_UNKNOWN_0D08                   0x00000D08u
#define A830_REG_GRAS_CL_VIEWPORT_ZCLAMP(i)         (0x000080C0u + 2u * (uint32_t)(i))
#define A830_REG_GRAS_CL_CNTL                       0x00008200u
#define A830_REG_GRAS_CL_ARRAY_SIZE                 0x00008204u
#define A830_REG_GRAS_CL_GUARDBAND_CLIP_ADJ         0x00008205u
#define A830_REG_GRAS_BIN_FOVEAT                    0x00008206u
#define A830_REG_GRAS_VRS_CONFIG                    0x00008208u
#define A830_REG_GRAS_SU_CNTL                       0x00008209u
#define A830_GEN8_GRAS_SU_CNTL_CULL_FRONT                0x00000001u
#define A830_GEN8_GRAS_SU_CNTL_CULL_BACK                 0x00000002u
#define A830_GEN8_GRAS_SU_CNTL_FRONT_CW                  0x00000004u
#define A830_GEN8_GRAS_SU_CNTL_POLY_OFFSET               0x00000800u
#define A830_REG_GRAS_SU_POINT_MINMAX               0x0000820Au
#define A830_REG_GRAS_SU_POINT_SIZE                 0x0000820Bu
#define A830_REG_GRAS_SU_STEREO_CNTL                0x0000820Cu
#define A830_REG_GRAS_SU_CONSERVATIVE_RAS_CNTL      0x0000820Du
#define A830_REG_GRAS_SU_VS_SIV_CNTL                0x0000820Eu
#define A830_REG_GRAS_RAST_CNTL                     0x00008211u
#define A830_REG_GRAS_LRZ_CNTL                      0x00008212u
#define A830_REG_GRAS_MODE_CNTL                     0x00008213u
#define A830_REG_GRAS_BIN_FOVEAT_XY(i)              (0x00008220u + (uint32_t)(i))
#define A830_REG_GRAS_BIN_FOVEAT_XY_FDM(i)          (0x00008228u + (uint32_t)(i))
#define A830_REG_GRAS_SC_CNTL                       0x00008230u
#define A830_REG_GRAS_SC_BIN_CNTL                   0x00008231u
#define A830_REG_GRAS_SC_RAS_MSAA_CNTL              0x00008232u
#define A830_REG_GRAS_SC_DEST_MSAA_CNTL             0x00008233u
#define A830_REG_GRAS_SC_SCREEN_SCISSOR_CNTL        0x00008234u
#define A830_REG_GRAS_SC_WINDOW_SCISSOR_TL          0x00008235u
#define A830_REG_GRAS_SC_WINDOW_SCISSOR_BR          0x00008236u
#define A830_REG_GRAS_SC_MSAA_SAMPLE_POS_CNTL       0x00008237u
#define A830_REG_GRAS_SC_SCREEN_SCISSOR(i)          (0x00008240u + 2u * (uint32_t)(i))
#define A830_REG_GRAS_SC_VIEWPORT_SCISSOR(i)        (0x00008270u + 2u * (uint32_t)(i))
#define A830_REG_GRAS_CL_VIEWPORT(i)                (0x000082D0u + 6u * (uint32_t)(i))
#define A830_REG_GRAS_A2D_BLT_CNTL                  0x00008500u
#define A830_REG_GRAS_A2D_SRC_XMIN                  0x00008501u
#define A830_REG_GRAS_A2D_SRC_XMAX                  0x00008502u
#define A830_REG_GRAS_A2D_SRC_YMIN                  0x00008503u
#define A830_REG_GRAS_A2D_SRC_YMAX                  0x00008504u
#define A830_REG_GRAS_A2D_DEST_TL                   0x00008505u
#define A830_REG_GRAS_A2D_DEST_BR                   0x00008506u
#define A830_REG_GRAS_A2D_SCISSOR_TL                0x00008507u
#define A830_REG_GRAS_A2D_SCISSOR_BR                0x00008508u

/* RB */
#define A830_REG_RB_CNTL                            0x00008800u
#define A830_REG_A7XX_RB_RENDER_CNTL                     0x00008801u
#define A830_REG_A6XX_RB_RAS_MSAA_CNTL                   0x00008802u
#define A830_REG_A6XX_RB_DEST_MSAA_CNTL                  0x00008803u
#define A830_REG_A6XX_RB_MSAA_SAMPLE_POS_CNTL            0x00008804u
#define A830_REG_A6XX_RB_INTERP_CNTL                     0x00008809u
#define A830_REG_A6XX_RB_PS_INPUT_CNTL                   0x0000880Au
#define A830_REG_A6XX_RB_PS_OUTPUT_CNTL                  0x0000880Bu
#define A830_A6XX_RB_PS_OUTPUT_CNTL_DUAL_COLOR_IN_ENABLE (1u << 0)
#define A830_A6XX_RB_PS_OUTPUT_CNTL_FRAG_WRITES_Z        (1u << 1)
#define A830_A6XX_RB_PS_OUTPUT_CNTL_FRAG_WRITES_SAMPMASK (1u << 2)
#define A830_A6XX_RB_PS_OUTPUT_CNTL_FRAG_WRITES_STENCILREF (1u << 3)
#define A830_REG_A6XX_RB_PS_MRT_CNTL                     0x0000880Cu
#define A830_REG_A6XX_RB_PS_OUTPUT_MASK                  0x0000880Du
#define A830_REG_A6XX_RB_DITHER_CNTL                     0x0000880Eu
#define A830_REG_A6XX_RB_SRGB_CNTL                       0x0000880Fu
#define A830_REG_A6XX_RB_PS_SAMPLEFREQ_CNTL              0x00008810u
#define A830_REG_A6XX_RB_MODE_CNTL                       0x00008811u
#define A830_REG_A7XX_RB_BUFFER_CNTL                     0x00008812u
#define A830_A7XX_RB_BUFFER_CNTL_Z_SYSMEM                0x00000001u
#define A830_A7XX_RB_BUFFER_CNTL_S_SYSMEM                0x00000002u
#define A830_A7XX_RB_BUFFER_CNTL_RT_SYSMEM(i)            (1u << (2u + (uint32_t)(i)))
#define A830_A7XX_RB_BUFFER_CNTL_Z_FULL_IN_GMEM          0x00000400u
#define A830_A7XX_RB_BUFFER_CNTL_S_FULL_IN_GMEM          0x00000800u
#define A830_A7XX_RB_BUFFER_CNTL_RT_FULL_IN_GMEM(i)      (1u << (12u + (uint32_t)(i)))
#define A830_REG_RB_DEPTH_GMEM_DIMENSION            0x00008813u
#define A830_REG_RB_STENCIL_GMEM_DIMENSION          0x00008814u
#define A830_REG_RB_RESOLVE_GMEM_DIMENSION          0x00008815u
#define A830_REG_RB_RESOLVE_CR_CNTL                 0x00008816u
#define A830_REG_A6XX_RB_UNKNOWN_8818                    0x00008818u
#define A830_REG_A6XX_RB_UNKNOWN_8819                    0x00008819u
#define A830_REG_A6XX_RB_UNKNOWN_881A                    0x0000881Au
#define A830_REG_A6XX_RB_UNKNOWN_881B                    0x0000881Bu
#define A830_REG_A6XX_RB_UNKNOWN_881C                    0x0000881Cu
#define A830_REG_A6XX_RB_UNKNOWN_881D                    0x0000881Du
#define A830_REG_A6XX_RB_UNKNOWN_881E                    0x0000881Eu
#define A830_REG_RB_PS_CNTL                         0x0000881Fu
#define A830_REG_A6XX_RB_MRT_CONTROL(i)                  (0x00008820u + 8u * (uint32_t)(i))
#define A830_REG_A6XX_RB_MRT_BLEND_CONTROL(i)            (0x00008821u + 8u * (uint32_t)(i))
#define A830_REG_A6XX_RB_MRT_BUF_INFO(i)                 (0x00008822u + 8u * (uint32_t)(i))
#define A830_REG_A6XX_RB_MRT_PITCH(i)                    (0x00008823u + 8u * (uint32_t)(i))
#define A830_REG_A6XX_RB_MRT_ARRAY_PITCH(i)              (0x00008824u + 8u * (uint32_t)(i))
#define A830_REG_A6XX_RB_MRT_BASE(i)                     (0x00008825u + 8u * (uint32_t)(i))
#define A830_REG_A6XX_RB_MRT_BASE_GMEM(i)                (0x00008827u + 8u * (uint32_t)(i))
#define A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32         0x00008860u
#define A830_REG_A6XX_RB_BLEND_CONSTANT_GREEN_FP32       0x00008861u
#define A830_REG_A6XX_RB_BLEND_CONSTANT_BLUE_FP32        0x00008862u
#define A830_REG_A6XX_RB_BLEND_CONSTANT_ALPHA_FP32       0x00008863u
#define A830_REG_A6XX_RB_ALPHA_TEST_CNTL                 0x00008864u
#define A830_REG_A6XX_RB_BLEND_CNTL                      0x00008865u
#define A830_REG_RB_LB_PARAM_LIMIT                  0x00008866u
#define A830_REG_A6XX_RB_DEPTH_PLANE_CNTL                0x00008870u
#define A830_REG_A6XX_RB_DEPTH_CNTL                      0x00008871u
#define A830_REG_A6XX_RB_DEPTH_BUFFER_INFO               0x00008872u
#define A830_REG_A6XX_RB_DEPTH_BUFFER_PITCH              0x00008873u
#define A830_REG_A6XX_RB_DEPTH_BUFFER_ARRAY_PITCH        0x00008874u
#define A830_REG_A6XX_RB_DEPTH_BUFFER_BASE               0x00008875u
#define A830_REG_A6XX_RB_DEPTH_GMEM_BASE                 0x00008877u
#define A830_REG_A6XX_RB_DEPTH_BOUND_MIN                 0x00008878u
#define A830_REG_A6XX_RB_DEPTH_BOUND_MAX                 0x00008879u
#define A830_REG_A6XX_RB_STENCIL_CNTL                    0x00008880u
#define A830_REG_A6XX_RB_STENCIL_BUFFER_INFO             0x00008881u
#define A830_REG_A6XX_RB_STENCIL_BUFFER_PITCH            0x00008882u
#define A830_REG_A6XX_RB_STENCIL_BUFFER_ARRAY_PITCH      0x00008883u
#define A830_REG_A6XX_RB_STENCIL_BUFFER_BASE             0x00008884u
#define A830_REG_A6XX_RB_STENCIL_GMEM_BASE               0x00008886u
#define A830_REG_A6XX_RB_STENCIL_REF_CNTL                0x00008887u
#define A830_REG_A6XX_RB_STENCIL_MASK                    0x00008888u
#define A830_REG_A6XX_RB_STENCIL_WRITE_MASK              0x00008889u
#define A830_REG_A6XX_RB_WINDOW_OFFSET                   0x00008890u
#define A830_REG_A6XX_RB_SAMPLE_COUNTER_CNTL             0x00008891u
#define A830_REG_A6XX_RB_LRZ_CNTL                        0x00008898u
#define A830_REG_A7XX_RB_LRZ_CNTL2                       0x00008899u
#define A830_REG_RB_RESOLVE_GMEM_PARTITION          0x000088AFu
#define A830_REG_RB_VIEWPORT_ZCLAMP_MIN(i)          (0x000088B0u + (uint32_t)(i))
#define A830_REG_RB_VIEWPORT_ZCLAMP_MAX(i)          (0x000088C0u + (uint32_t)(i))
#define A830_REG_A6XX_RB_RESOLVE_CNTL_0                  0x000088D0u
#define A830_REG_A6XX_RB_RESOLVE_CNTL_1                  0x000088D1u
#define A830_REG_A6XX_RB_RESOLVE_CNTL_2                  0x000088D2u
#define A830_REG_RB_RESOLVE_CNTL_3                  0x000088D3u
#define A830_REG_A6XX_RB_RESOLVE_WINDOW_OFFSET           0x000088D4u
#define A830_REG_A6XX_RB_RESOLVE_GMEM_BUFFER_INFO        0x000088D5u
#define A830_REG_A6XX_RB_RESOLVE_GMEM_BUFFER_BASE        0x000088D6u
#define A830_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO      0x000088D7u
#define A830_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_BASE      0x000088D8u
#define A830_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_PITCH     0x000088DAu
#define A830_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_ARRAY_PITCH 0x000088DBu
#define A830_REG_A6XX_RB_RESOLVE_SYSTEM_FLAG_BUFFER_BASE 0x000088DCu
#define A830_REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0         0x000088DFu
#define A830_REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW1         0x000088E0u
#define A830_REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW2         0x000088E1u
#define A830_REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW3         0x000088E2u
#define A830_REG_A6XX_RB_RESOLVE_OPERATION               0x000088E3u
#define A830_GEN8_RB_RESOLVE_BUFFER_ID_DEPTH             0x8u
#define A830_GEN8_RB_RESOLVE_BUFFER_ID_STENCIL           0x9u
#define A830_REG_A7XX_RB_CLEAR_TARGET                    0x000088E4u
#define A830_REG_RB_CCU_CACHE_CNTL                  0x000088E5u
#define A830_REG_RB_RESOLVE_GMEM_BUFFER_CNTL        0x000088E6u
#define A830_GEN8_RB_RESOLVE_GMEM_BUFFER_CNTL_FULL_IN_GMEM 0x00000001u
#define A830_REG_RB_RESOLVE_CNTL_4                  0x000088F0u
#define A830_REG_RB_RESOLVE_CNTL_5                  0x000088F1u
#define A830_REG_A6XX_RB_VRS_CONFIG                      0x000088F4u
#define A830_REG_RB_BIN_FOVEAT                      0x000088F5u
#define A830_REG_A6XX_RB_DEPTH_FLAG_BUFFER_BASE          0x00008900u
#define A830_REG_A6XX_RB_DEPTH_FLAG_BUFFER_PITCH         0x00008902u
#define A830_REG_A6XX_RB_COLOR_FLAG_BUFFER(i)            (0x00008903u + 3u * (uint32_t)(i))
#define A830_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE       0x00008C20u
#define A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE     0x0000B2CAu
#define A830_REG_RB_MRT_GMEM_DIMENSION(i)           (0x00008930u + (uint32_t)(i))
#define A830_REG_RB_BIN_FOVEAT_XY_FDM(i)            (0x00008960u + (uint32_t)(i))
#define A830_REG_A6XX_RB_A2D_BLT_CNTL                    0x00008C00u
#define A830_REG_A6XX_RB_A2D_PIXEL_CNTL                  0x00008C01u
#define A830_REG_A6XX_RB_A2D_DEST_BUFFER_INFO            0x00008C17u
#define A830_REG_A6XX_RB_A2D_DEST_BUFFER_BASE            0x00008C18u
#define A830_REG_A6XX_RB_A2D_DEST_BUFFER_PITCH           0x00008C1Au
#define A830_REG_A6XX_RB_A2D_CLEAR_COLOR_DW0             0x00008C2Cu

/* VPC (A8XX renumbered) */
#define A830_REG_VPC_SO_MAPPING_WPTR                0x00009180u
#define A830_REG_VPC_VARYING_INTERP_MODE(i)         (0x00009240u + (uint32_t)(i))
#define A830_REG_VPC_VARYING_REPLACE_MODE(i)        (0x00009248u + (uint32_t)(i))
#define A830_REG_VPC_VARYING_LM_TRANSFER_CNTL(i)    (0x00009252u + (uint32_t)(i))
#define A830_REG_VPC_VS_CNTL                        0x00009300u
#define A830_REG_VPC_GS_CNTL                        0x00009301u
#define A830_REG_VPC_DS_CNTL                        0x00009302u
#define A830_REG_VPC_PS_CNTL                        0x00009303u
#define A830_REG_VPC_SO_CNTL                        0x00009304u
#define A830_REG_VPC_SO_OVERRIDE                    0x00009305u
#define A830_REG_VPC_PS_RAST_CNTL                   0x00009306u
#define A830_REG_VPC_VS_CLIP_CULL_CNTL              0x00009307u
#define A830_REG_VPC_VS_SIV_CNTL                    0x0000930Au
#define A830_REG_VPC_RAST_STREAM_CNTL               0x0000930Du
#define A830_REG_VPC_RAST_CNTL                      0x0000930Eu
#define A830_REG_VPC_PC_CNTL                        0x0000930Fu
#define A830_REG_VPC_REPLACE_MODE_CNTL              0x00009310u
#define A830_REG_VPC_ROTATION_CNTL                  0x00009312u
#define A830_REG_VPC_ATTR_BUF_GMEM_SIZE             0x00009314u
#define A830_REG_VPC_ATTR_BUF_GMEM_BASE             0x00009315u
#define A830_REG_VPC_POS_BUF_GMEM_SIZE              0x00009316u
#define A830_REG_VPC_POS_BUF_GMEM_BASE              0x00009317u
#define A830_REG_VPC_BV_POS_BUF_GMEM_SIZE           0x00009318u
#define A830_REG_VPC_BV_POS_BUF_GMEM_BASE           0x00009319u

/* PC (A8XX renumbered) */
#define A830_REG_PC_UNKNOWN_980B                    0x0000980Bu
#define A830_REG_PC_DGEN_RAST_CNTL                  0x00009812u
#define A830_REG_PC_HS_BUFFER_SIZE                  0x00009814u
#define A830_REG_PC_TF_BUFFER_SIZE                  0x00009815u
#define A830_REG_PC_TESS_BASE                       0x00009816u
#define A830_REG_PC_MODE_CNTL                       0x00009B00u
#define A830_REG_PC_CNTL                            0x00009B01u
#define A830_REG_PC_VS_CNTL                         0x00009B02u
#define A830_REG_PC_GS_CNTL                         0x00009B03u
#define A830_REG_PC_HS_CNTL                         0x00009B04u
#define A830_REG_PC_DS_CNTL                         0x00009B05u
#define A830_REG_PC_PS_CNTL                         0x00009B06u
#define A830_REG_PC_DGEN_SU_CONSERVATIVE_RAS_CNTL   0x00009B08u
#define A830_REG_PC_DGEN_SO_OVERRIDE                0x00009B0Au
#define A830_REG_PC_DGEN_SO_CNTL                    0x00009B0Bu
#define A830_REG_PC_VS_INPUT_CNTL                   0x00009B0Cu
#define A830_REG_PC_RESTART_INDEX                   0x00009B15u
#define A830_REG_PC_ATTR_BUF_GMEM_SIZE              0x00009B16u
#define A830_REG_PC_POS_BUF_GMEM_SIZE               0x00009B17u
#define A830_REG_PC_BV_POS_BUF_GMEM_SIZE            0x00009B18u
#define A830_REG_PC_DRAWCALL_CNTL                   0x00009E00u

/* VFD */
#define A830_REG_A6XX_VFD_CNTL_0                         0x0000A000u
#define A830_REG_A6XX_VFD_CNTL_1                         0x0000A001u
#define A830_REG_A6XX_VFD_CNTL_2                         0x0000A002u
#define A830_REG_A6XX_VFD_CNTL_3                         0x0000A003u
#define A830_REG_A6XX_VFD_CNTL_4                         0x0000A004u
#define A830_REG_A6XX_VFD_CNTL_5                         0x0000A005u
#define A830_REG_A6XX_VFD_CNTL_6                         0x0000A006u
#define A830_REG_A6XX_VFD_RENDER_MODE                    0x0000A007u
#define A830_REG_A6XX_VFD_MODE_CNTL                      0x0000A009u
#define A830_REG_A6XX_VFD_INDEX_OFFSET                   0x0000A00Eu
#define A830_REG_A6XX_VFD_INSTANCE_START_OFFSET          0x0000A00Fu
#define A830_REG_A6XX_VFD_VERTEX_BUFFER_BASE(i)          (0x0000A010u + 4u * (uint32_t)(i))
#define A830_REG_A6XX_VFD_VERTEX_BUFFER_SIZE(i)          (0x0000A012u + 4u * (uint32_t)(i))
#define A830_REG_A6XX_VFD_VERTEX_BUFFER_STRIDE(i)        (0x0000A013u + 4u * (uint32_t)(i))
#define A830_REG_A6XX_VFD_FETCH_INSTR_INSTR(i)           (0x0000A090u + 2u * (uint32_t)(i))
#define A830_REG_A6XX_VFD_FETCH_INSTR_STEP_RATE(i)       (0x0000A091u + 2u * (uint32_t)(i))
#define A830_REG_A6XX_VFD_DEST_CNTL_INSTR(i)             (0x0000A0D0u + (uint32_t)(i))

/* SP (A7xx/A8xx updated offsets) */
#define A830_REG_A6XX_SP_VS_CNTL_0                       0x0000A800u
#define A830_REG_A6XX_SP_VS_OUTPUT_CNTL                  0x0000A802u
#define A830_REG_A6XX_SP_VS_OUTPUT_REG(i)                (0x0000A803u + (uint32_t)(i))
#define A830_REG_A6XX_SP_VS_VPC_DEST_REG(i)              (0x0000A813u + (uint32_t)(i))
#define A830_REG_A6XX_SP_VS_PROGRAM_COUNTER_OFFSET       0x0000A81Bu
#define A830_REG_A6XX_SP_VS_BASE                         0x0000A81Cu
#define A830_REG_A6XX_SP_VS_PVT_MEM_PARAM                0x0000A81Eu
#define A830_REG_A6XX_SP_VS_PVT_MEM_BASE                 0x0000A81Fu
#define A830_REG_A6XX_SP_VS_PVT_MEM_SIZE                 0x0000A821u
#define A830_REG_A6XX_SP_VS_CONFIG                       0x0000A823u
#define A830_REG_A6XX_SP_VS_INSTR_SIZE                   0x0000A824u
#define A830_REG_A6XX_SP_VS_PVT_MEM_STACK_OFFSET         0x0000A825u
#define A830_REG_A7XX_SP_VS_CONST_CONFIG                 0x0000A827u
#define A830_REG_A7XX_SP_VS_VGS_CNTL                     0x0000A82Du
#define A830_REG_A6XX_SP_HS_CONFIG                       0x0000A83Bu
#define A830_REG_A7XX_SP_HS_CONST_CONFIG                 0x0000A83Fu
#define A830_REG_A6XX_SP_DS_CONFIG                       0x0000A863u
#define A830_REG_A7XX_SP_DS_CONST_CONFIG                 0x0000A867u
#define A830_REG_A6XX_SP_GS_CONFIG                       0x0000A894u
#define A830_REG_A7XX_SP_GS_CONST_CONFIG                 0x0000A898u

#define A830_REG_A6XX_SP_PS_CNTL_0                       0x0000A980u
#define A830_REG_A6XX_SP_PS_PROGRAM_COUNTER_OFFSET       0x0000A982u
#define A830_REG_A6XX_SP_PS_BASE                         0x0000A983u
#define A830_REG_A6XX_SP_PS_PVT_MEM_PARAM                0x0000A985u
#define A830_REG_A6XX_SP_PS_PVT_MEM_BASE                 0x0000A986u
#define A830_REG_A6XX_SP_PS_PVT_MEM_SIZE                 0x0000A988u
#define A830_REG_A6XX_SP_BLEND_CNTL                      0x0000A989u
#define A830_REG_A6XX_SP_SRGB_CNTL                       0x0000A98Au
#define A830_REG_A6XX_SP_PS_OUTPUT_MASK                  0x0000A98Bu
#define A830_REG_A6XX_SP_PS_OUTPUT_CNTL                  0x0000A98Cu
#define A830_REG_A6XX_SP_PS_MRT_CNTL                     0x0000A98Du
#define A830_REG_A6XX_SP_PS_OUTPUT_REG(i)                (0x0000A98Eu + (uint32_t)(i))
#define A830_REG_A6XX_SP_PS_MRT_REG(i)                   (0x0000A996u + (uint32_t)(i))
#define A830_REG_A6XX_SP_PS_INITIAL_TEX_LOAD_CNTL        0x0000A99Eu
#define A830_REG_A7XX_SP_PS_INITIAL_TEX_LOAD_CMD(i)      (0x0000A99Fu + (uint32_t)(i))
#define A830_REG_A7XX_SP_PS_INITIAL_TEX_INDEX_CMD(i)     (0x0000A9A3u + (uint32_t)(i))
#define A830_REG_A6XX_SP_PS_TSIZE                        0x0000A9A7u
#define A830_REG_A6XX_SP_UNKNOWN_A9A8                    0x0000A9A8u
#define A830_REG_A6XX_SP_PS_PVT_MEM_STACK_OFFSET         0x0000A9A9u
#define A830_REG_A7XX_SP_RENDER_CNTL                     0x0000A9AAu
#define A830_REG_A7XX_SP_DITHER_CNTL                     0x0000A9ACu
#define A830_REG_A7XX_SP_VRS_CONFIG                      0x0000A9ADu
#define A830_REG_A7XX_SP_PS_CNTL_1                       0x0000A9AEu
#define A830_REG_A6XX_SP_CS_CNTL_0                       0x0000A9B0u
#define A830_REG_A6XX_SP_CS_CNTL_1                       0x0000A9B1u
#define A830_REG_A6XX_SP_CS_UNKNOWN_A9B1                 A830_REG_A6XX_SP_CS_CNTL_1
#define A830_REG_A6XX_SP_CS_BOOLEAN_CF_MASK              0x0000A9B2u
#define A830_REG_A6XX_SP_CS_PROGRAM_COUNTER_OFFSET       0x0000A9B3u
#define A830_REG_A6XX_SP_CS_BASE                         0x0000A9B4u
#define A830_REG_A6XX_SP_CS_PVT_MEM_PARAM                0x0000A9B6u
#define A830_REG_A6XX_SP_CS_PVT_MEM_BASE                 0x0000A9B7u
#define A830_REG_A6XX_SP_CS_PVT_MEM_SIZE                 0x0000A9B9u
#define A830_REG_A6XX_SP_CS_TSIZE                        0x0000A9BAu
#define A830_REG_A6XX_SP_CS_CONFIG                       0x0000A9BBu
#define A830_REG_A6XX_SP_CS_INSTR_SIZE                   0x0000A9BCu
#define A830_REG_A6XX_SP_CS_PVT_MEM_STACK_OFFSET         0x0000A9BDu
#define A830_REG_SP_CS_HYSTERESIS                   0x0000A9BEu
#define A830_REG_A7XX_SP_A2D_OUTPUT_INFO                 0x0000A9BFu
#define A830_REG_A6XX_SP_CS_WIE_CNTL_0                   0x0000A9C2u
#define A830_REG_A7XX_SP_CS_WIE_CNTL_1                   0x0000A9C3u
#define A830_REG_A7XX_SP_CS_VGS_CNTL                     0x0000A9C5u
#define A830_REG_SP_PS_WAVE_CNTL                    0x0000A9C6u
#define A830_REG_A7XX_SP_LB_PARAM_LIMIT                  0x0000A9C7u
#define A830_REG_A7XX_SP_REG_PROG_ID_0                   0x0000A9C8u
#define A830_REG_A7XX_SP_REG_PROG_ID_1                   0x0000A9C9u
#define A830_REG_A7XX_SP_REG_PROG_ID_2                   0x0000A9CAu
#define A830_REG_A7XX_SP_REG_PROG_ID_3                   0x0000A9CBu
#define A830_REG_A7XX_SP_CS_CONST_CONFIG                 0x0000A9CDu
#define A830_REG_A7XX_SP_CS_NDRANGE_0                    0x0000A9D4u
#define A830_REG_A7XX_SP_CS_NDRANGE_1                    0x0000A9D5u
#define A830_REG_A7XX_SP_CS_NDRANGE_2                    0x0000A9D6u
#define A830_REG_A7XX_SP_CS_NDRANGE_3                    0x0000A9D7u
#define A830_REG_A7XX_SP_CS_NDRANGE_4                    0x0000A9D8u
#define A830_REG_A7XX_SP_CS_NDRANGE_5                    0x0000A9D9u
#define A830_REG_A7XX_SP_CS_NDRANGE_6                    0x0000A9DAu
#define A830_REG_A7XX_SP_CS_WGE_CNTL                     0x0000A9DBu
#define A830_REG_A7XX_SP_CS_KERNEL_GROUP_X               0x0000A9DCu
#define A830_REG_A7XX_SP_CS_KERNEL_GROUP_Y               0x0000A9DDu
#define A830_REG_A7XX_SP_CS_KERNEL_GROUP_Z               0x0000A9DEu
#define A830_REG_A7XX_SP_CS_NDRANGE_7                    0x0000A9DFu
#define A830_REG_A6XX_SP_PS_SAMPLER_BASE                 0x0000A9E0u
#define A830_REG_A6XX_SP_CS_SAMPLER_BASE                 0x0000A9E2u
#define A830_REG_A6XX_SP_PS_TEXMEMOBJ_BASE               0x0000A9E4u
#define A830_REG_A6XX_SP_CS_TEXMEMOBJ_BASE               0x0000A9E6u
#define A830_REG_A7XX_SP_CS_BINDLESS_BASE(i)             (0x0000A9E8u + 2u * (uint32_t)(i))
#define A830_REG_A7XX_SP_CS_UAV_BASE                     0x0000A9F8u
#define A830_REG_A6XX_SP_CS_USIZE                        0x0000AA00u
#define A830_REG_A7XX_SP_SP_VGS_CNTL_PS                  0x0000AA01u
#define A830_REG_A7XX_SP_PS_OUTPUT_CONST_CNTL            0x0000AA02u
#define A830_REG_A7XX_SP_PS_OUTPUT_CONST_MASK            0x0000AA03u
#define A830_REG_SP_MRT_BLEND_CNTL(i)               (0x0000AA04u + (uint32_t)(i))
#define A830_REG_SP_ALPHA_TEST_CNTL                 0x0000AA0Cu
#define A830_REG_A6XX_SP_MODE_CNTL                       0x0000AB00u
#define A830_REG_A7XX_SP_UNKNOWN_AB01                    0x0000AB01u
#define A830_REG_A7XX_SP_HLSQ_MODE_CNTL                  0x0000AB02u
#define A830_REG_A7XX_SP_PS_CONST_CONFIG                 0x0000AB03u
#define A830_REG_A6XX_SP_PS_CONFIG                       0x0000AB04u
#define A830_REG_A6XX_SP_PS_INSTR_SIZE                   0x0000AB05u
#define A830_REG_SP_BIN_SIZE                        0x0000AB06u
#define A830_REG_SP_WINDOW_OFFSET                   0x0000AB07u
/* Stage C-C3 (AGX-RULING-StageC-C3 §3.2): SP_GFX_BINDLESS_INVALIDATE flushes the
 * bindless descriptor cache after SP_GFX_BINDLESS_BASE(4) is rewritten (a6xx.xml:4949). */
#define A830_REG_SP_GFX_BINDLESS_INVALIDATE         0x0000AB08u
#define A830_REG_SP_GFX_USIZE                       0x0000AB09u
#define A830_REG_A7XX_SP_GFX_BINDLESS_BASE(i)            (0x0000AB0Au + 2u * (uint32_t)(i))
/* Stage C-C3: bindless descriptor size enum (a6xx_bindless_descriptor_size, a6xx.xml:4208-4214).
 * 64B descriptors (BINDLESS_DESCRIPTOR_64B = 3) are used for texture/image fb-fetch slots. */
#define A830_A6XX_BINDLESS_DESC_16B                      1u
#define A830_A6XX_BINDLESS_DESC_64B                      3u
/* Stage C-C3: fb-read bindless slot base + per-RT stride (slot 55 + rt_idx, 64B stride). */
#define A830_FB_READ_SLOT_BASE                           55u
#define A830_FB_READ_SLOT_STRIDE_BYTES                    64u
#define A830_FB_READ_DESC_TABLE_BYTES                     4032u /* 63 slots * 64B, alloc 4096B */
#define A830_REG_SP_UPDATE_CNTL                     0x0000AB1Fu
#define A830_GEN8_SP_UPDATE_CNTL_VS_STATE                (1u << 0)
#define A830_GEN8_SP_UPDATE_CNTL_HS_STATE                (1u << 1)
#define A830_GEN8_SP_UPDATE_CNTL_DS_STATE                (1u << 2)
#define A830_GEN8_SP_UPDATE_CNTL_GS_STATE                (1u << 3)
#define A830_GEN8_SP_UPDATE_CNTL_FS_STATE                (1u << 4)
#define A830_GEN8_SP_UPDATE_CNTL_CS_STATE                (1u << 5)
#define A830_GEN8_SP_UPDATE_CNTL_ALL                     0x3Fu
#define A830_REG_SP_UNKNOWN_AB23                    0x0000AB23u
#define A830_REG_A6XX_SP_PERFCTR_SHADER_MASK             0x0000AE0Fu

/* TPL1 (A7xx/A8xx updated A2D & BIN offsets) */
#define A830_REG_A6XX_TPL1_CS_BORDER_COLOR_BASE          0x0000B180u
#define A830_REG_A6XX_TPL1_PS_ROTATION_CNTL              0x0000B182u
#define A830_REG_A6XX_TPL1_PS_SWIZZLE_CNTL               0x0000B183u
#define A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO          0x0000B2C0u
#define A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_SIZE          0x0000B2C1u
#define A830_REG_TPL1_A2D_SRC_TEXTURE_BASE          0x0000B2C2u
#define A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_PITCH         0x0000B2C4u
#define A830_REG_A7XX_TPL1_A2D_WINDOW_OFFSET             0x0000B2D1u
#define A830_REG_TPL1_A2D_BLT_CNTL                  0x0000B2D2u
#define A830_REG_TPL1_A2D_BIN_SIZE                  0x0000B2D6u
#define A830_REG_A6XX_TPL1_RAS_MSAA_CNTL                 0x0000B300u
#define A830_REG_A6XX_TPL1_DEST_MSAA_CNTL                0x0000B301u
#define A830_REG_A6XX_TPL1_GFX_BORDER_COLOR_BASE         0x0000B302u
#define A830_REG_TPL1_BIN_SIZE                      0x0000B304u
#define A830_REG_A6XX_TPL1_WINDOW_OFFSET                 0x0000B307u
#define A830_REG_TPL1_MODE_CNTL                     0x0000B309u

/* -------------------------------------------------------------------------- */
/* Hardware Bitfield Helpers                                                  */
/* -------------------------------------------------------------------------- */

static inline uint32_t a830_gen8_pack_xy14(uint32_t x, uint32_t y) {
    return (x & 0x3FFFu) | ((y & 0x3FFFu) << 16);
}

static inline uint32_t a830_gen8_pack_xy16(uint32_t x, uint32_t y) {
    return (x & 0xFFFFu) | ((y & 0xFFFFu) << 16);
}

static inline uint32_t a830_gen8_pack_dim15(uint32_t w, uint32_t h) {
    return (w & 0x7FFFu) | ((h & 0x7FFFu) << 16);
}

static inline uint32_t a830_gen8_pack_bin_size(uint32_t binw, uint32_t binh) {
    return (((binw >> 5) & 0x3FFu) << 0) | (((binh >> 4) & 0x7FFu) << 16);
}

static inline uint32_t a830_gen8_cp_set_marker(enum a830_gen8_marker mode, uint32_t uses_gmem) {
    return ((uint32_t)mode & 0x7Fu) | (uses_gmem ? (1u << 7) : 0u);
}

static inline uint32_t a830_gen8_cp_event_write7(enum a830_vgt_event_type ev) {
    return ((uint32_t)ev & 0xFFu);
}

static inline uint32_t a830_gen8_cp_thread_control(enum a830_cp_thread th,
                                                   uint32_t concurrent_bin_disable,
                                                   uint32_t sync_threads) {
    return ((uint32_t)th & 0x3u) |
           (concurrent_bin_disable ? A830_CP_THREAD_CONTROL_CONCURRENT_BIN_DISABLE : 0u) |
           (sync_threads ? A830_CP_THREAD_CONTROL_SYNC_THREADS : 0u);
}

/* Gen8 A8XX VSC & Binning helpers (Mesa a6xx.xml:1336-1407, adreno_pm4.xml:1099-2038). */
static inline uint32_t a830_gen8_vsc_expanded_bin_cntl(uint32_t nx, uint32_t ny) {
    return ((nx & 0x3FFu) << 1) | ((ny & 0x3FFu) << 11);
}

static inline uint32_t a830_gen8_vsc_pipe_config(uint32_t x, uint32_t y,
                                                 uint32_t w, uint32_t h) {
    return (x & 0x3FFu) |
           ((y & 0x3FFu) << 10) |
           ((w & 0x3Fu) << 20) |
           ((h & 0x3Fu) << 26);
}

static inline uint32_t a830_gen8_set_bin_data5_0(uint32_t vsc_size,
                                                 uint32_t vsc_n,
                                                 uint32_t rel_mask,
                                                 uint32_t abs_mask_en) {
    return (rel_mask & 0xFFFFu) |
           ((vsc_size & 0x3Fu) << 16) |
           ((vsc_n & 0x1Fu) << 22) |
           (abs_mask_en ? A830_CP_SET_BIN_DATA5_ABS_MASK : 0u);
}

static inline uint32_t a830_gen8_set_draw_state_0(uint32_t count_dw,
                                                  uint32_t group_id,
                                                  uint32_t enable_mask) {
    return (count_dw & 0xFFFFu) | enable_mask | A830_CP_SET_DRAW_STATE_GROUP_ID(group_id);
}

static inline uint32_t a830_gen8_reg_to_mem_0(uint32_t reg, uint32_t cnt) {
    return (reg & 0x3FFFFu) | ((cnt & 0xFFFu) << 18);
}

static inline uint32_t a830_gen8_reg_test_oc_mem(uint32_t oc_off, uint32_t bit, uint32_t skip_wfm) {
    return (oc_off & 0x3FFFFu) |
           A830_REG_TEST_SOURCE_OC_MEM |
           ((bit & 0x1Fu) << 20) |
           (skip_wfm ? A830_REG_TEST_SKIP_WFM : 0u);
}

static inline uint32_t a830_gen8_cond_reg_exec_pred_0(uint32_t pred_bit, uint32_t skip_wfm) {
    return A830_COND_EXEC_PRED_TEST |
           ((pred_bit & 0x1Fu) << 18) |
           (skip_wfm ? A830_COND_EXEC_SKIP_WFM : 0u);
}

static inline uint32_t a830_gen8_cond_write5_ge_reg_to_mem0(void) {
    return A830_COND_WRITE_GE | (A830_POLL_REGISTER << 4) | A830_COND_WRITE_MEMORY;
}

static inline uint32_t a830_gen8_rb_ccu_cache_cntl(uint32_t color_off_bytes,
                                                    enum a830_a6xx_ccu_cache_size color_sz,
                                                    uint32_t depth_off_bytes,
                                                    enum a830_a6xx_ccu_cache_size depth_sz) {
    return (((color_off_bytes >> 12) & 0x3FFFu) << 0) |
           (((uint32_t)color_sz & 0x3u) << 14) |
           (((depth_off_bytes >> 12) & 0x3FFFu) << 16) |
           (((uint32_t)depth_sz & 0x3u) << 30);
}

static inline uint32_t a830_gen8_rb_cntl(uint32_t binw,
                                         uint32_t binh,
                                         enum a830_a6xx_render_mode render_mode,
                                         uint32_t force_lrz_write_dis) {
    return a830_gen8_pack_bin_size(binw, binh) |
           (((uint32_t)render_mode & 0x7u) << 11) |
           (force_lrz_write_dis ? (1u << 31) : 0u);
}

static inline uint32_t a830_gen8_gras_sc_cntl(uint32_t single_prim_mode,
                                              uint32_t raster_mode) {
    return ((single_prim_mode & 0x3u) << 3) | ((raster_mode & 0x1u) << 5);
}

#define A830_A6XX_RB_MRT_BUF_INFO_LOSSLESSCOMPEN         (1u << 11)

static inline uint32_t a830_gen8_rb_mrt_buf_info_ubwc(enum a830_a6xx_format fmt,
                                                      enum a830_a6xx_tile_mode tile,
                                                      enum a830_a3xx_color_swap swap,
                                                      uint32_t lossless_comp_en) {
    return ((uint32_t)fmt & 0xFFu) |
           (((uint32_t)tile & 0x3u) << 8) |
           (lossless_comp_en ? A830_A6XX_RB_MRT_BUF_INFO_LOSSLESSCOMPEN : 0u) |
           (((uint32_t)swap & 0x3u) << 13);
}

static inline uint32_t a830_gen8_rb_mrt_buf_info(enum a830_a6xx_format fmt,
                                                 enum a830_a6xx_tile_mode tile,
                                                 enum a830_a3xx_color_swap swap) {
    return a830_gen8_rb_mrt_buf_info_ubwc(fmt, tile, swap, 0u);
}

static inline uint32_t a830_a6xx_flag_buffer_pitch(uint32_t flag_pitch_bytes,
                                                   uint32_t flag_array_pitch_bytes) {
    return ((flag_pitch_bytes >> 6) & 0x7FFu) |
           (((flag_array_pitch_bytes >> 7) & 0x3FFFFu) << 11);
}

static inline uint32_t a830_gen8_sp_ps_mrt_reg(enum a830_a6xx_format fmt,
                                               uint32_t is_sint,
                                               uint32_t is_uint) {
    return ((uint32_t)fmt & 0xFFu) |
           (is_sint ? (1u << 8) : 0u) |
           (is_uint ? (1u << 9) : 0u);
}

static inline uint32_t a830_gen8_sp_const_config(uint32_t constlen_vec4,
                                                 uint32_t enabled) {
    uint32_t aligned = (constlen_vec4 + 3u) & ~3u;
    return (((aligned >> 2) & 0xFFu) << 0) | (enabled ? (1u << 8) : 0u);
}

static inline uint32_t a830_gen8_sp_xs_config(uint32_t enabled,
                                              uint32_t ntex,
                                              uint32_t nsamp,
                                              uint32_t nuav,
                                              uint32_t bindless_mask) {
    return (bindless_mask & 0xFu) |
           (enabled ? (1u << 8) : 0u) |
           ((ntex & 0xFFu) << 9) |
           ((nsamp & 0x1Fu) << 17) |
           ((nuav & 0x7Fu) << 22);
}

static inline uint32_t a830_gen8_sp_vs_cntl_0(uint32_t half_footprint,
                                              uint32_t full_footprint,
                                              uint32_t branchstack,
                                              uint32_t mergedregs,
                                              uint32_t earlypreamble) {
    return ((half_footprint & 0x3Fu) << 1) |
           ((full_footprint & 0x3Fu) << 7) |
           ((branchstack & 0x7Fu) << 13) |
           (mergedregs ? (1u << 20) : 0u) |
           (earlypreamble ? (1u << 21) : 0u);
}

static inline uint32_t a830_gen8_sp_ps_cntl_0(uint32_t half_footprint,
                                              uint32_t full_footprint,
                                              uint32_t branchstack,
                                              uint32_t double_threadsize,
                                              uint32_t varying,
                                              uint32_t lodpixmask,
                                              uint32_t pixlodenable,
                                              uint32_t earlypreamble,
                                              uint32_t mergedregs) {
    return ((half_footprint & 0x3Fu) << 1) |
           ((full_footprint & 0x3Fu) << 7) |
           ((branchstack & 0x7Fu) << 13) |
           (double_threadsize ? (1u << 20) : 0u) |
           (varying ? (1u << 22) : 0u) |
           (lodpixmask ? (1u << 23) : 0u) |
           (1u << 24) /* inoutregoverlap */ |
           (pixlodenable ? (1u << 26) : 0u) |
           (earlypreamble ? (1u << 28) : 0u) |
           (mergedregs ? (1u << 31) : 0u);
}

static inline uint32_t a830_gen8_load_state6_0(uint32_t dst_off,
                                               enum a830_a6xx_state_type state_type,
                                               enum a830_a6xx_state_src state_src,
                                               enum a830_a6xx_state_block block,
                                               uint32_t num_unit) {
    return (dst_off & 0x3FFFu) |
           (((uint32_t)state_type & 0x3u) << 14) |
           (((uint32_t)state_src & 0x3u) << 16) |
           (((uint32_t)block & 0xFu) << 18) |
           ((num_unit & 0x3FFu) << 22);
}

static inline uint32_t a830_gen8_pc_vs_input_cntl(uint32_t instr_cnt,
                                                  uint32_t sideband_cnt) {
    return (instr_cnt & 0x3Fu) | ((sideband_cnt & 0x7u) << 6);
}

static inline uint32_t a830_gen8_drawcall_0(enum a830_pc_di_primtype prim,
                                            enum a830_pc_di_src_sel src_sel,
                                            enum a830_pc_di_vis_cull_mode vis_cull,
                                            enum a830_a4xx_index_size idx_sz) {
    return ((uint32_t)prim & 0x3Fu) |
           (((uint32_t)src_sel & 0x3u) << 6) |
           (((uint32_t)vis_cull & 0x3u) << 8) |
           (((uint32_t)idx_sz & 0x3u) << 10);
}

/* M2 Depth/Stencil, Per-RT Blend, Texture/Sampler & Compute Bitfield Helpers */

static inline uint32_t a830_gen8_rb_depth_cntl(uint32_t z_test_enable,
                                               uint32_t z_write_enable,
                                               enum a830_adreno_compare_func zfunc,
                                               uint32_t z_clamp_enable,
                                               uint32_t z_read_enable,
                                               uint32_t z_bounds_enable,
                                               uint32_t o_depth_01_clamp_en) {
    return (z_test_enable ? 1u : 0u) |
           (z_write_enable ? (1u << 1) : 0u) |
           (((uint32_t)zfunc & 0x7u) << 2) |
           (z_clamp_enable ? (1u << 5) : 0u) |
           (z_read_enable ? (1u << 6) : 0u) |
           (z_bounds_enable ? (1u << 7) : 0u) |
           (o_depth_01_clamp_en ? (1u << 8) : 0u);
}

static inline uint32_t a830_gen8_gras_su_depth_cntl(uint32_t z_test_enable) {
    return z_test_enable ? 1u : 0u;
}

static inline uint32_t a830_gen8_rb_stencil_cntl(uint32_t stencil_enable,
                                                 uint32_t stencil_enable_bf,
                                                 uint32_t stencil_read,
                                                 enum a830_adreno_compare_func func,
                                                 enum a830_a3xx_stencil_op fail,
                                                 enum a830_a3xx_stencil_op zpass,
                                                 enum a830_a3xx_stencil_op zfail,
                                                 enum a830_adreno_compare_func func_bf,
                                                 enum a830_a3xx_stencil_op fail_bf,
                                                 enum a830_a3xx_stencil_op zpass_bf,
                                                 enum a830_a3xx_stencil_op zfail_bf) {
    return (stencil_enable ? 1u : 0u) |
           (stencil_enable_bf ? (1u << 1) : 0u) |
           (stencil_read ? (1u << 2) : 0u) |
           (((uint32_t)func & 0x7u) << 8) |
           (((uint32_t)fail & 0x7u) << 11) |
           (((uint32_t)zpass & 0x7u) << 14) |
           (((uint32_t)zfail & 0x7u) << 17) |
           (((uint32_t)func_bf & 0x7u) << 20) |
           (((uint32_t)fail_bf & 0x7u) << 23) |
           (((uint32_t)zpass_bf & 0x7u) << 26) |
           (((uint32_t)zfail_bf & 0x7u) << 29);
}

static inline uint32_t a830_gen8_gras_su_stencil_cntl(uint32_t stencil_enable) {
    return stencil_enable ? 1u : 0u;
}

static inline uint32_t a830_gen8_rb_stencil_mask(uint32_t front_mask, uint32_t back_mask) {
    return (front_mask & 0xFFu) | ((back_mask & 0xFFu) << 8);
}

static inline uint32_t a830_gen8_rb_stencil_ref(uint32_t front_ref, uint32_t back_ref) {
    return (front_ref & 0xFFu) | ((back_ref & 0xFFu) << 8);
}

static inline uint32_t a830_gen8_rb_mrt_control(uint32_t color_blend_en,
                                                uint32_t alpha_blend_en,
                                                uint32_t rop_enable,
                                                uint32_t rop_code,
                                                uint32_t component_enable) {
    return (color_blend_en ? 1u : 0u) |
           (alpha_blend_en ? (1u << 1) : 0u) |
           (rop_enable ? (1u << 2) : 0u) |
           ((rop_code & 0xFu) << 3) |
           ((component_enable & 0xFu) << 7);
}

static inline uint32_t a830_gen8_rb_mrt_blend_control(enum a830_rb_factor rgb_src,
                                                      enum a830_a3xx_rb_blend_opcode rgb_op,
                                                      enum a830_rb_factor rgb_dst,
                                                      enum a830_rb_factor alpha_src,
                                                      enum a830_a3xx_rb_blend_opcode alpha_op,
                                                      enum a830_rb_factor alpha_dst) {
    return ((uint32_t)rgb_src & 0x1Fu) |
           (((uint32_t)rgb_op & 0x7u) << 5) |
           (((uint32_t)rgb_dst & 0x1Fu) << 8) |
           (((uint32_t)alpha_src & 0x1Fu) << 16) |
           (((uint32_t)alpha_op & 0x7u) << 21) |
           (((uint32_t)alpha_dst & 0x1Fu) << 24);
}

static inline uint32_t a830_gen8_sp_mrt_blend_cntl(uint32_t color_blend_en,
                                                   uint32_t alpha_blend_en,
                                                   uint32_t component_write_mask) {
    return (color_blend_en ? 1u : 0u) |
           (alpha_blend_en ? (1u << 1) : 0u) |
           ((component_write_mask & 0xFu) << 7);
}

static inline uint32_t a830_gen8_rb_blend_cntl(uint32_t blend_reads_dest,
                                               uint32_t independent_blend,
                                               uint32_t dual_color_in_enable,
                                               uint32_t alpha_to_coverage,
                                               uint32_t alpha_to_one,
                                               uint32_t sample_mask) {
    return (blend_reads_dest & 0xFFu) |
           (independent_blend ? (1u << 8) : 0u) |
           (dual_color_in_enable ? (1u << 9) : 0u) |
           (alpha_to_coverage ? (1u << 10) : 0u) |
           (alpha_to_one ? (1u << 11) : 0u) |
           ((sample_mask & 0xFFFFu) << 16);
}

static inline uint32_t a830_gen8_sp_blend_cntl(uint32_t enable_blend,
                                               uint32_t independent_blend_en,
                                               uint32_t dual_color_in_enable,
                                               uint32_t alpha_to_coverage,
                                               uint32_t alpha_to_one) {
    return (enable_blend & 0xFFu) |
           (independent_blend_en ? (1u << 8) : 0u) |
           (dual_color_in_enable ? (1u << 9) : 0u) |
           (alpha_to_coverage ? (1u << 10) : 0u) |
           (alpha_to_one ? (1u << 11) : 0u);
}

static inline uint32_t a830_gen8_tex_samp_0(uint32_t mipfilter_linear_near,
                                            uint32_t mipmaping_dis,
                                            enum a830_a6xx_tex_filter xy_mag,
                                            enum a830_a6xx_tex_filter xy_min,
                                            enum a830_a6xx_tex_clamp wrap_s,
                                            enum a830_a6xx_tex_clamp wrap_t,
                                            enum a830_a6xx_tex_clamp wrap_r,
                                            float lod_bias,
                                            enum a830_a6xx_tex_aniso aniso) {
    uint32_t bias_bits = (uint32_t)((int32_t)(lod_bias * 256.0));
    return (mipfilter_linear_near ? 1u : 0u) |
           (mipmaping_dis ? (1u << 1) : 0u) |
           (((uint32_t)xy_mag & 0x3u) << 2) |
           (((uint32_t)xy_min & 0x3u) << 4) |
           (((uint32_t)wrap_s & 0x7u) << 6) |
           (((uint32_t)wrap_t & 0x7u) << 9) |
           (((uint32_t)wrap_r & 0x7u) << 12) |
           ((bias_bits & 0x1FFFu) << 16) |
           (((uint32_t)aniso & 0x7u) << 29);
}

static inline uint32_t a830_gen8_tex_samp_1(float max_lod,
                                            float min_lod,
                                            enum a830_a6xx_reduction_mode reduction_mode,
                                            enum a830_adreno_compare_func compare_func,
                                            uint32_t chroma_linear,
                                            uint32_t cubemap_seamless_filt_off,
                                            uint32_t unnorm_coords) {
    uint32_t max_bits = (max_lod >= 0.0f) ? (uint32_t)(max_lod * 256.0) : 0u;
    uint32_t min_bits = (min_lod >= 0.0f) ? (uint32_t)(min_lod * 256.0) : 0u;
    return (max_bits & 0xFFFu) |
           ((min_bits & 0xFFFu) << 12) |
           (((uint32_t)reduction_mode & 0x3u) << 24) |
           (((uint32_t)compare_func & 0x7u) << 26) |
           (chroma_linear ? (1u << 29) : 0u) |
           (cubemap_seamless_filt_off ? (1u << 30) : 0u) |
           (unnorm_coords ? (1u << 31) : 0u);
}

static inline uint32_t a830_gen8_tex_samp_2(uint32_t fast_border_color_en,
                                            enum a830_a6xx_fast_border_color fast_border_color,
                                            uint32_t bcolor_idx) {
    return (fast_border_color_en ? 1u : 0u) |
           (((uint32_t)fast_border_color & 0x3u) << 1) |
           ((bcolor_idx & 0x1FFFFFFu) << 7);
}

static inline uint32_t a830_gen8_tex_samp_3(void) {
    return 0u;
}

static inline uint32_t a830_gen8_tex_memobj_0(uint64_t base_addr) {
    return ((uint32_t)((base_addr >> 6) & 0x03FFFFFFULL)) << 6;
}

static inline uint32_t a830_gen8_tex_memobj_1(uint64_t base_addr,
                                              enum a830_a6xx_tex_type type,
                                              uint32_t depth) {
    return ((uint32_t)(base_addr >> 32) & 0x1FFFFu) |
           (((uint32_t)type & 0x7u) << 17) |
           ((depth & 0xFFFu) << 20);
}

static inline uint32_t a830_gen8_tex_memobj_2(uint32_t width,
                                              uint32_t height,
                                              enum a830_a3xx_msaa_samples samples) {
    return (width & 0x7FFFu) |
           ((height & 0x7FFFu) << 15) |
           (((uint32_t)samples & 0x3u) << 30);
}

static inline uint32_t a830_gen8_tex_memobj_3(enum a830_a6xx_format fmt,
                                              enum a830_a3xx_color_swap swap,
                                              enum a830_gen8_tex_swiz swiz_x,
                                              enum a830_gen8_tex_swiz swiz_y,
                                              enum a830_gen8_tex_swiz swiz_z,
                                              enum a830_gen8_tex_swiz swiz_w) {
    return ((uint32_t)fmt & 0xFFu) |
           (((uint32_t)swap & 0x3u) << 8) |
           (((uint32_t)swiz_x & 0x7u) << 10) |
           (((uint32_t)swiz_y & 0x7u) << 13) |
           (((uint32_t)swiz_z & 0x7u) << 16) |
           (((uint32_t)swiz_w & 0x7u) << 19);
}

static inline uint32_t a830_gen8_tex_memobj_4(enum a830_a6xx_tile_mode tile_mode,
                                              uint32_t flag_en,
                                              uint32_t prt_en,
                                              uint32_t tile_all,
                                              uint32_t srgb,
                                              uint64_t flag_addr) {
    return ((uint32_t)tile_mode & 0x3u) |
           (flag_en ? (1u << 2) : 0u) |
           (prt_en ? (1u << 3) : 0u) |
           (tile_all ? (1u << 4) : 0u) |
           (srgb ? (1u << 5) : 0u) |
           (((uint32_t)((flag_addr >> 6) & 0x03FFFFFFULL)) << 6);
}

static inline uint32_t a830_gen8_tex_memobj_5(uint64_t flag_addr,
                                              uint32_t flag_buffer_pitch_bytes,
                                              uint32_t all_samples_center,
                                              uint32_t mutable_en) {
    return ((uint32_t)(flag_addr >> 32) & 0x1FFFFu) |
           (((flag_buffer_pitch_bytes >> 6) & 0xFFu) << 17) |
           (all_samples_center ? (1u << 29) : 0u) |
           (mutable_en ? (1u << 31) : 0u);
}

static inline uint32_t a830_gen8_tex_memobj_6(uint32_t tex_line_offset_bits,
                                              uint32_t min_line_offset,
                                              uint32_t miplvls_minus_1) {
    return (tex_line_offset_bits & 0xFFFFFFu) |
           ((min_line_offset & 0xFu) << 24) |
           ((miplvls_minus_1 & 0xFu) << 28);
}

static inline uint32_t a830_gen8_tex_memobj_7(uint32_t array_slice_offset_bytes,
                                              uint32_t aso_unit,
                                              uint32_t min_array_slice_offset_bytes) {
    return ((array_slice_offset_bytes >> 12) & 0x7FFFFFu) |
           (aso_unit ? (1u << 23) : 0u) |
           (((min_array_slice_offset_bytes >> 12) & 0xFu) << 24);
}

static inline uint32_t a830_gen8_tex_memobj_8(uint32_t flag_array_pitch_bytes,
                                              uint32_t flag_logw,
                                              uint32_t flag_logh) {
    return ((flag_array_pitch_bytes >> 12) & 0x7FFFu) |
           ((flag_logw & 0xFu) << 24) |
           ((flag_logh & 0xFu) << 28);
}

static inline uint32_t a830_gen8_sp_cs_cntl_0(uint32_t half_footprint,
                                              uint32_t full_footprint,
                                              uint32_t branchstack,
                                              uint32_t double_threadsize,
                                              uint32_t computerrmodeen,
                                              uint32_t earlypreamble,
                                              uint32_t mergedregs) {
    return ((half_footprint & 0x3Fu) << 1) |
           ((full_footprint & 0x3Fu) << 7) |
           ((branchstack & 0x7Fu) << 13) |
           (double_threadsize ? (1u << 20) : 0u) |
           (computerrmodeen ? (1u << 22) : 0u) |
           (earlypreamble ? (1u << 23) : 0u) |
           (mergedregs ? (1u << 31) : 0u);
}

static inline uint32_t a830_gen8_sp_cs_cntl_1(uint32_t shared_size_k_minus_1,
                                              enum a830_a6xx_const_ram_mode const_ram_mode,
                                              uint32_t alt_lm_encode) {
    return (shared_size_k_minus_1 & 0x1Fu) |
           (((uint32_t)const_ram_mode & 0x3u) << 5) |
           (alt_lm_encode ? (1u << 26) : 0u);
}

static inline uint32_t a830_gen8_sp_cs_wie_cntl_0(uint32_t wgid_constid,
                                                  uint32_t wgsize_constid,
                                                  uint32_t wgoffset_constid,
                                                  uint32_t localid_regid) {
    return (wgid_constid & 0xFFu) |
           ((wgsize_constid & 0xFFu) << 8) |
           ((wgoffset_constid & 0xFFu) << 16) |
           ((localid_regid & 0xFFu) << 24);
}

static inline uint32_t a830_gen8_sp_cs_wie_cntl_1(uint32_t linear_localid_regid,
                                                  uint32_t double_threadsize,
                                                  uint32_t threadsize_scalar,
                                                  enum a830_a7xx_workitem_rast_order rast_order) {
    return (linear_localid_regid & 0xFFu) |
           (double_threadsize ? (1u << 8) : 0u) |
           (threadsize_scalar ? (1u << 9) : 0u) |
           (((uint32_t)rast_order & 0x1u) << 15);
}

static inline uint32_t a830_gen8_sp_cs_wge_cntl(uint32_t linear_localid_regid,
                                              uint32_t double_threadsize,
                                              uint32_t z_first_en,
                                              uint32_t wg_tile_width,
                                              uint32_t wg_tile_height) {
    return (linear_localid_regid & 0xFFu) |
           (double_threadsize ? (1u << 9) : 0u) |
           (z_first_en ? (1u << 11) : 0u) |
           ((wg_tile_width & 0x3Fu) << 20) |
           ((wg_tile_height & 0x3Fu) << 26);
}

static inline uint32_t a830_gen8_sp_cs_ndrange_0(uint32_t kernel_dim,
                                                 uint32_t local_x_minus_1,
                                                 uint32_t local_y_minus_1,
                                                 uint32_t local_z_minus_1) {
    return (kernel_dim & 0x3u) |
           ((local_x_minus_1 & 0x3FFu) << 2) |
           ((local_y_minus_1 & 0x3FFu) << 12) |
           ((local_z_minus_1 & 0x3FFu) << 22);
}

static inline uint32_t a830_gen8_sp_cs_ndrange_7(uint32_t local_x_minus_1,
                                                 uint32_t local_y_minus_1,
                                                 uint32_t local_z_minus_1) {
    return ((local_x_minus_1 & 0x3FFu) << 2) |
           ((local_y_minus_1 & 0x3FFu) << 12) |
           ((local_z_minus_1 & 0x3FFu) << 22);
}

/* M3 GMEM Resolve / PolyOffset / Indirect Dispatch Bitfield Helpers */

static inline uint32_t a830_gen8_cp_event_write7_full(enum a830_vgt_event_type ev,
                                                      enum a830_event_write_dst dst,
                                                      uint32_t write_enabled) {
    return ((uint32_t)ev & 0xFFu) |
           (((uint32_t)dst & 0x1u) << 24) |
           (write_enabled ? (1u << 27) : 0u);
}

static inline uint32_t a830_gen8_gras_su_cntl(uint32_t cull_front,
                                              uint32_t cull_back,
                                              uint32_t front_cw,
                                              uint32_t linehalfwidth_q4,
                                              uint32_t poly_offset) {
    return (cull_front ? A830_GEN8_GRAS_SU_CNTL_CULL_FRONT : 0u) |
           (cull_back ? A830_GEN8_GRAS_SU_CNTL_CULL_BACK : 0u) |
           (front_cw ? A830_GEN8_GRAS_SU_CNTL_FRONT_CW : 0u) |
           ((linehalfwidth_q4 & 0xFFu) << 3) |
           (poly_offset ? A830_GEN8_GRAS_SU_CNTL_POLY_OFFSET : 0u);
}

static inline uint32_t a830_gen8_rb_resolve_gmem_buffer_info(enum a830_a3xx_msaa_samples samples) {
    return (((uint32_t)samples & 0x3u) << 3);
}

static inline uint32_t a830_gen8_rb_resolve_system_buffer_info(enum a830_a6xx_tile_mode tile,
                                                               uint32_t flags,
                                                               enum a830_a3xx_msaa_samples samples,
                                                               enum a830_a3xx_color_swap swap,
                                                               enum a830_a6xx_format fmt,
                                                               uint32_t mutable_en) {
    return ((uint32_t)tile & 0x3u) |
           (flags ? (1u << 2) : 0u) |
           (((uint32_t)samples & 0x3u) << 3) |
           (((uint32_t)swap & 0x3u) << 5) |
           (((uint32_t)fmt & 0xFFu) << 7) |
           (mutable_en ? (1u << 16) : 0u);
}

static inline uint32_t a830_gen8_rb_resolve_operation(enum a830_a6xx_blit_event_type op_type,
                                                      uint32_t sample_0,
                                                      uint32_t is_depth,
                                                      uint32_t clear_mask,
                                                      uint32_t last,
                                                      uint32_t buffer_id) {
    return ((uint32_t)op_type & 0x3u) |
           (sample_0 ? (1u << 2) : 0u) |
           (is_depth ? (1u << 3) : 0u) |
           ((clear_mask & 0xFu) << 4) |
           ((last & 0x3u) << 8) |
           ((buffer_id & 0xFu) << 12);
}

static inline uint32_t a830_gen8_cp_exec_cs_indirect_3(uint32_t local_x_minus_1,
                                                       uint32_t local_y_minus_1,
                                                       uint32_t local_z_minus_1) {
    return ((local_x_minus_1 & 0x3FFu) << 2) |
           ((local_y_minus_1 & 0x3FFu) << 12) |
           ((local_z_minus_1 & 0x3FFu) << 22);
}

/* A8XX FS Input / Interpolation / Wave / LRZ Bitfield Helpers */

/* A8XX FS texture prefetch command codes (Mesa adreno_common.xml a6xx_tex_prefetch_cmd). */
enum a830_tex_prefetch_cmd {
    A830_TEX_PREFETCH_UNK0     = 0u,
    A830_TEX_PREFETCH_SAM      = 1u,
    A830_TEX_PREFETCH_GATHER4R = 2u,
    A830_TEX_PREFETCH_GATHER4G = 3u,
    A830_TEX_PREFETCH_GATHER4B = 4u,
    A830_TEX_PREFETCH_GATHER4A = 5u,
};

static inline uint32_t a830_gen8_sp_ps_initial_tex_load_cntl(uint32_t count,
                                                               uint32_t ij_write_disable,
                                                               uint32_t end_of_quad) {
    return (count & 0x7u) |
           (ij_write_disable ? (1u << 3) : 0u) |
           (end_of_quad ? (1u << 4) : 0u) |
           (0x1FFu << 6) |
           (0x1FFu << 16);
}

/* A7XX-/A8XX SP_PS_INITIAL_TEX_LOAD_CMD(i) (Mesa a6xx.xml:4082-4092). */
static inline uint32_t a830_gen8_sp_ps_initial_tex_load_cmd(uint32_t src,
                                                              uint32_t samp_id,
                                                              uint32_t tex_id,
                                                              uint32_t dst,
                                                              uint32_t wrmask,
                                                              uint32_t half_prec,
                                                              uint32_t bindless,
                                                              uint32_t cmd) {
    return (src & 0x7Fu) |
           ((samp_id & 0x7u) << 7) |
           ((tex_id & 0x7u) << 10) |
           ((dst & 0x3Fu) << 13) |
           ((wrmask & 0xFu) << 19) |
           (half_prec ? (1u << 23) : 0u) |
           (bindless ? (1u << 25) : 0u) |
           ((cmd & 0xFu) << 26);
}

/* SP_PS_INITIAL_TEX_INDEX_CMD(i) (Mesa a6xx.xml:4094-4098). */
static inline uint32_t a830_gen8_sp_ps_initial_tex_index_cmd(uint32_t samp_bindless_id,
                                                               uint32_t tex_bindless_id) {
    return (samp_bindless_id & 0xFFFFu) |
           ((tex_bindless_id & 0xFFFFu) << 16);
}

static inline uint32_t a830_gen8_sp_ps_cntl_1(uint32_t sysval_regs_count,
                                              uint32_t defer_wave_alloc_dis,
                                              uint32_t evict_buf_mode) {
    return (sysval_regs_count & 0xFFu) |
           (defer_wave_alloc_dis ? (1u << 8) : 0u) |
           ((evict_buf_mode & 0x3u) << 9);
}

static inline uint32_t a830_gen8_sp_ps_wave_cntl(uint32_t varyings) {
    return varyings ? (1u << 1) : 0u;
}

static inline uint32_t a830_gen8_gras_cl_interp_cntl(uint32_t ij_persp_px,
                                                     uint32_t ij_persp_cen,
                                                     uint32_t ij_persp_smp,
                                                     uint32_t ij_lin_px,
                                                     uint32_t ij_lin_cen,
                                                     uint32_t ij_lin_smp,
                                                     uint32_t coord_mask,
                                                     uint32_t faceness,
                                                     uint32_t center_rhw) {
    return (ij_persp_px ? 1u : 0u) |
           (ij_persp_cen ? (1u << 1) : 0u) |
           (ij_persp_smp ? (1u << 2) : 0u) |
           (ij_lin_px ? (1u << 3) : 0u) |
           (ij_lin_cen ? (1u << 4) : 0u) |
           (ij_lin_smp ? (1u << 5) : 0u) |
           ((coord_mask & 0xFu) << 6) |
           (faceness ? (1u << 10) : 0u) |
           (center_rhw ? (1u << 11) : 0u);
}

static inline uint32_t a830_gen8_rb_interp_cntl(uint32_t ij_persp_px,
                                                uint32_t ij_persp_cen,
                                                uint32_t ij_persp_smp,
                                                uint32_t ij_lin_px,
                                                uint32_t ij_lin_cen,
                                                uint32_t ij_lin_smp,
                                                uint32_t coord_mask,
                                                uint32_t interp_en) {
    return (ij_persp_px ? 1u : 0u) |
           (ij_persp_cen ? (1u << 1) : 0u) |
           (ij_persp_smp ? (1u << 2) : 0u) |
           (ij_lin_px ? (1u << 3) : 0u) |
           (ij_lin_cen ? (1u << 4) : 0u) |
           (ij_lin_smp ? (1u << 5) : 0u) |
           ((coord_mask & 0xFu) << 6) |
           (interp_en ? (1u << 10) : 0u);
}

static inline uint32_t a830_gen8_rb_ps_input_cntl(uint32_t samplemask,
                                                  uint32_t postdepthcov,
                                                  uint32_t faceness,
                                                  uint32_t sampleid,
                                                  uint32_t fragcoord_mode,
                                                  uint32_t center_rhw,
                                                  uint32_t foveation) {
    return (samplemask ? 1u : 0u) |
           (postdepthcov ? (1u << 1) : 0u) |
           (faceness ? (1u << 2) : 0u) |
           (sampleid ? (1u << 3) : 0u) |
           ((fragcoord_mode & 0x3u) << 4) |
           (center_rhw ? (1u << 6) : 0u) |
           (foveation ? (1u << 8) : 0u);
}

static inline uint32_t a830_gen8_gras_lrz_ps_input_cntl(uint32_t sampleid,
                                                        uint32_t fragcoord_mode) {
    return (sampleid ? 1u : 0u) |
           ((fragcoord_mode & 0x3u) << 1);
}

static inline uint32_t a830_gen8_sp_reg_prog_id_0(uint32_t face_regid,
                                                  uint32_t samp_id_regid,
                                                  uint32_t smask_in_regid,
                                                  uint32_t center_rhw_regid) {
    return (face_regid & 0xFFu) |
           ((samp_id_regid & 0xFFu) << 8) |
           ((smask_in_regid & 0xFFu) << 16) |
           ((center_rhw_regid & 0xFFu) << 24);
}

static inline uint32_t a830_gen8_sp_reg_prog_id_1(uint32_t ij_persp_pixel,
                                                  uint32_t ij_linear_pixel,
                                                  uint32_t ij_persp_centroid,
                                                  uint32_t ij_linear_centroid) {
    return (ij_persp_pixel & 0xFFu) |
           ((ij_linear_pixel & 0xFFu) << 8) |
           ((ij_persp_centroid & 0xFFu) << 16) |
           ((ij_linear_centroid & 0xFFu) << 24);
}

static inline uint32_t a830_gen8_sp_reg_prog_id_2(uint32_t ij_persp_sample,
                                                  uint32_t ij_linear_sample,
                                                  uint32_t xycoord_regid,
                                                  uint32_t zwcoord_regid) {
    return (ij_persp_sample & 0xFFu) |
           ((ij_linear_sample & 0xFFu) << 8) |
           ((xycoord_regid & 0xFFu) << 16) |
           ((zwcoord_regid & 0xFFu) << 24);
}

static inline uint32_t a830_gen8_sp_reg_prog_id_3(uint32_t line_length_regid,
                                                  uint32_t foveation_quality_regid) {
    return (line_length_regid & 0xFFu) |
           ((foveation_quality_regid & 0xFFu) << 8);
}

/* Mesa 26.3.3 freedreno_lrz_layout.h exact A830 (Gen8, num_slices=3, 1x MSAA) HW LRZ geometry. */
typedef struct a830_lrz_layout {
    uint32_t lrz_pitch;       /* in 16-bit tiles (64-tile aligned) */
    uint32_t lrz_height;      /* 3 * blocks_y * 16 */
    uint32_t lrz_slice_pitch; /* bytes per slice */
    uint32_t lrz_layer_size;  /* bytes for all 3 slices */
    uint32_t lrz_buffer_size; /* bytes for 1x double-buffer half */
    uint32_t lrz_fc_offset;   /* byte offset to fd_lrzfc_layout<A8XX> (512B aligned) */
    uint32_t lrz_fc_bytes;    /* full FC coverage bytes (must be <= 2048 for 1-shot FD_LRZ_CLEAR) */
    uint32_t total_bytes;     /* total 4KiB-aligned BO bytes for 2x LRZ + fd_lrzfc_layout<A8XX> */
} a830_lrz_layout_t;

static inline bool a830_compute_lrz_layout(uint32_t width,
                                                uint32_t height,
                                                uint32_t sample_count,
                                                a830_lrz_layout_t *out) {
    if (!out || width < 32u || height < 32u || sample_count > 1u) {
        return false;
    }
    /* A830 num_slices=3, MSAA_ONE block = {192, 128}, per-slice tiles = 8x16 */
    const uint32_t blocks_x = (width + 191u) / 192u;
    const uint32_t blocks_y = (height + 127u) / 128u;
    const uint32_t pitch = ((blocks_x * 8u) + 63u) & ~63u;
    const uint32_t slice_pitch = blocks_y * 16u * pitch * 2u;
    const uint32_t layer_size = slice_pitch * 3u;
    const uint32_t height_tiles = 3u * blocks_y * 16u;
    const uint32_t fc_full = (((layer_size >> 7) + 511u) & ~511u) / 8u;
    /* Keep strictly within A8XX 2048B flag RAM (1-shot FD_LRZ_CLEAR) and height < 16384. */
    if (pitch == 0u || ((pitch * 2u) >> 6) > 0xFFu || fc_full == 0u || fc_full > 2048u || height_tiles >= 16384u) {
        return false;
    }
    const uint32_t fc_offset = (2u * layer_size + 511u) & ~511u;
    /* sizeof(fd_lrzfc_layout<A8XX>) == 32576 bytes -> reserve 36864 bytes (9x 4KiB pages). */
    const uint32_t total = (fc_offset + 36864u + 4095u) & ~4095u;
    out->lrz_pitch       = pitch;
    out->lrz_height      = height_tiles;
    out->lrz_slice_pitch = slice_pitch;
    out->lrz_layer_size  = layer_size;
    out->lrz_buffer_size = layer_size;
    out->lrz_fc_offset   = fc_offset;
    out->lrz_fc_bytes    = fc_full;
    out->total_bytes     = total;
    return true;
}

/* -------------------------------------------------------------------------- */
/* Gen8 / Adreno 830 (0x44050001) supplementary register & descriptor defs      */
/* Merged from pm4_a830_regs_ext.h (single source of truth; pure C11).        */
/* Derived from Mesa a8xx_descriptors.xml / a8xx_enums.xml / a6xx.xml.        */
/* -------------------------------------------------------------------------- */

#define PM4_A830_CHIP_ID                  UINT32_C(0x44050001)
#define PM4_A830_GMEM_BASE                UINT64_C(0x0000000001000000)
#define PM4_A830_GMEM_TOTAL_BYTES         UINT32_C(0x00C00000) /* 12 MiB on-chip GMEM */
#define PM4_A830_GMEM_USABLE_BYTES        UINT32_C(0x009CC000) /* 12 MiB - depth/color CCU @ 0x9CC000 */
#define PM4_A830_SYSMEM_VPC_POS_BUF_SIZE  UINT32_C(65536)

/* Gen8 SP bindless invalidation & state update control registers (a6xx.xml:4937-4954) */
#define PM4_A830_REG_SP_CS_BINDLESS_INVALIDATE  UINT32_C(0x0000A9C0)
#define PM4_A830_REG_SP_GFX_BINDLESS_INVALIDATE UINT32_C(0x0000AB08)
#define PM4_A830_REG_SP_UPDATE_CNTL             UINT32_C(0x0000AB1F)
#define PM4_A830_REG_SP_CS_BINDLESS_BASE(i)     (UINT32_C(0x0000A9E8) + 2u * (uint32_t)(i))
#define PM4_A830_REG_SP_GFX_BINDLESS_BASE(i)    (UINT32_C(0x0000AB0A) + 2u * (uint32_t)(i))
#define PM4_A830_REG_SP_CS_UBO_BASE             UINT32_C(0x0000A9E2)
#define PM4_A830_REG_SP_PS_CONST_CONFIG         UINT32_C(0x0000AB03)
#define PM4_A830_REG_SP_CS_CONST_CONFIG         UINT32_C(0x0000A9CD)
#define PM4_A830_REG_SP_VS_CONST_CONFIG         UINT32_C(0x0000A803)

/* PC / VPC / Timestamp / Mem-to-mem Gen8 PM4 registers & opcodes */
#define PM4_A830_REG_PC_POS_BUF_GMEM_SIZE       UINT32_C(0x00009B17)
#define PM4_A830_REG_PC_ATTR_BUF_GMEM_SIZE      UINT32_C(0x00009B16)
#define PM4_A830_REG_PC_BV_POS_BUF_GMEM_SIZE    UINT32_C(0x00009B18)
#define PM4_A830_REG_PC_DRAWCALL_CNTL_OVERRIDE  UINT32_C(0x00009E0Cu)
#define PM4_A830_REG_CP_ALWAYS_ON_COUNTER       UINT32_C(0x000008E7) /* Mesa a6xx.xml:454 Gen8 A8XX */
#define PM4_A830_REG_RBBM_PERFCTR_CP(i)         (UINT32_C(0x00000400) + 2u * (uint32_t)(i))

#define PM4_A830_PKT_CP_REG_TO_MEM              UINT32_C(0x3E) /* adreno_pm4.xml:302 */
#define PM4_A830_PKT_CP_MEM_TO_MEM              UINT32_C(0x73)
#define PM4_A830_PKT_CP_CCHE_INVALIDATE         UINT32_C(0x3A) /* adreno_pm4.xml:665 A7XX- */

/* SP_UPDATE_CNTL bits (A8XX variant: bits [5:0] only; bindless invalidates moved out!) */
#define PM4_A830_SP_UPDATE_VS_STATE             (UINT32_C(1) << 0)
#define PM4_A830_SP_UPDATE_HS_STATE             (UINT32_C(1) << 1)
#define PM4_A830_SP_UPDATE_DS_STATE             (UINT32_C(1) << 2)
#define PM4_A830_SP_UPDATE_GS_STATE             (UINT32_C(1) << 3)
#define PM4_A830_SP_UPDATE_FS_STATE             (UINT32_C(1) << 4)
#define PM4_A830_SP_UPDATE_CS_STATE             (UINT32_C(1) << 5)
#define PM4_A830_SP_UPDATE_ALL                  UINT32_C(0x3F)

/* a6xx_bindless_descriptor_size (a6xx.xml:4213-4220): NEVER use 2 for 64B! */
#define PM4_A830_BINDLESS_DESC_16B              UINT32_C(1)
#define PM4_A830_BINDLESS_DESC_64B              UINT32_C(3)
#define PM4_A830_BINDLESS_INVALIDATE_ALL_SLOTS  UINT32_C(0xFF)

/* Gen8 Compute Constant / Mode / Indirect State Helpers (a6xx.xml:4300-4611, adreno_pm4.xml:1099) */
#define PM4_A830_SP_MODE_CNTL_GL_DEMOTE         UINT32_C(0x5)
#define PM4_A830_SP_CONST_CONFIG_ENABLED        (UINT32_C(1) << 8)
#define PM4_A830_SP_CONST_CONFIG_READ_IMM_SHARED (UINT32_C(1) << 9)
#define PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL  (UINT32_C(1) << 18)
#define PM4_A830_EV_DEBUG_LABEL                 UINT32_C(0x3F)

/* Hardware texture types (a6xx_tex_type) */
#define PM4_A830_TEX_1D                         UINT32_C(0)
#define PM4_A830_TEX_2D                         UINT32_C(1)
#define PM4_A830_TEX_CUBE                       UINT32_C(2)
#define PM4_A830_TEX_3D                         UINT32_C(3)
#define PM4_A830_TEX_BUFFER                     UINT32_C(4)

/* Hardware A8XX texture swizzles (a8xx_tex_swiz, a8xx_enums.xml) */
#define PM4_A830_SWIZ_IDENTITY                  UINT32_C(0)
#define PM4_A830_SWIZ_ZERO                      UINT32_C(1)
#define PM4_A830_SWIZ_ONE                       UINT32_C(2)
#define PM4_A830_SWIZ_X                         UINT32_C(3)
#define PM4_A830_SWIZ_Y                         UINT32_C(4)
#define PM4_A830_SWIZ_Z                         UINT32_C(5)
#define PM4_A830_SWIZ_W                         UINT32_C(6)

/* Complete Adreno Gen8 hardware surface format codes (a6xx_enums.xml:15-173) */
#define PM4_A830_FMT_A8_UNORM                   UINT32_C(0x02)
#define PM4_A830_FMT_8_UNORM                    UINT32_C(0x03)
#define PM4_A830_FMT_8_SNORM                    UINT32_C(0x04)
#define PM4_A830_FMT_8_UINT                     UINT32_C(0x05)
#define PM4_A830_FMT_8_SINT                     UINT32_C(0x06)
#define PM4_A830_FMT_4_4_4_4_UNORM              UINT32_C(0x08)
#define PM4_A830_FMT_5_5_5_1_UNORM              UINT32_C(0x0A)
#define PM4_A830_FMT_1_5_5_5_UNORM              UINT32_C(0x0C)
#define PM4_A830_FMT_5_6_5_UNORM                UINT32_C(0x0E)
#define PM4_A830_FMT_8_8_UNORM                  UINT32_C(0x0F)
#define PM4_A830_FMT_8_8_SNORM                  UINT32_C(0x10)
#define PM4_A830_FMT_8_8_UINT                   UINT32_C(0x11)
#define PM4_A830_FMT_8_8_SINT                   UINT32_C(0x12)
#define PM4_A830_FMT_16_UNORM                   UINT32_C(0x15)
#define PM4_A830_FMT_16_SNORM                   UINT32_C(0x16)
#define PM4_A830_FMT_16_FLOAT                   UINT32_C(0x17)
#define PM4_A830_FMT_16_UINT                    UINT32_C(0x18)
#define PM4_A830_FMT_16_SINT                    UINT32_C(0x19)
#define PM4_A830_FMT_8_8_8_8_UNORM              UINT32_C(0x30)
#define PM4_A830_FMT_8_8_8_8_SNORM              UINT32_C(0x32)
#define PM4_A830_FMT_8_8_8_8_UINT               UINT32_C(0x33)
#define PM4_A830_FMT_8_8_8_8_SINT               UINT32_C(0x34)
#define PM4_A830_FMT_9_9_9_E5_FLOAT             UINT32_C(0x35)
#define PM4_A830_FMT_10_10_10_2_UNORM           UINT32_C(0x36)
#define PM4_A830_FMT_10_10_10_2_UNORM_DEST      UINT32_C(0x37)
#define PM4_A830_FMT_10_10_10_2_UINT            UINT32_C(0x3A)
#define PM4_A830_FMT_11_11_10_FLOAT             UINT32_C(0x42)
#define PM4_A830_FMT_16_16_UNORM                UINT32_C(0x43)
#define PM4_A830_FMT_16_16_SNORM                UINT32_C(0x44)
#define PM4_A830_FMT_16_16_FLOAT                UINT32_C(0x45)
#define PM4_A830_FMT_16_16_UINT                 UINT32_C(0x46)
#define PM4_A830_FMT_16_16_SINT                 UINT32_C(0x47)
#define PM4_A830_FMT_32_FLOAT                   UINT32_C(0x4A)
#define PM4_A830_FMT_32_UINT                    UINT32_C(0x4B)
#define PM4_A830_FMT_32_SINT                    UINT32_C(0x4C)
#define PM4_A830_FMT_16_16_16_16_UNORM          UINT32_C(0x60)
#define PM4_A830_FMT_16_16_16_16_SNORM          UINT32_C(0x61)
#define PM4_A830_FMT_16_16_16_16_FLOAT          UINT32_C(0x62)
#define PM4_A830_FMT_16_16_16_16_UINT           UINT32_C(0x63)
#define PM4_A830_FMT_16_16_16_16_SINT           UINT32_C(0x64)
#define PM4_A830_FMT_32_32_FLOAT                UINT32_C(0x67)
#define PM4_A830_FMT_32_32_UINT                 UINT32_C(0x68)
#define PM4_A830_FMT_32_32_SINT                 UINT32_C(0x69)
#define PM4_A830_FMT_32_32_32_UINT              UINT32_C(0x72)
#define PM4_A830_FMT_32_32_32_SINT              UINT32_C(0x73)
#define PM4_A830_FMT_32_32_32_FLOAT             UINT32_C(0x74)
#define PM4_A830_FMT_32_32_32_32_FLOAT          UINT32_C(0x82)
#define PM4_A830_FMT_32_32_32_32_UINT           UINT32_C(0x83)
#define PM4_A830_FMT_32_32_32_32_SINT           UINT32_C(0x84)
#define PM4_A830_FMT_G8R8B8R8_422_UNORM         UINT32_C(0x8C)
#define PM4_A830_FMT_R8G8R8B8_422_UNORM         UINT32_C(0x8D)
#define PM4_A830_FMT_R8_G8B8_2PLANE_420_UNORM   UINT32_C(0x8E)
#define PM4_A830_FMT_P010                       UINT32_C(0x9A)
#define PM4_A830_FMT_ETC2_RG11_UNORM            UINT32_C(0xAB)
#define PM4_A830_FMT_ETC2_RG11_SNORM            UINT32_C(0xAC)
#define PM4_A830_FMT_ETC2_R11_UNORM             UINT32_C(0xAD)
#define PM4_A830_FMT_ETC2_R11_SNORM             UINT32_C(0xAE)
#define PM4_A830_FMT_ETC2_RGB8                  UINT32_C(0xB0)
#define PM4_A830_FMT_ETC2_RGBA8                 UINT32_C(0xB1)
#define PM4_A830_FMT_ETC2_RGB8A1                UINT32_C(0xB2)
#define PM4_A830_FMT_DXT1                       UINT32_C(0xB3)
#define PM4_A830_FMT_DXT3                       UINT32_C(0xB4)
#define PM4_A830_FMT_DXT5                       UINT32_C(0xB5)
#define PM4_A830_FMT_RGTC1_UNORM_FAST           UINT32_C(0xB7)
#define PM4_A830_FMT_RGTC1_SNORM_FAST           UINT32_C(0xB9)
#define PM4_A830_FMT_RGTC2_UNORM_FAST           UINT32_C(0xBB)
#define PM4_A830_FMT_RGTC2_SNORM_FAST           UINT32_C(0xBD)
#define PM4_A830_FMT_BPTC_UFLOAT                UINT32_C(0xBE)
#define PM4_A830_FMT_BPTC_FLOAT                 UINT32_C(0xBF)
#define PM4_A830_FMT_BPTC                       UINT32_C(0xC0)
#define PM4_A830_FMT_ASTC_4x4                   UINT32_C(0xC1)
#define PM4_A830_FMT_ASTC_5x4                   UINT32_C(0xC2)
#define PM4_A830_FMT_ASTC_5x5                   UINT32_C(0xC3)
#define PM4_A830_FMT_ASTC_6x5                   UINT32_C(0xC4)
#define PM4_A830_FMT_ASTC_6x6                   UINT32_C(0xC5)
#define PM4_A830_FMT_ASTC_8x5                   UINT32_C(0xC6)
#define PM4_A830_FMT_ASTC_8x6                   UINT32_C(0xC7)
#define PM4_A830_FMT_ASTC_8x8                   UINT32_C(0xC8)
#define PM4_A830_FMT_ASTC_10x5                  UINT32_C(0xC9)
#define PM4_A830_FMT_ASTC_10x6                  UINT32_C(0xCA)
#define PM4_A830_FMT_ASTC_10x8                  UINT32_C(0xCB)
#define PM4_A830_FMT_ASTC_10x10                 UINT32_C(0xCC)
#define PM4_A830_FMT_ASTC_12x10                 UINT32_C(0xCD)
#define PM4_A830_FMT_ASTC_12x12                 UINT32_C(0xCE)
#define PM4_A830_FMT_NONE                       UINT32_C(0xFF)

static inline uint64_t pm4_a830_pack_bindless_base_desc(uint64_t gpu_va, uint32_t desc_size_enum) {
    return (gpu_va & ~UINT64_C(0x3)) | ((uint64_t)desc_size_enum & UINT64_C(0x3));
}

static inline uint32_t pm4_a830_pack_ubo_dw0(uint64_t gpu_va) {
    return (uint32_t)(gpu_va & UINT64_C(0xFFFFFFFF));
}

static inline uint32_t pm4_a830_pack_ubo_dw1(uint64_t gpu_va, uint32_t size_vec4s) {
    uint32_t clamped = (size_vec4s > UINT32_C(0x7FFF)) ? UINT32_C(0x7FFF) : size_vec4s;
    return ((uint32_t)(gpu_va >> 32) & UINT32_C(0x1FFFF)) | (clamped << 17);
}

static inline uint32_t pm4_a830_pack_memobj_buf_dw0(uint64_t gpu_va) {
    return (uint32_t)(gpu_va & UINT64_C(0xFFFFFFFF));
}

static inline uint32_t pm4_a830_pack_memobj_buf_dw1(uint64_t gpu_va, uint32_t struct_size_texels) {
    return ((uint32_t)(gpu_va >> 32) & UINT32_C(0x1FFFF)) |
           ((PM4_A830_TEX_BUFFER & UINT32_C(0x7)) << 17) |
           ((struct_size_texels & UINT32_C(0xFFF)) << 20);
}

static inline uint32_t pm4_a830_pack_memobj_buf_dw3(uint32_t fmt_hw, uint32_t swap,
                                                    uint32_t sx, uint32_t sy,
                                                    uint32_t sz, uint32_t sw) {
    return (fmt_hw & UINT32_C(0xFF)) |
           ((swap & UINT32_C(0x3)) << 8) |
           ((sx & UINT32_C(0x7)) << 10) |
           ((sy & UINT32_C(0x7)) << 13) |
           ((sz & UINT32_C(0x7)) << 16) |
           ((sw & UINT32_C(0x7)) << 19);
}

static inline uint32_t pm4_a830_pack_cs_const_config(uint32_t constlen_vec4,
                                                     uint32_t enabled,
                                                     uint32_t read_imm_shared) {
    uint32_t aligned = (constlen_vec4 + UINT32_C(3)) & ~UINT32_C(3);
    return (((aligned >> 2) & UINT32_C(0xFF)) << 0) |
           (enabled ? PM4_A830_SP_CONST_CONFIG_ENABLED : UINT32_C(0)) |
           (read_imm_shared ? PM4_A830_SP_CONST_CONFIG_READ_IMM_SHARED : UINT32_C(0));
}

static inline uint32_t pm4_a830_pack_pvt_mem_param(uint32_t size_per_item,
                                                   uint32_t hw_stack_size) {
    return (((size_per_item >> 9) & UINT32_C(0xFF)) << 0) |
           ((hw_stack_size & UINT32_C(0xFF)) << 24);
}

static inline uint32_t pm4_a830_pack_pvt_mem_size(uint32_t total_size,
                                                  uint32_t per_wave) {
    return (((total_size >> 12) & UINT32_C(0x3FFFF)) << 0) |
           (per_wave ? (UINT32_C(1) << 31) : UINT32_C(0));
}

static inline uint32_t pm4_a830_pack_pvt_mem_stack_offset(uint32_t offset) {
    return (offset >> 11) & UINT32_C(0x7FFFF);
}

#ifdef __cplusplus
}
#endif

#endif /* A830_REGS_H */
