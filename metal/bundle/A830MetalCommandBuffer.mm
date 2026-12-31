// SPDX-License-Identifier: MIT
// A830DirectMetalCommandBuffer recording, coalesced commit and completion delivery.
#include "A830MetalInternal.h"

static dispatch_semaphore_t a830QueueSemaphore(id queue) {
    static Ivar ivar = nullptr;
    static std::atomic<bool> looked{false};
    if (!looked.load(std::memory_order_acquire)) {
        Class base = objc_getClass("_MTLCommandQueue");
        ivar = base ? class_getInstanceVariable(base, "_commandBufferSemaphore") : nullptr;
        looked.store(true, std::memory_order_release);
    }
    return (ivar && queue) ? reinterpret_cast<dispatch_semaphore_t>(object_getIvar(queue, ivar)) : nil;
}

static void a830ClearSemaphoreDebt(id commandBuffer) {
    static Ivar ivar = nullptr;
    static std::atomic<bool> looked{false};
    if (!looked.load(std::memory_order_acquire)) {
        Class base = objc_getClass("_MTLCommandBuffer");
        ivar = base ? class_getInstanceVariable(base, "_needsCommandBufferSemaphoreSignal") : nullptr;
        looked.store(true, std::memory_order_release);
    }
    if (ivar && commandBuffer) {
        *(reinterpret_cast<unsigned char *>((__bridge void *)commandBuffer) + ivar_getOffset(ivar)) = 0;
    }
}

static inline bool a830SyncCommitSurface() {
    static const bool sSync = []() {
        const char *e = std::getenv("A830_SYNC_COMMIT_SURFACE");
        return e && e[0] == '1';
    }();
    return sSync;
}

static void a830EmitPm4BatchToCommandBuffer(const a830::pm4::A830Pm4BatchBuilder &batch,
                                            A830DirectMetalCommandBuffer *cmdBuf) {
    if (batch.empty() || !cmdBuf || !cmdBuf->_queue) return;
    const bool prof = a830ProfEnabled();
    const uint64_t t0 = prof ? nowNs() : 0ULL;
    const uint64_t t1 = t0;

    NmPm4EmitConfig cfg{};
    cfg.max_dwords_per_ib  = 262144u;
    cfg.max_bo_refs_per_ib = 512u;
    cfg.max_relocs_per_ib  = 512u;
    cfg.max_segments       = 64u;
    cfg.chip_id            = NM_ADRENO830_CHIP_ID;
    cfg.flags              = NM_PM4_EMIT_FLAG_GMEM_IB2 | NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    NmPm4SegmentedResult res{};
    const NmEmitStatus st = nm_pm4_a830_emit_records_inprocess_borrowed(
        batch.commandsData(), static_cast<uint32_t>(batch.commandCount()),
        batch.payloadData(), batch.payloadBytes(),
        batch.batchFlags(), batch.asGen(), batch.batchId(), &cfg, &res);
    const uint64_t t2 = prof ? nowNs() : 0ULL;
    if (st == NM_EMIT_OK && res.words && res.word_count > 0u) {
        uint64_t ib2BaseIova = 0ULL;
        if (res.ib2_words && res.ib2_word_count > 0u) {
            auto ib2Slice = [cmdBuf->_queue allocIbSlice:res.ib2_word_count forCmdBuf:cmdBuf];
            if (ib2Slice.valid()) {
                std::memcpy(ib2Slice.cpuPtr, res.ib2_words, res.ib2_word_count * sizeof(uint32_t));
                ib2BaseIova = ib2Slice.iova;
                // Apply IB2-internal self-patches (segment_index == UINT32_MAX, e.g. GMEM fb-fetch
                // texture descriptor table references inside single-record GMEM draw IB2!).
                if (res.ib2_patches && res.ib2_patch_count > 0u) {
                    for (uint32_t pi = 0u; pi < res.ib2_patch_count; ++pi) {
                        const auto &p = res.ib2_patches[pi];
                        if (p.segment_index != UINT32_MAX) continue;
                        if (p.ib1_word_offset + 1u < res.ib2_word_count) {
                            const uint64_t target = ib2BaseIova + static_cast<uint64_t>(p.ib2_word_offset) * 4ULL;
                            ib2Slice.cpuPtr[p.ib1_word_offset + 0u] = static_cast<uint32_t>(target & 0xFFFFFFFFULL);
                            ib2Slice.cpuPtr[p.ib1_word_offset + 1u] = static_cast<uint32_t>(target >> 32);
                        }
                    }
                }
            }
        }
        for (uint32_t si = 0u; si < res.segment_count; ++si) {
            const auto &seg = res.segments[si];
            if (seg.word_count == 0u) continue;
            auto ib1Slice = [cmdBuf->_queue allocIbSlice:seg.word_count forCmdBuf:cmdBuf];
            if (!ib1Slice.valid()) continue;
            std::memcpy(ib1Slice.cpuPtr, res.words + seg.word_offset, seg.word_count * sizeof(uint32_t));
            // Note: NmPm4Ib2Patch.ib1_word_offset is segment-local (0-based within seg.ib_index).
            if (ib2BaseIova != 0ULL && res.ib2_patches && res.ib2_patch_count > 0u) {
                for (uint32_t pi = 0u; pi < res.ib2_patch_count; ++pi) {
                    const auto &p = res.ib2_patches[pi];
                    if (p.segment_index != seg.ib_index) continue;
                    if (p.ib1_word_offset + 1u < seg.word_count) {
                        const uint32_t localOff = p.ib1_word_offset;
                        const uint64_t target = ib2BaseIova + static_cast<uint64_t>(p.ib2_word_offset) * 4ULL;
                        ib1Slice.cpuPtr[localOff + 0u] = static_cast<uint32_t>(target & 0xFFFFFFFFULL);
                        ib1Slice.cpuPtr[localOff + 1u] = static_cast<uint32_t>(target >> 32);
                    }
                }
            }
            A830RecordedIb rec{};
            rec.ib1Iova   = ib1Slice.iova;
            rec.ib1Dwords = seg.word_count;
            [cmdBuf appendIb:rec];
        }
        if (prof) {
            const uint64_t t3 = nowNs();
            gA830Prof.passes.fetch_add(1ULL, std::memory_order_relaxed);
            gA830Prof.batchBuildNs.fetch_add(t1 - t0, std::memory_order_relaxed);
            gA830Prof.pm4EmitNs.fetch_add(t2 - t1, std::memory_order_relaxed);
            gA830Prof.ibCopyNs.fetch_add(t3 - t2, std::memory_order_relaxed);
            gA830Prof.ib1Dwords.fetch_add(res.word_count, std::memory_order_relaxed);
            gA830Prof.ib2Dwords.fetch_add(res.ib2_word_count, std::memory_order_relaxed);
            gA830Prof.segs.fetch_add(res.segment_count, std::memory_order_relaxed);
        }
    } else {
        const char *detail = nm_pm4_a830_last_error_detail() ? nm_pm4_a830_last_error_detail() : "(null)";
        fprintf(stderr, "[A830DirectMetal] pm4-a830 emit failed st=%d detail=%s cmds=%zu payload=%zu\n",
                static_cast<int>(st), detail, batch.commandCount(), batch.payloadBytes());
        if (batch.commandCount() > 0u && batch.commandsData() && batch.payloadData()) {
            // Locate the actual failing command index from "(cmd=N, ...)" and dump its active BEGIN_PASS.
            size_t failIdx = 0u;
            if (const char *p = std::strstr(detail, "cmd=")) {
                unsigned long parsed = std::strtoul(p + 4, nullptr, 10);
                if (parsed < batch.commandCount()) failIdx = static_cast<size_t>(parsed);
            }
            size_t rpIdx = failIdx;
            while (rpIdx > 0u && batch.commandsData()[rpIdx].opcode != NM_CMD_BEGIN_PASS) {
                --rpIdx;
            }
            const NmCommandRecord &cr = batch.commandsData()[rpIdx];
            if (cr.opcode == NM_CMD_BEGIN_PASS &&
                cr.payload_bytes >= sizeof(NmRenderPassBeginPayload) &&
                cr.payload_offset + sizeof(NmRenderPassBeginPayload) <= batch.payloadBytes()) {
                NmRenderPassBeginPayload rpd{};
                std::memcpy(&rpd, batch.payloadData() + cr.payload_offset, sizeof(rpd));
                fprintf(stderr, "[A830DirectMetal]   rp[cmd=%zu] %ux%u cc=%u ds=%u samp=%u mode=%u c0(va=0x%llx sz=%llu fmt=%u str=%u ld=%u st=%u fl=0x%x) ds(va=0x%llx fmt=%u str=%u ld=%u st=%u fl=0x%x)\n",
                        rpIdx, rpd.render_width, rpd.render_height, rpd.color_count, rpd.has_depth_stencil,
                        rpd.sample_count, rpd.render_mode,
                        (unsigned long long)rpd.colors[0].va, (unsigned long long)rpd.colors[0].size_bytes,
                        rpd.colors[0].pixel_format, rpd.colors[0].stride_bytes,
                        rpd.colors[0].load_action, rpd.colors[0].store_action, rpd.colors[0].flags,
                        (unsigned long long)rpd.depth_stencil.va, rpd.depth_stencil.pixel_format,
                        rpd.depth_stencil.stride_bytes, rpd.depth_stencil.load_action,
                        rpd.depth_stencil.store_action, rpd.depth_stencil.flags);
            }
        }
    }
    nm_pm4_a830_release_borrowed();
}

@implementation A830DirectMetalCommandBuffer

+ (void)initialize {
    if (self == [A830DirectMetalCommandBuffer class]) {
        attachProtocolIfPresent(self, "MTLCommandBuffer");
        attachProtocolIfPresent(self, "MTLCommandBufferSPI");
    }
}

- (instancetype)initWithA830Queue:(A830DirectMetalCommandQueue *)queue
               retainedReferences:(BOOL)retained {
    self = [super initWithQueue:reinterpret_cast<id<MTLCommandQueue>>(queue)
             retainedReferences:retained
           synchronousDebugMode:NO];
    if (!self) return nil;
    _queue              = queue;
    [queue borrowBatch:_batch retVec:_retainedPtrs];
    _batch.reset(1ULL, 1ULL, true);
    _retainedPtrs.clear();
    _cbLock                 = OS_UNFAIR_LOCK_INIT;
    _status                 = MTLCommandBufferStatusNotEnqueued;
    _writeIOSurfaceCount    = 0u;
    _readIOSurfaceCount     = 0u;
    _readIOSurfaceOverflow  = NO;
    _writeUbwc5             = NO;
    _writeLinear            = NO;
    _scratchSliceMask       = 0u;
    _ibSliceMask        = 0u;
    _localScratchIova   = 0ULL;
    _localScratchCpu    = nullptr;
    _localScratchRem    = 0u;
    _cpuWritebackBackings = nil;
    _retainedReferences = retained;
    _owesSlot.store(true, std::memory_order_release);
    _schedDispatched.store(false, std::memory_order_relaxed);
    _schedFinished.store(false, std::memory_order_relaxed);
    _compDispatched.store(false, std::memory_order_relaxed);
    _compFinished.store(false, std::memory_order_relaxed);
    _presentDrawables   = nil;
    _scheduledHandlers  = nil;
    _completedHandlers  = nil;
    _dirtyRtCount       = 0u;
    _dirtyRtOverflow    = false;
    _dirtyRtHasDepth    = false;
    std::memset(_retFilter, 0, sizeof(_retFilter));
    return self;
}

- (void)a830ReturnQueueSlot {
    if (!_owesSlot.exchange(false, std::memory_order_acq_rel)) return;
    a830ClearSemaphoreDebt(self);
    dispatch_semaphore_t sem = a830QueueSemaphore(_queue);
    if (sem) dispatch_semaphore_signal(sem);
}

- (void)dealloc {
    if (!_retainedPtrs.empty()) {
        for (const void *p : _retainedPtrs) {
            if (p) CFRelease(p);
        }
        _retainedPtrs.clear();
    }
    if (_queue) {
        [_queue returnBatch:_batch retVec:_retainedPtrs];
    }
    if (_scratchSliceMask || _ibSliceMask) {
        [_queue finishCommandBufferSlices:self fence:0ULL];
    }
    [self a830ReturnQueueSlot];
}

- (id<MTLDevice>)device { return [_queue device]; }
- (id<MTLCommandQueue>)commandQueue { return reinterpret_cast<id<MTLCommandQueue>>(_queue); }
- (MTLCommandBufferStatus)status { return _status; }
- (NSError *)error { return _error; }
- (BOOL)retainedReferences { return _retainedReferences; }
- (CFTimeInterval)kernelStartTime { return static_cast<double>(_commitNs) * 1e-9; }
- (CFTimeInterval)kernelEndTime   { return static_cast<double>(_commitNs) * 1e-9; }
- (CFTimeInterval)GPUStartTime    { return static_cast<double>(_commitNs) * 1e-9; }
- (CFTimeInterval)GPUEndTime      { return static_cast<double>(_completeNs ? _completeNs : _commitNs) * 1e-9; }
- (void)setResponsibleTaskIDs:(const unsigned int *)taskIDs count:(unsigned int)count { (void)taskIDs; (void)count; }
- (void)setProtectionOptions:(NSUInteger)options { _protectionOptions = options; }
- (NSUInteger)protectionOptions { return _protectionOptions; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}

- (void)retainResourceIfNeeded:(id)res {
    a830RetainResourceFast(self, res);
}

- (void)markDirtyRtIova:(uint64_t)iova isDepth:(BOOL)isDepth {
    if (iova == 0ULL) return;
    if (isDepth) _dirtyRtHasDepth = true;
    for (uint32_t i = 0u; i < _dirtyRtCount; ++i) {
        if (_dirtyRtIovas[i] == iova) return;
    }
    if (_dirtyRtCount < 16u) {
        _dirtyRtIovas[_dirtyRtCount++] = iova;
    } else {
        _dirtyRtOverflow = true;
    }
}

- (BOOL)isDirtyRtIova:(uint64_t)iova {
    if (iova == 0ULL || (_dirtyRtCount == 0u && !_dirtyRtOverflow)) return NO;
    if (_dirtyRtOverflow) return YES;
    for (uint32_t i = 0u; i < _dirtyRtCount; ++i) {
        if (_dirtyRtIovas[i] == iova) return YES;
    }
    return NO;
}

- (void)clearDirtyRts {
    _dirtyRtCount = 0u;
    _dirtyRtOverflow = false;
    _dirtyRtHasDepth = false;
}

- (void)flushPendingBatch {
    if (!_batch.empty()) {
        a830EmitPm4BatchToCommandBuffer(_batch, self);
        _batch.reset(1ULL, 1ULL, true);
    }
    [self clearDirtyRts];
}

- (void)appendIb:(const A830RecordedIb &)ib {
    _ibs.push_back(ib);
}

- (void)noteWriteIOSurface:(IOSurfaceRef)surf {
    [self noteWriteIOSurface:surf trackLayout:NO isUbwc5Now:NO];
}

- (void)noteWriteIOSurface:(IOSurfaceRef)surf trackLayout:(BOOL)trackLayout isUbwc5Now:(BOOL)isUbwc5Now {
    if (!surf) return;
    const uint32_t sid = IOSurfaceGetID(surf);
    if (sid == 0u) return;
    const uint8_t layoutTag = trackLayout ? (isUbwc5Now ? 1u : 2u) : 0u;
    if (trackLayout) {
        if (isUbwc5Now) _writeUbwc5  = YES;
        else            _writeLinear = YES;
    }
    for (uint8_t i = 0u; i < _writeIOSurfaceCount; ++i) {
        if (_writeIOSurfaces[i] == sid) {
            if (layoutTag != 0u) _writeIOSurfaceLayout[i] = layoutTag;
            return;
        }
    }
    if (_writeIOSurfaceCount < A830_SLOT_MAX_WRITE_SURFS) {
        _writeIOSurfaces[_writeIOSurfaceCount]      = sid;
        _writeIOSurfaceLayout[_writeIOSurfaceCount] = layoutTag;
        _writeIOSurfaceCount++;
    } else {
        // Always keep the last written surface (e.g. primary swapchain) tracked.
        _writeIOSurfaces[A830_SLOT_MAX_WRITE_SURFS - 1u]      = sid;
        _writeIOSurfaceLayout[A830_SLOT_MAX_WRITE_SURFS - 1u] = layoutTag;
    }
}

- (void)noteReadIOSurface:(IOSurfaceRef)surf {
    if (!surf) return;
    const uint32_t sid = IOSurfaceGetID(surf);
    if (sid == 0u) return;
    for (uint8_t i = 0u; i < _writeIOSurfaceCount; ++i) {
        if (_writeIOSurfaces[i] == sid) return;
    }
    for (uint8_t i = 0u; i < _readIOSurfaceCount; ++i) {
        if (_readIOSurfaces[i] == sid) return;
    }
    if (_readIOSurfaceCount < A830_SLOT_MAX_WAIT_SURFS) {
        _readIOSurfaces[_readIOSurfaceCount++] = sid;
    } else {
        _readIOSurfaceOverflow = YES;
    }
}

- (void)noteBackingCpuWriteback:(A830TextureBacking *)backing {
    if (!backing || ![backing needsCpuSync]) return;
    {
        std::lock_guard<std::mutex> g(backing->_syncLock);
        backing->_gpuDirty = YES;
    }
    if (!_cpuWritebackBackings) _cpuWritebackBackings = [NSMutableArray array];
    if (![_cpuWritebackBackings containsObject:backing]) [_cpuWritebackBackings addObject:backing];
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    return reinterpret_cast<id<MTLComputeCommandEncoder>>([[A830DirectMetalComputeEncoder alloc] initWithA830CommandBuffer:self]);
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type {
    (void)type;
    return [self computeCommandEncoder];
}

- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    return reinterpret_cast<id<MTLBlitCommandEncoder>>([[A830DirectMetalBlitEncoder alloc] initWithA830CommandBuffer:self]);
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc {
    const uint64_t rp0 = a830ProfEnabled() ? nowNs() : 0ULL;
    if (a830DebugQcEnabled()) {
        MTLRenderPassColorAttachmentDescriptor *c0 = desc.colorAttachments[0];
        fprintf(stderr, "[A830Dbg] newRenderEnc c0=%p(%lux%lu fmt=%lu load=%lu store=%lu) d=%p s=%p\n",
                (__bridge void *)c0.texture,
                c0.texture ? (unsigned long)c0.texture.width : 0UL,
                c0.texture ? (unsigned long)c0.texture.height : 0UL,
                c0.texture ? (unsigned long)c0.texture.pixelFormat : 0UL,
                (unsigned long)c0.loadAction, (unsigned long)c0.storeAction,
                (__bridge void *)desc.depthAttachment.texture,
                (__bridge void *)desc.stencilAttachment.texture);
    }
    id<MTLRenderCommandEncoder> enc = reinterpret_cast<id<MTLRenderCommandEncoder>>([[A830DirectMetalRenderEncoder alloc] initWithA830CommandBuffer:self descriptor:desc]);
    if (rp0) {
        gA830Prof.rpCount.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.rpInitNs.fetch_add(nowNs() - rp0, std::memory_order_relaxed);
    }
    return enc;
}

- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc { (void)desc; return nil; }
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder { return nil; }
- (id)accelerationStructureCommandEncoder { return nil; }

- (void)presentDrawable:(id<MTLDrawable>)drawable {
    if (!drawable) return;
    if (!_presentDrawables) _presentDrawables = [NSMutableArray array];
    [_presentDrawables addObject:drawable];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime {
    (void)presentationTime;
    [self presentDrawable:drawable];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {
    (void)duration;
    [self presentDrawable:drawable];
}

- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    if ([event isKindOfClass:[A830DirectMetalSharedEvent class]]) {
        _pendingSignals.push_back(A830PendingEventSignal{ reinterpret_cast<A830DirectMetalSharedEvent *>(event), value });
        [self retainResourceIfNeeded:event];
    }
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    if ([event isKindOfClass:[A830DirectMetalSharedEvent class]]) {
        _pendingWaits.push_back(A830PendingEventSignal{ reinterpret_cast<A830DirectMetalSharedEvent *>(event), value });
        [self retainResourceIfNeeded:event];
    }
}

static thread_local const void *sA830DeliveringCb = nullptr;

- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    MTLCommandBufferHandler copied = [block copy];
    bool alreadyScheduled = false;
    os_unfair_lock_lock(&_cbLock);
    if (_status >= MTLCommandBufferStatusScheduled) {
        alreadyScheduled = true;
    } else {
        if (!_scheduledHandlers) _scheduledHandlers = [NSMutableArray array];
        [_scheduledHandlers addObject:copied];
    }
    os_unfair_lock_unlock(&_cbLock);
    if (alreadyScheduled) {
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(_queue->_handlerQueue, ^{
            const void *prev = sA830DeliveringCb;
            sA830DeliveringCb = (__bridge const void *)strongSelf;
            copied(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            sA830DeliveringCb = prev;
        });
    }
}

- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    MTLCommandBufferHandler copied = [block copy];
    bool alreadyCompleted = false;
    os_unfair_lock_lock(&_cbLock);
    if (_status >= MTLCommandBufferStatusCompleted) {
        alreadyCompleted = true;
    } else {
        if (!_completedHandlers) _completedHandlers = [NSMutableArray array];
        [_completedHandlers addObject:copied];
    }
    os_unfair_lock_unlock(&_cbLock);
    if (alreadyCompleted) {
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(_queue->_handlerQueue, ^{
            const void *prev = sA830DeliveringCb;
            sA830DeliveringCb = (__bridge const void *)strongSelf;
            copied(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            sA830DeliveringCb = prev;
        });
    }
}

- (void)enqueue {
    os_unfair_lock_lock(&_cbLock);
    if (_status == MTLCommandBufferStatusNotEnqueued) {
        _status = MTLCommandBufferStatusEnqueued;
    }
    os_unfair_lock_unlock(&_cbLock);
}

- (void)commit {
    os_unfair_lock_lock(&_cbLock);
    if (_status >= MTLCommandBufferStatusCommitted) {
        os_unfair_lock_unlock(&_cbLock);
        return;
    }
    _status = MTLCommandBufferStatusCommitted;
    os_unfair_lock_unlock(&_cbLock);

    // Wait on any deferred MTLSharedEvent waits before pushing GPU work
    if (!_pendingWaits.empty()) {
        const uint64_t waitStart = nowNs();
        for (const auto &w : _pendingWaits) {
            while (w.event && w.event->_signaledValue.load(std::memory_order_acquire) < w.value) {
                if ((nowNs() - waitStart) > 2000000000ULL) break;
                sched_yield();
            }
        }
        if (a830ProfEnabled()) {
            gA830Prof.pendWaitCalls.fetch_add(1ULL, std::memory_order_relaxed);
            gA830Prof.pendWaitNs.fetch_add(nowNs() - waitStart, std::memory_order_relaxed);
        }
        _pendingWaits.clear();
    }

    const uint64_t reap0 = a830ProfEnabled() ? nowNs() : 0ULL;
    [_queue reapRetiredResources];
    if (reap0) gA830Prof.reapNs.fetch_add(nowNs() - reap0, std::memory_order_relaxed);
    // Emit all coalesced render & blit passes in this command buffer into a single IB1
    // (1 HWSCHED submission per CB instead of 1 per pass -> sub-20us scheduled_fence!).
    [self flushPendingBatch];
    _commitNs = nowNs();

    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    uint64_t lastFence = 0ULL;
    const size_t ibCount = _ibs.size();
    if (a830ProfEnabled()) {
        gA830Prof.ibsSubmitted.fetch_add(static_cast<uint64_t>(ibCount), std::memory_order_relaxed);
    }
    for (size_t idx = 0; idx < ibCount; ++idx) {
        const auto &ib = _ibs[idx];
        A830SlotSurfaces surfs{};
        uint32_t sFlags = ib.flags;
        if (idx == 0u) {
            surfs.wait_count = _readIOSurfaceCount;
            for (uint8_t k = 0u; k < _readIOSurfaceCount; ++k) {
                surfs.wait_sids[k] = _readIOSurfaces[k];
            }
            if (_readIOSurfaceOverflow) {
                sFlags |= A830_SUBMIT_WAIT_ALL_READS;
            }
        }
        if (idx + 1u == ibCount) {
            surfs.write_count = _writeIOSurfaceCount;
            uint32_t ubwcMask = 0u;
            uint32_t linMask  = 0u;
            for (uint8_t k = 0u; k < _writeIOSurfaceCount; ++k) {
                surfs.write_sids[k] = _writeIOSurfaces[k];
                if (_writeIOSurfaceLayout[k] == 1u) ubwcMask |= (1u << k);
                else if (_writeIOSurfaceLayout[k] == 2u) linMask |= (1u << k);
            }
            surfs.write_ubwc5_mask  = ubwcMask;
            surfs.write_linear_mask = linMask;
            if (linMask != 0u && ubwcMask == 0u) {
                sFlags |= A830_SUBMIT_LINEAR_WRITE;
            } else if (ubwcMask != 0u && linMask == 0u) {
                sFlags |= A830_SUBMIT_UBWC5_WRITE;
            } else if (ubwcMask == 0u && linMask == 0u) {
                if (_writeLinear) sFlags |= A830_SUBMIT_LINEAR_WRITE;
                else if (_writeUbwc5) sFlags |= A830_SUBMIT_UBWC5_WRITE;
            }
        }
        auto res = [_queue submitIb1:ib.ib1Iova dwords:ib.ib1Dwords
                             ib2Iova:ib.ib2Iova ib2Dwords:ib.ib2Dwords
                               flags:sFlags surfaces:&surfs];
        if (res.ok) lastFence = res.fenceSeq;
    }
    if (lastFence == 0ULL) {
        lastFence = [_queue lastSubmittedFence];
    }
    _submittedFence = lastFence;

    // Stamp exact submitted fence onto every scratch/IB ring slice touched by this CB
    // and release our uncommitted active hold so the ring can advance safely!
    [_queue finishCommandBufferSlices:self fence:lastFence];

    // Keep all referenced BOs/textures alive in EpochReclaimPool until GPU retires `lastFence`
    // even for fire-and-forget async commits with no completion handler (zero NSArray copy!).
    if (ibCount > 0 && lastFence > 0ULL && !_retainedPtrs.empty()) {
        const uint64_t rc0 = a830ProfEnabled() ? nowNs() : 0ULL;
        [_queue deferRetainedPtrs:_retainedPtrs untilFence:lastFence];
        if (rc0) gA830Prof.retainNs.fetch_add(nowNs() - rc0, std::memory_order_relaxed);
    }

    // Return the _MTLCommandQueue semaphore slot immediately after ring push
    // so long-running processes never stall after 64 command buffers.
    [self a830ReturnQueueSlot];

    // Phase 8: True zero-wait async -commit! `submitIb1:` has already published
    // `(_writeIOSurfaceID, lastFence)` atomically into shared CL0 `pending_surf[4]`,
    // which `MiniIOSurfaceDrawn()` and `isCrossSlotHazard()` observe lock-free without
    // stalling backboardd's CPU thread behind cross-slot waits or DCVS transitions.
    // (`A830_SYNC_COMMIT_SURFACE=1` restores Phase 7 synchronous wait for debugging.)
    if (a830SyncCommitSurface() && _writeIOSurfaceCount > 0u && lastFence > 0ULL) {
        [_queue waitForFenceSeq:lastFence scheduledOnly:YES];
    }

    // Apple Metal async completion contract (matches AnnibaleMetal):
    //   1. `scheduledHandlers` are dispatched immediately onto `_handlerQueue` (the caller's
    //      `setCompletionQueue:` if set), NEVER blocking `_handlerQueue` on GPU EOP!
    //   2. GPU EOP waiting runs EXCLUSIVELY on our private `_fenceWaitQueue`, which then
    //      dispatches `completedHandlers` onto the same serial `_handlerQueue` so scheduled
    //      handlers strictly precede completed handlers without ever stalling QuartzCore!
    NSArray<MTLCommandBufferHandler> *schedCopy = nil;
    bool needsComplete = false;
    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusScheduled) {
        _status = MTLCommandBufferStatusScheduled;
    }
    if (_scheduledHandlers.count > 0) {
        schedCopy = [_scheduledHandlers copy];
        [_scheduledHandlers removeAllObjects];
        _schedDispatched.store(true, std::memory_order_release);
    } else {
        _schedFinished.store(true, std::memory_order_release);
    }
    needsComplete = (_completedHandlers.count > 0 ||
                     _presentDrawables.count > 0 || !_pendingSignals.empty() ||
                     (_cpuWritebackBackings && _cpuWritebackBackings.count > 0));
    if (needsComplete) {
        _compDispatched.store(true, std::memory_order_release);
    }
    os_unfair_lock_unlock(&_cbLock);

    dispatch_queue_t handlerQ = _queue->_handlerQueue;
    if (schedCopy && schedCopy.count > 0) {
        if (a830ProfEnabled()) gA830Prof.hasSchedCb.fetch_add(1ULL, std::memory_order_relaxed);
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(handlerQ, ^{
            const void *prev = sA830DeliveringCb;
            sA830DeliveringCb = (__bridge const void *)strongSelf;
            for (MTLCommandBufferHandler h in schedCopy) {
                h(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            }
            sA830DeliveringCb = prev;
            strongSelf->_schedFinished.store(true, std::memory_order_release);
        });
    }
    if (needsComplete) {
        if (a830ProfEnabled()) gA830Prof.hasCompCb.fetch_add(1ULL, std::memory_order_relaxed);
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(_queue->_fenceWaitQueue, ^{
            [strongSelf a830FinishOnFenceThread:handlerQ];
        });
    }
    if (a830ProfEnabled()) {
        gA830Prof.commitNs.fetch_add(nowNs() - _commitNs, std::memory_order_relaxed);
        const uint64_t n = gA830Prof.commits.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
        if ((n & 63ULL) == 0ULL) {
            a830ProfDumpAndReset("bb64");
        }
    }
}

- (void)commitWithDeadline:(NSUInteger)deadline { (void)deadline; [self commit]; }
- (void)commitAndHold { [self commit]; }
- (void)commitWithOptions:(NSDictionary *)options { (void)options; [self commit]; }
- (void)addPurgedResource:(id<MTLResource>)resource { (void)resource; }
- (void)addPurgedHeap:(id<MTLHeap>)heap { (void)heap; }

- (void)a830FinishOnFenceThread:(dispatch_queue_t)handlerQ {
    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusCommitted || _status >= MTLCommandBufferStatusCompleted) {
        os_unfair_lock_unlock(&_cbLock);
        _compFinished.store(true, std::memory_order_release);
        return;
    }
    const uint64_t fence = _submittedFence;
    os_unfair_lock_unlock(&_cbLock);

    if (fence > 0ULL) {
        const uint64_t wt0 = a830ProfEnabled() ? nowNs() : 0ULL;
        [_queue waitForFenceSeq:fence scheduledOnly:NO];
        if (wt0) {
            gA830Prof.directWaitCompCalls.fetch_add(1ULL, std::memory_order_relaxed);
            gA830Prof.directWaitCompNs.fetch_add(nowNs() - wt0, std::memory_order_relaxed);
        }
    }

    NSArray<MTLCommandBufferHandler> *compCopy    = nil;
    NSArray<id<MTLDrawable>> *drawablesCopy       = nil;
    NSArray<A830TextureBacking *> *writebackCopy  = nil;
    std::vector<A830PendingEventSignal> sigsCopy;

    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusCompleted) {
        _completeNs = nowNs();
        _status = MTLCommandBufferStatusCompleted;
        sigsCopy.swap(_pendingSignals);
        if (_cpuWritebackBackings && _cpuWritebackBackings.count > 0) {
            writebackCopy = [_cpuWritebackBackings copy];
            [_cpuWritebackBackings removeAllObjects];
        }
        if (_presentDrawables.count > 0) {
            drawablesCopy = [_presentDrawables copy];
            [_presentDrawables removeAllObjects];
        }
        if (_completedHandlers.count > 0) {
            compCopy = [_completedHandlers copy];
            [_completedHandlers removeAllObjects];
        }
    }
    os_unfair_lock_unlock(&_cbLock);

    for (A830TextureBacking *bk in writebackCopy) {
        [bk syncToIOSurface];
    }
    for (auto &sig : sigsCopy) {
        if (sig.event) [sig.event setSignaledValue:sig.value];
    }
    for (id<MTLDrawable> d in drawablesCopy) {
        [d present];
    }
    const uint64_t reap0 = a830ProfEnabled() ? nowNs() : 0ULL;
    [_queue reapRetiredResources];
    if (reap0) gA830Prof.reapNs.fetch_add(nowNs() - reap0, std::memory_order_relaxed);

    if (compCopy && compCopy.count > 0) {
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(handlerQ, ^{
            const void *prev = sA830DeliveringCb;
            sA830DeliveringCb = (__bridge const void *)strongSelf;
            for (MTLCommandBufferHandler h in compCopy) {
                h(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            }
            sA830DeliveringCb = prev;
            strongSelf->_compFinished.store(true, std::memory_order_release);
        });
    } else {
        _compFinished.store(true, std::memory_order_release);
    }
}

- (void)waitUntilScheduled {
    if (sA830DeliveringCb == (__bridge const void *)self) return;
    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusCommitted) {
        os_unfair_lock_unlock(&_cbLock);
        return;
    }
    const uint64_t fence = _submittedFence;
    os_unfair_lock_unlock(&_cbLock);

    if (fence > 0ULL) {
        const uint64_t wt0 = a830ProfEnabled() ? nowNs() : 0ULL;
        [_queue waitForFenceSeq:fence scheduledOnly:YES];
        if (wt0) {
            gA830Prof.directWaitSchedCalls.fetch_add(1ULL, std::memory_order_relaxed);
            gA830Prof.directWaitSchedNs.fetch_add(nowNs() - wt0, std::memory_order_relaxed);
        }
    }
    if (_schedDispatched.load(std::memory_order_acquire)) {
        while (!_schedFinished.load(std::memory_order_acquire)) {
            sched_yield();
        }
    }
}

- (void)waitUntilCompleted {
    if (sA830DeliveringCb == (__bridge const void *)self) return;
    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusCommitted) {
        os_unfair_lock_unlock(&_cbLock);
        return;
    }
    const bool alreadyDone = (_status >= MTLCommandBufferStatusCompleted);
    const uint64_t fence = _submittedFence;
    os_unfair_lock_unlock(&_cbLock);

    if (alreadyDone) {
        if (_compDispatched.load(std::memory_order_acquire)) {
            while (!_compFinished.load(std::memory_order_acquire)) {
                sched_yield();
            }
        }
        return;
    }

    if (fence > 0ULL) {
        const uint64_t wt0 = a830ProfEnabled() ? nowNs() : 0ULL;
        [_queue waitForFenceSeq:fence scheduledOnly:NO];
        if (wt0) {
            gA830Prof.directWaitCompCalls.fetch_add(1ULL, std::memory_order_relaxed);
            gA830Prof.directWaitCompNs.fetch_add(nowNs() - wt0, std::memory_order_relaxed);
        }
    }
    if (_compDispatched.load(std::memory_order_acquire)) {
        while (!_compFinished.load(std::memory_order_acquire)) {
            sched_yield();
        }
        return;
    }
    // Synchronous commit with no async completion handlers dispatched: finalize inline.
    [self a830FinishOnFenceThread:_queue->_handlerQueue];
}

@end
