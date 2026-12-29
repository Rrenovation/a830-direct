// SPDX-License-Identifier: MIT
//
// a830_smmu_regs.hpp -- SM8750 kgsl-smmu@3da0000 hardware constants,
// Split TTBR0/TTBR1 39-bit TCR/TCR2/MAIR0 encodings, LLCC Outer-WBRWA
// (MAIR idx3 = 0xF4) PTE attribute helpers, and HFI 128 context registration.
//
// Verified against SM8750 annibale DT & refs/hackios-xnu-kernel-redmi-k90-annibale.
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace a830::smmu {

// =========================================================================
// 1. SM8750 kgsl-smmu@3da0000 Hardware Geometry & Context Bank Registers
// =========================================================================
inline constexpr uint64_t kSmmuPhysBase        = 0x03DA0000ULL;
inline constexpr uint32_t kSmmuPhysSize        = 0x00040000u;

inline constexpr uint32_t kCbGpu               = 0u; // GPU SID 0 + LPAC SID 1
inline constexpr uint32_t kCbGmu               = 2u; // GMU SID 5
inline constexpr uint32_t kCbSecure            = 3u; // gfx3d_secure SID 2

inline constexpr uint32_t kCbRegSctlr          = 0x000u;
inline constexpr uint32_t kCbRegActlr          = 0x004u;
inline constexpr uint32_t kCbRegTcr2           = 0x010u;
inline constexpr uint32_t kCbRegTtbr0          = 0x020u;
inline constexpr uint32_t kCbRegTtbr1          = 0x028u;
inline constexpr uint32_t kCbRegTcr            = 0x030u;
inline constexpr uint32_t kCbRegMair0          = 0x038u;
inline constexpr uint32_t kCbRegMair1          = 0x03Cu;
inline constexpr uint32_t kCbRegFsr            = 0x058u;
inline constexpr uint32_t kCbRegFarLo          = 0x060u;
inline constexpr uint32_t kCbRegFarHi          = 0x064u;
inline constexpr uint32_t kCbRegTlbiva         = 0x600u;
inline constexpr uint32_t kCbRegTlbiasid       = 0x610u;
inline constexpr uint32_t kCbRegTlbsync        = 0x7F0u;
inline constexpr uint32_t kCbRegTlbstatus      = 0x7F4u;

// SM8750 annibale DT: qcom,actlr = <0x00 0x3ff 0x32b>
inline constexpr uint32_t kCbActlrDt           = 0x0000032Bu;
// M | TRE | AFE | CFRE (abort & latch in FSR)
inline constexpr uint32_t kCbSctlrOn           = 0x00000027u;

// =========================================================================
// 2. ARMv8 Stage-1 39-bit + 39-bit Split TTBR0/TTBR1 Configuration
// =========================================================================
// Low 16b (TTBR0):  T0SZ=25 (39b), EPD0=0, IRGN0=WBWA(1), ORGN0=WBWA(1), SH0=IS(3), TG0=4K(0) -> 0x3519
// High 16b (TTBR1): T1SZ=25 (39b), A1=0 (ASID from TTBR0), EPD1=0, IRGN1=WBWA(1), ORGN1=WBWA(1), SH1=IS(3), TG1=4K(2) -> 0xB519
inline constexpr uint32_t kCbTcrSplit39        = 0xB5193519u;

// PA=36-bit (1), 16-bit ASID (1 << 4), upstream separation SEP=7 (7 << 15)
inline constexpr uint32_t kCbTcr2Split39       = (1u | (1u << 4) | (7u << 15));

// MAIR0 layout (identical to SM8750 & X1E):
//   idx 0 = 0x44: Normal Non-Cacheable (inner NC, outer NC)
//   idx 1 = 0xFF: Normal WB-RWA (inner WBWA, outer WBWA; opt-in IO-coherent)
//   idx 2 = 0x04: Device-nGnRE
//   idx 3 = 0xF4: Inner-NC, Outer-WB-RWA (Qualcomm LLCC external system cache!)
inline constexpr uint32_t kCbMair0             = 0xF404FF44u;
inline constexpr uint32_t kCbMair1             = 0x00000000u;

enum class MemAttr : uint8_t {
    NonCacheable   = 0u, // MAIR0 idx 0 (0x44)
    CoherentWb     = 1u, // MAIR0 idx 1 (0xFF)
    Device         = 2u, // MAIR0 idx 2 (0x04)
    LlccOuterWb    = 3u, // MAIR0 idx 3 (0xF4) -- DEFAULT for SM8750 GPU WC BOs (SCID 9)
};

enum class Shareability : uint8_t {
    NonShareable   = 0u,
    OuterShareable = 2u, // Default for non-coherent GPU + LLCC Outer-WBRWA
    InnerShareable = 3u, // For coherent mappings
};

// Virtual Address Windows (39-bit TTBR0 + 39-bit TTBR1)
inline constexpr uint64_t kPageSize            = 0x1000ULL;
inline constexpr uint64_t kPageMask            = kPageSize - 1ULL;
inline constexpr uint64_t kBlock2MSize         = 0x200000ULL;
inline constexpr uint64_t kBlock2MMask         = kBlock2MSize - 1ULL;
inline constexpr uint64_t kBlock4GSize         = (1ULL << 32);
inline constexpr uint64_t kBlock4GMask         = kBlock4GSize - 1ULL;

// Per-process TTBR0 VA window: [4 GiB, 512 GiB) -> 508 GiB per process, starts on 4 GiB line.
inline constexpr uint64_t kTtbr0VaStart        = 0x0000000100000000ULL;
inline constexpr uint64_t kTtbr0VaEnd          = 0x0000008000000000ULL; // 512 GiB (1 << 39)

// Global TTBR1 VA window: [0xFFFFFF80_00000000, 0xFFFFFFFF_FFFFFFFF]
// Holds SQE/AQE/LPAC microcode, powerup list, per-context queues & hardware timestamps.
inline constexpr uint64_t kTtbr1VaStart        = 0xFFFFFF8000000000ULL;
inline constexpr uint64_t kTtbr1VaMask         = 0x0000007FFFFFFFFFULL;

// SM8750 physical address ceiling (36-bit PA = 64 GiB)
inline constexpr uint64_t kPhysAddrLimit       = (1ULL << 36);
inline constexpr uint64_t kPteAddrMask         = 0x0000FFFFFFFFF000ULL;

// =========================================================================
// 3. ARMv8 Stage-1 PTE Builders
// =========================================================================
inline constexpr uint64_t kPteValid            = 1ULL;
inline constexpr uint64_t kPteTable            = 3ULL;       // L1/L2 table descriptor
inline constexpr uint64_t kPteL2Block          = 1ULL;       // L2 2 MiB block descriptor
inline constexpr uint64_t kPteL3Page           = 3ULL;       // L3 4 KiB page descriptor
inline constexpr uint64_t kPteApUser           = (1ULL << 6);
inline constexpr uint64_t kPteApRo             = (1ULL << 7);
inline constexpr uint64_t kPteAf               = (1ULL << 10);
inline constexpr uint64_t kPteNg               = (1ULL << 11); // Non-Global (MUST be 1 in TTBR0, 0 in TTBR1)
inline constexpr uint64_t kPtePxn              = (1ULL << 53);
inline constexpr uint64_t kPteUxn              = (1ULL << 54);
inline constexpr uint64_t kPteXnAll            = kPtePxn | kPteUxn;

struct PteSpec {
    MemAttr      attr           = MemAttr::LlccOuterWb;
    Shareability share          = Shareability::OuterShareable;
    bool         userAccessible = true;
    bool         readOnly       = false;
    bool         executable     = false;
    bool         nonGlobal      = true; // true for TTBR0 per-process, false for TTBR1 global
};

inline constexpr uint64_t makeLeafAttrBits(const PteSpec &spec) {
    uint64_t bits = kPteAf;
    bits |= (static_cast<uint64_t>(spec.attr) & 7ULL) << 2;
    bits |= (static_cast<uint64_t>(spec.share) & 3ULL) << 8;
    if (spec.userAccessible) bits |= kPteApUser;
    if (spec.readOnly)       bits |= kPteApRo;
    if (spec.nonGlobal)      bits |= kPteNg;
    if (!spec.executable)    bits |= kPteXnAll;
    return bits;
}

inline constexpr PteSpec makeGpuBoPteSpec(bool readOnly, bool executable) {
    return PteSpec{
        .attr           = MemAttr::LlccOuterWb, // MAIR idx3 = 0xF4 -> hits SM8750 LLCC SCID 9
        .share          = Shareability::OuterShareable,
        .userAccessible = true,
        .readOnly       = readOnly,
        .executable     = executable,
        .nonGlobal      = true, // Per-process TTBR0
    };
}

inline constexpr PteSpec makeKernelTtbr1PteSpec(bool readOnly, bool executable) {
    return PteSpec{
        .attr           = MemAttr::NonCacheable,
        .share          = Shareability::OuterShareable,
        .userAccessible = false, // Privileged only
        .readOnly       = readOnly,
        .executable     = executable,
        .nonGlobal      = false, // Global across all TTBR0 context switches
    };
}

// =========================================================================
// 4. TTBR0 & HWSCHED HFI 128 Context Registration Encoding
// =========================================================================

// ARMv8 TTBR0 encodes 16-bit ASID in bits [63:48] and L1 root PA in bits [47:12].
inline constexpr uint64_t encodeTtbr0(uint16_t asid, uint64_t l1RootPa) {
    return (static_cast<uint64_t>(asid) << 48) | (l1RootPa & kPteAddrMask);
}

inline constexpr uint64_t encodeTlbiva(uint16_t asid, uint64_t va) {
    return (static_cast<uint64_t>(asid) << 48) | ((va >> 12) & 0x0000000FFFFFFFFFULL);
}

struct Hfi128RegisterContext {
    uint32_t words[6];
};

// Matches SM8750 HWSCHED HFI 128 payload (verified in refs/.../adreno8_context.c:365-377).
inline constexpr Hfi128RegisterContext packHfi128ContextReg(
    uint32_t hwCtxId,
    uint32_t ctxFlags,
    uint64_t ttbr0RootPa,
    uint16_t asid,
    uint32_t smmuCb = kCbGpu) {
    const uint64_t ttbr0Val = encodeTtbr0(asid, ttbr0RootPa);
    return Hfi128RegisterContext{{
        hwCtxId,
        ctxFlags,
        static_cast<uint32_t>(ttbr0Val & 0xFFFFFFFFULL),
        static_cast<uint32_t>(ttbr0Val >> 32),
        static_cast<uint32_t>(asid),
        smmuCb,
    }};
}

inline constexpr bool isValidTtbr0Range(uint64_t va, uint64_t bytes) {
    return bytes != 0 &&
           ((va | bytes) & kPageMask) == 0 &&
           va >= kTtbr0VaStart &&
           va < kTtbr0VaEnd &&
           bytes <= (kTtbr0VaEnd - va);
}

inline constexpr bool isValidTtbr1Range(uint64_t va, uint64_t bytes) {
    if (bytes == 0 || ((va | bytes) & kPageMask) != 0 || va < kTtbr1VaStart) {
        return false;
    }
    const uint64_t off = va - kTtbr1VaStart;
    return bytes <= (kTtbr0VaEnd - off); // Both windows are 512 GiB (1 << 39)
}

inline constexpr bool crosses4GiB(uint64_t va, uint64_t bytes) {
    if (bytes == 0 || va > UINT64_MAX - bytes) {
        return true;
    }
    return (va >> 32) != ((va + bytes - 1ULL) >> 32);
}

} // namespace a830::smmu
