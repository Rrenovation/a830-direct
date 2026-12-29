// SPDX-License-Identifier: MIT
//
// inline_encoder.hpp -- Zero-lock, zero-ARC, zero-syscall A830Direct Metal
// runtime hot path:
//   - IbRingArena: O(1) pinned-BO command slice allocator (4 GiB safe)
//   - A830CommandQueue: Lock-free SPSC submit + Dekker doorbell + EpochReclaim
//   - InlineRenderEncoder: Direct-to-IB2 draws + IB1 12 MiB GMEM bin loop
//   - InlineComputeEncoder: Direct-to-IB1 CP_EXEC_CS dispatches
//
// Design invariants:
//   - ZERO mutexes, ZERO heap allocations, ZERO FFI trampolines on hot path.
//   - ZERO Gallium / Vulkan intermediate command buffers.
//   - Mandatory A830 CCHE barrier & 32768 degenerate triangle PSO check enforced.
#pragma once

#include "a830_ring_abi.h"
#include "pm4_a830.hpp"
#include "epoch_pool.hpp"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

namespace a830::runtime {

// =========================================================================
// 1. Minimal Gen8 Register Indices Used by Inline Encoders
//    (Placeholder symbolic Gen8 dword offsets; hardware-validated values
//     override cleanly without changing encoder structure or ABI.)
// =========================================================================
namespace reg {
inline constexpr uint32_t kGrasClViewportXOffset   = 0x8100u; // 6 consecutive floats
inline constexpr uint32_t kGrasScScreenScissorTl   = 0x8110u; // TL + BR (2 regs)
inline constexpr uint32_t kGrasScWindowScissorTl   = 0x8120u; // Bin window TL + BR
inline constexpr uint32_t kRbWindowOffset          = 0x8890u; // Current GMEM bin X/Y
inline constexpr uint32_t kRbMrt0BufInfo           = 0x8820u; // GMEM / UBWC target info
inline constexpr uint32_t kRbResolveOperation      = 0x88D0u; // GMEM -> Sysmem/UBWC5 store
inline constexpr uint32_t kVfdFetchInstrBase       = 0xA000u; // 2 regs (64b IOVA) per slot
inline constexpr uint32_t kSpFsTexDescBase         = 0xA980u; // 2 regs (64b IOVA) per slot
inline constexpr uint32_t kSpCsBufDescBase         = 0xA9C0u; // 2 regs (64b IOVA) per slot
} // namespace reg

// =========================================================================
// 2. O(1) Pinned-BO Indirect Buffer Ring Arena (Never Crosses 4 GiB)
// =========================================================================
struct IbSlice {
    uint32_t *cpuPtr         = nullptr;
    uint64_t  iova           = 0ULL;
    uint32_t  capacityDwords = 0u;
    bool      valid() const { return cpuPtr != nullptr && capacityDwords > 0u; }
};

class IbRingArena {
public:
    static constexpr uint32_t kAlignDwords = 16u; // 64-byte cache line alignment

    IbRingArena() = default;
    IbRingArena(uint32_t *cpuBase, uint64_t iovaBase, uint32_t capacityDwords) {
        init(cpuBase, iovaBase, capacityDwords);
    }

    bool init(uint32_t *cpuBase, uint64_t iovaBase, uint32_t capacityDwords) {
        if (!cpuBase || capacityDwords < kAlignDwords || (iovaBase & 63ULL) != 0ULL) {
            return false;
        }
        // Ensure entire arena resides within a single 4 GiB IB1 block.
        if (a830_ib_crosses_4g(iovaBase, static_cast<uint64_t>(capacityDwords) * 4ULL)) {
            return false;
        }
        cpuBase_        = cpuBase;
        iovaBase_       = iovaBase;
        capacityDwords_ = capacityDwords & ~(kAlignDwords - 1u);
        cursorDwords_   = 0u;
        return true;
    }

    void reset() { cursorDwords_ = 0u; }

    uint32_t usedDwords() const { return cursorDwords_; }
    uint32_t capacityDwords() const { return capacityDwords_; }

    // Reserve a contiguous slice for an encoder; wraps cleanly to 0 if tail is short.
    // Callers reclaim/reset on frame boundary or ring fence retirement.
    IbSlice allocate(uint32_t dwords) {
        if (!cpuBase_ || dwords == 0u || dwords > capacityDwords_) {
            return IbSlice{};
        }
        const uint32_t aligned = (dwords + kAlignDwords - 1u) & ~(kAlignDwords - 1u);
        if (aligned > capacityDwords_) {
            return IbSlice{};
        }
        if (cursorDwords_ + aligned > capacityDwords_) {
            cursorDwords_ = 0u;
        }
        const uint32_t off = cursorDwords_;
        cursorDwords_ += aligned;
        return IbSlice{
            cpuBase_ + off,
            iovaBase_ + static_cast<uint64_t>(off) * 4ULL,
            aligned
        };
    }

    // Trim an unused tail of the MOST RECENT allocation to maximize arena density.
    void trimLast(const IbSlice &slice, uint32_t usedDwords) {
        if (!cpuBase_ || !slice.valid()) return;
        const uint32_t sliceOff = static_cast<uint32_t>(slice.cpuPtr - cpuBase_);
        if (sliceOff + slice.capacityDwords != cursorDwords_) {
            return; // Not the latest allocation
        }
        const uint32_t usedAligned =
            ((usedDwords ? usedDwords : 1u) + kAlignDwords - 1u) & ~(kAlignDwords - 1u);
        if (usedAligned <= slice.capacityDwords) {
            cursorDwords_ = sliceOff + usedAligned;
        }
    }

private:
    uint32_t *cpuBase_        = nullptr;
    uint64_t  iovaBase_       = 0ULL;
    uint32_t  capacityDwords_ = 0u;
    uint32_t  cursorDwords_   = 0u;
};

// =========================================================================
// 3. Zero-Syscall Userspace Command Queue (SPSC Ring + Dekker Doorbell)
// =========================================================================
struct CommitResult {
    bool     ok               = false;
    bool     rangDoorbell     = false; // True only on cold wake (SLEEPING -> POLLING)
    uint64_t fenceSeq         = 0ULL;
};

// DoorbellFn concept: void(uint32_t targetWriteIdx)
template <typename DoorbellFn>
class A830CommandQueue {
public:
    A830CommandQueue(A830SubmitRing *ring,
                     const A830HwTimestamps *hwTs,
                     const A830StatPage *statPage,
                     DoorbellFn doorbell)
        : ring_(ring), hwTs_(hwTs), statPage_(statPage), doorbell_(doorbell) {}

    // Zero-syscall hardware EOP query directly from RO-mapped s->timestamps!
    inline uint32_t completedHwTs() const {
        return hwTs_ ? __atomic_load_n(&hwTs_->eop_ts, __ATOMIC_ACQUIRE) : 0u;
    }

    inline uint32_t startedHwTs() const {
        return hwTs_ ? __atomic_load_n(&hwTs_->sop_ts, __ATOMIC_ACQUIRE) : 0u;
    }

    // Zero-syscall 64-bit retired fence from RO-mapped A830StatPage.
    inline uint64_t completedFence() const {
        return statPage_ ? __atomic_load_n(&statPage_->done_fence, __ATOMIC_ACQUIRE) : 0ULL;
    }

    inline uint32_t recoveryEpoch() const {
        return statPage_ ? __atomic_load_n(&statPage_->recovery_epoch, __ATOMIC_ACQUIRE) : 0u;
    }

    uint64_t lastSubmittedFence() const { return nextFenceSeq_ - 1ULL; }
    uint64_t totalCommits() const { return totalCommits_; }
    uint64_t totalDoorbellSyscalls() const { return totalDoorbells_; }

    // Defer a resource handle for zero-ARC batch release once `fenceSeq` retires.
    bool deferRelease(uint64_t fenceSeq, uint64_t resourceHandle) {
        return reclaimPool_.defer(fenceSeq, resourceHandle);
    }

    template <typename ReleaseFn>
    uint32_t reclaimCompleted(ReleaseFn &&fn) {
        return reclaimPool_.reclaim(completedFence(), static_cast<ReleaseFn &&>(fn));
    }

    uint32_t pendingReclaims() const { return reclaimPool_.pending(); }

    // Lock-free zero-syscall submission into shared SPSC ring.
    // Invokes `doorbell_` ONLY if KMD is in A830_KMD_SLEEPING (Dekker handshake).
    CommitResult commit(uint64_t ib1Iova,
                        uint32_t ib1Dwords,
                        uint64_t ib2Iova = 0ULL,
                        uint32_t ib2Dwords = 0u,
                        uint32_t flags = A830_SUBMIT_NONE,
                        uint32_t waitSurfaceId = 0u,
                        uint64_t waitFenceSeq = 0ULL,
                        uint64_t targetSurfaceId = 0ULL,
                        uint64_t submitTsNs = 0ULL) {
        CommitResult res{};
        if (!ring_ || !statPage_ || ib1Dwords == 0u || ib1Dwords > A830_MAX_IB_DWORDS) {
            return res;
        }
        const uint64_t fence = nextFenceSeq_;
        A830SubmitSlot slot{};
        slot.ib1_iova          = ib1Iova;
        slot.ib1_dwords        = ib1Dwords;
        slot.flags             = flags;
        slot.fence_seq         = fence;
        slot.ib2_iova          = ib2Iova;
        slot.ib2_dwords        = ib2Dwords;
        slot.wait_surface_id   = waitSurfaceId;
        slot.wait_fence_seq    = waitFenceSeq;
        slot.submit_ts_ns      = submitTsNs;
        slot.target_surface_id = targetSurfaceId;

        if (!a830_ring_push(ring_, &slot)) {
            return res; // Ring full
        }

        nextFenceSeq_++;
        totalCommits_++;
        res.ok       = true;
        res.fenceSeq = fence;

        // Producer side of Dekker sleep/wake protocol:
        // a830_ring_push published `write_idx`; SEQ_CST ensures we observe
        // SLEEPING if KMD entered sleep right before reading our write_idx.
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        const uint32_t state = __atomic_load_n(&statPage_->kmd_state, __ATOMIC_ACQUIRE);
        if (state == A830_KMD_SLEEPING) {
            const uint32_t w = __atomic_load_n(&ring_->hdr.write_idx, __ATOMIC_RELAXED);
            doorbell_(w);
            totalDoorbells_++;
            res.rangDoorbell = true;
        }
        return res;
    }

private:
    A830SubmitRing              *ring_           = nullptr;
    const A830HwTimestamps      *hwTs_           = nullptr;
    const A830StatPage          *statPage_       = nullptr;
    DoorbellFn                   doorbell_;
    EpochReclaimPool<uint64_t>   reclaimPool_{};
    uint64_t                     nextFenceSeq_   = 1ULL;
    uint64_t                     totalCommits_   = 0ULL;
    uint64_t                     totalDoorbells_ = 0ULL;
};

// =========================================================================
// 4. InlineRenderEncoder: Zero-Lock Direct-to-IB2 Draws + IB1 GMEM Loop
// =========================================================================
struct Viewport {
    float originX = 0.0f;
    float originY = 0.0f;
    float width   = 0.0f;
    float height  = 0.0f;
    float znear   = 0.0f;
    float zfar    = 1.0f;
};

struct ScissorRect {
    uint32_t x = 0u;
    uint32_t y = 0u;
    uint32_t w = 0u;
    uint32_t h = 0u;
};

struct RenderPassConfig {
    pm4::GmemPassDesc gmem{};
    uint64_t          colorTargetIova   = 0ULL;
    uint32_t          colorTargetStride = 0u;
    bool              colorTargetUbwc5  = false;
    bool              clearColor        = false;
    bool              storeColor        = true;
    uint64_t          targetSurfaceId   = 0ULL;
};

struct EncodedRenderPass {
    bool             valid         = false;
    uint64_t         ib1Iova       = 0ULL;
    uint32_t         ib1Dwords     = 0u;
    uint64_t         ib2Iova       = 0ULL;
    uint32_t         ib2Dwords     = 0u;
    uint32_t         drawCount     = 0u;
    uint32_t         psoSwitches   = 0u;
    uint32_t         fbBarriers    = 0u;
    pm4::GmemBinPlan binPlan{};
};

class InlineRenderEncoder {
public:
    static constexpr uint32_t kMaxVertexSlots = 8u;
    static constexpr uint32_t kMaxTexSlots    = 8u;
    static constexpr uint32_t kPsoStateGroup  = 0u;

    InlineRenderEncoder() = default;

    // Begin encoding directly into pinned IB1 (shell) and IB2 (draws).
    bool begin(const RenderPassConfig &cfg, const IbSlice &ib1Slice, const IbSlice &ib2Slice) {
        if (!ib1Slice.valid() || !ib2Slice.valid()) {
            return false;
        }
        cfg_     = cfg;
        ib1Slice_ = ib1Slice;
        ib2Slice_ = ib2Slice;
        ib1_.reset(ib1Slice.cpuPtr, ib1Slice.capacityDwords);
        ib2_.reset(ib2Slice.cpuPtr, ib2Slice.capacityDwords);
        binPlan_ = pm4::planA830GmemBins(cfg.gmem);

        // Reset deduplication cache
        boundPsoIova_      = 0ULL;
        psoUsesFbFetch_    = false;
        fbBarrierPending_  = false;
        hasViewport_       = false;
        hasScissor_        = false;
        drawCount_         = 0u;
        psoSwitches_       = 0u;
        fbBarriers_        = 0u;
        for (uint32_t i = 0; i < kMaxVertexSlots; ++i) boundVbuf_[i] = 0ULL;
        for (uint32_t i = 0; i < kMaxTexSlots; ++i)    boundTex_[i]  = 0ULL;
        active_ = true;
        return true;
    }

    // Bind a pre-baked A830 PSO via a single 4-dword CP_SET_DRAW_STATE packet.
    // Fail-fast rejects PSOs missing the A830 32768 degenerate triangle quirk.
    inline bool setRenderPipelineState(const pm4::PrebakedPsoHeader &pso) {
        if (!active_ || !pm4::validateA830PsoHeader(pso) || pso.pm4BlockIova == 0ULL) {
            return false;
        }
        if (boundPsoIova_ == pso.pm4BlockIova) {
            return true; // Deduplicated: 0 dwords emitted!
        }
        const uint32_t mask = binPlan_.useSysmem
            ? pm4::kDsEnableSysmem
            : (pm4::kDsEnableBinning | pm4::kDsEnableGmem);
        if (!ib2_.emitSetDrawStateGroup(kPsoStateGroup, mask, pso.pm4BlockIova, pso.pm4Dwords)) {
            return false;
        }
        boundPsoIova_   = pso.pm4BlockIova;
        psoUsesFbFetch_ = (pso.flags & pm4::kPsoFlagUsesFbFetch) != 0u;
        if (psoUsesFbFetch_ && drawCount_ > 0u) {
            fbBarrierPending_ = true;
        }
        psoSwitches_++;
        return true;
    }

    inline void setViewport(const Viewport &vp) {
        if (!active_) return;
        if (hasViewport_ &&
            vp.originX == vp_.originX && vp.originY == vp_.originY &&
            vp.width == vp_.width && vp.height == vp_.height &&
            vp.znear == vp_.znear && vp.zfar == vp_.zfar) {
            return;
        }
        vp_          = vp;
        hasViewport_ = true;
        const float halfW = vp.width * 0.5f;
        const float halfH = vp.height * 0.5f;
        const float vals[6] = {
            halfW, vp.originX + halfW,
            -halfH, vp.originY + halfH,
            vp.zfar - vp.znear, vp.znear
        };
        uint32_t raw[6];
        for (uint32_t i = 0; i < 6u; ++i) {
            raw[i] = floatBits(vals[i]);
        }
        ib2_.emitRegs(reg::kGrasClViewportXOffset, raw, 6u);
    }

    inline void setScissorRect(const ScissorRect &sc) {
        if (!active_ || sc.w == 0u || sc.h == 0u) return;
        if (hasScissor_ && sc.x == sc_.x && sc.y == sc_.y && sc.w == sc_.w && sc.h == sc_.h) {
            return;
        }
        sc_         = sc;
        hasScissor_ = true;
        const uint32_t tl = (sc.x & 0xFFFFu) | ((sc.y & 0xFFFFu) << 16);
        const uint32_t br = ((sc.x + sc.w - 1u) & 0xFFFFu) | (((sc.y + sc.h - 1u) & 0xFFFFu) << 16);
        const uint32_t regs[2] = { tl, br };
        ib2_.emitRegs(reg::kGrasScScreenScissorTl, regs, 2u);
    }

    inline void setVertexBuffer(uint32_t slot, uint64_t iova, uint64_t offset = 0ULL) {
        if (!active_ || slot >= kMaxVertexSlots) return;
        const uint64_t addr = iova + offset;
        if (boundVbuf_[slot] == addr) return;
        boundVbuf_[slot] = addr;
        ib2_.emitReg64(reg::kVfdFetchInstrBase + slot * 2u, addr);
    }

    inline void setFragmentTexture(uint32_t slot, uint64_t iova) {
        if (!active_ || slot >= kMaxTexSlots) return;
        if (boundTex_[slot] == iova) return;
        boundTex_[slot] = iova;
        ib2_.emitReg64(reg::kSpFsTexDescBase + slot * 2u, iova);
    }

    // Explicit framebuffer-fetch / render-target coherence barrier (A830 CCHE + UCHE + CCU).
    inline void textureBarrier() {
        if (!active_) return;
        ib2_.emitFbFetchBarrier();
        fbBarrierPending_ = false;
        fbBarriers_++;
    }

    // Hot-path non-indexed draw: writes 4 dwords straight into pinned IB2.
    inline void drawPrimitives(pm4::PrimType prim, uint32_t vertexCount, uint32_t instanceCount = 1u) {
        if (!active_ || vertexCount == 0u || instanceCount == 0u) return;
        if (fbBarrierPending_) {
            textureBarrier();
        }
        ib2_.emitDrawNonIndexed(prim, vertexCount, instanceCount);
        drawCount_++;
        if (psoUsesFbFetch_) {
            fbBarrierPending_ = true;
        }
    }

    // Hot-path indexed draw: writes 8 dwords straight into pinned IB2.
    inline void drawIndexedPrimitives(pm4::PrimType prim,
                                      uint32_t indexCount,
                                      uint32_t instanceCount,
                                      uint64_t indexBufIova,
                                      uint32_t indexBufBytes,
                                      bool isUint32Index = true) {
        if (!active_ || indexCount == 0u || instanceCount == 0u || indexBufIova == 0ULL) return;
        if (fbBarrierPending_) {
            textureBarrier();
        }
        ib2_.emitDrawIndexed(prim, indexCount, instanceCount, indexBufIova, indexBufBytes, isUint32Index);
        drawCount_++;
        if (psoUsesFbFetch_) {
            fbBarrierPending_ = true;
        }
    }

    // Finalize IB2 and assemble the IB1 GMEM tile/resolve shell (or Sysmem shell).
    EncodedRenderPass endEncoding() {
        EncodedRenderPass out{};
        if (!active_) return out;
        active_ = false;

        if (ib2_.overflowed()) {
            return out;
        }
        const uint32_t ib2Dwords = ib2_.dwordsWritten();

        // Program color target base + UBWC 5.0 flag bit
        const uint32_t targetInfo = (cfg_.colorTargetStride & 0xFFFFu) |
                                    (cfg_.colorTargetUbwc5 ? (1u << 31) : 0u);
        ib1_.emitReg(reg::kRbMrt0BufInfo, targetInfo);
        if (cfg_.colorTargetIova != 0ULL) {
            ib1_.emitReg64(reg::kRbMrt0BufInfo + 1u, cfg_.colorTargetIova);
        }

        if (binPlan_.useSysmem) {
            ib1_.emitSetMarker(pm4::kMarkerDirectRender);
            if (ib2Dwords > 0u) {
                ib1_.emitIndirectBuffer(ib2Slice_.iova, ib2Dwords);
            }
            ib1_.emitEventWrite7(pm4::kEvCcuResolveClean);
            ib1_.emitEventWrite7(pm4::kEvCacheFlushTs);
        } else {
            // 1. Visibility binning pass (only when draws exist and >1 bin)
            if (drawCount_ > 0u && (binPlan_.numBinsX * binPlan_.numBinsY) > 1u) {
                ib1_.emitSetMarker(pm4::kMarkerBinning);
                ib1_.emitIndirectBuffer(ib2Slice_.iova, ib2Dwords);
                ib1_.emitWaitForIdle();
            }

            // 2. Deterministic GMEM bin loop across 12 MiB on-chip SRAM
            for (uint32_t by = 0u; by < binPlan_.numBinsY; ++by) {
                const uint32_t y0 = by * binPlan_.binH;
                const uint32_t y1 = ((y0 + binPlan_.binH) < cfg_.gmem.height)
                                        ? (y0 + binPlan_.binH - 1u)
                                        : (cfg_.gmem.height - 1u);
                for (uint32_t bx = 0u; bx < binPlan_.numBinsX; ++bx) {
                    const uint32_t x0 = bx * binPlan_.binW;
                    const uint32_t x1 = ((x0 + binPlan_.binW) < cfg_.gmem.width)
                                            ? (x0 + binPlan_.binW - 1u)
                                            : (cfg_.gmem.width - 1u);

                    const uint32_t winOffset = (x0 & 0xFFFFu) | ((y0 & 0xFFFFu) << 16);
                    const uint32_t winTl     = winOffset;
                    const uint32_t winBr     = (x1 & 0xFFFFu) | ((y1 & 0xFFFFu) << 16);
                    const uint32_t scRegs[2] = { winTl, winBr };

                    ib1_.emitReg(reg::kRbWindowOffset, winOffset);
                    ib1_.emitRegs(reg::kGrasScWindowScissorTl, scRegs, 2u);
                    ib1_.emitSetMarker(pm4::kMarkerGmemRender);

                    if (ib2Dwords > 0u) {
                        ib1_.emitIndirectBuffer(ib2Slice_.iova, ib2Dwords);
                    }

                    if (cfg_.storeColor) {
                        ib1_.emitSetMarker(pm4::kMarkerResolve);
                        ib1_.emitReg(reg::kRbResolveOperation,
                                     cfg_.colorTargetUbwc5 ? 0x00000005u : 0x00000001u);
                        ib1_.emitEventWrite7(pm4::kEvCcuResolveClean);
                    }
                }
            }
            ib1_.emitEventWrite7(pm4::kEvCacheFlushTs);
        }

        if (ib1_.overflowed() || ib1_.dwordsWritten() == 0u) {
            return out;
        }

        out.valid       = true;
        out.ib1Iova     = ib1Slice_.iova;
        out.ib1Dwords   = ib1_.dwordsWritten();
        out.ib2Iova     = ib2Dwords ? ib2Slice_.iova : 0ULL;
        out.ib2Dwords   = ib2Dwords;
        out.drawCount   = drawCount_;
        out.psoSwitches = psoSwitches_;
        out.fbBarriers  = fbBarriers_;
        out.binPlan     = binPlan_;
        return out;
    }

private:
    static inline uint32_t floatBits(float f) {
        union { float f; uint32_t u; } v{ f };
        return v.u;
    }

    bool             active_           = false;
    RenderPassConfig cfg_{};
    IbSlice          ib1Slice_{};
    IbSlice          ib2Slice_{};
    pm4::Pm4Writer   ib1_{};
    pm4::Pm4Writer   ib2_{};
    pm4::GmemBinPlan binPlan_{};

    uint64_t         boundPsoIova_     = 0ULL;
    bool             psoUsesFbFetch_   = false;
    bool             fbBarrierPending_ = false;
    bool             hasViewport_      = false;
    bool             hasScissor_       = false;
    Viewport         vp_{};
    ScissorRect      sc_{};
    uint64_t         boundVbuf_[kMaxVertexSlots]{};
    uint64_t         boundTex_[kMaxTexSlots]{};

    uint32_t         drawCount_        = 0u;
    uint32_t         psoSwitches_      = 0u;
    uint32_t         fbBarriers_       = 0u;
};

// =========================================================================
// 5. InlineComputeEncoder: Zero-Lock Direct-to-IB1 CP_EXEC_CS
// =========================================================================
struct EncodedComputePass {
    bool     valid         = false;
    uint64_t ib1Iova       = 0ULL;
    uint32_t ib1Dwords     = 0u;
    uint32_t dispatchCount = 0u;
    uint32_t psoSwitches   = 0u;
};

class InlineComputeEncoder {
public:
    static constexpr uint32_t kMaxBufSlots = 16u;

    InlineComputeEncoder() = default;

    bool begin(const IbSlice &ib1Slice) {
        if (!ib1Slice.valid()) return false;
        ib1Slice_     = ib1Slice;
        ib1_.reset(ib1Slice.cpuPtr, ib1Slice.capacityDwords);
        boundPsoIova_ = 0ULL;
        markerSent_   = false;
        dispatches_   = 0u;
        psoSwitches_  = 0u;
        for (uint32_t i = 0; i < kMaxBufSlots; ++i) boundBuf_[i] = 0ULL;
        active_ = true;
        return true;
    }

    inline bool setComputePipelineState(const pm4::PrebakedPsoHeader &pso) {
        if (!active_ || !pm4::validateA830PsoHeader(pso) || pso.pm4BlockIova == 0ULL) {
            return false;
        }
        if (boundPsoIova_ == pso.pm4BlockIova) {
            return true; // Deduplicated
        }
        if (!markerSent_) {
            ib1_.emitSetMarker(pm4::kMarkerCompute);
            markerSent_ = true;
        }
        if (!ib1_.emitIndirectBuffer(pso.pm4BlockIova, pso.pm4Dwords)) {
            return false;
        }
        boundPsoIova_ = pso.pm4BlockIova;
        psoSwitches_++;
        return true;
    }

    inline void setBuffer(uint32_t slot, uint64_t iova, uint64_t offset = 0ULL) {
        if (!active_ || slot >= kMaxBufSlots) return;
        const uint64_t addr = iova + offset;
        if (boundBuf_[slot] == addr) return;
        boundBuf_[slot] = addr;
        ib1_.emitReg64(reg::kSpCsBufDescBase + slot * 2u, addr);
    }

    inline void dispatchThreadgroups(uint32_t gx, uint32_t gy, uint32_t gz) {
        if (!active_ || gx == 0u || gy == 0u || gz == 0u) return;
        if (!markerSent_) {
            ib1_.emitSetMarker(pm4::kMarkerCompute);
            markerSent_ = true;
        }
        ib1_.emitDispatchCompute(gx, gy, gz);
        dispatches_++;
    }

    inline void memoryBarrier() {
        if (!active_) return;
        ib1_.emitEventWrite7(pm4::kEvCacheInvalidate);
        ib1_.emitWaitForIdle();
    }

    EncodedComputePass endEncoding() {
        EncodedComputePass out{};
        if (!active_) return out;
        active_ = false;
        if (dispatches_ > 0u) {
            ib1_.emitEventWrite7(pm4::kEvCacheFlushTs);
        }
        if (ib1_.overflowed() || ib1_.dwordsWritten() == 0u) {
            return out;
        }
        out.valid         = true;
        out.ib1Iova       = ib1Slice_.iova;
        out.ib1Dwords     = ib1_.dwordsWritten();
        out.dispatchCount = dispatches_;
        out.psoSwitches   = psoSwitches_;
        return out;
    }

private:
    bool           active_       = false;
    IbSlice        ib1Slice_{};
    pm4::Pm4Writer ib1_{};
    uint64_t       boundPsoIova_ = 0ULL;
    bool           markerSent_   = false;
    uint32_t       dispatches_   = 0u;
    uint32_t       psoSwitches_  = 0u;
    uint64_t       boundBuf_[kMaxBufSlots]{};
};

} // namespace a830::runtime
