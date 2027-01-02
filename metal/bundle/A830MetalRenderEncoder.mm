// SPDX-License-Identifier: MIT
// A830DirectMetalRenderEncoder 3D/GMEM/SYSMEM pass recording and draw hot path.
#include "A830MetalResources.h"
#include "A830MetalPipelines.h"
#include "A830MetalQueue.h"
#include "A830MetalEncoders.h"
#define A830_PM4_NO_ADRENO_ALIASES 1
#include "a830_pm4/pm4_a830_regs_ext.h"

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

static inline void a830ResetRenderEncoderDrawState(A830DirectMetalRenderEncoder *enc) {
    enc->_drawCsCpu          = nullptr;
    enc->_drawCsIova         = 0ULL;
    enc->_drawCsCapDw        = 0u;
    enc->_drawCsWords        = 0u;
    enc->_drawCsFromBump     = NO;
    enc->_drawCsStream       = a830_pm4_stream_t{};
    enc->_fbPatchCount       = 0u;
    enc->_barrierPatchCount  = 0u;
    enc->_fbPatchOverflow.clear();
    enc->_barrierPatchOverflow.clear();
    enc->_dirtyMask          = A830_DRAW_DIRTY_ALL;
    enc->_activeSdsVa        = 0ULL;
    enc->_activeSdsDwords    = 0u;
    enc->_usedSds            = 0u;
    enc->_emittedPso         = nil;
    enc->_emittedSinglePrimCat = 0u;
    enc->_emittedFlipWinding = 0u;
    enc->_emittedPrValid     = 0u;
    enc->_emittedPrEn        = 0u;
    enc->_emittedPrIdx       = 0u;
    enc->_emittedSpPsNtex    = 0u;
    enc->_emittedFsNsamp     = 0u;
    enc->_emittedVsMaxVec4   = 0u;
    enc->_emittedFsMaxVec4   = 0u;
    enc->_passDrawCount      = 0u;
    enc->_drawnColorMask     = 0u;
    enc->_fbFetchMask        = 0u;
    enc->_passUsesFbFetch    = NO;
    enc->_passUsesBlend      = NO;
    enc->_needPrePassBarrier = NO;
    enc->_prePassBarrierHasDepth = NO;
    enc->_pendingBarrierMask = 0u;
    enc->_gfxBlDirtyMask     = 0u;
    enc->_gfxBlUcheWriteMask = 0u;
}

static inline BOOL a830EnsureDrawCs(A830DirectMetalRenderEncoder *enc, uint32_t minDwords) {
    if (!enc->_drawCsCpu) {
        const uint32_t req = (minDwords > 4096u) ? minDwords : 4096u;
        if (!a830CmdBufAllocIb2(enc->_cmdBuf, req, &enc->_drawCsCpu, &enc->_drawCsIova, &enc->_drawCsCapDw)) {
            return NO;
        }
        enc->_drawCsFromBump = YES;
        return (a830_pm4_init(&enc->_drawCsStream, enc->_drawCsCpu, enc->_drawCsCapDw, nullptr, enc->_drawCsIova) == A830_OK);
    }
    if (enc->_drawCsStream.word_count + minDwords <= enc->_drawCsCapDw) {
        return YES;
    }
    const uint32_t oldWords = enc->_drawCsStream.word_count;
    uint32_t newCap = enc->_drawCsCapDw * 2u;
    const uint32_t minNeed = oldWords + minDwords + 1024u;
    if (newCap < minNeed) newCap = minNeed;
    auto slice = [a830CmdBufQueue(enc->_cmdBuf) allocIbSlice:newCap forCmdBuf:enc->_cmdBuf];
    if (!slice.valid()) return NO;
    std::memcpy(slice.cpuPtr, enc->_drawCsCpu, static_cast<size_t>(oldWords) * sizeof(uint32_t));
    if (a830_pm4_init(&enc->_drawCsStream, slice.cpuPtr, slice.capacityDwords, nullptr, slice.iova) != A830_OK) {
        return NO;
    }
    enc->_drawCsStream.word_count = oldWords;
    enc->_drawCsCpu      = slice.cpuPtr;
    enc->_drawCsIova     = slice.iova;
    enc->_drawCsCapDw    = slice.capacityDwords;
    enc->_drawCsFromBump = NO;
    return YES;
}

static inline void a830RecordFbPatch(A830DirectMetalRenderEncoder *enc, const A830FbFetchPatch &p) {
    if (enc->_fbPatchCount < 64u && enc->_fbPatchOverflow.empty()) {
        enc->_fbPatchInline[enc->_fbPatchCount++] = p;
    } else {
        if (enc->_fbPatchOverflow.empty()) {
            enc->_fbPatchOverflow.assign(enc->_fbPatchInline, enc->_fbPatchInline + enc->_fbPatchCount);
        }
        enc->_fbPatchOverflow.push_back(p);
        enc->_fbPatchCount++;
    }
}

static inline void a830RecordBarrierPatch(A830DirectMetalRenderEncoder *enc, uint32_t wordOff) {
    const A830MidPassBarrierPatch p{ wordOff };
    if (enc->_barrierPatchCount < 16u && enc->_barrierPatchOverflow.empty()) {
        enc->_barrierPatchInline[enc->_barrierPatchCount++] = p;
    } else {
        if (enc->_barrierPatchOverflow.empty()) {
            enc->_barrierPatchOverflow.assign(enc->_barrierPatchInline, enc->_barrierPatchInline + enc->_barrierPatchCount);
        }
        enc->_barrierPatchOverflow.push_back(p);
        enc->_barrierPatchCount++;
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
    _cmdBuf = cmdBuf;
    _cullMode = A830_CB_CULL_NONE;
    _frontCw = YES; // Metal spec default frontFacingWinding is MTLWindingClockwise.
    _depthBias = 0.0f;
    _depthSlopeScale = 0.0f;
    _depthBiasClamp = 0.0f;
    _depthClamp = NO;
    _vpXformDisable = NO;
    _primitiveRestartMode = 0u;
    _primitiveRestartHasCustomIndex = NO;
    _primitiveRestartCustomIndex = 0u;
    _dsPayload = A830DepthStencilPayload{};
    _hasDsState = NO;
    _stencilRefFront = 0u;
    _stencilRefBack = 0u;
    std::memset(_vsBufBaseIovas, 0, sizeof(_vsBufBaseIovas));
    std::memset(_vsBufBaseSizes, 0, sizeof(_vsBufBaseSizes));
    std::memset(_vsBufBaseCpu, 0, sizeof(_vsBufBaseCpu));
    std::memset(_vsBufIovas, 0, sizeof(_vsBufIovas));
    std::memset(_vsBufSizes, 0, sizeof(_vsBufSizes));
    std::memset(_vsBufCpu, 0, sizeof(_vsBufCpu));
    std::memset(_fsBufBaseIovas, 0, sizeof(_fsBufBaseIovas));
    std::memset(_fsBufBaseSizes, 0, sizeof(_fsBufBaseSizes));
    std::memset(_fsBufBaseCpu, 0, sizeof(_fsBufBaseCpu));
    std::memset(_fsBufIovas, 0, sizeof(_fsBufIovas));
    std::memset(_fsBufSizes, 0, sizeof(_fsBufSizes));
    std::memset(_fsBufCpu, 0, sizeof(_fsBufCpu));
    for (int i = 0; i < 32; ++i) { _vsTextures[i] = nil; _fsTextures[i] = nil; }
    for (int i = 0; i < 16; ++i) { _vsSamplers[i] = nil; _fsSamplers[i] = nil; }
    _stagedUboCount   = 0u;
    _vfdDirty         = NO;
    _vfdBindingCount  = 0u;
    _vfdAttrCount     = 0u;
    _ownRtCount       = 0u;
    _resolveRtCount   = 0u;
    _stibWriteCount   = 0u;
    _dbgDsSid         = 0u;
    _rotStoreCount    = 0u;
    _depthRtRootIova  = 0ULL;
    std::memset(_gfxBlVa, 0, sizeof(_gfxBlVa));
    _gfxBlDirtyMask   = 0u;
    _drawDesc         = a830_draw_desc_t{};
    _drawDesc.cull_mode = A830_CULL_NONE;
    _drawDesc.winding   = A830_WINDING_CW;
    a830ResetRenderEncoderDrawState(self);
    std::memset(_ownRtStore, 0, sizeof(_ownRtStore));
    for (uint32_t ri = 0u; ri < 16u; ++ri) _rotStoreBackings[ri] = nil;

    auto recordRotatedStore = [&](A830DirectMetalTexture *tex) {
        if (!tex || ![tex a830IsGpuRotated]) return;
        A830TextureBacking *bk = tex->_backing;
        for (uint32_t k = 0u; k < _rotStoreCount; ++k) {
            if (_rotStoreBackings[k] == bk) return;
        }
        if (_rotStoreCount < 16u) _rotStoreBackings[_rotStoreCount++] = bk;
    };

    A830RenderPassBeginPayload rp{};
    A830RenderPassAttachmentDesc resolveDescs[8]{};
    A830RenderPassAttachmentDesc sepStencilDesc{};
    BOOL hasSepStencil = NO;
    uint32_t resolveCount = 0u;
    uint32_t colorCount = 0u;
    uint32_t rtW = static_cast<uint32_t>(desc.renderTargetWidth);
    uint32_t rtH = static_cast<uint32_t>(desc.renderTargetHeight);
    auto clampRtToAtt = [&](MTLRenderPassAttachmentDescriptor *att) {
        if (!att || !att.texture) return;
        A830DirectMetalTexture *tex = reinterpret_cast<A830DirectMetalTexture *>(att.texture);
        const NSUInteger lvl = att.level;
        const uint32_t w = (tex->_width >> lvl) ? static_cast<uint32_t>(tex->_width >> lvl) : 1u;
        const uint32_t h = (tex->_height >> lvl) ? static_cast<uint32_t>(tex->_height >> lvl) : 1u;
        rtW = (rtW == 0u || w < rtW) ? w : rtW;
        rtH = (rtH == 0u || h < rtH) ? h : rtH;
    };
    for (NSUInteger i = 0; i < 8; ++i) clampRtToAtt(desc.colorAttachments[i]);
    clampRtToAtt(desc.depthAttachment);
    clampRtToAtt(desc.stencilAttachment);
    uint32_t sampleCount = 1u;

    for (NSUInteger i = 0; i < 8; ++i) {
        MTLRenderPassColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        if (!ca || !ca.texture) continue;
        A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(ca.texture);
        A830TextureBacking *tbk = t->_backing;
        if (i == 0u) _dbgRt0Sid = tbk->_iosurface ? IOSurfaceGetID(tbk->_iosurface) : 0u;
        const BOOL tMemless = (tbk->_bo.iova == 0ULL);
        const NSUInteger lvl = ca.level;
        const NSUInteger slc = ca.slice;
        const uint32_t attW = (t->_width >> lvl) ? static_cast<uint32_t>(t->_width >> lvl) : 1u;
        const uint32_t attH = (t->_height >> lvl) ? static_cast<uint32_t>(t->_height >> lvl) : 1u;
        const uint32_t effRtW = rtW;
        const uint32_t effRtH = rtH;
        const BOOL fullSurface =
            (lvl == 0) && (slc == 0) &&
            (effRtW == tbk->_width) && (effRtH == tbk->_height) &&
            (attW == tbk->_width) && (attH == tbk->_height);
        const BOOL fullClearCover = (ca.loadAction == MTLLoadActionClear) && fullSurface;
        const BOOL canPromote = fullSurface &&
                                (ca.loadAction == MTLLoadActionClear || ca.loadAction == MTLLoadActionDontCare);
        [t a830PrepareWriteOnCommandBuffer:_cmdBuf
                             fullOverwrite:fullClearCover
                                canPromote:canPromote
                                loadAction:ca.loadAction];
        if (ca.storeAction != MTLStoreActionDontCare) {
            [t a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
            recordRotatedStore(t);
        }
        const uint32_t attSamples = tbk->_sampleCount ? static_cast<uint32_t>(tbk->_sampleCount) : 1u;
        if (attSamples > sampleCount) sampleCount = attSamples;
        uint32_t pitch = [t a830BasePitch];
        const uint64_t tBaseIova = tMemless ? 0ULL : [t a830BaseIova];
        const uint64_t tBaseSize = tMemless ? 0ULL : [t a830BaseSize];
        const uint64_t byteOff = tMemless ? 0ULL : [t a830OffsetForLevel:lvl slice:slc outPitch:&pitch];
        const uint64_t attVa = (tBaseIova != 0ULL) ? (tBaseIova + byteOff) : 0ULL;
        const uint64_t rootVa = tMemless ? 0ULL : tbk->_bo.iova;
        if (rootVa != 0ULL && _ownRtCount < 8u) {
            _ownRtStore[_ownRtCount] = (ca.storeAction != MTLStoreActionDontCare) ? YES : NO;
            _ownRtIovas[_ownRtCount++] = rootVa;
        }
        auto &dst = rp.colors[i];
        dst.va           = attVa;
        dst.size_bytes   = (tBaseSize > byteOff) ? (tBaseSize - byteOff) : 0ULL;
        dst.width        = attW;
        dst.height       = attH;
        dst.stride_bytes = pitch;
        dst.pixel_format = t->_nmPixelFormat;
        dst.layout       = [t a830EffectiveLayout];
        dst.load_action  = (ca.loadAction == MTLLoadActionClear) ? A830_LOAD_ACTION_CLEAR :
                           (ca.loadAction == MTLLoadActionLoad)  ? A830_LOAD_ACTION_LOAD :
                                                                   A830_LOAD_ACTION_DONT_CARE;
        const BOOL hasResTex = (ca.resolveTexture != nil) &&
                               (ca.storeAction == MTLStoreActionMultisampleResolve ||
                                ca.storeAction == MTLStoreActionStoreAndMultisampleResolve);
        if (hasResTex) {
            A830DirectMetalTexture *rt = reinterpret_cast<A830DirectMetalTexture *>(ca.resolveTexture);
            A830TextureBacking *rbk = rt->_backing;
            const NSUInteger rlvl = ca.resolveLevel;
            const NSUInteger rslc = ca.resolveSlice;
            const uint32_t rW   = (rt->_width >> rlvl) ? static_cast<uint32_t>(rt->_width >> rlvl) : 1u;
            const uint32_t rH   = (rt->_height >> rlvl) ? static_cast<uint32_t>(rt->_height >> rlvl) : 1u;
            const BOOL fullResolve = (rlvl == 0 && rslc == 0 &&
                                      effRtW == rbk->_width && effRtH == rbk->_height &&
                                      rW == rbk->_width && rH == rbk->_height);
            [rt a830PrepareWriteOnCommandBuffer:_cmdBuf
                                  fullOverwrite:NO
                                     canPromote:fullResolve
                                     loadAction:MTLLoadActionDontCare];
            uint32_t rpitch = [rt a830BasePitch];
            const uint64_t rtBaseIova = [rt a830BaseIova];
            const uint64_t rtBaseSize = [rt a830BaseSize];
            const uint64_t rOff = [rt a830OffsetForLevel:rlvl slice:rslc outPitch:&rpitch];
            const uint64_t rVa  = rtBaseIova ? (rtBaseIova + rOff) : 0ULL;
            if (rbk->_bo.iova != 0ULL && _resolveRtCount < 8u) _resolveRtIovas[_resolveRtCount++] = rbk->_bo.iova;
            auto &rd = resolveDescs[resolveCount++];
            rd.va           = rVa;
            rd.size_bytes   = (rtBaseSize > rOff) ? (rtBaseSize - rOff) : 0ULL;
            rd.width        = rW;
            rd.height       = rH;
            rd.stride_bytes = rpitch;
            rd.pixel_format = rt->_nmPixelFormat;
            rd.layout       = [rt a830EffectiveLayout];
            rd.sample_count = 1u;
            dst.flags      |= A830_ATT_FLAG_HAS_RESOLVE_TARGET;
            dst.store_action = (ca.storeAction == MTLStoreActionStoreAndMultisampleResolve && !tMemless)
                                   ? A830_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE
                                   : A830_STORE_ACTION_MULTISAMPLE_RESOLVE;
            [rt a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
            recordRotatedStore(rt);
            [_cmdBuf retainResourceIfNeeded:rt];
        } else {
            dst.store_action = (ca.storeAction == MTLStoreActionDontCare) ? A830_STORE_ACTION_DONT_CARE :
                                                                            A830_STORE_ACTION_STORE;
        }
        dst.sample_count = tbk->_sampleCount ? static_cast<uint32_t>(tbk->_sampleCount) : sampleCount;
        if (tMemless) {
            dst.flags |= A830_ATT_FLAG_MEMORYLESS;
            if (dst.load_action == A830_LOAD_ACTION_LOAD) dst.load_action = A830_LOAD_ACTION_DONT_CARE;
            if (!hasResTex) dst.store_action = A830_STORE_ACTION_DONT_CARE;
        }
        float cc[4] = {
            static_cast<float>(ca.clearColor.red),
            static_cast<float>(ca.clearColor.green),
            static_cast<float>(ca.clearColor.blue),
            static_cast<float>(ca.clearColor.alpha),
        };
        std::memcpy(dst.clear_value, cc, sizeof(cc));
        colorCount = static_cast<uint32_t>(i + 1u);
        [_cmdBuf retainResourceIfNeeded:t];
    }

    if (desc.depthAttachment && desc.depthAttachment.texture) {
        A830DirectMetalTexture *dt = reinterpret_cast<A830DirectMetalTexture *>(desc.depthAttachment.texture);
        A830TextureBacking *dbk = dt->_backing;
        if (__builtin_expect(gA830TraceFilter.active, 0)) {
            _dbgDsSid = dbk->_iosurface ? IOSurfaceGetID(dbk->_iosurface) : 0u;
        }
        const BOOL dMemless = (dbk->_bo.iova == 0ULL);
        const NSUInteger lvl = desc.depthAttachment.level;
        const NSUInteger slc = desc.depthAttachment.slice;
        const uint32_t attW = (dt->_width >> lvl) ? static_cast<uint32_t>(dt->_width >> lvl) : 1u;
        const uint32_t attH = (dt->_height >> lvl) ? static_cast<uint32_t>(dt->_height >> lvl) : 1u;
        const uint32_t dSamples = dbk->_sampleCount ? static_cast<uint32_t>(dbk->_sampleCount) : 1u;
        if (dSamples > sampleCount) sampleCount = dSamples;
        uint32_t pitch = [dt a830BasePitch];
        const uint64_t dBaseIova = dMemless ? 0ULL : [dt a830BaseIova];
        const uint64_t dBaseSize = dMemless ? 0ULL : [dt a830BaseSize];
        const uint64_t byteOff = dMemless ? 0ULL : [dt a830OffsetForLevel:lvl slice:slc outPitch:&pitch];
        rp.has_depth_stencil          = 1u;
        rp.depth_stencil.va           = dBaseIova ? (dBaseIova + byteOff) : 0ULL;
        _depthRtRootIova              = dMemless ? 0ULL : dbk->_bo.iova;
        rp.depth_stencil.size_bytes   = (dBaseSize > byteOff) ? (dBaseSize - byteOff) : 0ULL;
        rp.depth_stencil.width        = attW;
        rp.depth_stencil.height       = attH;
        rp.depth_stencil.stride_bytes = pitch;
        rp.depth_stencil.pixel_format = dt->_nmPixelFormat;
        rp.depth_stencil.layout       = (dbk->_layout.tile_mode == A830_TILE_6_3) ? A830_LAYOUT_TILED_6_3 : A830_LAYOUT_LINEAR;
        rp.depth_stencil.load_action  = (desc.depthAttachment.loadAction == MTLLoadActionClear) ? A830_LOAD_ACTION_CLEAR :
                                        (desc.depthAttachment.loadAction == MTLLoadActionLoad)  ? A830_LOAD_ACTION_LOAD :
                                                                                                  A830_LOAD_ACTION_DONT_CARE;
        rp.depth_stencil.store_action = (desc.depthAttachment.storeAction == MTLStoreActionDontCare) ? A830_STORE_ACTION_DONT_CARE :
                                                                                                       A830_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = dbk->_sampleCount ? static_cast<uint32_t>(dbk->_sampleCount) : sampleCount;
        if (dMemless) {
            rp.depth_stencil.flags |= A830_ATT_FLAG_MEMORYLESS;
            if (rp.depth_stencil.load_action == A830_LOAD_ACTION_LOAD) rp.depth_stencil.load_action = A830_LOAD_ACTION_DONT_CARE;
            rp.depth_stencil.store_action = A830_STORE_ACTION_DONT_CARE;
        }
        if (desc.stencilAttachment && desc.stencilAttachment.texture) {
            A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(desc.stencilAttachment.texture);
            A830TextureBacking *sbk = st->_backing;
            const BOOL sMemless = (sbk->_bo.iova == 0ULL);
            const NSUInteger slvl = desc.stencilAttachment.level;
            const NSUInteger sslc = desc.stencilAttachment.slice;
            uint32_t sLoad = (desc.stencilAttachment.loadAction == MTLLoadActionClear) ? A830_LOAD_ACTION_CLEAR :
                             (desc.stencilAttachment.loadAction == MTLLoadActionLoad)  ? A830_LOAD_ACTION_LOAD :
                                                                                         A830_LOAD_ACTION_DONT_CARE;
            if (sMemless && sLoad == A830_LOAD_ACTION_LOAD) sLoad = A830_LOAD_ACTION_DONT_CARE;
            const uint32_t sStore = (desc.stencilAttachment.storeAction == MTLStoreActionDontCare || sMemless)
                                        ? A830_STORE_ACTION_DONT_CARE : A830_STORE_ACTION_STORE;
            rp.depth_stencil.flags |= A830_ATT_FLAG_HAS_STENCIL_ACTIONS |
                                      A830_ATT_FLAG_HAS_SEPARATE_STENCIL |
                                      ((sLoad & A830_ATT_FLAG_STENCIL_LOAD_MASK) << A830_ATT_FLAG_STENCIL_LOAD_SHIFT) |
                                      ((sStore & A830_ATT_FLAG_STENCIL_STORE_MASK) << A830_ATT_FLAG_STENCIL_STORE_SHIFT);
            rp.stencil_clear_value = desc.stencilAttachment.clearStencil & 0xFFu;

            const uint32_t stW = (st->_width >> slvl) ? static_cast<uint32_t>(st->_width >> slvl) : 1u;
            const uint32_t stH = (st->_height >> slvl) ? static_cast<uint32_t>(st->_height >> slvl) : 1u;
            sepStencilDesc = A830RenderPassAttachmentDesc{};
            sepStencilDesc.width        = stW;
            sepStencilDesc.height       = stH;
            sepStencilDesc.pixel_format = A830_CB_FMT_STENCIL8;
            sepStencilDesc.layout       = (sbk->_layout.tile_mode == A830_TILE_6_3) ? A830_LAYOUT_TILED_6_3 : A830_LAYOUT_LINEAR;
            sepStencilDesc.load_action  = sLoad;
            sepStencilDesc.store_action = sStore;
            sepStencilDesc.sample_count = sbk->_sampleCount ? static_cast<uint32_t>(sbk->_sampleCount) : sampleCount;
            if (sMemless) {
                sepStencilDesc.flags |= A830_ATT_FLAG_MEMORYLESS;
            } else if (sbk == dbk && sbk->_plane1Offset != 0ULL) {
                const uint32_t sPitch = sbk->_plane1BytesPerRow ? sbk->_plane1BytesPerRow : ((stW + 63u) & ~63u);
                const uint64_t sSliceStride = sbk->_layout.layer_size ? sbk->_layout.layer_size
                                                                       : ((static_cast<uint64_t>(sbk->_height) * sPitch + 4095ULL) & ~4095ULL);
                const uint64_t sOff = sbk->_plane1Offset + static_cast<uint64_t>(sslc) * sSliceStride;
                sepStencilDesc.va           = sbk->_bo.iova ? (sbk->_bo.iova + sOff) : 0ULL;
                sepStencilDesc.size_bytes   = (sbk->_bo.sizeBytes > sOff) ? (sbk->_bo.sizeBytes - sOff) : 0ULL;
                sepStencilDesc.stride_bytes = sPitch;
            } else {
                uint32_t sPitch = [st a830BasePitch];
                const uint64_t sBaseIova = [st a830BaseIova];
                const uint64_t sBaseSize = [st a830BaseSize];
                const uint64_t sOff = [st a830OffsetForLevel:slvl slice:sslc outPitch:&sPitch];
                sepStencilDesc.va           = sBaseIova ? (sBaseIova + sOff) : 0ULL;
                sepStencilDesc.size_bytes   = (sBaseSize > sOff) ? (sBaseSize - sOff) : 0ULL;
                sepStencilDesc.stride_bytes = sPitch;
            }
            hasSepStencil = YES;
            if (st != dt) [_cmdBuf retainResourceIfNeeded:st];
        }
        float cd = static_cast<float>(desc.depthAttachment.clearDepth);
        std::memcpy(&rp.depth_stencil.clear_value[0], &cd, sizeof(cd));
        if (!hasSepStencil && dbk->_lrzBo.iova != 0ULL && lvl == 0 && slc == 0 &&
            rp.depth_stencil.load_action == A830_LOAD_ACTION_CLEAR) {
            rp.depth_stencil.flags |= A830_ATT_FLAG_HAS_LRZ;
            rp.depth_stencil.clear_value[2] = static_cast<uint32_t>(dbk->_lrzBo.iova & 0xFFFFFFFFULL);
            rp.depth_stencil.clear_value[3] = static_cast<uint32_t>(dbk->_lrzBo.iova >> 32);
        }
        [_cmdBuf retainResourceIfNeeded:dt];
    } else if (desc.stencilAttachment && desc.stencilAttachment.texture) {
        A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(desc.stencilAttachment.texture);
        A830TextureBacking *sbk = st->_backing;
        if (__builtin_expect(gA830TraceFilter.active, 0)) {
            _dbgDsSid = sbk->_iosurface ? IOSurfaceGetID(sbk->_iosurface) : 0u;
        }
        const BOOL sMemless = (sbk->_bo.iova == 0ULL);
        const NSUInteger lvl = desc.stencilAttachment.level;
        const NSUInteger slc = desc.stencilAttachment.slice;
        const uint32_t attW = (st->_width >> lvl) ? static_cast<uint32_t>(st->_width >> lvl) : 1u;
        const uint32_t attH = (st->_height >> lvl) ? static_cast<uint32_t>(st->_height >> lvl) : 1u;
        const uint32_t sSamples = sbk->_sampleCount ? static_cast<uint32_t>(sbk->_sampleCount) : 1u;
        if (sSamples > sampleCount) sampleCount = sSamples;
        uint32_t pitch = [st a830BasePitch];
        const uint64_t sBaseIova = sMemless ? 0ULL : [st a830BaseIova];
        const uint64_t sBaseSize = sMemless ? 0ULL : [st a830BaseSize];
        const uint64_t byteOff = sMemless ? 0ULL : [st a830OffsetForLevel:lvl slice:slc outPitch:&pitch];
        rp.has_depth_stencil          = 1u;
        rp.depth_stencil.va           = sBaseIova ? (sBaseIova + byteOff) : 0ULL;
        _depthRtRootIova              = sMemless ? 0ULL : sbk->_bo.iova;
        rp.depth_stencil.size_bytes   = (sBaseSize > byteOff) ? (sBaseSize - byteOff) : 0ULL;
        rp.depth_stencil.width        = attW;
        rp.depth_stencil.height       = attH;
        rp.depth_stencil.stride_bytes = pitch;
        rp.depth_stencil.pixel_format = A830_CB_FMT_STENCIL8;
        rp.depth_stencil.layout       = (sbk->_layout.tile_mode == A830_TILE_6_3) ? A830_LAYOUT_TILED_6_3 : A830_LAYOUT_LINEAR;
        rp.depth_stencil.load_action  = (desc.stencilAttachment.loadAction == MTLLoadActionClear) ? A830_LOAD_ACTION_CLEAR :
                                        (desc.stencilAttachment.loadAction == MTLLoadActionLoad)  ? A830_LOAD_ACTION_LOAD :
                                                                                                    A830_LOAD_ACTION_DONT_CARE;
        rp.depth_stencil.store_action = (desc.stencilAttachment.storeAction == MTLStoreActionDontCare) ? A830_STORE_ACTION_DONT_CARE :
                                                                                                         A830_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = sbk->_sampleCount ? static_cast<uint32_t>(sbk->_sampleCount) : sampleCount;
        if (sMemless) {
            rp.depth_stencil.flags |= A830_ATT_FLAG_MEMORYLESS;
            if (rp.depth_stencil.load_action == A830_LOAD_ACTION_LOAD) rp.depth_stencil.load_action = A830_LOAD_ACTION_DONT_CARE;
            rp.depth_stencil.store_action = A830_STORE_ACTION_DONT_CARE;
        }
        rp.stencil_clear_value = desc.stencilAttachment.clearStencil & 0xFFu;
        [_cmdBuf retainResourceIfNeeded:st];
    }

    _rtWidth  = rtW ? rtW : 1u;
    _rtHeight = rtH ? rtH : 1u;
    rp.color_count   = colorCount;
    rp.render_width  = _rtWidth;
    rp.render_height = _rtHeight;
    rp.sample_count  = sampleCount;

    const uint32_t envMode = a830RenderModeEnvOverride();
    const uint32_t ctrl = a830RuntimeCtrlFlags(a830QueueStat(a830CmdBufQueue(_cmdBuf)));
    const bool forceSysmem = (ctrl & A830_CTRL_FORCE_SYSMEM) != 0u;
    const bool forceGmem   = (envMode == 2u);
    rp.render_mode = (resolveCount > 0u || sampleCount > 1u) ? A830_RENDER_MODE_GMEM :
                     forceSysmem ? A830_RENDER_MODE_SYSMEM :
                     forceGmem   ? A830_RENDER_MODE_GMEM :
                     ((_rtWidth >= 64u && _rtHeight >= 64u) ? A830_RENDER_MODE_GMEM : A830_RENDER_MODE_SYSMEM);

    _rp = rp;
    _sepStencil = sepStencilDesc;
    _hasSepStencil = hasSepStencil;
    _hasRenderPass = (colorCount > 0u || rp.has_depth_stencil) ? YES : NO;

    _vpScissor = A830ViewportScissorPayload{};
    _vpScissor.width          = static_cast<float>(_rtWidth);
    _vpScissor.height         = static_cast<float>(_rtHeight);
    _vpScissor.znear          = 0.0f;
    _vpScissor.zfar           = 1.0f;
    _vpScissor.scissor_w      = _rtWidth;
    _vpScissor.scissor_h      = _rtHeight;
    _vpScissor.viewport_count = 1u;
    _drawDesc.viewport        = { 0.0, 0.0, static_cast<double>(_rtWidth), static_cast<double>(_rtHeight), 0.0, 1.0 };
    _drawDesc.scissor         = { 0u, 0u, _rtWidth, _rtHeight };
    _vpDirty = NO;

    std::memcpy(_rpResolveDescs, resolveDescs, sizeof(resolveDescs));
    _rpResolveCount = resolveCount;
    return self;
}

- (id<MTLDevice>)device { return [_cmdBuf device]; }

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {
    if (_ended || !state) return;
    A830DirectMetalRenderPipeline *pso = reinterpret_cast<A830DirectMetalRenderPipeline *>(state);
    if (pso == _pipeline && _pipeBound) return;
    _pipeline = pso;
    _pipeBound = NO;
    _vsBindlessDirty = pso->_vsHasBindless;
    _fsBindlessDirty = pso->_fsHasBindless;
    _vfdDirty = !pso->_vfdAttrs.empty() ? YES : NO;
    a830RetainResourceFast(_cmdBuf, pso);
}

- (void)setViewport:(MTLViewport)vp {
    if (_ended) return;
    const float ox = static_cast<float>(vp.originX);
    const float oy = static_cast<float>(vp.originY);
    const float w  = static_cast<float>(vp.width);
    const float h  = static_cast<float>(vp.height);
    const float zn = static_cast<float>(vp.znear);
    const float zf = static_cast<float>(vp.zfar);
    if (ox == _vpScissor.origin_x && oy == _vpScissor.origin_y &&
        w  == _vpScissor.width    && h  == _vpScissor.height &&
        zn == _vpScissor.znear    && zf == _vpScissor.zfar) {
        return;
    }
    const bool prevFlip = ((_drawDesc.viewport.width < 0.0) != (_drawDesc.viewport.height < 0.0));
    _vpScissor.origin_x = ox;
    _vpScissor.origin_y = oy;
    _vpScissor.width    = w;
    _vpScissor.height   = h;
    _vpScissor.znear    = zn;
    _vpScissor.zfar     = zf;
    _drawDesc.viewport.origin_x = ox;
    _drawDesc.viewport.origin_y = oy;
    _drawDesc.viewport.width    = w;
    _drawDesc.viewport.height   = h;
    _drawDesc.viewport.znear    = zn;
    _drawDesc.viewport.zfar     = zf;
    const bool newFlip = ((_drawDesc.viewport.width < 0.0) != (_drawDesc.viewport.height < 0.0));
    _dirtyMask |= A830_DRAW_DIRTY_VIEWPORT | ((newFlip != prevFlip) ? A830_DRAW_DIRTY_RAST : 0u);
    _vpDirty = YES;
    _hasSubpassScissor = YES;
}

- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (viewports && count > 0) [self setViewport:viewports[0]];
}

- (void)setScissorRect:(MTLScissorRect)sc {
    if (_ended) return;
    const uint32_t sx = static_cast<uint32_t>(sc.x);
    const uint32_t sy = static_cast<uint32_t>(sc.y);
    const uint32_t sw = static_cast<uint32_t>(sc.width);
    const uint32_t sh = static_cast<uint32_t>(sc.height);
    if (sx == _vpScissor.scissor_x && sy == _vpScissor.scissor_y &&
        sw == _vpScissor.scissor_w && sh == _vpScissor.scissor_h) {
        return;
    }
    _vpScissor.scissor_x = sx;
    _vpScissor.scissor_y = sy;
    _vpScissor.scissor_w = sw;
    _vpScissor.scissor_h = sh;
    _drawDesc.scissor.x      = sx;
    _drawDesc.scissor.y      = sy;
    _drawDesc.scissor.width  = sw;
    _drawDesc.scissor.height = sh;
    _dirtyMask |= A830_DRAW_DIRTY_SCISSOR;
    _vpDirty = YES;
    _hasSubpassScissor = YES;
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (rects && count > 0) [self setScissorRect:rects[0]];
}

- (void)setCullMode:(MTLCullMode)cullMode {
    if (_ended) return;
    const uint32_t m = (cullMode == MTLCullModeFront) ? A830_CB_CULL_FRONT :
                       (cullMode == MTLCullModeBack)  ? A830_CB_CULL_BACK : A830_CB_CULL_NONE;
    if (m == _cullMode) return;
    _cullMode = m;
    _drawDesc.cull_mode = static_cast<a830_cull_mode_t>(m);
    _dirtyMask |= A830_DRAW_DIRTY_RAST;
}

- (void)setFrontFacingWinding:(MTLWinding)winding {
    if (_ended) return;
    const BOOL cw = (winding == MTLWindingClockwise) ? YES : NO;
    if (cw == _frontCw) return;
    _frontCw = cw;
    _drawDesc.winding = cw ? A830_WINDING_CW : A830_WINDING_CCW;
    _dirtyMask |= A830_DRAW_DIRTY_RAST;
}

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp {
    if (_ended) return;
    if (depthBias == _depthBias && slopeScale == _depthSlopeScale && clamp == _depthBiasClamp) return;
    _depthBias = depthBias;
    _depthSlopeScale = slopeScale;
    _depthBiasClamp = clamp;
    _drawDesc.depth_bias             = depthBias;
    _drawDesc.depth_bias_slope_scale = slopeScale;
    _drawDesc.depth_bias_clamp       = clamp;
    _dirtyMask |= A830_DRAW_DIRTY_RAST;
}

- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode {
    if (_ended) return;
    const BOOL clamp = (depthClipMode == MTLDepthClipModeClamp) ? YES : NO;
    if (clamp == _depthClamp) return;
    _depthClamp = clamp;
    _dirtyMask |= A830_DRAW_DIRTY_RAST;
}

- (void)setDepthClipModeSPI:(NSUInteger)mode {
    [self setDepthClipMode:static_cast<MTLDepthClipMode>(mode)];
}

- (void)setViewportTransformEnabled:(BOOL)enabled {
    if (_ended) return;
    const BOOL dis = enabled ? NO : YES;
    if (dis == _vpXformDisable) return;
    _vpXformDisable = dis;
    _dirtyMask |= A830_DRAW_DIRTY_RAST;
}

- (void)setPrimitiveRestartEnabled:(BOOL)enabled {
    if (_ended) return;
    _primitiveRestartMode = enabled ? 2u : 1u;
    _primitiveRestartHasCustomIndex = NO;
}
- (void)setPrimitiveRestartEnabled:(BOOL)enabled index:(NSUInteger)index {
    if (_ended) return;
    _primitiveRestartMode = enabled ? 2u : 1u;
    _primitiveRestartHasCustomIndex = enabled ? YES : NO;
    _primitiveRestartCustomIndex = static_cast<uint32_t>(index);
}
- (void)setProvokingVertexMode:(NSUInteger)mode { (void)mode; }
- (void)setDepthCleared {}
- (void)setStencilCleared {}
- (void)setCommandDataCorruptModeSPI:(NSUInteger)mode { (void)mode; }
- (void)setPointCoordYFlipEnabled:(BOOL)enabled { (void)enabled; }
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset { (void)mode; (void)offset; }
- (void)setColorStoreAction:(MTLStoreAction)storeAction atIndex:(NSUInteger)colorAttachmentIndex {
    if (_ended || colorAttachmentIndex >= 8) return;
    if ((_rp.colors[colorAttachmentIndex].flags & A830_ATT_FLAG_MEMORYLESS) != 0u) return;
    _rp.colors[colorAttachmentIndex].store_action =
        (storeAction == MTLStoreActionDontCare) ? A830_STORE_ACTION_DONT_CARE : A830_STORE_ACTION_STORE;
}
- (void)setDepthStoreAction:(MTLStoreAction)storeAction {
    if (_ended || !_rp.has_depth_stencil) return;
    if ((_rp.depth_stencil.flags & A830_ATT_FLAG_MEMORYLESS) != 0u) return;
    _rp.depth_stencil.store_action =
        (storeAction == MTLStoreActionDontCare) ? A830_STORE_ACTION_DONT_CARE : A830_STORE_ACTION_STORE;
}
- (void)setStencilStoreAction:(MTLStoreAction)storeAction {
    if (_ended || !_rp.has_depth_stencil) return;
    if ((_rp.depth_stencil.flags & A830_ATT_FLAG_MEMORYLESS) != 0u) return;
    const uint32_t sStore = (storeAction == MTLStoreActionDontCare) ? A830_STORE_ACTION_DONT_CARE : A830_STORE_ACTION_STORE;
    _rp.depth_stencil.flags &= ~(A830_ATT_FLAG_STENCIL_STORE_MASK << A830_ATT_FLAG_STENCIL_STORE_SHIFT);
    _rp.depth_stencil.flags |= A830_ATT_FLAG_HAS_STENCIL_ACTIONS | (sStore << A830_ATT_FLAG_STENCIL_STORE_SHIFT);
    if (_hasSepStencil && (_sepStencil.flags & A830_ATT_FLAG_MEMORYLESS) == 0u) {
        _sepStencil.store_action = sStore;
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
    if (_ended) return;
    uint64_t src = 0ULL, dst = 0ULL;
    uint32_t hints = 0u;
    a830MapRenderBarrier(scope, after, before, src, dst, hints);
    if (hints & 1u) _pendingBarrierMask |= A830_BARRIER_TEXTURES;
    if (hints & 2u) _pendingBarrierMask |= A830_BARRIER_FB_FETCH;
    if (hints & 4u) _pendingBarrierMask |= A830_BARRIER_BUFFERS;
}
- (void)memoryBarrierWithResources:(const id<MTLResource> *)res count:(NSUInteger)cnt afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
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
    if (hints & 1u) _pendingBarrierMask |= A830_BARRIER_TEXTURES;
    if (hints & 2u) _pendingBarrierMask |= A830_BARRIER_FB_FETCH;
    if (hints & 4u) _pendingBarrierMask |= A830_BARRIER_BUFFERS;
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
    if (_ended || !state) return;
    A830DirectMetalDepthStencilState *ds = reinterpret_cast<A830DirectMetalDepthStencilState *>(state);
    A830DepthStencilPayload next = ds->_payload;
    next.stencil_ref = (_stencilRefFront & 0xFFu) | ((_stencilRefBack & 0xFFu) << 8u);
    if (_hasDsState && std::memcmp(&next, &_dsPayload, sizeof(next)) == 0) return;
    _dsPayload = next;
    _hasDsState = YES;
    const bool hasD = _rp.has_depth_stencil && _rp.depth_stencil.pixel_format != A830_CB_FMT_NONE &&
                      _rp.depth_stencil.pixel_format != A830_CB_FMT_STENCIL8;
    const bool hasS = _hasSepStencil ||
                      (_rp.has_depth_stencil && _rp.depth_stencil.pixel_format == A830_CB_FMT_STENCIL8);
    a830_depth_stencil_desc_t dsd{};
    dsd.depth_test_enable  = hasD ? next.depth_test_enable : 0u;
    dsd.depth_write_enable = hasD ? next.depth_write_enable : 0u;
    dsd.depth_compare_func = a830MapCmpFunc(next.depth_compare_func);
    dsd.stencil_test_enable = hasS ? next.stencil_enable : 0u;
    const bool fv = (next.stencil_front_word & (1u << 16u)) != 0u;
    const bool bv = (next.stencil_back_word & (1u << 16u)) != 0u;
    dsd.front.compare_func          = fv ? a830MapCmpFunc(next.stencil_front_word & 0x7u) : A830_COMPARE_ALWAYS;
    dsd.front.stencil_fail_op       = fv ? a830MapStencilOp((next.stencil_front_word >> 4u) & 0x7u) : A830_STENCIL_KEEP;
    dsd.front.depth_stencil_pass_op = fv ? a830MapStencilOp((next.stencil_front_word >> 8u) & 0x7u) : A830_STENCIL_KEEP;
    dsd.front.depth_fail_op         = fv ? a830MapStencilOp((next.stencil_front_word >> 12u) & 0x7u) : A830_STENCIL_KEEP;
    dsd.front.read_mask             = next.stencil_read_write_mask & 0xFFu;
    dsd.front.write_mask            = (next.stencil_read_write_mask >> 16u) & 0xFFu;
    dsd.back.compare_func           = bv ? a830MapCmpFunc(next.stencil_back_word & 0x7u) : A830_COMPARE_ALWAYS;
    dsd.back.stencil_fail_op        = bv ? a830MapStencilOp((next.stencil_back_word >> 4u) & 0x7u) : A830_STENCIL_KEEP;
    dsd.back.depth_stencil_pass_op  = bv ? a830MapStencilOp((next.stencil_back_word >> 8u) & 0x7u) : A830_STENCIL_KEEP;
    dsd.back.depth_fail_op          = bv ? a830MapStencilOp((next.stencil_back_word >> 12u) & 0x7u) : A830_STENCIL_KEEP;
    dsd.back.read_mask              = (next.stencil_read_write_mask >> 8u) & 0xFFu;
    dsd.back.write_mask             = (next.stencil_read_write_mask >> 24u) & 0xFFu;
    if (std::memcmp(&_drawDesc.depth_stencil, &dsd, sizeof(dsd)) != 0) {
        _drawDesc.depth_stencil = dsd;
        _dirtyMask |= A830_DRAW_DIRTY_DEPTH_STENCIL | A830_DRAW_DIRTY_LRZ_VRS;
    }
    if (_drawDesc.stencil_ref_front != _stencilRefFront || _drawDesc.stencil_ref_back != _stencilRefBack) {
        _drawDesc.stencil_ref_front = _stencilRefFront;
        _drawDesc.stencil_ref_back  = _stencilRefBack;
        _dirtyMask |= A830_DRAW_DIRTY_STENCIL_REF;
    }
    [_cmdBuf retainResourceIfNeeded:ds];
}

- (void)setStencilReferenceValue:(uint32_t)referenceValue {
    [self setStencilFrontReferenceValue:referenceValue backReferenceValue:referenceValue];
}

- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue
                   backReferenceValue:(uint32_t)backReferenceValue {
    if (_ended) return;
    const uint32_t f = frontReferenceValue & 0xFFu;
    const uint32_t b = backReferenceValue & 0xFFu;
    if (f == _stencilRefFront && b == _stencilRefBack) return;
    _stencilRefFront = f;
    _stencilRefBack  = b;
    _drawDesc.stencil_ref_front = f;
    _drawDesc.stencil_ref_back  = b;
    if (_hasDsState) {
        _dsPayload.stencil_ref = f | (b << 8u);
        _dirtyMask |= A830_DRAW_DIRTY_STENCIL_REF;
    }
}

- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    if (_ended) return;
    if (_hasBlendColor && r == _blendR && g == _blendG && b == _blendB && a == _blendA) return;
    _blendR = r; _blendG = g; _blendB = b; _blendA = a;
    _hasBlendColor = YES;
    _drawDesc.blend_color[0] = r;
    _drawDesc.blend_color[1] = g;
    _drawDesc.blend_color[2] = b;
    _drawDesc.blend_color[3] = a;
    _dirtyMask |= A830_DRAW_DIRTY_BLEND_CONST;
}

- (void)setVertexBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buf);
    const uint64_t baseVa = b ? b->_bo.iova : 0ULL;
    const uint64_t baseSz = b ? b->_length : 0ULL;
    const uint8_t *baseCpu = b ? reinterpret_cast<const uint8_t *>(b->_bo.cpuPtr) : nullptr;
    const uint64_t va = baseVa ? (baseVa + off) : 0ULL;
    const uint64_t sz = (baseSz > off) ? (baseSz - off) : 0ULL;
    const uint8_t *cpu = (baseCpu && baseSz > off) ? (baseCpu + off) : nullptr;
    _vsBufBaseIovas[idx] = baseVa;
    _vsBufBaseSizes[idx] = baseSz;
    _vsBufBaseCpu[idx]   = baseCpu;
    if (_vsBufIovas[idx] != va || _vsBufSizes[idx] != sz || _vsBufCpu[idx] != cpu) {
        _vsBufIovas[idx] = va;
        _vsBufSizes[idx] = sz;
        _vsBufCpu[idx]   = cpu;
        _vsBindlessDirty = YES;
        _vfdDirty = YES;
    }
    if (b) {
        a830RetainResourceFast(_cmdBuf, b);
    }
}

- (void)setVertexBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32 || _vsBufBaseIovas[idx] == 0ULL) return;
    const uint64_t va = _vsBufBaseIovas[idx] + off;
    const uint64_t sz = (_vsBufBaseSizes[idx] > off) ? (_vsBufBaseSizes[idx] - off) : 0ULL;
    const uint8_t *cpu = (_vsBufBaseCpu[idx] && _vsBufBaseSizes[idx] > off) ? (_vsBufBaseCpu[idx] + off) : nullptr;
    if (_vsBufIovas[idx] != va || _vsBufSizes[idx] != sz || _vsBufCpu[idx] != cpu) {
        _vsBufIovas[idx] = va;
        _vsBufSizes[idx] = sz;
        _vsBufCpu[idx]   = cpu;
        _vsBindlessDirty = YES;
        _vfdDirty = YES;
    }
}

- (void)setVertexBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32 || !bytes || length == 0) return;
    const uint64_t sb0 = a830ProfEnabled() ? nowNs() : 0ULL;
    void *dst = nullptr;
    const uint64_t va = a830AllocCmdBufScratch(_cmdBuf, static_cast<uint32_t>(length), &dst);
    if (va && dst) std::memcpy(dst, bytes, length);
    _vsBufBaseIovas[idx] = va;
    _vsBufBaseSizes[idx] = length;
    _vsBufBaseCpu[idx]   = nullptr;
    _vsBufIovas[idx] = va;
    _vsBufSizes[idx] = length;
    _vsBufCpu[idx]   = nullptr;
    _vsBindlessDirty = YES;
    _vfdDirty = YES;
    if (sb0) {
        gA830Prof.setBytesCalls.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.setBytesNs.fetch_add(nowNs() - sb0, std::memory_order_relaxed);
    }
}

- (void)setFragmentBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buf);
    const uint64_t baseVa = b ? b->_bo.iova : 0ULL;
    const uint64_t baseSz = b ? b->_length : 0ULL;
    const uint8_t *baseCpu = b ? reinterpret_cast<const uint8_t *>(b->_bo.cpuPtr) : nullptr;
    const uint64_t va = baseVa ? (baseVa + off) : 0ULL;
    const uint64_t sz = (baseSz > off) ? (baseSz - off) : 0ULL;
    const uint8_t *cpu = (baseCpu && baseSz > off) ? (baseCpu + off) : nullptr;
    _fsBufBaseIovas[idx] = baseVa;
    _fsBufBaseSizes[idx] = baseSz;
    _fsBufBaseCpu[idx]   = baseCpu;
    if (_fsBufIovas[idx] != va || _fsBufSizes[idx] != sz || _fsBufCpu[idx] != cpu) {
        _fsBufIovas[idx] = va;
        _fsBufSizes[idx] = sz;
        _fsBufCpu[idx]   = cpu;
        _fsBindlessDirty = YES;
    }
    if (b) {
        a830RetainResourceFast(_cmdBuf, b);
    }
}

- (void)setFragmentBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32 || _fsBufBaseIovas[idx] == 0ULL) return;
    const uint64_t va = _fsBufBaseIovas[idx] + off;
    const uint64_t sz = (_fsBufBaseSizes[idx] > off) ? (_fsBufBaseSizes[idx] - off) : 0ULL;
    const uint8_t *cpu = (_fsBufBaseCpu[idx] && _fsBufBaseSizes[idx] > off) ? (_fsBufBaseCpu[idx] + off) : nullptr;
    if (_fsBufIovas[idx] != va || _fsBufSizes[idx] != sz || _fsBufCpu[idx] != cpu) {
        _fsBufIovas[idx] = va;
        _fsBufSizes[idx] = sz;
        _fsBufCpu[idx]   = cpu;
        _fsBindlessDirty = YES;
    }
}

- (void)setFragmentBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32 || !bytes || length == 0) return;
    const uint64_t sb0 = a830ProfEnabled() ? nowNs() : 0ULL;
    void *dst = nullptr;
    const uint64_t va = a830AllocCmdBufScratch(_cmdBuf, static_cast<uint32_t>(length), &dst);
    if (va && dst) std::memcpy(dst, bytes, length);
    _fsBufBaseIovas[idx] = va;
    _fsBufBaseSizes[idx] = length;
    _fsBufBaseCpu[idx]   = nullptr;
    _fsBufIovas[idx] = va;
    _fsBufSizes[idx] = length;
    _fsBufCpu[idx]   = nullptr;
    _fsBindlessDirty = YES;
    if (sb0) {
        gA830Prof.setBytesCalls.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.setBytesNs.fetch_add(nowNs() - sb0, std::memory_order_relaxed);
    }
}

- (void)checkDirtyRtTextureRead:(A830DirectMetalTexture *)t {
    if (!t || _needPrePassBarrier || !_hasRenderPass) return;
    const uint64_t tva = [t a830ShaderReadIova];
    if (tva == 0ULL) return;
    for (uint32_t k = 0u; k < _ownRtCount; ++k) {
        if (_ownRtIovas[k] == tva) return; // Self-RT read uses fb-fetch path
    }
    if ([_cmdBuf isDirtyRtIova:tva]) {
        _needPrePassBarrier = YES;
        _prePassBarrierHasDepth = a830CmdBufDirtyRtHasDepth(_cmdBuf) ? YES : NO;
        [_cmdBuf clearDirtyRts];
    }
}

// Plan, patch draw_cs (IB2), and stitch the current pass onto the CB's single direct IB1 stream.
- (BOOL)closePassForSplitForcingStore:(BOOL)forceStore {
    if (!_hasRenderPass) return NO;
    A830RenderPassBeginPayload rpToEmit = _rp;
    A830RenderPassAttachmentDesc sepSt = _sepStencil;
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
        if (_hasSepStencil && (sepSt.flags & A830_ATT_FLAG_MEMORYLESS) == 0u &&
            sepSt.store_action == A830_STORE_ACTION_DONT_CARE) {
            sepSt.store_action = A830_STORE_ACTION_STORE;
        }
    }

    constexpr uint32_t kMaxDwordsPerIb = 262144u;
    A830RpPassMeta meta{};
    meta.pass_draws                = _passDrawCount;
    meta.drawn_color_mask          = _drawnColorMask;
    meta.fb_fetch_mask             = _fbFetchMask;
    meta.uses_fb_fetch             = _passUsesFbFetch ? 1u : 0u;
    meta.uses_blend                = _passUsesBlend ? 1u : 0u;
    meta.has_subpass_scissor       = _hasSubpassScissor ? 1u : 0u;
    meta.used_sds                  = _usedSds;
    meta.has_prepass_rb_to_tpl1    = _needPrePassBarrier ? 1u : 0u;
    meta.prepass_rb_to_tpl1_depth  = _prePassBarrierHasDepth ? 1u : 0u;
    meta.cmd_words_upper           = _drawCsWords;

    const bool prof = a830ProfEnabled();
    const uint64_t t0 = prof ? nowNs() : 0ULL;

    A830RpPlanResult plan{};
    A830EmitStatus st = a830_rp_build_and_plan(
        &rpToEmit, _rpResolveDescs, _rpResolveCount,
        _hasSepStencil ? &sepSt : nullptr, &meta, kMaxDwordsPerIb, &plan);
    const A830StatPage *stPage = a830QueueStat(a830CmdBufQueue(_cmdBuf));
    if (st != A830_EMIT_OK) {
        a830NoteErrorOnce("rp-plan", static_cast<NSInteger>(st),
                          "st=%d rt=%ux%u draws=%u", static_cast<int>(st),
                          rpToEmit.render_width, rpToEmit.render_height, meta.pass_draws);
        if ((a830RuntimeCtrlFlags(stPage) & A830_CTRL_EMIT_DUMP) != 0u) {
            a830DebugDumpIbFail(static_cast<int>(st), 0u, 0u, 1u, meta.pass_draws,
                                kMaxDwordsPerIb, 1ULL, _cmdBuf->_directIb1SegIova,
                                _cmdBuf->_directIb1Stream.words, _cmdBuf->_directIb1Stream.word_count,
                                _drawCsCpu, _drawCsWords, stPage);
        }
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal render pass planning failed"];
        return NO;
    }

    if (_drawCsWords > 0u) {
        uint64_t fbSlabIova = 0ULL;
        if (meta.uses_fb_fetch) {
            uint32_t slabDw[8 * 16]{};
            uint32_t validMask = 0u;
            st = a830_rp_build_fbfetch_slab(&plan, slabDw, &validMask);
            if (st != A830_EMIT_OK) {
                a830NoteErrorOnce("rp-fbfetch", static_cast<NSInteger>(st), "st=%d", static_cast<int>(st));
                [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                    detail:@"A830DirectMetal fb_fetch slab pack failed"];
                return NO;
            }
            void *slabCpu = nullptr;
            fbSlabIova = a830AllocCmdBufScratch(_cmdBuf, 512u, &slabCpu);
            if (!fbSlabIova || !slabCpu) {
                [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                    detail:@"A830DirectMetal fb_fetch slab alloc failed"];
                return NO;
            }
            std::memcpy(slabCpu, slabDw, sizeof(slabDw));
        }
        if (_fbPatchCount > 0u || _barrierPatchCount > 0u) {
            const A830FbFetchPatch *fbPtr = _fbPatchOverflow.empty()
                ? _fbPatchInline : _fbPatchOverflow.data();
            const A830MidPassBarrierPatch *barPtr = _barrierPatchOverflow.empty()
                ? _barrierPatchInline : _barrierPatchOverflow.data();
            a830_rp_patch_draw_cs(_drawCsCpu, _drawCsWords, plan.use_gmem, fbSlabIova,
                                  fbPtr, _fbPatchCount, barPtr, _barrierPatchCount);
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);
        if (_drawCsFromBump) {
            a830CmdBufCommitIb2(_cmdBuf, _drawCsWords);
        }
    }

    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(_cmdBuf);
    st = a830_rp_stitch_ib1_with_draw_cs(&ops, &plan, &meta, _drawCsIova, _drawCsWords, kMaxDwordsPerIb);
    if (st != A830_EMIT_OK) {
        a830NoteErrorOnce("rp-stitch", static_cast<NSInteger>(st),
                          "st=%d gmem=%u draws=%u ib2=%u", static_cast<int>(st),
                          plan.use_gmem, meta.pass_draws, _drawCsWords);
        if ((a830RuntimeCtrlFlags(stPage) & A830_CTRL_EMIT_DUMP) != 0u) {
            a830DebugDumpIbFail(static_cast<int>(st), plan.use_gmem, 1u, 1u, meta.pass_draws,
                                kMaxDwordsPerIb, 1ULL, _cmdBuf->_directIb1SegIova,
                                _cmdBuf->_directIb1Stream.words, _cmdBuf->_directIb1Stream.word_count,
                                _drawCsCpu, _drawCsWords, stPage);
        }
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal render pass stitch failed"];
        return NO;
    }

    if (prof) {
        gA830Prof.passes.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.pm4EmitNs.fetch_add(nowNs() - t0, std::memory_order_relaxed);
        gA830Prof.ib2Dwords.fetch_add(_drawCsWords, std::memory_order_relaxed);
    }
    return YES;
}

- (void)prepareTextureForShaderRead:(A830DirectMetalTexture *)t isVertexStage:(BOOL)isVs {
    A830TextureBacking *bk = a830TexBacking(t);
    if (bk->_adapterKind == A830TextureAdapterGpuYuvToRgb) {
        if (IOSurfaceGetSeed(a830BackingIOSurface(bk)) != bk->_lastSeed) {
            if (!_hasRenderPass || _ended) {
                [bk emitGpuYuvToRgbOnCommandBuffer:_cmdBuf];
            } else if (!a830RenderPassHasMemoryless(_rp, _hasSepStencil, _sepStencil)) {
                if ([self closePassForSplitForcingStore:YES]) {
                    [bk emitGpuYuvToRgbOnCommandBuffer:_cmdBuf];
                    for (uint32_t i = 0u; i < 8u; ++i) {
                        if (_rp.colors[i].pixel_format != A830_CB_FMT_NONE) {
                            _rp.colors[i].load_action = A830_LOAD_ACTION_LOAD;
                        }
                    }
                    if (_rp.has_depth_stencil && _rp.depth_stencil.pixel_format != A830_CB_FMT_NONE) {
                        _rp.depth_stencil.load_action = A830_LOAD_ACTION_LOAD;
                        _rp.depth_stencil.flags &= ~static_cast<uint32_t>(A830_ATT_FLAG_STENCIL_LOAD_MASK << A830_ATT_FLAG_STENCIL_LOAD_SHIFT);
                        _rp.depth_stencil.flags |= ((A830_LOAD_ACTION_LOAD & A830_ATT_FLAG_STENCIL_LOAD_MASK) << A830_ATT_FLAG_STENCIL_LOAD_SHIFT);
                    }
                    if (_hasSepStencil) _sepStencil.load_action = A830_LOAD_ACTION_LOAD;
                    a830ResetRenderEncoderDrawState(self);
                    _pipeBound = NO;
                    _vpDirty = YES;
                    _vsBindlessDirty = YES;
                    _fsBindlessDirty = YES;
                    _vfdDirty = (_pipeline != nil) && !_pipeline->_vfdAttrs.empty();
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
        if (isVs) _vsBindlessDirty = YES;
        else      _fsBindlessDirty = YES;
    }
}

- (void)setVertexTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32) return;
    A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(tex);
    if (_vsTextures[idx] != t) {
        _vsTextures[idx] = t;
        _vsBindlessDirty = YES;
    }
    if (t) {
        if (a830CmdBufDirtyRtAny(_cmdBuf)) [self checkDirtyRtTextureRead:t];
        [self prepareTextureForShaderRead:t isVertexStage:YES];
        a830RetainResourceFast(_cmdBuf, tex);
    }
}

- (void)setFragmentTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32) return;
    A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(tex);
    if (_fsTextures[idx] != t) {
        _fsTextures[idx] = t;
        _fsBindlessDirty = YES;
    }
    if (t) {
        if (a830CmdBufDirtyRtAny(_cmdBuf)) [self checkDirtyRtTextureRead:t];
        [self prepareTextureForShaderRead:t isVertexStage:NO];
        a830RetainResourceFast(_cmdBuf, tex);
    }
}

- (void)setFragmentTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentTexture:textures[i] atIndex:range.location + i];
    }
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)idx {
    if (_ended || idx >= 16) return;
    A830DirectMetalSampler *s = reinterpret_cast<A830DirectMetalSampler *>(sampler);
    if (_vsSamplers[idx] != s) {
        _vsSamplers[idx] = s;
        _vsBindlessDirty = YES;
    }
    if (sampler) a830RetainResourceFast(_cmdBuf, sampler);
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)idx {
    if (_ended || idx >= 16) return;
    A830DirectMetalSampler *s = reinterpret_cast<A830DirectMetalSampler *>(sampler);
    if (_fsSamplers[idx] != s) {
        _fsSamplers[idx] = s;
        _fsBindlessDirty = YES;
    }
    if (sampler) a830RetainResourceFast(_cmdBuf, sampler);
}

- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
    }
}

- (void)textureBarrier {
    if (!_ended) _pendingBarrierMask |= A830_BARRIER_FB_FETCH;
}

- (BOOL)prepareDrawState {
    if (!_pipeline || !_pipeline->_hasRealShaders) return NO;
    const uint64_t dp0 = a830ProfEnabled() ? nowNs() : 0ULL;
    if (!_pipeBound) {
        // Compute pass-backed color mask and unpack per-MRT blend descriptors.
        uint32_t passColorMask = 0u;
        const uint32_t rpMrtLim = std::min<uint32_t>(_rp.color_count, 8u);
        for (uint32_t i = 0u; i < rpMrtLim; ++i) {
            if (_rp.colors[i].pixel_format != A830_CB_FMT_NONE) {
                passColorMask |= (1u << i);
            }
        }
        const auto &mrt = _pipeline->_pipeBundle.mrt;
        const uint32_t effMrtCount = mrt.mrt_count;
        _drawDesc.vs      = &_pipeline->_vsIr3;
        _drawDesc.vs_iova = _pipeline->_vsBo.iova;
        _drawDesc.fs      = (_pipeline->_fsBo.iova != 0ULL) ? &_pipeline->_fsIr3 : nullptr;
        _drawDesc.fs_iova = _pipeline->_fsBo.iova;
        _drawDesc.color_blend_mask = 0u;
        for (uint32_t i = 0u; i < 8u; ++i) {
            _drawDesc.color_blend[i] = a830_color_blend_desc_t{};
            const bool slotBacked = (passColorMask & (1u << i)) != 0u;
            if (slotBacked && i < effMrtCount && mrt.mrts[i].pixel_format != A830_CB_FMT_NONE) {
                _drawDesc.color_blend[i].blend_enable     = mrt.mrts[i].blend_enable ? 1u : 0u;
                _drawDesc.color_blend[i].rgb_op           = a830MapBlendOp(mrt.mrts[i].rgb_blend_op);
                _drawDesc.color_blend[i].alpha_op         = a830MapBlendOp(mrt.mrts[i].alpha_blend_op);
                _drawDesc.color_blend[i].src_rgb    = a830MapBlendFactor(mrt.mrts[i].src_rgb_factor);
                _drawDesc.color_blend[i].dst_rgb    = a830MapBlendFactor(mrt.mrts[i].dst_rgb_factor);
                _drawDesc.color_blend[i].src_alpha  = a830MapBlendFactor(mrt.mrts[i].src_alpha_factor);
                _drawDesc.color_blend[i].dst_alpha  = a830MapBlendFactor(mrt.mrts[i].dst_alpha_factor);
                _drawDesc.color_blend[i].write_mask       = mrt.mrts[i].color_write_mask & 0xFu;
                _drawDesc.color_blend_mask |= (1u << i);
            }
        }
        const bool canUseSds =
            _pipeline->_sdsIova != 0ULL && (_pipeline->_sdsIova & 0xFULL) == 0ULL &&
            _pipeline->_sdsDwords > 0u &&
            (_pipeline->_psoMrtMask == passColorMask) &&
            (effMrtCount <= rpMrtLim) &&
            (_drawDesc.color_blend_mask == passColorMask) &&
            !_pipeline->_fsIr3.per_sample_shading;
        _desiredSdsVa     = canUseSds ? _pipeline->_sdsIova : 0ULL;
        _desiredSdsDwords = canUseSds ? _pipeline->_sdsDwords : 0u;
        _emittedPso       = nil;
        _emittedVsMaxVec4 = 0u;
        _emittedFsMaxVec4 = 0u;
        _vfdAttrCount     = 0u;
        _dirtyMask |= A830_DRAW_DIRTY_PSO_SDS | A830_DRAW_DIRTY_SP_CONFIG |
                      A830_DRAW_DIRTY_RAST | A830_DRAW_DIRTY_VIEWPORT |
                      A830_DRAW_DIRTY_BLEND | A830_DRAW_DIRTY_DEPTH_STENCIL |
                      A830_DRAW_DIRTY_LRZ_VRS | A830_DRAW_DIRTY_VFD;
        _pipeBound = YES;
    }
    if (_vpDirty) {
        _vpDirty = NO;
    }

    auto allocLocalScratch = [&](uint32_t bytes, void **outCpu) -> uint64_t {
        return a830AllocCmdBufScratch(_cmdBuf, bytes, outCpu);
    };

    auto stageMisalignedUboCached = [&](uint64_t origVa, const uint8_t *cpuPtr, uint64_t wantSz) -> uint64_t {
        for (uint32_t ci = 0u; ci < _stagedUboCount; ++ci) {
            if (_stagedUbos[ci].origVa == origVa && _stagedUbos[ci].size >= wantSz) {
                if (a830ProfEnabled()) gA830Prof.stagedUboHits.fetch_add(1ULL, std::memory_order_relaxed);
                return _stagedUbos[ci].stagedVa;
            }
        }
        if (a830ProfEnabled()) gA830Prof.stagedUboMisses.fetch_add(1ULL, std::memory_order_relaxed);
        void *dst = nullptr;
        const uint64_t staged = allocLocalScratch(static_cast<uint32_t>(wantSz), &dst);
        if (!staged || !dst) return 0ULL;
        std::memcpy(dst, cpuPtr, static_cast<size_t>(wantSz));
        const uint32_t slot = (_stagedUboCount < 16u) ? _stagedUboCount++ : 15u;
        _stagedUbos[slot] = { origVa, wantSz, staged };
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
                    for (uint32_t k = 0u; k < _stibWriteCount; ++k) {
                        if (_stibWriteIovas[k] == writeIova) { seen = true; break; }
                    }
                    if (!seen) {
                        if (_stibWriteCount < 4u) {
                            _stibWriteIovas[_stibWriteCount++] = writeIova;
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
        __atomic_thread_fence(__ATOMIC_RELEASE);
        _gfxBlVa[descSet] = slabIova;
        _gfxBlDirtyMask |= static_cast<uint8_t>(1u << descSet);
        const uint8_t blBit = static_cast<uint8_t>(1u << descSet);
        if (hasUcheWrite) _gfxBlUcheWriteMask |= blBit;
        else              _gfxBlUcheWriteMask &= ~blBit;
    };

    if (_vsBindlessDirty || _fsBindlessDirty) {
        const uint64_t bt0 = a830ProfEnabled() ? nowNs() : 0ULL;
        if (_vsBindlessDirty) {
            packStageBindless(0u, _pipeline->_vsHasBindless, _pipeline->_vsBindings, _pipeline->_vsPrebakedSamplers,
                              _pipeline->_vsMaxDescSlot, _vsBufIovas, _vsBufSizes, _vsBufCpu,
                              _vsTextures, _vsSamplers);
            if (packOk) _vsBindlessDirty = NO;
        }
        if (packOk && _fsBindlessDirty) {
            packStageBindless(1u, _pipeline->_fsHasBindless, _pipeline->_fsBindings, _pipeline->_fsPrebakedSamplers,
                              _pipeline->_fsMaxDescSlot, _fsBufIovas, _fsBufSizes, _fsBufCpu,
                              _fsTextures, _fsSamplers);
            if (packOk) _fsBindlessDirty = NO;
        }
        if (bt0) gA830Prof.bindlessNs.fetch_add(nowNs() - bt0, std::memory_order_relaxed);
        if (!packOk) return NO;
    }
    if (a830ProfEnabled()) gA830Prof.draws.fetch_add(1ULL, std::memory_order_relaxed);

    // Bake VFD vertex buffers + attribute fetch descriptors only when PSO or VS buffers changed.
    if (_vfdDirty && !_pipeline->_vfdAttrs.empty() && !_pipeline->_vfdBindings.empty()) {
        const uint32_t bc = static_cast<uint32_t>(std::min<size_t>(_pipeline->_vfdBindings.size(), 16u));
        const uint32_t ac = static_cast<uint32_t>(std::min<size_t>(_pipeline->_vfdAttrs.size(), 16u));
        bool allBound = true;
        uint64_t nextVbVa[16]{};
        uint32_t nextVbSize[16]{};
        uint32_t nextVbStride[16]{};
        for (uint32_t i = 0u; i < bc; ++i) {
            const auto &bs = _pipeline->_vfdBindings[i];
            const uint64_t va = (bs.metalBufferIndex < 32u) ? _vsBufIovas[bs.metalBufferIndex] : 0ULL;
            const uint64_t sz = (bs.metalBufferIndex < 32u) ? _vsBufSizes[bs.metalBufferIndex] : 0ULL;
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
                const auto &as = _pipeline->_vfdAttrs[i];
                const auto &bs = _pipeline->_vfdBindings[as.bindingSlot];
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
            if (_vfdBindingCount != bc || _vfdAttrCount != ac ||
                std::memcmp(_vfdVbVa, nextVbVa, bc * sizeof(uint64_t)) != 0 ||
                std::memcmp(_vfdVbSize, nextVbSize, bc * sizeof(uint32_t)) != 0 ||
                std::memcmp(_vfdVbStride, nextVbStride, bc * sizeof(uint32_t)) != 0 ||
                std::memcmp(_vfdFetchInstr, nextFetch, ac * sizeof(uint32_t)) != 0 ||
                std::memcmp(_vfdFetchStepRate, nextStep, ac * sizeof(uint32_t)) != 0 ||
                std::memcmp(_vfdDestCntl, nextDest, ac * sizeof(uint32_t)) != 0) {
                _dirtyMask |= A830_DRAW_DIRTY_VFD;
                _vfdBindingCount = bc;
                _vfdAttrCount    = ac;
                std::memcpy(_vfdVbVa, nextVbVa, bc * sizeof(uint64_t));
                std::memcpy(_vfdVbSize, nextVbSize, bc * sizeof(uint32_t));
                std::memcpy(_vfdVbStride, nextVbStride, bc * sizeof(uint32_t));
                std::memcpy(_vfdFetchInstr, nextFetch, ac * sizeof(uint32_t));
                std::memcpy(_vfdFetchStepRate, nextStep, ac * sizeof(uint32_t));
                std::memcpy(_vfdDestCntl, nextDest, ac * sizeof(uint32_t));
            }
            _vfdDirty = NO;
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
            A830DirectMetalTexture *tx = _fsTextures[ti];
            const size_t rem = sizeof(texBuf) - texOff;
            const int n = tx
                ? std::snprintf(texBuf + texOff, rem, " t%u=%ux%u(f=%u,l=%u,m=%u)",
                                ti,
                                static_cast<unsigned>(tx->_width),
                                static_cast<unsigned>(tx->_height),
                                static_cast<unsigned>(tx->_nmPixelFormat),
                                static_cast<unsigned>([tx a830EffectiveLayout]),
                                static_cast<unsigned>(tx->_mipmapLevelCount))
                : std::snprintf(texBuf + texOff, rem, " t%u=nil", ti);
            if (n > 0) texOff += (static_cast<size_t>(n) < rem) ? static_cast<size_t>(n) : (rem - 1u);
        }
        a830LogDiag("[A830-DRAW] pid=%d draw=%u vs=%s fs=%s vp=(%.0f,%.0f,%.0f,%.0f) sc=(%u,%u,%u,%u)%s",
                    static_cast<int>(getpid()), di,
                    _pipeline->_vsName ? [_pipeline->_vsName UTF8String] : "?",
                    _pipeline->_fsName ? [_pipeline->_fsName UTF8String] : "?",
                    _vpScissor.origin_x, _vpScissor.origin_y, _vpScissor.width, _vpScissor.height,
                    static_cast<unsigned>(_vpScissor.scissor_x), static_cast<unsigned>(_vpScissor.scissor_y),
                    static_cast<unsigned>(_vpScissor.scissor_w), static_cast<unsigned>(_vpScissor.scissor_h),
                    texBuf);
    }
#endif
    return packOk;
}

- (BOOL)a830EmitPreparedDraw {
    const uint32_t needDw = 2048u +
        static_cast<uint32_t>(_pipeline->_vsImmWords.size() + _pipeline->_fsImmWords.size());
    if (!a830EnsureDrawCs(self, needDw)) {
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal draw_cs IB2 allocation failed"];
        return NO;
    }

    uint32_t fsNtex = 0u, fsNsamp = 0u;
    for (uint32_t ti = 0u; ti < 32u; ++ti) {
        if (_fsTextures[ti]) fsNtex = ti + 1u;
    }
    for (uint32_t si = 0u; si < 16u; ++si) {
        if (_fsSamplers[si]) fsNsamp = si + 1u;
    }
    uint32_t fbNtex = 0u;
    if (_pipeline->_fsIr3.uses_fb_fetch) {
        for (uint32_t rt = 0u; rt < 8u; ++rt) {
            if ((_pipeline->_fsIr3.fb_fetch_mask & (1u << rt)) != 0u) fbNtex = rt + 1u;
        }
        if (fbNtex > 8u) fbNtex = 8u;
    }
    const uint32_t spPsNtex = (fbNtex > fsNtex) ? fbNtex : fsNtex;
    _drawDesc.fs_texture_mask = (fsNtex > 0u) ? ((fsNtex >= 32u) ? 0xFFFFFFFFu : ((1u << fsNtex) - 1u)) : 0u;
    _drawDesc.fs_sampler_mask = (fsNsamp > 0u) ? ((fsNsamp >= 16u) ? 0xFFFFu : ((1u << fsNsamp) - 1u)) : 0u;

    // 0. Reserve a patchable 16-dw fb_fetch barrier slot strictly BEFORE bindless/SDS/draw.
    const bool needFbBarrier =
        ((_pendingBarrierMask & A830_BARRIER_FB_FETCH) != 0u) ||
        (fbNtex > 0u && _passDrawCount > 0u);
    if (needFbBarrier) {
        uint32_t barOff = 0u;
        if (a830_rp_emit_patchable_fb_barrier_slot(&_drawCsStream, &barOff) != A830_OK) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal fb_fetch barrier slot emit failed"];
            return NO;
        }
        a830RecordBarrierPatch(self, barOff);
    }
    _drawDesc.memory_barrier_mask = _pendingBarrierMask & ~A830_BARRIER_FB_FETCH;
    _pendingBarrierMask = 0u;

    // 1. Emit dirty GFX bindless bases + invalidate.
    bool wroteBl = false;
    uint8_t dmask = _gfxBlDirtyMask;
    while (dmask != 0u) {
        const uint32_t sl = static_cast<uint32_t>(__builtin_ctz(dmask));
        dmask &= static_cast<uint8_t>(dmask - 1u);
        if (_gfxBlVa[sl] != 0ULL) {
            const uint64_t encoded = pm4_a830_pack_bindless_base_desc(_gfxBlVa[sl], PM4_A830_BINDLESS_DESC_64B);
            if (a830_pm4_emit_reg64(&_drawCsStream, PM4_A830_REG_SP_GFX_BINDLESS_BASE(sl), encoded) != A830_OK) {
                [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                    detail:@"A830DirectMetal GFX bindless base emit failed"];
                return NO;
            }
            wroteBl = true;
        }
    }
    if (wroteBl) {
        if (a830_pm4_emit_reg(&_drawCsStream, PM4_A830_REG_SP_GFX_BINDLESS_INVALIDATE, 1u) != A830_OK) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal GFX bindless invalidate emit failed"];
            return NO;
        }
    }
    _gfxBlDirtyMask = 0u;

    // 2. Bind/disable pre-baked PSO CP_SET_DRAW_STATE group 0 lazily after any fb_fetch barrier.
    if (_desiredSdsVa != 0ULL && _desiredSdsDwords > 0u) {
        if (_activeSdsVa != _desiredSdsVa || _activeSdsDwords != _desiredSdsDwords) {
            const uint32_t sdsPkt[3] = {
                (_desiredSdsDwords & 0xFFFFu) | (1u << 16u) | (7u << 20u),
                static_cast<uint32_t>(_desiredSdsVa & 0xFFFFFFFFULL),
                static_cast<uint32_t>(_desiredSdsVa >> 32u),
            };
            if (a830_pm4_emit_pkt7(&_drawCsStream, A830_CP_SET_DRAW_STATE, sdsPkt, 3u) != A830_OK) {
                [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                    detail:@"A830DirectMetal SDS bind emit failed"];
                return NO;
            }
            _activeSdsVa     = _desiredSdsVa;
            _activeSdsDwords = _desiredSdsDwords;
            _usedSds         = 1u;
        }
    } else if (_activeSdsVa != 0ULL) {
        const uint32_t disG0[3] = { (1u << 17u), 0u, 0u };
        if (a830_pm4_emit_pkt7(&_drawCsStream, A830_CP_SET_DRAW_STATE, disG0, 3u) != A830_OK) {
            [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                                detail:@"A830DirectMetal SDS disable emit failed"];
            return NO;
        }
        _activeSdsVa     = 0ULL;
        _activeSdsDwords = 0u;
    }

    // 3. Stack copy of pre-baked PSO draw state template + per-draw dirty mask.
    a830_pm4_cabi_draw_state_t cabi = _pipeline->_psoDrawState;
    cabi.rp_sample_count    = static_cast<uint8_t>(_rp.sample_count ? _rp.sample_count : 1u);
    cabi.vp_xform_disable   = _vpXformDisable ? 1u : 0u;
    cabi.znear_clip_disable = _depthClamp ? 1u : 0u;
    cabi.zfar_clip_disable  = _depthClamp ? 1u : 0u;

    a830_pm4_cabi_const_span_t vsSpan{}, fsSpan{};
    const uint32_t vsImmVec4 = static_cast<uint32_t>(_pipeline->_vsImmWords.size() / 4u);
    const uint32_t fsImmVec4 = static_cast<uint32_t>(_pipeline->_fsImmWords.size() / 4u);
    uint32_t vsMaxVec4 = 0u, fsMaxVec4 = 0u;
    if (vsImmVec4 > 0u) {
        vsSpan.dst_vec4   = _pipeline->_vsImmOffsetVec4;
        vsSpan.count_vec4 = vsImmVec4;
        vsSpan.dwords     = _pipeline->_vsImmWords.data();
        cabi.vs_const_spans      = &vsSpan;
        cabi.vs_const_span_count = 1u;
        vsMaxVec4 = vsSpan.dst_vec4 + vsSpan.count_vec4;
        cabi.vs_const_max_vec4   = vsMaxVec4;
    }
    if (fsImmVec4 > 0u) {
        fsSpan.dst_vec4   = _pipeline->_fsImmOffsetVec4;
        fsSpan.count_vec4 = fsImmVec4;
        fsSpan.dwords     = _pipeline->_fsImmWords.data();
        cabi.fs_const_spans      = &fsSpan;
        cabi.fs_const_span_count = 1u;
        fsMaxVec4 = fsSpan.dst_vec4 + fsSpan.count_vec4;
        cabi.fs_const_max_vec4   = fsMaxVec4;
    }
    if (_pipeline->_vsConstsUboIdx >= 0 && _pipeline->_vsConstsUboIdx < 16 && _pipeline->_vsConstDataSize > 0u) {
        const uint32_t u = static_cast<uint32_t>(_pipeline->_vsConstsUboIdx);
        const uint64_t uva = _pipeline->_vsBo.iova + _pipeline->_vsConstDataOffset;
        const uint32_t vec4s = static_cast<uint32_t>(std::min<uint64_t>((_pipeline->_vsConstDataSize + 15ULL) / 16ULL, 0x7FFFULL));
        cabi.vs_ubo_mask |= static_cast<uint16_t>(1u << u);
        cabi.vs_ubo_desc[u][0] = pm4_a830_pack_ubo_dw0(uva);
        cabi.vs_ubo_desc[u][1] = pm4_a830_pack_ubo_dw1(uva, vec4s);
    }
    if (_pipeline->_fsConstsUboIdx >= 0 && _pipeline->_fsConstsUboIdx < 16 && _pipeline->_fsConstDataSize > 0u) {
        const uint32_t u = static_cast<uint32_t>(_pipeline->_fsConstsUboIdx);
        const uint64_t uva = _pipeline->_fsBo.iova + _pipeline->_fsConstDataOffset;
        const uint32_t vec4s = static_cast<uint32_t>(std::min<uint64_t>((_pipeline->_fsConstDataSize + 15ULL) / 16ULL, 0x7FFFULL));
        cabi.fs_ubo_mask |= static_cast<uint16_t>(1u << u);
        cabi.fs_ubo_desc[u][0] = pm4_a830_pack_ubo_dw0(uva);
        cabi.fs_ubo_desc[u][1] = pm4_a830_pack_ubo_dw1(uva, vec4s);
    }

    if (_vfdAttrCount > 0u) {
        cabi.has_cabi_vfd      = 1u;
        cabi.vfd_binding_count = _vfdBindingCount;
        cabi.vfd_attr_count    = _vfdAttrCount;
        std::memcpy(cabi.vfd_vb_va, _vfdVbVa, _vfdBindingCount * sizeof(uint64_t));
        std::memcpy(cabi.vfd_vb_size, _vfdVbSize, _vfdBindingCount * sizeof(uint32_t));
        std::memcpy(cabi.vfd_vb_stride, _vfdVbStride, _vfdBindingCount * sizeof(uint32_t));
        std::memcpy(cabi.vfd_fetch_instr, _vfdFetchInstr, _vfdAttrCount * sizeof(uint32_t));
        std::memcpy(cabi.vfd_fetch_step_rate, _vfdFetchStepRate, _vfdAttrCount * sizeof(uint32_t));
        std::memcpy(cabi.vfd_dest_cntl, _vfdDestCntl, _vfdAttrCount * sizeof(uint32_t));
    }

    uint32_t baseOff = UINT32_MAX, loadOff = UINT32_MAX, scOff = UINT32_MAX;
    if (fbNtex > 0u) {
        cabi.fb_fetch_ntex         = fbNtex;
        cabi.fb_fetch_use_indirect = 1u;
        cabi.out_fb_base_patch_off = &baseOff;
        cabi.out_fb_load_patch_off = &loadOff;
        cabi.out_sc_cntl_patch_off = &scOff;
    }

    const bool samePso = (_emittedPso == _pipeline);
    const uint8_t singlePrimCat = (cabi.fs_uses_uav_store != 0u) ? 1u : (fbNtex > 0u ? 2u : 0u);
    uint32_t drawDirty = (_passDrawCount == 0u) ? A830_DRAW_DIRTY_ALL : _dirtyMask;
    if (!samePso || vsMaxVec4 > _emittedVsMaxVec4 || fsMaxVec4 > _emittedFsMaxVec4 ||
        spPsNtex != _emittedSpPsNtex || fsNsamp != _emittedFsNsamp) {
        drawDirty |= A830_DRAW_DIRTY_SP_CONFIG;
    }
    if (_passDrawCount > 0u && singlePrimCat != _emittedSinglePrimCat) {
        drawDirty |= A830_DRAW_DIRTY_RAST;
    }
    const uint8_t flipW = ((_drawDesc.viewport.width < 0.0) != (_drawDesc.viewport.height < 0.0)) ? 1u : 0u;
    if (_passDrawCount > 0u && flipW != _emittedFlipWinding) {
        drawDirty |= A830_DRAW_DIRTY_RAST;
    }
    uint8_t prEn = 0u;
    uint32_t prIdx = 0u;
    if (_drawDesc.indexed != 0u) {
        if (_drawDesc.prim_restart_explicit != 0u) {
            prEn = _drawDesc.prim_restart_enable ? 1u : 0u;
        } else {
            prEn = (_drawDesc.primitive_type == A830_PRIM_TRIANGLE_STRIP ||
                    _drawDesc.primitive_type == A830_PRIM_LINE_STRIP) ? 1u : 0u;
        }
        if (prEn) {
            prIdx = (_drawDesc.prim_restart_explicit != 0u && _drawDesc.prim_restart_has_custom != 0u)
                ? ((_drawDesc.index_type == 0u) ? (_drawDesc.prim_restart_custom_index & 0xFFFFu)
                                                : _drawDesc.prim_restart_custom_index)
                : ((_drawDesc.index_type == 0u) ? 0xFFFFu : 0xFFFFFFFFu);
        }
    }
    if (!_emittedPrValid || prEn != _emittedPrEn || (prEn && prIdx != _emittedPrIdx)) {
        drawDirty |= A830_DRAW_DIRTY_PRIM_RESTART;
    }

    uint8_t lrzChanged = 0u;
    cabi.skip_pso_immutable = (samePso || _desiredSdsVa != 0ULL) ? 1u : 0u;
    cabi.skip_sp_config     = ((drawDirty & A830_DRAW_DIRTY_SP_CONFIG) == 0u) ? 1u : 0u;
    cabi.use_dirty_mask     = 1u;
    cabi.dirty_mask         = drawDirty;
    cabi.out_lrz_changed    = &lrzChanged;

    const a830_status_t st = a830_pm4_emit_draw_with_cabi_state(&_drawCsStream, &_drawDesc, &cabi);
    if (st != A830_OK) {
        a830NoteErrorOnce("rp-draw", static_cast<NSInteger>(st),
                          "st=%d draw=%u prim=%u indexed=%u", static_cast<int>(st),
                          _passDrawCount, static_cast<unsigned>(_drawDesc.primitive_type),
                          static_cast<unsigned>(_drawDesc.indexed));
        [_cmdBuf markEncodingError:MTLCommandBufferErrorInternal
                            detail:@"A830DirectMetal draw emission failed"];
        return NO;
    }

    if (baseOff != UINT32_MAX || loadOff != UINT32_MAX || scOff != UINT32_MAX) {
        a830RecordFbPatch(self, A830FbFetchPatch{ baseOff, loadOff, scOff });
    }
    if (_gfxBlUcheWriteMask != 0u) {
        a830CmdBufDirectMarkUcheDirty(_cmdBuf);
    }
    _drawCsWords = _drawCsStream.word_count;
    _passDrawCount++;
    _hasDraws = YES;
    _drawnColorMask |= _drawDesc.color_blend_mask;
    if (fbNtex > 0u || _pipeline->_fsIr3.uses_fb_fetch) {
        _passUsesFbFetch = YES;
        _fbFetchMask |= _pipeline->_fsIr3.fb_fetch_mask;
    }
    for (uint32_t i = 0u; i < 8u; ++i) {
        if ((_drawDesc.color_blend_mask & (1u << i)) != 0u && _drawDesc.color_blend[i].blend_enable != 0u) {
            _passUsesBlend = YES;
            break;
        }
    }
    _dirtyMask            = lrzChanged ? A830_DRAW_DIRTY_LRZ_VRS : 0u;
    _emittedPso           = _pipeline;
    _emittedSinglePrimCat = singlePrimCat;
    _emittedFlipWinding   = flipW;
    _emittedPrValid       = 1u;
    _emittedPrEn          = prEn;
    _emittedPrIdx         = prIdx;
    _emittedSpPsNtex      = spPsNtex;
    _emittedFsNsamp       = fsNsamp;
    if (vsMaxVec4 > _emittedVsMaxVec4) _emittedVsMaxVec4 = vsMaxVec4;
    if (fsMaxVec4 > _emittedFsMaxVec4) _emittedFsMaxVec4 = fsMaxVec4;
    return YES;
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:1 baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instCount baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount baseInstance:(NSUInteger)baseInst {
    if (_ended || !_pipeline || !_pipeline->_hasRealShaders || count == 0 || instCount == 0) return;
    if (![self prepareDrawState]) return;
    _drawDesc.primitive_type  = static_cast<a830_primitive_type_t>(a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)));
    _drawDesc.indexed         = 0u;
    _drawDesc.is_indirect     = 0u;
    _drawDesc.index_bo        = nullptr;
    _drawDesc.vertex_start    = static_cast<uint32_t>(start);
    _drawDesc.vertex_count    = static_cast<uint32_t>(count);
    _drawDesc.instance_count  = static_cast<uint32_t>(instCount);
    _drawDesc.base_vertex     = 0;
    _drawDesc.base_instance   = static_cast<uint32_t>(baseInst);
    _drawDesc.prim_restart_explicit = 0u;
    [self a830EmitPreparedDraw];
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
    if (_ended || !_pipeline || !_pipeline->_hasRealShaders || !indirectBuffer) return;
    A830DirectMetalBuffer *indb = reinterpret_cast<A830DirectMetalBuffer *>(indirectBuffer);
    const uint64_t indVa = [indb a830Iova] + indirectBufferOffset;
    if (indVa == 0ULL || (indVa & 3ULL) != 0ULL) return;
    [_cmdBuf retainResourceIfNeeded:indb];
    if (![self prepareDrawState]) return;
    _drawDesc.primitive_type       = static_cast<a830_primitive_type_t>(a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)));
    _drawDesc.indexed              = 0u;
    _drawDesc.is_indirect          = 1u;
    _drawDesc.index_bo             = nullptr;
    _drawDesc.indirect_iova        = indVa;
    _drawDesc.indirect_offset      = 0u;
    _drawDesc.indirect_draw_count  = 1u;
    _drawDesc.indirect_stride      = 16u;
    _drawDesc.prim_restart_explicit = 0u;
    [self a830EmitPreparedDraw];
}

- (void)a830ResolvePrimRestartForIndexType:(uint32_t)nmIdxType
                                  outFlags:(uint32_t *)outFlags
                                  outIndex:(uint32_t *)outIdx {
    uint32_t prFlags = 0u, prIdx = 0u;
    if (_primitiveRestartMode == 1u) {
        prFlags = A830_CB_PRIM_RESTART_FLAG_DISABLE;
    } else if (_primitiveRestartMode == 2u) {
        prFlags = A830_CB_PRIM_RESTART_FLAG_CUSTOM_INDEX;
        prIdx = _primitiveRestartHasCustomIndex
            ? _primitiveRestartCustomIndex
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
    if (_ended || !_pipeline || !_pipeline->_hasRealShaders || !indexBuffer || !indirectBuffer) return;
    A830DirectMetalBuffer *ib   = reinterpret_cast<A830DirectMetalBuffer *>(indexBuffer);
    A830DirectMetalBuffer *indb = reinterpret_cast<A830DirectMetalBuffer *>(indirectBuffer);
    const uint64_t idxVa = [ib a830Iova] + indexBufferOffset;
    const uint64_t idxSz = (ib->_length > indexBufferOffset) ? (ib->_length - indexBufferOffset) : 0ULL;
    const uint64_t indVa = [indb a830Iova] + indirectBufferOffset;
    const uint32_t nmIdxType = (indexType == MTLIndexTypeUInt32) ? A830_INDEX_TYPE_UINT32 : A830_INDEX_TYPE_UINT16;
    const uint64_t elemBytes = (nmIdxType == A830_INDEX_TYPE_UINT32) ? 4ULL : 2ULL;
    if (idxVa == 0ULL || indVa == 0ULL || (indVa & 3ULL) != 0ULL || idxSz < elemBytes) return;
    [_cmdBuf retainResourceIfNeeded:ib];
    [_cmdBuf retainResourceIfNeeded:indb];
    if (![self prepareDrawState]) return;
    uint32_t prFlags = 0u, prIdx = 0u;
    [self a830ResolvePrimRestartForIndexType:nmIdxType outFlags:&prFlags outIndex:&prIdx];
    a830_bo_t idxBo{};
    idxBo.handle = 1ULL;
    idxBo.iova   = idxVa;
    idxBo.size   = idxSz;
    _drawDesc.primitive_type           = static_cast<a830_primitive_type_t>(a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)));
    _drawDesc.indexed                  = 1u;
    _drawDesc.is_indirect              = 1u;
    _drawDesc.index_bo                 = &idxBo;
    _drawDesc.index_offset             = 0u;
    _drawDesc.index_type               = nmIdxType;
    _drawDesc.indirect_iova            = indVa;
    _drawDesc.indirect_offset          = 0u;
    _drawDesc.indirect_draw_count      = 1u;
    _drawDesc.indirect_stride          = 20u;
    _drawDesc.prim_restart_explicit    = (prFlags != 0u) ? 1u : 0u;
    _drawDesc.prim_restart_enable      = ((prFlags & A830_CB_PRIM_RESTART_FLAG_DISABLE) == 0u && prFlags != 0u) ? 1u : 0u;
    _drawDesc.prim_restart_has_custom  = ((prFlags & A830_CB_PRIM_RESTART_FLAG_CUSTOM_INDEX) != 0u) ? 1u : 0u;
    _drawDesc.prim_restart_custom_index = prIdx;
    [self a830EmitPreparedDraw];
    _drawDesc.index_bo = nullptr;
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    if (_ended || !_pipeline || !_pipeline->_hasRealShaders || !indexBuffer || indexCount == 0 || instCount == 0) return;
    A830DirectMetalBuffer *ib = reinterpret_cast<A830DirectMetalBuffer *>(indexBuffer);
    [_cmdBuf retainResourceIfNeeded:ib];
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
    _drawDesc.primitive_type            = static_cast<a830_primitive_type_t>(a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)));
    _drawDesc.indexed                   = 1u;
    _drawDesc.is_indirect               = 0u;
    _drawDesc.index_bo                  = &idxBo;
    _drawDesc.index_offset              = 0u;
    _drawDesc.index_type                = nmIdxType;
    _drawDesc.vertex_start              = 0u;
    _drawDesc.vertex_count              = static_cast<uint32_t>(indexCount);
    _drawDesc.instance_count            = static_cast<uint32_t>(instCount);
    _drawDesc.base_vertex               = static_cast<int32_t>(baseVertex);
    _drawDesc.base_instance             = static_cast<uint32_t>(baseInstance);
    _drawDesc.prim_restart_explicit     = (prFlags != 0u) ? 1u : 0u;
    _drawDesc.prim_restart_enable       = ((prFlags & A830_CB_PRIM_RESTART_FLAG_DISABLE) == 0u && prFlags != 0u) ? 1u : 0u;
    _drawDesc.prim_restart_has_custom   = ((prFlags & A830_CB_PRIM_RESTART_FLAG_CUSTOM_INDEX) != 0u) ? 1u : 0u;
    _drawDesc.prim_restart_custom_index = prIdx;
    [self a830EmitPreparedDraw];
    _drawDesc.index_bo = nullptr;
}

- (void)endEncoding {
    if (_ended) return;
    const uint64_t rpe0 = a830ProfEnabled() ? nowNs() : 0ULL;
    _ended = YES;
    if (_hasRenderPass) {
        if (__builtin_expect(gA830TraceFilter.active ||
                               ((a830RuntimeCtrlFlags(a830QueueStat(a830CmdBufQueue(_cmdBuf))) & A830_CTRL_LOG_PASS) != 0u), 0)) {
            const uint32_t dsSid = _dbgDsSid;
            const BOOL hasColor0 = (_rp.color_count > 0u && _rp.colors[0].pixel_format != A830_CB_FMT_NONE);
            const A830RenderPassAttachmentDesc &att = hasColor0 ? _rp.colors[0] : _rp.depth_stencil;
            const uint32_t attSid = hasColor0 ? _dbgRt0Sid : dsSid;
            if (a830DbgMatchFilter(att.width, att.height, attSid) || a830DbgMatchFilter(_rp.depth_stencil.width, _rp.depth_stencil.height, dsSid)) {
                const uint32_t draws = _passDrawCount;
                char texBuf[768];
                size_t texOff = 0u;
                texBuf[0] = '\0';
                for (uint32_t ti = 0u; ti < 9u; ++ti) {
                    A830DirectMetalTexture *tx = _fsTextures[ti];
                    if (!tx) continue;
                    if (texOff < sizeof(texBuf) - 1u) {
                        const size_t rem = sizeof(texBuf) - texOff;
                        const int n = std::snprintf(texBuf + texOff, rem,
                            " t%u=%ux%u(f=%u,lay=%u,m=%u,p=%u,ty=%u)", ti,
                            static_cast<unsigned>(a830TexWidth(tx)), static_cast<unsigned>(a830TexHeight(tx)),
                            static_cast<unsigned>(tx->_nmPixelFormat),
                            static_cast<unsigned>([tx a830EffectiveLayout]),
                            static_cast<unsigned>(tx->_mipmapLevelCount),
                            static_cast<unsigned>([tx a830BasePitch]),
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
                const char c0l = hasColor0 ? loadCh(_rp.colors[0].load_action) : '-';
                const char c0s = hasColor0 ? storeCh(_rp.colors[0].store_action) : '-';
                const char dsl = _rp.has_depth_stencil ? loadCh(_rp.depth_stencil.load_action) : '-';
                const char dss = _rp.has_depth_stencil ? storeCh(_rp.depth_stencil.store_action) : '-';
                const uint16_t lay = att.layout;
                const uint32_t resTiled = (_rpResolveCount > 0u && _rpResolveDescs[0].layout == A830_LAYOUT_TILED_6_3) ? 1u : 0u;
                const uint32_t resUbwc  = (_rpResolveCount > 0u && _rpResolveDescs[0].layout == A830_LAYOUT_UBWC_4) ? 1u : 0u;
                const uint32_t resPitch = (_rpResolveCount > 0u) ? _rpResolveDescs[0].stride_bytes : 0u;
                a830LogDiag("[A830-RP] pid=%d rt=%ux%u fmt=%u tile=%u ubwc=%u pitch=%u sid=%u plannedMode=%u samples=%u res=%u/%u/%u c0ls=%c/%c dsls=%c/%c vp=(%.0f,%.0f,%.0f,%.0f) sc=(%u,%u,%u,%u) vs=%s fs=%s draws=%u%s prog=%s",
                    static_cast<int>(getpid()), att.width, att.height, att.pixel_format,
                    lay == A830_LAYOUT_TILED_6_3 ? 1u : 0u, lay == A830_LAYOUT_UBWC_4 ? 1u : 0u, att.stride_bytes,
                    attSid, static_cast<unsigned>(_rp.render_mode), static_cast<unsigned>(_rp.sample_count),
                    resTiled, resUbwc, resPitch, c0l, c0s, dsl, dss,
                    _vpScissor.origin_x, _vpScissor.origin_y, _vpScissor.width, _vpScissor.height,
                    static_cast<unsigned>(_vpScissor.scissor_x), static_cast<unsigned>(_vpScissor.scissor_y),
                    static_cast<unsigned>(_vpScissor.scissor_w), static_cast<unsigned>(_vpScissor.scissor_h),
                    (_pipeline && _pipeline->_vsName) ? [_pipeline->_vsName UTF8String] : "?",
                    (_pipeline && _pipeline->_fsName) ? [_pipeline->_fsName UTF8String] : "?", draws,
                    texBuf, getprogname());
            }
        }
        if (![self closePassForSplitForcingStore:NO]) {
            for (uint32_t i = 0u; i < _rotStoreCount; ++i) _rotStoreBackings[i] = nil;
            _rotStoreCount = 0u;
            [super endEncoding];
            return;
        }
        for (uint32_t i = 0u; i < _ownRtCount; ++i) {
            if (_ownRtIovas[i] != 0ULL && _ownRtStore[i]) {
                [_cmdBuf markDirtyRtIova:_ownRtIovas[i] isDepth:NO];
            }
        }
        for (uint32_t i = 0u; i < _resolveRtCount; ++i) {
            [_cmdBuf markDirtyRtIova:_resolveRtIovas[i] isDepth:NO];
        }
        for (uint32_t i = 0u; i < _stibWriteCount; ++i) {
            [_cmdBuf markDirtyRtIova:_stibWriteIovas[i] isDepth:NO];
        }
        if (_rp.has_depth_stencil && _depthRtRootIova != 0ULL &&
            _rp.depth_stencil.store_action != A830_STORE_ACTION_DONT_CARE) {
            [_cmdBuf markDirtyRtIova:_depthRtRootIova isDepth:YES];
        }
        for (uint32_t i = 0u; i < _rotStoreCount; ++i) {
            if (_rotStoreBackings[i]) {
                [_rotStoreBackings[i] emitGpuRotateStoreOnCommandBuffer:_cmdBuf];
                _rotStoreBackings[i] = nil;
            }
        }
        _rotStoreCount = 0u;
    }
    if (rpe0) gA830Prof.rpEndNs.fetch_add(nowNs() - rpe0, std::memory_order_relaxed);
    if (a830DebugQcEnabledForStat(a830QueueStat(a830CmdBufQueue(_cmdBuf)))) {
        static std::atomic<uint32_t> sPassCnt{0u};
        const uint32_t pn = sPassCnt.fetch_add(1u, std::memory_order_relaxed);
        if (pn < 4u) {
            a830LogDiag("[A830Dbg] endEncoding pass#%u rt=%ux%u mode=%u subSc=%d hasDraws=%d",
                    pn, _rtWidth, _rtHeight, _rp.render_mode, _hasSubpassScissor ? 1 : 0,
                    _hasDraws ? 1 : 0);
        }
    }
    [super endEncoding];
}

@end
