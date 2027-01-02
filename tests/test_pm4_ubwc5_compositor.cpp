// SPDX-License-Identifier: MIT
//
// test_pm4_ubwc5_compositor.cpp -- Phase 7/8/9/11 offline Host verification gates
// (100% pure 1-Pass production API; zero legacy batch builder / bridge / CABI linkage):
//   1. SM8750 / Adreno 830v2 UBWC 5.0 layout math (BGRA8, RGBA16F, RGBA32F) + negative checks
//   2. A8XX_TEX_MEMOBJ TPL1 UBWC 5.0 descriptor bit-exact packing (DW0..1, DW3, DW4..5, DW8)
//   3. PM4 UBWC 5.0 bit-exact registers across all 4 HW engines:
//      3D RB MRT (0x8820/0x8903), GMEM Resolve (0x88D7/0x88DC), A2D Clear (0x8C17/0x8C20),
//      A2D Blit Src+Dst (0xB2C0/0xB2CA + 0x8C17/0x8C20)
//   4. Synthetic 47-pass K90 App Library compositor batch (47 SYSMEM / 0 GMEM, Turbo barriers)
//   5. Phase 8 async CL0 pending_surf[4] ABI + A830 3-slice HW LRZ layout/PM4/dir-flip guard
//   6. Phase 9 PSO SDS pre-bake invariants + 47x4 alternating-PSO IB1 savings
//   7. Phase 11 16 pending_surfs / 12 wait + 16 write SIDs ring ABI
//   8. Phase 11 GMEM 192x192 3-MRT+DS (1x1 tile) + 1206x2622 (1x2 IB2) + SUBPASS_SLICE_FENCE + VS-only
//   9. A2D hardware rotation (90/180/270 + invalid reject)
//  10. Format capability table + backing planner + indirect compute + mixed VFD/indexed/indirect draws
//  11. SYSMEM UBWC5 A2D clear WFI, unaligned UBWC5 B2T per-row WFI, HW LRZ DIR/EQUAL state machine
//  12. Single-source UBWC5 layout parity, per-SID mask ring, unaligned UBWC5 GMEM edge resolve
//  13. Shared event CP_WAIT_REG_MEM / CP_MEM_WRITE + O(1) prepass RB->TPL1 barrier
//  14. Batch 3 Mesa 26.3.3 parity (P1#1..#7 + P2#1..#4) + Batch B refined WFI/CCU/UCHE barriers

#include "../abi/a830_ring_abi.h"
#include "../abi/a830_surface_layout.h"
#include "pm4_a830.hpp"
#include "a830_gen8_regs.hpp"
#include "a830_format_table.hpp"
#include "a830_pm4/descriptors_a830.h"
#include "a830_pm4/layout_a830.h"

#define A830_PM4_NO_ADRENO_ALIASES 1
#include "a830_pm4/a830_hw_regs.h"
#include "a830_pm4/a830_contract.h"
#include "a830_pm4/a830_pm4_encoder.h"
#include "a830_pm4/a830_blit_ops.h"
#include "a830_pm4/pso_sds_a830.h"
#include "a830_pm4/render_pass_a830.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::abort(); \
    } \
} while (0)

namespace {

struct MockSegBuf {
    std::vector<uint32_t> words;
    uint32_t used = 0u;
    uint64_t iova = 0ULL;
    a830_bo_t bo{};
    a830_pm4_stream_t stream{};
};

struct MockDirectIb1 {
    uint32_t segCap = 262144u;
    uint64_t nextIova = UINT64_C(0x180000000);
    std::vector<MockSegBuf> segs;
    uint8_t ccuColorDirty = 0u;
    uint8_t ccuDepthDirty = 0u;
    uint8_t ucheDirty = 0u;
    uint8_t inComputeMode = 0u;
    uint8_t sysmemEndDeferred = 0u;

    void reset(uint32_t cap = 262144u) {
        segCap = cap;
        nextIova = UINT64_C(0x180000000);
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
            MockSegBuf sb;
            sb.words.resize(cap, 0u);
            sb.iova = nextIova;
            nextIova += (static_cast<uint64_t>(cap) * 4ULL + 4095ULL) & ~4095ULL;
            sb.bo.handle = segs.size() + 1u;
            sb.bo.iova = sb.iova;
            sb.bo.size = static_cast<uint64_t>(cap) * 4ULL;
            segs.push_back(std::move(sb));
            MockSegBuf &cur = segs.back();
            a830_pm4_init(&cur.stream, cur.words.data(), cap, &cur.bo, cur.iova);
            if (segs.size() > 1u) cur.stream.flags = 0u;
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

    void emitPreamble() {
        a830_pm4_stream_t *s = ensure(256u);
        CHECK(a830_pm4_emit_preamble_a830(s, 0ULL, 0ULL) == A830_OK);
        commit();
    }

    void emitSegmentEnd() {
        if (sysmemEndDeferred != 0u) {
            A830DirectIb1Ops o = ops();
            CHECK(a830_direct_settle_sysmem_end(&o) == A830_EMIT_OK);
        }
        if (ccuColorDirty || ccuDepthDirty || ucheDirty) {
            a830_pm4_stream_t *s = ensure(24u);
            CHECK(a830_pm4_emit_segment_end_clean(
                s, ccuColorDirty != 0u, ccuDepthDirty != 0u, ucheDirty != 0u) == A830_OK);
            ccuColorDirty = 0u;
            ccuDepthDirty = 0u;
            ucheDirty = 0u;
            sysmemEndDeferred = 0u;
            commit();
        }
    }

    std::vector<uint32_t> flattenWords() const {
        std::vector<uint32_t> out;
        for (const auto &s : segs) {
            out.insert(out.end(), s.words.begin(), s.words.begin() + s.used);
        }
        return out;
    }
};

struct TestPipeQuartet {
    A830RenderPipelinePayload pl{};
    A830RenderPipelineMrtExtPayload mrt{};
    A830RenderPipelineLinkageExtPayload link{};
    A830RenderPipelineExt2Payload ext2{};
    a830_ir3_shader_t vs{};
    a830_ir3_shader_t fs{};
    a830_pso_draw_template_t tpl{};
};

static TestPipeQuartet makeDummyQuartet(uint64_t vsVa = 0x84000000ULL,
                                        uint64_t fsVa = 0x84001000ULL,
                                        uint32_t colorCnt = 1u,
                                        bool fbFetch = false,
                                        const uint16_t *mrtFmts = nullptr,
                                        uint32_t sampleCount = 1u) {
    TestPipeQuartet q{};
    q.pl.vs_va = vsVa;
    q.pl.fs_va = fsVa;
    q.pl.vs_instrlen = 1u;
    q.pl.fs_instrlen = 1u;
    q.pl.vs_constlen_vec4s = 4u;
    q.pl.fs_constlen_vec4s = 4u;
    q.pl.vs_full_regs = 4u;
    q.pl.fs_full_regs = 4u;
    q.pl.vs_branchstack = 2u;
    q.pl.fs_branchstack = 2u;
    q.pl.vs_out_count = 1u;
    q.pl.vs_out_reg[0] = 0u | (0xFu << 8u);
    q.pl.vs_vpc_dst[0] = 0u;
    q.pl.vpc_stride = 4u;
    q.pl.pos_loc = 0u;
    q.pl.psize_loc = 0xFFu;
    q.pl.vfd_vertex_regid = 0u;
    q.pl.vfd_instance_regid = 0xFCu;
    q.pl.sample_count = static_cast<uint8_t>(sampleCount);
    q.pl.front_facing_cw = 1u;
    q.pl.mrt0_format = mrtFmts ? mrtFmts[0] : A830_CB_FMT_BGRA8_UNORM;
    q.pl.color_write_mask = 0xFu;
    q.pl.fs_flags = fbFetch ? (1u << 8u) : 0u;

    q.mrt.mrt_count = colorCnt;
    q.mrt.fs_depth_regid = 0xFCu;
    q.mrt.fs_smask_regid = 0xFCu;
    for (uint32_t i = 0u; i < colorCnt; ++i) {
        q.mrt.mrts[i].pixel_format = mrtFmts ? mrtFmts[i] : A830_CB_FMT_BGRA8_UNORM;
        q.mrt.mrts[i].color_write_mask = 0xFu;
        q.mrt.mrts[i].ps_output_regid = i * 4u;
    }

    q.link.sp_out_reg_count = 1u;
    q.link.sp_vpc_dst_count = 1u;
    q.link.vs_out_reg[0] = q.pl.vs_out_reg[0];
    q.link.vs_vpc_dst[0] = q.pl.vs_vpc_dst[0];
    for (int k = 0; k < 7; ++k) q.link.fs_ij_regid[k] = 0xFCu;
    q.link.fs_face_regid = 0xFCu;
    q.link.fs_sample_id_regid = 0xFCu;
    q.link.fs_sample_mask_in_regid = 0xFCu;
    q.link.fs_coord_xy_regid = 0xFCu;
    q.link.fs_coord_zw_regid = 0xFCu;
    q.link.fs_stencilref_regid = 0xFCu;
    q.link.layer_loc = 0xFFu;
    q.link.viewport_loc = 0xFFu;
    q.link.primid_loc = 0xFFu;
    q.link.viewid_loc = 0xFFu;

    q.ext2.clip_dist_03_loc = 0xFFu;
    q.ext2.clip_dist_47_loc = 0xFFu;

    a830_pso_fill_draw_template(&q.pl, &q.mrt, &q.link, &q.ext2, &q.vs, &q.fs, &q.tpl);
    return q;
}

static a830_draw_fast_t makeDummyDraw(const TestPipeQuartet &q, uint32_t w, uint32_t h) {
    a830_draw_fast_t d{};
    d.vs = &q.vs;
    d.fs = q.pl.fs_va ? &q.fs : nullptr;
    d.vs_iova = q.pl.vs_va;
    d.fs_iova = q.pl.fs_va;
    d.primitive_type = A830_PRIM_TRIANGLE;
    d.vertex_count = 6u;
    d.instance_count = 1u;
    d.viewport = {0.0, 0.0, static_cast<double>(w), static_cast<double>(h), 0.0, 1.0};
    d.scissor = {0u, 0u, w, h};
    return d;
}

struct Pm4ScanStats {
    uint32_t pkt4Count          = 0u;
    uint32_t pkt7Count          = 0u;
    uint32_t wfiCount           = 0u;
    uint32_t wmwCount           = 0u;
    uint32_t ccuCntlWrites      = 0u;
    uint32_t evCcuCleanColor    = 0u;
    uint32_t evCcuCleanDepth    = 0u;
    uint32_t evCcuInvColor      = 0u;
    uint32_t evCacheClean       = 0u;
    uint32_t evCacheInv7        = 0u;
    uint32_t evLrzClear         = 0u;
    uint32_t evLrzFlush         = 0u;
    uint32_t evLrzInv           = 0u;
    uint32_t sdsPktCount        = 0u;
    uint32_t spUpdateCntlCount  = 0u;
    uint32_t spConstConfigCount = 0u;
    uint64_t lrzBase            = 0ULL;
    uint64_t lrzFcBase          = 0ULL;
    uint32_t lrzCntlEnabledCnt  = 0u;
    uint32_t lrzCntlDisabledCnt = 0u;
    uint32_t lastLrzCntl        = 0xFFFFFFFFu;
    uint32_t lastRbLrzCntl      = 0xFFFFFFFFu;
    uint32_t rbMrt0Info         = 0u;
    uint64_t rbMrt0Base         = 0ULL;
    uint64_t rbColorFlag0Base   = 0ULL;
    uint32_t rbColorFlag0Pitch  = 0u;
    uint32_t rbResSysInfo       = 0u;
    uint64_t rbResSysBase       = 0ULL;
    uint64_t rbResSysFlagBase   = 0ULL;
    uint32_t rbResSysFlagPitch  = 0u;
    uint32_t a2dDstInfo         = 0u;
    uint64_t a2dDstBase         = 0ULL;
    uint64_t a2dDstFlagBase     = 0ULL;
    uint32_t a2dDstFlagPitch    = 0u;
    uint32_t a2dSrcInfo         = 0u;
    uint64_t a2dSrcBase         = 0ULL;
    uint64_t a2dSrcFlagBase     = 0ULL;
    uint32_t a2dSrcFlagPitch    = 0u;
    bool     sawMrt0Ubwc        = false;
    bool     sawResolveUbwc     = false;
    bool     sawA2dDstUbwc      = false;
    bool     sawA2dSrcUbwc      = false;
};

static Pm4ScanStats scanPm4Stream(const uint32_t *words, uint32_t count) {
    Pm4ScanStats st{};
    uint32_t i = 0u;
    while (i < count) {
        const uint32_t hdr = words[i];
        const uint32_t type = hdr >> 28u;
        if (type == 4u) {
            const uint32_t n = hdr & 0x7Fu;
            const uint32_t reg = (hdr >> 8u) & 0x3FFFFu;
            CHECK(i + 1u + n <= count);
            st.pkt4Count++;
            for (uint32_t k = 0u; k < n; ++k) {
                const uint32_t r = reg + k;
                const uint32_t v = words[i + 1u + k];
                if (r == A830_REG_RB_CCU_CACHE_CNTL) st.ccuCntlWrites++;
                if (r == A830_REG_SP_UPDATE_CNTL) st.spUpdateCntlCount++;
                if (r == A830_REG_A7XX_SP_VS_CONST_CONFIG || r == A830_REG_A7XX_SP_PS_CONST_CONFIG) {
                    st.spConstConfigCount++;
                }
                if (r == A830_REG_GRAS_LRZ_BUFFER_BASE + 0u) {
                    st.lrzBase = (st.lrzBase & 0xFFFFFFFF00000000ULL) | v;
                }
                if (r == A830_REG_GRAS_LRZ_BUFFER_BASE + 1u) {
                    st.lrzBase = (st.lrzBase & 0xFFFFFFFFULL) | (static_cast<uint64_t>(v) << 32u);
                }
                if (r == A830_REG_A6XX_GRAS_LRZ_FAST_CLEAR_BUFFER_BASE + 0u) {
                    st.lrzFcBase = (st.lrzFcBase & 0xFFFFFFFF00000000ULL) | v;
                }
                if (r == A830_REG_A6XX_GRAS_LRZ_FAST_CLEAR_BUFFER_BASE + 1u) {
                    st.lrzFcBase = (st.lrzFcBase & 0xFFFFFFFFULL) | (static_cast<uint64_t>(v) << 32u);
                }
                if (r == A830_REG_GRAS_LRZ_CNTL) {
                    st.lastLrzCntl = v;
                    if ((v & 1u) != 0u) st.lrzCntlEnabledCnt++;
                    else st.lrzCntlDisabledCnt++;
                }
                if (r == A830_REG_A6XX_RB_LRZ_CNTL) st.lastRbLrzCntl = v;
                if (r == A830_REG_A6XX_RB_MRT_BUF_INFO(0)) {
                    st.rbMrt0Info = v;
                    if ((v & A830_A6XX_RB_MRT_BUF_INFO_LOSSLESSCOMPEN) != 0u) st.sawMrt0Ubwc = true;
                }
                if (r == A830_REG_A6XX_RB_MRT_BUF_INFO(0) + 3u) {
                    st.rbMrt0Base = (st.rbMrt0Base & 0xFFFFFFFF00000000ULL) | v;
                }
                if (r == A830_REG_A6XX_RB_MRT_BUF_INFO(0) + 4u) {
                    st.rbMrt0Base = (st.rbMrt0Base & 0xFFFFFFFFULL) | (static_cast<uint64_t>(v) << 32u);
                }
                if (r == A830_REG_A6XX_RB_COLOR_FLAG_BUFFER(0) + 0u) {
                    st.rbColorFlag0Base = (st.rbColorFlag0Base & 0xFFFFFFFF00000000ULL) | v;
                }
                if (r == A830_REG_A6XX_RB_COLOR_FLAG_BUFFER(0) + 1u) {
                    st.rbColorFlag0Base = (st.rbColorFlag0Base & 0xFFFFFFFFULL) | (static_cast<uint64_t>(v) << 32u);
                }
                if (r == A830_REG_A6XX_RB_COLOR_FLAG_BUFFER(0) + 2u) st.rbColorFlag0Pitch = v;
                if (r == A830_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO) {
                    st.rbResSysInfo = v;
                    if ((v & (1u << 2u)) != 0u) st.sawResolveUbwc = true;
                }
                if (r == A830_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_BASE + 0u) {
                    st.rbResSysBase = (st.rbResSysBase & 0xFFFFFFFF00000000ULL) | v;
                }
                if (r == A830_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_BASE + 1u) {
                    st.rbResSysBase = (st.rbResSysBase & 0xFFFFFFFFULL) | (static_cast<uint64_t>(v) << 32u);
                }
                if (r == A830_REG_A6XX_RB_RESOLVE_SYSTEM_FLAG_BUFFER_BASE + 0u) {
                    st.rbResSysFlagBase = (st.rbResSysFlagBase & 0xFFFFFFFF00000000ULL) | v;
                }
                if (r == A830_REG_A6XX_RB_RESOLVE_SYSTEM_FLAG_BUFFER_BASE + 1u) {
                    st.rbResSysFlagBase = (st.rbResSysFlagBase & 0xFFFFFFFFULL) | (static_cast<uint64_t>(v) << 32u);
                }
                if (r == A830_REG_A6XX_RB_RESOLVE_SYSTEM_FLAG_BUFFER_BASE + 2u) st.rbResSysFlagPitch = v;
                if (r == A830_REG_A6XX_RB_A2D_DEST_BUFFER_INFO) {
                    st.a2dDstInfo = v;
                    if ((v & (1u << 12u)) != 0u) st.sawA2dDstUbwc = true;
                }
                if ((st.a2dDstInfo & (1u << 12u)) != 0u) {
                    if (r == A830_REG_A6XX_RB_A2D_DEST_BUFFER_BASE + 0u) {
                        st.a2dDstBase = (st.a2dDstBase & 0xFFFFFFFF00000000ULL) | v;
                    }
                    if (r == A830_REG_A6XX_RB_A2D_DEST_BUFFER_BASE + 1u) {
                        st.a2dDstBase = (st.a2dDstBase & 0xFFFFFFFFULL) | (static_cast<uint64_t>(v) << 32u);
                    }
                    if (r == A830_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE + 0u) {
                        st.a2dDstFlagBase = (st.a2dDstFlagBase & 0xFFFFFFFF00000000ULL) | v;
                    }
                    if (r == A830_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE + 1u) {
                        st.a2dDstFlagBase = (st.a2dDstFlagBase & 0xFFFFFFFFULL) | (static_cast<uint64_t>(v) << 32u);
                    }
                    if (r == A830_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE + 2u) st.a2dDstFlagPitch = v;
                }
                if (r == A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO) {
                    st.a2dSrcInfo = v;
                    if ((v & (1u << 12u)) != 0u) st.sawA2dSrcUbwc = true;
                }
                if ((st.a2dSrcInfo & (1u << 12u)) != 0u) {
                    if (r == A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO + 2u) {
                        st.a2dSrcBase = (st.a2dSrcBase & 0xFFFFFFFF00000000ULL) | v;
                    }
                    if (r == A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO + 3u) {
                        st.a2dSrcBase = (st.a2dSrcBase & 0xFFFFFFFFULL) | (static_cast<uint64_t>(v) << 32u);
                    }
                    if (r == A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE + 0u) {
                        st.a2dSrcFlagBase = (st.a2dSrcFlagBase & 0xFFFFFFFF00000000ULL) | v;
                    }
                    if (r == A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE + 1u) {
                        st.a2dSrcFlagBase = (st.a2dSrcFlagBase & 0xFFFFFFFFULL) | (static_cast<uint64_t>(v) << 32u);
                    }
                    if (r == A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE + 2u) st.a2dSrcFlagPitch = v;
                }
            }
            i += 1u + n;
        } else if (type == 7u) {
            const uint32_t n = hdr & 0x7FFFu;
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            CHECK(i + 1u + n <= count);
            st.pkt7Count++;
            if (op == A830_CP_WAIT_FOR_IDLE) st.wfiCount++;
            if (op == A830_CP_WAIT_MEM_WRITES) st.wmwCount++;
            if (op == A830_CP_SET_DRAW_STATE) st.sdsPktCount++;
            if (op == A830_CP_EVENT_WRITE7 && n >= 1u) {
                const uint32_t ev = words[i + 1u] & 0xFFu;
                if (ev == A830_EV_CCU_CLEAN_COLOR) st.evCcuCleanColor++;
                if (ev == A830_EV_CCU_CLEAN_DEPTH) st.evCcuCleanDepth++;
                if (ev == A830_EV_CCU_INVALIDATE_COLOR) st.evCcuInvColor++;
                if (ev == A830_EV_CACHE_CLEAN) st.evCacheClean++;
                if (ev == A830_EV_CACHE_INVALIDATE7) st.evCacheInv7++;
                if (ev == A830_EV_LRZ_CLEAR) st.evLrzClear++;
                if (ev == A830_EV_LRZ_CACHE_FLUSH) st.evLrzFlush++;
                if (ev == A830_EV_LRZ_CACHE_INVALIDATE) st.evLrzInv++;
            }
            i += 1u + n;
        } else {
            CHECK(false && "Unexpected PM4 packet type");
        }
    }
    return st;
}

static void test_ubwc5_layout_and_tpl1_descriptors() {
    A830Ubwc4Layout k90{};
    CHECK(a830_compute_ubwc4_layout(1206u, 2622u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &k90) == A830_EMIT_OK);
    CHECK(k90.block_width == 16u && k90.block_height == 4u && k90.cpp == 4u);
    CHECK(k90.pitchalign_rel == 2u);
    CHECK(k90.pixel_pitch == 4864u);
    CHECK(k90.pixel_height_aligned == 2624u);
    CHECK(k90.flag_pitch == 128u);
    CHECK(k90.flag_height_aligned == 656u);
    CHECK(k90.flag_layer_size == 0x15000u);
    CHECK(k90.pixel_offset == 0x15000ULL);
    CHECK(k90.total_bo_bytes == 0x15000ULL + 4864ULL * 2624ULL);

    A830Ubwc4Layout hdr{};
    CHECK(a830_compute_ubwc4_layout(1206u, 980u, A830_CB_FMT_RGBA16_FLOAT, 1u, 1u, 1u, &hdr) == A830_EMIT_OK);
    CHECK(hdr.block_width == 8u && hdr.block_height == 4u && hdr.cpp == 8u);
    CHECK(hdr.pitchalign_rel == 3u);
    CHECK(hdr.pixel_pitch == 9728u);
    CHECK(hdr.pixel_height_aligned == 992u);
    CHECK(hdr.flag_pitch == 192u);
    CHECK(hdr.flag_height_aligned == 256u);
    CHECK(hdr.flag_layer_size == 0xC000u);
    CHECK(hdr.pixel_offset == 0xC000ULL);

    A830Ubwc4Layout f32{};
    CHECK(a830_compute_ubwc4_layout(256u, 256u, A830_CB_FMT_RGBA32_FLOAT, 1u, 1u, 1u, &f32) == A830_EMIT_OK);
    CHECK(f32.block_width == 4u && f32.block_height == 4u && f32.cpp == 16u);
    CHECK(f32.pitchalign_rel == 4u);
    CHECK(f32.pixel_pitch == 4096u);

    A830Ubwc4Layout neg{};
    CHECK(a830_compute_ubwc4_layout(256u, 256u, A830_CB_FMT_DEPTH32_FLOAT, 1u, 1u, 1u, &neg) == A830_EMIT_ERR_UNSUPPORTED_FEATURE);
    CHECK(a830_compute_ubwc4_layout(8u, 64u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &neg) == A830_EMIT_ERR_INVALID_ARGUMENT);
    CHECK(a830_compute_ubwc4_layout(256u, 256u, A830_CB_FMT_BGRA8_UNORM, 4u, 1u, 1u, &neg) == A830_EMIT_ERR_UNSUPPORTED_FEATURE);
    CHECK(a830_compute_ubwc4_layout(256u, 256u, A830_CB_FMT_BGRA8_UNORM, 1u, 2u, 1u, &neg) == A830_EMIT_ERR_UNSUPPORTED_FEATURE);

    const uint64_t boVa = 0x0000000182000000ULL;
    A830TextureDescParams tp{};
    tp.gpu_va = boVa; tp.width = 1206u; tp.height = 2622u; tp.depth_or_layers = 1u;
    tp.stride_bytes = k90.pixel_pitch; tp.mip_levels = 1u; tp.sample_count = 1u;
    tp.pixel_format = A830_CB_FMT_BGRA8_UNORM_SRGB; tp.layout = A830_LAYOUT_UBWC_4;
    tp.tex_type = A830_DESC_TEX_2D;
    uint32_t dw[16]{};
    CHECK(a830_pack_texture_descriptor(&tp, dw) == A830_EMIT_OK);
    const uint64_t expPixVa = boVa + k90.pixel_offset;
    CHECK((dw[0] & 0xFFFFFFC0u) == static_cast<uint32_t>(expPixVa & 0xFFFFFFC0ULL));
    CHECK((dw[1] & 0x1FFFFu) == static_cast<uint32_t>((expPixVa >> 32u) & 0x1FFFFULL));
    CHECK(((dw[3] >> 8u) & 0x3u) == static_cast<uint32_t>(A830_SWAP_WZYX));
    CHECK((dw[4] & 0x3u) == static_cast<uint32_t>(A830_TILE6_3));
    CHECK((dw[4] & (1u << 2u)) != 0u);
    CHECK((dw[4] & (1u << 4u)) != 0u);
    CHECK((dw[4] & (1u << 5u)) != 0u);
    CHECK((dw[4] & 0xFFFFFFC0u) == static_cast<uint32_t>(boVa & 0xFFFFFFC0ULL));
    CHECK((dw[5] & 0x1FFFFu) == static_cast<uint32_t>((boVa >> 32u) & 0x1FFFFULL));
    CHECK(((dw[5] >> 17u) & 0xFFu) == (k90.flag_pitch >> 6u));
    CHECK((dw[8] & 0x7FFFu) == (k90.flag_layer_size >> 12u));
    CHECK(((dw[8] >> 24u) & 0xFu) == k90.flag_logw);
    CHECK(((dw[8] >> 28u) & 0xFu) == k90.flag_logh);

    std::printf("  [PASS] test_ubwc5_layout_and_tpl1_descriptors (BGRA8 1206x2622, RGBA16F 1206x980, RGBA32F, TPL1 DW0..8)\n");
}

static void test_pm4_ubwc5_all_four_engines() {
    A830Ubwc4Layout laySys{};
    CHECK(a830_compute_ubwc4_layout(256u, 256u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &laySys) == A830_EMIT_OK);
    A830Ubwc4Layout layGmem{};
    CHECK(a830_compute_ubwc4_layout(1024u, 640u, A830_CB_FMT_RGBA16_FLOAT, 1u, 1u, 1u, &layGmem) == A830_EMIT_OK);

    const uint64_t vaSys  = 0x0000000183000000ULL;
    const uint64_t vaGmem = 0x0000000184000000ULL;
    const uint64_t vaLin  = 0x0000000185000000ULL;

    // A) SYSMEM UBWC5 Clear + 3D Render + Blit T2T (UBWC5 -> Linear) + Blit B2T (Linear -> UBWC5)
    {
        MockDirectIb1 ib1;
        ib1.reset();
        ib1.emitPreamble();
        A830DirectIb1Ops ops = ib1.ops();

        A830RenderPassBeginPayload rp{};
        rp.color_count = 1u; rp.render_width = 256u; rp.render_height = 256u;
        rp.sample_count = 1u; rp.render_mode = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va = vaSys; rp.colors[0].size_bytes = laySys.total_bo_bytes;
        rp.colors[0].width = 256u; rp.colors[0].height = 256u;
        rp.colors[0].stride_bytes = laySys.pixel_pitch;
        rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
        rp.colors[0].layout = A830_LAYOUT_UBWC_4;
        rp.colors[0].load_action = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        A830RpPassMeta meta{}; meta.pass_draws = 1u; meta.drawn_color_mask = 1u;
        A830RpPlanResult plan{};
        CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 65536u, &plan) == A830_EMIT_OK);
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &plan, &meta, 0x190000000ULL, 16u, 65536u) == A830_EMIT_OK);

        CHECK(a830_blit_emit_dirty_rt_barrier(&ops, 0u, 0u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_tex_copy_rot(&ops, vaSys, vaLin,
                                          0u, 0u, 256u, 256u, 0u, 0u, 256u, 256u, 256u, 256u,
                                          laySys.pixel_pitch, 1024u,
                                          A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM,
                                          A830_LAYOUT_UBWC_4, A830_LAYOUT_LINEAR, 0u) == A830_EMIT_OK);

        A830BufferTextureCopyPayload b2t{};
        b2t.buf_va = vaLin; b2t.tex_va = vaSys; b2t.tex_size_bytes = laySys.total_bo_bytes;
        b2t.buf_bytes_per_row = 1024u; b2t.tex_bytes_per_row = laySys.pixel_pitch;
        b2t.tex_width = 256u; b2t.tex_height = 256u; b2t.copy_width = 256u; b2t.copy_height = 256u;
        b2t.pixel_format = A830_CB_FMT_BGRA8_UNORM; b2t.tex_layout = A830_LAYOUT_UBWC_4;
        CHECK(a830_blit_emit_buf_tex(&ops, 1u, &b2t) == A830_EMIT_OK);
        ib1.emitSegmentEnd();

        const auto words = ib1.flattenWords();
        const Pm4ScanStats sc = scanPm4Stream(words.data(), static_cast<uint32_t>(words.size()));
        CHECK(sc.sawMrt0Ubwc);
        CHECK(sc.rbMrt0Base == vaSys + laySys.pixel_offset);
        CHECK(sc.rbColorFlag0Base == vaSys);
        CHECK(sc.rbColorFlag0Pitch == laySys.flag_pitch_reg_val);
        CHECK(sc.sawA2dSrcUbwc);
        CHECK(sc.a2dSrcBase == vaSys + laySys.pixel_offset);
        CHECK(sc.a2dSrcFlagBase == vaSys);
        CHECK(sc.a2dSrcFlagPitch == (laySys.flag_pitch >> 6u));
        CHECK(sc.sawA2dDstUbwc);
        CHECK(sc.a2dDstBase == vaSys + laySys.pixel_offset);
        CHECK(sc.a2dDstFlagBase == vaSys);
        CHECK(sc.a2dDstFlagPitch == laySys.flag_pitch_reg_val);
    }

    // B) GMEM Resolve (LOAD + STORE) into 1024x640 RGBA16F UBWC 5.0
    {
        MockDirectIb1 ib1;
        ib1.reset();
        ib1.emitPreamble();
        A830DirectIb1Ops ops = ib1.ops();

        A830RenderPassBeginPayload rp{};
        rp.color_count = 1u; rp.render_width = 1024u; rp.render_height = 640u;
        rp.sample_count = 1u; rp.render_mode = A830_RENDER_MODE_GMEM;
        rp.colors[0].va = vaGmem; rp.colors[0].size_bytes = layGmem.total_bo_bytes;
        rp.colors[0].width = 1024u; rp.colors[0].height = 640u;
        rp.colors[0].stride_bytes = layGmem.pixel_pitch;
        rp.colors[0].pixel_format = A830_CB_FMT_RGBA16_FLOAT;
        rp.colors[0].layout = A830_LAYOUT_UBWC_4;
        rp.colors[0].load_action = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        A830RpPassMeta meta{}; meta.pass_draws = 2u; meta.drawn_color_mask = 1u;
        A830RpPlanResult plan{};
        CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 65536u, &plan) == A830_EMIT_OK);
        CHECK(plan.use_gmem == 1u);
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &plan, &meta, 0x190001000ULL, 16u, 65536u) == A830_EMIT_OK);
        ib1.emitSegmentEnd();

        const auto words = ib1.flattenWords();
        const Pm4ScanStats sc = scanPm4Stream(words.data(), static_cast<uint32_t>(words.size()));
        CHECK(sc.sawResolveUbwc);
        CHECK(sc.rbResSysBase == vaGmem + layGmem.pixel_offset);
        CHECK(sc.rbResSysFlagBase == vaGmem);
        CHECK(sc.rbResSysFlagPitch == layGmem.flag_pitch_reg_val);
    }

    std::printf("  [PASS] test_pm4_ubwc5_all_four_engines (3D RB MRT, GMEM Resolve, A2D Clear, A2D Src+Dst Blit)\n");
}

static void test_47pass_app_library_compositor_sysmem_turbo() {
    A830Ubwc4Layout laySmall{};
    CHECK(a830_compute_ubwc4_layout(320u, 320u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &laySmall) == A830_EMIT_OK);
    A830Ubwc4Layout layBlur{};
    CHECK(a830_compute_ubwc4_layout(604u, 1312u, A830_CB_FMT_RGBA16_FLOAT, 1u, 1u, 1u, &layBlur) == A830_EMIT_OK);

    MockDirectIb1 ib1;
    ib1.reset(262144u);
    ib1.emitPreamble();
    A830DirectIb1Ops ops = ib1.ops();
    uint32_t sysCnt = 0u, gmemCnt = 0u;

    auto addPass = [&](uint64_t va, uint64_t sz, uint32_t w, uint32_t h, uint32_t stride,
                       uint16_t fmt, uint16_t layout, uint8_t loadAct, uint32_t numDraws,
                       bool needBarrierBefore, uint32_t idx) {
        A830RenderPassBeginPayload rp{};
        rp.color_count = 1u; rp.render_width = w; rp.render_height = h;
        rp.sample_count = 1u; rp.render_mode = A830_RENDER_MODE_GMEM;
        rp.colors[0].va = va; rp.colors[0].size_bytes = sz;
        rp.colors[0].width = w; rp.colors[0].height = h;
        rp.colors[0].stride_bytes = stride; rp.colors[0].pixel_format = fmt;
        rp.colors[0].layout = layout; rp.colors[0].load_action = loadAct;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE; rp.colors[0].sample_count = 1u;
        A830RpPassMeta meta{};
        meta.pass_draws = numDraws; meta.drawn_color_mask = 1u;
        meta.has_prepass_rb_to_tpl1 = needBarrierBefore ? 1u : 0u;
        A830RpPlanResult plan{};
        CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 262144u, &plan) == A830_EMIT_OK);
        if (plan.use_gmem) ++gmemCnt; else ++sysCnt;
        CHECK(a830_rp_stitch_ib1_with_draw_cs(
            &ops, &plan, &meta, 0x1A0000000ULL + idx * 0x1000ULL, 16u, 262144u) == A830_EMIT_OK);
    };

    for (uint32_t p = 0u; p < 30u; ++p) {
        addPass(0x190000000ULL + static_cast<uint64_t>(p) * 0x100000ULL,
                laySmall.total_bo_bytes, 320u, 320u, laySmall.pixel_pitch,
                A830_CB_FMT_BGRA8_UNORM, A830_LAYOUT_UBWC_4, A830_LOAD_CLEAR, 1u, false, p);
    }
    for (uint32_t p = 0u; p < 12u; ++p) {
        addPass(0x194000000ULL + static_cast<uint64_t>(p & 1u) * 0x800000ULL,
                layBlur.total_bo_bytes, 604u, 1312u, layBlur.pixel_pitch,
                A830_CB_FMT_RGBA16_FLOAT, A830_LAYOUT_UBWC_4, A830_LOAD_CLEAR, 1u, true, 30u + p);
    }
    for (uint32_t p = 0u; p < 5u; ++p) {
        addPass(0x198000000ULL, 5120ULL * 2624ULL, 1206u, 2622u, 5120u,
                A830_CB_FMT_BGRA8_UNORM, A830_LAYOUT_LINEAR, A830_LOAD_LOAD, 2u, (p == 0u), 42u + p);
    }
    ib1.emitSegmentEnd();

    CHECK(ib1.segs.size() == 1u);
    CHECK(sysCnt == 47u && gmemCnt == 0u);
    const auto &seg = ib1.segs[0];
    const Pm4ScanStats sc = scanPm4Stream(seg.words.data(), seg.used);
    std::printf("  [INFO] 47-pass compositor stats: ib1=%u dw, ccuCntl=%u, WFI=%u, WMW=%u, ccuClean=%u, ccuInv=%u, ucheClean=%u, ucheInv=%u\n",
                seg.used, sc.ccuCntlWrites, sc.wfiCount, sc.wmwCount,
                sc.evCcuCleanColor, sc.evCcuInvColor, sc.evCacheClean, sc.evCacheInv7);
    CHECK(sc.ccuCntlWrites == 1u);
    CHECK(sc.wfiCount == 58u);
    CHECK(sc.wfiCount >= 42u);
    CHECK(sc.wmwCount == 14u);
    CHECK(sc.evCacheInv7 == 14u);
    CHECK(sc.evCacheClean == 1u);
    CHECK(seg.used <= 25901u);

    std::printf("  [PASS] test_47pass_app_library_compositor_sysmem_turbo (47 SYSMEM / 0 GMEM, 1 CCU setup, %u WFIs, %u UCHE clean, %u UCHE inv)\n",
                sc.wfiCount, sc.evCacheClean, sc.evCacheInv7);
}

static void test_phase8_async_surface_fence_and_lrz() {
    // Part A: Lock-free CL0 pending_surf[4] ABI, triple-buffer reuse & 32-bit fence wraparound
    A830SubmitRing ring{};
    a830_ring_init(&ring);
    uint32_t fOut = 0u;
    CHECK(!a830_ring_max_pending_surface_fence(&ring, 101u, &fOut));

    a830_ring_publish_pending_surface(&ring, 101u, 10ULL);
    a830_ring_publish_pending_surface(&ring, 102u, 11ULL);
    a830_ring_publish_pending_surface(&ring, 103u, 12ULL);
    a830_ring_publish_pending_surface(&ring, 104u, 13ULL);
    a830_ring_publish_pending_surface(&ring, 101u, 14ULL);
    CHECK(a830_ring_max_pending_surface_fence(&ring, 101u, &fOut) && fOut == 14u);
    CHECK(a830_ring_max_pending_surface_fence(&ring, 102u, &fOut) && fOut == 11u);
    CHECK(a830_ring_max_pending_surface_fence(&ring, 103u, &fOut) && fOut == 12u);
    CHECK(a830_ring_max_pending_surface_fence(&ring, 104u, &fOut) && fOut == 13u);
    a830_ring_publish_pending_surface(&ring, 200u, 0xFFFFFFFEULL);
    CHECK(a830_ring_max_pending_surface_fence(&ring, 200u, &fOut) && fOut == 0xFFFFFFFEu);
    a830_ring_publish_pending_surface(&ring, 200u, 0x100000002ULL);
    CHECK(a830_ring_max_pending_surface_fence(&ring, 200u, &fOut) && fOut == 2u);

    // Part B: Exact Mesa 26.3.3 A830 (num_slices=3) HW LRZ layout + PM4 emission + direction-flip guard
    a830_lrz_layout_t lrzK90{};
    CHECK(a830_compute_lrz_layout(1206u, 2622u, 1u, &lrzK90));
    CHECK(lrzK90.lrz_pitch == 64u);
    CHECK(lrzK90.lrz_slice_pitch == 21u * 16u * 64u * 2u);
    CHECK(lrzK90.lrz_layer_size == lrzK90.lrz_slice_pitch * 3u);
    CHECK(lrzK90.lrz_fc_bytes <= 2048u);
    CHECK(lrzK90.total_bytes >= lrzK90.lrz_fc_offset + 32576u);

    a830_lrz_layout_t lrz256{};
    CHECK(a830_compute_lrz_layout(256u, 256u, 1u, &lrz256));
    CHECK(!a830_compute_lrz_layout(256u, 256u, 4u, &lrz256));

    const uint64_t kLrzVa = 0x1A8000000ULL;
    const auto pipe = makeDummyQuartet();
    auto emitDepthPass = [&](bool flipDirection) -> Pm4ScanStats {
        a830_bo_t cbo{1ULL, 0x1A0000000ULL, 256ULL * 256ULL * 4ULL, nullptr, 0u, 0u, 0ULL};
        a830_bo_t dbo{2ULL, 0x1A4000000ULL, 256ULL * 256ULL * 4ULL, nullptr, 0u, 0u, 0ULL};
        a830_render_pass_desc_t rp{};
        rp.color_count = 1u; rp.render_width = 256u; rp.render_height = 256u;
        rp.sample_count = 1u; rp.use_gmem = 0u; rp.lrz_va = kLrzVa; rp.clear_depth = 1.0;
        rp.color[0].surface = {&cbo, 0ULL, 256u, 256u, 1u, 1024u, A830_FMT_BGRA8_UNORM, 1u, 1u, 1u, 0u, 0u, 0u, 0u, 0u, 0ULL};
        rp.color[0].load_action = A830_LOAD_CLEAR; rp.color[0].store_action = A830_STORE_STORE;
        rp.depth_surface = {&dbo, 0ULL, 256u, 256u, 1u, 1024u, A830_FMT_DEPTH32_FLOAT, 1u, 1u, 1u, 1u, 0u, 0u, 0u, 0u, 0ULL};
        rp.depth_load_action = A830_LOAD_CLEAR; rp.depth_store_action = A830_STORE_STORE;
        a830_gmem_plan_t gplan{}; gplan.valid = 1u; gplan.use_gmem = 0u;

        std::vector<uint32_t> buf(65536u, 0u);
        a830_bo_t ibo{3ULL, 0x1AC000000ULL, buf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
        a830_pm4_stream_t st{};
        CHECK(a830_pm4_init(&st, buf.data(), static_cast<uint32_t>(buf.size()), &ibo, ibo.iova) == A830_OK);
        CHECK(a830_pm4_emit_render_pass_begin_planned(&st, &rp, &gplan) == A830_OK);

        a830_draw_fast_t d = makeDummyDraw(pipe, 256u, 256u);
        d.depth_stencil.depth_test_enable = 1u;
        d.depth_stencil.depth_write_enable = 1u;
        d.depth_stencil.depth_compare_func = A830_COMPARE_LESS;
        a830_draw_dyn_state_t dyn{}; dyn.rp_sample_count = 1u;
        CHECK(a830_pm4_emit_draw_direct(&st, &d, &pipe.tpl, &dyn) == A830_OK);
        if (flipDirection) {
            d.depth_stencil.depth_compare_func = A830_COMPARE_GREATER;
        }
        CHECK(a830_pm4_emit_draw_direct(&st, &d, &pipe.tpl, &dyn) == A830_OK);
        CHECK(a830_pm4_emit_render_pass_end_planned(&st, &rp, &gplan) == A830_OK);
        return scanPm4Stream(buf.data(), st.word_count);
    };

    Pm4ScanStats scClean = emitDepthPass(false);
    CHECK(scClean.lrzBase == kLrzVa);
    CHECK(scClean.lrzFcBase == kLrzVa + lrz256.lrz_fc_offset);
    CHECK(scClean.evLrzClear == 1u);
    CHECK(scClean.lrzCntlEnabledCnt >= 3u);
    CHECK(scClean.evLrzFlush == 1u);
    CHECK(scClean.evLrzInv == 1u);
    CHECK(scClean.lastLrzCntl == 0u);
    CHECK(scClean.lastRbLrzCntl == 0u);

    Pm4ScanStats scFlip = emitDepthPass(true);
    CHECK(scFlip.evLrzClear == 1u);
    CHECK(scFlip.lrzCntlEnabledCnt == 2u);
    CHECK(scFlip.lastLrzCntl == 0u);
    CHECK(scFlip.lastRbLrzCntl == 0u);

    std::printf("  [PASS] test_phase8_async_surface_fence_and_lrz (CL0 pending_surf[4], K90 LRZ %uB, dir-flip guard OK)\n",
                lrzK90.total_bytes);
}

static void test_phase9_pso_sds_ib1_savings() {
    const auto pipeA = makeDummyQuartet(0x84000000ULL, 0x84001000ULL);
    const auto pipeB = makeDummyQuartet(0x84002000ULL, 0x84003000ULL);

    uint32_t sdsWordsA[320]{}, sdsWordsB[320]{};
    uint32_t sdsCntA = 0u, sdsCntB = 0u;
    CHECK(a830_pm4_compile_pso_draw_state(&pipeA.pl, &pipeA.mrt, &pipeA.link, &pipeA.ext2,
                                          sdsWordsA, 320u, &sdsCntA) == A830_EMIT_OK);
    CHECK(a830_pm4_compile_pso_draw_state(&pipeB.pl, &pipeB.mrt, &pipeB.link, &pipeB.ext2,
                                          sdsWordsB, 320u, &sdsCntB) == A830_EMIT_OK);
    CHECK(sdsCntA >= 64u && sdsCntA < 320u && sdsCntB >= 64u && sdsCntB < 320u);
    const Pm4ScanStats sdsScan = scanPm4Stream(sdsWordsA, sdsCntA);
    CHECK(sdsScan.spUpdateCntlCount == 0u);
    CHECK(sdsScan.spConstConfigCount == 0u);

    auto measureAlternatingFrame = [&](bool withSds, uint32_t &outWords, uint32_t &outSdsPkts) {
        std::vector<uint32_t> buf(262144u, 0u);
        a830_bo_t bo{1ULL, 0x1B0000000ULL, buf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
        a830_pm4_stream_t st{};
        CHECK(a830_pm4_init(&st, buf.data(), static_cast<uint32_t>(buf.size()), &bo, bo.iova) == A830_OK);
        for (uint32_t p = 0u; p < 47u; ++p) {
            for (uint32_t d = 0u; d < 4u; ++d) {
                const bool useA = ((d & 1u) == 0u);
                const TestPipeQuartet &q = useA ? pipeA : pipeB;
                if (withSds) {
                    CHECK(a830_pm4_emit_dual_sds_packet(
                        &st, useA ? 0x1B0000000ULL : 0x1B0001000ULL,
                        useA ? sdsCntA : sdsCntB, 0ULL, 0u) == A830_OK);
                }
                a830_draw_fast_t dr = makeDummyDraw(q, 320u, 320u);
                a830_draw_dyn_state_t dyn{};
                dyn.rp_sample_count = 1u;
                dyn.skip_pso_immutable = withSds ? 1u : 0u;
                dyn.use_dirty_mask = 1u;
                dyn.dirty_mask = withSds ? A830_DRAW_DIRTY_SP_CONFIG : A830_DRAW_DIRTY_ALL;
                CHECK(a830_pm4_emit_draw_direct(&st, &dr, &q.tpl, &dyn) == A830_OK);
            }
        }
        const Pm4ScanStats sc = scanPm4Stream(buf.data(), st.word_count);
        outWords = st.word_count;
        outSdsPkts = sc.sdsPktCount;
    };

    uint32_t flatWords = 0u, flatSds = 0u, sdsWords = 0u, sdsPkts = 0u;
    measureAlternatingFrame(false, flatWords, flatSds);
    measureAlternatingFrame(true, sdsWords, sdsPkts);
    CHECK(flatSds == 0u);
    CHECK(sdsPkts == 47u * 4u);
    CHECK(sdsWords * 100u < flatWords * 65u);
    CHECK(flatWords - sdsWords >= 47u * 4u * 135u);

    std::printf("  [PASS] test_phase9_pso_sds_ib1_savings (sds=%u dw, 47x4-PSO draw_cs %u -> %u dw, -%.1f%%, sdsPkts=%u)\n",
                sdsCntA, flatWords, sdsWords,
                100.0 * (1.0 - static_cast<double>(sdsWords) / static_cast<double>(flatWords)),
                sdsPkts);
}

static void test_phase11_multi_surface_ring_and_16_pending_surfs() {
    A830SubmitRing ring{};
    a830_ring_init(&ring);

    for (uint32_t i = 1u; i <= A830_RING_PENDING_SURFS; ++i) {
        a830_ring_publish_pending_surface(&ring, 100u + i, 1000ULL + i);
    }
    for (uint32_t i = 1u; i <= A830_RING_PENDING_SURFS; ++i) {
        uint32_t maxF = 0u;
        CHECK(a830_ring_max_pending_surface_fence(&ring, 100u + i, &maxF));
        CHECK(maxF == 1000u + i);
    }
    CHECK(a830_ring_has_any_pending_surface_after(&ring, 1015u));
    CHECK(!a830_ring_has_any_pending_surface_after(&ring, 1016u));

    CHECK(A830_SLOT_MAX_WAIT_SURFS == 12u && A830_SLOT_MAX_WRITE_SURFS == 16u);
    CHECK(sizeof(A830SlotSurfaces) == 128u);
    CHECK(sizeof(A830SubmitRing) == 12544u && sizeof(A830SubmitRing) < 16384u);
    CHECK(offsetof(A830SubmitRing, slot_surfs) == 4352u);
    A830SubmitSlot inSlot{};
    inSlot.ib1_iova = 0x180000000ULL; inSlot.ib1_dwords = 64u;
    inSlot.flags = A830_SUBMIT_HAS_WAIT_SURFACE | A830_SUBMIT_WAIT_ALL_READS | A830_SUBMIT_UBWC5_WRITE;
    inSlot.fence_seq = 2001ULL; inSlot.wait_surface_id = 501u; inSlot.target_surface_id = 901ULL;
    A830SlotSurfaces inSurfs{};
    inSurfs.wait_count = A830_SLOT_MAX_WAIT_SURFS;
    inSurfs.write_count = A830_SLOT_MAX_WRITE_SURFS;
    for (uint32_t i = 0u; i < A830_SLOT_MAX_WAIT_SURFS; ++i)  inSurfs.wait_sids[i]  = 501u + i;
    for (uint32_t i = 0u; i < A830_SLOT_MAX_WRITE_SURFS; ++i) inSurfs.write_sids[i] = 901u + i;

    CHECK(a830_ring_push_ex(&ring, &inSlot, &inSurfs));
    A830SubmitSlot outSlot{};
    A830SlotSurfaces outSurfs{};
    CHECK(a830_ring_pop_ex(&ring, &outSlot, &outSurfs));
    CHECK(outSlot.fence_seq == 2001ULL);
    CHECK((outSlot.flags & A830_SUBMIT_WAIT_ALL_READS) != 0u);
    CHECK((outSlot.flags & A830_SUBMIT_UBWC5_WRITE) != 0u);
    CHECK(outSurfs.wait_count == A830_SLOT_MAX_WAIT_SURFS);
    CHECK(outSurfs.write_count == A830_SLOT_MAX_WRITE_SURFS);
    for (uint32_t i = 0u; i < A830_SLOT_MAX_WAIT_SURFS; ++i)  CHECK(outSurfs.wait_sids[i]  == 501u + i);
    for (uint32_t i = 0u; i < A830_SLOT_MAX_WRITE_SURFS; ++i) CHECK(outSurfs.write_sids[i] == 901u + i);

    std::printf("  [PASS] test_phase11_multi_surface_ring_and_16_pending_surfs (16 pending_surfs, 12 wait + 16 write sids, WAIT_ALL_READS)\n");
}

static void test_phase11_gmem_sds_subpass_slice_fence_and_12mb_tiling() {
    auto verifyGmemSdsFbPass = [](uint32_t w, uint32_t h, uint32_t colorCnt, bool withDs, uint32_t expectedTiles) {
        const uint16_t fmts[3] = { A830_CB_FMT_RGBA16_FLOAT, A830_CB_FMT_RGBA8_UNORM, A830_CB_FMT_BGRA8_UNORM };
        const uint32_t bpps[3] = { 8u, 4u, 4u };
        const auto pipeA = makeDummyQuartet(0x85000000ULL, 0x85001000ULL, colorCnt, true,
                                            (colorCnt == 1u) ? nullptr : fmts);
        const auto pipeB = makeDummyQuartet(0x85002000ULL, 0x85003000ULL, colorCnt, true,
                                            (colorCnt == 1u) ? nullptr : fmts);
        uint32_t sdsA[320]{}, sdsB[320]{};
        uint32_t sdsCntA = 0u, sdsCntB = 0u;
        CHECK(a830_pm4_compile_pso_draw_state(&pipeA.pl, &pipeA.mrt, &pipeA.link, &pipeA.ext2,
                                              sdsA, 320u, &sdsCntA) == A830_EMIT_OK);
        CHECK(a830_pm4_compile_pso_draw_state(&pipeB.pl, &pipeB.mrt, &pipeB.link, &pipeB.ext2,
                                              sdsB, 320u, &sdsCntB) == A830_EMIT_OK);

        // Record reusable draw_cs with SDS(A) + draw + patchable fb_fetch barrier + SDS(B) + draw.
        std::vector<uint32_t> drawBuf(4096u, 0u);
        a830_bo_t dbo{1ULL, 0x1C0000000ULL, drawBuf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
        a830_pm4_stream_t ds{};
        CHECK(a830_pm4_init(&ds, drawBuf.data(), static_cast<uint32_t>(drawBuf.size()), &dbo, dbo.iova) == A830_OK);
        CHECK(a830_pm4_emit_dual_sds_packet(&ds, 0x1B1000000ULL, sdsCntA, 0ULL, 0u) == A830_OK);
        a830_draw_fast_t dA = makeDummyDraw(pipeA, w, h);
        a830_draw_dyn_state_t dyn{}; dyn.rp_sample_count = 1u; dyn.skip_pso_immutable = 1u;
        CHECK(a830_pm4_emit_draw_direct(&ds, &dA, &pipeA.tpl, &dyn) == A830_OK);
        A830MidPassBarrierPatch bp{};
        CHECK(a830_rp_emit_patchable_fb_barrier_slot(&ds, &bp.word_off) == A830_OK);
        CHECK(a830_pm4_emit_dual_sds_packet(&ds, 0x1B1001000ULL, sdsCntB, 0ULL, 0u) == A830_OK);
        a830_draw_fast_t dB = makeDummyDraw(pipeB, w, h);
        CHECK(a830_pm4_emit_draw_direct(&ds, &dB, &pipeB.tpl, &dyn) == A830_OK);

        A830RenderPassBeginPayload rp{};
        rp.color_count = colorCnt; rp.has_depth_stencil = withDs ? 1u : 0u;
        rp.render_width = w; rp.render_height = h; rp.sample_count = 1u;
        rp.render_mode = A830_RENDER_MODE_GMEM;
        for (uint32_t i = 0u; i < colorCnt; ++i) {
            const uint32_t bpp = (colorCnt == 1u) ? 4u : bpps[i];
            rp.colors[i].va = 0x1A0000000ULL + i * 0x2000000ULL;
            rp.colors[i].stride_bytes = ((w + 63u) & ~63u) * bpp;
            rp.colors[i].size_bytes = static_cast<uint64_t>(rp.colors[i].stride_bytes) * ((h + 15u) & ~15u);
            rp.colors[i].width = w; rp.colors[i].height = h;
            rp.colors[i].pixel_format = (colorCnt == 1u) ? A830_CB_FMT_BGRA8_UNORM : fmts[i];
            rp.colors[i].layout = A830_LAYOUT_TILED_6_3;
            rp.colors[i].load_action = A830_LOAD_CLEAR; rp.colors[i].store_action = A830_STORE_STORE;
            rp.colors[i].sample_count = 1u;
        }
        if (withDs) {
            rp.depth_stencil.va = 0x1A8000000ULL;
            rp.depth_stencil.stride_bytes = ((w + 63u) & ~63u) * 4u;
            rp.depth_stencil.size_bytes = static_cast<uint64_t>(rp.depth_stencil.stride_bytes) * ((h + 15u) & ~15u);
            rp.depth_stencil.width = w; rp.depth_stencil.height = h;
            rp.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT;
            rp.depth_stencil.layout = A830_LAYOUT_TILED_6_3;
            rp.depth_stencil.load_action = A830_LOAD_CLEAR; rp.depth_stencil.store_action = A830_STORE_DONT_CARE;
            rp.depth_stencil.sample_count = 1u;
        }
        A830RpPassMeta meta{};
        meta.pass_draws = 2u; meta.uses_fb_fetch = 1u; meta.fb_fetch_mask = 1u;
        meta.drawn_color_mask = (1u << colorCnt) - 1u; meta.used_sds = 1u;
        A830RpPlanResult plan{};
        CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 262144u, &plan) == A830_EMIT_OK);
        CHECK(plan.use_gmem == 1u && plan.num_tiles == expectedTiles);
        a830_rp_patch_draw_cs(drawBuf.data(), ds.word_count, plan.use_gmem, nullptr, 0u, &bp, 1u);

        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &plan, &meta, dbo.iova, ds.word_count, 262144u) == A830_EMIT_OK);

        // Verify draw_cs invariants: SDS(A) < DEBUG_LABEL + SUBPASS_SLICE_FENCE + DEBUG_LABEL < SDS(B),
        // zero WFI / CACHE_INVALIDATE7 / DISABLE_ALL inside draw_cs.
        uint32_t sdsEnableCnt = 0u, sdsDisableAllInIb2 = 0u, wfiInIb2 = 0u, inv7InIb2 = 0u;
        uint32_t sliceFenceCnt = 0u, dbgLabelCnt = 0u;
        uint32_t firstSdsPos = UINT32_MAX, secondSdsPos = UINT32_MAX, sliceFencePos = UINT32_MAX;
        for (uint32_t i = 0u; i < ds.word_count; ) {
            const uint32_t hdr = drawBuf[i], type = hdr >> 28u;
            if (type == 4u) { i += 1u + (hdr & 0x7Fu); }
            else if (type == 7u) {
                const uint32_t n = hdr & 0x7FFFu, op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_WAIT_FOR_IDLE) wfiInIb2++;
                if (op == A830_CP_EVENT_WRITE7 && n >= 1u) {
                    const uint32_t ev = drawBuf[i + 1u] & 0xFFu;
                    if (ev == A830_EV_CACHE_INVALIDATE7) inv7InIb2++;
                    if (ev == A830_EV_SUBPASS_SLICE_FENCE) { sliceFenceCnt++; sliceFencePos = i; }
                    if (ev == A830_EV_DEBUG_LABEL) dbgLabelCnt++;
                }
                if (op == A830_CP_SET_DRAW_STATE && n >= 3u) {
                    const uint32_t dw0 = drawBuf[i + 1u];
                    if ((dw0 & PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL) != 0u) sdsDisableAllInIb2++;
                    else if ((dw0 & 0xFFFFu) > 0u) {
                        sdsEnableCnt++;
                        if (firstSdsPos == UINT32_MAX) firstSdsPos = i;
                        else secondSdsPos = i;
                    }
                }
                i += 1u + n;
            } else CHECK(false);
        }
        CHECK(sdsEnableCnt == 2u && sdsDisableAllInIb2 == 0u && wfiInIb2 == 0u && inv7InIb2 == 0u);
        CHECK(sliceFenceCnt == 1u && dbgLabelCnt == 2u);
        CHECK(firstSdsPos < sliceFencePos && sliceFencePos < secondSdsPos);

        // Verify IB1 invokes draw_cs exactly expectedTiles times + 1x DISABLE_ALL after last IB2.
        const auto w1 = ib1.flattenWords();
        uint32_t ib2Calls = 0u, ib1LastIb2Pos = 0u, ib1DisableAllCnt = 0u, ib1DisableAllPos = 0u;
        for (uint32_t i = 0u; i < w1.size(); ) {
            const uint32_t hdr = w1[i], type = hdr >> 28u;
            if (type == 4u) { i += 1u + (hdr & 0x7Fu); }
            else if (type == 7u) {
                const uint32_t n = hdr & 0x7FFFu, op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_INDIRECT_BUFFER) { ib2Calls++; ib1LastIb2Pos = i; }
                if (op == A830_CP_SET_DRAW_STATE && n >= 3u &&
                    (w1[i + 1u] & PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL) != 0u) {
                    ib1DisableAllCnt++; ib1DisableAllPos = i;
                }
                i += 1u + n;
            } else CHECK(false);
        }
        CHECK(ib2Calls == expectedTiles);
        CHECK(ib1DisableAllCnt == 1u && ib1DisableAllPos > ib1LastIb2Pos);
    };

    verifyGmemSdsFbPass(192u, 192u, 3u, true, 1u);
    verifyGmemSdsFbPass(1206u, 2622u, 1u, false, 2u);

    // 3. VS-only (fs == nullptr): SP_VS_OUTPUT_REG(0) != 0 and VPC_VS_CNTL.POSITIONLOC == 0
    {
        TestPipeQuartet vsOnly = makeDummyQuartet(0x86000000ULL, 0ULL, 1u, false);
        vsOnly.pl.vs_out_reg[0] = 6u | (0xFu << 8u);
        vsOnly.link.vs_out_reg[0] = 6u | (0xFu << 8u);
        uint32_t sdsVsOnly[320]{};
        uint32_t sdsVsCnt = 0u;
        CHECK(a830_pm4_compile_pso_draw_state(&vsOnly.pl, &vsOnly.mrt, &vsOnly.link, &vsOnly.ext2,
                                              sdsVsOnly, 320u, &sdsVsCnt) == A830_EMIT_OK);
        uint32_t gotOutReg = 0u, gotVpcVsCntl = 0u;
        for (uint32_t i = 0u; i < sdsVsCnt; ) {
            const uint32_t hdr = sdsVsOnly[i];
            CHECK((hdr >> 28u) == 4u);
            const uint32_t n = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
            for (uint32_t k = 0u; k < n; ++k) {
                if (reg + k == A830_REG_A6XX_SP_VS_OUTPUT_REG(0)) gotOutReg = sdsVsOnly[i + 1u + k];
                if (reg + k == A830_REG_VPC_VS_CNTL)              gotVpcVsCntl = sdsVsOnly[i + 1u + k];
            }
            i += 1u + n;
        }
        CHECK(gotOutReg == (6u | (0xFu << 8u)));
        CHECK(((gotVpcVsCntl >> 8u) & 0xFFu) == 0u);
        CHECK((gotVpcVsCntl & 0xFFu) == 4u);
    }

    std::printf("  [PASS] test_phase11_gmem_sds_subpass_slice_fence_and_12mb_tiling (192x192 3-MRT+DS=1x1 tile, SUBPASS_SLICE_FENCE<SDS, post-tile IB1 DISABLE_ALL, VS-only POS_LOC=0)\n");
}

static void test_a2d_hardware_rotation_transposed() {
    auto checkRot = [](uint32_t sw, uint32_t sh, uint32_t sStr,
                       uint32_t dw, uint32_t dh, uint32_t dStr,
                       uint32_t rot, A830EmitStatus expectSt) {
        MockDirectIb1 ib1; ib1.reset(65536u);
        A830DirectIb1Ops ops = ib1.ops();
        const A830EmitStatus st = a830_blit_emit_tex_copy_rot(
            &ops, 0x10000000ULL, 0x20000000ULL,
            0u, 0u, sw, sh, 0u, 0u, dw, dh, sw, sh, sStr, dStr,
            A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM,
            A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR, rot);
        CHECK(st == expectSt);
        if (expectSt == A830_EMIT_OK) {
            const auto w = ib1.flattenWords();
            uint32_t gotRbBlt = 0xFFFFFFFFu, gotGrasBlt = 0xFFFFFFFFu;
            uint32_t gotSrcXmax = 0u, gotSrcYmax = 0u, gotDstBr = 0u;
            for (uint32_t i = 0u; i < w.size(); ) {
                const uint32_t hdr = w[i], type = hdr >> 28u;
                if (type == 4u) {
                    const uint32_t n = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                    for (uint32_t k = 0u; k < n; ++k) {
                        const uint32_t r = reg + k, v = w[i + 1u + k];
                        if (r == A830_REG_A6XX_RB_A2D_BLT_CNTL)       gotRbBlt = v;
                        if (r == A830_REG_GRAS_A2D_BLT_CNTL)          gotGrasBlt = v;
                        if (r == A830_REG_GRAS_A2D_SRC_XMIN + 1u)     gotSrcXmax = v >> 8u;
                        if (r == A830_REG_GRAS_A2D_SRC_XMIN + 3u)     gotSrcYmax = v >> 8u;
                        if (r == A830_REG_GRAS_A2D_SRC_XMIN + 5u)     gotDstBr = v;
                    }
                    i += 1u + n;
                } else { i += 1u + (hdr & 0x7FFFu); }
            }
            CHECK((gotRbBlt & 0x7u) == rot && (gotGrasBlt & 0x7u) == rot);
            CHECK((gotRbBlt & (1u << 30u)) == 0u);
            CHECK(gotSrcXmax == sw - 1u && gotSrcYmax == sh - 1u);
            CHECK((gotDstBr & 0x3FFFu) == dw - 1u && ((gotDstBr >> 16u) & 0x3FFFu) == dh - 1u);
        }
    };
    checkRot(2622u, 1206u, 10496u, 1206u, 2622u, 4864u, 3u, A830_EMIT_OK);
    checkRot(1206u, 2622u, 4864u, 2622u, 1206u, 10496u, 1u, A830_EMIT_OK);
    checkRot(1206u, 2622u, 4864u, 1206u, 2622u, 4864u, 2u, A830_EMIT_OK);
    checkRot(128u, 128u, 512u, 128u, 128u, 512u, 7u, A830_EMIT_ERR_INVALID_ARGUMENT);
    std::printf("  [PASS] test_a2d_hardware_rotation_transposed (ROTATE_270/90/180 + invalid reject)\n");
}

static void test_format_table_and_backing_planner() {
    using namespace a830::pm4;

    const A830FormatDesc bgra8 = lookupA830Format(80u);
    CHECK(bgra8.known && bgra8.nmFormat == A830_CB_FMT_BGRA8_UNORM && bgra8.bpp == 4u);
    CHECK(bgra8.linearRowAlign == 64u && bgra8.iboRowAlign == 64u);
    CHECK((bgra8.caps & A830_FMT_CAP_SCANOUT_UBWC5) != 0u);

    const A830FormatDesc rgba16f = lookupA830Format(115u);
    CHECK(rgba16f.known && rgba16f.bpp == 8u && rgba16f.iboRowAlign == 128u);
    CHECK((rgba16f.caps & A830_FMT_CAP_UBWC5) != 0u && (rgba16f.caps & A830_FMT_CAP_SCANOUT_UBWC5) == 0u);

    const A830FormatDesc rgba32f = lookupA830Format(125u);
    CHECK(rgba32f.known && rgba32f.bpp == 16u && rgba32f.iboRowAlign == 256u);

    const A830FormatDesc d32s8 = lookupA830Format(260u);
    CHECK(d32s8.known && d32s8.nmFormat == A830_CB_FMT_DEPTH32_FLOAT_STENCIL8);
    CHECK((d32s8.caps & A830_FMT_CAP_TILED63) != 0u && (d32s8.caps & A830_FMT_CAP_UBWC5) == 0u);

    const A830FormatDesc astc8x6 = lookupA830Format(211u);
    CHECK(astc8x6.known && astc8x6.blockW == 8u && astc8x6.blockH == 6u && astc8x6.bpp == 16u);
    CHECK((astc8x6.caps & A830_FMT_CAP_COMPRESSED) != 0u);

    {
        A830TexturePlanInput in{};
        in.mtlFormat = 80u; in.width = 1206u; in.height = 2622u;
        in.usage = kMtlUsageShaderRead | kMtlUsageRenderTarget;
        in.framebufferOnly = true; in.hasIOSurface = true; in.surfaceBytesPerRow = 4864u;
        in.deviceUbwc5Capable = true;
        in.kernelLayoutModifier = A830_MOD_LINEAR | A830_MOD_CAP_UBWC5;
        in.kernelSurfaceUbwc5Capable = true;
        const auto rQualified = a830PlanTextureBacking(in);
        CHECK(rQualified.tileMode == A830_TILE_LINEAR && !rQualified.ubwc &&
              rQualified.ubwcEligible && !rQualified.requireLinearImport);

        in.kernelLayoutModifier = A830_MOD_LINEAR;
        in.kernelSurfaceUbwc5Capable = false;
        const auto rUnqualified = a830PlanTextureBacking(in);
        CHECK(rUnqualified.tileMode == A830_TILE_LINEAR && !rUnqualified.ubwc &&
              !rUnqualified.ubwcEligible && !rUnqualified.requireLinearImport);
    }

    {
        A830TexturePlanInput in{};
        in.mtlFormat = 80u; in.width = 1206u; in.height = 2622u;
        in.usage = kMtlUsageShaderRead | kMtlUsageRenderTarget;
        in.framebufferOnly = false; in.hasIOSurface = true; in.surfaceBytesPerRow = 4864u;
        in.deviceUbwc5Capable = true;
        const auto r = a830PlanTextureBacking(in);
        CHECK(r.tileMode == A830_TILE_LINEAR && !r.ubwc && !r.ubwcEligible);
    }

    {
        A830TexturePlanInput in{};
        in.mtlFormat = 80u; in.width = 1206u; in.height = 2622u;
        in.usage = kMtlUsageShaderRead; in.framebufferOnly = false;
        in.hasIOSurface = true; in.surfaceBytesPerRow = 4864u;
        in.kernelLayoutModifier = A830_MOD_UBWC5 | A830_MOD_CAP_UBWC5;
        in.deviceUbwc5Capable = true;
        const auto r = a830PlanTextureBacking(in);
        CHECK(r.tileMode == A830_TILE_6_3 && r.ubwc && !r.requireLinearImport);

        A830TexturePlanInput unk = in; unk.usage = 0u;
        const auto rUnk = a830PlanTextureBacking(unk);
        CHECK(rUnk.tileMode == A830_TILE_LINEAR && !rUnk.ubwc && rUnk.requireLinearImport);

        A830TexturePlanInput sw = in; sw.usage = kMtlUsageShaderRead | kMtlUsageShaderWrite;
        const auto rSw = a830PlanTextureBacking(sw);
        CHECK(rSw.tileMode == A830_TILE_LINEAR && !rSw.ubwc && rSw.requireLinearImport);

        A830TexturePlanInput sub = in;
        sub.physWidth = 1206u; sub.physHeight = 2622u; sub.width = 480u; sub.height = 512u;
        const auto rSub = a830PlanTextureBacking(sub);
        CHECK(rSub.tileMode == A830_TILE_LINEAR && !rSub.ubwc && rSub.requireLinearImport);
    }

    {
        A830TexturePlanInput in{};
        in.mtlFormat = 80u; in.width = 2622u; in.height = 1206u;
        in.rotation = 3u; in.framebufferOnly = true;
        in.hasIOSurface = true; in.surfaceBytesPerRow = 4864u;
        const auto r = a830PlanTextureBacking(in);
        CHECK(r.adapter == A830PlannedAdapter::GpuRotate && r.plannedBpr == 10496u);
    }

    {
        A830TexturePlanInput in{};
        in.mtlFormat = 80u; in.width = 1206u; in.height = 2622u;
        in.usage = kMtlUsageShaderRead; in.hasIOSurface = true; in.surfaceBytesPerRow = 4832u;
        const auto r = a830PlanTextureBacking(in);
        CHECK(r.adapter == A830PlannedAdapter::CpuLinearStride && r.reqRowAlign == 64u && r.plannedBpr == 4864u);

        A830TexturePlanInput sw{};
        sw.mtlFormat = 115u; sw.width = 24u; sw.height = 24u;
        sw.usage = kMtlUsageShaderWrite; sw.hasIOSurface = true; sw.surfaceBytesPerRow = 192u;
        const auto rs = a830PlanTextureBacking(sw);
        CHECK(rs.adapter == A830PlannedAdapter::CpuLinearStride && rs.reqRowAlign == 128u && rs.plannedBpr == 256u);
    }

    {
        A830TexturePlanInput in{};
        in.mtlFormat = 543u; in.width = 100u; in.height = 100u;
        in.hasIOSurface = true; in.planeCount = 2u; in.plane = 0u;
        const auto r = a830PlanTextureBacking(in);
        CHECK(r.adapter == A830PlannedAdapter::CpuRgb2p && r.effectiveNmFormat == A830_CB_FMT_RGBA16_UNORM && r.reqRowAlign == 128u);
    }

    {
        A830TexturePlanInput in{};
        in.mtlFormat = 115u; in.width = 256u; in.height = 256u;
        in.storageMode = kMtlStorageModePrivate; in.usage = kMtlUsageRenderTarget;
        in.deviceUbwc5Capable = false;
        const auto rNoCap = a830PlanTextureBacking(in);
        CHECK(rNoCap.tileMode == A830_TILE_6_3 && !rNoCap.ubwc && !rNoCap.memoryless);

        in.deviceUbwc5Capable = true;
        const auto rUbwc = a830PlanTextureBacking(in);
        CHECK(rUbwc.tileMode == A830_TILE_6_3 && rUbwc.ubwc && !rUbwc.memoryless);

        in.textureType = kMtlTexType2DMultisample; in.sampleCount = 4u;
        const auto rTiled = a830PlanTextureBacking(in);
        CHECK(rTiled.tileMode == A830_TILE_6_3 && !rTiled.ubwc && !rTiled.memoryless);

        in.textureType = kMtlTexType2D; in.sampleCount = 1u; in.mtlFormat = 260u;
        const auto rDs = a830PlanTextureBacking(in);
        CHECK(rDs.tileMode == A830_TILE_6_3 && !rDs.ubwc && !rDs.memoryless);

        in.storageMode = kMtlStorageModeMemoryless;
        const auto rMem = a830PlanTextureBacking(in);
        CHECK(rMem.memoryless && rMem.tileMode == A830_TILE_LINEAR && !rMem.ubwc);

        A830TexturePlanInput privUbwc{};
        privUbwc.mtlFormat = 80u; privUbwc.width = 128u; privUbwc.height = 128u;
        privUbwc.storageMode = kMtlStorageModePrivate;
        privUbwc.usage = kMtlUsageRenderTarget | kMtlUsageShaderRead;
        privUbwc.deviceUbwc5Capable = false;
        CHECK(!a830PlanTextureBacking(privUbwc).ubwc);
        privUbwc.deviceUbwc5Capable = true;
        CHECK(a830PlanTextureBacking(privUbwc).ubwc &&
              a830PlanTextureBacking(privUbwc).tileMode == A830_TILE_6_3);

        const uint32_t dsFormats[] = {250u, 252u, 253u, 260u};
        for (uint32_t fmtId : dsFormats) {
            for (uint32_t storage : {kMtlStorageModeShared, kMtlStorageModePrivate}) {
                A830TexturePlanInput d{};
                d.mtlFormat = fmtId; d.width = 16u; d.height = 16u;
                d.storageMode = storage; d.deviceUbwc5Capable = false;
                d.usage = kMtlUsageRenderTarget;
                const auto rRt = a830PlanTextureBacking(d);
                CHECK(rRt.tileMode == A830_TILE_6_3 && !rRt.ubwc && !rRt.memoryless);
                d.usage = 0u;
                const auto rUnknown = a830PlanTextureBacking(d);
                CHECK(rUnknown.tileMode == A830_TILE_6_3 && !rUnknown.ubwc);
                d.usage = kMtlUsageShaderRead | kMtlUsageRenderTarget;
                const auto rRtRead = a830PlanTextureBacking(d);
                CHECK(rRtRead.tileMode == A830_TILE_6_3 && !rRtRead.ubwc);
                d.usage = kMtlUsageShaderRead;
                const auto rReadOnly = a830PlanTextureBacking(d);
                CHECK(rReadOnly.tileMode == A830_TILE_LINEAR);
            }
        }
    }

    {
        A830TexturePlanInput in{};
        in.mtlFormat = 500u; in.width = 844u; in.height = 1835u;
        in.usage = kMtlUsageShaderRead; in.hasIOSurface = true;
        in.planeCount = 2u; in.plane = 0u; in.fourcc = 0x34323076u;
        in.surfaceBytesPerRow = 848u; in.plane1BytesPerRow = 848u;
        in.plane1Offset = 848ULL * 1835ULL;
        const auto r = a830PlanTextureBacking(in);
        CHECK(r.isCombinedYuv && r.adapter == A830PlannedAdapter::GpuYuvToRgb);
        CHECK(r.effectiveNmFormat == A830_CB_FMT_BGRA8_UNORM && r.outBpp == 4u);
        CHECK(r.plannedBpr == 3392u && (r.plannedBpr & 63u) == 0u);

        uint32_t td[16]{};
        A830TextureDescParams rgbTp{};
        rgbTp.gpu_va = 0x120000000ULL; rgbTp.width = in.width; rgbTp.height = in.height;
        rgbTp.depth_or_layers = 1u; rgbTp.stride_bytes = r.plannedBpr;
        rgbTp.mip_levels = 1u; rgbTp.sample_count = 1u;
        rgbTp.pixel_format = r.effectiveNmFormat;
        rgbTp.layout = A830_LAYOUT_LINEAR; rgbTp.tex_type = A830_DESC_TEX_2D;
        CHECK(a830_pack_texture_descriptor(&rgbTp, td) == A830_EMIT_OK);

        A830TexturePlanInput fIn = in;
        fIn.width = 1920u; fIn.height = 1080u; fIn.fourcc = 0x34323066u;
        fIn.surfaceBytesPerRow = 1920u; fIn.plane1BytesPerRow = 1920u; fIn.plane1Offset = 2076672ULL;
        const auto fR = a830PlanTextureBacking(fIn);
        CHECK(fR.isCombinedYuv && fR.adapter == A830PlannedAdapter::GpuYuvToRgb);
        CHECK(fR.effectiveNmFormat == A830_CB_FMT_BGRA8_UNORM && fR.plannedBpr == 7680u);

        A830TexturePlanInput p10In = fIn;
        p10In.mtlFormat = 505u; p10In.fourcc = 0x78663230u;
        const auto p10R = a830PlanTextureBacking(p10In);
        CHECK(p10R.isCombinedYuv && p10R.adapter == A830PlannedAdapter::GpuYuvToRgb);
        CHECK(p10R.effectiveNmFormat == A830_CB_FMT_RGBA16_UNORM && p10R.outBpp == 8u && (p10R.plannedBpr & 127u) == 0u);

        float c3[4]{}, c4[4]{};
        a830ComputeYuvColorMatrix(6u, false, false, c3, c4);
        const float yWhite = ((235.0f / 255.0f) - c3[1]) * c3[0];
        const float yBlack = ((16.0f  / 255.0f) - c3[1]) * c3[0];
        CHECK(yWhite > 0.999f && yWhite < 1.001f);
        CHECK(yBlack > -0.001f && yBlack < 0.001f);
        a830ComputeYuvColorMatrix(1u, true, false, c3, c4);
        CHECK(c3[0] == 1.0f && c3[1] == 0.0f && c4[0] > 1.57f && c4[0] < 1.58f);
    }

    // 10. Indirect Compute Dispatch PM4 packet verification (CP_EXEC_CS_INDIRECT = 0x41)
    {
        uint32_t ib[64]{};
        Pm4Writer w(ib, 64u);
        CHECK(a830::gen8::emitA830ComputeDispatchIndirect(w, 0x200040000ULL, 8u, 8u, 1u));
        bool foundExecInd = false, foundWaitForMe = false;
        for (uint32_t i = 0u; i < w.dwordsWritten(); ++i) {
            if ((ib[i] >> 28) == 7u) {
                const uint32_t op = (ib[i] >> 16) & 0x7Fu;
                if (op == kCpWaitForMe) foundWaitForMe = true;
                if (op == kCpExecCsIndirect) {
                    foundExecInd = true;
                    CHECK(i + 4u < w.dwordsWritten());
                    CHECK(ib[i + 2u] == 0x00040000u && ib[i + 3u] == 0x00000002u);
                    const uint32_t expectLocal = ((7u & 0x3FFu) << 2) | ((7u & 0x3FFu) << 12) | ((0u & 0x3FFu) << 22);
                    CHECK(ib[i + 4u] == expectLocal);
                }
            }
        }
        CHECK(foundWaitForMe && foundExecInd);
    }

    // 11. Mixed non-indexed (vertexStart=42) -> indexed FIRST_INDX=0 + Graphics Indirect + VFD stepRate
    {
        TestPipeQuartet pb = makeDummyQuartet(0x190000000ULL, 0x190001000ULL);
        pb.pl.vfd_vertex_regid = 0xFCu;
        pb.tpl.vfd_vertex_regid = 0xFCu;

        a830_bo_t cbo{1ULL, 0x180000000ULL, 256u * 256u * 4u, nullptr, 0u, 0u, 0ULL};
        a830_bo_t idxBo{2ULL, 0x1A0010000ULL, 1024ULL, nullptr, 0u, 0u, 0ULL};
        a830_render_pass_desc_t rp{};
        rp.color_count = 1u; rp.render_width = 256u; rp.render_height = 256u;
        rp.sample_count = 1u; rp.use_gmem = 0u;
        rp.color[0].surface = {&cbo, 0ULL, 256u, 256u, 1u, 1024u, A830_FMT_BGRA8_UNORM, 1u, 1u, 1u, 0u, 0u, 0u, 0u, 0u, 0ULL};
        rp.color[0].load_action = A830_LOAD_CLEAR; rp.color[0].store_action = A830_STORE_STORE;
        a830_gmem_plan_t gplan{}; gplan.valid = 1u; gplan.use_gmem = 0u;

        std::vector<uint32_t> buf(65536u, 0u);
        a830_bo_t sbo{3ULL, 0x1B0000000ULL, buf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
        a830_pm4_stream_t st{};
        CHECK(a830_pm4_init(&st, buf.data(), static_cast<uint32_t>(buf.size()), &sbo, sbo.iova) == A830_OK);
        CHECK(a830_pm4_emit_render_pass_begin_planned(&st, &rp, &gplan) == A830_OK);

        a830_vfd_state_t vfd{};
        vfd.binding_count = 1u; vfd.attr_count = 1u;
        vfd.vb_va[0] = 0x1A0000000ULL; vfd.vb_size[0] = 4096u; vfd.vb_stride[0] = 16u;
        vfd.fetch_instr[0] = (0u) | (1u << 17u) | ((static_cast<uint32_t>(A830_FMT6_32_32_32_32_FLOAT) & 0xFFu) << 20u) | (1u << 30u) | (1u << 31u);
        vfd.fetch_step_rate[0] = 4u;
        vfd.dest_cntl[0] = (4u << 4u) | 0x3u;

        a830_draw_dyn_state_t dyn{};
        dyn.vfd = &vfd; dyn.rp_sample_count = 1u;
        dyn.use_dirty_mask = 1u; dyn.dirty_mask = A830_DRAW_DIRTY_ALL;

        a830_draw_fast_t d1 = makeDummyDraw(pb, 256u, 256u);
        d1.vertex_start = 42u;
        CHECK(a830_pm4_emit_draw_direct(&st, &d1, &pb.tpl, &dyn) == A830_OK);

        a830_draw_fast_t d2 = makeDummyDraw(pb, 256u, 256u);
        d2.primitive_type = A830_PRIM_TRIANGLE_STRIP;
        d2.indexed = 1u; d2.index_type = 0u; d2.index_bo = &idxBo; d2.vertex_count = 18u;
        d2.prim_restart_explicit = 1u; d2.prim_restart_enable = 0u;
        dyn.dirty_mask = A830_DRAW_DIRTY_PRIM_RESTART;
        CHECK(a830_pm4_emit_draw_direct(&st, &d2, &pb.tpl, &dyn) == A830_OK);

        a830_draw_fast_t d3 = d2;
        d3.prim_restart_enable = 1u; d3.prim_restart_has_custom = 1u; d3.prim_restart_custom_index = 0xBEEFu;
        CHECK(a830_pm4_emit_draw_direct(&st, &d3, &pb.tpl, &dyn) == A830_OK);

        a830_draw_fast_t d4 = makeDummyDraw(pb, 256u, 256u);
        d4.is_indirect = 1u; d4.indirect_iova = 0x1A0020000ULL; d4.indirect_draw_count = 1u; d4.indirect_stride = 16u;
        dyn.dirty_mask = 0u;
        CHECK(a830_pm4_emit_draw_direct(&st, &d4, &pb.tpl, &dyn) == A830_OK);

        a830_draw_fast_t d5 = d4;
        d5.indexed = 1u; d5.index_type = 0u; d5.index_bo = &idxBo;
        d5.indirect_iova = 0x1A0020100ULL; d5.indirect_stride = 20u;
        CHECK(a830_pm4_emit_draw_direct(&st, &d5, &pb.tpl, &dyn) == A830_OK);
        CHECK(a830_pm4_emit_render_pass_end_planned(&st, &rp, &gplan) == A830_OK);

        bool foundIndexedFirstZero = false, foundStepRate4 = false, foundVfdCompmask3 = false;
        bool foundCustomRestartBeef = false, foundPrDisabledOnStrip = false;
        bool foundDrawInd = false, foundDrawIdxInd = false;
        uint32_t lastPcCntl = 0xFFFFFFFFu, idxDrawsSeen = 0u;
        for (uint32_t i = 0u; i < st.word_count; ) {
            const uint32_t hdr = buf[i], type = hdr >> 28u;
            if (type == 4u) {
                const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                if (reg == A830_REG_A6XX_VFD_FETCH_INSTR_INSTR(0) && cnt >= 2u && buf[i + 2u] == 4u) foundStepRate4 = true;
                else if (reg == A830_REG_A6XX_VFD_DEST_CNTL_INSTR(0) && cnt >= 1u && buf[i + 1u] == ((4u << 4u) | 0x3u)) foundVfdCompmask3 = true;
                else if (reg == A830_REG_PC_CNTL && cnt >= 1u) lastPcCntl = buf[i + 1u];
                else if (reg == A830_REG_PC_RESTART_INDEX && cnt >= 1u && buf[i + 1u] == 0xBEEFu) foundCustomRestartBeef = true;
                i += 1u + cnt;
            } else if (type == 7u) {
                const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_DRAW_INDX_OFFSET && cnt == 7u) {
                    CHECK(buf[i + 4u] == 0u);
                    foundIndexedFirstZero = true;
                    if (idxDrawsSeen == 0u && lastPcCntl == 0u) foundPrDisabledOnStrip = true;
                    ++idxDrawsSeen;
                } else if (op == A830_CP_DRAW_INDIRECT || op == A830_CP_DRAW_INDIRECT_MULTI) {
                    foundDrawInd = true;
                } else if (op == A830_CP_DRAW_INDX_INDIRECT) {
                    foundDrawIdxInd = true;
                }
                i += 1u + cnt;
            } else ++i;
        }
        CHECK(foundIndexedFirstZero && foundStepRate4 && foundVfdCompmask3);
        CHECK(foundPrDisabledOnStrip && foundCustomRestartBeef && foundDrawInd && foundDrawIdxInd);
    }

    std::printf("  [PASS] test_format_table_and_backing_planner (constexpr A830FormatDesc + YUV64B + Indirect + FIRST_INDX=0 + VFD stepRate/compmask + PrimRestart)\n");
}

static void test_p1_p2_sysmem_wfi_ubwc_b2t_and_lrz_state_machine() {
    // 1. SYSMEM UBWC5 A2D Clear emits CCU_CLEAN_COLOR + CCU_INVALIDATE_COLOR + CP_WAIT_FOR_IDLE
    {
        A830Ubwc4Layout uLay{};
        CHECK(a830_compute_ubwc4_layout(480u, 512u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &uLay) == A830_EMIT_OK);
        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        A830RenderPassBeginPayload rp{};
        rp.color_count = 1u; rp.render_width = 480u; rp.render_height = 512u;
        rp.sample_count = 1u; rp.render_mode = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va = 0x1A0000000ULL; rp.colors[0].size_bytes = uLay.total_bo_bytes;
        rp.colors[0].width = 480u; rp.colors[0].height = 512u; rp.colors[0].stride_bytes = uLay.pixel_pitch;
        rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; rp.colors[0].layout = A830_LAYOUT_UBWC_4;
        rp.colors[0].load_action = A830_LOAD_CLEAR; rp.colors[0].store_action = A830_STORE_STORE;
        A830RpPassMeta meta{}; meta.pass_draws = 1u; meta.drawn_color_mask = 1u;
        A830RpPlanResult plan{};
        CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &meta, 65536u, &plan) == A830_EMIT_OK);
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &plan, &meta, 0x1A0100000ULL, 16u, 65536u) == A830_EMIT_OK);

        const auto w = ib1.flattenWords();
        bool sawA2dClear = false, sawCleanAfterClear = false, sawInvAfterClear = false, sawWfiBeforeIb2 = false;
        for (uint32_t i = 0u; i < w.size(); ) {
            const uint32_t hdr = w[i], type = hdr >> 28u;
            if (type == 4u) { i += 1u + (hdr & 0x7Fu); }
            else if (type == 7u) {
                const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_BLIT) sawA2dClear = true;
                else if (sawA2dClear && op == A830_CP_EVENT_WRITE7 && cnt >= 1u) {
                    const uint32_t ev = w[i + 1u] & 0xFFu;
                    if (ev == A830_EV_CCU_CLEAN_COLOR) sawCleanAfterClear = true;
                    if (ev == A830_EV_CCU_INVALIDATE_COLOR && sawCleanAfterClear) sawInvAfterClear = true;
                } else if (sawInvAfterClear && op == A830_CP_WAIT_FOR_IDLE) {
                    sawWfiBeforeIb2 = true; break;
                } else if (op == A830_CP_INDIRECT_BUFFER) break;
                i += 1u + cnt;
            } else ++i;
        }
        CHECK(sawA2dClear && sawCleanAfterClear && sawInvAfterClear && sawWfiBeforeIb2);
    }

    // 2. Unaligned B2T into UBWC5 emits per-row WFI synchronization (4 rows -> 4 blits + >=4 WFIs)
    {
        A830Ubwc4Layout uLay{};
        CHECK(a830_compute_ubwc4_layout(128u, 128u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &uLay) == A830_EMIT_OK);
        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        A830BufferTextureCopyPayload cp{};
        cp.buf_va = 0x1A1000004ULL; cp.tex_va = 0x1A2000000ULL; cp.tex_size_bytes = uLay.total_bo_bytes;
        cp.buf_bytes_per_row = 36u; cp.tex_bytes_per_row = uLay.pixel_pitch;
        cp.tex_width = 128u; cp.tex_height = 128u; cp.copy_width = 9u; cp.copy_height = 4u;
        cp.pixel_format = A830_CB_FMT_BGRA8_UNORM; cp.tex_layout = A830_LAYOUT_UBWC_4;
        CHECK(a830_blit_emit_buf_tex(&ops, 1u, &cp) == A830_EMIT_OK);

        const auto w = ib1.flattenWords();
        uint32_t blits = 0u, wfis = 0u;
        for (uint32_t i = 0u; i < w.size(); ) {
            const uint32_t hdr = w[i], type = hdr >> 28u;
            if (type == 4u) { i += 1u + (hdr & 0x7Fu); }
            else if (type == 7u) {
                const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_BLIT) ++blits;
                else if (op == A830_CP_WAIT_FOR_IDLE) ++wfis;
                i += 1u + cnt;
            } else ++i;
        }
        CHECK(blits == 4u && wfis >= 4u);
    }

    // 3. HW LRZ state machine (DIR[7:6]=1, CNTL2=FC_ENABLE(2), EQUAL temp disable, LESS re-enable)
    {
        a830_lrz_layout_t lrzLay{};
        CHECK(a830_compute_lrz_layout(256u, 256u, 1u, &lrzLay));
        A830Tiled63Layout dLay{};
        CHECK(a830_compute_tiled63_layout(256u, 256u, A830_CB_FMT_DEPTH32_FLOAT, 1u, 1u, &dLay) == A830_EMIT_OK);
        a830_bo_t cbo{1ULL, 0x1A3000000ULL, 256ULL * 256ULL * 4ULL, nullptr, 0u, 0u, 0ULL};
        a830_bo_t dbo{2ULL, 0x1A4000000ULL, dLay.total_bo_bytes, nullptr, 0u, 0u, 0ULL};
        a830_render_pass_desc_t rp{};
        rp.color_count = 1u; rp.render_width = 256u; rp.render_height = 256u;
        rp.sample_count = 1u; rp.use_gmem = 0u; rp.lrz_va = 0x1A5000000ULL; rp.clear_depth = 1.0;
        rp.color[0].surface = {&cbo, 0ULL, 256u, 256u, 1u, 1024u, A830_FMT_BGRA8_UNORM, 1u, 1u, 1u, 0u, 0u, 0u, 0u, 0u, 0ULL};
        rp.color[0].load_action = A830_LOAD_CLEAR; rp.color[0].store_action = A830_STORE_STORE;
        rp.depth_surface = {&dbo, 0ULL, 256u, 256u, 1u, dLay.pixel_pitch, A830_FMT_DEPTH32_FLOAT, 1u, 1u, 1u, 1u, 0u, 0u, 0u, 0u, 0ULL};
        rp.depth_load_action = A830_LOAD_CLEAR; rp.depth_store_action = A830_STORE_STORE;
        a830_gmem_plan_t gplan{}; gplan.valid = 1u; gplan.use_gmem = 0u;

        std::vector<uint32_t> buf(65536u, 0u);
        a830_bo_t sbo{3ULL, 0x1A6000000ULL, buf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
        a830_pm4_stream_t st{};
        CHECK(a830_pm4_init(&st, buf.data(), static_cast<uint32_t>(buf.size()), &sbo, sbo.iova) == A830_OK);
        CHECK(a830_pm4_emit_render_pass_begin_planned(&st, &rp, &gplan) == A830_OK);

        const auto pipe = makeDummyQuartet();
        a830_draw_fast_t d = makeDummyDraw(pipe, 256u, 256u);
        d.depth_stencil.depth_test_enable = 1u; d.depth_stencil.depth_write_enable = 1u;
        d.depth_stencil.depth_compare_func = A830_COMPARE_LESS;
        a830_draw_dyn_state_t dyn{}; dyn.rp_sample_count = 1u;
        CHECK(a830_pm4_emit_draw_direct(&st, &d, &pipe.tpl, &dyn) == A830_OK);
        d.depth_stencil.depth_write_enable = 0u; d.depth_stencil.depth_compare_func = A830_COMPARE_EQUAL;
        CHECK(a830_pm4_emit_draw_direct(&st, &d, &pipe.tpl, &dyn) == A830_OK);
        d.depth_stencil.depth_write_enable = 1u; d.depth_stencil.depth_compare_func = A830_COMPARE_LESS;
        CHECK(a830_pm4_emit_draw_direct(&st, &d, &pipe.tpl, &dyn) == A830_OK);
        CHECK(a830_pm4_emit_render_pass_end_planned(&st, &rp, &gplan) == A830_OK);

        std::vector<uint32_t> drawLrzCntl, drawLrzCntl2;
        uint32_t curCntl = 0u, curCntl2 = 0u;
        bool sawWrongDirBit = false;
        for (uint32_t i = 0u; i < st.word_count; ) {
            const uint32_t hdr = buf[i], type = hdr >> 28u;
            if (type == 4u) {
                const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                for (uint32_t k = 0u; k < cnt; ++k) {
                    if (reg + k == A830_REG_GRAS_LRZ_CNTL) curCntl = buf[i + 1u + k];
                    if (reg + k == A830_REG_A7XX_GRAS_LRZ_CNTL2) {
                        curCntl2 = buf[i + 1u + k];
                        if ((curCntl2 & 1u) != 0u) sawWrongDirBit = true;
                    }
                }
                i += 1u + cnt;
            } else if (type == 7u) {
                const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_DRAW_INDX_OFFSET) {
                    drawLrzCntl.push_back(curCntl);
                    drawLrzCntl2.push_back(curCntl2);
                }
                i += 1u + cnt;
            } else ++i;
        }
        CHECK(!sawWrongDirBit && drawLrzCntl.size() == 3u);
        CHECK((drawLrzCntl[0] & 1u) == 1u && ((drawLrzCntl[0] >> 6u) & 0x3u) == 1u && drawLrzCntl2[0] == (1u << 1u));
        CHECK(drawLrzCntl[1] == 0u && drawLrzCntl2[1] == 0u);
        CHECK((drawLrzCntl[2] & 1u) == 1u && ((drawLrzCntl[2] >> 6u) & 0x3u) == 1u && drawLrzCntl2[2] == (1u << 1u));
    }

    std::printf("  [PASS] test_p1_p2_sysmem_wfi_ubwc_b2t_and_lrz_state_machine (SYSMEM WFI + UBWC5 b2t row-sync + LRZ DIR/EQUAL)\n");
}

static void test_ubwc5_single_source_per_sid_mask_and_gmem_edge_resolve() {
    struct DimCase { uint32_t w; uint32_t h; };
    const DimCase dims[] = {
        { 64u, 64u }, { 100u, 77u }, { 130u, 70u }, { 390u, 844u },
        { 1152u, 2512u }, { 1156u, 2510u }, { 1206u, 2622u },
        { 1920u, 1080u }, { 4096u, 4096u },
    };
    struct FmtCase { uint32_t cpp; bool hasKernelEnum; a830::pm4::Ubwc5Format kfmt; uint32_t nmfmt; };
    const FmtCase fmts[] = {
        { 4u,  true,  a830::pm4::Ubwc5Format::Bgra8Unorm,  A830_CB_FMT_BGRA8_UNORM },
        { 4u,  true,  a830::pm4::Ubwc5Format::Rgba10A2,    A830_CB_FMT_RGB10A2_UNORM },
        { 8u,  true,  a830::pm4::Ubwc5Format::Rgba16Float, A830_CB_FMT_RGBA16_FLOAT },
        { 16u, false, a830::pm4::Ubwc5Format::Bgra8Unorm,  A830_CB_FMT_RGBA32_FLOAT },
    };
    for (const auto &d : dims) {
        for (const auto &f : fmts) {
            a830_surface_layout core{};
            CHECK(a830_compute_ubwc5_layout(d.w, d.h, f.cpp, &core));
            CHECK(core.valid && core.tile_mode == A830_TILE_6_3 && core.ubwc);
            if (f.hasKernelEnum) {
                const auto klay = a830::pm4::computeA830Ubwc5Layout(d.w, d.h, f.kfmt);
                CHECK(klay.valid && klay.tile_mode == A830_TILE_6_3 && klay.ubwc);
                CHECK(klay.ubwc_offset == core.ubwc_offset && klay.ubwc_pitch == core.ubwc_pitch &&
                      klay.ubwc_layer_size == core.ubwc_layer_size && klay.pixel_offset == core.pixel_offset &&
                      klay.pitch == core.pitch && klay.layer_size == core.layer_size &&
                      klay.total_size == core.total_size);
            }
            A830Ubwc4Layout nmlay{};
            CHECK(a830_compute_ubwc4_layout(d.w, d.h, f.nmfmt, 1u, 1u, 1u, &nmlay) == A830_EMIT_OK);
            CHECK(nmlay.flag_pitch == core.ubwc_pitch && nmlay.flag_layer_size == core.ubwc_layer_size &&
                  nmlay.pixel_offset == core.pixel_offset && nmlay.pixel_pitch == core.pitch &&
                  nmlay.pixel_height_aligned == core.height_aligned && nmlay.pixel_layer_size == core.layer_size &&
                  nmlay.total_bo_bytes == core.total_size);
        }
    }
    a830_surface_layout bad{};
    CHECK(!a830_compute_ubwc5_layout(0u, 64u, 4u, &bad) && !bad.valid);
    CHECK(!a830_compute_ubwc5_layout(64u, 0u, 4u, &bad) && !bad.valid);
    CHECK(!a830_compute_ubwc5_layout(16385u, 64u, 4u, &bad) && !bad.valid);
    CHECK(!a830_compute_ubwc5_layout(64u, 64u, 2u, &bad) && !bad.valid);
    CHECK(!a830_compute_ubwc5_layout(64u, 64u, 12u, &bad) && !bad.valid);

    {
        std::vector<uint8_t> ringBuf(sizeof(A830SubmitRing), 0u);
        auto *ring = reinterpret_cast<A830SubmitRing *>(ringBuf.data());
        a830_ring_init(ring);
        A830SubmitSlot inSlot{};
        inSlot.ib1_iova = 0x20000000ULL; inSlot.ib1_dwords = 32u;
        inSlot.flags = A830_SUBMIT_NOTIFY_IRQ; inSlot.fence_seq = 77ULL; inSlot.target_surface_id = 31ULL;
        A830SlotSurfaces inSurfs{};
        inSurfs.write_count = 3u;
        inSurfs.write_sids[0] = 31u; inSurfs.write_sids[1] = 32u; inSurfs.write_sids[2] = 35u;
        inSurfs.write_ubwc5_mask = (1u << 0u) | (1u << 2u);
        inSurfs.write_linear_mask = (1u << 1u);
        inSurfs.wait_count = 1u; inSurfs.wait_sids[0] = 19u;
        CHECK(a830_ring_push_ex(ring, &inSlot, &inSurfs));
        A830SubmitSlot outSlot{}; A830SlotSurfaces outSurfs{};
        CHECK(a830_ring_pop_ex(ring, &outSlot, &outSurfs));
        CHECK(outSurfs.write_count == 3u && outSurfs.write_sids[0] == 31u &&
              outSurfs.write_sids[1] == 32u && outSurfs.write_sids[2] == 35u &&
              outSurfs.write_ubwc5_mask == ((1u << 0u) | (1u << 2u)) &&
              outSurfs.write_linear_mask == (1u << 1u) &&
              outSurfs.wait_count == 1u && outSurfs.wait_sids[0] == 19u);
    }

    // 3. Unaligned-edge UBWC5 GMEM STORE (130x70 & 1156x2510) + MSAA 4x->1x UBWC5 resolve + linear fallback
    auto runGmemCase = [](uint32_t w, uint32_t h, bool ubwc, bool msaaResolve) {
        A830Ubwc4Layout uLay{};
        if (ubwc) CHECK(a830_compute_ubwc4_layout(w, h, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &uLay) == A830_EMIT_OK);
        const uint32_t linPitch = ((w * 4u) + 63u) & ~63u;
        A830RenderPassBeginPayload rp{};
        rp.color_count = 1u; rp.render_width = w; rp.render_height = h;
        rp.sample_count = msaaResolve ? 4u : 1u; rp.render_mode = A830_RENDER_MODE_GMEM;
        A830RenderPassAttachmentDesc resolveAtt{};
        uint32_t resolveCnt = 0u;
        if (msaaResolve) {
            rp.colors[0].width = w; rp.colors[0].height = h; rp.colors[0].stride_bytes = linPitch;
            rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; rp.colors[0].layout = A830_LAYOUT_LINEAR;
            rp.colors[0].load_action = A830_LOAD_CLEAR; rp.colors[0].store_action = A830_STORE_MULTISAMPLE_RESOLVE;
            rp.colors[0].sample_count = 4u;
            rp.colors[0].flags = A830_ATT_FLAG_HAS_RESOLVE_TARGET | A830_ATT_FLAG_MEMORYLESS;
            resolveAtt.va = 0x1B0000000ULL;
            resolveAtt.size_bytes = ubwc ? uLay.total_bo_bytes : static_cast<uint64_t>(linPitch) * h;
            resolveAtt.width = w; resolveAtt.height = h;
            resolveAtt.stride_bytes = ubwc ? uLay.pixel_pitch : linPitch;
            resolveAtt.pixel_format = A830_CB_FMT_BGRA8_UNORM;
            resolveAtt.layout = ubwc ? A830_LAYOUT_UBWC_4 : A830_LAYOUT_LINEAR;
            resolveAtt.sample_count = 1u;
            resolveCnt = 1u;
        } else {
            rp.colors[0].va = 0x1B0000000ULL;
            rp.colors[0].size_bytes = ubwc ? uLay.total_bo_bytes : static_cast<uint64_t>(linPitch) * h;
            rp.colors[0].width = w; rp.colors[0].height = h;
            rp.colors[0].stride_bytes = ubwc ? uLay.pixel_pitch : linPitch;
            rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
            rp.colors[0].layout = ubwc ? A830_LAYOUT_UBWC_4 : A830_LAYOUT_LINEAR;
            rp.colors[0].load_action = A830_LOAD_CLEAR; rp.colors[0].store_action = A830_STORE_STORE;
            rp.colors[0].sample_count = 1u;
        }
        A830RpPassMeta meta{}; meta.pass_draws = 2u; meta.drawn_color_mask = 1u;
        A830RpPlanResult plan{};
        if (ubwc) {
            CHECK(a830_rp_build_and_plan(&rp, resolveCnt ? &resolveAtt : nullptr, resolveCnt,
                                         nullptr, &meta, 65536u, &plan) == A830_EMIT_OK);
            MockDirectIb1 ib1; ib1.reset();
            A830DirectIb1Ops ops = ib1.ops();
            CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &plan, &meta, 0x1B0100000ULL, 16u, 65536u) == A830_EMIT_OK);
            const auto words = ib1.flattenWords();
            uint32_t cpBlitCnt = 0u, rbResolveStoreCnt = 0u;
            for (uint32_t i = 0u; i < words.size(); ) {
                const uint32_t hdr = words[i], type = hdr >> 28u;
                if (type == 4u) {
                    const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                    for (uint32_t k = 0u; k < cnt; ++k) {
                        if (reg + k == A830_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO) rbResolveStoreCnt++;
                    }
                    i += 1u + cnt;
                } else if (type == 7u) {
                    const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                    if (op == A830_CP_BLIT) cpBlitCnt++;
                    i += 1u + cnt;
                } else ++i;
            }
            CHECK(cpBlitCnt == 0u && rbResolveStoreCnt >= 1u);
        } else {
            // Unaligned linear GMEM store fallback emits CP_BLIT + CCU_CLEAN_COLOR + CCU_INVALIDATE_COLOR.
            a830_bo_t cbo{1ULL, 0x1B0000000ULL, static_cast<uint64_t>(linPitch) * h, nullptr, 0u, 0u, 0ULL};
            a830_render_pass_desc_t rpd{};
            rpd.color_count = 1u; rpd.render_width = w; rpd.render_height = h;
            rpd.sample_count = 1u; rpd.use_gmem = 1u;
            rpd.color[0].surface = {&cbo, 0ULL, w, h, 1u, linPitch, A830_FMT_BGRA8_UNORM, 1u, 1u, 1u, 0u, 0u, 0u, 0u, 0u, 0ULL};
            rpd.color[0].load_action = A830_LOAD_CLEAR; rpd.color[0].store_action = A830_STORE_STORE;
            std::vector<uint32_t> buf(65536u, 0u);
            a830_bo_t sbo{2ULL, 0x1B0200000ULL, buf.size() * 4ULL, nullptr, 0u, 0u, 0ULL};
            a830_pm4_stream_t st{};
            CHECK(a830_pm4_init(&st, buf.data(), static_cast<uint32_t>(buf.size()), &sbo, sbo.iova) == A830_OK);
            a830_gmem_plan_t gp{};
            CHECK(a830_pm4_plan_gmem_pass(&rpd, &gp) == A830_OK);
            CHECK(a830_pm4_emit_gmem_pass_begin(&st, &rpd, &gp) == A830_OK);
            CHECK(a830_pm4_emit_gmem_tile_begin_fast(&st, &rpd, &gp, 0u, 0u) == A830_OK);
            CHECK(a830_pm4_emit_gmem_tile_end_fast(&st, &rpd, &gp, 0u, 0u) == A830_OK);
            CHECK(a830_pm4_emit_gmem_pass_end(&st, &rpd, &gp) == A830_OK);
            uint32_t cpBlitCnt = 0u, ccuCleanAfter = 0u, ccuInvAfter = 0u;
            for (uint32_t i = 0u; i < st.word_count; ) {
                const uint32_t hdr = buf[i], type = hdr >> 28u;
                if (type == 4u) { i += 1u + (hdr & 0x7Fu); }
                else if (type == 7u) {
                    const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                    if (op == A830_CP_BLIT) cpBlitCnt++;
                    if (op == A830_CP_EVENT_WRITE7 && cnt >= 1u && cpBlitCnt > 0u) {
                        const uint32_t ev = buf[i + 1u] & 0xFFu;
                        if (ev == A830_EV_CCU_CLEAN_COLOR) ccuCleanAfter++;
                        if (ev == A830_EV_CCU_INVALIDATE_COLOR) ccuInvAfter++;
                    }
                    i += 1u + cnt;
                } else ++i;
            }
            CHECK(cpBlitCnt >= 1u && ccuCleanAfter >= 1u && ccuInvAfter >= 1u);
        }
    };

    runGmemCase(130u, 70u, true, false);
    runGmemCase(1156u, 2510u, true, false);
    runGmemCase(130u, 70u, true, true);
    runGmemCase(130u, 70u, false, false);

    std::printf("  [PASS] test_ubwc5_single_source_per_sid_mask_and_gmem_edge_resolve (single-source layout parity, per-SID mask ring, unaligned UBWC5 pure RB_RESOLVE, linear CP_BLIT CCU inv)\n");
}

static void test_p1_o1_prepass_rb_to_tpl1_barrier() {
    auto runTwoPasses = [](bool withDepth) -> Pm4ScanStats {
        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        A830RenderPassBeginPayload rp{};
        rp.color_count = 1u; rp.has_depth_stencil = withDepth ? 1u : 0u;
        rp.render_width = 64u; rp.render_height = 64u;
        rp.sample_count = 1u; rp.render_mode = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va = 0x1A0000000ULL; rp.colors[0].size_bytes = 65536u;
        rp.colors[0].width = 64u; rp.colors[0].height = 64u;
        rp.colors[0].stride_bytes = 256u; rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
        rp.colors[0].layout = A830_LAYOUT_LINEAR;
        rp.colors[0].load_action = A830_LOAD_CLEAR; rp.colors[0].store_action = A830_STORE_STORE;
        rp.colors[0].sample_count = 1u;
        if (withDepth) {
            rp.depth_stencil.va = 0x1A0200000ULL; rp.depth_stencil.size_bytes = 65536u;
            rp.depth_stencil.width = 64u; rp.depth_stencil.height = 64u;
            rp.depth_stencil.stride_bytes = 256u; rp.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT;
            rp.depth_stencil.layout = A830_LAYOUT_TILED_6_3;
            rp.depth_stencil.load_action = A830_LOAD_CLEAR; rp.depth_stencil.store_action = A830_STORE_STORE;
            rp.depth_stencil.sample_count = 1u;
        }
        A830RpPassMeta m1{}; m1.pass_draws = 1u; m1.drawn_color_mask = 1u;
        A830RpPlanResult p1{};
        CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &m1, 65536u, &p1) == A830_EMIT_OK);
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &p1, &m1, 0x1A0300000ULL, 8u, 65536u) == A830_EMIT_OK);

        const auto wAfterP1 = ib1.flattenWords();
        rp.colors[0].va = 0x1A0100000ULL;
        A830RpPassMeta m2 = m1;
        m2.has_prepass_rb_to_tpl1 = 1u;
        m2.prepass_rb_to_tpl1_depth = withDepth ? 1u : 0u;
        A830RpPlanResult p2{};
        CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &m2, 65536u, &p2) == A830_EMIT_OK);
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &p2, &m2, 0x1A0301000ULL, 8u, 65536u) == A830_EMIT_OK);
        const auto wAll = ib1.flattenWords();
        return scanPm4Stream(wAll.data() + wAfterP1.size(), static_cast<uint32_t>(wAll.size() - wAfterP1.size()));
    };

    const Pm4ScanStats cOnly = runTwoPasses(false);
    const Pm4ScanStats cAndD = runTwoPasses(true);
    CHECK(cOnly.evCcuCleanColor >= 1u && cOnly.evCcuCleanDepth == 0u);
    CHECK(cAndD.evCcuCleanColor >= 1u && cAndD.evCcuCleanDepth >= 1u);
    std::printf("  [PASS] test_p1_o1_prepass_rb_to_tpl1_barrier (1-Pass meta flag color-only vs color+depth)\n");
}

static void test_p1_shared_event_gpu_wait_reg_mem_and_mem_write() {
    const uint64_t kEvIova = 0x1C0001040ULL;
    {
        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        CHECK(a830_pm4_emit_fence_to_stream(&ops, 0u, kEvIova, 7ULL, 0u) == A830_EMIT_OK);
        CHECK(a830_pm4_emit_fence_to_stream(&ops, 1u, kEvIova, 8ULL, 0u) == A830_EMIT_OK);
        const auto w = ib1.flattenWords();
        bool sawWait = false, sawSig = false, sawWmwAfterSig = false;
        uint32_t waitPos = 0u, sigPos = 0u;
        for (uint32_t i = 0u; i < w.size(); ) {
            const uint32_t hdr = w[i], type = hdr >> 28u;
            if (type == 4u) { i += 1u + (hdr & 0x7Fu); }
            else if (type == 7u) {
                const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_WAIT_REG_MEM && cnt == 6u) {
                    CHECK(w[i + 1u] == (5u | (1u << 4u)));
                    const uint64_t addr = static_cast<uint64_t>(w[i + 2u]) | (static_cast<uint64_t>(w[i + 3u]) << 32u);
                    CHECK(addr == kEvIova && w[i + 4u] == 7u && w[i + 5u] == 0xFFFFFFFFu && w[i + 6u] == 20u);
                    sawWait = true; waitPos = i;
                } else if (op == A830_CP_MEM_WRITE && cnt == 4u) {
                    const uint64_t addr = static_cast<uint64_t>(w[i + 1u]) | (static_cast<uint64_t>(w[i + 2u]) << 32u);
                    const uint64_t val = static_cast<uint64_t>(w[i + 3u]) | (static_cast<uint64_t>(w[i + 4u]) << 32u);
                    CHECK(addr == kEvIova && val == 8ULL);
                    sawSig = true; sigPos = i;
                } else if (op == A830_CP_WAIT_MEM_WRITES && sawSig) {
                    sawWmwAfterSig = true;
                }
                i += 1u + cnt;
            } else ++i;
        }
        CHECK(sawWait && sawSig && sawWmwAfterSig && waitPos < sigPos);
    }

    // Edge 1: 64-bit waitFence > 0xFFFFFFFF Fail-Fast
    {
        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        CHECK(a830_pm4_emit_fence_to_stream(&ops, 0u, kEvIova, (1ULL << 32), 0u) == A830_EMIT_ERR_UNSUPPORTED_FEATURE);
    }

    // Edge 2: 64-bit signalFence encodes full lo32 + hi32 + WMW
    {
        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        CHECK(a830_pm4_emit_fence_to_stream(&ops, 1u, kEvIova, 0x0000000512345678ULL, 0u) == A830_EMIT_OK);
        const auto w = ib1.flattenWords();
        bool foundMw64 = false, foundWmwAfter = false;
        for (uint32_t i = 0u; i < w.size(); ) {
            const uint32_t hdr = w[i];
            if ((hdr >> 28u) == 4u) { i += 1u + (hdr & 0x7Fu); }
            else if ((hdr >> 28u) == 7u) {
                const uint32_t len = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_MEM_WRITE && len == 4u) {
                    const uint64_t addr = static_cast<uint64_t>(w[i + 1u]) | (static_cast<uint64_t>(w[i + 2u]) << 32u);
                    if (addr == kEvIova && w[i + 3u] == 0x12345678u && w[i + 4u] == 0x00000005u) foundMw64 = true;
                } else if (op == A830_CP_WAIT_MEM_WRITES && foundMw64) foundWmwAfter = true;
                i += 1u + len;
            } else ++i;
        }
        CHECK(foundMw64 && foundWmwAfter);
    }

    // Edge 3: zero-VA waitFence(0, 0) emits pure sync barrier without CP_WAIT_REG_MEM
    {
        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        CHECK(a830_pm4_emit_fence_to_stream(&ops, 0u, 0ULL, 0ULL, 0u) == A830_EMIT_OK);
        const auto w = ib1.flattenWords();
        uint32_t waitRegs = 0u;
        for (uint32_t i = 0u; i < w.size(); ) {
            const uint32_t hdr = w[i];
            if ((hdr >> 28u) == 4u) { i += 1u + (hdr & 0x7Fu); }
            else if ((hdr >> 28u) == 7u) {
                if (((hdr >> 16u) & 0x7Fu) == A830_CP_WAIT_REG_MEM) ++waitRegs;
                i += 1u + (hdr & 0x3FFFu);
            } else ++i;
        }
        CHECK(waitRegs == 0u && !w.empty());
    }

    std::printf("  [PASS] test_p1_shared_event_gpu_wait_reg_mem_and_mem_write (CP_WAIT_REG_MEM WRITE_GE|POLL_MEMORY + CP_MEM_WRITE 64b + WMW + 64b-wait Fail-Fast + zero-VA pure barrier)\n");
}

struct Pm4Scan {
    uint32_t clearColorDw0[4] = {0, 0, 0, 0};
    bool foundClearColor = false;
    uint32_t lastSpA2d = 0u, lastDstInfo = 0u;
    uint32_t spCount = 0u;
    bool foundCpBlit = false;
    uint32_t rbResolveInfoDw0 = 0u, rbResolveArrPitch = 0u;
    uint32_t rbStencilArrPitch = 0u;
    uint32_t rbMrt0ArrPitch = 0u;
    uint32_t seq[32768];
    uint32_t seqCount = 0u;
};

static Pm4Scan scanPm4Detailed(const uint32_t *w, uint32_t n) {
    Pm4Scan s{};
    for (uint32_t i = 0u; i < n; ) {
        const uint32_t hdr = w[i], type = hdr >> 28u;
        if (type == 4u) {
            const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
            if (i + cnt < n) {
                if (s.seqCount < 32768u) s.seq[s.seqCount++] = reg;
                if (reg == A830_REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0 && cnt >= 4u) {
                    for (uint32_t d = 0u; d < 4u; ++d) s.clearColorDw0[d] = w[i + 1u + d];
                    s.foundClearColor = true;
                }
                if (reg == A830_REG_A7XX_SP_A2D_OUTPUT_INFO) { s.lastSpA2d = w[i + 1u]; ++s.spCount; }
                if (reg == A830_REG_A6XX_RB_A2D_DEST_BUFFER_INFO) s.lastDstInfo = w[i + 1u];
                if (reg == A830_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO && cnt >= 5u) {
                    s.rbResolveInfoDw0 = w[i + 1u]; s.rbResolveArrPitch = w[i + 5u];
                }
                if (reg == A830_REG_A6XX_RB_STENCIL_BUFFER_INFO && cnt >= 3u) s.rbStencilArrPitch = w[i + 3u];
                if (reg == A830_REG_A6XX_RB_MRT_BUF_INFO(0u) && cnt >= 3u) s.rbMrt0ArrPitch = w[i + 3u];
            }
            i += 1u + cnt;
        } else if (type == 7u) {
            const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
            if (s.seqCount < 32768u) {
                s.seq[s.seqCount++] = (op == A830_CP_BLIT) ? 0xEEEE0001u :
                                      (op == A830_CP_WAIT_FOR_IDLE ? 0xF0000002u : 0xF0000000u | (w[i + 1u] & 0xFFu));
            }
            if (op == A830_CP_BLIT) s.foundCpBlit = true;
            i += 1u + cnt;
        } else ++i;
    }
    return s;
}

static a830_surface_desc_t makeLinearSurf(uint32_t fmt, uint32_t w, uint32_t h, uint32_t bpr,
                                          uint64_t va, a830_bo_t *bo) {
    bo->handle = 1ULL; bo->iova = va; bo->size = 0ULL;
    a830_surface_desc_t s{};
    s.bo = bo; s.width = w; s.height = h; s.depth = 1u; s.stride_bytes = bpr;
    s.format = static_cast<a830_pixel_format_t>(fmt);
    s.sample_count = 1u; s.mip_levels = 1u; s.array_layers = 1u;
    return s;
}

static void test_batch3_pm4_mesa_26_3_alignment() {
    // P1 #1: pack_gmem_clear_color channel bit widths
    {
        a830_bo_t sbo{};
        a830_render_pass_desc_t rp{};
        rp.color_count = 1u; rp.render_width = 128u; rp.render_height = 64u; rp.use_gmem = 1u;
        rp.color[0].load_action = A830_LOAD_CLEAR; rp.color[0].store_action = A830_STORE_STORE;
        std::vector<uint32_t> buf(65536u, 0u);

        rp.color[0].surface = makeLinearSurf(A830_FMT_RGB10A2_UNORM, 128u, 64u, 512u, 0x180000000ULL, &sbo);
        rp.color[0].clear_color[0] = 0.5f; rp.color[0].clear_color[1] = 0.25f;
        rp.color[0].clear_color[2] = 1.0f; rp.color[0].clear_color[3] = 1.0f;
        a830_pm4_stream_t st{}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_render_pass_begin(&st, &rp) == A830_OK);
        Pm4Scan ps = scanPm4Detailed(buf.data(), st.word_count);
        CHECK(ps.foundClearColor && ps.clearColorDw0[0] == (512u | (256u << 10u) | (1023u << 20u) | (3u << 30u)));

        st = {}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        rp.color[0].surface = makeLinearSurf(A830_FMT_R16_UNORM, 128u, 64u, 256u, 0x180010000ULL, &sbo);
        rp.color[0].clear_color[0] = 0.5f;
        CHECK(a830_pm4_emit_render_pass_begin(&st, &rp) == A830_OK);
        CHECK(scanPm4Detailed(buf.data(), st.word_count).clearColorDw0[0] == 0x8000u);

        st = {}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        rp.color[0].surface = makeLinearSurf(A830_FMT_RG16_UNORM, 128u, 64u, 512u, 0x180020000ULL, &sbo);
        rp.color[0].clear_color[0] = 1.0f; rp.color[0].clear_color[1] = 0.5f;
        CHECK(a830_pm4_emit_render_pass_begin(&st, &rp) == A830_OK);
        CHECK(scanPm4Detailed(buf.data(), st.word_count).clearColorDw0[0] == 0x8000FFFFu);

        st = {}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        rp.color[0].surface = makeLinearSurf(A830_FMT_RGBA8_SNORM, 128u, 64u, 512u, 0x180030000ULL, &sbo);
        rp.color[0].clear_color[0] = -1.0f; rp.color[0].clear_color[1] = -0.5f;
        rp.color[0].clear_color[2] = 1.0f;  rp.color[0].clear_color[3] = 1.0f;
        CHECK(a830_pm4_emit_render_pass_begin(&st, &rp) == A830_OK);
        CHECK(scanPm4Detailed(buf.data(), st.word_count).clearColorDw0[0] == 0x7F7FC081u);

        st = {}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        rp.color[0].surface = makeLinearSurf(A830_FMT_A8_UNORM, 128u, 64u, 128u, 0x180040000ULL, &sbo);
        rp.color[0].clear_color[0] = 0.0f; rp.color[0].clear_color[1] = 0.0f;
        rp.color[0].clear_color[2] = 0.0f; rp.color[0].clear_color[3] = 1.0f;
        CHECK(a830_pm4_emit_render_pass_begin(&st, &rp) == A830_OK);
        CHECK(scanPm4Detailed(buf.data(), st.word_count).clearColorDw0[0] == 0xFFu);
    }

    // P1 #2: 10-bit SP_A2D_OUTPUT_INFO
    {
        a830_bo_t sbo{}, dbo{}, cbo{};
        a830_surface_desc_t src = makeLinearSurf(A830_FMT_RGB10A2_UNORM, 128u, 64u, 512u, 0x181000000ULL, &sbo);
        a830_surface_desc_t dst = makeLinearSurf(A830_FMT_RGB10A2_UNORM, 128u, 64u, 512u, 0x181100000ULL, &dbo);
        std::vector<uint32_t> buf(16384u, 0u);
        a830_pm4_stream_t st{}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_blit_2d_surfaces(&st, &src, nullptr, &dst, nullptr, false) == A830_OK);
        Pm4Scan ps = scanPm4Detailed(buf.data(), st.word_count);
        CHECK(ps.spCount >= 1u && ((ps.lastSpA2d >> 3u) & 0xFFu) == 0x62u && (ps.lastSpA2d & 0x1u) == 0u && (ps.lastDstInfo & 0xFFu) == 0x37u);

        a830_surface_desc_t src16 = makeLinearSurf(A830_FMT_RGBA16_FLOAT, 128u, 64u, 1024u, 0x181200000ULL, &sbo);
        st = {}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_blit_2d_surfaces(&st, &src16, nullptr, &dst, nullptr, false) == A830_OK);
        Pm4Scan ps2 = scanPm4Detailed(buf.data(), st.word_count);
        CHECK(((ps2.lastSpA2d >> 3u) & 0xFFu) == 0x62u && (ps2.lastSpA2d & 0x1u) == 1u);

        a830_render_pass_desc_t crp{};
        crp.color_count = 1u; crp.render_width = 128u; crp.render_height = 64u; crp.use_gmem = 0u;
        crp.color[0].load_action = A830_LOAD_CLEAR; crp.color[0].store_action = A830_STORE_STORE;
        crp.color[0].surface = makeLinearSurf(A830_FMT_RGB10A2_UNORM, 128u, 64u, 512u, 0x181300000ULL, &cbo);
        st = {}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_render_pass_begin(&st, &crp) == A830_OK);
        Pm4Scan ps3 = scanPm4Detailed(buf.data(), st.word_count);
        CHECK(ps3.spCount >= 1u && ((ps3.lastSpA2d >> 3u) & 0xFFu) == 0x62u);
    }

    // P1 #3: GMEM fb-fetch TPL1 MEMOBJ 10-bit
    {
        a830_bo_t sbo{};
        a830_render_pass_desc_t rp{};
        rp.color_count = 1u; rp.render_width = 128u; rp.render_height = 64u; rp.use_gmem = 1u;
        rp.rp_flags = A830_RP_FLAG_USES_FB_FETCH;
        rp.color[0].surface = makeLinearSurf(A830_FMT_RGB10A2_UNORM, 128u, 64u, 512u, 0x182000000ULL, &sbo);
        a830_format_info_t rt_info[A830_MAX_COLOR_RTS]{};
        CHECK(a830_map_pixel_format(A830_FMT_RGB10A2_UNORM, &rt_info[0]) == A830_OK);
        a830_gmem_plan_t plan{};
        plan.valid = 1u; plan.use_gmem = 1u; plan.tile_w = 128u; plan.tile_h = 64u;
        plan.nbins_x = 1u; plan.nbins_y = 1u; plan.color_gmem_cpp[0] = 4u;
        uint32_t outDw[16]{};
        a830_pm4_build_fbfetch_tex_desc(&plan, &rp, rt_info, 1u, 0u, outDw);
        CHECK((outDw[3] & 0xFFu) == 0x36u && ((outDw[3] >> 8u) & 0x3u) == A830_SWAP_WZYX && (outDw[4] & 0x3u) == A830_TILE6_2);
    }

    // P1 #6: SNORM raw texture & b2t copies alias to UNORM
    {
        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        CHECK(a830_blit_emit_tex_copy_rot(&ops, 0x183000000ULL, 0x183010000ULL,
                                          0u, 0u, 64u, 64u, 0u, 0u, 64u, 64u, 64u, 64u,
                                          64u, 64u, A830_CB_FMT_R8_SNORM, A830_CB_FMT_R8_SNORM,
                                          A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR, 0u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_tex_copy_rot(&ops, 0x183020000ULL, 0x183030000ULL,
                                          0u, 0u, 64u, 64u, 0u, 0u, 64u, 64u, 64u, 64u,
                                          256u, 512u, A830_CB_FMT_RGBA8_SNORM, A830_CB_FMT_RGBA16_SNORM,
                                          A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR, 0u) == A830_EMIT_OK);
        const auto w = ib1.flattenWords();
        uint32_t sawUnorm8 = 0u, sawUnorm16x4 = 0u;
        for (uint32_t i = 0u; i < w.size(); ) {
            const uint32_t hdr = w[i], t = hdr >> 28u;
            if (t == 4u) {
                const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                if (reg == A830_REG_A6XX_RB_A2D_BLT_CNTL && cnt >= 1u) {
                    const uint32_t fmt6 = (w[i + 1u] >> 8u) & 0xFFu;
                    CHECK(fmt6 != A830_FMT6_8_SNORM && fmt6 != A830_FMT6_8_8_SNORM &&
                          fmt6 != A830_FMT6_8_8_8_8_SNORM && fmt6 != A830_FMT6_16_SNORM &&
                          fmt6 != A830_FMT6_16_16_SNORM && fmt6 != A830_FMT6_16_16_16_16_SNORM);
                    if (fmt6 == A830_FMT6_8_UNORM) ++sawUnorm8;
                    if (fmt6 == A830_FMT6_16_16_16_16_UNORM) ++sawUnorm16x4;
                }
                i += 1u + cnt;
            } else if (t == 7u) i += 1u + (hdr & 0x3FFFu);
            else ++i;
        }
        CHECK(sawUnorm8 >= 1u && sawUnorm16x4 >= 1u);

        ib1.reset(); ops = ib1.ops();
        CHECK(a830_blit_emit_tex_copy_rot(&ops, 0x183000000ULL, 0x183010000ULL,
                                          0u, 0u, 64u, 64u, 0u, 0u, 64u, 64u, 64u, 64u,
                                          64u, 256u, A830_CB_FMT_R8_SNORM, A830_CB_FMT_RGBA8_SNORM,
                                          A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR, 0u) == A830_EMIT_OK);
        const auto w2 = ib1.flattenWords();
        bool sawSniff = false;
        for (uint32_t i = 0u; i < w2.size(); ) {
            const uint32_t hdr = w2[i], t = hdr >> 28u;
            if (t == 4u) {
                const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                if (reg == A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO && cnt >= 1u) {
                    CHECK((w2[i + 1u] & 0xFFu) == A830_FMT6_8_UNORM);
                    sawSniff = true;
                }
                if (reg == A830_REG_A6XX_RB_A2D_DEST_BUFFER_INFO && cnt >= 1u) {
                    CHECK((w2[i + 1u] & 0xFFu) == A830_FMT6_8_8_8_8_UNORM);
                }
                i += 1u + cnt;
            } else if (t == 7u) i += 1u + (hdr & 0x3FFFu);
            else ++i;
        }
        CHECK(sawSniff);

        ib1.reset(); ops = ib1.ops();
        A830BufferTextureCopyPayload cp{};
        cp.buf_va = 0x184000000ULL; cp.tex_va = 0x184100000ULL; cp.tex_size_bytes = 4096ULL;
        cp.buf_bytes_per_row = 64u; cp.tex_bytes_per_row = 64u;
        cp.tex_width = 64u; cp.tex_height = 64u; cp.copy_width = 64u; cp.copy_height = 4u;
        cp.pixel_format = A830_CB_FMT_R8_SNORM; cp.tex_layout = A830_LAYOUT_LINEAR;
        CHECK(a830_blit_emit_buf_tex(&ops, 1u, &cp) == A830_EMIT_OK);
        const auto w3 = ib1.flattenWords();
        bool foundB2t = false;
        for (uint32_t i = 0u; i < w3.size(); ) {
            const uint32_t hdr = w3[i], t = hdr >> 28u;
            if (t == 4u) {
                const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                if (reg == A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO || reg == A830_REG_A6XX_RB_A2D_DEST_BUFFER_INFO) {
                    CHECK((w3[i + 1u] & 0xFFu) == A830_FMT6_8_UNORM);
                    foundB2t = true;
                }
                i += 1u + cnt;
            } else if (t == 7u) i += 1u + (hdr & 0x3FFFu);
            else ++i;
        }
        CHECK(foundB2t);
    }

    // P1 #7: >16384px copy splits & overflow guards
    {
        a830_bo_t sbo{}, dbo{};
        a830_surface_desc_t src = makeLinearSurf(A830_FMT_RGBA8_UNORM, 20000u, 4u, 80000u, 0x185000000ULL, &sbo);
        a830_surface_desc_t dst = makeLinearSurf(A830_FMT_RGBA8_UNORM, 20000u, 4u, 80000u, 0x186000000ULL, &dbo);
        a830_rect_t sr{0u, 0u, 20000u, 1u}, dr{0u, 0u, 20000u, 1u}, dr2{16380u, 0u, 10u, 1u};
        std::vector<uint32_t> buf(32768u, 0u);
        a830_pm4_stream_t st{}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_blit_2d_surfaces(&st, &src, &sr, &dst, &dr, false) == A830_ERR_INVALID_ARG);
        CHECK(a830_pm4_emit_blit_2d_surfaces(&st, &src, &sr, &dst, &dr2, false) == A830_ERR_INVALID_ARG);

        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        A830BufferTextureCopyPayload cp{};
        cp.buf_va = 0x187000000ULL; cp.tex_va = 0x188000000ULL; cp.tex_size_bytes = 2097152ULL;
        cp.buf_bytes_per_row = 68400u; cp.tex_bytes_per_row = (17104u * 4u + 255u) & ~255u;
        cp.tex_width = 17104u; cp.tex_height = 4u; cp.copy_width = 17000u; cp.copy_height = 2u;
        cp.pixel_format = A830_CB_FMT_RGBA8_UNORM; cp.tex_layout = A830_LAYOUT_TILED_6_3;
        CHECK(a830_blit_emit_buf_tex(&ops, 0u, &cp) == A830_EMIT_OK);
        const auto w = ib1.flattenWords();
        uint32_t blitCount = 0u, tlX = 0u, brX = 0u; bool haveTl = false, allWithin14 = true;
        for (uint32_t i = 0u; i < w.size(); ) {
            const uint32_t hdr = w[i], t = hdr >> 28u;
            if (t == 4u) {
                const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                for (uint32_t d = 0u; d < cnt; ++d) {
                    if (reg + d == A830_REG_GRAS_A2D_DEST_TL) { tlX = w[i + 1u + d] & 0x3FFFu; haveTl = true; }
                    if (reg + d == A830_REG_GRAS_A2D_DEST_BR) brX = w[i + 1u + d] & 0x3FFFu;
                }
                i += 1u + cnt;
            } else if (t == 7u) {
                const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_BLIT) { ++blitCount; if (!haveTl || brX < tlX) allWithin14 = false; }
                i += 1u + cnt;
            } else ++i;
        }
        CHECK(blitCount >= 4u && allWithin14);

        ib1.reset(); ops = ib1.ops();
        cp.buf_va = 0x187000004ULL; cp.origin_x = 60u; cp.copy_width = 16300u;
        cp.buf_bytes_per_row = 16400u * 4u + 64u; cp.tex_bytes_per_row = 65792u; cp.tex_width = 16400u;
        CHECK(a830_blit_emit_buf_tex(&ops, 1u, &cp) == A830_EMIT_OK);
        uint32_t blits2 = 0u;
        const auto w2 = ib1.flattenWords();
        for (uint32_t i = 0u; i < w2.size(); ) {
            const uint32_t hdr = w2[i], t = hdr >> 28u;
            if (t == 4u) i += 1u + (hdr & 0x7Fu);
            else if (t == 7u) { if (((hdr >> 16u) & 0x7Fu) == A830_CP_BLIT) ++blits2; i += 1u + (hdr & 0x3FFFu); }
            else ++i;
        }
        CHECK(blits2 >= 2u);

        for (int mode = 0; mode < 3; ++mode) {
            ib1.reset(); ops = ib1.ops();
            A830BufferTextureCopyPayload ap{};
            ap.buf_va = 0x18F000000ULL; ap.tex_va = 0x190000000ULL; ap.tex_size_bytes = 2097152ULL;
            ap.buf_bytes_per_row = (17000u * 4u + 63u) & ~63u; ap.tex_bytes_per_row = 68096u;
            ap.tex_width = 17000u; ap.tex_height = 4u; ap.copy_width = 17000u; ap.copy_height = 2u;
            ap.pixel_format = A830_CB_FMT_RGBA8_UNORM;
            ap.tex_layout = (mode == 1) ? A830_LAYOUT_LINEAR : A830_LAYOUT_TILED_6_3;
            if (mode == 1) ap.tex_bytes_per_row = 68032u;
            const A830EmitStatus est = a830_blit_emit_buf_tex(&ops, (mode == 0) ? 0u : 1u, &ap);
            if (mode == 2) { CHECK(est == A830_EMIT_ERR_UNSUPPORTED_FEATURE); continue; }
            CHECK(est == A830_EMIT_OK);
            struct SegInfo { uint64_t dstBase; uint32_t tlX; uint32_t brX; };
            std::vector<SegInfo> bi;
            uint64_t curDst = 0ULL; uint32_t tx = 0u, bx = 0u;
            const auto wa = ib1.flattenWords();
            for (uint32_t i = 0u; i < wa.size(); ) {
                const uint32_t hdr = wa[i], t = hdr >> 28u;
                if (t == 4u) {
                    const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                    for (uint32_t d = 0u; d < cnt; ++d) {
                        if (reg + d == A830_REG_A6XX_RB_A2D_DEST_BUFFER_BASE) curDst = (curDst & 0xFFFFFFFF00000000ULL) | wa[i + 1u + d];
                        else if (reg + d == A830_REG_A6XX_RB_A2D_DEST_BUFFER_BASE + 1u) curDst = (curDst & 0xFFFFFFFFULL) | (static_cast<uint64_t>(wa[i + 1u + d]) << 32u);
                        else if (reg + d == A830_REG_GRAS_A2D_DEST_TL) tx = wa[i + 1u + d] & 0x3FFFu;
                        else if (reg + d == A830_REG_GRAS_A2D_DEST_BR) bx = wa[i + 1u + d] & 0x3FFFu;
                    }
                    i += 1u + cnt;
                } else if (t == 7u) {
                    if (((hdr >> 16u) & 0x7Fu) == A830_CP_BLIT) bi.push_back({curDst, tx, bx});
                    i += 1u + (hdr & 0x3FFFu);
                } else ++i;
            }
            CHECK(bi.size() == 2u && bi[0].brX + 1u <= 16384u && bi[1].brX + 1u <= 16384u);
            if (mode == 1) CHECK(bi[1].dstBase == ap.tex_va + 16384ULL * 4ULL && bi[1].tlX == 0u && bi[1].brX == 615u);
        }
    }

    // P1 #4: deferred SYSMEM depth write -> A2D depth clear pre-clear sync
    {
        a830_bo_t cbo{}, dbo{};
        a830_render_pass_desc_t rp1{};
        rp1.color_count = 1u; rp1.render_width = 128u; rp1.render_height = 64u; rp1.use_gmem = 0u;
        rp1.rp_flags = A830_RP_FLAG_DEFER_SYSMEM_END_FLUSH;
        rp1.color[0].load_action = A830_LOAD_CLEAR; rp1.color[0].store_action = A830_STORE_STORE;
        rp1.color[0].surface = makeLinearSurf(A830_FMT_BGRA8_UNORM, 128u, 64u, 512u, 0x189000000ULL, &cbo);
        rp1.depth_surface = makeLinearSurf(A830_FMT_DEPTH32_FLOAT, 128u, 64u, 512u, 0x189010000ULL, &dbo);
        rp1.depth_surface.tiled = 1u; dbo.size = 65536ULL;
        rp1.depth_load_action = A830_LOAD_DONT_CARE; rp1.depth_store_action = A830_STORE_STORE;
        a830_gmem_plan_t planSys{}; planSys.valid = 1u; planSys.use_gmem = 0u;
        std::vector<uint32_t> buf(65536u, 0u);
        a830_pm4_stream_t st{}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_render_pass_begin_planned(&st, &rp1, &planSys) == A830_OK);
        CHECK(a830_pm4_emit_render_pass_end_planned(&st, &rp1, &planSys) == A830_OK);
        CHECK((st.flags & A830_STREAM_INTERNAL_DEFER_DEPTH) != 0u);

        a830_render_pass_desc_t rp2 = rp1; rp2.rp_flags = 0u; rp2.depth_load_action = A830_LOAD_CLEAR; rp2.clear_depth = 1.0;
        const uint32_t mark = st.word_count;
        CHECK(a830_pm4_emit_render_pass_begin_planned(&st, &rp2, &planSys) == A830_OK);
        Pm4Scan ps = scanPm4Detailed(buf.data() + mark, st.word_count - mark);
        int posCleanD = -1, posInvD = -1, posWfi = -1, posBlit = -1;
        for (uint32_t k = 0u; k < ps.seqCount; ++k) {
            if (ps.seq[k] == (0xF0000000u | A830_EV_CCU_CLEAN_DEPTH) && posCleanD < 0) posCleanD = static_cast<int>(k);
            if (posCleanD >= 0 && ps.seq[k] == (0xF0000000u | A830_EV_CCU_INVALIDATE_DEPTH) && posInvD < 0) posInvD = static_cast<int>(k);
            if (posInvD >= 0 && ps.seq[k] == 0xF0000002u && posWfi < 0) posWfi = static_cast<int>(k);
            if (ps.seq[k] == 0xEEEE0001u) { posBlit = static_cast<int>(k); break; }
        }
        CHECK(posCleanD >= 0 && posInvD > posCleanD && posWfi > posInvD && posBlit > posWfi);
        CHECK((st.flags & A830_STREAM_INTERNAL_DEFER_DEPTH) == 0u);

        // 4b: 1-Pass render_pass_a830 path
        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        A830RenderPassBeginPayload p1{};
        p1.color_count = 1u; p1.render_width = 128u; p1.render_height = 64u; p1.sample_count = 1u;
        p1.render_mode = A830_RENDER_MODE_SYSMEM; p1.has_depth_stencil = 1u;
        p1.colors[0].va = 0x18A000000ULL; p1.colors[0].size_bytes = 32768ULL;
        p1.colors[0].width = 128u; p1.colors[0].height = 64u; p1.colors[0].stride_bytes = 512u;
        p1.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; p1.colors[0].layout = A830_LAYOUT_LINEAR;
        p1.colors[0].load_action = A830_LOAD_CLEAR; p1.colors[0].store_action = A830_STORE_STORE;
        p1.depth_stencil = p1.colors[0];
        p1.depth_stencil.va = 0x18A010000ULL; p1.depth_stencil.size_bytes = 65536ULL;
        p1.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT; p1.depth_stencil.layout = A830_LAYOUT_TILED_6_3;
        A830RpPassMeta m{}; m.drawn_color_mask = 1u;
        A830RpPlanResult pl1{}, pl2{};
        CHECK(a830_rp_build_and_plan(&p1, nullptr, 0u, nullptr, &m, 65536u, &pl1) == A830_EMIT_OK);
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &pl1, &m, 0ULL, 0u, 65536u) == A830_EMIT_OK);
        const uint32_t mark2 = static_cast<uint32_t>(ib1.flattenWords().size());
        CHECK(a830_rp_build_and_plan(&p1, nullptr, 0u, nullptr, &m, 65536u, &pl2) == A830_EMIT_OK);
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &pl2, &m, 0ULL, 0u, 65536u) == A830_EMIT_OK);
        const auto wAll = ib1.flattenWords();
        Pm4Scan ps2 = scanPm4Detailed(wAll.data() + mark2, static_cast<uint32_t>(wAll.size() - mark2));
        int pc = -1, pi = -1, pw = -1, pb = -1;
        for (uint32_t k = 0u; k < ps2.seqCount; ++k) {
            if (ps2.seq[k] == (0xF0000000u | A830_EV_CCU_CLEAN_DEPTH) && pc < 0) pc = static_cast<int>(k);
            if (pc >= 0 && ps2.seq[k] == (0xF0000000u | A830_EV_CCU_INVALIDATE_DEPTH) && pi < 0) pi = static_cast<int>(k);
            if (pi >= 0 && ps2.seq[k] == 0xF0000002u && pw < 0) pw = static_cast<int>(k);
            if (ps2.seq[k] == 0xEEEE0001u) { pb = static_cast<int>(k); break; }
        }
        CHECK(pc >= 0 && pi > pc && pw > pi && pb > pw);
    }

    // P2 #1 & #3: pack_tex_desc_a830 + alignment rejection
    {
        a830_bo_t bo{}, tbo{}, ubo{}, badBo{}, pbo{};
        uint32_t dw[16]{};
        a830_surface_desc_t s = makeLinearSurf(A830_FMT_RGB10A2_UNORM, 64u, 64u, 512u, 0x18B000000ULL, &bo);
        CHECK(a830_pm4_pack_tex_desc_a830(&s, dw) == A830_OK && (dw[3] & 0xFFu) == 0x36u && (dw[4] & 0x3u) == A830_TILE6_LINEAR);

        tbo.size = 32768ULL;
        a830_surface_desc_t ts = makeLinearSurf(A830_FMT_RGBA8_UNORM, 64u, 64u, 512u, 0x18B010000ULL, &tbo);
        ts.tiled = 1u;
        CHECK(a830_pm4_pack_tex_desc_a830(&ts, dw) == A830_OK);
        CHECK(((dw[3] >> 8u) & 0x3u) == A830_SWAP_WZYX && (dw[4] & (1u << 4u)) != 0u && ((dw[6] >> 24u) & 0xFu) == 2u);

        a830_surface_desc_t r8 = makeLinearSurf(A830_FMT_R8_UNORM, 64u, 64u, 256u, 0x18B020000ULL, &bo);
        CHECK(a830_pm4_pack_tex_desc_a830(&r8, dw) == A830_OK && ((dw[3] >> 19u) & 0x7u) == A830_GEN8_SWIZ_ONE);

        A830Ubwc4Layout ul{};
        CHECK(a830_compute_ubwc4_layout(1206u, 2622u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &ul) == A830_EMIT_OK);
        ubo.handle = 1ULL; ubo.iova = 0x18C000000ULL; ubo.size = ul.total_bo_bytes;
        a830_surface_desc_t us{&ubo, 0ULL, 1206u, 2622u, 1u, ul.pixel_pitch, A830_FMT_BGRA8_UNORM, 1u, 1u, 1u, 1u, 0u, 1u,
                               ul.flag_pitch, ul.flag_layer_size, ul.pixel_offset};
        CHECK(a830_pm4_pack_tex_desc_a830(&us, dw) == A830_OK);
        CHECK((dw[4] & (1u << 2u)) != 0u && (dw[4] & (1u << 4u)) != 0u &&
              (dw[4] & 0xFFFFFFC0u) == static_cast<uint32_t>(0x18C000000ULL & 0xFFFFFFC0ULL) &&
              ((dw[5] >> 17u) & 0xFFu) == (ul.flag_pitch >> 6u) &&
              (dw[8] & 0x7FFFu) == (ul.flag_layer_size >> 12u) &&
              ((dw[8] >> 24u) & 0xFu) == ul.flag_logw && ((dw[8] >> 28u) & 0xFu) == ul.flag_logh);

        a830_surface_desc_t badBase = makeLinearSurf(A830_FMT_RGBA8_UNORM, 64u, 64u, 512u, 0x18B010040ULL, &badBo);
        badBase.tiled = 1u; badBo.size = 32768ULL;
        CHECK(a830_pm4_pack_tex_desc_a830(&badBase, dw) == A830_ERR_INVALID_ARG);
        a830_surface_desc_t badPitch = makeLinearSurf(A830_FMT_RGBA8_UNORM, 64u, 64u, 520u, 0x18B030000ULL, &pbo);
        badPitch.tiled = 1u;
        CHECK(a830_pm4_pack_tex_desc_a830(&badPitch, dw) == A830_ERR_INVALID_ARG);
    }

    // P2 #2: RB MRT / Stencil ARRAY_PITCH h-alignment
    {
        a830_bo_t cbo{}, dbo{}, rg4bo{};
        a830_render_pass_desc_t rp{};
        rp.color_count = 1u; rp.render_width = 64u; rp.render_height = 10u; rp.use_gmem = 0u;
        rp.color[0].surface = makeLinearSurf(A830_FMT_RG8_UNORM, 64u, 10u, 512u, 0x18D000000ULL, &cbo);
        rp.color[0].load_action = A830_LOAD_DONT_CARE; rp.color[0].store_action = A830_STORE_STORE;
        rp.stencil_surface = makeLinearSurf(A830_FMT_STENCIL8, 64u, 10u, 256u, 0x18D010000ULL, &dbo);
        rp.stencil_surface.tiled = 1u; rp.stencil_surface.sample_count = 4u; rp.sample_count = 4u;
        std::vector<uint32_t> buf(65536u, 0u);
        a830_pm4_stream_t st{}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_render_pass_begin(&st, &rp) == A830_OK);
        Pm4Scan ps = scanPm4Detailed(buf.data(), st.word_count);
        CHECK(ps.rbMrt0ArrPitch == 256u && ps.rbStencilArrPitch == 64u);

        rp.stencil_surface.bo = nullptr; rp.stencil_surface.format = A830_FMT_INVALID;
        rg4bo.size = 131072ULL;
        rp.color[0].surface = makeLinearSurf(A830_FMT_RG8_UNORM, 64u, 10u, 512u, 0x18D000000ULL, &rg4bo);
        rp.color[0].surface.sample_count = 4u; rp.color[0].surface.tiled = 1u;
        st = {}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_render_pass_begin(&st, &rp) == A830_OK);
        CHECK(scanPm4Detailed(buf.data(), st.word_count).rbMrt0ArrPitch == 128u);
    }

    // P2 #4: TILE6_3 attachment layout preserved in 1-Pass
    {
        A830Tiled63Layout t63{};
        CHECK(a830_compute_tiled63_layout(64u, 64u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, &t63) == A830_EMIT_OK);
        A830RenderPassBeginPayload rp{};
        rp.color_count = 1u; rp.render_width = 64u; rp.render_height = 64u;
        rp.sample_count = 1u; rp.render_mode = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va = 0x18E000000ULL; rp.colors[0].size_bytes = t63.total_bo_bytes;
        rp.colors[0].width = 64u; rp.colors[0].height = 64u; rp.colors[0].stride_bytes = t63.pixel_pitch;
        rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; rp.colors[0].layout = A830_LAYOUT_TILED_6_3;
        rp.colors[0].load_action = A830_LOAD_CLEAR; rp.colors[0].store_action = A830_STORE_STORE;
        A830RpPassMeta m{}; A830RpPlanResult pl{};
        CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &m, 65536u, &pl) == A830_EMIT_OK);
        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &pl, &m, 0ULL, 0u, 65536u) == A830_EMIT_OK);
        const auto w = ib1.flattenWords();
        bool sawTile6_3 = false;
        for (uint32_t i = 0u; i < w.size(); ) {
            const uint32_t hdr = w[i], t = hdr >> 28u;
            if (t == 4u) {
                const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                if (reg == A830_REG_A6XX_RB_MRT_BUF_INFO(0u) && cnt >= 1u && ((w[i + 1u] >> 8u) & 0x3u) == A830_TILE6_3) {
                    sawTile6_3 = true;
                }
                i += 1u + cnt;
            } else if (t == 7u) i += 1u + (hdr & 0x3FFFu);
            else ++i;
        }
        CHECK(sawTile6_3);
    }

    std::printf("  [PASS] test_batch3_pm4_mesa_26_3_alignment (P1#1/#2/#3/#4/#6/#7 + P2#1/#2/#3/#4 Mesa 26.3.3 parity)\n");
}

static void test_p2_batch_b_refined_wfi_ccu_uche_barriers() {
    auto collectEvents = [](const std::vector<uint32_t> &w) -> std::vector<int32_t> {
        std::vector<int32_t> out;
        for (uint32_t i = 0u; i < w.size(); ) {
            const uint32_t hdr = w[i], t = hdr >> 28u;
            if (t == 4u) { i += 1u + (hdr & 0x7Fu); continue; }
            if (t == 7u) {
                const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_WAIT_FOR_IDLE) out.push_back(-1);
                else if (op == A830_CP_WAIT_MEM_WRITES) out.push_back(-2);
                else if (op == A830_CP_EVENT_WRITE7 && cnt >= 1u) out.push_back(static_cast<int32_t>(w[i + 1u] & 0xFFu));
                i += 1u + cnt;
            } else ++i;
        }
        return out;
    };

    A830Ubwc4Layout lay{};
    CHECK(a830_compute_ubwc4_layout(320u, 320u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &lay) == A830_EMIT_OK);
    A830RenderPassBeginPayload rp{};
    rp.color_count = 1u; rp.render_width = 320u; rp.render_height = 320u;
    rp.sample_count = 1u; rp.render_mode = A830_RENDER_MODE_GMEM;
    rp.colors[0].va = 0x190000000ULL; rp.colors[0].size_bytes = lay.total_bo_bytes;
    rp.colors[0].width = 320u; rp.colors[0].height = 320u; rp.colors[0].stride_bytes = lay.pixel_pitch;
    rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; rp.colors[0].layout = A830_LAYOUT_UBWC_4;
    rp.colors[0].load_action = A830_LOAD_LOAD; rp.colors[0].store_action = A830_STORE_STORE;

    // 1. Pure 3D render segment tail: 0 UCHE clean, 0 UCHE inv after final CCU clean, WFI preserved.
    {
        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        A830RpPassMeta m{}; m.pass_draws = 1u; m.drawn_color_mask = 1u;
        A830RpPlanResult pl{};
        CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &m, 262144u, &pl) == A830_EMIT_OK);
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &pl, &m, 0x190001000ULL, 16u, 262144u) == A830_EMIT_OK);
        ib1.emitSegmentEnd();
        const auto ev = collectEvents(ib1.flattenWords());
        int lastCcuCleanIdx = -1;
        for (size_t i = 0; i < ev.size(); ++i) {
            if (ev[i] == A830_EV_CCU_CLEAN_COLOR || ev[i] == A830_EV_CCU_CLEAN_DEPTH) lastCcuCleanIdx = static_cast<int>(i);
        }
        uint32_t ucC = 0u, ucI = 0u, wf = 0u;
        for (size_t i = static_cast<size_t>(lastCcuCleanIdx >= 0 ? lastCcuCleanIdx : 0); i < ev.size(); ++i) {
            if (ev[i] == A830_EV_CACHE_CLEAN) ucC++;
            if (ev[i] == A830_EV_CACHE_INVALIDATE7) ucI++;
            if (ev[i] == -1) wf++;
        }
        CHECK(lastCcuCleanIdx >= 0 && ucC == 0u && ucI == 0u && wf >= 1u);
    }

    // 1b. CP buffer write -> UCHE dirty: segment tail emits UCHE clean and 0 trailing UCHE inv after it.
    for (int kind = 0; kind < 2; ++kind) {
        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        if (kind == 0) CHECK(a830_blit_emit_mem_fill(&ops, 0x1A0000000ULL, 256u, 0x5Au) == A830_EMIT_OK);
        else CHECK(a830_blit_emit_mem_copy(&ops, 0x1A0000004ULL, 0x1A0001040ULL, 256u) == A830_EMIT_OK);
        ib1.emitSegmentEnd();
        const auto ev = collectEvents(ib1.flattenWords());
        int lastUcClean = -1;
        for (size_t i = 0; i < ev.size(); ++i) if (ev[i] == A830_EV_CACHE_CLEAN) lastUcClean = static_cast<int>(i);
        CHECK(lastUcClean >= 0);
        uint32_t tailInv = 0u, tailWfi = 0u;
        for (size_t i = static_cast<size_t>(lastUcClean + 1); i < ev.size(); ++i) {
            if (ev[i] == A830_EV_CACHE_INVALIDATE7) tailInv++;
            if (ev[i] == -1) tailWfi++;
        }
        CHECK(tailInv == 0u && tailWfi >= 1u);
    }

    // 2. Duplicate a830_blit_emit_dirty_rt_barrier calls: 2nd/3rd emit 0 dwords (bit-identical IB1).
    {
        MockDirectIb1 b1, b2; b1.reset(); b2.reset();
        A830DirectIb1Ops o1 = b1.ops(), o2 = b2.ops();
        A830RpPassMeta m{}; m.pass_draws = 1u; m.drawn_color_mask = 1u;
        A830RpPlanResult pl{};
        CHECK(a830_rp_build_and_plan(&rp, nullptr, 0u, nullptr, &m, 262144u, &pl) == A830_EMIT_OK);
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&o1, &pl, &m, 0x190001000ULL, 16u, 262144u) == A830_EMIT_OK);
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&o2, &pl, &m, 0x190001000ULL, 16u, 262144u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_dirty_rt_barrier(&o1, 0u, 0u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_dirty_rt_barrier(&o2, 0u, 0u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_dirty_rt_barrier(&o2, 0u, 0u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_dirty_rt_barrier(&o2, 0u, 0u) == A830_EMIT_OK);
        CHECK(b1.flattenWords() == b2.flattenWords());
    }

    // 3. Domain separation: color-only RB->TPL1 emits 0 depth CCU clean; depth-only emits 0 color CCU clean.
    {
        uint32_t bc[32]{}, bd[32]{};
        a830_bo_t bo{1ULL, 0x195000000ULL, 128u, nullptr, 0u, 0u, 0ULL};
        a830_pm4_stream_t sc{}, sd{};
        CHECK(a830_pm4_init(&sc, bc, 32u, &bo, bo.iova) == A830_OK);
        CHECK(a830_pm4_init(&sd, bd, 32u, &bo, bo.iova) == A830_OK);
        CHECK(a830_pm4_emit_rb_to_tpl1_barrier(&sc, true, false, false, false) == A830_OK);
        CHECK(a830_pm4_emit_rb_to_tpl1_barrier(&sd, false, true, false, false) == A830_OK);
        const Pm4ScanStats stC = scanPm4Stream(bc, sc.word_count);
        const Pm4ScanStats stD = scanPm4Stream(bd, sd.word_count);
        std::printf("  [INFO] P2-B domain split: colorOnly cleanC=%u cleanD=%u | depthOnly cleanC=%u cleanD=%u\n",
                    stC.evCcuCleanColor, stC.evCcuCleanDepth, stD.evCcuCleanColor, stD.evCcuCleanDepth);
        CHECK(stC.evCcuCleanColor == 1u && stC.evCcuCleanDepth == 0u);
        CHECK(stD.evCcuCleanColor == 0u && stD.evCcuCleanDepth == 1u);
    }

    // 4. UCHE-only write (64B fill) -> 2x barrier: CACHE_CLEAN + CACHE_INVALIDATE7 + WMW, 2nd is no-op.
    {
        MockDirectIb1 bA, bB; bA.reset(); bB.reset();
        A830DirectIb1Ops oA = bA.ops(), oB = bB.ops();
        CHECK(a830_blit_emit_mem_fill(&oA, 0x1B0000000ULL, 64u, 0xA5u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_mem_fill(&oB, 0x1B0000000ULL, 64u, 0xA5u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_dirty_rt_barrier(&oA, 0u, 1u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_dirty_rt_barrier(&oB, 0u, 1u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_dirty_rt_barrier(&oB, 0u, 1u) == A830_EMIT_OK);
        const auto wA = bA.flattenWords(), wB = bB.flattenWords();
        CHECK(wA == wB);
        const auto ev = collectEvents(wB);
        int lastWmw = -1;
        for (size_t i = 0; i < ev.size(); ++i) if (ev[i] == -2) lastWmw = static_cast<int>(i);
        CHECK(lastWmw >= 0);
        bool sawClean = false, sawInv = false;
        for (int k = lastWmw - 1; k >= 0; --k) {
            if (ev[k] == -2 || ev[k] == -1) break;
            if (ev[k] == A830_EV_CACHE_CLEAN) sawClean = true;
            if (ev[k] == A830_EV_CACHE_INVALIDATE7) sawInv = true;
        }
        CHECK(sawClean && sawInv);
    }

    // 5. Color+depth SYSMEM pass -> color+depth barrier -> 64B fill: 0 extra CCU clean/inv after barrier.
    {
        A830Tiled63Layout dLay{};
        CHECK(a830_compute_tiled63_layout(320u, 320u, A830_CB_FMT_DEPTH32_FLOAT, 1u, 1u, &dLay) == A830_EMIT_OK);
        A830RenderPassBeginPayload rpd = rp;
        rpd.render_mode = A830_RENDER_MODE_SYSMEM; rpd.has_depth_stencil = 1u;
        rpd.colors[0].load_action = A830_LOAD_CLEAR;
        rpd.depth_stencil.va = 0x191400000ULL; rpd.depth_stencil.size_bytes = dLay.total_bo_bytes;
        rpd.depth_stencil.width = 320u; rpd.depth_stencil.height = 320u; rpd.depth_stencil.stride_bytes = dLay.pixel_pitch;
        rpd.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT; rpd.depth_stencil.layout = A830_LAYOUT_TILED_6_3;
        rpd.depth_stencil.load_action = A830_LOAD_CLEAR; rpd.depth_stencil.store_action = A830_STORE_STORE;
        rpd.depth_stencil.sample_count = 1u;

        MockDirectIb1 ib1; ib1.reset();
        A830DirectIb1Ops ops = ib1.ops();
        A830RpPassMeta m{}; m.pass_draws = 1u; m.drawn_color_mask = 1u;
        A830RpPlanResult pl{};
        CHECK(a830_rp_build_and_plan(&rpd, nullptr, 0u, nullptr, &m, 262144u, &pl) == A830_EMIT_OK);
        CHECK(a830_rp_stitch_ib1_with_draw_cs(&ops, &pl, &m, 0x190001000ULL, 16u, 262144u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_dirty_rt_barrier(&ops, 1u, 0u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_dirty_rt_barrier(&ops, 1u, 0u) == A830_EMIT_OK);
        CHECK(a830_blit_emit_mem_fill(&ops, 0x1B0010000ULL, 64u, 0x3Cu) == A830_EMIT_OK);
        ib1.emitSegmentEnd();
        const auto ev = collectEvents(ib1.flattenWords());
        int lastBarrierWmw = -1;
        for (size_t i = 0; i < ev.size(); ++i) {
            if (ev[i] != -2) continue;
            bool hasColorClean = false, hasInvColor = false;
            for (int k = static_cast<int>(i) - 1; k >= 0 && k >= static_cast<int>(i) - 6; --k) {
                if (ev[k] == -1 || ev[k] == -2) break;
                if (ev[k] == A830_EV_CCU_CLEAN_COLOR) hasColorClean = true;
                if (ev[k] == A830_EV_CCU_INVALIDATE_COLOR) hasInvColor = true;
            }
            if (hasColorClean && !hasInvColor) { lastBarrierWmw = static_cast<int>(i); break; }
        }
        CHECK(lastBarrierWmw >= 0);
        uint32_t ccuCleanAfter = 0u, ccuInvAfter = 0u;
        for (size_t i = static_cast<size_t>(lastBarrierWmw + 1); i < ev.size(); ++i) {
            if (ev[i] == A830_EV_CCU_CLEAN_COLOR) ccuCleanAfter++;
            if (ev[i] == A830_EV_CCU_INVALIDATE_COLOR) ccuInvAfter++;
        }
        CHECK(ccuCleanAfter == 0u && ccuInvAfter == 0u);
    }

    std::printf("  [PASS] test_p2_batch_b_refined_wfi_ccu_uche_barriers\n");
}

} // namespace

int main() {
    std::printf("Running Phase 7/8/9/11 SM8750 UBWC 5.0 + 47-Pass Compositor + LRZ + SDS + MultiSurf Host gates (pure 1-Pass)...\n");
    test_ubwc5_layout_and_tpl1_descriptors();
    test_pm4_ubwc5_all_four_engines();
    test_47pass_app_library_compositor_sysmem_turbo();
    test_phase8_async_surface_fence_and_lrz();
    test_phase9_pso_sds_ib1_savings();
    test_phase11_multi_surface_ring_and_16_pending_surfs();
    test_phase11_gmem_sds_subpass_slice_fence_and_12mb_tiling();
    test_a2d_hardware_rotation_transposed();
    test_format_table_and_backing_planner();
    test_p1_p2_sysmem_wfi_ubwc_b2t_and_lrz_state_machine();
    test_ubwc5_single_source_per_sid_mask_and_gmem_edge_resolve();
    test_p1_shared_event_gpu_wait_reg_mem_and_mem_write();
    test_p1_o1_prepass_rb_to_tpl1_barrier();
    test_batch3_pm4_mesa_26_3_alignment();
    test_p2_batch_b_refined_wfi_ccu_uche_barriers();
    std::printf("ALL PHASE 7/8/9/11 HOST GATES PASSED (pure 1-Pass, ZERO legacy CABI)!\n");
    return 0;
}
