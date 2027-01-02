// SPDX-License-Identifier: MIT
// A830DirectMetalCommandBuffer recording, coalesced commit and completion delivery.
#include "A830MetalDeviceClass.h"
#include "A830MetalResources.h"
#include "A830MetalQueue.h"
#include "A830MetalEncoders.h"
#include "a830_pm4/a830_hw_regs.h"
#include "a830_pm4/a830_pm4_encoder.h"

struct A830DeferredSync {
    std::mutex              lock;
    std::condition_variable cond;
    bool                    ready = false;
};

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

static inline void a830ResetCmdBufBumpCursors(A830DirectMetalCommandBuffer *cb) {
    a830CmdBufBump(cb) = A830CmdBufBumpAllocs{};
    cb->_directIb1Stream          = a830_pm4_stream_t{};
    cb->_directIb1SegIova         = 0ULL;
    cb->_directIb1SegWordCap      = 0u;
    cb->_directIb1BaseWord        = 0u;
    cb->_directIb1IbIndex         = SIZE_MAX;
    cb->_directIb1PreambleEmitted = 0u;
    cb->_directCcuColorDirty      = 0u;
    cb->_directCcuDepthDirty      = 0u;
    cb->_directUcheDirty          = 0u;
    cb->_directInComputeMode      = 0u;
    cb->_directSysmemEndDeferred  = 0u;
}

static a830_pm4_stream_t *a830OpsEnsureCb(void *ctx, uint32_t minDw) {
    a830_pm4_stream_t *s = nullptr;
    return a830CmdBufEnsureDirectIb1((__bridge A830DirectMetalCommandBuffer *)ctx, minDw, &s)
        ? s : nullptr;
}

static a830_pm4_stream_t *a830OpsEnsureSealCb(void *ctx, uint32_t minDw) {
    A830DirectMetalCommandBuffer *cb = (__bridge A830DirectMetalCommandBuffer *)ctx;
    return (cb->_directIb1SegIova != 0ULL &&
            cb->_directIb1Stream.word_count + minDw <= cb->_directIb1SegWordCap)
        ? &cb->_directIb1Stream : nullptr;
}

static void a830OpsCommitCb(void *ctx) {
    a830CmdBufCommitDirectIb1((__bridge A830DirectMetalCommandBuffer *)ctx);
}

A830_INTERNAL A830DirectIb1Ops a830CmdBufDirectIb1Ops(A830DirectMetalCommandBuffer *cb) {
    A830DirectIb1Ops ops{};
    ops.ctx                 = (__bridge void *)cb;
    ops.ensure              = a830OpsEnsureCb;
    ops.commit              = a830OpsCommitCb;
    ops.ccu_color_dirty     = &cb->_directCcuColorDirty;
    ops.ccu_depth_dirty     = &cb->_directCcuDepthDirty;
    ops.uche_dirty          = &cb->_directUcheDirty;
    ops.in_compute_mode     = &cb->_directInComputeMode;
    ops.sysmem_end_deferred = &cb->_directSysmemEndDeferred;
    return ops;
}

A830_INTERNAL BOOL a830CmdBufAllocIb2(A830DirectMetalCommandBuffer *cb,
                                      uint32_t minDwords,
                                      uint32_t **outCpu,
                                      uint64_t *outIova,
                                      uint32_t *outCapDwords) {
    A830CmdBufBumpAllocs &bump = a830CmdBufBump(cb);
    if (bump.ib2RemDw < minDwords) {
        const uint32_t chunkDw = (minDwords > 16384u) ? minDwords : 16384u;
        auto slice = [a830CmdBufQueue(cb) allocIbSlice:chunkDw forCmdBuf:cb];
        if (!slice.valid()) {
            *outCpu = nullptr;
            *outIova = 0ULL;
            *outCapDwords = 0u;
            return NO;
        }
        bump.ib2Cpu   = slice.cpuPtr;
        bump.ib2Iova  = slice.iova;
        bump.ib2RemDw = slice.capacityDwords;
    }
    *outCpu = bump.ib2Cpu;
    *outIova = bump.ib2Iova;
    *outCapDwords = bump.ib2RemDw;
    return YES;
}

A830_INTERNAL void a830CmdBufCommitIb2(A830DirectMetalCommandBuffer *cb, uint32_t wordsWritten) {
    if (wordsWritten == 0u) return;
    A830CmdBufBumpAllocs &bump = a830CmdBufBump(cb);
    const uint32_t alignedDw = std::min(bump.ib2RemDw, (wordsWritten + 15u) & ~15u);
    bump.ib2Cpu   += alignedDw;
    bump.ib2Iova  += static_cast<uint64_t>(alignedDw) * 4ULL;
    bump.ib2RemDw -= alignedDw;
}

static a830_status_t a830EmitDirectIb1SiliconInvariants(a830_pm4_stream_t *s) {
    a830_status_t st = a830_pm4_emit_reg(s, PM4_A830_REG_PC_POS_BUF_GMEM_SIZE, PM4_A830_SYSMEM_VPC_POS_BUF_SIZE);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(s, A830_REG_PC_MODE_CNTL, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(s, A830_REG_GRAS_LRZ_CNTL, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(s, A830_REG_GRAS_LRZ_DEPTH_BUFFER_INFO, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(s, A830_REG_A6XX_RB_LRZ_CNTL, 0u);
    if (st != A830_OK) return st;
    const uint32_t visOverride = 1u;
    st = a830_pm4_emit_pkt7(s, A830_CP_SET_VISIBILITY_OVERRIDE, &visOverride, 1u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(s, PM4_A830_REG_SP_GFX_BINDLESS_INVALIDATE, PM4_A830_BINDLESS_INVALIDATE_ALL_SLOTS);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(s, PM4_A830_REG_SP_CS_BINDLESS_INVALIDATE, PM4_A830_BINDLESS_INVALIDATE_ALL_SLOTS);
    if (st != A830_OK) return st;
    return a830_pm4_emit_reg(s, PM4_A830_REG_SP_UPDATE_CNTL, PM4_A830_SP_UPDATE_ALL);
}

A830_INTERNAL void a830CmdBufCommitDirectIb1(A830DirectMetalCommandBuffer *cb) {
    if (cb->_directIb1SegIova == 0ULL) return;
    const uint32_t newWords = cb->_directIb1Stream.word_count;
    if (newWords <= cb->_directIb1BaseWord) return;
    if (cb->_directIb1IbIndex != SIZE_MAX && cb->_directIb1IbIndex + 1u == cb->_ibCount) {
        a830CmdBufIbAt(cb, cb->_directIb1IbIndex).ib1Dwords = newWords;
    } else {
        A830RecordedIb rec{};
        rec.ib1Iova   = cb->_directIb1SegIova;
        rec.ib1Dwords = newWords;
        // Keep rec.flags == 0u (A830_IB_SEG_* bits collide with A830_SUBMIT_* ring flags).
        a830CmdBufPushIb(cb, rec);
        cb->_directIb1IbIndex = static_cast<size_t>(cb->_ibCount - 1u);
    }
    cb->_directIb1BaseWord = newWords;
}

A830_INTERNAL void a830CmdBufSealDirectIb1(A830DirectMetalCommandBuffer *cb, BOOL emitGpuTsEnd) {
    if (cb->_directIb1SegIova == 0ULL) return;
    if (cb->_directSysmemEndDeferred != 0u) {
        A830DirectIb1Ops sealOps = a830CmdBufDirectIb1Ops(cb);
        sealOps.ensure = a830OpsEnsureSealCb;
        (void)a830_direct_settle_sysmem_end(&sealOps);
    }
    const bool cleanC = (cb->_directCcuColorDirty != 0u);
    const bool cleanD = (cb->_directCcuDepthDirty != 0u);
    const bool cleanU = (cb->_directUcheDirty != 0u);
    if ((cleanC || cleanD || cleanU) &&
        cb->_directIb1IbIndex != SIZE_MAX &&
        cb->_directIb1Stream.word_count + 24u <= cb->_directIb1SegWordCap) {
        (void)a830_pm4_emit_segment_end_clean(&cb->_directIb1Stream, cleanC, cleanD, cleanU);
    }
    if (emitGpuTsEnd && cb->_gpuTsStartEmitted && !cb->_gpuTsEndEmitted &&
        cb->_gpuTsCpuPtr != nullptr &&
        cb->_directIb1Stream.word_count + 5u <= cb->_directIb1SegWordCap) {
        a830_pm4_stream_t *s = &cb->_directIb1Stream;
        const uint32_t regToMemCfg =
            (PM4_A830_REG_CP_ALWAYS_ON_COUNTER & 0x3FFFFu) | (2u << 18u) | (1u << 30u);
        const uint64_t endTsVa = cb->_gpuTsGpuVa + 8ULL;
        s->words[s->word_count++] = a830::pm4::pkt7Header(a830::pm4::kCpWaitForIdle, 0u);
        s->words[s->word_count++] = a830::pm4::pkt7Header(a830::pm4::kCpRegToMem, 3u);
        s->words[s->word_count++] = regToMemCfg;
        s->words[s->word_count++] = static_cast<uint32_t>(endTsVa & 0xFFFFFFFFULL);
        s->words[s->word_count++] = static_cast<uint32_t>(endTsVa >> 32u);
        cb->_gpuTsEndEmitted = 1u;
    }
    a830CmdBufCommitDirectIb1(cb);
    A830CmdBufBumpAllocs &bump = a830CmdBufBump(cb);
    if (cb->_directIb1IbIndex != SIZE_MAX && cb->_directIb1Stream.word_count > 0u) {
        const uint32_t alignedDw = std::min(bump.ib1RemDw, (cb->_directIb1Stream.word_count + 15u) & ~15u);
        bump.ib1Cpu   += alignedDw;
        bump.ib1Iova  += static_cast<uint64_t>(alignedDw) * 4ULL;
        bump.ib1RemDw -= alignedDw;
    }
    cb->_directIb1Stream          = a830_pm4_stream_t{};
    cb->_directIb1SegIova         = 0ULL;
    cb->_directIb1SegWordCap      = 0u;
    cb->_directIb1BaseWord        = 0u;
    cb->_directIb1IbIndex         = SIZE_MAX;
    cb->_directIb1PreambleEmitted = 0u;
    cb->_directCcuColorDirty      = 0u;
    cb->_directCcuDepthDirty      = 0u;
    cb->_directUcheDirty          = 0u;
    cb->_directInComputeMode      = 0u;
    cb->_directSysmemEndDeferred  = 0u;
}

A830_INTERNAL BOOL a830CmdBufEnsureDirectIb1(A830DirectMetalCommandBuffer *cb,
                                             uint32_t minDwords,
                                             a830_pm4_stream_t **outStream) {
    // Reserve 24u deferred sysmem settle + 24u segment_end_clean + 5u inline GPU tsEnd (+ slack).
    constexpr uint32_t kTailReserveDw = 56u;
    constexpr uint32_t kPreambleReserveDw = 204u; // 176u preamble + 18u invariants + 4u tsStart + slack
    if (cb->_directIb1SegIova != 0ULL &&
        cb->_directIb1Stream.word_count + minDwords + kTailReserveDw <= cb->_directIb1SegWordCap) {
        cb->_directIb1BaseWord = cb->_directIb1Stream.word_count;
        *outStream = &cb->_directIb1Stream;
        return YES;
    }
    a830CmdBufSealDirectIb1(cb, NO);
    const uint32_t reqDw = minDwords + kPreambleReserveDw + kTailReserveDw;
    A830CmdBufBumpAllocs &bump = a830CmdBufBump(cb);
    if (bump.ib1RemDw < reqDw) {
        const uint32_t chunkDw = (reqDw > 16384u) ? reqDw : 16384u;
        auto slice = [a830CmdBufQueue(cb) allocIbSlice:chunkDw forCmdBuf:cb];
        if (!slice.valid()) {
            *outStream = nullptr;
            return NO;
        }
        bump.ib1Cpu   = slice.cpuPtr;
        bump.ib1Iova  = slice.iova;
        bump.ib1RemDw = slice.capacityDwords;
    }
    if (a830_pm4_init(&cb->_directIb1Stream, bump.ib1Cpu, bump.ib1RemDw, nullptr, bump.ib1Iova) != A830_OK ||
        a830_pm4_emit_preamble_a830(&cb->_directIb1Stream, 0ULL, 0ULL) != A830_OK ||
        a830EmitDirectIb1SiliconInvariants(&cb->_directIb1Stream) != A830_OK) {
        cb->_directIb1Stream = a830_pm4_stream_t{};
        *outStream = nullptr;
        return NO;
    }
    if (!cb->_gpuTsStartEmitted && cb->_ibCount == 0u) {
        A830DirectMetalCommandQueue *pq = [cb->_queue canonicalPrimaryQueue];
        if ((a830RuntimeCtrlFlags(a830QueueStat(pq)) & A830_CTRL_GPU_TIMESTAMPS) != 0u) {
            A830DirectMetalDevice *dev = a830QueueDevice(pq);
            if (dev && [dev a830AllocEventSlotOutIova:&cb->_gpuTsGpuVa outCpuPtr:&cb->_gpuTsCpuPtr outSlotId:&cb->_gpuTsSlotId]) {
                __atomic_store_n(&cb->_gpuTsCpuPtr[0], 0ULL, __ATOMIC_RELEASE);
                __atomic_store_n(&cb->_gpuTsCpuPtr[1], 0ULL, __ATOMIC_RELEASE);
                const uint32_t regToMemCfg =
                    (PM4_A830_REG_CP_ALWAYS_ON_COUNTER & 0x3FFFFu) | (2u << 18u) | (1u << 30u);
                a830_pm4_stream_t *s = &cb->_directIb1Stream;
                s->words[s->word_count++] = a830::pm4::pkt7Header(a830::pm4::kCpRegToMem, 3u);
                s->words[s->word_count++] = regToMemCfg;
                s->words[s->word_count++] = static_cast<uint32_t>(cb->_gpuTsGpuVa & 0xFFFFFFFFULL);
                s->words[s->word_count++] = static_cast<uint32_t>(cb->_gpuTsGpuVa >> 32u);
                cb->_gpuTsStartEmitted = 1u;
            }
        }
    }
    cb->_directIb1SegIova         = bump.ib1Iova;
    cb->_directIb1SegWordCap      = bump.ib1RemDw;
    cb->_directIb1BaseWord        = cb->_directIb1Stream.word_count;
    cb->_directIb1IbIndex         = SIZE_MAX;
    cb->_directIb1PreambleEmitted = 1u;
    *outStream = &cb->_directIb1Stream;
    return YES;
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
    // ObjC alloc zero-initializes all ivars via calloc; write only non-zero defaults.
    _queue              = queue;
    _cbLock             = OS_UNFAIR_LOCK_INIT;
    _gpuTsSlotId        = UINT32_MAX;
    _directIb1IbIndex   = SIZE_MAX;
    _retainedReferences = retained;
    _owesSlot.store(true, std::memory_order_release);
    _dirtyRtEpoch       = 1u;
    _retFilterEpoch     = 1u;
    return self;
}

// Single-owner state handoff: queue pool <-> CB idle slot <-> active encoder._st (zero race, zero lock).
- (A830RenderEncoderState *)a830AcquireRenderEncoderState {
    if (A830RenderEncoderState *s = _cachedRenderState) {
        _cachedRenderState = nullptr;
        return s;
    }
    return [_queue borrowRenderEncoderState];
}

- (void)a830ReleaseRenderEncoderState:(A830RenderEncoderState *)state {
    state->resetForReuse();
    if (!_cachedRenderState) {
        _cachedRenderState = state;
    } else {
        [_queue returnRenderEncoderState:state];
    }
}

- (A830ComputeEncoderState *)a830AcquireComputeEncoderState {
    if (A830ComputeEncoderState *s = _cachedComputeState) {
        _cachedComputeState = nullptr;
        return s;
    }
    return [_queue borrowComputeEncoderState];
}

- (void)a830ReleaseComputeEncoderState:(A830ComputeEncoderState *)state {
    state->resetForReuse();
    if (!_cachedComputeState) {
        _cachedComputeState = state;
    } else {
        [_queue returnComputeEncoderState:state];
    }
}

- (void)a830ReturnEncoderStatesToQueue {
    if (_cachedRenderState) {
        [_queue returnRenderEncoderState:_cachedRenderState];
        _cachedRenderState = nullptr;
    }
    if (_cachedComputeState) {
        [_queue returnComputeEncoderState:_cachedComputeState];
        _cachedComputeState = nullptr;
    }
}

- (void)a830ReturnQueueSlot {
    if (!_owesSlot.exchange(false, std::memory_order_acq_rel)) return;
    a830ClearSemaphoreDebt(self);
    dispatch_semaphore_t sem = a830QueueSemaphore(_queue);
    if (sem) dispatch_semaphore_signal(sem);
}

- (void)dealloc {
    [self a830ReturnEncoderStatesToQueue];
    delete _ibsOverflow;
    _ibsOverflow = nullptr;
    _ibCount = 0u;
    for (auto &w : _pendingWaits) { if (w.event) { CFRelease((__bridge CFTypeRef)w.event); w.event = nullptr; } }
    for (auto &sig : _pendingSignals) { if (sig.event) { CFRelease((__bridge CFTypeRef)sig.event); sig.event = nullptr; } }
    _pendingWaits.clear();
    _pendingSignals.clear();
    for (uint32_t i = 0u; i < _retInlineCount; ++i) {
        if (_retInline[i]) { CFRelease(_retInline[i]); _retInline[i] = nullptr; }
    }
    _retInlineCount = 0u;
    if (!_retainedPtrs.empty()) {
        for (const void *p : _retainedPtrs) {
            if (p) CFRelease(p);
        }
        _retainedPtrs.clear();
    }
    if (_queue && _retainedPtrs.capacity() > 0u) {
        [_queue returnRetVec:_retainedPtrs];
    }
    a830ResetCmdBufBumpCursors(self);
    if (_scratchSliceMask || _ibSliceMask) {
        [_queue finishCommandBufferSlices:self fence:0ULL];
    }
    if (_gpuTsSlotId != UINT32_MAX) {
        if (_submittedFence > 0ULL) {
            [_queue a830RetireEventSlot:_gpuTsSlotId afterFence:_submittedFence];
        } else if (A830DirectMetalDevice *dev = a830QueueDevice([_queue canonicalPrimaryQueue])) {
            [dev a830FreeEventSlot:_gpuTsSlotId];
        }
        _gpuTsSlotId = UINT32_MAX;
        _gpuTsCpuPtr = nullptr;
        _gpuTsGpuVa  = 0ULL;
    }
    delete _deferredSync.load(std::memory_order_relaxed);
    _deferredSync.store(nullptr, std::memory_order_relaxed);
    [self a830ReturnQueueSlot];
}

- (void)a830TryHarvestGpuTimestamps {
    if (!_gpuTsCpuPtr || _submittedFence == 0ULL) return;
    const A830StatPage *st = a830QueueStat([_queue canonicalPrimaryQueue]);
    if (!st || __atomic_load_n(&st->done_fence, __ATOMIC_ACQUIRE) < _submittedFence) return;
    os_unfair_lock_lock(&_cbLock);
    if (_gpuTsCpuPtr != nullptr) {
        const uint64_t startTicks = __atomic_load_n(&_gpuTsCpuPtr[0], __ATOMIC_ACQUIRE);
        const uint64_t endTicks   = __atomic_load_n(&_gpuTsCpuPtr[1], __ATOMIC_ACQUIRE);
        if (startTicks != 0ULL && endTicks >= startTicks) {
            _gpuStartTime = static_cast<double>(startTicks) / 19200000.0;
            _gpuEndTime   = static_cast<double>(endTicks) / 19200000.0;
        }
        if (_gpuTsSlotId != UINT32_MAX) {
            if (A830DirectMetalDevice *dev = a830QueueDevice([_queue canonicalPrimaryQueue])) {
                [dev a830FreeEventSlot:_gpuTsSlotId];
            }
            _gpuTsSlotId = UINT32_MAX;
        }
        _gpuTsCpuPtr = nullptr;
        _gpuTsGpuVa  = 0ULL;
    }
    os_unfair_lock_unlock(&_cbLock);
}

- (id<MTLDevice>)device { return [_queue device]; }
- (id<MTLCommandQueue>)commandQueue { return reinterpret_cast<id<MTLCommandQueue>>(_queue); }
- (MTLCommandBufferStatus)status { return _status; }
- (NSError *)error { return _error; }
- (BOOL)retainedReferences { return _retainedReferences; }
- (CFTimeInterval)kernelStartTime { return static_cast<double>(_commitNs) * 1e-9; }
- (CFTimeInterval)kernelEndTime   { return static_cast<double>(_commitNs) * 1e-9; }
- (CFTimeInterval)GPUStartTime    { [self a830TryHarvestGpuTimestamps]; return _gpuStartTime; }
- (CFTimeInterval)GPUEndTime      { [self a830TryHarvestGpuTimestamps]; return _gpuEndTime; }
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
    if (_dirtyRtOverflow) return;
    const uint32_t gen = _dirtyRtEpoch;
    uint32_t idx = static_cast<uint32_t>((iova >> 6) ^ (iova >> 17)) & 63u;
    for (uint32_t probe = 0u; probe < 64u; ++probe, idx = (idx + 1u) & 63u) {
        if (_dirtyRtGen[idx] != gen) {
            // Allow up to 48 distinct dirty RTs (47-pass compositor never overflows).
            if (_dirtyRtCount >= 48u) {
                _dirtyRtOverflow = true;
                return;
            }
            _dirtyRtKeys[idx]  = iova;
            _dirtyRtDepth[idx] = isDepth ? 1u : 0u;
            _dirtyRtGen[idx]   = gen;
            _dirtyRtCount++;
            return;
        }
        if (_dirtyRtKeys[idx] == iova) return;
    }
    _dirtyRtOverflow = true;
}

- (BOOL)isDirtyRtIova:(uint64_t)iova {
    if (iova == 0ULL || (_dirtyRtCount == 0u && !_dirtyRtOverflow)) return NO;
    if (_dirtyRtOverflow) return YES;
    const uint32_t gen = _dirtyRtEpoch;
    uint32_t idx = static_cast<uint32_t>((iova >> 6) ^ (iova >> 17)) & 63u;
    for (uint32_t probe = 0u; probe < 64u; ++probe, idx = (idx + 1u) & 63u) {
        if (_dirtyRtGen[idx] != gen) return NO;
        if (_dirtyRtKeys[idx] == iova) return YES;
    }
    return NO;
}

- (void)clearDirtyRts {
    uint32_t nextEpoch = _dirtyRtEpoch + 1u;
    if (nextEpoch == 0u) {
        std::memset(_dirtyRtGen, 0, sizeof(_dirtyRtGen));
        nextEpoch = 1u;
    }
    _dirtyRtEpoch = nextEpoch;
    _dirtyRtCount = 0u;
    _dirtyRtOverflow = false;
    _dirtyRtHasDepth = false;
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
    for (uint32_t i = 0u; i < _writeIOSurfaceCount; ++i) {
        if (_writeIOSurfaces[i] == sid) {
            if (layoutTag != 0u) _writeIOSurfaceLayout[i] = layoutTag;
            return;
        }
    }
    for (size_t i = 0u; i < _writeOverflowSurfs.size(); ++i) {
        if (_writeOverflowSurfs[i].sid == sid) {
            if (layoutTag != 0u) _writeOverflowSurfs[i].layoutTag = layoutTag;
            return;
        }
    }
    if (_writeIOSurfaceCount < A830_SLOT_MAX_WRITE_SURFS) {
        _writeIOSurfaces[_writeIOSurfaceCount]      = sid;
        _writeIOSurfaceLayout[_writeIOSurfaceCount] = layoutTag;
        _writeIOSurfaceCount++;
    } else {
        // Overflow only (>A830_SLOT_MAX_WRITE_SURFS): never overwrite an earlier tracked write SID.
        _writeOverflowSurfs.push_back({ sid, layoutTag });
    }
}

- (void)noteReadIOSurface:(IOSurfaceRef)surf {
    if (!surf) return;
    const uint32_t sid = IOSurfaceGetID(surf);
    if (sid == 0u) return;
    for (uint32_t i = 0u; i < _writeIOSurfaceCount; ++i) {
        if (_writeIOSurfaces[i] == sid) return;
    }
    for (size_t i = 0u; i < _writeOverflowSurfs.size(); ++i) {
        if (_writeOverflowSurfs[i].sid == sid) return;
    }
    for (uint8_t i = 0u; i < _readIOSurfaceCount; ++i) {
        if (_readIOSurfaces[i] == sid) return;
    }
    if (_readIOSurfaceCount < A830_SLOT_MAX_WAIT_SURFS) {
        _readIOSurfaces[_readIOSurfaceCount] = sid;
        _readIOSurfaceCount++;
    } else {
        _readIOSurfaceOverflow = YES;
    }
}

- (void)markEncodingError:(NSInteger)code detail:(NSString *)detail {
    // Record first encoding error ONLY — never touch _status during encoding so commit's
    // >= Committed guard never trips and cleanup/handlers/_submitReady always run.
    if (_encodingErrorCode != 0) return;
    _encodingErrorCode = code;
    _encodingErrorDetail = detail;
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
    if (a830DebugQcEnabledForStat(a830QueueStat(_queue))) {
        MTLRenderPassColorAttachmentDescriptor *c0 = desc.colorAttachments[0];
        a830LogDiag("[A830Dbg] newRenderEnc c0=%p(%lux%lu fmt=%lu load=%lu store=%lu) d=%p s=%p",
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
    if (!_singleDrawable && !_presentDrawables) {
        _singleDrawable = drawable;
        return;
    }
    if (!_presentDrawables) {
        _presentDrawables = [NSMutableArray arrayWithObject:_singleDrawable];
        _singleDrawable = nil;
    }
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

- (void)a830RetainEventUnconditionally:(A830DirectMetalSharedEvent *)ev {
    if (_retainedReferences) {
        [self retainResourceIfNeeded:ev];
        return;
    }
    // Unconditional strong reference even for unretainedReferences command buffers:
    // deferRetainedPtrs:untilFence: moves these into EpochReclaimPool until GPU lastFence retires.
    const void *cfRef = CFRetain((__bridge CFTypeRef)ev);
    if (_retInlineCount < 32u) {
        _retInline[_retInlineCount++] = cfRef;
    } else {
        if (_retainedPtrs.capacity() == 0u) [_queue borrowRetVec:_retainedPtrs];
        _retainedPtrs.push_back(cfRef);
    }
}

- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    if ([event isKindOfClass:[A830DirectMetalSharedEvent class]]) {
        A830DirectMetalSharedEvent *ev = reinterpret_cast<A830DirectMetalSharedEvent *>(event);
        [self a830RetainEventUnconditionally:ev];

        const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(self);
        // Never emit an older CP_MEM_WRITE if the value is already satisfied/surpassed.
        if ([ev signaledValue] >= value) {
            const A830EmitStatus st = a830_pm4_emit_fence_to_stream(&ops, 0u, 0ULL, 0ULL, 0u);
            if (st != A830_EMIT_OK) {
                a830NoteErrorOnce("pm4-fence", static_cast<NSInteger>(st), "signal barrier st=%d", static_cast<int>(st));
                [self markEncodingError:MTLCommandBufferErrorInternal
                                 detail:@"A830DirectMetal failed to emit fence barrier"];
            } else {
                [self clearDirtyRts];
            }
            return;
        }

        // Emit barrier + CP_MEM_WRITE directly into the CB's single IB1 stream.
        const A830EmitStatus st = a830_pm4_emit_fence_to_stream(&ops, 1u, ev->_eventIova, value, 0u);
        if (st != A830_EMIT_OK) {
            a830NoteErrorOnce("pm4-fence", static_cast<NSInteger>(st), "signal st=%d", static_cast<int>(st));
            [self markEncodingError:MTLCommandBufferErrorInternal
                             detail:@"A830DirectMetal failed to emit signal event"];
            return;
        }
        [self clearDirtyRts];
        _pendingSignals.push_back(A830PendingEventSignal{ (__bridge A830DirectMetalSharedEvent *)CFRetain((__bridge CFTypeRef)ev), value });
    }
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    if ([event isKindOfClass:[A830DirectMetalSharedEvent class]]) {
        A830DirectMetalSharedEvent *ev = reinterpret_cast<A830DirectMetalSharedEvent *>(event);
        [self a830RetainEventUnconditionally:ev];
        if (value == 0ULL) return;

        const A830DirectIb1Ops ops = a830CmdBufDirectIb1Ops(self);
        // 1. Already satisfied on CPU/GPU: pure cache barrier only, NEVER CP_WAIT_REG_MEM.
        if ([ev signaledValue] >= value) {
            const A830EmitStatus st = a830_pm4_emit_fence_to_stream(&ops, 0u, 0ULL, 0ULL, 0u);
            if (st != A830_EMIT_OK) {
                a830NoteErrorOnce("pm4-fence", static_cast<NSInteger>(st), "wait barrier st=%d", static_cast<int>(st));
                [self markEncodingError:MTLCommandBufferErrorInternal
                                 detail:@"A830DirectMetal failed to emit wait barrier"];
            } else {
                [self clearDirtyRts];
            }
            return;
        }

        const uintptr_t pqKey = reinterpret_cast<uintptr_t>([_queue canonicalPrimaryQueue]);

        // 2. Same-CB earlier signal covers this value: in-order GPU execution already guarantees order.
        uint64_t maxEarlierSig = 0ULL;
        for (const auto &sig : _pendingSignals) {
            if (sig.event == ev && sig.value > maxEarlierSig) maxEarlierSig = sig.value;
        }
        if (maxEarlierSig >= value) {
            const uint64_t waitIova = (value <= UINT32_MAX) ? ev->_eventIova : 0ULL;
            const uint64_t waitVal  = (value <= UINT32_MAX) ? value : 0ULL;
            const A830EmitStatus st = a830_pm4_emit_fence_to_stream(&ops, 0u, waitIova, waitVal, 0u);
            if (st != A830_EMIT_OK) {
                a830NoteErrorOnce("pm4-fence", static_cast<NSInteger>(st), "in-cb wait st=%d", static_cast<int>(st));
                [self markEncodingError:MTLCommandBufferErrorInternal
                                 detail:@"A830DirectMetal failed to emit in-CB wait event"];
            } else {
                [self clearDirtyRts];
            }
            return;
        }

        // 3. Producer CP_MEM_WRITE already submitted to the same primary SPSC ring (and <= UINT32_MAX):
        // pure hardware CP_WAIT_REG_MEM with zero CPU wait.
        if (value <= UINT32_MAX && [ev a830CanGpuWaitOnPrimaryQueue:pqKey value:value]) {
            const A830EmitStatus st = a830_pm4_emit_fence_to_stream(&ops, 0u, ev->_eventIova, value, 0u);
            if (st != A830_EMIT_OK) {
                a830NoteErrorOnce("pm4-fence", static_cast<NSInteger>(st), "wait st=%d", static_cast<int>(st));
                [self markEncodingError:MTLCommandBufferErrorInternal
                                 detail:@"A830DirectMetal failed to emit wait event"];
            } else {
                [self clearDirtyRts];
            }
            return;
        }

        // 4. External producer not yet submitted to the same ring (or 64-bit value > UINT32_MAX):
        // defer to commit-time gate. Held strongly in _pendingWaits until emission/commit resolves.
        _pendingWaits.push_back(A830PendingEventSignal{ (__bridge A830DirectMetalSharedEvent *)CFRetain((__bridge CFTypeRef)ev), value });
    }
}

// Build a small IB1 containing CP_WAIT_REG_MEM for every pending external wait that has a submitted
// producer on the same canonical primary ring, and insert those IB1s before all existing _ibs.
// Waits already satisfied on CPU/GPU get a cache barrier. Assumes caller verified all pending waits are ready.
- (BOOL)a830PrependReadyWaitsIb {
    A830DirectMetalCommandQueue *pq = [_queue canonicalPrimaryQueue];
    const uintptr_t pqKey = reinterpret_cast<uintptr_t>(pq);

    struct PendingGpuWait {
        uint64_t iova;
        uint64_t val;
    };
    PendingGpuWait waits[16];
    uint32_t unreadyCount = 0u;
    std::vector<PendingGpuWait> spillWaits;
    bool sawReadyWait = false;

    for (const auto &w : _pendingWaits) {
        if (!w.event) continue;
        if ([w.event signaledValue] >= w.value) {
            sawReadyWait = true;
            continue;
        }
        if (w.value <= UINT32_MAX && [w.event a830CanGpuWaitOnPrimaryQueue:pqKey value:w.value]) {
            const PendingGpuWait item{ w.event->_eventIova, w.value };
            if (unreadyCount < 16u && spillWaits.empty()) {
                waits[unreadyCount++] = item;
            } else {
                if (spillWaits.empty()) spillWaits.assign(waits, waits + unreadyCount);
                spillWaits.push_back(item);
                ++unreadyCount;
            }
        }
    }
    if (!sawReadyWait && unreadyCount == 0u) return YES;

    // Reserve exact 40 dwords for a830_pm4_emit_gmem_sysmem_barrier (begin_block(stream, 40u)).
    a830CmdBufSealDirectIb1(self, NO);
    const uint32_t totalDw = unreadyCount * 7u + 40u;
    uint64_t ibIova = 0ULL;
    uint32_t *ibCpu = a830AllocCmdBufIb1(self, totalDw, &ibIova);
    if (!ibCpu) return NO;

    a830_pm4_stream_t s{};
    if (a830_pm4_init(&s, ibCpu, totalDw, nullptr, ibIova) != A830_OK) return NO;
    const PendingGpuWait *waitPtr = spillWaits.empty() ? waits : spillWaits.data();
    for (uint32_t i = 0u; i < unreadyCount; ++i) {
        const uint64_t evVa  = waitPtr[i].iova;
        const uint64_t evVal = waitPtr[i].val;
        const uint32_t wrm[6] = {
            5u | (1u << 4u), /* WRITE_GE (unsigned >=) | POLL_MEMORY */
            static_cast<uint32_t>(evVa & 0xFFFFFFFFULL),
            static_cast<uint32_t>(evVa >> 32u),
            static_cast<uint32_t>(evVal & 0xFFFFFFFFULL),
            0xFFFFFFFFu,     /* MASK */
            20u,             /* DELAY_LOOP_CYCLES (tu_event.cc:175 / a830_blit_ops.cpp) */
        };
        if (a830_pm4_emit_pkt7(&s, A830_CP_WAIT_REG_MEM, wrm, 6u) != A830_OK) return NO;
    }
    if (a830_pm4_emit_gmem_sysmem_barrier(&s, false, true, true, true) != A830_OK) return NO;

    A830RecordedIb rec{};
    rec.ib1Iova   = ibIova;
    rec.ib1Dwords = s.word_count;
    a830CmdBufPrependIb(self, rec);
    a830ReleaseEventSignals(_pendingWaits);
    return YES;
}

static inline void a830SignalDeferredSync(A830DirectMetalCommandBuffer *cb) {
    if (A830DeferredSync *ds = cb->_deferredSync.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> slk(ds->lock);
            ds->ready = true;
        }
        ds->cond.notify_all();
    }
}

- (void)a830FailCommitWithCode:(MTLCommandBufferError)code {
    _writeOverflowSurfs.clear();
    NSString *desc = _encodingErrorDetail ? _encodingErrorDetail :
        ((code == MTLCommandBufferErrorTimeout)
            ? @"A830DirectMetal deferred MTLSharedEvent wait timed out"
            : @"A830DirectMetal failed to emit event wait packets");
    NSError *err = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                       code:code
                                   userInfo:@{ NSLocalizedDescriptionKey: desc }];
    MTLCommandBufferHandler singleSched = nil;
    NSArray<MTLCommandBufferHandler> *schedCopy = nil;
    MTLCommandBufferHandler singleComp = nil;
    NSArray<MTLCommandBufferHandler> *compCopy = nil;
    os_unfair_lock_lock(&_cbLock);
    _status = MTLCommandBufferStatusError;
    _error = err;
    _completeNs = nowNs();
    _submittedFence = 0ULL;
    a830ReleaseEventSignals(_pendingWaits);
    a830ReleaseEventSignals(_pendingSignals);
    for (uint32_t i = 0u; i < _retInlineCount; ++i) {
        if (_retInline[i]) { CFRelease(_retInline[i]); _retInline[i] = nullptr; }
    }
    _retInlineCount = 0u;
    for (const void *p : _retainedPtrs) { if (p) CFRelease(p); }
    _retainedPtrs.clear();
    if (_gpuTsSlotId != UINT32_MAX) {
        if (A830DirectMetalDevice *dev = _queue ? a830QueueDevice([_queue canonicalPrimaryQueue]) : nil) {
            [dev a830FreeEventSlot:_gpuTsSlotId];
        }
        _gpuTsSlotId = UINT32_MAX;
        _gpuTsCpuPtr = nullptr;
        _gpuTsGpuVa  = 0ULL;
    }
    singleSched = _singleSchedHandler;
    _singleSchedHandler = nil;
    schedCopy = _scheduledHandlers;
    _scheduledHandlers = nil;
    const bool hasSched = (singleSched != nil || schedCopy.count > 0);
    if (hasSched) _schedDispatched.store(true, std::memory_order_release);
    else          _schedFinished.store(true, std::memory_order_release);

    singleComp = _singleCompHandler;
    _singleCompHandler = nil;
    compCopy = _completedHandlers;
    _completedHandlers = nil;
    const bool hasComp = (singleComp != nil || compCopy.count > 0);
    _compClaimed.store(true, std::memory_order_release);
    if (hasComp) _compDispatched.store(true, std::memory_order_release);
    else         _compFinished.store(true, std::memory_order_release);
    os_unfair_lock_unlock(&_cbLock);

    _submitDone.store(true, std::memory_order_release);
    a830SignalDeferredSync(self);

    a830ResetCmdBufBumpCursors(self);
    if (_queue) {
        if (_retainedPtrs.capacity() > 0u) [_queue returnRetVec:_retainedPtrs];
        [_queue finishCommandBufferSlices:self fence:0ULL];
    }
    [self a830ReturnQueueSlot];

    dispatch_queue_t handlerQ = _queue ? a830QueueHandlerQueue(_queue) : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    A830DirectMetalCommandBuffer *strongSelf = self;
    if (hasSched) {
        dispatch_async(handlerQ, ^{
            const void *prev = sA830DeliveringCb;
            sA830DeliveringCb = (__bridge const void *)strongSelf;
            if (singleSched) singleSched(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            else for (MTLCommandBufferHandler h in schedCopy) h(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            sA830DeliveringCb = prev;
            strongSelf->_schedFinished.store(true, std::memory_order_release);
        });
    }
    if (hasComp) {
        dispatch_async(handlerQ, ^{
            const void *prev = sA830DeliveringCb;
            sA830DeliveringCb = (__bridge const void *)strongSelf;
            if (singleComp) singleComp(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            else for (MTLCommandBufferHandler h in compCopy) h(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            sA830DeliveringCb = prev;
            strongSelf->_compFinished.store(true, std::memory_order_release);
        });
    }
}

- (void)a830PerformInlineCommit {
    // Seal the CB's single direct IB1 stream (settles deferred SYSMEM flush + segment end clean + inline tsEnd).
    a830CmdBufSealDirectIb1(self, YES);
    // Rollover/prepend fallback: if tsStart was emitted in an earlier sealed segment and tsEnd did not fit.
    if (_gpuTsStartEmitted && !_gpuTsEndEmitted && _gpuTsCpuPtr != nullptr && _ibCount > 0u) {
        uint64_t tsEndIova = 0ULL;
        uint32_t *tsEndCpu = a830AllocCmdBufIb1(self, 5u, &tsEndIova);
        if (tsEndCpu != nullptr) {
            const uint32_t regToMemCfg =
                (PM4_A830_REG_CP_ALWAYS_ON_COUNTER & 0x3FFFFu) | (2u << 18u) | (1u << 30u);
            const uint64_t endTsVa = _gpuTsGpuVa + 8ULL;
            tsEndCpu[0] = a830::pm4::pkt7Header(a830::pm4::kCpWaitForIdle, 0u);
            tsEndCpu[1] = a830::pm4::pkt7Header(a830::pm4::kCpRegToMem, 3u);
            tsEndCpu[2] = regToMemCfg;
            tsEndCpu[3] = static_cast<uint32_t>(endTsVa & 0xFFFFFFFFULL);
            tsEndCpu[4] = static_cast<uint32_t>(endTsVa >> 32u);
            A830RecordedIb tsRec{};
            tsRec.ib1Iova   = tsEndIova;
            tsRec.ib1Dwords = 5u;
            a830CmdBufPushIb(self, tsRec);
            _gpuTsEndEmitted = 1u;
        }
    }
    [self clearDirtyRts];
    _commitNs = nowNs();

    __atomic_thread_fence(__ATOMIC_RELEASE);
    uint64_t lastFence = 0ULL;
    const uint32_t ibCount = _ibCount;
    if (a830ProfEnabled()) {
        gA830Prof.ibsSubmitted.fetch_add(static_cast<uint64_t>(ibCount), std::memory_order_relaxed);
    }

    auto fillWriteSurfs = [&](A830SlotSurfaces &surfs, uint32_t &sFlags) {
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
    };

    for (uint32_t idx = 0u; idx < ibCount; ++idx) {
        const auto &ib = a830CmdBufIbAt(self, idx);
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
        if (_writeOverflowSurfs.empty() && idx + 1u == ibCount) {
            fillWriteSurfs(surfs, sFlags);
        }
        auto res = [_queue submitIb1:ib.ib1Iova dwords:ib.ib1Dwords
                             ib2Iova:ib.ib2Iova ib2Dwords:ib.ib2Dwords
                               flags:sFlags surfaces:&surfs];
        if (res.ok) lastFence = res.fenceSeq;
    }

    // Overflow write surfaces (or empty CB with tracked surfaces): reuse queue's static
    // read-only 1-dword Type-7 CP_NOP (0x70108000) BO (0 allocation, 0 WC memset).
    if (ibCount == 0u || !_writeOverflowSurfs.empty()) {
        const uint64_t nopIova = a830QueueStaticNopIova(_queue);
        if (nopIova != 0ULL) {
            if (ibCount == 0u && (_writeIOSurfaceCount > 0u || _readIOSurfaceCount > 0u)) {
                A830SlotSurfaces surfs{};
                if (_readIOSurfaceCount > 0u) {
                    surfs.wait_count = _readIOSurfaceCount;
                    for (uint8_t k = 0u; k < _readIOSurfaceCount; ++k) surfs.wait_sids[k] = _readIOSurfaces[k];
                }
                uint32_t sFlags = _readIOSurfaceOverflow ? A830_SUBMIT_WAIT_ALL_READS : 0u;
                uint32_t ubwcMask = 0u, linMask = 0u;
                if (_writeOverflowSurfs.empty() && _writeIOSurfaceCount > 0u) {
                    surfs.write_count = _writeIOSurfaceCount;
                    for (uint8_t k = 0u; k < _writeIOSurfaceCount; ++k) {
                        surfs.write_sids[k] = _writeIOSurfaces[k];
                        if (_writeIOSurfaceLayout[k] == 1u) ubwcMask |= (1u << k);
                        else if (_writeIOSurfaceLayout[k] == 2u) linMask |= (1u << k);
                    }
                    surfs.write_ubwc5_mask = ubwcMask;
                    surfs.write_linear_mask = linMask;
                    if (linMask != 0u && ubwcMask == 0u) sFlags |= A830_SUBMIT_LINEAR_WRITE;
                    else if (ubwcMask != 0u && linMask == 0u) sFlags |= A830_SUBMIT_UBWC5_WRITE;
                    else if (_writeLinear) sFlags |= A830_SUBMIT_LINEAR_WRITE;
                    else if (_writeUbwc5) sFlags |= A830_SUBMIT_UBWC5_WRITE;
                }
                auto res = [_queue submitIb1:nopIova dwords:1u
                                     ib2Iova:0ULL ib2Dwords:0u
                                       flags:sFlags surfaces:&surfs];
                if (res.ok) lastFence = res.fenceSeq;
            }
            const size_t ovCount = _writeOverflowSurfs.size();
            for (size_t off = 0u; off < ovCount; off += A830_SLOT_MAX_WRITE_SURFS) {
                A830SlotSurfaces surfs{};
                uint32_t ubwcMask = 0u;
                uint32_t linMask  = 0u;
                uint32_t n = 0u;
                for (size_t j = off; j < ovCount && n < A830_SLOT_MAX_WRITE_SURFS; ++j, ++n) {
                    const auto &ov = _writeOverflowSurfs[j];
                    surfs.write_sids[n] = ov.sid;
                    if (ov.layoutTag == 1u) ubwcMask |= (1u << n);
                    else if (ov.layoutTag == 2u) linMask |= (1u << n);
                }
                surfs.write_count       = n;
                surfs.write_ubwc5_mask  = ubwcMask;
                surfs.write_linear_mask = linMask;
                uint32_t sFlags = 0u;
                if (linMask != 0u && ubwcMask == 0u) sFlags |= A830_SUBMIT_LINEAR_WRITE;
                else if (ubwcMask != 0u && linMask == 0u) sFlags |= A830_SUBMIT_UBWC5_WRITE;
                auto res = [_queue submitIb1:nopIova dwords:1u
                                     ib2Iova:0ULL ib2Dwords:0u
                                       flags:sFlags surfaces:&surfs];
                if (res.ok) lastFence = res.fenceSeq;
            }
        }
        _writeOverflowSurfs.clear();
    }

    if (lastFence == 0ULL) {
        lastFence = [_queue lastSubmittedFence];
    }
    _submittedFence = lastFence;

    a830ResetCmdBufBumpCursors(self);
    [_queue finishCommandBufferSlices:self fence:lastFence];

    if (ibCount > 0u && lastFence > 0ULL && (_retInlineCount > 0u || !_retainedPtrs.empty())) {
        const uint64_t rc0 = a830ProfEnabled() ? nowNs() : 0ULL;
        [_queue deferRetainedInline:_retInline count:_retInlineCount overflow:_retainedPtrs untilFence:lastFence];
        _retInlineCount = 0u;
        if (rc0) gA830Prof.retainNs.fetch_add(nowNs() - rc0, std::memory_order_relaxed);
    }

    // Publish _submittedGpuSignalValue ONLY AFTER CP_MEM_WRITE IBs have been pushed into the canonical ring!
    const uintptr_t pqKey = reinterpret_cast<uintptr_t>([_queue canonicalPrimaryQueue]);
    for (const auto &sig : _pendingSignals) {
        if (sig.event) {
            [sig.event a830NoteSubmittedGpuSignal:sig.value onPrimaryQueue:pqKey];
        }
    }

    [self a830ReturnQueueSlot];

    if (a830SyncCommitSurface() && _writeIOSurfaceCount > 0u && lastFence > 0ULL) {
        [_queue waitForFenceSeq:lastFence scheduledOnly:YES];
    }

    MTLCommandBufferHandler singleSched = nil;
    NSArray<MTLCommandBufferHandler> *schedCopy = nil;
    bool hasSched = false;
    bool needsComplete = false;
    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusScheduled) {
        _status = MTLCommandBufferStatusScheduled;
    }
    singleSched = _singleSchedHandler;
    _singleSchedHandler = nil;
    schedCopy = _scheduledHandlers;
    _scheduledHandlers = nil;
    hasSched = (singleSched != nil || schedCopy.count > 0);
    if (hasSched) {
        _schedDispatched.store(true, std::memory_order_release);
    } else {
        _schedFinished.store(true, std::memory_order_release);
    }
    needsComplete = (_singleCompHandler != nil || _completedHandlers.count > 0 ||
                     _singleDrawable != nil || _presentDrawables.count > 0 ||
                     !_pendingSignals.empty() ||
                     (_cpuWritebackBackings && _cpuWritebackBackings.count > 0));
    if (needsComplete) {
        _compDispatched.store(true, std::memory_order_release);
    }
    os_unfair_lock_unlock(&_cbLock);

    _submitDone.store(true, std::memory_order_release);
    a830SignalDeferredSync(self);

    dispatch_queue_t handlerQ = a830QueueHandlerQueue(_queue);
    if (hasSched) {
        if (a830ProfEnabled()) gA830Prof.hasSchedCb.fetch_add(1ULL, std::memory_order_relaxed);
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(handlerQ, ^{
            const void *prev = sA830DeliveringCb;
            sA830DeliveringCb = (__bridge const void *)strongSelf;
            if (singleSched) singleSched(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            else for (MTLCommandBufferHandler h in schedCopy) h(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            sA830DeliveringCb = prev;
            strongSelf->_schedFinished.store(true, std::memory_order_release);
        });
    }
    if (needsComplete) {
        if (a830ProfEnabled()) gA830Prof.hasCompCb.fetch_add(1ULL, std::memory_order_relaxed);
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(a830QueueFenceWaitQueue(_queue), ^{
            [strongSelf a830FinishOnFenceThread:handlerQ reapAfter:YES];
        });
    }

    // Reap retired resources AFTER submitIb1 + doorbell so CPU CFRelease overlaps 100% with the running GPU.
    const uint64_t reap0 = a830ProfEnabled() ? nowNs() : 0ULL;
    [_queue reapRetiredResources];
    if (reap0) gA830Prof.reapNs.fetch_add(nowNs() - reap0, std::memory_order_relaxed);

    if (a830ProfEnabled()) {
        gA830Prof.commitNs.fetch_add(nowNs() - _commitNs, std::memory_order_relaxed);
        const uint64_t n = gA830Prof.commits.fetch_add(1ULL, std::memory_order_relaxed) + 1ULL;
        if ((n & 63ULL) == 0ULL) {
            a830ProfDumpAndReset("bb64");
        }
    }
}

static thread_local const void *sA830DeliveringCb = nullptr;

static inline void a830ReleaseEventSignals(std::vector<A830PendingEventSignal> &vec) {
    for (auto &e : vec) {
        if (e.event) {
            CFRelease((__bridge CFTypeRef)e.event);
            e.event = nullptr;
        }
    }
    vec.clear();
}


- (void)addScheduledHandler:(MTLCommandBufferHandler)block {
    if (!block) return;
    MTLCommandBufferHandler copied = [block copy];
    bool alreadyScheduled = false;
    os_unfair_lock_lock(&_cbLock);
    if (_status >= MTLCommandBufferStatusScheduled) {
        alreadyScheduled = true;
    } else if (!_singleSchedHandler && !_scheduledHandlers) {
        _singleSchedHandler = copied;
    } else {
        if (!_scheduledHandlers) {
            _scheduledHandlers = [NSMutableArray arrayWithObject:_singleSchedHandler];
            _singleSchedHandler = nil;
        }
        [_scheduledHandlers addObject:copied];
    }
    os_unfair_lock_unlock(&_cbLock);
    if (alreadyScheduled) {
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(a830QueueHandlerQueue(_queue), ^{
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
    } else if (!_singleCompHandler && !_completedHandlers) {
        _singleCompHandler = copied;
    } else {
        if (!_completedHandlers) {
            _completedHandlers = [NSMutableArray arrayWithObject:_singleCompHandler];
            _singleCompHandler = nil;
        }
        [_completedHandlers addObject:copied];
    }
    os_unfair_lock_unlock(&_cbLock);
    if (alreadyCompleted) {
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(a830QueueHandlerQueue(_queue), ^{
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
    const NSInteger encErrCode = _encodingErrorCode;
    bool needDefer = false;
    bool allReady = true;
    const uintptr_t pqKey = reinterpret_cast<uintptr_t>([_queue canonicalPrimaryQueue]);
    if (encErrCode == 0) {
        const bool defInFlight = (a830QueueDeferredInFlight(_queue).load(std::memory_order_acquire) != 0u);
        needDefer = !_pendingWaits.empty() || defInFlight;
        if (needDefer) {
            allReady = !defInFlight;
            if (allReady) {
                for (const auto &w : _pendingWaits) {
                    if (!w.event) continue;
                    if ([w.event signaledValue] >= w.value) continue;
                    if (w.value <= UINT32_MAX && [w.event a830CanGpuWaitOnPrimaryQueue:pqKey value:w.value]) continue;
                    allReady = false;
                    break;
                }
            }
            if (!allReady) {
                _deferredSync.store(new A830DeferredSync(), std::memory_order_release);
            }
        }
    }
    _status = MTLCommandBufferStatusCommitted;
    os_unfair_lock_unlock(&_cbLock);

    [self a830ReturnEncoderStatesToQueue];

    if (encErrCode != 0) {
        // Encoding failed earlier: never submit partial commands; run unified failure cleanup.
        [self a830FailCommitWithCode:static_cast<MTLCommandBufferError>(encErrCode)];
        return;
    }

    // Fast path: no unresolved external waits and no earlier deferred commits on this queue -> 100% inline.
    if (!needDefer) {
        [self a830PerformInlineCommit];
        return;
    }

    if (allReady) {
        if ([self a830PrependReadyWaitsIb]) {
            [self a830PerformInlineCommit];
        } else {
            [self a830FailCommitWithCode:MTLCommandBufferErrorInternal];
        }
        return;
    }

    // Deferred path: NEVER block the calling thread (same thread may set event.signaledValue right after commit,
    // or submit the producer CB on another queue). Per-queue serial _deferredCommitQueue preserves queue order.
    a830QueueDeferredInFlight(_queue).fetch_add(1u, std::memory_order_acq_rel);
    A830DirectMetalCommandBuffer *strongSelf = self;
    A830DirectMetalCommandQueue *queue = _queue;
    dispatch_async(a830QueueDeferredQueue(queue), ^{
        @autoreleasepool {
            A830DirectMetalCommandQueue *cpq = [queue canonicalPrimaryQueue];
            const uintptr_t cpqKey = reinterpret_cast<uintptr_t>(cpq);
            BOOL timedOut = NO;
            for (const auto &w : strongSelf->_pendingWaits) {
                if (!w.event) continue;
                if ([w.event signaledValue] >= w.value) continue;
                if (w.value <= UINT32_MAX && [w.event a830CanGpuWaitOnPrimaryQueue:cpqKey value:w.value]) continue;
                BOOL useGpuWait = NO;
                const BOOL ok = [w.event a830WaitUntilReadyForValue:w.value
                                                    onPrimaryQueue:cpqKey
                                                         timeoutMs:5000u
                                                     outUseGpuWait:&useGpuWait];
                if (!ok) {
                    timedOut = YES;
                    break;
                }
            }

            if (timedOut) {
                [strongSelf a830FailCommitWithCode:MTLCommandBufferErrorTimeout];
                a830QueueDeferredInFlight(queue).fetch_sub(1u, std::memory_order_acq_rel);
                return;
            }

            if (![strongSelf a830PrependReadyWaitsIb]) {
                [strongSelf a830FailCommitWithCode:MTLCommandBufferErrorInternal];
                a830QueueDeferredInFlight(queue).fetch_sub(1u, std::memory_order_acq_rel);
                return;
            }
            [strongSelf a830PerformInlineCommit];
            a830QueueDeferredInFlight(queue).fetch_sub(1u, std::memory_order_acq_rel);
        }
    });
}

- (void)a830WaitForDeferredSubmitIfNeeded {
    if (A830DeferredSync *ds = _deferredSync.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lk(ds->lock);
        if (!ds->ready) {
            ds->cond.wait(lk, [&]() -> bool { return ds->ready; });
        }
    }
    while (!_submitDone.load(std::memory_order_acquire)) {
#if defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#else
        sched_yield();
#endif
    }
}

- (void)commitWithDeadline:(NSUInteger)deadline { (void)deadline; [self commit]; }
- (void)commitAndHold { [self commit]; }
- (void)commitWithOptions:(NSDictionary *)options { (void)options; [self commit]; }
- (void)addPurgedResource:(id<MTLResource>)resource { (void)resource; }
- (void)addPurgedHeap:(id<MTLHeap>)heap { (void)heap; }

- (void)a830FinishOnFenceThread:(dispatch_queue_t)handlerQ reapAfter:(BOOL)reapAfter {
    if (_compClaimed.load(std::memory_order_acquire)) return;
    os_unfair_lock_lock(&_cbLock);
    if (_status == MTLCommandBufferStatusError) {
        _compFinished.store(true, std::memory_order_release);
        os_unfair_lock_unlock(&_cbLock);
        return;
    }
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

    // Race-free single winner between caller thread (waitUntilCompleted) and _fenceWaitQueue.
    if (_compClaimed.exchange(true, std::memory_order_acq_rel)) return;

    MTLCommandBufferHandler singleComp           = nil;
    NSArray<MTLCommandBufferHandler> *compCopy   = nil;
    id<MTLDrawable> singleDrawable               = nil;
    NSArray<id<MTLDrawable>> *drawablesCopy      = nil;
    NSArray<A830TextureBacking *> *writebackCopy = nil;
    std::vector<A830PendingEventSignal> sigsCopy;

    os_unfair_lock_lock(&_cbLock);
    if (_status == MTLCommandBufferStatusError) {
        _compFinished.store(true, std::memory_order_release);
        os_unfair_lock_unlock(&_cbLock);
        return;
    }
    if (_status < MTLCommandBufferStatusCompleted) {
        if (_gpuTsCpuPtr != nullptr) {
            const uint64_t startTicks = __atomic_load_n(&_gpuTsCpuPtr[0], __ATOMIC_ACQUIRE);
            const uint64_t endTicks   = __atomic_load_n(&_gpuTsCpuPtr[1], __ATOMIC_ACQUIRE);
            if (startTicks != 0ULL && endTicks >= startTicks) {
                _gpuStartTime = static_cast<double>(startTicks) / 19200000.0;
                _gpuEndTime   = static_cast<double>(endTicks) / 19200000.0;
            }
            if (_gpuTsSlotId != UINT32_MAX) {
                if (A830DirectMetalDevice *dev = a830QueueDevice([_queue canonicalPrimaryQueue])) {
                    [dev a830FreeEventSlot:_gpuTsSlotId];
                }
                _gpuTsSlotId = UINT32_MAX;
            }
            _gpuTsCpuPtr = nullptr;
            _gpuTsGpuVa  = 0ULL;
        }
        _completeNs = nowNs();
        _status = MTLCommandBufferStatusCompleted;
        sigsCopy.swap(_pendingSignals);
        if (_cpuWritebackBackings && _cpuWritebackBackings.count > 0) {
            writebackCopy = _cpuWritebackBackings;
            _cpuWritebackBackings = nil;
        }
        singleDrawable = _singleDrawable;
        _singleDrawable = nil;
        if (_presentDrawables.count > 0) {
            drawablesCopy = _presentDrawables;
            _presentDrawables = nil;
        }
        singleComp = _singleCompHandler;
        _singleCompHandler = nil;
        if (_completedHandlers.count > 0) {
            compCopy = _completedHandlers;
            _completedHandlers = nil;
        }
    }
    os_unfair_lock_unlock(&_cbLock);

    for (A830TextureBacking *bk in writebackCopy) {
        [bk syncToIOSurface];
    }
    for (auto &sig : sigsCopy) {
        if (sig.event) {
            [sig.event a830AdvanceSignaledValue:sig.value];
            CFRelease((__bridge CFTypeRef)sig.event);
            sig.event = nullptr;
        }
    }
    if (singleDrawable) {
        [singleDrawable present];
    } else {
        for (id<MTLDrawable> d in drawablesCopy) {
            [d present];
        }
    }

    if (singleComp != nil || (compCopy && compCopy.count > 0)) {
        A830DirectMetalCommandBuffer *strongSelf = self;
        dispatch_async(handlerQ, ^{
            const void *prev = sA830DeliveringCb;
            sA830DeliveringCb = (__bridge const void *)strongSelf;
            if (singleComp) singleComp(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            else for (MTLCommandBufferHandler h in compCopy) h(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
            sA830DeliveringCb = prev;
            strongSelf->_compFinished.store(true, std::memory_order_release);
        });
    } else {
        _compFinished.store(true, std::memory_order_release);
    }

    if (reapAfter) {
        const uint64_t reap0 = a830ProfEnabled() ? nowNs() : 0ULL;
        [_queue reapRetiredResources];
        if (reap0) gA830Prof.reapNs.fetch_add(nowNs() - reap0, std::memory_order_relaxed);
    }
}

- (void)waitUntilScheduled {
    if (sA830DeliveringCb == (__bridge const void *)self) return;
    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusCommitted) {
        os_unfair_lock_unlock(&_cbLock);
        return;
    }
    os_unfair_lock_unlock(&_cbLock);

    // If committed but deferred submit hasn't landed yet, wait on lazy _deferredSync until submitted (or Error).
    [self a830WaitForDeferredSubmitIfNeeded];

    os_unfair_lock_lock(&_cbLock);
    const MTLCommandBufferStatus st = _status;
    const uint64_t fence = _submittedFence;
    os_unfair_lock_unlock(&_cbLock);

    if (st == MTLCommandBufferStatusError || st < MTLCommandBufferStatusCommitted) return;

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
#if defined(__aarch64__)
            __asm__ volatile("yield");
#else
            sched_yield();
#endif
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
    os_unfair_lock_unlock(&_cbLock);

    [self a830WaitForDeferredSubmitIfNeeded];

    os_unfair_lock_lock(&_cbLock);
    const MTLCommandBufferStatus st = _status;
    const bool alreadyDone = (_status >= MTLCommandBufferStatusCompleted);
    const uint64_t fence = _submittedFence;
    os_unfair_lock_unlock(&_cbLock);

    if (st == MTLCommandBufferStatusError) {
        while (!_compFinished.load(std::memory_order_acquire)) {
            sched_yield();
        }
        return;
    }

    if (alreadyDone) {
        while (!_compFinished.load(std::memory_order_acquire)) {
#if defined(__aarch64__)
            __asm__ volatile("yield" ::: "memory");
#else
            sched_yield();
#endif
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
    // Race to finalize inline right after fence retires (avoids waiting for a cold GCD wake).
    if (!_compClaimed.load(std::memory_order_acquire)) {
        [self a830FinishOnFenceThread:a830QueueHandlerQueue(_queue) reapAfter:NO];
    }
    while (!_compFinished.load(std::memory_order_acquire)) {
#if defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#else
        sched_yield();
#endif
    }
}

@end
