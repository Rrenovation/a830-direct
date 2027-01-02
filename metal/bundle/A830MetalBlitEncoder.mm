// SPDX-License-Identifier: MIT
// A830DirectMetalBlitEncoder buffer/texture copies, mipmaps and UBWC compression.
#include "A830MetalResources.h"
#include "A830MetalQueue.h"
#include "A830MetalEncoders.h"
#include "a830_gen8_regs.hpp"
#include "a830_pm4/pm4_a830_regs_ext.h"

static bool a830BlitMapNmFormat(uint16_t a830Fmt, a830_pixel_format_t *out) {
    switch (a830Fmt) {
        case A830_CB_FMT_A8_UNORM:               *out = A830_FMT_A8_UNORM; return true;
        case A830_CB_FMT_R8_UNORM:               *out = A830_FMT_R8_UNORM; return true;
        case A830_CB_FMT_R8_SNORM:               *out = A830_FMT_R8_SNORM; return true;
        case A830_CB_FMT_R8_UINT:                *out = A830_FMT_R8_UINT; return true;
        case A830_CB_FMT_R8_SINT:                *out = A830_FMT_R8_SINT; return true;
        case A830_CB_FMT_R16_UNORM:              *out = A830_FMT_R16_UNORM; return true;
        case A830_CB_FMT_R16_SNORM:              *out = A830_FMT_R16_SNORM; return true;
        case A830_CB_FMT_R16_UINT:               *out = A830_FMT_R16_UINT; return true;
        case A830_CB_FMT_R16_SINT:               *out = A830_FMT_R16_SINT; return true;
        case A830_CB_FMT_R16_FLOAT:              *out = A830_FMT_R16_FLOAT; return true;
        case A830_CB_FMT_RG8_UNORM:              *out = A830_FMT_RG8_UNORM; return true;
        case A830_CB_FMT_RG8_SNORM:              *out = A830_FMT_RG8_SNORM; return true;
        case A830_CB_FMT_RG8_UINT:               *out = A830_FMT_RG8_UINT; return true;
        case A830_CB_FMT_RG8_SINT:               *out = A830_FMT_RG8_SINT; return true;
        case A830_CB_FMT_B5G6R5_UNORM:           *out = A830_FMT_B5G6R5_UNORM; return true;
        case A830_CB_FMT_A1BGR5_UNORM:           *out = A830_FMT_A1BGR5_UNORM; return true;
        case A830_CB_FMT_ABGR4_UNORM:            *out = A830_FMT_ABGR4_UNORM; return true;
        case A830_CB_FMT_BGR5A1_UNORM:           *out = A830_FMT_BGR5A1_UNORM; return true;
        case A830_CB_FMT_R32_UINT:               *out = A830_FMT_R32_UINT; return true;
        case A830_CB_FMT_R32_SINT:               *out = A830_FMT_R32_SINT; return true;
        case A830_CB_FMT_R32_FLOAT:              *out = A830_FMT_R32_FLOAT; return true;
        case A830_CB_FMT_RG16_UNORM:             *out = A830_FMT_RG16_UNORM; return true;
        case A830_CB_FMT_RG16_SNORM:             *out = A830_FMT_RG16_SNORM; return true;
        case A830_CB_FMT_RG16_UINT:              *out = A830_FMT_RG16_UINT; return true;
        case A830_CB_FMT_RG16_SINT:              *out = A830_FMT_RG16_SINT; return true;
        case A830_CB_FMT_RG16_FLOAT:             *out = A830_FMT_RG16_FLOAT; return true;
        case A830_CB_FMT_RGBA8_UNORM:            *out = A830_FMT_RGBA8_UNORM; return true;
        case A830_CB_FMT_RGBA8_UNORM_SRGB:       *out = A830_FMT_RGBA8_SRGB; return true;
        case A830_CB_FMT_RGBA8_SNORM:            *out = A830_FMT_RGBA8_SNORM; return true;
        case A830_CB_FMT_RGBA8_UINT:             *out = A830_FMT_RGBA8_UINT; return true;
        case A830_CB_FMT_RGBA8_SINT:             *out = A830_FMT_RGBA8_SINT; return true;
        case A830_CB_FMT_BGRA8_UNORM:            *out = A830_FMT_BGRA8_UNORM; return true;
        case A830_CB_FMT_BGRA8_UNORM_SRGB:       *out = A830_FMT_BGRA8_SRGB; return true;
        case A830_CB_FMT_RGB10A2_UNORM:          *out = A830_FMT_RGB10A2_UNORM; return true;
        case A830_CB_FMT_RGB10A2_UINT:           *out = A830_FMT_RGB10A2_UINT; return true;
        case A830_CB_FMT_RG11B10_FLOAT:          *out = A830_FMT_RG11B10_FLOAT; return true;
        case A830_CB_FMT_BGR10A2_UNORM:          *out = A830_FMT_BGR10A2_UNORM; return true;
        case A830_CB_FMT_RG32_UINT:              *out = A830_FMT_RG32_UINT; return true;
        case A830_CB_FMT_RG32_SINT:              *out = A830_FMT_RG32_SINT; return true;
        case A830_CB_FMT_RG32_FLOAT:             *out = A830_FMT_RG32_FLOAT; return true;
        case A830_CB_FMT_RGBA16_UNORM:           *out = A830_FMT_RGBA16_UNORM; return true;
        case A830_CB_FMT_RGBA16_SNORM:           *out = A830_FMT_RGBA16_SNORM; return true;
        case A830_CB_FMT_RGBA16_UINT:            *out = A830_FMT_RGBA16_UINT; return true;
        case A830_CB_FMT_RGBA16_SINT:            *out = A830_FMT_RGBA16_SINT; return true;
        case A830_CB_FMT_RGBA16_FLOAT:           *out = A830_FMT_RGBA16_FLOAT; return true;
        case A830_CB_FMT_RGBA32_UINT:            *out = A830_FMT_RGBA32_UINT; return true;
        case A830_CB_FMT_RGBA32_SINT:            *out = A830_FMT_RGBA32_SINT; return true;
        case A830_CB_FMT_RGBA32_FLOAT:           *out = A830_FMT_RGBA32_FLOAT; return true;
        case A830_CB_FMT_DEPTH16_UNORM:          *out = A830_FMT_DEPTH16_UNORM; return true;
        case A830_CB_FMT_DEPTH32_FLOAT:          *out = A830_FMT_DEPTH32_FLOAT; return true;
        case A830_CB_FMT_STENCIL8:               *out = A830_FMT_STENCIL8; return true;
        case A830_CB_FMT_DEPTH32_FLOAT_STENCIL8: *out = A830_FMT_DEPTH32_STENCIL8; return true;
        default:                                 return false;
    }
}

static bool a830BlitResolveB2tFormat(uint16_t a830Fmt, a830_pixel_format_t *outPf,
                                     uint32_t *outBw, uint32_t *outBh, uint32_t *outBlockBytes) {
    uint32_t bw = 1u, bh = 1u, bb = 0u;
    a830_pixel_format_t pf = A830_FMT_INVALID;
    switch (a830Fmt) {
        case A830_CB_FMT_BC1_RGBA:
        case A830_CB_FMT_BC1_RGBA_SRGB:
        case A830_CB_FMT_BC4_R_UNORM:
        case A830_CB_FMT_BC4_R_SNORM:
        case A830_CB_FMT_EAC_R11_UNORM:
        case A830_CB_FMT_EAC_R11_SNORM:
        case A830_CB_FMT_ETC2_RGB8:
        case A830_CB_FMT_ETC2_RGB8_SRGB:
        case A830_CB_FMT_ETC2_RGB8A1:
        case A830_CB_FMT_ETC2_RGB8A1_SRGB:
            bw = 4u; bh = 4u; bb = 8u; pf = A830_FMT_RG32_UINT; break;
        case A830_CB_FMT_BC2_RGBA:
        case A830_CB_FMT_BC2_RGBA_SRGB:
        case A830_CB_FMT_BC3_RGBA:
        case A830_CB_FMT_BC3_RGBA_SRGB:
        case A830_CB_FMT_BC5_RG_UNORM:
        case A830_CB_FMT_BC5_RG_SNORM:
        case A830_CB_FMT_BC6H_RGB_FLOAT:
        case A830_CB_FMT_BC6H_RGB_UFLOAT:
        case A830_CB_FMT_BC7_RGBA_UNORM:
        case A830_CB_FMT_BC7_RGBA_UNORM_SRGB:
        case A830_CB_FMT_EAC_RG11_UNORM:
        case A830_CB_FMT_EAC_RG11_SNORM:
        case A830_CB_FMT_EAC_RGBA8:
        case A830_CB_FMT_EAC_RGBA8_SRGB:
            bw = 4u; bh = 4u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_4X4_SRGB:   case A830_CB_FMT_ASTC_4X4_LDR:   case A830_CB_FMT_ASTC_4X4_HDR:
            bw = 4u; bh = 4u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_5X4_SRGB:   case A830_CB_FMT_ASTC_5X4_LDR:   case A830_CB_FMT_ASTC_5X4_HDR:
            bw = 5u; bh = 4u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_5X5_SRGB:   case A830_CB_FMT_ASTC_5X5_LDR:   case A830_CB_FMT_ASTC_5X5_HDR:
            bw = 5u; bh = 5u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_6X5_SRGB:   case A830_CB_FMT_ASTC_6X5_LDR:   case A830_CB_FMT_ASTC_6X5_HDR:
            bw = 6u; bh = 5u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_6X6_SRGB:   case A830_CB_FMT_ASTC_6X6_LDR:   case A830_CB_FMT_ASTC_6X6_HDR:
            bw = 6u; bh = 6u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_8X5_SRGB:   case A830_CB_FMT_ASTC_8X5_LDR:   case A830_CB_FMT_ASTC_8X5_HDR:
            bw = 8u; bh = 5u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_8X6_SRGB:   case A830_CB_FMT_ASTC_8X6_LDR:   case A830_CB_FMT_ASTC_8X6_HDR:
            bw = 8u; bh = 6u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_8X8_SRGB:   case A830_CB_FMT_ASTC_8X8_LDR:   case A830_CB_FMT_ASTC_8X8_HDR:
            bw = 8u; bh = 8u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_10X5_SRGB:  case A830_CB_FMT_ASTC_10X5_LDR:  case A830_CB_FMT_ASTC_10X5_HDR:
            bw = 10u; bh = 5u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_10X6_SRGB:  case A830_CB_FMT_ASTC_10X6_LDR:  case A830_CB_FMT_ASTC_10X6_HDR:
            bw = 10u; bh = 6u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_10X8_SRGB:  case A830_CB_FMT_ASTC_10X8_LDR:  case A830_CB_FMT_ASTC_10X8_HDR:
            bw = 10u; bh = 8u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_10X10_SRGB: case A830_CB_FMT_ASTC_10X10_LDR: case A830_CB_FMT_ASTC_10X10_HDR:
            bw = 10u; bh = 10u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_12X10_SRGB: case A830_CB_FMT_ASTC_12X10_LDR: case A830_CB_FMT_ASTC_12X10_HDR:
            bw = 12u; bh = 10u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_ASTC_12X12_SRGB: case A830_CB_FMT_ASTC_12X12_LDR: case A830_CB_FMT_ASTC_12X12_HDR:
            bw = 12u; bh = 12u; bb = 16u; pf = A830_FMT_RGBA32_UINT; break;
        case A830_CB_FMT_R8_UNORM_SRGB:
        case A830_CB_FMT_STENCIL8:
            bw = 1u; bh = 1u; bb = 1u; pf = A830_FMT_R8_UINT; break;
        case A830_CB_FMT_RG8_UNORM_SRGB:
        case A830_CB_FMT_B5G6R5_UNORM:
        case A830_CB_FMT_A1BGR5_UNORM:
        case A830_CB_FMT_ABGR4_UNORM:
        case A830_CB_FMT_BGR5A1_UNORM:
        case A830_CB_FMT_DEPTH16_UNORM:
            bw = 1u; bh = 1u; bb = 2u; pf = A830_FMT_R16_UINT; break;
        case A830_CB_FMT_RGBA8_UNORM_SRGB:
        case A830_CB_FMT_BGRA8_UNORM_SRGB:
        case A830_CB_FMT_RGB10A2_UNORM:
        case A830_CB_FMT_RGB10A2_UINT:
        case A830_CB_FMT_BGR10A2_UNORM:
        case A830_CB_FMT_RGB9E5_FLOAT:
        case A830_CB_FMT_RG11B10_FLOAT:
        case A830_CB_FMT_DEPTH32_FLOAT:
            bw = 1u; bh = 1u; bb = 4u; pf = A830_FMT_R32_UINT; break;
        default:
            return false;
    }
    *outPf = pf;
    *outBw = bw;
    *outBh = bh;
    *outBlockBytes = bb;
    return true;
}

static inline a830_pixel_format_t a830BlitAliasA2dFmt(a830_pixel_format_t fmt) {
    if (fmt == A830_FMT_DEPTH16_UNORM)  return A830_FMT_R16_UINT;
    if (fmt == A830_FMT_DEPTH32_FLOAT)  return A830_FMT_R32_UINT;
    if (fmt == A830_FMT_STENCIL8)       return A830_FMT_R8_UINT;
    if (fmt == A830_FMT_R8_SNORM)       return A830_FMT_R8_UNORM;
    if (fmt == A830_FMT_RG8_SNORM)      return A830_FMT_RG8_UNORM;
    if (fmt == A830_FMT_RGBA8_SNORM)    return A830_FMT_RGBA8_UNORM;
    if (fmt == A830_FMT_R16_SNORM)      return A830_FMT_R16_UNORM;
    if (fmt == A830_FMT_RG16_SNORM)     return A830_FMT_RG16_UNORM;
    if (fmt == A830_FMT_RGBA16_SNORM)   return A830_FMT_RGBA16_UNORM;
    return fmt;
}

static bool a830BlitPopulateUbwcFields(uint16_t a830Fmt, uint16_t layout, a830_surface_desc_t *surf) {
    if (layout != A830_LAYOUT_UBWC_4 || surf->bo->iova == 0ULL) return true;
    A830Ubwc4Layout ul{};
    const A830EmitStatus ust = a830_validate_ubwc4_surface(
        surf->bo->iova + surf->offset, surf->bo->size, (surf->bo->size != 0ULL) ? 1u : 0u,
        surf->width, surf->height, surf->stride_bytes, a830Fmt,
        surf->sample_count ? surf->sample_count : 1u,
        surf->mip_levels ? surf->mip_levels : 1u,
        surf->array_layers ? surf->array_layers : 1u, &ul);
    if (ust != A830_EMIT_OK) return false;
    surf->tiled                 = 1u;
    surf->ubwc                  = 1u;
    surf->stride_bytes          = ul.pixel_pitch;
    surf->ubwc_flag_pitch       = ul.flag_pitch;
    surf->ubwc_flag_array_pitch = ul.flag_layer_size;
    surf->ubwc_pixel_offset     = ul.pixel_offset;
    return true;
}

static BOOL a830BlitFlushCcuBeforeMe(A830DirectMetalCommandBuffer *cb) {
    if (!a830CmdBufDirectCcuColorDirty(cb) && !a830CmdBufDirectCcuDepthDirty(cb)) return YES;
    a830_pm4_stream_t *s = nullptr;
    if (!a830CmdBufEnsureDirectIb1(cb, 40u, &s)) return NO;
    if (a830_pm4_emit_gmem_sysmem_barrier(s, false,
            a830CmdBufDirectCcuColorDirty(cb), a830CmdBufDirectCcuDepthDirty(cb), false) != A830_OK) {
        return NO;
    }
    a830CmdBufCommitDirectIb1(cb);
    a830CmdBufDirectClearCcuDirty(cb);
    return YES;
}

static BOOL a830BlitFlushUcheBeforeA2d(A830DirectMetalCommandBuffer *cb) {
    if (!a830CmdBufDirectUcheDirty(cb)) return YES;
    a830_pm4_stream_t *s = nullptr;
    if (!a830CmdBufEnsureDirectIb1(cb, 24u, &s)) return NO;
    if (a830_pm4_emit_rb_to_tpl1_barrier(s, false, false, true, true) != A830_OK) return NO;
    a830CmdBufCommitDirectIb1(cb);
    a830CmdBufDirectClearUcheDirty(cb);
    return YES;
}

static BOOL a830BlitEmitDirtyRtBarrier(A830DirectMetalCommandBuffer *cb) {
    a830_pm4_stream_t *s = nullptr;
    if (!a830CmdBufEnsureDirectIb1(cb, 24u, &s)) return NO;
    const bool flushUche = a830CmdBufDirectUcheDirty(cb);
    if (a830_pm4_emit_rb_to_tpl1_barrier(s, true, a830CmdBufDirtyRtHasDepth(cb), flushUche, flushUche) != A830_OK) {
        return NO;
    }
    a830CmdBufCommitDirectIb1(cb);
    a830CmdBufDirectClearCcuDirty(cb);
    if (flushUche) a830CmdBufDirectClearUcheDirty(cb);
    [cb clearDirtyRts];
    return YES;
}

static BOOL a830BlitEmitMemCopyM2m(A830DirectMetalCommandBuffer *cb,
                                   uint64_t srcVa, uint64_t dstVa, uint64_t sizeBytes) {
    if (sizeBytes > 0ULL && !a830BlitFlushCcuBeforeMe(cb)) return NO;
    uint64_t copied = 0ULL;
    while (copied < sizeBytes) {
        a830_pm4_stream_t *s = nullptr;
        if (!a830CmdBufEnsureDirectIb1(cb, 12u, &s)) return NO;
        const bool is64 = (((srcVa + copied) & 7ULL) == 0ULL) &&
                          (((dstVa + copied) & 7ULL) == 0ULL) &&
                          ((sizeBytes - copied) >= 8ULL);
        const uint64_t step = is64 ? 8ULL : 4ULL;
        const uint64_t d = dstVa + copied;
        const uint64_t sv = srcVa + copied;
        const uint32_t pkt[5] = {
            (is64 ? (1u << 29u) : 0u) | ((copied == 0ULL) ? (1u << 30u) : 0u),
            static_cast<uint32_t>(d & 0xFFFFFFFFULL),
            static_cast<uint32_t>(d >> 32u),
            static_cast<uint32_t>(sv & 0xFFFFFFFFULL),
            static_cast<uint32_t>(sv >> 32u),
        };
        if (a830_pm4_emit_pkt7(s, PM4_A830_PKT_CP_MEM_TO_MEM, pkt, 5u) != A830_OK) return NO;
        a830CmdBufCommitDirectIb1(cb);
        a830CmdBufDirectMarkUcheDirty(cb);
        copied += step;
    }
    return YES;
}

static BOOL a830BlitEmitMemCopyDirect(A830DirectMetalCommandBuffer *cb,
                                      uint64_t srcVa, uint64_t dstVa, uint64_t sizeBytes) {
    if (srcVa == 0ULL || dstVa == 0ULL || (srcVa & 3ULL) != 0ULL ||
        (dstVa & 3ULL) != 0ULL || sizeBytes == 0ULL || (sizeBytes & 3ULL) != 0ULL) {
        return NO;
    }
    if (sizeBytes >= 64ULL && ((srcVa & 63ULL) == (dstVa & 63ULL))) {
        uint64_t curSrc = srcVa;
        uint64_t curDst = dstVa;
        uint64_t rem = sizeBytes;
        const uint64_t head = (64ULL - (curDst & 63ULL)) & 63ULL;
        if (head > 0ULL && head <= rem) {
            if (!a830BlitEmitMemCopyM2m(cb, curSrc, curDst, head)) return NO;
            curSrc += head; curDst += head; rem -= head;
        }
        if (rem >= 64ULL && !a830BlitFlushUcheBeforeA2d(cb)) return NO;
        while (rem >= 64ULL) {
            const uint32_t rowBytes = (rem >= 4096ULL) ? 4096u : static_cast<uint32_t>(rem & ~63ULL);
            const uint32_t height   = (rem >= 4096ULL) ? static_cast<uint32_t>(std::min<uint64_t>(rem / 4096ULL, 4096ULL)) : 1u;
            const uint32_t width    = rowBytes / 16u;
            const uint64_t chunk    = static_cast<uint64_t>(rowBytes) * static_cast<uint64_t>(height);
            a830_pm4_stream_t *s = nullptr;
            if (!a830CmdBufEnsureDirectIb1(cb, 112u, &s)) return NO;
            a830_bo_t sbo{}, dbo{};
            sbo.handle = 1ULL; sbo.iova = curSrc;
            dbo.handle = 2ULL; dbo.iova = curDst;
            a830_surface_desc_t ss{}, ds{};
            ss.bo = &sbo; ss.width = width; ss.height = height; ss.stride_bytes = rowBytes; ss.format = A830_FMT_RGBA32_UINT; ss.sample_count = 1u;
            ds.bo = &dbo; ds.width = width; ds.height = height; ds.stride_bytes = rowBytes; ds.format = A830_FMT_RGBA32_UINT; ds.sample_count = 1u;
            a830_rect_t r{0u, 0u, width, height};
            if (a830_pm4_emit_blit_2d_surfaces(s, &ss, &r, &ds, &r, false) != A830_OK) return NO;
            a830CmdBufCommitDirectIb1(cb);
            a830CmdBufDirectMarkCcuColorDirty(cb);
            curSrc += chunk; curDst += chunk; rem -= chunk;
        }
        return (rem > 0ULL) ? a830BlitEmitMemCopyM2m(cb, curSrc, curDst, rem) : YES;
    }
    return a830BlitEmitMemCopyM2m(cb, srcVa, dstVa, sizeBytes);
}

static BOOL a830BlitEmitMemFillDirect(A830DirectMetalCommandBuffer *cb,
                                      uint64_t dstVa, uint64_t sizeBytes, uint8_t value) {
    if (dstVa == 0ULL || (dstVa & 3ULL) != 0ULL || sizeBytes == 0ULL || (sizeBytes & 3ULL) != 0ULL) {
        return NO;
    }
    const uint32_t fillDw = static_cast<uint32_t>(value) * 0x01010101u;
    uint64_t curDst = dstVa;
    uint64_t rem = sizeBytes;
    if (rem >= 4096ULL) {
        const uint64_t head = (64ULL - (curDst & 63ULL)) & 63ULL;
        if (head > 0ULL && head <= rem) {
            if (!a830BlitFlushCcuBeforeMe(cb)) return NO;
            const uint32_t dwCnt = static_cast<uint32_t>(head / 4ULL);
            a830_pm4_stream_t *s = nullptr;
            if (!a830CmdBufEnsureDirectIb1(cb, 4u + dwCnt, &s)) return NO;
            uint32_t pkt[2 + 16]{};
            pkt[0] = static_cast<uint32_t>(curDst & 0xFFFFFFFFULL);
            pkt[1] = static_cast<uint32_t>(curDst >> 32u);
            for (uint32_t k = 0u; k < dwCnt; ++k) pkt[2u + k] = fillDw;
            if (a830_pm4_emit_pkt7(s, A830_CP_MEM_WRITE, pkt, 2u + dwCnt) != A830_OK) return NO;
            a830CmdBufCommitDirectIb1(cb);
            a830CmdBufDirectMarkUcheDirty(cb);
            curDst += head; rem -= head;
        }
        if (rem >= 4096ULL && !a830BlitFlushUcheBeforeA2d(cb)) return NO;
        const float ch = static_cast<float>(value) / 255.0f;
        const float rgba[4] = { ch, ch, ch, ch };
        while (rem >= 4096ULL) {
            const uint32_t rowBytes = 4096u;
            const uint32_t height   = static_cast<uint32_t>(std::min<uint64_t>(rem / rowBytes, 4096ULL));
            const uint64_t chunk    = static_cast<uint64_t>(rowBytes) * static_cast<uint64_t>(height);
            a830_pm4_stream_t *s = nullptr;
            if (!a830CmdBufEnsureDirectIb1(cb, 96u, &s)) return NO;
            a830_bo_t dbo{};
            dbo.handle = 1ULL; dbo.iova = curDst;
            a830_surface_desc_t surf{};
            surf.bo = &dbo; surf.width = rowBytes / 4u; surf.height = height;
            surf.stride_bytes = rowBytes; surf.format = A830_FMT_RGBA8_UNORM; surf.sample_count = 1u;
            a830_rect_t rect{0u, 0u, surf.width, surf.height};
            if (a830_pm4_emit_clear_2d(s, &surf, &rect, rgba) != A830_OK) return NO;
            a830CmdBufCommitDirectIb1(cb);
            a830CmdBufDirectMarkCcuColorDirty(cb);
            curDst += chunk; rem -= chunk;
        }
    }
    const uint64_t totalDw = rem / 4ULL;
    if (totalDw > 0ULL && !a830BlitFlushCcuBeforeMe(cb)) return NO;
    uint64_t written = 0ULL;
    uint32_t pkt[2 + 64]{};
    while (written < totalDw) {
        const uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(totalDw - written, 64ULL));
        a830_pm4_stream_t *s = nullptr;
        if (!a830CmdBufEnsureDirectIb1(cb, 4u + chunk, &s)) return NO;
        const uint64_t cur = curDst + written * 4ULL;
        pkt[0] = static_cast<uint32_t>(cur & 0xFFFFFFFFULL);
        pkt[1] = static_cast<uint32_t>(cur >> 32u);
        for (uint32_t k = 0u; k < chunk; ++k) pkt[2u + k] = fillDw;
        if (a830_pm4_emit_pkt7(s, A830_CP_MEM_WRITE, pkt, 2u + chunk) != A830_OK) return NO;
        a830CmdBufCommitDirectIb1(cb);
        a830CmdBufDirectMarkUcheDirty(cb);
        written += chunk;
    }
    return YES;
}

static BOOL a830BlitEmitBufTexDirect(A830DirectMetalCommandBuffer *cb,
                                     bool toTex,
                                     const A830BufferTextureCopyPayload &cp) {
    a830_pixel_format_t pf{};
    uint32_t b2tBw = 1u, b2tBh = 1u, b2tBlockBytes = 0u;
    if (!a830BlitMapNmFormat(cp.pixel_format, &pf) &&
        !a830BlitResolveB2tFormat(cp.pixel_format, &pf, &b2tBw, &b2tBh, &b2tBlockBytes)) {
        return NO;
    }
    pf = a830BlitAliasA2dFmt(pf);
    if ((cp.origin_x % b2tBw) != 0u || (cp.origin_y % b2tBh) != 0u) return NO;
    const uint32_t txOrigX = cp.origin_x / b2tBw;
    const uint32_t txOrigY = cp.origin_y / b2tBh;
    const uint32_t txCopyW = (cp.copy_width + b2tBw - 1u) / b2tBw;
    const uint32_t txCopyH = (cp.copy_height + b2tBh - 1u) / b2tBh;
    const uint32_t txTexW  = (cp.tex_width + b2tBw - 1u) / b2tBw;
    const uint32_t txTexH  = (cp.tex_height + b2tBh - 1u) / b2tBh;
    a830_format_info_t finfo{};
    if (a830_map_pixel_format(pf, &finfo) != A830_OK || finfo.bpp == 0u) return NO;
    const uint64_t cpp64 = static_cast<uint64_t>(finfo.bpp);
    const bool a2dAligned =
        ((cp.buf_va & 63ULL) == 0ULL) && ((cp.tex_va & 63ULL) == 0ULL) &&
        ((cp.buf_bytes_per_row & 63u) == 0u) && ((cp.tex_bytes_per_row & 63u) == 0u);
    const bool tex64bAligned =
        ((cp.tex_va | static_cast<uint64_t>(cp.tex_bytes_per_row)) & 63ULL) == 0ULL;
    const bool bufPixelAligned =
        ((cpp64 & (cpp64 - 1ULL)) == 0ULL) &&
        (((cp.buf_va | static_cast<uint64_t>(cp.buf_bytes_per_row)) & (cpp64 - 1ULL)) == 0ULL);

    if (!a2dAligned &&
        (cp.tex_layout == A830_LAYOUT_TILED_6_3 || cp.tex_layout == A830_LAYOUT_UBWC_4 ||
         (cp.tex_layout == A830_LAYOUT_LINEAR && tex64bAligned && bufPixelAligned))) {
        if (!tex64bAligned || !a830BlitFlushUcheBeforeA2d(cb)) return NO;
        const uint32_t isTiled = (cp.tex_layout == A830_LAYOUT_TILED_6_3 || cp.tex_layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
        for (uint32_t row = 0u; row < txCopyH; ++row) {
            const uint64_t rowVaBase = cp.buf_va + static_cast<uint64_t>(row) * cp.buf_bytes_per_row;
            const bool isLastRow = (row + 1u == txCopyH);
            uint32_t done = 0u;
            while (done < txCopyW) {
                const uint64_t va = rowVaBase + static_cast<uint64_t>(done) * cpp64;
                if ((va & (cpp64 - 1ULL)) != 0ULL) return NO;
                const uint64_t alignedVa = va & ~63ULL;
                const uint32_t x = static_cast<uint32_t>((va & 63ULL) / cpp64);
                const uint32_t texX = txOrigX + done;
                uint32_t segW = txCopyW - done;
                if (segW > 16384u - x) segW = 16384u - x;
                if (toTex) {
                    if (texX >= 16384u) return NO;
                    if (segW > 16384u - texX) segW = 16384u - texX;
                }
                if (segW == 0u) return NO;
                a830_pm4_stream_t *s = nullptr;
                if (!a830CmdBufEnsureDirectIb1(cb, 112u, &s)) return NO;
                const uint32_t bufPitch = static_cast<uint32_t>(((static_cast<uint64_t>(x + segW) * cpp64) + 63ULL) & ~63ULL);
                a830_bo_t rbbo{}, rtbo{};
                rbbo.handle = 1ULL; rbbo.iova = alignedVa;
                rtbo.handle = 2ULL; rtbo.iova = cp.tex_va; rtbo.size = cp.tex_size_bytes;
                a830_surface_desc_t rbs{}, rts{};
                rbs.bo = &rbbo; rbs.width = x + segW; rbs.height = 1u; rbs.stride_bytes = bufPitch; rbs.format = pf; rbs.sample_count = 1u;
                rts.bo = &rtbo; rts.width = txTexW; rts.height = txTexH; rts.stride_bytes = cp.tex_bytes_per_row; rts.format = pf; rts.sample_count = 1u; rts.tiled = isTiled;
                if (!a830BlitPopulateUbwcFields(cp.pixel_format, cp.tex_layout, &rts)) return NO;
                a830_rect_t rbr{x, 0u, segW, 1u};
                a830_rect_t rtr{texX, txOrigY + row, segW, 1u};
                const bool rowSync = (cp.tex_layout == A830_LAYOUT_UBWC_4) || (isLastRow && (done + segW == txCopyW));
                const a830_status_t st = toTex
                    ? a830_pm4_emit_blit_2d_surfaces_ex(s, &rbs, &rbr, &rts, &rtr, false, rowSync)
                    : a830_pm4_emit_blit_2d_surfaces_ex(s, &rts, &rtr, &rbs, &rbr, false, rowSync);
                if (st != A830_OK) return NO;
                a830CmdBufCommitDirectIb1(cb);
                done += segW;
            }
        }
        a830CmdBufDirectMarkCcuColorDirty(cb);
        return YES;
    }

    if (!a2dAligned && cp.tex_layout == A830_LAYOUT_LINEAR) {
        const uint64_t rowBytes = static_cast<uint64_t>(txCopyW) * finfo.bpp;
        const uint64_t texXOff  = static_cast<uint64_t>(txOrigX) * finfo.bpp;
        if (((rowBytes | cp.buf_va | cp.tex_va | texXOff | cp.buf_bytes_per_row | cp.tex_bytes_per_row) & 3ULL) != 0ULL) {
            return NO;
        }
        for (uint32_t row = 0u; row < txCopyH; ++row) {
            const uint64_t bRow = cp.buf_va + static_cast<uint64_t>(row) * cp.buf_bytes_per_row;
            const uint64_t tRow = cp.tex_va + static_cast<uint64_t>(txOrigY + row) * cp.tex_bytes_per_row + texXOff;
            if (!a830BlitEmitMemCopyDirect(cb, toTex ? bRow : tRow, toTex ? tRow : bRow, rowBytes)) return NO;
        }
        return YES;
    }

    if (!a830BlitFlushUcheBeforeA2d(cb)) return NO;
    a830_bo_t bbo{}, tbo{};
    bbo.handle = 1ULL; bbo.iova = cp.buf_va;
    tbo.handle = 2ULL; tbo.iova = cp.tex_va; tbo.size = cp.tex_size_bytes;
    a830_surface_desc_t bs{}, ts{};
    bs.bo = &bbo; bs.width = txCopyW; bs.height = txCopyH; bs.stride_bytes = cp.buf_bytes_per_row; bs.format = pf; bs.sample_count = 1u;
    ts.bo = &tbo; ts.width = txTexW; ts.height = txTexH; ts.stride_bytes = cp.tex_bytes_per_row; ts.format = pf; ts.sample_count = 1u;
    ts.tiled = (cp.tex_layout == A830_LAYOUT_TILED_6_3 || cp.tex_layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
    if (!a830BlitPopulateUbwcFields(cp.pixel_format, cp.tex_layout, &ts)) return NO;
    const bool texCanOffsetFold = (cp.tex_layout == A830_LAYOUT_LINEAR && !ts.tiled && ts.ubwc == 0u);
    uint32_t xDone = 0u;
    while (xDone < txCopyW) {
        const uint64_t segBufVa = cp.buf_va + static_cast<uint64_t>(xDone) * cpp64;
        const uint64_t alignedVa = segBufVa & ~63ULL;
        const uint32_t bufX = static_cast<uint32_t>((segBufVa & 63ULL) / cpp64);
        const uint32_t rawTexX = txOrigX + xDone;
        uint32_t texRectX = rawTexX;
        uint64_t texOffDelta = 0ULL;
        uint32_t segW = txCopyW - xDone;
        if (toTex) {
            if (rawTexX >= 16384u) {
                if (!texCanOffsetFold) return NO;
                const uint32_t foldPx = (cpp64 <= 4096ULL) ? (4096u / static_cast<uint32_t>(cpp64)) : 1u;
                const uint32_t foldedTexX = foldPx ? (rawTexX / foldPx) * foldPx : 0u;
                texOffDelta = static_cast<uint64_t>(foldedTexX) * cpp64;
                texRectX = rawTexX - foldedTexX;
            }
            if (texRectX >= 16384u) return NO;
            if (segW > 16384u - texRectX) segW = 16384u - texRectX;
        } else if (segW > 16384u - bufX) {
            segW = 16384u - bufX;
        }
        if (segW == 0u) return NO;
        a830_pm4_stream_t *s = nullptr;
        if (!a830CmdBufEnsureDirectIb1(cb, 112u, &s)) return NO;
        bbo.iova = alignedVa;
        bs.width = bufX + segW;
        a830_surface_desc_t tsSeg = ts;
        if (texOffDelta != 0ULL) {
            tsSeg.offset = ts.offset + texOffDelta;
            tsSeg.width  = texRectX + segW;
            tsSeg.height = txOrigY + txCopyH;
        }
        a830_rect_t br{bufX, 0u, segW, txCopyH};
        a830_rect_t tr{texRectX, txOrigY, segW, txCopyH};
        const a830_status_t st = toTex
            ? a830_pm4_emit_blit_2d_surfaces(s, &bs, &br, &tsSeg, &tr, false)
            : a830_pm4_emit_blit_2d_surfaces(s, &ts, &tr, &bs, &br, false);
        if (st != A830_OK) return NO;
        a830CmdBufCommitDirectIb1(cb);
        xDone += segW;
    }
    a830CmdBufDirectMarkCcuColorDirty(cb);
    return YES;
}

static BOOL a830BlitEmitTexCopyDirect(A830DirectMetalCommandBuffer *cb,
                                      uint64_t srcVa, uint64_t dstVa,
                                      uint32_t srcX, uint32_t srcY, uint32_t srcW, uint32_t srcH,
                                      uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH,
                                      uint32_t copyW, uint32_t copyH,
                                      uint32_t srcStride, uint32_t dstStride,
                                      uint16_t srcNmFmt, uint16_t dstNmFmt,
                                      uint16_t srcLayout, uint16_t dstLayout) {
    a830_pixel_format_t spf{}, dpf{};
    if (!a830BlitMapNmFormat(srcNmFmt, &spf) || !a830BlitMapNmFormat(dstNmFmt, &dpf)) return NO;
    spf = a830BlitAliasA2dFmt(spf);
    dpf = a830BlitAliasA2dFmt(dpf);
    if (!a830BlitFlushUcheBeforeA2d(cb)) return NO;
    a830_pm4_stream_t *s = nullptr;
    if (!a830CmdBufEnsureDirectIb1(cb, 112u, &s)) return NO;
    a830_bo_t sbo{}, dbo{};
    sbo.handle = 1ULL; sbo.iova = srcVa;
    dbo.handle = 2ULL; dbo.iova = dstVa;
    a830_surface_desc_t ss{}, ds{};
    ss.bo = &sbo; ss.width = srcW; ss.height = srcH; ss.stride_bytes = srcStride; ss.format = spf; ss.sample_count = 1u;
    ss.tiled = (srcLayout == A830_LAYOUT_TILED_6_3 || srcLayout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
    ds.bo = &dbo; ds.width = dstW; ds.height = dstH; ds.stride_bytes = dstStride; ds.format = dpf; ds.sample_count = 1u;
    ds.tiled = (dstLayout == A830_LAYOUT_TILED_6_3 || dstLayout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
    if (!a830BlitPopulateUbwcFields(srcNmFmt, srcLayout, &ss) ||
        !a830BlitPopulateUbwcFields(dstNmFmt, dstLayout, &ds)) {
        return NO;
    }
    a830_rect_t sr{srcX, srcY, copyW, copyH};
    a830_rect_t dr{dstX, dstY, copyW, dstH};
    if (a830_pm4_emit_blit_2d_surfaces_rot(s, &ss, &sr, &ds, &dr, false, true, A830_A2D_ROTATE_0) != A830_OK) {
        return NO;
    }
    a830CmdBufCommitDirectIb1(cb);
    a830CmdBufDirectMarkCcuColorDirty(cb);
    return YES;
}

static BOOL a830BlitEmitMipgenDirect(A830DirectMetalCommandBuffer *cb,
                                     const A830MipmapGenPayload &mp) {
    if (mp.layout != A830_LAYOUT_LINEAR || mp.mip_levels < 2u || mp.mip_levels > A830_MAX_MIP_LEVELS) {
        return NO;
    }
    a830_pixel_format_t pf{};
    if (!a830BlitMapNmFormat(mp.pixel_format, &pf)) return NO;
    A830LinearMipLayout ml{};
    if (a830_compute_linear_mip_layout_ex(
            mp.width0, mp.height0, mp.pixel_format, mp.mip_levels,
            mp.array_layers ? mp.array_layers : 1u, mp.pitch0, &ml) != A830_EMIT_OK) {
        return NO;
    }
    if (!a830BlitFlushUcheBeforeA2d(cb)) return NO;
    const uint32_t layers = mp.array_layers ? mp.array_layers : 1u;
    const uint64_t layerStride = mp.layer_size_bytes ? mp.layer_size_bytes : ml.layer_size_bytes;
    for (uint32_t layer = 0u; layer < layers; ++layer) {
        uint32_t sw = mp.width0;
        uint32_t sh = mp.height0;
        for (uint32_t lvl = 0u; lvl + 1u < mp.mip_levels; ++lvl) {
            const uint32_t dw = (sw > 1u) ? (sw >> 1u) : 1u;
            const uint32_t dh = (sh > 1u) ? (sh >> 1u) : 1u;
            a830_pm4_stream_t *s = nullptr;
            if (!a830CmdBufEnsureDirectIb1(cb, 128u, &s)) return NO;
            a830_bo_t sbo{}, dbo{};
            sbo.handle = 1ULL; sbo.iova = mp.base_va + layer * layerStride + ml.level_offset[lvl];
            dbo.handle = 2ULL; dbo.iova = mp.base_va + layer * layerStride + ml.level_offset[lvl + 1u];
            a830_surface_desc_t ss{}, ds{};
            ss.bo = &sbo; ss.width = sw; ss.height = sh; ss.stride_bytes = ml.level_pitch[lvl]; ss.format = pf; ss.sample_count = 1u;
            ds.bo = &dbo; ds.width = dw; ds.height = dh; ds.stride_bytes = ml.level_pitch[lvl + 1u]; ds.format = pf; ds.sample_count = 1u;
            a830_rect_t sr{0u, 0u, sw, sh};
            a830_rect_t dr{0u, 0u, dw, dh};
            if (a830_pm4_emit_blit_2d_surfaces(s, &ss, &sr, &ds, &dr, true) != A830_OK ||
                a830_pm4_emit_gmem_sysmem_barrier(s, false, true, false, true) != A830_OK) {
                return NO;
            }
            a830CmdBufCommitDirectIb1(cb);
            sw = dw; sh = dh;
        }
    }
    a830CmdBufDirectMarkCcuColorDirty(cb);
    return YES;
}

static void a830DbgLogBlitOp(const char *op, A830DirectMetalTexture *st, A830DirectMetalTexture *dt,
                             uint32_t sx, uint32_t sy, uint32_t w, uint32_t h,
                             uint32_t srcL, uint32_t dstL, uint32_t dx, uint32_t dy) {
    const A830DirectMetalTexture *ft = dt ? dt : st;
    const A830TextureBacking *fbk = ft ? ft->_backing : nil;
    const uint32_t sid = (fbk && fbk->_iosurface) ? IOSurfaceGetID(fbk->_iosurface) : 0u;
    if (ft && !a830DbgMatchFilter(static_cast<uint32_t>(ft->_width), static_cast<uint32_t>(ft->_height), sid)) return;
    auto info = [](A830DirectMetalTexture *t, uint32_t &fmt, uint32_t &tile, uint32_t &ubwc, uint32_t &wsid) {
        fmt = tile = ubwc = wsid = 0u;
        if (!t) return;
        fmt = static_cast<uint32_t>(t->_pixelFormat);
        tile = (t->_backing->_layout.tile_mode == A830_TILE_6_3) ? 1u : 0u;
        ubwc = t->_backing->_layout.ubwc ? 1u : 0u;
        wsid = t->_backing->_iosurface ? IOSurfaceGetID(t->_backing->_iosurface) : 0u;
    };
    uint32_t sf, stl, sub, ssid, df, dtl, dub, dsid;
    info(st, sf, stl, sub, ssid); info(dt, df, dtl, dub, dsid);
    a830LogDiag("[A830-BLIT] pid=%d op=%s src=%ux%u/f%u/t%u/u%u/s%u dst=%ux%u/f%u/t%u/u%u/s%u region=(%u,%u %ux%u) srcL=%u dstL=%u dst=(%u,%u)",
        static_cast<int>(getpid()), op,
        st ? (unsigned)st->_width : 0u, st ? (unsigned)st->_height : 0u, sf, stl, sub, ssid,
        dt ? (unsigned)dt->_width : 0u, dt ? (unsigned)dt->_height : 0u, df, dtl, dub, dsid,
        sx, sy, w, h, srcL, dstL, dx, dy);
}
#define A830_BLIT_TRACE(...) do { if (__builtin_expect(gA830TraceFilter.active || ((a830RuntimeCtrlFlags(a830QueueStat(a830CmdBufQueue(_cmdBuf))) & A830_CTRL_LOG_BLIT) != 0u), 0)) a830DbgLogBlitOp(__VA_ARGS__); } while (0)

@implementation A830DirectMetalBlitEncoder

+ (void)initialize {
    a830InitDebugConfig();
    if (self == [A830DirectMetalBlitEncoder class]) {
        attachProtocolIfPresent(self, "MTLBlitCommandEncoder");
        attachProtocolIfPresent(self, "MTLCommandEncoder");
    }
}

- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf {
    self = [super initWithCommandBuffer:reinterpret_cast<id<MTLCommandBuffer>>(cmdBuf)];
    if (!self) return nil;
    _cmdBuf = cmdBuf;
    return self;
}

- (id<MTLDevice>)device { return [_cmdBuf device]; }

- (void)flushPendingBatch {
    [_cmdBuf flushPendingBatch];
}

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    if (_ended || !buffer || range.length == 0) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buffer);
    [_cmdBuf retainResourceIfNeeded:b];
    const uint64_t va = [b a830Iova] + range.location;
    if ((va & 3ULL) == 0ULL && (range.length & 3u) == 0u) {
        if (!a830CmdBufFlushBatchBeforeDirectIb1(_cmdBuf) ||
            !a830BlitEmitMemFillDirect(_cmdBuf, va, range.length, value)) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal direct fillBuffer failed"];
            return;
        }
        a830CmdBufMarkGpuWrite(_cmdBuf);
    } else if ([b contents] && range.location + range.length <= [b length]) {
        std::memset(reinterpret_cast<uint8_t *>([b contents]) + range.location, value, range.length);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff
                  size:(NSUInteger)size {
    if (_ended || !src || !dst || size == 0) return;
    A830DirectMetalBuffer *sb = reinterpret_cast<A830DirectMetalBuffer *>(src);
    A830DirectMetalBuffer *db = reinterpret_cast<A830DirectMetalBuffer *>(dst);
    [_cmdBuf retainResourceIfNeeded:sb];
    [_cmdBuf retainResourceIfNeeded:db];
    const uint64_t sva = [sb a830Iova] + srcOff;
    const uint64_t dva = [db a830Iova] + dstOff;
    if ((sva & 3ULL) == 0ULL && (dva & 3ULL) == 0ULL && (size & 3u) == 0u) {
        if (!a830CmdBufFlushBatchBeforeDirectIb1(_cmdBuf) ||
            !a830BlitEmitMemCopyDirect(_cmdBuf, sva, dva, size)) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal direct copyBuffer failed"];
            return;
        }
        a830CmdBufMarkGpuWrite(_cmdBuf);
    } else if ([sb contents] && [db contents] && srcOff + size <= [sb length] && dstOff + size <= [db length]) {
        std::memcpy(reinterpret_cast<uint8_t *>([db contents]) + dstOff,
                    reinterpret_cast<const uint8_t *>([sb contents]) + srcOff, size);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
     sourceBytesPerRow:(NSUInteger)srcBpr sourceBytesPerImage:(NSUInteger)srcBpi
            sourceSize:(MTLSize)size
             toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice
      destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrig
               options:(MTLBlitOption)options {
    (void)srcBpi; (void)options;
    if (_ended || !src || !dst || size.width == 0 || size.height == 0) return;
    A830DirectMetalBuffer *sb = reinterpret_cast<A830DirectMetalBuffer *>(src);
    A830DirectMetalTexture *dt = reinterpret_cast<A830DirectMetalTexture *>(dst);
    A830TextureBacking *dbk = dt->_backing;
    const uint64_t dtBaseIova = [dt a830BaseIova];
    const uint64_t dtBaseSize = [dt a830BaseSize];
    if (dtBaseIova == 0ULL) return;
    const uint32_t lvlW = (dt->_width >> dstLevel) ? static_cast<uint32_t>(dt->_width >> dstLevel) : 1u;
    const uint32_t lvlH = (dt->_height >> dstLevel) ? static_cast<uint32_t>(dt->_height >> dstLevel) : 1u;
    const BOOL fullCover = (dstLevel == 0 && dstSlice == 0 && dstOrig.x == 0 && dstOrig.y == 0 &&
                            size.width == lvlW && size.height == lvlH &&
                            lvlW == dbk->_width && lvlH == dbk->_height);
    [dt a830PrepareWriteOnCommandBuffer:_cmdBuf
                          fullOverwrite:fullCover
                             canPromote:fullCover
                             loadAction:(fullCover ? MTLLoadActionDontCare : MTLLoadActionLoad)];
    [dt a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
    [_cmdBuf retainResourceIfNeeded:sb];
    [_cmdBuf retainResourceIfNeeded:dt];

    uint32_t texPitch = [dt a830BasePitch];
    const uint64_t texOff = [dt a830OffsetForLevel:dstLevel slice:dstSlice outPitch:&texPitch];

    uint64_t srcVa  = [sb a830Iova] + srcOff;
    uint32_t effBpr = static_cast<uint32_t>(srcBpr);
    const uint64_t texVa = dtBaseIova + texOff;
    const BOOL srcUnalignedForA2d = ((srcVa & 63ULL) != 0ULL) || ((effBpr & 63u) != 0u);
    const BOOL texAlignedForA2d   = ((texVa & 63ULL) == 0ULL) && ((texPitch & 63u) == 0u);
    // CPU staging reads sb->_bo.cpuPtr: ensure prior GPU work submitted on this queue (even from
    // earlier command buffers) has retired. Zero syscall / zero wait when the queue is idle.
    if (srcUnalignedForA2d && texAlignedForA2d && size.height > 1 &&
        !a830CmdBufHasGpuWrites(_cmdBuf) && sb->_bo.cpuPtr != nullptr && sb->_device != nil) {
        A830DirectMetalCommandQueue *cq = [a830CmdBufQueue(_cmdBuf) canonicalPrimaryQueue];
        const uint64_t lastF = [cq lastSubmittedFence];
        if (lastF > 0ULL) {
            const uint64_t doneF = __atomic_load_n(&a830QueueStat(cq)->done_fence, __ATOMIC_ACQUIRE);
            if (doneF < lastF) {
                [cq waitForFenceSeq:lastF scheduledOnly:NO];
            }
        }
        // Pack unaligned CPU-shared buffer uploads into a 64B-aligned pooled staging buffer
        // so the GPU executes ONE ~50-dw A2D blit instead of hundreds/thousands of 1px row blits
        // (eliminates both UBWC5 16x4 macroblock row-RMW races and monster multi-10k-dw IB1s).
        uint32_t bw = 1u, bh = 1u, bbytes = pixelFormatBytesPerPixel(dt->_pixelFormat);
        a830FormatBlock(dt->_pixelFormat, &bw, &bh, &bbytes);
        const uint64_t blkW     = (bw > 1u) ? ((size.width + bw - 1u) / bw) : size.width;
        const uint64_t blkH     = (bh > 1u) ? ((size.height + bh - 1u) / bh) : size.height;
        const uint64_t rowBytes = blkW * bbytes;
        const uint32_t stgBpr   = static_cast<uint32_t>((rowBytes + 63ULL) & ~63ULL);
        const uint64_t stgBytes = static_cast<uint64_t>(stgBpr) * blkH;
        const uint64_t needSrc  = (blkH > 0ULL)
            ? (srcOff + (blkH - 1ULL) * static_cast<uint64_t>(effBpr) + rowBytes)
            : srcOff;
        if (rowBytes > 0ULL && rowBytes <= effBpr && stgBytes > 0ULL &&
            stgBytes <= (64ULL * 1024ULL * 1024ULL) && needSrc <= sb->_length) {
            uint64_t stgIova = 0ULL;
            void *stgCpu = nullptr;
            A830DirectMetalBuffer *stg = nil;
            if (stgBytes <= 262144ULL) {
                stgIova = [a830CmdBufQueue(_cmdBuf) allocScratchSlab:static_cast<uint32_t>(stgBytes)
                                                  outCpuPtr:&stgCpu
                                                   zeroInit:NO
                                                  forCmdBuf:_cmdBuf];
            }
            if (!stgIova || !stgCpu) {
                stg = [[A830DirectMetalBuffer alloc]
                    initWithDevice:sb->_device conn:sb->_conn ctxHandle:sb->_ctxHandle
                            length:static_cast<NSUInteger>(stgBytes)
                           options:MTLResourceStorageModeShared zeroInit:NO];
                if (stg) {
                    stgIova = stg->_bo.iova;
                    stgCpu  = stg->_bo.cpuPtr;
                }
            }
            if (stgIova != 0ULL && stgCpu != nullptr) {
                const uint8_t *sp = reinterpret_cast<const uint8_t *>(sb->_bo.cpuPtr) + srcOff;
                uint8_t *dp = reinterpret_cast<uint8_t *>(stgCpu);
                for (uint64_t r = 0ULL; r < blkH; ++r) {
                    std::memcpy(dp + r * stgBpr, sp + r * effBpr, static_cast<size_t>(rowBytes));
                }
                __atomic_thread_fence(__ATOMIC_RELEASE);
                if (stg) [_cmdBuf retainResourceIfNeeded:stg];
                srcVa  = stgIova;
                effBpr = stgBpr;
            }
        }
    }

    A830BufferTextureCopyPayload cp{};
    cp.buf_va            = srcVa;
    cp.tex_va            = texVa;
    cp.tex_size_bytes    = (dtBaseSize > texOff) ? (dtBaseSize - texOff) : 0ULL;
    cp.buf_bytes_per_row = effBpr;
    cp.tex_bytes_per_row = texPitch;
    cp.tex_width         = lvlW;
    cp.tex_height        = lvlH;
    cp.origin_x          = static_cast<uint32_t>(dstOrig.x);
    cp.origin_y          = static_cast<uint32_t>(dstOrig.y);
    cp.copy_width        = static_cast<uint32_t>(size.width);
    cp.copy_height       = static_cast<uint32_t>(size.height);
    cp.pixel_format      = dt->_nmPixelFormat;
    cp.tex_layout        = [dt a830EffectiveLayout];
    A830_BLIT_TRACE("B2T", nil, dt, static_cast<uint32_t>(dstOrig.x), static_cast<uint32_t>(dstOrig.y), static_cast<uint32_t>(size.width), static_cast<uint32_t>(size.height), 0u, static_cast<uint32_t>(dstLevel), static_cast<uint32_t>(dstOrig.x), static_cast<uint32_t>(dstOrig.y));
    if (!a830CmdBufFlushBatchBeforeDirectIb1(_cmdBuf) ||
        !a830BlitEmitBufTexDirect(_cmdBuf, true, cp)) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal direct B2T blit failed"];
        return;
    }
    [_cmdBuf markDirtyRtIova:a830BackingBo(dbk).iova isDepth:NO];
    if ([dt a830IsGpuRotated]) {
        [dbk emitGpuRotateStoreOnCommandBuffer:_cmdBuf];
    }
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
     sourceBytesPerRow:(NSUInteger)srcBpr sourceBytesPerImage:(NSUInteger)srcBpi
            sourceSize:(MTLSize)size
             toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice
      destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrig {
    [self copyFromBuffer:src sourceOffset:srcOff sourceBytesPerRow:srcBpr sourceBytesPerImage:srcBpi
              sourceSize:size toTexture:dst destinationSlice:dstSlice destinationLevel:dstLevel
       destinationOrigin:dstOrig options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice
            sourceLevel:(NSUInteger)srcLevel sourceOrigin:(MTLOrigin)srcOrig sourceSize:(MTLSize)size
               toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff
 destinationBytesPerRow:(NSUInteger)dstBpr destinationBytesPerImage:(NSUInteger)dstBpi
                options:(MTLBlitOption)options {
    (void)dstBpi; (void)options;
    if (_ended || !src || !dst || size.width == 0 || size.height == 0) return;
    A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(src);
    A830DirectMetalBuffer *db = reinterpret_cast<A830DirectMetalBuffer *>(dst);
    A830TextureBacking *sbk = a830TexBacking(st);
    const uint64_t stBaseIova = [st a830BaseIova];
    const uint64_t stBaseSize = [st a830BaseSize];
    if (stBaseIova == 0ULL) return;
    [st a830PrepareGpuReadOnCommandBuffer:_cmdBuf];
    [_cmdBuf retainResourceIfNeeded:st];
    [_cmdBuf retainResourceIfNeeded:db];

    uint32_t texPitch = [st a830BasePitch];
    const uint64_t relOff = [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&texPitch];
    uint64_t texVa    = stBaseIova + relOff;
    uint64_t texSz    = (stBaseSize > relOff) ? (stBaseSize - relOff) : 0ULL;
    uint32_t lvlW     = (a830TexWidth(st) >> srcLevel) ? static_cast<uint32_t>(a830TexWidth(st) >> srcLevel) : 1u;
    uint32_t lvlH     = (a830TexHeight(st) >> srcLevel) ? static_cast<uint32_t>(a830TexHeight(st) >> srcLevel) : 1u;
    if (!a830CmdBufFlushBatchBeforeDirectIb1(_cmdBuf)) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal flush before T2B failed"];
        return;
    }
    if (([_cmdBuf isDirtyRtIova:a830BackingBo(sbk).iova] || [_cmdBuf isDirtyRtIova:texVa]) &&
        !a830BlitEmitDirtyRtBarrier(_cmdBuf)) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal T2B dirty-RT barrier failed"];
        return;
    }
    if ([st a830IsGpuRotated]) {
        // Inverse-rotate physical _physBo -> logical _bo, then read logical coordinates from _bo.
        [sbk emitGpuRotateLoadOnCommandBuffer:_cmdBuf];
        if (!a830CmdBufFlushBatchBeforeDirectIb1(_cmdBuf)) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal flush after T2B rotateLoad failed"];
            return;
        }
        texVa = [st a830BaseIova] + [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&texPitch];
    }

    A830BufferTextureCopyPayload cp{};
    cp.buf_va            = [db a830Iova] + dstOff;
    cp.tex_va            = texVa;
    cp.tex_size_bytes    = texSz;
    cp.buf_bytes_per_row = static_cast<uint32_t>(dstBpr);
    cp.tex_bytes_per_row = texPitch;
    cp.tex_width         = lvlW;
    cp.tex_height        = lvlH;
    cp.origin_x          = static_cast<uint32_t>(srcOrig.x);
    cp.origin_y          = static_cast<uint32_t>(srcOrig.y);
    cp.copy_width        = static_cast<uint32_t>(size.width);
    cp.copy_height       = static_cast<uint32_t>(size.height);
    cp.pixel_format      = st->_nmPixelFormat;
    cp.tex_layout        = [st a830EffectiveLayout];
    A830_BLIT_TRACE("T2B", st, nil, static_cast<uint32_t>(srcOrig.x), static_cast<uint32_t>(srcOrig.y), static_cast<uint32_t>(size.width), static_cast<uint32_t>(size.height), static_cast<uint32_t>(srcLevel), 0u, 0u, 0u);
    if (!a830BlitEmitBufTexDirect(_cmdBuf, false, cp)) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal direct T2B blit failed"];
        return;
    }
    a830CmdBufMarkGpuWrite(_cmdBuf);
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice
            sourceLevel:(NSUInteger)srcLevel sourceOrigin:(MTLOrigin)srcOrig sourceSize:(MTLSize)size
               toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff
 destinationBytesPerRow:(NSUInteger)dstBpr destinationBytesPerImage:(NSUInteger)dstBpi {
    [self copyFromTexture:src sourceSlice:srcSlice sourceLevel:srcLevel sourceOrigin:srcOrig sourceSize:size
                 toBuffer:dst destinationOffset:dstOff destinationBytesPerRow:dstBpr
 destinationBytesPerImage:dstBpi options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice
            sourceLevel:(NSUInteger)srcLevel sourceOrigin:(MTLOrigin)srcOrig sourceSize:(MTLSize)size
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice
       destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrig {
    if (_ended || !src || !dst || size.width == 0 || size.height == 0) return;
    A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(src);
    A830DirectMetalTexture *dt = reinterpret_cast<A830DirectMetalTexture *>(dst);
    A830TextureBacking *sbk = st->_backing;
    A830TextureBacking *dbk = dt->_backing;
    const uint64_t stBaseIova = [st a830BaseIova];
    const uint64_t dtBaseIova = [dt a830BaseIova];
    if (stBaseIova == 0ULL || dtBaseIova == 0ULL) return;
    const uint32_t dLvlW = (dt->_width >> dstLevel) ? static_cast<uint32_t>(dt->_width >> dstLevel) : 1u;
    const uint32_t dLvlH = (dt->_height >> dstLevel) ? static_cast<uint32_t>(dt->_height >> dstLevel) : 1u;
    const BOOL fullCover = (dstLevel == 0 && dstSlice == 0 && dstOrig.x == 0 && dstOrig.y == 0 &&
                            size.width == dLvlW && size.height == dLvlH &&
                            dLvlW == dbk->_width && dLvlH == dbk->_height);
    [st a830PrepareGpuReadOnCommandBuffer:_cmdBuf];
    [dt a830PrepareWriteOnCommandBuffer:_cmdBuf
                          fullOverwrite:fullCover
                             canPromote:fullCover
                             loadAction:(fullCover ? MTLLoadActionDontCare : MTLLoadActionLoad)];
    [dt a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
    [_cmdBuf retainResourceIfNeeded:st];
    [_cmdBuf retainResourceIfNeeded:dt];

    uint32_t sPitch = [st a830BasePitch];
    uint32_t dPitch = [dt a830BasePitch];
    uint64_t sBase = stBaseIova + [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&sPitch];
    const uint64_t dBase = dtBaseIova + [dt a830OffsetForLevel:dstLevel slice:dstSlice outPitch:&dPitch];
    uint16_t sLayout = [st a830EffectiveLayout];
    const uint16_t dLayout = [dt a830EffectiveLayout];
    uint32_t sLvlW = (st->_width >> srcLevel) ? static_cast<uint32_t>(st->_width >> srcLevel) : 1u;
    uint32_t sLvlH = (st->_height >> srcLevel) ? static_cast<uint32_t>(st->_height >> srcLevel) : 1u;
    if ([st a830IsGpuRotated]) {
        // Inverse-rotate physical _physBo -> logical _bo, then copy from logical _bo in logical coordinates.
        [sbk emitGpuRotateLoadOnCommandBuffer:_cmdBuf];
        sBase = [st a830BaseIova] + [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&sPitch];
    }

    const BOOL alignedForA2d = ((sBase & 63ULL) == 0ULL && (dBase & 63ULL) == 0ULL &&
                                (sPitch & 63u) == 0u && (dPitch & 63u) == 0u);
    const BOOL cbCleanForCpuCopy = a830CmdBufIsCleanForCpuCopy(_cmdBuf);
    if (alignedForA2d) {
        if (!a830CmdBufFlushBatchBeforeDirectIb1(_cmdBuf)) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal flush before T2T failed"];
            return;
        }
        if (([_cmdBuf isDirtyRtIova:a830BackingBo(sbk).iova] || [_cmdBuf isDirtyRtIova:sBase]) &&
            !a830BlitEmitDirtyRtBarrier(_cmdBuf)) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal T2T dirty-RT barrier failed"];
            return;
        }
    }

    A830_BLIT_TRACE("T2T", st, dt, static_cast<uint32_t>(srcOrig.x), static_cast<uint32_t>(srcOrig.y), static_cast<uint32_t>(size.width), static_cast<uint32_t>(size.height), static_cast<uint32_t>(srcLevel), static_cast<uint32_t>(dstLevel), static_cast<uint32_t>(dstOrig.x), static_cast<uint32_t>(dstOrig.y));
    if (alignedForA2d) {
        const bool isRect = (sLayout != A830_LAYOUT_LINEAR || dLayout != A830_LAYOUT_LINEAR ||
                             srcOrig.x != 0 || srcOrig.y != 0 || dstOrig.x != 0 || dstOrig.y != 0);
        if (!a830BlitEmitTexCopyDirect(_cmdBuf, sBase, dBase,
                                       isRect ? static_cast<uint32_t>(srcOrig.x) : 0u,
                                       isRect ? static_cast<uint32_t>(srcOrig.y) : 0u,
                                       isRect ? sLvlW : static_cast<uint32_t>(size.width),
                                       isRect ? sLvlH : static_cast<uint32_t>(size.height),
                                       isRect ? static_cast<uint32_t>(dstOrig.x) : 0u,
                                       isRect ? static_cast<uint32_t>(dstOrig.y) : 0u,
                                       isRect ? dLvlW : static_cast<uint32_t>(size.width),
                                       isRect ? dLvlH : static_cast<uint32_t>(size.height),
                                       static_cast<uint32_t>(size.width),
                                       static_cast<uint32_t>(size.height),
                                       sPitch, dPitch,
                                       st->_nmPixelFormat, dt->_nmPixelFormat,
                                       sLayout, dLayout)) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal direct T2T blit failed"];
            return;
        }
        [_cmdBuf markDirtyRtIova:a830BackingBo(dbk).iova isDepth:NO];
        if ([dt a830IsGpuRotated]) {
            [dbk emitGpuRotateStoreOnCommandBuffer:_cmdBuf];
        }
    } else if (sLayout == A830_LAYOUT_LINEAR && dLayout == A830_LAYOUT_LINEAR &&
               [st a830BaseCpuPtr] && [dt a830BaseCpuPtr] &&
               ![st a830IsGpuRotated] && ![dt a830IsGpuRotated] && cbCleanForCpuCopy) {
        // CPU linear memcpy fallback for sub-64B-aligned copy: wait for prior in-flight GPU work on
        // this queue to retire first (zero syscall when queue is already idle).
        A830DirectMetalCommandQueue *cq = [a830CmdBufQueue(_cmdBuf) canonicalPrimaryQueue];
        const uint64_t lastF = [cq lastSubmittedFence];
        if (lastF > 0ULL && __atomic_load_n(&a830QueueStat(cq)->done_fence, __ATOMIC_ACQUIRE) < lastF) {
            [cq waitForFenceSeq:lastF scheduledOnly:NO];
        }
        const uint32_t sbpp = pixelFormatBytesPerPixel(st->_pixelFormat);
        const uint32_t dbpp = pixelFormatBytesPerPixel(dt->_pixelFormat);
        const uint8_t *sp = reinterpret_cast<const uint8_t *>([st a830BaseCpuPtr]) +
                            [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&sPitch];
        uint8_t *dp = reinterpret_cast<uint8_t *>([dt a830BaseCpuPtr]) +
                      [dt a830OffsetForLevel:dstLevel slice:dstSlice outPitch:&dPitch];
        const size_t rowBytes = size.width * sbpp;
        for (NSUInteger y = 0; y < size.height; ++y) {
            std::memcpy(dp + (dstOrig.y + y) * dPitch + dstOrig.x * dbpp,
                        sp + (srcOrig.y + y) * sPitch + srcOrig.x * sbpp,
                        rowBytes);
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        [_cmdBuf noteBackingCpuWriteback:dbk];
    } else {
        // Never silently drop an unsupported unaligned T2T copy.
        a830LogDiagOnce("[A830DirectMetal] T2T copy FAIL-FAST unhandled: sBase=0x%llx dBase=0x%llx sPitch=%u dPitch=%u sLay=%u dLay=%u sFmt=%u dFmt=%u src=(%u,%u %ux%u) dst=(%u,%u %ux%u)",
            static_cast<unsigned long long>(sBase), static_cast<unsigned long long>(dBase), sPitch, dPitch,
            static_cast<unsigned>(sLayout), static_cast<unsigned>(dLayout),
            static_cast<unsigned>(st->_nmPixelFormat), static_cast<unsigned>(dt->_nmPixelFormat),
            static_cast<unsigned>(srcOrig.x), static_cast<unsigned>(srcOrig.y),
            static_cast<unsigned>(size.width), static_cast<unsigned>(size.height),
            static_cast<unsigned>(dstOrig.x), static_cast<unsigned>(dstOrig.y),
            static_cast<unsigned>(size.width), static_cast<unsigned>(size.height));
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInvalidResource
                             detail:@"A830DirectMetal unhandled unaligned T2T blit"];
    }
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice
            sourceLevel:(NSUInteger)srcLevel
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice
       destinationLevel:(NSUInteger)dstLevel
             sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount {
    if (_ended || !src || !dst || sliceCount == 0 || levelCount == 0) return;
    const NSUInteger srcW0 = src.width;
    const NSUInteger srcH0 = src.height;
    const NSUInteger dstW0 = dst.width;
    const NSUInteger dstH0 = dst.height;
    for (NSUInteger s = 0; s < sliceCount; ++s) {
        for (NSUInteger l = 0; l < levelCount; ++l) {
            const NSUInteger sLvl = srcLevel + l;
            const NSUInteger dLvl = dstLevel + l;
            const NSUInteger sw = (srcW0 >> sLvl) ? (srcW0 >> sLvl) : 1;
            const NSUInteger sh = (srcH0 >> sLvl) ? (srcH0 >> sLvl) : 1;
            const NSUInteger dw = (dstW0 >> dLvl) ? (dstW0 >> dLvl) : 1;
            const NSUInteger dh = (dstH0 >> dLvl) ? (dstH0 >> dLvl) : 1;
            const NSUInteger cw = (sw < dw) ? sw : dw;
            const NSUInteger ch = (sh < dh) ? sh : dh;
            [self copyFromTexture:src sourceSlice:(srcSlice + s) sourceLevel:sLvl
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(cw, ch, 1)
                        toTexture:dst destinationSlice:(dstSlice + s) destinationLevel:dLvl
                destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
    }
}

- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    if (_ended || !src || !dst) return;
    const NSUInteger sSlices = src.arrayLength * (src.textureType == MTLTextureTypeCube || src.textureType == MTLTextureTypeCubeArray ? 6 : 1);
    const NSUInteger dSlices = dst.arrayLength * (dst.textureType == MTLTextureTypeCube || dst.textureType == MTLTextureTypeCubeArray ? 6 : 1);
    const NSUInteger slices  = (sSlices < dSlices) ? sSlices : dSlices;
    const NSUInteger levels  = (src.mipmapLevelCount < dst.mipmapLevelCount) ? src.mipmapLevelCount : dst.mipmapLevelCount;
    [self copyFromTexture:src sourceSlice:0 sourceLevel:0
                toTexture:dst destinationSlice:0 destinationLevel:0
               sliceCount:(slices ? slices : 1) levelCount:(levels ? levels : 1)];
}

- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    if (_ended || !texture) return;
    A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(texture);
    A830TextureBacking *tbk = t->_backing;
    const uint64_t baseIova = [t a830BaseIova];
    if (t->_mipmapLevelCount < 2 || baseIova == 0ULL) return;
    uint16_t mipFmt = t->_nmPixelFormat;
    // Map sRGB/packed single-channel variants unsupported by A2D mipgen to their linear equivalent
    if (mipFmt == A830_CB_FMT_R8_UNORM_SRGB) mipFmt = A830_CB_FMT_R8_UNORM;
    else if (mipFmt == A830_CB_FMT_RG8_UNORM_SRGB) mipFmt = A830_CB_FMT_RG8_UNORM;
    else if (mipFmt >= A830_CB_FMT_BC1_RGBA && mipFmt <= A830_CB_FMT_BGRG422) return; // Cannot mipgen compressed/422
    else if (mipFmt == A830_CB_FMT_B5G6R5_UNORM || mipFmt == A830_CB_FMT_A1BGR5_UNORM ||
             mipFmt == A830_CB_FMT_ABGR4_UNORM || mipFmt == A830_CB_FMT_BGR5A1_UNORM ||
             mipFmt == A830_CB_FMT_RGB9E5_FLOAT) return;
    [_cmdBuf retainResourceIfNeeded:t];
    if (!a830CmdBufFlushBatchBeforeDirectIb1(_cmdBuf)) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal flush before mipgen failed"];
        return;
    }
    if ([_cmdBuf isDirtyRtIova:a830BackingBo(tbk).iova] &&
        !a830BlitEmitDirtyRtBarrier(_cmdBuf)) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal mipgen dirty-RT barrier failed"];
        return;
    }
    A830MipmapGenPayload mp{};
    mp.base_va          = baseIova;
    mp.total_size_bytes = [t a830BaseSize];
    mp.width0           = static_cast<uint32_t>(a830TexWidth(t));
    mp.height0          = static_cast<uint32_t>(a830TexHeight(t));
    mp.pitch0           = [t a830BasePitch];
    mp.layer_size_bytes = tbk->_hasMipLayout ? tbk->_mipLayout.layer_size_bytes : 0u;
    mp.pixel_format     = mipFmt;
    mp.layout           = A830_LAYOUT_LINEAR;
    mp.mip_levels       = static_cast<uint16_t>(t->_mipmapLevelCount);
    mp.array_layers     = static_cast<uint16_t>(t->_arrayLength ? t->_arrayLength : 1u);
    mp.pitchalign_shift = 6u;
    if (!a830BlitEmitMipgenDirect(_cmdBuf, mp)) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal direct mipgen failed"];
        return;
    }
    [_cmdBuf markDirtyRtIova:a830BackingBo(tbk).iova isDepth:NO];
}

- (BOOL)a830CompressLinearTexture:(id<MTLTexture>)src toUbwc5Texture:(id<MTLTexture>)dst {
    if (_ended || !src || !dst) return NO;
    [self flushPendingBatch];
    A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(src);
    A830DirectMetalTexture *dt = reinterpret_cast<A830DirectMetalTexture *>(dst);
    A830TextureBacking *dbk = dt->_backing;
    const uint64_t sIova = [st a830BaseIova];
    const uint64_t dIova = [dt a830BaseIova];
    const a830_surface_layout &dbkUbwc = dbk->_layout;
    if (!dbkUbwc.ubwc || !dbkUbwc.valid || sIova == 0ULL || dIova == 0ULL) {
        return NO;
    }
    auto slice = [a830CmdBufQueue(_cmdBuf) allocIbSlice:128u forCmdBuf:_cmdBuf];
    if (!slice.valid()) return NO;
    a830::pm4::Pm4Writer w(slice.cpuPtr, slice.capacityDwords);
    if (!a830::gen8::emitA830A2dLinearToUbwc5(
            w,
            sIova,
            [st a830BasePitch],
            dIova,
            dbkUbwc,
            static_cast<uint32_t>(dt->_width),
            static_cast<uint32_t>(dt->_height))) {
        return NO;
    }
    A830RecordedIb rec{};
    rec.ib1Iova   = slice.iova;
    rec.ib1Dwords = w.dwordsWritten();
    [_cmdBuf appendIb:rec];
    [_cmdBuf retainResourceIfNeeded:st];
    [_cmdBuf retainResourceIfNeeded:dt];
    return YES;
}

- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level { (void)tex; (void)slice; (void)level; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level { (void)tex; (void)slice; (void)level; }
- (void)synchronizeResource:(id<MTLResource>)res { (void)res; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
- (void)synchronizeTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level { (void)tex; (void)slice; (void)level; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range { (void)buffer; (void)range; }
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)sourceRange
                      destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)destinationIndex {
    (void)source; (void)sourceRange; (void)destination; (void)destinationIndex;
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range { (void)icb; (void)range; }
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier {
    (void)sampleBuffer; (void)sampleIndex; (void)barrier;
}
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer inRange:(NSRange)range
      destinationBuffer:(id<MTLBuffer>)destinationBuffer destinationOffset:(NSUInteger)destinationOffset {
    (void)sampleBuffer; (void)range; (void)destinationBuffer; (void)destinationOffset;
}
- (void)getTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)mipLevel
                           slice:(NSUInteger)slice resetCounters:(BOOL)resetCounters
                  countersBuffer:(id<MTLBuffer>)countersBuffer countersBufferOffset:(NSUInteger)countersBufferOffset {
    (void)texture; (void)region; (void)mipLevel; (void)slice; (void)resetCounters; (void)countersBuffer; (void)countersBufferOffset;
}
- (void)resetTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)mipLevel slice:(NSUInteger)slice {
    (void)texture; (void)region; (void)mipLevel; (void)slice;
}
- (void)updateFence:(id<MTLFence>)fence { (void)fence; }
- (void)waitForFence:(id<MTLFence>)fence { (void)fence; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    // Coalesce with subsequent render/blit passes in this command buffer; flushed at -commit.
    [super endEncoding];
}

@end
