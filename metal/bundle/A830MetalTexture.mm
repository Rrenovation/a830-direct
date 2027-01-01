// SPDX-License-Identifier: MIT
// A830DirectMetalTexture views, TPL1 descriptors and MTLTextureLayout helpers.
#include "A830MetalDeviceClass.h"

static inline bool a830DisableLrz() {
    static const bool sDis = []() {
        const char *e = std::getenv("A830_DISABLE_LRZ");
        return e && e[0] == '1';
    }();
    return sDis;
}

static inline uint32_t a830ComputeLrzBytes(uint32_t width, uint32_t height, uint32_t sampleCount) {
    if (width < 32u || height < 32u || sampleCount > 1u) return 0u;
    const uint32_t blocksX = (width + 191u) / 192u;
    const uint32_t blocksY = (height + 127u) / 128u;
    const uint32_t pitch = ((blocksX * 8u) + 63u) & ~63u;
    const uint32_t slicePitch = blocksY * 16u * pitch * 2u;
    const uint32_t layerSize = slicePitch * 3u;
    const uint32_t heightTiles = 3u * blocksY * 16u;
    const uint32_t fcFull = (((layerSize >> 7) + 511u) & ~511u) / 8u;
    if (pitch == 0u || ((pitch * 2u) >> 6) > 0xFFu || fcFull == 0u || fcFull > 2048u || heightTiles >= 16384u) {
        return 0u;
    }
    const uint32_t fcOffset = (2u * layerSize + 511u) & ~511u;
    return (fcOffset + 36864u + 4095u) & ~4095u;
}

static inline uint8_t mtlSwizzleToNm(MTLTextureSwizzle s) {
    return (static_cast<uint8_t>(s) <= 5u) ? static_cast<uint8_t>(static_cast<uint8_t>(s) + 1u)
                                           : static_cast<uint8_t>(NM_A740_SWIZ_DEFAULT);
}

@implementation A830DirectMetalTexture

+ (void)initialize {
    if (self == [A830DirectMetalTexture class]) {
        attachProtocolIfPresent(self, "MTLTexture");
        attachProtocolIfPresent(self, "MTLTextureImplementation");
        attachProtocolIfPresent(self, "MTLTextureSPI");
        attachProtocolIfPresent(self, "MTLResource");
        attachProtocolIfPresent(self, "MTLResourceSPI");
    }
}

- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                    descriptor:(MTLTextureDescriptor *)desc
                     iosurface:(IOSurfaceRef)surface
                         plane:(NSUInteger)plane {
    self = [super init];
    if (!self || !desc) return nil;
    _textureType      = desc.textureType;
    _pixelFormat      = desc.pixelFormat;
    _width            = desc.width ? desc.width : 1;
    _height           = desc.height ? desc.height : 1;
    _depth            = desc.depth ? desc.depth : 1;
    _mipmapLevelCount = desc.mipmapLevelCount ? desc.mipmapLevelCount : 1;
    _arrayLength      = desc.arrayLength ? desc.arrayLength : 1;
    _usage            = desc.usage;
    _options          = desc.resourceOptions;
    _swizzle          = desc.swizzle;
    _hasSwizzle       = (_swizzle.red != MTLTextureSwizzleRed ||
                         _swizzle.green != MTLTextureSwizzleGreen ||
                         _swizzle.blue != MTLTextureSwizzleBlue ||
                         _swizzle.alpha != MTLTextureSwizzleAlpha) ? YES : NO;
    const NSUInteger sampleCount = desc.sampleCount ? desc.sampleCount : 1;
    const MTLStorageMode sm = static_cast<MTLStorageMode>((_options >> 4) & 0xF);
    const uint32_t layers = (_textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray)
                                ? static_cast<uint32_t>(_arrayLength * 6u)
                                : static_cast<uint32_t>((_textureType == MTLTextureType3D) ? _depth : _arrayLength);

    const SEL selRotation = sel_registerName("rotation");
    const NSUInteger descRotation = [desc respondsToSelector:selRotation]
        ? ((NSUInteger (*)(id, SEL))objc_msgSend)(desc, selRotation) : 0u;
    const SEL selFbOnly = sel_registerName("framebufferOnly");
    const BOOL descFramebufferOnly = [desc respondsToSelector:selFbOnly]
        ? ((BOOL (*)(id, SEL))objc_msgSend)(desc, selFbOnly) : NO;
    const SEL selIsDrawable = sel_registerName("isDrawable");
    const BOOL descIsDrawable = [desc respondsToSelector:selIsDrawable]
        ? ((BOOL (*)(id, SEL))objc_msgSend)(desc, selIsDrawable) : NO;
    _framebufferOnly = descFramebufferOnly;
    _isDrawable      = descIsDrawable;

    static const bool sDisableTiled63 = []() {
        const char *e = std::getenv("A830_DISABLE_TILED63");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    static const bool sDisableUbwc5 = []() {
        const char *e = std::getenv("A830_DISABLE_UBWC5");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    static const bool sDisableScanoutUbwc5 = []() {
        const char *e = std::getenv("A830_DISABLE_SCANOUT_UBWC5");
        return e && e[0] != '\0' && e[0] != '0';
    }();
    static const bool sForceScanoutUbwc5 = []() {
        const char *e = std::getenv("A830_FORCE_SCANOUT_UBWC5");
        return e && e[0] != '\0' && e[0] != '0';
    }();

    A830DirectMetalCommandQueue *pq = dev ? dev->_primaryQueue : nil;

    // Populate pure data-driven backing plan input (zero process-name special-casing!)
    a830::pm4::A830TexturePlanInput planIn{};
    planIn.mtlFormat                 = static_cast<uint32_t>(_pixelFormat);
    planIn.width                     = static_cast<uint32_t>(_width);
    planIn.height                    = static_cast<uint32_t>(_height);
    planIn.mipLevels                 = static_cast<uint32_t>(_mipmapLevelCount);
    planIn.sampleCount               = static_cast<uint32_t>(sampleCount);
    planIn.arrayLength               = static_cast<uint32_t>(_arrayLength);
    planIn.textureType               = static_cast<uint32_t>(_textureType);
    planIn.storageMode               = static_cast<uint32_t>(sm);
    planIn.usage                     = static_cast<uint32_t>(_usage);
    planIn.rotation                  = static_cast<uint32_t>(descRotation);
    planIn.allowGpuOptimizedContents = desc.allowGPUOptimizedContents ? true : false;
    planIn.framebufferOnly           = descFramebufferOnly ? true : false;
    planIn.hasIOSurface              = (surface != nullptr);
    planIn.deviceUbwc5Capable        = (dev && dev->_ubwc5Capable) ? true : false;
    planIn.kernelSurfaceUbwc5Capable = false;
    planIn.forceUbwc5Env             = sForceScanoutUbwc5;
    planIn.disableTiled63Env         = sDisableTiled63;
    planIn.disableUbwc5Env           = sDisableUbwc5;
    planIn.disableIOSurfaceUbwc5Env  = sDisableScanoutUbwc5;

    size_t planeCount = 0u;
    uint64_t planeOff = 0ULL;
    uint64_t plane1Offset = 0ULL;
    uint32_t plane1Bpr = 0u;
    NSUInteger surfaceBpr = 0u;
    NSUInteger physSurfW = 0u;
    NSUInteger physSurfH = 0u;
    if (surface) {
        planeCount = IOSurfaceGetPlaneCount(surface);
        physSurfW  = (planeCount > plane) ? IOSurfaceGetWidthOfPlane(surface, plane) : IOSurfaceGetWidth(surface);
        physSurfH  = (planeCount > plane) ? IOSurfaceGetHeightOfPlane(surface, plane) : IOSurfaceGetHeight(surface);
        planIn.physWidth  = static_cast<uint32_t>(physSurfW);
        planIn.physHeight = static_cast<uint32_t>(physSurfH);
        planIn.plane      = static_cast<uint32_t>(plane);
        planIn.planeCount = static_cast<uint32_t>(planeCount);
        planIn.fourcc     = IOSurfaceGetPixelFormat(surface);
        if (planeCount == 2u && plane == 0u &&
            a830::pm4::a830ResolveYuvFourccNmFormat(planIn.fourcc) != NM_FMT_NONE &&
            (((a830::pm4::lookupA830Format(planIn.mtlFormat).caps & a830::pm4::A830_FMT_CAP_YUV_BIPLANAR) != 0u) ||
             _pixelFormat == MTLPixelFormatBGRA8Unorm)) {
            surfaceBpr = IOSurfaceGetBytesPerRowOfPlane(surface, 0);
            plane1Bpr  = static_cast<uint32_t>(IOSurfaceGetBytesPerRowOfPlane(surface, 1));
            IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
            const auto base = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(surface));
            const auto p0   = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(surface, 0));
            const auto p1   = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(surface, 1));
            if (p0 > base) planeOff = static_cast<uint64_t>(p0 - base);
            if (p1 > p0)   plane1Offset = static_cast<uint64_t>(p1 - p0);
            IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
        } else {
            surfaceBpr = (planeCount > plane) ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface);
            if (surfaceBpr == 0u) surfaceBpr = IOSurfaceGetBytesPerRow(surface);
            if (planeCount > plane) {
                IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
                const auto base = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddress(surface));
                const auto pp   = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(surface, plane));
                if (pp > base) planeOff = static_cast<uint64_t>(pp - base);
                IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
            }
        }
        planIn.surfaceBytesPerRow = static_cast<uint32_t>(surfaceBpr);
        planIn.plane1BytesPerRow  = plane1Bpr;
        planIn.planeOffset        = planeOff;
        planIn.plane1Offset       = plane1Offset;
    }

    a830::pm4::A830TexturePlanResult plan = a830::pm4::a830PlanTextureBacking(planIn);
    _nmPixelFormat = plan.effectiveNmFormat;
    const uint32_t cpp = pixelFormatBytesPerPixel(_pixelFormat);

    auto makeDirectBacking = [&](NSUInteger bpr) -> A830TextureBacking * {
        A830TextureBacking *bk = [A830TextureBacking new];
        bk->_device            = dev;
        bk->_conn              = conn;
        bk->_ctxHandle         = ctxHandle;
        bk->_adapterKind       = A830TextureAdapterNone;
        bk->_width             = _width;
        bk->_height            = _height;
        bk->_depth             = _depth;
        bk->_mipmapLevelCount  = _mipmapLevelCount;
        bk->_sampleCount       = sampleCount;
        bk->_arrayLength       = _arrayLength;
        bk->_bytesPerRow       = bpr;
        bk->_linearPitch       = static_cast<uint32_t>(bpr);
        bk->_nmPixelFormat     = _nmPixelFormat;
        (void)a830_compute_linear_layout(static_cast<uint32_t>(_width),
                                         static_cast<uint32_t>(_height),
                                         cpp, static_cast<uint32_t>(bpr), &bk->_layout);
        return bk;
    };

    if (plan.memoryless) {
        _backing = makeDirectBacking(plan.plannedBpr);
    } else if (surface) {
        if (plan.adapter == a830::pm4::A830PlannedAdapter::GpuRotate) {
            const BOOL transposed = (descRotation == 1u || descRotation == 3u);
            const NSUInteger physW = transposed ? _height : _width;
            const NSUInteger physH = transposed ? _width : _height;
            const NSUInteger surfW = (planeCount > plane) ? IOSurfaceGetWidthOfPlane(surface, plane) : IOSurfaceGetWidth(surface);
            const NSUInteger surfH = (planeCount > plane) ? IOSurfaceGetHeightOfPlane(surface, plane) : IOSurfaceGetHeight(surface);
            if (surfW != physW || surfH != physH || (surfaceBpr & 63u) != 0u || (planeOff & 63ULL) != 0ULL) {
                fprintf(stderr, "[A830DirectMetal] unsupported rotated IOSurface sid=%u rot=%lu logical=%lux%lu surf=%lux%lu bpr=%lu off=%llu\n",
                        IOSurfaceGetID(surface), (unsigned long)descRotation,
                        (unsigned long)_width, (unsigned long)_height,
                        (unsigned long)surfW, (unsigned long)surfH,
                        (unsigned long)surfaceBpr, (unsigned long long)planeOff);
                return nil;
            }
            const uint64_t rkey = (1ULL << 60) |
                                  (static_cast<uint64_t>(IOSurfaceGetID(surface)) << 24) |
                                  (static_cast<uint64_t>(descRotation & 0xFu) << 20) |
                                  (static_cast<uint64_t>(plane & 0xFu) << 16) |
                                  static_cast<uint64_t>(_nmPixelFormat & 0xFFFFu);
            A830TextureBacking *bk = dev
                ? [dev a830AcquireRotatedBackingForKey:rkey iosurface:surface plane:plane
                                              rotation:descRotation nmPixelFormat:_nmPixelFormat
                                          logicalWidth:_width logicalHeight:_height logicalBpr:plan.plannedBpr
                                             physWidth:physW physHeight:physH physBpr:surfaceBpr
                                          physPlaneOff:planeOff conn:conn ctxHandle:ctxHandle]
                : nil;
            if (!bk) return nil;
            _backing = bk;
        } else if (plan.adapter == a830::pm4::A830PlannedAdapter::CpuRgb2p) {
            const NSUInteger pfRaw = static_cast<NSUInteger>(_pixelFormat);
            const uint64_t skey = (2ULL << 60) |
                                  (static_cast<uint64_t>(IOSurfaceGetID(surface)) << 24) |
                                  (static_cast<uint64_t>(pfRaw & 0xFFFFu));
            A830TextureBacking *bk = dev
                ? [dev a830AcquireCpuBackingForKey:skey adapterKind:A830TextureAdapterCpuRgb2p
                                         iosurface:surface plane:plane
                                             width:_width height:_height
                                       bytesPerRow:plan.plannedBpr rawBpr:0u rawPlaneOffset:0ULL
                                      plane1Offset:0ULL plane1Bpr:0u rawPlane1Bpr:0u plane1Height:0u
                                       rgb2pFormat:static_cast<uint32_t>(pfRaw)
                                              conn:conn ctxHandle:ctxHandle]
                : nil;
            if (!bk) return nil;
            _backing = bk;
            [bk syncFromIOSurface];
        } else if (plan.adapter == a830::pm4::A830PlannedAdapter::GpuYuvToRgb) {
            const auto yuvDesc = a830::pm4::a830LookupYuvFourcc(planIn.fourcc);
            const NSUInteger sw1 = IOSurfaceGetWidthOfPlane(surface, 1);
            const NSUInteger sh1 = IOSurfaceGetHeightOfPlane(surface, 1);
            const NSUInteger p1W = sw1 ? sw1 : ((_width + 1u) / 2u);
            const NSUInteger p1H = sh1 ? sh1 : ((_height + 1u) / 2u);
            uint32_t ituMatrix = 6u; // BT.601 default per Apple Metal contract
            using GetYCbCrMatrixFn = int (*)(IOSurfaceRef, unsigned *);
            static GetYCbCrMatrixFn sGetYCbCrMatrix =
                reinterpret_cast<GetYCbCrMatrixFn>(dlsym(RTLD_DEFAULT, "IOSurfaceGetYCbCrMatrix"));
            if (sGetYCbCrMatrix) {
                unsigned m = 0u;
                if (sGetYCbCrMatrix(surface, &m) == 0 && (m == 1u || m == 5u || m == 6u || m == 9u || m == 10u)) {
                    ituMatrix = (m == 5u) ? 6u : (m == 10u) ? 9u : m;
                }
            }
            const uint64_t ykey = (4ULL << 60) |
                                  (static_cast<uint64_t>(IOSurfaceGetID(surface)) << 24) |
                                  static_cast<uint64_t>(_nmPixelFormat & 0xFFFFu);
            A830TextureBacking *bk = dev
                ? [dev a830AcquireGpuYuvBackingForKey:ykey iosurface:surface
                                        nmPixelFormat:_nmPixelFormat
                                                width:_width height:_height
                                               dstBpr:plan.plannedBpr
                                            plane0Off:planeOff rawP0Bpr:surfaceBpr
                                            plane1Off:(planeOff + plane1Offset) rawP1Bpr:plane1Bpr
                                          plane1Width:p1W plane1Height:p1H
                                              is10Bit:(yuvDesc.is10Bit ? YES : NO)
                                            fullRange:(yuvDesc.fullRange ? YES : NO)
                                            ituMatrix:ituMatrix
                                                 conn:conn ctxHandle:ctxHandle]
                : nil;
            if (!bk) return nil;
            _backing = bk;
        } else if (plan.adapter == a830::pm4::A830PlannedAdapter::CpuLinearStride) {
            static std::atomic<uint32_t> sShadowDiag{0u};
            if (sShadowDiag.fetch_add(1u, std::memory_order_relaxed) < 8u) {
                fprintf(stderr, "[A830DirectMetal] shadow-iosurf sid=%u %lux%lu mtlFmt=%lu bpr=%lu reqAlign=%u plane=%lu planeOff=%llu planes=%zu yuv=%d\n",
                        IOSurfaceGetID(surface), (unsigned long)_width, (unsigned long)_height,
                        (unsigned long)_pixelFormat, (unsigned long)surfaceBpr,
                        plan.reqRowAlign, (unsigned long)plane,
                        (unsigned long long)planeOff, planeCount, plan.isCombinedYuv ? 1 : 0);
            }
            const NSUInteger sh1 = plan.isCombinedYuv ? IOSurfaceGetHeightOfPlane(surface, 1) : 0u;
            const NSUInteger p1H = plan.isCombinedYuv ? (sh1 ? sh1 : ((_height + 1u) / 2u)) : 0u;
            const uint64_t skey = (3ULL << 60) |
                                  (static_cast<uint64_t>(IOSurfaceGetID(surface)) << 24) |
                                  (static_cast<uint64_t>(plan.isCombinedYuv ? 1u : 0u) << 20) |
                                  (static_cast<uint64_t>(plane & 0xFu) << 16) |
                                  (static_cast<uint64_t>(_nmPixelFormat & 0xFFFFu));
            A830TextureBacking *bk = dev
                ? [dev a830AcquireCpuBackingForKey:skey adapterKind:A830TextureAdapterCpuLinearStride
                                         iosurface:surface plane:plane
                                             width:_width height:_height
                                       bytesPerRow:plan.plannedBpr rawBpr:surfaceBpr
                                    rawPlaneOffset:plan.isCombinedYuv ? 0ULL : planeOff
                                      plane1Offset:plan.isCombinedYuv ? plan.plannedPlane1Offset : 0ULL
                                         plane1Bpr:plan.isCombinedYuv ? plan.plannedPlane1Bpr : 0u
                                      rawPlane1Bpr:plan.isCombinedYuv ? plane1Bpr : 0u
                                      plane1Height:p1H
                                       rgb2pFormat:0u
                                              conn:conn ctxHandle:ctxHandle]
                : nil;
            if (!bk) return nil;
            _backing = bk;
            [bk syncFromIOSurface];
        } else {
            A830TextureBacking *bk = makeDirectBacking(surfaceBpr);
            CFRetain(surface);
            bk->_iosurface         = surface;
            bk->_iosurfacePlane    = plane;
            bk->_plane1Offset      = plane1Offset;
            bk->_plane1BytesPerRow = plane1Bpr;
            const uint32_t importFlags = plan.requireLinearImport ? A830_IMPORT_REQUIRE_LINEAR : 0u;
            BOOL cachedHit = NO;
            A830ImportedSurfaceLayout kernelLayout{};
            const BOOL impOk = dev
                ? [dev a830AcquireIOSurfaceBo:surface conn:conn ctxHandle:ctxHandle
                                        flags:importFlags outBo:&bk->_bo
                                    outCached:&cachedHit outLayout:&kernelLayout]
                : (a830ImportIOSurfaceBo(conn, ctxHandle, surface, importFlags, bk->_bo, &kernelLayout) ? YES : NO);
            if (!impOk) return nil;
            if (cachedHit) {
                bk->_usesCachedIOSurfaceBo = YES;
                bk->_cachedIOSurfaceId     = IOSurfaceGetID(surface);
                bk->_ownsBo                = NO;
            } else {
                bk->_ownsBo                = YES;
            }
            if (planeOff > 0ULL && planeOff < bk->_bo.sizeBytes) {
                bk->_bo.iova      += planeOff;
                bk->_bo.sizeBytes -= planeOff;
            }
            // Re-run planner with kernel's authoritative format modifier (LINEAR or UBWC5 + CAP_UBWC5).
            planIn.kernelLayoutModifier      = kernelLayout.modifier;
            planIn.kernelSurfaceUbwc5Capable = a830_mod_cap_ubwc5(kernelLayout.modifier);
            plan = a830::pm4::a830PlanTextureBacking(planIn);
            bk->_iosurfaceUbwc5Eligible = plan.ubwcEligible ? YES : NO;
            if (plan.ubwc) {
                a830_surface_layout ubwcLay{};
                if (a830_compute_ubwc5_layout(static_cast<uint32_t>(_width),
                                              static_cast<uint32_t>(_height), cpp, &ubwcLay) &&
                    ubwcLay.valid && (bk->_bo.sizeBytes == 0ULL || bk->_bo.sizeBytes >= ubwcLay.total_size)) {
                    bk->_layout        = ubwcLay;
                    bk->_bytesPerRow   = ubwcLay.pitch;
                    bk->_ubwcNeedsInit = NO; // Kernel authoritative active UBWC5 already initialized
                }
            }
            bk->_observedLayoutEpoch = (pq && pq->_stat)
                ? __atomic_load_n(&pq->_stat->layout_epoch, __ATOMIC_ACQUIRE) : 0u;
            _backing = bk;
        }
    } else {
        A830TextureBacking *bk = makeDirectBacking(plan.plannedBpr);
        bk->_ownsBo = YES;
        NmA830Tiled63Layout tmpTiled{};
        a830_surface_layout ubwcLay{};
        if (plan.ubwc &&
            a830_compute_ubwc5_layout(static_cast<uint32_t>(_width),
                                      static_cast<uint32_t>(_height), cpp, &ubwcLay) &&
            ubwcLay.valid && ubwcLay.total_size > 0ULL) {
            bk->_layout        = ubwcLay;
            bk->_ubwcNeedsInit = YES; // Pooled Private BOs have no CPU_MAP; clear once on first partial write
            if (a830ProfEnabled()) gA830Prof.tiled63Allocs.fetch_add(1ULL, std::memory_order_relaxed);
            bk->_bytesPerRow = ubwcLay.pitch;
            const BOOL ok = dev
                ? [dev a830AcquirePooledBo:ubwcLay.total_size flags:A830_BO_UBWC5 conn:conn ctxHandle:ctxHandle zeroInit:NO outBo:&bk->_bo]
                : a830AllocBo(conn, ctxHandle, ubwcLay.total_size, A830_BO_UBWC5, bk->_bo);
            if (!ok) return nil;
        } else if (plan.tileMode == A830_TILE_6_3) {
            if (nm_a830_compute_tiled63_layout(static_cast<uint32_t>(_width),
                                               static_cast<uint32_t>(_height),
                                               _nmPixelFormat,
                                               static_cast<uint32_t>(sampleCount),
                                               layers ? layers : 1u,
                                               &tmpTiled) != NM_EMIT_OK) {
                return nil;
            }
            bk->_layout.tile_mode      = A830_TILE_6_3;
            bk->_layout.ubwc           = false;
            bk->_layout.pitch          = tmpTiled.pixel_pitch;
            bk->_layout.height_aligned = tmpTiled.pixel_height_aligned;
            bk->_layout.layer_size     = tmpTiled.layer_size;
            bk->_layout.total_size     = tmpTiled.total_bo_bytes;
            if (_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8) {
                NmA830Tiled63Layout sLay{};
                if (nm_a830_compute_d32s8_stencil_plane(static_cast<uint32_t>(_width),
                                                        static_cast<uint32_t>(_height),
                                                        tmpTiled.pixel_pitch,
                                                        static_cast<uint32_t>(sampleCount),
                                                        &bk->_plane1Offset,
                                                        &sLay) != NM_EMIT_OK) {
                    return nil;
                }
                bk->_plane1BytesPerRow = sLay.pixel_pitch;
            }
            if (a830ProfEnabled()) gA830Prof.tiled63Allocs.fetch_add(1ULL, std::memory_order_relaxed);
            bk->_bytesPerRow = tmpTiled.pixel_pitch;
            const uint32_t boFlags = (sm == MTLStorageModePrivate) ? 0u : A830_BO_CPU_MAP;
            const BOOL ok = dev
                ? [dev a830AcquirePooledBo:tmpTiled.total_bo_bytes flags:boFlags conn:conn ctxHandle:ctxHandle zeroInit:NO outBo:&bk->_bo]
                : a830AllocBo(conn, ctxHandle, tmpTiled.total_bo_bytes, boFlags, bk->_bo);
            if (!ok) return nil;
        } else {
            const NmEmitStatus mipSt = nm_a830_compute_linear_mip_layout_ex(static_cast<uint32_t>(_width),
                                                                            static_cast<uint32_t>(_height),
                                                                            _nmPixelFormat,
                                                                            static_cast<uint32_t>(_mipmapLevelCount),
                                                                            layers ? layers : 1u,
                                                                            plan.plannedBpr,
                                                                            &bk->_mipLayout);
            if (mipSt != NM_EMIT_OK || bk->_mipLayout.total_bo_bytes == 0ULL) {
                a830LogDiagOnce("[A830DirectMetal] linear mip layout FAIL-FAST %lux%lu fmt=%lu nmFmt=%u levels=%u layers=%u pitch=%u st=%d total=%llu",
                    static_cast<unsigned long>(_width), static_cast<unsigned long>(_height),
                    static_cast<unsigned long>(_pixelFormat), static_cast<unsigned>(_nmPixelFormat),
                    static_cast<unsigned>(_mipmapLevelCount), static_cast<unsigned>(layers ? layers : 1u),
                    static_cast<unsigned>(plan.plannedBpr), static_cast<int>(mipSt),
                    static_cast<unsigned long long>(bk->_mipLayout.total_bo_bytes));
                return nil;
            }
            bk->_hasMipLayout = YES;
            uint64_t sz = bk->_mipLayout.total_bo_bytes;
            if (sampleCount > 1) sz *= sampleCount;
            if (a830ProfEnabled() && sm == MTLStorageModePrivate && (_usage & MTLTextureUsageRenderTarget)) {
                gA830Prof.linearPrivateRtAllocs.fetch_add(1ULL, std::memory_order_relaxed);
            }
            const uint32_t boFlags = (sm == MTLStorageModePrivate) ? 0u : A830_BO_CPU_MAP;
            const BOOL ok = dev
                ? [dev a830AcquirePooledBo:(sz ? sz : 4096ULL) flags:boFlags conn:conn ctxHandle:ctxHandle zeroInit:(sm != MTLStorageModePrivate) outBo:&bk->_bo]
                : a830AllocBo(conn, ctxHandle, sz ? sz : 4096ULL, boFlags, bk->_bo);
            if (!ok) return nil;
        }
        if (dev && bk->_ownsBo) dev->_allocatedBytes.fetch_add(bk->_bo.sizeBytes, std::memory_order_relaxed);
        _backing = bk;
    }

    if (!a830DisableLrz() &&
        (_nmPixelFormat == NM_FMT_DEPTH32_FLOAT || _nmPixelFormat == NM_FMT_DEPTH16_UNORM) &&
        _textureType == MTLTextureType2D && _mipmapLevelCount == 1 && layers == 1u &&
        sampleCount <= 1 && (_usage & MTLTextureUsageRenderTarget)) {
        const uint32_t lrzBytes = a830ComputeLrzBytes(static_cast<uint32_t>(_width),
                                                      static_cast<uint32_t>(_height), 1u);
        if (lrzBytes > 0u) {
            A830BoAllocation lbo{};
            const BOOL lok = dev
                ? [dev a830AcquirePooledBo:lrzBytes flags:0u conn:conn ctxHandle:ctxHandle zeroInit:YES outBo:&lbo]
                : a830AllocBo(conn, ctxHandle, lrzBytes, 0u, lbo);
            if (lok && lbo.iova != 0ULL) {
                _backing->_lrzBo = lbo;
            }
        }
    }
    [self a830BakeTextureDescriptor];
    return self;
}

- (instancetype)initWithBuffer:(A830DirectMetalBuffer *)buffer
                    descriptor:(MTLTextureDescriptor *)desc
                        offset:(NSUInteger)offset
                   bytesPerRow:(NSUInteger)bytesPerRow {
    self = [super init];
    if (!self || !buffer || !desc) return nil;
    _bufferOffset     = offset;
    _textureType      = desc.textureType;
    _pixelFormat      = desc.pixelFormat;
    _width            = desc.width ? desc.width : 1;
    _height           = desc.height ? desc.height : 1;
    _depth            = desc.depth ? desc.depth : 1;
    _mipmapLevelCount = 1;
    _arrayLength      = 1;
    _usage            = desc.usage;
    _options          = buffer->_options;
    _nmPixelFormat    = a830::pm4::mtlPixelFormatToNm(static_cast<uint32_t>(_pixelFormat));
    _swizzle          = desc.swizzle;
    _hasSwizzle       = (_swizzle.red != MTLTextureSwizzleRed ||
                         _swizzle.green != MTLTextureSwizzleGreen ||
                         _swizzle.blue != MTLTextureSwizzleBlue ||
                         _swizzle.alpha != MTLTextureSwizzleAlpha) ? YES : NO;

    const NSUInteger bpr = bytesPerRow ? bytesPerRow : (((_width * pixelFormatBytesPerPixel(_pixelFormat)) + 63u) & ~63u);
    A830TextureBacking *bk = [A830TextureBacking new];
    bk->_device            = buffer->_device;
    bk->_conn              = buffer->_conn;
    bk->_ctxHandle         = buffer->_ctxHandle;
    bk->_adapterKind       = A830TextureAdapterNone;
    bk->_parentBuffer      = buffer;
    bk->_ownsBo            = NO;
    bk->_width             = _width;
    bk->_height            = _height;
    bk->_depth             = _depth;
    bk->_mipmapLevelCount  = 1;
    bk->_sampleCount       = 1;
    bk->_arrayLength       = 1;
    bk->_bytesPerRow       = bpr;
    bk->_linearPitch       = static_cast<uint32_t>(bpr);
    (void)a830_compute_linear_layout(static_cast<uint32_t>(_width),
                                     static_cast<uint32_t>(_height),
                                     pixelFormatBytesPerPixel(_pixelFormat),
                                     static_cast<uint32_t>(bpr), &bk->_layout);
    bk->_bo.handle         = buffer->_bo.handle;
    bk->_bo.iova           = buffer->_bo.iova + offset;
    bk->_bo.sizeBytes      = (buffer->_bo.sizeBytes > offset) ? (buffer->_bo.sizeBytes - offset) : 0ULL;
    bk->_bo.cpuPtr         = buffer->_bo.cpuPtr ? (reinterpret_cast<uint8_t *>(buffer->_bo.cpuPtr) + offset) : nullptr;
    _backing = bk;
    if (std::getenv("A830_DEBUG_QC") != nullptr) {
        fprintf(stderr, "[A830Dbg] texFromBuf: %lux%lu fmt=%lu off=%lu bpr=%lu bufLen=%lu iova=0x%llx\n",
                (unsigned long)_width, (unsigned long)_height, (unsigned long)_pixelFormat,
                (unsigned long)offset, (unsigned long)bpr, (unsigned long)buffer->_length,
                (unsigned long long)bk->_bo.iova);
    }
    [self a830BakeTextureDescriptor];
    return self;
}

- (instancetype)initViewOfTexture:(A830DirectMetalTexture *)parent
                      pixelFormat:(MTLPixelFormat)fmt
                      textureType:(MTLTextureType)type
                           levels:(NSRange)levels
                           slices:(NSRange)slices
                          swizzle:(MTLTextureSwizzleChannels)swizzle {
    self = [super init];
    if (!self || !parent || !parent->_backing) return nil;
    const NSUInteger baseLvl   = (levels.location < parent->_mipmapLevelCount) ? levels.location : 0;
    const NSUInteger numLvls   = levels.length ? levels.length : 1;
    const NSUInteger baseSlice = slices.location;
    const NSUInteger numSlices = slices.length ? slices.length : 1;

    // Pure logical view: ZERO physical fields copied — everything physical lives on _backing!
    _backing             = parent->_backing;
    _parentTexture       = parent;
    _parentRelativeLevel = parent->_parentRelativeLevel + baseLvl;
    _parentRelativeSlice = parent->_parentRelativeSlice + baseSlice;
    _bufferOffset        = parent->_bufferOffset;
    _textureType         = type;
    _pixelFormat         = fmt;
    _width               = (parent->_width >> baseLvl) ? (parent->_width >> baseLvl) : 1;
    _height              = (parent->_height >> baseLvl) ? (parent->_height >> baseLvl) : 1;
    _depth               = (parent->_depth >> baseLvl) ? (parent->_depth >> baseLvl) : 1;
    _mipmapLevelCount    = numLvls;
    _arrayLength         = (type == MTLTextureTypeCubeArray) ? ((numSlices / 6) ? (numSlices / 6) : 1) :
                           (type == MTLTextureType2DArray || type == MTLTextureType1DArray) ? numSlices : 1;
    _usage               = parent->_usage;
    _options             = parent->_options;
    _framebufferOnly     = parent->_framebufferOnly;
    _isDrawable          = parent->_isDrawable;
    _nmPixelFormat       = a830::pm4::mtlPixelFormatToNm(static_cast<uint32_t>(fmt));
    if (_backing->_adapterKind == A830TextureAdapterCpuRgb2p) {
        const BOOL is10Bit = (_backing->_rgb2pFormat == 543u || _backing->_rgb2pFormat == 544u);
        _nmPixelFormat = is10Bit ? NM_FMT_RGBA16_UNORM :
                         (fmt == MTLPixelFormatBGRA8Unorm_sRGB ? NM_FMT_BGRA8_UNORM_SRGB : NM_FMT_BGRA8_UNORM);
    }
    _swizzle             = swizzle;
    _hasSwizzle          = (swizzle.red != MTLTextureSwizzleRed ||
                            swizzle.green != MTLTextureSwizzleGreen ||
                            swizzle.blue != MTLTextureSwizzleBlue ||
                            swizzle.alpha != MTLTextureSwizzleAlpha) ? YES : NO;
    _viewByteOffset      = [_backing offsetForLevel:_parentRelativeLevel slice:_parentRelativeSlice outPitch:nullptr];
    // UBWC5 TextureView capability gate: same-geometry, same-family UBWC5 format views
    // (e.g. BGRA8Unorm <-> BGRA8Unorm_sRGB, RGBA8Unorm <-> RGBA8Unorm_sRGB) stay compressed.
    // Incompatible views fail-fast rather than mutating backing layout mid-flight.
    if (_backing->_layout.ubwc) {
        const auto viewFmtDesc   = a830::pm4::lookupA830Format(static_cast<uint32_t>(fmt));
        const auto parentFmtDesc = a830::pm4::lookupA830Format(static_cast<uint32_t>(parent->_pixelFormat));
        const BOOL sameUbwcFamily =
            (fmt == parent->_pixelFormat) ||
            ((fmt == MTLPixelFormatBGRA8Unorm || fmt == MTLPixelFormatBGRA8Unorm_sRGB) &&
             (parent->_pixelFormat == MTLPixelFormatBGRA8Unorm || parent->_pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB)) ||
            ((fmt == MTLPixelFormatRGBA8Unorm || fmt == MTLPixelFormatRGBA8Unorm_sRGB) &&
             (parent->_pixelFormat == MTLPixelFormatRGBA8Unorm || parent->_pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB));
        const BOOL viewUbwc5Compatible =
            (type == MTLTextureType2D) &&
            (_parentRelativeLevel == 0) && (_parentRelativeSlice == 0) &&
            (_mipmapLevelCount == 1) && (_arrayLength == 1) &&
            (_width == _backing->_width) && (_height == _backing->_height) &&
            ((viewFmtDesc.caps & a830::pm4::A830_FMT_CAP_UBWC5) != 0u) &&
            (viewFmtDesc.bpp == parentFmtDesc.bpp) &&
            sameUbwcFamily;
        if (!viewUbwc5Compatible) {
            fprintf(stderr, "[A830DirectMetal] FAIL-FAST: incompatible view on UBWC5 texture parentFmt=%lu viewFmt=%lu type=%lu %lux%lu\n",
                    (unsigned long)parent->_pixelFormat, (unsigned long)fmt,
                    (unsigned long)type, (unsigned long)_width, (unsigned long)_height);
            return nil;
        }
    }
    [self a830BakeTextureDescriptor];
    return self;
}

- (uint64_t)a830BaseIova {
    return _backing->_bo.iova ? (_backing->_bo.iova + _viewByteOffset) : 0ULL;
}

- (uint64_t)a830BaseSize {
    return (_backing->_bo.sizeBytes > _viewByteOffset) ? (_backing->_bo.sizeBytes - _viewByteOffset) : 0ULL;
}

- (void *)a830BaseCpuPtr {
    return _backing->_bo.cpuPtr ? (reinterpret_cast<uint8_t *>(_backing->_bo.cpuPtr) + _viewByteOffset) : nullptr;
}

- (uint32_t)a830BasePitch {
    uint32_t p = static_cast<uint32_t>(_backing->_bytesPerRow);
    if (_parentRelativeLevel > 0) {
        (void)[_backing offsetForLevel:_parentRelativeLevel slice:_parentRelativeSlice outPitch:&p];
    }
    return p;
}

- (uint64_t)a830OffsetForLevel:(NSUInteger)level slice:(NSUInteger)slice outPitch:(uint32_t *)outPitch {
    const uint64_t absOff = [_backing offsetForLevel:(_parentRelativeLevel + level)
                                               slice:(_parentRelativeSlice + slice)
                                            outPitch:outPitch];
    return (absOff >= _viewByteOffset) ? (absOff - _viewByteOffset) : 0ULL;
}

- (BOOL)a830NeedsCpuSync {
    return [_backing needsCpuSync];
}

- (BOOL)a830IsGpuRotated {
    return [_backing isGpuRotated];
}

- (uint64_t)a830ShaderReadIova {
    return [_backing isGpuRotated] ? _backing->_physBo.iova : _backing->_bo.iova;
}

- (void)a830PrepareGpuReadOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb {
    const A830StatPage *st = (cb && cb->_queue) ? cb->_queue->_stat : nullptr;
    [_backing syncIOSurfaceLayoutFromKernel:st];
    if ([_backing needsCpuSync]) [_backing syncFromIOSurface];
    else if ([_backing isGpuYuvToRgb]) [_backing emitGpuYuvToRgbOnCommandBuffer:cb];
    if (_backing->_iosurface && cb) [cb noteReadIOSurface:_backing->_iosurface];
}

- (void)a830PrepareWriteOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb
                          fullOverwrite:(BOOL)fullOverwrite
                             canPromote:(BOOL)canPromote
                             loadAction:(MTLLoadAction)loadAction {
    const A830StatPage *st = (cb && cb->_queue) ? cb->_queue->_stat : nullptr;
    [_backing prepareIOSurfaceForWrite:st fullOverwrite:fullOverwrite canPromote:canPromote];
    [_backing ensureUbwcInitOnCommandBuffer:cb fullOverwrite:fullOverwrite];
    if (loadAction == MTLLoadActionLoad) {
        if ([_backing needsCpuSync]) [_backing syncFromIOSurface];
        else if ([_backing isGpuRotated]) [_backing emitGpuRotateLoadOnCommandBuffer:cb];
    }
}

- (void)a830NoteGpuWriteOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb {
    if (!cb) return;
    if ([_backing needsCpuSync]) [cb noteBackingCpuWriteback:_backing];
    if (_backing->_iosurface) {
        const BOOL isUbwcNow = _backing->_layout.ubwc ? YES : NO;
        const BOOL trackLayout = (isUbwcNow || _backing->_iosurfaceUbwc5Eligible) ? YES : NO;
        [cb noteWriteIOSurface:_backing->_iosurface
                   trackLayout:trackLayout
                    isUbwc5Now:isUbwcNow];
    }
}

- (uint16_t)a830EffectiveLayout {
    if (_backing->_layout.ubwc && _mipmapLevelCount == 1 && _arrayLength == 1) return NM_LAYOUT_UBWC_4;
    if (_backing->_layout.tile_mode == A830_TILE_6_3 && _mipmapLevelCount == 1) return NM_LAYOUT_TILED_6_3;
    return NM_LAYOUT_LINEAR;
}

- (void)a830BakeTextureDescriptor {
    _hwTexDescValid = NO;
    const uint64_t baseIova = [self a830BaseIova];
    if (baseIova == 0ULL) return;
    NmA830TextureDescParams tp{};
    if ([_backing isGpuRotated]) {
        tp.gpu_va              = _backing->_physBo.iova;
        tp.plane1_gpu_va       = 0ULL;
        tp.width               = static_cast<uint32_t>(_backing->_physWidth);
        tp.height              = static_cast<uint32_t>(_backing->_physHeight);
        tp.depth_or_layers     = 1u;
        tp.stride_bytes        = static_cast<uint32_t>(_backing->_physBytesPerRow);
        tp.array_pitch_bytes   = 0u;
        tp.plane1_stride_bytes = 0u;
        tp.mip_levels          = 1u;
        tp.sample_count        = 1u;
        tp.pixel_format        = _nmPixelFormat;
        tp.layout              = NM_LAYOUT_LINEAR;
        tp.tex_type            = NM_A740_TEX_2D;
    } else {
        const uint16_t effLay = [self a830EffectiveLayout];
        tp.gpu_va              = baseIova;
        tp.plane1_gpu_va       = (_backing->_plane1Offset != 0ULL) ? (baseIova + _backing->_plane1Offset) : 0ULL;
        tp.width               = static_cast<uint32_t>(_width);
        tp.height              = static_cast<uint32_t>(_height);
        tp.depth_or_layers     = static_cast<uint32_t>((_textureType == MTLTextureType3D) ? _depth :
                                                       (_textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray) ? (_arrayLength * 6u) : _arrayLength);
        tp.stride_bytes        = [self a830BasePitch];
        tp.array_pitch_bytes   = (_backing->_layout.tile_mode == A830_TILE_6_3) ? _backing->_layout.layer_size :
                                 (_backing->_hasMipLayout ? _backing->_mipLayout.layer_size_bytes : 0u);
        tp.plane1_stride_bytes = _backing->_plane1BytesPerRow;
        tp.mip_levels          = static_cast<uint32_t>(_mipmapLevelCount);
        tp.sample_count        = static_cast<uint32_t>(_backing->_sampleCount);
        tp.pixel_format        = _nmPixelFormat;
        tp.layout              = effLay;
        tp.tex_type            = (_textureType == MTLTextureType1D || _textureType == MTLTextureType1DArray) ? NM_A740_TEX_1D :
                                 (_textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray) ? NM_A740_TEX_CUBE :
                                 (_textureType == MTLTextureType3D) ? NM_A740_TEX_3D :
                                 (_textureType == MTLTextureTypeTextureBuffer) ? NM_A740_TEX_BUFFER :
                                 (_backing->_sampleCount > 1) ? NM_A740_TEX_2D_MS : NM_A740_TEX_2D;
    }
    NmEmitStatus pst = NM_EMIT_OK;
    if (_hasSwizzle) {
        const uint8_t sw[4] = {
            mtlSwizzleToNm(_swizzle.red),
            mtlSwizzleToNm(_swizzle.green),
            mtlSwizzleToNm(_swizzle.blue),
            mtlSwizzleToNm(_swizzle.alpha),
        };
        pst = nm_a830_pack_texture_descriptor_ex(&tp, sw, 0.0f, _hwTexDesc);
    } else {
        pst = nm_a830_pack_texture_descriptor(&tp, _hwTexDesc);
    }
    if (pst == NM_EMIT_OK) {
        _hwTexDescLayoutGen = _backing->_layoutGen;
        _hwTexDescValid     = YES;
    }
}

- (BOOL)a830PackTextureDescriptor:(uint32_t[16])outDwords {
    const uint64_t baseIova = [self a830BaseIova];
    if (!outDwords || baseIova == 0ULL) return NO;
    if ([_backing needsCpuSync]) [_backing syncFromIOSurface];
    if (_hwTexDescValid && _hwTexDescLayoutGen == _backing->_layoutGen) {
        std::memcpy(outDwords, _hwTexDesc, sizeof(_hwTexDesc));
        return YES;
    }
    [self a830BakeTextureDescriptor];
    if (_hwTexDescValid) {
        std::memcpy(outDwords, _hwTexDesc, sizeof(_hwTexDesc));
        return YES;
    }
    static std::atomic<uint32_t> sPackFailLogs{0u};
    if (sPackFailLogs.fetch_add(1u, std::memory_order_relaxed) < 12u) {
        fprintf(stderr, "[A830DirectMetal] packTex FAIL %lux%lu mtlFmt=%lu nmFmt=%u bpr=%u iova=0x%llx type=%lu\n",
                (unsigned long)_width, (unsigned long)_height,
                (unsigned long)_pixelFormat, _nmPixelFormat, [self a830BasePitch],
                (unsigned long long)baseIova, (unsigned long)_textureType);
    }
    return NO;
}

- (BOOL)a830PackStorageDescriptorForMipLevel:(NSUInteger)level outDwords:(uint32_t[16])outDwords {
    if (level >= _mipmapLevelCount || [_backing isGpuRotated]) return NO;
    const uint64_t baseIova = [self a830BaseIova];
    if (baseIova == 0ULL) return NO;
    const NSUInteger absLevel = _parentRelativeLevel + level;
    const bool isUbwc = _backing->_layout.ubwc;
    const bool isTiled = (_backing->_layout.tile_mode == A830_TILE_6_3);
    if (isUbwc && (absLevel != 0 || _mipmapLevelCount != 1 || _arrayLength != 1)) return NO;
    if (isTiled && !isUbwc && (absLevel != 0 || _mipmapLevelCount != 1)) return NO;
    if (!isTiled && absLevel > 0 &&
        (!_backing->_hasMipLayout || absLevel >= _backing->_mipLayout.mip_levels)) {
        return NO;
    }
    if (_backing->_plane1Offset != 0ULL && absLevel > 0) return NO;

    const uint32_t depthOrLayers = static_cast<uint32_t>(
        (_textureType == MTLTextureType3D)
            ? ((_depth >> level) ? (_depth >> level) : 1)
            : ((_textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray)
                   ? (_arrayLength * 6u)
                   : _arrayLength));
    if (depthOrLayers > 1u && !isTiled && !_backing->_hasMipLayout) return NO;

    uint32_t pitch = 0u;
    const uint64_t off = [self a830OffsetForLevel:level slice:0 outPitch:&pitch];
    if (pitch == 0u) return NO;
    if (_backing->_bo.sizeBytes != 0ULL) {
        const uint64_t baseSize = [self a830BaseSize];
        if (off >= baseSize) return NO;
        if (!isTiled && _backing->_hasMipLayout &&
            _backing->_mipLayout.level_size[absLevel] > baseSize - off) {
            return NO;
        }
    }

    const uint16_t effLay = isUbwc ? NM_LAYOUT_UBWC_4
                          : isTiled ? NM_LAYOUT_TILED_6_3
                          : NM_LAYOUT_LINEAR;
    NmA830TextureDescParams tp{};
    tp.gpu_va              = baseIova + off;
    tp.plane1_gpu_va       = (_backing->_plane1Offset != 0ULL) ? (baseIova + _backing->_plane1Offset) : 0ULL;
    tp.width               = static_cast<uint32_t>((_width >> level) ? (_width >> level) : 1);
    tp.height              = static_cast<uint32_t>((_height >> level) ? (_height >> level) : 1);
    tp.depth_or_layers     = depthOrLayers;
    tp.stride_bytes        = pitch;
    tp.array_pitch_bytes   = (depthOrLayers == 1u) ? 0u
                           : isTiled ? _backing->_layout.layer_size
                           : (_backing->_hasMipLayout ? _backing->_mipLayout.layer_size_bytes : 0u);
    tp.plane1_stride_bytes = _backing->_plane1BytesPerRow;
    tp.mip_levels          = 1u;
    tp.sample_count        = static_cast<uint32_t>(_backing->_sampleCount);
    tp.pixel_format        = _nmPixelFormat;
    tp.layout              = effLay;
    tp.tex_type            = (_textureType == MTLTextureType1D || _textureType == MTLTextureType1DArray) ? NM_A740_TEX_1D :
                             (_textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray) ? NM_A740_TEX_CUBE :
                             (_textureType == MTLTextureType3D) ? NM_A740_TEX_3D :
                             (_textureType == MTLTextureTypeTextureBuffer) ? NM_A740_TEX_BUFFER :
                             (_backing->_sampleCount > 1) ? NM_A740_TEX_2D_MS : NM_A740_TEX_2D;
    NmEmitStatus pst = NM_EMIT_OK;
    if (_hasSwizzle) {
        const uint8_t sw[4] = {
            mtlSwizzleToNm(_swizzle.red),
            mtlSwizzleToNm(_swizzle.green),
            mtlSwizzleToNm(_swizzle.blue),
            mtlSwizzleToNm(_swizzle.alpha),
        };
        pst = nm_a830_pack_texture_descriptor_ex(&tp, sw, 0.0f, outDwords);
    } else {
        pst = nm_a830_pack_texture_descriptor(&tp, outDwords);
    }
    return (pst == NM_EMIT_OK) ? YES : NO;
}

- (id<MTLDevice>)device              { return reinterpret_cast<id<MTLDevice>>(_backing->_device); }
- (MTLTextureType)textureType        { return _textureType; }
- (MTLPixelFormat)pixelFormat        { return _pixelFormat; }
- (NSUInteger)width                  { return _width; }
- (NSUInteger)height                 { return _height; }
- (NSUInteger)depth                  { return _depth; }
- (NSUInteger)mipmapLevelCount       { return _mipmapLevelCount; }
- (NSUInteger)sampleCount            { return _backing->_sampleCount; }
- (NSUInteger)arrayLength            { return _arrayLength; }
- (MTLTextureUsage)usage             { return _usage; }
- (BOOL)isFramebufferOnly            { return _framebufferOnly; }
- (BOOL)allowGPUOptimizedContents    { return _backing->_layout.ubwc ? YES : NO; }
- (IOSurfaceRef)iosurface            { return _backing->_iosurface; }
- (NSUInteger)iosurfacePlane         { return _backing->_iosurfacePlane; }
- (NSUInteger)allocatedSize          { return static_cast<NSUInteger>([self a830BaseSize]); }
- (MTLStorageMode)storageMode        { return (_backing->_bo.iova == 0ULL) ? MTLStorageModeMemoryless : static_cast<MTLStorageMode>((_options >> 4) & 0xF); }
- (MTLCPUCacheMode)cpuCacheMode      { return static_cast<MTLCPUCacheMode>(_options & 0xF); }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (id<MTLTexture>)parentTexture      { return reinterpret_cast<id<MTLTexture>>(_parentTexture); }
- (NSUInteger)parentRelativeLevel    { return _parentRelativeLevel; }
- (NSUInteger)parentRelativeSlice    { return _parentRelativeSlice; }
- (id<MTLBuffer>)buffer              { return reinterpret_cast<id<MTLBuffer>>(_backing->_parentBuffer); }
- (NSUInteger)bufferOffset           { return _bufferOffset; }
- (NSUInteger)bufferBytesPerRow      { return [self a830BasePitch]; }
- (MTLTextureSwizzleChannels)swizzle { return _swizzle; }
- (unsigned int)swizzleKey {
    return static_cast<unsigned int>(_swizzle.red | (_swizzle.green << 8) | (_swizzle.blue << 16) | (_swizzle.alpha << 24));
}
- (NSUInteger)numFaces {
    return (_textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray) ? 6 : 1;
}
- (id<MTLResource>)rootResource {
    if (_parentTexture) return reinterpret_cast<id<MTLResource>>(_parentTexture);
    if (_backing->_parentBuffer) return reinterpret_cast<id<MTLResource>>(_backing->_parentBuffer);
    return nil;
}
- (BOOL)isCompressed                 { return NO; }
- (NSInteger)compressionFeedback     { return 0; }
- (NSInteger)compressionType         { return 0; }
- (BOOL)isSparse                     { return NO; }
- (NSUInteger)firstMipmapInTail      { return 0; }
- (NSUInteger)tailSizeInBytes        { return 0; }
- (BOOL)isShareable                  { return _backing->_iosurface != nullptr; }
- (BOOL)isDrawable                   { return _isDrawable || (_backing->_iosurface != nullptr && _framebufferOnly); }
- (BOOL)isComplete                   { return YES; }
- (void)waitUntilComplete            {}
- (BOOL)isPurgeable                  { return NO; }
- (NSUInteger)protectionOptions      { return 0; }
- (MTLResourceOptions)unfilteredResourceOptions { return [self resourceOptions]; }
- (NSUInteger)rotation               { return _backing->_rotation; }
- (MTLResourceID)gpuResourceID       { return MTLResourceID{0}; }
- (NSUInteger)gpuHandle              { return 0; }
- (int)responsibleProcess            { return _responsibleProcess ? _responsibleProcess : getpid(); }
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }
- (BOOL)doesAliasResource:(id<MTLResource>)resource { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (BOOL)doesAliasAllResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (id)newSharedTextureHandle         { return nil; }
- (id<MTLHeap>)heap                  { return reinterpret_cast<id<MTLHeap>>(_backing->_heap); }
- (NSUInteger)heapOffset             { return _backing->_heapOffset; }
- (BOOL)isAliasable                  { return NO; }
- (void)makeAliasable                {}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat {
    const NSUInteger layers = (_textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray)
                                  ? (_arrayLength * 6) : _arrayLength;
    return [self newTextureViewWithPixelFormat:pixelFormat
                                   textureType:_textureType
                                        levels:NSMakeRange(0, _mipmapLevelCount)
                                        slices:NSMakeRange(0, layers)
                                       swizzle:_swizzle];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange {
    return [self newTextureViewWithPixelFormat:pixelFormat
                                   textureType:textureType
                                        levels:levelRange
                                        slices:sliceRange
                                       swizzle:_swizzle];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat
                                    textureType:(MTLTextureType)textureType
                                         levels:(NSRange)levelRange
                                         slices:(NSRange)sliceRange
                                        swizzle:(MTLTextureSwizzleChannels)swizzle {
    return reinterpret_cast<id<MTLTexture>>([[A830DirectMetalTexture alloc] initViewOfTexture:self
                                                                                  pixelFormat:pixelFormat
                                                                                  textureType:textureType
                                                                                       levels:levelRange
                                                                                       slices:sliceRange
                                                                                      swizzle:swizzle]);
}

- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
                slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow
        bytesPerImage:(NSUInteger)bytesPerImage {
    (void)bytesPerImage;
    if (!pixelBytes) return;
    if (_backing->_layout.tile_mode == A830_TILE_6_3 && !(_backing->_layout.ubwc && _backing->_iosurface)) return;
    if (_backing->_bo.iova == 0ULL) return;
    if ([_backing needsCpuSync]) [_backing syncFromIOSurface];
    uint8_t *base = reinterpret_cast<uint8_t *>([self a830BaseCpuPtr]);
    const BOOL lockSurface = (!base && _backing->_iosurface != nullptr);
    if (lockSurface) {
        // Under Model B, IOSurfaceLock transparently triggers hardware A2D UBWC5->Linear
        // decompression in kernel MiniIOSurfaceUserClient::lockCommon() and bumps layout_epoch.
        IOSurfaceLock(_backing->_iosurface, 0, nullptr);
        [_backing noteCpuLockLinear];
        base = reinterpret_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(_backing->_iosurface, _backing->_iosurfacePlane));
    }
    if (!base) {
        if (lockSurface) IOSurfaceUnlock(_backing->_iosurface, 0, nullptr);
        return;
    }
    uint32_t pitch = [self a830BasePitch];
    const uint64_t lvlOff = [self a830OffsetForLevel:level slice:slice outPitch:&pitch];
    uint8_t *lvlBase = base + lvlOff;
    uint32_t bw = 1u, bh = 1u, bbytes = pixelFormatBytesPerPixel(_pixelFormat);
    a830FormatBlock(_pixelFormat, &bw, &bh, &bbytes);
    const NSUInteger xOffBytes = (region.origin.x / bw) * bbytes;
    const NSUInteger yBlk0     = region.origin.y / bh;
    const size_t copyBytes     = ((region.size.width + bw - 1u) / bw) * bbytes;
    const NSUInteger blkRows   = (region.size.height + bh - 1u) / bh;
    const NSUInteger srcRowStride = bytesPerRow ? bytesPerRow : copyBytes;
    const NSUInteger srcImgStride = bytesPerImage ? bytesPerImage : (srcRowStride * blkRows);
    const NSUInteger lvlH = (_height >> level) ? (_height >> level) : 1;
    const NSUInteger dstImgStride = static_cast<NSUInteger>(pitch) * ((lvlH + bh - 1u) / bh);
    for (NSUInteger z = 0; z < region.size.depth; ++z) {
        const uint8_t *srcSlice = reinterpret_cast<const uint8_t *>(pixelBytes) + z * srcImgStride;
        uint8_t *dstSlice = lvlBase + (region.origin.z + z) * dstImgStride;
        for (NSUInteger y = 0; y < blkRows; ++y) {
            const uint8_t *src = srcSlice + y * srcRowStride;
            uint8_t *dst = dstSlice + (yBlk0 + y) * pitch + xOffBytes;
            std::memcpy(dst, src, copyBytes);
        }
    }
    if (lockSurface) IOSurfaceUnlock(_backing->_iosurface, 0, nullptr);
    if ([_backing needsCpuSync]) [_backing syncToIOSurface];
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0];
}

- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
   bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level
           slice:(NSUInteger)slice {
    (void)bytesPerImage;
    if (!pixelBytes) return;
    if (_backing->_layout.tile_mode == A830_TILE_6_3 && !(_backing->_layout.ubwc && _backing->_iosurface)) return;
    if (_backing->_bo.iova == 0ULL) return;
    if ([_backing needsCpuSync]) [_backing syncFromIOSurface];
    uint8_t *base = reinterpret_cast<uint8_t *>([self a830BaseCpuPtr]);
    const BOOL lockSurface = (!base && _backing->_iosurface != nullptr);
    if (lockSurface) {
        // Under Model B, IOSurfaceLock transparently triggers hardware A2D UBWC5->Linear
        // decompression in kernel MiniIOSurfaceUserClient::lockCommon() and bumps layout_epoch.
        IOSurfaceLock(_backing->_iosurface, kIOSurfaceLockReadOnly, nullptr);
        [_backing noteCpuLockLinear];
        base = reinterpret_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(_backing->_iosurface, _backing->_iosurfacePlane));
    }
    if (!base) {
        if (lockSurface) IOSurfaceUnlock(_backing->_iosurface, kIOSurfaceLockReadOnly, nullptr);
        return;
    }
    uint32_t pitch = [self a830BasePitch];
    const uint64_t lvlOff = [self a830OffsetForLevel:level slice:slice outPitch:&pitch];
    const uint8_t *lvlBase = base + lvlOff;
    uint32_t bw = 1u, bh = 1u, bbytes = pixelFormatBytesPerPixel(_pixelFormat);
    a830FormatBlock(_pixelFormat, &bw, &bh, &bbytes);
    const NSUInteger xOffBytes = (region.origin.x / bw) * bbytes;
    const NSUInteger yBlk0     = region.origin.y / bh;
    const size_t copyBytes     = ((region.size.width + bw - 1u) / bw) * bbytes;
    const NSUInteger blkRows   = (region.size.height + bh - 1u) / bh;
    const NSUInteger dstRowStride = bytesPerRow ? bytesPerRow : copyBytes;
    const NSUInteger dstImgStride = bytesPerImage ? bytesPerImage : (dstRowStride * blkRows);
    const NSUInteger lvlH = (_height >> level) ? (_height >> level) : 1;
    const NSUInteger srcImgStride = static_cast<NSUInteger>(pitch) * ((lvlH + bh - 1u) / bh);
    for (NSUInteger z = 0; z < region.size.depth; ++z) {
        const uint8_t *srcSlice = lvlBase + (region.origin.z + z) * srcImgStride;
        uint8_t *dstSlice = reinterpret_cast<uint8_t *>(pixelBytes) + z * dstImgStride;
        for (NSUInteger y = 0; y < blkRows; ++y) {
            const uint8_t *src = srcSlice + (yBlk0 + y) * pitch + xOffBytes;
            uint8_t *dst = dstSlice + y * dstRowStride;
            std::memcpy(dst, src, copyBytes);
        }
    }
    if (lockSurface) IOSurfaceUnlock(_backing->_iosurface, kIOSurfaceLockReadOnly, nullptr);
}

- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level {
    [self getBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}

@end

@implementation A830DirectMetalTextureLayout
+ (void)initialize {
    if (self == [A830DirectMetalTextureLayout class]) {
        attachProtocolIfPresent(self, "MTLTextureLayout");
    }
}
- (unsigned long long)size      { return _size; }
- (unsigned long long)alignment { return 256ULL; }
- (MTLSize)copyGranularity      { return MTLSizeMake(_blkW, _blkH, 1); }
- (void)initializeTextureMemory:(void *)memory { if (memory && _size) std::memset(memory, 0, _size); }
- (void)finalizeTextureMemory:(void *)memory   { (void)memory; }

- (void)a830CopyMem:(uint8_t *)mem linear:(uint8_t *)lin row:(NSUInteger)row img:(NSUInteger)img
              slice:(NSUInteger)slice level:(NSUInteger)level region:(MTLRegion)r toMem:(BOOL)toMem {
    if (!mem || !lin || slice >= _slices || level >= _levels) return;
    if ((r.origin.x % _blkW) != 0 || (r.origin.y % _blkH) != 0) return;
    const NSUInteger rowBytes = a830LayoutRowBytes(self, level);
    const NSUInteger imgBytes = a830LayoutImgBytes(self, level);
    const NSUInteger xOff     = (r.origin.x / _blkW) * _blkBytes;
    const NSUInteger y0       = r.origin.y / _blkH;
    const NSUInteger bytes    = ((r.size.width + _blkW - 1) / _blkW) * _blkBytes;
    const NSUInteger rows     = (r.size.height + _blkH - 1) / _blkH;
    if (xOff + bytes > rowBytes || (y0 + rows) * rowBytes > imgBytes ||
        r.origin.z + r.size.depth > a830LayoutExtent(_depth, level)) {
        return;
    }
    uint8_t *base = mem + a830LayoutOffset(self, slice, level);
    for (NSUInteger z = 0; z < r.size.depth; ++z) {
        for (NSUInteger k = 0; k < rows; ++k) {
            uint8_t *m = base + (r.origin.z + z) * imgBytes + (y0 + k) * rowBytes + xOff;
            uint8_t *s = lin + z * img + k * row;
            std::memcpy(toMem ? m : s, toMem ? s : m, bytes);
        }
    }
}

- (void)copyFromLinearBytes:(const void *)bytes linearOffset:(unsigned long long)offset
          linearBytesPerRow:(unsigned long long)row linearBytesPerImage:(unsigned long long)image
            toTextureMemory:(void *)memory textureSlice:(unsigned long long)slice
               textureLevel:(unsigned long long)level textureRegion:(MTLRegion)region {
    [self a830CopyMem:reinterpret_cast<uint8_t *>(memory)
               linear:bytes ? (const_cast<uint8_t *>(reinterpret_cast<const uint8_t *>(bytes)) + offset) : nullptr
                  row:static_cast<NSUInteger>(row) img:static_cast<NSUInteger>(image)
                slice:static_cast<NSUInteger>(slice) level:static_cast<NSUInteger>(level)
               region:region toMem:YES];
}

- (void)copyFromTextureMemory:(const void *)memory textureSlice:(unsigned long long)slice
                 textureLevel:(unsigned long long)level textureRegion:(MTLRegion)region
                toLinearBytes:(void *)bytes linearOffset:(unsigned long long)offset
            linearBytesPerRow:(unsigned long long)row linearBytesPerImage:(unsigned long long)image {
    [self a830CopyMem:const_cast<uint8_t *>(reinterpret_cast<const uint8_t *>(memory))
               linear:bytes ? (reinterpret_cast<uint8_t *>(bytes) + offset) : nullptr
                  row:static_cast<NSUInteger>(row) img:static_cast<NSUInteger>(image)
                slice:static_cast<NSUInteger>(slice) level:static_cast<NSUInteger>(level)
               region:region toMem:NO];
}
@end

A830_INTERNAL A830DirectMetalTextureLayout *a830CreateTextureLayout(MTLTextureDescriptor *desc) {
    if (!desc || desc.sampleCount > 1 || desc.width == 0) return nil;
    uint32_t bw = 1u, bh = 1u, bb = 0u;
    if (!a830FormatBlock(desc.pixelFormat, &bw, &bh, &bb)) return nil;
    A830DirectMetalTextureLayout *l = [A830DirectMetalTextureLayout new];
    l->_blkW     = bw;
    l->_blkH     = bh;
    l->_blkBytes = bb;
    l->_width    = desc.width;
    l->_height   = desc.height ? desc.height : 1;
    l->_depth    = (desc.textureType == MTLTextureType3D && desc.depth) ? desc.depth : 1;
    l->_levels   = desc.mipmapLevelCount ? desc.mipmapLevelCount : 1;
    const NSUInteger arr = desc.arrayLength ? desc.arrayLength : 1;
    l->_slices   = arr * ((desc.textureType == MTLTextureTypeCube || desc.textureType == MTLTextureTypeCubeArray) ? 6 : 1);
    l->_size     = a830LayoutOffset(l, l->_slices, 0);
    return l;
}
