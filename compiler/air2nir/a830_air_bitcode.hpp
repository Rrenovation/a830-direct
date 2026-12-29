// SPDX-License-Identifier: MIT
//
// a830_air_bitcode.hpp -- Full zero-libLLVM LLVM Bitcode & Apple Metal AIR
// decoder (supports 0x0B17C0DE wrapper, BLOCKINFO_BLOCK, DEFINE_ABBREV
// Fixed/VBR/Array/Char6/Blob, STRTAB_BLOCK, TYPE_BLOCK_ID_NEW,
// CONSTANTS_BLOCK, METADATA_BLOCK !air.kernel/!air.vertex/!air.fragment,
// and FUNCTION_BLOCK SSA instructions).
//
// Design invariants:
//   - ZERO `libLLVM` dependency.
//   - Pure C++20 header-only (tested with ASan + UBSan on Linux host and
//     compiled directly into arm64e A830DirectMetal.bundle on iOS 26).
#pragma once

#include "a830_air_frontend.hpp"

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace a830::air {

// =========================================================================
// 1. Standard LLVM Bitcode Block & Record IDs (LLVM 3.2 .. 19 / Apple AIR)
// =========================================================================
namespace bc {
inline constexpr uint32_t kBlockInfo        = 0u;
inline constexpr uint32_t kModule           = 8u;
inline constexpr uint32_t kParamAttr        = 9u;
inline constexpr uint32_t kParamAttrGroup   = 10u;
inline constexpr uint32_t kConstants        = 11u;
inline constexpr uint32_t kFunction         = 12u;
inline constexpr uint32_t kIdentification   = 13u;
inline constexpr uint32_t kValueSymtab      = 14u;
inline constexpr uint32_t kMetadata         = 15u;
inline constexpr uint32_t kMetadataAttach   = 16u;
inline constexpr uint32_t kTypeNew          = 17u;
inline constexpr uint32_t kUseList          = 18u;
inline constexpr uint32_t kModuleStrtab     = 19u;
inline constexpr uint32_t kGlobalValSummary = 20u;
inline constexpr uint32_t kOperandBundle    = 21u;
inline constexpr uint32_t kMetadataKind     = 22u;
inline constexpr uint32_t kStrtab           = 23u;
inline constexpr uint32_t kSymtab           = 24u;

// BLOCKINFO codes
inline constexpr uint32_t kBiSetBid         = 1u;
inline constexpr uint32_t kBiBlockName      = 2u;
inline constexpr uint32_t kBiSetRecordName  = 3u;

// MODULE_BLOCK codes
inline constexpr uint32_t kModVersion       = 1u;
inline constexpr uint32_t kModTriple        = 2u;
inline constexpr uint32_t kModDataLayout    = 3u;
inline constexpr uint32_t kModGlobalVar     = 7u;
inline constexpr uint32_t kModFunction      = 8u;

// TYPE_BLOCK_ID_NEW codes
inline constexpr uint32_t kTyNumEntry       = 1u;
inline constexpr uint32_t kTyVoid           = 2u;
inline constexpr uint32_t kTyFloat          = 3u;
inline constexpr uint32_t kTyDouble         = 4u;
inline constexpr uint32_t kTyLabel          = 5u;
inline constexpr uint32_t kTyOpaque         = 6u;
inline constexpr uint32_t kTyInteger        = 7u;
inline constexpr uint32_t kTyPointer        = 8u;
inline constexpr uint32_t kTyHalf           = 10u;
inline constexpr uint32_t kTyArray          = 11u;
inline constexpr uint32_t kTyVector         = 12u;
inline constexpr uint32_t kTyMetadata       = 16u;
inline constexpr uint32_t kTyStructAnon     = 18u;
inline constexpr uint32_t kTyStructName     = 19u;
inline constexpr uint32_t kTyStructNamed    = 20u;
inline constexpr uint32_t kTyFunction       = 21u;
inline constexpr uint32_t kTyOpaquePointer  = 25u;

// CONSTANTS_BLOCK codes
inline constexpr uint32_t kCstSetType       = 1u;
inline constexpr uint32_t kCstNull          = 2u;
inline constexpr uint32_t kCstUndef         = 3u;
inline constexpr uint32_t kCstInteger       = 4u;
inline constexpr uint32_t kCstWideInteger   = 5u;
inline constexpr uint32_t kCstFloat         = 6u;
inline constexpr uint32_t kCstAggregate     = 7u;
inline constexpr uint32_t kCstString        = 8u;
inline constexpr uint32_t kCstCString       = 9u;
inline constexpr uint32_t kCstData          = 22u;
inline constexpr uint32_t kCstPoison        = 25u;

// VALUE_SYMTAB_BLOCK codes
inline constexpr uint32_t kVstEntry         = 1u;
inline constexpr uint32_t kVstBbEntry       = 2u;
inline constexpr uint32_t kVstFnEntry       = 3u;

// METADATA_BLOCK codes
inline constexpr uint32_t kMdStringOld      = 1u;
inline constexpr uint32_t kMdValue          = 2u;
inline constexpr uint32_t kMdNode           = 3u;
inline constexpr uint32_t kMdName           = 4u;
inline constexpr uint32_t kMdDistinctNode   = 5u;
inline constexpr uint32_t kMdKind           = 6u;
inline constexpr uint32_t kMdOldNode        = 8u;
inline constexpr uint32_t kMdNamedNode      = 10u;
inline constexpr uint32_t kMdAttachment     = 11u;
inline constexpr uint32_t kMdStrings        = 35u;
inline constexpr uint32_t kMdGlobalDeclAtt  = 36u;
inline constexpr uint32_t kMdIndexOffset    = 38u;
inline constexpr uint32_t kMdIndex          = 39u;

// FUNCTION_BLOCK codes
inline constexpr uint32_t kFnDeclareBlocks  = 1u;
inline constexpr uint32_t kFnBinop          = 2u;
inline constexpr uint32_t kFnCast           = 3u;
inline constexpr uint32_t kFnGepOld         = 4u;
inline constexpr uint32_t kFnSelect         = 5u;
inline constexpr uint32_t kFnExtractElt     = 6u;
inline constexpr uint32_t kFnInsertElt      = 7u;
inline constexpr uint32_t kFnShuffleVec     = 8u;
inline constexpr uint32_t kFnCmp            = 9u;
inline constexpr uint32_t kFnRet            = 10u;
inline constexpr uint32_t kFnBr             = 11u;
inline constexpr uint32_t kFnSwitch         = 12u;
inline constexpr uint32_t kFnUnreachable    = 15u;
inline constexpr uint32_t kFnPhi            = 16u;
inline constexpr uint32_t kFnAlloca         = 19u;
inline constexpr uint32_t kFnLoad           = 20u;
inline constexpr uint32_t kFnStoreOld       = 24u;
inline constexpr uint32_t kFnExtractVal     = 26u;
inline constexpr uint32_t kFnInsertVal      = 27u;
inline constexpr uint32_t kFnCmp2           = 28u;
inline constexpr uint32_t kFnVSelect        = 29u;
inline constexpr uint32_t kFnInboundsGepOld = 30u;
inline constexpr uint32_t kFnCall           = 34u;
inline constexpr uint32_t kFnGep            = 43u;
inline constexpr uint32_t kFnStore          = 44u;
inline constexpr uint32_t kFnUnaryOp        = 56u;

// Abbreviation operand encodings
inline constexpr uint32_t kEncFixed         = 1u;
inline constexpr uint32_t kEncVbr           = 2u;
inline constexpr uint32_t kEncArray         = 3u;
inline constexpr uint32_t kEncChar6         = 4u;
inline constexpr uint32_t kEncBlob          = 5u;
} // namespace bc

// =========================================================================
// 2. Typed AIR SSA IR Model (Decoupled from Mesa NIR & Zero-libLLVM)
// =========================================================================
enum class AirTypeKind : uint8_t {
    Void = 0,
    Half,
    Float,
    Double,
    Int,
    Pointer,
    Vector,
    Array,
    Struct,
    Function,
    Metadata,
    Other,
};

struct AirType {
    AirTypeKind           kind      = AirTypeKind::Other;
    uint32_t              bits      = 0u;   // Int bitwidth (1, 8, 16, 32, 64)
    uint32_t              count     = 0u;   // Vector/Array element count
    uint32_t              addrSpace = 0u;   // 1=device, 2=constant, 3=threadgroup
    int32_t               elemType  = -1;   // Pointer/Vector/Array element or Function return
    std::vector<int32_t>  members;          // Struct fields or Function parameter types
    std::string           name;             // Named struct
};

enum class AirParamKind : uint8_t {
    Unknown = 0,
    Buffer,
    Texture,
    Sampler,
    ThreadPositionInGrid,
    ThreadPositionInThreadgroup,
    ThreadgroupPositionInGrid,
    ThreadsPerThreadgroup,
    ThreadIndexInThreadgroup,
    VertexId,
    InstanceId,
    StageIn,
};

struct AirParamBinding {
    uint32_t     argIndex      = 0u;
    AirParamKind kind          = AirParamKind::Unknown;
    uint32_t     locationIndex = 0u;    // [[buffer(N)]], [[texture(N)]], [[sampler(N)]]
    bool         readOnly      = false; // `device const` / `constant` -> isam eligible!
    uint32_t     addrSpace     = 0u;
};

struct AirConstant {
    int32_t               typeId   = -1;
    bool                  isFloat  = false;
    bool                  isNull   = false;
    bool                  isUndef  = false;
    uint64_t              u64Val   = 0ULL;
    double                f64Val   = 0.0;
    std::vector<uint64_t> elements;
};

enum class AirInstOp : uint16_t {
    Unknown = 0,
    BinOp,
    UnaryOp,
    Cast,
    Gep,
    Select,
    Cmp,
    Load,
    Store,
    Call,
    Phi,
    ExtractElt,
    InsertElt,
    ShuffleVec,
    ExtractVal,
    InsertVal,
    Br,
    Ret,
    Unreachable,
};

struct AirInst {
    AirInstOp             op         = AirInstOp::Unknown;
    uint32_t              resultId   = 0u;   // Value table ID if produces value
    int32_t               typeId     = -1;
    uint32_t              subOp      = 0u;   // LLVM binop / cast / icmp-fcmp predicate
    uint32_t              flags      = 0u;   // fast-math / inbounds / align
    std::vector<uint32_t> operands;          // Absolute value IDs (or BB indices for Br)
    std::string           calleeName;        // Resolved callee for Call
};

struct AirBasicBlock {
    uint32_t             index = 0u;
    std::vector<AirInst> insts;
};

struct AirFunction {
    uint32_t                     globalValueId = 0u;
    int32_t                      funcTypeId    = -1;
    std::string                  name;
    bool                         isProto       = true;
    ShaderStage                  stage         = ShaderStage::Unknown;
    bool                         usesFbFetch   = false;
    uint32_t                     constBufMask  = 0u;
    std::vector<AirParamBinding> params;
    std::vector<AirBasicBlock>   blocks;
    // Value IDs local to this function: [0..numGlobals) module values, then args, constants, insts.
    uint32_t                     argValueBase  = 0u;
    uint32_t                     numArgs       = 0u;
    std::unordered_map<uint32_t, AirConstant> localConstants;
};

struct AirMdNode {
    bool                 isString = false;
    bool                 isValue  = false;
    std::string          str;
    int32_t              valTypeId = -1;
    uint32_t             valId     = 0u;
    std::vector<int32_t> operands; // 0 = null, >0 = 1-based metadata node index
};

struct AirModule {
    bool                                         valid = false;
    std::string                                  triple;
    std::string                                  dataLayout;
    std::vector<AirType>                         types;
    std::vector<AirConstant>                     globalConstants;
    std::vector<AirFunction>                     functions;
    std::unordered_map<uint32_t, AirConstant>    valueConstants; // globalValId -> constant
    std::unordered_map<uint32_t, std::string>    valueNames;     // globalValId -> name
    std::unordered_map<uint32_t, int32_t>        valueTypes;     // globalValId -> typeId
    std::vector<AirMdNode>                       mdNodes;        // 0-indexed (md id 1 -> mdNodes[0])
    std::unordered_map<std::string, std::vector<int32_t>> namedMd;

    const AirFunction *findEntry(const std::string &fnName) const {
        for (const auto &f : functions) {
            if (!f.isProto && f.name == fnName) return &f;
        }
        return nullptr;
    }

    const AirFunction *findFirstEntry(ShaderStage st) const {
        for (const auto &f : functions) {
            if (!f.isProto && (st == ShaderStage::Unknown || f.stage == st)) return &f;
        }
        return nullptr;
    }
};

// =========================================================================
// 3. Full Zero-libLLVM Bitstream Decoder (BLOCKINFO + DEFINE_ABBREV)
// =========================================================================
namespace detail {

struct AbbrevOp {
    bool     isLiteral = false;
    uint64_t literal   = 0ULL;
    uint32_t encoding  = 0u;
    uint32_t param     = 0u;
};

struct AbbrevDef {
    std::vector<AbbrevOp> ops;
};

inline char decodeChar6(uint32_t v) noexcept {
    if (v < 26u) return static_cast<char>('a' + v);
    if (v < 52u) return static_cast<char>('A' + (v - 26u));
    if (v < 62u) return static_cast<char>('0' + (v - 52u));
    if (v == 62u) return '.';
    return '_';
}

inline int64_t decodeSignedVbr(uint64_t raw) noexcept {
    if ((raw & 1ULL) == 0ULL) return static_cast<int64_t>(raw >> 1);
    if (raw == 1ULL) return static_cast<int64_t>(1ULL << 63);
    return -static_cast<int64_t>(raw >> 1);
}

class FullBitcodeParser {
public:
    bool parse(const uint8_t *raw, size_t len, AirModule &mod, const char *entryHint = nullptr) {
        if (!raw || len < 4u) return false;

        // 1. Unwrap Apple `.metallib` ('MTLB') container if passed directly
        const uint8_t *bcData = raw;
        size_t         bcLen  = len;
        if (len >= 88u && raw[0] == 'M' && raw[1] == 'T' && raw[2] == 'L' && raw[3] == 'B') {
            MetallibView mv = parseMetallib(raw, len);
            if (!mv.valid || mv.functions.empty()) return false;
            const MetallibFunctionEntry *chosen = &mv.functions[0];
            if (entryHint && entryHint[0] != '\0') {
                for (const auto &e : mv.functions) {
                    if (e.name == entryHint) { chosen = &e; break; }
                }
            }
            if (chosen->bitcodeOff + chosen->bitcodeSize > len || chosen->bitcodeSize < 4u) return false;
            bcData = raw + chosen->bitcodeOff;
            bcLen  = static_cast<size_t>(chosen->bitcodeSize);
        }

        // 2. Scan small prefix if iOS bitcodeData has a leading header before wrapper/magic
        if (!(bcLen >= 4u && (rdLe32(bcData) == 0xDEC04342u || rdLe32(bcData) == 0x0B17C0DEu))) {
            const size_t scanLimit = (bcLen > 512u) ? 512u : bcLen;
            for (size_t off = 4u; off + 4u <= scanLimit; off += 4u) {
                const uint32_t m = rdLe32(bcData + off);
                if (m == 0xDEC04342u || m == 0x0B17C0DEu) {
                    bcData += off;
                    bcLen  -= off;
                    break;
                }
            }
        }

        // 3. Unwrap 20-byte LLVM Bitcode Wrapper (0x0B17C0DE) if present
        if (bcLen >= 20u && rdLe32(bcData) == 0x0B17C0DEu) {
            const uint32_t off = rdLe32(bcData + 8u);
            const uint32_t sz  = rdLe32(bcData + 12u);
            if (off > bcLen || sz > bcLen - off) return false;
            bcData = bcData + off;
            bcLen  = sz;
        }

        // 4. Pre-scan top-level blocks for STRTAB_BLOCK (23), which LLVM 5+ / Apple AIR
        //    emits AFTER MODULE_BLOCK (8) in the bitstream!
        {
            BitstreamReader pre(bcData, bcLen);
            if (!pre.hasValidMagic()) return false;
            prescanTopLevelStrtab(pre);
        }

        BitstreamReader r(bcData, bcLen);
        if (!r.hasValidMagic()) return false;

        mod_ = &mod;
        if (!parseBlock(r, /*blockId=*/0xFFFFFFFFu, /*abbrevWidth=*/2u)) {
            return false;
        }

        resolveEntryMetadata();
        mod.valid = true;
        return true;
    }

private:
    AirModule *mod_ = nullptr;
    std::string strtab_;
    uint32_t modVersion_ = 0u;
    std::unordered_map<uint32_t, std::vector<AbbrevDef>> blockInfoAbbrevs_;
    uint32_t currentBlockInfoBid_ = 0u;

    void prescanTopLevelStrtab(BitstreamReader &r) {
        while (!r.atEnd() && r.ok()) {
            const uint32_t abbrevId = static_cast<uint32_t>(r.readBits(2u));
            if (!r.ok() || abbrevId == kAbbrevEndBlock) break;
            if (abbrevId != kAbbrevEnterSubblock) break;
            const uint32_t subId     = static_cast<uint32_t>(r.readVbr(8u));
            const uint32_t subWidth  = static_cast<uint32_t>(r.readVbr(4u));
            r.alignTo32();
            const uint32_t subDwords = static_cast<uint32_t>(r.readBits(32u));
            if (!r.ok() || subWidth == 0u || subWidth > 32u) break;
            const uint64_t subEndBit = r.bitPos() + static_cast<uint64_t>(subDwords) * 32ULL;

            if (subId == bc::kStrtab) {
                // Parse only STRTAB_BLOCK to extract the blob early
                std::vector<AbbrevDef> localAbbrevs;
                std::vector<uint64_t> ops;
                std::string blob;
                while (r.bitPos() < subEndBit && r.ok()) {
                    const uint32_t aid = static_cast<uint32_t>(r.readBits(subWidth));
                    if (!r.ok() || aid == kAbbrevEndBlock) { r.alignTo32(); break; }
                    if (aid == kAbbrevDefineAbbrev) {
                        AbbrevDef def{};
                        if (!readAbbrevDef(r, def)) break;
                        localAbbrevs.push_back(std::move(def));
                    } else if (aid == kAbbrevUnabbrevRec) {
                        const uint32_t code = static_cast<uint32_t>(r.readVbr(6u));
                        const uint32_t nops = static_cast<uint32_t>(r.readVbr(6u));
                        ops.clear();
                        for (uint32_t i = 0; i < nops; ++i) ops.push_back(r.readVbr(6u));
                        if (code == 1u) strtab_ = opsToString(ops);
                    } else if (aid >= 4u && (aid - 4u) < localAbbrevs.size()) {
                        uint32_t code = 0u;
                        if (decodeAbbrevRecord(r, localAbbrevs[aid - 4u], code, ops, blob) && code == 1u) {
                            strtab_ = !blob.empty() ? blob : opsToString(ops);
                        }
                    } else {
                        break;
                    }
                }
            }
            // Jump to end of subblock cleanly
            while (r.bitPos() < subEndBit && r.ok()) {
                const uint64_t rem = subEndBit - r.bitPos();
                r.readBits(rem >= 32ULL ? 32u : static_cast<uint32_t>(rem));
            }
        }
    }

    // Module-level sequential value counter (globals + functions + module constants)
    uint32_t nextGlobalValId_   = 0u;
    int32_t  curConstTypeId_    = -1;
    std::string pendingStructName_;
    std::string pendingMdName_;

    // Function-level decode state
    int32_t  curFnIndex_        = -1;
    uint32_t fnNextValId_       = 0u;
    uint32_t fnCurBb_           = 0u;
    bool     inFunctionBlock_   = false;
    uint32_t nextDefFnCursor_   = 0u; // Next non-proto function in mod_->functions

    bool readAbbrevDef(BitstreamReader &r, AbbrevDef &def) {
        const uint32_t n = static_cast<uint32_t>(r.readVbr(5u));
        if (!r.ok() || n > 256u) return false;
        def.ops.reserve(n);
        for (uint32_t i = 0; i < n; ++i) {
            AbbrevOp op{};
            op.isLiteral = (r.readBits(1u) != 0ULL);
            if (op.isLiteral) {
                op.literal = r.readVbr(8u);
            } else {
                op.encoding = static_cast<uint32_t>(r.readBits(3u));
                if (op.encoding == bc::kEncFixed || op.encoding == bc::kEncVbr) {
                    op.param = static_cast<uint32_t>(r.readVbr(5u));
                }
            }
            if (!r.ok()) return false;
            def.ops.push_back(op);
        }
        return true;
    }

    uint64_t readScalarOp(BitstreamReader &r, const AbbrevOp &op) {
        if (op.isLiteral) return op.literal;
        switch (op.encoding) {
        case bc::kEncFixed: return op.param ? r.readBits(op.param) : 0ULL;
        case bc::kEncVbr:   return r.readVbr(op.param);
        case bc::kEncChar6: return static_cast<uint64_t>(decodeChar6(static_cast<uint32_t>(r.readBits(6u))));
        default:            return 0ULL;
        }
    }

    bool decodeAbbrevRecord(BitstreamReader &r,
                            const AbbrevDef &def,
                            uint32_t &outCode,
                            std::vector<uint64_t> &outOps,
                            std::string &outBlob) {
        if (def.ops.empty()) return false;
        outOps.clear();
        outBlob.clear();

        // First operand is always the record code
        outCode = static_cast<uint32_t>(readScalarOp(r, def.ops[0]));
        if (!r.ok()) return false;

        for (size_t i = 1; i < def.ops.size(); ++i) {
            const AbbrevOp &op = def.ops[i];
            if (!op.isLiteral && op.encoding == bc::kEncArray) {
                if (i + 1 >= def.ops.size()) return false;
                const AbbrevOp &elemOp = def.ops[i + 1];
                const uint32_t count = static_cast<uint32_t>(r.readVbr(6u));
                if (!r.ok() || count > 262144u) return false;
                outOps.reserve(outOps.size() + count);
                for (uint32_t j = 0; j < count; ++j) {
                    outOps.push_back(readScalarOp(r, elemOp));
                    if (!r.ok()) return false;
                }
                ++i; // consumed elemOp
            } else if (!op.isLiteral && op.encoding == bc::kEncBlob) {
                const uint32_t numBytes = static_cast<uint32_t>(r.readVbr(6u));
                r.alignTo32();
                if (!r.ok() || numBytes > (16u << 20)) return false;
                outBlob.resize(numBytes);
                for (uint32_t j = 0; j < numBytes; ++j) {
                    outBlob[j] = static_cast<char>(r.readBits(8u));
                    if (!r.ok()) return false;
                }
                r.alignTo32();
            } else {
                outOps.push_back(readScalarOp(r, op));
                if (!r.ok()) return false;
            }
        }
        return r.ok();
    }

    bool parseBlock(BitstreamReader &r, uint32_t blockId, uint32_t abbrevWidth) {
        std::vector<AbbrevDef> localAbbrevs;
        auto biIt = blockInfoAbbrevs_.find(blockId);
        if (biIt != blockInfoAbbrevs_.end()) {
            localAbbrevs = biIt->second;
        }

        if (blockId == bc::kFunction) {
            beginFunctionBlock();
        }

        std::vector<uint64_t> ops;
        std::string blob;

        while (!r.atEnd() && r.ok()) {
            const uint32_t abbrevId = static_cast<uint32_t>(r.readBits(abbrevWidth));
            if (!r.ok()) return false;

            if (abbrevId == kAbbrevEndBlock) {
                r.alignTo32();
                if (blockId == bc::kFunction) {
                    endFunctionBlock();
                }
                return true;
            } else if (abbrevId == kAbbrevEnterSubblock) {
                const uint32_t subId    = static_cast<uint32_t>(r.readVbr(8u));
                const uint32_t subWidth = static_cast<uint32_t>(r.readVbr(4u));
                r.alignTo32();
                const uint32_t subDwords = static_cast<uint32_t>(r.readBits(32u));
                if (!r.ok() || subWidth == 0u || subWidth > 32u) return false;
                const uint64_t subEndBit = r.bitPos() + static_cast<uint64_t>(subDwords) * 32ULL;

                // Skip summary/uselist/paramattr blocks we don't need for lowering
                if (subId == bc::kParamAttr || subId == bc::kParamAttrGroup ||
                    subId == bc::kUseList || subId == bc::kGlobalValSummary ||
                    subId == bc::kIdentification || subId == bc::kSymtab ||
                    subId == bc::kOperandBundle || subId == bc::kMetadataAttach ||
                    subId == bc::kMetadataKind) {
                    while (r.bitPos() < subEndBit && r.ok()) {
                        const uint64_t rem = subEndBit - r.bitPos();
                        r.readBits(rem >= 32ULL ? 32u : static_cast<uint32_t>(rem));
                    }
                    if (!r.ok()) return false;
                } else {
                    if (!parseBlock(r, subId, subWidth)) return false;
                }
            } else if (abbrevId == kAbbrevDefineAbbrev) {
                AbbrevDef def{};
                if (!readAbbrevDef(r, def)) return false;
                if (blockId == bc::kBlockInfo) {
                    blockInfoAbbrevs_[currentBlockInfoBid_].push_back(std::move(def));
                } else {
                    localAbbrevs.push_back(std::move(def));
                }
            } else if (abbrevId == kAbbrevUnabbrevRec) {
                const uint32_t code = static_cast<uint32_t>(r.readVbr(6u));
                const uint32_t nops = static_cast<uint32_t>(r.readVbr(6u));
                if (!r.ok() || nops > 65536u) return false;
                ops.clear();
                blob.clear();
                ops.reserve(nops);
                for (uint32_t i = 0; i < nops; ++i) {
                    ops.push_back(r.readVbr(6u));
                    if (!r.ok()) return false;
                }
                handleRecord(blockId, code, ops, blob);
            } else {
                const uint32_t idx = abbrevId - 4u;
                if (idx >= localAbbrevs.size()) return false;
                uint32_t code = 0u;
                if (!decodeAbbrevRecord(r, localAbbrevs[idx], code, ops, blob)) {
                    return false;
                }
                handleRecord(blockId, code, ops, blob);
            }
        }
        return (blockId == 0xFFFFFFFFu) && r.ok();
    }

    static std::string opsToString(const std::vector<uint64_t> &ops, size_t start = 0u) {
        std::string s;
        if (start >= ops.size()) return s;
        s.reserve(ops.size() - start);
        for (size_t i = start; i < ops.size(); ++i) {
            s.push_back(static_cast<char>(ops[i] & 0xFFu));
        }
        return s;
    }

    std::string sliceStrtab(uint64_t off, uint64_t len) const {
        if (off <= strtab_.size() && len <= strtab_.size() - off) {
            return strtab_.substr(static_cast<size_t>(off), static_cast<size_t>(len));
        }
        return {};
    }

    void beginFunctionBlock() {
        inFunctionBlock_ = true;
        curFnIndex_ = -1;
        while (nextDefFnCursor_ < mod_->functions.size()) {
            if (!mod_->functions[nextDefFnCursor_].isProto) {
                curFnIndex_ = static_cast<int32_t>(nextDefFnCursor_);
                nextDefFnCursor_++;
                break;
            }
            nextDefFnCursor_++;
        }
        fnCurBb_ = 0u;
        fnNextValId_ = nextGlobalValId_;
        if (curFnIndex_ >= 0) {
            AirFunction &fn = mod_->functions[static_cast<size_t>(curFnIndex_)];
            fn.argValueBase = fnNextValId_;
            if (fn.funcTypeId >= 0 && static_cast<size_t>(fn.funcTypeId) < mod_->types.size()) {
                const AirType &ft = mod_->types[static_cast<size_t>(fn.funcTypeId)];
                fn.numArgs = static_cast<uint32_t>(ft.members.size());
                fnNextValId_ += fn.numArgs;
            }
        }
    }

    void endFunctionBlock() {
        inFunctionBlock_ = false;
        curFnIndex_ = -1;
    }

    uint32_t resolveRelativeVal(uint64_t rawRel) const {
        const uint32_t cur = fnNextValId_;
        const uint32_t rel = static_cast<uint32_t>(rawRel);
        return (rel <= cur) ? (cur - rel) : rel;
    }

    void emitFnInst(AirInst inst, bool producesValue) {
        if (curFnIndex_ < 0) return;
        AirFunction &fn = mod_->functions[static_cast<size_t>(curFnIndex_)];
        if (fn.blocks.empty()) {
            fn.blocks.push_back(AirBasicBlock{0u, {}});
            fnCurBb_ = 0u;
        }
        if (fnCurBb_ >= fn.blocks.size()) {
            fnCurBb_ = static_cast<uint32_t>(fn.blocks.size() - 1u);
        }
        if (producesValue) {
            inst.resultId = fnNextValId_++;
        }
        const bool isTerm = (inst.op == AirInstOp::Ret || inst.op == AirInstOp::Br ||
                             inst.op == AirInstOp::Unreachable);
        fn.blocks[fnCurBb_].insts.push_back(std::move(inst));
        if (isTerm && fnCurBb_ + 1u < fn.blocks.size()) {
            fnCurBb_++;
        }
    }

    void handleRecord(uint32_t blockId,
                      uint32_t code,
                      const std::vector<uint64_t> &ops,
                      const std::string &blob) {
        if (blockId == bc::kBlockInfo) {
            if (code == bc::kBiSetBid && !ops.empty()) {
                currentBlockInfoBid_ = static_cast<uint32_t>(ops[0]);
            }
            return;
        }

        if (blockId == bc::kStrtab) {
            if (code == 1u) {
                if (!blob.empty()) strtab_ = blob;
                else strtab_ = opsToString(ops);
            }
            return;
        }

        if (blockId == bc::kModule) {
            handleModuleRecord(code, ops);
        } else if (blockId == bc::kTypeNew) {
            handleTypeRecord(code, ops);
        } else if (blockId == bc::kConstants) {
            handleConstantRecord(code, ops);
        } else if (blockId == bc::kValueSymtab) {
            handleValueSymtabRecord(code, ops);
        } else if (blockId == bc::kMetadata) {
            handleMetadataRecord(code, ops, blob);
        } else if (blockId == bc::kFunction) {
            handleFunctionRecord(code, ops);
        }
    }

    void handleModuleRecord(uint32_t code, const std::vector<uint64_t> &ops) {
        if (code == bc::kModVersion && !ops.empty()) {
            modVersion_ = static_cast<uint32_t>(ops[0]);
        } else if (code == bc::kModTriple) {
            mod_->triple = opsToString(ops);
        } else if (code == bc::kModDataLayout) {
            mod_->dataLayout = opsToString(ops);
        } else if (code == bc::kModGlobalVar) {
            const uint32_t vid = nextGlobalValId_++;
            const bool hasStrtab = (modVersion_ >= 2u) || (!strtab_.empty() && ops.size() >= 3u);
            if (hasStrtab && ops.size() >= 3u) {
                mod_->valueNames[vid] = sliceStrtab(ops[0], ops[1]);
                mod_->valueTypes[vid] = static_cast<int32_t>(ops[2]);
            } else if (!ops.empty()) {
                mod_->valueTypes[vid] = static_cast<int32_t>(ops[0]);
            }
        } else if (code == bc::kModFunction) {
            AirFunction fn{};
            fn.globalValueId = nextGlobalValId_++;
            size_t base = 0u;
            const bool hasStrtab = (modVersion_ >= 2u) || (!strtab_.empty() && ops.size() >= 7u);
            if (hasStrtab && ops.size() >= 7u) {
                fn.name = sliceStrtab(ops[0], ops[1]);
                base = 2u;
            }
            if (base + 5u <= ops.size()) {
                const int32_t ty = static_cast<int32_t>(ops[base + 0u]);
                // If ty is a pointer to function, unwrap to underlying Function type
                if (ty >= 0 && static_cast<size_t>(ty) < mod_->types.size() &&
                    mod_->types[static_cast<size_t>(ty)].kind == AirTypeKind::Pointer &&
                    mod_->types[static_cast<size_t>(ty)].elemType >= 0) {
                    fn.funcTypeId = mod_->types[static_cast<size_t>(ty)].elemType;
                } else {
                    fn.funcTypeId = ty;
                }
                fn.isProto = (ops[base + 2u] != 0ULL);
                mod_->valueTypes[fn.globalValueId] = fn.funcTypeId;
                if (!fn.name.empty()) {
                    mod_->valueNames[fn.globalValueId] = fn.name;
                }
            }
            mod_->functions.push_back(std::move(fn));
        }
    }

    void handleTypeRecord(uint32_t code, const std::vector<uint64_t> &ops) {
        if (code == bc::kTyNumEntry) {
            if (!ops.empty()) mod_->types.reserve(static_cast<size_t>(ops[0]));
            return;
        }
        if (code == bc::kTyStructName) {
            pendingStructName_ = opsToString(ops);
            return;
        }
        AirType t{};
        switch (code) {
        case bc::kTyVoid:     t.kind = AirTypeKind::Void; break;
        case bc::kTyHalf:     t.kind = AirTypeKind::Half;   t.bits = 16u; break;
        case bc::kTyFloat:    t.kind = AirTypeKind::Float;  t.bits = 32u; break;
        case bc::kTyDouble:   t.kind = AirTypeKind::Double; t.bits = 64u; break;
        case bc::kTyInteger:
            t.kind = AirTypeKind::Int;
            t.bits = ops.empty() ? 32u : static_cast<uint32_t>(ops[0]);
            break;
        case bc::kTyPointer:
            t.kind      = AirTypeKind::Pointer;
            t.elemType  = ops.empty() ? -1 : static_cast<int32_t>(ops[0]);
            t.addrSpace = (ops.size() >= 2u) ? static_cast<uint32_t>(ops[1]) : 0u;
            break;
        case bc::kTyOpaquePointer:
            t.kind      = AirTypeKind::Pointer;
            t.addrSpace = ops.empty() ? 0u : static_cast<uint32_t>(ops[0]);
            break;
        case bc::kTyVector:
            t.kind     = AirTypeKind::Vector;
            t.count    = ops.empty() ? 1u : static_cast<uint32_t>(ops[0]);
            t.elemType = (ops.size() >= 2u) ? static_cast<int32_t>(ops[1]) : -1;
            break;
        case bc::kTyArray:
            t.kind     = AirTypeKind::Array;
            t.count    = ops.empty() ? 0u : static_cast<uint32_t>(ops[0]);
            t.elemType = (ops.size() >= 2u) ? static_cast<int32_t>(ops[1]) : -1;
            break;
        case bc::kTyStructAnon:
        case bc::kTyStructNamed:
            t.kind = AirTypeKind::Struct;
            if (code == bc::kTyStructNamed) {
                t.name = std::move(pendingStructName_);
                pendingStructName_.clear();
            }
            for (size_t i = 1u; i < ops.size(); ++i) {
                t.members.push_back(static_cast<int32_t>(ops[i]));
            }
            break;
        case bc::kTyFunction:
            t.kind = AirTypeKind::Function;
            if (ops.size() >= 2u) {
                t.elemType = static_cast<int32_t>(ops[1]); // return type
                for (size_t i = 2u; i < ops.size(); ++i) {
                    t.members.push_back(static_cast<int32_t>(ops[i]));
                }
            }
            break;
        case bc::kTyMetadata: t.kind = AirTypeKind::Metadata; break;
        default:              t.kind = AirTypeKind::Other; break;
        }
        mod_->types.push_back(std::move(t));
    }

    void handleConstantRecord(uint32_t code, const std::vector<uint64_t> &ops) {
        if (code == bc::kCstSetType) {
            if (!ops.empty()) curConstTypeId_ = static_cast<int32_t>(ops[0]);
            return;
        }
        AirConstant c{};
        c.typeId = curConstTypeId_;
        switch (code) {
        case bc::kCstNull:
            c.isNull = true;
            break;
        case bc::kCstUndef:
        case bc::kCstPoison:
            c.isUndef = true;
            break;
        case bc::kCstInteger:
            if (!ops.empty()) {
                c.u64Val = static_cast<uint64_t>(decodeSignedVbr(ops[0]));
            }
            break;
        case bc::kCstFloat:
            c.isFloat = true;
            if (!ops.empty()) {
                c.u64Val = ops[0];
                if (curConstTypeId_ >= 0 && static_cast<size_t>(curConstTypeId_) < mod_->types.size()) {
                    const auto k = mod_->types[static_cast<size_t>(curConstTypeId_)].kind;
                    if (k == AirTypeKind::Float) {
                        uint32_t u = static_cast<uint32_t>(ops[0]);
                        float f = 0.0f;
                        std::memcpy(&f, &u, sizeof(f));
                        c.f64Val = static_cast<double>(f);
                    } else if (k == AirTypeKind::Double) {
                        std::memcpy(&c.f64Val, &c.u64Val, sizeof(c.f64Val));
                    }
                }
            }
            break;
        case bc::kCstAggregate:
        case bc::kCstData:
            c.elements = ops;
            break;
        default:
            break;
        }

        if (inFunctionBlock_ && curFnIndex_ >= 0) {
            const uint32_t vid = fnNextValId_++;
            mod_->functions[static_cast<size_t>(curFnIndex_)].localConstants[vid] = std::move(c);
        } else {
            const uint32_t vid = nextGlobalValId_++;
            mod_->valueConstants[vid] = c;
            mod_->globalConstants.push_back(std::move(c));
        }
    }

    void handleValueSymtabRecord(uint32_t code, const std::vector<uint64_t> &ops) {
        if ((code == bc::kVstEntry || code == bc::kVstFnEntry) && ops.size() >= 2u) {
            const uint32_t vid = static_cast<uint32_t>(ops[0]);
            const size_t nameStart = (code == bc::kVstFnEntry) ? 2u : 1u;
            std::string name = opsToString(ops, nameStart);
            if (!inFunctionBlock_) {
                mod_->valueNames[vid] = name;
                for (auto &fn : mod_->functions) {
                    if (fn.globalValueId == vid && fn.name.empty()) {
                        fn.name = name;
                    }
                }
            }
        }
    }

    void handleMetadataRecord(uint32_t code,
                              const std::vector<uint64_t> &ops,
                              const std::string &blob) {
        // Function-local METADATA_BLOCK (debug info) must not shift module-level metadata IDs.
        if (inFunctionBlock_) return;

        if (code == bc::kMdName) {
            pendingMdName_ = opsToString(ops);
            return;
        }
        if (code == bc::kMdNamedNode) {
            std::vector<int32_t> refs;
            for (uint64_t o : ops) refs.push_back(static_cast<int32_t>(o));
            mod_->namedMd[pendingMdName_] = std::move(refs);
            pendingMdName_.clear();
            return;
        }
        if (code == bc::kMdStringOld) {
            AirMdNode n{};
            n.isString = true;
            n.str = opsToString(ops);
            mod_->mdNodes.push_back(std::move(n));
        } else if (code == bc::kMdStrings && ops.size() >= 2u) {
            // Packed LLVM 6+ METADATA_STRINGS (code 35):
            //   ops[0]=count, ops[1]=charBase, blob[0..charBase)=VBR6 lengths, blob[charBase..)=chars
            const uint32_t count = static_cast<uint32_t>(ops[0]);
            const size_t charBase = static_cast<size_t>(ops[1]);
            if (charBase <= blob.size()) {
                BitstreamReader lbr(reinterpret_cast<const uint8_t *>(blob.data()), charBase);
                size_t cp = charBase;
                for (uint32_t i = 0; i < count; ++i) {
                    const uint64_t slen = lbr.readVbr(6u);
                    if (!lbr.ok() || slen > blob.size() - cp) break;
                    AirMdNode n{};
                    n.isString = true;
                    n.str.assign(blob.data() + cp, static_cast<size_t>(slen));
                    cp += static_cast<size_t>(slen);
                    mod_->mdNodes.push_back(std::move(n));
                }
            }
        } else if (code == bc::kMdValue && ops.size() >= 2u) {
            AirMdNode n{};
            n.isValue   = true;
            n.valTypeId = static_cast<int32_t>(ops[0]);
            n.valId     = static_cast<uint32_t>(ops[1]);
            mod_->mdNodes.push_back(std::move(n));
        } else if (code == bc::kMdNode || code == bc::kMdDistinctNode) {
            AirMdNode n{};
            for (uint64_t o : ops) n.operands.push_back(static_cast<int32_t>(o));
            mod_->mdNodes.push_back(std::move(n));
        } else if (code == bc::kMdKind ||
                   code == bc::kMdAttachment ||
                   code == bc::kMdGlobalDeclAtt ||
                   code == bc::kMdIndexOffset ||
                   code == bc::kMdIndex) {
            // Non-node metadata records do not allocate a metadata slot.
            return;
        } else {
            // Preserve slot indexing for debug-info/unhandled metadata node types (DILocation, etc.)
            mod_->mdNodes.push_back(AirMdNode{});
        }
    }

    void handleFunctionRecord(uint32_t code, const std::vector<uint64_t> &ops) {
        if (curFnIndex_ < 0) return;
        AirFunction &fn = mod_->functions[static_cast<size_t>(curFnIndex_)];

        if (code == bc::kFnDeclareBlocks && !ops.empty()) {
            const uint32_t nbb = static_cast<uint32_t>(ops[0]);
            fn.blocks.clear();
            fn.blocks.resize(nbb ? nbb : 1u);
            for (uint32_t i = 0; i < fn.blocks.size(); ++i) fn.blocks[i].index = i;
            fnCurBb_ = 0u;
            return;
        }

        AirInst inst{};
        switch (code) {
        case bc::kFnBinop:
            if (ops.size() >= 3u) {
                inst.op = AirInstOp::BinOp;
                inst.operands.push_back(resolveRelativeVal(ops[0]));
                inst.operands.push_back(resolveRelativeVal(ops[1]));
                inst.subOp = static_cast<uint32_t>(ops[2]);
                inst.flags = (ops.size() >= 4u) ? static_cast<uint32_t>(ops[3]) : 0u;
                emitFnInst(std::move(inst), true);
            }
            break;
        case bc::kFnUnaryOp:
            if (ops.size() >= 2u) {
                inst.op = AirInstOp::UnaryOp;
                inst.operands.push_back(resolveRelativeVal(ops[0]));
                inst.subOp = static_cast<uint32_t>(ops[1]);
                emitFnInst(std::move(inst), true);
            }
            break;
        case bc::kFnCast:
            if (ops.size() >= 3u) {
                inst.op     = AirInstOp::Cast;
                inst.operands.push_back(resolveRelativeVal(ops[0]));
                inst.typeId = static_cast<int32_t>(ops[1]);
                inst.subOp  = static_cast<uint32_t>(ops[2]);
                emitFnInst(std::move(inst), true);
            }
            break;
        case bc::kFnGep:
        case bc::kFnGepOld:
        case bc::kFnInboundsGepOld:
            if (ops.size() >= 2u) {
                inst.op = AirInstOp::Gep;
                size_t startIdx = 0u;
                if (code == bc::kFnGep && ops.size() >= 3u) {
                    inst.flags  = static_cast<uint32_t>(ops[0]);
                    inst.typeId = static_cast<int32_t>(ops[1]);
                    startIdx    = 2u;
                }
                for (size_t i = startIdx; i < ops.size(); ++i) {
                    inst.operands.push_back(resolveRelativeVal(ops[i]));
                }
                emitFnInst(std::move(inst), true);
            }
            break;
        case bc::kFnCmp:
        case bc::kFnCmp2:
            if (ops.size() >= 3u) {
                inst.op = AirInstOp::Cmp;
                inst.operands.push_back(resolveRelativeVal(ops[0]));
                inst.operands.push_back(resolveRelativeVal(ops[1]));
                inst.subOp = static_cast<uint32_t>(ops[2]);
                emitFnInst(std::move(inst), true);
            }
            break;
        case bc::kFnSelect:
        case bc::kFnVSelect:
            if (ops.size() >= 3u) {
                inst.op = AirInstOp::Select;
                inst.operands.push_back(resolveRelativeVal(ops[0])); // trueVal
                inst.operands.push_back(resolveRelativeVal(ops[1])); // falseVal
                inst.operands.push_back(resolveRelativeVal(ops[2])); // cond
                emitFnInst(std::move(inst), true);
            }
            break;
        case bc::kFnLoad:
            if (ops.size() >= 2u) {
                inst.op = AirInstOp::Load;
                inst.operands.push_back(resolveRelativeVal(ops[0]));
                // New LLVM LOAD: [ptr, type, align, isVolatile]
                if (ops.size() >= 4u) {
                    inst.typeId = static_cast<int32_t>(ops[1]);
                    inst.flags  = static_cast<uint32_t>(ops[2]);
                } else {
                    inst.flags  = static_cast<uint32_t>(ops[1]);
                }
                emitFnInst(std::move(inst), true);
            }
            break;
        case bc::kFnStore:
        case bc::kFnStoreOld:
            if (ops.size() >= 3u) {
                inst.op = AirInstOp::Store;
                inst.operands.push_back(resolveRelativeVal(ops[0])); // ptr
                inst.operands.push_back(resolveRelativeVal(ops[1])); // val
                inst.flags = static_cast<uint32_t>(ops[2]);          // align
                emitFnInst(std::move(inst), false);
            }
            break;
        case bc::kFnExtractElt:
            if (ops.size() >= 2u) {
                inst.op = AirInstOp::ExtractElt;
                inst.operands.push_back(resolveRelativeVal(ops[0]));
                inst.operands.push_back(resolveRelativeVal(ops[1]));
                emitFnInst(std::move(inst), true);
            }
            break;
        case bc::kFnInsertElt:
            if (ops.size() >= 3u) {
                inst.op = AirInstOp::InsertElt;
                inst.operands.push_back(resolveRelativeVal(ops[0]));
                inst.operands.push_back(resolveRelativeVal(ops[1]));
                inst.operands.push_back(resolveRelativeVal(ops[2]));
                emitFnInst(std::move(inst), true);
            }
            break;
        case bc::kFnExtractVal:
            if (ops.size() >= 2u) {
                inst.op = AirInstOp::ExtractVal;
                inst.operands.push_back(resolveRelativeVal(ops[0]));
                inst.subOp = static_cast<uint32_t>(ops[1]);
                emitFnInst(std::move(inst), true);
            }
            break;
        case bc::kFnInsertVal:
            if (ops.size() >= 3u) {
                inst.op = AirInstOp::InsertVal;
                inst.operands.push_back(resolveRelativeVal(ops[0]));
                inst.operands.push_back(resolveRelativeVal(ops[1]));
                inst.subOp = static_cast<uint32_t>(ops[2]);
                emitFnInst(std::move(inst), true);
            }
            break;
        case bc::kFnCall:
            if (ops.size() >= 3u) {
                inst.op = AirInstOp::Call;
                // [paramAttr, ccFlags, (optional fty if ccFlags bit15), calleeVal, args...]
                const uint64_t ccFlags = ops[1];
                size_t idx = 2u;
                if ((ccFlags & (1ULL << 15)) != 0ULL && idx < ops.size()) {
                    inst.typeId = static_cast<int32_t>(ops[idx++]);
                }
                if (idx < ops.size()) {
                    const uint32_t calleeVid = resolveRelativeVal(ops[idx++]);
                    inst.operands.push_back(calleeVid);
                    auto nit = mod_->valueNames.find(calleeVid);
                    if (nit != mod_->valueNames.end()) inst.calleeName = nit->second;
                    while (idx < ops.size()) {
                        inst.operands.push_back(resolveRelativeVal(ops[idx++]));
                    }
                    bool isVoid = false;
                    if (inst.typeId >= 0 && static_cast<size_t>(inst.typeId) < mod_->types.size()) {
                        const auto &ft = mod_->types[static_cast<size_t>(inst.typeId)];
                        if (ft.kind == AirTypeKind::Function && ft.elemType >= 0 &&
                            static_cast<size_t>(ft.elemType) < mod_->types.size() &&
                            mod_->types[static_cast<size_t>(ft.elemType)].kind == AirTypeKind::Void) {
                            isVoid = true;
                        }
                    }
                    emitFnInst(std::move(inst), !isVoid);
                }
            }
            break;
        case bc::kFnPhi:
            if (!ops.empty()) {
                inst.op = AirInstOp::Phi;
                inst.typeId = static_cast<int32_t>(ops[0]);
                for (size_t i = 1u; i + 1u < ops.size(); i += 2u) {
                    const int64_t delta = decodeSignedVbr(ops[i]);
                    const uint32_t vid = static_cast<uint32_t>(static_cast<int64_t>(fnNextValId_) - delta);
                    inst.operands.push_back(vid);
                    inst.operands.push_back(static_cast<uint32_t>(ops[i + 1u])); // pred BB
                }
                emitFnInst(std::move(inst), true);
            }
            break;
        case bc::kFnBr:
            inst.op = AirInstOp::Br;
            if (ops.size() == 1u) {
                inst.operands.push_back(static_cast<uint32_t>(ops[0])); // uncond target BB
            } else if (ops.size() >= 3u) {
                inst.operands.push_back(static_cast<uint32_t>(ops[0])); // true BB
                inst.operands.push_back(static_cast<uint32_t>(ops[1])); // false BB
                inst.operands.push_back(resolveRelativeVal(ops[2]));    // cond val
            }
            emitFnInst(std::move(inst), false);
            break;
        case bc::kFnRet:
            inst.op = AirInstOp::Ret;
            if (!ops.empty()) {
                inst.operands.push_back(resolveRelativeVal(ops[0]));
            }
            emitFnInst(std::move(inst), false);
            break;
        case bc::kFnUnreachable:
            inst.op = AirInstOp::Unreachable;
            emitFnInst(std::move(inst), false);
            break;
        default:
            break;
        }
    }

    const AirMdNode *getMd(int32_t ref1Based) const {
        if (ref1Based <= 0) return nullptr;
        const size_t idx = static_cast<size_t>(ref1Based - 1);
        return (idx < mod_->mdNodes.size()) ? &mod_->mdNodes[idx] : nullptr;
    }

    std::string mdStr(int32_t ref1Based) const {
        const AirMdNode *n = getMd(ref1Based);
        return (n && n->isString) ? n->str : std::string{};
    }

    uint32_t mdConstU32(int32_t ref1Based, uint32_t fallback = 0u) const {
        const AirMdNode *n = getMd(ref1Based);
        if (!n || !n->isValue) return fallback;
        auto it = mod_->valueConstants.find(n->valId);
        return (it != mod_->valueConstants.end()) ? static_cast<uint32_t>(it->second.u64Val) : fallback;
    }

    void parseAirEntryList(const char *namedKey, ShaderStage stage) {
        auto it = mod_->namedMd.find(namedKey);
        if (it == mod_->namedMd.end()) return;
        for (int32_t entryIdx : it->second) {
            // namedMd stores 0-based node indices in LLVM bitcode
            if (entryIdx < 0 || static_cast<size_t>(entryIdx) >= mod_->mdNodes.size()) continue;
            const AirMdNode &entry = mod_->mdNodes[static_cast<size_t>(entryIdx)];
            if (entry.operands.empty()) continue;

            // operand 0 = MDValue pointing to the entry Function
            const AirMdNode *fnValMd = getMd(entry.operands[0]);
            if (!fnValMd || !fnValMd->isValue) continue;

            AirFunction *targetFn = nullptr;
            for (auto &f : mod_->functions) {
                if (f.globalValueId == fnValMd->valId) {
                    targetFn = &f;
                    break;
                }
            }
            if (!targetFn) continue;
            targetFn->stage = stage;

            // operand 2 (if present) = argument metadata tuple !{ !arg0, !arg1, ... }
            const int32_t argListRef = (entry.operands.size() >= 3u) ? entry.operands[2] : 0;
            const AirMdNode *argList = getMd(argListRef);
            if (!argList) continue;

            for (int32_t argRef : argList->operands) {
                const AirMdNode *argNode = getMd(argRef);
                if (!argNode || argNode->operands.size() < 2u) continue;
                AirParamBinding pb{};
                pb.argIndex = mdConstU32(argNode->operands[0], 0u);

                // Scan metadata tags on this argument
                for (size_t k = 1u; k < argNode->operands.size(); ++k) {
                    const std::string tag = mdStr(argNode->operands[k]);
                    if (tag == "air.buffer") {
                        pb.kind = AirParamKind::Buffer;
                    } else if (tag == "air.texture") {
                        pb.kind = AirParamKind::Texture;
                    } else if (tag == "air.sampler") {
                        pb.kind = AirParamKind::Sampler;
                    } else if (tag == "air.thread_position_in_grid") {
                        pb.kind = AirParamKind::ThreadPositionInGrid;
                    } else if (tag == "air.thread_position_in_threadgroup") {
                        pb.kind = AirParamKind::ThreadPositionInThreadgroup;
                    } else if (tag == "air.threadgroup_position_in_grid") {
                        pb.kind = AirParamKind::ThreadgroupPositionInGrid;
                    } else if (tag == "air.threads_per_threadgroup") {
                        pb.kind = AirParamKind::ThreadsPerThreadgroup;
                    } else if (tag == "air.thread_index_in_threadgroup") {
                        pb.kind = AirParamKind::ThreadIndexInThreadgroup;
                    } else if (tag == "air.vertex_id") {
                        pb.kind = AirParamKind::VertexId;
                    } else if (tag == "air.instance_id") {
                        pb.kind = AirParamKind::InstanceId;
                    } else if (tag == "air.color" && stage == ShaderStage::Fragment) {
                        targetFn->usesFbFetch = true;
                    } else if (tag == "air.location_index" && k + 1u < argNode->operands.size()) {
                        pb.locationIndex = mdConstU32(argNode->operands[k + 1u], 0u);
                    } else if (tag == "air.read") {
                        pb.readOnly = true;
                    } else if (tag == "air.write" || tag == "air.read_write") {
                        pb.readOnly = false;
                    }
                }
                if (pb.kind == AirParamKind::Buffer && pb.readOnly && pb.locationIndex < 32u) {
                    targetFn->constBufMask |= (1u << pb.locationIndex);
                }
                targetFn->params.push_back(pb);
            }
        }
    }

    void resolveEntryMetadata() {
        parseAirEntryList("air.kernel",   ShaderStage::Kernel);
        parseAirEntryList("air.vertex",   ShaderStage::Vertex);
        parseAirEntryList("air.fragment", ShaderStage::Fragment);
    }
};

} // namespace detail

inline bool decodeAirBitcode(const uint8_t *data, size_t len, AirModule &outModule, const char *entryHint = nullptr) {
    outModule = AirModule{};
    detail::FullBitcodeParser p;
    return p.parse(data, len, outModule, entryHint);
}

} // namespace a830::air
