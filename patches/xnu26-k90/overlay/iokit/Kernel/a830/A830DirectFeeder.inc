// SPDX-License-Identifier: MIT
// A830DirectFeeder.inc -- Lock-free SPSC feeder, slot management, DCVS & cross-slot fences.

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
    return stillInflight;
}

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
                    if (retireFeederSlot(gFeederSlots[i], curNs, aoCache, freqCache, refreshAo)) {
                        anyInflight = true;
                    }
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
            const uint32_t kBlitStateAfter = __atomic_load_n(&gKernelBlitReq.state, __ATOMIC_ACQUIRE);
            if (kBlitStateAfter == kKernelBlitSubmitted || kBlitStateAfter == kKernelBlitClaimed ||
                kBlitStateAfter == kKernelBlitAbandoned) {
                anyInflight = true;
            }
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

