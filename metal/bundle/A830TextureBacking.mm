// SPDX-License-Identifier: MIT
// A830TextureBacking physical storage, layout, and IOSurface adapter implementation.
#include "A830MetalDeviceClass.h"
#include "A830MetalResources.h"
#include "A830MetalQueue.h"

@implementation A830TextureBacking

- (uint16_t)effectiveNmLayout {
    if (_layout.ubwc) return A830_LAYOUT_UBWC_4;
    return (_layout.tile_mode == A830_TILE_6_3) ? A830_LAYOUT_TILED_6_3 : A830_LAYOUT_LINEAR;
}

- (uint64_t)offsetForLevel:(NSUInteger)level slice:(NSUInteger)slice outPitch:(uint32_t *)outPitch {
    if (_layout.tile_mode == A830_TILE_6_3) {
        if (outPitch) *outPitch = _layout.pitch;
        return static_cast<uint64_t>(slice) * _layout.layer_size;
    }
    if (_hasMipLayout && level < _mipLayout.mip_levels) {
        if (outPitch) *outPitch = _mipLayout.level_pitch[level];
        return static_cast<uint64_t>(slice) * _mipLayout.layer_size_bytes + _mipLayout.level_offset[level];
    }
    if (outPitch) *outPitch = _layout.pitch ? _layout.pitch : static_cast<uint32_t>(_bytesPerRow);
    return static_cast<uint64_t>(slice) * _bytesPerRow * _height;
}

- (BOOL)needsCpuSync {
    return (_adapterKind == A830TextureAdapterCpuLinearStride ||
            _adapterKind == A830TextureAdapterCpuRgb2p) ? YES : NO;
}

- (BOOL)isGpuRotated {
    return (_adapterKind == A830TextureAdapterGpuRotate &&
            _rotation != 0u && _physBo.iova != 0ULL && _bo.iova != 0ULL) ? YES : NO;
}

- (BOOL)isGpuYuvToRgb {
    return (_adapterKind == A830TextureAdapterGpuYuvToRgb &&
            _physBo.iova != 0ULL && _bo.iova != 0ULL && _iosurface != nullptr) ? YES : NO;
}

- (void)dealloc {
    A830DirectMetalDevice *dev = _device;
    if (_heap && _heapSize) {
        [_heap a830ReleaseUsed:_heapSize];
        _heap = nil;
    }
    if (_physUsesCachedIOSurfaceBo && _physBo.handle != 0ULL) {
        if (dev) [dev a830ReleaseIOSurfaceBo:_physCachedIOSurfaceId handle:_physBo.handle];
        _physBo = A830BoAllocation{};
        _physUsesCachedIOSurfaceBo = NO;
    } else if (_physBo.handle != 0ULL) {
        a830FreeBo(_conn, _ctxHandle, _physBo);
        _physBo = A830BoAllocation{};
    }
    if (_usesCachedIOSurfaceBo && _bo.handle != 0ULL) {
        if (dev) [dev a830ReleaseIOSurfaceBo:_cachedIOSurfaceId handle:_bo.handle];
        _bo = A830BoAllocation{};
        _usesCachedIOSurfaceBo = NO;
    } else if (_ownsBo && _bo.handle != 0ULL) {
        if (dev && _bo.sizeBytes) {
            dev->_allocatedBytes.fetch_sub(_bo.sizeBytes, std::memory_order_relaxed);
        }
        const BOOL canPool = (dev != nil) &&
                             (_adapterKind == A830TextureAdapterGpuRotate ||
                              _adapterKind == A830TextureAdapterGpuYuvToRgb ||
                              (_adapterKind == A830TextureAdapterNone && !_iosurface && _bo.iova != 0ULL));
        if (canPool) {
            [dev a830ReleasePooledBo:_bo conn:_conn ctxHandle:_ctxHandle];
        } else {
            a830FreeBo(_conn, _ctxHandle, _bo);
        }
        _bo = A830BoAllocation{};
    }
    if (_lrzBo.handle != 0ULL) {
        if (dev) [dev a830ReleasePooledBo:_lrzBo conn:_conn ctxHandle:_ctxHandle];
        else a830FreeBo(_conn, _ctxHandle, _lrzBo);
        _lrzBo = A830BoAllocation{};
    }
    if (_iosurface) {
        CFRelease(_iosurface);
        _iosurface = nullptr;
    }
}

- (void)syncFromIOSurface {
    if (![self needsCpuSync] || !_iosurface || !_bo.cpuPtr) return;
    std::lock_guard<std::mutex> g(_syncLock);
    const uint32_t seed = IOSurfaceGetSeed(_iosurface);
    if (seed == _lastSeed) return;
    IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, nullptr);
    uint8_t *dst = reinterpret_cast<uint8_t *>(_bo.cpuPtr);
    if (_adapterKind == A830TextureAdapterCpuRgb2p) {
        const uint8_t *p0 = reinterpret_cast<const uint8_t *>(IOSurfaceGetBaseAddressOfPlane(_iosurface, 0));
        const uint8_t *p1 = reinterpret_cast<const uint8_t *>(IOSurfaceGetBaseAddressOfPlane(_iosurface, 1));
        const size_t bpr0 = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0);
        const size_t bpr1 = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1);
        const size_t w0   = IOSurfaceGetWidthOfPlane(_iosurface, 0);
        const size_t h0   = IOSurfaceGetHeightOfPlane(_iosurface, 0);
        const size_t cw   = std::min<size_t>(_width, w0);
        const size_t ch   = std::min<size_t>(_height, h0);
        if (_rgb2pFormat == 542u) {
            if (p0 && p1 && dst) {
                for (size_t y = 0; y < ch; ++y) {
                    const uint8_t *r0 = p0 + y * bpr0;
                    const uint8_t *r1 = p1 + y * bpr1;
                    uint8_t *d = dst + y * _bytesPerRow;
                    for (size_t x = 0; x < cw; ++x) {
                        d[4u * x + 0u] = r1[2u * x + 0u];
                        d[4u * x + 1u] = r0[x];
                        d[4u * x + 2u] = r1[2u * x + 1u];
                        d[4u * x + 3u] = 255u;
                    }
                }
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
            }
        } else if (_rgb2pFormat == 540u) {
            const size_t w1 = IOSurfaceGetWidthOfPlane(_iosurface, 1);
            const size_t h1 = IOSurfaceGetHeightOfPlane(_iosurface, 1);
            if (p0 && p1 && dst && w1 > 0 && h1 > 0) {
                for (size_t y = 0; y < ch; ++y) {
                    const uint8_t *r0 = p0 + y * bpr0;
                    const uint8_t *r1 = p1 + std::min<size_t>(y >> 1u, h1 - 1u) * bpr1;
                    uint8_t *d = dst + y * _bytesPerRow;
                    for (size_t x = 0; x < cw; ++x) {
                        const size_t cx = std::min<size_t>(x >> 1u, w1 - 1u);
                        d[4u * x + 0u] = r1[2u * cx + 0u];
                        d[4u * x + 1u] = r0[x];
                        d[4u * x + 2u] = r1[2u * cx + 1u];
                        d[4u * x + 3u] = 255u;
                    }
                }
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
            }
        } else if (_rgb2pFormat == 543u || _rgb2pFormat == 544u) {
            const size_t w1 = IOSurfaceGetWidthOfPlane(_iosurface, 1);
            const size_t h1 = IOSurfaceGetHeightOfPlane(_iosurface, 1);
            const size_t yShift = (_rgb2pFormat == 544u) ? 0u : 1u;
            if (p0 && p1 && dst && w1 > 0 && h1 > 0) {
                for (size_t y = 0; y < ch; ++y) {
                    const uint16_t *r0 = reinterpret_cast<const uint16_t *>(p0 + y * bpr0);
                    const uint16_t *r1 = reinterpret_cast<const uint16_t *>(p1 + std::min<size_t>(y >> yShift, h1 - 1u) * bpr1);
                    uint16_t *d = reinterpret_cast<uint16_t *>(dst + y * _bytesPerRow);
                    for (size_t x = 0; x < cw; ++x) {
                        const size_t cx = std::min<size_t>(x >> 1u, w1 - 1u);
                        d[4u * x + 0u] = r1[2u * cx + 1u];
                        d[4u * x + 1u] = r0[x];
                        d[4u * x + 2u] = r1[2u * cx + 0u];
                        d[4u * x + 3u] = 65535u;
                    }
                }
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
            }
        }
    } else if (_adapterKind == A830TextureAdapterCpuLinearStride) {
        const size_t pcnt = IOSurfaceGetPlaneCount(_iosurface);
        const uint8_t *src = reinterpret_cast<const uint8_t *>(
            (pcnt > _iosurfacePlane) ? IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane)
                                     : IOSurfaceGetBaseAddress(_iosurface));
        if (!src && _rawPlaneOffset > 0ULL) {
            const uint8_t *base = reinterpret_cast<const uint8_t *>(IOSurfaceGetBaseAddress(_iosurface));
            if (base) src = base + _rawPlaneOffset;
        }
        const size_t bpr0 = ((pcnt > _iosurfacePlane) ? IOSurfaceGetBytesPerRowOfPlane(_iosurface, _iosurfacePlane) : 0u) ?: _rawIosurfaceBpr;
        const size_t sh0  = (pcnt > _iosurfacePlane) ? IOSurfaceGetHeightOfPlane(_iosurface, _iosurfacePlane) : 0u;
        const size_t h0   = sh0 ? std::min<size_t>(_height, sh0) : _height;
        if (src && dst && bpr0 > 0u) {
            const size_t copyRow = std::min<size_t>(bpr0, _bytesPerRow);
            for (size_t y = 0; y < h0; ++y) {
                std::memcpy(dst + y * _bytesPerRow, src + y * bpr0, copyRow);
            }
        }
        if (_plane1Offset > 0ULL && _plane1BytesPerRow > 0u && _plane1Height > 0u && pcnt >= 2u) {
            const uint8_t *p1 = reinterpret_cast<const uint8_t *>(IOSurfaceGetBaseAddressOfPlane(_iosurface, 1));
            const size_t bpr1 = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1) ?: _rawPlane1Bpr;
            const size_t sh1  = IOSurfaceGetHeightOfPlane(_iosurface, 1);
            const size_t h1   = sh1 ? std::min<size_t>(_plane1Height, sh1) : _plane1Height;
            if (p1 && dst && bpr1 > 0u) {
                uint8_t *dst1 = dst + _plane1Offset;
                const size_t copyRow1 = std::min<size_t>(bpr1, _plane1BytesPerRow);
                for (size_t y = 0; y < h1; ++y) {
                    std::memcpy(dst1 + y * _plane1BytesPerRow, p1 + y * bpr1, copyRow1);
                }
            }
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, nullptr);
    _lastSeed = seed;
    _gpuDirty = NO;
}

- (void)syncToIOSurface {
    if (![self needsCpuSync] || !_iosurface || !_bo.cpuPtr) return;
    std::lock_guard<std::mutex> g(_syncLock);
    IOSurfaceLock(_iosurface, 0, nullptr);
    const uint8_t *src = reinterpret_cast<const uint8_t *>(_bo.cpuPtr);
    if (_adapterKind == A830TextureAdapterCpuRgb2p) {
        uint8_t *p0 = reinterpret_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(_iosurface, 0));
        uint8_t *p1 = reinterpret_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(_iosurface, 1));
        const size_t bpr0 = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 0);
        const size_t bpr1 = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1);
        const size_t cw   = std::min<size_t>(_width, IOSurfaceGetWidthOfPlane(_iosurface, 0));
        const size_t ch   = std::min<size_t>(_height, IOSurfaceGetHeightOfPlane(_iosurface, 0));
        if (_rgb2pFormat == 542u) {
            if (p0 && p1 && src) {
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                for (size_t y = 0; y < ch; ++y) {
                    uint8_t *r0 = p0 + y * bpr0;
                    uint8_t *r1 = p1 + y * bpr1;
                    const uint8_t *s = src + y * _bytesPerRow;
                    for (size_t x = 0; x < cw; ++x) {
                        r1[2u * x + 0u] = s[4u * x + 0u];
                        r0[x]           = s[4u * x + 1u];
                        r1[2u * x + 1u] = s[4u * x + 2u];
                    }
                }
            }
        } else if (_rgb2pFormat == 540u) {
            const size_t w1 = IOSurfaceGetWidthOfPlane(_iosurface, 1);
            const size_t h1 = IOSurfaceGetHeightOfPlane(_iosurface, 1);
            if (p0 && p1 && src && w1 > 0 && h1 > 0) {
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                for (size_t y = 0; y < ch; ++y) {
                    uint8_t *r0 = p0 + y * bpr0;
                    const uint8_t *s = src + y * _bytesPerRow;
                    for (size_t x = 0; x < cw; ++x) r0[x] = s[4u * x + 1u];
                    if ((y & 1u) == 0u && (y >> 1u) < h1) {
                        uint8_t *r1 = p1 + (y >> 1u) * bpr1;
                        for (size_t x = 0; x < cw && (x >> 1u) < w1; x += 2u) {
                            r1[2u * (x >> 1u) + 0u] = s[4u * x + 0u];
                            r1[2u * (x >> 1u) + 1u] = s[4u * x + 2u];
                        }
                    }
                }
            }
        } else if (_rgb2pFormat == 543u || _rgb2pFormat == 544u) {
            const size_t w1 = IOSurfaceGetWidthOfPlane(_iosurface, 1);
            const size_t h1 = IOSurfaceGetHeightOfPlane(_iosurface, 1);
            const size_t yShift = (_rgb2pFormat == 544u) ? 0u : 1u;
            if (p0 && p1 && src && w1 > 0 && h1 > 0) {
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                for (size_t y = 0; y < ch; ++y) {
                    uint16_t *r0 = reinterpret_cast<uint16_t *>(p0 + y * bpr0);
                    const uint16_t *s = reinterpret_cast<const uint16_t *>(src + y * _bytesPerRow);
                    for (size_t x = 0; x < cw; ++x) r0[x] = s[4u * x + 1u];
                    if ((yShift == 0u || (y & 1u) == 0u) && (y >> yShift) < h1) {
                        uint16_t *r1 = reinterpret_cast<uint16_t *>(p1 + (y >> yShift) * bpr1);
                        for (size_t x = 0; x < cw && (x >> 1u) < w1; x += 2u) {
                            r1[2u * (x >> 1u) + 0u] = s[4u * x + 2u];
                            r1[2u * (x >> 1u) + 1u] = s[4u * x + 0u];
                        }
                    }
                }
            }
        }
    } else if (_adapterKind == A830TextureAdapterCpuLinearStride) {
        const size_t pcnt = IOSurfaceGetPlaneCount(_iosurface);
        uint8_t *dst = reinterpret_cast<uint8_t *>(
            (pcnt > _iosurfacePlane) ? IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane)
                                     : IOSurfaceGetBaseAddress(_iosurface));
        if (!dst && _rawPlaneOffset > 0ULL) {
            uint8_t *base = reinterpret_cast<uint8_t *>(IOSurfaceGetBaseAddress(_iosurface));
            if (base) dst = base + _rawPlaneOffset;
        }
        const size_t bpr0 = ((pcnt > _iosurfacePlane) ? IOSurfaceGetBytesPerRowOfPlane(_iosurface, _iosurfacePlane) : 0u) ?: _rawIosurfaceBpr;
        const size_t sh0  = (pcnt > _iosurfacePlane) ? IOSurfaceGetHeightOfPlane(_iosurface, _iosurfacePlane) : 0u;
        const size_t h0   = sh0 ? std::min<size_t>(_height, sh0) : _height;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (src && dst && bpr0 > 0u) {
            const size_t copyRow = std::min<size_t>(bpr0, _bytesPerRow);
            for (size_t y = 0; y < h0; ++y) {
                std::memcpy(dst + y * bpr0, src + y * _bytesPerRow, copyRow);
            }
        }
        if (src && _plane1Offset > 0ULL && _plane1BytesPerRow > 0u && _plane1Height > 0u && pcnt >= 2u) {
            uint8_t *p1 = reinterpret_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(_iosurface, 1));
            const size_t bpr1 = IOSurfaceGetBytesPerRowOfPlane(_iosurface, 1) ?: _rawPlane1Bpr;
            const size_t sh1  = IOSurfaceGetHeightOfPlane(_iosurface, 1);
            const size_t h1   = sh1 ? std::min<size_t>(_plane1Height, sh1) : _plane1Height;
            if (p1 && bpr1 > 0u) {
                const uint8_t *src1 = src + _plane1Offset;
                const size_t copyRow1 = std::min<size_t>(bpr1, _plane1BytesPerRow);
                for (size_t y = 0; y < h1; ++y) {
                    std::memcpy(p1 + y * bpr1, src1 + y * _plane1BytesPerRow, copyRow1);
                }
            }
        }
    }
    IOSurfaceUnlock(_iosurface, 0, nullptr);
    _lastSeed = IOSurfaceGetSeed(_iosurface);
    _gpuDirty = NO;
}

- (void)emitGpuRotateLoadOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb {
    if (![self isGpuRotated] || !cb) return;
    // QuartzCore rotation N maps logical -> physical by N*90 deg CW (1=90CW, 2=180, 3=270CW).
    // Load (physical -> logical) applies the inverse rotation: 1<->3, 2<->2.
    const uint32_t invRot = (_rotation == 1u) ? 3u : (_rotation == 3u) ? 1u : static_cast<uint32_t>(_rotation);
    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(cb);
    if (a830_blit_emit_tex_copy_rot(
            &ops, _physBo.iova, _bo.iova,
            0u, 0u, static_cast<uint32_t>(_physWidth), static_cast<uint32_t>(_physHeight),
            0u, 0u, static_cast<uint32_t>(_width), static_cast<uint32_t>(_height),
            static_cast<uint32_t>(_physWidth), static_cast<uint32_t>(_physHeight),
            static_cast<uint32_t>(_physBytesPerRow), static_cast<uint32_t>(_bytesPerRow),
            _nmPixelFormat, _nmPixelFormat,
            A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR,
            invRot) != A830_EMIT_OK) {
        [cb markEncodingError:MTLCommandBufferErrorInternal
                       detail:@"A830DirectMetal GPU rotateLoad blit failed"];
        return;
    }
    if (a830_blit_emit_dirty_rt_barrier(&ops, 0u, 1u) != A830_EMIT_OK) {
        [cb markEncodingError:MTLCommandBufferErrorInternal
                       detail:@"A830DirectMetal GPU rotateLoad barrier failed"];
        return;
    }
    [cb retainResourceIfNeeded:self];
}

- (void)emitGpuRotateStoreOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb {
    if (![self isGpuRotated] || !cb) return;
    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(cb);
    if (a830_blit_emit_dirty_rt_barrier(&ops, 0u, 1u) != A830_EMIT_OK) {
        [cb markEncodingError:MTLCommandBufferErrorInternal
                       detail:@"A830DirectMetal GPU rotateStore barrier failed"];
        return;
    }
    if (a830_blit_emit_tex_copy_rot(
            &ops, _bo.iova, _physBo.iova,
            0u, 0u, static_cast<uint32_t>(_width), static_cast<uint32_t>(_height),
            0u, 0u, static_cast<uint32_t>(_physWidth), static_cast<uint32_t>(_physHeight),
            static_cast<uint32_t>(_width), static_cast<uint32_t>(_height),
            static_cast<uint32_t>(_bytesPerRow), static_cast<uint32_t>(_physBytesPerRow),
            _nmPixelFormat, _nmPixelFormat,
            A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR,
            static_cast<uint32_t>(_rotation)) != A830_EMIT_OK) {
        [cb markEncodingError:MTLCommandBufferErrorInternal
                       detail:@"A830DirectMetal GPU rotateStore blit failed"];
        return;
    }
    [cb markDirtyRtIova:_physBo.iova isDepth:NO];
    [cb retainResourceIfNeeded:self];
}

- (void)emitGpuYuvToRgbOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb {
    if (![self isGpuYuvToRgb] || !cb || !a830CmdBufQueue(cb) || !_iosurface) return;
    std::lock_guard<std::mutex> g(_syncLock);
    const uint32_t seed = IOSurfaceGetSeed(_iosurface);
    if (seed == _lastSeed) return;
    A830DirectMetalDevice *dev = _device;
    if (!dev || _width == 0 || _height == 0 || _rawIosurfaceBpr < 4u || _rawPlane1Bpr < 4u) return;

    const uint64_t yNeed  = _rawPlaneOffset + static_cast<uint64_t>(_rawIosurfaceBpr) * _height;
    const uint64_t uvH    = _plane1Height ? _plane1Height : ((_height + 1u) / 2u);
    const uint64_t uvNeed = _physPlane1Offset + static_cast<uint64_t>(_rawPlane1Bpr) * uvH;
    if (_physBo.sizeBytes != 0ULL && (yNeed > _physBo.sizeBytes || uvNeed > _physBo.sizeBytes)) {
        return;
    }

    a830::gen8::ComputePipelineHwDesc pdesc{};
    if (![dev a830GetYuvToRgbPipeline10Bit:_yuvIs10Bit outDesc:&pdesc]) return;

    float c3[4]{}, c4[4]{};
    a830::pm4::a830ComputeYuvColorMatrix(_yuvMatrix,
                                         _yuvFullRange ? true : false,
                                         _yuvIs10Bit ? true : false,
                                         c3, c4);
    const uint64_t srcYVa  = _physBo.iova + _rawPlaneOffset;
    const uint64_t srcUvVa = _physBo.iova + _physPlane1Offset;
    const uint64_t dstVa   = _bo.iova;
    const uint32_t w       = static_cast<uint32_t>(_width);
    const uint32_t h       = static_cast<uint32_t>(_height);
    const uint32_t uvMaxX  = (_yuvPlane1Width > 0u) ? static_cast<uint32_t>(_yuvPlane1Width - 1u)
                                                    : ((w > 1u) ? ((w - 1u) >> 1u) : 0u);
    const uint32_t uvMaxY  = (uvH > 0ULL) ? static_cast<uint32_t>(uvH - 1ULL)
                                          : ((h > 1u) ? ((h - 1u) >> 1u) : 0u);

    uint32_t pushConsts[20]{};
    pushConsts[0]  = static_cast<uint32_t>(srcYVa & 0xFFFFFFFFULL);
    pushConsts[1]  = static_cast<uint32_t>(srcYVa >> 32);
    pushConsts[2]  = static_cast<uint32_t>(srcUvVa & 0xFFFFFFFFULL);
    pushConsts[3]  = static_cast<uint32_t>(srcUvVa >> 32);
    pushConsts[4]  = static_cast<uint32_t>(dstVa & 0xFFFFFFFFULL);
    pushConsts[5]  = static_cast<uint32_t>(dstVa >> 32);
    pushConsts[6]  = w;
    pushConsts[7]  = h;
    pushConsts[8]  = static_cast<uint32_t>(_rawIosurfaceBpr);
    pushConsts[9]  = static_cast<uint32_t>(_rawPlane1Bpr);
    pushConsts[10] = static_cast<uint32_t>(_bytesPerRow);
    pushConsts[11] = (uvMaxX & 0xFFFFu) | ((uvMaxY & 0xFFFFu) << 16u);
    std::memcpy(&pushConsts[12], c3, sizeof(c3));
    std::memcpy(&pushConsts[16], c4, sizeof(c4));

    const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(cb);
    if (a830_direct_settle_sysmem_end(&ops) != A830_EMIT_OK) return;
    a830_pm4_stream_t *s = ops.ensure(ops.ctx, 128u);
    if (!s) return;
    a830::pm4::Pm4Writer wr(s->words + s->word_count, s->word_capacity - s->word_count);
    a830::gen8::emitA830ComputeContextInit(wr);
    if (!a830::gen8::emitA830ComputePipeline(wr, pdesc)) return;
    if (!a830::gen8::emitA830ComputePushConstants(wr, 0u, pushConsts, 20u)) return;
    const uint32_t gx = (w + 15u) / 16u;
    const uint32_t gy = (h + 7u) / 8u;
    if (!a830::gen8::emitA830ComputeDispatch(wr, gx, gy, 1u, 16u, 8u, 1u)) return;
    a830::gen8::emitA830ComputeFlush(wr);
    if (wr.overflowed()) return;

    s->word_count += wr.dwordsWritten();
    *ops.in_compute_mode = 1u;
    *ops.uche_dirty = 1u;
    ops.commit(ops.ctx);
    [cb retainResourceIfNeeded:self];
    _lastSeed = seed;
}

- (void)syncIOSurfaceLayoutFromKernel:(const A830StatPage *)stat {
    if (!_iosurface || _adapterKind != A830TextureAdapterNone || !stat || !_device || !_conn || !_ctxHandle) {
        return;
    }
    const uint32_t curEpoch = __atomic_load_n(&stat->layout_epoch, __ATOMIC_ACQUIRE);
    if (curEpoch != 0u && _observedLayoutEpoch == curEpoch) {
        return;
    }
    A830ImportedSurfaceLayout fresh{};
    if (![_device a830RefreshIOSurfaceLayout:_iosurface conn:_conn ctxHandle:_ctxHandle outLayout:&fresh]) {
        return;
    }
    _observedLayoutEpoch = curEpoch;
    const bool kernelUbwc = a830_mod_is_ubwc5(fresh.modifier);
    if (kernelUbwc == _layout.ubwc) {
        return;
    }
    const uint32_t cpp = _layout.cpp ? _layout.cpp : 4u;
    if (kernelUbwc) {
        a830_surface_layout cand{};
        if (a830_compute_ubwc5_layout(static_cast<uint32_t>(_width),
                                      static_cast<uint32_t>(_height), cpp, &cand) &&
            cand.valid && (_bo.sizeBytes == 0ULL || _bo.sizeBytes >= cand.total_size)) {
            _layout        = cand;
            _bytesPerRow   = cand.pitch;
            _ubwcNeedsInit = NO;
            _layoutGen++;
        }
    } else {
        (void)a830_compute_linear_layout(static_cast<uint32_t>(_width),
                                         static_cast<uint32_t>(_height), cpp, _linearPitch, &_layout);
        _bytesPerRow   = _layout.pitch;
        _ubwcNeedsInit = NO;
        _layoutGen++;
    }
}

- (void)prepareIOSurfaceForWrite:(const A830StatPage *)stat
                   fullOverwrite:(BOOL)fullOverwrite
                      canPromote:(BOOL)canPromote {
    if (!_iosurface || _adapterKind != A830TextureAdapterNone) {
        return;
    }
    [self syncIOSurfaceLayoutFromKernel:stat];
    if (_layout.ubwc || !canPromote || !_iosurfaceUbwc5Eligible) {
        return;
    }
    // Zero-copy promotion to UBWC 5.0 when overwriting the full surface (never double-copy repack!).
    const uint32_t cpp = _layout.cpp ? _layout.cpp : 4u;
    a830_surface_layout cand{};
    if (a830_compute_ubwc5_layout(static_cast<uint32_t>(_width),
                                  static_cast<uint32_t>(_height), cpp, &cand) &&
        cand.valid && (_bo.sizeBytes == 0ULL || _bo.sizeBytes >= cand.total_size)) {
        _layout        = cand;
        _bytesPerRow   = cand.pitch;
        _ubwcNeedsInit = fullOverwrite ? NO : YES;
        _layoutGen++;
    }
}

- (void)ensureUbwcInitOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb
                        fullOverwrite:(BOOL)fullOverwrite {
    if (!_layout.ubwc || !_ubwcNeedsInit) {
        return;
    }
    _ubwcNeedsInit = NO;
    if (!fullOverwrite && cb && _bo.iova != 0ULL && _layout.valid) {
        static const float kZeroRgba[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        const uint16_t nmFmt = (_nmPixelFormat != A830_CB_FMT_NONE) ? _nmPixelFormat : A830_CB_FMT_BGRA8_UNORM;
        const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(cb);
        (void)a830_blit_emit_clear_2d(&ops, _bo.iova, _layout.width, _layout.height,
                                      _layout.pitch, nmFmt, A830_LAYOUT_UBWC_4, kZeroRgba);
    }
}

- (void)noteCpuLockLinear {
    if (!_layout.ubwc) return;
    const uint32_t cpp = _layout.cpp ? _layout.cpp : 4u;
    (void)a830_compute_linear_layout(static_cast<uint32_t>(_width),
                                     static_cast<uint32_t>(_height), cpp, _linearPitch, &_layout);
    _bytesPerRow   = _layout.pitch;
    _ubwcNeedsInit = NO;
    _layoutGen++;
}
@end
