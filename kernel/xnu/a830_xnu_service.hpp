// SPDX-License-Identifier: MIT
//
// a830_xnu_service.hpp -- Complete 8-method cold-path kernel service
// orchestrator for A830Direct on SM8750 (Adreno 830v2 / REDMI K90).
//
// Wires together every M1 + M3 + kernel/hw component with ZERO IOKit headers:
//   - Split-TTBR SMMU (shared TTBR1 + per-context TTBR0 with ASID + 2 MiB pages)
//   - Deferred ASID-aware TLBI batching (`TlbBatchQueue`)
//   - Lock-free HWSCHED `A830Dispatcher` + `Sm8750GpuHw` (coalesced doorbell + 8-step reset)
//   - UBWC 5.0 Sidecar table + `Sm8750DpuUbwc5Hw` (K90 dual-VIG x=603 scanout flip)
//
// All 8 ABI selectors from `abi/a830_ring_abi.h` dispatch here with fixed-size
// validated structs and zero hot-path overhead.
#pragma once

#include "a830_ring_abi.h"
#include "a830_pagetable.hpp"
#include "a830_tlb_batch.hpp"
#include "a830_hw_bridge.hpp"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(__has_include) && __has_include(<new>) && !defined(XNU_KERNEL_PRIVATE)
#include <new>
#elif !defined(A830_PLACEMENT_NEW_DEFINED) && !defined(XNU_KERNEL_PRIVATE)
#define A830_PLACEMENT_NEW_DEFINED 1
inline void *operator new(size_t, void *p) noexcept { return p; }
#endif

namespace a830::xnu {

// Status codes mapped cleanly to XNU IOReturn in a830_xnu_io_adapter.hpp.
enum class ServiceStatus : int32_t {
    Ok                 = 0,
    InvalidArg         = -1,
    NotFound           = -2,
    NoSpace            = -3,
    NoMemory           = -4,
    HardwareError      = -5,
    Unsupported        = -6,
    PermissionDenied   = -7,
};

struct PhysRun {
    uint64_t physAddr = 0ULL;
    uint64_t bytes    = 0ULL;
};

struct SharedContextMem {
    A830SubmitRing   *submitRing      = nullptr;
    A830HwTimestamps *hwTimestamps    = nullptr;
    A830StatPage     *statPage        = nullptr;
    uint32_t         *hwQueueWords    = nullptr;
    uint32_t          hwQueueGmuAddr  = 0u;
    uint32_t          submitRingToken = 0u;
    uint32_t          hwTsToken       = 0u;
    uint32_t          statPageToken   = 0u;
};

struct ImportedSurfaceInfo {
    uint64_t physAddr    = 0ULL;
    uint64_t bytes       = 0ULL;
    uint32_t width       = 0u;
    uint32_t height      = 0u;
    uint32_t rowBytes    = 0u;
    uint32_t pixelFormat = 0u;
    uint32_t dpuIova     = 0u; // Mapped DPU SMMU IOVA (0x80000000..0xC0000000)
};

// HostMemOps concept (implemented by XNU kmem/IOBufferMemoryDescriptor on device,
// or flat mock allocator in host tests):
//   bool allocContextShared(uint32_t slot, SharedContextMem *out);
//   void freeContextShared(uint32_t slot, SharedContextMem *mem);
//   bool allocBoBacking(uint64_t bytes, bool allow2M, PhysRun *outRun, uint32_t *outCpuToken);
//   void freeBoBacking(uint64_t physAddr, uint64_t bytes);
//   bool lookupIOSurface(uint32_t iosurfaceId, ImportedSurfaceInfo *out);
template <typename MmioOps, typename PlatformOps, typename PtArena, typename HostMemOps>
class A830KernelService {
public:
    static constexpr uint32_t kMaxContexts    = dispatch::A830Dispatcher<hw::Sm8750GpuHw<MmioOps, PlatformOps>>::kMaxSlots;
    static constexpr uint32_t kMaxBosPerCtx   = 128u;
    static constexpr uint64_t kMaxBoBytes     = 2ULL * 1024ULL * 1024ULL * 1024ULL; // 2 GiB

    A830KernelService(MmioOps &mmio,
                      PlatformOps &plat,
                      PtArena &ptArena,
                      HostMemOps &hostMem,
                      uint32_t smmuCb0Off = 0x20000u,
                      uint32_t dpuCtlOff = 0x15000u)
        : smmuHw_(mmio, smmuCb0Off),
          gpuHw_(mmio, plat),
          dpuHw_(mmio, dpuCtlOff),
          dispatcher_(gpuHw_),
          ptArena_(ptArena),
          hostMem_(hostMem),
          ttbr1_(ptArena, smmu::TableDomain::Ttbr1Kernel, 0u) {}

    // Cold initialization: setup global TTBR1, release halts, enable LLCC SCID 9 + 11.
    ServiceStatus initHardware(uint32_t bootDpuSrcFormat = 0x000236FFu,
                               uint32_t bootDpuOpMode0 = 0u,
                               uint32_t bootDpuOpMode1 = 0u) {
        bootDpuSrcFormat_ = bootDpuSrcFormat;
        bootDpuOpMode0_   = bootDpuOpMode0;
        bootDpuOpMode1_   = bootDpuOpMode1;

        if (!ttbr1_.initRoot()) {
            return ServiceStatus::NoMemory;
        }
        if (!gpuHw_.configureCoreHaltsAndLlcc()) {
            return ServiceStatus::HardwareError;
        }
        initialized_ = true;
        return ServiceStatus::Ok;
    }

    // ---------------------------------------------------------------------
    // Selector 1: A830_METHOD_QUERY_CAPS
    // ---------------------------------------------------------------------
    ServiceStatus queryCaps(A830QueryCapsReply *out) const {
        if (!out) return ServiceStatus::InvalidArg;
        *out = A830QueryCapsReply{};
        out->abi_version    = A830_ABI_VERSION;
        out->chip_id        = A830_CHIP_ID_A830V2;
        out->gmem_bytes     = A830_GMEM_BYTES;
        out->ccu_count      = A830_CCU_COUNT;
        out->llcc_gpu_scid  = A830_LLCC_GPU_SCID;
        out->ubwc_version   = A830_UBWC_VERSION;
        out->cap_flags      = A830_CAP_SPLIT_TTBR1 |
                              A830_CAP_HUGE_2M_PAGES |
                              A830_CAP_LLCC_OUTER_WB |
                              A830_CAP_UBWC5_SCANOUT |
                              A830_CAP_HWSCHED_PREEMPT |
                              A830_CAP_HW_TIMESTAMPS_MAP;
        out->ring_slots     = A830_SUBMIT_RING_SLOTS;
        out->ttbr0_va_start = smmu::kTtbr0VaStart;
        out->ttbr0_va_end   = smmu::kTtbr0VaEnd;
        out->max_bo_bytes   = kMaxBoBytes;
        return ServiceStatus::Ok;
    }

    // ---------------------------------------------------------------------
    // Selector 2: A830_METHOD_CREATE_CONTEXT
    // ---------------------------------------------------------------------
    ServiceStatus createContext(int32_t pid,
                                const A830CreateContextReq &req,
                                A830CreateContextReply *out) {
        if (!initialized_ || !out) return ServiceStatus::InvalidArg;
        if (req.ring_slots != 0u && req.ring_slots != A830_SUBMIT_RING_SLOTS) {
            return ServiceStatus::InvalidArg;
        }
        const bool isComp = (req.flags & A830_CTX_PRIO_COMPOSITOR) != 0u;
        uint32_t slot = kMaxContexts;
        if (isComp) {
            if (!ctxs_[0].inUse) slot = 0u;
        } else {
            for (uint32_t i = 1u; i < kMaxContexts; ++i) {
                if (!ctxs_[i].inUse) {
                    slot = i;
                    break;
                }
            }
        }
        if (slot >= kMaxContexts) return ServiceStatus::NoSpace;

        const uint16_t asid = asidAlloc_.alloc();
        if (asid == 0u) return ServiceStatus::NoSpace;

        ContextRecord &ctx = ctxs_[slot];
        ctx.reset(ptArena_, asid);
        if (!ctx.ttbr0->initRoot()) {
            asidAlloc_.free(asid);
            ctx.clearTable();
            return ServiceStatus::NoMemory;
        }
        if (!hostMem_.allocContextShared(slot, &ctx.shared)) {
            asidAlloc_.free(asid);
            ctx.clearTable();
            return ServiceStatus::NoMemory;
        }
        a830_ring_init(ctx.shared.submitRing);

        // Enable CB0 Split-TTBR0/TTBR1 on first context bring-up
        if (!smmuCb0Enabled_) {
            if (!smmuHw_.enableCb0SplitTtbr(ctx.ttbr0->rootPhys(), asid, ttbr1_.rootPhys())) {
                hostMem_.freeContextShared(slot, &ctx.shared);
                asidAlloc_.free(asid);
                ctx.clearTable();
                return ServiceStatus::HardwareError;
            }
            smmuCb0Enabled_ = true;
        }

        typename dispatch::A830Dispatcher<hw::Sm8750GpuHw<MmioOps, PlatformOps>>::ContextBinding b{};
        b.slot           = slot;
        b.pid            = pid;
        b.isCompositor   = isComp;
        b.asid           = asid;
        b.ttbr0RootPa    = ctx.ttbr0->rootPhys();
        b.vaStart        = smmu::kTtbr0VaStart;
        b.vaEnd          = smmu::kTtbr0VaEnd;
        b.submitRing     = ctx.shared.submitRing;
        b.hwTimestamps   = ctx.shared.hwTimestamps;
        b.statPage       = ctx.shared.statPage;
        b.hwQueueWords   = ctx.shared.hwQueueWords;
        b.hwQueueGmuAddr = ctx.shared.hwQueueGmuAddr;

        if (!dispatcher_.attachSlot(b)) {
            hostMem_.freeContextShared(slot, &ctx.shared);
            asidAlloc_.free(asid);
            ctx.clearTable();
            return ServiceStatus::PermissionDenied;
        }

        ctx.inUse        = true;
        ctx.slot         = slot;
        ctx.pid          = pid;
        ctx.asid         = asid;
        ctx.handle       = nextCtxHandle_++;
        ctx.isCompositor = isComp;
        if (ctx.shared.statPage) {
            __atomic_store_n(&ctx.shared.statPage->layout_epoch, layoutEpoch_, __ATOMIC_RELEASE);
        }

        *out = A830CreateContextReply{};
        out->ctx_handle        = ctx.handle;
        out->hw_ctx_id         = slot + 1u;
        out->asid              = asid;
        out->ring_slots        = A830_SUBMIT_RING_SLOTS;
        out->submit_ring_token = ctx.shared.submitRingToken;
        out->hw_ts_token       = ctx.shared.hwTsToken;
        out->stat_page_token   = ctx.shared.statPageToken;
        return ServiceStatus::Ok;
    }

    // ---------------------------------------------------------------------
    // Selector 3: A830_METHOD_DESTROY_CONTEXT
    // ---------------------------------------------------------------------
    ServiceStatus destroyContext(const A830DestroyContextReq &req) {
        ContextRecord *ctx = findCtx(req.ctx_handle);
        if (!ctx) return ServiceStatus::NotFound;

        dispatcher_.detachSlot(ctx->slot);

        // Unmap all live BOs and flush TLB before releasing ASID & physical backing
        for (uint32_t i = 0; i < kMaxBosPerCtx; ++i) {
            BoRecord &bo = ctx->bos[i];
            if (!bo.inUse) continue;
            scanoutSidecar_.unbindByBo(bo.handle);
            const bool touched2M = ctx->ttbr0->unmapRange(bo.gpuIova, bo.bytes);
            if (tlbBatch_.shouldFlushBeforePush(ctx->asid, bo.gpuIova, bo.bytes)) {
                flushDeferredTlb();
            }
            (void)tlbBatch_.push(ctx->asid, bo.gpuIova, bo.bytes, touched2M,
                                 DeferredFree{ bo.imported ? 0ULL : bo.physAddr, bo.bytes });
            (void)ctx->vaAlloc.free(bo.gpuIova, bo.bytes);
            bo = BoRecord{};
        }
        flushDeferredTlb();

        hostMem_.freeContextShared(ctx->slot, &ctx->shared);
        asidAlloc_.free(ctx->asid);
        ctx->clearTable();
        ctx->inUse = false;
        return ServiceStatus::Ok;
    }

    // ---------------------------------------------------------------------
    // Selector 4: A830_METHOD_BO_ALLOC
    // ---------------------------------------------------------------------
    ServiceStatus boAlloc(const A830BoAllocReq &req, A830BoAllocReply *out) {
        if (!out || req.bytes == 0ULL || req.bytes > kMaxBoBytes) {
            return ServiceStatus::InvalidArg;
        }
        ContextRecord *ctx = findCtx(req.ctx_handle);
        if (!ctx) return ServiceStatus::NotFound;

        BoRecord *slot = ctx->allocBoSlot();
        if (!slot) return ServiceStatus::NoSpace;

        const uint64_t bytes = (req.bytes + smmu::kPageMask) & ~smmu::kPageMask;
        const bool allow2M   = ((req.flags & A830_BO_ALLOW_2M) != 0u) && (bytes >= smmu::kBlock2MSize);
        const bool isIb1     = (req.flags & A830_BO_IB1) != 0u;
        uint64_t align       = req.alignment;
        if (align == 0ULL) {
            align = allow2M ? smmu::kBlock2MSize : smmu::kPageSize;
        }

        uint64_t va = 0ULL;
        if (!ctx->vaAlloc.alloc(bytes, align, isIb1, &va)) {
            return ServiceStatus::NoSpace;
        }

        // If this VA overlaps a pending deferred TLB invalidation in the same ASID, flush first!
        if (tlbBatch_.overlaps(ctx->asid, va, bytes)) {
            flushDeferredTlb();
        }

        PhysRun run{};
        uint32_t cpuToken = 0u;
        if (!hostMem_.allocBoBacking(bytes, allow2M, &run, &cpuToken)) {
            (void)ctx->vaAlloc.free(va, bytes);
            return ServiceStatus::NoMemory;
        }

        SingleRunProvider segs{ run.physAddr, bytes };
        smmu::PteSpec spec{};
        spec.attr           = smmu::MemAttr::LlccOuterWb; // Default MAIR idx3 0xF4 (LLCC SCID 9!)
        spec.share          = smmu::Shareability::OuterShareable;
        spec.userAccessible = true;
        spec.readOnly       = (req.flags & A830_BO_READ_ONLY) != 0u;
        spec.executable     = (req.flags & A830_BO_NO_EXEC) == 0u;
        spec.nonGlobal      = true;

        smmu::MapStats mstats{};
        if (!ctx->ttbr0->mapRange(va, bytes, segs, spec, allow2M, &mstats)) {
            hostMem_.freeBoBacking(run.physAddr, bytes);
            (void)ctx->vaAlloc.free(va, bytes);
            return ServiceStatus::NoMemory;
        }

        slot->inUse       = true;
        slot->imported    = false;
        slot->handle      = nextBoHandle_++;
        slot->gpuIova     = va;
        slot->physAddr    = run.physAddr;
        slot->bytes       = bytes;
        slot->dpuIova     = 0u;
        slot->usedHuge2M  = (mstats.l2BlocksMapped > 0ULL);

        *out = A830BoAllocReply{};
        out->bo_handle     = slot->handle;
        out->gpu_iova      = va;
        out->actual_bytes  = bytes;
        out->cpu_map_token = (req.flags & A830_BO_CPU_MAP) ? cpuToken : 0u;
        out->mapping_flags = slot->usedHuge2M ? 1u : 0u;
        return ServiceStatus::Ok;
    }

    // ---------------------------------------------------------------------
    // Selector 5: A830_METHOD_BO_FREE
    // ---------------------------------------------------------------------
    ServiceStatus boFree(const A830BoFreeReq &req) {
        ContextRecord *ctx = findCtx(req.ctx_handle);
        if (!ctx) return ServiceStatus::NotFound;

        BoRecord *bo = ctx->findBo(req.bo_handle);
        if (!bo) return ServiceStatus::NotFound;

        scanoutSidecar_.unbindByBo(bo->handle);
        const bool touched2M = ctx->ttbr0->unmapRange(bo->gpuIova, bo->bytes);
        if (tlbBatch_.shouldFlushBeforePush(ctx->asid, bo->gpuIova, bo->bytes)) {
            flushDeferredTlb();
        }
        (void)tlbBatch_.push(ctx->asid, bo->gpuIova, bo->bytes, touched2M || bo->usedHuge2M,
                             DeferredFree{ bo->imported ? 0ULL : bo->physAddr, bo->bytes });
        (void)ctx->vaAlloc.free(bo->gpuIova, bo->bytes);
        *bo = BoRecord{};
        return ServiceStatus::Ok;
    }

    // ---------------------------------------------------------------------
    // Selector 6: A830_METHOD_IMPORT_IOSURFACE
    // ---------------------------------------------------------------------
    ServiceStatus importIOSurface(const A830ImportIOSurfaceReq &req, A830ImportIOSurfaceReply *out) {
        if (!out || req.iosurface_id == 0u) return ServiceStatus::InvalidArg;
        ContextRecord *ctx = findCtx(req.ctx_handle);
        if (!ctx) return ServiceStatus::NotFound;

        ImportedSurfaceInfo surf{};
        if (!hostMem_.lookupIOSurface(req.iosurface_id, &surf) || surf.bytes == 0ULL) {
            return ServiceStatus::NotFound;
        }
        BoRecord *slot = ctx->allocBoSlot();
        if (!slot) return ServiceStatus::NoSpace;

        const uint64_t bytes = (surf.bytes + smmu::kPageMask) & ~smmu::kPageMask;
        const bool allow2M   = (bytes >= smmu::kBlock2MSize) && ((surf.physAddr & smmu::kBlock2MMask) == 0ULL);
        uint64_t va = 0ULL;
        if (!ctx->vaAlloc.alloc(bytes, allow2M ? smmu::kBlock2MSize : smmu::kPageSize, false, &va)) {
            return ServiceStatus::NoSpace;
        }
        if (tlbBatch_.overlaps(ctx->asid, va, bytes)) {
            flushDeferredTlb();
        }

        SingleRunProvider segs{ surf.physAddr, bytes };
        smmu::PteSpec spec{};
        spec.attr           = smmu::MemAttr::LlccOuterWb;
        spec.share          = smmu::Shareability::OuterShareable;
        spec.userAccessible = true;
        spec.readOnly       = (req.flags & A830_BO_READ_ONLY) != 0u;
        spec.executable     = false;
        spec.nonGlobal      = true;

        smmu::MapStats mstats{};
        if (!ctx->ttbr0->mapRange(va, bytes, segs, spec, allow2M, &mstats)) {
            (void)ctx->vaAlloc.free(va, bytes);
            return ServiceStatus::NoMemory;
        }

        slot->inUse      = true;
        slot->imported   = true;
        slot->handle     = nextBoHandle_++;
        slot->gpuIova    = va;
        slot->physAddr   = surf.physAddr;
        slot->bytes      = bytes;
        slot->dpuIova    = surf.dpuIova;
        slot->usedHuge2M = (mstats.l2BlocksMapped > 0ULL);

        *out = A830ImportIOSurfaceReply{};
        out->bo_handle       = slot->handle;
        out->gpu_iova        = va;
        out->bytes           = bytes;
        out->width           = surf.width;
        out->height          = surf.height;
        out->row_bytes       = surf.rowBytes;
        out->pixel_format    = surf.pixelFormat;
        out->layout_modifier = A830_SURFACE_LAYOUT_LINEAR;
        const bool isUbwcFmt = (surf.pixelFormat == 0x42475241u /* 'BGRA' */ ||
                                surf.pixelFormat == 0x6C313072u /* 'l10r' */);
        if (isUbwcFmt && surf.width >= 64u && surf.height >= 64u && (surf.rowBytes & 63u) == 0u) {
            const auto fmt = (surf.pixelFormat == 0x6C313072u)
                                 ? pm4::Ubwc5Format::Rgba10A2
                                 : pm4::Ubwc5Format::Bgra8Unorm;
            const auto lay = pm4::computeA830Ubwc5Layout(surf.width, surf.height, fmt);
            if (lay.valid && bytes >= lay.totalBytes) {
                out->layout_modifier |= A830_SURFACE_CAP_UBWC5;
            }
        }
        scanout::Ubwc5SidecarEntry se{};
        if (scanoutSidecar_.lookupAnyCopy(req.iosurface_id, &se)) {
            const uint32_t kind = se.activeUbwc5 ? A830_SURFACE_LAYOUT_UBWC5
                                                 : A830_SURFACE_LAYOUT_UBWC5_DEFER;
            out->layout_modifier   = (out->layout_modifier & ~A830_SURFACE_LAYOUT_MASK) | kind;
            out->ubwc_pixel_offset = se.geom.pixelOffset;
            out->ubwc_pixel_stride = se.geom.pixelStride;
            out->ubwc_meta_stride  = se.geom.metaStride;
        }
        return ServiceStatus::Ok;
    }

    // ---------------------------------------------------------------------
    // Selector 7: A830_METHOD_BIND_SCANOUT_UBWC5
    // ---------------------------------------------------------------------
    ServiceStatus bindScanoutUbwc5(const A830BindScanoutUbwc5Req &req) {
        ContextRecord *ctx = findCtx(req.ctx_handle);
        if (!ctx) return ServiceStatus::NotFound;
        if (req.width == 0u && req.height == 0u) {
            if (scanoutSidecar_.unbindBySurface(req.iosurface_id)) {
                bumpLayoutEpoch_();
            }
            return ServiceStatus::Ok;
        }
        const BoRecord *bo = ctx->findBo(req.bo_handle);
        if (!bo) return ServiceStatus::NotFound;

        const bool deferActive = (req.format & A830_BIND_UBWC5_DEFER_ACTIVE) != 0u;
        A830BindScanoutUbwc5Req cleanReq = req;
        cleanReq.format &= 0xFFFFu;
        const auto err = scanoutSidecar_.bind(
            cleanReq, bo->bytes, bo->dpuIova,
            bootDpuSrcFormat_, bootDpuOpMode0_, bootDpuOpMode1_, !deferActive);
        if (err == scanout::ValidateError::Ok) {
            bumpLayoutEpoch_();
        }
        return (err == scanout::ValidateError::Ok) ? ServiceStatus::Ok : ServiceStatus::InvalidArg;
    }

    // Simulate / execute a layout transition (e.g. CPU lock decompress -> LINEAR)
    bool setSurfaceUbwc5Active(uint32_t iosurfaceId, bool active) {
        if (scanoutSidecar_.setSurfaceUbwc5Active(iosurfaceId, active)) {
            bumpLayoutEpoch_();
            return true;
        }
        return false;
    }

    uint32_t layoutEpoch() const { return layoutEpoch_; }

    // ---------------------------------------------------------------------
    // Selector 8: A830_METHOD_RING_DOORBELL (Cold wake only)
    // ---------------------------------------------------------------------
    ServiceStatus ringDoorbell(const A830DoorbellReq &req, uint64_t nowNs) {
        ContextRecord *ctx = findCtx(req.ctx_handle);
        if (!ctx) return ServiceStatus::NotFound;
        dispatcher_.wakeFromDoorbell(nowNs);
        return ServiceStatus::Ok;
    }

    // ---------------------------------------------------------------------
    // Display Flip Hook & Background Feeder Step
    // ---------------------------------------------------------------------
    bool flipSurfaceIfUbwc5(uint32_t iosurfaceId) {
        const auto *entry = scanoutSidecar_.lookup(iosurfaceId);
        if (!entry || !entry->k90Plan.valid) {
            return false;
        }
        return dpuHw_.programDualPipeFlip(entry->k90Plan);
    }

    dispatch::DrainResult drainOnce(uint64_t nowNs) {
        return dispatcher_.drainOnce(nowNs);
    }

    dispatch::RecoveryResult recoverAndReplay(uint64_t nowNs) {
        return dispatcher_.recoverAndReplay(nowNs);
    }

    void flushDeferredTlb() {
        (void)smmuHw_.flushTlbBatch(tlbBatch_, [&](DeferredFree df) {
            if (df.physAddr != 0ULL && df.bytes != 0ULL) {
                hostMem_.freeBoBacking(df.physAddr, df.bytes);
            }
        });
    }

    const hw::Sm8750GpuHw<MmioOps, PlatformOps> &gpuHw() const { return gpuHw_; }
    const scanout::ScanoutUbwc5SidecarTable &scanoutSidecar() const { return scanoutSidecar_; }

private:
    struct SingleRunProvider {
        uint64_t basePa;
        uint64_t totalBytes;
        bool nextSegment(uint64_t off, uint64_t *outPa, uint64_t *outLen) const {
            if (off >= totalBytes) return false;
            *outPa  = basePa + off;
            *outLen = totalBytes - off;
            return true;
        }
    };

    struct DeferredFree {
        uint64_t physAddr = 0ULL;
        uint64_t bytes    = 0ULL;
    };

    struct BoRecord {
        bool     inUse      = false;
        bool     imported   = false;
        bool     usedHuge2M = false;
        uint64_t handle     = 0ULL;
        uint64_t gpuIova    = 0ULL;
        uint64_t physAddr   = 0ULL;
        uint64_t bytes      = 0ULL;
        uint32_t dpuIova    = 0u;
    };

    struct ContextRecord {
        bool                     inUse        = false;
        bool                     isCompositor = false;
        uint32_t                 slot         = 0u;
        uint32_t                 handle       = 0u;
        int32_t                  pid          = 0;
        uint16_t                 asid         = 0u;
        SharedContextMem         shared{};
        smmu::ProcessVaAllocator vaAlloc{};
        BoRecord                 bos[kMaxBosPerCtx]{};
        alignas(smmu::Stage1Table<PtArena>) uint8_t tableBuf[sizeof(smmu::Stage1Table<PtArena>)]{};
        smmu::Stage1Table<PtArena> *ttbr0     = nullptr;

        ~ContextRecord() { clearTable(); }

        void reset(PtArena &arena, uint16_t newAsid) {
            clearTable();
            ttbr0 = new (tableBuf) smmu::Stage1Table<PtArena>(arena, smmu::TableDomain::Ttbr0User, newAsid);
            vaAlloc.init(smmu::kTtbr0VaStart, smmu::kTtbr0VaEnd);
            for (uint32_t i = 0; i < kMaxBosPerCtx; ++i) bos[i] = BoRecord{};
        }

        void clearTable() {
            if (ttbr0) {
                ttbr0->~Stage1Table<PtArena>();
                ttbr0 = nullptr;
            }
        }

        BoRecord *allocBoSlot() {
            for (uint32_t i = 0; i < kMaxBosPerCtx; ++i) {
                if (!bos[i].inUse) return &bos[i];
            }
            return nullptr;
        }

        BoRecord *findBo(uint64_t h) {
            for (uint32_t i = 0; i < kMaxBosPerCtx; ++i) {
                if (bos[i].inUse && bos[i].handle == h) return &bos[i];
            }
            return nullptr;
        }
    };

    void bumpLayoutEpoch_() {
        const uint32_t next = ++layoutEpoch_;
        for (uint32_t i = 0; i < kMaxContexts; ++i) {
            if (ctxs_[i].inUse && ctxs_[i].shared.statPage) {
                __atomic_store_n(&ctxs_[i].shared.statPage->layout_epoch, next, __ATOMIC_RELEASE);
            }
        }
    }

    ContextRecord *findCtx(uint32_t handle) {
        if (handle == 0u) return nullptr;
        for (uint32_t i = 0; i < kMaxContexts; ++i) {
            if (ctxs_[i].inUse && ctxs_[i].handle == handle) return &ctxs_[i];
        }
        return nullptr;
    }

    hw::Sm8750SmmuHw<MmioOps>                            smmuHw_;
    hw::Sm8750GpuHw<MmioOps, PlatformOps>                gpuHw_;
    hw::Sm8750DpuUbwc5Hw<MmioOps>                        dpuHw_;
    dispatch::A830Dispatcher<hw::Sm8750GpuHw<MmioOps, PlatformOps>> dispatcher_;
    PtArena                                             &ptArena_;
    HostMemOps                                          &hostMem_;
    smmu::Stage1Table<PtArena>                           ttbr1_;
    smmu::AsidAllocator                                  asidAlloc_{};
    smmu::TlbBatchQueue<DeferredFree>                    tlbBatch_{};
    scanout::ScanoutUbwc5SidecarTable                    scanoutSidecar_{};
    ContextRecord                                        ctxs_[kMaxContexts]{};

    bool     initialized_      = false;
    bool     smmuCb0Enabled_   = false;
    uint32_t bootDpuSrcFormat_ = 0x000236FFu;
    uint32_t bootDpuOpMode0_   = 0u;
    uint32_t bootDpuOpMode1_   = 0u;
    uint32_t nextCtxHandle_    = 1u;
    uint64_t nextBoHandle_     = 1ULL;
    uint32_t layoutEpoch_      = 1u;
};

} // namespace a830::xnu
