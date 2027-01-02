// SPDX-License-Identifier: MIT
//
// a830_mtl_bridge.hpp -- Pure inline/POD Apple Metal -> Adreno 830v2 mappings.
// Split out of a830_pm4_batch_builder.hpp so 1-Pass Direct-to-IB encoders and
// pipeline compilers never depend on pm4_a830_cabi.h or A830Pm4BatchBuilder.
#pragma once

#include "../../a830_format_table.hpp"
#include "a830_pm4/command_batch.h"
#include "a830_pm4/resource_contract.h"

#include <cstdint>

namespace a830::pm4 {

// Map Apple Metal MTLPixelFormat (numeric values from Metal/MTLPixelFormat.h)
// to A830PixelFormat via the single compile-time A830FormatDesc capability table.
inline constexpr uint16_t mtlPixelFormatToNm(uint32_t mtlFmt) {
    return lookupA830Format(mtlFmt).nmFormat;
}

inline uint32_t mtlPrimTypeToNm(uint32_t mtlPrim) {
    // MTLPrimitiveType: Point=0, Line=1, LineStrip=2, Triangle=3, TriangleStrip=4
    switch (mtlPrim) {
    case 0:  return A830_CB_PRIM_POINT_LIST;
    case 1:  return A830_CB_PRIM_LINE_LIST;
    case 2:  return A830_CB_PRIM_LINE_STRIP;
    case 3:  return A830_CB_PRIM_TRIANGLE_LIST;
    case 4:  return A830_CB_PRIM_TRIANGLE_STRIP;
    default: return A830_CB_PRIM_TRIANGLE_LIST;
    }
}

inline uint32_t mtlBlendFactorToNm(uint32_t f) {
    return (f <= A830_CB_BLEND_ONE_MINUS_SRC1_ALPHA) ? f : A830_CB_BLEND_ONE;
}

inline uint32_t mtlBlendOpToNm(uint32_t op) {
    return (op <= A830_CB_BLEND_OP_MAX) ? op : A830_CB_BLEND_OP_ADD;
}

inline uint32_t mtlCompareFuncToNm(uint32_t fn) {
    return (fn <= A830_CB_COMPARE_ALWAYS) ? fn : A830_CB_COMPARE_ALWAYS;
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
    case 1:  return A830_VTX_FMT_UCHAR2;
    case 2:  return A830_VTX_FMT_UCHAR3;
    case 3:  return A830_VTX_FMT_UCHAR4;
    case 4:  return A830_VTX_FMT_CHAR2;
    case 5:  return A830_VTX_FMT_CHAR3;
    case 6:  return A830_VTX_FMT_CHAR4;
    case 7:  return A830_VTX_FMT_UCHAR2_NORM;
    case 8:  return A830_VTX_FMT_UCHAR3_NORM;
    case 9:  return A830_VTX_FMT_UCHAR4_NORM;
    case 10: return A830_VTX_FMT_CHAR2_NORM;
    case 11: return A830_VTX_FMT_CHAR3_NORM;
    case 12: return A830_VTX_FMT_CHAR4_NORM;
    case 13: return A830_VTX_FMT_USHORT2;
    case 14: return A830_VTX_FMT_USHORT3;
    case 15: return A830_VTX_FMT_USHORT4;
    case 16: return A830_VTX_FMT_SHORT2;
    case 17: return A830_VTX_FMT_SHORT3;
    case 18: return A830_VTX_FMT_SHORT4;
    case 19: return A830_VTX_FMT_USHORT2_NORM;
    case 20: return A830_VTX_FMT_USHORT3_NORM;
    case 21: return A830_VTX_FMT_USHORT4_NORM;
    case 22: return A830_VTX_FMT_SHORT2_NORM;
    case 23: return A830_VTX_FMT_SHORT3_NORM;
    case 24: return A830_VTX_FMT_SHORT4_NORM;
    case 25: return A830_VTX_FMT_HALF2;
    case 26: return A830_VTX_FMT_HALF3;
    case 27: return A830_VTX_FMT_HALF4;
    case 28: return A830_VTX_FMT_FLOAT;
    case 29: return A830_VTX_FMT_FLOAT2;
    case 30: return A830_VTX_FMT_FLOAT3;
    case 31: return A830_VTX_FMT_FLOAT4;
    case 32: return A830_VTX_FMT_INT;
    case 33: return A830_VTX_FMT_INT2;
    case 34: return A830_VTX_FMT_INT3;
    case 35: return A830_VTX_FMT_INT4;
    case 36: return A830_VTX_FMT_UINT;
    case 37: return A830_VTX_FMT_UINT2;
    case 38: return A830_VTX_FMT_UINT3;
    case 39: return A830_VTX_FMT_UINT4;
    case 40: return A830_VTX_FMT_INT1010102_NORM;
    case 41: return A830_VTX_FMT_UINT1010102_NORM;
    case 42: return A830_VTX_FMT_UCHAR4_NORM_BGRA;
    case 45: return A830_VTX_FMT_UCHAR;
    case 46: return A830_VTX_FMT_CHAR;
    case 47: return A830_VTX_FMT_UCHAR_NORM;
    case 48: return A830_VTX_FMT_CHAR_NORM;
    case 49: return A830_VTX_FMT_USHORT;
    case 50: return A830_VTX_FMT_SHORT;
    case 51: return A830_VTX_FMT_USHORT_NORM;
    case 52: return A830_VTX_FMT_SHORT_NORM;
    case 53: return A830_VTX_FMT_HALF;
    default: return A830_VTX_FMT_NONE;
    }
}

// Complete 664-byte A830_CMD_BIND_RENDER_PIPELINE payload quartet for pm4-a830.
struct A830RenderPipelineBundle {
    A830RenderPipelinePayload           pl{};
    A830RenderPipelineMrtExtPayload     mrt{};
    A830RenderPipelineLinkageExtPayload link{};
    A830RenderPipelineExt2Payload       ext2{};
};

} // namespace a830::pm4
