// SPDX-License-Identifier: MIT
//
// test_m2_air_frontend.cpp -- Host ASan/UBSan verification of zero-libLLVM
// `.metallib` ('MTLB') parser, LLVM Bitstream ('BC\xC0\xDE') scanner, and
// A830 AIR -> PsoBakerSession end-to-end baking (with isam & dgen erratum).
#include "a830_air_frontend.hpp"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

using namespace a830::air;
using namespace a830::baker;
using namespace a830::pm4;

// Minimal LSB bitstream writer to construct a valid LLVM bitcode test payload
struct BitWriter {
    std::vector<uint8_t> bytes;
    uint64_t bitPos = 0ULL;

    void writeBits(uint64_t v, uint32_t w) {
        for (uint32_t i = 0; i < w; ++i) {
            const uint64_t bi = bitPos >> 3;
            const uint32_t bt = static_cast<uint32_t>(bitPos & 7u);
            if (bi >= bytes.size()) bytes.push_back(0u);
            if ((v >> i) & 1ULL) bytes[bi] |= static_cast<uint8_t>(1u << bt);
            bitPos++;
        }
    }
    void writeVbr(uint64_t v, uint32_t w) {
        const uint64_t mask = (1ULL << (w - 1u)) - 1ULL;
        const uint64_t cont = 1ULL << (w - 1u);
        while (true) {
            uint64_t piece = v & mask;
            v >>= (w - 1u);
            if (v != 0ULL) {
                writeBits(piece | cont, w);
            } else {
                writeBits(piece, w);
                break;
            }
        }
    }
    void alignTo32() {
        while ((bitPos & 31ULL) != 0ULL) writeBits(0u, 1u);
    }
};

static std::vector<uint8_t> buildSampleBitcode() {
    BitWriter bw;
    // 'B','C',0xC0,0xDE
    bw.writeBits(0xDEC04342u, 32u);
    // ENTER_SUBBLOCK (abbrevId=1, width=2): blockId=8 (MODULE_BLOCK), newWidth=3
    bw.writeBits(kAbbrevEnterSubblock, 2u);
    bw.writeVbr(8u, 8u);
    bw.writeVbr(3u, 4u);
    bw.alignTo32();
    bw.writeBits(4u, 32u); // placeholder block length in dwords

    // UNABBREV_RECORD (abbrevId=3, width=3): code=1 (VERSION), 2 ops: [2, 1024]
    bw.writeBits(kAbbrevUnabbrevRec, 3u);
    bw.writeVbr(1u, 6u);
    bw.writeVbr(2u, 6u);
    bw.writeVbr(2u, 6u);
    bw.writeVbr(1024u, 6u); // Multi-chunk VBR6 value!

    // UNABBREV_RECORD: code=12 (FUNCTION), 1 op: [42]
    bw.writeBits(kAbbrevUnabbrevRec, 3u);
    bw.writeVbr(12u, 6u);
    bw.writeVbr(1u, 6u);
    bw.writeVbr(42u, 6u);

    // END_BLOCK (abbrevId=0, width=3)
    bw.writeBits(kAbbrevEndBlock, 3u);
    bw.alignTo32();
    return bw.bytes;
}

static std::vector<uint8_t> buildSampleMetallib(const std::vector<uint8_t> &bc) {
    // Build function table: 1 function ("frag_blur", Fragment, fbFetch=true, constBufMask=0x5)
    std::vector<uint8_t> ftab;
    auto pushU16 = [&](uint16_t v) {
        ftab.push_back(static_cast<uint8_t>(v & 0xFFu));
        ftab.push_back(static_cast<uint8_t>(v >> 8));
    };
    auto pushU32 = [&](uint32_t v) {
        uint8_t b[4]; putLe32(b, v);
        ftab.insert(ftab.end(), b, b + 4);
    };
    auto pushU64 = [&](uint64_t v) {
        uint8_t b[8]; putLe64(b, v);
        ftab.insert(ftab.end(), b, b + 8);
    };
    auto pushTag = [&](const char *t) { ftab.insert(ftab.end(), t, t + 4); };

    pushU32(1u); // fnCount = 1
    // NAME
    pushTag("NAME"); pushU16(10u);
    const char name[10] = "frag_blur";
    ftab.insert(ftab.end(), name, name + 10);
    // TYPE (1 = Fragment)
    pushTag("TYPE"); pushU16(1u);
    ftab.push_back(1u);
    // OFFT (pub=0, priv=0, relBcOff=0)
    pushTag("OFFT"); pushU16(24u);
    pushU64(0ULL); pushU64(0ULL); pushU64(0ULL);
    // MDSZ
    pushTag("MDSZ"); pushU16(8u);
    pushU64(bc.size());
    // A8HT (fbFetch=1, constBufMask=0x5)
    pushTag("A8HT"); pushU16(8u);
    pushU32(1u); pushU32(0x5u);
    // ENDT
    pushTag("ENDT");

    // 88-byte MTLB header + ftab + bc
    std::vector<uint8_t> lib(88u, 0u);
    lib[0] = 'M'; lib[1] = 'T'; lib[2] = 'L'; lib[3] = 'B';
    lib[6] = 2u; lib[7] = 0u; // versionMajor = 2
    lib[8] = 7u; lib[9] = 0u; // versionMinor = 7
    const uint64_t funcOff = 88ULL;
    const uint64_t bcOff   = funcOff + ftab.size();
    putLe64(lib.data() + 0x18u, funcOff);
    putLe64(lib.data() + 0x20u, ftab.size());
    putLe64(lib.data() + 0x48u, bcOff);
    putLe64(lib.data() + 0x50u, bc.size());

    lib.insert(lib.end(), ftab.begin(), ftab.end());
    lib.insert(lib.end(), bc.begin(), bc.end());
    return lib;
}

int main() {
    printf("Running M2 Zero-libLLVM AIR Frontend & Baker Bridge tests...\n");

    const std::vector<uint8_t> bc  = buildSampleBitcode();
    const std::vector<uint8_t> lib = buildSampleMetallib(bc);

    // 1. Parse .metallib ('MTLB')
    const MetallibView mv = parseMetallib(lib.data(), lib.size());
    CHECK(mv.valid);
    CHECK(mv.versionMajor == 2u && mv.versionMinor == 7u);
    CHECK(mv.functions.size() == 1u);
    const auto &fn = mv.functions[0];
    CHECK(fn.name == "frag_blur");
    CHECK(fn.stage == ShaderStage::Fragment);
    CHECK(fn.usesFbFetch);
    CHECK(fn.constBufMask == 0x5u);
    CHECK(fn.bitcodeSize == bc.size());

    // 2. Scan embedded LLVM bitcode ('BC\xC0\xDE') without libLLVM
    const BitstreamScanSummary scan = scanLlvmBitcode(lib.data() + fn.bitcodeOff, fn.bitcodeSize);
    CHECK(scan.valid);
    CHECK(scan.subblocksSeen == 1u);
    CHECK(scan.recordsSeen == 2u);
    CHECK(scan.records[0].blockId == 8u && scan.records[0].code == 1u);
    CHECK(scan.records[0].ops.size() == 2u && scan.records[0].ops[0] == 2ULL && scan.records[0].ops[1] == 1024ULL);
    CHECK(scan.records[1].code == 12u && scan.records[1].ops[0] == 42ULL);

    // Reject invalid magic
    const uint8_t badBc[8] = { 'N', 'O', 'P', 'E', 0, 0, 0, 0 };
    CHECK(!scanLlvmBitcode(badBc, sizeof(badBc)).valid);

    // 3. End-to-end compile & bake into Seatbelt PsoBakerSession (cold compile -> warm 0-compile hit!)
    char tmpl[] = "/tmp/a830_air_cache_XXXXXX";
    char *dir = ::mkdtemp(tmpl);
    CHECK(dir != nullptr);

    PipelineBakeInput in{};
    in.functionName   = fn.name;
    in.stage          = fn.stage;
    in.isTrianglePipe = true;
    in.usesFbFetch    = fn.usesFbFetch;
    in.constBufMask   = fn.constBufMask;
    in.blendStateHash = 0x12345678u;
    in.pixelFormat    = 0u;

    {
        A830PsoPackStore store(dir, "functions0");
        PsoBakerSession sess(store);
        BakedPsoArtifact pso{};
        A830IrModuleStub stub{};
        CHECK(compileAndBakeA830Pso(sess, lib.data() + fn.bitcodeOff, fn.bitcodeSize, in, pso, &stub));
        CHECK(sess.stats().compiles == 1ULL);
        CHECK(stub.promoteConstIsam && stub.usesFbFetch && stub.recordCount == 2u);
        CHECK(pso.header.dgenRastMode == kDgenRastLines);
        CHECK((pso.header.flags & kPsoFlagUsesFbFetch) != 0u);
        CHECK(validateA830PsoHeader(pso.header));
    }

    // Warm process restart -> L2 pack hit, ZERO compiles!
    {
        A830PsoPackStore roStore(dir, "functions0", /*readOnly=*/true);
        PsoBakerSession sess(roStore);
        BakedPsoArtifact pso{};
        CHECK(compileAndBakeA830Pso(sess, lib.data() + fn.bitcodeOff, fn.bitcodeSize, in, pso));
        CHECK(sess.stats().compiles == 0ULL && sess.stats().l2Hits == 1ULL);
        CHECK(pso.header.dgenRastMode == kDgenRastLines);
        CHECK((pso.header.flags & kPsoFlagUsesFbFetch) != 0u);
    }

    ::unlink((std::string(dir) + "/functions0.data").c_str());
    ::unlink((std::string(dir) + "/functions0.list").c_str());
    ::rmdir(dir);

    printf("  [PASS] MTLB parser + VBR6 LLVM bitstream scanner + A830 PSO warm 0-compile bake\n");
    printf("ALL M2 AIR FRONTEND TESTS PASSED!\n");
    return 0;
}
