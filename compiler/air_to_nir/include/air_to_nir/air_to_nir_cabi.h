/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Zero-m2v Apple AIR -> Mesa NIR -> Adreno 740 IR3 Compiler C ABI.
 * Zero libLLVM, zero metal2vulkan, zero Vulkan/Turnip runtime linkage.
 * Safe for inclusion from C11, C++20, ObjC++, and Rust bindgen/FFI. */
#ifndef A830_AIR_TO_NIR_CABI_H
#define A830_AIR_TO_NIR_CABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define A830_AIR_CHIP_ADRENO_740      UINT32_C(0x43050a01)
#define A830_AIR_CHIP_ADRENO_750      UINT32_C(0x43051401)
#define A830_AIR_CHIP_ADRENO_830      UINT32_C(0x44050001)
#define A830_AIR_CABI_VERSION         UINT32_C(5) /* v5: A830AirFuncConstValue 32-byte data[32] for 64-bit/bfloat FCs */
#define A830_AIR_MAX_SAMPLER_PREFETCH UINT32_C(4)
#define A830_AIR_INVALID_REGID        UINT32_C(0xFC)

typedef struct A830AirCompiler     A830AirCompiler;
typedef struct A830AirCompilerPool A830AirCompilerPool;

typedef enum A830AirShaderStage {
    A830_AIR_STAGE_VERTEX   = 0,
    A830_AIR_STAGE_FRAGMENT = 1,
    A830_AIR_STAGE_COMPUTE  = 2,
    A830_AIR_STAGE_VISIBLE  = 4,
    A830_AIR_STAGE_EXTERN   = 5,
    A830_AIR_STAGE_UNKNOWN  = 255,
} A830AirShaderStage;

typedef enum A830AirStatus {
    A830_AIR_OK                           = 0,
    A830_AIR_ERR_INVALID_ARGUMENT         = -1,
    A830_AIR_ERR_UNSUPPORTED_CHIP         = -2,
    A830_AIR_ERR_INVALID_MTLB             = -3,
    A830_AIR_ERR_FUNCTION_NOT_FOUND       = -4,
    A830_AIR_ERR_INVALID_BITCODE          = -5,
    A830_AIR_ERR_UNSUPPORTED_STAGE        = -6,
    A830_AIR_ERR_UNSUPPORTED_OPCODE       = -7,
    A830_AIR_ERR_UNSUPPORTED_INTRINSIC    = -8,
    A830_AIR_ERR_MISSING_LINKED_FUNCTION  = -9,
    A830_AIR_ERR_MISSING_REQUIRED_FC      = -10,
    A830_AIR_ERR_NIR_LOWERING_FAILED      = -11,
    A830_AIR_ERR_NIR_VALIDATION_FAILED    = -12,
    A830_AIR_ERR_IR3_COMPILE_FAILED       = -13,
    A830_AIR_ERR_BACKEND_UNAVAILABLE      = -14,
    A830_AIR_ERR_OUT_OF_MEMORY            = -15,
} A830AirStatus;

enum A830AirCompileFlags {
    A830_AIR_FLAG_ALLOW_FP16      = 1u << 0, /* Preserve native 16-bit half ALU (mad.f16) */
    A830_AIR_FLAG_BINDLESS        = 1u << 1, /* Emit A740 bindless_resource_ir3 descriptors */
    A830_AIR_FLAG_CAPTURE_DISASM  = 1u << 2, /* Capture IR3 disassembly string */
    A830_AIR_FLAG_CAPTURE_NIR     = 1u << 3, /* Capture lowered NIR text */
    A830_AIR_FLAG_VERIFY_MTLB_SHA = 1u << 4, /* Verify MTLB per-module SHA-256 hash */
    A830_AIR_FLAG_FS_DESC_SET_1   = 1u << 5, /* Emit Fragment bindless resources in desc_set=1 (SP_BINDLESS_BASE[1]) for VS/FS isolation */
    A830_AIR_FLAG_RASTER_SAMPLES_2 = 1u << 6, /* Render pipeline rasterSampleCount == 2 (air.get_num_samples) */
    A830_AIR_FLAG_RASTER_SAMPLES_4 = 1u << 7, /* Render pipeline rasterSampleCount == 4 (air.get_num_samples) */
    A830_AIR_FLAG_SINGLE_SAMPLE    = 1u << 8,  /* Lower texture2d_ms/MS fb-fetch/sample queries to 1x 2D */
    A830_AIR_FLAG_TIER2_ARGBUF     = 1u << 9,  /* Lower air.indirect_buffer pointers as Tier-2 64-bit GlobalAddr / desc_set 2&3 */
    A830_AIR_FLAG_TEX_MIP_TABLE    = 1u << 10, /* Redirect non-zero/dynamic LOD image writes to per-mip table slots 232..247 */
    A830_AIR_FLAG_GFX_BUF_VA_TABLE = 1u << 11, /* Populate __nm_buf_va_table (UBO slot 31) on VS/FS graphics encoders */
};

enum A830AirReflectionFlags {
    A830_AIR_REFL_USES_FP16         = 1u << 0,
    A830_AIR_REFL_USES_BINDLESS     = 1u << 1,
    A830_AIR_REFL_DOUBLE_THREADSIZE = 1u << 2,
    A830_AIR_REFL_WRITES_POSITION   = 1u << 3,
    A830_AIR_REFL_USES_DISCARD      = 1u << 4,
    A830_AIR_REFL_EARLY_PREAMBLE    = 1u << 5,
    A830_AIR_REFL_USES_SUBGROUPS    = 1u << 6,
    A830_AIR_REFL_USES_SHARED_MEM   = 1u << 7,
    A830_AIR_REFL_MERGED_REGS       = 1u << 8,  /* SP_*_CNTL_0.MERGEDREGS */
    A830_AIR_REFL_NEED_PIXLOD       = 1u << 9,  /* SP_PS_CNTL_0.PIXLODENABLE */
    A830_AIR_REFL_NEED_FULL_QUAD    = 1u << 10, /* SP_PS_CNTL_0.LODPIXMASK */
    A830_AIR_REFL_NO_EARLYZ         = 1u << 11, /* Prevents early-Z */
    A830_AIR_REFL_HAS_KILL          = 1u << 12, /* Shader executes kill/discard */
    A830_AIR_REFL_SAMPLE_SHADING    = 1u << 13, /* RB_PS_SAMPLEFREQ_CNTL */
    A830_AIR_REFL_DUAL_SRC_BLEND    = 1u << 14, /* SP_PS_OUTPUT_CNTL.DUAL_COLOR_IN_ENABLE */
    A830_AIR_REFL_WRITES_DEPTH      = 1u << 15, /* Writes FRAG_RESULT_DEPTH */
    A830_AIR_REFL_WRITES_SMASK      = 1u << 16, /* Writes FRAG_RESULT_SAMPLE_MASK */
    A830_AIR_REFL_WRITES_PSIZE      = 1u << 17, /* Writes VARYING_SLOT_PSIZ */
    A830_AIR_REFL_PVTMEM_PER_WAVE   = 1u << 18, /* SP_*_PVT_MEM_SIZE.PERWAVEMEMLAYOUT */
    A830_AIR_REFL_FRAG_FACE         = 1u << 19, /* GRAS_CL_INTERP_CNTL / RB_PS_INPUT_CNTL.FACENESS */
    A830_AIR_REFL_CS_FORCE_LINEAR       = 1u << 20, /* SP_CS_WIE_CNTL_1.WORKITEMRASTORDER_LINEAR */
    A830_AIR_REFL_CS_ROUND_ROBIN        = 1u << 21, /* SP_CS_CNTL_0.COMPUTERRMODEEN */
    A830_AIR_REFL_CS_HAS_BARRIER        = 1u << 22, /* v->has_barrier: all WG waves must be concurrent */
    A830_AIR_REFL_USES_SIMDGROUP_MATRIX = 1u << 23, /* Uses simdgroup_matrix_8x8 / async_copy (virtual 32-lane simdgroup) */
    A830_AIR_REFL_VS_WRITES_MEM         = 1u << 24, /* VS writes SSBO/global/image/atomic (unsafe for HW binning) */
};

typedef enum A830AirBindingKind {
    A830_AIR_BIND_BUFFER_DEVICE      = 1,
    A830_AIR_BIND_BUFFER_CONSTANT    = 2,
    A830_AIR_BIND_BUFFER_THREADGROUP = 3,
    A830_AIR_BIND_TEXTURE            = 4,
    A830_AIR_BIND_SAMPLER            = 5,
    A830_AIR_BIND_INLINE_SAMPLER     = 6,
    A830_AIR_BIND_FRAMEBUFFER_FETCH  = 7,
    A830_AIR_BIND_ARGUMENT_BUFFER    = 8,  /* Metal [[buffer(B)]] argument buffer (POD UBO at slot B; resource fields at 256+B*32+id) */
    A830_AIR_BIND_VISIBLE_FN_TABLE   = 9,  /* Metal visible_function_table at [[buffer(N)]] */
    A830_AIR_BIND_ARGBUF_TP_PTR      = 10, /* Promoted read-only Tier-2 argbuf 64-bit buffer ptr -> TP L1 descriptor (slots 200..231) */
    A830_AIR_BIND_TEX_MIP_TABLE      = 11, /* Per-mip image-store descriptor table (slots 232..247); metal_index=T, buffer_size=slot_count */
    A830_AIR_BIND_IMAGEBLOCK         = 12, /* Explicit compute imageblock<T, layout_explicit> backed by SLM (type_size = pixel bytes) */
} A830AirBindingKind;

typedef enum A830AirAccessFlags {
    A830_AIR_ACCESS_READ  = 1u << 0,
    A830_AIR_ACCESS_WRITE = 1u << 1,
} A830AirAccessFlags;

typedef enum A830AirFuncConstType {
    A830_AIR_FC_BOOL   = 1,
    A830_AIR_FC_INT8   = 2,
    A830_AIR_FC_UINT8  = 3,
    A830_AIR_FC_INT16  = 4,
    A830_AIR_FC_UINT16 = 5,
    A830_AIR_FC_INT32  = 6,
    A830_AIR_FC_UINT32 = 7,
    A830_AIR_FC_FLOAT  = 8,
    A830_AIR_FC_HALF   = 9,
    A830_AIR_FC_INT64  = 10,
    A830_AIR_FC_UINT64 = 11,
    A830_AIR_FC_BFLOAT = 12,
} A830AirFuncConstType;

/* Encode/decode optional vector width (2..4) in A830AirFuncConstInfo.type / A830AirFuncConstValue.type
 * while preserving exact scalar values (bits 8..15 == 0 means scalar / 1 component). */
#define A830_AIR_FC_MAKE_TYPE(base, comps) \
    (((uint32_t)(base) & 0xFFu) | (((uint32_t)(comps) > 1u) ? (((uint32_t)(comps) & 0xFFu) << 8) : 0u))
#define A830_AIR_FC_TYPE_BASE(t) \
    ((uint32_t)(t) & 0xFFu)
#define A830_AIR_FC_TYPE_COMPONENTS(t) \
    ((((uint32_t)(t) >> 8) & 0xFFu) ? (((uint32_t)(t) >> 8) & 0xFFu) : 1u)

typedef struct A830AirFuncConstValue {
    uint32_t index;
    uint32_t type;    /* A830_AIR_FC_MAKE_TYPE(A830AirFuncConstType, 1..4) */
    uint32_t size;    /* bytes (1, 2, 4, 8, or up to 32 for 64-bit vector) */
    uint8_t  data[32];
} A830AirFuncConstValue;

typedef struct A830AirLinkedFunction {
    /* Symbol referenced by caller (e.g. "custom_blend" or "custom_blend.MTL_VISIBLE_FN_REF"). */
    const char    *symbol_name;
    /* Provide EITHER metallib_bytes (+ entry_name) OR bitcode_bytes directly
     * (or both NULL when a VFT entry references a A830AirStitchGraph by symbol_name). */
    const uint8_t *metallib_bytes;
    size_t         metallib_size;
    const uint8_t *bitcode_bytes;
    size_t         bitcode_size;
    /* Optional function name inside metallib/bitcode (defaults to symbol_name if NULL/empty). */
    const char    *entry_name;
    /* Optional per-linked-function Metal function constants (zero-init safe). */
    const A830AirFuncConstValue *func_constants;
    uint32_t                   func_constant_count;
} A830AirLinkedFunction;

typedef struct A830AirVisibleFunctionTable {
    uint32_t                   location_index; /* Metal visible_function_table [[buffer(N)]] index */
    const A830AirLinkedFunction *entries;        /* Table slots 0..entry_count-1 */
    uint32_t                   entry_count;
} A830AirVisibleFunctionTable;

/* Flat POD representation of Apple Metal MTLFunctionStitchingGraph / GraphSPI (in-process lowering). */
typedef enum A830AirStitchInputKind {
    A830_AIR_STITCH_INPUT_NONE            = 0,
    A830_AIR_STITCH_INPUT_TEXTURE         = 1,
    A830_AIR_STITCH_INPUT_SAMPLER         = 2,
    A830_AIR_STITCH_INPUT_BUFFER_ADDRESS  = 3,
    A830_AIR_STITCH_INPUT_THREAD_POSITION = 4,
} A830AirStitchInputKind;

typedef struct A830AirStitchInput {
    uint32_t kind;        /* A830AirStitchInputKind */
    uint32_t binding;     /* Metal [[texture(N)]] / [[sampler(N)]] / [[buffer(N)]] bindIndex */
    uint64_t byte_offset; /* Byte offset for BUFFER_ADDRESS */
    uint32_t dereference; /* 1 if BUFFER_ADDRESS should be dereferenced when callee takes value */
    uint32_t reserved;
} A830AirStitchInput;

typedef struct A830AirStitchArg {
    uint32_t is_input; /* 1 = stitched graph input param `index`; 0 = output of nodes[index] */
    uint32_t index;
} A830AirStitchArg;

typedef struct A830AirStitchNode {
    const char           *callee_name;       /* NULL allowed when is_early_return != 0 */
    const A830AirStitchArg *args;
    uint32_t              arg_count;
    uint32_t              is_early_return;   /* 1 = MTLFunctionStitchingEarlyReturnNode (args[0] = bool cond) */
    const uint32_t       *control_deps;      /* Optional node indices that must execute before this node */
    uint32_t              control_dep_count;
} A830AirStitchNode;

typedef struct A830AirStitchGraph {
    const char                *symbol_name;
    const A830AirStitchNode     *nodes;
    uint32_t                   node_count;
    uint32_t                   output_node_index; /* UINT32_MAX for void GraphSPI compute kernels */
    const A830AirLinkedFunction *functions;
    uint32_t                   function_count;
    const A830AirStitchInput    *inputs;            /* Optional GraphSPI explicit resource/builtin inputs */
    uint32_t                   input_count;
} A830AirStitchGraph;

typedef struct A830AirCompileRequest {
    /* Provide EITHER metallib_bytes (+ function_name) OR bitcode_bytes directly
     * (or both NULL with stitched_functions for a standalone stitched entry function). */
    const uint8_t *metallib_bytes;
    size_t         metallib_size;
    const uint8_t *bitcode_bytes;
    size_t         bitcode_size;
    const char    *function_name;  /* Optional if bitcode/stitched_functions has a single entry point */
    uint32_t       flags;          /* A830AirCompileFlags */
    uint32_t       local_size_override[3]; /* Optional CS workgroup size if non-zero */

    const A830AirFuncConstValue *func_constants;
    uint32_t                   func_constant_count;

    const char *const *missing_linked_functions;
    uint32_t           missing_linked_function_count;

    /* Optional MTLLinkedFunctions direct visible function bindings (zero-init safe). */
    const A830AirLinkedFunction       *linked_functions;
    uint32_t                         linked_function_count;

    /* Optional MTLVisibleFunctionTable bindings (zero-init safe). */
    const A830AirVisibleFunctionTable *visible_function_tables;
    uint32_t                         visible_function_table_count;

    /* Optional MTLFunctionStitchingGraph stitched functions (zero-init safe).
     * Supports linked stitched callees (direct or VFT) and standalone stitched entry functions. */
    const A830AirStitchGraph          *stitched_functions;
    uint32_t                         stitched_function_count;
} A830AirCompileRequest;

/* Deterministic A740 bindless descriptor slot map (desc_set = 0):
 *   0..31         : direct [[buffer(0..31)]] (device / constant / argument-buffer POD UBO)
 *   32..159       : direct [[texture(0..127)]]
 *   160..175      : direct [[sampler(0..15)]]
 *   176..191      : inline constexpr samplers (!air.sampler_states)
 *   192..199      : framebuffer fetch [[color(0..7)]]
 *   256 + B*32+F  : argument buffer [[buffer(B)]] resource field [[id(F)]] */
typedef struct A830AirBinding {
    uint32_t kind;          /* A830AirBindingKind */
    uint32_t metal_index;   /* Metal [[buffer(N)]] / [[texture(N)]] / [[sampler(N)]] */
    uint32_t desc_set;      /* A740 bindless descriptor set (0) */
    uint32_t desc_slot;     /* A740 descriptor slot in set */
    uint32_t access;        /* A830AirAccessFlags */
    uint32_t address_space; /* LLVM addrspace (1=device, 2=constant, 3=threadgroup) */
    uint32_t tex_dim;       /* 1=1D, 2=2D, 3=3D, 4=Cube, 5=Buffer, 6=2DMS */
    uint32_t tex_array;     /* 1 if array texture */
    uint32_t type_size;     /* Element/struct byte size from AIR metadata */
    uint32_t buffer_size;   /* Known buffer byte size (0 if unbounded) */
    char     name[64];
} A830AirBinding;

typedef struct A830AirIoSlot {
    uint32_t location;           /* Metal attribute/varying/color index */
    uint32_t slot;               /* Mesa gl_vert_attrib / gl_varying_slot / gl_frag_result */
    uint32_t regid;              /* IR3 hardware register ID */
    uint32_t inloc;              /* IR3 VPC input location (FS) */
    uint32_t compmask;           /* Component bitmask (non-zero on all active inputs & outputs) */
    uint32_t half;               /* 1 if 16-bit half register */
    uint32_t sysval;             /* 1 if system value */
    uint32_t interp_mode;        /* 0=smooth, 1=flat, 2=noperspective */
    uint32_t bary;               /* FS input: 1 if fetched varying via bary.f */
    uint32_t flat;               /* FS input: 1 if flat varying */
    uint32_t aliased_components; /* FS output: aliased component mask */
    char     name[64];
} A830AirIoSlot;

typedef struct A830AirSamplerPrefetch {
    uint8_t  src;              /* VPC inloc for prefetch coordinates */
    uint8_t  bindless;         /* 1 if bindless descriptor indexing */
    uint8_t  samp_id;          /* Bindful sampler ID or bindless base */
    uint8_t  tex_id;           /* Bindful texture ID or bindless base */
    uint16_t samp_bindless_id; /* SP_PS_INITIAL_TEX_INDEX_CMD.SAMP_ID */
    uint16_t tex_bindless_id;  /* SP_PS_INITIAL_TEX_INDEX_CMD.TEX_ID */
    uint8_t  dst;              /* Destination hardware regid */
    uint8_t  wrmask;           /* Component write mask */
    uint8_t  half_precision;   /* 1 if half-precision destination */
    uint8_t  tex_opc;          /* 0 = TEX_PREFETCH_SAM (OPC_SAM) */
} A830AirSamplerPrefetch;

typedef struct A830AirInlineSamplerInfo {
    uint32_t desc_slot;           /* 176..191 in desc_set 0 */
    uint32_t desc_set;            /* 0 */
    uint32_t address_s;           /* 0=clamp_to_border/zero, 1=clamp_to_edge, 2=repeat, 3=mirrored_repeat */
    uint32_t address_t;
    uint32_t address_r;
    uint32_t mag_filter;          /* 0=nearest, 1=linear */
    uint32_t min_filter;          /* 0=nearest, 1=linear */
    uint32_t mip_filter;          /* 0=none, 1=nearest, 2=linear */
    uint32_t unnormalized_coords; /* 0=normalized, 1=pixel */
    uint32_t compare_func;        /* 8=none, 0=never, 1=less, 2=leq, 3=gt, 4=geq, 5=eq, 6=neq, 7=always */
    uint32_t max_anisotropy;      /* 1..16 */
    uint32_t border_color;        /* 0=transparent_black, 1=opaque_black, 2=opaque_white */
    float    lod_min;
    float    lod_max;
    uint64_t raw_state[2];        /* Raw Apple AIR [2 x i64] sampler_state words */
    char     global_name[64];
} A830AirInlineSamplerInfo;

typedef struct A830AirVsFsLinkage {
    uint32_t stride_in_vpc;      /* VPC_VS_CNTL / PC_VS_CNTL STRIDE_IN_VPC */
    uint32_t num_nonpos_var;     /* VPC_PS_CNTL.NUMNONPOSVAR */
    uint32_t pos_loc;            /* VPC_VS_CNTL.POSITIONLOC (0xFF if none) */
    uint32_t psize_loc;          /* VPC_VS_CNTL.PSIZELOC (0xFF if none) */
    uint32_t layer_loc;          /* VPC_VS_SIV_CNTL.LAYERLOC (0xFF if none) */
    uint32_t viewport_loc;       /* VPC_VS_SIV_CNTL.VIEWLOC (0xFF if none) */
    uint32_t primid_loc;         /* VPC_PS_CNTL.PRIMIDLOC (0xFF if none) */
    uint32_t viewid_loc;         /* VPC_PS_CNTL.VIEWIDLOC (0xFF if none) */
    uint32_t vs_out_count;       /* SP_VS_OUTPUT_CNTL.OUT (1..32) */
    uint32_t sp_out_reg_count;   /* Number of valid entries in vs_out_reg[] (ceil(vs_out_count/2)) */
    uint32_t sp_vpc_dst_count;   /* Number of valid entries in vs_vpc_dst[] (ceil(vs_out_count/4)) */
    uint32_t vs_out_reg[16];     /* Packed A6XX_SP_VS_OUTPUT_REG(0..15) dwords */
    uint32_t vs_vpc_dst[8];      /* Packed A6XX_SP_VS_VPC_DEST_REG(0..7) dwords */
    uint32_t vpc_interp_mode[8]; /* Packed VPC_VARYING_INTERP_MODE(0..7) dwords */
    uint32_t vpc_ps_repl_mode[8];/* Packed VPC_VARYING_PS_REPL_MODE(0..7) dwords */
    uint32_t varmask[4];         /* Active VPC component bitset (invert for LM_TRANSFER_CNTL_DISABLE) */
    uint32_t clip_mask;          /* VPC_VS_CLIP_CULL_CNTL.CLIP_MASK / PC_VS_CNTL.CLIP_MASK (bits 0..7) */
    uint32_t clip_dist_03_loc;   /* VPC_VS_CLIP_CULL_CNTL.CLIP_DIST_03_LOC (0xFF if unused) */
    uint32_t clip_dist_47_loc;   /* VPC_VS_CLIP_CULL_CNTL.CLIP_DIST_47_LOC (0xFF if unused) */
} A830AirVsFsLinkage;

typedef struct A830AirFuncConstInfo {
    uint32_t index;
    uint32_t type;          /* A830AirFuncConstType */
    uint32_t required;      /* 1 if required */
    uint32_t specialized;   /* 1 if value was supplied */
    char     name[64];
} A830AirFuncConstInfo;

typedef struct A830AirUboRange {
    uint32_t binding;
    uint32_t desc_set;
    uint32_t bindless;
    uint32_t start_bytes;
    uint32_t end_bytes;
    uint32_t dst_offset_bytes;
} A830AirUboRange;

typedef struct A830AirReflection {
    uint32_t chip_id;
    uint32_t stage;              /* A830AirShaderStage */
    uint32_t sizedwords;
    uint32_t binary_bytes;
    uint32_t constlen_vec4s;
    uint32_t instrlen_blocks;
    int32_t  max_full_reg;       /* Signed: -1 if no full regs */
    int32_t  max_half_reg;       /* Signed: -1 if mergedregs or no half regs */
    uint32_t full_reg_footprint; /* SP_*_CNTL_0.FULLREGFOOTPRINT = max_full_reg + 1 */
    uint32_t half_reg_footprint; /* SP_*_CNTL_0.HALFREGFOOTPRINT = max_half_reg + 1 */
    uint32_t branchstack;        /* ir3_shader_branchstack_hw(v): 2-aligned, clamped to max_branchstack */
    uint32_t shared_size_bytes;
    uint32_t pvtmem_size_bytes;
    uint32_t subgroup_size;
    uint32_t max_waves;          /* v->info.max_waves (per-SP concurrent wave limit, 0 if unknown) */
    uint32_t local_size[3];
    uint32_t flags;              /* A830AirReflectionFlags */
    uint8_t  binary_sha256[32];

    /* Hardware input/resource summary counts (matches ir3_shader_variant). */
    uint32_t total_in;           /* FS: scalar varying components (VPC_PS_CNTL.NUMNONPOSVAR) */
    uint32_t sysval_in;          /* Scalar sysval components */
    uint32_t varying_in;         /* FS: total varying inputs */
    uint32_t attr_in;            /* VS: generic attribute count (VFD_CNTL_0.FETCH_CNT/DECODE_CNT) */
    uint32_t num_uavs;           /* Total hardware UAVs (SSBOs + images) */
    uint32_t num_samp;           /* Bindful sampler count */
    uint32_t fb_fetch_mask;      /* Bitmask of [[color(0..7)]] framebuffer fetch inputs */

    /* Embedded constant-data UBO appended to IR3 binary (ST6_UBO[consts_ubo_idx]). */
    int32_t  consts_ubo_idx;     /* -1 if unused */
    uint32_t constant_data_offset; /* Byte offset from binary_iova (v->info.constant_data_offset) */
    uint32_t constant_data_size;   /* Byte size of appended constant data (v->constant_data_size) */

    /* Hardware CS system-value register / const offsets (0xFC = unused). */
    uint32_t cs_local_id_regid;        /* SP_CS_WIE_CNTL_0.LOCALIDREGID */
    uint32_t cs_wgid_constid;          /* SP_CS_WIE_CNTL_0.WGIDCONSTID (r48.x = 0xC0 on A740) */
    uint32_t cs_wgsize_constid;        /* Driver-param const offset or 0xFC */
    uint32_t cs_num_workgroups_constid;/* Driver-param const offset or 0xFC */

    /* Hardware VS system-value & fixed-function output regids (0xFC = unused). */
    uint32_t vs_vertex_id_regid;       /* VFD_CNTL_1.REGID4VTX */
    uint32_t vs_instance_id_regid;     /* VFD_CNTL_1.REGID4INST */
    uint32_t vs_pos_regid;             /* VARYING_SLOT_POS output regid */
    uint32_t vs_psize_regid;           /* VARYING_SLOT_PSIZ output regid */
    uint32_t vs_layer_regid;           /* VARYING_SLOT_LAYER output regid */
    uint32_t vs_viewport_regid;        /* VARYING_SLOT_VIEWPORT output regid */

    /* Hardware FS system-value, barycentric, VPC & MRT output regids (0xFC = unused). */
    uint32_t fs_sysval_regs_count;     /* SP_PS_CNTL_1.SYSVAL_REGS_COUNT */
    uint32_t fs_fragcoord_compmask;    /* GRAS_CL_INTERP_CNTL / RB_INTERP_CNTL COORD_MASK */
    uint32_t fs_face_regid;            /* SP_REG_PROG_ID_0.FACEREGID */
    uint32_t fs_sample_id_regid;       /* SP_REG_PROG_ID_0.SAMPLEID */
    uint32_t fs_sample_mask_in_regid;  /* SP_REG_PROG_ID_0.SAMPLEMASK */
    uint32_t fs_coord_xy_regid;        /* SP_REG_PROG_ID_2.XYCOORDREGID */
    uint32_t fs_coord_zw_regid;        /* SP_REG_PROG_ID_2.ZWCOORDREGID */
    uint32_t fs_ij_regid[7];           /* Indexed by ir3_bary: 0=persp_pix,1=persp_samp,2=persp_cent,3=center_rhw,4=lin_pix,5=lin_cent,6=lin_samp */
    uint32_t fs_depth_regid;           /* SP_PS_OUTPUT_CNTL.DEPTH_REGID */
    uint32_t fs_smask_out_regid;       /* SP_PS_OUTPUT_CNTL.SAMPMASK_REGID */
    uint32_t fs_stencilref_regid;      /* SP_PS_OUTPUT_CNTL.STENCILREF_REGID */
    uint32_t fs_mrt_regid[8];          /* SP_PS_OUTPUT_REG(0..7).REGID (0xFC if unwritten; bit 0x100 = HALF_REG_ID) */
    uint32_t fs_mrt_half_mask;         /* Bitmask of MRTs 0..7 using half precision */
    uint32_t fs_mrt_written_mask;      /* Bitmask of MRTs 0..7 written by shader */
    uint32_t fs_varmask[4];            /* Active VPC varying component bitset (invert for LM_TRANSFER_CNTL_DISABLE) */
    uint32_t fs_primid_loc;            /* VPC_PS_CNTL.PRIMIDLOC (0xFF if unused) */
    uint32_t fs_viewid_loc;            /* VPC_PS_CNTL.VIEWIDLOC (0xFF if unused) */

    /* FS initial texture prefetch state (SP_PS_INITIAL_TEX_LOAD_{CNTL,CMD} + INDEX_CMD). */
    uint32_t             num_sampler_prefetch;
    uint32_t             prefetch_bary_type;   /* enum ir3_bary */
    uint32_t             prefetch_end_of_quad; /* SP_PS_INITIAL_TEX_LOAD_CNTL.ENDOFQUAD */
    A830AirSamplerPrefetch sampler_prefetch[A830_AIR_MAX_SAMPLER_PREFETCH];

    /* Reflection tables (owned by A830AirCompiledShader, freed by a830_air_shader_free). */
    A830AirBinding           *bindings;
    uint32_t                binding_count;
    A830AirIoSlot            *inputs;
    uint32_t                input_count;
    A830AirIoSlot            *outputs;
    uint32_t                output_count;
    A830AirFuncConstInfo     *func_constants;
    uint32_t                func_constant_count;
    A830AirUboRange          *ubo_ranges;
    uint32_t                ubo_range_count;
    A830AirInlineSamplerInfo *inline_samplers;
    uint32_t                inline_sampler_count;

    /* Constant immediate words emitted by IR3 (uploaded via CP_LOAD_STATE6_* on A740 a7xx_gen2). */
    uint32_t           *imm_words;
    uint32_t            imm_word_count;
    uint32_t            imm_const_offset_vec4;

    /* Hardware VS driver-param constfile slot & clip-distance outputs (B2-P0.4 / P1). */
    uint32_t            vs_driver_param_offset_vec4; /* IR3_CONST_ALLOC_DRIVER_PARAMS offset in vec4s (0 if unused) */
    uint32_t            vs_driver_param_dwords;      /* cs->num_driver_params (0 if unused or unuploadable) */
    uint32_t            vs_clip_dist0_regid;         /* VARYING_SLOT_CLIP_DIST0 output regid (0xFC if unused) */
    uint32_t            vs_clip_dist1_regid;         /* VARYING_SLOT_CLIP_DIST1 output regid (0xFC if unused) */
    uint32_t            vs_clip_mask;                /* 8-bit clip distance write mask (bits 0..7) */

    /* Hardware Binning VS (bs) variant reflection (non-zero only for VS with Mesa v->binning).
     * bs_flags: bit 0 = early_preamble, bit 1 = merged_regs, bit 2 = pvtmem_per_wave,
     *           bit 4 = every non-sysval bs input matches a full VS input slot & half flag
     *                   (Group 1 SDS remaps VFD_DEST_CNTL_INSTR via bs_attr_regid/compmask). */
    uint32_t            bs_sizedwords;
    uint32_t            bs_binary_bytes;
    uint32_t            bs_instrlen_blocks;
    int32_t             bs_max_full_reg;
    int32_t             bs_max_half_reg;
    uint32_t            bs_full_reg_footprint;
    uint32_t            bs_half_reg_footprint;
    uint32_t            bs_branchstack;
    uint32_t            bs_constlen_vec4s;
    uint32_t            bs_flags;
    uint32_t            bs_pvtmem_size_bytes;
    uint32_t            bs_vtx_regid;
    uint32_t            bs_inst_regid;
    uint32_t            bs_pos_regid;
    uint32_t            bs_psize_regid;
    uint32_t            bs_clip_dist0_regid;
    uint32_t            bs_clip_dist1_regid;
    uint32_t            bs_clip_mask;
    uint32_t            bs_layer_regid;
    uint32_t            bs_viewport_regid;
    uint32_t            bs_vs_out_count;
    uint32_t            bs_sp_out_reg_count;
    uint32_t            bs_sp_vpc_dst_count;
    uint32_t            bs_vs_out_reg[4];
    uint32_t            bs_vs_vpc_dst[2];
    uint32_t            bs_vpc_stride;
    uint32_t            bs_pos_loc;
    uint32_t            bs_psize_loc;
    uint32_t            bs_clip_dist_03_loc;
    uint32_t            bs_clip_dist_47_loc;
    uint32_t            bs_layer_loc;
    uint32_t            bs_viewport_loc;
    uint8_t             bs_attr_regid[32];    /* 1:1 with inputs[0..input_count-1]; 0xFC if pruned/sysval */
    uint8_t             bs_attr_compmask[32]; /* 1:1 with inputs[0..input_count-1]; 0 if pruned/sysval */
} A830AirReflection;

typedef struct A830AirCompiledShader {
    uint8_t        *ir3_bytes;
    size_t          ir3_byte_count;
    uint8_t        *bs_binary;       /* Optional binning VS (bs) binary; NULL for FS/CS */
    size_t          bs_binary_bytes; /* 0 for FS/CS or when binning VS is unavailable */
    char           *disasm_utf8;
    size_t          disasm_bytes;
    char           *nir_utf8;
    size_t          nir_bytes;
    char           *error_detail_utf8; /* Populated with exact failing intrinsic/op on error */
    A830AirReflection reflection;
} A830AirCompiledShader;

typedef struct A830AirFunctionDesc {
    const char *name;       /* NUL-terminated UTF-8 name owned by the array (freed by a830_air_metallib_free_functions) */
    uint32_t stage;         /* A830AirShaderStage */
    uint32_t air_major;
    uint32_t air_minor;
    uint32_t lang_major;
    uint32_t lang_minor;
    uint64_t bitcode_size;
    uint8_t  sha256[32];
} A830AirFunctionDesc;

A830AirStatus a830_air_compiler_create(uint32_t chip_id, A830AirCompiler **out_compiler);
void        a830_air_compiler_destroy(A830AirCompiler *compiler);
int         a830_air_compiler_has_mesa_backend(const A830AirCompiler *compiler);
const char *a830_air_compiler_revision(void);

A830AirStatus a830_air_metallib_list_functions(const uint8_t *metallib_bytes,
                                           size_t metallib_size,
                                           int verify_sha256,
                                           A830AirFunctionDesc **out_funcs,
                                           uint32_t *out_count);
void        a830_air_metallib_free_functions(A830AirFunctionDesc *funcs);

/* Fast metadata-only query of a function's !air.function_constants (index, name, encoded scalar/vector
 * type via A830_AIR_FC_MAKE_TYPE, required). Accepts MTLB/FAT-MTLB or raw/wrapped AIR bitcode. */
A830AirStatus a830_air_metallib_list_function_constants(const uint8_t *metallib_bytes,
                                                    size_t metallib_size,
                                                    const char *function_name,
                                                    A830AirFuncConstInfo **out_fcs,
                                                    uint32_t *out_count);
void        a830_air_metallib_free_function_constants(A830AirFuncConstInfo *fcs);

/* On-demand metadata-only reflection inspection for MTLRenderPipelineReflection /
 * MTLComputePipelineReflection / MTLFunction reflection.
 * Sentinel for absent type/member/argument indices: 0xFFFFFFFFu (UINT32_MAX).
 * All enum fields use Apple Metal's exact numeric values:
 *   MTLArgumentType/MTLBindingType: Buffer=0, ThreadgroupMemory=1, Texture=2, Sampler=3, VisibleFunctionTable=24
 *   MTLBindingAccess: ReadOnly=0, ReadWrite=1, WriteOnly=2
 *   MTLTextureType: 1D=0, 1DArray=1, 2D=2, 2DArray=3, 2DMultisample=4, Cube=5, CubeArray=6, 3D=7,
 *                   2DMultisampleArray=8, TextureBuffer=9
 *   MTLDataType: None=0, Struct=1, Array=2, Float=3..Float4x4=15, Half=16..Half4x4=28,
 *                Int=29..UInt4=36, Short=37..UShort4=44, Char=45..UChar4=52, Bool=53..Bool4=56,
 *                Texture=58, Sampler=59, Pointer=60, Long=103..ULong4=110, VisibleFunctionTable=115 */
typedef struct A830AirReflTypeNode {
    uint32_t data_type;          /* MTLDataType */
    uint32_t element_type_idx;   /* Pointer/Array element node index in types[] (UINT32_MAX if none) */
    uint32_t member_start;       /* Struct: first index in members[] */
    uint32_t member_count;       /* Struct: number of members in members[] */
    uint32_t array_length;       /* Array: element count */
    uint32_t array_stride;       /* Array: byte stride */
    uint32_t arg_index_stride;   /* Array of argument-buffer resources: index stride */
    uint32_t alignment;          /* Pointer: element alignment in bytes */
    uint32_t data_size;          /* Pointer/Struct: byte size */
    uint32_t access;             /* Pointer/Texture: MTLBindingAccess (0=RO, 1=RW, 2=WO) */
    uint32_t is_argument_buffer; /* Pointer: 1 if argument buffer */
    uint32_t texture_type;       /* Texture: MTLTextureType */
    uint32_t texture_data_type;  /* Texture: MTLDataType (Float=3, Half=16, Int=29, UInt=33) */
    uint32_t is_depth_texture;   /* Texture: 1 if depth */
} A830AirReflTypeNode;

typedef struct A830AirReflStructMember {
    char     name[128];
    uint32_t offset;             /* Byte offset within enclosing struct */
    uint32_t data_type;          /* MTLDataType */
    uint32_t type_idx;           /* Node index in types[] for Struct/Array/Pointer/Texture (UINT32_MAX if none) */
    uint32_t argument_index;     /* [[id(N)]] index (UINT32_MAX if none) */
} A830AirReflStructMember;

typedef struct A830AirReflArgument {
    char     name[128];
    uint32_t type;               /* MTLArgumentType / MTLBindingType */
    uint32_t access;             /* MTLBindingAccess (0=RO, 1=RW, 2=WO) */
    uint32_t index;              /* [[buffer(N)]] / [[texture(N)]] / [[sampler(N)]] / [[threadgroup(N)]] */
    uint32_t active;             /* 1 if active (not air.arg_unused & FC pred != false), 0 if inactive */
    uint32_t array_length;       /* Resource array length (0 if non-array) */
    uint32_t buffer_alignment;
    uint32_t buffer_data_size;
    uint32_t buffer_data_type;   /* Pointee MTLDataType */
    uint32_t buffer_type_idx;    /* Pointee node in types[] (Struct/Array/etc., UINT32_MAX if none) */
    uint32_t pointer_type_idx;   /* MTLPointerType node in types[] (UINT32_MAX if none) */
    uint32_t threadgroup_alignment;
    uint32_t threadgroup_data_size;
    uint32_t texture_type;       /* MTLTextureType */
    uint32_t texture_data_type;  /* MTLDataType */
    uint32_t is_depth_texture;
    uint32_t is_multisampled;
} A830AirReflArgument;

typedef struct A830AirInspectedReflection {
    uint32_t                stage;        /* A830AirShaderStage */
    A830AirReflArgument      *arguments;
    uint32_t                argument_count;
    A830AirReflTypeNode      *types;
    uint32_t                type_count;
    A830AirReflStructMember  *members;
    uint32_t                member_count;
} A830AirInspectedReflection;

A830AirStatus a830_air_metallib_inspect_reflection(const uint8_t *metallib_bytes,
                                               size_t metallib_size,
                                               const char *function_name,
                                               const A830AirFuncConstValue *func_constants,
                                               uint32_t func_constant_count,
                                               A830AirInspectedReflection *out_refl);
void        a830_air_free_inspected_reflection(A830AirInspectedReflection *refl);

/* On-demand metadata-only argument-buffer layout inspection for
 * -[MTLFunction newArgumentEncoderWithBufferIndex:] and
 * -[MTLArgumentEncoder newArgumentEncoderForBufferAtIndex:]. */
typedef enum A830AirArgBufFieldKind {
    A830_AIR_ARGBUF_CONSTANT = 0,
    A830_AIR_ARGBUF_BUFFER   = 1,
    A830_AIR_ARGBUF_TEXTURE  = 2,
    A830_AIR_ARGBUF_SAMPLER  = 3,
    A830_AIR_ARGBUF_VFT      = 4,
} A830AirArgBufFieldKind;

typedef struct A830AirArgBufSlot {
    uint32_t argument_index;  /* Flattened Metal [[id(N)]] index */
    uint32_t kind;            /* A830AirArgBufFieldKind */
    uint32_t byte_offset;     /* Byte offset from start of this argument buffer */
    uint32_t byte_size;       /* Byte size (8 for resource handles; exact size for constants) */
    uint32_t nested_layout;   /* Index into layouts[] for nested air.indirect_buffer, or UINT32_MAX */
} A830AirArgBufSlot;

typedef struct A830AirArgBufLayout {
    uint32_t encoded_length;
    uint32_t alignment;
    uint32_t slot_start;
    uint32_t slot_count;
} A830AirArgBufLayout;

typedef struct A830AirInspectedArgBuf {
    A830AirArgBufLayout *layouts; /* layouts[0] is the root argument buffer */
    uint32_t           layout_count;
    A830AirArgBufSlot   *slots;
    uint32_t           slot_count;
} A830AirInspectedArgBuf;

A830AirStatus a830_air_metallib_inspect_argument_buffer(const uint8_t *metallib_bytes,
                                                    size_t metallib_size,
                                                    const char *function_name,
                                                    uint32_t buffer_index,
                                                    const A830AirFuncConstValue *func_constants,
                                                    uint32_t func_constant_count,
                                                    A830AirInspectedArgBuf *out_argbuf);
void        a830_air_free_inspected_argument_buffer(A830AirInspectedArgBuf *argbuf);

A830AirStatus a830_air_compile(A830AirCompiler *compiler,
                           const A830AirCompileRequest *req,
                           A830AirCompiledShader *out_shader);

/* Bounded multi-slot AIR -> NIR -> IR3 compiler pool with 16 MiB stack persistent worker threads
 * and deadlock-free VS || FS dual-stage parallel compilation.
 * Runtime rollback switch: NM_V2_COMPILER_POOL=0 forces 1-slot inline serial execution on the caller thread;
 * NATIVE_METAL_AIR_COMPILER_WORKERS=1..8 configures slot count (default 4 when max_workers == 0). */
A830AirStatus a830_air_compiler_pool_create(uint32_t chip_id,
                                        uint32_t max_workers,
                                        A830AirCompilerPool **out_pool);
void        a830_air_compiler_pool_destroy(A830AirCompilerPool *pool);
uint32_t    a830_air_compiler_pool_worker_limit(const A830AirCompilerPool *pool);
uint32_t    a830_air_compiler_pool_live_count(A830AirCompilerPool *pool);
A830AirStatus a830_air_compiler_pool_touch(A830AirCompilerPool *pool, uint64_t now_ns);
uint32_t    a830_air_compiler_pool_trim_idle(A830AirCompilerPool *pool,
                                           uint64_t now_ns,
                                           uint64_t idle_timeout_ns,
                                           uint64_t *out_next_delay_ns);
A830AirStatus a830_air_compiler_pool_compile(A830AirCompilerPool *pool,
                                         uint64_t now_ns,
                                         const A830AirCompileRequest *req,
                                         A830AirCompiledShader *out_shader);
void        a830_air_compiler_pool_compile_pair(A830AirCompilerPool *pool,
                                              uint64_t now_ns,
                                              const A830AirCompileRequest *req_a,
                                              A830AirCompiledShader *out_a,
                                              A830AirStatus *out_status_a,
                                              const A830AirCompileRequest *req_b,
                                              A830AirCompiledShader *out_b,
                                              A830AirStatus *out_status_b);

void        a830_air_shader_free(A830AirCompiledShader *shader);

/* Pure-C A740 VS -> VPC -> FS linkage helper matching Mesa ir3_link_shaders + tu_pipeline.cc. */
A830AirStatus a830_air_link_vs_fs(const A830AirReflection *vs,
                              const A830AirReflection *fs,
                              A830AirVsFsLinkage *out_link);

#ifdef __cplusplus
}
#endif

#endif /* A830_AIR_TO_NIR_CABI_H */
