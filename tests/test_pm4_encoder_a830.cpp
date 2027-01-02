// SPDX-License-Identifier: MIT
//
// test_phase3_pm4_a830.cpp -- Host Linux verification of Phase 3 pure C/C++20
// `pm4-a830` 3D/GMEM/SYSMEM/Descriptors/YCbCr/UBWC5 core (ZERO Rust!).

#include "a830_pm4_batch_builder.hpp"
#include "a830_pm4/a830_typed_batch.hpp"
#include "a830_air_pm4_bridge.hpp"
#include "a830_gen8_regs.hpp"
#include "a830_pm4/a830_hw_regs.h"
#include "a830_pm4/a830_pm4_encoder.h"
#include "a830_pm4/pm4_a830_regs_ext.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

void test_descriptors_ssbo_ubo_ycbcr() {
    // 1. Errata #6: 16-dw SSBO <= 2 GiB (clamped to 0x40000000 16-bit elems) with DW4..15 = 0
    uint32_t ssbo[16]{};
    assert(a830_pack_buffer_descriptor(0x80001000ULL, 65536ULL, ssbo) == A830_EMIT_OK);
    for (int i = 4; i < 16; ++i) assert(ssbo[i] == 0u);
    assert(a830_pack_buffer_descriptor(0x80001000ULL, (2ULL << 30) + 16ULL, ssbo) == A830_EMIT_OK);
    assert(ssbo[2] == 0x40000000u);
    for (int i = 4; i < 16; ++i) assert(ssbo[i] == 0u);

    // 2. 16-dw UBO descriptor
    uint32_t ubo[16]{};
    assert(a830_pack_ubo_descriptor(0x80002000ULL, 256ULL, ubo) == A830_EMIT_OK);
    assert(ubo[0] == 0x80002000u);
    for (int i = 2; i < 16; ++i) assert(ubo[i] == 0u);

    // 3. BGRA8 2D Texture descriptor (Gen8 shifted swizzles)
    A830TextureDescParams tp{};
    tp.gpu_va          = 0x81000000ULL;
    tp.width           = 256u;
    tp.height          = 256u;
    tp.depth_or_layers = 1u;
    tp.stride_bytes    = 1024u;
    tp.mip_levels      = 1u;
    tp.sample_count    = 1u;
    tp.pixel_format    = A830_CB_FMT_BGRA8_UNORM;
    tp.layout          = A830_LAYOUT_LINEAR;
    tp.tex_type        = 1u; // 2D
    uint32_t texDw[16]{};
    assert(a830_pack_texture_descriptor(&tp, texDw) == A830_EMIT_OK);
    assert(texDw[0] != 0u);

    // 4. YCbCr 500 (420v), 501 (420f), 502 (P010) 2-plane zero-copy descriptors
    for (uint16_t yfmt : { uint16_t(A830_CB_FMT_YCBCR_420V), uint16_t(A830_CB_FMT_YCBCR_420F), uint16_t(A830_CB_FMT_YCBCR_P010) }) {
        A830TextureDescParams yp{};
        yp.gpu_va              = 0x82000000ULL;
        yp.plane1_gpu_va       = 0x82100000ULL;
        yp.width               = 1280u;
        yp.height              = 720u;
        yp.depth_or_layers     = 1u;
        yp.stride_bytes        = (yfmt == A830_CB_FMT_YCBCR_P010) ? 2560u : 1280u;
        yp.plane1_stride_bytes = yp.stride_bytes;
        yp.mip_levels          = 1u;
        yp.sample_count        = 1u;
        yp.pixel_format        = yfmt;
        yp.layout              = A830_LAYOUT_LINEAR;
        yp.tex_type            = 1u;
        uint32_t yDw[16]{};
        assert(a830_pack_texture_descriptor(&yp, yDw) == A830_EMIT_OK);
        assert(yDw[4] != 0u);
    }

    // 5. Sampler descriptor
    A830SamplerDescParams sp{};
    sp.min_filter     = 1u;
    sp.mag_filter     = 1u;
    sp.mip_filter     = 0u;
    sp.max_anisotropy = 1u;
    sp.addr_s         = 1u;
    sp.addr_t         = 1u;
    sp.addr_r         = 1u;
    sp.lod_max_clamp  = 16.0f;
    uint32_t smpDw[16]{};
    assert(a830_pack_sampler_descriptor(&sp, smpDw) == A830_EMIT_OK);

    std::printf("  [PASS] test_descriptors_ssbo_ubo_ycbcr (SSBO<=2GiB, UBO, BGRA8, YCbCr 500/501/502, Sampler)\n");
}

void test_sampler_cubic_and_filter_matrix() {
    auto hw_expected = [](uint32_t f, bool use_aniso) -> uint32_t {
        if (f == A830_DESC_FILTER_NEAREST) return 0u; // A830_TEX_NEAREST
        if (f == A830_DESC_FILTER_LINEAR)  return use_aniso ? 2u : 1u; // ANISO / LINEAR
        return 3u; // A830_TEX_CUBIC (never overridden by aniso)
    };

    // 1. Full 3x3 min/mag matrix with aniso=1 and aniso=8
    for (uint32_t aniso : { 1u, 8u }) {
        const bool use_aniso = (aniso > 1u);
        for (uint32_t minf = 0u; minf <= 2u; ++minf) {
            for (uint32_t magf = 0u; magf <= 2u; ++magf) {
                A830SamplerDescParams sp{};
                sp.min_filter     = minf;
                sp.mag_filter     = magf;
                sp.mip_filter     = A830_MIP_LINEAR;
                sp.max_anisotropy = aniso;
                sp.addr_s         = A830_DESC_ADDR_REPEAT;
                sp.addr_t         = A830_DESC_ADDR_MIRROR_REPEAT;
                sp.addr_r         = A830_DESC_ADDR_CLAMP_TO_EDGE;
                uint32_t dw[16]{};
                assert(a830_pack_sampler_descriptor(&sp, dw) == A830_EMIT_OK);
                const uint32_t exp_mag = hw_expected(magf, use_aniso);
                const uint32_t exp_min = hw_expected(minf, use_aniso);
                const uint32_t exp_aniso = (exp_mag == 2u || exp_min == 2u) ? 3u : 0u; // ANISO_8=3, ANISO_1=0
                assert((dw[0] & 0x3u) == 1u);                     // mip_linear=1, mip_dis=0
                assert(((dw[0] >> 2) & 0x3u) == exp_mag);
                assert(((dw[0] >> 4) & 0x3u) == exp_min);
                assert(((dw[0] >> 6) & 0x7u) == 0u);              // REPEAT=0
                assert(((dw[0] >> 9) & 0x7u) == 2u);              // MIRROR_REPEAT=2
                assert(((dw[0] >> 12) & 0x7u) == 1u);             // CLAMP_TO_EDGE=1
                assert(((dw[0] >> 29) & 0x7u) == exp_aniso);
            }
        }
    }

    // 2. Fail-Fast on unknown filter values (> 2)
    for (uint32_t bad : { 3u, 99u, 0xFFFFFFFFu }) {
        A830SamplerDescParams sp{};
        uint32_t dw[16]{};
        sp.min_filter = bad;
        sp.mag_filter = A830_DESC_FILTER_LINEAR;
        assert(a830_pack_sampler_descriptor(&sp, dw) == A830_EMIT_ERR_INVALID_ARGUMENT);
        sp.min_filter = A830_DESC_FILTER_CUBIC;
        sp.mag_filter = bad;
        assert(a830_pack_sampler_descriptor(&sp, dw) == A830_EMIT_ERR_INVALID_ARGUMENT);
    }

    // 3. Exact K90 wallpaper inline sampler 178: min=mag=CUBIC(2), mip=NONE(0), wrap=CLAMP_TO_EDGE -> DW0 == 0x127e
    A830SamplerDescParams wp{};
    wp.min_filter     = A830_DESC_FILTER_CUBIC;
    wp.mag_filter     = A830_DESC_FILTER_CUBIC;
    wp.mip_filter     = A830_MIP_NONE;
    wp.max_anisotropy = 1u;
    wp.addr_s         = A830_DESC_ADDR_CLAMP_TO_EDGE;
    wp.addr_t         = A830_DESC_ADDR_CLAMP_TO_EDGE;
    wp.addr_r         = A830_DESC_ADDR_CLAMP_TO_EDGE;
    uint32_t wpDw[16]{};
    assert(a830_pack_sampler_descriptor(&wp, wpDw) == A830_EMIT_OK);
    assert(wpDw[0] == 0x127eu);
    assert(((wpDw[0] >> 2) & 0x3u) == 3u); // XY_MAG = A830_TEX_CUBIC
    assert(((wpDw[0] >> 4) & 0x3u) == 3u); // XY_MIN = A830_TEX_CUBIC

    // Also confirm aniso > 1 does NOT alter wallpaper cubic sampler DW0
    wp.max_anisotropy = 16u;
    assert(a830_pack_sampler_descriptor(&wp, wpDw) == A830_EMIT_OK);
    assert(wpDw[0] == 0x127eu);

    std::printf("  [PASS] test_sampler_cubic_and_filter_matrix (3x3 matrix, aniso isolation, bad Fail-Fast, inline178=0x127e)\n");
}

void test_3d_sysmem_and_gmem_batch_emit() {
    for (uint32_t mode : { uint32_t(A830_RENDER_MODE_SYSMEM), uint32_t(A830_RENDER_MODE_GMEM) }) {
        a830_pm4_reset_pass_emit_stats();
        const uint32_t rtW = (mode == A830_RENDER_MODE_GMEM) ? 2560u : 256u;
        const uint32_t rtH = (mode == A830_RENDER_MODE_GMEM) ? 1600u : 256u;
        const uint32_t stride = rtW * 4u;

        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 100ULL + mode, true);

        A830RenderPassBeginPayload rp{};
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
        rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
        rp.colors[0].layout       = A830_LAYOUT_LINEAR;
        rp.colors[0].load_action  = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        float clearRgba[4] = { 0.1f, 0.2f, 0.8f, 1.0f };
        std::memcpy(rp.colors[0].clear_value, clearRgba, sizeof(clearRgba));

        A830AirReflection vs{}, fs{};
        vs.instrlen_blocks    = 1u;
        vs.constlen_vec4s     = 4u;
        vs.full_reg_footprint = 4u;
        vs.branchstack        = 2u;
        vs.vs_vertex_id_regid = 0u;
        vs.vs_instance_id_regid = A830_AIR_INVALID_REGID;
        vs.vs_pos_regid       = 0u;

        fs.instrlen_blocks    = 1u;
        fs.constlen_vec4s     = 4u;
        fs.full_reg_footprint = 4u;
        fs.branchstack        = 2u;
        fs.fs_mrt_regid[0]    = 0u;
        fs.fs_mrt_written_mask = 1u;
        fs.fs_depth_regid     = A830_AIR_INVALID_REGID;
        fs.fs_smask_out_regid = A830_AIR_INVALID_REGID;
        fs.fs_face_regid      = A830_AIR_INVALID_REGID;
        fs.fs_sample_id_regid = A830_AIR_INVALID_REGID;
        fs.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID;
        fs.fs_coord_xy_regid  = A830_AIR_INVALID_REGID;
        fs.fs_coord_zw_regid  = A830_AIR_INVALID_REGID;
        fs.fs_stencilref_regid = A830_AIR_INVALID_REGID;
        for (int i = 0; i < 7; ++i) fs.fs_ij_regid[i] = A830_AIR_INVALID_REGID;

        A830AirVsFsLinkage link{};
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

        A830ViewportScissorPayload vp{};
        vp.width     = static_cast<float>(rtW);
        vp.height    = static_cast<float>(rtH);
        vp.znear     = 0.0f;
        vp.zfar      = 1.0f;
        vp.scissor_w = rtW;
        vp.scissor_h = rtH;
        vp.viewport_count = 1u;

        b.beginRenderPass(rp);
        b.bindRenderPipeline(pipe);
        if (mode == A830_RENDER_MODE_SYSMEM) {
            b.setViewportScissor(vp);
        }
        b.setGraphicsBindless(0u, 0x85000000ULL);
        b.setGraphicsBindless(1u, 0x85001000ULL);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        if (mode == A830_RENDER_MODE_GMEM) {
            // >= 2 draws on 2560x1600 (15.6 MiB > 9.8 MiB usable GMEM -> 2x2 = 4 tiles @ 1344x1312) triggers IB2 replay!
            b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        }
        b.endRenderPass();


        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u;
        cfg.max_bo_refs_per_ib = 512u;
        cfg.max_relocs_per_ib = 512u;
        cfg.max_segments      = 16u;
        cfg.chip_id           = A830_ADRENO830_CHIP_ID;
        cfg.flags             = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

        A830Pm4SegmentedResult res{};
        const A830EmitStatus st = a830_pm4_emit_records_inprocess_borrowed(
            b.commandsData(), static_cast<uint32_t>(b.commandCount()),
            b.payloadData(), b.payloadBytes(),
            b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res);
        assert(st == A830_EMIT_OK);
        assert(res.word_count > 64u);
        assert(res.segment_count >= 1u);

        A830Pm4FlexStats flex{};
        a830_pm4_get_flex_stats(&flex);
        if (mode == A830_RENDER_MODE_GMEM) {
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
        a830_pm4_release_borrowed();

        std::printf("  [PASS] test_3d_%s_batch_emit (%ux%u, ib1=%u dw, ib2=%u dw, patches=%u, segs=%u, gmem=%llu, sysmem=%llu)\n",
                    mode == A830_RENDER_MODE_GMEM ? "gmem" : "sysmem",
                    rtW, rtH,
                    res.word_count, res.ib2_word_count, res.ib2_patch_count, res.segment_count,
                    (unsigned long long)flex.gmem, (unsigned long long)flex.sysmem);
    }
}

void test_gfx_bindless_uche_dirty_clean() {
    auto count_ev_cache_clean = [](const uint32_t *words, uint32_t count) -> uint32_t {
        uint32_t hits = 0u;
        uint32_t i = 0u;
        while (i < count) {
            const uint32_t hdr = words[i];
            if ((hdr >> 28) == 7u) {
                const uint32_t op = (hdr >> 16) & 0x7Fu;
                const uint32_t body = hdr & 0x7FFFu;
                if (op == A830_CP_EVENT_WRITE7 && body >= 1u && i + 1u < count) {
                    if ((words[i + 1u] & 0xFFu) == A830_EV_CACHE_CLEAN) ++hits;
                }
                i += 1u + body;
            } else if ((hdr >> 28) == 4u) {
                i += 1u + (hdr & 0x7Fu);
            } else {
                ++i;
            }
        }
        return hits;
    };

    auto run_case = [&](bool uche_write, bool rebind_clear, bool with_barrier) -> uint32_t {
        constexpr uint32_t rtW = 256u;
        constexpr uint32_t rtH = 256u;
        constexpr uint32_t stride = rtW * 4u;

        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 200ULL + (uche_write ? 1ULL : 0ULL) + (rebind_clear ? 2ULL : 0ULL) + (with_barrier ? 4ULL : 0ULL), true);

        A830RenderPassBeginPayload rp{};
        rp.color_count            = 1u;
        rp.render_width           = rtW;
        rp.render_height          = rtH;
        rp.sample_count           = 1u;
        rp.render_mode            = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va           = 0x83000000ULL;
        rp.colors[0].size_bytes   = static_cast<uint64_t>(stride) * rtH;
        rp.colors[0].width        = rtW;
        rp.colors[0].height       = rtH;
        rp.colors[0].stride_bytes = stride;
        rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
        rp.colors[0].layout       = A830_LAYOUT_LINEAR;
        rp.colors[0].load_action  = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;

        A830AirReflection vs{}, fs{};
        vs.instrlen_blocks      = 1u;
        vs.constlen_vec4s       = 4u;
        vs.full_reg_footprint   = 4u;
        vs.branchstack          = 2u;
        vs.vs_vertex_id_regid   = 0u;
        vs.vs_instance_id_regid = A830_AIR_INVALID_REGID;
        vs.vs_pos_regid         = 0u;

        fs.instrlen_blocks         = 1u;
        fs.constlen_vec4s          = 4u;
        fs.full_reg_footprint      = 4u;
        fs.branchstack             = 2u;
        fs.fs_mrt_regid[0]         = 0u;
        fs.fs_mrt_written_mask     = 1u;
        fs.fs_depth_regid          = A830_AIR_INVALID_REGID;
        fs.fs_smask_out_regid      = A830_AIR_INVALID_REGID;
        fs.fs_face_regid           = A830_AIR_INVALID_REGID;
        fs.fs_sample_id_regid      = A830_AIR_INVALID_REGID;
        fs.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID;
        fs.fs_coord_xy_regid       = A830_AIR_INVALID_REGID;
        fs.fs_coord_zw_regid       = A830_AIR_INVALID_REGID;
        fs.fs_stencilref_regid     = A830_AIR_INVALID_REGID;
        for (int i = 0; i < 7; ++i) fs.fs_ij_regid[i] = A830_AIR_INVALID_REGID;

        A830AirVsFsLinkage link{};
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

        A830ViewportScissorPayload vp{};
        vp.width          = static_cast<float>(rtW);
        vp.height         = static_cast<float>(rtH);
        vp.znear          = 0.0f;
        vp.zfar           = 1.0f;
        vp.scissor_w      = rtW;
        vp.scissor_h      = rtH;
        vp.viewport_count = 1u;

        b.beginRenderPass(rp);
        b.bindRenderPipeline(pipe);
        b.setViewportScissor(vp);
        b.setGraphicsBindless(0u, 0x85000000ULL, uche_write);
        if (rebind_clear) {
            b.setGraphicsBindless(0u, 0x85000000ULL, false);
        }
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.endRenderPass();

        std::vector<A830CommandRecord> cmds(b.commandsData(), b.commandsData() + b.commandCount());
        if (with_barrier) {
            A830CommandRecord bar{};
            bar.opcode         = A830_CMD_BARRIER;
            bar.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT |
                                 A830_CMD_FLAG_REQUIRES_CACHE_FLUSH |
                                 A830_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
            bar.pass_id        = 0u; // top-level post-pass RB->TPL1 barrier
            bar.inline_args[0] = A830_CB_STAGE_COLOR_OUTPUT;
            bar.inline_args[1] = A830_CB_STAGE_FRAGMENT;
            bar.inline_args[2] = 0u;
            cmds.push_back(bar);
        }

        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib  = 65536u;
        cfg.max_bo_refs_per_ib = 512u;
        cfg.max_relocs_per_ib  = 512u;
        cfg.max_segments       = 16u;
        cfg.chip_id            = A830_ADRENO830_CHIP_ID;
        cfg.flags              = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

        A830Pm4SegmentedResult res{};
        assert(a830_pm4_emit_records_inprocess_borrowed(
                   cmds.data(), static_cast<uint32_t>(cmds.size()),
                   b.payloadData(), b.payloadBytes(),
                   b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);
        const uint32_t cleans = count_ev_cache_clean(res.words, res.word_count);
        a830_pm4_release_borrowed();
        return cleans;
    };

    // Segment preamble emits a baseline EV_CACHE_CLEAN; compare deltas cleanly.
    const uint32_t plain_end     = run_case(false, false, false);
    const uint32_t plain_barrier = run_case(false, false, true);
    const uint32_t uche_end      = run_case(true,  false, false);
    const uint32_t uche_barrier  = run_case(true,  false, true);
    const uint32_t rebind_clear  = run_case(true,  true,  false);
    assert(plain_barrier == plain_end);       // plain GFX draw + RB->TPL1 barrier: +0 EV_CACHE_CLEAN
    assert(uche_end      == plain_end + 1u);  // UCHE-write GFX draw: segment end emits +1 EV_CACHE_CLEAN
    assert(uche_barrier  == plain_end + 1u);  // UCHE-write GFX draw + RB->TPL1 barrier: +1 total (no dup)
    assert(rebind_clear  == plain_end);       // rebind same slot with false clears dirty bit
    std::printf("  [PASS] test_gfx_bindless_uche_dirty_clean (base=%u, plainBar=%u, ucheEnd=%u, ucheBar=%u, rebindClear=%u)\n",
                plain_end, plain_barrier, uche_end, uche_barrier, rebind_clear);
}

void test_const_tail_zero_and_pkt4_range_guard() {
    uint32_t words[256];
    std::memset(words, 0xA5, sizeof(words));
    a830_pm4_stream_t st{};
    assert(a830_pm4_init(&st, words, 256u, nullptr, 0x80000000ULL) == A830_OK);

    // 1. O(1) KMD CP_PROTECT interval overlap checks (single-reg + cross-boundary multi-reg)
    uint32_t dummy[4] = { 1u, 2u, 3u, 4u };
    assert(a830_pm4_emit_pkt4(&st, 0x08FFu, dummy, 1u) == A830_ERR_UNSUPPORTED);
    assert(a830_pm4_emit_pkt4(&st, 0x0DFFu, dummy, 2u) == A830_ERR_UNSUPPORTED); // crosses 0x0E00
    assert(a830_pm4_emit_pkt4(&st, 0x8DFEu, dummy, 4u) == A830_ERR_UNSUPPORTED); // crosses 0x8E00
    assert(a830_pm4_emit_reg(&st, 0x08FFu, 0x1234u) == A830_ERR_UNSUPPORTED);

    assert(a830_pm4_emit_reg(&st, 0x0900u, 0xCAFEu) == A830_OK);
    assert(words[1] == 0xCAFEu);
    assert(a830_pm4_emit_pkt4(&st, 0x0DFEu, dummy, 2u) == A830_OK); // ends at 0x0DFF
    assert(a830_pm4_emit_pkt4(&st, 0x8DFEu, dummy, 2u) == A830_OK); // ends at 0x8DFF
    assert(a830_pm4_emit_reg(&st, 0x8F00u, 0xBEEFu) == A830_OK);

    // Also verify a830_pm4_validate rejects cross-boundary type-4 packets
    for (auto bad : { std::pair<uint32_t, uint32_t>{0x0DFFu, 2u}, {0x8DFEu, 4u} }) {
        uint32_t hdr = 0u;
        assert(a830_pm4_type4_header(bad.first, bad.second, &hdr));
        uint32_t badPkt[5] = { hdr, 0u, 0u, 0u, 0u };
        assert(a830_pm4_validate(badPkt, 1u + bad.second, nullptr) == A830_ERR_UNSUPPORTED);
    }

    // 2. emit_const_load_direct_bytes direct stream write with non-4-dword-aligned imm_words=5
    uint32_t imm5[5] = { 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u, 0x55555555u };
    a830_ir3_shader_t cs{};
    cs.stage           = A830_STAGE_COMPUTE;
    cs.instrlen        = 1u;
    cs.constlen_vec4   = 8u;
    cs.max_full_reg    = 4;
    cs.max_half_reg    = -1;
    cs.branchstack     = 2u;
    cs.subgroup_size   = 64u;
    cs.merged_regs     = true;
    cs.imm_offset_vec4 = 4u;
    cs.imm_values      = imm5;
    cs.imm_words       = 5u;
    cs.workgroup_size[0] = 64u;
    cs.workgroup_size[1] = 1u;
    cs.workgroup_size[2] = 1u;

    a830_compute_dispatch_desc_t disp{};
    disp.cs                = &cs;
    disp.cs_iova           = 0x81000000ULL;
    disp.threadgroups[0]   = 1u;
    disp.threadgroups[1]   = 1u;
    disp.threadgroups[2]   = 1u;
    disp.threads_per_tg[0] = 64u;
    disp.threads_per_tg[1] = 1u;
    disp.threads_per_tg[2] = 1u;

    std::memset(words, 0xA5, sizeof(words));
    assert(a830_pm4_init(&st, words, 256u, nullptr, 0x80000000ULL) == A830_OK);
    assert(a830_pm4_emit_compute_dispatch(&st, &disp) == A830_OK);

    bool foundImm = false;
    uint32_t i = 0u;
    while (i < st.word_count) {
        const uint32_t hdr = words[i];
        if ((hdr >> 28) == 7u) {
            const uint32_t op = (hdr >> 16) & 0x7Fu;
            const uint32_t body = hdr & 0x7FFFu;
            if (op == A830_CP_LOAD_STATE6 && body == 3u + 8u && i + 1u + body <= st.word_count) {
                const uint32_t ls0 = words[i + 1u];
                const uint32_t dst_off = ls0 & 0x3FFFu;
                const uint32_t num_unit = (ls0 >> 22) & 0x3FFu;
                if (dst_off == 4u && num_unit == 2u) {
                    const uint32_t *p = &words[i + 4u];
                    for (uint32_t k = 0u; k < 5u; ++k) assert(p[k] == imm5[k]);
                    for (uint32_t k = 5u; k < 8u; ++k) assert(p[k] == 0u);
                    foundImm = true;
                }
            }
            i += 1u + body;
        } else if ((hdr >> 28) == 4u) {
            i += 1u + (hdr & 0x7Fu);
        } else {
            ++i;
        }
    }
    assert(foundImm);
    std::printf("  [PASS] test_const_tail_zero_and_pkt4_range_guard (O(1) CP_PROTECT cross-range + 5-dw tail zeroed)\n");
}

void test_write_timestamp_and_take_last_failure() {
    static_assert(PM4_A830_REG_CP_ALWAYS_ON_COUNTER == 0x000008E7u);

    // 1. Valid 8B-aligned timestamp emits CP_REG_TO_MEM with reg=0x08E7 | CNT(2) | REG64
    a830::pm4::A830Pm4BatchBuilder b;
    b.reset(1ULL, 300ULL, false);
    b.writeTimestamp(0x87000000ULL);
    A830Pm4EmitConfig cfg{};
    cfg.max_dwords_per_ib  = 65536u;
    cfg.max_bo_refs_per_ib = 512u;
    cfg.max_relocs_per_ib  = 512u;
    cfg.max_segments       = 16u;
    cfg.chip_id            = A830_ADRENO830_CHIP_ID;
    cfg.flags              = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
    A830Pm4SegmentedResult res{};
    assert(a830_pm4_emit_records_inprocess_borrowed(
               b.commandsData(), static_cast<uint32_t>(b.commandCount()),
               b.payloadData(), b.payloadBytes(),
               b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);

    bool foundTs = false;
    const uint32_t expected0 = (0x000008E7u & 0x3FFFFu) | (2u << 18u) | (1u << 30u);
    uint32_t i = 0u;
    while (i < res.word_count) {
        const uint32_t hdr = res.words[i];
        if ((hdr >> 28) == 7u) {
            const uint32_t op = (hdr >> 16) & 0x7Fu;
            const uint32_t body = hdr & 0x7FFFu;
            if (op == PM4_A830_PKT_CP_REG_TO_MEM && body == 3u && i + 3u < res.word_count) {
                assert(res.words[i + 1u] == expected0);
                assert(res.words[i + 2u] == 0x87000000u);
                assert(res.words[i + 3u] == 0u);
                foundTs = true;
            }
            i += 1u + body;
        } else if ((hdr >> 28) == 4u) {
            i += 1u + (hdr & 0x7Fu);
        } else {
            ++i;
        }
    }
    assert(foundTs);
    a830_pm4_release_borrowed();

    // 2. No failure recorded after success
    char site[256]{};
    uint32_t ci = 99u, op = 99u;
    assert(a830_pm4_take_last_failure(site, sizeof(site), &ci, &op) == 0);

    // 3. Unaligned timestamp triggers failure captured & cleared by take_last_failure
    b.reset(1ULL, 301ULL, false);
    b.writeTimestamp(0x87000000ULL); // ci=0 valid
    b.writeTimestamp(0x87000004ULL); // ci=1 unaligned -> fail
    assert(a830_pm4_emit_records_inprocess_borrowed(
               b.commandsData(), static_cast<uint32_t>(b.commandCount()),
               b.payloadData(), b.payloadBytes(),
               b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_ERR_INVALID_ALIGNMENT);
    assert(a830_pm4_take_last_failure(site, sizeof(site), &ci, &op) == 1);
    assert(std::strstr(site, "ts align") != nullptr);
    assert(ci == 1u);
    assert(op == A830_CMD_WRITE_TIMESTAMP);
    assert(a830_pm4_take_last_failure(site, sizeof(site), &ci, &op) == 0);
    std::printf("  [PASS] test_write_timestamp_and_take_last_failure (0x08E7|CNT2|64b + take_last_failure site/ci/op)\n");
}

void test_partial_render_area_and_viewport_scissor() {
    auto find_last_reg = [](const uint32_t *words, uint32_t count, uint32_t target, uint32_t *out) -> bool {
        bool found = false;
        uint32_t i = 0u;
        while (i < count) {
            const uint32_t hdr = words[i];
            if ((hdr >> 28) == 4u) {
                const uint32_t reg = (hdr >> 8) & 0x3FFFFu;
                const uint32_t cnt = hdr & 0x7Fu;
                if (target >= reg && target < reg + cnt && i + 1u + (target - reg) < count) {
                    *out = words[i + 1u + (target - reg)];
                    found = true;
                }
                i += 1u + cnt;
            } else if ((hdr >> 28) == 7u) {
                i += 1u + (hdr & 0x7FFFu);
            } else {
                ++i;
            }
        }
        return found;
    };

    auto find_first_reg = [](const uint32_t *words, uint32_t count, uint32_t target, uint32_t *out) -> bool {
        uint32_t i = 0u;
        while (i < count) {
            const uint32_t hdr = words[i];
            if ((hdr >> 28) == 4u) {
                const uint32_t reg = (hdr >> 8) & 0x3FFFFu;
                const uint32_t cnt = hdr & 0x7Fu;
                if (target >= reg && target < reg + cnt && i + 1u + (target - reg) < count) {
                    *out = words[i + 1u + (target - reg)];
                    return true;
                }
                i += 1u + cnt;
            } else if ((hdr >> 28) == 7u) {
                i += 1u + (hdr & 0x7FFFu);
            } else {
                ++i;
            }
        }
        return false;
    };

    auto unpack_x = [](uint32_t xy) { return xy & 0xFFFFu; };
    auto unpack_y = [](uint32_t xy) { return (xy >> 16) & 0xFFFFu; };

    // 1. Partial render_width/height: 31x29 on 64x64 BGRA8 (SYSMEM batch + direct GMEM tile path)
    {
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 400ULL, false);

        A830RenderPassBeginPayload rp{};
        rp.color_count            = 1u;
        rp.render_width           = 31u;
        rp.render_height          = 29u;
        rp.sample_count           = 1u;
        rp.render_mode            = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va           = 0x83000000ULL;
        rp.colors[0].size_bytes   = 64ULL * 64ULL * 4ULL;
        rp.colors[0].width        = 64u;
        rp.colors[0].height       = 64u;
        rp.colors[0].stride_bytes = 256u; // 64 px * 4 Bpp
        rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
        rp.colors[0].layout       = A830_LAYOUT_LINEAR;
        rp.colors[0].load_action  = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;

        A830AirReflection vs{}, fs{};
        vs.instrlen_blocks = 1u; vs.constlen_vec4s = 4u; vs.full_reg_footprint = 4u;
        vs.branchstack = 2u; vs.vs_vertex_id_regid = 0u;
        vs.vs_instance_id_regid = A830_AIR_INVALID_REGID; vs.vs_pos_regid = 0u;
        fs.instrlen_blocks = 1u; fs.constlen_vec4s = 4u; fs.full_reg_footprint = 4u;
        fs.branchstack = 2u; fs.fs_mrt_regid[0] = 0u; fs.fs_mrt_written_mask = 1u;
        fs.fs_depth_regid = A830_AIR_INVALID_REGID; fs.fs_smask_out_regid = A830_AIR_INVALID_REGID;
        fs.fs_face_regid = A830_AIR_INVALID_REGID; fs.fs_sample_id_regid = A830_AIR_INVALID_REGID;
        fs.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID;
        fs.fs_coord_xy_regid = A830_AIR_INVALID_REGID; fs.fs_coord_zw_regid = A830_AIR_INVALID_REGID;
        fs.fs_stencilref_regid = A830_AIR_INVALID_REGID;
        for (int k = 0; k < 7; ++k) fs.fs_ij_regid[k] = A830_AIR_INVALID_REGID;

        A830AirVsFsLinkage link{};
        link.stride_in_vpc = 4u; link.pos_loc = 0u;
        link.psize_loc = 0xFFu; link.layer_loc = 0xFFu; link.viewport_loc = 0xFFu;
        link.primid_loc = 0xFFu; link.viewid_loc = 0xFFu;
        link.clip_dist_03_loc = 0xFFu; link.clip_dist_47_loc = 0xFFu;
        link.vs_out_count = 1u; link.sp_out_reg_count = 1u; link.sp_vpc_dst_count = 1u;
        link.vs_out_reg[0] = (0u) | (0xFu << 8); link.vs_vpc_dst[0] = 0u;

        auto pipe = a830::pm4::buildNmRenderPipelineBundle(
            0x84000000ULL, vs, 0x84001000ULL, &fs, &link, 1u, 1u, nullptr);
        A830ViewportScissorPayload vp{};
        vp.width = 31.0f; vp.height = 29.0f; vp.znear = 0.0f; vp.zfar = 1.0f;
        vp.scissor_w = 31u; vp.scissor_h = 29u; vp.viewport_count = 1u;

        b.beginRenderPass(rp);
        b.bindRenderPipeline(pipe);
        b.setViewportScissor(vp);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.endRenderPass();

        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib  = 65536u;
        cfg.max_bo_refs_per_ib = 512u;
        cfg.max_relocs_per_ib  = 512u;
        cfg.max_segments       = 16u;
        cfg.chip_id            = A830_ADRENO830_CHIP_ID;
        cfg.flags              = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        A830Pm4SegmentedResult res{};
        assert(a830_pm4_emit_records_inprocess_borrowed(
                   b.commandsData(), static_cast<uint32_t>(b.commandCount()),
                   b.payloadData(), b.payloadBytes(),
                   b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);

        uint32_t mrtPitch = 0u, winTl = 0u, winBr = 0u, a2dTl = 0u, a2dBr = 0u;
        assert(find_last_reg(res.words, res.word_count, A830_REG_A6XX_RB_MRT_BUF_INFO(0) + 1u, &mrtPitch));
        assert((mrtPitch & 0xFFFFu) == (256u >> 6u)); // physical 64x64 pitch preserved
        assert(find_first_reg(res.words, res.word_count, A830_REG_GRAS_A2D_DEST_TL, &a2dTl));
        assert(find_first_reg(res.words, res.word_count, A830_REG_GRAS_A2D_DEST_BR, &a2dBr));
        assert(unpack_x(a2dTl) == 0u && unpack_y(a2dTl) == 0u);
        assert(unpack_x(a2dBr) == 30u && unpack_y(a2dBr) == 28u);
        assert(find_first_reg(res.words, res.word_count, A830_REG_GRAS_SC_WINDOW_SCISSOR_TL, &winTl));
        assert(find_first_reg(res.words, res.word_count, A830_REG_GRAS_SC_WINDOW_SCISSOR_BR, &winBr));
        assert(unpack_x(winTl) == 0u && unpack_y(winTl) == 0u);
        assert(unpack_x(winBr) == 63u && unpack_y(winBr) == 63u);
        a830_pm4_release_borrowed();

        // Direct GMEM tile path with use_gmem=1 (64x64 linear would otherwise be demoted to SYSMEM)
        a830_bo_t rtBo{ 1ULL, 0x83000000ULL, 64ULL * 64ULL * 4ULL, nullptr, 0u, 0u, 0ULL };
        a830_render_pass_desc_t grp{};
        grp.color_count              = 1u;
        grp.render_width             = 31u;
        grp.render_height            = 29u;
        grp.sample_count             = 1u;
        grp.use_gmem                 = 1u;
        grp.color[0].surface.bo      = &rtBo;
        grp.color[0].surface.width   = 64u;
        grp.color[0].surface.height  = 64u;
        grp.color[0].surface.depth   = 1u;
        grp.color[0].surface.stride_bytes = 256u;
        grp.color[0].surface.format       = A830_FMT_BGRA8_UNORM;
        grp.color[0].surface.sample_count = 1u;
        grp.color[0].surface.mip_levels   = 1u;
        grp.color[0].surface.array_layers = 1u;
        grp.color[0].load_action          = A830_LOAD_CLEAR;
        grp.color[0].store_action         = A830_STORE_STORE;
        a830_gmem_plan_t plan{};
        plan.valid             = 1u;
        plan.use_gmem          = 1u;
        plan.tile_w            = 64u;
        plan.tile_h            = 64u;
        plan.nbins_x           = 1u;
        plan.nbins_y           = 1u;
        plan.color_gmem_cpp[0] = 4u;
        uint32_t gwords[2048]{};
        a830_pm4_stream_t gst{};
        assert(a830_pm4_init(&gst, gwords, 2048u, nullptr, 0x80000000ULL) == A830_OK);
        assert(a830_pm4_emit_gmem_tile_begin(&gst, &grp, &plan, 0u, 0u) == A830_OK);
        const uint32_t beginWords = gst.word_count;
        assert(a830_pm4_emit_gmem_tile_end(&gst, &grp, &plan, 0u, 0u) == A830_OK);
        uint32_t gMrtPitch = 0u, gClrTl = 0u, gClrBr = 0u, gStoreTl = 0u, gStoreBr = 0u, gEndResTl = 0u;
        assert(find_last_reg(gwords, beginWords, A830_REG_A6XX_RB_MRT_BUF_INFO(0) + 1u, &gMrtPitch));
        assert((gMrtPitch & 0xFFFFu) == (256u >> 6u));
        // GMEM CLEAR rounds up to 16x4 alignment inside on-chip GMEM: (0,0)..(31,31).
        assert(find_last_reg(gwords, beginWords, A830_REG_A6XX_RB_RESOLVE_CNTL_1, &gClrTl));
        assert(find_last_reg(gwords, beginWords, A830_REG_A6XX_RB_RESOLVE_CNTL_2, &gClrBr));
        assert(unpack_x(gClrTl) == 0u && unpack_y(gClrTl) == 0u);
        assert(unpack_x(gClrBr) == 31u && unpack_y(gClrBr) == 31u);
        // Unaligned linear GMEM STORE takes A2D CP_BLIT with exact (0,0)..(30,28) bounds (no DRAM halo overwrite).
        assert(!find_last_reg(gwords + beginWords, gst.word_count - beginWords,
                              A830_REG_A6XX_RB_RESOLVE_CNTL_1, &gEndResTl));
        assert(find_last_reg(gwords + beginWords, gst.word_count - beginWords,
                             A830_REG_GRAS_A2D_DEST_TL, &gStoreTl));
        assert(find_last_reg(gwords + beginWords, gst.word_count - beginWords,
                             A830_REG_GRAS_A2D_DEST_BR, &gStoreBr));
        assert(unpack_x(gStoreTl) == 0u && unpack_y(gStoreTl) == 0u);
        assert(unpack_x(gStoreBr) == 30u && unpack_y(gStoreBr) == 28u);
    }

    // 2. GRAS_SC_VIEWPORT_SCISSOR(0) independence from GRAS_SC_SCREEN_SCISSOR(0)
    struct VpCase {
        double ox, oy, w, h;
        uint32_t sc_x, sc_y, sc_w, sc_h;
        uint32_t exp_sc_x0, exp_sc_y0, exp_sc_x1, exp_sc_y1;
        uint32_t exp_vp_x0, exp_vp_y0, exp_vp_x1, exp_vp_y1;
    };
    const VpCase cases[] = {
        {  30.0,  28.0, 31.0,  29.0, 0u, 0u, 61u, 57u, 0u, 0u, 60u, 56u, 30u, 28u, 60u, 56u },
        {  10.0,  40.0, 20.0, -15.0, 0u, 0u, 61u, 57u, 0u, 0u, 60u, 56u, 10u, 25u, 29u, 39u },
        {  10.0,  10.0,  0.0,   5.0, 0u, 0u, 61u, 57u, 0u, 0u, 60u, 56u,  1u,  1u,  0u,  0u },
        { -10.0, -10.0,  5.0,   5.0, 0u, 0u, 61u, 57u, 0u, 0u, 60u, 56u,  1u,  1u,  0u,  0u },
        {   1.5,   2.2,  3.4,   4.1, 0u, 0u, 61u, 57u, 0u, 0u, 60u, 56u,  1u,  2u,  4u,  6u },
    };

    a830_ir3_shader_t vs{}, fs{};
    vs.stage = A830_STAGE_VERTEX;   vs.instrlen = 1u; vs.constlen_vec4 = 4u; vs.max_full_reg = 4; vs.max_half_reg = -1; vs.branchstack = 2u; vs.merged_regs = true;
    fs.stage = A830_STAGE_FRAGMENT; fs.instrlen = 1u; fs.constlen_vec4 = 4u; fs.max_full_reg = 4; fs.max_half_reg = -1; fs.branchstack = 2u; fs.merged_regs = true;
    for (const VpCase &tc : cases) {
        uint32_t words[512]{};
        a830_pm4_stream_t st{};
        assert(a830_pm4_init(&st, words, 512u, nullptr, 0x80000000ULL) == A830_OK);
        a830_draw_desc_t draw{};
        draw.vs = &vs; draw.vs_iova = 0x84000000ULL;
        draw.fs = &fs; draw.fs_iova = 0x84001000ULL;
        draw.primitive_type = A830_PRIM_TRIANGLE;
        draw.vertex_count   = 3u;
        draw.instance_count = 1u;
        draw.viewport.origin_x = tc.ox;
        draw.viewport.origin_y = tc.oy;
        draw.viewport.width    = tc.w;
        draw.viewport.height   = tc.h;
        draw.viewport.znear    = 0.0;
        draw.viewport.zfar     = 1.0;
        draw.scissor.x         = tc.sc_x;
        draw.scissor.y         = tc.sc_y;
        draw.scissor.width     = tc.sc_w;
        draw.scissor.height    = tc.sc_h;
        assert(a830_pm4_emit_draw(&st, &draw) == A830_OK);

        uint32_t scTl = 0u, scBr = 0u, vpTl = 0u, vpBr = 0u;
        assert(find_last_reg(words, st.word_count, A830_REG_GRAS_SC_SCREEN_SCISSOR(0), &scTl));
        assert(find_last_reg(words, st.word_count, A830_REG_GRAS_SC_SCREEN_SCISSOR(0) + 1u, &scBr));
        assert(find_last_reg(words, st.word_count, A830_REG_GRAS_SC_VIEWPORT_SCISSOR(0), &vpTl));
        assert(find_last_reg(words, st.word_count, A830_REG_GRAS_SC_VIEWPORT_SCISSOR(0) + 1u, &vpBr));
        assert(unpack_x(scTl) == tc.exp_sc_x0 && unpack_y(scTl) == tc.exp_sc_y0);
        assert(unpack_x(scBr) == tc.exp_sc_x1 && unpack_y(scBr) == tc.exp_sc_y1);
        assert(unpack_x(vpTl) == tc.exp_vp_x0 && unpack_y(vpTl) == tc.exp_vp_y0);
        assert(unpack_x(vpBr) == tc.exp_vp_x1 && unpack_y(vpBr) == tc.exp_vp_y1);
    }
    std::printf("  [PASS] test_partial_render_area_and_viewport_scissor (31x29/64x64 SYSMEM+GMEM, 5 vp cases)\n");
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
    a830_pm4_reset_pass_emit_stats();
    const uint32_t rtW = 1206u, rtH = 2622u, stride = 4864u;
    a830::pm4::A830Pm4BatchBuilder b;
    b.reset(1ULL, 300ULL, true);

    A830RenderPassBeginPayload rp{};
    rp.color_count            = 2u;
    rp.render_width           = rtW;
    rp.render_height          = rtH;
    rp.sample_count           = 1u;
    rp.render_mode            = A830_RENDER_MODE_GMEM;
    rp.colors[0].va           = 0x83000000ULL;
    rp.colors[0].size_bytes   = static_cast<uint64_t>(stride) * ((rtH + 3u) & ~3u);
    rp.colors[0].width        = rtW;
    rp.colors[0].height       = rtH;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
    rp.colors[0].layout       = A830_LAYOUT_LINEAR;
    rp.colors[0].load_action  = A830_LOAD_ACTION_LOAD;
    rp.colors[0].store_action = A830_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 1u;
    rp.colors[1].va           = 0ULL;
    rp.colors[1].width        = rtW;
    rp.colors[1].height       = rtH;
    rp.colors[1].pixel_format = A830_CB_FMT_RGBA16_FLOAT;
    rp.colors[1].layout       = A830_LAYOUT_LINEAR;
    rp.colors[1].load_action  = A830_LOAD_ACTION_DONT_CARE;
    rp.colors[1].store_action = A830_STORE_ACTION_DONT_CARE;
    rp.colors[1].sample_count = 1u;
    rp.colors[1].flags        = A830_ATT_FLAG_MEMORYLESS;

    A830AirReflection vs{}, fs{};
    vs.instrlen_blocks = 1u; vs.constlen_vec4s = 4u; vs.full_reg_footprint = 4u; vs.branchstack = 2u;
    vs.vs_vertex_id_regid = 0u; vs.vs_instance_id_regid = A830_AIR_INVALID_REGID; vs.vs_pos_regid = 0u;
    fs.instrlen_blocks = 1u; fs.constlen_vec4s = 4u; fs.full_reg_footprint = 4u; fs.branchstack = 2u;
    fs.fs_mrt_regid[0] = 0u; fs.fs_mrt_regid[1] = 4u;
    fs.fs_mrt_written_mask = 3u; fs.fb_fetch_mask = 1u;
    fs.fs_depth_regid = A830_AIR_INVALID_REGID; fs.fs_smask_out_regid = A830_AIR_INVALID_REGID;
    fs.fs_face_regid = A830_AIR_INVALID_REGID; fs.fs_sample_id_regid = A830_AIR_INVALID_REGID;
    fs.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID; fs.fs_coord_xy_regid = A830_AIR_INVALID_REGID;
    fs.fs_coord_zw_regid = A830_AIR_INVALID_REGID; fs.fs_stencilref_regid = A830_AIR_INVALID_REGID;
    for (int i = 0; i < 7; ++i) fs.fs_ij_regid[i] = A830_AIR_INVALID_REGID;

    A830AirVsFsLinkage link{};
    link.stride_in_vpc = 4u; link.pos_loc = 0u;
    link.psize_loc = link.layer_loc = link.viewport_loc = link.primid_loc = link.viewid_loc = 0xFFu;
    link.clip_dist_03_loc = link.clip_dist_47_loc = 0xFFu;
    link.vs_out_count = link.sp_out_reg_count = link.sp_vpc_dst_count = 1u;
    link.vs_out_reg[0] = (0u) | (0xFu << 8); link.vs_vpc_dst[0] = 0u;

    A830RenderPipelineMrtState mrts[2]{};
    mrts[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; mrts[0].color_write_mask = 0xFu; mrts[0].ps_output_regid = 0u;
    mrts[1].pixel_format = A830_CB_FMT_RGBA16_FLOAT; mrts[1].color_write_mask = 0xFu; mrts[1].ps_output_regid = 4u;
    auto pipe = a830::pm4::buildNmRenderPipelineBundle(
        0x84000000ULL, vs, 0x84001000ULL, &fs, &link, 1u, 2u, mrts);

    A830ViewportScissorPayload vp{};
    vp.width = static_cast<float>(rtW); vp.height = static_cast<float>(rtH);
    vp.znear = 0.0f; vp.zfar = 1.0f;
    vp.scissor_x = 100u; vp.scissor_y = 200u; vp.scissor_w = 230u; vp.scissor_h = 230u;
    vp.viewport_count = 1u;

    b.beginRenderPass(rp);
    b.bindRenderPipeline(pipe);
    b.setViewportScissor(vp);
    b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    b.endRenderPass();


    A830Pm4EmitConfig cfg{};
    cfg.max_dwords_per_ib  = 262144u;
    cfg.max_bo_refs_per_ib = 512u;
    cfg.max_relocs_per_ib  = 512u;
    cfg.max_segments       = 16u;
    cfg.chip_id            = A830_ADRENO830_CHIP_ID;
    cfg.flags              = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    A830Pm4SegmentedResult res{};
    assert(a830_pm4_emit_records_inprocess_borrowed(
               b.commandsData(), static_cast<uint32_t>(b.commandCount()),
               b.payloadData(), b.payloadBytes(),
               b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);
    assert(res.segment_count == 1u);
    assert(res.ib2_word_count > 128u);
    uint32_t ib1TilePatches = 0u, ib2SelfPatches = 0u;
    for (uint32_t i = 0u; i < res.ib2_patch_count; ++i) {
        if (res.ib2_patches[i].segment_index == UINT32_MAX) ib2SelfPatches++;
        else ib1TilePatches++;
    }
    assert(ib1TilePatches == 4u);  // 1248x672 -> 1x4 = 4 tiles on 1206x2622!
    assert(ib2SelfPatches == 4u);  // 2 draws x (base + load) fb-fetch self-patches in IB2!
    a830_pm4_release_borrowed();
    std::printf("  [PASS] test_k90_1206x2622_4tile_gmem_ib2_fbfetch (1 seg, ib1=%u dw, ib2=%u dw, tilePatches=%u, fbSelfPatches=%u)\n",
                res.word_count, res.ib2_word_count, ib1TilePatches, ib2SelfPatches);
}

void test_sink_bit_exact_equivalence() {
    constexpr uint64_t kMockIb1Base = 0x80000000ULL;
    constexpr uint64_t kMockIb2Base = 0x90000000ULL;
    struct MockArenaSink {
        uint64_t ib1Base = 0ULL;
        uint64_t ib2Base = 0ULL;
        uint32_t ib1ChunkCap = 0u; // 0 = honor min_dwords directly
        uint32_t ib1Cursor = 0u;
        uint32_t ib2Cursor = 0u;
        std::vector<uint32_t> ib1Backing;
        std::vector<uint32_t> ib2Backing;
        struct Seg {
            uint32_t off;
            uint32_t cnt;
            uint32_t flags;
        };
        std::vector<Seg> segs;

        static uint32_t *allocIb1(void *u, uint32_t minDw, uint32_t *outCap, uint64_t *outIova) {
            auto *s = static_cast<MockArenaSink *>(u);
            s->ib1Cursor = (s->ib1Cursor + 15u) & ~15u;
            const uint32_t cap = (s->ib1ChunkCap > 0u) ? s->ib1ChunkCap : std::max<uint32_t>(minDw, 2048u);
            if (s->ib1Cursor + cap > s->ib1Backing.size()) return nullptr;
            *outCap = cap;
            *outIova = s->ib1Base + static_cast<uint64_t>(s->ib1Cursor) * 4ULL;
            return s->ib1Backing.data() + s->ib1Cursor;
        }
        static int commitIb1(void *u, uint32_t *ptr, uint64_t iova, uint32_t usedDw, uint32_t flags) {
            auto *s = static_cast<MockArenaSink *>(u);
            (void)iova;
            if (usedDw == 0u) return 0;
            const uint32_t off = static_cast<uint32_t>(ptr - s->ib1Backing.data());
            assert(off == s->ib1Cursor);
            s->segs.push_back(Seg{off, usedDw, flags});
            s->ib1Cursor += (usedDw + 15u) & ~15u;
            return 0;
        }
        static uint32_t *allocIb2(void *u, uint32_t minDw, uint32_t *outCap, uint64_t *outIova) {
            auto *s = static_cast<MockArenaSink *>(u);
            s->ib2Cursor = (s->ib2Cursor + 15u) & ~15u;
            const uint32_t cap = std::max<uint32_t>(minDw, 256u);
            if (s->ib2Cursor + cap > s->ib2Backing.size()) return nullptr;
            *outCap = cap;
            *outIova = s->ib2Base + static_cast<uint64_t>(s->ib2Cursor) * 4ULL;
            return s->ib2Backing.data() + s->ib2Cursor;
        }
        static int commitIb2(void *u, uint32_t *ptr, uint64_t iova, uint32_t usedDw) {
            auto *s = static_cast<MockArenaSink *>(u);
            (void)iova;
            if (usedDw == 0u) return 0;
            const uint32_t off = static_cast<uint32_t>(ptr - s->ib2Backing.data());
            assert(off == s->ib2Cursor);
            s->ib2Cursor += (usedDw + 15u) & ~15u;
            return 0;
        }
    };

    a830::pm4::A830Pm4BatchBuilder b;
    b.reset(1ULL, 4242ULL, true);

    A830AirReflection vs{}, fs{};
    vs.instrlen_blocks = 1u; vs.constlen_vec4s = 4u; vs.full_reg_footprint = 4u; vs.branchstack = 2u;
    vs.vs_vertex_id_regid = 0u; vs.vs_instance_id_regid = A830_AIR_INVALID_REGID; vs.vs_pos_regid = 0u;
    fs.instrlen_blocks = 1u; fs.constlen_vec4s = 4u; fs.full_reg_footprint = 4u; fs.branchstack = 2u;
    fs.fs_mrt_regid[0] = 0u; fs.fs_mrt_regid[1] = 4u;
    fs.fs_mrt_written_mask = 3u; fs.fb_fetch_mask = 1u;
    fs.fs_depth_regid = A830_AIR_INVALID_REGID; fs.fs_smask_out_regid = A830_AIR_INVALID_REGID;
    fs.fs_face_regid = A830_AIR_INVALID_REGID; fs.fs_sample_id_regid = A830_AIR_INVALID_REGID;
    fs.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID; fs.fs_coord_xy_regid = A830_AIR_INVALID_REGID;
    fs.fs_coord_zw_regid = A830_AIR_INVALID_REGID; fs.fs_stencilref_regid = A830_AIR_INVALID_REGID;
    for (int i = 0; i < 7; ++i) fs.fs_ij_regid[i] = A830_AIR_INVALID_REGID;

    A830AirVsFsLinkage link{};
    link.stride_in_vpc = 4u; link.pos_loc = 0u;
    link.psize_loc = link.layer_loc = link.viewport_loc = link.primid_loc = link.viewid_loc = 0xFFu;
    link.clip_dist_03_loc = link.clip_dist_47_loc = 0xFFu;
    link.vs_out_count = link.sp_out_reg_count = link.sp_vpc_dst_count = 1u;
    link.vs_out_reg[0] = (0u) | (0xFu << 8); link.vs_vpc_dst[0] = 0u;

    A830RenderPipelineMrtState mrts[2]{};
    mrts[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; mrts[0].color_write_mask = 0xFu; mrts[0].ps_output_regid = 0u;
    mrts[1].pixel_format = A830_CB_FMT_RGBA16_FLOAT; mrts[1].color_write_mask = 0xFu; mrts[1].ps_output_regid = 4u;
    auto pipeFb = a830::pm4::buildNmRenderPipelineBundle(
        0x84000000ULL, vs, 0x84001000ULL, &fs, &link, 1u, 2u, mrts);

    A830AirReflection fsPlain = fs;
    fsPlain.fb_fetch_mask = 0u;
    fsPlain.fs_mrt_written_mask = 1u;
    auto pipePlain = a830::pm4::buildNmRenderPipelineBundle(
        0x84002000ULL, vs, 0x84003000ULL, &fsPlain, &link, 1u, 1u, mrts);

    // Pass 1: SYSMEM pass with clear + 2 draws.
    A830RenderPassBeginPayload rp1{};
    rp1.color_count = 1u; rp1.render_width = 64u; rp1.render_height = 64u; rp1.sample_count = 1u;
    rp1.render_mode = A830_RENDER_MODE_SYSMEM;
    rp1.colors[0].va = 0x81000000ULL; rp1.colors[0].size_bytes = 64u * 256u;
    rp1.colors[0].width = 64u; rp1.colors[0].height = 64u; rp1.colors[0].stride_bytes = 256u;
    rp1.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; rp1.colors[0].layout = A830_LAYOUT_LINEAR;
    rp1.colors[0].load_action = A830_LOAD_ACTION_CLEAR; rp1.colors[0].store_action = A830_STORE_ACTION_STORE;
    rp1.colors[0].sample_count = 1u;
    const float clearRgba1[4] = { 0.25f, 0.0f, 0.0f, 1.0f };
    std::memcpy(rp1.colors[0].clear_value, clearRgba1, sizeof(clearRgba1));
    A830ViewportScissorPayload vp1{};
    vp1.width = 64.0f; vp1.height = 64.0f; vp1.zfar = 1.0f;
    vp1.scissor_w = 64u; vp1.scissor_h = 64u; vp1.viewport_count = 1u;

    b.beginRenderPass(rp1);
    b.bindRenderPipeline(pipePlain);
    b.setViewportScissor(vp1);
    b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 6u, 1u, 0u);
    b.endRenderPass();

    // Pass 2: GMEM 1206x2622 4-tile IB2 + fb_fetch + subpass scissor + 2 draws.
    A830RenderPassBeginPayload rp2{};
    rp2.color_count = 2u; rp2.render_width = 1206u; rp2.render_height = 2622u; rp2.sample_count = 1u;
    rp2.render_mode = A830_RENDER_MODE_GMEM;
    rp2.colors[0].va = 0x83000000ULL; rp2.colors[0].size_bytes = 4864ULL * 2624ULL;
    rp2.colors[0].width = 1206u; rp2.colors[0].height = 2622u; rp2.colors[0].stride_bytes = 4864u;
    rp2.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; rp2.colors[0].layout = A830_LAYOUT_LINEAR;
    rp2.colors[0].load_action = A830_LOAD_ACTION_LOAD; rp2.colors[0].store_action = A830_STORE_ACTION_STORE;
    rp2.colors[0].sample_count = 1u;
    rp2.colors[1].va = 0ULL; rp2.colors[1].width = 1206u; rp2.colors[1].height = 2622u;
    rp2.colors[1].pixel_format = A830_CB_FMT_RGBA16_FLOAT; rp2.colors[1].layout = A830_LAYOUT_LINEAR;
    rp2.colors[1].load_action = A830_LOAD_ACTION_DONT_CARE; rp2.colors[1].store_action = A830_STORE_ACTION_DONT_CARE;
    rp2.colors[1].sample_count = 1u; rp2.colors[1].flags = A830_ATT_FLAG_MEMORYLESS;
    A830ViewportScissorPayload vp2{};
    vp2.width = 1206.0f; vp2.height = 2622.0f; vp2.zfar = 1.0f;
    vp2.scissor_x = 100u; vp2.scissor_y = 200u; vp2.scissor_w = 230u; vp2.scissor_h = 230u;
    vp2.viewport_count = 1u;

    b.beginRenderPass(rp2);
    b.bindRenderPipeline(pipeFb);
    b.setViewportScissor(vp2);
    b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    b.endRenderPass();

    // A2D Blit + extra SYSMEM pass to force segment splitting under tight max_dwords_per_ib.
    b.blitCopyTexture(0x81000000ULL, 0x82000000ULL, 64u, 64u, 256u, 256u,
                      A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM);
    b.barrierRbToTpl1(false);

    // Pass 3..5: extra SYSMEM passes after blit so total IB1 exceeds max_dwords_per_ib=3072u
    // while keeping use_gmem_pass_keep=true & want_gmem_ib2=true for Pass 2.
    for (uint32_t pi = 0u; pi < 4u; ++pi) {
        A830RenderPassBeginPayload rpn = rp1;
        rpn.colors[0].va = 0x82000000ULL;
        rpn.colors[0].load_action = A830_LOAD_ACTION_LOAD;
        b.beginRenderPass(rpn);
        b.bindRenderPipeline(pipePlain);
        b.setViewportScissor(vp1);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.endRenderPass();
        if (pi + 1u < 4u) {
            b.blitCopyTexture(0x82000000ULL, 0x81000000ULL, 64u, 64u, 256u, 256u,
                              A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM);
            b.barrierRbToTpl1(false);
        }
    }

    // Append Compute bind + dispatch directly into raw records (identical binary payload layout to A830ComputeReflection).
    struct TestCsRefl {
        uint32_t instrlen;
        uint32_t shared_size_bytes;
        uint32_t threadsize_mode;
        uint32_t flags;
        uint32_t local_id_regid;
        uint32_t linear_local_id_regid;
        uint32_t wgid_constid;
        uint32_t wgsize_constid;
        uint32_t wgoffset_constid;
        uint32_t wg_tile_width;
        uint32_t wg_tile_height;
        uint32_t ntex_nsamp_nuav;
        uint64_t pvtmem_va;
        uint32_t pvtmem_size_per_item;
        uint32_t pvtmem_hw_stack_size;
        uint32_t pvtmem_total_size;
        uint32_t pvtmem_stack_offset;
    };
    static_assert(sizeof(TestCsRefl) == 72u, "TestCsRefl size");
    std::vector<A830CommandRecord> cmds(b.commandsData(), b.commandsData() + b.commandCount());
    std::vector<uint8_t> payload(b.payloadData(), b.payloadData() + b.payloadBytes());
    while ((payload.size() & 7u) != 0u) payload.push_back(0u);
    const uint32_t csReflOff = static_cast<uint32_t>(payload.size());
    TestCsRefl csRefl{};
    csRefl.instrlen = 2u;
    csRefl.flags = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4);
    csRefl.local_id_regid = 0u;
    csRefl.linear_local_id_regid = 0xFCu;
    csRefl.wgid_constid = 0xFCu;
    csRefl.wgsize_constid = 0xFCu;
    csRefl.wgoffset_constid = 0xFCu;
    csRefl.wg_tile_width = 4u;
    csRefl.wg_tile_height = 4u;
    payload.insert(payload.end(), reinterpret_cast<const uint8_t *>(&csRefl),
                   reinterpret_cast<const uint8_t *>(&csRefl) + sizeof(csRefl));
    A830CommandRecord bindCs{};
    bindCs.opcode = A830_CMD_BIND_COMPUTE_PIPELINE;
    bindCs.payload_offset = csReflOff;
    bindCs.payload_bytes = static_cast<uint32_t>(sizeof(csRefl));
    bindCs.inline_args[0] = 0x85000000ULL;
    bindCs.inline_args[1] = 8u;
    bindCs.inline_args[2] = 4u;
    bindCs.inline_args[3] = 0u;
    bindCs.inline_args[4] = 1u;
    cmds.push_back(bindCs);

    A830CommandRecord dispCs{};
    dispCs.opcode = A830_CMD_DISPATCH_COMPUTE;
    dispCs.inline_args[0] = 4ULL | (2ULL << 32u);
    dispCs.inline_args[1] = 1ULL;
    dispCs.inline_args[2] = 8ULL | (8ULL << 32u);
    dispCs.inline_args[3] = 1ULL;
    dispCs.inline_args[4] = 0x86000000ULL;
    cmds.push_back(dispCs);

    // Tight max_dwords_per_ib forces automatic multi-segment splitting in BOTH emitters
    // while remaining large enough for GMEM IB2 + fb_fetch in Pass 2.
    A830Pm4EmitConfig cfg{};
    cfg.max_dwords_per_ib  = 3072u;
    cfg.max_bo_refs_per_ib = 512u;
    cfg.max_relocs_per_ib  = 512u;
    cfg.max_segments       = 16u;
    cfg.chip_id            = A830_ADRENO830_CHIP_ID;
    cfg.flags              = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    // 1) Reference: inprocess_borrowed + patch IB1/IB2 to kMockIb2Base.
    A830Pm4SegmentedResult refRes{};
    assert(a830_pm4_emit_records_inprocess_borrowed(
               cmds.data(), static_cast<uint32_t>(cmds.size()),
               payload.data(), payload.size(),
               b.batchFlags(), b.asGen(), b.batchId(), &cfg, &refRes) == A830_EMIT_OK);
    assert(refRes.segment_count >= 2u);
    assert(refRes.ib2_word_count > 128u);

    std::vector<uint32_t> refIb2(refRes.ib2_words, refRes.ib2_words + refRes.ib2_word_count);
    a830::pm4::patchPm4Ib2Addresses(refIb2.data(), static_cast<uint32_t>(refIb2.size()),
                                    refRes.ib2_patches, refRes.ib2_patch_count,
                                    kMockIb2Base, UINT32_MAX);
    std::vector<std::vector<uint32_t>> refIb1Segs(refRes.segment_count);
    std::vector<uint32_t> refSegFlags(refRes.segment_count);
    for (uint32_t s = 0u; s < refRes.segment_count; ++s) {
        const auto &sd = refRes.segments[s];
        refIb1Segs[s].assign(refRes.words + sd.word_offset,
                             refRes.words + sd.word_offset + sd.word_count);
        a830::pm4::patchPm4Ib2Addresses(refIb1Segs[s].data(), static_cast<uint32_t>(refIb1Segs[s].size()),
                                        refRes.ib2_patches, refRes.ib2_patch_count,
                                        kMockIb2Base, s);
        refSegFlags[s] = sd.flags;
    }
    a830_pm4_release_borrowed();

    // 2) Direct-to-IB sink with matching kMockIb2Base & identical max_dwords_per_ib.
    MockArenaSink sinkState{};
    sinkState.ib1Base = kMockIb1Base;
    sinkState.ib2Base = kMockIb2Base;
    sinkState.ib1ChunkCap = cfg.max_dwords_per_ib;
    sinkState.ib1Backing.assign(131072u, 0xDEADBEEFu);
    sinkState.ib2Backing.assign(131072u, 0xCAFEBABEu);
    A830Pm4OutputSink sink{};
    sink.user_ctx   = &sinkState;
    sink.alloc_ib1  = &MockArenaSink::allocIb1;
    sink.commit_ib1 = &MockArenaSink::commitIb1;
    sink.alloc_ib2  = &MockArenaSink::allocIb2;
    sink.commit_ib2 = &MockArenaSink::commitIb2;

    uint32_t sinkSegCnt = 0u;
    assert(a830_pm4_emit_records_to_sink(
               cmds.data(), static_cast<uint32_t>(cmds.size()),
               payload.data(), static_cast<uint32_t>(payload.size()),
               b.batchFlags(), b.batchId(), b.asGen(), &cfg, &sink, &sinkSegCnt) == A830_EMIT_OK);
    assert(sinkSegCnt == refRes.segment_count);
    assert(sinkState.segs.size() == refRes.segment_count);

    for (uint32_t s = 0u; s < sinkSegCnt; ++s) {
        const auto &ss = sinkState.segs[s];
        assert(ss.flags == refSegFlags[s]);
        assert(ss.cnt == refIb1Segs[s].size());
        for (uint32_t w = 0u; w < ss.cnt; ++w) {
            if (sinkState.ib1Backing[ss.off + w] != refIb1Segs[s][w]) {
                std::fprintf(stderr, "IB1 MISMATCH seg=%u word=%u sink=0x%08x ref=0x%08x\n",
                             s, w, sinkState.ib1Backing[ss.off + w], refIb1Segs[s][w]);
                assert(false);
            }
        }
    }
    assert(sinkState.ib2Cursor >= refIb2.size());
    for (uint32_t w = 0u; w < refIb2.size(); ++w) {
        if (sinkState.ib2Backing[w] != refIb2[w]) {
            std::fprintf(stderr, "IB2 MISMATCH word=%u sink=0x%08x ref=0x%08x\n",
                         w, sinkState.ib2Backing[w], refIb2[w]);
            assert(false);
        }
    }

    // 3) Smaller sink chunk (cur_ib1_cap < max_dwords_per_ib) forces dynamic chunk auto-split.
    MockArenaSink smallSinkState{};
    smallSinkState.ib1Base = kMockIb1Base;
    smallSinkState.ib2Base = kMockIb2Base;
    smallSinkState.ib1ChunkCap = 1280u;
    smallSinkState.ib1Backing.assign(131072u, 0xDEADBEEFu);
    smallSinkState.ib2Backing.assign(131072u, 0xCAFEBABEu);
    sink.user_ctx = &smallSinkState;
    A830Pm4EmitConfig cfgLarge = cfg;
    cfgLarge.max_dwords_per_ib = 16384u;
    uint32_t smallSegCnt = 0u;
    assert(a830_pm4_emit_records_to_sink(
               cmds.data(), static_cast<uint32_t>(cmds.size()),
               payload.data(), static_cast<uint32_t>(payload.size()),
               b.batchFlags(), b.batchId(), b.asGen(), &cfgLarge, &sink, &smallSegCnt) == A830_EMIT_OK);
    assert(smallSegCnt > sinkSegCnt);
    for (const auto &ss : smallSinkState.segs) {
        assert(ss.cnt <= smallSinkState.ib1ChunkCap);
        uint32_t pktCnt = 0u;
        assert(a830_pm4_validate(smallSinkState.ib1Backing.data() + ss.off, ss.cnt, &pktCnt) == A830_OK);
    }

    std::printf("  [PASS] test_sink_bit_exact_equivalence (segs=%u, ib2=%zu dw, smallChunkSegs=%u, 100%% bit-exact!)\n",
                sinkSegCnt, refIb2.size(), smallSegCnt);
}

void test_typed_batch_bit_exact_equivalence() {
    constexpr uint64_t kMockIb1Base = 0x80000000ULL;
    constexpr uint64_t kMockIb2Base = 0x90000000ULL;
    struct MockArenaSink {
        uint64_t ib1Base = 0ULL;
        uint64_t ib2Base = 0ULL;
        uint32_t ib1ChunkCap = 0u;
        uint32_t ib1Cursor = 0u;
        uint32_t ib2Cursor = 0u;
        std::vector<uint32_t> ib1Backing;
        std::vector<uint32_t> ib2Backing;
        struct Seg {
            uint32_t off;
            uint32_t cnt;
            uint32_t flags;
        };
        std::vector<Seg> segs;

        void reset(uint32_t cap) {
            ib1ChunkCap = cap;
            ib1Cursor = 0u;
            ib2Cursor = 0u;
            ib1Backing.assign(262144u, 0xDEADBEEFu);
            ib2Backing.assign(262144u, 0xCAFEBABEu);
            segs.clear();
        }
        static uint32_t *allocIb1(void *u, uint32_t minDw, uint32_t *outCap, uint64_t *outIova) {
            auto *s = static_cast<MockArenaSink *>(u);
            s->ib1Cursor = (s->ib1Cursor + 15u) & ~15u;
            const uint32_t cap = (s->ib1ChunkCap > 0u) ? s->ib1ChunkCap : std::max<uint32_t>(minDw, 2048u);
            if (s->ib1Cursor + cap > s->ib1Backing.size()) return nullptr;
            *outCap = cap;
            *outIova = s->ib1Base + static_cast<uint64_t>(s->ib1Cursor) * 4ULL;
            return s->ib1Backing.data() + s->ib1Cursor;
        }
        static int commitIb1(void *u, uint32_t *ptr, uint64_t, uint32_t usedDw, uint32_t flags) {
            auto *s = static_cast<MockArenaSink *>(u);
            if (usedDw == 0u) return 0;
            const uint32_t off = static_cast<uint32_t>(ptr - s->ib1Backing.data());
            assert(off == s->ib1Cursor);
            s->segs.push_back(Seg{off, usedDw, flags});
            s->ib1Cursor += (usedDw + 15u) & ~15u;
            return 0;
        }
        static uint32_t *allocIb2(void *u, uint32_t minDw, uint32_t *outCap, uint64_t *outIova) {
            auto *s = static_cast<MockArenaSink *>(u);
            s->ib2Cursor = (s->ib2Cursor + 15u) & ~15u;
            const uint32_t cap = std::max<uint32_t>(minDw, 256u);
            if (s->ib2Cursor + cap > s->ib2Backing.size()) return nullptr;
            *outCap = cap;
            *outIova = s->ib2Base + static_cast<uint64_t>(s->ib2Cursor) * 4ULL;
            return s->ib2Backing.data() + s->ib2Cursor;
        }
        static int commitIb2(void *u, uint32_t *ptr, uint64_t, uint32_t usedDw) {
            auto *s = static_cast<MockArenaSink *>(u);
            if (usedDw == 0u) return 0;
            const uint32_t off = static_cast<uint32_t>(ptr - s->ib2Backing.data());
            assert(off == s->ib2Cursor);
            s->ib2Cursor += (usedDw + 15u) & ~15u;
            return 0;
        }
    };

    A830AirReflection vs{}, fs{};
    vs.instrlen_blocks = 1u; vs.constlen_vec4s = 8u; vs.full_reg_footprint = 4u; vs.branchstack = 2u;
    vs.vs_vertex_id_regid = 0u; vs.vs_instance_id_regid = A830_AIR_INVALID_REGID; vs.vs_pos_regid = 0u;
    fs.instrlen_blocks = 1u; fs.constlen_vec4s = 8u; fs.full_reg_footprint = 4u; fs.branchstack = 2u;
    fs.fs_mrt_regid[0] = 0u; fs.fs_mrt_regid[1] = 4u;
    fs.fs_mrt_written_mask = 3u; fs.fb_fetch_mask = 1u;
    fs.fs_depth_regid = A830_AIR_INVALID_REGID; fs.fs_smask_out_regid = A830_AIR_INVALID_REGID;
    fs.fs_face_regid = A830_AIR_INVALID_REGID; fs.fs_sample_id_regid = A830_AIR_INVALID_REGID;
    fs.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID; fs.fs_coord_xy_regid = A830_AIR_INVALID_REGID;
    fs.fs_coord_zw_regid = A830_AIR_INVALID_REGID; fs.fs_stencilref_regid = A830_AIR_INVALID_REGID;
    for (int i = 0; i < 7; ++i) fs.fs_ij_regid[i] = A830_AIR_INVALID_REGID;

    A830AirVsFsLinkage link{};
    link.stride_in_vpc = 4u; link.pos_loc = 0u;
    link.psize_loc = link.layer_loc = link.viewport_loc = link.primid_loc = link.viewid_loc = 0xFFu;
    link.clip_dist_03_loc = link.clip_dist_47_loc = 0xFFu;
    link.vs_out_count = link.sp_out_reg_count = link.sp_vpc_dst_count = 1u;
    link.vs_out_reg[0] = 0u | (0xFu << 8); link.vs_vpc_dst[0] = 0u;

    A830RenderPipelineMrtState mrts[2]{};
    mrts[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; mrts[0].color_write_mask = 0xFu; mrts[0].ps_output_regid = 0u;
    mrts[1].pixel_format = A830_CB_FMT_RGBA16_FLOAT; mrts[1].color_write_mask = 0xFu; mrts[1].ps_output_regid = 4u;
    auto pipeFb = a830::pm4::buildNmRenderPipelineBundle(
        0x84000000ULL, vs, 0x84001000ULL, &fs, &link, 1u, 2u, mrts);
    A830AirReflection fsPlain = fs;
    fsPlain.fb_fetch_mask = 0u;
    fsPlain.fs_mrt_written_mask = 1u;
    auto pipePlain = a830::pm4::buildNmRenderPipelineBundle(
        0x84002000ULL, vs, 0x84003000ULL, &fsPlain, &link, 1u, 1u, mrts);
    A830AirReflection fsAlt = fsPlain;
    fsAlt.full_reg_footprint = 6u;
    auto pipeAlt = a830::pm4::buildNmRenderPipelineBundle(
        0x84004000ULL, vs, 0x84005000ULL, &fsAlt, &link, 1u, 1u, mrts);

    const uint32_t immVsWords[8] = { 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u };
    const uint32_t copyFsWords[5] = { 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u, 0x55555555u }; // non-vec4 tail

    A830RenderPassBeginPayload rp1{};
    rp1.color_count = 1u; rp1.render_width = 64u; rp1.render_height = 64u; rp1.sample_count = 1u;
    rp1.render_mode = A830_RENDER_MODE_SYSMEM;
    rp1.colors[0].va = 0x81000000ULL; rp1.colors[0].size_bytes = 64u * 256u;
    rp1.colors[0].width = 64u; rp1.colors[0].height = 64u; rp1.colors[0].stride_bytes = 256u;
    rp1.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; rp1.colors[0].layout = A830_LAYOUT_LINEAR;
    rp1.colors[0].load_action = A830_LOAD_ACTION_CLEAR; rp1.colors[0].store_action = A830_STORE_ACTION_DONT_CARE;
    rp1.colors[0].sample_count = 1u;
    const float clearRgba1[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    std::memcpy(rp1.colors[0].clear_value, clearRgba1, sizeof(clearRgba1));
    rp1.has_depth_stencil = 1u;
    rp1.depth_stencil.va = 0x81100000ULL; rp1.depth_stencil.size_bytes = 64u * 256u;
    rp1.depth_stencil.width = 64u; rp1.depth_stencil.height = 64u; rp1.depth_stencil.stride_bytes = 256u;
    rp1.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT; rp1.depth_stencil.layout = A830_LAYOUT_LINEAR;
    rp1.depth_stencil.load_action = A830_LOAD_ACTION_CLEAR; rp1.depth_stencil.store_action = A830_STORE_ACTION_STORE;
    rp1.depth_stencil.sample_count = 1u;
    rp1.depth_stencil.flags = A830_ATT_FLAG_HAS_SEPARATE_STENCIL;
    const float clearDepth = 1.0f;
    std::memcpy(&rp1.depth_stencil.clear_value[0], &clearDepth, 4u);
    rp1.stencil_clear_value = 0x5Au;

    A830RenderPassAttachmentDesc sepSt{};
    sepSt.va = 0x81200000ULL; sepSt.size_bytes = 64u * 64u;
    sepSt.width = 64u; sepSt.height = 64u; sepSt.stride_bytes = 64u;
    sepSt.pixel_format = A830_CB_FMT_STENCIL8; sepSt.layout = A830_LAYOUT_LINEAR;
    sepSt.load_action = A830_LOAD_ACTION_CLEAR; sepSt.store_action = A830_STORE_ACTION_DONT_CARE;
    sepSt.sample_count = 1u;

    A830ViewportScissorPayload vp1{};
    vp1.origin_x = 1.0f; vp1.origin_y = 2.0f; vp1.width = 62.0f; vp1.height = 60.0f; vp1.zfar = 1.0f;
    vp1.scissor_x = 0u; vp1.scissor_y = 0u; vp1.scissor_w = 64u; vp1.scissor_h = 64u; vp1.viewport_count = 1u;

    A830DepthStencilPayload ds1{};
    ds1.depth_test_enable = 1u; ds1.depth_write_enable = 1u; ds1.depth_compare_func = A830_CB_COMPARE_LESS;
    ds1.stencil_enable = 1u;
    ds1.stencil_front_word = a830::pm4::packNmStencilWord(A830_CB_COMPARE_ALWAYS, 0u, 2u, 0u);
    ds1.stencil_back_word = a830::pm4::packNmStencilWord(A830_CB_COMPARE_EQUAL, 0u, 0u, 0u);
    ds1.stencil_read_write_mask = 0xFFFFFFFFu;
    ds1.stencil_ref = 0x3412u;

    A830VertexInputPayload vi1{};
    vi1.binding_count = 1u; vi1.attr_count = 1u;
    vi1.bindings[0].va = 0x81300000ULL; vi1.bindings[0].size_bytes = 4096u; vi1.bindings[0].stride = 16u;
    vi1.attrs[0].buffer_index = 0u; vi1.attrs[0].offset = 0u;
    vi1.attrs[0].vertex_format = A830_VTX_FMT_FLOAT4; vi1.attrs[0].dst_regid = (0u) | (0xFu << 8u);

    A830RenderPassBeginPayload rp2{};
    rp2.color_count = 2u; rp2.render_width = 1206u; rp2.render_height = 2622u; rp2.sample_count = 1u;
    rp2.render_mode = A830_RENDER_MODE_GMEM;
    rp2.colors[0].va = 0x83000000ULL; rp2.colors[0].size_bytes = 4864ULL * 2624ULL;
    rp2.colors[0].width = 1206u; rp2.colors[0].height = 2622u; rp2.colors[0].stride_bytes = 4864u;
    rp2.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; rp2.colors[0].layout = A830_LAYOUT_LINEAR;
    rp2.colors[0].load_action = A830_LOAD_ACTION_LOAD; rp2.colors[0].store_action = A830_STORE_ACTION_STORE;
    rp2.colors[0].sample_count = 1u;
    rp2.colors[1].va = 0ULL; rp2.colors[1].width = 1206u; rp2.colors[1].height = 2622u;
    rp2.colors[1].pixel_format = A830_CB_FMT_RGBA16_FLOAT; rp2.colors[1].layout = A830_LAYOUT_LINEAR;
    rp2.colors[1].load_action = A830_LOAD_ACTION_DONT_CARE; rp2.colors[1].store_action = A830_STORE_ACTION_DONT_CARE;
    rp2.colors[1].sample_count = 1u; rp2.colors[1].flags = A830_ATT_FLAG_MEMORYLESS;
    A830ViewportScissorPayload vp2{};
    vp2.width = 1206.0f; vp2.height = 2622.0f; vp2.zfar = 1.0f;
    vp2.scissor_x = 100u; vp2.scissor_y = 200u; vp2.scissor_w = 230u; vp2.scissor_h = 230u;
    vp2.viewport_count = 1u;

    // MSAA 4x pass with resolve target
    A830RenderPassBeginPayload rpMsaa{};
    rpMsaa.color_count = 1u; rpMsaa.render_width = 128u; rpMsaa.render_height = 128u; rpMsaa.sample_count = 4u;
    rpMsaa.render_mode = A830_RENDER_MODE_GMEM;
    rpMsaa.colors[0].va = 0ULL; rpMsaa.colors[0].width = 128u; rpMsaa.colors[0].height = 128u;
    rpMsaa.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; rpMsaa.colors[0].layout = A830_LAYOUT_LINEAR;
    rpMsaa.colors[0].load_action = A830_LOAD_ACTION_CLEAR;
    rpMsaa.colors[0].store_action = A830_STORE_ACTION_MULTISAMPLE_RESOLVE;
    rpMsaa.colors[0].sample_count = 4u;
    rpMsaa.colors[0].flags = A830_ATT_FLAG_MEMORYLESS | A830_ATT_FLAG_HAS_RESOLVE_TARGET;
    A830RenderPassAttachmentDesc resolve0{};
    resolve0.va = 0x83500000ULL; resolve0.size_bytes = 128u * 512u;
    resolve0.width = 128u; resolve0.height = 128u; resolve0.stride_bytes = 512u;
    resolve0.pixel_format = A830_CB_FMT_BGRA8_UNORM; resolve0.layout = A830_LAYOUT_LINEAR;
    resolve0.sample_count = 1u;
    A830ViewportScissorPayload vpMsaa{};
    vpMsaa.width = 128.0f; vpMsaa.height = 128.0f; vpMsaa.zfar = 1.0f;
    vpMsaa.scissor_w = 128u; vpMsaa.scissor_h = 128u; vpMsaa.viewport_count = 1u;

    A830BufferTextureCopyPayload b2t{};
    b2t.buf_va = 0x86000000ULL; b2t.tex_va = 0x86100000ULL; b2t.tex_size_bytes = 64u * 256u;
    b2t.buf_bytes_per_row = 256u; b2t.tex_bytes_per_row = 256u;
    b2t.tex_width = 64u; b2t.tex_height = 64u;
    b2t.copy_width = 32u; b2t.copy_height = 32u;
    b2t.pixel_format = A830_CB_FMT_BGRA8_UNORM; b2t.tex_layout = A830_LAYOUT_LINEAR;

    A830BufferTextureCopyPayload t2b = b2t;
    t2b.buf_va = 0x86200000ULL;

    A830MipmapGenPayload mip{};
    mip.base_va = 0x86300000ULL; mip.total_size_bytes = 65536u;
    mip.width0 = 64u; mip.height0 = 64u; mip.pitch0 = 256u;
    mip.pixel_format = A830_CB_FMT_BGRA8_UNORM; mip.layout = A830_LAYOUT_LINEAR;
    mip.mip_levels = 4u; mip.array_layers = 1u; mip.pitchalign_shift = 6u;

    const float clearTexRgba[4] = { 0.1f, 0.2f, 0.3f, 1.0f };

    // Build identical stream with BOTH A830Pm4BatchBuilder and A830TypedBatch.
    a830::pm4::A830Pm4BatchBuilder ref;
    ref.reset(1ULL, 9001ULL, true);
    a830::pm4::A830TypedBatch typed;
    typed.reset(1ULL, 9001ULL, true);

    // Pass 1 (SYSMEM + Depth + SepStencil + all render states + all 4 draw kinds + in-pass barrier + mutation)
    const size_t refP1Idx = ref.commandCount();
    ref.beginRenderPass(rp1, nullptr, 0u, &sepSt);
    const uint32_t p1 = typed.beginRenderPass(rp1, nullptr, 0u, &sepSt);

    ref.bindRenderPipeline(pipePlain);
    typed.bindRenderPipeline(&pipePlain);
    ref.setViewportScissor(vp1);
    typed.setViewportScissor(vp1);
    ref.setDepthStencilState(ds1);
    typed.setDepthStencilState(ds1);
    A830DepthStencilPayload ds1Ref = ds1;
    ds1Ref.stencil_ref = 0x7799u;
    ref.setDepthStencilState(ds1Ref);
    typed.setStencilRef(0x99u, 0x77u);
    ref.setBlendColor(0.2f, 0.4f, 0.6f, 0.8f);
    typed.setBlendColor(0.2f, 0.4f, 0.6f, 0.8f);
    ref.setCullAndFrontFace(2u, true, 1.5f, 2.0f, 0.25f, true, false, true);
    typed.setCullAndFrontFace(2u, true, 1.5f, 2.0f, 0.25f, true, false, true);
    {
        A830CommandRecord dbRec{};
        dbRec.opcode = A830_CMD_SET_DEPTH_BIAS;
        dbRec.flags = A830_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        const float b0 = 0.5f, s0 = 1.0f, c0 = 0.0f;
        uint32_t bu = 0u, su = 0u, cu = 0u;
        std::memcpy(&bu, &b0, 4u); std::memcpy(&su, &s0, 4u); std::memcpy(&cu, &c0, 4u);
        dbRec.inline_args[0] = static_cast<uint64_t>(bu) | (static_cast<uint64_t>(su) << 32u);
        dbRec.inline_args[1] = static_cast<uint64_t>(cu);
        dbRec.inline_args[2] = A830_DEPTH_BIAS_FLAG_POLY_OFFSET_EN;
        ref.appendRawCommand(dbRec);
        typed.setDepthBias(0.5f, 1.0f, 0.0f, false);
    }
    ref.setVertexBuffers(vi1);
    typed.setVertexBuffers(vi1);
    ref.setGraphicsBindless(0u, 0x81400000ULL, false);
    typed.setGraphicsBindless(0u, 0x81400000ULL, false);
    ref.setGraphicsBindless(1u, 0x81410000ULL, true);
    typed.setGraphicsBindless(1u, 0x81410000ULL, true);
    ref.setGraphicsConstants(0u, 0u, immVsWords, 8u);
    typed.setGraphicsConstantsRef(0u, 0u, immVsWords, 8u);
    ref.setGraphicsConstants(4u, 1u, copyFsWords, 5u);
    typed.setGraphicsConstantsCopy(4u, 1u, copyFsWords, 5u);
    {
        A830CommandRecord indC{};
        indC.opcode = A830_CMD_SET_GRAPHICS_CONSTANTS;
        indC.flags = A830_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        indC.inline_args[0] = 0u; indC.inline_args[1] = 4u;
        indC.inline_args[2] = 0x81500000ULL; indC.inline_args[3] = 4u;
        ref.appendRawCommand(indC);
        typed.setGraphicsConstantsIndirect(0u, 4u, 0x81500000ULL, 4u);
    }
    ref.setShaderUbo(0u, 0u, 0x81600000ULL, 256u);
    typed.setShaderUbo(0u, 0u, 0x81600000ULL, 256u);
    ref.setShaderUbo(4u, 1u, 0x81610000ULL, 512u);
    typed.setShaderUbo(4u, 1u, 0x81610000ULL, 512u);

    ref.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    typed.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    ref.drawIndexedPrimitives(0x81700000ULL, 1024u, A830_CB_PRIM_TRIANGLE_STRIP, A830_INDEX_TYPE_UINT16,
                              6u, 1u, 0, 0u, A830_CB_PRIM_RESTART_FLAG_CUSTOM_INDEX, 0xFFFFu);
    typed.drawIndexedPrimitives(0x81700000ULL, 1024u, A830_CB_PRIM_TRIANGLE_STRIP, A830_INDEX_TYPE_UINT16,
                                6u, 1u, 0, 0u, A830_CB_PRIM_RESTART_FLAG_CUSTOM_INDEX, 0xFFFFu);
    ref.barrier(0xFu);
    typed.barrier(0xFu);
    ref.drawPrimitivesIndirect(0x81800000ULL, A830_CB_PRIM_TRIANGLE_LIST, 2u, 16u);
    typed.drawPrimitivesIndirect(0x81800000ULL, A830_CB_PRIM_TRIANGLE_LIST, 2u, 16u);
    ref.drawIndexedPrimitivesIndirect(0x81700000ULL, 1024u, 0x81810000ULL,
                                      A830_CB_PRIM_TRIANGLE_LIST, A830_INDEX_TYPE_UINT32,
                                      1u, 20u, A830_CB_PRIM_RESTART_FLAG_DISABLE, 0u);
    typed.drawIndexedPrimitivesIndirect(0x81700000ULL, 1024u, 0x81810000ULL,
                                        A830_CB_PRIM_TRIANGLE_LIST, A830_INDEX_TYPE_UINT32,
                                        1u, 20u, A830_CB_PRIM_RESTART_FLAG_DISABLE, 0u);

    // Mutate pass 1 in place (store actions + pre-pass barrier)
    rp1.colors[0].store_action = A830_STORE_ACTION_STORE;
    sepSt.store_action = A830_STORE_ACTION_STORE;
    ref.updateRenderPassBegin(rp1);
    ref.updateRenderPassSepStencil(sepSt);
    ref.insertPrePassRbToTpl1Barrier(refP1Idx, true);
    ref.endRenderPass();
    auto &p1Mut = typed.renderPassMut(p1);
    p1Mut.rp.colors[0].store_action = A830_STORE_ACTION_STORE;
    p1Mut.sepStencil.store_action = A830_STORE_ACTION_STORE;
    typed.insertPrePassRbToTpl1BarrierForPass(p1, true);
    assert(p1Mut.drawCount == 4u);
    typed.endRenderPass(p1);

    // Record subrange start for flushBatchRange parity check
    const uint32_t subBegin = static_cast<uint32_t>(typed.commandCount());
    assert(subBegin == static_cast<uint32_t>(ref.commandCount()));

    // Pass 2: GMEM 4-tile IB2 + fb_fetch + PSO switch
    ref.beginRenderPass(rp2);
    const uint32_t p2 = typed.beginRenderPass(rp2);
    ref.bindRenderPipeline(pipeFb);
    typed.bindRenderPipeline(&pipeFb);
    ref.setViewportScissor(vp2);
    typed.setViewportScissor(vp2);
    ref.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    typed.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    ref.bindRenderPipeline(pipeAlt);
    typed.bindRenderPipeline(&pipeAlt);
    ref.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    typed.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    assert(typed.renderPass(p2).drawCount == 2u);
    ref.endRenderPass();
    typed.endRenderPass(p2);

    // Pass 2b: MSAA 4x resolve pass
    ref.beginRenderPass(rpMsaa, &resolve0, 1u);
    const uint32_t pMsaa = typed.beginRenderPass(rpMsaa, &resolve0, 1u);
    ref.bindRenderPipeline(pipePlain);
    typed.bindRenderPipeline(&pipePlain);
    ref.setViewportScissor(vpMsaa);
    typed.setViewportScissor(vpMsaa);
    ref.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    typed.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
    ref.endRenderPass();
    typed.endRenderPass(pMsaa);

    // Blits + barriers
    ref.blitFillBuffer(0x86400000ULL, 1024u, 0xABu);
    typed.blitFillBuffer(0x86400000ULL, 1024u, 0xABu);
    ref.blitCopyBuffer(0x86400000ULL, 0x86410000ULL, 1024u);
    typed.blitCopyBuffer(0x86400000ULL, 0x86410000ULL, 1024u);
    ref.blitClearTexture(0x86500000ULL, 64u, 64u, 256u, A830_CB_FMT_BGRA8_UNORM, A830_LAYOUT_LINEAR, clearTexRgba);
    typed.blitClearTexture(0x86500000ULL, 64u, 64u, 256u, A830_CB_FMT_BGRA8_UNORM, A830_LAYOUT_LINEAR, clearTexRgba);
    ref.blitCopyTexture(0x81000000ULL, 0x82000000ULL, 64u, 64u, 256u, 256u,
                        A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM);
    typed.blitCopyTexture(0x81000000ULL, 0x82000000ULL, 64u, 64u, 256u, 256u,
                          A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM);
    ref.blitCopyTextureRect(0x81000000ULL, 0x82000000ULL, 4u, 4u, 64u, 64u, 8u, 8u, 64u, 64u, 16u, 16u,
                            256u, 256u, A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM,
                            A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR);
    typed.blitCopyTextureRect(0x81000000ULL, 0x82000000ULL, 4u, 4u, 64u, 64u, 8u, 8u, 64u, 64u, 16u, 16u,
                              256u, 256u, A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM,
                              A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR);
    ref.blitCopyTextureRotated(0x81000000ULL, 0x82000000ULL, 0u, 0u, 64u, 64u, 64u, 64u,
                               0u, 0u, 64u, 64u, 64u, 64u, 256u, 256u,
                               A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM,
                               A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR, 1u);
    typed.blitCopyTextureRotated(0x81000000ULL, 0x82000000ULL, 0u, 0u, 64u, 64u, 64u, 64u,
                                 0u, 0u, 64u, 64u, 64u, 64u, 256u, 256u,
                                 A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM,
                                 A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR, 1u);
    ref.blitCopyBufferToTexture(b2t);
    typed.blitCopyBufferToTexture(b2t);
    ref.blitCopyTextureToBuffer(t2b);
    typed.blitCopyTextureToBuffer(t2b);
    ref.blitGenerateMipmaps(mip);
    typed.blitGenerateMipmaps(mip);
    ref.barrierRbToTpl1(true);
    typed.barrierRbToTpl1(true);
    const uint32_t subEnd = static_cast<uint32_t>(typed.commandCount());

    // Extra SYSMEM Turbo passes to force segment splitting
    for (uint32_t pi = 0u; pi < 5u; ++pi) {
        A830RenderPassBeginPayload rpn = rp1;
        rpn.has_depth_stencil = 0u;
        rpn.depth_stencil = A830RenderPassAttachmentDesc{};
        rpn.colors[0].va = 0x82000000ULL;
        rpn.colors[0].load_action = A830_LOAD_ACTION_LOAD;
        rpn.colors[0].store_action = A830_STORE_ACTION_STORE;
        ref.beginRenderPass(rpn);
        const uint32_t p = typed.beginRenderPass(rpn);
        ref.bindRenderPipeline(pipePlain);
        typed.bindRenderPipeline(&pipePlain);
        ref.setViewportScissor(vp1);
        typed.setViewportScissor(vp1);
        ref.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        typed.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        ref.endRenderPass();
        typed.endRenderPass(p);
    }

    // Timestamp + Fences + Present
    ref.writeTimestamp(0x87000000ULL);
    typed.writeTimestamp(0x87000000ULL);
    ref.waitFence(0ULL, 0ULL);
    typed.waitFence(0ULL, 0ULL);
    ref.waitFence(0x87000100ULL, 7ULL);
    typed.waitFence(0x87000100ULL, 7ULL);
    ref.signalFence(0x87000100ULL, 8ULL);
    typed.signalFence(0x87000100ULL, 8ULL);
    {
        A830CommandRecord pr{};
        pr.opcode = A830_CMD_PRESENT_SCANOUT;
        pr.flags = A830_CMD_FLAG_SAFE_SPLIT_POINT;
        ref.appendRawCommand(pr);
        typed.presentScanout();
    }

    A830Pm4EmitConfig cfg{};
    cfg.max_dwords_per_ib  = 3072u;
    cfg.max_bo_refs_per_ib = 512u;
    cfg.max_relocs_per_ib  = 512u;
    cfg.max_segments       = 16u;
    cfg.chip_id            = A830_ADRENO830_CHIP_ID;
    cfg.flags              = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    auto compareSinks = [](const char *label, const MockArenaSink &a, const MockArenaSink &b) {
        assert(a.segs.size() == b.segs.size());
        for (size_t s = 0u; s < a.segs.size(); ++s) {
            if (a.segs[s].flags != b.segs[s].flags || a.segs[s].cnt != b.segs[s].cnt) {
                std::fprintf(stderr, "%s SEG MISMATCH s=%zu flags=%u/%u cnt=%u/%u\n",
                             label, s, a.segs[s].flags, b.segs[s].flags, a.segs[s].cnt, b.segs[s].cnt);
                assert(false);
            }
            for (uint32_t w = 0u; w < a.segs[s].cnt; ++w) {
                const uint32_t va = a.ib1Backing[a.segs[s].off + w];
                const uint32_t vb = b.ib1Backing[b.segs[s].off + w];
                if (va != vb) {
                    std::fprintf(stderr, "%s IB1 MISMATCH seg=%zu word=%u a=0x%08x b=0x%08x\n",
                                 label, s, w, va, vb);
                    assert(false);
                }
            }
        }
        assert(a.ib2Cursor == b.ib2Cursor);
        for (uint32_t w = 0u; w < a.ib2Cursor; ++w) {
            if (a.ib2Backing[w] != b.ib2Backing[w]) {
                std::fprintf(stderr, "%s IB2 MISMATCH word=%u a=0x%08x b=0x%08x\n",
                             label, w, a.ib2Backing[w], b.ib2Backing[w]);
                assert(false);
            }
        }
    };

    MockArenaSink sRef{}, sTyped{}, sSer{};
    sRef.ib1Base = sTyped.ib1Base = sSer.ib1Base = kMockIb1Base;
    sRef.ib2Base = sTyped.ib2Base = sSer.ib2Base = kMockIb2Base;
    sRef.reset(cfg.max_dwords_per_ib);
    sTyped.reset(cfg.max_dwords_per_ib);
    sSer.reset(cfg.max_dwords_per_ib);
    A830Pm4OutputSink sink{ nullptr, &MockArenaSink::allocIb1, &MockArenaSink::commitIb1,
                            &MockArenaSink::allocIb2, &MockArenaSink::commitIb2 };

    uint32_t refSegs = 0u, typedSegs = 0u, serSegs = 0u;
    sink.user_ctx = &sRef;
    {
        const A830EmitStatus st = a830_pm4_emit_records_to_sink(
            ref.commandsData(), static_cast<uint32_t>(ref.commandCount()),
            ref.payloadData(), static_cast<uint32_t>(ref.payloadBytes()),
            ref.batchFlags(), ref.batchId(), ref.asGen(), &cfg, &sink, &refSegs);
        if (st != A830_EMIT_OK) {
            char site[192]{}; uint32_t fci = 0u, fop = 0u;
            a830_pm4_take_last_failure(site, sizeof(site), &fci, &fop);
            std::fprintf(stderr, "REF EMIT FAIL st=%d site=%s ci=%u op=%u\n", (int)st, site, fci, fop);
            assert(false);
        }
    }
    assert(refSegs >= 2u);
    assert(sRef.ib2Cursor > 128u);

    sink.user_ctx = &sTyped;
    assert(a830_pm4_emit_typed_batch_to_sink(
               typed, typed.asGen(), &cfg, &sink, &typedSegs) == A830_EMIT_OK);
    assert(typedSegs == refSegs);
    compareSinks("typed-vs-ref", sTyped, sRef);

    a830::pm4::A830Pm4BatchBuilder roundtrip;
    a830::pm4::a830SerializeTypedBatchToBatchBuilder(typed, roundtrip);
    sink.user_ctx = &sSer;
    assert(a830_pm4_emit_records_to_sink(
               roundtrip.commandsData(), static_cast<uint32_t>(roundtrip.commandCount()),
               roundtrip.payloadData(), static_cast<uint32_t>(roundtrip.payloadBytes()),
               roundtrip.batchFlags(), roundtrip.batchId(), roundtrip.asGen(), &cfg, &sink, &serSegs) == A830_EMIT_OK);
    assert(serSegs == refSegs);
    compareSinks("serialized-vs-ref", sSer, sRef);

    // Subrange flush parity check (Pass 2 + MSAA + Blits slice)
    sRef.reset(cfg.max_dwords_per_ib);
    sTyped.reset(cfg.max_dwords_per_ib);
    sink.user_ctx = &sRef;
    assert(a830_pm4_emit_records_to_sink(
               ref.commandsData() + subBegin, subEnd - subBegin,
               ref.payloadData(), static_cast<uint32_t>(ref.payloadBytes()),
               ref.batchFlags(), ref.batchId(), ref.asGen(), &cfg, &sink, &refSegs) == A830_EMIT_OK);
    sink.user_ctx = &sTyped;
    assert(a830_pm4_emit_typed_batch_to_sink(
               typed, subBegin, subEnd, typed.asGen(), &cfg, &sink, &typedSegs) == A830_EMIT_OK);
    assert(typedSegs == refSegs);
    compareSinks("subrange-vs-ref", sTyped, sRef);

    // Direct fence helper checks (wait null, wait 32b, signal 64b, fail-fast wait >32b)
    MockArenaSink sFence{};
    sFence.ib1Base = kMockIb1Base;
    sFence.reset(64u);
    sink.user_ctx = &sFence;
    assert(a830_pm4_emit_fence_direct_to_sink(1, 0ULL, 0ULL, &sink) == A830_EMIT_OK);
    assert(a830_pm4_emit_fence_direct_to_sink(1, 0x87000100ULL, 42u, &sink) == A830_EMIT_OK);
    assert(a830_pm4_emit_fence_direct_to_sink(0, 0x87000100ULL, 0x10000002BULL, &sink) == A830_EMIT_OK);
    assert(a830_pm4_emit_fence_direct_to_sink(1, 0x87000100ULL, 0x100000000ULL, &sink) == A830_EMIT_ERR_UNSUPPORTED_FEATURE);
    assert(sFence.segs.size() == 3u);
    // Seg 1 must start with CP_WAIT_REG_MEM (0x3C) and contain target va/val.
    assert((sFence.ib1Backing[sFence.segs[1].off] >> 16u & 0x7Fu) == A830_CP_WAIT_REG_MEM);
    assert(sFence.ib1Backing[sFence.segs[1].off + 2u] == 0x87000100u);
    assert(sFence.ib1Backing[sFence.segs[1].off + 4u] == 42u);
    // Seg 2 must end with CP_MEM_WRITE + CP_WAIT_MEM_WRITES.
    const uint32_t s2off = sFence.segs[2].off, s2cnt = sFence.segs[2].cnt;
    assert((sFence.ib1Backing[s2off + s2cnt - 1u] >> 16u & 0x7Fu) == A830_CP_WAIT_MEM_WRITES);
    assert((sFence.ib1Backing[s2off + s2cnt - 6u] >> 16u & 0x7Fu) == A830_CP_MEM_WRITE);
    assert(sFence.ib1Backing[s2off + s2cnt - 3u] == 0x0000002Bu);
    assert(sFence.ib1Backing[s2off + s2cnt - 2u] == 0x00000001u);

    // Steady-state clear() keeps capacity
    typed.clear();
    assert(typed.empty() && typed.passCount() == 0u);

    std::printf("  [PASS] test_typed_batch_bit_exact_equivalence (sizeofCmd=%zuB, segs=%u, ib2=%u dw, roundtrip+subrange+fence 100%% bit-exact!)\n",
                sizeof(a830::pm4::A830TypedCmd), typedSegs, sTyped.ib2Cursor);
}

void test_metal_default_winding_cw_and_cull() {
    auto find_last_reg = [](const uint32_t *words, uint32_t count, uint32_t target, uint32_t *out) -> bool {
        bool found = false;
        uint32_t i = 0u;
        while (i < count) {
            const uint32_t hdr = words[i];
            if ((hdr >> 28) == 4u) {
                const uint32_t reg = (hdr >> 8) & 0x3FFFFu;
                const uint32_t cnt = hdr & 0x7Fu;
                if (target >= reg && target < reg + cnt && i + 1u + (target - reg) < count) {
                    *out = words[i + 1u + (target - reg)];
                    found = true;
                }
                i += 1u + cnt;
            } else if ((hdr >> 28) == 7u) {
                i += 1u + (hdr & 0x7FFFu);
            } else {
                ++i;
            }
        }
        return found;
    };

    struct SimpleArenaSink {
        std::vector<uint32_t> ib1;
        uint32_t cursor = 0u;
        uint32_t used   = 0u;
        void reset() {
            ib1.assign(16384u, 0xDEADBEEFu);
            cursor = 0u;
            used   = 0u;
        }
        static uint32_t *allocIb1(void *u, uint32_t minDw, uint32_t *outCap, uint64_t *outIova) {
            auto *s = static_cast<SimpleArenaSink *>(u);
            s->cursor = (s->cursor + 15u) & ~15u;
            const uint32_t cap = std::max<uint32_t>(minDw, 8192u);
            assert(s->cursor + cap <= s->ib1.size());
            *outCap  = cap;
            *outIova = 0x88000000ULL + static_cast<uint64_t>(s->cursor) * 4ULL;
            return s->ib1.data() + s->cursor;
        }
        static int commitIb1(void *u, uint32_t *, uint64_t, uint32_t usedDw, uint32_t) {
            auto *s = static_cast<SimpleArenaSink *>(u);
            assert(usedDw > 0u);
            s->used = usedDw;
            s->cursor += (usedDw + 15u) & ~15u;
            return 0;
        }
    };

    A830AirReflection vs{}, fs{};
    vs.instrlen_blocks = 1u; vs.constlen_vec4s = 4u; vs.full_reg_footprint = 4u;
    vs.branchstack = 2u; vs.vs_vertex_id_regid = 0u;
    vs.vs_instance_id_regid = A830_AIR_INVALID_REGID; vs.vs_pos_regid = 0u;
    fs.instrlen_blocks = 1u; fs.constlen_vec4s = 4u; fs.full_reg_footprint = 4u;
    fs.branchstack = 2u; fs.fs_mrt_regid[0] = 0u; fs.fs_mrt_written_mask = 1u;
    fs.fs_depth_regid = A830_AIR_INVALID_REGID; fs.fs_smask_out_regid = A830_AIR_INVALID_REGID;
    fs.fs_face_regid = A830_AIR_INVALID_REGID; fs.fs_sample_id_regid = A830_AIR_INVALID_REGID;
    fs.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID;
    fs.fs_coord_xy_regid = A830_AIR_INVALID_REGID; fs.fs_coord_zw_regid = A830_AIR_INVALID_REGID;
    fs.fs_stencilref_regid = A830_AIR_INVALID_REGID;
    for (int k = 0; k < 7; ++k) fs.fs_ij_regid[k] = A830_AIR_INVALID_REGID;

    A830AirVsFsLinkage link{};
    link.stride_in_vpc = 4u; link.pos_loc = 0u;
    link.psize_loc = 0xFFu; link.layer_loc = 0xFFu; link.viewport_loc = 0xFFu;
    link.primid_loc = 0xFFu; link.viewid_loc = 0xFFu;
    link.clip_dist_03_loc = 0xFFu; link.clip_dist_47_loc = 0xFFu;
    link.vs_out_count = 1u; link.sp_out_reg_count = 1u; link.sp_vpc_dst_count = 1u;
    link.vs_out_reg[0] = 0u | (0xFu << 8); link.vs_vpc_dst[0] = 0u;

    const auto pipe = a830::pm4::buildNmRenderPipelineBundle(
        0x84000000ULL, vs, 0x84001000ULL, &fs, &link, 1u, 1u, nullptr);
    assert(pipe.pl.front_facing_cw == 1u);
    assert(pipe.pl.cull_mode == A830_CB_CULL_NONE);

    A830RenderPassBeginPayload rp{};
    rp.color_count            = 1u;
    rp.render_width           = 64u;
    rp.render_height          = 64u;
    rp.sample_count           = 1u;
    rp.render_mode            = A830_RENDER_MODE_SYSMEM;
    rp.colors[0].va           = 0x83000000ULL;
    rp.colors[0].size_bytes   = 64ULL * 64ULL * 4ULL;
    rp.colors[0].width        = 64u;
    rp.colors[0].height       = 64u;
    rp.colors[0].stride_bytes = 256u;
    rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
    rp.colors[0].layout       = A830_LAYOUT_LINEAR;
    rp.colors[0].load_action  = A830_LOAD_ACTION_CLEAR;
    rp.colors[0].store_action = A830_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 1u;

    A830ViewportScissorPayload vp{};
    vp.width = 64.0f; vp.height = 64.0f; vp.znear = 0.0f; vp.zfar = 1.0f;
    vp.scissor_w = 64u; vp.scissor_h = 64u; vp.viewport_count = 1u;

    A830Pm4EmitConfig cfg{};
    cfg.max_dwords_per_ib  = 8192u;
    cfg.max_bo_refs_per_ib = 512u;

    struct Case {
        const char *name;
        bool        callSetCull;
        uint32_t    cullMode;
        bool        frontCw;
        uint32_t    expectLow3; // bit0=CULL_FRONT, bit1=CULL_BACK, bit2=FRONT_CW
    };
    const Case kCases[] = {
        { "default-CW-no-cull",          false, A830_CB_CULL_NONE,  true,  0x4u },
        { "default-CW-cull-front",       true,  A830_CB_CULL_FRONT, true,  0x5u }, // MercuryPosterExtension rasterizeBackground
        { "CW-cull-back",                true,  A830_CB_CULL_BACK,  true,  0x6u },
        { "explicit-CCW-no-cull",        true,  A830_CB_CULL_NONE,  false, 0x0u },
        { "explicit-CCW-cull-front",     true,  A830_CB_CULL_FRONT, false, 0x1u },
    };

    for (const Case &tc : kCases) {
        a830::pm4::A830Pm4BatchBuilder bb;
        bb.reset(1ULL, 500ULL, false);
        bb.beginRenderPass(rp);
        bb.bindRenderPipeline(pipe);
        bb.setViewportScissor(vp);
        if (tc.callSetCull) {
            bb.setCullAndFrontFace(tc.cullMode, tc.frontCw);
        }
        bb.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        bb.endRenderPass();

        a830::pm4::A830TypedBatch tb;
        tb.reset(1ULL, 500ULL, false);
        tb.beginRenderPass(rp);
        tb.bindRenderPipeline(&pipe);
        tb.setViewportScissor(vp);
        if (tc.callSetCull) {
            tb.setCullAndFrontFace(tc.cullMode, tc.frontCw);
        }
        tb.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        tb.endRenderPass();

        SimpleArenaSink sBb{}, sTb{};
        sBb.reset();
        sTb.reset();
        uint32_t segBb = 0u, segTb = 0u;
        A830Pm4OutputSink sink{};
        sink.alloc_ib1  = SimpleArenaSink::allocIb1;
        sink.commit_ib1 = SimpleArenaSink::commitIb1;

        sink.user_ctx = &sBb;
        assert(a830_pm4_emit_records_to_sink(
                   bb.commandsData(), static_cast<uint32_t>(bb.commandCount()),
                   bb.payloadData(), static_cast<uint32_t>(bb.payloadBytes()),
                   bb.batchFlags(), bb.batchId(), bb.asGen(), &cfg, &sink, &segBb) == A830_EMIT_OK);
        sink.user_ctx = &sTb;
        assert(a830_pm4_emit_typed_batch_to_sink(
                   tb, tb.asGen(), &cfg, &sink, &segTb) == A830_EMIT_OK);

        assert(segBb == 1u && segTb == 1u);
        assert(sBb.used == sTb.used);
        assert(std::memcmp(sBb.ib1.data(), sTb.ib1.data(),
                           static_cast<size_t>(sBb.used) * sizeof(uint32_t)) == 0);

        uint32_t suCntl = 0u;
        assert(find_last_reg(sBb.ib1.data(), sBb.used, A830_REG_GRAS_SU_CNTL, &suCntl));
        if ((suCntl & 0x7u) != tc.expectLow3) {
            std::fprintf(stderr, "FAIL %s: GRAS_SU_CNTL=0x%x low3=0x%x expect=0x%x\n",
                         tc.name, suCntl, suCntl & 0x7u, tc.expectLow3);
            assert(false);
        }
    }

    std::printf("  [PASS] test_metal_default_winding_cw_and_cull (default=0x4, CW+front=0x5, CW+back=0x6, CCW=0x0/0x1, typed==batch!)\n");
}

void test_per_draw_dirty_mask_delta_emission() {
    auto slice_draws = [](const uint32_t *words, uint32_t count) -> std::vector<std::pair<uint32_t, uint32_t>> {
        std::vector<std::pair<uint32_t, uint32_t>> out;
        uint32_t start = 0u;
        uint32_t i = 0u;
        while (i < count) {
            const uint32_t hdr = words[i];
            if ((hdr >> 28) == 4u) {
                i += 1u + (hdr & 0x7Fu);
            } else if ((hdr >> 28) == 7u) {
                const uint32_t op = (hdr >> 16) & 0x7Fu;
                const uint32_t cnt = hdr & 0x3FFFu;
                const uint32_t next = i + 1u + cnt;
                if (op == A830_CP_DRAW_INDX_OFFSET) {
                    out.push_back({start, next});
                    start = next;
                }
                i = next;
            } else {
                ++i;
            }
        }
        return out;
    };

    auto slice_has_reg = [](const uint32_t *words, uint32_t begin, uint32_t end, uint32_t target, uint32_t *outVal = nullptr) -> bool {
        uint32_t i = begin;
        while (i < end) {
            const uint32_t hdr = words[i];
            if ((hdr >> 28) == 4u) {
                const uint32_t reg = (hdr >> 8) & 0x3FFFFu;
                const uint32_t cnt = hdr & 0x7Fu;
                if (target >= reg && target < reg + cnt && i + 1u + (target - reg) < end) {
                    if (outVal) *outVal = words[i + 1u + (target - reg)];
                    return true;
                }
                i += 1u + cnt;
            } else if ((hdr >> 28) == 7u) {
                i += 1u + (hdr & 0x3FFFu);
            } else {
                ++i;
            }
        }
        return false;
    };

    struct SimpleArenaSink {
        std::vector<uint32_t> ib1;
        std::vector<uint32_t> ib2;
        uint32_t ib1Cur = 0u, ib2Cur = 0u;
        uint32_t ib2Off = 0u, ib2Used = 0u;
        void reset() {
            ib1.assign(65536u, 0xDEADBEEFu);
            ib2.assign(65536u, 0xCAFEBABEu);
            ib1Cur = ib2Cur = ib2Off = ib2Used = 0u;
        }
        static uint32_t *allocIb1(void *u, uint32_t minDw, uint32_t *outCap, uint64_t *outIova) {
            auto *s = static_cast<SimpleArenaSink *>(u);
            s->ib1Cur = (s->ib1Cur + 15u) & ~15u;
            const uint32_t cap = std::max<uint32_t>(minDw, 32768u);
            assert(s->ib1Cur + cap <= s->ib1.size());
            *outCap = cap;
            *outIova = 0x88000000ULL + static_cast<uint64_t>(s->ib1Cur) * 4ULL;
            return s->ib1.data() + s->ib1Cur;
        }
        static int commitIb1(void *u, uint32_t *, uint64_t, uint32_t usedDw, uint32_t) {
            auto *s = static_cast<SimpleArenaSink *>(u);
            s->ib1Cur += (usedDw + 15u) & ~15u;
            return 0;
        }
        static uint32_t *allocIb2(void *u, uint32_t minDw, uint32_t *outCap, uint64_t *outIova) {
            auto *s = static_cast<SimpleArenaSink *>(u);
            s->ib2Cur = (s->ib2Cur + 15u) & ~15u;
            const uint32_t cap = std::max<uint32_t>(minDw, 16384u);
            assert(s->ib2Cur + cap <= s->ib2.size());
            *outCap = cap;
            *outIova = 0x98000000ULL + static_cast<uint64_t>(s->ib2Cur) * 4ULL;
            return s->ib2.data() + s->ib2Cur;
        }
        static int commitIb2(void *u, uint32_t *ptr, uint64_t, uint32_t usedDw) {
            auto *s = static_cast<SimpleArenaSink *>(u);
            s->ib2Off = static_cast<uint32_t>(ptr - s->ib2.data());
            s->ib2Used = usedDw;
            s->ib2Cur += (usedDw + 15u) & ~15u;
            return 0;
        }
    };

    // Shared 1206x2622 GMEM pass with Color + Depth + Stencil so IB2 records all draw state.
    A830RenderPassBeginPayload rp{};
    rp.color_count              = 1u;
    rp.render_width             = 1206u;
    rp.render_height            = 2622u;
    rp.sample_count             = 1u;
    rp.render_mode              = A830_RENDER_MODE_GMEM;
    rp.colors[0].va             = 0x83000000ULL;
    rp.colors[0].size_bytes     = 4864ULL * 2624ULL;
    rp.colors[0].width          = 1206u;
    rp.colors[0].height         = 2622u;
    rp.colors[0].stride_bytes   = 4864u;
    rp.colors[0].pixel_format   = A830_CB_FMT_BGRA8_UNORM;
    rp.colors[0].layout         = A830_LAYOUT_LINEAR;
    rp.colors[0].load_action    = A830_LOAD_ACTION_CLEAR;
    rp.colors[0].store_action   = A830_STORE_ACTION_STORE;
    rp.colors[0].sample_count   = 1u;
    rp.has_depth_stencil        = 1u;
    rp.depth_stencil.va         = 0x85000000ULL;
    rp.depth_stencil.size_bytes = 4864ULL * 2624ULL;
    rp.depth_stencil.width      = 1206u;
    rp.depth_stencil.height     = 2622u;
    rp.depth_stencil.stride_bytes = 4864u;
    rp.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT;
    rp.depth_stencil.layout     = A830_LAYOUT_TILED_6_3;
    rp.depth_stencil.load_action = A830_LOAD_ACTION_CLEAR;
    rp.depth_stencil.store_action = A830_STORE_ACTION_DONT_CARE;
    rp.depth_stencil.sample_count = 1u;
    rp.depth_stencil.flags      = A830_ATT_FLAG_HAS_SEPARATE_STENCIL;
    const float clearDepth = 1.0f;
    std::memcpy(&rp.depth_stencil.clear_value[0], &clearDepth, 4u);
    rp.stencil_clear_value      = 0u;

    A830RenderPassAttachmentDesc sepSt{};
    sepSt.va           = 0x86000000ULL;
    sepSt.size_bytes   = 1280ULL * 2656ULL;
    sepSt.width        = 1206u;
    sepSt.height       = 2622u;
    sepSt.stride_bytes = 1280u;
    sepSt.pixel_format = A830_CB_FMT_STENCIL8;
    sepSt.layout       = A830_LAYOUT_TILED_6_3;
    sepSt.load_action  = A830_LOAD_ACTION_CLEAR;
    sepSt.store_action = A830_STORE_ACTION_DONT_CARE;
    sepSt.sample_count = 1u;

    auto makePipe = [](uint64_t vsVa, uint64_t fsVa, bool fbFetch) {
        A830AirReflection vs{}, fs{};
        vs.instrlen_blocks = 1u; vs.constlen_vec4s = 8u; vs.full_reg_footprint = 4u;
        vs.branchstack = 2u; vs.vs_vertex_id_regid = 0u;
        vs.vs_instance_id_regid = A830_AIR_INVALID_REGID; vs.vs_pos_regid = 0u;
        fs.instrlen_blocks = 1u; fs.constlen_vec4s = 8u; fs.full_reg_footprint = 4u;
        fs.branchstack = 2u; fs.fs_mrt_regid[0] = 0u; fs.fs_mrt_written_mask = 1u;
        fs.fb_fetch_mask = fbFetch ? 1u : 0u;
        fs.fs_depth_regid = A830_AIR_INVALID_REGID; fs.fs_smask_out_regid = A830_AIR_INVALID_REGID;
        fs.fs_face_regid = A830_AIR_INVALID_REGID; fs.fs_sample_id_regid = A830_AIR_INVALID_REGID;
        fs.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID;
        fs.fs_coord_xy_regid = A830_AIR_INVALID_REGID; fs.fs_coord_zw_regid = A830_AIR_INVALID_REGID;
        fs.fs_stencilref_regid = A830_AIR_INVALID_REGID;
        for (int k = 0; k < 7; ++k) fs.fs_ij_regid[k] = A830_AIR_INVALID_REGID;
        A830AirVsFsLinkage link{};
        link.stride_in_vpc = 4u; link.pos_loc = 0u;
        link.psize_loc = 0xFFu; link.layer_loc = 0xFFu; link.viewport_loc = 0xFFu;
        link.primid_loc = 0xFFu; link.viewid_loc = 0xFFu;
        link.clip_dist_03_loc = 0xFFu; link.clip_dist_47_loc = 0xFFu;
        link.vs_out_count = 1u; link.sp_out_reg_count = 1u; link.sp_vpc_dst_count = 1u;
        link.vs_out_reg[0] = 0u | (0xFu << 8); link.vs_vpc_dst[0] = 0u;
        A830RenderPipelineMrtState mrt0{};
        mrt0.pixel_format = A830_CB_FMT_BGRA8_UNORM;
        mrt0.color_write_mask = 0xFu;
        mrt0.blend_enable = 1u;
        mrt0.ps_output_regid = 0u;
        return a830::pm4::buildNmRenderPipelineBundle(vsVa, vs, fsVa, &fs, &link, 1u, 1u, &mrt0);
    };

    const auto pipe1 = makePipe(0x84000000ULL, 0x84001000ULL, false);
    const auto pipe2 = makePipe(0x84002000ULL, 0x84003000ULL, true);

    A830ViewportScissorPayload vp{};
    vp.width = 640.0f; vp.height = 480.0f; vp.znear = 0.0f; vp.zfar = 1.0f;
    vp.scissor_x = 0u; vp.scissor_y = 0u; vp.scissor_w = 640u; vp.scissor_h = 480u;
    vp.viewport_count = 1u;

    A830DepthStencilPayload ds{};
    ds.depth_test_enable = 1u;
    ds.depth_write_enable = 1u;
    ds.depth_compare_func = A830_CB_COMPARE_LESS;
    ds.stencil_enable = 1u;
    ds.stencil_front_word = (A830_CB_COMPARE_ALWAYS) | (1u << 16u);
    ds.stencil_back_word  = (A830_CB_COMPARE_ALWAYS) | (1u << 16u);
    ds.stencil_read_write_mask = 0xFFFFFFFFu;
    ds.stencil_ref = 0x0007u;

    A830VertexInputPayload vi{};
    vi.binding_count = 1u;
    vi.attr_count = 1u;
    vi.bindings[0].va = 0x87000000ULL;
    vi.bindings[0].size_bytes = 4096ULL;
    vi.bindings[0].stride = 16u;
    vi.attrs[0].buffer_index = 0u;
    vi.attrs[0].offset = 0u;
    vi.attrs[0].vertex_format = 30u; // float4
    vi.attrs[0].dst_regid = 0u;

    A830Pm4EmitConfig cfg{};
    cfg.max_dwords_per_ib  = 65536u;
    cfg.max_bo_refs_per_ib = 512u;
    cfg.flags = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    auto runBoth = [&](uint32_t drawCount, bool doToggles, SimpleArenaSink &outSink) {
        a830::pm4::A830Pm4BatchBuilder bb;
        a830::pm4::A830TypedBatch tb;
        bb.reset(1ULL, 600ULL, true);
        tb.reset(1ULL, 600ULL, true);
        bb.beginRenderPass(rp, nullptr, 0u, &sepSt);
        tb.beginRenderPass(rp, nullptr, 0u, &sepSt);
        bb.bindRenderPipeline(pipe1);
        tb.bindRenderPipeline(&pipe1);
        bb.setViewportScissor(vp);
        tb.setViewportScissor(vp);
        bb.setDepthStencilState(ds);
        tb.setDepthStencilState(ds);
        bb.setBlendColor(0.25f, 0.5f, 0.75f, 1.0f);
        tb.setBlendColor(0.25f, 0.5f, 0.75f, 1.0f);
        bb.setVertexBuffers(vi);
        tb.setVertexBuffers(vi);
        if (!doToggles) {
            for (uint32_t d = 0u; d < drawCount; ++d) {
                bb.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, d * 3u, 3u, 1u, 0u);
                tb.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, d * 3u, 3u, 1u, 0u);
            }
        } else {
            auto emitD = [&]() {
                bb.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
                tb.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
            };
            emitD(); // draw 0: baseline all state
            // draw 1: viewport only
            auto vp1 = vp; vp1.origin_x = 16.0f; vp1.origin_y = 8.0f;
            bb.setViewportScissor(vp1); tb.setViewportScissor(vp1);
            emitD();
            // draw 2: viewport negative height flip -> VIEWPORT + RAST (FRONT_CW flip)
            auto vp2 = vp1; vp2.height = -480.0f;
            bb.setViewportScissor(vp2); tb.setViewportScissor(vp2);
            emitD();
            // draw 3: scissor only
            auto vp3 = vp2; vp3.scissor_x = 32u; vp3.scissor_w = 200u;
            bb.setViewportScissor(vp3); tb.setViewportScissor(vp3);
            emitD();
            // draw 4: cull/winding only
            bb.setCullAndFrontFace(A830_CB_CULL_FRONT, true);
            tb.setCullAndFrontFace(A830_CB_CULL_FRONT, true);
            emitD();
            // draw 5: blend color only
            bb.setBlendColor(1.0f, 0.0f, 0.5f, 0.5f);
            tb.setBlendColor(1.0f, 0.0f, 0.5f, 0.5f);
            emitD();
            // draw 6: stencil ref only
            auto ds6 = ds; ds6.stencil_ref = 0x0013u;
            bb.setDepthStencilState(ds6); tb.setDepthStencilState(ds6);
            emitD();
            // draw 7: depth/stencil toggle (depth_write_enable 1->0)
            auto ds7 = ds6; ds7.depth_write_enable = 0u;
            bb.setDepthStencilState(ds7); tb.setDepthStencilState(ds7);
            emitD();
            // draw 8: PSO + fb_fetch texture switch (must emit SP_UPDATE_CNTL + SP_PS_CONFIG)
            bb.bindRenderPipeline(pipe2); tb.bindRenderPipeline(&pipe2);
            bb.setVertexBuffers(vi); tb.setVertexBuffers(vi);
            emitD();
            // draw 9: same textured PSO repeated (must NOT re-emit SP_UPDATE_CNTL / SP_PS_CONFIG!)
            emitD();
            // draw 10: VFD buffer switch only
            auto vi10 = vi; vi10.bindings[0].va = 0x87004000ULL;
            bb.setVertexBuffers(vi10); tb.setVertexBuffers(vi10);
            emitD();
        }
        bb.endRenderPass();
        tb.endRenderPass();

        SimpleArenaSink sTb{};
        outSink.reset();
        sTb.reset();
        uint32_t segBb = 0u, segTb = 0u;
        A830Pm4OutputSink sink{};
        sink.alloc_ib1  = SimpleArenaSink::allocIb1;
        sink.commit_ib1 = SimpleArenaSink::commitIb1;
        sink.alloc_ib2  = SimpleArenaSink::allocIb2;
        sink.commit_ib2 = SimpleArenaSink::commitIb2;
        sink.user_ctx = &outSink;
        const A830EmitStatus stBb = a830_pm4_emit_records_to_sink(
            bb.commandsData(), static_cast<uint32_t>(bb.commandCount()),
            bb.payloadData(), static_cast<uint32_t>(bb.payloadBytes()),
            bb.batchFlags(), bb.batchId(), bb.asGen(), &cfg, &sink, &segBb);
        if (stBb != A830_EMIT_OK) {
            char site[256]{}; uint32_t fci = 0u, fop = 0u;
            (void)a830_pm4_take_last_failure(site, sizeof(site), &fci, &fop);
            std::fprintf(stderr, "stBb=%d site=%s ci=%u op=%u\n", (int)stBb, site, fci, fop);
            assert(false);
        }
        sink.user_ctx = &sTb;
        assert(a830_pm4_emit_typed_batch_to_sink(
                   tb, tb.asGen(), &cfg, &sink, &segTb) == A830_EMIT_OK);
        assert(segBb == segTb && outSink.ib1Cur == sTb.ib1Cur &&
               outSink.ib2Off == sTb.ib2Off && outSink.ib2Used == sTb.ib2Used);
        assert(std::memcmp(outSink.ib2.data(), sTb.ib2.data(),
                           static_cast<size_t>(outSink.ib2Cur) * sizeof(uint32_t)) == 0);
    };

    // 1. 10 identical draws vs 1 draw: verify 0 fixed-state re-emits and >65% IB2 reduction!
    SimpleArenaSink s1{}, s10{};
    runBoth(1u, false, s1);
    runBoth(10u, false, s10);
    const auto d10 = slice_draws(s10.ib2.data(), s10.ib2Used);
    assert(d10.size() == 10u);
    for (size_t di = 1u; di < 10u; ++di) {
        const uint32_t b = d10[di].first, e = d10[di].second;
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_GRAS_SU_CNTL));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_GRAS_CL_VIEWPORT(0)));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_GRAS_SC_SCREEN_SCISSOR(0)));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_GRAS_SC_VIEWPORT_SCISSOR(0)));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_A6XX_RB_BLEND_CNTL));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_A6XX_RB_DEPTH_CNTL));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_A6XX_RB_STENCIL_CNTL));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_A6XX_RB_STENCIL_REF_CNTL));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_SP_UPDATE_CNTL));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_A6XX_SP_PS_CONFIG));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_GRAS_LRZ_CNTL));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_A6XX_VFD_CNTL_0));
        assert(!slice_has_reg(s10.ib2.data(), b, e, A830_REG_A6XX_VFD_VERTEX_BUFFER_BASE(0)));
    }
    const double reductionPct = 100.0 * (1.0 - static_cast<double>(s10.ib2Used) /
                                               static_cast<double>(s1.ib2Used * 10u));
    assert(reductionPct > 65.0);

    // 2. Single-state toggle precision checks across 11 draws (typed == batch verified above).
    SimpleArenaSink sTog{};
    runBoth(0u, true, sTog);
    const auto dt = slice_draws(sTog.ib2.data() + sTog.ib2Off, sTog.ib2Used);
    assert(dt.size() == 11u);
    const uint32_t *tw = sTog.ib2.data() + sTog.ib2Off;
    // draw 1: viewport only
    assert(slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_GRAS_CL_VIEWPORT(0)));
    assert(slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_GRAS_SC_VIEWPORT_SCISSOR(0)));
    assert(!slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_GRAS_SC_SCREEN_SCISSOR(0)));
    assert(!slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_A6XX_RB_BLEND_CNTL));
    assert(!slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_A6XX_RB_DEPTH_CNTL));
    assert(!slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_SP_UPDATE_CNTL));
    assert(!slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_A6XX_VFD_CNTL_0));
    // draw 2: negative height flip -> VIEWPORT + RAST (FRONT_CW flipped from 1 to 0)
    uint32_t su2 = 0u;
    assert(slice_has_reg(tw, dt[2].first, dt[2].second, A830_REG_GRAS_CL_VIEWPORT(0)));
    assert(slice_has_reg(tw, dt[2].first, dt[2].second, A830_REG_GRAS_SU_CNTL, &su2));
    assert((su2 & 0x4u) == 0u);
    // draw 3: scissor only
    assert(slice_has_reg(tw, dt[3].first, dt[3].second, A830_REG_GRAS_SC_SCREEN_SCISSOR(0)));
    assert(!slice_has_reg(tw, dt[3].first, dt[3].second, A830_REG_GRAS_CL_VIEWPORT(0)));
    assert(!slice_has_reg(tw, dt[3].first, dt[3].second, A830_REG_GRAS_SU_CNTL));
    // draw 4: cull/winding only
    uint32_t su4 = 0u;
    assert(slice_has_reg(tw, dt[4].first, dt[4].second, A830_REG_GRAS_SU_CNTL, &su4));
    assert((su4 & 0x7u) == 0x1u); // CULL_FRONT=1, flipped FRONT_CW=0 because height is -480
    assert(!slice_has_reg(tw, dt[4].first, dt[4].second, A830_REG_GRAS_CL_VIEWPORT(0)));
    assert(!slice_has_reg(tw, dt[4].first, dt[4].second, A830_REG_GRAS_SC_SCREEN_SCISSOR(0)));
    // draw 5: blend color only
    assert(slice_has_reg(tw, dt[5].first, dt[5].second, A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32));
    assert(!slice_has_reg(tw, dt[5].first, dt[5].second, A830_REG_A6XX_RB_BLEND_CNTL));
    assert(!slice_has_reg(tw, dt[5].first, dt[5].second, A830_REG_GRAS_SU_CNTL));
    // draw 6: stencil ref only
    uint32_t sref6 = 0u;
    assert(slice_has_reg(tw, dt[6].first, dt[6].second, A830_REG_A6XX_RB_STENCIL_REF_CNTL, &sref6));
    assert((sref6 & 0xFFu) == 0x13u);
    assert(!slice_has_reg(tw, dt[6].first, dt[6].second, A830_REG_A6XX_RB_DEPTH_CNTL));
    assert(!slice_has_reg(tw, dt[6].first, dt[6].second, A830_REG_A6XX_RB_STENCIL_CNTL));
    // draw 7: depth_write_enable 1->0 -> DEPTH_CNTL + LRZ_CNTL
    assert(slice_has_reg(tw, dt[7].first, dt[7].second, A830_REG_A6XX_RB_DEPTH_CNTL));
    assert(slice_has_reg(tw, dt[7].first, dt[7].second, A830_REG_GRAS_LRZ_CNTL));
    assert(!slice_has_reg(tw, dt[7].first, dt[7].second, A830_REG_GRAS_SU_CNTL));
    assert(!slice_has_reg(tw, dt[7].first, dt[7].second, A830_REG_A6XX_RB_BLEND_CNTL));
    // draw 8: PSO + fb_fetch texture switch -> SP_UPDATE_CNTL + SP_PS_CONFIG
    assert(slice_has_reg(tw, dt[8].first, dt[8].second, A830_REG_SP_UPDATE_CNTL));
    assert(slice_has_reg(tw, dt[8].first, dt[8].second, A830_REG_A6XX_SP_PS_CONFIG));
    // draw 9: same textured PSO repeated -> NO SP_UPDATE_CNTL / SP_PS_CONFIG!
    assert(!slice_has_reg(tw, dt[9].first, dt[9].second, A830_REG_SP_UPDATE_CNTL));
    assert(!slice_has_reg(tw, dt[9].first, dt[9].second, A830_REG_A6XX_SP_PS_CONFIG));
    // draw 10: VFD buffer switch only
    assert(slice_has_reg(tw, dt[10].first, dt[10].second, A830_REG_A6XX_VFD_VERTEX_BUFFER_BASE(0)));
    assert(slice_has_reg(tw, dt[10].first, dt[10].second, A830_REG_A6XX_VFD_CNTL_0));
    assert(!slice_has_reg(tw, dt[10].first, dt[10].second, A830_REG_GRAS_SU_CNTL));
    assert(!slice_has_reg(tw, dt[10].first, dt[10].second, A830_REG_A6XX_RB_BLEND_CNTL));

    // 3. Direct LRZ invalidation/flip safety test via use_dirty_mask = 1
    {
        uint32_t lwords[1024]{};
        a830_pm4_stream_t lst{};
        assert(a830_pm4_init(&lst, lwords, 1024u, nullptr, 0x80000000ULL) == A830_OK);
        lst.lrz_valid = 1u;
        lst.lrz_clear_dir = 1u;
        lst.lrz_depth_fmt = (uint8_t)A830_DEPTH6_32;

        a830_ir3_shader_t lvs{}, lfs{};
        lvs.stage = A830_STAGE_VERTEX; lvs.instrlen = 1u; lvs.constlen_vec4 = 4u;
        lfs.stage = A830_STAGE_FRAGMENT; lfs.instrlen = 1u; lfs.constlen_vec4 = 4u;
        a830_draw_desc_t ld{};
        ld.vs = &lvs; ld.vs_iova = 0x84000000ULL;
        ld.fs = &lfs; ld.fs_iova = 0x84001000ULL;
        ld.primitive_type = A830_PRIM_TRIANGLE;
        ld.vertex_count = 3u; ld.instance_count = 1u;
        ld.viewport.width = 64.0; ld.viewport.height = 64.0; ld.viewport.zfar = 1.0;
        ld.scissor.width = 64u; ld.scissor.height = 64u;
        ld.depth_stencil.depth_test_enable = 1u;
        ld.depth_stencil.depth_write_enable = 1u;
        ld.depth_stencil.depth_compare_func = A830_COMPARE_LESS;

        uint8_t lrzMut = 0u;
        a830_pm4_cabi_draw_state_t lc{};
        lc.use_dirty_mask = 1u;
        lc.dirty_mask = A830_DRAW_DIRTY_DEPTH_STENCIL; // LRZ_VRS intentionally NOT set
        lc.out_lrz_changed = &lrzMut;
        assert(a830_pm4_emit_draw_with_cabi_state(&lst, &ld, &lc) == A830_OK);
        assert(lrzMut == 1u && lst.lrz_dir == 1u && lst.lrz_valid == 1u);
        uint32_t lrzVal1 = 0u;
        assert(slice_has_reg(lwords, 0u, lst.word_count, A830_REG_GRAS_LRZ_CNTL, &lrzVal1));
        assert((lrzVal1 & 1u) == 1u);

        const uint32_t off2 = lst.word_count;
        lrzMut = 0u;
        ld.depth_stencil.depth_compare_func = A830_COMPARE_GREATER; // direction flip invalidates LRZ!
        assert(a830_pm4_emit_draw_with_cabi_state(&lst, &ld, &lc) == A830_OK);
        assert(lrzMut == 1u && lst.lrz_valid == 0u);
        uint32_t lrzVal2 = 0xFFFFFFFFu;
        assert(slice_has_reg(lwords, off2, lst.word_count, A830_REG_GRAS_LRZ_CNTL, &lrzVal2));
        assert(lrzVal2 == 0u);
    }

    // 4. Regression (BLOCKER 1): opaque Draw 0 (color_blend_mask=0) -> setBlendColor ->
    //    blended Draw 1 (color_blend_mask!=0, BLEND dirty without BLEND_CONST) must still emit
    //    RB_BLEND_CONSTANT_RED_FP32..ALPHA_FP32 with exact setBlendColor values.
    {
        auto fbits = [](float v) -> uint32_t {
            uint32_t u = 0u;
            std::memcpy(&u, &v, sizeof(u));
            return u;
        };
        uint32_t bwords[1024]{};
        a830_pm4_stream_t bst{};
        assert(a830_pm4_init(&bst, bwords, 1024u, nullptr, 0x80000000ULL) == A830_OK);

        a830_ir3_shader_t bvs{}, bfs{};
        bvs.stage = A830_STAGE_VERTEX; bvs.instrlen = 1u; bvs.constlen_vec4 = 4u;
        bfs.stage = A830_STAGE_FRAGMENT; bfs.instrlen = 1u; bfs.constlen_vec4 = 4u;
        a830_draw_desc_t bd{};
        bd.vs = &bvs; bd.vs_iova = 0x84000000ULL;
        bd.fs = &bfs; bd.fs_iova = 0x84001000ULL;
        bd.primitive_type = A830_PRIM_TRIANGLE;
        bd.vertex_count = 3u; bd.instance_count = 1u;
        bd.viewport.width = 64.0; bd.viewport.height = 64.0; bd.viewport.zfar = 1.0;
        bd.scissor.width = 64u; bd.scissor.height = 64u;
        bd.color_blend_mask = 0u;

        a830_pm4_cabi_draw_state_t bc{};
        bc.use_dirty_mask = 1u;
        bc.dirty_mask = A830_DRAW_DIRTY_ALL;
        assert(a830_pm4_emit_draw_with_cabi_state(&bst, &bd, &bc) == A830_OK);
        assert(!slice_has_reg(bwords, 0u, bst.word_count, A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32));

        // setBlendColor called while opaque, then switch to blended PSO (BLEND dirty only)
        bd.blend_color[0] = 0.25f; bd.blend_color[1] = 0.5f;
        bd.blend_color[2] = 0.75f; bd.blend_color[3] = 1.0f;
        bd.color_blend_mask = 1u;
        bd.color_blend[0].blend_enable = 1u;
        bd.color_blend[0].write_mask = 0xFu;
        bc.dirty_mask = A830_DRAW_DIRTY_BLEND; // intentionally omit A830_DRAW_DIRTY_BLEND_CONST
        const uint32_t boff1 = bst.word_count;
        assert(a830_pm4_emit_draw_with_cabi_state(&bst, &bd, &bc) == A830_OK);
        for (uint32_t ch = 0u; ch < 4u; ++ch) {
            uint32_t got = 0u;
            assert(slice_has_reg(bwords, boff1, bst.word_count,
                                 A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32 + ch, &got));
            assert(got == fbits(bd.blend_color[ch]));
        }

        // Fast path check: !emit_blend && emit_bconst emits only RB_BLEND_CONSTANT_* (no RB_BLEND_CNTL)
        bd.blend_color[0] = 0.8f; bd.blend_color[1] = 0.6f;
        bd.blend_color[2] = 0.4f; bd.blend_color[3] = 0.2f;
        bc.dirty_mask = A830_DRAW_DIRTY_BLEND_CONST;
        const uint32_t boff2 = bst.word_count;
        assert(a830_pm4_emit_draw_with_cabi_state(&bst, &bd, &bc) == A830_OK);
        assert(!slice_has_reg(bwords, boff2, bst.word_count, A830_REG_A6XX_RB_BLEND_CNTL));
        for (uint32_t ch = 0u; ch < 4u; ++ch) {
            uint32_t got = 0u;
            assert(slice_has_reg(bwords, boff2, bst.word_count,
                                 A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32 + ch, &got));
            assert(got == fbits(bd.blend_color[ch]));
        }
    }

    std::printf("  [PASS] test_per_draw_dirty_mask_delta_emission (1-draw=%u dw, 10-draw=%u dw, reduction=%.1f%%, 11 toggles + LRZ flip + opaque->blend const OK!)\n",
                s1.ib2Used, s10.ib2Used, reductionPct);
}

} // namespace

int main() {
    std::printf("Running Phase 3 Pure C/C++20 pm4-a830 (Zero Rust) Host tests...\n");
    test_descriptors_ssbo_ubo_ycbcr();
    test_sampler_cubic_and_filter_matrix();
    test_3d_sysmem_and_gmem_batch_emit();
    test_gfx_bindless_uche_dirty_clean();
    test_const_tail_zero_and_pkt4_range_guard();
    test_write_timestamp_and_take_last_failure();
    test_partial_render_area_and_viewport_scissor();
    test_a2d_linear_to_ubwc5_emitter();
    test_k90_1206x2622_4tile_gmem_ib2_fbfetch();
    test_sink_bit_exact_equivalence();
    test_typed_batch_bit_exact_equivalence();
    test_metal_default_winding_cw_and_cull();
    test_per_draw_dirty_mask_delta_emission();
    std::printf("ALL PHASE 3 PM4-A830 HOST TESTS PASSED!\n");
    return 0;
}
