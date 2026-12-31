// SPDX-License-Identifier: MIT
// A830DirectMetalDevice principal class implementation and resource factories.
#include "A830MetalCompileInternal.h"
#include "a830_ir3_mesa_bridge.h"

static uint64_t a830QueryProcessMemoryLimitBytes() {
    task_vm_info_data_t vmInfo{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO,
                  reinterpret_cast<task_info_t>(&vmInfo), &count) == KERN_SUCCESS) {
        if (count >= TASK_VM_INFO_REV4_COUNT &&
            vmInfo.limit_bytes_remaining > 0ULL &&
            vmInfo.limit_bytes_remaining < (1ULL << 48)) {
            return static_cast<uint64_t>(vmInfo.phys_footprint) + vmInfo.limit_bytes_remaining;
        }
    }
    return 0ULL;
}

@implementation A830DirectMetalDevice

+ (void)load {
    a830InstallSpecializationHooks();
}

+ (void)initialize {
    if (self == [A830DirectMetalDevice class]) {
        attachProtocolIfPresent(self, "MTLDevice");
        attachProtocolIfPresent(self, "MTLDeviceSPI");
        a830InstallSpecializationHooks();
    }
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port {
    attachProtocolIfPresent([self class], "MTLDeviceSPI");
    a830InstallSpecializationHooks();
    self = [super init];
    if (!self) return nil;

    auto &io = a830::iokit::api();
    _acceleratorService = port;
    if (_acceleratorService && io.loaded()) {
        if (io.retain) io.retain(_acceleratorService);
        if (io.getRegId) io.getRegId(_acceleratorService, &_registryID);
    }
    if (_registryID == 0ULL) _registryID = 0xA8300001ULL;

    // Disable CoreAnimation proprietary Apple lossless IOSurface compression in-process
    // so CA uses uncompressed linear surfaces (and our explicit SM8750 UBWC 5.0 path).
    CFPreferencesSetAppValue(CFSTR("CAEnableIOSurfaceCompression"), kCFBooleanFalse,
                             kCFPreferencesCurrentApplication);

    _targetArch.target  = 0ULL;
    _targetArch.version = 0u;
    _targetArch.name    = "a830direct";
    _allocatedBytes.store(0ULL, std::memory_order_relaxed);
    _primaryNextFence.store(1ULL, std::memory_order_relaxed);
    _backingTable = [NSMapTable strongToWeakObjectsMapTable];

    // When instantiated directly via NSBundle (outside Metal's MTLAddDevice()),
    // _MTLDevice's init does not populate _limits, _featureQueries, or the GPU
    // family table. Invoke Apple's own _MTLDevice helpers idempotently so all
    // 64 limits (maxTextureWidth2D, maxArgumentBufferSamplerCount, etc.),
    // feature queries, and supportsFamily: match featureProfile=4 identically!
    const bool needsManualInit = ![reinterpret_cast<id<MTLDevice>>(self) supportsFamily:MTLGPUFamilyApple1];
    if (needsManualInit) {
        const char *initSels[] = {
            "initLimits",
            "initFeatureQueries",
            "initGPUFamilySupport",
        };
        for (const char *sn : initSels) {
            SEL s = sel_getUid(sn);
            if ([self respondsToSelector:s]) {
                ((void (*)(id, SEL))objc_msgSend)(self, s);
            }
        }
    }

    // Open A830DirectService once per device; kernel grants RB0 by real display
    // entitlement (single-owner) and returns the task's authoritative XNU
    // phys_footprint Jetsam limit (works for BOTH apps AND system daemons!).
    const char *progName = getprogname();
    kern_return_t lastKr = KERN_SUCCESS;
    if (io.loaded()) {
        io_service_t svc = io.getService(0, io.matching("A830DirectService"));
        if (svc) {
            lastKr = io.open(svc, mach_task_self(), 0, &_boConn);
            io.release(svc);
            if (_boConn) {
                A830CreateContextReq creq{};
                creq.flags      = A830_CTX_PRIO_NORMAL; // Kernel grants RB0 by real task entitlement
                creq.ring_slots = A830_SUBMIT_RING_SLOTS;
                A830CreateContextReply crep{};
                size_t crsz = sizeof(crep);
                kern_return_t kr = io.callStruct(_boConn, A830_METHOD_CREATE_CONTEXT, &creq, sizeof(creq), &crep, &crsz);
                lastKr = kr;
                if (kr == KERN_SUCCESS && crep.ctx_handle != 0u) {
                    _boCtxHandle = crep.ctx_handle;
                    _boCtxReply  = crep;
                }
                A830QueryCapsReply caps{};
                size_t capSz = sizeof(caps);
                if (io.callStruct(_boConn, A830_METHOD_QUERY_CAPS, nullptr, 0, &caps, &capSz) == KERN_SUCCESS) {
                    if ((caps.cap_flags & A830_CAP_GPU_COHERENT) != 0u) _gpuCoherent = YES;
                    if ((caps.cap_flags & A830_CAP_UBWC5) != 0u) _ubwc5Capable = YES;
                }
            }
        }
    }
    if (!_boConn || _boCtxHandle == 0u) {
        fprintf(stderr, "[A830DirectMetal] init FAIL prog=%s pid=%d conn=0x%x ctx=%u kr=0x%x\n",
                progName ? progName : "?", (int)getpid(), (unsigned)_boConn, _boCtxHandle, (unsigned)lastKr);
        return nil;
    }

    // Derive per-process memory budgets purely from XNU's authoritative Jetsam
    // phys_footprint limit (zero process-name special-casing!).
    const uint64_t kMemLim = static_cast<uint64_t>(_boCtxReply.memlimit_mb) << 20;
    _procMemLimitBytes = kMemLim ? kMemLim : a830QueryProcessMemoryLimitBytes();
    const bool tightMemBudget = (_procMemLimitBytes > 0ULL && _procMemLimitBytes <= (256ULL << 20));
    if (_procMemLimitBytes > 0ULL) {
        uint64_t bp = _procMemLimitBytes / 16ULL;
        if (bp < (4ULL << 20))   bp = (4ULL << 20);
        if (bp > (128ULL << 20)) bp = (128ULL << 20);
        _boPoolMaxBytes   = bp;
        _boPoolMaxEntries = (bp <= (16ULL << 20)) ? 32u : 384u;

        uint64_t ip = _procMemLimitBytes / 12ULL;
        if (ip < (8ULL << 20))  ip = (8ULL << 20);
        if (ip > (96ULL << 20)) ip = (96ULL << 20);
        _iosurfIdleMaxBytes   = ip;
        _iosurfIdleMaxEntries = (ip <= (16ULL << 20)) ? 4u : 32u;
    } else {
        _boPoolMaxBytes       = (192ULL << 20);
        _boPoolMaxEntries     = 384u;
        _iosurfIdleMaxBytes   = (128ULL << 20);
        _iosurfIdleMaxEntries = 32u;
    }
    _airIdleTeardownNs = tightMemBudget ? (5000ULL * 1000000ULL) : (60000ULL * 1000000ULL);

    // Initialize lock-striped Gen8 AIR compiler pool (lazy slot creation, idle reclaim)
    // + Seatbelt-sandbox-safe zero-mmap flock MetalPackStore (reused verbatim from Snapdragon-Hackintosh).
    const char *workersEnv = std::getenv("A830_AIR_COMPILER_WORKERS");
    const uint32_t poolWorkers = (workersEnv && workersEnv[0] != '\0')
        ? x1e_air_pool::AirCompilerPool<NmAirCompiler>::parseWorkerCount(workersEnv)
        : (tightMemBudget ? 1u : x1e_air_pool::AirCompilerPool<NmAirCompiler>::kDefaultWorkers);
    _airCompilerPoolReady = _airCompilerPool.init(poolWorkers, &a830AirPoolCreateCb, &a830AirPoolDestroyCb, nullptr) ? YES : NO;

    // Universal OS memory-pressure handler (WARN/CRITICAL purges BO pool, idle IOSurface cache & AIR workers)
    _memPressureSource = dispatch_source_create(
        DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
        DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
        a830AirCompileQueue());
    if (_memPressureSource) {
        __weak A830DirectMetalDevice *weakSelf = self;
        dispatch_source_set_event_handler(_memPressureSource, ^{
            A830DirectMetalDevice *strongSelf = weakSelf;
            if (!strongSelf || !strongSelf->_memPressureSource) return;
            const dispatch_source_memorypressure_flags_t fl =
                dispatch_source_get_data(strongSelf->_memPressureSource);
            [strongSelf a830HandleMemoryPressure:fl];
        });
        dispatch_resume(_memPressureSource);
    }

    std::string initialPackDir;
    const char *initialPackMode = "none";
    a830GetInitialAirCacheInfo(initialPackDir, &initialPackMode);
    if (!initialPackDir.empty()) {
        _airCacheDir = initialPackDir;
    }
    fprintf(stderr, "[A830DirectMetal] ready prog=%s pid=%d hwCtx=%u prio=%s coherent=%d memLim=%lluMiB cache=%s(%s) workers=%u\n",
            progName ? progName : "?", (int)getpid(), _boCtxReply.hw_ctx_id,
            (_boCtxReply.hw_ctx_id == 1u) ? "RB0" : "RB1", _gpuCoherent ? 1 : 0,
            static_cast<unsigned long long>(_procMemLimitBytes >> 20),
            initialPackMode,
            _airCacheDir.empty() ? "none" : _airCacheDir.c_str(),
            poolWorkers);
    return self;
}

- (void)a830HandleMemoryPressure:(dispatch_source_memorypressure_flags_t)flags {
    const bool critical = (flags & DISPATCH_MEMORYPRESSURE_CRITICAL) != 0u;
    // 1. Drain BO pool (100% on CRITICAL, 50% on WARN)
    std::vector<A830BoAllocation> evictBos;
    {
        std::lock_guard<std::mutex> g(_boPoolLock);
        const uint64_t targetBytes = critical ? 0ULL : (_boPoolBytes / 2ULL);
        while (!_boPool.empty() && _boPoolBytes > targetBytes) {
            A830BoAllocation old = _boPool.front();
            _boPool.erase(_boPool.begin());
            _boPoolBytes = (_boPoolBytes >= old.sizeBytes) ? (_boPoolBytes - old.sizeBytes) : 0ULL;
            evictBos.push_back(old);
        }
    }
    for (auto &bo : evictBos) a830FreeBo(_boConn, _boCtxHandle, bo);

    // 2. Drain idle IOSurface cache entries (all idle on CRITICAL, non-UBWC5 idle on WARN)
    std::vector<A830CachedIOSurfaceEntry> evictSurfs;
    {
        std::lock_guard<std::mutex> g(_iosurfCacheLock);
        for (size_t i = _iosurfCache.size(); i > 0u; --i) {
            auto &e = _iosurfCache[i - 1u];
            if (e.liveRefs == 0u && (critical || !a830_mod_is_ubwc5(e.kernelLayout.modifier))) {
                evictSurfs.push_back(e);
                _iosurfCache.erase(_iosurfCache.begin() + static_cast<ptrdiff_t>(i - 1u));
            }
        }
    }
    for (auto &ev : evictSurfs) {
        a830FreeBo(_boConn, _boCtxHandle, ev.bo);
        if (ev.surf) CFRelease(ev.surf);
    }

    // 3. Reclaim idle AIR compiler workers & Mesa malloc zones
    if (_airCompilerPoolReady) {
        uint64_t rearmNs = 0ULL;
        (void)_airCompilerPool.teardownIdle(clock_gettime_nsec_np(CLOCK_UPTIME_RAW), 0ULL, &rearmNs);
    }
    malloc_zone_pressure_relief(nullptr, 0);
}

static inline uint64_t a830BoBucketSize(uint64_t alignedSize) {
    // 23 geometric size classes (4 KiB .. 32 MiB) so animating QuartzCore offscreen
    // blur/folder RTs (including full-screen 1206x2622 RGBA16F = 25.3 MiB) hit the BO pool ~99%.
    static constexpr uint64_t kBuckets[] = {
        4ULL << 10,   8ULL << 10,  16ULL << 10,  32ULL << 10,
        64ULL << 10,  96ULL << 10, 128ULL << 10, 192ULL << 10,
        256ULL << 10, 384ULL << 10, 512ULL << 10, 768ULL << 10,
        1ULL << 20,   1536ULL << 10, 2ULL << 20, 3ULL << 20,
        4ULL << 20,   6ULL << 20,   8ULL << 20,  12ULL << 20,
        16ULL << 20,  24ULL << 20,  32ULL << 20
    };
    for (uint64_t b : kBuckets) {
        if (alignedSize <= b) return b;
    }
    return alignedSize;
}

static inline uint32_t a830PoolKeyFlags(uint32_t flags) {
    // Kernel handleBoAlloc only distinguishes CPU_MAP and READ_ONLY; UBWC5 private RTs
    // and TILE6_3/Linear private RTs share identical physical GPU-only BOs.
    return flags & (A830_BO_CPU_MAP | A830_BO_READ_ONLY);
}

- (BOOL)a830AcquirePooledBo:(uint64_t)sizeBytes
                      flags:(uint32_t)flags
                       conn:(io_connect_t)conn
                  ctxHandle:(uint32_t)ctxHandle
                   zeroInit:(BOOL)zeroInit
                      outBo:(A830BoAllocation *)outBo {
    if (!outBo) return NO;
    *outBo = A830BoAllocation{};
    const uint64_t alignedSize = (sizeBytes + 4095ULL) & ~4095ULL;
    if (alignedSize == 0ULL) return NO;
    const bool usePool = (conn == _boConn && ctxHandle == _boCtxHandle);
    const uint64_t bucketSize = usePool ? a830BoBucketSize(alignedSize) : alignedSize;
    const uint32_t poolFlags  = a830PoolKeyFlags(flags);

    auto tryPopFromPool = [&]() -> bool {
        std::lock_guard<std::mutex> g(_boPoolLock);
        size_t bestIdx = SIZE_MAX;
        uint64_t bestSz = UINT64_MAX;
        for (size_t i = _boPool.size(); i > 0; --i) {
            const A830BoAllocation &cand = _boPool[i - 1u];
            if (a830PoolKeyFlags(cand.allocFlags) == poolFlags &&
                cand.sizeBytes >= alignedSize &&
                cand.sizeBytes <= bucketSize) {
                if (cand.sizeBytes < bestSz) {
                    bestSz = cand.sizeBytes;
                    bestIdx = i - 1u;
                    if (bestSz == bucketSize) break;
                }
            }
        }
        if (bestIdx == SIZE_MAX) return false;
        *outBo = _boPool[bestIdx];
        _boPool.erase(_boPool.begin() + static_cast<ptrdiff_t>(bestIdx));
        _boPoolBytes = (_boPoolBytes >= outBo->sizeBytes) ? (_boPoolBytes - outBo->sizeBytes) : 0ULL;
        return true;
    };

    if (usePool) {
        bool hit = tryPopFromPool();
        if (!hit) {
            // Reclaim retired resources from primary queue BEFORE falling back to BO_ALLOC syscall,
            // so frame N's retired transient RTs recycle immediately into frame N+1!
            A830DirectMetalCommandQueue *pq = _primaryQueue;
            if (pq && [pq reapRetiredResources] > 0u) {
                hit = tryPopFromPool();
            }
        }
        if (hit) {
            if (zeroInit && outBo->cpuPtr) {
                std::memset(outBo->cpuPtr, 0, static_cast<size_t>(sizeBytes));
            }
            if (a830ProfEnabled()) gA830Prof.boPoolHits.fetch_add(1ULL, std::memory_order_relaxed);
            return YES;
        }
    }
    const uint64_t at0 = a830ProfEnabled() ? nowNs() : 0ULL;
    const bool ok = a830AllocBo(conn, ctxHandle, bucketSize, flags, *outBo);
    if (at0) {
        gA830Prof.boAllocCalls.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.boAllocNs.fetch_add(nowNs() - at0, std::memory_order_relaxed);
    }
    return ok ? YES : NO;
}

- (void)a830ReleasePooledBo:(A830BoAllocation &)bo
                       conn:(io_connect_t)conn
                  ctxHandle:(uint32_t)ctxHandle {
    if (bo.handle == 0ULL) return;
    static constexpr uint64_t kMaxSingleBoBytes = 32ULL << 20;  // 32 MiB (covers 1206x2622 RGBA16F)
    const uint64_t maxPoolBytes   = _boPoolMaxBytes;
    const size_t   maxPoolEntries = _boPoolMaxEntries;
    if (conn == _boConn && ctxHandle == _boCtxHandle &&
        bo.sizeBytes > 0ULL && bo.sizeBytes <= kMaxSingleBoBytes &&
        bo.sizeBytes <= maxPoolBytes) {
        std::vector<A830BoAllocation> evict;
        {
            std::lock_guard<std::mutex> g(_boPoolLock);
            while ((!_boPool.empty()) &&
                   (_boPool.size() >= maxPoolEntries || _boPoolBytes + bo.sizeBytes > maxPoolBytes)) {
                A830BoAllocation old = _boPool.front();
                _boPool.erase(_boPool.begin());
                _boPoolBytes = (_boPoolBytes >= old.sizeBytes) ? (_boPoolBytes - old.sizeBytes) : 0ULL;
                evict.push_back(old);
            }
            _boPool.push_back(bo);
            _boPoolBytes += bo.sizeBytes;
            bo = A830BoAllocation{};
        }
        for (auto &old : evict) {
            a830FreeBo(conn, ctxHandle, old);
        }
        return;
    }
    a830FreeBo(conn, ctxHandle, bo);
}

- (BOOL)a830AcquireIOSurfaceBo:(IOSurfaceRef)surface
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                         outBo:(A830BoAllocation *)outBo
                      outCached:(BOOL *)outCached {
    return [self a830AcquireIOSurfaceBo:surface conn:conn ctxHandle:ctxHandle
                                  flags:0u outBo:outBo outCached:outCached outLayout:nullptr];
}

- (BOOL)a830AcquireIOSurfaceBo:(IOSurfaceRef)surface
                          conn:(io_connect_t)conn
                     ctxHandle:(uint32_t)ctxHandle
                         flags:(uint32_t)importFlags
                         outBo:(A830BoAllocation *)outBo
                      outCached:(BOOL *)outCached
                      outLayout:(A830ImportedSurfaceLayout *)outLayout {
    if (outCached) *outCached = NO;
    if (outLayout) *outLayout = A830ImportedSurfaceLayout{};
    if (!surface || !outBo) return NO;
    static constexpr uint64_t kMaxCacheSingleBytes = 32ULL << 20; // 32 MiB
    const uint32_t sid = IOSurfaceGetID(surface);
    const uint64_t allocSz = static_cast<uint64_t>(IOSurfaceGetAllocSize(surface));
    if (conn != _boConn || ctxHandle != _boCtxHandle || sid == 0u || allocSz == 0ULL || allocSz > kMaxCacheSingleBytes) {
        return a830ImportIOSurfaceBo(conn, ctxHandle, surface, importFlags, *outBo, outLayout) ? YES : NO;
    }
    const bool reqLinear = (importFlags & A830_IMPORT_REQUIRE_LINEAR) != 0u;
    const uint32_t curEpoch = (_primaryQueue && _primaryQueue->_stat)
        ? __atomic_load_n(&_primaryQueue->_stat->layout_epoch, __ATOMIC_ACQUIRE)
        : 0u;
    {
        std::lock_guard<std::mutex> g(_iosurfCacheLock);
        for (auto &e : _iosurfCache) {
            if (e.surfId == sid && e.allocSize == allocSz) {
                if (curEpoch == 0u || e.observedLayoutEpoch != curEpoch) {
                    break; // Global layout_epoch changed -> refresh authoritative layout from kernel
                }
                if (reqLinear && a830_mod_is_ubwc5(e.kernelLayout.modifier)) {
                    break; // Caller requires linear -> let kernel decompress once
                }
                e.liveRefs++;
                e.lastUseSeq = ++_iosurfCacheSeq;
                *outBo = e.bo;
                if (outLayout) *outLayout = e.kernelLayout;
                if (outCached) *outCached = YES;
                return YES;
            }
        }
    }
    A830BoAllocation imported{};
    A830ImportedSurfaceLayout importedLayout{};
    if (!a830ImportIOSurfaceBo(conn, ctxHandle, surface, importFlags, imported, &importedLayout)) {
        return NO;
    }
    const uint32_t postEpoch = (_primaryQueue && _primaryQueue->_stat)
        ? __atomic_load_n(&_primaryQueue->_stat->layout_epoch, __ATOMIC_ACQUIRE)
        : curEpoch;
    std::vector<A830CachedIOSurfaceEntry> evicted;
    {
        std::lock_guard<std::mutex> g(_iosurfCacheLock);
        for (auto &e : _iosurfCache) {
            if (e.surfId == sid && e.allocSize == allocSz) {
                e.liveRefs++;
                e.lastUseSeq          = ++_iosurfCacheSeq;
                e.kernelLayout        = importedLayout;
                e.observedLayoutEpoch = postEpoch;
                *outBo = e.bo;
                if (outLayout) *outLayout = importedLayout;
                if (outCached) *outCached = YES;
                // Release our duplicate import outside the lock
                A830CachedIOSurfaceEntry dup{};
                dup.bo = imported;
                evicted.push_back(dup);
                goto finish_evict;
            }
        }
        CFRetain(surface);
        A830CachedIOSurfaceEntry entry{};
        entry.surfId              = sid;
        entry.allocSize           = allocSz;
        entry.surf                = surface;
        entry.bo                  = imported;
        entry.kernelLayout        = importedLayout;
        entry.observedLayoutEpoch = postEpoch;
        entry.liveRefs            = 1u;
        entry.lastUseSeq          = ++_iosurfCacheSeq;
        _iosurfCache.push_back(entry);
        *outBo = imported;
        if (outLayout) *outLayout = importedLayout;
        if (outCached) *outCached = YES;
        const size_t   maxIdleEntries = _iosurfIdleMaxEntries;
        const uint64_t maxIdleBytes   = _iosurfIdleMaxBytes;
        static constexpr size_t kMaxIdlePinnedUbwc5 = 8u;
        for (;;) {
            size_t idleCnt = 0u;
            uint64_t idleBytes = 0ULL;
            size_t oldestIdx = SIZE_MAX;
            uint64_t oldestSeq = UINT64_MAX;
            size_t pinnedIdleCnt = 0u;
            size_t oldestPinnedIdx = SIZE_MAX;
            uint64_t oldestPinnedSeq = UINT64_MAX;
            for (size_t i = 0u; i < _iosurfCache.size(); ++i) {
                if (_iosurfCache[i].liveRefs == 0u) {
                    if (a830_mod_cap_ubwc5(_iosurfCache[i].kernelLayout.modifier)) {
                        pinnedIdleCnt++;
                        if (_iosurfCache[i].lastUseSeq < oldestPinnedSeq) {
                            oldestPinnedSeq = _iosurfCache[i].lastUseSeq;
                            oldestPinnedIdx = i;
                        }
                    } else {
                        idleCnt++;
                        idleBytes += _iosurfCache[i].allocSize;
                        if (_iosurfCache[i].lastUseSeq < oldestSeq) {
                            oldestSeq = _iosurfCache[i].lastUseSeq;
                            oldestIdx = i;
                        }
                    }
                }
            }
            if ((idleCnt > maxIdleEntries || idleBytes > maxIdleBytes) && oldestIdx != SIZE_MAX) {
                evicted.push_back(_iosurfCache[oldestIdx]);
                _iosurfCache.erase(_iosurfCache.begin() + static_cast<ptrdiff_t>(oldestIdx));
            } else if (pinnedIdleCnt > kMaxIdlePinnedUbwc5 && oldestPinnedIdx != SIZE_MAX) {
                evicted.push_back(_iosurfCache[oldestPinnedIdx]);
                _iosurfCache.erase(_iosurfCache.begin() + static_cast<ptrdiff_t>(oldestPinnedIdx));
            } else {
                break;
            }
        }
    }
finish_evict:
    for (auto &ev : evicted) {
        a830FreeBo(conn, ctxHandle, ev.bo);
        if (ev.surf) CFRelease(ev.surf);
    }
    return YES;
}

- (BOOL)a830RefreshIOSurfaceLayout:(IOSurfaceRef)surface
                              conn:(io_connect_t)conn
                         ctxHandle:(uint32_t)ctxHandle
                         outLayout:(A830ImportedSurfaceLayout *)outLayout {
    if (outLayout) *outLayout = A830ImportedSurfaceLayout{};
    if (!surface || !conn || !ctxHandle) return NO;
    const uint32_t sid = IOSurfaceGetID(surface);
    const uint64_t allocSz = static_cast<uint64_t>(IOSurfaceGetAllocSize(surface));
    const uint32_t curEpoch = (_primaryQueue && _primaryQueue->_stat)
        ? __atomic_load_n(&_primaryQueue->_stat->layout_epoch, __ATOMIC_ACQUIRE)
        : 0u;
    if (curEpoch != 0u) {
        std::lock_guard<std::mutex> g(_iosurfCacheLock);
        for (const auto &e : _iosurfCache) {
            if (e.surfId == sid && e.allocSize == allocSz && e.observedLayoutEpoch == curEpoch) {
                if (outLayout) *outLayout = e.kernelLayout;
                return YES;
            }
        }
    }
    A830BoAllocation dupBo{};
    A830ImportedSurfaceLayout freshLayout{};
    if (!a830ImportIOSurfaceBo(conn, ctxHandle, surface, 0u, dupBo, &freshLayout)) {
        return NO;
    }
    const uint32_t postEpoch = (_primaryQueue && _primaryQueue->_stat)
        ? __atomic_load_n(&_primaryQueue->_stat->layout_epoch, __ATOMIC_ACQUIRE)
        : curEpoch;
    {
        std::lock_guard<std::mutex> g(_iosurfCacheLock);
        for (auto &e : _iosurfCache) {
            if (e.surfId == sid && e.allocSize == allocSz) {
                e.kernelLayout        = freshLayout;
                e.observedLayoutEpoch = postEpoch;
                break;
            }
        }
    }
    a830FreeBo(conn, ctxHandle, dupBo);
    if (outLayout) *outLayout = freshLayout;
    return YES;
}

- (void)a830ReleaseIOSurfaceBo:(uint32_t)surfId handle:(uint64_t)boHandle {
    if (surfId == 0u || boHandle == 0ULL) return;
    const size_t   maxIdleEntries = (_iosurfIdleMaxEntries > 8u) ? (_iosurfIdleMaxEntries - 8u) : _iosurfIdleMaxEntries;
    const uint64_t maxIdleBytes   = _iosurfIdleMaxBytes;
    static constexpr size_t kMaxIdlePinnedUbwc5 = 8u;
    std::vector<A830CachedIOSurfaceEntry> evicted;
    {
        std::lock_guard<std::mutex> g(_iosurfCacheLock);
        for (auto &e : _iosurfCache) {
            if (e.surfId == surfId && e.bo.handle == boHandle) {
                if (e.liveRefs > 0u) e.liveRefs--;
                e.lastUseSeq = ++_iosurfCacheSeq;
                break;
            }
        }
        for (;;) {
            size_t idleCnt = 0u;
            uint64_t idleBytes = 0ULL;
            size_t oldestIdx = SIZE_MAX;
            uint64_t oldestSeq = UINT64_MAX;
            size_t pinnedIdleCnt = 0u;
            size_t oldestPinnedIdx = SIZE_MAX;
            uint64_t oldestPinnedSeq = UINT64_MAX;
            for (size_t i = 0u; i < _iosurfCache.size(); ++i) {
                if (_iosurfCache[i].liveRefs == 0u) {
                    if (a830_mod_cap_ubwc5(_iosurfCache[i].kernelLayout.modifier)) {
                        pinnedIdleCnt++;
                        if (_iosurfCache[i].lastUseSeq < oldestPinnedSeq) {
                            oldestPinnedSeq = _iosurfCache[i].lastUseSeq;
                            oldestPinnedIdx = i;
                        }
                    } else {
                        idleCnt++;
                        idleBytes += _iosurfCache[i].allocSize;
                        if (_iosurfCache[i].lastUseSeq < oldestSeq) {
                            oldestSeq = _iosurfCache[i].lastUseSeq;
                            oldestIdx = i;
                        }
                    }
                }
            }
            if ((idleCnt > maxIdleEntries || idleBytes > maxIdleBytes) && oldestIdx != SIZE_MAX) {
                evicted.push_back(_iosurfCache[oldestIdx]);
                _iosurfCache.erase(_iosurfCache.begin() + static_cast<ptrdiff_t>(oldestIdx));
            } else if (pinnedIdleCnt > kMaxIdlePinnedUbwc5 && oldestPinnedIdx != SIZE_MAX) {
                evicted.push_back(_iosurfCache[oldestPinnedIdx]);
                _iosurfCache.erase(_iosurfCache.begin() + static_cast<ptrdiff_t>(oldestPinnedIdx));
            } else {
                break;
            }
        }
    }
    for (auto &ev : evicted) {
        a830FreeBo(_boConn, _boCtxHandle, ev.bo);
        if (ev.surf) CFRelease(ev.surf);
    }
}

- (BOOL)a830AllocEventSlotOutIova:(uint64_t *)outIova outCpuPtr:(uint64_t **)outCpu outSlotId:(uint32_t *)outId {
    if (!outIova || !outCpu || !outId) return NO;
    *outIova = 0ULL;
    *outCpu = nullptr;
    *outId = UINT32_MAX;

    std::lock_guard<std::mutex> lk(_eventSlotLock);
    if (!_eventFreeSlots.empty()) {
        const uint32_t slotId = _eventFreeSlots.back();
        _eventFreeSlots.pop_back();
        const uint32_t slabIdx = slotId / 64u;
        const uint32_t slotOff = slotId % 64u;
        if (slabIdx >= _eventSlabs.size()) return NO;
        auto &slab = _eventSlabs[slabIdx];
        if (!slab.bo.cpuPtr || !slab.bo.iova) return NO;
        slab.usedMask |= (1ULL << slotOff);
        uint64_t *cpu = reinterpret_cast<uint64_t *>(
            reinterpret_cast<uint8_t *>(slab.bo.cpuPtr) + static_cast<uint64_t>(slotOff) * 64ULL);
        __atomic_store_n(cpu, 0ULL, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        *outIova = slab.bo.iova + static_cast<uint64_t>(slotOff) * 64ULL;
        *outCpu = cpu;
        *outId = slotId;
        return YES;
    }

    A830BoAllocation bo{};
    if (!a830AllocBo(_boConn, _boCtxHandle, 4096ULL, A830_BO_CPU_MAP, bo) || !bo.cpuPtr || !bo.iova) {
        a830FreeBo(_boConn, _boCtxHandle, bo);
        return NO;
    }
    std::memset(bo.cpuPtr, 0, 4096u);
    A830EventSlab slab{};
    slab.bo = bo;
    slab.usedMask = 1ULL;
    const uint32_t slabIdx = static_cast<uint32_t>(_eventSlabs.size());
    _eventSlabs.push_back(slab);
    for (uint32_t s = 63u; s >= 1u; --s) {
        _eventFreeSlots.push_back(slabIdx * 64u + s);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *outIova = bo.iova;
    *outCpu = reinterpret_cast<uint64_t *>(bo.cpuPtr);
    *outId = slabIdx * 64u;
    return YES;
}

- (void)a830FreeEventSlot:(uint32_t)slotId {
    if (slotId == UINT32_MAX) return;
    std::lock_guard<std::mutex> lk(_eventSlotLock);
    const uint32_t slabIdx = slotId / 64u;
    const uint32_t slotOff = slotId % 64u;
    if (slabIdx >= _eventSlabs.size()) return;
    auto &slab = _eventSlabs[slabIdx];
    const uint64_t bit = (1ULL << slotOff);
    if ((slab.usedMask & bit) == 0ULL) return;
    if (slab.bo.cpuPtr) {
        uint64_t *cpu = reinterpret_cast<uint64_t *>(
            reinterpret_cast<uint8_t *>(slab.bo.cpuPtr) + static_cast<uint64_t>(slotOff) * 64ULL);
        __atomic_store_n(cpu, 0ULL, __ATOMIC_RELAXED);
    }
    slab.usedMask &= ~bit;
    _eventFreeSlots.push_back(slotId);
}

- (void)dealloc {
    if (_memPressureSource) {
        dispatch_source_cancel(_memPressureSource);
        _memPressureSource = nil;
    }
    {
        std::vector<A830CachedIOSurfaceEntry> drainIso;
        {
            std::lock_guard<std::mutex> g(_iosurfCacheLock);
            drainIso.swap(_iosurfCache);
        }
        for (auto &ev : drainIso) {
            a830FreeBo(_boConn, _boCtxHandle, ev.bo);
            if (ev.surf) CFRelease(ev.surf);
        }
    }
    {
        std::vector<A830BoAllocation> drain;
        {
            std::lock_guard<std::mutex> g(_boPoolLock);
            drain.swap(_boPool);
            _boPoolBytes = 0ULL;
        }
        for (auto &bo : drain) {
            a830FreeBo(_boConn, _boCtxHandle, bo);
        }
    }
    {
        std::lock_guard<std::mutex> g(_yuvPipeLock);
        for (int i = 0; i < 2; ++i) {
            if (_yuvPipelines[i].shaderBo.handle != 0ULL) {
                a830FreeBo(_boConn, _boCtxHandle, _yuvPipelines[i].shaderBo);
                _yuvPipelines[i].shaderBo = A830BoAllocation{};
            }
            _yuvPipelines[i].ready = false;
        }
    }
    {
        std::vector<A830EventSlab> slabs;
        {
            std::lock_guard<std::mutex> g(_eventSlotLock);
            slabs.swap(_eventSlabs);
            _eventFreeSlots.clear();
        }
        for (auto &s : slabs) {
            if (s.bo.handle != 0ULL) a830FreeBo(_boConn, _boCtxHandle, s.bo);
        }
    }
    auto &io = a830::iokit::api();
    if (_airCompilerPoolReady) {
        _airCompilerPool.shutdown();
        _airCompilerPoolReady = NO;
    }
    if (_boConn && io.loaded()) {
        if (_boCtxHandle) {
            A830DestroyContextReq dreq{ _boCtxHandle, 0u };
            io.callStruct(_boConn, A830_METHOD_DESTROY_CONTEXT, &dreq, sizeof(dreq), nullptr, nullptr);
            _boCtxHandle = 0u;
        }
        io.close(_boConn);
        _boConn = 0;
    }
    if (_acceleratorService && io.loaded()) {
        io.release(_acceleratorService);
        _acceleratorService = 0;
    }
}

- (io_connect_t)boConnection        { return _boConn; }
- (uint32_t)boContextHandle         { return _boCtxHandle; }

- (BOOL)tryAdoptPrimaryContext:(A830CreateContextReply *)outReply forQueue:(A830DirectMetalCommandQueue *)q {
    std::lock_guard<std::mutex> g(_ctxAdoptLock);
    if (_boCtxHandle == 0u || _primaryCtxAdopted) return NO;
    _primaryCtxAdopted = YES;
    _primaryQueue = q;
    if (outReply) *outReply = _boCtxReply;
    return YES;
}

- (void)releasePrimaryContextForQueue:(A830DirectMetalCommandQueue *)q {
    std::lock_guard<std::mutex> g(_ctxAdoptLock);
    if (_primaryQueue == q || _primaryQueue == nil) {
        _primaryCtxAdopted = NO;
        _primaryQueue = nil;
    }
}

- (A830DirectMetalCommandQueue *)primaryQueue {
    std::lock_guard<std::mutex> g(_ctxAdoptLock);
    return _primaryQueue;
}

- (A830TextureBacking *)a830AcquireCpuBackingForKey:(uint64_t)key
                                        adapterKind:(A830TextureAdapterKind)kind
                                          iosurface:(IOSurfaceRef)surface
                                              plane:(NSUInteger)plane
                                              width:(NSUInteger)w
                                             height:(NSUInteger)h
                                        bytesPerRow:(NSUInteger)bpr
                                             rawBpr:(NSUInteger)rawBpr
                                     rawPlaneOffset:(uint64_t)rawPlaneOff
                                       plane1Offset:(uint64_t)p1Off
                                          plane1Bpr:(uint32_t)p1Bpr
                                       rawPlane1Bpr:(NSUInteger)rawP1Bpr
                                       plane1Height:(NSUInteger)p1H
                                        rgb2pFormat:(uint32_t)rgb2pFmt
                                               conn:(io_connect_t)conn
                                          ctxHandle:(uint32_t)ctxHandle {
    std::lock_guard<std::mutex> g(_backingLock);
    NSNumber *nsKey = @(key);
    A830TextureBacking *existing = [_backingTable objectForKey:nsKey];
    if (existing && existing->_iosurface == surface &&
        existing->_adapterKind == kind &&
        existing->_width == w && existing->_height == h &&
        existing->_bytesPerRow == bpr && existing->_rgb2pFormat == rgb2pFmt &&
        existing->_rawPlaneOffset == rawPlaneOff &&
        existing->_plane1Offset == p1Off && existing->_plane1BytesPerRow == p1Bpr &&
        existing->_plane1Height == p1H) {
        return existing;
    }
    const uint64_t p0Sz = static_cast<uint64_t>(bpr) * h;
    const uint64_t sz = (p1Off > 0ULL && p1Bpr > 0u && p1H > 0u)
        ? std::max<uint64_t>(p0Sz, p1Off + static_cast<uint64_t>(p1Bpr) * p1H)
        : p0Sz;
    A830BoAllocation bo{};
    if (!a830AllocBo(conn, ctxHandle, sz ? sz : 4096ULL, A830_BO_CPU_MAP, bo)) {
        return nil;
    }
    A830TextureBacking *bk = [A830TextureBacking new];
    bk->_device            = self;
    bk->_conn              = conn;
    bk->_ctxHandle         = ctxHandle;
    bk->_adapterKind       = kind;
    if (surface) CFRetain(surface);
    bk->_iosurface         = surface;
    bk->_iosurfacePlane    = plane;
    bk->_bo                = bo;
    bk->_ownsBo            = YES;
    bk->_width             = w;
    bk->_height            = h;
    bk->_depth             = 1;
    bk->_mipmapLevelCount  = 1;
    bk->_sampleCount       = 1;
    bk->_arrayLength       = 1;
    bk->_bytesPerRow       = bpr;
    bk->_linearPitch       = static_cast<uint32_t>(bpr);
    (void)a830_compute_linear_layout(static_cast<uint32_t>(w),
                                     static_cast<uint32_t>(h),
                                     4u, static_cast<uint32_t>(bpr), &bk->_layout);
    bk->_plane1Offset      = p1Off;
    bk->_plane1BytesPerRow = p1Bpr;
    bk->_plane1Height      = p1H;
    bk->_rawIosurfaceBpr   = rawBpr;
    bk->_rawPlane1Bpr      = rawP1Bpr;
    bk->_rawPlaneOffset    = rawPlaneOff;
    bk->_rgb2pFormat       = rgb2pFmt;
    bk->_lastSeed          = 0xFFFFFFFFu;
    bk->_gpuDirty          = NO;
    _allocatedBytes.fetch_add(bo.sizeBytes, std::memory_order_relaxed);
    [_backingTable setObject:bk forKey:nsKey];
    return bk;
}

- (BOOL)a830GetYuvToRgbPipeline10Bit:(BOOL)is10Bit
                             outDesc:(a830::gen8::ComputePipelineHwDesc *)outDesc {
    if (!outDesc) return NO;
    const int idx = is10Bit ? 1 : 0;
    std::lock_guard<std::mutex> g(_yuvPipeLock);
    auto &pipe = _yuvPipelines[idx];
    if (pipe.ready) {
        *outDesc = pipe.hwDesc;
        return YES;
    }
    if (pipe.failed || _boConn == 0 || _boCtxHandle == 0u) return NO;

    struct A830Ir3CompilerConfig cfg = a830_ir3_default_config();
    A830MesaIr3Context *ir3Ctx = a830_mesa_ir3_create(&cfg);
    if (!ir3Ctx) {
        pipe.failed = true;
        return NO;
    }
    struct A830MesaIr3Program prog{};
    const int32_t rc = a830_mesa_ir3_compile_yuv_to_rgb_compute(ir3Ctx, is10Bit ? true : false, false, &prog);
    a830_mesa_ir3_destroy(ir3Ctx);
    if (rc != A830_IR3_OK || !prog.base.isa_code || prog.base.isa_bytes == 0u) {
        fprintf(stderr, "[A830DirectMetal] GPU YUV->RGB shader compile FAIL (10bit=%d rc=%d)\n", idx, rc);
        a830_mesa_ir3_free_program(&prog);
        pipe.failed = true;
        return NO;
    }
    A830BoAllocation shaderBo{};
    if (!a830AllocBo(_boConn, _boCtxHandle, prog.base.isa_bytes, A830_BO_CPU_MAP, shaderBo) || !shaderBo.cpuPtr) {
        a830_mesa_ir3_free_program(&prog);
        pipe.failed = true;
        return NO;
    }
    std::memcpy(shaderBo.cpuPtr, prog.base.isa_code, prog.base.isa_bytes);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    a830::gen8::ComputePipelineHwDesc desc{};
    desc.shaderIova         = shaderBo.iova;
    desc.instrlenBlocks     = prog.base.instrlen_blocks ? prog.base.instrlen_blocks : 1u;
    desc.constlenVec4s      = std::max<uint32_t>(prog.base.constlen_vec4s, 5u);
    desc.maxFullReg         = prog.base.max_full_reg;
    desc.maxHalfReg         = prog.base.max_half_reg;
    desc.branchstack        = prog.branchstack;
    desc.sharedBytes        = prog.shared_size;
    desc.localIdRegId       = prog.local_id_regid;
    desc.wgIdRegId          = prog.wg_id_regid;
    desc.linearLocalIdRegId = prog.linear_local_id_regid;
    desc.earlyPreamble      = (prog.early_preamble != 0u);
    desc.mergedRegs         = (prog.mergedregs != 0u);
    a830_mesa_ir3_free_program(&prog);

    pipe.shaderBo = shaderBo;
    pipe.hwDesc   = desc;
    pipe.ready    = true;
    *outDesc      = desc;
    return YES;
}

- (A830TextureBacking *)a830AcquireGpuYuvBackingForKey:(uint64_t)key
                                             iosurface:(IOSurfaceRef)surface
                                         nmPixelFormat:(uint16_t)nmFmt
                                                 width:(NSUInteger)w
                                                height:(NSUInteger)h
                                                dstBpr:(NSUInteger)dstBpr
                                            plane0Off:(uint64_t)p0Off
                                             rawP0Bpr:(NSUInteger)rawP0Bpr
                                            plane1Off:(uint64_t)p1Off
                                             rawP1Bpr:(NSUInteger)rawP1Bpr
                                          plane1Width:(NSUInteger)p1W
                                         plane1Height:(NSUInteger)p1H
                                              is10Bit:(BOOL)is10Bit
                                            fullRange:(BOOL)fullRange
                                            ituMatrix:(uint32_t)ituMatrix
                                                 conn:(io_connect_t)conn
                                            ctxHandle:(uint32_t)ctxHandle {
    std::lock_guard<std::mutex> g(_backingLock);
    NSNumber *nsKey = @(key);
    A830TextureBacking *existing = [_backingTable objectForKey:nsKey];
    if (existing && existing->_iosurface == surface &&
        existing->_adapterKind == A830TextureAdapterGpuYuvToRgb &&
        existing->_nmPixelFormat == nmFmt &&
        existing->_width == w && existing->_height == h &&
        existing->_bytesPerRow == dstBpr &&
        existing->_rawPlaneOffset == p0Off && existing->_physPlane1Offset == p1Off &&
        existing->_rawIosurfaceBpr == rawP0Bpr && existing->_rawPlane1Bpr == rawP1Bpr) {
        return existing;
    }
    A830BoAllocation physBo{};
    BOOL physCached = NO;
    if (![self a830AcquireIOSurfaceBo:surface conn:conn ctxHandle:ctxHandle
                                flags:A830_IMPORT_REQUIRE_LINEAR
                                outBo:&physBo outCached:&physCached outLayout:nullptr]) {
        return nil;
    }
    const uint64_t dstSz = static_cast<uint64_t>(dstBpr) * h;
    A830BoAllocation rgbBo{};
    if (![self a830AcquirePooledBo:(dstSz ? dstSz : 4096ULL) flags:0u
                              conn:conn ctxHandle:ctxHandle zeroInit:NO outBo:&rgbBo]) {
        if (physCached) [self a830ReleaseIOSurfaceBo:IOSurfaceGetID(surface) handle:physBo.handle];
        else a830FreeBo(conn, ctxHandle, physBo);
        return nil;
    }
    A830TextureBacking *bk = [A830TextureBacking new];
    bk->_device                   = self;
    bk->_conn                     = conn;
    bk->_ctxHandle                = ctxHandle;
    bk->_adapterKind              = A830TextureAdapterGpuYuvToRgb;
    if (surface) CFRetain(surface);
    bk->_iosurface                = surface;
    bk->_iosurfacePlane           = 0;
    bk->_bo                       = rgbBo;
    bk->_ownsBo                   = YES;
    bk->_physBo                   = physBo;
    bk->_physUsesCachedIOSurfaceBo = physCached;
    bk->_physCachedIOSurfaceId    = surface ? IOSurfaceGetID(surface) : 0u;
    bk->_width                    = w;
    bk->_height                   = h;
    bk->_depth                    = 1;
    bk->_mipmapLevelCount         = 1;
    bk->_sampleCount              = 1;
    bk->_arrayLength              = 1;
    bk->_bytesPerRow              = dstBpr;
    bk->_linearPitch              = static_cast<uint32_t>(dstBpr);
    (void)a830_compute_linear_layout(static_cast<uint32_t>(w),
                                     static_cast<uint32_t>(h),
                                     is10Bit ? 8u : 4u, static_cast<uint32_t>(dstBpr), &bk->_layout);
    bk->_nmPixelFormat            = nmFmt;
    bk->_plane1Offset             = 0ULL;
    bk->_plane1BytesPerRow        = 0u;
    bk->_rawPlaneOffset           = p0Off;
    bk->_physPlane1Offset         = p1Off;
    bk->_rawIosurfaceBpr          = rawP0Bpr;
    bk->_rawPlane1Bpr             = rawP1Bpr;
    bk->_yuvPlane1Width           = p1W;
    bk->_plane1Height             = p1H;
    bk->_yuvIs10Bit               = is10Bit;
    bk->_yuvFullRange             = fullRange;
    bk->_yuvMatrix                = ituMatrix;
    bk->_lastSeed                 = 0xFFFFFFFFu;
    bk->_gpuDirty                 = NO;
    _allocatedBytes.fetch_add(rgbBo.sizeBytes, std::memory_order_relaxed);
    [_backingTable setObject:bk forKey:nsKey];
    return bk;
}

- (A830TextureBacking *)a830AcquireRotatedBackingForKey:(uint64_t)key
                                              iosurface:(IOSurfaceRef)surface
                                                  plane:(NSUInteger)plane
                                               rotation:(NSUInteger)rotation
                                          nmPixelFormat:(uint16_t)nmFmt
                                           logicalWidth:(NSUInteger)logicalW
                                          logicalHeight:(NSUInteger)logicalH
                                            logicalBpr:(NSUInteger)logicalBpr
                                              physWidth:(NSUInteger)physW
                                             physHeight:(NSUInteger)physH
                                                physBpr:(NSUInteger)physBpr
                                            physPlaneOff:(uint64_t)physPlaneOff
                                                   conn:(io_connect_t)conn
                                              ctxHandle:(uint32_t)ctxHandle {
    std::lock_guard<std::mutex> g(_backingLock);
    NSNumber *nsKey = @(key);
    A830TextureBacking *existing = [_backingTable objectForKey:nsKey];
    if (existing && existing->_adapterKind == A830TextureAdapterGpuRotate &&
        existing->_rotation == rotation && existing->_nmPixelFormat == nmFmt &&
        existing->_width == logicalW && existing->_height == logicalH &&
        existing->_physWidth == physW && existing->_physHeight == physH &&
        existing->_physBytesPerRow == physBpr) {
        return existing;
    }
    A830BoAllocation physBo{};
    BOOL physCached = NO;
    if (![self a830AcquireIOSurfaceBo:surface conn:conn ctxHandle:ctxHandle
                                flags:A830_IMPORT_REQUIRE_LINEAR
                                outBo:&physBo outCached:&physCached outLayout:nullptr]) {
        return nil;
    }
    if (physPlaneOff > 0ULL && physPlaneOff < physBo.sizeBytes) {
        physBo.iova      += physPlaneOff;
        physBo.sizeBytes -= physPlaneOff;
    }
    const uint64_t logicalSz = static_cast<uint64_t>(logicalBpr) * logicalH;
    A830BoAllocation logicalBo{};
    if (![self a830AcquirePooledBo:(logicalSz ? logicalSz : 4096ULL) flags:0u
                              conn:conn ctxHandle:ctxHandle zeroInit:NO outBo:&logicalBo]) {
        if (physCached) [self a830ReleaseIOSurfaceBo:IOSurfaceGetID(surface) handle:physBo.handle];
        else a830FreeBo(conn, ctxHandle, physBo);
        return nil;
    }
    A830TextureBacking *bk = [A830TextureBacking new];
    bk->_device                   = self;
    bk->_conn                     = conn;
    bk->_ctxHandle                = ctxHandle;
    bk->_adapterKind              = A830TextureAdapterGpuRotate;
    if (surface) CFRetain(surface);
    bk->_iosurface                = surface;
    bk->_iosurfacePlane           = plane;
    bk->_bo                       = logicalBo;
    bk->_ownsBo                   = YES;
    bk->_width                    = logicalW;
    bk->_height                   = logicalH;
    bk->_depth                    = 1;
    bk->_mipmapLevelCount         = 1;
    bk->_sampleCount              = 1;
    bk->_arrayLength              = 1;
    bk->_bytesPerRow              = logicalBpr;
    bk->_linearPitch              = static_cast<uint32_t>(logicalBpr);
    (void)a830_compute_linear_layout(static_cast<uint32_t>(logicalW),
                                     static_cast<uint32_t>(logicalH),
                                     4u, static_cast<uint32_t>(logicalBpr), &bk->_layout);
    bk->_rotation                 = rotation;
    bk->_nmPixelFormat            = nmFmt;
    bk->_physBo                   = physBo;
    bk->_physUsesCachedIOSurfaceBo = physCached;
    bk->_physCachedIOSurfaceId    = physCached ? IOSurfaceGetID(surface) : 0u;
    bk->_physWidth                = physW;
    bk->_physHeight               = physH;
    bk->_physBytesPerRow          = physBpr;
    _allocatedBytes.fetch_add(logicalBo.sizeBytes, std::memory_order_relaxed);
    [_backingTable setObject:bk forKey:nsKey];
    return bk;
}

// ---- Mandatory iOS 26 Metal.framework SPI & Identity ----
- (NSString *)name                  { return @"Adreno 830v2 (A830Direct Native)"; }
- (uint64_t)registryID              { return _registryID; }
- (const A830TargetDeviceArch *)targetDeviceInfo { return &_targetArch; }
- (NSUInteger)featureProfile        { return 4; } // Verified against iOS 26 _MTLDevice profile table

- (BOOL)hasUnifiedMemory            { return YES; }
- (BOOL)isLowPower                  { return NO; }
- (BOOL)isHeadless                  { return NO; }
- (BOOL)isRemovable                 { return NO; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)supportsMemorylessRenderTargets { return YES; }
- (BOOL)supportsSampleCount:(NSUInteger)cnt {
    if (cnt == 1) return YES;
    return (cnt == 4 && std::getenv("A830_MSAA") != nullptr) ? YES : NO;
}
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)cnt { return (cnt <= 1); }
- (BOOL)supportPriorityBand { return NO; }
- (uint64_t)singleFPConfig { return 0; }
- (uint64_t)halfFPConfig   { return 0; }
- (uint64_t)doubleFPConfig { return 0; }
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)t pixelFormat:(MTLPixelFormat)f sampleCount:(NSUInteger)s {
    (void)t; (void)f; (void)s; return MTLSizeMake(0, 0, 0);
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)t pixelFormat:(MTLPixelFormat)f sampleCount:(NSUInteger)s sparsePageSize:(NSInteger)p {
    (void)t; (void)f; (void)s; (void)p; return MTLSizeMake(0, 0, 0);
}
- (id<MTLFence>)newFence { return nil; }
- (id)newResourceGroupFromResources:(const id *)resources count:(NSUInteger)count { (void)resources; (void)count; return nil; }
- (id<MTLTexture>)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)descriptor { (void)descriptor; return nil; }
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor error:(NSError **)error {
    (void)descriptor;
    if (error) {
        *error = [NSError errorWithDomain:@"A830DirectMetal" code:1
                                 userInfo:@{NSLocalizedDescriptionKey: @"A830DirectMetal uses Format-v3 Gen8 ir3 cache instead of Apple binary archives"}];
    }
    return nil;
}
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)d maxCommandCount:(NSUInteger)c options:(MTLResourceOptions)o { (void)d; (void)c; (void)o; return nil; }
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)d maxCount:(NSUInteger)c options:(MTLResourceOptions)o { (void)d; (void)c; (void)o; return nil; }
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)b { (void)b; return nil; }
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)b  { (void)b; return nil; }
- (id)newIndirectArgumentBufferLayoutWithStructType:(id)t { (void)t; return nil; }
- (id)newVisibleFunctionTableWithDescriptor:(id)d { (void)d; return nil; }
- (id)newIntersectionFunctionTableWithDescriptor:(id)d { (void)d; return nil; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size { (void)size; return nil; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size resourceIndex:(NSUInteger)idx { (void)size; (void)idx; return nil; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size withDescriptor:(id)d { (void)size; (void)d; return nil; }
- (id)newAccelerationStructureWithBuffer:(id)b offset:(NSUInteger)off { (void)b; (void)off; return nil; }
- (id)newAccelerationStructureWithBuffer:(id)b offset:(NSUInteger)off resourceIndex:(NSUInteger)idx { (void)b; (void)off; (void)idx; return nil; }
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size { (void)size; return MTLSizeAndAlign{0, 0}; }

// ---- Texture Layout & BytesNoCopy (ImageIO / RenderBox ATX/ASTC) ----
- (id)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)descriptor isHeapOrBufferBacked:(BOOL)backed {
    (void)backed;
    return a830CreateTextureLayout(descriptor);
}

- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)bytes
                                     length:(NSUInteger)length
                                 descriptor:(MTLTextureDescriptor *)descriptor
                                deallocator:(void (^)(void *, NSUInteger))deallocator {
    A830DirectMetalTextureLayout *layout = a830CreateTextureLayout(descriptor);
    const MTLTextureUsage usage = descriptor ? descriptor.usage : 0;
    if (!bytes || !layout ||
        (usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) ||
        (length != 0 && length < layout->_size)) {
        static std::atomic<uint32_t> sNoCopyRefuse{0u};
        if (sNoCopyRefuse.fetch_add(1u, std::memory_order_relaxed) < 8u) {
            fprintf(stderr, "[A830DirectMetal] newTexNoCopy REFUSE fmt=%lu %lux%lu usage=0x%lx len=%lu laySz=%lu\n",
                    descriptor ? (unsigned long)descriptor.pixelFormat : 0UL,
                    descriptor ? (unsigned long)descriptor.width : 0UL,
                    descriptor ? (unsigned long)descriptor.height : 0UL,
                    (unsigned long)usage, (unsigned long)length,
                    layout ? (unsigned long)layout->_size : 0UL);
        }
        return nil;
    }
    id<MTLTexture> tex = [self newTextureWithDescriptor:descriptor];
    if (!tex) return nil;
    for (NSUInteger slice = 0; slice < layout->_slices; ++slice) {
        for (NSUInteger level = 0; level < layout->_levels; ++level) {
            MTLRegion region = MTLRegionMake3D(0, 0, 0,
                                               a830LayoutExtent(layout->_width, level),
                                               a830LayoutExtent(layout->_height, level),
                                               a830LayoutExtent(layout->_depth, level));
            [tex replaceRegion:region
                   mipmapLevel:level
                         slice:slice
                     withBytes:reinterpret_cast<const uint8_t *>(bytes) + a830LayoutOffset(layout, slice, level)
                   bytesPerRow:a830LayoutRowBytes(layout, level)
                 bytesPerImage:a830LayoutImgBytes(layout, level)];
        }
    }
    if (deallocator) {
        static char kA830NoCopyOwnerKey;
        NSData *owner = [[NSData alloc] initWithBytesNoCopy:bytes
                                                     length:(length ? length : layout->_size)
                                                deallocator:deallocator];
        objc_setAssociatedObject(tex, &kA830NoCopyOwnerKey, owner, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return tex;
}

// ---- Stitched Libraries (RenderBox / CoreImage MTLFunctionStitchingGraph) ----
- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor error:(NSError **)error {
    if (!descriptor) return nil;
    NSArray *functions = [descriptor respondsToSelector:@selector(functions)] ? [descriptor functions] : nil;
    NSArray *graphs = [descriptor respondsToSelector:@selector(functionGraphs)] ? [descriptor functionGraphs] : nil;
    NSMutableArray *made = [NSMutableArray array];
    for (id graph in graphs) {
        id outNode = [graph respondsToSelector:@selector(outputNode)] ? [graph outputNode] : nil;
        NSString *outName = (outNode && [outNode respondsToSelector:@selector(name)]) ? [outNode name] : nil;
        id outFn = nil;
        if (outName) {
            for (id f in functions) {
                if ([[f name] isEqualToString:outName]) { outFn = f; break; }
            }
        }
        if (outNode && !outFn) {
            if (error) {
                *error = [NSError errorWithDomain:@"A830DirectMetal" code:2
                                         userInfo:@{NSLocalizedDescriptionKey: @"stitched graph output function missing"}];
            }
            return nil;
        }
        A830DirectMetalStitchedFunction *sf =
            [[A830DirectMetalStitchedFunction alloc] initWithDevice:self graph:graph functions:functions output:outFn];
        if (sf) [made addObject:sf];
    }
    return reinterpret_cast<id<MTLLibrary>>([[A830DirectMetalStitchedLibrary alloc] initWithDevice:self functions:made]);
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                          destinationBinaryArchive:(id)archive
                                             error:(NSError **)error {
    (void)archive;
    return [self newLibraryWithStitchedDescriptor:descriptor error:error];
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptorSPI:(id)descriptor error:(NSError **)error {
    return [self newLibraryWithStitchedDescriptor:descriptor error:error];
}

- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                       completionHandler:(MTLNewLibraryCompletionHandler)completionHandler {
    NSError *err = nil;
    id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:descriptor error:&err];
    if (completionHandler) completionHandler(lib, err);
}

// ---- MPSKernelDAG Text Stitch Library (MPSGraph / MPSCore Conv2D / Uber-Shaders) ----
- (id<MTLLibrary>)newLibraryWithDAG:(NSString *)dag
                          functions:(NSArray<id<MTLFunction>> *)functions
                              error:(NSError **)error {
    if (!dag || ![dag isKindOfClass:[NSString class]] || dag.length == 0) {
        if (error) {
            *error = [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:3
                                     userInfo:@{NSLocalizedDescriptionKey: @"empty MPS DAG script"}];
        }
        return nil;
    }
    std::vector<a830::A830MpsDagGraph> parsed;
    std::string parseErr;
    const char *dagUtf8 = [dag UTF8String];
    if (!dagUtf8 || !a830::parseMpsDag(std::string(dagUtf8), parsed, parseErr)) {
        a830LogDiag("[A830DirectMetal] newLibraryWithDAG parse FAIL: %s",
                    parseErr.empty() ? "unknown" : parseErr.c_str());
        if (error) {
            *error = [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:3
                                     userInfo:@{NSLocalizedDescriptionKey: a830SafeNSString(parseErr.c_str(), @"MPS DAG parse failed")}];
        }
        return nil;
    }

    NSMutableDictionary<NSString *, id> *fnByName = [NSMutableDictionary dictionaryWithCapacity:functions.count];
    for (id f in functions) {
        NSString *nm = [f respondsToSelector:@selector(name)] ? [f name] : nil;
        if (nm && nm.length > 0) fnByName[nm] = f;
    }

    NSMutableArray *made = [NSMutableArray arrayWithCapacity:parsed.size()];
    for (auto &dg : parsed) {
        id outFn = nil;
        if (dg.outputNodeIndex < dg.nodes.size()) {
            NSString *cname = a830SafeNSString(dg.nodes[dg.outputNodeIndex].calleeName.c_str(), @"");
            outFn = fnByName[cname];
        }
        if (!outFn && functions.count > 0) {
            outFn = functions[0];
        }
        A830DirectMetalStitchedFunction *sf =
            [[A830DirectMetalStitchedFunction alloc] initWithDevice:self
                                                           dagGraph:std::move(dg)
                                                          functions:functions
                                                             output:outFn];
        if (sf) [made addObject:sf];
    }
    return reinterpret_cast<id<MTLLibrary>>([[A830DirectMetalStitchedLibrary alloc] initWithDevice:self functions:made]);
}

// ---- Heaps & Shared Events (QuartzCore / RenderBox) ----
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor {
    id<MTLHeap> h = reinterpret_cast<id<MTLHeap>>([[A830DirectMetalHeap alloc] initWithA830Device:self descriptor:descriptor]);
    if (std::getenv("A830_DEBUG_QC") != nullptr) {
        fprintf(stderr, "[A830Dbg] newHeap sz=%lu sm=%lu type=%lu -> %p\n",
                (unsigned long)descriptor.size, (unsigned long)descriptor.storageMode,
                (unsigned long)descriptor.type, (__bridge void *)h);
    }
    return h;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    (void)options;
    return MTLSizeAndAlign{ ((length ? length : 1u) + 255u) & ~NSUInteger(255u), 256u };
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc {
    if (!desc) return MTLSizeAndAlign{ 65536u, 65536u };
    const uint32_t bpp = pixelFormatBytesPerPixel(desc.pixelFormat);
    const NSUInteger w = desc.width ? desc.width : 1;
    const NSUInteger h = desc.height ? desc.height : 1;
    const NSUInteger d = desc.depth ? desc.depth : 1;
    const NSUInteger layers = (desc.arrayLength ? desc.arrayLength : 1) * (desc.sampleCount ? desc.sampleCount : 1);
    const NSUInteger row = (w * bpp + 63u) & ~NSUInteger(63u);
    const NSUInteger tot = row * h * d * layers;
    return MTLSizeAndAlign{ (tot + 65535u) & ~NSUInteger(65535u), 65536u };
}
- (id<MTLEvent>)newEvent {
    return reinterpret_cast<id<MTLEvent>>([[A830DirectMetalSharedEvent alloc] initWithA830Device:self]);
}
- (id<MTLSharedEvent>)newSharedEvent {
    return reinterpret_cast<id<MTLSharedEvent>>([[A830DirectMetalSharedEvent alloc] initWithA830Device:self]);
}
- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)handle {
    (void)handle;
    a830LogDiag("[A830DirectMetal] newSharedEventWithHandle unsupported cross-process shared handle: fail-fast nil");
    return nil;
}

- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(1024, 1024, 1024); }
- (NSUInteger)maxThreadgroupMemoryLength { return 32768; }
- (NSUInteger)maxBufferLength       { return 256ULL * 1024ULL * 1024ULL; }
- (NSUInteger)maxBufferLengthInternal { return 256ULL * 1024ULL * 1024ULL; }
- (uint64_t)recommendedMaxWorkingSetSize { return 1024ULL * 1024ULL * 1024ULL; }
- (NSUInteger)currentAllocatedSize  { return static_cast<NSUInteger>(_allocatedBytes.load(std::memory_order_relaxed)); }
- (NSUInteger)sharedMemorySize      { return 1024ULL * 1024ULL * 1024ULL; }
- (NSUInteger)dedicatedMemorySize   { return 0; }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)fmt {
    switch (fmt) {
    case MTLPixelFormatRG32Uint:
    case MTLPixelFormatRG32Sint:
    case MTLPixelFormatRG32Float:
    case MTLPixelFormatRGBA16Unorm:
    case MTLPixelFormatRGBA16Snorm:
    case MTLPixelFormatRGBA16Uint:
    case MTLPixelFormatRGBA16Sint:
    case MTLPixelFormatRGBA16Float:
        return 128;
    case MTLPixelFormatRGBA32Uint:
    case MTLPixelFormatRGBA32Sint:
    case MTLPixelFormatRGBA32Float:
        return 256;
    default:
        return 64;
    }
}
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)fmt {
    return [self minimumLinearTextureAlignmentForPixelFormat:fmt];
}
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes { return 16; }
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes { return 64; }
- (BOOL)metalAssertionsEnabled      { return _assertionsEnabled; }
- (void)setMetalAssertionsEnabled:(BOOL)v { _assertionsEnabled = v; }

// ---- Command Queues ----
- (id<MTLCommandQueue>)newCommandQueue {
    return reinterpret_cast<id<MTLCommandQueue>>([[A830DirectMetalCommandQueue alloc] initWithA830Device:self descriptor:nil]);
}
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {
    (void)count;
    return [self newCommandQueue];
}
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)desc {
    return reinterpret_cast<id<MTLCommandQueue>>([[A830DirectMetalCommandQueue alloc] initWithA830Device:self descriptor:desc]);
}

// ---- Buffers & Textures (A830DirectService Split-TTBR0 BOs) ----
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return reinterpret_cast<id<MTLBuffer>>([[A830DirectMetalBuffer alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle length:length options:options]);
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options {
    A830DirectMetalBuffer *buf = [[A830DirectMetalBuffer alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle length:length options:options zeroInit:(pointer == nullptr || length == 0)];
    if (buf && pointer && length > 0 && [buf contents]) {
        std::memcpy([buf contents], pointer, length);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
    return reinterpret_cast<id<MTLBuffer>>(buf);
}

- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer
                                   length:(NSUInteger)length
                                  options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *, NSUInteger))deallocator {
    if (!pointer || length == 0) return nil;
    if (_gpuCoherent) {
        A830DirectMetalBuffer *zbuf = [[A830DirectMetalBuffer alloc] initWithDevice:self
                                                                               conn:_boConn
                                                                          ctxHandle:_boCtxHandle
                                                                      noCopyPointer:pointer
                                                                             length:length
                                                                            options:options
                                                                        deallocator:deallocator];
        if (zbuf) {
            return reinterpret_cast<id<MTLBuffer>>(zbuf);
        }
    }
    a830LogDiag("[A830DirectMetal] newBufferWithBytesNoCopy FAIL-FAST: importUserptr failed ptr=%p len=%lu coherent=%d",
                pointer, (unsigned long)length, _gpuCoherent ? 1 : 0);
    return nil;
}

- (id<MTLBuffer>)newBufferWithIOSurface:(IOSurfaceRef)surface {
    return reinterpret_cast<id<MTLBuffer>>([[A830DirectMetalBuffer alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle iosurface:surface]);
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    id<MTLTexture> t = reinterpret_cast<id<MTLTexture>>([[A830DirectMetalTexture alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle descriptor:desc iosurface:nullptr plane:0]);
    if (std::getenv("A830_DEBUG_QC") != nullptr) {
        fprintf(stderr, "[A830Dbg] newTex %lux%lu fmt=%lu type=%lu usage=0x%lx sm=%lu -> %p\n",
                (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.pixelFormat,
                (unsigned long)desc.textureType, (unsigned long)desc.usage, (unsigned long)desc.storageMode,
                (__bridge void *)t);
    }
    return t;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc
                                 iosurface:(IOSurfaceRef)iosurface
                                     plane:(NSUInteger)plane {
    id<MTLTexture> t = reinterpret_cast<id<MTLTexture>>([[A830DirectMetalTexture alloc] initWithDevice:self conn:_boConn ctxHandle:_boCtxHandle descriptor:desc iosurface:iosurface plane:plane]);
    if (std::getenv("A830_DEBUG_QC") != nullptr) {
        fprintf(stderr, "[A830Dbg] newTexIOSurf %lux%lu fmt=%lu plane=%lu surf=%p -> %p\n",
                (unsigned long)desc.width, (unsigned long)desc.height, (unsigned long)desc.pixelFormat,
                (unsigned long)plane, iosurface, (__bridge void *)t);
    }
    return t;
}

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)desc {
    A830DirectMetalSampler *s = [[A830DirectMetalSampler alloc] initWithDevice:reinterpret_cast<id<MTLDevice>>(self) samplerDescriptor:desc];
    if (s) {
        s->_device = self;
        NmA830SamplerDescParams sp{};
        auto mapAddr = [](MTLSamplerAddressMode m) -> uint32_t {
            switch (m) {
            case MTLSamplerAddressModeClampToEdge:         return NM_A740_ADDR_CLAMP_TO_EDGE;
            case MTLSamplerAddressModeMirrorClampToEdge:   return NM_A740_ADDR_MIRROR_CLAMP;
            case MTLSamplerAddressModeRepeat:              return NM_A740_ADDR_REPEAT;
            case MTLSamplerAddressModeMirrorRepeat:        return NM_A740_ADDR_MIRROR_REPEAT;
            case MTLSamplerAddressModeClampToZero:         return NM_A740_ADDR_CLAMP_TO_BORDER;
            case MTLSamplerAddressModeClampToBorderColor:  return NM_A740_ADDR_CLAMP_TO_BORDER;
            default:                                       return NM_A740_ADDR_CLAMP_TO_EDGE;
            }
        };
        const bool anyClampZero = (desc.sAddressMode == MTLSamplerAddressModeClampToZero ||
                                   desc.tAddressMode == MTLSamplerAddressModeClampToZero ||
                                   desc.rAddressMode == MTLSamplerAddressModeClampToZero);
        const uint32_t bc = (desc.borderColor == MTLSamplerBorderColorOpaqueWhite) ? NM_A740_BORDER_OPAQUE_WHITE :
                            (desc.borderColor == MTLSamplerBorderColorOpaqueBlack) ? NM_A740_BORDER_OPAQUE_BLACK :
                                                                                     NM_A740_BORDER_TRANSPARENT_BLACK;
        sp.min_filter          = (desc.minFilter == MTLSamplerMinMagFilterLinear) ? 1u : 0u;
        sp.mag_filter          = (desc.magFilter == MTLSamplerMinMagFilterLinear) ? 1u : 0u;
        sp.mip_filter          = (desc.mipFilter == MTLSamplerMipFilterLinear) ? 2u :
                                 (desc.mipFilter == MTLSamplerMipFilterNearest) ? 1u : 0u;
        sp.max_anisotropy      = desc.maxAnisotropy ? static_cast<uint32_t>(desc.maxAnisotropy) : 1u;
        sp.addr_s              = mapAddr(desc.sAddressMode);
        sp.addr_t              = mapAddr(desc.tAddressMode);
        sp.addr_r              = mapAddr(desc.rAddressMode);
        sp.border_color        = anyClampZero ? NM_A740_BORDER_TRANSPARENT_BLACK : bc;
        sp.compare_enable      = (desc.compareFunction != MTLCompareFunctionNever) ? 1u : 0u;
        sp.compare_func        = a830::pm4::mtlCompareFuncToNm(static_cast<uint32_t>(desc.compareFunction));
        sp.unnormalized_coords = desc.normalizedCoordinates ? 0u : 1u;
        sp.lod_min_clamp       = desc.lodMinClamp;
        sp.lod_max_clamp       = desc.lodMaxClamp;
        s->_params = sp;
        (void)nm_a830_pack_sampler_descriptor(&sp, s->_hwDesc);
    }
    return reinterpret_cast<id<MTLSamplerState>>(s);
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)desc {
    A830DirectMetalDepthStencilState *ds = [[A830DirectMetalDepthStencilState alloc] initWithDevice:reinterpret_cast<id<MTLDevice>>(self) depthStencilDescriptor:desc];
    if (ds && desc) {
        ds->_device       = self;
        ds->_writesDepth  = desc.depthWriteEnabled;
        ds->_readsDepth   = (desc.depthCompareFunction != MTLCompareFunctionAlways) ? YES : NO;
        ds->_readsStencil = NO;
        ds->_writesStencil = NO;
        ds->_payload = NmDepthStencilPayload{};
        ds->_payload.depth_test_enable  = (desc.depthCompareFunction != MTLCompareFunctionAlways || desc.depthWriteEnabled) ? 1u : 0u;
        ds->_payload.depth_write_enable = desc.depthWriteEnabled ? 1u : 0u;
        ds->_payload.depth_compare_func = a830::pm4::mtlCompareFuncToNm(static_cast<uint32_t>(desc.depthCompareFunction));

        MTLStencilDescriptor *front = desc.frontFaceStencil;
        MTLStencilDescriptor *back  = desc.backFaceStencil;
        const bool hasFront = (front != nil &&
                               (front.stencilCompareFunction != MTLCompareFunctionAlways ||
                                front.stencilFailureOperation != MTLStencilOperationKeep ||
                                front.depthFailureOperation != MTLStencilOperationKeep ||
                                front.depthStencilPassOperation != MTLStencilOperationKeep));
        const bool hasBack  = (back != nil &&
                               (back.stencilCompareFunction != MTLCompareFunctionAlways ||
                                back.stencilFailureOperation != MTLStencilOperationKeep ||
                                back.depthFailureOperation != MTLStencilOperationKeep ||
                                back.depthStencilPassOperation != MTLStencilOperationKeep));
        if (hasFront || hasBack) {
            ds->_readsStencil = YES;
            if ((front && front.writeMask != 0 &&
                 (front.stencilFailureOperation != MTLStencilOperationKeep ||
                  front.depthFailureOperation != MTLStencilOperationKeep ||
                  front.depthStencilPassOperation != MTLStencilOperationKeep)) ||
                (back && back.writeMask != 0 &&
                 (back.stencilFailureOperation != MTLStencilOperationKeep ||
                  back.depthFailureOperation != MTLStencilOperationKeep ||
                  back.depthStencilPassOperation != MTLStencilOperationKeep))) {
                ds->_writesStencil = YES;
            }
            ds->_payload.stencil_enable = 1u;
            uint32_t fRead = 0xFFu, fWrite = 0xFFu, bRead = 0xFFu, bWrite = 0xFFu;
            if (front) {
                ds->_payload.stencil_front_word = a830::pm4::packNmStencilWord(
                    a830::pm4::mtlCompareFuncToNm(static_cast<uint32_t>(front.stencilCompareFunction)),
                    static_cast<uint32_t>(front.stencilFailureOperation),
                    static_cast<uint32_t>(front.depthStencilPassOperation),
                    static_cast<uint32_t>(front.depthFailureOperation));
                fRead  = front.readMask & 0xFFu;
                fWrite = front.writeMask & 0xFFu;
            }
            if (back) {
                ds->_payload.stencil_back_word = a830::pm4::packNmStencilWord(
                    a830::pm4::mtlCompareFuncToNm(static_cast<uint32_t>(back.stencilCompareFunction)),
                    static_cast<uint32_t>(back.stencilFailureOperation),
                    static_cast<uint32_t>(back.depthStencilPassOperation),
                    static_cast<uint32_t>(back.depthFailureOperation));
                bRead  = back.readMask & 0xFFu;
                bWrite = back.writeMask & 0xFFu;
            }
            ds->_payload.stencil_read_write_mask =
                fRead | (bRead << 8u) | (fWrite << 16u) | (bWrite << 24u);
        }
    }
    return reinterpret_cast<id<MTLDepthStencilState>>(ds);
}

@end
