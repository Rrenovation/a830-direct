// SPDX-License-Identifier: MIT
//
// a830_xnu_io_adapter.hpp -- Thin XNU kernel-only MMIO & IOUserClient
// selector dispatch adapter for SM8750 (REDMI K90 HackiOS).
//
// Keeps 100% of logic inside host-tested `A830KernelService`; this file ONLY
// translates XNU `ml_io_map` / `annibale_llcc_activate` / `annibale_rpmh_arc_request`
// / `externalMethod` calls into `a830::xnu::A830KernelService`.
#pragma once

#include "a830_xnu_service.hpp"

#ifdef XNU_KERNEL_PRIVATE
#include <IOKit/IOReturn.h>
#include <kern/clock.h>
#include <mach/vm_types.h>

extern "C" {
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
bool        annibale_llcc_activate(uint32_t scid);
bool        annibale_rpmh_arc_request(uint32_t client, const char *rail, uint32_t level);
}

namespace a830::xnu {

inline IOReturn toIOReturn(ServiceStatus st) {
    switch (st) {
    case ServiceStatus::Ok:               return kIOReturnSuccess;
    case ServiceStatus::InvalidArg:       return kIOReturnBadArgument;
    case ServiceStatus::NotFound:         return kIOReturnNotFound;
    case ServiceStatus::NoSpace:          return kIOReturnNoSpace;
    case ServiceStatus::NoMemory:         return kIOReturnNoMemory;
    case ServiceStatus::HardwareError:    return kIOReturnIOError;
    case ServiceStatus::Unsupported:      return kIOReturnUnsupported;
    case ServiceStatus::PermissionDenied: return kIOReturnNotPrivileged;
    }
    return kIOReturnError;
}

// Thin ml_io_map MMIO adapter implementing the MmioOps concept for SM8750.
struct XnuSm8750Mmio {
    vm_offset_t base[5]{}; // Indexed by hw::MmioRegion

    bool mapAll(uint64_t rsccPhys, uint32_t rsccSize) {
        base[static_cast<size_t>(hw::MmioRegion::Gpu)]  = ml_io_map(hw::kGpuPhysBase, hw::kGpuPhysSize);
        base[static_cast<size_t>(hw::MmioRegion::Gmu)]  = ml_io_map(hw::kGmuPhysBase, hw::kGmuPhysSize);
        base[static_cast<size_t>(hw::MmioRegion::Rscc)] = ml_io_map(rsccPhys, rsccSize);
        base[static_cast<size_t>(hw::MmioRegion::Smmu)] = ml_io_map(smmu::kSmmuPhysBase, smmu::kSmmuPhysSize);
        base[static_cast<size_t>(hw::MmioRegion::Mdss)] = ml_io_map(scanout::kMdssPhysBase, 0x94000u);
        for (size_t i = 0; i < 5u; ++i) {
            if (base[i] == 0) return false;
        }
        return true;
    }

    inline uint32_t read32(hw::MmioRegion r, uint32_t off) const {
        return *reinterpret_cast<volatile uint32_t *>(base[static_cast<size_t>(r)] + off);
    }

    inline void write32(hw::MmioRegion r, uint32_t off, uint32_t v) const {
        *reinterpret_cast<volatile uint32_t *>(base[static_cast<size_t>(r)] + off) = v;
    }

    inline void write64(hw::MmioRegion r, uint32_t off, uint64_t v) const {
        *reinterpret_cast<volatile uint64_t *>(base[static_cast<size_t>(r)] + off) = v;
    }

    inline void barrier() const {
        __asm__ volatile("dsb sy" ::: "memory");
    }

    inline void delayUs(uint32_t us) const {
        delay(us);
    }
};

// Fixed 8-selector cold-path dispatcher invoked by IOUserClient::externalMethod.
template <typename ServiceT>
inline IOReturn dispatchExternalMethod(ServiceT &svc,
                                       int32_t callerPid,
                                       uint32_t selector,
                                       const void *inBuf,
                                       size_t inLen,
                                       void *outBuf,
                                       size_t *outLen,
                                       uint64_t nowNs) {
    switch (selector) {
    case A830_METHOD_QUERY_CAPS:
        if (!outBuf || !outLen || *outLen < sizeof(A830QueryCapsReply)) return kIOReturnBadArgument;
        *outLen = sizeof(A830QueryCapsReply);
        return toIOReturn(svc.queryCaps(static_cast<A830QueryCapsReply *>(outBuf)));

    case A830_METHOD_CREATE_CONTEXT:
        if (!inBuf || inLen != sizeof(A830CreateContextReq) ||
            !outBuf || !outLen || *outLen < sizeof(A830CreateContextReply)) return kIOReturnBadArgument;
        *outLen = sizeof(A830CreateContextReply);
        return toIOReturn(svc.createContext(
            callerPid,
            *static_cast<const A830CreateContextReq *>(inBuf),
            static_cast<A830CreateContextReply *>(outBuf)));

    case A830_METHOD_DESTROY_CONTEXT:
        if (!inBuf || inLen != sizeof(A830DestroyContextReq)) return kIOReturnBadArgument;
        return toIOReturn(svc.destroyContext(*static_cast<const A830DestroyContextReq *>(inBuf)));

    case A830_METHOD_BO_ALLOC:
        if (!inBuf || inLen != sizeof(A830BoAllocReq) ||
            !outBuf || !outLen || *outLen < sizeof(A830BoAllocReply)) return kIOReturnBadArgument;
        *outLen = sizeof(A830BoAllocReply);
        return toIOReturn(svc.boAlloc(
            *static_cast<const A830BoAllocReq *>(inBuf),
            static_cast<A830BoAllocReply *>(outBuf)));

    case A830_METHOD_BO_FREE:
        if (!inBuf || inLen != sizeof(A830BoFreeReq)) return kIOReturnBadArgument;
        return toIOReturn(svc.boFree(*static_cast<const A830BoFreeReq *>(inBuf)));

    case A830_METHOD_IMPORT_IOSURFACE:
        if (!inBuf || inLen != sizeof(A830ImportIOSurfaceReq) ||
            !outBuf || !outLen || *outLen < sizeof(A830ImportIOSurfaceReply)) return kIOReturnBadArgument;
        *outLen = sizeof(A830ImportIOSurfaceReply);
        return toIOReturn(svc.importIOSurface(
            *static_cast<const A830ImportIOSurfaceReq *>(inBuf),
            static_cast<A830ImportIOSurfaceReply *>(outBuf)));

    case A830_METHOD_BIND_SCANOUT_UBWC5:
        if (!inBuf || inLen != sizeof(A830BindScanoutUbwc5Req)) return kIOReturnBadArgument;
        return toIOReturn(svc.bindScanoutUbwc5(*static_cast<const A830BindScanoutUbwc5Req *>(inBuf)));

    case A830_METHOD_RING_DOORBELL:
        if (!inBuf || inLen != sizeof(A830DoorbellReq)) return kIOReturnBadArgument;
        return toIOReturn(svc.ringDoorbell(*static_cast<const A830DoorbellReq *>(inBuf), nowNs));

    default:
        return kIOReturnUnsupported;
    }
}

} // namespace a830::xnu
#endif /* XNU_KERNEL_PRIVATE */
