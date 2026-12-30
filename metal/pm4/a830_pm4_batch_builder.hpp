// SPDX-License-Identifier: MIT
//
// a830_pm4_batch_builder.hpp -- Pure C++20 Zero-Rust CommandBatch Builder &
// AIR-to-PM4 Pipeline Bridge for Adreno 830v2 (0x44050001 / Gen8).
//
// Replaces the external Rust `metal-plan` / `native-metal-v2-ffi` layer with
// direct, zero-copy C++20 POD encoding into `nm_pm4_a830_emit_batch_inprocess_borrowed()`
// and straight into `A830DirectService`'s 0-syscall SPSC ring!
#pragma once

#include "native_metal/command_batch.h"
#include "native_metal/resource_contract.h"
#include "pm4_a830/descriptors_a830.h"
#include "pm4_a830/gmem_a830.h"
#include "pm4_a830/pm4_a830_cabi.h"
#include "air_to_nir/air_to_nir_cabi.h"

#include <cstdint>
#include <cstring>
#include <vector>

namespace a830::pm4 {

// Map Apple Metal MTLPixelFormat (numeric values from Metal/MTLPixelFormat.h)
// to NmPixelFormat (incl. BGRA8, RGBA8, RGBA16F, Depth, and YCbCr 500..502).
inline uint16_t mtlPixelFormatToNm(uint32_t mtlFmt) {
    switch (mtlFmt) {
    case 0:   return NM_FMT_NONE;
    case 1:   return NM_FMT_A8_UNORM;
    case 10:  return NM_FMT_R8_UNORM;
    case 11:  return NM_FMT_R8_UNORM_SRGB;
    case 12:  return NM_FMT_R8_SNORM;
    case 13:  return NM_FMT_R8_UINT;
    case 14:  return NM_FMT_R8_SINT;
    case 20:  return NM_FMT_R16_UNORM;
    case 22:  return NM_FMT_R16_SNORM;
    case 23:  return NM_FMT_R16_UINT;
    case 24:  return NM_FMT_R16_SINT;
    case 25:  return NM_FMT_R16_FLOAT;
    case 30:  return NM_FMT_RG8_UNORM;
    case 31:  return NM_FMT_RG8_UNORM_SRGB;
    case 32:  return NM_FMT_RG8_SNORM;
    case 33:  return NM_FMT_RG8_UINT;
    case 34:  return NM_FMT_RG8_SINT;
    case 40:  return NM_FMT_B5G6R5_UNORM;
    case 41:  return NM_FMT_A1BGR5_UNORM;
    case 42:  return NM_FMT_ABGR4_UNORM;
    case 43:  return NM_FMT_BGR5A1_UNORM;
    case 53:  return NM_FMT_R32_UINT;
    case 54:  return NM_FMT_R32_SINT;
    case 55:  return NM_FMT_R32_FLOAT;
    case 60:  return NM_FMT_RG16_UNORM;
    case 62:  return NM_FMT_RG16_SNORM;
    case 63:  return NM_FMT_RG16_UINT;
    case 64:  return NM_FMT_RG16_SINT;
    case 65:  return NM_FMT_RG16_FLOAT;
    case 70:  return NM_FMT_RGBA8_UNORM;
    case 71:  return NM_FMT_RGBA8_UNORM_SRGB;
    case 72:  return NM_FMT_RGBA8_SNORM;
    case 73:  return NM_FMT_RGBA8_UINT;
    case 74:  return NM_FMT_RGBA8_SINT;
    case 80:  return NM_FMT_BGRA8_UNORM;
    case 81:  return NM_FMT_BGRA8_UNORM_SRGB;
    case 90:  return NM_FMT_RGB10A2_UNORM;
    case 91:  return NM_FMT_RGB10A2_UINT;
    case 92:  return NM_FMT_RG11B10_FLOAT;
    case 93:  return NM_FMT_RGB9E5_FLOAT;
    case 94:  return NM_FMT_BGR10A2_UNORM;
    case 103: return NM_FMT_RG32_UINT;
    case 104: return NM_FMT_RG32_SINT;
    case 105: return NM_FMT_RG32_FLOAT;
    case 110: return NM_FMT_RGBA16_UNORM;
    case 112: return NM_FMT_RGBA16_SNORM;
    case 113: return NM_FMT_RGBA16_UINT;
    case 114: return NM_FMT_RGBA16_SINT;
    case 115: return NM_FMT_RGBA16_FLOAT;
    case 123: return NM_FMT_RGBA32_UINT;
    case 124: return NM_FMT_RGBA32_SINT;
    case 125: return NM_FMT_RGBA32_FLOAT;
    case 130: return NM_FMT_BC1_RGBA;
    case 131: return NM_FMT_BC1_RGBA_SRGB;
    case 132: return NM_FMT_BC2_RGBA;
    case 133: return NM_FMT_BC2_RGBA_SRGB;
    case 134: return NM_FMT_BC3_RGBA;
    case 135: return NM_FMT_BC3_RGBA_SRGB;
    case 140: return NM_FMT_BC4_R_UNORM;
    case 141: return NM_FMT_BC4_R_SNORM;
    case 142: return NM_FMT_BC5_RG_UNORM;
    case 143: return NM_FMT_BC5_RG_SNORM;
    case 150: return NM_FMT_BC6H_RGB_FLOAT;
    case 151: return NM_FMT_BC6H_RGB_UFLOAT;
    case 152: return NM_FMT_BC7_RGBA_UNORM;
    case 153: return NM_FMT_BC7_RGBA_UNORM_SRGB;
    case 170: return NM_FMT_EAC_R11_UNORM;
    case 172: return NM_FMT_EAC_R11_SNORM;
    case 174: return NM_FMT_EAC_RG11_UNORM;
    case 176: return NM_FMT_EAC_RG11_SNORM;
    case 178: return NM_FMT_EAC_RGBA8;
    case 179: return NM_FMT_EAC_RGBA8_SRGB;
    case 180: return NM_FMT_ETC2_RGB8;
    case 181: return NM_FMT_ETC2_RGB8_SRGB;
    case 182: return NM_FMT_ETC2_RGB8A1;
    case 183: return NM_FMT_ETC2_RGB8A1_SRGB;
    case 186: return NM_FMT_ASTC_4X4_SRGB;
    case 187: return NM_FMT_ASTC_5X4_SRGB;
    case 188: return NM_FMT_ASTC_5X5_SRGB;
    case 189: return NM_FMT_ASTC_6X5_SRGB;
    case 190: return NM_FMT_ASTC_6X6_SRGB;
    case 192: return NM_FMT_ASTC_8X5_SRGB;
    case 193: return NM_FMT_ASTC_8X6_SRGB;
    case 194: return NM_FMT_ASTC_8X8_SRGB;
    case 195: return NM_FMT_ASTC_10X5_SRGB;
    case 196: return NM_FMT_ASTC_10X6_SRGB;
    case 197: return NM_FMT_ASTC_10X8_SRGB;
    case 198: return NM_FMT_ASTC_10X10_SRGB;
    case 199: return NM_FMT_ASTC_12X10_SRGB;
    case 200: return NM_FMT_ASTC_12X12_SRGB;
    case 204: return NM_FMT_ASTC_4X4_LDR;
    case 205: return NM_FMT_ASTC_5X4_LDR;
    case 206: return NM_FMT_ASTC_5X5_LDR;
    case 207: return NM_FMT_ASTC_6X5_LDR;
    case 208: return NM_FMT_ASTC_6X6_LDR;
    case 210: return NM_FMT_ASTC_8X5_LDR;
    case 211: return NM_FMT_ASTC_8X6_LDR;
    case 212: return NM_FMT_ASTC_8X8_LDR;
    case 213: return NM_FMT_ASTC_10X5_LDR;
    case 214: return NM_FMT_ASTC_10X6_LDR;
    case 215: return NM_FMT_ASTC_10X8_LDR;
    case 216: return NM_FMT_ASTC_10X10_LDR;
    case 217: return NM_FMT_ASTC_12X10_LDR;
    case 218: return NM_FMT_ASTC_12X12_LDR;
    case 222: return NM_FMT_ASTC_4X4_HDR;
    case 223: return NM_FMT_ASTC_5X4_HDR;
    case 224: return NM_FMT_ASTC_5X5_HDR;
    case 225: return NM_FMT_ASTC_6X5_HDR;
    case 226: return NM_FMT_ASTC_6X6_HDR;
    case 228: return NM_FMT_ASTC_8X5_HDR;
    case 229: return NM_FMT_ASTC_8X6_HDR;
    case 230: return NM_FMT_ASTC_8X8_HDR;
    case 231: return NM_FMT_ASTC_10X5_HDR;
    case 232: return NM_FMT_ASTC_10X6_HDR;
    case 233: return NM_FMT_ASTC_10X8_HDR;
    case 234: return NM_FMT_ASTC_10X10_HDR;
    case 235: return NM_FMT_ASTC_12X10_HDR;
    case 236: return NM_FMT_ASTC_12X12_HDR;
    case 240: return NM_FMT_GBGR422;
    case 241: return NM_FMT_BGRG422;
    case 250: return NM_FMT_DEPTH16_UNORM;
    case 252: return NM_FMT_DEPTH32_FLOAT;
    case 253: return NM_FMT_STENCIL8;
    case 255: return NM_FMT_DEPTH32_FLOAT_STENCIL8; // Depth24Unorm_Stencil8 -> D32S8
    case 260: return NM_FMT_DEPTH32_FLOAT_STENCIL8;
    case 261: return NM_FMT_STENCIL8; // X32_Stencil8
    case 262: return NM_FMT_STENCIL8; // X24_Stencil8
    case 500: return NM_FMT_YCBCR_420V;
    case 501: return NM_FMT_YCBCR_420F;
    case 502: return NM_FMT_YCBCR_P010;
    case 552: return NM_FMT_RGBA16_FLOAT; // BGRA10_XR (64-bit)
    case 553: return NM_FMT_RGBA16_FLOAT; // BGRA10_XR_sRGB (64-bit)
    case 554: return NM_FMT_BGR10A2_UNORM; // BGR10_XR (32-bit)
    case 555: return NM_FMT_BGR10A2_UNORM; // BGR10_XR_sRGB (32-bit)
    default:  return NM_FMT_BGRA8_UNORM;
    }
}

inline uint32_t mtlPrimTypeToNm(uint32_t mtlPrim) {
    // MTLPrimitiveType: Point=0, Line=1, LineStrip=2, Triangle=3, TriangleStrip=4
    switch (mtlPrim) {
    case 0:  return NM_PRIM_POINT_LIST;
    case 1:  return NM_PRIM_LINE_LIST;
    case 2:  return NM_PRIM_LINE_STRIP;
    case 3:  return NM_PRIM_TRIANGLE_LIST;
    case 4:  return NM_PRIM_TRIANGLE_STRIP;
    default: return NM_PRIM_TRIANGLE_LIST;
    }
}

inline uint32_t mtlBlendFactorToNm(uint32_t f) {
    return (f <= NM_BLEND_ONE_MINUS_SRC1_ALPHA) ? f : NM_BLEND_ONE;
}

inline uint32_t mtlBlendOpToNm(uint32_t op) {
    return (op <= NM_BLEND_OP_MAX) ? op : NM_BLEND_OP_ADD;
}

inline uint32_t mtlCompareFuncToNm(uint32_t fn) {
    return (fn <= NM_COMPARE_ALWAYS) ? fn : NM_COMPARE_ALWAYS;
}

// Apple Metal MTLColorWriteMask bits are reversed relative to Adreno RB_MRT_CONTROL.COMPONENT_ENABLE:
//   Metal : Alpha=1 (bit0), Blue=2 (bit1), Green=4 (bit2), Red=8 (bit3)
//   Adreno: Red=1   (bit0), Green=2 (bit1), Blue=4 (bit2), Alpha=8 (bit3)
inline uint8_t mtlColorWriteMaskToNm(uint32_t mtlMask) {
    return static_cast<uint8_t>(
        ((mtlMask & 0x8u) ? 0x1u : 0u) |
        ((mtlMask & 0x4u) ? 0x2u : 0u) |
        ((mtlMask & 0x2u) ? 0x4u : 0u) |
        ((mtlMask & 0x1u) ? 0x8u : 0u));
}

inline uint32_t packNmStencilWord(uint32_t cmp, uint32_t sfail, uint32_t zpass, uint32_t zfail) {
    return (cmp & 0x7u) |
           ((sfail & 0x7u) << 4u) |
           ((zpass & 0x7u) << 8u) |
           ((zfail & 0x7u) << 12u) |
           (1u << 16u); // valid bit
}

inline uint32_t mtlVertexFormatToNm(uint32_t mtlFmt) {
    switch (mtlFmt) {
    case 1:  return NM_VTX_FMT_UCHAR2;
    case 2:  return NM_VTX_FMT_UCHAR3;
    case 3:  return NM_VTX_FMT_UCHAR4;
    case 4:  return NM_VTX_FMT_CHAR2;
    case 5:  return NM_VTX_FMT_CHAR3;
    case 6:  return NM_VTX_FMT_CHAR4;
    case 7:  return NM_VTX_FMT_UCHAR2_NORM;
    case 8:  return NM_VTX_FMT_UCHAR3_NORM;
    case 9:  return NM_VTX_FMT_UCHAR4_NORM;
    case 10: return NM_VTX_FMT_CHAR2_NORM;
    case 11: return NM_VTX_FMT_CHAR3_NORM;
    case 12: return NM_VTX_FMT_CHAR4_NORM;
    case 13: return NM_VTX_FMT_USHORT2;
    case 14: return NM_VTX_FMT_USHORT3;
    case 15: return NM_VTX_FMT_USHORT4;
    case 16: return NM_VTX_FMT_SHORT2;
    case 17: return NM_VTX_FMT_SHORT3;
    case 18: return NM_VTX_FMT_SHORT4;
    case 19: return NM_VTX_FMT_USHORT2_NORM;
    case 20: return NM_VTX_FMT_USHORT3_NORM;
    case 21: return NM_VTX_FMT_USHORT4_NORM;
    case 22: return NM_VTX_FMT_SHORT2_NORM;
    case 23: return NM_VTX_FMT_SHORT3_NORM;
    case 24: return NM_VTX_FMT_SHORT4_NORM;
    case 25: return NM_VTX_FMT_HALF2;
    case 26: return NM_VTX_FMT_HALF3;
    case 27: return NM_VTX_FMT_HALF4;
    case 28: return NM_VTX_FMT_FLOAT;
    case 29: return NM_VTX_FMT_FLOAT2;
    case 30: return NM_VTX_FMT_FLOAT3;
    case 31: return NM_VTX_FMT_FLOAT4;
    case 32: return NM_VTX_FMT_INT;
    case 33: return NM_VTX_FMT_INT2;
    case 34: return NM_VTX_FMT_INT3;
    case 35: return NM_VTX_FMT_INT4;
    case 36: return NM_VTX_FMT_UINT;
    case 37: return NM_VTX_FMT_UINT2;
    case 38: return NM_VTX_FMT_UINT3;
    case 39: return NM_VTX_FMT_UINT4;
    case 40: return NM_VTX_FMT_INT1010102_NORM;
    case 41: return NM_VTX_FMT_UINT1010102_NORM;
    case 42: return NM_VTX_FMT_UCHAR4_NORM_BGRA;
    case 45: return NM_VTX_FMT_UCHAR;
    case 46: return NM_VTX_FMT_CHAR;
    case 47: return NM_VTX_FMT_UCHAR_NORM;
    case 48: return NM_VTX_FMT_CHAR_NORM;
    case 49: return NM_VTX_FMT_USHORT;
    case 50: return NM_VTX_FMT_SHORT;
    case 51: return NM_VTX_FMT_USHORT_NORM;
    case 52: return NM_VTX_FMT_SHORT_NORM;
    case 53: return NM_VTX_FMT_HALF;
    default: return NM_VTX_FMT_NONE;
    }
}

// Convert Phase 2 `nm_air` VS+FS reflections + `NmAirVsFsLinkage` into the
// complete 664-byte `NM_CMD_BIND_RENDER_PIPELINE` payload quartet for `pm4-a830`.
struct NmRenderPipelineBundle {
    NmRenderPipelinePayload           pl{};
    NmRenderPipelineMrtExtPayload     mrt{};
    NmRenderPipelineLinkageExtPayload link{};
    NmRenderPipelineExt2Payload       ext2{};
};

inline NmRenderPipelineBundle buildNmRenderPipelineBundle(
    uint64_t vsIova, const NmAirReflection &vs,
    uint64_t fsIova, const NmAirReflection *fs,
    const NmAirVsFsLinkage *linkage,
    uint32_t sampleCount,
    uint32_t colorCount,
    const NmRenderPipelineMrtState *mrtsIn) {
    NmRenderPipelineBundle out{};
    auto &pl   = out.pl;
    auto &mrt  = out.mrt;
    auto &link = out.link;
    auto &ext2 = out.ext2;

    pl.vs_va              = vsIova;
    pl.vs_constlen_vec4s  = vs.constlen_vec4s;
    pl.vs_instrlen        = vs.instrlen_blocks ? vs.instrlen_blocks : 1u;
    pl.vs_full_regs       = vs.full_reg_footprint;
    pl.vs_half_regs       = vs.half_reg_footprint;
    pl.vs_branchstack     = vs.branchstack;
    pl.vs_flags           = 0u; // Gen8 graphics uses wave-0 preamble
    pl.vfd_vertex_regid   = vs.vs_vertex_id_regid;
    pl.vfd_instance_regid = vs.vs_instance_id_regid;

    pl.fs_va              = fsIova;
    if (fs) {
        pl.fs_constlen_vec4s       = fs->constlen_vec4s;
        pl.fs_instrlen             = fs->instrlen_blocks ? fs->instrlen_blocks : 1u;
        pl.fs_full_regs            = fs->full_reg_footprint;
        pl.fs_half_regs            = fs->half_reg_footprint;
        pl.fs_branchstack          = fs->branchstack;
        pl.fs_flags                = ((fs->fs_mrt_half_mask & 1u) ? (1u << 2) : 0u) |
                                     ((fs->fb_fetch_mask & 0xFFu) << 8);
        pl.ps_ij_persp_pixel_regid = fs->fs_ij_regid[0];
        pl.ps_output_regid         = fs->fs_mrt_regid[0] & 0xFFu;
        pl.ps_sysval_regs          = fs->fs_sysval_regs_count;
    } else {
        pl.ps_ij_persp_pixel_regid = NM_AIR_INVALID_REGID;
        pl.ps_output_regid         = NM_AIR_INVALID_REGID;
    }

    if (linkage) {
        pl.vpc_stride     = linkage->stride_in_vpc;
        pl.pos_loc        = linkage->pos_loc;
        pl.psize_loc      = linkage->psize_loc;
        pl.num_nonpos_var = linkage->num_nonpos_var;
        pl.vs_out_count   = linkage->vs_out_count;
        for (uint32_t i = 0; i < 4u; ++i) {
            pl.vs_out_reg[i] = linkage->vs_out_reg[i];
            pl.vs_vpc_dst[i] = linkage->vs_vpc_dst[i];
        }
        link.sp_out_reg_count = linkage->sp_out_reg_count;
        link.sp_vpc_dst_count = linkage->sp_vpc_dst_count;
        link.layer_loc        = linkage->layer_loc;
        link.viewport_loc     = linkage->viewport_loc;
        link.primid_loc       = linkage->primid_loc;
        link.viewid_loc       = linkage->viewid_loc;
        std::memcpy(link.vs_out_reg,       linkage->vs_out_reg,       sizeof(link.vs_out_reg));
        std::memcpy(link.vs_vpc_dst,       linkage->vs_vpc_dst,       sizeof(link.vs_vpc_dst));
        std::memcpy(link.vpc_interp_mode,  linkage->vpc_interp_mode,  sizeof(link.vpc_interp_mode));
        std::memcpy(link.vpc_ps_repl_mode, linkage->vpc_ps_repl_mode, sizeof(link.vpc_ps_repl_mode));
        std::memcpy(link.varmask,          linkage->varmask,          sizeof(link.varmask));
        link.flags |= NM_LINK_FLAG_HAS_VARMASK;
        ext2.clip_mask       = linkage->clip_mask;
        ext2.clip_dist_03_loc = linkage->clip_dist_03_loc;
        ext2.clip_dist_47_loc = linkage->clip_dist_47_loc;
    } else {
        /* Defense-in-depth for VS-only (depth/stencil) PSOs when caller omits linkage:
         * export VS position at VPC loc 0 so VPC_VS_CNTL.POSITIONLOC is never 0xFF with
         * SP_VS_OUTPUT_REG(0) == 0 (which deadlocks Gen8 VPC + HLSQ + BR_SP). */
        const uint32_t posReg = vs.vs_pos_regid & 0xFFu;
        pl.psize_loc          = 0xFFu;
        link.layer_loc        = 0xFFu;
        link.viewport_loc     = 0xFFu;
        link.primid_loc       = 0xFFu;
        link.viewid_loc       = 0xFFu;
        ext2.clip_dist_03_loc = 0xFFu;
        ext2.clip_dist_47_loc = 0xFFu;
        if (posReg != NM_AIR_INVALID_REGID) {
            pl.pos_loc             = 0u;
            pl.vpc_stride          = 4u;
            pl.vs_out_count        = 1u;
            pl.vs_out_reg[0]       = posReg | (0xFu << 8u);
            pl.vs_vpc_dst[0]       = 0u;
            link.sp_out_reg_count  = 1u;
            link.sp_vpc_dst_count  = 1u;
            link.vs_out_reg[0]     = pl.vs_out_reg[0];
            link.vs_vpc_dst[0]     = 0u;
            link.flags            |= NM_LINK_FLAG_HAS_VARMASK;
        } else {
            pl.pos_loc             = 0xFFu;
        }
    }

    if (fs) {
        link.fs_fragcoord_compmask   = fs->fs_fragcoord_compmask;
        link.fs_face_regid           = fs->fs_face_regid;
        link.fs_sample_id_regid      = fs->fs_sample_id_regid;
        link.fs_sample_mask_in_regid = fs->fs_sample_mask_in_regid;
        link.fs_coord_xy_regid       = fs->fs_coord_xy_regid;
        link.fs_coord_zw_regid       = fs->fs_coord_zw_regid;
        link.fs_stencilref_regid     = fs->fs_stencilref_regid;
        for (uint32_t i = 0; i < 7u; ++i) link.fs_ij_regid[i] = fs->fs_ij_regid[i];
        if (fs->flags & NM_AIR_REFL_FRAG_FACE)      link.flags |= NM_LINK_FLAG_FRAG_FACE;
        if (fs->flags & NM_AIR_REFL_SAMPLE_SHADING) link.flags |= NM_LINK_FLAG_SAMPLE_SHADING;
        if (fs->flags & NM_AIR_REFL_NEED_PIXLOD)    link.flags |= NM_LINK_FLAG_NEED_PIXLOD;
        if (fs->flags & NM_AIR_REFL_NEED_FULL_QUAD) link.flags |= NM_LINK_FLAG_NEED_FULL_QUAD;
        if (fs->flags & NM_AIR_REFL_DUAL_SRC_BLEND) link.flags |= NM_LINK_FLAG_DUAL_SRC_BLEND;
        if (fs->flags & NM_AIR_REFL_NO_EARLYZ)      link.flags |= NM_LINK_FLAG_FORCE_LATE_Z;
        if (fs->flags & NM_AIR_REFL_HAS_KILL)       link.flags |= NM_LINK_FLAG_FS_HAS_KILL;
    } else {
        link.fs_face_regid           = NM_AIR_INVALID_REGID;
        link.fs_sample_id_regid      = NM_AIR_INVALID_REGID;
        link.fs_sample_mask_in_regid = NM_AIR_INVALID_REGID;
        link.fs_coord_xy_regid       = NM_AIR_INVALID_REGID;
        link.fs_coord_zw_regid       = NM_AIR_INVALID_REGID;
        link.fs_stencilref_regid     = NM_AIR_INVALID_REGID;
        for (uint32_t i = 0; i < 7u; ++i) link.fs_ij_regid[i] = NM_AIR_INVALID_REGID;
    }

    pl.cull_mode        = NM_CULL_NONE;
    pl.front_facing_cw  = 0u;
    pl.fill_mode        = 0u;
    pl.sample_count     = sampleCount ? sampleCount : 1u;
    pl.color_write_mask = 0xFu;
    pl.mrt0_format      = NM_FMT_BGRA8_UNORM;

    mrt.mrt_count     = (colorCount > 8u) ? 8u : colorCount;
    mrt.fs_depth_regid = fs ? fs->fs_depth_regid : NM_AIR_INVALID_REGID;
    mrt.fs_smask_regid = fs ? fs->fs_smask_out_regid : NM_AIR_INVALID_REGID;
    for (uint32_t i = 0; i < mrt.mrt_count; ++i) {
        if (mrtsIn) {
            mrt.mrts[i] = mrtsIn[i];
        } else {
            mrt.mrts[i].pixel_format     = NM_FMT_BGRA8_UNORM;
            mrt.mrts[i].color_write_mask = 0xFu;
        }
        if (fs) {
            mrt.mrts[i].ps_output_regid = static_cast<uint8_t>(fs->fs_mrt_regid[i] & 0xFFu);
            mrt.mrts[i].ps_output_half  = ((fs->fs_mrt_half_mask & (1u << i)) != 0u) ? 1u : 0u;
        } else {
            mrt.mrts[i].ps_output_regid = static_cast<uint8_t>(NM_AIR_INVALID_REGID);
        }
    }
    if (mrt.mrt_count > 0u) {
        pl.mrt0_format      = mrt.mrts[0].pixel_format;
        pl.color_write_mask = mrt.mrts[0].color_write_mask;
        pl.blend_enable     = mrt.mrts[0].blend_enable;
        pl.src_rgb_factor   = mrt.mrts[0].src_rgb_factor;
        pl.dst_rgb_factor   = mrt.mrts[0].dst_rgb_factor;
        pl.rgb_blend_op     = mrt.mrts[0].rgb_blend_op;
        pl.src_alpha_factor = mrt.mrts[0].src_alpha_factor;
        pl.dst_alpha_factor = mrt.mrts[0].dst_alpha_factor;
        pl.alpha_blend_op   = mrt.mrts[0].alpha_blend_op;
    }

    ext2.vs_driver_param_offset_vec4 = vs.vs_driver_param_offset_vec4;
    ext2.vs_driver_param_dwords      = vs.vs_driver_param_dwords;
    if (vs.flags & NM_AIR_REFL_WRITES_PSIZE) ext2.ext2_flags |= NM_EXT2_FLAG_HAS_PSIZE;
    // Wire Mesa ir3 constant-zero MRT aliased_components -> SP_PS_OUTPUT_CONST_MASK (ext2.reserved0).
    // Matches tu_shader.cc:2837-2871 and pm4_a830_cabi.cpp:2191-2210; without this, shaders writing
    // constant 0.0 to MRT channels either skip the MRT or emit uninitialized register values.
    if (fs && fs->outputs && fs->output_count > 0u) {
        uint32_t outConstMask = 0u;
        for (uint32_t oi = 0u; oi < fs->output_count; ++oi) {
            const auto &o = fs->outputs[oi];
            if (o.aliased_components != 0u && o.slot >= 4u /* FRAG_RESULT_DATA0 */ && o.location < 8u) {
                outConstMask |= ((o.aliased_components & 0xFu) << (o.location * 4u));
            }
        }
        ext2.reserved0 = outConstMask;
    }
    return out;
}

// Pure C++20 NmCommandBatch builder (zero Rust, zero CRC overhead in-process)
class A830Pm4BatchBuilder {
public:
    void reset(uint64_t asGen = 1ULL, uint64_t batchId = 1ULL, bool allowGmem = true) {
        asGen_     = asGen;
        batchId_   = batchId;
        batchFlags_ = allowGmem ? NM_BATCH_FLAG_ALLOW_GMEM_BINNING : 0u;
        passId_    = 0u;
        inPass_    = false;
        rpPayloadOff_ = UINT32_MAX;
        sepStencilPayloadOff_ = UINT32_MAX;
        commands_.clear();
        payload_.clear();
        if (commands_.capacity() < 128u) commands_.reserve(128u);
        if (payload_.capacity() < 16384u) payload_.reserve(16384u);
    }

    bool empty() const { return commands_.empty(); }
    size_t commandCount() const { return commands_.size(); }
    const NmCommandRecord *commandsData() const { return commands_.empty() ? nullptr : commands_.data(); }
    const uint8_t *payloadData() const { return payload_.empty() ? nullptr : payload_.data(); }
    size_t payloadBytes() const { return payload_.size(); }
    uint32_t batchFlags() const { return batchFlags_; }
    uint64_t asGen() const { return asGen_; }
    uint64_t batchId() const { return batchId_; }

    void blitClearTexture(uint64_t dstVa, uint32_t width, uint32_t height,
                          uint32_t strideBytes, uint16_t nmFormat, uint16_t layout,
                          const float rgba[4]) {
        uint32_t cw[4] = { 0u, 0u, 0u, 0u };
        if (rgba) std::memcpy(cw, rgba, sizeof(cw));
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BLIT_CLEAR_TEXTURE;
        rec.flags          = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.inline_args[0] = dstVa;
        rec.inline_args[1] = static_cast<uint64_t>(width) | (static_cast<uint64_t>(height) << 32u);
        rec.inline_args[2] = static_cast<uint64_t>(strideBytes) |
                             (static_cast<uint64_t>(nmFormat) << 32u) |
                             (static_cast<uint64_t>(layout) << 48u);
        rec.inline_args[3] = static_cast<uint64_t>(cw[0]) | (static_cast<uint64_t>(cw[1]) << 32u);
        rec.inline_args[4] = static_cast<uint64_t>(cw[2]) | (static_cast<uint64_t>(cw[3]) << 32u);
        commands_.push_back(rec);
    }

    void barrierRbToTpl1(bool includeDepth = false) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BARRIER;
        rec.flags          = NM_CMD_FLAG_SAFE_SPLIT_POINT |
                             NM_CMD_FLAG_REQUIRES_CACHE_FLUSH |
                             NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        rec.pass_id        = 0u;
        rec.inline_args[0] = static_cast<uint64_t>(NM_STAGE_COLOR_OUTPUT) |
                             (includeDepth ? static_cast<uint64_t>(NM_STAGE_DEPTH_STENCIL) : 0ULL);
        rec.inline_args[1] = static_cast<uint64_t>(NM_STAGE_FRAGMENT | NM_STAGE_VERTEX | NM_STAGE_COMPUTE);
        rec.inline_args[2] = 1u; /* texture hint */
        commands_.push_back(rec);
    }

    void insertPrePassRbToTpl1Barrier(size_t beforeIndex, bool includeDepth = false) {
        if (beforeIndex > commands_.size()) return;
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BARRIER;
        rec.flags          = NM_CMD_FLAG_SAFE_SPLIT_POINT |
                             NM_CMD_FLAG_REQUIRES_CACHE_FLUSH |
                             NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        rec.pass_id        = 0u;
        rec.inline_args[0] = static_cast<uint64_t>(NM_STAGE_COLOR_OUTPUT) |
                             (includeDepth ? static_cast<uint64_t>(NM_STAGE_DEPTH_STENCIL) : 0ULL);
        rec.inline_args[1] = static_cast<uint64_t>(NM_STAGE_FRAGMENT | NM_STAGE_VERTEX | NM_STAGE_COMPUTE);
        rec.inline_args[2] = 1u; /* texture hint */
        commands_.insert(commands_.begin() + static_cast<std::ptrdiff_t>(beforeIndex), rec);
    }

    void beginRenderPass(const NmRenderPassBeginPayload &rp, uint64_t beginFlags = 0ULL) {
        beginRenderPass(rp, nullptr, 0u, nullptr, beginFlags);
    }

    void beginRenderPass(const NmRenderPassBeginPayload &rp,
                         const NmRenderPassAttachmentDesc *resolves,
                         uint32_t resolveCount,
                         const NmRenderPassAttachmentDesc *sepStencil = nullptr,
                         uint64_t beginFlags = 0ULL) {
        ++passId_;
        inPass_ = true;
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BEGIN_PASS;
        rec.flags          = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        rec.pass_id        = passId_;
        rec.payload_offset = appendPayload(&rp, sizeof(rp));
        uint32_t totalPl   = static_cast<uint32_t>(sizeof(rp));
        if (resolves && resolveCount > 0u) {
            appendPayload(resolves, sizeof(NmRenderPassAttachmentDesc) * resolveCount);
            totalPl += static_cast<uint32_t>(sizeof(NmRenderPassAttachmentDesc) * resolveCount);
        }
        sepStencilPayloadOff_ = UINT32_MAX;
        if (sepStencil && (rp.depth_stencil.flags & NM_ATT_FLAG_HAS_SEPARATE_STENCIL) != 0u) {
            sepStencilPayloadOff_ = appendPayload(sepStencil, sizeof(NmRenderPassAttachmentDesc));
            totalPl += static_cast<uint32_t>(sizeof(NmRenderPassAttachmentDesc));
        }
        rec.payload_bytes  = totalPl;
        rec.inline_args[2] = beginFlags;
        rpPayloadOff_      = rec.payload_offset;
        commands_.push_back(rec);
    }

    void updateRenderPassBegin(const NmRenderPassBeginPayload &rp) {
        if (rpPayloadOff_ != UINT32_MAX && rpPayloadOff_ + sizeof(rp) <= payload_.size()) {
            std::memcpy(payload_.data() + rpPayloadOff_, &rp, sizeof(rp));
        }
    }

    void updateRenderPassSepStencil(const NmRenderPassAttachmentDesc &ss) {
        if (sepStencilPayloadOff_ != UINT32_MAX && sepStencilPayloadOff_ + sizeof(ss) <= payload_.size()) {
            std::memcpy(payload_.data() + sepStencilPayloadOff_, &ss, sizeof(ss));
        }
    }

    void endRenderPass() {
        if (!inPass_) return;
        NmCommandRecord rec{};
        rec.opcode  = NM_CMD_END_PASS;
        rec.flags   = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.pass_id = passId_;
        commands_.push_back(rec);
        inPass_ = false;
    }

    void bindRenderPipeline(const NmRenderPipelineBundle &b,
                            uint64_t sdsVa = 0ULL,
                            uint32_t sdsDwords = 0u) {
        constexpr size_t kTotal = sizeof(NmRenderPipelinePayload) +
                                  sizeof(NmRenderPipelineMrtExtPayload) +
                                  sizeof(NmRenderPipelineLinkageExtPayload) +
                                  sizeof(NmRenderPipelineExt2Payload);
        const uint32_t baseOff = reserveAlignedPayload(kTotal);
        uint8_t *dst = payload_.data() + baseOff;
        size_t off = 0u;
        std::memcpy(dst + off, &b.pl,   sizeof(b.pl));   off += sizeof(b.pl);
        std::memcpy(dst + off, &b.mrt,  sizeof(b.mrt));  off += sizeof(b.mrt);
        std::memcpy(dst + off, &b.link, sizeof(b.link)); off += sizeof(b.link);
        std::memcpy(dst + off, &b.ext2, sizeof(b.ext2)); off += sizeof(b.ext2);

        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BIND_RENDER_PIPELINE;
        rec.flags          = inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.payload_offset = baseOff;
        rec.payload_bytes  = static_cast<uint32_t>(off);
        rec.inline_args[2] = sdsVa;
        rec.inline_args[3] = static_cast<uint64_t>(sdsDwords & 0xFFFFu);
        commands_.push_back(rec);
    }

    void setViewportScissor(const NmViewportScissorPayload &vp) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_SET_VIEWPORT_SCISSOR;
        rec.flags          = inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.payload_offset = appendPayload(&vp, sizeof(vp));
        rec.payload_bytes  = sizeof(vp);
        commands_.push_back(rec);
    }

    void setVertexBuffers(const NmVertexInputPayload &vi) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_SET_VERTEX_BUFFERS;
        rec.flags          = inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.payload_offset = appendPayload(&vi, sizeof(vi));
        rec.payload_bytes  = sizeof(vi);
        commands_.push_back(rec);
    }

    void setDepthStencilState(const NmDepthStencilPayload &ds) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_SET_DEPTH_STENCIL_STATE;
        rec.flags          = inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.payload_offset = appendPayload(&ds, sizeof(ds));
        rec.payload_bytes  = sizeof(ds);
        commands_.push_back(rec);
    }

    void setBlendColor(float r, float g, float b, float a) {
        uint32_t rb = 0, gb = 0, bb = 0, ab = 0;
        std::memcpy(&rb, &r, 4u);
        std::memcpy(&gb, &g, 4u);
        std::memcpy(&bb, &b, 4u);
        std::memcpy(&ab, &a, 4u);
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_SET_BLEND_COLOR;
        rec.flags          = inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = static_cast<uint64_t>(rb) | (static_cast<uint64_t>(gb) << 32);
        rec.inline_args[1] = static_cast<uint64_t>(bb) | (static_cast<uint64_t>(ab) << 32);
        commands_.push_back(rec);
    }

    void setCullAndFrontFace(uint32_t cullMode, bool frontCw,
                             float depthBias = 0.0f, float slopeScale = 0.0f, float clamp = 0.0f,
                             bool depthClamp = false, bool vpXformDisable = false,
                             bool applyBiasAndClip = false) {
        uint32_t biasU = 0u, slopeU = 0u, clampU = 0u;
        std::memcpy(&biasU,  &depthBias,  4u);
        std::memcpy(&slopeU, &slopeScale, 4u);
        std::memcpy(&clampU, &clamp,      4u);
        uint64_t flags = NM_DEPTH_BIAS_FLAG_HAS_CULL_STATE |
                         (static_cast<uint64_t>(cullMode & NM_DEPTH_BIAS_CULL_MASK) << NM_DEPTH_BIAS_CULL_SHIFT) |
                         (frontCw ? static_cast<uint64_t>(NM_DEPTH_BIAS_FLAG_FRONT_CW) : 0ULL);
        if (applyBiasAndClip) {
            if (depthBias != 0.0f || slopeScale != 0.0f) flags |= NM_DEPTH_BIAS_FLAG_POLY_OFFSET_EN;
            flags |= NM_DEPTH_BIAS_FLAG_APPLY_CLIP_MODE;
            if (vpXformDisable) flags |= NM_DEPTH_BIAS_FLAG_VP_XFORM_DISABLE;
        }
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_SET_DEPTH_BIAS;
        rec.flags          = inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = static_cast<uint64_t>(biasU) | (static_cast<uint64_t>(slopeU) << 32u);
        rec.inline_args[1] = static_cast<uint64_t>(clampU) | (static_cast<uint64_t>(depthClamp ? 1u : 0u) << 32u);
        rec.inline_args[2] = flags;
        commands_.push_back(rec);
    }

    void blitFillBuffer(uint64_t dstVa, uint64_t sizeBytes, uint8_t value) {
        const uint32_t fillDw = static_cast<uint32_t>(value) * 0x01010101u;
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BLIT_FILL_BUFFER;
        rec.flags          = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.inline_args[0] = dstVa;
        rec.inline_args[1] = sizeBytes;
        rec.inline_args[2] = fillDw;
        commands_.push_back(rec);
    }

    void blitCopyBuffer(uint64_t srcVa, uint64_t dstVa, uint64_t sizeBytes) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BLIT_COPY_BUFFER;
        rec.flags          = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.inline_args[0] = srcVa;
        rec.inline_args[1] = dstVa;
        rec.inline_args[2] = sizeBytes;
        commands_.push_back(rec);
    }

    void blitCopyTexture(uint64_t srcVa, uint64_t dstVa,
                         uint32_t width, uint32_t height,
                         uint32_t srcStride, uint32_t dstStride,
                         uint16_t srcFmt, uint16_t dstFmt,
                         uint16_t srcLayout = NM_LAYOUT_LINEAR,
                         uint16_t dstLayout = NM_LAYOUT_LINEAR) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BLIT_COPY_TEXTURE;
        rec.flags          = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.inline_args[0] = srcVa;
        rec.inline_args[1] = dstVa;
        rec.inline_args[2] = static_cast<uint64_t>(width) | (static_cast<uint64_t>(height) << 32u);
        rec.inline_args[3] = static_cast<uint64_t>(srcStride) | (static_cast<uint64_t>(dstStride) << 32u);
        rec.inline_args[4] = static_cast<uint64_t>(srcFmt) |
                             (static_cast<uint64_t>(dstFmt) << 16u) |
                             (static_cast<uint64_t>(srcLayout) << 32u) |
                             (static_cast<uint64_t>(dstLayout) << 48u);
        commands_.push_back(rec);
    }

    void blitCopyTextureRect(uint64_t srcVa, uint64_t dstVa,
                             uint32_t srcX, uint32_t srcY, uint32_t srcW, uint32_t srcH,
                             uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH,
                             uint32_t copyW, uint32_t copyH,
                             uint32_t srcStride, uint32_t dstStride,
                             uint16_t srcFmt, uint16_t dstFmt,
                             uint16_t srcLayout, uint16_t dstLayout) {
        const uint32_t rectExt[8] = { srcX, srcY, srcW, srcH, dstX, dstY, dstW, dstH };
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BLIT_COPY_TEXTURE;
        rec.flags          = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.inline_args[0] = srcVa;
        rec.inline_args[1] = dstVa;
        rec.inline_args[2] = static_cast<uint64_t>(copyW) | (static_cast<uint64_t>(copyH) << 32u);
        rec.inline_args[3] = static_cast<uint64_t>(srcStride) | (static_cast<uint64_t>(dstStride) << 32u);
        rec.inline_args[4] = static_cast<uint64_t>(srcFmt) |
                             (static_cast<uint64_t>(dstFmt) << 16u) |
                             (static_cast<uint64_t>(srcLayout) << 32u) |
                             (static_cast<uint64_t>(dstLayout) << 48u);
        rec.payload_offset = appendPayload(rectExt, sizeof(rectExt));
        rec.payload_bytes  = sizeof(rectExt);
        commands_.push_back(rec);
    }

    void blitCopyBufferToTexture(const NmBufferTextureCopyPayload &p) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BLIT_COPY_BUFFER_TO_TEXTURE;
        rec.flags          = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.payload_offset = appendPayload(&p, sizeof(p));
        rec.payload_bytes  = sizeof(p);
        commands_.push_back(rec);
    }

    void blitCopyTextureToBuffer(const NmBufferTextureCopyPayload &p) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BLIT_COPY_TEXTURE_TO_BUFFER;
        rec.flags          = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.payload_offset = appendPayload(&p, sizeof(p));
        rec.payload_bytes  = sizeof(p);
        commands_.push_back(rec);
    }

    void blitGenerateMipmaps(const NmMipmapGenPayload &p) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BLIT_GENERATE_MIPMAPS;
        rec.flags          = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.payload_offset = appendPayload(&p, sizeof(p));
        rec.payload_bytes  = sizeof(p);
        commands_.push_back(rec);
    }

    void setGraphicsBindless(uint32_t slot, uint64_t descTableIova) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_SET_GRAPHICS_BINDLESS;
        rec.flags          = inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = slot;
        rec.inline_args[1] = descTableIova;
        commands_.push_back(rec);
    }

    void setGraphicsConstants(uint32_t stage, uint32_t dstVec4Off,
                              const uint32_t *words, uint32_t wordCount) {
        if (!words || wordCount == 0u) return;
        const uint32_t paddedWords = (wordCount + 3u) & ~3u;
        const size_t padBytes = static_cast<size_t>(paddedWords) * sizeof(uint32_t);
        const uint32_t baseOff = reserveAlignedPayload(padBytes);
        uint8_t *dst = payload_.data() + baseOff;
        const size_t srcBytes = static_cast<size_t>(wordCount) * sizeof(uint32_t);
        std::memcpy(dst, words, srcBytes);
        if (padBytes > srcBytes) {
            std::memset(dst + srcBytes, 0, padBytes - srcBytes);
        }

        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_SET_GRAPHICS_CONSTANTS;
        rec.flags          = inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = stage;
        rec.inline_args[1] = dstVec4Off;
        rec.payload_offset = baseOff;
        rec.payload_bytes  = static_cast<uint32_t>(padBytes);
        commands_.push_back(rec);
    }

    void setShaderUbo(uint32_t stage, uint32_t uboIdx, uint64_t va, uint64_t sizeBytes) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_SET_SHADER_UBO;
        rec.flags          = inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = stage;
        rec.inline_args[1] = uboIdx;
        rec.inline_args[2] = va;
        rec.inline_args[3] = sizeBytes;
        commands_.push_back(rec);
    }

    void drawPrimitives(uint32_t primType, uint32_t vertexStart, uint32_t vertexCount,
                        uint32_t instanceCount = 1u, uint32_t baseInstance = 0u) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_DRAW_PRIMITIVES;
        rec.flags          = inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = primType;
        rec.inline_args[1] = static_cast<uint64_t>(vertexStart) |
                             (static_cast<uint64_t>(vertexCount) << 32);
        rec.inline_args[2] = static_cast<uint64_t>(instanceCount) |
                             (static_cast<uint64_t>(baseInstance) << 32);
        commands_.push_back(rec);
    }

    void drawIndexedPrimitives(uint64_t indexIova, uint64_t indexBufBytes,
                               uint32_t primType, uint32_t indexType,
                               uint32_t indexCount, uint32_t instanceCount = 1u,
                               int32_t baseVertex = 0, uint32_t baseInstance = 0u) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_DRAW_INDEXED_PRIMITIVES;
        rec.flags          = inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = indexIova;
        rec.inline_args[1] = static_cast<uint64_t>(primType) |
                             (static_cast<uint64_t>(indexType) << 32);
        rec.inline_args[2] = static_cast<uint64_t>(indexCount) |
                             (static_cast<uint64_t>(instanceCount) << 32);
        rec.inline_args[3] = static_cast<uint64_t>(static_cast<uint32_t>(baseVertex)) |
                             (static_cast<uint64_t>(baseInstance) << 32);
        rec.inline_args[4] = indexBufBytes;
        commands_.push_back(rec);
    }

    void barrier(uint32_t mask = 0xFu) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BARRIER;
        rec.flags          = inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : NM_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.pass_id        = passId_;
        rec.inline_args[0] = mask;
        commands_.push_back(rec);
    }

    void barrierScoped(uint64_t srcStages, uint64_t dstStages, uint32_t resHints) {
        NmCommandRecord rec{};
        rec.opcode         = NM_CMD_BARRIER;
        rec.flags          = (inPass_ ? NM_CMD_FLAG_IN_UNSPLITTABLE_PASS : NM_CMD_FLAG_SAFE_SPLIT_POINT) |
                             NM_CMD_FLAG_REQUIRES_CACHE_FLUSH | NM_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        rec.pass_id        = passId_;
        rec.inline_args[0] = srcStages;
        rec.inline_args[1] = dstStages;
        rec.inline_args[2] = resHints;
        commands_.push_back(rec);
    }

    // Serialize into flat NmCommandBatch bytes (ready for nm_pm4_a830_emit_batch_inprocess_borrowed).
    void build(std::vector<uint8_t> &outBytes, bool computeCrc = false) const {
        const uint32_t hdrBytes = static_cast<uint32_t>(sizeof(NmCommandBatchHeader));
        const uint32_t cmdOff   = hdrBytes;
        const uint32_t cmdBytes = static_cast<uint32_t>(commands_.size() * sizeof(NmCommandRecord));
        const uint32_t payOff   = (cmdOff + cmdBytes + 7u) & ~7u;
        const uint32_t payBytes = static_cast<uint32_t>(payload_.size());
        const uint32_t totBytes = (payOff + payBytes + 7u) & ~7u;

        outBytes.assign(totBytes, 0u);
        NmCommandBatchHeader hdr{};
        hdr.magic                    = NM_COMMAND_BATCH_MAGIC;
        hdr.abi_major                = NM_COMMAND_BATCH_ABI_MAJOR;
        hdr.abi_minor                = NM_COMMAND_BATCH_ABI_MINOR;
        hdr.total_bytes              = totBytes;
        hdr.header_bytes             = hdrBytes;
        hdr.feature_bits             = 0ULL;
        hdr.backend_kind             = NM_BACKEND_XNU_ADRENO;
        hdr.flags                    = batchFlags_;
        hdr.address_space_generation = asGen_;
        hdr.batch_id                 = batchId_;
        hdr.command_count            = static_cast<uint32_t>(commands_.size());
        hdr.commands_offset          = cmdOff;
        hdr.commands_bytes           = cmdBytes;
        hdr.resources_offset         = payOff;
        hdr.relocs_offset            = payOff;
        hdr.fences_offset            = payOff;
        hdr.payload_offset           = payOff;
        hdr.payload_bytes            = payBytes;

        std::memcpy(outBytes.data(), &hdr, sizeof(hdr));
        if (cmdBytes > 0u) {
            std::memcpy(outBytes.data() + cmdOff, commands_.data(), cmdBytes);
        }
        if (payBytes > 0u) {
            std::memcpy(outBytes.data() + payOff, payload_.data(), payBytes);
        }
        if (computeCrc) {
            const uint32_t crc = nm_command_batch_compute_checksum(outBytes.data(), outBytes.size());
            std::memcpy(outBytes.data() + offsetof(NmCommandBatchHeader, checksum), &crc, sizeof(crc));
        }
    }

private:
    uint32_t reserveAlignedPayload(size_t bytes) {
        const size_t cur = payload_.size();
        const size_t alignedOff = (cur + 7u) & ~size_t(7u);
        payload_.resize(alignedOff + bytes);
        if (alignedOff > cur) {
            std::memset(payload_.data() + cur, 0, alignedOff - cur);
        }
        return static_cast<uint32_t>(alignedOff);
    }

    uint32_t appendPayload(const void *src, size_t bytes) {
        const uint32_t alignedOff = reserveAlignedPayload(bytes);
        if (bytes > 0u && src) {
            std::memcpy(payload_.data() + alignedOff, src, bytes);
        }
        return alignedOff;
    }

    uint64_t                     asGen_        = 1ULL;
    uint64_t                     batchId_      = 1ULL;
    uint32_t                     batchFlags_   = NM_BATCH_FLAG_ALLOW_GMEM_BINNING;
    uint32_t                     passId_       = 0u;
    bool                         inPass_       = false;
    uint32_t                     rpPayloadOff_         = UINT32_MAX;
    uint32_t                     sepStencilPayloadOff_ = UINT32_MAX;
    std::vector<NmCommandRecord> commands_;
    std::vector<uint8_t>         payload_;
};

// Patch all NmPm4Ib2Patch records inside an emitted IB1 word buffer after uploading
// `res.ib2_words` to `ib2BaseIova`.
// Note: `p.ib1_word_offset` is segment-local (0-based within `p.segment_index`).
inline void patchPm4Ib2Addresses(uint32_t *ib1Words,
                                 uint32_t ib1WordCount,
                                 const NmPm4Ib2Patch *patches,
                                 uint32_t patchCount,
                                 uint64_t ib2BaseIova,
                                 uint32_t segmentIndex = 0u) {
    if (!ib1Words || !patches || patchCount == 0u || ib2BaseIova == 0ULL) return;
    for (uint32_t i = 0u; i < patchCount; ++i) {
        const auto &p = patches[i];
        if (p.segment_index != segmentIndex) continue;
        if (p.ib1_word_offset + 1u < ib1WordCount) {
            const uint64_t target = ib2BaseIova + static_cast<uint64_t>(p.ib2_word_offset) * 4ULL;
            ib1Words[p.ib1_word_offset + 0u] = static_cast<uint32_t>(target & 0xFFFFFFFFULL);
            ib1Words[p.ib1_word_offset + 1u] = static_cast<uint32_t>(target >> 32);
        }
    }
}

} // namespace a830::pm4
