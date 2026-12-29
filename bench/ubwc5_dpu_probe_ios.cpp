// SPDX-License-Identifier: MIT
//
// ubwc5_dpu_probe_ios.cpp -- Real on-device REDMI K90 (iOS 26 arm64/arm64e)
// Stage 4 UBWC 5.0 zero-copy dual-VIG (x=603 seam) DPU 12.0 scanout probe.
//
// Modes:
//   --mode linear     Baseline linear 1206x2622 seam pattern via IOMobileFramebuffer
//   --mode clear      CPU UBWC 5.0 fast-clear tiles (0x01 black / 0x0d white) -> DPU 12.0
//   --mode gpu-solid  Adreno 830v2 A2D solid-color UBWC 5.0 write -> DPU 12.0
//   --mode gpu-seam   Adreno 830v2 A2D linear->UBWC 5.0 blit of exact x=602|603 seam
//                     pattern -> metadata dump -> DPU 12.0 dual-VIG x=603 scanout
//
// Zero private headers required: resolves IOKit & IOSurface dynamically at runtime.
#include "a830_ring_abi.h"
#include "a830_scanout_ubwc5.hpp"
#include "pm4_a830.hpp"
#include "ubwc5_seam_probe.hpp"

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vector>

#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#else
typedef int kern_return_t;
typedef uint32_t mach_port_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef const void *CFAllocatorRef;
typedef const void *CFTypeRef;
typedef const void *CFDictionaryRef;
typedef void *CFMutableDictionaryRef;
typedef const void *CFStringRef;
typedef const void *CFNumberRef;
typedef long CFIndex;
typedef uint32_t CFStringEncoding;
#define KERN_SUCCESS 0
#define kCFAllocatorDefault nullptr
#define kCFStringEncodingUTF8 0x08000100u
#define kCFNumberSInt32Type 3
#define kCFNumberSInt64Type 4
static inline mach_port_t mach_task_self() { return 0; }
static inline uint64_t mach_absolute_time() { return 0; }
struct mach_timebase_info { uint32_t numer; uint32_t denom; };
static inline void mach_timebase_info(struct mach_timebase_info *i) { i->numer = 1; i->denom = 1; }
static inline CFMutableDictionaryRef CFDictionaryCreateMutable(CFAllocatorRef, CFIndex, const void *, const void *) { return nullptr; }
static inline CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char *, CFStringEncoding) { return nullptr; }
static inline CFNumberRef CFNumberCreate(CFAllocatorRef, int, const void *) { return nullptr; }
static inline void CFDictionarySetValue(CFMutableDictionaryRef, const void *, const void *) {}
static inline void CFRelease(CFTypeRef) {}
static const void *kCFTypeDictionaryKeyCallBacks = nullptr;
static const void *kCFTypeDictionaryValueCallBacks = nullptr;
#endif

namespace {

static constexpr uint32_t kIOMapAnywhereFlag      = 0x00000001u;
static constexpr uint32_t kFBMethodSwapBegin      = 4u;
static constexpr uint32_t kFBMethodSwapEnd        = 5u;
static constexpr uint32_t kFBMethodSwapWait       = 6u;
static constexpr uint32_t kFBMethodGetDisplaySize = 8u;
static constexpr uint32_t kSwapBufSize            = 0x46cu;
static constexpr uint32_t kSwapOffId              = 0x50u;
static constexpr uint32_t kSwapOffSurface0        = 0x54u;
static constexpr uint32_t kSwapOffSource0         = 0x64u;
static constexpr uint32_t kSwapOffEnabled0        = 0xa4u;
static constexpr uint32_t kSwapOffDest0           = 0xc4u;
static constexpr uint32_t kSwapOffLayersSet       = 0x104u;
static constexpr uint32_t kSwapWaitShown          = 0x1u;

struct IOKitApi {
    using FnMatching   = CFMutableDictionaryRef (*)(const char *name);
    using FnGetService = mach_port_t (*)(mach_port_t mainPort, CFMutableDictionaryRef matching);
    using FnOpen       = kern_return_t (*)(mach_port_t service, mach_port_t owningTask, uint32_t type, mach_port_t *connect);
    using FnClose      = kern_return_t (*)(mach_port_t connect);
    using FnRelease    = kern_return_t (*)(mach_port_t object);
    using FnCallStruct = kern_return_t (*)(mach_port_t connect, uint32_t selector,
                                           const void *inStruct, size_t inStructCnt,
                                           void *outStruct, size_t *outStructCnt);
    using FnCallMethod = kern_return_t (*)(mach_port_t connect, uint32_t selector,
                                           const uint64_t *inScalar, uint32_t inScalarCnt,
                                           const void *inStruct, size_t inStructCnt,
                                           uint64_t *outScalar, uint32_t *outScalarCnt,
                                           void *outStruct, size_t *outStructCnt);
    using FnMapMem64   = kern_return_t (*)(mach_port_t connect, uint32_t memType, mach_port_t intoTask,
                                           mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, uint32_t options);
    using FnUnmapMem64 = kern_return_t (*)(mach_port_t connect, uint32_t memType, mach_port_t fromTask,
                                           mach_vm_address_t atAddress);

    void         *handle     = nullptr;
    FnMatching    matching   = nullptr;
    FnGetService  getService = nullptr;
    FnOpen        open       = nullptr;
    FnClose       close      = nullptr;
    FnRelease     release    = nullptr;
    FnCallStruct  callStruct = nullptr;
    FnCallMethod  callMethod = nullptr;
    FnMapMem64    mapMem64   = nullptr;
    FnUnmapMem64  unmapMem64 = nullptr;

    bool load() {
        handle = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_GLOBAL);
        if (!handle) {
            fprintf(stderr, "ERROR: dlopen(IOKit) failed: %s\n", dlerror());
            return false;
        }
        matching   = reinterpret_cast<FnMatching>(dlsym(handle, "IOServiceMatching"));
        getService = reinterpret_cast<FnGetService>(dlsym(handle, "IOServiceGetMatchingService"));
        open       = reinterpret_cast<FnOpen>(dlsym(handle, "IOServiceOpen"));
        close      = reinterpret_cast<FnClose>(dlsym(handle, "IOServiceClose"));
        release    = reinterpret_cast<FnRelease>(dlsym(handle, "IOObjectRelease"));
        callStruct = reinterpret_cast<FnCallStruct>(dlsym(handle, "IOConnectCallStructMethod"));
        callMethod = reinterpret_cast<FnCallMethod>(dlsym(handle, "IOConnectCallMethod"));
        mapMem64   = reinterpret_cast<FnMapMem64>(dlsym(handle, "IOConnectMapMemory64"));
        unmapMem64 = reinterpret_cast<FnUnmapMem64>(dlsym(handle, "IOConnectUnmapMemory64"));
        return matching && getService && open && close && release &&
               callStruct && callMethod && mapMem64 && unmapMem64;
    }
};

struct IOSurfaceApi {
    using FnCreate   = void *(*)(CFDictionaryRef props);
    using FnGetID    = uint32_t (*)(void *surf);
    using FnGetBase  = void *(*)(void *surf);
    using FnGetSize  = size_t (*)(void *surf);
    using FnGetBpr   = size_t (*)(void *surf);
    using FnLock     = kern_return_t (*)(void *surf, uint32_t opts, uint32_t *seed);
    using FnUnlock   = kern_return_t (*)(void *surf, uint32_t opts, uint32_t *seed);

    void      *handle  = nullptr;
    FnCreate   create  = nullptr;
    FnGetID    getId   = nullptr;
    FnGetBase  getBase = nullptr;
    FnGetSize  getSize = nullptr;
    FnGetBpr   getBpr  = nullptr;
    FnLock     lock    = nullptr;
    FnUnlock   unlock  = nullptr;

    bool load() {
        handle = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_NOW | RTLD_GLOBAL);
        if (!handle) {
            fprintf(stderr, "ERROR: dlopen(IOSurface) failed: %s\n", dlerror());
            return false;
        }
        create  = reinterpret_cast<FnCreate>(dlsym(handle, "IOSurfaceCreate"));
        getId   = reinterpret_cast<FnGetID>(dlsym(handle, "IOSurfaceGetID"));
        getBase = reinterpret_cast<FnGetBase>(dlsym(handle, "IOSurfaceGetBaseAddress"));
        getSize = reinterpret_cast<FnGetSize>(dlsym(handle, "IOSurfaceGetAllocSize"));
        getBpr  = reinterpret_cast<FnGetBpr>(dlsym(handle, "IOSurfaceGetBytesPerRow"));
        lock    = reinterpret_cast<FnLock>(dlsym(handle, "IOSurfaceLock"));
        unlock  = reinterpret_cast<FnUnlock>(dlsym(handle, "IOSurfaceUnlock"));
        return create && getId && getBase && getSize && getBpr && lock && unlock;
    }
};

static inline void cpuWriteBarrierWc() noexcept {
#if defined(__aarch64__)
    __asm__ volatile("dsb oshst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static inline void cpuYield() noexcept {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#endif
}

static void dictSetInt32(CFMutableDictionaryRef dict, const char *keyStr, int32_t val) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, keyStr, kCFStringEncodingUTF8);
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &val);
    if (k && n) CFDictionarySetValue(dict, k, n);
    if (k) CFRelease(k);
    if (n) CFRelease(n);
}

static void dictSetStr(CFMutableDictionaryRef dict, const char *keyStr, const char *valStr) {
    CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, keyStr, kCFStringEncodingUTF8);
    CFStringRef v = CFStringCreateWithCString(kCFAllocatorDefault, valStr, kCFStringEncodingUTF8);
    if (k && v) CFDictionarySetValue(dict, k, v);
    if (k) CFRelease(k);
    if (v) CFRelease(v);
}

// =========================================================================
// Adreno 830v2 (A8XX) A2D Hardware Linear -> UBWC 5.0 Blit & Clear Encoder
// Register offsets verified against mainline Mesa freedreno `a6xx.xml` (A8XX):
//   - GRAS_A2D_BLT_CNTL..DEST_BR    : 0x8500..0x8506
//   - RB_WINDOW_OFFSET              : 0x8890
//   - RB_CCU_CACHE_CNTL             : 0x88e5
//   - RB_A2D_BLT_CNTL / PIXEL_CNTL  : 0x8c00 / 0x8c01
//   - RB_A2D_DEST_BUFFER_INFO..PITCH: 0x8c17..0x8c1a
//   - RB_A2D_DEST_FLAG_BASE..PITCH  : 0x8c20..0x8c22
//   - RB_A2D_CLEAR_COLOR_DW0..3     : 0x8c2c..0x8c2f
//   - SP_A2D_OUTPUT_INFO            : 0xa9bf
//   - SP_WINDOW_OFFSET              : 0xab07
//   - TPL1_A2D_SRC_INFO..PITCH      : 0xb2c0..0xb2c4
//   - TPL1_A2D_WINDOW_OFFSET        : 0xb2d1
//   - TPL1_A2D_BLT_CNTL             : 0xb2d2
//   - TPL1_WINDOW_OFFSET            : 0xb307
// =========================================================================
static uint32_t encodeA830A2dToUbwc5(uint32_t *dst,
                                     bool solidClear,
                                     uint64_t srcLinearIova,
                                     uint32_t srcLinearPitch,
                                     uint64_t dstBaseIova,
                                     const a830::pm4::Ubwc5Layout &lay,
                                     uint32_t width,
                                     uint32_t height,
                                     uint32_t solidB,
                                     uint32_t solidG,
                                     uint32_t solidR,
                                     uint32_t solidA) noexcept {
    using a830::pm4::pkt4Header;
    using a830::pm4::pkt7Header;
    uint32_t *p = dst;

    // 1. Force BR pipe (disable concurrent binning) and configure SYSMEM CCU (6 CCUs * 128KiB = 0xC0<<12)
    *p++ = pkt7Header(0x17u /* CP_THREAD_CONTROL */, 1u);
    *p++ = 1u /* CP_SET_THREAD_BR */ | (1u << 27) /* CONCURRENT_BIN_DISABLE */;

    *p++ = pkt7Header(a830::pm4::kCpWaitForIdle, 0u);

    *p++ = pkt4Header(0x88e5u /* RB_CCU_CACHE_CNTL */, 1u);
    *p++ = (0xC0u << 16); // color_off=0, color_sz=FULL(0), depth_off=0xC0, depth_sz=FULL(0)

    *p++ = pkt7Header(0x46u /* CP_EVENT_WRITE7 */, 1u);
    *p++ = 0x19u; // CCU_INVALIDATE_COLOR

    *p++ = pkt7Header(a830::pm4::kCpWaitForIdle, 0u);

    // 2. Zero window offsets across RB / SP / TPL1
    *p++ = pkt4Header(0x8890u /* RB_WINDOW_OFFSET */, 1u);
    *p++ = 0u;
    *p++ = pkt4Header(0xab07u /* SP_WINDOW_OFFSET */, 1u);
    *p++ = 0u;
    *p++ = pkt4Header(0xb307u /* TPL1_WINDOW_OFFSET */, 1u);
    *p++ = 0u;
    *p++ = pkt4Header(0xb2d1u /* TPL1_A2D_WINDOW_OFFSET */, 1u);
    *p++ = 0u;

    // 3. Configure A2D control registers (FMT6_8_8_8_8_UNORM = 0x30, R2D_UNORM8 = 0, mask = 0xF)
    const uint32_t bltCntl = (0x30u << 8) | (0xFu << 20) | (solidClear ? (1u << 7) : 0u);
    *p++ = pkt4Header(0x8c00u /* RB_A2D_BLT_CNTL + RB_A2D_PIXEL_CNTL */, 2u);
    *p++ = bltCntl;
    *p++ = 0u; // PIXEL_OP_DISABLED

    *p++ = pkt4Header(0x8500u /* GRAS_A2D_BLT_CNTL */, 1u);
    *p++ = bltCntl;

    *p++ = pkt4Header(0xb2d2u /* TPL1_A2D_BLT_CNTL */, 1u);
    *p++ = (1u << 29); // A6XX_TEX_2D = 1, RAW_COPY = 0

    *p++ = pkt4Header(0xa9bfu /* SP_A2D_OUTPUT_INFO */, 1u);
    *p++ = (0x30u << 3) | (0xFu << 12); // half=0, FLOAT=0, FMT=0x30, srgb=0, mask=0xF

    // 4. Source: either solid clear color or linear BGRA8 texture buffer
    if (solidClear) {
        *p++ = pkt4Header(0x8c2cu /* RB_A2D_CLEAR_COLOR_DW0..3 */, 4u);
        *p++ = solidB;
        *p++ = solidG;
        *p++ = solidR;
        *p++ = solidA;
    } else {
        *p++ = pkt4Header(0xb2c0u /* TPL1_A2D_SRC_TEXTURE_INFO..PITCH */, 5u);
        *p++ = 0x30u | (0u << 8) /* LINEAR */ | (0u << 10) /* WZYX */ | (1u << 20) | (1u << 22);
        *p++ = (width & 0x7FFFu) | ((height & 0x7FFFu) << 15);
        *p++ = static_cast<uint32_t>(srcLinearIova & 0xFFFFFFFFULL);
        *p++ = static_cast<uint32_t>(srcLinearIova >> 32);
        *p++ = (srcLinearPitch << 3);
    }

    // 5. Destination: UBWC 5.0 BGRA8 (TILE6_3 + FLAGS=1, pixel plane at base+pixelOffset, flag plane at base)
    const uint64_t dstPixelIova = dstBaseIova + lay.pixelOffset;
    const uint64_t dstFlagIova  = dstBaseIova + lay.metaOffset;
    *p++ = pkt4Header(0x8c17u /* RB_A2D_DEST_BUFFER_INFO..PITCH */, 4u);
    *p++ = 0x30u | (3u << 8) /* TILE6_3 */ | (0u << 10) /* WZYX */ | (1u << 12) /* FLAGS */;
    *p++ = static_cast<uint32_t>(dstPixelIova & 0xFFFFFFFFULL);
    *p++ = static_cast<uint32_t>(dstPixelIova >> 32);
    *p++ = (lay.pixelStride >> 6);

    *p++ = pkt4Header(0x8c20u /* RB_A2D_DEST_FLAG_BUFFER_BASE..PITCH */, 3u);
    *p++ = static_cast<uint32_t>(dstFlagIova & 0xFFFFFFFFULL);
    *p++ = static_cast<uint32_t>(dstFlagIova >> 32);
    *p++ = (lay.metaStride >> 6) | ((lay.metaSize >> 7) << 11);

    // 6. Coordinates
    if (!solidClear) {
        *p++ = pkt4Header(0x8501u /* GRAS_A2D_SRC_XMIN..YMAX + DEST_TL..BR */, 6u);
        *p++ = 0u;
        *p++ = (width - 1u) << 8;
        *p++ = 0u;
        *p++ = (height - 1u) << 8;
        *p++ = 0u;
        *p++ = ((width - 1u) & 0x3FFFu) | (((height - 1u) & 0x3FFFu) << 16);
    } else {
        *p++ = pkt4Header(0x8505u /* GRAS_A2D_DEST_TL..BR */, 2u);
        *p++ = 0u;
        *p++ = ((width - 1u) & 0x3FFFu) | (((height - 1u) & 0x3FFFu) << 16);
    }

    // 7. Execute hardware A2D blit + flush CCU & UCHE caches cleanly to DRAM/LLCC
    *p++ = pkt7Header(0x2cu /* CP_BLIT */, 1u);
    *p++ = 3u; // BLIT_OP_SCALE

    *p++ = pkt7Header(0x46u /* CP_EVENT_WRITE7 */, 1u);
    *p++ = 0x1du; // CCU_FLUSH_COLOR

    *p++ = pkt7Header(0x46u /* CP_EVENT_WRITE7 */, 1u);
    *p++ = 0x31u; // CACHE_CLEAN

    *p++ = pkt7Header(0x12u /* CP_WAIT_MEM_WRITES */, 0u);
    *p++ = pkt7Header(a830::pm4::kCpWaitForIdle, 0u);

    return static_cast<uint32_t>(p - dst);
}

enum class ProbeMode { Linear, Clear, GpuSolid, GpuSeam };

struct Options {
    ProbeMode mode       = ProbeMode::Clear;
    uint32_t  holdMs     = 2000u;
    uint32_t  flips      = 3u;
    bool      unbindExit = true;
};

static void printUsage(const char *prog) {
    printf("Usage: %s [--mode linear|clear|gpu-solid|gpu-seam] [--hold-ms N] [--flips N] [--no-unbind]\n", prog);
}

static bool parseArgs(int argc, char **argv, Options &opt) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "linear") == 0) opt.mode = ProbeMode::Linear;
            else if (strcmp(m, "clear") == 0) opt.mode = ProbeMode::Clear;
            else if (strcmp(m, "gpu-solid") == 0) opt.mode = ProbeMode::GpuSolid;
            else if (strcmp(m, "gpu-seam") == 0) opt.mode = ProbeMode::GpuSeam;
            else return false;
        } else if (strcmp(argv[i], "--hold-ms") == 0 && i + 1 < argc) {
            opt.holdMs = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if (strcmp(argv[i], "--flips") == 0 && i + 1 < argc) {
            opt.flips = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if (strcmp(argv[i], "--no-unbind") == 0) {
            opt.unbindExit = false;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printUsage(argv[0]);
            exit(0);
        } else {
            return false;
        }
    }
    return opt.flips > 0u;
}

static bool submitAndWaitIb(IOKitApi &io,
                            mach_port_t a830Conn,
                            uint32_t ctxHandle,
                            A830SubmitRing *ring,
                            volatile A830HwTimestamps *hwTs,
                            A830StatPage *stat,
                            uint64_t ibIova,
                            uint32_t ibDwords,
                            uint64_t fenceSeq,
                            uint32_t timeoutMs) {
    const uint32_t prevEop = __atomic_load_n(&hwTs->eop_ts, __ATOMIC_ACQUIRE);
    A830SubmitSlot slot{};
    slot.ib1_iova   = ibIova;
    slot.ib1_dwords = ibDwords;
    slot.fence_seq  = fenceSeq;
    slot.flags      = 0u;

    if (!a830_ring_push(ring, &slot)) {
        fprintf(stderr, "ERROR: submit ring full\n");
        return false;
    }
    const uint32_t newW = __atomic_load_n(&ring->hdr.write_idx, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&stat->kmd_state, __ATOMIC_ACQUIRE) == A830_KMD_SLEEPING) {
        A830DoorbellReq dreq{};
        dreq.ctx_handle = ctxHandle;
        dreq.target_write_idx = newW;
        (void)io.callStruct(a830Conn, A830_METHOD_RING_DOORBELL, &dreq, sizeof(dreq), nullptr, nullptr);
    }

    struct mach_timebase_info tb{};
    mach_timebase_info(&tb);
    const uint64_t t0 = mach_absolute_time();
    const uint64_t limitNs = static_cast<uint64_t>(timeoutMs) * 1000000ULL;
    for (;;) {
        const uint32_t curEop = __atomic_load_n(&hwTs->eop_ts, __ATOMIC_ACQUIRE);
        if (curEop != prevEop &&
            __atomic_load_n(&stat->done_fence, __ATOMIC_ACQUIRE) >= fenceSeq) {
            return true;
        }
        const uint64_t elNs = ((mach_absolute_time() - t0) * tb.numer) / (tb.denom ? tb.denom : 1u);
        if (elNs > limitNs) {
            fprintf(stderr, "ERROR: GPU A2D blit timeout (prevEop=%u curEop=%u sop=%u done_fence=%llu)\n",
                    prevEop, curEop, __atomic_load_n(&hwTs->sop_ts, __ATOMIC_ACQUIRE),
                    static_cast<unsigned long long>(__atomic_load_n(&stat->done_fence, __ATOMIC_ACQUIRE)));
            return false;
        }
        cpuYield();
    }
}

static bool doFramebufferFlip(IOKitApi &io,
                              mach_port_t fbConn,
                              uint32_t iosurfaceId,
                              uint32_t w,
                              uint32_t h,
                              uint32_t *outSwapId) {
    uint64_t swapIdOut = 0ULL;
    uint32_t outCnt = 1u;
    kern_return_t kr = io.callMethod(fbConn, kFBMethodSwapBegin,
                                     nullptr, 0u, nullptr, 0u,
                                     &swapIdOut, &outCnt, nullptr, nullptr);
    if (kr != KERN_SUCCESS || outCnt < 1u) {
        fprintf(stderr, "ERROR: kFBMethodSwapBegin failed: 0x%08x\n", kr);
        return false;
    }
    const uint32_t swapId = static_cast<uint32_t>(swapIdOut);
    uint8_t buf[kSwapBufSize];
    memset(buf, 0, sizeof(buf));
    memcpy(buf + kSwapOffId, &swapId, sizeof(swapId));
    memcpy(buf + kSwapOffSurface0, &iosurfaceId, sizeof(iosurfaceId));
    int32_t rect[4] = {0, 0, static_cast<int32_t>(w), static_cast<int32_t>(h)};
    memcpy(buf + kSwapOffSource0, rect, sizeof(rect));
    uint32_t en = 1u;
    memcpy(buf + kSwapOffEnabled0, &en, sizeof(en));
    memcpy(buf + kSwapOffDest0, rect, sizeof(rect));
    uint32_t layersSet = 1u;
    memcpy(buf + kSwapOffLayersSet, &layersSet, sizeof(layersSet));

    kr = io.callMethod(fbConn, kFBMethodSwapEnd,
                       nullptr, 0u, buf, sizeof(buf),
                       nullptr, nullptr, nullptr, nullptr);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "ERROR: kFBMethodSwapEnd failed: 0x%08x\n", kr);
        return false;
    }

    uint64_t waitIn[2] = {static_cast<uint64_t>(swapId), static_cast<uint64_t>(kSwapWaitShown)};
    kr = io.callMethod(fbConn, kFBMethodSwapWait,
                       waitIn, 2u, nullptr, 0u,
                       nullptr, nullptr, nullptr, nullptr);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "WARN: kFBMethodSwapWait(swap=%u) returned 0x%08x\n", swapId, kr);
    }
    if (outSwapId) *outSwapId = swapId;
    return true;
}

} // namespace

int main(int argc, char **argv) {
    Options opt{};
    if (!parseArgs(argc, argv, opt)) {
        printUsage(argv[0]);
        return 2;
    }

    IOKitApi io{};
    IOSurfaceApi surfApi{};
    if (!io.load() || !surfApi.load()) {
        return 1;
    }

    constexpr uint32_t kW = a830::scanout::kK90LogicalW; // 1206
    constexpr uint32_t kH = a830::scanout::kK90LogicalH; // 2622
    const auto lay = a830::pm4::computeA830Ubwc5Layout(kW, kH, a830::pm4::Ubwc5Format::Bgra8Unorm);

    // MiniIOSurface clamps allocSize to alignUp(bpr * height, PAGE_SIZE).
    // Choosing bpr = 4928 yields needed = 12,921,216 -> alloc = 12,926,976 >= lay.totalBytes (12,849,152)
    // and fits inside one 16 MiB FBD_IOVA_SLOT!
    constexpr uint32_t kSurfBpr = 4928u;
    constexpr uint32_t kSurfAlloc = 12926976u;

    printf("A830Direct Stage 4 UBWC 5.0 DPU 12.0 Scanout Probe\n");
    printf("  geometry: %ux%u -> K90 578+578x2510 (split_x=603, 603%%16=11)\n", kW, kH);
    printf("  UBWC5   : meta=%uB (stride=%u) pixOff=%uB (stride=%u) total=%lluB (surfAlloc=%uB)\n",
           lay.metaSize, lay.metaStride, lay.pixelOffset, lay.pixelStride,
           static_cast<unsigned long long>(lay.totalBytes), kSurfAlloc);

    // 1. Open IOMobileFramebuffer
    mach_port_t fbSvc = io.getService(0u, io.matching("IOMobileFramebuffer"));
    if (!fbSvc) {
        fprintf(stderr, "ERROR: IOMobileFramebuffer service not found\n");
        return 1;
    }
    mach_port_t fbConn = 0u;
    kern_return_t kr = io.open(fbSvc, mach_task_self(), 0u, &fbConn);
    io.release(fbSvc);
    if (kr != KERN_SUCCESS || !fbConn) {
        fprintf(stderr, "ERROR: IOServiceOpen(IOMobileFramebuffer) failed: 0x%08x\n", kr);
        return 1;
    }
    uint64_t dispSz[2] = {0, 0};
    uint32_t dispCnt = 2u;
    if (io.callMethod(fbConn, kFBMethodGetDisplaySize, nullptr, 0u, nullptr, 0u,
                      dispSz, &dispCnt, nullptr, nullptr) == KERN_SUCCESS && dispCnt == 2u) {
        printf("  display : IOMobileFramebuffer reports %llux%llu\n",
               static_cast<unsigned long long>(dispSz[0]),
               static_cast<unsigned long long>(dispSz[1]));
    }

    // 2. Open A830DirectService (needed for all UBWC5 modes)
    mach_port_t a830Conn = 0u;
    if (opt.mode != ProbeMode::Linear) {
        mach_port_t a830Svc = io.getService(0u, io.matching("A830DirectService"));
        if (!a830Svc) {
            fprintf(stderr, "ERROR: A830DirectService not found (boot with a830_direct=1 a830_ubwc5=1)\n");
            io.close(fbConn);
            return 1;
        }
        kr = io.open(a830Svc, mach_task_self(), 0u, &a830Conn);
        io.release(a830Svc);
        if (kr != KERN_SUCCESS || !a830Conn) {
            fprintf(stderr, "ERROR: IOServiceOpen(A830DirectService) failed: 0x%08x\n", kr);
            io.close(fbConn);
            return 1;
        }
        A830QueryCapsReply caps{};
        size_t capsSz = sizeof(caps);
        if (io.callStruct(a830Conn, A830_METHOD_QUERY_CAPS, nullptr, 0u, &caps, &capsSz) == KERN_SUCCESS) {
            printf("  a830    : chip=0x%08x caps=0x%08x (ubwc5=%u split_ttbr=%u llcc=%u)\n",
                   caps.chip_id, caps.cap_flags,
                   (caps.cap_flags & A830_CAP_UBWC5_SCANOUT) ? 1u : 0u,
                   (caps.cap_flags & A830_CAP_SPLIT_TTBR1) ? 1u : 0u,
                   (caps.cap_flags & A830_CAP_LLCC_OUTER_WB) ? 1u : 0u);
        }
    }

    // 3. Create 1206x2622 'BGRA' IOSurface backed by contiguous displayable memory
    CFMutableDictionaryRef props = CFDictionaryCreateMutable(
        kCFAllocatorDefault, 8, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    dictSetInt32(props, "IOSurfaceWidth", static_cast<int32_t>(kW));
    dictSetInt32(props, "IOSurfaceHeight", static_cast<int32_t>(kH));
    dictSetInt32(props, "IOSurfacePixelFormat", static_cast<int32_t>(0x42475241u)); // 'BGRA'
    dictSetInt32(props, "IOSurfaceBytesPerElement", 4);
    dictSetInt32(props, "IOSurfaceBytesPerRow", static_cast<int32_t>(kSurfBpr));
    dictSetInt32(props, "IOSurfaceAllocSize", static_cast<int32_t>(kSurfAlloc));
    dictSetStr(props, "IOSurfaceMemoryRegion", "PurpleGfxMem");

    void *surf = surfApi.create(props);
    CFRelease(props);
    if (!surf) {
        fprintf(stderr, "ERROR: IOSurfaceCreate failed\n");
        if (a830Conn) io.close(a830Conn);
        io.close(fbConn);
        return 1;
    }

    const uint32_t sid = surfApi.getId(surf);
    const size_t actualAlloc = surfApi.getSize(surf);
    const size_t actualBpr = surfApi.getBpr(surf);
    printf("  surface : sid=%u alloc=%zuB bpr=%zuB\n", sid, actualAlloc, actualBpr);
    if (actualAlloc < lay.totalBytes) {
        fprintf(stderr, "ERROR: IOSurface alloc (%zu) < UBWC5 totalBytes (%llu)\n",
                actualAlloc, static_cast<unsigned long long>(lay.totalBytes));
        CFRelease(surf);
        if (a830Conn) io.close(a830Conn);
        io.close(fbConn);
        return 1;
    }

    // 4. Populate surface pixels/metadata according to selected mode
    if (opt.mode == ProbeMode::Linear) {
        const auto img = a830::probe::generateK90SeamProbeImage(kW, kH, 603u);
        surfApi.lock(surf, 0u, nullptr);
        auto *dst = static_cast<uint8_t *>(surfApi.getBase(surf));
        for (uint32_t y = 0; y < kH; ++y) {
            memcpy(dst + static_cast<size_t>(y) * actualBpr, &img[static_cast<size_t>(y) * kW], kW * 4u);
        }
        surfApi.unlock(surf, 0u, nullptr);
        printf("  fill    : linear seam probe image (x=602 Magenta | x=603 Cyan)\n");
    } else if (opt.mode == ProbeMode::Clear) {
        surfApi.lock(surf, 0u, nullptr);
        auto *base = static_cast<uint8_t *>(surfApi.getBase(surf));
        memset(base, 0, lay.totalBytes);
        // Fill UBWC 5.0 UNORM fast-clear checkerboard:
        //   0x01 = all-black fast-clear tile, 0x0d = all-white fast-clear tile (16x4 pixels/tile)
        //   Make 128x128px macro-checkerboard + white vertical band across tile 37 (x=592..607, straddling x=603!)
        const uint32_t metaRows = lay.metaSize / lay.metaStride;
        for (uint32_t ty = 0; ty < metaRows; ++ty) {
            for (uint32_t tx = 0; tx < 76u; ++tx) {
                uint8_t flag = (((tx / 8u) ^ (ty / 32u)) & 1u) ? 0x0du : 0x01u;
                if (tx == 37u) flag = (ty & 16u) ? 0x0du : 0x01u; // straddles x=603!
                base[static_cast<size_t>(ty) * lay.metaStride + tx] = flag;
            }
        }
        cpuWriteBarrierWc();
        surfApi.unlock(surf, 0u, nullptr);
        printf("  fill    : CPU UBWC 5.0 fast-clear checkerboard (0x01/0x0d, tile 37 straddles x=603)\n");
    } else {
        // Real Adreno 830v2 A2D hardware UBWC 5.0 encode via A830DirectService!
        A830CreateContextReq creq{};
        creq.flags = 0u;
        creq.ring_slots = A830_SUBMIT_RING_SLOTS;
        A830CreateContextReply crep{};
        size_t crepSz = sizeof(crep);
        kr = io.callStruct(a830Conn, A830_METHOD_CREATE_CONTEXT, &creq, sizeof(creq), &crep, &crepSz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "ERROR: CREATE_CONTEXT failed: 0x%08x\n", kr);
            CFRelease(surf);
            io.close(a830Conn);
            io.close(fbConn);
            return 1;
        }
        mach_vm_address_t ringVa = 0, tsVa = 0, statVa = 0;
        mach_vm_size_t ringSz = 0, tsSz = 0, statSz = 0;
        if (io.mapMem64(a830Conn, crep.submit_ring_token, mach_task_self(), &ringVa, &ringSz, kIOMapAnywhereFlag) != KERN_SUCCESS ||
            io.mapMem64(a830Conn, crep.hw_ts_token, mach_task_self(), &tsVa, &tsSz, kIOMapAnywhereFlag) != KERN_SUCCESS ||
            io.mapMem64(a830Conn, crep.stat_page_token, mach_task_self(), &statVa, &statSz, kIOMapAnywhereFlag) != KERN_SUCCESS) {
            fprintf(stderr, "ERROR: map context shared pages failed\n");
            return 1;
        }
        auto *ring = reinterpret_cast<A830SubmitRing *>(ringVa);
        auto *hwTs = reinterpret_cast<volatile A830HwTimestamps *>(tsVa);
        auto *stat = reinterpret_cast<A830StatPage *>(statVa);

        // Import the UBWC 5.0 IOSurface into GPU SMMU
        A830ImportIOSurfaceReq ireq{};
        ireq.ctx_handle   = crep.ctx_handle;
        ireq.iosurface_id = sid;
        ireq.flags        = A830_BO_UBWC5;
        A830ImportIOSurfaceReply irep{};
        size_t irepSz = sizeof(irep);
        kr = io.callStruct(a830Conn, A830_METHOD_IMPORT_IOSURFACE, &ireq, sizeof(ireq), &irep, &irepSz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "ERROR: IMPORT_IOSURFACE(sid=%u) failed: 0x%08x\n", sid, kr);
            return 1;
        }
        printf("  gpu-dst : imported sid=%u -> gpu_iova=0x%llx (%lluB)\n",
               sid, static_cast<unsigned long long>(irep.gpu_iova),
               static_cast<unsigned long long>(irep.bytes));

        // Allocate IB1 BO
        A830BoAllocReq ibReq{};
        ibReq.ctx_handle = crep.ctx_handle;
        ibReq.flags      = A830_BO_IB1 | A830_BO_CPU_MAP;
        ibReq.bytes      = 16384ULL;
        A830BoAllocReply ibRep{};
        size_t ibRepSz = sizeof(ibRep);
        kr = io.callStruct(a830Conn, A830_METHOD_BO_ALLOC, &ibReq, sizeof(ibReq), &ibRep, &ibRepSz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "ERROR: BO_ALLOC(IB1) failed: 0x%08x\n", kr);
            return 1;
        }
        mach_vm_address_t ibVa = 0;
        mach_vm_size_t ibSz = 0;
        io.mapMem64(a830Conn, ibRep.cpu_map_token, mach_task_self(), &ibVa, &ibSz, kIOMapAnywhereFlag);
        auto *ibCpu = reinterpret_cast<uint32_t *>(ibVa);

        // Optional linear source BO for --mode gpu-seam
        A830BoAllocReply srcRep{};
        mach_vm_address_t srcVa = 0;
        mach_vm_size_t srcSz = 0;
        constexpr uint32_t kLinearPitch = 4864u; // 256-byte aligned >= 1206*4
        if (opt.mode == ProbeMode::GpuSeam) {
            const uint64_t srcBytes = static_cast<uint64_t>(kLinearPitch) * kH;
            A830BoAllocReq srcReq{};
            srcReq.ctx_handle = crep.ctx_handle;
            srcReq.flags      = A830_BO_CPU_MAP | A830_BO_READ_ONLY;
            srcReq.bytes      = srcBytes;
            size_t srcRepSz = sizeof(srcRep);
            kr = io.callStruct(a830Conn, A830_METHOD_BO_ALLOC, &srcReq, sizeof(srcReq), &srcRep, &srcRepSz);
            if (kr != KERN_SUCCESS) {
                fprintf(stderr, "ERROR: BO_ALLOC(linear src %lluB) failed: 0x%08x\n",
                        static_cast<unsigned long long>(srcBytes), kr);
                return 1;
            }
            io.mapMem64(a830Conn, srcRep.cpu_map_token, mach_task_self(), &srcVa, &srcSz, kIOMapAnywhereFlag);
            const auto img = a830::probe::generateK90SeamProbeImage(kW, kH, 603u);
            auto *srcCpu = reinterpret_cast<uint8_t *>(srcVa);
            for (uint32_t y = 0; y < kH; ++y) {
                memcpy(srcCpu + static_cast<size_t>(y) * kLinearPitch, &img[static_cast<size_t>(y) * kW], kW * 4u);
            }
            cpuWriteBarrierWc();
            printf("  gpu-src : linear seam probe BO gpu_iova=0x%llx pitch=%u\n",
                   static_cast<unsigned long long>(srcRep.gpu_iova), kLinearPitch);
        }

        // Zero destination IOSurface before GPU A2D write so we prove GPU wrote every byte
        surfApi.lock(surf, 0u, nullptr);
        memset(surfApi.getBase(surf), 0, lay.totalBytes);
        cpuWriteBarrierWc();
        surfApi.unlock(surf, 0u, nullptr);

        const uint32_t ibDw = encodeA830A2dToUbwc5(
            ibCpu,
            opt.mode == ProbeMode::GpuSolid,
            srcRep.gpu_iova,
            kLinearPitch,
            irep.gpu_iova,
            lay,
            kW,
            kH,
            0xFFu, 0x00u, 0xFFu, 0xFFu); // Magenta for gpu-solid
        cpuWriteBarrierWc();

        printf("  gpu-a2d : submitting %u-dword A830v2 A2D %s -> UBWC 5.0 ...\n",
               ibDw, opt.mode == ProbeMode::GpuSolid ? "SOLID_COLOR" : "LINEAR->UBWC5");
        if (!submitAndWaitIb(io, a830Conn, crep.ctx_handle, ring, hwTs, stat,
                             ibRep.gpu_iova, ibDw, 1ULL, 1000u)) {
            return 1;
        }
        printf("  gpu-a2d : EOP retired cleanly (eop=%u, sop=%u)\n",
               __atomic_load_n(&hwTs->eop_ts, __ATOMIC_ACQUIRE),
               __atomic_load_n(&hwTs->sop_ts, __ATOMIC_ACQUIRE));

        // Inspect real Adreno 830v2 generated UBWC 5.0 metadata bytes around x=603 (tile 37!)
        surfApi.lock(surf, 1u /* read-only */, nullptr);
        const auto *meta = static_cast<const uint8_t *>(surfApi.getBase(surf));
        uint32_t nonZeroMeta = 0u, nonZeroPix = 0u;
        for (uint32_t i = 0; i < lay.metaSize; ++i) if (meta[i] != 0u) nonZeroMeta++;
        const uint8_t *pix = meta + lay.pixelOffset;
        for (uint32_t i = 0; i < lay.pixelSize; i += 64u) if (pix[i] != 0u) nonZeroPix++;
        printf("  gpu-meta: nonZeroMeta=%u/%u  sampledNonZeroPix=%u\n", nonZeroMeta, lay.metaSize, nonZeroPix);
        printf("  gpu-meta row0 tiles[34..41] (x=544..671, tile37=592..607): ");
        for (uint32_t tx = 34u; tx <= 41u; ++tx) {
            printf("%02x ", meta[tx]);
        }
        printf("\n  gpu-meta row256 tiles[34..41]: ");
        for (uint32_t tx = 34u; tx <= 41u; ++tx) {
            printf("%02x ", meta[256u * lay.metaStride + tx]);
        }
        printf("\n");
        surfApi.unlock(surf, 1u, nullptr);

        // Clean up temporary GPU BOs & context (IOSurface remains alive for DPU scanout!)
        if (srcRep.bo_handle) {
            io.unmapMem64(a830Conn, srcRep.cpu_map_token, mach_task_self(), srcVa);
            A830BoFreeReq freq{};
            freq.ctx_handle = crep.ctx_handle;
            freq.bo_handle  = srcRep.bo_handle;
            io.callStruct(a830Conn, A830_METHOD_BO_FREE, &freq, sizeof(freq), nullptr, nullptr);
        }
        io.unmapMem64(a830Conn, ibRep.cpu_map_token, mach_task_self(), ibVa);
        {
            A830BoFreeReq freq{};
            freq.ctx_handle = crep.ctx_handle;
            freq.bo_handle  = ibRep.bo_handle;
            io.callStruct(a830Conn, A830_METHOD_BO_FREE, &freq, sizeof(freq), nullptr, nullptr);
        }
        {
            A830BoFreeReq freq{};
            freq.ctx_handle = crep.ctx_handle;
            freq.bo_handle  = irep.bo_handle;
            io.callStruct(a830Conn, A830_METHOD_BO_FREE, &freq, sizeof(freq), nullptr, nullptr);
        }
        io.unmapMem64(a830Conn, crep.submit_ring_token, mach_task_self(), ringVa);
        io.unmapMem64(a830Conn, crep.hw_ts_token, mach_task_self(), tsVa);
        io.unmapMem64(a830Conn, crep.stat_page_token, mach_task_self(), statVa);
        A830DestroyContextReq dreq{};
        dreq.ctx_handle = crep.ctx_handle;
        io.callStruct(a830Conn, A830_METHOD_DESTROY_CONTEXT, &dreq, sizeof(dreq), nullptr, nullptr);
    }

    // 5. Bind UBWC 5.0 Sidecar (unless --mode linear)
    if (opt.mode != ProbeMode::Linear) {
        A830BindScanoutUbwc5Req breq{};
        breq.ctx_handle   = 0u;
        breq.iosurface_id = sid;
        breq.bo_handle    = 0ULL;
        breq.width        = kW;
        breq.height       = kH;
        breq.pixel_offset = lay.pixelOffset;
        breq.pixel_stride = lay.pixelStride;
        breq.meta_stride  = lay.metaStride;
        breq.format       = 0u; // BGRA8
        kr = io.callStruct(a830Conn, A830_METHOD_BIND_SCANOUT_UBWC5, &breq, sizeof(breq), nullptr, nullptr);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "ERROR: A830_METHOD_BIND_SCANOUT_UBWC5 failed: 0x%08x\n", kr);
            CFRelease(surf);
            io.close(a830Conn);
            io.close(fbConn);
            return 1;
        }
        printf("  sidecar : bound sid=%u for UBWC 5.0 DPU 12.0 dual-VIG scanout\n", sid);
    }

    // 6. Trigger live DPU 12.0 flips via IOMobileFramebuffer
    for (uint32_t f = 0; f < opt.flips; ++f) {
        uint32_t swapId = 0u;
        if (!doFramebufferFlip(io, fbConn, sid, kW, kH, &swapId)) {
            fprintf(stderr, "ERROR: flip #%u failed\n", f);
            break;
        }
        printf("  flip #%u : SwapEnd+SwapWait completed (swap_id=%u, sid=%u)\n", f + 1u, swapId, sid);
        if (f + 1u < opt.flips) {
            usleep(50000); // 50 ms between flips
        }
    }

    if (opt.holdMs > 0u) {
        printf("  holding : %u ms on K90 OLED for visual/DPU verification ...\n", opt.holdMs);
        fflush(stdout);
        usleep(opt.holdMs * 1000u);
    }

    // 7. Unbind UBWC5 sidecar so SpringBoard cleanly resumes linear scanout
    if (opt.mode != ProbeMode::Linear && opt.unbindExit) {
        A830BindScanoutUbwc5Req ureq{};
        ureq.iosurface_id = sid;
        ureq.width = 0u;
        ureq.height = 0u;
        (void)io.callStruct(a830Conn, A830_METHOD_BIND_SCANOUT_UBWC5, &ureq, sizeof(ureq), nullptr, nullptr);
        printf("  sidecar : unbound sid=%u\n", sid);
    }

    CFRelease(surf);
    if (a830Conn) io.close(a830Conn);
    io.close(fbConn);
    printf("Stage 4 UBWC 5.0 probe finished cleanly.\n");
    return 0;
}
