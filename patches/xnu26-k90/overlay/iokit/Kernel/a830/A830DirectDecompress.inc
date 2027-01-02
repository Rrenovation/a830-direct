// SPDX-License-Identifier: MIT
// A830DirectDecompress.inc -- Single-IB1 dual-A2D UBWC5->Linear decompression state machine.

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
