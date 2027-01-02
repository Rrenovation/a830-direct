// SPDX-License-Identifier: MIT
// A830DirectUserClient.inc -- A830DirectService/UserClient lifecycle, context & dispatch.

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
    if (hw.slot >= kMaxHwSlots || hw.timestamps_kva == 0ULL ||
        (hw.timestamps_kva & PAGE_MASK) != 0ULL || hw.timestamp_view == 0ULL) {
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
    IOMemoryDescriptor *hwTsMem = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(hw.timestamps_kva),
        PAGE_SIZE,
        static_cast<IOOptionBits>(kIODirectionInOut),
        kernel_task);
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

