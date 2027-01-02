/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 830 (0x44050001) 64-byte Bindless Descriptor Packer (C11/C++20/ObjC++ ABI).
 * Uses Mesa 85fda3b36405 A8XX_TEX_MEMOBJ / A8XX_TEX_SAMP / A6XX_UBO bitfields cleanly
 * without any a6xx/a7xx register headers.
 */
#ifndef A830_PM4_DESCRIPTORS_A830_H
#define A830_PM4_DESCRIPTORS_A830_H

#include <stdint.h>

#include "a830_pm4/command_batch.h"
#include "a830_pm4/resource_contract.h"

#ifdef __cplusplus
extern "C" {
#endif

#define A830_BINDLESS_DESC_DWORDS         UINT32_C(16)
#define A830_BINDLESS_DESC_BYTES          UINT32_C(64)
#define A830_BINDLESS_SLOT_COUNT          UINT32_C(200)
#define A830_BINDLESS_TABLE_BYTES         UINT32_C(16384)
#define A830_SLOT_ARGBUF_BASE             UINT32_C(256)
#define A830_SLOT_ARGBUF_STRIDE           UINT32_C(32)
#define A830_BINDLESS_ARGBUF_SLOT_COUNT   UINT32_C(1280)
#define A830_BINDLESS_ARGBUF_TABLE_BYTES  UINT32_C(81920)

#define A830_SLOT_BUFFER_BASE             UINT32_C(0)
#define A830_SLOT_BUFFER_MAX              UINT32_C(31)
#define A830_SLOT_BUF_VA_TABLE            UINT32_C(31)
#define A830_SLOT_TEXTURE_BASE            UINT32_C(32)
#define A830_SLOT_TEXTURE_MAX             UINT32_C(128)
#define A830_SLOT_SAMPLER_BASE            UINT32_C(160)
#define A830_SLOT_SAMPLER_MAX             UINT32_C(16)
#define A830_SLOT_INLINE_SAMP_BASE        UINT32_C(176)
#define A830_SLOT_INLINE_SAMP_MAX         UINT32_C(16)
#define A830_SLOT_FB_FETCH_BASE           UINT32_C(192)
#define A830_SLOT_FB_FETCH_MAX            UINT32_C(8)

enum A830TexType {
    A830_DESC_TEX_1D       = 0,
    A830_DESC_TEX_2D       = 1,
    A830_DESC_TEX_CUBE     = 2,
    A830_DESC_TEX_3D       = 3,
    A830_DESC_TEX_BUFFER   = 4,
    A830_DESC_TEX_2D_ARRAY = 5,
    A830_DESC_TEX_2D_MS    = 6,
};

enum A830TexFilter {
    A830_DESC_FILTER_NEAREST = 0,
    A830_DESC_FILTER_LINEAR  = 1,
    A830_DESC_FILTER_CUBIC   = 2,
};

enum A830MipFilter {
    A830_MIP_NONE    = 0,
    A830_MIP_NEAREST = 1,
    A830_MIP_LINEAR  = 2,
};

enum A830AddressMode {
    A830_DESC_ADDR_CLAMP_TO_EDGE   = 0,
    A830_DESC_ADDR_REPEAT          = 1,
    A830_DESC_ADDR_MIRROR_REPEAT   = 2,
    A830_DESC_ADDR_CLAMP_TO_BORDER = 3,
    A830_DESC_ADDR_MIRROR_CLAMP    = 4,
};

enum A830BorderColor {
    A830_BORDER_TRANSPARENT_BLACK = 0,
    A830_BORDER_OPAQUE_BLACK      = 1,
    A830_BORDER_OPAQUE_WHITE      = 2,
};

enum A830TexSwizzle {
    A830_SWIZ_DEFAULT = 0,
    A830_SWIZ_ZERO    = 1,
    A830_SWIZ_ONE     = 2,
    A830_SWIZ_RED     = 3,
    A830_SWIZ_GREEN   = 4,
    A830_SWIZ_BLUE    = 5,
    A830_SWIZ_ALPHA   = 6,
};

#define A830_MAX_MIP_LEVELS UINT32_C(15)

typedef struct A830LinearMipLayout {
    uint32_t width0;
    uint32_t height0;
    uint32_t mip_levels;
    uint32_t array_layers;
    uint32_t cpp;
    uint32_t pitchalign_shift;
    uint32_t level_offset[A830_MAX_MIP_LEVELS];
    uint32_t level_pitch[A830_MAX_MIP_LEVELS];
    uint32_t level_size[A830_MAX_MIP_LEVELS];
    uint32_t layer_size_bytes;
    uint64_t total_bo_bytes;
} A830LinearMipLayout;

typedef struct A830TextureDescParams {
    uint64_t gpu_va;
    uint64_t plane1_gpu_va;
    uint32_t width;
    uint32_t height;
    uint32_t depth_or_layers;
    uint32_t stride_bytes;
    uint32_t plane1_stride_bytes;
    uint32_t array_pitch_bytes;
    uint32_t mip_levels;
    uint32_t sample_count;
    uint16_t pixel_format;
    uint16_t layout;
    uint32_t tex_type;
    uint32_t chroma_midpoint_x;
    uint32_t chroma_midpoint_y;
} A830TextureDescParams;

typedef struct A830SamplerDescParams {
    uint32_t min_filter;
    uint32_t mag_filter;
    uint32_t mip_filter;
    uint32_t max_anisotropy;
    uint32_t addr_s;
    uint32_t addr_t;
    uint32_t addr_r;
    uint32_t compare_enable;
    uint32_t compare_func;
    uint32_t unnormalized_coords;
    uint32_t border_color;
    uint32_t chroma_linear;
    float    lod_min_clamp;
    float    lod_max_clamp;
    float    lod_bias;
} A830SamplerDescParams;

/* Native Gen8 (A830) descriptor packers */
A830EmitStatus a830_pack_buffer_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                            uint32_t out_dwords[16]);
A830EmitStatus a830_pack_ubo_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                         uint32_t out_dwords[16]);
A830EmitStatus a830_compute_linear_mip_layout(uint32_t width0, uint32_t height0,
                                               uint16_t pixel_format, uint32_t mip_levels,
                                               uint32_t array_layers,
                                               A830LinearMipLayout *out_layout);
A830EmitStatus a830_compute_linear_mip_layout_ex(uint32_t width0, uint32_t height0,
                                                  uint16_t pixel_format, uint32_t mip_levels,
                                                  uint32_t array_layers, uint32_t pitch0_override,
                                                  A830LinearMipLayout *out_layout);
A830EmitStatus a830_pack_texture_descriptor(const A830TextureDescParams *params,
                                             uint32_t out_dwords[16]);
A830EmitStatus a830_pack_texture_descriptor_ex(const A830TextureDescParams *params,
                                                const uint8_t swizzle_rgba[4],
                                                float min_lod_clamp,
                                                uint32_t out_dwords[16]);
A830EmitStatus a830_pack_null_texture_descriptor(uint32_t out_dwords[16]);

A830EmitStatus a830_pack_sampler_descriptor(const A830SamplerDescParams *params,
                                             uint32_t out_dwords[16]);

#ifdef __cplusplus
}
#endif

#endif /* A830_PM4_DESCRIPTORS_A830_H */
