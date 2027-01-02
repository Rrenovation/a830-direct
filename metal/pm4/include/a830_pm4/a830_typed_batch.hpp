// SPDX-License-Identifier: MIT
//
// a830_typed_batch.hpp -- Zero-copy in-process Typed Command Batch for Adreno 830v2 (Gen8).
//
// Eliminates A830Pm4BatchBuilder byte-stream serialization/deserialization round-trips on the
// hot in-process Metal -> PM4 path while preserving:
//   - Cross-pass fusion (single preamble + SYSMEM Turbo)
//   - Zero-copy PSO binding (raw const A830RenderPipelineBundle* pointer, no 664B quartet copy)
//   - Zero-copy immutable shader constants (raw const uint32_t* pointer)
//   - In-place O(1) render-pass mutation (renderPassMut) and direct pass.drawCount
//   - Steady-state zero-alloc queue-pool reuse (clear()/reset() keep std::vector capacity)
//   - Cold-path lossless serialization back to A830Pm4BatchBuilder for A830CB02 dumps
//
// Pure C++20, zero ObjC, zero exceptions/RTTI.
#pragma once

#include "../../a830_pm4_batch_builder.hpp"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

namespace a830::pm4 {

enum class A830TypedOp : uint8_t {
    Nop = 0,
    BeginPass,
    EndPass,
    BindRenderPipeline,
    SetViewportScissor,
    SetVertexBuffers,
    SetDepthStencilState,
    SetBlendColor,
    SetDepthBias,
    SetGraphicsBindless,
    SetGraphicsConstantsRef,
    SetGraphicsConstantsCopy,
    SetGraphicsConstantsIndirect,
    SetShaderUbo,
    DrawPrimitives,
    DrawIndexedPrimitives,
    DrawPrimitivesIndirect,
    DrawIndexedPrimitivesIndirect,
    Barrier,
    BlitFillBuffer,
    BlitCopyBuffer,
    BlitClearTexture,
    BlitCopyTexture,
    BlitCopyBufferToTexture,
    BlitCopyTextureToBuffer,
    BlitGenerateMipmaps,
    WriteTimestamp,
    WaitFence,
    SignalFence,
    PresentScanout,
};

enum A830TypedCmdFlags : uint8_t {
    A830_TYPED_FLAG_NONE             = 0u,
    A830_TYPED_FLAG_IN_PASS          = 1u << 0,
    A830_TYPED_FLAG_SAFE_SPLIT       = 1u << 1,
    A830_TYPED_FLAG_CACHE_FLUSH      = 1u << 2, // Also hasUcheWrite on SetGraphicsBindless
    A830_TYPED_FLAG_CACHE_INVALIDATE = 1u << 3,
    A830_TYPED_FLAG_HAS_PRIM_RESTART = 1u << 4,
};

struct A830TypedRenderPass {
    A830RenderPassBeginPayload   rp{};
    A830RenderPassAttachmentDesc resolves[8]{};
    A830RenderPassAttachmentDesc sepStencil{};
    uint64_t                     beginFlags    = 0ULL;
    uint32_t                     resolveCount  = 0u;
    uint32_t                     hasSepStencil = 0u;
    uint32_t                     beginCmdIdx   = 0u;
    uint32_t                     endCmdIdx     = UINT32_MAX;
    uint32_t                     drawCount     = 0u;
};

struct A830TypedClearTex {
    uint64_t dstVa;
    uint32_t width;
    uint32_t height;
    uint32_t strideBytes;
    uint16_t nmFormat;
    uint16_t layout;
    uint32_t rgbaBits[4];
};

struct A830TypedTexCopy {
    uint64_t srcVa;
    uint64_t dstVa;
    uint32_t copyW;     // srcCopyW when extKind == 2
    uint32_t copyH;     // srcCopyH when extKind == 2
    uint32_t srcStride;
    uint32_t dstStride;
    uint16_t srcFmt;
    uint16_t dstFmt;
    uint16_t srcLayout;
    uint16_t dstLayout;
    uint32_t extKind;   // 0=full, 1=rect(8 u32), 2=rotated(11 u32)
    uint32_t srcX;
    uint32_t srcY;
    uint32_t srcW;
    uint32_t srcH;
    uint32_t dstX;
    uint32_t dstY;
    uint32_t dstW;
    uint32_t dstH;
    uint32_t dstCopyW;
    uint32_t dstCopyH;
    uint32_t a2dRotate;
};

struct A830TypedPrimRestart {
    uint32_t flags;
    uint32_t index;
};

struct A830TypedCmd {
    A830TypedOp op;
    uint8_t     flags;
    uint16_t    aux0;
    uint16_t    aux1;
    uint16_t    aux2;
    union {
        struct { uint32_t passIdx; } pass;
        struct { uint32_t index; } idx;
        struct {
            const A830RenderPipelineBundle *bundle;
            uint64_t                        sdsIova;
            uint32_t                        sdsDwords;
        } pipe;
        struct {
            const uint32_t *words;
            uint32_t        dstVec4Off;
            uint32_t        wordCount;
        } constRef;
        struct {
            uint32_t offsetWords;
            uint32_t dstVec4Off;
            uint32_t wordCount;
        } constCopy;
        struct {
            uint64_t srcVa;
            uint32_t dstVec4Off;
            uint32_t numVec4s;
        } constInd;
        struct {
            uint64_t descTableIova;
        } bindless;
        struct {
            uint64_t va;
            uint64_t sizeBytes;
        } ubo;
        struct {
            float r, g, b, a;
        } blend;
        struct {
            float    bias;
            float    slope;
            float    clamp;
            uint32_t dbFlags;
            uint32_t clipClamp;
        } depthBias;
        struct {
            uint32_t vertexStart;
            uint32_t vertexCount;
            uint32_t instanceCount;
            uint32_t baseInstance;
        } draw;
        struct {
            uint64_t indexIova;
            uint64_t indexBufBytes;
            uint32_t indexCount;
            uint32_t instanceCount;
            int32_t  baseVertex;
            uint32_t baseInstance;
        } drawIdx;
        struct {
            uint64_t indirectIova;
            uint32_t drawCount;
            uint32_t stride;
        } drawInd;
        struct {
            uint64_t indexIova;
            uint64_t indirectIova;
            uint32_t maxIndices;
            uint32_t drawCount;
            uint32_t stride;
        } drawIdxInd;
        struct {
            uint64_t srcStages;
            uint64_t dstStages;
            uint32_t resHints;
            uint32_t passId;
        } barrier;
        struct {
            uint64_t dstVa;
            uint64_t sizeBytes;
            uint32_t fillDw;
        } fillBuf;
        struct {
            uint64_t srcVa;
            uint64_t dstVa;
            uint64_t sizeBytes;
        } copyBuf;
        struct {
            uint64_t iova;
            uint64_t value;
        } fence;
    } u;
};
static_assert(sizeof(A830TypedCmd) == 40u, "A830TypedCmd must stay compact at 40 bytes");

class A830TypedBatch {
public:
    void clear() {
        passIdSeq_     = 0u;
        activePassIdx_ = UINT32_MAX;
        hasLastDs_     = false;
        lastDs_        = A830DepthStencilPayload{};
        cmds_.clear();
        passes_.clear();
        viewports_.clear();
        vertexInputs_.clear();
        depthStencils_.clear();
        texClears_.clear();
        texCopies_.clear();
        bufTexCopies_.clear();
        mipGens_.clear();
        primRestarts_.clear();
        constWords_.clear();
    }

    void reset(uint64_t asGen = 1ULL, uint64_t batchId = 1ULL, bool allowGmem = true) {
        asGen_      = asGen;
        batchId_    = batchId;
        batchFlags_ = allowGmem ? A830_BATCH_FLAG_ALLOW_GMEM_BINNING : 0u;
        clear();
        if (cmds_.capacity() < 128u) cmds_.reserve(128u);
        if (passes_.capacity() < 8u) passes_.reserve(8u);
        if (viewports_.capacity() < 16u) viewports_.reserve(16u);
        if (depthStencils_.capacity() < 16u) depthStencils_.reserve(16u);
        if (vertexInputs_.capacity() < 16u) vertexInputs_.reserve(16u);
    }

    bool empty() const { return cmds_.empty(); }
    bool withinPoolCap() const noexcept {
        return cmds_.capacity() <= 4096u &&
               passes_.capacity() <= 128u &&
               constWords_.capacity() <= 16384u &&
               viewports_.capacity() <= 512u &&
               vertexInputs_.capacity() <= 512u &&
               depthStencils_.capacity() <= 512u &&
               texClears_.capacity() <= 256u &&
               texCopies_.capacity() <= 256u &&
               bufTexCopies_.capacity() <= 256u &&
               mipGens_.capacity() <= 256u &&
               primRestarts_.capacity() <= 256u;
    }
    size_t commandCount() const { return cmds_.size(); }
    const A830TypedCmd *commandsData() const { return cmds_.data(); }
    const A830TypedCmd &command(uint32_t i) const { return cmds_[i]; }
    size_t passCount() const { return passes_.size(); }
    const A830TypedRenderPass &renderPass(uint32_t passIdx) const { return passes_[passIdx]; }
    A830TypedRenderPass &renderPassMut(uint32_t passIdx) { return passes_[passIdx]; }
    uint32_t activePassIndex() const { return activePassIdx_; }
    bool inPass() const { return activePassIdx_ != UINT32_MAX; }

    const A830ViewportScissorPayload &viewport(uint32_t i) const { return viewports_[i]; }
    const A830VertexInputPayload &vertexInput(uint32_t i) const { return vertexInputs_[i]; }
    const A830DepthStencilPayload &depthStencil(uint32_t i) const { return depthStencils_[i]; }
    const A830TypedClearTex &texClear(uint32_t i) const { return texClears_[i]; }
    const A830TypedTexCopy &texCopy(uint32_t i) const { return texCopies_[i]; }
    const A830BufferTextureCopyPayload &bufTexCopy(uint32_t i) const { return bufTexCopies_[i]; }
    const A830MipmapGenPayload &mipGen(uint32_t i) const { return mipGens_[i]; }
    const A830TypedPrimRestart &primRestart(uint32_t i) const { return primRestarts_[i]; }
    const uint32_t *constWordsData(uint32_t off) const { return constWords_.data() + off; }

    uint32_t batchFlags() const { return batchFlags_; }
    uint64_t asGen() const { return asGen_; }
    uint64_t batchId() const { return batchId_; }

    void nop() {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::Nop;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmds_.push_back(cmd);
    }

    uint32_t beginRenderPass(const A830RenderPassBeginPayload &rp, uint64_t beginFlags = 0ULL) {
        return beginRenderPass(rp, nullptr, 0u, nullptr, beginFlags);
    }

    uint32_t beginRenderPass(const A830RenderPassBeginPayload &rp,
                             const A830RenderPassAttachmentDesc *resolves,
                             uint32_t resolveCount,
                             const A830RenderPassAttachmentDesc *sepStencil = nullptr,
                             uint64_t beginFlags = 0ULL) {
        ++passIdSeq_;
        const uint32_t passIdx = static_cast<uint32_t>(passes_.size());
        A830TypedRenderPass p{};
        p.rp = rp;
        p.beginFlags = beginFlags;
        if (resolves && resolveCount > 0u) {
            const uint32_t rc = (resolveCount <= 8u) ? resolveCount : 8u;
            std::memcpy(p.resolves, resolves, static_cast<size_t>(rc) * sizeof(A830RenderPassAttachmentDesc));
            p.resolveCount = rc;
        }
        if (sepStencil && (rp.depth_stencil.flags & A830_ATT_FLAG_HAS_SEPARATE_STENCIL) != 0u) {
            p.sepStencil = *sepStencil;
            p.hasSepStencil = 1u;
        }
        p.beginCmdIdx = static_cast<uint32_t>(cmds_.size());
        p.endCmdIdx = UINT32_MAX;
        p.drawCount = 0u;
        passes_.push_back(p);

        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::BeginPass;
        cmd.flags = A830_TYPED_FLAG_IN_PASS;
        cmd.u.pass.passIdx = passIdx;
        cmds_.push_back(cmd);
        activePassIdx_ = passIdx;
        return passIdx;
    }

    void endRenderPass(uint32_t passIdx) {
#if defined(A830_PM4_HOST_TEST)
        assert(passIdx < passes_.size());
#endif
        passes_[passIdx].endCmdIdx = static_cast<uint32_t>(cmds_.size());
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::EndPass;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.pass.passIdx = passIdx;
        cmds_.push_back(cmd);
        activePassIdx_ = UINT32_MAX;
    }

    void endRenderPass() {
        if (activePassIdx_ == UINT32_MAX) return;
        endRenderPass(activePassIdx_);
    }

    // O(1) pre-pass barrier marker targeting either a pass index or BeginPass command index.
    void insertPrePassRbToTpl1BarrierForPass(uint32_t passIdx, bool includeDepth = false) {
        if (passIdx < passes_.size()) {
            passes_[passIdx].beginFlags |=
                A830_BEGIN_PASS_FLAG_PREPASS_RB_TO_TPL1 |
                (includeDepth ? static_cast<uint64_t>(A830_BEGIN_PASS_FLAG_PREPASS_RB_TO_TPL1_DEPTH) : 0ULL);
        }
    }

    void insertPrePassRbToTpl1Barrier(size_t beforeCmdIndex, bool includeDepth = false) {
        if (beforeCmdIndex < cmds_.size() && cmds_[beforeCmdIndex].op == A830TypedOp::BeginPass) {
            insertPrePassRbToTpl1BarrierForPass(cmds_[beforeCmdIndex].u.pass.passIdx, includeDepth);
        }
    }

    // Zero-copy PSO bind: stores pointer to caller-owned A830RenderPipelineBundle (must remain
    // live until emit completes).
    void bindRenderPipeline(const A830RenderPipelineBundle *bundle,
                            uint64_t sdsIova = 0ULL,
                            uint32_t sdsDwords = 0u) {
#if defined(A830_PM4_HOST_TEST)
        assert(bundle != nullptr);
#endif
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::BindRenderPipeline;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.u.pipe.bundle = bundle;
        cmd.u.pipe.sdsIova = sdsIova;
        cmd.u.pipe.sdsDwords = sdsDwords;
        cmds_.push_back(cmd);
    }

    void setViewportScissor(const A830ViewportScissorPayload &vp) {
        const uint32_t idx = static_cast<uint32_t>(viewports_.size());
        viewports_.push_back(vp);
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::SetViewportScissor;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.u.idx.index = idx;
        cmds_.push_back(cmd);
    }

    void setVertexBuffers(const A830VertexInputPayload &vi) {
        const uint32_t idx = static_cast<uint32_t>(vertexInputs_.size());
        vertexInputs_.push_back(vi);
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::SetVertexBuffers;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.u.idx.index = idx;
        cmds_.push_back(cmd);
    }

    void setDepthStencilState(const A830DepthStencilPayload &ds) {
        lastDs_ = ds;
        hasLastDs_ = true;
        const uint32_t idx = static_cast<uint32_t>(depthStencils_.size());
        depthStencils_.push_back(ds);
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::SetDepthStencilState;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.u.idx.index = idx;
        cmds_.push_back(cmd);
    }

    void setStencilRef(uint32_t frontRef, uint32_t backRef) {
        A830DepthStencilPayload ds = hasLastDs_ ? lastDs_ : []() {
            A830DepthStencilPayload def{};
            def.depth_compare_func = A830_CB_COMPARE_ALWAYS;
            def.stencil_front_word = packNmStencilWord(A830_CB_COMPARE_ALWAYS, 0u, 0u, 0u);
            def.stencil_back_word  = packNmStencilWord(A830_CB_COMPARE_ALWAYS, 0u, 0u, 0u);
            def.stencil_read_write_mask = 0xFFFFFFFFu;
            return def;
        }();
        ds.stencil_ref = (frontRef & 0xFFu) | ((backRef & 0xFFu) << 8u);
        setDepthStencilState(ds);
    }

    void setBlendColor(float r, float g, float b, float a) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::SetBlendColor;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.u.blend.r = r;
        cmd.u.blend.g = g;
        cmd.u.blend.b = b;
        cmd.u.blend.a = a;
        cmds_.push_back(cmd);
    }

    void setCullAndFrontFace(uint32_t cullMode, bool frontCw,
                             float depthBias = 0.0f, float slopeScale = 0.0f, float clamp = 0.0f,
                             bool depthClamp = false, bool vpXformDisable = false,
                             bool applyBiasAndClip = false) {
        uint32_t dbFlags = A830_DEPTH_BIAS_FLAG_HAS_CULL_STATE |
                           ((cullMode & A830_DEPTH_BIAS_CULL_MASK) << A830_DEPTH_BIAS_CULL_SHIFT) |
                           (frontCw ? A830_DEPTH_BIAS_FLAG_FRONT_CW : 0u);
        if (applyBiasAndClip) {
            if (depthBias != 0.0f || slopeScale != 0.0f) dbFlags |= A830_DEPTH_BIAS_FLAG_POLY_OFFSET_EN;
            dbFlags |= A830_DEPTH_BIAS_FLAG_APPLY_CLIP_MODE;
            if (vpXformDisable) dbFlags |= A830_DEPTH_BIAS_FLAG_VP_XFORM_DISABLE;
        }
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::SetDepthBias;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.u.depthBias.bias = depthBias;
        cmd.u.depthBias.slope = slopeScale;
        cmd.u.depthBias.clamp = clamp;
        cmd.u.depthBias.dbFlags = dbFlags;
        cmd.u.depthBias.clipClamp = depthClamp ? 1u : 0u;
        cmds_.push_back(cmd);
    }

    void setDepthBias(float depthBias, float slopeScale, float clamp, bool depthClamp = false) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::SetDepthBias;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.u.depthBias.bias = depthBias;
        cmd.u.depthBias.slope = slopeScale;
        cmd.u.depthBias.clamp = clamp;
        cmd.u.depthBias.dbFlags = (depthBias != 0.0f || slopeScale != 0.0f)
            ? A830_DEPTH_BIAS_FLAG_POLY_OFFSET_EN : 0u;
        cmd.u.depthBias.clipClamp = depthClamp ? 1u : 0u;
        cmds_.push_back(cmd);
    }

    void setGraphicsBindless(uint32_t slot, uint64_t descTableIova, bool hasUcheWrite = false) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::SetGraphicsBindless;
        cmd.flags = ((activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE) |
                    (hasUcheWrite ? A830_TYPED_FLAG_CACHE_FLUSH : A830_TYPED_FLAG_NONE);
        cmd.aux0 = static_cast<uint16_t>(slot);
        cmd.u.bindless.descTableIova = descTableIova;
        cmds_.push_back(cmd);
    }

    // Zero-copy constant reference: caller guarantees `words` stays alive until emit completes.
    void setGraphicsConstantsRef(uint32_t stage, uint32_t offsetVec4,
                                 const uint32_t *words, uint32_t wordCount) {
        if (!words || wordCount == 0u) return;
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::SetGraphicsConstantsRef;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.aux0 = static_cast<uint16_t>(stage);
        cmd.u.constRef.words = words;
        cmd.u.constRef.dstVec4Off = offsetVec4;
        cmd.u.constRef.wordCount = wordCount;
        cmds_.push_back(cmd);
    }

    // Copies transient constants into typed uint32_t side storage.
    void setGraphicsConstantsCopy(uint32_t stage, uint32_t offsetVec4,
                                  const uint32_t *words, uint32_t wordCount) {
        if (!words || wordCount == 0u) return;
        const uint32_t off = static_cast<uint32_t>(constWords_.size());
        constWords_.insert(constWords_.end(), words, words + wordCount);
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::SetGraphicsConstantsCopy;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.aux0 = static_cast<uint16_t>(stage);
        cmd.u.constCopy.offsetWords = off;
        cmd.u.constCopy.dstVec4Off = offsetVec4;
        cmd.u.constCopy.wordCount = wordCount;
        cmds_.push_back(cmd);
    }

    void setGraphicsConstantsIndirect(uint32_t stage, uint32_t offsetVec4,
                                      uint64_t srcVa, uint32_t numVec4s) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::SetGraphicsConstantsIndirect;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.aux0 = static_cast<uint16_t>(stage);
        cmd.u.constInd.srcVa = srcVa;
        cmd.u.constInd.dstVec4Off = offsetVec4;
        cmd.u.constInd.numVec4s = numVec4s;
        cmds_.push_back(cmd);
    }

    void setShaderUbo(uint32_t stage, uint32_t uboIdx, uint64_t va, uint64_t sizeBytes) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::SetShaderUbo;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.aux0 = static_cast<uint16_t>(stage);
        cmd.aux1 = static_cast<uint16_t>(uboIdx);
        cmd.u.ubo.va = va;
        cmd.u.ubo.sizeBytes = sizeBytes;
        cmds_.push_back(cmd);
    }

    void drawPrimitives(uint32_t primType, uint32_t vertexStart, uint32_t vertexCount,
                        uint32_t instanceCount = 1u, uint32_t baseInstance = 0u) {
        if (activePassIdx_ != UINT32_MAX) ++passes_[activePassIdx_].drawCount;
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::DrawPrimitives;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.aux0 = static_cast<uint16_t>(primType);
        cmd.u.draw.vertexStart = vertexStart;
        cmd.u.draw.vertexCount = vertexCount;
        cmd.u.draw.instanceCount = instanceCount;
        cmd.u.draw.baseInstance = baseInstance;
        cmds_.push_back(cmd);
    }

    void drawIndexedPrimitives(uint64_t indexIova, uint64_t indexBufBytes,
                               uint32_t primType, uint32_t indexType,
                               uint32_t indexCount, uint32_t instanceCount = 1u,
                               int32_t baseVertex = 0, uint32_t baseInstance = 0u,
                               uint32_t primRestartFlags = 0u,
                               uint32_t primRestartIndex = 0u) {
        if (activePassIdx_ != UINT32_MAX) ++passes_[activePassIdx_].drawCount;
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::DrawIndexedPrimitives;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.aux0 = static_cast<uint16_t>(primType);
        cmd.aux1 = static_cast<uint16_t>(indexType);
        if (primRestartFlags != 0u) {
            const uint32_t prIdx = static_cast<uint32_t>(primRestarts_.size());
#if defined(A830_PM4_HOST_TEST)
            assert(prIdx <= 0xFFFFu);
#endif
            primRestarts_.push_back(A830TypedPrimRestart{primRestartFlags, primRestartIndex});
            cmd.flags |= A830_TYPED_FLAG_HAS_PRIM_RESTART;
            cmd.aux2 = static_cast<uint16_t>(prIdx);
        }
        cmd.u.drawIdx.indexIova = indexIova;
        cmd.u.drawIdx.indexBufBytes = indexBufBytes;
        cmd.u.drawIdx.indexCount = indexCount;
        cmd.u.drawIdx.instanceCount = instanceCount;
        cmd.u.drawIdx.baseVertex = baseVertex;
        cmd.u.drawIdx.baseInstance = baseInstance;
        cmds_.push_back(cmd);
    }

    void drawPrimitivesIndirect(uint64_t indirectIova, uint32_t primType,
                                uint32_t drawCount = 1u, uint32_t stride = 16u) {
        if (activePassIdx_ != UINT32_MAX) ++passes_[activePassIdx_].drawCount;
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::DrawPrimitivesIndirect;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.aux0 = static_cast<uint16_t>(primType);
        cmd.u.drawInd.indirectIova = indirectIova;
        cmd.u.drawInd.drawCount = drawCount;
        cmd.u.drawInd.stride = stride;
        cmds_.push_back(cmd);
    }

    void drawIndexedPrimitivesIndirect(uint64_t indexIova, uint64_t indexBufBytes,
                                       uint64_t indirectIova, uint32_t primType,
                                       uint32_t indexType, uint32_t drawCount = 1u,
                                       uint32_t stride = 20u,
                                       uint32_t primRestartFlags = 0u,
                                       uint32_t primRestartIndex = 0u) {
        if (activePassIdx_ != UINT32_MAX) ++passes_[activePassIdx_].drawCount;
        const uint64_t elemBytes = (indexType == A830_INDEX_TYPE_UINT32) ? 4ULL : 2ULL;
        const uint64_t maxIdx64  = indexBufBytes / elemBytes;
        const uint32_t maxIdx    = (maxIdx64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : static_cast<uint32_t>(maxIdx64);
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::DrawIndexedPrimitivesIndirect;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.aux0 = static_cast<uint16_t>(primType);
        cmd.aux1 = static_cast<uint16_t>(indexType);
        if (primRestartFlags != 0u) {
            const uint32_t prIdx = static_cast<uint32_t>(primRestarts_.size());
#if defined(A830_PM4_HOST_TEST)
            assert(prIdx <= 0xFFFFu);
#endif
            primRestarts_.push_back(A830TypedPrimRestart{primRestartFlags, primRestartIndex});
            cmd.flags |= A830_TYPED_FLAG_HAS_PRIM_RESTART;
            cmd.aux2 = static_cast<uint16_t>(prIdx);
        }
        cmd.u.drawIdxInd.indexIova = indexIova;
        cmd.u.drawIdxInd.indirectIova = indirectIova;
        cmd.u.drawIdxInd.maxIndices = maxIdx;
        cmd.u.drawIdxInd.drawCount = drawCount;
        cmd.u.drawIdxInd.stride = stride;
        cmds_.push_back(cmd);
    }

    void barrier(uint32_t mask = 0xFu) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::Barrier;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.barrier.srcStages = mask;
        cmd.u.barrier.dstStages = 0ULL;
        cmd.u.barrier.resHints = 0u;
        cmd.u.barrier.passId = passIdSeq_;
        cmds_.push_back(cmd);
    }

    void barrierScoped(uint64_t srcStages, uint64_t dstStages, uint32_t resHints) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::Barrier;
        cmd.flags = ((activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_SAFE_SPLIT) |
                    A830_TYPED_FLAG_CACHE_FLUSH | A830_TYPED_FLAG_CACHE_INVALIDATE;
        cmd.u.barrier.srcStages = srcStages;
        cmd.u.barrier.dstStages = dstStages;
        cmd.u.barrier.resHints = resHints;
        cmd.u.barrier.passId = passIdSeq_;
        cmds_.push_back(cmd);
    }

    void barrierRbToTpl1(bool includeDepth = false) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::Barrier;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT |
                    A830_TYPED_FLAG_CACHE_FLUSH | A830_TYPED_FLAG_CACHE_INVALIDATE;
        cmd.u.barrier.srcStages = static_cast<uint64_t>(A830_CB_STAGE_COLOR_OUTPUT) |
                                  (includeDepth ? static_cast<uint64_t>(A830_CB_STAGE_DEPTH_STENCIL) : 0ULL);
        cmd.u.barrier.dstStages = static_cast<uint64_t>(
            A830_CB_STAGE_FRAGMENT | A830_CB_STAGE_VERTEX | A830_CB_STAGE_COMPUTE);
        cmd.u.barrier.resHints = 1u;
        cmd.u.barrier.passId = 0u;
        cmds_.push_back(cmd);
    }

    void blitFillBuffer(uint64_t dstVa, uint64_t sizeBytes, uint8_t value) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::BlitFillBuffer;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.fillBuf.dstVa = dstVa;
        cmd.u.fillBuf.sizeBytes = sizeBytes;
        cmd.u.fillBuf.fillDw = static_cast<uint32_t>(value) * 0x01010101u;
        cmds_.push_back(cmd);
    }

    void blitCopyBuffer(uint64_t srcVa, uint64_t dstVa, uint64_t sizeBytes) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::BlitCopyBuffer;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.copyBuf.srcVa = srcVa;
        cmd.u.copyBuf.dstVa = dstVa;
        cmd.u.copyBuf.sizeBytes = sizeBytes;
        cmds_.push_back(cmd);
    }

    void blitClearTexture(uint64_t dstVa, uint32_t width, uint32_t height,
                          uint32_t strideBytes, uint16_t nmFormat, uint16_t layout,
                          const float rgba[4]) {
        const uint32_t idx = static_cast<uint32_t>(texClears_.size());
        A830TypedClearTex ct{};
        ct.dstVa = dstVa;
        ct.width = width;
        ct.height = height;
        ct.strideBytes = strideBytes;
        ct.nmFormat = nmFormat;
        ct.layout = layout;
        if (rgba) std::memcpy(ct.rgbaBits, rgba, sizeof(ct.rgbaBits));
        texClears_.push_back(ct);

        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::BlitClearTexture;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.idx.index = idx;
        cmds_.push_back(cmd);
    }

    void blitCopyTexture(uint64_t srcVa, uint64_t dstVa,
                         uint32_t width, uint32_t height,
                         uint32_t srcStride, uint32_t dstStride,
                         uint16_t srcFmt, uint16_t dstFmt,
                         uint16_t srcLayout = A830_LAYOUT_LINEAR,
                         uint16_t dstLayout = A830_LAYOUT_LINEAR) {
        const uint32_t idx = static_cast<uint32_t>(texCopies_.size());
        A830TypedTexCopy tc{};
        tc.srcVa = srcVa;
        tc.dstVa = dstVa;
        tc.copyW = width;
        tc.copyH = height;
        tc.srcStride = srcStride;
        tc.dstStride = dstStride;
        tc.srcFmt = srcFmt;
        tc.dstFmt = dstFmt;
        tc.srcLayout = srcLayout;
        tc.dstLayout = dstLayout;
        tc.extKind = 0u;
        texCopies_.push_back(tc);

        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::BlitCopyTexture;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.idx.index = idx;
        cmds_.push_back(cmd);
    }

    void blitCopyTextureRect(uint64_t srcVa, uint64_t dstVa,
                             uint32_t srcX, uint32_t srcY, uint32_t srcW, uint32_t srcH,
                             uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH,
                             uint32_t copyW, uint32_t copyH,
                             uint32_t srcStride, uint32_t dstStride,
                             uint16_t srcFmt, uint16_t dstFmt,
                             uint16_t srcLayout, uint16_t dstLayout) {
        const uint32_t idx = static_cast<uint32_t>(texCopies_.size());
        A830TypedTexCopy tc{};
        tc.srcVa = srcVa;
        tc.dstVa = dstVa;
        tc.copyW = copyW;
        tc.copyH = copyH;
        tc.srcStride = srcStride;
        tc.dstStride = dstStride;
        tc.srcFmt = srcFmt;
        tc.dstFmt = dstFmt;
        tc.srcLayout = srcLayout;
        tc.dstLayout = dstLayout;
        tc.extKind = 1u;
        tc.srcX = srcX; tc.srcY = srcY; tc.srcW = srcW; tc.srcH = srcH;
        tc.dstX = dstX; tc.dstY = dstY; tc.dstW = dstW; tc.dstH = dstH;
        texCopies_.push_back(tc);

        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::BlitCopyTexture;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.idx.index = idx;
        cmds_.push_back(cmd);
    }

    void blitCopyTextureRotated(uint64_t srcVa, uint64_t dstVa,
                                uint32_t srcX, uint32_t srcY, uint32_t srcW, uint32_t srcH,
                                uint32_t srcCopyW, uint32_t srcCopyH,
                                uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH,
                                uint32_t dstCopyW, uint32_t dstCopyH,
                                uint32_t srcStride, uint32_t dstStride,
                                uint16_t srcFmt, uint16_t dstFmt,
                                uint16_t srcLayout, uint16_t dstLayout,
                                uint32_t a2dRotate) {
        const uint32_t idx = static_cast<uint32_t>(texCopies_.size());
        A830TypedTexCopy tc{};
        tc.srcVa = srcVa;
        tc.dstVa = dstVa;
        tc.copyW = srcCopyW;
        tc.copyH = srcCopyH;
        tc.srcStride = srcStride;
        tc.dstStride = dstStride;
        tc.srcFmt = srcFmt;
        tc.dstFmt = dstFmt;
        tc.srcLayout = srcLayout;
        tc.dstLayout = dstLayout;
        tc.extKind = 2u;
        tc.srcX = srcX; tc.srcY = srcY; tc.srcW = srcW; tc.srcH = srcH;
        tc.dstX = dstX; tc.dstY = dstY; tc.dstW = dstW; tc.dstH = dstH;
        tc.dstCopyW = dstCopyW;
        tc.dstCopyH = dstCopyH;
        tc.a2dRotate = a2dRotate;
        texCopies_.push_back(tc);

        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::BlitCopyTexture;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.idx.index = idx;
        cmds_.push_back(cmd);
    }

    void blitCopyBufferToTexture(const A830BufferTextureCopyPayload &p) {
        const uint32_t idx = static_cast<uint32_t>(bufTexCopies_.size());
        bufTexCopies_.push_back(p);
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::BlitCopyBufferToTexture;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.idx.index = idx;
        cmds_.push_back(cmd);
    }

    void blitCopyTextureToBuffer(const A830BufferTextureCopyPayload &p) {
        const uint32_t idx = static_cast<uint32_t>(bufTexCopies_.size());
        bufTexCopies_.push_back(p);
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::BlitCopyTextureToBuffer;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.idx.index = idx;
        cmds_.push_back(cmd);
    }

    void blitGenerateMipmaps(const A830MipmapGenPayload &p) {
        const uint32_t idx = static_cast<uint32_t>(mipGens_.size());
        mipGens_.push_back(p);
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::BlitGenerateMipmaps;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.idx.index = idx;
        cmds_.push_back(cmd);
    }

    void writeTimestamp(uint64_t dstVa) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::WriteTimestamp;
        cmd.flags = (activePassIdx_ != UINT32_MAX) ? A830_TYPED_FLAG_IN_PASS : A830_TYPED_FLAG_NONE;
        cmd.u.fence.iova = dstVa;
        cmds_.push_back(cmd);
    }

    void waitFence(uint64_t eventIova, uint64_t value) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::WaitFence;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.fence.iova = eventIova;
        cmd.u.fence.value = value;
        cmds_.push_back(cmd);
    }

    void signalFence(uint64_t eventIova, uint64_t value) {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::SignalFence;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmd.u.fence.iova = eventIova;
        cmd.u.fence.value = value;
        cmds_.push_back(cmd);
    }

    void presentScanout() {
        A830TypedCmd cmd{};
        cmd.op = A830TypedOp::PresentScanout;
        cmd.flags = A830_TYPED_FLAG_SAFE_SPLIT;
        cmds_.push_back(cmd);
    }

private:
    uint64_t                                 asGen_         = 1ULL;
    uint64_t                                 batchId_       = 1ULL;
    uint32_t                                 batchFlags_    = A830_BATCH_FLAG_ALLOW_GMEM_BINNING;
    uint32_t                                 passIdSeq_     = 0u;
    uint32_t                                 activePassIdx_ = UINT32_MAX;
    bool                                     hasLastDs_     = false;
    A830DepthStencilPayload                  lastDs_{};
    std::vector<A830TypedCmd>                cmds_;
    std::vector<A830TypedRenderPass>         passes_;
    std::vector<A830ViewportScissorPayload>  viewports_;
    std::vector<A830VertexInputPayload>      vertexInputs_;
    std::vector<A830DepthStencilPayload>     depthStencils_;
    std::vector<A830TypedClearTex>           texClears_;
    std::vector<A830TypedTexCopy>            texCopies_;
    std::vector<A830BufferTextureCopyPayload> bufTexCopies_;
    std::vector<A830MipmapGenPayload>        mipGens_;
    std::vector<A830TypedPrimRestart>        primRestarts_;
    std::vector<uint32_t>                    constWords_;
};

// Cold-path lossless serializer back to A830Pm4BatchBuilder (used only on emit failure when
// A830_CTRL_EMIT_DUMP is enabled, to produce A830CB02 dumps for replay_emit_dump.cpp).
inline void a830SerializeTypedBatchToBatchBuilder(const A830TypedBatch &typed,
                                                  uint32_t beginCmd,
                                                  uint32_t endCmd,
                                                  A830Pm4BatchBuilder &outBuilder) {
    outBuilder.reset(typed.asGen(), typed.batchId(),
                     (typed.batchFlags() & A830_BATCH_FLAG_ALLOW_GMEM_BINNING) != 0u);
    const uint32_t n = static_cast<uint32_t>(typed.commandCount());
    if (endCmd > n) endCmd = n;
    if (beginCmd >= endCmd) return;

    for (uint32_t ci = beginCmd; ci < endCmd; ++ci) {
        const A830TypedCmd &c = typed.command(ci);
        switch (c.op) {
        case A830TypedOp::Nop: {
            A830CommandRecord rec{};
            rec.opcode = A830_CMD_NOP;
            rec.flags = (c.flags & A830_TYPED_FLAG_IN_PASS) ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
            outBuilder.appendRawCommand(rec);
            break;
        }
        case A830TypedOp::BeginPass: {
            const auto &p = typed.renderPass(c.u.pass.passIdx);
            outBuilder.beginRenderPass(p.rp,
                                       p.resolveCount ? p.resolves : nullptr,
                                       p.resolveCount,
                                       p.hasSepStencil ? &p.sepStencil : nullptr,
                                       p.beginFlags);
            break;
        }
        case A830TypedOp::EndPass:
            outBuilder.endRenderPass();
            break;
        case A830TypedOp::BindRenderPipeline:
            outBuilder.bindRenderPipeline(*c.u.pipe.bundle, c.u.pipe.sdsIova, c.u.pipe.sdsDwords);
            break;
        case A830TypedOp::SetViewportScissor:
            outBuilder.setViewportScissor(typed.viewport(c.u.idx.index));
            break;
        case A830TypedOp::SetVertexBuffers:
            outBuilder.setVertexBuffers(typed.vertexInput(c.u.idx.index));
            break;
        case A830TypedOp::SetDepthStencilState:
            outBuilder.setDepthStencilState(typed.depthStencil(c.u.idx.index));
            break;
        case A830TypedOp::SetBlendColor:
            outBuilder.setBlendColor(c.u.blend.r, c.u.blend.g, c.u.blend.b, c.u.blend.a);
            break;
        case A830TypedOp::SetDepthBias: {
            uint32_t biasU = 0u, slopeU = 0u, clampU = 0u;
            std::memcpy(&biasU, &c.u.depthBias.bias, 4u);
            std::memcpy(&slopeU, &c.u.depthBias.slope, 4u);
            std::memcpy(&clampU, &c.u.depthBias.clamp, 4u);
            A830CommandRecord rec{};
            rec.opcode = A830_CMD_SET_DEPTH_BIAS;
            rec.flags = (c.flags & A830_TYPED_FLAG_IN_PASS) ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
            rec.inline_args[0] = static_cast<uint64_t>(biasU) | (static_cast<uint64_t>(slopeU) << 32u);
            rec.inline_args[1] = static_cast<uint64_t>(clampU) | (static_cast<uint64_t>(c.u.depthBias.clipClamp) << 32u);
            rec.inline_args[2] = c.u.depthBias.dbFlags;
            outBuilder.appendRawCommand(rec);
            break;
        }
        case A830TypedOp::SetGraphicsBindless:
            outBuilder.setGraphicsBindless(c.aux0, c.u.bindless.descTableIova,
                                           (c.flags & A830_TYPED_FLAG_CACHE_FLUSH) != 0u);
            break;
        case A830TypedOp::SetGraphicsConstantsRef:
            outBuilder.setGraphicsConstants(c.aux0, c.u.constRef.dstVec4Off,
                                            c.u.constRef.words, c.u.constRef.wordCount);
            break;
        case A830TypedOp::SetGraphicsConstantsCopy:
            outBuilder.setGraphicsConstants(c.aux0, c.u.constCopy.dstVec4Off,
                                            typed.constWordsData(c.u.constCopy.offsetWords),
                                            c.u.constCopy.wordCount);
            break;
        case A830TypedOp::SetGraphicsConstantsIndirect: {
            A830CommandRecord rec{};
            rec.opcode = A830_CMD_SET_GRAPHICS_CONSTANTS;
            rec.flags = (c.flags & A830_TYPED_FLAG_IN_PASS) ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : 0u;
            rec.inline_args[0] = c.aux0;
            rec.inline_args[1] = c.u.constInd.dstVec4Off;
            rec.inline_args[2] = c.u.constInd.srcVa;
            rec.inline_args[3] = c.u.constInd.numVec4s;
            outBuilder.appendRawCommand(rec);
            break;
        }
        case A830TypedOp::SetShaderUbo:
            outBuilder.setShaderUbo(c.aux0, c.aux1, c.u.ubo.va, c.u.ubo.sizeBytes);
            break;
        case A830TypedOp::DrawPrimitives:
            outBuilder.drawPrimitives(c.aux0, c.u.draw.vertexStart, c.u.draw.vertexCount,
                                      c.u.draw.instanceCount, c.u.draw.baseInstance);
            break;
        case A830TypedOp::DrawIndexedPrimitives: {
            uint32_t prFlags = 0u, prIdx = 0u;
            if ((c.flags & A830_TYPED_FLAG_HAS_PRIM_RESTART) != 0u) {
                const auto &pr = typed.primRestart(c.aux2);
                prFlags = pr.flags;
                prIdx = pr.index;
            }
            outBuilder.drawIndexedPrimitives(c.u.drawIdx.indexIova, c.u.drawIdx.indexBufBytes,
                                             c.aux0, c.aux1, c.u.drawIdx.indexCount,
                                             c.u.drawIdx.instanceCount, c.u.drawIdx.baseVertex,
                                             c.u.drawIdx.baseInstance, prFlags, prIdx);
            break;
        }
        case A830TypedOp::DrawPrimitivesIndirect:
            outBuilder.drawPrimitivesIndirect(c.u.drawInd.indirectIova, c.aux0,
                                              c.u.drawInd.drawCount, c.u.drawInd.stride);
            break;
        case A830TypedOp::DrawIndexedPrimitivesIndirect: {
            uint32_t prFlags = 0u, prIdx = 0u;
            if ((c.flags & A830_TYPED_FLAG_HAS_PRIM_RESTART) != 0u) {
                const auto &pr = typed.primRestart(c.aux2);
                prFlags = pr.flags;
                prIdx = pr.index;
            }
            const uint64_t elemBytes = (c.aux1 == A830_INDEX_TYPE_UINT32) ? 4ULL : 2ULL;
            const uint64_t bufBytes = static_cast<uint64_t>(c.u.drawIdxInd.maxIndices) * elemBytes;
            outBuilder.drawIndexedPrimitivesIndirect(c.u.drawIdxInd.indexIova, bufBytes,
                                                     c.u.drawIdxInd.indirectIova,
                                                     c.aux0, c.aux1,
                                                     c.u.drawIdxInd.drawCount,
                                                     c.u.drawIdxInd.stride,
                                                     prFlags, prIdx);
            break;
        }
        case A830TypedOp::Barrier: {
            A830CommandRecord rec{};
            rec.opcode = A830_CMD_BARRIER;
            rec.flags = ((c.flags & A830_TYPED_FLAG_IN_PASS) ? A830_CMD_FLAG_IN_UNSPLITTABLE_PASS : A830_CMD_FLAG_SAFE_SPLIT_POINT) |
                        ((c.flags & A830_TYPED_FLAG_CACHE_FLUSH) ? A830_CMD_FLAG_REQUIRES_CACHE_FLUSH : 0u) |
                        ((c.flags & A830_TYPED_FLAG_CACHE_INVALIDATE) ? A830_CMD_FLAG_REQUIRES_CACHE_INVALIDATE : 0u);
            rec.pass_id = c.u.barrier.passId;
            rec.inline_args[0] = c.u.barrier.srcStages;
            rec.inline_args[1] = c.u.barrier.dstStages;
            rec.inline_args[2] = c.u.barrier.resHints;
            outBuilder.appendRawCommand(rec);
            break;
        }
        case A830TypedOp::BlitFillBuffer:
            outBuilder.blitFillBuffer(c.u.fillBuf.dstVa, c.u.fillBuf.sizeBytes,
                                      static_cast<uint8_t>(c.u.fillBuf.fillDw & 0xFFu));
            break;
        case A830TypedOp::BlitCopyBuffer:
            outBuilder.blitCopyBuffer(c.u.copyBuf.srcVa, c.u.copyBuf.dstVa, c.u.copyBuf.sizeBytes);
            break;
        case A830TypedOp::BlitClearTexture: {
            const auto &ct = typed.texClear(c.u.idx.index);
            float rgba[4]{};
            std::memcpy(rgba, ct.rgbaBits, sizeof(rgba));
            outBuilder.blitClearTexture(ct.dstVa, ct.width, ct.height,
                                        ct.strideBytes, ct.nmFormat, ct.layout, rgba);
            break;
        }
        case A830TypedOp::BlitCopyTexture: {
            const auto &tc = typed.texCopy(c.u.idx.index);
            if (tc.extKind == 0u) {
                outBuilder.blitCopyTexture(tc.srcVa, tc.dstVa, tc.copyW, tc.copyH,
                                           tc.srcStride, tc.dstStride,
                                           tc.srcFmt, tc.dstFmt, tc.srcLayout, tc.dstLayout);
            } else if (tc.extKind == 1u) {
                outBuilder.blitCopyTextureRect(tc.srcVa, tc.dstVa,
                                               tc.srcX, tc.srcY, tc.srcW, tc.srcH,
                                               tc.dstX, tc.dstY, tc.dstW, tc.dstH,
                                               tc.copyW, tc.copyH,
                                               tc.srcStride, tc.dstStride,
                                               tc.srcFmt, tc.dstFmt, tc.srcLayout, tc.dstLayout);
            } else {
                outBuilder.blitCopyTextureRotated(tc.srcVa, tc.dstVa,
                                                  tc.srcX, tc.srcY, tc.srcW, tc.srcH,
                                                  tc.copyW, tc.copyH,
                                                  tc.dstX, tc.dstY, tc.dstW, tc.dstH,
                                                  tc.dstCopyW, tc.dstCopyH,
                                                  tc.srcStride, tc.dstStride,
                                                  tc.srcFmt, tc.dstFmt, tc.srcLayout, tc.dstLayout,
                                                  tc.a2dRotate);
            }
            break;
        }
        case A830TypedOp::BlitCopyBufferToTexture:
            outBuilder.blitCopyBufferToTexture(typed.bufTexCopy(c.u.idx.index));
            break;
        case A830TypedOp::BlitCopyTextureToBuffer:
            outBuilder.blitCopyTextureToBuffer(typed.bufTexCopy(c.u.idx.index));
            break;
        case A830TypedOp::BlitGenerateMipmaps:
            outBuilder.blitGenerateMipmaps(typed.mipGen(c.u.idx.index));
            break;
        case A830TypedOp::WriteTimestamp:
            outBuilder.writeTimestamp(c.u.fence.iova);
            break;
        case A830TypedOp::WaitFence:
            outBuilder.waitFence(c.u.fence.iova, c.u.fence.value);
            break;
        case A830TypedOp::SignalFence:
            outBuilder.signalFence(c.u.fence.iova, c.u.fence.value);
            break;
        case A830TypedOp::PresentScanout: {
            A830CommandRecord rec{};
            rec.opcode = A830_CMD_PRESENT_SCANOUT;
            rec.flags = A830_CMD_FLAG_SAFE_SPLIT_POINT;
            outBuilder.appendRawCommand(rec);
            break;
        }
        }
    }
}

inline void a830SerializeTypedBatchToBatchBuilder(const A830TypedBatch &typed,
                                                  A830Pm4BatchBuilder &outBuilder) {
    a830SerializeTypedBatchToBatchBuilder(typed, 0u, static_cast<uint32_t>(typed.commandCount()), outBuilder);
}

} // namespace a830::pm4

// Zero-serialization direct-to-IB emitter for in-process A830TypedBatch.
// Emits commands in [begin_cmd, end_cmd) directly to `sink` using the shared emission core.
A830EmitStatus a830_pm4_emit_typed_batch_to_sink(
    const a830::pm4::A830TypedBatch &batch,
    uint32_t begin_cmd,
    uint32_t end_cmd,
    uint64_t address_space_generation,
    const A830Pm4EmitConfig *cfg,
    const A830Pm4OutputSink *sink,
    uint32_t *out_segment_count);

inline A830EmitStatus a830_pm4_emit_typed_batch_to_sink(
    const a830::pm4::A830TypedBatch &batch,
    uint64_t address_space_generation,
    const A830Pm4EmitConfig *cfg,
    const A830Pm4OutputSink *sink,
    uint32_t *out_segment_count) {
    return a830_pm4_emit_typed_batch_to_sink(
        batch, 0u, static_cast<uint32_t>(batch.commandCount()),
        address_space_generation, cfg, sink, out_segment_count);
}
