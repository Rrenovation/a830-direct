// SPDX-License-Identifier: MIT
// A830DirectMetalCommandQueue SPSC ring, arena slices, and epoch reclamation.
#include "A830MetalDeviceClass.h"
#include "A830MetalResources.h"
#include "A830MetalQueue.h"
#include "A830MetalEncoders.h"

@interface A830RetiredBoHolder : NSObject {
@public
    io_connect_t     _conn;
    uint32_t         _ctxHandle;
    A830BoAllocation _bo;
}
@end
@implementation A830RetiredBoHolder
- (void)dealloc {
    if (_bo.handle != 0ULL) a830FreeBo(_conn, _ctxHandle, _bo);
}
@end

@implementation A830DirectMetalCommandQueue

+ (void)initialize {
    if (self == [A830DirectMetalCommandQueue class]) {
        attachProtocolIfPresent(self, "MTLCommandQueue");
        attachProtocolIfPresent(self, "MTLCommandQueueSPI");
    }
}

- (instancetype)initWithA830Device:(A830DirectMetalDevice *)dev
                        descriptor:(MTLCommandQueueDescriptor *)desc {
    if (desc) {
        self = [super initWithDevice:reinterpret_cast<id<MTLDevice>>(dev) descriptor:desc];
    } else {
        self = [super initWithDevice:reinterpret_cast<id<MTLDevice>>(dev) maxCommandBufferCount:64];
    }
    if (!self) {
        a830NoteErrorOnce("queue-init", -1, "CommandQueue super init returned nil");
        return nil;
    }
    _device = dev;
    _encPoolLock = OS_UNFAIR_LOCK_INIT;
    _nextFence.store(1ULL, std::memory_order_relaxed);
    _lastSubmittedFence.store(0ULL, std::memory_order_relaxed);
    _totalDoorbells.store(0ULL, std::memory_order_relaxed);
    _totalCommits.store(0ULL, std::memory_order_relaxed);
    dispatch_queue_attr_t hiAttr =
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    _fenceWaitQueue = dispatch_queue_create("com.a830direct.metal.fencewait", hiAttr);
    _handlerQueue   = dispatch_queue_create("com.a830direct.metal.handlers", hiAttr);
    _deferredCommitQueue = dispatch_queue_create("com.a830direct.metal.deferredcommit", hiAttr);
    _deferredInFlight.store(0u, std::memory_order_release);

    // Share the device's A830DirectUserClient so all device BOs share the exact same SMMU TTBR0!
    // Adopt the device's primary context first so a process consumes only 1 GMU HW slot out of 16!
    auto &io = a830::iokit::api();
    _conn = dev ? [dev boConnection] : 0;
    if (!io.loaded() || !_conn) {
        a830NoteErrorOnce("queue-init", -2, "CommandQueue missing IOKit/conn (loaded=%d conn=0x%x)",
                          io.loaded() ? 1 : 0, (unsigned)_conn);
        return nil;
    }

    // Strictly 1 GMU HWSCHED slot per process: if the device already has a live primary
    // queue, multiplex onto it immediately so multi-queue daemons (backboardd, SpringBoard)
    // never exhaust the 16 hardware HWSCHED slots.
    if (A830DirectMetalCommandQueue *existing = dev ? [dev primaryQueue] : nil) {
        _sharedTarget = existing;
        return self;
    }

    A830CreateContextReply crep{};
    _ownsContext = NO;
    if (dev && [dev tryAdoptPrimaryContext:&crep forQueue:self]) {
        _ownsContext = NO;
    } else {
        A830DirectMetalCommandQueue *primary = dev ? [dev primaryQueue] : nil;
        if (primary) {
            _sharedTarget = primary;
            return self;
        }
        A830CreateContextReq creq{};
        creq.flags      = A830_CTX_PRIO_NORMAL;
        creq.ring_slots = A830_SUBMIT_RING_SLOTS;
        size_t crsz = sizeof(crep);
        kern_return_t kr = io.callStruct(_conn, A830_METHOD_CREATE_CONTEXT, &creq, sizeof(creq), &crep, &crsz);
        if (kr != KERN_SUCCESS || crep.ctx_handle == 0u) {
            a830NoteErrorOnce("queue-ctx", static_cast<NSInteger>(kr),
                              "CommandQueue CREATE_CONTEXT failed kr=0x%x handle=%u",
                              (unsigned)kr, crep.ctx_handle);
            return nil;
        }
        _ownsContext = YES;
    }
    _ctxHandle = crep.ctx_handle;
    _hwCtxId   = crep.hw_ctx_id;
    _asid      = crep.asid;
    _ringToken = crep.submit_ring_token;
    _hwTsToken = crep.hw_ts_token;
    _statToken = crep.stat_page_token;

    mach_vm_address_t ringVa = 0, tsVa = 0, statVa = 0;
    mach_vm_size_t ringSz = 0, tsSz = 0, statSz = 0;
    kern_return_t m1 = io.mapMem64(_conn, _ringToken, mach_task_self(), &ringVa, &ringSz, 1);
    kern_return_t m2 = io.mapMem64(_conn, _hwTsToken, mach_task_self(), &tsVa, &tsSz, 1);
    kern_return_t m3 = io.mapMem64(_conn, _statToken, mach_task_self(), &statVa, &statSz, 1);
    const uint32_t ringAbiVer = (m1 == KERN_SUCCESS)
        ? reinterpret_cast<const A830SubmitRing *>(ringVa)->hdr.abi_version : 0u;
    if (m1 != KERN_SUCCESS || m2 != KERN_SUCCESS || m3 != KERN_SUCCESS ||
        ringAbiVer != A830_ABI_VERSION) {
        a830NoteErrorOnce("queue-map", static_cast<NSInteger>(ringAbiVer),
                          "CommandQueue mapMem64/ABI failed m1=0x%x m2=0x%x m3=0x%x ringAbi=%u expected=%u (toks=%u,%u,%u)",
                          (unsigned)m1, (unsigned)m2, (unsigned)m3, ringAbiVer,
                          A830_ABI_VERSION, _ringToken, _hwTsToken, _statToken);
        if (m1 == KERN_SUCCESS) io.unmapMem64(_conn, _ringToken, mach_task_self(), ringVa);
        if (m2 == KERN_SUCCESS) io.unmapMem64(_conn, _hwTsToken, mach_task_self(), tsVa);
        if (m3 == KERN_SUCCESS) io.unmapMem64(_conn, _statToken, mach_task_self(), statVa);
        if (_ownsContext) {
            A830DestroyContextReq dreq{ _ctxHandle, 0u };
            io.callStruct(_conn, A830_METHOD_DESTROY_CONTEXT, &dreq, sizeof(dreq), nullptr, nullptr);
        } else if (dev) {
            [dev releasePrimaryContextForQueue:self];
        }
        _ctxHandle = 0u;
        return nil;
    }
    _ring = reinterpret_cast<A830SubmitRing *>(ringVa);
    _hwTs = reinterpret_cast<const A830HwTimestamps *>(tsVa);
    _stat = reinterpret_cast<const A830StatPage *>(statVa);

    // When re-adopting a device's primary context across multiple MTLCommandQueues,
    // advance _nextFence strictly past _stat->done_fence and any prior queue's high-water
    // mark so fence_seq stays monotonically increasing (never aliases retired fences!).
    uint64_t startFence = 1ULL;
    const uint64_t statDone = _stat ? __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE) : 0ULL;
    if (statDone + 1ULL > startFence) startFence = statDone + 1ULL;
    if (!_ownsContext && dev) {
        const uint64_t devNext = dev->_primaryNextFence.load(std::memory_order_acquire);
        if (devNext > startFence) startFence = devNext;
    }
    _nextFence.store(startFence, std::memory_order_release);
    _lastSubmittedFence.store(startFence - 1ULL, std::memory_order_release);

    // Generic demand-scaled ring sizing (zero process-name special-casing):
    // Start lean proportional to the process's real XNU memory limit and auto-grow
    // 2x up to 16 MiB IB1 / 32 MiB Scratch whenever slice wrap/spill pressure occurs
    // (serving compositors AND heavy 3D games equally while keeping tight daemons tiny).
    const uint64_t memLim = dev ? dev->_procMemLimitBytes : 0ULL;
    const bool tightMem = (memLim > 0ULL && memLim <= (256ULL << 20));
    const uint64_t initIbBytes      = tightMem ? (2ULL << 20)  : (4ULL << 20);
    const uint64_t initScratchBytes = tightMem ? (4ULL << 20)  : (8ULL << 20);
    uint64_t maxIbBytes             = tightMem ? (8ULL << 20)  : (16ULL << 20);
    uint64_t maxScratchBytes        = tightMem ? (16ULL << 20) : (32ULL << 20);
    if (memLim > 0ULL) {
        const uint64_t cap = memLim / 8ULL;
        if (maxIbBytes > cap && cap >= initIbBytes)           maxIbBytes = cap;
        if (maxScratchBytes > cap && cap >= initScratchBytes) maxScratchBytes = cap;
    }
    _ibArenaMaxBytes      = maxIbBytes;
    _scratchArenaMaxBytes = maxScratchBytes;
    _ibArenaPressure      = 0u;
    _scratchArenaPressure = 0u;
    _ibArenaGrowing       = NO;
    _scratchArenaGrowing  = NO;
    _epochPool = std::make_unique<a830::runtime::EpochReclaimPool<const void *, 8192u>>();
    _epochLastFence = 0ULL;
    if (!a830AllocBo(_conn, _ctxHandle, initIbBytes, A830_BO_CPU_MAP | A830_BO_IB1, _ibArenaBo) ||
        !a830AllocBo(_conn, _ctxHandle, initScratchBytes, A830_BO_CPU_MAP | A830_BO_WB_CACHED, _scratchBo) ||
        !a830AllocBo(_conn, _ctxHandle, 4096ULL, A830_BO_CPU_MAP | A830_BO_IB1, _staticNopBo)) {
        a830NoteErrorOnce("queue-bo", -3, "CommandQueue IB/scratch/nop BO alloc failed");
        a830FreeBo(_conn, _ctxHandle, _ibArenaBo);
        a830FreeBo(_conn, _ctxHandle, _scratchBo);
        a830FreeBo(_conn, _ctxHandle, _staticNopBo);
        if (_ownsContext) {
            A830DestroyContextReq dreq{ _ctxHandle, 0u };
            io.callStruct(_conn, A830_METHOD_DESTROY_CONTEXT, &dreq, sizeof(dreq), nullptr, nullptr);
        } else if (dev) {
            [dev releasePrimaryContextForQueue:self];
        }
        _ctxHandle = 0u;
        return nil;
    }
    *reinterpret_cast<uint32_t *>(_staticNopBo.cpuPtr) = a830::pm4::pkt7Header(a830::pm4::kCpNop, 0u);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    _staticNopIova = _staticNopBo.iova;
    _ibCursorDw = 0u;
    std::memset(_ibSliceFence, 0, sizeof(_ibSliceFence));
    std::memset(_ibSliceActive, 0, sizeof(_ibSliceActive));
    _scratchCursor = 0u;
    std::memset(_scratchSliceFence, 0, sizeof(_scratchSliceFence));
    std::memset(_scratchSliceActive, 0, sizeof(_scratchSliceActive));
    _vscDrawPitch = A830_VSC_DRAW_STRM_PITCH;
    _vscPrimPitch = A830_VSC_PRIM_STRM_PITCH;
    _vscPipeCap   = 16u;
    return self;
}

- (void)dealloc {
    a830ProfDumpAndReset("queue_dealloc");
    if (_sharedTarget) {
        _sharedTarget = nil;
        return;
    }
    const uint64_t lastF = _lastSubmittedFence.load(std::memory_order_acquire);
    if (lastF > 0ULL && _stat && __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE) < lastF) {
        [self waitForFenceSeq:lastF scheduledOnly:NO];
    }
    {
        std::vector<const void *> drain;
        std::vector<uint32_t> drainSlots;
        {
            std::lock_guard<std::mutex> rg(_retireLock);
            if (_epochPool) {
                _epochPool->drainAll([&](const void *p) { if (p) drain.push_back(p); });
            }
            while (!_epochOverflow.empty()) {
                if (_epochOverflow.front().cfRef) drain.push_back(_epochOverflow.front().cfRef);
                _epochOverflow.pop_front();
            }
            for (const auto &es : _retiredEventSlots) drainSlots.push_back(es.slotId);
            _retiredEventSlots.clear();
        }
        for (const void *p : drain) CFRelease(p);
        for (uint32_t slotId : drainSlots) [_device a830FreeEventSlot:slotId];
    }
    {
        os_unfair_lock_lock(&_encPoolLock);
        for (uint32_t i = 0u; i < _renderStatePoolCount; ++i) {
            delete _renderStatePool[i];
            _renderStatePool[i] = nullptr;
        }
        _renderStatePoolCount = 0u;
        for (uint32_t i = 0u; i < _computeStatePoolCount; ++i) {
            delete _computeStatePool[i];
            _computeStatePool[i] = nullptr;
        }
        _computeStatePoolCount = 0u;
        os_unfair_lock_unlock(&_encPoolLock);
    }
    auto &io = a830::iokit::api();
    if (_conn && _ctxHandle && io.loaded()) {
        a830FreeBo(_conn, _ctxHandle, _ibArenaBo);
        a830FreeBo(_conn, _ctxHandle, _scratchBo);
        a830FreeBo(_conn, _ctxHandle, _staticNopBo);
        _staticNopIova = 0ULL;
        _vscBoHolder = nil;
        _vscLayout = A830VscLayout{};
        if (_ring) io.unmapMem64(_conn, _ringToken, mach_task_self(), reinterpret_cast<mach_vm_address_t>(_ring));
        if (_hwTs) io.unmapMem64(_conn, _hwTsToken, mach_task_self(), reinterpret_cast<mach_vm_address_t>(_hwTs));
        if (_stat) io.unmapMem64(_conn, _statToken, mach_task_self(), reinterpret_cast<mach_vm_address_t>(_stat));
        if (_ownsContext) {
            A830DestroyContextReq dreq{ _ctxHandle, 0u };
            io.callStruct(_conn, A830_METHOD_DESTROY_CONTEXT, &dreq, sizeof(dreq), nullptr, nullptr);
        } else if (_device) {
            const uint64_t curNext = _nextFence.load(std::memory_order_acquire);
            uint64_t prev = _device->_primaryNextFence.load(std::memory_order_acquire);
            while (curNext > prev && !_device->_primaryNextFence.compare_exchange_weak(
                       prev, curNext, std::memory_order_acq_rel)) {}
            [_device releasePrimaryContextForQueue:self];
        }
        _ctxHandle = 0u;
    }
}

- (A830DirectMetalCommandQueue *)canonicalPrimaryQueue { return _sharedTarget ? _sharedTarget : self; }

- (BOOL)a830EnsureVscBoIova:(uint64_t *)outIova
                       size:(uint32_t *)outSize
                  drawPitch:(uint32_t *)outDrawPitch
                  primPitch:(uint32_t *)outPrimPitch
                    pipeCap:(uint32_t *)outPipeCap
                 minPipeCap:(uint32_t)minPipeCap
                  forCmdBuf:(A830DirectMetalCommandBuffer *)cb {
    if (_sharedTarget) {
        return [_sharedTarget a830EnsureVscBoIova:outIova size:outSize
                                        drawPitch:outDrawPitch primPitch:outPrimPitch
                                          pipeCap:outPipeCap minPipeCap:minPipeCap
                                        forCmdBuf:cb];
    }
    A830RetiredBoHolder *oldHolder = nil;
    BOOL ok = YES;
    {
        std::lock_guard<std::mutex> lg(_vscBoLock);
        A830RetiredBoHolder *cur = _vscBoHolder;
        if (!cur) {
            const uint32_t reqCap = (minPipeCap <= 16u) ? 16u : 32u;
            A830VscLayout initLayout{};
            a830_vsc_compute_layout_ex(_vscDrawPitch, _vscPrimPitch, reqCap, &initLayout);
            A830BoAllocation bo{};
            if (!a830AllocBo(_conn, _ctxHandle, initLayout.total_bytes,
                             A830_BO_CPU_MAP | A830_BO_NO_EXEC, bo)) {
                a830NoteErrorOnce("vsc-bo", -3, "CommandQueue VSC binning BO alloc failed (%u bytes)",
                                  initLayout.total_bytes);
                ok = NO;
            } else {
                std::memset(bo.cpuPtr, 0, initLayout.total_bytes);
                __atomic_thread_fence(__ATOMIC_RELEASE);
                cur = [A830RetiredBoHolder new];
                cur->_conn      = _conn;
                cur->_ctxHandle = _ctxHandle;
                cur->_bo        = bo;
                _vscBoHolder    = cur;
                _vscLayout      = initLayout;
                _vscPipeCap     = reqCap;
            }
        } else {
            uint8_t *base = reinterpret_cast<uint8_t *>(cur->_bo.cpuPtr);
            uint32_t *ovDrawPtr = reinterpret_cast<uint32_t *>(base + _vscLayout.draw_overflow_offset);
            uint32_t *ovPrimPtr = reinterpret_cast<uint32_t *>(base + _vscLayout.prim_overflow_offset);
            const uint32_t drawOv = __atomic_load_n(ovDrawPtr, __ATOMIC_ACQUIRE);
            const uint32_t primOv = __atomic_load_n(ovPrimPtr, __ATOMIC_ACQUIRE);
            const bool drawHit = (drawOv >= _vscDrawPitch - A830_VSC_PAD);
            const bool primHit = (primOv >= _vscPrimPitch - A830_VSC_PAD);
            const bool canGrowDraw = drawHit && (_vscDrawPitch < A830_VSC_MAX_DRAW_STRM_PITCH);
            const bool canGrowPrim = primHit && (_vscPrimPitch < A830_VSC_MAX_PRIM_STRM_PITCH);
            const bool needGrowPipes = (minPipeCap > _vscPipeCap);
            if (canGrowDraw || canGrowPrim || needGrowPipes) {
                uint32_t nextDraw = _vscDrawPitch;
                uint32_t nextPrim = _vscPrimPitch;
                const uint32_t nextPipeCap = needGrowPipes ? 32u : _vscPipeCap;
                if (canGrowDraw) {
                    const uint64_t doubled =
                        static_cast<uint64_t>(_vscDrawPitch - A830_VSC_PAD) * 2ULL + A830_VSC_PAD;
                    nextDraw = (doubled > A830_VSC_MAX_DRAW_STRM_PITCH)
                        ? A830_VSC_MAX_DRAW_STRM_PITCH : static_cast<uint32_t>(doubled);
                }
                if (canGrowPrim) {
                    const uint64_t doubled =
                        static_cast<uint64_t>(_vscPrimPitch - A830_VSC_PAD) * 2ULL + A830_VSC_PAD;
                    nextPrim = (doubled > A830_VSC_MAX_PRIM_STRM_PITCH)
                        ? A830_VSC_MAX_PRIM_STRM_PITCH : static_cast<uint32_t>(doubled);
                }
                A830VscLayout nextLayout{};
                a830_vsc_compute_layout_ex(nextDraw, nextPrim, nextPipeCap, &nextLayout);
                A830BoAllocation nextBo{};
                if (a830AllocBo(_conn, _ctxHandle, nextLayout.total_bytes,
                                A830_BO_CPU_MAP | A830_BO_NO_EXEC, nextBo)) {
                    std::memset(nextBo.cpuPtr, 0, nextLayout.total_bytes);
                    __atomic_thread_fence(__ATOMIC_RELEASE);
                    a830LogDiag("[A830-VSC] resize: draw=%u->%u prim=%u->%u pipes=%u->%u bytes=%u",
                                _vscDrawPitch, nextDraw, _vscPrimPitch, nextPrim,
                                _vscPipeCap, nextPipeCap, nextLayout.total_bytes);
                    A830RetiredBoHolder *nextHolder = [A830RetiredBoHolder new];
                    nextHolder->_conn      = _conn;
                    nextHolder->_ctxHandle = _ctxHandle;
                    nextHolder->_bo        = nextBo;
                    oldHolder     = cur;
                    cur           = nextHolder;
                    _vscBoHolder  = nextHolder;
                    _vscLayout    = nextLayout;
                    _vscDrawPitch = nextDraw;
                    _vscPrimPitch = nextPrim;
                    _vscPipeCap   = nextPipeCap;
                } else {
                    if (drawHit) __atomic_store_n(ovDrawPtr, 0u, __ATOMIC_RELEASE);
                    if (primHit) __atomic_store_n(ovPrimPtr, 0u, __ATOMIC_RELEASE);
                }
            } else if (drawHit || primHit) {
                if (drawHit) __atomic_store_n(ovDrawPtr, 0u, __ATOMIC_RELEASE);
                if (primHit) __atomic_store_n(ovPrimPtr, 0u, __ATOMIC_RELEASE);
            }
        }
        if (ok) {
            a830RetainResourceFast(cb, cur);
            *outIova      = cur->_bo.iova;
            *outSize      = _vscLayout.total_bytes;
            *outDrawPitch = _vscDrawPitch;
            *outPrimPitch = _vscPrimPitch;
            *outPipeCap   = _vscPipeCap;
        }
    }
    // Release outside _vscBoLock; every CB that encoded with oldHolder keeps it retained until GPU fence retires.
    (void)oldHolder;
    oldHolder = nil;
    return ok;
}
- (id<MTLDevice>)device { return reinterpret_cast<id<MTLDevice>>(_device); }

- (id<MTLCommandBuffer>)commandBuffer {
    return reinterpret_cast<id<MTLCommandBuffer>>([[A830DirectMetalCommandBuffer alloc] initWithA830Queue:self retainedReferences:YES]);
}

- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {
    return reinterpret_cast<id<MTLCommandBuffer>>([[A830DirectMetalCommandBuffer alloc] initWithA830Queue:self retainedReferences:NO]);
}

- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor {
    const BOOL retained = descriptor ? descriptor.retainedReferences : YES;
    return reinterpret_cast<id<MTLCommandBuffer>>([[A830DirectMetalCommandBuffer alloc] initWithA830Queue:self retainedReferences:retained]);
}

- (void)insertDebugCaptureBoundary {}
- (BOOL)setGPUPriority:(NSUInteger)priority { _gpuPriority = priority; return YES; }
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset { (void)offset; _gpuPriority = priority; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority { _backgroundGpuPriority = priority; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset { (void)offset; _backgroundGpuPriority = priority; return YES; }
- (NSUInteger)getGPUPriority { return _gpuPriority; }
- (NSUInteger)getBackgroundGPUPriority { return _backgroundGpuPriority; }
- (void)setCompletionQueue:(dispatch_queue_t)queue {
    // Only redirect handler delivery; GPU fence waits ALWAYS remain on `_fenceWaitQueue`
    // so we never block QuartzCore's serial completion queue waiting for GPU EOP!
    if (queue) _handlerQueue = queue;
}

- (uint64_t)lastSubmittedFence {
    if (_sharedTarget) return [_sharedTarget lastSubmittedFence];
    return _lastSubmittedFence.load(std::memory_order_acquire);
}

- (void)retainResources:(NSArray *)resources untilFence:(uint64_t)fence {
    if (_sharedTarget) {
        [_sharedTarget retainResources:resources untilFence:fence];
        return;
    }
    if (!resources || resources.count == 0 || fence == 0ULL) return;
    std::vector<const void *> ptrs;
    ptrs.reserve(resources.count);
    for (id obj in resources) {
        if (obj) ptrs.push_back(CFRetain((__bridge CFTypeRef)obj));
    }
    [self deferRetainedPtrs:ptrs untilFence:fence];
}

- (void)deferRetainedPtrs:(std::vector<const void *> &)ptrs untilFence:(uint64_t)fence {
    if (_sharedTarget) {
        [_sharedTarget deferRetainedPtrs:ptrs untilFence:fence];
        return;
    }
    if (ptrs.empty() || fence == 0ULL) {
        for (const void *p : ptrs) { if (p) CFRelease(p); }
        ptrs.clear();
        return;
    }
    std::lock_guard<std::mutex> rg(_retireLock);
    const uint64_t effFence = (fence > _epochLastFence) ? fence : _epochLastFence;
    _epochLastFence = effFence;
    for (const void *p : ptrs) {
        if (!p) continue;
        if (_epochPool && _epochOverflow.empty() && _epochPool->defer(effFence, p)) {
            continue;
        }
        _epochOverflow.push_back(A830EpochOverflowEntry{ effFence, p });
    }
    ptrs.clear();
}

- (void)a830RetireEventSlot:(uint32_t)slotId afterFence:(uint64_t)fence {
    if (_sharedTarget) {
        [_sharedTarget a830RetireEventSlot:slotId afterFence:fence];
        return;
    }
    if (fence == 0ULL || (_stat && __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE) >= fence)) {
        [_device a830FreeEventSlot:slotId];
        return;
    }
    std::lock_guard<std::mutex> rg(_retireLock);
    _retiredEventSlots.push_back(A830RetiredEventSlot{ fence, slotId });
}

- (uint32_t)reapRetiredResources {
    if (_sharedTarget) {
        return [_sharedTarget reapRetiredResources];
    }
    if (!_stat) return 0u;
    const uint64_t done = __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE);
    std::vector<const void *> toRelease;
    uint32_t freeSlotsInline[8];
    uint32_t freeSlotCount = 0u;
    std::vector<uint32_t> freeSlotsOverflow;
    {
        std::lock_guard<std::mutex> rg(_retireLock);
        _reapScratch.clear(); // Retains heap capacity from prior reaps.
        if (_epochPool && _epochPool->pending() > 0u) {
            _epochPool->reclaim(done, [&](const void *p) {
                if (p) _reapScratch.push_back(p);
            });
        }
        while (!_epochOverflow.empty() && _epochOverflow.front().fence <= done) {
            if (_epochOverflow.front().cfRef) _reapScratch.push_back(_epochOverflow.front().cfRef);
            _epochOverflow.pop_front();
        }
        if (!_retiredEventSlots.empty()) {
            size_t i = 0u;
            while (i < _retiredEventSlots.size()) {
                if (_retiredEventSlots[i].fence <= done) {
                    const uint32_t sid = _retiredEventSlots[i].slotId;
                    if (freeSlotCount < 8u && freeSlotsOverflow.empty()) {
                        freeSlotsInline[freeSlotCount++] = sid;
                    } else {
                        if (freeSlotsOverflow.empty()) {
                            freeSlotsOverflow.assign(freeSlotsInline, freeSlotsInline + freeSlotCount);
                        }
                        freeSlotsOverflow.push_back(sid);
                    }
                    _retiredEventSlots[i] = _retiredEventSlots.back();
                    _retiredEventSlots.pop_back();
                } else {
                    ++i;
                }
            }
        }
        toRelease.swap(_reapScratch); // O(1) pointer swap inside lock; release outside lock
    }
    // Release outside `_retireLock` so BO/event pool returns never nest locks under `_retireLock`.
    if (freeSlotCount > 0u || !freeSlotsOverflow.empty()) {
        if (freeSlotsOverflow.empty()) {
            for (uint32_t k = 0u; k < freeSlotCount; ++k) [_device a830FreeEventSlot:freeSlotsInline[k]];
        } else {
            for (uint32_t sid : freeSlotsOverflow) [_device a830FreeEventSlot:sid];
        }
    }
    for (const void *p : toRelease) {
        CFRelease(p);
    }
    const uint32_t releasedCount = static_cast<uint32_t>(toRelease.size());
    toRelease.clear(); // Keep capacity for next reap
    {
        std::lock_guard<std::mutex> rg(_retireLock);
        if (toRelease.capacity() >= _reapScratch.capacity()) {
            _reapScratch.clear();
            _reapScratch.swap(toRelease);
        }
    }
    return releasedCount;
}

- (void)deferRetainedInline:(const void *const *)ptrs
                      count:(uint32_t)count
                   overflow:(std::vector<const void *> &)ov
                 untilFence:(uint64_t)fence {
    if (_sharedTarget) {
        [_sharedTarget deferRetainedInline:ptrs count:count overflow:ov untilFence:fence];
        return;
    }
    if ((count == 0u && ov.empty()) || fence == 0ULL) {
        for (uint32_t i = 0u; i < count; ++i) { if (ptrs[i]) CFRelease(ptrs[i]); }
        for (const void *p : ov) { if (p) CFRelease(p); }
        ov.clear();
        return;
    }
    std::lock_guard<std::mutex> rg(_retireLock);
    const uint64_t effFence = (fence > _epochLastFence) ? fence : _epochLastFence;
    _epochLastFence = effFence;
    for (uint32_t i = 0u; i < count; ++i) {
        const void *p = ptrs[i];
        if (!p) continue;
        if (_epochPool && _epochOverflow.empty() && _epochPool->defer(effFence, p)) continue;
        _epochOverflow.push_back(A830EpochOverflowEntry{ effFence, p });
    }
    for (const void *p : ov) {
        if (!p) continue;
        if (_epochPool && _epochOverflow.empty() && _epochPool->defer(effFence, p)) continue;
        _epochOverflow.push_back(A830EpochOverflowEntry{ effFence, p });
    }
    ov.clear();
}

- (A830RenderEncoderState *)borrowRenderEncoderState {
    if (_sharedTarget) return [_sharedTarget borrowRenderEncoderState];
    os_unfair_lock_lock(&_encPoolLock);
    A830RenderEncoderState *s = (_renderStatePoolCount > 0u)
        ? _renderStatePool[--_renderStatePoolCount]
        : nullptr;
    os_unfair_lock_unlock(&_encPoolLock);
    return s ? s : new A830RenderEncoderState{};
}

- (void)returnRenderEncoderState:(A830RenderEncoderState *)state {
    if (_sharedTarget) {
        [_sharedTarget returnRenderEncoderState:state];
        return;
    }
    if (!state) return;
    os_unfair_lock_lock(&_encPoolLock);
    const bool keep = (_renderStatePoolCount < 8u);
    if (keep) _renderStatePool[_renderStatePoolCount++] = state;
    os_unfair_lock_unlock(&_encPoolLock);
    if (!keep) delete state;
}

- (A830ComputeEncoderState *)borrowComputeEncoderState {
    if (_sharedTarget) return [_sharedTarget borrowComputeEncoderState];
    os_unfair_lock_lock(&_encPoolLock);
    A830ComputeEncoderState *s = (_computeStatePoolCount > 0u)
        ? _computeStatePool[--_computeStatePoolCount]
        : nullptr;
    os_unfair_lock_unlock(&_encPoolLock);
    return s ? s : new A830ComputeEncoderState{};
}

- (void)returnComputeEncoderState:(A830ComputeEncoderState *)state {
    if (_sharedTarget) {
        [_sharedTarget returnComputeEncoderState:state];
        return;
    }
    if (!state) return;
    os_unfair_lock_lock(&_encPoolLock);
    const bool keep = (_computeStatePoolCount < 4u);
    if (keep) _computeStatePool[_computeStatePoolCount++] = state;
    os_unfair_lock_unlock(&_encPoolLock);
    if (!keep) delete state;
}

- (void)borrowRetVec:(std::vector<const void *> &)outRet {
    if (_sharedTarget) {
        [_sharedTarget borrowRetVec:outRet];
        return;
    }
    std::lock_guard<std::mutex> g(_retVecPoolLock);
    if (!_retVecPool.empty()) {
        outRet = std::move(_retVecPool.back());
        _retVecPool.pop_back();
    }
}

- (void)returnRetVec:(std::vector<const void *> &)ret {
    if (_sharedTarget) {
        [_sharedTarget returnRetVec:ret];
        return;
    }
    ret.clear();
    std::lock_guard<std::mutex> g(_retVecPoolLock);
    if (_retVecPool.size() < 8u && ret.capacity() <= 4096u) {
        _retVecPool.push_back(std::move(ret));
    }
}

- (uint32_t)a830GpuFreqMhz {
    if (_sharedTarget) return [_sharedTarget a830GpuFreqMhz];
    return _stat ? __atomic_load_n(&_stat->gpu_freq_mhz, __ATOMIC_RELAXED) : 0u;
}

- (void)finishCommandBufferSlices:(A830DirectMetalCommandBuffer *)cb fence:(uint64_t)fence {
    if (_sharedTarget) {
        [_sharedTarget finishCommandBufferSlices:cb fence:fence];
        return;
    }
    if (!cb) return;
    std::lock_guard<std::mutex> g(_arenaLock);
    uint8_t sMask = 0u, iMask = 0u;
    a830CmdBufTakeSliceMasks(cb, &sMask, &iMask);
    for (uint32_t s = 0u; s < 8u; ++s) {
        if (sMask & (1u << s)) {
            if (fence > _scratchSliceFence[s]) _scratchSliceFence[s] = fence;
            if (_scratchSliceActive[s] > 0u) _scratchSliceActive[s]--;
        }
    }
    for (uint32_t s = 0u; s < 4u; ++s) {
        if (iMask & (1u << s)) {
            if (fence > _ibSliceFence[s]) _ibSliceFence[s] = fence;
            if (_ibSliceActive[s] > 0u) _ibSliceActive[s]--;
        }
    }
}

- (a830::runtime::IbSlice)allocIbSlice:(uint32_t)dwords {
    return [self allocIbSlice:dwords forCmdBuf:nil];
}

- (a830::runtime::IbSlice)allocIbSlice:(uint32_t)dwords forCmdBuf:(A830DirectMetalCommandBuffer *)cb {
    if (_sharedTarget) return [_sharedTarget allocIbSlice:dwords forCmdBuf:cb];
    a830::runtime::IbSlice out{};
    if (dwords == 0u || !_ibArenaBo.cpuPtr) return out;
    static constexpr uint32_t kAlignDw = a830::runtime::IbRingArena::kAlignDwords;
    static constexpr uint32_t kIbSlices = 4u;
    const uint32_t aligned = (dwords + kAlignDw - 1u) & ~(kAlignDw - 1u);
    const uint32_t capDw = static_cast<uint32_t>(_ibArenaBo.sizeBytes / 4ULL);
    const uint32_t sliceDw = capDw / kIbSlices;

    auto spillIb = [&]() -> a830::runtime::IbSlice {
        A830DirectMetalBuffer *ov = [[A830DirectMetalBuffer alloc] initWithDevice:_device
                                                                             conn:_conn
                                                                        ctxHandle:_ctxHandle
                                                                           length:static_cast<NSUInteger>(aligned) * 4u
                                                                          options:MTLResourceStorageModeShared];
        a830::runtime::IbSlice s{};
        if (!ov || !ov->_bo.iova || !ov->_bo.cpuPtr) return s;
        if (cb) [cb retainResourceIfNeeded:ov];
        else [self retainResources:@[ov] untilFence:(_lastSubmittedFence.load(std::memory_order_acquire) + 1ULL)];
        s.cpuPtr = reinterpret_cast<uint32_t *>(ov->_bo.cpuPtr);
        s.iova = ov->_bo.iova;
        s.capacityDwords = aligned;
        return s;
    };
    if (aligned > sliceDw) return spillIb();

    for (;;) {
        uint64_t waitFence = 0ULL;
        bool spill = false;
        uint64_t tryGrowTo = 0ULL;
        {
            std::lock_guard<std::mutex> g(_arenaLock);
            const uint32_t curCapDw = static_cast<uint32_t>(_ibArenaBo.sizeBytes / 4ULL);
            const uint32_t curSliceDw = curCapDw / kIbSlices;
            if (aligned > curSliceDw) {
                _ibArenaPressure++;
                spill = true;
            } else {
                uint32_t cur = _ibCursorDw;
                if (cur >= curCapDw) cur = 0u;
                const uint32_t curSlice = cur / curSliceDw;
                const uint32_t sliceEnd = (curSlice + 1u) * curSliceDw;
                uint32_t allocDw = cur;
                uint32_t targetSlice = curSlice;
                if (cur + aligned > sliceEnd) {
                    targetSlice = (curSlice + 1u) % kIbSlices;
                    allocDw = targetSlice * curSliceDw;
                }
                const bool enteringFreshSlice = (allocDw == targetSlice * curSliceDw);
                if (enteringFreshSlice && _ibArenaPressure >= 2u && !_ibArenaGrowing &&
                    _ibArenaBo.sizeBytes < _ibArenaMaxBytes) {
                    const uint32_t actSum = _ibSliceActive[0] + _ibSliceActive[1] + _ibSliceActive[2] + _ibSliceActive[3];
                    if (actSum == 0u) {
                        _ibArenaGrowing = YES;
                        tryGrowTo = _ibArenaBo.sizeBytes * 2ULL;
                        if (tryGrowTo > _ibArenaMaxBytes) tryGrowTo = _ibArenaMaxBytes;
                    }
                }
                if (tryGrowTo == 0ULL) {
                    if (enteringFreshSlice) {
                        if (_ibSliceActive[targetSlice] > 0u) {
                            _ibArenaPressure++;
                            spill = true;
                        } else {
                            const uint64_t fence = _ibSliceFence[targetSlice];
                            const uint64_t done = _stat ? __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE) : 0ULL;
                            if (fence > 0ULL && done < fence) {
                                _ibArenaPressure++;
                                waitFence = fence;
                            }
                        }
                    }
                    if (!spill && waitFence == 0ULL) {
                        _ibCursorDw = allocDw + aligned;
                        if (cb != nil) {
                            if (a830CmdBufMarkIbSlice(cb, targetSlice)) {
                                _ibSliceActive[targetSlice]++;
                            }
                        } else {
                            const uint64_t f = _lastSubmittedFence.load(std::memory_order_acquire) + 1ULL;
                            if (f > _ibSliceFence[targetSlice]) _ibSliceFence[targetSlice] = f;
                        }
                        out.cpuPtr = reinterpret_cast<uint32_t *>(_ibArenaBo.cpuPtr) + allocDw;
                        out.iova = _ibArenaBo.iova + static_cast<uint64_t>(allocDw) * 4ULL;
                        out.capacityDwords = aligned;
                        return out;
                    }
                }
            }
        }
        if (tryGrowTo > 0ULL) {
            A830BoAllocation newBo{};
            const bool ok = a830AllocBo(_conn, _ctxHandle, tryGrowTo, A830_BO_CPU_MAP | A830_BO_IB1, newBo);
            A830BoAllocation oldBo{};
            uint64_t retireFence = 0ULL;
            {
                std::lock_guard<std::mutex> g(_arenaLock);
                _ibArenaGrowing = NO;
                const uint32_t actSum = _ibSliceActive[0] + _ibSliceActive[1] + _ibSliceActive[2] + _ibSliceActive[3];
                if (ok && actSum == 0u && newBo.sizeBytes > _ibArenaBo.sizeBytes) {
                    oldBo = _ibArenaBo;
                    for (uint32_t si = 0u; si < kIbSlices; ++si) {
                        if (_ibSliceFence[si] > retireFence) retireFence = _ibSliceFence[si];
                        _ibSliceFence[si] = 0ULL;
                    }
                    _ibArenaBo = newBo;
                    newBo = A830BoAllocation{};
                    _ibCursorDw = 0u;
                    _ibArenaPressure = 0u;
                } else {
                    _ibArenaPressure = 0u;
                }
            }
            if (newBo.handle != 0ULL) a830FreeBo(_conn, _ctxHandle, newBo);
            if (oldBo.handle != 0ULL) {
                if (retireFence == 0ULL) retireFence = _lastSubmittedFence.load(std::memory_order_acquire);
                if (retireFence == 0ULL) {
                    a830FreeBo(_conn, _ctxHandle, oldBo);
                } else {
                    A830RetiredBoHolder *h = [A830RetiredBoHolder new];
                    h->_conn = _conn; h->_ctxHandle = _ctxHandle; h->_bo = oldBo;
                    [self retainResources:@[h] untilFence:retireFence];
                }
            }
            continue;
        }
        if (spill) return spillIb();
        if (waitFence > 0ULL) {
            const uint64_t wt0 = a830ProfEnabled() ? nowNs() : 0ULL;
            [self waitForFenceSeq:waitFence scheduledOnly:NO];
            if (wt0) {
                gA830Prof.sliceWaitCalls.fetch_add(1ULL, std::memory_order_relaxed);
                gA830Prof.sliceWaitNs.fetch_add(nowNs() - wt0, std::memory_order_relaxed);
            }
        }
    }
}

- (uint64_t)allocScratchSlab:(uint32_t)bytes outCpuPtr:(void **)outCpu {
    return [self allocScratchSlab:bytes outCpuPtr:outCpu zeroInit:YES forCmdBuf:nil];
}

- (uint64_t)allocScratchSlab:(uint32_t)bytes outCpuPtr:(void **)outCpu zeroInit:(BOOL)zeroInit forCmdBuf:(A830DirectMetalCommandBuffer *)cb {
    if (_sharedTarget) return [_sharedTarget allocScratchSlab:bytes outCpuPtr:outCpu zeroInit:zeroInit forCmdBuf:cb];
    if (outCpu) *outCpu = nullptr;
    if (bytes == 0u || !_scratchBo.cpuPtr) return 0ULL;
    static constexpr uint32_t kScratchSlices = 8u;
    const uint32_t aligned = (bytes + 63u) & ~63u;

    auto spillScratch = [&]() -> uint64_t {
        A830DirectMetalBuffer *ov = [[A830DirectMetalBuffer alloc] initWithDevice:_device
                                                                             conn:_conn
                                                                        ctxHandle:_ctxHandle
                                                                           length:aligned
                                                                          options:MTLResourceStorageModeShared];
        if (!ov || !ov->_bo.iova || !ov->_bo.cpuPtr) return 0ULL;
        if (zeroInit) std::memset(ov->_bo.cpuPtr, 0, aligned);
        if (cb) [cb retainResourceIfNeeded:ov];
        else [self retainResources:@[ov] untilFence:(_lastSubmittedFence.load(std::memory_order_acquire) + 1ULL)];
        if (outCpu) *outCpu = ov->_bo.cpuPtr;
        return ov->_bo.iova;
    };
    if (a830ProfEnabled()) gA830Prof.scratchLockCalls.fetch_add(1ULL, std::memory_order_relaxed);

    for (;;) {
        uint64_t waitFence = 0ULL;
        bool spill = false;
        uint64_t tryGrowTo = 0ULL;
        void *allocPtr = nullptr;
        uint64_t allocIova = 0ULL;
        {
            std::lock_guard<std::mutex> g(_arenaLock);
            const uint32_t curCap = static_cast<uint32_t>(_scratchBo.sizeBytes);
            const uint32_t curSliceBytes = curCap / kScratchSlices;
            if (aligned > curSliceBytes) {
                _scratchArenaPressure++;
                spill = true;
            } else {
                uint32_t cur = _scratchCursor;
                if (cur >= curCap) cur = 0u;
                const uint32_t curSlice = cur / curSliceBytes;
                const uint32_t sliceEnd = (curSlice + 1u) * curSliceBytes;
                uint32_t allocOff = cur;
                uint32_t targetSlice = curSlice;
                if (cur + aligned > sliceEnd) {
                    targetSlice = (curSlice + 1u) % kScratchSlices;
                    allocOff = targetSlice * curSliceBytes;
                }
                const bool enteringFreshSlice = (allocOff == targetSlice * curSliceBytes);
                if (enteringFreshSlice && _scratchArenaPressure >= 2u && !_scratchArenaGrowing &&
                    _scratchBo.sizeBytes < _scratchArenaMaxBytes) {
                    uint32_t actSum = 0u;
                    for (uint32_t si = 0u; si < kScratchSlices; ++si) actSum += _scratchSliceActive[si];
                    if (actSum == 0u) {
                        _scratchArenaGrowing = YES;
                        tryGrowTo = _scratchBo.sizeBytes * 2ULL;
                        if (tryGrowTo > _scratchArenaMaxBytes) tryGrowTo = _scratchArenaMaxBytes;
                    }
                }
                if (tryGrowTo == 0ULL) {
                    if (enteringFreshSlice) {
                        if (_scratchSliceActive[targetSlice] > 0u) {
                            _scratchArenaPressure++;
                            spill = true;
                        } else {
                            const uint64_t fence = _scratchSliceFence[targetSlice];
                            const uint64_t done = _stat ? __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE) : 0ULL;
                            if (fence > 0ULL && done < fence) {
                                _scratchArenaPressure++;
                                waitFence = fence;
                            }
                        }
                    }
                    if (!spill && waitFence == 0ULL) {
                        _scratchCursor = allocOff + aligned;
                        if (cb != nil) {
                            if (a830CmdBufMarkScratchSlice(cb, targetSlice)) {
                                _scratchSliceActive[targetSlice]++;
                            }
                        } else {
                            const uint64_t f = _lastSubmittedFence.load(std::memory_order_acquire) + 1ULL;
                            if (f > _scratchSliceFence[targetSlice]) _scratchSliceFence[targetSlice] = f;
                        }
                        allocPtr = reinterpret_cast<uint8_t *>(_scratchBo.cpuPtr) + allocOff;
                        allocIova = _scratchBo.iova + allocOff;
                        if (zeroInit && !cb) std::memset(allocPtr, 0, aligned);
                    }
                }
            }
        }
        if (allocIova != 0ULL) {
            if (zeroInit && cb) std::memset(allocPtr, 0, aligned);
            if (outCpu) *outCpu = allocPtr;
            return allocIova;
        }
        if (tryGrowTo > 0ULL) {
            A830BoAllocation newBo{};
            const bool ok = a830AllocBo(_conn, _ctxHandle, tryGrowTo, A830_BO_CPU_MAP | A830_BO_WB_CACHED, newBo);
            A830BoAllocation oldBo{};
            uint64_t retireFence = 0ULL;
            {
                std::lock_guard<std::mutex> g(_arenaLock);
                _scratchArenaGrowing = NO;
                uint32_t actSum = 0u;
                for (uint32_t si = 0u; si < kScratchSlices; ++si) actSum += _scratchSliceActive[si];
                if (ok && actSum == 0u && newBo.sizeBytes > _scratchBo.sizeBytes) {
                    oldBo = _scratchBo;
                    for (uint32_t si = 0u; si < kScratchSlices; ++si) {
                        if (_scratchSliceFence[si] > retireFence) retireFence = _scratchSliceFence[si];
                        _scratchSliceFence[si] = 0ULL;
                    }
                    _scratchBo = newBo;
                    newBo = A830BoAllocation{};
                    _scratchCursor = 0u;
                    _scratchArenaPressure = 0u;
                } else {
                    _scratchArenaPressure = 0u;
                }
            }
            if (newBo.handle != 0ULL) a830FreeBo(_conn, _ctxHandle, newBo);
            if (oldBo.handle != 0ULL) {
                if (retireFence == 0ULL) retireFence = _lastSubmittedFence.load(std::memory_order_acquire);
                if (retireFence == 0ULL) {
                    a830FreeBo(_conn, _ctxHandle, oldBo);
                } else {
                    A830RetiredBoHolder *h = [A830RetiredBoHolder new];
                    h->_conn = _conn; h->_ctxHandle = _ctxHandle; h->_bo = oldBo;
                    [self retainResources:@[h] untilFence:retireFence];
                }
            }
            continue;
        }
        if (spill) return spillScratch();
        if (waitFence > 0ULL) {
            const uint64_t wt0 = a830ProfEnabled() ? nowNs() : 0ULL;
            [self waitForFenceSeq:waitFence scheduledOnly:NO];
            if (wt0) {
                gA830Prof.sliceWaitCalls.fetch_add(1ULL, std::memory_order_relaxed);
                gA830Prof.sliceWaitNs.fetch_add(nowNs() - wt0, std::memory_order_relaxed);
            }
        }
    }
}

- (uint64_t)stageInlineBytes:(const void *)bytes length:(NSUInteger)length {
    return [self stageInlineBytes:bytes length:length forCmdBuf:nil];
}

- (uint64_t)stageInlineBytes:(const void *)bytes length:(NSUInteger)length forCmdBuf:(A830DirectMetalCommandBuffer *)cb {
    if (_sharedTarget) return [_sharedTarget stageInlineBytes:bytes length:length forCmdBuf:cb];
    if (!bytes || length == 0 || !_scratchBo.cpuPtr) return 0ULL;
    void *dst = nullptr;
    const uint64_t iova = [self allocScratchSlab:static_cast<uint32_t>(length) outCpuPtr:&dst zeroInit:NO forCmdBuf:cb];
    if (!iova || !dst) return 0ULL;
    std::memcpy(dst, bytes, length);
    return iova;
}

- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags {
    return [self submitIb1:ib1Iova dwords:ib1Dwords ib2Iova:ib2Iova ib2Dwords:ib2Dwords
                     flags:flags targetSurface:0u waitSurface:0u];
}

- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags
                           targetSurface:(uint32_t)targetSurfId
                             waitSurface:(uint32_t)waitSurfId {
    A830SlotSurfaces surfs{};
    if (targetSurfId != 0u) {
        surfs.write_sids[0] = targetSurfId;
        surfs.write_count   = 1u;
    }
    if (waitSurfId != 0u && waitSurfId != targetSurfId) {
        surfs.wait_sids[0] = waitSurfId;
        surfs.wait_count   = 1u;
    }
    return [self submitIb1:ib1Iova dwords:ib1Dwords ib2Iova:ib2Iova ib2Dwords:ib2Dwords
                     flags:flags surfaces:&surfs];
}

- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags
                                surfaces:(const A830SlotSurfaces *)surfs {
    if (_sharedTarget) {
        return [_sharedTarget submitIb1:ib1Iova dwords:ib1Dwords ib2Iova:ib2Iova ib2Dwords:ib2Dwords
                                  flags:flags surfaces:surfs];
    }
    a830::runtime::CommitResult res{};
    if (!_ring || !_stat || ib1Dwords == 0u) return res;

    A830SlotSurfaces localSurfs{};
    if (surfs) localSurfs = *surfs;
    const uint32_t firstWrite = (localSurfs.write_count > 0u) ? localSurfs.write_sids[0] : 0u;
    const uint32_t firstWait  = (localSurfs.wait_count > 0u) ? localSurfs.wait_sids[0] : 0u;

    std::lock_guard<std::mutex> g(_submitRingLock);
    const uint64_t fence = _nextFence.fetch_add(1ULL, std::memory_order_relaxed);
    A830SubmitSlot slot{};
    slot.ib1_iova          = ib1Iova;
    slot.ib1_dwords        = ib1Dwords;
    slot.flags             = flags | ((localSurfs.wait_count > 0u) ? A830_SUBMIT_HAS_WAIT_SURFACE : 0u);
    slot.fence_seq         = fence;
    slot.ib2_iova          = ib2Iova;
    slot.ib2_dwords        = ib2Dwords;
    slot.target_surface_id = static_cast<uint64_t>(firstWrite);
    slot.wait_surface_id   = firstWait;
    slot.submit_ts_ns      = nowNs();

    // Async SurfaceFence: publish ALL target IOSurface write fences into the 16-entry
    // shared table BEFORE ring push so MiniIOSurfaceDrawn() and cross-slot hazard checks
    // observe every written surface immediately with ZERO syscalls!
    const uint32_t wn = (localSurfs.write_count <= A830_SLOT_MAX_WRITE_SURFS)
                            ? localSurfs.write_count : A830_SLOT_MAX_WRITE_SURFS;
    for (uint32_t wi = 0u; wi < wn; ++wi) {
        if (localSurfs.write_sids[wi] != 0u) {
            a830_ring_publish_pending_surface(_ring, localSurfs.write_sids[wi], fence);
        }
    }

    // Lock-free SPSC ring push (with per-slot multi-surface sidecar)
    while (!a830_ring_push_ex(_ring, &slot, &localSurfs)) {
        sched_yield();
    }
    _lastSubmittedFence.store(fence, std::memory_order_release);
    _totalCommits.fetch_add(1ULL, std::memory_order_relaxed);
    res.ok       = true;
    res.fenceSeq = fence;

    // Dekker sleep/wake handshake: ZERO syscalls while KMD is polling!
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&_stat->kmd_state, __ATOMIC_ACQUIRE) == A830_KMD_SLEEPING) {
        auto &io = a830::iokit::api();
        A830DoorbellReq dreq{};
        dreq.ctx_handle       = _ctxHandle;
        dreq.target_write_idx = __atomic_load_n(&_ring->hdr.write_idx, __ATOMIC_RELAXED);
        if (io.loaded()) io.callStruct(_conn, A830_METHOD_RING_DOORBELL, &dreq, sizeof(dreq), nullptr, nullptr);
        _totalDoorbells.fetch_add(1ULL, std::memory_order_relaxed);
        res.rangDoorbell = true;
    }
    return res;
}

- (void)waitForFenceSeq:(uint64_t)fenceSeq scheduledOnly:(BOOL)scheduledOnly {
    if (_sharedTarget) {
        [_sharedTarget waitForFenceSeq:fenceSeq scheduledOnly:scheduledOnly];
        return;
    }
    if (fenceSeq == 0ULL || !_stat || !_hwTs) return;
    const uint64_t startNs = nowNs();
    uint64_t lastWakeNs = 0ULL;
    uint32_t spins = 0u;
    auto checkTimeoutAndWake = [&]() -> uint64_t {
        const uint64_t now = nowNs();
        const uint64_t elapsed = now - startNs;
        if (elapsed > 5000000000ULL) return UINT64_MAX; // 5s safety cap
        // If KMD feeder entered its sleep window while GPU work is still retiring,
        // ring the doorbell once so it wakes immediately and retires done_fence.
        if (__atomic_load_n(&_stat->kmd_state, __ATOMIC_ACQUIRE) == A830_KMD_SLEEPING &&
            (now - lastWakeNs) >= 250000ULL) {
            auto &io = a830::iokit::api();
            A830DoorbellReq dreq{};
            dreq.ctx_handle       = _ctxHandle;
            dreq.target_write_idx = __atomic_load_n(&_ring->hdr.write_idx, __ATOMIC_RELAXED);
            if (io.loaded()) io.callStruct(_conn, A830_METHOD_RING_DOORBELL, &dreq, sizeof(dreq), nullptr, nullptr);
            _totalDoorbells.fetch_add(1ULL, std::memory_order_relaxed);
            lastWakeNs = now;
        }
        return elapsed;
    };
    while (true) {
        const uint64_t done = __atomic_load_n(&_stat->done_fence, __ATOMIC_ACQUIRE);
        if (done >= fenceSeq) break;
        if (scheduledOnly) {
            const uint64_t sched = __atomic_load_n(&_stat->scheduled_fence, __ATOMIC_ACQUIRE);
            if (sched >= fenceSeq) break;
        }
        if (spins < 4096u) {
            if ((spins & 63u) == 0u && checkTimeoutAndWake() == UINT64_MAX) break;
#if defined(__aarch64__)
            __asm__ volatile("yield");
#endif
        } else {
            const uint64_t elapsed = checkTimeoutAndWake();
            if (elapsed == UINT64_MAX) break;
            if (elapsed > 1000000ULL) {
                usleep(20);
            } else if ((spins & 15u) == 0u) {
                sched_yield();
            }
        }
        ++spins;
    }
    if (a830ProfEnabled()) {
        gA830Prof.waitFenceNs.fetch_add(nowNs() - startNs, std::memory_order_relaxed);
        gA830Prof.waitFenceCalls.fetch_add(1ULL, std::memory_order_relaxed);
    }
}

@end
