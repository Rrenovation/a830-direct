// SPDX-License-Identifier: MIT
// A830DirectMetalRenderEncoder 3D/GMEM/SYSMEM pass recording and draw hot path.
#include "A830MetalInternal.h"

static char sA830DbgDsSidKey;

static inline const uint32_t *a830DefaultSamplerDesc() {
    struct A830DefaultSamplerBox {
        uint32_t words[16];
    };
    static const A830DefaultSamplerBox box = []() {
        A830DefaultSamplerBox b{};
        NmA830SamplerDescParams defS{};
        defS.min_filter = 1u; defS.mag_filter = 1u; defS.max_anisotropy = 1u;
        defS.addr_s = NM_A740_ADDR_CLAMP_TO_EDGE;
        defS.addr_t = NM_A740_ADDR_CLAMP_TO_EDGE;
        defS.addr_r = NM_A740_ADDR_CLAMP_TO_EDGE;
        defS.lod_max_clamp = 16.0f;
        (void)nm_a830_pack_sampler_descriptor(&defS, b.words);
        return b;
    }();
    return box.words;
}

static inline const uint32_t *a830NullTextureDesc() {
    struct A830NullTexBox {
        uint32_t words[16];
    };
    static const A830NullTexBox box = []() {
        A830NullTexBox b{};
        (void)nm_a830_pack_null_texture_descriptor(b.words);
        return b;
    }();
    return box.words;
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
    _cullMode = NM_CULL_NONE;
    _frontCw = NO;
    _depthBias = 0.0f;
    _depthSlopeScale = 0.0f;
    _depthBiasClamp = 0.0f;
    _depthClamp = NO;
    _vpXformDisable = NO;
    _primitiveRestartMode = 0u;
    _primitiveRestartHasCustomIndex = NO;
    _primitiveRestartCustomIndex = 0u;
    _dsPayload = NmDepthStencilPayload{};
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
    _prePassBarrierInserted = NO;
    _ownRtCount       = 0u;
    _resolveRtCount   = 0u;
    _stibWriteCount   = 0u;
    _rotStoreCount    = 0u;
    _depthRtRootIova  = 0ULL;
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

    NmRenderPassBeginPayload rp{};
    NmRenderPassAttachmentDesc resolveDescs[8]{};
    NmRenderPassAttachmentDesc sepStencilDesc{};
    BOOL hasSepStencil = NO;
    uint32_t resolveCount = 0u;
    uint32_t colorCount = 0u;
    uint32_t rtW = 0u, rtH = 0u;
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
        if (rtW == 0u) {
            rtW = attW;
            rtH = attH;
        }
        const uint32_t descRtW = static_cast<uint32_t>(desc.renderTargetWidth);
        const uint32_t descRtH = static_cast<uint32_t>(desc.renderTargetHeight);
        const uint32_t effRtW  = (descRtW > 0u) ? descRtW : rtW;
        const uint32_t effRtH  = (descRtH > 0u) ? descRtH : rtH;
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
        dst.load_action  = (ca.loadAction == MTLLoadActionClear) ? NM_LOAD_ACTION_CLEAR :
                           (ca.loadAction == MTLLoadActionLoad)  ? NM_LOAD_ACTION_LOAD :
                                                                   NM_LOAD_ACTION_DONT_CARE;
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
            dst.flags      |= NM_ATT_FLAG_HAS_RESOLVE_TARGET;
            dst.store_action = (ca.storeAction == MTLStoreActionStoreAndMultisampleResolve && !tMemless)
                                   ? NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE
                                   : NM_STORE_ACTION_MULTISAMPLE_RESOLVE;
            [rt a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
            recordRotatedStore(rt);
            [_cmdBuf retainResourceIfNeeded:rt];
        } else {
            dst.store_action = (ca.storeAction == MTLStoreActionDontCare) ? NM_STORE_ACTION_DONT_CARE :
                                                                            NM_STORE_ACTION_STORE;
        }
        dst.sample_count = tbk->_sampleCount ? static_cast<uint32_t>(tbk->_sampleCount) : sampleCount;
        if (tMemless) {
            dst.flags |= NM_ATT_FLAG_MEMORYLESS;
            if (dst.load_action == NM_LOAD_ACTION_LOAD) dst.load_action = NM_LOAD_ACTION_DONT_CARE;
            if (!hasResTex) dst.store_action = NM_STORE_ACTION_DONT_CARE;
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
            const uint32_t dsid = dbk->_iosurface ? IOSurfaceGetID(dbk->_iosurface) : 0u;
            objc_setAssociatedObject(self, &sA830DbgDsSidKey, @(dsid), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        const BOOL dMemless = (dbk->_bo.iova == 0ULL);
        const NSUInteger lvl = desc.depthAttachment.level;
        const NSUInteger slc = desc.depthAttachment.slice;
        const uint32_t attW = (dt->_width >> lvl) ? static_cast<uint32_t>(dt->_width >> lvl) : 1u;
        const uint32_t attH = (dt->_height >> lvl) ? static_cast<uint32_t>(dt->_height >> lvl) : 1u;
        if (rtW == 0u) {
            rtW = attW;
            rtH = attH;
        }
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
        rp.depth_stencil.layout       = (dbk->_layout.tile_mode == A830_TILE_6_3) ? NM_LAYOUT_TILED_6_3 : NM_LAYOUT_LINEAR;
        rp.depth_stencil.load_action  = (desc.depthAttachment.loadAction == MTLLoadActionClear) ? NM_LOAD_ACTION_CLEAR :
                                        (desc.depthAttachment.loadAction == MTLLoadActionLoad)  ? NM_LOAD_ACTION_LOAD :
                                                                                                  NM_LOAD_ACTION_DONT_CARE;
        rp.depth_stencil.store_action = (desc.depthAttachment.storeAction == MTLStoreActionDontCare) ? NM_STORE_ACTION_DONT_CARE :
                                                                                                       NM_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = dbk->_sampleCount ? static_cast<uint32_t>(dbk->_sampleCount) : sampleCount;
        if (dMemless) {
            rp.depth_stencil.flags |= NM_ATT_FLAG_MEMORYLESS;
            if (rp.depth_stencil.load_action == NM_LOAD_ACTION_LOAD) rp.depth_stencil.load_action = NM_LOAD_ACTION_DONT_CARE;
            rp.depth_stencil.store_action = NM_STORE_ACTION_DONT_CARE;
        }
        if (desc.stencilAttachment && desc.stencilAttachment.texture) {
            A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(desc.stencilAttachment.texture);
            A830TextureBacking *sbk = st->_backing;
            const BOOL sMemless = (sbk->_bo.iova == 0ULL);
            const NSUInteger slvl = desc.stencilAttachment.level;
            const NSUInteger sslc = desc.stencilAttachment.slice;
            uint32_t sLoad = (desc.stencilAttachment.loadAction == MTLLoadActionClear) ? NM_LOAD_ACTION_CLEAR :
                             (desc.stencilAttachment.loadAction == MTLLoadActionLoad)  ? NM_LOAD_ACTION_LOAD :
                                                                                         NM_LOAD_ACTION_DONT_CARE;
            if (sMemless && sLoad == NM_LOAD_ACTION_LOAD) sLoad = NM_LOAD_ACTION_DONT_CARE;
            const uint32_t sStore = (desc.stencilAttachment.storeAction == MTLStoreActionDontCare || sMemless)
                                        ? NM_STORE_ACTION_DONT_CARE : NM_STORE_ACTION_STORE;
            rp.depth_stencil.flags |= NM_ATT_FLAG_HAS_STENCIL_ACTIONS |
                                      NM_ATT_FLAG_HAS_SEPARATE_STENCIL |
                                      ((sLoad & NM_ATT_FLAG_STENCIL_LOAD_MASK) << NM_ATT_FLAG_STENCIL_LOAD_SHIFT) |
                                      ((sStore & NM_ATT_FLAG_STENCIL_STORE_MASK) << NM_ATT_FLAG_STENCIL_STORE_SHIFT);
            rp.stencil_clear_value = desc.stencilAttachment.clearStencil & 0xFFu;

            const uint32_t stW = (st->_width >> slvl) ? static_cast<uint32_t>(st->_width >> slvl) : 1u;
            const uint32_t stH = (st->_height >> slvl) ? static_cast<uint32_t>(st->_height >> slvl) : 1u;
            sepStencilDesc = NmRenderPassAttachmentDesc{};
            sepStencilDesc.width        = stW;
            sepStencilDesc.height       = stH;
            sepStencilDesc.pixel_format = NM_FMT_STENCIL8;
            sepStencilDesc.layout       = (sbk->_layout.tile_mode == A830_TILE_6_3) ? NM_LAYOUT_TILED_6_3 : NM_LAYOUT_LINEAR;
            sepStencilDesc.load_action  = sLoad;
            sepStencilDesc.store_action = sStore;
            sepStencilDesc.sample_count = sbk->_sampleCount ? static_cast<uint32_t>(sbk->_sampleCount) : sampleCount;
            if (sMemless) {
                sepStencilDesc.flags |= NM_ATT_FLAG_MEMORYLESS;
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
            rp.depth_stencil.load_action == NM_LOAD_ACTION_CLEAR) {
            rp.depth_stencil.flags |= NM_ATT_FLAG_HAS_LRZ;
            rp.depth_stencil.clear_value[2] = static_cast<uint32_t>(dbk->_lrzBo.iova & 0xFFFFFFFFULL);
            rp.depth_stencil.clear_value[3] = static_cast<uint32_t>(dbk->_lrzBo.iova >> 32);
        }
        [_cmdBuf retainResourceIfNeeded:dt];
    } else if (desc.stencilAttachment && desc.stencilAttachment.texture) {
        A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(desc.stencilAttachment.texture);
        A830TextureBacking *sbk = st->_backing;
        if (__builtin_expect(gA830TraceFilter.active, 0)) {
            const uint32_t ssid = sbk->_iosurface ? IOSurfaceGetID(sbk->_iosurface) : 0u;
            objc_setAssociatedObject(self, &sA830DbgDsSidKey, @(ssid), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        const BOOL sMemless = (sbk->_bo.iova == 0ULL);
        const NSUInteger lvl = desc.stencilAttachment.level;
        const NSUInteger slc = desc.stencilAttachment.slice;
        const uint32_t attW = (st->_width >> lvl) ? static_cast<uint32_t>(st->_width >> lvl) : 1u;
        const uint32_t attH = (st->_height >> lvl) ? static_cast<uint32_t>(st->_height >> lvl) : 1u;
        if (rtW == 0u) {
            rtW = attW;
            rtH = attH;
        }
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
        rp.depth_stencil.pixel_format = NM_FMT_STENCIL8;
        rp.depth_stencil.layout       = (sbk->_layout.tile_mode == A830_TILE_6_3) ? NM_LAYOUT_TILED_6_3 : NM_LAYOUT_LINEAR;
        rp.depth_stencil.load_action  = (desc.stencilAttachment.loadAction == MTLLoadActionClear) ? NM_LOAD_ACTION_CLEAR :
                                        (desc.stencilAttachment.loadAction == MTLLoadActionLoad)  ? NM_LOAD_ACTION_LOAD :
                                                                                                    NM_LOAD_ACTION_DONT_CARE;
        rp.depth_stencil.store_action = (desc.stencilAttachment.storeAction == MTLStoreActionDontCare) ? NM_STORE_ACTION_DONT_CARE :
                                                                                                         NM_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = sbk->_sampleCount ? static_cast<uint32_t>(sbk->_sampleCount) : sampleCount;
        if (sMemless) {
            rp.depth_stencil.flags |= NM_ATT_FLAG_MEMORYLESS;
            if (rp.depth_stencil.load_action == NM_LOAD_ACTION_LOAD) rp.depth_stencil.load_action = NM_LOAD_ACTION_DONT_CARE;
            rp.depth_stencil.store_action = NM_STORE_ACTION_DONT_CARE;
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
    const bool forceSysmem = (envMode == 1u);
    const bool forceGmem   = (envMode == 2u);
    rp.render_mode = (resolveCount > 0u || sampleCount > 1u) ? NM_RENDER_MODE_GMEM :
                     forceSysmem ? NM_RENDER_MODE_SYSMEM :
                     forceGmem   ? NM_RENDER_MODE_GMEM :
                     ((_rtWidth >= 64u && _rtHeight >= 64u) ? NM_RENDER_MODE_GMEM : NM_RENDER_MODE_SYSMEM);

    _rp = rp;
    _sepStencil = sepStencilDesc;
    _hasSepStencil = hasSepStencil;
    _hasRenderPass = (colorCount > 0u || rp.has_depth_stencil) ? YES : NO;

    _vpScissor = NmViewportScissorPayload{};
    _vpScissor.width          = static_cast<float>(_rtWidth);
    _vpScissor.height         = static_cast<float>(_rtHeight);
    _vpScissor.znear          = 0.0f;
    _vpScissor.zfar           = 1.0f;
    _vpScissor.scissor_w      = _rtWidth;
    _vpScissor.scissor_h      = _rtHeight;
    _vpScissor.viewport_count = 1u;
    _vpDirty = NO; // pm4-a830 initializes full-RT viewport/scissor on BEGIN_PASS; keeps GMEM IB2 active!

    if (_hasRenderPass) {
        std::memcpy(_rpResolveDescs, resolveDescs, sizeof(resolveDescs));
        _rpResolveCount = resolveCount;
        _beginPassCmdIdx = _cmdBuf->_batch.commandCount();
        _cmdBuf->_batch.beginRenderPass(_rp, resolveDescs, resolveCount, _hasSepStencil ? &_sepStencil : nullptr);
    }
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
    _vpScissor.origin_x = ox;
    _vpScissor.origin_y = oy;
    _vpScissor.width    = w;
    _vpScissor.height   = h;
    _vpScissor.znear    = zn;
    _vpScissor.zfar     = zf;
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
    _vpDirty = YES;
    _hasSubpassScissor = YES;
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (rects && count > 0) [self setScissorRect:rects[0]];
}

- (void)emitCullBiasClipState:(BOOL)applyBiasClip {
    _cmdBuf->_batch.setCullAndFrontFace(_cullMode, _frontCw ? true : false,
                               _depthBias, _depthSlopeScale, _depthBiasClamp,
                               _depthClamp ? true : false,
                               _vpXformDisable ? true : false,
                               applyBiasClip ? true : false);
}

- (void)setCullMode:(MTLCullMode)cullMode {
    if (_ended) return;
    const uint32_t m = (cullMode == MTLCullModeFront) ? NM_CULL_FRONT :
                       (cullMode == MTLCullModeBack)  ? NM_CULL_BACK : NM_CULL_NONE;
    if (m == _cullMode) return;
    _cullMode = m;
    [self emitCullBiasClipState:NO];
}

- (void)setFrontFacingWinding:(MTLWinding)winding {
    if (_ended) return;
    const BOOL cw = (winding == MTLWindingClockwise) ? YES : NO;
    if (cw == _frontCw) return;
    _frontCw = cw;
    [self emitCullBiasClipState:NO];
}

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp {
    if (_ended) return;
    if (depthBias == _depthBias && slopeScale == _depthSlopeScale && clamp == _depthBiasClamp) return;
    _depthBias = depthBias;
    _depthSlopeScale = slopeScale;
    _depthBiasClamp = clamp;
    [self emitCullBiasClipState:YES];
}

- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode {
    if (_ended) return;
    const BOOL clamp = (depthClipMode == MTLDepthClipModeClamp) ? YES : NO;
    if (clamp == _depthClamp) return;
    _depthClamp = clamp;
    [self emitCullBiasClipState:YES];
}

- (void)setDepthClipModeSPI:(NSUInteger)mode {
    [self setDepthClipMode:static_cast<MTLDepthClipMode>(mode)];
}

- (void)setViewportTransformEnabled:(BOOL)enabled {
    if (_ended) return;
    const BOOL dis = enabled ? NO : YES;
    if (dis == _vpXformDisable) return;
    _vpXformDisable = dis;
    [self emitCullBiasClipState:YES];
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
    if ((_rp.colors[colorAttachmentIndex].flags & NM_ATT_FLAG_MEMORYLESS) != 0u) return;
    _rp.colors[colorAttachmentIndex].store_action =
        (storeAction == MTLStoreActionDontCare) ? NM_STORE_ACTION_DONT_CARE : NM_STORE_ACTION_STORE;
}
- (void)setDepthStoreAction:(MTLStoreAction)storeAction {
    if (_ended || !_rp.has_depth_stencil) return;
    if ((_rp.depth_stencil.flags & NM_ATT_FLAG_MEMORYLESS) != 0u) return;
    _rp.depth_stencil.store_action =
        (storeAction == MTLStoreActionDontCare) ? NM_STORE_ACTION_DONT_CARE : NM_STORE_ACTION_STORE;
}
- (void)setStencilStoreAction:(MTLStoreAction)storeAction {
    if (_ended || !_rp.has_depth_stencil) return;
    if ((_rp.depth_stencil.flags & NM_ATT_FLAG_MEMORYLESS) != 0u) return;
    const uint32_t sStore = (storeAction == MTLStoreActionDontCare) ? NM_STORE_ACTION_DONT_CARE : NM_STORE_ACTION_STORE;
    _rp.depth_stencil.flags &= ~(NM_ATT_FLAG_STENCIL_STORE_MASK << NM_ATT_FLAG_STENCIL_STORE_SHIFT);
    _rp.depth_stencil.flags |= NM_ATT_FLAG_HAS_STENCIL_ACTIONS | (sStore << NM_ATT_FLAG_STENCIL_STORE_SHIFT);
    if (_hasSepStencil && (_sepStencil.flags & NM_ATT_FLAG_MEMORYLESS) == 0u) {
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
    if (after & MTLRenderStageVertex)   src |= NM_STAGE_VERTEX;
    if (after & MTLRenderStageFragment) src |= NM_STAGE_FRAGMENT;
    if (hints & 2u)                     src |= NM_STAGE_COLOR_OUTPUT | NM_STAGE_DEPTH_STENCIL;
    if (src == 0ULL)                    src = NM_STAGE_VERTEX | NM_STAGE_FRAGMENT | NM_STAGE_COLOR_OUTPUT;

    uint64_t dst = 0ULL;
    if (before & MTLRenderStageVertex)   dst |= NM_STAGE_VERTEX;
    if (before & MTLRenderStageFragment) dst |= NM_STAGE_FRAGMENT;
    if (hints & 2u)                      dst |= NM_STAGE_COLOR_OUTPUT | NM_STAGE_DEPTH_STENCIL;
    if (dst == 0ULL)                     dst = NM_STAGE_VERTEX | NM_STAGE_FRAGMENT;

    outSrc = src;
    outDst = dst;
    outHints = hints;
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    if (_ended) return;
    uint64_t src = 0ULL, dst = 0ULL;
    uint32_t hints = 0u;
    a830MapRenderBarrier(scope, after, before, src, dst, hints);
    _cmdBuf->_batch.barrierScoped(src, dst, hints);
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
    _cmdBuf->_batch.barrierScoped(src, dst, hints);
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
    NmDepthStencilPayload next = ds->_payload;
    next.stencil_ref = (_stencilRefFront & 0xFFu) | ((_stencilRefBack & 0xFFu) << 8u);
    if (_hasDsState && std::memcmp(&next, &_dsPayload, sizeof(next)) == 0) return;
    _dsPayload = next;
    _hasDsState = YES;
    _cmdBuf->_batch.setDepthStencilState(_dsPayload);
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
    if (_hasDsState) {
        _dsPayload.stencil_ref = _stencilRefFront | (_stencilRefBack << 8u);
        _cmdBuf->_batch.setDepthStencilState(_dsPayload);
    }
}

- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    if (_ended) return;
    if (_hasBlendColor && r == _blendR && g == _blendG && b == _blendB && a == _blendA) return;
    _blendR = r; _blendG = g; _blendB = b; _blendA = a;
    _hasBlendColor = YES;
    _cmdBuf->_batch.setBlendColor(r, g, b, a);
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
    if (!t || _prePassBarrierInserted || !_hasRenderPass) return;
    const uint64_t tva = [t a830ShaderReadIova];
    if (tva == 0ULL) return;
    for (uint32_t k = 0u; k < _ownRtCount; ++k) {
        if (_ownRtIovas[k] == tva) return; // Self-RT read uses fb-fetch path
    }
    if ([_cmdBuf isDirtyRtIova:tva]) {
        _cmdBuf->_batch.insertPrePassRbToTpl1Barrier(_beginPassCmdIdx, _cmdBuf->_dirtyRtHasDepth);
        _prePassBarrierInserted = YES;
        [_cmdBuf clearDirtyRts];
    }
}

// Close and re-open the current in-progress pass around an external compute IB (e.g. YUV conversion)
// so prior unflushed passes flush before the compute IB and this pass's later draws execute after it.
// Returns YES when Part-1 was closed & flushed and Part-2 must be re-opened AFTER the YUV compute IB.
- (BOOL)beginSplitPassForExternalComputeIb {
    if (!_hasRenderPass || _ended) return NO;
    // Never split a pass containing memoryless attachments (GMEM contents cannot survive cross-pass LOAD).
    for (uint32_t i = 0u; i < 8u; ++i) {
        if ((_rp.colors[i].flags & NM_ATT_FLAG_MEMORYLESS) != 0u) return NO;
    }
    if (_rp.has_depth_stencil && (_rp.depth_stencil.flags & NM_ATT_FLAG_MEMORYLESS) != 0u) return NO;
    if (_hasSepStencil && (_sepStencil.flags & NM_ATT_FLAG_MEMORYLESS) != 0u) return NO;

    // Close Part-1 temporarily forcing STORE on non-memoryless planes so sysmem backing is up to date.
    _savedSplitRp = _rp;
    _savedSplitSepStencil = _sepStencil;
    for (uint32_t i = 0; i < 8; ++i) {
        if (_rp.colors[i].pixel_format != NM_FMT_NONE &&
            _rp.colors[i].store_action == NM_STORE_ACTION_DONT_CARE) {
            _rp.colors[i].store_action = NM_STORE_ACTION_STORE;
        }
    }
    if (_rp.has_depth_stencil && _rp.depth_stencil.pixel_format != NM_FMT_NONE &&
        _rp.depth_stencil.store_action == NM_STORE_ACTION_DONT_CARE) {
        _rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
    }
    if (_hasSepStencil && _sepStencil.store_action == NM_STORE_ACTION_DONT_CARE) {
        _sepStencil.store_action = NM_STORE_ACTION_STORE;
    }
    _cmdBuf->_batch.updateRenderPassBegin(_rp);
    _cmdBuf->_batch.updateRenderPassSepStencil(_sepStencil);
    _cmdBuf->_batch.endRenderPass();
    if (![_cmdBuf flushPendingBatch]) {
        // Emission failed (records stay unflushed in _batch): restore pass records and re-open
        // so BEGIN_PASS/END_PASS pairing stays intact; fall back to non-split path.
        _rp = _savedSplitRp;
        _sepStencil = _savedSplitSepStencil;
        _cmdBuf->_batch.beginRenderPass(_rp, _rpResolveDescs, _rpResolveCount,
                                       _hasSepStencil ? &_sepStencil : nullptr);
        _beginPassCmdIdx = _cmdBuf->_batch.commandCount() - 1u;
        return NO;
    }
    _rp = _savedSplitRp;
    _sepStencil = _savedSplitSepStencil;
    return YES;
}

- (void)finishSplitPassForExternalComputeIb {
    // Re-open Part-2 as a LOAD continuation AFTER the YUV compute IB has been appended to _ibs.
    for (uint32_t i = 0; i < 8; ++i) {
        if (_rp.colors[i].pixel_format != NM_FMT_NONE) {
            _rp.colors[i].load_action = NM_LOAD_ACTION_LOAD;
        }
    }
    if (_rp.has_depth_stencil && _rp.depth_stencil.pixel_format != NM_FMT_NONE) {
        _rp.depth_stencil.load_action = NM_LOAD_ACTION_LOAD;
        _rp.depth_stencil.flags &= ~static_cast<uint32_t>(NM_ATT_FLAG_STENCIL_LOAD_MASK << NM_ATT_FLAG_STENCIL_LOAD_SHIFT);
        _rp.depth_stencil.flags |= ((NM_LOAD_ACTION_LOAD & NM_ATT_FLAG_STENCIL_LOAD_MASK) << NM_ATT_FLAG_STENCIL_LOAD_SHIFT);
    }
    if (_hasSepStencil) {
        _sepStencil.load_action = NM_LOAD_ACTION_LOAD;
    }
    _cmdBuf->_batch.beginRenderPass(_rp, _rpResolveDescs, _rpResolveCount,
                                   _hasSepStencil ? &_sepStencil : nullptr);
    _beginPassCmdIdx = _cmdBuf->_batch.commandCount() - 1u;
    _prePassBarrierInserted = NO;

    // Force draw state to re-emit PSO / viewport / bindless / VFD into the continuation pass.
    _pipeBound = NO;
    _vpDirty = YES;
    _vsBindlessDirty = YES;
    _fsBindlessDirty = YES;
    _vfdDirty = (_pipeline != nil) && !_pipeline->_vfdAttrs.empty();
    if (_hasDsState) _cmdBuf->_batch.setDepthStencilState(_dsPayload);
    if (_hasBlendColor) _cmdBuf->_batch.setBlendColor(_blendR, _blendG, _blendB, _blendA);
    [self emitCullBiasClipState:NO];
}

- (void)prepareTextureForShaderRead:(A830DirectMetalTexture *)t isVertexStage:(BOOL)isVs {
    A830TextureBacking *bk = t->_backing;
    if (bk->_adapterKind == A830TextureAdapterGpuYuvToRgb) {
        // isGpuYuvToRgb guarantees bk->_iosurface is non-null. Check seed in O(1) so unchanged YUV never locks.
        if (IOSurfaceGetSeed(bk->_iosurface) != bk->_lastSeed) {
            if (!_hasRenderPass || _ended) {
                [bk emitGpuYuvToRgbOnCommandBuffer:_cmdBuf flushBatch:YES];
            } else if ([self beginSplitPassForExternalComputeIb]) {
                [bk emitGpuYuvToRgbOnCommandBuffer:_cmdBuf flushBatch:YES];
                [self finishSplitPassForExternalComputeIb];
            } else {
                // Current pass has memoryless attachments: flush ONLY complete passes preceding this pass
                // ([flushed, _beginPassCmdIdx)), leaving the open memoryless pass [_beginPassCmdIdx, n) intact
                // in _batch so its final commit lands AFTER this YUV compute IB in _ibs.
                const NSUInteger flushedBefore = [_cmdBuf batchFlushedCmdCount];
                if (_beginPassCmdIdx > flushedBefore) {
                    [_cmdBuf flushBatchRange:NSMakeRange(flushedBefore, _beginPassCmdIdx - flushedBefore)];
                }
                [bk emitGpuYuvToRgbOnCommandBuffer:_cmdBuf flushBatch:NO];
            }
        }
        [_cmdBuf noteReadIOSurface:bk->_iosurface];
    } else if (bk->_iosurface != nullptr) {
        const A830StatPage *st = _cmdBuf->_queue->_stat;
        [bk syncIOSurfaceLayoutFromKernel:st];
        if ([bk needsCpuSync]) [bk syncFromIOSurface];
        [_cmdBuf noteReadIOSurface:bk->_iosurface];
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
        if (_cmdBuf->_dirtyRtCount != 0u || _cmdBuf->_dirtyRtOverflow) [self checkDirtyRtTextureRead:t];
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
        if (_cmdBuf->_dirtyRtCount != 0u || _cmdBuf->_dirtyRtOverflow) [self checkDirtyRtTextureRead:t];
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
    if (!_ended) _cmdBuf->_batch.barrier(0xFu);
}

- (BOOL)prepareDrawState {
    if (!_pipeline || !_pipeline->_hasRealShaders) return NO;
    const uint64_t dp0 = a830ProfEnabled() ? nowNs() : 0ULL;
    if (!_pipeBound) {
        _cmdBuf->_batch.bindRenderPipeline(_pipeline->_pipeBundle,
                                           _pipeline->_sdsIova,
                                           _pipeline->_sdsDwords);
        if (_pipeline->_vsConstsUboIdx >= 0 && _pipeline->_vsConstDataSize > 0u) {
            _cmdBuf->_batch.setShaderUbo(0u /* VS */, static_cast<uint32_t>(_pipeline->_vsConstsUboIdx),
                                _pipeline->_vsBo.iova + _pipeline->_vsConstDataOffset,
                                _pipeline->_vsConstDataSize);
        }
        if (!_pipeline->_vsImmWords.empty()) {
            _cmdBuf->_batch.setGraphicsConstants(0u /* VS */, _pipeline->_vsImmOffsetVec4,
                                        _pipeline->_vsImmWords.data(),
                                        static_cast<uint32_t>(_pipeline->_vsImmWords.size()));
        }
        if (_pipeline->_fsConstsUboIdx >= 0 && _pipeline->_fsConstDataSize > 0u) {
            _cmdBuf->_batch.setShaderUbo(4u /* FS */, static_cast<uint32_t>(_pipeline->_fsConstsUboIdx),
                                _pipeline->_fsBo.iova + _pipeline->_fsConstDataOffset,
                                _pipeline->_fsConstDataSize);
        }
        if (!_pipeline->_fsImmWords.empty()) {
            _cmdBuf->_batch.setGraphicsConstants(4u /* FS */, _pipeline->_fsImmOffsetVec4,
                                        _pipeline->_fsImmWords.data(),
                                        static_cast<uint32_t>(_pipeline->_fsImmWords.size()));
        }
        _pipeBound = YES;
    }
    if (_vpDirty) {
        _cmdBuf->_batch.setViewportScissor(_vpScissor);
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
                                 const std::vector<NmAirBinding> &bindings,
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
            if (b.kind == NM_AIR_BIND_FRAMEBUFFER_FETCH || b.desc_set != descSet || b.desc_slot >= numSlots) continue;
            uint32_t *dstDw = slots + b.desc_slot * 16u;
            if (b.kind == NM_AIR_BIND_BUFFER_CONSTANT && b.metal_index < 32u) {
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
                    const NmEmitStatus pst = nm_a830_pack_ubo_descriptor(va, sz, dstDw);
                    if (pst != NM_EMIT_OK) {
                        a830LogDiagOnce("[A830DirectMetal] GFX FAIL-FAST: UBO pack failed set=%u slot=%u va=0x%llx sz=%llu st=%d",
                                    descSet, b.metal_index, (unsigned long long)va, (unsigned long long)sz, (int)pst);
                        packOk = NO;
                        return;
                    }
                } else {
                    std::memset(dstDw, 0, sizeof(uint32_t) * 16u);
                }
            } else if (b.kind == NM_AIR_BIND_BUFFER_DEVICE && b.metal_index < 32u) {
                const uint64_t va = bufIovas[b.metal_index];
                uint64_t sz = bufSizes[b.metal_index];
                if (va) {
                    if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                    const NmEmitStatus pst = nm_a830_pack_buffer_descriptor(va, sz, dstDw);
                    if (pst != NM_EMIT_OK) {
                        a830LogDiagOnce("[A830DirectMetal] GFX FAIL-FAST: SSBO pack failed set=%u slot=%u va=0x%llx sz=%llu st=%d",
                                    descSet, b.metal_index, (unsigned long long)va, (unsigned long long)sz, (int)pst);
                        packOk = NO;
                        return;
                    }
                } else {
                    std::memset(dstDw, 0, sizeof(uint32_t) * 16u);
                }
            } else if (b.kind == NM_AIR_BIND_TEXTURE && b.metal_index < 32u) {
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
            } else if (b.kind == NM_AIR_BIND_SAMPLER && b.metal_index < 16u) {
                A830DirectMetalSampler *s = samplers[b.metal_index];
                std::memcpy(dstDw, s ? s->_hwDesc : defSmpDw, sizeof(uint32_t) * 16u);
            } else if (b.kind == NM_AIR_BIND_TEX_MIP_TABLE && b.metal_index < 32u) {
                if (b.buffer_size > numSlots - b.desc_slot) {
                    a830LogDiagOnce("[A830DirectMetal] GFX FAIL-FAST: mip-table out of range set=%u slot=%u cnt=%u numSlots=%u",
                                    descSet, b.desc_slot, b.buffer_size, numSlots);
                    [_cmdBuf markEncodingError:MTLCommandBufferErrorInvalidResource
                                         detail:@"A830DirectMetal graphics mip-table out of range"];
                    packOk = NO;
                    return;
                }
                A830DirectMetalTexture *t = textures[b.metal_index];
                if (t) {
                    [t a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
                    const uint64_t writeIova = t->_backing->_bo.iova;
                    if (writeIova != 0ULL) {
                        bool seen = false;
                        for (uint32_t k = 0u; k < _stibWriteCount; ++k) {
                            if (_stibWriteIovas[k] == writeIova) { seen = true; break; }
                        }
                        if (!seen) {
                            if (_stibWriteCount < 4u) {
                                _stibWriteIovas[_stibWriteCount++] = writeIova;
                            } else {
                                _cmdBuf->_dirtyRtOverflow = true;
                            }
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
        _cmdBuf->_batch.setGraphicsBindless(descSet, slabIova, hasUcheWrite);
    };

    static const bool sDbgQc = (std::getenv("A830_DEBUG_QC") != nullptr);
    static std::atomic<uint32_t> sDbgDrawCount{0u};
    if (sDbgQc) {
        const uint32_t dn = sDbgDrawCount.fetch_add(1u, std::memory_order_relaxed);
        const char *fsN = _pipeline->_fsName ? [_pipeline->_fsName UTF8String] : "?";
        if (dn < 16u || std::strstr(fsN, "Timg") != nullptr || std::strstr(fsN, "Tbds") != nullptr) {
            A830DirectMetalTexture *ft3 = _fsTextures[3];
            A830DirectMetalTexture *ft0 = _fsTextures[0];
            fprintf(stderr, "[A830Dbg] draw#%u vs=%s fs=%s sc=(%u,%u %ux%u) vsB1=0x%llx vsB2=0x%llx(%llu) vsB3=0x%llx(%llu) fsB2=0x%llx(%llu) ft0=%p ft3=%p(%lux%lu fmt=%lu bpr=%lu iova=0x%llx) vsDirty=%d fsDirty=%d\n",
                    dn,
                    _pipeline->_vsName ? [_pipeline->_vsName UTF8String] : "?",
                    fsN,
                    _vpScissor.scissor_x, _vpScissor.scissor_y, _vpScissor.scissor_w, _vpScissor.scissor_h,
                    (unsigned long long)_vsBufIovas[1],
                    (unsigned long long)_vsBufIovas[2], (unsigned long long)_vsBufSizes[2],
                    (unsigned long long)_vsBufIovas[3], (unsigned long long)_vsBufSizes[3],
                    (unsigned long long)_fsBufIovas[2], (unsigned long long)_fsBufSizes[2],
                    (__bridge void *)ft0, (__bridge void *)ft3,
                    ft3 ? (unsigned long)ft3->_width : 0UL, ft3 ? (unsigned long)ft3->_height : 0UL,
                    ft3 ? (unsigned long)ft3->_pixelFormat : 0UL, ft3 ? (unsigned long)[ft3 a830BasePitch] : 0UL,
                    ft3 ? (unsigned long long)[ft3 a830BaseIova] : 0ULL,
                    _vsBindlessDirty ? 1 : 0, _fsBindlessDirty ? 1 : 0);
        }
    }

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

    // Emit VFD vertex buffers + attribute fetch descriptors only when PSO or VS buffers changed.
    if (_vfdDirty && !_pipeline->_vfdAttrs.empty() && !_pipeline->_vfdBindings.empty()) {
        NmVertexInputPayload vi{};
        const uint32_t bc = static_cast<uint32_t>(std::min<size_t>(_pipeline->_vfdBindings.size(), 16u));
        const uint32_t ac = static_cast<uint32_t>(std::min<size_t>(_pipeline->_vfdAttrs.size(), 16u));
        bool allBound = true;
        for (uint32_t i = 0u; i < bc; ++i) {
            const auto &bs = _pipeline->_vfdBindings[i];
            const uint64_t va = (bs.metalBufferIndex < 32u) ? _vsBufIovas[bs.metalBufferIndex] : 0ULL;
            const uint64_t sz = (bs.metalBufferIndex < 32u) ? _vsBufSizes[bs.metalBufferIndex] : 0ULL;
            if (va == 0ULL) { allBound = false; break; }
            vi.bindings[i].va            = va;
            vi.bindings[i].size_bytes    = sz ? sz : 4096ULL;
            vi.bindings[i].stride        = bs.stride;
            vi.bindings[i].step_function = bs.stepFunction;
        }
        if (allBound) {
            vi.binding_count = bc;
            vi.attr_count    = ac;
            for (uint32_t i = 0u; i < ac; ++i) {
                const auto &as = _pipeline->_vfdAttrs[i];
                vi.attrs[i].buffer_index  = as.bindingSlot;
                vi.attrs[i].offset        = as.offset;
                vi.attrs[i].vertex_format = as.nmFormat;
                vi.attrs[i].dst_regid     = as.dstRegid;
            }
            _cmdBuf->_batch.setVertexBuffers(vi);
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

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:1 baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instCount baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount baseInstance:(NSUInteger)baseInst {
    if (_ended || !_pipeline || !_pipeline->_hasRealShaders || count == 0 || instCount == 0) return;
    if (![self prepareDrawState]) return;
    _cmdBuf->_batch.drawPrimitives(a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)),
                          static_cast<uint32_t>(start),
                          static_cast<uint32_t>(count),
                          static_cast<uint32_t>(instCount),
                          static_cast<uint32_t>(baseInst));
    _hasDraws = YES;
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
    _cmdBuf->_batch.drawPrimitivesIndirect(indVa,
                                           a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)),
                                           1u, 16u);
    _hasDraws = YES;
}

- (void)a830ResolvePrimRestartForIndexType:(uint32_t)nmIdxType
                                  outFlags:(uint32_t *)outFlags
                                  outIndex:(uint32_t *)outIdx {
    uint32_t prFlags = 0u, prIdx = 0u;
    if (_primitiveRestartMode == 1u) {
        prFlags = NM_PRIM_RESTART_FLAG_DISABLE;
    } else if (_primitiveRestartMode == 2u) {
        prFlags = NM_PRIM_RESTART_FLAG_CUSTOM_INDEX;
        prIdx = _primitiveRestartHasCustomIndex
            ? _primitiveRestartCustomIndex
            : ((nmIdxType == NM_INDEX_TYPE_UINT32) ? 0xFFFFFFFFu : 0xFFFFu);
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
    const uint32_t nmIdxType = (indexType == MTLIndexTypeUInt32) ? NM_INDEX_TYPE_UINT32 : NM_INDEX_TYPE_UINT16;
    const uint64_t elemBytes = (nmIdxType == NM_INDEX_TYPE_UINT32) ? 4ULL : 2ULL;
    if (idxVa == 0ULL || indVa == 0ULL || (indVa & 3ULL) != 0ULL || idxSz < elemBytes) return;
    [_cmdBuf retainResourceIfNeeded:ib];
    [_cmdBuf retainResourceIfNeeded:indb];
    if (![self prepareDrawState]) return;
    uint32_t prFlags = 0u, prIdx = 0u;
    [self a830ResolvePrimRestartForIndexType:nmIdxType outFlags:&prFlags outIndex:&prIdx];
    _cmdBuf->_batch.drawIndexedPrimitivesIndirect(idxVa, idxSz, indVa,
                                                  a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)),
                                                  nmIdxType, 1u, 20u, prFlags, prIdx);
    _hasDraws = YES;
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
    const uint32_t nmIdxType = (indexType == MTLIndexTypeUInt32) ? NM_INDEX_TYPE_UINT32 : NM_INDEX_TYPE_UINT16;
    uint32_t prFlags = 0u, prIdx = 0u;
    [self a830ResolvePrimRestartForIndexType:nmIdxType outFlags:&prFlags outIndex:&prIdx];
    _cmdBuf->_batch.drawIndexedPrimitives(va, sz,
                                 a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)),
                                 nmIdxType,
                                 static_cast<uint32_t>(indexCount),
                                 static_cast<uint32_t>(instCount),
                                 static_cast<int32_t>(baseVertex),
                                 static_cast<uint32_t>(baseInstance),
                                 prFlags, prIdx);
    _hasDraws = YES;
}

- (void)endEncoding {
    if (_ended) return;
    const uint64_t rpe0 = a830ProfEnabled() ? nowNs() : 0ULL;
    _ended = YES;
    if (_hasRenderPass) {
        // Adreno 830 12 MiB GMEM uses 2-tile (1344x1312) + single-record IB2 natively,
        // even with subpass scissors (GRAS_SC_WINDOW_SCISSOR vs GRAS_SC_SCREEN_SCISSOR).
        _cmdBuf->_batch.updateRenderPassBegin(_rp);
        if (_hasSepStencil) _cmdBuf->_batch.updateRenderPassSepStencil(_sepStencil);
        if (__builtin_expect(gA830TraceFilter.active || (gA830DbgMask & A830_DBG_PASS) != 0u, 0)) {
            NSNumber *dsSidObj = objc_getAssociatedObject(self, &sA830DbgDsSidKey);
            const uint32_t dsSid = dsSidObj ? dsSidObj.unsignedIntValue : 0u;
            const BOOL hasColor0 = (_rp.color_count > 0u && _rp.colors[0].pixel_format != NM_FMT_NONE);
            const NmRenderPassAttachmentDesc &att = hasColor0 ? _rp.colors[0] : _rp.depth_stencil;
            const uint32_t attSid = hasColor0 ? _dbgRt0Sid : dsSid;
            if (a830DbgMatchFilter(att.width, att.height, attSid) || a830DbgMatchFilter(_rp.depth_stencil.width, _rp.depth_stencil.height, dsSid)) {
                uint32_t draws = 0u;
                const NmCommandRecord *cs = _cmdBuf->_batch.commandsData();
                for (size_t ci = _beginPassCmdIdx + 1u; ci < _cmdBuf->_batch.commandCount(); ++ci) {
                    const uint32_t op = cs[ci].opcode;
                    if (op == NM_CMD_DRAW_PRIMITIVES || op == NM_CMD_DRAW_INDEXED_PRIMITIVES ||
                        op == NM_CMD_DRAW_PRIMITIVES_INDIRECT || op == NM_CMD_DRAW_INDEXED_PRIMITIVES_INDIRECT) ++draws;
                }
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
                            static_cast<unsigned>(tx->_width), static_cast<unsigned>(tx->_height),
                            static_cast<unsigned>(tx->_nmPixelFormat),
                            static_cast<unsigned>([tx a830EffectiveLayout]),
                            static_cast<unsigned>(tx->_mipmapLevelCount),
                            static_cast<unsigned>([tx a830BasePitch]),
                            static_cast<unsigned>(tx->_textureType));
                        if (n > 0) texOff += (static_cast<size_t>(n) < rem) ? static_cast<size_t>(n) : (rem - 1u);
                    }
                }
                auto loadCh = [](uint32_t a) -> char {
                    return (a == NM_LOAD_ACTION_LOAD) ? 'L' : (a == NM_LOAD_ACTION_CLEAR) ? 'C' : 'D';
                };
                auto storeCh = [](uint32_t a) -> char {
                    return (a == NM_STORE_ACTION_STORE) ? 'S' :
                           (a == NM_STORE_ACTION_MULTISAMPLE_RESOLVE) ? 'R' :
                           (a == NM_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE) ? 'B' : 'D';
                };
                const char c0l = hasColor0 ? loadCh(_rp.colors[0].load_action) : '-';
                const char c0s = hasColor0 ? storeCh(_rp.colors[0].store_action) : '-';
                const char dsl = _rp.has_depth_stencil ? loadCh(_rp.depth_stencil.load_action) : '-';
                const char dss = _rp.has_depth_stencil ? storeCh(_rp.depth_stencil.store_action) : '-';
                const uint16_t lay = att.layout;
                a830LogDiag("[A830-RP] pid=%d rt=%ux%u fmt=%u tile=%u ubwc=%u pitch=%u sid=%u plannedMode=%u c0ls=%c/%c dsls=%c/%c vp=(%.0f,%.0f,%.0f,%.0f) sc=(%u,%u,%u,%u) vs=%s fs=%s draws=%u%s prog=%s",
                    static_cast<int>(getpid()), att.width, att.height, att.pixel_format,
                    lay == NM_LAYOUT_TILED_6_3 ? 1u : 0u, lay == NM_LAYOUT_UBWC_4 ? 1u : 0u, att.stride_bytes,
                    attSid, static_cast<unsigned>(_rp.render_mode), c0l, c0s, dsl, dss,
                    _vpScissor.origin_x, _vpScissor.origin_y, _vpScissor.width, _vpScissor.height,
                    static_cast<unsigned>(_vpScissor.scissor_x), static_cast<unsigned>(_vpScissor.scissor_y),
                    static_cast<unsigned>(_vpScissor.scissor_w), static_cast<unsigned>(_vpScissor.scissor_h),
                    (_pipeline && _pipeline->_vsName) ? [_pipeline->_vsName UTF8String] : "?",
                    (_pipeline && _pipeline->_fsName) ? [_pipeline->_fsName UTF8String] : "?", draws,
                    texBuf, getprogname());
            }
        }
        _cmdBuf->_batch.endRenderPass();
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
            _rp.depth_stencil.store_action != NM_STORE_ACTION_DONT_CARE) {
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
    if (a830DebugQcEnabled()) {
        static std::atomic<uint32_t> sPassCnt{0u};
        const uint32_t pn = sPassCnt.fetch_add(1u, std::memory_order_relaxed);
        if (pn < 4u) {
            fprintf(stderr, "[A830Dbg] endEncoding pass#%u rt=%ux%u mode=%u subSc=%d hasDraws=%d\n",
                    pn, _rtWidth, _rtHeight, _rp.render_mode, _hasSubpassScissor ? 1 : 0,
                    _hasDraws ? 1 : 0);
        }
    }
    // Coalesce all render/blit passes in this command buffer into one IB1 at -commit.
    [super endEncoding];
}

@end
