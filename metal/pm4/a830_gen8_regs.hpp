// SPDX-License-Identifier: MIT
//
// a830_gen8_regs.hpp -- Verified Qualcomm SM8750 Adreno 830v2 (0x44050001 / Gen8 / A8XX)
// hardware register addresses, bitfield encoders, Compute (CP_EXEC_CS) emitters,
// and silicon-verified A2D Blit/UBWC 5.0 emitters.
//
// Every register offset and bitfield position is verified directly against
// upstream Mesa 26.3.3 (`src/freedreno/registers/adreno/a6xx.xml` & `adreno_pm4.xml`)
// and real REDMI K90 silicon bring-up (Stage 1..4).
#pragma once

#include "pm4_a830.hpp"
#if __has_include("a830_pm4/a830_hw_regs.h")
#include "a830_pm4/a830_hw_regs.h"
#elif __has_include("include/a830_pm4/a830_hw_regs.h")
#include "include/a830_pm4/a830_hw_regs.h"
#else
#include "a830_hw_regs.h"
#endif

#include <stdint.h>
#include <stddef.h>

namespace a830::gen8 {

// =========================================================================
// 1. Verified A8XX Hardware Register Offsets (DWORD indices for PKT4)
// =========================================================================
namespace reg {

// ---- GRAS / RB / VPC / PC / VFD (A8XX verified) ----
inline constexpr uint32_t kGrasClCntl                = A830_REG_GRAS_CL_CNTL; // A8XX
inline constexpr uint32_t kGrasClVportXOffset        = 0x8100u; // 6 floats: XScale,XOff,YScale,YOff,ZScale,ZOff
inline constexpr uint32_t kGrasScScreenScissorTl     = 0x8110u; // TL + BR
inline constexpr uint32_t kGrasScWindowScissorTl     = A830_REG_GRAS_SC_WINDOW_SCISSOR_TL; // A8XX (was 0x80f0 on A6XX/A7XX)
inline constexpr uint32_t kGrasBinFoveatFdmOffset0   = 0x80b0u; // A8XX init magic

inline constexpr uint32_t kRbMrt0BufInfo             = 0x8820u; // stride 8 per MRT
inline constexpr uint32_t kRbWindowOffset            = A830_REG_A6XX_RB_WINDOW_OFFSET;
inline constexpr uint32_t kRbResolveOperation        = A830_REG_A6XX_RB_RESOLVE_OPERATION;
inline constexpr uint32_t kRbMrt0GmemDimension       = A830_REG_RB_MRT_GMEM_DIMENSION(0); // A8XX
inline constexpr uint32_t kRbCcuCntl                 = 0x8e07u; // A7XX-/A8XX

inline constexpr uint32_t kVpcSoCntl                 = A830_REG_VPC_SO_CNTL; // A8XX
inline constexpr uint32_t kPcModeCntl                = 0x9801u; // A8XX
inline constexpr uint32_t kPcDgenRastCntl            = A830_REG_PC_DGEN_RAST_CNTL; // A8XX (32768 dgen tri quirk -> LINES=1)

inline constexpr uint32_t kVfdCntl0                  = A830_REG_A6XX_VFD_CNTL_0;
inline constexpr uint32_t kVfdFetchInstrBase         = A830_REG_A6XX_VFD_FETCH_INSTR_INSTR(0); // stride 2

// ---- SP Compute (A8XX verified against Mesa 26.3.3 a6xx.xml) ----
inline constexpr uint32_t kSpCsCntl0                 = A830_REG_A6XX_SP_CS_CNTL_0;
inline constexpr uint32_t kSpCsCntl1                 = A830_REG_A6XX_SP_CS_CNTL_1;
inline constexpr uint32_t kSpCsProgramCounterOffset  = A830_REG_A6XX_SP_CS_PROGRAM_COUNTER_OFFSET;
inline constexpr uint32_t kSpCsBaseLo                = A830_REG_A6XX_SP_CS_BASE; // 64-bit, 128B aligned!
inline constexpr uint32_t kSpCsBaseHi                = A830_REG_A6XX_SP_CS_BASE + 1u;
inline constexpr uint32_t kSpCsPvtMemParam           = A830_REG_A6XX_SP_CS_PVT_MEM_PARAM;
inline constexpr uint32_t kSpCsPvtMemBaseLo          = A830_REG_A6XX_SP_CS_PVT_MEM_BASE; // 64-bit, 32B aligned
inline constexpr uint32_t kSpCsPvtMemBaseHi          = A830_REG_A6XX_SP_CS_PVT_MEM_BASE + 1u;
inline constexpr uint32_t kSpCsPvtMemSize            = A830_REG_A6XX_SP_CS_PVT_MEM_SIZE;
inline constexpr uint32_t kSpCsConfig                = A830_REG_A6XX_SP_CS_CONFIG;
inline constexpr uint32_t kSpCsInstrSize             = A830_REG_A6XX_SP_CS_INSTR_SIZE; // instrlen in 128B units
inline constexpr uint32_t kSpCsPvtMemStackOffset     = A830_REG_A6XX_SP_CS_PVT_MEM_STACK_OFFSET;
inline constexpr uint32_t kSpCsHysteresis            = A830_REG_SP_CS_HYSTERESIS;
inline constexpr uint32_t kSpCsBindlessInvalidate    = PM4_A830_REG_SP_CS_BINDLESS_INVALIDATE;
inline constexpr uint32_t kSpCsWieCntl0              = A830_REG_A6XX_SP_CS_WIE_CNTL_0; // wgid, wgsize, wgoffset, localid
inline constexpr uint32_t kSpCsWieCntl1              = A830_REG_A7XX_SP_CS_WIE_CNTL_1; // linearlocalid, threadsize, rastorder
inline constexpr uint32_t kSpCsVgsCntl               = A830_REG_A7XX_SP_CS_VGS_CNTL; // A7XX-/A8XX = 0
inline constexpr uint32_t kSpPsWaveCntl              = A830_REG_SP_PS_WAVE_CNTL; // A8XX
inline constexpr uint32_t kSpCsConstConfig           = A830_REG_A7XX_SP_CS_CONST_CONFIG; // A7XX-/A8XX (constlen, enabled)
inline constexpr uint32_t kSpCsNdrange0              = A830_REG_A7XX_SP_CS_NDRANGE_0; // A7XX-/A8XX: dim, localsize xyz-1
inline constexpr uint32_t kSpCsNdrange1              = A830_REG_A7XX_SP_CS_NDRANGE_1; // globalsize_x
inline constexpr uint32_t kSpCsNdrange2              = A830_REG_A7XX_SP_CS_NDRANGE_2; // globaloff_x
inline constexpr uint32_t kSpCsNdrange3              = A830_REG_A7XX_SP_CS_NDRANGE_3; // globalsize_y
inline constexpr uint32_t kSpCsNdrange4              = A830_REG_A7XX_SP_CS_NDRANGE_4; // globaloff_y
inline constexpr uint32_t kSpCsNdrange5              = A830_REG_A7XX_SP_CS_NDRANGE_5; // globalsize_z
inline constexpr uint32_t kSpCsNdrange6              = A830_REG_A7XX_SP_CS_NDRANGE_6; // globaloff_z
inline constexpr uint32_t kSpCsWgeCntl               = A830_REG_A7XX_SP_CS_WGE_CNTL; // A7XX-/A8XX
inline constexpr uint32_t kSpCsKernelGroupX          = A830_REG_A7XX_SP_CS_KERNEL_GROUP_X; // A7XX-/A8XX
inline constexpr uint32_t kSpCsKernelGroupY          = A830_REG_A7XX_SP_CS_KERNEL_GROUP_Y;
inline constexpr uint32_t kSpCsKernelGroupZ          = A830_REG_A7XX_SP_CS_KERNEL_GROUP_Z;
inline constexpr uint32_t kSpCsNdrange7              = A830_REG_A7XX_SP_CS_NDRANGE_7; // A7XX-/A8XX: last localsize xyz-1
inline constexpr uint32_t kSpCsBindlessBase0         = A830_REG_A7XX_SP_CS_BINDLESS_BASE(0); // 8 slots, stride 2

inline constexpr uint32_t kSpModeCntl                = A830_REG_A6XX_SP_MODE_CNTL;
inline constexpr uint32_t kSpUpdateCntl              = A830_REG_SP_UPDATE_CNTL; // A8XX: bits 0..5 = VS..CS_STATE

// ---- A2D 2D Blit / UBWC 5.0 Engine (Silicon-verified on REDMI K90 Stage 4) ----
inline constexpr uint32_t kGrasA2dBlitCntl           = A830_REG_GRAS_A2D_BLT_CNTL; // A8XX GRAS_A2D_BLT_CNTL (was 0x8400 on A6XX)
inline constexpr uint32_t kGrasA2dSrcXMin            = A830_REG_GRAS_A2D_SRC_XMIN; // A8XX GRAS_A2D_SRC_XMIN..YMAX (0x8501..0x8504)
inline constexpr uint32_t kGrasA2dSrcXMax            = A830_REG_GRAS_A2D_SRC_XMAX;
inline constexpr uint32_t kGrasA2dSrcYMin            = A830_REG_GRAS_A2D_SRC_YMIN;
inline constexpr uint32_t kGrasA2dSrcYMax            = A830_REG_GRAS_A2D_SRC_YMAX;
inline constexpr uint32_t kGrasA2dDestTl             = A830_REG_GRAS_A2D_DEST_TL; // A8XX GRAS_A2D_DEST_TL
inline constexpr uint32_t kGrasA2dDestBr             = A830_REG_GRAS_A2D_DEST_BR; // A8XX GRAS_A2D_DEST_BR
inline constexpr uint32_t kRbA2dBlitCntl             = A830_REG_A6XX_RB_A2D_BLT_CNTL; // RB_A2D_BLT_CNTL (+0x1 PIXEL_CNTL)
inline constexpr uint32_t kRbA2dDestInfo             = A830_REG_A6XX_RB_A2D_DEST_BUFFER_INFO; // RB_A2D_DEST_BUFFER_INFO (0x8c17..0x8c1a)
inline constexpr uint32_t kRbA2dDestLo               = A830_REG_A6XX_RB_A2D_DEST_BUFFER_BASE; // RB_A2D_DEST_BUFFER_BASE lo
inline constexpr uint32_t kRbA2dDestStride           = A830_REG_A6XX_RB_A2D_DEST_BUFFER_PITCH; // RB_A2D_DEST_BUFFER_PITCH (bytes >> 6)
inline constexpr uint32_t kRbA2dDestFlagLo           = A830_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE; // RB_A2D_DEST_FLAG_BUFFER_BASE lo
inline constexpr uint32_t kRbA2dDestFlagPitch        = A830_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE + 2u; // RB_A2D_DEST_FLAG_BUFFER_PITCH
inline constexpr uint32_t kRbA2dSrcSolidC0           = A830_REG_A6XX_RB_A2D_CLEAR_COLOR_DW0; // RB_A2D_CLEAR_COLOR_DW0 (4 regs per-channel)
inline constexpr uint32_t kSpA2dOutputInfo           = A830_REG_A7XX_SP_A2D_OUTPUT_INFO; // A7XX/A8XX SP_A2D_OUTPUT_INFO
inline constexpr uint32_t kTpl1A2dBlitCntl           = A830_REG_TPL1_A2D_BLT_CNTL; // A7XX/A8XX TPL1_A2D_BLT_CNTL (TYPE bits 29..31)
inline constexpr uint32_t kSpPs2dSrcInfo             = 0xb4c0u;
inline constexpr uint32_t kSpPs2dSrcSize             = 0xb4c1u;
inline constexpr uint32_t kSpPs2dSrcLo               = 0xb4c2u;
inline constexpr uint32_t kSpPs2dSrcPitch            = 0xb4c4u;
inline constexpr uint32_t kSpPs2dSrcFlagLo           = 0xb4d1u;
inline constexpr uint32_t kSpPs2dSrcFlagPitch        = 0xb4d3u;

} // namespace reg

// =========================================================================
// 2. A8XX CP_LOAD_STATE6 & VGT Event Constants (Mesa 26.3.3 Verified)
// =========================================================================
enum StateBlock : uint32_t {
    kSbVsTex    = A830_SB6_VS_TEX,
    kSbFsTex    = A830_SB6_FS_TEX,
    kSbCsTex    = A830_SB6_CS_TEX,
    kSbVsShader = A830_SB6_VS_SHADER,
    kSbFsShader = A830_SB6_FS_SHADER,
    kSbCsShader = A830_SB6_CS_SHADER,
    kSbUav      = A830_SB6_UAV,
    kSbCsUav    = A830_SB6_CS_UAV,
};

enum StateType : uint32_t {
    kStShader    = A830_ST6_SHADER,
    kStConstants = A830_ST6_CONSTANTS,
    kStUbo       = A830_ST6_UBO,
    kStUav       = A830_ST6_UAV,
};

enum StateSrc : uint32_t {
    kSsDirect   = A830_SS6_DIRECT,
    kSsBindless = A830_SS6_BINDLESS,
    kSsIndirect = A830_SS6_INDIRECT,
    kSsUbo      = A830_SS6_UBO,
};

// A7XX-/A8XX VGT event codes (for CP_EVENT_WRITE7)
enum A8Event : uint32_t {
    kA8EvDummy             = A830_EV_DUMMY_EVENT,
    kA8EvCacheFlushTs      = 0x04u,
    kA8EvCcuInvDepth       = A830_EV_CCU_INVALIDATE_DEPTH,
    kA8EvCcuInvColor       = A830_EV_CCU_INVALIDATE_COLOR,
    kA8EvCcuResolveClean   = A830_EV_CCU_RESOLVE_CLEAN,
    kA8EvCchFastClearClean = 0x1bu, // A8XX-specific!
    kA8EvCcuFlushColor     = A830_EV_CCU_FLUSH_COLOR,
    kA8EvCcuCleanColor     = A830_EV_CCU_CLEAN_COLOR,
    kA8EvCacheClean        = A830_EV_CACHE_CLEAN, // A7XX-/A8XX UCHE clean
    kA8EvCacheFlush7       = A830_EV_CACHE_FLUSH7, // A7XX-/A8XX UCHE flush+inv
    kA8EvCacheInvalidate7  = A830_EV_CACHE_INVALIDATE7, // A7XX-/A8XX UCHE invalidate
};

// Invalid ir3 regid sentinel: regid(63, 0) = 252 (0xFC)
inline constexpr uint32_t kInvalidRegId = (63u << 2);

// Adreno 830 Gen8 bindless descriptor size encoding (a6xx.xml:4213-4220: NEVER 2 for 64B!)
inline constexpr uint32_t kBindlessDesc16B = PM4_A830_BINDLESS_DESC_16B;
inline constexpr uint32_t kBindlessDesc64B = PM4_A830_BINDLESS_DESC_64B;
inline constexpr uint64_t kGen8MaxSsboBytes = 2147483648ULL; // 2 GiB (Errata #6)

// Pack A8XX 16-dword UBO descriptor (DW0..1 = A6XX_UBO, DW2..15 = 0).
inline bool packA830UboDescriptor(uint64_t gpuIova, uint64_t sizeBytes, uint32_t outDw[16]) {
    if (!outDw || gpuIova == 0ULL || (gpuIova & 0xFULL) != 0ULL || sizeBytes == 0ULL) {
        return false;
    }
    for (uint32_t i = 0; i < 16u; ++i) outDw[i] = 0u;
    const uint64_t vec4s64 = (sizeBytes + 15ULL) / 16ULL;
    const uint32_t vec4s   = (vec4s64 > 0x7FFFULL) ? 0x7FFFu : static_cast<uint32_t>(vec4s64);
    outDw[0] = static_cast<uint32_t>(gpuIova & 0xFFFFFFFFULL);
    outDw[1] = (static_cast<uint32_t>(gpuIova >> 32) & 0x1FFFFu) | (vec4s << 17);
    return true;
}

// Pack A8XX 16-dword SSBO descriptor (Gen8 Errata #6: FMT6_16_UINT = 0x18, <= 2 GiB, DW4..15 = 0).
// FMT6_16_UINT requires 2-byte alignment (matching graphics descriptors_a830.cpp).
inline bool packA830SsboDescriptor(uint64_t gpuIova, uint64_t sizeBytes, uint32_t outDw[16]) {
    if (!outDw || gpuIova == 0ULL || sizeBytes == 0ULL ||
        sizeBytes > kGen8MaxSsboBytes || (gpuIova & 1ULL) != 0ULL) {
        return false;
    }
    for (uint32_t i = 0; i < 16u; ++i) outDw[i] = 0u;
    const uint64_t numElems = (sizeBytes + 1ULL) / 2ULL; // 16-bit elements
    outDw[0] = static_cast<uint32_t>(gpuIova & 0xFFFFFFFFULL);
    outDw[1] = (static_cast<uint32_t>(gpuIova >> 32) & 0x1FFFFu) |
               (4u << 17) | // A6XX_TEX_BUFFER
               (1u << 20);  // STRUCTSIZETEXELS = 1
    outDw[2] = static_cast<uint32_t>(numElems);
    outDw[3] = (0x18u) |    // FMT6_16_UINT
               (3u << 10) | // A8XX_SWIZ_X
               (4u << 13) | // A8XX_SWIZ_Y
               (5u << 16) | // A8XX_SWIZ_Z
               (6u << 19);  // A8XX_SWIZ_W
    return true;
}

// =========================================================================
// 3. Real Adreno 830v2 Gen8 Compute Pipeline & Dispatch Emitters
// =========================================================================
struct ComputePipelineHwDesc {
    uint64_t shaderIova         = 0ULL; // Must be 128-byte aligned!
    uint32_t instrlenBlocks     = 0u;   // 128-byte blocks (v->instrlen)
    uint32_t constlenVec4s      = 0u;   // v->constlen (vec4 units)
    uint32_t maxFullReg         = 0u;   // v->info.max_reg (0-based; hw takes +1)
    uint32_t maxHalfReg         = 0u;   // v->info.max_half_reg (0-based; hw takes +1)
    uint32_t branchstack        = 0u;   // ir3_shader_branchstack_hw(v)
    uint32_t sharedBytes        = 0u;   // v->shared_size
    uint32_t localIdRegId       = kInvalidRegId;
    uint32_t wgIdRegId          = kInvalidRegId;
    uint32_t wgSizeConstId      = kInvalidRegId;
    uint32_t wgOffsetConstId    = kInvalidRegId;
    uint32_t linearLocalIdRegId = kInvalidRegId;
    uint64_t pvtMemIova         = 0ULL; // 32-byte aligned (0 if no spill)
    uint32_t pvtMemPerFiber     = 0u;   // bytes/512
    uint32_t pvtMemPerSp        = 0u;   // bytes/4096
    uint32_t bindlessMask       = 0u;   // bitmask of SP_CS_BINDLESS_BASE[0..3] used
    uint32_t nTex               = 0u;
    uint32_t nSamp              = 0u;
    uint32_t nUav               = 0u;
    bool     earlyPreamble      = false;
    bool     mergedRegs         = true;
    bool     pvtMemPerWave      = false;
    bool     forceLinearDisp    = false;
    bool     roundRobinMode     = false;
};

// Encode A8XX SP_CS_CNTL_0 (0xa9b0):
//   Note: Adreno 830 has supports_double_threadsize = false, so hardware
//   SP_CS_CNTL_0.THREADSIZE MUST be THREAD128 (1) per Mesa tu_shader.cc:2296!
inline constexpr uint32_t packSpCsCntl0(const ComputePipelineHwDesc &d) {
    const uint32_t halfFoot = (d.maxHalfReg + 1u) & 0x3Fu;
    const uint32_t fullFoot = (d.maxFullReg + 1u) & 0x3Fu;
    const uint32_t brStack  = d.branchstack & 0x7Fu;
    return (halfFoot << 1) |
           (fullFoot << 7) |
           (brStack  << 13) |
           (1u       << 20) | // THREAD128 (mandatory on A830 where supports_double_threadsize=false)
           (d.roundRobinMode ? (1u << 22) : 0u) |
           (d.earlyPreamble  ? (1u << 23) : 0u) |
           (d.mergedRegs     ? (1u << 31) : 0u);
}

inline constexpr uint32_t packSpCsCntl1(uint32_t sharedBytes, uint32_t constlenVec4s) {
    // Mesa tu_shader.cc:2456 & a6xx.xml:4127-4130: HW enables (SHARED_SIZE + 1) KiB (0 means 32 KiB),
    // so 0..2048B encodes to 1 (2 KiB) and (sharedBytes - 1) / 1024 KiB above 2 KiB, clamped to 31 (32 KiB).
    const uint32_t rawKb    = (sharedBytes > 2048u) ? ((sharedBytes - 1u) / 1024u) : 1u;
    const uint32_t sharedKb = (rawKb > 31u) ? 31u : rawKb;
    const uint32_t constMode =
        (constlenVec4s > 256u) ? 3u :
        (constlenVec4s > 192u) ? 2u :
        (constlenVec4s > 128u) ? 1u : 0u;
    return (sharedKb & 0x1Fu) | ((constMode & 0x3u) << 5);
}

inline constexpr uint32_t packSpCsConstConfig(uint32_t constlenVec4s, bool enabled) {
    const uint32_t aligned = (constlenVec4s + 3u) & ~3u;
    return (((aligned >> 2) & 0xFFu) << 0) |
           (enabled ? ((1u << 8) | (1u << 9)) : 0u); // ENABLED | READ_IMM_SHARED_CONSTS
}

inline constexpr uint32_t packSpCsConfig(bool enabled,
                                         uint32_t nTex,
                                         uint32_t nSamp,
                                         uint32_t nUav,
                                         uint32_t bindlessMask) {
    return (bindlessMask & 0xFu) |
           (enabled ? (1u << 8) : 0u) |
           ((nTex  & 0xFFu) << 9) |
           ((nSamp & 0x1Fu) << 17) |
           ((nUav  & 0x7Fu) << 22);
}

// Emit one-time minimal A8XX compute context preamble (safe to run at top of IB1).
inline void emitA830ComputeContextInit(pm4::Pm4Writer &w) {
    w.emitReg(reg::kSpModeCntl, 0x00000005u); // GL_DEMOTE=0x5 (Mesa A8xx default)
    w.emitReg(reg::kSpUpdateCntl, (1u << 5)); // CS_STATE dirty
}

// Bind a 64B-stride bindless descriptor table to SP_CS_BINDLESS_BASE[slot] and invalidate.
// NOTE (Gen8): NEVER write SP_UPDATE_CNTL here; doing so wipes pending CP_LOAD_STATE6 loads!
inline bool emitA830ComputeBindlessBase(pm4::Pm4Writer &w, uint32_t slot, uint64_t descTableIova) {
    if (slot >= 8u || (descTableIova != 0ULL && (descTableIova & 0x3FULL) != 0ULL)) {
        return false;
    }
    const uint64_t encoded = (descTableIova != 0ULL)
        ? ((descTableIova & ~3ULL) | static_cast<uint64_t>(kBindlessDesc64B))
        : 0ULL;
    w.emitReg64(reg::kSpCsBindlessBase0 + 2u * slot, encoded);
    w.emitReg(reg::kSpCsBindlessInvalidate, 1u);
    return !w.overflowed();
}

// Bind a direct ST6_UBO descriptor (e.g. ir3 embedded constant_data_offset UBO) to CS stage.
inline bool emitA830ComputeUboDesc(pm4::Pm4Writer &w,
                                   uint32_t uboIdx,
                                   uint64_t uboIova,
                                   uint64_t sizeBytes) {
    if (uboIova == 0ULL || (uboIova & 0xFULL) != 0ULL || sizeBytes == 0ULL) return false;
    uint32_t uboDw[16]{};
    if (!packA830UboDescriptor(uboIova, sizeBytes, uboDw)) return false;
    if (!w.reserve(6u)) return false;
    const uint32_t dw0 = (uboIdx & 0x3FFFu) |
                         (static_cast<uint32_t>(kStUbo)      << 14) |
                         (static_cast<uint32_t>(kSsDirect)   << 16) |
                         (static_cast<uint32_t>(kSbCsShader) << 18) |
                         (1u                                 << 22);
    w.emitRaw(pm4::pkt7Header(pm4::kCpLoadState6Frag, 5u));
    w.emitRaw(dw0);
    w.emitRaw(0u);
    w.emitRaw(0u);
    w.emitRaw(uboDw[0]);
    w.emitRaw(uboDw[1]);
    return !w.overflowed();
}

// Emit full Adreno 830v2 Gen8 compute pipeline state into IB1 (or pre-baked PSO BO).
inline bool emitA830ComputePipeline(pm4::Pm4Writer &w, const ComputePipelineHwDesc &d) {
    if (d.shaderIova == 0ULL || (d.shaderIova & 0x7FULL) != 0ULL || d.instrlenBlocks == 0u) {
        return false;
    }

    // 1. Mark CS state update & enable compute shader stage
    w.emitReg(reg::kSpUpdateCntl, (1u << 5)); // CS_STATE = 1
    w.emitReg(reg::kSpCsConstConfig, packSpCsConstConfig(d.constlenVec4s, true));
    w.emitReg(reg::kSpCsConfig, packSpCsConfig(true, d.nTex, d.nSamp, d.nUav, d.bindlessMask));

    // 2. Program SP_CS_CNTL_0..SP_CS_HYSTERESIS
    w.emitReg(reg::kSpCsCntl0, packSpCsCntl0(d));
    w.emitReg(reg::kSpCsCntl1, packSpCsCntl1(d.sharedBytes, d.constlenVec4s));
    w.emitReg(reg::kSpCsProgramCounterOffset, 0u);
    w.emitReg64(reg::kSpCsBaseLo, d.shaderIova);
    w.emitReg(reg::kSpCsInstrSize, d.instrlenBlocks);

    // 3. Private memory (spill/scratch)
    const bool hasPvt = (d.pvtMemIova != 0ULL && d.pvtMemPerSp != 0u);
    w.emitReg(reg::kSpCsPvtMemParam, hasPvt ? ((d.pvtMemPerFiber >> 9) & 0xFFu) : 0u);
    w.emitReg64(reg::kSpCsPvtMemBaseLo, hasPvt ? d.pvtMemIova : 0ULL);
    w.emitReg(reg::kSpCsPvtMemSize,
              hasPvt ? (((d.pvtMemPerSp >> 12) & 0x3FFFFu) | (d.pvtMemPerWave ? (1u << 31) : 0u)) : 0u);
    w.emitReg(reg::kSpCsPvtMemStackOffset, hasPvt ? ((d.pvtMemPerSp >> 11) & 0x7FFFFu) : 0u);
    w.emitReg(reg::kSpCsVgsCntl, 0u);

    // 4. Workgroup / local invocation sysval register mapping (A8XX WIE + WGE)
    // Note: WORKITEMRASTORDER_LINEAR = 0, WORKITEMRASTORDER_TILED = 1 (bit 15).
    const uint32_t wie0 = (d.wgIdRegId & 0xFFu) |
                          ((d.wgSizeConstId & 0xFFu) << 8) |
                          ((d.wgOffsetConstId & 0xFFu) << 16) |
                          ((d.localIdRegId & 0xFFu) << 24);
    const uint32_t wie1 = (d.linearLocalIdRegId & 0xFFu) |
                          (1u << 8); // THREAD128 on A830, LINEAR workitem rasterization order (0)
    w.emitReg(reg::kSpPsWaveCntl, 0u);
    w.emitReg(reg::kSpCsWieCntl0, wie0);
    w.emitReg(reg::kSpCsWieCntl1, wie1);
    w.emitReg(reg::kSpCsHysteresis, 0u);

    // Also mirror linear local id / threadsize in WGE_CNTL (0xa9db)
    const uint32_t wge = (d.linearLocalIdRegId & 0xFFu) | (1u << 9) | (4u << 20) | (4u << 26);
    w.emitReg(reg::kSpCsWgeCntl, wge);

    return !w.overflowed();
}

// Upload inline constant dwords directly to SP_CS constant RAM via CP_LOAD_STATE6_FRAG.
// `dstVec4Offset` is in vec4 (4-dword) units; `numDwords` will be padded to a multiple of 4.
inline bool emitA830ComputePushConstants(pm4::Pm4Writer &w,
                                         uint32_t dstVec4Offset,
                                         const uint32_t *dwords,
                                         uint32_t numDwords) {
    if (!dwords || numDwords == 0u) return true;
    const uint32_t numVec4 = (numDwords + 3u) / 4u;
    const uint32_t paddedDwords = numVec4 * 4u;
    if (numVec4 > 256u) return false;

    const uint32_t pktPayload = 3u + paddedDwords;
    if (!w.reserve(1u + pktPayload)) return false;

    // CP_LOAD_STATE6_FRAG (0x34):
    //   dw0: DST_OFF[0..13] | STATE_TYPE[14..15]=ST6_CONSTANTS(1) |
    //        STATE_SRC[16..17]=SS6_DIRECT(0) | STATE_BLOCK[18..21]=SB6_CS_SHADER(13) |
    //        NUM_UNIT[22..31]=numVec4
    //   dw1, dw2: EXT_SRC_ADDR = 0 (unused for SS6_DIRECT)
    const uint32_t dw0 = (dstVec4Offset & 0x3FFFu) |
                         (static_cast<uint32_t>(kStConstants) << 14) |
                         (static_cast<uint32_t>(kSsDirect)    << 16) |
                         (static_cast<uint32_t>(kSbCsShader)  << 18) |
                         ((numVec4 & 0x3FFu)                  << 22);
    w.emitRaw(pm4::pkt7Header(pm4::kCpLoadState6Frag, pktPayload));
    w.emitRaw(dw0);
    w.emitRaw(0u);
    w.emitRaw(0u);
    for (uint32_t i = 0; i < paddedDwords; ++i) {
        w.emitRaw(i < numDwords ? dwords[i] : 0u);
    }
    return !w.overflowed();
}

// Emit real Adreno 830v2 A8XX compute grid dispatch (supports both uniform and non-uniform last group).
inline bool emitA830ComputeDispatchNonUniform(pm4::Pm4Writer &w,
                                              uint32_t groupsX, uint32_t groupsY, uint32_t groupsZ,
                                              uint32_t localX,  uint32_t localY,  uint32_t localZ,
                                              uint32_t lastX,   uint32_t lastY,   uint32_t lastZ) {
    if (groupsX == 0u || groupsY == 0u || groupsZ == 0u ||
        localX == 0u  || localY == 0u  || localZ == 0u ||
        lastX == 0u   || lastY == 0u   || lastZ == 0u ||
        localX > 1024u || localY > 1024u || localZ > 1024u) {
        return false;
    }

    w.emitSetMarker(pm4::kMarkerCompute); // RM6_COMPUTE = 8!

    const uint32_t nd0 = 3u | // kerneldim = 3
                         (((localX - 1u) & 0x3FFu) << 2) |
                         (((localY - 1u) & 0x3FFu) << 12) |
                         (((localZ - 1u) & 0x3FFu) << 22);
    const uint32_t nd7 = (((lastX - 1u) & 0x3FFu) << 2) |
                         (((lastY - 1u) & 0x3FFu) << 12) |
                         (((lastZ - 1u) & 0x3FFu) << 22);

    const uint32_t gsx = (groupsX - 1u) * localX + lastX;
    const uint32_t gsy = (groupsY - 1u) * localY + lastY;
    const uint32_t gsz = (groupsZ - 1u) * localZ + lastZ;
    const uint32_t ndRegs[7] = {
        nd0,
        gsx, 0u,
        gsy, 0u,
        gsz, 0u,
    };
    w.emitRegs(reg::kSpCsNdrange0, ndRegs, 7u);
    w.emitReg(reg::kSpCsNdrange7, nd7);

    const uint32_t grpRegs[3] = { groupsX, groupsY, groupsZ };
    w.emitRegs(reg::kSpCsKernelGroupX, grpRegs, 3u);

    w.emitDispatchCompute(groupsX, groupsY, groupsZ);
    return !w.overflowed();
}

inline bool emitA830ComputeDispatch(pm4::Pm4Writer &w,
                                    uint32_t groupsX, uint32_t groupsY, uint32_t groupsZ,
                                    uint32_t localX,  uint32_t localY,  uint32_t localZ) {
    return emitA830ComputeDispatchNonUniform(w, groupsX, groupsY, groupsZ,
                                             localX, localY, localZ,
                                             localX, localY, localZ);
}

// Emit real Adreno 830v2 A8XX indirect compute dispatch (CP_EXEC_CS_INDIRECT).
// Indirect buffer at `indirectIova` contains {uint32_t threadgroupsPerGrid[3]} (12 bytes, 4B aligned).
inline bool emitA830ComputeDispatchIndirect(pm4::Pm4Writer &w,
                                            uint64_t indirectIova,
                                            uint32_t localX, uint32_t localY, uint32_t localZ,
                                            bool skipFlush = false) {
    if (indirectIova == 0ULL || (indirectIova & 3ULL) != 0ULL ||
        localX == 0u || localY == 0u || localZ == 0u ||
        localX > 1024u || localY > 1024u || localZ > 64u ||
        static_cast<uint64_t>(localX) * static_cast<uint64_t>(localY) * static_cast<uint64_t>(localZ) > 1024ULL) {
        return false;
    }
    // Ensure CP ME sees any prior GPU writes to the indirect dispatch buffer
    // (skipped when caller already flushed for indirect driver_params upload).
    if (!skipFlush) {
        w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
        w.emitRaw(static_cast<uint32_t>(kA8EvCacheClean));
        w.emitWaitForIdle();
        w.emitWaitForMe();
    }

    w.emitSetMarker(pm4::kMarkerCompute); // RM6_COMPUTE = 8!

    const uint32_t nd0 = 3u | // kerneldim = 3
                         (((localX - 1u) & 0x3FFu) << 2) |
                         (((localY - 1u) & 0x3FFu) << 12) |
                         (((localZ - 1u) & 0x3FFu) << 22);
    const uint32_t nd7 = (((localX - 1u) & 0x3FFu) << 2) |
                         (((localY - 1u) & 0x3FFu) << 12) |
                         (((localZ - 1u) & 0x3FFu) << 22);
    w.emitReg(reg::kSpCsNdrange0, nd0);
    w.emitReg(reg::kSpCsNdrange7, nd7);
    w.emitDispatchComputeIndirect(indirectIova, localX, localY, localZ);
    return !w.overflowed();
}

// Clean & flush UCHE cache after compute writes so CPU / DPU sees updated DRAM bytes.
inline void emitA830ComputeFlush(pm4::Pm4Writer &w) {
    w.emitWaitForIdle();
    // CP_EVENT_WRITE7(CACHE_CLEAN = 0x31) + CP_EVENT_WRITE7(CACHE_INVALIDATE7 = 0x33)
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCacheClean));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCacheInvalidate7));
    w.emitWaitForIdle();
}

// =========================================================================
// 4. Silicon-Verified Adreno 830v2 A2D Blit / UBWC 5.0 Emitters
//    (Proven 0-error on K90 Stage 4: 49,856 tiles, vig0/vig1_ubwc_err=0)
// =========================================================================
inline void emitA830A2dSolidColor(pm4::Pm4Writer &w,
                                  uint64_t dstIova,
                                  uint32_t width, uint32_t height,
                                  uint32_t dstPixOffset, uint32_t dstPixStride,
                                  uint32_t dstFlagStride, bool dstUbwc5,
                                  uint32_t rgba0, uint32_t rgba1, uint32_t rgba2, uint32_t rgba3) {
    if (width == 0u || height == 0u || (dstPixStride & 63u) != 0u || !w.reserve(80u)) return;
    // Mesa fd6_blitter.cc / a830_pm4_encoder.c emit_clear_2d_raw_ex (a6xx.xml:2170,2800-2827):
    // FMT6_8_8_8_8_UNORM = 0x30; SOLID_COLOR = bit7; COLOR_FORMAT = [15:8]; MASK = [23:20] = 0xF;
    // IFMT = [26:24] = R2D_UNORM8 (0). DEST_INFO: fmt | (tile << 8) | (swap << 10) | (flags << 12).
    const uint32_t fmt  = 0x30u;
    const uint32_t tile = dstUbwc5 ? 3u /* TILE6_3 */ : 0u /* TILE6_LINEAR */;
    const uint32_t swap = dstUbwc5 ? 0u /* WZYX */ : 1u /* WXYZ */;
    const uint32_t solidCntl = (1u << 7) | (fmt << 8) | (0xFu << 20); // 0x00F03080
    const uint32_t dstInfo   = fmt | (tile << 8) | (swap << 10) | (dstUbwc5 ? (1u << 12) : 0u);
    const uint64_t dstPixIova = dstIova + dstPixOffset;
    const uint32_t flagPitchReg = dstUbwc5
        ? ((dstFlagStride >> 6) | ((dstPixOffset >> 7) << 11))
        : 0u;

    // 1. CCU SYSMEM + window scissor/offsets (matches LinearToUbwc5 prologue for A8XX)
    w.emitRaw(pm4::pkt7Header(A830_CP_THREAD_CONTROL, 1u));
    w.emitRaw(1u /* BR */ | A830_CP_THREAD_CONTROL_CONCURRENT_BIN_DISABLE);
    w.emitWaitForIdle();
    w.emitReg(A830_REG_RB_CCU_CACHE_CNTL, (0xC0u << 16));
    w.emitReg(reg::kRbWindowOffset, 0u);
    w.emitReg(A830_REG_SP_WINDOW_OFFSET, 0u);
    w.emitReg(A830_REG_A6XX_TPL1_WINDOW_OFFSET, 0u);
    w.emitReg(A830_REG_A7XX_TPL1_A2D_WINDOW_OFFSET, 0u);

    // 2. A2D control on GRAS (0x8500), RB (0x8c00), TPL1 (0xb2d2 TYPE=1), SP output (value 0xF180)
    w.emitReg(reg::kGrasA2dBlitCntl, solidCntl);
    w.emitReg(reg::kRbA2dBlitCntl, solidCntl);
    w.emitReg(reg::kRbA2dBlitCntl + 1u, 0u); // RB_A2D_PIXEL_CNTL (0x8c01)
    w.emitReg(reg::kTpl1A2dBlitCntl, (1u << 29)); // TPL1_A2D_BLT_CNTL.TYPE = A6XX_TEX_2D (1)
    w.emitReg(reg::kSpA2dOutputInfo, 0xF180u);   // (0xF << 12) | (0x30 << 3), IFMT_TYPE=0, HALF=0

    // 3. Destination buffer info (0x8c17) + flag buffer info (0x8c20)
    const uint32_t dstRegs[4] = {
        dstInfo,
        static_cast<uint32_t>(dstPixIova & 0xFFFFFFFFu),
        static_cast<uint32_t>(dstPixIova >> 32),
        (dstPixStride >> 6) & 0xFFFFu,
    };
    w.emitRegs(reg::kRbA2dDestInfo, dstRegs, 4u);
    const uint32_t dstFlagRegs[3] = {
        dstUbwc5 ? static_cast<uint32_t>(dstIova & 0xFFFFFFFFu) : 0u,
        dstUbwc5 ? static_cast<uint32_t>(dstIova >> 32) : 0u,
        flagPitchReg,
    };
    w.emitRegs(reg::kRbA2dDestFlagLo, dstFlagRegs, 3u);

    // 4. Clear color DW0..3 at 0x8c2c + destination TL/BR at 0x8505/0x8506 + CP_BLIT(SCALE=3)
    const uint32_t color[4] = { rgba0, rgba1, rgba2, rgba3 };
    w.emitRegs(reg::kRbA2dSrcSolidC0, color, 4u);
    w.emitReg(reg::kGrasA2dDestTl, 0u);
    w.emitReg(reg::kGrasA2dDestBr, ((width - 1u) & 0x3FFFu) | (((height - 1u) & 0x3FFFu) << 16));
    w.emitRaw(pm4::pkt7Header(pm4::kCpBlit, 1u));
    w.emitRaw(3u); // BLIT_OP_SCALE = 3 (adreno_pm4.xml:1752)

    // 5. CCU color flush/clean + UCHE clean/invalidate + WFI so UBWC flags & pixels are visible
    w.emitWaitForIdle();
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCcuFlushColor));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCacheClean));
    w.emitRaw(pm4::pkt7Header(A830_CP_WAIT_MEM_WRITES, 0u));
    w.emitWaitForIdle();
}

// Silicon-verified REDMI K90 Stage 4 Adreno 830v2 A2D Linear -> UBWC 5.0 hardware
// compressor (49,856 / 49,856 tiles proven on SM8750 DPU 12.0 dual-VIG x=603, 0 errors).
inline bool emitA830A2dLinearToUbwc5(pm4::Pm4Writer &w,
                                     uint64_t srcLinearIova,
                                     uint32_t srcLinearPitch,
                                     uint64_t dstUbwcBaseIova,
                                     const a830_surface_layout &lay,
                                     uint32_t width,
                                     uint32_t height) {
    if (!lay.valid || !lay.ubwc || srcLinearIova == 0ULL || dstUbwcBaseIova == 0ULL ||
        width == 0u || height == 0u || srcLinearPitch == 0u) {
        return false;
    }
    if (!w.reserve(64u)) return false;

    // 1. Force BR pipe + SYSMEM CCU (6 CCUs * 128 KiB = 0xC0<<12) + invalidate CCU color
    w.emitRaw(pm4::pkt7Header(A830_CP_THREAD_CONTROL, 1u));
    w.emitRaw(1u /* BR */ | A830_CP_THREAD_CONTROL_CONCURRENT_BIN_DISABLE);
    w.emitWaitForIdle();
    w.emitReg(A830_REG_RB_CCU_CACHE_CNTL, (0xC0u << 16));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCcuInvColor));
    w.emitWaitForIdle();

    // 2. Zero window offsets across RB / SP / TPL1
    w.emitReg(reg::kRbWindowOffset, 0u);
    w.emitReg(A830_REG_SP_WINDOW_OFFSET, 0u);
    w.emitReg(A830_REG_A6XX_TPL1_WINDOW_OFFSET, 0u);
    w.emitReg(A830_REG_A7XX_TPL1_A2D_WINDOW_OFFSET, 0u);

    // 3. Configure A2D control (FMT6_8_8_8_8_UNORM = 0x30, mask = 0xF)
    const uint32_t bltCntl = (0x30u << 8) | (0xFu << 20);
    const uint32_t rbBlit[2] = { bltCntl, 0u };
    w.emitRegs(reg::kRbA2dBlitCntl, rbBlit, 2u);
    w.emitReg(reg::kGrasA2dBlitCntl, bltCntl);
    w.emitReg(reg::kTpl1A2dBlitCntl, (1u << 29)); // TEX_2D
    w.emitReg(reg::kSpA2dOutputInfo, (0x30u << 3) | (0xFu << 12));

    // 4. Source: Linear BGRA8
    const uint32_t srcRegs[5] = {
        0x30u | (0u << 8) | (1u << 10) | (1u << 20) | (1u << 22), // linear BGRA8 swap = WXYZ (1)
        (width & 0x7FFFu) | ((height & 0x7FFFu) << 15),
        static_cast<uint32_t>(srcLinearIova & 0xFFFFFFFFULL),
        static_cast<uint32_t>(srcLinearIova >> 32),
        srcLinearPitch << 3,
    };
    w.emitRegs(A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO, srcRegs, 5u);

    // 5. Destination: UBWC 5.0 BGRA8 (TILE6_3 + FLAGS=1)
    const uint64_t dstPixIova  = dstUbwcBaseIova + lay.pixel_offset;
    const uint64_t dstFlagIova = dstUbwcBaseIova + lay.ubwc_offset;
    const uint32_t dstRegs[4] = {
        0x30u | (3u << 8) | (0u << 10) | (1u << 12),
        static_cast<uint32_t>(dstPixIova & 0xFFFFFFFFULL),
        static_cast<uint32_t>(dstPixIova >> 32),
        lay.pitch >> 6,
    };
    w.emitRegs(reg::kRbA2dDestInfo, dstRegs, 4u);

    const uint32_t flagRegs[3] = {
        static_cast<uint32_t>(dstFlagIova & 0xFFFFFFFFULL),
        static_cast<uint32_t>(dstFlagIova >> 32),
        (lay.ubwc_pitch >> 6) | ((lay.ubwc_layer_size >> 7) << 11),
    };
    w.emitRegs(reg::kRbA2dDestFlagLo, flagRegs, 3u);

    // 6. Coordinates
    const uint32_t coords[6] = {
        0u, (width - 1u) << 8,
        0u, (height - 1u) << 8,
        0u, ((width - 1u) & 0x3FFFu) | (((height - 1u) & 0x3FFFu) << 16),
    };
    w.emitRegs(reg::kGrasA2dSrcXMin, coords, 6u);

    // 7. Execute CP_BLIT(BLIT_OP_SCALE=3) + flush CCU & clean UCHE to DRAM/LLCC
    w.emitRaw(pm4::pkt7Header(pm4::kCpBlit, 1u));
    w.emitRaw(3u);
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCcuFlushColor));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCacheClean));
    w.emitRaw(pm4::pkt7Header(A830_CP_WAIT_MEM_WRITES, 0u));
    w.emitWaitForIdle();
    return !w.overflowed();
}

// Symmetric hardware Adreno 830v2 A2D UBWC 5.0 -> Linear decompressor (zero libc/heap,
// compiles cleanly in XNU C++17 kernel & host C++20 tests). Used by MiniIOSurface::lockCommon
// for on-demand CPU readback coherency without any software UBWC decoder.
// Matches Mesa fd6_blitter.cc / a830_pm4_encoder.c:2634-2743:
//   - UBWC5/TILE6_3 source always uses swap = WZYX (0) with FLAGS = 1.
//   - Linear destination uses swap = WXYZ (1) for BGRA8/BGR10A2 Apple memory byte order.
//   - Full post-sync tail (CCU_RESOLVE_CLEAN + CCU_CLEAN_COLOR + CCU_INVALIDATE_COLOR +
//     CACHE_CLEAN + CACHE_INVALIDATE7 + WMW + WFI) ensures DRAM/LLCC visibility for CPU.
inline bool emitA830A2dUbwc5ToLinear(pm4::Pm4Writer &w,
                                     uint64_t srcUbwcBaseIova,
                                     const a830_surface_layout &lay,
                                     uint64_t dstLinearIova,
                                     uint32_t dstLinearPitch,
                                     uint32_t width,
                                     uint32_t height,
                                     pm4::Ubwc5Format fmt = pm4::Ubwc5Format::Bgra8Unorm) {
    if (!lay.valid || !lay.ubwc || srcUbwcBaseIova == 0ULL || dstLinearIova == 0ULL ||
        width == 0u || height == 0u || dstLinearPitch == 0u ||
        (dstLinearPitch & 63u) != 0u || (srcUbwcBaseIova & 4095ULL) != 0ULL ||
        (dstLinearIova & 63ULL) != 0ULL) {
        return false;
    }
    if (!w.reserve(80u)) return false;

    const bool is10Bit       = (fmt == pm4::Ubwc5Format::Rgba10A2);
    const uint32_t srcHwFmt  = is10Bit ? 0x36u /* FMT6_10_10_10_2_UNORM */
                                       : 0x30u /* FMT6_8_8_8_8_UNORM */;
    const uint32_t dstHwFmt  = is10Bit ? 0x37u /* FMT6_10_10_10_2_UNORM_DEST */
                                       : 0x30u /* FMT6_8_8_8_8_UNORM */;
    const uint32_t r2dIfmt   = is10Bit ? 3u /* A830_R2D_FLOAT16 */ : 0u /* A830_R2D_UNORM8 */;
    const uint32_t spIsF16   = is10Bit ? 1u : 0u;
    const uint32_t linSwap   = 1u; /* A830_SWAP_WXYZ (BGRA / BGR10A2 Apple IOSurface byte order) */

    // 1. Force BR pipe + SYSMEM CCU (6 CCUs * 128 KiB = 0xC0<<16) + invalidate CCU color
    w.emitRaw(pm4::pkt7Header(A830_CP_THREAD_CONTROL, 1u));
    w.emitRaw(1u /* BR */ | A830_CP_THREAD_CONTROL_CONCURRENT_BIN_DISABLE);
    w.emitWaitForIdle();
    w.emitReg(A830_REG_RB_CCU_CACHE_CNTL, (0xC0u << 16));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCcuInvColor));
    w.emitWaitForIdle();

    // 2. Window scissor + zero window offsets across RB / SP / TPL1
    const uint32_t winScissor[2] = {
        0u,
        ((width - 1u) & 0x3FFFu) | (((height - 1u) & 0x3FFFu) << 16),
    };
    w.emitRegs(reg::kGrasScWindowScissorTl, winScissor, 2u);
    w.emitReg(reg::kRbWindowOffset, 0u);
    w.emitReg(A830_REG_SP_WINDOW_OFFSET, 0u);
    w.emitReg(A830_REG_A6XX_TPL1_WINDOW_OFFSET, 0u);
    w.emitReg(A830_REG_A7XX_TPL1_A2D_WINDOW_OFFSET, 0u);

    // 3. Configure A2D control
    const uint32_t bltCntl = (dstHwFmt << 8) | (0xFu << 20) | (r2dIfmt << 24);
    const uint32_t rbBlit[2] = { bltCntl, 0u };
    w.emitRegs(reg::kRbA2dBlitCntl, rbBlit, 2u);
    w.emitReg(reg::kGrasA2dBlitCntl, bltCntl);
    w.emitReg(reg::kTpl1A2dBlitCntl, (1u << 29)); // TEX_2D
    w.emitReg(reg::kSpA2dOutputInfo, spIsF16 | (dstHwFmt << 3) | (0xFu << 12));

    // 4. Source: UBWC 5.0 (TILE6_3=3, SWAP=WZYX=0, FLAGS=1)
    const uint64_t srcPixIova  = srcUbwcBaseIova + lay.pixel_offset;
    const uint64_t srcFlagIova = srcUbwcBaseIova + lay.ubwc_offset;
    const uint32_t srcRegs[5] = {
        srcHwFmt | (3u << 8) | (0u << 10) | (1u << 12) | (1u << 20) | (1u << 22),
        (width & 0x7FFFu) | ((height & 0x7FFFu) << 15),
        static_cast<uint32_t>(srcPixIova & 0xFFFFFFFFULL),
        static_cast<uint32_t>(srcPixIova >> 32),
        ((lay.pitch >> 6) & 0xFFFFu) << 9,
    };
    w.emitRegs(A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO, srcRegs, 5u);

    const uint32_t srcFlagRegs[3] = {
        static_cast<uint32_t>(srcFlagIova & 0xFFFFFFFFULL),
        static_cast<uint32_t>(srcFlagIova >> 32),
        (lay.ubwc_pitch >> 6) & 0xFFu,
    };
    w.emitRegs(A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE, srcFlagRegs, 3u);

    // 5. Destination: Linear (TILE=0, SWAP=WXYZ=1, FLAGS=0)
    const uint32_t dstRegs[4] = {
        dstHwFmt | (0u << 8) | (linSwap << 10),
        static_cast<uint32_t>(dstLinearIova & 0xFFFFFFFFULL),
        static_cast<uint32_t>(dstLinearIova >> 32),
        (dstLinearPitch >> 6) & 0xFFFFu,
    };
    w.emitRegs(reg::kRbA2dDestInfo, dstRegs, 4u);

    const uint32_t dstFlagZero[3] = { 0u, 0u, 0u };
    w.emitRegs(reg::kRbA2dDestFlagLo, dstFlagZero, 3u);

    // 6. Coordinates
    const uint32_t coords[6] = {
        0u, (width - 1u) << 8,
        0u, (height - 1u) << 8,
        0u, ((width - 1u) & 0x3FFFu) | (((height - 1u) & 0x3FFFu) << 16),
    };
    w.emitRegs(reg::kGrasA2dSrcXMin, coords, 6u);

    // 7. Execute CP_BLIT(BLIT_OP_SCALE=3) + full CCU/UCHE flush & invalidate to DRAM/LLCC
    w.emitRaw(pm4::pkt7Header(pm4::kCpBlit, 1u));
    w.emitRaw(3u);
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCcuResolveClean));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCcuCleanColor));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCcuInvColor));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCacheClean));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCacheInvalidate7));
    w.emitRaw(pm4::pkt7Header(A830_CP_WAIT_MEM_WRITES, 0u));
    w.emitWaitForIdle();
    return !w.overflowed();
}

// Byte-preserving 4-bpp hardware A2D Linear -> Linear copy (both sides WZYX=0, FMT6_8_8_8_8_UNORM).
// Chains after emitA830A2dUbwc5ToLinear inside a single IB1 for zero-CPU-copy in-place decompression.
inline bool emitA830A2dLinearToLinear(pm4::Pm4Writer &w,
                                      uint64_t srcLinearIova,
                                      uint32_t srcLinearPitch,
                                      uint64_t dstLinearIova,
                                      uint32_t dstLinearPitch,
                                      uint32_t width,
                                      uint32_t height) {
    if (srcLinearIova == 0ULL || dstLinearIova == 0ULL ||
        width == 0u || height == 0u ||
        srcLinearPitch == 0u || dstLinearPitch == 0u ||
        (srcLinearPitch & 63u) != 0u || (dstLinearPitch & 63u) != 0u ||
        (srcLinearIova & 63ULL) != 0ULL || (dstLinearIova & 63ULL) != 0ULL) {
        return false;
    }
    if (!w.reserve(64u)) return false;

    const uint32_t bltCntl = (0x30u << 8) | (0xFu << 20);
    const uint32_t rbBlit[2] = { bltCntl, 0u };
    w.emitRegs(reg::kRbA2dBlitCntl, rbBlit, 2u);
    w.emitReg(reg::kGrasA2dBlitCntl, bltCntl);
    w.emitReg(reg::kTpl1A2dBlitCntl, (1u << 29));
    w.emitReg(reg::kSpA2dOutputInfo, (0x30u << 3) | (0xFu << 12));

    const uint32_t srcRegs[5] = {
        0x30u | (0u << 8) | (0u << 10) | (1u << 20) | (1u << 22),
        (width & 0x7FFFu) | ((height & 0x7FFFu) << 15),
        static_cast<uint32_t>(srcLinearIova & 0xFFFFFFFFULL),
        static_cast<uint32_t>(srcLinearIova >> 32),
        ((srcLinearPitch >> 6) & 0xFFFFu) << 9,
    };
    w.emitRegs(A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO, srcRegs, 5u);
    const uint32_t flagZero[3] = { 0u, 0u, 0u };
    w.emitRegs(A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE, flagZero, 3u);

    const uint32_t dstRegs[4] = {
        0x30u | (0u << 8) | (0u << 10),
        static_cast<uint32_t>(dstLinearIova & 0xFFFFFFFFULL),
        static_cast<uint32_t>(dstLinearIova >> 32),
        (dstLinearPitch >> 6) & 0xFFFFu,
    };
    w.emitRegs(reg::kRbA2dDestInfo, dstRegs, 4u);
    w.emitRegs(reg::kRbA2dDestFlagLo, flagZero, 3u);

    const uint32_t coords[6] = {
        0u, (width - 1u) << 8,
        0u, (height - 1u) << 8,
        0u, ((width - 1u) & 0x3FFFu) | (((height - 1u) & 0x3FFFu) << 16),
    };
    w.emitRegs(reg::kGrasA2dSrcXMin, coords, 6u);

    w.emitRaw(pm4::pkt7Header(pm4::kCpBlit, 1u));
    w.emitRaw(3u);
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCcuResolveClean));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCcuCleanColor));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCcuInvColor));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCacheClean));
    w.emitRaw(pm4::pkt7Header(pm4::kCpEventWrite7, 1u));
    w.emitRaw(static_cast<uint32_t>(kA8EvCacheInvalidate7));
    w.emitRaw(pm4::pkt7Header(A830_CP_WAIT_MEM_WRITES, 0u));
    w.emitWaitForIdle();
    return !w.overflowed();
}

// Single-IB1 in-place hardware UBWC 5.0 -> Linear decompression via scratch BO:
//   Stage 1: surfIova [UBWC 5.0] -> scratchIova [Linear]
//   Stage 2: scratchIova [Linear] -> surfIova [Linear]
// Preserves IOSurface physical pages, client mmaps, and gSurfaceKept retainCount.
inline bool emitA830A2dUbwc5DecompressInPlace(pm4::Pm4Writer &w,
                                              uint64_t surfIova,
                                              uint32_t linearPitch,
                                              const a830_surface_layout &lay,
                                              uint64_t scratchIova,
                                              uint32_t width,
                                              uint32_t height,
                                              pm4::Ubwc5Format fmt = pm4::Ubwc5Format::Bgra8Unorm) {
    if (surfIova == scratchIova) return false;
    return emitA830A2dUbwc5ToLinear(w, surfIova, lay, scratchIova, linearPitch, width, height, fmt) &&
           emitA830A2dLinearToLinear(w, scratchIova, linearPitch, surfIova, linearPitch, width, height);
}

} // namespace a830::gen8
