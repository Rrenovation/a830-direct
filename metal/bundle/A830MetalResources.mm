// SPDX-License-Identifier: MIT
// Heap, SharedEvent, Buffer, Sampler and DepthStencilState implementations.
#include "A830MetalDeviceClass.h"

@implementation A830DirectMetalHeap

+ (void)initialize {
    if (self == [A830DirectMetalHeap class]) {
        attachProtocolIfPresent(self, "MTLHeap");
        attachProtocolIfPresent(self, "MTLHeapSPI");
    }
}

- (instancetype)initWithA830Device:(A830DirectMetalDevice *)dev descriptor:(MTLHeapDescriptor *)desc {
    self = [super init];
    if (!self || !dev || !desc) return nil;
    _device             = dev;
    _size               = desc.size;
    _storageMode        = desc.storageMode;
    _cpuCacheMode       = desc.cpuCacheMode;
    _hazardTrackingMode = desc.hazardTrackingMode;
    _type               = desc.type;
    _used.store(0, std::memory_order_relaxed);
    return self;
}

- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
- (NSUInteger)size { return _size; }
- (NSUInteger)usedSize {
    const NSUInteger u = _used.load(std::memory_order_relaxed);
    return (u < _size) ? u : _size;
}
- (NSUInteger)currentAllocatedSize { return _size; }
- (MTLStorageMode)storageMode { return _storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _hazardTrackingMode; }
- (MTLHeapType)type { return _type; }
- (NSUInteger)protectionOptions { return 0; }
- (MTLResourceOptions)resourceOptions {
    return (static_cast<NSUInteger>(_cpuCacheMode) << MTLResourceCPUCacheModeShift) |
           (static_cast<NSUInteger>(_storageMode) << MTLResourceStorageModeShift) |
           (static_cast<NSUInteger>(_hazardTrackingMode) << MTLResourceHazardTrackingModeShift);
}
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment {
    const NSUInteger left = _size - [self usedSize];
    return (alignment > 1) ? (left & ~(alignment - 1)) : left;
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }

- (void)a830ReleaseUsed:(NSUInteger)sz {
    NSUInteger cur = _used.load(std::memory_order_relaxed);
    while (cur > 0 && !_used.compare_exchange_weak(cur, (cur > sz) ? (cur - sz) : 0, std::memory_order_relaxed)) {}
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return [self newBufferWithLength:length options:options offset:0];
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    A830DirectMetalDevice *dev = _device;
    if (!dev) return nil;
    id<MTLBuffer> res = [reinterpret_cast<id<MTLDevice>>(dev) newBufferWithLength:length options:options];
    if (res) {
        const NSUInteger sz = ((length ? length : 1u) + 255u) & ~NSUInteger(255u);
        A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(res);
        b->_heap = self;
        b->_heapOffset = offset;
        b->_heapSize = sz;
        _used.fetch_add(sz, std::memory_order_relaxed);
    }
    return res;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    return [self newTextureWithDescriptor:desc offset:0];
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset {
    A830DirectMetalDevice *dev = _device;
    if (!dev || !desc) return nil;
    id<MTLTexture> res = [reinterpret_cast<id<MTLDevice>>(dev) newTextureWithDescriptor:desc];
    if (res) {
        const MTLSizeAndAlign sa = [reinterpret_cast<id<MTLDevice>>(dev) heapTextureSizeAndAlignWithDescriptor:desc];
        A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(res);
        t->_backing->_heap = self;
        t->_backing->_heapOffset = offset;
        t->_backing->_heapSize = sa.size;
        _used.fetch_add(sa.size, std::memory_order_relaxed);
    }
    return res;
}

@end

@implementation A830DirectMetalSharedEvent

+ (void)initialize {
    if (self == [A830DirectMetalSharedEvent class]) {
        attachProtocolIfPresent(self, "MTLSharedEvent");
        attachProtocolIfPresent(self, "MTLEvent");
    }
}

- (instancetype)initWithA830Device:(A830DirectMetalDevice *)dev {
    self = [super init];
    if (!self) return nil;
    _device = dev;
    _signaledValue.store(0ULL, std::memory_order_relaxed);
    return self;
}

- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
- (uint64_t)signaledValue { return _signaledValue.load(std::memory_order_acquire); }
- (void)setSignaledValue:(uint64_t)val {
    uint64_t cur = _signaledValue.load(std::memory_order_relaxed);
    while (val > cur && !_signaledValue.compare_exchange_weak(cur, val, std::memory_order_release)) {}
}
- (MTLSharedEventHandle *)newSharedEventHandle { return nil; }
- (void)notifyListener:(MTLSharedEventListener *)listener
               atValue:(uint64_t)value
                 block:(MTLSharedEventNotificationBlock)block {
    if (!block) return;
    dispatch_queue_t q = (listener && listener.dispatchQueue) ? listener.dispatchQueue
                                                              : dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
    A830DirectMetalSharedEvent *strongSelf = self;
    dispatch_async(q, ^{
        const uint64_t startNs = nowNs();
        while (strongSelf->_signaledValue.load(std::memory_order_acquire) < value) {
            if ((nowNs() - startNs) > 5000000000ULL) break;
            sched_yield();
        }
        block(reinterpret_cast<id<MTLSharedEvent>>(strongSelf),
              strongSelf->_signaledValue.load(std::memory_order_acquire));
    });
}

@end

@implementation A830DirectMetalBuffer

+ (void)initialize {
    if (self == [A830DirectMetalBuffer class]) {
        attachProtocolIfPresent(self, "MTLBuffer");
        attachProtocolIfPresent(self, "MTLBufferSPI");
        attachProtocolIfPresent(self, "MTLResource");
        attachProtocolIfPresent(self, "MTLResourceSPI");
    }
}

- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options {
    return [self initWithDevice:dev conn:conn ctxHandle:ctxHandle length:length options:options zeroInit:YES];
}

- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                      zeroInit:(BOOL)zeroInit {
    self = [super init];
    if (!self) return nil;
    _device    = dev;
    _conn      = conn;
    _ctxHandle = ctxHandle;
    _length    = length;
    _options   = options;
    const uint32_t boFlags = A830_BO_CPU_MAP;
    const BOOL ok = dev
        ? [dev a830AcquirePooledBo:(length ? length : 4096ULL) flags:boFlags conn:conn ctxHandle:ctxHandle zeroInit:zeroInit outBo:&_bo]
        : a830AllocBo(conn, ctxHandle, length ? length : 4096ULL, boFlags, _bo);
    if (!ok) {
        return nil;
    }
    if (dev) dev->_allocatedBytes.fetch_add(_bo.sizeBytes, std::memory_order_relaxed);
    return self;
}

- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                     iosurface:(IOSurfaceRef)surface {
    self = [super init];
    if (!self) return nil;
    _device    = dev;
    _conn      = conn;
    _ctxHandle = ctxHandle;
    _iosurface = surface;
    if (_iosurface) CFRetain(_iosurface);
    _length    = surface ? IOSurfaceGetAllocSize(surface) : 0;
    if (!a830ImportIOSurfaceBo(conn, ctxHandle, surface, 0u, _bo)) {
        if (_iosurface) { CFRelease(_iosurface); _iosurface = nullptr; }
        return nil;
    }
    if (dev) dev->_allocatedBytes.fetch_add(_bo.sizeBytes, std::memory_order_relaxed);
    return self;
}

- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                 noCopyPointer:(void *)pointer
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options
                   deallocator:(void (^)(void *, NSUInteger))deallocator {
    self = [super init];
    if (!self) return nil;
    _device    = dev;
    _conn      = conn;
    _ctxHandle = ctxHandle;
    _length    = length;
    _options   = options;
    if (!a830ImportUserptrBo(conn, ctxHandle, pointer, static_cast<uint64_t>(length), 0u, _bo)) {
        return nil;
    }
    _userptrDeallocPtr = pointer;
    if (deallocator) _callerDeallocator = [deallocator copy];
    if (dev) dev->_allocatedBytes.fetch_add(_bo.sizeBytes, std::memory_order_relaxed);
    return self;
}

- (void)dealloc {
    A830DirectMetalDevice *dev = _device;
    void (^deallocBlock)(void *, NSUInteger) = _callerDeallocator;
    void *deallocPtr = _userptrDeallocPtr;
    _callerDeallocator = nil;
    _userptrDeallocPtr = nullptr;

    if (_heap && _heapSize) {
        [_heap a830ReleaseUsed:_heapSize];
        _heap = nil;
    }
    if (dev && _bo.sizeBytes) {
        dev->_allocatedBytes.fetch_sub(_bo.sizeBytes, std::memory_order_relaxed);
    }
    // Always release GPU SMMU mapping BEFORE invoking caller's deallocator (NativeMetal_SM8750 contract).
    if (dev && !_iosurface && !deallocPtr && _bo.handle != 0ULL) {
        [dev a830ReleasePooledBo:_bo conn:_conn ctxHandle:_ctxHandle];
    } else {
        a830FreeBo(_conn, _ctxHandle, _bo);
    }
    if (_iosurface) {
        CFRelease(_iosurface);
        _iosurface = nullptr;
    }
    if (deallocBlock && deallocPtr) {
        deallocBlock(deallocPtr, _length);
    }
}

- (uint64_t)a830Iova        { return _bo.iova; }
- (void *)contents          { return _bo.cpuPtr ? _bo.cpuPtr : (_iosurface ? IOSurfaceGetBaseAddress(_iosurface) : nullptr); }
- (NSUInteger)length        { return _length; }
- (uint64_t)gpuAddress      { return _bo.iova; }
- (NSUInteger)allocatedSize { return static_cast<NSUInteger>(_bo.sizeBytes); }
- (id<MTLDevice>)device     { return reinterpret_cast<id<MTLDevice>>(_device); }
- (IOSurfaceRef)iosurface   { return _iosurface; }
- (MTLStorageMode)storageMode { return static_cast<MTLStorageMode>((_options >> 4) & 0xF); }
- (MTLCPUCacheMode)cpuCacheMode { return static_cast<MTLCPUCacheMode>(_options & 0xF); }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (void)didModifyRange:(NSRange)range {
    (void)range;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers {}
- (id<MTLHeap>)heap { return reinterpret_cast<id<MTLHeap>>(_heap); }
- (NSUInteger)heapOffset { return _heapOffset; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (BOOL)doesAliasResource:(id<MTLResource>)resource { (void)resource; return NO; }
- (BOOL)doesAliasAnyResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (BOOL)doesAliasAllResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (BOOL)isComplete { return YES; }
- (void)waitUntilComplete {}
- (BOOL)isPurgeable { return NO; }
- (NSUInteger)protectionOptions { return 0; }
- (MTLResourceOptions)unfilteredResourceOptions { return [self resourceOptions]; }
- (int)responsibleProcess { return _responsibleProcess ? _responsibleProcess : getpid(); }
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow {
    return reinterpret_cast<id<MTLTexture>>([[A830DirectMetalTexture alloc] initWithBuffer:self
                                                                                descriptor:desc
                                                                                    offset:offset
                                                                               bytesPerRow:bytesPerRow]);
}
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                          offset:(NSUInteger)offset
                                     bytesPerRow:(NSUInteger)bytesPerRow
                                   bytesPerImage:(NSUInteger)bytesPerImage {
    (void)bytesPerImage;
    return [self newTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow];
}
@end

@implementation A830DirectMetalSampler
- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
@end

@implementation A830DirectMetalDepthStencilState
- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
- (BOOL)readsDepth      { return _readsDepth; }
- (BOOL)writesDepth     { return _writesDepth; }
- (BOOL)readsStencil    { return _readsStencil; }
- (BOOL)writesStencil   { return _writesStencil; }
@end
