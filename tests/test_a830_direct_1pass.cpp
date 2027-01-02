// SPDX-License-Identifier: BSD-2-Clause-Patent
// Stage 3.5a standalone host suite (strictly NO pm4_a830_cabi.cpp linkage).
// Proves the 1-Pass Direct-to-IB modules are completely self-contained:
//   1. SYSMEM Turbo 3 consecutive draw_cs passes stitched (single preamble, 0 extra CCU_CNTL,
//      single ensure/commit per normal SYSMEM pass)
//   2. GMEM 4-tile + fb_fetch direct slab VA + GRAS_SC_CNTL self-patch (GMEM=3 / SYSMEM=1)
//   3. 0-draw / clear-only / DONT_CARE pass (0 CP_INDIRECT_BUFFER, LOAD_CLEAR emitted)
//   4. Mid-pass fb_fetch 8-dw barrier slot in-place patch (GMEM vs SYSMEM)
//   5. Sparse memoryless MRT pruning (in-place, indices preserved, sole RT kept)
//   6. Blit ops: optc_boundary_sentinel 61x57 copyRect={50,46,11,11}, non-64B B2T, clear_2d,
//      and a830_pm4_emit_fence_to_stream byte-exact vs legacy fence packets
//   7. a830_pso_fill_draw_template / wrapper / a830_pm4_compile_pso_draw_state SDS validation
//   8. SYSMEM multi-MRT MSAA resolve end budget
//   9. Prepass color-only preserves depth pre-clear sync
//  10. 64-draw fb_fetch: single CP_LOAD_STATE6_FRAG indirect, 63 x 8-dw barrier slots, 0 backpatches
//  11. a830_pm4_emit_draw_direct uploads VS driver_params_words > 0 via CP_LOAD_STATE6_GEOM
//  12. 8-MRT + Depth + Stencil (10 LOAD_CLEAR) SYSMEM pass fits in single exact ensure/commit

#include "a830_pm4/a830_blit_ops.h"
#include "a830_pm4/a830_hw_regs.h"
#include "a830_pm4/a830_mtl_bridge.hpp"
#include "a830_pm4/a830_pm4_encoder.h"
#include "a830_pm4/pso_sds_a830.h"
#include "a830_pm4/render_pass_a830.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
            std::abort();                                                                \
        }                                                                                \
    } while (0)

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
    uint32_t lastEnsureMinDw = 0u;
    uint32_t ensureCalls = 0u;
    uint32_t commitCalls = 0u;

    void reset(uint32_t cap = 16384u) {
        segCap = cap;
        nextIova = UINT64_C(0x80000000);
        segs.clear();
        ccuColorDirty = 0u;
        ccuDepthDirty = 0u;
        ucheDirty = 0u;
        inComputeMode = 0u;
        sysmemEndDeferred = 0u;
        lastEnsureMinDw = 0u;
        ensureCalls = 0u;
        commitCalls = 0u;
    }

    a830_pm4_stream_t *ensure(uint32_t minDw) {
        ++ensureCalls;
        lastEnsureMinDw = minDw;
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
            if (!segs.empty() && segs.size() > 1u) {
                cur.stream.flags = 0u;
            }
        }
        return &segs.back().stream;
    }

    void commit() {
        ++commitCalls;
        if (!segs.empty()) {
            segs.back().used = segs.back().stream.word_count;
        }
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
            CHECK(a830_pm4_validate(seg.words.data(), seg.used, &pkts) == A830_OK);
        }
    }
};

struct RegWrite {
    uint32_t reg;
    uint32_t val;
};

struct PktView {
    bool isType7;
    uint32_t op;
    uint32_t payloadOff;
    uint32_t payloadWords;
};

void walkPackets(const uint32_t *words, uint32_t count,
                 std::vector<RegWrite> *outRegs,
                 std::vector<PktView> *outPkts) {
    uint32_t off = 0u;
    while (off < count) {
        a830_pm4_packet_info_t info{};
        CHECK(a830_pm4_plan(words + off, count - off, &info));
        if (!info.is_type7) {
            if (outRegs) {
                for (uint32_t k = 0u; k < info.payload_words; ++k) {
                    outRegs->push_back({info.reg_or_opcode + k, words[off + 1u + k]});
                }
            }
        } else if (outPkts) {
            outPkts->push_back({true, info.reg_or_opcode, off + 1u, info.payload_words});
        }
        off += info.total_words;
    }
    CHECK(off == count);
}

uint32_t countRegWrites(const std::vector<RegWrite> &regs, uint32_t reg) {
    uint32_t n = 0u;
    for (const auto &rw : regs) {
        if (rw.reg == reg) ++n;
    }
    return n;
}

uint32_t countType7(const std::vector<PktView> &pkts, uint32_t op) {
    uint32_t n = 0u;
    for (const auto &p : pkts) {
        if (p.isType7 && p.op == op) ++n;
    }
    return n;
}

uint32_t countEvent7(const uint32_t *words, const std::vector<PktView> &pkts, uint32_t ev) {
    uint32_t n = 0u;
    for (const auto &p : pkts) {
        if (p.isType7 && p.op == A830_CP_EVENT_WRITE7 && p.payloadWords == 1u) {
            if ((words[p.payloadOff] & 0xFFu) == ev) ++n;
        }
    }
    return n;
}

A830RenderPassAttachmentDesc makeLinearColorAtt(uint64_t va, uint32_t w, uint32_t h,
                                                 uint16_t fmt, uint8_t load, uint8_t store) {
    A830RenderPassAttachmentDesc a{};
    a.va = va;
    a.stride_bytes = (w * 4u + 63u) & ~63u;
    a.size_bytes = static_cast<uint64_t>(a.stride_bytes) * ((h + 3u) & ~3u);
    a.width = w;
    a.height = h;
    a.pixel_format = fmt;
    a.layout = A830_LAYOUT_LINEAR;
    a.load_action = load;
    a.store_action = store;
    return a;
}

void makeDummyPsoQuartet(A830RenderPipelinePayload &pl,
                         A830RenderPipelineMrtExtPayload &mrt,
                         A830RenderPipelineLinkageExtPayload &link,
                         A830RenderPipelineExt2Payload &ext2) {
    std::memset(&pl, 0, sizeof(pl));
    std::memset(&mrt, 0, sizeof(mrt));
    std::memset(&link, 0, sizeof(link));
    std::memset(&ext2, 0, sizeof(ext2));

    pl.vs_va = UINT64_C(0x40001000);
    pl.fs_va = UINT64_C(0x40002000);
    pl.vs_instrlen = 4u;
    pl.fs_instrlen = 6u;
    pl.vs_full_regs = 4u;
    pl.vs_half_regs = 2u;
    pl.fs_full_regs = 4u;
    pl.fs_half_regs = 2u;
    pl.vs_out_count = 1u;
    pl.vs_out_reg[0] = 0u;
    pl.vs_vpc_dst[0] = 0u;
    pl.vpc_stride = 4u;
    pl.pos_loc = 0u;
    pl.psize_loc = 255u;
    pl.num_nonpos_var = 0u;
    pl.ps_ij_persp_pixel_regid = 0xFCu;
    pl.ps_output_regid = 0u;
    pl.vfd_vertex_regid = 0xFCu;
    pl.vfd_instance_regid = 0xFCu;
    pl.front_facing_cw = 1u;
    pl.mrt0_format = A830_CB_FMT_BGRA8_UNORM;
    pl.color_write_mask = 0xFu;
    pl.fs_flags = (1u << 8u); /* fb_fetch RT0 */

    mrt.mrt_count = 1u;
    mrt.fs_depth_regid = 0xFCu;
    mrt.fs_smask_regid = 0xFCu;
    mrt.mrts[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
    mrt.mrts[0].color_write_mask = 0xFu;
    mrt.mrts[0].ps_output_regid = 0u;

    link.sp_out_reg_count = 1u;
    link.sp_vpc_dst_count = 1u;
    for (uint32_t i = 0u; i < 7u; ++i) link.fs_ij_regid[i] = 0xFCu;
    link.fs_face_regid = 0xFCu;
    link.fs_sample_id_regid = 0xFCu;
    link.fs_sample_mask_in_regid = 0xFCu;
    link.fs_coord_xy_regid = 0xFCu;
    link.fs_coord_zw_regid = 0xFCu;
    link.fs_stencilref_regid = 0xFCu;
    link.layer_loc = 255u;
    link.viewport_loc = 255u;
    link.primid_loc = 255u;
    link.viewid_loc = 255u;
    link.flags = A830_LINK_FLAG_PREFETCH_END_OF_QUAD;

    ext2.clip_dist_03_loc = 255u;
    ext2.clip_dist_47_loc = 255u;
    ext2.vs_pvtmem_va = UINT64_C(0x40010000);
    ext2.vs_pvtmem_size_per_item = 64u;
    ext2.vs_pvtmem_total_size = 65536u;
}

void test1_sysmem_turbo_3_passes() {
    MockDirectIb1 ib1;
    ib1.reset();
    A830DirectIb1Ops ops = ib1.ops();

    a830_pm4_stream_t *s0 = ops.ensure(ops.ctx, 256u);
    CHECK(a830_pm4_emit_preamble_a830(s0, 0ULL, 0ULL) == A830_OK);
    const uint32_t preambleEnd = s0->word_count;
    ops.commit(ops.ctx);

    for (uint32_t i = 0u; i < 3u; ++i) {
        A830RenderPassBeginPayload rp{};
        rp.render_width = 1206u;
        rp.render_height = 2622u;
        rp.sample_count = 1u;
        rp.render_mode = A830_RENDER_MODE_SYSMEM;
        rp.color_count = 1u;
        rp.colors[0] = makeLinearColorAtt(UINT64_C(0x50000000), 1206u, 2622u,
                                          A830_CB_FMT_BGRA8_UNORM, A830_LOAD_LOAD, A830_STORE_STORE);
        A830RpPassMeta meta{};
        meta.pass_draws = 1u;
        A830RpPlanResult plan; /* Intentionally uninitialized: verifies full init contract. */
        CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 16384u, &plan) == A830_EMIT_OK);
        CHECK(plan.use_gmem == 0u);
        CHECK(plan.defer_sysmem_end == 1u);
        const uint32_t prevEnsure = ib1.ensureCalls;
        const uint32_t prevCommit = ib1.commitCalls;
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &plan, &meta,
                                              UINT64_C(0x90000000) + i * 0x1000u, 8u, 16384u) == A830_EMIT_OK);
        CHECK(ib1.ensureCalls == prevEnsure + 1u);
        CHECK(ib1.commitCalls == prevCommit + 1u);
    }

    CHECK(ib1.segs.size() == 1u);
    CHECK(ib1.sysmemEndDeferred == 1u);
    CHECK(ib1.ccuColorDirty == 1u);
    CHECK(ib1.inComputeMode == 0u);
    ib1.validateAll();

    std::vector<RegWrite> preRegs, passRegs;
    std::vector<PktView> passPkts;
    walkPackets(ib1.segs[0].words.data(), preambleEnd, &preRegs, nullptr);
    walkPackets(ib1.segs[0].words.data() + preambleEnd, ib1.segs[0].used - preambleEnd,
                &passRegs, &passPkts);
    CHECK(countRegWrites(preRegs, A830_REG_RB_CCU_CACHE_CNTL) == 1u);
    CHECK(countRegWrites(passRegs, A830_REG_RB_CCU_CACHE_CNTL) == 0u);
    CHECK(countType7(passPkts, A830_CP_INDIRECT_BUFFER) == 3u);
    std::printf("  [PASS] test1_sysmem_turbo_3_passes (ib1=%u dw, ccu_after_preamble=0, ib2=3)\n",
                ib1.segs[0].used);
}

void test2_gmem_4tile_and_fbfetch_self_patch() {
    A830RenderPassBeginPayload rp{};
    rp.render_width = 1024u;
    rp.render_height = 1024u;
    rp.sample_count = 1u;
    rp.render_mode = A830_RENDER_MODE_GMEM;
    rp.color_count = 2u;
    for (uint32_t i = 0u; i < 2u; ++i) {
        A830RenderPassAttachmentDesc a{};
        a.va = UINT64_C(0x52000000) + i * UINT64_C(0x02000000);
        a.stride_bytes = 1024u * 16u; /* RGBA32F -> 16 MiB per RT, 32 MiB total > 12 MiB GMEM */
        a.size_bytes = static_cast<uint64_t>(a.stride_bytes) * 1024u;
        a.width = 1024u;
        a.height = 1024u;
        a.pixel_format = A830_CB_FMT_RGBA32_FLOAT;
        a.layout = A830_LAYOUT_LINEAR;
        a.load_action = A830_LOAD_CLEAR;
        a.store_action = A830_STORE_STORE;
        rp.colors[i] = a;
    }
    A830RpPassMeta meta{};
    meta.pass_draws = 4u;
    meta.uses_fb_fetch = 1u;
    meta.fb_fetch_mask = 0x3u;
    meta.drawn_color_mask = 0x3u;
    A830RpPlanResult plan; /* Intentionally uninitialized. */
    CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 16384u, &plan) == A830_EMIT_OK);
    CHECK(plan.use_gmem == 1u);
    CHECK(plan.num_tiles >= 4u);

    uint32_t slab[8 * 16]{};
    uint32_t validMask = 0u;
    CHECK(a830_rp_build_fbfetch_slab(&plan, slab, &validMask) == A830_EMIT_OK);
    CHECK(validMask == 0x3u);
    CHECK(std::memcmp(&slab[0], &slab[2 * 16], 16u * sizeof(uint32_t)) == 0);

    A830RenderPipelinePayload pl{};
    A830RenderPipelineMrtExtPayload mrt{};
    A830RenderPipelineLinkageExtPayload link{};
    A830RenderPipelineExt2Payload ext2{};
    makeDummyPsoQuartet(pl, mrt, link, ext2);
    a830_ir3_shader_t vs{}, fs{};
    a830_pso_draw_template_t pso{};
    a830_pso_fill_draw_template(&pl, &mrt, &link, &ext2, &vs, &fs, &pso);
    pso.fb_fetch_ntex = 1u;
    pso.fb_fetch_use_indirect = 1u;

    const uint64_t slabVa = UINT64_C(0x91000040);
    uint32_t scOff = UINT32_MAX;
    a830_draw_dyn_state_t dyn{};
    dyn.fb_fetch_indirect_iova = slabVa;
    dyn.emit_fb_fetch_indirect = 1u;
    dyn.out_sc_cntl_patch_off = &scOff;
    dyn.use_dirty_mask = 1u;
    dyn.dirty_mask = A830_DRAW_DIRTY_ALL;

    a830_draw_fast_t draw{};
    draw.vs = &vs;
    draw.vs_iova = pl.vs_va;
    draw.fs = &fs;
    draw.fs_iova = pl.fs_va;
    draw.primitive_type = A830_PRIM_TRIANGLE;
    draw.vertex_count = 3u;
    draw.instance_count = 1u;
    draw.viewport = {0.0, 0.0, 1024.0, 1024.0, 0.0, 1.0};
    draw.scissor = {0u, 0u, 1024u, 1024u};
    draw.color_blend_mask = 0x3u;

    std::vector<uint32_t> drawBuf(2048u, 0u);
    a830_bo_t drawBo{1ULL, UINT64_C(0x90000000), drawBuf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
    a830_pm4_stream_t ds{};
    a830_pm4_init(&ds, drawBuf.data(), static_cast<uint32_t>(drawBuf.size()), &drawBo, drawBo.iova);
    CHECK(a830_pm4_emit_draw_direct(&ds, &draw, &pso, &dyn) == A830_OK);
    CHECK(scOff != UINT32_MAX);

    std::vector<uint32_t> gmemWords(drawBuf.begin(), drawBuf.begin() + ds.word_count);
    std::vector<uint32_t> sysWords(drawBuf.begin(), drawBuf.begin() + ds.word_count);

    /* Verify slab VA was written directly during draw recording (zero backpatches). */
    std::vector<RegWrite> preRegs;
    std::vector<PktView> prePkts;
    walkPackets(gmemWords.data(), static_cast<uint32_t>(gmemWords.size()), &preRegs, &prePkts);
    uint64_t seenTexBase = 0ULL;
    uint32_t seenTexBaseWrites = 0u;
    for (const auto &rw : preRegs) {
        if (rw.reg == A830_REG_A6XX_SP_PS_TEXMEMOBJ_BASE) {
            seenTexBase = (seenTexBase & 0xFFFFFFFF00000000ULL) | rw.val;
            ++seenTexBaseWrites;
        } else if (rw.reg == A830_REG_A6XX_SP_PS_TEXMEMOBJ_BASE + 1u) {
            seenTexBase = (seenTexBase & 0x00000000FFFFFFFFULL) | (static_cast<uint64_t>(rw.val) << 32u);
        }
    }
    CHECK(seenTexBaseWrites == 1u && seenTexBase == slabVa);
    CHECK(countType7(prePkts, A830_CP_LOAD_STATE6_FRAG) == 1u);
    for (const auto &pk : prePkts) {
        if (pk.isType7 && pk.op == A830_CP_LOAD_STATE6_FRAG) {
            CHECK(pk.payloadWords == 3u);
            const uint64_t loadVa = static_cast<uint64_t>(gmemWords[pk.payloadOff + 1u]) |
                                    (static_cast<uint64_t>(gmemWords[pk.payloadOff + 2u]) << 32u);
            CHECK(loadVa == slabVa);
        }
    }

    a830_rp_patch_draw_cs(gmemWords.data(), static_cast<uint32_t>(gmemWords.size()),
                          1u, &scOff, 1u, nullptr, 0u);
    a830_rp_patch_draw_cs(sysWords.data(), static_cast<uint32_t>(sysWords.size()),
                          0u, &scOff, 1u, nullptr, 0u);

    CHECK(((gmemWords[scOff] >> 3u) & 0x3u) == 3u);
    CHECK(((sysWords[scOff] >> 3u) & 0x3u) == 1u);

    uint32_t pkts = 0u;
    CHECK(a830_pm4_validate(gmemWords.data(), static_cast<uint32_t>(gmemWords.size()), &pkts) == A830_OK);
    CHECK(a830_pm4_validate(sysWords.data(), static_cast<uint32_t>(sysWords.size()), &pkts) == A830_OK);

    MockDirectIb1 ib1;
    ib1.reset();
    A830DirectIb1Ops ops = ib1.ops();
    CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &plan, &meta,
                                          UINT64_C(0x90000000), ds.word_count, 16384u) == A830_EMIT_OK);
    ib1.validateAll();
    uint32_t totalIb2 = 0u;
    for (const auto &seg : ib1.segs) {
        std::vector<PktView> p;
        walkPackets(seg.words.data(), seg.used, nullptr, &p);
        totalIb2 += countType7(p, A830_CP_INDIRECT_BUFFER);
    }
    CHECK(totalIb2 == plan.num_tiles);
    std::printf("  [PASS] test2_gmem_4tile_and_fbfetch_self_patch (tiles=%u, sc_gmem=3, sc_sys=1)\n",
                plan.num_tiles);
}

void test3_zero_draw_clear_and_dont_care() {
    MockDirectIb1 ib1Clear, ib1Dc;
    ib1Clear.reset();
    ib1Dc.reset();
    A830DirectIb1Ops opsC = ib1Clear.ops();
    A830DirectIb1Ops opsD = ib1Dc.ops();

    A830RenderPassBeginPayload rpC{};
    rpC.render_width = 256u;
    rpC.render_height = 256u;
    rpC.sample_count = 1u;
    rpC.render_mode = A830_RENDER_MODE_GMEM;
    rpC.color_count = 1u;
    rpC.colors[0] = makeLinearColorAtt(UINT64_C(0x55000000), 256u, 256u,
                                       A830_CB_FMT_RGBA8_UNORM, A830_LOAD_CLEAR, A830_STORE_STORE);
    rpC.colors[0].clear_value[0] = 0x3F800000u; /* r=1.0 */
    A830RpPassMeta meta{};
    A830RpPlanResult planC{}, planD{};
    CHECK(a830_rp_build_and_plan(&rpC, nullptr, 0u, nullptr, &meta, 16384u, &planC) == A830_EMIT_OK);
    CHECK(planC.use_gmem == 0u);
    CHECK(a830_rp_stitch_ib1_with_draw_cs(&opsC, &planC, &meta, 0ULL, 0u, 16384u) == A830_EMIT_OK);

    A830RenderPassBeginPayload rpD = rpC;
    rpD.colors[0].load_action = A830_LOAD_DONT_CARE;
    rpD.colors[0].store_action = A830_STORE_DONT_CARE;
    CHECK(a830_rp_build_and_plan(&rpD, nullptr, 0u, nullptr, &meta, 16384u, &planD) == A830_EMIT_OK);
    CHECK(planD.use_gmem == 0u);
    CHECK(a830_rp_stitch_ib1_with_draw_cs(&opsD, &planD, &meta, 0ULL, 0u, 16384u) == A830_EMIT_OK);

    ib1Clear.validateAll();
    ib1Dc.validateAll();
    std::vector<PktView> pc, pd;
    walkPackets(ib1Clear.segs[0].words.data(), ib1Clear.segs[0].used, nullptr, &pc);
    walkPackets(ib1Dc.segs[0].words.data(), ib1Dc.segs[0].used, nullptr, &pd);
    CHECK(countType7(pc, A830_CP_INDIRECT_BUFFER) == 0u);
    CHECK(countType7(pd, A830_CP_INDIRECT_BUFFER) == 0u);
    CHECK(ib1Clear.segs[0].used > ib1Dc.segs[0].used);
    std::printf("  [PASS] test3_zero_draw_clear_and_dont_care (clear=%u dw, dc=%u dw)\n",
                ib1Clear.segs[0].used, ib1Dc.segs[0].used);
}

void test4_midpass_fbfetch_barrier_slot_patch() {
    uint32_t buf[16]{};
    a830_bo_t bo{1ULL, UINT64_C(0x92000000), sizeof(buf), nullptr, 0u, 0u, 0ULL};
    a830_pm4_stream_t s{};
    a830_pm4_init(&s, buf, 16u, &bo, bo.iova);
    uint32_t barOff = UINT32_MAX;
    CHECK(a830_rp_emit_patchable_fb_barrier_slot(&s, &barOff) == A830_OK);
    CHECK(barOff == 0u && s.word_count == 8u);
    uint32_t pkts = 0u;
    CHECK(a830_pm4_validate(buf, 8u, &pkts) == A830_OK);
    CHECK(pkts == 1u);

    uint32_t gmemBuf[8]{}, sysBuf[8]{};
    std::memcpy(gmemBuf, buf, sizeof(gmemBuf));
    std::memcpy(sysBuf, buf, sizeof(sysBuf));
    A830MidPassBarrierPatch bp{barOff};

    a830_rp_patch_draw_cs(gmemBuf, 8u, 1u, nullptr, 0u, &bp, 1u);
    a830_rp_patch_draw_cs(sysBuf, 8u, 0u, nullptr, 0u, &bp, 1u);

    CHECK(a830_pm4_validate(gmemBuf, 8u, &pkts) == A830_OK);
    CHECK(a830_pm4_validate(sysBuf, 8u, &pkts) == A830_OK);

    std::vector<PktView> gp, sp;
    walkPackets(gmemBuf, 8u, nullptr, &gp);
    walkPackets(sysBuf, 8u, nullptr, &sp);
    CHECK(countEvent7(gmemBuf, gp, A830_EV_SUBPASS_SLICE_FENCE) == 1u);
    CHECK(countType7(gp, A830_CP_WAIT_FOR_IDLE) == 0u);
    CHECK(countEvent7(gmemBuf, gp, A830_EV_CACHE_INVALIDATE7) == 0u);
    CHECK(countType7(gp, A830_CP_NOP) == 1u);
    for (const auto &pk : gp) {
        if (pk.isType7 && pk.op == A830_CP_NOP) CHECK(pk.payloadWords == 1u); /* 2-dw NOP */
    }

    CHECK(countEvent7(sysBuf, sp, A830_EV_CCU_FLUSH_COLOR) == 1u);
    CHECK(countEvent7(sysBuf, sp, A830_EV_CACHE_CLEAN) == 1u);
    CHECK(countEvent7(sysBuf, sp, A830_EV_CACHE_INVALIDATE7) == 1u);
    CHECK(countType7(sp, A830_CP_WAIT_FOR_IDLE) == 1u);
    CHECK(countType7(sp, A830_CP_NOP) == 1u);
    for (const auto &pk : sp) {
        if (pk.isType7 && pk.op == A830_CP_NOP) CHECK(pk.payloadWords == 0u); /* 1-dw NOP */
    }
    std::printf("  [PASS] test4_midpass_fbfetch_barrier_slot_patch (slot=8 dw)\n");
}

void test5_sparse_memoryless_pruning() {
    A830RenderPassBeginPayload rp{};
    rp.render_width = 512u;
    rp.render_height = 512u;
    rp.sample_count = 1u;
    rp.render_mode = A830_RENDER_MODE_GMEM;
    rp.color_count = 3u;

    /* Slot 0: unused memoryless DONT_CARE -> MUST be pruned in-place */
    rp.colors[0].width = 512u;
    rp.colors[0].height = 512u;
    rp.colors[0].pixel_format = A830_CB_FMT_RGBA8_UNORM;
    rp.colors[0].load_action = A830_LOAD_CLEAR;
    rp.colors[0].store_action = A830_STORE_DONT_CARE;
    rp.colors[0].flags = A830_ATT_FLAG_MEMORYLESS;

    /* Slot 1: drawn memoryless DONT_CARE -> MUST stay at index 1 */
    rp.colors[1] = rp.colors[0];

    /* Slot 2: backed STORE_STORE -> MUST stay at index 2 */
    rp.colors[2] = makeLinearColorAtt(UINT64_C(0x56000000), 512u, 512u,
                                      A830_CB_FMT_BGRA8_UNORM, A830_LOAD_CLEAR, A830_STORE_STORE);

    A830RpPassMeta meta{};
    meta.pass_draws = 2u;
    meta.drawn_color_mask = (1u << 1u);
    A830RpPlanResult plan{};
    CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 16384u, &plan) == A830_EMIT_OK);
    CHECK(plan.rp_pl.colors[0].pixel_format == A830_CB_FMT_NONE);
    CHECK(plan.rp.color[0].surface.bo == nullptr);
    CHECK(plan.rp.color_surface_flags[0] == 0u);
    CHECK(plan.rp_pl.colors[1].pixel_format == A830_CB_FMT_RGBA8_UNORM);
    CHECK((plan.rp.color_surface_flags[1] & A830_SURFACE_FLAG_MEMORYLESS) != 0u);
    CHECK(plan.rp_pl.colors[2].pixel_format == A830_CB_FMT_BGRA8_UNORM);
    CHECK(plan.rp.color[2].surface.bo != nullptr);

    /* Sole memoryless attachment without DS MUST NOT be pruned. */
    A830RenderPassBeginPayload rpSole{};
    rpSole.render_width = 256u;
    rpSole.render_height = 256u;
    rpSole.sample_count = 1u;
    rpSole.render_mode = A830_RENDER_MODE_GMEM;
    rpSole.color_count = 1u;
    rpSole.colors[0].width = 256u;
    rpSole.colors[0].height = 256u;
    rpSole.colors[0].pixel_format = A830_CB_FMT_RGBA8_UNORM;
    rpSole.colors[0].load_action = A830_LOAD_CLEAR;
    rpSole.colors[0].store_action = A830_STORE_DONT_CARE;
    rpSole.colors[0].flags = A830_ATT_FLAG_MEMORYLESS;
    A830RpPassMeta metaSole{};
    A830RpPlanResult planSole{};
    CHECK(a830_rp_build_and_plan(&rpSole, nullptr, 0u, nullptr, &metaSole, 16384u, &planSole) == A830_EMIT_OK);
    CHECK(planSole.rp_pl.colors[0].pixel_format == A830_CB_FMT_RGBA8_UNORM);
    std::printf("  [PASS] test5_sparse_memoryless_pruning\n");
}

void test6_blit_ops_and_fence_byte_exact() {
    MockDirectIb1 ib1;
    ib1.reset();
    A830DirectIb1Ops ops = ib1.ops();

    /* Regression: optc_boundary_sentinel 61x57 target copyRect={50,46,11,11}. */
    CHECK(a830_blit_emit_tex_copy_rot(
              &ops,
              UINT64_C(0x60000000), UINT64_C(0x61000000),
              0u, 0u, 64u, 64u,
              50u, 46u, 61u, 57u,
              11u, 11u,
              256u, 256u,
              A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM,
              A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR,
              A830_A2D_ROTATE_0) == A830_EMIT_OK);
    ib1.validateAll();
    std::vector<RegWrite> regs;
    walkPackets(ib1.segs[0].words.data(), ib1.segs[0].used, &regs, nullptr);
    uint32_t destTl = 0u, destBr = 0u;
    bool gotTl = false, gotBr = false;
    for (const auto &rw : regs) {
        if (rw.reg == A830_REG_GRAS_A2D_DEST_TL) { destTl = rw.val; gotTl = true; }
        if (rw.reg == A830_REG_GRAS_A2D_DEST_BR) { destBr = rw.val; gotBr = true; }
    }
    CHECK(gotTl && gotBr);
    CHECK(destTl == (50u | (46u << 16u)));
    CHECK(destBr == (60u | (56u << 16u))); /* 50+11-1=60, 46+11-1=56 (NOT 46+57-1=102!) */

    /* 90/270-degree rotation swaps dst copy rect (1206x2622 <-> 2622x1206). */
    const uint32_t pStride = (1206u * 4u + 63u) & ~63u;
    const uint32_t lStride = (2622u * 4u + 63u) & ~63u;
    for (uint32_t rot : {static_cast<uint32_t>(A830_A2D_ROTATE_90),
                         static_cast<uint32_t>(A830_A2D_ROTATE_270)}) {
        ib1.reset();
        ops = ib1.ops();
        CHECK(a830_blit_emit_tex_copy_rot(
                  &ops,
                  UINT64_C(0x60000000), UINT64_C(0x62000000),
                  0u, 0u, 1206u, 2622u,
                  0u, 0u, 2622u, 1206u,
                  1206u, 2622u,
                  pStride, lStride,
                  A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM,
                  A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR,
                  rot) == A830_EMIT_OK);
        ib1.validateAll();
        std::vector<RegWrite> rregs;
        walkPackets(ib1.segs[0].words.data(), ib1.segs[0].used, &rregs, nullptr);
        uint32_t rBr = 0u;
        bool gotRbr = false;
        for (const auto &rw : rregs) {
            if (rw.reg == A830_REG_GRAS_A2D_DEST_BR) { rBr = rw.val; gotRbr = true; }
        }
        CHECK(gotRbr && rBr == (2621u | (1205u << 16u)));

        ib1.reset();
        ops = ib1.ops();
        CHECK(a830_blit_emit_tex_copy_rot(
                  &ops,
                  UINT64_C(0x62000000), UINT64_C(0x60000000),
                  0u, 0u, 2622u, 1206u,
                  0u, 0u, 1206u, 2622u,
                  2622u, 1206u,
                  lStride, pStride,
                  A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM,
                  A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR,
                  rot) == A830_EMIT_OK);
        ib1.validateAll();
        rregs.clear();
        walkPackets(ib1.segs[0].words.data(), ib1.segs[0].used, &rregs, nullptr);
        gotRbr = false;
        for (const auto &rw : rregs) {
            if (rw.reg == A830_REG_GRAS_A2D_DEST_BR) { rBr = rw.val; gotRbr = true; }
        }
        CHECK(gotRbr && rBr == (1205u | (2621u << 16u)));
    }

    /* Non-64B aligned B2T linear upload. */
    ib1.reset();
    ops = ib1.ops();
    A830BufferTextureCopyPayload cp{};
    cp.buf_va = UINT64_C(0x62000004);
    cp.buf_bytes_per_row = 36u;
    cp.tex_va = UINT64_C(0x63000000);
    cp.tex_bytes_per_row = 64u;
    cp.tex_size_bytes = 64u * 4u;
    cp.tex_width = 9u;
    cp.tex_height = 4u;
    cp.copy_width = 9u;
    cp.copy_height = 4u;
    cp.pixel_format = A830_CB_FMT_RGBA8_UNORM;
    cp.tex_layout = A830_LAYOUT_LINEAR;
    CHECK(a830_blit_emit_buf_tex(&ops, 1u, &cp) == A830_EMIT_OK);
    ib1.validateAll();

    /* clear_2d */
    ib1.reset();
    ops = ib1.ops();
    const float rgba[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    CHECK(a830_blit_emit_clear_2d(&ops, UINT64_C(0x64000000), 64u, 64u, 256u,
                                  A830_CB_FMT_RGBA8_UNORM, A830_LAYOUT_LINEAR, rgba) == A830_EMIT_OK);
    ib1.validateAll();

    /* Byte-exact fence comparison (wait & signal) vs exact legacy fence sequence. */
    const uint64_t fenceVa = UINT64_C(0x70001000);
    const uint64_t fenceVal = UINT64_C(0x1234);
    for (uint8_t isSig = 0u; isSig < 2u; ++isSig) {
        ib1.reset();
        ops = ib1.ops();
        CHECK(a830_pm4_emit_fence_to_stream(&ops, isSig, fenceVa, fenceVal, 1u) == A830_EMIT_OK);

        uint32_t refBuf[64]{};
        a830_bo_t refBo{1ULL, UINT64_C(0x80000000), sizeof(refBuf), nullptr, 0u, 0u, 0ULL};
        a830_pm4_stream_t rs{};
        a830_pm4_init(&rs, refBuf, 64u, &refBo, refBo.iova);
        if (!isSig) {
            const uint32_t wrm[6] = {
                5u | (1u << 4u),
                static_cast<uint32_t>(fenceVa & 0xFFFFFFFFULL),
                static_cast<uint32_t>(fenceVa >> 32u),
                static_cast<uint32_t>(fenceVal & 0xFFFFFFFFULL),
                0xFFFFFFFFu,
                20u,
            };
            CHECK(a830_pm4_emit_pkt7(&rs, A830_CP_WAIT_REG_MEM, wrm, 6u) == A830_OK);
        }
        CHECK(a830_pm4_emit_gmem_sysmem_barrier(&rs, false, true, true, true) == A830_OK);
        if (isSig) {
            const uint32_t mw[4] = {
                static_cast<uint32_t>(fenceVa & 0xFFFFFFFFULL),
                static_cast<uint32_t>(fenceVa >> 32u),
                static_cast<uint32_t>(fenceVal & 0xFFFFFFFFULL),
                0u,
            };
            CHECK(a830_pm4_emit_pkt7(&rs, A830_CP_MEM_WRITE, mw, 4u) == A830_OK);
            CHECK(a830_pm4_emit_pkt7(&rs, A830_CP_WAIT_MEM_WRITES, nullptr, 0u) == A830_OK);
        }
        CHECK(ib1.segs[0].used == rs.word_count);
        CHECK(std::memcmp(ib1.segs[0].words.data(), refBuf, rs.word_count * sizeof(uint32_t)) == 0);
    }
    CHECK(a830_pm4_emit_fence_to_stream(&ops, 0u, fenceVa, UINT64_C(0x100000000), 0u) ==
          A830_EMIT_ERR_UNSUPPORTED_FEATURE);
    std::printf("  [PASS] test6_blit_ops_and_fence_byte_exact (dest_br=60x56, b2t, clear2d, fence)\n");
}

void test7_pso_fill_and_sds_compile() {
    A830RenderPipelinePayload pl{};
    A830RenderPipelineMrtExtPayload mrt{};
    A830RenderPipelineLinkageExtPayload link{};
    A830RenderPipelineExt2Payload ext2{};
    makeDummyPsoQuartet(pl, mrt, link, ext2);
    mrt.fs_depth_regid = 4u;

    a830_ir3_shader_t vs{}, fs{}, vsW{}, fsW{};
    a830_pso_draw_template_t tpl{};
    a830_pm4_cabi_draw_state_t st{};
    a830_pso_fill_draw_template(&pl, &mrt, &link, &ext2, &vs, &fs, &tpl);
    a830_pso_fill_shaders_and_draw_state(&pl, &mrt, &link, &ext2, &vsW, &fsW, &st);
    CHECK(vs.merged_regs && fs.merged_regs);
    CHECK(tpl.out_mask == 0xFu && st.out_mask == tpl.out_mask);
    CHECK(tpl.force_late_z == 1u && st.force_late_z == tpl.force_late_z);
    CHECK(tpl.vs_pvtmem_va == UINT64_C(0x40010000) && st.vs_pvtmem_va == tpl.vs_pvtmem_va);
    CHECK(tpl.prefetch_eoq == 1u && st.prefetch_eoq == tpl.prefetch_eoq);
    CHECK(std::memcmp(&vs, &vsW, sizeof(vs)) == 0 && std::memcmp(&fs, &fsW, sizeof(fs)) == 0);

    uint32_t sds[256]{};
    uint32_t sdsWords = 0u;
    CHECK(a830_pm4_compile_pso_draw_state(&pl, &mrt, &link, &ext2, sds, 256u, &sdsWords) == A830_EMIT_OK);
    CHECK(sdsWords > 0u);
    uint32_t pkts = 0u;
    CHECK(a830_pm4_validate(sds, sdsWords, &pkts) == A830_OK);
    std::vector<RegWrite> regs;
    walkPackets(sds, sdsWords, &regs, nullptr);
    CHECK(countRegWrites(regs, PM4_A830_REG_SP_UPDATE_CNTL) == 0u);

    // Group 0 SDS with A830VfdDestPayload bakes VFD_DEST_CNTL_INSTR / PC_VS_INPUT_CNTL / VFD_CNTL_1..6
    pl.vfd_vertex_regid = 0u;
    pl.vfd_instance_regid = 0xFCu;
    A830VfdDestPayload vfdDest{};
    vfdDest.count = 3u;
    vfdDest.dest_cntl[0] = 0x000Fu;
    vfdDest.dest_cntl[1] = 0x0047u;
    vfdDest.dest_cntl[2] = 0x0083u;
    uint32_t sdsVfd[320]{};
    uint32_t sdsVfdWords = 0u;
    CHECK(a830_pm4_compile_pso_draw_state_ex(&pl, &mrt, &link, &ext2, nullptr, &vfdDest,
                                             sdsVfd, 320u, &sdsVfdWords) == A830_EMIT_OK);
    CHECK(a830_pm4_validate(sdsVfd, sdsVfdWords, &pkts) == A830_OK);
    std::vector<RegWrite> vregs;
    walkPackets(sdsVfd, sdsVfdWords, &vregs, nullptr);
    CHECK(countRegWrites(vregs, PM4_A830_REG_SP_UPDATE_CNTL) == 0u);
    uint32_t vfdHits = 0u;
    for (const auto &rw : vregs) {
        if (rw.reg == A830_REG_A6XX_VFD_DEST_CNTL_INSTR(0)) { CHECK(rw.val == 0x000Fu); ++vfdHits; }
        if (rw.reg == A830_REG_A6XX_VFD_DEST_CNTL_INSTR(1)) { CHECK(rw.val == 0x0047u); ++vfdHits; }
        if (rw.reg == A830_REG_A6XX_VFD_DEST_CNTL_INSTR(2)) { CHECK(rw.val == 0x0083u); ++vfdHits; }
        if (rw.reg == A830_REG_PC_VS_INPUT_CNTL) { CHECK(rw.val == a830_gen8_pc_vs_input_cntl(3u, 1u)); ++vfdHits; }
        if (rw.reg == A830_REG_A6XX_VFD_CNTL_1) { CHECK(rw.val == 0xFCFCFC00u); ++vfdHits; }
        if (rw.reg == A830_REG_A6XX_VFD_CNTL_1 + 5u) { CHECK(rw.val == 0u); ++vfdHits; }
    }
    CHECK(vfdHits == 6u);
    A830VfdDestPayload badVfd{};
    badVfd.count = 33u;
    CHECK(a830_pm4_compile_pso_draw_state_ex(&pl, &mrt, &link, &ext2, nullptr, &badVfd,
                                             sdsVfd, 320u, &sdsVfdWords) != A830_EMIT_OK);

    bool isFloat = false;
    CHECK(a830_map_vertex_format_vfd(A830_VTX_FMT_FLOAT4, &isFloat) == static_cast<uint32_t>(A830_FMT6_32_32_32_32_FLOAT));
    CHECK(isFloat);
    CHECK(a830_map_vertex_format_vfd(A830_VTX_FMT_UINT2, &isFloat) == static_cast<uint32_t>(A830_FMT6_32_32_UINT));
    CHECK(!isFloat);
    std::printf("  [PASS] test7_pso_fill_and_sds_compile (sds=%u dw, sp_update_cntl=0)\n", sdsWords);
}

void test8_sysmem_multi_mrt_msaa_resolve_end_budget() {
    MockDirectIb1 ib1;
    ib1.reset();
    A830DirectIb1Ops ops = ib1.ops();

    A830RenderPassBeginPayload rp{};
    rp.render_width = 256u;
    rp.render_height = 256u;
    rp.sample_count = 4u;
    rp.render_mode = A830_RENDER_MODE_SYSMEM;
    rp.color_count = 4u;
    A830RenderPassAttachmentDesc resolves[4]{};
    for (uint32_t i = 0u; i < 4u; ++i) {
        A830RenderPassAttachmentDesc c{};
        c.va = UINT64_C(0x57000000) + i * UINT64_C(0x00200000);
        c.stride_bytes = 256u * 4u * 4u;
        c.size_bytes = static_cast<uint64_t>(c.stride_bytes) * 256u;
        c.width = 256u;
        c.height = 256u;
        c.pixel_format = A830_CB_FMT_BGRA8_UNORM;
        c.layout = A830_LAYOUT_LINEAR;
        c.load_action = A830_LOAD_DONT_CARE;
        c.store_action = A830_STORE_MULTISAMPLE_RESOLVE;
        c.flags = A830_ATT_FLAG_HAS_RESOLVE_TARGET;
        rp.colors[i] = c;
        resolves[i] = makeLinearColorAtt(UINT64_C(0x57800000) + i * UINT64_C(0x00100000),
                                         256u, 256u, A830_CB_FMT_BGRA8_UNORM,
                                         A830_LOAD_DONT_CARE, A830_STORE_STORE);
    }

    A830RpPassMeta meta{};
    meta.pass_draws = 1u;
    A830RpPlanResult plan{};
    CHECK(a830_rp_build_and_plan(&rp, resolves, 4u, nullptr, &meta, 16384u, &plan) == A830_EMIT_OK);
    CHECK(plan.use_gmem == 0u);
    CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &plan, &meta,
                                          UINT64_C(0x90000000), 8u, 16384u) == A830_EMIT_OK);
    CHECK(ib1.lastEnsureMinDw >= 72u + 4u * 64u);
    ib1.validateAll();
    std::printf("  [PASS] test8_sysmem_multi_mrt_msaa_resolve_end_budget (ib1=%u dw)\n",
                ib1.segs[0].used);
}

void test9_prepass_color_only_preserves_depth_pre_clear_sync() {
    MockDirectIb1 ib1;
    ib1.reset();
    ib1.ccuColorDirty = 1u;
    ib1.ccuDepthDirty = 1u;
    ib1.sysmemEndDeferred = 1u;
    A830DirectIb1Ops ops = ib1.ops();

    A830RenderPassBeginPayload rp{};
    rp.render_width = 256u;
    rp.render_height = 256u;
    rp.sample_count = 1u;
    rp.render_mode = A830_RENDER_MODE_SYSMEM;
    rp.color_count = 1u;
    rp.colors[0] = makeLinearColorAtt(UINT64_C(0x58000000), 256u, 256u,
                                      A830_CB_FMT_BGRA8_UNORM, A830_LOAD_LOAD, A830_STORE_STORE);
    rp.has_depth_stencil = 1u;
    rp.depth_stencil = makeLinearColorAtt(UINT64_C(0x58100000), 256u, 256u,
                                          A830_CB_FMT_DEPTH32_FLOAT, A830_LOAD_CLEAR, A830_STORE_STORE);

    A830RpPassMeta meta{};
    meta.pass_draws = 1u;
    meta.has_prepass_rb_to_tpl1 = 1u;
    meta.prepass_rb_to_tpl1_depth = 0u;
    A830RpPlanResult plan{};
    CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 16384u, &plan) == A830_EMIT_OK);
    CHECK(plan.use_gmem == 0u);
    CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &plan, &meta,
                                          UINT64_C(0x90000000), 8u, 16384u) == A830_EMIT_OK);
    ib1.validateAll();

    std::vector<PktView> pkts;
    walkPackets(ib1.segs[0].words.data(), ib1.segs[0].used, nullptr, &pkts);
    CHECK(countEvent7(ib1.segs[0].words.data(), pkts, A830_EV_CCU_CLEAN_DEPTH) >= 1u);
    CHECK(countEvent7(ib1.segs[0].words.data(), pkts, A830_EV_CCU_INVALIDATE_DEPTH) >= 1u);
    std::printf("  [PASS] test9_prepass_color_only_preserves_depth_pre_clear_sync\n");
}

void test10_64draw_fbfetch_single_indirect_and_8dw_barriers() {
    A830RenderPipelinePayload pl{};
    A830RenderPipelineMrtExtPayload mrt{};
    A830RenderPipelineLinkageExtPayload link{};
    A830RenderPipelineExt2Payload ext2{};
    makeDummyPsoQuartet(pl, mrt, link, ext2);
    a830_ir3_shader_t vs{}, fs{};
    a830_pso_draw_template_t pso{};
    a830_pso_fill_draw_template(&pl, &mrt, &link, &ext2, &vs, &fs, &pso);
    pso.fb_fetch_ntex = 1u;
    pso.fb_fetch_use_indirect = 1u;

    const uint64_t slabVa = UINT64_C(0x91000040);
    a830_draw_fast_t draw{};
    draw.vs = &vs;
    draw.vs_iova = pl.vs_va;
    draw.fs = &fs;
    draw.fs_iova = pl.fs_va;
    draw.primitive_type = A830_PRIM_TRIANGLE;
    draw.vertex_count = 3u;
    draw.instance_count = 1u;
    draw.viewport = {0.0, 0.0, 1024.0, 1024.0, 0.0, 1.0};
    draw.scissor = {0u, 0u, 1024u, 1024u};
    draw.color_blend_mask = 0x1u;

    std::vector<uint32_t> drawBuf(8192u, 0u);
    a830_bo_t drawBo{1ULL, UINT64_C(0x90000000), drawBuf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
    a830_pm4_stream_t ds{};
    a830_pm4_init(&ds, drawBuf.data(), static_cast<uint32_t>(drawBuf.size()), &drawBo, drawBo.iova);

    std::vector<uint32_t> scOffs;
    std::vector<A830MidPassBarrierPatch> barPatches;
    barPatches.reserve(63u);

    for (uint32_t i = 0u; i < 64u; ++i) {
        if (i > 0u) {
            uint32_t barOff = UINT32_MAX;
            const uint32_t before = ds.word_count;
            CHECK(a830_rp_emit_patchable_fb_barrier_slot(&ds, &barOff) == A830_OK);
            CHECK(barOff == before && (ds.word_count - before) == 8u);
            barPatches.push_back({barOff});
        }
        uint32_t scOff = UINT32_MAX;
        a830_draw_dyn_state_t dyn{};
        dyn.fb_fetch_indirect_iova = slabVa;
        dyn.emit_fb_fetch_indirect = (i == 0u) ? 1u : 0u;
        dyn.use_dirty_mask = 1u;
        dyn.dirty_mask = (i == 0u) ? A830_DRAW_DIRTY_ALL : 0u;
        dyn.out_sc_cntl_patch_off = &scOff;
        CHECK(a830_pm4_emit_draw_direct(&ds, &draw, &pso, &dyn) == A830_OK);
        if (i == 0u) {
            CHECK(scOff != UINT32_MAX);
        }
        if (scOff != UINT32_MAX) {
            scOffs.push_back(scOff);
        }
    }
    CHECK(!scOffs.empty() && barPatches.size() == 63u);

    std::vector<uint32_t> gmemWords(drawBuf.begin(), drawBuf.begin() + ds.word_count);
    std::vector<uint32_t> sysWords(drawBuf.begin(), drawBuf.begin() + ds.word_count);
    a830_rp_patch_draw_cs(gmemWords.data(), static_cast<uint32_t>(gmemWords.size()),
                          1u, scOffs.data(), static_cast<uint32_t>(scOffs.size()),
                          barPatches.data(), static_cast<uint32_t>(barPatches.size()));
    a830_rp_patch_draw_cs(sysWords.data(), static_cast<uint32_t>(sysWords.size()),
                          0u, scOffs.data(), static_cast<uint32_t>(scOffs.size()),
                          barPatches.data(), static_cast<uint32_t>(barPatches.size()));

    uint32_t pktsCnt = 0u;
    CHECK(a830_pm4_validate(gmemWords.data(), static_cast<uint32_t>(gmemWords.size()), &pktsCnt) == A830_OK);
    CHECK(a830_pm4_validate(sysWords.data(), static_cast<uint32_t>(sysWords.size()), &pktsCnt) == A830_OK);

    for (uint32_t off : scOffs) {
        CHECK(((gmemWords[off] >> 3u) & 0x3u) == 3u);
        CHECK(((sysWords[off] >> 3u) & 0x3u) == 1u);
    }
    for (const auto &bp : barPatches) {
        CHECK(a830_pm4_validate(gmemWords.data() + bp.word_off, 8u, &pktsCnt) == A830_OK);
        CHECK(a830_pm4_validate(sysWords.data() + bp.word_off, 8u, &pktsCnt) == A830_OK);
    }

    std::vector<RegWrite> gRegs;
    std::vector<PktView> gPkts, sPkts;
    walkPackets(gmemWords.data(), static_cast<uint32_t>(gmemWords.size()), &gRegs, &gPkts);
    walkPackets(sysWords.data(), static_cast<uint32_t>(sysWords.size()), nullptr, &sPkts);

    CHECK(countType7(gPkts, A830_CP_LOAD_STATE6_FRAG) == 1u);
    CHECK(countRegWrites(gRegs, A830_REG_A6XX_SP_PS_TEXMEMOBJ_BASE) == 1u);
    CHECK(countEvent7(gmemWords.data(), gPkts, A830_EV_SUBPASS_SLICE_FENCE) == 63u);
    CHECK(countType7(gPkts, A830_CP_WAIT_FOR_IDLE) == 0u);
    CHECK(countEvent7(sysWords.data(), sPkts, A830_EV_CCU_FLUSH_COLOR) == 63u);
    CHECK(countType7(sPkts, A830_CP_WAIT_FOR_IDLE) == 63u);

    std::printf("  [PASS] test10_64draw_fbfetch_single_indirect_and_8dw_barriers (draw_cs=%u dw, loads=1, bars=63x8dw)\n",
                ds.word_count);
}

void test11_direct_draw_vs_driver_params() {
    auto f32Bits = [](float f) -> uint32_t {
        uint32_t u = 0u;
        std::memcpy(&u, &f, sizeof(u));
        return u;
    };

    A830RenderPipelinePayload pl{};
    A830RenderPipelineMrtExtPayload mrt{};
    A830RenderPipelineLinkageExtPayload link{};
    A830RenderPipelineExt2Payload ext2{};
    makeDummyPsoQuartet(pl, mrt, link, ext2);
    pl.fs_flags = 0u;
    ext2.vs_driver_param_offset_vec4 = 12u;
    ext2.vs_driver_param_dwords = 8u;

    a830_ir3_shader_t vs{}, fs{};
    a830_pso_draw_template_t pso{};
    a830_pso_fill_draw_template(&pl, &mrt, &link, &ext2, &vs, &fs, &pso);
    CHECK(vs.driver_params_vec4_offset == 12u && vs.driver_params_words == 8u);

    a830_draw_fast_t draw{};
    draw.vs = &vs;
    draw.vs_iova = pl.vs_va;
    draw.fs = &fs;
    draw.fs_iova = pl.fs_va;
    draw.primitive_type = A830_PRIM_TRIANGLE;
    draw.indexed = 1u;
    draw.index_type = A830_INDEX_TYPE_UINT16;
    a830_bo_t idxBo{2ULL, UINT64_C(0x90800000), 4096ULL, nullptr, 0u, 0u, 0ULL};
    draw.index_bo = &idxBo;
    draw.vertex_count = 6u;
    draw.instance_count = 1u;
    draw.base_vertex = 7;
    draw.base_instance = 3u;
    draw.viewport = {10.0, 20.0, 200.0, 100.0, 0.0, 1.0};
    draw.scissor = {0u, 0u, 256u, 256u};
    draw.color_blend_mask = 0x1u;

    a830_draw_dyn_state_t dyn{};
    dyn.use_dirty_mask = 1u;
    dyn.dirty_mask = A830_DRAW_DIRTY_ALL;

    std::vector<uint32_t> drawBuf(1024u, 0u);
    a830_bo_t drawBo{1ULL, UINT64_C(0x90000000), drawBuf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
    a830_pm4_stream_t ds{};
    a830_pm4_init(&ds, drawBuf.data(), static_cast<uint32_t>(drawBuf.size()), &drawBo, drawBo.iova);
    CHECK(a830_pm4_emit_draw_direct(&ds, &draw, &pso, &dyn) == A830_OK);

    uint32_t pktsCnt = 0u;
    CHECK(a830_pm4_validate(drawBuf.data(), ds.word_count, &pktsCnt) == A830_OK);

    std::vector<PktView> pkts;
    walkPackets(drawBuf.data(), ds.word_count, nullptr, &pkts);
    const uint32_t wantHdr0 =
        a830_gen8_load_state6_0(12u, A830_ST6_CONSTANTS, A830_SS6_DIRECT, A830_SB6_VS_SHADER, 2u);
    bool foundDp = false;
    for (const auto &pk : pkts) {
        if (pk.isType7 && pk.op == A830_CP_LOAD_STATE6_GEOM &&
            pk.payloadWords == 11u && drawBuf[pk.payloadOff] == wantHdr0) {
            const uint32_t *dp = drawBuf.data() + pk.payloadOff + 3u;
            CHECK(dp[0] == 7u);
            CHECK(dp[1] == 3u);
            CHECK(dp[2] == 0u);
            CHECK(dp[3] == 0xFFFFFFFFu);
            CHECK(dp[4] == f32Bits(100.0f));
            CHECK(dp[5] == f32Bits(50.0f));
            CHECK(dp[6] == f32Bits(10.0f));
            CHECK(dp[7] == f32Bits(20.0f));
            foundDp = true;
            break;
        }
    }
    CHECK(foundDp);
    std::printf("  [PASS] test11_direct_draw_vs_driver_params (vec4=12, words=8)\n");
}

void test12_sysmem_10_clear_single_ensure() {
    MockDirectIb1 ib1;
    ib1.reset(512u); /* Force segment capacity == exact need_total requested by stitch. */
    ib1.ccuColorDirty = 1u;
    ib1.ccuDepthDirty = 1u;
    ib1.ucheDirty = 1u;
    ib1.sysmemEndDeferred = 1u;
    A830DirectIb1Ops ops = ib1.ops();

    A830RenderPassBeginPayload rp{};
    rp.render_width = 256u;
    rp.render_height = 256u;
    rp.sample_count = 1u;
    rp.render_mode = A830_RENDER_MODE_SYSMEM;
    rp.color_count = 8u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        rp.colors[i] = makeLinearColorAtt(UINT64_C(0x59000000) + i * UINT64_C(0x00100000),
                                          256u, 256u, A830_CB_FMT_BGRA8_UNORM,
                                          A830_LOAD_CLEAR, A830_STORE_STORE);
    }
    rp.has_depth_stencil = 1u;
    rp.depth_stencil = makeLinearColorAtt(UINT64_C(0x59800000), 256u, 256u,
                                          A830_CB_FMT_DEPTH32_FLOAT,
                                          A830_LOAD_CLEAR, A830_STORE_STORE);
    rp.depth_stencil.flags |= A830_ATT_FLAG_HAS_SEPARATE_STENCIL;
    A830RenderPassAttachmentDesc sepStencil{};
    sepStencil.va = UINT64_C(0x59900000);
    sepStencil.stride_bytes = 256u;
    sepStencil.size_bytes = 256u * 256u;
    sepStencil.width = 256u;
    sepStencil.height = 256u;
    sepStencil.pixel_format = A830_CB_FMT_STENCIL8;
    sepStencil.layout = A830_LAYOUT_LINEAR;
    sepStencil.load_action = A830_LOAD_CLEAR;
    sepStencil.store_action = A830_STORE_STORE;

    A830RpPassMeta meta{};
    meta.pass_draws = 1u;
    meta.has_prepass_rb_to_tpl1 = 1u;
    meta.prepass_rb_to_tpl1_depth = 0u;

    A830RpPlanResult plan;
    CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, &sepStencil, &meta, 16384u, &plan) == A830_EMIT_OK);
    CHECK(plan.use_gmem == 0u);
    CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &plan, &meta,
                                          UINT64_C(0x90000000), 8u, 16384u) == A830_EMIT_OK);
    CHECK(ib1.ensureCalls == 1u && ib1.commitCalls == 1u);
    CHECK(ib1.segs.size() == 1u);
    CHECK(ib1.lastEnsureMinDw >= 88u + 304u + 10u * 48u + 16u + 136u);
    ib1.validateAll();

    std::vector<PktView> pkts;
    walkPackets(ib1.segs[0].words.data(), ib1.segs[0].used, nullptr, &pkts);
    CHECK(countType7(pkts, A830_CP_BLIT) == 10u);
    std::printf("  [PASS] test12_sysmem_10_clear_single_ensure (used=%u/%u dw, blits=10)\n",
                ib1.segs[0].used, ib1.lastEnsureMinDw);
}

void test13_early_preamble_and_fs_prefetch_pm4() {
    A830RenderPipelinePayload pl{};
    A830RenderPipelineMrtExtPayload mrt{};
    A830RenderPipelineLinkageExtPayload link{};
    A830RenderPipelineExt2Payload ext2{};
    makeDummyPsoQuartet(pl, mrt, link, ext2);

    // 1. Default flags = 0: early_preamble bits off, prefetch count = 0
    pl.vs_flags = 0u;
    pl.fs_flags = 0u;
    uint32_t sds[256]{};
    uint32_t sdsWords = 0u;
    CHECK(a830_pm4_compile_pso_draw_state(&pl, &mrt, &link, &ext2, sds, 256u, &sdsWords) == A830_EMIT_OK);
    uint32_t pkts = 0u;
    CHECK(a830_pm4_validate(sds, sdsWords, &pkts) == A830_OK);
    std::vector<RegWrite> regs;
    walkPackets(sds, sdsWords, &regs, nullptr);
    bool sawVs0 = false, sawPs0 = false, sawPfCntl = false;
    for (const auto &rw : regs) {
        if (rw.reg == A830_REG_A6XX_SP_VS_CNTL_0) { CHECK((rw.val & (1u << 21)) == 0u); sawVs0 = true; }
        if (rw.reg == A830_REG_A6XX_SP_PS_CNTL_0) { CHECK((rw.val & (1u << 28)) == 0u); sawPs0 = true; }
        if (rw.reg == A830_REG_A6XX_SP_PS_INITIAL_TEX_LOAD_CNTL) { CHECK((rw.val & 0x7u) == 0u); sawPfCntl = true; }
    }
    CHECK(sawVs0 && sawPs0 && sawPfCntl);

    // 2. early_preamble enabled + 2 bindless OPC_SAM FS prefetches
    pl.vs_flags = 1u;
    pl.fs_flags = 1u;
    link.fs_ij_regid[0] = 0u; // r0.x
    a830_ir3_shader_t vs{}, fs{};
    a830_pso_draw_template_t tpl{};
    a830_pso_fill_draw_template(&pl, &mrt, &link, &ext2, &vs, &fs, &tpl);
    CHECK(vs.early_preamble && fs.early_preamble);

    A830FsPrefetchPayload pf{};
    pf.count = 2u;
    pf.end_of_quad = 1u;
    pf.cmds[0] = {160u, 32u, 0u, 1u, 1u, 4u, 0xFu, 1u, 1u, 0u, 0u};
    pf.cmds[1] = {161u, 33u, 2u, 2u, 3u, 8u, 0x7u, 0u, 1u, 0u, 0u};
    CHECK(a830_pso_apply_fs_prefetch(&fs, &tpl, &pf) == A830_EMIT_OK);
    CHECK(fs.fs_prefetch_count == 2u && tpl.fs_prefetch_count == 2u);

    // Fail-Fast on out-of-range prefetch count or A7XX-/A8XX 3-bit bindless base
    A830FsPrefetchPayload badPf = pf;
    badPf.count = 5u;
    CHECK(a830_pso_apply_fs_prefetch(&fs, &tpl, &badPf) != A830_EMIT_OK);
    badPf = pf;
    badPf.cmds[0].tex_id = 8u;
    CHECK(a830_pso_apply_fs_prefetch(&fs, &tpl, &badPf) != A830_EMIT_OK);

    sdsWords = 0u;
    CHECK(a830_pm4_compile_pso_draw_state_ex(&pl, &mrt, &link, &ext2, &pf, nullptr,
                                             sds, 256u, &sdsWords) == A830_EMIT_OK);
    CHECK(a830_pm4_validate(sds, sdsWords, &pkts) == A830_OK);
    regs.clear();
    walkPackets(sds, sdsWords, &regs, nullptr);
    const uint32_t wantCntl = a830_gen8_sp_ps_initial_tex_load_cntl(2u, 0u, 1u);
    const uint32_t wantLoad0 = a830_gen8_sp_ps_initial_tex_load_cmd(
        0u, 1u, 1u, 4u, 0xFu, 1u, 1u, A830_TEX_PREFETCH_SAM);
    const uint32_t wantLoad1 = a830_gen8_sp_ps_initial_tex_load_cmd(
        2u, 2u, 3u, 8u, 0x7u, 0u, 1u, A830_TEX_PREFETCH_SAM);
    const uint32_t wantIdx0 = a830_gen8_sp_ps_initial_tex_index_cmd(160u, 32u);
    const uint32_t wantIdx1 = a830_gen8_sp_ps_initial_tex_index_cmd(161u, 33u);
    int matched = 0;
    for (const auto &rw : regs) {
        if (rw.reg == A830_REG_A6XX_SP_VS_CNTL_0) { CHECK((rw.val & (1u << 21)) != 0u); ++matched; }
        if (rw.reg == A830_REG_A6XX_SP_PS_CNTL_0) { CHECK((rw.val & (1u << 28)) != 0u); ++matched; }
        if (rw.reg == A830_REG_A6XX_SP_PS_INITIAL_TEX_LOAD_CNTL) { CHECK(rw.val == wantCntl); ++matched; }
        if (rw.reg == A830_REG_A7XX_SP_PS_INITIAL_TEX_LOAD_CMD(0)) { CHECK(rw.val == wantLoad0); ++matched; }
        if (rw.reg == A830_REG_A7XX_SP_PS_INITIAL_TEX_LOAD_CMD(1)) { CHECK(rw.val == wantLoad1); ++matched; }
        if (rw.reg == A830_REG_A7XX_SP_PS_INITIAL_TEX_INDEX_CMD(0)) { CHECK(rw.val == wantIdx0); ++matched; }
        if (rw.reg == A830_REG_A7XX_SP_PS_INITIAL_TEX_INDEX_CMD(1)) { CHECK(rw.val == wantIdx1); ++matched; }
    }
    CHECK(matched == 7);
    std::printf("  [PASS] test13_early_preamble_and_fs_prefetch_pm4 (sds=%u dw, matched=7)\n", sdsWords);
}

void test14_dual_sds_and_vsc_hw_binning() {
    // 1. Group 1 (BINNING) VS_BINNING SDS compilation
    A830BinningVsPayload bs{};
    bs.bs_va = UINT64_C(0x50100000);
    bs.bs_instrlen = 2u;
    bs.bs_constlen_vec4s = 4u;
    bs.bs_full_regs = 4u;
    bs.bs_half_regs = 0u;
    bs.bs_branchstack = 2u;
    bs.bs_flags = 1u | (1u << 1) | (1u << 4);
    bs.bs_vtx_regid = 0u;
    bs.bs_inst_regid = 0xFCu;
    bs.bs_vs_out_count = 1u;
    bs.bs_sp_out_reg_count = 1u;
    bs.bs_sp_vpc_dst_count = 1u;
    bs.bs_vs_out_reg[0] = 0x0F00u;
    bs.bs_vs_vpc_dst[0] = 0u;
    bs.bs_vpc_stride = 4u;
    bs.bs_pos_loc = 0u;
    bs.bs_psize_loc = 0xFFu;
    bs.bs_clip_dist_03_loc = 0xFFu;
    bs.bs_clip_dist_47_loc = 0xFFu;
    bs.bs_layer_loc = 0xFFu;
    bs.bs_viewport_loc = 0xFFu;
    /* 3D multi-attribute VS: pos kept at r0.xyzw, normal & uv pruned -> 0xFC0. */
    bs.bs_vfd_dest_count = 3u;
    bs.bs_vfd_dest_cntl[0] = 0x000Fu;
    bs.bs_vfd_dest_cntl[1] = 0xFC0u;
    bs.bs_vfd_dest_cntl[2] = 0xFC0u;

    uint32_t bsSds[128]{};
    uint32_t bsWords = 0u;
    CHECK(a830_pm4_compile_binning_vs_sds(&bs, bsSds, 128u, &bsWords) == A830_EMIT_OK);
    CHECK(bsWords > 0u);
    uint32_t pktsCnt = 0u;
    CHECK(a830_pm4_validate(bsSds, bsWords, &pktsCnt) == A830_OK);
    std::vector<RegWrite> bsRegs;
    walkPackets(bsSds, bsWords, &bsRegs, nullptr);
    bool sawRenderCtl = false, sawPs0 = false, sawPsConst0 = false, sawPsCfg0 = false;
    bool sawVfd1 = false, sawVfd6 = false, sawVs0 = false;
    bool sawPcVsIn = false, sawDest0 = false, sawDest1 = false, sawDest2 = false;
    for (const auto &rw : bsRegs) {
        if (rw.reg == A830_REG_A6XX_SP_VS_CNTL_0) { CHECK((rw.val & (1u << 21)) != 0u); sawVs0 = true; }
        if (rw.reg == A830_REG_A6XX_SP_PS_CNTL_0) { CHECK(rw.val == 0u); sawPs0 = true; }
        if (rw.reg == A830_REG_A7XX_SP_PS_CONST_CONFIG) { CHECK(rw.val == 0u); sawPsConst0 = true; }
        if (rw.reg == A830_REG_A6XX_SP_PS_CONFIG) { CHECK(rw.val == 0u); sawPsCfg0 = true; }
        if (rw.reg == A830_REG_A7XX_SP_RENDER_CNTL) { CHECK(rw.val == 1u); sawRenderCtl = true; }
        if (rw.reg == A830_REG_A6XX_VFD_DEST_CNTL_INSTR(0)) { CHECK(rw.val == 0x000Fu); sawDest0 = true; }
        if (rw.reg == A830_REG_A6XX_VFD_DEST_CNTL_INSTR(1)) { CHECK(rw.val == 0xFC0u); sawDest1 = true; }
        if (rw.reg == A830_REG_A6XX_VFD_DEST_CNTL_INSTR(2)) { CHECK(rw.val == 0xFC0u); sawDest2 = true; }
        if (rw.reg == A830_REG_PC_VS_INPUT_CNTL) {
            CHECK(rw.val == a830_gen8_pc_vs_input_cntl(3u, 1u));
            sawPcVsIn = true;
        }
        if (rw.reg == A830_REG_A6XX_VFD_CNTL_1) { CHECK((rw.val & 0xFFFFu) == 0xFC00u); sawVfd1 = true; }
        if (rw.reg == A830_REG_A6XX_VFD_CNTL_1 + 5u) { CHECK(rw.val == 0u); sawVfd6 = true; }
    }
    CHECK(sawVs0 && sawPs0 && sawPsConst0 && sawPsCfg0 && sawRenderCtl &&
          sawDest0 && sawDest1 && sawDest2 && sawPcVsIn && sawVfd1 && sawVfd6);

    // 2. Dual-group single-packet CP_SET_DRAW_STATE
    {
        uint32_t sdsBuf[16]{};
        a830_bo_t sbo{1ULL, UINT64_C(0x50200000), 4096u, nullptr, 0u, 0u, 0ULL};
        a830_pm4_stream_t ss{};
        a830_pm4_init(&ss, sdsBuf, 16u, &sbo, sbo.iova);
        CHECK(a830_pm4_emit_dual_sds_packet(&ss, UINT64_C(0x60000000), 44u,
                                            UINT64_C(0x60000100), bsWords) == A830_OK);
        CHECK(ss.word_count == 7u);
        std::vector<PktView> pvs;
        walkPackets(sdsBuf, ss.word_count, nullptr, &pvs);
        CHECK(pvs.size() == 1u && pvs[0].op == A830_CP_SET_DRAW_STATE && pvs[0].payloadWords == 6u);
        const uint32_t g0 = sdsBuf[pvs[0].payloadOff + 0u];
        const uint32_t g1 = sdsBuf[pvs[0].payloadOff + 3u];
        CHECK((g0 & A830_CP_SET_DRAW_STATE_GMEM) != 0u &&
              (g0 & A830_CP_SET_DRAW_STATE_SYSMEM) != 0u &&
              (g0 & A830_CP_SET_DRAW_STATE_BINNING) == 0u &&
              ((g0 >> 24) & 0x3Fu) == 0u);
        CHECK((g1 & A830_CP_SET_DRAW_STATE_BINNING) != 0u &&
              (g1 & A830_CP_SET_DRAW_STATE_GMEM) == 0u &&
              (g1 & A830_CP_SET_DRAW_STATE_SYSMEM) == 0u &&
              ((g1 >> 24) & 0x3Fu) == 1u);

        a830_pm4_init(&ss, sdsBuf, 16u, &sbo, sbo.iova);
        CHECK(a830_pm4_emit_dual_sds_packet(&ss, UINT64_C(0x60000000), 44u, 0ULL, 0u) == A830_OK);
        CHECK(ss.word_count == 7u);
        std::vector<PktView> pvsOff;
        walkPackets(sdsBuf, ss.word_count, nullptr, &pvsOff);
        CHECK(pvsOff.size() == 1u && pvsOff[0].op == A830_CP_SET_DRAW_STATE && pvsOff[0].payloadWords == 6u);
        const uint32_t g0Only = sdsBuf[pvsOff[0].payloadOff + 0u];
        const uint32_t g1Dis  = sdsBuf[pvsOff[0].payloadOff + 3u];
        CHECK((g0Only & A830_CP_SET_DRAW_STATE_GMEM) != 0u &&
              (g0Only & A830_CP_SET_DRAW_STATE_SYSMEM) != 0u &&
              (g0Only & A830_CP_SET_DRAW_STATE_BINNING) != 0u &&
              ((g0Only >> 24) & 0x3Fu) == 0u);
        CHECK((g1Dis & A830_CP_SET_DRAW_STATE_DISABLE) != 0u &&
              (g1Dis & 0xFFFFu) == 0u &&
              ((g1Dis >> 24) & 0x3Fu) == 1u &&
              sdsBuf[pvsOff[0].payloadOff + 4u] == 0u &&
              sdsBuf[pvsOff[0].payloadOff + 5u] == 0u);
    }

    // 3. CP_DRAW_INDX_OFFSET emits A830_USE_VISIBILITY; SDS-mode DIRTY_VFD skips VFD_DEST/PC_VS_INPUT/VFD_CNTL_1..6
    {
        A830RenderPipelinePayload pl{};
        A830RenderPipelineMrtExtPayload mrt{};
        A830RenderPipelineLinkageExtPayload link{};
        A830RenderPipelineExt2Payload ext2{};
        makeDummyPsoQuartet(pl, mrt, link, ext2);
        a830_ir3_shader_t vs{}, fs{};
        a830_pso_draw_template_t pso{};
        a830_pso_fill_draw_template(&pl, &mrt, &link, &ext2, &vs, &fs, &pso);
        a830_draw_fast_t draw{};
        draw.vs = &vs;
        draw.fs = &fs;
        draw.vs_iova = pl.vs_va;
        draw.fs_iova = pl.fs_va;
        draw.primitive_type = A830_PRIM_TRIANGLE;
        draw.vertex_count = 3u;
        draw.instance_count = 1u;
        draw.viewport = {0.0, 0.0, 64.0, 64.0, 0.0, 1.0};
        draw.scissor = {0u, 0u, 64u, 64u};
        a830_draw_dyn_state_t dyn{};
        a830_vfd_state_t vfd{};
        vfd.binding_count = 1u;
        vfd.attr_count = 3u;
        vfd.vb_va[0] = UINT64_C(0x55000000);
        vfd.vb_size[0] = 4096u;
        vfd.vb_stride[0] = 48u;
        vfd.fetch_instr[0] = 0xC0000000u;
        vfd.fetch_instr[1] = 0xC0000200u;
        vfd.fetch_instr[2] = 0xC0000400u;
        vfd.dest_cntl[0] = 0x000Fu;
        vfd.dest_cntl[1] = 0x0047u;
        vfd.dest_cntl[2] = 0x0083u;
        dyn.vfd = &vfd;
        dyn.rp_sample_count = 1u;
        dyn.rp_use_gmem = 1u;
        dyn.skip_pso_immutable = 1u;
        dyn.use_dirty_mask = 1u;
        dyn.dirty_mask = A830_DRAW_DIRTY_VFD;
        uint32_t dBuf[1024]{};
        a830_bo_t dbo{1ULL, UINT64_C(0x50300000), 4096u, nullptr, 0u, 0u, 0ULL};
        a830_pm4_stream_t ds{};
        a830_pm4_init(&ds, dBuf, 1024u, &dbo, dbo.iova);
        CHECK(a830_pm4_emit_draw_direct(&ds, &draw, &pso, &dyn) == A830_OK);
        std::vector<RegWrite> dRegs;
        std::vector<PktView> dp;
        walkPackets(dBuf, ds.word_count, &dRegs, &dp);
        bool sawDraw = false;
        for (const auto &pk : dp) {
            if (pk.isType7 && pk.op == A830_CP_DRAW_INDX_OFFSET) {
                CHECK(((dBuf[pk.payloadOff] >> 8) & 0x3u) == A830_USE_VISIBILITY);
                sawDraw = true;
            }
        }
        CHECK(sawDraw);
        CHECK(countRegWrites(dRegs, A830_REG_A6XX_VFD_CNTL_0) == 1u);
        CHECK(countRegWrites(dRegs, A830_REG_A6XX_VFD_DEST_CNTL_INSTR(0)) == 0u);
        CHECK(countRegWrites(dRegs, A830_REG_PC_VS_INPUT_CNTL) == 0u);
        CHECK(countRegWrites(dRegs, A830_REG_A6XX_VFD_CNTL_1) == 0u);
    }

    // 4. VSC layout (512 KiB prim, pipe_cap=16/32, 2x dynamic growth) & K90 1206x2622 HW-Binning IB1
    CHECK(A830_VSC_DRAW_STRM_PITCH == (0x8000u + 0x40u));
    CHECK(A830_VSC_PRIM_STRM_PITCH == (0x80000u + 0x40u));
    CHECK(A830_VSC_MAX_DRAW_STRM_PITCH == (0x40000u + 0x40u));
    CHECK(A830_VSC_MAX_PRIM_STRM_PITCH == (0x200000u + 0x40u));

    A830VscLayout lay{};
    a830_vsc_compute_layout(&lay);
    CHECK(lay.pipe_cap == 32u);
    CHECK(lay.draw_pitch == A830_VSC_DRAW_STRM_PITCH);
    CHECK(lay.prim_pitch == A830_VSC_PRIM_STRM_PITCH);
    CHECK((lay.total_bytes & 4095u) == 0u && lay.total_bytes > (16u << 20));
    CHECK(lay.prim_strm_offset == 0u &&
          lay.draw_strm_offset == 32u * A830_VSC_PRIM_STRM_PITCH &&
          lay.size_buf_offset == lay.draw_strm_offset + 32u * A830_VSC_DRAW_STRM_PITCH &&
          lay.state_buf_offset == lay.size_buf_offset + 128u &&
          lay.draw_overflow_offset == lay.state_buf_offset + 128u);

    A830VscLayout lay16{};
    a830_vsc_compute_layout_ex(0u, 0u, 16u, &lay16);
    CHECK(lay16.pipe_cap == 16u);
    CHECK(lay16.draw_pitch == A830_VSC_DRAW_STRM_PITCH);
    CHECK(lay16.prim_pitch == A830_VSC_PRIM_STRM_PITCH);
    CHECK((lay16.total_bytes & 4095u) == 0u && lay16.total_bytes > (8u << 20) &&
          lay16.total_bytes < (10u << 20));
    CHECK(lay16.draw_strm_offset == 16u * A830_VSC_PRIM_STRM_PITCH &&
          lay16.size_buf_offset == lay16.draw_strm_offset + 16u * A830_VSC_DRAW_STRM_PITCH &&
          lay16.state_buf_offset == lay16.size_buf_offset + 128u &&
          lay16.draw_overflow_offset == lay16.state_buf_offset + 128u);

    const uint32_t dp2 = (0x10000u + A830_VSC_PAD);
    const uint32_t pp2 = (0x100000u + A830_VSC_PAD);
    A830VscLayout lay2x{};
    a830_vsc_compute_layout_ex(dp2, pp2, 32u, &lay2x);
    CHECK(lay2x.pipe_cap == 32u && lay2x.draw_pitch == dp2 && lay2x.prim_pitch == pp2);
    CHECK(lay2x.draw_strm_offset == 32u * pp2);
    CHECK(lay2x.size_buf_offset == lay2x.draw_strm_offset + 32u * dp2);
    CHECK((lay2x.total_bytes & 4095u) == 0u && lay2x.total_bytes > lay.total_bytes);

    A830RpPassMeta meta{};
    meta.pass_draws = 4u;
    meta.drawn_color_mask = 1u;
    meta.uses_blend = 1u;
    meta.used_sds = 1u;

    A830RpBinningInput bin{};
    bin.vsc_bo_iova = UINT64_C(0x78000000);
    bin.vsc_bo_size = lay.total_bytes;
    bin.total_verts = 2048u;
    bin.all_psos_binnable = 1u;
    bin.disable_hw_binning = 0u;

    // 4a. 1x BGRA8 1206x2622 fits in 1x2=2 GMEM tiles (<= 2), so HW binning is skipped.
    {
        A830RenderPassBeginPayload rp2{};
        rp2.render_width = 1206u;
        rp2.render_height = 2622u;
        rp2.sample_count = 1u;
        rp2.render_mode = A830_RENDER_MODE_GMEM;
        rp2.color_count = 1u;
        rp2.colors[0] = makeLinearColorAtt(UINT64_C(0x70000000), 1206u, 2622u,
                                           A830_CB_FMT_BGRA8_UNORM,
                                           A830_LOAD_CLEAR, A830_STORE_STORE);
        rp2.colors[0].stride_bytes = 1216u * 4u;
        rp2.colors[0].size_bytes = static_cast<uint64_t>(rp2.colors[0].stride_bytes) * 2624u;
        rp2.colors[0].width = 1216u;
        rp2.colors[0].height = 2624u;
        A830RpPlanResult plan2{};
        CHECK(a830_rp_build_and_plan(&rp2, nullptr, 0u, nullptr, &meta, 16384u, &plan2) == A830_EMIT_OK);
        CHECK(plan2.use_gmem == 1u && plan2.num_tiles == 2u);
        MockDirectIb1 ib1Skip;
        ib1Skip.reset();
        A830DirectIb1Ops opsSkip = ib1Skip.ops();
        CHECK(a830_rp_stitch_ib1_with_draw_cs_ex(&opsSkip, &plan2, &meta,
                                                 UINT64_C(0x90000000), 16u, 16384u, &bin) == A830_EMIT_OK);
        ib1Skip.validateAll();
        std::vector<PktView> sp;
        walkPackets(ib1Skip.segs[0].words.data(), ib1Skip.segs[0].used, nullptr, &sp);
        for (const auto &pk : sp) {
            CHECK(!(pk.isType7 && pk.op == A830_CP_SET_BIN_DATA5_OFFSET));
            CHECK(!(pk.isType7 && pk.op == A830_CP_SET_PSEUDO_REG));
        }
    }

    // 4b. 1x RGBA32F 1206x2622 (~51 MiB on 12 MiB GMEM) forces >= 4 tiles and enables HW binning.
    // Large linear (>16 MiB) requires pass_draws >= 8 with clear+blend (or >= 16) to stay in GMEM.
    A830RpPassMeta metaBin = meta;
    metaBin.pass_draws = 8u;
    A830RenderPassBeginPayload rp{};
    rp.render_width = 1206u;
    rp.render_height = 2622u;
    rp.sample_count = 1u;
    rp.render_mode = A830_RENDER_MODE_GMEM;
    rp.color_count = 1u;
    rp.colors[0] = makeLinearColorAtt(UINT64_C(0x70000000), 1206u, 2622u,
                                      A830_CB_FMT_RGBA32_FLOAT,
                                      A830_LOAD_CLEAR, A830_STORE_STORE);
    rp.colors[0].stride_bytes = 1216u * 16u;
    rp.colors[0].size_bytes = static_cast<uint64_t>(rp.colors[0].stride_bytes) * 2624u;
    rp.colors[0].width = 1216u;
    rp.colors[0].height = 2624u;

    A830RpPlanResult plan{};
    CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &metaBin, 16384u, &plan) == A830_EMIT_OK);
    CHECK(plan.use_gmem == 1u && plan.num_tiles >= 4u);

    MockDirectIb1 ib1;
    ib1.reset();
    A830DirectIb1Ops ops = ib1.ops();
    CHECK(a830_rp_stitch_ib1_with_draw_cs_ex(&ops, &plan, &metaBin,
                                             UINT64_C(0x90000000), 16u, 16384u, &bin) == A830_EMIT_OK);
    ib1.validateAll();

    std::vector<RegWrite> regs;
    std::vector<PktView> pkts;
    walkPackets(ib1.segs[0].words.data(), ib1.segs[0].used, &regs, &pkts);
    const uint32_t *w = ib1.segs[0].words.data();

    uint32_t nPseudo = 0u, nCondW5 = 0u, nRegToMem = 0u, nMemToOc = 0u;
    uint32_t nBinData5 = 0u, nRegTest = 0u, nCondExec = 0u, nBvBr = 0u;
    uint32_t nSkipG1 = 0u, nSkipG0 = 0u, nSkipL1 = 0u, nSkipL0 = 0u;
    uint32_t nThreadBv = 0u, nIncBv = 0u, nIncBr = 0u;
    uint32_t nRmBinVis = 0u, nRmBinVisEnd = 0u, nRmEndDraws = 0u;
    uint32_t rbGmemPassOff = UINT32_MAX, binStartOff = UINT32_MAX;
    uint32_t binIb2Off = UINT32_MAX, binDisAllOff = UINT32_MAX;
    uint32_t binEndOff = UINT32_MAX, rmVisEndOff = UINT32_MAX;
    uint32_t restoreGrasBinOff = UINT32_MAX, restoreRbCntlOff = UINT32_MAX;
    uint32_t firstTileStartOff = UINT32_MAX;
    uint32_t nVisOvr0BeforeRmEnd = 0u;
    uint32_t off = 0u;
    while (off < ib1.segs[0].used) {
        a830_pm4_packet_info_t info{};
        CHECK(a830_pm4_plan(w + off, ib1.segs[0].used - off, &info));
        if (!info.is_type7) {
            for (uint32_t k = 0u; k < info.payload_words; ++k) {
                const uint32_t r = info.reg_or_opcode + k;
                const uint32_t v = w[off + 1u + k];
                if (r == A830_REG_A7XX_RB_BUFFER_CNTL && v == 0u && rbGmemPassOff == UINT32_MAX) {
                    rbGmemPassOff = off;
                }
                if (rmVisEndOff != UINT32_MAX && firstTileStartOff == UINT32_MAX) {
                    if (r == A830_REG_GRAS_SC_BIN_CNTL && ((v >> 11) & 0x7u) == A830_RENDERING_PASS) {
                        restoreGrasBinOff = off;
                    }
                    if (r == A830_REG_RB_CNTL && ((v >> 11) & 0x7u) == A830_RENDERING_PASS) {
                        restoreRbCntlOff = off;
                    }
                }
            }
        } else {
            const uint32_t po = off + 1u;
            switch (info.reg_or_opcode) {
                case A830_CP_THREAD_CONTROL:
                    if ((w[po] & 0x3u) == A830_CP_SET_THREAD_BV) ++nThreadBv;
                    break;
                case A830_CP_SET_PSEUDO_REG: ++nPseudo; CHECK(info.payload_words == 9u); break;
                case A830_CP_COND_WRITE5: {
                    ++nCondW5;
                    CHECK(info.payload_words == 8u);
                    CHECK(w[po + 0u] == a830_gen8_cond_write5_ge_reg_to_mem0());
                    const uint64_t dstVa = static_cast<uint64_t>(w[po + 5u]) |
                                           (static_cast<uint64_t>(w[po + 6u]) << 32u);
                    CHECK(dstVa == bin.vsc_bo_iova + lay.draw_overflow_offset ||
                          dstVa == bin.vsc_bo_iova + lay.prim_overflow_offset);
                    break;
                }
                case A830_CP_REG_TO_MEM:     ++nRegToMem; CHECK(info.payload_words == 3u); break;
                case A830_CP_MEM_TO_OC_MEM:  ++nMemToOc; CHECK(info.payload_words == 4u); break;
                case A830_CP_INDIRECT_BUFFER:
                    if (binStartOff != UINT32_MAX && binIb2Off == UINT32_MAX) binIb2Off = off;
                    break;
                case A830_CP_SET_DRAW_STATE:
                    if (binIb2Off != UINT32_MAX && binEndOff == UINT32_MAX &&
                        (w[po] & A830_CP_SET_DRAW_STATE_DISABLE_ALL) != 0u) {
                        binDisAllOff = off;
                    }
                    break;
                case A830_CP_SET_BIN_DATA5_OFFSET:
                    ++nBinData5;
                    CHECK(info.payload_words == 5u);
                    CHECK((w[po] & A830_CP_SET_BIN_DATA5_ABS_MASK) != 0u);
                    break;
                case A830_CP_REG_TEST:
                    ++nRegTest;
                    CHECK((w[po] & A830_REG_TEST_SOURCE_OC_MEM) != 0u);
                    break;
                case A830_CP_COND_REG_EXEC:
                    ++nCondExec;
                    CHECK(info.payload_words == 2u && w[po + 1u] == 4u);
                    break;
                case A830_CP_BV_BR_COUNT_OPS: ++nBvBr; break;
                case A830_CP_SET_VISIBILITY_OVERRIDE:
                    if (binEndOff != UINT32_MAX && rmVisEndOff == UINT32_MAX && w[po] == 0u) {
                        ++nVisOvr0BeforeRmEnd;
                    }
                    break;
                case A830_CP_SKIP_IB2_ENABLE_GLOBAL:
                    if (w[po]) ++nSkipG1; else ++nSkipG0;
                    break;
                case A830_CP_SKIP_IB2_ENABLE_LOCAL:
                    CHECK(A830_CP_SKIP_IB2_ENABLE_LOCAL == 0x23u);
                    if (w[po]) ++nSkipL1; else ++nSkipL0;
                    break;
                case A830_CP_EVENT_WRITE7: {
                    const uint32_t ev = w[po] & 0xFFu;
                    if (ev == A830_EV_VSC_BINNING_START && binStartOff == UINT32_MAX) binStartOff = off;
                    if (ev == A830_EV_VSC_BINNING_END && binEndOff == UINT32_MAX) binEndOff = off;
                    if (w[po] & (1u << 16)) ++nIncBv;
                    if (w[po] & (1u << 17)) ++nIncBr;
                    break;
                }
                case A830_CP_SET_MARKER: {
                    const uint32_t m = w[po] & 0x7Fu;
                    if (m == A830_RM6_BIN_VISIBILITY) ++nRmBinVis;
                    if (m == A830_RM7_BIN_VISIBILITY_END) { ++nRmBinVisEnd; rmVisEndOff = off; }
                    if (m == A830_RM6_BIN_RENDER_START && firstTileStartOff == UINT32_MAX) firstTileStartOff = off;
                    if (m == A830_RM6_BIN_END_OF_DRAWS) ++nRmEndDraws;
                    break;
                }
                default: break;
            }
        }
        off += info.total_words;
    }
    A830VscConfig vscCfg{};
    const uint32_t ftx = (rp.render_width + plan.gplan.tile_w - 1u) / plan.gplan.tile_w;
    const uint32_t fty = (rp.render_height + plan.gplan.tile_h - 1u) / plan.gplan.tile_h;
    CHECK(a830_vsc_plan_pipes(ftx, fty, plan.gplan.tile_w, plan.gplan.tile_h, &vscCfg));
    CHECK(nPseudo == 1u && nCondW5 == 2u * vscCfg.used_pipes && nRegToMem == 1u && nMemToOc == 1u);
    CHECK(nBinData5 == plan.num_tiles && nRegTest == plan.num_tiles && nCondExec == plan.num_tiles);
    CHECK(nSkipG1 == 1u && nSkipL1 == 1u && nSkipG0 >= 1u && nSkipL0 == 1u);
    CHECK(nVisOvr0BeforeRmEnd == 0u);
    CHECK(nThreadBv == 0u && nBvBr == 0u && nIncBv == 0u && nIncBr == 0u);
    CHECK(nRmBinVis == 1u && nRmBinVisEnd == 1u && nRmEndDraws == plan.num_tiles);
    CHECK(rbGmemPassOff != UINT32_MAX && rbGmemPassOff < binStartOff);
    CHECK(binIb2Off > binStartOff && binDisAllOff > binIb2Off && binDisAllOff < binEndOff);
    CHECK(rmVisEndOff > binEndOff && restoreGrasBinOff > rmVisEndOff && restoreRbCntlOff > rmVisEndOff);
    CHECK(restoreGrasBinOff < firstTileStartOff && restoreRbCntlOff < firstTileStartOff);
    CHECK(countRegWrites(regs, A830_REG_VSC_BIN_SIZE) >= 1u);
    CHECK(countRegWrites(regs, A830_REG_VSC_EXPANDED_BIN_CNTL) == 1u);
    CHECK(countRegWrites(regs, A830_REG_VSC_PIPE_CONFIG_REG(0)) == 1u);

    // 4c. Dynamic 2x VSC pitch propagates to VSC_PIPE_DATA_{PRIM,DRAW}_STRIDE
    {
        A830RpBinningInput bin2x = bin;
        bin2x.vsc_bo_size = lay2x.total_bytes;
        bin2x.vsc_draw_pitch = dp2;
        bin2x.vsc_prim_pitch = pp2;
        ib1.reset();
        ops = ib1.ops();
        CHECK(a830_rp_stitch_ib1_with_draw_cs_ex(&ops, &plan, &metaBin,
                                                 UINT64_C(0x90000000), 16u, 16384u, &bin2x) == A830_EMIT_OK);
        ib1.validateAll();
        std::vector<RegWrite> r2x;
        walkPackets(ib1.segs[0].words.data(), ib1.segs[0].used, &r2x, nullptr);
        bool sawDrawStr = false, sawPrimStr = false;
        for (const auto &rw : r2x) {
            if (rw.reg == A830_REG_VSC_PIPE_DATA_DRAW_STRIDE) { CHECK(rw.val == dp2); sawDrawStr = true; }
            if (rw.reg == A830_REG_VSC_PIPE_DATA_PRIM_STRIDE) { CHECK(rw.val == pp2); sawPrimStr = true; }
        }
        CHECK(sawDrawStr && sawPrimStr);
    }

    // 5. Fallback gates: disable_hw_binning=1, total_verts < 1024, and used_pipes > pipe_cap
    for (int mode = 0; mode < 2; ++mode) {
        A830RpBinningInput offIn = bin;
        if (mode == 0) offIn.disable_hw_binning = 1u;
        else offIn.total_verts = 512u;
        ib1.reset();
        ops = ib1.ops();
        CHECK(a830_rp_stitch_ib1_with_draw_cs_ex(&ops, &plan, &metaBin,
                                                 UINT64_C(0x90000000), 16u, 16384u, &offIn) == A830_EMIT_OK);
        ib1.validateAll();
        std::vector<PktView> fp;
        walkPackets(ib1.segs[0].words.data(), ib1.segs[0].used, nullptr, &fp);
        for (const auto &pk : fp) {
            CHECK(!(pk.isType7 && pk.op == A830_CP_SET_BIN_DATA5_OFFSET));
            CHECK(!(pk.isType7 && pk.op == A830_CP_SET_PSEUDO_REG));
        }
    }

    // 5c. used_pipes (20+) > vsc_pipe_cap (16) safely skips HW binning
    {
        A830RenderPassBeginPayload rpBig{};
        rpBig.render_width = 2048u;
        rpBig.render_height = 2048u;
        rpBig.sample_count = 1u;
        rpBig.render_mode = A830_RENDER_MODE_GMEM;
        rpBig.color_count = 4u;
        for (uint32_t i = 0u; i < 4u; ++i) {
            rpBig.colors[i] = makeLinearColorAtt(
                UINT64_C(0x70000000) + static_cast<uint64_t>(i) * UINT64_C(0x04000000),
                2048u, 2048u, A830_CB_FMT_RGBA32_FLOAT,
                A830_LOAD_CLEAR, A830_STORE_STORE);
            rpBig.colors[i].stride_bytes = 2048u * 16u;
            rpBig.colors[i].size_bytes = static_cast<uint64_t>(rpBig.colors[i].stride_bytes) * 2048u;
        }
        A830RpPassMeta metaBig = metaBin;
        metaBig.pass_draws = 16u;
        metaBig.drawn_color_mask = 0xFu;
        A830RpPlanResult planBig{};
        CHECK(a830_rp_build_and_plan(&rpBig, nullptr, 0u, nullptr, &metaBig, 16384u, &planBig) == A830_EMIT_OK);
        A830VscConfig vscBig{};
        const uint32_t btx = (rpBig.render_width + planBig.gplan.tile_w - 1u) / planBig.gplan.tile_w;
        const uint32_t bty = (rpBig.render_height + planBig.gplan.tile_h - 1u) / planBig.gplan.tile_h;
        CHECK(planBig.use_gmem == 1u &&
              a830_vsc_plan_pipes(btx, bty, planBig.gplan.tile_w, planBig.gplan.tile_h, &vscBig) &&
              vscBig.used_pipes > 16u);
        A830RpBinningInput binCap16 = bin;
        binCap16.vsc_bo_size = lay16.total_bytes;
        binCap16.vsc_pipe_cap = 16u;
        ib1.reset();
        ops = ib1.ops();
        CHECK(a830_rp_stitch_ib1_with_draw_cs_ex(&ops, &planBig, &metaBig,
                                                 UINT64_C(0x90000000), 16u, 16384u, &binCap16) == A830_EMIT_OK);
        ib1.validateAll();
        std::vector<PktView> fp;
        walkPackets(ib1.segs[0].words.data(), ib1.segs[0].used, nullptr, &fp);
        for (const auto &pk : fp) {
            CHECK(!(pk.isType7 && pk.op == A830_CP_SET_BIN_DATA5_OFFSET));
            CHECK(!(pk.isType7 && pk.op == A830_CP_SET_PSEUDO_REG));
        }
    }
    std::printf("  [PASS] test14_dual_sds_and_vsc_hw_binning (tiles=%u, pipes=%u, bs=%u dw, vsc16=%u B, vsc32=%u B, vsc2x=%u B)\n",
                plan.num_tiles, vscCfg.used_pipes, bsWords, lay16.total_bytes, lay.total_bytes, lay2x.total_bytes);
}

} // namespace

static_assert(sizeof(a830_draw_fast_t) <= 512, "a830_draw_fast_t > 512 B");
static_assert(sizeof(a830_draw_dyn_state_t) <= 128, "a830_draw_dyn_state_t > 128 B");
static_assert(sizeof(a830_pso_draw_template_t) <= 1024, "a830_pso_draw_template_t > 1024 B");

int main() {
    std::printf("  [INFO] sizeof(a830_vfd_state_t)=%zu, sizeof(a830_pso_draw_template_t)=%zu, "
                "sizeof(a830_draw_fast_t)=%zu, sizeof(a830_draw_dyn_state_t)=%zu, "
                "sizeof(A830RpPlanResult)=%zu\n",
                sizeof(a830_vfd_state_t),
                sizeof(a830_pso_draw_template_t),
                sizeof(a830_draw_fast_t),
                sizeof(a830_draw_dyn_state_t),
                sizeof(A830RpPlanResult));
    test1_sysmem_turbo_3_passes();
    test2_gmem_4tile_and_fbfetch_self_patch();
    test3_zero_draw_clear_and_dont_care();
    test4_midpass_fbfetch_barrier_slot_patch();
    test5_sparse_memoryless_pruning();
    test6_blit_ops_and_fence_byte_exact();
    test7_pso_fill_and_sds_compile();
    test8_sysmem_multi_mrt_msaa_resolve_end_budget();
    test9_prepass_color_only_preserves_depth_pre_clear_sync();
    test10_64draw_fbfetch_single_indirect_and_8dw_barriers();
    test11_direct_draw_vs_driver_params();
    test12_sysmem_10_clear_single_ensure();
    test13_early_preamble_and_fs_prefetch_pm4();
    test14_dual_sds_and_vsc_hw_binning();
    std::printf("[ALL PASS] test_a830_direct_1pass (14/14, NO pm4_a830_cabi.cpp)\n");
    return 0;
}
