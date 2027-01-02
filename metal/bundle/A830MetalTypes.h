// SPDX-License-Identifier: MIT
// Shared POD types, forward declarations, diagnostics, and base runtime helpers.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <dispatch/dispatch.h>
#include <unistd.h>

#include "a830_ring_abi.h"
#include "a830_pm4/descriptors_a830.h"
#include "a830_iokit_loader.hpp"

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

typedef NS_ENUM(uint8_t, A830TextureAdapterKind) {
    A830TextureAdapterNone            = 0,
    A830TextureAdapterCpuLinearStride = 1, // Generic 1-plane TPL1 64B alignment adapter
    A830TextureAdapterCpuRgb2p        = 2, // Apple 2-plane RGB+A (540/542/543/544)
    A830TextureAdapterGpuRotate       = 3, // Hardware A2D rotated resolve
    A830TextureAdapterGpuYuvToRgb     = 4, // Hardware GPU compute YCbCr (NV12/P010) -> RGB
};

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

// Unified diagnostics, lock-free dedup, runtime control flags, and offline dumps.
#include "A830MetalDiagnostics.h"

// Cross-TU cold/descriptor helpers (defined in A830MetalSupport.mm).
A830_INTERNAL NSString *a830SafeNSString(const char *s, NSString *fallback);
A830_INTERNAL const uint32_t *a830NullTextureDesc(void);
A830_INTERNAL const uint32_t *a830DefaultSamplerDesc(void);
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

#ifdef __cplusplus
}
#endif

// Hot-path inline helpers shared across all modules (zero indirect call).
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
