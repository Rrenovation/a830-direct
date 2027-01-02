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
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

void test_gen8_compiler_create() {
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);
    assert(c != nullptr);
    assert(a830_air_compiler_has_mesa_backend(c) == 1);
    const char *rev = a830_air_compiler_revision();
    assert(rev != nullptr && rev[0] != '\0');
    assert(std::strstr(rev, "air-to-nir-v40-") != nullptr);
    a830_air_compiler_destroy(c);

    // Unsupported chip id must be rejected cleanly
    A830AirCompiler *bad = nullptr;
    assert(a830_air_compiler_create(0x12345678u, &bad) == A830_AIR_ERR_UNSUPPORTED_CHIP);
    assert(bad == nullptr);
    std::printf("  [PASS] test_gen8_compiler_create (chip=0x44050001, mesa=1, rev=%s)\n", rev);
}

void test_gen8_errata_guardrails() {
    A830AirGen8ShaderDesc d{};
    d.chip_id                       = A830_AIR_CHIP_ADRENO_830;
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
    d.ssbo_max_bytes                = A830_AIR_GEN8_MAX_SSBO_BYTES;
    d.ssbo_desc_dw4_to_15_zero      = 1u;

    char err[256]{};
    assert(a830_air_gen8_verify_shader_errata(&d, err, sizeof(err)) == 0);

    // Errata #0: reject wave128 (double_threadsize=1) and >32 KiB SLM
    {
        auto bad = d; bad.double_threadsize = 1u;
        assert(a830_air_gen8_verify_shader_errata(&bad, err, sizeof(err)) != 0);
    }
    {
        auto bad = d; bad.shared_size_bytes = 32769u;
        assert(a830_air_gen8_verify_shader_errata(&bad, err, sizeof(err)) != 0);
    }
    // Errata #3: reject cat4 (rptN)
    {
        auto bad = d; bad.has_cat4_rpt = 1u;
        assert(a830_air_gen8_verify_shader_errata(&bad, err, sizeof(err)) != 0);
    }
    // Errata #4: reject constlen == 512 for non-bindless ldc
    {
        auto bad = d; bad.constlen_vec4s = 512u;
        assert(a830_air_gen8_verify_shader_errata(&bad, err, sizeof(err)) != 0);
    }
    // Errata #5: reject unsanitized cubemap & fp16 ddx/ddy
    {
        auto bad = d; bad.cube_coord_sanitized = 0u;
        assert(a830_air_gen8_verify_shader_errata(&bad, err, sizeof(err)) != 0);
    }
    {
        auto bad = d; bad.has_fp16_deriv = 1u;
        assert(a830_air_gen8_verify_shader_errata(&bad, err, sizeof(err)) != 0);
    }
    // Errata #5: sanitize all-zero & NaN cubemap coords to (0,0,1)
    {
        float out[3]{};
        a830_air_gen8_sanitize_cube_coords(0.0f, 0.0f, 0.0f, out);
        assert(out[0] == 0.0f && out[1] == 0.0f && out[2] == 1.0f);
        a830_air_gen8_sanitize_cube_coords(std::numeric_limits<float>::quiet_NaN(), 1.0f, 0.0f, out);
        assert(out[0] == 0.0f && out[1] == 0.0f && out[2] == 1.0f);
        a830_air_gen8_sanitize_cube_coords(0.25f, -0.5f, 1.0f, out);
        assert(out[0] == 0.25f && out[1] == -0.5f && out[2] == 1.0f);
    }
    // Errata #6: 16-dw SSBO descriptor <= 2 GiB with DW4..15 = 0
    {
        uint32_t dwA[16]{}, dwB[16]{};
        assert(a830_air_gen8_pack_ssbo_desc_a8xx(0x80001000ULL, 65536ULL, dwA) == 0);
        assert(a830::gen8::packA830SsboDescriptor(0x80001000ULL, 65536ULL, dwB));
        assert(std::memcmp(dwA, dwB, sizeof(dwA)) == 0);
        for (int i = 4; i < 16; ++i) assert(dwA[i] == 0u);
        assert(a830_air_gen8_pack_ssbo_desc_a8xx(0x80001000ULL, A830_AIR_GEN8_MAX_SSBO_BYTES + 4ULL, dwA) != 0);
        assert(!a830::gen8::packA830SsboDescriptor(0x80001000ULL, A830_AIR_GEN8_MAX_SSBO_BYTES + 4ULL, dwB));
    }
    std::printf("  [PASS] test_gen8_errata_guardrails (Errata #0..#6 + cube sanitize + 16-dw SSBO)\n");
}

void test_format_v3_atomic_disk_cache() {
    char tmpl[] = "/tmp/a830_phase2_cache_XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != nullptr);

    // Construct a deterministic synthetic compiled Gen8 shader and test Format-v3 store/load
    A830AirCacheKey key{};
    static constexpr char kHex[] = "0123456789abcdef";
    for (uint32_t i = 0; i < 32u; ++i) {
        key.bytes[i] = static_cast<uint8_t>(0xA0u + i);
        key.hex[i * 2u]      = kHex[(key.bytes[i] >> 4) & 0xFu];
        key.hex[i * 2u + 1u] = kHex[key.bytes[i] & 0xFu];
    }
    key.hex[64] = '\0';

    uint8_t fakeIr3[128]{};
    for (uint32_t i = 0; i < sizeof(fakeIr3); ++i) fakeIr3[i] = static_cast<uint8_t>(i ^ 0x5Au);

    A830AirBinding bind{};
    bind.kind        = A830_AIR_BIND_BUFFER_DEVICE;
    bind.metal_index = 0u;
    bind.desc_set    = 0u;
    bind.desc_slot   = 0u;
    bind.access      = A830_AIR_ACCESS_READ | A830_AIR_ACCESS_WRITE;
    std::snprintf(bind.name, sizeof(bind.name), "dst");

    A830AirCompiledShader in{};
    in.ir3_bytes                      = fakeIr3;
    in.ir3_byte_count                 = sizeof(fakeIr3);
    in.reflection.chip_id             = A830_AIR_CHIP_ADRENO_830;
    in.reflection.stage               = A830_AIR_STAGE_COMPUTE;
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
    in.reflection.flags               = A830_AIR_REFL_USES_BINDLESS | A830_AIR_REFL_MERGED_REGS;
    in.reflection.consts_ubo_idx      = -1;
    in.reflection.cs_local_id_regid   = 0u;
    in.reflection.cs_wgid_constid     = 0xC0u;
    in.reflection.cs_wgsize_constid   = A830_AIR_INVALID_REGID;
    in.reflection.cs_num_workgroups_constid = A830_AIR_INVALID_REGID;
    in.reflection.num_sampler_prefetch      = 2u;
    in.reflection.prefetch_bary_type        = 0u;
    in.reflection.prefetch_end_of_quad      = 1u;
    in.reflection.sampler_prefetch[0]       = {0u, 1u, 1u, 1u, 160u, 32u, 4u, 0xFu, 1u, 0u};
    in.reflection.sampler_prefetch[1]       = {2u, 1u, 1u, 1u, 161u, 33u, 8u, 0xFu, 0u, 0u};
    in.reflection.bindings                  = &bind;
    in.reflection.binding_count             = 1u;

    assert(a830_air_cache_store(dir, &key, &in) == A830_AIR_CACHE_STORED);

    A830AirCompiledShader out{};
    assert(a830_air_cache_load(dir, A830_AIR_CHIP_ADRENO_830, &key, &out) == A830_AIR_CACHE_HIT);
    assert(out.ir3_byte_count == sizeof(fakeIr3));
    assert(std::memcmp(out.ir3_bytes, fakeIr3, sizeof(fakeIr3)) == 0);
    assert(out.reflection.chip_id == A830_AIR_CHIP_ADRENO_830);
    assert(out.reflection.constlen_vec4s == 8u);
    assert(out.reflection.cs_wgid_constid == 0xC0u);
    assert(out.reflection.num_sampler_prefetch == 2u);
    assert(out.reflection.prefetch_bary_type == 0u);
    assert(out.reflection.prefetch_end_of_quad == 1u);
    assert(std::memcmp(out.reflection.sampler_prefetch, in.reflection.sampler_prefetch,
                       sizeof(in.reflection.sampler_prefetch)) == 0);
    assert(out.reflection.binding_count == 1u);
    assert(out.reflection.bindings[0].kind == A830_AIR_BIND_BUFFER_DEVICE);
    a830_air_shader_free(&out);

    // Wrong chip_id must not match
    A830AirCompiledShader wrongChip{};
    assert(a830_air_cache_load(dir, A830_AIR_CHIP_ADRENO_740, &key, &wrongChip) != A830_AIR_CACHE_HIT);

    // Self-authenticating in-memory .nmir3 blob encode/decode (used by MetalPackStore)
    uint8_t *blob = nullptr;
    size_t blobSz = 0u;
    assert(a830_air_cache_encode_blob(&key, &in, &blob, &blobSz) == A830_AIR_CACHE_STORED);
    assert(blob != nullptr && blobSz > 128u);
    A830AirCompiledShader blobOut{};
    assert(a830_air_cache_decode_blob(blob, blobSz, A830_AIR_CHIP_ADRENO_830, &key, &blobOut) == A830_AIR_CACHE_HIT);
    assert(blobOut.ir3_byte_count == sizeof(fakeIr3));
    assert(std::memcmp(blobOut.ir3_bytes, fakeIr3, sizeof(fakeIr3)) == 0);
    assert(blobOut.reflection.cs_wgid_constid == 0xC0u);
    assert(blobOut.reflection.num_sampler_prefetch == 2u);
    assert(std::memcmp(blobOut.reflection.sampler_prefetch, in.reflection.sampler_prefetch,
                       sizeof(in.reflection.sampler_prefetch)) == 0);
    assert(blobOut.reflection.binding_count == 1u);
    a830_air_shader_free(&blobOut);
    // Wrong chip_id and single-bit corruption must be rejected
    A830AirCompiledShader badBlob{};
    assert(a830_air_cache_decode_blob(blob, blobSz, A830_AIR_CHIP_ADRENO_740, &key, &badBlob) != A830_AIR_CACHE_HIT);
    blob[blobSz - 1u] ^= 0x01u;
    assert(a830_air_cache_decode_blob(blob, blobSz, A830_AIR_CHIP_ADRENO_830, &key, &badBlob) != A830_AIR_CACHE_HIT);
    std::free(blob);

    // Cleanup temp cache dir
    std::string rmCmd = std::string("rm -rf ") + dir;
    (void)std::system(rmCmd.c_str());
    std::printf("  [PASS] test_format_v3_atomic_disk_cache (store/load + encode/decode blob + chip/corruption guards)\n");
}

bool assembleLlToBc(const std::string &llSrc, std::vector<uint8_t> &outBc) {
    char tmpl[] = "/tmp/a830_imgblk_XXXXXX";
    char *dir = mkdtemp(tmpl);
    if (!dir) return false;
    const std::string llPath = std::string(dir) + "/t.ll";
    const std::string bcPath = std::string(dir) + "/t.bc";
    FILE *fp = std::fopen(llPath.c_str(), "wb");
    if (!fp) return false;
    std::fwrite(llSrc.data(), 1, llSrc.size(), fp);
    std::fclose(fp);
    const std::string cmd = "llvm-as-19 '" + llPath + "' -o '" + bcPath + "' 2>/dev/null || llvm-as '" + llPath + "' -o '" + bcPath + "'";
    const int rc = std::system(cmd.c_str());
    bool ok = false;
    if (rc == 0) {
        FILE *bf = std::fopen(bcPath.c_str(), "rb");
        if (bf) {
            std::fseek(bf, 0, SEEK_END);
            const long sz = std::ftell(bf);
            std::fseek(bf, 0, SEEK_SET);
            if (sz > 0) {
                outBc.resize(static_cast<size_t>(sz));
                ok = (std::fread(outBc.data(), 1, outBc.size(), bf) == outBc.size());
            }
            std::fclose(bf);
        }
    }
    const std::string rmCmd = std::string("rm -rf '") + dir + "'";
    (void)std::system(rmCmd.c_str());
    return ok;
}

void test_phase9_compute_imageblock_air_to_ir3() {
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);

    // 1. Valid Apple AIR compute kernel with explicit imageblock<float4, layout_explicit> (`imgBlk`)
    //    exercising get_imageblock_width, get_imageblock_height, imageblock_data, wg.barrier(8,2),
    //    SLM load/store, and write_imageblock_slice_to_texture_2d.v4f32!
    const std::string llValid = R"(
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare i32 @air.get_imageblock_width.i32()
declare i32 @air.get_imageblock_height.i32()
declare ptr addrspace(3) @air.imageblock_data.s_ib_pixel(<2 x i16>)
declare void @air.wg.barrier(i32, i32)
declare void @air.write_imageblock_slice_to_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(3), i1, <2 x i16>, <2 x i16>, <2 x i16>, i32, i32, i32)

define void @imgblk_roundtrip(ptr addrspace(3) %imgBlk, ptr addrspace(1) %dstTex, ptr addrspace(1) %outBuf, <2 x i16> %tid) {
entry:
  %w = call i32 @air.get_imageblock_width.i32()
  %h = call i32 @air.get_imageblock_height.i32()
  %p = call ptr addrspace(3) @air.imageblock_data.s_ib_pixel(<2 x i16> %tid)
  %tx = extractelement <2 x i16> %tid, i32 0
  %ty = extractelement <2 x i16> %tid, i32 1
  %tx32 = zext i16 %tx to i32
  %ty32 = zext i16 %ty to i32
  %fx = uitofp i32 %tx32 to float
  %fy = uitofp i32 %ty32 to float
  %fw = uitofp i32 %w to float
  %fh = uitofp i32 %h to float
  %v0 = insertelement <4 x float> undef, float %fx, i32 0
  %v1 = insertelement <4 x float> %v0, float %fy, i32 1
  %v2 = insertelement <4 x float> %v1, float %fw, i32 2
  %v3 = insertelement <4 x float> %v2, float %fh, i32 3
  store <4 x float> %v3, ptr addrspace(3) %p, align 16
  call void @air.wg.barrier(i32 8, i32 2)
  %p0 = call ptr addrspace(3) @air.imageblock_data.s_ib_pixel(<2 x i16> zeroinitializer)
  %rd = load <4 x float>, ptr addrspace(3) %p, align 16
  %idx = add i32 %tx32, %ty32
  %gep = getelementptr inbounds <4 x float>, ptr addrspace(1) %outBuf, i32 %idx
  store <4 x float> %rd, ptr addrspace(1) %gep, align 16
  call void @air.write_imageblock_slice_to_texture_2d.v4f32(ptr addrspace(1) %dstTex, ptr addrspace(3) %p0, i1 false, <2 x i16> zeroinitializer, <2 x i16> zeroinitializer, <2 x i16> zeroinitializer, i32 0, i32 0, i32 0)
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @imgblk_roundtrip, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.imageblock", !"explicit", !"air.imageblock_data_size", i32 16, !"air.arg_name", !"imgBlk"}
!4 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, access::write>", !"air.arg_name", !"dstTex"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.address_space", i32 1, !"air.read_write", !"air.arg_type_name", !"float4*", !"air.arg_name", !"outBuf"}
!6 = !{i32 3, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tid"}
)";
    std::vector<uint8_t> bcValid;
    assert(assembleLlToBc(llValid, bcValid));

    A830AirCompileRequest req{};
    req.bitcode_bytes = bcValid.data();
    req.bitcode_size  = bcValid.size();
    req.function_name = "imgblk_roundtrip";
    req.flags         = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS;
    A830AirCompiledShader out{};
    const A830AirStatus st = a830_air_compile(c, &req, &out);
    if (st != A830_AIR_OK) {
        std::fprintf(stderr, "imgblk_roundtrip compile FAIL st=%d: %s\n",
                     static_cast<int>(st), out.error_detail_utf8 ? out.error_detail_utf8 : "(null)");
    }
    assert(st == A830_AIR_OK);
    assert(out.ir3_bytes != nullptr && out.ir3_byte_count > 0u);
    assert((out.reflection.flags & A830_AIR_REFL_USES_SHARED_MEM) != 0u);
    assert((out.reflection.flags & A830_AIR_REFL_USES_BINDLESS) != 0u);
    bool sawIbBind = false, sawVaTbl = false;
    for (uint32_t i = 0u; i < out.reflection.binding_count; ++i) {
        const auto &b = out.reflection.bindings[i];
        if (b.kind == A830_AIR_BIND_IMAGEBLOCK && b.type_size == 16u) sawIbBind = true;
        if (b.kind == A830_AIR_BIND_BUFFER_CONSTANT && b.metal_index == 31u && b.buffer_size >= 400u) sawVaTbl = true;
    }
    assert(sawIbBind && sawVaTbl);
    // Gen8 errata check
    A830AirGen8ShaderDesc edesc{};
    edesc.chip_id = A830_AIR_CHIP_ADRENO_830;
    edesc.double_threadsize = (out.reflection.flags & A830_AIR_REFL_DOUBLE_THREADSIZE) ? 1u : 0u;
    edesc.wave_size = out.reflection.subgroup_size ? out.reflection.subgroup_size : 64u;
    edesc.shared_size_bytes = out.reflection.shared_size_bytes;
    edesc.addr_delay_slots = A830_AIR_GEN8_MIN_ADDR_DELAY_SLOTS;
    edesc.dpacc_delay_slots = A830_AIR_GEN8_MIN_DPACC_DELAY_SLOTS;
    edesc.delay_alu_to_alu = A830_AIR_GEN8_ALU_TO_ALU_DELAY;
    edesc.delay_non_alu = A830_AIR_GEN8_NON_ALU_DELAY;
    edesc.delay_cat3_src2_read = A830_AIR_GEN8_CAT3_SRC2_READ;
    edesc.uses_gen8_efu = 1u;
    edesc.constlen_vec4s = out.reflection.constlen_vec4s;
    edesc.cube_coord_sanitized = 1u;
    edesc.ssbo_desc_dw4_to_15_zero = 1u;
    char errBuf[256]{};
    assert(a830_air_gen8_verify_shader_errata(&edesc, errBuf, sizeof(errBuf)) == 0);
    const size_t ir3Bytes = out.ir3_byte_count;
    a830_air_shader_free(&out);

    // 2. Contract 7 negative test: implicit imageblock in compute MUST be honestly rejected
    const std::string llImplicit = R"(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"
define void @imgblk_implicit(ptr addrspace(3) %imgBlk) {
entry:
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @imgblk_implicit, !1, !2}
!1 = !{}
!2 = !{!3}
!3 = !{i32 0, !"air.imageblock", !"implicit", !"air.imageblock_data_size", i32 16, !"air.arg_name", !"imgBlk"}
)";
    std::vector<uint8_t> bcImp;
    assert(assembleLlToBc(llImplicit, bcImp));
    A830AirCompileRequest reqImp{};
    reqImp.bitcode_bytes = bcImp.data();
    reqImp.bitcode_size  = bcImp.size();
    reqImp.function_name = "imgblk_implicit";
    reqImp.flags         = A830_AIR_FLAG_BINDLESS;
    A830AirCompiledShader outImp{};
    assert(a830_air_compile(c, &reqImp, &outImp) == A830_AIR_ERR_UNSUPPORTED_INTRINSIC);
    a830_air_shader_free(&outImp);

    // 3. Contract 7 negative test: fragment-stage air.imageblock MUST be honestly rejected
    const std::string llFrag = R"(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"
define <4 x float> @imgblk_frag(ptr addrspace(3) %imgBlk) {
entry:
  ret <4 x float> zeroinitializer
}
!air.fragment = !{!0}
!0 = !{ptr @imgblk_frag, !1, !2}
!1 = !{!4}
!2 = !{!3}
!3 = !{i32 0, !"air.imageblock", !"explicit", !"air.imageblock_data_size", i32 16, !"air.arg_name", !"imgBlk"}
!4 = !{!"air.render_target", i32 0, i32 0}
)";
    std::vector<uint8_t> bcFrag;
    assert(assembleLlToBc(llFrag, bcFrag));
    A830AirCompileRequest reqFrag{};
    reqFrag.bitcode_bytes = bcFrag.data();
    reqFrag.bitcode_size  = bcFrag.size();
    reqFrag.function_name = "imgblk_frag";
    reqFrag.flags         = A830_AIR_FLAG_BINDLESS;
    A830AirCompiledShader outFrag{};
    assert(a830_air_compile(c, &reqFrag, &outFrag) == A830_AIR_ERR_UNSUPPORTED_INTRINSIC);
    a830_air_shader_free(&outFrag);

    a830_air_compiler_destroy(c);
    std::printf("  [PASS] test_phase9_compute_imageblock_air_to_ir3 (ir3=%zu B, Gen8 errata OK, Contract-7 frag/implicit reject OK)\n",
                ir3Bytes);
}

struct CompiledProbe {
    A830AirStatus status = A830_AIR_ERR_INVALID_ARGUMENT;
    std::string nir;
    std::string disasm;
    std::vector<A830AirBinding> bindings;
    std::vector<uint8_t> bitcode;
};

CompiledProbe compile_ll_probe(A830AirCompiler *c,
                               const std::string &ll,
                               const char *fn,
                               uint32_t extra_flags = 0u,
                               const A830AirFuncConstValue *fcs = nullptr,
                               uint32_t fc_count = 0u) {
    std::vector<uint8_t> bc;
    assert(assembleLlToBc(ll, bc));
    A830AirCompileRequest req{};
    req.bitcode_bytes       = bc.data();
    req.bitcode_size        = bc.size();
    req.function_name       = fn;
    req.func_constants      = fcs;
    req.func_constant_count = fc_count;
    req.flags               = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS |
                              A830_AIR_FLAG_CAPTURE_NIR | A830_AIR_FLAG_CAPTURE_DISASM | extra_flags;
    A830AirCompiledShader out{};
    CompiledProbe res;
    res.bitcode = std::move(bc);
    res.status = a830_air_compile(c, &req, &out);
    if (out.nir_utf8) res.nir.assign(out.nir_utf8, out.nir_bytes);
    if (out.disasm_utf8) res.disasm.assign(out.disasm_utf8, out.disasm_bytes);
    if (out.reflection.bindings && out.reflection.binding_count > 0u) {
        res.bindings.assign(out.reflection.bindings,
                            out.reflection.bindings + out.reflection.binding_count);
    }
    a830_air_shader_free(&out);
    return res;
}

std::string to_lower_ascii(std::string s) {
    for (char &ch : s) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return s;
}

size_t count_substr(const std::string &haystack, const std::string &needle) {
    size_t count = 0u;
    size_t pos = 0u;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

void run_fresh_process_with_env(const char *self_argv0, const char *child_flag,
                                const char *key, const char *value) {
    fflush(stdout);
    fflush(stderr);
    const pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv(key, value, 1);
        execl(self_argv0, self_argv0, child_flag, static_cast<char *>(nullptr));
        _exit(127);
    }
    int status = 0;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

void check_addr_imul24_bounds() {
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);
    const std::string ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

define void @k_imul(ptr addrspace(1) %buf, ptr addrspace(1) %params, <3 x i32> %lidArg) {
entry:
  %lid = extractelement <3 x i32> %lidArg, i32 0
  %p0 = load i32, ptr addrspace(1) %params, align 4
  %m_neg = mul i32 %lid, -7
  %m_big = mul i32 %lid, -10000000
  %m_unk = mul i32 %lid, %p0
  %m_pos = mul i32 %lid, 3
  %g_neg = getelementptr i8, ptr addrspace(1) %buf, i32 %m_neg
  %v_neg = load i32, ptr addrspace(1) %g_neg, align 1
  %g_big = getelementptr i8, ptr addrspace(1) %buf, i32 %m_big
  %v_big = load i32, ptr addrspace(1) %g_big, align 1
  %g_unk = getelementptr i8, ptr addrspace(1) %buf, i32 %m_unk
  %v_unk = load i32, ptr addrspace(1) %g_unk, align 1
  %g_pos = getelementptr i8, ptr addrspace(1) %buf, i32 %m_pos
  %v_pos = load i32, ptr addrspace(1) %g_pos, align 1
  %s = add i32 %v_neg, %v_unk
  %s1 = add i32 %s, %v_big
  %s2 = add i32 %s1, %v_pos
  %out = getelementptr i32, ptr addrspace(1) %buf, i32 8
  store i32 %s2, ptr addrspace(1) %out, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_imul, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"uchar*", !"air.arg_name", !"buf"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_name", !"int*", !"air.arg_name", !"params"}
!5 = !{i32 2, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint3", !"air.arg_name", !"lid"}
)LL";
    const CompiledProbe p = compile_ll_probe(c, ll, "k_imul");
    a830_air_compiler_destroy(c);
    assert(p.status == A830_AIR_OK);
    // Positive control: provably non-negative small lid * 3 lowers to umul24.
    assert(p.nir.find("umul24") != std::string::npos);
    // Negative controls: lid * (-7), lid * (-10000000) (outside signed 24-bit) and
    // lid * unknown_i32 must stay 32-bit imul (not imul24/umul24).
    assert(p.nir.find("0xfffffff9") != std::string::npos); // -7 hex
    assert(p.nir.find("0xff676980") != std::string::npos); // -10000000 hex (fits neither 24-bit signed nor unsigned)
    bool found_neg7_imul = false;
    bool found_big_imul = false;
    unsigned total_mul24 = 0u;
    size_t line_start = 0u;
    while (line_start < p.nir.size()) {
        const size_t line_end = p.nir.find('\n', line_start);
        const std::string line = p.nir.substr(
            line_start, (line_end == std::string::npos ? p.nir.size() : line_end) - line_start);
        line_start = (line_end == std::string::npos) ? p.nir.size() : line_end + 1u;
        if (line.find("umul24") != std::string::npos || line.find("imul24") != std::string::npos) {
            ++total_mul24;
        } else if (line.find("= imul ") != std::string::npos) {
            if (line.find("0xfffffff9") != std::string::npos) found_neg7_imul = true;
            if (line.find("0xff676980") != std::string::npos) found_big_imul = true;
        }
    }
    assert(found_neg7_imul);
    assert(found_big_imul);
    assert(total_mul24 == 1u); // only the positive control lid * 3 became mul24
}

void check_flatten_ro_guard_load_global() {
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);
    const std::string ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

define void @k_loop_lg(ptr addrspace(1) %base, ptr addrspace(1) %outBuf, ptr addrspace(1) %nPtr) {
entry:
  %n = load i32, ptr addrspace(1) %nPtr, align 4
  %kp = getelementptr i32, ptr addrspace(1) %nPtr, i32 1
  %k = load i32, ptr addrspace(1) %kp, align 4
  br label %loop
loop:
  %iv = phi i32 [ 0, %entry ], [ %iv_next, %after_if ]
  %acc = phi i32 [ 0, %entry ], [ %acc_next, %after_if ]
  %done = icmp uge i32 %iv, %n
  br i1 %done, label %exit, label %cond_blk
cond_blk:
  %cond = icmp ne i32 %iv, %k
  br i1 %cond, label %then, label %after_if
then:
  %byte_off = shl i32 %iv, 2
  %addr_va = zext i32 %byte_off to i64
  %addr = inttoptr i64 %addr_va to ptr addrspace(1)
  %v = load i32, ptr addrspace(1) %addr, align 4
  br label %after_if
after_if:
  %phi_v = phi i32 [ %v, %then ], [ %acc, %cond_blk ]
  %acc_next = add i32 %acc, %phi_v
  %iv_next = add i32 %iv, 1
  br label %loop
exit:
  %og = getelementptr i32, ptr addrspace(1) %outBuf, i32 0
  store i32 %acc, ptr addrspace(1) %og, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_loop_lg, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_name", !"uchar*", !"air.arg_name", !"base"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"int*", !"air.arg_name", !"outBuf"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_name", !"int*", !"air.arg_name", !"nPtr"}
)LL";
    const CompiledProbe p = compile_ll_probe(c, ll, "k_loop_lg");
    a830_air_compiler_destroy(c);
    assert(p.status == A830_AIR_OK);
    const std::string body = p.nir;
    assert(body.find("@load_global") != std::string::npos);
    // The `if (...)` guarding load_global inside the loop must survive (not be flattened
    // into an unconditional `bcsel` with a hoisted @load_global).
    const size_t loop_pos = body.find("con loop {");
    assert(loop_pos != std::string::npos);
    const std::string loop_txt = body.substr(loop_pos);
    const size_t lg_pos = loop_txt.find("@load_global");
    assert(lg_pos != std::string::npos);
    const std::string prefix = loop_txt.substr(0, lg_pos);
    const size_t if_pos = prefix.rfind("if ");
    const size_t loop_inner_if_end = prefix.rfind("}");
    assert(if_pos != std::string::npos && (loop_inner_if_end == std::string::npos || if_pos > loop_inner_if_end));
}

void check_ro_ssbo_ubo_promotion_default() {
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);
    const std::string ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

define void @k_rodev(ptr addrspace(1) %roBuf, ptr addrspace(1) %outBuf, <3 x i32> %tidArg) {
entry:
  %g = getelementptr i32, ptr addrspace(1) %roBuf, i32 1
  %v = load i32, ptr addrspace(1) %g, align 4
  %og = getelementptr i32, ptr addrspace(1) %outBuf, i32 0
  store i32 %v, ptr addrspace(1) %og, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_rodev, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.buffer_size", i32 256, !"air.arg_type_name", !"int*", !"air.arg_name", !"roBuf"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"int*", !"air.arg_name", !"outBuf"}
!5 = !{i32 2, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint3", !"air.arg_name", !"tid"}
)LL";
    const CompiledProbe p = compile_ll_probe(c, ll, "k_rodev");
    a830_air_compiler_destroy(c);
    assert(p.status == A830_AIR_OK);
    bool saw_ro_device = false;
    for (const auto &b : p.bindings) {
        if (b.metal_index == 0u) {
            assert(b.kind == A830_AIR_BIND_BUFFER_DEVICE);
            assert(b.kind != A830_AIR_BIND_BUFFER_CONSTANT);
            saw_ro_device = true;
        }
    }
    assert(saw_ro_device);
}

void check_ro_ssbo_ubo_promotion_opt_in_child() {
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);
    const std::string ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

define void @k_rodev(ptr addrspace(1) %roBuf, ptr addrspace(1) %outBuf, <3 x i32> %tidArg) {
entry:
  %g = getelementptr i32, ptr addrspace(1) %roBuf, i32 1
  %v = load i32, ptr addrspace(1) %g, align 4
  %og = getelementptr i32, ptr addrspace(1) %outBuf, i32 0
  store i32 %v, ptr addrspace(1) %og, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_rodev, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.buffer_size", i32 256, !"air.arg_type_name", !"int*", !"air.arg_name", !"roBuf"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"int*", !"air.arg_name", !"outBuf"}
!5 = !{i32 2, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint3", !"air.arg_name", !"tid"}
)LL";
    const CompiledProbe p = compile_ll_probe(c, ll, "k_rodev");
    a830_air_compiler_destroy(c);
    assert(p.status == A830_AIR_OK);
    bool saw_ubo = false;
    for (const auto &b : p.bindings) {
        if (b.metal_index == 0u && b.kind == A830_AIR_BIND_BUFFER_CONSTANT) saw_ubo = true;
    }
    assert(saw_ubo);
}

void check_fs_deriv_native_dsx_dsy() {
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);
    const std::string ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare <4 x float> @air.dfdx.v4f32(<4 x float>)
declare <4 x float> @air.dfdy.v4f32(<4 x float>)
define <4 x float> @f_deriv(<4 x float> %x) {
entry:
  %dx = call <4 x float> @air.dfdx.v4f32(<4 x float> %x)
  %dy = call <4 x float> @air.dfdy.v4f32(<4 x float> %x)
  %s = fadd <4 x float> %x, %dx
  %r = fadd <4 x float> %s, %dy
  ret <4 x float> %r
}
!air.fragment = !{!0}
!0 = !{ptr @f_deriv, !1, !2}
!1 = !{!4}
!2 = !{!3}
!3 = !{i32 0, !"air.fragment_input", !"user(locn0)", !"air.arg_type_name", !"float4", !"air.arg_name", !"x"}
!4 = !{!"air.render_target", i32 0, i32 0}
)LL";
    const CompiledProbe p = compile_ll_probe(c, ll, "f_deriv");
    a830_air_compiler_destroy(c);
    assert(p.status == A830_AIR_OK);
    assert(p.disasm.find("dsx") != std::string::npos);
    assert(p.disasm.find("dsy") != std::string::npos);
    assert(p.disasm.find("shfl.xor") == std::string::npos);
}

void check_fs_deriv_shfl_opt_in_child() {
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);
    const std::string ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare <4 x float> @air.dfdx.v4f32(<4 x float>)
declare <4 x float> @air.dfdy.v4f32(<4 x float>)
define <4 x float> @f_deriv(<4 x float> %x) {
entry:
  %dx = call <4 x float> @air.dfdx.v4f32(<4 x float> %x)
  %dy = call <4 x float> @air.dfdy.v4f32(<4 x float> %x)
  %s = fadd <4 x float> %x, %dx
  %r = fadd <4 x float> %s, %dy
  ret <4 x float> %r
}
!air.fragment = !{!0}
!0 = !{ptr @f_deriv, !1, !2}
!1 = !{!4}
!2 = !{!3}
!3 = !{i32 0, !"air.fragment_input", !"user(locn0)", !"air.arg_type_name", !"float4", !"air.arg_name", !"x"}
!4 = !{!"air.render_target", i32 0, i32 0}
)LL";
    const CompiledProbe p = compile_ll_probe(c, ll, "f_deriv");
    a830_air_compiler_destroy(c);
    assert(p.status == A830_AIR_OK);
    assert(p.disasm.find("shfl.xor") != std::string::npos);
}

void test_v59_and_deriv_compiler_invariants(const char *self_argv0) {
    run_fresh_process_with_env(self_argv0, "--opt-in-ubo-child",
                               "NM_AIR_PROMOTE_RO_SSBO_TO_UBO", "1");
    run_fresh_process_with_env(self_argv0, "--opt-in-shfl-child",
                               "NM_AIR_SHFL_DERIV", "1");
    check_addr_imul24_bounds();
    check_flatten_ro_guard_load_global();
    check_ro_ssbo_ubo_promotion_default();
    check_fs_deriv_native_dsx_dsy();
    std::printf("  [PASS] test_v59_and_deriv_compiler_invariants (imul24 bounds, guarded load_global kept, UBO promote opt-in, native dsx/dsy)\n");
}

void test_stib_nonzero_lod_mip_table() {
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);

    auto make_const_lod_ll = [](uint32_t lod_val) {
        return std::string(R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32)
define void @k_stib(ptr addrspace(1) %dst, <3 x i32> %tidArg) {
entry:
  %x = extractelement <3 x i32> %tidArg, i32 0
  %y = extractelement <3 x i32> %tidArg, i32 1
  %c0 = insertelement <2 x i32> undef, i32 %x, i32 0
  %coord = insertelement <2 x i32> %c0, i32 %y, i32 1
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %dst, <2 x i32> %coord, <4 x float> <float 1.0, float 0.5, float 0.25, float 1.0>, i32 )LL") +
               std::to_string(lod_val) + R"LL()
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_stib, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, access::write>", !"air.arg_name", !"dst"}
!4 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"tid"}
)LL";
    };

    auto find_mip_table = [](const std::vector<A830AirBinding> &bindings, A830AirBinding *out_b) -> bool {
        for (const auto &b : bindings) {
            if (b.kind == A830_AIR_BIND_TEX_MIP_TABLE) {
                if (out_b) *out_b = b;
                return true;
            }
        }
        return false;
    };

    // Constant LOD 0: original descriptor (slot 32), NO mip-table binding
    const CompiledProbe p0 = compile_ll_probe(c, make_const_lod_ll(0u), "k_stib", A830_AIR_FLAG_TEX_MIP_TABLE);
    assert(p0.status == A830_AIR_OK);
    assert(!find_mip_table(p0.bindings, nullptr));
    assert(p0.nir.find("bindless_resource_ir3") != std::string::npos);
    assert(p0.nir.find("32") != std::string::npos);
    assert(p0.nir.find("232") == std::string::npos && p0.nir.find("233") == std::string::npos);

    // Constant LOD 1: kind=11 reflection (slot=232, size=16), STIB redirected to slot 233
    A830AirBinding mb{};
    const CompiledProbe p1 = compile_ll_probe(c, make_const_lod_ll(1u), "k_stib", A830_AIR_FLAG_TEX_MIP_TABLE);
    assert(p1.status == A830_AIR_OK);
    assert(find_mip_table(p1.bindings, &mb));
    assert(mb.kind == A830_AIR_BIND_TEX_MIP_TABLE);
    assert(mb.metal_index == 0u);
    assert(mb.desc_slot == 232u);
    assert(mb.buffer_size == 16u);
    assert(p1.nir.find("233") != std::string::npos || p1.nir.find("0xe9") != std::string::npos);
    assert(to_lower_ascii(p1.disasm).find("stib") != std::string::npos);

    // Constant LOD 15: last valid slot 247 (232 + 15)
    const CompiledProbe p15 = compile_ll_probe(c, make_const_lod_ll(15u), "k_stib", A830_AIR_FLAG_TEX_MIP_TABLE);
    assert(p15.status == A830_AIR_OK);
    assert(find_mip_table(p15.bindings, &mb));
    assert(mb.desc_slot == 232u && mb.buffer_size == 16u);
    assert(p15.nir.find("247") != std::string::npos || p15.nir.find("0xf7") != std::string::npos);

    // Constant LOD 16: Fail-Fast (exceeds 232..247)
    const CompiledProbe p16 = compile_ll_probe(c, make_const_lod_ll(16u), "k_stib", A830_AIR_FLAG_TEX_MIP_TABLE);
    assert(p16.status == A830_AIR_ERR_UNSUPPORTED_INTRINSIC);

    // Dynamic LOD: clamped to umin(lod, 15) + 232, emits kind=11 binding
    const std::string dyn_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32)
define void @k_stib_dyn(ptr addrspace(1) %dst, ptr addrspace(1) %params, <3 x i32> %tidArg) {
entry:
  %lod = load i32, ptr addrspace(1) %params, align 4
  %x = extractelement <3 x i32> %tidArg, i32 0
  %y = extractelement <3 x i32> %tidArg, i32 1
  %c0 = insertelement <2 x i32> undef, i32 %x, i32 0
  %coord = insertelement <2 x i32> %c0, i32 %y, i32 1
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %dst, <2 x i32> %coord, <4 x float> <float 1.0, float 0.0, float 0.0, float 1.0>, i32 %lod)
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_stib_dyn, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, access::write>", !"air.arg_name", !"dst"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.buffer_size", i32 16, !"air.arg_type_name", !"uint*", !"air.arg_name", !"params"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"tid"}
)LL";
    const CompiledProbe pdyn = compile_ll_probe(c, dyn_ll, "k_stib_dyn", A830_AIR_FLAG_TEX_MIP_TABLE);
    assert(pdyn.status == A830_AIR_OK);
    assert(find_mip_table(pdyn.bindings, &mb));
    assert(mb.kind == A830_AIR_BIND_TEX_MIP_TABLE && mb.metal_index == 0u &&
           mb.desc_slot == 232u && mb.buffer_size == 16u);
    assert(pdyn.nir.find("umin") != std::string::npos);
    assert(pdyn.nir.find("232") != std::string::npos || pdyn.nir.find("0xe8") != std::string::npos);
    assert(to_lower_ascii(pdyn.disasm).find("stib") != std::string::npos);

    // Same texture writing two non-zero LODs (1 & 2) -> OK, single kind=11 binding
    const std::string same_tex_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32)
define void @k_stib_same(ptr addrspace(1) %dst, <3 x i32> %tidArg) {
entry:
  %x = extractelement <3 x i32> %tidArg, i32 0
  %y = extractelement <3 x i32> %tidArg, i32 1
  %c0 = insertelement <2 x i32> undef, i32 %x, i32 0
  %coord = insertelement <2 x i32> %c0, i32 %y, i32 1
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %dst, <2 x i32> %coord, <4 x float> <float 1.0, float 0.0, float 0.0, float 1.0>, i32 1)
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %dst, <2 x i32> %coord, <4 x float> <float 0.0, float 1.0, float 0.0, float 1.0>, i32 2)
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_stib_same, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, access::write>", !"air.arg_name", !"dst"}
!4 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"tid"}
)LL";
    const CompiledProbe psame = compile_ll_probe(c, same_tex_ll, "k_stib_same", A830_AIR_FLAG_TEX_MIP_TABLE);
    assert(psame.status == A830_AIR_OK);
    assert(find_mip_table(psame.bindings, &mb));
    assert(mb.metal_index == 0u && mb.desc_slot == 232u && mb.buffer_size == 16u);

    // First texture non-zero LOD (1), second texture constant LOD 0 -> OK
    const std::string mixed_zero_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32)
define void @k_stib_mix0(ptr addrspace(1) %t0, ptr addrspace(1) %t1, <3 x i32> %tidArg) {
entry:
  %x = extractelement <3 x i32> %tidArg, i32 0
  %y = extractelement <3 x i32> %tidArg, i32 1
  %c0 = insertelement <2 x i32> undef, i32 %x, i32 0
  %coord = insertelement <2 x i32> %c0, i32 %y, i32 1
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %t0, <2 x i32> %coord, <4 x float> <float 1.0, float 0.0, float 0.0, float 1.0>, i32 1)
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %t1, <2 x i32> %coord, <4 x float> <float 0.0, float 1.0, float 0.0, float 1.0>, i32 0)
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_stib_mix0, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, access::write>", !"air.arg_name", !"t0"}
!4 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, access::write>", !"air.arg_name", !"t1"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"tid"}
)LL";
    const CompiledProbe pmix0 = compile_ll_probe(c, mixed_zero_ll, "k_stib_mix0", A830_AIR_FLAG_TEX_MIP_TABLE);
    assert(pmix0.status == A830_AIR_OK);
    assert(find_mip_table(pmix0.bindings, &mb) && mb.metal_index == 0u);

    // Two distinct textures writing non-zero LOD -> Fail-Fast
    const std::string two_tex_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32)
define void @k_stib_two(ptr addrspace(1) %t0, ptr addrspace(1) %t1, <3 x i32> %tidArg) {
entry:
  %x = extractelement <3 x i32> %tidArg, i32 0
  %y = extractelement <3 x i32> %tidArg, i32 1
  %c0 = insertelement <2 x i32> undef, i32 %x, i32 0
  %coord = insertelement <2 x i32> %c0, i32 %y, i32 1
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %t0, <2 x i32> %coord, <4 x float> <float 1.0, float 0.0, float 0.0, float 1.0>, i32 1)
  call void @air.write_texture_2d.v4f32(ptr addrspace(1) %t1, <2 x i32> %coord, <4 x float> <float 0.0, float 1.0, float 0.0, float 1.0>, i32 2)
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_stib_two, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, access::write>", !"air.arg_name", !"t0"}
!4 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, access::write>", !"air.arg_name", !"t1"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"tid"}
)LL";
    const CompiledProbe ptwo = compile_ll_probe(c, two_tex_ll, "k_stib_two", A830_AIR_FLAG_TEX_MIP_TABLE);
    assert(ptwo.status == A830_AIR_ERR_UNSUPPORTED_INTRINSIC);

    // Flag toggle must produce distinct cache keys + kind=11 must round-trip intact through cache & blob
    A830AirCompileRequest req_off{};
    req_off.bitcode_bytes = pdyn.bitcode.data();
    req_off.bitcode_size  = pdyn.bitcode.size();
    req_off.function_name = "k_stib_dyn";
    req_off.flags         = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS;
    A830AirCompileRequest req_on = req_off;
    req_on.flags |= A830_AIR_FLAG_TEX_MIP_TABLE;

    A830AirCacheKey key_off{}, key_on{};
    assert(a830_air_cache_compute_key(A830_AIR_CHIP_ADRENO_830, &req_off, &key_off) == A830_AIR_OK);
    assert(a830_air_cache_compute_key(A830_AIR_CHIP_ADRENO_830, &req_on, &key_on) == A830_AIR_OK);
    assert(std::memcmp(key_off.bytes, key_on.bytes, 32u) != 0);

    A830AirCompiledShader compiled{};
    assert(a830_air_compile(c, &req_on, &compiled) == A830_AIR_OK);
    char tmpl[] = "/tmp/a830_stib_cache_XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != nullptr);
    assert(a830_air_cache_store(dir, &key_on, &compiled) == A830_AIR_CACHE_STORED);
    A830AirCompiledShader loaded{};
    assert(a830_air_cache_load(dir, A830_AIR_CHIP_ADRENO_830, &key_on, &loaded) == A830_AIR_CACHE_HIT);
    bool found_kind11 = false;
    for (uint32_t i = 0; i < loaded.reflection.binding_count; ++i) {
        const auto &b = loaded.reflection.bindings[i];
        if (b.kind == A830_AIR_BIND_TEX_MIP_TABLE) {
            assert(b.metal_index == 0u && b.desc_slot == 232u && b.buffer_size == 16u);
            found_kind11 = true;
        }
    }
    assert(found_kind11);
    uint8_t *blob = nullptr;
    size_t blob_sz = 0u;
    assert(a830_air_cache_encode_blob(&key_on, &compiled, &blob, &blob_sz) == A830_AIR_CACHE_STORED);
    A830AirCompiledShader blob_out{};
    assert(a830_air_cache_decode_blob(blob, blob_sz, A830_AIR_CHIP_ADRENO_830, &key_on, &blob_out) == A830_AIR_CACHE_HIT);
    bool found_blob_kind11 = false;
    for (uint32_t i = 0; i < blob_out.reflection.binding_count; ++i) {
        const auto &b = blob_out.reflection.bindings[i];
        if (b.kind == A830_AIR_BIND_TEX_MIP_TABLE) {
            assert(b.metal_index == 0u && b.desc_slot == 232u && b.buffer_size == 16u);
            found_blob_kind11 = true;
        }
    }
    assert(found_blob_kind11);
    std::free(blob);
    a830_air_shader_free(&blob_out);
    a830_air_shader_free(&loaded);
    a830_air_shader_free(&compiled);
    const std::string rmCmd = std::string("rm -rf '") + dir + "'";
    (void)std::system(rmCmd.c_str());

    a830_air_compiler_destroy(c);
    std::printf("  [PASS] test_stib_nonzero_lod_mip_table (LOD 0/1/15/16-fail/dyn, multi-tex fail, cache key & kind=11 round-trip)\n");
}

void test_is_null_texture_lowering() {
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);

    // 1. Static null folds to true with zero txs/getsize/getbuf instructions
    const std::string static_null_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare ptr addrspace(1) @air.get_null_texture_2d()
declare i1 @air.is_null_texture_2d(ptr addrspace(1))
define void @k_null_static(ptr addrspace(1) %outBuf) {
entry:
  %nt = call ptr addrspace(1) @air.get_null_texture_2d()
  %z = call i1 @air.is_null_texture_2d(ptr addrspace(1) %nt)
  %zi = zext i1 %z to i32
  store i32 %zi, ptr addrspace(1) %outBuf, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_null_static, !1, !2}
!1 = !{}
!2 = !{!3}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"uint*", !"air.arg_name", !"outBuf"}
)LL";
    const CompiledProbe p_static = compile_ll_probe(c, static_null_ll, "k_null_static");
    assert(p_static.status == A830_AIR_OK);
    assert(p_static.nir.find("txs") == std::string::npos);
    const std::string static_d = to_lower_ascii(p_static.disasm);
    assert(static_d.find("getsize") == std::string::npos && static_d.find("getbuf") == std::string::npos);
    assert(p_static.nir.find("0x00000001") != std::string::npos);

    // 2. Runtime t0 & t1 (2D) emit GETSIZE and preserve runtime branch; buffer emits GETBUF
    const std::string rt_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare i1 @air.is_null_texture_2d(ptr addrspace(1))
declare i1 @air.is_null_texture_buffer(ptr addrspace(1))
define void @k_null_rt(ptr addrspace(1) %t0, ptr addrspace(1) %t1, ptr addrspace(1) %tb, ptr addrspace(1) %outBuf) {
entry:
  %z0 = call i1 @air.is_null_texture_2d(ptr addrspace(1) %t0)
  %z1 = call i1 @air.is_null_texture_2d(ptr addrspace(1) %t1)
  %zb = call i1 @air.is_null_texture_buffer(ptr addrspace(1) %tb)
  %a0 = or i1 %z0, %z1
  %a1 = or i1 %a0, %zb
  br i1 %a1, label %if_null, label %if_live
if_null:
  store i32 99, ptr addrspace(1) %outBuf, align 4
  br label %done
if_live:
  store i32 7, ptr addrspace(1) %outBuf, align 4
  br label %done
done:
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_null_rt, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5, !6}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, access::read>", !"air.arg_name", !"t0"}
!4 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, access::read>", !"air.arg_name", !"t1"}
!5 = !{i32 2, !"air.texture", !"air.location_index", i32 2, i32 1, !"air.read", !"air.arg_type_name", !"texture_buffer<float, access::read>", !"air.arg_name", !"tb"}
!6 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"uint*", !"air.arg_name", !"outBuf"}
)LL";
    const CompiledProbe p_rt = compile_ll_probe(c, rt_ll, "k_null_rt");
    assert(p_rt.status == A830_AIR_OK);
    assert(count_substr(p_rt.nir, "txs") >= 3u);
    const std::string rt_d = to_lower_ascii(p_rt.disasm);
    assert(count_substr(rt_d, "getsize") >= 2u);
    assert(count_substr(rt_d, "getbuf") >= 1u);
    assert(p_rt.nir.find("if ") != std::string::npos || p_rt.nir.find("bcsel") != std::string::npos);

    // 3. Selected mixed null (select cond, t0, null) still checks runtime t0 via GETSIZE AND honors cond
    const std::string sel_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare ptr addrspace(1) @air.get_null_texture_2d()
declare i1 @air.is_null_texture_2d(ptr addrspace(1))
define void @k_null_sel(ptr addrspace(1) %t0, ptr addrspace(1) %params, ptr addrspace(1) %outBuf) {
entry:
  %flag = load i32, ptr addrspace(1) %params, align 4
  %cond = icmp ne i32 %flag, 0
  %nt = call ptr addrspace(1) @air.get_null_texture_2d()
  %pick = select i1 %cond, ptr addrspace(1) %t0, ptr addrspace(1) %nt
  %z = call i1 @air.is_null_texture_2d(ptr addrspace(1) %pick)
  %zi = zext i1 %z to i32
  store i32 %zi, ptr addrspace(1) %outBuf, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_null_sel, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, access::read>", !"air.arg_name", !"t0"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.buffer_size", i32 16, !"air.arg_type_name", !"uint*", !"air.arg_name", !"params"}
!5 = !{i32 2, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"uint*", !"air.arg_name", !"outBuf"}
)LL";
    const CompiledProbe p_sel = compile_ll_probe(c, sel_ll, "k_null_sel");
    assert(p_sel.status == A830_AIR_OK);
    assert(count_substr(p_sel.nir, "txs") == 1u);
    assert(to_lower_ascii(p_sel.disasm).find("getsize") != std::string::npos);

    // 4. Function constant pruning branch -> zero txs/getsize/getbuf; enabled -> emits getsize
    const std::string fc_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

@kUseTex = external constant i8
declare i1 @air.is_null_texture_2d(ptr addrspace(1))
define void @k_null_fc(ptr addrspace(1) %t0, ptr addrspace(1) %outBuf) {
entry:
  %fv = load i8, ptr @kUseTex, align 1
  %en = icmp ne i8 %fv, 0
  br i1 %en, label %check, label %skip
check:
  %z = call i1 @air.is_null_texture_2d(ptr addrspace(1) %t0)
  %zi = zext i1 %z to i32
  store i32 %zi, ptr addrspace(1) %outBuf, align 4
  br label %done
skip:
  store i32 42, ptr addrspace(1) %outBuf, align 4
  br label %done
done:
  ret void
}
!air.function_constants = !{!10}
!10 = !{ptr @kUseTex, !"bool", !"kUseTex", i32 0, i1 true}
!air.kernel = !{!0}
!0 = !{ptr @k_null_fc, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, access::read>", !"air.arg_name", !"t0"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"uint*", !"air.arg_name", !"outBuf"}
)LL";
    A830AirFuncConstValue fc_off{};
    fc_off.index = 0u;
    fc_off.type  = A830_AIR_FC_BOOL;
    fc_off.size  = 1u;
    fc_off.data[0] = 0u;
    const CompiledProbe p_fc_off = compile_ll_probe(c, fc_ll, "k_null_fc", 0u, &fc_off, 1u);
    assert(p_fc_off.status == A830_AIR_OK);
    assert(p_fc_off.nir.find("txs") == std::string::npos);
    const std::string fc_off_d = to_lower_ascii(p_fc_off.disasm);
    assert(fc_off_d.find("getsize") == std::string::npos && fc_off_d.find("getbuf") == std::string::npos);

    A830AirFuncConstValue fc_on = fc_off;
    fc_on.data[0] = 1u;
    const CompiledProbe p_fc_on = compile_ll_probe(c, fc_ll, "k_null_fc", 0u, &fc_on, 1u);
    assert(p_fc_on.status == A830_AIR_OK);
    assert(count_substr(p_fc_on.nir, "txs") == 1u);
    assert(to_lower_ascii(p_fc_on.disasm).find("getsize") != std::string::npos);

    // 5. CS / VS / FS descriptor set isolation
    const std::string vs_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare i1 @air.is_null_texture_2d(ptr addrspace(1))
define <4 x float> @v_null(ptr addrspace(1) %t0) {
entry:
  %z = call i1 @air.is_null_texture_2d(ptr addrspace(1) %t0)
  %x = select i1 %z, float 0.0, float 1.0
  %v0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %x, i32 0
  ret <4 x float> %v0
}
!air.vertex = !{!0}
!0 = !{ptr @v_null, !1, !2}
!1 = !{!4}
!2 = !{!3}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, access::read>", !"air.arg_name", !"t0"}
!4 = !{!"air.position"}
)LL";
    const CompiledProbe p_vs = compile_ll_probe(c, vs_ll, "v_null", A830_AIR_FLAG_FS_DESC_SET_1);
    assert(p_vs.status == A830_AIR_OK);
    assert(p_vs.nir.find("txs") != std::string::npos);
    assert(to_lower_ascii(p_vs.disasm).find("getsize") != std::string::npos);
    assert(!p_vs.bindings.empty() && p_vs.bindings[0].desc_set == 0u);

    const std::string fs_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare i1 @air.is_null_texture_2d(ptr addrspace(1))
define <4 x float> @f_null(ptr addrspace(1) %t0) {
entry:
  %z = call i1 @air.is_null_texture_2d(ptr addrspace(1) %t0)
  %r = select i1 %z, float 0.0, float 1.0
  %v0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %r, i32 0
  ret <4 x float> %v0
}
!air.fragment = !{!0}
!0 = !{ptr @f_null, !1, !2}
!1 = !{!4}
!2 = !{!3}
!3 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, access::read>", !"air.arg_name", !"t0"}
!4 = !{!"air.render_target", i32 0, i32 0}
)LL";
    const CompiledProbe p_fs = compile_ll_probe(c, fs_ll, "f_null", A830_AIR_FLAG_FS_DESC_SET_1);
    assert(p_fs.status == A830_AIR_OK);
    assert(p_fs.nir.find("txs") != std::string::npos);
    assert(to_lower_ascii(p_fs.disasm).find("getsize") != std::string::npos);
    assert(!p_fs.bindings.empty() && p_fs.bindings[0].desc_set == 1u);
    assert(p_rt.bindings[0].desc_set == 0u);
    // Also verify bindless handle instruction encodes desc_set=1 for FS vs desc_set=0 for CS/VS
    assert(p_fs.nir.find("desc_set=1") != std::string::npos);
    assert(p_vs.nir.find("desc_set=0") != std::string::npos);
    assert(p_rt.nir.find("desc_set=0") != std::string::npos);

    a830_air_compiler_destroy(c);
    std::printf("  [PASS] test_is_null_texture_lowering (static true, runtime t0/t1 GETSIZE/GETBUF, Selected+null, FC-pruned, CS/VS/FS desc_set)\n");
}

const char *kFsPrefetchTestLl = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @fs_pf(<2 x float> %uv, ptr addrspace(1) %tex, ptr addrspace(2) %smp, ptr addrspace(2) %cb) {
entry:
  %t = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %smp, <2 x float> %uv, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %k = load <4 x float>, ptr addrspace(2) %cb, align 16
  %r = fmul <4 x float> %t, %k
  ret <4 x float> %r
}

!air.fragment = !{!0}
!0 = !{ptr @fs_pf, !1, !2}
!1 = !{!6}
!2 = !{!3, !4, !5, !7}
!3 = !{i32 0, !"air.fragment_input", !"user(locn0)", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!4 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"tex"}
!5 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
!6 = !{!"air.render_target", i32 0, i32 0}
!7 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.address_space", i32 2, !"air.read", !"air.buffer_size", i32 16, !"air.arg_type_name", !"float4*", !"air.arg_name", !"cb"}
)LL";

void check_no_early_preamble_child() {
    const char *rev = a830_air_compiler_revision();
    assert(rev != nullptr && std::strstr(rev, "-noep") != nullptr);
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);
    std::vector<uint8_t> bc;
    assert(assembleLlToBc(kFsPrefetchTestLl, bc));
    A830AirCompileRequest req{};
    req.bitcode_bytes = bc.data();
    req.bitcode_size  = bc.size();
    req.function_name = "fs_pf";
    req.flags         = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS | A830_AIR_FLAG_FS_DESC_SET_1;
    A830AirCompiledShader out{};
    assert(a830_air_compile(c, &req, &out) == A830_AIR_OK);
    assert((out.reflection.flags & A830_AIR_REFL_EARLY_PREAMBLE) == 0u);
    a830_air_shader_free(&out);
    a830_air_compiler_destroy(c);
}

void check_no_tex_prefetch_child() {
    const char *rev = a830_air_compiler_revision();
    assert(rev != nullptr && std::strstr(rev, "-noprefetch") != nullptr);
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);
    std::vector<uint8_t> bc;
    assert(assembleLlToBc(kFsPrefetchTestLl, bc));
    A830AirCompileRequest req{};
    req.bitcode_bytes = bc.data();
    req.bitcode_size  = bc.size();
    req.function_name = "fs_pf";
    req.flags         = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS | A830_AIR_FLAG_FS_DESC_SET_1;
    A830AirCompiledShader out{};
    assert(a830_air_compile(c, &req, &out) == A830_AIR_OK);
    assert(out.reflection.num_sampler_prefetch == 0u);
    a830_air_shader_free(&out);
    a830_air_compiler_destroy(c);
}

void test_pillar_a_ep_fp16_unroll_prefetch(const char *self_argv0) {
    const char *rev = a830_air_compiler_revision();
    assert(std::strstr(rev, "air-to-nir-v40-") != nullptr);
    assert(std::strstr(rev, "-noep") == nullptr);
    assert(std::strstr(rev, "-noprefetch") == nullptr);

    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);

    // A1 + A3: FS with UBO load (early preamble) + direct UV sample (prefetch)
    {
        std::vector<uint8_t> bc;
        assert(assembleLlToBc(kFsPrefetchTestLl, bc));
        A830AirCompileRequest req{};
        req.bitcode_bytes = bc.data();
        req.bitcode_size  = bc.size();
        req.function_name = "fs_pf";
        req.flags         = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS |
                            A830_AIR_FLAG_FS_DESC_SET_1 | A830_AIR_FLAG_CAPTURE_DISASM;
        A830AirCompiledShader out{};
        assert(a830_air_compile(c, &req, &out) == A830_AIR_OK);
        assert((out.reflection.flags & A830_AIR_REFL_EARLY_PREAMBLE) != 0u);
        assert(out.disasm_utf8 && to_lower_ascii(out.disasm_utf8).find("shps") != std::string::npos);
        assert(out.reflection.num_sampler_prefetch >= 1u);
        const auto &pf0 = out.reflection.sampler_prefetch[0];
        assert(pf0.bindless == 1u && pf0.tex_opc == 0u);
        assert(pf0.dst <= 0x3Fu && pf0.samp_id <= 7u && pf0.tex_id <= 7u);
        a830_air_shader_free(&out);
    }

    // A2a: native 16-bit half pow/powr (hlog2/hexp2, no f2f32/f2f16 widening)
    {
        const std::string fp16_pow_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare half @air.powr.f16(half, half)
declare half @air.pow.f16(half, half)

define void @k_hpow(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %gid) {
entry:
  %p0 = getelementptr inbounds half, ptr addrspace(1) %in, i32 %gid
  %p1 = getelementptr inbounds half, ptr addrspace(1) %p0, i32 1
  %a = load half, ptr addrspace(1) %p0, align 2
  %b = load half, ptr addrspace(1) %p1, align 2
  %r0 = call half @air.powr.f16(half %a, half %b)
  %r1 = call half @air.pow.f16(half %a, half %b)
  %s = fadd half %r0, %r1
  %o = getelementptr inbounds half, ptr addrspace(1) %out, i32 %gid
  store half %s, ptr addrspace(1) %o, align 2
  ret void
}

!air.kernel = !{!0}
!0 = !{ptr @k_hpow, !1, !2}
!1 = !{}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.address_space", i32 1, !"air.read", !"air.arg_type_name", !"half*", !"air.arg_name", !"in"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.address_space", i32 1, !"air.write", !"air.arg_type_name", !"half*", !"air.arg_name", !"out"}
!5 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
)LL";
        const CompiledProbe p = compile_ll_probe(c, fp16_pow_ll, "k_hpow");
        assert(p.status == A830_AIR_OK);
        const std::string dl = to_lower_ascii(p.disasm);
        assert(p.nir.find("flog2") != std::string::npos);
        assert(p.nir.find("fexp2") != std::string::npos);
        assert(p.nir.find("f2f32") == std::string::npos);
        assert(p.nir.find("f2f16") == std::string::npos);
        assert(dl.find("hlog2") != std::string::npos);
        assert(dl.find("hexp2") != std::string::npos);
    }

    // A2b: FS read-only texture sample loop partial 4x unroll with 0 spill
    {
        const std::string fs_blur_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @fs_blur(<2 x float> %uv, ptr addrspace(1) %tex, ptr addrspace(2) %smp, ptr addrspace(2) %cb) {
entry:
  %n = load i32, ptr addrspace(2) %cb, align 4
  br label %loop

loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %acc = phi <4 x float> [ zeroinitializer, %entry ], [ %acc2, %loop ]
  %fi = sitofp i32 %i to float
  %du = fmul float %fi, 0.0078125
  %u0 = extractelement <2 x float> %uv, i32 0
  %u1 = fadd float %u0, %du
  %c = insertelement <2 x float> %uv, float %u1, i32 0
  %s = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(2) %smp, <2 x float> %c, i1 false, <2 x i32> zeroinitializer, i1 true, float 0.0, float 0.0, i32 0)
  %acc2 = fadd <4 x float> %acc, %s
  %next = add i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret <4 x float> %acc2
}

!air.fragment = !{!0}
!0 = !{ptr @fs_blur, !1, !2}
!1 = !{!6}
!2 = !{!3, !4, !5, !7}
!3 = !{i32 0, !"air.fragment_input", !"user(locn0)", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!4 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"tex"}
!5 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
!6 = !{!"air.render_target", i32 0, i32 0}
!7 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.address_space", i32 2, !"air.read", !"air.buffer_size", i32 4, !"air.arg_type_name", !"int*", !"air.arg_name", !"cb"}
)LL";
        std::vector<uint8_t> bc;
        assert(assembleLlToBc(fs_blur_ll, bc));
        A830AirCompileRequest req{};
        req.bitcode_bytes = bc.data();
        req.bitcode_size  = bc.size();
        req.function_name = "fs_blur";
        req.flags         = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS |
                            A830_AIR_FLAG_FS_DESC_SET_1 | A830_AIR_FLAG_CAPTURE_NIR |
                            A830_AIR_FLAG_CAPTURE_DISASM;
        A830AirCompiledShader out{};
        assert(a830_air_compile(c, &req, &out) == A830_AIR_OK);
        assert(out.reflection.pvtmem_size_bytes == 0u);
        assert(out.nir_utf8 && count_substr(out.nir_utf8, "txl ") >= 4u);
        a830_air_shader_free(&out);

        // Negative guard: implicit-LOD FS texture loop (is_lod=false -> nir_texop_tex) must NOT unroll.
        const std::string fs_blur_implicit_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

declare <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

define <4 x float> @fs_blur_imp(<2 x float> %uv, ptr addrspace(1) %img, ptr addrspace(2) %smp, ptr addrspace(2) %cb) {
entry:
  %n = load i32, ptr addrspace(2) %cb, align 4
  br label %loop

loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %acc = phi <4 x float> [ zeroinitializer, %entry ], [ %acc2, %loop ]
  %fi = sitofp i32 %i to float
  %du = fmul float %fi, 0.0078125
  %u0 = extractelement <2 x float> %uv, i32 0
  %u1 = fadd float %u0, %du
  %c = insertelement <2 x float> %uv, float %u1, i32 0
  %s = call <4 x float> @air.sample_texture_2d.v4f32(ptr addrspace(1) %img, ptr addrspace(2) %smp, <2 x float> %c, i1 false, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %acc2 = fadd <4 x float> %acc, %s
  %next = add i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %exit, label %loop

exit:
  ret <4 x float> %acc2
}

!air.fragment = !{!0}
!0 = !{ptr @fs_blur_imp, !1, !2}
!1 = !{!6}
!2 = !{!3, !4, !5, !7}
!3 = !{i32 0, !"air.fragment_input", !"user(locn0)", !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!4 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, access::sample>", !"air.arg_name", !"img"}
!5 = !{i32 2, !"air.sampler", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"sampler", !"air.arg_name", !"smp"}
!6 = !{!"air.render_target", i32 0, i32 0}
!7 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.address_space", i32 2, !"air.read", !"air.buffer_size", i32 4, !"air.arg_type_name", !"int*", !"air.arg_name", !"cb"}
)LL";
        std::vector<uint8_t> bcImp;
        assert(assembleLlToBc(fs_blur_implicit_ll, bcImp));
        A830AirCompileRequest reqImp{};
        reqImp.bitcode_bytes = bcImp.data();
        reqImp.bitcode_size  = bcImp.size();
        reqImp.function_name = "fs_blur_imp";
        reqImp.flags         = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS |
                               A830_AIR_FLAG_FS_DESC_SET_1 | A830_AIR_FLAG_CAPTURE_NIR;
        A830AirCompiledShader outImp{};
        assert(a830_air_compile(c, &reqImp, &outImp) == A830_AIR_OK);
        assert(outImp.nir_utf8 && count_substr(outImp.nir_utf8, "tex ") < 4u);
        a830_air_shader_free(&outImp);
    }

    a830_air_compiler_destroy(c);

    run_fresh_process_with_env(self_argv0, "--no-ep-child", "A830_AIR_NO_EARLY_PREAMBLE", "1");
    run_fresh_process_with_env(self_argv0, "--no-prefetch-child", "A830_AIR_NO_TEX_PREFETCH", "1");
    std::printf("  [PASS] test_pillar_a_ep_fp16_unroll_prefetch (A1 ep+noep, A2 hpow+fs_unroll4 0 spill, A3 prefetch+noprefetch)\n");
}

void test_binning_vs_variant_and_cache_v13() {
    A830AirCompiler *c = nullptr;
    assert(a830_air_compiler_create(A830_AIR_CHIP_ADRENO_830, &c) == A830_AIR_OK);

    // 1. Standard VS with position + varying -> must emit bs variant, zero vs_writes_mem
    const std::string vs_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

%vs_out = type { <4 x float>, <4 x float> }

define %vs_out @v_bin_pos(i32 %vid, ptr addrspace(2) %cb) {
entry:
  %p0 = getelementptr inbounds <4 x float>, ptr addrspace(2) %cb, i32 %vid
  %pos = load <4 x float>, ptr addrspace(2) %p0, align 16
  %uv = fmul <4 x float> %pos, <float 0.5, float 0.5, float 1.0, float 1.0>
  %r0 = insertvalue %vs_out undef, <4 x float> %pos, 0
  %r1 = insertvalue %vs_out %r0, <4 x float> %uv, 1
  ret %vs_out %r1
}

!air.vertex = !{!0}
!0 = !{ptr @v_bin_pos, !1, !2}
!1 = !{!4, !5}
!2 = !{!3, !6}
!3 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!4 = !{!"air.position", !"air.arg_type_name", !"float4"}
!5 = !{!"air.vertex_output", !"user(locn0)", !"air.arg_type_name", !"float4"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.address_space", i32 2, !"air.read", !"air.arg_type_name", !"float4*", !"air.arg_name", !"cb"}
)LL";
    std::vector<uint8_t> vs_bc;
    assert(assembleLlToBc(vs_ll, vs_bc));
    A830AirCompileRequest req{};
    req.bitcode_bytes = vs_bc.data();
    req.bitcode_size  = vs_bc.size();
    req.function_name = "v_bin_pos";
    req.flags         = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS;
    A830AirCompiledShader vs{};
    assert(a830_air_compile(c, &req, &vs) == A830_AIR_OK);
    assert(vs.bs_binary != nullptr && vs.bs_binary_bytes > 0u);
    assert(vs.reflection.bs_binary_bytes == vs.bs_binary_bytes);
    assert(vs.reflection.bs_sizedwords > 0u);
    assert((vs.reflection.flags & A830_AIR_REFL_VS_WRITES_MEM) == 0u);
    assert(vs.reflection.bs_pos_regid != A830_AIR_INVALID_REGID);
    assert(vs.reflection.bs_vs_out_count >= 1u);
    assert(vs.reflection.bs_constlen_vec4s <= vs.reflection.constlen_vec4s);

    // Cache v13 round-trip (disk + in-memory blob) preserves bs_binary & bs_* reflection
    A830AirCacheKey key{};
    assert(a830_air_cache_compute_key(A830_AIR_CHIP_ADRENO_830, &req, &key) == A830_AIR_OK);
    char tmpl[] = "/tmp/a830_bscache_XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != nullptr);
    assert(a830_air_cache_store(dir, &key, &vs) == A830_AIR_CACHE_STORED);
    A830AirCompiledShader vs_disk{};
    assert(a830_air_cache_load(dir, A830_AIR_CHIP_ADRENO_830, &key, &vs_disk) == A830_AIR_CACHE_HIT);
    assert(vs_disk.bs_binary != nullptr && vs_disk.bs_binary_bytes == vs.bs_binary_bytes);
    assert(std::memcmp(vs_disk.bs_binary, vs.bs_binary, vs.bs_binary_bytes) == 0);
    assert(vs_disk.reflection.bs_pos_regid == vs.reflection.bs_pos_regid);
    assert(vs_disk.reflection.bs_vs_out_reg[0] == vs.reflection.bs_vs_out_reg[0]);
    assert(vs_disk.reflection.bs_vpc_stride == vs.reflection.bs_vpc_stride);
    a830_air_shader_free(&vs_disk);
    uint8_t *blob = nullptr;
    size_t blob_sz = 0u;
    assert(a830_air_cache_encode_blob(&key, &vs, &blob, &blob_sz) == A830_AIR_CACHE_STORED);
    A830AirCompiledShader vs_blob{};
    assert(a830_air_cache_decode_blob(blob, blob_sz, A830_AIR_CHIP_ADRENO_830, &key, &vs_blob) == A830_AIR_CACHE_HIT);
    assert(vs_blob.bs_binary_bytes == vs.bs_binary_bytes);
    assert(std::memcmp(vs_blob.bs_binary, vs.bs_binary, vs.bs_binary_bytes) == 0);
    a830_air_shader_free(&vs_blob);
    std::free(blob);
    std::string rmCmd = std::string("rm -rf ") + dir;
    (void)std::system(rmCmd.c_str());
    a830_air_shader_free(&vs);

    // 2. VS writing device memory must flag A830_AIR_REFL_VS_WRITES_MEM
    const std::string vs_wr_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

define <4 x float> @v_writes_mem(i32 %vid, ptr addrspace(1) %out) {
entry:
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i32 %vid
  store <4 x float> <float 1.0, float 2.0, float 3.0, float 4.0>, ptr addrspace(1) %p, align 16
  ret <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>
}

!air.vertex = !{!0}
!0 = !{ptr @v_writes_mem, !1, !2}
!1 = !{!4}
!2 = !{!3, !5}
!3 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!4 = !{!"air.position", !"air.arg_type_name", !"float4"}
!5 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.address_space", i32 1, !"air.write", !"air.arg_type_name", !"float4*", !"air.arg_name", !"out"}
)LL";
    std::vector<uint8_t> wr_bc;
    assert(assembleLlToBc(vs_wr_ll, wr_bc));
    A830AirCompileRequest wr_req{};
    wr_req.bitcode_bytes = wr_bc.data();
    wr_req.bitcode_size  = wr_bc.size();
    wr_req.function_name = "v_writes_mem";
    wr_req.flags         = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS;
    A830AirCompiledShader vs_wr{};
    assert(a830_air_compile(c, &wr_req, &vs_wr) == A830_AIR_OK);
    assert((vs_wr.reflection.flags & A830_AIR_REFL_VS_WRITES_MEM) != 0u);
    a830_air_shader_free(&vs_wr);

    // 3. FS and CS must keep bs_binary == NULL and bs_binary_bytes == 0
    std::vector<uint8_t> fs_bc;
    assert(assembleLlToBc(kFsPrefetchTestLl, fs_bc));
    A830AirCompileRequest fs_req{};
    fs_req.bitcode_bytes = fs_bc.data();
    fs_req.bitcode_size  = fs_bc.size();
    fs_req.function_name = "fs_pf";
    fs_req.flags         = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS | A830_AIR_FLAG_FS_DESC_SET_1;
    A830AirCompiledShader fs{};
    assert(a830_air_compile(c, &fs_req, &fs) == A830_AIR_OK);
    assert(fs.bs_binary == nullptr && fs.bs_binary_bytes == 0u && fs.reflection.bs_binary_bytes == 0u);
    a830_air_shader_free(&fs);

    const std::string cs_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

define void @k_nobs(ptr addrspace(1) %out, i32 %gid) {
entry:
  %p = getelementptr inbounds float, ptr addrspace(1) %out, i32 %gid
  store float 1.0, ptr addrspace(1) %p, align 4
  ret void
}
!air.kernel = !{!0}
!0 = !{ptr @k_nobs, !1, !2}
!1 = !{}
!2 = !{!3, !4}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.address_space", i32 1, !"air.write", !"air.arg_type_name", !"float*", !"air.arg_name", !"out"}
!4 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
)LL";
    std::vector<uint8_t> cs_bc;
    assert(assembleLlToBc(cs_ll, cs_bc));
    A830AirCompileRequest cs_req{};
    cs_req.bitcode_bytes = cs_bc.data();
    cs_req.bitcode_size  = cs_bc.size();
    cs_req.function_name = "k_nobs";
    cs_req.flags         = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS;
    A830AirCompiledShader cs{};
    assert(a830_air_compile(c, &cs_req, &cs) == A830_AIR_OK);
    assert(cs.bs_binary == nullptr && cs.bs_binary_bytes == 0u && cs.reflection.bs_binary_bytes == 0u);
    a830_air_shader_free(&cs);

    // 4. Multi-attribute 3D VS (pos + normal + uv): bs prunes normal & uv, sets bs_attr_* 1:1
    const std::string vs_3d_ll = R"LL(
target datalayout = "e-p:64:64:64-i32:32:32-f32:32:32-n8:16:32"
target triple = "air64-apple-ios18.0.0"

%v3d_out = type { <4 x float>, <4 x float>, <2 x float> }

define %v3d_out @v_3d_attrs(<4 x float> %pos, <4 x float> %nrm, <2 x float> %uv) {
entry:
  %r0 = insertvalue %v3d_out undef, <4 x float> %pos, 0
  %r1 = insertvalue %v3d_out %r0, <4 x float> %nrm, 1
  %r2 = insertvalue %v3d_out %r1, <2 x float> %uv, 2
  ret %v3d_out %r2
}

!air.vertex = !{!0}
!0 = !{ptr @v_3d_attrs, !1, !2}
!1 = !{!6, !7, !8}
!2 = !{!3, !4, !5}
!3 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!4 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"nrm"}
!5 = !{i32 2, !"air.vertex_input", !"air.location_index", i32 2, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"uv"}
!6 = !{!"air.position", !"air.arg_type_name", !"float4"}
!7 = !{!"air.vertex_output", !"user(locn0)", !"air.arg_type_name", !"float4"}
!8 = !{!"air.vertex_output", !"user(locn1)", !"air.arg_type_name", !"float2"}
)LL";
    std::vector<uint8_t> v3d_bc;
    assert(assembleLlToBc(vs_3d_ll, v3d_bc));
    A830AirCompileRequest v3d_req{};
    v3d_req.bitcode_bytes = v3d_bc.data();
    v3d_req.bitcode_size  = v3d_bc.size();
    v3d_req.function_name = "v_3d_attrs";
    v3d_req.flags         = A830_AIR_FLAG_ALLOW_FP16 | A830_AIR_FLAG_BINDLESS;
    A830AirCompiledShader v3d{};
    assert(a830_air_compile(c, &v3d_req, &v3d) == A830_AIR_OK);
    assert(v3d.bs_binary != nullptr && v3d.bs_binary_bytes > 0u);
    assert((v3d.reflection.bs_flags & (1u << 4)) != 0u);
    bool sawPosKept = false;
    uint32_t prunedCnt = 0u;
    for (uint32_t ii = 0u; ii < v3d.reflection.input_count; ++ii) {
        const auto &inSlot = v3d.reflection.inputs[ii];
        if (inSlot.sysval) continue;
        if (inSlot.location == 0u) {
            assert(v3d.reflection.bs_attr_regid[ii] != A830_AIR_INVALID_REGID);
            assert(v3d.reflection.bs_attr_compmask[ii] != 0u);
            sawPosKept = true;
        } else {
            assert(v3d.reflection.bs_attr_regid[ii] == A830_AIR_INVALID_REGID);
            assert(v3d.reflection.bs_attr_compmask[ii] == 0u);
            ++prunedCnt;
        }
    }
    assert(sawPosKept && prunedCnt == 2u);
    A830AirCacheKey v3d_key{};
    assert(a830_air_cache_compute_key(A830_AIR_CHIP_ADRENO_830, &v3d_req, &v3d_key) == A830_AIR_OK);
    uint8_t *v3d_blob = nullptr;
    size_t v3d_blob_sz = 0u;
    assert(a830_air_cache_encode_blob(&v3d_key, &v3d, &v3d_blob, &v3d_blob_sz) == A830_AIR_CACHE_STORED);
    A830AirCompiledShader v3d_rt{};
    assert(a830_air_cache_decode_blob(v3d_blob, v3d_blob_sz, A830_AIR_CHIP_ADRENO_830, &v3d_key, &v3d_rt) == A830_AIR_CACHE_HIT);
    assert(std::memcmp(v3d_rt.reflection.bs_attr_regid, v3d.reflection.bs_attr_regid, 32) == 0);
    assert(std::memcmp(v3d_rt.reflection.bs_attr_compmask, v3d.reflection.bs_attr_compmask, 32) == 0);
    a830_air_shader_free(&v3d_rt);
    std::free(v3d_blob);
    a830_air_shader_free(&v3d);

    a830_air_compiler_destroy(c);
    std::printf("  [PASS] test_binning_vs_variant_and_cache_v13 (VS bs + 3D bs_attr + Cache v13 + VS_WRITES_MEM + FS/CS zero)\n");
}

} // namespace

int main(int argc, char **argv) {
    if (argc > 1 && std::strcmp(argv[1], "--opt-in-ubo-child") == 0) {
        check_ro_ssbo_ubo_promotion_opt_in_child();
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "--opt-in-shfl-child") == 0) {
        check_fs_deriv_shfl_opt_in_child();
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "--no-ep-child") == 0) {
        check_no_early_preamble_child();
        return 0;
    }
    if (argc > 1 && std::strcmp(argv[1], "--no-prefetch-child") == 0) {
        check_no_tex_prefetch_child();
        return 0;
    }
    std::printf("Running Phase 2/9 Gen8 nm_air + Errata + Format-v3 Cache + imgBlk tests...\n");
    test_gen8_compiler_create();
    test_gen8_errata_guardrails();
    test_format_v3_atomic_disk_cache();
    test_phase9_compute_imageblock_air_to_ir3();
    test_v59_and_deriv_compiler_invariants(argv[0]);
    test_stib_nonzero_lod_mip_table();
    test_is_null_texture_lowering();
    test_pillar_a_ep_fp16_unroll_prefetch(argv[0]);
    test_binning_vs_variant_and_cache_v13();
    std::printf("ALL PHASE 2/9 NM_AIR GEN8 HOST TESTS PASSED!\n");
    return 0;
}
