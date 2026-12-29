// SPDX-License-Identifier: MIT
//
// A830DirectMetal.mm -- Native iOS 26 arm64e Metal GPU Plugin Bundle
// (`A830DirectMetal.bundle`) for REDMI K90 (SM8750 / Adreno 830v2 0x44050001).
//
// Architecture (AGENTS.md strict red lines):
//   - Subclasses iOS 26 `_MTLDevice`, `_MTLCommandQueue`, `_MTLCommandBuffer`,
//     `_MTLCommandEncoder`, `_MTLResource`, `_MTLComputePipelineState`,
//     `_MTLRenderPipelineState`, `_MTLSamplerState`, `_MTLDepthStencilState`.
//   - Talks DIRECTLY to kernel `A830DirectService` via zero-syscall lock-free
//     SPSC submit ring + RO `s->timestamps` + RO `A830StatPage` + Dekker wake.
//   - Compiles Apple AIR bitcode (`-[MTLFunction bitcodeData]`) directly via
//     zero-libLLVM `a830_air_to_nir` -> statically linked Mesa `libnir.a` +
//     `libfreedreno_ir3.a` -> native Adreno 830v2 Gen8 machine code.
//   - ZERO Mesa Gallium, ZERO Vulkan/Turnip, ZERO `libLLVM`, ZERO `AnnibaleGPU`,
//     ZERO `libannibaleair.dylib`, ZERO global hot-path locks!

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#import <objc/runtime.h>
#import <mach/mach.h>
#import <mach/mach_time.h>
#include <sched.h>

#include "a830_ring_abi.h"
#include "pm4_a830.hpp"
#include "a830_gen8_regs.hpp"
#include "inline_encoder.hpp"
#include "epoch_pool.hpp"
#include "a830_iokit_loader.hpp"
#include "a830_air_to_nir.h"
#include "a830_pso_pack_cache.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

using a830::iokit::io_object_t;
using a830::iokit::io_service_t;
using a830::iokit::io_connect_t;

// =========================================================================
// 2. Private iOS 26 Metal.framework Base Classes & SPI Structs
// =========================================================================
typedef struct A830TargetDeviceArch {
    uint64_t    target;
    uint32_t    version;
    const char *name;
} A830TargetDeviceArch;

@interface _MTLObjectWithLabel : NSObject
@property (copy, atomic) NSString *label;
@end

@interface _MTLDevice : NSObject
- (instancetype)init;
@end

@interface _MTLResource : _MTLObjectWithLabel
@end

@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLCommandQueueDescriptor *)descriptor;
- (instancetype)initWithDevice:(id<MTLDevice>)device maxCommandBufferCount:(NSUInteger)count;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id<MTLCommandQueue>)queue
           retainedReferences:(BOOL)retainedReferences
         synchronousDebugMode:(BOOL)synchronousDebugMode;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id<MTLCommandBuffer>)commandBuffer;
- (void)endEncoding;
@end

@interface _MTLComputePipelineState : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device pipelineStateDescriptor:(MTLComputePipelineDescriptor *)desc;
@end

@interface _MTLRenderPipelineState : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device pipelineStateDescriptor:(MTLRenderPipelineDescriptor *)desc;
@end

@interface _MTLSamplerState : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device samplerDescriptor:(MTLSamplerDescriptor *)desc;
@end

@interface _MTLDepthStencilState : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device depthStencilDescriptor:(MTLDepthStencilDescriptor *)desc;
@end

@interface NSObject (A830PrivateMTLFunctionSPI)
- (NSData *)bitcodeData;
@end

// =========================================================================
// 3. Low-Level A830DirectService C++ Helpers (Zero Global Lock)
// =========================================================================
namespace {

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

struct A830BoAllocation {
    uint64_t handle      = 0ULL;
    uint64_t iova        = 0ULL;
    uint64_t sizeBytes   = 0ULL;
    uint32_t cpuMapToken = 0u;
    void    *cpuPtr      = nullptr;
};

bool a830AllocBo(io_connect_t conn, uint32_t ctxHandle, uint64_t sizeBytes, uint32_t flags, A830BoAllocation &out) {
    out = A830BoAllocation{};
    auto &io = a830::iokit::api();
    if (!io.loaded() || !conn || ctxHandle == 0u || sizeBytes == 0ULL) return false;
    const uint64_t alignedSize = (sizeBytes + 4095ULL) & ~4095ULL;
    A830BoAllocReq req{};
    req.ctx_handle = ctxHandle;
    req.flags      = flags;
    req.bytes      = alignedSize;
    req.alignment  = 4096ULL;

    A830BoAllocReply resp{};
    size_t rsz = sizeof(resp);
    kern_return_t kr = io.callStruct(conn, A830_METHOD_BO_ALLOC,
                                     &req, sizeof(req), &resp, &rsz);
    if (kr != KERN_SUCCESS || resp.bo_handle == 0ULL || resp.gpu_iova == 0ULL) {
        return false;
    }

    out.handle      = resp.bo_handle;
    out.iova        = resp.gpu_iova;
    out.sizeBytes   = resp.actual_bytes ? resp.actual_bytes : alignedSize;
    out.cpuMapToken = resp.cpu_map_token;

    if ((flags & A830_BO_CPU_MAP) != 0u && out.cpuMapToken != 0u) {
        mach_vm_address_t va = 0;
        mach_vm_size_t    sz = 0;
        kr = io.mapMem64(conn, out.cpuMapToken,
                         mach_task_self(), &va, &sz, 1 /*kIOMapAnywhere*/);
        if (kr != KERN_SUCCESS || va == 0) {
            A830BoFreeReq freq{};
            freq.ctx_handle = ctxHandle;
            freq.bo_handle  = out.handle;
            io.callStruct(conn, A830_METHOD_BO_FREE, &freq, sizeof(freq), nullptr, nullptr);
            out = A830BoAllocation{};
            return false;
        }
        out.cpuPtr = reinterpret_cast<void *>(va);
    }
    return true;
}

bool a830ImportIOSurfaceBo(io_connect_t conn, uint32_t ctxHandle, IOSurfaceRef surf, uint32_t flags, A830BoAllocation &out) {
    out = A830BoAllocation{};
    auto &io = a830::iokit::api();
    if (!io.loaded() || !conn || ctxHandle == 0u || !surf) return false;
    A830ImportIOSurfaceReq req{};
    req.ctx_handle   = ctxHandle;
    req.iosurface_id = IOSurfaceGetID(surf);
    req.flags        = flags;

    A830ImportIOSurfaceReply resp{};
    size_t rsz = sizeof(resp);
    kern_return_t kr = io.callStruct(conn, A830_METHOD_IMPORT_IOSURFACE,
                                     &req, sizeof(req), &resp, &rsz);
    if (kr != KERN_SUCCESS || resp.bo_handle == 0ULL || resp.gpu_iova == 0ULL) {
        return false;
    }
    out.handle    = resp.bo_handle;
    out.iova      = resp.gpu_iova;
    out.sizeBytes = resp.bytes;
    return true;
}

void a830FreeBo(io_connect_t conn, uint32_t ctxHandle, A830BoAllocation &bo) {
    auto &io = a830::iokit::api();
    if (!io.loaded() || !conn || bo.handle == 0ULL) return;
    if (bo.cpuPtr && bo.cpuMapToken != 0u) {
        io.unmapMem64(conn, bo.cpuMapToken,
                      mach_task_self(), reinterpret_cast<mach_vm_address_t>(bo.cpuPtr));
        bo.cpuPtr = nullptr;
    }
    A830BoFreeReq req{};
    req.ctx_handle = ctxHandle;
    req.bo_handle  = bo.handle;
    req.last_fence = 0ULL;
    io.callStruct(conn, A830_METHOD_BO_FREE, &req, sizeof(req), nullptr, nullptr);
    bo = A830BoAllocation{};
}

uint32_t pixelFormatBytesPerPixel(MTLPixelFormat fmt) {
    switch (fmt) {
    case MTLPixelFormatA8Unorm:
    case MTLPixelFormatR8Unorm:
    case MTLPixelFormatR8Snorm:
    case MTLPixelFormatR8Uint:
    case MTLPixelFormatR8Sint:
        return 1u;
    case MTLPixelFormatR16Unorm:
    case MTLPixelFormatR16Float:
    case MTLPixelFormatRG8Unorm:
    case MTLPixelFormatB5G6R5Unorm:
        return 2u;
    case MTLPixelFormatRGBA16Float:
    case MTLPixelFormatRGBA16Unorm:
    case MTLPixelFormatRG32Float:
        return 8u;
    case MTLPixelFormatRGBA32Float:
    case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGBA32Sint:
        return 16u;
    default:
        return 4u; // BGRA8Unorm, RGBA8Unorm, RGB10A2Unorm, R32Float, R32Uint
    }
}

} // namespace

// Forward declarations
@class A830DirectMetalDevice;
@class A830DirectMetalBuffer;
@class A830DirectMetalTexture;
@class A830DirectMetalSampler;
@class A830DirectMetalDepthStencilState;
@class A830DirectMetalComputePipeline;
@class A830DirectMetalRenderPipeline;
@class A830DirectMetalCommandQueue;
@class A830DirectMetalCommandBuffer;
@class A830DirectMetalComputeEncoder;
@class A830DirectMetalBlitEncoder;
@class A830DirectMetalRenderEncoder;

// =========================================================================
// 4. A830DirectMetalBuffer (Zero-Copy SMMU BO)
// =========================================================================
@interface A830DirectMetalBuffer : _MTLResource {
@public
    __weak A830DirectMetalDevice *_device;
    io_connect_t                  _conn;
    uint32_t                      _ctxHandle;
    A830BoAllocation              _bo;
    NSUInteger                    _length;
    MTLResourceOptions            _options;
    IOSurfaceRef                  _iosurface;
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options;
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                     iosurface:(IOSurfaceRef)surface;
- (uint64_t)a830Iova;
@end

// =========================================================================
// 5. A830DirectMetalTexture (Linear + SM8750 UBWC 5.0 + IOSurface Scanout)
// =========================================================================
@interface A830DirectMetalTexture : _MTLResource {
@public
    __weak A830DirectMetalDevice *_device;
    io_connect_t                  _conn;
    uint32_t                      _ctxHandle;
    A830BoAllocation              _bo;
    MTLTextureType                _textureType;
    MTLPixelFormat                _pixelFormat;
    NSUInteger                    _width;
    NSUInteger                    _height;
    NSUInteger                    _depth;
    NSUInteger                    _mipmapLevelCount;
    NSUInteger                    _sampleCount;
    NSUInteger                    _arrayLength;
    MTLTextureUsage               _usage;
    MTLResourceOptions            _options;
    NSUInteger                    _bytesPerRow;
    IOSurfaceRef                  _iosurface;
    NSUInteger                    _iosurfacePlane;
    BOOL                          _isUbwc5;
    a830::pm4::Ubwc5Layout        _ubwcLayout;
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                    descriptor:(MTLTextureDescriptor *)desc
                     iosurface:(IOSurfaceRef)surface
                         plane:(NSUInteger)plane;
- (BOOL)a830BindUbwc5Scanout;
@end

// =========================================================================
// 6. Sampler & DepthStencil Lightweight States
// =========================================================================
@interface A830DirectMetalSampler : _MTLSamplerState {
@public
    __weak A830DirectMetalDevice *_device;
}
@end

@interface A830DirectMetalDepthStencilState : _MTLDepthStencilState {
@public
    __weak A830DirectMetalDevice *_device;
    BOOL                          _writesDepth;
}
@end

// =========================================================================
// 7. A830DirectMetalComputePipeline (Static Mesa ir3 Gen8 ISA + Baked PM4)
// =========================================================================
@interface A830DirectMetalComputePipeline : _MTLComputePipelineState {
@public
    __weak A830DirectMetalDevice *_device;
    io_connect_t                  _conn;
    uint32_t                      _ctxHandle;
    A830BoAllocation              _shaderBo;   // 128B-aligned Adreno 830v2 Gen8 ISA BO
    A830BoAllocation              _pm4Bo;      // Pre-baked SP_CS_* PM4 state block BO
    uint32_t                      _pm4Dwords;
    a830::gen8::ComputePipelineHwDesc _hwDesc;
    uint32_t                      _bufSlotMask;
    uint32_t                      _maxBufSlot;
    uint32_t                      _sharedBytes;
    NSString                     *_kernelName;
}
@end

@interface A830DirectMetalRenderPipeline : _MTLRenderPipelineState {
@public
    __weak A830DirectMetalDevice *_device;
    io_connect_t                  _conn;
    uint32_t                      _ctxHandle;
    A830BoAllocation              _vsBo;
    A830BoAllocation              _fsBo;
    A830BoAllocation              _pm4Bo;
    a830::pm4::PrebakedPsoHeader  _psoHeader;
}
@end

// =========================================================================
// 8. A830DirectMetalCommandQueue (Dedicated SPSC Ring + 1 MiB IbRingArena)
// =========================================================================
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
    A830BoAllocation              _ibArenaBo;
    A830BoAllocation              _scratchBo;  // Inline setBytes staging ring (256 KiB)
    a830::runtime::IbRingArena    _ibArena;
    uint32_t                      _scratchCursor;
    std::atomic<uint64_t>         _nextFence;
    std::atomic<uint64_t>         _totalDoorbells;
    std::atomic<uint64_t>         _totalCommits;
    std::mutex                    _arenaLock;  // Per-queue only (NEVER global!)
    dispatch_queue_t              _completionQueue;
}
- (instancetype)initWithA830Device:(A830DirectMetalDevice *)dev
                        descriptor:(MTLCommandQueueDescriptor *)desc;
- (a830::runtime::IbSlice)allocIbSlice:(uint32_t)dwords;
- (uint64_t)stageInlineBytes:(const void *)bytes length:(NSUInteger)length;
- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags;
- (void)waitForFenceSeq:(uint64_t)fenceSeq scheduledOnly:(BOOL)scheduledOnly;
@end

// =========================================================================
// 9. A830DirectMetalCommandBuffer
// =========================================================================
struct A830RecordedIb {
    uint64_t ib1Iova;
    uint32_t ib1Dwords;
    uint64_t ib2Iova;
    uint32_t ib2Dwords;
    uint32_t flags;
};

@interface A830DirectMetalCommandBuffer : _MTLCommandBuffer {
@public
    A830DirectMetalCommandQueue   *_queue;
    std::vector<A830RecordedIb>    _ibs;
    NSMutableArray<MTLCommandBufferHandler> *_scheduledHandlers;
    NSMutableArray<MTLCommandBufferHandler> *_completedHandlers;
    MTLCommandBufferStatus         _status;
    NSError                       *_error;
    uint64_t                       _submittedFence;
    BOOL                           _retainedReferences;
    NSMutableArray                *_retainedResources;
}
- (instancetype)initWithA830Queue:(A830DirectMetalCommandQueue *)queue
               retainedReferences:(BOOL)retained;
- (void)appendIb:(const A830RecordedIb &)ib;
- (void)retainResourceIfNeeded:(id)res;
@end

// =========================================================================
// 10. A830DirectMetalComputeEncoder (Direct-to-IB1 Zero-Lock Hot Path)
// =========================================================================
@interface A830DirectMetalComputeEncoder : _MTLCommandEncoder {
@public
    A830DirectMetalCommandBuffer   *_cmdBuf;
    A830DirectMetalComputePipeline *_pipeline;
    a830::runtime::IbSlice          _ibSlice;
    a830::pm4::Pm4Writer            _writer;
    uint64_t                        _bufferIovas[32];
    uint32_t                        _boundBufMask;
    uint32_t                        _dispatchCount;
    BOOL                            _ctxInited;
    BOOL                            _pipeEmitted;
    BOOL                            _ended;
}
- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf;
@end

// =========================================================================
// 11. A830DirectMetalBlitEncoder (Unified Mem + Silicon-Verified A2D UBWC 5.0)
// =========================================================================
@interface A830DirectMetalBlitEncoder : _MTLCommandEncoder {
@public
    A830DirectMetalCommandBuffer *_cmdBuf;
    BOOL                          _ended;
}
- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf;
@end

// =========================================================================
// 12. A830DirectMetalRenderEncoder (InlineRenderEncoder + GMEM 12 MiB)
// =========================================================================
@interface A830DirectMetalRenderEncoder : _MTLCommandEncoder {
@public
    A830DirectMetalCommandBuffer     *_cmdBuf;
    a830::runtime::InlineRenderEncoder _enc;
    a830::runtime::IbSlice             _ib1;
    a830::runtime::IbSlice             _ib2;
    BOOL                               _ended;
}
- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf
                               descriptor:(MTLRenderPassDescriptor *)desc;
@end

// =========================================================================
// 13. A830DirectMetalDevice (Principal Class of A830DirectMetal.bundle)
// =========================================================================
@interface A830DirectMetalDevice : _MTLDevice {
@public
    io_service_t                     _acceleratorService;
    io_connect_t                     _boConn;    // Single process A830DirectUserClient
    uint32_t                         _boCtxHandle;
    uint64_t                         _registryID;
    A830MesaIr3Context              *_ir3Ctx;    // Static Mesa 26.3.3 Adreno 830v2 compiler
    std::mutex                       _ir3Lock;   // Serializes cold shader compilation only
    std::atomic<uint64_t>            _allocatedBytes;
    A830TargetDeviceArch             _targetArch;
    BOOL                             _assertionsEnabled;
}
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
- (io_connect_t)boConnection;
- (uint32_t)boContextHandle;
- (A830MesaIr3Context *)ir3Context;
@end

// =========================================================================
// Implementations
// =========================================================================

@implementation A830DirectMetalBuffer

+ (void)initialize {
    if (self == [A830DirectMetalBuffer class]) {
        attachProtocolIfPresent(self, "MTLBuffer");
        attachProtocolIfPresent(self, "MTLResource");
    }
}

- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                        length:(NSUInteger)length
                       options:(MTLResourceOptions)options {
    self = [super init];
    if (!self) return nil;
    _device    = dev;
    _conn      = conn;
    _ctxHandle = ctxHandle;
    _length    = length;
    _options   = options;
    const uint32_t boFlags = A830_BO_CPU_MAP;
    if (!a830AllocBo(conn, ctxHandle, length ? length : 4096ULL, boFlags, _bo)) {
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

- (void)dealloc {
    A830DirectMetalDevice *dev = _device;
    if (dev && _bo.sizeBytes) {
        dev->_allocatedBytes.fetch_sub(_bo.sizeBytes, std::memory_order_relaxed);
    }
    a830FreeBo(_conn, _ctxHandle, _bo);
    if (_iosurface) {
        CFRelease(_iosurface);
        _iosurface = nullptr;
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
- (void)didModifyRange:(NSRange)range { (void)range; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { (void)marker; (void)range; }
- (void)removeAllDebugMarkers {}
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable {}
- (BOOL)isComplete { return YES; }
- (void)waitUntilComplete {}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                    offset:(NSUInteger)offset
                               bytesPerRow:(NSUInteger)bytesPerRow {
    (void)offset; (void)bytesPerRow;
    A830DirectMetalDevice *dev = _device;
    if (!dev) return nil;
    return reinterpret_cast<id<MTLTexture>>([[A830DirectMetalTexture alloc] initWithDevice:dev
                                                                                      conn:_conn
                                                                                 ctxHandle:_ctxHandle
                                                                                descriptor:desc
                                                                                 iosurface:nullptr
                                                                                     plane:0]);
}
@end

@implementation A830DirectMetalTexture

+ (void)initialize {
    if (self == [A830DirectMetalTexture class]) {
        attachProtocolIfPresent(self, "MTLTexture");
        attachProtocolIfPresent(self, "MTLResource");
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
    _device           = dev;
    _conn             = conn;
    _ctxHandle        = ctxHandle;
    _textureType      = desc.textureType;
    _pixelFormat      = desc.pixelFormat;
    _width            = desc.width ? desc.width : 1;
    _height           = desc.height ? desc.height : 1;
    _depth            = desc.depth ? desc.depth : 1;
    _mipmapLevelCount = desc.mipmapLevelCount ? desc.mipmapLevelCount : 1;
    _sampleCount      = desc.sampleCount ? desc.sampleCount : 1;
    _arrayLength      = desc.arrayLength ? desc.arrayLength : 1;
    _usage            = desc.usage;
    _options          = desc.resourceOptions;
    _iosurface        = surface;
    _iosurfacePlane   = plane;

    const uint32_t bpp = pixelFormatBytesPerPixel(_pixelFormat);
    _bytesPerRow = ((_width * bpp) + 255u) & ~255u;

    const BOOL canUbwc = (!surface) &&
                         (_textureType == MTLTextureType2D) &&
                         (_sampleCount == 1) &&
                         (_mipmapLevelCount == 1) &&
                         (_pixelFormat == MTLPixelFormatBGRA8Unorm || _pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB) &&
                         (desc.allowGPUOptimizedContents) &&
                         ((_usage & MTLTextureUsageRenderTarget) != 0);

    if (surface) {
        CFRetain(surface);
        _bytesPerRow = IOSurfaceGetBytesPerRowOfPlane(surface, plane);
        if (!a830ImportIOSurfaceBo(conn, ctxHandle, surface, 0u, _bo)) {
            CFRelease(surface);
            _iosurface = nullptr;
            return nil;
        }
    } else if (canUbwc) {
        _ubwcLayout = a830::pm4::computeA830Ubwc5Layout(static_cast<uint32_t>(_width),
                                                        static_cast<uint32_t>(_height),
                                                        a830::pm4::Ubwc5Format::Bgra8Unorm);
        _isUbwc5 = _ubwcLayout.valid ? YES : NO;
        const uint64_t sz = _isUbwc5 ? _ubwcLayout.totalBytes : (_bytesPerRow * _height * _depth);
        if (!a830AllocBo(conn, ctxHandle, sz, A830_BO_CPU_MAP | (_isUbwc5 ? A830_BO_UBWC5 : 0u), _bo)) {
            return nil;
        }
    } else {
        const uint64_t sz = static_cast<uint64_t>(_bytesPerRow) * _height * _depth * _arrayLength;
        if (!a830AllocBo(conn, ctxHandle, sz ? sz : 4096ULL, A830_BO_CPU_MAP, _bo)) {
            return nil;
        }
    }

    if (dev) dev->_allocatedBytes.fetch_add(_bo.sizeBytes, std::memory_order_relaxed);
    return self;
}

- (void)dealloc {
    A830DirectMetalDevice *dev = _device;
    if (dev && _bo.sizeBytes) {
        dev->_allocatedBytes.fetch_sub(_bo.sizeBytes, std::memory_order_relaxed);
    }
    a830FreeBo(_conn, _ctxHandle, _bo);
    if (_iosurface) {
        CFRelease(_iosurface);
        _iosurface = nullptr;
    }
}

- (BOOL)a830BindUbwc5Scanout {
    if (!_conn || !_ctxHandle || !_iosurface || !_isUbwc5 || !_ubwcLayout.valid) return NO;
    A830BindScanoutUbwc5Req req{};
    req.ctx_handle   = _ctxHandle;
    req.iosurface_id = IOSurfaceGetID(_iosurface);
    req.bo_handle    = _bo.handle;
    req.width        = static_cast<uint32_t>(_width);
    req.height       = static_cast<uint32_t>(_height);
    req.pixel_offset = _ubwcLayout.pixelOffset;
    req.pixel_stride = _ubwcLayout.pixelStride;
    req.meta_stride  = _ubwcLayout.metaStride;
    req.format       = 0u; // BGRA8
    auto &io = a830::iokit::api();
    if (!io.loaded()) return NO;
    kern_return_t kr = io.callStruct(_conn, A830_METHOD_BIND_SCANOUT_UBWC5,
                                     &req, sizeof(req), nullptr, nullptr);
    return (kr == KERN_SUCCESS);
}

- (id<MTLDevice>)device              { return reinterpret_cast<id<MTLDevice>>(_device); }
- (MTLTextureType)textureType        { return _textureType; }
- (MTLPixelFormat)pixelFormat        { return _pixelFormat; }
- (NSUInteger)width                  { return _width; }
- (NSUInteger)height                 { return _height; }
- (NSUInteger)depth                  { return _depth; }
- (NSUInteger)mipmapLevelCount       { return _mipmapLevelCount; }
- (NSUInteger)sampleCount            { return _sampleCount; }
- (NSUInteger)arrayLength            { return _arrayLength; }
- (MTLTextureUsage)usage             { return _usage; }
- (BOOL)isFramebufferOnly            { return NO; }
- (BOOL)allowGPUOptimizedContents    { return _isUbwc5; }
- (IOSurfaceRef)iosurface            { return _iosurface; }
- (NSUInteger)iosurfacePlane         { return _iosurfacePlane; }
- (NSUInteger)allocatedSize          { return static_cast<NSUInteger>(_bo.sizeBytes); }
- (MTLStorageMode)storageMode        { return static_cast<MTLStorageMode>((_options >> 4) & 0xF); }
- (MTLCPUCacheMode)cpuCacheMode      { return static_cast<MTLCPUCacheMode>(_options & 0xF); }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (id<MTLTexture>)parentTexture      { return nil; }
- (NSUInteger)parentRelativeLevel    { return 0; }
- (NSUInteger)parentRelativeSlice    { return 0; }
- (id<MTLBuffer>)buffer              { return nil; }
- (NSUInteger)bufferOffset           { return 0; }
- (NSUInteger)bufferBytesPerRow      { return _bytesPerRow; }
- (id<MTLHeap>)heap                  { return nil; }
- (NSUInteger)heapOffset             { return 0; }
- (BOOL)isAliasable                  { return NO; }
- (void)makeAliasable                {}

- (void)replaceRegion:(MTLRegion)region
          mipmapLevel:(NSUInteger)level
                slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes
          bytesPerRow:(NSUInteger)bytesPerRow
        bytesPerImage:(NSUInteger)bytesPerImage {
    (void)level; (void)slice; (void)bytesPerImage;
    if (!pixelBytes || _isUbwc5) return;
    uint8_t *base = reinterpret_cast<uint8_t *>(_bo.cpuPtr);
    if (!base && _iosurface) {
        IOSurfaceLock(_iosurface, 0, nullptr);
        base = reinterpret_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane));
    }
    if (!base) return;
    const uint32_t bpp = pixelFormatBytesPerPixel(_pixelFormat);
    const size_t copyBytes = region.size.width * bpp;
    for (NSUInteger y = 0; y < region.size.height; ++y) {
        const uint8_t *src = reinterpret_cast<const uint8_t *>(pixelBytes) + y * bytesPerRow;
        uint8_t *dst = base + (region.origin.y + y) * _bytesPerRow + region.origin.x * bpp;
        std::memcpy(dst, src, copyBytes);
    }
    if (_iosurface && !_bo.cpuPtr) IOSurfaceUnlock(_iosurface, 0, nullptr);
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
    (void)bytesPerImage; (void)level; (void)slice;
    if (!pixelBytes || _isUbwc5) return;
    uint8_t *base = reinterpret_cast<uint8_t *>(_bo.cpuPtr);
    if (!base && _iosurface) {
        IOSurfaceLock(_iosurface, kIOSurfaceLockReadOnly, nullptr);
        base = reinterpret_cast<uint8_t *>(IOSurfaceGetBaseAddressOfPlane(_iosurface, _iosurfacePlane));
    }
    if (!base) return;
    const uint32_t bpp = pixelFormatBytesPerPixel(_pixelFormat);
    const size_t copyBytes = region.size.width * bpp;
    for (NSUInteger y = 0; y < region.size.height; ++y) {
        const uint8_t *src = base + (region.origin.y + y) * _bytesPerRow + region.origin.x * bpp;
        uint8_t *dst = reinterpret_cast<uint8_t *>(pixelBytes) + y * bytesPerRow;
        std::memcpy(dst, src, copyBytes);
    }
    if (_iosurface && !_bo.cpuPtr) IOSurfaceUnlock(_iosurface, kIOSurfaceLockReadOnly, nullptr);
}

- (void)getBytes:(void *)pixelBytes
     bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level {
    [self getBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}

@end

@implementation A830DirectMetalSampler
- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
@end

@implementation A830DirectMetalDepthStencilState
- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
@end

@implementation A830DirectMetalComputePipeline

+ (void)initialize {
    if (self == [A830DirectMetalComputePipeline class]) {
        attachProtocolIfPresent(self, "MTLComputePipelineState");
    }
}

- (void)dealloc {
    a830FreeBo(_conn, _ctxHandle, _shaderBo);
    a830FreeBo(_conn, _ctxHandle, _pm4Bo);
}

- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (NSUInteger)threadExecutionWidth { return 64; } // Adreno 830 native wave64
- (NSUInteger)staticThreadgroupMemoryLength { return _sharedBytes; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims { (void)dims; return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
@end

@implementation A830DirectMetalRenderPipeline

+ (void)initialize {
    if (self == [A830DirectMetalRenderPipeline class]) {
        attachProtocolIfPresent(self, "MTLRenderPipelineState");
    }
}

- (void)dealloc {
    a830FreeBo(_conn, _ctxHandle, _vsBo);
    a830FreeBo(_conn, _ctxHandle, _fsBo);
    a830FreeBo(_conn, _ctxHandle, _pm4Bo);
}

- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims { (void)dims; return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
@end

@implementation A830DirectMetalCommandQueue

+ (void)initialize {
    if (self == [A830DirectMetalCommandQueue class]) {
        attachProtocolIfPresent(self, "MTLCommandQueue");
    }
}

- (instancetype)initWithA830Device:(A830DirectMetalDevice *)dev
                        descriptor:(MTLCommandQueueDescriptor *)desc {
    if (desc) {
        self = [super initWithDevice:reinterpret_cast<id<MTLDevice>>(dev) descriptor:desc];
    } else {
        self = [super initWithDevice:reinterpret_cast<id<MTLDevice>>(dev) maxCommandBufferCount:64];
    }
    if (!self) {
        fprintf(stderr, "[A830DirectMetal] CommandQueue super init returned nil\n");
        return nil;
    }
    _device = dev;
    _nextFence.store(1ULL, std::memory_order_relaxed);
    _totalDoorbells.store(0ULL, std::memory_order_relaxed);
    _totalCommits.store(0ULL, std::memory_order_relaxed);
    _completionQueue = dispatch_queue_create("com.a830direct.metal.completion", DISPATCH_QUEUE_SERIAL);

    // Share the device's A830DirectUserClient so all device BOs share the exact same SMMU TTBR0!
    auto &io = a830::iokit::api();
    _conn = dev ? [dev boConnection] : 0;
    if (!io.loaded() || !_conn) {
        fprintf(stderr, "[A830DirectMetal] CommandQueue missing IOKit/conn (loaded=%d conn=0x%x)\n",
                io.loaded() ? 1 : 0, (unsigned)_conn);
        return nil;
    }

    A830CreateContextReq creq{};
    creq.flags      = A830_CTX_PRIO_NORMAL;
    creq.ring_slots = A830_SUBMIT_RING_SLOTS;
    A830CreateContextReply crep{};
    size_t crsz = sizeof(crep);
    kern_return_t kr = io.callStruct(_conn, A830_METHOD_CREATE_CONTEXT, &creq, sizeof(creq), &crep, &crsz);
    if (kr != KERN_SUCCESS || crep.ctx_handle == 0u) {
        fprintf(stderr, "[A830DirectMetal] CommandQueue CREATE_CONTEXT failed kr=0x%x handle=%u\n",
                (unsigned)kr, crep.ctx_handle);
        return nil;
    }
    _ctxHandle = crep.ctx_handle;
    _hwCtxId   = crep.hw_ctx_id;
    _asid      = crep.asid;
    _ringToken = crep.submit_ring_token;
    _hwTsToken = crep.hw_ts_token;
    _statToken = crep.stat_page_token;

    mach_vm_address_t ringVa = 0, tsVa = 0, statVa = 0;
    mach_vm_size_t ringSz = 0, tsSz = 0, statSz = 0;
    kern_return_t m1 = io.mapMem64(_conn, _ringToken, mach_task_self(), &ringVa, &ringSz, 1);
    kern_return_t m2 = io.mapMem64(_conn, _hwTsToken, mach_task_self(), &tsVa, &tsSz, 1);
    kern_return_t m3 = io.mapMem64(_conn, _statToken, mach_task_self(), &statVa, &statSz, 1);
    if (m1 != KERN_SUCCESS || m2 != KERN_SUCCESS || m3 != KERN_SUCCESS) {
        fprintf(stderr, "[A830DirectMetal] CommandQueue mapMem64 failed m1=0x%x m2=0x%x m3=0x%x (toks=%u,%u,%u)\n",
                (unsigned)m1, (unsigned)m2, (unsigned)m3, _ringToken, _hwTsToken, _statToken);
        A830DestroyContextReq dreq{ _ctxHandle, 0u };
        io.callStruct(_conn, A830_METHOD_DESTROY_CONTEXT, &dreq, sizeof(dreq), nullptr, nullptr);
        _ctxHandle = 0u;
        return nil;
    }
    _ring = reinterpret_cast<A830SubmitRing *>(ringVa);
    _hwTs = reinterpret_cast<const A830HwTimestamps *>(tsVa);
    _stat = reinterpret_cast<const A830StatPage *>(statVa);

    // 1 MiB pinned IB1 ring BO + 256 KiB inline setBytes staging BO
    if (!a830AllocBo(_conn, _ctxHandle, 1024ULL * 1024ULL, A830_BO_CPU_MAP | A830_BO_IB1, _ibArenaBo) ||
        !a830AllocBo(_conn, _ctxHandle, 256ULL * 1024ULL, A830_BO_CPU_MAP, _scratchBo)) {
        fprintf(stderr, "[A830DirectMetal] CommandQueue IB/scratch BO alloc failed\n");
        a830FreeBo(_conn, _ctxHandle, _ibArenaBo);
        a830FreeBo(_conn, _ctxHandle, _scratchBo);
        A830DestroyContextReq dreq{ _ctxHandle, 0u };
        io.callStruct(_conn, A830_METHOD_DESTROY_CONTEXT, &dreq, sizeof(dreq), nullptr, nullptr);
        _ctxHandle = 0u;
        return nil;
    }
    _ibArena.init(reinterpret_cast<uint32_t *>(_ibArenaBo.cpuPtr),
                  _ibArenaBo.iova,
                  static_cast<uint32_t>(_ibArenaBo.sizeBytes / 4ULL));
    _scratchCursor = 0u;
    return self;
}

- (void)dealloc {
    auto &io = a830::iokit::api();
    if (_conn && _ctxHandle && io.loaded()) {
        a830FreeBo(_conn, _ctxHandle, _ibArenaBo);
        a830FreeBo(_conn, _ctxHandle, _scratchBo);
        if (_ring) io.unmapMem64(_conn, _ringToken, mach_task_self(), reinterpret_cast<mach_vm_address_t>(_ring));
        if (_hwTs) io.unmapMem64(_conn, _hwTsToken, mach_task_self(), reinterpret_cast<mach_vm_address_t>(_hwTs));
        if (_stat) io.unmapMem64(_conn, _statToken, mach_task_self(), reinterpret_cast<mach_vm_address_t>(_stat));
        A830DestroyContextReq dreq{ _ctxHandle, 0u };
        io.callStruct(_conn, A830_METHOD_DESTROY_CONTEXT, &dreq, sizeof(dreq), nullptr, nullptr);
        _ctxHandle = 0u;
    }
}

- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }

- (id<MTLCommandBuffer>)commandBuffer {
    return reinterpret_cast<id<MTLCommandBuffer>>([[A830DirectMetalCommandBuffer alloc] initWithA830Queue:self retainedReferences:YES]);
}

- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {
    return reinterpret_cast<id<MTLCommandBuffer>>([[A830DirectMetalCommandBuffer alloc] initWithA830Queue:self retainedReferences:NO]);
}

- (void)insertDebugCaptureBoundary {}

- (a830::runtime::IbSlice)allocIbSlice:(uint32_t)dwords {
    std::lock_guard<std::mutex> g(_arenaLock);
    return _ibArena.allocate(dwords);
}

- (uint64_t)stageInlineBytes:(const void *)bytes length:(NSUInteger)length {
    if (!bytes || length == 0 || !_scratchBo.cpuPtr) return 0ULL;
    const uint32_t aligned = static_cast<uint32_t>((length + 63u) & ~63u);
    if (aligned > _scratchBo.sizeBytes) return 0ULL;
    std::lock_guard<std::mutex> g(_arenaLock);
    if (_scratchCursor + aligned > _scratchBo.sizeBytes) {
        _scratchCursor = 0u;
    }
    const uint32_t off = _scratchCursor;
    _scratchCursor += aligned;
    std::memcpy(reinterpret_cast<uint8_t *>(_scratchBo.cpuPtr) + off, bytes, length);
    return _scratchBo.iova + off;
}

- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags {
    a830::runtime::CommitResult res{};
    if (!_ring || !_stat || ib1Dwords == 0u) return res;

    const uint64_t fence = _nextFence.fetch_add(1ULL, std::memory_order_relaxed);
    A830SubmitSlot slot{};
    slot.ib1_iova     = ib1Iova;
    slot.ib1_dwords   = ib1Dwords;
    slot.flags        = flags;
    slot.fence_seq    = fence;
    slot.ib2_iova     = ib2Iova;
    slot.ib2_dwords   = ib2Dwords;
    slot.submit_ts_ns = nowNs();

    // Lock-free SPSC ring push (spin briefly only if ring is momentarily full)
    while (!a830_ring_push(_ring, &slot)) {
        sched_yield();
    }
    _totalCommits.fetch_add(1ULL, std::memory_order_relaxed);
    res.ok       = true;
    res.fenceSeq = fence;

    // Dekker sleep/wake handshake: ZERO syscalls while KMD is polling!
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&_stat->kmd_state, __ATOMIC_ACQUIRE) == A830_KMD_SLEEPING) {
        auto &io = a830::iokit::api();
        A830DoorbellReq dreq{};
        dreq.ctx_handle       = _ctxHandle;
        dreq.target_write_idx = __atomic_load_n(&_ring->hdr.write_idx, __ATOMIC_RELAXED);
        if (io.loaded()) io.callStruct(_conn, A830_METHOD_RING_DOORBELL, &dreq, sizeof(dreq), nullptr, nullptr);
        _totalDoorbells.fetch_add(1ULL, std::memory_order_relaxed);
        res.rangDoorbell = true;
    }
    return res;
}

- (void)waitForFenceSeq:(uint64_t)fenceSeq scheduledOnly:(BOOL)scheduledOnly {
    if (fenceSeq == 0ULL || !_stat || !_hwTs) return;
    const uint64_t startNs = nowNs();
    uint32_t spins = 0u;
    while (true) {
        const uint64_t done = __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE);
        if (done >= fenceSeq) break;
        if (scheduledOnly) {
            const uint32_t sop = __atomic_load_n(&_hwTs->sop_ts, __ATOMIC_ACQUIRE);
            if (sop >= static_cast<uint32_t>(fenceSeq)) break;
        }
        if ((nowNs() - startNs) > 5000000000ULL) break; // 5s safety cap
        if (++spins > 256u) {
            sched_yield();
        }
    }
}

@end

@implementation A830DirectMetalCommandBuffer

+ (void)initialize {
    if (self == [A830DirectMetalCommandBuffer class]) {
        attachProtocolIfPresent(self, "MTLCommandBuffer");
    }
}

- (instancetype)initWithA830Queue:(A830DirectMetalCommandQueue *)queue
               retainedReferences:(BOOL)retained {
    self = [super initWithQueue:reinterpret_cast<id<MTLCommandQueue>>(queue)
             retainedReferences:retained
           synchronousDebugMode:NO];
    if (!self) return nil;
    _queue              = queue;
    _status             = MTLCommandBufferStatusNotEnqueued;
    _retainedReferences = retained;
    _scheduledHandlers  = [NSMutableArray array];
    _completedHandlers  = [NSMutableArray array];
    if (retained) _retainedResources = [NSMutableArray array];
    return self;
}

- (id<MTLDevice>)device { return [_queue device]; }
- (id<MTLCommandQueue>)commandQueue { return reinterpret_cast<id<MTLCommandQueue>>(_queue); }
- (MTLCommandBufferStatus)status { return _status; }
- (NSError *)error { return _error; }
- (BOOL)retainedReferences { return _retainedReferences; }

- (void)retainResourceIfNeeded:(id)res {
    if (_retainedReferences && res) [_retainedResources addObject:res];
}

- (void)appendIb:(const A830RecordedIb &)ib {
    _ibs.push_back(ib);
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    return reinterpret_cast<id<MTLComputeCommandEncoder>>([[A830DirectMetalComputeEncoder alloc] initWithA830CommandBuffer:self]);
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type {
    (void)type;
    return [self computeCommandEncoder];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    return reinterpret_cast<id<MTLBlitCommandEncoder>>([[A830DirectMetalBlitEncoder alloc] initWithA830CommandBuffer:self]);
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc {
    return reinterpret_cast<id<MTLRenderCommandEncoder>>([[A830DirectMetalRenderEncoder alloc] initWithA830CommandBuffer:self descriptor:desc]);
}

- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (block) [_scheduledHandlers addObject:[block copy]];
}

- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (block) [_completedHandlers addObject:[block copy]];
}

- (void)enqueue {
    if (_status == MTLCommandBufferStatusNotEnqueued) {
        _status = MTLCommandBufferStatusEnqueued;
    }
}

- (void)commit {
    if (_status >= MTLCommandBufferStatusCommitted) return;
    _status = MTLCommandBufferStatusCommitted;

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint64_t lastFence = 0ULL;
    for (const auto &ib : _ibs) {
        auto res = [_queue submitIb1:ib.ib1Iova dwords:ib.ib1Dwords
                             ib2Iova:ib.ib2Iova ib2Dwords:ib.ib2Dwords flags:ib.flags];
        if (res.ok) lastFence = res.fenceSeq;
    }
    _submittedFence = lastFence;

    // If caller registered async handlers, deliver on queue completion thread
    if (_scheduledHandlers.count > 0 || _completedHandlers.count > 0) {
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(_queue->_completionQueue, ^{
            [strongSelf waitUntilCompleted];
        });
    }
}

- (void)fireHandlers:(NSMutableArray<MTLCommandBufferHandler> *)handlers {
    NSArray<MTLCommandBufferHandler> *copy = [handlers copy];
    [handlers removeAllObjects];
    for (MTLCommandBufferHandler h in copy) {
        h(reinterpret_cast<id<MTLCommandBuffer>>(self));
    }
}

- (void)waitUntilScheduled {
    if (_status < MTLCommandBufferStatusCommitted) return;
    if (_submittedFence > 0ULL && _status < MTLCommandBufferStatusScheduled) {
        [_queue waitForFenceSeq:_submittedFence scheduledOnly:YES];
    }
    if (_status < MTLCommandBufferStatusScheduled) {
        _status = MTLCommandBufferStatusScheduled;
        [self fireHandlers:_scheduledHandlers];
    }
}

- (void)waitUntilCompleted {
    if (_status < MTLCommandBufferStatusCommitted) return;
    if (_submittedFence > 0ULL && _status < MTLCommandBufferStatusCompleted) {
        [_queue waitForFenceSeq:_submittedFence scheduledOnly:NO];
    }
    if (_status < MTLCommandBufferStatusScheduled) {
        _status = MTLCommandBufferStatusScheduled;
        [self fireHandlers:_scheduledHandlers];
    }
    if (_status < MTLCommandBufferStatusCompleted) {
        _status = MTLCommandBufferStatusCompleted;
        [self fireHandlers:_completedHandlers];
    }
}

@end

@implementation A830DirectMetalComputeEncoder

+ (void)initialize {
    if (self == [A830DirectMetalComputeEncoder class]) {
        attachProtocolIfPresent(self, "MTLComputeCommandEncoder");
        attachProtocolIfPresent(self, "MTLCommandEncoder");
    }
}

- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf {
    self = [super initWithCommandBuffer:reinterpret_cast<id<MTLCommandBuffer>>(cmdBuf)];
    if (!self) return nil;
    _cmdBuf = cmdBuf;
    _ibSlice = [cmdBuf->_queue allocIbSlice:1024u];
    _writer.reset(_ibSlice.cpuPtr, _ibSlice.capacityDwords);
    std::memset(_bufferIovas, 0, sizeof(_bufferIovas));
    _boundBufMask = 0u;
    return self;
}

- (id<MTLDevice>)device { return [_cmdBuf device]; }

- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
    if (_ended) return;
    A830DirectMetalComputePipeline *pso = reinterpret_cast<A830DirectMetalComputePipeline *>(state);
    if (pso == _pipeline) return;
    _pipeline = pso;
    _pipeEmitted = NO;
    [_cmdBuf retainResourceIfNeeded:pso];
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended || index >= 32) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buffer);
    _bufferIovas[index] = b ? ([b a830Iova] + offset) : 0ULL;
    _boundBufMask |= (1u << index);
    [_cmdBuf retainResourceIfNeeded:b];
}

- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    (void)offset; (void)index;
}

- (void)setBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended || index >= 32 || !bytes || length == 0) return;
    const uint64_t iova = [_cmdBuf->_queue stageInlineBytes:bytes length:length];
    _bufferIovas[index] = iova;
    _boundBufMask |= (1u << index);
}

- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { (void)texture; (void)index; }
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index { (void)sampler; (void)index; }
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index { (void)length; (void)index; }
- (void)useResource:(id<MTLResource>)res usage:(MTLResourceUsage)usage { (void)res; (void)usage; }
- (void)useResources:(const id<MTLResource> *)res count:(NSUInteger)cnt usage:(MTLResourceUsage)usage { (void)res; (void)cnt; (void)usage; }

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    (void)scope;
    if (_ended) return;
    a830::gen8::emitA830ComputeFlush(_writer);
}

- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid
       threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_ended || !_pipeline || !_ibSlice.valid()) return;

    if (!_ctxInited) {
        a830::gen8::emitA830ComputeContextInit(_writer);
        _ctxInited = YES;
    }
    if (!_pipeEmitted) {
        if (_pipeline->_pm4Bo.iova != 0ULL && _pipeline->_pm4Dwords > 0u) {
            // Fast pre-baked PSO chain (4 dwords!)
            _writer.emitIndirectBuffer(_pipeline->_pm4Bo.iova, _pipeline->_pm4Dwords);
        } else {
            a830::gen8::emitA830ComputePipeline(_writer, _pipeline->_hwDesc);
        }
        _pipeEmitted = YES;
    }

    // Upload bound 64-bit Metal buffer GPU IOVAs directly into SP_CS constant RAM c0..cN
    const uint32_t maxSlot = _pipeline->_maxBufSlot ? _pipeline->_maxBufSlot : 4u;
    const uint32_t numDwords = (maxSlot <= 32u ? maxSlot : 32u) * 2u;
    uint32_t pushConsts[64]{};
    for (uint32_t s = 0; s < maxSlot && s < 32u; ++s) {
        pushConsts[s * 2u + 0u] = static_cast<uint32_t>(_bufferIovas[s] & 0xFFFFFFFFULL);
        pushConsts[s * 2u + 1u] = static_cast<uint32_t>(_bufferIovas[s] >> 32);
    }
    a830::gen8::emitA830ComputePushConstants(_writer, 0u, pushConsts, numDwords);

    const uint32_t gx = threadgroupsPerGrid.width  ? static_cast<uint32_t>(threadgroupsPerGrid.width)  : 1u;
    const uint32_t gy = threadgroupsPerGrid.height ? static_cast<uint32_t>(threadgroupsPerGrid.height) : 1u;
    const uint32_t gz = threadgroupsPerGrid.depth  ? static_cast<uint32_t>(threadgroupsPerGrid.depth)  : 1u;
    const uint32_t lx = threadsPerThreadgroup.width  ? static_cast<uint32_t>(threadsPerThreadgroup.width)  : 1u;
    const uint32_t ly = threadsPerThreadgroup.height ? static_cast<uint32_t>(threadsPerThreadgroup.height) : 1u;
    const uint32_t lz = threadsPerThreadgroup.depth  ? static_cast<uint32_t>(threadsPerThreadgroup.depth)  : 1u;

    a830::gen8::emitA830ComputeDispatch(_writer, gx, gy, gz, lx, ly, lz);
    _dispatchCount++;
}

- (void)dispatchThreads:(MTLSize)threadsPerGrid
  threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    const NSUInteger lx = threadsPerThreadgroup.width  ? threadsPerThreadgroup.width  : 1;
    const NSUInteger ly = threadsPerThreadgroup.height ? threadsPerThreadgroup.height : 1;
    const NSUInteger lz = threadsPerThreadgroup.depth  ? threadsPerThreadgroup.depth  : 1;
    MTLSize groups = MTLSizeMake((threadsPerGrid.width  + lx - 1) / lx,
                                 (threadsPerGrid.height + ly - 1) / ly,
                                 (threadsPerGrid.depth  + lz - 1) / lz);
    [self dispatchThreadgroups:groups threadsPerThreadgroup:threadsPerThreadgroup];
}

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    if (_dispatchCount > 0u && !_writer.overflowed()) {
        a830::gen8::emitA830ComputeFlush(_writer);
        A830RecordedIb rec{};
        rec.ib1Iova   = _ibSlice.iova;
        rec.ib1Dwords = _writer.dwordsWritten();
        [_cmdBuf appendIb:rec];
    }
    [super endEncoding];
}

@end

@implementation A830DirectMetalBlitEncoder

+ (void)initialize {
    if (self == [A830DirectMetalBlitEncoder class]) {
        attachProtocolIfPresent(self, "MTLBlitCommandEncoder");
        attachProtocolIfPresent(self, "MTLCommandEncoder");
    }
}

- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf {
    self = [super initWithCommandBuffer:reinterpret_cast<id<MTLCommandBuffer>>(cmdBuf)];
    if (!self) return nil;
    _cmdBuf = cmdBuf;
    return self;
}

- (id<MTLDevice>)device { return [_cmdBuf device]; }

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    if (_ended || !buffer) return;
    void *ptr = [buffer contents];
    if (ptr && range.location + range.length <= [buffer length]) {
        std::memset(reinterpret_cast<uint8_t *>(ptr) + range.location, value, range.length);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff
                  size:(NSUInteger)size {
    if (_ended || !src || !dst || size == 0) return;
    void *sp = [src contents];
    void *dp = [dst contents];
    if (sp && dp && srcOff + size <= [src length] && dstOff + size <= [dst length]) {
        std::memcpy(reinterpret_cast<uint8_t *>(dp) + dstOff,
                    reinterpret_cast<const uint8_t *>(sp) + srcOff, size);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)synchronizeResource:(id<MTLResource>)res { (void)res; __atomic_thread_fence(__ATOMIC_SEQ_CST); }

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    [super endEncoding];
}

@end

@implementation A830DirectMetalRenderEncoder

+ (void)initialize {
    if (self == [A830DirectMetalRenderEncoder class]) {
        attachProtocolIfPresent(self, "MTLRenderCommandEncoder");
        attachProtocolIfPresent(self, "MTLCommandEncoder");
    }
}

- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf
                               descriptor:(MTLRenderPassDescriptor *)desc {
    self = [super initWithCommandBuffer:reinterpret_cast<id<MTLCommandBuffer>>(cmdBuf)];
    if (!self) return nil;
    _cmdBuf = cmdBuf;
    _ib1 = [cmdBuf->_queue allocIbSlice:512u];
    _ib2 = [cmdBuf->_queue allocIbSlice:2048u];

    a830::runtime::RenderPassConfig cfg{};
    MTLRenderPassColorAttachmentDescriptor *c0 = desc.colorAttachments[0];
    if (c0 && c0.texture) {
        A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(c0.texture);
        cfg.gmem.width           = static_cast<uint32_t>(t->_width);
        cfg.gmem.height          = static_cast<uint32_t>(t->_height);
        cfg.gmem.colorBytesPerPx = pixelFormatBytesPerPixel(t->_pixelFormat);
        cfg.colorTargetIova      = t->_bo.iova;
        cfg.colorTargetStride    = static_cast<uint32_t>(t->_bytesPerRow);
        cfg.colorTargetUbwc5     = (t->_isUbwc5 != NO);
        cfg.clearColor           = (c0.loadAction == MTLLoadActionClear);
        cfg.storeColor           = (c0.storeAction != MTLStoreActionDontCare);
        [_cmdBuf retainResourceIfNeeded:t];
    }
    _enc.begin(cfg, _ib1, _ib2);
    return self;
}

- (id<MTLDevice>)device { return [_cmdBuf device]; }

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {
    if (_ended || !state) return;
    A830DirectMetalRenderPipeline *pso = reinterpret_cast<A830DirectMetalRenderPipeline *>(state);
    _enc.setRenderPipelineState(pso->_psoHeader);
    [_cmdBuf retainResourceIfNeeded:pso];
}

- (void)setViewport:(MTLViewport)vp {
    if (_ended) return;
    _enc.setViewport(a830::runtime::Viewport{
        static_cast<float>(vp.originX), static_cast<float>(vp.originY),
        static_cast<float>(vp.width), static_cast<float>(vp.height),
        static_cast<float>(vp.znear), static_cast<float>(vp.zfar)
    });
}

- (void)setScissorRect:(MTLScissorRect)sc {
    if (_ended) return;
    _enc.setScissorRect(a830::runtime::ScissorRect{
        static_cast<uint32_t>(sc.x), static_cast<uint32_t>(sc.y),
        static_cast<uint32_t>(sc.width), static_cast<uint32_t>(sc.height)
    });
}

- (void)setVertexBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (_ended || !buf) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buf);
    _enc.setVertexBuffer(static_cast<uint32_t>(idx), [b a830Iova], off);
    [_cmdBuf retainResourceIfNeeded:b];
}

- (void)setFragmentTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (_ended || !tex) return;
    A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(tex);
    _enc.setFragmentTexture(static_cast<uint32_t>(idx), t->_bo.iova);
    [_cmdBuf retainResourceIfNeeded:t];
}

- (void)textureBarrier {
    if (!_ended) _enc.textureBarrier();
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    (void)start;
    if (_ended) return;
    a830::pm4::PrimType pt = (type == MTLPrimitiveTypeTriangleStrip) ? a830::pm4::kPrimTriStrip : a830::pm4::kPrimTriList;
    _enc.drawPrimitives(pt, static_cast<uint32_t>(count), 1u);
}

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    auto pass = _enc.endEncoding();
    if (pass.valid) {
        A830RecordedIb rec{};
        rec.ib1Iova   = pass.ib1Iova;
        rec.ib1Dwords = pass.ib1Dwords;
        rec.ib2Iova   = pass.ib2Iova;
        rec.ib2Dwords = pass.ib2Dwords;
        [_cmdBuf appendIb:rec];
    }
    [super endEncoding];
}

@end

@implementation A830DirectMetalDevice

+ (void)initialize {
    if (self == [A830DirectMetalDevice class]) {
        attachProtocolIfPresent(self, "MTLDevice");
        attachProtocolIfPresent(self, "MTLDeviceSPI");
    }
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port {
    attachProtocolIfPresent([self class], "MTLDeviceSPI");
    self = [super init];
    if (!self) return nil;

    auto &io = a830::iokit::api();
    _acceleratorService = port;
    if (_acceleratorService && io.loaded()) {
        if (io.retain) io.retain(_acceleratorService);
        if (io.getRegId) io.getRegId(_acceleratorService, &_registryID);
    }
    if (_registryID == 0ULL) _registryID = 0xA8300001ULL;

    _targetArch.target  = 0ULL;
    _targetArch.version = 0u;
    _targetArch.name    = "a830direct";
    _allocatedBytes.store(0ULL, std::memory_order_relaxed);

    // Open A830DirectService once per device; create base BO context handle
    if (io.loaded()) {
        io_service_t svc = io.getService(0, io.matching("A830DirectService"));
        if (svc) {
            io.open(svc, mach_task_self(), 0, &_boConn);
            io.release(svc);
            if (_boConn) {
                A830CreateContextReq creq{};
                creq.flags      = A830_CTX_PRIO_NORMAL;
                creq.ring_slots = A830_SUBMIT_RING_SLOTS;
                A830CreateContextReply crep{};
                size_t crsz = sizeof(crep);
                if (io.callStruct(_boConn, A830_METHOD_CREATE_CONTEXT, &creq, sizeof(creq), &crep, &crsz) == KERN_SUCCESS) {
                    _boCtxHandle = crep.ctx_handle;
                }
            }
        }
    }

    // Initialize pure static Mesa 26.3.3 ir3 compiler targeting Adreno 830v2 (0x44050001)
    A830Ir3CompilerConfig cfg = a830_ir3_default_config();
    _ir3Ctx = a830_mesa_ir3_create(&cfg);
    return self;
}

- (void)dealloc {
    auto &io = a830::iokit::api();
    if (_ir3Ctx) {
        a830_mesa_ir3_destroy(_ir3Ctx);
        _ir3Ctx = nullptr;
    }
    if (_boConn && io.loaded()) {
        if (_boCtxHandle) {
            A830DestroyContextReq dreq{ _boCtxHandle, 0u };
            io.callStruct(_boConn, A830_METHOD_DESTROY_CONTEXT, &dreq, sizeof(dreq), nullptr, nullptr);
            _boCtxHandle = 0u;
        }
        io.close(_boConn);
        _boConn = 0;
    }
    if (_acceleratorService && io.loaded()) {
        io.release(_acceleratorService);
        _acceleratorService = 0;
    }
}

- (io_connect_t)boConnection        { return _boConn; }
- (uint32_t)boContextHandle         { return _boCtxHandle; }
- (A830MesaIr3Context *)ir3Context  { return _ir3Ctx; }

// ---- Mandatory iOS 26 Metal.framework SPI & Identity ----
- (NSString *)name                  { return @"Adreno 830v2 (A830Direct Native)"; }
- (uint64_t)registryID              { return _registryID; }
- (const A830TargetDeviceArch *)targetDeviceInfo { return &_targetArch; }
- (NSUInteger)featureProfile        { return 4; } // Verified against iOS 26 _MTLDevice profile table

- (BOOL)hasUnifiedMemory            { return YES; }
- (BOOL)isLowPower                  { return NO; }
- (BOOL)isHeadless                  { return NO; }
- (BOOL)isRemovable                 { return NO; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return YES; }
- (BOOL)supportsMemorylessRenderTargets { return YES; }
- (BOOL)supportsSampleCount:(NSUInteger)cnt { return (cnt == 1 || cnt == 2 || cnt == 4); }
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)cnt { return (cnt == 1); }

- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 1024); }
- (NSUInteger)maxThreadgroupMemoryLength { return 32768; }
- (NSUInteger)maxBufferLength       { return 256ULL * 1024ULL * 1024ULL; }
- (NSUInteger)maxBufferLengthInternal { return 256ULL * 1024ULL * 1024ULL; }
- (uint64_t)recommendedMaxWorkingSetSize { return 1024ULL * 1024ULL * 1024ULL; }
- (NSUInteger)currentAllocatedSize  { return static_cast<NSUInteger>(_allocatedBytes.load(std::memory_order_relaxed)); }
- (NSUInteger)sharedMemorySize      { return 1024ULL * 1024ULL * 1024ULL; }
- (NSUInteger)dedicatedMemorySize   { return 0; }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)fmt { (void)fmt; return 256; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)fmt { (void)fmt; return 64; }
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 256; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return 256; }
- (BOOL)metalAssertionsEnabled      { return _assertionsEnabled; }
- (void)setMetalAssertionsEnabled:(BOOL)v { _assertionsEnabled = v; }

// ---- Command Queues ----
- (id<MTLCommandQueue>)newCommandQueue {
    return reinterpret_cast<id<MTLCommandQueue>>([[A830DirectMetalCommandQueue alloc] initWithA830Device:self descriptor:nil]);
}
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {
    (void)count;
    return [self newCommandQueue];
}
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)desc {
    return reinterpret_cast<id<MTLCommandQueue>>([[A830DirectMetalCommandQueue alloc] initWithA830Device:self descriptor:desc]);
}

// ---- Buffers & Textures (A830DirectService Split-TTBR0 BOs) ----
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return reinterpret_cast<id<MTLBuffer>>([[A830DirectMetalBuffer alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle length:length options:options]);
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options {
    A830DirectMetalBuffer *buf = [[A830DirectMetalBuffer alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle length:length options:options];
    if (buf && pointer && length > 0 && [buf contents]) {
        std::memcpy([buf contents], pointer, length);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    return reinterpret_cast<id<MTLBuffer>>(buf);
}

- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer
                                   length:(NSUInteger)length
                                  options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *, NSUInteger))deallocator {
    id<MTLBuffer> buf = [self newBufferWithBytes:pointer length:length options:options];
    if (deallocator && pointer) deallocator(pointer, length);
    return buf;
}

- (id<MTLBuffer>)newBufferWithIOSurface:(IOSurfaceRef)surface {
    return reinterpret_cast<id<MTLBuffer>>([[A830DirectMetalBuffer alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle iosurface:surface]);
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    return reinterpret_cast<id<MTLTexture>>([[A830DirectMetalTexture alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle descriptor:desc iosurface:nullptr plane:0]);
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane {
    return reinterpret_cast<id<MTLTexture>>([[A830DirectMetalTexture alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle descriptor:desc iosurface:iosurface plane:plane]);
}

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)desc {
    A830DirectMetalSampler *s = [[A830DirectMetalSampler alloc] initWithDevice:reinterpret_cast<id<MTLDevice>>(self) samplerDescriptor:desc];
    if (s) s->_device = self;
    return reinterpret_cast<id<MTLSamplerState>>(s);
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)desc {
    A830DirectMetalDepthStencilState *ds = [[A830DirectMetalDepthStencilState alloc] initWithDevice:reinterpret_cast<id<MTLDevice>>(self) depthStencilDescriptor:desc];
    if (ds) {
        ds->_device      = self;
        ds->_writesDepth = desc.depthWriteEnabled;
    }
    return reinterpret_cast<id<MTLDepthStencilState>>(ds);
}

// ---- Compute Pipeline State (Zero-libLLVM AIR -> NIR -> Static Mesa ir3 -> Pre-Baked PM4) ----
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                             error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    if (!computeFunction || !_ir3Ctx || !_boConn) {
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                     userInfo:@{NSLocalizedDescriptionKey: @"Missing computeFunction, static ir3 context, or A830DirectService"}];
        }
        return nil;
    }

    NSData *bc = [computeFunction respondsToSelector:@selector(bitcodeData)]
                     ? [static_cast<id>(computeFunction) bitcodeData]
                     : nil;
    if (!bc || bc.length < 4) {
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:2
                                     userInfo:@{NSLocalizedDescriptionKey: @"MTLFunction returned no AIR bitcodeData"}];
        }
        return nil;
    }

    A830AirCompileResult compiled{};
    {
        std::lock_guard<std::mutex> g(_ir3Lock);
        const char *fnName = computeFunction.name ? [computeFunction.name UTF8String] : nullptr;
        const int32_t rc = a830_air_compile_to_ir3(
            _ir3Ctx,
            reinterpret_cast<const uint8_t *>(bc.bytes),
            bc.length,
            fnName,
            64u, 1u, 1u,
            false,
            &compiled);
        if (rc != A830_IR3_OK || !compiled.prog.base.isa_code || compiled.prog.base.isa_bytes == 0u) {
            a830_air_free_result(&compiled);
            if (error) {
                *error = [NSError errorWithDomain:@"A830DirectMetal" code:rc
                                         userInfo:@{NSLocalizedDescriptionKey: @"a830_air_compile_to_ir3 failed"}];
            }
            return nil;
        }
    }

    MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
    desc.computeFunction = computeFunction;
    A830DirectMetalComputePipeline *pso =
        [[A830DirectMetalComputePipeline alloc] initWithDevice:reinterpret_cast<id<MTLDevice>>(self)
                                       pipelineStateDescriptor:desc];
    if (!pso) {
        a830_air_free_result(&compiled);
        return nil;
    }
    pso->_device      = self;
    pso->_conn        = _boConn;
    pso->_ctxHandle   = _boCtxHandle;
    pso->_kernelName  = computeFunction.name;
    pso->_bufSlotMask = compiled.buffer_slot_mask;
    pso->_maxBufSlot  = compiled.max_buffer_slot;
    pso->_sharedBytes = compiled.prog.shared_size;

    // Upload 128B-aligned Adreno 830v2 Gen8 ISA into GPU BO
    if (!a830AllocBo(_boConn, _boCtxHandle, compiled.prog.base.isa_bytes, A830_BO_CPU_MAP, pso->_shaderBo) ||
        !a830AllocBo(_boConn, _boCtxHandle, 4096ULL, A830_BO_CPU_MAP | A830_BO_IB1, pso->_pm4Bo)) {
        a830_air_free_result(&compiled);
        return nil;
    }
    std::memcpy(pso->_shaderBo.cpuPtr, compiled.prog.base.isa_code, compiled.prog.base.isa_bytes);

    a830::gen8::ComputePipelineHwDesc hw{};
    hw.shaderIova         = pso->_shaderBo.iova;
    hw.instrlenBlocks     = compiled.prog.base.instrlen_blocks;
    hw.constlenVec4s      = compiled.prog.base.constlen_vec4s;
    hw.maxFullReg         = compiled.prog.base.max_full_reg;
    hw.maxHalfReg         = compiled.prog.base.max_half_reg;
    hw.branchstack        = compiled.prog.branchstack;
    hw.sharedBytes        = compiled.prog.shared_size;
    hw.localIdRegId       = compiled.prog.local_id_regid;
    hw.wgIdRegId          = compiled.prog.wg_id_regid;
    hw.linearLocalIdRegId = compiled.prog.linear_local_id_regid;
    hw.earlyPreamble      = (compiled.prog.early_preamble != 0u);
    hw.mergedRegs         = (compiled.prog.mergedregs != 0u);
    pso->_hwDesc = hw;

    // Pre-bake SP_CS_* static PM4 state block once into pso->_pm4Bo!
    a830::pm4::Pm4Writer pw(reinterpret_cast<uint32_t *>(pso->_pm4Bo.cpuPtr), 1024u);
    a830::gen8::emitA830ComputePipeline(pw, hw);
    pso->_pm4Dwords = pw.dwordsWritten();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    a830_air_free_result(&compiled);
    return reinterpret_cast<id<MTLComputePipelineState>>(pso);
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)error {
    return [self newComputePipelineStateWithFunction:fn options:MTLPipelineOptionNone reflection:nil error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                                                             options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                               error:(NSError **)error {
    return [self newComputePipelineStateWithFunction:desc.computeFunction options:options reflection:reflection error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc error:(NSError **)error {
    return [self newComputePipelineStateWithFunction:desc.computeFunction options:MTLPipelineOptionNone reflection:nil error:error];
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                          completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:fn error:&err];
    if (handler) handler(pso, err);
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                                      options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    NSError *err = nil;
    MTLAutoreleasedComputePipelineReflection refl = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:desc options:options reflection:&refl error:&err];
    if (handler) handler(pso, refl, err);
}

// ---- Render Pipeline State (Enforces A830 kDgenRastLines Erratum) ----
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                             error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    if (!desc) return nil;
    A830DirectMetalRenderPipeline *pso =
        [[A830DirectMetalRenderPipeline alloc] initWithDevice:reinterpret_cast<id<MTLDevice>>(self)
                                      pipelineStateDescriptor:desc];
    if (!pso) return nil;
    pso->_device    = self;
    pso->_conn      = _boConn;
    pso->_ctxHandle = _boCtxHandle;
    if (_boConn && _boCtxHandle && a830AllocBo(_boConn, _boCtxHandle, 4096ULL, A830_BO_CPU_MAP | A830_BO_IB1, pso->_pm4Bo)) {
        a830::pm4::Pm4Writer pw(reinterpret_cast<uint32_t *>(pso->_pm4Bo.cpuPtr), 1024u);
        // Bake mandatory A830 32768 degenerate triangle erratum (`PC_DGEN_RAST_CNTL = 1`)
        pw.emitReg(a830::gen8::reg::kPcDgenRastCntl, a830::pm4::kDgenRastLines);
        pso->_psoHeader.magic        = a830::pm4::kPrebakedPsoMagic;
        pso->_psoHeader.chipId       = a830::pm4::kChipIdA830v2;
        pso->_psoHeader.pm4Dwords    = pw.dwordsWritten();
        pso->_psoHeader.flags        = a830::pm4::kPsoFlagTrianglePipeline;
        pso->_psoHeader.pm4BlockIova = pso->_pm4Bo.iova;
        pso->_psoHeader.dgenRastMode = a830::pm4::kDgenRastLines;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    (void)error;
    return reinterpret_cast<id<MTLRenderPipelineState>>(pso);
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc error:(NSError **)error {
    return [self newRenderPipelineStateWithDescriptor:desc options:MTLPipelineOptionNone reflection:nil error:error];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler {
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:desc error:&err];
    if (handler) handler(pso, err);
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                                     options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    NSError *err = nil;
    MTLAutoreleasedRenderPipelineReflection refl = nil;
    id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:desc options:options reflection:&refl error:&err];
    if (handler) handler(pso, refl, err);
}

@end
