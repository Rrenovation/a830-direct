/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Generated/frozen from schema/resource_contract.schema (ABI v1.0). */
#ifndef A830_PM4_RESOURCE_CONTRACT_H
#define A830_PM4_RESOURCE_CONTRACT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Locked Adreno 740 / 750 hardware constants */
#define A830_ADRENO740_CHIP_ID              UINT32_C(0x43050a01)
#define A830_ADRENO750_CHIP_ID              UINT32_C(0x43051401)
#define A830_ADRENO830_CHIP_ID              UINT32_C(0x44050001)
#define A830_ADRENO740_GMEM_BASE            UINT64_C(0x0000000001000000)
#define A830_ADRENO740_GMEM_BYTES           UINT32_C(3145728)
#define A830_ADRENO830_GMEM_BYTES           UINT32_C(12582912) /* 12 MiB */
#define A830_ADRENO830_GMEM_USABLE_BYTES    UINT32_C(0x009CC000)
#define A830_ADRENO740_VA_START             UINT64_C(0x0000000100000000)
#define A830_ADRENO740_VA_SIZE              UINT64_C(0x0000ffff00000000)
#define A830_ADRENO740_VA_INPUT_BITS        UINT32_C(48)
#define A830_ADRENO740_PA_OUTPUT_BITS       UINT32_C(40)
#define A830_ADRENO740_UCHE_TRAP_BASE       UINT64_C(0x0001fffffffff000)
#define A830_ADRENO740_UBWC_VERSION         UINT32_C(4)
#define A830_ADRENO740_HIGHEST_BANK_BIT     UINT32_C(16)
#define A830_ADRENO740_UBWC_SWIZZLE         UINT32_C(6)
#define A830_ADRENO740_MACROTILE_MODE       UINT32_C(1)
#define A830_ADRENO740_LINEAR_ALIGN_BGRA8   UINT32_C(256)
#define A830_ADRENO740_LINEAR_ALIGN_RGBA16F UINT32_C(512)
#define A830_ADRENO740_PAGE_BYTES           UINT32_C(4096)

#define A830_GOP_SCANOUT_WIDTH              UINT32_C(3048)
#define A830_GOP_SCANOUT_HEIGHT             UINT32_C(2032)
#define A830_GOP_SCANOUT_REFRESH_HZ         UINT32_C(120)
#define A830_GOP_SCANOUT_STRIDE_BYTES       UINT32_C(12192)
#define A830_GOP_SCANOUT_TOTAL_BYTES        UINT32_C(24774144)

enum A830BackendKind {
    A830_BACKEND_INVALID    = 0,
    A830_BACKEND_LINUX_MSM  = 1,
    A830_BACKEND_XNU_ADRENO = 2,
};

enum A830ResourceKind {
    A830_RES_INVALID            = 0,
    A830_RES_BUFFER             = 1,
    A830_RES_TEXTURE_2D         = 2,
    A830_RES_TEXTURE_VIEW       = 3,
    A830_RES_HEAP               = 4,
    A830_RES_EXTERNAL_IOSURFACE = 5,
    A830_RES_EXTERNAL_DMABUF    = 6,
    A830_RES_DESCRIPTOR_POOL    = 7,
    A830_RES_COMMAND_BUFFER_IB  = 8,
    A830_RES_SHADER_BINARY      = 9,
};

enum A830ImageLayout {
    A830_LAYOUT_LINEAR         = 0,
    A830_LAYOUT_UBWC_4         = 1,
    A830_LAYOUT_GMEM           = 2,
    A830_LAYOUT_TILED_6_3      = 3,
    A830_LAYOUT_SCANOUT_LINEAR = 4,
};

enum A830CoherencyMode {
    A830_COHERENCY_INVALID                  = 0,
    A830_COHERENCY_NON_COHERENT             = 1,
    A830_COHERENCY_OWNED_COHERENT           = 2,
    A830_COHERENCY_HOST_IMPORT_EXPLICIT_MAINT = 3,
};

enum A830VisibilityFlags {
    A830_VIS_REQUIRES_CPU_CLEAN_BEFORE_GPU      = 1u << 0,
    A830_VIS_REQUIRES_CPU_INVALIDATE_AFTER_GPU  = 1u << 1,
    A830_VIS_GMEM_APPROVED_BY_BACKEND           = 1u << 2,
    A830_VIS_UBWC_APPROVED_BY_BACKEND           = 1u << 3,
    A830_VIS_SCANOUT_COMPATIBLE                 = 1u << 4,
    A830_VIS_EXTERNAL_SHARED                    = 1u << 5,
    A830_VIS_ALIASED_IN_HEAP                    = 1u << 6,
};

enum A830PixelFormat {
    A830_CB_FMT_NONE                   = 0,
    A830_CB_FMT_A8_UNORM               = 1,
    A830_CB_FMT_R8_UNORM               = 10,
    A830_CB_FMT_R8_UNORM_SRGB          = 11,
    A830_CB_FMT_R8_SNORM               = 12,
    A830_CB_FMT_R8_UINT                = 13,
    A830_CB_FMT_R8_SINT                = 14,
    A830_CB_FMT_R16_UNORM              = 20,
    A830_CB_FMT_R16_SNORM              = 22,
    A830_CB_FMT_R16_UINT               = 23,
    A830_CB_FMT_R16_SINT               = 24,
    A830_CB_FMT_R16_FLOAT              = 25,
    A830_CB_FMT_RG8_UNORM              = 30,
    A830_CB_FMT_RG8_UNORM_SRGB         = 31,
    A830_CB_FMT_RG8_SNORM              = 32,
    A830_CB_FMT_RG8_UINT               = 33,
    A830_CB_FMT_RG8_SINT               = 34,
    A830_CB_FMT_B5G6R5_UNORM           = 40,
    A830_CB_FMT_A1BGR5_UNORM           = 41,
    A830_CB_FMT_ABGR4_UNORM            = 42,
    A830_CB_FMT_BGR5A1_UNORM           = 43,
    A830_CB_FMT_R32_UINT               = 53,
    A830_CB_FMT_R32_SINT               = 54,
    A830_CB_FMT_R32_FLOAT              = 55,
    A830_CB_FMT_RG16_UNORM             = 60,
    A830_CB_FMT_RG16_SNORM             = 62,
    A830_CB_FMT_RG16_UINT              = 63,
    A830_CB_FMT_RG16_SINT              = 64,
    A830_CB_FMT_RG16_FLOAT             = 65,
    A830_CB_FMT_RGBA8_UNORM            = 70,
    A830_CB_FMT_RGBA8_UNORM_SRGB       = 71,
    A830_CB_FMT_RGBA8_SNORM            = 72,
    A830_CB_FMT_RGBA8_UINT             = 73,
    A830_CB_FMT_RGBA8_SINT             = 74,
    A830_CB_FMT_BGRA8_UNORM            = 80,
    A830_CB_FMT_BGRA8_UNORM_SRGB       = 81,
    A830_CB_FMT_RGB10A2_UNORM          = 90,
    A830_CB_FMT_RGB10A2_UINT           = 91,
    A830_CB_FMT_RG11B10_FLOAT          = 92,
    A830_CB_FMT_RGB9E5_FLOAT           = 93,
    A830_CB_FMT_BGR10A2_UNORM          = 94,
    A830_CB_FMT_RG32_UINT              = 103,
    A830_CB_FMT_RG32_SINT              = 104,
    A830_CB_FMT_RG32_FLOAT             = 105,
    A830_CB_FMT_RGBA16_UNORM           = 110,
    A830_CB_FMT_RGBA16_SNORM           = 112,
    A830_CB_FMT_RGBA16_UINT            = 113,
    A830_CB_FMT_RGBA16_SINT            = 114,
    A830_CB_FMT_RGBA16_FLOAT           = 115,
    A830_CB_FMT_RGBA32_UINT            = 123,
    A830_CB_FMT_RGBA32_SINT            = 124,
    A830_CB_FMT_RGBA32_FLOAT           = 125,
    A830_CB_FMT_BC1_RGBA               = 130,
    A830_CB_FMT_BC1_RGBA_SRGB          = 131,
    A830_CB_FMT_BC2_RGBA               = 132,
    A830_CB_FMT_BC2_RGBA_SRGB          = 133,
    A830_CB_FMT_BC3_RGBA               = 134,
    A830_CB_FMT_BC3_RGBA_SRGB          = 135,
    A830_CB_FMT_BC4_R_UNORM            = 140,
    A830_CB_FMT_BC4_R_SNORM            = 141,
    A830_CB_FMT_BC5_RG_UNORM           = 142,
    A830_CB_FMT_BC5_RG_SNORM           = 143,
    A830_CB_FMT_BC6H_RGB_FLOAT         = 150,
    A830_CB_FMT_BC6H_RGB_UFLOAT        = 151,
    A830_CB_FMT_BC7_RGBA_UNORM         = 152,
    A830_CB_FMT_BC7_RGBA_UNORM_SRGB    = 153,
    A830_CB_FMT_EAC_R11_UNORM          = 170,
    A830_CB_FMT_EAC_R11_SNORM          = 172,
    A830_CB_FMT_EAC_RG11_UNORM         = 174,
    A830_CB_FMT_EAC_RG11_SNORM         = 176,
    A830_CB_FMT_EAC_RGBA8              = 178,
    A830_CB_FMT_EAC_RGBA8_SRGB         = 179,
    A830_CB_FMT_ETC2_RGB8              = 180,
    A830_CB_FMT_ETC2_RGB8_SRGB         = 181,
    A830_CB_FMT_ETC2_RGB8A1            = 182,
    A830_CB_FMT_ETC2_RGB8A1_SRGB       = 183,
    A830_CB_FMT_ASTC_4X4_SRGB          = 186,
    A830_CB_FMT_ASTC_5X4_SRGB          = 187,
    A830_CB_FMT_ASTC_5X5_SRGB          = 188,
    A830_CB_FMT_ASTC_6X5_SRGB          = 189,
    A830_CB_FMT_ASTC_6X6_SRGB          = 190,
    A830_CB_FMT_ASTC_8X5_SRGB          = 192,
    A830_CB_FMT_ASTC_8X6_SRGB          = 193,
    A830_CB_FMT_ASTC_8X8_SRGB          = 194,
    A830_CB_FMT_ASTC_10X5_SRGB         = 195,
    A830_CB_FMT_ASTC_10X6_SRGB         = 196,
    A830_CB_FMT_ASTC_10X8_SRGB         = 197,
    A830_CB_FMT_ASTC_10X10_SRGB        = 198,
    A830_CB_FMT_ASTC_12X10_SRGB        = 199,
    A830_CB_FMT_ASTC_12X12_SRGB        = 200,
    A830_CB_FMT_ASTC_4X4_LDR           = 204,
    A830_CB_FMT_ASTC_5X4_LDR           = 205,
    A830_CB_FMT_ASTC_5X5_LDR           = 206,
    A830_CB_FMT_ASTC_6X5_LDR           = 207,
    A830_CB_FMT_ASTC_6X6_LDR           = 208,
    A830_CB_FMT_ASTC_8X5_LDR           = 210,
    A830_CB_FMT_ASTC_8X6_LDR           = 211,
    A830_CB_FMT_ASTC_8X8_LDR           = 212,
    A830_CB_FMT_ASTC_10X5_LDR          = 213,
    A830_CB_FMT_ASTC_10X6_LDR          = 214,
    A830_CB_FMT_ASTC_10X8_LDR          = 215,
    A830_CB_FMT_ASTC_10X10_LDR         = 216,
    A830_CB_FMT_ASTC_12X10_LDR         = 217,
    A830_CB_FMT_ASTC_12X12_LDR         = 218,
    A830_CB_FMT_ASTC_4X4_HDR           = 222,
    A830_CB_FMT_ASTC_5X4_HDR           = 223,
    A830_CB_FMT_ASTC_5X5_HDR           = 224,
    A830_CB_FMT_ASTC_6X5_HDR           = 225,
    A830_CB_FMT_ASTC_6X6_HDR           = 226,
    A830_CB_FMT_ASTC_8X5_HDR           = 228,
    A830_CB_FMT_ASTC_8X6_HDR           = 229,
    A830_CB_FMT_ASTC_8X8_HDR           = 230,
    A830_CB_FMT_ASTC_10X5_HDR          = 231,
    A830_CB_FMT_ASTC_10X6_HDR          = 232,
    A830_CB_FMT_ASTC_10X8_HDR          = 233,
    A830_CB_FMT_ASTC_10X10_HDR         = 234,
    A830_CB_FMT_ASTC_12X10_HDR         = 235,
    A830_CB_FMT_ASTC_12X12_HDR         = 236,
    A830_CB_FMT_GBGR422                = 240,
    A830_CB_FMT_BGRG422                = 241,
    A830_CB_FMT_DEPTH16_UNORM          = 250,
    A830_CB_FMT_DEPTH32_FLOAT          = 252,
    A830_CB_FMT_STENCIL8               = 253,
    A830_CB_FMT_DEPTH32_FLOAT_STENCIL8 = 260,
    A830_CB_FMT_YCBCR_420V             = 500,
    A830_CB_FMT_YCBCR_420F             = 501,
    A830_CB_FMT_YCBCR_P010             = 502,
};

typedef struct A830ResourceToken {
    uint64_t id;
    uint32_t generation;
    uint16_t kind;
    uint16_t flags;
} A830ResourceToken;

typedef struct A830GpuAddress {
    uint64_t va;
    uint64_t address_space_generation;
    uint64_t size_bytes;
    uint32_t align_bytes;
    uint32_t flags;
} A830GpuAddress;

typedef struct A830VisibilityContract {
    uint32_t coherency_mode;
    uint32_t cpu_access_mask;
    uint32_t gpu_access_mask;
    uint32_t capability_flags;
} A830VisibilityContract;

typedef struct A830ResourceDescriptor {
    A830ResourceToken token;
    A830GpuAddress gpu_addr;
    A830VisibilityContract visibility;
    uint16_t layout;
    uint16_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
} A830ResourceDescriptor;

#if defined(__cplusplus)
#define A830_CB_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define A830_CB_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
#define A830_CB_STATIC_ASSERT(cond, msg)
#endif

A830_CB_STATIC_ASSERT(sizeof(A830ResourceToken) == 16, "NmResourceToken must be 16 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830ResourceToken, id) == 0, "NmResourceToken.id offset");
A830_CB_STATIC_ASSERT(offsetof(A830ResourceToken, generation) == 8, "NmResourceToken.generation offset");
A830_CB_STATIC_ASSERT(offsetof(A830ResourceToken, kind) == 12, "NmResourceToken.kind offset");
A830_CB_STATIC_ASSERT(offsetof(A830ResourceToken, flags) == 14, "NmResourceToken.flags offset");

A830_CB_STATIC_ASSERT(sizeof(A830GpuAddress) == 32, "NmGpuAddress must be 32 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830GpuAddress, va) == 0, "NmGpuAddress.va offset");
A830_CB_STATIC_ASSERT(offsetof(A830GpuAddress, address_space_generation) == 8, "NmGpuAddress.as_gen offset");
A830_CB_STATIC_ASSERT(offsetof(A830GpuAddress, size_bytes) == 16, "NmGpuAddress.size_bytes offset");
A830_CB_STATIC_ASSERT(offsetof(A830GpuAddress, align_bytes) == 24, "NmGpuAddress.align_bytes offset");
A830_CB_STATIC_ASSERT(offsetof(A830GpuAddress, flags) == 28, "NmGpuAddress.flags offset");

A830_CB_STATIC_ASSERT(sizeof(A830VisibilityContract) == 16, "NmVisibilityContract must be 16 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830VisibilityContract, coherency_mode) == 0, "NmVisibilityContract.coherency_mode");
A830_CB_STATIC_ASSERT(offsetof(A830VisibilityContract, cpu_access_mask) == 4, "NmVisibilityContract.cpu_access_mask");
A830_CB_STATIC_ASSERT(offsetof(A830VisibilityContract, gpu_access_mask) == 8, "NmVisibilityContract.gpu_access_mask");
A830_CB_STATIC_ASSERT(offsetof(A830VisibilityContract, capability_flags) == 12, "NmVisibilityContract.capability_flags");

A830_CB_STATIC_ASSERT(sizeof(A830ResourceDescriptor) == 80, "NmResourceDescriptor must be 80 bytes");
A830_CB_STATIC_ASSERT(offsetof(A830ResourceDescriptor, token) == 0, "NmResourceDescriptor.token");
A830_CB_STATIC_ASSERT(offsetof(A830ResourceDescriptor, gpu_addr) == 16, "NmResourceDescriptor.gpu_addr");
A830_CB_STATIC_ASSERT(offsetof(A830ResourceDescriptor, visibility) == 48, "NmResourceDescriptor.visibility");
A830_CB_STATIC_ASSERT(offsetof(A830ResourceDescriptor, layout) == 64, "NmResourceDescriptor.layout");
A830_CB_STATIC_ASSERT(offsetof(A830ResourceDescriptor, pixel_format) == 66, "NmResourceDescriptor.pixel_format");
A830_CB_STATIC_ASSERT(offsetof(A830ResourceDescriptor, width) == 68, "NmResourceDescriptor.width");
A830_CB_STATIC_ASSERT(offsetof(A830ResourceDescriptor, height) == 72, "NmResourceDescriptor.height");
A830_CB_STATIC_ASSERT(offsetof(A830ResourceDescriptor, stride_bytes) == 76, "NmResourceDescriptor.stride_bytes");

#ifdef __cplusplus
}
#endif

#endif /* A830_PM4_RESOURCE_CONTRACT_H */
