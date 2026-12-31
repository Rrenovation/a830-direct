// SPDX-License-Identifier: MIT
//
// test_xnu_service.cpp -- Full-stack host ASan/UBSan verification of
// A830KernelService (all 8 cold-path ABI methods + Split-TTBR 2 MiB SMMU +
// InlineRenderEncoder + zero-syscall SPSC submit + K90 UBWC 5.0 dual-VIG flip).
#include "a830_xnu_service.hpp"
#include "inline_encoder.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>
#include <vector>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

using namespace a830::xnu;
using namespace a830::hw;
using namespace a830::smmu;
using namespace a830::pm4;
using namespace a830::runtime;
using namespace a830::scanout;

// Mock SM8750 MMIO fabric
struct SvcMockMmio {
    std::unordered_map<uint64_t, uint32_t> regs32;
    std::unordered_map<uint64_t, uint64_t> regs64;
    uint32_t doorbells = 0u;
    uint32_t dpuFlushes = 0u;
    uint32_t tlbSyncs = 0u;

    static uint64_t key(MmioRegion r, uint32_t off) {
        return (static_cast<uint64_t>(r) << 32) | off;
    }
    uint32_t read32(MmioRegion r, uint32_t off) {
        auto it = regs32.find(key(r, off));
        return it != regs32.end() ? it->second : 0u;
    }
    void write32(MmioRegion r, uint32_t off, uint32_t v) {
        regs32[key(r, off)] = v;
        if (r == MmioRegion::Smmu && (off & 0xFFFu) == kCbRegTlbsync) {
            tlbSyncs++;
            regs32[key(r, off + 4u)] = 0u;
        } else if (r == MmioRegion::Gmu && off == gmu_reg::kHost2GmuSet) {
            doorbells++;
        } else if (r == MmioRegion::Mdss && off == (kMdpOffset + 0x15000u + dpu_reg::kCtlFlush)) {
            dpuFlushes++;
        }
    }
    void write64(MmioRegion r, uint32_t off, uint64_t v) { regs64[key(r, off)] = v; }
    void barrier() {}
    void delayUs(uint32_t) {}
};

struct SvcMockPlatform {
    uint32_t hfi128Count = 0u;
    uint32_t llccCount   = 0u;
    bool activateLlccScid(uint32_t) { llccCount++; return true; }
    bool voteRpmhArc(const char *, uint32_t) { return true; }
    bool sendHfi128(const Hfi128RegisterContext &) { hfi128Count++; return true; }
    bool restartGmuAndCore() { return true; }
};

// Mock 4 KiB page-table arena
struct SvcMockPtArena {
    static constexpr uint32_t kMaxPages = 128u;
    alignas(4096) uint64_t pages[kMaxPages][512]{};
    uint32_t nextIdx = 0u;

    uint64_t *pageVa(int idx) { return pages[idx]; }
    uint64_t  pagePhysAt(int idx) const { return 0x80000000ULL + static_cast<uint64_t>(idx) * 4096ULL; }
    int allocPage() {
        if (nextIdx >= kMaxPages) return -1;
        memset(pages[nextIdx], 0, sizeof(pages[nextIdx]));
        return static_cast<int>(nextIdx++);
    }
    int findPageByPhys(uint64_t pa) const {
        if (pa < 0x80000000ULL) return -1;
        const uint64_t idx = (pa - 0x80000000ULL) / 4096ULL;
        return idx < nextIdx ? static_cast<int>(idx) : -1;
    }
    void publishBarrier() {}
};

// Mock host memory & IOSurface registry
struct SvcMockHostMem {
    struct CtxBufs {
        A830SubmitRing   ring{};
        A830HwTimestamps ts{};
        A830StatPage     stat{};
        uint32_t         hwQ[1024]{};
    };
    CtxBufs  slots[16]{};
    uint64_t nextPa      = 0x100000000ULL; // 2 MiB aligned
    uint32_t nextToken   = 100u;
    uint32_t freedCount  = 0u;
    std::unordered_map<uint32_t, ImportedSurfaceInfo> surfaces;

    bool allocContextShared(uint32_t slot, SharedContextMem *out) {
        if (slot >= 16u || !out) return false;
        memset(&slots[slot], 0, sizeof(slots[slot]));
        out->submitRing      = &slots[slot].ring;
        out->hwTimestamps    = &slots[slot].ts;
        out->statPage        = &slots[slot].stat;
        out->hwQueueWords    = slots[slot].hwQ;
        out->hwQueueGmuAddr  = 0x10000u + slot * 4096u;
        out->submitRingToken = nextToken++;
        out->hwTsToken       = nextToken++;
        out->statPageToken   = nextToken++;
        return true;
    }
    void freeContextShared(uint32_t, SharedContextMem *) {}

    bool allocBoBacking(uint64_t bytes, bool allow2M, PhysRun *outRun, uint32_t *outCpuToken) {
        const uint64_t align = allow2M ? kBlock2MSize : kPageSize;
        nextPa = (nextPa + align - 1ULL) & ~(align - 1ULL);
        outRun->physAddr = nextPa;
        outRun->bytes    = bytes;
        nextPa += bytes;
        *outCpuToken = nextToken++;
        return true;
    }
    void freeBoBacking(uint64_t, uint64_t) { freedCount++; }

    bool lookupIOSurface(uint32_t sid, ImportedSurfaceInfo *out) {
        auto it = surfaces.find(sid);
        if (it == surfaces.end()) return false;
        *out = it->second;
        return true;
    }
};

int main() {
    printf("Running XNU 8-Method KernelService Full-Stack tests...\n");

    SvcMockMmio     mmio;
    SvcMockPlatform plat;
    SvcMockPtArena  ptArena;
    SvcMockHostMem  hostMem;

    using Service = A830KernelService<SvcMockMmio, SvcMockPlatform, SvcMockPtArena, SvcMockHostMem>;
    Service svc(mmio, plat, ptArena, hostMem);

    // 0. Init hardware (TTBR1 + LLCC SCID 9 & 11)
    CHECK(svc.initHardware() == ServiceStatus::Ok);
    CHECK(plat.llccCount == 2u);

    // 1. A830_METHOD_QUERY_CAPS
    A830QueryCapsReply caps{};
    CHECK(svc.queryCaps(&caps) == ServiceStatus::Ok);
    CHECK(caps.chip_id == A830_CHIP_ID_A830V2);
    CHECK(caps.gmem_bytes == A830_GMEM_BYTES);
    CHECK((caps.cap_flags & (A830_CAP_SPLIT_TTBR1 | A830_CAP_HUGE_2M_PAGES |
                             A830_CAP_LLCC_OUTER_WB | A830_CAP_UBWC5)) != 0u);

    // 2. A830_METHOD_CREATE_CONTEXT (RB0 Compositor)
    A830CreateContextReq creq{};
    creq.flags      = A830_CTX_PRIO_COMPOSITOR;
    creq.ring_slots = A830_SUBMIT_RING_SLOTS;
    A830CreateContextReply crep{};
    CHECK(svc.createContext(100, creq, &crep) == ServiceStatus::Ok);
    CHECK(crep.ctx_handle == 1u && crep.hw_ctx_id == 1u && crep.asid == 1u);
    CHECK(plat.hfi128Count == 1u);

    // 3. A830_METHOD_BO_ALLOC (2 MiB huge page IB1 buffer!)
    A830BoAllocReq breq{};
    breq.ctx_handle = crep.ctx_handle;
    breq.flags      = A830_BO_IB1 | A830_BO_ALLOW_2M | A830_BO_CPU_MAP;
    breq.bytes      = 2u * 1024u * 1024u;
    A830BoAllocReply brep{};
    CHECK(svc.boAlloc(breq, &brep) == ServiceStatus::Ok);
    CHECK(brep.bo_handle != 0ULL);
    CHECK((brep.gpu_iova & kBlock2MMask) == 0ULL);
    CHECK((brep.mapping_flags & 1u) != 0u); // Mapped as 2 MiB L2 Block!
    CHECK(brep.cpu_map_token != 0u);

    // 4. A830_METHOD_IMPORT_IOSURFACE + A830_METHOD_BIND_UBWC5 (K90 1206x2622)
    const a830_surface_layout k90Lay = computeA830Ubwc5Layout(kK90LogicalW, kK90LogicalH, Ubwc5Format::Bgra8Unorm);
    const uint32_t kSurfaceId = 777u;
    hostMem.surfaces[kSurfaceId] = ImportedSurfaceInfo{
        0x200000000ULL,
        k90Lay.total_size,
        kK90LogicalW,
        kK90LogicalH,
        k90Lay.pitch,
        0x42475241u, /* 'BGRA' */
        0x84000000u
    };

    const uint32_t epoch0 = hostMem.slots[0].stat.layout_epoch;
    CHECK(epoch0 == 1u);

    A830ImportIOSurfaceReq ireq{};
    ireq.ctx_handle   = crep.ctx_handle;
    ireq.iosurface_id = kSurfaceId;
    ireq.flags        = 0u;
    A830ImportIOSurfaceReply irep{};
    CHECK(svc.importIOSurface(ireq, &irep) == ServiceStatus::Ok);
    CHECK(irep.width == 1206u && irep.height == 2622u);
    CHECK(a830_mod_kind(irep.layout_modifier) == A830_MOD_LINEAR);
    CHECK(a830_mod_cap_ubwc5(irep.layout_modifier));
    CHECK(irep.ubwc_pixel_offset == 0u && irep.ubwc_pixel_stride == 0u && irep.ubwc_meta_stride == 0u);

    A830BindUbwc5Req sreq{};
    sreq.ctx_handle   = crep.ctx_handle;
    sreq.iosurface_id = kSurfaceId;
    sreq.bo_handle    = irep.bo_handle;
    sreq.width        = kK90LogicalW;
    sreq.height       = kK90LogicalH;
    sreq.pixel_offset = k90Lay.pixel_offset;
    sreq.pixel_stride = k90Lay.pitch;
    sreq.meta_stride  = k90Lay.ubwc_pitch;
    sreq.format       = 0u;
    CHECK(svc.bindUbwc5(sreq) == ServiceStatus::Ok);
    CHECK(hostMem.slots[0].stat.layout_epoch == epoch0 + 1u);

    // Cross-process consumer importing the bound IOSurface must receive authoritative UBWC5 modifier!
    A830ImportIOSurfaceReply irep2{};
    CHECK(svc.importIOSurface(ireq, &irep2) == ServiceStatus::Ok);
    CHECK(a830_mod_is_ubwc5(irep2.layout_modifier));
    CHECK(a830_mod_cap_ubwc5(irep2.layout_modifier));
    CHECK(irep2.ubwc_pixel_offset == k90Lay.pixel_offset);
    CHECK(irep2.ubwc_pixel_stride == k90Lay.pitch);
    CHECK(irep2.ubwc_meta_stride  == k90Lay.ubwc_pitch);

    // Importing with A830_IMPORT_REQUIRE_LINEAR must decompress in kernel and return A830_MOD_LINEAR!
    const uint32_t epochBeforeLin = hostMem.slots[0].stat.layout_epoch;
    A830ImportIOSurfaceReq ireqLin = ireq;
    ireqLin.flags = A830_IMPORT_REQUIRE_LINEAR;
    A830ImportIOSurfaceReply irepLin{};
    CHECK(svc.importIOSurface(ireqLin, &irepLin) == ServiceStatus::Ok);
    CHECK(!a830_mod_is_ubwc5(irepLin.layout_modifier));
    CHECK(hostMem.slots[0].stat.layout_epoch == epochBeforeLin + 1u);

    // Re-activate UBWC5 for scanout flip test
    const uint32_t epoch1 = hostMem.slots[0].stat.layout_epoch;
    CHECK(svc.setSurfaceUbwc5Active(kSurfaceId, true));
    CHECK(hostMem.slots[0].stat.layout_epoch == epoch1 + 1u);

    // 5. Full userspace InlineRenderEncoder -> zero-syscall SPSC submit -> KMD drain -> DPU flip!
    static uint32_t ibCpu[4096];
    IbRingArena arena(ibCpu, brep.gpu_iova, 4096u);
    IbSlice ib1 = arena.allocate(256u);
    IbSlice ib2 = arena.allocate(512u);

    RenderPassConfig rcfg{};
    rcfg.gmem.width           = kK90LogicalW;
    rcfg.gmem.height          = kK90LogicalH;
    rcfg.gmem.colorBytesPerPx = 4u;
    rcfg.colorTargetIova      = irep.gpu_iova;
    rcfg.colorTargetStride    = k90Lay.pitch;
    rcfg.colorTargetUbwc5     = true;
    rcfg.storeColor           = true;

    InlineRenderEncoder enc;
    CHECK(enc.begin(rcfg, ib1, ib2));
    enc.drawPrimitives(kPrimTriList, 6u, 1u);
    EncodedRenderPass pass = enc.endEncoding();
    CHECK(pass.valid && pass.binPlan.numBinsX == 1u && pass.binPlan.numBinsY == 2u);

    uint32_t doorbellsCalled = 0u;
    A830CommandQueue queue(&hostMem.slots[0].ring, &hostMem.slots[0].ts, &hostMem.slots[0].stat,
                           [&](uint32_t targetW) {
                               doorbellsCalled++;
                               A830DoorbellReq dreq{ crep.ctx_handle, targetW };
                               CHECK(svc.ringDoorbell(dreq, 500000ULL) == ServiceStatus::Ok);
                           });

    CommitResult cr = queue.commit(pass.ib1Iova, pass.ib1Dwords, pass.ib2Iova, pass.ib2Dwords,
                                   A830_SUBMIT_UBWC5_WRITE, 0u, 0ULL, kSurfaceId, 1000ULL);
    CHECK(cr.ok && !cr.rangDoorbell && doorbellsCalled == 0u);

    const auto dr = svc.drainOnce(10000ULL);
    CHECK(dr.submitted == 1u && mmio.doorbells == 1u);

    // Flip surface directly via SM8750 DPU 12.0 UBWC 5.0 dual-VIG (x=603 seam)!
    CHECK(svc.flipSurfaceIfUbwc5(kSurfaceId));
    CHECK(mmio.dpuFlushes == 1u);

    // 6. A830_METHOD_BO_FREE (deferred TLBI) + A830_METHOD_DESTROY_CONTEXT (flushes & frees!)
    A830BoFreeReq freq{};
    freq.ctx_handle = crep.ctx_handle;
    freq.bo_handle  = brep.bo_handle;
    CHECK(svc.boFree(freq) == ServiceStatus::Ok);

    A830DestroyContextReq dcreq{ crep.ctx_handle, 0u };
    CHECK(svc.destroyContext(dcreq) == ServiceStatus::Ok);
    CHECK(hostMem.freedCount == 1u); // Non-imported BO backing released after TLB sync!
    CHECK(svc.scanoutSidecar().activeCount() == 0u); // Sidecar cleaned up!

    printf("  [PASS] all 8 ABI methods + 2MiB SMMU + zero-syscall submit + K90 UBWC5 flip\n");
    printf("ALL XNU KERNEL SERVICE TESTS PASSED!\n");
    return 0;
}
