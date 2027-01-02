// SPDX-License-Identifier: MIT
//
// a830_pm4_batch_builder.hpp -- Pure C++20 Zero-Rust CommandBatch Builder
// for Adreno 830v2 (0x44050001 / Gen8) (zero compiler dependencies).
//
// Replaces the external Rust `metal-plan` / `native-metal-v2-ffi` layer with
// direct, zero-copy C++20 POD encoding into `a830_pm4_emit_records_inprocess_borrowed()`
// and straight into `A830DirectService`'s 0-syscall SPSC ring!
#pragma once

#include "a830_format_table.hpp"
#include "a830_pm4/command_batch.h"
#include "a830_pm4/resource_contract.h"
#include "a830_pm4/descriptors_a830.h"
#include "a830_pm4/gmem_a830.h"
#include "a830_pm4/pm4_a830_cabi.h"

#include <cstdint>
#include <cstring>
#include <vector>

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


// Pure C++20 A830CommandBatch builder (zero Rust, zero CRC overhead in-process)
class A830Pm4BatchBuilder {
public:
    void reset(uint64_t asGen = 1ULL, uint64_t batchId = 1ULL, bool allowGmem = true) {
        asGen_     = asGen;
        batchId_   = batchId;
        batchFlags_ = allowGmem ? A830_BATCH_FLAG_ALLOW_GMEM_BINNING : 0u;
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
    const A830CommandRecord *commandsData() const { return commands_.empty() ? nullptr : commands_.data(); }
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
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BLIT_CLEAR_TEXTURE;
        rec.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT;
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
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BARRIER;
        rec.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT |
                             A830_CMD_FLAG_REQUIRES_CACHE_FLUSH |
                             A830_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        rec.pass_id        = 0u;
        rec.inline_args[0] = static_cast<uint64_t>(A830_CB_STAGE_COLOR_OUTPUT) |
                             (includeDepth ? static_cast<uint64_t>(A830_CB_STAGE_DEPTH_STENCIL) : 0ULL);
        rec.inline_args[1] = static_cast<uint64_t>(A830_CB_STAGE_FRAGMENT | A830_CB_STAGE_VERTEX | A830_CB_STAGE_COMPUTE);
        rec.inline_args[2] = 1u; /* texture hint */
        commands_.push_back(rec);
    }

    // O(1) pre-pass barrier marker: sets flags on the target BEGIN_PASS record in place
    // (zero vector insert / O(N) memmove). Encoder emits the equivalent barrier at pass start.
    void insertPrePassRbToTpl1Barrier(size_t beforeIndex, bool includeDepth = false) {
        if (beforeIndex < commands_.size() && commands_[beforeIndex].opcode == A830_CMD_BEGIN_PASS) {
            commands_[beforeIndex].inline_args[2] |=
                A830_BEGIN_PASS_FLAG_PREPASS_RB_TO_TPL1 |
                (includeDepth ? static_cast<uint64_t>(A830_BEGIN_PASS_FLAG_PREPASS_RB_TO_TPL1_DEPTH) : 0ULL);
        }
    }

    void beginRenderPass(const A830RenderPassBeginPayload &rp, uint64_t beginFlags = 0ULL) {
        beginRenderPass(rp, nullptr, 0u, nullptr, beginFlags);
    }

    void beginRenderPass(const A830RenderPassBeginPayload &rp,
                         const A830RenderPassAttachmentDesc *resolves,
                         uint32_t resolveCount,
                         const A830RenderPassAttachmentDesc *sepStencil = nullptr,
                         uint64_t beginFlags = 0ULL) {
        ++passId_;
        inPass_ = true;
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BEGIN_PASS;
        rec.flags          = A830_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        rec.pass_id        = passId_;
        rec.payload_offset = appendPayload(&rp, sizeof(rp));
        uint32_t totalPl   = static_cast<uint32_t>(sizeof(rp));
        if (resolves && resolveCount > 0u) {
            appendPayload(resolves, sizeof(A830RenderPassAttachmentDesc) * resolveCount);
            totalPl += static_cast<uint32_t>(sizeof(A830RenderPassAttachmentDesc) * resolveCount);
        }
        sepStencilPayloadOff_ = UINT32_MAX;
        if (sepStencil && (rp.depth_stencil.flags & A830_ATT_FLAG_HAS_SEPARATE_STENCIL) != 0u) {
            sepStencilPayloadOff_ = appendPayload(sepStencil, sizeof(A830RenderPassAttachmentDesc));
            totalPl += static_cast<uint32_t>(sizeof(A830RenderPassAttachmentDesc));
        }
        rec.payload_bytes  = totalPl;
        rec.inline_args[2] = beginFlags;
        rpPayloadOff_      = rec.payload_offset;
        commands_.push_back(rec);
    }

    void updateRenderPassBegin(const A830RenderPassBeginPayload &rp) {
        if (rpPayloadOff_ != UINT32_MAX && rpPayloadOff_ + sizeof(rp) <= payload_.size()) {
            std::memcpy(payload_.data() + rpPayloadOff_, &rp, sizeof(rp));
        }
    }

    void updateRenderPassSepStencil(const A830RenderPassAttachmentDesc &ss) {
        if (sepStencilPayloadOff_ != UINT32_MAX && sepStencilPayloadOff_ + sizeof(ss) <= payload_.size()) {
            std::memcpy(payload_.data() + sepStencilPayloadOff_, &ss, sizeof(ss));
        }
    }

    void endRenderPass() {
        if (!inPass_) return;
        A830CommandRecord rec{};
        rec.opcode  = A830_CMD_END_PASS;
        rec.flags   = A830_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.pass_id = passId_;
        commands_.push_back(rec);
        inPass_ = false;
    }

    void bindRenderPipeline(const A830RenderPipelineBundle &b,
                            uint64_t sdsVa = 0ULL,
                            uint32_t sdsDwords = 0u) {
        constexpr size_t kTotal = sizeof(A830RenderPipelinePayload) +
                                  sizeof(A830RenderPipelineMrtExtPayload) +
                                  sizeof(A830RenderPipelineLinkageExtPayload) +
                                  sizeof(A830RenderPipelineExt2Payload);
        const uint32_t baseOff = reserveAlignedPayload(kTotal);
        uint8_t *dst = payload_.data() + baseOff;
        size_t off = 0u;
        std::memcpy(dst + off, &b.pl,   sizeof(b.pl));   off += sizeof(b.pl);
        std::memcpy(dst + off, &b.mrt,  sizeof(b.mrt));  off += sizeof(b.mrt);
        std::memcpy(dst + off, &b.link, sizeof(b.link)); off += sizeof(b.link);
        std::memcpy(dst + off, &b.ext2, sizeof(b.ext2)); off += sizeof(b.ext2);

        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BIND_RENDER_PIPELINE;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.payload_offset = baseOff;
        rec.payload_bytes  = static_cast<uint32_t>(off);
        rec.inline_args[2] = sdsVa;
        rec.inline_args[3] = static_cast<uint64_t>(sdsDwords & 0xFFFFu);
        commands_.push_back(rec);
    }

    void setViewportScissor(const A830ViewportScissorPayload &vp) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_SET_VIEWPORT_SCISSOR;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.payload_offset = appendPayload(&vp, sizeof(vp));
        rec.payload_bytes  = sizeof(vp);
        commands_.push_back(rec);
    }

    void setVertexBuffers(const A830VertexInputPayload &vi) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_SET_VERTEX_BUFFERS;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.payload_offset = appendPayload(&vi, sizeof(vi));
        rec.payload_bytes  = sizeof(vi);
        commands_.push_back(rec);
    }

    void setDepthStencilState(const A830DepthStencilPayload &ds) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_SET_DEPTH_STENCIL_STATE;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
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
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_SET_BLEND_COLOR;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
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
        uint64_t flags = A830_DEPTH_BIAS_FLAG_HAS_CULL_STATE |
                         (static_cast<uint64_t>(cullMode & A830_DEPTH_BIAS_CULL_MASK) << A830_DEPTH_BIAS_CULL_SHIFT) |
                         (frontCw ? static_cast<uint64_t>(A830_DEPTH_BIAS_FLAG_FRONT_CW) : 0ULL);
        if (applyBiasAndClip) {
            if (depthBias != 0.0f || slopeScale != 0.0f) flags |= A830_DEPTH_BIAS_FLAG_POLY_OFFSET_EN;
            flags |= A830_DEPTH_BIAS_FLAG_APPLY_CLIP_MODE;
            if (vpXformDisable) flags |= A830_DEPTH_BIAS_FLAG_VP_XFORM_DISABLE;
        }
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_SET_DEPTH_BIAS;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = static_cast<uint64_t>(biasU) | (static_cast<uint64_t>(slopeU) << 32u);
        rec.inline_args[1] = static_cast<uint64_t>(clampU) | (static_cast<uint64_t>(depthClamp ? 1u : 0u) << 32u);
        rec.inline_args[2] = flags;
        commands_.push_back(rec);
    }

    void blitFillBuffer(uint64_t dstVa, uint64_t sizeBytes, uint8_t value) {
        const uint32_t fillDw = static_cast<uint32_t>(value) * 0x01010101u;
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BLIT_FILL_BUFFER;
        rec.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.inline_args[0] = dstVa;
        rec.inline_args[1] = sizeBytes;
        rec.inline_args[2] = fillDw;
        commands_.push_back(rec);
    }

    void blitCopyBuffer(uint64_t srcVa, uint64_t dstVa, uint64_t sizeBytes) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BLIT_COPY_BUFFER;
        rec.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.inline_args[0] = srcVa;
        rec.inline_args[1] = dstVa;
        rec.inline_args[2] = sizeBytes;
        commands_.push_back(rec);
    }

    void blitCopyTexture(uint64_t srcVa, uint64_t dstVa,
                         uint32_t width, uint32_t height,
                         uint32_t srcStride, uint32_t dstStride,
                         uint16_t srcFmt, uint16_t dstFmt,
                         uint16_t srcLayout = A830_LAYOUT_LINEAR,
                         uint16_t dstLayout = A830_LAYOUT_LINEAR) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BLIT_COPY_TEXTURE;
        rec.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT;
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
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BLIT_COPY_TEXTURE;
        rec.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT;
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

    // Generic hardware A2D 2D copy with rotation/flip (a6xx_rotation: 0=0, 1=90CW, 2=180, 3=270CW, 4=HFLIP, 5=VFLIP).
    // Supports transposed source/dest rectangles (e.g. 2622x1206 <-> 1206x2622).
    void blitCopyTextureRotated(uint64_t srcVa, uint64_t dstVa,
                                uint32_t srcX, uint32_t srcY, uint32_t srcW, uint32_t srcH,
                                uint32_t srcCopyW, uint32_t srcCopyH,
                                uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH,
                                uint32_t dstCopyW, uint32_t dstCopyH,
                                uint32_t srcStride, uint32_t dstStride,
                                uint16_t srcFmt, uint16_t dstFmt,
                                uint16_t srcLayout, uint16_t dstLayout,
                                uint32_t a2dRotate) {
        const uint32_t rectExt[11] = {
            srcX, srcY, srcW, srcH,
            dstX, dstY, dstW, dstH,
            dstCopyW, dstCopyH, a2dRotate
        };
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BLIT_COPY_TEXTURE;
        rec.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.inline_args[0] = srcVa;
        rec.inline_args[1] = dstVa;
        rec.inline_args[2] = static_cast<uint64_t>(srcCopyW) | (static_cast<uint64_t>(srcCopyH) << 32u);
        rec.inline_args[3] = static_cast<uint64_t>(srcStride) | (static_cast<uint64_t>(dstStride) << 32u);
        rec.inline_args[4] = static_cast<uint64_t>(srcFmt) |
                             (static_cast<uint64_t>(dstFmt) << 16u) |
                             (static_cast<uint64_t>(srcLayout) << 32u) |
                             (static_cast<uint64_t>(dstLayout) << 48u);
        rec.payload_offset = appendPayload(rectExt, sizeof(rectExt));
        rec.payload_bytes  = sizeof(rectExt);
        commands_.push_back(rec);
    }

    void blitCopyBufferToTexture(const A830BufferTextureCopyPayload &p) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BLIT_COPY_BUFFER_TO_TEXTURE;
        rec.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.payload_offset = appendPayload(&p, sizeof(p));
        rec.payload_bytes  = sizeof(p);
        commands_.push_back(rec);
    }

    void blitCopyTextureToBuffer(const A830BufferTextureCopyPayload &p) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BLIT_COPY_TEXTURE_TO_BUFFER;
        rec.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.payload_offset = appendPayload(&p, sizeof(p));
        rec.payload_bytes  = sizeof(p);
        commands_.push_back(rec);
    }

    void blitGenerateMipmaps(const A830MipmapGenPayload &p) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BLIT_GENERATE_MIPMAPS;
        rec.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.payload_offset = appendPayload(&p, sizeof(p));
        rec.payload_bytes  = sizeof(p);
        commands_.push_back(rec);
    }

    void setGraphicsBindless(uint32_t slot, uint64_t descTableIova, bool hasUcheWrite = false) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_SET_GRAPHICS_BINDLESS;
        rec.flags          = (inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u) |
                             (hasUcheWrite ? A830_CMD_FLAG_REQUIRES_CACHE_FLUSH : 0u);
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

        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_SET_GRAPHICS_CONSTANTS;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = stage;
        rec.inline_args[1] = dstVec4Off;
        rec.payload_offset = baseOff;
        rec.payload_bytes  = static_cast<uint32_t>(padBytes);
        commands_.push_back(rec);
    }

    void setShaderUbo(uint32_t stage, uint32_t uboIdx, uint64_t va, uint64_t sizeBytes) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_SET_SHADER_UBO;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = stage;
        rec.inline_args[1] = uboIdx;
        rec.inline_args[2] = va;
        rec.inline_args[3] = sizeBytes;
        commands_.push_back(rec);
    }

    void drawPrimitives(uint32_t primType, uint32_t vertexStart, uint32_t vertexCount,
                        uint32_t instanceCount = 1u, uint32_t baseInstance = 0u) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_DRAW_PRIMITIVES;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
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
                               int32_t baseVertex = 0, uint32_t baseInstance = 0u,
                               uint32_t primRestartFlags = 0u,
                               uint32_t primRestartIndex = 0u) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_DRAW_INDEXED_PRIMITIVES;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = indexIova;
        rec.inline_args[1] = static_cast<uint64_t>(primType) |
                             (static_cast<uint64_t>(indexType) << 32);
        rec.inline_args[2] = static_cast<uint64_t>(indexCount) |
                             (static_cast<uint64_t>(instanceCount) << 32);
        rec.inline_args[3] = static_cast<uint64_t>(static_cast<uint32_t>(baseVertex)) |
                             (static_cast<uint64_t>(baseInstance) << 32);
        rec.inline_args[4] = indexBufBytes;
        if (primRestartFlags != 0u) {
            const uint32_t prWords[2] = { primRestartFlags, primRestartIndex };
            rec.payload_offset = appendPayload(prWords, sizeof(prWords));
            rec.payload_bytes  = sizeof(prWords);
        }
        commands_.push_back(rec);
    }

    void drawPrimitivesIndirect(uint64_t indirectIova, uint32_t primType,
                                uint32_t drawCount = 1u, uint32_t stride = 16u) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_DRAW_PRIMITIVES_INDIRECT;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = indirectIova;
        rec.inline_args[1] = static_cast<uint64_t>(primType) |
                             (static_cast<uint64_t>(drawCount) << 32);
        rec.inline_args[2] = stride;
        commands_.push_back(rec);
    }

    void drawIndexedPrimitivesIndirect(uint64_t indexIova, uint64_t indexBufBytes,
                                       uint64_t indirectIova, uint32_t primType,
                                       uint32_t indexType, uint32_t drawCount = 1u,
                                       uint32_t stride = 20u,
                                       uint32_t primRestartFlags = 0u,
                                       uint32_t primRestartIndex = 0u) {
        const uint64_t elemBytes = (indexType == A830_INDEX_TYPE_UINT32) ? 4ULL : 2ULL;
        const uint64_t maxIdx64  = indexBufBytes / elemBytes;
        const uint32_t maxIdx    = (maxIdx64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : static_cast<uint32_t>(maxIdx64);
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = indexIova;
        rec.inline_args[1] = indirectIova;
        rec.inline_args[2] = static_cast<uint64_t>(primType) |
                             (static_cast<uint64_t>(indexType) << 32);
        rec.inline_args[3] = static_cast<uint64_t>(maxIdx) |
                             (static_cast<uint64_t>(drawCount) << 32);
        rec.inline_args[4] = stride;
        if (primRestartFlags != 0u) {
            const uint32_t prWords[2] = { primRestartFlags, primRestartIndex };
            rec.payload_offset = appendPayload(prWords, sizeof(prWords));
            rec.payload_bytes  = sizeof(prWords);
        }
        commands_.push_back(rec);
    }

    void barrier(uint32_t mask = 0xFu) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BARRIER;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : A830_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.pass_id        = passId_;
        rec.inline_args[0] = mask;
        commands_.push_back(rec);
    }

    void barrierScoped(uint64_t srcStages, uint64_t dstStages, uint32_t resHints) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_BARRIER;
        rec.flags          = (inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : A830_CMD_FLAG_SAFE_SPLIT_POINT) |
                             A830_CMD_FLAG_REQUIRES_CACHE_FLUSH | A830_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        rec.pass_id        = passId_;
        rec.inline_args[0] = srcStages;
        rec.inline_args[1] = dstStages;
        rec.inline_args[2] = resHints;
        commands_.push_back(rec);
    }

    void writeTimestamp(uint64_t dstVa) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_WRITE_TIMESTAMP;
        rec.flags          = inPass_ ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
        rec.pass_id        = passId_;
        rec.inline_args[0] = dstVa;
        commands_.push_back(rec);
    }

    void signalFence(uint64_t eventIova, uint64_t value) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_SIGNAL_FENCE;
        rec.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.pass_id        = passId_;
        rec.inline_args[0] = eventIova;
        rec.inline_args[1] = value;
        commands_.push_back(rec);
    }

    void waitFence(uint64_t eventIova, uint64_t value) {
        A830CommandRecord rec{};
        rec.opcode         = A830_CMD_WAIT_FENCE;
        rec.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT;
        rec.pass_id        = passId_;
        rec.inline_args[0] = eventIova;
        rec.inline_args[1] = value;
        commands_.push_back(rec);
    }

    void appendRawCommand(const A830CommandRecord &rec) {
        commands_.push_back(rec);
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
        const size_t cur = payload_.size();
        const size_t alignedOff = (cur + 7u) & ~size_t(7u);
        if (alignedOff > cur) {
            payload_.resize(alignedOff, 0u);
        }
        if (bytes > 0u) {
            const auto *p = static_cast<const uint8_t *>(src);
            payload_.insert(payload_.end(), p, p + bytes);
        }
        return static_cast<uint32_t>(alignedOff);
    }

    uint64_t                     asGen_        = 1ULL;
    uint64_t                     batchId_      = 1ULL;
    uint32_t                     batchFlags_   = A830_BATCH_FLAG_ALLOW_GMEM_BINNING;
    uint32_t                     passId_       = 0u;
    bool                         inPass_       = false;
    uint32_t                     rpPayloadOff_         = UINT32_MAX;
    uint32_t                     sepStencilPayloadOff_ = UINT32_MAX;
    std::vector<A830CommandRecord> commands_;
    std::vector<uint8_t>         payload_;
};

// Patch all A830Pm4Ib2Patch records inside an emitted IB1 word buffer after uploading
// `res.ib2_words` to `ib2BaseIova`.
// Note: `p.ib1_word_offset` is segment-local (0-based within `p.segment_index`).
inline void patchPm4Ib2Addresses(uint32_t *ib1Words,
                                 uint32_t ib1WordCount,
                                 const A830Pm4Ib2Patch *patches,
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
