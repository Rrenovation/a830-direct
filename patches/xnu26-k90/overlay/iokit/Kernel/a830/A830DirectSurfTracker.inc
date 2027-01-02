// SPDX-License-Identifier: MIT
// A830DirectSurfTracker.inc -- Surface cache-clean & dirty-page tracker (single-TU module).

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

