// SPDX-License-Identifier: MIT
//
// pm4_a830.hpp -- Dedicated Gen8 (Adreno 830v2 / SM8750) inline PM4 command
// writer, 12 MiB GMEM / 6 CCU bin planner, UBWC 5.0 layout calculator, and
// pre-baked PSO blob helpers.
//
// Design invariants:
//   - Gen8 A830v2 ONLY (0x44050001): ZERO A6xx/A7xx runtime branches.
//   - Header-only inline hot path: writes directly to GPU pinned IB memory.
//   - Encodes mandatory A830 hardware errata natively:
//       * CCHE + UCHE + CCU barrier before framebuffer fetch
//       * 32768 degenerate triangle quirk (PC_DGEN_RAST_CNTL -> LINES mode)
//       * 12 MiB GMEM aligned at 0x04000000 with 6-CCU reserve
//       * SM8750 UBWC 5.0 (min-access-length=32, highest-bank-bit=16)
#pragma once

#include "a830_surface_layout.h"
#if __has_include("a830_pm4/a830_hw_regs.h")
#include "a830_pm4/a830_hw_regs.h"
#elif __has_include("include/a830_pm4/a830_hw_regs.h")
#include "include/a830_pm4/a830_hw_regs.h"
#else
#include "a830_hw_regs.h"
#endif

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

namespace a830::pm4 {

// =========================================================================
// 1. Adreno 830v2 (SM8750 / Gen8.0.1) Immutable Hardware Constants
// =========================================================================
inline constexpr uint32_t kChipIdA830v2        = A830_GPU_CHIP_ID;
inline constexpr uint64_t kGmemBaseAddr        = 0x04000000ULL; // GEN8_UCHE_CCHE_GC_GMEM_RANGE_MIN_LO
inline constexpr uint32_t kGmemTotalBytes      = A830_PM4_GMEM_BYTES; // 12 MiB
inline constexpr uint32_t kCcuCount            = A830_NUM_CCU;
// Per-CCU reserved slices inside GMEM (color + depth caches)
inline constexpr uint32_t kCcuColorReserve     = kCcuCount * (128u * 1024u); // 768 KiB
inline constexpr uint32_t kCcuDepthReserve     = kCcuCount * (64u * 1024u);  // 384 KiB
inline constexpr uint32_t kGmemUsableBytes     = kGmemTotalBytes - kCcuColorReserve - kCcuDepthReserve;
inline constexpr uint32_t kBinAlignW           = 96u; // Adreno 830 3-slice / 6-CCU tile_align_w = 96
inline constexpr uint32_t kBinAlignH           = 32u;
inline constexpr uint32_t kMaxBinW             = 2016u; // Multiple of 96 (21 * 96)
inline constexpr uint32_t kMaxBinH             = 2048u;
inline constexpr uint32_t kUbwc5Version        = 5u;
inline constexpr uint32_t kUbwc5MinAccessLen   = 32u;
inline constexpr uint32_t kUbwc5HighestBankBit = 16u;
inline constexpr uint32_t kMaxIbDwords         = 0x000FFFFFu; // 20-bit hardware limit

// =========================================================================
// 2. Adreno PM4 Type-4 & Type-7 Packet Header Encoders (Odd Parity)
// =========================================================================
inline constexpr uint32_t oddParity32(uint32_t x) {
    x ^= x >> 16;
    x ^= x >> 8;
    x ^= x >> 4;
    x ^= x >> 2;
    x ^= x >> 1;
    return (x & 1u) ^ 1u;
}

// Type-4 register write packet: writes `count` consecutive registers starting at `reg` (dword index).
inline constexpr uint32_t pkt4Header(uint32_t reg, uint32_t count) {
    return 0x40000000u |
           (count & 0x7Fu) |
           (oddParity32(count & 0x7Fu) << 7) |
           ((reg & 0x3FFFFu) << 8) |
           (oddParity32(reg & 0x3FFFFu) << 27);
}

// Type-7 opcode packet: carries `count` payload dwords following the header.
inline constexpr uint32_t pkt7Header(uint32_t opcode, uint32_t count) {
    return 0x70000000u |
           (count & 0x3FFFu) |
           (oddParity32(count & 0x3FFFu) << 15) |
           ((opcode & 0x7Fu) << 16) |
           (oddParity32(opcode & 0x7Fu) << 23);
}

// =========================================================================
// 3. Adreno Gen8 CP Opcodes & Event Write7 Codes
// =========================================================================
enum Opcode : uint32_t {
    kCpNop                   = A830_CP_NOP,
    kCpWaitForMe             = A830_CP_WAIT_FOR_ME,
    kCpCondExec              = 0x22u,
    kCpWaitForIdle           = A830_CP_WAIT_FOR_IDLE,
    kCpDrawIndirect          = A830_CP_DRAW_INDIRECT,
    kCpBlit                  = A830_CP_BLIT,
    kCpSetBinData5           = A830_CP_SET_BIN_DATA5,
    kCpLoadState6Geom        = A830_CP_LOAD_STATE6_GEOM,
    kCpExecCs                = A830_CP_EXEC_CS,
    kCpLoadState6Frag        = A830_CP_LOAD_STATE6_FRAG,
    kCpDrawIndxOffset        = A830_CP_DRAW_INDX_OFFSET,
    kCpMemWrite              = A830_CP_MEM_WRITE,
    kCpRegToMem              = PM4_A830_PKT_CP_REG_TO_MEM,
    kCpIndirectBuffer        = A830_CP_INDIRECT_BUFFER,
    kCpExecCsIndirect        = A830_CP_EXEC_CS_INDIRECT,
    kCpSetDrawState          = A830_CP_SET_DRAW_STATE,
    kCpEventWrite7           = A830_CP_EVENT_WRITE7,
    kCpSetMode               = A830_CP_SET_MODE,
    kCpSetVisibilityOverride = A830_CP_SET_VISIBILITY_OVERRIDE,
    kCpSetMarker             = A830_CP_SET_MARKER,
};

// Gen8 CP_EVENT_WRITE7 event types (a6xx/a8xx XML)
enum Event7 : uint32_t {
    kEvCacheFlushTs       = 0x04u,
    kEvCacheInvalidate    = 0x14u, // UCHE invalidate
    kEvCcuInvalidateDepth = A830_EV_CCU_INVALIDATE_DEPTH,
    kEvCcuInvalidateColor = A830_EV_CCU_INVALIDATE_COLOR,
    kEvCcuResolveClean    = A830_EV_CCU_RESOLVE_CLEAN, // CCU clean color
    kEvCcuCleanDepth      = 0x1Bu,
    kEvLrzClear           = A830_EV_LRZ_CLEAR,
    kEvLrzFlush           = A830_EV_LRZ_CACHE_FLUSH,
    kEvCcheInvalidate     = 0x2Du, // A8xx-specific Color Cache (CCHE) invalidate!
};

// Draw state group enable bits for CP_SET_DRAW_STATE
enum DrawStateEnable : uint32_t {
    kDsEnableBinning = (1u << 0), // Execute during binning pass
    kDsEnableGmem    = (1u << 1), // Execute during GMEM tile render pass
    kDsEnableSysmem  = (1u << 2), // Execute during Sysmem direct render pass
    kDsEnableAll     = kDsEnableBinning | kDsEnableGmem | kDsEnableSysmem,
};

// Render pass marker modes for CP_SET_MARKER (verified against Mesa 26.3.3 adreno_pm4.xml a6xx_marker)
enum RenderMarker : uint32_t {
    kMarkerDirectRender = A830_RM6_DIRECT_RENDER,
    kMarkerBinning      = A830_RM6_BIN_VISIBILITY,
    kMarkerGmemRender   = A830_RM6_BIN_RENDER_START,
    kMarkerResolve      = A830_RM6_BIN_RESOLVE,
    kMarkerCompute      = A830_RM6_COMPUTE,
    kMarkerBlit2d       = A830_RM6_BLIT2DSCALE,
};

// Primitive topologies for CP_DRAW_INDX_OFFSET
enum PrimType : uint32_t {
    kPrimPointList     = 0x01u,
    kPrimLineList      = 0x02u,
    kPrimLineStrip     = 0x03u,
    kPrimTriList       = 0x04u,
    kPrimTriStrip      = 0x06u,
};

// Gen8 PC degenerate rasterization control (A830 32768 degenerate triangle quirk:
// triangle pipelines MUST set POLYMODE6_LINES = 1 instead of POLYMODE6_TRIANGLES = 2).
enum PcDgenRastMode : uint32_t {
    kDgenRastPoints    = 0u,
    kDgenRastLines     = 1u, // Required A830 erratum value for triangle pipelines!
    kDgenRastTriangles = 2u,
};

// =========================================================================
// 4. Inline Zero-Overhead PM4 Command Cursor (Writes Directly to Pinned IB)
// =========================================================================
class Pm4Writer {
public:
    Pm4Writer() = default;
    Pm4Writer(uint32_t *base, uint32_t capacityDwords)
        : base_(base), cur_(base), end_(base ? base + capacityDwords : nullptr) {}

    void reset(uint32_t *base, uint32_t capacityDwords) {
        base_     = base;
        cur_      = base;
        end_      = base ? base + capacityDwords : nullptr;
        overflow_ = false;
    }

    uint32_t *data() const { return base_; }
    uint32_t  dwordsWritten() const { return base_ ? static_cast<uint32_t>(cur_ - base_) : 0u; }
    uint32_t  dwordsRemaining() const { return (cur_ && end_ && end_ >= cur_) ? static_cast<uint32_t>(end_ - cur_) : 0u; }
    bool      overflowed() const { return overflow_; }

    inline bool reserve(uint32_t dwords) {
        if (!cur_ || !end_ || static_cast<uint32_t>(end_ - cur_) < dwords) {
            overflow_ = true;
            return false;
        }
        return true;
    }

    inline void emitRaw(uint32_t w) {
        if (reserve(1u)) {
            *cur_++ = w;
        }
    }

    inline void emitReg(uint32_t reg, uint32_t val) {
        if (!reserve(2u)) return;
        *cur_++ = pkt4Header(reg, 1u);
        *cur_++ = val;
    }

    inline void emitReg64(uint32_t regLo, uint64_t val) {
        if (!reserve(3u)) return;
        *cur_++ = pkt4Header(regLo, 2u);
        *cur_++ = static_cast<uint32_t>(val & 0xFFFFFFFFULL);
        *cur_++ = static_cast<uint32_t>(val >> 32);
    }

    inline void emitRegs(uint32_t regStart, const uint32_t *vals, uint32_t count) {
        if (count == 0u || count > 0x7Fu || !vals) return;
        if (!reserve(1u + count)) return;
        *cur_++ = pkt4Header(regStart, count);
        for (uint32_t i = 0; i < count; ++i) {
            *cur_++ = vals[i];
        }
    }

    inline void emitNop(uint32_t payloadDwords = 0u) {
        if (!reserve(1u + payloadDwords)) return;
        *cur_++ = pkt7Header(kCpNop, payloadDwords);
        for (uint32_t i = 0; i < payloadDwords; ++i) {
            *cur_++ = 0u;
        }
    }

    inline void emitWaitForIdle() {
        if (!reserve(1u)) return;
        *cur_++ = pkt7Header(kCpWaitForIdle, 0u);
    }

    inline void emitWaitForMe() {
        if (!reserve(1u)) return;
        *cur_++ = pkt7Header(kCpWaitForMe, 0u);
    }

    inline void emitSetMarker(RenderMarker marker) {
        if (!reserve(2u)) return;
        *cur_++ = pkt7Header(kCpSetMarker, 1u);
        *cur_++ = static_cast<uint32_t>(marker);
    }

    inline void emitEventWrite7(Event7 ev, bool wait = false) {
        if (!reserve(2u)) return;
        *cur_++ = pkt7Header(kCpEventWrite7, 1u);
        *cur_++ = static_cast<uint32_t>(ev) | (wait ? (1u << 16) : 0u);
    }

    // Mandatory A830 erratum barrier before any draw using framebuffer fetch:
    // clean CCU color, invalidate UCHE, AND invalidate A8xx-specific CCHE!
    inline void emitFbFetchBarrier() {
        emitEventWrite7(kEvCcuResolveClean);
        emitEventWrite7(kEvCacheInvalidate);
        emitEventWrite7(kEvCcheInvalidate);
        emitWaitForIdle();
    }

    // Chain to a pre-baked PSO PM4 block or secondary IB2.
    inline bool emitIndirectBuffer(uint64_t iova, uint32_t dwords) {
        if (dwords == 0u || dwords > kMaxIbDwords || (iova & 3ULL) != 0ULL) {
            overflow_ = true;
            return false;
        }
        if (!reserve(4u)) return false;
        *cur_++ = pkt7Header(kCpIndirectBuffer, 3u);
        *cur_++ = static_cast<uint32_t>(iova & 0xFFFFFFFFULL);
        *cur_++ = static_cast<uint32_t>(iova >> 32);
        *cur_++ = dwords;
        return true;
    }

    // Bind a pre-baked PSO state group (zero register re-encoding at draw time!).
    inline bool emitSetDrawStateGroup(uint32_t groupId,
                                      uint32_t enableMask,
                                      uint64_t stateIova,
                                      uint32_t stateDwords) {
        if (groupId >= 32u || stateDwords > 0xFFFFu || (stateIova & 3ULL) != 0ULL) {
            overflow_ = true;
            return false;
        }
        if (!reserve(4u)) return false;
        const uint32_t ctrl = (stateDwords & 0xFFFFu) |
                              ((enableMask & 0x7u) << 16) |
                              ((groupId & 0x1Fu) << 24);
        *cur_++ = pkt7Header(kCpSetDrawState, 3u);
        *cur_++ = ctrl;
        *cur_++ = static_cast<uint32_t>(stateIova & 0xFFFFFFFFULL);
        *cur_++ = static_cast<uint32_t>(stateIova >> 32);
        return true;
    }

    // Non-indexed draw directly into IB2 (CP_DRAW_INDX_OFFSET, 3 payload dwords).
    inline void emitDrawNonIndexed(PrimType prim,
                                   uint32_t vertexCount,
                                   uint32_t instanceCount = 1u) {
        if (!reserve(4u)) return;
        const uint32_t drawInitiator = (static_cast<uint32_t>(prim) & 0x3Fu) |
                                       (2u << 6); // DI_SRC_SEL_AUTO_INDEX
        *cur_++ = pkt7Header(kCpDrawIndxOffset, 3u);
        *cur_++ = drawInitiator;
        *cur_++ = instanceCount;
        *cur_++ = vertexCount;
    }

    // Indexed draw directly into IB2 (CP_DRAW_INDX_OFFSET, 7 payload dwords).
    inline void emitDrawIndexed(PrimType prim,
                                uint32_t indexCount,
                                uint32_t instanceCount,
                                uint64_t indexBufIova,
                                uint32_t indexBufBytes,
                                bool isUint32Index) {
        if (!reserve(8u)) return;
        const uint32_t idxSizeBit = isUint32Index ? (1u << 11) : 0u; // 0=U16, 1=U32
        const uint32_t drawInitiator = (static_cast<uint32_t>(prim) & 0x3Fu) | idxSizeBit;
        *cur_++ = pkt7Header(kCpDrawIndxOffset, 7u);
        *cur_++ = drawInitiator;
        *cur_++ = instanceCount;
        *cur_++ = indexCount;
        *cur_++ = 0u; // max_indices / offset
        *cur_++ = static_cast<uint32_t>(indexBufIova & 0xFFFFFFFFULL);
        *cur_++ = static_cast<uint32_t>(indexBufIova >> 32);
        *cur_++ = indexBufBytes;
    }

    // Compute grid dispatch (CP_EXEC_CS, 4 payload dwords).
    inline void emitDispatchCompute(uint32_t groupsX, uint32_t groupsY, uint32_t groupsZ) {
        if (!reserve(5u)) return;
        *cur_++ = pkt7Header(kCpExecCs, 4u);
        *cur_++ = 0u;
        *cur_++ = groupsX;
        *cur_++ = groupsY;
        *cur_++ = groupsZ;
    }

    // Indirect compute grid dispatch (CP_EXEC_CS_INDIRECT, 4 payload dwords).
    inline void emitDispatchComputeIndirect(uint64_t indirectIova,
                                            uint32_t localX, uint32_t localY, uint32_t localZ) {
        if (indirectIova == 0ULL || (indirectIova & 3ULL) != 0ULL ||
            localX == 0u || localY == 0u || localZ == 0u) {
            overflow_ = true;
            return;
        }
        if (!reserve(5u)) return;
        const uint32_t localEnc = (((localX - 1u) & 0x3FFu) << 2) |
                                  (((localY - 1u) & 0x3FFu) << 12) |
                                  (((localZ - 1u) & 0x3FFu) << 22);
        *cur_++ = pkt7Header(kCpExecCsIndirect, 4u);
        *cur_++ = 0u;
        *cur_++ = static_cast<uint32_t>(indirectIova & 0xFFFFFFFFULL);
        *cur_++ = static_cast<uint32_t>(indirectIova >> 32);
        *cur_++ = localEnc;
    }

    // GPU-side 64-bit memory write (e.g., timestamp / custom fence).
    inline void emitMemWrite64(uint64_t iova, uint64_t value) {
        if (!reserve(5u)) return;
        *cur_++ = pkt7Header(kCpMemWrite, 4u);
        *cur_++ = static_cast<uint32_t>(iova & 0xFFFFFFFFULL);
        *cur_++ = static_cast<uint32_t>(iova >> 32);
        *cur_++ = static_cast<uint32_t>(value & 0xFFFFFFFFULL);
        *cur_++ = static_cast<uint32_t>(value >> 32);
    }

private:
    uint32_t *base_     = nullptr;
    uint32_t *cur_      = nullptr;
    uint32_t *end_      = nullptr;
    bool      overflow_ = false;
};

// =========================================================================
// 5. Adreno 830v2 12 MiB GMEM / 6 CCU Deterministic Binning Planner
// =========================================================================
struct GmemPassDesc {
    uint32_t width            = 0u;
    uint32_t height           = 0u;
    uint32_t colorBytesPerPx  = 4u;  // Total bytes/px across active color MRTs
    uint32_t depthBytesPerPx  = 0u;  // 0 if no depth/stencil, 4 for D24S8/D32F
    uint32_t sampleCount      = 1u;  // 1, 2, or 4 MSAA
    bool     forceSysmem      = false;
};

struct GmemBinPlan {
    bool     useSysmem        = false;
    uint32_t binW             = 0u;
    uint32_t binH             = 0u;
    uint32_t numBinsX         = 0u;
    uint32_t numBinsY         = 0u;
    uint64_t colorGmemAddr    = 0ULL;
    uint64_t depthGmemAddr    = 0ULL;
    uint32_t totalGmemUsed    = 0u;
};

inline constexpr uint32_t alignUp32(uint32_t v, uint32_t a) {
    return a ? (((v + a - 1u) / a) * a) : v;
}

inline GmemBinPlan planA830GmemBins(const GmemPassDesc &desc) {
    GmemBinPlan plan{};
    const uint32_t totalBpp = (desc.colorBytesPerPx + desc.depthBytesPerPx) *
                              (desc.sampleCount ? desc.sampleCount : 1u);
    if (desc.forceSysmem || desc.width == 0u || desc.height == 0u || totalBpp == 0u) {
        plan.useSysmem = true;
        return plan;
    }

    // Start from full render target aligned to 32x32, shrink height first (wide bins
    // maximize UBWC/memory burst locality on K90's 1206x2622 portrait canvas), then width.
    uint32_t bw = alignUp32(desc.width, kBinAlignW);
    uint32_t bh = alignUp32(desc.height, kBinAlignH);
    if (bw > kMaxBinW) bw = kMaxBinW;
    if (bh > kMaxBinH) bh = kMaxBinH;

    auto bytesFor = [&](uint32_t w, uint32_t h) -> uint64_t {
        const uint64_t color = static_cast<uint64_t>(w) * h * desc.colorBytesPerPx * desc.sampleCount;
        const uint64_t depth = static_cast<uint64_t>(w) * h * desc.depthBytesPerPx * desc.sampleCount;
        // Align each attachment slice to 16 KiB inside GMEM
        const uint64_t colorA = (color + 0x3FFFu) & ~0x3FFFULL;
        const uint64_t depthA = (depth + 0x3FFFu) & ~0x3FFFULL;
        return colorA + depthA;
    };

    while (bytesFor(bw, bh) > kGmemUsableBytes) {
        if (bh > kBinAlignH && bh >= bw) {
            bh = alignUp32((bh + 1u) / 2u, kBinAlignH);
        } else if (bw > kBinAlignW) {
            bw = alignUp32((bw + 1u) / 2u, kBinAlignW);
        } else {
            plan.useSysmem = true;
            return plan;
        }
    }

    const uint64_t colorBytes = (static_cast<uint64_t>(bw) * bh * desc.colorBytesPerPx * desc.sampleCount + 0x3FFFu) & ~0x3FFFULL;
    const uint64_t depthBytes = (static_cast<uint64_t>(bw) * bh * desc.depthBytesPerPx * desc.sampleCount + 0x3FFFu) & ~0x3FFFULL;

    plan.useSysmem     = false;
    plan.binW          = bw;
    plan.binH          = bh;
    plan.numBinsX      = (desc.width + bw - 1u) / bw;
    plan.numBinsY      = (desc.height + bh - 1u) / bh;
    plan.colorGmemAddr = kGmemBaseAddr;
    plan.depthGmemAddr = desc.depthBytesPerPx ? (kGmemBaseAddr + colorBytes) : 0ULL;
    plan.totalGmemUsed = static_cast<uint32_t>(colorBytes + depthBytes);
    return plan;
}

// =========================================================================
// 6. SM8750 UBWC 5.0 Surface Layout Helper (thin wrapper over a830_surface_layout)
// =========================================================================
enum class Ubwc5Format : uint32_t {
    Bgra8Unorm   = 0u, // 4 bpp, 16x4 block
    Rgba10A2     = 1u, // 4 bpp, 16x4 block
    Rgba16Float  = 2u, // 8 bpp, 8x4 block
};

inline a830_surface_layout computeA830Ubwc5Layout(uint32_t width, uint32_t height, Ubwc5Format fmt) {
    a830_surface_layout out{};
    const uint32_t cpp = (fmt == Ubwc5Format::Rgba16Float) ? 8u : 4u;
    (void)a830_compute_ubwc5_layout(width, height, cpp, &out);
    return out;
}

// =========================================================================
// 7. Pre-Baked PSO Blob Metadata (Stored in Sandbox-Safe PackCache)
// =========================================================================
struct PrebakedPsoHeader {
    uint32_t magic;            // 0x4F535038 '8PSO'
    uint32_t chipId;           // kChipIdA830v2
    uint32_t pm4Dwords;        // Pre-baked static register block length
    uint32_t flags;            // bit 0: triangle pipeline (A830 dgen quirk baked), bit 1: usesFbFetch
    uint64_t shaderIsaIova;    // Pre-uploaded ISA IOVA (filled at load time)
    uint64_t pm4BlockIova;     // Pre-uploaded PM4 block IOVA (emitted via CP_SET_DRAW_STATE / IB)
    uint32_t dgenRastMode;     // Must equal kDgenRastLines for triangle pipelines on A830!
    uint32_t reserved;
};
static_assert(sizeof(PrebakedPsoHeader) == 40, "PrebakedPsoHeader fixed size");

inline constexpr uint32_t kPrebakedPsoMagic        = 0x4F535038u;
inline constexpr uint32_t kPsoFlagTrianglePipeline = (1u << 0);
inline constexpr uint32_t kPsoFlagUsesFbFetch      = (1u << 1);

inline constexpr bool validateA830PsoHeader(const PrebakedPsoHeader &h) {
    if (h.magic != kPrebakedPsoMagic || h.chipId != kChipIdA830v2 || h.pm4Dwords == 0u) {
        return false;
    }
    // Enforce A830 32768 degenerate triangle erratum at PSO bake/load time!
    if ((h.flags & kPsoFlagTrianglePipeline) != 0u && h.dgenRastMode != kDgenRastLines) {
        return false;
    }
    return true;
}

} // namespace a830::pm4
