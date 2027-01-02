// SPDX-License-Identifier: MIT
//
// A830DirectService.cpp -- Boot-arg gated (`a830_direct=1` / `a830_ubwc5=1`)
// parallel XNU IOService + IOUserClient Stage 2 zero-syscall SPSC driver for
// REDMI K90 (Qualcomm SM8750 / Adreno 830v2 0x44050001).
//
// Coexists cleanly with legacy AnnibaleGPU during debug bring-up:
//   - Default boot (no boot-args): zero runtime footprint.
//   - `a830_direct=1`: registers `A830DirectService` exposing ALL 8 cold-path
//     ABI selectors (`a830_ring_abi.h`), direct RO mapping of hardware
//     `s->timestamps` (`sop_ts`/`eop_ts`), lock-free SPSC submit ring,
//     Dekker adaptive-poll/sleep feeder thread (0 syscalls while active,
//     coalesced GMU doorbell, zero `gGPULock` on hot path).
//   - `a830_ubwc5=1`: enables `a830_dpu_try_flip_ubwc5()` hook in
//     `MiniFramebufferDirect.inc` for K90 1206x2622 -> 1156x2510 x=603 flips.
#define XNU_KERNEL_PRIVATE 1

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/sysctl.h>

#include "MiniIOSurface.h"
#include "a830/a830_ring_abi.h"
#include "a830/a830_surface_fence.hpp"
#include "a830/a830_scanout_ubwc5.hpp"
#include "a830/a830_hw_bridge.hpp"
#include "a830/pm4_a830.hpp"
#include "a830/a830_gen8_regs.hpp"

extern "C" {
kern_return_t kernel_thread_start_priority(thread_continue_t continuation,
                                           void *parameter,
                                           integer_t priority,
                                           thread_t *new_thread);
void thread_set_thread_name(thread_t th, const char *name);
kern_return_t task_get_phys_footprint_limit(task_t task, int *limit_mb);
kern_return_t task_get_diag_footprint_limit_internal(task_t task, uint64_t *new_limit_bytes, bool *threshold_enabled);
uint32_t a830_k90_proc_memlimit_mb(void);
bool A830DirectServiceStart(void);
bool a830_dpu_can_flip_ubwc5(uint32_t iosurface_id,
                             uint32_t width,
                             uint32_t height);
bool a830_dpu_try_flip_ubwc5(uint32_t iosurface_id,
                             uint32_t dpu_iova,
                             uint32_t width,
                             uint32_t height,
                             uint32_t boot_src_format,
                             uint32_t boot_op0,
                             uint32_t boot_op1,
                             uint32_t extra_flush);
void a830_dpu_log_ubwc5_latch(uint32_t iosurface_id,
                              bool taken,
                              uint32_t frames_before,
                              uint32_t frames_after,
                              uint32_t dpu_fsr,
                              uint64_t fault_iova);
void a830_dpu_restore_linear_after_ubwc5(void);
void a830_dpu_quiesce_ubwc5(void);
uint32_t a830_ubwc5_scanout_backing_bytes(uint32_t width, uint32_t height, uint32_t format);
void a830_ubwc5_unbind_surface(uint32_t iosurface_id);
bool a830_ubwc5_decompress_surface(MiniIOSurface *surface);

/* Existing K90 GPU / BO / SMMU C exports (bsd/dev/annibale/annibale_gpu_dispatch.c) */
bool     annibale_gpu_ready(void);
bool     annibale_gpu_accepting(void);
bool     annibale_gpu_done_fast(uint32_t fence);
uint64_t annibale_gpu_address(uint64_t size, uint32_t *refusal);
void     annibale_gpu_address_free(uint64_t address, uint64_t size);
bool     annibale_gpu_map(uint64_t address, uint64_t phys, bool read_only);
bool     annibale_gpu_mapped(void);
bool     annibale_gpu_unmap(uint64_t address, uint64_t size);
void     annibale_gpu_to_memory(void *start, uint64_t size);
void     annibale_gpu_speed(uint32_t *mhz, uint32_t *changes);
bool     annibale_gpu_speed_needs_work(void);
uint32_t annibale_gpu_speed_prepare(void);
void     annibale_gpu_speed_tick_now(void);
void     annibale_gpu_speed_idle(void);
uint32_t annibale_gpu_irqs(void);
void     annibale_gpu_pause(uint32_t seen, uint32_t poll_us, uint32_t longest_us);
void     AnnibaleGPULock(void);
bool     AnnibaleGPUTryLock(void);
void     AnnibaleGPUUnlock(void);
typedef bool (*a830_surface_wait_fn)(uint32_t sid, uint64_t milliseconds);
void     AnnibaleGPUSetA830SurfaceWait(a830_surface_wait_fn fn);
extern bool adreno8_gpu8_preempt;
extern bool adreno8_gpu_coherent;
extern uint64_t adreno8_retired_total;

vm_map_address_t phystokv_range(uint64_t pa, vm_size_t *max_len);
vm_offset_t      ml_io_map(vm_offset_t phys_addr, vm_size_t size);

/* Stage 2 zero-lock HWSCHED slot bridge exported from bsd/dev/adreno8/adreno8_context.c */
struct a830_k90_slot_hw {
    uint32_t slot;
    uint32_t hw_ctx_id;
    uint32_t doorbell_bit;
    uint32_t queue_gmu_addr;
    uint64_t timestamps_phys;
    uint64_t timestamps_kva;
    uint64_t timestamp_view;
    uint64_t queue_view;
    uint32_t last_hw_ts;
};

bool     a830_k90_slot_acquire(bool is_compositor, int pid, struct a830_k90_slot_hw *out);
bool     a830_k90_slot_acquire_shared_normal(struct a830_k90_slot_hw *out);
bool     a830_k90_slot_is_failed(uint32_t slot);
void     a830_k90_slot_release(uint32_t slot);
uint32_t a830_k90_slot_publish_nodb(uint32_t slot,
                                    const uint64_t *iovas,
                                    const uint32_t *dwords,
                                    uint32_t count,
                                    bool notify_irq,
                                    uint32_t *out_doorbell_bit);
void     a830_k90_ring_doorbell(uint32_t doorbell_mask);
uint64_t a830_k90_read_ao_ts(void);
}

enum : uint32_t {
    kA830DbgDcvs   = 1u << 0,
    kA830DbgFeeder = 1u << 1,
    kA830DbgLayout = 1u << 2,
    kA830DbgFault  = 1u << 3,
};
static uint32_t gA830DbgMask = 0u;
static uint32_t gA830WbIb = 1u;

/* Forward declarations for sidecar hooks implemented in a830/A830DirectDpuUbwc5.inc */
static void a830_sidecar_set_active_ubwc5(uint32_t sid, bool active);
static void a830_sidecar_activate_panel_ubwc5(MiniIOSurface *surf);

namespace {

static constexpr uint64_t kK90BoVaStart         = 0x100000000ULL;  // ADRENO8_GPU_BO_START (4 GiB)
static constexpr uint64_t kK90BoVaEnd           = 0x1000000000ULL; // ADRENO8_GPU_BO_END (64 GiB)
static constexpr uint64_t kMaxBoBytes           = 512ULL * 1024ULL * 1024ULL;
static_assert(kK90BoVaStart > 0ULL && kK90BoVaStart < kK90BoVaEnd,
              "kK90BoVaStart/End range invalid");
static_assert((kK90BoVaStart & (0x200000ULL - 1ULL)) == 0ULL &&
              (kK90BoVaEnd & (0x200000ULL - 1ULL)) == 0ULL,
              "kK90BoVaStart/End must be 2 MiB aligned");
static_assert(kMaxBoBytes <= (kK90BoVaEnd - kK90BoVaStart),
              "kMaxBoBytes exceeds BO VA window");
static constexpr uint32_t kMaxHwSlots           = 16u;             // Hardware HWSCHED slots (0=RB0, 1=shared RB1, 2..15=dedicated RB1)
static constexpr uint32_t kMaxFeederSlots       = 64u;             // Virtual SPSC feeder slots multiplexing onto 16 HW slots for full-system sole-driver Metal
static constexpr uint32_t kMaxInflight          = 12u;
static constexpr uint32_t kMaxClientContexts    = 4u;
static constexpr uint32_t kMaxClientBos         = 4096u;
static constexpr uint32_t kMaxDeferredBos       = 1024u;
static constexpr uint32_t kMaxGarbage           = 32u;
static constexpr uint32_t kMaxTrackedSurfaces   = 1024u;

static constexpr uint32_t kTokenCtxBase         = 0x1000u;
static constexpr uint32_t kTokenCtxStride       = 4u;
static constexpr uint32_t kTokenBoBase          = 0x2000u;

static inline uint64_t nowNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static inline bool k90TsBefore(uint32_t a, uint32_t b) {
    if (!adreno8_gpu8_preempt) {
        return static_cast<int32_t>(a - b) < 0;
    }
    return static_cast<int32_t>(static_cast<uint32_t>(a - b) << 5) < 0;
}

static inline uint32_t k90InflightCount(uint32_t lastHwTs, uint32_t eopTs) {
    if (lastHwTs == 0u || !k90TsBefore(eopTs, lastHwTs)) {
        return 0u;
    }
    if (!adreno8_gpu8_preempt) {
        return lastHwTs - eopTs;
    }
    return (lastHwTs - eopTs) & 0x07FFFFFFu;
}


static IOLock                                    *gColdLock = nullptr; // Cold-path BO/attach only
static IOLock                                    *gKernelBlitLock = nullptr; // Serializes cold-path CPU-lock UBWC5->Linear hardware A2D decompress
static IOSimpleLock                              *gUbwc5SidecarLock = nullptr; // Non-preemptible writer spinlock for gUbwc5Sidecar seqlock (prevents fb_pri=92 reader livelock)
static bool                                       gServiceStarted = false;

#include "a830/A830DirectSurfTracker.inc"
#include "a830/A830DirectFeeder.inc"


static int a830_dbg_mask_sysctl(struct sysctl_oid *oidp __unused,
                                void *arg1 __unused,
                                int arg2 __unused,
                                struct sysctl_req *req) {
    uint32_t cur = __atomic_load_n(&gA830DbgMask, __ATOMIC_RELAXED);
    uint32_t next = cur;
    int changed = 0;
    int err = sysctl_io_number(req, cur, sizeof(next), &next, &changed);
    if (err == 0 && changed) {
        __atomic_store_n(&gA830DbgMask, next, __ATOMIC_RELEASE);
        a830BroadcastRuntimeCtrlFlags(next);
    }
    return err;
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-designated-field-initializers"
SYSCTL_PROC(_kern, OID_AUTO, a830_dbg_mask,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, a830_dbg_mask_sysctl, "IU",
            "A830Direct debug and runtime control mask");
#pragma clang diagnostic pop

static int a830_wb_ib_sysctl(struct sysctl_oid *oidp __unused,
                             void *arg1 __unused,
                             int arg2 __unused,
                             struct sysctl_req *req) {
    uint32_t cur = __atomic_load_n(&gA830WbIb, __ATOMIC_RELAXED);
    uint32_t next = cur;
    int changed = 0;
    int err = sysctl_io_number(req, cur, sizeof(next), &next, &changed);
    if (err == 0 && changed) {
        __atomic_store_n(&gA830WbIb, next ? 1u : 0u, __ATOMIC_RELEASE);
    }
    return err;
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-designated-field-initializers"
SYSCTL_PROC(_kern, OID_AUTO, a830_wb_ib,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, a830_wb_ib_sysctl, "IU",
            "A830Direct WB-cached IB/scratch CPU mapping (requires gpu_coherent=1)");
#pragma clang diagnostic pop


} // namespace

#include "a830/A830DirectDpuUbwc5.inc"
#include "a830/A830DirectDecompress.inc"
#include "a830/A830DirectUserClient.inc"
#include "a830/A830DirectBoTable.inc"

extern "C" bool A830DirectServiceStart(void) {
    if (gServiceStarted) return true;
    if (!gColdLock) {
        gColdLock = IOLockAlloc();
        if (!gColdLock) return false;
    }
    if (!gKernelBlitLock) {
        gKernelBlitLock = IOLockAlloc();
        if (!gKernelBlitLock) return false;
    }
    if (!gUbwc5SidecarLock) {
        gUbwc5SidecarLock = IOSimpleLockAlloc();
        if (!gUbwc5SidecarLock) return false;
    }

    // Default-ON for A830Direct sole driver (explicit =0 boot-arg still overrides for diagnostics).
    uint32_t argVal = 1u;
    gBootCapMask = 0u;
    (void)PE_parse_boot_argn("a830_llcc", &argVal, sizeof(argVal));
    if (argVal != 0u) {
        gBootCapMask |= A830_CAP_LLCC_OUTER_WB;
    }
    argVal = 1u;
    (void)PE_parse_boot_argn("a830_split_ttbr", &argVal, sizeof(argVal));
    if (argVal != 0u) {
        gBootCapMask |= A830_CAP_SPLIT_TTBR1;
    }
    argVal = 1u;
    (void)PE_parse_boot_argn("a830_ubwc5", &argVal, sizeof(argVal));
    if (argVal != 0u) {
        gBootCapMask |= A830_CAP_UBWC5;
    }
    uint32_t dbgMask = 0u;
    if (PE_parse_boot_argn("a830_dbg_mask", &dbgMask, sizeof(dbgMask))) {
        __atomic_store_n(&gA830DbgMask, dbgMask, __ATOMIC_RELAXED);
    }
    uint32_t wbIb = 1u;
    if (PE_parse_boot_argn("a830_wb_ib", &wbIb, sizeof(wbIb))) {
        __atomic_store_n(&gA830WbIb, wbIb ? 1u : 0u, __ATOMIC_RELAXED);
    }
    uint32_t pollUs = 0u;
    if (PE_parse_boot_argn("a830_poll_us", &pollUs, sizeof(pollUs)) && pollUs >= 50u && pollUs <= 50000u) {
        gAdaptivePollNs = static_cast<uint64_t>(pollUs) * 1000ULL;
    }

    if (!gFeederStarted) {
        // BASEPRI_KERNEL(81) + 4 = 85: preempts normal kernel/user threads, stays below fb_pri=92 (BASEPRI_PREEMPT).
        constexpr integer_t kA830FeederPriority = 85;
        thread_t feederThread = THREAD_NULL;
        if (kernel_thread_start_priority(a830_feeder_thread, nullptr, kA830FeederPriority, &feederThread) != KERN_SUCCESS) {
            IOLog("a830: failed to spawn lock-free SPSC feeder thread\n");
            return false;
        }
        thread_set_thread_name(feederThread, "a830-feeder");
        thread_deallocate(feederThread);
        gFeederStarted = 1u;
    }

    IOService *provider = IOService::getPlatform();
    if (!provider) return false;
    A830DirectService *svc = OSTypeAlloc(A830DirectService);
    if (!svc) return false;
    if (!svc->init() || !svc->attach(provider) || !svc->start(provider)) {
        svc->release();
        return false;
    }
    gServiceStarted = true;
    AnnibaleGPUSetA830SurfaceWait(a830_surface_wait_pending);
    IOLog("a830: A830DirectService sole-driver live (chip=0x%08x, abi=%u, vslots=%u, poll_us=%llu, caps=%#x)\n",
          A830_CHIP_ID_A830V2, A830_ABI_VERSION, kMaxFeederSlots,
          static_cast<unsigned long long>(gAdaptivePollNs / 1000ULL), gBootCapMask);
    return true;
}
