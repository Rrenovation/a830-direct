// SPDX-License-Identifier: MIT
// Compute, blit, and render command encoder interfaces.
#pragma once

#include "A830MetalTypes.h"
#include "pm4_a830.hpp"
#include "a830_pm4/render_pass_a830.h"

struct A830ComputeEncoderState {
    A830DirectMetalComputePipeline *__unsafe_unretained pipeline = nullptr;
    uint64_t                        bufferBaseIovas[32]{};
    uint64_t                        bufferBaseSizes[32]{};
    const uint8_t                  *bufferBaseCpu[32]{};
    uint64_t                        bufferIovas[32]{};
    uint64_t                        bufferSizes[32]{};
    const uint8_t                  *bufferCpu[32]{};
    A830DirectMetalTexture         *__unsafe_unretained csTextures[32]{};
    A830DirectMetalSampler         *__unsafe_unretained csSamplers[16]{};
    uint32_t                        tgMemLengths[32]{};
    uint32_t                        tgMemMask = 0u;
    uint32_t                        imageblockSize[2]{};
    uint32_t                        emittedSharedBytes = UINT32_MAX;
    uint32_t                        boundBufMask = 0u;
    uint32_t                        csTexMask = 0u;
    uint32_t                        csSmpMask = 0u;
    uint32_t                        dispatchCount = 0u;
    uint32_t                        csTexWriteMask = 0u;
    BOOL                            ctxInited = NO;
    BOOL                            pipeEmitted = NO;

    inline void resetForReuse() {
        uint32_t m = boundBufMask;
        while (m) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= (m - 1u);
            bufferBaseIovas[i] = 0ULL;
            bufferBaseSizes[i] = 0ULL;
            bufferBaseCpu[i]   = nullptr;
            bufferIovas[i]     = 0ULL;
            bufferSizes[i]     = 0ULL;
            bufferCpu[i]       = nullptr;
        }
        m = csTexMask;
        while (m) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= (m - 1u);
            csTextures[i] = nullptr;
        }
        m = csSmpMask;
        while (m) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= (m - 1u);
            csSamplers[i] = nullptr;
        }
        m = tgMemMask;
        while (m) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= (m - 1u);
            tgMemLengths[i] = 0u;
        }
        pipeline           = nullptr;
        tgMemMask          = 0u;
        imageblockSize[0]  = 0u;
        imageblockSize[1]  = 0u;
        emittedSharedBytes = UINT32_MAX;
        boundBufMask       = 0u;
        csTexMask          = 0u;
        csSmpMask          = 0u;
        dispatchCount      = 0u;
        csTexWriteMask     = 0u;
        ctxInited          = NO;
        pipeEmitted        = NO;
    }
};

@interface A830DirectMetalComputeEncoder : _MTLCommandEncoder {
@public
    A830DirectMetalCommandBuffer   *_cmdBuf;
    A830ComputeEncoderState        *_st;
    BOOL                            _ended;
}
- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf;
- (id<MTLDevice>)device;
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state;
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index;
- (void)setBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range;
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index;
- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range;
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index;
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range;
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index;
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height;
- (void)useResource:(id<MTLResource>)res usage:(MTLResourceUsage)usage;
- (void)useResources:(const id<MTLResource> *)res count:(NSUInteger)cnt usage:(MTLResourceUsage)usage;
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope;
- (void)a830DispatchGroupsX:(uint32_t)gx Y:(uint32_t)gy Z:(uint32_t)gz localX:(uint32_t)lx Y:(uint32_t)ly Z:(uint32_t)lz lastX:(uint32_t)llx Y:(uint32_t)lly Z:(uint32_t)llz indirectIova:(uint64_t)indirectIova gridX:(uint32_t)gridX gridY:(uint32_t)gridY gridZ:(uint32_t)gridZ;
- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)dispatchThreads:(MTLSize)threadsPerGrid threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup;
- (void)endEncoding;
@end

@interface A830DirectMetalBlitEncoder : _MTLCommandEncoder {
@public
    A830DirectMetalCommandBuffer  *_cmdBuf;
    BOOL                           _ended;
}
- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf;
- (BOOL)a830CompressLinearTexture:(id<MTLTexture>)src toUbwc5Texture:(id<MTLTexture>)dst;
- (id<MTLDevice>)device;
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value;
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff size:(NSUInteger)size;
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff sourceBytesPerRow:(NSUInteger)srcBpr sourceBytesPerImage:(NSUInteger)srcBpi sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrig options:(MTLBlitOption)options;
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff sourceBytesPerRow:(NSUInteger)srcBpr sourceBytesPerImage:(NSUInteger)srcBpi sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrig;
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice sourceLevel:(NSUInteger)srcLevel sourceOrigin:(MTLOrigin)srcOrig sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff destinationBytesPerRow:(NSUInteger)dstBpr destinationBytesPerImage:(NSUInteger)dstBpi options:(MTLBlitOption)options;
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice sourceLevel:(NSUInteger)srcLevel sourceOrigin:(MTLOrigin)srcOrig sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff destinationBytesPerRow:(NSUInteger)dstBpr destinationBytesPerImage:(NSUInteger)dstBpi;
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice sourceLevel:(NSUInteger)srcLevel sourceOrigin:(MTLOrigin)srcOrig sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrig;
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice sourceLevel:(NSUInteger)srcLevel toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice destinationLevel:(NSUInteger)dstLevel sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount;
- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst;
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture;
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex;
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level;
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex;
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level;
- (void)synchronizeResource:(id<MTLResource>)res;
- (void)synchronizeTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level;
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range;
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)sourceRange destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)destinationIndex;
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range;
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier;
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer inRange:(NSRange)range destinationBuffer:(id<MTLBuffer>)destinationBuffer destinationOffset:(NSUInteger)destinationOffset;
- (void)getTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)mipLevel slice:(NSUInteger)slice resetCounters:(BOOL)resetCounters countersBuffer:(id<MTLBuffer>)countersBuffer countersBufferOffset:(NSUInteger)countersBufferOffset;
- (void)resetTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)mipLevel slice:(NSUInteger)slice;
- (void)updateFence:(id<MTLFence>)fence;
- (void)waitForFence:(id<MTLFence>)fence;
- (void)pushDebugGroup:(NSString *)string;
- (void)popDebugGroup;
- (void)insertDebugSignpost:(NSString *)string;
- (void)endEncoding;
@end

struct A830RenderEncoderState {
    A830DirectMetalRenderPipeline *__unsafe_unretained pipeline = nullptr;
    A830RenderPassBeginPayload         rp{};
    A830RenderPassAttachmentDesc       sepStencil{};
    BOOL                               hasSepStencil = NO;
    BOOL                               hasRenderPass = NO;
    uint32_t                           rtWidth = 0u;
    uint32_t                           rtHeight = 0u;
    A830ViewportScissorPayload         vpScissor{};
    BOOL                               vpDirty = NO;
    BOOL                               hasSubpassScissor = NO;
    BOOL                               pipeBound = NO;
    BOOL                               vsBindlessDirty = NO;
    BOOL                               fsBindlessDirty = NO;
    BOOL                               vfdDirty = NO;
    BOOL                               hasDraws = NO;
    uint32_t                           cullMode = A830_CB_CULL_NONE;
    BOOL                               frontCw = YES;
    float                              depthBias = 0.0f;
    float                              depthSlopeScale = 0.0f;
    float                              depthBiasClamp = 0.0f;
    BOOL                               depthClamp = NO;
    BOOL                               vpXformDisable = NO;
    uint32_t                           primitiveRestartMode = 0u; /* 0=Metal default, 1=explicit OFF, 2=explicit ON */
    BOOL                               primitiveRestartHasCustomIndex = NO;
    uint32_t                           primitiveRestartCustomIndex = 0u;
    A830DepthStencilPayload            dsPayload{};
    BOOL                               hasDsState = NO;
    uint32_t                           stencilRefFront = 0u;
    uint32_t                           stencilRefBack = 0u;
    float                              blendR = 0.0f;
    float                              blendG = 0.0f;
    float                              blendB = 0.0f;
    float                              blendA = 0.0f;
    BOOL                               hasBlendColor = NO;
    uint32_t                           vsBufMask = 0u;
    uint32_t                           fsBufMask = 0u;
    uint32_t                           vsTexMask = 0u;
    uint32_t                           fsTexMask = 0u;
    uint32_t                           vsSmpMask = 0u;
    uint32_t                           fsSmpMask = 0u;
    uint64_t                           vsBufBaseIovas[32]{};
    uint64_t                           vsBufBaseSizes[32]{};
    const uint8_t                     *vsBufBaseCpu[32]{};
    uint64_t                           vsBufIovas[32]{};
    uint64_t                           vsBufSizes[32]{};
    const uint8_t                     *vsBufCpu[32]{};
    uint64_t                           fsBufBaseIovas[32]{};
    uint64_t                           fsBufBaseSizes[32]{};
    const uint8_t                     *fsBufBaseCpu[32]{};
    uint64_t                           fsBufIovas[32]{};
    uint64_t                           fsBufSizes[32]{};
    const uint8_t                     *fsBufCpu[32]{};
    A830DirectMetalTexture            *__unsafe_unretained vsTextures[32]{};
    A830DirectMetalTexture            *__unsafe_unretained fsTextures[32]{};
    A830DirectMetalSampler            *__unsafe_unretained vsSamplers[16]{};
    A830DirectMetalSampler            *__unsafe_unretained fsSamplers[16]{};
    // Misaligned-UBO staging cache (scratch bump allocator lives on _cmdBuf across all passes)
    struct {
        uint64_t origVa;
        uint64_t size;
        uint64_t stagedVa;
    }                                  stagedUbos[16]{};
    uint32_t                           stagedUboCount = 0u;
    // 1-Pass Direct-to-IB render state (zero _batch dependency)
    a830_draw_fast_t                   drawFast{};
    uint32_t                           dirtyMask = A830_DRAW_DIRTY_ALL;
    uint64_t                           desiredSdsVa = 0ULL;
    uint32_t                           desiredSdsDwords = 0u;
    uint64_t                           activeSdsVa = 0ULL;
    uint32_t                           activeSdsDwords = 0u;
    uint64_t                           activeBsSdsVa = 0ULL;
    uint32_t                           activeBsSdsDwords = 0u;
    uint8_t                            usedSds = 0u;
    uint8_t                            allPsosBinnable = 1u;
    uint32_t                           totalVerts = 0u;
    uint8_t                            emittedSinglePrimCat = 0u;
    uint8_t                            emittedPrEn = 0u;
    uint32_t                           emittedPrIdx = 0u;
    A830DirectMetalRenderPipeline     *__unsafe_unretained emittedPso = nullptr;
    uint64_t                           gfxBlVa[8]{};
    uint8_t                            gfxBlDirtyMask = 0u;
    uint8_t                            gfxBlUcheWriteMask = 0u;
    uint32_t                           pendingBarrierMask = 0u;
    BOOL                               needPrePassBarrier = NO;
    BOOL                               prePassBarrierHasDepth = NO;
    uint32_t                           passDrawCount = 0u;
    uint32_t                           drawnColorMask = 0u;
    uint32_t                           fbFetchMask = 0u;
    BOOL                               passUsesFbFetch = NO;
    BOOL                               passUsesBlend = NO;
    a830_vfd_state_t                   vfd{};
    uint32_t                          *drawCsCpu = nullptr;
    uint64_t                           drawCsIova = 0ULL;
    uint32_t                           drawCsCapDw = 0u;
    uint32_t                           drawCsWords = 0u;
    BOOL                               drawCsFromBump = NO;
    a830_pm4_stream_t                  drawCsStream{};
    uint32_t                          *fbSlabCpu = nullptr;
    uint64_t                           fbSlabIova = 0ULL;
    uint8_t                            emittedFbNtex = 0u;
    uint32_t                           scCntlPatchInline[8]{};
    uint32_t                           scCntlPatchCount = 0u;
    std::vector<uint32_t>              scCntlPatchOverflow;
    A830MidPassBarrierPatch            barrierPatchInline[16]{};
    uint32_t                           barrierPatchCount = 0u;
    std::vector<A830MidPassBarrierPatch> barrierPatchOverflow;
    A830RenderPassAttachmentDesc       rpResolveDescs[8]{};
    uint32_t                           rpResolveCount = 0u;
    uint32_t                           dbgRt0Sid = 0u;
    uint32_t                           dbgDsSid = 0u;
    uint64_t                           ownRtIovas[8]{};
    BOOL                               ownRtStore[8]{};
    uint32_t                           ownRtCount = 0u;
    uint64_t                           resolveRtIovas[8]{};
    uint32_t                           resolveRtCount = 0u;
    uint64_t                           stibWriteIovas[4]{};
    uint32_t                           stibWriteCount = 0u;
    A830TextureBacking                *__unsafe_unretained rotStoreBackings[16]{};
    uint32_t                           rotStoreCount = 0u;
    uint64_t                           depthRtRootIova = 0ULL;

    inline void resetDrawState() {
        drawCsCpu              = nullptr;
        drawCsIova             = 0ULL;
        drawCsCapDw            = 0u;
        drawCsWords            = 0u;
        drawCsFromBump         = NO;
        drawCsStream           = a830_pm4_stream_t{};
        fbSlabCpu              = nullptr;
        fbSlabIova             = 0ULL;
        emittedFbNtex          = 0u;
        scCntlPatchCount       = 0u;
        barrierPatchCount      = 0u;
        scCntlPatchOverflow.clear();
        barrierPatchOverflow.clear();
        dirtyMask              = A830_DRAW_DIRTY_ALL;
        activeSdsVa            = 0ULL;
        activeSdsDwords        = 0u;
        activeBsSdsVa          = 0ULL;
        activeBsSdsDwords      = 0u;
        usedSds                = 0u;
        allPsosBinnable        = 1u;
        totalVerts             = 0u;
        emittedPso             = nullptr;
        emittedSinglePrimCat   = 0u;
        emittedPrEn            = 0u;
        emittedPrIdx           = 0u;
        passDrawCount          = 0u;
        drawnColorMask         = 0u;
        fbFetchMask            = 0u;
        passUsesFbFetch        = NO;
        passUsesBlend          = NO;
        needPrePassBarrier     = NO;
        prePassBarrierHasDepth = NO;
        pendingBarrierMask     = 0u;
        gfxBlDirtyMask         = 0u;
        gfxBlUcheWriteMask     = 0u;
    }

    inline void resetForReuse() {
        resetDrawState();
        uint32_t m = vsBufMask;
        while (m) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= (m - 1u);
            vsBufBaseIovas[i] = 0ULL;
            vsBufBaseSizes[i] = 0ULL;
            vsBufBaseCpu[i]   = nullptr;
            vsBufIovas[i]     = 0ULL;
            vsBufSizes[i]     = 0ULL;
            vsBufCpu[i]       = nullptr;
        }
        m = fsBufMask;
        while (m) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= (m - 1u);
            fsBufBaseIovas[i] = 0ULL;
            fsBufBaseSizes[i] = 0ULL;
            fsBufBaseCpu[i]   = nullptr;
            fsBufIovas[i]     = 0ULL;
            fsBufSizes[i]     = 0ULL;
            fsBufCpu[i]       = nullptr;
        }
        m = vsTexMask;
        while (m) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= (m - 1u);
            vsTextures[i] = nullptr;
        }
        m = fsTexMask;
        while (m) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= (m - 1u);
            fsTextures[i] = nullptr;
        }
        m = vsSmpMask;
        while (m) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= (m - 1u);
            vsSamplers[i] = nullptr;
        }
        m = fsSmpMask;
        while (m) {
            const uint32_t i = static_cast<uint32_t>(__builtin_ctz(m));
            m &= (m - 1u);
            fsSamplers[i] = nullptr;
        }
        for (uint32_t i = 0u; i < rotStoreCount; ++i) rotStoreBackings[i] = nullptr;
        vsBufMask                      = 0u;
        fsBufMask                      = 0u;
        vsTexMask                      = 0u;
        fsTexMask                      = 0u;
        vsSmpMask                      = 0u;
        fsSmpMask                      = 0u;
        pipeline                       = nullptr;
        hasSepStencil                  = NO;
        hasRenderPass                  = NO;
        rtWidth                        = 0u;
        rtHeight                       = 0u;
        vpDirty                        = NO;
        hasSubpassScissor              = NO;
        pipeBound                      = NO;
        vsBindlessDirty                = NO;
        fsBindlessDirty                = NO;
        vfdDirty                       = NO;
        hasDraws                       = NO;
        cullMode                       = A830_CB_CULL_NONE;
        frontCw                        = YES;
        depthBias                      = 0.0f;
        depthSlopeScale                = 0.0f;
        depthBiasClamp                 = 0.0f;
        depthClamp                     = NO;
        vpXformDisable                 = NO;
        primitiveRestartMode           = 0u;
        primitiveRestartHasCustomIndex = NO;
        primitiveRestartCustomIndex    = 0u;
        hasDsState                     = NO;
        stencilRefFront                = 0u;
        stencilRefBack                 = 0u;
        blendR                         = 0.0f;
        blendG                         = 0.0f;
        blendB                         = 0.0f;
        blendA                         = 0.0f;
        hasBlendColor                  = NO;
        stagedUboCount                 = 0u;
        desiredSdsVa                   = 0ULL;
        desiredSdsDwords               = 0u;
        vfd.binding_count              = 0u;
        vfd.attr_count                 = 0u;
        rpResolveCount                 = 0u;
        dbgRt0Sid                      = 0u;
        dbgDsSid                       = 0u;
        ownRtCount                     = 0u;
        resolveRtCount                 = 0u;
        stibWriteCount                 = 0u;
        rotStoreCount                  = 0u;
        depthRtRootIova                = 0ULL;
        rp.color_count                 = 0u;
        rp.has_depth_stencil           = 0u;
        drawFast                       = a830_draw_fast_t{};
        drawFast.instance_count        = 1u;
    }
};

@interface A830DirectMetalRenderEncoder : _MTLCommandEncoder {
@public
    A830DirectMetalCommandBuffer      *_cmdBuf;
    A830RenderEncoderState            *_st;
    BOOL                               _ended;
}
- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf
                               descriptor:(MTLRenderPassDescriptor *)desc;
- (id<MTLDevice>)device;
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state;
- (void)setViewport:(MTLViewport)vp;
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count;
- (void)setScissorRect:(MTLScissorRect)sc;
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count;
- (void)setCullMode:(MTLCullMode)cullMode;
- (void)setFrontFacingWinding:(MTLWinding)winding;
- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp;
- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode;
- (void)setDepthClipModeSPI:(NSUInteger)mode;
- (void)setViewportTransformEnabled:(BOOL)enabled;
- (void)setPrimitiveRestartEnabled:(BOOL)enabled;
- (void)setPrimitiveRestartEnabled:(BOOL)enabled index:(NSUInteger)index;
- (void)setProvokingVertexMode:(NSUInteger)mode;
- (void)setDepthCleared;
- (void)setStencilCleared;
- (void)setCommandDataCorruptModeSPI:(NSUInteger)mode;
- (void)setPointCoordYFlipEnabled:(BOOL)enabled;
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset;
- (void)setColorStoreAction:(MTLStoreAction)storeAction atIndex:(NSUInteger)colorAttachmentIndex;
- (void)setDepthStoreAction:(MTLStoreAction)storeAction;
- (void)setStencilStoreAction:(MTLStoreAction)storeAction;
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index;
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options;
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options;
- (void)setColorResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)dp level:(NSUInteger)lvl atIndex:(NSUInteger)idx;
- (void)setColorResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)dp level:(NSUInteger)lvl yInvert:(BOOL)yInv atIndex:(NSUInteger)idx;
- (void)setFragmentTexture:(id<MTLTexture>)tex atTextureIndex:(NSUInteger)texIdx samplerState:(id<MTLSamplerState>)smp atSamplerIndex:(NSUInteger)smpIdx;
- (void)setFragmentSamplerState:(id<MTLSamplerState>)smp lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)idx;
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)smps lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)range;
- (void)setVertexSamplerState:(id<MTLSamplerState>)smp lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)idx;
- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)smps lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)range;
- (void)setVertexTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range;
- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range;
- (void)useResource:(id<MTLResource>)res usage:(MTLResourceUsage)usage;
- (void)useResource:(id<MTLResource>)res usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages;
- (void)useResources:(const id<MTLResource> *)res count:(NSUInteger)cnt usage:(MTLResourceUsage)usage;
- (void)useResources:(const id<MTLResource> *)res count:(NSUInteger)cnt usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages;
- (void)useHeap:(id<MTLHeap>)heap;
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages;
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)cnt;
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)cnt stages:(MTLRenderStages)stages;
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before;
- (void)memoryBarrierWithResources:(const id<MTLResource> *)res count:(NSUInteger)cnt afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before;
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages;
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages;
- (BOOL)isMemorylessRender;
- (NSUInteger)tileWidth;
- (NSUInteger)tileHeight;
- (void)setAlphaTestReferenceValue:(float)ref;
- (void)setLineWidth:(float)width;
- (void)setVertexAmplificationMode:(NSUInteger)mode value:(NSUInteger)value;
- (void)sampleCountersInBuffer:(id)b atSampleIndex:(NSUInteger)i withBarrier:(BOOL)br;
- (void)addSplitHandler:(void (^)(id, NSUInteger, NSUInteger))handler;
- (void)executeCommandsInBuffer:(id)b withRange:(NSRange)r;
- (void)executeCommandsInBuffer:(id)b indirectBuffer:(id)ib indirectBufferOffset:(NSUInteger)o;
- (void)dispatchThreadsPerTile:(MTLSize)s;
- (void)setThreadgroupMemoryLength:(NSUInteger)l offset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setTileBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setTileBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setTileBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r;
- (void)setTileBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i;
- (void)setTileTexture:(id)t atIndex:(NSUInteger)i;
- (void)setTileTextures:(const id *)t withRange:(NSRange)r;
- (void)setTileSamplerState:(id)s atIndex:(NSUInteger)i;
- (void)setTileSamplerState:(id)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i;
- (void)setTileSamplerStates:(const id *)s withRange:(NSRange)r;
- (void)setTileSamplerStates:(const id *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r;
- (void)setVertexVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setVertexVisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r;
- (void)setFragmentVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setFragmentVisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r;
- (void)setTileVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setTileVisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r;
- (void)setVertexIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setVertexIntersectionFunctionTables:(const id *)t withBufferRange:(NSRange)r;
- (void)setFragmentIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setFragmentIntersectionFunctionTables:(const id *)t withBufferRange:(NSRange)r;
- (void)setTileIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setTileIntersectionFunctionTables:(const id *)t withBufferRange:(NSRange)r;
- (void)setObjectBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setObjectBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setObjectBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r;
- (void)setObjectBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i;
- (void)setObjectTexture:(id)t atIndex:(NSUInteger)i;
- (void)setObjectTextures:(const id *)t withRange:(NSRange)r;
- (void)setObjectSamplerState:(id)s atIndex:(NSUInteger)i;
- (void)setObjectSamplerState:(id)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i;
- (void)setObjectSamplerStates:(const id *)s withRange:(NSRange)r;
- (void)setObjectSamplerStates:(const id *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r;
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)l atIndex:(NSUInteger)i;
- (void)setObjectVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setObjectVisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r;
- (void)setObjectIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setObjectIntersectionFunctionTables:(const id *)t withBufferRange:(NSRange)r;
- (void)setObjectAccelerationStructure:(id)s atBufferIndex:(NSUInteger)i;
- (void)setMeshBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setMeshBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i;
- (void)setMeshBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r;
- (void)setMeshBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i;
- (void)setMeshTexture:(id)t atIndex:(NSUInteger)i;
- (void)setMeshTextures:(const id *)t withRange:(NSRange)r;
- (void)setMeshSamplerState:(id)s atIndex:(NSUInteger)i;
- (void)setMeshSamplerState:(id)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i;
- (void)setMeshSamplerStates:(const id *)s withRange:(NSRange)r;
- (void)setMeshSamplerStates:(const id *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r;
- (void)setMeshVisibleFunctionTable:(id)s atBufferIndex:(NSUInteger)i;
- (void)setMeshVisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r;
- (void)setMeshIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
- (void)setMeshIntersectionFunctionTables:(const id *)t withBufferRange:(NSRange)r;
- (void)setMeshAccelerationStructure:(id)s atBufferIndex:(NSUInteger)i;
- (void)pushDebugGroup:(NSString *)string;
- (void)popDebugGroup;
- (void)insertDebugSignpost:(NSString *)string;
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode;
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state;
- (void)setStencilReferenceValue:(uint32_t)referenceValue;
- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue backReferenceValue:(uint32_t)backReferenceValue;
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a;
- (void)setVertexBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setVertexBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setVertexBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range;
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)idx;
- (void)setFragmentBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setFragmentBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx;
- (void)setFragmentBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range;
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)idx;
- (void)checkDirtyRtTextureRead:(A830DirectMetalTexture *)t;
- (void)prepareTextureForShaderRead:(A830DirectMetalTexture *)t isVertexStage:(BOOL)isVs;
- (BOOL)closePassForSplitForcingStore:(BOOL)forceStore;
- (void)setVertexTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx;
- (void)setFragmentTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx;
- (void)setFragmentTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range;
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)idx;
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)idx;
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range;
- (void)textureBarrier;
- (BOOL)prepareDrawState;
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count;
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount;
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount baseInstance:(NSUInteger)baseInst;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instCount;
- (void)drawPrimitives:(MTLPrimitiveType)type indirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset;
- (void)a830ResolvePrimRestartForIndexType:(uint32_t)nmIdxType outFlags:(uint32_t *)outFlags outIndex:(uint32_t *)outIdx;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset indirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset;
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)indexCount indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instCount baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance;
- (void)endEncoding;
@end
