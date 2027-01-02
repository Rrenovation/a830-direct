// SPDX-License-Identifier: MIT
// A830DirectMetalRenderEncoder 3D/GMEM/SYSMEM pass recording and draw hot path.
#include "A830MetalResources.h"
#include "A830MetalPipelines.h"
#include "A830MetalQueue.h"
#include "A830MetalEncoders.h"
#define A830_PM4_NO_ADRENO_ALIASES 1
#include "a830_pm4/a830_hw_regs.h"

static inline a830_compare_func_t a830MapCmpFunc(uint32_t fn) {
    return (fn <= static_cast<uint32_t>(A830_COMPARE_ALWAYS))
        ? static_cast<a830_compare_func_t>(fn)
        : A830_COMPARE_ALWAYS;
}

static inline a830_stencil_op_t a830MapStencilOp(uint32_t op) {
    return (op <= static_cast<uint32_t>(A830_STENCIL_DEC_WRAP))
        ? static_cast<a830_stencil_op_t>(op)
        : A830_STENCIL_KEEP;
}

static inline a830_blend_op_t a830MapBlendOp(uint32_t op) {
    return (op <= static_cast<uint32_t>(A830_BLEND_OP_MAX))
        ? static_cast<a830_blend_op_t>(op)
        : A830_BLEND_OP_ADD;
}

static inline a830_blend_factor_t a830MapBlendFactor(uint32_t f) {
    return (f <= static_cast<uint32_t>(A830_BLEND_ONE_MINUS_SRC1_ALPHA))
        ? static_cast<a830_blend_factor_t>(f)
        : A830_BLEND_ONE;
}

static inline bool a830RenderPassHasMemoryless(const A830RenderPassBeginPayload &rp,
                                               BOOL hasSepStencil,
                                               const A830RenderPassAttachmentDesc &sepStencil) {
    for (uint32_t i = 0u; i < 8u; ++i) {
        if ((rp.colors[i].flags & A830_ATT_FLAG_MEMORYLESS) != 0u) return true;
    }
    if (rp.has_depth_stencil && (rp.depth_stencil.flags & A830_ATT_FLAG_MEMORYLESS) != 0u) return true;
    if (hasSepStencil && (sepStencil.flags & A830_ATT_FLAG_MEMORYLESS) != 0u) return true;
    return false;
}

static inline BOOL a830EnsureDrawCs(A830DirectMetalCommandBuffer *cb,
                                    A830RenderEncoderState *es,
                                    uint32_t minDwords) {
    if (!es->drawCsCpu) {
        const uint32_t req = (minDwords > 1024u) ? minDwords : 1024u;
        if (!a830CmdBufAllocIb2(cb, req, &es->drawCsCpu, &es->drawCsIova, &es->drawCsCapDw)) {
            return NO;
        }
        es->drawCsFromBump = YES;
        return (a830_pm4_init(&es->drawCsStream, es->drawCsCpu, es->drawCsCapDw, nullptr, es->drawCsIova) == A830_OK);
    }
    if (es->drawCsStream.word_count + minDwords <= es->drawCsCapDw) {
        return YES;
    }
    const uint32_t oldWords = es->drawCsStream.word_count;
    uint32_t newCap = es->drawCsCapDw * 2u;
    const uint32_t minNeed = oldWords + minDwords + 1024u;
    if (newCap < minNeed) newCap = minNeed;
    auto slice = [a830CmdBufQueue(cb) allocIbSlice:newCap forCmdBuf:cb];
    if (!slice.valid()) return NO;
    std::memcpy(slice.cpuPtr, es->drawCsCpu, static_cast<size_t>(oldWords) * sizeof(uint32_t));
    if (a830_pm4_init(&es->drawCsStream, slice.cpuPtr, slice.capacityDwords, nullptr, slice.iova) != A830_OK) {
        return NO;
    }
    es->drawCsStream.word_count = oldWords;
    es->drawCsCpu      = slice.cpuPtr;
    es->drawCsIova     = slice.iova;
    es->drawCsCapDw    = slice.capacityDwords;
    es->drawCsFromBump = NO;
    return YES;
}

static inline void a830RecordScCntlPatch(A830RenderEncoderState *es, uint32_t wordOff) {
    if (es->scCntlPatchCount < 8u && es->scCntlPatchOverflow.empty()) {
        es->scCntlPatchInline[es->scCntlPatchCount++] = wordOff;
    } else {
        if (es->scCntlPatchOverflow.empty()) {
            es->scCntlPatchOverflow.assign(es->scCntlPatchInline, es->scCntlPatchInline + es->scCntlPatchCount);
        }
        es->scCntlPatchOverflow.push_back(wordOff);
        es->scCntlPatchCount++;
    }
}

static inline void a830RecordBarrierPatch(A830RenderEncoderState *es, uint32_t wordOff) {
    const A830MidPassBarrierPatch p{ wordOff };
    if (es->barrierPatchCount < 16u && es->barrierPatchOverflow.empty()) {
        es->barrierPatchInline[es->barrierPatchCount++] = p;
    } else {
        if (es->barrierPatchOverflow.empty()) {
            es->barrierPatchOverflow.assign(es->barrierPatchInline, es->barrierPatchInline + es->barrierPatchCount);
        }
        es->barrierPatchOverflow.push_back(p);
        es->barrierPatchCount++;
    }
}

static inline uint32_t a830RenderModeEnvOverride() {
    static const uint32_t sMode = []() -> uint32_t {
        const char *e = std::getenv("A830_RENDER_MODE");
        if (!e) return 0u;
        if (std::strcmp(e, "sysmem") == 0) return 1u;
        if (std::strcmp(e, "gmem") == 0) return 2u;
        return 0u;
    }();
    return sMode;
}

@implementation A830DirectMetalRenderEncoder

+ (void)initialize {
    a830InitDebugConfig();
    if (self == [A830DirectMetalRenderEncoder class]) {
        attachProtocolIfPresent(self, "MTLRenderCommandEncoder");
        attachProtocolIfPresent(self, "MTLRenderCommandEncoderSPI");
        attachProtocolIfPresent(self, "MTLCommandEncoder");
    }
}

- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf
                               descriptor:(MTLRenderPassDescriptor *)desc {
    self = [super initWithCommandBuffer:reinterpret_cast<id<MTLCommandBuffer>>(cmdBuf)];
    if (!self) return nil;
    // Pooled C++ state is pre-reset (frontCw=YES, cullMode=NONE, instance_count=1, dirtyMask=ALL).
    static_assert(A830_WINDING_CW == 0 && A830_CULL_NONE == 0, "calloc default must match Metal CW winding and CullNone");
    _cmdBuf = cmdBuf;
    A830RenderEncoderState *es = [cmdBuf a830AcquireRenderEncoderState];
    _st = es;

    auto recordRotatedStore = [&](A830DirectMetalTexture *tex) {
        if (!tex || !a830TexIsGpuRotated(tex)) return;
        A830TextureBacking *bk = tex->_backing;
        for (uint32_t k = 0u; k < es->rotStoreCount; ++k) {
            if (es->rotStoreBackings[k] == bk) return;
        }
        if (es->rotStoreCount < 16u) es->rotStoreBackings[es->rotStoreCount++] = bk;
    };

    A830RenderPassBeginPayload rp{};
    A830RenderPassAttachmentDesc resolveDescs[8]{};
    A830RenderPassAttachmentDesc sepStencilDesc{};
    BOOL hasSepStencil = NO;
    uint32_t resolveCount = 0u;
    uint32_t colorCount = 0u;
    uint32_t sampleCount = 1u;

    MTLRenderPassColorAttachmentDescriptorArray *colorArr = desc.colorAttachments;
    MTLRenderPassDepthAttachmentDescriptor *depthAtt = desc.depthAttachment;
    MTLRenderPassStencilAttachmentDescriptor *stencilAtt = desc.stencilAttachment;
    uint32_t rtW = static_cast<uint32_t>(desc.renderTargetWidth);
    uint32_t rtH = static_cast<uint32_t>(desc.renderTargetHeight);

    MTLRenderPassColorAttachmentDescriptor *cas[8]{};
    A830DirectMetalTexture *cTex[8]{};
    NSUInteger cLvl[8]{};
    NSUInteger cSlc[8]{};
    uint32_t cAttW[8]{};
    uint32_t cAttH[8]{};
    for (NSUInteger i = 0; i < 8; ++i) {
        MTLRenderPassColorAttachmentDescriptor *ca = colorArr[i];
        if (!ca) continue;
        id<MTLTexture> rawTex = ca.texture;
        if (!rawTex) continue;
        A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(rawTex);
        const NSUInteger lvl = ca.level;
        const uint32_t w = (t->_width >> lvl) ? static_cast<uint32_t>(t->_width >> lvl) : 1u;
        const uint32_t h = (t->_height >> lvl) ? static_cast<uint32_t>(t->_height >> lvl) : 1u;
        rtW = (rtW == 0u || w < rtW) ? w : rtW;
        rtH = (rtH == 0u || h < rtH) ? h : rtH;
        cas[i]   = ca;
        cTex[i]  = t;
        cLvl[i]  = lvl;
        cSlc[i]  = ca.slice;
        cAttW[i] = w;
        cAttH[i] = h;
    }

    A830DirectMetalTexture *dTex = nil;
    NSUInteger dLvl = 0, dSlc = 0;
    uint32_t dAttW = 0u, dAttH = 0u;
    if (depthAtt) {
        if (id<MTLTexture> rawD = depthAtt.texture) {
            dTex = reinterpret_cast<A830DirectMetalTexture *>(rawD);
            dLvl = depthAtt.level;
            dSlc = depthAtt.slice;
            dAttW = (dTex->_width >> dLvl) ? static_cast<uint32_t>(dTex->_width >> dLvl) : 1u;
            dAttH = (dTex->_height >> dLvl) ? static_cast<uint32_t>(dTex->_height >> dLvl) : 1u;
            rtW = (rtW == 0u || dAttW < rtW) ? dAttW : rtW;
            rtH = (rtH == 0u || dAttH < rtH) ? dAttH : rtH;
        }
    }

    A830DirectMetalTexture *sTex = nil;
    NSUInteger sLvl = 0, sSlc = 0;
    uint32_t sAttW = 0u, sAttH = 0u;
    if (stencilAtt) {
        if (id<MTLTexture> rawS = stencilAtt.texture) {
            sTex = reinterpret_cast<A830DirectMetalTexture *>(rawS);
            sLvl = stencilAtt.level;
            sSlc = stencilAtt.slice;
            sAttW = (sTex->_width >> sLvl) ? static_cast<uint32_t>(sTex->_width >> sLvl) : 1u;
            sAttH = (sTex->_height >> sLvl) ? static_cast<uint32_t>(sTex->_height >> sLvl) : 1u;
            rtW = (rtW == 0u || sAttW < rtW) ? sAttW : rtW;
            rtH = (rtH == 0u || sAttH < rtH) ? sAttH : rtH;
        }
    }

    for (NSUInteger i = 0; i < 8; ++i) {
        A830DirectMetalTexture *t = cTex[i];
        if (!t) continue;
        MTLRenderPassColorAttachmentDescriptor *ca = cas[i];
        A830TextureBacking *tbk = t->_backing;
        if (i == 0u && __builtin_expect(gA830TraceFilter.active, 0)) {
            es->dbgRt0Sid = tbk->_iosurface ? IOSurfaceGetID(tbk->_iosurface) : 0u;
        }
        const BOOL tMemless = (tbk->_bo.iova == 0ULL);
        const NSUInteger lvl = cLvl[i];
        const NSUInteger slc = cSlc[i];
        const uint32_t attW = cAttW[i];
        const uint32_t attH = cAttH[i];
        const MTLLoadAction loadAct = ca.loadAction;
        const MTLStoreAction storeAct = ca.storeAction;
        const BOOL fullSurface =
            (lvl == 0) && (slc == 0) &&
            (rtW == tbk->_width) && (rtH == tbk->_height) &&
            (attW == tbk->_width) && (attH == tbk->_height);
        const BOOL fullClearCover = (loadAct == MTLLoadActionClear) && fullSurface;
        const BOOL canPromote = fullSurface &&
                                (loadAct == MTLLoadActionClear || loadAct == MTLLoadActionDontCare);
        [t a830PrepareWriteOnCommandBuffer:cmdBuf
                             fullOverwrite:fullClearCover
                                canPromote:canPromote
                                loadAction:loadAct];
        if (storeAct != MTLStoreActionDontCare) {
            [t a830NoteGpuWriteOnCommandBuffer:cmdBuf];
            recordRotatedStore(t);
        }
        const uint32_t attSamples = tbk->_sampleCount ? static_cast<uint32_t>(tbk->_sampleCount) : 1u;
        if (attSamples > sampleCount) sampleCount = attSamples;
        uint32_t pitch = a830TexBasePitch(t);
        const uint64_t tBaseIova = tMemless ? 0ULL : a830TexBaseIova(t);
        const uint64_t tBaseSize = tMemless ? 0ULL : a830TexBaseSize(t);
        const uint64_t byteOff = tMemless ? 0ULL : [t a830OffsetForLevel:lvl slice:slc outPitch:&pitch];
        const uint64_t attVa = (tBaseIova != 0ULL) ? (tBaseIova + byteOff) : 0ULL;
        const uint64_t rootVa = tMemless ? 0ULL : tbk->_bo.iova;
        if (rootVa != 0ULL && es->ownRtCount < 8u) {
            es->ownRtStore[es->ownRtCount] = (storeAct != MTLStoreActionDontCare) ? YES : NO;
            es->ownRtIovas[es->ownRtCount++] = rootVa;
        }
        auto &dst = rp.colors[i];
        dst.va           = attVa;
        dst.size_bytes   = (tBaseSize > byteOff) ? (tBaseSize - byteOff) : 0ULL;
        dst.width        = attW;
        dst.height       = attH;
        dst.stride_bytes = pitch;
        dst.pixel_format = t->_nmPixelFormat;
        dst.layout       = a830TexEffectiveLayout(t);
        dst.load_action  = (loadAct == MTLLoadActionClear) ? A830_LOAD_ACTION_CLEAR :
                           (loadAct == MTLLoadActionLoad)  ? A830_LOAD_ACTION_LOAD :
                                                             A830_LOAD_ACTION_DONT_CARE;
        const BOOL wantsResolve = (storeAct == MTLStoreActionMultisampleResolve ||
                                   storeAct == MTLStoreActionStoreAndMultisampleResolve);
        id<MTLTexture> rawRes = wantsResolve ? ca.resolveTexture : nil;
        const BOOL hasResTex = (rawRes != nil);
        if (hasResTex) {
            A830DirectMetalTexture *rt = reinterpret_cast<A830DirectMetalTexture *>(rawRes);
            A830TextureBacking *rbk = rt->_backing;
            const NSUInteger rlvl = ca.resolveLevel;
            const NSUInteger rslc = ca.resolveSlice;
            const uint32_t rW   = (rt->_width >> rlvl) ? static_cast<uint32_t>(rt->_width >> rlvl) : 1u;
            const uint32_t rH   = (rt->_height >> rlvl) ? static_cast<uint32_t>(rt->_height >> rlvl) : 1u;
            const BOOL fullResolve = (rlvl == 0 && rslc == 0 &&
                                      rtW == rbk->_width && rtH == rbk->_height &&
                                      rW == rbk->_width && rH == rbk->_height);
            [rt a830PrepareWriteOnCommandBuffer:cmdBuf
                                  fullOverwrite:NO
                                     canPromote:fullResolve
                                     loadAction:MTLLoadActionDontCare];
            uint32_t rpitch = a830TexBasePitch(rt);
            const uint64_t rtBaseIova = a830TexBaseIova(rt);
            const uint64_t rtBaseSize = a830TexBaseSize(rt);
            const uint64_t rOff = [rt a830OffsetForLevel:rlvl slice:rslc outPitch:&rpitch];
            const uint64_t rVa  = rtBaseIova ? (rtBaseIova + rOff) : 0ULL;
            if (rbk->_bo.iova != 0ULL && es->resolveRtCount < 8u) es->resolveRtIovas[es->resolveRtCount++] = rbk->_bo.iova;
            auto &rd = resolveDescs[resolveCount++];
            rd.va           = rVa;
            rd.size_bytes   = (rtBaseSize > rOff) ? (rtBaseSize - rOff) : 0ULL;
            rd.width        = rW;
            rd.height       = rH;
            rd.stride_bytes = rpitch;
            rd.pixel_format = rt->_nmPixelFormat;
            rd.layout       = a830TexEffectiveLayout(rt);
            rd.sample_count = 1u;
            dst.flags      |= A830_ATT_FLAG_HAS_RESOLVE_TARGET;
            dst.store_action = (storeAct == MTLStoreActionStoreAndMultisampleResolve && !tMemless)
                                   ? A830_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE
                                   : A830_STORE_ACTION_MULTISAMPLE_RESOLVE;
            [rt a830NoteGpuWriteOnCommandBuffer:cmdBuf];
            recordRotatedStore(rt);
            a830RetainResourceFast(cmdBuf, rt);
        } else {
            dst.store_action = (storeAct == MTLStoreActionDontCare) ? A830_STORE_ACTION_DONT_CARE :
                                                                      A830_STORE_ACTION_STORE;
        }
        dst.sample_count = tbk->_sampleCount ? static_cast<uint32_t>(tbk->_sampleCount) : sampleCount;
        if (tMemless) {
            dst.flags |= A830_ATT_FLAG_MEMORYLESS;
            if (dst.load_action == A830_LOAD_ACTION_LOAD) dst.load_action = A830_LOAD_ACTION_DONT_CARE;
            if (!hasResTex) dst.store_action = A830_STORE_ACTION_DONT_CARE;
        }
        if (loadAct == MTLLoadActionClear) {
            const MTLClearColor clr = ca.clearColor;
            const float cc[4] = {
                static_cast<float>(clr.red),
                static_cast<float>(clr.green),
                static_cast<float>(clr.blue),
                static_cast<float>(clr.alpha),
            };
            std::memcpy(dst.clear_value, cc, sizeof(cc));
        }
        colorCount = static_cast<uint32_t>(i + 1u);
        a830RetainResourceFast(cmdBuf, t);
    }

    if (dTex) {
        A830TextureBacking *dbk = dTex->_backing;
        if (__builtin_expect(gA830TraceFilter.active, 0)) {
            es->dbgDsSid = dbk->_iosurface ? IOSurfaceGetID(dbk->_iosurface) : 0u;
        }
        const BOOL dMemless = (dbk->_bo.iova == 0ULL);
        const MTLLoadAction dLoadAct = depthAtt.loadAction;
        const MTLStoreAction dStoreAct = depthAtt.storeAction;
        const uint32_t dSamples = dbk->_sampleCount ? static_cast<uint32_t>(dbk->_sampleCount) : 1u;
        if (dSamples > sampleCount) sampleCount = dSamples;
        uint32_t pitch = a830TexBasePitch(dTex);
        const uint64_t dBaseIova = dMemless ? 0ULL : a830TexBaseIova(dTex);
        const uint64_t dBaseSize = dMemless ? 0ULL : a830TexBaseSize(dTex);
        const uint64_t byteOff = dMemless ? 0ULL : [dTex a830OffsetForLevel:dLvl slice:dSlc outPitch:&pitch];
        rp.has_depth_stencil          = 1u;
        rp.depth_stencil.va           = dBaseIova ? (dBaseIova + byteOff) : 0ULL;
        es->depthRtRootIova           = dMemless ? 0ULL : dbk->_bo.iova;
        rp.depth_stencil.size_bytes   = (dBaseSize > byteOff) ? (dBaseSize - byteOff) : 0ULL;
        rp.depth_stencil.width        = dAttW;
        rp.depth_stencil.height       = dAttH;
        rp.depth_stencil.stride_bytes = pitch;
        rp.depth_stencil.pixel_format = dTex->_nmPixelFormat;
        rp.depth_stencil.layout       = (dbk->_layout.tile_mode == A830_TILE_6_3) ? A830_LAYOUT_TILED_6_3 : A830_LAYOUT_LINEAR;
        rp.depth_stencil.load_action  = (dLoadAct == MTLLoadActionClear) ? A830_LOAD_ACTION_CLEAR :
                                        (dLoadAct == MTLLoadActionLoad)  ? A830_LOAD_ACTION_LOAD :
                                                                           A830_LOAD_ACTION_DONT_CARE;
        rp.depth_stencil.store_action = (dStoreAct == MTLStoreActionDontCare) ? A830_STORE_ACTION_DONT_CARE :
                                                                                A830_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = dbk->_sampleCount ? static_cast<uint32_t>(dbk->_sampleCount) : sampleCount;
        if (dMemless) {
            rp.depth_stencil.flags |= A830_ATT_FLAG_MEMORYLESS;
            if (rp.depth_stencil.load_action == A830_LOAD_ACTION_LOAD) rp.depth_stencil.load_action = A830_LOAD_ACTION_DONT_CARE;
            rp.depth_stencil.store_action = A830_STORE_ACTION_DONT_CARE;
        }
        if (sTex) {
            A830TextureBacking *sbk = sTex->_backing;
            const BOOL sMemless = (sbk->_bo.iova == 0ULL);
            const MTLLoadAction sLoadAct = stencilAtt.loadAction;
            const MTLStoreAction sStoreAct = stencilAtt.storeAction;
            uint32_t sLoad = (sLoadAct == MTLLoadActionClear) ? A830_LOAD_ACTION_CLEAR :
                             (sLoadAct == MTLLoadActionLoad)  ? A830_LOAD_ACTION_LOAD :
                                                                A830_LOAD_ACTION_DONT_CARE;
            if (sMemless && sLoad == A830_LOAD_ACTION_LOAD) sLoad = A830_LOAD_ACTION_DONT_CARE;
            const uint32_t sStore = (sStoreAct == MTLStoreActionDontCare || sMemless)
                                        ? A830_STORE_ACTION_DONT_CARE : A830_STORE_ACTION_STORE;
            rp.depth_stencil.flags |= A830_ATT_FLAG_HAS_STENCIL_ACTIONS |
                                      A830_ATT_FLAG_HAS_SEPARATE_STENCIL |
                                      ((sLoad & A830_ATT_FLAG_STENCIL_LOAD_MASK) << A830_ATT_FLAG_STENCIL_LOAD_SHIFT) |
                                      ((sStore & A830_ATT_FLAG_STENCIL_STORE_MASK) << A830_ATT_FLAG_STENCIL_STORE_SHIFT);
            if (sLoadAct == MTLLoadActionClear) {
                rp.stencil_clear_value = stencilAtt.clearStencil & 0xFFu;
            }

            sepStencilDesc = A830RenderPassAttachmentDesc{};
            sepStencilDesc.width        = sAttW;
            sepStencilDesc.height       = sAttH;
            sepStencilDesc.pixel_format = A830_CB_FMT_STENCIL8;
            sepStencilDesc.layout       = (sbk->_layout.tile_mode == A830_TILE_6_3) ? A830_LAYOUT_TILED_6_3 : A830_LAYOUT_LINEAR;
            sepStencilDesc.load_action  = sLoad;
            sepStencilDesc.store_action = sStore;
            sepStencilDesc.sample_count = sbk->_sampleCount ? static_cast<uint32_t>(sbk->_sampleCount) : sampleCount;
            if (sMemless) {
                sepStencilDesc.flags |= A830_ATT_FLAG_MEMORYLESS;
            } else if (sbk == dbk && sbk->_plane1Offset != 0ULL) {
                const uint32_t sPitch = sbk->_plane1BytesPerRow ? sbk->_plane1BytesPerRow : ((sAttW + 63u) & ~63u);
                const uint64_t sSliceStride = sbk->_layout.layer_size ? sbk->_layout.layer_size
                                                                       : ((static_cast<uint64_t>(sbk->_height) * sPitch + 4095ULL) & ~4095ULL);
                const uint64_t sOff = sbk->_plane1Offset + static_cast<uint64_t>(sSlc) * sSliceStride;
                sepStencilDesc.va           = sbk->_bo.iova ? (sbk->_bo.iova + sOff) : 0ULL;
                sepStencilDesc.size_bytes   = (sbk->_bo.sizeBytes > sOff) ? (sbk->_bo.sizeBytes - sOff) : 0ULL;
                sepStencilDesc.stride_bytes = sPitch;
            } else {
                uint32_t sPitch = a830TexBasePitch(sTex);
                const uint64_t sBaseIova = a830TexBaseIova(sTex);
                const uint64_t sBaseSize = a830TexBaseSize(sTex);
                const uint64_t sOff = [sTex a830OffsetForLevel:sLvl slice:sSlc outPitch:&sPitch];
                sepStencilDesc.va           = sBaseIova ? (sBaseIova + sOff) : 0ULL;
                sepStencilDesc.size_bytes   = (sBaseSize > sOff) ? (sBaseSize - sOff) : 0ULL;
                sepStencilDesc.stride_bytes = sPitch;
            }
            hasSepStencil = YES;
            if (sTex != dTex) a830RetainResourceFast(cmdBuf, sTex);
        }
        if (dLoadAct == MTLLoadActionClear) {
            float cd = static_cast<float>(depthAtt.clearDepth);
            std::memcpy(&rp.depth_stencil.clear_value[0], &cd, sizeof(cd));
        }
        if (!hasSepStencil && dbk->_lrzBo.iova != 0ULL && dLvl == 0 && dSlc == 0 &&
            rp.depth_stencil.load_action == A830_LOAD_ACTION_CLEAR) {
            rp.depth_stencil.flags |= A830_ATT_FLAG_HAS_LRZ;
            rp.depth_stencil.clear_value[2] = static_cast<uint32_t>(dbk->_lrzBo.iova & 0xFFFFFFFFULL);
            rp.depth_stencil.clear_value[3] = static_cast<uint32_t>(dbk->_lrzBo.iova >> 32);
        }
        a830RetainResourceFast(cmdBuf, dTex);
    } else if (sTex) {
        A830TextureBacking *sbk = sTex->_backing;
        if (__builtin_expect(gA830TraceFilter.active, 0)) {
            es->dbgDsSid = sbk->_iosurface ? IOSurfaceGetID(sbk->_iosurface) : 0u;
        }
        const BOOL sMemless = (sbk->_bo.iova == 0ULL);
        const MTLLoadAction sLoadAct = stencilAtt.loadAction;
        const MTLStoreAction sStoreAct = stencilAtt.storeAction;
        const uint32_t sSamples = sbk->_sampleCount ? static_cast<uint32_t>(sbk->_sampleCount) : 1u;
        if (sSamples > sampleCount) sampleCount = sSamples;
        uint32_t pitch = a830TexBasePitch(sTex);
        const uint64_t sBaseIova = sMemless ? 0ULL : a830TexBaseIova(sTex);
        const uint64_t sBaseSize = sMemless ? 0ULL : a830TexBaseSize(sTex);
        const uint64_t byteOff = sMemless ? 0ULL : [sTex a830OffsetForLevel:sLvl slice:sSlc outPitch:&pitch];
        rp.has_depth_stencil          = 1u;
        rp.depth_stencil.va           = sBaseIova ? (sBaseIova + byteOff) : 0ULL;
        es->depthRtRootIova           = sMemless ? 0ULL : sbk->_bo.iova;
        rp.depth_stencil.size_bytes   = (sBaseSize > byteOff) ? (sBaseSize - byteOff) : 0ULL;
        rp.depth_stencil.width        = sAttW;
        rp.depth_stencil.height       = sAttH;
        rp.depth_stencil.stride_bytes = pitch;
        rp.depth_stencil.pixel_format = A830_CB_FMT_STENCIL8;
        rp.depth_stencil.layout       = (sbk->_layout.tile_mode == A830_TILE_6_3) ? A830_LAYOUT_TILED_6_3 : A830_LAYOUT_LINEAR;
        rp.depth_stencil.load_action  = (sLoadAct == MTLLoadActionClear) ? A830_LOAD_ACTION_CLEAR :
                                        (sLoadAct == MTLLoadActionLoad)  ? A830_LOAD_ACTION_LOAD :
                                                                           A830_LOAD_ACTION_DONT_CARE;
        rp.depth_stencil.store_action = (sStoreAct == MTLStoreActionDontCare) ? A830_STORE_ACTION_DONT_CARE :
                                                                                A830_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = sbk->_sampleCount ? static_cast<uint32_t>(sbk->_sampleCount) : sampleCount;
        if (sMemless) {
            rp.depth_stencil.flags |= A830_ATT_FLAG_MEMORYLESS;
            if (rp.depth_stencil.load_action == A830_LOAD_ACTION_LOAD) rp.depth_stencil.load_action = A830_LOAD_ACTION_DONT_CARE;
            rp.depth_stencil.store_action = A830_STORE_ACTION_DONT_CARE;
        }
        if (sLoadAct == MTLLoadActionClear) {
            rp.stencil_clear_value = stencilAtt.clearStencil & 0xFFu;
        }
        a830RetainResourceFast(cmdBuf, sTex);
    }

    es->rtWidth  = rtW ? rtW : 1u;
    es->rtHeight = rtH ? rtH : 1u;
    rp.color_count   = colorCount;
    rp.render_width  = es->rtWidth;
    rp.render_height = es->rtHeight;
    rp.sample_count  = sampleCount;

    const uint32_t envMode = a830RenderModeEnvOverride();
    const uint32_t ctrl = a830RuntimeCtrlFlags(a830QueueStat(a830CmdBufQueue(cmdBuf)));
    const bool forceSysmem = (ctrl & A830_CTRL_FORCE_SYSMEM) != 0u;
    const bool forceGmem   = (envMode == 2u);
    rp.render_mode = (resolveCount > 0u || sampleCount > 1u) ? A830_RENDER_MODE_GMEM :
                     forceSysmem ? A830_RENDER_MODE_SYSMEM :
                     forceGmem   ? A830_RENDER_MODE_GMEM :
                     ((es->rtWidth >= 64u && es->rtHeight >= 64u) ? A830_RENDER_MODE_GMEM : A830_RENDER_MODE_SYSMEM);

    es->rp = rp;
    es->sepStencil = sepStencilDesc;
    es->hasSepStencil = hasSepStencil;
    es->hasRenderPass = (colorCount > 0u || rp.has_depth_stencil) ? YES : NO;

    es->vpScissor = A830ViewportScissorPayload{};
    es->vpScissor.width          = static_cast<float>(es->rtWidth);
    es->vpScissor.height         = static_cast<float>(es->rtHeight);
    es->vpScissor.znear          = 0.0f;
    es->vpScissor.zfar           = 1.0f;
    es->vpScissor.scissor_w      = es->rtWidth;
    es->vpScissor.scissor_h      = es->rtHeight;
    es->vpScissor.viewport_count = 1u;
    es->drawFast.viewport        = { 0.0, 0.0, static_cast<double>(es->rtWidth), static_cast<double>(es->rtHeight), 0.0, 1.0 };
    es->drawFast.scissor         = { 0u, 0u, es->rtWidth, es->rtHeight };
    es->vpDirty = NO;

    std::memcpy(es->rpResolveDescs, resolveDescs, sizeof(resolveDescs));
    es->rpResolveCount = resolveCount;
    return self;
}

- (void)dealloc {
    if (_st) {
        _st->resetForReuse();
        [a830CmdBufQueue(_cmdBuf) returnRenderEncoderState:_st];
        _st = nullptr;
    }
}

- (id<MTLDevice>)device { return [_cmdBuf device]; }

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {
    A830RenderEncoderState *es = _st;
    if (_ended || !state) return;
    A830DirectMetalRenderPipeline *pso = reinterpret_cast<A830DirectMetalRenderPipeline *>(state);
    if (pso == es->pipeline && es->pipeBound) return;
    es->pipeline = pso;
    es->pipeBound = NO;
    es->vsBindlessDirty = pso->_vsHasBindless;
    es->fsBindlessDirty = pso->_fsHasBindless;
    es->vfdDirty = !pso->_vfdAttrs.empty() ? YES : NO;
    a830RetainResourceFast(_cmdBuf, pso);
}

- (void)setViewport:(MTLViewport)vp {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    const float ox = static_cast<float>(vp.originX);
    const float oy = static_cast<float>(vp.originY);
    const float w  = static_cast<float>(vp.width);
    const float h  = static_cast<float>(vp.height);
    const float zn = static_cast<float>(vp.znear);
    const float zf = static_cast<float>(vp.zfar);
    if (ox == es->vpScissor.origin_x && oy == es->vpScissor.origin_y &&
        w  == es->vpScissor.width    && h  == es->vpScissor.height &&
        zn == es->vpScissor.znear    && zf == es->vpScissor.zfar) {
        return;
    }
    const bool prevFlip = ((es->drawFast.viewport.width < 0.0) != (es->drawFast.viewport.height < 0.0));
    es->vpScissor.origin_x = ox;
    es->vpScissor.origin_y = oy;
    es->vpScissor.width    = w;
    es->vpScissor.height   = h;
    es->vpScissor.znear    = zn;
    es->vpScissor.zfar     = zf;
    es->drawFast.viewport.origin_x = ox;
    es->drawFast.viewport.origin_y = oy;
    es->drawFast.viewport.width    = w;
    es->drawFast.viewport.height   = h;
    es->drawFast.viewport.znear    = zn;
    es->drawFast.viewport.zfar     = zf;
    const bool newFlip = ((es->drawFast.viewport.width < 0.0) != (es->drawFast.viewport.height < 0.0));
    es->dirtyMask |= A830_DRAW_DIRTY_VIEWPORT | ((newFlip != prevFlip) ? A830_DRAW_DIRTY_RAST : 0u);
    es->vpDirty = YES;
    es->hasSubpassScissor = YES;
}

- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (viewports && count > 0) [self setViewport:viewports[0]];
}

- (void)setScissorRect:(MTLScissorRect)sc {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    const uint32_t sx = static_cast<uint32_t>(sc.x);
    const uint32_t sy = static_cast<uint32_t>(sc.y);
    const uint32_t sw = static_cast<uint32_t>(sc.width);
    const uint32_t sh = static_cast<uint32_t>(sc.height);
    if (sx == es->vpScissor.scissor_x && sy == es->vpScissor.scissor_y &&
        sw == es->vpScissor.scissor_w && sh == es->vpScissor.scissor_h) {
        return;
    }
    es->vpScissor.scissor_x = sx;
    es->vpScissor.scissor_y = sy;
    es->vpScissor.scissor_w = sw;
    es->vpScissor.scissor_h = sh;
    es->drawFast.scissor.x      = sx;
    es->drawFast.scissor.y      = sy;
    es->drawFast.scissor.width  = sw;
    es->drawFast.scissor.height = sh;
    es->dirtyMask |= A830_DRAW_DIRTY_SCISSOR;
    es->vpDirty = YES;
    es->hasSubpassScissor = YES;
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (rects && count > 0) [self setScissorRect:rects[0]];
}

- (void)setCullMode:(MTLCullMode)cullMode {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    const uint32_t m = (cullMode == MTLCullModeFront) ? A830_CB_CULL_FRONT :
                       (cullMode == MTLCullModeBack)  ? A830_CB_CULL_BACK : A830_CB_CULL_NONE;
    if (m == es->cullMode) return;
    es->cullMode = m;
    es->drawFast.cull_mode = static_cast<uint8_t>(m);
    es->dirtyMask |= A830_DRAW_DIRTY_RAST;
}

- (void)setFrontFacingWinding:(MTLWinding)winding {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    const BOOL cw = (winding == MTLWindingClockwise) ? YES : NO;
    if (cw == es->frontCw) return;
    es->frontCw = cw;
    es->drawFast.winding = cw ? A830_WINDING_CW : A830_WINDING_CCW;
    es->dirtyMask |= A830_DRAW_DIRTY_RAST;
}

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    if (depthBias == es->depthBias && slopeScale == es->depthSlopeScale && clamp == es->depthBiasClamp) return;
    es->depthBias = depthBias;
    es->depthSlopeScale = slopeScale;
    es->depthBiasClamp = clamp;
    es->drawFast.depth_bias             = depthBias;
    es->drawFast.depth_bias_slope_scale = slopeScale;
    es->drawFast.depth_bias_clamp       = clamp;
    es->dirtyMask |= A830_DRAW_DIRTY_RAST;
}

- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    const BOOL clamp = (depthClipMode == MTLDepthClipModeClamp) ? YES : NO;
    if (clamp == es->depthClamp) return;
    es->depthClamp = clamp;
    es->dirtyMask |= A830_DRAW_DIRTY_RAST;
}

- (void)setDepthClipModeSPI:(NSUInteger)mode {
    [self setDepthClipMode:static_cast<MTLDepthClipMode>(mode)];
}

- (void)setViewportTransformEnabled:(BOOL)enabled {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    const BOOL dis = enabled ? NO : YES;
    if (dis == es->vpXformDisable) return;
    es->vpXformDisable = dis;
    es->dirtyMask |= A830_DRAW_DIRTY_RAST;
}

- (void)setPrimitiveRestartEnabled:(BOOL)enabled {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    es->primitiveRestartMode = enabled ? 2u : 1u;
    es->primitiveRestartHasCustomIndex = NO;
}
- (void)setPrimitiveRestartEnabled:(BOOL)enabled index:(NSUInteger)index {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    es->primitiveRestartMode = enabled ? 2u : 1u;
    es->primitiveRestartHasCustomIndex = enabled ? YES : NO;
    es->primitiveRestartCustomIndex = static_cast<uint32_t>(index);
}
- (void)setProvokingVertexMode:(NSUInteger)mode { (void)mode; }
- (void)setDepthCleared {}
- (void)setStencilCleared {}
- (void)setCommandDataCorruptModeSPI:(NSUInteger)mode { (void)mode; }
- (void)setPointCoordYFlipEnabled:(BOOL)enabled { (void)enabled; }
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset { (void)mode; (void)offset; }
- (void)setColorStoreAction:(MTLStoreAction)storeAction atIndex:(NSUInteger)colorAttachmentIndex {
    A830RenderEncoderState *es = _st;
    if (_ended || colorAttachmentIndex >= 8) return;
    if ((es->rp.colors[colorAttachmentIndex].flags & A830_ATT_FLAG_MEMORYLESS) != 0u) return;
    es->rp.colors[colorAttachmentIndex].store_action =
        (storeAction == MTLStoreActionDontCare) ? A830_STORE_ACTION_DONT_CARE : A830_STORE_ACTION_STORE;
}
- (void)setDepthStoreAction:(MTLStoreAction)storeAction {
    A830RenderEncoderState *es = _st;
    if (_ended || !es->rp.has_depth_stencil) return;
    if ((es->rp.depth_stencil.flags & A830_ATT_FLAG_MEMORYLESS) != 0u) return;
    es->rp.depth_stencil.store_action =
        (storeAction == MTLStoreActionDontCare) ? A830_STORE_ACTION_DONT_CARE : A830_STORE_ACTION_STORE;
}
- (void)setStencilStoreAction:(MTLStoreAction)storeAction {
    A830RenderEncoderState *es = _st;
    if (_ended || !es->rp.has_depth_stencil) return;
    if ((es->rp.depth_stencil.flags & A830_ATT_FLAG_MEMORYLESS) != 0u) return;
    const uint32_t sStore = (storeAction == MTLStoreActionDontCare) ? A830_STORE_ACTION_DONT_CARE : A830_STORE_ACTION_STORE;
    es->rp.depth_stencil.flags &= ~(A830_ATT_FLAG_STENCIL_STORE_MASK << A830_ATT_FLAG_STENCIL_STORE_SHIFT);
    es->rp.depth_stencil.flags |= A830_ATT_FLAG_HAS_STENCIL_ACTIONS | (sStore << A830_ATT_FLAG_STENCIL_STORE_SHIFT);
    if (es->hasSepStencil && (es->sepStencil.flags & A830_ATT_FLAG_MEMORYLESS) == 0u) {
        es->sepStencil.store_action = sStore;
    }
}
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index { (void)options; (void)index; }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options { (void)options; }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options { (void)options; }
- (void)setColorResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)dp level:(NSUInteger)lvl atIndex:(NSUInteger)idx {
    (void)tex; (void)slice; (void)dp; (void)lvl; (void)idx;
}
- (void)setColorResolveTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice depthPlane:(NSUInteger)dp level:(NSUInteger)lvl yInvert:(BOOL)yInv atIndex:(NSUInteger)idx {
    (void)tex; (void)slice; (void)dp; (void)lvl; (void)yInv; (void)idx;
}
- (void)setFragmentTexture:(id<MTLTexture>)tex atTextureIndex:(NSUInteger)texIdx samplerState:(id<MTLSamplerState>)smp atSamplerIndex:(NSUInteger)smpIdx {
    [self setFragmentTexture:tex atIndex:texIdx];
    [self setFragmentSamplerState:smp atIndex:smpIdx];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)smp lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)idx {
    (void)lo; (void)hi;
    [self setFragmentSamplerState:smp atIndex:idx];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)smps lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)range {
    (void)lo; (void)hi;
    [self setFragmentSamplerStates:smps withRange:range];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)smp lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)idx {
    (void)lo; (void)hi;
    [self setVertexSamplerState:smp atIndex:idx];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)smps lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)range {
    (void)lo; (void)hi;
    for (NSUInteger i = 0; i < range.length; ++i) [self setVertexSamplerState:smps[i] atIndex:range.location + i];
}
- (void)setVertexTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) [self setVertexTexture:textures[i] atIndex:range.location + i];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) [self setVertexSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)useResource:(id<MTLResource>)res usage:(MTLResourceUsage)usage { (void)res; (void)usage; }
- (void)useResource:(id<MTLResource>)res usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages { (void)res; (void)usage; (void)stages; }
- (void)useResources:(const id<MTLResource> *)res count:(NSUInteger)cnt usage:(MTLResourceUsage)usage { (void)res; (void)cnt; (void)usage; }
- (void)useResources:(const id<MTLResource> *)res count:(NSUInteger)cnt usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages { (void)res; (void)cnt; (void)usage; (void)stages; }
- (void)useHeap:(id<MTLHeap>)heap { (void)heap; }
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages { (void)heap; (void)stages; }
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)cnt { (void)heaps; (void)cnt; }
- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)cnt stages:(MTLRenderStages)stages { (void)heaps; (void)cnt; (void)stages; }
static inline void a830MapRenderBarrier(MTLBarrierScope scope,
                                        MTLRenderStages after,
                                        MTLRenderStages before,
                                        uint64_t &outSrc,
                                        uint64_t &outDst,
                                        uint32_t &outHints) {
    // MTLBarrierScopeRenderTargets (1 << 2) is marked unavailable in iPhoneOS SDK headers
    // even though Metal bitmask bit 2 represents render targets.
    constexpr NSUInteger kBarrierScopeRenderTargets = (1UL << 2);
    const NSUInteger rawScope = static_cast<NSUInteger>(scope);
    uint32_t hints = 0u;
    if (rawScope & static_cast<NSUInteger>(MTLBarrierScopeTextures)) hints |= 1u;
    if (rawScope & kBarrierScopeRenderTargets)                       hints |= 2u;
    if (rawScope & static_cast<NSUInteger>(MTLBarrierScopeBuffers))  hints |= 4u;
    if (hints == 0u) hints = 7u;

    uint64_t src = 0ULL;
    if (after & MTLRenderStageVertex)   src |= A830_CB_STAGE_VERTEX;
    if (after & MTLRenderStageFragment) src |= A830_CB_STAGE_FRAGMENT;
    if (hints & 2u)                     src |= A830_CB_STAGE_COLOR_OUTPUT | A830_CB_STAGE_DEPTH_STENCIL;
    if (src == 0ULL)                    src = A830_CB_STAGE_VERTEX | A830_CB_STAGE_FRAGMENT | A830_CB_STAGE_COLOR_OUTPUT;

    uint64_t dst = 0ULL;
    if (before & MTLRenderStageVertex)   dst |= A830_CB_STAGE_VERTEX;
    if (before & MTLRenderStageFragment) dst |= A830_CB_STAGE_FRAGMENT;
    if (hints & 2u)                      dst |= A830_CB_STAGE_COLOR_OUTPUT | A830_CB_STAGE_DEPTH_STENCIL;
    if (dst == 0ULL)                     dst = A830_CB_STAGE_VERTEX | A830_CB_STAGE_FRAGMENT;

    outSrc = src;
    outDst = dst;
    outHints = hints;
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    uint64_t src = 0ULL, dst = 0ULL;
    uint32_t hints = 0u;
    a830MapRenderBarrier(scope, after, before, src, dst, hints);
    if (hints & 1u) es->pendingBarrierMask |= A830_BARRIER_TEXTURES;
    if (hints & 2u) es->pendingBarrierMask |= A830_BARRIER_FB_FETCH;
    if (hints & 4u) es->pendingBarrierMask |= A830_BARRIER_BUFFERS;
}
- (void)memoryBarrierWithResources:(const id<MTLResource> *)res count:(NSUInteger)cnt afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    constexpr NSUInteger kBarrierScopeRenderTargets = (1UL << 2);
    NSUInteger scope = 0u;
    for (NSUInteger i = 0; i < cnt; ++i) {
        id<MTLResource> r = res ? res[i] : nil;
        if (!r) continue;
        if ([r isKindOfClass:[A830DirectMetalTexture class]]) {
            A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(r);
            scope |= static_cast<NSUInteger>(MTLBarrierScopeTextures);
            if (t->_usage & MTLTextureUsageRenderTarget) scope |= kBarrierScopeRenderTargets;
        } else {
            scope |= static_cast<NSUInteger>(MTLBarrierScopeBuffers);
        }
    }
    uint64_t src = 0ULL, dst = 0ULL;
    uint32_t hints = 0u;
    a830MapRenderBarrier(static_cast<MTLBarrierScope>(scope), after, before, src, dst, hints);
    if (hints & 1u) es->pendingBarrierMask |= A830_BARRIER_TEXTURES;
    if (hints & 2u) es->pendingBarrierMask |= A830_BARRIER_FB_FETCH;
    if (hints & 4u) es->pendingBarrierMask |= A830_BARRIER_BUFFERS;
}
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages { (void)fence; (void)stages; }
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages { (void)fence; (void)stages; }
- (BOOL)isMemorylessRender { return NO; }
- (NSUInteger)tileWidth { return 0; }
- (NSUInteger)tileHeight { return 0; }
- (void)setAlphaTestReferenceValue:(float)ref { (void)ref; }
- (void)setLineWidth:(float)width { (void)width; }
- (void)setVertexAmplificationMode:(NSUInteger)mode value:(NSUInteger)value { (void)mode; (void)value; }
- (void)sampleCountersInBuffer:(id)b atSampleIndex:(NSUInteger)i withBarrier:(BOOL)br { (void)b; (void)i; (void)br; }
- (void)addSplitHandler:(void (^)(id, NSUInteger, NSUInteger))handler { (void)handler; }
- (void)executeCommandsInBuffer:(id)b withRange:(NSRange)r { (void)b; (void)r; }
- (void)executeCommandsInBuffer:(id)b indirectBuffer:(id)ib indirectBufferOffset:(NSUInteger)o { (void)b; (void)ib; (void)o; }
- (void)dispatchThreadsPerTile:(MTLSize)s { (void)s; }
- (void)setThreadgroupMemoryLength:(NSUInteger)l offset:(NSUInteger)o atIndex:(NSUInteger)i { (void)l; (void)o; (void)i; }
- (void)setTileBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { (void)b; (void)o; (void)i; }
- (void)setTileBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { (void)o; (void)i; }
- (void)setTileBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r { (void)b; (void)o; (void)r; }
- (void)setTileBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { (void)b; (void)l; (void)i; }
- (void)setTileTexture:(id)t atIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setTileTextures:(const id *)t withRange:(NSRange)r { (void)t; (void)r; }
- (void)setTileSamplerState:(id)s atIndex:(NSUInteger)i { (void)s; (void)i; }
- (void)setTileSamplerState:(id)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i { (void)s; (void)lo; (void)hi; (void)i; }
- (void)setTileSamplerStates:(const id *)s withRange:(NSRange)r { (void)s; (void)r; }
- (void)setTileSamplerStates:(const id *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r { (void)s; (void)lo; (void)hi; (void)r; }
- (void)setVertexVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setVertexVisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r { (void)t; (void)r; }
- (void)setFragmentVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setFragmentVisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r { (void)t; (void)r; }
- (void)setTileVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setTileVisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r { (void)t; (void)r; }
- (void)setVertexIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setVertexIntersectionFunctionTables:(const id *)t withBufferRange:(NSRange)r { (void)t; (void)r; }
- (void)setFragmentIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setFragmentIntersectionFunctionTables:(const id *)t withBufferRange:(NSRange)r { (void)t; (void)r; }
- (void)setTileIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setTileIntersectionFunctionTables:(const id *)t withBufferRange:(NSRange)r { (void)t; (void)r; }
- (void)setObjectBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { (void)b; (void)o; (void)i; }
- (void)setObjectBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { (void)o; (void)i; }
- (void)setObjectBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r { (void)b; (void)o; (void)r; }
- (void)setObjectBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { (void)b; (void)l; (void)i; }
- (void)setObjectTexture:(id)t atIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setObjectTextures:(const id *)t withRange:(NSRange)r { (void)t; (void)r; }
- (void)setObjectSamplerState:(id)s atIndex:(NSUInteger)i { (void)s; (void)i; }
- (void)setObjectSamplerState:(id)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i { (void)s; (void)lo; (void)hi; (void)i; }
- (void)setObjectSamplerStates:(const id *)s withRange:(NSRange)r { (void)s; (void)r; }
- (void)setObjectSamplerStates:(const id *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r { (void)s; (void)lo; (void)hi; (void)r; }
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)l atIndex:(NSUInteger)i { (void)l; (void)i; }
- (void)setObjectVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setObjectVisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r { (void)t; (void)r; }
- (void)setObjectIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setObjectIntersectionFunctionTables:(const id *)t withBufferRange:(NSRange)r { (void)t; (void)r; }
- (void)setObjectAccelerationStructure:(id)s atBufferIndex:(NSUInteger)i { (void)s; (void)i; }
- (void)setMeshBuffer:(id)b offset:(NSUInteger)o atIndex:(NSUInteger)i { (void)b; (void)o; (void)i; }
- (void)setMeshBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i { (void)o; (void)i; }
- (void)setMeshBuffers:(const id *)b offsets:(const NSUInteger *)o withRange:(NSRange)r { (void)b; (void)o; (void)r; }
- (void)setMeshBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { (void)b; (void)l; (void)i; }
- (void)setMeshTexture:(id)t atIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setMeshTextures:(const id *)t withRange:(NSRange)r { (void)t; (void)r; }
- (void)setMeshSamplerState:(id)s atIndex:(NSUInteger)i { (void)s; (void)i; }
- (void)setMeshSamplerState:(id)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i { (void)s; (void)lo; (void)hi; (void)i; }
- (void)setMeshSamplerStates:(const id *)s withRange:(NSRange)r { (void)s; (void)r; }
- (void)setMeshSamplerStates:(const id *)s lodMinClamps:(const float *)lo lodMaxClamps:(const float *)hi withRange:(NSRange)r { (void)s; (void)lo; (void)hi; (void)r; }
- (void)setMeshVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setMeshVisibleFunctionTables:(const id *)t withBufferRange:(NSRange)r { (void)t; (void)r; }
- (void)setMeshIntersectionFunctionTable:(id)t atBufferIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setMeshIntersectionFunctionTables:(const id *)t withBufferRange:(NSRange)r { (void)t; (void)r; }
- (void)setMeshAccelerationStructure:(id)s atBufferIndex:(NSUInteger)i { (void)s; (void)i; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)setTriangleFillMode:(MTLTriangleFillMode)mode { (void)mode; }

- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {
    A830RenderEncoderState *es = _st;
    if (_ended || !state) return;
    A830DirectMetalDepthStencilState *ds = reinterpret_cast<A830DirectMetalDepthStencilState *>(state);
    A830DepthStencilPayload next = ds->_payload;
    next.stencil_ref = (es->stencilRefFront & 0xFFu) | ((es->stencilRefBack & 0xFFu) << 8u);
    if (es->hasDsState && std::memcmp(&next, &es->dsPayload, sizeof(next)) == 0) return;
    es->dsPayload = next;
    es->hasDsState = YES;
    const bool hasD = es->rp.has_depth_stencil && es->rp.depth_stencil.pixel_format != A830_CB_FMT_NONE &&
                      es->rp.depth_stencil.pixel_format != A830_CB_FMT_STENCIL8;
    const bool hasS = es->hasSepStencil ||
                      (es->rp.has_depth_stencil && es->rp.depth_stencil.pixel_format == A830_CB_FMT_STENCIL8);
    a830_depth_stencil_compact_t dsd{};
    dsd.depth_test_enable  = hasD ? static_cast<uint8_t>(next.depth_test_enable) : 0u;
    dsd.depth_write_enable = hasD ? static_cast<uint8_t>(next.depth_write_enable) : 0u;
    dsd.depth_compare_func = static_cast<uint8_t>(a830MapCmpFunc(next.depth_compare_func));
    dsd.stencil_test_enable = hasS ? static_cast<uint8_t>(next.stencil_enable) : 0u;
    const bool fv = (next.stencil_front_word & (1u << 16u)) != 0u;
    const bool bv = (next.stencil_back_word & (1u << 16u)) != 0u;
    dsd.front.compare_func          = static_cast<uint8_t>(fv ? a830MapCmpFunc(next.stencil_front_word & 0x7u) : A830_COMPARE_ALWAYS);
    dsd.front.stencil_fail_op       = static_cast<uint8_t>(fv ? a830MapStencilOp((next.stencil_front_word >> 4u) & 0x7u) : A830_STENCIL_KEEP);
    dsd.front.depth_stencil_pass_op = static_cast<uint8_t>(fv ? a830MapStencilOp((next.stencil_front_word >> 8u) & 0x7u) : A830_STENCIL_KEEP);
    dsd.front.depth_fail_op         = static_cast<uint8_t>(fv ? a830MapStencilOp((next.stencil_front_word >> 12u) & 0x7u) : A830_STENCIL_KEEP);
    dsd.front.read_mask             = static_cast<uint8_t>(next.stencil_read_write_mask & 0xFFu);
    dsd.front.write_mask            = static_cast<uint8_t>((next.stencil_read_write_mask >> 16u) & 0xFFu);
    dsd.back.compare_func           = static_cast<uint8_t>(bv ? a830MapCmpFunc(next.stencil_back_word & 0x7u) : A830_COMPARE_ALWAYS);
    dsd.back.stencil_fail_op        = static_cast<uint8_t>(bv ? a830MapStencilOp((next.stencil_back_word >> 4u) & 0x7u) : A830_STENCIL_KEEP);
    dsd.back.depth_stencil_pass_op  = static_cast<uint8_t>(bv ? a830MapStencilOp((next.stencil_back_word >> 8u) & 0x7u) : A830_STENCIL_KEEP);
    dsd.back.depth_fail_op          = static_cast<uint8_t>(bv ? a830MapStencilOp((next.stencil_back_word >> 12u) & 0x7u) : A830_STENCIL_KEEP);
    dsd.back.read_mask              = static_cast<uint8_t>((next.stencil_read_write_mask >> 8u) & 0xFFu);
    dsd.back.write_mask             = static_cast<uint8_t>((next.stencil_read_write_mask >> 24u) & 0xFFu);
    if (std::memcmp(&es->drawFast.depth_stencil, &dsd, sizeof(dsd)) != 0) {
        es->drawFast.depth_stencil = dsd;
        es->dirtyMask |= A830_DRAW_DIRTY_DEPTH_STENCIL | A830_DRAW_DIRTY_LRZ_VRS;
    }
    if (es->drawFast.stencil_ref_front != es->stencilRefFront || es->drawFast.stencil_ref_back != es->stencilRefBack) {
        es->drawFast.stencil_ref_front = es->stencilRefFront;
        es->drawFast.stencil_ref_back  = es->stencilRefBack;
        es->dirtyMask |= A830_DRAW_DIRTY_STENCIL_REF;
    }
    a830RetainResourceFast(_cmdBuf, ds);
}

- (void)setStencilReferenceValue:(uint32_t)referenceValue {
    [self setStencilFrontReferenceValue:referenceValue backReferenceValue:referenceValue];
}

- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue
                   backReferenceValue:(uint32_t)backReferenceValue {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    const uint32_t f = frontReferenceValue & 0xFFu;
    const uint32_t b = backReferenceValue & 0xFFu;
    if (f == es->stencilRefFront && b == es->stencilRefBack) return;
    es->stencilRefFront = f;
    es->stencilRefBack  = b;
    es->drawFast.stencil_ref_front = f;
    es->drawFast.stencil_ref_back  = b;
    if (es->hasDsState) {
        es->dsPayload.stencil_ref = f | (b << 8u);
        es->dirtyMask |= A830_DRAW_DIRTY_STENCIL_REF;
    }
}

- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    if (es->hasBlendColor && r == es->blendR && g == es->blendG && b == es->blendB && a == es->blendA) return;
    es->blendR = r; es->blendG = g; es->blendB = b; es->blendA = a;
    es->hasBlendColor = YES;
    es->drawFast.blend_color[0] = r;
    es->drawFast.blend_color[1] = g;
    es->drawFast.blend_color[2] = b;
    es->drawFast.blend_color[3] = a;
    es->dirtyMask |= A830_DRAW_DIRTY_BLEND_CONST;
}

- (void)setVertexBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    A830RenderEncoderState *es = _st;
    if (_ended || idx >= 32) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buf);
    const uint64_t baseVa = b ? b->_bo.iova : 0ULL;
    const uint64_t baseSz = b ? b->_length : 0ULL;
    const uint8_t *baseCpu = b ? reinterpret_cast<const uint8_t *>(b->_bo.cpuPtr) : nullptr;
    const uint64_t va = baseVa ? (baseVa + off) : 0ULL;
    const uint64_t sz = (baseSz > off) ? (baseSz - off) : 0ULL;
    const uint8_t *cpu = (baseCpu && baseSz > off) ? (baseCpu + off) : nullptr;
    es->vsBufBaseIovas[idx] = baseVa;
    es->vsBufBaseSizes[idx] = baseSz;
    es->vsBufBaseCpu[idx]   = baseCpu;
    if (es->vsBufIovas[idx] != va || es->vsBufSizes[idx] != sz || es->vsBufCpu[idx] != cpu) {
        es->vsBufIovas[idx] = va;
        es->vsBufSizes[idx] = sz;
        es->vsBufCpu[idx]   = cpu;
        es->vsBindlessDirty = YES;
        es->vfdDirty = YES;
    }
    if (b) {
        es->vsBufMask |= (1u << idx);
        a830RetainResourceFast(_cmdBuf, b);
    } else {
        es->vsBufMask &= ~(1u << idx);
    }
}

- (void)setVertexBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    A830RenderEncoderState *es = _st;
    if (_ended || idx >= 32 || es->vsBufBaseIovas[idx] == 0ULL) return;
    const uint64_t va = es->vsBufBaseIovas[idx] + off;
    const uint64_t sz = (es->vsBufBaseSizes[idx] > off) ? (es->vsBufBaseSizes[idx] - off) : 0ULL;
    const uint8_t *cpu = (es->vsBufBaseCpu[idx] && es->vsBufBaseSizes[idx] > off) ? (es->vsBufBaseCpu[idx] + off) : nullptr;
    if (es->vsBufIovas[idx] != va || es->vsBufSizes[idx] != sz || es->vsBufCpu[idx] != cpu) {
        es->vsBufIovas[idx] = va;
        es->vsBufSizes[idx] = sz;
        es->vsBufCpu[idx]   = cpu;
        es->vsBindlessDirty = YES;
        es->vfdDirty = YES;
    }
}

- (void)setVertexBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)idx {
    A830RenderEncoderState *es = _st;
    if (_ended || idx >= 32 || !bytes || length == 0) return;
    const uint64_t sb0 = a830ProfEnabled() ? nowNs() : 0ULL;
    void *dst = nullptr;
    const uint64_t va = a830AllocCmdBufScratch(_cmdBuf, static_cast<uint32_t>(length), &dst);
    if (va && dst) std::memcpy(dst, bytes, length);
    es->vsBufBaseIovas[idx] = va;
    es->vsBufBaseSizes[idx] = length;
    es->vsBufBaseCpu[idx]   = nullptr;
    es->vsBufIovas[idx] = va;
    es->vsBufSizes[idx] = length;
    es->vsBufCpu[idx]   = nullptr;
    es->vsBufMask |= (1u << idx);
    es->vsBindlessDirty = YES;
    es->vfdDirty = YES;
    if (sb0) {
        gA830Prof.setBytesCalls.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.setBytesNs.fetch_add(nowNs() - sb0, std::memory_order_relaxed);
    }
}

- (void)setFragmentBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    A830RenderEncoderState *es = _st;
    if (_ended || idx >= 32) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buf);
    const uint64_t baseVa = b ? b->_bo.iova : 0ULL;
    const uint64_t baseSz = b ? b->_length : 0ULL;
    const uint8_t *baseCpu = b ? reinterpret_cast<const uint8_t *>(b->_bo.cpuPtr) : nullptr;
    const uint64_t va = baseVa ? (baseVa + off) : 0ULL;
    const uint64_t sz = (baseSz > off) ? (baseSz - off) : 0ULL;
    const uint8_t *cpu = (baseCpu && baseSz > off) ? (baseCpu + off) : nullptr;
    es->fsBufBaseIovas[idx] = baseVa;
    es->fsBufBaseSizes[idx] = baseSz;
    es->fsBufBaseCpu[idx]   = baseCpu;
    if (es->fsBufIovas[idx] != va || es->fsBufSizes[idx] != sz || es->fsBufCpu[idx] != cpu) {
        es->fsBufIovas[idx] = va;
        es->fsBufSizes[idx] = sz;
        es->fsBufCpu[idx]   = cpu;
        es->fsBindlessDirty = YES;
    }
    if (b) {
        es->fsBufMask |= (1u << idx);
        a830RetainResourceFast(_cmdBuf, b);
    } else {
        es->fsBufMask &= ~(1u << idx);
    }
}

- (void)setFragmentBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    A830RenderEncoderState *es = _st;
    if (_ended || idx >= 32 || es->fsBufBaseIovas[idx] == 0ULL) return;
    const uint64_t va = es->fsBufBaseIovas[idx] + off;
    const uint64_t sz = (es->fsBufBaseSizes[idx] > off) ? (es->fsBufBaseSizes[idx] - off) : 0ULL;
    const uint8_t *cpu = (es->fsBufBaseCpu[idx] && es->fsBufBaseSizes[idx] > off) ? (es->fsBufBaseCpu[idx] + off) : nullptr;
    if (es->fsBufIovas[idx] != va || es->fsBufSizes[idx] != sz || es->fsBufCpu[idx] != cpu) {
        es->fsBufIovas[idx] = va;
        es->fsBufSizes[idx] = sz;
        es->fsBufCpu[idx]   = cpu;
        es->fsBindlessDirty = YES;
    }
}

- (void)setFragmentBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)idx {
    A830RenderEncoderState *es = _st;
    if (_ended || idx >= 32 || !bytes || length == 0) return;
    const uint64_t sb0 = a830ProfEnabled() ? nowNs() : 0ULL;
    void *dst = nullptr;
    const uint64_t va = a830AllocCmdBufScratch(_cmdBuf, static_cast<uint32_t>(length), &dst);
    if (va && dst) std::memcpy(dst, bytes, length);
    es->fsBufBaseIovas[idx] = va;
    es->fsBufBaseSizes[idx] = length;
    es->fsBufBaseCpu[idx]   = nullptr;
    es->fsBufIovas[idx] = va;
    es->fsBufSizes[idx] = length;
    es->fsBufCpu[idx]   = nullptr;
    es->fsBufMask |= (1u << idx);
    es->fsBindlessDirty = YES;
    if (sb0) {
        gA830Prof.setBytesCalls.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.setBytesNs.fetch_add(nowNs() - sb0, std::memory_order_relaxed);
    }
}

- (void)checkDirtyRtTextureRead:(A830DirectMetalTexture *)t {
    A830RenderEncoderState *es = _st;
    if (!t || es->needPrePassBarrier || !es->hasRenderPass) return;
    const uint64_t tva = [t a830ShaderReadIova];
    if (tva == 0ULL) return;
    for (uint32_t k = 0u; k < es->ownRtCount; ++k) {
        if (es->ownRtIovas[k] == tva) return; // Self-RT read uses fb-fetch path
    }
    if ([_cmdBuf isDirtyRtIova:tva]) {
        es->needPrePassBarrier = YES;
        es->prePassBarrierHasDepth = a830CmdBufDirtyRtHasDepth(_cmdBuf) ? YES : NO;
        [_cmdBuf clearDirtyRts];
    }
}

// Plan, patch draw_cs (IB2), and stitch the current pass onto the CB's single direct IB1 stream.
- (BOOL)closePassForSplitForcingStore:(BOOL)forceStore {
    A830RenderEncoderState *es = _st;
    if (!es->hasRenderPass) return NO;
    A830RenderPassBeginPayload rpToEmit = es->rp;
    A830RenderPassAttachmentDesc sepSt = es->sepStencil;
    if (forceStore) {
        for (uint32_t i = 0u; i < 8u; ++i) {
            if (rpToEmit.colors[i].pixel_format != A830_CB_FMT_NONE &&
                (rpToEmit.colors[i].flags & A830_ATT_FLAG_MEMORYLESS) == 0u &&
                rpToEmit.colors[i].store_action == A830_STORE_ACTION_DONT_CARE) {
                rpToEmit.colors[i].store_action = A830_STORE_ACTION_STORE;
            }
        }
        if (rpToEmit.has_depth_stencil && rpToEmit.depth_stencil.pixel_format != A830_CB_FMT_NONE &&
            (rpToEmit.depth_stencil.flags & A830_ATT_FLAG_MEMORYLESS) == 0u &&
            rpToEmit.depth_stencil.store_action == A830_STORE_ACTION_DONT_CARE) {
            rpToEmit.depth_stencil.store_action = A830_STORE_ACTION_STORE;
        }
        if (es->hasSepStencil && (sepSt.flags & A830_ATT_FLAG_MEMORYLESS) == 0u &&
            sepSt.store_action == A830_STORE_ACTION_DONT_CARE) {
            sepSt.store_action = A830_STORE_ACTION_STORE;
        }
    }

    constexpr uint32_t kMaxDwordsPerIb = 262144u;
    A830RpPassMeta meta{};
    meta.pass_draws                = es->passDrawCount;
    meta.drawn_color_mask          = es->drawnColorMask;
    meta.fb_fetch_mask             = es->fbFetchMask;
    meta.uses_fb_fetch             = es->passUsesFbFetch ? 1u : 0u;
    meta.uses_blend                = es->passUsesBlend ? 1u : 0u;
    meta.has_subpass_scissor       = es->hasSubpassScissor ? 1u : 0u;
    meta.used_sds                  = es->usedSds;
    meta.has_prepass_rb_to_tpl1    = es->needPrePassBarrier ? 1u : 0u;
    meta.prepass_rb_to_tpl1_depth  = es->prePassBarrierHasDepth ? 1u : 0u;
    meta.cmd_words_upper           = es->drawCsWords;

    const bool prof = a830ProfEnabled();
    const uint64_t t0 = prof ? nowNs() : 0ULL;

    A830RpPlanResult plan;
    A830EmitStatus st = a830_rp_build_and_plan(
        &rpToEmit, es->rpResolveDescs, es->rpResolveCount,
        es->hasSepStencil ? &sepSt : nullptr, &meta, kMaxDwordsPerIb, &plan);
    const A830StatPage *stPage = a830QueueStat(a830CmdBufQueue(_cmdBuf));
    if (st != A830_EMIT_OK) {
        a830NoteErrorOnce("rp-plan", static_cast<NSInteger>(st),
                          "st=%d rt=%ux%u draws=%u", static_cast<int>(st),
                          rpToEmit.render_width, rpToEmit.render_height, meta.pass_draws);
        if ((a830RuntimeCtrlFlags(stPage) & A830_CTRL_EMIT_DUMP) != 0u) {
            a830DebugDumpIbFail(static_cast<int>(st), 0u, 0u, 1u, meta.pass_draws,
                                kMaxDwordsPerIb, 1ULL, _cmdBuf->_directIb1SegIova,
                                _cmdBuf->_directIb1Stream.words, _cmdBuf->_directIb1Stream.word_count,
                                es->drawCsCpu, es->drawCsWords, stPage);
        }
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal render pass planning failed"];
        return NO;
    }

    if (es->drawCsWords > 0u) {
        if (es->fbSlabCpu != nullptr) {
            uint32_t validMask = 0u;
            st = a830_rp_build_fbfetch_slab(&plan, es->fbSlabCpu, &validMask);
            if (st != A830_EMIT_OK) {
                a830NoteErrorOnce("rp-fbfetch", static_cast<NSInteger>(st), "st=%d", static_cast<int>(st));
                [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                    detail:@"A830DirectMetal fb_fetch slab pack failed"];
                return NO;
            }
        }
        if (es->scCntlPatchCount > 0u || es->barrierPatchCount > 0u) {
            const uint32_t *scPtr = es->scCntlPatchOverflow.empty()
                ? es->scCntlPatchInline : es->scCntlPatchOverflow.data();
            const A830MidPassBarrierPatch *barPtr = es->barrierPatchOverflow.empty()
                ? es->barrierPatchInline : es->barrierPatchOverflow.data();
            a830_rp_patch_draw_cs(es->drawCsCpu, es->drawCsWords, plan.use_gmem,
                                  scPtr, es->scCntlPatchCount, barPtr, es->barrierPatchCount);
        }
        if (es->drawCsFromBump) {
            a830CmdBufCommitIb2(_cmdBuf, es->drawCsWords);
        }
    }

    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
    A830RpBinningInput bin{};
    const uint32_t ctrl = a830RuntimeCtrlFlags(stPage);
    bin.total_verts        = es->totalVerts;
    // GMEM fb_fetch mid-pass barriers emit A830_EV_SUBPASS_SLICE_FENCE (0x36); skip BV binning until verified on silicon.
    bin.all_psos_binnable  = (es->allPsosBinnable != 0u && es->barrierPatchCount == 0u) ? 1u : 0u;
    bin.disable_hw_binning = ((ctrl & A830_CTRL_DISABLE_HW_BINNING) != 0u) ? 1u : 0u;
    if (plan.use_gmem && plan.num_tiles >= A830_HW_BINNING_MIN_TILES &&
        es->passDrawCount >= A830_HW_BINNING_MIN_DRAWS &&
        es->totalVerts >= A830_HW_BINNING_MIN_VERTS &&
        bin.all_psos_binnable != 0u && bin.disable_hw_binning == 0u) {
        const uint32_t fullTilesX = (plan.rp.render_width + plan.gplan.tile_w - 1u) / plan.gplan.tile_w;
        const uint32_t fullTilesY = (plan.rp.render_height + plan.gplan.tile_h - 1u) / plan.gplan.tile_h;
        A830VscConfig vscCfg{};
        if (a830_vsc_plan_pipes(fullTilesX, fullTilesY, plan.gplan.tile_w, plan.gplan.tile_h, &vscCfg)) {
            const uint32_t minCap = (vscCfg.used_pipes <= 16u) ? 16u : 32u;
            [a830CmdBufQueue(_cmdBuf) a830EnsureVscBoIova:&bin.vsc_bo_iova
                                                     size:&bin.vsc_bo_size
                                                drawPitch:&bin.vsc_draw_pitch
                                                primPitch:&bin.vsc_prim_pitch
                                                  pipeCap:&bin.vsc_pipe_cap
                                               minPipeCap:minCap
                                                forCmdBuf:_cmdBuf];
        }
    }
    st = a830_rp_stitch_ib1_with_draw_cs_ex(&ops, &plan, &meta,
                                            es->drawCsIova, es->drawCsWords,
                                            kMaxDwordsPerIb, &bin);
    if (st != A830_EMIT_OK) {
        a830NoteErrorOnce("rp-stitch", static_cast<NSInteger>(st),
                          "st=%d gmem=%u draws=%u ib2=%u", static_cast<int>(st),
                          plan.use_gmem, meta.pass_draws, es->drawCsWords);
        if ((a830RuntimeCtrlFlags(stPage) & A830_CTRL_EMIT_DUMP) != 0u) {
            a830DebugDumpIbFail(static_cast<int>(st), plan.use_gmem, 1u, 1u, meta.pass_draws,
                                kMaxDwordsPerIb, 1ULL, _cmdBuf->_directIb1SegIova,
                                _cmdBuf->_directIb1Stream.words, _cmdBuf->_directIb1Stream.word_count,
                                es->drawCsCpu, es->drawCsWords, stPage);
        }
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal render pass stitch failed"];
        return NO;
    }

    if (prof) {
        gA830Prof.passes.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.pm4EmitNs.fetch_add(nowNs() - t0, std::memory_order_relaxed);
        gA830Prof.ib2Dwords.fetch_add(es->drawCsWords, std::memory_order_relaxed);
    }
    return YES;
}

- (void)prepareTextureForShaderRead:(A830DirectMetalTexture *)t isVertexStage:(BOOL)isVs {
    A830RenderEncoderState *es = _st;
    A830TextureBacking *bk = a830TexBacking(t);
    if (bk->_adapterKind == A830TextureAdapterGpuYuvToRgb) {
        if (IOSurfaceGetSeed(a830BackingIOSurface(bk)) != bk->_lastSeed) {
            if (!es->hasRenderPass || _ended) {
                [bk emitGpuYuvToRgbOnCommandBuffer:_cmdBuf];
            } else if (!a830RenderPassHasMemoryless(es->rp, es->hasSepStencil, es->sepStencil)) {
                if ([self closePassForSplitForcingStore:YES]) {
                    [bk emitGpuYuvToRgbOnCommandBuffer:_cmdBuf];
                    for (uint32_t i = 0u; i < 8u; ++i) {
                        if (es->rp.colors[i].pixel_format != A830_CB_FMT_NONE) {
                            es->rp.colors[i].load_action = A830_LOAD_ACTION_LOAD;
                        }
                    }
                    if (es->rp.has_depth_stencil && es->rp.depth_stencil.pixel_format != A830_CB_FMT_NONE) {
                        es->rp.depth_stencil.load_action = A830_LOAD_ACTION_LOAD;
                        es->rp.depth_stencil.flags &= ~static_cast<uint32_t>(A830_ATT_FLAG_STENCIL_LOAD_MASK << A830_ATT_FLAG_STENCIL_LOAD_SHIFT);
                        es->rp.depth_stencil.flags |= ((A830_LOAD_ACTION_LOAD & A830_ATT_FLAG_STENCIL_LOAD_MASK) << A830_ATT_FLAG_STENCIL_LOAD_SHIFT);
                    }
                    if (es->hasSepStencil) es->sepStencil.load_action = A830_LOAD_ACTION_LOAD;
                    es->resetDrawState();
                    es->pipeBound = NO;
                    es->vpDirty = YES;
                    es->vsBindlessDirty = YES;
                    es->fsBindlessDirty = YES;
                    es->vfdDirty = (es->pipeline != nil) && !es->pipeline->_vfdAttrs.empty();
                }
            } else {
                // Current memoryless pass has not stitched yet: emitting directly onto _directIb1Stream
                // places YUV compute strictly BEFORE this pass begins.
                [bk emitGpuYuvToRgbOnCommandBuffer:_cmdBuf];
            }
        }
        [_cmdBuf noteReadIOSurface:a830BackingIOSurface(bk)];
    } else if (a830BackingIOSurface(bk) != nullptr) {
        const A830StatPage *st = a830QueueStat(a830CmdBufQueue(_cmdBuf));
        [bk syncIOSurfaceLayoutFromKernel:st];
        if ([bk needsCpuSync]) [bk syncFromIOSurface];
        [_cmdBuf noteReadIOSurface:a830BackingIOSurface(bk)];
    }

    if (t->_hwTexDescLayoutGen != bk->_layoutGen) {
        [t a830BakeTextureDescriptor];
        if (isVs) es->vsBindlessDirty = YES;
        else      es->fsBindlessDirty = YES;
    }
}

- (void)setVertexTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    A830RenderEncoderState *es = _st;
    if (_ended || idx >= 32) return;
    A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(tex);
    if (es->vsTextures[idx] != t) {
        es->vsTextures[idx] = t;
        es->vsBindlessDirty = YES;
    }
    if (t) {
        es->vsTexMask |= (1u << idx);
        if (a830CmdBufDirtyRtAny(_cmdBuf)) [self checkDirtyRtTextureRead:t];
        [self prepareTextureForShaderRead:t isVertexStage:YES];
        a830RetainResourceFast(_cmdBuf, tex);
    } else {
        es->vsTexMask &= ~(1u << idx);
    }
}

- (void)setFragmentTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    A830RenderEncoderState *es = _st;
    if (_ended || idx >= 32) return;
    A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(tex);
    if (es->fsTextures[idx] != t) {
        es->fsTextures[idx] = t;
        es->fsBindlessDirty = YES;
    }
    if (t) {
        es->fsTexMask |= (1u << idx);
        if (a830CmdBufDirtyRtAny(_cmdBuf)) [self checkDirtyRtTextureRead:t];
        [self prepareTextureForShaderRead:t isVertexStage:NO];
        a830RetainResourceFast(_cmdBuf, tex);
    } else {
        es->fsTexMask &= ~(1u << idx);
    }
}

- (void)setFragmentTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentTexture:textures[i] atIndex:range.location + i];
    }
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)idx {
    A830RenderEncoderState *es = _st;
    if (_ended || idx >= 16) return;
    A830DirectMetalSampler *s = reinterpret_cast<A830DirectMetalSampler *>(sampler);
    if (es->vsSamplers[idx] != s) {
        es->vsSamplers[idx] = s;
        es->vsBindlessDirty = YES;
    }
    if (s) {
        es->vsSmpMask |= (1u << idx);
        a830RetainResourceFast(_cmdBuf, sampler);
    } else {
        es->vsSmpMask &= ~(1u << idx);
    }
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)idx {
    A830RenderEncoderState *es = _st;
    if (_ended || idx >= 16) return;
    A830DirectMetalSampler *s = reinterpret_cast<A830DirectMetalSampler *>(sampler);
    if (es->fsSamplers[idx] != s) {
        es->fsSamplers[idx] = s;
        es->fsBindlessDirty = YES;
    }
    if (s) {
        es->fsSmpMask |= (1u << idx);
        a830RetainResourceFast(_cmdBuf, sampler);
    } else {
        es->fsSmpMask &= ~(1u << idx);
    }
}

- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
    }
}

- (void)textureBarrier {
    A830RenderEncoderState *es = _st;
    if (!_ended) es->pendingBarrierMask |= A830_BARRIER_FB_FETCH;
}

- (BOOL)prepareDrawState {
    A830RenderEncoderState *es = _st;
    if (!es->pipeline || !es->pipeline->_hasRealShaders) return NO;
    const uint64_t dp0 = a830ProfEnabled() ? nowNs() : 0ULL;
    if (!es->pipeBound) {
        // Compute pass-backed color mask and unpack per-MRT blend descriptors.
        uint32_t passColorMask = 0u;
        const uint32_t rpMrtLim = std::min<uint32_t>(es->rp.color_count, 8u);
        for (uint32_t i = 0u; i < rpMrtLim; ++i) {
            if (es->rp.colors[i].pixel_format != A830_CB_FMT_NONE) {
                passColorMask |= (1u << i);
            }
        }
        const auto &mrt = es->pipeline->_pipeBundle.mrt;
        const uint32_t effMrtCount = mrt.mrt_count;
        es->drawFast.vs      = &es->pipeline->_vsIr3;
        es->drawFast.vs_iova = es->pipeline->_vsBo.iova;
        es->drawFast.fs      = (es->pipeline->_fsBo.iova != 0ULL) ? &es->pipeline->_fsIr3 : nullptr;
        es->drawFast.fs_iova = es->pipeline->_fsBo.iova;
        es->drawFast.color_blend_mask = 0u;
        for (uint32_t i = 0u; i < 8u; ++i) {
            es->drawFast.color_blend[i] = a830_color_blend_compact_t{};
            const bool slotBacked = (passColorMask & (1u << i)) != 0u;
            if (slotBacked && i < effMrtCount && mrt.mrts[i].pixel_format != A830_CB_FMT_NONE) {
                es->drawFast.color_blend[i].blend_enable = mrt.mrts[i].blend_enable ? 1u : 0u;
                es->drawFast.color_blend[i].rgb_op       = static_cast<uint8_t>(a830MapBlendOp(mrt.mrts[i].rgb_blend_op));
                es->drawFast.color_blend[i].alpha_op     = static_cast<uint8_t>(a830MapBlendOp(mrt.mrts[i].alpha_blend_op));
                es->drawFast.color_blend[i].src_rgb      = static_cast<uint8_t>(a830MapBlendFactor(mrt.mrts[i].src_rgb_factor));
                es->drawFast.color_blend[i].dst_rgb      = static_cast<uint8_t>(a830MapBlendFactor(mrt.mrts[i].dst_rgb_factor));
                es->drawFast.color_blend[i].src_alpha    = static_cast<uint8_t>(a830MapBlendFactor(mrt.mrts[i].src_alpha_factor));
                es->drawFast.color_blend[i].dst_alpha    = static_cast<uint8_t>(a830MapBlendFactor(mrt.mrts[i].dst_alpha_factor));
                es->drawFast.color_blend[i].write_mask   = static_cast<uint8_t>(mrt.mrts[i].color_write_mask & 0xFu);
                es->drawFast.color_blend_mask |= (1u << i);
            }
        }
        const bool canUseSds =
            es->pipeline->_sdsIova != 0ULL && (es->pipeline->_sdsIova & 0xFULL) == 0ULL &&
            es->pipeline->_sdsDwords > 0u &&
            (es->pipeline->_psoMrtMask == passColorMask) &&
            (effMrtCount <= rpMrtLim) &&
            (es->drawFast.color_blend_mask == passColorMask) &&
            !es->pipeline->_fsIr3.per_sample_shading;
        es->desiredSdsVa     = canUseSds ? es->pipeline->_sdsIova : 0ULL;
        es->desiredSdsDwords = canUseSds ? es->pipeline->_sdsDwords : 0u;
        es->emittedPso       = nil;
        es->vfd.attr_count   = 0u;
        es->dirtyMask |= A830_DRAW_DIRTY_PSO_SDS | A830_DRAW_DIRTY_SP_CONFIG |
                      A830_DRAW_DIRTY_RAST | A830_DRAW_DIRTY_VIEWPORT |
                      A830_DRAW_DIRTY_BLEND | A830_DRAW_DIRTY_DEPTH_STENCIL |
                      A830_DRAW_DIRTY_LRZ_VRS | A830_DRAW_DIRTY_VFD;
        es->pipeBound = YES;
    }
    if (es->vpDirty) {
        es->vpDirty = NO;
    }

    auto allocLocalScratch = [&](uint32_t bytes, void **outCpu) -> uint64_t {
        return a830AllocCmdBufScratch(_cmdBuf, bytes, outCpu);
    };

    auto stageMisalignedUboCached = [&](uint64_t origVa, const uint8_t *cpuPtr, uint64_t wantSz) -> uint64_t {
        for (uint32_t ci = 0u; ci < es->stagedUboCount; ++ci) {
            if (es->stagedUbos[ci].origVa == origVa && es->stagedUbos[ci].size >= wantSz) {
                if (a830ProfEnabled()) gA830Prof.stagedUboHits.fetch_add(1ULL, std::memory_order_relaxed);
                return es->stagedUbos[ci].stagedVa;
            }
        }
        if (a830ProfEnabled()) gA830Prof.stagedUboMisses.fetch_add(1ULL, std::memory_order_relaxed);
        void *dst = nullptr;
        const uint64_t staged = allocLocalScratch(static_cast<uint32_t>(wantSz), &dst);
        if (!staged || !dst) return 0ULL;
        std::memcpy(dst, cpuPtr, static_cast<size_t>(wantSz));
        const uint32_t slot = (es->stagedUboCount < 16u) ? es->stagedUboCount++ : 15u;
        es->stagedUbos[slot] = { origVa, wantSz, staged };
        return staged;
    };

    BOOL packOk = YES;
    auto packStageBindless = [&](uint32_t descSet,
                                 BOOL hasBindless,
                                 const std::vector<A830AirBinding> &bindings,
                                 const std::vector<A830PrebakedInlineSampler> &prebakedSmps,
                                 uint32_t maxSlot,
                                 const uint64_t bufIovas[32],
                                 const uint64_t bufSizes[32],
                                 const uint8_t *const bufCpus[32],
                                 A830DirectMetalTexture *const textures[32],
                                 A830DirectMetalSampler *const samplers[16]) {
        if (!hasBindless) return;
        const uint32_t numSlots = ((maxSlot + 1u) + 3u) & ~3u;
        void *slabCpu = nullptr;
        const uint64_t slabIova = allocLocalScratch(numSlots * 64u, &slabCpu);
        if (!slabIova || !slabCpu) {
            packOk = NO;
            return;
        }
        // Phase 9.2: Do NOT memset the entire [0..numSlots) slab (which is 11.5 KiB whenever
        // an inline sampler occupies slot 176!); every bound/unbound slot in bindings + prebakedSmps
        // writes all 16 dwords (64 B) explicitly.
        auto *slots = reinterpret_cast<uint32_t *>(slabCpu);
        const uint32_t *const nullTexDw = a830NullTextureDesc();
        const uint32_t *const defSmpDw  = a830DefaultSamplerDesc();
        bool hasUcheWrite = false;

        for (const auto &b : bindings) {
            if (b.kind == A830_AIR_BIND_FRAMEBUFFER_FETCH || b.desc_set != descSet || b.desc_slot >= numSlots) continue;
            uint32_t *dstDw = slots + b.desc_slot * 16u;
            if (b.kind == A830_AIR_BIND_BUFFER_CONSTANT && b.metal_index < 32u) {
                uint64_t va = bufIovas[b.metal_index];
                uint64_t sz = bufSizes[b.metal_index];
                if (va) {
                    if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                    // Adreno 830 UBO descriptors require 16-byte alignment; auto-stage
                    // misaligned Metal constant buffer offsets once per (va, sz) into
                    // 64B-aligned scratch (eliminates redundant 64 KiB copies per draw!).
                    if ((va & 0xFULL) != 0ULL && bufCpus[b.metal_index] != nullptr) {
                        const uint64_t wantSz = b.buffer_size
                            ? std::min<uint64_t>(sz, static_cast<uint64_t>(b.buffer_size))
                            : std::min<uint64_t>(sz, 65536ULL);
                        const uint64_t copyLen = wantSz ? wantSz : 16ULL;
                        const uint64_t staged = stageMisalignedUboCached(va, bufCpus[b.metal_index], copyLen);
                        if (staged) {
                            va = staged;
                            sz = copyLen;
                        }
                    }
                    const A830EmitStatus pst = a830_pack_ubo_descriptor(va, sz, dstDw);
                    if (pst != A830_EMIT_OK) {
                        a830LogDiagOnce("[A830DirectMetal] GFX FAIL-FAST: UBO pack failed set=%u slot=%u va=0x%llx sz=%llu st=%d",
                                    descSet, b.metal_index, (unsigned long long)va, (unsigned long long)sz, (int)pst);
                        packOk = NO;
                        return;
                    }
                } else {
                    std::memset(dstDw, 0, sizeof(uint32_t) * 16u);
                }
            } else if (b.kind == A830_AIR_BIND_BUFFER_DEVICE && b.metal_index < 32u) {
                const uint64_t va = bufIovas[b.metal_index];
                uint64_t sz = bufSizes[b.metal_index];
                if (va) {
                    if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                    const A830EmitStatus pst = a830_pack_buffer_descriptor(va, sz, dstDw);
                    if (pst != A830_EMIT_OK) {
                        a830LogDiagOnce("[A830DirectMetal] GFX FAIL-FAST: SSBO pack failed set=%u slot=%u va=0x%llx sz=%llu st=%d",
                                    descSet, b.metal_index, (unsigned long long)va, (unsigned long long)sz, (int)pst);
                        packOk = NO;
                        return;
                    }
                } else {
                    std::memset(dstDw, 0, sizeof(uint32_t) * 16u);
                }
            } else if (b.kind == A830_AIR_BIND_TEXTURE && b.metal_index < 32u) {
                A830DirectMetalTexture *t = textures[b.metal_index];
                if (t) {
                    if (![t a830NeedsCpuSync] && t->_hwTexDescValid && t->_hwTexDescLayoutGen == t->_backing->_layoutGen) {
                        std::memcpy(dstDw, t->_hwTexDesc, sizeof(uint32_t) * 16u);
                    } else if (![t a830PackTextureDescriptor:dstDw]) {
                        a830LogDiagOnce("[A830DirectMetal] GFX FAIL-FAST: texture desc pack failed set=%u slot=%u %lux%lu fmt=%lu",
                                    descSet, b.metal_index, (unsigned long)t->_width, (unsigned long)t->_height,
                                    (unsigned long)t->_pixelFormat);
                        packOk = NO;
                        return;
                    }
                } else {
                    std::memcpy(dstDw, nullTexDw, sizeof(uint32_t) * 16u);
                }
            } else if (b.kind == A830_AIR_BIND_SAMPLER && b.metal_index < 16u) {
                A830DirectMetalSampler *s = samplers[b.metal_index];
                std::memcpy(dstDw, s ? s->_hwDesc : defSmpDw, sizeof(uint32_t) * 16u);
            } else if (b.kind == A830_AIR_BIND_TEX_MIP_TABLE) {
                A830DirectMetalTexture *t = textures[b.metal_index];
                if (t) {
                    [t a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
                    const uint64_t writeIova = t->_backing->_bo.iova;
                    bool seen = false;
                    for (uint32_t k = 0u; k < es->stibWriteCount; ++k) {
                        if (es->stibWriteIovas[k] == writeIova) { seen = true; break; }
                    }
                    if (!seen) {
                        if (es->stibWriteCount < 4u) {
                            es->stibWriteIovas[es->stibWriteCount++] = writeIova;
                        } else {
                            a830CmdBufSetDirtyRtOverflow(_cmdBuf);
                        }
                    }
                    hasUcheWrite = true;
                    const uint32_t validMips = std::min<uint32_t>(b.buffer_size, static_cast<uint32_t>(t->_mipmapLevelCount));
                    for (uint32_t m = 0u; m < b.buffer_size; ++m) {
                        uint32_t *mipDst = slots + (b.desc_slot + m) * 16u;
                        if (m < validMips) {
                            if (![t a830PackStorageDescriptorForMipLevel:m outDwords:mipDst]) {
                                a830LogDiagOnce("[A830DirectMetal] GFX FAIL-FAST: mip-table pack failed set=%u tex=%u mip=%u %lux%lu fmt=%lu",
                                                descSet, b.metal_index, m,
                                                static_cast<unsigned long>(t->_width),
                                                static_cast<unsigned long>(t->_height),
                                                static_cast<unsigned long>(t->_pixelFormat));
                                [_cmdBuf markEncodingError:MTLCommandBufferErrorInvalidResource
                                                     detail:@"A830DirectMetal graphics mip-table descriptor pack failed"];
                                packOk = NO;
                                return;
                            }
                        } else {
                            std::memcpy(mipDst, nullTexDw, sizeof(uint32_t) * 16u);
                        }
                    }
                } else {
                    for (uint32_t m = 0u; m < b.buffer_size; ++m) {
                        std::memcpy(slots + (b.desc_slot + m) * 16u, nullTexDw, sizeof(uint32_t) * 16u);
                    }
                }
            }
        }
        for (const auto &ps : prebakedSmps) {
            if (ps.descSlot >= numSlots) continue;
            std::memcpy(slots + ps.descSlot * 16u, ps.hwDesc, sizeof(uint32_t) * 16u);
        }
        es->gfxBlVa[descSet] = slabIova;
        es->gfxBlDirtyMask |= static_cast<uint8_t>(1u << descSet);
        const uint8_t blBit = static_cast<uint8_t>(1u << descSet);
        if (hasUcheWrite) es->gfxBlUcheWriteMask |= blBit;
        else              es->gfxBlUcheWriteMask &= ~blBit;
    };

    if (es->vsBindlessDirty || es->fsBindlessDirty) {
        const uint64_t bt0 = a830ProfEnabled() ? nowNs() : 0ULL;
        if (es->vsBindlessDirty) {
            packStageBindless(0u, es->pipeline->_vsHasBindless, es->pipeline->_vsBindings, es->pipeline->_vsPrebakedSamplers,
                              es->pipeline->_vsMaxDescSlot, es->vsBufIovas, es->vsBufSizes, es->vsBufCpu,
                              es->vsTextures, es->vsSamplers);
            if (packOk) es->vsBindlessDirty = NO;
        }
        if (packOk && es->fsBindlessDirty) {
            packStageBindless(1u, es->pipeline->_fsHasBindless, es->pipeline->_fsBindings, es->pipeline->_fsPrebakedSamplers,
                              es->pipeline->_fsMaxDescSlot, es->fsBufIovas, es->fsBufSizes, es->fsBufCpu,
                              es->fsTextures, es->fsSamplers);
            if (packOk) es->fsBindlessDirty = NO;
        }
        if (bt0) gA830Prof.bindlessNs.fetch_add(nowNs() - bt0, std::memory_order_relaxed);
        if (!packOk) return NO;
    }
    if (a830ProfEnabled()) gA830Prof.draws.fetch_add(1ULL, std::memory_order_relaxed);

    // Bake VFD vertex buffers + attribute fetch descriptors only when PSO or VS buffers changed.
    if (es->vfdDirty && !es->pipeline->_vfdAttrs.empty() && !es->pipeline->_vfdBindings.empty()) {
        const uint32_t bc = static_cast<uint32_t>(std::min<size_t>(es->pipeline->_vfdBindings.size(), 16u));
        const uint32_t ac = static_cast<uint32_t>(std::min<size_t>(es->pipeline->_vfdAttrs.size(), 16u));
        bool allBound = true;
        uint64_t nextVbVa[16]{};
        uint32_t nextVbSize[16]{};
        uint32_t nextVbStride[16]{};
        for (uint32_t i = 0u; i < bc; ++i) {
            const auto &bs = es->pipeline->_vfdBindings[i];
            const uint64_t va = (bs.metalBufferIndex < 32u) ? es->vsBufIovas[bs.metalBufferIndex] : 0ULL;
            const uint64_t sz = (bs.metalBufferIndex < 32u) ? es->vsBufSizes[bs.metalBufferIndex] : 0ULL;
            if (va == 0ULL) { allBound = false; break; }
            nextVbVa[i]     = va;
            nextVbSize[i]   = static_cast<uint32_t>(std::min<uint64_t>(sz ? sz : 4096ULL, 0xFFFFFFFFULL));
            nextVbStride[i] = bs.stride;
        }
        if (allBound) {
            uint32_t nextFetch[16]{};
            uint32_t nextStep[16]{};
            uint32_t nextDest[16]{};
            for (uint32_t i = 0u; i < ac; ++i) {
                const auto &as = es->pipeline->_vfdAttrs[i];
                const auto &bs = es->pipeline->_vfdBindings[as.bindingSlot];
                bool isFloat = true;
                uint32_t writemask = 0xFu;
                uint32_t vswap = static_cast<uint32_t>(A830_SWAP_WZYX);
                const uint32_t hwVfmt = a830_map_vertex_format_vfd_ex(as.nmFormat, &isFloat, &writemask, &vswap);
                if (hwVfmt == static_cast<uint32_t>(A830_FMT6_NONE)) return NO;
                const bool instanced = (bs.stepFunction & 0xFFFFu) != 0u;
                const uint32_t stepRate = (bs.stepFunction >> 16u) & 0xFFFFu;
                const uint32_t dstReg = as.dstRegid & 0xFFu;
                const uint32_t shaderWm = (as.dstRegid >> 8u) & 0xFu;
                const uint32_t effWm = shaderWm ? shaderWm : writemask;
                nextFetch[i] = (as.bindingSlot & 0x1Fu) |
                               ((as.offset & 0xFFFu) << 5u) |
                               (instanced ? (1u << 17u) : 0u) |
                               ((hwVfmt & 0xFFu) << 20u) |
                               ((vswap & 0x3u) << 28u) |
                               (1u << 30u) |
                               (isFloat ? (1u << 31u) : 0u);
                nextStep[i] = (instanced && stepRate > 0u) ? stepRate : 1u;
                nextDest[i] = (effWm & 0xFu) | ((dstReg & 0xFFu) << 4u);
            }
            if (es->vfd.binding_count != bc || es->vfd.attr_count != ac ||
                std::memcmp(es->vfd.vb_va, nextVbVa, bc * sizeof(uint64_t)) != 0 ||
                std::memcmp(es->vfd.vb_size, nextVbSize, bc * sizeof(uint32_t)) != 0 ||
                std::memcmp(es->vfd.vb_stride, nextVbStride, bc * sizeof(uint32_t)) != 0 ||
                std::memcmp(es->vfd.fetch_instr, nextFetch, ac * sizeof(uint32_t)) != 0 ||
                std::memcmp(es->vfd.fetch_step_rate, nextStep, ac * sizeof(uint32_t)) != 0 ||
                std::memcmp(es->vfd.dest_cntl, nextDest, ac * sizeof(uint32_t)) != 0) {
                es->dirtyMask |= A830_DRAW_DIRTY_VFD;
                es->vfd.binding_count = bc;
                es->vfd.attr_count    = ac;
                std::memcpy(es->vfd.vb_va, nextVbVa, bc * sizeof(uint64_t));
                std::memcpy(es->vfd.vb_size, nextVbSize, bc * sizeof(uint32_t));
                std::memcpy(es->vfd.vb_stride, nextVbStride, bc * sizeof(uint32_t));
                std::memcpy(es->vfd.fetch_instr, nextFetch, ac * sizeof(uint32_t));
                std::memcpy(es->vfd.fetch_step_rate, nextStep, ac * sizeof(uint32_t));
                std::memcpy(es->vfd.dest_cntl, nextDest, ac * sizeof(uint32_t));
            }
            es->vfdDirty = NO;
        }
    }
    if (dp0) gA830Prof.drawPrepNs.fetch_add(nowNs() - dp0, std::memory_order_relaxed);
#if defined(A830_ENABLE_DRAW_TRACE) && A830_ENABLE_DRAW_TRACE
    {
        static std::atomic<uint32_t> sDrawTraceIdx{0u};
        const uint32_t di = sDrawTraceIdx.fetch_add(1u, std::memory_order_relaxed);
        char texBuf[768];
        size_t texOff = 0u;
        texBuf[0] = '\0';
        for (uint32_t ti = 0u; ti < 9u; ++ti) {
            if (texOff >= sizeof(texBuf) - 1u) break;
            A830DirectMetalTexture *tx = es->fsTextures[ti];
            const size_t rem = sizeof(texBuf) - texOff;
            const int n = tx
                ? std::snprintf(texBuf + texOff, rem, " t%u=%ux%u(f=%u,l=%u,m=%u)",
                                ti,
                                static_cast<unsigned>(tx->_width),
                                static_cast<unsigned>(tx->_height),
                                static_cast<unsigned>(tx->_nmPixelFormat),
                                static_cast<unsigned>(a830TexEffectiveLayout(tx)),
                                static_cast<unsigned>(tx->_mipmapLevelCount))
                : std::snprintf(texBuf + texOff, rem, " t%u=nil", ti);
            if (n > 0) texOff += (static_cast<size_t>(n) < rem) ? static_cast<size_t>(n) : (rem - 1u);
        }
        a830LogDiag("[A830-DRAW] pid=%d draw=%u vs=%s fs=%s vp=(%.0f,%.0f,%.0f,%.0f) sc=(%u,%u,%u,%u)%s",
                    static_cast<int>(getpid()), di,
                    es->pipeline->_vsName ? [es->pipeline->_vsName UTF8String] : "?",
                    es->pipeline->_fsName ? [es->pipeline->_fsName UTF8String] : "?",
                    es->vpScissor.origin_x, es->vpScissor.origin_y, es->vpScissor.width, es->vpScissor.height,
                    static_cast<unsigned>(es->vpScissor.scissor_x), static_cast<unsigned>(es->vpScissor.scissor_y),
                    static_cast<unsigned>(es->vpScissor.scissor_w), static_cast<unsigned>(es->vpScissor.scissor_h),
                    texBuf);
    }
#endif
    return packOk;
}

- (BOOL)a830EmitPreparedDraw {
    A830RenderEncoderState *es = _st;
    const uint32_t needDw = 768u +
        static_cast<uint32_t>(es->pipeline->_vsImmWords.size() + es->pipeline->_fsImmWords.size());
    if (!a830EnsureDrawCs(_cmdBuf, es, needDw)) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal draw_cs IB2 allocation failed"];
        return NO;
    }

    const uint8_t fbNtex = es->pipeline->_fbNtex;

    // 0. Reserve a patchable 8-dw fb_fetch barrier slot strictly BEFORE bindless/SDS/draw.
    const bool needFbBarrier =
        ((es->pendingBarrierMask & A830_BARRIER_FB_FETCH) != 0u) ||
        (fbNtex > 0u && es->passDrawCount > 0u);
    if (needFbBarrier) {
        uint32_t barOff = 0u;
        if (a830_rp_emit_patchable_fb_barrier_slot(&es->drawCsStream, &barOff) != A830_OK) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal fb_fetch barrier slot emit failed"];
            return NO;
        }
        a830RecordBarrierPatch(es, barOff);
    }
    es->drawFast.memory_barrier_mask = es->pendingBarrierMask & ~A830_BARRIER_FB_FETCH;
    es->pendingBarrierMask = 0u;

    // 1. Emit dirty GFX bindless bases + invalidate.
    bool wroteBl = false;
    uint8_t dmask = es->gfxBlDirtyMask;
    while (dmask != 0u) {
        const uint32_t sl = static_cast<uint32_t>(__builtin_ctz(dmask));
        dmask &= static_cast<uint8_t>(dmask - 1u);
        if (es->gfxBlVa[sl] != 0ULL) {
            const uint64_t encoded = pm4_a830_pack_bindless_base_desc(es->gfxBlVa[sl], PM4_A830_BINDLESS_DESC_64B);
            if (a830_pm4_emit_reg64(&es->drawCsStream, PM4_A830_REG_SP_GFX_BINDLESS_BASE(sl), encoded) != A830_OK) {
                [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                    detail:@"A830DirectMetal GFX bindless base emit failed"];
                return NO;
            }
            wroteBl = true;
        }
    }
    if (wroteBl) {
        if (a830_pm4_emit_reg(&es->drawCsStream, PM4_A830_REG_SP_GFX_BINDLESS_INVALIDATE, 1u) != A830_OK) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal GFX bindless invalidate emit failed"];
            return NO;
        }
    }
    es->gfxBlDirtyMask = 0u;

    // 2. Bind/disable pre-baked PSO CP_SET_DRAW_STATE group 0 (GMEM|SYSMEM) + optional group 1 (BINNING).
    if (es->desiredSdsVa != 0ULL && es->desiredSdsDwords > 0u) {
        const uint64_t g1Iova  = es->pipeline->_bsSdsIova;
        const uint32_t g1Words = es->pipeline->_bsSdsWords;
        if (es->activeSdsVa != es->desiredSdsVa || es->activeSdsDwords != es->desiredSdsDwords ||
            es->activeBsSdsVa != g1Iova || es->activeBsSdsDwords != g1Words) {
            if (a830_pm4_emit_dual_sds_packet(&es->drawCsStream,
                                              es->desiredSdsVa, es->desiredSdsDwords,
                                              g1Iova, g1Words) != A830_OK) {
                [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                    detail:@"A830DirectMetal SDS bind emit failed"];
                return NO;
            }
            es->activeSdsVa       = es->desiredSdsVa;
            es->activeSdsDwords   = es->desiredSdsDwords;
            es->activeBsSdsVa     = g1Iova;
            es->activeBsSdsDwords = g1Words;
            es->usedSds           = 1u;
        }
        if (!es->pipeline->_binnable || g1Iova == 0ULL || g1Words == 0u) {
            es->allPsosBinnable = 0u;
        }
    } else {
        es->allPsosBinnable = 0u;
        if (es->activeSdsVa != 0ULL) {
            const uint32_t disG0[3] = { PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL, 0u, 0u };
            if (a830_pm4_emit_pkt7(&es->drawCsStream, A830_CP_SET_DRAW_STATE, disG0, 3u) != A830_OK) {
                [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                    detail:@"A830DirectMetal SDS disable emit failed"];
                return NO;
            }
            es->activeSdsVa       = 0ULL;
            es->activeSdsDwords   = 0u;
            es->activeBsSdsVa     = 0ULL;
            es->activeBsSdsDwords = 0u;
        }
    }

    // 3. Single truth: pass read-only pre-baked PSO template directly (0 copy).
    const bool samePso = (es->emittedPso == es->pipeline);
    uint32_t drawDirty = (es->passDrawCount == 0u) ? A830_DRAW_DIRTY_ALL : es->dirtyMask;
    if (!samePso) {
        drawDirty |= A830_DRAW_DIRTY_SP_CONFIG;
        if (es->passDrawCount > 0u && es->pipeline->_singlePrimCat != es->emittedSinglePrimCat) {
            drawDirty |= A830_DRAW_DIRTY_RAST;
        }
    }

    uint8_t prEn = 0u;
    uint32_t prIdx = 0u;
    if (es->drawFast.indexed != 0u) {
        if (es->drawFast.prim_restart_explicit != 0u) {
            prEn = es->drawFast.prim_restart_enable ? 1u : 0u;
        } else {
            prEn = (es->drawFast.primitive_type == A830_PRIM_TRIANGLE_STRIP ||
                    es->drawFast.primitive_type == A830_PRIM_LINE_STRIP) ? 1u : 0u;
        }
        if (prEn) {
            prIdx = (es->drawFast.prim_restart_explicit != 0u && es->drawFast.prim_restart_has_custom != 0u)
                ? ((es->drawFast.index_type == 0u) ? (es->drawFast.prim_restart_custom_index & 0xFFFFu)
                                                : es->drawFast.prim_restart_custom_index)
                : ((es->drawFast.index_type == 0u) ? 0xFFFFu : 0xFFFFFFFFu);
        }
    }
    if (es->passDrawCount > 0u && (prEn != es->emittedPrEn || (prEn && prIdx != es->emittedPrIdx))) {
        drawDirty |= A830_DRAW_DIRTY_PRIM_RESTART;
    }

    if (fbNtex != 0u && es->fbSlabIova == 0ULL) {
        void *raw = nullptr;
        es->fbSlabIova = a830AllocCmdBufScratch(_cmdBuf, 512u, &raw);
        if (!es->fbSlabIova || !raw) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal fb_fetch slab alloc failed"];
            return NO;
        }
        es->fbSlabCpu = reinterpret_cast<uint32_t *>(raw);
    }

    uint32_t scOff = UINT32_MAX;
    uint8_t lrzChanged = 0u;
    const uint8_t emitFbIndirect = (fbNtex > es->emittedFbNtex) ? 1u : 0u;
    a830_draw_dyn_state_t dyn{};
    dyn.fb_fetch_indirect_iova = (fbNtex != 0u) ? es->fbSlabIova : 0ULL;
    dyn.vfd                    = (es->vfd.attr_count > 0u) ? &es->vfd : nullptr;
    dyn.out_lrz_changed        = &lrzChanged;
    dyn.out_sc_cntl_patch_off  = (fbNtex != 0u) ? &scOff : nullptr;
    dyn.dirty_mask             = drawDirty;
    dyn.use_dirty_mask         = 1u;
    dyn.rp_sample_count        = static_cast<uint8_t>(es->rp.sample_count ? es->rp.sample_count : 1u);
    dyn.vp_xform_disable       = es->vpXformDisable ? 1u : 0u;
    dyn.znear_clip_disable     = es->depthClamp ? 1u : 0u;
    dyn.zfar_clip_disable      = es->depthClamp ? 1u : 0u;
    dyn.skip_pso_immutable     = (es->desiredSdsVa != 0ULL) ? 1u : 0u;
    dyn.emit_fb_fetch_indirect = emitFbIndirect;

    const a830_status_t st = a830_pm4_emit_draw_direct(&es->drawCsStream, &es->drawFast,
                                                       &es->pipeline->_psoDrawTemplate, &dyn);
    if (st != A830_OK) {
        a830NoteErrorOnce("rp-draw", static_cast<NSInteger>(st),
                          "st=%d draw=%u prim=%u indexed=%u", static_cast<int>(st),
                          es->passDrawCount, static_cast<unsigned>(es->drawFast.primitive_type),
                          static_cast<unsigned>(es->drawFast.indexed));
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal draw emission failed"];
        return NO;
    }

    if (emitFbIndirect) es->emittedFbNtex = fbNtex;
    if (scOff != UINT32_MAX) a830RecordScCntlPatch(es, scOff);
    if (es->gfxBlUcheWriteMask != 0u) {
        a830CmdBufDirectMarkUcheDirty(_cmdBuf);
    }
    es->drawCsWords = es->drawCsStream.word_count;
    es->passDrawCount++;
    es->hasDraws = YES;
    es->drawnColorMask |= es->drawFast.color_blend_mask;
    if (fbNtex > 0u || es->pipeline->_fsIr3.uses_fb_fetch) {
        es->passUsesFbFetch = YES;
        es->fbFetchMask |= es->pipeline->_fsIr3.fb_fetch_mask;
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
        if ((es->drawFast.color_blend_mask & (1u << i)) != 0u && es->drawFast.color_blend[i].blend_enable != 0u) {
            es->passUsesBlend = YES;
            break;
        }
    }
    es->dirtyMask            = lrzChanged ? A830_DRAW_DIRTY_LRZ_VRS : 0u;
    es->emittedPso           = es->pipeline;
    es->emittedSinglePrimCat = es->pipeline->_singlePrimCat;
    es->emittedPrEn          = prEn;
    es->emittedPrIdx         = prIdx;
    return YES;
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:1 baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instCount baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount baseInstance:(NSUInteger)baseInst {
    A830RenderEncoderState *es = _st;
    if (_ended || !es->pipeline || !es->pipeline->_hasRealShaders || count == 0 || instCount == 0) return;
    if (![self prepareDrawState]) return;
    es->drawFast.primitive_type  = static_cast<uint8_t>(a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)));
    es->drawFast.indexed         = 0u;
    es->drawFast.is_indirect     = 0u;
    es->drawFast.index_bo        = nullptr;
    es->drawFast.vertex_start    = static_cast<uint32_t>(start);
    es->drawFast.vertex_count    = static_cast<uint32_t>(count);
    es->drawFast.instance_count  = static_cast<uint32_t>(instCount);
    es->drawFast.base_vertex     = 0;
    es->drawFast.base_instance   = static_cast<uint32_t>(baseInst);
    es->drawFast.prim_restart_explicit = 0u;
    if ([self a830EmitPreparedDraw]) {
        const uint64_t verts = (count > UINT64_MAX / instCount)
            ? UINT64_MAX
            : static_cast<uint64_t>(count) * static_cast<uint64_t>(instCount);
        const uint64_t sum = static_cast<uint64_t>(es->totalVerts) + verts;
        es->totalVerts = (sum > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(sum);
    }
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset {
    [self drawIndexedPrimitives:type indexCount:indexCount indexType:indexType
                    indexBuffer:indexBuffer indexBufferOffset:indexBufferOffset
                  instanceCount:1 baseVertex:0 baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instCount {
    [self drawIndexedPrimitives:type indexCount:indexCount indexType:indexType
                    indexBuffer:indexBuffer indexBufferOffset:indexBufferOffset
                  instanceCount:instCount baseVertex:0 baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type
        indirectBuffer:(id<MTLBuffer>)indirectBuffer
  indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    A830RenderEncoderState *es = _st;
    if (_ended || !es->pipeline || !es->pipeline->_hasRealShaders || !indirectBuffer) return;
    A830DirectMetalBuffer *indb = reinterpret_cast<A830DirectMetalBuffer *>(indirectBuffer);
    const uint64_t indVa = [indb a830Iova] + indirectBufferOffset;
    if (indVa == 0ULL || (indVa & 3ULL) != 0ULL) return;
    a830RetainResourceFast(_cmdBuf, indb);
    if (![self prepareDrawState]) return;
    es->drawFast.primitive_type       = static_cast<uint8_t>(a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)));
    es->drawFast.indexed              = 0u;
    es->drawFast.is_indirect          = 1u;
    es->drawFast.index_bo             = nullptr;
    es->drawFast.indirect_iova        = indVa;
    es->drawFast.indirect_offset      = 0u;
    es->drawFast.indirect_draw_count  = 1u;
    es->drawFast.indirect_stride      = 16u;
    es->drawFast.prim_restart_explicit = 0u;
    es->allPsosBinnable = 0u;
    [self a830EmitPreparedDraw];
}

- (void)a830ResolvePrimRestartForIndexType:(uint32_t)nmIdxType
                                  outFlags:(uint32_t *)outFlags
                                  outIndex:(uint32_t *)outIdx {
    A830RenderEncoderState *es = _st;
    uint32_t prFlags = 0u, prIdx = 0u;
    if (es->primitiveRestartMode == 1u) {
        prFlags = A830_CB_PRIM_RESTART_FLAG_DISABLE;
    } else if (es->primitiveRestartMode == 2u) {
        prFlags = A830_CB_PRIM_RESTART_FLAG_CUSTOM_INDEX;
        prIdx = es->primitiveRestartHasCustomIndex
            ? es->primitiveRestartCustomIndex
            : ((nmIdxType == A830_INDEX_TYPE_UINT32) ? 0xFFFFFFFFu : 0xFFFFu);
    }
    if (outFlags) *outFlags = prFlags;
    if (outIdx) *outIdx = prIdx;
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
               indirectBuffer:(id<MTLBuffer>)indirectBuffer
         indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    A830RenderEncoderState *es = _st;
    if (_ended || !es->pipeline || !es->pipeline->_hasRealShaders || !indexBuffer || !indirectBuffer) return;
    A830DirectMetalBuffer *ib   = reinterpret_cast<A830DirectMetalBuffer *>(indexBuffer);
    A830DirectMetalBuffer *indb = reinterpret_cast<A830DirectMetalBuffer *>(indirectBuffer);
    const uint64_t idxVa = [ib a830Iova] + indexBufferOffset;
    const uint64_t idxSz = (ib->_length > indexBufferOffset) ? (ib->_length - indexBufferOffset) : 0ULL;
    const uint64_t indVa = [indb a830Iova] + indirectBufferOffset;
    const uint32_t nmIdxType = (indexType == MTLIndexTypeUInt32) ? A830_INDEX_TYPE_UINT32 : A830_INDEX_TYPE_UINT16;
    const uint64_t elemBytes = (nmIdxType == A830_INDEX_TYPE_UINT32) ? 4ULL : 2ULL;
    if (idxVa == 0ULL || indVa == 0ULL || (indVa & 3ULL) != 0ULL || idxSz < elemBytes) return;
    a830RetainResourceFast(_cmdBuf, ib);
    a830RetainResourceFast(_cmdBuf, indb);
    if (![self prepareDrawState]) return;
    uint32_t prFlags = 0u, prIdx = 0u;
    [self a830ResolvePrimRestartForIndexType:nmIdxType outFlags:&prFlags outIndex:&prIdx];
    a830_bo_t idxBo{};
    idxBo.handle = 1ULL;
    idxBo.iova   = idxVa;
    idxBo.size   = idxSz;
    es->drawFast.primitive_type           = static_cast<uint8_t>(a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)));
    es->drawFast.indexed                  = 1u;
    es->drawFast.is_indirect              = 1u;
    es->drawFast.index_bo                 = &idxBo;
    es->drawFast.index_offset             = 0u;
    es->drawFast.index_type               = static_cast<uint8_t>(nmIdxType);
    es->drawFast.indirect_iova            = indVa;
    es->drawFast.indirect_offset          = 0u;
    es->drawFast.indirect_draw_count      = 1u;
    es->drawFast.indirect_stride          = 20u;
    es->drawFast.prim_restart_explicit    = (prFlags != 0u) ? 1u : 0u;
    es->drawFast.prim_restart_enable      = ((prFlags & A830_CB_PRIM_RESTART_FLAG_DISABLE) == 0u && prFlags != 0u) ? 1u : 0u;
    es->drawFast.prim_restart_has_custom  = ((prFlags & A830_CB_PRIM_RESTART_FLAG_CUSTOM_INDEX) != 0u) ? 1u : 0u;
    es->drawFast.prim_restart_custom_index = prIdx;
    es->allPsosBinnable = 0u;
    [self a830EmitPreparedDraw];
    es->drawFast.index_bo = nullptr;
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    A830RenderEncoderState *es = _st;
    if (_ended || !es->pipeline || !es->pipeline->_hasRealShaders || !indexBuffer || indexCount == 0 || instCount == 0) return;
    A830DirectMetalBuffer *ib = reinterpret_cast<A830DirectMetalBuffer *>(indexBuffer);
    a830RetainResourceFast(_cmdBuf, ib);
    if (![self prepareDrawState]) return;
    const uint64_t va = [ib a830Iova] + indexBufferOffset;
    const uint64_t sz = (ib->_length > indexBufferOffset) ? (ib->_length - indexBufferOffset) : 0ULL;
    const uint32_t nmIdxType = (indexType == MTLIndexTypeUInt32) ? A830_INDEX_TYPE_UINT32 : A830_INDEX_TYPE_UINT16;
    uint32_t prFlags = 0u, prIdx = 0u;
    [self a830ResolvePrimRestartForIndexType:nmIdxType outFlags:&prFlags outIndex:&prIdx];
    a830_bo_t idxBo{};
    idxBo.handle = 1ULL;
    idxBo.iova   = va;
    idxBo.size   = sz;
    es->drawFast.primitive_type            = static_cast<uint8_t>(a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)));
    es->drawFast.indexed                   = 1u;
    es->drawFast.is_indirect               = 0u;
    es->drawFast.index_bo                  = &idxBo;
    es->drawFast.index_offset              = 0u;
    es->drawFast.index_type                = static_cast<uint8_t>(nmIdxType);
    es->drawFast.vertex_start              = 0u;
    es->drawFast.vertex_count              = static_cast<uint32_t>(indexCount);
    es->drawFast.instance_count            = static_cast<uint32_t>(instCount);
    es->drawFast.base_vertex               = static_cast<int32_t>(baseVertex);
    es->drawFast.base_instance             = static_cast<uint32_t>(baseInstance);
    es->drawFast.prim_restart_explicit     = (prFlags != 0u) ? 1u : 0u;
    es->drawFast.prim_restart_enable       = ((prFlags & A830_CB_PRIM_RESTART_FLAG_DISABLE) == 0u && prFlags != 0u) ? 1u : 0u;
    es->drawFast.prim_restart_has_custom   = ((prFlags & A830_CB_PRIM_RESTART_FLAG_CUSTOM_INDEX) != 0u) ? 1u : 0u;
    es->drawFast.prim_restart_custom_index = prIdx;
    if ([self a830EmitPreparedDraw]) {
        const uint64_t verts = (indexCount > UINT64_MAX / instCount)
            ? UINT64_MAX
            : static_cast<uint64_t>(indexCount) * static_cast<uint64_t>(instCount);
        const uint64_t sum = static_cast<uint64_t>(es->totalVerts) + verts;
        es->totalVerts = (sum > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(sum);
    }
    es->drawFast.index_bo = nullptr;
}

- (void)endEncoding {
    A830RenderEncoderState *es = _st;
    if (_ended) return;
    const uint64_t rpe0 = a830ProfEnabled() ? nowNs() : 0ULL;
    _ended = YES;
    if (es->hasRenderPass) {
        if (__builtin_expect(gA830TraceFilter.active ||
                               ((a830RuntimeCtrlFlags(a830QueueStat(a830CmdBufQueue(_cmdBuf))) & A830_CTRL_LOG_PASS) != 0u), 0)) {
            const uint32_t dsSid = es->dbgDsSid;
            const BOOL hasColor0 = (es->rp.color_count > 0u && es->rp.colors[0].pixel_format != A830_CB_FMT_NONE);
            const A830RenderPassAttachmentDesc &att = hasColor0 ? es->rp.colors[0] : es->rp.depth_stencil;
            const uint32_t attSid = hasColor0 ? es->dbgRt0Sid : dsSid;
            if (a830DbgMatchFilter(att.width, att.height, attSid) || a830DbgMatchFilter(es->rp.depth_stencil.width, es->rp.depth_stencil.height, dsSid)) {
                const uint32_t draws = es->passDrawCount;
                char texBuf[768];
                size_t texOff = 0u;
                texBuf[0] = '\0';
                for (uint32_t ti = 0u; ti < 9u; ++ti) {
                    A830DirectMetalTexture *tx = es->fsTextures[ti];
                    if (!tx) continue;
                    if (texOff < sizeof(texBuf) - 1u) {
                        const size_t rem = sizeof(texBuf) - texOff;
                        const int n = std::snprintf(texBuf + texOff, rem,
                            " t%u=%ux%u(f=%u,lay=%u,m=%u,p=%u,ty=%u)", ti,
                            static_cast<unsigned>(a830TexWidth(tx)), static_cast<unsigned>(a830TexHeight(tx)),
                            static_cast<unsigned>(tx->_nmPixelFormat),
                            static_cast<unsigned>(a830TexEffectiveLayout(tx)),
                            static_cast<unsigned>(tx->_mipmapLevelCount),
                            static_cast<unsigned>(a830TexBasePitch(tx)),
                            static_cast<unsigned>(tx->_textureType));
                        if (n > 0) texOff += (static_cast<size_t>(n) < rem) ? static_cast<size_t>(n) : (rem - 1u);
                    }
                }
                auto loadCh = [](uint32_t a) -> char {
                    return (a == A830_LOAD_ACTION_LOAD) ? 'L' : (a == A830_LOAD_ACTION_CLEAR) ? 'C' : 'D';
                };
                auto storeCh = [](uint32_t a) -> char {
                    return (a == A830_STORE_ACTION_STORE) ? 'S' :
                           (a == A830_STORE_ACTION_MULTISAMPLE_RESOLVE) ? 'R' :
                           (a == A830_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE) ? 'B' : 'D';
                };
                const char c0l = hasColor0 ? loadCh(es->rp.colors[0].load_action) : '-';
                const char c0s = hasColor0 ? storeCh(es->rp.colors[0].store_action) : '-';
                const char dsl = es->rp.has_depth_stencil ? loadCh(es->rp.depth_stencil.load_action) : '-';
                const char dss = es->rp.has_depth_stencil ? storeCh(es->rp.depth_stencil.store_action) : '-';
                const uint16_t lay = att.layout;
                const uint32_t resTiled = (es->rpResolveCount > 0u && es->rpResolveDescs[0].layout == A830_LAYOUT_TILED_6_3) ? 1u : 0u;
                const uint32_t resUbwc  = (es->rpResolveCount > 0u && es->rpResolveDescs[0].layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
                const uint32_t resPitch = (es->rpResolveCount > 0u) ? es->rpResolveDescs[0].stride_bytes : 0u;
                a830LogDiag("[A830-RP] pid=%d rt=%ux%u fmt=%u tile=%u ubwc=%u pitch=%u sid=%u plannedMode=%u samples=%u res=%u/%u/%u c0ls=%c/%c dsls=%c/%c vp=(%.0f,%.0f,%.0f,%.0f) sc=(%u,%u,%u,%u) vs=%s fs=%s draws=%u%s prog=%s",
                    static_cast<int>(getpid()), att.width, att.height, att.pixel_format,
                    lay == A830_LAYOUT_TILED_6_3 ? 1u : 0u, lay == A830_LAYOUT_UBWC_4 ? 1u : 0u, att.stride_bytes,
                    attSid, static_cast<unsigned>(es->rp.render_mode), static_cast<unsigned>(es->rp.sample_count),
                    resTiled, resUbwc, resPitch, c0l, c0s, dsl, dss,
                    es->vpScissor.origin_x, es->vpScissor.origin_y, es->vpScissor.width, es->vpScissor.height,
                    static_cast<unsigned>(es->vpScissor.scissor_x), static_cast<unsigned>(es->vpScissor.scissor_y),
                    static_cast<unsigned>(es->vpScissor.scissor_w), static_cast<unsigned>(es->vpScissor.scissor_h),
                    (es->pipeline && es->pipeline->_vsName) ? [es->pipeline->_vsName UTF8String] : "?",
                    (es->pipeline && es->pipeline->_fsName) ? [es->pipeline->_fsName UTF8String] : "?", draws,
                    texBuf, getprogname());
            }
        }
        if (![self closePassForSplitForcingStore:NO]) {
            for (uint32_t i = 0u; i < es->rotStoreCount; ++i) es->rotStoreBackings[i] = nil;
            es->rotStoreCount = 0u;
            [_cmdBuf a830ReleaseRenderEncoderState:es];
            _st = nullptr;
            [super endEncoding];
            return;
        }
        for (uint32_t i = 0u; i < es->ownRtCount; ++i) {
            if (es->ownRtIovas[i] != 0ULL && es->ownRtStore[i]) {
                [_cmdBuf markDirtyRtIova:es->ownRtIovas[i] isDepth:NO];
            }
        }
        for (uint32_t i = 0u; i < es->resolveRtCount; ++i) {
            [_cmdBuf markDirtyRtIova:es->resolveRtIovas[i] isDepth:NO];
        }
        for (uint32_t i = 0u; i < es->stibWriteCount; ++i) {
            [_cmdBuf markDirtyRtIova:es->stibWriteIovas[i] isDepth:NO];
        }
        if (es->rp.has_depth_stencil && es->depthRtRootIova != 0ULL &&
            es->rp.depth_stencil.store_action != A830_STORE_ACTION_DONT_CARE) {
            [_cmdBuf markDirtyRtIova:es->depthRtRootIova isDepth:YES];
        }
        for (uint32_t i = 0u; i < es->rotStoreCount; ++i) {
            if (es->rotStoreBackings[i]) {
                [es->rotStoreBackings[i] emitGpuRotateStoreOnCommandBuffer:_cmdBuf];
                es->rotStoreBackings[i] = nil;
            }
        }
        es->rotStoreCount = 0u;
    }
    if (rpe0) gA830Prof.rpEndNs.fetch_add(nowNs() - rpe0, std::memory_order_relaxed);
    if (a830DebugQcEnabledForStat(a830QueueStat(a830CmdBufQueue(_cmdBuf)))) {
        static std::atomic<uint32_t> sPassCnt{0u};
        const uint32_t pn = sPassCnt.fetch_add(1u, std::memory_order_relaxed);
        if (pn < 4u) {
            a830LogDiag("[A830Dbg] endEncoding pass#%u rt=%ux%u mode=%u subSc=%d hasDraws=%d",
                    pn, es->rtWidth, es->rtHeight, es->rp.render_mode, es->hasSubpassScissor ? 1 : 0,
                    es->hasDraws ? 1 : 0);
        }
    }
    [_cmdBuf a830ReleaseRenderEncoderState:es];
    _st = nullptr;
    [super endEncoding];
}

@end
