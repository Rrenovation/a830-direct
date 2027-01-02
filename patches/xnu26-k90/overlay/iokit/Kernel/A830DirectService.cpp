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
#include <IOKit/IODeviceMemory.h>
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
static uint32_t gA830WbIb = 0u;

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

static void cleanPagesToMemory(IOMemoryDescriptor *memory, uint64_t size) {
    for (uint64_t offset = 0; offset < size;) {
        IOByteCount length = 0;
        addr64_t phys = memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
        if (phys == 0 || length == 0) {
            return;
        }
        if (length > size - offset) {
            length = static_cast<IOByteCount>(size - offset);
        }
        for (uint64_t done = 0; done < length;) {
            vm_size_t run = static_cast<vm_size_t>(length - done);
            vm_map_address_t at = phystokv_range(phys + done, &run);
            annibale_gpu_to_memory(reinterpret_cast<void *>(at), run);
            done += run;
        }
        offset += length;
    }
}

// =========================================================================
// Lock-Free Single-Point Feeder Engine (Zero gGPULock on Submit Hot Path)
// =========================================================================
struct A830TrackedSurf {
    MiniIOSurface *surface    = nullptr;
    uint64_t       bytes      = 0ULL;
    uint32_t       lastSeed   = 0u;
    bool           pushed     = false;
    uint64_t       lastPushNs = 0ULL;
};

struct A830SurfCacheTracker {
    static constexpr uint16_t kEmpty = 0xFFFFu;
    static constexpr uint32_t kHashSize = 2048u;
    static constexpr uint32_t kHashMask = kHashSize - 1u;

    IOLock          *lock    = nullptr;
    A830TrackedSurf *entries = nullptr;
    uint32_t         count   = 0u; // high-water/active count kept in sync with activeCount
    uint16_t         hashIdx[kHashSize];
    uint16_t         activeSlots[kMaxTrackedSurfaces];
    uint16_t         activePos[kMaxTrackedSurfaces];
    uint16_t         freeSlots[kMaxTrackedSurfaces];
    uint16_t         activeCount = 0u;
    uint16_t         freeTop     = 0u;
    uint32_t         flushers    = 0u; // in-flight flushDirty() callers (protected by lock)

    // Caller holds lock; spin-free wait helper called without holding lock.
    void waitFlushersDrained() {
        uint32_t tries = 0u;
        for (;;) {
            IOLockLock(lock);
            const bool done = (flushers == 0u);
            IOLockUnlock(lock);
            if (done) return;
            if (tries == 400u) {
                IOLog("a830: flushDirty still in flight during teardown; continuing to wait\n");
            }
            ++tries;
            delay(50u);
        }
    }

    void reset() {
        count = 0u;
        activeCount = 0u;
        freeTop = static_cast<uint16_t>(kMaxTrackedSurfaces);
        for (uint32_t i = 0; i < kHashSize; ++i) hashIdx[i] = kEmpty;
        for (uint32_t i = 0; i < kMaxTrackedSurfaces; ++i) {
            freeSlots[i] = static_cast<uint16_t>(kMaxTrackedSurfaces - 1u - i);
            activePos[i] = kEmpty;
        }
    }

    static inline uint32_t bucketFor(const MiniIOSurface *s) {
        const uint64_t k = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(s));
        return static_cast<uint32_t>(((k >> 4u) * 0x9E3779B97F4A7C15ULL) >> 51u) & kHashMask;
    }

    uint16_t findSlotLocked(const MiniIOSurface *s) const {
        uint32_t h = bucketFor(s);
        for (;;) {
            const uint16_t slot = hashIdx[h];
            if (slot == kEmpty) return kEmpty;
            if (entries[slot].surface == s) return slot;
            h = (h + 1u) & kHashMask;
        }
    }

    void insertHashLocked(uint16_t slot) {
        uint32_t h = bucketFor(entries[slot].surface);
        while (hashIdx[h] != kEmpty) h = (h + 1u) & kHashMask;
        hashIdx[h] = slot;
    }

    void removeHashLocked(uint16_t target) {
        uint32_t pos = bucketFor(entries[target].surface);
        while (hashIdx[pos] != target) pos = (pos + 1u) & kHashMask;
        for (;;) {
            hashIdx[pos] = kEmpty;
            uint32_t j = (pos + 1u) & kHashMask;
            bool moved = false;
            while (hashIdx[j] != kEmpty) {
                const uint16_t cand = hashIdx[j];
                const uint32_t home = bucketFor(entries[cand].surface);
                if (((pos - home) & kHashMask) <= ((j - home) & kHashMask)) {
                    hashIdx[pos] = cand;
                    pos = j;
                    moved = true;
                    break;
                }
                j = (j + 1u) & kHashMask;
            }
            if (!moved) break;
        }
    }

    void track(MiniIOSurface *s, uint64_t bytes, uint32_t seed, uint64_t curNs, bool alreadyPushed) {
        if (!lock || !entries || !s) return;
        IOLockLock(lock);
        uint16_t slot = findSlotLocked(s);
        if (slot != kEmpty) {
            A830TrackedSurf &e = entries[slot];
            if (bytes > e.bytes) e.bytes = bytes;
            if (alreadyPushed) {
                e.lastSeed   = seed;
                e.lastPushNs = curNs;
                e.pushed     = true;
            }
            IOLockUnlock(lock);
            return;
        }
        if (freeTop == 0u) {
            IOLockUnlock(lock);
            return;
        }
        slot = freeSlots[--freeTop];
        A830TrackedSurf &e = entries[slot];
        e.surface    = s;
        e.bytes      = bytes;
        e.lastSeed   = seed;
        e.pushed     = alreadyPushed;
        e.lastPushNs = curNs;
        insertHashLocked(slot);
        activePos[slot] = activeCount;
        activeSlots[activeCount++] = slot;
        count = activeCount;
        IOLockUnlock(lock);
    }

    void untrack(MiniIOSurface *s) {
        if (!lock || !entries || !s) return;
        IOLockLock(lock);
        const uint16_t slot = findSlotLocked(s);
        if (slot != kEmpty) {
            removeHashLocked(slot);
            const uint16_t pos = activePos[slot];
            const uint16_t lastSlot = activeSlots[--activeCount];
            activeSlots[pos] = lastSlot;
            activePos[lastSlot] = pos;
            activePos[slot] = kEmpty;
            entries[slot] = A830TrackedSurf{};
            freeSlots[freeTop++] = slot;
            count = activeCount;
        }
        IOLockUnlock(lock);
    }

    void flushDirty(uint64_t targetSid, uint64_t waitSid, uint64_t curNs) {
        IOLock *lk = lock;
        if (!lk || !entries) return;
        IOLockLock(lk);
        ++flushers;
        IOLockUnlock(lk);
        struct PendingClean {
            MiniIOSurface *surf;
            uint64_t       bytes;
        };
        bool flushedAny = false;
        for (;;) {
            PendingClean batch[32];
            uint32_t batchCount = 0u;
            IOLockLock(lk);
            const uint16_t n = activeCount;
            for (uint32_t i = 0; i < n && batchCount < 32u; ++i) {
                A830TrackedSurf &e = entries[activeSlots[i]];
                MiniIOSurface *s = e.surface;
                if (!s || !s->kpixels || e.bytes == 0ULL) continue;
                const uint32_t seed = s->shared() ? __atomic_load_n(&s->shared()->seed, __ATOMIC_ACQUIRE) : 0u;
                const bool isExplicit = (targetSid != 0ULL && s->sid == static_cast<uint32_t>(targetSid)) ||
                                        (waitSid != 0ULL && s->sid == static_cast<uint32_t>(waitSid));
                if (e.pushed && seed == e.lastSeed && (!isExplicit || (curNs - e.lastPushNs) < 4000000ULL)) {
                    continue;
                }
                e.lastSeed   = seed;
                e.lastPushNs = curNs;
                e.pushed     = true;
                s->retain(); // OSObject ref keeps free() (and kpixels/backing teardown) from running outside the lock
                batch[batchCount].surf  = s;
                batch[batchCount].bytes = e.bytes;
                ++batchCount;
            }
            IOLockUnlock(lk);

            for (uint32_t b = 0; b < batchCount; ++b) {
                MiniIOSurface *s = batch[b].surf;
                annibale_gpu_to_memory(s->kpixels, batch[b].bytes);
                s->release();
            }
            if (batchCount == 0u) break;
            flushedAny = true;
            if (batchCount < 32u) break;
        }
        if (flushedAny) {
            annibale_gpu_to_memory(nullptr, 0ULL);
        }
        IOLockLock(lk);
        --flushers;
        IOLockUnlock(lk);
        // Do not touch any member of 'this' after dropping flushers.
    }
};

struct InflightPair {
    uint32_t hwTs         = 0u;
    uint32_t ringReadIdx  = 0u;
    uint64_t fenceSeq     = 0ULL;
    uint32_t writeSids[A830_SLOT_MAX_WRITE_SURFS]{};
    uint32_t readSids[A830_SLOT_MAX_WAIT_SURFS]{};
    uint8_t  writeCount   = 0u;
    uint8_t  readCount    = 0u;
    bool     waitAllReads = false;
    bool     active       = false;
};

struct FeederSlot {
    uint32_t                    active         = 0u; // atomic acquire/release
    uint32_t                    readers        = 0u; // atomic lock-free reader refcount for a830_surface_wait_pending
    uint32_t                    generation     = 0u; // bumped on attach for deferred-free retirement
    uint32_t                    k90Slot        = 0u;
    uint32_t                    hwCtxId        = 0u;
    bool                        isCompositor   = false;
    bool                        hasStashed     = false;
    uint32_t                    lastHwTs       = 0u;
    uint32_t                    retiredReadIdx = 0u; // submitRing read_idx retired by hardware EOP
    uint64_t                    busySinceNs    = 0ULL;
    uint64_t                    pendingScheduledFence = 0ULL;
    A830SubmitRing             *submitRing     = nullptr;
    volatile A830HwTimestamps  *hwTs           = nullptr;
    A830StatPage               *statPage       = nullptr;
    A830SurfCacheTracker       *surfTracker    = nullptr;
    A830SubmitSlot              stashed{};
    A830SlotSurfaces            stashedSurfs{};
    InflightPair                inflight[16]{};
};

static IOLock                                    *gColdLock = nullptr; // Cold-path BO/attach only
static IOLock                                    *gKernelBlitLock = nullptr; // Serializes cold-path CPU-lock UBWC5->Linear hardware A2D decompress
static IOSimpleLock                              *gUbwc5SidecarLock = nullptr; // Non-preemptible writer spinlock for gUbwc5Sidecar seqlock (prevents fb_pri=92 reader livelock)
static FeederSlot                                 gFeederSlots[kMaxFeederSlots]{};
static uint64_t                                   gActiveSlotMask = 0ULL; // atomic bitmask of slots ever published active

// Single-thread feeder debug counters (touched in feeder thread only; zero atomics, zero cost when mask==0).
static uint64_t gDbgDcvsDrainCalls = 0ULL;
static uint64_t gDbgDcvsDrainTotalUs = 0ULL;
static uint64_t gDbgDcvsDrainMaxUs = 0ULL;
static uint64_t gDbgDcvsDrainTimeouts = 0ULL;
static uint64_t gDbgDcvsGateBlocked = 0ULL;
static uint64_t gDbgFeederSleeps = 0ULL;
static uint64_t gDbgFeederWakes = 0ULL;

static void a830BroadcastRuntimeCtrlFlags(uint32_t val) {
    uint64_t m = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE);
    while (m != 0ULL) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        FeederSlot &st = gFeederSlots[i];
        if (__atomic_load_n(&st.active, __ATOMIC_ACQUIRE) == 0u) continue;
        __atomic_fetch_add(&st.readers, 1u, __ATOMIC_ACQ_REL);
        if (__atomic_load_n(&st.active, __ATOMIC_ACQUIRE) == 0u) {
            __atomic_fetch_sub(&st.readers, 1u, __ATOMIC_RELEASE);
            continue;
        }
        if (A830StatPage *sp = __atomic_load_n(&st.statPage, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&sp->runtime_ctrl_flags, val, __ATOMIC_RELEASE);
        }
        __atomic_fetch_sub(&st.readers, 1u, __ATOMIC_RELEASE);
    }
}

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
            "A830Direct WB-cached IB/scratch CPU mapping opt-in");
#pragma clang diagnostic pop

static void a830LogActiveSlotsSnapshot(const char *reason) {
    IOLog("a830: dbg active slots snapshot (%s):\n", reason);
    uint64_t m = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE);
    uint32_t shown = 0u;
    while (m != 0ULL && shown < 8u) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        FeederSlot &st = gFeederSlots[i];
        if (__atomic_load_n(&st.active, __ATOMIC_ACQUIRE) == 0u) continue;
        __atomic_fetch_add(&st.readers, 1u, __ATOMIC_ACQ_REL);
        if (__atomic_load_n(&st.active, __ATOMIC_ACQUIRE) == 0u) {
            __atomic_fetch_sub(&st.readers, 1u, __ATOMIC_RELEASE);
            continue;
        }
        A830StatPage *sp = __atomic_load_n(&st.statPage, __ATOMIC_ACQUIRE);
        uint32_t inflight = 0u;
        for (uint32_t k = 0; k < 16u; ++k) if (st.inflight[k].active) inflight++;
        const uint32_t hwTs = st.lastHwTs;
        const uint32_t k90Slot = st.k90Slot;
        const uint32_t hwCtx = st.hwCtxId;
        const bool hasStashed = st.hasStashed;
        const uint64_t done = sp ? __atomic_load_n(&sp->done_fence, __ATOMIC_ACQUIRE) : 0ULL;
        __atomic_fetch_sub(&st.readers, 1u, __ATOMIC_RELEASE);
        // Release readers before slow IOLog so clientClose/destroyContextLocked never stalls on us.
        IOLog("a830: dbg slot vslot=%u hw=%u hw_ctx=%u lastHwTs=%#x lastFence=%llu inflight=%u stashed=%d\n",
              i, k90Slot, hwCtx, hwTs, static_cast<unsigned long long>(done), inflight, hasStashed ? 1 : 0);
        ++shown;
    }
}
static uint32_t                                   gHwSlotRefCount[kMaxHwSlots]{};
static pid_t                                      gRb0OwnerPid = 0;
static uint32_t                                   gHwSlotLastHwTs[kMaxHwSlots]{};
static uint32_t                                   gFeederGen = 1u;
static uint32_t                                   gSurfaceLayoutEpoch = 1u;
static a830::dispatch::SurfaceFenceTable          gSurfaceFences{};    // Owned exclusively by feeder thread
static uint32_t                                   gDoorbellEvent = 0u;
static uint32_t                                   gDoorbellPending = 0u;
static uint32_t                                   gFeederStarted = 0u;
static uint64_t                                   gAdaptivePollNs = 10000000ULL; // 10 ms active zero-syscall window (covers full 120Hz 8.33ms frame + jitter, eliminating micro-sleeps during active scrolling; a830_poll_us overrides)
static uint32_t                                   gBootCapMask =
    A830_CAP_LLCC_OUTER_WB | A830_CAP_SPLIT_TTBR1 | A830_CAP_UBWC5;

// Single-owner kernel hardware A2D UBWC5->Linear decompress channel (executed on a830_feeder_thread
// so GMU RSCC/bus wake and gSurfaceFences cross-slot ordering stay strictly single-owner).
enum KernelBlitState : uint32_t {
    kKernelBlitIdle      = 0u,
    kKernelBlitPending   = 1u,
    kKernelBlitSubmitted = 2u,
    kKernelBlitDone      = 3u,
    kKernelBlitAbandoned = 5u, /* Caller timed out on Claimed/Submitted: feeder owns unmap + cleanup on EOP */
    kKernelBlitClaimed   = 6u, /* Feeder atomically claimed Pending before writing HWSCHED queue */
};

struct KernelBlitRequest {
    volatile uint32_t state;
    uint64_t          ibIova;
    uint32_t          ibDwords;
    uint32_t          targetSid;
    uint32_t          hwTs;
    uint64_t          surfIova;   /* Owned by Abandoned cleanup until EOP retires (0 otherwise) */
    uint64_t          surfBytes;  /* Mapping size paired with surfIova */
};

static KernelBlitRequest                          gKernelBlitReq{};
static uint32_t                                   gKernelBlitDoneEvent = 0u;
static bool                                       gKernelBlitHwReady = false;
static a830_k90_slot_hw                           gKernelBlitHw{};
static IOBufferMemoryDescriptor                  *gKernelBlitIbMem = nullptr;
static uint64_t                                   gKernelBlitIbIova = 0ULL;
static IOBufferMemoryDescriptor                  *gKernelBlitScratchMem = nullptr;
static uint64_t                                   gKernelBlitScratchIova = 0ULL;
static uint64_t                                   gKernelBlitScratchBytes = 0ULL;
static uint64_t                                   gKernelDecompressCount = 0ULL;

static void a830BumpLayoutEpoch() {
    const uint32_t next = __atomic_add_fetch(&gSurfaceLayoutEpoch, 1u, __ATOMIC_ACQ_REL);
    uint64_t m = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE);
    while (m != 0ULL) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        if (__atomic_load_n(&gFeederSlots[i].active, __ATOMIC_ACQUIRE) == 0u) continue;
        if (gFeederSlots[i].statPage) {
            __atomic_store_n(&gFeederSlots[i].statPage->layout_epoch, next, __ATOMIC_RELEASE);
        }
    }
}

static bool a830MapMemoryIntoGpu(IOMemoryDescriptor *memory,
                                 uint64_t offset,
                                 uint64_t size,
                                 bool readOnly,
                                 uint64_t *outIova) {
    if (!memory || !outIova || size == 0ULL || ((offset | size) & 4095ULL) != 0ULL) {
        return false;
    }
    AnnibaleGPULock();
    if (!annibale_gpu_ready()) {
        AnnibaleGPUUnlock();
        return false;
    }
    uint32_t refusal = 0u;
    const uint64_t iova = annibale_gpu_address(size, &refusal);
    if (iova == 0ULL) {
        AnnibaleGPUUnlock();
        return false;
    }
    addr64_t phys = 0;
    IOByteCount segLen = 0;
    bool ok = true;
    for (uint64_t off = 0; off < size && ok; off += 4096ULL, phys += 4096ULL, segLen -= 4096ULL) {
        if (segLen < 4096ULL) {
            phys = memory->getPhysicalSegment(offset + off, &segLen, kIOMemoryMapperNone);
            ok = (phys != 0 && (phys & 4095ULL) == 0 && segLen >= 4096ULL);
        }
        ok = ok && annibale_gpu_map(iova + off, phys, readOnly);
    }
    ok = annibale_gpu_mapped() && ok;
    if (!ok) {
        if (annibale_gpu_unmap(iova, size)) {
            annibale_gpu_address_free(iova, size);
        }
        AnnibaleGPUUnlock();
        return false;
    }
    AnnibaleGPUUnlock();
    *outIova = iova;
    return true;
}

static bool a830UnmapMemoryFromGpu(uint64_t iova, uint64_t size) {
    if (iova == 0ULL || size == 0ULL) return true;
    AnnibaleGPULock();
    const bool ok = annibale_gpu_ready() && annibale_gpu_unmap(iova, size);
    if (ok) {
        annibale_gpu_address_free(iova, size);
    }
    AnnibaleGPUUnlock();
    return ok;
}

static void wakeFeederThread() {
    __atomic_store_n(&gDoorbellPending, 1u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&gDoorbellEvent));
}

static bool anyFeederWorkPending() {
    if (__atomic_load_n(&gDoorbellPending, __ATOMIC_ACQUIRE) != 0u) {
        return true;
    }
    const uint32_t kBlitState = __atomic_load_n(&gKernelBlitReq.state, __ATOMIC_ACQUIRE);
    if (kBlitState == kKernelBlitPending || kBlitState == kKernelBlitClaimed ||
        kBlitState == kKernelBlitAbandoned) {
        return true;
    }
    uint64_t m = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE);
    while (m != 0ULL) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        if (__atomic_load_n(&gFeederSlots[i].active, __ATOMIC_ACQUIRE) == 0u) continue;
        if (gFeederSlots[i].hasStashed) return true;
        A830SubmitRing *ring = gFeederSlots[i].submitRing;
        if (!ring) continue;
        const uint32_t r = __atomic_load_n(&ring->hdr.read_idx, __ATOMIC_ACQUIRE);
        const uint32_t w = __atomic_load_n(&ring->hdr.write_idx, __ATOMIC_ACQUIRE);
        if (r != w) return true;
    }
    return false;
}

static bool anyFeederInflight() {
    const uint32_t kBlitState = __atomic_load_n(&gKernelBlitReq.state, __ATOMIC_ACQUIRE);
    if (kBlitState == kKernelBlitSubmitted || kBlitState == kKernelBlitClaimed ||
        kBlitState == kKernelBlitAbandoned) {
        return true;
    }
    uint64_t m = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE);
    while (m != 0ULL) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        if (__atomic_load_n(&gFeederSlots[i].active, __ATOMIC_ACQUIRE) == 0u) continue;
        for (uint32_t k = 0; k < 16u; ++k) {
            if (gFeederSlots[i].inflight[k].active) return true;
        }
    }
    return false;
}

static void broadcastFeederState(uint32_t state) {
    const uint32_t epoch = __atomic_load_n(&gSurfaceLayoutEpoch, __ATOMIC_ACQUIRE);
    uint64_t m = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE);
    while (m != 0ULL) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        if (__atomic_load_n(&gFeederSlots[i].active, __ATOMIC_ACQUIRE) == 0u) continue;
        if (gFeederSlots[i].statPage) {
            __atomic_store_n(&gFeederSlots[i].statPage->layout_epoch, epoch, __ATOMIC_RELEASE);
            __atomic_store_n(&gFeederSlots[i].statPage->kmd_state, state, __ATOMIC_RELEASE);
        }
    }
}

static bool retireFeederSlot(FeederSlot &st, uint64_t curNs, uint64_t aoTs, uint32_t freqMhz, bool updateAo) {
    if (!st.hwTs || !st.statPage) return false;
    const bool slotFailed = a830_k90_slot_is_failed(st.k90Slot);
    const uint32_t eop = __atomic_load_n(&st.hwTs->eop_ts, __ATOMIC_ACQUIRE);
    uint64_t best = st.statPage->done_fence;
    uint32_t bestRead = __atomic_load_n(&st.retiredReadIdx, __ATOMIC_RELAXED);
    bool stillInflight = false;
    for (uint32_t k = 0; k < 16u; ++k) {
        if (!st.inflight[k].active) continue;
        if (slotFailed || !k90TsBefore(eop, st.inflight[k].hwTs)) {
            if (slotFailed) {
                st.statPage->fault_count++;
            }
            if (st.inflight[k].fenceSeq > best) {
                best = st.inflight[k].fenceSeq;
            }
            if (static_cast<int32_t>(st.inflight[k].ringReadIdx - bestRead) > 0) {
                bestRead = st.inflight[k].ringReadIdx;
            }
            st.inflight[k].active = false;
        } else {
            stillInflight = true;
        }
    }
    if (slotFailed && st.hasStashed) {
        if (st.stashed.fence_seq > best) {
            best = st.stashed.fence_seq;
        }
        st.statPage->fault_count++;
        st.hasStashed = false;
    }
    if (!stillInflight && !st.hasStashed && st.submitRing) {
        const uint32_t curRead = __atomic_load_n(&st.submitRing->hdr.read_idx, __ATOMIC_ACQUIRE);
        if (static_cast<int32_t>(curRead - bestRead) > 0) {
            bestRead = curRead;
        }
    }
    if (bestRead != st.retiredReadIdx) {
        __atomic_store_n(&st.retiredReadIdx, bestRead, __ATOMIC_RELEASE);
    }
    bool retired = false;
    if (best != st.statPage->done_fence) {
        __atomic_store_n(&st.statPage->done_fence, best, __ATOMIC_RELEASE);
        retired = true;
    }
    if (st.busySinceNs != 0ULL && (!stillInflight || retired || (curNs > st.busySinceNs && (curNs - st.busySinceNs) >= 1000000ULL))) {
        if (curNs > st.busySinceNs) {
            uint64_t deltaNs = curNs - st.busySinceNs;
            if (deltaNs > 100000000ULL) deltaNs = 100000000ULL;
            __atomic_fetch_add(&adreno8_retired_total, (deltaNs * 192ULL) / 10000ULL, __ATOMIC_RELAXED);
        }
        st.busySinceNs = stillInflight ? curNs : 0ULL;
    }
    if (updateAo || retired) {
        __atomic_store_n(&st.statPage->gpu_ao_ts, aoTs, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&st.statPage->gpu_freq_mhz, freqMhz, __ATOMIC_RELAXED);
    return retired;
}

static void a830_sidecar_set_active_ubwc5(uint32_t sid, bool active);
static void a830_sidecar_activate_panel_ubwc5(MiniIOSurface *surf);

static void a830_mark_surface_drawn(uint32_t sid,
                                    uint32_t k90Slot,
                                    uint32_t hwTs,
                                    bool markUbwc5 = false,
                                    bool markLinear = false) {
    if (sid == 0u || hwTs == 0u) return;
    MiniIOSurface *surf = MiniIOSurfaceCopy(sid);
    if (!surf) return;
    const uint32_t drawnFence = adreno8_gpu8_preempt
        ? (((k90Slot & 0x1fu) << 27) | (hwTs & 0x07ffffffu))
        : hwTs;
    __atomic_store_n(&surf->drawn, drawnFence, __ATOMIC_RELEASE);
    surf->drawnSince = mach_absolute_time();
    if (markUbwc5 || markLinear) {
        bool wantUbwc5 = markUbwc5 && !markLinear && (surf->ubwc5Eligible != 0u);
        if (wantUbwc5 && surf->ubwc5PixelOffset == 0u) {
            a830_surface_layout lay{};
            uint64_t capBytes = surf->info.allocSize;
            if (surf->memory) {
                const uint64_t cap = surf->memory->getCapacity();
                if (cap > PAGE_SIZE && (cap - PAGE_SIZE) > capBytes) {
                    capBytes = cap - PAGE_SIZE;
                }
            }
            if (a830_compute_ubwc5_layout(surf->info.width, surf->info.height, 4u, &lay) &&
                lay.valid && capBytes >= lay.total_size) {
                surf->ubwc5PixelOffset = lay.pixel_offset;
                surf->ubwc5PixelStride = lay.pitch;
                surf->ubwc5MetaStride  = lay.ubwc_pitch;
                surf->ubwc5MetaSize    = lay.ubwc_layer_size;
                surf->ubwc5TotalBytes  = static_cast<uint32_t>(lay.total_size);
            } else {
                wantUbwc5 = false;
            }
        }
        const uint8_t targetLayout = wantUbwc5 ? A830_MOD_UBWC5 : A830_MOD_LINEAR;
        const uint8_t prevLayout = __atomic_load_n(&surf->ubwc5Layout, __ATOMIC_ACQUIRE);
        if (wantUbwc5) {
            a830_sidecar_activate_panel_ubwc5(surf);
        } else {
            a830_sidecar_set_active_ubwc5(sid, false);
        }
        if (prevLayout != targetLayout) {
            __atomic_store_n(&surf->ubwc5Layout, targetLayout, __ATOMIC_RELEASE);
            a830BumpLayoutEpoch();
        }
    }
    MiniIOSurfaceDrop(surf);
}

static bool a830_surface_wait_pending(uint32_t sid, uint64_t milliseconds) {
    if (sid == 0u) return true;
    const uint64_t deadlineNs = (milliseconds != 0ULL) ? (nowNs() + milliseconds * 1000000ULL) : 0ULL;

    uint64_t sm = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE);
    while (sm != 0ULL) {
        const uint32_t s = static_cast<uint32_t>(__builtin_ctzll(sm));
        sm &= (sm - 1ULL);
        FeederSlot &st = gFeederSlots[s];
        if (__atomic_load_n(&st.active, __ATOMIC_ACQUIRE) == 0u) continue;
        __atomic_fetch_add(&st.readers, 1u, __ATOMIC_ACQ_REL);
        if (__atomic_load_n(&st.active, __ATOMIC_ACQUIRE) == 0u || !st.submitRing || !st.statPage) {
            __atomic_fetch_sub(&st.readers, 1u, __ATOMIC_RELEASE);
            continue;
        }

        uint32_t targetFenceLo = 0u;
        const bool found = a830_ring_max_pending_surface_fence(st.submitRing, sid, &targetFenceLo);
        if (found) {
            uint32_t doneLo = static_cast<uint32_t>(__atomic_load_n(&st.statPage->done_fence, __ATOMIC_ACQUIRE));
            if (static_cast<int32_t>(doneLo - targetFenceLo) < 0) {
                if (milliseconds == 0ULL) {
                    __atomic_fetch_sub(&st.readers, 1u, __ATOMIC_RELEASE);
                    return false;
                }
                if (__atomic_load_n(&st.statPage->kmd_state, __ATOMIC_ACQUIRE) == A830_KMD_SLEEPING) {
                    wakeFeederThread();
                }
                while (true) {
                    if (__atomic_load_n(&st.active, __ATOMIC_ACQUIRE) == 0u) break;
                    doneLo = static_cast<uint32_t>(__atomic_load_n(&st.statPage->done_fence, __ATOMIC_ACQUIRE));
                    if (static_cast<int32_t>(doneLo - targetFenceLo) >= 0) break;
                    if (!annibale_gpu_accepting() || nowNs() >= deadlineNs) {
                        __atomic_fetch_sub(&st.readers, 1u, __ATOMIC_RELEASE);
                        return false;
                    }
                    const uint32_t seen = annibale_gpu_irqs();
                    annibale_gpu_pause(seen, 50u, 500u);
                }
            }
        }
        __atomic_fetch_sub(&st.readers, 1u, __ATOMIC_RELEASE);
    }
    return true;
}

static bool isSingleSurfaceCrossSlotHazard(uint32_t waitSid, uint32_t readerSlot, uint32_t readerK90Slot) {
    if (waitSid == 0u) {
        return false;
    }
    a830::dispatch::SurfaceWriteRef w{};
    if (gSurfaceFences.needsCrossSlotWait(static_cast<uint64_t>(waitSid), readerSlot, &w)) {
        if (w.slot < kMaxFeederSlots &&
            __atomic_load_n(&gFeederSlots[w.slot].active, __ATOMIC_ACQUIRE) != 0u &&
            gFeederSlots[w.slot].k90Slot != readerK90Slot &&
            gFeederSlots[w.slot].hwTs) {
            const uint32_t writerEop = __atomic_load_n(&gFeederSlots[w.slot].hwTs->eop_ts, __ATOMIC_ACQUIRE);
            if (k90TsBefore(writerEop, w.hwTs)) {
                return true;
            }
        }
    }
    // Check async 16-slot pending_surf table across all other active feeder slots on a different HW slot
    // so an async writer (e.g. SpringBoard / app on RB1) whose CB is still queued in its SPSC ring is
    // never overtaken by a higher-priority reader (e.g. backboardd on RB0)!
    uint64_t otherMask = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE) & ~(1ULL << readerSlot);
    while (otherMask != 0ULL) {
        const uint32_t other = static_cast<uint32_t>(__builtin_ctzll(otherMask));
        otherMask &= (otherMask - 1ULL);
        FeederSlot &ost = gFeederSlots[other];
        if (__atomic_load_n(&ost.active, __ATOMIC_ACQUIRE) == 0u) continue;
        if (ost.k90Slot == readerK90Slot || !ost.submitRing || !ost.statPage) continue;
        uint32_t targetFenceLo = 0u;
        if (a830_ring_max_pending_surface_fence(ost.submitRing, waitSid, &targetFenceLo)) {
            const uint32_t doneLo =
                static_cast<uint32_t>(__atomic_load_n(&ost.statPage->done_fence, __ATOMIC_ACQUIRE));
            if (static_cast<int32_t>(doneLo - targetFenceLo) < 0) {
                return true;
            }
        }
    }
    if (MiniIOSurface *surf = MiniIOSurfaceCopy(waitSid)) {
        const uint32_t drawn = __atomic_load_n(&surf->drawn, __ATOMIC_ACQUIRE);
        MiniIOSurfaceDrop(surf);
        if (drawn != 0u) {
            const uint32_t writerSlot = adreno8_gpu8_preempt ? ((drawn >> 27) & 0x1fu) : 0u;
            if (writerSlot != readerK90Slot && !annibale_gpu_done_fast(drawn)) {
                return true;
            }
        }
    }
    return false;
}

static bool isCrossSlotHazard(const A830SubmitSlot &s,
                              const A830SlotSurfaces &surfs,
                              uint32_t readerSlot) {
    const uint32_t readerK90Slot = gFeederSlots[readerSlot].k90Slot;

    // Overflow fallback: CB sampled >8 distinct client IOSurfaces — serialize against any
    // other HW slot that currently has an unretired IOSurface write.
    if ((s.flags & A830_SUBMIT_WAIT_ALL_READS) != 0u) {
        uint64_t otherMask = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE) & ~(1ULL << readerSlot);
        while (otherMask != 0ULL) {
            const uint32_t other = static_cast<uint32_t>(__builtin_ctzll(otherMask));
            otherMask &= (otherMask - 1ULL);
            FeederSlot &ost = gFeederSlots[other];
            if (__atomic_load_n(&ost.active, __ATOMIC_ACQUIRE) == 0u) continue;
            if (ost.k90Slot == readerK90Slot || !ost.submitRing || !ost.statPage) continue;
            const uint32_t doneLo =
                static_cast<uint32_t>(__atomic_load_n(&ost.statPage->done_fence, __ATOMIC_ACQUIRE));
            if (a830_ring_has_any_pending_surface_after(ost.submitRing, doneLo)) {
                return true;
            }
        }
        return false;
    }

    if ((s.flags & A830_SUBMIT_HAS_WAIT_SURFACE) == 0u && surfs.wait_count == 0u) {
        return false;
    }

    if (surfs.wait_count > 0u) {
        const uint32_t n = (surfs.wait_count <= A830_SLOT_MAX_WAIT_SURFS)
                               ? surfs.wait_count : A830_SLOT_MAX_WAIT_SURFS;
        for (uint32_t i = 0u; i < n; ++i) {
            if (isSingleSurfaceCrossSlotHazard(surfs.wait_sids[i], readerSlot, readerK90Slot)) {
                return true;
            }
        }
        return false;
    }
    return isSingleSurfaceCrossSlotHazard(s.wait_surface_id, readerSlot, readerK90Slot);
}

static void a830_sidecar_set_active_ubwc5(uint32_t sid, bool active);

static bool slotSubmissionTouchesSid(const A830SubmitSlot &s,
                                     const A830SlotSurfaces &surfs,
                                     uint32_t sid) {
    if (sid == 0u) return false;
    if ((s.flags & A830_SUBMIT_WAIT_ALL_READS) != 0u) return true;
    if (surfs.write_count > 0u) {
        const uint32_t wn = (surfs.write_count <= A830_SLOT_MAX_WRITE_SURFS)
                                ? surfs.write_count : A830_SLOT_MAX_WRITE_SURFS;
        for (uint32_t i = 0u; i < wn; ++i) {
            if (surfs.write_sids[i] == sid) return true;
        }
    } else if (s.target_surface_id == static_cast<uint64_t>(sid)) {
        return true;
    }
    if (surfs.wait_count > 0u) {
        const uint32_t rn = (surfs.wait_count <= A830_SLOT_MAX_WAIT_SURFS)
                                ? surfs.wait_count : A830_SLOT_MAX_WAIT_SURFS;
        for (uint32_t i = 0u; i < rn; ++i) {
            if (surfs.wait_sids[i] == sid) return true;
        }
    } else if ((s.flags & A830_SUBMIT_HAS_WAIT_SURFACE) != 0u && s.wait_surface_id == sid) {
        return true;
    }
    return false;
}

static bool isSurfaceInflightOnAnySlot(uint32_t sid) {
    if (sid == 0u) return false;
    uint64_t m = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE);
    while (m != 0ULL) {
        const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(m));
        m &= (m - 1ULL);
        if (__atomic_load_n(&gFeederSlots[i].active, __ATOMIC_ACQUIRE) == 0u) continue;
        for (uint32_t k = 0u; k < 16u; ++k) {
            const InflightPair &rec = gFeederSlots[i].inflight[k];
            if (!rec.active) continue;
            if (rec.waitAllReads) return true;
            for (uint8_t wi = 0u; wi < rec.writeCount; ++wi) {
                if (rec.writeSids[wi] == sid) return true;
            }
            for (uint8_t ri = 0u; ri < rec.readCount; ++ri) {
                if (rec.readSids[ri] == sid) return true;
            }
        }
    }
    return false;
}

static void drainFeederSlot(uint32_t slotIdx,
                            uint32_t &doorbellMask,
                            uint32_t &submitted,
                            uint32_t &deferred,
                            uint32_t blockedSid) {
    FeederSlot &st = gFeederSlots[slotIdx];
    if (__atomic_load_n(&st.active, __ATOMIC_ACQUIRE) == 0u || !st.submitRing || !st.hwTs || !st.statPage) {
        return;
    }
    const uint32_t hwSlot = st.k90Slot;
    if (a830_k90_slot_is_failed(hwSlot)) {
        // Fault-fence circuit breaker: drain queued slots without submitting to the isolated HW
        // context so faulted client threads never spin forever waiting on an unretirable fence.
        uint64_t best = __atomic_load_n(&st.statPage->done_fence, __ATOMIC_ACQUIRE);
        if (st.hasStashed) {
            if (st.stashed.fence_seq > best) best = st.stashed.fence_seq;
            st.hasStashed = false;
            st.statPage->fault_count++;
        }
        A830SubmitSlot s{};
        A830SlotSurfaces surfs{};
        while (a830_ring_pop_ex(st.submitRing, &s, &surfs)) {
            if (s.fence_seq > best) best = s.fence_seq;
            st.statPage->fault_count++;
        }
        if (st.statPage->fault_count != 0u &&
            __builtin_expect((__atomic_load_n(&gA830DbgMask, __ATOMIC_RELAXED) & kA830DbgFault) != 0u, 0)) {
            a830LogActiveSlotsSnapshot("slot-fault-breaker");
        }
        const uint32_t curRead = __atomic_load_n(&st.submitRing->hdr.read_idx, __ATOMIC_ACQUIRE);
        __atomic_store_n(&st.retiredReadIdx, curRead, __ATOMIC_RELEASE);
        if (best != st.statPage->done_fence) {
            __atomic_store_n(&st.statPage->done_fence, best, __ATOMIC_RELEASE);
        }
        return;
    }
    const uint32_t eop = __atomic_load_n(&st.hwTs->eop_ts, __ATOMIC_ACQUIRE);
    while (k90InflightCount(gHwSlotLastHwTs[hwSlot], eop) < kMaxInflight) {
        A830SubmitSlot s{};
        A830SlotSurfaces surfs{};
        if (st.hasStashed) {
            s     = st.stashed;
            surfs = st.stashedSurfs;
        } else {
            if (!a830_ring_pop_ex(st.submitRing, &s, &surfs)) {
                break;
            }
            if (!a830_validate_submit_slot(&s, kK90BoVaStart, kK90BoVaEnd)) {
                st.statPage->fault_count++;
                continue;
            }
        }

        if ((blockedSid != 0u && slotSubmissionTouchesSid(s, surfs, blockedSid)) ||
            isCrossSlotHazard(s, surfs, slotIdx)) {
            st.stashed      = s;
            st.stashedSurfs = surfs;
            st.hasStashed   = true;
            deferred++;
            break;
        }

        if (!adreno8_gpu_coherent) {
            if (A830SurfCacheTracker *tr = __atomic_load_n(&st.surfTracker, __ATOMIC_ACQUIRE)) {
                tr->flushDirty(s.target_surface_id, s.wait_surface_id, nowNs());
            }
        }

        uint64_t iovas[2]  = { s.ib1_iova, s.ib2_iova };
        uint32_t dwords[2] = { s.ib1_dwords, s.ib2_dwords };
        const uint32_t ibCount = (s.ib2_dwords != 0u) ? 2u : 1u;
        const bool notifyIrq   = (s.flags & A830_SUBMIT_NOTIFY_IRQ) != 0u;

        uint32_t dbBit = 0u;
        const uint32_t hwTs = a830_k90_slot_publish_nodb(
            hwSlot, iovas, dwords, ibCount, notifyIrq, &dbBit);
        if (hwTs == 0u) {
            st.stashed      = s;
            st.stashedSurfs = surfs;
            st.hasStashed   = true;
            deferred++;
            break;
        }

        const uint32_t curReadIdx = __atomic_load_n(&st.submitRing->hdr.read_idx, __ATOMIC_ACQUIRE);
        st.hasStashed = false;
        gHwSlotLastHwTs[hwSlot] = hwTs;
        __atomic_store_n(&st.lastHwTs, hwTs, __ATOMIC_RELEASE);
        if (st.busySinceNs == 0ULL) {
            st.busySinceNs = nowNs();
        }
        InflightPair &rec = st.inflight[hwTs & 15u];
        rec.hwTs         = hwTs;
        rec.ringReadIdx  = curReadIdx;
        rec.fenceSeq     = s.fence_seq;
        rec.writeCount   = 0u;
        rec.readCount    = 0u;
        rec.waitAllReads = (s.flags & A830_SUBMIT_WAIT_ALL_READS) != 0u;
        if (surfs.write_count > 0u) {
            const uint32_t wn = (surfs.write_count <= A830_SLOT_MAX_WRITE_SURFS)
                                    ? surfs.write_count : A830_SLOT_MAX_WRITE_SURFS;
            for (uint32_t wi = 0u; wi < wn; ++wi) {
                if (surfs.write_sids[wi] != 0u) {
                    rec.writeSids[rec.writeCount++] = surfs.write_sids[wi];
                }
            }
        } else if (s.target_surface_id != 0ULL) {
            rec.writeSids[rec.writeCount++] = static_cast<uint32_t>(s.target_surface_id);
        }
        if (surfs.wait_count > 0u) {
            const uint32_t rn = (surfs.wait_count <= A830_SLOT_MAX_WAIT_SURFS)
                                    ? surfs.wait_count : A830_SLOT_MAX_WAIT_SURFS;
            for (uint32_t ri = 0u; ri < rn; ++ri) {
                if (surfs.wait_sids[ri] != 0u) {
                    rec.readSids[rec.readCount++] = surfs.wait_sids[ri];
                }
            }
        } else if ((s.flags & A830_SUBMIT_HAS_WAIT_SURFACE) != 0u && s.wait_surface_id != 0u) {
            rec.readSids[rec.readCount++] = s.wait_surface_id;
        }
        rec.active       = true;

        __atomic_store_n(&st.submitRing->hdr.hw_submitted_ts, hwTs, __ATOMIC_RELEASE);
        const bool slotMarkUbwc5  = (s.flags & A830_SUBMIT_UBWC5_WRITE) != 0u;
        const bool slotMarkLinear = (s.flags & A830_SUBMIT_LINEAR_WRITE) != 0u;
        const bool hasPerSurfMask = (surfs.write_ubwc5_mask != 0u || surfs.write_linear_mask != 0u);
        if (surfs.write_count > 0u) {
            const uint32_t wn = (surfs.write_count <= A830_SLOT_MAX_WRITE_SURFS)
                                    ? surfs.write_count : A830_SLOT_MAX_WRITE_SURFS;
            for (uint32_t wi = 0u; wi < wn; ++wi) {
                const uint32_t wsid = surfs.write_sids[wi];
                if (wsid == 0u) continue;
                const uint32_t bit = (1u << wi);
                const bool markUbwc5  = hasPerSurfMask ? ((surfs.write_ubwc5_mask & bit) != 0u) : slotMarkUbwc5;
                const bool markLinear = hasPerSurfMask ? ((surfs.write_linear_mask & bit) != 0u) : slotMarkLinear;
                gSurfaceFences.recordWrite(static_cast<uint64_t>(wsid), slotIdx, hwTs, s.fence_seq);
                a830_mark_surface_drawn(wsid, hwSlot, hwTs, markUbwc5, markLinear);
            }
        } else if (s.target_surface_id != 0ULL) {
            const uint32_t wsid = static_cast<uint32_t>(s.target_surface_id);
            gSurfaceFences.recordWrite(s.target_surface_id, slotIdx, hwTs, s.fence_seq);
            a830_mark_surface_drawn(wsid, hwSlot, hwTs, slotMarkUbwc5, slotMarkLinear);
        }
        if (s.fence_seq > st.pendingScheduledFence) {
            st.pendingScheduledFence = s.fence_seq;
        }
        doorbellMask |= dbBit;
        submitted++;
    }
}

static void a830_feeder_thread(void *, wait_result_t) {
    uint64_t lastActivityNs = nowNs();
    uint32_t rrCursor = 0u;
    bool sleeping = false;
    uint32_t freqCache = 0u;
    uint64_t lastFreqReadNs = 0ULL;
    uint64_t lastSpeedTickNs = 0ULL;
    uint64_t lastIdleTickNs = 0ULL;
    bool gpuIdleEntered = false;
    uint32_t pendingDcvsFence = 0u;
    uint64_t dcvsDrainStartNs = 0ULL;
    uint64_t aoCache = 0ULL;
    uint64_t lastAoReadNs = 0ULL;
    uint64_t dbgWindowStartNs = 0ULL;
    bool dbgWindowActive = false;

    for (;;) {
        const uint64_t curNs = nowNs();

        // 5s debug summary: gated by runtime hot-switch mask; default gA830DbgMask==0 skips entirely.
        if (__builtin_expect((__atomic_load_n(&gA830DbgMask, __ATOMIC_RELAXED) & (kA830DbgDcvs | kA830DbgFeeder)) != 0u, 0)) {
            if (dbgWindowStartNs == 0ULL) dbgWindowStartNs = curNs;
            if ((curNs - dbgWindowStartNs) >= 5000000000ULL) {
                if (dbgWindowActive) {
                    IOLog("a830: dbg stats(5s): dcvsDrain=%llu(max=%lluus,tot=%lluus,to=%llu) gateBlk=%llu sleeps=%llu wakes=%llu\n",
                          static_cast<unsigned long long>(gDbgDcvsDrainCalls),
                          static_cast<unsigned long long>(gDbgDcvsDrainMaxUs),
                          static_cast<unsigned long long>(gDbgDcvsDrainTotalUs),
                          static_cast<unsigned long long>(gDbgDcvsDrainTimeouts),
                          static_cast<unsigned long long>(gDbgDcvsGateBlocked),
                          static_cast<unsigned long long>(gDbgFeederSleeps),
                          static_cast<unsigned long long>(gDbgFeederWakes));
                }
                gDbgDcvsDrainCalls = 0ULL; gDbgDcvsDrainTotalUs = 0ULL; gDbgDcvsDrainMaxUs = 0ULL;
                gDbgDcvsDrainTimeouts = 0ULL; gDbgDcvsGateBlocked = 0ULL;
                gDbgFeederSleeps = 0ULL; gDbgFeederWakes = 0ULL;
                dbgWindowStartNs = curNs;
                dbgWindowActive = false;
            }
        } else if (dbgWindowStartNs != 0ULL) {
            dbgWindowStartNs = 0ULL;
            dbgWindowActive = false;
        }

        if (__atomic_exchange_n(&gDoorbellPending, 0u, __ATOMIC_ACQ_REL) != 0u) {
            lastActivityNs = curNs;
            if (sleeping) {
                sleeping = false;
                broadcastFeederState(A830_KMD_POLLING);
                if (__builtin_expect((__atomic_load_n(&gA830DbgMask, __ATOMIC_RELAXED) & kA830DbgFeeder) != 0u, 0)) {
                    gDbgFeederWakes++;
                    dbgWindowActive = true;
                }
            }
        }

        const bool anyActive = (__atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE) != 0ULL);
        const uint32_t kBlitState = __atomic_load_n(&gKernelBlitReq.state, __ATOMIC_ACQUIRE);
        const bool anyWork = anyActive || (kBlitState == kKernelBlitPending) ||
                             (kBlitState == kKernelBlitClaimed) || (kBlitState == kKernelBlitSubmitted) ||
                             (kBlitState == kKernelBlitAbandoned);

        bool holdDrainForDcvs = false;
        bool anyInflight = false;
        if (anyWork) {
            if (lastFreqReadNs == 0ULL || (curNs - lastFreqReadNs) >= 20000000ULL) { // refresh freq cache at 50 Hz (zero MMIO on hot path)
                uint32_t changes = 0u;
                annibale_gpu_speed(&freqCache, &changes);
                lastFreqReadNs = curNs;
            }
            const bool refreshAo = (curNs - lastAoReadNs >= 1000000ULL); // refresh AO counter at 1 kHz (avoid tight-loop MMIO)
            if (refreshAo) {
                aoCache = a830_k90_read_ao_ts();
                lastAoReadNs = curNs;
            }
            uint64_t rm = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE);
            while (rm != 0ULL) {
                const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(rm));
                rm &= (rm - 1ULL);
                if (__atomic_load_n(&gFeederSlots[i].active, __ATOMIC_ACQUIRE) != 0u) {
                    (void)retireFeederSlot(gFeederSlots[i], curNs, aoCache, freqCache, refreshAo);
                }
            }
            // Retire in-flight kernel A2D UBWC5->Linear decompress request.
            // For Abandoned (CPU caller timed out), ONLY the feeder unmaps surfIova once EOP
            // retires, clears targetSid (blockedSid) and returns state to Idle (never Done).
            const uint32_t kBlitRetireState = __atomic_load_n(&gKernelBlitReq.state, __ATOMIC_ACQUIRE);
            if ((kBlitRetireState == kKernelBlitSubmitted ||
                 (kBlitRetireState == kKernelBlitAbandoned && __atomic_load_n(&gKernelBlitReq.hwTs, __ATOMIC_ACQUIRE) != 0u)) &&
                gKernelBlitHwReady && gKernelBlitHw.timestamp_view != 0ULL) {
                const auto *hwTsPtr = reinterpret_cast<volatile A830HwTimestamps *>(gKernelBlitHw.timestamp_view);
                const uint32_t eop = __atomic_load_n(&hwTsPtr->eop_ts, __ATOMIC_ACQUIRE);
                const bool completed = !k90TsBefore(eop, gKernelBlitReq.hwTs) ||
                                       a830_k90_slot_is_failed(gKernelBlitHw.slot) ||
                                       !annibale_gpu_accepting();
                if (completed) {
                    if (kBlitRetireState == kKernelBlitAbandoned) {
                        const uint64_t iova = gKernelBlitReq.surfIova;
                        const uint64_t bytes = gKernelBlitReq.surfBytes;
                        gKernelBlitReq.surfIova = 0ULL;
                        gKernelBlitReq.surfBytes = 0ULL;
                        if (iova != 0ULL) {
                            (void)a830UnmapMemoryFromGpu(iova, bytes);
                        }
                        gKernelBlitReq.targetSid = 0u;
                        __atomic_store_n(&gKernelBlitReq.state, kKernelBlitIdle, __ATOMIC_RELEASE);
                    } else {
                        __atomic_store_n(&gKernelBlitReq.state, kKernelBlitDone, __ATOMIC_RELEASE);
                    }
                    thread_wakeup(reinterpret_cast<event_t>(&gKernelBlitDoneEvent));
                }
            }
            anyInflight = anyFeederInflight();
            // Phase 8 Zero-Stall Exact adreno8_governor DCVS:
            //   1. When NO frequency change is needed (e.g. steady 1100 MHz during swipes),
            //      annibale_gpu_speed_prepare() updates adreno8_speed_ticked + governor window
            //      and returns 0 in <2 us -> 0 ms stall AND prevents false idle downclocks!
            //   2. ONLY when an actual non-voluntary upscale is latched (drainFence != 0,
            //      once at gesture start), hold new submissions until the SINGLE in-flight
            //      frame finishes (up to 18 ms cap, > 7-9 ms AppLib frame time) and immediately
            //      apply the HFI 30 jump to 1100 MHz!
            // Single-owner wake from idle downclock / bus rest / RSCC sleep BEFORE submitting any IB:
            // eliminates the AB-BA race where a submission fired onto a resting bus (row 0 / CN0) or
            // concurrent adreno8_unit_sleep() caused EOP timestamps to stall without HFI fatal.
            if (gpuIdleEntered && anyFeederWorkPending() && !anyInflight) {
                AnnibaleGPULock();
                annibale_gpu_speed_tick_now();
                uint32_t changes = 0u;
                annibale_gpu_speed(&freqCache, &changes);
                AnnibaleGPUUnlock();
                lastFreqReadNs = curNs;
                lastSpeedTickNs = curNs;
                gpuIdleEntered = false;
            }
            const bool recentActivity = (curNs >= lastActivityNs && (curNs - lastActivityNs) < 250000000ULL);
            if (pendingDcvsFence != 0u) {
                const bool drained = !anyInflight && annibale_gpu_done_fast(pendingDcvsFence);
                if (drained) {
                    if (AnnibaleGPUTryLock()) {
                        annibale_gpu_speed_tick_now();
                        uint32_t changes = 0u;
                        annibale_gpu_speed(&freqCache, &changes);
                        AnnibaleGPUUnlock();
                        lastFreqReadNs = curNs;
                        lastSpeedTickNs = curNs;
                        pendingDcvsFence = 0u;
                        if (__builtin_expect((__atomic_load_n(&gA830DbgMask, __ATOMIC_RELAXED) & kA830DbgDcvs) != 0u, 0)) {
                            const uint64_t us = (curNs >= dcvsDrainStartNs) ? ((curNs - dcvsDrainStartNs) / 1000ULL) : 0ULL;
                            gDbgDcvsDrainTotalUs += us;
                            if (us > gDbgDcvsDrainMaxUs) gDbgDcvsDrainMaxUs = us;
                            gDbgDcvsDrainCalls++;
                            dbgWindowActive = true;
                        }
                        dcvsDrainStartNs = 0ULL;
                    } else if ((curNs - dcvsDrainStartNs) < 18000000ULL) {
                        holdDrainForDcvs = true;
                    } else {
                        pendingDcvsFence = 0u;
                        if (__builtin_expect((__atomic_load_n(&gA830DbgMask, __ATOMIC_RELAXED) & kA830DbgDcvs) != 0u, 0)) {
                            const uint64_t us = (curNs >= dcvsDrainStartNs) ? ((curNs - dcvsDrainStartNs) / 1000ULL) : 0ULL;
                            gDbgDcvsDrainTotalUs += us;
                            if (us > gDbgDcvsDrainMaxUs) gDbgDcvsDrainMaxUs = us;
                            gDbgDcvsDrainTimeouts++;
                            gDbgDcvsDrainCalls++;
                            dbgWindowActive = true;
                        }
                        dcvsDrainStartNs = 0ULL;
                        lastSpeedTickNs = curNs;
                    }
                } else if ((curNs - dcvsDrainStartNs) < 18000000ULL) {
                    holdDrainForDcvs = true;
                } else {
                    pendingDcvsFence = 0u;
                    if (__builtin_expect((__atomic_load_n(&gA830DbgMask, __ATOMIC_RELAXED) & kA830DbgDcvs) != 0u, 0)) {
                        const uint64_t us = (curNs >= dcvsDrainStartNs) ? ((curNs - dcvsDrainStartNs) / 1000ULL) : 0ULL;
                        gDbgDcvsDrainTotalUs += us;
                        if (us > gDbgDcvsDrainMaxUs) gDbgDcvsDrainMaxUs = us;
                        gDbgDcvsDrainTimeouts++;
                        gDbgDcvsDrainCalls++;
                        dbgWindowActive = true;
                    }
                    dcvsDrainStartNs = 0ULL;
                    lastSpeedTickNs = curNs;
                }
            } else if (recentActivity &&
                       (lastSpeedTickNs == 0ULL || (curNs - lastSpeedTickNs) >= 20000000ULL) &&
                       annibale_gpu_speed_needs_work()) {
                if (AnnibaleGPUTryLock()) {
                    if (!anyInflight) {
                        annibale_gpu_speed_tick_now();
                        uint32_t changes = 0u;
                        annibale_gpu_speed(&freqCache, &changes);
                        AnnibaleGPUUnlock();
                        lastFreqReadNs = curNs;
                        lastSpeedTickNs = curNs;
                    } else {
                        const uint32_t drainFence = annibale_gpu_speed_prepare();
                        uint32_t changes = 0u;
                        annibale_gpu_speed(&freqCache, &changes);
                        AnnibaleGPUUnlock();
                        lastFreqReadNs = curNs;
                        if (drainFence != 0u) {
                            pendingDcvsFence = drainFence;
                            dcvsDrainStartNs = curNs;
                            holdDrainForDcvs = true;
                        } else {
                            lastSpeedTickNs = curNs;
                        }
                    }
                }
            }
        }

        uint32_t doorbellMask = 0u;
        uint32_t submitted    = 0u;
        uint32_t deferred     = 0u;

        const uint32_t kBlitStateNow = __atomic_load_n(&gKernelBlitReq.state, __ATOMIC_ACQUIRE);
        const bool kernelBlitActive = (kBlitStateNow == kKernelBlitPending ||
                                       kBlitStateNow == kKernelBlitClaimed ||
                                       kBlitStateNow == kKernelBlitSubmitted ||
                                       kBlitStateNow == kKernelBlitAbandoned ||
                                       kBlitStateNow == kKernelBlitDone);
        const uint32_t blockedSid = kernelBlitActive ? gKernelBlitReq.targetSid : 0u;

        if (anyWork && holdDrainForDcvs) {
            if (__builtin_expect((__atomic_load_n(&gA830DbgMask, __ATOMIC_RELAXED) & kA830DbgDcvs) != 0u, 0)) {
                gDbgDcvsGateBlocked++;
                dbgWindowActive = true;
            }
        }
        if (anyWork && !holdDrainForDcvs) {
            // Per-SID precision kernel A2D UBWC5->Linear decompress:
            // Only wait for in-flight work touching `blockedSid` (never pause unrelated RB0/RB1
            // frames such as 120Hz backboardd compositing while another process locks an IOSurface).
            if (kBlitStateNow == kKernelBlitPending && gKernelBlitHwReady) {
                const auto *kbTsPtr = reinterpret_cast<volatile A830HwTimestamps *>(gKernelBlitHw.timestamp_view);
                const uint32_t kbEop = kbTsPtr ? __atomic_load_n(&kbTsPtr->eop_ts, __ATOMIC_ACQUIRE) : 0u;
                const bool kbSlotReady = (kbTsPtr != nullptr) &&
                    (k90InflightCount(gHwSlotLastHwTs[gKernelBlitHw.slot], kbEop) < kMaxInflight);
                if (!kbSlotReady || isSurfaceInflightOnAnySlot(blockedSid)) {
                    deferred++;
                } else {
                    uint32_t expectedPending = kKernelBlitPending;
                    if (!__atomic_compare_exchange_n(&gKernelBlitReq.state, &expectedPending,
                                                     kKernelBlitClaimed, false,
                                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                        // Caller cancelled Pending -> Idle concurrently; never publish it.
                        deferred++;
                    } else {
                        const uint64_t iova = gKernelBlitReq.ibIova;
                        const uint32_t dwords = gKernelBlitReq.ibDwords;
                        uint32_t dbBit = 0u;
                        const uint32_t hwTs = a830_k90_slot_publish_nodb(
                            gKernelBlitHw.slot, &iova, &dwords, 1u, /*notify_irq=*/true, &dbBit);
                        if (hwTs != 0u) {
                            gHwSlotLastHwTs[gKernelBlitHw.slot] = hwTs;
                            __atomic_store_n(&gKernelBlitReq.hwTs, hwTs, __ATOMIC_RELEASE);
                            uint32_t expectedClaimed = kKernelBlitClaimed;
                            // If caller already marked Abandoned, keep Abandoned for EOP cleanup.
                            (void)__atomic_compare_exchange_n(&gKernelBlitReq.state, &expectedClaimed,
                                                              kKernelBlitSubmitted, false,
                                                              __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
                            doorbellMask |= dbBit;
                            submitted++;
                        } else {
                            // Not queued to HWSCHED: return claim to Pending for retry, unless caller
                            // already abandoned it (then unmap immediately since GPU never saw it).
                            uint32_t expectedClaimed = kKernelBlitClaimed;
                            if (!__atomic_compare_exchange_n(&gKernelBlitReq.state, &expectedClaimed,
                                                             kKernelBlitPending, false,
                                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                                if (expectedClaimed == kKernelBlitAbandoned) {
                                    const uint64_t io = gKernelBlitReq.surfIova;
                                    const uint64_t bytes = gKernelBlitReq.surfBytes;
                                    if (io != 0ULL) {
                                        (void)a830UnmapMemoryFromGpu(io, bytes);
                                    }
                                    gKernelBlitReq.surfIova = 0ULL;
                                    gKernelBlitReq.surfBytes = 0ULL;
                                    gKernelBlitReq.targetSid = 0u;
                                    __atomic_store_n(&gKernelBlitReq.state, kKernelBlitIdle, __ATOMIC_RELEASE);
                                    thread_wakeup(reinterpret_cast<event_t>(&gKernelBlitDoneEvent));
                                }
                            }
                            deferred++;
                        }
                    }
                }
            } else if (kBlitStateNow == kKernelBlitSubmitted) {
                deferred++;
            }

            // Strict priority: compositor (RB0) virtual slots drained first (unrelated SIDs never stall!)
            const uint64_t drainMask = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE);
            uint64_t compMask = drainMask;
            while (compMask != 0ULL) {
                const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(compMask));
                compMask &= (compMask - 1ULL);
                if (__atomic_load_n(&gFeederSlots[i].active, __ATOMIC_ACQUIRE) != 0u &&
                    gFeederSlots[i].isCompositor) {
                    drainFeederSlot(i, doorbellMask, submitted, deferred, blockedSid);
                }
            }
            // Round-robin all non-compositor (RB1) virtual slots (exact (rrCursor+step)%64 order)
            const uint32_t rrPos = rrCursor & (kMaxFeederSlots - 1u);
            uint64_t rrFirst = drainMask & (~0ULL << rrPos);
            uint64_t rrSecond = (rrPos == 0u) ? 0ULL : (drainMask & ((1ULL << rrPos) - 1ULL));
            for (int pass = 0; pass < 2; ++pass) {
                uint64_t rb = (pass == 0) ? rrFirst : rrSecond;
                while (rb != 0ULL) {
                    const uint32_t idx = static_cast<uint32_t>(__builtin_ctzll(rb));
                    rb &= (rb - 1ULL);
                    if (__atomic_load_n(&gFeederSlots[idx].active, __ATOMIC_ACQUIRE) != 0u &&
                        !gFeederSlots[idx].isCompositor) {
                        drainFeederSlot(idx, doorbellMask, submitted, deferred, blockedSid);
                    }
                }
            }
            rrCursor = (rrCursor + 1u) % kMaxFeederSlots;
        }

        if (doorbellMask != 0u) {
            // Single coalesced GMU doorbell MMIO write for the entire drain pass!
            a830_k90_ring_doorbell(doorbellMask);
            uint64_t dm = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE);
            while (dm != 0ULL) {
                const uint32_t i = static_cast<uint32_t>(__builtin_ctzll(dm));
                dm &= (dm - 1ULL);
                FeederSlot &st = gFeederSlots[i];
                if (__atomic_load_n(&st.active, __ATOMIC_ACQUIRE) != 0u &&
                    st.statPage && st.pendingScheduledFence > st.statPage->scheduled_fence) {
                    __atomic_store_n(&st.statPage->scheduled_fence, st.pendingScheduledFence, __ATOMIC_RELEASE);
                }
            }
            lastActivityNs = curNs;
            if (sleeping) {
                sleeping = false;
                broadcastFeederState(A830_KMD_POLLING);
                if (__builtin_expect((__atomic_load_n(&gA830DbgMask, __ATOMIC_RELAXED) & kA830DbgFeeder) != 0u, 0)) {
                    gDbgFeederWakes++;
                    dbgWindowActive = true;
                }
            }
            continue;
        }

        if (anyWork && (deferred != 0u || anyInflight ||
                        (curNs >= lastActivityNs && (curNs - lastActivityNs) < gAdaptivePollNs))) {
            // Inside active zero-syscall window or while GPU fences are still retiring:
            // ultra-low-latency yield (~sub-microsecond pickup & retirement, never 50ms sleep!)
            __asm__ volatile("yield" ::: "memory");
            continue;
        }

        // Dekker handshake: publish SLEEPING -> full barrier -> re-check rings before blocking
        if (!sleeping) {
            broadcastFeederState(A830_KMD_SLEEPING);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (anyFeederWorkPending()) {
                broadcastFeederState(A830_KMD_POLLING);
                lastActivityNs = curNs;
                continue;
            }
            sleeping = true;
            if (__builtin_expect((__atomic_load_n(&gA830DbgMask, __ATOMIC_RELAXED) & kA830DbgFeeder) != 0u, 0)) {
                gDbgFeederSleeps++;
                dbgWindowActive = true;
            }
        }

        // Single-owner idle downclock / bus rest / RSCC sleep on a830_feeder_thread:
        // runs ONLY when zero submissions are pending or in-flight (zero race with ring_doorbell!).
        if ((curNs - lastIdleTickNs) >= 100000000ULL && !anyInflight &&
            !anyFeederWorkPending() && annibale_gpu_accepting()) {
            if (AnnibaleGPUTryLock()) {
                annibale_gpu_speed_idle();
                uint32_t changes = 0u;
                annibale_gpu_speed(&freqCache, &changes);
                AnnibaleGPUUnlock();
                lastFreqReadNs = curNs;
                lastIdleTickNs = curNs;
                gpuIdleEntered = true;
            }
        }

        uint64_t deadline = 0ULL;
        clock_interval_to_deadline(50u, kMillisecondScale, &deadline);
        if (assert_wait_deadline(reinterpret_cast<event_t>(&gDoorbellEvent),
                                 THREAD_UNINT, deadline) == THREAD_WAITING) {
            if (anyFeederWorkPending()) {
                thread_wakeup(reinterpret_cast<event_t>(&gDoorbellEvent));
            }
            thread_block(THREAD_CONTINUE_NULL);
        }
    }
}

// =========================================================================
// Static DPU UBWC 5.0 Sidecar & Direct Flip Helper (`a830_ubwc5=1`)
// =========================================================================
struct K90DpuMmio {
    vm_offset_t mdssBase = 0;

    bool ensureMapped() {
        if (mdssBase != 0) return true;
        mdssBase = ml_io_map(a830::scanout::kMdssPhysBase, 0x94000u);
        return mdssBase != 0;
    }
    inline uint32_t read32(a830::hw::MmioRegion, uint32_t off) const {
        return *reinterpret_cast<volatile uint32_t *>(mdssBase + off);
    }
    inline void write32(a830::hw::MmioRegion, uint32_t off, uint32_t v) const {
        *reinterpret_cast<volatile uint32_t *>(mdssBase + off) = v;
    }
    inline void write64(a830::hw::MmioRegion, uint32_t off, uint64_t v) const {
        *reinterpret_cast<volatile uint64_t *>(mdssBase + off) = v;
    }
    inline void barrier() const { __asm__ volatile("dsb sy" ::: "memory"); }
    inline void delayUs(uint32_t us) const { delay(us); }
};

static K90DpuMmio                                 gDpuMmio;
static a830::scanout::ScanoutUbwc5SidecarTable    gUbwc5Sidecar;
static bool                                       gServiceStarted = false;

// Presenter-thread-owned DPU 12.0 UBWC 5.0 pipe state (serialized by MiniIOMobileFramebuffer fLock).
// Avoids rewriting non-double-buffered SSPP_UBWC_STATIC_CTRL / SSPP_FETCH_CONFIG or all 70 pipe
// registers mid-scanout on every 120 Hz flip or UBWC5<->Linear transition.
struct DpuUbwc5PipeState {
    bool     staticProgrammed = false;
    bool     staticIs10Bit    = false;
    bool     pipeActive       = false;
    bool     bootMdssSaved    = false;
    uint32_t bootMdssStatic   = 0u;
    uint32_t bootMdssCtrl2    = 0u;
    uint32_t bootMdssPred     = 0u;
    uint32_t width            = 0u;
    uint32_t height           = 0u;
    uint32_t pixelStride      = 0u;
    uint32_t metaStride       = 0u;
    uint32_t srcFormat        = 0u;
    uint32_t op0              = 0u;
    uint32_t op1              = 0u;
    uint64_t totalFlips       = 0ULL;
    uint64_t fastFlips        = 0ULL;
    uint64_t leaveCount       = 0ULL;
};
static DpuUbwc5PipeState                          gDpuUbwc5PipeState;

static void a830_sidecar_set_active_ubwc5(uint32_t sid, bool active) {
    if (sid == 0u || !gUbwc5SidecarLock) return;
    const IOInterruptState st = IOSimpleLockLockDisableInterrupt(gUbwc5SidecarLock);
    (void)gUbwc5Sidecar.setSurfaceUbwc5Active(sid, active);
    IOSimpleLockUnlockEnableInterrupt(gUbwc5SidecarLock, st);
}

static void a830_sidecar_activate_panel_ubwc5(MiniIOSurface *surf) {
    if (!surf || surf->sid == 0u || !gUbwc5SidecarLock) return;
    if (surf->info.width != a830::scanout::kK90LogicalW ||
        surf->info.height != a830::scanout::kK90LogicalH ||
        surf->ubwc5PixelOffset == 0u) {
        return;
    }
    {
        const IOInterruptState st = IOSimpleLockLockDisableInterrupt(gUbwc5SidecarLock);
        const bool updated = gUbwc5Sidecar.setSurfaceUbwc5Active(surf->sid, true);
        IOSimpleLockUnlockEnableInterrupt(gUbwc5SidecarLock, st);
        if (updated) return;
    }
    uint64_t boBytes = surf->info.allocSize;
    if (surf->memory) {
        const uint64_t cap = surf->memory->getCapacity();
        if (cap > PAGE_SIZE && (cap - PAGE_SIZE) > boBytes) {
            boBytes = cap - PAGE_SIZE;
        }
    }
    A830BindUbwc5Req req{};
    req.iosurface_id = surf->sid;
    req.width        = surf->info.width;
    req.height       = surf->info.height;
    req.pixel_offset = surf->ubwc5PixelOffset;
    req.pixel_stride = surf->ubwc5PixelStride;
    req.meta_stride  = surf->ubwc5MetaStride;
    req.format       = surf->ubwc5Format;
    const auto prep = a830::scanout::ScanoutUbwc5SidecarTable::prepareBind(
        req, boBytes, a830::scanout::kDpuIovaBase,
        0x000237FFu, 0x80000000u, 0x80000000u, true);
    if (prep.ok()) {
        const IOInterruptState st = IOSimpleLockLockDisableInterrupt(gUbwc5SidecarLock);
        (void)gUbwc5Sidecar.commitPreparedBind(prep);
        IOSimpleLockUnlockEnableInterrupt(gUbwc5SidecarLock, st);
    }
}

static void a830FillImportSurfaceLayout(MiniIOSurface *s, A830ImportIOSurfaceReply *out) {
    if (!out) return;
    out->layout_modifier   = A830_MOD_LINEAR;
    out->ubwc_pixel_offset = 0u;
    out->ubwc_pixel_stride = 0u;
    out->ubwc_meta_stride  = 0u;
    if (!s) return;
    const uint32_t layoutKind =
        static_cast<uint32_t>(__atomic_load_n(&s->ubwc5Layout, __ATOMIC_ACQUIRE)) & A830_MOD_MASK;
    const uint32_t capBits = (s->ubwc5Eligible != 0u) ? A830_MOD_CAP_UBWC5 : 0u;
    out->layout_modifier   = layoutKind | capBits;
    if (layoutKind == A830_MOD_UBWC5 && s->ubwc5PixelOffset != 0u) {
        out->ubwc_pixel_offset = s->ubwc5PixelOffset;
        out->ubwc_pixel_stride = s->ubwc5PixelStride;
        out->ubwc_meta_stride  = s->ubwc5MetaStride;
    }
}

static bool a830TaskHasCompositorEntitlement(task_t owningTask) {
    if (owningTask == TASK_NULL) return false;
    // Display render-server entitlements only (NOT general camera/app graphics-priority)
    static const char * const kCompositorEnts[] = {
        "com.apple.QuartzCore.secure-mode",
        "com.apple.QuartzCore.displayable-surfaces",
    };
    for (size_t i = 0; i < sizeof(kCompositorEnts) / sizeof(kCompositorEnts[0]); ++i) {
        OSObject *ent = IOUserClient::copyClientEntitlement(owningTask, kCompositorEnts[i]);
        const bool ok = (ent == kOSBooleanTrue);
        OSSafeReleaseNULL(ent);
        if (ok) return true;
    }
    return false;
}

} // namespace

// =========================================================================
// Thin IOService & IOUserClient Shell (`A830DirectService`)
// =========================================================================
class A830DirectService : public IOService {
    OSDeclareDefaultStructors(A830DirectService)
public:
    virtual bool start(IOService *provider) override;
};

struct A830ClientContext {
    bool                       inUse         = false;
    uint32_t                   handle        = 0u;
    uint32_t                   feederSlot    = 0u;
    a830_k90_slot_hw           hw{};
    IOBufferMemoryDescriptor  *ringMem       = nullptr;
    IOMemoryDescriptor        *hwTsMem       = nullptr;
    IOBufferMemoryDescriptor  *statMem       = nullptr;
};

struct A830ClientBo {
    bool                       inUse;
    uint32_t                   flags;
    uint32_t                   importRefs;
    uint64_t                   handle;
    uint64_t                   iova;
    uint64_t                   bytes;
    IOMemoryDescriptor        *memory;
    MiniIOSurface             *surface;
};

struct A830DeferredBo {
    uint64_t            iova;
    uint64_t            bytes;
    IOMemoryDescriptor *memory;
    MiniIOSurface      *surface;
    uint32_t            drawnFence;
    uint64_t            slotMask;
    uint32_t            slotGen[kMaxFeederSlots];
    uint32_t            needReadIdx[kMaxFeederSlots];
    uint32_t            needHwTs[kMaxFeederSlots];
};

struct A830Garbage {
    IOMemoryDescriptor *memory[kMaxGarbage];
    MiniIOSurface      *surface[kMaxGarbage];
    uint32_t            memoryCount;
    uint32_t            surfaceCount;
};

static inline void a830GarbagePush(A830Garbage &g, IOMemoryDescriptor *mem, MiniIOSurface *surf) {
    if (mem) {
        if (g.memoryCount < kMaxGarbage) {
            g.memory[g.memoryCount++] = mem;
        } else {
            mem->release();
        }
    }
    if (surf) {
        if (g.surfaceCount < kMaxGarbage) {
            g.surface[g.surfaceCount++] = surf;
        } else {
            MiniIOSurfaceDrop(surf);
        }
    }
}

static inline void a830GarbageFlush(A830Garbage &g) {
    for (uint32_t i = 0; i < g.memoryCount; ++i) {
        g.memory[i]->release();
    }
    g.memoryCount = 0u;
    for (uint32_t i = 0; i < g.surfaceCount; ++i) {
        MiniIOSurfaceDrop(g.surface[i]);
    }
    g.surfaceCount = 0u;
}

static bool a830SnapshotBusySlots(MiniIOSurface *surf, A830DeferredBo &d) {
    d.drawnFence = 0u;
    d.slotMask   = 0u;
    uint64_t sm = __atomic_load_n(&gActiveSlotMask, __ATOMIC_ACQUIRE);
    while (sm != 0ULL) {
        const uint32_t s = static_cast<uint32_t>(__builtin_ctzll(sm));
        sm &= (sm - 1ULL);
        if (__atomic_load_n(&gFeederSlots[s].active, __ATOMIC_ACQUIRE) == 0u) continue;
        A830SubmitRing *ring = gFeederSlots[s].submitRing;
        volatile A830HwTimestamps *hwTs = gFeederSlots[s].hwTs;
        if (!ring || !hwTs) continue;
        const uint32_t gen    = __atomic_load_n(&gFeederSlots[s].generation, __ATOMIC_ACQUIRE);
        const uint32_t wIdx   = __atomic_load_n(&ring->hdr.write_idx, __ATOMIC_ACQUIRE);
        const uint32_t retIdx = __atomic_load_n(&gFeederSlots[s].retiredReadIdx, __ATOMIC_ACQUIRE);
        const uint32_t lastTs = __atomic_load_n(&gFeederSlots[s].lastHwTs, __ATOMIC_ACQUIRE);
        const uint32_t eop    = __atomic_load_n(&hwTs->eop_ts, __ATOMIC_ACQUIRE);
        const bool ringBusy   = (static_cast<int32_t>(wIdx - retIdx) > 0);
        const bool hwBusy     = (lastTs != 0u && k90TsBefore(eop, lastTs));
        if (ringBusy || hwBusy) {
            d.slotMask      |= (1ULL << s);
            d.slotGen[s]     = gen;
            d.needReadIdx[s] = wIdx;
            d.needHwTs[s]    = lastTs;
        }
    }
    if (surf != nullptr) {
        const uint32_t drawn = __atomic_load_n(&surf->drawn, __ATOMIC_ACQUIRE);
        if (drawn != 0u && !annibale_gpu_done_fast(drawn)) {
            d.drawnFence = drawn;
        }
    }
    return (d.slotMask != 0ULL || d.drawnFence != 0u);
}

static bool a830DeferredBoRetired(A830DeferredBo &d) {
    if (d.drawnFence != 0u) {
        if (!annibale_gpu_done_fast(d.drawnFence)) {
            return false;
        }
        d.drawnFence = 0u;
    }
    uint64_t mask = d.slotMask;
    while (mask != 0ULL) {
        const uint32_t s = static_cast<uint32_t>(__builtin_ctzll(mask));
        mask &= ~(1ULL << s);
        if (__atomic_load_n(&gFeederSlots[s].active, __ATOMIC_ACQUIRE) == 0u ||
            __atomic_load_n(&gFeederSlots[s].generation, __ATOMIC_ACQUIRE) != d.slotGen[s]) {
            d.slotMask &= ~(1ULL << s);
            continue;
        }
        const uint32_t retIdx = __atomic_load_n(&gFeederSlots[s].retiredReadIdx, __ATOMIC_ACQUIRE);
        volatile A830HwTimestamps *hwTs = gFeederSlots[s].hwTs;
        const uint32_t eop = hwTs ? __atomic_load_n(&hwTs->eop_ts, __ATOMIC_ACQUIRE) : 0u;
        const bool ringDone = (static_cast<int32_t>(retIdx - d.needReadIdx[s]) >= 0);
        const bool hwDone   = (d.needHwTs[s] == 0u || !k90TsBefore(eop, d.needHwTs[s]));
        if (ringDone && hwDone) {
            d.slotMask &= ~(1ULL << s);
        } else {
            return false;
        }
    }
    return true;
}

class A830DirectUserClient : public IOUserClient {
    OSDeclareDefaultStructors(A830DirectUserClient)
private:
    task_t                     fTask         = TASK_NULL;
    pid_t                      fPid          = 0;
    uint32_t                   fNextCtxId    = 1u;
    uint64_t                   fNextBoHandle = 1ULL;
    A830ClientContext          fContexts[kMaxClientContexts]{};
    A830ClientBo              *fBos          = nullptr;
    uint16_t                  *fBoIdxMem     = nullptr; // [kMaxClientBos + 16384], cold-allocated in start()
    uint16_t                  *fBoFreeStack  = nullptr; // fBoIdxMem[0 .. kMaxClientBos)
    uint16_t                  *fBoHandleHash = nullptr; // fBoIdxMem[kMaxClientBos .. +8192) O(1) handle -> slot
    uint16_t                  *fBoSurfHash   = nullptr; // fBoIdxMem[kMaxClientBos+8192 .. +8192) (sid,bytes) -> slot
    uint16_t                   fBoFreeTop    = 0u;
    A830DeferredBo            *fLeft         = nullptr;
    uint32_t                   fLeftCount    = 0u;
    uint32_t                   fDeferredCursor = 0u;
    A830SurfCacheTracker      *fSurfTracker  = nullptr;

    IOReturn handleQueryCaps(IOExternalMethodArguments *args);
    IOReturn handleCreateContext(IOExternalMethodArguments *args);
    IOReturn handleDestroyContext(IOExternalMethodArguments *args);
    IOReturn handleBoAlloc(IOExternalMethodArguments *args);
    IOReturn handleBoFree(IOExternalMethodArguments *args);
    IOReturn handleImportIOSurface(IOExternalMethodArguments *args);
    IOReturn handleImportUserptr(IOExternalMethodArguments *args);
    IOReturn handleBindUbwc5(IOExternalMethodArguments *args);
    IOReturn handleRingDoorbell(IOExternalMethodArguments *args);

    static constexpr uint16_t kBoHashEmpty = 0xFFFFu;

    void initBoIndexes();
    static inline uint32_t boHandleBucket(uint64_t handle) {
        return static_cast<uint32_t>((handle * 0x9E3779B97F4A7C15ULL) >> 51u) & 8191u;
    }
    static inline uint32_t boSurfBucket(uint32_t sid, uint64_t bytes) {
        // Cluster purely by (sid, bytes) so RO/RW flag variants live in one contiguous probe chain.
        const uint64_t key = (static_cast<uint64_t>(sid) * 0x9E3779B97F4A7C15ULL) ^
                             (bytes * 0xBF58476D1CE4E5B9ULL);
        return static_cast<uint32_t>((key >> 51u)) & 8191u;
    }
    uint32_t allocBoSlotLocked() {
        if (fBoFreeTop == 0u) return kMaxClientBos;
        return static_cast<uint32_t>(fBoFreeStack[--fBoFreeTop]);
    }
    void returnBoSlotLocked(uint32_t idx) {
        fBoFreeStack[fBoFreeTop++] = static_cast<uint16_t>(idx);
    }
    void publishBoLocked(uint32_t idx) {
        uint32_t h = boHandleBucket(fBos[idx].handle);
        while (fBoHandleHash[h] != kBoHashEmpty) h = (h + 1u) & 8191u;
        fBoHandleHash[h] = static_cast<uint16_t>(idx);
        if (fBos[idx].surface != nullptr && fBos[idx].surface->sid != 0u) {
            const uint32_t sid = fBos[idx].surface->sid;
            h = boSurfBucket(sid, fBos[idx].bytes);
            while (fBoSurfHash[h] != kBoHashEmpty) h = (h + 1u) & 8191u;
            fBoSurfHash[h] = static_cast<uint16_t>(idx);
        }
    }
    void removeFromHashLocked(uint16_t *tab, uint32_t bucket, uint16_t idx) {
        uint32_t pos = bucket;
        while (tab[pos] != idx) pos = (pos + 1u) & 8191u;
        for (;;) {
            tab[pos] = kBoHashEmpty;
            uint32_t j = (pos + 1u) & 8191u;
            bool moved = false;
            while (tab[j] != kBoHashEmpty) {
                const uint16_t cand = tab[j];
                uint32_t home;
                if (tab == fBoHandleHash) {
                    home = boHandleBucket(fBos[cand].handle);
                } else {
                    home = boSurfBucket(fBos[cand].surface->sid, fBos[cand].bytes);
                }
                if (((pos - home) & 8191u) <= ((j - home) & 8191u)) {
                    tab[pos] = cand;
                    pos = j;
                    moved = true;
                    break;
                }
                j = (j + 1u) & 8191u;
            }
            if (!moved) break;
        }
    }
    uint32_t findBoByHandleLocked(uint64_t handle) const {
        uint32_t h = boHandleBucket(handle);
        while (true) {
            const uint16_t slot = fBoHandleHash[h];
            if (slot == kBoHashEmpty) return kMaxClientBos;
            if (fBos[slot].handle == handle) return static_cast<uint32_t>(slot);
            h = (h + 1u) & 8191u;
        }
    }

    void destroyContextLocked(uint32_t idx);
    void reapDeferredBosLocked(A830Garbage &garbage, uint32_t budget);
    void freeBoLocked(uint32_t idx, A830Garbage &garbage);
    bool mapMemoryIntoGpuLocked(IOMemoryDescriptor *memory,
                                uint64_t offset,
                                uint64_t size,
                                bool readOnly,
                                uint64_t *outIova);

public:
    virtual bool initWithTask(task_t owningTask,
                              void *securityID,
                              UInt32 type,
                              OSDictionary *properties) override;
    virtual bool start(IOService *provider) override;
    virtual IOReturn clientClose(void) override;
    virtual void free(void) override;
    virtual IOReturn clientMemoryForType(UInt32 type,
                                         IOOptionBits *options,
                                         IOMemoryDescriptor **memory) override;
    virtual IOReturn externalMethod(uint32_t selector,
                                    IOExternalMethodArguments *args,
                                    IOExternalMethodDispatch *dispatch,
                                    OSObject *target,
                                    void *reference) override;
};

OSDefineMetaClassAndStructors(A830DirectService, IOService)
OSDefineMetaClassAndStructors(A830DirectUserClient, IOUserClient)

bool A830DirectService::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    setName("A830DirectService");
    setProperty("IOUserClientClass", "A830DirectUserClient");
    setProperty("A830ChipID", static_cast<uint64_t>(A830_CHIP_ID_A830V2), 32);
    setProperty("A830AbiVersion", static_cast<uint64_t>(A830_ABI_VERSION), 32);
    registerService();
    return true;
}

bool A830DirectUserClient::initWithTask(task_t owningTask,
                                        void *securityID,
                                        UInt32 type,
                                        OSDictionary *properties) {
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) {
        return false;
    }
    fTask = owningTask;
    fPid  = proc_selfpid();
    return true;
}

bool A830DirectUserClient::start(IOService *provider) {
    if (!IOUserClient::start(provider)) return false;
    fBos = IONewZero(A830ClientBo, kMaxClientBos);
    fLeft = IONewZero(A830DeferredBo, kMaxDeferredBos);
    fSurfTracker = IONewZero(A830SurfCacheTracker, 1);
    if (!fBos || !fLeft || !fSurfTracker) return false;
    fSurfTracker->entries = IONewZero(A830TrackedSurf, kMaxTrackedSurfaces);
    fSurfTracker->lock = IOLockAlloc();
    fBoIdxMem = IONew(uint16_t, kMaxClientBos + 16384u);
    if (!fSurfTracker->entries || !fSurfTracker->lock || !fBoIdxMem) {
        return false;
    }
    fBoFreeStack  = fBoIdxMem;
    fBoHandleHash = fBoIdxMem + kMaxClientBos;
    fBoSurfHash   = fBoIdxMem + kMaxClientBos + 8192u;
    fSurfTracker->reset();
    initBoIndexes();
    return true;
}

void A830DirectUserClient::initBoIndexes() {
    fBoFreeTop = static_cast<uint16_t>(kMaxClientBos);
    for (uint32_t i = 0; i < kMaxClientBos; ++i) {
        fBoFreeStack[i] = static_cast<uint16_t>(kMaxClientBos - 1u - i); // pop yields 0,1,2,...
    }
    for (uint32_t i = 0; i < 8192u; ++i) {
        fBoHandleHash[i] = kBoHashEmpty;
        fBoSurfHash[i]   = kBoHashEmpty;
    }
}

void A830DirectUserClient::destroyContextLocked(uint32_t idx) {
    if (idx >= kMaxClientContexts || !fContexts[idx].inUse) return;
    A830ClientContext &ctx = fContexts[idx];
    const uint32_t fs = ctx.feederSlot;

    // Wait briefly for queued ring entries and in-flight submissions on this slot to reach EOP
    if (fs < kMaxFeederSlots && gFeederSlots[fs].hwTs) {
        for (uint32_t tries = 0; tries < 200u; ++tries) {
            const uint32_t target = __atomic_load_n(&gFeederSlots[fs].lastHwTs, __ATOMIC_ACQUIRE);
            const uint32_t eop    = __atomic_load_n(&gFeederSlots[fs].hwTs->eop_ts, __ATOMIC_ACQUIRE);
            const uint32_t wIdx   = gFeederSlots[fs].submitRing
                ? __atomic_load_n(&gFeederSlots[fs].submitRing->hdr.write_idx, __ATOMIC_ACQUIRE) : 0u;
            const uint32_t retIdx = __atomic_load_n(&gFeederSlots[fs].retiredReadIdx, __ATOMIC_ACQUIRE);
            if ((target == 0u || !k90TsBefore(eop, target)) &&
                static_cast<int32_t>(retIdx - wIdx) >= 0) {
                break;
            }
            delay(500u);
        }
        __atomic_store_n(&gFeederSlots[fs].active, 0u, __ATOMIC_RELEASE);
        __atomic_fetch_and(&gActiveSlotMask, ~(1ULL << fs), __ATOMIC_RELEASE);
        __atomic_store_n(&gFeederSlots[fs].surfTracker, nullptr, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        // Wait for any lock-free readers (a830_surface_wait_pending) and one feeder yield cycle
        for (uint32_t rtry = 0u; rtry < 200u && __atomic_load_n(&gFeederSlots[fs].readers, __ATOMIC_ACQUIRE) != 0u; ++rtry) {
            delay(50u);
        }
        delay(200u);
        if (fSurfTracker && fSurfTracker->lock) {
            // Barrier against any in-flight flushDirty() (including unlocked clean batches) on the feeder thread
            fSurfTracker->waitFlushersDrained();
            IOLockLock(fSurfTracker->lock);
            IOLockUnlock(fSurfTracker->lock);
        }
        gFeederSlots[fs].submitRing = nullptr;
        gFeederSlots[fs].hwTs       = nullptr;
        gFeederSlots[fs].statPage   = nullptr;
        gFeederSlots[fs].hasStashed = false;
    }

    if (ctx.hw.slot < kMaxHwSlots && gHwSlotRefCount[ctx.hw.slot] > 0u) {
        gHwSlotRefCount[ctx.hw.slot]--;
        if (gHwSlotRefCount[ctx.hw.slot] == 0u) {
            if (ctx.hw.slot == 0u) gRb0OwnerPid = 0;
            AnnibaleGPULock();
            a830_k90_slot_release(ctx.hw.slot);
            AnnibaleGPUUnlock();
        }
    }
    OSSafeReleaseNULL(ctx.ringMem);
    OSSafeReleaseNULL(ctx.hwTsMem);
    OSSafeReleaseNULL(ctx.statMem);
    ctx = A830ClientContext{};
}

void A830DirectUserClient::reapDeferredBosLocked(A830Garbage &garbage, uint32_t budget) {
    if (!fLeft || fLeftCount == 0u) return;
    // budget == 0 keeps legacy meaning: drain budget limited only by garbage capacity (free() path).
    const uint32_t maxReap = (budget != 0u) ? budget : kMaxDeferredBos;
    const uint32_t maxCheck = (budget == 0u || budget == kMaxGarbage) ? fLeftCount : 32u;
    uint32_t reaped = 0u;
    uint32_t checked = 0u;
    uint32_t pos = fDeferredCursor % fLeftCount;
    while (checked < maxCheck && reaped < maxReap && fLeftCount != 0u) {
        if (garbage.memoryCount >= kMaxGarbage || garbage.surfaceCount >= kMaxGarbage) {
            break;
        }
        A830DeferredBo &d = fLeft[pos];
        ++checked;
        bool retiredOk = a830DeferredBoRetired(d);
        if (retiredOk && d.iova != 0ULL && d.bytes != 0ULL) {
            AnnibaleGPULock();
            if (annibale_gpu_ready() && annibale_gpu_unmap(d.iova, d.bytes)) {
                annibale_gpu_address_free(d.iova, d.bytes);
            } else {
                retiredOk = false;
            }
            AnnibaleGPUUnlock();
        }
        if (retiredOk) {
            a830GarbagePush(garbage, d.memory, d.surface);
            fLeft[pos] = fLeft[fLeftCount - 1u];
            --fLeftCount;
            ++reaped;
            if (pos >= fLeftCount) pos = 0u;
            continue; // swapped-in entry at pos is examined on next iteration (counts toward checked)
        }
        if (++pos >= fLeftCount) pos = 0u;
    }
    fDeferredCursor = (fLeftCount != 0u) ? (pos % fLeftCount) : 0u;
}


void A830DirectUserClient::freeBoLocked(uint32_t idx, A830Garbage &garbage) {
    if (!fBos || idx >= kMaxClientBos || !fBos[idx].inUse) return;
    A830ClientBo bo = fBos[idx];
    removeFromHashLocked(fBoHandleHash, boHandleBucket(bo.handle), static_cast<uint16_t>(idx));
    if (bo.surface != nullptr && bo.surface->sid != 0u) {
        removeFromHashLocked(fBoSurfHash, boSurfBucket(bo.surface->sid, bo.bytes), static_cast<uint16_t>(idx));
    }
    fBos[idx] = A830ClientBo{};
    returnBoSlotLocked(idx);

    if (bo.surface) {
        if (!adreno8_gpu_coherent && bo.surface->kpixels && bo.bytes != 0ULL) {
            // Ensure any CPU write before immediate-free is visible to queued GPU work
            annibale_gpu_to_memory(bo.surface->kpixels, bo.bytes);
            annibale_gpu_to_memory(nullptr, 0ULL);
        }
        if (fSurfTracker) {
            fSurfTracker->untrack(bo.surface);
        }
    }

    A830DeferredBo d{};
    d.iova    = bo.iova;
    d.bytes   = bo.bytes;
    d.memory  = bo.memory;
    d.surface = bo.surface;

    const bool busy = a830SnapshotBusySlots(bo.surface, d);
    if (!busy) {
        bool unmapped = true;
        if (d.iova != 0ULL && d.bytes != 0ULL) {
            AnnibaleGPULock();
            if (annibale_gpu_ready() && annibale_gpu_unmap(d.iova, d.bytes)) {
                annibale_gpu_address_free(d.iova, d.bytes);
            } else {
                unmapped = false;
            }
            AnnibaleGPUUnlock();
        }
        if (unmapped) {
            a830GarbagePush(garbage, d.memory, d.surface);
            return;
        }
        // Failed unmap: retain descriptor/surface safely (never return pages while GPU may DMA)
        return;
    }

    if (fLeft && fLeftCount >= kMaxDeferredBos) {
        reapDeferredBosLocked(garbage, kMaxGarbage);
        for (uint32_t tries = 0; tries < 400u && fLeftCount >= kMaxDeferredBos; ++tries) {
            IOLockUnlock(gColdLock);
            a830GarbageFlush(garbage);
            delay(500u);
            IOLockLock(gColdLock);
            reapDeferredBosLocked(garbage, kMaxGarbage);
        }
    }
    if (fLeft && fLeftCount < kMaxDeferredBos) {
        fLeft[fLeftCount++] = d;
    } else {
        // Fallback: wait until this BO itself retires before unmapping
        for (uint32_t tries = 0; tries < 400u && !a830DeferredBoRetired(d); ++tries) {
            IOLockUnlock(gColdLock);
            a830GarbageFlush(garbage);
            delay(500u);
            IOLockLock(gColdLock);
        }
        if (a830DeferredBoRetired(d)) {
            AnnibaleGPULock();
            if (annibale_gpu_ready() && annibale_gpu_unmap(d.iova, d.bytes)) {
                annibale_gpu_address_free(d.iova, d.bytes);
                AnnibaleGPUUnlock();
                a830GarbagePush(garbage, d.memory, d.surface);
                return;
            }
            AnnibaleGPUUnlock();
        }
    }
}

IOReturn A830DirectUserClient::clientClose(void) {
    A830Garbage garbage{};
    if (gColdLock) {
        IOLockLock(gColdLock);
        for (uint32_t i = 0; i < kMaxClientContexts; ++i) {
            destroyContextLocked(i);
        }
        if (fBos) {
            for (uint32_t i = 0; i < kMaxClientBos; ++i) {
                if (fBos[i].inUse) {
                    freeBoLocked(i, garbage);
                    if (garbage.memoryCount >= kMaxGarbage / 2u || garbage.surfaceCount >= kMaxGarbage / 2u) {
                        IOLockUnlock(gColdLock);
                        a830GarbageFlush(garbage);
                        IOLockLock(gColdLock);
                    }
                }
            }
        }
        for (uint32_t tries = 0; tries < 200u && fLeftCount > 0u; ++tries) {
            reapDeferredBosLocked(garbage, kMaxGarbage);
            if (garbage.memoryCount > 0u || garbage.surfaceCount > 0u) {
                IOLockUnlock(gColdLock);
                a830GarbageFlush(garbage);
                IOLockLock(gColdLock);
            }
            if (fLeftCount == 0u) break;
            IOLockUnlock(gColdLock);
            delay(500u);
            IOLockLock(gColdLock);
        }
        if (fLeftCount > 0u) {
            IOLog("a830: clientClose leaving %u busy deferred BOs mapped until reset\n", fLeftCount);
        }
        IOLockUnlock(gColdLock);
        a830GarbageFlush(garbage);
    }
    if (!isInactive()) {
        terminate();
    }
    return kIOReturnSuccess;
}

void A830DirectUserClient::free(void) {
    A830Garbage garbage{};
    if (gColdLock) {
        IOLockLock(gColdLock);
        for (uint32_t i = 0; i < kMaxClientContexts; ++i) {
            destroyContextLocked(i);
        }
        if (fBos) {
            for (uint32_t i = 0; i < kMaxClientBos; ++i) {
                if (fBos[i].inUse) {
                    freeBoLocked(i, garbage);
                    if (garbage.memoryCount >= kMaxGarbage / 2u || garbage.surfaceCount >= kMaxGarbage / 2u) {
                        IOLockUnlock(gColdLock);
                        a830GarbageFlush(garbage);
                        IOLockLock(gColdLock);
                    }
                }
            }
        }
        for (uint32_t pass = 0; pass < 200u && fLeftCount > 0u; ++pass) {
            reapDeferredBosLocked(garbage, 0u);
            IOLockUnlock(gColdLock);
            a830GarbageFlush(garbage);
            IOLockLock(gColdLock);
            if (fLeftCount == 0u) break;
            if (pass != 0u) delay(500u);
        }
        IOLockUnlock(gColdLock);
        a830GarbageFlush(garbage);
    }
    if (fBoIdxMem) {
        IODelete(fBoIdxMem, uint16_t, kMaxClientBos + 16384u);
        fBoIdxMem     = nullptr;
        fBoFreeStack  = nullptr;
        fBoHandleHash = nullptr;
        fBoSurfHash   = nullptr;
    }
    if (fSurfTracker) {
        if (fSurfTracker->lock) {
            fSurfTracker->waitFlushersDrained();
        }
        if (fSurfTracker->entries) {
            IODelete(fSurfTracker->entries, A830TrackedSurf, kMaxTrackedSurfaces);
            fSurfTracker->entries = nullptr;
        }
        if (fSurfTracker->lock) {
            IOLockFree(fSurfTracker->lock);
            fSurfTracker->lock = nullptr;
        }
        IODelete(fSurfTracker, A830SurfCacheTracker, 1);
        fSurfTracker = nullptr;
    }
    if (fLeft) {
        IODelete(fLeft, A830DeferredBo, kMaxDeferredBos);
        fLeft = nullptr;
        fLeftCount = 0u;
    }
    if (fBos) {
        IODelete(fBos, A830ClientBo, kMaxClientBos);
        fBos = nullptr;
    }
    IOUserClient::free();
}

bool A830DirectUserClient::mapMemoryIntoGpuLocked(IOMemoryDescriptor *memory,
                                                  uint64_t offset,
                                                  uint64_t size,
                                                  bool readOnly,
                                                  uint64_t *outIova) {
    return a830MapMemoryIntoGpu(memory, offset, size, readOnly, outIova);
}

IOReturn A830DirectUserClient::clientMemoryForType(UInt32 type,
                                                   IOOptionBits *options,
                                                   IOMemoryDescriptor **memory) {
    if (!options || !memory || !gColdLock) {
        return kIOReturnBadArgument;
    }
    IOReturn ret = kIOReturnBadArgument;
    IOLockLock(gColdLock);
    if (type >= kTokenCtxBase && type < kTokenCtxBase + kMaxClientContexts * kTokenCtxStride) {
        const uint32_t rel = type - kTokenCtxBase;
        const uint32_t ctxIdx = rel / kTokenCtxStride;
        const uint32_t kind   = rel % kTokenCtxStride;
        if (ctxIdx < kMaxClientContexts && fContexts[ctxIdx].inUse) {
            A830ClientContext &ctx = fContexts[ctxIdx];
            if (kind == 0u && ctx.ringMem) {
                *memory  = ctx.ringMem;
                *options = 0; // Coherent R/W shared normal memory between app CPU and feeder thread
                ctx.ringMem->retain();
                ret = kIOReturnSuccess;
            } else if (kind == 1u && ctx.hwTsMem) {
                *memory  = ctx.hwTsMem;
                *options = kIOMapReadOnly | kIOMapWriteCombineCache; // Direct RO map of hardware s->timestamps!
                ctx.hwTsMem->retain();
                ret = kIOReturnSuccess;
            } else if (kind == 2u && ctx.statMem) {
                *memory  = ctx.statMem;
                *options = kIOMapReadOnly; // RO KMD stat page
                ctx.statMem->retain();
                ret = kIOReturnSuccess;
            }
        }
    } else if (fBos && type >= kTokenBoBase && type < kTokenBoBase + kMaxClientBos) {
        const uint32_t boIdx = type - kTokenBoBase;
        if (fBos[boIdx].inUse && fBos[boIdx].memory) {
            *memory  = fBos[boIdx].memory;
            *options = (fBos[boIdx].flags & A830_BO_READ_ONLY) ? kIOMapReadOnly : 0;
            fBos[boIdx].memory->retain();
            ret = kIOReturnSuccess;
        }
    }
    IOLockUnlock(gColdLock);
    return ret;
}

IOReturn A830DirectUserClient::handleQueryCaps(IOExternalMethodArguments *args) {
    if (!args->structureOutput || args->structureOutputSize < sizeof(A830QueryCapsReply)) {
        return kIOReturnBadArgument;
    }
    auto *out = static_cast<A830QueryCapsReply *>(args->structureOutput);
    *out = A830QueryCapsReply{};
    out->abi_version    = A830_ABI_VERSION;
    out->chip_id        = A830_CHIP_ID_A830V2;
    out->gmem_bytes     = A830_GMEM_BYTES;
    out->ccu_count      = A830_CCU_COUNT;
    out->llcc_gpu_scid  = A830_LLCC_GPU_SCID;
    out->ubwc_version   = A830_UBWC_VERSION;
    out->cap_flags      = gBootCapMask | A830_CAP_HW_TIMESTAMPS_MAP |
                          (adreno8_gpu8_preempt ? A830_CAP_HWSCHED_PREEMPT : 0u) |
                          (adreno8_gpu_coherent ? A830_CAP_GPU_COHERENT : 0u);
    out->ring_slots     = A830_SUBMIT_RING_SLOTS;
    out->ttbr0_va_start = kK90BoVaStart;
    out->ttbr0_va_end   = kK90BoVaEnd;
    out->max_bo_bytes   = kMaxBoBytes;
    args->structureOutputSize = sizeof(A830QueryCapsReply);
    return kIOReturnSuccess;
}

IOReturn A830DirectUserClient::handleCreateContext(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize != sizeof(A830CreateContextReq) ||
        !args->structureOutput || args->structureOutputSize < sizeof(A830CreateContextReply)) {
        return kIOReturnBadArgument;
    }
    if (!annibale_gpu_accepting() || !gColdLock) {
        IOLog("a830: createContext refused pid=%d: gpu_accepting=%d\n", fPid, annibale_gpu_accepting() ? 1 : 0);
        return kIOReturnNotReady;
    }
    const auto *req = static_cast<const A830CreateContextReq *>(args->structureInput);
    if (req->ring_slots != 0u && req->ring_slots != A830_SUBMIT_RING_SLOTS) {
        return kIOReturnBadArgument;
    }
    const bool reqCompositor = (req->flags & A830_CTX_PRIO_COMPOSITOR) != 0u;
    const bool entCompositor = a830TaskHasCompositorEntitlement(fTask);
    bool isCompositor = reqCompositor || entCompositor;

    IOLockLock(gColdLock);
    uint32_t ctxIdx = kMaxClientContexts;
    for (uint32_t i = 0; i < kMaxClientContexts; ++i) {
        if (!fContexts[i].inUse) {
            ctxIdx = i;
            break;
        }
    }
    if (ctxIdx == kMaxClientContexts) {
        IOLockUnlock(gColdLock);
        IOLog("a830: createContext refused pid=%d: client ctx table full (%u)\n", fPid, kMaxClientContexts);
        return kIOReturnNoResources;
    }

    uint32_t fsIdx = kMaxFeederSlots;
    for (uint32_t i = 0u; i < kMaxFeederSlots; ++i) {
        if (__atomic_load_n(&gFeederSlots[i].active, __ATOMIC_ACQUIRE) == 0u) {
            fsIdx = i;
            break;
        }
    }
    if (fsIdx == kMaxFeederSlots) {
        IOLockUnlock(gColdLock);
        IOLog("a830: createContext refused pid=%d: feeder slots full (%u)\n", fPid, kMaxFeederSlots);
        return kIOReturnNoResources;
    }

    // Single-owner RB0 enforcement: never share the preemptive compositor slot across PIDs
    if (isCompositor && gHwSlotRefCount[0] > 0u && gRb0OwnerPid != fPid) {
        isCompositor = false;
    }

    a830_k90_slot_hw hw{};
    AnnibaleGPULock();
    bool acquired = a830_k90_slot_acquire(isCompositor, fPid, &hw);
    if (!acquired && isCompositor) {
        isCompositor = false;
        acquired = a830_k90_slot_acquire(false, fPid, &hw);
    }
    AnnibaleGPUUnlock();
    if (!acquired) {
        IOLockUnlock(gColdLock);
        IOLog("a830: createContext refused pid=%d: a830_k90_slot_acquire failed (comp=%d)\n",
              fPid, isCompositor ? 1 : 0);
        return kIOReturnNotReady;
    }
    if (hw.slot >= kMaxHwSlots || hw.timestamps_phys == 0ULL ||
        (hw.timestamps_phys & PAGE_MASK) != 0ULL || hw.timestamp_view == 0ULL) {
        if (hw.slot < kMaxHwSlots && gHwSlotRefCount[hw.slot] == 0u) {
            AnnibaleGPULock();
            a830_k90_slot_release(hw.slot);
            AnnibaleGPUUnlock();
        }
        IOLockUnlock(gColdLock);
        return kIOReturnIOError;
    }

    static_assert(sizeof(A830SubmitRing) <= 16384u, "A830SubmitRing must fit inside one 16 KiB ARM64 page");
    const vm_size_t ringAllocBytes = static_cast<vm_size_t>(round_page_64(sizeof(A830SubmitRing)));
    const IOOptionBits sharedOpts =
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
    IOBufferMemoryDescriptor *ringMem =
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, sharedOpts, ringAllocBytes, PAGE_SIZE);
    IOBufferMemoryDescriptor *statMem =
        IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, sharedOpts, PAGE_SIZE, PAGE_SIZE);
    IODeviceMemory *hwTsMem =
        IODeviceMemory::withRange(static_cast<IOPhysicalAddress>(hw.timestamps_phys), PAGE_SIZE);
    if (!ringMem || !statMem || !hwTsMem) {
        OSSafeReleaseNULL(ringMem);
        OSSafeReleaseNULL(statMem);
        OSSafeReleaseNULL(hwTsMem);
        if (gHwSlotRefCount[hw.slot] == 0u) {
            AnnibaleGPULock();
            a830_k90_slot_release(hw.slot);
            AnnibaleGPUUnlock();
        }
        IOLockUnlock(gColdLock);
        return kIOReturnNoMemory;
    }

    auto *ring = static_cast<A830SubmitRing *>(ringMem->getBytesNoCopy());
    auto *stat = static_cast<A830StatPage *>(statMem->getBytesNoCopy());
    bzero(ring, ringAllocBytes);
    bzero(stat, PAGE_SIZE);
    a830_ring_init(ring);
    ring->hdr.hw_submitted_ts = hw.last_hw_ts;

    uint32_t mhz = 0u, changes = 0u;
    annibale_gpu_speed(&mhz, &changes);
    stat->magic           = A830_ABI_MAGIC;
    stat->abi_version     = A830_ABI_VERSION;
    stat->done_fence      = 0ULL;
    stat->gpu_ao_ts       = a830_k90_read_ao_ts();
    stat->kmd_state       = A830_KMD_POLLING;
    stat->gpu_freq_mhz    = mhz;
    stat->recovery_epoch  = 0u;
    stat->fault_count     = 0u;
    stat->last_sop_sub_us = 0ULL;
    stat->scheduled_fence = 0ULL;
    stat->runtime_ctrl_flags = __atomic_load_n(&gA830DbgMask, __ATOMIC_ACQUIRE);
    stat->layout_epoch       = __atomic_load_n(&gSurfaceLayoutEpoch, __ATOMIC_ACQUIRE);

    if (gHwSlotRefCount[hw.slot] == 0u) {
        gHwSlotLastHwTs[hw.slot] = hw.last_hw_ts;
        if (hw.slot == 0u) gRb0OwnerPid = fPid;
    }
    gHwSlotRefCount[hw.slot]++;

    FeederSlot &fs = gFeederSlots[fsIdx];
    fs = FeederSlot{};
    fs.generation     = gFeederGen++;
    fs.k90Slot        = hw.slot;
    fs.hwCtxId        = hw.hw_ctx_id;
    fs.isCompositor   = (hw.slot == 0u);
    fs.lastHwTs       = hw.last_hw_ts;
    fs.retiredReadIdx = 0u;
    fs.submitRing     = ring;
    fs.hwTs           = reinterpret_cast<volatile A830HwTimestamps *>(hw.timestamp_view);
    fs.statPage       = stat;
    fs.surfTracker    = fSurfTracker;
    __atomic_fetch_or(&gActiveSlotMask, 1ULL << fsIdx, __ATOMIC_RELEASE);
    __atomic_store_n(&fs.active, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&stat->runtime_ctrl_flags,
                     __atomic_load_n(&gA830DbgMask, __ATOMIC_ACQUIRE),
                     __ATOMIC_RELEASE);

    A830ClientContext &ctx = fContexts[ctxIdx];
    ctx.inUse      = true;
    ctx.handle     = fNextCtxId++;
    ctx.feederSlot = fsIdx;
    ctx.hw         = hw;
    ctx.ringMem    = ringMem;
    ctx.hwTsMem    = hwTsMem;
    ctx.statMem    = statMem;

    int limMb = -1;
    uint32_t memlimitMb = 0u;
    if (fTask != TASK_NULL && task_get_phys_footprint_limit(fTask, &limMb) == KERN_SUCCESS && limMb > 0) {
        memlimitMb = static_cast<uint32_t>(limMb);
    }
    uint64_t diagBytes = 0ULL;
    bool diagEnabled = false;
    if (fTask != TASK_NULL &&
        task_get_diag_footprint_limit_internal(fTask, &diagBytes, &diagEnabled) == KERN_SUCCESS &&
        diagEnabled && diagBytes > 0ULL && diagBytes < (1ULL << 48)) {
        const uint32_t diagMb = static_cast<uint32_t>(diagBytes >> 20);
        if (diagMb > 0u && (memlimitMb == 0u || diagMb < memlimitMb)) {
            memlimitMb = diagMb;
        }
    }

    const uint32_t procLimMb = a830_k90_proc_memlimit_mb();
    if (procLimMb > 0u && (memlimitMb == 0u || procLimMb < memlimitMb)) {
        memlimitMb = procLimMb;
    }

    auto *out = static_cast<A830CreateContextReply *>(args->structureOutput);
    *out = A830CreateContextReply{};
    out->ctx_handle        = ctx.handle;
    out->hw_ctx_id         = hw.hw_ctx_id;
    out->asid              = hw.hw_ctx_id;
    out->ring_slots        = A830_SUBMIT_RING_SLOTS;
    out->submit_ring_token = kTokenCtxBase + ctxIdx * kTokenCtxStride + 0u;
    out->hw_ts_token       = kTokenCtxBase + ctxIdx * kTokenCtxStride + 1u;
    out->stat_page_token   = kTokenCtxBase + ctxIdx * kTokenCtxStride + 2u;
    out->memlimit_mb       = memlimitMb;
    args->structureOutputSize = sizeof(A830CreateContextReply);

    IOLockUnlock(gColdLock);
    wakeFeederThread();
    IOLog("a830: context created handle=%u vslot=%u hwslot=%u hw_ctx=%u ts_phys=%#llx last_ts=%u\n",
          ctx.handle, fsIdx, hw.slot, hw.hw_ctx_id,
          static_cast<unsigned long long>(hw.timestamps_phys), hw.last_hw_ts);
    return kIOReturnSuccess;
}

IOReturn A830DirectUserClient::handleDestroyContext(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize != sizeof(A830DestroyContextReq) || !gColdLock) {
        return kIOReturnBadArgument;
    }
    const auto *req = static_cast<const A830DestroyContextReq *>(args->structureInput);
    IOLockLock(gColdLock);
    IOReturn ret = kIOReturnNotFound;
    for (uint32_t i = 0; i < kMaxClientContexts; ++i) {
        if (fContexts[i].inUse && fContexts[i].handle == req->ctx_handle) {
            destroyContextLocked(i);
            ret = kIOReturnSuccess;
            break;
        }
    }
    IOLockUnlock(gColdLock);
    return ret;
}

IOReturn A830DirectUserClient::handleBoAlloc(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize != sizeof(A830BoAllocReq) ||
        !args->structureOutput || args->structureOutputSize < sizeof(A830BoAllocReply) ||
        !fBos || !gColdLock) {
        return kIOReturnBadArgument;
    }
    const auto *req = static_cast<const A830BoAllocReq *>(args->structureInput);
    if (req->bytes == 0ULL || req->bytes > kMaxBoBytes) {
        return kIOReturnBadArgument;
    }
    const uint64_t size = round_page_64(req->bytes);
    if (size == 0ULL || size > kMaxBoBytes) {
        return kIOReturnBadArgument;
    }

    const bool useWb = adreno8_gpu_coherent &&
                       (__atomic_load_n(&gA830WbIb, __ATOMIC_RELAXED) != 0u) &&
                       ((req->flags & (A830_BO_IB1 | A830_BO_WB_CACHED)) != 0u);
    const IOOptionBits boOpts =
        kIODirectionInOut | kIOMemoryPageable | kIOMemoryPurgeable |
        (useWb ? 0 : kIOMapWriteCombineCache);
    IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithOptions(
        TASK_NULL,
        boOpts,
        static_cast<vm_size_t>(size), PAGE_SIZE);
    if (!mem) {
        return kIOReturnNoMemory;
    }
    (void)mem->setOwnership(fTask, kIOMemoryLedgerTagGraphics, VM_LEDGER_FLAG_FROM_KERNEL);
    if (mem->prepare() != kIOReturnSuccess) {
        mem->release();
        return kIOReturnNoMemory;
    }
    if (!adreno8_gpu_coherent) {
        cleanPagesToMemory(mem, size);
    }

    A830Garbage garbage{};
    IOLockLock(gColdLock);
    reapDeferredBosLocked(garbage, 16u);
    const uint32_t boIdx = allocBoSlotLocked();
    if (boIdx == kMaxClientBos) {
        IOLockUnlock(gColdLock);
        a830GarbageFlush(garbage);
        mem->release();
        return kIOReturnNoResources;
    }

    uint64_t iova = 0ULL;
    const bool readOnly = (req->flags & A830_BO_READ_ONLY) != 0u;
    if (!mapMemoryIntoGpuLocked(mem, 0ULL, size, readOnly, &iova)) {
        // Reclaim retired deferred BOs and retry VA reservation once
        reapDeferredBosLocked(garbage, kMaxGarbage);
        if (!mapMemoryIntoGpuLocked(mem, 0ULL, size, readOnly, &iova)) {
            returnBoSlotLocked(boIdx); // return popped slot
            IOLockUnlock(gColdLock);
            a830GarbageFlush(garbage);
            mem->release();
            return kIOReturnNoSpace;
        }
    }

    A830ClientBo &bo = fBos[boIdx];
    bo.inUse      = true;
    bo.flags      = req->flags;
    bo.importRefs = 1u;
    bo.handle     = fNextBoHandle++;
    bo.iova       = iova;
    bo.bytes      = size;
    bo.memory     = mem;
    bo.surface    = nullptr;
    publishBoLocked(boIdx);

    auto *out = static_cast<A830BoAllocReply *>(args->structureOutput);
    *out = A830BoAllocReply{};
    out->bo_handle     = bo.handle;
    out->gpu_iova      = iova;
    out->actual_bytes  = size;
    out->cpu_map_token = (req->flags & A830_BO_CPU_MAP) ? (kTokenBoBase + boIdx) : 0u;
    out->mapping_flags = 0u;
    args->structureOutputSize = sizeof(A830BoAllocReply);

    IOLockUnlock(gColdLock);
    a830GarbageFlush(garbage);
    return kIOReturnSuccess;
}

IOReturn A830DirectUserClient::handleBoFree(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize != sizeof(A830BoFreeReq) ||
        !fBos || !gColdLock) {
        return kIOReturnBadArgument;
    }
    const auto *req = static_cast<const A830BoFreeReq *>(args->structureInput);
    A830Garbage garbage{};
    IOLockLock(gColdLock);
    IOReturn ret = kIOReturnNotFound;
    const uint32_t found = findBoByHandleLocked(req->bo_handle);
    if (found != kMaxClientBos && fBos[found].inUse) {
        if (fBos[found].importRefs > 1u) {
            fBos[found].importRefs--;
        } else {
            freeBoLocked(found, garbage);
        }
        ret = kIOReturnSuccess;
    }
    reapDeferredBosLocked(garbage, 16u);
    IOLockUnlock(gColdLock);
    a830GarbageFlush(garbage);
    return ret;
}

IOReturn A830DirectUserClient::handleImportIOSurface(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize != sizeof(A830ImportIOSurfaceReq) ||
        !args->structureOutput || args->structureOutputSize < sizeof(A830ImportIOSurfaceReply) ||
        !fBos || !gColdLock) {
        return kIOReturnBadArgument;
    }
    const auto *req = static_cast<const A830ImportIOSurfaceReq *>(args->structureInput);
    MiniIOSurface *s = MiniIOSurfaceCopy(req->iosurface_id);
    if (!s) return kIOReturnNotFound;
    if (s->client != nullptr) {
        MiniIOSurfaceDrop(s);
        return kIOReturnUnsupported;
    }
    if ((req->flags & A830_IMPORT_REQUIRE_LINEAR) != 0u) {
        (void)a830_surface_wait_pending(s->sid, 250u);
        if (__atomic_load_n(&s->ubwc5Layout, __ATOMIC_ACQUIRE) == A830_MOD_UBWC5) {
            if (!a830_ubwc5_decompress_surface(s)) {
                MiniIOSurfaceDrop(s);
                return kIOReturnBusy;
            }
        }
    }

    uint64_t size = round_page_64(s->info.allocSize);
    if (s->backing == nullptr && s->memory != nullptr) {
        const uint64_t cap = s->memory->getCapacity();
        if (cap > PAGE_SIZE && (cap - PAGE_SIZE) > size) {
            size = round_page_64(cap - PAGE_SIZE);
        }
    }
    const uint64_t pixOff = (s->info.offset < size) ? static_cast<uint64_t>(s->info.offset) : 0ULL;
    const bool readOnly = (req->flags & A830_BO_READ_ONLY) != 0u;
    const uint32_t curSeed = s->shared() ? __atomic_load_n(&s->shared()->seed, __ATOMIC_ACQUIRE) : 0u;

    // Non-coherent GPU: clean CPU cache lines of normal Write-Back IOSurface memory to DRAM
    if (!adreno8_gpu_coherent && s->kpixels != nullptr && size != 0ULL) {
        annibale_gpu_to_memory(s->kpixels, size);
        annibale_gpu_to_memory(nullptr, 0ULL);
    }

    A830Garbage garbage{};
    // Fast path: reuse an existing SMMU mapping for the same MiniIOSurface in this client
    IOLockLock(gColdLock);
    reapDeferredBosLocked(garbage, 16u);
    if (s->sid != 0u) {
        uint32_t h = boSurfBucket(s->sid, size);
        // Walk the whole (sid, bytes) probe cluster so every RO/RW variant is considered.
        int32_t roCandidate = -1;
        int32_t rwCandidate = -1;
        uint32_t clusterVisited = 0u;
        while (fBoSurfHash[h] != kBoHashEmpty && clusterVisited < 8192u) {
            ++clusterVisited;
            const uint32_t i = static_cast<uint32_t>(fBoSurfHash[h]);
            h = (h + 1u) & 8191u;
            if (!fBos[i].inUse || fBos[i].surface != s || fBos[i].bytes != size) continue;
            const bool existingRo = (fBos[i].flags & A830_BO_READ_ONLY) != 0u;
            if (existingRo) {
                if (roCandidate < 0 || i < static_cast<uint32_t>(roCandidate)) roCandidate = static_cast<int32_t>(i);
            } else if (rwCandidate < 0 || i < static_cast<uint32_t>(rwCandidate)) {
                rwCandidate = static_cast<int32_t>(i);
            }
        }
        uint32_t chosen = kMaxClientBos;
        if (readOnly) {
            if (roCandidate >= 0) chosen = static_cast<uint32_t>(roCandidate);
            if (rwCandidate >= 0 && static_cast<uint32_t>(rwCandidate) < chosen) chosen = static_cast<uint32_t>(rwCandidate);
        } else if (rwCandidate >= 0) {
            chosen = static_cast<uint32_t>(rwCandidate);
        }
        const uint32_t i = chosen;
        {
            // Match legacy 0..kMaxClientBos ascending slot scan: lowest matching slot index wins.
            if (i != kMaxClientBos) {
                fBos[i].importRefs++;
                if (fSurfTracker) {
                    fSurfTracker->track(s, size, curSeed, nowNs(), !adreno8_gpu_coherent);
                }
                auto *out = static_cast<A830ImportIOSurfaceReply *>(args->structureOutput);
                *out = A830ImportIOSurfaceReply{};
                out->bo_handle    = fBos[i].handle;
                out->gpu_iova     = fBos[i].iova + pixOff;
                out->bytes        = fBos[i].bytes - pixOff;
                out->width        = s->info.width;
                out->height       = s->info.height;
                out->row_bytes    = s->info.bytesPerRow;
                out->pixel_format = s->info.pixelFormat;
                args->structureOutputSize = sizeof(A830ImportIOSurfaceReply);
                IOLockUnlock(gColdLock);
                a830FillImportSurfaceLayout(s, out);
                a830GarbageFlush(garbage);
                MiniIOSurfaceDrop(s);
                return kIOReturnSuccess;
            }
        }
    }
    IOLockUnlock(gColdLock);
    a830GarbageFlush(garbage);

    // Cache miss (first import): wait for prior surface writers before determining real layout_modifier.
    (void)a830_surface_wait_pending(s->sid, 250u);

    IOMemoryDescriptor *pixelsMemory = (s->backing != nullptr) ? s->backing : s->memory;
    const uint64_t pixelsOffset = (s->backing != nullptr) ? s->backingOffset : PAGE_SIZE;
    IOMemoryDescriptor *subMem =
        IOSubMemoryDescriptor::withSubRange(pixelsMemory, pixelsOffset, size, kIODirectionInOut);
    if (!subMem || size == 0ULL || size > kMaxBoBytes) {
        OSSafeReleaseNULL(subMem);
        MiniIOSurfaceDrop(s);
        return kIOReturnNoMemory;
    }

    IOLockLock(gColdLock);
    const uint32_t boIdx = allocBoSlotLocked();
    if (boIdx == kMaxClientBos) {
        IOLockUnlock(gColdLock);
        subMem->release();
        MiniIOSurfaceDrop(s);
        return kIOReturnNoResources;
    }

    uint64_t iova = 0ULL;
    if (!mapMemoryIntoGpuLocked(pixelsMemory, pixelsOffset, size, readOnly, &iova)) {
        reapDeferredBosLocked(garbage, kMaxGarbage);
        if (!mapMemoryIntoGpuLocked(pixelsMemory, pixelsOffset, size, readOnly, &iova)) {
            returnBoSlotLocked(boIdx);
            IOLockUnlock(gColdLock);
            a830GarbageFlush(garbage);
            subMem->release();
            MiniIOSurfaceDrop(s);
            return kIOReturnNoSpace;
        }
    }

    A830ClientBo &bo = fBos[boIdx];
    bo.inUse      = true;
    bo.flags      = req->flags;
    bo.importRefs = 1u;
    bo.handle     = fNextBoHandle++;
    bo.iova       = iova;
    bo.bytes      = size;
    bo.memory     = subMem;
    bo.surface    = s;
    publishBoLocked(boIdx);
    if (fSurfTracker) {
        fSurfTracker->track(s, size, curSeed, nowNs(), !adreno8_gpu_coherent);
    }

    auto *out = static_cast<A830ImportIOSurfaceReply *>(args->structureOutput);
    *out = A830ImportIOSurfaceReply{};
    out->bo_handle    = bo.handle;
    out->gpu_iova     = iova + pixOff;
    out->bytes        = size - pixOff;
    out->width        = s->info.width;
    out->height       = s->info.height;
    out->row_bytes    = s->info.bytesPerRow;
    out->pixel_format = s->info.pixelFormat;
    args->structureOutputSize = sizeof(A830ImportIOSurfaceReply);

    IOLockUnlock(gColdLock);
    a830FillImportSurfaceLayout(s, out);
    a830GarbageFlush(garbage);
    return kIOReturnSuccess;
}

IOReturn A830DirectUserClient::handleImportUserptr(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize != sizeof(A830ImportUserptrReq) ||
        !args->structureOutput || args->structureOutputSize < sizeof(A830ImportUserptrReply) ||
        !fBos || !gColdLock) {
        return kIOReturnBadArgument;
    }
    if (!adreno8_gpu_coherent) {
        return kIOReturnUnsupported;
    }
    const auto *req = static_cast<const A830ImportUserptrReq *>(args->structureInput);
    if (req->bytes == 0ULL || req->bytes > kMaxBoBytes ||
        ((req->user_va | req->bytes) & 4095ULL) != 0ULL) {
        return kIOReturnBadArgument;
    }

    bool readOnly = (req->flags & A830_BO_READ_ONLY) != 0u;
    IOMemoryDescriptor *mem = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(req->user_va),
        static_cast<mach_vm_size_t>(req->bytes),
        readOnly ? kIODirectionOut : kIODirectionInOut,
        fTask);
    if (!mem) {
        return kIOReturnNoMemory;
    }
    IOReturn ret = mem->prepare();
    if (!readOnly && ret == KERN_PROTECTION_FAILURE) {
        mem->release();
        mem = IOMemoryDescriptor::withAddressRange(
            static_cast<mach_vm_address_t>(req->user_va),
            static_cast<mach_vm_size_t>(req->bytes),
            kIODirectionOut,
            fTask);
        if (!mem) {
            return kIOReturnNoMemory;
        }
        ret = mem->prepare();
        readOnly = true;
    }
    if (ret != kIOReturnSuccess) {
        mem->release();
        return ret;
    }

    A830Garbage garbage{};
    IOLockLock(gColdLock);
    reapDeferredBosLocked(garbage, 16u);
    const uint32_t boIdx = allocBoSlotLocked();
    if (boIdx == kMaxClientBos) {
        IOLockUnlock(gColdLock);
        a830GarbageFlush(garbage);
        mem->release();
        return kIOReturnNoResources;
    }

    uint64_t iova = 0ULL;
    if (!mapMemoryIntoGpuLocked(mem, 0ULL, req->bytes, readOnly, &iova)) {
        reapDeferredBosLocked(garbage, kMaxGarbage);
        if (!mapMemoryIntoGpuLocked(mem, 0ULL, req->bytes, readOnly, &iova)) {
            returnBoSlotLocked(boIdx);
            IOLockUnlock(gColdLock);
            a830GarbageFlush(garbage);
            mem->release();
            return kIOReturnNoSpace;
        }
    }

    A830ClientBo &bo = fBos[boIdx];
    bo.inUse      = true;
    bo.flags      = (req->flags & ~A830_BO_READ_ONLY) | (readOnly ? A830_BO_READ_ONLY : 0u);
    bo.importRefs = 1u;
    bo.handle     = fNextBoHandle++;
    bo.iova       = iova;
    bo.bytes      = req->bytes;
    bo.memory     = mem;
    bo.surface    = nullptr;
    publishBoLocked(boIdx);

    auto *out = static_cast<A830ImportUserptrReply *>(args->structureOutput);
    *out = A830ImportUserptrReply{};
    out->bo_handle     = bo.handle;
    out->gpu_iova      = iova;
    out->actual_bytes  = req->bytes;
    out->mapping_flags = readOnly ? A830_BO_READ_ONLY : 0u;
    args->structureOutputSize = sizeof(A830ImportUserptrReply);

    IOLockUnlock(gColdLock);
    a830GarbageFlush(garbage);
    return kIOReturnSuccess;
}

IOReturn A830DirectUserClient::handleBindUbwc5(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize != sizeof(A830BindUbwc5Req) || !gUbwc5SidecarLock) {
        return kIOReturnBadArgument;
    }
    const auto *req = static_cast<const A830BindUbwc5Req *>(args->structureInput);
    if (req->width == 0u && req->height == 0u) {
        if (MiniIOSurface *s = MiniIOSurfaceCopy(req->iosurface_id)) {
            const uint8_t prev = __atomic_exchange_n(&s->ubwc5Layout, A830_MOD_LINEAR, __ATOMIC_ACQ_REL);
            s->ubwc5PixelOffset = 0u;
            s->ubwc5PixelStride = 0u;
            s->ubwc5MetaStride  = 0u;
            s->ubwc5MetaSize    = 0u;
            MiniIOSurfaceDrop(s);
            if (prev != A830_MOD_LINEAR) {
                a830BumpLayoutEpoch();
            }
        }
        const IOInterruptState st = IOSimpleLockLockDisableInterrupt(gUbwc5SidecarLock);
        gUbwc5Sidecar.unbindBySurface(req->iosurface_id);
        IOSimpleLockUnlockEnableInterrupt(gUbwc5SidecarLock, st);
        return kIOReturnSuccess;
    }
    MiniIOSurface *s = MiniIOSurfaceCopy(req->iosurface_id);
    if (!s) {
        IOLog("a830: ubwc5 bind sid=%u failed: surface not found\n", req->iosurface_id);
        return kIOReturnNotFound;
    }
    if (s->ubwc5Eligible == 0u || s->backing != nullptr || s->client != nullptr || !s->memory) {
        MiniIOSurfaceDrop(s);
        return kIOReturnUnsupported;
    }
    uint64_t boBytes = s->info.allocSize;
    if (s->memory) {
        const uint64_t cap = s->memory->getCapacity();
        if (cap > PAGE_SIZE && (cap - PAGE_SIZE) > boBytes) {
            boBytes = cap - PAGE_SIZE;
        }
    }

    A830BindUbwc5Req cleanReq = *req;
    cleanReq.format &= 0xFFFFu;

    const auto prep = a830::scanout::ScanoutUbwc5SidecarTable::prepareBind(
        cleanReq, boBytes, a830::scanout::kDpuIovaBase,
        0x000237FFu, 0x80000000u, 0x80000000u, true);
    a830::scanout::ValidateError err = prep.error;
    if (prep.ok()) {
        s->ubwc5Format      = static_cast<uint8_t>(cleanReq.format & 0xFFu);
        s->ubwc5PixelOffset = prep.geom.pixelOffset;
        s->ubwc5PixelStride = prep.geom.pixelStride;
        s->ubwc5MetaStride  = prep.geom.metaStride;
        s->ubwc5MetaSize    = prep.geom.pixelOffset;
        s->ubwc5TotalBytes  = static_cast<uint32_t>(prep.geom.totalBytes);
        const uint8_t prevLayout = __atomic_exchange_n(&s->ubwc5Layout, A830_MOD_UBWC5, __ATOMIC_ACQ_REL);
        const bool isPanelScanout = (cleanReq.width == a830::scanout::kK90LogicalW &&
                                     cleanReq.height == a830::scanout::kK90LogicalH);
        if (isPanelScanout) {
            const IOInterruptState st = IOSimpleLockLockDisableInterrupt(gUbwc5SidecarLock);
            err = gUbwc5Sidecar.commitPreparedBind(prep);
            IOSimpleLockUnlockEnableInterrupt(gUbwc5SidecarLock, st);
        }
        if (err == a830::scanout::ValidateError::Ok && prevLayout != A830_MOD_UBWC5) {
            a830BumpLayoutEpoch();
        }
    }
    MiniIOSurfaceDrop(s);
    IOLog("a830: ubwc5 bind sid=%u %ux%u fmt=%u pixOff=%u pixStride=%u metaStride=%u boBytes=%llu -> err=%u\n",
          cleanReq.iosurface_id, cleanReq.width, cleanReq.height, cleanReq.format,
          cleanReq.pixel_offset, cleanReq.pixel_stride, cleanReq.meta_stride,
          static_cast<unsigned long long>(boBytes), static_cast<uint32_t>(err));
    return (err == a830::scanout::ValidateError::Ok) ? kIOReturnSuccess : kIOReturnBadArgument;
}

IOReturn A830DirectUserClient::handleRingDoorbell(IOExternalMethodArguments *args) {
    if (!args->structureInput || args->structureInputSize != sizeof(A830DoorbellReq)) {
        return kIOReturnBadArgument;
    }
    wakeFeederThread();
    return kIOReturnSuccess;
}

IOReturn A830DirectUserClient::externalMethod(uint32_t selector,
                                              IOExternalMethodArguments *args,
                                              IOExternalMethodDispatch *,
                                              OSObject *,
                                              void *) {
    if (!args) return kIOReturnBadArgument;
    switch (selector) {
    case A830_METHOD_QUERY_CAPS:         return handleQueryCaps(args);
    case A830_METHOD_CREATE_CONTEXT:     return handleCreateContext(args);
    case A830_METHOD_DESTROY_CONTEXT:    return handleDestroyContext(args);
    case A830_METHOD_BO_ALLOC:           return handleBoAlloc(args);
    case A830_METHOD_BO_FREE:            return handleBoFree(args);
    case A830_METHOD_IMPORT_IOSURFACE:   return handleImportIOSurface(args);
    case A830_METHOD_BIND_UBWC5:         return handleBindUbwc5(args);
    case A830_METHOD_RING_DOORBELL:      return handleRingDoorbell(args);
    case A830_METHOD_IMPORT_USERPTR:     return handleImportUserptr(args);
    default:                             return kIOReturnUnsupported;
    }
}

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
    uint32_t wbIb = 0u;
    if (PE_parse_boot_argn("a830_wb_ib", &wbIb, sizeof(wbIb))) {
        __atomic_store_n(&gA830WbIb, wbIb ? 1u : 0u, __ATOMIC_RELAXED);
    }
    uint32_t pollUs = 0u;
    if (PE_parse_boot_argn("a830_poll_us", &pollUs, sizeof(pollUs)) && pollUs >= 50u && pollUs <= 50000u) {
        gAdaptivePollNs = static_cast<uint64_t>(pollUs) * 1000ULL;
    }

    if (!gFeederStarted) {
        thread_t feederThread = THREAD_NULL;
        if (kernel_thread_start(a830_feeder_thread, nullptr, &feederThread) != KERN_SUCCESS) {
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

extern "C" bool a830_dpu_can_flip_ubwc5(uint32_t iosurface_id,
                                        uint32_t width,
                                        uint32_t height) {
    if (iosurface_id == 0u) return false;
    a830::scanout::Ubwc5SidecarEntry copy{};
    const bool ok = gUbwc5Sidecar.lookupCopyLockFree(iosurface_id, &copy);
    return ok && copy.geom.width == width && copy.geom.height == height;
}

extern "C" bool a830_dpu_try_flip_ubwc5(uint32_t iosurface_id,
                                        uint32_t dpu_iova,
                                        uint32_t width,
                                        uint32_t height,
                                        uint32_t boot_src_format,
                                        uint32_t boot_op0,
                                        uint32_t boot_op1,
                                        uint32_t extra_flush) {
    if (iosurface_id == 0u) return false;
    a830::scanout::Ubwc5SidecarEntry copy{};
    const bool found = gUbwc5Sidecar.lookupCopyLockFree(iosurface_id, &copy);
    if (!found || copy.geom.width != width || copy.geom.height != height) {
        return false;
    }
    if (!gDpuMmio.ensureMapped()) {
        return false;
    }
    auto liveGeom = copy.geom;
    liveGeom.dpuIova = dpu_iova;
    const auto plan = a830::scanout::planDualPipeUbwc5Scanout(
        liveGeom,
        a830::scanout::kK90PanelW0,
        a830::scanout::kK90PanelW1,
        a830::scanout::kK90PanelH,
        boot_src_format,
        boot_op0,
        boot_op1);
    if (!plan.valid) {
        return false;
    }
    a830::hw::Sm8750DpuUbwc5Hw<K90DpuMmio> dpuHw(gDpuMmio);
    const bool is10Bit = plan.pipe[0].is10BitDx;
    const bool needStatic = !gDpuUbwc5PipeState.staticProgrammed ||
                            (gDpuUbwc5PipeState.staticIs10Bit != is10Bit);
    const bool fastAddrOnly = gDpuUbwc5PipeState.pipeActive && !needStatic &&
                              gDpuUbwc5PipeState.width       == width &&
                              gDpuUbwc5PipeState.height      == height &&
                              gDpuUbwc5PipeState.pixelStride == copy.geom.pixelStride &&
                              gDpuUbwc5PipeState.metaStride  == copy.geom.metaStride &&
                              gDpuUbwc5PipeState.srcFormat   == plan.pipe[0].regSrcFormat &&
                              gDpuUbwc5PipeState.op0         == plan.pipe[0].regOpMode &&
                              gDpuUbwc5PipeState.op1         == plan.pipe[1].regOpMode;
    const uint32_t mdssStBefore = needStatic ? gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdssUbwcStatic) : 0u;
    const uint32_t mdssC2Before = needStatic ? gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdssUbwcCtrl2) : 0u;
    const uint32_t mdssPrBefore = needStatic ? gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdssUbwcPredictionMode) : 0u;
    if (needStatic && !gDpuUbwc5PipeState.bootMdssSaved) {
        gDpuUbwc5PipeState.bootMdssStatic = mdssStBefore;
        gDpuUbwc5PipeState.bootMdssCtrl2  = mdssC2Before;
        gDpuUbwc5PipeState.bootMdssPred   = mdssPrBefore;
        gDpuUbwc5PipeState.bootMdssSaved  = true;
    }
    const bool ok = dpuHw.programDualPipeFlip(plan, extra_flush, fastAddrOnly, needStatic);
    if (ok && needStatic) {
        const uint32_t mdssStAfter = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdssUbwcStatic);
        const uint32_t mdssC2After = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdssUbwcCtrl2);
        const uint32_t mdssPrAfter = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdssUbwcPredictionMode);
        IOLog("a830: mdss ubwc5 top: static=%#x->%#x ctrl2=%#x->%#x pred=%#x->%#x\n",
              mdssStBefore, mdssStAfter, mdssC2Before, mdssC2After, mdssPrBefore, mdssPrAfter);
    }
    if (ok) {
        gDpuUbwc5PipeState.staticProgrammed = true;
        gDpuUbwc5PipeState.staticIs10Bit    = is10Bit;
        gDpuUbwc5PipeState.pipeActive       = true;
        gDpuUbwc5PipeState.width            = width;
        gDpuUbwc5PipeState.height           = height;
        gDpuUbwc5PipeState.pixelStride      = copy.geom.pixelStride;
        gDpuUbwc5PipeState.metaStride       = copy.geom.metaStride;
        gDpuUbwc5PipeState.srcFormat        = plan.pipe[0].regSrcFormat;
        gDpuUbwc5PipeState.op0              = plan.pipe[0].regOpMode;
        gDpuUbwc5PipeState.op1              = plan.pipe[1].regOpMode;
        gDpuUbwc5PipeState.totalFlips++;
        if (fastAddrOnly) gDpuUbwc5PipeState.fastFlips++;
    }
    static uint32_t sFlipLogs = 0u;
    if (ok && sFlipLogs < 8u) {
        ++sFlipLogs;
        IOLog("a830: ubwc5 flip #%u sid=%u iova=%#x fast=%u static=%u splitX=%u "
              "vig0(src0=%#x src2=%#x xy=%#x sz=%#x fmt=%#x op=%#x ctrl=%#x fetch=%#x str=%u/%u) "
              "vig1(src0=%#x src2=%#x xy=%#x sz=%#x fmt=%#x op=%#x skip=%u)\n",
              sFlipLogs, iosurface_id, dpu_iova, fastAddrOnly ? 1u : 0u, needStatic ? 1u : 0u, plan.splitX,
              plan.pipe[0].regSrc0Addr, plan.pipe[0].regSrc2Addr,
              plan.pipe[0].regSrcXy, plan.pipe[0].regSrcSize,
              plan.pipe[0].regSrcFormat, plan.pipe[0].regOpMode,
              plan.pipe[0].regUbwcStaticCtrl, plan.pipe[0].regFetchConfig,
              plan.pipe[0].regYStride0, plan.pipe[0].regYStride1,
              plan.pipe[1].regSrc0Addr, plan.pipe[1].regSrc2Addr,
              plan.pipe[1].regSrcXy, plan.pipe[1].regSrcSize,
              plan.pipe[1].regSrcFormat, plan.pipe[1].regOpMode,
              plan.pipe[1].ubwcLeftSkipPx);
    }
    return ok;
}

extern "C" uint32_t a830_ubwc5_scanout_backing_bytes(uint32_t width, uint32_t height, uint32_t format) {
    if ((gBootCapMask & A830_CAP_UBWC5) == 0u || width < 64u || height < 64u) {
        return 0u;
    }
    a830::pm4::Ubwc5Format fmt;
    if (format == 0x42475241u /* 'BGRA' */) {
        fmt = a830::pm4::Ubwc5Format::Bgra8Unorm;
    } else if (format == 0x6C313072u /* 'l10r' */) {
        fmt = a830::pm4::Ubwc5Format::Rgba10A2;
    } else {
        return 0u;
    }
    const auto lay = a830::pm4::computeA830Ubwc5Layout(width, height, fmt);
    if (!lay.valid || lay.total_size == 0ULL || lay.total_size > (15ULL << 20)) {
        return 0u;
    }
    return static_cast<uint32_t>(lay.total_size);
}

extern "C" void a830_ubwc5_unbind_surface(uint32_t iosurface_id) {
    if (iosurface_id != 0u && gUbwc5SidecarLock) {
        const IOInterruptState st = IOSimpleLockLockDisableInterrupt(gUbwc5SidecarLock);
        const bool removed = gUbwc5Sidecar.unbindBySurface(iosurface_id);
        IOSimpleLockUnlockEnableInterrupt(gUbwc5SidecarLock, st);
        if (removed) {
            a830BumpLayoutEpoch();
        }
    }
}

static bool a830EnsureKernelBlitResourcesLocked(uint64_t needScratchBytes) {
    if (!gKernelBlitHwReady) {
        a830_k90_slot_hw hw{};
        AnnibaleGPULock();
        // Kernel A2D decompress runs exclusively inside a830_feeder_thread's drained window;
        // reuse the shared RB1 slot directly so we never consume a dedicated app HWSCHED slot.
        const bool ok = a830_k90_slot_acquire_shared_normal(&hw);
        AnnibaleGPUUnlock();
        if (!ok || hw.slot >= kMaxHwSlots || hw.timestamp_view == 0ULL) {
            return false;
        }
        IOLockLock(gColdLock);
        if (gHwSlotRefCount[hw.slot] == 0u) {
            gHwSlotLastHwTs[hw.slot] = hw.last_hw_ts;
        }
        gHwSlotRefCount[hw.slot]++;
        IOLockUnlock(gColdLock);
        gKernelBlitHw = hw;
        gKernelBlitHwReady = true;
    }
    if (!gKernelBlitIbMem) {
        IOBufferMemoryDescriptor *ibMem = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), PAGE_SIZE, PAGE_SIZE);
        if (!ibMem) return false;
        uint64_t ibIova = 0ULL;
        if (!a830MapMemoryIntoGpu(ibMem, 0ULL, PAGE_SIZE, false, &ibIova) ||
            a830_ib_crosses_4g(ibIova, PAGE_SIZE)) {
            if (ibIova != 0ULL) (void)a830UnmapMemoryFromGpu(ibIova, PAGE_SIZE);
            ibMem->release();
            return false;
        }
        gKernelBlitIbMem  = ibMem;
        gKernelBlitIbIova = ibIova;
    }
    const uint64_t allocBytes = round_page_64(needScratchBytes);
    if (allocBytes == 0ULL || allocBytes > (16ULL << 20)) return false;
    if (!gKernelBlitScratchMem || gKernelBlitScratchBytes < allocBytes) {
        IOBufferMemoryDescriptor *newScratch = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), allocBytes, PAGE_SIZE);
        if (!newScratch) return false;
        uint64_t newIova = 0ULL;
        if (!a830MapMemoryIntoGpu(newScratch, 0ULL, allocBytes, false, &newIova)) {
            newScratch->release();
            return false;
        }
        if (gKernelBlitScratchMem) {
            (void)a830UnmapMemoryFromGpu(gKernelBlitScratchIova, gKernelBlitScratchBytes);
            gKernelBlitScratchMem->release();
        }
        gKernelBlitScratchMem   = newScratch;
        gKernelBlitScratchIova  = newIova;
        gKernelBlitScratchBytes = allocBytes;
    }
    return true;
}

// Model B CPU-readback coherency: on-demand hardware Adreno 830 A2D UBWC 5.0 -> Linear
// in-place decompression triggered from MiniIOSurfaceUserClient::lockCommon() when a CPU
// reader/writer locks an active UBWC 5.0 IOSurface. Single-IB1 dual-A2D via kernel scratch BO,
// submitted strictly through a830_feeder_thread (single-owner GMU power & surface fence safe).
extern "C" bool a830_ubwc5_decompress_surface(MiniIOSurface *s) {
    if (!s) {
        return true;
    }
    if (__atomic_load_n(&s->ubwc5Layout, __ATOMIC_ACQUIRE) != A830_MOD_UBWC5) {
        return true;
    }
    if (!gServiceStarted || !gKernelBlitLock || !annibale_gpu_accepting()) {
        return false;
    }

    const uint64_t t0 = nowNs();
    // Wait for any in-flight GPU renders targeting this IOSurface before acquiring gKernelBlitLock
    if (!a830_surface_wait_pending(s->sid, 250u)) {
        if (__builtin_expect((__atomic_load_n(&gA830DbgMask, __ATOMIC_RELAXED) & kA830DbgFault) != 0u, 0)) {
            a830LogActiveSlotsSnapshot("ubwc5-wait-pending-timeout");
        }
        return false;
    }

    IOLockLock(gKernelBlitLock);
    if (__atomic_load_n(&s->ubwc5Layout, __ATOMIC_ACQUIRE) != A830_MOD_UBWC5) {
        IOLockUnlock(gKernelBlitLock);
        return true;
    }

    // Never overwrite an in-flight or abandoned blit request that still owns gKernelBlitIbMem/surfIova.
    {
        const uint64_t prevDoneDeadlineNs = nowNs() + 250000000ULL;
        while (true) {
            const uint32_t prevState = __atomic_load_n(&gKernelBlitReq.state, __ATOMIC_ACQUIRE);
            if (prevState != kKernelBlitPending && prevState != kKernelBlitClaimed &&
                prevState != kKernelBlitSubmitted && prevState != kKernelBlitAbandoned) {
                break;
            }
            if (!annibale_gpu_accepting() || nowNs() >= prevDoneDeadlineNs) {
                IOLockUnlock(gKernelBlitLock);
                return false;
            }
            uint64_t waitDl = 0ULL;
            clock_interval_to_deadline(200u, kMicrosecondScale, &waitDl);
            if (assert_wait_deadline(reinterpret_cast<event_t>(&gKernelBlitDoneEvent),
                                     THREAD_UNINT, waitDl) == THREAD_WAITING) {
                thread_wakeup(reinterpret_cast<event_t>(&gKernelBlitDoneEvent));
                thread_block(THREAD_CONTINUE_NULL);
            }
        }
    }

    const uint32_t w = s->info.width;
    const uint32_t h = s->info.height;
    const uint32_t linPitch = s->info.bytesPerRow;
    if (s->backing != nullptr || s->client != nullptr || !s->memory ||
        s->info.offset != 0u || w < 64u || h < 64u || linPitch == 0u || (linPitch & 63u) != 0u) {
        IOLockUnlock(gKernelBlitLock);
        return false;
    }

    const auto ubwcFmt = (s->ubwc5Format == 1u)
                             ? a830::pm4::Ubwc5Format::Rgba10A2
                             : a830::pm4::Ubwc5Format::Bgra8Unorm;
    const auto lay = a830::pm4::computeA830Ubwc5Layout(w, h, ubwcFmt);
    const uint64_t linBytes = static_cast<uint64_t>(linPitch) * static_cast<uint64_t>(h);
    const uint64_t capBytes = (s->memory->getCapacity() > PAGE_SIZE)
                                  ? (s->memory->getCapacity() - PAGE_SIZE) : 0ULL;
    const uint64_t surfBytes = round_page_64(capBytes);
    if (!lay.valid || capBytes < lay.total_size || capBytes < linBytes || surfBytes > (16ULL << 20)) {
        IOLockUnlock(gKernelBlitLock);
        return false;
    }

    if (!a830EnsureKernelBlitResourcesLocked(linBytes)) {
        IOLockUnlock(gKernelBlitLock);
        return false;
    }

    uint64_t surfIova = 0ULL;
    if (!a830MapMemoryIntoGpu(s->memory, PAGE_SIZE, surfBytes, false, &surfIova)) {
        IOLockUnlock(gKernelBlitLock);
        return false;
    }
    // Pre-populate targetSid & surfIova fields before encoding so failure paths restore Idle cleanly.
    gKernelBlitReq.targetSid = s->sid;
    gKernelBlitReq.surfIova  = surfIova;
    gKernelBlitReq.surfBytes = surfBytes;

    auto *ibWords = static_cast<uint32_t *>(gKernelBlitIbMem->getBytesNoCopy());
    a830::pm4::Pm4Writer writer(ibWords, static_cast<uint32_t>(PAGE_SIZE / sizeof(uint32_t)));
    const bool encoded = a830::gen8::emitA830A2dUbwc5DecompressInPlace(
        writer, surfIova, linPitch, lay, gKernelBlitScratchIova, w, h, ubwcFmt);
    bool ok = false;
    bool publishedBlit = false;
    if (encoded && writer.dwordsWritten() > 0u) {
        cleanPagesToMemory(gKernelBlitIbMem, PAGE_SIZE);
        gKernelBlitReq.ibIova    = gKernelBlitIbIova;
        gKernelBlitReq.ibDwords  = writer.dwordsWritten();
        __atomic_store_n(&gKernelBlitReq.hwTs, 0u, __ATOMIC_RELEASE);
        publishedBlit = true;
        __atomic_store_n(&gKernelBlitReq.state, kKernelBlitPending, __ATOMIC_RELEASE);
        wakeFeederThread();

        const uint64_t deadlineNs = nowNs() + 250000000ULL;
        for (;;) {
            const uint32_t st = __atomic_load_n(&gKernelBlitReq.state, __ATOMIC_ACQUIRE);
            if (st == kKernelBlitDone) {
                ok = true;
                break;
            }
            if (!annibale_gpu_accepting() || nowNs() >= deadlineNs) {
                break;
            }
            uint64_t waitDl = 0ULL;
            clock_interval_to_deadline(200u, kMicrosecondScale, &waitDl);
            if (assert_wait_deadline(reinterpret_cast<event_t>(&gKernelBlitDoneEvent),
                                     THREAD_UNINT, waitDl) == THREAD_WAITING) {
                if (__atomic_load_n(&gKernelBlitReq.state, __ATOMIC_ACQUIRE) == kKernelBlitDone) {
                    thread_wakeup(reinterpret_cast<event_t>(&gKernelBlitDoneEvent));
                }
                thread_block(THREAD_CONTINUE_NULL);
            }
        }
    }

    // handedToFeeder == true means feeder owns surfIova/targetSid cleanup (state is Abandoned).
    bool handedToFeeder = false;
    if (!ok && publishedBlit) {
        // Converge on one of four terminal outcomes (no attempt-count bailout that leaks surfIova):
        //  - kKernelBlitDone: GPU finished -> commit LINEAR via ok path.
        //  - kKernelBlitPending -> CAS Idle: caller unmaps surfIova & clears targetSid below.
        //  - kKernelBlitClaimed / kKernelBlitSubmitted -> CAS Abandoned: feeder cleans on EOP.
        //  - kKernelBlitIdle / kKernelBlitAbandoned already reached concurrently.
        for (;;) {
            const uint32_t st = __atomic_load_n(&gKernelBlitReq.state, __ATOMIC_ACQUIRE);
            if (st == kKernelBlitDone) {
                ok = true;
                break;
            }
            if (st == kKernelBlitAbandoned) {
                handedToFeeder = true;
                break;
            }
            if (st == kKernelBlitIdle) {
                break;
            }
            const uint32_t nextState = (st == kKernelBlitPending) ? kKernelBlitIdle : kKernelBlitAbandoned;
            uint32_t expected = st;
            if (!__atomic_compare_exchange_n(&gKernelBlitReq.state, &expected, nextState, false,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                continue;
            }
            if (nextState == kKernelBlitAbandoned) {
                handedToFeeder = true;
                IOLog("a830: ubwc5 A2D decompress TIMEOUT sid=%u state=%u abandoned -> feeder EOP cleanup\n",
                      s->sid, st);
            }
            break;
        }
        wakeFeederThread();
    }

    if (!ok && !handedToFeeder) {
        // Never published, cancelled Pending -> Idle, or already Idle: GPU is not writing surfIova.
        // Caller unmaps surfIova exactly once and clears targetSid.
        (void)a830UnmapMemoryFromGpu(surfIova, surfBytes);
        gKernelBlitReq.surfIova  = 0ULL;
        gKernelBlitReq.surfBytes = 0ULL;
        gKernelBlitReq.targetSid = 0u;
        __atomic_store_n(&gKernelBlitReq.state, kKernelBlitIdle, __ATOMIC_RELEASE);
    }

    if (ok) {
        // Only reached on kKernelBlitDone (feeder never unmaps kKernelBlitDone surfIova).
        (void)a830UnmapMemoryFromGpu(surfIova, surfBytes);
        gKernelBlitReq.surfIova  = 0ULL;
        gKernelBlitReq.surfBytes = 0ULL;
        if (!adreno8_gpu_coherent && s->kpixels) {
            annibale_gpu_to_memory(s->kpixels, linBytes);
            annibale_gpu_to_memory(nullptr, 0ULL);
        }
        // Flip authoritative layout & bump layout_epoch BEFORE releasing blockedSid
        // so deferred user submissions immediately observe LINEAR + new epoch.
        __atomic_store_n(&s->ubwc5Layout, A830_MOD_LINEAR, __ATOMIC_RELEASE);
        a830_sidecar_set_active_ubwc5(s->sid, false);
        a830BumpLayoutEpoch();
        gKernelBlitReq.targetSid = 0u;
        __atomic_store_n(&gKernelBlitReq.state, kKernelBlitIdle, __ATOMIC_RELEASE);
        wakeFeederThread();
        const uint64_t cnt = ++gKernelDecompressCount;
        if (cnt <= 16u || (cnt & 63u) == 0u) {
            const uint64_t us = (nowNs() - t0) / 1000ULL;
            IOLog("a830: ubwc5 A2D decompress sid=%u %ux%u fmt=%u in %llu us (total=%llu)\n",
                  s->sid, w, h, static_cast<uint32_t>(s->ubwc5Format),
                  static_cast<unsigned long long>(us), static_cast<unsigned long long>(cnt));
        }
    } else {
        IOLog("a830: ubwc5 A2D decompress FAILED sid=%u %ux%u state=%u\n",
              s->sid, w, h, __atomic_load_n(&gKernelBlitReq.state, __ATOMIC_ACQUIRE));
        if (__builtin_expect((__atomic_load_n(&gA830DbgMask, __ATOMIC_RELAXED) & kA830DbgFault) != 0u, 0)) {
            a830LogActiveSlotsSnapshot("ubwc5-decompress-failed");
        }
    }

    IOLockUnlock(gKernelBlitLock);
    return ok;
}

extern "C" void a830_dpu_restore_linear_after_ubwc5(void) {
    gDpuUbwc5PipeState.pipeActive = false;
    gDpuUbwc5PipeState.leaveCount++;
    if (!gDpuMmio.ensureMapped()) {
        return;
    }
    a830::hw::Sm8750DpuUbwc5Hw<K90DpuMmio> dpuHw(gDpuMmio);
    dpuHw.restoreLinearAfterUbwc5();
}

extern "C" void a830_dpu_quiesce_ubwc5(void) {
    gDpuUbwc5PipeState.pipeActive       = false;
    gDpuUbwc5PipeState.staticProgrammed = false;
    gDpuUbwc5PipeState.staticIs10Bit    = false;
    if (!gDpuMmio.ensureMapped()) {
        return;
    }
    // Called ONLY from fbd_quiesce() after linear splash scanout has latched,
    // restoring static UBWC/fetch & MDSS top registers to bootloader defaults before exit.
    a830::hw::Sm8750DpuUbwc5Hw<K90DpuMmio> dpuHw(gDpuMmio);
    dpuHw.quiesceUbwc5(gDpuUbwc5PipeState.bootMdssSaved,
                       gDpuUbwc5PipeState.bootMdssStatic,
                       gDpuUbwc5PipeState.bootMdssCtrl2,
                       gDpuUbwc5PipeState.bootMdssPred);
}

extern "C" void a830_dpu_log_ubwc5_latch(uint32_t iosurface_id,
                                         bool taken,
                                         uint32_t frames_before,
                                         uint32_t frames_after,
                                         uint32_t dpu_fsr,
                                         uint64_t fault_iova) {
    if (!gDpuMmio.ensureMapped()) {
        return;
    }
    const uint32_t b0 = a830::scanout::kMdpOffset + a830::scanout::kVig0Base;
    const uint32_t b1 = a830::scanout::kMdpOffset + a830::scanout::kVig1Base;
    const uint32_t err0 = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b0 + a830::scanout::sspp::kUbwcErrorStatus);
    const uint32_t err1 = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b1 + a830::scanout::sspp::kUbwcErrorStatus);
    const uint32_t fmt0 = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b0 + a830::scanout::sspp::kSrcFormat);
    const uint32_t op0  = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b0 + a830::scanout::sspp::kOpMode);
    const uint32_t op1  = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b1 + a830::scanout::sspp::kOpMode);
    const uint32_t ctl0 = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b0 + a830::scanout::sspp::kUbwcStaticCtrl);
    const uint32_t fch0 = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, b0 + a830::scanout::sspp::kFetchConfig);
    const uint32_t flsh = gDpuMmio.read32(a830::hw::MmioRegion::Mdss, a830::scanout::kMdpOffset + 0x15000u + a830::hw::dpu_reg::kCtlFlush);
    IOLog("a830: ubwc5 latch sid=%u taken=%u intf1=%u->%u(+%u) "
          "flips=%llu fast=%llu leaves=%llu "
          "vig0_ubwc_err=%#x vig1_ubwc_err=%#x dpu_fsr=%#x fault=%#llx "
          "rb(fmt=%#x op0=%#x op1=%#x ctrl=%#x fetch=%#x ctl_flush=%#x)\n",
          iosurface_id, taken ? 1u : 0u, frames_before, frames_after,
          frames_after - frames_before,
          static_cast<unsigned long long>(gDpuUbwc5PipeState.totalFlips),
          static_cast<unsigned long long>(gDpuUbwc5PipeState.fastFlips),
          static_cast<unsigned long long>(gDpuUbwc5PipeState.leaveCount),
          err0, err1, dpu_fsr, static_cast<unsigned long long>(fault_iova),
          fmt0, op0, op1, ctl0, fch0, flsh);
}
