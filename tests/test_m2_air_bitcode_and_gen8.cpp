// SPDX-License-Identifier: MIT
//
// test_m2_air_bitcode_and_gen8.cpp -- Host ASan/UBSan test suite verifying
// active Gen8 Adreno 830v2 hardware PM4 emitters (`a830_gen8_regs.hpp`):
//   - SP_CS_* registers (THREAD128 on A830, SP_CS_INSTR_SIZE=0xa9bc, SP_CS_NDRANGE_0=0xa9d4)
//   - CP_LOAD_STATE6_FRAG direct push constants (SB6_CS_SHADER=13, ST6_CONSTANTS=1)
//   - CP_SET_MARKER RM6_COMPUTE=8 + CP_EXEC_CS + CACHE_CLEAN(0x31)/CACHE_INVALIDATE7(0x33)
//   - Silicon-verified A2D UBWC 5.0 solid fill packet stream

#include "a830_gen8_regs.hpp"

#include <cassert>
#include <cstdio>
#include <cstdint>

using namespace a830::pm4;
using namespace a830::gen8;

namespace {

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

static void test_sp_cs_cntl1_shared_size_encoding() {
    // Mesa tu_shader.cc:2456 & a6xx.xml:4127-4130: HW size = (SHARED_SIZE + 1) KiB, SHARED_SIZE==0 means 32 KiB.
    auto field = [](uint32_t sharedBytes) -> uint32_t {
        return packSpCsCntl1(sharedBytes, 0u) & 0x1Fu;
    };
    assert(field(0u) == 1u);
    assert(field(1u) == 1u);
    assert(field(2048u) == 1u);
    assert(field(2049u) == 2u);
    assert(field(3072u) == 2u);   // 3072-1 / 1024 = 2 -> 3 KiB
    assert(field(4096u) == 3u);
    assert(field(4097u) == 4u);
    assert(field(16384u) == 15u);
    assert(field(32768u) == 31u);
    assert(field(65536u) == 31u); // clamp <= 31, never wraps to 0 (=32 KiB marker semantics collision avoided by explicit 31)
    std::printf("  [PASS] test_sp_cs_cntl1_shared_size_encoding (0->1, 2048->1, 2049->2, 4096->3, 32768->31)\n");
}

int main() {
    std::printf("Running Gen8 A830v2 Hardware PM4 tests...\n");
    test_gen8_a830_compute_and_a2d_pm4();
    test_sp_cs_cntl1_shared_size_encoding();
    std::printf("ALL GEN8 PM4 TESTS PASSED!\n");
    return 0;
}
