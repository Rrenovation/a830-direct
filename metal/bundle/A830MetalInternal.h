// SPDX-License-Identifier: MIT
// Shared internal Metal frontend declarations, ivars, and hot inline helpers.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <os/lock.h>
#include <sys/sysctl.h>
#include <malloc/malloc.h>
#include <os/log.h>
#include <dispatch/dispatch.h>
#include <unistd.h>

#include "a830_ring_abi.h"
#include "a830_surface_layout.h"
#include "pm4_a830.hpp"
#include "a830_gen8_regs.hpp"
#include "ib_arena.hpp"
#include "epoch_pool.hpp"
#include "a830_pm4_batch_builder.hpp"
#include "a830_pm4/descriptors_a830.h"
#include "a830_pm4/layout_a830.h"
#include "a830_iokit_loader.hpp"
#include "air_to_nir/air_to_nir_cabi.h"

#ifndef A830_INTERNAL
#define A830_INTERNAL __attribute__((visibility("hidden")))
#endif

using a830::iokit::io_object_t;
using a830::iokit::io_service_t;
using a830::iokit::io_connect_t;

#import "A830PrivateMetalSPI.h"

@class A830DirectMetalDevice;
@class A830DirectMetalHeap;
@class A830DirectMetalSharedEvent;
@class A830DirectMetalBuffer;
@class A830TextureBacking;
@class A830DirectMetalTexture;
@class A830DirectMetalTextureLayout;
@class A830DirectMetalSampler;
@class A830DirectMetalDepthStencilState;
@class A830DirectMetalComputePipeline;
@class A830DirectMetalRenderPipeline;
@class A830DirectMetalCommandQueue;
@class A830DirectMetalCommandBuffer;
@class A830DirectMetalComputeEncoder;
@class A830DirectMetalBlitEncoder;
@class A830DirectMetalRenderEncoder;

struct A830BoAllocation {
    uint64_t handle      = 0ULL;
    uint64_t iova        = 0ULL;
    uint64_t sizeBytes   = 0ULL;
    uint32_t cpuMapToken = 0u;
    uint32_t allocFlags  = 0u;
    void    *cpuPtr      = nullptr;
};

struct A830ImportedSurfaceLayout {
    uint32_t modifier    = A830_MOD_LINEAR;
    uint32_t pixelOffset = 0u;
    uint32_t pixelStride = 0u;
    uint32_t metaStride  = 0u;
};

struct A830CachedIoSurfEntryData {
    uint32_t                  surfId = 0u;
    uint64_t                  allocSize = 0ULL;
    IOSurfaceRef              surf = nullptr;
    A830BoAllocation          bo{};
    A830ImportedSurfaceLayout kernelLayout{};
    uint32_t                  observedLayoutEpoch = 0u;
    uint32_t                  liveRefs = 0u;
    uint64_t                  lastUseSeq = 0ULL;
};


struct A830VfdBindingSpec {
    uint32_t metalBufferIndex = 0u;
    uint32_t stride           = 0u;
    uint32_t stepFunction     = 0u; // 0 = per-vertex, 1 = per-instance
};

struct A830VfdAttrSpec {
    uint32_t bindingSlot  = 0u; // index into _vfdBindings
    uint32_t offset       = 0u;
    uint32_t nmFormat     = 0u;
    uint32_t dstRegid     = 0xFCu;
};

struct A830PrebakedInlineSampler {
    uint32_t descSlot = 0u;
    uint32_t hwDesc[16]{};
};

struct A830EpochOverflowEntry {
    uint64_t    fence;
    const void *cfRef;
};

namespace a830::runtime {
// Minimal submission result used by the Metal bundle.
struct CommitResult {
    bool     ok               = false;
    bool     rangDoorbell     = false;
    uint64_t fenceSeq         = 0ULL;
};
} // namespace a830::runtime

struct A830RecordedIb {
    uint64_t ib1Iova;
    uint32_t ib1Dwords;
    uint64_t ib2Iova;
    uint32_t ib2Dwords;
    uint32_t flags;
};

struct A830PendingEventSignal {
    A830DirectMetalSharedEvent *event;
    uint64_t                    value;
};

struct A830ProfCounters {
    std::atomic<uint64_t> passes{0};
    std::atomic<uint64_t> draws{0};
    std::atomic<uint64_t> batchBuildNs{0};
    std::atomic<uint64_t> pm4EmitNs{0};
    std::atomic<uint64_t> ibCopyNs{0};
    std::atomic<uint64_t> bindlessNs{0};
    std::atomic<uint64_t> commitNs{0};
    std::atomic<uint64_t> waitFenceNs{0};
    std::atomic<uint64_t> waitFenceCalls{0};
    std::atomic<uint64_t> ib1Dwords{0};
    std::atomic<uint64_t> ib2Dwords{0};
    std::atomic<uint64_t> segs{0};
    std::atomic<uint64_t> stagedUboHits{0};
    std::atomic<uint64_t> stagedUboMisses{0};
    std::atomic<uint64_t> commits{0};
    std::atomic<uint64_t> directWaitCompCalls{0};
    std::atomic<uint64_t> directWaitCompNs{0};
    std::atomic<uint64_t> directWaitSchedCalls{0};
    std::atomic<uint64_t> directWaitSchedNs{0};
    std::atomic<uint64_t> sliceWaitCalls{0};
    std::atomic<uint64_t> sliceWaitNs{0};
    std::atomic<uint64_t> tiled63Allocs{0};
    std::atomic<uint64_t> linearPrivateRtAllocs{0};
    std::atomic<uint64_t> hasSchedCb{0};
    std::atomic<uint64_t> hasCompCb{0};
    std::atomic<uint64_t> boPoolHits{0};
    std::atomic<uint64_t> boAllocCalls{0};
    std::atomic<uint64_t> boAllocNs{0};
    std::atomic<uint64_t> ibsSubmitted{0};
    std::atomic<uint64_t> pendWaitCalls{0};
    std::atomic<uint64_t> pendWaitNs{0};
    std::atomic<uint64_t> retainCalls{0};
    std::atomic<uint64_t> retainNs{0};
    std::atomic<uint64_t> reapNs{0};
    std::atomic<uint64_t> rpCount{0};
    std::atomic<uint64_t> rpInitNs{0};
    std::atomic<uint64_t> rpEndNs{0};
    std::atomic<uint64_t> setBytesCalls{0};
    std::atomic<uint64_t> setBytesNs{0};
    std::atomic<uint64_t> scratchLockCalls{0};
    std::atomic<uint64_t> drawPrepNs{0};
};

extern A830_INTERNAL A830ProfCounters gA830Prof;
A830_INTERNAL bool a830ProfEnabled(void);

#ifdef __cplusplus
extern "C++" {
#endif

// Cross-TU cold/diagnostic helpers (defined in A830MetalSupport.mm).
A830_INTERNAL NSString *a830SafeNSString(const char *s, NSString *fallback);
A830_INTERNAL void a830LogDiag(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Minimal error dedup + opt-in debug logging (default OFF: zero threads, zero file I/O on hot path).
enum A830DbgBit : uint32_t {
    A830_DBG_PASS    = 1u << 0,
    A830_DBG_LAYOUT  = 1u << 1,
    A830_DBG_BLIT    = 1u << 2,
    A830_DBG_COMPUTE = 1u << 3,
    A830_DBG_SHADER  = 1u << 4,
    A830_DBG_BO      = 1u << 5,
};
struct A830TraceFilter { uint32_t sid; uint32_t width; uint32_t height; bool active; };
extern A830_INTERNAL uint32_t gA830DbgMask;             // Plain zero-initialized BSS scalar (set once at init)
extern A830_INTERNAL A830TraceFilter gA830TraceFilter;  // Plain zero-initialized BSS struct
A830_INTERNAL void a830InitDebugConfig(void);
A830_INTERNAL void a830LogDiagOnce(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
A830_INTERNAL const uint32_t *a830NullTextureDesc(void);
A830_INTERNAL const uint32_t *a830DefaultSamplerDesc(void);
A830_INTERNAL void a830DebugDumpEmitFail(int status, const void *cfg, uint32_t cfgBytes,
                                         const void *cmds, uint32_t cmdCount,
                                         const void *payload, uint32_t payloadBytes);
inline bool a830DbgMatchFilter(uint32_t w, uint32_t h, uint32_t sid) {
    if (!gA830TraceFilter.active) return true; // Only reached when a specific A830_DBG_* bit is enabled.
    const bool sidMatch = (gA830TraceFilter.sid != 0u && gA830TraceFilter.sid == sid);
    const bool sizeMatch = (gA830TraceFilter.width != 0u && gA830TraceFilter.width == w &&
                            gA830TraceFilter.height == h);
    return sidMatch || sizeMatch;
}
A830_INTERNAL void a830ProfDumpAndReset(const char *tag);

// Low-level A830DirectService BO helpers (defined in A830MetalSupport.mm).
A830_INTERNAL bool a830AllocBo(io_connect_t conn, uint32_t ctxHandle, uint64_t sizeBytes, uint32_t flags, A830BoAllocation &out);
A830_INTERNAL bool a830ImportIOSurfaceBo(io_connect_t conn,
                                         uint32_t ctxHandle,
                                         IOSurfaceRef surf,
                                         uint32_t flags,
                                         A830BoAllocation &out,
                                         A830ImportedSurfaceLayout *outLayout = nullptr);
A830_INTERNAL bool a830ImportUserptrBo(io_connect_t conn,
                                       uint32_t ctxHandle,
                                       void *userPtr,
                                       uint64_t length,
                                       uint32_t flags,
                                       A830BoAllocation &out);
A830_INTERNAL void a830FreeBo(io_connect_t conn, uint32_t ctxHandle, A830BoAllocation &bo);

// Cross-TU texture layout helpers.
A830_INTERNAL A830DirectMetalTextureLayout *a830CreateTextureLayout(MTLTextureDescriptor *desc);

#ifdef __cplusplus
}
#endif

typedef NS_ENUM(uint8_t, A830TextureAdapterKind) {
    A830TextureAdapterNone            = 0,
    A830TextureAdapterCpuLinearStride = 1, // Generic 1-plane TPL1 64B alignment adapter
    A830TextureAdapterCpuRgb2p        = 2, // Apple 2-plane RGB+A (540/542/543/544)
    A830TextureAdapterGpuRotate       = 3, // Hardware A2D rotated resolve
    A830TextureAdapterGpuYuvToRgb     = 4, // Hardware GPU compute YCbCr (NV12/P010) -> RGB
};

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
    NmA830LinearMipLayout         _mipLayout;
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
- (void)emitGpuYuvToRgbOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb flushBatch:(BOOL)flushBatch;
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
- (void)a830BakeTextureDescriptor;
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
    NmA830SamplerDescParams       _params;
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
    NmDepthStencilPayload         _payload;
}
- (id<MTLDevice>)device;
- (BOOL)readsDepth;
- (BOOL)writesDepth;
- (BOOL)readsStencil;
- (BOOL)writesStencil;
@end

@interface A830DirectMetalComputePipeline : _MTLComputePipelineState {
@public
    __weak A830DirectMetalDevice *_device;
    io_connect_t                  _conn;
    uint32_t                      _ctxHandle;
    A830BoAllocation              _shaderBo;   // 128B-aligned Adreno 830v2 Gen8 ISA BO
    A830BoAllocation              _pm4Bo;      // Pre-baked SP_CS_* PM4 state block BO
    A830BoAllocation              _pvtBo;      // Optional spill/scratch BO if pvtmem_size > 0
    uint32_t                      _pm4Dwords;
    a830::gen8::ComputePipelineHwDesc _hwDesc;
    uint32_t                      _bufSlotMask;
    uint32_t                      _maxBufSlot;
    uint32_t                      _sharedBytes;
    uint32_t                      _imageblockDataSize;
    BOOL                          _usesVaTable;
    uint32_t                      _csNumWorkgroupsConstId;
    uint32_t                      _csWgSizeConstId;
    int32_t                       _constsUboIdx;
    uint32_t                      _constantDataOffset;
    uint32_t                      _constantDataSize;
    uint32_t                      _immConstOffsetVec4;
    std::vector<uint32_t>         _immWords;
    std::vector<NmAirBinding>     _bindings;
    std::vector<A830PrebakedInlineSampler> _prebakedSamplers;
    std::vector<uint32_t>         _dynTgIndices;
    uint32_t                      _maxDescSlot;
    BOOL                          _usesBindless;
    BOOL                          _usesSimdgroupMatrix;
    BOOL                          _cacheHit;
    NSString                     *_kernelName;
    NSUInteger                    _maxTotalThreadsPerThreadgroup; // Cold-path occupancy limit (<= 1024)
    uint32_t                      _maxWaves;                      // Computed hardware max waves per SP
}
- (id<MTLDevice>)device;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
- (NSUInteger)threadExecutionWidth;
- (NSUInteger)staticThreadgroupMemoryLength;
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims;
- (BOOL)supportIndirectCommandBuffers;
- (NSUInteger)uniqueIdentifier;
- (NSUInteger)resourceIndex;
@end

@interface A830DirectMetalRenderPipeline : _MTLRenderPipelineState {
@public
    __weak A830DirectMetalDevice *_device;
    io_connect_t                  _conn;
    uint32_t                      _ctxHandle;
    A830BoAllocation              _vsBo;
    A830BoAllocation              _fsBo;
    A830BoAllocation              _vsPvtBo;
    A830BoAllocation              _fsPvtBo;
    A830BoAllocation              _pm4Bo;
    uint64_t                      _sdsIova;
    uint32_t                      _sdsDwords;
    a830::pm4::PrebakedPsoHeader  _psoHeader;
    a830::pm4::NmRenderPipelineBundle _pipeBundle;
    NmAirVsFsLinkage              _linkage;
    std::vector<NmAirBinding>     _vsBindings;
    std::vector<NmAirBinding>     _fsBindings;
    std::vector<NmAirInlineSamplerInfo> _vsInlineSamplers;
    std::vector<NmAirInlineSamplerInfo> _fsInlineSamplers;
    std::vector<A830PrebakedInlineSampler> _vsPrebakedSamplers;
    std::vector<A830PrebakedInlineSampler> _fsPrebakedSamplers;
    std::vector<A830VfdBindingSpec>     _vfdBindings;
    std::vector<A830VfdAttrSpec>        _vfdAttrs;
    std::vector<uint32_t>         _vsImmWords;
    uint32_t                      _vsImmOffsetVec4;
    int32_t                       _vsConstsUboIdx;
    uint32_t                      _vsConstDataOffset;
    uint32_t                      _vsConstDataSize;
    std::vector<uint32_t>         _fsImmWords;
    uint32_t                      _fsImmOffsetVec4;
    int32_t                       _fsConstsUboIdx;
    uint32_t                      _fsConstDataOffset;
    uint32_t                      _fsConstDataSize;
    uint32_t                      _vsMaxDescSlot;
    uint32_t                      _fsMaxDescSlot;
    BOOL                          _vsHasBindless;
    BOOL                          _fsHasBindless;
    uint32_t                      _vsIr3Bytes;
    uint32_t                      _fsIr3Bytes;
    BOOL                          _hasRealShaders;
    BOOL                          _vsCacheHit;
    BOOL                          _fsCacheHit;
    NSString                     *_vsName;
    NSString                     *_fsName;
}
- (id<MTLDevice>)device;
- (NSUInteger)maxTotalThreadsPerThreadgroup;
- (BOOL)threadgroupSizeMatchesTileSize;
- (NSUInteger)imageblockSampleLength;
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims;
- (BOOL)supportIndirectCommandBuffers;
- (id)newVertexShaderDebugInfo;
- (id)newFragmentShaderDebugInfo;
- (NSUInteger)uniqueIdentifier;
- (NSUInteger)resourceIndex;
@end

@interface A830DirectMetalCommandQueue : _MTLCommandQueue {
@public
    A830DirectMetalDevice        *_device;
    io_connect_t                  _conn;       // Shared A830DirectUserClient from device
    uint32_t                      _ctxHandle;
    uint32_t                      _hwCtxId;
    uint32_t                      _asid;
    uint32_t                      _ringToken;
    uint32_t                      _hwTsToken;
    uint32_t                      _statToken;
    A830SubmitRing               *_ring;
    const A830HwTimestamps       *_hwTs;
    const A830StatPage           *_stat;
    A830BoAllocation              _ibArenaBo;  // Demand-scaled 4-slice fenced IB1 ring BO
    A830BoAllocation              _scratchBo;  // Demand-scaled 8-slice fenced staging ring BO
    uint64_t                      _ibArenaMaxBytes;
    uint64_t                      _scratchArenaMaxBytes;
    uint32_t                      _ibArenaPressure;
    uint32_t                      _scratchArenaPressure;
    BOOL                          _ibArenaGrowing;
    BOOL                          _scratchArenaGrowing;
    uint32_t                      _ibCursorDw;
    uint64_t                      _ibSliceFence[4];
    uint32_t                      _ibSliceActive[4];
    uint32_t                      _scratchCursor;
    uint64_t                      _scratchSliceFence[8];
    uint32_t                      _scratchSliceActive[8];
    std::atomic<uint64_t>         _nextFence;
    std::atomic<uint64_t>         _lastSubmittedFence;
    std::atomic<uint64_t>         _totalDoorbells;
    std::atomic<uint64_t>         _totalCommits;
    std::mutex                    _arenaLock;  // Per-queue IB/scratch arena lock (NEVER global!)
    std::mutex                    _submitRingLock; // Decoupled SPSC ring push lock
    std::mutex                    _retireLock;
    std::vector<const void *>     _reapScratch; // Reused reap batch buffer (protected by _retireLock)
    std::unique_ptr<a830::runtime::EpochReclaimPool<const void *, 8192u>> _epochPool;
    std::deque<A830EpochOverflowEntry> _epochOverflow;
    uint64_t                      _epochLastFence;
    std::mutex                    _batchPoolLock;
    std::vector<a830::pm4::A830Pm4BatchBuilder> _batchPool;
    std::vector<std::vector<const void *>>      _retVecPool;
    dispatch_queue_t              _fenceWaitQueue; // Private driver serial queue for GPU EOP waits (NEVER caller's queue!)
    dispatch_queue_t              _handlerQueue;   // Caller's setCompletionQueue: (or private serial); NEVER blocks on GPU!
    NSUInteger                    _gpuPriority;
    NSUInteger                    _backgroundGpuPriority;
    BOOL                          _ownsContext;
    A830DirectMetalCommandQueue  *_sharedTarget; // Shares process primary HW slot
    dispatch_queue_t              _deferredCommitQueue; // Per-queue serial deferred commit queue (never forwarded to _sharedTarget)
    std::atomic<uint32_t>         _deferredInFlight;
}
- (instancetype)initWithA830Device:(A830DirectMetalDevice *)dev
                        descriptor:(MTLCommandQueueDescriptor *)desc;
- (uint64_t)lastSubmittedFence;
- (A830DirectMetalCommandQueue *)canonicalPrimaryQueue;
- (void)retainResources:(NSArray *)resources untilFence:(uint64_t)fence;
- (void)deferRetainedPtrs:(std::vector<const void *> &)ptrs untilFence:(uint64_t)fence;
- (uint32_t)reapRetiredResources;
- (void)borrowBatch:(a830::pm4::A830Pm4BatchBuilder &)outBatch retVec:(std::vector<const void *> &)outRet;
- (void)returnBatch:(a830::pm4::A830Pm4BatchBuilder &)batch retVec:(std::vector<const void *> &)ret;
- (void)finishCommandBufferSlices:(A830DirectMetalCommandBuffer *)cb fence:(uint64_t)fence;
- (a830::runtime::IbSlice)allocIbSlice:(uint32_t)dwords forCmdBuf:(A830DirectMetalCommandBuffer *)cb;
- (a830::runtime::IbSlice)allocIbSlice:(uint32_t)dwords;
- (uint64_t)stageInlineBytes:(const void *)bytes length:(NSUInteger)length forCmdBuf:(A830DirectMetalCommandBuffer *)cb;
- (uint64_t)stageInlineBytes:(const void *)bytes length:(NSUInteger)length;
- (uint64_t)allocScratchSlab:(uint32_t)bytes outCpuPtr:(void **)outCpu;
- (uint64_t)allocScratchSlab:(uint32_t)bytes outCpuPtr:(void **)outCpu zeroInit:(BOOL)zeroInit forCmdBuf:(A830DirectMetalCommandBuffer *)cb;
- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags;
- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags
                           targetSurface:(uint32_t)targetSurfId
                             waitSurface:(uint32_t)waitSurfId;
- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags
                                surfaces:(const A830SlotSurfaces *)surfs;
- (void)waitForFenceSeq:(uint64_t)fenceSeq scheduledOnly:(BOOL)scheduledOnly;
- (id<MTLDevice>)device;
- (id<MTLCommandBuffer>)commandBuffer;
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences;
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor;
- (void)insertDebugCaptureBoundary;
- (BOOL)setGPUPriority:(NSUInteger)priority;
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset;
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority;
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset;
- (NSUInteger)getGPUPriority;
- (NSUInteger)getBackgroundGPUPriority;
- (void)setCompletionQueue:(dispatch_queue_t)queue;
- (uint32_t)a830GpuFreqMhz;
@end

@interface A830DirectMetalCommandBuffer : _MTLCommandBuffer {
@public
    A830DirectMetalCommandQueue   *_queue;
    a830::pm4::A830Pm4BatchBuilder _batch;
    std::vector<A830RecordedIb>    _ibs;
    std::vector<A830PendingEventSignal> _pendingWaits;
    std::vector<A830PendingEventSignal> _pendingSignals;
    NSMutableArray<id<MTLDrawable>> *_presentDrawables;
    NSMutableArray<MTLCommandBufferHandler> *_scheduledHandlers;
    NSMutableArray<MTLCommandBufferHandler> *_completedHandlers;
    os_unfair_lock                 _cbLock;
    MTLCommandBufferStatus         _status;
    NSError                       *_error;
    NSInteger                      _encodingErrorCode;   // Cold-path encoding failure (0 = none); never written to _status
    NSString                      *_encodingErrorDetail; // First encoding error detail for commit-time NSError
    uint64_t                       _submittedFence;
    uint64_t                       _commitNs;
    uint64_t                       _completeNs;
    BOOL                           _hasGpuBufferWrites;
    uint32_t                       _writeIOSurfaces[A830_SLOT_MAX_WRITE_SURFS];
    uint8_t                        _writeIOSurfaceLayout[A830_SLOT_MAX_WRITE_SURFS]; // 0=none, 1=UBWC5, 2=LINEAR
    uint8_t                        _writeIOSurfaceCount;
    struct A830OverflowWriteSurf {
        uint32_t sid;
        uint8_t layoutTag; // 0=none, 1=UBWC5, 2=LINEAR
    };
    std::vector<A830OverflowWriteSurf> _writeOverflowSurfs;
    size_t                         _batchFlushedCmdCount; // unflushed _batch records live at [_batchFlushedCmdCount, commandCount())
    uint32_t                       _readIOSurfaces[A830_SLOT_MAX_WAIT_SURFS];
    uint8_t                        _readIOSurfaceCount;
    BOOL                           _readIOSurfaceOverflow;
    BOOL                           _writeUbwc5;
    BOOL                           _writeLinear;
    uint8_t                        _scratchSliceMask;
    uint8_t                        _ibSliceMask;
    NSMutableArray<A830TextureBacking *> *_cpuWritebackBackings;
    NSUInteger                     _protectionOptions;
    BOOL                           _retainedReferences;
    // 64-slot open-addressing dirty-RT set with epoch tags (overflow at 48 distinct RTs).
    uint64_t                       _dirtyRtKeys[64];
    uint8_t                        _dirtyRtDepth[64];
    uint32_t                       _dirtyRtGen[64];
    uint32_t                       _dirtyRtEpoch;
    uint16_t                       _dirtyRtCount;
    bool                           _dirtyRtOverflow;
    bool                           _dirtyRtHasDepth;
    // Per-CB zero-ObjC resource retention filter (128-slot open-addressing + epoch) + deferred vector
    std::vector<const void *>      _retainedPtrs;
    void                          *_retFilterKeys[128];
    uint32_t                       _retFilterGen[128];
    uint32_t                       _retFilterEpoch;
    uint16_t                       _retFilterCount;
    // Per-CB lock-free bump scratch sub-allocator (shared across all 47+ render passes -> ~2 locks/CB!)
    uint64_t                       _localScratchIova;
    uint8_t                       *_localScratchCpu;
    uint32_t                       _localScratchRem;
    std::atomic<bool>              _owesSlot;
    std::atomic<bool>              _schedDispatched;
    std::atomic<bool>              _schedFinished;
    std::atomic<bool>              _compDispatched;
    std::atomic<bool>              _compFinished;
    std::atomic<bool>              _submitReady;
    std::mutex                     _submitLock;
    std::condition_variable        _submitCond;
}
- (instancetype)initWithA830Queue:(A830DirectMetalCommandQueue *)queue
               retainedReferences:(BOOL)retained;
- (BOOL)flushPendingBatch;
- (BOOL)flushBatchRange:(NSRange)range;
- (NSUInteger)batchFlushedCmdCount;
- (void)appendIb:(const A830RecordedIb &)ib;
- (void)retainResourceIfNeeded:(id)res;
- (void)noteWriteIOSurface:(IOSurfaceRef)surf;
- (void)noteWriteIOSurface:(IOSurfaceRef)surf trackLayout:(BOOL)trackLayout isUbwc5Now:(BOOL)isUbwc5Now;
- (void)noteReadIOSurface:(IOSurfaceRef)surf;
- (void)noteBackingCpuWriteback:(A830TextureBacking *)backing;
- (void)markEncodingError:(NSInteger)code detail:(NSString *)detail;
- (void)markDirtyRtIova:(uint64_t)iova isDepth:(BOOL)isDepth;
- (BOOL)isDirtyRtIova:(uint64_t)iova;
- (void)clearDirtyRts;
- (void)a830ReturnQueueSlot;
- (id<MTLDevice>)device;
- (id<MTLCommandQueue>)commandQueue;
- (MTLCommandBufferStatus)status;
- (NSError *)error;
- (BOOL)retainedReferences;
- (CFTimeInterval)kernelStartTime;
- (CFTimeInterval)kernelEndTime;
- (CFTimeInterval)GPUStartTime;
- (CFTimeInterval)GPUEndTime;
- (void)setResponsibleTaskIDs:(const unsigned int *)taskIDs count:(unsigned int)count;
- (void)setProtectionOptions:(NSUInteger)options;
- (NSUInteger)protectionOptions;
- (void)pushDebugGroup:(NSString *)string;
- (void)popDebugGroup;
- (id<MTLComputeCommandEncoder>)computeCommandEncoder;
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type;
- (id<MTLBlitCommandEncoder>)blitCommandEncoder;
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc;
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc;
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder;
- (id)accelerationStructureCommandEncoder;
- (void)presentDrawable:(id<MTLDrawable>)drawable;
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime;
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration;
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value;
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value;
- (void)addScheduledHandler:(MTLCommandBufferHandler)block;
- (void)addCompletedHandler:(MTLCommandBufferHandler)block;
- (void)enqueue;
- (void)commit;
- (void)commitWithDeadline:(NSUInteger)deadline;
- (void)commitAndHold;
- (void)commitWithOptions:(NSDictionary *)options;
- (void)addPurgedResource:(id<MTLResource>)resource;
- (void)addPurgedHeap:(id<MTLHeap>)heap;
- (void)a830FinishOnFenceThread:(dispatch_queue_t)handlerQ;
- (void)waitUntilScheduled;
- (void)waitUntilCompleted;
@end

@interface A830DirectMetalComputeEncoder : _MTLCommandEncoder {
@public
    A830DirectMetalCommandBuffer   *_cmdBuf;
    A830DirectMetalComputePipeline *_pipeline;
    a830::runtime::IbSlice          _ibSlice;
    a830::pm4::Pm4Writer            _writer;
    uint64_t                        _bufferBaseIovas[32];
    uint64_t                        _bufferBaseSizes[32];
    const uint8_t                  *_bufferBaseCpu[32];
    uint64_t                        _bufferIovas[32];
    uint64_t                        _bufferSizes[32];
    const uint8_t                  *_bufferCpu[32];
    A830DirectMetalTexture         *_csTextures[32];
    A830DirectMetalSampler         *_csSamplers[16];
    uint32_t                        _tgMemLengths[32];
    uint32_t                        _tgMemMask;
    uint32_t                        _imageblockSize[2];
    uint32_t                        _emittedSharedBytes;
    uint32_t                        _boundBufMask;
    uint32_t                        _dispatchCount;
    uint32_t                        _csTexWriteMask;
    BOOL                            _ctxInited;
    BOOL                            _pipeEmitted;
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
- (void)flushPendingBatch;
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

@interface A830DirectMetalRenderEncoder : _MTLCommandEncoder {
@public
    A830DirectMetalCommandBuffer      *_cmdBuf;
    A830DirectMetalRenderPipeline     *_pipeline;
    NmRenderPassBeginPayload           _rp;
    NmRenderPassAttachmentDesc         _sepStencil;
    BOOL                               _hasSepStencil;
    BOOL                               _hasRenderPass;
    uint32_t                           _rtWidth;
    uint32_t                           _rtHeight;
    NmViewportScissorPayload           _vpScissor;
    BOOL                               _vpDirty;
    BOOL                               _hasSubpassScissor;
    BOOL                               _pipeBound;
    BOOL                               _vsBindlessDirty;
    BOOL                               _fsBindlessDirty;
    BOOL                               _vfdDirty;
    BOOL                               _hasDraws;
    uint32_t                           _cullMode;
    BOOL                               _frontCw;
    float                              _depthBias;
    float                              _depthSlopeScale;
    float                              _depthBiasClamp;
    BOOL                               _depthClamp;
    BOOL                               _vpXformDisable;
    uint32_t                           _primitiveRestartMode; /* 0=Metal default, 1=explicit OFF, 2=explicit ON */
    BOOL                               _primitiveRestartHasCustomIndex;
    uint32_t                           _primitiveRestartCustomIndex;
    NmDepthStencilPayload              _dsPayload;
    BOOL                               _hasDsState;
    uint32_t                           _stencilRefFront;
    uint32_t                           _stencilRefBack;
    float                              _blendR;
    float                              _blendG;
    float                              _blendB;
    float                              _blendA;
    BOOL                               _hasBlendColor;
    uint64_t                           _vsBufBaseIovas[32];
    uint64_t                           _vsBufBaseSizes[32];
    const uint8_t                     *_vsBufBaseCpu[32];
    uint64_t                           _vsBufIovas[32];
    uint64_t                           _vsBufSizes[32];
    const uint8_t                     *_vsBufCpu[32];
    uint64_t                           _fsBufBaseIovas[32];
    uint64_t                           _fsBufBaseSizes[32];
    const uint8_t                     *_fsBufBaseCpu[32];
    uint64_t                           _fsBufIovas[32];
    uint64_t                           _fsBufSizes[32];
    const uint8_t                     *_fsBufCpu[32];
    A830DirectMetalTexture            *_vsTextures[32];
    A830DirectMetalTexture            *_fsTextures[32];
    A830DirectMetalSampler            *_vsSamplers[16];
    A830DirectMetalSampler            *_fsSamplers[16];
    // Misaligned-UBO staging cache (scratch bump allocator lives on _cmdBuf across all passes)
    struct {
        uint64_t origVa;
        uint64_t size;
        uint64_t stagedVa;
    }                                  _stagedUbos[16];
    uint32_t                           _stagedUboCount;
    size_t                             _beginPassCmdIdx;
    NmRenderPassAttachmentDesc         _rpResolveDescs[8];
    uint32_t                           _rpResolveCount;
    NmRenderPassBeginPayload           _savedSplitRp;
    NmRenderPassAttachmentDesc         _savedSplitSepStencil;
    uint32_t                           _dbgRt0Sid; // Cached color0 IOSurface ID for opt-in A830_DEBUG hook
    uint32_t                           _dbgDsSid;  // Cached depth/stencil IOSurface ID (zero objc boxing)
    BOOL                               _prePassBarrierInserted;
    uint64_t                           _ownRtIovas[8];
    BOOL                               _ownRtStore[8];
    uint32_t                           _ownRtCount;
    uint64_t                           _resolveRtIovas[8];
    uint32_t                           _resolveRtCount;
    uint64_t                           _stibWriteIovas[4];
    uint32_t                           _stibWriteCount;
    A830TextureBacking                *_rotStoreBackings[16];
    uint32_t                           _rotStoreCount;
    uint64_t                           _depthRtRootIova;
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
- (void)emitCullBiasClipState:(BOOL)applyBiasClip;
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
- (void)setMeshVisibleFunctionTable:(id)t atBufferIndex:(NSUInteger)i;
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
- (BOOL)beginSplitPassForExternalComputeIb;
- (void)finishSplitPassForExternalComputeIb;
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

// Hot-path inline C++ helpers (shared across translation units, zero indirect call).
inline uint64_t nowNs() {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (mach_absolute_time() * tb.numer) / tb.denom;
}

inline void attachProtocolIfPresent(Class cls, const char *protoName) {
    Protocol *p = objc_getProtocol(protoName);
    if (p && !class_conformsToProtocol(cls, p)) {
        class_addProtocol(cls, p);
    }
}

inline bool a830DebugQcEnabled() {
    static const bool sOn = (std::getenv("A830_DEBUG_QC") != nullptr);
    return sOn;
}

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

inline void a830RetainResourceFast(A830DirectMetalCommandBuffer *cb, id res) {
    if (!res || !cb) return;
    const uint64_t rt0 = a830ProfEnabled() ? nowNs() : 0ULL;
    const void *p = (__bridge const void *)res;
    const uintptr_t h = (reinterpret_cast<uintptr_t>(p) >> 4) * 0x9E3779B97F4A7C15ULL;
    uint32_t idx = static_cast<uint32_t>(h >> 57); // top 7 bits -> 0..127
    const uint32_t gen = cb->_retFilterEpoch;
    for (uint32_t probe = 0u; probe < 128u; ++probe, idx = (idx + 1u) & 127u) {
        if (cb->_retFilterGen[idx] != gen) {
            // Empty slot: insert unless load limit reached (overflow falls back to retaining directly).
            if (cb->_retFilterCount < 96u) {
                cb->_retFilterKeys[idx] = const_cast<void *>(p);
                cb->_retFilterGen[idx] = gen;
                cb->_retFilterCount++;
            }
            break;
        }
        if (cb->_retFilterKeys[idx] == p) {
            if (rt0) {
                gA830Prof.retainCalls.fetch_add(1ULL, std::memory_order_relaxed);
                gA830Prof.retainNs.fetch_add(nowNs() - rt0, std::memory_order_relaxed);
            }
            return; // Already retained in this CB epoch
        }
    }
    cb->_retainedPtrs.push_back(CFRetain((__bridge CFTypeRef)res));
    if (rt0) {
        gA830Prof.retainCalls.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.retainNs.fetch_add(nowNs() - rt0, std::memory_order_relaxed);
    }
}

inline uint64_t a830AllocCmdBufScratch(A830DirectMetalCommandBuffer *cb,
                                              uint32_t bytes,
                                              void **outCpu) {
    const uint32_t aligned = (bytes + 63u) & ~63u;
    if (aligned <= cb->_localScratchRem) {
        const uint64_t va = cb->_localScratchIova;
        if (outCpu) *outCpu = cb->_localScratchCpu;
        cb->_localScratchIova += aligned;
        cb->_localScratchCpu  += aligned;
        cb->_localScratchRem  -= aligned;
        return va;
    }
    const uint32_t minChunk = (cb->_queue && cb->_queue->_scratchBo.sizeBytes >= (16ULL << 20)) ? 262144u : 65536u;
    const uint32_t chunkSz = (aligned > minChunk) ? aligned : minChunk;
    void *chunkCpu = nullptr;
    const uint64_t chunkVa = [cb->_queue allocScratchSlab:chunkSz outCpuPtr:&chunkCpu zeroInit:NO forCmdBuf:cb];
    if (!chunkVa || !chunkCpu) {
        if (outCpu) *outCpu = nullptr;
        return 0ULL;
    }
    if (outCpu) *outCpu = chunkCpu;
    cb->_localScratchIova = chunkVa + aligned;
    cb->_localScratchCpu  = reinterpret_cast<uint8_t *>(chunkCpu) + aligned;
    cb->_localScratchRem  = chunkSz - aligned;
    return chunkVa;
}
