// SPDX-License-Identifier: MIT
//
// test_pm4_encoder_a830.cpp -- Host Linux verification of pure C/C++20 1-Pass
// Direct-to-IB `pm4-a830` 3D/GMEM/SYSMEM/Descriptors/YCbCr/UBWC5 core.
// Strictly links ONLY liba830_pm4_static.a (zero CABI / batch / air_to_nir).

#include "a830_gen8_regs.hpp"
#include "a830_pm4/a830_blit_ops.h"
#include "a830_pm4/a830_hw_regs.h"
#include "a830_pm4/a830_pm4_encoder.h"
#include "a830_pm4/descriptors_a830.h"
#include "a830_pm4/pso_sds_a830.h"
#include "a830_pm4/render_pass_a830.h"
#include "pm4_a830.hpp"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

namespace {

struct SegBuf {
    std::vector<uint32_t> words;
    uint32_t used = 0u;
    uint64_t iova = 0ULL;
    a830_bo_t bo{};
    a830_pm4_stream_t stream{};
};

struct MockDirectIb1 {
    uint32_t segCap = 16384u;
    uint64_t nextIova = UINT64_C(0x80000000);
    std::vector<SegBuf> segs;
    uint8_t ccuColorDirty = 0u;
    uint8_t ccuDepthDirty = 0u;
    uint8_t ucheDirty = 0u;
    uint8_t inComputeMode = 0u;
    uint8_t sysmemEndDeferred = 0u;

    void reset(uint32_t cap = 16384u) {
        segCap = cap;
        nextIova = UINT64_C(0x80000000);
        segs.clear();
        ccuColorDirty = 0u;
        ccuDepthDirty = 0u;
        ucheDirty = 0u;
        inComputeMode = 0u;
        sysmemEndDeferred = 0u;
    }

    a830_pm4_stream_t *ensure(uint32_t minDw) {
        if (segs.empty() || segs.back().stream.word_capacity - segs.back().stream.word_count < minDw) {
            const uint32_t cap = (minDw > segCap) ? minDw : segCap;
            SegBuf sb;
            sb.words.resize(cap, 0u);
            sb.iova = nextIova;
            nextIova += (static_cast<uint64_t>(cap) * 4ULL + 4095ULL) & ~4095ULL;
            sb.bo.handle = segs.size() + 1u;
            sb.bo.iova = sb.iova;
            sb.bo.size = static_cast<uint64_t>(cap) * 4ULL;
            segs.push_back(std::move(sb));
            SegBuf &cur = segs.back();
            a830_pm4_init(&cur.stream, cur.words.data(), cap, &cur.bo, cur.iova);
        }
        return &segs.back().stream;
    }

    void commit() {
        if (!segs.empty()) segs.back().used = segs.back().stream.word_count;
    }

    A830DirectIb1Ops ops() {
        A830DirectIb1Ops o{};
        o.ctx = this;
        o.ensure = [](void *c, uint32_t minDw) -> a830_pm4_stream_t * {
            return static_cast<MockDirectIb1 *>(c)->ensure(minDw);
        };
        o.commit = [](void *c) {
            static_cast<MockDirectIb1 *>(c)->commit();
        };
        o.ccu_color_dirty = &ccuColorDirty;
        o.ccu_depth_dirty = &ccuDepthDirty;
        o.uche_dirty = &ucheDirty;
        o.in_compute_mode = &inComputeMode;
        o.sysmem_end_deferred = &sysmemEndDeferred;
        return o;
    }

    void validateAll() const {
        for (const auto &seg : segs) {
            uint32_t pkts = 0u;
            assert(a830_pm4_validate(seg.words.data(), seg.used, &pkts) == A830_OK);
        }
    }
};

struct TestPso {
    A830RenderPipelinePayload pl{};
    A830RenderPipelineMrtExtPayload mrt{};
    A830RenderPipelineLinkageExtPayload link{};
    A830RenderPipelineExt2Payload ext2{};
    a830_ir3_shader_t vs{};
    a830_ir3_shader_t fs{};
    a830_pso_draw_template_t tpl{};
};

TestPso makeTestPso(uint64_t vsVa, uint64_t fsVa, uint32_t mrtCount = 1u,
                    bool blendEnable = false, bool fbFetch = false) {
    TestPso p{};
    p.pl.vs_va = vsVa;
    p.pl.vs_constlen_vec4s = 8u;
    p.pl.vs_instrlen = 1u;
    p.pl.vs_full_regs = 4u;
    p.pl.vs_branchstack = 2u;
    p.pl.vfd_vertex_regid = 0u;
    p.pl.vfd_instance_regid = 0xFCu;
    p.pl.fs_va = fsVa;
    p.pl.fs_constlen_vec4s = 8u;
    p.pl.fs_instrlen = 1u;
    p.pl.fs_full_regs = 4u;
    p.pl.fs_branchstack = 2u;
    p.pl.fs_flags = fbFetch ? (1u << 8u) : 0u;
    p.pl.ps_ij_persp_pixel_regid = 0xFCu;
    p.pl.ps_output_regid = 0u;
    p.pl.vpc_stride = 4u;
    p.pl.pos_loc = 0u;
    p.pl.psize_loc = 0xFFu;
    p.pl.vs_out_count = 1u;
    p.pl.vs_out_reg[0] = 0u | (0xFu << 8u);
    p.pl.vs_vpc_dst[0] = 0u;
    p.pl.front_facing_cw = 1u;
    p.pl.cull_mode = A830_CB_CULL_NONE;
    p.pl.mrt0_format = A830_CB_FMT_BGRA8_UNORM;
    p.pl.color_write_mask = 0xFu;

    p.mrt.mrt_count = mrtCount;
    p.mrt.fs_depth_regid = 0xFCu;
    p.mrt.fs_smask_regid = 0xFCu;
    p.mrt.mrts[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
    p.mrt.mrts[0].color_write_mask = 0xFu;
    p.mrt.mrts[0].blend_enable = blendEnable ? 1u : 0u;
    p.mrt.mrts[0].ps_output_regid = 0u;
    if (mrtCount >= 2u) {
        p.mrt.mrts[1].pixel_format = A830_CB_FMT_RGBA16_FLOAT;
        p.mrt.mrts[1].color_write_mask = 0xFu;
        p.mrt.mrts[1].ps_output_regid = 4u;
    }

    p.link.sp_out_reg_count = 1u;
    p.link.sp_vpc_dst_count = 1u;
    p.link.vs_out_reg[0] = 0u | (0xFu << 8u);
    p.link.vs_vpc_dst[0] = 0u;
    p.link.layer_loc = 0xFFu;
    p.link.viewport_loc = 0xFFu;
    p.link.primid_loc = 0xFFu;
    p.link.viewid_loc = 0xFFu;
    p.link.fs_face_regid = 0xFCu;
    p.link.fs_sample_id_regid = 0xFCu;
    p.link.fs_sample_mask_in_regid = 0xFCu;
    p.link.fs_coord_xy_regid = 0xFCu;
    p.link.fs_coord_zw_regid = 0xFCu;
    p.link.fs_stencilref_regid = 0xFCu;
    for (int i = 0; i < 7; ++i) p.link.fs_ij_regid[i] = 0xFCu;
    p.link.flags = A830_LINK_FLAG_HAS_VARMASK;

    p.ext2.clip_dist_03_loc = 0xFFu;
    p.ext2.clip_dist_47_loc = 0xFFu;

    a830_pso_fill_draw_template(&p.pl, &p.mrt, &p.link, &p.ext2, &p.vs, &p.fs, &p.tpl);
    if (fbFetch) {
        p.tpl.fb_fetch_ntex = 1u;
        p.tpl.fb_fetch_use_indirect = 1u;
    }
    return p;
}

bool find_last_reg(const uint32_t *words, uint32_t count, uint32_t target, uint32_t *out) {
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
}

bool find_first_reg(const uint32_t *words, uint32_t count, uint32_t target, uint32_t *out) {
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
}

bool slice_has_reg(const uint32_t *words, uint32_t begin, uint32_t end,
                   uint32_t target, uint32_t *outVal = nullptr) {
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
}

uint32_t count_event7(const uint32_t *words, uint32_t count, uint32_t ev) {
    uint32_t hits = 0u;
    uint32_t i = 0u;
    while (i < count) {
        const uint32_t hdr = words[i];
        if ((hdr >> 28) == 7u) {
            const uint32_t op = (hdr >> 16) & 0x7Fu;
            const uint32_t body = hdr & 0x7FFFu;
            if (op == A830_CP_EVENT_WRITE7 && body >= 1u && i + 1u < count) {
                if ((words[i + 1u] & 0xFFu) == ev) ++hits;
            }
            i += 1u + body;
        } else if ((hdr >> 28) == 4u) {
            i += 1u + (hdr & 0x7Fu);
        } else {
            ++i;
        }
    }
    return hits;
}

uint32_t count_type7_op(const uint32_t *words, uint32_t count, uint32_t targetOp) {
    uint32_t hits = 0u;
    uint32_t i = 0u;
    while (i < count) {
        const uint32_t hdr = words[i];
        if ((hdr >> 28) == 7u) {
            const uint32_t op = (hdr >> 16) & 0x7Fu;
            const uint32_t body = hdr & 0x7FFFu;
            if (op == targetOp) ++hits;
            i += 1u + body;
        } else if ((hdr >> 28) == 4u) {
            i += 1u + (hdr & 0x7Fu);
        } else {
            ++i;
        }
    }
    return hits;
}

std::vector<std::pair<uint32_t, uint32_t>> slice_draws(const uint32_t *words, uint32_t count) {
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
}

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
        const uint32_t rtW = (mode == A830_RENDER_MODE_GMEM) ? 2560u : 256u;
        const uint32_t rtH = (mode == A830_RENDER_MODE_GMEM) ? 1600u : 256u;
        const uint32_t stride = rtW * 4u;

        A830RenderPassBeginPayload rp{};
        rp.color_count            = 1u;
        rp.render_width           = rtW;
        rp.render_height          = rtH;
        rp.sample_count           = 1u;
        rp.render_mode            = mode;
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
        const float clearRgba[4] = { 0.1f, 0.2f, 0.8f, 1.0f };
        std::memcpy(rp.colors[0].clear_value, clearRgba, sizeof(clearRgba));

        const uint32_t drawCount = (mode == A830_RENDER_MODE_GMEM) ? 2u : 1u;
        A830RpPassMeta meta{};
        meta.pass_draws       = drawCount;
        meta.drawn_color_mask = 1u;

        A830RpPlanResult plan{};
        assert(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 65536u, &plan) == A830_EMIT_OK);
        if (mode == A830_RENDER_MODE_GMEM) {
            assert(plan.use_gmem == 1u);
            assert(plan.num_tiles == 4u); // 2560x1600 -> 2x2 tiles
        } else {
            assert(plan.use_gmem == 0u);
        }

        const TestPso pso = makeTestPso(0x84000000ULL, 0x84001000ULL);
        std::vector<uint32_t> drawBuf(2048u, 0u);
        a830_bo_t drawBo{1ULL, 0x86000000ULL, drawBuf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
        a830_pm4_stream_t ds{};
        assert(a830_pm4_init(&ds, drawBuf.data(), static_cast<uint32_t>(drawBuf.size()),
                             &drawBo, drawBo.iova) == A830_OK);

        a830_draw_fast_t draw{};
        draw.vs = &pso.vs; draw.vs_iova = pso.pl.vs_va;
        draw.fs = &pso.fs; draw.fs_iova = pso.pl.fs_va;
        draw.primitive_type = A830_PRIM_TRIANGLE;
        draw.vertex_count = 3u;
        draw.instance_count = 1u;
        draw.viewport = { 0.0, 0.0, static_cast<double>(rtW), static_cast<double>(rtH), 0.0, 1.0 };
        draw.scissor = { 0u, 0u, rtW, rtH };
        draw.color_blend_mask = 1u;

        for (uint32_t d = 0u; d < drawCount; ++d) {
            a830_draw_dyn_state_t dyn{};
            dyn.use_dirty_mask = 1u;
            dyn.dirty_mask = (d == 0u) ? A830_DRAW_DIRTY_ALL : 0u;
            assert(a830_pm4_emit_draw_direct(&ds, &draw, &pso.tpl, &dyn) == A830_OK);
        }
        a830_rp_patch_draw_cs(drawBuf.data(), ds.word_count, plan.use_gmem, nullptr, 0u, nullptr, 0u);
        uint32_t ib2Pkts = 0u;
        assert(a830_pm4_validate(drawBuf.data(), ds.word_count, &ib2Pkts) == A830_OK);

        MockDirectIb1 ib1;
        ib1.reset(65536u);
        A830DirectIb1Ops ops = ib1.ops();
        assert(a830_rp_stitch_ib1_with_draw_cs_ex(&ops, &plan, &meta,
                                                  drawBo.iova, ds.word_count, 65536u, nullptr) == A830_EMIT_OK);
        ib1.validateAll();

        uint32_t totalIb1Dw = 0u, totalIb2Calls = 0u;
        for (const auto &seg : ib1.segs) {
            totalIb1Dw += seg.used;
            totalIb2Calls += count_type7_op(seg.words.data(), seg.used, A830_CP_INDIRECT_BUFFER);
        }
        assert(totalIb1Dw > 64u);
        if (mode == A830_RENDER_MODE_GMEM) {
            assert(totalIb2Calls == 4u);
        } else {
            assert(totalIb2Calls == 1u);
        }

        std::printf("  [PASS] test_3d_%s_batch_emit (%ux%u, ib1=%u dw, ib2=%u dw, ib2Calls=%u, segs=%zu)\n",
                    mode == A830_RENDER_MODE_GMEM ? "gmem" : "sysmem",
                    rtW, rtH, totalIb1Dw, ds.word_count, totalIb2Calls, ib1.segs.size());
    }
}

void test_gfx_bindless_uche_dirty_clean() {
    auto run_case = [&](bool uche_write, bool rebind_clear, bool with_barrier) -> uint32_t {
        constexpr uint32_t rtW = 256u;
        constexpr uint32_t rtH = 256u;
        constexpr uint32_t stride = rtW * 4u;

        MockDirectIb1 ib1;
        ib1.reset(16384u);
        A830DirectIb1Ops ops = ib1.ops();

        a830_pm4_stream_t *pre = ops.ensure(ops.ctx, 256u);
        assert(a830_pm4_emit_preamble_a830(pre, 0ULL, 0ULL) == A830_OK);
        ops.commit(ops.ctx);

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

        A830RpPassMeta meta{};
        meta.pass_draws = 1u;
        meta.drawn_color_mask = 1u;
        A830RpPlanResult plan{};
        assert(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 16384u, &plan) == A830_EMIT_OK);
        assert(a830_rp_stitch_ib1_with_draw_cs_ex(&ops, &plan, &meta,
                                                  0x86000000ULL, 8u, 16384u, nullptr) == A830_EMIT_OK);

        // Mirror RenderEncoder gfxBlUcheWriteMask tracking.
        if (uche_write) *ops.uche_dirty = 1u;
        if (rebind_clear) *ops.uche_dirty = 0u;

        if (with_barrier) {
            assert(a830_blit_emit_dirty_rt_barrier(&ops, 0u, 1u) == A830_EMIT_OK);
            assert(*ops.uche_dirty == 0u);
        }
        assert(a830_direct_settle_sysmem_end(&ops) == A830_EMIT_OK);
        if (*ops.uche_dirty != 0u) {
            a830_pm4_stream_t *s = ops.ensure(ops.ctx, 16u);
            assert(s != nullptr);
            assert(a830_pm4_emit_segment_end_clean(s, false, false, true) == A830_OK);
            *ops.uche_dirty = 0u;
            ops.commit(ops.ctx);
        }
        ib1.validateAll();

        uint32_t cleans = 0u;
        for (const auto &seg : ib1.segs) {
            cleans += count_event7(seg.words.data(), seg.used, A830_EV_CACHE_CLEAN);
        }
        return cleans;
    };

    const uint32_t plain_end     = run_case(false, false, false);
    const uint32_t plain_barrier = run_case(false, false, true);
    const uint32_t uche_end      = run_case(true,  false, false);
    const uint32_t uche_barrier  = run_case(true,  false, true);
    const uint32_t rebind_clear  = run_case(true,  true,  false);
    assert(plain_barrier == plain_end);       // plain GFX draw + RB->TPL1 barrier: +0 EV_CACHE_CLEAN
    assert(uche_end      == plain_end + 1u);  // UCHE-write GFX draw: segment end emits +1 EV_CACHE_CLEAN
    assert(uche_barrier  == plain_end + 1u);  // UCHE-write GFX draw + barrier: +1 total (no dup)
    assert(rebind_clear  == plain_end);       // rebind same slot with false clears dirty bit

    // Also verify direct a830_pm4_emit_rb_to_tpl1_barrier with inv_uche=true emits EV_CACHE_CLEAN iff clean_uche.
    uint32_t bw[64]{};
    a830_pm4_stream_t bs{};
    assert(a830_pm4_init(&bs, bw, 64u, nullptr, 0x80000000ULL) == A830_OK);
    assert(a830_pm4_emit_rb_to_tpl1_barrier(&bs, true, false, false, true) == A830_OK);
    assert(count_event7(bw, bs.word_count, A830_EV_CACHE_CLEAN) == 0u);
    assert(a830_pm4_emit_rb_to_tpl1_barrier(&bs, false, false, true, true) == A830_OK);
    assert(count_event7(bw, bs.word_count, A830_EV_CACHE_CLEAN) == 1u);

    std::printf("  [PASS] test_gfx_bindless_uche_dirty_clean (base=%u, plainBar=%u, ucheEnd=%u, ucheBar=%u, rebindClear=%u)\n",
                plain_end, plain_barrier, uche_end, uche_barrier, rebind_clear);
}

void test_const_tail_zero_and_pkt4_range_guard() {
    static_assert(PM4_A830_REG_CP_ALWAYS_ON_COUNTER == 0x000008E7u);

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
    std::printf("  [PASS] test_const_tail_zero_and_pkt4_range_guard (O(1) CP_PROTECT + 0x08E7 + 5-dw tail zeroed)\n");
}

void test_partial_render_area_and_viewport_scissor() {
    auto unpack_x = [](uint32_t xy) { return xy & 0xFFFFu; };
    auto unpack_y = [](uint32_t xy) { return (xy >> 16) & 0xFFFFu; };

    // 1. Partial render_width/height: 31x29 on 64x64 BGRA8 (1-Pass SYSMEM + direct GMEM tile path)
    {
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

        A830RpPassMeta meta{};
        meta.pass_draws = 1u;
        meta.drawn_color_mask = 1u;
        A830RpPlanResult plan{};
        assert(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 65536u, &plan) == A830_EMIT_OK);
        assert(plan.use_gmem == 0u);

        MockDirectIb1 ib1;
        ib1.reset(16384u);
        A830DirectIb1Ops ops = ib1.ops();
        assert(a830_rp_stitch_ib1_with_draw_cs_ex(&ops, &plan, &meta,
                                                  0x86000000ULL, 8u, 65536u, nullptr) == A830_EMIT_OK);
        ib1.validateAll();
        const uint32_t *sw = ib1.segs[0].words.data();
        const uint32_t scnt = ib1.segs[0].used;
        uint32_t mrtPitch = 0u, winTl = 0u, winBr = 0u, a2dTl = 0u, a2dBr = 0u;
        assert(find_last_reg(sw, scnt, A830_REG_A6XX_RB_MRT_BUF_INFO(0) + 1u, &mrtPitch));
        assert((mrtPitch & 0xFFFFu) == (256u >> 6u)); // physical 64x64 pitch preserved
        assert(find_first_reg(sw, scnt, A830_REG_GRAS_A2D_DEST_TL, &a2dTl));
        assert(find_first_reg(sw, scnt, A830_REG_GRAS_A2D_DEST_BR, &a2dBr));
        assert(unpack_x(a2dTl) == 0u && unpack_y(a2dTl) == 0u);
        assert(unpack_x(a2dBr) == 30u && unpack_y(a2dBr) == 28u);
        assert(find_first_reg(sw, scnt, A830_REG_GRAS_SC_WINDOW_SCISSOR_TL, &winTl));
        assert(find_first_reg(sw, scnt, A830_REG_GRAS_SC_WINDOW_SCISSOR_BR, &winBr));
        assert(unpack_x(winTl) == 0u && unpack_y(winTl) == 0u);
        assert(unpack_x(winBr) == 63u && unpack_y(winBr) == 63u);

        // Direct GMEM tile path with use_gmem=1 (64x64 linear would otherwise be demoted to SYSMEM)
        a830_bo_t rtBo{ 1ULL, 0x83000000ULL, 64ULL * 64ULL * 4ULL, nullptr, 0u, 0u, 0ULL };
        a830_render_pass_desc_t grp{};
        grp.color_count                   = 1u;
        grp.render_width                  = 31u;
        grp.render_height                 = 29u;
        grp.sample_count                  = 1u;
        grp.use_gmem                      = 1u;
        grp.color[0].surface.bo           = &rtBo;
        grp.color[0].surface.width        = 64u;
        grp.color[0].surface.height       = 64u;
        grp.color[0].surface.depth        = 1u;
        grp.color[0].surface.stride_bytes = 256u;
        grp.color[0].surface.format       = A830_FMT_BGRA8_UNORM;
        grp.color[0].surface.sample_count = 1u;
        grp.color[0].surface.mip_levels   = 1u;
        grp.color[0].surface.array_layers = 1u;
        grp.color[0].load_action          = A830_LOAD_CLEAR;
        grp.color[0].store_action         = A830_STORE_STORE;
        a830_gmem_plan_t gplan{};
        gplan.valid             = 1u;
        gplan.use_gmem          = 1u;
        gplan.tile_w            = 64u;
        gplan.tile_h            = 64u;
        gplan.nbins_x           = 1u;
        gplan.nbins_y           = 1u;
        gplan.color_gmem_cpp[0] = 4u;
        uint32_t gwords[2048]{};
        a830_pm4_stream_t gst{};
        assert(a830_pm4_init(&gst, gwords, 2048u, nullptr, 0x80000000ULL) == A830_OK);
        assert(a830_pm4_emit_gmem_tile_begin(&gst, &grp, &gplan, 0u, 0u) == A830_OK);
        const uint32_t beginWords = gst.word_count;
        assert(a830_pm4_emit_gmem_tile_end(&gst, &grp, &gplan, 0u, 0u) == A830_OK);
        uint32_t gMrtPitch = 0u, gClrTl = 0u, gClrBr = 0u, gStoreTl = 0u, gStoreBr = 0u, gEndResTl = 0u;
        assert(find_last_reg(gwords, beginWords, A830_REG_A6XX_RB_MRT_BUF_INFO(0) + 1u, &gMrtPitch));
        assert((gMrtPitch & 0xFFFFu) == (256u >> 6u));
        // GMEM CLEAR rounds up to 16x4 alignment inside on-chip GMEM: (0,0)..(31,31).
        assert(find_last_reg(gwords, beginWords, A830_REG_A6XX_RB_RESOLVE_CNTL_1, &gClrTl));
        assert(find_last_reg(gwords, beginWords, A830_REG_A6XX_RB_RESOLVE_CNTL_1 + 1u, &gClrBr));
        assert(unpack_x(gClrTl) == 0u && unpack_y(gClrTl) == 0u);
        assert(unpack_x(gClrBr) == 31u && unpack_y(gClrBr) == 31u);
        // Unaligned linear GMEM STORE takes A2D CP_BLIT with exact (0,0)..(30,28) bounds.
        assert(!find_last_reg(gwords + beginWords, gst.word_count - beginWords,
                              A830_REG_A6XX_RB_RESOLVE_CNTL_1, &gEndResTl));
        assert(find_last_reg(gwords + beginWords, gst.word_count - beginWords,
                             A830_REG_GRAS_A2D_DEST_TL, &gStoreTl));
        assert(find_last_reg(gwords + beginWords, gst.word_count - beginWords,
                             A830_REG_GRAS_A2D_DEST_TL + 1u, &gStoreBr));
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

    const TestPso pso = makeTestPso(0x84000000ULL, 0x84001000ULL);
    for (const VpCase &tc : cases) {
        uint32_t words[512]{};
        a830_pm4_stream_t st{};
        assert(a830_pm4_init(&st, words, 512u, nullptr, 0x80000000ULL) == A830_OK);
        a830_draw_fast_t draw{};
        draw.vs = &pso.vs; draw.vs_iova = pso.pl.vs_va;
        draw.fs = &pso.fs; draw.fs_iova = pso.pl.fs_va;
        draw.primitive_type = A830_PRIM_TRIANGLE;
        draw.vertex_count   = 3u;
        draw.instance_count = 1u;
        draw.viewport       = { tc.ox, tc.oy, tc.w, tc.h, 0.0, 1.0 };
        draw.scissor        = { tc.sc_x, tc.sc_y, tc.sc_w, tc.sc_h };
        a830_draw_dyn_state_t dyn{};
        dyn.use_dirty_mask = 1u;
        dyn.dirty_mask = A830_DRAW_DIRTY_ALL;
        assert(a830_pm4_emit_draw_direct(&st, &draw, &pso.tpl, &dyn) == A830_OK);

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
    //   - Subpass scissor + GMEM framebuffer fetch -> direct slab VA + 8-dw barrier slot + SC_CNTL patch!
    const uint32_t rtW = 1206u, rtH = 2622u, stride = 4864u;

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

    A830RpPassMeta meta{};
    meta.pass_draws        = 2u;
    meta.drawn_color_mask  = 3u;
    meta.uses_fb_fetch     = 1u;
    meta.fb_fetch_mask     = 1u;
    meta.has_subpass_scissor = 1u;

    A830RpPlanResult plan{};
    assert(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 262144u, &plan) == A830_EMIT_OK);
    assert(plan.use_gmem == 1u);
    assert(plan.num_tiles == 4u); // 1248x672 -> 1x4 = 4 tiles on 1206x2622!

    uint32_t slab[8 * 16]{};
    uint32_t validMask = 0u;
    assert(a830_rp_build_fbfetch_slab(&plan, slab, &validMask) == A830_EMIT_OK);
    assert((validMask & 1u) != 0u);

    const TestPso pso = makeTestPso(0x84000000ULL, 0x84001000ULL, 2u, false, true);
    std::vector<uint32_t> drawBuf(2048u, 0u);
    a830_bo_t drawBo{1ULL, 0x86000000ULL, drawBuf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
    a830_pm4_stream_t ds{};
    assert(a830_pm4_init(&ds, drawBuf.data(), static_cast<uint32_t>(drawBuf.size()),
                         &drawBo, drawBo.iova) == A830_OK);

    a830_draw_fast_t draw{};
    draw.vs = &pso.vs; draw.vs_iova = pso.pl.vs_va;
    draw.fs = &pso.fs; draw.fs_iova = pso.pl.fs_va;
    draw.primitive_type = A830_PRIM_TRIANGLE;
    draw.vertex_count = 3u;
    draw.instance_count = 1u;
    draw.viewport = { 0.0, 0.0, static_cast<double>(rtW), static_cast<double>(rtH), 0.0, 1.0 };
    draw.scissor = { 100u, 200u, 230u, 230u };
    draw.color_blend_mask = 3u;

    const uint64_t slabVa = 0x91000040ULL;
    uint32_t scOff[2] = { UINT32_MAX, UINT32_MAX };
    A830MidPassBarrierPatch barPatch{};
    for (uint32_t d = 0u; d < 2u; ++d) {
        if (d == 1u) {
            assert(a830_rp_emit_patchable_fb_barrier_slot(&ds, &barPatch.word_off) == A830_OK);
        }
        a830_draw_dyn_state_t dyn{};
        dyn.fb_fetch_indirect_iova = slabVa;
        dyn.emit_fb_fetch_indirect = (d == 0u) ? 1u : 0u;
        dyn.out_sc_cntl_patch_off  = &scOff[d];
        dyn.use_dirty_mask = 1u;
        dyn.dirty_mask = (d == 0u) ? A830_DRAW_DIRTY_ALL : 0u;
        assert(a830_pm4_emit_draw_direct(&ds, &draw, &pso.tpl, &dyn) == A830_OK);
        if (d == 0u) assert(scOff[0] != UINT32_MAX);
        else         assert(scOff[1] == UINT32_MAX);
    }

    a830_rp_patch_draw_cs(drawBuf.data(), ds.word_count, plan.use_gmem,
                          scOff, 1u, &barPatch, 1u);
    assert(((drawBuf[scOff[0]] >> 3u) & 0x3u) == 3u);
    assert(count_event7(drawBuf.data() + barPatch.word_off, 8u, A830_EV_SUBPASS_SLICE_FENCE) == 1u);
    assert(count_type7_op(drawBuf.data(), ds.word_count, A830_CP_LOAD_STATE6_FRAG) == 1u);
    uint32_t ib2Pkts = 0u;
    assert(a830_pm4_validate(drawBuf.data(), ds.word_count, &ib2Pkts) == A830_OK);

    MockDirectIb1 ib1;
    ib1.reset(65536u);
    A830DirectIb1Ops ops = ib1.ops();
    assert(a830_rp_stitch_ib1_with_draw_cs_ex(&ops, &plan, &meta,
                                              drawBo.iova, ds.word_count, 262144u, nullptr) == A830_EMIT_OK);
    ib1.validateAll();
    assert(ib1.segs.size() == 1u);
    const uint32_t ib1TileCalls = count_type7_op(ib1.segs[0].words.data(), ib1.segs[0].used,
                                                 A830_CP_INDIRECT_BUFFER);
    assert(ib1TileCalls == 4u);
    std::printf("  [PASS] test_k90_1206x2622_4tile_gmem_ib2_fbfetch (1 seg, ib1=%u dw, ib2=%u dw, tileCalls=%u)\n",
                ib1.segs[0].used, ds.word_count, ib1TileCalls);
}

void test_metal_default_winding_cw_and_cull() {
    const TestPso pso = makeTestPso(0x84000000ULL, 0x84001000ULL);
    assert(pso.pl.front_facing_cw == 1u);
    assert(pso.pl.cull_mode == A830_CB_CULL_NONE);

    struct Case {
        const char *name;
        uint8_t     cullMode;
        uint8_t     winding;
        uint32_t    expectLow3; // bit0=CULL_FRONT, bit1=CULL_BACK, bit2=FRONT_CW
    };
    const Case kCases[] = {
        { "default-CW-no-cull",      A830_CULL_NONE,  A830_WINDING_CW,  0x4u },
        { "default-CW-cull-front",   A830_CULL_FRONT, A830_WINDING_CW,  0x5u }, // MercuryPosterExtension rasterizeBackground
        { "CW-cull-back",            A830_CULL_BACK,  A830_WINDING_CW,  0x6u },
        { "explicit-CCW-no-cull",    A830_CULL_NONE,  A830_WINDING_CCW, 0x0u },
        { "explicit-CCW-cull-front", A830_CULL_FRONT, A830_WINDING_CCW, 0x1u },
    };

    for (const Case &tc : kCases) {
        uint32_t words[512]{};
        a830_pm4_stream_t st{};
        assert(a830_pm4_init(&st, words, 512u, nullptr, 0x80000000ULL) == A830_OK);
        a830_draw_fast_t draw{};
        draw.vs = &pso.vs; draw.vs_iova = pso.pl.vs_va;
        draw.fs = &pso.fs; draw.fs_iova = pso.pl.fs_va;
        draw.primitive_type = A830_PRIM_TRIANGLE;
        draw.vertex_count   = 3u;
        draw.instance_count = 1u;
        draw.cull_mode      = tc.cullMode;
        draw.winding        = tc.winding;
        draw.viewport       = { 0.0, 0.0, 64.0, 64.0, 0.0, 1.0 };
        draw.scissor        = { 0u, 0u, 64u, 64u };
        a830_draw_dyn_state_t dyn{};
        dyn.use_dirty_mask = 1u;
        dyn.dirty_mask = A830_DRAW_DIRTY_ALL;
        assert(a830_pm4_emit_draw_direct(&st, &draw, &pso.tpl, &dyn) == A830_OK);

        uint32_t suCntl = 0u;
        assert(find_last_reg(words, st.word_count, A830_REG_GRAS_SU_CNTL, &suCntl));
        if ((suCntl & 0x7u) != tc.expectLow3) {
            std::fprintf(stderr, "FAIL %s: GRAS_SU_CNTL=0x%x low3=0x%x expect=0x%x\n",
                         tc.name, suCntl, suCntl & 0x7u, tc.expectLow3);
            assert(false);
        }
    }

    std::printf("  [PASS] test_metal_default_winding_cw_and_cull (default=0x4, CW+front=0x5, CW+back=0x6, CCW=0x0/0x1)\n");
}

void test_per_draw_dirty_mask_delta_emission() {
    const TestPso pipe1 = makeTestPso(0x84000000ULL, 0x84001000ULL, 1u, true, false);
    const TestPso pipe2 = makeTestPso(0x84002000ULL, 0x84003000ULL, 1u, true, true);

    auto makeVfd = [](uint64_t vbVa) -> a830_vfd_state_t {
        a830_vfd_state_t v{};
        v.binding_count = 1u;
        v.attr_count = 1u;
        v.vb_va[0] = vbVa;
        v.vb_size[0] = 4096u;
        v.vb_stride[0] = 16u;
        v.fetch_instr[0] = (0x36u << 20u) | (1u << 30u) | (1u << 31u);
        v.fetch_step_rate[0] = 1u;
        v.dest_cntl[0] = 0xFu;
        return v;
    };

    auto makeBaseDraw = [&](const TestPso &p) -> a830_draw_fast_t {
        a830_draw_fast_t d{};
        d.vs = &p.vs; d.vs_iova = p.pl.vs_va;
        d.fs = &p.fs; d.fs_iova = p.pl.fs_va;
        d.primitive_type = A830_PRIM_TRIANGLE;
        d.vertex_count   = 3u;
        d.instance_count = 1u;
        d.cull_mode      = A830_CULL_NONE;
        d.winding        = A830_WINDING_CW;
        d.viewport       = { 0.0, 0.0, 640.0, 480.0, 0.0, 1.0 };
        d.scissor        = { 0u, 0u, 640u, 480u };
        d.color_blend_mask = 1u;
        d.color_blend[0].blend_enable = 1u;
        d.color_blend[0].write_mask = 0xFu;
        d.blend_color[0] = 0.25f; d.blend_color[1] = 0.5f;
        d.blend_color[2] = 0.75f; d.blend_color[3] = 1.0f;
        d.depth_stencil.depth_test_enable = 1u;
        d.depth_stencil.depth_write_enable = 1u;
        d.depth_stencil.depth_compare_func = A830_COMPARE_LESS;
        d.depth_stencil.stencil_test_enable = 1u;
        d.depth_stencil.front.compare_func = A830_COMPARE_ALWAYS;
        d.depth_stencil.back.compare_func  = A830_COMPARE_ALWAYS;
        d.depth_stencil.front.read_mask = d.depth_stencil.front.write_mask = 0xFFu;
        d.depth_stencil.back.read_mask  = d.depth_stencil.back.write_mask  = 0xFFu;
        d.stencil_ref_front = d.stencil_ref_back = 7u;
        return d;
    };

    auto runRepeat = [](const TestPso &p, a830_draw_fast_t draw, a830_vfd_state_t vfd,
                        uint32_t count, std::vector<uint32_t> &outBuf) -> uint32_t {
        outBuf.assign(16384u, 0u);
        a830_bo_t bo{1ULL, 0x98000000ULL, outBuf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
        a830_pm4_stream_t st{};
        assert(a830_pm4_init(&st, outBuf.data(), static_cast<uint32_t>(outBuf.size()), &bo, bo.iova) == A830_OK);
        for (uint32_t d = 0u; d < count; ++d) {
            draw.vertex_start = d * 3u;
            a830_draw_dyn_state_t dyn{};
            dyn.vfd = &vfd;
            dyn.use_dirty_mask = 1u;
            dyn.dirty_mask = (d == 0u) ? A830_DRAW_DIRTY_ALL : 0u;
            assert(a830_pm4_emit_draw_direct(&st, &draw, &p.tpl, &dyn) == A830_OK);
        }
        return st.word_count;
    };

    // 1. 10 identical draws vs 1 draw: verify 0 fixed-state re-emits and >65% IB2 reduction!
    const a830_vfd_state_t vfd0 = makeVfd(0x87000000ULL);
    const a830_draw_fast_t baseDraw = makeBaseDraw(pipe1);
    std::vector<uint32_t> buf1, buf10;
    const uint32_t dw1 = runRepeat(pipe1, baseDraw, vfd0, 1u, buf1);
    const uint32_t dw10 = runRepeat(pipe1, baseDraw, vfd0, 10u, buf10);
    const auto d10 = slice_draws(buf10.data(), dw10);
    assert(d10.size() == 10u);
    for (size_t di = 1u; di < 10u; ++di) {
        const uint32_t b = d10[di].first, e = d10[di].second;
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_GRAS_SU_CNTL));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_GRAS_CL_VIEWPORT(0)));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_GRAS_SC_SCREEN_SCISSOR(0)));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_GRAS_SC_VIEWPORT_SCISSOR(0)));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_A6XX_RB_BLEND_CNTL));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_A6XX_RB_DEPTH_CNTL));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_A6XX_RB_STENCIL_CNTL));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_A6XX_RB_STENCIL_REF_CNTL));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_SP_UPDATE_CNTL));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_A6XX_SP_PS_CONFIG));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_GRAS_LRZ_CNTL));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_A6XX_VFD_CNTL_0));
        assert(!slice_has_reg(buf10.data(), b, e, A830_REG_A6XX_VFD_VERTEX_BUFFER_BASE(0)));
    }
    const double reductionPct = 100.0 * (1.0 - static_cast<double>(dw10) /
                                               static_cast<double>(dw1 * 10u));
    assert(reductionPct > 65.0);

    // 2. Single-state toggle precision checks across 11 draws.
    std::vector<uint32_t> togBuf(16384u, 0u);
    a830_bo_t togBo{1ULL, 0x98000000ULL, togBuf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
    a830_pm4_stream_t tst{};
    assert(a830_pm4_init(&tst, togBuf.data(), static_cast<uint32_t>(togBuf.size()), &togBo, togBo.iova) == A830_OK);
    tst.lrz_valid = 1u;
    tst.lrz_clear_dir = 1u;
    tst.lrz_depth_fmt = static_cast<uint8_t>(A830_DEPTH6_32);
    a830_draw_fast_t td = baseDraw;
    a830_vfd_state_t tvfd = vfd0;
    auto emitT = [&](const TestPso &p, uint32_t dirty, bool emitFb = false) {
        a830_draw_dyn_state_t dyn{};
        dyn.vfd = &tvfd;
        dyn.use_dirty_mask = 1u;
        dyn.dirty_mask = dirty;
        if (emitFb) {
            dyn.fb_fetch_indirect_iova = 0x91000040ULL;
            dyn.emit_fb_fetch_indirect = 1u;
        }
        assert(a830_pm4_emit_draw_direct(&tst, &td, &p.tpl, &dyn) == A830_OK);
    };
    emitT(pipe1, A830_DRAW_DIRTY_ALL);                                     // draw 0: baseline
    td.viewport.origin_x = 16.0; td.viewport.origin_y = 8.0;
    emitT(pipe1, A830_DRAW_DIRTY_VIEWPORT);                                // draw 1: viewport only
    td.viewport.height = -480.0;
    emitT(pipe1, A830_DRAW_DIRTY_VIEWPORT | A830_DRAW_DIRTY_RAST);         // draw 2: flip FRONT_CW
    td.scissor.x = 32u; td.scissor.width = 200u;
    emitT(pipe1, A830_DRAW_DIRTY_SCISSOR);                                 // draw 3: scissor only
    td.cull_mode = A830_CULL_FRONT;
    emitT(pipe1, A830_DRAW_DIRTY_RAST);                                    // draw 4: cull/winding only
    td.blend_color[0] = 1.0f; td.blend_color[1] = 0.0f; td.blend_color[2] = 0.5f; td.blend_color[3] = 0.5f;
    emitT(pipe1, A830_DRAW_DIRTY_BLEND_CONST);                             // draw 5: blend color only
    td.stencil_ref_front = td.stencil_ref_back = 0x13u;
    emitT(pipe1, A830_DRAW_DIRTY_STENCIL_REF);                             // draw 6: stencil ref only
    td.depth_stencil.depth_write_enable = 0u;
    emitT(pipe1, A830_DRAW_DIRTY_DEPTH_STENCIL | A830_DRAW_DIRTY_LRZ_VRS); // draw 7: depth_write 1->0
    td.vs = &pipe2.vs; td.vs_iova = pipe2.pl.vs_va;
    td.fs = &pipe2.fs; td.fs_iova = pipe2.pl.fs_va;
    emitT(pipe2, A830_DRAW_DIRTY_SP_CONFIG, true);                         // draw 8: PSO + fb_fetch
    emitT(pipe2, 0u, false);                                               // draw 9: repeated PSO
    tvfd.vb_va[0] = 0x87004000ULL;
    emitT(pipe2, A830_DRAW_DIRTY_VFD);                                     // draw 10: VFD only

    const auto dt = slice_draws(togBuf.data(), tst.word_count);
    assert(dt.size() == 11u);
    const uint32_t *tw = togBuf.data();
    assert(slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_GRAS_CL_VIEWPORT(0)));
    assert(slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_GRAS_SC_VIEWPORT_SCISSOR(0)));
    assert(!slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_GRAS_SC_SCREEN_SCISSOR(0)));
    assert(!slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_A6XX_RB_BLEND_CNTL));
    assert(!slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_A6XX_RB_DEPTH_CNTL));
    assert(!slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_SP_UPDATE_CNTL));
    assert(!slice_has_reg(tw, dt[1].first, dt[1].second, A830_REG_A6XX_VFD_CNTL_0));
    uint32_t su2 = 0u;
    assert(slice_has_reg(tw, dt[2].first, dt[2].second, A830_REG_GRAS_CL_VIEWPORT(0)));
    assert(slice_has_reg(tw, dt[2].first, dt[2].second, A830_REG_GRAS_SU_CNTL, &su2));
    assert((su2 & 0x4u) == 0u);
    assert(slice_has_reg(tw, dt[3].first, dt[3].second, A830_REG_GRAS_SC_SCREEN_SCISSOR(0)));
    assert(!slice_has_reg(tw, dt[3].first, dt[3].second, A830_REG_GRAS_CL_VIEWPORT(0)));
    assert(!slice_has_reg(tw, dt[3].first, dt[3].second, A830_REG_GRAS_SU_CNTL));
    uint32_t su4 = 0u;
    assert(slice_has_reg(tw, dt[4].first, dt[4].second, A830_REG_GRAS_SU_CNTL, &su4));
    assert((su4 & 0x7u) == 0x1u); // CULL_FRONT=1, flipped FRONT_CW=0 because height is -480
    assert(!slice_has_reg(tw, dt[4].first, dt[4].second, A830_REG_GRAS_CL_VIEWPORT(0)));
    assert(!slice_has_reg(tw, dt[4].first, dt[4].second, A830_REG_GRAS_SC_SCREEN_SCISSOR(0)));
    assert(slice_has_reg(tw, dt[5].first, dt[5].second, A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32));
    assert(!slice_has_reg(tw, dt[5].first, dt[5].second, A830_REG_A6XX_RB_BLEND_CNTL));
    assert(!slice_has_reg(tw, dt[5].first, dt[5].second, A830_REG_GRAS_SU_CNTL));
    uint32_t sref6 = 0u;
    assert(slice_has_reg(tw, dt[6].first, dt[6].second, A830_REG_A6XX_RB_STENCIL_REF_CNTL, &sref6));
    assert((sref6 & 0xFFu) == 0x13u);
    assert(!slice_has_reg(tw, dt[6].first, dt[6].second, A830_REG_A6XX_RB_DEPTH_CNTL));
    assert(!slice_has_reg(tw, dt[6].first, dt[6].second, A830_REG_A6XX_RB_STENCIL_CNTL));
    assert(slice_has_reg(tw, dt[7].first, dt[7].second, A830_REG_A6XX_RB_DEPTH_CNTL));
    assert(slice_has_reg(tw, dt[7].first, dt[7].second, A830_REG_GRAS_LRZ_CNTL));
    assert(!slice_has_reg(tw, dt[7].first, dt[7].second, A830_REG_GRAS_SU_CNTL));
    assert(!slice_has_reg(tw, dt[7].first, dt[7].second, A830_REG_A6XX_RB_BLEND_CNTL));
    assert(slice_has_reg(tw, dt[8].first, dt[8].second, A830_REG_SP_UPDATE_CNTL));
    assert(slice_has_reg(tw, dt[8].first, dt[8].second, A830_REG_A6XX_SP_PS_CONFIG));
    assert(!slice_has_reg(tw, dt[9].first, dt[9].second, A830_REG_SP_UPDATE_CNTL));
    assert(!slice_has_reg(tw, dt[9].first, dt[9].second, A830_REG_A6XX_SP_PS_CONFIG));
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
        lst.lrz_depth_fmt = static_cast<uint8_t>(A830_DEPTH6_32);

        a830_draw_fast_t ld{};
        ld.vs = &pipe1.vs; ld.vs_iova = pipe1.pl.vs_va;
        ld.fs = &pipe1.fs; ld.fs_iova = pipe1.pl.fs_va;
        ld.primitive_type = A830_PRIM_TRIANGLE;
        ld.vertex_count = 3u; ld.instance_count = 1u;
        ld.viewport = { 0.0, 0.0, 64.0, 64.0, 0.0, 1.0 };
        ld.scissor = { 0u, 0u, 64u, 64u };
        ld.depth_stencil.depth_test_enable = 1u;
        ld.depth_stencil.depth_write_enable = 1u;
        ld.depth_stencil.depth_compare_func = A830_COMPARE_LESS;

        uint8_t lrzMut = 0u;
        a830_draw_dyn_state_t ldyn{};
        ldyn.use_dirty_mask = 1u;
        ldyn.dirty_mask = A830_DRAW_DIRTY_DEPTH_STENCIL; // LRZ_VRS intentionally NOT set
        ldyn.out_lrz_changed = &lrzMut;
        assert(a830_pm4_emit_draw_direct(&lst, &ld, &pipe1.tpl, &ldyn) == A830_OK);
        assert(lrzMut == 1u && lst.lrz_dir == 1u && lst.lrz_valid == 1u);
        uint32_t lrzVal1 = 0u;
        assert(slice_has_reg(lwords, 0u, lst.word_count, A830_REG_GRAS_LRZ_CNTL, &lrzVal1));
        assert((lrzVal1 & 1u) == 1u);

        const uint32_t off2 = lst.word_count;
        lrzMut = 0u;
        ld.depth_stencil.depth_compare_func = A830_COMPARE_GREATER; // direction flip invalidates LRZ!
        assert(a830_pm4_emit_draw_direct(&lst, &ld, &pipe1.tpl, &ldyn) == A830_OK);
        assert(lrzMut == 1u && lst.lrz_valid == 0u);
        uint32_t lrzVal2 = 0xFFFFFFFFu;
        assert(slice_has_reg(lwords, off2, lst.word_count, A830_REG_GRAS_LRZ_CNTL, &lrzVal2));
        assert(lrzVal2 == 0u);
    }

    // 4. Regression (opaque Draw 0 -> setBlendColor -> blended Draw 1 without BLEND_CONST dirty)
    {
        auto fbits = [](float v) -> uint32_t {
            uint32_t u = 0u;
            std::memcpy(&u, &v, sizeof(u));
            return u;
        };
        uint32_t bwords[1024]{};
        a830_pm4_stream_t bst{};
        assert(a830_pm4_init(&bst, bwords, 1024u, nullptr, 0x80000000ULL) == A830_OK);

        a830_draw_fast_t bd{};
        bd.vs = &pipe1.vs; bd.vs_iova = pipe1.pl.vs_va;
        bd.fs = &pipe1.fs; bd.fs_iova = pipe1.pl.fs_va;
        bd.primitive_type = A830_PRIM_TRIANGLE;
        bd.vertex_count = 3u; bd.instance_count = 1u;
        bd.viewport = { 0.0, 0.0, 64.0, 64.0, 0.0, 1.0 };
        bd.scissor = { 0u, 0u, 64u, 64u };
        bd.color_blend_mask = 0u;

        a830_draw_dyn_state_t bdyn{};
        bdyn.use_dirty_mask = 1u;
        bdyn.dirty_mask = A830_DRAW_DIRTY_ALL;
        assert(a830_pm4_emit_draw_direct(&bst, &bd, &pipe1.tpl, &bdyn) == A830_OK);
        assert(!slice_has_reg(bwords, 0u, bst.word_count, A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32));

        bd.blend_color[0] = 0.25f; bd.blend_color[1] = 0.5f;
        bd.blend_color[2] = 0.75f; bd.blend_color[3] = 1.0f;
        bd.color_blend_mask = 1u;
        bd.color_blend[0].blend_enable = 1u;
        bd.color_blend[0].write_mask = 0xFu;
        bdyn.dirty_mask = A830_DRAW_DIRTY_BLEND; // intentionally omit A830_DRAW_DIRTY_BLEND_CONST
        const uint32_t boff1 = bst.word_count;
        assert(a830_pm4_emit_draw_direct(&bst, &bd, &pipe1.tpl, &bdyn) == A830_OK);
        for (uint32_t ch = 0u; ch < 4u; ++ch) {
            uint32_t got = 0u;
            assert(slice_has_reg(bwords, boff1, bst.word_count,
                                 A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32 + ch, &got));
            assert(got == fbits(bd.blend_color[ch]));
        }

        bd.blend_color[0] = 0.8f; bd.blend_color[1] = 0.6f;
        bd.blend_color[2] = 0.4f; bd.blend_color[3] = 0.2f;
        bdyn.dirty_mask = A830_DRAW_DIRTY_BLEND_CONST;
        const uint32_t boff2 = bst.word_count;
        assert(a830_pm4_emit_draw_direct(&bst, &bd, &pipe1.tpl, &bdyn) == A830_OK);
        assert(!slice_has_reg(bwords, boff2, bst.word_count, A830_REG_A6XX_RB_BLEND_CNTL));
        for (uint32_t ch = 0u; ch < 4u; ++ch) {
            uint32_t got = 0u;
            assert(slice_has_reg(bwords, boff2, bst.word_count,
                                 A830_REG_A6XX_RB_BLEND_CONSTANT_RED_FP32 + ch, &got));
            assert(got == fbits(bd.blend_color[ch]));
        }
    }

    std::printf("  [PASS] test_per_draw_dirty_mask_delta_emission (1-draw=%u dw, 10-draw=%u dw, reduction=%.1f%%, 11 toggles + LRZ flip + opaque->blend const OK!)\n",
                dw1, dw10, reductionPct);
}

} // namespace

int main() {
    std::printf("Running Pure 1-Pass C/C++20 pm4-a830 Host tests (ZERO CABI / ZERO Rust)...\n");
    test_descriptors_ssbo_ubo_ycbcr();
    test_sampler_cubic_and_filter_matrix();
    test_3d_sysmem_and_gmem_batch_emit();
    test_gfx_bindless_uche_dirty_clean();
    test_const_tail_zero_and_pkt4_range_guard();
    test_partial_render_area_and_viewport_scissor();
    test_a2d_linear_to_ubwc5_emitter();
    test_k90_1206x2622_4tile_gmem_ib2_fbfetch();
    test_metal_default_winding_cw_and_cull();
    test_per_draw_dirty_mask_delta_emission();
    std::printf("ALL 1-PASS PM4-A830 HOST TESTS PASSED!\n");
    return 0;
}
