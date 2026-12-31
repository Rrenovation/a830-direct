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
#import <objc/message.h>
#import <mach/mach.h>
#import <mach/mach_time.h>
#include <dlfcn.h>
#include <os/lock.h>
#include <os/log.h>
#include <malloc/malloc.h>
#include <sched.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <cstdarg>
#include <deque>
#include <unordered_map>

#include "a830_ring_abi.h"
#include "pm4_a830.hpp"
#include "a830_gen8_regs.hpp"
#include "inline_encoder.hpp"
#include "epoch_pool.hpp"
#include "X1EMetalPackCache.hpp"
#include "X1EAirCompilerPool.hpp"
#include "a830_iokit_loader.hpp"
#include "a830_air_to_nir.h"
#include "a830_ir3_mesa_bridge.h"
#include "a830_pso_pack_cache.hpp"
#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir_gen8_errata.h"
#include "a830_pm4_batch_builder.hpp"
#include "pm4_a830/layout_a830.h"
#include "a830_func_constants.hpp"
#include "a830_mps_dag.hpp"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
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
- (BOOL)applyFunctionConstants;
- (const void *)constantValueWithFunctionConstant:(id)fc;
- (void *)serializedConstantDataForFunction:(id)function
                                   dataSize:(NSUInteger *)size
                               errorMessage:(NSString **)error;
@end

static NSString *a830SafeNSString(const char *s, NSString *fallback) {
    NSString *fb = fallback ? fallback : @"";
    if (!s || s[0] == '\0') return fb;
    NSString *ns = [NSString stringWithUTF8String:s];
    if (ns) return ns;
    ns = [[NSString alloc] initWithBytes:s length:std::strlen(s) encoding:NSISOLatin1StringEncoding];
    return ns ? ns : fb;
}

static void a830LogDiag(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void a830LogDiag(const char *fmt, ...) {
    char raw[1024]{};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(raw, sizeof(raw), fmt, ap);
    va_end(ap);

    char clean[1024]{};
    const size_t n = a830::sanitizeDiagText(raw, clean, sizeof(clean));
    std::fprintf(stderr, "%s\n", clean);

    // Mirror non-hot-path compiler/specialization diagnostics to kern.annibale.say
    // (chunked to <=232B so kernel's 255B say buffer never truncates compiler error details).
    static std::atomic<uint32_t> sSayCount{0u};
    const uint32_t seq = sSayCount.fetch_add(1u, std::memory_order_relaxed);
    if (seq < 512u && n > 0u) {
        constexpr size_t kChunk = 232u;
        if (n <= kChunk) {
            (void)sysctlbyname("kern.annibale.say", nullptr, nullptr, clean, n + 1u);
        } else {
            for (size_t off = 0u, part = 0u; off < n && part < 4u; off += kChunk, ++part) {
                char seg[252]{};
                const size_t take = (n - off > kChunk) ? kChunk : (n - off);
                int len = 0;
                if (part == 0u) {
                    len = std::snprintf(seg, sizeof(seg), "%.*s", static_cast<int>(take), clean + off);
                } else {
                    len = std::snprintf(seg, sizeof(seg), "  +%zu: %.*s", part, static_cast<int>(take), clean + off);
                }
                if (len > 0) {
                    (void)sysctlbyname("kern.annibale.say", nullptr, nullptr, seg, static_cast<size_t>(len) + 1u);
                }
            }
        }
    }
}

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

dispatch_semaphore_t a830QueueSemaphore(id queue) {
    static Ivar ivar = nullptr;
    static std::atomic<bool> looked{false};
    if (!looked.load(std::memory_order_acquire)) {
        Class base = objc_getClass("_MTLCommandQueue");
        ivar = base ? class_getInstanceVariable(base, "_commandBufferSemaphore") : nullptr;
        looked.store(true, std::memory_order_release);
    }
    return (ivar && queue) ? reinterpret_cast<dispatch_semaphore_t>(object_getIvar(queue, ivar)) : nil;
}

void a830ClearSemaphoreDebt(id commandBuffer) {
    static Ivar ivar = nullptr;
    static std::atomic<bool> looked{false};
    if (!looked.load(std::memory_order_acquire)) {
        Class base = objc_getClass("_MTLCommandBuffer");
        ivar = base ? class_getInstanceVariable(base, "_needsCommandBufferSemaphoreSignal") : nullptr;
        looked.store(true, std::memory_order_release);
    }
    if (ivar && commandBuffer) {
        *(reinterpret_cast<unsigned char *>((__bridge void *)commandBuffer) + ivar_getOffset(ivar)) = 0;
    }
}

struct A830BoAllocation {
    uint64_t handle      = 0ULL;
    uint64_t iova        = 0ULL;
    uint64_t sizeBytes   = 0ULL;
    uint32_t cpuMapToken = 0u;
    uint32_t allocFlags  = 0u;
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
    out.allocFlags  = flags;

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

struct A830ImportedSurfaceLayout {
    uint32_t modifier    = A830_SURFACE_LAYOUT_LINEAR;
    uint32_t pixelOffset = 0u;
    uint32_t pixelStride = 0u;
    uint32_t metaStride  = 0u;
};

bool a830ImportIOSurfaceBo(io_connect_t conn,
                           uint32_t ctxHandle,
                           IOSurfaceRef surf,
                           uint32_t flags,
                           A830BoAllocation &out,
                           A830ImportedSurfaceLayout *outLayout = nullptr) {
    out = A830BoAllocation{};
    if (outLayout) *outLayout = A830ImportedSurfaceLayout{};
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
    if (outLayout) {
        outLayout->modifier    = resp.layout_modifier;
        outLayout->pixelOffset = resp.ubwc_pixel_offset;
        outLayout->pixelStride = resp.ubwc_pixel_stride;
        outLayout->metaStride  = resp.ubwc_meta_stride;
    }
    return true;
}

bool a830ImportUserptrBo(io_connect_t conn,
                         uint32_t ctxHandle,
                         void *userPtr,
                         uint64_t length,
                         uint32_t flags,
                         A830BoAllocation &out) {
    out = A830BoAllocation{};
    auto &io = a830::iokit::api();
    if (!io.loaded() || !conn || ctxHandle == 0u || !userPtr || length == 0ULL) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(userPtr);
    const uint64_t pageBase = static_cast<uint64_t>(addr) & ~4095ULL;
    const uint64_t viewOff  = static_cast<uint64_t>(addr) - pageBase;
    if (length > UINT64_MAX - viewOff - 4095ULL) return false;
    const uint64_t wireBytes = (viewOff + length + 4095ULL) & ~4095ULL;

    A830ImportUserptrReq req{};
    req.ctx_handle = ctxHandle;
    req.flags      = flags;
    req.user_va    = pageBase;
    req.bytes      = wireBytes;

    A830ImportUserptrReply resp{};
    size_t rsz = sizeof(resp);
    kern_return_t kr = io.callStruct(conn, A830_METHOD_IMPORT_USERPTR,
                                     &req, sizeof(req), &resp, &rsz);
    if (kr != KERN_SUCCESS || resp.bo_handle == 0ULL || resp.gpu_iova == 0ULL) {
        return false;
    }
    out.handle      = resp.bo_handle;
    out.iova        = resp.gpu_iova + viewOff;
    out.sizeBytes   = length;
    out.cpuMapToken = 0u; // Caller-owned mapping; never unmap via IOConnectUnmapMemory64
    out.cpuPtr      = userPtr;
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
    return a830::pm4::lookupA830Format(static_cast<uint32_t>(fmt)).bpp;
}

static uint64_t a830QueryProcessMemoryLimitBytes() {
    task_vm_info_data_t vmInfo{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO,
                  reinterpret_cast<task_info_t>(&vmInfo), &count) == KERN_SUCCESS) {
        if (count >= TASK_VM_INFO_REV4_COUNT &&
            vmInfo.limit_bytes_remaining > 0ULL &&
            vmInfo.limit_bytes_remaining < (1ULL << 48)) {
            return static_cast<uint64_t>(vmInfo.phys_footprint) + vmInfo.limit_bytes_remaining;
        }
    }
    return 0ULL;
}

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

static inline bool a830SyncCommitSurface() {
    static const bool sSync = []() {
        const char *e = std::getenv("A830_SYNC_COMMIT_SURFACE");
        return e && e[0] == '1';
    }();
    return sSync;
}

} // namespace

// Forward declarations
@class A830DirectMetalDevice;
@class A830DirectMetalHeap;
@class A830DirectMetalSharedEvent;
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

static inline uint8_t mtlSwizzleToNm(MTLTextureSwizzle s) {
    return (static_cast<uint8_t>(s) <= 5u) ? static_cast<uint8_t>(static_cast<uint8_t>(s) + 1u)
                                           : static_cast<uint8_t>(NM_A740_SWIZ_DEFAULT);
}

// =========================================================================
// 4a. A830DirectMetalHeap & A830DirectMetalSharedEvent (QuartzCore/RenderBox)
// =========================================================================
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
@end

@interface A830DirectMetalSharedEvent : _MTLObjectWithLabel {
@public
    __weak A830DirectMetalDevice *_device;
    std::atomic<uint64_t>         _signaledValue;
    std::mutex                    _waitLock;
}
- (instancetype)initWithA830Device:(A830DirectMetalDevice *)dev;
@end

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
@end

// =========================================================================
// 4b. A830TextureBacking (Mandatory Physical Storage & Layout Owner)
// =========================================================================
// Every A830DirectMetalTexture (Private, Buffer-backed, Memoryless, Direct
// IOSurface, Adapted IOSurface, and every newTextureView* child view) points
// to a mandatory non-nil A830TextureBacking. All physical BOs, IOSurface refs,
// storage layout state (Memoryless / Linear / TILE6_3 / UBWC5), LRZ, heap
// accounting, and cross-engine adapters live strictly here — never on views.
typedef NS_ENUM(uint8_t, A830StorageLayout) {
    A830StorageLayoutMemoryless = 0,
    A830StorageLayoutLinear     = 1,
    A830StorageLayoutTiled63    = 2,
    A830StorageLayoutUbwc5      = 3,
};

typedef NS_ENUM(uint8_t, A830TextureAdapterKind) {
    A830TextureAdapterNone            = 0,
    A830TextureAdapterCpuLinearStride = 1, // Generic 1-plane TPL1 64B alignment adapter
    A830TextureAdapterCpuRgb2p        = 2, // Apple 2-plane RGB+A (540/542/543/544)
    A830TextureAdapterGpuRotate       = 3, // Hardware A2D rotated resolve
    A830TextureAdapterGpuYuvToRgb     = 4, // Hardware GPU compute YCbCr (NV12/P010) -> RGB
};

@interface A830TextureBacking : NSObject {
@public
    __weak A830DirectMetalDevice *_device;
    io_connect_t                  _conn;
    uint32_t                      _ctxHandle;
    A830StorageLayout             _storageLayout;
    uint32_t                      _layoutGen; // Incremented on any dynamic layout change (e.g. UBWC5 <-> Linear)
    uint32_t                      _observedLayoutEpoch; // Last observed A830StatPage::layout_epoch
    BOOL                          _ubwcNeedsClear;
    BOOL                          _ubwc5Forbidden;
    BOOL                          _kernelUbwc5Bound;
    BOOL                          _iosurfaceUbwc5Eligible;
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
    NSUInteger                    _linearBytesPerRow;
    BOOL                          _hasMipLayout;
    NmA830LinearMipLayout         _mipLayout;
    NmA830Tiled63Layout           _tiled63Layout;
    NmA830Ubwc4Layout             _nmUbwcLayout;
    a830::pm4::Ubwc5Layout        _ubwcLayout;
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
- (BOOL)isMemoryless;
- (BOOL)isTiled63;
- (BOOL)isUbwc5;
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
- (BOOL)bindDpuScanoutDeferred:(BOOL)deferActive;
- (void)unbindDpuScanout;
- (void)syncDpuScanoutWithStat:(const A830StatPage *)stat
                    loadAction:(MTLLoadAction)loadAction
                        cmdBuf:(A830DirectMetalCommandBuffer *)cb;
- (void)syncCrossProcessLayoutWithStat:(const A830StatPage *)stat
                              forWrite:(BOOL)forWrite
                            loadAction:(MTLLoadAction)loadAction
                                cmdBuf:(A830DirectMetalCommandBuffer *)cb;
- (void)ensureUbwc5InitializedOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb
                                fullOverwrite:(BOOL)fullOverwrite
                                           va:(uint64_t)va
                                        width:(uint32_t)w
                                       height:(uint32_t)h
                                        pitch:(uint32_t)pitch
                                        nmFmt:(uint16_t)nmFmt;
- (void)degradeUbwc5ToLinearOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb
                             preservePixels:(BOOL)preservePixels;
@end

// =========================================================================
// 5. A830DirectMetalTexture (Pure Logical View over Mandatory A830TextureBacking)
// =========================================================================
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
- (void)a830PrepareRenderLoadOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb
                                  loadAction:(MTLLoadAction)loadAction;
- (void)a830NoteGpuWriteOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb;
- (BOOL)a830BindUbwc5Scanout;
- (void)a830UnbindUbwc5Scanout;
- (uint16_t)a830EffectiveLayout;
- (void)a830BakeTextureDescriptor;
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
    BOOL                          _readsDepth;
    BOOL                          _writesDepth;
    BOOL                          _readsStencil;
    BOOL                          _writesStencil;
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
    std::vector<NmAirInlineSamplerInfo> _inlineSamplers;
    uint32_t                      _maxDescSlot;
    BOOL                          _usesBindless;
    BOOL                          _usesSimdgroupMatrix;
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

struct A830PrebakedInlineSampler {
    uint32_t descSlot = 0u;
    uint32_t hwDesc[16]{};
};

static inline void a830BakeInlineSamplerDesc(const NmAirInlineSamplerInfo &is, uint32_t outDesc[16]) {
    auto mapAirAddr = [](uint32_t a) -> uint32_t {
        switch (a) {
        case 0u: return NM_A740_ADDR_CLAMP_TO_BORDER; // AIR clamp_to_zero
        case 1u: return NM_A740_ADDR_CLAMP_TO_EDGE;   // AIR clamp_to_edge
        case 2u: return NM_A740_ADDR_REPEAT;          // AIR repeat
        case 3u: return NM_A740_ADDR_MIRROR_REPEAT;   // AIR mirrored_repeat
        case 4u: return NM_A740_ADDR_CLAMP_TO_BORDER; // AIR clamp_to_border
        case 5u: return NM_A740_ADDR_MIRROR_CLAMP;    // AIR mirrored_clamp_to_edge
        default: return NM_A740_ADDR_CLAMP_TO_EDGE;
        }
    };
    auto mapAirCmp = [](uint32_t c) -> uint32_t {
        switch (c) {
        case 0u: return NM_COMPARE_NEVER;
        case 1u: return NM_COMPARE_LESS;
        case 2u: return NM_COMPARE_LESS_EQUAL;
        case 3u: return NM_COMPARE_GREATER;
        case 4u: return NM_COMPARE_GREATER_EQUAL;
        case 5u: return NM_COMPARE_EQUAL;
        case 6u: return NM_COMPARE_NOT_EQUAL;
        default: return NM_COMPARE_ALWAYS;
        }
    };
    const bool anyZeroBorder = (is.address_s == 0u || is.address_t == 0u || is.address_r == 0u);
    NmA830SamplerDescParams sp{};
    sp.min_filter          = is.min_filter;
    sp.mag_filter          = is.mag_filter;
    sp.mip_filter          = is.mip_filter;
    sp.max_anisotropy      = is.max_anisotropy ? is.max_anisotropy : 1u;
    sp.addr_s              = mapAirAddr(is.address_s);
    sp.addr_t              = mapAirAddr(is.address_t);
    sp.addr_r              = mapAirAddr(is.address_r);
    sp.compare_enable      = (is.compare_func < 8u) ? 1u : 0u;
    sp.compare_func        = mapAirCmp(is.compare_func);
    sp.unnormalized_coords = is.unnormalized_coords;
    sp.border_color        = anyZeroBorder ? NM_A740_BORDER_TRANSPARENT_BLACK : is.border_color;
    sp.lod_min_clamp       = is.lod_min;
    sp.lod_max_clamp       = is.lod_max;
    (void)nm_a830_pack_sampler_descriptor(&sp, outDesc);
}

static inline const uint32_t *a830DefaultSamplerDesc() {
    static uint32_t sDesc[16]{};
    static bool sInit = false;
    if (!sInit) {
        NmA830SamplerDescParams defS{};
        defS.min_filter = 1u; defS.mag_filter = 1u; defS.max_anisotropy = 1u;
        defS.addr_s = NM_A740_ADDR_CLAMP_TO_EDGE;
        defS.addr_t = NM_A740_ADDR_CLAMP_TO_EDGE;
        defS.addr_r = NM_A740_ADDR_CLAMP_TO_EDGE;
        defS.lod_max_clamp = 16.0f;
        (void)nm_a830_pack_sampler_descriptor(&defS, sDesc);
        sInit = true;
    }
    return sDesc;
}

static inline const uint32_t *a830NullTextureDesc() {
    static uint32_t sDesc[16]{};
    static bool sInit = false;
    if (!sInit) {
        (void)nm_a830_pack_null_texture_descriptor(sDesc);
        sInit = true;
    }
    return sDesc;
}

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
@end

// =========================================================================
// 8. A830DirectMetalCommandQueue (Dedicated SPSC Ring + 1 MiB IbRingArena)
// =========================================================================
static inline bool a830DebugQcEnabled() {
    static const bool sOn = (std::getenv("A830_DEBUG_QC") != nullptr);
    return sOn;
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

struct A830EpochOverflowEntry {
    uint64_t    fence;
    const void *cfRef;
};

@interface A830RetiredBoHolder : NSObject {
@public
    io_connect_t     _conn;
    uint32_t         _ctxHandle;
    A830BoAllocation _bo;
}
@end
@implementation A830RetiredBoHolder
- (void)dealloc {
    if (_bo.handle != 0ULL) a830FreeBo(_conn, _ctxHandle, _bo);
}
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
    std::mutex                    _arenaLock;  // Per-queue only (NEVER global!)
    std::mutex                    _retireLock;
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
}
- (instancetype)initWithA830Device:(A830DirectMetalDevice *)dev
                        descriptor:(MTLCommandQueueDescriptor *)desc;
- (uint64_t)lastSubmittedFence;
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

struct A830PendingEventSignal {
    A830DirectMetalSharedEvent *event;
    uint64_t                    value;
};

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
    uint64_t                       _submittedFence;
    uint64_t                       _commitNs;
    uint64_t                       _completeNs;
    BOOL                           _hasGpuBufferWrites;
    uint32_t                       _writeIOSurfaces[A830_SLOT_MAX_WRITE_SURFS];
    uint8_t                        _writeIOSurfaceCount;
    uint32_t                       _readIOSurfaces[A830_SLOT_MAX_WAIT_SURFS];
    uint8_t                        _readIOSurfaceCount;
    BOOL                           _readIOSurfaceOverflow;
    BOOL                           _writeScanoutUbwc5;
    BOOL                           _writeScanoutLinear;
    uint8_t                        _scratchSliceMask;
    uint8_t                        _ibSliceMask;
    NSMutableArray<A830TextureBacking *> *_cpuWritebackBackings;
    NSUInteger                     _protectionOptions;
    BOOL                           _retainedReferences;
    uint64_t                       _dirtyRtIovas[16];
    uint32_t                       _dirtyRtCount;
    bool                           _dirtyRtOverflow;
    bool                           _dirtyRtHasDepth;
    // Per-CB zero-ObjC resource retention filter + deferred EpochReclaimPool vector
    std::vector<const void *>      _retainedPtrs;
    const void                    *_retFilter[64];
    // Per-CB lock-free bump scratch sub-allocator (shared across all 47+ render passes -> ~2 locks/CB!)
    uint64_t                       _localScratchIova;
    uint8_t                       *_localScratchCpu;
    uint32_t                       _localScratchRem;
    std::atomic<bool>              _owesSlot;
    std::atomic<bool>              _schedDispatched;
    std::atomic<bool>              _schedFinished;
    std::atomic<bool>              _compDispatched;
    std::atomic<bool>              _compFinished;
}
- (instancetype)initWithA830Queue:(A830DirectMetalCommandQueue *)queue
               retainedReferences:(BOOL)retained;
- (void)flushPendingBatch;
- (void)appendIb:(const A830RecordedIb &)ib;
- (void)retainResourceIfNeeded:(id)res;
- (void)noteWriteIOSurface:(IOSurfaceRef)surf;
- (void)noteWriteIOSurface:(IOSurfaceRef)surf isScanoutUbwc5:(BOOL)isScanout isUbwc5Now:(BOOL)isUbwc5Now;
- (void)noteReadIOSurface:(IOSurfaceRef)surf;
- (void)noteBackingCpuWriteback:(A830TextureBacking *)backing;
- (void)markDirtyRtIova:(uint64_t)iova isDepth:(BOOL)isDepth;
- (BOOL)isDirtyRtIova:(uint64_t)iova;
- (void)clearDirtyRts;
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
    BOOL                            _ctxInited;
    BOOL                            _pipeEmitted;
    BOOL                            _ended;
}
- (instancetype)initWithA830CommandBuffer:(A830DirectMetalCommandBuffer *)cmdBuf;
@end

// =========================================================================
// 11. A830DirectMetalBlitEncoder (GPU-Ordered pm4-a830 + A2D UBWC 5.0)
// =========================================================================
@interface A830DirectMetalBlitEncoder : _MTLCommandEncoder {
@public
    A830DirectMetalCommandBuffer  *_cmdBuf;
    BOOL                           _ended;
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
    BOOL                               _prePassBarrierInserted;
    uint64_t                           _ownRtIovas[8];
    BOOL                               _ownRtStore[8];
    uint32_t                           _ownRtCount;
    uint64_t                           _resolveRtIovas[8];
    uint32_t                           _resolveRtCount;
    A830TextureBacking                *_rotStoreBackings[16];
    uint32_t                           _rotStoreCount;
    uint64_t                           _depthRtRootIova;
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
    A830CreateContextReply           _boCtxReply;
    BOOL                             _primaryCtxAdopted;
    __weak A830DirectMetalCommandQueue *_primaryQueue;
    std::atomic<uint64_t>            _primaryNextFence;
    std::mutex                       _ctxAdoptLock;
    uint64_t                         _registryID;
    x1e_air_pool::AirCompilerPool<NmAirCompiler> _airCompilerPool;
    BOOL                             _airCompilerPoolReady;
    std::string                      _airCacheDir;
    std::atomic<uint64_t>            _allocatedBytes;
    A830TargetDeviceArch             _targetArch;
    BOOL                             _assertionsEnabled;
    BOOL                             _gpuCoherent;
    BOOL                             _ubwc5ScanoutCapable;
    uint64_t                         _procMemLimitBytes;
    uint64_t                         _boPoolMaxBytes;
    size_t                           _boPoolMaxEntries;
    uint64_t                         _iosurfIdleMaxBytes;
    size_t                           _iosurfIdleMaxEntries;
    uint64_t                         _airIdleTeardownNs;
    dispatch_source_t                _memPressureSource;
    std::mutex                       _backingLock;
    NSMapTable<NSNumber *, A830TextureBacking *> *_backingTable;
    std::mutex                       _boPoolLock;
    std::vector<A830BoAllocation>    _boPool;
    uint64_t                         _boPoolBytes;
    struct A830CachedIOSurfaceEntry {
        uint32_t                  surfId;
        uint64_t                  allocSize;
        IOSurfaceRef              surf;
        A830BoAllocation          bo;
        A830ImportedSurfaceLayout kernelLayout;
        uint32_t                  observedLayoutEpoch;
        uint32_t                  liveRefs;
        uint64_t                  lastUseSeq;
        bool                      ubwc5Bound;
        bool                      ubwc5Active;
        bool                      ubwc5Initialized;
    };
    std::mutex                       _iosurfCacheLock;
    std::vector<A830CachedIOSurfaceEntry> _iosurfCache;
    uint64_t                         _iosurfCacheSeq;
    struct A830GpuYuvPipeline {
        bool                              ready = false;
        bool                              failed = false;
        A830BoAllocation                  shaderBo{};
        a830::gen8::ComputePipelineHwDesc hwDesc{};
    };
    std::mutex                       _yuvPipeLock;
    A830GpuYuvPipeline               _yuvPipelines[2]; // [0]=8-bit NV12->BGRA8, [1]=10-bit P010->RGBA16
}
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
- (io_connect_t)boConnection;
- (uint32_t)boContextHandle;
- (void)a830HandleMemoryPressure:(dispatch_source_memorypressure_flags_t)flags;
- (BOOL)a830AcquireIOSurfaceBo:(IOSurfaceRef)surface
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                         outBo:(A830BoAllocation *)outBo
                      outCached:(BOOL *)outCached;
- (BOOL)a830AcquireIOSurfaceBo:(IOSurfaceRef)surface
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                         outBo:(A830BoAllocation *)outBo
                      outCached:(BOOL *)outCached
                      outLayout:(A830ImportedSurfaceLayout *)outLayout;
- (BOOL)a830RefreshIOSurfaceLayout:(IOSurfaceRef)surface
                              conn:(io_connect_t)conn
                         ctxHandle:(uint32_t)ctxHandle
                         outLayout:(A830ImportedSurfaceLayout *)outLayout;
- (BOOL)a830IsIOSurfaceUbwc5Bound:(uint32_t)surfId;
- (BOOL)a830GetIOSurfaceUbwc5State:(uint32_t)surfId outActive:(BOOL *)outActive outInitialized:(BOOL *)outInit;
- (void)a830MarkIOSurfaceUbwc5Bound:(uint32_t)surfId bound:(BOOL)bound;
- (void)a830SetIOSurfaceUbwc5State:(uint32_t)surfId bound:(BOOL)bound active:(BOOL)active initialized:(BOOL)initialized;
- (void)a830MarkIOSurfaceUbwc5Initialized:(uint32_t)surfId;
- (void)a830ReleaseIOSurfaceBo:(uint32_t)surfId
                        handle:(uint64_t)boHandle;
- (BOOL)a830AcquirePooledBo:(uint64_t)sizeBytes
                      flags:(uint32_t)flags
                       conn:(io_connect_t)conn
                  ctxHandle:(uint32_t)ctxHandle
                   zeroInit:(BOOL)zeroInit
                      outBo:(A830BoAllocation *)outBo;
- (void)a830ReleasePooledBo:(A830BoAllocation &)bo
                       conn:(io_connect_t)conn
                  ctxHandle:(uint32_t)ctxHandle;
- (BOOL)tryAdoptPrimaryContext:(A830CreateContextReply *)outReply forQueue:(A830DirectMetalCommandQueue *)q;
- (void)releasePrimaryContextForQueue:(A830DirectMetalCommandQueue *)q;
- (A830DirectMetalCommandQueue *)primaryQueue;
- (A830TextureBacking *)a830AcquireCpuBackingForKey:(uint64_t)key
                                        adapterKind:(A830TextureAdapterKind)kind
                                          iosurface:(IOSurfaceRef)surface
                                              plane:(NSUInteger)plane
                                              width:(NSUInteger)w
                                             height:(NSUInteger)h
                                        bytesPerRow:(NSUInteger)bpr
                                             rawBpr:(NSUInteger)rawBpr
                                     rawPlaneOffset:(uint64_t)rawPlaneOff
                                       plane1Offset:(uint64_t)p1Off
                                          plane1Bpr:(uint32_t)p1Bpr
                                       rawPlane1Bpr:(NSUInteger)rawP1Bpr
                                       plane1Height:(NSUInteger)p1H
                                        rgb2pFormat:(uint32_t)rgb2pFmt
                                               conn:(io_connect_t)conn
                                          ctxHandle:(uint32_t)ctxHandle;
- (BOOL)a830GetYuvToRgbPipeline10Bit:(BOOL)is10Bit
                             outDesc:(a830::gen8::ComputePipelineHwDesc *)outDesc;
- (A830TextureBacking *)a830AcquireGpuYuvBackingForKey:(uint64_t)key
                                             iosurface:(IOSurfaceRef)surface
                                         nmPixelFormat:(uint16_t)nmFmt
                                                 width:(NSUInteger)w
                                                height:(NSUInteger)h
                                                dstBpr:(NSUInteger)dstBpr
                                            plane0Off:(uint64_t)p0Off
                                             rawP0Bpr:(NSUInteger)rawP0Bpr
                                            plane1Off:(uint64_t)p1Off
                                             rawP1Bpr:(NSUInteger)rawP1Bpr
                                          plane1Width:(NSUInteger)p1W
                                         plane1Height:(NSUInteger)p1H
                                              is10Bit:(BOOL)is10Bit
                                            fullRange:(BOOL)fullRange
                                            ituMatrix:(uint32_t)ituMatrix
                                                 conn:(io_connect_t)conn
                                            ctxHandle:(uint32_t)ctxHandle;
- (A830TextureBacking *)a830AcquireRotatedBackingForKey:(uint64_t)key
                                              iosurface:(IOSurfaceRef)surface
                                                  plane:(NSUInteger)plane
                                               rotation:(NSUInteger)rotation
                                          nmPixelFormat:(uint16_t)nmFmt
                                           logicalWidth:(NSUInteger)logicalW
                                          logicalHeight:(NSUInteger)logicalH
                                            logicalBpr:(NSUInteger)logicalBpr
                                              physWidth:(NSUInteger)physW
                                             physHeight:(NSUInteger)physH
                                                physBpr:(NSUInteger)physBpr
                                            physPlaneOff:(uint64_t)physPlaneOff
                                                   conn:(io_connect_t)conn
                                              ctxHandle:(uint32_t)ctxHandle;
@end

// =========================================================================
// Implementations
// =========================================================================

// Lightweight A830_PROFILE=1 microsecond breakdown (zero overhead when off)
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
static A830ProfCounters gA830Prof{};
static inline bool a830ProfEnabled() {
    static const bool sOn = []() {
        const char *e = std::getenv("A830_PROFILE");
        if (e && e[0] != '\0' && e[0] != '0') return true;
        return ::access("/private/var/tmp/a830_profile.on", F_OK) == 0;
    }();
    return sOn;
}
static void a830ProfDumpAndReset(const char *tag) {
    if (!a830ProfEnabled()) return;
    const uint64_t p = gA830Prof.passes.exchange(0, std::memory_order_relaxed);
    const uint64_t d = gA830Prof.draws.exchange(0, std::memory_order_relaxed);
    const uint64_t bb = gA830Prof.batchBuildNs.exchange(0, std::memory_order_relaxed);
    const uint64_t pe = gA830Prof.pm4EmitNs.exchange(0, std::memory_order_relaxed);
    const uint64_t ic = gA830Prof.ibCopyNs.exchange(0, std::memory_order_relaxed);
    const uint64_t bl = gA830Prof.bindlessNs.exchange(0, std::memory_order_relaxed);
    const uint64_t cm = gA830Prof.commitNs.exchange(0, std::memory_order_relaxed);
    const uint64_t wf = gA830Prof.waitFenceNs.exchange(0, std::memory_order_relaxed);
    const uint64_t wfc = gA830Prof.waitFenceCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t dw1 = gA830Prof.ib1Dwords.exchange(0, std::memory_order_relaxed);
    const uint64_t dw2 = gA830Prof.ib2Dwords.exchange(0, std::memory_order_relaxed);
    const uint64_t sg = gA830Prof.segs.exchange(0, std::memory_order_relaxed);
    const uint64_t uh = gA830Prof.stagedUboHits.exchange(0, std::memory_order_relaxed);
    const uint64_t um = gA830Prof.stagedUboMisses.exchange(0, std::memory_order_relaxed);
    (void)sg; (void)uh; (void)um;
    const uint64_t cbs = gA830Prof.commits.exchange(0, std::memory_order_relaxed);
    const uint64_t dwc = gA830Prof.directWaitCompCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t dwcn = gA830Prof.directWaitCompNs.exchange(0, std::memory_order_relaxed);
    const uint64_t dws = gA830Prof.directWaitSchedCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t dwsn = gA830Prof.directWaitSchedNs.exchange(0, std::memory_order_relaxed);
    const uint64_t swc = gA830Prof.sliceWaitCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t swn = gA830Prof.sliceWaitNs.exchange(0, std::memory_order_relaxed);
    const uint64_t t63 = gA830Prof.tiled63Allocs.exchange(0, std::memory_order_relaxed);
    const uint64_t lrt = gA830Prof.linearPrivateRtAllocs.exchange(0, std::memory_order_relaxed);
    const uint64_t hsc = gA830Prof.hasSchedCb.exchange(0, std::memory_order_relaxed);
    const uint64_t hcc = gA830Prof.hasCompCb.exchange(0, std::memory_order_relaxed);
    const uint64_t bph = gA830Prof.boPoolHits.exchange(0, std::memory_order_relaxed);
    const uint64_t bac = gA830Prof.boAllocCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t ban = gA830Prof.boAllocNs.exchange(0, std::memory_order_relaxed);
    const uint64_t ibs = gA830Prof.ibsSubmitted.exchange(0, std::memory_order_relaxed);
    const uint64_t pwc = gA830Prof.pendWaitCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t pwn = gA830Prof.pendWaitNs.exchange(0, std::memory_order_relaxed);
    const uint64_t retc = gA830Prof.retainCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t retn = gA830Prof.retainNs.exchange(0, std::memory_order_relaxed);
    const uint64_t reapn = gA830Prof.reapNs.exchange(0, std::memory_order_relaxed);
    const uint64_t rpc = gA830Prof.rpCount.exchange(0, std::memory_order_relaxed);
    const uint64_t rpi = gA830Prof.rpInitNs.exchange(0, std::memory_order_relaxed);
    const uint64_t rpe = gA830Prof.rpEndNs.exchange(0, std::memory_order_relaxed);
    const uint64_t sbc = gA830Prof.setBytesCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t sbn = gA830Prof.setBytesNs.exchange(0, std::memory_order_relaxed);
    const uint64_t slk = gA830Prof.scratchLockCalls.exchange(0, std::memory_order_relaxed);
    const uint64_t dpn = gA830Prof.drawPrepNs.exchange(0, std::memory_order_relaxed);
    NmPm4FlexStats fl{};
    nm_pm4_a830_get_flex_stats(&fl);
    const double div = cbs ? static_cast<double>(cbs) : 1.0;
    const char *prog = getprogname() ? getprogname() : "?";
    char profBuf1[240], profBuf2[240];
    std::snprintf(profBuf1, sizeof(profBuf1),
            "[A830Prof1 %s %s] cbs=%llu rp=%.1f draws=%.1f ib1=%.0f ib2=%.0f | "
            "rpI=%.0f rpE=%.0f dPrep=%.0f bl=%.0f setB=%.0f(%.0f) ret=%.0f(%.0f)",
            tag, prog, (unsigned long long)cbs, rpc / div, d / div, dw1 / div, dw2 / div,
            (rpi / 1000.0) / div, (rpe / 1000.0) / div, (dpn / 1000.0) / div, (bl / 1000.0) / div,
            (sbn / 1000.0) / div, sbc / div,
            (retn / 1000.0) / div, retc / div);
    std::snprintf(profBuf2, sizeof(profBuf2),
            "[A830Prof2 %s %s] reap=%.0f pm4=%.0f copy=%.0f cm=%.0f scLk=%.1f "
            "bo=%.0f(h=%llu,a=%llu) sw=%.0f(%llu) flex(g=%llu,s=%llu)",
            tag, prog,
            (reapn / 1000.0) / div, (pe / 1000.0) / div, (ic / 1000.0) / div, (cm / 1000.0) / div,
            slk / div, (ban / 1000.0) / div, (unsigned long long)bph, (unsigned long long)bac,
            (swn / 1000.0) / div, (unsigned long long)swc,
            (unsigned long long)fl.gmem, (unsigned long long)fl.sysmem);
    (void)p; (void)bb; (void)ibs; (void)wf; (void)wfc; (void)dwc; (void)dwcn;
    (void)dws; (void)dwsn; (void)t63; (void)lrt; (void)hsc; (void)hcc; (void)pwc; (void)pwn;
    os_log_error(OS_LOG_DEFAULT, "%{public}s | %{public}s", profBuf1, profBuf2);
    fprintf(stderr, "%s\n%s\n", profBuf1, profBuf2);
    // Mirror explicitly enabled A830Prof summary lines to kern.annibale.say (only 2 lines per 64 CBs).
    char sayLine[240]{};
    size_t n = a830::sanitizeDiagText(profBuf1, sayLine, sizeof(sayLine));
    if (n > 0u) (void)sysctlbyname("kern.annibale.say", nullptr, nullptr, sayLine, n);
    n = a830::sanitizeDiagText(profBuf2, sayLine, sizeof(sayLine));
    if (n > 0u) (void)sysctlbyname("kern.annibale.say", nullptr, nullptr, sayLine, n);
}

static void a830EmitPm4BatchToCommandBuffer(const a830::pm4::A830Pm4BatchBuilder &batch,
                                            A830DirectMetalCommandBuffer *cmdBuf) {
    if (batch.empty() || !cmdBuf || !cmdBuf->_queue) return;
    const bool prof = a830ProfEnabled();
    const uint64_t t0 = prof ? nowNs() : 0ULL;
    const uint64_t t1 = t0;

    NmPm4EmitConfig cfg{};
    cfg.max_dwords_per_ib  = 262144u;
    cfg.max_bo_refs_per_ib = 512u;
    cfg.max_relocs_per_ib  = 512u;
    cfg.max_segments       = 64u;
    cfg.chip_id            = NM_ADRENO830_CHIP_ID;
    cfg.flags              = NM_PM4_EMIT_FLAG_GMEM_IB2 | NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    NmPm4SegmentedResult res{};
    const NmEmitStatus st = nm_pm4_a830_emit_records_inprocess_borrowed(
        batch.commandsData(), static_cast<uint32_t>(batch.commandCount()),
        batch.payloadData(), batch.payloadBytes(),
        batch.batchFlags(), batch.asGen(), batch.batchId(), &cfg, &res);
    const uint64_t t2 = prof ? nowNs() : 0ULL;
    if (st == NM_EMIT_OK && res.words && res.word_count > 0u) {
        uint64_t ib2BaseIova = 0ULL;
        if (res.ib2_words && res.ib2_word_count > 0u) {
            auto ib2Slice = [cmdBuf->_queue allocIbSlice:res.ib2_word_count forCmdBuf:cmdBuf];
            if (ib2Slice.valid()) {
                std::memcpy(ib2Slice.cpuPtr, res.ib2_words, res.ib2_word_count * sizeof(uint32_t));
                ib2BaseIova = ib2Slice.iova;
                // Apply IB2-internal self-patches (segment_index == UINT32_MAX, e.g. GMEM fb-fetch
                // texture descriptor table references inside single-record GMEM draw IB2!).
                if (res.ib2_patches && res.ib2_patch_count > 0u) {
                    for (uint32_t pi = 0u; pi < res.ib2_patch_count; ++pi) {
                        const auto &p = res.ib2_patches[pi];
                        if (p.segment_index != UINT32_MAX) continue;
                        if (p.ib1_word_offset + 1u < res.ib2_word_count) {
                            const uint64_t target = ib2BaseIova + static_cast<uint64_t>(p.ib2_word_offset) * 4ULL;
                            ib2Slice.cpuPtr[p.ib1_word_offset + 0u] = static_cast<uint32_t>(target & 0xFFFFFFFFULL);
                            ib2Slice.cpuPtr[p.ib1_word_offset + 1u] = static_cast<uint32_t>(target >> 32);
                        }
                    }
                }
            }
        }
        for (uint32_t si = 0u; si < res.segment_count; ++si) {
            const auto &seg = res.segments[si];
            if (seg.word_count == 0u) continue;
            auto ib1Slice = [cmdBuf->_queue allocIbSlice:seg.word_count forCmdBuf:cmdBuf];
            if (!ib1Slice.valid()) continue;
            std::memcpy(ib1Slice.cpuPtr, res.words + seg.word_offset, seg.word_count * sizeof(uint32_t));
            // Note: NmPm4Ib2Patch.ib1_word_offset is segment-local (0-based within seg.ib_index).
            if (ib2BaseIova != 0ULL && res.ib2_patches && res.ib2_patch_count > 0u) {
                for (uint32_t pi = 0u; pi < res.ib2_patch_count; ++pi) {
                    const auto &p = res.ib2_patches[pi];
                    if (p.segment_index != seg.ib_index) continue;
                    if (p.ib1_word_offset + 1u < seg.word_count) {
                        const uint32_t localOff = p.ib1_word_offset;
                        const uint64_t target = ib2BaseIova + static_cast<uint64_t>(p.ib2_word_offset) * 4ULL;
                        ib1Slice.cpuPtr[localOff + 0u] = static_cast<uint32_t>(target & 0xFFFFFFFFULL);
                        ib1Slice.cpuPtr[localOff + 1u] = static_cast<uint32_t>(target >> 32);
                    }
                }
            }
            A830RecordedIb rec{};
            rec.ib1Iova   = ib1Slice.iova;
            rec.ib1Dwords = seg.word_count;
            [cmdBuf appendIb:rec];
        }
        if (prof) {
            const uint64_t t3 = nowNs();
            gA830Prof.passes.fetch_add(1ULL, std::memory_order_relaxed);
            gA830Prof.batchBuildNs.fetch_add(t1 - t0, std::memory_order_relaxed);
            gA830Prof.pm4EmitNs.fetch_add(t2 - t1, std::memory_order_relaxed);
            gA830Prof.ibCopyNs.fetch_add(t3 - t2, std::memory_order_relaxed);
            gA830Prof.ib1Dwords.fetch_add(res.word_count, std::memory_order_relaxed);
            gA830Prof.ib2Dwords.fetch_add(res.ib2_word_count, std::memory_order_relaxed);
            gA830Prof.segs.fetch_add(res.segment_count, std::memory_order_relaxed);
        }
    } else {
        const char *detail = nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "(null)";
        fprintf(stderr, "[A830DirectMetal] pm4-a830 emit failed st=%d detail=%s cmds=%zu payload=%zu\n",
                static_cast<int>(st), detail, batch.commandCount(), batch.payloadBytes());
        if (batch.commandCount() > 0u && batch.commandsData() && batch.payloadData()) {
            // Locate the actual failing command index from "(cmd=N, ...)" and dump its active BEGIN_PASS.
            size_t failIdx = 0u;
            if (const char *p = std::strstr(detail, "cmd=")) {
                unsigned long parsed = std::strtoul(p + 4, nullptr, 10);
                if (parsed < batch.commandCount()) failIdx = static_cast<size_t>(parsed);
            }
            size_t rpIdx = failIdx;
            while (rpIdx > 0u && batch.commandsData()[rpIdx].opcode != NM_CMD_BEGIN_PASS) {
                --rpIdx;
            }
            const NmCommandRecord &cr = batch.commandsData()[rpIdx];
            if (cr.opcode == NM_CMD_BEGIN_PASS &&
                cr.payload_bytes >= sizeof(NmRenderPassBeginPayload) &&
                cr.payload_offset + sizeof(NmRenderPassBeginPayload) <= batch.payloadBytes()) {
                NmRenderPassBeginPayload rpd{};
                std::memcpy(&rpd, batch.payloadData() + cr.payload_offset, sizeof(rpd));
                fprintf(stderr, "[A830DirectMetal]   rp[cmd=%zu] %ux%u cc=%u ds=%u samp=%u mode=%u c0(va=0x%llx sz=%llu fmt=%u str=%u ld=%u st=%u fl=0x%x) ds(va=0x%llx fmt=%u str=%u ld=%u st=%u fl=0x%x)\n",
                        rpIdx, rpd.render_width, rpd.render_height, rpd.color_count, rpd.has_depth_stencil,
                        rpd.sample_count, rpd.render_mode,
                        (unsigned long long)rpd.colors[0].va, (unsigned long long)rpd.colors[0].size_bytes,
                        rpd.colors[0].pixel_format, rpd.colors[0].stride_bytes,
                        rpd.colors[0].load_action, rpd.colors[0].store_action, rpd.colors[0].flags,
                        (unsigned long long)rpd.depth_stencil.va, rpd.depth_stencil.pixel_format,
                        rpd.depth_stencil.stride_bytes, rpd.depth_stencil.load_action,
                        rpd.depth_stencil.store_action, rpd.depth_stencil.flags);
            }
        }
    }
    nm_pm4_a830_release_borrowed();
}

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

static bool a830FormatBlock(MTLPixelFormat format, uint32_t *outW, uint32_t *outH, uint32_t *outBytes) {
    const a830::pm4::A830FormatDesc d = a830::pm4::lookupA830Format(static_cast<uint32_t>(format));
    if (outW)     *outW     = d.blockW;
    if (outH)     *outH     = d.blockH;
    if (outBytes) *outBytes = d.bpp;
    return d.known && ((d.caps & a830::pm4::A830_FMT_CAP_BUFFER_LINEAR) != 0u);
}

static void a830PopulateUbwc5Backing(A830TextureBacking *bk, const NmA830Ubwc4Layout &lay) {
    bk->_nmUbwcLayout                       = lay;
    bk->_tiled63Layout.cpp                  = lay.cpp;
    bk->_tiled63Layout.pitchalign_rel       = lay.pitchalign_rel;
    bk->_tiled63Layout.pitch_align_bytes    = 1u << (lay.pitchalign_rel + 6u);
    bk->_tiled63Layout.height_align         = 16u;
    bk->_tiled63Layout.pixel_pitch          = lay.pixel_pitch;
    bk->_tiled63Layout.pixel_height_aligned = lay.pixel_height_aligned;
    bk->_tiled63Layout.layer_size           = lay.pixel_layer_size;
    bk->_tiled63Layout.total_bo_bytes       = lay.total_bo_bytes;
    bk->_ubwcLayout.metaOffset              = 0u;
    bk->_ubwcLayout.metaStride              = lay.flag_pitch;
    bk->_ubwcLayout.metaSize                = static_cast<uint32_t>(lay.flag_total_bytes);
    bk->_ubwcLayout.pixelOffset             = static_cast<uint32_t>(lay.pixel_offset);
    bk->_ubwcLayout.pixelStride             = lay.pixel_pitch;
    bk->_ubwcLayout.pixelSize               = lay.pixel_layer_size;
    bk->_ubwcLayout.totalBytes              = static_cast<uint32_t>(lay.total_bo_bytes);
    bk->_ubwcLayout.valid                   = true;
}

@implementation A830TextureBacking

- (BOOL)isMemoryless { return _storageLayout == A830StorageLayoutMemoryless; }
- (BOOL)isTiled63    { return _storageLayout == A830StorageLayoutTiled63 || _storageLayout == A830StorageLayoutUbwc5; }
- (BOOL)isUbwc5      { return _storageLayout == A830StorageLayoutUbwc5; }

- (uint16_t)effectiveNmLayout {
    if (_storageLayout == A830StorageLayoutUbwc5)   return NM_LAYOUT_UBWC_4;
    if (_storageLayout == A830StorageLayoutTiled63) return NM_LAYOUT_TILED_6_3;
    return NM_LAYOUT_LINEAR;
}

- (uint64_t)offsetForLevel:(NSUInteger)level slice:(NSUInteger)slice outPitch:(uint32_t *)outPitch {
    if ([self isTiled63]) {
        if (outPitch) *outPitch = _tiled63Layout.pixel_pitch;
        return static_cast<uint64_t>(slice) * _tiled63Layout.layer_size;
    }
    if (_hasMipLayout && level < _mipLayout.mip_levels) {
        if (outPitch) *outPitch = _mipLayout.level_pitch[level];
        return static_cast<uint64_t>(slice) * _mipLayout.layer_size_bytes + _mipLayout.level_offset[level];
    }
    if (outPitch) *outPitch = static_cast<uint32_t>(_bytesPerRow);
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
                              (_adapterKind == A830TextureAdapterNone && !_iosurface && ![self isMemoryless]));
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
    cb->_batch.blitCopyTextureRotated(
        _physBo.iova, _bo.iova,
        0u, 0u, static_cast<uint32_t>(_physWidth), static_cast<uint32_t>(_physHeight),
        static_cast<uint32_t>(_physWidth), static_cast<uint32_t>(_physHeight),
        0u, 0u, static_cast<uint32_t>(_width), static_cast<uint32_t>(_height),
        static_cast<uint32_t>(_width), static_cast<uint32_t>(_height),
        static_cast<uint32_t>(_physBytesPerRow), static_cast<uint32_t>(_bytesPerRow),
        _nmPixelFormat, _nmPixelFormat,
        NM_LAYOUT_LINEAR, NM_LAYOUT_LINEAR,
        invRot);
    cb->_batch.barrierRbToTpl1(false);
    [cb retainResourceIfNeeded:self];
}

- (void)emitGpuRotateStoreOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb {
    if (![self isGpuRotated] || !cb) return;
    cb->_batch.barrierRbToTpl1(false);
    cb->_batch.blitCopyTextureRotated(
        _bo.iova, _physBo.iova,
        0u, 0u, static_cast<uint32_t>(_width), static_cast<uint32_t>(_height),
        static_cast<uint32_t>(_width), static_cast<uint32_t>(_height),
        0u, 0u, static_cast<uint32_t>(_physWidth), static_cast<uint32_t>(_physHeight),
        static_cast<uint32_t>(_physWidth), static_cast<uint32_t>(_physHeight),
        static_cast<uint32_t>(_bytesPerRow), static_cast<uint32_t>(_physBytesPerRow),
        _nmPixelFormat, _nmPixelFormat,
        NM_LAYOUT_LINEAR, NM_LAYOUT_LINEAR,
        static_cast<uint32_t>(_rotation));
    [cb markDirtyRtIova:_physBo.iova isDepth:NO];
    [cb retainResourceIfNeeded:self];
}

- (void)emitGpuYuvToRgbOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb {
    if (![self isGpuYuvToRgb] || !cb || !cb->_queue || !_iosurface) return;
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

    const auto slice = [cb->_queue allocIbSlice:128u forCmdBuf:cb];
    if (!slice.valid()) return;
    a830::pm4::Pm4Writer wr(slice.cpuPtr, slice.capacityDwords);
    a830::gen8::emitA830ComputeContextInit(wr);
    if (!a830::gen8::emitA830ComputePipeline(wr, pdesc)) return;
    if (!a830::gen8::emitA830ComputePushConstants(wr, 0u, pushConsts, 20u)) return;
    const uint32_t gx = (w + 15u) / 16u;
    const uint32_t gy = (h + 7u) / 8u;
    if (!a830::gen8::emitA830ComputeDispatch(wr, gx, gy, 1u, 16u, 8u, 1u)) return;
    a830::gen8::emitA830ComputeFlush(wr);
    if (wr.overflowed()) return;

    A830RecordedIb rec{};
    rec.ib1Iova   = slice.iova;
    rec.ib1Dwords = wr.dwordsWritten();
    [cb appendIb:rec];
    [cb retainResourceIfNeeded:self];
    _lastSeed = seed;
}

- (BOOL)bindDpuScanoutDeferred:(BOOL)deferActive {
    if (!_conn || !_ctxHandle || !_iosurface || ![self isUbwc5] || !_ubwcLayout.valid) return NO;
    A830BindScanoutUbwc5Req req{};
    req.ctx_handle   = _ctxHandle;
    req.iosurface_id = IOSurfaceGetID(_iosurface);
    req.bo_handle    = _bo.handle;
    req.width        = static_cast<uint32_t>(_width);
    req.height       = static_cast<uint32_t>(_height);
    req.pixel_offset = _ubwcLayout.pixelOffset;
    req.pixel_stride = _ubwcLayout.pixelStride;
    req.meta_stride  = _ubwcLayout.metaStride;
    req.format       = deferActive ? A830_BIND_UBWC5_DEFER_ACTIVE : 0u;
    auto &io = a830::iokit::api();
    if (!io.loaded()) return NO;
    kern_return_t kr = io.callStruct(_conn, A830_METHOD_BIND_SCANOUT_UBWC5,
                                     &req, sizeof(req), nullptr, nullptr);
    return (kr == KERN_SUCCESS);
}

- (void)unbindDpuScanout {
    if (!_conn || !_ctxHandle || !_iosurface) return;
    A830BindScanoutUbwc5Req req{};
    req.ctx_handle   = _ctxHandle;
    req.iosurface_id = IOSurfaceGetID(_iosurface);
    req.bo_handle    = _bo.handle;
    req.width        = 0u;
    req.height       = 0u;
    auto &io = a830::iokit::api();
    if (!io.loaded()) return;
    (void)io.callStruct(_conn, A830_METHOD_BIND_SCANOUT_UBWC5,
                        &req, sizeof(req), nullptr, nullptr);
}

- (BOOL)repackScanoutLayoutFrom:(uint16_t)srcLayout
                       srcPitch:(uint32_t)srcPitch
                             to:(uint16_t)dstLayout
                       dstPitch:(uint32_t)dstPitch
                          nmFmt:(uint16_t)nmFmt
                onCommandBuffer:(A830DirectMetalCommandBuffer *)cb {
    A830DirectMetalDevice *dev = _device;
    if (!cb || !dev || _bo.iova == 0ULL || _linearBytesPerRow == 0 || _height == 0) return NO;
    const uint64_t linBytes = static_cast<uint64_t>(_linearBytesPerRow) * _height;
    // Acquire pooled scratch buffer with zeroInit:NO (avoids 12 MiB CPU memset; auto-returns to _boPool).
    A830DirectMetalBuffer *tmpBuf = [[A830DirectMetalBuffer alloc]
        initWithDevice:dev conn:_conn ctxHandle:_ctxHandle
                length:linBytes options:MTLResourceStorageModePrivate zeroInit:NO];
    if (!tmpBuf || tmpBuf->_bo.iova == 0ULL) return NO;
    const uint32_t w = static_cast<uint32_t>(_width);
    const uint32_t h = static_cast<uint32_t>(_height);
    const uint32_t lPitch = static_cast<uint32_t>(_linearBytesPerRow);
    cb->_batch.blitCopyTexture(_bo.iova, tmpBuf->_bo.iova, w, h, srcPitch, lPitch,
                               nmFmt, nmFmt, srcLayout, NM_LAYOUT_LINEAR);
    cb->_batch.barrierRbToTpl1(false);
    cb->_batch.blitCopyTexture(tmpBuf->_bo.iova, _bo.iova, w, h, lPitch, dstPitch,
                               nmFmt, nmFmt, NM_LAYOUT_LINEAR, dstLayout);
    cb->_batch.barrierRbToTpl1(false);
    [cb retainResourceIfNeeded:tmpBuf];
    return YES;
}

- (void)degradeUbwc5ToLinearOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb
                             preservePixels:(BOOL)preservePixels {
    _ubwc5Forbidden = YES;
    if (![self isUbwc5]) return;
    const BOOL wasKernelBound = _kernelUbwc5Bound;
    const uint16_t scanNmFmt = (_nmPixelFormat != NM_FMT_NONE) ? _nmPixelFormat : NM_FMT_BGRA8_UNORM;
    const uint32_t uPitch = _nmUbwcLayout.pixel_pitch;
    const uint32_t lPitch = static_cast<uint32_t>(_linearBytesPerRow);
    if (preservePixels && !_ubwcNeedsClear && cb && uPitch > 0u && lPitch > 0u) {
        (void)[self repackScanoutLayoutFrom:NM_LAYOUT_UBWC_4 srcPitch:uPitch
                                         to:NM_LAYOUT_LINEAR dstPitch:lPitch
                                      nmFmt:scanNmFmt onCommandBuffer:cb];
    }
    _storageLayout    = A830StorageLayoutLinear;
    _bytesPerRow      = _linearBytesPerRow;
    _ubwcNeedsClear   = NO;
    _kernelUbwc5Bound = NO;
    _layoutGen++;
    if (_iosurface) {
        const uint32_t sid = IOSurfaceGetID(_iosurface);
        const BOOL notifyKernel = wasKernelBound ||
            (_device && [_device a830IsIOSurfaceUbwc5Bound:sid]);
        if (_device) {
            [_device a830SetIOSurfaceUbwc5State:sid bound:NO active:NO initialized:NO];
        }
        if (notifyKernel) {
            if (cb) {
                [cb noteWriteIOSurface:_iosurface isScanoutUbwc5:YES isUbwc5Now:NO];
            } else {
                [self unbindDpuScanout];
            }
        }
    }
}

- (void)syncDpuScanoutWithStat:(const A830StatPage *)stat
                    loadAction:(MTLLoadAction)loadAction
                        cmdBuf:(A830DirectMetalCommandBuffer *)cb {
    if (!_kernelUbwc5Bound || _ubwc5Forbidden || !stat || !_iosurface || !_ubwcLayout.valid) return;
    const BOOL wantLinear = (__atomic_load_n(&stat->scanout_flags, __ATOMIC_ACQUIRE) &
                             A830_STAT_UBWC5_FORCE_LINEAR) != 0u;
    const BOOL isUbwcNow = [self isUbwc5];
    if (wantLinear == !isUbwcNow) return;

    A830DirectMetalDevice *dev = _device;
    const uint32_t sid = IOSurfaceGetID(_iosurface);
    const uint16_t scanNmFmt = (_nmPixelFormat != NM_FMT_NONE) ? _nmPixelFormat : NM_FMT_BGRA8_UNORM;
    const uint32_t uPitch = _nmUbwcLayout.pixel_pitch;
    const uint32_t lPitch = static_cast<uint32_t>(_linearBytesPerRow);
    if (wantLinear) {
        if (loadAction == MTLLoadActionLoad && !_ubwcNeedsClear) {
            [self repackScanoutLayoutFrom:NM_LAYOUT_UBWC_4 srcPitch:uPitch
                                       to:NM_LAYOUT_LINEAR dstPitch:lPitch
                                    nmFmt:scanNmFmt onCommandBuffer:cb];
        }
        _storageLayout  = A830StorageLayoutLinear;
        _bytesPerRow    = _linearBytesPerRow;
        _ubwcNeedsClear = NO;
        _layoutGen++;
        if (dev) {
            const BOOL wasBound = [dev a830IsIOSurfaceUbwc5Bound:sid];
            [dev a830SetIOSurfaceUbwc5State:sid bound:wasBound active:NO initialized:NO];
        }
    } else {
        const BOOL wasBound = dev ? [dev a830IsIOSurfaceUbwc5Bound:sid] : NO;
        _storageLayout = A830StorageLayoutUbwc5;
        if (!wasBound && ![self bindDpuScanoutDeferred:YES]) {
            _storageLayout = A830StorageLayoutLinear;
            return;
        }
        BOOL preservedPixels = NO;
        if (loadAction == MTLLoadActionLoad) {
            // Symmetric A2D GPU re-compression: Linear(_bo) -> Linear(tmpBuf) -> UBWC5(_bo).
            if (![self repackScanoutLayoutFrom:NM_LAYOUT_LINEAR srcPitch:lPitch
                                            to:NM_LAYOUT_UBWC_4 dstPitch:uPitch
                                         nmFmt:scanNmFmt onCommandBuffer:cb]) {
                _storageLayout = A830StorageLayoutLinear;
                return;
            }
            preservedPixels = YES;
        }
        _bytesPerRow    = _nmUbwcLayout.pixel_pitch;
        _ubwcNeedsClear = (!preservedPixels && loadAction != MTLLoadActionClear) ? YES : NO;
        _layoutGen++;
        if (dev) {
            [dev a830SetIOSurfaceUbwc5State:sid bound:YES active:YES
                                initialized:(preservedPixels || loadAction == MTLLoadActionClear)];
        }
    }
}

// Model B zero-syscall steady-state layout coherency:
// Compares one atomic A830StatPage::layout_epoch on the hot path. Only when ANY process
// or kernel CPU-lock decompression mutates an IOSurface's layout does this refresh the
// authoritative kernel modifier and reconcile _storageLayout / _layoutGen transparently.
- (void)syncCrossProcessLayoutWithStat:(const A830StatPage *)stat
                              forWrite:(BOOL)forWrite
                            loadAction:(MTLLoadAction)loadAction
                                cmdBuf:(A830DirectMetalCommandBuffer *)cb {
    if (!_iosurface || _adapterKind != A830TextureAdapterNone || !stat) return;
    const uint32_t curEpoch = __atomic_load_n(&stat->layout_epoch, __ATOMIC_ACQUIRE);
    if (curEpoch != 0u && _observedLayoutEpoch == curEpoch) {
        if (forWrite && _kernelUbwc5Bound) {
            [self syncDpuScanoutWithStat:stat loadAction:loadAction cmdBuf:cb];
        }
        return;
    }

    A830DirectMetalDevice *dev = _device;
    if (!dev || !_conn || !_ctxHandle) return;
    A830ImportedSurfaceLayout freshLayout{};
    if (![dev a830RefreshIOSurfaceLayout:_iosurface conn:_conn ctxHandle:_ctxHandle outLayout:&freshLayout]) {
        return;
    }
    _observedLayoutEpoch = curEpoch;
    const uint32_t kind = a830_surface_layout_kind(freshLayout.modifier);
    const BOOL isUbwcNow = [self isUbwc5];
    const uint32_t sid = IOSurfaceGetID(_iosurface);

    if (!forWrite) {
        if (kind == A830_SURFACE_LAYOUT_UBWC5) {
            if (!_ubwcLayout.valid && _nmPixelFormat != NM_FMT_NONE) {
                NmA830Ubwc4Layout scanLay{};
                if (nm_a830_compute_ubwc4_layout(static_cast<uint32_t>(_width),
                                                 static_cast<uint32_t>(_height),
                                                 _nmPixelFormat, 1u, 1u, 1u, &scanLay) == NM_EMIT_OK &&
                    scanLay.total_bo_bytes > 0ULL && _bo.sizeBytes >= scanLay.total_bo_bytes) {
                    a830PopulateUbwc5Backing(self, scanLay);
                }
            }
            if (_ubwcLayout.valid && !isUbwcNow) {
                _storageLayout    = A830StorageLayoutUbwc5;
                _bytesPerRow      = _nmUbwcLayout.pixel_pitch;
                _kernelUbwc5Bound = YES;
                _ubwcNeedsClear   = NO;
                _layoutGen++;
            }
        } else if (isUbwcNow) {
            _storageLayout  = A830StorageLayoutLinear;
            _bytesPerRow    = _linearBytesPerRow;
            _ubwcNeedsClear = NO;
            _layoutGen++;
        }
        return;
    }

    // Producer render pass: if kernel CPU-lock decompressed this surface to LINEAR while we
    // held a pooled MTLTexture in UBWC5 state, reconcile local state first so re-promotion
    // cleanly preserves pixels (on MTLLoadActionLoad) or re-initializes metadata (on Clear).
    if (kind == A830_SURFACE_LAYOUT_LINEAR && isUbwcNow) {
        _storageLayout  = A830StorageLayoutLinear;
        _bytesPerRow    = _linearBytesPerRow;
        _ubwcNeedsClear = NO;
        _layoutGen++;
        [dev a830SetIOSurfaceUbwc5State:sid bound:NO active:NO initialized:NO];
    }
    if (_kernelUbwc5Bound) {
        [self syncDpuScanoutWithStat:stat loadAction:loadAction cmdBuf:cb];
    }
}

- (void)ensureUbwc5InitializedOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb
                                fullOverwrite:(BOOL)fullOverwrite
                                           va:(uint64_t)va
                                        width:(uint32_t)w
                                       height:(uint32_t)h
                                        pitch:(uint32_t)pitch
                                        nmFmt:(uint16_t)nmFmt {
    if (![self isUbwc5] || !_ubwcNeedsClear) return;
    if (!fullOverwrite && cb && va != 0ULL) {
        static const float kZeroRgba[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        cb->_batch.blitClearTexture(va, w, h, pitch, nmFmt, NM_LAYOUT_UBWC_4, kZeroRgba);
    }
    _ubwcNeedsClear = NO;
    if (_kernelUbwc5Bound && _iosurface && _device) {
        [_device a830MarkIOSurfaceUbwc5Initialized:IOSurfaceGetID(_iosurface)];
    }
}
@end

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
    const bool forceLinearNow = (pq && pq->_stat &&
        (__atomic_load_n(&pq->_stat->scanout_flags, __ATOMIC_ACQUIRE) &
         A830_STAT_UBWC5_FORCE_LINEAR) != 0u);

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
    planIn.deviceUbwc5ScanoutCapable = (dev && dev->_ubwc5ScanoutCapable) ? true : false;
    planIn.kernelSurfaceUbwc5Capable = false;
    planIn.forceLinearScanout        = forceLinearNow;
    planIn.forceScanoutUbwc5Env      = sForceScanoutUbwc5;
    planIn.disableTiled63Env         = sDisableTiled63;
    planIn.disableUbwc5Env           = sDisableUbwc5;
    planIn.disableScanoutUbwc5Env    = sDisableScanoutUbwc5;

    size_t planeCount = 0u;
    uint64_t planeOff = 0ULL;
    uint64_t plane1Offset = 0ULL;
    uint32_t plane1Bpr = 0u;
    NSUInteger surfaceBpr = 0u;
    if (surface) {
        planeCount = IOSurfaceGetPlaneCount(surface);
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

    auto makeDirectBacking = [&](A830StorageLayout layout, NSUInteger bpr) -> A830TextureBacking * {
        A830TextureBacking *bk = [A830TextureBacking new];
        bk->_device            = dev;
        bk->_conn              = conn;
        bk->_ctxHandle         = ctxHandle;
        bk->_storageLayout     = layout;
        bk->_adapterKind       = A830TextureAdapterNone;
        bk->_width             = _width;
        bk->_height            = _height;
        bk->_depth             = _depth;
        bk->_mipmapLevelCount  = _mipmapLevelCount;
        bk->_sampleCount       = sampleCount;
        bk->_arrayLength       = _arrayLength;
        bk->_bytesPerRow       = bpr;
        bk->_linearBytesPerRow = bpr;
        bk->_nmPixelFormat     = _nmPixelFormat;
        return bk;
    };

    if (plan.layout == a830::pm4::A830PlannedLayout::Memoryless) {
        _backing = makeDirectBacking(A830StorageLayoutMemoryless, plan.plannedBpr);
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
            A830TextureBacking *bk = makeDirectBacking(A830StorageLayoutLinear, surfaceBpr);
            CFRetain(surface);
            bk->_iosurface         = surface;
            bk->_iosurfacePlane    = plane;
            bk->_plane1Offset      = plane1Offset;
            bk->_plane1BytesPerRow = plane1Bpr;
            BOOL cachedHit = NO;
            A830ImportedSurfaceLayout kernelLayout{};
            const BOOL impOk = dev
                ? [dev a830AcquireIOSurfaceBo:surface conn:conn ctxHandle:ctxHandle
                                        outBo:&bk->_bo outCached:&cachedHit outLayout:&kernelLayout]
                : (a830ImportIOSurfaceBo(conn, ctxHandle, surface, 0u, bk->_bo, &kernelLayout) ? YES : NO);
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
            // Re-run planner with kernel's authoritative layout_modifier & surface capability bit
            planIn.kernelLayoutModifier      = kernelLayout.modifier;
            planIn.kernelSurfaceUbwc5Capable = a830_surface_cap_ubwc5(kernelLayout.modifier);
            bk->_iosurfaceUbwc5Eligible      = planIn.kernelSurfaceUbwc5Capable ? YES : NO;
            bk->_observedLayoutEpoch         = (pq && pq->_stat)
                ? __atomic_load_n(&pq->_stat->layout_epoch, __ATOMIC_ACQUIRE) : 0u;
            plan = a830::pm4::a830PlanTextureBacking(planIn);
            if (plan.adoptKernelUbwc5 || plan.wantBindKernelUbwc5) {
                NmA830Ubwc4Layout scanLay{};
                if (nm_a830_compute_ubwc4_layout(static_cast<uint32_t>(_width),
                                                 static_cast<uint32_t>(_height),
                                                 _nmPixelFormat, 1u, 1u, 1u, &scanLay) == NM_EMIT_OK &&
                    scanLay.total_bo_bytes > 0ULL &&
                    bk->_bo.sizeBytes >= scanLay.total_bo_bytes) {
                    const uint32_t sid = IOSurfaceGetID(surface);
                    a830PopulateUbwc5Backing(bk, scanLay);
                    bk->_kernelUbwc5Bound = YES;
                    if (plan.adoptKernelUbwc5) {
                        // Cross-process consumer (or re-imported active UBWC5 surface):
                        // adopt kernel's active compressed layout directly (never clear!).
                        bk->_storageLayout  = A830StorageLayoutUbwc5;
                        bk->_bytesPerRow    = scanLay.pixel_pitch;
                        bk->_ubwcNeedsClear = NO;
                        if (dev) [dev a830SetIOSurfaceUbwc5State:sid bound:YES active:YES initialized:YES];
                    } else {
                        BOOL cachedActive = NO;
                        BOOL cachedInit = NO;
                        const BOOL alreadyBound = dev
                            ? [dev a830GetIOSurfaceUbwc5State:sid outActive:&cachedActive outInitialized:&cachedInit]
                            : NO;
                        if (alreadyBound) {
                            bk->_storageLayout  = cachedActive ? A830StorageLayoutUbwc5 : A830StorageLayoutLinear;
                            bk->_bytesPerRow    = cachedActive ? scanLay.pixel_pitch : bk->_linearBytesPerRow;
                            bk->_ubwcNeedsClear = (cachedActive && !cachedInit) ? YES : NO;
                        } else if (forceLinearNow) {
                            bk->_storageLayout  = A830StorageLayoutLinear;
                            bk->_bytesPerRow    = bk->_linearBytesPerRow;
                            bk->_ubwcNeedsClear = NO;
                        } else {
                            bk->_storageLayout = A830StorageLayoutUbwc5;
                            if ([bk bindDpuScanoutDeferred:YES]) {
                                bk->_bytesPerRow    = scanLay.pixel_pitch;
                                bk->_ubwcNeedsClear = YES;
                                if (dev) [dev a830SetIOSurfaceUbwc5State:sid bound:YES active:YES initialized:NO];
                            } else {
                                bk->_kernelUbwc5Bound = NO;
                                bk->_storageLayout    = A830StorageLayoutLinear;
                                bk->_bytesPerRow      = bk->_linearBytesPerRow;
                                bk->_ubwcNeedsClear   = NO;
                            }
                        }
                    }
                    bk->_observedLayoutEpoch = (pq && pq->_stat)
                        ? __atomic_load_n(&pq->_stat->layout_epoch, __ATOMIC_ACQUIRE) : 0u;
                }
            }
            _backing = bk;
        }
    } else {
        A830TextureBacking *bk = makeDirectBacking(A830StorageLayoutLinear, plan.plannedBpr);
        bk->_ownsBo = YES;
        NmA830Ubwc4Layout tmpUbwc{};
        NmA830Tiled63Layout tmpTiled{};
        if (plan.layout == a830::pm4::A830PlannedLayout::Ubwc5 &&
            nm_a830_compute_ubwc4_layout(static_cast<uint32_t>(_width),
                                         static_cast<uint32_t>(_height),
                                         _nmPixelFormat, 1u, 1u, 1u, &tmpUbwc) == NM_EMIT_OK &&
            tmpUbwc.total_bo_bytes > 0ULL) {
            bk->_storageLayout  = A830StorageLayoutUbwc5;
            bk->_ubwcNeedsClear = YES;
            a830PopulateUbwc5Backing(bk, tmpUbwc);
            if (a830ProfEnabled()) gA830Prof.tiled63Allocs.fetch_add(1ULL, std::memory_order_relaxed);
            bk->_bytesPerRow = tmpUbwc.pixel_pitch;
            const BOOL ok = dev
                ? [dev a830AcquirePooledBo:tmpUbwc.total_bo_bytes flags:A830_BO_UBWC5 conn:conn ctxHandle:ctxHandle zeroInit:NO outBo:&bk->_bo]
                : a830AllocBo(conn, ctxHandle, tmpUbwc.total_bo_bytes, A830_BO_UBWC5, bk->_bo);
            if (!ok) return nil;
        } else if (plan.layout == a830::pm4::A830PlannedLayout::Tiled63 &&
                   nm_a830_compute_tiled63_layout(static_cast<uint32_t>(_width),
                                                  static_cast<uint32_t>(_height),
                                                  _nmPixelFormat,
                                                  static_cast<uint32_t>(sampleCount),
                                                  layers ? layers : 1u,
                                                  &tmpTiled) == NM_EMIT_OK &&
                   tmpTiled.total_bo_bytes > 0ULL) {
            bk->_storageLayout = A830StorageLayoutTiled63;
            bk->_tiled63Layout = tmpTiled;
            if (a830ProfEnabled()) gA830Prof.tiled63Allocs.fetch_add(1ULL, std::memory_order_relaxed);
            bk->_bytesPerRow = tmpTiled.pixel_pitch;
            const BOOL ok = dev
                ? [dev a830AcquirePooledBo:tmpTiled.total_bo_bytes flags:0u conn:conn ctxHandle:ctxHandle zeroInit:NO outBo:&bk->_bo]
                : a830AllocBo(conn, ctxHandle, tmpTiled.total_bo_bytes, 0u, bk->_bo);
            if (!ok) return nil;
        } else if (_nmPixelFormat == NM_FMT_DEPTH32_FLOAT_STENCIL8) {
            const uint32_t sc = static_cast<uint32_t>(sampleCount);
            const uint32_t alignedH = (static_cast<uint32_t>(_height) + 3u) & ~3u;
            const uint32_t depthStride = ((static_cast<uint32_t>(_width) * 4u * sc) + 63u) & ~63u;
            const uint32_t stencilStride = ((static_cast<uint32_t>(_width) * sc) + 63u) & ~63u;
            const uint64_t depthSliceBytes = ((static_cast<uint64_t>(alignedH) * depthStride) + 4095ULL) & ~4095ULL;
            const uint64_t stencilSliceBytes = ((static_cast<uint64_t>(alignedH) * stencilStride) + 4095ULL) & ~4095ULL;
            const uint64_t allDepthBytes = depthSliceBytes * (layers ? layers : 1u);
            const uint64_t totalBytes = allDepthBytes + stencilSliceBytes * (layers ? layers : 1u);
            bk->_bytesPerRow       = depthStride;
            bk->_linearBytesPerRow = depthStride;
            bk->_plane1Offset      = allDepthBytes;
            bk->_plane1BytesPerRow = stencilStride;
            const uint32_t boFlags = (sm == MTLStorageModePrivate) ? 0u : A830_BO_CPU_MAP;
            const BOOL ok = dev
                ? [dev a830AcquirePooledBo:(totalBytes ? totalBytes : 4096ULL) flags:boFlags conn:conn ctxHandle:ctxHandle zeroInit:NO outBo:&bk->_bo]
                : a830AllocBo(conn, ctxHandle, totalBytes ? totalBytes : 4096ULL, boFlags, bk->_bo);
            if (!ok) return nil;
        } else {
            uint64_t sz = static_cast<uint64_t>(plan.plannedBpr) * _height * layers;
            if (nm_a830_compute_linear_mip_layout_ex(static_cast<uint32_t>(_width),
                                                     static_cast<uint32_t>(_height),
                                                     _nmPixelFormat,
                                                     static_cast<uint32_t>(_mipmapLevelCount),
                                                     layers ? layers : 1u,
                                                     plan.plannedBpr,
                                                     &bk->_mipLayout) == NM_EMIT_OK &&
                bk->_mipLayout.total_bo_bytes > 0ULL) {
                bk->_hasMipLayout = YES;
                sz = bk->_mipLayout.total_bo_bytes;
            }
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
    bk->_storageLayout     = A830StorageLayoutLinear;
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
    bk->_linearBytesPerRow = bpr;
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
    // UBWC5 TextureView capability gate: same-geometry UBWC5-compatible format reinterpretation
    // (e.g. BGRA8Unorm <-> BGRA8Unorm_sRGB) stays compressed natively. Any view that changes
    // dimensions, mip/slice, texture type, or reinterprets into a non-UBWC5 format forbids UBWC5
    // on the shared backing so TPL1/RB never compute mismatched flag/pixel offsets.
    if ([_backing isUbwc5]) {
        const auto viewFmtDesc   = a830::pm4::lookupA830Format(static_cast<uint32_t>(fmt));
        const auto parentFmtDesc = a830::pm4::lookupA830Format(static_cast<uint32_t>(parent->_pixelFormat));
        const BOOL viewUbwc5Compatible =
            (type == MTLTextureType2D) &&
            (_parentRelativeLevel == 0) && (_parentRelativeSlice == 0) &&
            (_mipmapLevelCount == 1) && (_arrayLength == 1) &&
            (_width == _backing->_width) && (_height == _backing->_height) &&
            ((viewFmtDesc.caps & a830::pm4::A830_FMT_CAP_UBWC5) != 0u) &&
            (viewFmtDesc.bpp == parentFmtDesc.bpp);
        if (!viewUbwc5Compatible) {
            if (_backing->_ubwcNeedsClear) {
                [_backing degradeUbwc5ToLinearOnCommandBuffer:nil preservePixels:NO];
            } else {
                _backing->_ubwc5Forbidden = YES;
            }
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
    if (_backing->_ubwc5Forbidden && [_backing isUbwc5]) {
        [_backing degradeUbwc5ToLinearOnCommandBuffer:cb preservePixels:YES];
    }
    if (_backing->_iosurface && cb && cb->_queue && cb->_queue->_stat) {
        [_backing syncCrossProcessLayoutWithStat:cb->_queue->_stat
                                        forWrite:NO
                                      loadAction:MTLLoadActionLoad
                                          cmdBuf:cb];
    }
    if ([_backing needsCpuSync]) [_backing syncFromIOSurface];
    else if ([_backing isGpuYuvToRgb]) [_backing emitGpuYuvToRgbOnCommandBuffer:cb];
    if (_backing->_iosurface && cb) [cb noteReadIOSurface:_backing->_iosurface];
}

- (void)a830PrepareRenderLoadOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb
                                  loadAction:(MTLLoadAction)loadAction {
    if (_backing->_ubwc5Forbidden && [_backing isUbwc5]) {
        [_backing degradeUbwc5ToLinearOnCommandBuffer:cb
                                       preservePixels:(loadAction == MTLLoadActionLoad)];
    }
    if (_backing->_iosurface && cb && cb->_queue && cb->_queue->_stat) {
        [_backing syncCrossProcessLayoutWithStat:cb->_queue->_stat
                                        forWrite:YES
                                      loadAction:loadAction
                                          cmdBuf:cb];
    }
    if (loadAction == MTLLoadActionLoad) {
        if ([_backing needsCpuSync]) [_backing syncFromIOSurface];
        else if ([_backing isGpuRotated]) [_backing emitGpuRotateLoadOnCommandBuffer:cb];
    }
}

- (void)a830NoteGpuWriteOnCommandBuffer:(A830DirectMetalCommandBuffer *)cb {
    if (!cb) return;
    if ([_backing needsCpuSync]) [cb noteBackingCpuWriteback:_backing];
    if (_backing->_iosurface) {
        BOOL effScanout = _backing->_kernelUbwc5Bound;
        const BOOL isUbwcNow = [_backing isUbwc5];
        if (!effScanout && !isUbwcNow && _backing->_device) {
            const uint32_t sid = IOSurfaceGetID(_backing->_iosurface);
            if ([_backing->_device a830IsIOSurfaceUbwc5Bound:sid]) {
                effScanout = YES;
                [_backing->_device a830SetIOSurfaceUbwc5State:sid bound:YES active:NO initialized:NO];
            }
        }
        [cb noteWriteIOSurface:_backing->_iosurface
                isScanoutUbwc5:effScanout
                    isUbwc5Now:isUbwcNow];
    }
}

- (uint16_t)a830EffectiveLayout {
    if ([_backing isUbwc5] && _mipmapLevelCount == 1 && _arrayLength == 1) return NM_LAYOUT_UBWC_4;
    if ([_backing isTiled63] && _mipmapLevelCount == 1) return NM_LAYOUT_TILED_6_3;
    return NM_LAYOUT_LINEAR;
}

- (void)a830BakeTextureDescriptor {
    _hwTexDescValid = NO;
    const uint64_t baseIova = [self a830BaseIova];
    if (baseIova == 0ULL || [_backing isMemoryless]) return;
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
        tp.array_pitch_bytes   = (effLay == NM_LAYOUT_UBWC_4) ? _backing->_nmUbwcLayout.pixel_layer_size :
                                 (effLay == NM_LAYOUT_TILED_6_3) ? _backing->_tiled63Layout.layer_size :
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

- (BOOL)a830BindUbwc5Scanout   { return [_backing bindDpuScanoutDeferred:NO]; }
- (void)a830UnbindUbwc5Scanout { [_backing unbindDpuScanout]; }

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
- (BOOL)allowGPUOptimizedContents    { return [_backing isUbwc5]; }
- (IOSurfaceRef)iosurface            { return _backing->_iosurface; }
- (NSUInteger)iosurfacePlane         { return _backing->_iosurfacePlane; }
- (NSUInteger)allocatedSize          { return static_cast<NSUInteger>([self a830BaseSize]); }
- (MTLStorageMode)storageMode        { return [_backing isMemoryless] ? MTLStorageModeMemoryless : static_cast<MTLStorageMode>((_options >> 4) & 0xF); }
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
    if (_backing->_storageLayout != A830StorageLayoutLinear) {
        if (!_backing->_iosurface || _backing->_storageLayout != A830StorageLayoutUbwc5) return;
    }
    if ([_backing needsCpuSync]) [_backing syncFromIOSurface];
    uint8_t *base = reinterpret_cast<uint8_t *>([self a830BaseCpuPtr]);
    const BOOL lockSurface = (!base && _backing->_iosurface != nullptr);
    if (lockSurface) {
        // Under Model B, IOSurfaceLock transparently triggers hardware A2D UBWC5->Linear
        // decompression in kernel MiniIOSurfaceUserClient::lockCommon() and bumps layout_epoch.
        IOSurfaceLock(_backing->_iosurface, 0, nullptr);
        if (_backing->_storageLayout == A830StorageLayoutUbwc5) {
            _backing->_storageLayout  = A830StorageLayoutLinear;
            _backing->_bytesPerRow    = _backing->_linearBytesPerRow;
            _backing->_ubwcNeedsClear = NO;
            _backing->_layoutGen++;
            if (_backing->_device) {
                [_backing->_device a830SetIOSurfaceUbwc5State:IOSurfaceGetID(_backing->_iosurface)
                                                        bound:NO active:NO initialized:NO];
            }
        }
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
    if (_backing->_storageLayout != A830StorageLayoutLinear) {
        if (!_backing->_iosurface || _backing->_storageLayout != A830StorageLayoutUbwc5) return;
    }
    if ([_backing needsCpuSync]) [_backing syncFromIOSurface];
    uint8_t *base = reinterpret_cast<uint8_t *>([self a830BaseCpuPtr]);
    const BOOL lockSurface = (!base && _backing->_iosurface != nullptr);
    if (lockSurface) {
        // Under Model B, IOSurfaceLock transparently triggers hardware A2D UBWC5->Linear
        // decompression in kernel MiniIOSurfaceUserClient::lockCommon() and bumps layout_epoch.
        IOSurfaceLock(_backing->_iosurface, kIOSurfaceLockReadOnly, nullptr);
        if (_backing->_storageLayout == A830StorageLayoutUbwc5) {
            _backing->_storageLayout  = A830StorageLayoutLinear;
            _backing->_bytesPerRow    = _backing->_linearBytesPerRow;
            _backing->_ubwcNeedsClear = NO;
            _backing->_layoutGen++;
            if (_backing->_device) {
                [_backing->_device a830SetIOSurfaceUbwc5State:IOSurfaceGetID(_backing->_iosurface)
                                                        bound:NO active:NO initialized:NO];
            }
        }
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

@implementation A830DirectMetalComputePipeline

+ (void)initialize {
    if (self == [A830DirectMetalComputePipeline class]) {
        attachProtocolIfPresent(self, "MTLComputePipelineState");
        attachProtocolIfPresent(self, "MTLComputePipelineStateSPI");
    }
}

- (void)dealloc {
    a830FreeBo(_conn, _ctxHandle, _shaderBo);
    a830FreeBo(_conn, _ctxHandle, _pm4Bo);
    a830FreeBo(_conn, _ctxHandle, _pvtBo);
}

- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (NSUInteger)threadExecutionWidth { return _usesSimdgroupMatrix ? 32 : 64; } // Adreno 830 native wave64 (virtual 32-lane for simdgroup_matrix)
- (NSUInteger)staticThreadgroupMemoryLength { return _sharedBytes; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims {
    if (_imageblockDataSize == 0u) return 0;
    const NSUInteger w = dims.width ? dims.width : 1;
    const NSUInteger h = dims.height ? dims.height : 1;
    return ((w * h * static_cast<NSUInteger>(_imageblockDataSize)) + 15u) & ~static_cast<NSUInteger>(15u);
}
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (NSUInteger)uniqueIdentifier { return 0; }
- (NSUInteger)resourceIndex { return 0; }
@end

@implementation A830DirectMetalRenderPipeline

+ (void)initialize {
    if (self == [A830DirectMetalRenderPipeline class]) {
        attachProtocolIfPresent(self, "MTLRenderPipelineState");
        attachProtocolIfPresent(self, "MTLRenderPipelineStateSPI");
    }
}

- (void)dealloc {
    a830FreeBo(_conn, _ctxHandle, _vsBo);
    a830FreeBo(_conn, _ctxHandle, _fsBo);
    a830FreeBo(_conn, _ctxHandle, _vsPvtBo);
    a830FreeBo(_conn, _ctxHandle, _fsPvtBo);
    a830FreeBo(_conn, _ctxHandle, _pm4Bo);
}

- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 1024; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims { (void)dims; return 0; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (id)newVertexShaderDebugInfo { return nil; }
- (id)newFragmentShaderDebugInfo { return nil; }
- (NSUInteger)uniqueIdentifier { return 0; }
- (NSUInteger)resourceIndex { return 0; }
@end

@implementation A830DirectMetalCommandQueue

+ (void)initialize {
    if (self == [A830DirectMetalCommandQueue class]) {
        attachProtocolIfPresent(self, "MTLCommandQueue");
        attachProtocolIfPresent(self, "MTLCommandQueueSPI");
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
    _lastSubmittedFence.store(0ULL, std::memory_order_relaxed);
    _totalDoorbells.store(0ULL, std::memory_order_relaxed);
    _totalCommits.store(0ULL, std::memory_order_relaxed);
    dispatch_queue_attr_t hiAttr =
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    _fenceWaitQueue = dispatch_queue_create("com.a830direct.metal.fencewait", hiAttr);
    _handlerQueue   = dispatch_queue_create("com.a830direct.metal.handlers", hiAttr);

    // Share the device's A830DirectUserClient so all device BOs share the exact same SMMU TTBR0!
    // Adopt the device's primary context first so a process consumes only 1 GMU HW slot out of 16!
    auto &io = a830::iokit::api();
    _conn = dev ? [dev boConnection] : 0;
    if (!io.loaded() || !_conn) {
        fprintf(stderr, "[A830DirectMetal] CommandQueue missing IOKit/conn (loaded=%d conn=0x%x)\n",
                io.loaded() ? 1 : 0, (unsigned)_conn);
        return nil;
    }

    // Strictly 1 GMU HWSCHED slot per process: if the device already has a live primary
    // queue, multiplex onto it immediately so multi-queue daemons (backboardd, SpringBoard)
    // never exhaust the 16 hardware HWSCHED slots.
    if (A830DirectMetalCommandQueue *existing = dev ? [dev primaryQueue] : nil) {
        _sharedTarget = existing;
        return self;
    }

    A830CreateContextReply crep{};
    _ownsContext = NO;
    if (dev && [dev tryAdoptPrimaryContext:&crep forQueue:self]) {
        _ownsContext = NO;
    } else {
        A830DirectMetalCommandQueue *primary = dev ? [dev primaryQueue] : nil;
        if (primary) {
            _sharedTarget = primary;
            return self;
        }
        A830CreateContextReq creq{};
        creq.flags      = A830_CTX_PRIO_NORMAL;
        creq.ring_slots = A830_SUBMIT_RING_SLOTS;
        size_t crsz = sizeof(crep);
        kern_return_t kr = io.callStruct(_conn, A830_METHOD_CREATE_CONTEXT, &creq, sizeof(creq), &crep, &crsz);
        if (kr != KERN_SUCCESS || crep.ctx_handle == 0u) {
            fprintf(stderr, "[A830DirectMetal] CommandQueue CREATE_CONTEXT failed kr=0x%x handle=%u\n",
                    (unsigned)kr, crep.ctx_handle);
            return nil;
        }
        _ownsContext = YES;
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
        if (_ownsContext) {
            A830DestroyContextReq dreq{ _ctxHandle, 0u };
            io.callStruct(_conn, A830_METHOD_DESTROY_CONTEXT, &dreq, sizeof(dreq), nullptr, nullptr);
        } else if (dev) {
            [dev releasePrimaryContextForQueue:self];
        }
        _ctxHandle = 0u;
        return nil;
    }
    _ring = reinterpret_cast<A830SubmitRing *>(ringVa);
    _hwTs = reinterpret_cast<const A830HwTimestamps *>(tsVa);
    _stat = reinterpret_cast<const A830StatPage *>(statVa);

    // When re-adopting a device's primary context across multiple MTLCommandQueues,
    // advance _nextFence strictly past _stat->done_fence and any prior queue's high-water
    // mark so fence_seq stays monotonically increasing (never aliases retired fences!).
    uint64_t startFence = 1ULL;
    const uint64_t statDone = _stat ? __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE) : 0ULL;
    if (statDone + 1ULL > startFence) startFence = statDone + 1ULL;
    if (!_ownsContext && dev) {
        const uint64_t devNext = dev->_primaryNextFence.load(std::memory_order_acquire);
        if (devNext > startFence) startFence = devNext;
    }
    _nextFence.store(startFence, std::memory_order_release);
    _lastSubmittedFence.store(startFence - 1ULL, std::memory_order_release);

    // Generic demand-scaled ring sizing (zero process-name special-casing):
    // Start lean proportional to the process's real XNU memory limit and auto-grow
    // 2x up to 16 MiB IB1 / 32 MiB Scratch whenever slice wrap/spill pressure occurs
    // (serving compositors AND heavy 3D games equally while keeping tight daemons tiny).
    const uint64_t memLim = dev ? dev->_procMemLimitBytes : 0ULL;
    const bool tightMem = (memLim > 0ULL && memLim <= (256ULL << 20));
    const uint64_t initIbBytes      = tightMem ? (2ULL << 20)  : (4ULL << 20);
    const uint64_t initScratchBytes = tightMem ? (4ULL << 20)  : (8ULL << 20);
    uint64_t maxIbBytes             = tightMem ? (8ULL << 20)  : (16ULL << 20);
    uint64_t maxScratchBytes        = tightMem ? (16ULL << 20) : (32ULL << 20);
    if (memLim > 0ULL) {
        const uint64_t cap = memLim / 8ULL;
        if (maxIbBytes > cap && cap >= initIbBytes)           maxIbBytes = cap;
        if (maxScratchBytes > cap && cap >= initScratchBytes) maxScratchBytes = cap;
    }
    _ibArenaMaxBytes      = maxIbBytes;
    _scratchArenaMaxBytes = maxScratchBytes;
    _ibArenaPressure      = 0u;
    _scratchArenaPressure = 0u;
    _ibArenaGrowing       = NO;
    _scratchArenaGrowing  = NO;
    _epochPool = std::make_unique<a830::runtime::EpochReclaimPool<const void *, 8192u>>();
    _epochLastFence = 0ULL;
    if (!a830AllocBo(_conn, _ctxHandle, initIbBytes, A830_BO_CPU_MAP | A830_BO_IB1, _ibArenaBo) ||
        !a830AllocBo(_conn, _ctxHandle, initScratchBytes, A830_BO_CPU_MAP, _scratchBo)) {
        fprintf(stderr, "[A830DirectMetal] CommandQueue IB/scratch BO alloc failed\n");
        a830FreeBo(_conn, _ctxHandle, _ibArenaBo);
        a830FreeBo(_conn, _ctxHandle, _scratchBo);
        if (_ownsContext) {
            A830DestroyContextReq dreq{ _ctxHandle, 0u };
            io.callStruct(_conn, A830_METHOD_DESTROY_CONTEXT, &dreq, sizeof(dreq), nullptr, nullptr);
        } else if (dev) {
            [dev releasePrimaryContextForQueue:self];
        }
        _ctxHandle = 0u;
        return nil;
    }
    _ibCursorDw = 0u;
    std::memset(_ibSliceFence, 0, sizeof(_ibSliceFence));
    std::memset(_ibSliceActive, 0, sizeof(_ibSliceActive));
    _scratchCursor = 0u;
    std::memset(_scratchSliceFence, 0, sizeof(_scratchSliceFence));
    std::memset(_scratchSliceActive, 0, sizeof(_scratchSliceActive));
    return self;
}

- (void)dealloc {
    a830ProfDumpAndReset("queue_dealloc");
    if (_sharedTarget) {
        _sharedTarget = nil;
        return;
    }
    const uint64_t lastF = _lastSubmittedFence.load(std::memory_order_acquire);
    if (lastF > 0ULL && _stat && __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE) < lastF) {
        [self waitForFenceSeq:lastF scheduledOnly:NO];
    }
    {
        std::vector<const void *> drain;
        {
            std::lock_guard<std::mutex> rg(_retireLock);
            if (_epochPool) {
                _epochPool->drainAll([&](const void *p) { if (p) drain.push_back(p); });
            }
            while (!_epochOverflow.empty()) {
                if (_epochOverflow.front().cfRef) drain.push_back(_epochOverflow.front().cfRef);
                _epochOverflow.pop_front();
            }
        }
        for (const void *p : drain) CFRelease(p);
    }
    auto &io = a830::iokit::api();
    if (_conn && _ctxHandle && io.loaded()) {
        a830FreeBo(_conn, _ctxHandle, _ibArenaBo);
        a830FreeBo(_conn, _ctxHandle, _scratchBo);
        if (_ring) io.unmapMem64(_conn, _ringToken, mach_task_self(), reinterpret_cast<mach_vm_address_t>(_ring));
        if (_hwTs) io.unmapMem64(_conn, _hwTsToken, mach_task_self(), reinterpret_cast<mach_vm_address_t>(_hwTs));
        if (_stat) io.unmapMem64(_conn, _statToken, mach_task_self(), reinterpret_cast<mach_vm_address_t>(_stat));
        if (_ownsContext) {
            A830DestroyContextReq dreq{ _ctxHandle, 0u };
            io.callStruct(_conn, A830_METHOD_DESTROY_CONTEXT, &dreq, sizeof(dreq), nullptr, nullptr);
        } else if (_device) {
            const uint64_t curNext = _nextFence.load(std::memory_order_acquire);
            uint64_t prev = _device->_primaryNextFence.load(std::memory_order_acquire);
            while (curNext > prev && !_device->_primaryNextFence.compare_exchange_weak(
                       prev, curNext, std::memory_order_acq_rel)) {}
            [_device releasePrimaryContextForQueue:self];
        }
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

- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor {
    const BOOL retained = descriptor ? descriptor.retainedReferences : YES;
    return reinterpret_cast<id<MTLCommandBuffer>>([[A830DirectMetalCommandBuffer alloc] initWithA830Queue:self retainedReferences:retained]);
}

- (void)insertDebugCaptureBoundary {}
- (BOOL)setGPUPriority:(NSUInteger)priority { _gpuPriority = priority; return YES; }
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset { (void)offset; _gpuPriority = priority; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority { _backgroundGpuPriority = priority; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset { (void)offset; _backgroundGpuPriority = priority; return YES; }
- (NSUInteger)getGPUPriority { return _gpuPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _backgroundGpuPriority; }
- (void)setCompletionQueue:(dispatch_queue_t)queue {
    // Only redirect handler delivery; GPU fence waits ALWAYS remain on `_fenceWaitQueue`
    // so we never block QuartzCore's serial completion queue waiting for GPU EOP!
    if (queue) _handlerQueue = queue;
}

- (uint64_t)lastSubmittedFence {
    if (_sharedTarget) return [_sharedTarget lastSubmittedFence];
    return _lastSubmittedFence.load(std::memory_order_acquire);
}

- (void)retainResources:(NSArray *)resources untilFence:(uint64_t)fence {
    if (_sharedTarget) {
        [_sharedTarget retainResources:resources untilFence:fence];
        return;
    }
    if (!resources || resources.count == 0 || fence == 0ULL) return;
    std::vector<const void *> ptrs;
    ptrs.reserve(resources.count);
    for (id obj in resources) {
        if (obj) ptrs.push_back(CFRetain((__bridge CFTypeRef)obj));
    }
    [self deferRetainedPtrs:ptrs untilFence:fence];
}

- (void)deferRetainedPtrs:(std::vector<const void *> &)ptrs untilFence:(uint64_t)fence {
    if (_sharedTarget) {
        [_sharedTarget deferRetainedPtrs:ptrs untilFence:fence];
        return;
    }
    if (ptrs.empty() || fence == 0ULL) {
        for (const void *p : ptrs) { if (p) CFRelease(p); }
        ptrs.clear();
        return;
    }
    std::lock_guard<std::mutex> rg(_retireLock);
    const uint64_t effFence = (fence > _epochLastFence) ? fence : _epochLastFence;
    _epochLastFence = effFence;
    for (const void *p : ptrs) {
        if (!p) continue;
        if (_epochPool && _epochOverflow.empty() && _epochPool->defer(effFence, p)) {
            continue;
        }
        _epochOverflow.push_back(A830EpochOverflowEntry{ effFence, p });
    }
    ptrs.clear();
}

- (uint32_t)reapRetiredResources {
    if (_sharedTarget) {
        return [_sharedTarget reapRetiredResources];
    }
    if (!_stat) return 0u;
    const uint64_t done = __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE);
    std::vector<const void *> toRelease;
    {
        std::lock_guard<std::mutex> rg(_retireLock);
        if (_epochPool && _epochPool->pending() > 0u) {
            _epochPool->reclaim(done, [&](const void *p) {
                if (p) toRelease.push_back(p);
            });
        }
        while (!_epochOverflow.empty() && _epochOverflow.front().fence <= done) {
            if (_epochOverflow.front().cfRef) toRelease.push_back(_epochOverflow.front().cfRef);
            _epochOverflow.pop_front();
        }
    }
    // Release outside `_retireLock` so BO pool returns never nest `_boPoolLock` under `_retireLock`.
    for (const void *p : toRelease) {
        CFRelease(p);
    }
    return static_cast<uint32_t>(toRelease.size());
}

- (void)borrowBatch:(a830::pm4::A830Pm4BatchBuilder &)outBatch retVec:(std::vector<const void *> &)outRet {
    if (_sharedTarget) {
        [_sharedTarget borrowBatch:outBatch retVec:outRet];
        return;
    }
    std::lock_guard<std::mutex> g(_batchPoolLock);
    if (!_batchPool.empty()) {
        outBatch = std::move(_batchPool.back());
        _batchPool.pop_back();
    }
    if (!_retVecPool.empty()) {
        outRet = std::move(_retVecPool.back());
        _retVecPool.pop_back();
    }
}

- (void)returnBatch:(a830::pm4::A830Pm4BatchBuilder &)batch retVec:(std::vector<const void *> &)ret {
    if (_sharedTarget) {
        [_sharedTarget returnBatch:batch retVec:ret];
        return;
    }
    batch.reset(1ULL, 1ULL, true);
    ret.clear();
    std::lock_guard<std::mutex> g(_batchPoolLock);
    if (_batchPool.size() < 8u && batch.payloadBytes() == 0u) {
        _batchPool.push_back(std::move(batch));
    }
    if (_retVecPool.size() < 8u && ret.capacity() <= 4096u) {
        _retVecPool.push_back(std::move(ret));
    }
}

- (uint32_t)a830GpuFreqMhz {
    if (_sharedTarget) return [_sharedTarget a830GpuFreqMhz];
    return _stat ? __atomic_load_n(&_stat->gpu_freq_mhz, __ATOMIC_RELAXED) : 0u;
}

- (void)finishCommandBufferSlices:(A830DirectMetalCommandBuffer *)cb fence:(uint64_t)fence {
    if (_sharedTarget) {
        [_sharedTarget finishCommandBufferSlices:cb fence:fence];
        return;
    }
    if (!cb) return;
    std::lock_guard<std::mutex> g(_arenaLock);
    const uint8_t sMask = cb->_scratchSliceMask;
    const uint8_t iMask = cb->_ibSliceMask;
    cb->_scratchSliceMask = 0u;
    cb->_ibSliceMask = 0u;
    for (uint32_t s = 0u; s < 8u; ++s) {
        if (sMask & (1u << s)) {
            if (fence > _scratchSliceFence[s]) _scratchSliceFence[s] = fence;
            if (_scratchSliceActive[s] > 0u) _scratchSliceActive[s]--;
        }
    }
    for (uint32_t s = 0u; s < 4u; ++s) {
        if (iMask & (1u << s)) {
            if (fence > _ibSliceFence[s]) _ibSliceFence[s] = fence;
            if (_ibSliceActive[s] > 0u) _ibSliceActive[s]--;
        }
    }
}

- (a830::runtime::IbSlice)allocIbSlice:(uint32_t)dwords {
    return [self allocIbSlice:dwords forCmdBuf:nil];
}

- (a830::runtime::IbSlice)allocIbSlice:(uint32_t)dwords forCmdBuf:(A830DirectMetalCommandBuffer *)cb {
    if (_sharedTarget) return [_sharedTarget allocIbSlice:dwords forCmdBuf:cb];
    a830::runtime::IbSlice out{};
    if (dwords == 0u || !_ibArenaBo.cpuPtr) return out;
    static constexpr uint32_t kAlignDw = a830::runtime::IbRingArena::kAlignDwords;
    static constexpr uint32_t kIbSlices = 4u;
    const uint32_t aligned = (dwords + kAlignDw - 1u) & ~(kAlignDw - 1u);
    const uint32_t capDw = static_cast<uint32_t>(_ibArenaBo.sizeBytes / 4ULL);
    const uint32_t sliceDw = capDw / kIbSlices;

    auto spillIb = [&]() -> a830::runtime::IbSlice {
        A830DirectMetalBuffer *ov = [[A830DirectMetalBuffer alloc] initWithDevice:_device
                                                                             conn:_conn
                                                                        ctxHandle:_ctxHandle
                                                                           length:static_cast<NSUInteger>(aligned) * 4u
                                                                          options:MTLResourceStorageModeShared];
        a830::runtime::IbSlice s{};
        if (!ov || !ov->_bo.iova || !ov->_bo.cpuPtr) return s;
        if (cb) [cb retainResourceIfNeeded:ov];
        else [self retainResources:@[ov] untilFence:(_lastSubmittedFence.load(std::memory_order_acquire) + 1ULL)];
        s.cpuPtr = reinterpret_cast<uint32_t *>(ov->_bo.cpuPtr);
        s.iova = ov->_bo.iova;
        s.capacityDwords = aligned;
        return s;
    };
    if (aligned > sliceDw) return spillIb();

    for (;;) {
        uint64_t waitFence = 0ULL;
        bool spill = false;
        uint64_t tryGrowTo = 0ULL;
        {
            std::lock_guard<std::mutex> g(_arenaLock);
            const uint32_t curCapDw = static_cast<uint32_t>(_ibArenaBo.sizeBytes / 4ULL);
            const uint32_t curSliceDw = curCapDw / kIbSlices;
            if (aligned > curSliceDw) {
                _ibArenaPressure++;
                spill = true;
            } else {
                uint32_t cur = _ibCursorDw;
                if (cur >= curCapDw) cur = 0u;
                const uint32_t curSlice = cur / curSliceDw;
                const uint32_t sliceEnd = (curSlice + 1u) * curSliceDw;
                uint32_t allocDw = cur;
                uint32_t targetSlice = curSlice;
                if (cur + aligned > sliceEnd) {
                    targetSlice = (curSlice + 1u) % kIbSlices;
                    allocDw = targetSlice * curSliceDw;
                }
                const bool enteringFreshSlice = (allocDw == targetSlice * curSliceDw);
                if (enteringFreshSlice && _ibArenaPressure >= 2u && !_ibArenaGrowing &&
                    _ibArenaBo.sizeBytes < _ibArenaMaxBytes) {
                    const uint32_t actSum = _ibSliceActive[0] + _ibSliceActive[1] + _ibSliceActive[2] + _ibSliceActive[3];
                    if (actSum == 0u) {
                        _ibArenaGrowing = YES;
                        tryGrowTo = _ibArenaBo.sizeBytes * 2ULL;
                        if (tryGrowTo > _ibArenaMaxBytes) tryGrowTo = _ibArenaMaxBytes;
                    }
                }
                if (tryGrowTo == 0ULL) {
                    if (enteringFreshSlice) {
                        if (_ibSliceActive[targetSlice] > 0u) {
                            _ibArenaPressure++;
                            spill = true;
                        } else {
                            const uint64_t fence = _ibSliceFence[targetSlice];
                            const uint64_t done = _stat ? __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE) : 0ULL;
                            if (fence > 0ULL && done < fence) {
                                _ibArenaPressure++;
                                waitFence = fence;
                            }
                        }
                    }
                    if (!spill && waitFence == 0ULL) {
                        _ibCursorDw = allocDw + aligned;
                        if (cb != nil) {
                            if ((cb->_ibSliceMask & (1u << targetSlice)) == 0u) {
                                cb->_ibSliceMask |= static_cast<uint8_t>(1u << targetSlice);
                                _ibSliceActive[targetSlice]++;
                            }
                        } else {
                            const uint64_t f = _lastSubmittedFence.load(std::memory_order_acquire) + 1ULL;
                            if (f > _ibSliceFence[targetSlice]) _ibSliceFence[targetSlice] = f;
                        }
                        out.cpuPtr = reinterpret_cast<uint32_t *>(_ibArenaBo.cpuPtr) + allocDw;
                        out.iova = _ibArenaBo.iova + static_cast<uint64_t>(allocDw) * 4ULL;
                        out.capacityDwords = aligned;
                        return out;
                    }
                }
            }
        }
        if (tryGrowTo > 0ULL) {
            A830BoAllocation newBo{};
            const bool ok = a830AllocBo(_conn, _ctxHandle, tryGrowTo, A830_BO_CPU_MAP | A830_BO_IB1, newBo);
            A830BoAllocation oldBo{};
            uint64_t retireFence = 0ULL;
            {
                std::lock_guard<std::mutex> g(_arenaLock);
                _ibArenaGrowing = NO;
                const uint32_t actSum = _ibSliceActive[0] + _ibSliceActive[1] + _ibSliceActive[2] + _ibSliceActive[3];
                if (ok && actSum == 0u && newBo.sizeBytes > _ibArenaBo.sizeBytes) {
                    oldBo = _ibArenaBo;
                    for (uint32_t si = 0u; si < kIbSlices; ++si) {
                        if (_ibSliceFence[si] > retireFence) retireFence = _ibSliceFence[si];
                        _ibSliceFence[si] = 0ULL;
                    }
                    _ibArenaBo = newBo;
                    newBo = A830BoAllocation{};
                    _ibCursorDw = 0u;
                    _ibArenaPressure = 0u;
                } else {
                    _ibArenaPressure = 0u;
                }
            }
            if (newBo.handle != 0ULL) a830FreeBo(_conn, _ctxHandle, newBo);
            if (oldBo.handle != 0ULL) {
                if (retireFence == 0ULL) retireFence = _lastSubmittedFence.load(std::memory_order_acquire);
                if (retireFence == 0ULL) {
                    a830FreeBo(_conn, _ctxHandle, oldBo);
                } else {
                    A830RetiredBoHolder *h = [A830RetiredBoHolder new];
                    h->_conn = _conn; h->_ctxHandle = _ctxHandle; h->_bo = oldBo;
                    [self retainResources:@[h] untilFence:retireFence];
                }
            }
            continue;
        }
        if (spill) return spillIb();
        if (waitFence > 0ULL) {
            const uint64_t wt0 = a830ProfEnabled() ? nowNs() : 0ULL;
            [self waitForFenceSeq:waitFence scheduledOnly:NO];
            if (wt0) {
                gA830Prof.sliceWaitCalls.fetch_add(1ULL, std::memory_order_relaxed);
                gA830Prof.sliceWaitNs.fetch_add(nowNs() - wt0, std::memory_order_relaxed);
            }
        }
    }
}

- (uint64_t)allocScratchSlab:(uint32_t)bytes outCpuPtr:(void **)outCpu {
    return [self allocScratchSlab:bytes outCpuPtr:outCpu zeroInit:YES forCmdBuf:nil];
}

- (uint64_t)allocScratchSlab:(uint32_t)bytes outCpuPtr:(void **)outCpu zeroInit:(BOOL)zeroInit forCmdBuf:(A830DirectMetalCommandBuffer *)cb {
    if (_sharedTarget) return [_sharedTarget allocScratchSlab:bytes outCpuPtr:outCpu zeroInit:zeroInit forCmdBuf:cb];
    if (outCpu) *outCpu = nullptr;
    if (bytes == 0u || !_scratchBo.cpuPtr) return 0ULL;
    static constexpr uint32_t kScratchSlices = 8u;
    const uint32_t aligned = (bytes + 63u) & ~63u;

    auto spillScratch = [&]() -> uint64_t {
        A830DirectMetalBuffer *ov = [[A830DirectMetalBuffer alloc] initWithDevice:_device
                                                                             conn:_conn
                                                                        ctxHandle:_ctxHandle
                                                                           length:aligned
                                                                          options:MTLResourceStorageModeShared];
        if (!ov || !ov->_bo.iova || !ov->_bo.cpuPtr) return 0ULL;
        if (zeroInit) std::memset(ov->_bo.cpuPtr, 0, aligned);
        if (cb) [cb retainResourceIfNeeded:ov];
        else [self retainResources:@[ov] untilFence:(_lastSubmittedFence.load(std::memory_order_acquire) + 1ULL)];
        if (outCpu) *outCpu = ov->_bo.cpuPtr;
        return ov->_bo.iova;
    };
    if (a830ProfEnabled()) gA830Prof.scratchLockCalls.fetch_add(1ULL, std::memory_order_relaxed);

    for (;;) {
        uint64_t waitFence = 0ULL;
        bool spill = false;
        uint64_t tryGrowTo = 0ULL;
        {
            std::lock_guard<std::mutex> g(_arenaLock);
            const uint32_t curCap = static_cast<uint32_t>(_scratchBo.sizeBytes);
            const uint32_t curSliceBytes = curCap / kScratchSlices;
            if (aligned > curSliceBytes) {
                _scratchArenaPressure++;
                spill = true;
            } else {
                uint32_t cur = _scratchCursor;
                if (cur >= curCap) cur = 0u;
                const uint32_t curSlice = cur / curSliceBytes;
                const uint32_t sliceEnd = (curSlice + 1u) * curSliceBytes;
                uint32_t allocOff = cur;
                uint32_t targetSlice = curSlice;
                if (cur + aligned > sliceEnd) {
                    targetSlice = (curSlice + 1u) % kScratchSlices;
                    allocOff = targetSlice * curSliceBytes;
                }
                const bool enteringFreshSlice = (allocOff == targetSlice * curSliceBytes);
                if (enteringFreshSlice && _scratchArenaPressure >= 2u && !_scratchArenaGrowing &&
                    _scratchBo.sizeBytes < _scratchArenaMaxBytes) {
                    uint32_t actSum = 0u;
                    for (uint32_t si = 0u; si < kScratchSlices; ++si) actSum += _scratchSliceActive[si];
                    if (actSum == 0u) {
                        _scratchArenaGrowing = YES;
                        tryGrowTo = _scratchBo.sizeBytes * 2ULL;
                        if (tryGrowTo > _scratchArenaMaxBytes) tryGrowTo = _scratchArenaMaxBytes;
                    }
                }
                if (tryGrowTo == 0ULL) {
                    if (enteringFreshSlice) {
                        if (_scratchSliceActive[targetSlice] > 0u) {
                            _scratchArenaPressure++;
                            spill = true;
                        } else {
                            const uint64_t fence = _scratchSliceFence[targetSlice];
                            const uint64_t done = _stat ? __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE) : 0ULL;
                            if (fence > 0ULL && done < fence) {
                                _scratchArenaPressure++;
                                waitFence = fence;
                            }
                        }
                    }
                    if (!spill && waitFence == 0ULL) {
                        _scratchCursor = allocOff + aligned;
                        if (cb != nil) {
                            if ((cb->_scratchSliceMask & (1u << targetSlice)) == 0u) {
                                cb->_scratchSliceMask |= static_cast<uint8_t>(1u << targetSlice);
                                _scratchSliceActive[targetSlice]++;
                            }
                        } else {
                            const uint64_t f = _lastSubmittedFence.load(std::memory_order_acquire) + 1ULL;
                            if (f > _scratchSliceFence[targetSlice]) _scratchSliceFence[targetSlice] = f;
                        }
                        void *ptr = reinterpret_cast<uint8_t *>(_scratchBo.cpuPtr) + allocOff;
                        if (zeroInit) std::memset(ptr, 0, aligned);
                        if (outCpu) *outCpu = ptr;
                        return _scratchBo.iova + allocOff;
                    }
                }
            }
        }
        if (tryGrowTo > 0ULL) {
            A830BoAllocation newBo{};
            const bool ok = a830AllocBo(_conn, _ctxHandle, tryGrowTo, A830_BO_CPU_MAP, newBo);
            A830BoAllocation oldBo{};
            uint64_t retireFence = 0ULL;
            {
                std::lock_guard<std::mutex> g(_arenaLock);
                _scratchArenaGrowing = NO;
                uint32_t actSum = 0u;
                for (uint32_t si = 0u; si < kScratchSlices; ++si) actSum += _scratchSliceActive[si];
                if (ok && actSum == 0u && newBo.sizeBytes > _scratchBo.sizeBytes) {
                    oldBo = _scratchBo;
                    for (uint32_t si = 0u; si < kScratchSlices; ++si) {
                        if (_scratchSliceFence[si] > retireFence) retireFence = _scratchSliceFence[si];
                        _scratchSliceFence[si] = 0ULL;
                    }
                    _scratchBo = newBo;
                    newBo = A830BoAllocation{};
                    _scratchCursor = 0u;
                    _scratchArenaPressure = 0u;
                } else {
                    _scratchArenaPressure = 0u;
                }
            }
            if (newBo.handle != 0ULL) a830FreeBo(_conn, _ctxHandle, newBo);
            if (oldBo.handle != 0ULL) {
                if (retireFence == 0ULL) retireFence = _lastSubmittedFence.load(std::memory_order_acquire);
                if (retireFence == 0ULL) {
                    a830FreeBo(_conn, _ctxHandle, oldBo);
                } else {
                    A830RetiredBoHolder *h = [A830RetiredBoHolder new];
                    h->_conn = _conn; h->_ctxHandle = _ctxHandle; h->_bo = oldBo;
                    [self retainResources:@[h] untilFence:retireFence];
                }
            }
            continue;
        }
        if (spill) return spillScratch();
        if (waitFence > 0ULL) {
            const uint64_t wt0 = a830ProfEnabled() ? nowNs() : 0ULL;
            [self waitForFenceSeq:waitFence scheduledOnly:NO];
            if (wt0) {
                gA830Prof.sliceWaitCalls.fetch_add(1ULL, std::memory_order_relaxed);
                gA830Prof.sliceWaitNs.fetch_add(nowNs() - wt0, std::memory_order_relaxed);
            }
        }
    }
}

- (uint64_t)stageInlineBytes:(const void *)bytes length:(NSUInteger)length {
    return [self stageInlineBytes:bytes length:length forCmdBuf:nil];
}

- (uint64_t)stageInlineBytes:(const void *)bytes length:(NSUInteger)length forCmdBuf:(A830DirectMetalCommandBuffer *)cb {
    if (_sharedTarget) return [_sharedTarget stageInlineBytes:bytes length:length forCmdBuf:cb];
    if (!bytes || length == 0 || !_scratchBo.cpuPtr) return 0ULL;
    void *dst = nullptr;
    const uint64_t iova = [self allocScratchSlab:static_cast<uint32_t>(length) outCpuPtr:&dst zeroInit:NO forCmdBuf:cb];
    if (!iova || !dst) return 0ULL;
    std::memcpy(dst, bytes, length);
    return iova;
}

- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags {
    return [self submitIb1:ib1Iova dwords:ib1Dwords ib2Iova:ib2Iova ib2Dwords:ib2Dwords
                     flags:flags targetSurface:0u waitSurface:0u];
}

- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags
                           targetSurface:(uint32_t)targetSurfId
                             waitSurface:(uint32_t)waitSurfId {
    A830SlotSurfaces surfs{};
    if (targetSurfId != 0u) {
        surfs.write_sids[0] = targetSurfId;
        surfs.write_count   = 1u;
    }
    if (waitSurfId != 0u && waitSurfId != targetSurfId) {
        surfs.wait_sids[0] = waitSurfId;
        surfs.wait_count   = 1u;
    }
    return [self submitIb1:ib1Iova dwords:ib1Dwords ib2Iova:ib2Iova ib2Dwords:ib2Dwords
                     flags:flags surfaces:&surfs];
}

- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags
                                surfaces:(const A830SlotSurfaces *)surfs {
    if (_sharedTarget) {
        return [_sharedTarget submitIb1:ib1Iova dwords:ib1Dwords ib2Iova:ib2Iova ib2Dwords:ib2Dwords
                                  flags:flags surfaces:surfs];
    }
    a830::runtime::CommitResult res{};
    if (!_ring || !_stat || ib1Dwords == 0u) return res;

    A830SlotSurfaces localSurfs{};
    if (surfs) localSurfs = *surfs;
    const uint32_t firstWrite = (localSurfs.write_count > 0u) ? localSurfs.write_sids[0] : 0u;
    const uint32_t firstWait  = (localSurfs.wait_count > 0u) ? localSurfs.wait_sids[0] : 0u;

    std::lock_guard<std::mutex> g(_arenaLock);
    const uint64_t fence = _nextFence.fetch_add(1ULL, std::memory_order_relaxed);
    A830SubmitSlot slot{};
    slot.ib1_iova          = ib1Iova;
    slot.ib1_dwords        = ib1Dwords;
    slot.flags             = flags | ((localSurfs.wait_count > 0u) ? A830_SUBMIT_HAS_WAIT_SURFACE : 0u);
    slot.fence_seq         = fence;
    slot.ib2_iova          = ib2Iova;
    slot.ib2_dwords        = ib2Dwords;
    slot.target_surface_id = static_cast<uint64_t>(firstWrite);
    slot.wait_surface_id   = firstWait;
    slot.submit_ts_ns      = nowNs();

    // Async SurfaceFence: publish ALL target IOSurface write fences into the 16-entry
    // shared table BEFORE ring push so MiniIOSurfaceDrawn() and cross-slot hazard checks
    // observe every written surface immediately with ZERO syscalls!
    const uint32_t wn = (localSurfs.write_count <= A830_SLOT_MAX_WRITE_SURFS)
                            ? localSurfs.write_count : A830_SLOT_MAX_WRITE_SURFS;
    for (uint32_t wi = 0u; wi < wn; ++wi) {
        if (localSurfs.write_sids[wi] != 0u) {
            a830_ring_publish_pending_surface(_ring, localSurfs.write_sids[wi], fence);
        }
    }

    // Lock-free SPSC ring push (with per-slot multi-surface sidecar)
    while (!a830_ring_push_ex(_ring, &slot, &localSurfs)) {
        sched_yield();
    }
    _lastSubmittedFence.store(fence, std::memory_order_release);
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
    if (_sharedTarget) {
        [_sharedTarget waitForFenceSeq:fenceSeq scheduledOnly:scheduledOnly];
        return;
    }
    if (fenceSeq == 0ULL || !_stat || !_hwTs) return;
    const uint64_t startNs = nowNs();
    uint64_t lastWakeNs = 0ULL;
    uint32_t spins = 0u;
    while (true) {
        const uint64_t done = __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE);
        if (done >= fenceSeq) break;
        if (scheduledOnly) {
            const uint64_t sched = __atomic_load_n(&_stat->scheduled_fence, __ATOMIC_ACQUIRE);
            if (sched >= fenceSeq) break;
        }
        const uint64_t now = nowNs();
        if ((now - startNs) > 5000000000ULL) break; // 5s safety cap
        // If KMD feeder entered its 50ms sleep window after 5ms of ring-empty while
        // GPU work is still retiring, ring the doorbell once so it wakes immediately
        // and retires done_fence within microseconds (zero 50ms stalls!).
        if (__atomic_load_n(&_stat->kmd_state, __ATOMIC_ACQUIRE) == A830_KMD_SLEEPING &&
            (now - lastWakeNs) >= 250000ULL) {
            auto &io = a830::iokit::api();
            A830DoorbellReq dreq{};
            dreq.ctx_handle       = _ctxHandle;
            dreq.target_write_idx = __atomic_load_n(&_ring->hdr.write_idx, __ATOMIC_RELAXED);
            if (io.loaded()) io.callStruct(_conn, A830_METHOD_RING_DOORBELL, &dreq, sizeof(dreq), nullptr, nullptr);
            _totalDoorbells.fetch_add(1ULL, std::memory_order_relaxed);
            lastWakeNs = now;
        }
        if (++spins > 256u) {
            sched_yield();
        }
    }
    if (a830ProfEnabled()) {
        gA830Prof.waitFenceNs.fetch_add(nowNs() - startNs, std::memory_order_relaxed);
        gA830Prof.waitFenceCalls.fetch_add(1ULL, std::memory_order_relaxed);
    }
}

@end

@implementation A830DirectMetalCommandBuffer

+ (void)initialize {
    if (self == [A830DirectMetalCommandBuffer class]) {
        attachProtocolIfPresent(self, "MTLCommandBuffer");
        attachProtocolIfPresent(self, "MTLCommandBufferSPI");
    }
}

- (instancetype)initWithA830Queue:(A830DirectMetalCommandQueue *)queue
               retainedReferences:(BOOL)retained {
    self = [super initWithQueue:reinterpret_cast<id<MTLCommandQueue>>(queue)
             retainedReferences:retained
           synchronousDebugMode:NO];
    if (!self) return nil;
    _queue              = queue;
    [queue borrowBatch:_batch retVec:_retainedPtrs];
    _batch.reset(1ULL, 1ULL, true);
    _retainedPtrs.clear();
    _cbLock                 = OS_UNFAIR_LOCK_INIT;
    _status                 = MTLCommandBufferStatusNotEnqueued;
    _writeIOSurfaceCount    = 0u;
    _readIOSurfaceCount     = 0u;
    _readIOSurfaceOverflow  = NO;
    _writeScanoutUbwc5      = NO;
    _writeScanoutLinear     = NO;
    _scratchSliceMask       = 0u;
    _ibSliceMask        = 0u;
    _localScratchIova   = 0ULL;
    _localScratchCpu    = nullptr;
    _localScratchRem    = 0u;
    _cpuWritebackBackings = nil;
    _retainedReferences = retained;
    _owesSlot.store(true, std::memory_order_release);
    _schedDispatched.store(false, std::memory_order_relaxed);
    _schedFinished.store(false, std::memory_order_relaxed);
    _compDispatched.store(false, std::memory_order_relaxed);
    _compFinished.store(false, std::memory_order_relaxed);
    _presentDrawables   = nil;
    _scheduledHandlers  = nil;
    _completedHandlers  = nil;
    _dirtyRtCount       = 0u;
    _dirtyRtOverflow    = false;
    _dirtyRtHasDepth    = false;
    std::memset(_retFilter, 0, sizeof(_retFilter));
    return self;
}

- (void)a830ReturnQueueSlot {
    if (!_owesSlot.exchange(false, std::memory_order_acq_rel)) return;
    a830ClearSemaphoreDebt(self);
    dispatch_semaphore_t sem = a830QueueSemaphore(_queue);
    if (sem) dispatch_semaphore_signal(sem);
}

- (void)dealloc {
    if (!_retainedPtrs.empty()) {
        for (const void *p : _retainedPtrs) {
            if (p) CFRelease(p);
        }
        _retainedPtrs.clear();
    }
    if (_queue) {
        [_queue returnBatch:_batch retVec:_retainedPtrs];
    }
    if (_scratchSliceMask || _ibSliceMask) {
        [_queue finishCommandBufferSlices:self fence:0ULL];
    }
    [self a830ReturnQueueSlot];
}

- (id<MTLDevice>)device { return [_queue device]; }
- (id<MTLCommandQueue>)commandQueue { return reinterpret_cast<id<MTLCommandQueue>>(_queue); }
- (MTLCommandBufferStatus)status { return _status; }
- (NSError *)error { return _error; }
- (BOOL)retainedReferences { return _retainedReferences; }
- (CFTimeInterval)kernelStartTime { return static_cast<double>(_commitNs) * 1e-9; }
- (CFTimeInterval)kernelEndTime   { return static_cast<double>(_commitNs) * 1e-9; }
- (CFTimeInterval)GPUStartTime    { return static_cast<double>(_commitNs) * 1e-9; }
- (CFTimeInterval)GPUEndTime      { return static_cast<double>(_completeNs ? _completeNs : _commitNs) * 1e-9; }
- (void)setResponsibleTaskIDs:(const unsigned int *)taskIDs count:(unsigned int)count { (void)taskIDs; (void)count; }
- (void)setProtectionOptions:(NSUInteger)options { _protectionOptions = options; }
- (NSUInteger)protectionOptions { return _protectionOptions; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}

static inline void a830RetainResourceFast(A830DirectMetalCommandBuffer *cb, id res) {
    if (!res || !cb) return;
    const uint64_t rt0 = a830ProfEnabled() ? nowNs() : 0ULL;
    const void *p = (__bridge const void *)res;
    const uintptr_t h = (reinterpret_cast<uintptr_t>(p) >> 4) ^ (reinterpret_cast<uintptr_t>(p) >> 13);
    const uint32_t s0 = static_cast<uint32_t>(h & 63u);
    const uint32_t s1 = (s0 + 1u) & 63u;
    if (cb->_retFilter[s0] == p || cb->_retFilter[s1] == p) {
        if (rt0) {
            gA830Prof.retainCalls.fetch_add(1ULL, std::memory_order_relaxed);
            gA830Prof.retainNs.fetch_add(nowNs() - rt0, std::memory_order_relaxed);
        }
        return;
    }
    if (cb->_retFilter[s0] == nullptr) cb->_retFilter[s0] = p;
    else cb->_retFilter[s1] = p;
    cb->_retainedPtrs.push_back(CFRetain((__bridge CFTypeRef)res));
    if (rt0) {
        gA830Prof.retainCalls.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.retainNs.fetch_add(nowNs() - rt0, std::memory_order_relaxed);
    }
}

static inline uint64_t a830AllocCmdBufScratch(A830DirectMetalCommandBuffer *cb,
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

- (void)retainResourceIfNeeded:(id)res {
    a830RetainResourceFast(self, res);
}

- (void)markDirtyRtIova:(uint64_t)iova isDepth:(BOOL)isDepth {
    if (iova == 0ULL) return;
    if (isDepth) _dirtyRtHasDepth = true;
    for (uint32_t i = 0u; i < _dirtyRtCount; ++i) {
        if (_dirtyRtIovas[i] == iova) return;
    }
    if (_dirtyRtCount < 16u) {
        _dirtyRtIovas[_dirtyRtCount++] = iova;
    } else {
        _dirtyRtOverflow = true;
    }
}

- (BOOL)isDirtyRtIova:(uint64_t)iova {
    if (iova == 0ULL || (_dirtyRtCount == 0u && !_dirtyRtOverflow)) return NO;
    if (_dirtyRtOverflow) return YES;
    for (uint32_t i = 0u; i < _dirtyRtCount; ++i) {
        if (_dirtyRtIovas[i] == iova) return YES;
    }
    return NO;
}

- (void)clearDirtyRts {
    _dirtyRtCount = 0u;
    _dirtyRtOverflow = false;
    _dirtyRtHasDepth = false;
}

- (void)flushPendingBatch {
    if (!_batch.empty()) {
        a830EmitPm4BatchToCommandBuffer(_batch, self);
        _batch.reset(1ULL, 1ULL, true);
    }
    [self clearDirtyRts];
}

- (void)appendIb:(const A830RecordedIb &)ib {
    _ibs.push_back(ib);
}

- (void)noteWriteIOSurface:(IOSurfaceRef)surf {
    [self noteWriteIOSurface:surf isScanoutUbwc5:NO isUbwc5Now:NO];
}

- (void)noteWriteIOSurface:(IOSurfaceRef)surf isScanoutUbwc5:(BOOL)isScanout isUbwc5Now:(BOOL)isUbwc5Now {
    if (!surf) return;
    const uint32_t sid = IOSurfaceGetID(surf);
    if (sid == 0u) return;
    if (isScanout) {
        if (isUbwc5Now) _writeScanoutUbwc5  = YES;
        else            _writeScanoutLinear = YES;
    }
    for (uint8_t i = 0u; i < _writeIOSurfaceCount; ++i) {
        if (_writeIOSurfaces[i] == sid) return;
    }
    if (_writeIOSurfaceCount < A830_SLOT_MAX_WRITE_SURFS) {
        _writeIOSurfaces[_writeIOSurfaceCount++] = sid;
    } else {
        // Always keep the last written surface (e.g. primary swapchain) tracked.
        _writeIOSurfaces[A830_SLOT_MAX_WRITE_SURFS - 1u] = sid;
    }
}

- (void)noteReadIOSurface:(IOSurfaceRef)surf {
    if (!surf) return;
    const uint32_t sid = IOSurfaceGetID(surf);
    if (sid == 0u) return;
    for (uint8_t i = 0u; i < _writeIOSurfaceCount; ++i) {
        if (_writeIOSurfaces[i] == sid) return;
    }
    for (uint8_t i = 0u; i < _readIOSurfaceCount; ++i) {
        if (_readIOSurfaces[i] == sid) return;
    }
    if (_readIOSurfaceCount < A830_SLOT_MAX_WAIT_SURFS) {
        _readIOSurfaces[_readIOSurfaceCount++] = sid;
    } else {
        _readIOSurfaceOverflow = YES;
    }
}

- (void)noteBackingCpuWriteback:(A830TextureBacking *)backing {
    if (!backing || ![backing needsCpuSync]) return;
    {
        std::lock_guard<std::mutex> g(backing->_syncLock);
        backing->_gpuDirty = YES;
    }
    if (!_cpuWritebackBackings) _cpuWritebackBackings = [NSMutableArray array];
    if (![_cpuWritebackBackings containsObject:backing]) [_cpuWritebackBackings addObject:backing];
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
    const uint64_t rp0 = a830ProfEnabled() ? nowNs() : 0ULL;
    if (a830DebugQcEnabled()) {
        MTLRenderPassColorAttachmentDescriptor *c0 = desc.colorAttachments[0];
        fprintf(stderr, "[A830Dbg] newRenderEnc c0=%p(%lux%lu fmt=%lu load=%lu store=%lu) d=%p s=%p\n",
                (__bridge void *)c0.texture,
                c0.texture ? (unsigned long)c0.texture.width : 0UL,
                c0.texture ? (unsigned long)c0.texture.height : 0UL,
                c0.texture ? (unsigned long)c0.texture.pixelFormat : 0UL,
                (unsigned long)c0.loadAction, (unsigned long)c0.storeAction,
                (__bridge void *)desc.depthAttachment.texture,
                (__bridge void *)desc.stencilAttachment.texture);
    }
    id<MTLRenderCommandEncoder> enc = reinterpret_cast<id<MTLRenderCommandEncoder>>([[A830DirectMetalRenderEncoder alloc] initWithA830CommandBuffer:self descriptor:desc]);
    if (rp0) {
        gA830Prof.rpCount.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.rpInitNs.fetch_add(nowNs() - rp0, std::memory_order_relaxed);
    }
    return enc;
}

- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc { (void)desc; return nil; }
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder { return nil; }
- (id)accelerationStructureCommandEncoder { return nil; }

- (void)presentDrawable:(id<MTLDrawable>)drawable {
    if (!drawable) return;
    if (!_presentDrawables) _presentDrawables = [NSMutableArray array];
    [_presentDrawables addObject:drawable];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime {
    (void)presentationTime;
    [self presentDrawable:drawable];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {
    (void)duration;
    [self presentDrawable:drawable];
}

- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    if ([event isKindOfClass:[A830DirectMetalSharedEvent class]]) {
        _pendingSignals.push_back(A830PendingEventSignal{ reinterpret_cast<A830DirectMetalSharedEvent *>(event), value });
        [self retainResourceIfNeeded:event];
    }
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    if ([event isKindOfClass:[A830DirectMetalSharedEvent class]]) {
        _pendingWaits.push_back(A830PendingEventSignal{ reinterpret_cast<A830DirectMetalSharedEvent *>(event), value });
        [self retainResourceIfNeeded:event];
    }
}

static thread_local const void *sA830DeliveringCb = nullptr;

- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    MTLCommandBufferHandler copied = [block copy];
    bool alreadyScheduled = false;
    os_unfair_lock_lock(&_cbLock);
    if (_status >= MTLCommandBufferStatusScheduled) {
        alreadyScheduled = true;
    } else {
        if (!_scheduledHandlers) _scheduledHandlers = [NSMutableArray array];
        [_scheduledHandlers addObject:copied];
    }
    os_unfair_lock_unlock(&_cbLock);
    if (alreadyScheduled) {
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(_queue->_handlerQueue, ^{
            const void *prev = sA830DeliveringCb;
            sA830DeliveringCb = (__bridge const void *)strongSelf;
            copied(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            sA830DeliveringCb = prev;
        });
    }
}

- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    MTLCommandBufferHandler copied = [block copy];
    bool alreadyCompleted = false;
    os_unfair_lock_lock(&_cbLock);
    if (_status >= MTLCommandBufferStatusCompleted) {
        alreadyCompleted = true;
    } else {
        if (!_completedHandlers) _completedHandlers = [NSMutableArray array];
        [_completedHandlers addObject:copied];
    }
    os_unfair_lock_unlock(&_cbLock);
    if (alreadyCompleted) {
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(_queue->_handlerQueue, ^{
            const void *prev = sA830DeliveringCb;
            sA830DeliveringCb = (__bridge const void *)strongSelf;
            copied(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            sA830DeliveringCb = prev;
        });
    }
}

- (void)enqueue {
    os_unfair_lock_lock(&_cbLock);
    if (_status == MTLCommandBufferStatusNotEnqueued) {
        _status = MTLCommandBufferStatusEnqueued;
    }
    os_unfair_lock_unlock(&_cbLock);
}

- (void)commit {
    os_unfair_lock_lock(&_cbLock);
    if (_status >= MTLCommandBufferStatusCommitted) {
        os_unfair_lock_unlock(&_cbLock);
        return;
    }
    _status = MTLCommandBufferStatusCommitted;
    os_unfair_lock_unlock(&_cbLock);

    // Wait on any deferred MTLSharedEvent waits before pushing GPU work
    if (!_pendingWaits.empty()) {
        const uint64_t waitStart = nowNs();
        for (const auto &w : _pendingWaits) {
            while (w.event && w.event->_signaledValue.load(std::memory_order_acquire) < w.value) {
                if ((nowNs() - waitStart) > 2000000000ULL) break;
                sched_yield();
            }
        }
        if (a830ProfEnabled()) {
            gA830Prof.pendWaitCalls.fetch_add(1ULL, std::memory_order_relaxed);
            gA830Prof.pendWaitNs.fetch_add(nowNs() - waitStart, std::memory_order_relaxed);
        }
        _pendingWaits.clear();
    }

    const uint64_t reap0 = a830ProfEnabled() ? nowNs() : 0ULL;
    [_queue reapRetiredResources];
    if (reap0) gA830Prof.reapNs.fetch_add(nowNs() - reap0, std::memory_order_relaxed);
    // Emit all coalesced render & blit passes in this command buffer into a single IB1
    // (1 HWSCHED submission per CB instead of 1 per pass -> sub-20us scheduled_fence!).
    [self flushPendingBatch];
    _commitNs = nowNs();

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint64_t lastFence = 0ULL;
    const size_t ibCount = _ibs.size();
    if (a830ProfEnabled()) {
        gA830Prof.ibsSubmitted.fetch_add(static_cast<uint64_t>(ibCount), std::memory_order_relaxed);
    }
    for (size_t idx = 0; idx < ibCount; ++idx) {
        const auto &ib = _ibs[idx];
        A830SlotSurfaces surfs{};
        uint32_t sFlags = ib.flags;
        if (idx == 0u) {
            surfs.wait_count = _readIOSurfaceCount;
            for (uint8_t k = 0u; k < _readIOSurfaceCount; ++k) {
                surfs.wait_sids[k] = _readIOSurfaces[k];
            }
            if (_readIOSurfaceOverflow) {
                sFlags |= A830_SUBMIT_WAIT_ALL_READS;
            }
        }
        if (idx + 1u == ibCount) {
            surfs.write_count = _writeIOSurfaceCount;
            for (uint8_t k = 0u; k < _writeIOSurfaceCount; ++k) {
                surfs.write_sids[k] = _writeIOSurfaces[k];
            }
            if (_writeScanoutLinear) {
                sFlags |= A830_SUBMIT_LINEAR_SCANOUT;
            } else if (_writeScanoutUbwc5) {
                sFlags |= A830_SUBMIT_UBWC5_SCANOUT;
            }
        }
        auto res = [_queue submitIb1:ib.ib1Iova dwords:ib.ib1Dwords
                             ib2Iova:ib.ib2Iova ib2Dwords:ib.ib2Dwords
                               flags:sFlags surfaces:&surfs];
        if (res.ok) lastFence = res.fenceSeq;
    }
    if (lastFence == 0ULL) {
        lastFence = [_queue lastSubmittedFence];
    }
    _submittedFence = lastFence;

    // Stamp exact submitted fence onto every scratch/IB ring slice touched by this CB
    // and release our uncommitted active hold so the ring can advance safely!
    [_queue finishCommandBufferSlices:self fence:lastFence];

    // Keep all referenced BOs/textures alive in EpochReclaimPool until GPU retires `lastFence`
    // even for fire-and-forget async commits with no completion handler (zero NSArray copy!).
    if (ibCount > 0 && lastFence > 0ULL && !_retainedPtrs.empty()) {
        const uint64_t rc0 = a830ProfEnabled() ? nowNs() : 0ULL;
        [_queue deferRetainedPtrs:_retainedPtrs untilFence:lastFence];
        if (rc0) gA830Prof.retainNs.fetch_add(nowNs() - rc0, std::memory_order_relaxed);
    }

    // Return the _MTLCommandQueue semaphore slot immediately after ring push
    // so long-running processes never stall after 64 command buffers.
    [self a830ReturnQueueSlot];

    // Phase 8: True zero-wait async -commit! `submitIb1:` has already published
    // `(_writeIOSurfaceID, lastFence)` atomically into shared CL0 `pending_surf[4]`,
    // which `MiniIOSurfaceDrawn()` and `isCrossSlotHazard()` observe lock-free without
    // stalling backboardd's CPU thread behind cross-slot waits or DCVS transitions.
    // (`A830_SYNC_COMMIT_SURFACE=1` restores Phase 7 synchronous wait for debugging.)
    if (a830SyncCommitSurface() && _writeIOSurfaceCount > 0u && lastFence > 0ULL) {
        [_queue waitForFenceSeq:lastFence scheduledOnly:YES];
    }

    // Apple Metal async completion contract (matches AnnibaleMetal):
    //   1. `scheduledHandlers` are dispatched immediately onto `_handlerQueue` (the caller's
    //      `setCompletionQueue:` if set), NEVER blocking `_handlerQueue` on GPU EOP!
    //   2. GPU EOP waiting runs EXCLUSIVELY on our private `_fenceWaitQueue`, which then
    //      dispatches `completedHandlers` onto the same serial `_handlerQueue` so scheduled
    //      handlers strictly precede completed handlers without ever stalling QuartzCore!
    NSArray<MTLCommandBufferHandler> *schedCopy = nil;
    bool needsComplete = false;
    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusScheduled) {
        _status = MTLCommandBufferStatusScheduled;
    }
    if (_scheduledHandlers.count > 0) {
        schedCopy = [_scheduledHandlers copy];
        [_scheduledHandlers removeAllObjects];
        _schedDispatched.store(true, std::memory_order_release);
    } else {
        _schedFinished.store(true, std::memory_order_release);
    }
    needsComplete = (_completedHandlers.count > 0 ||
                     _presentDrawables.count > 0 || !_pendingSignals.empty() ||
                     (_cpuWritebackBackings && _cpuWritebackBackings.count > 0));
    if (needsComplete) {
        _compDispatched.store(true, std::memory_order_release);
    }
    os_unfair_lock_unlock(&_cbLock);

    dispatch_queue_t handlerQ = _queue->_handlerQueue;
    if (schedCopy && schedCopy.count > 0) {
        if (a830ProfEnabled()) gA830Prof.hasSchedCb.fetch_add(1ULL, std::memory_order_relaxed);
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(handlerQ, ^{
            const void *prev = sA830DeliveringCb;
            sA830DeliveringCb = (__bridge const void *)strongSelf;
            for (MTLCommandBufferHandler h in schedCopy) {
                h(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            }
            sA830DeliveringCb = prev;
            strongSelf->_schedFinished.store(true, std::memory_order_release);
        });
    }
    if (needsComplete) {
        if (a830ProfEnabled()) gA830Prof.hasCompCb.fetch_add(1ULL, std::memory_order_relaxed);
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(_queue->_fenceWaitQueue, ^{
            [strongSelf a830FinishOnFenceThread:handlerQ];
        });
    }
    if (a830ProfEnabled()) {
        gA830Prof.commitNs.fetch_add(nowNs() - _commitNs, std::memory_order_relaxed);
        const uint64_t n = gA830Prof.commits.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
        if ((n & 63ULL) == 0ULL) {
            a830ProfDumpAndReset("bb64");
        }
    }
}

- (void)commitWithDeadline:(NSUInteger)deadline { (void)deadline; [self commit]; }
- (void)commitAndHold { [self commit]; }
- (void)commitWithOptions:(NSDictionary *)options { (void)options; [self commit]; }
- (void)addPurgedResource:(id<MTLResource>)resource { (void)resource; }
- (void)addPurgedHeap:(id<MTLHeap>)heap { (void)heap; }

- (void)a830FinishOnFenceThread:(dispatch_queue_t)handlerQ {
    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusCommitted || _status >= MTLCommandBufferStatusCompleted) {
        os_unfair_lock_unlock(&_cbLock);
        _compFinished.store(true, std::memory_order_release);
        return;
    }
    const uint64_t fence = _submittedFence;
    os_unfair_lock_unlock(&_cbLock);

    if (fence > 0ULL) {
        const uint64_t wt0 = a830ProfEnabled() ? nowNs() : 0ULL;
        [_queue waitForFenceSeq:fence scheduledOnly:NO];
        if (wt0) {
            gA830Prof.directWaitCompCalls.fetch_add(1ULL, std::memory_order_relaxed);
            gA830Prof.directWaitCompNs.fetch_add(nowNs() - wt0, std::memory_order_relaxed);
        }
    }

    NSArray<MTLCommandBufferHandler> *compCopy    = nil;
    NSArray<id<MTLDrawable>> *drawablesCopy       = nil;
    NSArray<A830TextureBacking *> *writebackCopy  = nil;
    std::vector<A830PendingEventSignal> sigsCopy;

    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusCompleted) {
        _completeNs = nowNs();
        _status = MTLCommandBufferStatusCompleted;
        sigsCopy.swap(_pendingSignals);
        if (_cpuWritebackBackings && _cpuWritebackBackings.count > 0) {
            writebackCopy = [_cpuWritebackBackings copy];
            [_cpuWritebackBackings removeAllObjects];
        }
        if (_presentDrawables.count > 0) {
            drawablesCopy = [_presentDrawables copy];
            [_presentDrawables removeAllObjects];
        }
        if (_completedHandlers.count > 0) {
            compCopy = [_completedHandlers copy];
            [_completedHandlers removeAllObjects];
        }
    }
    os_unfair_lock_unlock(&_cbLock);

    for (A830TextureBacking *bk in writebackCopy) {
        [bk syncToIOSurface];
    }
    for (auto &sig : sigsCopy) {
        if (sig.event) [sig.event setSignaledValue:sig.value];
    }
    for (id<MTLDrawable> d in drawablesCopy) {
        [d present];
    }
    const uint64_t reap0 = a830ProfEnabled() ? nowNs() : 0ULL;
    [_queue reapRetiredResources];
    if (reap0) gA830Prof.reapNs.fetch_add(nowNs() - reap0, std::memory_order_relaxed);

    if (compCopy && compCopy.count > 0) {
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(handlerQ, ^{
            const void *prev = sA830DeliveringCb;
            sA830DeliveringCb = (__bridge const void *)strongSelf;
            for (MTLCommandBufferHandler h in compCopy) {
                h(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            }
            sA830DeliveringCb = prev;
            strongSelf->_compFinished.store(true, std::memory_order_release);
        });
    } else {
        _compFinished.store(true, std::memory_order_release);
    }
}

- (void)waitUntilScheduled {
    if (sA830DeliveringCb == (__bridge const void *)self) return;
    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusCommitted) {
        os_unfair_lock_unlock(&_cbLock);
        return;
    }
    const uint64_t fence = _submittedFence;
    os_unfair_lock_unlock(&_cbLock);

    if (fence > 0ULL) {
        const uint64_t wt0 = a830ProfEnabled() ? nowNs() : 0ULL;
        [_queue waitForFenceSeq:fence scheduledOnly:YES];
        if (wt0) {
            gA830Prof.directWaitSchedCalls.fetch_add(1ULL, std::memory_order_relaxed);
            gA830Prof.directWaitSchedNs.fetch_add(nowNs() - wt0, std::memory_order_relaxed);
        }
    }
    if (_schedDispatched.load(std::memory_order_acquire)) {
        while (!_schedFinished.load(std::memory_order_acquire)) {
            sched_yield();
        }
    }
}

- (void)waitUntilCompleted {
    if (sA830DeliveringCb == (__bridge const void *)self) return;
    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusCommitted) {
        os_unfair_lock_unlock(&_cbLock);
        return;
    }
    const bool alreadyDone = (_status >= MTLCommandBufferStatusCompleted);
    const uint64_t fence = _submittedFence;
    os_unfair_lock_unlock(&_cbLock);

    if (alreadyDone) {
        if (_compDispatched.load(std::memory_order_acquire)) {
            while (!_compFinished.load(std::memory_order_acquire)) {
                sched_yield();
            }
        }
        return;
    }

    if (fence > 0ULL) {
        const uint64_t wt0 = a830ProfEnabled() ? nowNs() : 0ULL;
        [_queue waitForFenceSeq:fence scheduledOnly:NO];
        if (wt0) {
            gA830Prof.directWaitCompCalls.fetch_add(1ULL, std::memory_order_relaxed);
            gA830Prof.directWaitCompNs.fetch_add(nowNs() - wt0, std::memory_order_relaxed);
        }
    }
    if (_compDispatched.load(std::memory_order_acquire)) {
        while (!_compFinished.load(std::memory_order_acquire)) {
            sched_yield();
        }
        return;
    }
    // Synchronous commit with no async completion handlers dispatched: finalize inline.
    [self a830FinishOnFenceThread:_queue->_handlerQueue];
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
    [_cmdBuf flushPendingBatch];
    _ibSlice = [cmdBuf->_queue allocIbSlice:8192u forCmdBuf:cmdBuf];
    _writer.reset(_ibSlice.cpuPtr, _ibSlice.capacityDwords);
    std::memset(_bufferBaseIovas, 0, sizeof(_bufferBaseIovas));
    std::memset(_bufferBaseSizes, 0, sizeof(_bufferBaseSizes));
    std::memset(_bufferBaseCpu, 0, sizeof(_bufferBaseCpu));
    std::memset(_bufferIovas, 0, sizeof(_bufferIovas));
    std::memset(_bufferSizes, 0, sizeof(_bufferSizes));
    std::memset(_bufferCpu, 0, sizeof(_bufferCpu));
    std::memset(_tgMemLengths, 0, sizeof(_tgMemLengths));
    _tgMemMask = 0u;
    _imageblockSize[0] = 0u;
    _imageblockSize[1] = 0u;
    _emittedSharedBytes = UINT32_MAX;
    for (int i = 0; i < 32; ++i) _csTextures[i] = nil;
    for (int i = 0; i < 16; ++i) _csSamplers[i] = nil;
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
    _emittedSharedBytes = UINT32_MAX;
    [_cmdBuf retainResourceIfNeeded:pso];
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended || index >= 32) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buffer);
    _bufferBaseIovas[index] = b ? [b a830Iova] : 0ULL;
    _bufferBaseSizes[index] = b ? b->_length : 0ULL;
    _bufferBaseCpu[index]   = b ? reinterpret_cast<const uint8_t *>([b contents]) : nullptr;
    _bufferIovas[index] = _bufferBaseIovas[index] ? (_bufferBaseIovas[index] + offset) : 0ULL;
    _bufferSizes[index] = (_bufferBaseSizes[index] > offset) ? (_bufferBaseSizes[index] - offset) : 0ULL;
    _bufferCpu[index]   = (_bufferBaseCpu[index] && _bufferBaseSizes[index] > offset) ? (_bufferBaseCpu[index] + offset) : nullptr;
    _boundBufMask |= (1u << index);
    [_cmdBuf retainResourceIfNeeded:b];
}

- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (_ended || index >= 32 || _bufferBaseIovas[index] == 0ULL) return;
    _bufferIovas[index] = _bufferBaseIovas[index] + offset;
    _bufferSizes[index] = (_bufferBaseSizes[index] > offset) ? (_bufferBaseSizes[index] - offset) : 0ULL;
    _bufferCpu[index]   = (_bufferBaseCpu[index] && _bufferBaseSizes[index] > offset) ? (_bufferBaseCpu[index] + offset) : nullptr;
}

- (void)setBuffers:(const id<MTLBuffer> *)buffers offsets:(const NSUInteger *)offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended || index >= 32 || !bytes || length == 0) return;
    const uint64_t iova = [_cmdBuf->_queue stageInlineBytes:bytes length:length forCmdBuf:_cmdBuf];
    _bufferBaseIovas[index] = iova;
    _bufferBaseSizes[index] = length;
    _bufferBaseCpu[index]   = nullptr;
    _bufferIovas[index] = iova;
    _bufferSizes[index] = length;
    _bufferCpu[index]   = nullptr;
    _boundBufMask |= (1u << index);
}

- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (_ended || index >= 32) return;
    A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(texture);
    _csTextures[index] = t;
    if (t) {
        if ((t->_usage & MTLTextureUsageShaderWrite) != 0 && [t->_backing isUbwc5]) {
            // SP compute image stores (stib) cannot maintain UBWC5 flag metadata;
            // degrade the backing to Linear via hardware A2D before binding.
            [t->_backing degradeUbwc5ToLinearOnCommandBuffer:_cmdBuf preservePixels:YES];
        }
        [t a830PrepareGpuReadOnCommandBuffer:_cmdBuf];
        if ((t->_usage & MTLTextureUsageShaderWrite) != 0) {
            [t a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
        }
    }
    [_cmdBuf retainResourceIfNeeded:texture];
}
- (void)setTextures:(const id<MTLTexture> *)textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setTexture:textures[i] atIndex:range.location + i];
    }
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (_ended || index >= 16) return;
    _csSamplers[index] = reinterpret_cast<A830DirectMetalSampler *>(sampler);
    [_cmdBuf retainResourceIfNeeded:sampler];
}
- (void)setSamplerStates:(const id<MTLSamplerState> *)samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setSamplerState:samplers[i] atIndex:range.location + i];
    }
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (_ended || index >= 32) return;
    _tgMemLengths[index] = static_cast<uint32_t>((length + 15u) & ~15u);
    if (length > 0) _tgMemMask |= (1u << index);
    else            _tgMemMask &= ~(1u << index);
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    if (_ended) return;
    _imageblockSize[0] = static_cast<uint32_t>(width);
    _imageblockSize[1] = static_cast<uint32_t>(height);
}
- (void)useResource:(id<MTLResource>)res usage:(MTLResourceUsage)usage { (void)res; (void)usage; }
- (void)useResources:(const id<MTLResource> *)res count:(NSUInteger)cnt usage:(MTLResourceUsage)usage { (void)res; (void)cnt; (void)usage; }

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    (void)scope;
    if (_ended) return;
    a830::gen8::emitA830ComputeFlush(_writer);
}

- (void)a830DispatchGroupsX:(uint32_t)gx Y:(uint32_t)gy Z:(uint32_t)gz
                     localX:(uint32_t)lx Y:(uint32_t)ly Z:(uint32_t)lz
                      lastX:(uint32_t)llx Y:(uint32_t)lly Z:(uint32_t)llz
               indirectIova:(uint64_t)indirectIova {
    if (_ended || !_pipeline || !_ibSlice.valid()) return;
    _cmdBuf->_hasGpuBufferWrites = YES;

    if (!_ctxInited) {
        a830::gen8::emitA830ComputeContextInit(_writer);
        _ctxInited = YES;
    } else if (_dispatchCount > 0u) {
        // Metal serial compute encoders guarantee implicit UCHE/cache ordering between dispatches
        // (critical for separable H->V blur kernels like D8F18H -> D8F18V).
        a830::gen8::emitA830ComputeFlush(_writer);
    }

    // Compute total SLM = static shared + dynamic setThreadgroupMemoryLength:atIndex: + imageblock
    uint32_t dynShared = 0u;
    uint32_t dynCount  = 0u;
    uint32_t dynOffsets[32]{};
    const uint32_t staticAligned = (_pipeline->_sharedBytes + 15u) & ~15u;
    for (uint32_t i = 0u; i < 32u; ++i) {
        if (_tgMemMask & (1u << i)) {
            dynOffsets[dynCount++] = staticAligned + dynShared;
            dynShared += _tgMemLengths[i];
        }
    }
    const uint32_t ibBase = (staticAligned + dynShared + 15u) & ~15u;
    const uint32_t ibW = _imageblockSize[0] ? _imageblockSize[0] : (lx ? lx : 16u);
    const uint32_t ibH = _imageblockSize[1] ? _imageblockSize[1] : (ly ? ly : 16u);
    const uint32_t ibDataSz = _pipeline->_imageblockDataSize;
    const uint32_t ibBytes = ibDataSz ? (((ibW * ibH * ibDataSz) + 15u) & ~15u) : 0u;
    const uint32_t effSharedBytes = std::min<uint32_t>(ibBase + ibBytes, 32768u);
    const bool needVaTable = (dynCount >= 2u || ibDataSz > 0u || _pipeline->_usesVaTable);

    if (!_pipeEmitted || effSharedBytes != _emittedSharedBytes) {
        if (_pipeline->_pm4Bo.iova != 0ULL && _pipeline->_pm4Dwords > 0u &&
            effSharedBytes == _pipeline->_hwDesc.sharedBytes) {
            _writer.emitIndirectBuffer(_pipeline->_pm4Bo.iova, _pipeline->_pm4Dwords);
        } else {
            a830::gen8::ComputePipelineHwDesc hw = _pipeline->_hwDesc;
            hw.sharedBytes = effSharedBytes;
            a830::gen8::emitA830ComputePipeline(_writer, hw);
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
        _emittedSharedBytes = effSharedBytes;
    }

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

    // Pack Adreno 830 Gen8 64B bindless descriptors for all active buffer/texture/sampler bindings!
    if (_pipeline->_usesBindless && (!_pipeline->_bindings.empty() || !_pipeline->_inlineSamplers.empty() || needVaTable)) {
        const uint32_t minSlots = 32u;
        const uint32_t numSlots = ((_pipeline->_maxDescSlot + 1u) < minSlots)
                                      ? minSlots
                                      : (((_pipeline->_maxDescSlot + 1u) + 3u) & ~3u);
        void *slabCpu = nullptr;
        const uint64_t slabIova = [_cmdBuf->_queue allocScratchSlab:(numSlots * 64u)
                                                          outCpuPtr:&slabCpu
                                                           zeroInit:YES
                                                          forCmdBuf:_cmdBuf];
        if (slabIova && slabCpu) {
            auto *slots = reinterpret_cast<uint32_t *>(slabCpu);
            for (const auto &b : _pipeline->_bindings) {
                if (b.desc_set != 0u || b.desc_slot >= numSlots) continue;
                uint32_t *dstDw = slots + b.desc_slot * 16u;
                if (b.kind == NM_AIR_BIND_BUFFER_CONSTANT && b.metal_index < 32u) {
                    uint64_t va = _bufferIovas[b.metal_index];
                    uint64_t sz = _bufferSizes[b.metal_index];
                    if (va) {
                        if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                        if ((va & 0xFULL) != 0ULL && _bufferCpu[b.metal_index] != nullptr) {
                            const uint64_t wantSz = b.buffer_size
                                ? std::min<uint64_t>(sz, static_cast<uint64_t>(b.buffer_size))
                                : std::min<uint64_t>(sz, 65536ULL);
                            const uint64_t copyLen = wantSz ? wantSz : 16ULL;
                            const uint64_t staged = [_cmdBuf->_queue stageInlineBytes:_bufferCpu[b.metal_index]
                                                                               length:static_cast<NSUInteger>(copyLen)
                                                                            forCmdBuf:_cmdBuf];
                            if (staged) { va = staged; sz = copyLen; }
                        }
                        if (!a830::gen8::packA830UboDescriptor(va, sz, dstDw)) {
                            a830LogDiag("[A830DirectMetal] CS FAIL-FAST: UBO pack failed fn=%s slot=%u va=0x%llx sz=%llu",
                                        _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?",
                                        b.metal_index, (unsigned long long)va, (unsigned long long)sz);
                            return;
                        }
                    }
                } else if (b.kind == NM_AIR_BIND_BUFFER_DEVICE && b.metal_index < 32u) {
                    const uint64_t va = _bufferIovas[b.metal_index];
                    uint64_t sz = _bufferSizes[b.metal_index];
                    if (va) {
                        if (sz == 0ULL) sz = b.buffer_size ? b.buffer_size : 16ULL;
                        if (!a830::gen8::packA830SsboDescriptor(va, sz, dstDw)) {
                            a830LogDiag("[A830DirectMetal] CS FAIL-FAST: SSBO pack failed fn=%s slot=%u va=0x%llx sz=%llu",
                                        _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?",
                                        b.metal_index, (unsigned long long)va, (unsigned long long)sz);
                            return;
                        }
                    }
                } else if (b.kind == NM_AIR_BIND_TEXTURE && b.metal_index < 32u) {
                    A830DirectMetalTexture *t = _csTextures[b.metal_index];
                    if (!t) {
                        (void)nm_a830_pack_null_texture_descriptor(dstDw);
                    } else if (![t a830PackTextureDescriptor:dstDw]) {
                        a830LogDiag("[A830DirectMetal] CS FAIL-FAST: texture desc pack failed fn=%s slot=%u %lux%lu fmt=%lu",
                                    _pipeline->_kernelName ? [_pipeline->_kernelName UTF8String] : "?",
                                    b.metal_index, (unsigned long)t->_width, (unsigned long)t->_height,
                                    (unsigned long)t->_pixelFormat);
                        return;
                    }
                } else if (b.kind == NM_AIR_BIND_SAMPLER && b.metal_index < 16u) {
                    A830DirectMetalSampler *s = _csSamplers[b.metal_index];
                    if (s) {
                        std::memcpy(dstDw, s->_hwDesc, sizeof(uint32_t) * 16u);
                    } else {
                        NmA830SamplerDescParams defS{};
                        defS.min_filter = 1u; defS.mag_filter = 1u; defS.max_anisotropy = 1u;
                        defS.addr_s = NM_A740_ADDR_CLAMP_TO_EDGE;
                        defS.addr_t = NM_A740_ADDR_CLAMP_TO_EDGE;
                        defS.addr_r = NM_A740_ADDR_CLAMP_TO_EDGE;
                        defS.lod_max_clamp = 16.0f;
                        (void)nm_a830_pack_sampler_descriptor(&defS, dstDw);
                    }
                }
            }
            if (needVaTable && numSlots > 31u) {
                uint32_t vaTbl[100]{};
                for (uint32_t i = 0u; i < 32u; ++i) {
                    vaTbl[2u * i + 0u] = static_cast<uint32_t>(_bufferIovas[i] & 0xFFFFFFFFULL);
                    vaTbl[2u * i + 1u] = static_cast<uint32_t>(_bufferIovas[i] >> 32);
                }
                for (uint32_t k = 0u; k < dynCount && k < 32u; ++k) {
                    vaTbl[64u + k] = dynOffsets[k];
                }
                vaTbl[96u] = ibBase;
                vaTbl[97u] = ibW;
                vaTbl[98u] = ibH;
                vaTbl[99u] = ibDataSz;
                const uint64_t tblVa = [_cmdBuf->_queue stageInlineBytes:vaTbl length:sizeof(vaTbl) forCmdBuf:_cmdBuf];
                if (tblVa) {
                    a830::gen8::packA830UboDescriptor(tblVa, sizeof(vaTbl), slots + 31u * 16u);
                }
            }
            for (const auto &is : _pipeline->_inlineSamplers) {
                if (is.desc_set != 0u || is.desc_slot >= numSlots) continue;
                auto mapAirAddr = [](uint32_t a) -> uint32_t {
                    switch (a) {
                    case 0u: return NM_A740_ADDR_CLAMP_TO_BORDER; // AIR clamp_to_zero
                    case 1u: return NM_A740_ADDR_CLAMP_TO_EDGE;   // AIR clamp_to_edge
                    case 2u: return NM_A740_ADDR_REPEAT;          // AIR repeat
                    case 3u: return NM_A740_ADDR_MIRROR_REPEAT;   // AIR mirrored_repeat
                    case 4u: return NM_A740_ADDR_CLAMP_TO_BORDER; // AIR clamp_to_border
                    case 5u: return NM_A740_ADDR_MIRROR_CLAMP;    // AIR mirrored_clamp_to_edge
                    default: return NM_A740_ADDR_CLAMP_TO_EDGE;
                    }
                };
                auto mapAirCmp = [](uint32_t c) -> uint32_t {
                    switch (c) {
                    case 0u: return NM_COMPARE_NEVER;
                    case 1u: return NM_COMPARE_LESS;
                    case 2u: return NM_COMPARE_LESS_EQUAL;
                    case 3u: return NM_COMPARE_GREATER;
                    case 4u: return NM_COMPARE_GREATER_EQUAL;
                    case 5u: return NM_COMPARE_EQUAL;
                    case 6u: return NM_COMPARE_NOT_EQUAL;
                    default: return NM_COMPARE_ALWAYS;
                    }
                };
                const bool anyZeroBorder = (is.address_s == 0u || is.address_t == 0u || is.address_r == 0u);
                NmA830SamplerDescParams sp{};
                sp.min_filter = is.min_filter; sp.mag_filter = is.mag_filter; sp.mip_filter = is.mip_filter;
                sp.max_anisotropy = is.max_anisotropy ? is.max_anisotropy : 1u;
                sp.addr_s = mapAirAddr(is.address_s);
                sp.addr_t = mapAirAddr(is.address_t);
                sp.addr_r = mapAirAddr(is.address_r);
                sp.compare_enable = (is.compare_func < 8u) ? 1u : 0u;
                sp.compare_func = mapAirCmp(is.compare_func);
                sp.unnormalized_coords = is.unnormalized_coords;
                sp.border_color = anyZeroBorder ? NM_A740_BORDER_TRANSPARENT_BLACK : is.border_color;
                sp.lod_min_clamp = is.lod_min; sp.lod_max_clamp = is.lod_max;
                (void)nm_a830_pack_sampler_descriptor(&sp, slots + is.desc_slot * 16u);
            }
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            a830::gen8::emitA830ComputeBindlessBase(_writer, 0u, slabIova);
        }
    }

    if (indirectIova != 0ULL) {
        a830::gen8::emitA830ComputeDispatchIndirect(_writer, indirectIova, lx, ly, lz);
    } else {
        a830::gen8::emitA830ComputeDispatchNonUniform(_writer, gx, gy, gz, lx, ly, lz, llx, lly, llz);
    }
    _dispatchCount++;
}

- (void)dispatchThreadgroups:(MTLSize)threadgroupsPerGrid
       threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    const uint32_t gx = threadgroupsPerGrid.width  ? static_cast<uint32_t>(threadgroupsPerGrid.width)  : 1u;
    const uint32_t gy = threadgroupsPerGrid.height ? static_cast<uint32_t>(threadgroupsPerGrid.height) : 1u;
    const uint32_t gz = threadgroupsPerGrid.depth  ? static_cast<uint32_t>(threadgroupsPerGrid.depth)  : 1u;
    const uint32_t lx = threadsPerThreadgroup.width  ? static_cast<uint32_t>(threadsPerThreadgroup.width)  : 1u;
    const uint32_t ly = threadsPerThreadgroup.height ? static_cast<uint32_t>(threadsPerThreadgroup.height) : 1u;
    const uint32_t lz = threadsPerThreadgroup.depth  ? static_cast<uint32_t>(threadsPerThreadgroup.depth)  : 1u;
    [self a830DispatchGroupsX:gx Y:gy Z:gz localX:lx Y:ly Z:lz lastX:lx Y:ly Z:lz indirectIova:0ULL];
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                         threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    if (_ended || !indirectBuffer) return;
    A830DirectMetalBuffer *ib = reinterpret_cast<A830DirectMetalBuffer *>(indirectBuffer);
    const uint64_t va = [ib a830Iova] + indirectBufferOffset;
    if (va == 0ULL || (va & 3ULL) != 0ULL) return;
    [_cmdBuf retainResourceIfNeeded:ib];
    const uint32_t lx = threadsPerThreadgroup.width  ? static_cast<uint32_t>(threadsPerThreadgroup.width)  : 1u;
    const uint32_t ly = threadsPerThreadgroup.height ? static_cast<uint32_t>(threadsPerThreadgroup.height) : 1u;
    const uint32_t lz = threadsPerThreadgroup.depth  ? static_cast<uint32_t>(threadsPerThreadgroup.depth)  : 1u;
    [self a830DispatchGroupsX:1u Y:1u Z:1u localX:lx Y:ly Z:lz lastX:lx Y:ly Z:lz indirectIova:va];
}

- (void)dispatchThreads:(MTLSize)threadsPerGrid
  threadsPerThreadgroup:(MTLSize)threadsPerThreadgroup {
    const uint32_t tx = threadsPerGrid.width  ? static_cast<uint32_t>(threadsPerGrid.width)  : 1u;
    const uint32_t ty = threadsPerGrid.height ? static_cast<uint32_t>(threadsPerGrid.height) : 1u;
    const uint32_t tz = threadsPerGrid.depth  ? static_cast<uint32_t>(threadsPerGrid.depth)  : 1u;
    const uint32_t lx = threadsPerThreadgroup.width  ? static_cast<uint32_t>(threadsPerThreadgroup.width)  : 1u;
    const uint32_t ly = threadsPerThreadgroup.height ? static_cast<uint32_t>(threadsPerThreadgroup.height) : 1u;
    const uint32_t lz = threadsPerThreadgroup.depth  ? static_cast<uint32_t>(threadsPerThreadgroup.depth)  : 1u;
    const uint32_t gx = (tx + lx - 1u) / lx;
    const uint32_t gy = (ty + ly - 1u) / ly;
    const uint32_t gz = (tz + lz - 1u) / lz;
    const uint32_t llx = (tx % lx) ? (tx % lx) : lx;
    const uint32_t lly = (ty % ly) ? (ty % ly) : ly;
    const uint32_t llz = (tz % lz) ? (tz % lz) : lz;
    [self a830DispatchGroupsX:gx Y:gy Z:gz localX:lx Y:ly Z:lz lastX:llx Y:lly Z:llz indirectIova:0ULL];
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

- (void)flushPendingBatch {
    [_cmdBuf flushPendingBatch];
}

- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    if (_ended || !buffer || range.length == 0) return;
    A830DirectMetalBuffer *b = reinterpret_cast<A830DirectMetalBuffer *>(buffer);
    [_cmdBuf retainResourceIfNeeded:b];
    const uint64_t va = [b a830Iova] + range.location;
    if ((va & 3ULL) == 0ULL && (range.length & 3u) == 0u) {
        _cmdBuf->_batch.blitFillBuffer(va, range.length, value);
        _cmdBuf->_hasGpuBufferWrites = YES;
    } else if ([b contents] && range.location + range.length <= [b length]) {
        std::memset(reinterpret_cast<uint8_t *>([b contents]) + range.location, value, range.length);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
              toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff
                  size:(NSUInteger)size {
    if (_ended || !src || !dst || size == 0) return;
    A830DirectMetalBuffer *sb = reinterpret_cast<A830DirectMetalBuffer *>(src);
    A830DirectMetalBuffer *db = reinterpret_cast<A830DirectMetalBuffer *>(dst);
    [_cmdBuf retainResourceIfNeeded:sb];
    [_cmdBuf retainResourceIfNeeded:db];
    const uint64_t sva = [sb a830Iova] + srcOff;
    const uint64_t dva = [db a830Iova] + dstOff;
    if ((sva & 3ULL) == 0ULL && (dva & 3ULL) == 0ULL && (size & 3u) == 0u) {
        _cmdBuf->_batch.blitCopyBuffer(sva, dva, size);
        _cmdBuf->_hasGpuBufferWrites = YES;
    } else if ([sb contents] && [db contents] && srcOff + size <= [sb length] && dstOff + size <= [db length]) {
        std::memcpy(reinterpret_cast<uint8_t *>([db contents]) + dstOff,
                    reinterpret_cast<const uint8_t *>([sb contents]) + srcOff, size);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
     sourceBytesPerRow:(NSUInteger)srcBpr sourceBytesPerImage:(NSUInteger)srcBpi
            sourceSize:(MTLSize)size
             toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice
      destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrig
               options:(MTLBlitOption)options {
    (void)srcBpi; (void)options;
    if (_ended || !src || !dst || size.width == 0 || size.height == 0) return;
    A830DirectMetalBuffer *sb = reinterpret_cast<A830DirectMetalBuffer *>(src);
    A830DirectMetalTexture *dt = reinterpret_cast<A830DirectMetalTexture *>(dst);
    A830TextureBacking *dbk = dt->_backing;
    const uint64_t dtBaseIova = [dt a830BaseIova];
    const uint64_t dtBaseSize = [dt a830BaseSize];
    if ([dbk isMemoryless] || dtBaseIova == 0ULL) return;
    const BOOL fullCoverCheck = (dstOrig.x == 0 && dstOrig.y == 0 &&
                                 size.width == dt->_width && size.height == dt->_height);
    [dt a830PrepareRenderLoadOnCommandBuffer:_cmdBuf
                                  loadAction:(fullCoverCheck ? MTLLoadActionDontCare : MTLLoadActionLoad)];
    [dt a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
    [_cmdBuf retainResourceIfNeeded:sb];
    [_cmdBuf retainResourceIfNeeded:dt];

    uint32_t texPitch = [dt a830BasePitch];
    const uint64_t texOff = [dt a830OffsetForLevel:dstLevel slice:dstSlice outPitch:&texPitch];
    const uint32_t lvlW = (dt->_width >> dstLevel) ? static_cast<uint32_t>(dt->_width >> dstLevel) : 1u;
    const uint32_t lvlH = (dt->_height >> dstLevel) ? static_cast<uint32_t>(dt->_height >> dstLevel) : 1u;
    const BOOL fullCover = (dstOrig.x == 0 && dstOrig.y == 0 && size.width == lvlW && size.height == lvlH);
    [dbk ensureUbwc5InitializedOnCommandBuffer:_cmdBuf fullOverwrite:fullCover
                                            va:(dtBaseIova + texOff) width:lvlW height:lvlH
                                         pitch:texPitch nmFmt:dt->_nmPixelFormat];

    uint64_t srcVa  = [sb a830Iova] + srcOff;
    uint32_t effBpr = static_cast<uint32_t>(srcBpr);
    const uint64_t texVa = dtBaseIova + texOff;
    const BOOL srcUnalignedForA2d = ((srcVa & 63ULL) != 0ULL) || ((effBpr & 63u) != 0u);
    const BOOL texAlignedForA2d   = ((texVa & 63ULL) == 0ULL) && ((texPitch & 63u) == 0u);
    if (srcUnalignedForA2d && texAlignedForA2d && size.height > 1 &&
        !_cmdBuf->_hasGpuBufferWrites && sb->_bo.cpuPtr != nullptr && sb->_device != nil) {
        // Pack unaligned CPU-shared buffer uploads into a 64B-aligned pooled staging buffer
        // so the GPU executes ONE ~50-dw A2D blit instead of hundreds/thousands of 1px row blits
        // (eliminates both UBWC5 16x4 macroblock row-RMW races and monster multi-10k-dw IB1s).
        uint32_t bw = 1u, bh = 1u, bbytes = pixelFormatBytesPerPixel(dt->_pixelFormat);
        a830FormatBlock(dt->_pixelFormat, &bw, &bh, &bbytes);
        const uint64_t blkW     = (bw > 1u) ? ((size.width + bw - 1u) / bw) : size.width;
        const uint64_t blkH     = (bh > 1u) ? ((size.height + bh - 1u) / bh) : size.height;
        const uint64_t rowBytes = blkW * bbytes;
        const uint32_t stgBpr   = static_cast<uint32_t>((rowBytes + 63ULL) & ~63ULL);
        const uint64_t stgBytes = static_cast<uint64_t>(stgBpr) * blkH;
        const uint64_t needSrc  = (blkH > 0ULL)
            ? (srcOff + (blkH - 1ULL) * static_cast<uint64_t>(effBpr) + rowBytes)
            : srcOff;
        if (rowBytes > 0ULL && rowBytes <= effBpr && stgBytes > 0ULL &&
            stgBytes <= (64ULL * 1024ULL * 1024ULL) && needSrc <= sb->_length) {
            A830DirectMetalBuffer *stg = [[A830DirectMetalBuffer alloc]
                initWithDevice:sb->_device conn:sb->_conn ctxHandle:sb->_ctxHandle
                        length:static_cast<NSUInteger>(stgBytes)
                       options:MTLResourceStorageModeShared zeroInit:NO];
            if (stg && stg->_bo.iova != 0ULL && stg->_bo.cpuPtr != nullptr) {
                const uint8_t *sp = reinterpret_cast<const uint8_t *>(sb->_bo.cpuPtr) + srcOff;
                uint8_t *dp = reinterpret_cast<uint8_t *>(stg->_bo.cpuPtr);
                for (uint64_t r = 0ULL; r < blkH; ++r) {
                    std::memcpy(dp + r * stgBpr, sp + r * effBpr, static_cast<size_t>(rowBytes));
                }
                __atomic_thread_fence(__ATOMIC_RELEASE);
                [_cmdBuf retainResourceIfNeeded:stg];
                srcVa  = stg->_bo.iova;
                effBpr = stgBpr;
            }
        }
    }

    NmBufferTextureCopyPayload cp{};
    cp.buf_va            = srcVa;
    cp.tex_va            = texVa;
    cp.tex_size_bytes    = (dtBaseSize > texOff) ? (dtBaseSize - texOff) : 0ULL;
    cp.buf_bytes_per_row = effBpr;
    cp.tex_bytes_per_row = texPitch;
    cp.tex_width         = lvlW;
    cp.tex_height        = lvlH;
    cp.origin_x          = static_cast<uint32_t>(dstOrig.x);
    cp.origin_y          = static_cast<uint32_t>(dstOrig.y);
    cp.copy_width        = static_cast<uint32_t>(size.width);
    cp.copy_height       = static_cast<uint32_t>(size.height);
    cp.pixel_format      = dt->_nmPixelFormat;
    cp.tex_layout        = [dt a830EffectiveLayout];
    _cmdBuf->_batch.blitCopyBufferToTexture(cp);
    [_cmdBuf markDirtyRtIova:dbk->_bo.iova isDepth:NO];
    if ([dt a830IsGpuRotated]) {
        [dbk emitGpuRotateStoreOnCommandBuffer:_cmdBuf];
    }
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)srcOff
     sourceBytesPerRow:(NSUInteger)srcBpr sourceBytesPerImage:(NSUInteger)srcBpi
            sourceSize:(MTLSize)size
             toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice
      destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrig {
    [self copyFromBuffer:src sourceOffset:srcOff sourceBytesPerRow:srcBpr sourceBytesPerImage:srcBpi
              sourceSize:size toTexture:dst destinationSlice:dstSlice destinationLevel:dstLevel
       destinationOrigin:dstOrig options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice
            sourceLevel:(NSUInteger)srcLevel sourceOrigin:(MTLOrigin)srcOrig sourceSize:(MTLSize)size
               toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff
 destinationBytesPerRow:(NSUInteger)dstBpr destinationBytesPerImage:(NSUInteger)dstBpi
                options:(MTLBlitOption)options {
    (void)dstBpi; (void)options;
    if (_ended || !src || !dst || size.width == 0 || size.height == 0) return;
    A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(src);
    A830DirectMetalBuffer *db = reinterpret_cast<A830DirectMetalBuffer *>(dst);
    A830TextureBacking *sbk = st->_backing;
    const uint64_t stBaseIova = [st a830BaseIova];
    const uint64_t stBaseSize = [st a830BaseSize];
    if ([sbk isMemoryless] || stBaseIova == 0ULL) return;
    [st a830PrepareGpuReadOnCommandBuffer:_cmdBuf];
    [_cmdBuf retainResourceIfNeeded:st];
    [_cmdBuf retainResourceIfNeeded:db];

    uint32_t texPitch = [st a830BasePitch];
    const uint64_t relOff = [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&texPitch];
    uint64_t texVa    = stBaseIova + relOff;
    uint64_t texSz    = (stBaseSize > relOff) ? (stBaseSize - relOff) : 0ULL;
    uint32_t lvlW     = (st->_width >> srcLevel) ? static_cast<uint32_t>(st->_width >> srcLevel) : 1u;
    uint32_t lvlH     = (st->_height >> srcLevel) ? static_cast<uint32_t>(st->_height >> srcLevel) : 1u;
    if ([st a830IsGpuRotated] && srcLevel == 0 && srcSlice == 0 &&
        srcOrig.x + size.width <= sbk->_physWidth &&
        srcOrig.y + size.height <= sbk->_physHeight) {
        texVa    = sbk->_physBo.iova;
        texSz    = sbk->_physBo.sizeBytes;
        texPitch = static_cast<uint32_t>(sbk->_physBytesPerRow);
        lvlW     = static_cast<uint32_t>(sbk->_physWidth);
        lvlH     = static_cast<uint32_t>(sbk->_physHeight);
    }
    if ([_cmdBuf isDirtyRtIova:sbk->_bo.iova] || [_cmdBuf isDirtyRtIova:texVa]) {
        _cmdBuf->_batch.barrierRbToTpl1(_cmdBuf->_dirtyRtHasDepth);
        [_cmdBuf clearDirtyRts];
    }

    NmBufferTextureCopyPayload cp{};
    cp.buf_va            = [db a830Iova] + dstOff;
    cp.tex_va            = texVa;
    cp.tex_size_bytes    = texSz;
    cp.buf_bytes_per_row = static_cast<uint32_t>(dstBpr);
    cp.tex_bytes_per_row = texPitch;
    cp.tex_width         = lvlW;
    cp.tex_height        = lvlH;
    cp.origin_x          = static_cast<uint32_t>(srcOrig.x);
    cp.origin_y          = static_cast<uint32_t>(srcOrig.y);
    cp.copy_width        = static_cast<uint32_t>(size.width);
    cp.copy_height       = static_cast<uint32_t>(size.height);
    cp.pixel_format      = st->_nmPixelFormat;
    cp.tex_layout        = [st a830EffectiveLayout];
    _cmdBuf->_batch.blitCopyTextureToBuffer(cp);
    _cmdBuf->_hasGpuBufferWrites = YES;
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice
            sourceLevel:(NSUInteger)srcLevel sourceOrigin:(MTLOrigin)srcOrig sourceSize:(MTLSize)size
               toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dstOff
 destinationBytesPerRow:(NSUInteger)dstBpr destinationBytesPerImage:(NSUInteger)dstBpi {
    [self copyFromTexture:src sourceSlice:srcSlice sourceLevel:srcLevel sourceOrigin:srcOrig sourceSize:size
                 toBuffer:dst destinationOffset:dstOff destinationBytesPerRow:dstBpr
 destinationBytesPerImage:dstBpi options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice
            sourceLevel:(NSUInteger)srcLevel sourceOrigin:(MTLOrigin)srcOrig sourceSize:(MTLSize)size
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice
       destinationLevel:(NSUInteger)dstLevel destinationOrigin:(MTLOrigin)dstOrig {
    if (_ended || !src || !dst || size.width == 0 || size.height == 0) return;
    A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(src);
    A830DirectMetalTexture *dt = reinterpret_cast<A830DirectMetalTexture *>(dst);
    A830TextureBacking *sbk = st->_backing;
    A830TextureBacking *dbk = dt->_backing;
    const uint64_t stBaseIova = [st a830BaseIova];
    const uint64_t dtBaseIova = [dt a830BaseIova];
    if ([sbk isMemoryless] || [dbk isMemoryless] || stBaseIova == 0ULL || dtBaseIova == 0ULL) return;
    const BOOL fullCoverCheck = (dstOrig.x == 0 && dstOrig.y == 0 &&
                                 size.width == dt->_width && size.height == dt->_height);
    [dt a830PrepareRenderLoadOnCommandBuffer:_cmdBuf
                                  loadAction:(fullCoverCheck ? MTLLoadActionDontCare : MTLLoadActionLoad)];
    [st a830PrepareGpuReadOnCommandBuffer:_cmdBuf];
    [dt a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
    [_cmdBuf retainResourceIfNeeded:st];
    [_cmdBuf retainResourceIfNeeded:dt];

    uint32_t sPitch = [st a830BasePitch];
    uint32_t dPitch = [dt a830BasePitch];
    uint64_t sBase = stBaseIova + [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&sPitch];
    const uint64_t dBase = dtBaseIova + [dt a830OffsetForLevel:dstLevel slice:dstSlice outPitch:&dPitch];
    uint16_t sLayout = [st a830EffectiveLayout];
    const uint16_t dLayout = [dt a830EffectiveLayout];
    uint32_t sLvlW = (st->_width >> srcLevel) ? static_cast<uint32_t>(st->_width >> srcLevel) : 1u;
    uint32_t sLvlH = (st->_height >> srcLevel) ? static_cast<uint32_t>(st->_height >> srcLevel) : 1u;
    const uint32_t dLvlW = (dt->_width >> dstLevel) ? static_cast<uint32_t>(dt->_width >> dstLevel) : 1u;
    const uint32_t dLvlH = (dt->_height >> dstLevel) ? static_cast<uint32_t>(dt->_height >> dstLevel) : 1u;
    if ([st a830IsGpuRotated] && srcLevel == 0 && srcSlice == 0 &&
        srcOrig.x + size.width <= sbk->_physWidth &&
        srcOrig.y + size.height <= sbk->_physHeight) {
        sBase   = sbk->_physBo.iova;
        sPitch  = static_cast<uint32_t>(sbk->_physBytesPerRow);
        sLayout = NM_LAYOUT_LINEAR;
        sLvlW   = static_cast<uint32_t>(sbk->_physWidth);
        sLvlH   = static_cast<uint32_t>(sbk->_physHeight);
    }

    if ([_cmdBuf isDirtyRtIova:sbk->_bo.iova] || [_cmdBuf isDirtyRtIova:sBase]) {
        _cmdBuf->_batch.barrierRbToTpl1(_cmdBuf->_dirtyRtHasDepth);
        [_cmdBuf clearDirtyRts];
    }
    const BOOL fullCover = (dstOrig.x == 0 && dstOrig.y == 0 && size.width == dLvlW && size.height == dLvlH);
    [dbk ensureUbwc5InitializedOnCommandBuffer:_cmdBuf fullOverwrite:fullCover
                                            va:dBase width:dLvlW height:dLvlH
                                         pitch:dPitch nmFmt:dt->_nmPixelFormat];

    if ((sBase & 63ULL) == 0ULL && (dBase & 63ULL) == 0ULL &&
        (sPitch & 63u) == 0u && (dPitch & 63u) == 0u) {
        if (sLayout != NM_LAYOUT_LINEAR || dLayout != NM_LAYOUT_LINEAR ||
            srcOrig.x != 0 || srcOrig.y != 0 || dstOrig.x != 0 || dstOrig.y != 0) {
            _cmdBuf->_batch.blitCopyTextureRect(sBase, dBase,
                                       static_cast<uint32_t>(srcOrig.x), static_cast<uint32_t>(srcOrig.y), sLvlW, sLvlH,
                                       static_cast<uint32_t>(dstOrig.x), static_cast<uint32_t>(dstOrig.y), dLvlW, dLvlH,
                                       static_cast<uint32_t>(size.width), static_cast<uint32_t>(size.height),
                                       sPitch, dPitch,
                                       st->_nmPixelFormat, dt->_nmPixelFormat,
                                       sLayout, dLayout);
        } else {
            _cmdBuf->_batch.blitCopyTexture(sBase, dBase,
                                   static_cast<uint32_t>(size.width),
                                   static_cast<uint32_t>(size.height),
                                   sPitch, dPitch,
                                   st->_nmPixelFormat, dt->_nmPixelFormat,
                                   sLayout, dLayout);
        }
        [_cmdBuf markDirtyRtIova:dbk->_bo.iova isDepth:NO];
        if ([dt a830IsGpuRotated]) {
            [dbk emitGpuRotateStoreOnCommandBuffer:_cmdBuf];
        }
    } else if (sLayout == NM_LAYOUT_LINEAR && dLayout == NM_LAYOUT_LINEAR && [st a830BaseCpuPtr] && [dt a830BaseCpuPtr]) {
        const uint32_t sbpp = pixelFormatBytesPerPixel(st->_pixelFormat);
        const uint32_t dbpp = pixelFormatBytesPerPixel(dt->_pixelFormat);
        const uint8_t *sp = reinterpret_cast<const uint8_t *>([st a830BaseCpuPtr]) +
                            [st a830OffsetForLevel:srcLevel slice:srcSlice outPitch:&sPitch];
        uint8_t *dp = reinterpret_cast<uint8_t *>([dt a830BaseCpuPtr]) +
                      [dt a830OffsetForLevel:dstLevel slice:dstSlice outPitch:&dPitch];
        const size_t rowBytes = size.width * sbpp;
        for (NSUInteger y = 0; y < size.height; ++y) {
            std::memcpy(dp + (dstOrig.y + y) * dPitch + dstOrig.x * dbpp,
                        sp + (srcOrig.y + y) * sPitch + srcOrig.x * sbpp,
                        rowBytes);
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)srcSlice
            sourceLevel:(NSUInteger)srcLevel
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dstSlice
       destinationLevel:(NSUInteger)dstLevel
             sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount {
    if (_ended || !src || !dst || sliceCount == 0 || levelCount == 0) return;
    const NSUInteger srcW0 = src.width;
    const NSUInteger srcH0 = src.height;
    const NSUInteger dstW0 = dst.width;
    const NSUInteger dstH0 = dst.height;
    for (NSUInteger s = 0; s < sliceCount; ++s) {
        for (NSUInteger l = 0; l < levelCount; ++l) {
            const NSUInteger sLvl = srcLevel + l;
            const NSUInteger dLvl = dstLevel + l;
            const NSUInteger sw = (srcW0 >> sLvl) ? (srcW0 >> sLvl) : 1;
            const NSUInteger sh = (srcH0 >> sLvl) ? (srcH0 >> sLvl) : 1;
            const NSUInteger dw = (dstW0 >> dLvl) ? (dstW0 >> dLvl) : 1;
            const NSUInteger dh = (dstH0 >> dLvl) ? (dstH0 >> dLvl) : 1;
            const NSUInteger cw = (sw < dw) ? sw : dw;
            const NSUInteger ch = (sh < dh) ? sh : dh;
            [self copyFromTexture:src sourceSlice:(srcSlice + s) sourceLevel:sLvl
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(cw, ch, 1)
                        toTexture:dst destinationSlice:(dstSlice + s) destinationLevel:dLvl
                destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
    }
}

- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    if (_ended || !src || !dst) return;
    const NSUInteger sSlices = src.arrayLength * (src.textureType == MTLTextureTypeCube || src.textureType == MTLTextureTypeCubeArray ? 6 : 1);
    const NSUInteger dSlices = dst.arrayLength * (dst.textureType == MTLTextureTypeCube || dst.textureType == MTLTextureTypeCubeArray ? 6 : 1);
    const NSUInteger slices  = (sSlices < dSlices) ? sSlices : dSlices;
    const NSUInteger levels  = (src.mipmapLevelCount < dst.mipmapLevelCount) ? src.mipmapLevelCount : dst.mipmapLevelCount;
    [self copyFromTexture:src sourceSlice:0 sourceLevel:0
                toTexture:dst destinationSlice:0 destinationLevel:0
               sliceCount:(slices ? slices : 1) levelCount:(levels ? levels : 1)];
}

- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    if (_ended || !texture) return;
    A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(texture);
    A830TextureBacking *tbk = t->_backing;
    const uint64_t baseIova = [t a830BaseIova];
    if ([tbk isMemoryless] || t->_mipmapLevelCount < 2 || baseIova == 0ULL) return;
    uint16_t mipFmt = t->_nmPixelFormat;
    // Map sRGB/packed single-channel variants unsupported by A2D mipgen to their linear equivalent
    if (mipFmt == NM_FMT_R8_UNORM_SRGB) mipFmt = NM_FMT_R8_UNORM;
    else if (mipFmt == NM_FMT_RG8_UNORM_SRGB) mipFmt = NM_FMT_RG8_UNORM;
    else if (mipFmt >= NM_FMT_BC1_RGBA && mipFmt <= NM_FMT_BGRG422) return; // Cannot mipgen compressed/422
    else if (mipFmt == NM_FMT_B5G6R5_UNORM || mipFmt == NM_FMT_A1BGR5_UNORM ||
             mipFmt == NM_FMT_ABGR4_UNORM || mipFmt == NM_FMT_BGR5A1_UNORM ||
             mipFmt == NM_FMT_RGB9E5_FLOAT) return;
    [_cmdBuf retainResourceIfNeeded:t];
    if ([_cmdBuf isDirtyRtIova:tbk->_bo.iova]) {
        _cmdBuf->_batch.barrierRbToTpl1(_cmdBuf->_dirtyRtHasDepth);
        [_cmdBuf clearDirtyRts];
    }
    NmMipmapGenPayload mp{};
    mp.base_va          = baseIova;
    mp.total_size_bytes = [t a830BaseSize];
    mp.width0           = static_cast<uint32_t>(t->_width);
    mp.height0          = static_cast<uint32_t>(t->_height);
    mp.pitch0           = [t a830BasePitch];
    mp.layer_size_bytes = tbk->_hasMipLayout ? tbk->_mipLayout.layer_size_bytes : 0u;
    mp.pixel_format     = mipFmt;
    mp.layout           = NM_LAYOUT_LINEAR;
    mp.mip_levels       = static_cast<uint16_t>(t->_mipmapLevelCount);
    mp.array_layers     = static_cast<uint16_t>(t->_arrayLength ? t->_arrayLength : 1u);
    mp.pitchalign_shift = 6u;
    _cmdBuf->_batch.blitGenerateMipmaps(mp);
    [_cmdBuf markDirtyRtIova:tbk->_bo.iova isDepth:NO];
}

- (BOOL)a830CompressLinearTexture:(id<MTLTexture>)src toUbwc5Texture:(id<MTLTexture>)dst {
    if (_ended || !src || !dst) return NO;
    [self flushPendingBatch];
    A830DirectMetalTexture *st = reinterpret_cast<A830DirectMetalTexture *>(src);
    A830DirectMetalTexture *dt = reinterpret_cast<A830DirectMetalTexture *>(dst);
    A830TextureBacking *dbk = dt->_backing;
    const uint64_t sIova = [st a830BaseIova];
    const uint64_t dIova = [dt a830BaseIova];
    if (![dbk isUbwc5] || !dbk->_ubwcLayout.valid || sIova == 0ULL || dIova == 0ULL) {
        return NO;
    }
    auto slice = [_cmdBuf->_queue allocIbSlice:128u forCmdBuf:_cmdBuf];
    if (!slice.valid()) return NO;
    a830::pm4::Pm4Writer w(slice.cpuPtr, slice.capacityDwords);
    if (!a830::gen8::emitA830A2dLinearToUbwc5(
            w,
            sIova,
            [st a830BasePitch],
            dIova,
            dbk->_ubwcLayout,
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
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level { (void)tex; (void)slice; (void)level; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level { (void)tex; (void)slice; (void)level; }
- (void)synchronizeResource:(id<MTLResource>)res { (void)res; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
- (void)synchronizeTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level { (void)tex; (void)slice; (void)level; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range { (void)buffer; (void)range; }
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)sourceRange
                      destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)destinationIndex {
    (void)source; (void)sourceRange; (void)destination; (void)destinationIndex;
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range { (void)icb; (void)range; }
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier {
    (void)sampleBuffer; (void)sampleIndex; (void)barrier;
}
- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer inRange:(NSRange)range
      destinationBuffer:(id<MTLBuffer>)destinationBuffer destinationOffset:(NSUInteger)destinationOffset {
    (void)sampleBuffer; (void)range; (void)destinationBuffer; (void)destinationOffset;
}
- (void)getTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)mipLevel
                           slice:(NSUInteger)slice resetCounters:(BOOL)resetCounters
                  countersBuffer:(id<MTLBuffer>)countersBuffer countersBufferOffset:(NSUInteger)countersBufferOffset {
    (void)texture; (void)region; (void)mipLevel; (void)slice; (void)resetCounters; (void)countersBuffer; (void)countersBufferOffset;
}
- (void)resetTextureAccessCounters:(id<MTLTexture>)texture region:(MTLRegion)region mipLevel:(NSUInteger)mipLevel slice:(NSUInteger)slice {
    (void)texture; (void)region; (void)mipLevel; (void)slice;
}
- (void)updateFence:(id<MTLFence>)fence { (void)fence; }
- (void)waitForFence:(id<MTLFence>)fence { (void)fence; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    // Coalesce with subsequent render/blit passes in this command buffer; flushed at -commit.
    [super endEncoding];
}

@end

@implementation A830DirectMetalRenderEncoder

+ (void)initialize {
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
        const BOOL tMemless = [tbk isMemoryless];
        [t a830PrepareRenderLoadOnCommandBuffer:_cmdBuf loadAction:ca.loadAction];
        if (ca.storeAction != MTLStoreActionDontCare) {
            [t a830NoteGpuWriteOnCommandBuffer:_cmdBuf];
            recordRotatedStore(t);
        }
        const NSUInteger lvl = ca.level;
        const NSUInteger slc = ca.slice;
        const uint32_t attW = (t->_width >> lvl) ? static_cast<uint32_t>(t->_width >> lvl) : 1u;
        const uint32_t attH = (t->_height >> lvl) ? static_cast<uint32_t>(t->_height >> lvl) : 1u;
        if (rtW == 0u) {
            rtW = attW;
            rtH = attH;
            sampleCount = tbk->_sampleCount ? static_cast<uint32_t>(tbk->_sampleCount) : 1u;
        }
        uint32_t pitch = [t a830BasePitch];
        const uint64_t tBaseIova = tMemless ? 0ULL : [t a830BaseIova];
        const uint64_t tBaseSize = tMemless ? 0ULL : [t a830BaseSize];
        const uint64_t byteOff = tMemless ? 0ULL : [t a830OffsetForLevel:lvl slice:slc outPitch:&pitch];
        const uint64_t attVa = (tBaseIova != 0ULL) ? (tBaseIova + byteOff) : 0ULL;
        const uint32_t descRtW = static_cast<uint32_t>(desc.renderTargetWidth);
        const uint32_t descRtH = static_cast<uint32_t>(desc.renderTargetHeight);
        const uint32_t effRtW  = (descRtW > 0u) ? descRtW : rtW;
        const uint32_t effRtH  = (descRtH > 0u) ? descRtH : rtH;
        const BOOL fullClearCover =
            (ca.loadAction == MTLLoadActionClear) &&
            (lvl == 0) && (slc == 0) &&
            (effRtW == static_cast<uint32_t>(tbk->_width)) &&
            (effRtH == static_cast<uint32_t>(tbk->_height)) &&
            (attW == static_cast<uint32_t>(tbk->_width)) &&
            (attH == static_cast<uint32_t>(tbk->_height));
        [tbk ensureUbwc5InitializedOnCommandBuffer:_cmdBuf
                                     fullOverwrite:fullClearCover
                                                va:(fullClearCover ? attVa : tbk->_bo.iova)
                                             width:(fullClearCover ? attW : static_cast<uint32_t>(tbk->_width))
                                            height:(fullClearCover ? attH : static_cast<uint32_t>(tbk->_height))
                                             pitch:(fullClearCover ? pitch : static_cast<uint32_t>(tbk->_bytesPerRow))
                                             nmFmt:(fullClearCover ? t->_nmPixelFormat : tbk->_nmPixelFormat)];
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
            [rt a830PrepareRenderLoadOnCommandBuffer:_cmdBuf loadAction:MTLLoadActionDontCare];
            const NSUInteger rlvl = ca.resolveLevel;
            const NSUInteger rslc = ca.resolveSlice;
            uint32_t rpitch = [rt a830BasePitch];
            const uint64_t rtBaseIova = [rt a830BaseIova];
            const uint64_t rtBaseSize = [rt a830BaseSize];
            const uint64_t rOff = [rt a830OffsetForLevel:rlvl slice:rslc outPitch:&rpitch];
            const uint64_t rVa  = rtBaseIova ? (rtBaseIova + rOff) : 0ULL;
            const uint32_t rW   = (rt->_width >> rlvl) ? static_cast<uint32_t>(rt->_width >> rlvl) : 1u;
            const uint32_t rH   = (rt->_height >> rlvl) ? static_cast<uint32_t>(rt->_height >> rlvl) : 1u;
            [rbk ensureUbwc5InitializedOnCommandBuffer:_cmdBuf fullOverwrite:NO
                                                    va:rVa width:rW height:rH
                                                 pitch:rpitch nmFmt:rt->_nmPixelFormat];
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
        const BOOL dMemless = [dbk isMemoryless];
        const NSUInteger lvl = desc.depthAttachment.level;
        const NSUInteger slc = desc.depthAttachment.slice;
        const uint32_t attW = (dt->_width >> lvl) ? static_cast<uint32_t>(dt->_width >> lvl) : 1u;
        const uint32_t attH = (dt->_height >> lvl) ? static_cast<uint32_t>(dt->_height >> lvl) : 1u;
        if (rtW == 0u) {
            rtW = attW;
            rtH = attH;
        }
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
        rp.depth_stencil.layout       = [dbk isTiled63] ? NM_LAYOUT_TILED_6_3 : NM_LAYOUT_LINEAR;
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
            const BOOL sMemless = [sbk isMemoryless];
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
            sepStencilDesc.layout       = NM_LAYOUT_LINEAR;
            sepStencilDesc.load_action  = sLoad;
            sepStencilDesc.store_action = sStore;
            sepStencilDesc.sample_count = sbk->_sampleCount ? static_cast<uint32_t>(sbk->_sampleCount) : sampleCount;
            if (sMemless) {
                sepStencilDesc.flags |= NM_ATT_FLAG_MEMORYLESS;
            } else if (sbk == dbk && sbk->_plane1Offset != 0ULL) {
                const uint32_t sPitch = sbk->_plane1BytesPerRow ? sbk->_plane1BytesPerRow : ((stW + 63u) & ~63u);
                const uint32_t alignedH = (static_cast<uint32_t>(st->_height) + 3u) & ~3u;
                const uint64_t sSliceBytes = ((static_cast<uint64_t>(alignedH) * sPitch) + 4095ULL) & ~4095ULL;
                const uint64_t sOff = sbk->_plane1Offset + static_cast<uint64_t>(sslc) * sSliceBytes;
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
        const BOOL sMemless = [sbk isMemoryless];
        const NSUInteger lvl = desc.stencilAttachment.level;
        const NSUInteger slc = desc.stencilAttachment.slice;
        const uint32_t attW = (st->_width >> lvl) ? static_cast<uint32_t>(st->_width >> lvl) : 1u;
        const uint32_t attH = (st->_height >> lvl) ? static_cast<uint32_t>(st->_height >> lvl) : 1u;
        if (rtW == 0u) {
            rtW = attW;
            rtH = attH;
        }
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
        rp.depth_stencil.layout       = NM_LAYOUT_LINEAR;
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

- (void)setVertexTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (_ended || idx >= 32) return;
    A830DirectMetalTexture *t = reinterpret_cast<A830DirectMetalTexture *>(tex);
    if (_vsTextures[idx] != t) {
        _vsTextures[idx] = t;
        _vsBindlessDirty = YES;
    }
    if (t) {
        if (_cmdBuf->_dirtyRtCount != 0u || _cmdBuf->_dirtyRtOverflow) [self checkDirtyRtTextureRead:t];
        if (t->_backing->_adapterKind == A830TextureAdapterGpuYuvToRgb) {
            [t->_backing emitGpuYuvToRgbOnCommandBuffer:_cmdBuf];
        }
        if (t->_backing->_iosurface) [_cmdBuf noteReadIOSurface:t->_backing->_iosurface];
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
        if (t->_backing->_adapterKind == A830TextureAdapterGpuYuvToRgb) {
            [t->_backing emitGpuYuvToRgbOnCommandBuffer:_cmdBuf];
        }
        if (t->_backing->_iosurface) [_cmdBuf noteReadIOSurface:t->_backing->_iosurface];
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
                        a830LogDiag("[A830DirectMetal] GFX FAIL-FAST: UBO pack failed set=%u slot=%u va=0x%llx sz=%llu st=%d",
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
                        a830LogDiag("[A830DirectMetal] GFX FAIL-FAST: SSBO pack failed set=%u slot=%u va=0x%llx sz=%llu st=%d",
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
                        a830LogDiag("[A830DirectMetal] GFX FAIL-FAST: texture desc pack failed set=%u slot=%u %lux%lu fmt=%lu",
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
            }
        }
        for (const auto &ps : prebakedSmps) {
            if (ps.descSlot >= numSlots) continue;
            std::memcpy(slots + ps.descSlot * 16u, ps.hwDesc, sizeof(uint32_t) * 16u);
        }
        _cmdBuf->_batch.setGraphicsBindless(descSet, slabIova);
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
            _vsBindlessDirty = NO;
        }
        if (_fsBindlessDirty) {
            packStageBindless(1u, _pipeline->_fsHasBindless, _pipeline->_fsBindings, _pipeline->_fsPrebakedSamplers,
                              _pipeline->_fsMaxDescSlot, _fsBufIovas, _fsBufSizes, _fsBufCpu,
                              _fsTextures, _fsSamplers);
            _fsBindlessDirty = NO;
        }
        if (bt0) gA830Prof.bindlessNs.fetch_add(nowNs() - bt0, std::memory_order_relaxed);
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
        _cmdBuf->_batch.endRenderPass();
        for (uint32_t i = 0u; i < _ownRtCount; ++i) {
            if (_ownRtIovas[i] != 0ULL && _ownRtStore[i]) {
                [_cmdBuf markDirtyRtIova:_ownRtIovas[i] isDepth:NO];
            }
        }
        for (uint32_t i = 0u; i < _resolveRtCount; ++i) {
            [_cmdBuf markDirtyRtIova:_resolveRtIovas[i] isDepth:NO];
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

// =========================================================================
// 13b. MTLTextureLayout + MTLFunctionStitchingGraph + MTLLinkedFunctions
// =========================================================================
@interface A830DirectMetalTextureLayout : NSObject {
@public
    uint32_t   _blkW, _blkH, _blkBytes;
    NSUInteger _width, _height, _depth, _levels, _slices, _size;
}
@end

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

static A830DirectMetalTextureLayout *a830CreateTextureLayout(MTLTextureDescriptor *desc) {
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

// =========================================================================
// 12b. Function Constant Values Tracking & _MTLLibrary Specialization Proxy
//      (Zero ObjC exceptions, Zero MTLCompilerService XPC, Full nm_air FC Forwarding)
// =========================================================================
static char kA830FcBoxAssocKey = 0;

@interface A830FuncConstBox : NSObject {
@public
    std::mutex            _lock;
    a830::A830FuncConstMap _map;
}
- (A830FuncConstBox *)a830Clone;
@end

@implementation A830FuncConstBox
- (A830FuncConstBox *)a830Clone {
    A830FuncConstBox *cp = [A830FuncConstBox new];
    std::lock_guard<std::mutex> g(_lock);
    cp->_map = _map;
    return cp;
}
@end

static A830FuncConstBox *a830GetOrCreateFcBox(id obj, bool createIfMissing) {
    if (!obj) return nil;
    A830FuncConstBox *box = objc_getAssociatedObject(obj, &kA830FcBoxAssocKey);
    if (!box && createIfMissing) {
        static os_unfair_lock sAssocLock = OS_UNFAIR_LOCK_INIT;
        os_unfair_lock_lock(&sAssocLock);
        box = objc_getAssociatedObject(obj, &kA830FcBoxAssocKey);
        if (!box) {
            box = [A830FuncConstBox new];
            objc_setAssociatedObject(obj, &kA830FcBoxAssocKey, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        os_unfair_lock_unlock(&sAssocLock);
    }
    return box;
}

@interface A830DirectMetalSpecializedFunction : NSObject {
@public
    id                               _baseFunction;
    NSString                        *_name;
    NSString                        *_entryName;
    NSString                        *_label;
    std::vector<NmAirFuncConstValue> _funcConstants;
    BOOL                             _hasConstantValues;
}
- (instancetype)initWithBaseFunction:(id)base
                                name:(NSString *)name
                       funcConstants:(std::vector<NmAirFuncConstValue>)fcs
                   hasConstantValues:(BOOL)hasVals;
@end

@implementation A830DirectMetalSpecializedFunction
+ (void)initialize {
    if (self == [A830DirectMetalSpecializedFunction class]) {
        attachProtocolIfPresent(self, "MTLFunction");
    }
}
- (instancetype)initWithBaseFunction:(id)base
                                name:(NSString *)name
                       funcConstants:(std::vector<NmAirFuncConstValue>)fcs
                   hasConstantValues:(BOOL)hasVals {
    self = [super init];
    if (!self) return nil;
    _baseFunction      = base;
    _entryName         = ([base respondsToSelector:@selector(name)] && [base name])
                             ? [[base name] copy]
                             : (name ? [name copy] : @"");
    _name              = (name && name.length > 0) ? [name copy] : [_entryName copy];
    _funcConstants     = std::move(fcs);
    _hasConstantValues = hasVals;
    return self;
}
- (NSString *)name { return _name; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSData *)bitcodeData {
    return [_baseFunction respondsToSelector:@selector(bitcodeData)] ? [_baseFunction bitcodeData] : nil;
}
- (id)forwardingTargetForSelector:(SEL)sel { (void)sel; return _baseFunction; }
- (BOOL)respondsToSelector:(SEL)sel {
    return sel == @selector(name) || sel == @selector(label) || sel == @selector(setLabel:) ||
           sel == @selector(bitcodeData) || [_baseFunction respondsToSelector:sel];
}
- (BOOL)isKindOfClass:(Class)cls { return cls == [self class] || [_baseFunction isKindOfClass:cls]; }
- (BOOL)conformsToProtocol:(Protocol *)p { return [_baseFunction conformsToProtocol:p]; }
@end

// Extract (bitcode, module entry symbol, function constants) uniformly across
// A830DirectMetalSpecializedFunction and Apple _MTLFunctionInternal.
static void a830ExtractFunctionCompileInputs(id fn,
                                             NSData * __strong *outBitcode,
                                             std::string &outEntryName,
                                             std::string &outPublicName,
                                             const NmAirFuncConstValue **outFcs,
                                             uint32_t *outFcCount) {
    if (outBitcode) *outBitcode = nil;
    outEntryName.clear();
    outPublicName.clear();
    if (outFcs) *outFcs = nullptr;
    if (outFcCount) *outFcCount = 0u;
    if (!fn) return;

    if ([fn isKindOfClass:[A830DirectMetalSpecializedFunction class]]) {
        A830DirectMetalSpecializedFunction *sf = reinterpret_cast<A830DirectMetalSpecializedFunction *>(fn);
        if (outBitcode) *outBitcode = [sf bitcodeData];
        if (sf->_entryName) outEntryName = [sf->_entryName UTF8String];
        if (sf->_name) outPublicName = [sf->_name UTF8String];
        if (!sf->_funcConstants.empty()) {
            if (outFcs) *outFcs = sf->_funcConstants.data();
            if (outFcCount) *outFcCount = static_cast<uint32_t>(sf->_funcConstants.size());
        }
        return;
    }
    if (outBitcode && [fn respondsToSelector:@selector(bitcodeData)]) {
        *outBitcode = [fn bitcodeData];
    }
    NSString *nm = [fn respondsToSelector:@selector(name)] ? [fn name] : nil;
    if (nm) {
        outEntryName = [nm UTF8String];
        outPublicName = outEntryName;
    }
}

// Resolve MTLFunctionConstantValues -> NmAirFuncConstValue[] against base function's
// declared functionConstantsDictionary (index takes precedence over name).
static void a830ResolveFuncConstants(id baseFn,
                                     id constantValues,
                                     std::vector<NmAirFuncConstValue> &outFcs,
                                     bool *outMissingRequired,
                                     std::string *outMissingName,
                                     bool *outUnexpectedSerialized) {
    outFcs.clear();
    if (outMissingRequired) *outMissingRequired = false;
    if (outMissingName) outMissingName->clear();
    if (outUnexpectedSerialized) *outUnexpectedSerialized = false;

    NSDictionary *declDict = (baseFn && [baseFn respondsToSelector:@selector(functionConstantsDictionary)])
                                 ? [baseFn functionConstantsDictionary]
                                 : nil;
    std::unordered_map<std::string, uint32_t> nameToIndex;
    if ([declDict isKindOfClass:[NSDictionary class]]) {
        for (id key in declDict) {
            id fcObj = declDict[key];
            if (![key isKindOfClass:[NSString class]] || !fcObj) continue;
            if ([fcObj respondsToSelector:@selector(index)]) {
                const NSUInteger idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(fcObj, @selector(index));
                nameToIndex[[static_cast<NSString *>(key) UTF8String]] = static_cast<uint32_t>(idx);
            }
        }
    }

    if (constantValues) {
        // 1. Primary authoritative path: query Apple's own MTLFunctionConstantValuesInternal
        //    reader for every declared MTLFunctionConstant so values set before bundle +load
        //    or via any private Apple API are never missed.
        std::unordered_map<uint32_t, NmAirFuncConstValue> merged;
        if ([declDict isKindOfClass:[NSDictionary class]] &&
            [constantValues respondsToSelector:@selector(constantValueWithFunctionConstant:)]) {
            for (id key in declDict) {
                id fcObj = declDict[key];
                if (!fcObj || ![fcObj respondsToSelector:@selector(index)] ||
                    ![fcObj respondsToSelector:@selector(type)]) {
                    continue;
                }
                const void *valPtr = [constantValues constantValueWithFunctionConstant:fcObj];
                if (!valPtr) continue;
                const uint32_t idx = static_cast<uint32_t>(
                    ((NSUInteger (*)(id, SEL))objc_msgSend)(fcObj, @selector(index)));
                const uint64_t mtlType = static_cast<uint64_t>(
                    ((NSUInteger (*)(id, SEL))objc_msgSend)(fcObj, @selector(type)));
                uint32_t nmType = 0u, packed = 0u, stride = 0u;
                if (a830::mtlDataTypeToNmAirFc(mtlType, &nmType, &packed, &stride)) {
                    NmAirFuncConstValue v{};
                    v.index = idx;
                    v.type  = nmType;
                    v.size  = packed;
                    std::memcpy(v.data, valPtr, packed);
                    merged[idx] = v;
                }
            }
        }
        // 2. Merge any extra bindings captured by our setter hooks (e.g. undeclared indices).
        A830FuncConstBox *box = a830GetOrCreateFcBox(constantValues, false);
        if (box) {
            std::vector<NmAirFuncConstValue> boxFcs;
            {
                std::lock_guard<std::mutex> g(box->_lock);
                box->_map.resolve(nameToIndex, boxFcs);
            }
            for (const auto &v : boxFcs) {
                if (merged.find(v.index) == merged.end()) {
                    merged[v.index] = v;
                }
            }
        }
        outFcs.reserve(merged.size());
        for (const auto &[idx, val] : merged) {
            (void)idx;
            outFcs.push_back(val);
        }
        std::sort(outFcs.begin(), outFcs.end(),
                  [](const NmAirFuncConstValue &a, const NmAirFuncConstValue &b) {
                      return a.index < b.index;
                  });
        // Detect if constantValues still carries serialized entries not resolved above.
        if (outFcs.empty() && [declDict isKindOfClass:[NSDictionary class]] && declDict.count > 0 &&
            [constantValues respondsToSelector:@selector(serializedConstantDataForFunction:dataSize:errorMessage:)]) {
            NSUInteger serSize = 0u;
            NSString *serErr = nil;
            void *serPtr = [constantValues serializedConstantDataForFunction:baseFn
                                                                    dataSize:&serSize
                                                                errorMessage:&serErr];
            if (serPtr) {
                if (serSize > 4u) {
                    if (outUnexpectedSerialized) *outUnexpectedSerialized = true;
                    const auto *b = static_cast<const uint8_t *>(serPtr);
                    char hex[65]{};
                    const size_t show = (serSize < 24u) ? serSize : 24u;
                    for (size_t i = 0u; i < show; ++i) {
                        std::snprintf(hex + i * 2u, 3u, "%02x", b[i]);
                    }
                    NSString *bn = [baseFn respondsToSelector:@selector(name)] ? [baseFn name] : @"?";
                    a830LogDiag("[A830DirectMetal] FC box empty but serialized=%lu fn=%s hex=%s",
                                static_cast<unsigned long>(serSize),
                                bn ? [bn UTF8String] : "?", hex);
                }
                std::free(serPtr);
            }
        }
    }

    if ([declDict isKindOfClass:[NSDictionary class]]) {
        for (id key in declDict) {
            id fcObj = declDict[key];
            if (!fcObj || ![fcObj respondsToSelector:@selector(required)] ||
                ![fcObj respondsToSelector:@selector(index)]) {
                continue;
            }
            const BOOL reqd = ((BOOL (*)(id, SEL))objc_msgSend)(fcObj, @selector(required));
            if (!reqd) continue;
            const uint32_t idx = static_cast<uint32_t>(
                ((NSUInteger (*)(id, SEL))objc_msgSend)(fcObj, @selector(index)));
            bool found = false;
            for (const auto &v : outFcs) {
                if (v.index == idx) { found = true; break; }
            }
            if (!found) {
                if (outMissingRequired) *outMissingRequired = true;
                if (outMissingName && [key isKindOfClass:[NSString class]]) {
                    *outMissingName = [static_cast<NSString *>(key) UTF8String];
                }
                break;
            }
        }
    }
}

// ---- Runtime Hooks for MTLFunctionConstantValuesInternal & _MTLLibrary ----
namespace {

using A830FcSetIdxIMP   = void (*)(id, SEL, const void *, MTLDataType, NSUInteger);
using A830FcSetRangeIMP = void (*)(id, SEL, const void *, MTLDataType, NSRange);
using A830FcSetNameIMP  = void (*)(id, SEL, const void *, MTLDataType, NSString *);
using A830FcResetIMP    = void (*)(id, SEL);
using A830CopyZoneIMP   = void *(*)(id, SEL, NSZone *);

using A830LibNewFnNameIMP           = void *(*)(id, SEL, NSString *);
using A830LibNewFnConstErrIMP       = void *(*)(id, SEL, NSString *, id, NSError * __autoreleasing *);
using A830LibNewFnConstPlErrIMP     = void *(*)(id, SEL, NSString *, id, id, NSError * __autoreleasing *);
using A830LibNewFnConstFcSpecErrIMP = void *(*)(id, SEL, NSString *, id, id, NSString *, NSError * __autoreleasing *);
using A830LibNewFnDescErrIMP        = void *(*)(id, SEL, id, NSError * __autoreleasing *);
using A830LibNewFnDescArchErrIMP    = void *(*)(id, SEL, id, id, NSError * __autoreleasing *);
using A830LibNewFnDescIntErrIMP     = void *(*)(id, SEL, id, id, id, NSError * __autoreleasing *);
using A830LibNewFnConstAsyncIMP     = void (*)(id, SEL, NSString *, id, void (^)(id<MTLFunction>, NSError *));
using A830LibNewFnConstPlAsyncIMP   = void (*)(id, SEL, NSString *, id, id, void (^)(id<MTLFunction>, NSError *));
using A830LibNewFnConstFcSpecAsyncIMP = void (*)(id, SEL, NSString *, id, id, NSString *, void (^)(id<MTLFunction>, NSError *));
using A830LibNewFnDescAsyncIMP      = void (*)(id, SEL, id, void (^)(id<MTLFunction>, NSError *));
using A830LibNewFnDescArchFcAsyncIMP = void (*)(id, SEL, id, id, id, void (^)(id<MTLFunction>, NSError *));

A830FcSetIdxIMP   sOrigFcSetIdx   = nullptr;
A830FcSetRangeIMP sOrigFcSetRange = nullptr;
A830FcSetNameIMP  sOrigFcSetName  = nullptr;
A830FcResetIMP    sOrigFcReset    = nullptr;
A830CopyZoneIMP   sOrigFcCopyZone = nullptr;

A830LibNewFnNameIMP             sOrigLibNewFnName             = nullptr;
A830LibNewFnConstErrIMP         sOrigLibNewFnConstErr         = nullptr;
A830LibNewFnConstPlErrIMP       sOrigLibNewFnConstPlErr       = nullptr;
A830LibNewFnConstPlErrIMP       sOrigLibNewFnConstFcErr       = nullptr;
A830LibNewFnConstFcSpecErrIMP   sOrigLibNewFnConstFcSpecErr   = nullptr;
A830LibNewFnDescErrIMP          sOrigLibNewFnDescErr          = nullptr;
A830LibNewFnDescArchErrIMP      sOrigLibNewFnDescArchErr      = nullptr;
A830LibNewFnDescIntErrIMP       sOrigLibNewFnDescIntErr       = nullptr;
A830LibNewFnConstAsyncIMP       sOrigLibNewFnConstAsync       = nullptr;
A830LibNewFnConstPlAsyncIMP     sOrigLibNewFnConstPlAsync     = nullptr;
A830LibNewFnConstFcSpecAsyncIMP sOrigLibNewFnConstFcSpecAsync = nullptr;
A830LibNewFnDescAsyncIMP        sOrigLibNewFnDescAsync        = nullptr;
A830LibNewFnDescArchFcAsyncIMP  sOrigLibNewFnDescArchFcAsync  = nullptr;

thread_local int  sFcRangeDepth   = 0;
thread_local bool sFcSingleCalled = false;

void a830HookFcSetIdx(id self, SEL _cmd, const void *value, MTLDataType type, NSUInteger index) {
    if (sFcRangeDepth > 0) sFcSingleCalled = true;
    if (sOrigFcSetIdx) sOrigFcSetIdx(self, _cmd, value, type, index);
    if (value) {
        A830FuncConstBox *box = a830GetOrCreateFcBox(self, true);
        if (box) {
            std::lock_guard<std::mutex> g(box->_lock);
            box->_map.setByIndex(value, static_cast<uint64_t>(type), static_cast<uint32_t>(index));
        }
    }
}

void a830HookFcSetRange(id self, SEL _cmd, const void *values, MTLDataType type, NSRange range) {
    const bool prevSingle = sFcSingleCalled;
    sFcSingleCalled = false;
    ++sFcRangeDepth;
    if (sOrigFcSetRange) sOrigFcSetRange(self, _cmd, values, type, range);
    --sFcRangeDepth;
    const bool delegatedToSingle = sFcSingleCalled;
    sFcSingleCalled = prevSingle;
    if (!delegatedToSingle && values && range.length > 0) {
        A830FuncConstBox *box = a830GetOrCreateFcBox(self, true);
        if (box) {
            std::lock_guard<std::mutex> g(box->_lock);
            box->_map.setRange(values, static_cast<uint64_t>(type),
                               static_cast<uint32_t>(range.location),
                               static_cast<uint32_t>(range.length));
        }
    }
}

void a830HookFcSetName(id self, SEL _cmd, const void *value, MTLDataType type, NSString *name) {
    if (sOrigFcSetName) sOrigFcSetName(self, _cmd, value, type, name);
    if (value && name && name.length > 0) {
        A830FuncConstBox *box = a830GetOrCreateFcBox(self, true);
        if (box) {
            std::lock_guard<std::mutex> g(box->_lock);
            box->_map.setByName(value, static_cast<uint64_t>(type), [name UTF8String]);
        }
    }
}

void a830HookFcReset(id self, SEL _cmd) {
    if (sOrigFcReset) sOrigFcReset(self, _cmd);
    A830FuncConstBox *box = a830GetOrCreateFcBox(self, false);
    if (box) {
        std::lock_guard<std::mutex> g(box->_lock);
        box->_map.reset();
    }
}

void *a830HookFcCopyZone(id self, SEL _cmd, NSZone *zone) {
    void *raw = sOrigFcCopyZone ? sOrigFcCopyZone(self, _cmd, zone) : nullptr;
    if (!raw) return nullptr;
    id cp = (__bridge_transfer id)raw;
    A830FuncConstBox *box = a830GetOrCreateFcBox(self, false);
    if (box) {
        objc_setAssociatedObject(cp, &kA830FcBoxAssocKey, [box a830Clone], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return (__bridge_retained void *)cp;
}

bool a830IsA830Library(id lib) {
    if (!lib || ![lib respondsToSelector:@selector(device)]) return false;
    id dev = ((id (*)(id, SEL))objc_msgSend)(lib, @selector(device));
    return dev && [dev isKindOfClass:[A830DirectMetalDevice class]];
}

// In-process specialization for _MTLLibrary backed by A830DirectMetalDevice:
// looks up the base MTLFunction locally from the MTLB (zero MTLCompilerService XPC)
// and snapshots resolved MTLFunctionConstantValues onto A830DirectMetalSpecializedFunction
// for nm_air_compile_cached().
id a830SpecializeFromLibrary(id lib,
                             NSString *name,
                             NSString *specializedName,
                             id constantValues,
                             BOOL applyConstants,
                             NSError * __autoreleasing *error,
                             bool *outHandled) {
    if (outHandled) *outHandled = false;
    if (!a830IsA830Library(lib) || !sOrigLibNewFnName || !name || name.length == 0) {
        return nil;
    }

    void *rawBase = sOrigLibNewFnName(lib, @selector(newFunctionWithName:), name);
    id base = rawBase ? (__bridge_transfer id)rawBase : nil;
    if (!base) {
        // Function not found by base name; let original implementation report exact error.
        return nil;
    }

    NSData *bc = [base respondsToSelector:@selector(bitcodeData)] ? [base bitcodeData] : nil;
    if (!bc || bc.length < 4) {
        return nil;
    }

    std::vector<NmAirFuncConstValue> fcs;
    bool missingReq = false;
    bool unexpectedSer = false;
    std::string missingName;
    if (applyConstants) {
        a830ResolveFuncConstants(base, constantValues, fcs, &missingReq, &missingName, &unexpectedSer);
    }

    if (unexpectedSer) {
        // ConstantValues held data not captured by public setters; fall back to orig.
        return nil;
    }

    if (outHandled) *outHandled = true;

    if (applyConstants && missingReq) {
        NSString *msg = [NSString stringWithFormat:@"Required function constant '%s' missing for '%@'",
                         missingName.empty() ? "?" : missingName.c_str(), name];
        a830LogDiag("[A830DirectMetal] specialize FAIL fn=%s: %s",
                    [name UTF8String], [msg UTF8String]);
        if (error) {
            *error = [NSError errorWithDomain:@"MTLLibraryErrorDomain"
                                         code:3 /* MTLLibraryErrorCompileFailure */
                                     userInfo:@{NSLocalizedDescriptionKey: msg}];
        }
        return nil;
    }

    const BOOL hasSpecName = (specializedName && specializedName.length > 0 &&
                              ![specializedName isEqualToString:name]);
    if (!hasSpecName && fcs.empty() && !constantValues) {
        return base;
    }

    NSString *effName = hasSpecName ? specializedName : name;
    return [[A830DirectMetalSpecializedFunction alloc] initWithBaseFunction:base
                                                                       name:effName
                                                              funcConstants:std::move(fcs)
                                                          hasConstantValues:(constantValues != nil)];
}

void *a830HookLibNewFnConstErr(id self, SEL _cmd, NSString *name, id vals,
                               NSError * __autoreleasing *error) {
    bool handled = false;
    id res = a830SpecializeFromLibrary(self, name, nil, vals, YES, error, &handled);
    if (handled) {
        return res ? (__bridge_retained void *)res : nullptr;
    }
    return sOrigLibNewFnConstErr ? sOrigLibNewFnConstErr(self, _cmd, name, vals, error) : nullptr;
}

void *a830HookLibNewFnConstPlErr(id self, SEL _cmd, NSString *name, id vals, id pipelineLib,
                                 NSError * __autoreleasing *error) {
    bool handled = false;
    id res = a830SpecializeFromLibrary(self, name, nil, vals, YES, error, &handled);
    if (handled) {
        return res ? (__bridge_retained void *)res : nullptr;
    }
    return sOrigLibNewFnConstPlErr ? sOrigLibNewFnConstPlErr(self, _cmd, name, vals, pipelineLib, error) : nullptr;
}

void *a830HookLibNewFnConstFcErr(id self, SEL _cmd, NSString *name, id vals, id fnCache,
                                 NSError * __autoreleasing *error) {
    bool handled = false;
    id res = a830SpecializeFromLibrary(self, name, nil, vals, YES, error, &handled);
    if (handled) {
        return res ? (__bridge_retained void *)res : nullptr;
    }
    return sOrigLibNewFnConstFcErr ? sOrigLibNewFnConstFcErr(self, _cmd, name, vals, fnCache, error) : nullptr;
}

void *a830HookLibNewFnConstFcSpecErr(id self, SEL _cmd, NSString *name, id vals, id fnCache,
                                     NSString *specName, NSError * __autoreleasing *error) {
    bool handled = false;
    id res = a830SpecializeFromLibrary(self, name, specName, vals, YES, error, &handled);
    if (handled) {
        return res ? (__bridge_retained void *)res : nullptr;
    }
    return sOrigLibNewFnConstFcSpecErr
               ? sOrigLibNewFnConstFcSpecErr(self, _cmd, name, vals, fnCache, specName, error)
               : nullptr;
}

void *a830HookLibNewFnDescErr(id self, SEL _cmd, id desc, NSError * __autoreleasing *error) {
    if (desc && a830IsA830Library(self)) {
        NSString *name = [desc respondsToSelector:@selector(name)] ? [desc name] : nil;
        NSString *spec = [desc respondsToSelector:@selector(specializedName)] ? [desc specializedName] : nil;
        id vals = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
        BOOL apply = [desc respondsToSelector:@selector(applyFunctionConstants)]
                         ? [desc applyFunctionConstants]
                         : YES;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, spec, vals, apply, error, &handled);
        if (handled) {
            return res ? (__bridge_retained void *)res : nullptr;
        }
    }
    return sOrigLibNewFnDescErr ? sOrigLibNewFnDescErr(self, _cmd, desc, error) : nullptr;
}

void *a830HookLibNewFnDescArchErr(id self, SEL _cmd, id desc, id destArchive,
                                  NSError * __autoreleasing *error) {
    if (desc && a830IsA830Library(self)) {
        NSString *name = [desc respondsToSelector:@selector(name)] ? [desc name] : nil;
        NSString *spec = [desc respondsToSelector:@selector(specializedName)] ? [desc specializedName] : nil;
        id vals = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
        BOOL apply = [desc respondsToSelector:@selector(applyFunctionConstants)]
                         ? [desc applyFunctionConstants]
                         : YES;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, spec, vals, apply, error, &handled);
        if (handled) {
            return res ? (__bridge_retained void *)res : nullptr;
        }
    }
    return sOrigLibNewFnDescArchErr ? sOrigLibNewFnDescArchErr(self, _cmd, desc, destArchive, error) : nullptr;
}

void *a830HookLibNewFnDescIntErr(id self, SEL _cmd, id desc, id destArchive, id fnCache,
                                 NSError * __autoreleasing *error) {
    if (desc && a830IsA830Library(self)) {
        NSString *name = [desc respondsToSelector:@selector(name)] ? [desc name] : nil;
        NSString *spec = [desc respondsToSelector:@selector(specializedName)] ? [desc specializedName] : nil;
        id vals = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
        BOOL apply = [desc respondsToSelector:@selector(applyFunctionConstants)]
                         ? [desc applyFunctionConstants]
                         : YES;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, spec, vals, apply, error, &handled);
        if (handled) {
            return res ? (__bridge_retained void *)res : nullptr;
        }
    }
    return sOrigLibNewFnDescIntErr
               ? sOrigLibNewFnDescIntErr(self, _cmd, desc, destArchive, fnCache, error)
               : nullptr;
}

void a830HookLibNewFnConstAsync(id self, SEL _cmd, NSString *name, id vals,
                                void (^handler)(id<MTLFunction>, NSError *)) {
    if (a830IsA830Library(self)) {
        NSError *err = nil;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, nil, vals, YES, &err, &handled);
        if (handled) {
            if (handler) handler(res, err);
            return;
        }
    }
    if (sOrigLibNewFnConstAsync) sOrigLibNewFnConstAsync(self, _cmd, name, vals, handler);
}

void a830HookLibNewFnConstPlAsync(id self, SEL _cmd, NSString *name, id vals, id pipelineLib,
                                  void (^handler)(id<MTLFunction>, NSError *)) {
    if (a830IsA830Library(self)) {
        NSError *err = nil;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, nil, vals, YES, &err, &handled);
        if (handled) {
            if (handler) handler(res, err);
            return;
        }
    }
    if (sOrigLibNewFnConstPlAsync) sOrigLibNewFnConstPlAsync(self, _cmd, name, vals, pipelineLib, handler);
}

void a830HookLibNewFnConstFcSpecAsync(id self, SEL _cmd, NSString *name, id vals, id fnCache,
                                      NSString *specName, void (^handler)(id<MTLFunction>, NSError *)) {
    if (a830IsA830Library(self)) {
        NSError *err = nil;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, specName, vals, YES, &err, &handled);
        if (handled) {
            if (handler) handler(res, err);
            return;
        }
    }
    if (sOrigLibNewFnConstFcSpecAsync) {
        sOrigLibNewFnConstFcSpecAsync(self, _cmd, name, vals, fnCache, specName, handler);
    }
}

void a830HookLibNewFnDescAsync(id self, SEL _cmd, id desc,
                               void (^handler)(id<MTLFunction>, NSError *)) {
    if (desc && a830IsA830Library(self)) {
        NSString *name = [desc respondsToSelector:@selector(name)] ? [desc name] : nil;
        NSString *spec = [desc respondsToSelector:@selector(specializedName)] ? [desc specializedName] : nil;
        id vals = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
        BOOL apply = [desc respondsToSelector:@selector(applyFunctionConstants)]
                         ? [desc applyFunctionConstants]
                         : YES;
        NSError *err = nil;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, spec, vals, apply, &err, &handled);
        if (handled) {
            if (handler) handler(res, err);
            return;
        }
    }
    if (sOrigLibNewFnDescAsync) sOrigLibNewFnDescAsync(self, _cmd, desc, handler);
}

void a830HookLibNewFnDescArchFcAsync(id self, SEL _cmd, id desc, id destArchive, id fnCache,
                                    void (^handler)(id<MTLFunction>, NSError *)) {
    if (desc && a830IsA830Library(self)) {
        NSString *name = [desc respondsToSelector:@selector(name)] ? [desc name] : nil;
        NSString *spec = [desc respondsToSelector:@selector(specializedName)] ? [desc specializedName] : nil;
        id vals = [desc respondsToSelector:@selector(constantValues)] ? [desc constantValues] : nil;
        BOOL apply = [desc respondsToSelector:@selector(applyFunctionConstants)]
                         ? [desc applyFunctionConstants]
                         : YES;
        NSError *err = nil;
        bool handled = false;
        id res = a830SpecializeFromLibrary(self, name, spec, vals, apply, &err, &handled);
        if (handled) {
            if (handler) handler(res, err);
            return;
        }
    }
    if (sOrigLibNewFnDescArchFcAsync) {
        sOrigLibNewFnDescArchFcAsync(self, _cmd, desc, destArchive, fnCache, handler);
    }
}

void a830InstallSpecializationHooks() {
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        // 1. Hook concrete MTLFunctionConstantValuesInternal setters + reset + copyWithZone:
        id fcProbe = [[MTLFunctionConstantValues alloc] init];
        Class fcCls = fcProbe ? object_getClass(fcProbe) : objc_getClass("MTLFunctionConstantValuesInternal");
        if (fcCls) {
            if (Method m = class_getInstanceMethod(fcCls, @selector(setConstantValue:type:atIndex:))) {
                sOrigFcSetIdx = reinterpret_cast<A830FcSetIdxIMP>(
                    method_setImplementation(m, reinterpret_cast<IMP>(a830HookFcSetIdx)));
            }
            if (Method m = class_getInstanceMethod(fcCls, @selector(setConstantValues:type:withRange:))) {
                sOrigFcSetRange = reinterpret_cast<A830FcSetRangeIMP>(
                    method_setImplementation(m, reinterpret_cast<IMP>(a830HookFcSetRange)));
            }
            if (Method m = class_getInstanceMethod(fcCls, @selector(setConstantValue:type:withName:))) {
                sOrigFcSetName = reinterpret_cast<A830FcSetNameIMP>(
                    method_setImplementation(m, reinterpret_cast<IMP>(a830HookFcSetName)));
            }
            if (Method m = class_getInstanceMethod(fcCls, @selector(reset))) {
                sOrigFcReset = reinterpret_cast<A830FcResetIMP>(
                    method_setImplementation(m, reinterpret_cast<IMP>(a830HookFcReset)));
            }
            if (Method m = class_getInstanceMethod(fcCls, @selector(copyWithZone:))) {
                sOrigFcCopyZone = reinterpret_cast<A830CopyZoneIMP>(
                    method_setImplementation(m, reinterpret_cast<IMP>(a830HookFcCopyZone)));
            }
        }

        // 2. Hook all _MTLLibrary specialization entry points (public + MPS/CoreImage SPIs)
        Class libCls = objc_getClass("_MTLLibrary");
        if (libCls) {
            if (Method m = class_getInstanceMethod(libCls, @selector(newFunctionWithName:))) {
                sOrigLibNewFnName = reinterpret_cast<A830LibNewFnNameIMP>(method_getImplementation(m));
            }
            if (sOrigLibNewFnName) {
                if (Method m = class_getInstanceMethod(libCls, @selector(newFunctionWithName:constantValues:error:))) {
                    sOrigLibNewFnConstErr = reinterpret_cast<A830LibNewFnConstErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithName:constantValues:pipelineLibrary:error:"))) {
                    sOrigLibNewFnConstPlErr = reinterpret_cast<A830LibNewFnConstPlErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstPlErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithName:constantValues:functionCache:error:"))) {
                    sOrigLibNewFnConstFcErr = reinterpret_cast<A830LibNewFnConstPlErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstFcErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithName:constantValues:functionCache:specializedName:error:"))) {
                    sOrigLibNewFnConstFcSpecErr = reinterpret_cast<A830LibNewFnConstFcSpecErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstFcSpecErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, @selector(newFunctionWithDescriptor:error:))) {
                    sOrigLibNewFnDescErr = reinterpret_cast<A830LibNewFnDescErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnDescErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithDescriptor:destinationArchive:error:"))) {
                    sOrigLibNewFnDescArchErr = reinterpret_cast<A830LibNewFnDescArchErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnDescArchErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newSpecializedFunctionWithDescriptorInternal:destinationArchive:functionCache:error:"))) {
                    sOrigLibNewFnDescIntErr = reinterpret_cast<A830LibNewFnDescIntErrIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnDescIntErr)));
                }
                if (Method m = class_getInstanceMethod(libCls, @selector(newFunctionWithName:constantValues:completionHandler:))) {
                    sOrigLibNewFnConstAsync = reinterpret_cast<A830LibNewFnConstAsyncIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstAsync)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithName:constantValues:pipelineLibrary:completionHandler:"))) {
                    sOrigLibNewFnConstPlAsync = reinterpret_cast<A830LibNewFnConstPlAsyncIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstPlAsync)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithName:constantValues:functionCache:specializedName:completionHandler:"))) {
                    sOrigLibNewFnConstFcSpecAsync = reinterpret_cast<A830LibNewFnConstFcSpecAsyncIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnConstFcSpecAsync)));
                }
                if (Method m = class_getInstanceMethod(libCls, @selector(newFunctionWithDescriptor:completionHandler:))) {
                    sOrigLibNewFnDescAsync = reinterpret_cast<A830LibNewFnDescAsyncIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnDescAsync)));
                }
                if (Method m = class_getInstanceMethod(libCls, sel_getUid("newFunctionWithDescriptor:destinationArchive:functionCache:completionHandler:"))) {
                    sOrigLibNewFnDescArchFcAsync = reinterpret_cast<A830LibNewFnDescArchFcAsyncIMP>(
                        method_setImplementation(m, reinterpret_cast<IMP>(a830HookLibNewFnDescArchFcAsync)));
                }
            }
        }
    });
}

} // anonymous namespace

@interface A830DirectMetalStitchedFunction : NSObject {
@public
    __weak A830DirectMetalDevice *_device;
    id                            _graph;
    a830::A830MpsDagGraph         _dagGraph;
    BOOL                          _hasDagGraph;
    NSArray                      *_functions;
    id                            _output;
    NSString                     *_name;
    NSString                     *_label;
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                         graph:(id)graph
                     functions:(NSArray *)functions
                        output:(id)output;
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                      dagGraph:(a830::A830MpsDagGraph)dagGraph
                     functions:(NSArray *)functions
                        output:(id)output;
@end

@implementation A830DirectMetalStitchedFunction
+ (void)initialize {
    if (self == [A830DirectMetalStitchedFunction class]) {
        attachProtocolIfPresent(self, "MTLFunction");
    }
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                         graph:(id)graph
                     functions:(NSArray *)functions
                        output:(id)output {
    self = [super init];
    if (!self) return nil;
    _device      = dev;
    _graph       = graph;
    _hasDagGraph = NO;
    _functions   = [functions copy];
    _output      = output;
    _name        = [[graph functionName] copy];
    return self;
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev
                      dagGraph:(a830::A830MpsDagGraph)dagGraph
                     functions:(NSArray *)functions
                        output:(id)output {
    self = [super init];
    if (!self) return nil;
    _device      = dev;
    _graph       = nil;
    _dagGraph    = std::move(dagGraph);
    _hasDagGraph = YES;
    _functions   = [functions copy];
    _output      = output;
    _name        = a830SafeNSString(_dagGraph.name.c_str(), @"mps_dag");
    return self;
}
- (id<MTLDevice>)device {
    if (_device) return reinterpret_cast<id<MTLDevice>>(_device);
    return [_output respondsToSelector:@selector(device)] ? [_output device] : nil;
}
- (NSString *)name { return _name; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSDictionary *)functionConstantsDictionary { return @{}; }
- (NSUInteger)functionType {
    if (_hasDagGraph) return 5; // MTLFunctionTypeVisible
    Class spiCls = NSClassFromString(@"MTLFunctionStitchingGraphSPI");
    return (spiCls && [_graph isKindOfClass:spiCls]) ? 3 : 5;
}
- (id)forwardingTargetForSelector:(SEL)sel { (void)sel; return _output; }
- (BOOL)respondsToSelector:(SEL)sel {
    return sel == @selector(device) || sel == @selector(name) || sel == @selector(label) ||
           sel == @selector(setLabel:) || sel == @selector(functionType) ||
           sel == @selector(functionConstantsDictionary) ||
           [_output respondsToSelector:sel];
}
- (BOOL)isKindOfClass:(Class)cls { return cls == [self class] || [_output isKindOfClass:cls]; }
- (BOOL)conformsToProtocol:(Protocol *)p { return [_output conformsToProtocol:p]; }
@end

@interface A830DirectMetalStitchedLibrary : NSObject {
@public
    __weak A830DirectMetalDevice *_device;
    NSArray  *_functions;
    NSString *_label;
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev functions:(NSArray *)functions;
@end

@implementation A830DirectMetalStitchedLibrary
+ (void)initialize {
    if (self == [A830DirectMetalStitchedLibrary class]) {
        attachProtocolIfPresent(self, "MTLLibrary");
    }
}
- (instancetype)initWithDevice:(A830DirectMetalDevice *)dev functions:(NSArray *)functions {
    self = [super init];
    if (!self) return nil;
    _device    = dev;
    _functions = [functions copy];
    return self;
}
- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSInteger)type { return 0; }
- (NSString *)installName { return nil; }
- (NSArray<NSString *> *)functionNames { return [_functions valueForKey:@"name"]; }
- (id<MTLFunction>)newFunctionWithName:(NSString *)name {
    for (id fn in _functions) {
        if ([[fn name] isEqualToString:name]) return fn;
    }
    return nil;
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc error:(NSError **)error {
    id<MTLFunction> fn = [self newFunctionWithName:desc.name];
    if (!fn) {
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                     userInfo:@{NSLocalizedDescriptionKey: @"stitched function not found"}];
        }
        return nil;
    }
    if (desc.constantValues || (desc.specializedName && desc.specializedName.length > 0)) {
        std::vector<NmAirFuncConstValue> fcs;
        a830ResolveFuncConstants(fn, desc.constantValues, fcs, nullptr, nullptr, nullptr);
        NSString *eff = (desc.specializedName && desc.specializedName.length > 0) ? desc.specializedName : desc.name;
        if (!fcs.empty() || ![eff isEqualToString:fn.name]) {
            return reinterpret_cast<id<MTLFunction>>(
                [[A830DirectMetalSpecializedFunction alloc] initWithBaseFunction:fn
                                                                            name:eff
                                                                   funcConstants:std::move(fcs)
                                                               hasConstantValues:(desc.constantValues != nil)]);
        }
    }
    return fn;
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc
                          destinationArchive:(id)archive
                                       error:(NSError **)error {
    (void)archive;
    return [self newFunctionWithDescriptor:desc error:error];
}
- (id<MTLFunction>)newSpecializedFunctionWithDescriptorInternal:(MTLFunctionDescriptor *)desc
                                             destinationArchive:(id)archive
                                                  functionCache:(id)fnCache
                                                          error:(NSError **)error {
    (void)archive; (void)fnCache;
    return [self newFunctionWithDescriptor:desc error:error];
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)vals error:(NSError **)error {
    id<MTLFunction> fn = [self newFunctionWithName:name];
    if (!fn) {
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                     userInfo:@{NSLocalizedDescriptionKey: @"stitched function not found"}];
        }
        return nil;
    }
    if (vals) {
        std::vector<NmAirFuncConstValue> fcs;
        a830ResolveFuncConstants(fn, vals, fcs, nullptr, nullptr, nullptr);
        if (!fcs.empty()) {
            return reinterpret_cast<id<MTLFunction>>(
                [[A830DirectMetalSpecializedFunction alloc] initWithBaseFunction:fn
                                                                            name:name
                                                                   funcConstants:std::move(fcs)
                                                               hasConstantValues:YES]);
        }
    }
    return fn;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                        constantValues:(MTLFunctionConstantValues *)vals
                         functionCache:(id)fnCache
                                 error:(NSError **)error {
    (void)fnCache;
    return [self newFunctionWithName:name constantValues:vals error:error];
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name
                        constantValues:(MTLFunctionConstantValues *)vals
                         functionCache:(id)fnCache
                       specializedName:(NSString *)specName
                                 error:(NSError **)error {
    (void)fnCache;
    if (specName && specName.length > 0) {
        MTLFunctionDescriptor *d = [MTLFunctionDescriptor new];
        d.name = name;
        d.specializedName = specName;
        d.constantValues = vals;
        return [self newFunctionWithDescriptor:d error:error];
    }
    return [self newFunctionWithName:name constantValues:vals error:error];
}
- (void)newFunctionWithName:(NSString *)name
             constantValues:(MTLFunctionConstantValues *)vals
          completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithName:name constantValues:vals error:&err];
    if (handler) handler(fn, err);
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc
                completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithDescriptor:desc error:&err];
    if (handler) handler(fn, err);
}
@end

struct A830StitchStorage {
    std::string                      symbolName;
    std::vector<std::string>         calleeNames;
    std::vector<std::vector<NmAirStitchArg>> nodeArgs;
    std::vector<std::vector<uint32_t>> nodeDeps;
    std::vector<NmAirStitchNode>     nodes;
    std::vector<NmAirStitchInput>    inputs;
    std::deque<std::string>          fnNames;
    std::deque<std::string>          fnEntryNames;
    std::vector<NSData *>            fnBitcodes;
    std::deque<std::vector<NmAirFuncConstValue>> fnFcs;
    std::vector<NmAirLinkedFunction> fns;
    uint32_t                         outputNodeIndex = 0u;
};

struct A830LinkedCompileStorage {
    std::deque<std::string>          linkedNames;
    std::deque<std::string>          linkedEntryNames;
    std::vector<NSData *>            linkedBitcodes;
    std::deque<std::vector<NmAirFuncConstValue>> linkedFcs;
    std::vector<NmAirLinkedFunction> linked;
    std::deque<A830StitchStorage>    stitchKeep;
    std::vector<NmAirStitchGraph>    stitched;
};

static bool a830AppendStitchGraph(A830DirectMetalStitchedFunction *sf, A830LinkedCompileStorage &st) {
    if (!sf || !sf->_name) return false;
    if (!sf->_hasDagGraph && !sf->_graph) return false;

    st.stitchKeep.emplace_back();
    A830StitchStorage &ss = st.stitchKeep.back();
    ss.symbolName = [sf->_name UTF8String];

    if (sf->_hasDagGraph) {
        const auto &dg = sf->_dagGraph;
        if (dg.nodes.empty()) {
            st.stitchKeep.pop_back();
            return false;
        }
        ss.outputNodeIndex = dg.outputNodeIndex;
        ss.calleeNames.reserve(dg.nodes.size());
        ss.nodeArgs.resize(dg.nodes.size());
        ss.nodes.resize(dg.nodes.size());
        for (size_t k = 0u; k < dg.nodes.size(); ++k) {
            const auto &dn = dg.nodes[k];
            ss.calleeNames.push_back(dn.calleeName);
            auto &avec = ss.nodeArgs[k];
            avec.reserve(dn.args.size());
            for (const auto &a : dn.args) {
                avec.push_back(NmAirStitchArg{ a.isInput ? 1u : 0u, a.index });
            }
            ss.nodes[k].callee_name = ss.calleeNames.back().c_str();
            ss.nodes[k].args        = avec.empty() ? nullptr : avec.data();
            ss.nodes[k].arg_count   = static_cast<uint32_t>(avec.size());
        }
    } else {
        id graph = sf->_graph;
        Class graphSpiCls = NSClassFromString(@"MTLFunctionStitchingGraphSPI");
        Class earlyRetCls = NSClassFromString(@"MTLFunctionStitchingEarlyReturnNode");
        Class inTexCls    = NSClassFromString(@"MTLFunctionStitchingInputTexture");
        Class inSmpCls    = NSClassFromString(@"MTLFunctionStitchingInputSampler");
        Class inBufCls    = NSClassFromString(@"MTLFunctionStitchingInputBufferAddress");
        Class inBufRawCls = NSClassFromString(@"MTLFunctionStitchingInputBuffer");
        Class inTidCls    = NSClassFromString(@"MTLFunctionStitchingBuiltinThreadPositionInGrid");
        const BOOL isKernelSpi = (graphSpiCls && [graph isKindOfClass:graphSpiCls]);

        NSMutableArray *list = [NSMutableArray array];
        NSArray *gnodes = [graph respondsToSelector:@selector(nodes)] ? [graph nodes] : nil;
        if (gnodes) [list addObjectsFromArray:gnodes];
        id outNode = [graph respondsToSelector:@selector(outputNode)] ? [graph outputNode] : nil;
        if (outNode && [list indexOfObjectIdenticalTo:outNode] == NSNotFound) {
            [list addObject:outNode];
        }
        if (list.count == 0) {
            st.stitchKeep.pop_back();
            return false;
        }
        if (isKernelSpi && outNode == nil) {
            ss.outputNodeIndex = UINT32_MAX;
        } else {
            ss.outputNodeIndex = outNode ? static_cast<uint32_t>([list indexOfObjectIdenticalTo:outNode])
                                         : static_cast<uint32_t>(list.count - 1);
        }
        ss.calleeNames.reserve(list.count);
        ss.nodeArgs.resize(list.count);
        ss.nodeDeps.resize(list.count);
        ss.nodes.resize(list.count);
        NSMutableArray *spiInputObjs = [NSMutableArray array];

        for (NSUInteger k = 0; k < list.count; ++k) {
            id node = list[k];
            const BOOL isEarly = (earlyRetCls && [node isKindOfClass:earlyRetCls]);
            NSArray *args = nil;
            if (isEarly) {
                id cond = [node respondsToSelector:@selector(condition)]
                              ? ((id (*)(id, SEL))objc_msgSend)(node, @selector(condition)) : nil;
                if (!cond) {
                    st.stitchKeep.pop_back();
                    return false;
                }
                ss.calleeNames.emplace_back();
                args = @[cond];
            } else {
                NSString *cname = [node respondsToSelector:@selector(name)] ? [node name] : nil;
                if (!cname || cname.length == 0) {
                    st.stitchKeep.pop_back();
                    return false;
                }
                ss.calleeNames.emplace_back([cname UTF8String]);
                args = [node respondsToSelector:@selector(arguments)] ? [node arguments] : nil;
            }
            auto &avec = ss.nodeArgs[k];
            avec.reserve(args ? args.count : 0);
            for (id arg in args) {
                NSUInteger at = [list indexOfObjectIdenticalTo:arg];
                if (at != NSNotFound) {
                    avec.push_back(NmAirStitchArg{ 0u, static_cast<uint32_t>(at) });
                } else if (!isKernelSpi && [arg respondsToSelector:@selector(argumentIndex)]) {
                    const NSUInteger idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(arg, @selector(argumentIndex));
                    avec.push_back(NmAirStitchArg{ 1u, static_cast<uint32_t>(idx) });
                } else if (isKernelSpi && !isEarly) {
                    NSUInteger idx = [spiInputObjs indexOfObjectIdenticalTo:arg];
                    if (idx == NSNotFound) {
                        NmAirStitchInput inp{};
                        if (inTexCls && [arg isKindOfClass:inTexCls]) {
                            inp.kind = NM_AIR_STITCH_INPUT_TEXTURE;
                        } else if (inSmpCls && [arg isKindOfClass:inSmpCls]) {
                            inp.kind = NM_AIR_STITCH_INPUT_SAMPLER;
                        } else if ((inBufCls && [arg isKindOfClass:inBufCls]) ||
                                   (inBufRawCls && [arg isKindOfClass:inBufRawCls])) {
                            inp.kind = NM_AIR_STITCH_INPUT_BUFFER_ADDRESS;
                            if ([arg respondsToSelector:sel_getUid("byteOffset")]) {
                                inp.byte_offset = ((NSUInteger (*)(id, SEL))objc_msgSend)(arg, sel_getUid("byteOffset"));
                            }
                            if ([arg respondsToSelector:sel_getUid("dereference")]) {
                                inp.dereference = ((BOOL (*)(id, SEL))objc_msgSend)(arg, sel_getUid("dereference")) ? 1u : 0u;
                            }
                        } else if (inTidCls && [arg isKindOfClass:inTidCls]) {
                            inp.kind = NM_AIR_STITCH_INPUT_THREAD_POSITION;
                        } else if ([arg respondsToSelector:@selector(argumentIndex)]) {
                            // Fallback for mixed input nodes if any
                            const NSUInteger aidx = ((NSUInteger (*)(id, SEL))objc_msgSend)(arg, @selector(argumentIndex));
                            avec.push_back(NmAirStitchArg{ 1u, static_cast<uint32_t>(aidx) });
                            continue;
                        } else {
                            st.stitchKeep.pop_back();
                            return false;
                        }
                        if (inp.kind != NM_AIR_STITCH_INPUT_THREAD_POSITION) {
                            inp.binding = static_cast<uint32_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(arg, sel_getUid("bindIndex")));
                        }
                        idx = spiInputObjs.count;
                        [spiInputObjs addObject:arg];
                        ss.inputs.push_back(inp);
                    }
                    avec.push_back(NmAirStitchArg{ 1u, static_cast<uint32_t>(idx) });
                } else {
                    st.stitchKeep.pop_back();
                    return false;
                }
            }
            NSArray *after = [node respondsToSelector:@selector(controlDependencies)]
                                 ? [node controlDependencies] : nil;
            auto &dvec = ss.nodeDeps[k];
            if (after && after.count > 0) {
                dvec.reserve(after.count);
                for (id dep in after) {
                    NSUInteger dat = [list indexOfObjectIdenticalTo:dep];
                    if (dat == NSNotFound || dat >= list.count) {
                        st.stitchKeep.pop_back();
                        return false;
                    }
                    dvec.push_back(static_cast<uint32_t>(dat));
                }
            }
            ss.nodes[k] = NmAirStitchNode{};
            ss.nodes[k].callee_name       = isEarly ? nullptr : ss.calleeNames.back().c_str();
            ss.nodes[k].args              = avec.empty() ? nullptr : avec.data();
            ss.nodes[k].arg_count         = static_cast<uint32_t>(avec.size());
            ss.nodes[k].is_early_return   = isEarly ? 1u : 0u;
            ss.nodes[k].control_deps      = dvec.empty() ? nullptr : dvec.data();
            ss.nodes[k].control_dep_count = static_cast<uint32_t>(dvec.size());
        }
    }

    if (sf->_functions) {
        ss.fnBitcodes.reserve(sf->_functions.count);
        ss.fns.reserve(sf->_functions.count);
        for (id fn in sf->_functions) {
            if ([fn isMemberOfClass:[A830DirectMetalStitchedFunction class]]) {
                a830AppendStitchGraph(reinterpret_cast<A830DirectMetalStitchedFunction *>(fn), st);
                continue;
            }
            NSData *bc = nil;
            std::string entryName, pubName;
            const NmAirFuncConstValue *fcs = nullptr;
            uint32_t fcCount = 0u;
            a830ExtractFunctionCompileInputs(fn, &bc, entryName, pubName, &fcs, &fcCount);
            if (!bc || bc.length < 4 || pubName.empty()) continue;
            ss.fnNames.push_back(std::move(pubName));
            ss.fnEntryNames.push_back(entryName.empty() ? ss.fnNames.back() : std::move(entryName));
            ss.fnBitcodes.push_back(bc);
            NmAirLinkedFunction lf{};
            lf.symbol_name   = ss.fnNames.back().c_str();
            lf.bitcode_bytes = reinterpret_cast<const uint8_t *>(bc.bytes);
            lf.bitcode_size  = bc.length;
            lf.entry_name    = ss.fnEntryNames.back().c_str();
            if (fcs && fcCount > 0u) {
                ss.fnFcs.emplace_back(fcs, fcs + fcCount);
                lf.func_constants      = ss.fnFcs.back().data();
                lf.func_constant_count = fcCount;
            }
            ss.fns.push_back(lf);
        }
    }
    NmAirStitchGraph sg{};
    sg.symbol_name       = ss.symbolName.c_str();
    sg.nodes             = ss.nodes.data();
    sg.node_count        = static_cast<uint32_t>(ss.nodes.size());
    sg.output_node_index = ss.outputNodeIndex;
    sg.functions         = ss.fns.empty() ? nullptr : ss.fns.data();
    sg.function_count    = static_cast<uint32_t>(ss.fns.size());
    sg.inputs            = ss.inputs.empty() ? nullptr : ss.inputs.data();
    sg.input_count       = static_cast<uint32_t>(ss.inputs.size());
    st.stitched.push_back(sg);
    return true;
}

static void a830PopulateLinkedAndStitched(id linkedObj, id<MTLFunction> entryFn,
                                          A830LinkedCompileStorage &st, NmAirCompileRequest &req) {
    if (entryFn && [entryFn isMemberOfClass:[A830DirectMetalStitchedFunction class]]) {
        if (!a830AppendStitchGraph(reinterpret_cast<A830DirectMetalStitchedFunction *>(entryFn), st)) {
            A830DirectMetalStitchedFunction *sf = reinterpret_cast<A830DirectMetalStitchedFunction *>(entryFn);
            a830LogDiag("[A830DirectMetal] WARN: a830AppendStitchGraph failed for %s\n",
                        sf->_name ? sf->_name.UTF8String : "?");
        }
    }
    if (linkedObj) {
        NSMutableArray *all = [NSMutableArray array];
        if ([linkedObj respondsToSelector:@selector(functions)]) {
            NSArray *a = [linkedObj functions];
            if (a) [all addObjectsFromArray:a];
        }
        if ([linkedObj respondsToSelector:@selector(privateFunctions)]) {
            NSArray *a = [linkedObj privateFunctions];
            if (a) [all addObjectsFromArray:a];
        }
        if ([linkedObj respondsToSelector:@selector(binaryFunctions)]) {
            NSArray *a = [linkedObj binaryFunctions];
            if (a) [all addObjectsFromArray:a];
        }
        if ([linkedObj respondsToSelector:@selector(groups)]) {
            NSDictionary *g = [linkedObj groups];
            for (id k in g) {
                NSArray *a = g[k];
                if ([a isKindOfClass:[NSArray class]]) [all addObjectsFromArray:a];
            }
        }
        for (id fn in all) {
            if ([fn isMemberOfClass:[A830DirectMetalStitchedFunction class]]) {
                A830DirectMetalStitchedFunction *sf = reinterpret_cast<A830DirectMetalStitchedFunction *>(fn);
                if (a830AppendStitchGraph(sf, st)) {
                    st.linkedNames.emplace_back([sf->_name UTF8String]);
                    NmAirLinkedFunction lf{};
                    lf.symbol_name = st.linkedNames.back().c_str();
                    lf.entry_name  = lf.symbol_name;
                    st.linked.push_back(lf);
                }
                continue;
            }
            NSData *bc = nil;
            std::string entryName, pubName;
            const NmAirFuncConstValue *fcs = nullptr;
            uint32_t fcCount = 0u;
            a830ExtractFunctionCompileInputs(fn, &bc, entryName, pubName, &fcs, &fcCount);
            if (!bc || bc.length < 4 || pubName.empty()) continue;
            st.linkedNames.push_back(std::move(pubName));
            st.linkedEntryNames.push_back(entryName.empty() ? st.linkedNames.back() : std::move(entryName));
            st.linkedBitcodes.push_back(bc);
            NmAirLinkedFunction lf{};
            lf.symbol_name   = st.linkedNames.back().c_str();
            lf.bitcode_bytes = reinterpret_cast<const uint8_t *>(bc.bytes);
            lf.bitcode_size  = bc.length;
            lf.entry_name    = st.linkedEntryNames.back().c_str();
            if (fcs && fcCount > 0u) {
                st.linkedFcs.emplace_back(fcs, fcs + fcCount);
                lf.func_constants      = st.linkedFcs.back().data();
                lf.func_constant_count = fcCount;
            }
            st.linked.push_back(lf);
        }
    }
    if (!st.linked.empty()) {
        req.linked_functions      = st.linked.data();
        req.linked_function_count = static_cast<uint32_t>(st.linked.size());
    }
    if (!st.stitched.empty()) {
        req.stitched_functions      = st.stitched.data();
        req.stitched_function_count = static_cast<uint32_t>(st.stitched.size());
    }
}

@interface NSObject (A830MetalReflectionSPI)
- (id)initWithName:(NSString *)name access:(NSUInteger)access isActive:(BOOL)active
     locationIndex:(NSUInteger)index arraySize:(NSUInteger)length
          dataType:(NSUInteger)type textureType:(NSUInteger)textureType
    isDepthTexture:(BOOL)depth;
- (id)initWithName:(NSString *)name type:(NSUInteger)type access:(NSUInteger)access
          isActive:(BOOL)active locationIndex:(NSUInteger)index
         arraySize:(NSUInteger)length dataType:(NSUInteger)dataType
       pixelFormat:(NSUInteger)format aluType:(NSUInteger)aluType
  isConstantBuffer:(BOOL)constant dataSize:(NSUInteger)size alignment:(NSUInteger)alignment;
- (id)initWithName:(NSString *)name type:(NSUInteger)type access:(NSUInteger)access
          isActive:(BOOL)active locationIndex:(NSUInteger)index
         arraySize:(NSUInteger)length dataType:(NSUInteger)dataType
          dataSize:(NSUInteger)size alignment:(NSUInteger)alignment;
- (id)initWithName:(NSString *)name type:(NSUInteger)type access:(NSUInteger)access
             index:(NSUInteger)index active:(BOOL)active arrayLength:(NSUInteger)length;
- (void)setIsArgument:(BOOL)isArgument;
@end

@interface A830DirectMetalComputeReflection : MTLComputePipelineReflection {
    NSArray *_bindings;
}
- (instancetype)initWithBindings:(NSArray *)bindings;
@end

@implementation A830DirectMetalComputeReflection
- (instancetype)initWithBindings:(NSArray *)bindings {
    self = [super init];
    if (self) {
        _bindings = bindings ? [bindings copy] : @[];
    }
    return self;
}
- (NSArray *)bindings { return _bindings; }
- (NSArray *)arguments { return _bindings; }
@end

@interface A830DirectMetalRenderReflection : MTLRenderPipelineReflection {
    NSArray *_vertexBindings;
    NSArray *_fragmentBindings;
}
- (instancetype)initWithVertexBindings:(NSArray *)vb fragmentBindings:(NSArray *)fb;
@end

@implementation A830DirectMetalRenderReflection
- (instancetype)initWithVertexBindings:(NSArray *)vb fragmentBindings:(NSArray *)fb {
    self = [super init];
    if (self) {
        _vertexBindings = vb ? [vb copy] : @[];
        _fragmentBindings = fb ? [fb copy] : @[];
    }
    return self;
}
- (NSArray *)vertexBindings { return _vertexBindings; }
- (NSArray *)vertexArguments { return _vertexBindings; }
- (NSArray *)fragmentBindings { return _fragmentBindings; }
- (NSArray *)fragmentArguments { return _fragmentBindings; }
@end

static NSArray *a830BuildReflectionBindings(const NmAirReflection &r) {
    NSMutableArray *arr = [NSMutableArray arrayWithCapacity:r.binding_count];
    if (!r.bindings || r.binding_count == 0u) return arr;
    Class texCls = objc_getClass("MTLTextureBindingInternal");
    Class bufCls = objc_getClass("MTLBufferBindingInternal");
    Class tgCls  = objc_getClass("MTLThreadgroupMemoryBindingInternal");
    Class bndCls = objc_getClass("MTLBindingInternal");

    for (uint32_t i = 0u; i < r.binding_count; ++i) {
        const NmAirBinding &b = r.bindings[i];
        // Skip internal synthetic compiler bindings that are not user MSL parameters.
        if (b.kind == NM_AIR_BIND_INLINE_SAMPLER ||
            b.kind == NM_AIR_BIND_FRAMEBUFFER_FETCH ||
            b.kind == NM_AIR_BIND_ARGBUF_TP_PTR ||
            b.kind == NM_AIR_BIND_TEX_MIP_TABLE) {
            continue;
        }
        if (std::strcmp(b.name, "__nm_buf_va_table") == 0 ||
            std::strcmp(b.name, "__nm_tex_mip_table") == 0) {
            continue;
        }

        NSString *name = nil;
        if (b.name[0] != '\0') {
            name = a830SafeNSString(b.name, nil);
        }
        if (!name) {
            const char *pfx = "arg";
            if (b.kind == NM_AIR_BIND_TEXTURE) pfx = "texture";
            else if (b.kind == NM_AIR_BIND_SAMPLER) pfx = "sampler";
            else if (b.kind == NM_AIR_BIND_BUFFER_THREADGROUP) pfx = "threadgroup";
            else if (b.kind == NM_AIR_BIND_IMAGEBLOCK) pfx = "imageblock";
            else pfx = "buffer";
            name = [NSString stringWithFormat:@"%s_%u", pfx, b.metal_index];
        }

        // Metal MTLBindingAccess: ReadOnly=0, ReadWrite=1, WriteOnly=2
        NSUInteger access = 0u;
        const bool canR = (b.access & NM_AIR_ACCESS_READ) != 0u;
        const bool canW = (b.access & NM_AIR_ACCESS_WRITE) != 0u;
        if (canR && canW) access = 1u;
        else if (canW && !canR) access = 2u;
        else access = 0u;

        id obj = nil;
        if (b.kind == NM_AIR_BIND_TEXTURE && texCls) {
            NSUInteger tt = MTLTextureType2D;
            switch (b.tex_dim) {
                case 1u: tt = b.tex_array ? MTLTextureType1DArray : MTLTextureType1D; break;
                case 2u: tt = b.tex_array ? MTLTextureType2DArray : MTLTextureType2D; break;
                case 3u: tt = MTLTextureType3D; break;
                case 4u: tt = b.tex_array ? MTLTextureTypeCubeArray : MTLTextureTypeCube; break;
                case 5u: tt = MTLTextureTypeTextureBuffer; break;
                case 6u: tt = b.tex_array ? MTLTextureType2DMultisampleArray : MTLTextureType2DMultisample; break;
                default: tt = MTLTextureType2D; break;
            }
            obj = [[texCls alloc] initWithName:name
                                        access:access
                                      isActive:YES
                                 locationIndex:b.metal_index
                                     arraySize:1u
                                      dataType:MTLDataTypeFloat
                                   textureType:tt
                                isDepthTexture:NO];
        } else if ((b.kind == NM_AIR_BIND_BUFFER_DEVICE ||
                    b.kind == NM_AIR_BIND_BUFFER_CONSTANT ||
                    b.kind == NM_AIR_BIND_ARGUMENT_BUFFER ||
                    b.kind == NM_AIR_BIND_VISIBLE_FN_TABLE) && bufCls) {
            const BOOL isConst = (b.kind == NM_AIR_BIND_BUFFER_CONSTANT || b.address_space == 2u) ? YES : NO;
            const NSUInteger sz = b.buffer_size ? b.buffer_size : b.type_size;
            const NSUInteger align = (sz >= 16u) ? 16u : ((sz >= 4u) ? 4u : 1u);
            obj = [[bufCls alloc] initWithName:name
                                          type:MTLBindingTypeBuffer
                                        access:access
                                      isActive:YES
                                 locationIndex:b.metal_index
                                     arraySize:1u
                                      dataType:MTLDataTypeNone
                                   pixelFormat:0u
                                       aluType:0u
                              isConstantBuffer:isConst
                                      dataSize:sz
                                     alignment:align];
        } else if (b.kind == NM_AIR_BIND_BUFFER_THREADGROUP && tgCls) {
            const NSUInteger sz = b.buffer_size ? b.buffer_size : b.type_size;
            obj = [[tgCls alloc] initWithName:name
                                         type:MTLBindingTypeThreadgroupMemory
                                       access:1u
                                     isActive:YES
                                locationIndex:b.metal_index
                                    arraySize:1u
                                     dataType:MTLDataTypeNone
                                     dataSize:sz
                                    alignment:16u];
        } else if ((b.kind == NM_AIR_BIND_SAMPLER || b.kind == NM_AIR_BIND_IMAGEBLOCK) && bndCls) {
            const NSUInteger btype = (b.kind == NM_AIR_BIND_SAMPLER) ? MTLBindingTypeSampler : 17u /* Imageblock */;
            obj = [[bndCls alloc] initWithName:name
                                          type:btype
                                        access:access
                                         index:b.metal_index
                                        active:YES
                                   arrayLength:1u];
        }
        if (obj) {
            if ([obj respondsToSelector:@selector(setIsArgument:)]) {
                [obj setIsArgument:YES];
            }
            [arr addObject:obj];
        }
    }
    return arr;
}

// =========================================================================
// 13a. Reused Snapdragon-Hackintosh MetalPackStore + AirCompilerPool + LargeStackWorker
// =========================================================================
static constexpr const char *kA830SharedRootPackDir = "/private/var/db/a830-air-cache/pack";

static bool a830AirPoolCreateCb(uint32_t chipId, NmAirCompiler **outCompiler, void * /*ctx*/) {
    return nm_air_compiler_create(chipId, outCompiler) == NM_AIR_OK && (*outCompiler != nullptr);
}

static void a830AirPoolDestroyCb(NmAirCompiler *compiler, void * /*ctx*/) {
    if (compiler) nm_air_compiler_destroy(compiler);
}

static dispatch_queue_t a830AirCompileQueue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INITIATED, 0);
        q = dispatch_queue_create("com.a830direct.air.compile", attr);
    });
    return q;
}

static x1e_metal_cache::LargeStackWorker sA830SlotStackWorkers[x1e_air_pool::AirCompilerPool<NmAirCompiler>::kMaxWorkers] = {
    X1E_LARGE_STACK_WORKER_INIT, X1E_LARGE_STACK_WORKER_INIT,
    X1E_LARGE_STACK_WORKER_INIT, X1E_LARGE_STACK_WORKER_INIT,
    X1E_LARGE_STACK_WORKER_INIT, X1E_LARGE_STACK_WORKER_INIT,
    X1E_LARGE_STACK_WORKER_INIT, X1E_LARGE_STACK_WORKER_INIT,
};

struct A830CompilePackHandles {
    x1e_metal_cache::CacheTarget     target;
    x1e_metal_cache::MetalPackStore *writablePack;
    x1e_metal_cache::MetalPackStore *sysSeedPack;
    bool                             isRootSharedPack;
    std::string                      writablePackDir;
    std::atomic<uint64_t>            packHits;
    std::atomic<uint64_t>            seedHits;
    std::atomic<uint64_t>            compileMisses;
};

static A830CompilePackHandles *a830GetPackHandles(void) {
    static A830CompilePackHandles *sHandles = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        sHandles = new A830CompilePackHandles{};
        sHandles->writablePack     = nullptr;
        sHandles->sysSeedPack      = nullptr;
        sHandles->isRootSharedPack = false;
        sHandles->packHits.store(0ULL, std::memory_order_relaxed);
        sHandles->seedHits.store(0ULL, std::memory_order_relaxed);
        sHandles->compileMisses.store(0ULL, std::memory_order_relaxed);

        x1e_metal_cache::CacheEnvInputs in{};
        const char *disableEnv = std::getenv("A830_DISABLE_DISK_CACHE");
        in.disable_disk_cache = (disableEnv && disableEnv[0] == '1');
        const char *dirEnv = std::getenv("A830_AIR_CACHE_DIR");
        if (dirEnv && dirEnv[0] != '\0') {
            in.explicit_cache_dir.assign(dirEnv);
        }
        in.euid = ::geteuid();
        in.uid  = ::getuid();
        in.pid  = static_cast<unsigned long>(::getpid());
        char osBuf[128]{};
        size_t osLen = sizeof(osBuf) - 1u;
        if (::sysctlbyname("kern.osversion", osBuf, &osLen, nullptr, 0) == 0 && osLen > 0u) {
            osBuf[osLen] = '\0';
            in.os_version.assign(osBuf);
        } else {
            in.os_version = "ios26";
        }
        char darwinCache[PATH_MAX]{};
        if (::confstr(_CS_DARWIN_USER_CACHE_DIR, darwinCache, sizeof(darwinCache)) > 0 && darwinCache[0] != '\0') {
            in.darwin_cache_dir.assign(darwinCache);
        }
        NSArray<NSString *> *caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES);
        if (caches.count > 0 && caches[0].UTF8String) {
            in.user_caches_dir.assign(caches[0].UTF8String);
        }
        NSString *tmpDir = NSTemporaryDirectory();
        if (tmpDir && tmpDir.length > 0 && tmpDir.UTF8String) {
            in.tmp_dir.assign(tmpDir.UTF8String);
        }
        NSBundle *mb = [NSBundle mainBundle];
        if (mb.bundleIdentifier && mb.bundleIdentifier.UTF8String) {
            in.main_bundle_id.assign(mb.bundleIdentifier.UTF8String);
            in.enclosing_bundle_id = x1e_metal_cache::derive_enclosing_bundle_id_fallback(in.main_bundle_id);
        }
        // Persistent root-shared cache on K90 survives reboots and seeds SpringBoard/apps
        if (in.euid == 0u || in.euid == 88u) {
            (void)::mkdir("/private/var/db/a830-air-cache", 0755);
            (void)::chmod("/private/var/db/a830-air-cache", 0755);
            in.windowserver_root = "/private/var/db/a830-air-cache";
        }

        sHandles->target = x1e_metal_cache::select_cache_target(in);

        // Prefer zero-mmap flock MetalPackStore in every writable mode (zero mkdir/rename churn)
        std::string packDir;
        if (sHandles->target.mode == x1e_metal_cache::CacheMode::WindowServerDir) {
            (void)::mkdir(kA830SharedRootPackDir, 0755);
            (void)::chmod(kA830SharedRootPackDir, 0755);
            packDir = kA830SharedRootPackDir;
            sHandles->isRootSharedPack = true;
        } else if (sHandles->target.mode == x1e_metal_cache::CacheMode::MetalPack &&
                   !sHandles->target.pack_dir.empty()) {
            packDir = sHandles->target.pack_dir;
        } else if ((sHandles->target.mode == x1e_metal_cache::CacheMode::Dir ||
                    sHandles->target.mode == x1e_metal_cache::CacheMode::TmpDir ||
                    sHandles->target.mode == x1e_metal_cache::CacheMode::ExplicitDir) &&
                   !sHandles->target.air_dir.empty()) {
            packDir = sHandles->target.air_dir;
        }

        if (!packDir.empty()) {
            sHandles->writablePackDir = packDir;
            sHandles->writablePack = new x1e_metal_cache::MetalPackStore(packDir, "functions0", /*read_only=*/false);
        }
        if (!sHandles->isRootSharedPack && sHandles->target.mode != x1e_metal_cache::CacheMode::Disabled) {
            if (::access(kA830SharedRootPackDir, R_OK | X_OK) == 0) {
                sHandles->sysSeedPack = new x1e_metal_cache::MetalPackStore(
                    kA830SharedRootPackDir, "functions0", /*read_only=*/true);
            }
        }
    });
    return sHandles;
}

static inline uint64_t a830AirIdleTeardownNs(uint64_t defaultNs) {
    const char *env = std::getenv("A830_AIR_COMPILER_IDLE_MS");
    if (env && env[0] != '\0') {
        char *endp = nullptr;
        unsigned long long ms = std::strtoull(env, &endp, 10);
        if (endp && endp != env && ms >= 10ULL && ms <= 600000ULL) {
            return ms * 1000000ULL;
        }
    }
    return defaultNs ? defaultNs : (60000ULL * 1000000ULL);
}

static void a830ArmAirPoolTeardown(A830DirectMetalDevice *dev, uint64_t delayNs) {
    if (!dev || delayNs == 0ULL) return;
    __weak A830DirectMetalDevice *weakDev = dev;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(delayNs)),
                   a830AirCompileQueue(), ^{
        A830DirectMetalDevice *strongDev = weakDev;
        if (!strongDev || !strongDev->_airCompilerPoolReady) return;
        uint64_t rearmNs = 0ULL;
        const uint32_t destroyed = strongDev->_airCompilerPool.teardownIdle(
            clock_gettime_nsec_np(CLOCK_UPTIME_RAW),
            a830AirIdleTeardownNs(strongDev->_airIdleTeardownNs), &rearmNs);
        if (destroyed > 0u) {
            malloc_zone_pressure_relief(nullptr, 0);
        }
        if (rearmNs > 0ULL) {
            a830ArmAirPoolTeardown(strongDev, rearmNs);
        }
    });
}

// Process-local negative cache for compile requests refused by nm_air_compile
// (verbatim pattern from Snapdragon-Hackintosh NativeMetal-x1e-fix-compile-budget.patch).
static std::mutex gA830AirFailedLock;
static std::unordered_map<std::string, NmAirStatus> &a830AirFailedKeys(void) {
    static auto *keys = new std::unordered_map<std::string, NmAirStatus>();
    return *keys;
}
static bool a830AirFailedBefore(const NmAirCacheKey &key, NmAirStatus *outSt) {
    std::lock_guard<std::mutex> hold(gA830AirFailedLock);
    auto &m = a830AirFailedKeys();
    auto it = m.find(std::string(reinterpret_cast<const char *>(key.bytes), sizeof(key.bytes)));
    if (it == m.end()) return false;
    if (outSt) *outSt = it->second;
    return true;
}
static void a830AirNoteFailure(const NmAirCacheKey &key, NmAirStatus st) {
    std::lock_guard<std::mutex> hold(gA830AirFailedLock);
    auto &m = a830AirFailedKeys();
    if (m.size() < 1024u) {
        m.emplace(std::string(reinterpret_cast<const char *>(key.bytes), sizeof(key.bytes)), st);
    }
}

static NmAirStatus a830CompileAirPooled(A830DirectMetalDevice *dev,
                                        const NmAirCompileRequest *req,
                                        NmAirCompiledShader *outShader,
                                        int *outCacheHit) {
    if (outCacheHit) *outCacheHit = 0;
    if (!dev || !dev->_airCompilerPoolReady || !req || !outShader) {
        return NM_AIR_ERR_INVALID_ARGUMENT;
    }
    std::memset(outShader, 0, sizeof(*outShader));

    A830CompilePackHandles *ph = a830GetPackHandles();
    const bool captureDebug = (req->flags & (NM_AIR_FLAG_CAPTURE_DISASM | NM_AIR_FLAG_CAPTURE_NIR)) != 0u;
    NmAirCacheKey key{};
    bool haveKey = false;
    if (!captureDebug) {
        haveKey = (nm_air_cache_compute_key(NM_AIR_CHIP_ADRENO_830, req, &key) == NM_AIR_OK);
    }

    // 0. Process-local negative cache: never re-run a multi-ms compile that already failed in this process.
    NmAirStatus prevFail = NM_AIR_OK;
    if (haveKey && a830AirFailedBefore(key, &prevFail)) {
        outShader->error_detail_utf8 = strdup("cached prior compile failure");
        return prevFail;
    }

    // 1. Fast zero-mmap flock MetalPackStore lookup (zero compiler init on warm boot!)
    if (haveKey && ph && ph->writablePack) {
        std::vector<uint8_t> blob;
        if (ph->writablePack->load(key.bytes, blob)) {
            if (nm_air_cache_decode_blob(blob.data(), blob.size(), NM_AIR_CHIP_ADRENO_830, &key, outShader) == NM_AIR_CACHE_HIT) {
                ph->packHits.fetch_add(1ULL, std::memory_order_relaxed);
                if (outCacheHit) *outCacheHit = 1;
                return NM_AIR_OK;
            }
        }
    }
    // 2. Read-only shared system seed pack (SpringBoard/apps reuse backboardd pre-warmed shaders)
    if (haveKey && ph && ph->sysSeedPack) {
        std::vector<uint8_t> blob;
        if (ph->sysSeedPack->load(key.bytes, blob)) {
            if (nm_air_cache_decode_blob(blob.data(), blob.size(), NM_AIR_CHIP_ADRENO_830, &key, outShader) == NM_AIR_CACHE_HIT) {
                ph->seedHits.fetch_add(1ULL, std::memory_order_relaxed);
                if (outCacheHit) *outCacheHit = 1;
                return NM_AIR_OK;
            }
        }
    }

    // 3. Cold compile via lock-striped AirCompilerPool + per-slot persistent 16 MiB LargeStackWorker
    auto lease = dev->_airCompilerPool.acquire(NM_AIR_CHIP_ADRENO_830, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    if (!lease.valid()) {
        return NM_AIR_ERR_BACKEND_UNAVAILABLE;
    }

    struct CompileJob {
        NmAirCompiler             *compiler;
        const NmAirCompileRequest *req;
        NmAirCompiledShader       *out;
        NmAirStatus                status;
    } job{ lease.compiler, req, outShader, NM_AIR_ERR_IR3_COMPILE_FAILED };

    const uint32_t workerIdx = static_cast<uint32_t>(lease.slot) %
                               x1e_air_pool::AirCompilerPool<NmAirCompiler>::kMaxWorkers;
    x1e_metal_cache::large_stack_worker_run(
        &sA830SlotStackWorkers[workerIdx],
        [](void *arg) {
            auto *j = static_cast<CompileJob *>(arg);
            j->status = nm_air_compile(j->compiler, j->req, j->out);
        },
        &job,
        x1e_metal_cache::kLargeStackDefaultBytes);

    bool needArmTeardown = false;
    dev->_airCompilerPool.release(lease, clock_gettime_nsec_np(CLOCK_UPTIME_RAW), &needArmTeardown);
    if (needArmTeardown) {
        a830ArmAirPoolTeardown(dev, a830AirIdleTeardownNs(dev->_airIdleTeardownNs));
    }
    if (job.status != NM_AIR_OK) {
        malloc_zone_pressure_relief(nullptr, 0);
    }

    if (job.status != NM_AIR_OK && haveKey &&
        job.status != NM_AIR_ERR_BACKEND_UNAVAILABLE &&
        job.status != NM_AIR_ERR_OUT_OF_MEMORY) {
        a830AirNoteFailure(key, job.status);
    }

    if (job.status == NM_AIR_OK) {
        if (ph) ph->compileMisses.fetch_add(1ULL, std::memory_order_relaxed);
        if (haveKey && ph && ph->writablePack) {
            uint8_t *blob = nullptr;
            size_t blobSz = 0u;
            if (nm_air_cache_encode_blob(&key, outShader, &blob, &blobSz) == NM_AIR_CACHE_STORED &&
                blob && blobSz > 0u) {
                const auto storeSt = ph->writablePack->store(key.bytes, blob, blobSz);
                std::free(blob);
                if (ph->isRootSharedPack &&
                    (storeSt == x1e_metal_cache::PackStoreStatus::Stored ||
                     storeSt == x1e_metal_cache::PackStoreStatus::AlreadyPresent)) {
                    static std::atomic<bool> sChmodDone{false};
                    if (!sChmodDone.exchange(true, std::memory_order_acq_rel)) {
                        (void)::chmod((ph->writablePackDir + "/functions0.data").c_str(), 0644);
                        (void)::chmod((ph->writablePackDir + "/functions0.list").c_str(), 0644);
                    }
                }
            }
        }
    }
    return job.status;
}

@implementation A830DirectMetalDevice

+ (void)load {
    a830InstallSpecializationHooks();
}

+ (void)initialize {
    if (self == [A830DirectMetalDevice class]) {
        attachProtocolIfPresent(self, "MTLDevice");
        attachProtocolIfPresent(self, "MTLDeviceSPI");
        a830InstallSpecializationHooks();
    }
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port {
    attachProtocolIfPresent([self class], "MTLDeviceSPI");
    a830InstallSpecializationHooks();
    self = [super init];
    if (!self) return nil;

    auto &io = a830::iokit::api();
    _acceleratorService = port;
    if (_acceleratorService && io.loaded()) {
        if (io.retain) io.retain(_acceleratorService);
        if (io.getRegId) io.getRegId(_acceleratorService, &_registryID);
    }
    if (_registryID == 0ULL) _registryID = 0xA8300001ULL;

    // Disable CoreAnimation proprietary Apple lossless IOSurface compression in-process
    // so CA uses uncompressed linear surfaces (and our explicit SM8750 UBWC 5.0 path).
    CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse,
                             kCFPreferencesCurrentApplication);

    _targetArch.target  = 0ULL;
    _targetArch.version = 0u;
    _targetArch.name    = "a830direct";
    _allocatedBytes.store(0ULL, std::memory_order_relaxed);
    _primaryNextFence.store(1ULL, std::memory_order_relaxed);
    _backingTable = [NSMapTable strongToWeakObjectsMapTable];

    // When instantiated directly via NSBundle (outside Metal's MTLAddDevice()),
    // _MTLDevice's init does not populate _limits, _featureQueries, or the GPU
    // family table. Invoke Apple's own _MTLDevice helpers idempotently so all
    // 64 limits (maxTextureWidth2D, maxArgumentBufferSamplerCount, etc.),
    // feature queries, and supportsFamily: match featureProfile=4 identically!
    const bool needsManualInit = ![reinterpret_cast<id<MTLDevice>>(self) supportsFamily:MTLGPUFamilyApple1];
    if (needsManualInit) {
        const char *initSels[] = {
            "initLimits",
            "initFeatureQueries",
            "initGPUFamilySupport",
        };
        for (const char *sn : initSels) {
            SEL s = sel_getUid(sn);
            if ([self respondsToSelector:s]) {
                ((void (*)(id, SEL))objc_msgSend)(self, s);
            }
        }
    }

    // Open A830DirectService once per device; kernel grants RB0 by real display
    // entitlement (single-owner) and returns the task's authoritative XNU
    // phys_footprint Jetsam limit (works for BOTH apps AND system daemons!).
    const char *progName = getprogname();
    kern_return_t lastKr = KERN_SUCCESS;
    if (io.loaded()) {
        io_service_t svc = io.getService(0, io.matching("A830DirectService"));
        if (svc) {
            lastKr = io.open(svc, mach_task_self(), 0, &_boConn);
            io.release(svc);
            if (_boConn) {
                A830CreateContextReq creq{};
                creq.flags      = A830_CTX_PRIO_NORMAL; // Kernel grants RB0 by real task entitlement
                creq.ring_slots = A830_SUBMIT_RING_SLOTS;
                A830CreateContextReply crep{};
                size_t crsz = sizeof(crep);
                kern_return_t kr = io.callStruct(_boConn, A830_METHOD_CREATE_CONTEXT, &creq, sizeof(creq), &crep, &crsz);
                lastKr = kr;
                if (kr == KERN_SUCCESS && crep.ctx_handle != 0u) {
                    _boCtxHandle = crep.ctx_handle;
                    _boCtxReply  = crep;
                }
                A830QueryCapsReply caps{};
                size_t capSz = sizeof(caps);
                if (io.callStruct(_boConn, A830_METHOD_QUERY_CAPS, nullptr, 0, &caps, &capSz) == KERN_SUCCESS) {
                    if ((caps.cap_flags & A830_CAP_GPU_COHERENT) != 0u) _gpuCoherent = YES;
                    if ((caps.cap_flags & A830_CAP_UBWC5_SCANOUT) != 0u) _ubwc5ScanoutCapable = YES;
                }
            }
        }
    }
    if (!_boConn || _boCtxHandle == 0u) {
        fprintf(stderr, "[A830DirectMetal] init FAIL prog=%s pid=%d conn=0x%x ctx=%u kr=0x%x\n",
                progName ? progName : "?", (int)getpid(), (unsigned)_boConn, _boCtxHandle, (unsigned)lastKr);
        return nil;
    }

    // Derive per-process memory budgets purely from XNU's authoritative Jetsam
    // phys_footprint limit (zero process-name special-casing!).
    const uint64_t kMemLim = static_cast<uint64_t>(_boCtxReply.memlimit_mb) << 20;
    _procMemLimitBytes = kMemLim ? kMemLim : a830QueryProcessMemoryLimitBytes();
    const bool tightMemBudget = (_procMemLimitBytes > 0ULL && _procMemLimitBytes <= (256ULL << 20));
    if (_procMemLimitBytes > 0ULL) {
        uint64_t bp = _procMemLimitBytes / 16ULL;
        if (bp < (4ULL << 20))   bp = (4ULL << 20);
        if (bp > (128ULL << 20)) bp = (128ULL << 20);
        _boPoolMaxBytes   = bp;
        _boPoolMaxEntries = (bp <= (16ULL << 20)) ? 32u : 384u;

        uint64_t ip = _procMemLimitBytes / 12ULL;
        if (ip < (8ULL << 20))  ip = (8ULL << 20);
        if (ip > (96ULL << 20)) ip = (96ULL << 20);
        _iosurfIdleMaxBytes   = ip;
        _iosurfIdleMaxEntries = (ip <= (16ULL << 20)) ? 4u : 32u;
    } else {
        _boPoolMaxBytes       = (192ULL << 20);
        _boPoolMaxEntries     = 384u;
        _iosurfIdleMaxBytes   = (128ULL << 20);
        _iosurfIdleMaxEntries = 32u;
    }
    _airIdleTeardownNs = tightMemBudget ? (5000ULL * 1000000ULL) : (60000ULL * 1000000ULL);

    // Initialize lock-striped Gen8 AIR compiler pool (lazy slot creation, idle reclaim)
    // + Seatbelt-sandbox-safe zero-mmap flock MetalPackStore (reused verbatim from Snapdragon-Hackintosh).
    const char *workersEnv = std::getenv("A830_AIR_COMPILER_WORKERS");
    const uint32_t poolWorkers = (workersEnv && workersEnv[0] != '\0')
        ? x1e_air_pool::AirCompilerPool<NmAirCompiler>::parseWorkerCount(workersEnv)
        : (tightMemBudget ? 1u : x1e_air_pool::AirCompilerPool<NmAirCompiler>::kDefaultWorkers);
    _airCompilerPoolReady = _airCompilerPool.init(poolWorkers, &a830AirPoolCreateCb, &a830AirPoolDestroyCb, nullptr) ? YES : NO;

    // Universal OS memory-pressure handler (WARN/CRITICAL purges BO pool, idle IOSurface cache & AIR workers)
    _memPressureSource = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
        DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
        a830AirCompileQueue());
    if (_memPressureSource) {
        __weak A830DirectMetalDevice *weakSelf = self;
        dispatch_source_set_event_handler(_memPressureSource, ^{
            A830DirectMetalDevice *strongSelf = weakSelf;
            if (!strongSelf || !strongSelf->_memPressureSource) return;
            const dispatch_source_memorypressure_flags_t fl =
                dispatch_source_get_data(strongSelf->_memPressureSource);
            [strongSelf a830HandleMemoryPressure:fl];
        });
        dispatch_resume(_memPressureSource);
    }

    A830CompilePackHandles *ph = a830GetPackHandles();
    if (ph && !ph->writablePackDir.empty()) {
        _airCacheDir = ph->writablePackDir;
    }
    fprintf(stderr, "[A830DirectMetal] ready prog=%s pid=%d hwCtx=%u prio=%s coherent=%d memLim=%lluMiB cache=%s(%s) workers=%u\n",
            progName ? progName : "?", (int)getpid(), _boCtxReply.hw_ctx_id,
            (_boCtxReply.hw_ctx_id == 1u) ? "RB0" : "RB1", _gpuCoherent ? 1 : 0,
            static_cast<unsigned long long>(_procMemLimitBytes >> 20),
            ph ? ph->target.mode_name() : "none",
            _airCacheDir.empty() ? "none" : _airCacheDir.c_str(),
            poolWorkers);
    return self;
}

- (void)a830HandleMemoryPressure:(dispatch_source_memorypressure_flags_t)flags {
    const bool critical = (flags & DISPATCH_MEMORYPRESSURE_CRITICAL) != 0u;
    // 1. Drain BO pool (100% on CRITICAL, 50% on WARN)
    std::vector<A830BoAllocation> evictBos;
    {
        std::lock_guard<std::mutex> g(_boPoolLock);
        const uint64_t targetBytes = critical ? 0ULL : (_boPoolBytes / 2ULL);
        while (!_boPool.empty() && _boPoolBytes > targetBytes) {
            A830BoAllocation old = _boPool.front();
            _boPool.erase(_boPool.begin());
            _boPoolBytes = (_boPoolBytes >= old.sizeBytes) ? (_boPoolBytes - old.sizeBytes) : 0ULL;
            evictBos.push_back(old);
        }
    }
    for (auto &bo : evictBos) a830FreeBo(_boConn, _boCtxHandle, bo);

    // 2. Drain idle IOSurface cache entries (all idle on CRITICAL, non-UBWC5 idle on WARN)
    std::vector<A830CachedIOSurfaceEntry> evictSurfs;
    {
        std::lock_guard<std::mutex> g(_iosurfCacheLock);
        for (size_t i = _iosurfCache.size(); i > 0u; --i) {
            auto &e = _iosurfCache[i - 1u];
            if (e.liveRefs == 0u && (critical || !e.ubwc5Bound)) {
                evictSurfs.push_back(e);
                _iosurfCache.erase(_iosurfCache.begin() + static_cast<ptrdiff_t>(i - 1u));
            }
        }
    }
    for (auto &ev : evictSurfs) {
        a830FreeBo(_boConn, _boCtxHandle, ev.bo);
        if (ev.surf) CFRelease(ev.surf);
    }

    // 3. Reclaim idle AIR compiler workers & Mesa malloc zones
    if (_airCompilerPoolReady) {
        uint64_t rearmNs = 0ULL;
        (void)_airCompilerPool.teardownIdle(clock_gettime_nsec_np(CLOCK_UPTIME_RAW), 0ULL, &rearmNs);
    }
    malloc_zone_pressure_relief(nullptr, 0);
}

static inline uint64_t a830BoBucketSize(uint64_t alignedSize) {
    // 23 geometric size classes (4 KiB .. 32 MiB) so animating QuartzCore offscreen
    // blur/folder RTs (including full-screen 1206x2622 RGBA16F = 25.3 MiB) hit the BO pool ~99%.
    static constexpr uint64_t kBuckets[] = {
        4ULL << 10,   8ULL << 10,  16ULL << 10,  32ULL << 10,
        64ULL << 10,  96ULL << 10, 128ULL << 10, 192ULL << 10,
        256ULL << 10, 384ULL << 10, 512ULL << 10, 768ULL << 10,
        1ULL << 20,   1536ULL << 10, 2ULL << 20, 3ULL << 20,
        4ULL << 20,   6ULL << 20,   8ULL << 20,  12ULL << 20,
        16ULL << 20,  24ULL << 20,  32ULL << 20
    };
    for (uint64_t b : kBuckets) {
        if (alignedSize <= b) return b;
    }
    return alignedSize;
}

static inline uint32_t a830PoolKeyFlags(uint32_t flags) {
    // Kernel handleBoAlloc only distinguishes CPU_MAP and READ_ONLY; UBWC5 private RTs
    // and TILE6_3/Linear private RTs share identical physical GPU-only BOs.
    return flags & (A830_BO_CPU_MAP | A830_BO_READ_ONLY);
}

- (BOOL)a830AcquirePooledBo:(uint64_t)sizeBytes
                      flags:(uint32_t)flags
                       conn:(io_connect_t)conn
                  ctxHandle:(uint32_t)ctxHandle
                   zeroInit:(BOOL)zeroInit
                      outBo:(A830BoAllocation *)outBo {
    if (!outBo) return NO;
    *outBo = A830BoAllocation{};
    const uint64_t alignedSize = (sizeBytes + 4095ULL) & ~4095ULL;
    if (alignedSize == 0ULL) return NO;
    const bool usePool = (conn == _boConn && ctxHandle == _boCtxHandle);
    const uint64_t bucketSize = usePool ? a830BoBucketSize(alignedSize) : alignedSize;
    const uint32_t poolFlags  = a830PoolKeyFlags(flags);

    auto tryPopFromPool = [&]() -> bool {
        std::lock_guard<std::mutex> g(_boPoolLock);
        size_t bestIdx = SIZE_MAX;
        uint64_t bestSz = UINT64_MAX;
        for (size_t i = _boPool.size(); i > 0; --i) {
            const A830BoAllocation &cand = _boPool[i - 1u];
            if (a830PoolKeyFlags(cand.allocFlags) == poolFlags &&
                cand.sizeBytes >= alignedSize &&
                cand.sizeBytes <= bucketSize) {
                if (cand.sizeBytes < bestSz) {
                    bestSz = cand.sizeBytes;
                    bestIdx = i - 1u;
                    if (bestSz == bucketSize) break;
                }
            }
        }
        if (bestIdx == SIZE_MAX) return false;
        *outBo = _boPool[bestIdx];
        _boPool.erase(_boPool.begin() + static_cast<ptrdiff_t>(bestIdx));
        _boPoolBytes = (_boPoolBytes >= outBo->sizeBytes) ? (_boPoolBytes - outBo->sizeBytes) : 0ULL;
        return true;
    };

    if (usePool) {
        bool hit = tryPopFromPool();
        if (!hit) {
            // Reclaim retired resources from primary queue BEFORE falling back to BO_ALLOC syscall,
            // so frame N's retired transient RTs recycle immediately into frame N+1!
            A830DirectMetalCommandQueue *pq = _primaryQueue;
            if (pq && [pq reapRetiredResources] > 0u) {
                hit = tryPopFromPool();
            }
        }
        if (hit) {
            if (zeroInit && outBo->cpuPtr) {
                std::memset(outBo->cpuPtr, 0, static_cast<size_t>(sizeBytes));
            }
            if (a830ProfEnabled()) gA830Prof.boPoolHits.fetch_add(1ULL, std::memory_order_relaxed);
            return YES;
        }
    }
    const uint64_t at0 = a830ProfEnabled() ? nowNs() : 0ULL;
    const bool ok = a830AllocBo(conn, ctxHandle, bucketSize, flags, *outBo);
    if (at0) {
        gA830Prof.boAllocCalls.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.boAllocNs.fetch_add(nowNs() - at0, std::memory_order_relaxed);
    }
    return ok ? YES : NO;
}

- (void)a830ReleasePooledBo:(A830BoAllocation &)bo
                       conn:(io_connect_t)conn
                  ctxHandle:(uint32_t)ctxHandle {
    if (bo.handle == 0ULL) return;
    static constexpr uint64_t kMaxSingleBoBytes = 32ULL << 20;  // 32 MiB (covers 1206x2622 RGBA16F)
    const uint64_t maxPoolBytes   = _boPoolMaxBytes;
    const size_t   maxPoolEntries = _boPoolMaxEntries;
    if (conn == _boConn && ctxHandle == _boCtxHandle &&
        bo.sizeBytes > 0ULL && bo.sizeBytes <= kMaxSingleBoBytes &&
        bo.sizeBytes <= maxPoolBytes) {
        std::vector<A830BoAllocation> evict;
        {
            std::lock_guard<std::mutex> g(_boPoolLock);
            while ((!_boPool.empty()) &&
                   (_boPool.size() >= maxPoolEntries || _boPoolBytes + bo.sizeBytes > maxPoolBytes)) {
                A830BoAllocation old = _boPool.front();
                _boPool.erase(_boPool.begin());
                _boPoolBytes = (_boPoolBytes >= old.sizeBytes) ? (_boPoolBytes - old.sizeBytes) : 0ULL;
                evict.push_back(old);
            }
            _boPool.push_back(bo);
            _boPoolBytes += bo.sizeBytes;
            bo = A830BoAllocation{};
        }
        for (auto &old : evict) {
            a830FreeBo(conn, ctxHandle, old);
        }
        return;
    }
    a830FreeBo(conn, ctxHandle, bo);
}

- (BOOL)a830AcquireIOSurfaceBo:(IOSurfaceRef)surface
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                         outBo:(A830BoAllocation *)outBo
                      outCached:(BOOL *)outCached {
    return [self a830AcquireIOSurfaceBo:surface conn:conn ctxHandle:ctxHandle
                                  outBo:outBo outCached:outCached outLayout:nullptr];
}

- (BOOL)a830AcquireIOSurfaceBo:(IOSurfaceRef)surface
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                         outBo:(A830BoAllocation *)outBo
                      outCached:(BOOL *)outCached
                      outLayout:(A830ImportedSurfaceLayout *)outLayout {
    if (outCached) *outCached = NO;
    if (outLayout) *outLayout = A830ImportedSurfaceLayout{};
    if (!surface || !outBo) return NO;
    static constexpr uint64_t kMaxCacheSingleBytes = 32ULL << 20; // 32 MiB
    const uint32_t sid = IOSurfaceGetID(surface);
    const uint64_t allocSz = static_cast<uint64_t>(IOSurfaceGetAllocSize(surface));
    if (conn != _boConn || ctxHandle != _boCtxHandle || sid == 0u || allocSz == 0ULL || allocSz > kMaxCacheSingleBytes) {
        return a830ImportIOSurfaceBo(conn, ctxHandle, surface, 0u, *outBo, outLayout) ? YES : NO;
    }
    const uint32_t curEpoch = (_primaryQueue && _primaryQueue->_stat)
        ? __atomic_load_n(&_primaryQueue->_stat->layout_epoch, __ATOMIC_ACQUIRE)
        : 0u;
    {
        std::lock_guard<std::mutex> g(_iosurfCacheLock);
        for (auto &e : _iosurfCache) {
            if (e.surfId == sid && e.allocSize == allocSz) {
                if (curEpoch == 0u || e.observedLayoutEpoch != curEpoch) {
                    break; // Global layout_epoch changed -> refresh authoritative layout from kernel
                }
                e.liveRefs++;
                e.lastUseSeq = ++_iosurfCacheSeq;
                *outBo = e.bo;
                if (outLayout) *outLayout = e.kernelLayout;
                if (outCached) *outCached = YES;
                return YES;
            }
        }
    }
    A830BoAllocation imported{};
    A830ImportedSurfaceLayout importedLayout{};
    if (!a830ImportIOSurfaceBo(conn, ctxHandle, surface, 0u, imported, &importedLayout)) {
        return NO;
    }
    const uint32_t postEpoch = (_primaryQueue && _primaryQueue->_stat)
        ? __atomic_load_n(&_primaryQueue->_stat->layout_epoch, __ATOMIC_ACQUIRE)
        : curEpoch;
    const uint32_t importedKind = a830_surface_layout_kind(importedLayout.modifier);
    std::vector<A830CachedIOSurfaceEntry> evicted;
    {
        std::lock_guard<std::mutex> g(_iosurfCacheLock);
        for (auto &e : _iosurfCache) {
            if (e.surfId == sid && e.allocSize == allocSz) {
                e.liveRefs++;
                e.lastUseSeq          = ++_iosurfCacheSeq;
                e.kernelLayout        = importedLayout;
                e.observedLayoutEpoch = postEpoch;
                e.ubwc5Bound          = (importedKind != A830_SURFACE_LAYOUT_LINEAR);
                e.ubwc5Active         = (importedKind == A830_SURFACE_LAYOUT_UBWC5);
                e.ubwc5Initialized    = e.ubwc5Active;
                *outBo = e.bo;
                if (outLayout) *outLayout = importedLayout;
                if (outCached) *outCached = YES;
                // Release our duplicate import outside the lock
                A830CachedIOSurfaceEntry dup{};
                dup.bo = imported;
                evicted.push_back(dup);
                goto finish_evict;
            }
        }
        CFRetain(surface);
        A830CachedIOSurfaceEntry entry{};
        entry.surfId              = sid;
        entry.allocSize           = allocSz;
        entry.surf                = surface;
        entry.bo                  = imported;
        entry.kernelLayout        = importedLayout;
        entry.observedLayoutEpoch = postEpoch;
        entry.liveRefs            = 1u;
        entry.lastUseSeq          = ++_iosurfCacheSeq;
        entry.ubwc5Bound          = (importedKind != A830_SURFACE_LAYOUT_LINEAR);
        entry.ubwc5Active         = (importedKind == A830_SURFACE_LAYOUT_UBWC5);
        entry.ubwc5Initialized    = entry.ubwc5Active;
        _iosurfCache.push_back(entry);
        *outBo = imported;
        if (outLayout) *outLayout = importedLayout;
        if (outCached) *outCached = YES;
        const size_t   maxIdleEntries = _iosurfIdleMaxEntries;
        const uint64_t maxIdleBytes   = _iosurfIdleMaxBytes;
        static constexpr size_t kMaxIdlePinnedUbwc5 = 8u;
        for (;;) {
            size_t idleCnt = 0u;
            uint64_t idleBytes = 0ULL;
            size_t oldestIdx = SIZE_MAX;
            uint64_t oldestSeq = UINT64_MAX;
            size_t pinnedIdleCnt = 0u;
            size_t oldestPinnedIdx = SIZE_MAX;
            uint64_t oldestPinnedSeq = UINT64_MAX;
            for (size_t i = 0u; i < _iosurfCache.size(); ++i) {
                if (_iosurfCache[i].liveRefs == 0u) {
                    if (_iosurfCache[i].ubwc5Bound) {
                        pinnedIdleCnt++;
                        if (_iosurfCache[i].lastUseSeq < oldestPinnedSeq) {
                            oldestPinnedSeq = _iosurfCache[i].lastUseSeq;
                            oldestPinnedIdx = i;
                        }
                    } else {
                        idleCnt++;
                        idleBytes += _iosurfCache[i].allocSize;
                        if (_iosurfCache[i].lastUseSeq < oldestSeq) {
                            oldestSeq = _iosurfCache[i].lastUseSeq;
                            oldestIdx = i;
                        }
                    }
                }
            }
            if ((idleCnt > maxIdleEntries || idleBytes > maxIdleBytes) && oldestIdx != SIZE_MAX) {
                evicted.push_back(_iosurfCache[oldestIdx]);
                _iosurfCache.erase(_iosurfCache.begin() + static_cast<ptrdiff_t>(oldestIdx));
            } else if (pinnedIdleCnt > kMaxIdlePinnedUbwc5 && oldestPinnedIdx != SIZE_MAX) {
                evicted.push_back(_iosurfCache[oldestPinnedIdx]);
                _iosurfCache.erase(_iosurfCache.begin() + static_cast<ptrdiff_t>(oldestPinnedIdx));
            } else {
                break;
            }
        }
    }
finish_evict:
    for (auto &ev : evicted) {
        a830FreeBo(conn, ctxHandle, ev.bo);
        if (ev.surf) CFRelease(ev.surf);
    }
    return YES;
}

- (BOOL)a830IsIOSurfaceUbwc5Bound:(uint32_t)surfId {
    if (surfId == 0u) return NO;
    std::lock_guard<std::mutex> g(_iosurfCacheLock);
    for (const auto &e : _iosurfCache) {
        if (e.surfId == surfId && e.ubwc5Bound) return YES;
    }
    return NO;
}

- (BOOL)a830GetIOSurfaceUbwc5State:(uint32_t)surfId outActive:(BOOL *)outActive outInitialized:(BOOL *)outInit {
    if (outActive) *outActive = NO;
    if (outInit) *outInit = NO;
    if (surfId == 0u) return NO;
    std::lock_guard<std::mutex> g(_iosurfCacheLock);
    for (const auto &e : _iosurfCache) {
        if (e.surfId == surfId && e.ubwc5Bound) {
            if (outActive) *outActive = e.ubwc5Active ? YES : NO;
            if (outInit)   *outInit   = e.ubwc5Initialized ? YES : NO;
            return YES;
        }
    }
    return NO;
}

- (void)a830MarkIOSurfaceUbwc5Bound:(uint32_t)surfId bound:(BOOL)bound {
    [self a830SetIOSurfaceUbwc5State:surfId bound:bound active:bound initialized:NO];
}

- (BOOL)a830RefreshIOSurfaceLayout:(IOSurfaceRef)surface
                              conn:(io_connect_t)conn
                         ctxHandle:(uint32_t)ctxHandle
                         outLayout:(A830ImportedSurfaceLayout *)outLayout {
    if (outLayout) *outLayout = A830ImportedSurfaceLayout{};
    if (!surface || !conn || !ctxHandle) return NO;
    const uint32_t sid = IOSurfaceGetID(surface);
    const uint64_t allocSz = static_cast<uint64_t>(IOSurfaceGetAllocSize(surface));
    const uint32_t curEpoch = (_primaryQueue && _primaryQueue->_stat)
        ? __atomic_load_n(&_primaryQueue->_stat->layout_epoch, __ATOMIC_ACQUIRE)
        : 0u;
    if (curEpoch != 0u) {
        std::lock_guard<std::mutex> g(_iosurfCacheLock);
        for (const auto &e : _iosurfCache) {
            if (e.surfId == sid && e.allocSize == allocSz && e.observedLayoutEpoch == curEpoch) {
                if (outLayout) *outLayout = e.kernelLayout;
                return YES;
            }
        }
    }
    A830BoAllocation dupBo{};
    A830ImportedSurfaceLayout freshLayout{};
    if (!a830ImportIOSurfaceBo(conn, ctxHandle, surface, 0u, dupBo, &freshLayout)) {
        return NO;
    }
    const uint32_t postEpoch = (_primaryQueue && _primaryQueue->_stat)
        ? __atomic_load_n(&_primaryQueue->_stat->layout_epoch, __ATOMIC_ACQUIRE)
        : curEpoch;
    const uint32_t kind = a830_surface_layout_kind(freshLayout.modifier);
    {
        std::lock_guard<std::mutex> g(_iosurfCacheLock);
        for (auto &e : _iosurfCache) {
            if (e.surfId == sid && e.allocSize == allocSz) {
                e.kernelLayout        = freshLayout;
                e.observedLayoutEpoch = postEpoch;
                e.ubwc5Bound          = (kind != A830_SURFACE_LAYOUT_LINEAR);
                e.ubwc5Active         = (kind == A830_SURFACE_LAYOUT_UBWC5);
                e.ubwc5Initialized    = e.ubwc5Active;
                break;
            }
        }
    }
    a830FreeBo(conn, ctxHandle, dupBo);
    if (outLayout) *outLayout = freshLayout;
    return YES;
}

- (void)a830SetIOSurfaceUbwc5State:(uint32_t)surfId bound:(BOOL)bound active:(BOOL)active initialized:(BOOL)initialized {
    if (surfId == 0u) return;
    const uint32_t curEpoch = (_primaryQueue && _primaryQueue->_stat)
        ? __atomic_load_n(&_primaryQueue->_stat->layout_epoch, __ATOMIC_ACQUIRE)
        : 0u;
    const uint32_t kind = active ? A830_SURFACE_LAYOUT_UBWC5
                                 : (bound ? A830_SURFACE_LAYOUT_UBWC5_DEFER
                                          : A830_SURFACE_LAYOUT_LINEAR);
    std::lock_guard<std::mutex> g(_iosurfCacheLock);
    for (auto &e : _iosurfCache) {
        if (e.surfId == surfId) {
            e.ubwc5Bound            = bound ? true : false;
            e.ubwc5Active           = active ? true : false;
            e.ubwc5Initialized      = initialized ? true : false;
            e.observedLayoutEpoch   = curEpoch;
            e.kernelLayout.modifier = (e.kernelLayout.modifier & ~A830_SURFACE_LAYOUT_MASK) | kind;
        }
    }
}

- (void)a830MarkIOSurfaceUbwc5Initialized:(uint32_t)surfId {
    if (surfId == 0u) return;
    std::lock_guard<std::mutex> g(_iosurfCacheLock);
    for (auto &e : _iosurfCache) {
        if (e.surfId == surfId) {
            e.ubwc5Initialized = true;
        }
    }
}

- (void)a830ReleaseIOSurfaceBo:(uint32_t)surfId handle:(uint64_t)boHandle {
    if (surfId == 0u || boHandle == 0ULL) return;
    const size_t   maxIdleEntries = (_iosurfIdleMaxEntries > 8u) ? (_iosurfIdleMaxEntries - 8u) : _iosurfIdleMaxEntries;
    const uint64_t maxIdleBytes   = _iosurfIdleMaxBytes;
    static constexpr size_t kMaxIdlePinnedUbwc5 = 8u;
    std::vector<A830CachedIOSurfaceEntry> evicted;
    {
        std::lock_guard<std::mutex> g(_iosurfCacheLock);
        for (auto &e : _iosurfCache) {
            if (e.surfId == surfId && e.bo.handle == boHandle) {
                if (e.liveRefs > 0u) e.liveRefs--;
                e.lastUseSeq = ++_iosurfCacheSeq;
                break;
            }
        }
        for (;;) {
            size_t idleCnt = 0u;
            uint64_t idleBytes = 0ULL;
            size_t oldestIdx = SIZE_MAX;
            uint64_t oldestSeq = UINT64_MAX;
            size_t pinnedIdleCnt = 0u;
            size_t oldestPinnedIdx = SIZE_MAX;
            uint64_t oldestPinnedSeq = UINT64_MAX;
            for (size_t i = 0u; i < _iosurfCache.size(); ++i) {
                if (_iosurfCache[i].liveRefs == 0u) {
                    if (_iosurfCache[i].ubwc5Bound) {
                        pinnedIdleCnt++;
                        if (_iosurfCache[i].lastUseSeq < oldestPinnedSeq) {
                            oldestPinnedSeq = _iosurfCache[i].lastUseSeq;
                            oldestPinnedIdx = i;
                        }
                    } else {
                        idleCnt++;
                        idleBytes += _iosurfCache[i].allocSize;
                        if (_iosurfCache[i].lastUseSeq < oldestSeq) {
                            oldestSeq = _iosurfCache[i].lastUseSeq;
                            oldestIdx = i;
                        }
                    }
                }
            }
            if ((idleCnt > maxIdleEntries || idleBytes > maxIdleBytes) && oldestIdx != SIZE_MAX) {
                evicted.push_back(_iosurfCache[oldestIdx]);
                _iosurfCache.erase(_iosurfCache.begin() + static_cast<ptrdiff_t>(oldestIdx));
            } else if (pinnedIdleCnt > kMaxIdlePinnedUbwc5 && oldestPinnedIdx != SIZE_MAX) {
                evicted.push_back(_iosurfCache[oldestPinnedIdx]);
                _iosurfCache.erase(_iosurfCache.begin() + static_cast<ptrdiff_t>(oldestPinnedIdx));
            } else {
                break;
            }
        }
    }
    for (auto &ev : evicted) {
        a830FreeBo(_boConn, _boCtxHandle, ev.bo);
        if (ev.surf) CFRelease(ev.surf);
    }
}

- (void)dealloc {
    if (_memPressureSource) {
        dispatch_source_cancel(_memPressureSource);
        _memPressureSource = nil;
    }
    {
        std::vector<A830CachedIOSurfaceEntry> drainIso;
        {
            std::lock_guard<std::mutex> g(_iosurfCacheLock);
            drainIso.swap(_iosurfCache);
        }
        for (auto &ev : drainIso) {
            a830FreeBo(_boConn, _boCtxHandle, ev.bo);
            if (ev.surf) CFRelease(ev.surf);
        }
    }
    {
        std::vector<A830BoAllocation> drain;
        {
            std::lock_guard<std::mutex> g(_boPoolLock);
            drain.swap(_boPool);
            _boPoolBytes = 0ULL;
        }
        for (auto &bo : drain) {
            a830FreeBo(_boConn, _boCtxHandle, bo);
        }
    }
    {
        std::lock_guard<std::mutex> g(_yuvPipeLock);
        for (int i = 0; i < 2; ++i) {
            if (_yuvPipelines[i].shaderBo.handle != 0ULL) {
                a830FreeBo(_boConn, _boCtxHandle, _yuvPipelines[i].shaderBo);
                _yuvPipelines[i].shaderBo = A830BoAllocation{};
            }
            _yuvPipelines[i].ready = false;
        }
    }
    auto &io = a830::iokit::api();
    if (_airCompilerPoolReady) {
        _airCompilerPool.shutdown();
        _airCompilerPoolReady = NO;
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

- (BOOL)tryAdoptPrimaryContext:(A830CreateContextReply *)outReply forQueue:(A830DirectMetalCommandQueue *)q {
    std::lock_guard<std::mutex> g(_ctxAdoptLock);
    if (_boCtxHandle == 0u || _primaryCtxAdopted) return NO;
    _primaryCtxAdopted = YES;
    _primaryQueue = q;
    if (outReply) *outReply = _boCtxReply;
    return YES;
}

- (void)releasePrimaryContextForQueue:(A830DirectMetalCommandQueue *)q {
    std::lock_guard<std::mutex> g(_ctxAdoptLock);
    if (_primaryQueue == q || _primaryQueue == nil) {
        _primaryCtxAdopted = NO;
        _primaryQueue = nil;
    }
}

- (A830DirectMetalCommandQueue *)primaryQueue {
    std::lock_guard<std::mutex> g(_ctxAdoptLock);
    return _primaryQueue;
}

- (A830TextureBacking *)a830AcquireCpuBackingForKey:(uint64_t)key
                                        adapterKind:(A830TextureAdapterKind)kind
                                          iosurface:(IOSurfaceRef)surface
                                              plane:(NSUInteger)plane
                                              width:(NSUInteger)w
                                             height:(NSUInteger)h
                                        bytesPerRow:(NSUInteger)bpr
                                             rawBpr:(NSUInteger)rawBpr
                                     rawPlaneOffset:(uint64_t)rawPlaneOff
                                       plane1Offset:(uint64_t)p1Off
                                          plane1Bpr:(uint32_t)p1Bpr
                                       rawPlane1Bpr:(NSUInteger)rawP1Bpr
                                       plane1Height:(NSUInteger)p1H
                                        rgb2pFormat:(uint32_t)rgb2pFmt
                                               conn:(io_connect_t)conn
                                          ctxHandle:(uint32_t)ctxHandle {
    std::lock_guard<std::mutex> g(_backingLock);
    NSNumber *nsKey = @(key);
    A830TextureBacking *existing = [_backingTable objectForKey:nsKey];
    if (existing && existing->_iosurface == surface &&
        existing->_adapterKind == kind &&
        existing->_width == w && existing->_height == h &&
        existing->_bytesPerRow == bpr && existing->_rgb2pFormat == rgb2pFmt &&
        existing->_rawPlaneOffset == rawPlaneOff &&
        existing->_plane1Offset == p1Off && existing->_plane1BytesPerRow == p1Bpr &&
        existing->_plane1Height == p1H) {
        return existing;
    }
    const uint64_t p0Sz = static_cast<uint64_t>(bpr) * h;
    const uint64_t sz = (p1Off > 0ULL && p1Bpr > 0u && p1H > 0u)
        ? std::max<uint64_t>(p0Sz, p1Off + static_cast<uint64_t>(p1Bpr) * p1H)
        : p0Sz;
    A830BoAllocation bo{};
    if (!a830AllocBo(conn, ctxHandle, sz ? sz : 4096ULL, A830_BO_CPU_MAP, bo)) {
        return nil;
    }
    A830TextureBacking *bk = [A830TextureBacking new];
    bk->_device            = self;
    bk->_conn              = conn;
    bk->_ctxHandle         = ctxHandle;
    bk->_storageLayout     = A830StorageLayoutLinear;
    bk->_adapterKind       = kind;
    if (surface) CFRetain(surface);
    bk->_iosurface         = surface;
    bk->_iosurfacePlane    = plane;
    bk->_bo                = bo;
    bk->_ownsBo            = YES;
    bk->_width             = w;
    bk->_height            = h;
    bk->_depth             = 1;
    bk->_mipmapLevelCount  = 1;
    bk->_sampleCount       = 1;
    bk->_arrayLength       = 1;
    bk->_bytesPerRow       = bpr;
    bk->_linearBytesPerRow = bpr;
    bk->_plane1Offset      = p1Off;
    bk->_plane1BytesPerRow = p1Bpr;
    bk->_plane1Height      = p1H;
    bk->_rawIosurfaceBpr   = rawBpr;
    bk->_rawPlane1Bpr      = rawP1Bpr;
    bk->_rawPlaneOffset    = rawPlaneOff;
    bk->_rgb2pFormat       = rgb2pFmt;
    bk->_lastSeed          = 0xFFFFFFFFu;
    bk->_gpuDirty          = NO;
    _allocatedBytes.fetch_add(bo.sizeBytes, std::memory_order_relaxed);
    [_backingTable setObject:bk forKey:nsKey];
    return bk;
}

- (BOOL)a830GetYuvToRgbPipeline10Bit:(BOOL)is10Bit
                             outDesc:(a830::gen8::ComputePipelineHwDesc *)outDesc {
    if (!outDesc) return NO;
    const int idx = is10Bit ? 1 : 0;
    std::lock_guard<std::mutex> g(_yuvPipeLock);
    auto &pipe = _yuvPipelines[idx];
    if (pipe.ready) {
        *outDesc = pipe.hwDesc;
        return YES;
    }
    if (pipe.failed || _boConn == 0 || _boCtxHandle == 0u) return NO;

    struct A830Ir3CompilerConfig cfg = a830_ir3_default_config();
    A830MesaIr3Context *ir3Ctx = a830_mesa_ir3_create(&cfg);
    if (!ir3Ctx) {
        pipe.failed = true;
        return NO;
    }
    struct A830MesaIr3Program prog{};
    const int32_t rc = a830_mesa_ir3_compile_yuv_to_rgb_compute(ir3Ctx, is10Bit ? true : false, false, &prog);
    a830_mesa_ir3_destroy(ir3Ctx);
    if (rc != A830_IR3_OK || !prog.base.isa_code || prog.base.isa_bytes == 0u) {
        fprintf(stderr, "[A830DirectMetal] GPU YUV->RGB shader compile FAIL (10bit=%d rc=%d)\n", idx, rc);
        a830_mesa_ir3_free_program(&prog);
        pipe.failed = true;
        return NO;
    }
    A830BoAllocation shaderBo{};
    if (!a830AllocBo(_boConn, _boCtxHandle, prog.base.isa_bytes, A830_BO_CPU_MAP, shaderBo) || !shaderBo.cpuPtr) {
        a830_mesa_ir3_free_program(&prog);
        pipe.failed = true;
        return NO;
    }
    std::memcpy(shaderBo.cpuPtr, prog.base.isa_code, prog.base.isa_bytes);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    a830::gen8::ComputePipelineHwDesc desc{};
    desc.shaderIova         = shaderBo.iova;
    desc.instrlenBlocks     = prog.base.instrlen_blocks ? prog.base.instrlen_blocks : 1u;
    desc.constlenVec4s      = std::max<uint32_t>(prog.base.constlen_vec4s, 5u);
    desc.maxFullReg         = prog.base.max_full_reg;
    desc.maxHalfReg         = prog.base.max_half_reg;
    desc.branchstack        = prog.branchstack;
    desc.sharedBytes        = prog.shared_size;
    desc.localIdRegId       = prog.local_id_regid;
    desc.wgIdRegId          = prog.wg_id_regid;
    desc.linearLocalIdRegId = prog.linear_local_id_regid;
    desc.earlyPreamble      = (prog.early_preamble != 0u);
    desc.mergedRegs         = (prog.mergedregs != 0u);
    a830_mesa_ir3_free_program(&prog);

    pipe.shaderBo = shaderBo;
    pipe.hwDesc   = desc;
    pipe.ready    = true;
    *outDesc      = desc;
    return YES;
}

- (A830TextureBacking *)a830AcquireGpuYuvBackingForKey:(uint64_t)key
                                             iosurface:(IOSurfaceRef)surface
                                         nmPixelFormat:(uint16_t)nmFmt
                                                 width:(NSUInteger)w
                                                height:(NSUInteger)h
                                                dstBpr:(NSUInteger)dstBpr
                                            plane0Off:(uint64_t)p0Off
                                             rawP0Bpr:(NSUInteger)rawP0Bpr
                                            plane1Off:(uint64_t)p1Off
                                             rawP1Bpr:(NSUInteger)rawP1Bpr
                                          plane1Width:(NSUInteger)p1W
                                         plane1Height:(NSUInteger)p1H
                                              is10Bit:(BOOL)is10Bit
                                            fullRange:(BOOL)fullRange
                                            ituMatrix:(uint32_t)ituMatrix
                                                 conn:(io_connect_t)conn
                                            ctxHandle:(uint32_t)ctxHandle {
    std::lock_guard<std::mutex> g(_backingLock);
    NSNumber *nsKey = @(key);
    A830TextureBacking *existing = [_backingTable objectForKey:nsKey];
    if (existing && existing->_iosurface == surface &&
        existing->_adapterKind == A830TextureAdapterGpuYuvToRgb &&
        existing->_nmPixelFormat == nmFmt &&
        existing->_width == w && existing->_height == h &&
        existing->_bytesPerRow == dstBpr &&
        existing->_rawPlaneOffset == p0Off && existing->_physPlane1Offset == p1Off &&
        existing->_rawIosurfaceBpr == rawP0Bpr && existing->_rawPlane1Bpr == rawP1Bpr) {
        return existing;
    }
    A830BoAllocation physBo{};
    BOOL physCached = NO;
    if (![self a830AcquireIOSurfaceBo:surface conn:conn ctxHandle:ctxHandle outBo:&physBo outCached:&physCached]) {
        return nil;
    }
    const uint64_t dstSz = static_cast<uint64_t>(dstBpr) * h;
    A830BoAllocation rgbBo{};
    if (![self a830AcquirePooledBo:(dstSz ? dstSz : 4096ULL) flags:0u
                              conn:conn ctxHandle:ctxHandle zeroInit:NO outBo:&rgbBo]) {
        if (physCached) [self a830ReleaseIOSurfaceBo:IOSurfaceGetID(surface) handle:physBo.handle];
        else a830FreeBo(conn, ctxHandle, physBo);
        return nil;
    }
    A830TextureBacking *bk = [A830TextureBacking new];
    bk->_device                   = self;
    bk->_conn                     = conn;
    bk->_ctxHandle                = ctxHandle;
    bk->_storageLayout            = A830StorageLayoutLinear;
    bk->_adapterKind              = A830TextureAdapterGpuYuvToRgb;
    if (surface) CFRetain(surface);
    bk->_iosurface                = surface;
    bk->_iosurfacePlane           = 0;
    bk->_bo                       = rgbBo;
    bk->_ownsBo                   = YES;
    bk->_physBo                   = physBo;
    bk->_physUsesCachedIOSurfaceBo = physCached;
    bk->_physCachedIOSurfaceId    = surface ? IOSurfaceGetID(surface) : 0u;
    bk->_width                    = w;
    bk->_height                   = h;
    bk->_depth                    = 1;
    bk->_mipmapLevelCount         = 1;
    bk->_sampleCount              = 1;
    bk->_arrayLength              = 1;
    bk->_bytesPerRow              = dstBpr;
    bk->_linearBytesPerRow        = dstBpr;
    bk->_nmPixelFormat            = nmFmt;
    bk->_plane1Offset             = 0ULL;
    bk->_plane1BytesPerRow        = 0u;
    bk->_rawPlaneOffset           = p0Off;
    bk->_physPlane1Offset         = p1Off;
    bk->_rawIosurfaceBpr          = rawP0Bpr;
    bk->_rawPlane1Bpr             = rawP1Bpr;
    bk->_yuvPlane1Width           = p1W;
    bk->_plane1Height             = p1H;
    bk->_yuvIs10Bit               = is10Bit;
    bk->_yuvFullRange             = fullRange;
    bk->_yuvMatrix                = ituMatrix;
    bk->_lastSeed                 = 0xFFFFFFFFu;
    bk->_gpuDirty                 = NO;
    _allocatedBytes.fetch_add(rgbBo.sizeBytes, std::memory_order_relaxed);
    [_backingTable setObject:bk forKey:nsKey];
    return bk;
}

- (A830TextureBacking *)a830AcquireRotatedBackingForKey:(uint64_t)key
                                              iosurface:(IOSurfaceRef)surface
                                                  plane:(NSUInteger)plane
                                               rotation:(NSUInteger)rotation
                                          nmPixelFormat:(uint16_t)nmFmt
                                           logicalWidth:(NSUInteger)logicalW
                                          logicalHeight:(NSUInteger)logicalH
                                            logicalBpr:(NSUInteger)logicalBpr
                                              physWidth:(NSUInteger)physW
                                             physHeight:(NSUInteger)physH
                                                physBpr:(NSUInteger)physBpr
                                            physPlaneOff:(uint64_t)physPlaneOff
                                                   conn:(io_connect_t)conn
                                              ctxHandle:(uint32_t)ctxHandle {
    std::lock_guard<std::mutex> g(_backingLock);
    NSNumber *nsKey = @(key);
    A830TextureBacking *existing = [_backingTable objectForKey:nsKey];
    if (existing && existing->_adapterKind == A830TextureAdapterGpuRotate &&
        existing->_rotation == rotation && existing->_nmPixelFormat == nmFmt &&
        existing->_width == logicalW && existing->_height == logicalH &&
        existing->_physWidth == physW && existing->_physHeight == physH &&
        existing->_physBytesPerRow == physBpr) {
        return existing;
    }
    A830BoAllocation physBo{};
    BOOL physCached = NO;
    if (![self a830AcquireIOSurfaceBo:surface conn:conn ctxHandle:ctxHandle outBo:&physBo outCached:&physCached]) {
        return nil;
    }
    if (physPlaneOff > 0ULL && physPlaneOff < physBo.sizeBytes) {
        physBo.iova      += physPlaneOff;
        physBo.sizeBytes -= physPlaneOff;
    }
    const uint64_t logicalSz = static_cast<uint64_t>(logicalBpr) * logicalH;
    A830BoAllocation logicalBo{};
    if (![self a830AcquirePooledBo:(logicalSz ? logicalSz : 4096ULL) flags:0u
                              conn:conn ctxHandle:ctxHandle zeroInit:NO outBo:&logicalBo]) {
        if (physCached) [self a830ReleaseIOSurfaceBo:IOSurfaceGetID(surface) handle:physBo.handle];
        else a830FreeBo(conn, ctxHandle, physBo);
        return nil;
    }
    A830TextureBacking *bk = [A830TextureBacking new];
    bk->_device                   = self;
    bk->_conn                     = conn;
    bk->_ctxHandle                = ctxHandle;
    bk->_storageLayout            = A830StorageLayoutLinear;
    bk->_adapterKind              = A830TextureAdapterGpuRotate;
    if (surface) CFRetain(surface);
    bk->_iosurface                = surface;
    bk->_iosurfacePlane           = plane;
    bk->_bo                       = logicalBo;
    bk->_ownsBo                   = YES;
    bk->_width                    = logicalW;
    bk->_height                   = logicalH;
    bk->_depth                    = 1;
    bk->_mipmapLevelCount         = 1;
    bk->_sampleCount              = 1;
    bk->_arrayLength              = 1;
    bk->_bytesPerRow              = logicalBpr;
    bk->_linearBytesPerRow        = logicalBpr;
    bk->_rotation                 = rotation;
    bk->_nmPixelFormat            = nmFmt;
    bk->_physBo                   = physBo;
    bk->_physUsesCachedIOSurfaceBo = physCached;
    bk->_physCachedIOSurfaceId    = physCached ? IOSurfaceGetID(surface) : 0u;
    bk->_physWidth                = physW;
    bk->_physHeight               = physH;
    bk->_physBytesPerRow          = physBpr;
    _allocatedBytes.fetch_add(logicalBo.sizeBytes, std::memory_order_relaxed);
    [_backingTable setObject:bk forKey:nsKey];
    return bk;
}

// ---- Mandatory iOS 26 Metal.framework SPI & Identity ----
- (NSString *)name                  { return @"Adreno 830v2 (A830Direct Native)"; }
- (uint64_t)registryID              { return _registryID; }
- (const A830TargetDeviceArch *)targetDeviceInfo { return &_targetArch; }
- (NSUInteger)featureProfile        { return 4; } // Verified against iOS 26 _MTLDevice profile table

- (BOOL)hasUnifiedMemory            { return YES; }
- (BOOL)isLowPower                  { return NO; }
- (BOOL)isHeadless                  { return NO; }
- (BOOL)isRemovable                 { return NO; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)supportsMemorylessRenderTargets { return YES; }
- (BOOL)supportsSampleCount:(NSUInteger)cnt {
    if (cnt == 1) return YES;
    return (cnt == 4 && std::getenv("A830_MSAA") != nullptr) ? YES : NO;
}
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)cnt { return (cnt <= 1); }
- (BOOL)supportPriorityBand { return NO; }
- (uint64_t)singleFPConfig { return 0; }
- (uint64_t)halfFPConfig   { return 0; }
- (uint64_t)doubleFPConfig { return 0; }
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)t pixelFormat:(MTLPixelFormat)f sampleCount:(NSUInteger)s {
    (void)t; (void)f; (void)s; return MTLSizeMake(0, 0, 0);
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)t pixelFormat:(MTLPixelFormat)f sampleCount:(NSUInteger)s sparsePageSize:(NSInteger)p {
    (void)t; (void)f; (void)s; (void)p; return MTLSizeMake(0, 0, 0);
}
- (id<MTLFence>)newFence { return nil; }
- (id)newResourceGroupFromResources:(const id *)resources count:(NSUInteger)count { (void)resources; (void)count; return nil; }
- (id<MTLTexture>)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)descriptor { (void)descriptor; return nil; }
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor error:(NSError **)error {
    (void)descriptor;
    if (error) {
        *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                 userInfo:@{NSLocalizedDescriptionKey: @"A830DirectMetal uses Format-v3 Gen8 ir3 cache instead of Apple binary archives"}];
    }
    return nil;
}
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)d maxCommandCount:(NSUInteger)c options:(MTLResourceOptions)o { (void)d; (void)c; (void)o; return nil; }
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)d maxCount:(NSUInteger)c options:(MTLResourceOptions)o { (void)d; (void)c; (void)o; return nil; }
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)b { (void)b; return nil; }
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)b  { (void)b; return nil; }
- (id)newIndirectArgumentBufferLayoutWithStructType:(id)t { (void)t; return nil; }
- (id)newVisibleFunctionTableWithDescriptor:(id)d { (void)d; return nil; }
- (id)newIntersectionFunctionTableWithDescriptor:(id)d { (void)d; return nil; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size { (void)size; return nil; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size resourceIndex:(NSUInteger)idx { (void)size; (void)idx; return nil; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size withDescriptor:(id)d { (void)size; (void)d; return nil; }
- (id)newAccelerationStructureWithBuffer:(id)b offset:(NSUInteger)off { (void)b; (void)off; return nil; }
- (id)newAccelerationStructureWithBuffer:(id)b offset:(NSUInteger)off resourceIndex:(NSUInteger)idx { (void)b; (void)off; (void)idx; return nil; }
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size { (void)size; return MTLSizeAndAlign{0, 0}; }

// ---- Texture Layout & BytesNoCopy (ImageIO / RenderBox ATX/ASTC) ----
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor isHeapOrBufferBacked:(BOOL)backed {
    (void)backed;
    return a830CreateTextureLayout(descriptor);
}

- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)bytes
                                     length:(NSUInteger)length
                                 descriptor:(MTLTextureDescriptor *)descriptor
                                deallocator:(void (^)(void *, NSUInteger))deallocator {
    A830DirectMetalTextureLayout *layout = a830CreateTextureLayout(descriptor);
    const MTLTextureUsage usage = descriptor ? descriptor.usage : 0;
    if (!bytes || !layout ||
        (usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) ||
        (length != 0 && length < layout->_size)) {
        static std::atomic<uint32_t> sNoCopyRefuse{0u};
        if (sNoCopyRefuse.fetch_add(1u, std::memory_order_relaxed) < 8u) {
            fprintf(stderr, "[A830DirectMetal] newTexNoCopy REFUSE fmt=%lu %lux%lu usage=0x%lx len=%lu laySz=%lu\n",
                    descriptor ? (unsigned long)descriptor.pixelFormat : 0UL,
                    descriptor ? (unsigned long)descriptor.width : 0UL,
                    descriptor ? (unsigned long)descriptor.height : 0UL,
                    (unsigned long)usage, (unsigned long)length,
                    layout ? (unsigned long)layout->_size : 0UL);
        }
        return nil;
    }
    id<MTLTexture> tex = [self newTextureWithDescriptor:descriptor];
    if (!tex) return nil;
    for (NSUInteger slice = 0; slice < layout->_slices; ++slice) {
        for (NSUInteger level = 0; level < layout->_levels; ++level) {
            MTLRegion region = MTLRegionMake3D(0, 0, 0,
                                               a830LayoutExtent(layout->_width, level),
                                               a830LayoutExtent(layout->_height, level),
                                               a830LayoutExtent(layout->_depth, level));
            [tex replaceRegion:region
                   mipmapLevel:level
                         slice:slice
                     withBytes:reinterpret_cast<const uint8_t *>(bytes) + a830LayoutOffset(layout, slice, level)
                   bytesPerRow:a830LayoutRowBytes(layout, level)
                 bytesPerImage:a830LayoutImgBytes(layout, level)];
        }
    }
    if (deallocator) {
        static char kA830NoCopyOwnerKey;
        NSData *owner = [[NSData alloc] initWithBytesNoCopy:bytes
                                                     length:(length ? length : layout->_size)
                                                deallocator:deallocator];
        objc_setAssociatedObject(tex, &kA830NoCopyOwnerKey, owner, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return tex;
}

// ---- Stitched Libraries (RenderBox / CoreImage MTLFunctionStitchingGraph) ----
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor error:(NSError **)error {
    if (!descriptor) return nil;
    NSArray *functions = [descriptor respondsToSelector:@selector(functions)] ? [descriptor functions] : nil;
    NSArray *graphs = [descriptor respondsToSelector:@selector(functionGraphs)] ? [descriptor functionGraphs] : nil;
    NSMutableArray *made = [NSMutableArray array];
    for (id graph in graphs) {
        id outNode = [graph respondsToSelector:@selector(outputNode)] ? [graph outputNode] : nil;
        NSString *outName = (outNode && [outNode respondsToSelector:@selector(name)]) ? [outNode name] : nil;
        id outFn = nil;
        if (outName) {
            for (id f in functions) {
                if ([[f name] isEqualToString:outName]) { outFn = f; break; }
            }
        }
        if (outNode && !outFn) {
            if (error) {
                *error = [NSError errorWithDomain:@"A830DirectMetal" code:2
                                         userInfo:@{NSLocalizedDescriptionKey: @"stitched graph output function missing"}];
            }
            return nil;
        }
        A830DirectMetalStitchedFunction *sf =
            [[A830DirectMetalStitchedFunction alloc] initWithDevice:self graph:graph functions:functions output:outFn];
        if (sf) [made addObject:sf];
    }
    return reinterpret_cast<id<MTLLibrary>>([[A830DirectMetalStitchedLibrary alloc] initWithDevice:self functions:made]);
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                          destinationBinaryArchive:(id)archive
                                             error:(NSError **)error {
    (void)archive;
    return [self newLibraryWithStitchedDescriptor:descriptor error:error];
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptorSPI:(id)descriptor error:(NSError **)error {
    return [self newLibraryWithStitchedDescriptor:descriptor error:error];
}

- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                       completionHandler:(MTLNewLibraryCompletionHandler)completionHandler {
    NSError *err = nil;
    id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:descriptor error:&err];
    if (completionHandler) completionHandler(lib, err);
}

// ---- MPSKernelDAG Text Stitch Library (MPSGraph / MPSCore Conv2D / Uber-Shaders) ----
- (id<MTLLibrary>)newLibraryWithDAG:(NSString *)dag
                          functions:(NSArray<id<MTLFunction>> *)functions
                              error:(NSError **)error {
    if (!dag || ![dag isKindOfClass:[NSString class]] || dag.length == 0) {
        if (error) {
            *error = [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:3
                                     userInfo:@{NSLocalizedDescriptionKey: @"empty MPS DAG script"}];
        }
        return nil;
    }
    std::vector<a830::A830MpsDagGraph> parsed;
    std::string parseErr;
    const char *dagUtf8 = [dag UTF8String];
    if (!dagUtf8 || !a830::parseMpsDag(std::string(dagUtf8), parsed, parseErr)) {
        a830LogDiag("[A830DirectMetal] newLibraryWithDAG parse FAIL: %s",
                    parseErr.empty() ? "unknown" : parseErr.c_str());
        if (error) {
            *error = [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:3
                                     userInfo:@{NSLocalizedDescriptionKey: a830SafeNSString(parseErr.c_str(), @"MPS DAG parse failed")}];
        }
        return nil;
    }

    NSMutableDictionary<NSString *, id> *fnByName = [NSMutableDictionary dictionaryWithCapacity:functions.count];
    for (id f in functions) {
        NSString *nm = [f respondsToSelector:@selector(name)] ? [f name] : nil;
        if (nm && nm.length > 0) fnByName[nm] = f;
    }

    NSMutableArray *made = [NSMutableArray arrayWithCapacity:parsed.size()];
    for (auto &dg : parsed) {
        id outFn = nil;
        if (dg.outputNodeIndex < dg.nodes.size()) {
            NSString *cname = a830SafeNSString(dg.nodes[dg.outputNodeIndex].calleeName.c_str(), @"");
            outFn = fnByName[cname];
        }
        if (!outFn && functions.count > 0) {
            outFn = functions[0];
        }
        A830DirectMetalStitchedFunction *sf =
            [[A830DirectMetalStitchedFunction alloc] initWithDevice:self
                                                           dagGraph:std::move(dg)
                                                          functions:functions
                                                             output:outFn];
        if (sf) [made addObject:sf];
    }
    return reinterpret_cast<id<MTLLibrary>>([[A830DirectMetalStitchedLibrary alloc] initWithDevice:self functions:made]);
}

// ---- Heaps & Shared Events (QuartzCore / RenderBox) ----
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor {
    id<MTLHeap> h = reinterpret_cast<id<MTLHeap>>([[A830DirectMetalHeap alloc] initWithA830Device:self descriptor:descriptor]);
    if (std::getenv("A830_DEBUG_QC") != nullptr) {
        fprintf(stderr, "[A830Dbg] newHeap sz=%lu sm=%lu type=%lu -> %p\n",
                (unsigned long)descriptor.size, (unsigned long)descriptor.storageMode,
                (unsigned long)descriptor.type, (__bridge void *)h);
    }
    return h;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    (void)options;
    return MTLSizeAndAlign{ ((length ? length : 1u) + 255u) & ~NSUInteger(255u), 256u };
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc {
    if (!desc) return MTLSizeAndAlign{ 65536u, 65536u };
    const uint32_t bpp = pixelFormatBytesPerPixel(desc.pixelFormat);
    const NSUInteger w = desc.width ? desc.width : 1;
    const NSUInteger h = desc.height ? desc.height : 1;
    const NSUInteger d = desc.depth ? desc.depth : 1;
    const NSUInteger layers = (desc.arrayLength ? desc.arrayLength : 1) * (desc.sampleCount ? desc.sampleCount : 1);
    const NSUInteger row = (w * bpp + 63u) & ~NSUInteger(63u);
    const NSUInteger tot = row * h * d * layers;
    return MTLSizeAndAlign{ (tot + 65535u) & ~NSUInteger(65535u), 65536u };
}
- (id<MTLEvent>)newEvent {
    return reinterpret_cast<id<MTLEvent>>([[A830DirectMetalSharedEvent alloc] initWithA830Device:self]);
}
- (id<MTLSharedEvent>)newSharedEvent {
    return reinterpret_cast<id<MTLSharedEvent>>([[A830DirectMetalSharedEvent alloc] initWithA830Device:self]);
}
- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)handle {
    (void)handle;
    return [self newSharedEvent];
}

- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 1024); }
- (NSUInteger)maxThreadgroupMemoryLength { return 32768; }
- (NSUInteger)maxBufferLength       { return 256ULL * 1024ULL * 1024ULL; }
- (NSUInteger)maxBufferLengthInternal { return 256ULL * 1024ULL * 1024ULL; }
- (uint64_t)recommendedMaxWorkingSetSize { return 1024ULL * 1024ULL * 1024ULL; }
- (NSUInteger)currentAllocatedSize  { return static_cast<NSUInteger>(_allocatedBytes.load(std::memory_order_relaxed)); }
- (NSUInteger)sharedMemorySize      { return 1024ULL * 1024ULL * 1024ULL; }
- (NSUInteger)dedicatedMemorySize   { return 0; }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)fmt {
    switch (fmt) {
    case MTLPixelFormatRG32Uint:
    case MTLPixelFormatRG32Sint:
    case MTLPixelFormatRG32Float:
    case MTLPixelFormatRGBA16Unorm:
    case MTLPixelFormatRGBA16Snorm:
    case MTLPixelFormatRGBA16Uint:
    case MTLPixelFormatRGBA16Sint:
    case MTLPixelFormatRGBA16Float:
        return 128;
    case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGBA32Sint:
    case MTLPixelFormatRGBA32Float:
        return 256;
    default:
        return 64;
    }
}
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)fmt {
    return [self minimumLinearTextureAlignmentForPixelFormat:fmt];
}
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 16; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return 64; }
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
    A830DirectMetalBuffer *buf = [[A830DirectMetalBuffer alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle length:length options:options zeroInit:(pointer == nullptr || length == 0)];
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
    if (!pointer || length == 0) return nil;
    if (_gpuCoherent) {
        A830DirectMetalBuffer *zbuf = [[A830DirectMetalBuffer alloc] initWithDevice:self
                                                                               conn:_boConn
                                                                          ctxHandle:_boCtxHandle
                                                                      noCopyPointer:pointer
                                                                             length:length
                                                                            options:options
                                                                        deallocator:deallocator];
        if (zbuf) {
            return reinterpret_cast<id<MTLBuffer>>(zbuf);
        }
    }
    a830LogDiag("[A830DirectMetal] newBufferWithBytesNoCopy FAIL-FAST: importUserptr failed ptr=%p len=%lu coherent=%d",
                pointer, (unsigned long)length, _gpuCoherent ? 1 : 0);
    return nil;
}

- (id<MTLBuffer>)newBufferWithIOSurface:(IOSurfaceRef)surface {
    return reinterpret_cast<id<MTLBuffer>>([[A830DirectMetalBuffer alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle iosurface:surface]);
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    id<MTLTexture> t = reinterpret_cast<id<MTLTexture>>([[A830DirectMetalTexture alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle descriptor:desc iosurface:nullptr plane:0]);
    if (std::getenv("A830_DEBUG_QC") != nullptr) {
        fprintf(stderr, "[A830Dbg] newTex %lux%lu fmt=%lu type=%lu usage=0x%lx sm=%lu -> %p\n",
                (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.pixelFormat,
                (unsigned long)desc.textureType, (unsigned long)desc.usage, (unsigned long)desc.storageMode,
                (__bridge void *)t);
    }
    return t;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane {
    id<MTLTexture> t = reinterpret_cast<id<MTLTexture>>([[A830DirectMetalTexture alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle descriptor:desc iosurface:iosurface plane:plane]);
    if (std::getenv("A830_DEBUG_QC") != nullptr) {
        fprintf(stderr, "[A830Dbg] newTexIOSurf %lux%lu fmt=%lu plane=%lu surf=%p -> %p\n",
                (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.pixelFormat,
                (unsigned long)plane, iosurface, (__bridge void *)t);
    }
    return t;
}

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)desc {
    A830DirectMetalSampler *s = [[A830DirectMetalSampler alloc] initWithDevice:reinterpret_cast<id<MTLDevice>>(self) samplerDescriptor:desc];
    if (s) {
        s->_device = self;
        NmA830SamplerDescParams sp{};
        auto mapAddr = [](MTLSamplerAddressMode m) -> uint32_t {
            switch (m) {
            case MTLSamplerAddressModeClampToEdge:         return NM_A740_ADDR_CLAMP_TO_EDGE;
            case MTLSamplerAddressModeMirrorClampToEdge:   return NM_A740_ADDR_MIRROR_CLAMP;
            case MTLSamplerAddressModeRepeat:              return NM_A740_ADDR_REPEAT;
            case MTLSamplerAddressModeMirrorRepeat:        return NM_A740_ADDR_MIRROR_REPEAT;
            case MTLSamplerAddressModeClampToZero:         return NM_A740_ADDR_CLAMP_TO_BORDER;
            case MTLSamplerAddressModeClampToBorderColor:  return NM_A740_ADDR_CLAMP_TO_BORDER;
            default:                                       return NM_A740_ADDR_CLAMP_TO_EDGE;
            }
        };
        const bool anyClampZero = (desc.sAddressMode == MTLSamplerAddressModeClampToZero ||
                                   desc.tAddressMode == MTLSamplerAddressModeClampToZero ||
                                   desc.rAddressMode == MTLSamplerAddressModeClampToZero);
        const uint32_t bc = (desc.borderColor == MTLSamplerBorderColorOpaqueWhite) ? NM_A740_BORDER_OPAQUE_WHITE :
                            (desc.borderColor == MTLSamplerBorderColorOpaqueBlack) ? NM_A740_BORDER_OPAQUE_BLACK :
                                                                                     NM_A740_BORDER_TRANSPARENT_BLACK;
        sp.min_filter          = (desc.minFilter == MTLSamplerMinMagFilterLinear) ? 1u : 0u;
        sp.mag_filter          = (desc.magFilter == MTLSamplerMinMagFilterLinear) ? 1u : 0u;
        sp.mip_filter          = (desc.mipFilter == MTLSamplerMipFilterLinear) ? 2u :
                                 (desc.mipFilter == MTLSamplerMipFilterNearest) ? 1u : 0u;
        sp.max_anisotropy      = desc.maxAnisotropy ? static_cast<uint32_t>(desc.maxAnisotropy) : 1u;
        sp.addr_s              = mapAddr(desc.sAddressMode);
        sp.addr_t              = mapAddr(desc.tAddressMode);
        sp.addr_r              = mapAddr(desc.rAddressMode);
        sp.border_color        = anyClampZero ? NM_A740_BORDER_TRANSPARENT_BLACK : bc;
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
        ds->_device       = self;
        ds->_writesDepth  = desc.depthWriteEnabled;
        ds->_readsDepth   = (desc.depthCompareFunction != MTLCompareFunctionAlways) ? YES : NO;
        ds->_readsStencil = NO;
        ds->_writesStencil = NO;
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
            ds->_readsStencil = YES;
            if ((front && front.writeMask != 0 &&
                 (front.stencilFailureOperation != MTLStencilOperationKeep ||
                  front.depthFailureOperation != MTLStencilOperationKeep ||
                  front.depthStencilPassOperation != MTLStencilOperationKeep)) ||
                (back && back.writeMask != 0 &&
                 (back.stencilFailureOperation != MTLStencilOperationKeep ||
                  back.depthFailureOperation != MTLStencilOperationKeep ||
                  back.depthStencilPassOperation != MTLStencilOperationKeep))) {
                ds->_writesStencil = YES;
            }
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
- (id<MTLComputePipelineState>)a830NewComputePipelineWithFunction:(id<MTLFunction>)computeFunction
                                                  linkedFunctions:(id)linkedFunctions
                                                          options:(MTLPipelineOption)options
                                                       reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                            error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    if (!computeFunction || !_airCompilerPoolReady || !_boConn) {
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                     userInfo:@{NSLocalizedDescriptionKey: @"Missing computeFunction, Gen8 nm_air compiler pool, or A830DirectService"}];
        }
        return nil;
    }

    const BOOL isStitchedEntry = [computeFunction isKindOfClass:[A830DirectMetalStitchedFunction class]];
    NSData *bc = nil;
    std::string csEntryName, csPubName;
    const NmAirFuncConstValue *csFcs = nullptr;
    uint32_t csFcCount = 0u;
    if (!isStitchedEntry) {
        a830ExtractFunctionCompileInputs(computeFunction, &bc, csEntryName, csPubName, &csFcs, &csFcCount);
    } else if (computeFunction.name) {
        csEntryName = [computeFunction.name UTF8String];
        csPubName = csEntryName;
    }
    if (!isStitchedEntry && (!bc || bc.length < 4)) {
        a830LogDiag("[A830DirectMetal] CS missing bitcode fn=%s cls=%s",
                    csPubName.empty() ? "(null)" : csPubName.c_str(),
                    class_getName(object_getClass(computeFunction)));
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:2
                                     userInfo:@{NSLocalizedDescriptionKey: @"MTLFunction returned no AIR bitcodeData"}];
        }
        return nil;
    }

    NmAirCompiledShader compiled{};
    int cacheHit = 0;
    {
        A830LinkedCompileStorage linkedStore{};
        NmAirCompileRequest req{};
        if (bc && bc.length >= 4) {
            req.bitcode_bytes = reinterpret_cast<const uint8_t *>(bc.bytes);
            req.bitcode_size  = bc.length;
        }
        req.function_name       = csEntryName.empty() ? nullptr : csEntryName.c_str();
        req.flags               = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;
        req.func_constants      = csFcs;
        req.func_constant_count = csFcCount;
        a830PopulateLinkedAndStitched(linkedFunctions, computeFunction, linkedStore, req);

        const NmAirStatus st = a830CompileAirPooled(self, &req, &compiled, &cacheHit);
        if (st != NM_AIR_OK || !compiled.ir3_bytes || compiled.ir3_byte_count == 0u) {
            NSString *detail = a830SafeNSString(compiled.error_detail_utf8, @"a830CompileAirPooled failed");
            a830LogDiag("[A830DirectMetal] CS compile FAIL fn=%s entry=%s cls=%s st=%d fc=%u bc=%lu: %s",
                        csPubName.empty() ? "(null)" : csPubName.c_str(),
                        csEntryName.empty() ? "(null)" : csEntryName.c_str(),
                        class_getName(object_getClass(computeFunction)),
                        static_cast<int>(st), csFcCount,
                        static_cast<unsigned long>(bc ? bc.length : 0u),
                        compiled.error_detail_utf8 ? compiled.error_detail_utf8 : "a830CompileAirPooled failed");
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
            NSString *detail = a830SafeNSString(errBuf, @"Gen8 errata verification failed");
            a830LogDiag("[A830DirectMetal] CS errata FAIL fn=%s: %s",
                        csPubName.empty() ? "(null)" : csPubName.c_str(), errBuf);
            nm_air_shader_free(&compiled);
            if (error) {
                *error = [NSError errorWithDomain:@"A830DirectMetal" code:3
                                         userInfo:@{NSLocalizedDescriptionKey: detail}];
            }
            return nil;
        }
    }

    MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
    desc.computeFunction = [computeFunction isKindOfClass:[A830DirectMetalSpecializedFunction class]]
                               ? reinterpret_cast<A830DirectMetalSpecializedFunction *>(computeFunction)->_baseFunction
                               : computeFunction;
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
    pso->_imageblockDataSize = 0u;
    pso->_usesVaTable = NO;
    if (r.bindings && r.binding_count > 0u) {
        pso->_bindings.assign(r.bindings, r.bindings + r.binding_count);
        for (const auto &b : pso->_bindings) {
            if (b.kind == NM_AIR_BIND_IMAGEBLOCK) {
                pso->_imageblockDataSize = b.type_size ? b.type_size : b.buffer_size;
                pso->_usesVaTable = YES;
            } else if (b.kind == NM_AIR_BIND_BUFFER_CONSTANT && b.metal_index == 31u &&
                       std::strcmp(b.name, "__nm_buf_va_table") == 0) {
                pso->_usesVaTable = YES;
            }
            if (b.metal_index < 32u) {
                pso->_bufSlotMask |= (1u << b.metal_index);
                if (b.metal_index + 1u > pso->_maxBufSlot) pso->_maxBufSlot = b.metal_index + 1u;
            }
            if (b.desc_set == 0u && b.desc_slot > pso->_maxDescSlot) {
                pso->_maxDescSlot = b.desc_slot;
            }
        }
    }
    if (r.inline_samplers && r.inline_sampler_count > 0u) {
        pso->_inlineSamplers.assign(r.inline_samplers, r.inline_samplers + r.inline_sampler_count);
        for (const auto &is : pso->_inlineSamplers) {
            if (is.desc_set == 0u && is.desc_slot > pso->_maxDescSlot) {
                pso->_maxDescSlot = is.desc_slot;
            }
        }
    }

    // Upload 128B-aligned Adreno 830v2 Gen8 ISA into GPU BO
    if (!a830AllocBo(_boConn, _boCtxHandle, compiled.ir3_byte_count, A830_BO_CPU_MAP, pso->_shaderBo) ||
        !a830AllocBo(_boConn, _boCtxHandle, 4096ULL, A830_BO_CPU_MAP | A830_BO_IB1, pso->_pm4Bo)) {
        a830LogDiag("[A830DirectMetal] CS BO alloc FAIL fn=%s ir3=%zu",
                    csPubName.empty() ? "(null)" : csPubName.c_str(), compiled.ir3_byte_count);
        nm_air_shader_free(&compiled);
        if (error) {
            *error = [NSError errorWithDomain:@"A830DirectMetal" code:4
                                     userInfo:@{NSLocalizedDescriptionKey: @"Failed to allocate GPU BO for compute pipeline"}];
        }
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
    hw.bindlessMask       = pso->_usesBindless ? 0xFu : 0u;
    hw.nSamp              = r.num_samp;
    hw.nUav               = r.num_uavs;
    hw.earlyPreamble      = (r.flags & NM_AIR_REFL_EARLY_PREAMBLE) != 0u;
    hw.mergedRegs         = (r.flags & NM_AIR_REFL_MERGED_REGS) != 0u;
    hw.pvtMemPerWave      = (r.flags & NM_AIR_REFL_PVTMEM_PER_WAVE) != 0u;
    hw.forceLinearDisp    = (r.flags & NM_AIR_REFL_CS_FORCE_LINEAR) != 0u;
    hw.roundRobinMode     = (r.flags & NM_AIR_REFL_CS_ROUND_ROBIN) != 0u;
    pso->_usesSimdgroupMatrix = (r.flags & NM_AIR_REFL_USES_SIMDGROUP_MATRIX) != 0u;
    if (r.pvtmem_size_bytes > 0u) {
        uint64_t pf = (static_cast<uint64_t>(r.pvtmem_size_bytes) + 511ULL) & ~511ULL;
        uint64_t p2 = 512ULL;
        while (p2 < pf && p2 < (1ULL << 20)) p2 <<= 1u;
        const uint64_t slots = hw.pvtMemPerWave ? 8192ULL : 4096ULL;
        const uint64_t perSp = ((p2 * slots) + 4095ULL) & ~4095ULL;
        const uint64_t totBo = perSp * 6ULL; // Adreno 830 has 6 SPs!
        if (a830AllocBo(_boConn, _boCtxHandle, totBo, 0u, pso->_pvtBo)) {
            hw.pvtMemIova     = pso->_pvtBo.iova;
            hw.pvtMemPerFiber = static_cast<uint32_t>(p2);
            hw.pvtMemPerSp    = static_cast<uint32_t>(perSp);
        }
    }
    pso->_hwDesc = hw;

    // Pre-bake SP_CS_* static PM4 state block once into pso->_pm4Bo!
    a830::pm4::Pm4Writer pw(reinterpret_cast<uint32_t *>(pso->_pm4Bo.cpuPtr), 1024u);
    a830::gen8::emitA830ComputePipeline(pw, hw);
    pso->_pm4Dwords = pw.dwordsWritten();
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    if (reflection) {
        NSArray *bindings = a830BuildReflectionBindings(compiled.reflection);
        *reflection = [[A830DirectMetalComputeReflection alloc] initWithBindings:bindings];
        if (!*reflection || bindings.count == 0) {
            fprintf(stderr, "[A830DirectMetal] CS refl diag: fn=%s r.bind=%u built=%lu refl=%p\n",
                    computeFunction.name ? [computeFunction.name UTF8String] : "(null)",
                    compiled.reflection.binding_count, (unsigned long)bindings.count, (__bridge void *)(*reflection));
        }
    }

    nm_air_shader_free(&compiled);
    return reinterpret_cast<id<MTLComputePipelineState>>(pso);
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                                                           options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                             error:(NSError **)error {
    return [self a830NewComputePipelineWithFunction:fn linkedFunctions:nil options:options reflection:reflection error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)fn error:(NSError **)error {
    return [self a830NewComputePipelineWithFunction:fn linkedFunctions:nil options:MTLPipelineOptionNone reflection:nil error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                                                             options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                               error:(NSError **)error {
    id linked = (desc && [desc respondsToSelector:@selector(linkedFunctions)]) ? desc.linkedFunctions : nil;
    return [self a830NewComputePipelineWithFunction:desc.computeFunction linkedFunctions:linked options:options reflection:reflection error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc error:(NSError **)error {
    id linked = (desc && [desc respondsToSelector:@selector(linkedFunctions)]) ? desc.linkedFunctions : nil;
    return [self a830NewComputePipelineWithFunction:desc.computeFunction linkedFunctions:linked options:MTLPipelineOptionNone reflection:nil error:error];
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                          completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:fn error:&err];
    if (handler) handler(pso, err);
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)fn
                                    options:(MTLPipelineOption)options
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler {
    NSError *err = nil;
    MTLAutoreleasedComputePipelineReflection refl = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:fn options:options reflection:&refl error:&err];
    if (handler) handler(pso, refl, err);
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)desc
                            completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler {
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:desc error:&err];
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
    NSData *vsBc = nil;
    NSData *fsBc = nil;
    std::string vsEntryName, vsPubName, fsEntryName, fsPubName;
    const NmAirFuncConstValue *vsFcs = nullptr, *fsFcs = nullptr;
    uint32_t vsFcCount = 0u, fsFcCount = 0u;
    if (vsFn) a830ExtractFunctionCompileInputs(vsFn, &vsBc, vsEntryName, vsPubName, &vsFcs, &vsFcCount);
    if (fsFn) a830ExtractFunctionCompileInputs(fsFn, &fsBc, fsEntryName, fsPubName, &fsFcs, &fsFcCount);

    if ((vsBc && vsBc.length >= 4) || (fsBc && fsBc.length >= 4)) {
        if (!_airCompilerPoolReady) {
            if (error) {
                *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                         userInfo:@{NSLocalizedDescriptionKey: @"Gen8 nm_air compiler pool unavailable"}];
            }
            return nil;
        }
        const bool wantVs = (vsBc && vsBc.length >= 4);
        const bool wantFs = (fsBc && fsBc.length >= 4);
        A830LinkedCompileStorage vsLinkedStore{};
        A830LinkedCompileStorage fsLinkedStore{};
        NmAirCompileRequest vsReq{};
        NmAirCompileRequest fsReq{};
        const uint32_t msaaSampleCount = static_cast<uint32_t>(desc.rasterSampleCount ? desc.rasterSampleCount : 1);
        uint32_t msaaCompileFlags = 0u;
        if (msaaSampleCount == 2u) {
            msaaCompileFlags = NM_AIR_FLAG_RASTER_SAMPLES_2;
        } else if (msaaSampleCount >= 4u) {
            msaaCompileFlags = NM_AIR_FLAG_RASTER_SAMPLES_4;
        } else {
            msaaCompileFlags = NM_AIR_FLAG_SINGLE_SAMPLE;
        }
        if (wantVs) {
            vsReq.bitcode_bytes       = reinterpret_cast<const uint8_t *>(vsBc.bytes);
            vsReq.bitcode_size        = vsBc.length;
            vsReq.function_name       = vsEntryName.empty() ? nullptr : vsEntryName.c_str();
            vsReq.flags               = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS | msaaCompileFlags;
            vsReq.func_constants      = vsFcs;
            vsReq.func_constant_count = vsFcCount;
            id vsLinked = [desc respondsToSelector:@selector(vertexLinkedFunctions)] ? desc.vertexLinkedFunctions : nil;
            a830PopulateLinkedAndStitched(vsLinked, vsFn, vsLinkedStore, vsReq);
        }
        if (wantFs) {
            fsReq.bitcode_bytes       = reinterpret_cast<const uint8_t *>(fsBc.bytes);
            fsReq.bitcode_size        = fsBc.length;
            fsReq.function_name       = fsEntryName.empty() ? nullptr : fsEntryName.c_str();
            fsReq.flags               = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS | NM_AIR_FLAG_FS_DESC_SET_1 | msaaCompileFlags;
            fsReq.func_constants      = fsFcs;
            fsReq.func_constant_count = fsFcCount;
            id fsLinked = [desc respondsToSelector:@selector(fragmentLinkedFunctions)] ? desc.fragmentLinkedFunctions : nil;
            a830PopulateLinkedAndStitched(fsLinked, fsFn, fsLinkedStore, fsReq);
        }

        NmAirStatus vsSt = NM_AIR_OK;
        __block NmAirStatus fsSt = NM_AIR_OK;
        if (wantVs && wantFs && _airCompilerPool.maxWorkers() > 1u) {
            // Deadlock-free concurrent VS || FS compilation across AirCompilerPool slots
            dispatch_group_t grp = dispatch_group_create();
            NmAirCompileRequest *fsReqPtr = &fsReq;
            NmAirCompiledShader *fsShaderPtr = &fsShader;
            int *fsHitPtr = &fsCacheHit;
            dispatch_group_async(grp, a830AirCompileQueue(), ^{
                @autoreleasepool {
                    fsSt = a830CompileAirPooled(self, fsReqPtr, fsShaderPtr, fsHitPtr);
                }
            });
            vsSt = a830CompileAirPooled(self, &vsReq, &vsShader, &vsCacheHit);
            dispatch_group_wait(grp, DISPATCH_TIME_FOREVER);
        } else {
            if (wantVs) vsSt = a830CompileAirPooled(self, &vsReq, &vsShader, &vsCacheHit);
            if (wantFs && (!wantVs || vsSt == NM_AIR_OK)) {
                fsSt = a830CompileAirPooled(self, &fsReq, &fsShader, &fsCacheHit);
            }
        }

        if (wantVs) {
            if (vsSt != NM_AIR_OK || !vsShader.ir3_bytes || vsShader.ir3_byte_count == 0u) {
                NSString *detail = a830SafeNSString(vsShader.error_detail_utf8, @"VS a830CompileAirPooled failed");
                a830LogDiag("[A830DirectMetal] VS compile FAIL fn=%s entry=%s st=%d fc=%u: %s",
                            vsPubName.empty() ? "(null)" : vsPubName.c_str(),
                            vsEntryName.empty() ? "(null)" : vsEntryName.c_str(),
                            static_cast<int>(vsSt), vsFcCount,
                            vsShader.error_detail_utf8 ? vsShader.error_detail_utf8 : "VS a830CompileAirPooled failed");
                nm_air_shader_free(&vsShader);
                nm_air_shader_free(&fsShader);
                if (error) {
                    *error = [NSError errorWithDomain:@"A830DirectMetal" code:static_cast<NSInteger>(vsSt)
                                             userInfo:@{NSLocalizedDescriptionKey: detail}];
                }
                return nil;
            }
            hasVs = true;
        }
        if (wantFs) {
            if (fsSt != NM_AIR_OK || !fsShader.ir3_bytes || fsShader.ir3_byte_count == 0u) {
                NSString *detail = a830SafeNSString(fsShader.error_detail_utf8, @"FS a830CompileAirPooled failed");
                a830LogDiag("[A830DirectMetal] FS compile FAIL fn=%s entry=%s st=%d fc=%u: %s",
                            fsPubName.empty() ? "(null)" : fsPubName.c_str(),
                            fsEntryName.empty() ? "(null)" : fsEntryName.c_str(),
                            static_cast<int>(fsSt), fsFcCount,
                            fsShader.error_detail_utf8 ? fsShader.error_detail_utf8 : "FS a830CompileAirPooled failed");
                nm_air_shader_free(&vsShader);
                nm_air_shader_free(&fsShader);
                if (error) {
                    *error = [NSError errorWithDomain:@"A830DirectMetal" code:static_cast<NSInteger>(fsSt)
                                             userInfo:@{NSLocalizedDescriptionKey: detail}];
                }
                return nil;
            }
            hasFs = true;
        }
        if (hasVs) {
            const NmAirStatus lst = nm_air_link_vs_fs(
                &vsShader.reflection, hasFs ? &fsShader.reflection : nullptr, &linkage);
            if (lst != NM_AIR_OK) {
                fprintf(stderr, "[A830DirectMetal] VS+FS link FAIL vs=%s fs=%s st=%d\n",
                        vsFn.name ? [vsFn.name UTF8String] : "(null)",
                        fsFn.name ? [fsFn.name UTF8String] : "(null)",
                        static_cast<int>(lst));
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

    MTLRenderPipelineDescriptor *baseDesc = desc;
    if ((vsFn && [vsFn isKindOfClass:[A830DirectMetalSpecializedFunction class]]) ||
        (fsFn && [fsFn isKindOfClass:[A830DirectMetalSpecializedFunction class]])) {
        baseDesc = [desc copy];
        if (vsFn && [vsFn isKindOfClass:[A830DirectMetalSpecializedFunction class]]) {
            baseDesc.vertexFunction = reinterpret_cast<A830DirectMetalSpecializedFunction *>(vsFn)->_baseFunction;
        }
        if (fsFn && [fsFn isKindOfClass:[A830DirectMetalSpecializedFunction class]]) {
            baseDesc.fragmentFunction = reinterpret_cast<A830DirectMetalSpecializedFunction *>(fsFn)->_baseFunction;
        }
    }
    A830DirectMetalRenderPipeline *pso =
        [[A830DirectMetalRenderPipeline alloc] initWithDevice:reinterpret_cast<id<MTLDevice>>(self)
                                      pipelineStateDescriptor:baseDesc];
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
    pso->_vsName     = vsFn.name;
    pso->_fsName     = fsFn.name;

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
                    if (b.kind == NM_AIR_BIND_FRAMEBUFFER_FETCH || b.desc_set != 0u) continue;
                    pso->_vsHasBindless = YES;
                    if (b.desc_slot > pso->_vsMaxDescSlot) pso->_vsMaxDescSlot = b.desc_slot;
                }
            }
            if (vr.inline_samplers && vr.inline_sampler_count > 0u) {
                pso->_vsInlineSamplers.assign(vr.inline_samplers, vr.inline_samplers + vr.inline_sampler_count);
                for (const auto &is : pso->_vsInlineSamplers) {
                    if (is.desc_set != 0u) continue;
                    pso->_vsHasBindless = YES;
                    if (is.desc_slot > pso->_vsMaxDescSlot) pso->_vsMaxDescSlot = is.desc_slot;
                    A830PrebakedInlineSampler ps{};
                    ps.descSlot = is.desc_slot;
                    a830BakeInlineSamplerDesc(is, ps.hwDesc);
                    pso->_vsPrebakedSamplers.push_back(ps);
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
                        const BOOL isConstStep = (ld != nil) &&
                            (ld.stepFunction == MTLVertexStepFunctionConstant ||
                             (ld.stepFunction == MTLVertexStepFunctionPerInstance && ld.stepRate == 0));
                        bs.stride = (!ld || isConstStep) ? 0u : static_cast<uint32_t>(ld.stride);
                        if (ld && !isConstStep && ld.stepFunction == MTLVertexStepFunctionPerInstance) {
                            const uint32_t sr = static_cast<uint32_t>(std::min<NSUInteger>(ld.stepRate, 0xFFFFu));
                            bs.stepFunction = 1u | (sr << 16u);
                        } else {
                            bs.stepFunction = 0u;
                        }
                        metalToBinding[mb]  = static_cast<int32_t>(pso->_vfdBindings.size());
                        pso->_vfdBindings.push_back(bs);
                    }
                    if (pso->_vfdAttrs.size() < 16u) {
                        A830VfdAttrSpec as{};
                        as.bindingSlot = static_cast<uint32_t>(metalToBinding[mb]);
                        as.offset      = static_cast<uint32_t>(ad.offset);
                        as.nmFormat    = nmFmt;
                        as.dstRegid    = (static_cast<uint32_t>(inSlot.regid) & 0xFFu) |
                                         ((static_cast<uint32_t>(inSlot.compmask) & 0xFu) << 8u);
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
                    if (b.kind == NM_AIR_BIND_FRAMEBUFFER_FETCH || b.desc_set != 1u) continue;
                    pso->_fsHasBindless = YES;
                    if (b.desc_slot > pso->_fsMaxDescSlot) pso->_fsMaxDescSlot = b.desc_slot;
                }
            }
            if (fr.inline_samplers && fr.inline_sampler_count > 0u) {
                pso->_fsInlineSamplers.assign(fr.inline_samplers, fr.inline_samplers + fr.inline_sampler_count);
                for (const auto &is : pso->_fsInlineSamplers) {
                    if (is.desc_set != 1u) continue;
                    pso->_fsHasBindless = YES;
                    if (is.desc_slot > pso->_fsMaxDescSlot) pso->_fsMaxDescSlot = is.desc_slot;
                    A830PrebakedInlineSampler ps{};
                    ps.descSlot = is.desc_slot;
                    a830BakeInlineSamplerDesc(is, ps.hwDesc);
                    pso->_fsPrebakedSamplers.push_back(ps);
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
                mrts[i].color_write_mask = a830::pm4::mtlColorWriteMaskToNm(static_cast<uint32_t>(ca.writeMask));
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
                hasVs ? &linkage : nullptr,
                static_cast<uint32_t>(desc.rasterSampleCount ? desc.rasterSampleCount : 1),
                mrtCount, mrts);
            if (desc.alphaToCoverageEnabled) {
                pso->_pipeBundle.ext2.ext2_flags |= NM_EXT2_FLAG_ALPHA_TO_COVERAGE;
            }
            if (desc.alphaToOneEnabled) {
                pso->_pipeBundle.ext2.ext2_flags |= NM_EXT2_FLAG_ALPHA_TO_ONE;
            }
            if (!desc.rasterizationEnabled) {
                pso->_pipeBundle.ext2.ext2_flags |= NM_EXT2_FLAG_RASTER_DISCARD;
            }
            // Allocate 6-SP private scratch memory BOs if VS or FS spills registers (pvtmem_size_bytes > 0).
            // SP_*_PVT_MEM_SIZE is PER-SP stride; Adreno 830 has 6 SPs (matches nmv2_pm4_encoder.c:5399).
            auto allocStagePvt = [&](uint32_t rawBytes, bool perWave, A830BoAllocation &outBo,
                                     uint64_t &outVa, uint32_t &outPerItem, uint32_t &outPerSp) {
                uint64_t pf = (static_cast<uint64_t>(rawBytes) + 511ULL) & ~511ULL;
                uint64_t p2 = 512ULL;
                while (p2 < pf && p2 < (1ULL << 20)) p2 <<= 1u;
                const uint64_t slots = perWave ? 8192ULL : 4096ULL;
                const uint64_t perSp = ((p2 * slots) + 4095ULL) & ~4095ULL;
                const uint64_t totBo = perSp * 6ULL;
                if (a830AllocBo(_boConn, _boCtxHandle, totBo, 0u, outBo)) {
                    outVa      = outBo.iova;
                    outPerItem = static_cast<uint32_t>(p2);
                    outPerSp   = static_cast<uint32_t>(perSp);
                }
            };
            if (vsShader.reflection.pvtmem_size_bytes > 0u) {
                const bool pw = (vsShader.reflection.flags & NM_AIR_REFL_PVTMEM_PER_WAVE) != 0u;
                allocStagePvt(vsShader.reflection.pvtmem_size_bytes, pw, pso->_vsPvtBo,
                              pso->_pipeBundle.ext2.vs_pvtmem_va,
                              pso->_pipeBundle.ext2.vs_pvtmem_size_per_item,
                              pso->_pipeBundle.ext2.vs_pvtmem_total_size);
                if (pw && pso->_pipeBundle.ext2.vs_pvtmem_va) {
                    pso->_pipeBundle.ext2.ext2_flags |= NM_EXT2_FLAG_VS_PVT_PER_WAVE;
                }
            }
            if (hasFs && fsShader.reflection.pvtmem_size_bytes > 0u) {
                const bool pw = (fsShader.reflection.flags & NM_AIR_REFL_PVTMEM_PER_WAVE) != 0u;
                allocStagePvt(fsShader.reflection.pvtmem_size_bytes, pw, pso->_fsPvtBo,
                              pso->_pipeBundle.ext2.fs_pvtmem_va,
                              pso->_pipeBundle.ext2.fs_pvtmem_size_per_item,
                              pso->_pipeBundle.ext2.fs_pvtmem_total_size);
                if (pw && pso->_pipeBundle.ext2.fs_pvtmem_va) {
                    pso->_pipeBundle.ext2.ext2_flags |= NM_EXT2_FLAG_FS_PVT_PER_WAVE;
                }
            }
            pso->_hasRealShaders = YES;
            if (std::getenv("A830_DEBUG_QC") != nullptr) {
                fprintf(stderr, "[A830Dbg] PSO vs=%s fs=%s vfdB=%zu vfdA=%zu vsBind=%zu vsInlSmp=%zu fsBind=%zu fsInlSmp=%zu mrt0Blend=%u(sRGB=%u,dRGB=%u)\n",
                        vsFn.name ? [vsFn.name UTF8String] : "?",
                        fsFn.name ? [fsFn.name UTF8String] : "?",
                        pso->_vfdBindings.size(), pso->_vfdAttrs.size(),
                        pso->_vsBindings.size(), pso->_vsInlineSamplers.size(),
                        pso->_fsBindings.size(), pso->_fsInlineSamplers.size(),
                        mrts[0].blend_enable, mrts[0].src_rgb_factor, mrts[0].dst_rgb_factor);
                for (const auto &b : pso->_vsBindings) {
                    fprintf(stderr, "  VS bind: kind=%u metalIdx=%u set=%u slot=%u sz=%llu\n",
                            b.kind, b.metal_index, b.desc_set, b.desc_slot, (unsigned long long)b.buffer_size);
                }
                for (const auto &b : pso->_fsBindings) {
                    fprintf(stderr, "  FS bind: kind=%u metalIdx=%u set=%u slot=%u sz=%llu\n",
                            b.kind, b.metal_index, b.desc_set, b.desc_slot, (unsigned long long)b.buffer_size);
                }
                for (const auto &is : pso->_fsInlineSamplers) {
                    fprintf(stderr, "  FS inlSmp: set=%u slot=%u min=%u mag=%u addr=%u,%u unnorm=%u\n",
                            is.desc_set, is.desc_slot, is.min_filter, is.mag_filter, is.address_s, is.address_t, is.unnormalized_coords);
                }
                for (const auto &a : pso->_vfdAttrs) {
                    fprintf(stderr, "  VFD attr: bslot=%u off=%u nmFmt=%u reg=%u\n",
                            a.bindingSlot, a.offset, a.nmFormat, a.dstRegid);
                }
            }
        }

        if (a830AllocBo(_boConn, _boCtxHandle, 4096ULL, A830_BO_CPU_MAP | A830_BO_IB1, pso->_pm4Bo)) {
            uint32_t sdsWords = 0u;
            if (pso->_hasRealShaders &&
                nm_pm4_a830_compile_pso_draw_state(&pso->_pipeBundle.pl,
                                                   &pso->_pipeBundle.mrt,
                                                   &pso->_pipeBundle.link,
                                                   &pso->_pipeBundle.ext2,
                                                   reinterpret_cast<uint32_t *>(pso->_pm4Bo.cpuPtr),
                                                   1024u,
                                                   &sdsWords) == NM_EMIT_OK &&
                sdsWords > 0u) {
                pso->_sdsIova               = pso->_pm4Bo.iova;
                pso->_sdsDwords             = sdsWords;
                pso->_psoHeader.magic       = a830::pm4::kPrebakedPsoMagic;
                pso->_psoHeader.chipId      = a830::pm4::kChipIdA830v2;
                pso->_psoHeader.pm4Dwords   = sdsWords;
                pso->_psoHeader.flags       = a830::pm4::kPsoFlagTrianglePipeline;
                pso->_psoHeader.pm4BlockIova = pso->_pm4Bo.iova;
                pso->_psoHeader.dgenRastMode = a830::pm4::kDgenRastLines;
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
            } else {
                a830::pm4::Pm4Writer pw(reinterpret_cast<uint32_t *>(pso->_pm4Bo.cpuPtr), 1024u);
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
    }

    if (reflection) {
        NSArray *vb = hasVs ? a830BuildReflectionBindings(vsShader.reflection) : @[];
        NSArray *fb = hasFs ? a830BuildReflectionBindings(fsShader.reflection) : @[];
        *reflection = [[A830DirectMetalRenderReflection alloc] initWithVertexBindings:vb fragmentBindings:fb];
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

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithMeshDescriptor:(id)desc
                                                               options:(MTLPipelineOption)options
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                                 error:(NSError **)error {
    (void)desc; (void)options;
    if (reflection) *reflection = nil;
    if (error) {
        *error = [NSError errorWithDomain:@"A830DirectMetal" code:99
                                 userInfo:@{NSLocalizedDescriptionKey: @"Mesh pipelines are not implemented"}];
    }
    return nil;
}

- (void)newRenderPipelineStateWithMeshDescriptor:(id)desc
                                         options:(MTLPipelineOption)options
                               completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler {
    NSError *err = nil;
    (void)[self newRenderPipelineStateWithMeshDescriptor:desc options:options reflection:nil error:&err];
    if (handler) handler(nil, nil, err);
}

@end
