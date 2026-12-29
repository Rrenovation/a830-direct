// SPDX-License-Identifier: MIT
//
// sop_latency_probe_ios.cpp -- Real on-device REDMI K90 (iOS 26 arm64/arm64e)
// Stage 2 zero-syscall SPSC submission & hardware `sop - sub` latency probe
// talking directly to `A830DirectService`.
//
// Built on macOS with stock Xcode iPhoneOS SDK (zero private headers required:
// resolves IOKit symbols dynamically from /System/Library/Frameworks/IOKit.framework/IOKit).
//
// Usage on K90 iOS 26 (booted with `a830_direct=1`):
//   ./a830-sop-probe [--iters 1000] [--warmup 32] [--mode nop|write]
//                    [--notify-irq] [--compositor] [--sleep-test] [--timeout-ms 500]
#include "a830_ring_abi.h"
#include "pm4_a830.hpp"
#include "sop_latency_probe.hpp"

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
// Host syntax-check shim so Linux CI can also syntax-check this file cleanly.
typedef int kern_return_t;
typedef uint32_t mach_port_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef const void *CFMutableDictionaryRef;
struct mach_timebase_info { uint32_t numer; uint32_t denom; };
static inline mach_port_t mach_task_self() { return 0; }
static inline uint64_t mach_absolute_time() { return 0; }
static inline void mach_timebase_info(struct mach_timebase_info *i) { i->numer = 1; i->denom = 1; }
#define KERN_SUCCESS 0
#endif

namespace {

// Dynamic IOKit C bindings (avoids missing IOKitLib.h / IOKit.tbd in public iPhoneOS SDKs).
struct IOKitApi {
    using FnMatching   = CFMutableDictionaryRef (*)(const char *name);
    using FnGetService = mach_port_t (*)(mach_port_t mainPort, CFMutableDictionaryRef matching);
    using FnOpen       = kern_return_t (*)(mach_port_t service, mach_port_t owningTask, uint32_t type, mach_port_t *connect);
    using FnClose      = kern_return_t (*)(mach_port_t connect);
    using FnRelease    = kern_return_t (*)(mach_port_t object);
    using FnCallStruct = kern_return_t (*)(mach_port_t connect, uint32_t selector,
                                           const void *inStruct, size_t inStructCnt,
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
        mapMem64   = reinterpret_cast<FnMapMem64>(dlsym(handle, "IOConnectMapMemory64"));
        unmapMem64 = reinterpret_cast<FnUnmapMem64>(dlsym(handle, "IOConnectUnmapMemory64"));
        if (!matching || !getService || !open || !close || !release ||
            !callStruct || !mapMem64 || !unmapMem64) {
            fprintf(stderr, "ERROR: failed to resolve required IOKit symbols\n");
            return false;
        }
        return true;
    }
};

static constexpr uint32_t kIOMapAnywhereFlag = 0x00000001u;

struct ClockConv {
    uint32_t numer = 1u;
    uint32_t denom = 1u;

    ClockConv() {
        struct mach_timebase_info info{};
        mach_timebase_info(&info);
        if (info.numer != 0u && info.denom != 0u) {
            numer = info.numer;
            denom = info.denom;
        }
    }

    inline uint64_t ticksToNs(uint64_t ticks) const noexcept {
        return (ticks * static_cast<uint64_t>(numer)) / static_cast<uint64_t>(denom);
    }

    inline double ticksToUs(uint64_t ticks) const noexcept {
        return static_cast<double>(ticksToNs(ticks)) / 1000.0;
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

// Emit verified Adreno 830v2 CP_MEM_WRITE + CP_WAIT_MEM_WRITES + CP_WAIT_FOR_IDLE (6 dwords).
static uint32_t encodeScratchWriteIb(uint32_t *dst, uint64_t scratchIova, uint32_t cookie) noexcept {
    dst[0] = a830::pm4::pkt7Header(a830::pm4::kCpMemWrite, 3u);
    dst[1] = static_cast<uint32_t>(scratchIova & 0xFFFFFFFFULL);
    dst[2] = static_cast<uint32_t>(scratchIova >> 32);
    dst[3] = cookie;
    dst[4] = a830::pm4::pkt7Header(0x12u, 0u); // CP_WAIT_MEM_WRITES
    dst[5] = a830::pm4::pkt7Header(a830::pm4::kCpWaitForIdle, 0u);
    return 6u;
}

// Emit minimal Adreno 830v2 CP_NOP (3 dwords).
static uint32_t encodeNopIb(uint32_t *dst) noexcept {
    dst[0] = a830::pm4::pkt7Header(a830::pm4::kCpNop, 2u);
    dst[1] = 0xA8300001u;
    dst[2] = 0xA8300002u;
    return 3u;
}

struct Options {
    uint32_t iters      = 1000u;
    uint32_t warmup     = 32u;
    uint32_t timeoutMs  = 500u;
    bool     writeMode  = false;
    bool     notifyIrq  = false;
    bool     compositor = false;
    bool     sleepTest  = false;
};

static void printUsage(const char *prog) {
    printf("Usage: %s [options]\n"
           "  --iters N       Measured iterations (default: 1000)\n"
           "  --warmup N      Warmup iterations (default: 32)\n"
           "  --mode nop|write  IB1 payload: CP_NOP (default) or CP_MEM_WRITE per iter\n"
           "  --notify-irq    Set A830_SUBMIT_NOTIFY_IRQ (also triggers GMU TS_RETIRE)\n"
           "  --compositor    Request RB0 compositor priority context\n"
           "  --sleep-test    Sleep 5 ms before iter 0 to exercise Dekker doorbell wakeup\n"
           "  --timeout-ms N  Per-iteration timeout in ms (default: 500)\n",
           prog);
}

static bool parseArgs(int argc, char **argv, Options &opt) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
            opt.iters = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if (strcmp(argv[i], "--warmup") == 0 && i + 1 < argc) {
            opt.warmup = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if (strcmp(argv[i], "--timeout-ms") == 0 && i + 1 < argc) {
            opt.timeoutMs = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 10));
        } else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "write") == 0) opt.writeMode = true;
            else if (strcmp(m, "nop") == 0) opt.writeMode = false;
            else return false;
        } else if (strcmp(argv[i], "--notify-irq") == 0) {
            opt.notifyIrq = true;
        } else if (strcmp(argv[i], "--compositor") == 0) {
            opt.compositor = true;
        } else if (strcmp(argv[i], "--sleep-test") == 0) {
            opt.sleepTest = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printUsage(argv[0]);
            exit(0);
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            return false;
        }
    }
    return opt.iters > 0u;
}

} // namespace

int main(int argc, char **argv) {
    Options opt{};
    if (!parseArgs(argc, argv, opt)) {
        printUsage(argv[0]);
        return 2;
    }

    IOKitApi io{};
    if (!io.load()) {
        return 1;
    }

    CFMutableDictionaryRef match = io.matching("A830DirectService");
    if (!match) {
        fprintf(stderr, "ERROR: IOServiceMatching(A830DirectService) returned null\n");
        return 1;
    }
    const mach_port_t service = io.getService(0u, match);
    if (!service) {
        fprintf(stderr, "ERROR: A830DirectService not found in IORegistry.\n"
                        "       Boot K90 with boot-arg `a830_direct=1` (e.g. XL_CMDLINE=\"-v adreno_keep=1 a830_llcc=1 a830_direct=1\").\n");
        return 1;
    }

    mach_port_t conn = 0u;
    kern_return_t kr = io.open(service, mach_task_self(), 0u, &conn);
    io.release(service);
    if (kr != KERN_SUCCESS || !conn) {
        fprintf(stderr, "ERROR: IOServiceOpen(A830DirectService) failed: 0x%08x\n", kr);
        return 1;
    }

    // 1. QUERY_CAPS
    A830QueryCapsReply caps{};
    size_t capsSize = sizeof(caps);
    kr = io.callStruct(conn, A830_METHOD_QUERY_CAPS, nullptr, 0u, &caps, &capsSize);
    if (kr != KERN_SUCCESS || capsSize != sizeof(caps)) {
        fprintf(stderr, "ERROR: A830_METHOD_QUERY_CAPS failed: 0x%08x (size=%zu)\n", kr, capsSize);
        io.close(conn);
        return 1;
    }
    printf("A830DirectService connected:\n");
    printf("  chip_id=0x%08x abi=%u gmem=%uMiB ccu=%u llcc_scid=%u ubwc=%u\n",
           caps.chip_id, caps.abi_version, caps.gmem_bytes >> 20,
           caps.ccu_count, caps.llcc_gpu_scid, caps.ubwc_version);
    printf("  caps=0x%08x (llcc=%u split_ttbr=%u ubwc5=%u preempt=%u hw_ts_map=%u)\n",
           caps.cap_flags,
           (caps.cap_flags & A830_CAP_LLCC_OUTER_WB) ? 1u : 0u,
           (caps.cap_flags & A830_CAP_SPLIT_TTBR1) ? 1u : 0u,
           (caps.cap_flags & A830_CAP_UBWC5_SCANOUT) ? 1u : 0u,
           (caps.cap_flags & A830_CAP_HWSCHED_PREEMPT) ? 1u : 0u,
           (caps.cap_flags & A830_CAP_HW_TIMESTAMPS_MAP) ? 1u : 0u);
    printf("  va=[0x%llx, 0x%llx) ring_slots=%u\n",
           static_cast<unsigned long long>(caps.ttbr0_va_start),
           static_cast<unsigned long long>(caps.ttbr0_va_end),
           caps.ring_slots);

    // 2. CREATE_CONTEXT + Map SPSC SubmitRing, RO HW Timestamps, RO StatPage
    A830CreateContextReq ctxReq{};
    ctxReq.flags      = opt.compositor ? A830_CTX_PRIO_COMPOSITOR : A830_CTX_PRIO_NORMAL;
    ctxReq.ring_slots = A830_SUBMIT_RING_SLOTS;
    A830CreateContextReply ctxRep{};
    size_t ctxRepSize = sizeof(ctxRep);
    kr = io.callStruct(conn, A830_METHOD_CREATE_CONTEXT, &ctxReq, sizeof(ctxReq), &ctxRep, &ctxRepSize);
    if (kr != KERN_SUCCESS || ctxRepSize != sizeof(ctxRep)) {
        fprintf(stderr, "ERROR: A830_METHOD_CREATE_CONTEXT failed: 0x%08x\n", kr);
        io.close(conn);
        return 1;
    }
    printf("Context created: handle=%u hw_ctx_id=%u asid=%u tokens=(ring=%u ts=%u stat=%u)\n",
           ctxRep.ctx_handle, ctxRep.hw_ctx_id, ctxRep.asid,
           ctxRep.submit_ring_token, ctxRep.hw_ts_token, ctxRep.stat_page_token);

    mach_vm_address_t ringAddr = 0, tsAddr = 0, statAddr = 0;
    mach_vm_size_t    ringSize = 0, tsSize = 0, statSize = 0;
    if (io.mapMem64(conn, ctxRep.submit_ring_token, mach_task_self(), &ringAddr, &ringSize, kIOMapAnywhereFlag) != KERN_SUCCESS ||
        io.mapMem64(conn, ctxRep.hw_ts_token, mach_task_self(), &tsAddr, &tsSize, kIOMapAnywhereFlag) != KERN_SUCCESS ||
        io.mapMem64(conn, ctxRep.stat_page_token, mach_task_self(), &statAddr, &statSize, kIOMapAnywhereFlag) != KERN_SUCCESS) {
        fprintf(stderr, "ERROR: IOConnectMapMemory64 failed for ring/hw_ts/stat\n");
        io.close(conn);
        return 1;
    }

    auto *ring     = reinterpret_cast<A830SubmitRing *>(ringAddr);
    auto *hwTs     = reinterpret_cast<const volatile A830HwTimestamps *>(tsAddr);
    auto *statPage = reinterpret_cast<const volatile A830StatPage *>(statAddr);
    if (ring->hdr.magic != A830_ABI_MAGIC || statPage->magic != A830_ABI_MAGIC) {
        fprintf(stderr, "ERROR: Shared page magic mismatch (ring=0x%08x stat=0x%08x)\n",
                ring->hdr.magic, statPage->magic);
        io.close(conn);
        return 1;
    }

    // 3. Allocate & map WC IB1 BO + WC Scratch Result BO
    auto allocBo = [&](uint32_t flags, A830BoAllocReply &rep, mach_vm_address_t &va, mach_vm_size_t &sz) -> bool {
        A830BoAllocReq req{};
        req.ctx_handle = ctxRep.ctx_handle;
        req.flags      = flags;
        req.bytes      = 16384u;
        size_t repSz   = sizeof(rep);
        if (io.callStruct(conn, A830_METHOD_BO_ALLOC, &req, sizeof(req), &rep, &repSz) != KERN_SUCCESS) {
            return false;
        }
        return io.mapMem64(conn, rep.cpu_map_token, mach_task_self(), &va, &sz, kIOMapAnywhereFlag) == KERN_SUCCESS;
    };

    A830BoAllocReply ibBo{}, scratchBo{};
    mach_vm_address_t ibVa = 0, scratchVa = 0;
    mach_vm_size_t    ibSz = 0, scratchSz = 0;
    if (!allocBo(A830_BO_IB1 | A830_BO_CPU_MAP, ibBo, ibVa, ibSz) ||
        !allocBo(A830_BO_CPU_MAP, scratchBo, scratchVa, scratchSz)) {
        fprintf(stderr, "ERROR: BO_ALLOC or map failed\n");
        io.close(conn);
        return 1;
    }

    auto *ibWords      = reinterpret_cast<uint32_t *>(ibVa);
    auto *scratchWords = reinterpret_cast<volatile uint32_t *>(scratchVa);
    scratchWords[0] = 0u;
    cpuWriteBarrierWc();

    printf("BOs mapped: IB1 iova=0x%llx, Scratch iova=0x%llx (hw SOP=%u EOP=%u freq=%uMHz)\n",
           static_cast<unsigned long long>(ibBo.gpu_iova),
           static_cast<unsigned long long>(scratchBo.gpu_iova),
           hwTs->sop_ts, hwTs->eop_ts, statPage->gpu_freq_mhz);

    const ClockConv clk{};
    const uint64_t timeoutNs = static_cast<uint64_t>(opt.timeoutMs) * 1000000ULL;
    uint64_t nextFence = 1ULL;
    const uint32_t baseSubmitFlags = opt.notifyIrq ? A830_SUBMIT_NOTIFY_IRQ : A830_SUBMIT_NONE;

    auto runOneSubmit = [&](uint32_t ibDwords,
                            uint32_t *outFeedUsX100,
                            double &outSopUs,
                            double &outEopUs,
                            bool &outDoorbell) -> bool {
        const uint32_t prevRead = __atomic_load_n(&ring->hdr.read_idx, __ATOMIC_ACQUIRE);
        const uint32_t prevSop  = __atomic_load_n(&hwTs->sop_ts, __ATOMIC_ACQUIRE);
        const uint32_t prevEop  = __atomic_load_n(&hwTs->eop_ts, __ATOMIC_ACQUIRE);

        A830SubmitSlot slot{};
        slot.ib1_iova   = ibBo.gpu_iova;
        slot.ib1_dwords = ibDwords;
        slot.flags      = baseSubmitFlags;
        slot.fence_seq  = nextFence++;

        const uint64_t tSub = mach_absolute_time();
        slot.submit_ts_ns   = clk.ticksToNs(tSub);

        cpuWriteBarrierWc();
        if (!a830_ring_push(ring, &slot)) {
            fprintf(stderr, "ERROR: submit ring full\n");
            return false;
        }

        // Dekker handshake: 0 syscalls while feeder is A830_KMD_POLLING!
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        outDoorbell = false;
        if (__atomic_load_n(&statPage->kmd_state, __ATOMIC_ACQUIRE) == A830_KMD_SLEEPING) {
            A830DoorbellReq db{};
            db.ctx_handle       = ctxRep.ctx_handle;
            db.target_write_idx = __atomic_load_n(&ring->hdr.write_idx, __ATOMIC_RELAXED);
            (void)io.callStruct(conn, A830_METHOD_RING_DOORBELL, &db, sizeof(db), nullptr, nullptr);
            outDoorbell = true;
        }

        uint64_t tFeed = 0, tSop = 0, tEop = 0;
        for (;;) {
            const uint64_t now = mach_absolute_time();
            if (tFeed == 0 && __atomic_load_n(&ring->hdr.read_idx, __ATOMIC_ACQUIRE) != prevRead) {
                tFeed = now;
            }
            if (tSop == 0 && __atomic_load_n(&hwTs->sop_ts, __ATOMIC_ACQUIRE) != prevSop) {
                tSop = now;
            }
            if (__atomic_load_n(&hwTs->eop_ts, __ATOMIC_ACQUIRE) != prevEop) {
                tEop = now;
                if (tSop == 0) tSop = tEop;
                if (tFeed == 0) tFeed = tSop;
                break;
            }
            if (clk.ticksToNs(now - tSub) >= timeoutNs) {
                fprintf(stderr,
                        "TIMEOUT after %u ms! ring(w=%u r=%u hw_sub=%u) hwTs(sop=%u eop=%u prevSop=%u prevEop=%u) stat(state=%u done=%llu faults=%u)\n",
                        opt.timeoutMs,
                        __atomic_load_n(&ring->hdr.write_idx, __ATOMIC_ACQUIRE),
                        __atomic_load_n(&ring->hdr.read_idx, __ATOMIC_ACQUIRE),
                        __atomic_load_n(&ring->hdr.hw_submitted_ts, __ATOMIC_ACQUIRE),
                        hwTs->sop_ts, hwTs->eop_ts, prevSop, prevEop,
                        statPage->kmd_state,
                        static_cast<unsigned long long>(statPage->done_fence),
                        statPage->fault_count);
                return false;
            }
            cpuYield();
        }

        if (outFeedUsX100) {
            *outFeedUsX100 = static_cast<uint32_t>(clk.ticksToUs(tFeed - tSub) * 100.0);
        }
        outSopUs = clk.ticksToUs(tSop - tSub);
        outEopUs = clk.ticksToUs(tEop - tSub);
        return true;
    };

    // 4. Real Adreno 830 Silicon Proof: CP_MEM_WRITE cookie -> scratch BO readback!
    {
        const uint32_t kProofCookie = 0xA830C0DEu;
        const uint32_t dw = encodeScratchWriteIb(ibWords, scratchBo.gpu_iova, kProofCookie);
        double sopUs = 0.0, eopUs = 0.0;
        bool db = false;
        if (!runOneSubmit(dw, nullptr, sopUs, eopUs, db)) {
            fprintf(stderr, "FAIL: Hardware CP_MEM_WRITE proof timed out\n");
            io.close(conn);
            return 1;
        }
        const uint32_t got = scratchWords[0];
        printf("Hardware CP_MEM_WRITE proof: wrote=0x%08x readback=0x%08x [%s] (sop=%.2fus eop=%.2fus)\n",
               kProofCookie, got, (got == kProofCookie) ? "PASS" : "MISMATCH", sopUs, eopUs);
        if (got != kProofCookie) {
            io.close(conn);
            return 1;
        }
    }

    // 5. Warmup
    const uint32_t nopDw = encodeNopIb(ibWords);
    for (uint32_t i = 0; i < opt.warmup; ++i) {
        double s = 0, e = 0;
        bool db = false;
        const uint32_t dw = opt.writeMode
            ? encodeScratchWriteIb(ibWords, scratchBo.gpu_iova, 0xA8300000u | i)
            : nopDw;
        if (!runOneSubmit(dw, nullptr, s, e, db)) {
            io.close(conn);
            return 1;
        }
    }

    if (opt.sleepTest) {
        // Sleep 5 ms so feeder enters A830_KMD_SLEEPING, verifying Dekker wakeup on iter 0
        usleep(5000);
        printf("Sleep-test: statPage->kmd_state after 5ms idle = %u (0=SLEEPING, 1=POLLING)\n",
               statPage->kmd_state);
    }

    // 6. Measured Run
    std::vector<a830::probe::LatencySample> samples;
    std::vector<double> feedUsList;
    samples.reserve(opt.iters);
    feedUsList.reserve(opt.iters);

    const uint64_t aoStart = statPage->gpu_ao_ts;
    for (uint32_t i = 0; i < opt.iters; ++i) {
        const uint32_t cookie = 0xA8310000u | i;
        const uint32_t dw = opt.writeMode
            ? encodeScratchWriteIb(ibWords, scratchBo.gpu_iova, cookie)
            : nopDw;
        uint32_t feedUsX100 = 0u;
        a830::probe::LatencySample sample{};
        if (!runOneSubmit(dw, &feedUsX100, sample.sopUs, sample.eopUs, sample.rangDoorbell)) {
            fprintf(stderr, "ABORTED at iter %u/%u\n", i, opt.iters);
            io.close(conn);
            return 1;
        }
        if (opt.writeMode && scratchWords[0] != cookie) {
            fprintf(stderr, "ERROR: iter %u scratch mismatch: expected 0x%08x got 0x%08x\n",
                    i, cookie, scratchWords[0]);
            io.close(conn);
            return 1;
        }
        samples.push_back(sample);
        feedUsList.push_back(static_cast<double>(feedUsX100) / 100.0);
    }
    const uint64_t aoEnd = statPage->gpu_ao_ts;

    std::sort(feedUsList.begin(), feedUsList.end());
    const auto summary = a830::probe::summarizeLatencySamples(samples, 50.0);
    char label[96];
    snprintf(label, sizeof(label), "K90 Silicon %s notify=%u %s",
             opt.writeMode ? "CP_MEM_WRITE" : "CP_NOP",
             opt.notifyIrq ? 1u : 0u,
             opt.compositor ? "RB0" : "RB1");
    a830::probe::printLatencyReport(label, summary);
    printf("  feed - sub (us): p50=%.2f  p95=%.2f  p99=%.2f\n",
           a830::probe::percentileSorted(feedUsList, 50.0),
           a830::probe::percentileSorted(feedUsList, 95.0),
           a830::probe::percentileSorted(feedUsList, 99.0));
    printf("  GMU AO delta   : %llu ticks (%.2f ms @ 19.2 MHz), GX freq=%u MHz, done_fence=%llu\n",
           static_cast<unsigned long long>(aoEnd >= aoStart ? aoEnd - aoStart : 0ULL),
           a830::probe::aoTicksToUs(aoEnd >= aoStart ? aoEnd - aoStart : 0ULL) / 1000.0,
           statPage->gpu_freq_mhz,
           static_cast<unsigned long long>(statPage->done_fence));

    // 7. Clean teardown
    A830BoFreeReq freeReq{};
    freeReq.ctx_handle = ctxRep.ctx_handle;
    freeReq.bo_handle  = ibBo.bo_handle;
    (void)io.callStruct(conn, A830_METHOD_BO_FREE, &freeReq, sizeof(freeReq), nullptr, nullptr);
    freeReq.bo_handle  = scratchBo.bo_handle;
    (void)io.callStruct(conn, A830_METHOD_BO_FREE, &freeReq, sizeof(freeReq), nullptr, nullptr);

    A830DestroyContextReq dctx{};
    dctx.ctx_handle = ctxRep.ctx_handle;
    (void)io.callStruct(conn, A830_METHOD_DESTROY_CONTEXT, &dctx, sizeof(dctx), nullptr, nullptr);
    io.close(conn);
    return summary.meetsTarget50Us ? 0 : 1;
}
