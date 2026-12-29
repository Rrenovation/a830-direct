// SPDX-License-Identifier: MIT
//
// test_m2_ir3_backend.cpp -- Host ASan/UBSan verification of the pure static
// Mesa `ir3` backend ABI & `A830Ir3Driver` Fail-Fast enforcement:
//   1. Config validation (rejects non-A830v2 chip ID or disabled dgen quirk)
//   2. Rejects broken backend outputs (missing kDgenRastLines, spill cap exceeded,
//      unaligned ISA size) without poisoning Seatbelt PsoBakerSession
//   3. End-to-end AIR bitcode -> static ir3 vtable -> Seatbelt L2 cache ->
//      0-compile warm reload with `isam` promotion telemetry
#include "a830_ir3_backend.hpp"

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

using namespace a830::ir3;
using namespace a830::air;
using namespace a830::baker;
using namespace a830::pm4;

struct MockIr3Ctx {
    uint32_t compileCalls  = 0u;
    uint32_t freeCalls     = 0u;
    bool     breakErratum  = false;
    bool     breakSpill    = false;
    bool     breakIsaAlign = false;
};

static int32_t mockIr3Compile(void *rawCtx,
                              const A830Ir3CompilerConfig *cfg,
                              const A830Ir3ShaderRequest *req,
                              A830Ir3CompiledShader *out) {
    auto *c = static_cast<MockIr3Ctx *>(rawCtx);
    c->compileCalls++;
    memset(out, 0, sizeof(*out));
    out->chip_id            = cfg->chip_id;
    out->stage              = req->stage;
    out->instrlen_blocks    = 4u;
    out->constlen_vec4s     = 16u;
    out->max_full_reg       = 12u;
    out->max_half_reg       = 8u;
    out->spill_bytes        = c->breakSpill ? (cfg->max_spill_bytes + 4096u) : 0u;
    out->isam_promoted_mask = cfg->enable_isam_const_promo ? req->const_buf_mask : 0u;
    out->uses_fb_fetch      = req->uses_fb_fetch;
    out->dgen_rast_mode     = c->breakErratum ? kDgenRastTriangles : kDgenRastLines;

    out->pm4_dwords = 6u;
    out->pm4_words  = static_cast<uint32_t *>(malloc(out->pm4_dwords * sizeof(uint32_t)));
    for (uint32_t i = 0; i < out->pm4_dwords; ++i) {
        out->pm4_words[i] = pkt4Header(0x9800u + i, 1u);
    }

    out->isa_bytes = c->breakIsaAlign ? 60u : 128u; // Must be 64B aligned
    out->isa_code  = static_cast<uint8_t *>(calloc(1u, out->isa_bytes));
    putLe32(out->isa_code, cfg->chip_id);
    return A830_IR3_OK;
}

static void mockIr3Free(void *rawCtx, A830Ir3CompiledShader *shader) {
    auto *c = static_cast<MockIr3Ctx *>(rawCtx);
    c->freeCalls++;
    free(shader->pm4_words);
    free(shader->isa_code);
    shader->pm4_words = nullptr;
    shader->isa_code  = nullptr;
}

// Minimal valid LLVM bitcode ('BC\xC0\xDE' + empty MODULE_BLOCK)
static std::vector<uint8_t> makeMinimalBitcode() {
    std::vector<uint8_t> bc(12u, 0u);
    bc[0] = 'B'; bc[1] = 'C'; bc[2] = 0xC0u; bc[3] = 0xDEu;
    // ENTER_SUBBLOCK (1, 2b), blockId=8 (VBR8: 0x08), newWidth=2 (VBR4: 0x2)
    // bits: [1:0]=01, [9:2]=00001000, [13:10]=0010 -> byte4 = 0x21, byte5 = 0x08
    bc[4] = 0x21u;
    bc[5] = 0x08u;
    // bytes 8..11 = block length 0 dwords (0x00000000) -> plus END_BLOCK (0, 2b) padded to 32b
    bc.resize(16u, 0u);
    return bc;
}

int main() {
    printf("Running M2 Pure Static Mesa ir3 Backend Interface tests...\n");

    // 1. Config validation
    A830Ir3CompilerConfig cfg = a830_ir3_default_config();
    CHECK(a830_ir3_validate_config(&cfg));
    A830Ir3CompilerConfig badCfg = cfg;
    badCfg.chip_id = 0x07040001u; // Reject non-A830v2!
    CHECK(!a830_ir3_validate_config(&badCfg));
    badCfg = cfg;
    badCfg.enforce_dgen_lines_quirk = 0u; // Reject disabling A830 erratum!
    CHECK(!a830_ir3_validate_config(&badCfg));

    char tmpl[] = "/tmp/a830_ir3_cache_XXXXXX";
    char *dir = ::mkdtemp(tmpl);
    CHECK(dir != nullptr);

    const std::vector<uint8_t> bc = makeMinimalBitcode();
    PipelineBakeInput in{};
    in.functionName   = "fs_main";
    in.stage          = ShaderStage::Fragment;
    in.isTrianglePipe = true;
    in.usesFbFetch    = true;
    in.constBufMask   = 0x03u; // Slots 0 & 1 promoted to isam
    in.blendStateHash = 0xCAFEBABEu;

    MockIr3Ctx mock{};
    A830Ir3CompilerVtable vt{ &mock, mockIr3Compile, mockIr3Free };
    A830Ir3Driver drv(vt, cfg);
    CHECK(drv.valid());

    // 2. Verify Fail-Fast rejections free backend memory cleanly & never poison cache
    {
        A830PsoPackStore store(dir, "functions0");
        PsoBakerSession sess(store);
        BakedPsoArtifact out{};

        mock.breakErratum = true;
        CHECK(drv.compileAndBake(sess, bc.data(), bc.size(), in, out) == A830_IR3_ERR_ERRATUM_VIOL);
        mock.breakErratum = false;

        mock.breakSpill = true;
        CHECK(drv.compileAndBake(sess, bc.data(), bc.size(), in, out) == A830_IR3_ERR_SPILL_EXCEEDED);
        mock.breakSpill = false;

        mock.breakIsaAlign = true;
        CHECK(drv.compileAndBake(sess, bc.data(), bc.size(), in, out) == A830_IR3_ERR_COMPILE_FAILED);
        mock.breakIsaAlign = false;

        CHECK(mock.compileCalls == 3u && mock.freeCalls == 3u); // Zero memory leaks!
        CHECK(sess.stats().compiles == 0ULL);

        // 3. Valid compile -> persists into Seatbelt pack cache
        CompileTelemetry tel{};
        CHECK(drv.compileAndBake(sess, bc.data(), bc.size(), in, out, &tel) == A830_IR3_OK);
        CHECK(!tel.cacheHit);
        CHECK(tel.instrlenBlocks == 4u && tel.isamPromotedMask == 0x03u && tel.spillBytes == 0u);
        CHECK(out.header.dgenRastMode == kDgenRastLines);
        CHECK((out.header.flags & kPsoFlagUsesFbFetch) != 0u);
        CHECK(out.isaBytes.size() == 128u);
        CHECK(mock.compileCalls == 4u && mock.freeCalls == 4u);
    }

    // 4. Warm reload in fresh process -> L2 hit, 0 backend invocations!
    {
        A830PsoPackStore roStore(dir, "functions0", /*readOnly=*/true);
        PsoBakerSession sess(roStore);
        BakedPsoArtifact out{};
        CompileTelemetry tel{};
        CHECK(drv.compileAndBake(sess, bc.data(), bc.size(), in, out, &tel) == A830_IR3_OK);
        CHECK(tel.cacheHit);
        CHECK(mock.compileCalls == 4u); // Backend NOT invoked on warm hit!
        CHECK(out.isaBytes.size() == 128u);
    }

    ::unlink((std::string(dir) + "/functions0.data").c_str());
    ::unlink((std::string(dir) + "/functions0.list").c_str());
    ::rmdir(dir);

    printf("  [PASS] static ir3 ABI + Fail-Fast erratum/spill guards + warm 0-compile cache\n");
    printf("ALL M2 STATIC IR3 BACKEND TESTS PASSED!\n");
    return 0;
}
