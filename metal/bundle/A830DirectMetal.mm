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
#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir_gen8_errata.h"
#include "a830_pm4_batch_builder.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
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
    uint16_t                      _nmPixelFormat;
    uint64_t                      _plane1Offset;
    uint32_t                      _plane1BytesPerRow;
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
- (BOOL)a830PackTextureDescriptor:(uint32_t[16])outDwords;
@end

// =========================================================================
// 6. Sampler & DepthStencil Hardware States (Gen8 pm4-a830)
// =========================================================================
@interface A830DirectMetalSampler : _MTLSamplerState {
@public
    __weak A830DirectMetalDevice *_device;
    NmA830SamplerDescParams       _params;
    uint32_t                      _hwDesc[16];
}
@end

@interface A830DirectMetalDepthStencilState : _MTLDepthStencilState {
@public
    __weak A830DirectMetalDevice *_device;
    BOOL                          _writesDepth;
    NmDepthStencilPayload         _payload;
}
@end

// =========================================================================
// 7. A830DirectMetalComputePipeline (Full Gen8 nm_air + Format-v3 Cache + PM4)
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
    uint32_t                      _csNumWorkgroupsConstId;
    uint32_t                      _csWgSizeConstId;
    int32_t                       _constsUboIdx;
    uint32_t                      _constantDataOffset;
    uint32_t                      _constantDataSize;
    uint32_t                      _immConstOffsetVec4;
    std::vector<uint32_t>         _immWords;
    std::vector<NmAirBinding>     _bindings;
    uint32_t                      _maxDescSlot;
    BOOL                          _usesBindless;
    BOOL                          _cacheHit;
    NSString                     *_kernelName;
}
@end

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

@interface A830DirectMetalRenderPipeline : _MTLRenderPipelineState {
@public
    __weak A830DirectMetalDevice *_device;
    io_connect_t                  _conn;
    uint32_t                      _ctxHandle;
    A830BoAllocation              _vsBo;
    A830BoAllocation              _fsBo;
    A830BoAllocation              _pm4Bo;
    a830::pm4::PrebakedPsoHeader  _psoHeader;
    a830::pm4::NmRenderPipelineBundle _pipeBundle;
    NmAirVsFsLinkage              _linkage;
    std::vector<NmAirBinding>     _vsBindings;
    std::vector<NmAirBinding>     _fsBindings;
    std::vector<NmAirInlineSamplerInfo> _vsInlineSamplers;
    std::vector<NmAirInlineSamplerInfo> _fsInlineSamplers;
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
    uint32_t                      _vsIr3Bytes;
    uint32_t                      _fsIr3Bytes;
    BOOL                          _hasRealShaders;
    BOOL                          _vsCacheHit;
    BOOL                          _fsCacheHit;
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
- (uint64_t)allocScratchSlab:(uint32_t)bytes outCpuPtr:(void **)outCpu;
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
    uint64_t                        _bufferBaseIovas[32];
    uint64_t                        _bufferBaseSizes[32];
    uint64_t                        _bufferIovas[32];
    uint64_t                        _bufferSizes[32];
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
- (BOOL)a830CompressLinearTexture:(id<MTLTexture>)src toUbwc5Texture:(id<MTLTexture>)dst;
@end

// =========================================================================
// 12. A830DirectMetalRenderEncoder (Pure C++20 pm4-a830 3D/GMEM/SYSMEM/YCbCr)
// =========================================================================
@interface A830DirectMetalRenderEncoder : _MTLCommandEncoder {
@public
    A830DirectMetalCommandBuffer      *_cmdBuf;
    A830DirectMetalRenderPipeline     *_pipeline;
    a830::pm4::A830Pm4BatchBuilder     _batch;
    uint32_t                           _rtWidth;
    uint32_t                           _rtHeight;
    NmViewportScissorPayload           _vpScissor;
    BOOL                               _vpDirty;
    BOOL                               _pipeBound;
    BOOL                               _hasDraws;
    uint32_t                           _cullMode;
    BOOL                               _frontCw;
    NmDepthStencilPayload              _dsPayload;
    BOOL                               _hasDsState;
    uint32_t                           _stencilRefFront;
    uint32_t                           _stencilRefBack;
    uint64_t                           _vsBufBaseIovas[32];
    uint64_t                           _vsBufBaseSizes[32];
    uint64_t                           _vsBufIovas[32];
    uint64_t                           _vsBufSizes[32];
    uint64_t                           _fsBufBaseIovas[32];
    uint64_t                           _fsBufBaseSizes[32];
    uint64_t                           _fsBufIovas[32];
    uint64_t                           _fsBufSizes[32];
    A830DirectMetalTexture            *_vsTextures[32];
    A830DirectMetalTexture            *_fsTextures[32];
    A830DirectMetalSampler            *_vsSamplers[16];
    A830DirectMetalSampler            *_fsSamplers[16];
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
    NmAirCompiler                   *_nmAirCompiler; // Full C++20 Gen8 AIR->NIR->ir3 + Format-v3 cache
    std::string                      _airCacheDir;
    std::mutex                       _ir3Lock;   // Serializes cold shader compilation only
    std::atomic<uint64_t>            _allocatedBytes;
    A830TargetDeviceArch             _targetArch;
    BOOL                             _assertionsEnabled;
}
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
- (io_connect_t)boConnection;
- (uint32_t)boContextHandle;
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
    _nmPixelFormat = a830::pm4::mtlPixelFormatToNm(static_cast<uint32_t>(_pixelFormat));
    _plane1Offset = 0ULL;
    _plane1BytesPerRow = 0u;

    // Allocate native SM8750 UBWC 5.0 layout for GPU-private BGRA8 render targets
    // (shared RTs stay linear so CPU getBytes:/replaceRegion: works directly, and can be
    // hardware-compressed to UBWC 5.0 via A2D for DPU 12.0 scanout).
    const MTLStorageMode sm = static_cast<MTLStorageMode>((_options >> 4) & 0xF);
    const BOOL canUbwc = (!surface) &&
                         (sm == MTLStorageModePrivate) &&
                         (_textureType == MTLTextureType2D) &&
                         (_sampleCount == 1) &&
                         (_mipmapLevelCount == 1) &&
                         (_pixelFormat == MTLPixelFormatBGRA8Unorm || _pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB) &&
                         (desc.allowGPUOptimizedContents) &&
                         ((_usage & MTLTextureUsageRenderTarget) != 0);

    if (surface) {
        CFRetain(surface);
        const size_t planeCount = IOSurfaceGetPlaneCount(surface);
        const uint32_t fourcc = IOSurfaceGetPixelFormat(surface);
        if (planeCount == 2u && (fourcc == 0x34323076u /* '420v' */ ||
                                 fourcc == 0x34323066u /* '420f' */ ||
                                 fourcc == 0x78343230u /* 'x420' */ ||
                                 fourcc == 0x70303130u /* 'p010' */) &&
            plane == 0u &&
            (static_cast<uint32_t>(_pixelFormat) >= 500u || _pixelFormat == MTLPixelFormatBGRA8Unorm)) {
            _nmPixelFormat = (fourcc == 0x34323066u) ? NM_FMT_YCBCR_420F :
                             (fourcc == 0x34323076u) ? NM_FMT_YCBCR_420V : NM_FMT_YCBCR_P010;
            _bytesPerRow       = IOSurfaceGetBytesPerRowOfPlane(surface, 0);
            _plane1BytesPerRow = static_cast<uint32_t>(IOSurfaceGetBytesPerRowOfPlane(surface, 1));
            IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr);
            const auto p0 = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(surface, 0));
            const auto p1 = reinterpret_cast<uintptr_t>(IOSurfaceGetBaseAddressOfPlane(surface, 1));
            if (p1 > p0) _plane1Offset = static_cast<uint64_t>(p1 - p0);
            IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr);
        } else {
            _bytesPerRow = IOSurfaceGetBytesPerRowOfPlane(surface, plane);
            if (_bytesPerRow == 0) _bytesPerRow = IOSurfaceGetBytesPerRow(surface);
        }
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

- (BOOL)a830PackTextureDescriptor:(uint32_t[16])outDwords {
    if (!outDwords || _bo.iova == 0ULL) return NO;
    NmA830TextureDescParams tp{};
    tp.gpu_va              = _bo.iova;
    tp.plane1_gpu_va       = (_plane1Offset != 0ULL) ? (_bo.iova + _plane1Offset) : 0ULL;
    tp.width               = static_cast<uint32_t>(_width);
    tp.height              = static_cast<uint32_t>(_height);
    tp.depth_or_layers     = static_cast<uint32_t>((_textureType == MTLTextureType3D) ? _depth : _arrayLength);
    tp.stride_bytes        = static_cast<uint32_t>(_bytesPerRow);
    tp.plane1_stride_bytes = _plane1BytesPerRow;
    tp.mip_levels          = static_cast<uint32_t>(_mipmapLevelCount);
    tp.sample_count        = static_cast<uint32_t>(_sampleCount);
    tp.pixel_format        = _nmPixelFormat;
    tp.layout              = NM_LAYOUT_LINEAR;
    tp.tex_type            = (_textureType == MTLTextureType1D || _textureType == MTLTextureType1DArray) ? 0u :
                             (_textureType == MTLTextureTypeCube || _textureType == MTLTextureTypeCubeArray) ? 2u :
                             (_textureType == MTLTextureType3D) ? 3u : 1u;
    return (nm_a830_pack_texture_descriptor(&tp, outDwords) == NM_EMIT_OK) ? YES : NO;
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

    // 1 MiB pinned IB1 ring BO + 1 MiB inline setBytes / bindless descriptor staging BO
    if (!a830AllocBo(_conn, _ctxHandle, 1024ULL * 1024ULL, A830_BO_CPU_MAP | A830_BO_IB1, _ibArenaBo) ||
        !a830AllocBo(_conn, _ctxHandle, 1024ULL * 1024ULL, A830_BO_CPU_MAP, _scratchBo)) {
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

- (uint64_t)allocScratchSlab:(uint32_t)bytes outCpuPtr:(void **)outCpu {
    if (outCpu) *outCpu = nullptr;
    if (bytes == 0u || !_scratchBo.cpuPtr) return 0ULL;
    const uint32_t aligned = (bytes + 63u) & ~63u;
    if (aligned > _scratchBo.sizeBytes) return 0ULL;
    std::lock_guard<std::mutex> g(_arenaLock);
    if (_scratchCursor + aligned > _scratchBo.sizeBytes) {
        _scratchCursor = 0u;
    }
    const uint32_t off = _scratchCursor;
    _scratchCursor += aligned;
    void *ptr = reinterpret_cast<uint8_t *>(_scratchBo.cpuPtr) + off;
    std::memset(ptr, 0, aligned);
    if (outCpu) *outCpu = ptr;
    return _scratchBo.iova + off;
}

- (uint64_t)stageInlineBytes:(const void *)bytes length:(NSUInteger)length {
    if (!bytes || length == 0 || !_scratchBo.cpuPtr) return 0ULL;
    void *dst = nullptr;
    const uint64_t iova = [self allocScratchSlab:static_cast<uint32_t>(length) outCpuPtr:&dst];
    if (!iova || !dst) return 0ULL;
    std::memcpy(dst, bytes, length);
    return iova;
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
    std::memset(_bufferBaseIovas, 0, sizeof(_bufferBaseIovas));
    std::memset(_bufferBaseSizes, 0, sizeof(_bufferBaseSizes));
    std::memset(_bufferIovas, 0, sizeof(_bufferIovas));
    std::memset(_bufferSizes, 0, sizeof(_bufferSizes));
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
    _bufferBaseIovas[index] = b ? [b a830Iova] : 0ULL;
    _bufferBaseSizes[index] = b ? b->_length : 0ULL;
    _bufferIovas[index] = _bufferBaseIovas[index] ? (_bufferBaseIovas[index] + offset) : 0ULL;
    _bufferSizes[index] = (_bufferBaseSizes[index] > offset) ? (_bufferBaseSizes[index] - offset) : 0ULL;
    _boundBufMask |= (1u << index);
    [_cmdBuf retainResourceIfNeeded:b];
}

- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended || index >= 32 || _bufferBaseIovas[index] == 0ULL) return;
    _bufferIovas[index] = _bufferBaseIovas[index] + offset;
    _bufferSizes[index] = (_bufferBaseSizes[index] > offset) ? (_bufferBaseSizes[index] - offset) : 0ULL;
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
    _bufferSizes[index] = length;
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
        if (_pipeline->_constsUboIdx >= 0 && _pipeline->_constantDataSize > 0u) {
            a830::gen8::emitA830ComputeUboDesc(
                _writer,
                static_cast<uint32_t>(_pipeline->_constsUboIdx),
                _pipeline->_shaderBo.iova + _pipeline->_constantDataOffset,
                _pipeline->_constantDataSize);
        }
        if (!_pipeline->_immWords.empty()) {
            a830::gen8::emitA830ComputePushConstants(
                _writer,
                _pipeline->_immConstOffsetVec4,
                _pipeline->_immWords.data(),
                static_cast<uint32_t>(_pipeline->_immWords.size()));
        }
        _pipeEmitted = YES;
    }

    const uint32_t gx = threadgroupsPerGrid.width  ? static_cast<uint32_t>(threadgroupsPerGrid.width)  : 1u;
    const uint32_t gy = threadgroupsPerGrid.height ? static_cast<uint32_t>(threadgroupsPerGrid.height) : 1u;
    const uint32_t gz = threadgroupsPerGrid.depth  ? static_cast<uint32_t>(threadgroupsPerGrid.depth)  : 1u;
    const uint32_t lx = threadsPerThreadgroup.width  ? static_cast<uint32_t>(threadsPerThreadgroup.width)  : 1u;
    const uint32_t ly = threadsPerThreadgroup.height ? static_cast<uint32_t>(threadsPerThreadgroup.height) : 1u;
    const uint32_t lz = threadsPerThreadgroup.depth  ? static_cast<uint32_t>(threadsPerThreadgroup.depth)  : 1u;

    // Upload ir3_driver_params_cs if the shader reads num_workgroups / local_group_size
    if (_pipeline->_csNumWorkgroupsConstId != a830::gen8::kInvalidRegId) {
        const uint32_t dp[12] = {
            gx, gy, gz, 3u,
            0u, 0u, 0u, 64u,
            lx, ly, lz, 6u,
        };
        a830::gen8::emitA830ComputePushConstants(
            _writer, _pipeline->_csNumWorkgroupsConstId / 4u, dp, 12u);
    }

    // Pack Adreno 830 Gen8 64B bindless descriptors for all active buffer bindings!
    if (_pipeline->_usesBindless && !_pipeline->_bindings.empty()) {
        const uint32_t numSlots = (_pipeline->_maxDescSlot + 1u) < 32u ? 32u : (_pipeline->_maxDescSlot + 1u);
        void *slabCpu = nullptr;
        const uint64_t slabIova = [_cmdBuf->_queue allocScratchSlab:(numSlots * 64u) outCpuPtr:&slabCpu];
        if (slabIova && slabCpu) {
            auto *slots = reinterpret_cast<uint32_t *>(slabCpu);
            for (const auto &b : _pipeline->_bindings) {
                if (b.desc_set != 0u || b.desc_slot >= numSlots || b.metal_index >= 32u) continue;
                const uint64_t va = _bufferIovas[b.metal_index];
                uint64_t sz = _bufferSizes[b.metal_index];
                if (va == 0ULL) continue;
                if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                uint32_t *dstDw = slots + b.desc_slot * 16u;
                if (b.kind == NM_AIR_BIND_BUFFER_CONSTANT) {
                    a830::gen8::packA830UboDescriptor(va, sz, dstDw);
                } else if (b.kind == NM_AIR_BIND_BUFFER_DEVICE) {
                    a830::gen8::packA830SsboDescriptor(va, sz, dstDw);
                }
            }
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            a830::gen8::emitA830ComputeBindlessBase(_writer, 0u, slabIova);
        }
    }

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

- (BOOL)a830CompressLinearTexture:(id<MTLTexture>)src toUbwc5Texture:(id<MTLTexture>)dst {
    if (_ended || !src || !dst) return NO;
    A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(src);
    A830DirectMetalTexture *dt = reinterpret_cast<A830DirectMetalTexture *>(dst);
    if (!dt->_isUbwc5 || !dt->_ubwcLayout.valid || st->_bo.iova == 0ULL || dt->_bo.iova == 0ULL) {
        return NO;
    }
    auto slice = [_cmdBuf->_queue allocIbSlice:128u];
    if (!slice.valid()) return NO;
    a830::pm4::Pm4Writer w(slice.cpuPtr, slice.capacityDwords);
    if (!a830::gen8::emitA830A2dLinearToUbwc5(
            w,
            st->_bo.iova,
            static_cast<uint32_t>(st->_bytesPerRow),
            dt->_bo.iova,
            dt->_ubwcLayout,
            static_cast<uint32_t>(dt->_width),
            static_cast<uint32_t>(dt->_height))) {
        return NO;
    }
    A830RecordedIb rec{};
    rec.ib1Iova   = slice.iova;
    rec.ib1Dwords = w.dwordsWritten();
    [_cmdBuf appendIb:rec];
    [_cmdBuf retainResourceIfNeeded:st];
    [_cmdBuf retainResourceIfNeeded:dt];
    return YES;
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
    _cullMode = NM_CULL_NONE;
    _frontCw = NO;
    _dsPayload = NmDepthStencilPayload{};
    _hasDsState = NO;
    _stencilRefFront = 0u;
    _stencilRefBack = 0u;
    std::memset(_vsBufBaseIovas, 0, sizeof(_vsBufBaseIovas));
    std::memset(_vsBufBaseSizes, 0, sizeof(_vsBufBaseSizes));
    std::memset(_vsBufIovas, 0, sizeof(_vsBufIovas));
    std::memset(_vsBufSizes, 0, sizeof(_vsBufSizes));
    std::memset(_fsBufBaseIovas, 0, sizeof(_fsBufBaseIovas));
    std::memset(_fsBufBaseSizes, 0, sizeof(_fsBufBaseSizes));
    std::memset(_fsBufIovas, 0, sizeof(_fsBufIovas));
    std::memset(_fsBufSizes, 0, sizeof(_fsBufSizes));
    for (int i = 0; i < 32; ++i) { _vsTextures[i] = nil; _fsTextures[i] = nil; }
    for (int i = 0; i < 16; ++i) { _vsSamplers[i] = nil; _fsSamplers[i] = nil; }

    NmRenderPassBeginPayload rp{};
    uint32_t colorCount = 0u;
    uint32_t rtW = 0u, rtH = 0u;
    uint32_t sampleCount = 1u;

    for (NSUInteger i = 0; i < 8; ++i) {
        MTLRenderPassColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        if (!ca || !ca.texture) continue;
        A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(ca.texture);
        if (rtW == 0u) {
            rtW = static_cast<uint32_t>(t->_width);
            rtH = static_cast<uint32_t>(t->_height);
            sampleCount = t->_sampleCount ? static_cast<uint32_t>(t->_sampleCount) : 1u;
        }
        auto &dst = rp.colors[i];
        dst.va           = t->_bo.iova;
        dst.size_bytes   = t->_bo.sizeBytes;
        dst.width        = static_cast<uint32_t>(t->_width);
        dst.height       = static_cast<uint32_t>(t->_height);
        dst.stride_bytes = static_cast<uint32_t>(t->_bytesPerRow);
        dst.pixel_format = t->_nmPixelFormat;
        dst.layout       = NM_LAYOUT_LINEAR;
        dst.load_action  = (ca.loadAction == MTLLoadActionClear) ? NM_LOAD_ACTION_CLEAR :
                           (ca.loadAction == MTLLoadActionLoad)  ? NM_LOAD_ACTION_LOAD :
                                                                   NM_LOAD_ACTION_DONT_CARE;
        dst.store_action = (ca.storeAction == MTLStoreActionDontCare) ? NM_STORE_ACTION_DONT_CARE :
                                                                        NM_STORE_ACTION_STORE;
        dst.sample_count = sampleCount;
        if ([t storageMode] == MTLStorageModeMemoryless) {
            dst.flags |= NM_ATT_FLAG_MEMORYLESS;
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
        if (rtW == 0u) {
            rtW = static_cast<uint32_t>(dt->_width);
            rtH = static_cast<uint32_t>(dt->_height);
        }
        rp.has_depth_stencil          = 1u;
        rp.depth_stencil.va           = dt->_bo.iova;
        rp.depth_stencil.size_bytes   = dt->_bo.sizeBytes;
        rp.depth_stencil.width        = static_cast<uint32_t>(dt->_width);
        rp.depth_stencil.height       = static_cast<uint32_t>(dt->_height);
        rp.depth_stencil.stride_bytes = static_cast<uint32_t>(dt->_bytesPerRow);
        rp.depth_stencil.pixel_format = dt->_nmPixelFormat;
        rp.depth_stencil.layout       = NM_LAYOUT_LINEAR;
        rp.depth_stencil.load_action  = (desc.depthAttachment.loadAction == MTLLoadActionClear) ? NM_LOAD_ACTION_CLEAR :
                                        (desc.depthAttachment.loadAction == MTLLoadActionLoad)  ? NM_LOAD_ACTION_LOAD :
                                                                                                  NM_LOAD_ACTION_DONT_CARE;
        rp.depth_stencil.store_action = (desc.depthAttachment.storeAction == MTLStoreActionDontCare) ? NM_STORE_ACTION_DONT_CARE :
                                                                                                       NM_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = sampleCount;
        if ([dt storageMode] == MTLStorageModeMemoryless) {
            rp.depth_stencil.flags |= NM_ATT_FLAG_MEMORYLESS;
        }
        if (desc.stencilAttachment && desc.stencilAttachment.texture == desc.depthAttachment.texture) {
            const uint32_t sLoad = (desc.stencilAttachment.loadAction == MTLLoadActionClear) ? NM_LOAD_ACTION_CLEAR :
                                   (desc.stencilAttachment.loadAction == MTLLoadActionLoad)  ? NM_LOAD_ACTION_LOAD :
                                                                                               NM_LOAD_ACTION_DONT_CARE;
            const uint32_t sStore = (desc.stencilAttachment.storeAction == MTLStoreActionDontCare) ? NM_STORE_ACTION_DONT_CARE :
                                                                                                     NM_STORE_ACTION_STORE;
            rp.depth_stencil.flags |= NM_ATT_FLAG_HAS_STENCIL_ACTIONS |
                                      ((sLoad & NM_ATT_FLAG_STENCIL_LOAD_MASK) << NM_ATT_FLAG_STENCIL_LOAD_SHIFT) |
                                      ((sStore & NM_ATT_FLAG_STENCIL_STORE_MASK) << NM_ATT_FLAG_STENCIL_STORE_SHIFT);
            rp.stencil_clear_value = desc.stencilAttachment.clearStencil & 0xFFu;
        }
        float cd = static_cast<float>(desc.depthAttachment.clearDepth);
        std::memcpy(&rp.depth_stencil.clear_value[0], &cd, sizeof(cd));
        [_cmdBuf retainResourceIfNeeded:dt];
    } else if (desc.stencilAttachment && desc.stencilAttachment.texture) {
        A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(desc.stencilAttachment.texture);
        if (rtW == 0u) {
            rtW = static_cast<uint32_t>(st->_width);
            rtH = static_cast<uint32_t>(st->_height);
        }
        rp.has_depth_stencil          = 1u;
        rp.depth_stencil.va           = st->_bo.iova;
        rp.depth_stencil.size_bytes   = st->_bo.sizeBytes;
        rp.depth_stencil.width        = static_cast<uint32_t>(st->_width);
        rp.depth_stencil.height       = static_cast<uint32_t>(st->_height);
        rp.depth_stencil.stride_bytes = static_cast<uint32_t>(st->_bytesPerRow);
        rp.depth_stencil.pixel_format = NM_FMT_STENCIL8;
        rp.depth_stencil.layout       = NM_LAYOUT_LINEAR;
        rp.depth_stencil.load_action  = (desc.stencilAttachment.loadAction == MTLLoadActionClear) ? NM_LOAD_ACTION_CLEAR :
                                        (desc.stencilAttachment.loadAction == MTLLoadActionLoad)  ? NM_LOAD_ACTION_LOAD :
                                                                                                    NM_LOAD_ACTION_DONT_CARE;
        rp.depth_stencil.store_action = (desc.stencilAttachment.storeAction == MTLStoreActionDontCare) ? NM_STORE_ACTION_DONT_CARE :
                                                                                                         NM_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = sampleCount;
        if ([st storageMode] == MTLStorageModeMemoryless) {
            rp.depth_stencil.flags |= NM_ATT_FLAG_MEMORYLESS;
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

    const char *envMode = std::getenv("A830_RENDER_MODE");
    const bool forceSysmem = (envMode && std::strcmp(envMode, "sysmem") == 0);
    const bool forceGmem   = (envMode && std::strcmp(envMode, "gmem") == 0);
    rp.render_mode = forceSysmem ? NM_RENDER_MODE_SYSMEM :
                     forceGmem   ? NM_RENDER_MODE_GMEM :
                     ((_rtWidth >= 64u && _rtHeight >= 64u) ? NM_RENDER_MODE_GMEM : NM_RENDER_MODE_SYSMEM);

    _vpScissor = NmViewportScissorPayload{};
    _vpScissor.width          = static_cast<float>(_rtWidth);
    _vpScissor.height         = static_cast<float>(_rtHeight);
    _vpScissor.znear          = 0.0f;
    _vpScissor.zfar           = 1.0f;
    _vpScissor.scissor_w      = _rtWidth;
    _vpScissor.scissor_h      = _rtHeight;
    _vpScissor.viewport_count = 1u;
    _vpDirty = NO; // pm4-a830 initializes full-RT viewport/scissor on BEGIN_PASS; keeps GMEM IB2 active!

    _batch.reset(1ULL, 1ULL, true);
    if (colorCount > 0u || rp.has_depth_stencil) {
        _batch.beginRenderPass(rp);
    }
    return self;
}

- (id<MTLDevice>)device { return [_cmdBuf device]; }

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state {
    if (_ended || !state) return;
    A830DirectMetalRenderPipeline *pso = reinterpret_cast<A830DirectMetalRenderPipeline *>(state);
    _pipeline = pso;
    _pipeBound = NO;
    [_cmdBuf retainResourceIfNeeded:pso];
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
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (rects && count > 0) [self setScissorRect:rects[0]];
}

- (void)setCullMode:(MTLCullMode)cullMode {
    if (_ended) return;
    _cullMode = (cullMode == MTLCullModeFront) ? NM_CULL_FRONT :
                (cullMode == MTLCullModeBack)  ? NM_CULL_BACK : NM_CULL_NONE;
    _batch.setCullAndFrontFace(_cullMode, _frontCw ? true : false);
}

- (void)setFrontFacingWinding:(MTLWinding)winding {
    if (_ended) return;
    _frontCw = (winding == MTLWindingClockwise) ? YES : NO;
    _batch.setCullAndFrontFace(_cullMode, _frontCw ? true : false);
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)mode { (void)mode; }

- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {
    if (_ended || !state) return;
    A830DirectMetalDepthStencilState *ds = reinterpret_cast<A830DirectMetalDepthStencilState *>(state);
    _dsPayload = ds->_payload;
    _dsPayload.stencil_ref = (_stencilRefFront & 0xFFu) | ((_stencilRefBack & 0xFFu) << 8u);
    _hasDsState = YES;
    _batch.setDepthStencilState(_dsPayload);
    [_cmdBuf retainResourceIfNeeded:ds];
}

- (void)setStencilReferenceValue:(uint32_t)referenceValue {
    [self setStencilFrontReferenceValue:referenceValue backReferenceValue:referenceValue];
}

- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue
                   backReferenceValue:(uint32_t)backReferenceValue {
    if (_ended) return;
    _stencilRefFront = frontReferenceValue & 0xFFu;
    _stencilRefBack  = backReferenceValue & 0xFFu;
    if (_hasDsState) {
        _dsPayload.stencil_ref = _stencilRefFront | (_stencilRefBack << 8u);
        _batch.setDepthStencilState(_dsPayload);
    }
}

- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    if (!_ended) _batch.setBlendColor(r, g, b, a);
}

- (void)setVertexBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buf);
    _vsBufBaseIovas[idx] = b ? [b a830Iova] : 0ULL;
    _vsBufBaseSizes[idx] = b ? b->_length : 0ULL;
    _vsBufIovas[idx] = _vsBufBaseIovas[idx] ? (_vsBufBaseIovas[idx] + off) : 0ULL;
    _vsBufSizes[idx] = (_vsBufBaseSizes[idx] > off) ? (_vsBufBaseSizes[idx] - off) : 0ULL;
    [_cmdBuf retainResourceIfNeeded:b];
}

- (void)setVertexBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32 || _vsBufBaseIovas[idx] == 0ULL) return;
    _vsBufIovas[idx] = _vsBufBaseIovas[idx] + off;
    _vsBufSizes[idx] = (_vsBufBaseSizes[idx] > off) ? (_vsBufBaseSizes[idx] - off) : 0ULL;
}

- (void)setVertexBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32 || !bytes || length == 0) return;
    const uint64_t va = [_cmdBuf->_queue stageInlineBytes:bytes length:length];
    _vsBufBaseIovas[idx] = va;
    _vsBufBaseSizes[idx] = length;
    _vsBufIovas[idx] = va;
    _vsBufSizes[idx] = length;
}

- (void)setFragmentBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buf);
    _fsBufBaseIovas[idx] = b ? [b a830Iova] : 0ULL;
    _fsBufBaseSizes[idx] = b ? b->_length : 0ULL;
    _fsBufIovas[idx] = _fsBufBaseIovas[idx] ? (_fsBufBaseIovas[idx] + off) : 0ULL;
    _fsBufSizes[idx] = (_fsBufBaseSizes[idx] > off) ? (_fsBufBaseSizes[idx] - off) : 0ULL;
    [_cmdBuf retainResourceIfNeeded:b];
}

- (void)setFragmentBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32 || _fsBufBaseIovas[idx] == 0ULL) return;
    _fsBufIovas[idx] = _fsBufBaseIovas[idx] + off;
    _fsBufSizes[idx] = (_fsBufBaseSizes[idx] > off) ? (_fsBufBaseSizes[idx] - off) : 0ULL;
}

- (void)setFragmentBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32 || !bytes || length == 0) return;
    const uint64_t va = [_cmdBuf->_queue stageInlineBytes:bytes length:length];
    _fsBufBaseIovas[idx] = va;
    _fsBufBaseSizes[idx] = length;
    _fsBufIovas[idx] = va;
    _fsBufSizes[idx] = length;
}

- (void)setVertexTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32) return;
    _vsTextures[idx] = reinterpret_cast<A830DirectMetalTexture *>(tex);
    [_cmdBuf retainResourceIfNeeded:tex];
}

- (void)setFragmentTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32) return;
    _fsTextures[idx] = reinterpret_cast<A830DirectMetalTexture *>(tex);
    [_cmdBuf retainResourceIfNeeded:tex];
}

- (void)setFragmentTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentTexture:textures[i] atIndex:range.location + i];
    }
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)idx {
    if (_ended || idx >= 16) return;
    _vsSamplers[idx] = reinterpret_cast<A830DirectMetalSampler *>(sampler);
    [_cmdBuf retainResourceIfNeeded:sampler];
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)idx {
    if (_ended || idx >= 16) return;
    _fsSamplers[idx] = reinterpret_cast<A830DirectMetalSampler *>(sampler);
    [_cmdBuf retainResourceIfNeeded:sampler];
}

- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
    }
}

- (void)textureBarrier {
    if (!_ended) _batch.barrier(0xFu);
}

- (void)prepareDrawState {
    if (!_pipeline || !_pipeline->_hasRealShaders) return;
    if (!_pipeBound) {
        _batch.bindRenderPipeline(_pipeline->_pipeBundle);
        if (_pipeline->_vsConstsUboIdx >= 0 && _pipeline->_vsConstDataSize > 0u) {
            _batch.setShaderUbo(0u /* VS */, static_cast<uint32_t>(_pipeline->_vsConstsUboIdx),
                                _pipeline->_vsBo.iova + _pipeline->_vsConstDataOffset,
                                _pipeline->_vsConstDataSize);
        }
        if (!_pipeline->_vsImmWords.empty()) {
            _batch.setGraphicsConstants(0u /* VS */, _pipeline->_vsImmOffsetVec4,
                                        _pipeline->_vsImmWords.data(),
                                        static_cast<uint32_t>(_pipeline->_vsImmWords.size()));
        }
        if (_pipeline->_fsConstsUboIdx >= 0 && _pipeline->_fsConstDataSize > 0u) {
            _batch.setShaderUbo(4u /* FS */, static_cast<uint32_t>(_pipeline->_fsConstsUboIdx),
                                _pipeline->_fsBo.iova + _pipeline->_fsConstDataOffset,
                                _pipeline->_fsConstDataSize);
        }
        if (!_pipeline->_fsImmWords.empty()) {
            _batch.setGraphicsConstants(4u /* FS */, _pipeline->_fsImmOffsetVec4,
                                        _pipeline->_fsImmWords.data(),
                                        static_cast<uint32_t>(_pipeline->_fsImmWords.size()));
        }
        _pipeBound = YES;
    }
    if (_vpDirty) {
        _batch.setViewportScissor(_vpScissor);
        _vpDirty = NO;
    }

    auto packStageBindless = [&](uint32_t descSet,
                                 const std::vector<NmAirBinding> &bindings,
                                 const std::vector<NmAirInlineSamplerInfo> &inlineSmps,
                                 uint32_t maxSlot,
                                 const uint64_t bufIovas[32],
                                 const uint64_t bufSizes[32],
                                 A830DirectMetalTexture *const textures[32],
                                 A830DirectMetalSampler *const samplers[16]) {
        if (bindings.empty() && inlineSmps.empty()) return;
        const uint32_t numSlots = (maxSlot + 1u) < 32u ? 32u : (maxSlot + 1u);
        void *slabCpu = nullptr;
        const uint64_t slabIova = [_cmdBuf->_queue allocScratchSlab:(numSlots * 64u) outCpuPtr:&slabCpu];
        if (!slabIova || !slabCpu) return;
        auto *slots = reinterpret_cast<uint32_t *>(slabCpu);

        for (const auto &b : bindings) {
            if (b.desc_set != descSet || b.desc_slot >= numSlots) continue;
            uint32_t *dstDw = slots + b.desc_slot * 16u;
            if (b.kind == NM_AIR_BIND_BUFFER_CONSTANT && b.metal_index < 32u) {
                const uint64_t va = bufIovas[b.metal_index];
                uint64_t sz = bufSizes[b.metal_index];
                if (va) {
                    if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                    (void)nm_a830_pack_ubo_descriptor(va, sz, dstDw);
                }
            } else if (b.kind == NM_AIR_BIND_BUFFER_DEVICE && b.metal_index < 32u) {
                const uint64_t va = bufIovas[b.metal_index];
                uint64_t sz = bufSizes[b.metal_index];
                if (va) {
                    if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                    (void)nm_a830_pack_buffer_descriptor(va, sz, dstDw);
                }
            } else if (b.kind == NM_AIR_BIND_TEXTURE && b.metal_index < 32u) {
                A830DirectMetalTexture *t = textures[b.metal_index];
                if (t) {
                    [t a830PackTextureDescriptor:dstDw];
                } else {
                    (void)nm_a830_pack_null_texture_descriptor(dstDw);
                }
            } else if (b.kind == NM_AIR_BIND_SAMPLER && b.metal_index < 16u) {
                A830DirectMetalSampler *s = samplers[b.metal_index];
                if (s) {
                    std::memcpy(dstDw, s->_hwDesc, sizeof(uint32_t) * 16u);
                } else {
                    NmA830SamplerDescParams defS{};
                    defS.min_filter = 1u; defS.mag_filter = 1u; defS.max_anisotropy = 1u;
                    defS.addr_s = 1u; defS.addr_t = 1u; defS.addr_r = 1u; defS.lod_max_clamp = 16.0f;
                    (void)nm_a830_pack_sampler_descriptor(&defS, dstDw);
                }
            }
        }
        for (const auto &is : inlineSmps) {
            if (is.desc_set != descSet || is.desc_slot >= numSlots) continue;
            NmA830SamplerDescParams sp{};
            sp.min_filter          = is.min_filter;
            sp.mag_filter          = is.mag_filter;
            sp.mip_filter          = is.mip_filter;
            sp.max_anisotropy      = is.max_anisotropy ? is.max_anisotropy : 1u;
            sp.addr_s              = is.address_s;
            sp.addr_t              = is.address_t;
            sp.addr_r              = is.address_r;
            sp.compare_enable      = (is.compare_func < 8u) ? 1u : 0u;
            sp.compare_func        = is.compare_func;
            sp.unnormalized_coords = is.unnormalized_coords;
            sp.border_color        = is.border_color;
            sp.lod_min_clamp       = is.lod_min;
            sp.lod_max_clamp       = is.lod_max;
            (void)nm_a830_pack_sampler_descriptor(&sp, slots + is.desc_slot * 16u);
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        _batch.setGraphicsBindless(descSet, slabIova);
    };

    packStageBindless(0u, _pipeline->_vsBindings, _pipeline->_vsInlineSamplers,
                      _pipeline->_vsMaxDescSlot, _vsBufIovas, _vsBufSizes, _vsTextures, _vsSamplers);
    packStageBindless(1u, _pipeline->_fsBindings, _pipeline->_fsInlineSamplers,
                      _pipeline->_fsMaxDescSlot, _fsBufIovas, _fsBufSizes, _fsTextures, _fsSamplers);

    // Emit VFD vertex buffers + attribute fetch descriptors if PSO uses [[stage_in]] vertexDescriptor
    if (!_pipeline->_vfdAttrs.empty() && !_pipeline->_vfdBindings.empty()) {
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
            _batch.setVertexBuffers(vi);
        }
    }
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:1 baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instCount baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount baseInstance:(NSUInteger)baseInst {
    if (_ended || !_pipeline || !_pipeline->_hasRealShaders || count == 0 || instCount == 0) return;
    [self prepareDrawState];
    _batch.drawPrimitives(a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)),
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
                instanceCount:(NSUInteger)instCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    if (_ended || !_pipeline || !_pipeline->_hasRealShaders || !indexBuffer || indexCount == 0 || instCount == 0) return;
    A830DirectMetalBuffer *ib = reinterpret_cast<A830DirectMetalBuffer *>(indexBuffer);
    [_cmdBuf retainResourceIfNeeded:ib];
    [self prepareDrawState];
    const uint64_t va = [ib a830Iova] + indexBufferOffset;
    const uint64_t sz = (ib->_length > indexBufferOffset) ? (ib->_length - indexBufferOffset) : 0ULL;
    _batch.drawIndexedPrimitives(va, sz,
                                 a830::pm4::mtlPrimTypeToNm(static_cast<uint32_t>(type)),
                                 (indexType == MTLIndexTypeUInt32) ? NM_INDEX_TYPE_UINT32 : NM_INDEX_TYPE_UINT16,
                                 static_cast<uint32_t>(indexCount),
                                 static_cast<uint32_t>(instCount),
                                 static_cast<int32_t>(baseVertex),
                                 static_cast<uint32_t>(baseInstance));
    _hasDraws = YES;
}

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    _batch.endRenderPass();

    if (!_batch.empty()) {
        std::vector<uint8_t> batchBytes;
        _batch.build(batchBytes, false);

        NmPm4EmitConfig cfg{};
        cfg.max_dwords_per_ib  = 65536u;
        cfg.max_bo_refs_per_ib = 512u;
        cfg.max_relocs_per_ib  = 512u;
        cfg.max_segments       = 16u;
        cfg.chip_id            = NM_ADRENO830_CHIP_ID;
        cfg.flags              = NM_PM4_EMIT_FLAG_GMEM_IB2 | NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;

        NmPm4SegmentedResult res{};
        const NmEmitStatus st = nm_pm4_a830_emit_batch_inprocess_borrowed(
            batchBytes.data(), batchBytes.size(), 1ULL, &cfg, &res);
        if (st == NM_EMIT_OK && res.words && res.word_count > 0u) {
            uint64_t ib2BaseIova = 0ULL;
            if (res.ib2_words && res.ib2_word_count > 0u) {
                auto ib2Slice = [_cmdBuf->_queue allocIbSlice:res.ib2_word_count];
                if (ib2Slice.valid()) {
                    std::memcpy(ib2Slice.cpuPtr, res.ib2_words, res.ib2_word_count * sizeof(uint32_t));
                    ib2BaseIova = ib2Slice.iova;
                }
            }
            for (uint32_t si = 0u; si < res.segment_count; ++si) {
                const auto &seg = res.segments[si];
                if (seg.word_count == 0u) continue;
                auto ib1Slice = [_cmdBuf->_queue allocIbSlice:seg.word_count];
                if (!ib1Slice.valid()) continue;
                std::memcpy(ib1Slice.cpuPtr, res.words + seg.word_offset, seg.word_count * sizeof(uint32_t));
                // Patch any IB2 references falling within this segment
                if (ib2BaseIova != 0ULL && res.ib2_patches && res.ib2_patch_count > 0u) {
                    for (uint32_t pi = 0u; pi < res.ib2_patch_count; ++pi) {
                        const auto &p = res.ib2_patches[pi];
                        if (p.segment_index != si) continue;
                        if (p.ib1_word_offset >= seg.word_offset &&
                            (p.ib1_word_offset - seg.word_offset + 1u) < seg.word_count) {
                            const uint32_t localOff = p.ib1_word_offset - seg.word_offset;
                            const uint64_t target = ib2BaseIova + static_cast<uint64_t>(p.ib2_word_offset) * 4ULL;
                            ib1Slice.cpuPtr[localOff + 0u] = static_cast<uint32_t>(target & 0xFFFFFFFFULL);
                            ib1Slice.cpuPtr[localOff + 1u] = static_cast<uint32_t>(target >> 32);
                        }
                    }
                }
                A830RecordedIb rec{};
                rec.ib1Iova   = ib1Slice.iova;
                rec.ib1Dwords = seg.word_count;
                [_cmdBuf appendIb:rec];
            }
        } else {
            fprintf(stderr, "[A830DirectMetal] pm4-a830 emit failed st=%d detail=%s\n",
                    static_cast<int>(st), nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "(null)");
        }
        nm_pm4_a830_release_borrowed();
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

    // Initialize pure C++20 Gen8 AIR -> NIR -> static Mesa 26.3.3 ir3 compiler (0x44050001)
    _nmAirCompiler = nullptr;
    (void)nm_air_compiler_create(NM_AIR_CHIP_ADRENO_830, &_nmAirCompiler);
    const char *envCache = std::getenv("A830_AIR_CACHE_DIR");
    if (envCache && envCache[0] != '\0') {
        _airCacheDir = envCache;
    } else {
        NSString *tmpDir = NSTemporaryDirectory();
        if (tmpDir && tmpDir.length > 0) {
            _airCacheDir = std::string([tmpDir UTF8String]) + "/a830_air_cache";
        } else {
            _airCacheDir = "/private/var/tmp/a830_air_cache";
        }
    }
    return self;
}

- (void)dealloc {
    auto &io = a830::iokit::api();
    if (_nmAirCompiler) {
        nm_air_compiler_destroy(_nmAirCompiler);
        _nmAirCompiler = nullptr;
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
    if (s) {
        s->_device = self;
        NmA830SamplerDescParams sp{};
        auto mapAddr = [](MTLSamplerAddressMode m) -> uint32_t {
            switch (m) {
            case MTLSamplerAddressModeRepeat:              return 2u;
            case MTLSamplerAddressModeMirrorRepeat:        return 3u;
            case MTLSamplerAddressModeClampToZero:         return 0u;
            default:                                       return 1u; // ClampToEdge
            }
        };
        sp.min_filter          = (desc.minFilter == MTLSamplerMinMagFilterLinear) ? 1u : 0u;
        sp.mag_filter          = (desc.magFilter == MTLSamplerMinMagFilterLinear) ? 1u : 0u;
        sp.mip_filter          = (desc.mipFilter == MTLSamplerMipFilterLinear) ? 2u :
                                 (desc.mipFilter == MTLSamplerMipFilterNearest) ? 1u : 0u;
        sp.max_anisotropy      = desc.maxAnisotropy ? static_cast<uint32_t>(desc.maxAnisotropy) : 1u;
        sp.addr_s              = mapAddr(desc.sAddressMode);
        sp.addr_t              = mapAddr(desc.tAddressMode);
        sp.addr_r              = mapAddr(desc.rAddressMode);
        sp.compare_enable      = (desc.compareFunction != MTLCompareFunctionNever) ? 1u : 0u;
        sp.compare_func        = a830::pm4::mtlCompareFuncToNm(static_cast<uint32_t>(desc.compareFunction));
        sp.unnormalized_coords = desc.normalizedCoordinates ? 0u : 1u;
        sp.lod_min_clamp       = desc.lodMinClamp;
        sp.lod_max_clamp       = desc.lodMaxClamp;
        s->_params = sp;
        (void)nm_a830_pack_sampler_descriptor(&sp, s->_hwDesc);
    }
    return reinterpret_cast<id<MTLSamplerState>>(s);
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)desc {
    A830DirectMetalDepthStencilState *ds = [[A830DirectMetalDepthStencilState alloc] initWithDevice:reinterpret_cast<id<MTLDevice>>(self) depthStencilDescriptor:desc];
    if (ds && desc) {
        ds->_device      = self;
        ds->_writesDepth = desc.depthWriteEnabled;
        ds->_payload = NmDepthStencilPayload{};
        ds->_payload.depth_test_enable  = (desc.depthCompareFunction != MTLCompareFunctionAlways || desc.depthWriteEnabled) ? 1u : 0u;
        ds->_payload.depth_write_enable = desc.depthWriteEnabled ? 1u : 0u;
        ds->_payload.depth_compare_func = a830::pm4::mtlCompareFuncToNm(static_cast<uint32_t>(desc.depthCompareFunction));

        MTLStencilDescriptor *front = desc.frontFaceStencil;
        MTLStencilDescriptor *back  = desc.backFaceStencil;
        const bool hasFront = (front != nil &&
                               (front.stencilCompareFunction != MTLCompareFunctionAlways ||
                                front.stencilFailureOperation != MTLStencilOperationKeep ||
                                front.depthFailureOperation != MTLStencilOperationKeep ||
                                front.depthStencilPassOperation != MTLStencilOperationKeep));
        const bool hasBack  = (back != nil &&
                               (back.stencilCompareFunction != MTLCompareFunctionAlways ||
                                back.stencilFailureOperation != MTLStencilOperationKeep ||
                                back.depthFailureOperation != MTLStencilOperationKeep ||
                                back.depthStencilPassOperation != MTLStencilOperationKeep));
        if (hasFront || hasBack) {
            ds->_payload.stencil_enable = 1u;
            uint32_t fRead = 0xFFu, fWrite = 0xFFu, bRead = 0xFFu, bWrite = 0xFFu;
            if (front) {
                ds->_payload.stencil_front_word = a830::pm4::packNmStencilWord(
                    a830::pm4::mtlCompareFuncToNm(static_cast<uint32_t>(front.stencilCompareFunction)),
                    static_cast<uint32_t>(front.stencilFailureOperation),
                    static_cast<uint32_t>(front.depthStencilPassOperation),
                    static_cast<uint32_t>(front.depthFailureOperation));
                fRead  = front.readMask & 0xFFu;
                fWrite = front.writeMask & 0xFFu;
            }
            if (back) {
                ds->_payload.stencil_back_word = a830::pm4::packNmStencilWord(
                    a830::pm4::mtlCompareFuncToNm(static_cast<uint32_t>(back.stencilCompareFunction)),
                    static_cast<uint32_t>(back.stencilFailureOperation),
                    static_cast<uint32_t>(back.depthStencilPassOperation),
                    static_cast<uint32_t>(back.depthFailureOperation));
                bRead  = back.readMask & 0xFFu;
                bWrite = back.writeMask & 0xFFu;
            }
            ds->_payload.stencil_read_write_mask =
                fRead | (bRead << 8u) | (fWrite << 16u) | (bWrite << 24u);
        }
    }
    return reinterpret_cast<id<MTLDepthStencilState>>(ds);
}

// ---- Compute Pipeline State (Full C++20 Gen8 nm_air + Format-v3 Cache + Pre-Baked PM4) ----
- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                             error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    if (!computeFunction || !_nmAirCompiler || !_boConn) {
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                     userInfo:@{NSLocalizedDescriptionKey: @"Missing computeFunction, Gen8 nm_air compiler, or A830DirectService"}];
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

    NmAirCompiledShader compiled{};
    int cacheHit = 0;
    {
        std::lock_guard<std::mutex> g(_ir3Lock);
        NmAirCompileRequest req{};
        req.bitcode_bytes = reinterpret_cast<const uint8_t *>(bc.bytes);
        req.bitcode_size  = bc.length;
        req.function_name = computeFunction.name ? [computeFunction.name UTF8String] : nullptr;
        req.flags         = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;

        const char *cacheDir = _airCacheDir.empty() ? nullptr : _airCacheDir.c_str();
        const NmAirStatus st = nm_air_compile_cached(_nmAirCompiler, cacheDir, &req, &compiled, &cacheHit);
        if (st != NM_AIR_OK || !compiled.ir3_bytes || compiled.ir3_byte_count == 0u) {
            NSString *detail = compiled.error_detail_utf8
                ? [NSString stringWithUTF8String:compiled.error_detail_utf8]
                : @"nm_air_compile_cached failed";
            nm_air_shader_free(&compiled);
            if (error) {
                *error = [NSError errorWithDomain:@"A830DirectMetal" code:static_cast<NSInteger>(st)
                                         userInfo:@{NSLocalizedDescriptionKey: detail}];
            }
            return nil;
        }
    }

    // Gen8 errata verification gate (single wave64, <= 32 KiB SLM, <= 511 constlen)
    {
        NmAirGen8ShaderDesc edesc{};
        edesc.chip_id                       = NM_AIR_CHIP_ADRENO_830;
        edesc.double_threadsize             = (compiled.reflection.flags & NM_AIR_REFL_DOUBLE_THREADSIZE) ? 1u : 0u;
        edesc.wave_size                     = compiled.reflection.subgroup_size ? compiled.reflection.subgroup_size : 64u;
        edesc.shared_size_bytes             = compiled.reflection.shared_size_bytes;
        edesc.addr_delay_slots              = NM_AIR_GEN8_MIN_ADDR_DELAY_SLOTS;
        edesc.dpacc_delay_slots             = NM_AIR_GEN8_MIN_DPACC_DELAY_SLOTS;
        edesc.delay_alu_to_alu              = NM_AIR_GEN8_ALU_TO_ALU_DELAY;
        edesc.delay_non_alu                 = NM_AIR_GEN8_NON_ALU_DELAY;
        edesc.delay_cat3_src2_read          = NM_AIR_GEN8_CAT3_SRC2_READ;
        edesc.has_cat4_rpt                  = 0u;
        edesc.has_efu_ops                   = 0u;
        edesc.uses_gen8_efu                 = 1u;
        edesc.uses_non_bindless_ldc         = 0u;
        edesc.constlen_vec4s                = compiled.reflection.constlen_vec4s;
        edesc.uses_cubemap                  = 0u;
        edesc.cube_coord_sanitized          = 1u;
        edesc.has_fp16_deriv                = 0u;
        edesc.ssbo_max_bytes                = 0ULL;
        edesc.ssbo_desc_dw4_to_15_zero      = 1u;
        char errBuf[256]{};
        if (nm_air_gen8_verify_shader_errata(&edesc, errBuf, sizeof(errBuf)) != 0) {
            nm_air_shader_free(&compiled);
            if (error) {
                *error = [NSError errorWithDomain:@"A830DirectMetal" code:3
                                         userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:errBuf]}];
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
        nm_air_shader_free(&compiled);
        return nil;
    }
    const NmAirReflection &r = compiled.reflection;
    pso->_device                 = self;
    pso->_conn                   = _boConn;
    pso->_ctxHandle              = _boCtxHandle;
    pso->_kernelName             = computeFunction.name;
    pso->_sharedBytes            = r.shared_size_bytes;
    pso->_csNumWorkgroupsConstId = r.cs_num_workgroups_constid;
    pso->_csWgSizeConstId        = r.cs_wgsize_constid;
    pso->_constsUboIdx           = r.consts_ubo_idx;
    pso->_constantDataOffset     = r.constant_data_offset;
    pso->_constantDataSize       = r.constant_data_size;
    pso->_immConstOffsetVec4     = r.imm_const_offset_vec4;
    pso->_usesBindless           = (r.flags & NM_AIR_REFL_USES_BINDLESS) ? YES : NO;
    pso->_cacheHit               = (cacheHit != 0) ? YES : NO;
    if (r.imm_words && r.imm_word_count > 0u) {
        pso->_immWords.assign(r.imm_words, r.imm_words + r.imm_word_count);
    }
    pso->_bufSlotMask = 0u;
    pso->_maxBufSlot  = 0u;
    pso->_maxDescSlot = 0u;
    if (r.bindings && r.binding_count > 0u) {
        pso->_bindings.assign(r.bindings, r.bindings + r.binding_count);
        for (const auto &b : pso->_bindings) {
            if (b.metal_index < 32u) {
                pso->_bufSlotMask |= (1u << b.metal_index);
                if (b.metal_index + 1u > pso->_maxBufSlot) pso->_maxBufSlot = b.metal_index + 1u;
            }
            if (b.desc_set == 0u && b.desc_slot > pso->_maxDescSlot) {
                pso->_maxDescSlot = b.desc_slot;
            }
        }
    }

    // Upload 128B-aligned Adreno 830v2 Gen8 ISA into GPU BO
    if (!a830AllocBo(_boConn, _boCtxHandle, compiled.ir3_byte_count, A830_BO_CPU_MAP, pso->_shaderBo) ||
        !a830AllocBo(_boConn, _boCtxHandle, 4096ULL, A830_BO_CPU_MAP | A830_BO_IB1, pso->_pm4Bo)) {
        nm_air_shader_free(&compiled);
        return nil;
    }
    std::memcpy(pso->_shaderBo.cpuPtr, compiled.ir3_bytes, compiled.ir3_byte_count);

    a830::gen8::ComputePipelineHwDesc hw{};
    hw.shaderIova         = pso->_shaderBo.iova;
    hw.instrlenBlocks     = r.instrlen_blocks;
    hw.constlenVec4s      = r.constlen_vec4s;
    hw.maxFullReg         = static_cast<uint32_t>(r.max_full_reg);
    hw.maxHalfReg         = static_cast<uint32_t>(r.max_half_reg);
    hw.branchstack        = r.branchstack;
    hw.sharedBytes        = r.shared_size_bytes;
    hw.localIdRegId       = r.cs_local_id_regid;
    hw.wgIdRegId          = r.cs_wgid_constid;
    hw.wgSizeConstId      = a830::gen8::kInvalidRegId; // Driver params uploaded to ST6_CONSTANTS
    hw.wgOffsetConstId    = a830::gen8::kInvalidRegId;
    hw.linearLocalIdRegId = a830::gen8::kInvalidRegId;
    hw.bindlessMask       = pso->_usesBindless ? 1u : 0u;
    hw.nSamp              = r.num_samp;
    hw.nUav               = r.num_uavs;
    hw.earlyPreamble      = (r.flags & NM_AIR_REFL_EARLY_PREAMBLE) != 0u;
    hw.mergedRegs         = (r.flags & NM_AIR_REFL_MERGED_REGS) != 0u;
    hw.pvtMemPerWave      = (r.flags & NM_AIR_REFL_PVTMEM_PER_WAVE) != 0u;
    hw.forceLinearDisp    = (r.flags & NM_AIR_REFL_CS_FORCE_LINEAR) != 0u;
    hw.roundRobinMode     = (r.flags & NM_AIR_REFL_CS_ROUND_ROBIN) != 0u;
    pso->_hwDesc = hw;

    // Pre-bake SP_CS_* static PM4 state block once into pso->_pm4Bo!
    a830::pm4::Pm4Writer pw(reinterpret_cast<uint32_t *>(pso->_pm4Bo.cpuPtr), 1024u);
    a830::gen8::emitA830ComputePipeline(pw, hw);
    pso->_pm4Dwords = pw.dwordsWritten();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    nm_air_shader_free(&compiled);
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

// ---- Render Pipeline State (Real Gen8 VS+FS nm_air + VPC Linkage + Format-v3 Cache) ----
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)desc
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                             error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    if (!desc) return nil;

    NmAirCompiledShader vsShader{};
    NmAirCompiledShader fsShader{};
    int vsCacheHit = 0;
    int fsCacheHit = 0;
    bool hasVs = false;
    bool hasFs = false;
    NmAirVsFsLinkage linkage{};

    id<MTLFunction> vsFn = desc.vertexFunction;
    id<MTLFunction> fsFn = desc.fragmentFunction;
    NSData *vsBc = (vsFn && [vsFn respondsToSelector:@selector(bitcodeData)])
                       ? [static_cast<id>(vsFn) bitcodeData] : nil;
    NSData *fsBc = (fsFn && [fsFn respondsToSelector:@selector(bitcodeData)])
                       ? [static_cast<id>(fsFn) bitcodeData] : nil;

    if ((vsBc && vsBc.length >= 4) || (fsBc && fsBc.length >= 4)) {
        if (!_nmAirCompiler) {
            if (error) {
                *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                         userInfo:@{NSLocalizedDescriptionKey: @"Gen8 nm_air compiler unavailable"}];
            }
            return nil;
        }
        std::lock_guard<std::mutex> g(_ir3Lock);
        const char *cacheDir = _airCacheDir.empty() ? nullptr : _airCacheDir.c_str();
        if (vsBc && vsBc.length >= 4) {
            NmAirCompileRequest req{};
            req.bitcode_bytes = reinterpret_cast<const uint8_t *>(vsBc.bytes);
            req.bitcode_size  = vsBc.length;
            req.function_name = vsFn.name ? [vsFn.name UTF8String] : nullptr;
            req.flags         = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;
            const NmAirStatus st = nm_air_compile_cached(_nmAirCompiler, cacheDir, &req, &vsShader, &vsCacheHit);
            if (st != NM_AIR_OK || !vsShader.ir3_bytes || vsShader.ir3_byte_count == 0u) {
                NSString *detail = vsShader.error_detail_utf8
                    ? [NSString stringWithUTF8String:vsShader.error_detail_utf8]
                    : @"VS nm_air_compile_cached failed";
                nm_air_shader_free(&vsShader);
                if (error) {
                    *error = [NSError errorWithDomain:@"A830DirectMetal" code:static_cast<NSInteger>(st)
                                             userInfo:@{NSLocalizedDescriptionKey: detail}];
                }
                return nil;
            }
            hasVs = true;
        }
        if (fsBc && fsBc.length >= 4) {
            NmAirCompileRequest req{};
            req.bitcode_bytes = reinterpret_cast<const uint8_t *>(fsBc.bytes);
            req.bitcode_size  = fsBc.length;
            req.function_name = fsFn.name ? [fsFn.name UTF8String] : nullptr;
            req.flags         = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS | NM_AIR_FLAG_FS_DESC_SET_1;
            const NmAirStatus st = nm_air_compile_cached(_nmAirCompiler, cacheDir, &req, &fsShader, &fsCacheHit);
            if (st != NM_AIR_OK || !fsShader.ir3_bytes || fsShader.ir3_byte_count == 0u) {
                NSString *detail = fsShader.error_detail_utf8
                    ? [NSString stringWithUTF8String:fsShader.error_detail_utf8]
                    : @"FS nm_air_compile_cached failed";
                nm_air_shader_free(&vsShader);
                nm_air_shader_free(&fsShader);
                if (error) {
                    *error = [NSError errorWithDomain:@"A830DirectMetal" code:static_cast<NSInteger>(st)
                                             userInfo:@{NSLocalizedDescriptionKey: detail}];
                }
                return nil;
            }
            hasFs = true;
        }
        if (hasVs && hasFs) {
            const NmAirStatus lst = nm_air_link_vs_fs(&vsShader.reflection, &fsShader.reflection, &linkage);
            if (lst != NM_AIR_OK) {
                nm_air_shader_free(&vsShader);
                nm_air_shader_free(&fsShader);
                if (error) {
                    *error = [NSError errorWithDomain:@"A830DirectMetal" code:static_cast<NSInteger>(lst)
                                             userInfo:@{NSLocalizedDescriptionKey: @"nm_air_link_vs_fs failed"}];
                }
                return nil;
            }
        }
    }

    A830DirectMetalRenderPipeline *pso =
        [[A830DirectMetalRenderPipeline alloc] initWithDevice:reinterpret_cast<id<MTLDevice>>(self)
                                      pipelineStateDescriptor:desc];
    if (!pso) {
        nm_air_shader_free(&vsShader);
        nm_air_shader_free(&fsShader);
        return nil;
    }
    pso->_device     = self;
    pso->_conn       = _boConn;
    pso->_ctxHandle  = _boCtxHandle;
    pso->_linkage    = linkage;
    pso->_vsCacheHit = vsCacheHit ? YES : NO;
    pso->_fsCacheHit = fsCacheHit ? YES : NO;
    pso->_vsConstsUboIdx = -1;
    pso->_fsConstsUboIdx = -1;

    if (_boConn && _boCtxHandle) {
        if (hasVs && a830AllocBo(_boConn, _boCtxHandle, vsShader.ir3_byte_count, A830_BO_CPU_MAP, pso->_vsBo)) {
            std::memcpy(pso->_vsBo.cpuPtr, vsShader.ir3_bytes, vsShader.ir3_byte_count);
            pso->_vsIr3Bytes = static_cast<uint32_t>(vsShader.ir3_byte_count);
            const auto &vr = vsShader.reflection;
            pso->_vsConstsUboIdx    = vr.consts_ubo_idx;
            pso->_vsConstDataOffset = vr.constant_data_offset;
            pso->_vsConstDataSize   = vr.constant_data_size;
            pso->_vsImmOffsetVec4   = vr.imm_const_offset_vec4;
            if (vr.imm_words && vr.imm_word_count > 0u) {
                pso->_vsImmWords.assign(vr.imm_words, vr.imm_words + vr.imm_word_count);
            }
            if (vr.bindings && vr.binding_count > 0u) {
                pso->_vsBindings.assign(vr.bindings, vr.bindings + vr.binding_count);
                for (const auto &b : pso->_vsBindings) {
                    if (b.desc_set == 0u && b.desc_slot > pso->_vsMaxDescSlot) pso->_vsMaxDescSlot = b.desc_slot;
                }
            }
            if (vr.inline_samplers && vr.inline_sampler_count > 0u) {
                pso->_vsInlineSamplers.assign(vr.inline_samplers, vr.inline_samplers + vr.inline_sampler_count);
                for (const auto &is : pso->_vsInlineSamplers) {
                    if (is.desc_set == 0u && is.desc_slot > pso->_vsMaxDescSlot) pso->_vsMaxDescSlot = is.desc_slot;
                }
            }
            // Capture MTLVertexDescriptor -> compact VFD bindings + attributes matching ir3 VS inputs
            if (desc.vertexDescriptor && vr.inputs && vr.input_count > 0u) {
                MTLVertexDescriptor *vd = desc.vertexDescriptor;
                int32_t metalToBinding[32];
                for (int i = 0; i < 32; ++i) metalToBinding[i] = -1;
                for (uint32_t ii = 0u; ii < vr.input_count; ++ii) {
                    const auto &inSlot = vr.inputs[ii];
                    if (inSlot.sysval || inSlot.regid == NM_AIR_INVALID_REGID || inSlot.location >= 31u) continue;
                    MTLVertexAttributeDescriptor *ad = vd.attributes[inSlot.location];
                    if (!ad || ad.format == MTLVertexFormatInvalid || ad.bufferIndex >= 31u) continue;
                    const uint32_t nmFmt = a830::pm4::mtlVertexFormatToNm(static_cast<uint32_t>(ad.format));
                    if (nmFmt == NM_VTX_FMT_NONE) continue;
                    const uint32_t mb = static_cast<uint32_t>(ad.bufferIndex);
                    if (metalToBinding[mb] < 0) {
                        if (pso->_vfdBindings.size() >= 16u) continue;
                        MTLVertexBufferLayoutDescriptor *ld = vd.layouts[mb];
                        A830VfdBindingSpec bs{};
                        bs.metalBufferIndex = mb;
                        bs.stride           = ld ? static_cast<uint32_t>(ld.stride) : 0u;
                        bs.stepFunction     = (ld && ld.stepFunction == MTLVertexStepFunctionPerInstance) ? 1u : 0u;
                        metalToBinding[mb]  = static_cast<int32_t>(pso->_vfdBindings.size());
                        pso->_vfdBindings.push_back(bs);
                    }
                    if (pso->_vfdAttrs.size() < 16u) {
                        A830VfdAttrSpec as{};
                        as.bindingSlot = static_cast<uint32_t>(metalToBinding[mb]);
                        as.offset      = static_cast<uint32_t>(ad.offset);
                        as.nmFormat    = nmFmt;
                        as.dstRegid    = inSlot.regid;
                        pso->_vfdAttrs.push_back(as);
                    }
                }
            }
        }
        if (hasFs && a830AllocBo(_boConn, _boCtxHandle, fsShader.ir3_byte_count, A830_BO_CPU_MAP, pso->_fsBo)) {
            std::memcpy(pso->_fsBo.cpuPtr, fsShader.ir3_bytes, fsShader.ir3_byte_count);
            pso->_fsIr3Bytes = static_cast<uint32_t>(fsShader.ir3_byte_count);
            const auto &fr = fsShader.reflection;
            pso->_fsConstsUboIdx    = fr.consts_ubo_idx;
            pso->_fsConstDataOffset = fr.constant_data_offset;
            pso->_fsConstDataSize   = fr.constant_data_size;
            pso->_fsImmOffsetVec4   = fr.imm_const_offset_vec4;
            if (fr.imm_words && fr.imm_word_count > 0u) {
                pso->_fsImmWords.assign(fr.imm_words, fr.imm_words + fr.imm_word_count);
            }
            if (fr.bindings && fr.binding_count > 0u) {
                pso->_fsBindings.assign(fr.bindings, fr.bindings + fr.binding_count);
                for (const auto &b : pso->_fsBindings) {
                    if (b.desc_set == 1u && b.desc_slot > pso->_fsMaxDescSlot) pso->_fsMaxDescSlot = b.desc_slot;
                }
            }
            if (fr.inline_samplers && fr.inline_sampler_count > 0u) {
                pso->_fsInlineSamplers.assign(fr.inline_samplers, fr.inline_samplers + fr.inline_sampler_count);
                for (const auto &is : pso->_fsInlineSamplers) {
                    if (is.desc_set == 1u && is.desc_slot > pso->_fsMaxDescSlot) pso->_fsMaxDescSlot = is.desc_slot;
                }
            }
        }

        if (hasVs && pso->_vsBo.iova != 0ULL) {
            NmRenderPipelineMrtState mrts[8]{};
            uint32_t mrtCount = 0u;
            for (NSUInteger i = 0; i < 8; ++i) {
                MTLRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
                if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
                mrts[i].pixel_format     = a830::pm4::mtlPixelFormatToNm(static_cast<uint32_t>(ca.pixelFormat));
                mrts[i].color_write_mask = static_cast<uint8_t>(ca.writeMask & 0xFu);
                mrts[i].blend_enable     = ca.blendingEnabled ? 1u : 0u;
                mrts[i].src_rgb_factor   = static_cast<uint8_t>(a830::pm4::mtlBlendFactorToNm(static_cast<uint32_t>(ca.sourceRGBBlendFactor)));
                mrts[i].dst_rgb_factor   = static_cast<uint8_t>(a830::pm4::mtlBlendFactorToNm(static_cast<uint32_t>(ca.destinationRGBBlendFactor)));
                mrts[i].rgb_blend_op     = static_cast<uint8_t>(a830::pm4::mtlBlendOpToNm(static_cast<uint32_t>(ca.rgbBlendOperation)));
                mrts[i].src_alpha_factor = static_cast<uint8_t>(a830::pm4::mtlBlendFactorToNm(static_cast<uint32_t>(ca.sourceAlphaBlendFactor)));
                mrts[i].dst_alpha_factor = static_cast<uint8_t>(a830::pm4::mtlBlendFactorToNm(static_cast<uint32_t>(ca.destinationAlphaBlendFactor)));
                mrts[i].alpha_blend_op   = static_cast<uint8_t>(a830::pm4::mtlBlendOpToNm(static_cast<uint32_t>(ca.alphaBlendOperation)));
                mrtCount = static_cast<uint32_t>(i + 1u);
            }
            if (mrtCount == 0u) {
                mrts[0].pixel_format = NM_FMT_BGRA8_UNORM;
                mrts[0].color_write_mask = 0xFu;
                mrtCount = 1u;
            }
            pso->_pipeBundle = a830::pm4::buildNmRenderPipelineBundle(
                pso->_vsBo.iova, vsShader.reflection,
                hasFs ? pso->_fsBo.iova : 0ULL, hasFs ? &fsShader.reflection : nullptr,
                (hasVs && hasFs) ? &linkage : nullptr,
                static_cast<uint32_t>(desc.rasterSampleCount ? desc.rasterSampleCount : 1),
                mrtCount, mrts);
            pso->_hasRealShaders = YES;
        }

        if (a830AllocBo(_boConn, _boCtxHandle, 4096ULL, A830_BO_CPU_MAP | A830_BO_IB1, pso->_pm4Bo)) {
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
    }

    nm_air_shader_free(&vsShader);
    nm_air_shader_free(&fsShader);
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
