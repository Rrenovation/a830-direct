// SPDX-License-Identifier: MIT
//
// a830_air_frontend.hpp -- Zero-libLLVM Metal `.metallib` ('MTLB') parser,
// LLVM Bitstream ('BC\xC0\xDE') reader, and A830v2 AIR->IR lowering front-end
// skeleton feeding directly into `PsoBakerSession`.
//
// Design invariants:
//   - ZERO `libLLVM` dependency (~40 MB saved per process!).
//   - ZERO Vulkan / SPIR-V intermediate hop (direct AIR -> NIR/ir3 path).
//   - Extracts A830-specific optimization hints early:
//       * `device const` read-only buffers -> eligible for A830 `isam` path
//       * Framebuffer fetch detection -> sets `kPsoFlagUsesFbFetch` (auto CCHE barrier)
//       * Triangle pipelines -> unconditionally bakes `kDgenRastLines` erratum!
#pragma once

#include "pm4_a830.hpp"
#include "a830_pso_pack_cache.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace a830::air {

// =========================================================================
// 1. Metal Library ('MTLB') Container Parser (Zero-Copy View)
// =========================================================================
enum class ShaderStage : uint8_t {
    Vertex   = 0u,
    Fragment = 1u,
    Kernel   = 2u,
    Unknown  = 0xFFu,
};

struct MetallibFunctionEntry {
    std::string name;
    ShaderStage stage       = ShaderStage::Unknown;
    uint64_t    bitcodeOff  = 0ULL;
    uint64_t    bitcodeSize = 0ULL;
    bool        usesFbFetch = false;
    uint32_t    constBufMask = 0u; // Bitmask of `device const` buffer slots (isam candidates)
};

struct MetallibView {
    bool                             valid        = false;
    uint16_t                         versionMajor = 0u;
    uint16_t                         versionMinor = 0u;
    uint64_t                         bitcodeBase  = 0ULL;
    uint64_t                         bitcodeLen   = 0ULL;
    std::vector<MetallibFunctionEntry> functions;
};

inline uint16_t rdLe16(const uint8_t *p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t rdLe32(const uint8_t *p) noexcept {
    return baker::getLe32(p);
}

inline uint64_t rdLe64(const uint8_t *p) noexcept {
    return baker::getLe64(p);
}

// Parse standard Apple Metal `.metallib` header (88-byte header + tag-length function table).
// Header layout:
//   +0x00: "MTLB" (4B)
//   +0x04: platform/flags (2B), versionMajor (2B), versionMinor (2B), ...
//   +0x18: funcListOff (8B), funcListSize (8B)
//   +0x48: bitcodeOff  (8B), bitcodeSize  (8B)
inline MetallibView parseMetallib(const uint8_t *buf, size_t len) {
    MetallibView out{};
    if (!buf || len < 88u) return out;
    if (buf[0] != 'M' || buf[1] != 'T' || buf[2] != 'L' || buf[3] != 'B') {
        return out;
    }
    out.versionMajor = rdLe16(buf + 6u);
    out.versionMinor = rdLe16(buf + 8u);

    const uint64_t funcOff  = rdLe64(buf + 0x18u);
    const uint64_t funcSize = rdLe64(buf + 0x20u);
    const uint64_t bcOff    = rdLe64(buf + 0x48u);
    const uint64_t bcSize   = rdLe64(buf + 0x50u);

    if (funcOff > len || funcSize > len - funcOff ||
        bcOff > len || bcSize > len - bcOff) {
        return out;
    }
    out.bitcodeBase = bcOff;
    out.bitcodeLen  = bcSize;

    // Parse tagged function metadata records inside [funcOff, funcOff + funcSize)
    // First 4 bytes = function count (or tag list directly when count header is present).
    if (funcSize < 4u) return out;
    const uint8_t *p   = buf + funcOff;
    const uint8_t *end = p + funcSize;
    const uint32_t fnCount = rdLe32(p);
    p += 4u;

    for (uint32_t f = 0; f < fnCount && p + 4u <= end; ++f) {
        MetallibFunctionEntry entry{};
        uint64_t relBcOff  = 0ULL;
        uint64_t relBcSize = 0ULL;

        // Read 4-byte tag + 2-byte length records until "ENDT"
        while (p + 4u <= end) {
            const uint8_t tag[4] = { p[0], p[1], p[2], p[3] };
            p += 4u;
            if (tag[0] == 'E' && tag[1] == 'N' && tag[2] == 'D' && tag[3] == 'T') {
                break;
            }
            if (p + 2u > end) return out;
            const uint16_t tlen = rdLe16(p);
            p += 2u;
            if (p + tlen > end) return out;

            if (tag[0] == 'N' && tag[1] == 'A' && tag[2] == 'M' && tag[3] == 'E') {
                size_t slen = tlen;
                while (slen > 0u && p[slen - 1u] == '\0') slen--;
                entry.name.assign(reinterpret_cast<const char *>(p), slen);
            } else if (tag[0] == 'T' && tag[1] == 'Y' && tag[2] == 'P' && tag[3] == 'E' && tlen >= 1u) {
                entry.stage = (p[0] <= 2u) ? static_cast<ShaderStage>(p[0]) : ShaderStage::Unknown;
            } else if (tag[0] == 'O' && tag[1] == 'F' && tag[2] == 'F' && tag[3] == 'T' && tlen >= 24u) {
                // Public meta off (8B) + Private meta off (8B) + Bitcode off (8B)
                relBcOff = rdLe64(p + 16u);
            } else if (tag[0] == 'M' && tag[1] == 'D' && tag[2] == 'S' && tag[3] == 'Z' && tlen >= 8u) {
                relBcSize = rdLe64(p);
            } else if (tag[0] == 'A' && tag[1] == '8' && tag[2] == 'H' && tag[3] == 'T' && tlen >= 8u) {
                // Optional A830Direct hint tag: u32 flags (bit0=fbFetch), u32 constBufMask
                entry.usesFbFetch  = (rdLe32(p) & 1u) != 0u;
                entry.constBufMask = rdLe32(p + 4u);
            }
            p += tlen;
        }

        if (relBcOff <= bcSize && relBcSize <= bcSize - relBcOff) {
            entry.bitcodeOff  = bcOff + relBcOff;
            entry.bitcodeSize = relBcSize;
            out.functions.push_back(std::move(entry));
        }
    }

    out.valid = true;
    return out;
}

// =========================================================================
// 2. Zero-libLLVM LLVM Bitstream Reader ('BC\xC0\xDE', VBR6, Subblocks)
// =========================================================================
inline constexpr uint32_t kAbbrevEndBlock      = 0u;
inline constexpr uint32_t kAbbrevEnterSubblock = 1u;
inline constexpr uint32_t kAbbrevDefineAbbrev  = 2u;
inline constexpr uint32_t kAbbrevUnabbrevRec   = 3u;

class BitstreamReader {
public:
    BitstreamReader(const uint8_t *data, size_t bytes) noexcept
        : data_(data), totalBits_(static_cast<uint64_t>(bytes) * 8ULL) {}

    bool hasValidMagic() {
        if (totalBits_ < 32ULL) return false;
        const uint32_t m = static_cast<uint32_t>(readBits(32u));
        return m == 0xDEC04342u; // Little-endian 'B','C',0xC0,0xDE
    }

    uint64_t bitPos() const noexcept { return bitPos_; }
    bool     atEnd() const noexcept { return bitPos_ >= totalBits_; }

    uint64_t readBits(uint32_t width) noexcept {
        if (width == 0u || width > 64u || bitPos_ + width > totalBits_) {
            error_ = true;
            return 0ULL;
        }
        uint64_t val = 0ULL;
        for (uint32_t i = 0; i < width; ++i) {
            const uint64_t byteIdx = bitPos_ >> 3;
            const uint32_t bitIdx  = static_cast<uint32_t>(bitPos_ & 7u);
            const uint64_t bit     = (static_cast<uint64_t>(data_[byteIdx]) >> bitIdx) & 1ULL;
            val |= (bit << i);
            bitPos_++;
        }
        return val;
    }

    // LLVM Variable-Bit-Rate integer (VBR-w): low (w-1) payload bits, MSB = continue.
    uint64_t readVbr(uint32_t width) noexcept {
        if (width < 2u || width > 32u) {
            error_ = true;
            return 0ULL;
        }
        uint64_t result = 0ULL;
        uint32_t shift  = 0u;
        const uint64_t contBit = 1ULL << (width - 1u);
        const uint64_t valMask = contBit - 1ULL;
        for (uint32_t pieces = 0; pieces < 16u; ++pieces) {
            const uint64_t chunk = readBits(width);
            if (error_) return 0ULL;
            result |= (chunk & valMask) << shift;
            if ((chunk & contBit) == 0ULL) {
                return result;
            }
            shift += (width - 1u);
        }
        error_ = true;
        return 0ULL;
    }

    void alignTo32() noexcept {
        const uint64_t rem = bitPos_ & 31ULL;
        if (rem != 0ULL) {
            const uint64_t skip = 32ULL - rem;
            if (bitPos_ + skip > totalBits_) {
                error_ = true;
            } else {
                bitPos_ += skip;
            }
        }
    }

    bool ok() const noexcept { return !error_; }

private:
    const uint8_t *data_      = nullptr;
    uint64_t       totalBits_ = 0ULL;
    uint64_t       bitPos_    = 0ULL;
    bool           error_     = false;
};

struct BitstreamRecord {
    uint32_t              blockId = 0u;
    uint32_t              code    = 0u;
    std::vector<uint64_t> ops;
};

struct BitstreamScanSummary {
    bool                         valid           = false;
    uint32_t                     subblocksSeen   = 0u;
    uint32_t                     recordsSeen     = 0u;
    std::vector<BitstreamRecord> records;
};

// Lightweight zero-libLLVM LLVM bitcode block/record scanner.
inline BitstreamScanSummary scanLlvmBitcode(const uint8_t *bc, size_t len) {
    BitstreamScanSummary out{};
    BitstreamReader r(bc, len);
    if (!r.hasValidMagic()) return out;

    struct BlockFrame {
        uint32_t blockId;
        uint32_t abbrevWidth;
    };
    std::vector<BlockFrame> stack;
    stack.push_back(BlockFrame{ 0u, 2u });

    while (!r.atEnd() && r.ok() && !stack.empty()) {
        const uint32_t curBlock = stack.back().blockId;
        const uint32_t curWidth = stack.back().abbrevWidth;
        const uint32_t abbrevId = static_cast<uint32_t>(r.readBits(curWidth));
        if (!r.ok()) return out;

        if (abbrevId == kAbbrevEndBlock) {
            r.alignTo32();
            stack.pop_back();
            if (stack.size() == 1u && r.atEnd()) break;
        } else if (abbrevId == kAbbrevEnterSubblock) {
            const uint32_t subId     = static_cast<uint32_t>(r.readVbr(8u));
            const uint32_t newWidth  = static_cast<uint32_t>(r.readVbr(4u));
            r.alignTo32();
            const uint32_t blockDwords = static_cast<uint32_t>(r.readBits(32u));
            (void)blockDwords;
            if (!r.ok() || newWidth == 0u || newWidth > 32u) return out;
            stack.push_back(BlockFrame{ subId, newWidth });
            out.subblocksSeen++;
        } else if (abbrevId == kAbbrevUnabbrevRec) {
            const uint32_t code   = static_cast<uint32_t>(r.readVbr(6u));
            const uint32_t numOps = static_cast<uint32_t>(r.readVbr(6u));
            if (!r.ok() || numOps > 4096u) return out;
            BitstreamRecord rec{};
            rec.blockId = curBlock;
            rec.code    = code;
            rec.ops.reserve(numOps);
            for (uint32_t i = 0; i < numOps; ++i) {
                rec.ops.push_back(r.readVbr(6u));
            }
            if (!r.ok()) return out;
            out.records.push_back(std::move(rec));
            out.recordsSeen++;
        } else {
            // Abbreviated records will be expanded once full AIR type/value tables are wired.
            return out;
        }
    }
    out.valid = r.ok();
    return out;
}

// =========================================================================
// 3. A830 AIR -> Pre-Baked PSO Frontend Bridge (with isam & dgen erratum)
// =========================================================================
struct PipelineBakeInput {
    std::string functionName;
    ShaderStage stage            = ShaderStage::Fragment;
    bool        isTrianglePipe   = true;
    bool        usesFbFetch      = false;
    uint32_t    constBufMask     = 0u; // Buffers promoted to A830 `isam`
    uint32_t    blendStateHash   = 0u;
    uint32_t    pixelFormat      = 0u;
};

struct A830IrModuleStub {
    ShaderStage stage            = ShaderStage::Unknown;
    bool        promoteConstIsam = false;
    bool        usesFbFetch      = false;
    uint32_t    recordCount      = 0u;
    uint32_t    constBufMask     = 0u;
};

// Lower scanned AIR bitcode + pipeline hints into an A830 IR stub and bake
// directly into the Seatbelt-safe `PsoBakerSession` (L1 + L2 pack cache).
inline bool compileAndBakeA830Pso(baker::PsoBakerSession &session,
                                  const uint8_t *bitcode,
                                  size_t bitcodeLen,
                                  const PipelineBakeInput &in,
                                  baker::BakedPsoArtifact &outPso,
                                  A830IrModuleStub *outStub = nullptr) {
    struct StateKey {
        uint32_t stage;
        uint32_t tri;
        uint32_t fb;
        uint32_t constMask;
        uint32_t blend;
        uint32_t fmt;
    } sk{
        static_cast<uint32_t>(in.stage),
        in.isTrianglePipe ? 1u : 0u,
        in.usesFbFetch ? 1u : 0u,
        in.constBufMask,
        in.blendStateHash,
        in.pixelFormat
    };

    const baker::Key32 key = baker::computePsoCacheKey(bitcode, bitcodeLen, &sk, sizeof(sk));
    return session.getOrBake(key, outPso, [&](baker::BakedPsoArtifact &art) -> bool {
        const BitstreamScanSummary scan = scanLlvmBitcode(bitcode, bitcodeLen);
        if (!scan.valid) {
            return false;
        }
        A830IrModuleStub stub{};
        stub.stage            = in.stage;
        stub.promoteConstIsam = (in.constBufMask != 0u);
        stub.usesFbFetch      = in.usesFbFetch;
        stub.recordCount      = scan.recordsSeen;
        stub.constBufMask     = in.constBufMask;
        if (outStub) *outStub = stub;

        // Synthesize static Gen8 PM4 state block using Pm4Writer (strictly enforcing A830 errata!)
        uint32_t pm4Buf[32]{};
        pm4::Pm4Writer w(pm4Buf, 32u);
        // Bake A830 32768 degenerate triangle quirk (PC_DGEN_RAST_CNTL = LINES)
        w.emitReg(0x9804u, in.isTrianglePipe ? pm4::kDgenRastLines : pm4::kDgenRastPoints);
        // Bake `device const -> isam` descriptor hint bit for SP/TPL1
        w.emitReg(0xA810u, stub.promoteConstIsam ? (0x80000000u | in.constBufMask) : 0u);
        w.emitReg(0x8824u, in.blendStateHash);

        art.header.magic        = pm4::kPrebakedPsoMagic;
        art.header.chipId       = pm4::kChipIdA830v2;
        art.header.pm4Dwords    = w.dwordsWritten();
        art.header.flags        = (in.isTrianglePipe ? pm4::kPsoFlagTrianglePipeline : 0u) |
                                  (in.usesFbFetch    ? pm4::kPsoFlagUsesFbFetch    : 0u);
        art.header.dgenRastMode = in.isTrianglePipe ? pm4::kDgenRastLines : pm4::kDgenRastPoints;
        art.pm4Words.assign(pm4Buf, pm4Buf + w.dwordsWritten());

        // Placeholder 64-byte aligned A830 ir3 ISA payload (replaced by libfreedreno_ir3 output)
        art.isaBytes.assign(64u, 0u);
        baker::putLe32(art.isaBytes.data() + 0u, pm4::kChipIdA830v2);
        baker::putLe32(art.isaBytes.data() + 4u, scan.recordsSeen);
        baker::putLe32(art.isaBytes.data() + 8u, stub.constBufMask);
        return pm4::validateA830PsoHeader(art.header);
    });
}

} // namespace a830::air
