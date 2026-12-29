// SPDX-License-Identifier: MIT
//
// test_m2_air_bitcode_and_gen8.cpp -- Host ASan/UBSan test suite verifying:
//   1. Full zero-libLLVM LLVM Bitcode decoder (`a830_air_bitcode.hpp`):
//      - 0x0B17C0DE Bitcode Wrapper unwrapping
//      - BLOCKINFO_BLOCK + DEFINE_ABBREV (Fixed, VBR, Char6, Array, Blob)
//      - STRTAB_BLOCK + TYPE_BLOCK_ID_NEW + CONSTANTS_BLOCK
//      - METADATA_BLOCK `!air.kernel` parameter binding & `constBufMask`
//      - FUNCTION_BLOCK SSA instruction decode (GEP, Load, BinOp, Store, Ret)
//   2. Verified Adreno 830v2 Gen8 PM4 hardware emitters (`a830_gen8_regs.hpp`):
//      - SP_CS_* registers (THREAD128 on A830, SP_CS_INSTR_SIZE=0xa9bc, SP_CS_NDRANGE_0=0xa9d4)
//      - CP_LOAD_STATE6_FRAG direct push constants (SB6_CS_SHADER=13, ST6_CONSTANTS=1)
//      - CP_SET_MARKER RM6_COMPUTE=8 + CP_EXEC_CS + CACHE_CLEAN(0x31)/CACHE_INVALIDATE7(0x33)
//      - Silicon-verified A2D UBWC 5.0 solid fill packet stream

#include "a830_air_bitcode.hpp"
#include "a830_gen8_regs.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace a830::air;
using namespace a830::pm4;
using namespace a830::gen8;

namespace {

class BitWriter {
public:
    void writeBits(uint64_t val, uint32_t width) {
        for (uint32_t i = 0; i < width; ++i) {
            const uint32_t byteIdx = bitPos_ >> 3;
            const uint32_t bitIdx  = bitPos_ & 7u;
            if (byteIdx >= buf_.size()) buf_.push_back(0u);
            if ((val >> i) & 1ULL) buf_[byteIdx] |= static_cast<uint8_t>(1u << bitIdx);
            bitPos_++;
        }
    }

    void writeVbr(uint64_t val, uint32_t width) {
        const uint64_t mask = (1ULL << (width - 1u)) - 1ULL;
        const uint64_t cont = (1ULL << (width - 1u));
        do {
            uint64_t chunk = val & mask;
            val >>= (width - 1u);
            if (val != 0ULL) chunk |= cont;
            writeBits(chunk, width);
        } while (val != 0ULL);
    }

    void align32() {
        while ((bitPos_ & 31u) != 0u) writeBits(0u, 1u);
    }

    size_t enterSubblock(uint32_t curW, uint32_t blockId, uint32_t newW) {
        writeBits(kAbbrevEnterSubblock, curW);
        writeVbr(blockId, 8u);
        writeVbr(newW, 4u);
        align32();
        const size_t sizeOff = buf_.size();
        writeBits(0u, 32u); // patched in endSubblock
        return sizeOff;
    }

    void endSubblock(uint32_t curW, size_t sizeOff) {
        writeBits(kAbbrevEndBlock, curW);
        align32();
        const uint32_t dwords = static_cast<uint32_t>((buf_.size() - (sizeOff + 4u)) / 4u);
        buf_[sizeOff + 0u] = static_cast<uint8_t>(dwords & 0xFFu);
        buf_[sizeOff + 1u] = static_cast<uint8_t>((dwords >> 8) & 0xFFu);
        buf_[sizeOff + 2u] = static_cast<uint8_t>((dwords >> 16) & 0xFFu);
        buf_[sizeOff + 3u] = static_cast<uint8_t>((dwords >> 24) & 0xFFu);
    }

    void writeUnabbrev(uint32_t curW, uint32_t code, const std::vector<uint64_t> &ops) {
        writeBits(kAbbrevUnabbrevRec, curW);
        writeVbr(code, 6u);
        writeVbr(ops.size(), 6u);
        for (uint64_t v : ops) writeVbr(v, 6u);
    }

    void writeStrRec(uint32_t curW, uint32_t code, const std::string &s) {
        std::vector<uint64_t> ops;
        ops.reserve(s.size());
        for (unsigned char c : s) ops.push_back(c);
        writeUnabbrev(curW, code, ops);
    }

    const std::vector<uint8_t> &bytes() const { return buf_; }

private:
    std::vector<uint8_t> buf_;
    uint32_t bitPos_ = 0u;
};

static std::vector<uint8_t> buildSyntheticAirBitcodeWrapped() {
    BitWriter bw;
    // 'B','C',0xC0,0xDE
    bw.writeBits(0xDEC04342u, 32u);

    // STRTAB_BLOCK (23) with Blob abbreviation!
    size_t stOff = bw.enterSubblock(2u, bc::kStrtab, 3u);
    // DEFINE_ABBREV #4: [Lit(1), Blob]
    bw.writeBits(kAbbrevDefineAbbrev, 3u);
    bw.writeVbr(2u, 5u);
    bw.writeBits(1u, 1u); bw.writeVbr(1u, 8u);           // literal 1 (STRTAB_BLOB)
    bw.writeBits(0u, 1u); bw.writeBits(bc::kEncBlob, 3u); // Blob
    // Emit abbrev #4 with "smoke_kernel"
    const std::string stData = "smoke_kernel";
    bw.writeBits(4u, 3u);
    bw.writeVbr(stData.size(), 6u);
    bw.align32();
    for (unsigned char c : stData) bw.writeBits(c, 8u);
    bw.align32();
    bw.endSubblock(3u, stOff);

    // MODULE_BLOCK (8)
    size_t modOff = bw.enterSubblock(2u, bc::kModule, 3u);
    bw.writeStrRec(3u, bc::kModTriple, "air64-apple-ios17.0.0");

    // TYPE_BLOCK_ID_NEW (17):
    //   0: void
    //   1: i32
    //   2: ptr addrspace(1) -> i32  (device uint32_t *)
    //   3: void(ptr1, ptr1, i32)
    size_t tyOff = bw.enterSubblock(3u, bc::kTypeNew, 3u);
    bw.writeUnabbrev(3u, bc::kTyNumEntry, {4u});
    bw.writeUnabbrev(3u, bc::kTyVoid, {});
    bw.writeUnabbrev(3u, bc::kTyInteger, {32u});
    bw.writeUnabbrev(3u, bc::kTyPointer, {1u, 1u});
    bw.writeUnabbrev(3u, bc::kTyFunction, {0u, 0u, 2u, 2u, 1u});
    bw.endSubblock(3u, tyOff);

    // MODULE_CODE_FUNCTION: globalValueId = 0 ("smoke_kernel", type=3, isProto=0)
    bw.writeUnabbrev(3u, bc::kModFunction, {0u, 12u, 3u, 0u, 0u, 0u, 0u});

    // Global CONSTANTS_BLOCK (11):
    //   val 1: i32 0 (arg 0 / loc 0)
    //   val 2: i32 1 (arg 1 / loc 1)
    //   val 3: i32 2 (arg 2)
    size_t gcOff = bw.enterSubblock(3u, bc::kConstants, 3u);
    bw.writeUnabbrev(3u, bc::kCstSetType, {1u});
    bw.writeUnabbrev(3u, bc::kCstInteger, {0u});   // 0 -> signed 0
    bw.writeUnabbrev(3u, bc::kCstInteger, {2u});   // 2 -> signed 1
    bw.writeUnabbrev(3u, bc::kCstInteger, {4u});   // 4 -> signed 2
    bw.endSubblock(3u, gcOff);

    // METADATA_BLOCK (15):
    //   md1: "air.buffer"
    //   md2: "air.location_index"
    //   md3: "air.read"
    //   md4: "air.write"
    //   md5: "air.thread_position_in_grid"
    //   md6: val(i32, 1 -> const 0)
    //   md7: val(i32, 2 -> const 1)
    //   md8: val(i32, 3 -> const 2)
    //   md9: val(fn, 0 -> smoke_kernel)
    //   md10: arg0 = {md6(0), md1("air.buffer"), md2("air.location_index"), md6(0), md3("air.read")}
    //   md11: arg1 = {md7(1), md1("air.buffer"), md2("air.location_index"), md7(1), md4("air.write")}
    //   md12: arg2 = {md8(2), md5("air.thread_position_in_grid")}
    //   md13: argList = {md10, md11, md12}
    //   md14: kernelEntry = {md9(fn), 0(null), md13(argList)} (0-based index 13!)
    //   NAMED_NODE "air.kernel" -> {13}
    size_t mdOff = bw.enterSubblock(3u, bc::kMetadata, 3u);
    bw.writeStrRec(3u, bc::kMdStringOld, "air.buffer");                  // 1
    bw.writeStrRec(3u, bc::kMdStringOld, "air.location_index");          // 2
    bw.writeStrRec(3u, bc::kMdStringOld, "air.read");                    // 3
    bw.writeStrRec(3u, bc::kMdStringOld, "air.write");                   // 4
    bw.writeStrRec(3u, bc::kMdStringOld, "air.thread_position_in_grid"); // 5
    bw.writeUnabbrev(3u, bc::kMdValue, {1u, 1u});                        // 6 (const 0)
    bw.writeUnabbrev(3u, bc::kMdValue, {1u, 2u});                        // 7 (const 1)
    bw.writeUnabbrev(3u, bc::kMdValue, {1u, 3u});                        // 8 (const 2)
    bw.writeUnabbrev(3u, bc::kMdValue, {3u, 0u});                        // 9 (fn 0)
    bw.writeUnabbrev(3u, bc::kMdNode, {6u, 1u, 2u, 6u, 3u});             // 10 (arg0 read buf0)
    bw.writeUnabbrev(3u, bc::kMdNode, {7u, 1u, 2u, 7u, 4u});             // 11 (arg1 write buf1)
    bw.writeUnabbrev(3u, bc::kMdNode, {8u, 5u});                         // 12 (arg2 tid)
    bw.writeUnabbrev(3u, bc::kMdNode, {10u, 11u, 12u});                  // 13 (argList)
    bw.writeUnabbrev(3u, bc::kMdNode, {9u, 0u, 13u});                    // 14 (entry, idx 13)
    bw.writeStrRec(3u, bc::kMdName, "air.kernel");
    bw.writeUnabbrev(3u, bc::kMdNamedNode, {13u});
    bw.endSubblock(3u, mdOff);

    // FUNCTION_BLOCK (12) for smoke_kernel:
    //   Global vals = 0..3 (nextGlobalValId_ = 4)
    //   Args: 4 = src*, 5 = dst*, 6 = tid
    //   Local const: 7 = i32 42
    //   Inst 8: GEP(src=4, idx=6)           rel: (8-4)=4, (8-6)=2
    //   Inst 9: LOAD(ptr=8, ty=i32(1))      rel: (9-8)=1
    //   Inst 10: ADD(lhs=9, rhs=7)          rel: (10-9)=1, (10-7)=3
    //   Inst 11: GEP(dst=5, idx=6)          rel: (11-5)=6, (11-6)=5
    //   STORE(ptr=11, val=10)               rel: (12-11)=1, (12-10)=2
    //   RET()
    size_t fnOff = bw.enterSubblock(3u, bc::kFunction, 3u);
    bw.writeUnabbrev(3u, bc::kFnDeclareBlocks, {1u});
    size_t lcOff = bw.enterSubblock(3u, bc::kConstants, 3u);
    bw.writeUnabbrev(3u, bc::kCstSetType, {1u});
    bw.writeUnabbrev(3u, bc::kCstInteger, {84u}); // 84 >> 1 = 42 -> val 7
    bw.endSubblock(3u, lcOff);
    bw.writeUnabbrev(3u, bc::kFnGep, {1u, 1u, 4u, 2u});      // val 8
    bw.writeUnabbrev(3u, bc::kFnLoad, {1u, 1u, 3u, 0u});     // val 9
    bw.writeUnabbrev(3u, bc::kFnBinop, {1u, 3u, 0u});        // val 10 = ADD
    bw.writeUnabbrev(3u, bc::kFnGep, {1u, 1u, 6u, 5u});      // val 11
    bw.writeUnabbrev(3u, bc::kFnStore, {1u, 2u, 3u, 0u});
    bw.writeUnabbrev(3u, bc::kFnRet, {});
    bw.endSubblock(3u, fnOff);

    bw.endSubblock(3u, modOff);

    // Wrap in 20-byte LLVM Bitcode Wrapper (0x0B17C0DE) to verify wrapper unwrapping!
    const auto &rawBc = bw.bytes();
    std::vector<uint8_t> wrapped(20u + rawBc.size(), 0u);
    auto put32 = [&](size_t off, uint32_t v) {
        wrapped[off + 0u] = static_cast<uint8_t>(v & 0xFFu);
        wrapped[off + 1u] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        wrapped[off + 2u] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        wrapped[off + 3u] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    };
    put32(0u, 0x0B17C0DEu);
    put32(4u, 0u);
    put32(8u, 20u);
    put32(12u, static_cast<uint32_t>(rawBc.size()));
    put32(16u, 0u);
    std::memcpy(wrapped.data() + 20u, rawBc.data(), rawBc.size());
    return wrapped;
}

static void test_air_full_bitcode_decode() {
    const auto blob = buildSyntheticAirBitcodeWrapped();
    AirModule mod{};
    assert(decodeAirBitcode(blob.data(), blob.size(), mod));
    assert(mod.valid);
    assert(mod.triple == "air64-apple-ios17.0.0");
    assert(mod.types.size() == 4u);

    const AirFunction *fn = mod.findEntry("smoke_kernel");
    assert(fn != nullptr);
    assert(fn->stage == ShaderStage::Kernel);
    assert(fn->numArgs == 3u);
    assert(fn->params.size() == 3u);
    assert(fn->params[0].kind == AirParamKind::Buffer && fn->params[0].locationIndex == 0u && fn->params[0].readOnly);
    assert(fn->params[1].kind == AirParamKind::Buffer && fn->params[1].locationIndex == 1u && !fn->params[1].readOnly);
    assert(fn->params[2].kind == AirParamKind::ThreadPositionInGrid);
    assert(fn->constBufMask == 0x1u); // Only buffer 0 is read-only (isam candidate)!

    assert(fn->blocks.size() == 1u);
    assert(fn->blocks[0].insts.size() == 6u);
    assert(fn->blocks[0].insts[0].op == AirInstOp::Gep && fn->blocks[0].insts[0].operands[0] == 4u && fn->blocks[0].insts[0].operands[1] == 6u);
    assert(fn->blocks[0].insts[1].op == AirInstOp::Load && fn->blocks[0].insts[1].operands[0] == 8u);
    assert(fn->blocks[0].insts[2].op == AirInstOp::BinOp && fn->blocks[0].insts[2].operands[0] == 9u && fn->blocks[0].insts[2].operands[1] == 7u);
    assert(fn->blocks[0].insts[3].op == AirInstOp::Gep && fn->blocks[0].insts[3].operands[0] == 5u && fn->blocks[0].insts[3].operands[1] == 6u);
    assert(fn->blocks[0].insts[4].op == AirInstOp::Store && fn->blocks[0].insts[4].operands[0] == 11u && fn->blocks[0].insts[4].operands[1] == 10u);
    assert(fn->blocks[0].insts[5].op == AirInstOp::Ret);

    std::printf("  [PASS] test_air_full_bitcode_decode (0x0B17C0DE + STRTAB blob + !air.kernel + 6 SSA insts)\n");
}

static void test_air_packed_md_strings_vbr6() {
    BitWriter bw;
    bw.writeBits(0xDEC04342u, 32u);

    // MODULE_BLOCK (8) using LLVM 6+ METADATA_STRINGS (code 35, VBR6 lengths) + non-slot records!
    size_t modOff = bw.enterSubblock(2u, bc::kModule, 3u);
    bw.writeStrRec(3u, bc::kModTriple, "air64-apple-ios26.0.0");

    size_t tyOff = bw.enterSubblock(3u, bc::kTypeNew, 3u);
    bw.writeUnabbrev(3u, bc::kTyNumEntry, {4u});
    bw.writeUnabbrev(3u, bc::kTyVoid, {});
    bw.writeUnabbrev(3u, bc::kTyInteger, {32u});
    bw.writeUnabbrev(3u, bc::kTyPointer, {1u, 1u});
    bw.writeUnabbrev(3u, bc::kTyFunction, {0u, 0u, 2u, 1u});
    bw.endSubblock(3u, tyOff);

    // Global function 0 (named via VALUE_SYMTAB)
    bw.writeUnabbrev(3u, bc::kModFunction, {3u, 0u, 0u, 0u, 0u});

    size_t gcOff = bw.enterSubblock(3u, bc::kConstants, 3u);
    bw.writeUnabbrev(3u, bc::kCstSetType, {1u});
    bw.writeUnabbrev(3u, bc::kCstInteger, {0u}); // val 1 -> 0
    bw.writeUnabbrev(3u, bc::kCstInteger, {2u}); // val 2 -> 1
    bw.endSubblock(3u, gcOff);

    size_t vsOff = bw.enterSubblock(3u, bc::kValueSymtab, 3u);
    {
        std::vector<uint64_t> ops = {0u};
        for (unsigned char c : std::string("vbr6_kernel")) ops.push_back(c);
        bw.writeUnabbrev(3u, bc::kVstEntry, ops);
    }
    bw.endSubblock(3u, vsOff);

    size_t mdOff = bw.enterSubblock(3u, bc::kMetadata, 3u);
    // Non-slot record BEFORE strings must NOT shift metadata IDs!
    bw.writeUnabbrev(3u, bc::kMdIndexOffset, {0u, 0u});
    // Define abbrev #4: [Lit(35), VBR(6), VBR(6), Blob] for METADATA_STRINGS
    bw.writeBits(kAbbrevDefineAbbrev, 3u);
    bw.writeVbr(4u, 5u);
    bw.writeBits(1u, 1u); bw.writeVbr(bc::kMdStrings, 8u);
    bw.writeBits(0u, 1u); bw.writeBits(bc::kEncVbr, 3u); bw.writeVbr(6u, 5u);
    bw.writeBits(0u, 1u); bw.writeBits(bc::kEncVbr, 3u); bw.writeVbr(6u, 5u);
    bw.writeBits(0u, 1u); bw.writeBits(bc::kEncBlob, 3u);

    const std::vector<std::string> strs = {
        "air.buffer",                  // md1
        "air.location_index",          // md2
        "air.thread_position_in_grid", // md3
    };
    BitWriter lenBw;
    for (const auto &s : strs) lenBw.writeVbr(s.size(), 6u);
    const auto &lenBytes = lenBw.bytes();
    std::string blob(reinterpret_cast<const char *>(lenBytes.data()), lenBytes.size());
    const size_t charBase = blob.size();
    for (const auto &s : strs) blob += s;

    bw.writeBits(4u, 3u);
    bw.writeVbr(strs.size(), 6u);
    bw.writeVbr(charBase, 6u);
    bw.writeVbr(blob.size(), 6u);
    bw.align32();
    for (unsigned char c : blob) bw.writeBits(c, 8u);
    bw.align32();

    // Non-slot records BETWEEN nodes must NOT shift IDs!
    bw.writeUnabbrev(3u, bc::kMdAttachment, {0u, 1u});
    bw.writeUnabbrev(3u, bc::kMdGlobalDeclAtt, {0u, 1u});
    bw.writeUnabbrev(3u, bc::kMdValue, {1u, 1u});            // md4 (const 0)
    bw.writeUnabbrev(3u, bc::kMdValue, {1u, 2u});            // md5 (const 1)
    bw.writeUnabbrev(3u, bc::kMdValue, {3u, 0u});            // md6 (fn 0)
    bw.writeUnabbrev(3u, bc::kMdNode, {4u, 1u, 2u, 4u});     // md7 (arg0 = buffer(0))
    bw.writeUnabbrev(3u, bc::kMdNode, {5u, 3u});             // md8 (arg1 = tid)
    bw.writeUnabbrev(3u, bc::kMdNode, {7u, 8u});             // md9 (argList)
    bw.writeUnabbrev(3u, bc::kMdNode, {6u, 0u, 9u});         // md10 (entry, idx 9)
    bw.writeUnabbrev(3u, bc::kMdIndex, {1u, 2u});            // non-slot
    bw.writeStrRec(3u, bc::kMdName, "air.kernel");
    bw.writeUnabbrev(3u, bc::kMdNamedNode, {9u});
    bw.endSubblock(3u, mdOff);

    // Function block containing a nested function-local METADATA_BLOCK (must be ignored)
    size_t fnOff = bw.enterSubblock(3u, bc::kFunction, 3u);
    bw.writeUnabbrev(3u, bc::kFnDeclareBlocks, {1u});
    size_t fnMdOff = bw.enterSubblock(3u, bc::kMetadata, 3u);
    bw.writeStrRec(3u, bc::kMdStringOld, "fn_local_debug_ignored");
    bw.endSubblock(3u, fnMdOff);
    bw.writeUnabbrev(3u, bc::kFnRet, {});
    bw.endSubblock(3u, fnOff);

    bw.endSubblock(3u, modOff);

    AirModule mod{};
    assert(decodeAirBitcode(bw.bytes().data(), bw.bytes().size(), mod));
    assert(mod.valid);
    assert(mod.mdNodes.size() == 10u);
    const AirFunction *fn = mod.findEntry("vbr6_kernel");
    assert(fn != nullptr && fn->stage == ShaderStage::Kernel);
    assert(fn->params.size() == 2u);
    assert(fn->params[0].kind == AirParamKind::Buffer && fn->params[0].locationIndex == 0u);
    assert(fn->params[1].kind == AirParamKind::ThreadPositionInGrid && fn->params[1].argIndex == 1u);
    std::printf("  [PASS] test_air_packed_md_strings_vbr6 (code 35 VBR6 + non-slot ID stability + fn-local md guard)\n");
}

static void test_gen8_a830_compute_and_a2d_pm4() {
    uint32_t ib[256]{};
    Pm4Writer w(ib, 256u);

    emitA830ComputeContextInit(w);

    ComputePipelineHwDesc desc{};
    desc.shaderIova         = 0x20001000ULL; // 128-byte aligned!
    desc.instrlenBlocks     = 3u;
    desc.constlenVec4s      = 4u;
    desc.maxFullReg         = 7u;
    desc.maxHalfReg         = 2u;
    desc.branchstack        = 2u;
    desc.localIdRegId       = 0u;
    desc.wgIdRegId          = 8u;
    desc.mergedRegs         = true;

    // Unaligned shader IOVA MUST be rejected
    ComputePipelineHwDesc bad = desc;
    bad.shaderIova = 0x20001040ULL;
    assert(!emitA830ComputePipeline(w, bad));

    assert(emitA830ComputePipeline(w, desc));

    const uint32_t pc[5] = { 0x10000000u, 0x0u, 0x20000000u, 0x0u, 4096u };
    assert(emitA830ComputePushConstants(w, 0u, pc, 5u));
    assert(emitA830ComputeDispatch(w, 64u, 1u, 1u, 64u, 1u, 1u));
    emitA830ComputeFlush(w);
    assert(!w.overflowed());

    // Verify exact A8XX hardware register writes in IB
    bool foundCntl0 = false, foundInstrSz = false, foundLoadState = false, foundMarker8 = false, foundClean31 = false;
    for (uint32_t i = 0; i + 1u < w.dwordsWritten(); ++i) {
        if (ib[i] == pkt4Header(a830::gen8::reg::kSpCsCntl0, 1u)) {
            assert((ib[i + 1u] & (1u << 20)) != 0u); // THREAD128 mandatory on A830!
            assert((ib[i + 1u] & (1u << 31)) != 0u); // MERGEDREGS
            foundCntl0 = true;
        }
        if (ib[i] == pkt4Header(a830::gen8::reg::kSpCsInstrSize, 1u) && ib[i + 1u] == 3u) {
            foundInstrSz = true;
        }
        if (ib[i] == pkt7Header(kCpLoadState6Frag, 11u)) { // 3 hdr + 8 padded dwords (2 vec4s)
            const uint32_t dw0 = ib[i + 1u];
            assert(((dw0 >> 14) & 0x3u) == kStConstants);
            assert(((dw0 >> 16) & 0x3u) == kSsDirect);
            assert(((dw0 >> 18) & 0xFu) == kSbCsShader);
            assert(((dw0 >> 22) & 0x3FFu) == 2u);
            foundLoadState = true;
        }
        if (ib[i] == pkt7Header(kCpSetMarker, 1u) && ib[i + 1u] == static_cast<uint32_t>(kMarkerCompute)) {
            assert(ib[i + 1u] == 8u); // RM6_COMPUTE = 8!
            foundMarker8 = true;
        }
        if (ib[i] == pkt7Header(kCpEventWrite7, 1u) && ib[i + 1u] == static_cast<uint32_t>(kA8EvCacheClean)) {
            foundClean31 = true;
        }
    }
    assert(foundCntl0 && foundInstrSz && foundLoadState && foundMarker8 && foundClean31);

    // Also verify A2D UBWC 5.0 emitter
    uint32_t a2dIb[128]{};
    Pm4Writer aw(a2dIb, 128u);
    emitA830A2dSolidColor(aw, 0x80000000ULL, 1206u, 2622u, 86016u, 4864u, 128u, true,
                          0xFFu, 0x00u, 0xFFu, 0xFFu);
    assert(!aw.overflowed() && aw.dwordsWritten() >= 30u);

    std::printf("  [PASS] test_gen8_a830_compute_and_a2d_pm4 (cs=%u dw, a2d=%u dw, RM6_COMPUTE=8, THREAD128=1)\n",
                w.dwordsWritten(), aw.dwordsWritten());
}

} // namespace

int main() {
    std::printf("Running M2 Full AIR Bitcode + Gen8 A830v2 Hardware PM4 tests...\n");
    test_air_full_bitcode_decode();
    test_air_packed_md_strings_vbr6();
    test_gen8_a830_compute_and_a2d_pm4();
    std::printf("ALL M2 AIR BITCODE + GEN8 PM4 TESTS PASSED!\n");
    return 0;
}
