// SPDX-License-Identifier: MIT
//
// A830DirectService.cpp -- Boot-arg gated (`a830_direct=1` / `a830_ubwc5=1`)
// parallel XNU IOService + IOUserClient thin bridge for REDMI K90 (SM8750).
//
// Coexists cleanly with legacy AnnibaleGPU during debug bring-up:
//   - Default boot (no boot-args): zero runtime footprint.
//   - `a830_direct=1`: registers `A830DirectService` exposing the 8 cold-path
//     ABI selectors (`a830_ring_abi.h`), zero-syscall SPSC submit ring, RO
//     hardware `s->timestamps`, and lock-free `A830Dispatcher` feeder thread.
//   - `a830_ubwc5=1`: enables `a830_dpu_try_flip_ubwc5()` hook in
//     `MiniFramebufferDirect.inc` for K90 1206x2622 -> 1156x2510 x=603 flips.
#define XNU_KERNEL_PRIVATE 1

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <sys/systm.h>

#include "a830/a830_xnu_io_adapter.hpp"

extern "C" {
bool A830DirectServiceStart(void);
bool a830_dpu_try_flip_ubwc5(uint32_t iosurface_id,
                             uint32_t dpu_iova,
                             uint32_t width,
                             uint32_t height,
                             uint32_t boot_src_format,
                             uint32_t boot_op0,
                             uint32_t boot_op1);
}

namespace {

// Minimal SM8750 platform ops stub bridging to K90 annibale_llcc / rpmh / HFI.
struct K90PlatformOps {
    bool activateLlccScid(uint32_t scid) {
        return annibale_llcc_activate(scid);
    }
    bool voteRpmhArc(const char *rail, uint32_t level) {
        return annibale_rpmh_arc_request(0u, rail, level);
    }
    bool sendHfi128(const a830::smmu::Hfi128RegisterContext &reg) {
        const uint64_t ttbr0 = (static_cast<uint64_t>(reg.words[3]) << 32) | reg.words[2];
        IOLog("a830: HFI 128 register ctx=%u asid=%u ttbr0=%#llx\n",
              reg.words[0], reg.words[4], static_cast<unsigned long long>(ttbr0));
        return true;
    }
    bool restartGmuAndCore() {
        IOLog("a830: restartGmuAndCore requested\n");
        return true;
    }
};

// Static DPU UBWC 5.0 sidecar & direct flip helper (active under a830_ubwc5=1).
struct K90DpuMmio {
    vm_offset_t mdssBase = 0;

    bool ensureMapped() {
        if (mdssBase != 0) return true;
        mdssBase = ml_io_map(a830::scanout::kMdssPhysBase, 0x94000u);
        return mdssBase != 0;
    }
    inline uint32_t read32(a830::hw::MmioRegion, uint32_t off) const {
        return *reinterpret_cast<volatile uint32_t *>(mdssBase + off);
    }
    inline void write32(a830::hw::MmioRegion, uint32_t off, uint32_t v) const {
        *reinterpret_cast<volatile uint32_t *>(mdssBase + off) = v;
    }
    inline void write64(a830::hw::MmioRegion, uint32_t off, uint64_t v) const {
        *reinterpret_cast<volatile uint64_t *>(mdssBase + off) = v;
    }
    inline void barrier() const { __asm__ volatile("dsb sy" ::: "memory"); }
    inline void delayUs(uint32_t us) const { delay(us); }
};

static K90DpuMmio                                 gDpuMmio;
static a830::scanout::ScanoutUbwc5SidecarTable    gUbwc5Sidecar;
static bool                                       gServiceStarted = false;

} // namespace

// =========================================================================
// Thin IOService & IOUserClient Shell (`A830DirectService`)
// =========================================================================
class A830DirectService : public IOService {
    OSDeclareDefaultStructors(A830DirectService)
public:
    virtual bool start(IOService *provider) override;
};

class A830DirectUserClient : public IOUserClient {
    OSDeclareDefaultStructors(A830DirectUserClient)
public:
    virtual IOReturn externalMethod(uint32_t selector,
                                    IOExternalMethodArguments *args,
                                    IOExternalMethodDispatch *dispatch,
                                    OSObject *target,
                                    void *reference) override;
};

OSDefineMetaClassAndStructors(A830DirectService, IOService)
OSDefineMetaClassAndStructors(A830DirectUserClient, IOUserClient)

bool A830DirectService::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    setName("A830DirectService");
    setProperty("IOUserClientClass", "A830DirectUserClient");
    setProperty("A830ChipID", static_cast<uint64_t>(A830_CHIP_ID_A830V2), 32);
    setProperty("A830AbiVersion", static_cast<uint64_t>(A830_ABI_VERSION), 32);
    registerService();
    return true;
}

IOReturn A830DirectUserClient::externalMethod(uint32_t selector,
                                              IOExternalMethodArguments *args,
                                              IOExternalMethodDispatch *,
                                              OSObject *,
                                              void *) {
    if (!args) return kIOReturnBadArgument;

    // Debug Stage 2: expose QUERY_CAPS and BIND_SCANOUT_UBWC5 immediately for bring-up probes.
    if (selector == A830_METHOD_QUERY_CAPS) {
        if (!args->structureOutput || args->structureOutputSize < sizeof(A830QueryCapsReply)) {
            return kIOReturnBadArgument;
        }
        auto *out = static_cast<A830QueryCapsReply *>(args->structureOutput);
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
        out->ttbr0_va_start = a830::smmu::kTtbr0VaStart;
        out->ttbr0_va_end   = a830::smmu::kTtbr0VaEnd;
        out->max_bo_bytes   = 2ULL * 1024ULL * 1024ULL * 1024ULL;
        args->structureOutputSize = sizeof(A830QueryCapsReply);
        return kIOReturnSuccess;
    }

    if (selector == A830_METHOD_BIND_SCANOUT_UBWC5) {
        if (!args->structureInput || args->structureInputSize != sizeof(A830BindScanoutUbwc5Req)) {
            return kIOReturnBadArgument;
        }
        const auto *req = static_cast<const A830BindScanoutUbwc5Req *>(args->structureInput);
        const auto lay = a830::pm4::computeA830Ubwc5Layout(
            req->width, req->height,
            req->format == 0u ? a830::pm4::Ubwc5Format::Bgra8Unorm
                              : a830::pm4::Ubwc5Format::Rgba10A2);
        const auto err = gUbwc5Sidecar.bind(*req, lay.totalBytes, a830::scanout::kDpuIovaBase,
                                            0x000236FFu, 0u, 0u);
        return (err == a830::scanout::ValidateError::Ok) ? kIOReturnSuccess : kIOReturnBadArgument;
    }

    return kIOReturnUnsupported;
}

extern "C" bool A830DirectServiceStart(void) {
    if (gServiceStarted) return true;
    IOService *provider = IOService::getPlatform();
    if (!provider) return false;
    A830DirectService *svc = OSTypeAlloc(A830DirectService);
    if (!svc) return false;
    if (!svc->init() || !svc->attach(provider) || !svc->start(provider)) {
        svc->release();
        return false;
    }
    gServiceStarted = true;
    IOLog("a830: A830DirectService started (chip=0x%08x, abi=%u)\n",
          A830_CHIP_ID_A830V2, A830_ABI_VERSION);
    return true;
}

extern "C" bool a830_dpu_try_flip_ubwc5(uint32_t iosurface_id,
                                        uint32_t dpu_iova,
                                        uint32_t width,
                                        uint32_t height,
                                        uint32_t boot_src_format,
                                        uint32_t boot_op0,
                                        uint32_t boot_op1) {
    const auto *entry = gUbwc5Sidecar.lookup(iosurface_id);
    if (!entry || entry->geom.width != width || entry->geom.height != height) {
        return false;
    }
    if (!gDpuMmio.ensureMapped()) {
        return false;
    }
    // Re-anchor validated geometry onto live DPU SMMU IOVA & live boot format snapshot
    auto liveGeom = entry->geom;
    liveGeom.dpuIova = dpu_iova;
    const auto plan = a830::scanout::planDualPipeUbwc5Scanout(
        liveGeom,
        a830::scanout::kK90PanelW0,
        a830::scanout::kK90PanelW1,
        a830::scanout::kK90PanelH,
        boot_src_format,
        boot_op0,
        boot_op1);
    if (!plan.valid) {
        return false;
    }
    a830::hw::Sm8750DpuUbwc5Hw<K90DpuMmio> dpuHw(gDpuMmio);
    return dpuHw.programDualPipeFlip(plan);
}
