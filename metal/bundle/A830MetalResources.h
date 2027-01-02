// SPDX-License-Identifier: MIT
// Resource, backing, texture layout, sampler, and depth-stencil interfaces & inline helpers.
#pragma once

#include <condition_variable>

#include "A830MetalTypes.h"
#include "a830_surface_layout.h"
#include "a830_format_table.hpp"
#include "a830_pm4/command_batch.h"
#include "a830_pm4/layout_a830.h"

@interface A830DirectMetalHeap : _MTLObjectWithLabel {
@public
    __weak A830DirectMetalDevice *_device;
    NSUInteger                    _size;
    MTLStorageMode                _storageMode;
    MTLCPUCacheMode               _cpuCacheMode;
    MTLHazardTrackingMode         _hazardTrackingMode;
    MTLHeapType                   _type;
    std::atomic<NSUInteger>       _used;
}
- (instancetype)initWithA830Device:(A830DirectMetalDevice *)dev descriptor:(MTLHeapDescriptor *)desc;
- (id<MTLDevice>)device;
- (NSUInteger)size;
- (NSUInteger)usedSize;
- (NSUInteger)currentAllocatedSize;
- (MTLStorageMode)storageMode;
- (MTLCPUCacheMode)cpuCacheMode;
- (MTLHazardTrackingMode)hazardTrackingMode;
- (MTLHeapType)type;
- (NSUInteger)protectionOptions;
- (MTLResourceOptions)resourceOptions;
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment;
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state;
- (void)a830ReleaseUsed:(NSUInteger)sz;
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset;
@end

struct A830SharedEventWaiter {
    uint64_t                      value;
    dispatch_queue_t              queue;
    MTLSharedEventNotificationBlock block;
};

@interface A830DirectMetalSharedEvent : _MTLObjectWithLabel {
@public
    A830DirectMetalDevice        *_device; // Strong: keeps event slot slab BO mapped for the event's lifetime
    std::atomic<uint64_t>         _signaledValue;
    std::mutex                    _waitLock;
    uint64_t                      _eventIova;
    uint64_t                     *_eventCpuPtr;
    uint32_t                      _eventSlotId;
    uint64_t                      _submittedGpuSignalValue;
    uintptr_t                     _submittedGpuSignalQueue; // canonicalPrimaryQueue identity only (never dereferenced)
    std::condition_variable       _waitCond;
    std::vector<A830SharedEventWaiter> _waiters;
}
- (instancetype)initWithA830Device:(A830DirectMetalDevice *)dev;
- (id<MTLDevice>)device;
- (uint64_t)signaledValue;
- (void)setSignaledValue:(uint64_t)val;
- (void)a830AdvanceSignaledValue:(uint64_t)val;
- (void)a830NoteSubmittedGpuSignal:(uint64_t)val onPrimaryQueue:(uintptr_t)pqKey;
- (BOOL)a830CanGpuWaitOnPrimaryQueue:(uintptr_t)pqKey value:(uint64_t)val;
- (BOOL)a830WaitUntilReadyForValue:(uint64_t)val onPrimaryQueue:(uintptr_t)pqKey timeoutMs:(uint32_t)ms outUseGpuWait:(BOOL *)outUseGpuWait;
- (MTLSharedEventHandle *)newSharedEventHandle;
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block;
@end

@interface A830DirectMetalBuffer : _MTLResource {
@public
    __weak A830DirectMetalDevice *_device;
    io_connect_t                  _conn;
    uint32_t                      _ctxHandle;
    A830BoAllocation              _bo;
    NSUInteger                    _length;
    MTLResourceOptions            _options;
    IOSurfaceRef                  _iosurface;
    A830DirectMetalHeap          *_heap;
    NSUInteger                    _heapOffset;
    NSUInteger                    _heapSize;
    int                           _responsibleProcess;
    void                         *_userptrDeallocPtr;
    void                        (^_callerDeallocator)(void *, NSUInteger);
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options;
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                      zeroInit:(BOOL)zeroInit;
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                 noCopyPointer:(void *)pointer
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                   deallocator:(void (^)(void *, NSUInteger))deallocator;
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                     iosurface:(IOSurfaceRef)surface;
- (uint64_t)a830Iova;
- (void *)contents;
- (NSUInteger)length;
- (uint64_t)gpuAddress;
- (NSUInteger)allocatedSize;
- (id<MTLDevice>)device;
- (IOSurfaceRef)iosurface;
- (MTLStorageMode)storageMode;
- (MTLCPUCacheMode)cpuCacheMode;
- (MTLResourceOptions)resourceOptions;
- (MTLHazardTrackingMode)hazardTrackingMode;
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state;
- (void)didModifyRange:(NSRange)range;
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range;
- (void)removeAllDebugMarkers;
- (id<MTLHeap>)heap;
- (NSUInteger)heapOffset;
- (BOOL)isAliasable;
- (void)makeAliasable;
- (BOOL)doesAliasResource:(id<MTLResource>)resource;
- (BOOL)doesAliasAnyResources:(const id<MTLResource> *)resources count:(NSUInteger)count;
- (BOOL)doesAliasAllResources:(const id<MTLResource> *)resources count:(NSUInteger)count;
- (BOOL)isComplete;
- (void)waitUntilComplete;
- (BOOL)isPurgeable;
- (NSUInteger)protectionOptions;
- (MTLResourceOptions)unfilteredResourceOptions;
- (int)responsibleProcess;
- (void)setResponsibleProcess:(int)pid;
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow;
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage;
@end

@interface A830TextureBacking : NSObject {
@public
    __weak A830DirectMetalDevice *_device;
    io_connect_t                  _conn;
    uint32_t                      _ctxHandle;
    a830_surface_layout           _layout;                // Single hardware truth: tile_mode + ubwc + pitch/offsets
    uint32_t                      _linearPitch;           // Physical linear stride (for IOSurface UBWC5 <-> LINEAR)
    uint32_t                      _layoutGen;             // Bumped when _layout changes (invalidates baked TPL1 desc)
    uint32_t                      _observedLayoutEpoch;   // Last observed A830StatPage::layout_epoch
    BOOL                          _ubwcNeedsInit;         // 1-bit guard for pooled Private / promoted UBWC5 first partial write
    BOOL                          _iosurfaceUbwc5Eligible;// Eligible for zero-copy UBWC5 promotion on full Clear/overwrite
    A830TextureAdapterKind        _adapterKind;
    // Physical backing memory (logical/renderable GPU BO + optional heap/buffer/IOSurface/LRZ):
    A830BoAllocation              _bo;
    BOOL                          _ownsBo;
    BOOL                          _usesCachedIOSurfaceBo;
    uint32_t                      _cachedIOSurfaceId;
    A830DirectMetalBuffer        *_parentBuffer;
    A830DirectMetalHeap          *_heap;
    NSUInteger                    _heapOffset;
    NSUInteger                    _heapSize;
    A830BoAllocation              _lrzBo;
    IOSurfaceRef                  _iosurface;
    NSUInteger                    _iosurfacePlane;
    uint64_t                      _plane1Offset;
    uint32_t                      _plane1BytesPerRow;
    // Base physical geometry & layout descriptors:
    NSUInteger                    _width;
    NSUInteger                    _height;
    NSUInteger                    _depth;
    NSUInteger                    _mipmapLevelCount;
    NSUInteger                    _sampleCount;
    NSUInteger                    _arrayLength;
    NSUInteger                    _bytesPerRow;
    BOOL                          _hasMipLayout;
    A830LinearMipLayout         _mipLayout;
    // CpuLinearStride (1-plane or 2-plane) / CpuRgb2p adapter state:
    NSUInteger                    _rawIosurfaceBpr;
    NSUInteger                    _rawPlane1Bpr;
    NSUInteger                    _plane1Height;
    uint64_t                      _rawPlaneOffset;
    uint32_t                      _rgb2pFormat;
    uint32_t                      _lastSeed;
    BOOL                          _gpuDirty;
    std::mutex                    _syncLock;
    // GpuRotate / GpuYuvToRgb adapter state (logical RGB _bo <-> physical IOSurface _physBo):
    NSUInteger                    _rotation; // 0=none, 1=90CW, 2=180, 3=270CW (QuartzCore)
    uint16_t                      _nmPixelFormat;
    A830BoAllocation              _physBo;
    BOOL                          _physUsesCachedIOSurfaceBo;
    uint32_t                      _physCachedIOSurfaceId;
    NSUInteger                    _physWidth;
    NSUInteger                    _physHeight;
    NSUInteger                    _physBytesPerRow;
    uint64_t                      _physPlane1Offset;
    NSUInteger                    _yuvPlane1Width;
    BOOL                          _yuvIs10Bit;
    BOOL                          _yuvFullRange;
    uint32_t                      _yuvMatrix;
}
- (uint16_t)effectiveNmLayout;
- (uint64_t)offsetForLevel:(NSUInteger)level slice:(NSUInteger)slice outPitch:(uint32_t *)outPitch;
- (BOOL)needsCpuSync;
- (BOOL)isGpuRotated;
- (BOOL)isGpuYuvToRgb;
- (void)syncFromIOSurface;
- (void)syncToIOSurface;
- (void)emitGpuRotateLoadOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb;
- (void)emitGpuRotateStoreOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb;
- (void)emitGpuYuvToRgbOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb;
- (void)syncIOSurfaceLayoutFromKernel:(const A830StatPage *)stat;
- (void)prepareIOSurfaceForWrite:(const A830StatPage *)stat
                   fullOverwrite:(BOOL)fullOverwrite
                      canPromote:(BOOL)canPromote;
- (void)ensureUbwcInitOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb
                        fullOverwrite:(BOOL)fullOverwrite;
- (void)noteCpuLockLinear;
@end

@interface A830DirectMetalTexture : _MTLResource {
@public
    A830TextureBacking           *_backing; // Mandatory non-nil physical storage owner
    A830DirectMetalTexture       *_parentTexture;
    NSUInteger                    _parentRelativeLevel;
    NSUInteger                    _parentRelativeSlice;
    NSUInteger                    _bufferOffset;
    MTLTextureType                _textureType;
    MTLPixelFormat                _pixelFormat;
    NSUInteger                    _width;
    NSUInteger                    _height;
    NSUInteger                    _depth;
    NSUInteger                    _mipmapLevelCount;
    NSUInteger                    _arrayLength;
    MTLTextureUsage               _usage;
    MTLResourceOptions            _options;
    BOOL                          _framebufferOnly;
    BOOL                          _isDrawable;
    uint16_t                      _nmPixelFormat;
    BOOL                          _hasSwizzle;
    MTLTextureSwizzleChannels     _swizzle;
    uint64_t                      _viewByteOffset;
    int                           _responsibleProcess;
    uint32_t                      _hwTexDesc[16];
    uint32_t                      _hwTexDescLayoutGen;
    BOOL                          _hwTexDescValid;
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                    descriptor:(MTLTextureDescriptor *)desc
                     iosurface:(IOSurfaceRef)surface
                         plane:(NSUInteger)plane;
- (instancetype)initWithBuffer:(A830DirectMetalBuffer *)buffer
                    descriptor:(MTLTextureDescriptor *)desc
                        offset:(NSUInteger)offset
                   bytesPerRow:(NSUInteger)bytesPerRow;
- (instancetype)initViewOfTexture:(A830DirectMetalTexture *)parent
                      pixelFormat:(MTLPixelFormat)fmt
                      textureType:(MTLTextureType)type
                           levels:(NSRange)levels
                           slices:(NSRange)slices
                          swizzle:(MTLTextureSwizzleChannels)swizzle;
- (uint64_t)a830BaseIova;
- (uint64_t)a830BaseSize;
- (void *)a830BaseCpuPtr;
- (uint32_t)a830BasePitch;
- (uint64_t)a830OffsetForLevel:(NSUInteger)level slice:(NSUInteger)slice outPitch:(uint32_t *)outPitch;
- (BOOL)a830NeedsCpuSync;
- (BOOL)a830IsGpuRotated;
- (uint64_t)a830ShaderReadIova;
- (void)a830PrepareGpuReadOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb;
- (void)a830PrepareWriteOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb
                          fullOverwrite:(BOOL)fullOverwrite
                             canPromote:(BOOL)canPromote
                             loadAction:(MTLLoadAction)loadAction;
- (void)a830NoteGpuWriteOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb;
- (uint16_t)a830EffectiveLayout;
- (A830EmitStatus)a830BakeTextureDescriptor;
- (BOOL)a830PackTextureDescriptor:(uint32_t[16])outDwords;
- (BOOL)a830PackStorageDescriptorForMipLevel:(NSUInteger)level outDwords:(uint32_t[16])outDwords;
- (id<MTLDevice>)device;
- (MTLTextureType)textureType;
- (MTLPixelFormat)pixelFormat;
- (NSUInteger)width;
- (NSUInteger)height;
- (NSUInteger)depth;
- (NSUInteger)mipmapLevelCount;
- (NSUInteger)sampleCount;
- (NSUInteger)arrayLength;
- (MTLTextureUsage)usage;
- (BOOL)isFramebufferOnly;
- (BOOL)allowGPUOptimizedContents;
- (IOSurfaceRef)iosurface;
- (NSUInteger)iosurfacePlane;
- (NSUInteger)allocatedSize;
- (MTLStorageMode)storageMode;
- (MTLCPUCacheMode)cpuCacheMode;
- (MTLResourceOptions)resourceOptions;
- (MTLHazardTrackingMode)hazardTrackingMode;
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state;
- (id<MTLTexture>)parentTexture;
- (NSUInteger)parentRelativeLevel;
- (NSUInteger)parentRelativeSlice;
- (id<MTLBuffer>)buffer;
- (NSUInteger)bufferOffset;
- (NSUInteger)bufferBytesPerRow;
- (MTLTextureSwizzleChannels)swizzle;
- (unsigned int)swizzleKey;
- (NSUInteger)numFaces;
- (id<MTLResource>)rootResource;
- (BOOL)isCompressed;
- (NSInteger)compressionFeedback;
- (NSInteger)compressionType;
- (BOOL)isSparse;
- (NSUInteger)firstMipmapInTail;
- (NSUInteger)tailSizeInBytes;
- (BOOL)isShareable;
- (BOOL)isDrawable;
- (BOOL)isComplete;
- (void)waitUntilComplete;
- (BOOL)isPurgeable;
- (NSUInteger)protectionOptions;
- (MTLResourceOptions)unfilteredResourceOptions;
- (NSUInteger)rotation;
- (MTLResourceID)gpuResourceID;
- (NSUInteger)gpuHandle;
- (int)responsibleProcess;
- (void)setResponsibleProcess:(int)pid;
- (BOOL)doesAliasResource:(id<MTLResource>)resource;
- (BOOL)doesAliasAnyResources:(const id<MTLResource> *)resources count:(NSUInteger)count;
- (BOOL)doesAliasAllResources:(const id<MTLResource> *)resources count:(NSUInteger)count;
- (id)newSharedTextureHandle;
- (id<MTLHeap>)heap;
- (NSUInteger)heapOffset;
- (BOOL)isAliasable;
- (void)makeAliasable;
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat;
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)textureType levels:(NSRange)levelRange slices:(NSRange)sliceRange;
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)textureType levels:(NSRange)levelRange slices:(NSRange)sliceRange swizzle:(MTLTextureSwizzleChannels)swizzle;
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage;
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow;
- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice;
- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level;
@end

@interface A830DirectMetalTextureLayout : NSObject {
@public
    uint32_t   _blkW, _blkH, _blkBytes;
    NSUInteger _width, _height, _depth, _levels, _slices, _size;
}
- (unsigned long long)size;
- (unsigned long long)alignment;
- (MTLSize)copyGranularity;
- (void)initializeTextureMemory:(void *)memory;
- (void)finalizeTextureMemory:(void *)memory;
- (void)a830CopyMem:(uint8_t *)mem linear:(uint8_t *)lin row:(NSUInteger)row img:(NSUInteger)img slice:(NSUInteger)slice level:(NSUInteger)level region:(MTLRegion)r toMem:(BOOL)toMem;
- (void)copyFromLinearBytes:(const void *)bytes linearOffset:(unsigned long long)offset linearBytesPerRow:(unsigned long long)row linearBytesPerImage:(unsigned long long)image toTextureMemory:(void *)memory textureSlice:(unsigned long long)slice textureLevel:(unsigned long long)level textureRegion:(MTLRegion)region;
- (void)copyFromTextureMemory:(const void *)memory textureSlice:(unsigned long long)slice textureLevel:(unsigned long long)level textureRegion:(MTLRegion)region toLinearBytes:(void *)bytes linearOffset:(unsigned long long)offset linearBytesPerRow:(unsigned long long)row linearBytesPerImage:(unsigned long long)image;
@end

@interface A830DirectMetalSampler : _MTLSamplerState {
@public
    __weak A830DirectMetalDevice *_device;
    A830SamplerDescParams       _params;
    uint32_t                      _hwDesc[16];
}
- (id<MTLDevice>)device;
@end

@interface A830DirectMetalDepthStencilState : _MTLDepthStencilState {
@public
    __weak A830DirectMetalDevice *_device;
    BOOL                          _readsDepth;
    BOOL                          _writesDepth;
    BOOL                          _readsStencil;
    BOOL                          _writesStencil;
    A830DepthStencilPayload         _payload;
}
- (id<MTLDevice>)device;
- (BOOL)readsDepth;
- (BOOL)writesDepth;
- (BOOL)readsStencil;
- (BOOL)writesStencil;
@end

// Cross-TU texture layout helper (defined in A830MetalTexture.mm).
A830_INTERNAL A830DirectMetalTextureLayout *a830CreateTextureLayout(MTLTextureDescriptor *desc);

// Zero-overhead inline accessors for highest-frequency backing/texture fields.
static inline A830TextureBacking *a830TexBacking(A830DirectMetalTexture *t) { return t->_backing; }
static inline NSUInteger a830TexWidth(A830DirectMetalTexture *t) { return t->_width; }
static inline NSUInteger a830TexHeight(A830DirectMetalTexture *t) { return t->_height; }
static inline A830BoAllocation &a830BackingBo(A830TextureBacking *bk) { return bk->_bo; }
static inline const a830_surface_layout &a830BackingLayout(A830TextureBacking *bk) { return bk->_layout; }
static inline IOSurfaceRef a830BackingIOSurface(A830TextureBacking *bk) { return bk->_iosurface; }
static inline uint16_t a830BackingEffectiveNmLayout(const A830TextureBacking *bk) {
    if (bk->_layout.ubwc) return A830_LAYOUT_UBWC_4;
    return (bk->_layout.tile_mode == A830_TILE_6_3) ? A830_LAYOUT_TILED_6_3 : A830_LAYOUT_LINEAR;
}
static inline bool a830BackingIsGpuRotated(const A830TextureBacking *bk) {
    return bk->_adapterKind == A830TextureAdapterGpuRotate &&
           bk->_rotation != 0u && bk->_physBo.iova != 0ULL && bk->_bo.iova != 0ULL;
}
static inline bool a830TexIsGpuRotated(const A830DirectMetalTexture *t) {
    return a830BackingIsGpuRotated(t->_backing);
}
static inline uint64_t a830TexBaseIova(const A830DirectMetalTexture *t) {
    const uint64_t base = t->_backing->_bo.iova;
    return base ? (base + t->_viewByteOffset) : 0ULL;
}
static inline uint64_t a830TexBaseSize(const A830DirectMetalTexture *t) {
    const uint64_t sz = t->_backing->_bo.sizeBytes;
    return (sz > t->_viewByteOffset) ? (sz - t->_viewByteOffset) : 0ULL;
}
static inline uint32_t a830TexBasePitch(const A830DirectMetalTexture *t) {
    const A830TextureBacking *bk = t->_backing;
    if (__builtin_expect(t->_parentRelativeLevel == 0u, 1)) {
        return static_cast<uint32_t>(bk->_bytesPerRow);
    }
    if (bk->_layout.tile_mode == A830_TILE_6_3) {
        return bk->_layout.pitch;
    }
    if (bk->_hasMipLayout && t->_parentRelativeLevel < bk->_mipLayout.mip_levels) {
        return bk->_mipLayout.level_pitch[t->_parentRelativeLevel];
    }
    return bk->_layout.pitch ? bk->_layout.pitch : static_cast<uint32_t>(bk->_bytesPerRow);
}
static inline uint16_t a830TexEffectiveLayout(const A830DirectMetalTexture *t) {
    const A830TextureBacking *bk = t->_backing;
    if (bk->_layout.ubwc && t->_mipmapLevelCount == 1 && t->_arrayLength == 1) return A830_LAYOUT_UBWC_4;
    if (bk->_layout.tile_mode == A830_TILE_6_3 && t->_mipmapLevelCount == 1) return A830_LAYOUT_TILED_6_3;
    return A830_LAYOUT_LINEAR;
}

// Hot-path inline texture format & layout helpers.
inline uint32_t pixelFormatBytesPerPixel(MTLPixelFormat fmt) {
    return a830::pm4::lookupA830Format(static_cast<uint32_t>(fmt)).bpp;
}

inline bool a830FormatBlock(MTLPixelFormat format, uint32_t *outW, uint32_t *outH, uint32_t *outBytes) {
    const a830::pm4::A830FormatDesc d = a830::pm4::lookupA830Format(static_cast<uint32_t>(format));
    if (outW)     *outW     = d.blockW;
    if (outH)     *outH     = d.blockH;
    if (outBytes) *outBytes = d.bpp;
    return d.known && ((d.caps & a830::pm4::A830_FMT_CAP_BUFFER_LINEAR) != 0u);
}

static inline NSUInteger a830LayoutExtent(NSUInteger n, NSUInteger lvl) {
    return (n >> lvl) ? (n >> lvl) : 1;
}
static inline NSUInteger a830LayoutRowBytes(const A830DirectMetalTextureLayout *l, NSUInteger lvl) {
    return ((a830LayoutExtent(l->_width, lvl) + l->_blkW - 1) / l->_blkW) * l->_blkBytes;
}
static inline NSUInteger a830LayoutImgBytes(const A830DirectMetalTextureLayout *l, NSUInteger lvl) {
    return a830LayoutRowBytes(l, lvl) * ((a830LayoutExtent(l->_height, lvl) + l->_blkH - 1) / l->_blkH);
}
static inline NSUInteger a830LayoutOffset(const A830DirectMetalTextureLayout *l, NSUInteger slice, NSUInteger lvl) {
    NSUInteger sliceBytes = 0, at = 0;
    for (NSUInteger k = 0; k < l->_levels; ++k) {
        const NSUInteger b = a830LayoutImgBytes(l, k) * a830LayoutExtent(l->_depth, k);
        sliceBytes += b;
        if (k < lvl) at += b;
    }
    return slice * sliceBytes + at;
}
