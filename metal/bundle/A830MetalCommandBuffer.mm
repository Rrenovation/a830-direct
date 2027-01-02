// SPDX-License-Identifier: MIT
// A830DirectMetalCommandBuffer recording, coalesced commit and completion delivery.
#include "A830MetalDeviceClass.h"
#include "A830MetalResources.h"
#include "A830MetalQueue.h"
#include "A830MetalEncoders.h"
#include "a830_pm4/pm4_a830_regs_ext.h"
#include "a830_pm4/a830_pm4_encoder.h"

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

struct A830EmitSinkCtx {
    A830DirectMetalCommandBuffer *cb;
    uint64_t ib1Dwords;
    uint64_t ib2Dwords;
    uint32_t segCount;
};

static uint32_t *a830SinkAllocIb1(void *userCtx, uint32_t minDwords,
                                  uint32_t *outCapDwords, uint64_t *outIova) {
    auto *sc = static_cast<A830EmitSinkCtx *>(userCtx);
    A830DirectMetalCommandBuffer *cb = sc->cb;
    A830CmdBufBumpAllocs &bump = a830CmdBufBump(cb);
    if (bump.ib1RemDw < minDwords) {
        const uint32_t chunkDw = (minDwords > 16384u) ? minDwords : 16384u;
        auto slice = [a830CmdBufQueue(cb) allocIbSlice:chunkDw forCmdBuf:cb];
        if (!slice.valid()) {
            if (outCapDwords) *outCapDwords = 0u;
            if (outIova) *outIova = 0ULL;
            return nullptr;
        }
        bump.ib1Cpu   = slice.cpuPtr;
        bump.ib1Iova  = slice.iova;
        bump.ib1RemDw = slice.capacityDwords;
    }
    if (outCapDwords) *outCapDwords = bump.ib1RemDw;
    if (outIova) *outIova = bump.ib1Iova;
    return bump.ib1Cpu;
}

static int a830SinkCommitIb1(void *userCtx, uint32_t *ptr, uint64_t iova,
                             uint32_t usedDwords, uint32_t segFlags) {
    (void)segFlags; // A830_IB_SEG_* bits collide with A830_SUBMIT_* ring flags in A830RecordedIb::flags.
    if (usedDwords == 0u) return 0;
    auto *sc = static_cast<A830EmitSinkCtx *>(userCtx);
    A830DirectMetalCommandBuffer *cb = sc->cb;
    A830CmdBufBumpAllocs &bump = a830CmdBufBump(cb);
    if (ptr != bump.ib1Cpu || iova != bump.ib1Iova || usedDwords > bump.ib1RemDw) {
        return -1;
    }
    const uint32_t alignedDw = std::min(bump.ib1RemDw, (usedDwords + 15u) & ~15u);
    bump.ib1Cpu   += alignedDw;
    bump.ib1Iova  += static_cast<uint64_t>(alignedDw) * 4ULL;
    bump.ib1RemDw -= alignedDw;
    A830RecordedIb rec{};
    rec.ib1Iova   = iova;
    rec.ib1Dwords = usedDwords;
    cb->_ibs.push_back(rec);
    sc->ib1Dwords += usedDwords;
    sc->segCount++;
    return 0;
}

static uint32_t *a830SinkAllocIb2(void *userCtx, uint32_t minDwords,
                                  uint32_t *outCapDwords, uint64_t *outIova) {
    auto *sc = static_cast<A830EmitSinkCtx *>(userCtx);
    A830DirectMetalCommandBuffer *cb = sc->cb;
    A830CmdBufBumpAllocs &bump = a830CmdBufBump(cb);
    if (bump.ib2RemDw < minDwords) {
        const uint32_t chunkDw = (minDwords > 4096u) ? minDwords : 4096u;
        auto slice = [a830CmdBufQueue(cb) allocIbSlice:chunkDw forCmdBuf:cb];
        if (!slice.valid()) {
            if (outCapDwords) *outCapDwords = 0u;
            if (outIova) *outIova = 0ULL;
            return nullptr;
        }
        bump.ib2Cpu   = slice.cpuPtr;
        bump.ib2Iova  = slice.iova;
        bump.ib2RemDw = slice.capacityDwords;
    }
    if (outCapDwords) *outCapDwords = bump.ib2RemDw;
    if (outIova) *outIova = bump.ib2Iova;
    return bump.ib2Cpu;
}

static int a830SinkCommitIb2(void *userCtx, uint32_t *ptr, uint64_t iova,
                             uint32_t usedDwords) {
    if (usedDwords == 0u) return 0;
    auto *sc = static_cast<A830EmitSinkCtx *>(userCtx);
    A830DirectMetalCommandBuffer *cb = sc->cb;
    A830CmdBufBumpAllocs &bump = a830CmdBufBump(cb);
    if (ptr != bump.ib2Cpu || iova != bump.ib2Iova || usedDwords > bump.ib2RemDw) {
        return -1;
    }
    const uint32_t alignedDw = std::min(bump.ib2RemDw, (usedDwords + 15u) & ~15u);
    bump.ib2Cpu   += alignedDw;
    bump.ib2Iova  += static_cast<uint64_t>(alignedDw) * 4ULL;
    bump.ib2RemDw -= alignedDw;
    sc->ib2Dwords += usedDwords;
    return 0;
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

A830_INTERNAL BOOL a830CmdBufFlushBatchBeforeDirectIb1(A830DirectMetalCommandBuffer *cb) {
    if (cb->_batchFlushedCmdCount < cb->_batch.commandCount()) {
        return [cb flushPendingBatch];
    }
    return YES;
}

A830_INTERNAL void a830CmdBufCommitDirectIb1(A830DirectMetalCommandBuffer *cb) {
    if (cb->_directIb1SegIova == 0ULL) return;
    const uint32_t newWords = cb->_directIb1Stream.word_count;
    if (newWords <= cb->_directIb1BaseWord) return;
    if (cb->_directIb1IbIndex != SIZE_MAX && cb->_directIb1IbIndex + 1u == cb->_ibs.size()) {
        cb->_ibs[cb->_directIb1IbIndex].ib1Dwords = newWords;
    } else {
        A830RecordedIb rec{};
        rec.ib1Iova   = cb->_directIb1SegIova;
        rec.ib1Dwords = newWords;
        // Keep rec.flags == 0u (A830_IB_SEG_* bits collide with A830_SUBMIT_* ring flags).
        cb->_ibs.push_back(rec);
        cb->_directIb1IbIndex = cb->_ibs.size() - 1u;
    }
    cb->_directIb1BaseWord = newWords;
}

A830_INTERNAL void a830CmdBufSealDirectIb1(A830DirectMetalCommandBuffer *cb) {
    if (cb->_directIb1SegIova == 0ULL) return;
    const bool cleanC = (cb->_directCcuColorDirty != 0u);
    const bool cleanD = (cb->_directCcuDepthDirty != 0u);
    const bool cleanU = (cb->_directUcheDirty != 0u);
    if ((cleanC || cleanD || cleanU) &&
        cb->_directIb1IbIndex != SIZE_MAX &&
        cb->_directIb1Stream.word_count + 24u <= cb->_directIb1SegWordCap) {
        (void)a830_pm4_emit_segment_end_clean(&cb->_directIb1Stream, cleanC, cleanD, cleanU);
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
}

A830_INTERNAL BOOL a830CmdBufEnsureDirectIb1(A830DirectMetalCommandBuffer *cb,
                                             uint32_t minDwords,
                                             a830_pm4_stream_t **outStream) {
    constexpr uint32_t kTailReserveDw = 24u;
    constexpr uint32_t kPreambleReserveDw = 200u; // 176u preamble + 18u invariants + slack
    if (cb->_directIb1SegIova != 0ULL &&
        cb->_directIb1Stream.word_count + minDwords + kTailReserveDw <= cb->_directIb1SegWordCap) {
        cb->_directIb1BaseWord = cb->_directIb1Stream.word_count;
        *outStream = &cb->_directIb1Stream;
        return YES;
    }
    a830CmdBufSealDirectIb1(cb);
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
    cb->_directIb1SegIova         = bump.ib1Iova;
    cb->_directIb1SegWordCap      = bump.ib1RemDw;
    cb->_directIb1BaseWord        = cb->_directIb1Stream.word_count;
    cb->_directIb1IbIndex         = SIZE_MAX;
    cb->_directIb1PreambleEmitted = 1u;
    *outStream = &cb->_directIb1Stream;
    return YES;
}

static bool a830EmitTypedBatchRangeToCommandBuffer(const a830::pm4::A830TypedBatch &batch,
                                                   uint32_t beginCmd, uint32_t endCmd,
                                                   A830DirectMetalCommandBuffer *cmdBuf) {
    if (beginCmd >= endCmd) return true;
    const bool prof = a830ProfEnabled();
    const uint64_t t0 = prof ? nowNs() : 0ULL;

    A830Pm4EmitConfig cfg{};
    cfg.max_dwords_per_ib  = 262144u;
    cfg.max_bo_refs_per_ib = 512u;
    cfg.max_relocs_per_ib  = 512u;
    cfg.max_segments       = 64u;
    cfg.chip_id            = A830_ADRENO830_CHIP_ID;
    cfg.flags              = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    const size_t prevIbCount = cmdBuf->_ibs.size();
    A830EmitSinkCtx sinkCtx{ cmdBuf, 0ULL, 0ULL, 0u };
    const A830Pm4OutputSink sink{
        &sinkCtx,
        a830SinkAllocIb1,
        a830SinkCommitIb1,
        a830SinkAllocIb2,
        a830SinkCommitIb2,
    };
    uint32_t segCount = 0u;
    const A830EmitStatus st = a830_pm4_emit_typed_batch_to_sink(
        batch, beginCmd, endCmd, 1ULL, &cfg, &sink, &segCount);
    const uint64_t t2 = prof ? nowNs() : 0ULL;
    if (st == A830_EMIT_OK) {
        if (prof) {
            gA830Prof.passes.fetch_add(1ULL, std::memory_order_relaxed);
            gA830Prof.pm4EmitNs.fetch_add(t2 - t0, std::memory_order_relaxed);
            gA830Prof.ib1Dwords.fetch_add(sinkCtx.ib1Dwords, std::memory_order_relaxed);
            gA830Prof.ib2Dwords.fetch_add(sinkCtx.ib2Dwords, std::memory_order_relaxed);
            gA830Prof.segs.fetch_add(segCount ? segCount : sinkCtx.segCount, std::memory_order_relaxed);
        }
        return true;
    }

    cmdBuf->_ibs.resize(prevIbCount);
    char failSite[192]{};
    uint32_t failCi = 0u, failOp = 0u;
    const int hasSite = a830_pm4_take_last_failure(failSite, sizeof(failSite), &failCi, &failOp);
    const char *detail = a830_pm4_last_error_detail() ? a830_pm4_last_error_detail() : "(null)";
    a830NoteErrorOnce("pm4-emit", static_cast<NSInteger>(st),
                      "st=%d detail=%s site=%s ci=%u op=%u cmds=%u",
                      static_cast<int>(st), detail, hasSite ? failSite : "?",
                      failCi, failOp, endCmd - beginCmd);
    const A830StatPage *stPage = a830QueueStat(a830CmdBufQueue(cmdBuf));
    if ((a830RuntimeCtrlFlags(stPage) & A830_CTRL_EMIT_DUMP) != 0u) {
        a830::pm4::A830Pm4BatchBuilder dumpBuilder;
        a830::pm4::a830SerializeTypedBatchToBatchBuilder(batch, beginCmd, endCmd, dumpBuilder);
        a830DebugDumpEmitFail(static_cast<int>(st), &cfg, batch.batchFlags(), 1ULL,
                              dumpBuilder.commandsData(),
                              static_cast<uint32_t>(dumpBuilder.commandCount()),
                              dumpBuilder.payloadData(),
                              static_cast<uint32_t>(dumpBuilder.payloadBytes()), stPage);
    }
    return false;
}

static bool a830EmitFenceDirectToCommandBuffer(A830DirectMetalCommandBuffer *cmdBuf,
                                               bool isWait,
                                               uint64_t eventIova,
                                               uint64_t value) {
    const size_t prevIbCount = cmdBuf->_ibs.size();
    A830EmitSinkCtx sinkCtx{ cmdBuf, 0ULL, 0ULL, 0u };
    const A830Pm4OutputSink sink{
        &sinkCtx,
        a830SinkAllocIb1,
        a830SinkCommitIb1,
        nullptr,
        nullptr,
    };
    const A830EmitStatus st = a830_pm4_emit_fence_direct_to_sink(
        isWait ? 1 : 0, eventIova, value, &sink);
    if (st == A830_EMIT_OK) {
        if (a830ProfEnabled()) {
            gA830Prof.ib1Dwords.fetch_add(sinkCtx.ib1Dwords, std::memory_order_relaxed);
            gA830Prof.segs.fetch_add(sinkCtx.segCount, std::memory_order_relaxed);
        }
        return true;
    }
    cmdBuf->_ibs.resize(prevIbCount);
    char failSite[192]{};
    uint32_t failCi = 0u, failOp = 0u;
    const int hasSite = a830_pm4_take_last_failure(failSite, sizeof(failSite), &failCi, &failOp);
    const char *detail = a830_pm4_last_error_detail() ? a830_pm4_last_error_detail() : "(null)";
    a830NoteErrorOnce("pm4-fence", static_cast<NSInteger>(st),
                      "isWait=%d st=%d detail=%s site=%s ci=%u op=%u",
                      isWait ? 1 : 0, static_cast<int>(st), detail,
                      hasSite ? failSite : "?", failCi, failOp);
    return false;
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
    _encodingErrorCode      = 0;
    _encodingErrorDetail    = nil;
    _submittedFence         = 0ULL;
    _commitNs               = 0ULL;
    _completeNs             = 0ULL;
    _gpuStartTime           = 0.0;
    _gpuEndTime             = 0.0;
    _gpuTsCpuPtr            = nullptr;
    _gpuTsGpuVa             = 0ULL;
    _gpuTsSlotId            = UINT32_MAX;
    _writeIOSurfaceCount    = 0u;
    _batchFlushedCmdCount   = 0u;
    _readIOSurfaceCount     = 0u;
    _readIOSurfaceOverflow  = NO;
    _writeUbwc5             = NO;
    _writeLinear            = NO;
    _scratchSliceMask       = 0u;
    _ibSliceMask        = 0u;
    _bump                     = A830CmdBufBumpAllocs{};
    _directIb1Stream          = a830_pm4_stream_t{};
    _directIb1SegIova         = 0ULL;
    _directIb1SegWordCap      = 0u;
    _directIb1BaseWord        = 0u;
    _directIb1IbIndex         = SIZE_MAX;
    _directIb1PreambleEmitted = 0u;
    _directCcuColorDirty      = 0u;
    _directCcuDepthDirty      = 0u;
    _directUcheDirty          = 0u;
    _cpuWritebackBackings = nil;
    _retainedReferences = retained;
    _owesSlot.store(true, std::memory_order_release);
    _schedDispatched.store(false, std::memory_order_relaxed);
    _schedFinished.store(false, std::memory_order_relaxed);
    _compDispatched.store(false, std::memory_order_relaxed);
    _compFinished.store(false, std::memory_order_relaxed);
    _submitReady.store(false, std::memory_order_relaxed);
    _presentDrawables   = nil;
    _scheduledHandlers  = nil;
    _completedHandlers  = nil;
    _dirtyRtCount       = 0u;
    _dirtyRtEpoch       = 1u;
    std::memset(_dirtyRtGen, 0, sizeof(_dirtyRtGen));
    _dirtyRtOverflow    = false;
    _dirtyRtHasDepth    = false;
    _retFilterEpoch     = 1u;
    _retFilterCount     = 0u;
    std::memset(_retFilterGen, 0, sizeof(_retFilterGen));
    return self;
}

- (void)a830ReturnQueueSlot {
    if (!_owesSlot.exchange(false, std::memory_order_acq_rel)) return;
    a830ClearSemaphoreDebt(self);
    dispatch_semaphore_t sem = a830QueueSemaphore(_queue);
    if (sem) dispatch_semaphore_signal(sem);
}

- (void)dealloc {
    for (auto &w : _pendingWaits) { if (w.event) { CFRelease((__bridge CFTypeRef)w.event); w.event = nullptr; } }
    for (auto &sig : _pendingSignals) { if (sig.event) { CFRelease((__bridge CFTypeRef)sig.event); sig.event = nullptr; } }
    _pendingWaits.clear();
    _pendingSignals.clear();
    if (!_retainedPtrs.empty()) {
        for (const void *p : _retainedPtrs) {
            if (p) CFRelease(p);
        }
        _retainedPtrs.clear();
    }
    if (_queue) {
        [_queue returnBatch:_batch retVec:_retainedPtrs];
    }
    a830ResetCmdBufBumpCursors(self);
    if (_scratchSliceMask || _ibSliceMask) {
        [_queue finishCommandBufferSlices:self fence:0ULL];
    }
    if (_gpuTsSlotId != UINT32_MAX) {
        if (A830DirectMetalDevice *dev = _queue ? a830QueueDevice(_queue) : nil) {
            [dev a830FreeEventSlot:_gpuTsSlotId];
        }
        _gpuTsSlotId = UINT32_MAX;
        _gpuTsCpuPtr = nullptr;
        _gpuTsGpuVa  = 0ULL;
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
- (CFTimeInterval)GPUStartTime    { return _gpuStartTime; }
- (CFTimeInterval)GPUEndTime      { return _gpuEndTime; }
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

- (BOOL)flushPendingBatch {
    a830CmdBufSealDirectIb1(self);
    const size_t n = _batch.commandCount();
    if (_batchFlushedCmdCount < n) {
        if (![self flushBatchRange:NSMakeRange(_batchFlushedCmdCount, n - _batchFlushedCmdCount)]) {
            return NO;
        }
    }
    [self clearDirtyRts];
    return YES;
}

// Emit unflushed records [range.location, NSMaxRange(range)) from _batch without resetting
// the builder. Advances _batchFlushedCmdCount only when emission succeeds (or range is empty).
- (NSUInteger)batchFlushedCmdCount { return static_cast<NSUInteger>(_batchFlushedCmdCount); }

- (BOOL)flushBatchRange:(NSRange)range {
    const size_t n = _batch.commandCount();
    const size_t endIdx = std::min(n, NSMaxRange(range));
    const size_t beginIdx = std::min(endIdx, static_cast<size_t>(range.location));
    if (beginIdx >= endIdx) return YES;
    a830CmdBufSealDirectIb1(self);
    const bool ok = a830EmitTypedBatchRangeToCommandBuffer(
        _batch, static_cast<uint32_t>(beginIdx), static_cast<uint32_t>(endIdx), self);
    if (ok) _batchFlushedCmdCount = endIdx;
    return ok;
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

- (void)a830RetainEventUnconditionally:(A830DirectMetalSharedEvent *)ev {
    if (_retainedReferences) {
        [self retainResourceIfNeeded:ev];
        return;
    }
    // Unconditional strong reference even for unretainedReferences command buffers:
    // deferRetainedPtrs:untilFence: moves these into EpochReclaimPool until GPU lastFence retires.
    CFRetain((__bridge CFTypeRef)ev);
    _retainedPtrs.push_back((__bridge const void *)ev);
}

- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    if ([event isKindOfClass:[A830DirectMetalSharedEvent class]]) {
        A830DirectMetalSharedEvent *ev = reinterpret_cast<A830DirectMetalSharedEvent *>(event);
        [self a830RetainEventUnconditionally:ev];

        // B-3: never emit an older CP_MEM_WRITE if the value is already satisfied/surpassed.
        if (![self flushPendingBatch]) {
            [self markEncodingError:MTLCommandBufferErrorInternal
                             detail:@"A830DirectMetal failed to flush batch before encodeSignalEvent"];
            return;
        }
        if ([ev signaledValue] >= value) {
            if (!a830EmitFenceDirectToCommandBuffer(self, true, 0ULL, 0ULL)) {
                [self markEncodingError:MTLCommandBufferErrorInternal
                                 detail:@"A830DirectMetal failed to emit fence barrier"];
            }
            return;
        }

        // Emit barrier + CP_MEM_WRITE directly into IB1 at this exact encoding position,
        // strictly after earlier render/blit records and before later compute IBs.
        if (!a830EmitFenceDirectToCommandBuffer(self, false, ev->_eventIova, value)) {
            [self markEncodingError:MTLCommandBufferErrorInternal
                             detail:@"A830DirectMetal failed to emit signal event"];
            return;
        }
        _pendingSignals.push_back(A830PendingEventSignal{ (__bridge A830DirectMetalSharedEvent *)CFRetain((__bridge CFTypeRef)ev), value });
    }
}

- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    if (!event) return;
    if ([event isKindOfClass:[A830DirectMetalSharedEvent class]]) {
        A830DirectMetalSharedEvent *ev = reinterpret_cast<A830DirectMetalSharedEvent *>(event);
        [self a830RetainEventUnconditionally:ev];
        if (value == 0ULL) return;

        // 1. Already satisfied on CPU/GPU: pure cache barrier only, NEVER CP_WAIT_REG_MEM.
        if ([ev signaledValue] >= value) {
            if (![self flushPendingBatch] || !a830EmitFenceDirectToCommandBuffer(self, true, 0ULL, 0ULL)) {
                [self markEncodingError:MTLCommandBufferErrorInternal
                                 detail:@"A830DirectMetal failed to emit wait barrier"];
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
            if (![self flushPendingBatch] || !a830EmitFenceDirectToCommandBuffer(self, true, waitIova, waitVal)) {
                [self markEncodingError:MTLCommandBufferErrorInternal
                                 detail:@"A830DirectMetal failed to emit in-CB wait event"];
            }
            return;
        }

        // 3. Producer CP_MEM_WRITE already submitted to the same primary SPSC ring (and <= UINT32_MAX):
        // pure hardware CP_WAIT_REG_MEM with zero CPU wait. Flush immediately before any later encoder IB.
        if (value <= UINT32_MAX && [ev a830CanGpuWaitOnPrimaryQueue:pqKey value:value]) {
            if (![self flushPendingBatch] || !a830EmitFenceDirectToCommandBuffer(self, true, ev->_eventIova, value)) {
                [self markEncodingError:MTLCommandBufferErrorInternal
                                 detail:@"A830DirectMetal failed to emit wait event"];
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
    a830CmdBufSealDirectIb1(self);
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
            20u,             /* DELAY_LOOP_CYCLES (tu_event.cc:175 / pm4_a830_cabi.cpp:5910) */
        };
        if (a830_pm4_emit_pkt7(&s, A830_CP_WAIT_REG_MEM, wrm, 6u) != A830_OK) return NO;
    }
    if (a830_pm4_emit_gmem_sysmem_barrier(&s, false, true, true, true) != A830_OK) return NO;

    A830RecordedIb rec{};
    rec.ib1Iova   = ibIova;
    rec.ib1Dwords = s.word_count;
    _ibs.insert(_ibs.begin(), rec);
    a830ReleaseEventSignals(_pendingWaits);
    return YES;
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
    NSArray<MTLCommandBufferHandler> *schedCopy = nil;
    NSArray<MTLCommandBufferHandler> *compCopy = nil;
    os_unfair_lock_lock(&_cbLock);
    _status = MTLCommandBufferStatusError;
    _error = err;
    _completeNs = nowNs();
    _submittedFence = 0ULL;
    a830ReleaseEventSignals(_pendingWaits);
    a830ReleaseEventSignals(_pendingSignals);
    // Return retained object refs ourselves because returnBatch:retVec: clears without releasing.
    for (const void *p : _retainedPtrs) { if (p) CFRelease(p); }
    _retainedPtrs.clear();
    if (_scheduledHandlers.count > 0) {
        schedCopy = _scheduledHandlers;
        _scheduledHandlers = nil;
        _schedDispatched.store(true, std::memory_order_release);
    } else {
        _schedFinished.store(true, std::memory_order_release);
    }
    if (_completedHandlers.count > 0) {
        compCopy = _completedHandlers;
        _completedHandlers = nil;
    }
    _compDispatched.store(true, std::memory_order_release);
    os_unfair_lock_unlock(&_cbLock);
    {
        std::lock_guard<std::mutex> slk(_submitLock);
        _submitReady.store(true, std::memory_order_release);
    }
    _submitCond.notify_all();

    // Return borrowed batch/slices and release the caller's semaphore debt so submission threads never block.
    a830ResetCmdBufBumpCursors(self);
    if (_queue) {
        [_queue returnBatch:_batch retVec:_retainedPtrs];
        [_queue finishCommandBufferSlices:self fence:0ULL];
    }
    [self a830ReturnQueueSlot];

    dispatch_queue_t handlerQ = _queue ? a830QueueHandlerQueue(_queue) : dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    A830DirectMetalCommandBuffer *strongSelf = self;
    if (schedCopy && schedCopy.count > 0) {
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
    dispatch_async(handlerQ, ^{
        const void *prev = sA830DeliveringCb;
        sA830DeliveringCb = (__bridge const void *)strongSelf;
        for (MTLCommandBufferHandler h in compCopy) {
            h(reinterpret_cast<id<MTLCommandBuffer>>(strongSelf));
        }
        sA830DeliveringCb = prev;
        strongSelf->_compFinished.store(true, std::memory_order_release);
    });
}

- (void)a830PerformInlineCommit {
    const uint64_t reap0 = a830ProfEnabled() ? nowNs() : 0ULL;
    [_queue reapRetiredResources];
    if (reap0) gA830Prof.reapNs.fetch_add(nowNs() - reap0, std::memory_order_relaxed);
    // Emit all coalesced render & blit passes in this command buffer.
    [self flushPendingBatch];
    _commitNs = nowNs();

    __atomic_thread_fence(__ATOMIC_RELEASE);
    uint64_t lastFence = 0ULL;
    const size_t ibCount = _ibs.size();
    if (a830ProfEnabled()) {
        gA830Prof.ibsSubmitted.fetch_add(static_cast<uint64_t>(ibCount), std::memory_order_relaxed);
    }

    // Opt-in hardware 19.2 MHz CP_ALWAYS_ON_COUNTER timestamps (0 overhead when disabled).
    // Uses an exclusively owned 64B event slot (same A830_BO_CPU_MAP WC/coherent slab as
    // MTLSharedEvent CP_MEM_WRITE) so concurrent scratch-slice reuse can never clobber ticks.
    bool tsBracketActive = false;
    bool tsStartSubmitted = false;
    uint64_t tsEndIova = 0ULL;
    if (ibCount > 0u && (a830RuntimeCtrlFlags(a830QueueStat(_queue)) & A830_CTRL_GPU_TIMESTAMPS) != 0u) {
        A830DirectMetalDevice *dev = a830QueueDevice(_queue);
        if (dev && [dev a830AllocEventSlotOutIova:&_gpuTsGpuVa outCpuPtr:&_gpuTsCpuPtr outSlotId:&_gpuTsSlotId]) {
            __atomic_store_n(&_gpuTsCpuPtr[0], 0ULL, __ATOMIC_RELEASE);
            __atomic_store_n(&_gpuTsCpuPtr[1], 0ULL, __ATOMIC_RELEASE);
            uint64_t tsIbIova = 0ULL;
            uint32_t *tsIbCpu = a830AllocCmdBufIb1(self, 9u, &tsIbIova);
            if (tsIbCpu != nullptr) {
                const uint32_t regToMemCfg =
                    (PM4_A830_REG_CP_ALWAYS_ON_COUNTER & 0x3FFFFu) | (2u << 18u) | (1u << 30u);
                const uint64_t endTsVa = _gpuTsGpuVa + 8ULL;
                // tsStartIb (4 dwords): CP_REG_TO_MEM(ALWAYS_ON -> tsVa)
                tsIbCpu[0] = a830::pm4::pkt7Header(a830::pm4::kCpRegToMem, 3u);
                tsIbCpu[1] = regToMemCfg;
                tsIbCpu[2] = static_cast<uint32_t>(_gpuTsGpuVa & 0xFFFFFFFFULL);
                tsIbCpu[3] = static_cast<uint32_t>(_gpuTsGpuVa >> 32u);
                // tsEndIb (5 dwords): CP_WAIT_FOR_IDLE + CP_REG_TO_MEM(ALWAYS_ON -> tsVa + 8)
                tsIbCpu[4] = a830::pm4::pkt7Header(a830::pm4::kCpWaitForIdle, 0u);
                tsIbCpu[5] = a830::pm4::pkt7Header(a830::pm4::kCpRegToMem, 3u);
                tsIbCpu[6] = regToMemCfg;
                tsIbCpu[7] = static_cast<uint32_t>(endTsVa & 0xFFFFFFFFULL);
                tsIbCpu[8] = static_cast<uint32_t>(endTsVa >> 32u);
                tsEndIova = tsIbIova + 16ULL;
                __atomic_thread_fence(__ATOMIC_RELEASE);

                A830SlotSurfaces waitSurfs{};
                uint32_t waitFlags = 0u;
                waitSurfs.wait_count = _readIOSurfaceCount;
                for (uint8_t k = 0u; k < _readIOSurfaceCount; ++k) {
                    waitSurfs.wait_sids[k] = _readIOSurfaces[k];
                }
                if (_readIOSurfaceOverflow) waitFlags |= A830_SUBMIT_WAIT_ALL_READS;
                auto tsStartRes = [_queue submitIb1:tsIbIova dwords:4u
                                            ib2Iova:0ULL ib2Dwords:0u
                                              flags:waitFlags surfaces:&waitSurfs];
                if (tsStartRes.ok) {
                    lastFence = tsStartRes.fenceSeq;
                    tsStartSubmitted = true;
                    tsBracketActive = true;
                } else {
                    [dev a830FreeEventSlot:_gpuTsSlotId];
                    _gpuTsSlotId = UINT32_MAX;
                    _gpuTsCpuPtr = nullptr;
                    _gpuTsGpuVa  = 0ULL;
                }
            } else {
                [dev a830FreeEventSlot:_gpuTsSlotId];
                _gpuTsSlotId = UINT32_MAX;
                _gpuTsCpuPtr = nullptr;
                _gpuTsGpuVa  = 0ULL;
            }
        }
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

    for (size_t idx = 0; idx < ibCount; ++idx) {
        const auto &ib = _ibs[idx];
        A830SlotSurfaces surfs{};
        uint32_t sFlags = ib.flags;
        if (idx == 0u && !tsStartSubmitted) {
            surfs.wait_count = _readIOSurfaceCount;
            for (uint8_t k = 0u; k < _readIOSurfaceCount; ++k) {
                surfs.wait_sids[k] = _readIOSurfaces[k];
            }
            if (_readIOSurfaceOverflow) {
                sFlags |= A830_SUBMIT_WAIT_ALL_READS;
            }
        }
        if (!tsBracketActive && _writeOverflowSurfs.empty() && idx + 1u == ibCount) {
            fillWriteSurfs(surfs, sFlags);
        }
        auto res = [_queue submitIb1:ib.ib1Iova dwords:ib.ib1Dwords
                             ib2Iova:ib.ib2Iova ib2Dwords:ib.ib2Dwords
                               flags:sFlags surfaces:&surfs];
        if (res.ok) lastFence = res.fenceSeq;
    }

    bool pendingEndSurfsFallback = false;
    A830SlotSurfaces endSurfs{};
    uint32_t endFlags = 0u;
    if (tsBracketActive) {
        if (_writeOverflowSurfs.empty()) {
            fillWriteSurfs(endSurfs, endFlags);
        }
        auto tsEndRes = [_queue submitIb1:tsEndIova dwords:5u
                                  ib2Iova:0ULL ib2Dwords:0u
                                    flags:endFlags surfaces:&endSurfs];
        if (tsEndRes.ok) {
            lastFence = tsEndRes.fenceSeq;
        } else if (_writeOverflowSurfs.empty() &&
                   (endSurfs.write_count > 0u || endFlags != 0u)) {
            // Retain _gpuTsSlotId/_gpuTsCpuPtr until lastFence retires in a830FinishOnFenceThread:
            // (in-flight tsStartIb may still write slot[0]; endTicks==0 skips GPUStart/EndTime).
            pendingEndSurfsFallback = true;
        }
    }

    // Overflow write surfaces (or failed tsEndIb fallback): reuse queue's static read-only
    // 1-dword Type-7 CP_NOP (0x70108000) BO (0 allocation, 0 WC memset).
    if (ibCount == 0u || !_writeOverflowSurfs.empty() || pendingEndSurfsFallback) {
        const uint64_t nopIova = a830QueueStaticNopIova(_queue);
        if (nopIova != 0ULL) {
            if (pendingEndSurfsFallback) {
                auto res = [_queue submitIb1:nopIova dwords:1u
                                     ib2Iova:0ULL ib2Dwords:0u
                                       flags:endFlags surfaces:&endSurfs];
                if (res.ok) lastFence = res.fenceSeq;
            }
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

    if (ibCount > 0 && lastFence > 0ULL && !_retainedPtrs.empty()) {
        const uint64_t rc0 = a830ProfEnabled() ? nowNs() : 0ULL;
        [_queue deferRetainedPtrs:_retainedPtrs untilFence:lastFence];
        if (rc0) gA830Prof.retainNs.fetch_add(nowNs() - rc0, std::memory_order_relaxed);
    }

    // Publish _submittedGpuSignalValue ONLY AFTER CP_MEM_WRITE IBs have been pushed into the canonical ring!
    // This is what makes it legal for a later CB on the same canonical queue to use hardware CP_WAIT_REG_MEM.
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

    NSArray<MTLCommandBufferHandler> *schedCopy = nil;
    bool needsComplete = false;
    os_unfair_lock_lock(&_cbLock);
    if (_status < MTLCommandBufferStatusScheduled) {
        _status = MTLCommandBufferStatusScheduled;
    }
    if (_scheduledHandlers.count > 0) {
        schedCopy = _scheduledHandlers;
        _scheduledHandlers = nil;
        _schedDispatched.store(true, std::memory_order_release);
    } else {
        _schedFinished.store(true, std::memory_order_release);
    }
    needsComplete = (_completedHandlers.count > 0 ||
                     _presentDrawables.count > 0 || !_pendingSignals.empty() ||
                     (_cpuWritebackBackings && _cpuWritebackBackings.count > 0) ||
                     (_gpuTsCpuPtr != nullptr));
    if (needsComplete) {
        _compDispatched.store(true, std::memory_order_release);
    }
    os_unfair_lock_unlock(&_cbLock);
    {
        std::lock_guard<std::mutex> slk(_submitLock);
        _submitReady.store(true, std::memory_order_release);
    }
    _submitCond.notify_all();

    dispatch_queue_t handlerQ = a830QueueHandlerQueue(_queue);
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
        dispatch_async(a830QueueFenceWaitQueue(_queue), ^{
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
    } else {
        if (!_scheduledHandlers) _scheduledHandlers = [NSMutableArray array];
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
    } else {
        if (!_completedHandlers) _completedHandlers = [NSMutableArray array];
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
    _status = MTLCommandBufferStatusCommitted;
    os_unfair_lock_unlock(&_cbLock);

    if (encErrCode != 0) {
        // Encoding failed earlier: never submit partial commands; run unified failure cleanup.
        [self a830FailCommitWithCode:static_cast<MTLCommandBufferError>(encErrCode)];
        return;
    }

    A830DirectMetalCommandQueue *pq = [_queue canonicalPrimaryQueue];
    const uintptr_t pqKey = reinterpret_cast<uintptr_t>(pq);
    (void)pqKey;

    // Fast path: no unresolved external waits and no earlier deferred commits on this queue -> 100% inline.
    bool needDefer = !_pendingWaits.empty() || a830QueueDeferredInFlight(_queue).load(std::memory_order_acquire) != 0u;
    if (!needDefer) {
        [self a830PerformInlineCommit];
        return;
    }

    // All pending waits already satisfied at commit time (or producer already submitted on canonical ring,
    // and value fits in 32-bit CP_WAIT_REG_MEM)? Emit small pre-wait IB1(s) before _ibs and submit inline!
    bool allReady = (a830QueueDeferredInFlight(_queue).load(std::memory_order_acquire) == 0u);
    if (allReady) {
        for (const auto &w : _pendingWaits) {
            if (!w.event) continue;
            if ([w.event signaledValue] >= w.value) continue;
            if (w.value <= UINT32_MAX && [w.event a830CanGpuWaitOnPrimaryQueue:pqKey value:w.value]) continue;
            allReady = false;
            break;
        }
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
            // 1. Resolve every pending external wait on CPU (condition variable, zero busy-wait).
            // Only mark useGpuWait when producer's CP_MEM_WRITE is already in canonical primary ring (and <= UINT32_MAX).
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
                // Bug #2 fail-fast: NEVER submit _ibs or trigger _pendingSignals on timeout!
                [strongSelf a830FailCommitWithCode:MTLCommandBufferErrorTimeout];
                a830QueueDeferredInFlight(queue).fetch_sub(1u, std::memory_order_acq_rel);
                return;
            }

            // 2. Emit hardware CP_WAIT_REG_MEM IB1s for all producer-submitted waits before _ibs.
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
    if (_submitReady.load(std::memory_order_acquire)) return;
    std::unique_lock<std::mutex> lk(_submitLock);
    if (!_submitReady.load(std::memory_order_relaxed)) {
        _submitCond.wait(lk, [&]() -> bool { return _submitReady.load(std::memory_order_relaxed); });
    }
}

- (void)commitWithDeadline:(NSUInteger)deadline { (void)deadline; [self commit]; }
- (void)commitAndHold { [self commit]; }
- (void)commitWithOptions:(NSDictionary *)options { (void)options; [self commit]; }
- (void)addPurgedResource:(id<MTLResource>)resource { (void)resource; }
- (void)addPurgedHeap:(id<MTLHeap>)heap { (void)heap; }

- (void)a830FinishOnFenceThread:(dispatch_queue_t)handlerQ {
    os_unfair_lock_lock(&_cbLock);
    if (_status == MTLCommandBufferStatusError) {
        // Never run writeback / signal / present on a failed command buffer.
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

    NSArray<MTLCommandBufferHandler> *compCopy    = nil;
    NSArray<id<MTLDrawable>> *drawablesCopy       = nil;
    NSArray<A830TextureBacking *> *writebackCopy  = nil;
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
                if (A830DirectMetalDevice *dev = a830QueueDevice(_queue)) {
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
        if (_presentDrawables.count > 0) {
            drawablesCopy = _presentDrawables;
            _presentDrawables = nil;
        }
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
    os_unfair_lock_unlock(&_cbLock);

    // If committed but deferred submit hasn't landed yet, wait on _submitCond until actually submitted (or Error).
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
    os_unfair_lock_unlock(&_cbLock);

    [self a830WaitForDeferredSubmitIfNeeded];

    os_unfair_lock_lock(&_cbLock);
    const MTLCommandBufferStatus st = _status;
    const bool alreadyDone = (_status >= MTLCommandBufferStatusCompleted);
    const uint64_t fence = _submittedFence;
    os_unfair_lock_unlock(&_cbLock);

    if (st == MTLCommandBufferStatusError) {
        // Error path already dispatched completed handlers asynchronously; wait until delivery completes.
        while (!_compFinished.load(std::memory_order_acquire)) {
            sched_yield();
        }
        return;
    }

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
    [self a830FinishOnFenceThread:a830QueueHandlerQueue(_queue)];
}

@end
