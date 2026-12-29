// SPDX-License-Identifier: MIT
//
// test_phase2_nm_air_gen8.cpp -- Host Linux verification of Phase 2 pure C++20
// `nm_air` + `air-to-nir-gen8` errata validator + Format-v3 atomic disk cache
// linked directly against static Mesa 26.3.3 `liba830_ir3_static.a`.

#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir_gen8_errata.h"
#include "a830_gen8_regs.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <unistd.h>

namespace {

void test_gen8_compiler_create() {
    NmAirCompiler *c = nullptr;
    assert(nm_air_compiler_create(NM_AIR_CHIP_ADRENO_830, &c) == NM_AIR_OK);
    assert(c != nullptr);
    assert(nm_air_compiler_has_mesa_backend(c) == 1);
    const char *rev = nm_air_compiler_revision();
    assert(rev != nullptr && rev[0] != '\0');
    nm_air_compiler_destroy(c);

    // Unsupported chip id must be rejected cleanly
    NmAirCompiler *bad = nullptr;
    assert(nm_air_compiler_create(0x12345678u, &bad) == NM_AIR_ERR_UNSUPPORTED_CHIP);
    assert(bad == nullptr);
    std::printf("  [PASS] test_gen8_compiler_create (chip=0x44050001, mesa=1, rev=%s)\n", rev);
}

void test_gen8_errata_guardrails() {
    NmAirGen8ShaderDesc d{};
    d.chip_id                       = NM_AIR_CHIP_ADRENO_830;
    d.double_threadsize             = 0u;
    d.wave_size                     = 64u;
    d.shared_size_bytes             = 16384u;
    d.addr_delay_slots              = 6u;
    d.dpacc_delay_slots             = 6u;
    d.delay_alu_to_alu              = 3u;
    d.delay_non_alu                 = 6u;
    d.delay_cat3_src2_read          = 2u;
    d.has_cat4_rpt                  = 0u;
    d.has_efu_ops                   = 1u;
    d.uses_gen8_efu                 = 1u;
    d.uses_non_bindless_ldc         = 1u;
    d.skip_non_bindless_ldc_warmup  = 1u;
    d.constlen_vec4s                = 511u;
    d.ldc_max_offset_vec4s          = 510u;
    d.uses_cubemap                  = 1u;
    d.cube_coord_sanitized          = 1u;
    d.has_fp16_deriv                = 0u;
    d.ssbo_max_bytes                = NM_AIR_GEN8_MAX_SSBO_BYTES;
    d.ssbo_desc_dw4_to_15_zero      = 1u;

    char err[256]{};
    assert(nm_air_gen8_verify_shader_errata(&d, err, sizeof(err)) == 0);

    // Errata #0: reject wave128 (double_threadsize=1) and >32 KiB SLM
    {
        auto bad = d; bad.double_threadsize = 1u;
        assert(nm_air_gen8_verify_shader_errata(&bad, err, sizeof(err)) != 0);
    }
    {
        auto bad = d; bad.shared_size_bytes = 32769u;
        assert(nm_air_gen8_verify_shader_errata(&bad, err, sizeof(err)) != 0);
    }
    // Errata #3: reject cat4 (rptN)
    {
        auto bad = d; bad.has_cat4_rpt = 1u;
        assert(nm_air_gen8_verify_shader_errata(&bad, err, sizeof(err)) != 0);
    }
    // Errata #4: reject constlen == 512 for non-bindless ldc
    {
        auto bad = d; bad.constlen_vec4s = 512u;
        assert(nm_air_gen8_verify_shader_errata(&bad, err, sizeof(err)) != 0);
    }
    // Errata #5: reject unsanitized cubemap & fp16 ddx/ddy
    {
        auto bad = d; bad.cube_coord_sanitized = 0u;
        assert(nm_air_gen8_verify_shader_errata(&bad, err, sizeof(err)) != 0);
    }
    {
        auto bad = d; bad.has_fp16_deriv = 1u;
        assert(nm_air_gen8_verify_shader_errata(&bad, err, sizeof(err)) != 0);
    }
    // Errata #5: sanitize all-zero & NaN cubemap coords to (0,0,1)
    {
        float out[3]{};
        nm_air_gen8_sanitize_cube_coords(0.0f, 0.0f, 0.0f, out);
        assert(out[0] == 0.0f && out[1] == 0.0f && out[2] == 1.0f);
        nm_air_gen8_sanitize_cube_coords(std::numeric_limits<float>::quiet_NaN(), 1.0f, 0.0f, out);
        assert(out[0] == 0.0f && out[1] == 0.0f && out[2] == 1.0f);
        nm_air_gen8_sanitize_cube_coords(0.25f, -0.5f, 1.0f, out);
        assert(out[0] == 0.25f && out[1] == -0.5f && out[2] == 1.0f);
    }
    // Errata #6: 16-dw SSBO descriptor <= 2 GiB with DW4..15 = 0
    {
        uint32_t dwA[16]{}, dwB[16]{};
        assert(nm_air_gen8_pack_ssbo_desc_a8xx(0x80001000ULL, 65536ULL, dwA) == 0);
        assert(a830::gen8::packA830SsboDescriptor(0x80001000ULL, 65536ULL, dwB));
        assert(std::memcmp(dwA, dwB, sizeof(dwA)) == 0);
        for (int i = 4; i < 16; ++i) assert(dwA[i] == 0u);
        assert(nm_air_gen8_pack_ssbo_desc_a8xx(0x80001000ULL, NM_AIR_GEN8_MAX_SSBO_BYTES + 4ULL, dwA) != 0);
        assert(!a830::gen8::packA830SsboDescriptor(0x80001000ULL, NM_AIR_GEN8_MAX_SSBO_BYTES + 4ULL, dwB));
    }
    std::printf("  [PASS] test_gen8_errata_guardrails (Errata #0..#6 + cube sanitize + 16-dw SSBO)\n");
}

void test_format_v3_atomic_disk_cache() {
    char tmpl[] = "/tmp/a830_phase2_cache_XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != nullptr);

    // Construct a deterministic synthetic compiled Gen8 shader and test Format-v3 store/load
    NmAirCacheKey key{};
    static constexpr char kHex[] = "0123456789abcdef";
    for (uint32_t i = 0; i < 32u; ++i) {
        key.bytes[i] = static_cast<uint8_t>(0xA0u + i);
        key.hex[i * 2u]      = kHex[(key.bytes[i] >> 4) & 0xFu];
        key.hex[i * 2u + 1u] = kHex[key.bytes[i] & 0xFu];
    }
    key.hex[64] = '\0';

    uint8_t fakeIr3[128]{};
    for (uint32_t i = 0; i < sizeof(fakeIr3); ++i) fakeIr3[i] = static_cast<uint8_t>(i ^ 0x5Au);

    NmAirBinding bind{};
    bind.kind        = NM_AIR_BIND_BUFFER_DEVICE;
    bind.metal_index = 0u;
    bind.desc_set    = 0u;
    bind.desc_slot   = 0u;
    bind.access      = NM_AIR_ACCESS_READ | NM_AIR_ACCESS_WRITE;
    std::snprintf(bind.name, sizeof(bind.name), "dst");

    NmAirCompiledShader in{};
    in.ir3_bytes                      = fakeIr3;
    in.ir3_byte_count                 = sizeof(fakeIr3);
    in.reflection.chip_id             = NM_AIR_CHIP_ADRENO_830;
    in.reflection.stage               = NM_AIR_STAGE_COMPUTE;
    in.reflection.sizedwords          = sizeof(fakeIr3) / 4u;
    in.reflection.binary_bytes        = sizeof(fakeIr3);
    in.reflection.constlen_vec4s      = 8u;
    in.reflection.instrlen_blocks     = 1u;
    in.reflection.max_full_reg        = 4;
    in.reflection.max_half_reg        = -1;
    in.reflection.full_reg_footprint  = 5u;
    in.reflection.half_reg_footprint  = 0u;
    in.reflection.branchstack         = 2u;
    in.reflection.subgroup_size       = 64u;
    in.reflection.flags               = NM_AIR_REFL_USES_BINDLESS | NM_AIR_REFL_MERGED_REGS;
    in.reflection.consts_ubo_idx      = -1;
    in.reflection.cs_local_id_regid   = 0u;
    in.reflection.cs_wgid_constid     = 0xC0u;
    in.reflection.cs_wgsize_constid   = NM_AIR_INVALID_REGID;
    in.reflection.cs_num_workgroups_constid = NM_AIR_INVALID_REGID;
    in.reflection.bindings            = &bind;
    in.reflection.binding_count       = 1u;

    assert(nm_air_cache_store(dir, &key, &in) == NM_AIR_CACHE_STORED);

    NmAirCompiledShader out{};
    assert(nm_air_cache_load(dir, NM_AIR_CHIP_ADRENO_830, &key, &out) == NM_AIR_CACHE_HIT);
    assert(out.ir3_byte_count == sizeof(fakeIr3));
    assert(std::memcmp(out.ir3_bytes, fakeIr3, sizeof(fakeIr3)) == 0);
    assert(out.reflection.chip_id == NM_AIR_CHIP_ADRENO_830);
    assert(out.reflection.constlen_vec4s == 8u);
    assert(out.reflection.cs_wgid_constid == 0xC0u);
    assert(out.reflection.binding_count == 1u);
    assert(out.reflection.bindings[0].kind == NM_AIR_BIND_BUFFER_DEVICE);
    nm_air_shader_free(&out);

    // Wrong chip_id must not match
    NmAirCompiledShader wrongChip{};
    assert(nm_air_cache_load(dir, NM_AIR_CHIP_ADRENO_740, &key, &wrongChip) != NM_AIR_CACHE_HIT);

    // Cleanup temp cache dir
    std::string rmCmd = std::string("rm -rf ") + dir;
    (void)std::system(rmCmd.c_str());
    std::printf("  [PASS] test_format_v3_atomic_disk_cache (store + load + chip isolation)\n");
}

} // namespace

int main() {
    std::printf("Running Phase 2 Gen8 nm_air + Errata + Format-v3 Cache tests...\n");
    test_gen8_compiler_create();
    test_gen8_errata_guardrails();
    test_format_v3_atomic_disk_cache();
    std::printf("ALL PHASE 2 NM_AIR GEN8 HOST TESTS PASSED!\n");
    return 0;
}
