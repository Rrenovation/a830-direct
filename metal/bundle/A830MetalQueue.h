// SPDX-License-Identifier: MIT
// Command queue and command buffer interfaces plus per-CB hot inline helpers.
#pragma once

#include <condition_variable>
#include <deque>
#include <memory>
#include <os/lock.h>

#include "A830MetalTypes.h"
#include "ib_arena.hpp"
#include "epoch_pool.hpp"
#include "a830_pm4/a830_blit_ops.h"
#include "a830_pm4/a830_pm4_encoder.h"
#include "a830_pm4/render_pass_a830.h"

struct A830RenderEncoderState;
struct A830ComputeEncoderState;
struct A830DeferredSync;

struct A830RetiredEventSlot {
    uint64_t fence;
    uint32_t slotId;
};

struct A830CmdBufBumpAllocs {
    uint64_t  scratchIova = 0ULL;
    uint8_t  *scratchCpu  = nullptr;
    uint32_t  scratchRem  = 0u;
    uint32_t *ib1Cpu      = nullptr;
    uint64_t  ib1Iova     = 0ULL;
    uint32_t  ib1RemDw    = 0u;
    uint32_t *ib2Cpu      = nullptr;
    uint64_t  ib2Iova     = 0ULL;
    uint32_t  ib2RemDw    = 0u;
};

@interface A830DirectMetalCommandQueue : _MTLCommandQueue {
@package
    A830DirectMetalDevice        *_device;
    io_connect_t                  _conn;       // Shared A830DirectUserClient from device
    uint32_t                      _ctxHandle;
    uint32_t                      _hwCtxId;
    uint32_t                      _asid;
    uint32_t                      _ringToken;
    uint32_t                      _hwTsToken;
    uint32_t                      _statToken;
    A830SubmitRing               *_ring;
    const A830HwTimestamps       *_hwTs;
    const A830StatPage           *_stat;
    A830BoAllocation              _ibArenaBo;  // Demand-scaled 4-slice fenced IB1 ring BO
    A830BoAllocation              _scratchBo;  // Demand-scaled 8-slice fenced staging ring BO
    A830BoAllocation              _staticNopBo; // Static 4 KiB read-only 1-dw CP_NOP BO (0 alloc / 0 WC memset)
    uint64_t                      _staticNopIova;
    id                            _vscBoHolder;  // Lazy A830RetiredBoHolder* for GPU-private RW VSC binning BO (root queue only, _vscBoLock)
    A830VscLayout                 _vscLayout;
    uint32_t                      _vscDrawPitch;
    uint32_t                      _vscPrimPitch;
    uint32_t                      _vscPipeCap;
    std::mutex                    _vscBoLock;
    uint64_t                      _ibArenaMaxBytes;
    uint64_t                      _scratchArenaMaxBytes;
    uint32_t                      _ibArenaPressure;
    uint32_t                      _scratchArenaPressure;
    BOOL                          _ibArenaGrowing;
    BOOL                          _scratchArenaGrowing;
    uint32_t                      _ibCursorDw;
    uint64_t                      _ibSliceFence[4];
    uint32_t                      _ibSliceActive[4];
    uint32_t                      _scratchCursor;
    uint64_t                      _scratchSliceFence[8];
    uint32_t                      _scratchSliceActive[8];
    std::atomic<uint64_t>         _nextFence;
    std::atomic<uint64_t>         _lastSubmittedFence;
    std::atomic<uint64_t>         _totalDoorbells;
    std::atomic<uint64_t>         _totalCommits;
    std::mutex                    _arenaLock;  // Per-queue IB/scratch arena lock (NEVER global!)
    std::mutex                    _submitRingLock; // Decoupled SPSC ring push lock
    std::mutex                    _retireLock;
    std::vector<const void *>     _reapScratch; // Reused reap batch buffer (protected by _retireLock)
    std::unique_ptr<a830::runtime::EpochReclaimPool<const void *, 8192u>> _epochPool;
    std::deque<A830EpochOverflowEntry> _epochOverflow;
    std::vector<A830RetiredEventSlot> _retiredEventSlots; // Protected by _retireLock
    uint64_t                      _epochLastFence;
    std::mutex                    _retVecPoolLock;
    std::vector<std::vector<const void *>> _retVecPool;
    os_unfair_lock                _encPoolLock;
    A830RenderEncoderState       *_renderStatePool[8];
    uint32_t                      _renderStatePoolCount;
    A830ComputeEncoderState      *_computeStatePool[4];
    uint32_t                      _computeStatePoolCount;
    dispatch_queue_t              _fenceWaitQueue; // Private driver serial queue for GPU EOP waits (NEVER caller's queue!)
    dispatch_queue_t              _handlerQueue;   // Caller's setCompletionQueue: (or private serial); NEVER blocks on GPU!
    NSUInteger                    _gpuPriority;
    NSUInteger                    _backgroundGpuPriority;
    BOOL                          _ownsContext;
    A830DirectMetalCommandQueue  *_sharedTarget; // Shares process primary HW slot
    dispatch_queue_t              _deferredCommitQueue; // Per-queue serial deferred commit queue (never forwarded to _sharedTarget)
    std::atomic<uint32_t>         _deferredInFlight;
}
- (instancetype)initWithA830Device:(A830DirectMetalDevice *)dev
                        descriptor:(MTLCommandQueueDescriptor *)desc;
- (uint64_t)lastSubmittedFence;
- (A830DirectMetalCommandQueue *)canonicalPrimaryQueue;
- (void)retainResources:(NSArray *)resources untilFence:(uint64_t)fence;
- (void)deferRetainedPtrs:(std::vector<const void *> &)ptrs untilFence:(uint64_t)fence;
- (void)deferRetainedInline:(const void *const *)ptrs
                      count:(uint32_t)count
                   overflow:(std::vector<const void *> &)ov
                 untilFence:(uint64_t)fence;
- (uint32_t)reapRetiredResources;
- (BOOL)a830EnsureVscBoIova:(uint64_t *)outIova
                       size:(uint32_t *)outSize
                  drawPitch:(uint32_t *)outDrawPitch
                  primPitch:(uint32_t *)outPrimPitch
                    pipeCap:(uint32_t *)outPipeCap
                 minPipeCap:(uint32_t)minPipeCap
                  forCmdBuf:(A830DirectMetalCommandBuffer *)cb;
- (void)a830RetireEventSlot:(uint32_t)slotId afterFence:(uint64_t)fence;
- (void)borrowRetVec:(std::vector<const void *> &)outRet;
- (void)returnRetVec:(std::vector<const void *> &)ret;
- (A830RenderEncoderState *)borrowRenderEncoderState;
- (void)returnRenderEncoderState:(A830RenderEncoderState *)state;
- (A830ComputeEncoderState *)borrowComputeEncoderState;
- (void)returnComputeEncoderState:(A830ComputeEncoderState *)state;
- (void)finishCommandBufferSlices:(A830DirectMetalCommandBuffer *)cb fence:(uint64_t)fence;
- (a830::runtime::IbSlice)allocIbSlice:(uint32_t)dwords forCmdBuf:(A830DirectMetalCommandBuffer *)cb;
- (a830::runtime::IbSlice)allocIbSlice:(uint32_t)dwords;
- (uint64_t)stageInlineBytes:(const void *)bytes length:(NSUInteger)length forCmdBuf:(A830DirectMetalCommandBuffer *)cb;
- (uint64_t)stageInlineBytes:(const void *)bytes length:(NSUInteger)length;
- (uint64_t)allocScratchSlab:(uint32_t)bytes outCpuPtr:(void **)outCpu;
- (uint64_t)allocScratchSlab:(uint32_t)bytes outCpuPtr:(void **)outCpu zeroInit:(BOOL)zeroInit forCmdBuf:(A830DirectMetalCommandBuffer *)cb;
- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags;
- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags
                           targetSurface:(uint32_t)targetSurfId
                             waitSurface:(uint32_t)waitSurfId;
- (a830::runtime::CommitResult)submitIb1:(uint64_t)ib1Iova
                                  dwords:(uint32_t)ib1Dwords
                                 ib2Iova:(uint64_t)ib2Iova
                               ib2Dwords:(uint32_t)ib2Dwords
                                   flags:(uint32_t)flags
                                surfaces:(const A830SlotSurfaces *)surfs;
- (void)waitForFenceSeq:(uint64_t)fenceSeq scheduledOnly:(BOOL)scheduledOnly;
- (id<MTLDevice>)device;
- (id<MTLCommandBuffer>)commandBuffer;
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences;
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor;
- (void)insertDebugCaptureBoundary;
- (BOOL)setGPUPriority:(NSUInteger)priority;
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset;
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority;
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset;
- (NSUInteger)getGPUPriority;
- (NSUInteger)getBackgroundGPUPriority;
- (void)setCompletionQueue:(dispatch_queue_t)queue;
- (uint32_t)a830GpuFreqMhz;
@end

@interface A830DirectMetalCommandBuffer : _MTLCommandBuffer {
@package
    A830DirectMetalCommandQueue   *_queue;
    A830RecordedIb                 _ibsInline[4];
    uint32_t                       _ibCount;
    std::vector<A830RecordedIb>   *_ibsOverflow;
    std::vector<A830PendingEventSignal> _pendingWaits;
    std::vector<A830PendingEventSignal> _pendingSignals;
    id<MTLDrawable>                _singleDrawable;
    NSMutableArray<id<MTLDrawable>> *_presentDrawables;
    MTLCommandBufferHandler        _singleSchedHandler;
    NSMutableArray<MTLCommandBufferHandler> *_scheduledHandlers;
    MTLCommandBufferHandler        _singleCompHandler;
    NSMutableArray<MTLCommandBufferHandler> *_completedHandlers;
    os_unfair_lock                 _cbLock;
    MTLCommandBufferStatus         _status;
    NSError                       *_error;
    NSInteger                      _encodingErrorCode;   // Cold-path encoding failure (0 = none); never written to _status
    NSString                      *_encodingErrorDetail; // First encoding error detail for commit-time NSError
    uint64_t                       _submittedFence;
    uint64_t                       _commitNs;
    uint64_t                       _completeNs;
    double                         _gpuStartTime;
    double                         _gpuEndTime;
    uint64_t                      *_gpuTsCpuPtr;
    uint64_t                       _gpuTsGpuVa;
    uint32_t                       _gpuTsSlotId;
    uint8_t                        _gpuTsStartEmitted;
    uint8_t                        _gpuTsEndEmitted;
    BOOL                           _hasGpuBufferWrites;
    uint32_t                       _writeIOSurfaces[A830_SLOT_MAX_WRITE_SURFS];
    uint8_t                        _writeIOSurfaceLayout[A830_SLOT_MAX_WRITE_SURFS]; // 0=none, 1=UBWC5, 2=LINEAR
    uint8_t                        _writeIOSurfaceCount;
    struct A830OverflowWriteSurf {
        uint32_t sid;
        uint8_t layoutTag; // 0=none, 1=UBWC5, 2=LINEAR
    };
    std::vector<A830OverflowWriteSurf> _writeOverflowSurfs;
    uint32_t                       _readIOSurfaces[A830_SLOT_MAX_WAIT_SURFS];
    uint8_t                        _readIOSurfaceCount;
    BOOL                           _readIOSurfaceOverflow;
    BOOL                           _writeUbwc5;
    BOOL                           _writeLinear;
    uint8_t                        _scratchSliceMask;
    uint8_t                        _ibSliceMask;
    NSMutableArray<A830TextureBacking *> *_cpuWritebackBackings;
    NSUInteger                     _protectionOptions;
    BOOL                           _retainedReferences;
    // 64-slot open-addressing dirty-RT set with epoch tags (overflow at 48 distinct RTs).
    uint64_t                       _dirtyRtKeys[64];
    uint8_t                        _dirtyRtDepth[64];
    uint32_t                       _dirtyRtGen[64];
    uint32_t                       _dirtyRtEpoch;
    uint16_t                       _dirtyRtCount;
    bool                           _dirtyRtOverflow;
    bool                           _dirtyRtHasDepth;
    // Per-CB zero-ObjC resource retention filter (128-slot open-addressing + epoch) + inline/overflow retention
    const void                    *_retInline[32];
    uint32_t                       _retInlineCount;
    std::vector<const void *>      _retainedPtrs;
    void                          *_retFilterKeys[128];
    uint32_t                       _retFilterGen[128];
    uint32_t                       _retFilterEpoch;
    uint16_t                       _retFilterCount;
    // Per-CB single-owner idle encoder state cache (0 lock / 0 calloc across Pass 2..N)
    A830RenderEncoderState        *_cachedRenderState;
    A830ComputeEncoderState       *_cachedComputeState;
    // Per-CB lock-free bump sub-allocators (scratch + direct-to-IB1/IB2, zero intermediate copy)
    A830CmdBufBumpAllocs           _bump;
    // Shared 1-Pass direct IB1 stream & coherence tracking (sole submission path).
    a830_pm4_stream_t              _directIb1Stream;
    uint64_t                       _directIb1SegIova;
    uint32_t                       _directIb1SegWordCap;
    uint32_t                       _directIb1BaseWord;
    size_t                         _directIb1IbIndex;
    uint8_t                        _directIb1PreambleEmitted;
    uint8_t                        _directCcuColorDirty;
    uint8_t                        _directCcuDepthDirty;
    uint8_t                        _directUcheDirty;
    uint8_t                        _directInComputeMode;
    uint8_t                        _directSysmemEndDeferred;
    std::atomic<bool>              _owesSlot;
    std::atomic<bool>              _schedDispatched;
    std::atomic<bool>              _schedFinished;
    std::atomic<bool>              _compDispatched;
    std::atomic<bool>              _compClaimed;
    std::atomic<bool>              _compFinished;
    std::atomic<bool>              _submitDone;
    std::atomic<A830DeferredSync *> _deferredSync;
}
- (instancetype)initWithA830Queue:(A830DirectMetalCommandQueue *)queue
               retainedReferences:(BOOL)retained;
- (A830RenderEncoderState *)a830AcquireRenderEncoderState;
- (void)a830ReleaseRenderEncoderState:(A830RenderEncoderState *)state;
- (A830ComputeEncoderState *)a830AcquireComputeEncoderState;
- (void)a830ReleaseComputeEncoderState:(A830ComputeEncoderState *)state;
- (void)a830ReturnEncoderStatesToQueue;
- (void)retainResourceIfNeeded:(id)res;
- (void)noteWriteIOSurface:(IOSurfaceRef)surf;
- (void)noteWriteIOSurface:(IOSurfaceRef)surf trackLayout:(BOOL)trackLayout isUbwc5Now:(BOOL)isUbwc5Now;
- (void)noteReadIOSurface:(IOSurfaceRef)surf;
- (void)noteBackingCpuWriteback:(A830TextureBacking *)backing;
- (void)markEncodingError:(NSInteger)code detail:(NSString *)detail;
- (void)markDirtyRtIova:(uint64_t)iova isDepth:(BOOL)isDepth;
- (BOOL)isDirtyRtIova:(uint64_t)iova;
- (void)clearDirtyRts;
- (void)a830ReturnQueueSlot;
- (id<MTLDevice>)device;
- (id<MTLCommandQueue>)commandQueue;
- (MTLCommandBufferStatus)status;
- (NSError *)error;
- (BOOL)retainedReferences;
- (CFTimeInterval)kernelStartTime;
- (CFTimeInterval)kernelEndTime;
- (CFTimeInterval)GPUStartTime;
- (CFTimeInterval)GPUEndTime;
- (void)setResponsibleTaskIDs:(const unsigned int *)taskIDs count:(unsigned int)count;
- (void)setProtectionOptions:(NSUInteger)options;
- (NSUInteger)protectionOptions;
- (void)pushDebugGroup:(NSString *)string;
- (void)popDebugGroup;
- (id<MTLComputeCommandEncoder>)computeCommandEncoder;
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type;
- (id<MTLBlitCommandEncoder>)blitCommandEncoder;
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc;
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc;
- (id<MTLResourceStateCommandEncoder>)resourceStateCommandEncoder;
- (id)accelerationStructureCommandEncoder;
- (void)presentDrawable:(id<MTLDrawable>)drawable;
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime;
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration;
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value;
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value;
- (void)addScheduledHandler:(MTLCommandBufferHandler)block;
- (void)addCompletedHandler:(MTLCommandBufferHandler)block;
- (void)enqueue;
- (void)commit;
- (void)commitWithDeadline:(NSUInteger)deadline;
- (void)commitAndHold;
- (void)commitWithOptions:(NSDictionary *)options;
- (void)addPurgedResource:(id<MTLResource>)resource;
- (void)addPurgedHeap:(id<MTLHeap>)heap;
- (void)a830FinishOnFenceThread:(dispatch_queue_t)handlerQ reapAfter:(BOOL)reapAfter;
- (void)waitUntilScheduled;
- (void)waitUntilCompleted;
@end

// Zero-overhead inline accessors (single ldr/str, zero objc_msgSend).
static inline const A830StatPage *a830QueueStat(A830DirectMetalCommandQueue *q) { return q->_stat; }
static inline io_connect_t a830QueueConn(A830DirectMetalCommandQueue *q) { return q->_conn; }
static inline uint32_t a830QueueCtx(A830DirectMetalCommandQueue *q) { return q->_ctxHandle; }
static inline uint64_t a830QueueStaticNopIova(A830DirectMetalCommandQueue *q) {
    return (q->_sharedTarget ? q->_sharedTarget : q)->_staticNopIova;
}
static inline A830DirectMetalDevice *a830QueueDevice(A830DirectMetalCommandQueue *q) { return q->_device; }
static inline dispatch_queue_t a830QueueHandlerQueue(A830DirectMetalCommandQueue *q) { return q->_handlerQueue; }
static inline dispatch_queue_t a830QueueFenceWaitQueue(A830DirectMetalCommandQueue *q) { return q->_fenceWaitQueue; }
static inline dispatch_queue_t a830QueueDeferredQueue(A830DirectMetalCommandQueue *q) { return q->_deferredCommitQueue; }
static inline std::atomic<uint32_t> &a830QueueDeferredInFlight(A830DirectMetalCommandQueue *q) { return q->_deferredInFlight; }

static inline A830DirectMetalCommandQueue *a830CmdBufQueue(A830DirectMetalCommandBuffer *cb) { return cb->_queue; }
static inline A830CmdBufBumpAllocs &a830CmdBufBump(A830DirectMetalCommandBuffer *cb) { return cb->_bump; }
static inline void a830CmdBufMarkGpuWrite(A830DirectMetalCommandBuffer *cb) { cb->_hasGpuBufferWrites = YES; }
static inline BOOL a830CmdBufHasGpuWrites(A830DirectMetalCommandBuffer *cb) { return cb->_hasGpuBufferWrites; }
static inline bool a830CmdBufDirtyRtAny(A830DirectMetalCommandBuffer *cb) { return cb->_dirtyRtCount != 0u || cb->_dirtyRtOverflow; }
static inline bool a830CmdBufDirtyRtHasDepth(A830DirectMetalCommandBuffer *cb) { return cb->_dirtyRtHasDepth; }
static inline void a830CmdBufSetDirtyRtOverflow(A830DirectMetalCommandBuffer *cb) { cb->_dirtyRtOverflow = true; }
static inline uint32_t a830CmdBufIbCount(const A830DirectMetalCommandBuffer *cb) { return cb->_ibCount; }
static inline bool a830CmdBufIbsEmpty(const A830DirectMetalCommandBuffer *cb) { return cb->_ibCount == 0u; }
static inline A830RecordedIb &a830CmdBufIbAt(A830DirectMetalCommandBuffer *cb, size_t idx) {
    return cb->_ibsOverflow ? (*cb->_ibsOverflow)[idx] : cb->_ibsInline[idx];
}
static inline void a830CmdBufPushIb(A830DirectMetalCommandBuffer *cb, const A830RecordedIb &rec) {
    if (!cb->_ibsOverflow && cb->_ibCount < 4u) {
        cb->_ibsInline[cb->_ibCount++] = rec;
        return;
    }
    if (!cb->_ibsOverflow) {
        cb->_ibsOverflow = new std::vector<A830RecordedIb>();
        cb->_ibsOverflow->assign(cb->_ibsInline, cb->_ibsInline + cb->_ibCount);
    }
    cb->_ibsOverflow->push_back(rec);
    cb->_ibCount++;
}
static inline void a830CmdBufPrependIb(A830DirectMetalCommandBuffer *cb, const A830RecordedIb &rec) {
    if (!cb->_ibsOverflow && cb->_ibCount < 4u) {
        if (cb->_ibCount > 0u) {
            std::memmove(cb->_ibsInline + 1, cb->_ibsInline, cb->_ibCount * sizeof(A830RecordedIb));
        }
        cb->_ibsInline[0] = rec;
        cb->_ibCount++;
        return;
    }
    if (!cb->_ibsOverflow) {
        cb->_ibsOverflow = new std::vector<A830RecordedIb>();
        cb->_ibsOverflow->assign(cb->_ibsInline, cb->_ibsInline + cb->_ibCount);
    }
    cb->_ibsOverflow->insert(cb->_ibsOverflow->begin(), rec);
    cb->_ibCount++;
}
static inline bool a830CmdBufIsCleanForCpuCopy(A830DirectMetalCommandBuffer *cb) {
    return cb->_ibCount == 0u && cb->_directIb1SegIova == 0ULL &&
           !cb->_hasGpuBufferWrites && cb->_dirtyRtCount == 0u && !cb->_dirtyRtOverflow &&
           cb->_pendingWaits.empty() && cb->_pendingSignals.empty();
}
static inline bool a830CmdBufMarkIbSlice(A830DirectMetalCommandBuffer *cb, uint32_t slice) {
    const uint8_t bit = static_cast<uint8_t>(1u << slice);
    if ((cb->_ibSliceMask & bit) != 0u) return false;
    cb->_ibSliceMask |= bit;
    return true;
}
static inline bool a830CmdBufMarkScratchSlice(A830DirectMetalCommandBuffer *cb, uint32_t slice) {
    const uint8_t bit = static_cast<uint8_t>(1u << slice);
    if ((cb->_scratchSliceMask & bit) != 0u) return false;
    cb->_scratchSliceMask |= bit;
    return true;
}
static inline void a830CmdBufTakeSliceMasks(A830DirectMetalCommandBuffer *cb, uint8_t *outScratchMask, uint8_t *outIbMask) {
    *outScratchMask = cb->_scratchSliceMask;
    *outIbMask = cb->_ibSliceMask;
    cb->_scratchSliceMask = 0u;
    cb->_ibSliceMask = 0u;
}
static inline void a830CmdBufDirectMarkCcuColorDirty(A830DirectMetalCommandBuffer *cb) {
    cb->_directCcuColorDirty = 1u;
}
static inline void a830CmdBufDirectMarkUcheDirty(A830DirectMetalCommandBuffer *cb) {
    cb->_directUcheDirty = 1u;
}
static inline void a830CmdBufDirectClearCcuDirty(A830DirectMetalCommandBuffer *cb) {
    cb->_directCcuColorDirty = 0u;
    cb->_directCcuDepthDirty = 0u;
}
static inline void a830CmdBufDirectClearUcheDirty(A830DirectMetalCommandBuffer *cb) {
    cb->_directUcheDirty = 0u;
}
static inline bool a830CmdBufDirectCcuColorDirty(A830DirectMetalCommandBuffer *cb) {
    return cb->_directCcuColorDirty != 0u;
}
static inline bool a830CmdBufDirectCcuDepthDirty(A830DirectMetalCommandBuffer *cb) {
    return cb->_directCcuDepthDirty != 0u;
}
static inline bool a830CmdBufDirectUcheDirty(A830DirectMetalCommandBuffer *cb) {
    return cb->_directUcheDirty != 0u;
}

// Cross-encoder 1-Pass direct IB1/IB2 helpers (defined in A830MetalCommandBuffer.mm).
A830_INTERNAL BOOL a830CmdBufEnsureDirectIb1(A830DirectMetalCommandBuffer *cb,
                                             uint32_t minDwords,
                                             a830_pm4_stream_t **outStream);
A830_INTERNAL void a830CmdBufCommitDirectIb1(A830DirectMetalCommandBuffer *cb);
A830_INTERNAL void a830CmdBufSealDirectIb1(A830DirectMetalCommandBuffer *cb, BOOL emitGpuTsEnd = NO);
A830_INTERNAL A830DirectIb1Ops a830CmdBufDirectIb1Ops(A830DirectMetalCommandBuffer *cb);
A830_INTERNAL BOOL a830CmdBufAllocIb2(A830DirectMetalCommandBuffer *cb,
                                      uint32_t minDwords,
                                      uint32_t **outCpu,
                                      uint64_t *outIova,
                                      uint32_t *outCapDwords);
A830_INTERNAL void a830CmdBufCommitIb2(A830DirectMetalCommandBuffer *cb,
                                       uint32_t wordsWritten);

// Hot-path per-CB inline helpers (zero indirect call).
inline void a830RetainResourceFast(A830DirectMetalCommandBuffer *cb, id res) {
    if (!res) return;
    const uint64_t rt0 = a830ProfEnabled() ? nowNs() : 0ULL;
    const void *p = (__bridge const void *)res;
    const uintptr_t h = (reinterpret_cast<uintptr_t>(p) >> 4) * 0x9E3779B97F4A7C15ULL;
    uint32_t idx = static_cast<uint32_t>(h >> 57); // top 7 bits -> 0..127
    const uint32_t gen = cb->_retFilterEpoch;
    for (uint32_t probe = 0u; probe < 128u; ++probe, idx = (idx + 1u) & 127u) {
        if (cb->_retFilterGen[idx] != gen) {
            // Empty slot: insert unless load limit reached (overflow falls back to retaining directly).
            if (cb->_retFilterCount < 96u) {
                cb->_retFilterKeys[idx] = const_cast<void *>(p);
                cb->_retFilterGen[idx] = gen;
                cb->_retFilterCount++;
            }
            break;
        }
        if (cb->_retFilterKeys[idx] == p) {
            if (rt0) {
                gA830Prof.retainCalls.fetch_add(1ULL, std::memory_order_relaxed);
                gA830Prof.retainNs.fetch_add(nowNs() - rt0, std::memory_order_relaxed);
            }
            return; // Already retained in this CB epoch
        }
    }
    const void *cfRef = CFRetain((__bridge CFTypeRef)res);
    if (cb->_retInlineCount < 32u) {
        cb->_retInline[cb->_retInlineCount++] = cfRef;
    } else {
        if (cb->_retainedPtrs.capacity() == 0u) {
            [cb->_queue borrowRetVec:cb->_retainedPtrs];
        }
        cb->_retainedPtrs.push_back(cfRef);
    }
    if (rt0) {
        gA830Prof.retainCalls.fetch_add(1ULL, std::memory_order_relaxed);
        gA830Prof.retainNs.fetch_add(nowNs() - rt0, std::memory_order_relaxed);
    }
}

inline uint64_t a830AllocCmdBufScratch(A830DirectMetalCommandBuffer *cb,
                                       uint32_t bytes,
                                       void **outCpu) {
    const uint32_t aligned = (bytes + 63u) & ~63u;
    A830CmdBufBumpAllocs &bump = a830CmdBufBump(cb);
    if (aligned <= bump.scratchRem) {
        const uint64_t va = bump.scratchIova;
        if (outCpu) *outCpu = bump.scratchCpu;
        bump.scratchIova += aligned;
        bump.scratchCpu  += aligned;
        bump.scratchRem  -= aligned;
        return va;
    }
    A830DirectMetalCommandQueue *q = a830CmdBufQueue(cb);
    const uint32_t minChunk = (q->_scratchBo.sizeBytes >= (16ULL << 20)) ? 262144u : 65536u;
    const uint32_t chunkSz = (aligned > minChunk) ? aligned : minChunk;
    void *chunkCpu = nullptr;
    const uint64_t chunkVa = [q allocScratchSlab:chunkSz outCpuPtr:&chunkCpu zeroInit:NO forCmdBuf:cb];
    if (!chunkVa || !chunkCpu) {
        if (outCpu) *outCpu = nullptr;
        return 0ULL;
    }
    if (outCpu) *outCpu = chunkCpu;
    bump.scratchIova = chunkVa + aligned;
    bump.scratchCpu  = reinterpret_cast<uint8_t *>(chunkCpu) + aligned;
    bump.scratchRem  = chunkSz - aligned;
    return chunkVa;
}

inline uint32_t *a830AllocCmdBufIb1(A830DirectMetalCommandBuffer *cb,
                                    uint32_t dwords,
                                    uint64_t *outIova) {
    const uint32_t alignedDw = (dwords + 15u) & ~15u;
    A830CmdBufBumpAllocs &bump = a830CmdBufBump(cb);
    if (alignedDw <= bump.ib1RemDw) {
        uint32_t *ptr = bump.ib1Cpu;
        if (outIova) *outIova = bump.ib1Iova;
        bump.ib1Cpu   += alignedDw;
        bump.ib1Iova  += static_cast<uint64_t>(alignedDw) * 4ULL;
        bump.ib1RemDw -= alignedDw;
        return ptr;
    }
    const uint32_t chunkDw = (alignedDw > 16384u) ? alignedDw : 16384u;
    auto slice = [a830CmdBufQueue(cb) allocIbSlice:chunkDw forCmdBuf:cb];
    if (!slice.valid()) {
        if (outIova) *outIova = 0ULL;
        return nullptr;
    }
    uint32_t *ptr = slice.cpuPtr;
    if (outIova) *outIova = slice.iova;
    bump.ib1Cpu   = ptr + alignedDw;
    bump.ib1Iova  = slice.iova + static_cast<uint64_t>(alignedDw) * 4ULL;
    bump.ib1RemDw = slice.capacityDwords - alignedDw;
    return ptr;
}
