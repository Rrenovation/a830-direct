// SPDX-License-Identifier: MIT
// A830DirectBoTable.inc -- BO table, deferred reap, handleBoAlloc/Free & IOSurface/Userptr import.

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

