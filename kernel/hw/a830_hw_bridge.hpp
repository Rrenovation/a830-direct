// SPDX-License-Identifier: MIT
//
// a830_hw_bridge.hpp -- Zero-IOKit SM8750 (Adreno 830v2 / REDMI K90) hardware
// bridge connecting A830Direct's M1/M3 core engines to verified real MMIO:
//   1. Sm8750SmmuHw: Split-TTBR0/TTBR1 CB0 programming (TCR=0xB5193519,
//      ACTLR=0x32B, MAIR0=0xF404FF44) & batched TLBI drain (`TlbBatchQueue`).
//   2. Sm8750GpuHw: Implements `A830Dispatcher` HwBackend:
//        - Single coalesced `GMU_HOST2GMU_SET` doorbell
//        - Tear-free 64-bit `GMU_ALWAYS_ON` counter
//        - 12 MiB GMEM + UBWC 5.0 + LLCC SCID 9 core setup
//        - Verified 8-step K90 `adreno8_gmu_force_off()` GX/GBIF/RSCC reset!
//   3. Sm8750DpuUbwc5Hw: DPU 12.0 dual-VIG (`VIG0`+`VIG1`, K90 `x=603` seam)
//      UBWC 5.0 + QSEED3LITE atomic flip programmer.
//
// All register offsets verified directly against K90 working kernel (`refs/`).
// Host-testable with MockMmioOps under ASan/UBSan; drop-in XNU ml_io_map
// adapter on-device requires < 50 lines of glue.
#pragma once

#include "a830_smmu_regs.hpp"
#include "a830_tlb_batch.hpp"
#include "a830_dispatcher.hpp"
#include "a830_scanout_ubwc5.hpp"

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

namespace a830::hw {

// =========================================================================
// 1. Verified SM8750 Physical Windows & Exact Register Byte Offsets
// =========================================================================
enum class MmioRegion : uint8_t {
    Gpu  = 0u, // 0x03D00000, size 0x40000
    Gmu  = 1u, // 0x03D37000, size 0x68000 (byte offset = 4*dword - 0x37000)
    Rscc = 2u, // RSCC block (dword * 4)
    Smmu = 3u, // 0x03DA0000, size 0x40000 (CB0 at page offset cb0Offset)
    Mdss = 4u, // 0x0AE00000, size 0x94000 (DPU 12.0)
};

inline constexpr uint64_t kGpuPhysBase   = 0x03D00000ULL;
inline constexpr uint32_t kGpuPhysSize   = 0x00040000u;
inline constexpr uint64_t kGmuPhysBase   = 0x03D37000ULL;
inline constexpr uint32_t kGmuPhysSize   = 0x00068000u;

inline constexpr uint32_t gmuByteOff(uint32_t dwordReg) {
    return (4u * dwordReg) - 0x37000u;
}

// GPU block byte offsets (dword * 4 from 0x03D00000)
namespace gpu_reg {
inline constexpr uint32_t kRbbmGbifHalt            = 4u * 0x000Au;
inline constexpr uint32_t kRbbmGbifHaltAck         = 4u * 0x000Bu;
inline constexpr uint32_t kRbbmInt0Mask            = 4u * 0x0062u;
inline constexpr uint32_t kGbifScacheCntl0         = 4u * 0x3C01u;
inline constexpr uint32_t kGbifScacheCntl1         = 4u * 0x3C02u;
inline constexpr uint32_t kGbifHalt                = 0xF114u; // dword 0x3C45
inline constexpr uint32_t kGbifHaltAck             = 0xF118u; // dword 0x3C46

inline constexpr uint32_t kRbbmGbifHaltGx          = (1u << 0);
inline constexpr uint32_t kGbifClientHalt          = (1u << 0);
inline constexpr uint32_t kGbifArbHalt             = (1u << 1);

// LLCC SCID 9 packed values (verified from adreno8_gpu.c:520-525)
inline constexpr uint32_t kLlccGpuScid             = 9u;
inline constexpr uint32_t kScacheCntl1Scid9        =
    kLlccGpuScid * (1u | (1u << 6) | (1u << 12) | (1u << 18) | (1u << 24));
inline constexpr uint32_t kScacheCntl0Scid9        =
    (kLlccGpuScid * ((1u << 10) | (1u << 16) | (1u << 22))) | (1u << 8);
} // namespace gpu_reg

// GMU block byte offsets (from 0x03D37000)
namespace gmu_reg {
inline constexpr uint32_t kPwrColKeepalive         = gmuByteOff(0x1F7E4u);
inline constexpr uint32_t kPwrClkStatus            = gmuByteOff(0x1F7E8u);
inline constexpr uint32_t kCxFalnextIntf           = gmuByteOff(0x1F7EDu);
inline constexpr uint32_t kCm3Sysreset             = gmuByteOff(0x1F800u);
inline constexpr uint32_t kFwInitResult            = gmuByteOff(0x1F81Cu);
inline constexpr uint32_t kAlwaysOnLo              = gmuByteOff(0x1F840u);
inline constexpr uint32_t kAlwaysOnHi              = gmuByteOff(0x1F841u);
inline constexpr uint32_t kGmu2HostClr             = gmuByteOff(0x1F991u);
inline constexpr uint32_t kGmu2HostMask            = gmuByteOff(0x1F993u);
inline constexpr uint32_t kHost2GmuSet             = gmuByteOff(0x1F994u);
inline constexpr uint32_t kAoInterruptClr          = gmuByteOff(0x23B04u);
inline constexpr uint32_t kAoInterruptMask         = gmuByteOff(0x23B06u);
inline constexpr uint32_t kRsccControlReq          = gmuByteOff(0x23B07u);
inline constexpr uint32_t kRsccControlAck          = gmuByteOff(0x23B08u);
inline constexpr uint32_t kAhbFenceCtrl            = gmuByteOff(0x23B10u);
inline constexpr uint32_t kAhbFenceClr             = gmuByteOff(0x23B14u);

// gxclkctl@0x03D64000 + 0x4024 inside GMU window (0x03D37000)
inline constexpr uint32_t kGxGdscr                 = 0x03D68024u - 0x03D37000u;
inline constexpr uint32_t kGxCfgGdscr              = kGxGdscr + 4u;
inline constexpr uint32_t kGdscSwCollapse          = (1u << 0);
inline constexpr uint32_t kGdscCfgPowerDown        = (1u << 15);
inline constexpr bool     pwrGxUp(uint32_t status) { return (status & 3u) == 0u; }
} // namespace gmu_reg

// RSCC block byte offsets
namespace rscc_reg {
inline constexpr uint32_t kRscStatus               = 4u * 0x004u;
inline constexpr uint32_t kAsleep                  = (1u << 16);
inline constexpr uint32_t kTcsCount                = 10u;
inline constexpr uint32_t kTcsIdle                 = (1u << 0);
inline constexpr uint32_t tcsStatus(uint32_t n)    { return 4u * (0x34Au + 0xA8u * n); }
} // namespace rscc_reg

// DPU 12.0 CTL/QSEED3 offsets (complementing a830_scanout_ubwc5.hpp & K90 MiniFramebufferDpuScale.inc)
namespace dpu_reg {
inline constexpr uint32_t kCtlFlush                = 0x018u;
inline constexpr uint32_t kCtlStart                = 0x01Cu;
inline constexpr uint32_t kCtlFlushCtlBit          = (1u << 17);
inline constexpr uint32_t kQseedOpMode             = 0x004u;
inline constexpr uint32_t kQseedPhaseStepYh        = 0x010u;
inline constexpr uint32_t kQseedPhaseStepYv        = 0x014u;
inline constexpr uint32_t kQseedPhaseStepUvh       = 0x018u;
inline constexpr uint32_t kQseedPhaseStepUvv       = 0x01Cu;
inline constexpr uint32_t kQseedPreload            = 0x020u;
inline constexpr uint32_t kQseedSrcSizeY           = 0x040u;
inline constexpr uint32_t kQseedSrcSizeUv          = 0x044u;
inline constexpr uint32_t kQseedDstSize            = 0x048u;
inline constexpr uint32_t kQseedPhaseInitYh        = 0x090u;
inline constexpr uint32_t kQseedPhaseInitYv        = 0x094u;
inline constexpr uint32_t kQseedPhaseInitUvh       = 0x098u;
inline constexpr uint32_t kQseedPhaseInitUvv       = 0x09Cu;
inline constexpr uint32_t kQseedPreloadQseed4      = (4u << 0) | (2u << 8) | (4u << 16) | (2u << 24);
inline constexpr uint32_t kQseedOpAlphaBase        = (1u << 10) | (1u << 29); // ALPHA_EN | ALPHA_BIL
inline constexpr uint32_t kQseedOp8Bit             = (1u << 14);
inline constexpr uint32_t kQseedOpBilinear         = (1u << 0) | (1u << 10) | (3u << 16) | (1u << 29) | (1u << 31);
} // namespace dpu_reg

// Helper: bounded register mask polling
template <typename MmioOps>
inline bool pollRegMask(MmioOps &mmio,
                        MmioRegion reg,
                        uint32_t off,
                        uint32_t mask,
                        uint32_t expected,
                        uint32_t maxIters) {
    for (uint32_t i = 0; i < maxIters; ++i) {
        if ((mmio.read32(reg, off) & mask) == expected) {
            return true;
        }
        mmio.delayUs(10u);
    }
    return (mmio.read32(reg, off) & mask) == expected;
}

// =========================================================================
// 2. SM8750 kgsl-smmu@3da0000 CB0 Split-TTBR0/TTBR1 & Batched TLBI Bridge
// =========================================================================
template <typename MmioOps>
class Sm8750SmmuHw {
public:
    Sm8750SmmuHw(MmioOps &mmio, uint32_t cb0ByteOffset = 0x20000u)
        : mmio_(mmio), cb0_(cb0ByteOffset) {}

    // Enable Split-TTBR0 (per-process) + TTBR1 (global FW/LPAC/timestamps) on CB0.
    bool enableCb0SplitTtbr(uint64_t ttbr0RootPa, uint16_t asid, uint64_t ttbr1RootPa) {
        if ((ttbr0RootPa & smmu::kPageMask) != 0ULL ||
            (ttbr1RootPa & smmu::kPageMask) != 0ULL ||
            asid == 0u) {
            return false;
        }
        const uint64_t ttbr0Val = (static_cast<uint64_t>(asid) << 48) | ttbr0RootPa;

        mmio_.write32(MmioRegion::Smmu, cb0_ + smmu::kCbRegActlr, smmu::kCbActlrDt);
        mmio_.write32(MmioRegion::Smmu, cb0_ + smmu::kCbRegTcr2,  smmu::kCbTcr2Split39);
        mmio_.write32(MmioRegion::Smmu, cb0_ + smmu::kCbRegTcr,   smmu::kCbTcrSplit39);
        mmio_.write32(MmioRegion::Smmu, cb0_ + smmu::kCbRegMair0, smmu::kCbMair0);
        mmio_.write32(MmioRegion::Smmu, cb0_ + smmu::kCbRegMair1, smmu::kCbMair1);
        mmio_.write64(MmioRegion::Smmu, cb0_ + smmu::kCbRegTtbr0, ttbr0Val);
        mmio_.write64(MmioRegion::Smmu, cb0_ + smmu::kCbRegTtbr1, ttbr1RootPa);
        mmio_.write32(MmioRegion::Smmu, cb0_ + smmu::kCbRegFsr,   0xC00001FEu);
        mmio_.barrier();
        mmio_.write32(MmioRegion::Smmu, cb0_ + smmu::kCbRegSctlr, smmu::kCbSctlrOn);
        mmio_.barrier();
        return tlbSync();
    }

    // Drain a M1 `TlbBatchQueue` using minimal strided TLBIVA or per-ASID TLBIASID + 1 TLBSYNC.
    template <typename CookieT, typename ReleaseFn>
    typename smmu::TlbBatchQueue<CookieT>::FlushStats flushTlbBatch(
        smmu::TlbBatchQueue<CookieT> &batch,
        ReleaseFn &&releaseFn) {
        struct Ops {
            MmioOps   &mmio;
            uint32_t   cb0;
            ReleaseFn &rel;
            bool       syncOk = true;
            void tlbiva(uint16_t asid, uint64_t va) {
                const uint64_t operand = (static_cast<uint64_t>(asid) << 48) | ((va >> 12) & 0x0000FFFFFFFFFFFFULL);
                mmio.write64(MmioRegion::Smmu, cb0 + smmu::kCbRegTlbiva, operand);
            }
            void tlbiasid(uint16_t asid) {
                mmio.write32(MmioRegion::Smmu, cb0 + smmu::kCbRegTlbiasid, asid);
            }
            void tlbsync() {
                mmio.barrier();
                mmio.write32(MmioRegion::Smmu, cb0 + smmu::kCbRegTlbsync, 0u);
                syncOk = pollRegMask(mmio, MmioRegion::Smmu, cb0 + smmu::kCbRegTlbstatus, 1u, 0u, 1000u);
            }
            void releaseCookie(CookieT cookie) {
                rel(cookie);
            }
        } ops{ mmio_, cb0_, releaseFn, true };
        return batch.flushAll(ops);
    }

    bool tlbSync() {
        mmio_.barrier();
        mmio_.write32(MmioRegion::Smmu, cb0_ + smmu::kCbRegTlbsync, 0u);
        return pollRegMask(mmio_, MmioRegion::Smmu, cb0_ + smmu::kCbRegTlbstatus, 1u, 0u, 1000u);
    }

private:
    MmioOps  &mmio_;
    uint32_t  cb0_;
};

// =========================================================================
// 3. SM8750 GPU / GMU / 8-Step Recovery Bridge (`A830Dispatcher` HwBackend)
// =========================================================================
struct ForceOffReport {
    bool ok              = false;
    bool gxWasUp         = false;
    bool gxCollapsed     = false;
    bool rsccSlept       = false;
    uint32_t failedStep  = 0u; // 0 = none, 2/5/6/7/8 = failed step
};

// PlatformOps concept:
//   bool activateLlccScid(uint32_t scid);
//   bool voteRpmhArc(const char *rail, uint32_t level);
//   bool sendHfi128(const smmu::Hfi128RegisterContext &reg);
//   bool restartGmuAndCore();
template <typename MmioOps, typename PlatformOps>
class Sm8750GpuHw {
public:
    Sm8750GpuHw(MmioOps &mmio, PlatformOps &plat)
        : mmio_(mmio), plat_(plat) {}

    void setCachedFreqMhz(uint32_t mhz) {
        __atomic_store_n(&cachedFreqMhz_, mhz, __ATOMIC_RELEASE);
    }

    // --- A830Dispatcher HwBackend interface ---
    void ringDoorbell(uint32_t bitMask) {
        if (bitMask == 0u) return;
        mmio_.barrier();
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kHost2GmuSet, bitMask);
    }

    // Tear-free 64-bit read of 19.2 MHz GMU always-on counter.
    uint64_t readGpuAoTs() {
        for (uint32_t tries = 0; tries < 4u; ++tries) {
            const uint32_t hi1 = mmio_.read32(MmioRegion::Gmu, gmu_reg::kAlwaysOnHi);
            const uint32_t lo  = mmio_.read32(MmioRegion::Gmu, gmu_reg::kAlwaysOnLo);
            const uint32_t hi2 = mmio_.read32(MmioRegion::Gmu, gmu_reg::kAlwaysOnHi);
            if (hi1 == hi2) {
                return (static_cast<uint64_t>(hi1) << 32) | lo;
            }
        }
        return (static_cast<uint64_t>(mmio_.read32(MmioRegion::Gmu, gmu_reg::kAlwaysOnHi)) << 32) |
               mmio_.read32(MmioRegion::Gmu, gmu_reg::kAlwaysOnLo);
    }

    uint32_t currentFreqMhz() {
        return __atomic_load_n(&cachedFreqMhz_, __ATOMIC_ACQUIRE);
    }

    bool registerContext(const smmu::Hfi128RegisterContext &reg) {
        return plat_.sendHfi128(reg);
    }

    bool forceOffAndRestart() {
        const ForceOffReport rep = forceOff8Step(true);
        if (!rep.ok) {
            return false;
        }
        if (!plat_.restartGmuAndCore()) {
            return false;
        }
        return configureCoreHaltsAndLlcc();
    }

    // Release GX/CX GBIF halts and activate LLCC SCID 9 + 11 (verified from adreno8_gpu.c:471-525).
    bool configureCoreHaltsAndLlcc() {
        mmio_.write32(MmioRegion::Gpu, gpu_reg::kGbifHalt, 0u);
        mmio_.barrier();
        if (mmio_.read32(MmioRegion::Gpu, gpu_reg::kGbifHalt) != 0u) return false;

        mmio_.write32(MmioRegion::Gpu, gpu_reg::kRbbmGbifHalt, 0u);
        mmio_.barrier();
        if (mmio_.read32(MmioRegion::Gpu, gpu_reg::kRbbmGbifHalt) != 0u) return false;

        // Program LLCC_GPU SCID 9 for GPU read/write blocks + GPUHTW SCID 11 for SMMU walker
        if (plat_.activateLlccScid(A830_LLCC_GPU_SCID)) {
            mmio_.write32(MmioRegion::Gpu, gpu_reg::kGbifScacheCntl1, gpu_reg::kScacheCntl1Scid9);
            mmio_.write32(MmioRegion::Gpu, gpu_reg::kGbifScacheCntl0, gpu_reg::kScacheCntl0Scid9);
            (void)plat_.activateLlccScid(A830_LLCC_GPUHTW_SCID);
        }
        return true;
    }

    // Exact verified 8-step K90 SM8750 GX/GBIF/RSCC force-off sequence (`adreno8_gmu.c:752-900`).
    ForceOffReport forceOff8Step(bool allowRpmh) {
        ForceOffReport rep{};
        rep.ok = true;

        // Step 1: Mask/clear GMU IRQs, veto GEMNOC collapse (FALNEXT), drop keepalive.
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kAoInterruptMask, ~0u);
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kGmu2HostMask,    ~0u);
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kAoInterruptClr,  ~0u);
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kGmu2HostClr,     ~0u);
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kCxFalnextIntf,   1u);
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kPwrColKeepalive, 0u);
        mmio_.barrier();

        // Step 2: Wait for all 10 GPU RSCC RPMh TCS slots to become idle.
        for (uint32_t t = 0; t < rscc_reg::kTcsCount; ++t) {
            if (!pollRegMask(mmio_, MmioRegion::Rscc, rscc_reg::tcsStatus(t),
                             rscc_reg::kTcsIdle, rscc_reg::kTcsIdle, 100u)) {
                rep.ok = false;
                if (rep.failedStep == 0u) rep.failedStep = 2u;
            }
        }

        // Step 3: Clear AHB fence error status and switch fence to ALLOW mode.
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kAhbFenceClr,  0x7u);
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kAhbFenceCtrl, 0u);
        mmio_.barrier();

        // Step 4: Hold GMU CM3 in reset first so FW cannot race GX/IFPC.
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kCm3Sysreset,  1u);
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kFwInitResult, 0u);
        mmio_.barrier();

        // Step 5: Halt GX RBBM_GBIF (only if GX is up), then CX GBIF client & arbiter.
        uint32_t pwr = mmio_.read32(MmioRegion::Gmu, gmu_reg::kPwrClkStatus);
        rep.gxWasUp = (pwr != 0xFFFFFFFFu) && gmu_reg::pwrGxUp(pwr);
        if (rep.gxWasUp) {
            mmio_.write32(MmioRegion::Gpu, gpu_reg::kRbbmInt0Mask, 0u);
            mmio_.write32(MmioRegion::Gpu, gpu_reg::kRbbmGbifHalt, gpu_reg::kRbbmGbifHaltGx);
            mmio_.barrier();
            if (!pollRegMask(mmio_, MmioRegion::Gpu, gpu_reg::kRbbmGbifHaltAck,
                             gpu_reg::kRbbmGbifHaltGx, gpu_reg::kRbbmGbifHaltGx, 500u)) {
                rep.ok = false;
                if (rep.failedStep == 0u) rep.failedStep = 5u;
            }
        }
        mmio_.write32(MmioRegion::Gpu, gpu_reg::kGbifHalt, gpu_reg::kGbifClientHalt);
        mmio_.barrier();
        if (!pollRegMask(mmio_, MmioRegion::Gpu, gpu_reg::kGbifHaltAck,
                         gpu_reg::kGbifClientHalt, gpu_reg::kGbifClientHalt, 500u)) {
            rep.ok = false;
            if (rep.failedStep == 0u) rep.failedStep = 5u;
        }
        mmio_.write32(MmioRegion::Gpu, gpu_reg::kGbifHalt, gpu_reg::kGbifArbHalt);
        mmio_.barrier();
        if (!pollRegMask(mmio_, MmioRegion::Gpu, gpu_reg::kGbifHaltAck,
                         gpu_reg::kGbifArbHalt, gpu_reg::kGbifArbHalt, 500u)) {
            rep.ok = false;
            if (rep.failedStep == 0u) rep.failedStep = 5u;
        }

        // Step 6: Collapse GX GDSC (with temporary RPMh ARC votes if allowRpmh).
        pwr = mmio_.read32(MmioRegion::Gmu, gmu_reg::kPwrClkStatus);
        if (pwr != 0xFFFFFFFFu && (pwr & 3u) != 3u) {
            bool vGfx = false, vGmxc = false;
            if (allowRpmh) {
                vGfx  = plat_.voteRpmhArc("gfx.lvl", 1u);
                vGmxc = plat_.voteRpmhArc("gmxc.lvl", 1u);
            }
            const uint32_t gdscr = mmio_.read32(MmioRegion::Gmu, gmu_reg::kGxGdscr);
            if (gdscr != 0xFFFFFFFFu) {
                mmio_.write32(MmioRegion::Gmu, gmu_reg::kGxGdscr, gdscr | gmu_reg::kGdscSwCollapse);
                mmio_.barrier();
                if (pollRegMask(mmio_, MmioRegion::Gmu, gmu_reg::kGxCfgGdscr,
                                gmu_reg::kGdscCfgPowerDown, gmu_reg::kGdscCfgPowerDown, 500u)) {
                    rep.gxCollapsed = true;
                } else {
                    rep.ok = false;
                    if (rep.failedStep == 0u) rep.failedStep = 6u;
                }
            } else {
                rep.ok = false;
                if (rep.failedStep == 0u) rep.failedStep = 6u;
            }
            if (vGmxc) (void)plat_.voteRpmhArc("gmxc.lvl", 0u);
            if (vGfx)  (void)plat_.voteRpmhArc("gfx.lvl", 0u);
        } else {
            rep.gxCollapsed = true;
        }

        // Step 7: Put RSCC to sleep to drop GMU-held GX/MXC/DDR votes.
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kRsccControlReq, 1u);
        mmio_.barrier();
        if (pollRegMask(mmio_, MmioRegion::Rscc, rscc_reg::kRscStatus,
                        rscc_reg::kAsleep, rscc_reg::kAsleep, 500u)) {
            rep.rsccSlept = true;
        } else {
            rep.ok = false;
            if (rep.failedStep == 0u) rep.failedStep = 7u;
        }
        mmio_.write32(MmioRegion::Gmu, gmu_reg::kRsccControlReq, 0u);
        mmio_.barrier();

        // Step 8: Release CX GBIF halt and verify GX off + CM3 held in reset.
        mmio_.write32(MmioRegion::Gpu, gpu_reg::kGbifHalt, 0u);
        mmio_.barrier();
        pwr = mmio_.read32(MmioRegion::Gmu, gmu_reg::kPwrClkStatus);
        if (pwr == 0xFFFFFFFFu || (pwr & 3u) != 3u ||
            (mmio_.read32(MmioRegion::Gmu, gmu_reg::kCm3Sysreset) & 1u) == 0u) {
            rep.ok = false;
            if (rep.failedStep == 0u) rep.failedStep = 8u;
        }
        return rep;
    }

private:
    MmioOps     &mmio_;
    PlatformOps &plat_;
    uint32_t     cachedFreqMhz_ = 1100u;
};

// =========================================================================
// 4. SM8750 DPU 12.0 Dual-Pipe UBWC 5.0 Flip Bridge (K90 VIG0 + VIG1)
// =========================================================================
template <typename MmioOps>
class Sm8750DpuUbwc5Hw {
public:
    explicit Sm8750DpuUbwc5Hw(MmioOps &mmio, uint32_t ctlOffset = 0x15000u)
        : mmio_(mmio), ctlOffset_(ctlOffset) {}

    // Program both VIG0 (left) and VIG1 (right) for UBWC 5.0 dual-pipe scanout
    // and latch atomically with a single CTL_FLUSH write.
    //
    // Hardware invariant (SM8750 DPU 12.0, Linux dpu_hw_sspp.c):
    //   - SSPP_UBWC_STATIC_CTRL (+0x44) and SSPP_FETCH_CONFIG (+0x48) are
    //     non-double-buffered static registers; write them ONCE (writeStaticRegs=true)
    //     and never toggle or zero them mid-scanout on steady-state flips or
    //     UBWC5->Linear transitions.
    //   - On steady-state UBWC5->UBWC5 flips with identical geometry/format
    //     (fastAddrOnly=true), write ONLY double-buffered SRC0_ADDR + SRC2_ADDR
    //     on VIG0/VIG1 + barrier + CTL_FLUSH (5 MMIO writes, matching linear
    //     flip_program()).
    bool programDualPipeFlip(const scanout::DualPipeUbwc5Plan &plan,
                             uint32_t extraFlush = 0u,
                             bool fastAddrOnly = false,
                             bool writeStaticRegs = true) {
        if (!plan.valid) return false;
        // Enforce UBWC 5.0 dual-pipe base-address invariant before touching hardware!
        if (plan.pipe[0].regSrc0Addr != plan.pipe[1].regSrc0Addr ||
            plan.pipe[0].regSrc2Addr != plan.pipe[1].regSrc2Addr) {
            return false;
        }
        if (fastAddrOnly) {
            for (uint32_t i = 0; i < 2u; ++i) {
                const auto &p = plan.pipe[i];
                const uint32_t base = scanout::kMdpOffset + p.pipeBase;
                mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSrc0Addr, p.regSrc0Addr);
                mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSrc2Addr, p.regSrc2Addr);
            }
            mmio_.barrier();
            mmio_.write32(MmioRegion::Mdss,
                          scanout::kMdpOffset + ctlOffset_ + dpu_reg::kCtlFlush,
                          plan.combinedFlush | dpu_reg::kCtlFlushCtlBit | extraFlush);
            return true;
        }
        if (writeStaticRegs) {
            mmio_.write32(MmioRegion::Mdss, scanout::kMdssUbwcStatic,         scanout::kSm8750MdssUbwcStatic);
            mmio_.write32(MmioRegion::Mdss, scanout::kMdssUbwcCtrl2,          scanout::kSm8750MdssUbwcCtrl2);
            mmio_.write32(MmioRegion::Mdss, scanout::kMdssUbwcPredictionMode, scanout::kSm8750MdssUbwcPredMode);
        }
        for (uint32_t i = 0; i < 2u; ++i) {
            const auto &p = plan.pipe[i];
            const uint32_t base = scanout::kMdpOffset + p.pipeBase;

            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSrcSize,         p.regSrcSize);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSrcXy,           p.regSrcXy);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kOutSize,         p.regOutSize);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kOutXy,           p.regOutXy);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSrc0Addr,        p.regSrc0Addr);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSrc2Addr,        p.regSrc2Addr);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kYStride0,        p.regYStride0);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kYStride1,        p.regYStride1);
            if (writeStaticRegs) {
                mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kFetchConfig,     p.regFetchConfig);
                mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kUbwcStaticCtrl,  p.regUbwcStaticCtrl);
                mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kUbwcErrorStatus, (1u << 31));
            }
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSrcFormat,        p.regSrcFormat);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSrcUnpackPattern, scanout::kSsppUnpackWzyxRgba);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kOpMode,           p.regOpMode);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSwPixExtC0Lr,    p.regSwPixExtLr);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSwPixExtC0Tb,    p.regSwPixExtTb);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSwPixExtC0Req,   p.regSwPixExtReq);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSwPixExtC1C2Lr,  p.regSwPixExtLr);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSwPixExtC1C2Tb,  p.regSwPixExtTb);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSwPixExtC1C2Req, p.regSwPixExtReq);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSwPixExtC3Lr,    p.regSwPixExtLr);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSwPixExtC3Tb,    p.regSwPixExtTb);
            mmio_.write32(MmioRegion::Mdss, base + scanout::sspp::kSwPixExtC3Req,   p.regSwPixExtReq);

            const uint32_t q = base + scanout::sspp::kQseed3Offset;
            const uint32_t qOpBase = dpu_reg::kQseedOpAlphaBase |
                                     (p.is10BitDx ? 0u : dpu_reg::kQseedOp8Bit);
            if (p.scaleEnable) {
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedPhaseInitYh,  p.initPhaseX);
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedPhaseInitYv,  p.initPhaseY);
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedPhaseInitUvh, p.initPhaseX);
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedPhaseInitUvv, p.initPhaseY);
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedPhaseStepYh,  p.phaseStepH);
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedPhaseStepYv,  p.phaseStepV);
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedPhaseStepUvh, p.phaseStepH);
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedPhaseStepUvv, p.phaseStepV);
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedPreload,      dpu_reg::kQseedPreloadQseed4);
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedSrcSizeY,     p.regSrcSize);
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedSrcSizeUv,    p.regSrcSize);
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedDstSize,      p.regOutSize);
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedOpMode,
                              dpu_reg::kQseedOpBilinear | (p.is10BitDx ? 0u : dpu_reg::kQseedOp8Bit));
            } else {
                mmio_.write32(MmioRegion::Mdss, q + dpu_reg::kQseedOpMode, qOpBase);
            }
        }
        mmio_.barrier();
        mmio_.write32(MmioRegion::Mdss,
                      scanout::kMdpOffset + ctlOffset_ + dpu_reg::kCtlFlush,
                      plan.combinedFlush | dpu_reg::kCtlFlushCtlBit | extraFlush);
        return true;
    }

    // Clear dual-pipe UBWC metadata plane address/stride after returning to
    // linear scanout; leave non-double-buffered static registers untouched.
    void restoreLinearAfterUbwc5() {
        const uint32_t bases[2] = {
            scanout::kMdpOffset + scanout::kVig0Base,
            scanout::kMdpOffset + scanout::kVig1Base,
        };
        for (uint32_t i = 0u; i < 2u; ++i) {
            mmio_.write32(MmioRegion::Mdss, bases[i] + scanout::sspp::kSrc2Addr, 0u);
            mmio_.write32(MmioRegion::Mdss, bases[i] + scanout::sspp::kYStride1, 0u);
        }
        mmio_.barrier();
    }

    // Restore static UBWC/fetch and optional MDSS top registers to bootloader
    // defaults on quiescent teardown after linear splash scanout has latched.
    void quiesceUbwc5(bool restoreBootMdss = false,
                      uint32_t bootMdssStatic = 0u,
                      uint32_t bootMdssCtrl2 = 0u,
                      uint32_t bootMdssPred = 0u) {
        if (restoreBootMdss) {
            mmio_.write32(MmioRegion::Mdss, scanout::kMdssUbwcStatic,         bootMdssStatic);
            mmio_.write32(MmioRegion::Mdss, scanout::kMdssUbwcCtrl2,          bootMdssCtrl2);
            mmio_.write32(MmioRegion::Mdss, scanout::kMdssUbwcPredictionMode, bootMdssPred);
        }
        const uint32_t bases[2] = {
            scanout::kMdpOffset + scanout::kVig0Base,
            scanout::kMdpOffset + scanout::kVig1Base,
        };
        for (uint32_t i = 0u; i < 2u; ++i) {
            mmio_.write32(MmioRegion::Mdss, bases[i] + scanout::sspp::kSrc2Addr,        0u);
            mmio_.write32(MmioRegion::Mdss, bases[i] + scanout::sspp::kYStride1,        0u);
            mmio_.write32(MmioRegion::Mdss, bases[i] + scanout::sspp::kUbwcStaticCtrl,  0u);
            mmio_.write32(MmioRegion::Mdss, bases[i] + scanout::sspp::kFetchConfig,
                          scanout::sspp::kFetchConfigReset);
            mmio_.write32(MmioRegion::Mdss, bases[i] + scanout::sspp::kUbwcErrorStatus,
                          (1u << 31));
        }
        mmio_.barrier();
    }

private:
    MmioOps  &mmio_;
    uint32_t  ctlOffset_;
};

} // namespace a830::hw
