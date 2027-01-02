/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Generated/frozen from schema/command_batch.schema (ABI v1.0). */
#ifndef A830_PM4_COMMAND_BATCH_H
#define A830_PM4_COMMAND_BATCH_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "a830_pm4/fence_contract.h"
#include "a830_pm4/resource_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

#define A830_COMMAND_BATCH_MAGIC         UINT32_C(0x4e4d4342) /* "NMCB" */
#define A830_COMMAND_BATCH_ABI_MAJOR     UINT16_C(1)
#define A830_COMMAND_BATCH_ABI_MINOR     UINT16_C(2)
#define A830_COMMAND_BATCH_MAX_BYTES     UINT32_C(268435456)  /* 256 MiB */
#define A830_COMMAND_BATCH_MAX_COMMANDS  UINT32_C(1048576)
#define A830_COMMAND_BATCH_MAX_RESOURCES UINT32_C(65536)
#define A830_COMMAND_BATCH_MAX_RELOCS    UINT32_C(1048576)
#define A830_COMMAND_BATCH_MAX_FENCES    UINT32_C(4096)
#define A830_MAX_IB_SEGMENTS_PER_SUBMIT  UINT32_C(128)

enum A830CommandOpcode {
    A830_CMD_NOP                        = 0,
    A830_CMD_BEGIN_PASS                 = 1,
    A830_CMD_END_PASS                   = 2,
    A830_CMD_BIND_COMPUTE_PIPELINE      = 10,
    A830_CMD_DISPATCH_COMPUTE           = 11,
    A830_CMD_DISPATCH_COMPUTE_INDIRECT  = 12,
    A830_CMD_SET_COMPUTE_BINDLESS       = 13,
    A830_CMD_BLIT_FILL_BUFFER           = 20,
    A830_CMD_BLIT_COPY_BUFFER           = 21,
    A830_CMD_BLIT_COPY_BUFFER_TO_TEXTURE = 22,
    A830_CMD_BLIT_COPY_TEXTURE_TO_BUFFER = 23,
    A830_CMD_BLIT_COPY_TEXTURE          = 24,
    A830_CMD_BLIT_CLEAR_TEXTURE         = 25,
    A830_CMD_BLIT_GENERATE_MIPMAPS      = 26,
    A830_CMD_BARRIER                    = 30,
    A830_CMD_WRITE_TIMESTAMP            = 31,
    A830_CMD_WAIT_FENCE                 = 32,
    A830_CMD_SIGNAL_FENCE               = 33,
    A830_CMD_DRAW_PRIMITIVES            = 40,
    A830_CMD_DRAW_INDEXED_PRIMITIVES    = 41,
    A830_CMD_BIND_RENDER_PIPELINE       = 42,
    A830_CMD_SET_VIEWPORT_SCISSOR       = 43,
    A830_CMD_SET_VERTEX_BUFFERS         = 44,
    A830_CMD_SET_DEPTH_STENCIL_STATE    = 45,
    A830_CMD_SET_BLEND_COLOR            = 46,
    A830_CMD_SET_GRAPHICS_CONSTANTS     = 47,
    A830_CMD_SET_GRAPHICS_BINDLESS      = 48,
    A830_CMD_SET_SHADER_UBO             = 49,
    A830_CMD_PRESENT_SCANOUT            = 50,
    A830_CMD_SET_FS_PREFETCH            = 51,
    A830_CMD_DRAW_PRIMITIVES_INDIRECT   = 52,
    A830_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT = 53,
    A830_CMD_SET_DEPTH_BIAS             = 54,
    A830_CMD_SET_VISIBILITY_RESULT      = 55,
};

enum A830VisibilityResultMode {
    A830_VISIBILITY_RESULT_DISABLED = 0,
    A830_VISIBILITY_RESULT_BOOLEAN  = 1,
    A830_VISIBILITY_RESULT_COUNTING = 2,
};

enum A830VisibilityResultType {
    A830_VISIBILITY_RESULT_TYPE_RESET      = 0,
    A830_VISIBILITY_RESULT_TYPE_ACCUMULATE = 1,
};

/* Inline flag bits for A830_CMD_BEGIN_PASS (`inline_args[2]`). */
#define A830_BEGIN_PASS_FLAG_RASTER_ORDER_FEEDBACK (UINT64_C(1) << 0)
#define A830_BEGIN_PASS_FLAG_VISIBILITY_ACCUMULATE (UINT64_C(1) << 1)
#define A830_BEGIN_PASS_FLAG_PREPASS_RB_TO_TPL1       (UINT64_C(1) << 2)
#define A830_BEGIN_PASS_FLAG_PREPASS_RB_TO_TPL1_DEPTH (UINT64_C(1) << 3)

/* Phase 3 3D Graphics enums (ABI v1.1) */
enum A830LoadAction {
    A830_LOAD_ACTION_DONT_CARE = 0,
    A830_LOAD_ACTION_LOAD      = 1,
    A830_LOAD_ACTION_CLEAR     = 2,
};

enum A830StoreAction {
    A830_STORE_ACTION_DONT_CARE                    = 0,
    A830_STORE_ACTION_STORE                        = 1,
    A830_STORE_ACTION_MULTISAMPLE_RESOLVE          = 2,
    A830_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE = 3,
};

enum A830RenderMode {
    A830_RENDER_MODE_SYSMEM = 0,
    A830_RENDER_MODE_GMEM   = 1,
};

enum A830PrimitiveType {
    A830_CB_PRIM_POINT_LIST     = 0,
    A830_CB_PRIM_LINE_LIST      = 1,
    A830_CB_PRIM_LINE_STRIP     = 2,
    A830_CB_PRIM_TRIANGLE_LIST  = 3,
    A830_CB_PRIM_TRIANGLE_STRIP = 4,
    A830_CB_PRIM_LINE_LOOP      = 5,
    A830_CB_PRIM_TRIANGLE_FAN   = 6,
};

enum A830CullMode {
    A830_CB_CULL_NONE  = 0,
    A830_CB_CULL_FRONT = 1,
    A830_CB_CULL_BACK  = 2,
};

enum A830CompareFunc {
    A830_CB_COMPARE_NEVER         = 0,
    A830_CB_COMPARE_LESS          = 1,
    A830_CB_COMPARE_EQUAL         = 2,
    A830_CB_COMPARE_LESS_EQUAL    = 3,
    A830_CB_COMPARE_GREATER       = 4,
    A830_CB_COMPARE_NOT_EQUAL     = 5,
    A830_CB_COMPARE_GREATER_EQUAL = 6,
    A830_CB_COMPARE_ALWAYS        = 7,
};

enum A830IndexType {
    A830_INDEX_TYPE_UINT16 = 0,
    A830_INDEX_TYPE_UINT32 = 1,
};

enum A830VertexFormat {
    A830_VTX_FMT_NONE              = 0,
    A830_VTX_FMT_FLOAT             = 1,
    A830_VTX_FMT_FLOAT2            = 2,
    A830_VTX_FMT_FLOAT3            = 3,
    A830_VTX_FMT_FLOAT4            = 4,
    A830_VTX_FMT_UCHAR4_NORM       = 5,
    A830_VTX_FMT_HALF2             = 6,
    A830_VTX_FMT_HALF4             = 7,
    A830_VTX_FMT_UINT              = 8,
    A830_VTX_FMT_UINT4             = 9,
    A830_VTX_FMT_UCHAR             = 10,
    A830_VTX_FMT_UCHAR_NORM        = 11,
    A830_VTX_FMT_UCHAR2            = 12,
    A830_VTX_FMT_UCHAR2_NORM       = 13,
    A830_VTX_FMT_UCHAR3            = 14,
    A830_VTX_FMT_UCHAR3_NORM       = 15,
    A830_VTX_FMT_UCHAR4            = 16,
    A830_VTX_FMT_CHAR              = 17,
    A830_VTX_FMT_CHAR_NORM         = 18,
    A830_VTX_FMT_CHAR2             = 19,
    A830_VTX_FMT_CHAR2_NORM        = 20,
    A830_VTX_FMT_CHAR3             = 21,
    A830_VTX_FMT_CHAR3_NORM        = 22,
    A830_VTX_FMT_CHAR4             = 23,
    A830_VTX_FMT_CHAR4_NORM        = 24,
    A830_VTX_FMT_USHORT            = 25,
    A830_VTX_FMT_USHORT_NORM       = 26,
    A830_VTX_FMT_USHORT2           = 27,
    A830_VTX_FMT_USHORT2_NORM      = 28,
    A830_VTX_FMT_USHORT3           = 29,
    A830_VTX_FMT_USHORT3_NORM      = 30,
    A830_VTX_FMT_USHORT4           = 31,
    A830_VTX_FMT_USHORT4_NORM      = 32,
    A830_VTX_FMT_SHORT             = 33,
    A830_VTX_FMT_SHORT_NORM        = 34,
    A830_VTX_FMT_SHORT2            = 35,
    A830_VTX_FMT_SHORT2_NORM       = 36,
    A830_VTX_FMT_SHORT3            = 37,
    A830_VTX_FMT_SHORT3_NORM       = 38,
    A830_VTX_FMT_SHORT4            = 39,
    A830_VTX_FMT_SHORT4_NORM       = 40,
    A830_VTX_FMT_HALF              = 41,
    A830_VTX_FMT_HALF3             = 42,
    A830_VTX_FMT_INT               = 43,
    A830_VTX_FMT_INT2              = 44,
    A830_VTX_FMT_INT3              = 45,
    A830_VTX_FMT_INT4              = 46,
    A830_VTX_FMT_UINT2             = 47,
    A830_VTX_FMT_UINT3             = 48,
    A830_VTX_FMT_UCHAR4_NORM_BGRA  = 49,
    A830_VTX_FMT_UINT1010102_NORM  = 50,
    A830_VTX_FMT_INT1010102_NORM   = 51,
};

enum A830BlendFactor {
    A830_CB_BLEND_ZERO                  = 0,
    A830_CB_BLEND_ONE                   = 1,
    A830_CB_BLEND_SRC_COLOR             = 2,
    A830_CB_BLEND_ONE_MINUS_SRC_COLOR   = 3,
    A830_CB_BLEND_SRC_ALPHA             = 4,
    A830_CB_BLEND_ONE_MINUS_SRC_ALPHA   = 5,
    A830_CB_BLEND_DST_COLOR             = 6,
    A830_CB_BLEND_ONE_MINUS_DST_COLOR   = 7,
    A830_CB_BLEND_DST_ALPHA             = 8,
    A830_CB_BLEND_ONE_MINUS_DST_ALPHA   = 9,
    A830_CB_BLEND_SRC_ALPHA_SATURATED   = 10,
    A830_CB_BLEND_BLEND_COLOR           = 11,
    A830_CB_BLEND_ONE_MINUS_BLEND_COLOR = 12,
    A830_CB_BLEND_BLEND_ALPHA           = 13,
    A830_CB_BLEND_ONE_MINUS_BLEND_ALPHA = 14,
    A830_CB_BLEND_SRC1_COLOR            = 15,
    A830_CB_BLEND_ONE_MINUS_SRC1_COLOR  = 16,
    A830_CB_BLEND_SRC1_ALPHA            = 17,
    A830_CB_BLEND_ONE_MINUS_SRC1_ALPHA  = 18,
};

enum A830BlendOp {
    A830_CB_BLEND_OP_ADD              = 0,
    A830_CB_BLEND_OP_SUBTRACT         = 1,
    A830_CB_BLEND_OP_REVERSE_SUBTRACT = 2,
    A830_CB_BLEND_OP_MIN              = 3,
    A830_CB_BLEND_OP_MAX              = 4,
};

enum A830CommandFlags {
    A830_CMD_FLAG_IN_UNSPLITTABLE_PASS      = 1u << 0,
    A830_CMD_FLAG_SAFE_SPLIT_POINT          = 1u << 1,
    A830_CMD_FLAG_REQUIRES_CACHE_FLUSH      = 1u << 2,
    A830_CMD_FLAG_REQUIRES_CACHE_INVALIDATE = 1u << 3,
};

enum A830BatchFlags {
    A830_BATCH_FLAG_RELEASE_NO_SAMPLING = 1u << 0,
    A830_BATCH_FLAG_DIAG_TRACE_ENABLED  = 1u << 1,
    A830_BATCH_FLAG_ALLOW_GMEM_BINNING  = 1u << 2,
    A830_BATCH_FLAG_ALLOW_UBWC          = 1u << 3,
};

enum A830IbSegmentFlags {
    A830_IB_SEG_REQUIRES_STATE_RESTORE = 1u << 0,
    A830_IB_SEG_HAS_PRE_BARRIER        = 1u << 1,
    A830_IB_SEG_HAS_POST_BARRIER       = 1u << 2,
    A830_IB_SEG_CONTAINS_COMPUTE       = 1u << 3,
    A830_IB_SEG_CONTAINS_BLIT          = 1u << 4,
    A830_IB_SEG_CONTAINS_RENDER_PASS   = 1u << 5,
};

/* A830RenderPassAttachmentDesc.flags bits for combined DEPTH32_FLOAT_STENCIL8 stencil actions
 * and Phase 3 Layer 5 MSAA trailing resolve target attachment (zero ABI struct change). */
#define A830_ATT_FLAG_STENCIL_LOAD_SHIFT   0u
#define A830_ATT_FLAG_STENCIL_LOAD_MASK    0x3u
#define A830_ATT_FLAG_STENCIL_STORE_SHIFT  2u
#define A830_ATT_FLAG_STENCIL_STORE_MASK   0x3u
#define A830_ATT_FLAG_HAS_STENCIL_ACTIONS  (1u << 4)
#define A830_ATT_FLAG_HAS_RESOLVE_TARGET   (1u << 5)
#define A830_ATT_FLAG_HAS_SEPARATE_STENCIL (1u << 6)
#define A830_ATT_FLAG_MEMORYLESS           (1u << 7)
#define A830_ATT_FLAG_HAS_LRZ              (1u << 8)

/* Optional 8-byte payload flags for A830_CMD_DRAW_INDEXED_PRIMITIVES[_INDIRECT].
 * Declared as an unscoped enum (matching A830_IB_SEG_* above) so C and global C++
 * callers (pm4-a830) get compile-time constants without macro-expanding
 * `namespace nm::pm4 { constexpr uint32_t A830_CB_PRIM_RESTART_FLAG_* }` in pm4-a740. */
#ifndef A830_CB_PRIM_RESTART_FLAG_DISABLE
enum {
    A830_CB_PRIM_RESTART_FLAG_DISABLE      = 1u << 0,
    A830_CB_PRIM_RESTART_FLAG_CUSTOM_INDEX = 1u << 1,
};
#endif

/* Inline flag bits for A830_CMD_SET_DEPTH_BIAS (inline_args[2]). */
#define A830_DEPTH_BIAS_FLAG_POLY_OFFSET_EN  (1u << 0)
#define A830_DEPTH_BIAS_FLAG_APPLY_CLIP_MODE (1u << 1)
#define A830_DEPTH_BIAS_FLAG_HAS_CULL_STATE       (1u << 2)
#define A830_DEPTH_BIAS_CULL_SHIFT                3u
#define A830_DEPTH_BIAS_CULL_MASK                 0x3u
#define A830_DEPTH_BIAS_FLAG_FRONT_CW             (1u << 5)
#define A830_DEPTH_BIAS_FLAG_DEPTH_CLIP_NEG1_TO_1 (1u << 6)
#define A830_DEPTH_BIAS_FLAG_VP_XFORM_DISABLE     (1u << 7)

typedef enum A830EmitStatus {
    A830_EMIT_OK                                = 0,
    A830_EMIT_ERR_INVALID_ARGUMENT              = -1,
    A830_EMIT_ERR_INVALID_MAGIC                 = -2,
    A830_EMIT_ERR_UNSUPPORTED_ABI_VERSION       = -3,
    A830_EMIT_ERR_BOUNDS_OVERFLOW               = -4,
    A830_EMIT_ERR_CHECKSUM_MISMATCH             = -5,
    A830_EMIT_ERR_ADDRESS_SPACE_GEN_MISMATCH    = -6,
    A830_EMIT_ERR_UNSPLITTABLE_PASS             = -7,
    A830_EMIT_ERR_SEGMENT_LIMIT_EXCEEDED        = -8,
    A830_EMIT_ERR_INVALID_COMMAND_OPCODE        = -9,
    A830_EMIT_ERR_INVALID_ALIGNMENT             = -10,
    A830_EMIT_ERR_OUT_OF_CAPACITY               = -11,
    A830_EMIT_ERR_UNSUPPORTED_FEATURE           = -12,
} A830EmitStatus;

typedef struct A830CommandBatchHeader {
    uint32_t magic;
    uint16_t abi_major;
    uint16_t abi_minor;
    uint32_t total_bytes;
    uint32_t header_bytes;
    uint64_t feature_bits;
    uint32_t backend_kind;
    uint32_t flags;
    uint64_t address_space_generation;
    uint64_t batch_id;
    uint32_t command_count;
    uint32_t resource_count;
    uint32_t reloc_count;
    uint32_t fence_count;
    uint32_t commands_offset;
    uint32_t commands_bytes;
    uint32_t resources_offset;
    uint32_t resources_bytes;
    uint32_t relocs_offset;
    uint32_t relocs_bytes;
    uint32_t fences_offset;
    uint32_t fences_bytes;
    uint32_t payload_offset;
    uint32_t payload_bytes;
    uint32_t checksum;
    uint32_t reserved;
} A830CommandBatchHeader;

typedef struct A830CommandRecord {
    uint16_t opcode;
    uint16_t flags;
    uint32_t pass_id;
    uint32_t resource_start;
    uint32_t resource_count;
    uint32_t payload_offset;
    uint32_t payload_bytes;
    uint64_t inline_args[5];
} A830CommandRecord;

typedef struct A830RelocEntry {
    uint32_t command_index;
    uint32_t resource_index;
    uint64_t offset_in_resource;
    uint64_t expected_va;
    uint32_t access_flags;
    uint32_t reserved;
} A830RelocEntry;

typedef struct A830IbSegmentDesc {
    uint32_t ib_index;
    uint32_t word_offset;
    uint32_t word_count;
    uint32_t bo_ref_start;
    uint32_t bo_ref_count;
    uint32_t reloc_start;
    uint32_t reloc_count;
    uint32_t flags;
} A830IbSegmentDesc;

/* Phase 3 Layer 1 zero-padding 3D command payload structs (ABI v1.1). */
typedef struct A830RenderPassAttachmentDesc {
    uint64_t va;
    uint64_t size_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
    uint32_t array_pitch_bytes;
    uint16_t pixel_format;
    uint16_t layout;
    uint16_t load_action;
    uint16_t store_action;
    uint32_t clear_value[4];
    uint32_t sample_count;
    uint32_t flags;
} A830RenderPassAttachmentDesc;

typedef struct A830RenderPassBeginPayload {
    uint32_t color_count;
    uint32_t has_depth_stencil;
    uint32_t render_width;
    uint32_t render_height;
    uint32_t sample_count;
    uint32_t render_mode;
    uint32_t stencil_clear_value;
    uint32_t reserved;
    A830RenderPassAttachmentDesc colors[8];
    A830RenderPassAttachmentDesc depth_stencil;
} A830RenderPassBeginPayload;

typedef struct A830RenderPipelinePayload {
    uint64_t vs_va;
    uint32_t vs_constlen_vec4s;
    uint32_t vs_instrlen;
    uint32_t vs_full_regs;
    uint32_t vs_half_regs;
    uint32_t vs_branchstack;
    uint32_t vs_flags;
    uint64_t fs_va;
    uint32_t fs_constlen_vec4s;
    uint32_t fs_instrlen;
    uint32_t fs_full_regs;
    uint32_t fs_half_regs;
    uint32_t fs_branchstack;
    uint32_t fs_flags;
    uint32_t vpc_stride;
    uint32_t pos_loc;
    uint32_t psize_loc;
    uint32_t num_nonpos_var;
    uint32_t vs_out_count;
    uint32_t vfd_vertex_regid;
    uint32_t vfd_instance_regid;
    uint32_t ps_ij_persp_pixel_regid;
    uint32_t vs_out_reg[4];
    uint32_t vs_vpc_dst[4];
    uint32_t cull_mode;
    uint32_t front_facing_cw;
    uint32_t fill_mode;
    uint32_t sample_count;
    uint32_t color_write_mask;
    uint32_t blend_enable;
    uint32_t src_rgb_factor;
    uint32_t dst_rgb_factor;
    uint32_t rgb_blend_op;
    uint32_t src_alpha_factor;
    uint32_t dst_alpha_factor;
    uint32_t alpha_blend_op;
    uint32_t mrt0_format;
    uint32_t ps_output_regid;
    uint32_t ps_sysval_regs;
    uint32_t reserved;
} A830RenderPipelinePayload;

/* A830ViewportScissorPayload.flags bits. */
#define A830_VIEWPORT_FLAG_DEPTH_CLIP_NEG1_TO_1   (1u << 0)

typedef struct A830ViewportScissorPayload {
    float origin_x;
    float origin_y;
    float width;
    float height;
    float znear;
    float zfar;
    uint32_t scissor_x;
    uint32_t scissor_y;
    uint32_t scissor_w;
    uint32_t scissor_h;
    uint32_t viewport_index;
    uint32_t viewport_count;
    uint32_t guardband_horz;
    uint32_t guardband_vert;
    uint32_t flags;
    uint32_t reserved;
} A830ViewportScissorPayload;

typedef struct A830VertexBufferBinding {
    uint64_t va;
    uint64_t size_bytes;
    uint32_t stride;
    uint32_t step_function;
} A830VertexBufferBinding;

typedef struct A830VertexAttributeDesc {
    uint32_t buffer_index;
    uint32_t offset;
    uint32_t vertex_format;
    uint32_t dst_regid;
} A830VertexAttributeDesc;

typedef struct A830VertexInputPayload {
    uint32_t binding_count;
    uint32_t attr_count;
    uint32_t reserved0;
    uint32_t reserved1;
    A830VertexBufferBinding bindings[16];
    A830VertexAttributeDesc attrs[16];
} A830VertexInputPayload;

typedef struct A830DepthStencilPayload {
    uint32_t depth_test_enable;
    uint32_t depth_write_enable;
    uint32_t depth_compare_func;
    uint32_t stencil_enable;
    uint32_t stencil_front_word;
    uint32_t stencil_back_word;
    uint32_t stencil_read_write_mask;
    uint32_t stencil_ref;
} A830DepthStencilPayload;

typedef struct A830FsPrefetchCmd {
    uint16_t samp_bindless_id;
    uint16_t tex_bindless_id;
    uint8_t src;
    uint8_t samp_id;
    uint8_t tex_id;
    uint8_t dst;
    uint8_t wrmask;
    uint8_t half_precision;
    uint8_t bindless;
    uint8_t cmd;
    uint32_t reserved;
} A830FsPrefetchCmd;

typedef struct A830FsPrefetchPayload {
    uint32_t count;
    uint32_t ij_write_disable;
    uint32_t end_of_quad;
    uint32_t reserved;
    A830FsPrefetchCmd cmds[4];
} A830FsPrefetchPayload;

/* Phase 3 Layer 7: Optional trailing Multi-MRT (1..8) extension payload appended after
 * A830RenderPipelinePayload in A830_CMD_BIND_RENDER_PIPELINE (zero breaking ABI change). */
typedef struct A830RenderPipelineMrtState {
    uint16_t pixel_format;
    uint8_t color_write_mask;
    uint8_t blend_enable;
    uint8_t src_rgb_factor;
    uint8_t dst_rgb_factor;
    uint8_t rgb_blend_op;
    uint8_t src_alpha_factor;
    uint8_t dst_alpha_factor;
    uint8_t alpha_blend_op;
    uint8_t ps_output_regid;
    uint8_t ps_output_half;
    uint32_t reserved;
} A830RenderPipelineMrtState;

/* A830RenderPipelineLinkageExtPayload.flags bits (P0-1 full 3D linkage & FS sysvals). */
#define A830_LINK_FLAG_HAS_VARMASK         (1u << 0)
#define A830_LINK_FLAG_FRAG_FACE           (1u << 1)
#define A830_LINK_FLAG_SAMPLE_SHADING      (1u << 2)
#define A830_LINK_FLAG_POST_DEPTH_COVERAGE (1u << 3)
#define A830_LINK_FLAG_NEED_PIXLOD         (1u << 4)
#define A830_LINK_FLAG_NEED_FULL_QUAD      (1u << 5)
#define A830_LINK_FLAG_DUAL_SRC_BLEND      (1u << 6)
#define A830_LINK_FLAG_FORCE_LATE_Z        (1u << 7)
#define A830_LINK_FLAG_PREFETCH_END_OF_QUAD (1u << 8)
#define A830_LINK_FLAG_FS_HAS_KILL         (1u << 9)

/* A830RenderPipelineExt2Payload.ext2_flags bits (VS/FS private scratch, clip/cull, VS driver params). */
#define A830_EXT2_FLAG_VS_PVT_PER_WAVE     (1u << 0)
#define A830_EXT2_FLAG_FS_PVT_PER_WAVE     (1u << 1)
#define A830_EXT2_FLAG_HAS_PSIZE           (1u << 2)
#define A830_EXT2_FLAG_ALPHA_TO_COVERAGE   (1u << 3)
#define A830_EXT2_FLAG_ALPHA_TO_ONE        (1u << 4)
#define A830_EXT2_FLAG_RASTER_DISCARD        (1u << 5)
#define A830_EXT2_FLAG_LOGIC_OP_ENABLE       (1u << 6)
#define A830_EXT2_FLAG_DEPTH_CLIP_NEG1_TO_1  (1u << 7)
#define A830_EXT2_FLAG_LOGIC_OP_SHIFT        8u
#define A830_EXT2_FLAG_LOGIC_OP_MASK       (0xFu << A830_EXT2_FLAG_LOGIC_OP_SHIFT)

typedef struct A830RenderPipelineMrtExtPayload {
    uint32_t mrt_count;
    uint32_t fs_depth_regid;
    uint32_t fs_smask_regid;
    uint32_t flags;
    A830RenderPipelineMrtState mrts[8];
} A830RenderPipelineMrtExtPayload;

/* Optional trailing Full 3D Linkage & FS Sysval extension payload appended after
 * A830RenderPipelineMrtExtPayload in A830_CMD_BIND_RENDER_PIPELINE (192 + 144 + 264 = 600B).
 * Covers all 16 SP_VS_OUTPUT_REG / 8 SP_VS_VPC_DEST_REG (up to 32 VS outputs), VPC interp/replace
 * modes, exact varmask, SIV locs, and all A740 FS sysval / barycentric registers. */
typedef struct A830RenderPipelineLinkageExtPayload {
    uint32_t flags;
    uint32_t sp_out_reg_count;
    uint32_t sp_vpc_dst_count;
    uint32_t layer_loc;
    uint32_t viewport_loc;
    uint32_t primid_loc;
    uint32_t viewid_loc;
    uint32_t fs_fragcoord_compmask;
    uint32_t fs_face_regid;
    uint32_t fs_sample_id_regid;
    uint32_t fs_sample_mask_in_regid;
    uint32_t fs_coord_xy_regid;
    uint32_t fs_coord_zw_regid;
    uint32_t fs_stencilref_regid;
    uint32_t fs_ij_regid[7];
    uint32_t reserved;
    uint32_t vs_out_reg[16];
    uint32_t vs_vpc_dst[8];
    uint32_t vpc_interp_mode[8];
    uint32_t vpc_ps_repl_mode[8];
    uint32_t varmask[4];
} A830RenderPipelineLinkageExtPayload;

/* Optional trailing Extended 3D Pipeline payload appended after A830RenderPipelineLinkageExtPayload
 * in A830_CMD_BIND_RENDER_PIPELINE (192 + 144 + 264 + 64 = 664B, zero breaking ABI change).
 * Carries VS/FS private scratch memory BOs, VS draw driver-param const offset, clip distance
 * linkage, and alpha-to-coverage/alpha-to-one/raster-discard flags. */
typedef struct A830RenderPipelineExt2Payload {
    uint64_t vs_pvtmem_va;
    uint64_t fs_pvtmem_va;
    uint32_t vs_pvtmem_size_per_item;
    uint32_t vs_pvtmem_total_size;
    uint32_t fs_pvtmem_size_per_item;
    uint32_t fs_pvtmem_total_size;
    uint32_t vs_driver_param_offset_vec4;
    uint32_t vs_driver_param_dwords;
    uint32_t clip_mask;
    uint32_t clip_dist_03_loc;
    uint32_t clip_dist_47_loc;
    uint32_t ext2_flags;
    uint32_t reserved0;
    uint32_t reserved1;
} A830RenderPipelineExt2Payload;

/* Phase 3 Layer 6: Hardware A2D linear mipmap generation payload for A830_CMD_BLIT_GENERATE_MIPMAPS. */
typedef struct A830MipmapGenPayload {
    uint64_t base_va;
    uint64_t total_size_bytes;
    uint32_t width0;
    uint32_t height0;
    uint32_t pitch0;
    uint32_t layer_size_bytes;
    uint16_t pixel_format;
    uint16_t layout;
    uint16_t mip_levels;
    uint16_t array_layers;
    uint32_t pitchalign_shift;
    uint32_t flags;
} A830MipmapGenPayload;

/* Phase 3 Layer 8A: Hardware A2D Buffer <-> Texture region copy payload for
 * A830_CMD_BLIT_COPY_BUFFER_TO_TEXTURE (22) and A830_CMD_BLIT_COPY_TEXTURE_TO_BUFFER (23). */
typedef struct A830BufferTextureCopyPayload {
    uint64_t buf_va;
    uint64_t tex_va;
    uint64_t tex_size_bytes;
    uint32_t buf_bytes_per_row;
    uint32_t tex_bytes_per_row;
    uint32_t tex_width;
    uint32_t tex_height;
    uint32_t origin_x;
    uint32_t origin_y;
    uint32_t copy_width;
    uint32_t copy_height;
    uint16_t pixel_format;
    uint16_t tex_layout;
    uint32_t flags;
} A830BufferTextureCopyPayload;

A830_CB_STATIC_ASSERT(sizeof(A830RenderPassAttachmentDesc) == 64, "NmRenderPassAttachmentDesc must be 64 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830RenderPassBeginPayload) == 608, "NmRenderPassBeginPayload must be 608 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830RenderPipelinePayload) == 192, "NmRenderPipelinePayload must be 192 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830ViewportScissorPayload) == 64, "NmViewportScissorPayload must be 64 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830VertexBufferBinding) == 24, "NmVertexBufferBinding must be 24 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830VertexAttributeDesc) == 16, "NmVertexAttributeDesc must be 16 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830VertexInputPayload) == 656, "NmVertexInputPayload must be 656 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830DepthStencilPayload) == 32, "NmDepthStencilPayload must be 32 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830FsPrefetchCmd) == 16, "NmFsPrefetchCmd must be 16 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830FsPrefetchPayload) == 80, "NmFsPrefetchPayload must be 80 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830RenderPipelineMrtState) == 16, "NmRenderPipelineMrtState must be 16 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830RenderPipelineMrtExtPayload) == 144, "NmRenderPipelineMrtExtPayload must be 144 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830RenderPipelineLinkageExtPayload) == 264, "NmRenderPipelineLinkageExtPayload must be 264 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830RenderPipelineLinkageExtPayload, fs_ij_regid) == 56, "link.fs_ij_regid");
A830_CB_STATIC_ASSERT(offsetof(A830RenderPipelineLinkageExtPayload, vs_out_reg) == 88, "link.vs_out_reg");
A830_CB_STATIC_ASSERT(offsetof(A830RenderPipelineLinkageExtPayload, vs_vpc_dst) == 152, "link.vs_vpc_dst");
A830_CB_STATIC_ASSERT(offsetof(A830RenderPipelineLinkageExtPayload, vpc_interp_mode) == 184, "link.vpc_interp_mode");
A830_CB_STATIC_ASSERT(offsetof(A830RenderPipelineLinkageExtPayload, vpc_ps_repl_mode) == 216, "link.vpc_ps_repl_mode");
A830_CB_STATIC_ASSERT(offsetof(A830RenderPipelineLinkageExtPayload, varmask) == 248, "link.varmask");
A830_CB_STATIC_ASSERT(sizeof(A830RenderPipelineExt2Payload) == 64, "NmRenderPipelineExt2Payload must be 64 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830RenderPipelineExt2Payload, vs_pvtmem_size_per_item) == 16, "ext2.vs_pvtmem_size_per_item");
A830_CB_STATIC_ASSERT(offsetof(A830RenderPipelineExt2Payload, vs_driver_param_offset_vec4) == 32, "ext2.vs_driver_param_offset_vec4");
A830_CB_STATIC_ASSERT(offsetof(A830RenderPipelineExt2Payload, clip_mask) == 40, "ext2.clip_mask");
A830_CB_STATIC_ASSERT(offsetof(A830RenderPipelineExt2Payload, ext2_flags) == 52, "ext2.ext2_flags");
A830_CB_STATIC_ASSERT(sizeof(A830MipmapGenPayload) == 48, "NmMipmapGenPayload must be 48 bytes");
A830_CB_STATIC_ASSERT(sizeof(A830BufferTextureCopyPayload) == 64, "NmBufferTextureCopyPayload must be 64 bytes");

A830_CB_STATIC_ASSERT(sizeof(A830CommandBatchHeader) == 112, "NmCommandBatchHeader must be 112 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, magic) == 0, "hdr.magic");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, abi_major) == 4, "hdr.abi_major");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, abi_minor) == 6, "hdr.abi_minor");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, total_bytes) == 8, "hdr.total_bytes");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, header_bytes) == 12, "hdr.header_bytes");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, feature_bits) == 16, "hdr.feature_bits");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, backend_kind) == 24, "hdr.backend_kind");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, flags) == 28, "hdr.flags");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, address_space_generation) == 32, "hdr.as_gen");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, batch_id) == 40, "hdr.batch_id");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, command_count) == 48, "hdr.command_count");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, resource_count) == 52, "hdr.resource_count");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, reloc_count) == 56, "hdr.reloc_count");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, fence_count) == 60, "hdr.fence_count");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, commands_offset) == 64, "hdr.commands_offset");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, commands_bytes) == 68, "hdr.commands_bytes");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, resources_offset) == 72, "hdr.resources_offset");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, resources_bytes) == 76, "hdr.resources_bytes");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, relocs_offset) == 80, "hdr.relocs_offset");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, relocs_bytes) == 84, "hdr.relocs_bytes");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, fences_offset) == 88, "hdr.fences_offset");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, fences_bytes) == 92, "hdr.fences_bytes");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, payload_offset) == 96, "hdr.payload_offset");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, payload_bytes) == 100, "hdr.payload_bytes");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, checksum) == 104, "hdr.checksum");
A830_CB_STATIC_ASSERT(offsetof(A830CommandBatchHeader, reserved) == 108, "hdr.reserved");

A830_CB_STATIC_ASSERT(sizeof(A830CommandRecord) == 64, "NmCommandRecord must be 64 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830CommandRecord, opcode) == 0, "cmd.opcode");
A830_CB_STATIC_ASSERT(offsetof(A830CommandRecord, flags) == 2, "cmd.flags");
A830_CB_STATIC_ASSERT(offsetof(A830CommandRecord, pass_id) == 4, "cmd.pass_id");
A830_CB_STATIC_ASSERT(offsetof(A830CommandRecord, resource_start) == 8, "cmd.resource_start");
A830_CB_STATIC_ASSERT(offsetof(A830CommandRecord, resource_count) == 12, "cmd.resource_count");
A830_CB_STATIC_ASSERT(offsetof(A830CommandRecord, payload_offset) == 16, "cmd.payload_offset");
A830_CB_STATIC_ASSERT(offsetof(A830CommandRecord, payload_bytes) == 20, "cmd.payload_bytes");
A830_CB_STATIC_ASSERT(offsetof(A830CommandRecord, inline_args) == 24, "cmd.inline_args");

A830_CB_STATIC_ASSERT(sizeof(A830RelocEntry) == 32, "NmRelocEntry must be 32 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830RelocEntry, command_index) == 0, "reloc.command_index");
A830_CB_STATIC_ASSERT(offsetof(A830RelocEntry, resource_index) == 4, "reloc.resource_index");
A830_CB_STATIC_ASSERT(offsetof(A830RelocEntry, offset_in_resource) == 8, "reloc.offset_in_resource");
A830_CB_STATIC_ASSERT(offsetof(A830RelocEntry, expected_va) == 16, "reloc.expected_va");
A830_CB_STATIC_ASSERT(offsetof(A830RelocEntry, access_flags) == 24, "reloc.access_flags");
A830_CB_STATIC_ASSERT(offsetof(A830RelocEntry, reserved) == 28, "reloc.reserved");

A830_CB_STATIC_ASSERT(sizeof(A830IbSegmentDesc) == 32, "NmIbSegmentDesc must be 32 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830IbSegmentDesc, ib_index) == 0, "seg.ib_index");
A830_CB_STATIC_ASSERT(offsetof(A830IbSegmentDesc, word_offset) == 4, "seg.word_offset");
A830_CB_STATIC_ASSERT(offsetof(A830IbSegmentDesc, word_count) == 8, "seg.word_count");
A830_CB_STATIC_ASSERT(offsetof(A830IbSegmentDesc, bo_ref_start) == 12, "seg.bo_ref_start");
A830_CB_STATIC_ASSERT(offsetof(A830IbSegmentDesc, bo_ref_count) == 16, "seg.bo_ref_count");
A830_CB_STATIC_ASSERT(offsetof(A830IbSegmentDesc, reloc_start) == 20, "seg.reloc_start");
A830_CB_STATIC_ASSERT(offsetof(A830IbSegmentDesc, reloc_count) == 24, "seg.reloc_count");
A830_CB_STATIC_ASSERT(offsetof(A830IbSegmentDesc, flags) == 28, "seg.flags");

/* IEEE 802.3 CRC32 (reflected polynomial 0xEDB88320), 256-entry compile-time lookup table. */
static inline uint32_t a830_crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
    static const uint32_t kNmCrc32Table[256] = {
        UINT32_C(0x00000000), UINT32_C(0x77073096), UINT32_C(0xEE0E612C), UINT32_C(0x990951BA),
        UINT32_C(0x076DC419), UINT32_C(0x706AF48F), UINT32_C(0xE963A535), UINT32_C(0x9E6495A3),
        UINT32_C(0x0EDB8832), UINT32_C(0x79DCB8A4), UINT32_C(0xE0D5E91E), UINT32_C(0x97D2D988),
        UINT32_C(0x09B64C2B), UINT32_C(0x7EB17CBD), UINT32_C(0xE7B82D07), UINT32_C(0x90BF1D91),
        UINT32_C(0x1DB71064), UINT32_C(0x6AB020F2), UINT32_C(0xF3B97148), UINT32_C(0x84BE41DE),
        UINT32_C(0x1ADAD47D), UINT32_C(0x6DDDE4EB), UINT32_C(0xF4D4B551), UINT32_C(0x83D385C7),
        UINT32_C(0x136C9856), UINT32_C(0x646BA8C0), UINT32_C(0xFD62F97A), UINT32_C(0x8A65C9EC),
        UINT32_C(0x14015C4F), UINT32_C(0x63066CD9), UINT32_C(0xFA0F3D63), UINT32_C(0x8D080DF5),
        UINT32_C(0x3B6E20C8), UINT32_C(0x4C69105E), UINT32_C(0xD56041E4), UINT32_C(0xA2677172),
        UINT32_C(0x3C03E4D1), UINT32_C(0x4B04D447), UINT32_C(0xD20D85FD), UINT32_C(0xA50AB56B),
        UINT32_C(0x35B5A8FA), UINT32_C(0x42B2986C), UINT32_C(0xDBBBC9D6), UINT32_C(0xACBCF940),
        UINT32_C(0x32D86CE3), UINT32_C(0x45DF5C75), UINT32_C(0xDCD60DCF), UINT32_C(0xABD13D59),
        UINT32_C(0x26D930AC), UINT32_C(0x51DE003A), UINT32_C(0xC8D75180), UINT32_C(0xBFD06116),
        UINT32_C(0x21B4F4B5), UINT32_C(0x56B3C423), UINT32_C(0xCFBA9599), UINT32_C(0xB8BDA50F),
        UINT32_C(0x2802B89E), UINT32_C(0x5F058808), UINT32_C(0xC60CD9B2), UINT32_C(0xB10BE924),
        UINT32_C(0x2F6F7C87), UINT32_C(0x58684C11), UINT32_C(0xC1611DAB), UINT32_C(0xB6662D3D),
        UINT32_C(0x76DC4190), UINT32_C(0x01DB7106), UINT32_C(0x98D220BC), UINT32_C(0xEFD5102A),
        UINT32_C(0x71B18589), UINT32_C(0x06B6B51F), UINT32_C(0x9FBFE4A5), UINT32_C(0xE8B8D433),
        UINT32_C(0x7807C9A2), UINT32_C(0x0F00F934), UINT32_C(0x9609A88E), UINT32_C(0xE10E9818),
        UINT32_C(0x7F6A0DBB), UINT32_C(0x086D3D2D), UINT32_C(0x91646C97), UINT32_C(0xE6635C01),
        UINT32_C(0x6B6B51F4), UINT32_C(0x1C6C6162), UINT32_C(0x856530D8), UINT32_C(0xF262004E),
        UINT32_C(0x6C0695ED), UINT32_C(0x1B01A57B), UINT32_C(0x8208F4C1), UINT32_C(0xF50FC457),
        UINT32_C(0x65B0D9C6), UINT32_C(0x12B7E950), UINT32_C(0x8BBEB8EA), UINT32_C(0xFCB9887C),
        UINT32_C(0x62DD1DDF), UINT32_C(0x15DA2D49), UINT32_C(0x8CD37CF3), UINT32_C(0xFBD44C65),
        UINT32_C(0x4DB26158), UINT32_C(0x3AB551CE), UINT32_C(0xA3BC0074), UINT32_C(0xD4BB30E2),
        UINT32_C(0x4ADFA541), UINT32_C(0x3DD895D7), UINT32_C(0xA4D1C46D), UINT32_C(0xD3D6F4FB),
        UINT32_C(0x4369E96A), UINT32_C(0x346ED9FC), UINT32_C(0xAD678846), UINT32_C(0xDA60B8D0),
        UINT32_C(0x44042D73), UINT32_C(0x33031DE5), UINT32_C(0xAA0A4C5F), UINT32_C(0xDD0D7CC9),
        UINT32_C(0x5005713C), UINT32_C(0x270241AA), UINT32_C(0xBE0B1010), UINT32_C(0xC90C2086),
        UINT32_C(0x5768B525), UINT32_C(0x206F85B3), UINT32_C(0xB966D409), UINT32_C(0xCE61E49F),
        UINT32_C(0x5EDEF90E), UINT32_C(0x29D9C998), UINT32_C(0xB0D09822), UINT32_C(0xC7D7A8B4),
        UINT32_C(0x59B33D17), UINT32_C(0x2EB40D81), UINT32_C(0xB7BD5C3B), UINT32_C(0xC0BA6CAD),
        UINT32_C(0xEDB88320), UINT32_C(0x9ABFB3B6), UINT32_C(0x03B6E20C), UINT32_C(0x74B1D29A),
        UINT32_C(0xEAD54739), UINT32_C(0x9DD277AF), UINT32_C(0x04DB2615), UINT32_C(0x73DC1683),
        UINT32_C(0xE3630B12), UINT32_C(0x94643B84), UINT32_C(0x0D6D6A3E), UINT32_C(0x7A6A5AA8),
        UINT32_C(0xE40ECF0B), UINT32_C(0x9309FF9D), UINT32_C(0x0A00AE27), UINT32_C(0x7D079EB1),
        UINT32_C(0xF00F9344), UINT32_C(0x8708A3D2), UINT32_C(0x1E01F268), UINT32_C(0x6906C2FE),
        UINT32_C(0xF762575D), UINT32_C(0x806567CB), UINT32_C(0x196C3671), UINT32_C(0x6E6B06E7),
        UINT32_C(0xFED41B76), UINT32_C(0x89D32BE0), UINT32_C(0x10DA7A5A), UINT32_C(0x67DD4ACC),
        UINT32_C(0xF9B9DF6F), UINT32_C(0x8EBEEFF9), UINT32_C(0x17B7BE43), UINT32_C(0x60B08ED5),
        UINT32_C(0xD6D6A3E8), UINT32_C(0xA1D1937E), UINT32_C(0x38D8C2C4), UINT32_C(0x4FDFF252),
        UINT32_C(0xD1BB67F1), UINT32_C(0xA6BC5767), UINT32_C(0x3FB506DD), UINT32_C(0x48B2364B),
        UINT32_C(0xD80D2BDA), UINT32_C(0xAF0A1B4C), UINT32_C(0x36034AF6), UINT32_C(0x41047A60),
        UINT32_C(0xDF60EFC3), UINT32_C(0xA867DF55), UINT32_C(0x316E8EEF), UINT32_C(0x4669BE79),
        UINT32_C(0xCB61B38C), UINT32_C(0xBC66831A), UINT32_C(0x256FD2A0), UINT32_C(0x5268E236),
        UINT32_C(0xCC0C7795), UINT32_C(0xBB0B4703), UINT32_C(0x220216B9), UINT32_C(0x5505262F),
        UINT32_C(0xC5BA3BBE), UINT32_C(0xB2BD0B28), UINT32_C(0x2BB45A92), UINT32_C(0x5CB36A04),
        UINT32_C(0xC2D7FFA7), UINT32_C(0xB5D0CF31), UINT32_C(0x2CD99E8B), UINT32_C(0x5BDEAE1D),
        UINT32_C(0x9B64C2B0), UINT32_C(0xEC63F226), UINT32_C(0x756AA39C), UINT32_C(0x026D930A),
        UINT32_C(0x9C0906A9), UINT32_C(0xEB0E363F), UINT32_C(0x72076785), UINT32_C(0x05005713),
        UINT32_C(0x95BF4A82), UINT32_C(0xE2B87A14), UINT32_C(0x7BB12BAE), UINT32_C(0x0CB61B38),
        UINT32_C(0x92D28E9B), UINT32_C(0xE5D5BE0D), UINT32_C(0x7CDCEFB7), UINT32_C(0x0BDBDF21),
        UINT32_C(0x86D3D2D4), UINT32_C(0xF1D4E242), UINT32_C(0x68DDB3F8), UINT32_C(0x1FDA836E),
        UINT32_C(0x81BE16CD), UINT32_C(0xF6B9265B), UINT32_C(0x6FB077E1), UINT32_C(0x18B74777),
        UINT32_C(0x88085AE6), UINT32_C(0xFF0F6A70), UINT32_C(0x66063BCA), UINT32_C(0x11010B5C),
        UINT32_C(0x8F659EFF), UINT32_C(0xF862AE69), UINT32_C(0x616BFFD3), UINT32_C(0x166CCF45),
        UINT32_C(0xA00AE278), UINT32_C(0xD70DD2EE), UINT32_C(0x4E048354), UINT32_C(0x3903B3C2),
        UINT32_C(0xA7672661), UINT32_C(0xD06016F7), UINT32_C(0x4969474D), UINT32_C(0x3E6E77DB),
        UINT32_C(0xAED16A4A), UINT32_C(0xD9D65ADC), UINT32_C(0x40DF0B66), UINT32_C(0x37D83BF0),
        UINT32_C(0xA9BCAE53), UINT32_C(0xDEBB9EC5), UINT32_C(0x47B2CF7F), UINT32_C(0x30B5FFE9),
        UINT32_C(0xBDBDF21C), UINT32_C(0xCABAC28A), UINT32_C(0x53B39330), UINT32_C(0x24B4A3A6),
        UINT32_C(0xBAD03605), UINT32_C(0xCDD70693), UINT32_C(0x54DE5729), UINT32_C(0x23D967BF),
        UINT32_C(0xB3667A2E), UINT32_C(0xC4614AB8), UINT32_C(0x5D681B02), UINT32_C(0x2A6F2B94),
        UINT32_C(0xB40BBE37), UINT32_C(0xC30C8EA1), UINT32_C(0x5A05DF1B), UINT32_C(0x2D02EF8D)
    };
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; ++i) {
        c = kNmCrc32Table[(c ^ (uint32_t)data[i]) & UINT32_C(0xFF)] ^ (c >> 8);
    }
    return ~c;
}

static inline uint32_t a830_command_batch_compute_checksum(const uint8_t *batch_bytes, size_t len) {
    if (!batch_bytes || len < sizeof(A830CommandBatchHeader)) {
        return 0;
    }
    const size_t csum_off = offsetof(A830CommandBatchHeader, checksum);
    const uint8_t zeros[4] = {0, 0, 0, 0};
    uint32_t crc = 0;
    crc = a830_crc32_update(crc, batch_bytes, csum_off);
    crc = a830_crc32_update(crc, zeros, sizeof(zeros));
    crc = a830_crc32_update(crc, batch_bytes + csum_off + 4, len - (csum_off + 4));
    return crc;
}

static inline int a830_range_valid(uint32_t offset, uint32_t bytes, uint32_t header_bytes,
                                 uint32_t total_bytes, uint32_t align) {
    if (bytes == 0) {
        return (offset <= total_bytes) ? 1 : 0;
    }
    if (offset < header_bytes) {
        return 0;
    }
    if (align > 1 && (offset % align) != 0) {
        return 0;
    }
    uint64_t end = (uint64_t)offset + (uint64_t)bytes;
    return (end <= (uint64_t)total_bytes) ? 1 : 0;
}

/* Overflow-safe validation of an immutable CommandBatch byte slice.
 * All structural, ABI, bounds, overlap, generation, resource, command, reloc, and fence checks
 * always run. Only CRC32 re-computation is gated by `verify_checksum != 0`. */
static inline A830EmitStatus a830_command_batch_validate_opts(const uint8_t *batch_bytes, size_t len,
                                                          uint64_t expected_as_generation,
                                                          int verify_checksum) {
    if (!batch_bytes || len < sizeof(A830CommandBatchHeader)) {
        return A830_EMIT_ERR_BOUNDS_OVERFLOW;
    }
    A830CommandBatchHeader hdr;
    memcpy(&hdr, batch_bytes, sizeof(hdr));

    if (hdr.magic != A830_COMMAND_BATCH_MAGIC) {
        return A830_EMIT_ERR_INVALID_MAGIC;
    }
    if (hdr.abi_major != A830_COMMAND_BATCH_ABI_MAJOR || hdr.abi_minor > A830_COMMAND_BATCH_ABI_MINOR) {
        return A830_EMIT_ERR_UNSUPPORTED_ABI_VERSION;
    }
    if (hdr.header_bytes != sizeof(A830CommandBatchHeader) ||
        hdr.total_bytes < hdr.header_bytes ||
        hdr.total_bytes > A830_COMMAND_BATCH_MAX_BYTES ||
        (size_t)hdr.total_bytes != len) {
        return A830_EMIT_ERR_BOUNDS_OVERFLOW;
    }
    if (hdr.reserved != 0) {
        return A830_EMIT_ERR_INVALID_ARGUMENT;
    }
    if (hdr.backend_kind != A830_BACKEND_LINUX_MSM && hdr.backend_kind != A830_BACKEND_XNU_ADRENO) {
        return A830_EMIT_ERR_INVALID_ARGUMENT;
    }
    if (expected_as_generation != 0 && hdr.address_space_generation != expected_as_generation) {
        return A830_EMIT_ERR_ADDRESS_SPACE_GEN_MISMATCH;
    }
    if (hdr.command_count > A830_COMMAND_BATCH_MAX_COMMANDS ||
        hdr.resource_count > A830_COMMAND_BATCH_MAX_RESOURCES ||
        hdr.reloc_count > A830_COMMAND_BATCH_MAX_RELOCS ||
        hdr.fence_count > A830_COMMAND_BATCH_MAX_FENCES) {
        return A830_EMIT_ERR_BOUNDS_OVERFLOW;
    }

    if ((uint64_t)hdr.command_count * sizeof(A830CommandRecord) != (uint64_t)hdr.commands_bytes ||
        (uint64_t)hdr.resource_count * sizeof(A830ResourceDescriptor) != (uint64_t)hdr.resources_bytes ||
        (uint64_t)hdr.reloc_count * sizeof(A830RelocEntry) != (uint64_t)hdr.relocs_bytes ||
        (uint64_t)hdr.fence_count * sizeof(A830FenceDependency) != (uint64_t)hdr.fences_bytes) {
        return A830_EMIT_ERR_BOUNDS_OVERFLOW;
    }

    if (!a830_range_valid(hdr.commands_offset, hdr.commands_bytes, hdr.header_bytes, hdr.total_bytes, 8) ||
        !a830_range_valid(hdr.resources_offset, hdr.resources_bytes, hdr.header_bytes, hdr.total_bytes, 8) ||
        !a830_range_valid(hdr.relocs_offset, hdr.relocs_bytes, hdr.header_bytes, hdr.total_bytes, 8) ||
        !a830_range_valid(hdr.fences_offset, hdr.fences_bytes, hdr.header_bytes, hdr.total_bytes, 8) ||
        !a830_range_valid(hdr.payload_offset, hdr.payload_bytes, hdr.header_bytes, hdr.total_bytes, 4)) {
        return A830_EMIT_ERR_BOUNDS_OVERFLOW;
    }

    /* Reject overlapping non-empty table ranges. */
    const uint64_t spans[5][2] = {
        { (uint64_t)hdr.commands_offset,  (uint64_t)hdr.commands_offset  + (uint64_t)hdr.commands_bytes },
        { (uint64_t)hdr.resources_offset, (uint64_t)hdr.resources_offset + (uint64_t)hdr.resources_bytes },
        { (uint64_t)hdr.relocs_offset,    (uint64_t)hdr.relocs_offset    + (uint64_t)hdr.relocs_bytes },
        { (uint64_t)hdr.fences_offset,    (uint64_t)hdr.fences_offset    + (uint64_t)hdr.fences_bytes },
        { (uint64_t)hdr.payload_offset,   (uint64_t)hdr.payload_offset   + (uint64_t)hdr.payload_bytes },
    };
    for (int i = 0; i < 5; ++i) {
        if (spans[i][0] == spans[i][1]) continue;
        for (int j = i + 1; j < 5; ++j) {
            if (spans[j][0] == spans[j][1]) continue;
            if (spans[i][0] < spans[j][1] && spans[j][0] < spans[i][1]) {
                return A830_EMIT_ERR_BOUNDS_OVERFLOW;
            }
        }
    }

    if (verify_checksum != 0) {
        uint32_t expected_crc = a830_command_batch_compute_checksum(batch_bytes, len);
        if (expected_crc != hdr.checksum) {
            return A830_EMIT_ERR_CHECKSUM_MISMATCH;
        }
    }

    /* Validate every resource's address_space_generation and VA bounds. */
    for (uint32_t i = 0; i < hdr.resource_count; ++i) {
        A830ResourceDescriptor desc;
        memcpy(&desc, batch_bytes + hdr.resources_offset + (size_t)i * sizeof(desc), sizeof(desc));
        if (desc.token.id == 0) {
            return A830_EMIT_ERR_INVALID_ARGUMENT;
        }
        if (desc.gpu_addr.va > UINT64_MAX - desc.gpu_addr.size_bytes) {
            return A830_EMIT_ERR_BOUNDS_OVERFLOW;
        }
        if (desc.gpu_addr.address_space_generation != hdr.address_space_generation) {
            return A830_EMIT_ERR_ADDRESS_SPACE_GEN_MISMATCH;
        }
    }

    /* Validate command resource slices and payload ranges. */
    for (uint32_t i = 0; i < hdr.command_count; ++i) {
        A830CommandRecord cmd;
        memcpy(&cmd, batch_bytes + hdr.commands_offset + (size_t)i * sizeof(cmd), sizeof(cmd));
        uint64_t res_end = (uint64_t)cmd.resource_start + (uint64_t)cmd.resource_count;
        if (res_end > (uint64_t)hdr.resource_count) {
            return A830_EMIT_ERR_BOUNDS_OVERFLOW;
        }
        uint64_t pay_end = (uint64_t)cmd.payload_offset + (uint64_t)cmd.payload_bytes;
        if (pay_end > (uint64_t)hdr.payload_bytes) {
            return A830_EMIT_ERR_BOUNDS_OVERFLOW;
        }
    }

    /* Validate reloc indices, overflow-safe VA arithmetic, and offsets. */
    for (uint32_t i = 0; i < hdr.reloc_count; ++i) {
        A830RelocEntry reloc;
        memcpy(&reloc, batch_bytes + hdr.relocs_offset + (size_t)i * sizeof(reloc), sizeof(reloc));
        if (reloc.command_index >= hdr.command_count || reloc.resource_index >= hdr.resource_count) {
            return A830_EMIT_ERR_BOUNDS_OVERFLOW;
        }
        A830ResourceDescriptor desc;
        memcpy(&desc, batch_bytes + hdr.resources_offset + (size_t)reloc.resource_index * sizeof(desc), sizeof(desc));
        if (reloc.offset_in_resource > desc.gpu_addr.size_bytes) {
            return A830_EMIT_ERR_BOUNDS_OVERFLOW;
        }
        if (reloc.offset_in_resource > UINT64_MAX - desc.gpu_addr.va) {
            return A830_EMIT_ERR_BOUNDS_OVERFLOW;
        }
        if (desc.gpu_addr.va + reloc.offset_in_resource != reloc.expected_va) {
            return A830_EMIT_ERR_INVALID_ARGUMENT;
        }
    }

    /* Validate fence entries belong to the batch backend domain and valid op_kind. */
    for (uint32_t i = 0; i < hdr.fence_count; ++i) {
        A830FenceDependency fence;
        memcpy(&fence, batch_bytes + hdr.fences_offset + (size_t)i * sizeof(fence), sizeof(fence));
        if (fence.token.backend_kind != hdr.backend_kind) {
            return A830_EMIT_ERR_INVALID_ARGUMENT;
        }
        if (fence.op_kind < A830_FENCE_OP_WAIT || fence.op_kind > A830_FENCE_OP_EVENT_WAIT) {
            return A830_EMIT_ERR_INVALID_ARGUMENT;
        }
    }

    return A830_EMIT_OK;
}

/* Overflow-safe strict validation of an immutable CommandBatch byte slice (including CRC32). */
static inline A830EmitStatus a830_command_batch_validate(const uint8_t *batch_bytes, size_t len,
                                                     uint64_t expected_as_generation) {
    return a830_command_batch_validate_opts(batch_bytes, len, expected_as_generation, 1);
}

#ifdef __cplusplus
}
#endif

#endif /* A830_PM4_COMMAND_BATCH_H */
