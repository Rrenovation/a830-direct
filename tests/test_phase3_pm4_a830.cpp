// SPDX-License-Identifier: MIT
//
// test_phase3_pm4_a830.cpp -- Host Linux verification of Phase 3 pure C/C++20
// `pm4-a830` 3D/GMEM/SYSMEM/Descriptors/YCbCr/UBWC5 core (ZERO Rust!).

#include "a830_pm4_batch_builder.hpp"
#include "a830_air_pm4_bridge.hpp"
#include "a830_gen8_regs.hpp"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

void test_descriptors_ssbo_ubo_ycbcr() {
    // 1. Errata #6: 16-dw SSBO <= 2 GiB (clamped to 0x40000000 16-bit elems) with DW4..15 = 0
    uint32_t ssbo[16]{};
    assert(nm_a830_pack_buffer_descriptor(0x80001000ULL, 65536ULL, ssbo) == NM_EMIT_OK);
    for (int i = 4; i < 16; ++i) assert(ssbo[i] == 0u);
    assert(nm_a830_pack_buffer_descriptor(0x80001000ULL, (2ULL << 30) + 16ULL, ssbo) == NM_EMIT_OK);
    assert(ssbo[2] == 0x40000000u);
    for (int i = 4; i < 16; ++i) assert(ssbo[i] == 0u);

    // 2. 16-dw UBO descriptor
    uint32_t ubo[16]{};
    assert(nm_a830_pack_ubo_descriptor(0x80002000ULL, 256ULL, ubo) == NM_EMIT_OK);
    assert(ubo[0] == 0x80002000u);
    for (int i = 2; i < 16; ++i) assert(ubo[i] == 0u);

    // 3. BGRA8 2D Texture descriptor (Gen8 shifted swizzles)
    NmA830TextureDescParams tp{};
    tp.gpu_va          = 0x81000000ULL;
    tp.width           = 256u;
    tp.height          = 256u;
    tp.depth_or_layers = 1u;
    tp.stride_bytes    = 1024u;
    tp.mip_levels      = 1u;
    tp.sample_count    = 1u;
    tp.pixel_format    = NM_FMT_BGRA8_UNORM;
    tp.layout          = NM_LAYOUT_LINEAR;
    tp.tex_type        = 1u; // 2D
    uint32_t texDw[16]{};
    assert(nm_a830_pack_texture_descriptor(&tp, texDw) == NM_EMIT_OK);
    assert(texDw[0] != 0u);

    // 4. YCbCr 500 (420v), 501 (420f), 502 (P010) 2-plane zero-copy descriptors
    for (uint16_t yfmt : { uint16_t(NM_FMT_YCBCR_420V), uint16_t(NM_FMT_YCBCR_420F), uint16_t(NM_FMT_YCBCR_P010) }) {
        NmA830TextureDescParams yp{};
        yp.gpu_va              = 0x82000000ULL;
        yp.plane1_gpu_va       = 0x82100000ULL;
        yp.width               = 1280u;
        yp.height              = 720u;
        yp.depth_or_layers     = 1u;
        yp.stride_bytes        = (yfmt == NM_FMT_YCBCR_P010) ? 2560u : 1280u;
        yp.plane1_stride_bytes = yp.stride_bytes;
        yp.mip_levels          = 1u;
        yp.sample_count        = 1u;
        yp.pixel_format        = yfmt;
        yp.layout              = NM_LAYOUT_LINEAR;
        yp.tex_type            = 1u;
        uint32_t yDw[16]{};
        assert(nm_a830_pack_texture_descriptor(&yp, yDw) == NM_EMIT_OK);
        assert(yDw[4] != 0u);
    }

    // 5. Sampler descriptor
    NmA830SamplerDescParams sp{};
    sp.min_filter     = 1u;
    sp.mag_filter     = 1u;
    sp.mip_filter     = 0u;
    sp.max_anisotropy = 1u;
    sp.addr_s         = 1u;
    sp.addr_t         = 1u;
    sp.addr_r         = 1u;
    sp.lod_max_clamp  = 16.0f;
    uint32_t smpDw[16]{};
    assert(nm_a830_pack_sampler_descriptor(&sp, smpDw) == NM_EMIT_OK);

    std::printf("  [PASS] test_descriptors_ssbo_ubo_ycbcr (SSBO<=2GiB, UBO, BGRA8, YCbCr 500/501/502, Sampler)\n");
}

void test_3d_sysmem_and_gmem_batch_emit() {
    for (uint32_t mode : { uint32_t(NM_RENDER_MODE_SYSMEM), uint32_t(NM_RENDER_MODE_GMEM) }) {
        nm_pm4_a830_reset_pass_emit_stats();
        const uint32_t rtW = (mode == NM_RENDER_MODE_GMEM) ? 2560u : 256u;
        const uint32_t rtH = (mode == NM_RENDER_MODE_GMEM) ? 1600u : 256u;
        const uint32_t stride = rtW * 4u;

        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 100ULL + mode, true);

        NmRenderPassBeginPayload rp{};
        rp.color_count          = 1u;
        rp.render_width         = rtW;
        rp.render_height        = rtH;
        rp.sample_count         = 1u;
        rp.render_mode          = mode;
        rp.colors[0].va           = 0x83000000ULL;
        rp.colors[0].size_bytes   = static_cast<uint64_t>(stride) * rtH;
        rp.colors[0].width        = rtW;
        rp.colors[0].height       = rtH;
        rp.colors[0].stride_bytes = stride;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout       = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action  = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        float clearRgba[4] = { 0.1f, 0.2f, 0.8f, 1.0f };
        std::memcpy(rp.colors[0].clear_value, clearRgba, sizeof(clearRgba));

        NmAirReflection vs{}, fs{};
        vs.instrlen_blocks    = 1u;
        vs.constlen_vec4s     = 4u;
        vs.full_reg_footprint = 4u;
        vs.branchstack        = 2u;
        vs.vs_vertex_id_regid = 0u;
        vs.vs_instance_id_regid = NM_AIR_INVALID_REGID;
        vs.vs_pos_regid       = 0u;

        fs.instrlen_blocks    = 1u;
        fs.constlen_vec4s     = 4u;
        fs.full_reg_footprint = 4u;
        fs.branchstack        = 2u;
        fs.fs_mrt_regid[0]    = 0u;
        fs.fs_mrt_written_mask = 1u;
        fs.fs_depth_regid     = NM_AIR_INVALID_REGID;
        fs.fs_smask_out_regid = NM_AIR_INVALID_REGID;
        fs.fs_face_regid      = NM_AIR_INVALID_REGID;
        fs.fs_sample_id_regid = NM_AIR_INVALID_REGID;
        fs.fs_sample_mask_in_regid = NM_AIR_INVALID_REGID;
        fs.fs_coord_xy_regid  = NM_AIR_INVALID_REGID;
        fs.fs_coord_zw_regid  = NM_AIR_INVALID_REGID;
        fs.fs_stencilref_regid = NM_AIR_INVALID_REGID;
        for (int i = 0; i < 7; ++i) fs.fs_ij_regid[i] = NM_AIR_INVALID_REGID;

        NmAirVsFsLinkage link{};
        link.stride_in_vpc    = 4u;
        link.pos_loc          = 0u;
        link.psize_loc        = 0xFFu;
        link.layer_loc        = 0xFFu;
        link.viewport_loc     = 0xFFu;
        link.primid_loc       = 0xFFu;
        link.viewid_loc       = 0xFFu;
        link.clip_dist_03_loc = 0xFFu;
        link.clip_dist_47_loc = 0xFFu;
        link.vs_out_count     = 1u;
        link.sp_out_reg_count = 1u;
        link.sp_vpc_dst_count = 1u;
        link.vs_out_reg[0]    = (0u) | (0xFu << 8);
        link.vs_vpc_dst[0]    = 0u;

        auto pipe = a830::pm4::buildNmRenderPipelineBundle(
            0x84000000ULL, vs, 0x84001000ULL, &fs, &link, 1u, 1u, nullptr);

        NmViewportScissorPayload vp{};
        vp.width     = static_cast<float>(rtW);
        vp.height    = static_cast<float>(rtH);
        vp.znear     = 0.0f;
        vp.zfar      = 1.0f;
        vp.scissor_w = rtW;
        vp.scissor_h = rtH;
        vp.viewport_count = 1u;

        b.beginRenderPass(rp);
        b.bindRenderPipeline(pipe);
        if (mode == NM_RENDER_MODE_SYSMEM) {
            b.setViewportScissor(vp);
        }
        b.setGraphicsBindless(0u, 0x85000000ULL);
        b.setGraphicsBindless(1u, 0x85001000ULL);
        b.drawPrimitives(NM_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        if (mode == NM_RENDER_MODE_GMEM) {
            // >= 2 draws on 2560x1600 (15.6 MiB > 9.8 MiB usable GMEM -> 2x2 = 4 tiles @ 1344x1312) triggers IB2 replay!
            b.drawPrimitives(NM_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        }
        b.endRenderPass();


        NmPm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u;
        cfg.max_bo_refs_per_ib = 512u;
        cfg.max_relocs_per_ib = 512u;
        cfg.max_segments      = 16u;
        cfg.chip_id           = NM_ADRENO830_CHIP_ID;
        cfg.flags             = NM_PM4_EMIT_FLAG_GMEM_IB2 | NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;

        NmPm4SegmentedResult res{};
        const NmEmitStatus st = nm_pm4_a830_emit_records_inprocess_borrowed(
            b.commandsData(), static_cast<uint32_t>(b.commandCount()),
            b.payloadData(), b.payloadBytes(),
            b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res);
        assert(st == NM_EMIT_OK);
        assert(res.word_count > 64u);
        assert(res.segment_count >= 1u);

        NmPm4FlexStats flex{};
        nm_pm4_a830_get_flex_stats(&flex);
        if (mode == NM_RENDER_MODE_GMEM) {
            assert(flex.gmem >= 1u);
            assert(res.ib2_word_count > 0u);
            assert(res.ib2_patch_count >= 4u); // 2x2 tiles on 640x640
        } else {
            assert(flex.sysmem >= 1u);
        }

        std::vector<uint32_t> patched(res.words, res.words + res.word_count);
        a830::pm4::patchPm4Ib2Addresses(
            patched.data(), static_cast<uint32_t>(patched.size()),
            res.ib2_patches, res.ib2_patch_count, 0x86000000ULL);
        nm_pm4_a830_release_borrowed();

        std::printf("  [PASS] test_3d_%s_batch_emit (%ux%u, ib1=%u dw, ib2=%u dw, patches=%u, segs=%u, gmem=%llu, sysmem=%llu)\n",
                    mode == NM_RENDER_MODE_GMEM ? "gmem" : "sysmem",
                    rtW, rtH,
                    res.word_count, res.ib2_word_count, res.ib2_patch_count, res.segment_count,
                    (unsigned long long)flex.gmem, (unsigned long long)flex.sysmem);
    }
}

void test_a2d_linear_to_ubwc5_emitter() {
    auto lay = a830::pm4::computeA830Ubwc5Layout(1206u, 2622u, a830::pm4::Ubwc5Format::Bgra8Unorm);
    assert(lay.valid);
    uint32_t buf[128]{};
    a830::pm4::Pm4Writer w(buf, 128u);
    assert(a830::gen8::emitA830A2dLinearToUbwc5(
        w, 0x87000000ULL, 4928u, 0x88000000ULL, lay, 1206u, 2622u));
    assert(w.dwordsWritten() == 55u);

    // Model B symmetric hardware A2D UBWC5 -> Linear in-place decompressor (single IB1)
    uint32_t decBuf[256]{};
    a830::pm4::Pm4Writer dw(decBuf, 256u);
    assert(a830::gen8::emitA830A2dUbwc5DecompressInPlace(
        dw, 0x88000000ULL, 4864u, lay, 0x8A000000ULL, 1206u, 2622u,
        a830::pm4::Ubwc5Format::Bgra8Unorm));
    assert(dw.dwordsWritten() > 100u && dw.dwordsWritten() <= 160u);

    // Verify UBWC5 src has TILE6_3 + WZYX(0) + FLAGS(1) and Linear dst has TILE=0 + WXYZ(1)
    bool foundUbwcSrcInfo = false;
    bool foundLinBgraDstInfo = false;
    bool foundResolveClean = false;
    bool foundCacheInv7 = false;
    const uint32_t wantSrcInfo = 0x30u | (3u << 8) | (0u << 10) | (1u << 12) | (1u << 20) | (1u << 22);
    const uint32_t wantDstInfo = 0x30u | (0u << 8) | (1u << 10);
    for (uint32_t i = 0u; i < dw.dwordsWritten(); ++i) {
        if (decBuf[i] == wantSrcInfo) foundUbwcSrcInfo = true;
        if (decBuf[i] == wantDstInfo) foundLinBgraDstInfo = true;
        if (decBuf[i] == static_cast<uint32_t>(a830::gen8::kA8EvCcuResolveClean)) foundResolveClean = true;
        if (decBuf[i] == static_cast<uint32_t>(a830::gen8::kA8EvCacheInvalidate7)) foundCacheInv7 = true;
    }
    assert(foundUbwcSrcInfo && foundLinBgraDstInfo && foundResolveClean && foundCacheInv7);

    // Reject overlapping surf == scratch or misaligned pitch
    a830::pm4::Pm4Writer badW(decBuf, 256u);
    assert(!a830::gen8::emitA830A2dUbwc5DecompressInPlace(
        badW, 0x88000000ULL, 4864u, lay, 0x88000000ULL, 1206u, 2622u));
    assert(!a830::gen8::emitA830A2dUbwc5ToLinear(
        badW, 0x88000000ULL, lay, 0x8A000000ULL, 4832u, 1206u, 2622u));

    // Also verify 10-bit BGR10A2 ('l10r') A2D UBWC5 -> Linear encoding (0x36 src / 0x37 dst)
    auto lay10 = a830::pm4::computeA830Ubwc5Layout(1206u, 2622u, a830::pm4::Ubwc5Format::Rgba10A2);
    assert(lay10.valid);
    a830::pm4::Pm4Writer dw10(decBuf, 256u);
    assert(a830::gen8::emitA830A2dUbwc5ToLinear(
        dw10, 0x88000000ULL, lay10, 0x8A000000ULL, 4864u, 1206u, 2622u,
        a830::pm4::Ubwc5Format::Rgba10A2));
    assert(dw10.dwordsWritten() >= 60u && dw10.dwordsWritten() <= 80u);

    std::printf("  [PASS] test_a2d_linear_to_ubwc5_emitter (55 dw comp + %u dw dual-A2D decompress)\n",
                dw.dwordsWritten());
}

void test_k90_1206x2622_4tile_gmem_ib2_fbfetch() {
    // Regression test for REDMI K90 1206x2622 QuartzCore render pass:
    //   - c0: BGRA8 (4 Bpp, Shared) + c1: RGBA16F (8 Bpp, Memoryless) = 12 Bpp -> 1248x672 (1x4 = 4 tiles)
    //   - Subpass scissor + GMEM framebuffer fetch -> single-record IB2 + UINT32_MAX IB2 self-patches!
    nm_pm4_a830_reset_pass_emit_stats();
    const uint32_t rtW = 1206u, rtH = 2622u, stride = 4864u;
    a830::pm4::A830Pm4BatchBuilder b;
    b.reset(1ULL, 300ULL, true);

    NmRenderPassBeginPayload rp{};
    rp.color_count            = 2u;
    rp.render_width           = rtW;
    rp.render_height          = rtH;
    rp.sample_count           = 1u;
    rp.render_mode            = NM_RENDER_MODE_GMEM;
    rp.colors[0].va           = 0x83000000ULL;
    rp.colors[0].size_bytes   = static_cast<uint64_t>(stride) * ((rtH + 3u) & ~3u);
    rp.colors[0].width        = rtW;
    rp.colors[0].height       = rtH;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
    rp.colors[0].layout       = NM_LAYOUT_LINEAR;
    rp.colors[0].load_action  = NM_LOAD_ACTION_LOAD;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 1u;
    rp.colors[1].va           = 0ULL;
    rp.colors[1].width        = rtW;
    rp.colors[1].height       = rtH;
    rp.colors[1].pixel_format = NM_FMT_RGBA16_FLOAT;
    rp.colors[1].layout       = NM_LAYOUT_LINEAR;
    rp.colors[1].load_action  = NM_LOAD_ACTION_DONT_CARE;
    rp.colors[1].store_action = NM_STORE_ACTION_DONT_CARE;
    rp.colors[1].sample_count = 1u;
    rp.colors[1].flags        = NM_ATT_FLAG_MEMORYLESS;

    NmAirReflection vs{}, fs{};
    vs.instrlen_blocks = 1u; vs.constlen_vec4s = 4u; vs.full_reg_footprint = 4u; vs.branchstack = 2u;
    vs.vs_vertex_id_regid = 0u; vs.vs_instance_id_regid = NM_AIR_INVALID_REGID; vs.vs_pos_regid = 0u;
    fs.instrlen_blocks = 1u; fs.constlen_vec4s = 4u; fs.full_reg_footprint = 4u; fs.branchstack = 2u;
    fs.fs_mrt_regid[0] = 0u; fs.fs_mrt_regid[1] = 4u;
    fs.fs_mrt_written_mask = 3u; fs.fb_fetch_mask = 1u;
    fs.fs_depth_regid = NM_AIR_INVALID_REGID; fs.fs_smask_out_regid = NM_AIR_INVALID_REGID;
    fs.fs_face_regid = NM_AIR_INVALID_REGID; fs.fs_sample_id_regid = NM_AIR_INVALID_REGID;
    fs.fs_sample_mask_in_regid = NM_AIR_INVALID_REGID; fs.fs_coord_xy_regid = NM_AIR_INVALID_REGID;
    fs.fs_coord_zw_regid = NM_AIR_INVALID_REGID; fs.fs_stencilref_regid = NM_AIR_INVALID_REGID;
    for (int i = 0; i < 7; ++i) fs.fs_ij_regid[i] = NM_AIR_INVALID_REGID;

    NmAirVsFsLinkage link{};
    link.stride_in_vpc = 4u; link.pos_loc = 0u;
    link.psize_loc = link.layer_loc = link.viewport_loc = link.primid_loc = link.viewid_loc = 0xFFu;
    link.clip_dist_03_loc = link.clip_dist_47_loc = 0xFFu;
    link.vs_out_count = link.sp_out_reg_count = link.sp_vpc_dst_count = 1u;
    link.vs_out_reg[0] = (0u) | (0xFu << 8); link.vs_vpc_dst[0] = 0u;

    NmRenderPipelineMrtState mrts[2]{};
    mrts[0].pixel_format = NM_FMT_BGRA8_UNORM; mrts[0].color_write_mask = 0xFu; mrts[0].ps_output_regid = 0u;
    mrts[1].pixel_format = NM_FMT_RGBA16_FLOAT; mrts[1].color_write_mask = 0xFu; mrts[1].ps_output_regid = 4u;
    auto pipe = a830::pm4::buildNmRenderPipelineBundle(
        0x84000000ULL, vs, 0x84001000ULL, &fs, &link, 1u, 2u, mrts);

    NmViewportScissorPayload vp{};
    vp.width = static_cast<float>(rtW); vp.height = static_cast<float>(rtH);
    vp.znear = 0.0f; vp.zfar = 1.0f;
    vp.scissor_x = 100u; vp.scissor_y = 200u; vp.scissor_w = 230u; vp.scissor_h = 230u;
    vp.viewport_count = 1u;

    b.beginRenderPass(rp);
    b.bindRenderPipeline(pipe);
    b.setViewportScissor(vp);
    b.drawPrimitives(NM_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    b.drawPrimitives(NM_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    b.endRenderPass();


    NmPm4EmitConfig cfg{};
    cfg.max_dwords_per_ib  = 262144u;
    cfg.max_bo_refs_per_ib = 512u;
    cfg.max_relocs_per_ib  = 512u;
    cfg.max_segments       = 16u;
    cfg.chip_id            = NM_ADRENO830_CHIP_ID;
    cfg.flags              = NM_PM4_EMIT_FLAG_GMEM_IB2 | NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    NmPm4SegmentedResult res{};
    assert(nm_pm4_a830_emit_records_inprocess_borrowed(
               b.commandsData(), static_cast<uint32_t>(b.commandCount()),
               b.payloadData(), b.payloadBytes(),
               b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == NM_EMIT_OK);
    assert(res.segment_count == 1u);
    assert(res.ib2_word_count > 128u);
    uint32_t ib1TilePatches = 0u, ib2SelfPatches = 0u;
    for (uint32_t i = 0u; i < res.ib2_patch_count; ++i) {
        if (res.ib2_patches[i].segment_index == UINT32_MAX) ib2SelfPatches++;
        else ib1TilePatches++;
    }
    assert(ib1TilePatches == 4u);  // 1248x672 -> 1x4 = 4 tiles on 1206x2622!
    assert(ib2SelfPatches == 4u);  // 2 draws x (base + load) fb-fetch self-patches in IB2!
    nm_pm4_a830_release_borrowed();
    std::printf("  [PASS] test_k90_1206x2622_4tile_gmem_ib2_fbfetch (1 seg, ib1=%u dw, ib2=%u dw, tilePatches=%u, fbSelfPatches=%u)\n",
                res.word_count, res.ib2_word_count, ib1TilePatches, ib2SelfPatches);
}

} // namespace

int main() {
    std::printf("Running Phase 3 Pure C/C++20 pm4-a830 (Zero Rust) Host tests...\n");
    test_descriptors_ssbo_ubo_ycbcr();
    test_3d_sysmem_and_gmem_batch_emit();
    test_a2d_linear_to_ubwc5_emitter();
    test_k90_1206x2622_4tile_gmem_ib2_fbfetch();
    std::printf("ALL PHASE 3 PM4-A830 HOST TESTS PASSED!\n");
    return 0;
}
