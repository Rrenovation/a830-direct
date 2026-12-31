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

    // Self-authenticating in-memory .nmir3 blob encode/decode (used by MetalPackStore)
    uint8_t *blob = nullptr;
    size_t blobSz = 0u;
    assert(nm_air_cache_encode_blob(&key, &in, &blob, &blobSz) == NM_AIR_CACHE_STORED);
    assert(blob != nullptr && blobSz > 128u);
    NmAirCompiledShader blobOut{};
    assert(nm_air_cache_decode_blob(blob, blobSz, NM_AIR_CHIP_ADRENO_830, &key, &blobOut) == NM_AIR_CACHE_HIT);
    assert(blobOut.ir3_byte_count == sizeof(fakeIr3));
    assert(std::memcmp(blobOut.ir3_bytes, fakeIr3, sizeof(fakeIr3)) == 0);
    assert(blobOut.reflection.cs_wgid_constid == 0xC0u);
    assert(blobOut.reflection.binding_count == 1u);
    nm_air_shader_free(&blobOut);
    // Wrong chip_id and single-bit corruption must be rejected
    NmAirCompiledShader badBlob{};
    assert(nm_air_cache_decode_blob(blob, blobSz, NM_AIR_CHIP_ADRENO_740, &key, &badBlob) != NM_AIR_CACHE_HIT);
    blob[blobSz - 1u] ^= 0x01u;
    assert(nm_air_cache_decode_blob(blob, blobSz, NM_AIR_CHIP_ADRENO_830, &key, &badBlob) != NM_AIR_CACHE_HIT);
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
    NmAirCompiler *c = nullptr;
    assert(nm_air_compiler_create(NM_AIR_CHIP_ADRENO_830, &c) == NM_AIR_OK);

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

    NmAirCompileRequest req{};
    req.bitcode_bytes = bcValid.data();
    req.bitcode_size  = bcValid.size();
    req.function_name = "imgblk_roundtrip";
    req.flags         = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS;
    NmAirCompiledShader out{};
    const NmAirStatus st = nm_air_compile(c, &req, &out);
    if (st != NM_AIR_OK) {
        std::fprintf(stderr, "imgblk_roundtrip compile FAIL st=%d: %s\n",
                     static_cast<int>(st), out.error_detail_utf8 ? out.error_detail_utf8 : "(null)");
    }
    assert(st == NM_AIR_OK);
    assert(out.ir3_bytes != nullptr && out.ir3_byte_count > 0u);
    assert((out.reflection.flags & NM_AIR_REFL_USES_SHARED_MEM) != 0u);
    assert((out.reflection.flags & NM_AIR_REFL_USES_BINDLESS) != 0u);
    bool sawIbBind = false, sawVaTbl = false;
    for (uint32_t i = 0u; i < out.reflection.binding_count; ++i) {
        const auto &b = out.reflection.bindings[i];
        if (b.kind == NM_AIR_BIND_IMAGEBLOCK && b.type_size == 16u) sawIbBind = true;
        if (b.kind == NM_AIR_BIND_BUFFER_CONSTANT && b.metal_index == 31u && b.buffer_size >= 400u) sawVaTbl = true;
    }
    assert(sawIbBind && sawVaTbl);
    // Gen8 errata check
    NmAirGen8ShaderDesc edesc{};
    edesc.chip_id = NM_AIR_CHIP_ADRENO_830;
    edesc.double_threadsize = (out.reflection.flags & NM_AIR_REFL_DOUBLE_THREADSIZE) ? 1u : 0u;
    edesc.wave_size = out.reflection.subgroup_size ? out.reflection.subgroup_size : 64u;
    edesc.shared_size_bytes = out.reflection.shared_size_bytes;
    edesc.addr_delay_slots = NM_AIR_GEN8_MIN_ADDR_DELAY_SLOTS;
    edesc.dpacc_delay_slots = NM_AIR_GEN8_MIN_DPACC_DELAY_SLOTS;
    edesc.delay_alu_to_alu = NM_AIR_GEN8_ALU_TO_ALU_DELAY;
    edesc.delay_non_alu = NM_AIR_GEN8_NON_ALU_DELAY;
    edesc.delay_cat3_src2_read = NM_AIR_GEN8_CAT3_SRC2_READ;
    edesc.uses_gen8_efu = 1u;
    edesc.constlen_vec4s = out.reflection.constlen_vec4s;
    edesc.cube_coord_sanitized = 1u;
    edesc.ssbo_desc_dw4_to_15_zero = 1u;
    char errBuf[256]{};
    assert(nm_air_gen8_verify_shader_errata(&edesc, errBuf, sizeof(errBuf)) == 0);
    const size_t ir3Bytes = out.ir3_byte_count;
    nm_air_shader_free(&out);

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
    NmAirCompileRequest reqImp{};
    reqImp.bitcode_bytes = bcImp.data();
    reqImp.bitcode_size  = bcImp.size();
    reqImp.function_name = "imgblk_implicit";
    reqImp.flags         = NM_AIR_FLAG_BINDLESS;
    NmAirCompiledShader outImp{};
    assert(nm_air_compile(c, &reqImp, &outImp) == NM_AIR_ERR_UNSUPPORTED_INTRINSIC);
    nm_air_shader_free(&outImp);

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
    NmAirCompileRequest reqFrag{};
    reqFrag.bitcode_bytes = bcFrag.data();
    reqFrag.bitcode_size  = bcFrag.size();
    reqFrag.function_name = "imgblk_frag";
    reqFrag.flags         = NM_AIR_FLAG_BINDLESS;
    NmAirCompiledShader outFrag{};
    assert(nm_air_compile(c, &reqFrag, &outFrag) == NM_AIR_ERR_UNSUPPORTED_INTRINSIC);
    nm_air_shader_free(&outFrag);

    nm_air_compiler_destroy(c);
    std::printf("  [PASS] test_phase9_compute_imageblock_air_to_ir3 (ir3=%zu B, Gen8 errata OK, Contract-7 frag/implicit reject OK)\n",
                ir3Bytes);
}

struct CompiledProbe {
    NmAirStatus status = NM_AIR_ERR_INVALID_ARGUMENT;
    std::string nir;
    std::string disasm;
    std::vector<NmAirBinding> bindings;
};

CompiledProbe compile_ll_probe(NmAirCompiler *c, const std::string &ll, const char *fn, uint32_t extra_flags = 0u) {
    std::vector<uint8_t> bc;
    assert(assembleLlToBc(ll, bc));
    NmAirCompileRequest req{};
    req.bitcode_bytes = bc.data();
    req.bitcode_size  = bc.size();
    req.function_name = fn;
    req.flags         = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS |
                        NM_AIR_FLAG_CAPTURE_NIR | NM_AIR_FLAG_CAPTURE_DISASM | extra_flags;
    NmAirCompiledShader out{};
    CompiledProbe res;
    res.status = nm_air_compile(c, &req, &out);
    if (out.nir_utf8) res.nir.assign(out.nir_utf8, out.nir_bytes);
    if (out.disasm_utf8) res.disasm.assign(out.disasm_utf8, out.disasm_bytes);
    if (out.reflection.bindings && out.reflection.binding_count > 0u) {
        res.bindings.assign(out.reflection.bindings,
                            out.reflection.bindings + out.reflection.binding_count);
    }
    nm_air_shader_free(&out);
    return res;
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
    NmAirCompiler *c = nullptr;
    assert(nm_air_compiler_create(NM_AIR_CHIP_ADRENO_830, &c) == NM_AIR_OK);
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
    nm_air_compiler_destroy(c);
    assert(p.status == NM_AIR_OK);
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
    NmAirCompiler *c = nullptr;
    assert(nm_air_compiler_create(NM_AIR_CHIP_ADRENO_830, &c) == NM_AIR_OK);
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
    nm_air_compiler_destroy(c);
    assert(p.status == NM_AIR_OK);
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
    NmAirCompiler *c = nullptr;
    assert(nm_air_compiler_create(NM_AIR_CHIP_ADRENO_830, &c) == NM_AIR_OK);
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
    nm_air_compiler_destroy(c);
    assert(p.status == NM_AIR_OK);
    bool saw_ro_device = false;
    for (const auto &b : p.bindings) {
        if (b.metal_index == 0u) {
            assert(b.kind == NM_AIR_BIND_BUFFER_DEVICE);
            assert(b.kind != NM_AIR_BIND_BUFFER_CONSTANT);
            saw_ro_device = true;
        }
    }
    assert(saw_ro_device);
}

void check_ro_ssbo_ubo_promotion_opt_in_child() {
    NmAirCompiler *c = nullptr;
    assert(nm_air_compiler_create(NM_AIR_CHIP_ADRENO_830, &c) == NM_AIR_OK);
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
    nm_air_compiler_destroy(c);
    assert(p.status == NM_AIR_OK);
    bool saw_ubo = false;
    for (const auto &b : p.bindings) {
        if (b.metal_index == 0u && b.kind == NM_AIR_BIND_BUFFER_CONSTANT) saw_ubo = true;
    }
    assert(saw_ubo);
}

void check_fs_deriv_native_dsx_dsy() {
    NmAirCompiler *c = nullptr;
    assert(nm_air_compiler_create(NM_AIR_CHIP_ADRENO_830, &c) == NM_AIR_OK);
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
    nm_air_compiler_destroy(c);
    assert(p.status == NM_AIR_OK);
    assert(p.disasm.find("dsx") != std::string::npos);
    assert(p.disasm.find("dsy") != std::string::npos);
    assert(p.disasm.find("shfl.xor") == std::string::npos);
}

void check_fs_deriv_shfl_opt_in_child() {
    NmAirCompiler *c = nullptr;
    assert(nm_air_compiler_create(NM_AIR_CHIP_ADRENO_830, &c) == NM_AIR_OK);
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
    nm_air_compiler_destroy(c);
    assert(p.status == NM_AIR_OK);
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
    std::printf("Running Phase 2/9 Gen8 nm_air + Errata + Format-v3 Cache + imgBlk tests...\n");
    test_gen8_compiler_create();
    test_gen8_errata_guardrails();
    test_format_v3_atomic_disk_cache();
    test_phase9_compute_imageblock_air_to_ir3();
    test_v59_and_deriv_compiler_invariants(argv[0]);
    std::printf("ALL PHASE 2/9 NM_AIR GEN8 HOST TESTS PASSED!\n");
    return 0;
}
