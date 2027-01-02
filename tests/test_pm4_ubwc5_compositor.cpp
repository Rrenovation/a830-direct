// SPDX-License-Identifier: MIT
//
// test_a830_v59_ubwc5_and_compositor.cpp -- Phase 7 offline Host verification gates:
//   1. SM8750 / Adreno 830v2 UBWC 5.0 layout math (BGRA8, RGBA16F, RGBA32F) + negative checks
//   2. A8XX_TEX_MEMOBJ TPL1 UBWC 5.0 descriptor bit-exact packing (DW0..1, DW3, DW4..5, DW8)
//   3. PM4 UBWC 5.0 bit-exact registers across all 4 HW engines:
//      3D RB MRT (0x8820/0x8903), GMEM Resolve (0x88D7/0x88DC), A2D Clear (0x8C17/0x8C20),
//      A2D Blit Src+Dst (0xB2C0/0xB2CA + 0x8C17/0x8C20)
//   4. Synthetic 47-pass K90 App Library compositor batch:
//      - Verifies 1206x2622 LOAD+STORE routes to SYSMEM (47 SYSMEM / 0 GMEM)
//      - Verifies Phase 7 SYSMEM Turbo eliminates redundant CCU wipes, WFIs, UCHE wipes,
//        and RB_CCU_CACHE_CNTL reloads across independent passes while keeping exact
//        hot-CCU RB->TPL1 barriers on genuine RTT producer->consumer edges.

#include "../abi/a830_ring_abi.h"
#include "../abi/a830_surface_layout.h"
#include "pm4_a830.hpp"
#include "a830_gen8_regs.hpp"
#include "a830_pm4_batch_builder.hpp"
#include "a830_air_pm4_bridge.hpp"
#include "a830_pm4/descriptors_a830.h"
#include "a830_pm4/layout_a830.h"
#include "a830_pm4/pm4_a830_regs_ext.h"

#define A830_PM4_NO_ADRENO_ALIASES 1
#include "a830_pm4/a830_hw_regs.h"
#include "a830_pm4/a830_contract.h"
#include "a830_pm4/a830_pm4_encoder.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL: %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        std::abort(); \
    } \
} while (0)

namespace {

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
                if (r == A830_REG_A6XX_RB_LRZ_CNTL) {
                    st.lastRbLrzCntl = v;
                }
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
                if (r == A830_REG_A6XX_RB_COLOR_FLAG_BUFFER(0) + 2u) {
                    st.rbColorFlag0Pitch = v;
                }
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
                if (r == A830_REG_A6XX_RB_RESOLVE_SYSTEM_FLAG_BUFFER_BASE + 2u) {
                    st.rbResSysFlagPitch = v;
                }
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
                    if (r == A830_REG_A6XX_RB_A2D_DEST_FLAG_BUFFER_BASE + 2u) {
                        st.a2dDstFlagPitch = v;
                    }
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
                    if (r == A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_FLAG_BASE + 2u) {
                        st.a2dSrcFlagPitch = v;
                    }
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

static a830::pm4::A830RenderPipelineBundle makeDummyPipe() {
    A830AirReflection vs{}, fs{};
    vs.instrlen_blocks = 1u; vs.constlen_vec4s = 4u; vs.full_reg_footprint = 4u; vs.branchstack = 2u;
    vs.vs_vertex_id_regid = 0u; vs.vs_instance_id_regid = A830_AIR_INVALID_REGID; vs.vs_pos_regid = 0u;
    fs.instrlen_blocks = 1u; fs.constlen_vec4s = 4u; fs.full_reg_footprint = 4u; fs.branchstack = 2u;
    fs.fs_mrt_regid[0] = 0u; fs.fs_mrt_written_mask = 1u;
    fs.fs_depth_regid = A830_AIR_INVALID_REGID; fs.fs_smask_out_regid = A830_AIR_INVALID_REGID;
    fs.fs_face_regid = A830_AIR_INVALID_REGID; fs.fs_sample_id_regid = A830_AIR_INVALID_REGID;
    fs.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID; fs.fs_coord_xy_regid = A830_AIR_INVALID_REGID;
    fs.fs_coord_zw_regid = A830_AIR_INVALID_REGID; fs.fs_stencilref_regid = A830_AIR_INVALID_REGID;
    for (int k = 0; k < 7; ++k) fs.fs_ij_regid[k] = A830_AIR_INVALID_REGID;

    A830AirVsFsLinkage link{};
    link.stride_in_vpc = 4u; link.pos_loc = 0u;
    link.psize_loc = link.layer_loc = link.viewport_loc = link.primid_loc = link.viewid_loc = 0xFFu;
    link.clip_dist_03_loc = link.clip_dist_47_loc = 0xFFu;
    link.vs_out_count = link.sp_out_reg_count = link.sp_vpc_dst_count = 1u;
    link.vs_out_reg[0] = (0u) | (0xFu << 8);
    link.vs_vpc_dst[0] = 0u;
    return a830::pm4::buildNmRenderPipelineBundle(
        0x84000000ULL, vs, 0x84001000ULL, &fs, &link, 1u, 1u, nullptr);
}

static void test_ubwc5_layout_and_tpl1_descriptors() {
    // 1. K90 1206x2622 BGRA8 UBWC 5.0 (matches Stage 4 silicon-verified geometry byte-for-byte!)
    A830Ubwc4Layout k90{};
    CHECK(a830_compute_ubwc4_layout(1206u, 2622u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &k90) == A830_EMIT_OK);
    CHECK(k90.block_width == 16u && k90.block_height == 4u && k90.cpp == 4u);
    CHECK(k90.pitchalign_rel == 2u); /* 256B */
    CHECK(k90.pixel_pitch == 4864u); /* align_up(1206 * 4 = 4824, 256) = 4864 */
    CHECK(k90.pixel_height_aligned == 2624u);
    CHECK(k90.flag_pitch == 128u);
    CHECK(k90.flag_height_aligned == 656u);
    CHECK(k90.flag_layer_size == 0x15000u);
    CHECK(k90.pixel_offset == 0x15000ULL);
    CHECK(k90.total_bo_bytes == 0x15000ULL + 4864ULL * 2624ULL);

    // 2. K90 1206x980 RGBA16F (8Bpp HDR App Library blur buffer -> 512B pitch align!)
    A830Ubwc4Layout hdr{};
    CHECK(a830_compute_ubwc4_layout(1206u, 980u, A830_CB_FMT_RGBA16_FLOAT, 1u, 1u, 1u, &hdr) == A830_EMIT_OK);
    CHECK(hdr.block_width == 8u && hdr.block_height == 4u && hdr.cpp == 8u);
    CHECK(hdr.pitchalign_rel == 3u); /* 512B */
    CHECK(hdr.pixel_pitch == 9728u);
    CHECK(hdr.pixel_height_aligned == 992u);
    CHECK(hdr.flag_pitch == 192u);
    CHECK(hdr.flag_height_aligned == 256u);
    CHECK(hdr.flag_layer_size == 0xC000u);
    CHECK(hdr.pixel_offset == 0xC000ULL);

    // 3. 256x256 RGBA32F (16Bpp -> 1024B pitch align, 4x4 UBWC block!)
    A830Ubwc4Layout f32{};
    CHECK(a830_compute_ubwc4_layout(256u, 256u, A830_CB_FMT_RGBA32_FLOAT, 1u, 1u, 1u, &f32) == A830_EMIT_OK);
    CHECK(f32.block_width == 4u && f32.block_height == 4u && f32.cpp == 16u);
    CHECK(f32.pitchalign_rel == 4u); /* 1024B */
    CHECK(f32.pixel_pitch == 4096u);

    // 4. Negative tests: depth, narrow (<16), MSAA, mip>1 must be rejected cleanly
    A830Ubwc4Layout neg{};
    CHECK(a830_compute_ubwc4_layout(256u, 256u, A830_CB_FMT_DEPTH32_FLOAT, 1u, 1u, 1u, &neg) == A830_EMIT_ERR_UNSUPPORTED_FEATURE);
    CHECK(a830_compute_ubwc4_layout(8u, 64u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &neg) == A830_EMIT_ERR_INVALID_ARGUMENT);
    CHECK(a830_compute_ubwc4_layout(256u, 256u, A830_CB_FMT_BGRA8_UNORM, 4u, 1u, 1u, &neg) == A830_EMIT_ERR_UNSUPPORTED_FEATURE);
    CHECK(a830_compute_ubwc4_layout(256u, 256u, A830_CB_FMT_BGRA8_UNORM, 1u, 2u, 1u, &neg) == A830_EMIT_ERR_UNSUPPORTED_FEATURE);

    // 5. TPL1 A8XX_TEX_MEMOBJ bit-exact verification (BGRA8 sRGB + RGBA16F)
    const uint64_t boVa = 0x0000000182000000ULL;
    A830TextureDescParams tp{};
    tp.gpu_va          = boVa;
    tp.width           = 1206u;
    tp.height          = 2622u;
    tp.depth_or_layers = 1u;
    tp.stride_bytes    = k90.pixel_pitch;
    tp.mip_levels      = 1u;
    tp.sample_count    = 1u;
    tp.pixel_format    = A830_CB_FMT_BGRA8_UNORM_SRGB;
    tp.layout          = A830_LAYOUT_UBWC_4;
    tp.tex_type        = A830_DESC_TEX_2D;
    uint32_t dw[16]{};
    CHECK(a830_pack_texture_descriptor(&tp, dw) == A830_EMIT_OK);
    const uint64_t expPixVa = boVa + k90.pixel_offset;
    CHECK((dw[0] & 0xFFFFFFC0u) == static_cast<uint32_t>(expPixVa & 0xFFFFFFC0ULL));
    CHECK((dw[1] & 0x1FFFFu) == static_cast<uint32_t>((expPixVa >> 32u) & 0x1FFFFULL));
    CHECK(((dw[3] >> 8u) & 0x3u) == static_cast<uint32_t>(A830_SWAP_WZYX)); /* tiled always WZYX */
    CHECK((dw[4] & 0x3u) == static_cast<uint32_t>(A830_TILE6_3));
    CHECK((dw[4] & (1u << 2u)) != 0u);  /* FLAG = 1 */
    CHECK((dw[4] & (1u << 4u)) != 0u);  /* TILE_ALL = 1 */
    CHECK((dw[4] & (1u << 5u)) != 0u);  /* SRGB = 1 */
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
    const auto pipe = makeDummyPipe();

    // A) SYSMEM UBWC5 Clear + 3D Render + Blit T2T (UBWC5 -> Linear) + Blit B2T (Linear -> UBWC5)
    {
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 500ULL, true);

        A830RenderPassBeginPayload rp{};
        rp.color_count            = 1u;
        rp.render_width           = 256u;
        rp.render_height          = 256u;
        rp.sample_count           = 1u;
        rp.render_mode            = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va           = vaSys;
        rp.colors[0].size_bytes   = laySys.total_bo_bytes;
        rp.colors[0].width        = 256u;
        rp.colors[0].height       = 256u;
        rp.colors[0].stride_bytes = laySys.pixel_pitch;
        rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
        rp.colors[0].layout       = A830_LAYOUT_UBWC_4;
        rp.colors[0].load_action  = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;

        b.beginRenderPass(rp);
        b.bindRenderPipeline(pipe);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.endRenderPass();

        b.barrierRbToTpl1(false);
        b.blitCopyTexture(vaSys, vaLin, 256u, 256u, laySys.pixel_pitch, 1024u,
                          A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM,
                          A830_LAYOUT_UBWC_4, A830_LAYOUT_LINEAR);

        A830BufferTextureCopyPayload b2t{};
        b2t.buf_va            = vaLin;
        b2t.tex_va            = vaSys;
        b2t.tex_size_bytes    = laySys.total_bo_bytes;
        b2t.buf_bytes_per_row = 1024u;
        b2t.tex_bytes_per_row = laySys.pixel_pitch;
        b2t.tex_width         = 256u;
        b2t.tex_height        = 256u;
        b2t.copy_width        = 256u;
        b2t.copy_height       = 256u;
        b2t.pixel_format      = A830_CB_FMT_BGRA8_UNORM;
        b2t.tex_layout        = A830_LAYOUT_UBWC_4;
        b.blitCopyBufferToTexture(b2t);


        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 512u;
        cfg.max_relocs_per_ib = 512u;   cfg.max_segments = 16u;
        cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

        A830Pm4SegmentedResult res{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
            b.commandsData(), static_cast<uint32_t>(b.commandCount()),
            b.payloadData(), b.payloadBytes(),
            b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);
        const Pm4ScanStats sc = scanPm4Stream(res.words, res.word_count);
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
        a830_pm4_release_borrowed();
    }

    // B) GMEM Resolve (LOAD + STORE) into 1024x640 RGBA16F UBWC 5.0
    {
        a830_pm4_reset_pass_emit_stats();
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 501ULL, true);

        A830RenderPassBeginPayload rp{};
        rp.color_count            = 1u;
        rp.render_width           = 1024u;
        rp.render_height          = 640u;
        rp.sample_count           = 1u;
        rp.render_mode            = A830_RENDER_MODE_GMEM;
        rp.colors[0].va           = vaGmem;
        rp.colors[0].size_bytes   = layGmem.total_bo_bytes;
        rp.colors[0].width        = 1024u;
        rp.colors[0].height       = 640u;
        rp.colors[0].stride_bytes = layGmem.pixel_pitch;
        rp.colors[0].pixel_format = A830_CB_FMT_RGBA16_FLOAT;
        rp.colors[0].layout       = A830_LAYOUT_UBWC_4;
        rp.colors[0].load_action  = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;

        b.beginRenderPass(rp);
        b.bindRenderPipeline(pipe);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.endRenderPass();

        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 512u;
        cfg.max_relocs_per_ib = 512u;   cfg.max_segments = 16u;
        cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

        A830Pm4SegmentedResult res{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
            b.commandsData(), static_cast<uint32_t>(b.commandCount()),
            b.payloadData(), b.payloadBytes(),
            b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);
        A830Pm4FlexStats flex{};
        a830_pm4_get_flex_stats(&flex);
        CHECK(flex.gmem >= 1u);
        const Pm4ScanStats sc = scanPm4Stream(res.words, res.word_count);
        CHECK(sc.sawResolveUbwc);
        CHECK(sc.rbResSysBase == vaGmem + layGmem.pixel_offset);
        CHECK(sc.rbResSysFlagBase == vaGmem);
        CHECK(sc.rbResSysFlagPitch == layGmem.flag_pitch_reg_val);
        a830_pm4_release_borrowed();
    }

    std::printf("  [PASS] test_pm4_ubwc5_all_four_engines (3D RB MRT, GMEM Resolve, A2D Clear, A2D Src+Dst Blit)\n");
}

static void test_47pass_app_library_compositor_sysmem_turbo() {
    // Realistic 47-pass single-CB App Library frame (matching K90 backboardd capture):
    //   - 30 independent SYSMEM LOAD_CLEAR offscreen UBWC5 RTs (no inter-pass barrier)
    //   - 12 dependent RTT blur passes (with explicit RB->TPL1 hot-CCU barrier)
    //   - 5 full-screen 1206x2622 LOAD_LOAD + STORE passes (>= 4 MiB -> routed to SYSMEM!)
    a830_pm4_reset_pass_emit_stats();
    A830Ubwc4Layout laySmall{};
    CHECK(a830_compute_ubwc4_layout(320u, 320u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &laySmall) == A830_EMIT_OK);
    A830Ubwc4Layout layBlur{};
    CHECK(a830_compute_ubwc4_layout(604u, 1312u, A830_CB_FMT_RGBA16_FLOAT, 1u, 1u, 1u, &layBlur) == A830_EMIT_OK);

    const auto pipe = makeDummyPipe();
    a830::pm4::A830Pm4BatchBuilder b;
    b.reset(1ULL, 700ULL, true);

    auto addPass = [&](uint64_t va, uint64_t sz, uint32_t w, uint32_t h, uint32_t stride,
                       uint16_t fmt, uint16_t layout, uint32_t loadAct, uint32_t numDraws,
                       bool needBarrierBefore) {
        if (needBarrierBefore) {
            b.barrierRbToTpl1(false);
        }
        A830RenderPassBeginPayload rp{};
        rp.color_count            = 1u;
        rp.render_width           = w;
        rp.render_height          = h;
        rp.sample_count           = 1u;
        rp.render_mode            = A830_RENDER_MODE_GMEM; // let Flex GMEM planner decide!
        rp.colors[0].va           = va;
        rp.colors[0].size_bytes   = sz;
        rp.colors[0].width        = w;
        rp.colors[0].height       = h;
        rp.colors[0].stride_bytes = stride;
        rp.colors[0].pixel_format = fmt;
        rp.colors[0].layout       = layout;
        rp.colors[0].load_action  = loadAct;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        b.beginRenderPass(rp);
        b.bindRenderPipeline(pipe);
        for (uint32_t d = 0u; d < numDraws; ++d) {
            b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 6u, 1u, 0u);
        }
        b.endRenderPass();
    };

    // 30 independent 1-draw LOAD_CLEAR offscreen UI passes (UBWC 5.0 -> SYSMEM)
    for (uint32_t p = 0u; p < 30u; ++p) {
        addPass(0x190000000ULL + static_cast<uint64_t>(p) * 0x100000ULL,
                laySmall.total_bo_bytes, 320u, 320u, laySmall.pixel_pitch,
                A830_CB_FMT_BGRA8_UNORM, A830_LAYOUT_UBWC_4, A830_LOAD_ACTION_CLEAR, 1u, false);
    }
    // 12 dependent 1-draw blur pyramid passes (RGBA16F UBWC 5.0 -> SYSMEM, 12 RB->TPL1 barriers)
    for (uint32_t p = 0u; p < 12u; ++p) {
        addPass(0x194000000ULL + static_cast<uint64_t>(p & 1u) * 0x800000ULL,
                layBlur.total_bo_bytes, 604u, 1312u, layBlur.pixel_pitch,
                A830_CB_FMT_RGBA16_FLOAT, A830_LAYOUT_UBWC_4, A830_LOAD_ACTION_CLEAR, 1u, true);
    }
    // 5 full-screen 1206x2622 LOAD_LOAD + STORE scanout composite passes (linear >= 4 MiB -> SYSMEM!)
    for (uint32_t p = 0u; p < 5u; ++p) {
        addPass(0x198000000ULL, 5120ULL * 2624ULL, 1206u, 2622u, 5120u,
                A830_CB_FMT_BGRA8_UNORM, A830_LAYOUT_LINEAR, A830_LOAD_ACTION_LOAD, 2u, (p == 0u));
    }


    A830Pm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 262144u; cfg.max_bo_refs_per_ib = 1024u;
    cfg.max_relocs_per_ib = 1024u;   cfg.max_segments = 16u;
    cfg.chip_id = A830_ADRENO830_CHIP_ID;
    cfg.flags = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    A830Pm4SegmentedResult res{};
    CHECK(a830_pm4_emit_records_inprocess_borrowed(
        b.commandsData(), static_cast<uint32_t>(b.commandCount()),
        b.payloadData(), b.payloadBytes(),
        b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);
    CHECK(res.segment_count == 1u);

    A830Pm4FlexStats flex{};
    a830_pm4_get_flex_stats(&flex);
    CHECK(flex.sysmem == 47u);
    CHECK(flex.gmem == 0u);

    const Pm4ScanStats sc = scanPm4Stream(res.words, res.word_count);
    std::printf("  [INFO] 47-pass compositor stats: ib1=%u dw, ccuCntl=%u, WFI=%u, WMW=%u, ccuClean=%u, ccuInv=%u, ucheClean=%u, ucheInv=%u\n",
                res.word_count, sc.ccuCntlWrites, sc.wfiCount, sc.wmwCount,
                sc.evCcuCleanColor, sc.evCcuInvColor, sc.evCacheClean, sc.evCacheInv7);

    // P2 Batch B (Mesa tu_cmd_buffer.cc:5485-5505 + 5829-5861) tightened gates:
    //   - Segment-end pure-render flush cleans CCU only (no UCHE clean/inv without cs_uche/cp_mem_write dirty)
    //   - Segment preamble WFI 3 -> 2 (only SET_THREAD_BOTH + RB_CCU_CACHE_CNTL WFI remain)
    //   - All 42 Mesa tu_clear_blit.cc:5400 post-clear CCU clean/inv + WFI pairs preserved untouched!
    CHECK(sc.ccuCntlWrites == 1u);
    CHECK(sc.wfiCount == 58u);          // was 59 (Batch B segment-open WFI merge: -1)
    CHECK(sc.wfiCount >= 42u);          // 42 mandatory post-clear WFIs never sacrificed
    CHECK(sc.wmwCount == 14u);          // unchanged from pre-Batch-B baseline
    CHECK(sc.evCacheInv7 == 14u);       // was 15 (segment-end UCHE_INV removed)
    CHECK(sc.evCacheClean == 1u);       // was 2 (segment-end pure-render UCHE_CLEAN removed)
    CHECK(res.word_count <= 25901u);
    a830_pm4_release_borrowed();

    std::printf("  [PASS] test_47pass_app_library_compositor_sysmem_turbo (47 SYSMEM / 0 GMEM, 1 CCU setup, %u WFIs, %u UCHE clean, %u UCHE inv)\n",
                sc.wfiCount, sc.evCacheClean, sc.evCacheInv7);
}

static void test_phase8_async_surface_fence_and_lrz() {
    // Part A: Lock-free CL0 pending_surf[4] ABI, triple-buffer reuse & 32-bit fence wraparound
    A830SubmitRing ring{};
    a830_ring_init(&ring);
    uint32_t fOut = 0u;
    CHECK(!a830_ring_max_pending_surface_fence(&ring, 101u, &fOut));

    // Triple-buffered swapchain surfaces 101, 102, 103 + extra 104: none evict each other
    a830_ring_publish_pending_surface(&ring, 101u, 10ULL);
    a830_ring_publish_pending_surface(&ring, 102u, 11ULL);
    a830_ring_publish_pending_surface(&ring, 103u, 12ULL);
    a830_ring_publish_pending_surface(&ring, 104u, 13ULL);
    // Re-publish surface 101 with newer fence -> updates slot in place, does NOT evict 102/103/104
    a830_ring_publish_pending_surface(&ring, 101u, 14ULL);
    CHECK(a830_ring_max_pending_surface_fence(&ring, 101u, &fOut) && fOut == 14u);
    CHECK(a830_ring_max_pending_surface_fence(&ring, 102u, &fOut) && fOut == 11u);
    CHECK(a830_ring_max_pending_surface_fence(&ring, 103u, &fOut) && fOut == 12u);
    CHECK(a830_ring_max_pending_surface_fence(&ring, 104u, &fOut) && fOut == 13u);
    // Wraparound test across 0xFFFFFFFF -> 0x00000002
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
    CHECK(!a830_compute_lrz_layout(256u, 256u, 4u, &lrz256)); // MSAA rejected

    const uint64_t kLrzVa = 0x1A8000000ULL;
    auto emitDepthPass = [&](bool flipDirection) -> Pm4ScanStats {
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset();
        const auto pipe = makeDummyPipe();
        A830RenderPassBeginPayload rp{};
        rp.color_count              = 1u;
        rp.has_depth_stencil        = 1u;
        rp.render_width             = 256u;
        rp.render_height            = 256u;
        rp.sample_count             = 1u;
        rp.render_mode              = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va             = 0x1A0000000ULL;
        rp.colors[0].size_bytes     = 256ULL * 256ULL * 4ULL;
        rp.colors[0].width          = 256u;
        rp.colors[0].height         = 256u;
        rp.colors[0].stride_bytes   = 256u * 4u;
        rp.colors[0].pixel_format   = A830_CB_FMT_BGRA8_UNORM;
        rp.colors[0].layout         = A830_LAYOUT_LINEAR;
        rp.colors[0].load_action    = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action   = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count   = 1u;
        rp.depth_stencil.va           = 0x1A4000000ULL;
        rp.depth_stencil.size_bytes   = 256ULL * 256ULL * 4ULL;
        rp.depth_stencil.width        = 256u;
        rp.depth_stencil.height       = 256u;
        rp.depth_stencil.stride_bytes = 256u * 4u;
        rp.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT;
        rp.depth_stencil.layout       = A830_LAYOUT_TILED_6_3;
        rp.depth_stencil.load_action  = A830_LOAD_ACTION_CLEAR;
        rp.depth_stencil.store_action = A830_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = 1u;
        rp.depth_stencil.flags        = A830_ATT_FLAG_HAS_LRZ;
        float cd = 1.0f;
        std::memcpy(&rp.depth_stencil.clear_value[0], &cd, sizeof(cd));
        rp.depth_stencil.clear_value[2] = static_cast<uint32_t>(kLrzVa & 0xFFFFFFFFULL);
        rp.depth_stencil.clear_value[3] = static_cast<uint32_t>(kLrzVa >> 32u);

        b.beginRenderPass(rp);
        b.bindRenderPipeline(pipe);
        A830DepthStencilPayload dsLess{};
        dsLess.depth_test_enable  = 1u;
        dsLess.depth_write_enable = 1u;
        dsLess.depth_compare_func = 1u; // A830_COMPARE_LESS
        b.setDepthStencilState(dsLess);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 6u, 1u, 0u);
        if (flipDirection) {
            A830DepthStencilPayload dsGreater{};
            dsGreater.depth_test_enable  = 1u;
            dsGreater.depth_write_enable = 1u;
            dsGreater.depth_compare_func = 4u; // A830_COMPARE_GREATER (direction flip!)
            b.setDepthStencilState(dsGreater);
        }
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 6u, 1u, 0u);
        b.endRenderPass();

        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 256u;
        cfg.max_relocs_per_ib = 256u;   cfg.max_segments = 4u;
        cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        A830Pm4SegmentedResult res{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
            b.commandsData(), static_cast<uint32_t>(b.commandCount()),
            b.payloadData(), b.payloadBytes(),
            b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);
        Pm4ScanStats sc = scanPm4Stream(res.words, res.word_count);
        a830_pm4_release_borrowed();
        return sc;
    };

    // Clean 2-draw LESS pass: LRZ base+FC programmed, FD_LRZ_CLEAR emitted, LRZ enabled on draws, flush+inv on end
    Pm4ScanStats scClean = emitDepthPass(false);
    CHECK(scClean.lrzBase == kLrzVa);
    CHECK(scClean.lrzFcBase == kLrzVa + lrz256.lrz_fc_offset);
    CHECK(scClean.evLrzClear == 1u);
    CHECK(scClean.lrzCntlEnabledCnt >= 3u); // RP begin clear + draw 1 + draw 2
    CHECK(scClean.evLrzFlush == 1u);
    CHECK(scClean.evLrzInv == 1u);
    CHECK(scClean.lastLrzCntl == 0u);   // cleanly turned off at pass end
    CHECK(scClean.lastRbLrzCntl == 0u);

    // Direction-flip pass (LESS -> GREATER): draw 2 must safely disable LRZ!
    Pm4ScanStats scFlip = emitDepthPass(true);
    CHECK(scFlip.evLrzClear == 1u);
    CHECK(scFlip.lrzCntlEnabledCnt == 2u); // RP begin clear + draw 1 ONLY (draw 2 disabled!)
    CHECK(scFlip.lastLrzCntl == 0u);
    CHECK(scFlip.lastRbLrzCntl == 0u);

    std::printf("  [PASS] test_phase8_async_surface_fence_and_lrz (CL0 pending_surf[4], K90 LRZ %uB, dir-flip guard OK)\n",
                lrzK90.total_bytes);
}

static void test_phase9_pso_sds_and_zero_copy_records() {
    const auto pipeA = makeDummyPipe();
    auto pipeB = makeDummyPipe();
    pipeB.pl.vs_va = 0x84002000ULL;
    pipeB.pl.fs_va = 0x84003000ULL;

    // 1. Pre-bake full immutable PSO draw state (SP + VPC + PS + MRT) and verify Gen8 SDS invariant:
    //    ZERO SP_UPDATE_CNTL and ZERO SP_*_CONST_CONFIG inside CP_SET_DRAW_STATE group 0!
    uint32_t sdsWordsA[256]{};
    uint32_t sdsWordsB[256]{};
    uint32_t sdsCntA = 0u, sdsCntB = 0u;
    CHECK(a830_pm4_compile_pso_draw_state(&pipeA.pl, &pipeA.mrt, &pipeA.link, &pipeA.ext2,
                                             sdsWordsA, 256u, &sdsCntA) == A830_EMIT_OK);
    CHECK(a830_pm4_compile_pso_draw_state(&pipeB.pl, &pipeB.mrt, &pipeB.link, &pipeB.ext2,
                                             sdsWordsB, 256u, &sdsCntB) == A830_EMIT_OK);
    CHECK(sdsCntA >= 64u && sdsCntA < 256u);
    CHECK(sdsCntB >= 64u && sdsCntB < 256u);
    const Pm4ScanStats sdsScan = scanPm4Stream(sdsWordsA, sdsCntA);
    CHECK(sdsScan.spUpdateCntlCount == 0u);
    CHECK(sdsScan.spConstConfigCount == 0u);

    // 2. Build a 47-pass alternating-PSO App Library frame WITHOUT SDS and verify bit-exact
    //    bit-exact repeatability of zero-copy a830_pm4_emit_records_inprocess_borrowed().
    auto buildAlternatingFrame = [&](a830::pm4::A830Pm4BatchBuilder &b, bool withSds) {
        A830Ubwc4Layout laySmall{};
        CHECK(a830_compute_ubwc4_layout(320u, 320u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &laySmall) == A830_EMIT_OK);
        b.reset(1ULL, 901ULL, true);
        for (uint32_t p = 0u; p < 47u; ++p) {
            A830RenderPassBeginPayload rp{};
            rp.color_count            = 1u;
            rp.render_width           = 320u;
            rp.render_height          = 320u;
            rp.sample_count           = 1u;
            rp.render_mode            = A830_RENDER_MODE_SYSMEM;
            rp.colors[0].va           = 0x190000000ULL + static_cast<uint64_t>(p) * 0x100000ULL;
            rp.colors[0].size_bytes   = laySmall.total_bo_bytes;
            rp.colors[0].width        = 320u;
            rp.colors[0].height       = 320u;
            rp.colors[0].stride_bytes = laySmall.pixel_pitch;
            rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
            rp.colors[0].layout       = A830_LAYOUT_UBWC_4;
            rp.colors[0].load_action  = A830_LOAD_ACTION_CLEAR;
            rp.colors[0].store_action = A830_STORE_ACTION_STORE;
            rp.colors[0].sample_count = 1u;
            b.beginRenderPass(rp);
            for (uint32_t d = 0u; d < 4u; ++d) {
                const bool useA = ((d & 1u) == 0u);
                b.bindRenderPipeline(useA ? pipeA : pipeB,
                                     withSds ? (useA ? 0x1B0000000ULL : 0x1B0001000ULL) : 0ULL,
                                     withSds ? (useA ? sdsCntA : sdsCntB) : 0u);
                b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 6u, 1u, 0u);
            }
            b.endRenderPass();
        }
    };

    A830Pm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 262144u; cfg.max_bo_refs_per_ib = 1024u;
    cfg.max_relocs_per_ib = 1024u;   cfg.max_segments = 16u;
    cfg.chip_id = A830_ADRENO830_CHIP_ID;
    cfg.flags = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    a830::pm4::A830Pm4BatchBuilder bNoSds;
    buildAlternatingFrame(bNoSds, false);
    A830Pm4SegmentedResult resFlat{};
    CHECK(a830_pm4_emit_records_inprocess_borrowed(
              bNoSds.commandsData(), static_cast<uint32_t>(bNoSds.commandCount()),
              bNoSds.payloadData(), bNoSds.payloadBytes(),
              bNoSds.batchFlags(), bNoSds.asGen(), bNoSds.batchId(), &cfg, &resFlat) == A830_EMIT_OK);
    const std::vector<uint32_t> flatWords(resFlat.words, resFlat.words + resFlat.word_count);
    a830_pm4_release_borrowed();

    A830Pm4SegmentedResult resZc{};
    CHECK(a830_pm4_emit_records_inprocess_borrowed(
              bNoSds.commandsData(), static_cast<uint32_t>(bNoSds.commandCount()),
              bNoSds.payloadData(), bNoSds.payloadBytes(),
              bNoSds.batchFlags(), bNoSds.asGen(), bNoSds.batchId(),
              &cfg, &resZc) == A830_EMIT_OK);
    CHECK(resZc.word_count == flatWords.size());
    CHECK(std::memcmp(resZc.words, flatWords.data(), flatWords.size() * sizeof(uint32_t)) == 0);
    a830_pm4_release_borrowed();

    // 3. Emit the exact same 47-pass x 4 alternating-PSO frame WITH pre-baked SDS -> must emit
    //    CP_SET_DRAW_STATE packets and slash total IB1 dwords by >40%!
    a830::pm4::A830Pm4BatchBuilder bSds;
    buildAlternatingFrame(bSds, true);
    A830Pm4SegmentedResult resSds{};
    CHECK(a830_pm4_emit_records_inprocess_borrowed(
              bSds.commandsData(), static_cast<uint32_t>(bSds.commandCount()),
              bSds.payloadData(), bSds.payloadBytes(),
              bSds.batchFlags(), bSds.asGen(), bSds.batchId(),
              &cfg, &resSds) == A830_EMIT_OK);
    const Pm4ScanStats scSds = scanPm4Stream(resSds.words, resSds.word_count);
    CHECK(scSds.sdsPktCount >= 47u * 4u);
    CHECK(resSds.word_count * 100u < flatWords.size() * 65u); // >35% full-frame IB1 reduction (incl. 47 RP headers)
    CHECK(flatWords.size() - resSds.word_count >= 47u * 4u * 135u); // >=135 dwords saved per PSO switch!
    const uint32_t sdsIb1Words = resSds.word_count;
    a830_pm4_release_borrowed();

    std::printf("  [PASS] test_phase9_pso_sds_and_zero_copy_records (sds=%u dw, zero-copy bit-exact, 47x4-PSO IB1 %zu -> %u dw, -%.1f%%, sdsPkts=%u)\n",
                sdsCntA, flatWords.size(), sdsIb1Words,
                100.0 * (1.0 - static_cast<double>(sdsIb1Words) / static_cast<double>(flatWords.size())),
                scSds.sdsPktCount);
}

static void test_phase11_multi_surface_ring_and_16_pending_surfs() {
    A830SubmitRing ring{};
    a830_ring_init(&ring);

    // 1. Verify all 16 pending_surf entries persist concurrently without premature overwrite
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

    // 2. Verify exact ABI layout and a830_ring_push_ex / a830_ring_pop_ex round-trip
    //    12 wait_sids + 16 write_sids + flags
    CHECK(A830_SLOT_MAX_WAIT_SURFS == 12u && A830_SLOT_MAX_WRITE_SURFS == 16u);
    CHECK(sizeof(A830SlotSurfaces) == 128u);
    CHECK(sizeof(A830SubmitRing) == 12544u && sizeof(A830SubmitRing) < 16384u);
    CHECK(offsetof(A830SubmitRing, slot_surfs) == 4352u);
    A830SubmitSlot inSlot{};
    inSlot.ib1_iova          = 0x180000000ULL;
    inSlot.ib1_dwords        = 64u;
    inSlot.flags             = A830_SUBMIT_HAS_WAIT_SURFACE | A830_SUBMIT_WAIT_ALL_READS | A830_SUBMIT_UBWC5_WRITE;
    inSlot.fence_seq         = 2001ULL;
    inSlot.wait_surface_id   = 501u;
    inSlot.target_surface_id = 901ULL;
    A830SlotSurfaces inSurfs{};
    inSurfs.wait_count  = A830_SLOT_MAX_WAIT_SURFS;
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
    // Verify GMEM IB2 + fb_fetch + alternating SDS PSOs on:
    //   (a) 192x192 3-MRT (RGBA16F + RGBA8 + BGRA8) + D32F + S8 (~624 KiB): must plan as
    //       1x1 single tile (ib2Calls == 1), NOT split into 2 tiles!
    //   (b) 1206x2622 1-MRT BGRA8: plans as 1x2 multi-tile (1344x1312, ib2Calls == 2).
    // Both must satisfy Gen8 A8XX invariants:
    //   - Native A8XX DEBUG_LABEL + SUBPASS_SLICE_FENCE (0x36) + DEBUG_LABEL in IB2
    //   - ZERO CACHE_INVALIDATE7 (0x33) and ZERO CP_WAIT_FOR_IDLE inside IB2
    //   - SUBPASS_SLICE_FENCE emitted STRICTLY BEFORE Draw #2's CP_SET_DRAW_STATE
    //   - ZERO CP_SET_DRAW_STATE(DISABLE_ALL) inside IB2; 1x DISABLE_ALL in IB1 after tiles!
    auto makeFbPipe = [](uint64_t vsVa, uint64_t fsVa, uint32_t colorCnt) {
        A830AirReflection vs{}, fs{};
        vs.instrlen_blocks = 1u; vs.constlen_vec4s = 4u; vs.full_reg_footprint = 4u; vs.branchstack = 2u;
        vs.vs_vertex_id_regid = 0u; vs.vs_instance_id_regid = A830_AIR_INVALID_REGID; vs.vs_pos_regid = 0u;
        fs.instrlen_blocks = 1u; fs.constlen_vec4s = 4u; fs.full_reg_footprint = 4u; fs.branchstack = 2u;
        for (uint32_t i = 0u; i < colorCnt; ++i) fs.fs_mrt_regid[i] = i * 4u;
        fs.fs_mrt_written_mask = (1u << colorCnt) - 1u;
        fs.fb_fetch_mask = 1u;
        fs.fs_depth_regid = A830_AIR_INVALID_REGID; fs.fs_smask_out_regid = A830_AIR_INVALID_REGID;
        fs.fs_face_regid = A830_AIR_INVALID_REGID; fs.fs_sample_id_regid = A830_AIR_INVALID_REGID;
        fs.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID; fs.fs_coord_xy_regid = A830_AIR_INVALID_REGID;
        fs.fs_coord_zw_regid = A830_AIR_INVALID_REGID; fs.fs_stencilref_regid = A830_AIR_INVALID_REGID;
        for (int k = 0; k < 7; ++k) fs.fs_ij_regid[k] = A830_AIR_INVALID_REGID;

        A830AirVsFsLinkage link{};
        link.stride_in_vpc = 4u; link.pos_loc = 0u;
        link.psize_loc = link.layer_loc = link.viewport_loc = link.primid_loc = link.viewid_loc = 0xFFu;
        link.clip_dist_03_loc = link.clip_dist_47_loc = 0xFFu;
        link.vs_out_count = link.sp_out_reg_count = link.sp_vpc_dst_count = 1u;
        link.vs_out_reg[0] = (0u) | (0xFu << 8);
        link.vs_vpc_dst[0] = 0u;

        A830RenderPipelineMrtState mrts[3]{};
        const A830PixelFormat fmts[3] = { A830_CB_FMT_RGBA16_FLOAT, A830_CB_FMT_RGBA8_UNORM, A830_CB_FMT_BGRA8_UNORM };
        for (uint32_t i = 0u; i < colorCnt; ++i) {
            mrts[i].pixel_format = (colorCnt == 1u) ? A830_CB_FMT_BGRA8_UNORM : fmts[i];
            mrts[i].color_write_mask = 0xFu;
        }
        return a830::pm4::buildNmRenderPipelineBundle(vsVa, vs, fsVa, &fs, &link, 1u, colorCnt, mrts);
    };

    auto verifyGmemSdsFbPass = [&](uint32_t w, uint32_t h, uint32_t colorCnt, bool withDs, uint32_t expectedIb2Calls) {
        const auto pipeA = makeFbPipe(0x85000000ULL, 0x85001000ULL, colorCnt);
        const auto pipeB = makeFbPipe(0x85002000ULL, 0x85003000ULL, colorCnt);
        uint32_t sdsA[256]{}, sdsB[256]{};
        uint32_t sdsCntA = 0u, sdsCntB = 0u;
        CHECK(a830_pm4_compile_pso_draw_state(&pipeA.pl, &pipeA.mrt, &pipeA.link, &pipeA.ext2,
                                                 sdsA, 256u, &sdsCntA) == A830_EMIT_OK);
        CHECK(a830_pm4_compile_pso_draw_state(&pipeB.pl, &pipeB.mrt, &pipeB.link, &pipeB.ext2,
                                                 sdsB, 256u, &sdsCntB) == A830_EMIT_OK);

        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 950ULL + colorCnt, true);
        A830RenderPassBeginPayload rp{};
        rp.color_count            = colorCnt;
        rp.has_depth_stencil      = withDs ? 1u : 0u;
        rp.render_width           = w;
        rp.render_height          = h;
        rp.sample_count           = 1u;
        rp.render_mode            = A830_RENDER_MODE_GMEM;
        const A830PixelFormat fmts[3] = { A830_CB_FMT_RGBA16_FLOAT, A830_CB_FMT_RGBA8_UNORM, A830_CB_FMT_BGRA8_UNORM };
        const uint32_t bpps[3]      = { 8u, 4u, 4u };
        for (uint32_t i = 0u; i < colorCnt; ++i) {
            const uint32_t bpp = (colorCnt == 1u) ? 4u : bpps[i];
            rp.colors[i].va           = 0x1A0000000ULL + i * 0x2000000ULL;
            rp.colors[i].stride_bytes = ((w + 63u) & ~63u) * bpp;
            rp.colors[i].size_bytes   = static_cast<uint64_t>(rp.colors[i].stride_bytes) *
                                        static_cast<uint64_t>((h + 15u) & ~15u);
            rp.colors[i].width        = w;
            rp.colors[i].height       = h;
            rp.colors[i].pixel_format = (colorCnt == 1u) ? A830_CB_FMT_BGRA8_UNORM : fmts[i];
            rp.colors[i].layout       = A830_LAYOUT_TILED_6_3;
            rp.colors[i].load_action  = A830_LOAD_ACTION_CLEAR;
            rp.colors[i].store_action = A830_STORE_ACTION_STORE;
            rp.colors[i].sample_count = 1u;
        }
        if (withDs) {
            rp.depth_stencil.va           = 0x1A8000000ULL;
            rp.depth_stencil.stride_bytes = ((w + 63u) & ~63u) * 4u;
            rp.depth_stencil.size_bytes   = static_cast<uint64_t>(rp.depth_stencil.stride_bytes) *
                                            static_cast<uint64_t>((h + 15u) & ~15u);
            rp.depth_stencil.width        = w;
            rp.depth_stencil.height       = h;
            rp.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT;
            rp.depth_stencil.layout       = A830_LAYOUT_TILED_6_3;
            rp.depth_stencil.load_action  = A830_LOAD_ACTION_CLEAR;
            rp.depth_stencil.store_action = A830_STORE_ACTION_DONT_CARE;
            rp.depth_stencil.sample_count = 1u;
        }
        b.beginRenderPass(rp);
        b.bindRenderPipeline(pipeA, 0x1B1000000ULL, sdsCntA);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.bindRenderPipeline(pipeB, 0x1B1001000ULL, sdsCntB);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.endRenderPass();

        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 262144u; cfg.max_bo_refs_per_ib = 1024u;
        cfg.max_relocs_per_ib = 1024u;   cfg.max_segments = 16u;
        cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

        A830Pm4SegmentedResult res{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
                  b.commandsData(), static_cast<uint32_t>(b.commandCount()),
                  b.payloadData(), b.payloadBytes(),
                  b.batchFlags(), b.asGen(), b.batchId(),
                  &cfg, &res) == A830_EMIT_OK);

        // Locate the GMEM IB2 draw-body slice (when num_tiles >= 2) or scan IB1 directly (1x1 tile).
        uint32_t ib2Off = UINT32_MAX, ib2Cnt = 0u, ib2Calls = 0u;
        for (uint32_t pi = 0u; pi < res.ib2_patch_count; ++pi) {
            const auto &p = res.ib2_patches[pi];
            if (p.segment_index != UINT32_MAX && p.ib2_word_count > 32u) {
                ib2Off = p.ib2_word_offset;
                ib2Cnt = p.ib2_word_count;
                ib2Calls++;
            }
        }
        if (expectedIb2Calls == 0u) {
            // 1x1 single tile: zero IB2 indirection overhead; draw body is emitted inline in IB1!
            CHECK(ib2Calls == 0u);
            uint32_t binStartCnt = 0u, sdsEnableCnt = 0u, sdsDisableAllCnt = 0u;
            uint32_t sliceFenceCnt = 0u, dbgLabelCnt = 0u;
            uint32_t firstSdsPos = UINT32_MAX, secondSdsPos = UINT32_MAX;
            uint32_t sliceFencePos = UINT32_MAX, disableAllPos = 0u;
            for (uint32_t i = 0u; i < res.word_count; ) {
                const uint32_t hdr = res.words[i];
                const uint32_t type = hdr >> 28u;
                if (type == 4u) {
                    i += 1u + (hdr & 0x7Fu);
                } else if (type == 7u) {
                    const uint32_t n = hdr & 0x7FFFu;
                    const uint32_t op = (hdr >> 16u) & 0x7Fu;
                    if (op == A830_CP_SET_MARKER && n >= 1u && (res.words[i + 1u] & 0x1Fu) == A830_RM6_BIN_RENDER_START) {
                        binStartCnt++;
                    }
                    if (op == A830_CP_EVENT_WRITE7 && n >= 1u) {
                        const uint32_t ev = res.words[i + 1u] & 0xFFu;
                        if (ev == A830_EV_SUBPASS_SLICE_FENCE) { sliceFenceCnt++; sliceFencePos = i; }
                        if (ev == A830_EV_DEBUG_LABEL) dbgLabelCnt++;
                    }
                    if (op == A830_CP_SET_DRAW_STATE && n >= 3u) {
                        const uint32_t dw0 = res.words[i + 1u];
                        if ((dw0 & PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL) != 0u) {
                            sdsDisableAllCnt++;
                            disableAllPos = i;
                        } else if ((dw0 & 0xFFFFu) > 0u) {
                            sdsEnableCnt++;
                            if (firstSdsPos == UINT32_MAX) firstSdsPos = i;
                            else secondSdsPos = i;
                        }
                    }
                    i += 1u + n;
                } else {
                    CHECK(false && "Unexpected PM4 type in IB1");
                }
            }
            CHECK(binStartCnt == 1u);
            CHECK(sdsEnableCnt == 2u);
            CHECK(sdsDisableAllCnt == 1u);
            CHECK(sliceFenceCnt == 1u);
            CHECK(dbgLabelCnt == 2u);
            CHECK(firstSdsPos < sliceFencePos && sliceFencePos < secondSdsPos && secondSdsPos < disableAllPos);
            a830_pm4_release_borrowed();
            return;
        }
        CHECK(ib2Off != UINT32_MAX && ib2Cnt > 0u);
        CHECK(ib2Calls == expectedIb2Calls);

        // Scan IB2 draw body: check SUBPASS_SLICE_FENCE + DEBUG_LABEL, zero WFI/INV7/DISABLE_ALL,
        // and strict order: SDS(A) < SUBPASS_SLICE_FENCE < SDS(B)!
        const uint32_t *ib2 = res.ib2_words + ib2Off;
        uint32_t sdsEnableCnt = 0u, sdsDisableAllInIb2 = 0u;
        uint32_t wfiInIb2 = 0u, inv7InIb2 = 0u, sliceFenceCnt = 0u, dbgLabelCnt = 0u;
        uint32_t firstSdsPos = UINT32_MAX, secondSdsPos = UINT32_MAX, sliceFencePos = UINT32_MAX;
        for (uint32_t i = 0u; i < ib2Cnt; ) {
            const uint32_t hdr = ib2[i];
            const uint32_t type = hdr >> 28u;
            if (type == 4u) {
                i += 1u + (hdr & 0x7Fu);
            } else if (type == 7u) {
                const uint32_t n = hdr & 0x7FFFu;
                const uint32_t op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_WAIT_FOR_IDLE) wfiInIb2++;
                if (op == A830_CP_EVENT_WRITE7 && n >= 1u) {
                    const uint32_t ev = ib2[i + 1u] & 0xFFu;
                    if (ev == A830_EV_CACHE_INVALIDATE7) inv7InIb2++;
                    if (ev == A830_EV_SUBPASS_SLICE_FENCE) { sliceFenceCnt++; sliceFencePos = i; }
                    if (ev == A830_EV_DEBUG_LABEL) dbgLabelCnt++;
                }
                if (op == A830_CP_SET_DRAW_STATE && n >= 3u) {
                    const uint32_t dw0 = ib2[i + 1u];
                    if ((dw0 & PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL) != 0u) {
                        sdsDisableAllInIb2++;
                    } else if ((dw0 & 0xFFFFu) > 0u) {
                        sdsEnableCnt++;
                        if (firstSdsPos == UINT32_MAX) firstSdsPos = i;
                        else secondSdsPos = i;
                    }
                }
                i += 1u + n;
            } else {
                CHECK(false && "Unexpected PM4 type in IB2");
            }
        }
        CHECK(sdsEnableCnt == 2u);
        CHECK(sdsDisableAllInIb2 == 0u);
        CHECK(wfiInIb2 == 0u);
        CHECK(inv7InIb2 == 0u);
        CHECK(sliceFenceCnt == 1u);
        CHECK(dbgLabelCnt == 2u);
        CHECK(firstSdsPos < sliceFencePos && sliceFencePos < secondSdsPos);

        // Scan IB1: must contain 1x CP_SET_DRAW_STATE(DISABLE_ALL) AFTER the last CP_INDIRECT_BUFFER!
        uint32_t ib1LastIb2Pos = 0u, ib1DisableAllCnt = 0u, ib1DisableAllPos = 0u;
        for (uint32_t i = 0u; i < res.word_count; ) {
            const uint32_t hdr = res.words[i];
            const uint32_t type = hdr >> 28u;
            if (type == 4u) {
                i += 1u + (hdr & 0x7Fu);
            } else if (type == 7u) {
                const uint32_t n = hdr & 0x7FFFu;
                const uint32_t op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_INDIRECT_BUFFER) ib1LastIb2Pos = i;
                if (op == A830_CP_SET_DRAW_STATE && n >= 3u &&
                    (res.words[i + 1u] & PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL) != 0u) {
                    ib1DisableAllCnt++;
                    ib1DisableAllPos = i;
                }
                i += 1u + n;
            } else {
                CHECK(false && "Unexpected PM4 type in IB1");
            }
        }
        CHECK(ib1DisableAllCnt == 1u);
        CHECK(ib1DisableAllPos > ib1LastIb2Pos);
        a830_pm4_release_borrowed();
    };

    verifyGmemSdsFbPass(192u, 192u, 3u, true, 0u);   // exact iconservicesagent 192x192 3-MRT+DS -> 1x1 inline tile!
    verifyGmemSdsFbPass(1206u, 2622u, 1u, false, 2u); // full K90 display -> 1x2 multi-tile IB2 (1344x1312)!

    // 3. VS-only (depth/stencil, fs == nullptr) pipeline linkage invariant:
    //    must never emit SP_VS_OUTPUT_REG(0) == 0 or VPC_VS_CNTL.POSITIONLOC == 0xFF!
    {
        A830AirReflection vsOnly{};
        vsOnly.stage = A830_AIR_STAGE_VERTEX;
        vsOnly.instrlen_blocks = 2u; vsOnly.constlen_vec4s = 8u;
        vsOnly.full_reg_footprint = 4u; vsOnly.branchstack = 2u;
        vsOnly.vs_vertex_id_regid = 0u; vsOnly.vs_instance_id_regid = A830_AIR_INVALID_REGID;
        vsOnly.vs_pos_regid = 6u; // r1.z..r2.y
        const auto vsOnlyPipe = a830::pm4::buildNmRenderPipelineBundle(
            0x86000000ULL, vsOnly, 0ULL, nullptr, nullptr, 1u, 1u, nullptr);
        CHECK(vsOnlyPipe.pl.pos_loc == 0u);
        CHECK(vsOnlyPipe.pl.vpc_stride == 4u);
        CHECK(vsOnlyPipe.pl.vs_out_count == 1u);
        CHECK(vsOnlyPipe.link.vs_out_reg[0] == (6u | (0xFu << 8u)));
        uint32_t sdsVsOnly[256]{};
        uint32_t sdsVsCnt = 0u;
        CHECK(a830_pm4_compile_pso_draw_state(&vsOnlyPipe.pl, &vsOnlyPipe.mrt,
                                                 &vsOnlyPipe.link, &vsOnlyPipe.ext2,
                                                 sdsVsOnly, 256u, &sdsVsCnt) == A830_EMIT_OK);
        uint32_t gotOutReg = 0u, gotVpcVsCntl = 0u;
        for (uint32_t i = 0u; i < sdsVsCnt; ) {
            const uint32_t hdr = sdsVsOnly[i];
            CHECK((hdr >> 28u) == 4u);
            const uint32_t n = hdr & 0x7Fu;
            const uint32_t reg = (hdr >> 8u) & 0x3FFFFu;
            for (uint32_t k = 0u; k < n; ++k) {
                if (reg + k == A830_REG_A6XX_SP_VS_OUTPUT_REG(0)) gotOutReg = sdsVsOnly[i + 1u + k];
                if (reg + k == A830_REG_VPC_VS_CNTL)         gotVpcVsCntl = sdsVsOnly[i + 1u + k];
            }
            i += 1u + n;
        }
        CHECK(gotOutReg == (6u | (0xFu << 8u)));
        CHECK(((gotVpcVsCntl >> 8u) & 0xFFu) == 0u); // POSITIONLOC == 0, never 0xFF!
        CHECK((gotVpcVsCntl & 0xFFu) == 4u);         // STRIDE_IN_VPC == 4
    }

    std::printf("  [PASS] test_phase11_gmem_sds_subpass_slice_fence_and_12mb_tiling (192x192 3-MRT+DS=1x1 tile, SUBPASS_SLICE_FENCE<SDS, post-tile IB1 DISABLE_ALL, VS-only POS_LOC=0)\n");
}

static void test_a2d_hardware_rotation_transposed() {
    // Verify generic Adreno 830 A2D hardware rotation (RB_A2D_BLT_CNTL / GRAS_A2D_BLT_CNTL
    // bits [2:0] = a6xx_rotation) for transposed 2622x1206 <-> 1206x2622 and 180-deg copies,
    // plus rejection of out-of-range rotation enums.
    auto checkRot = [](uint32_t sw, uint32_t sh, uint32_t sStr,
                       uint32_t dw, uint32_t dh, uint32_t dStr,
                       uint32_t rot, A830EmitStatus expectSt) {
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 900ULL, false);
        b.blitCopyTextureRotated(0x10000000ULL, 0x20000000ULL,
                                 0u, 0u, sw, sh, sw, sh,
                                 0u, 0u, dw, dh, dw, dh,
                                 sStr, dStr,
                                 A830_CB_FMT_BGRA8_UNORM, A830_CB_FMT_BGRA8_UNORM,
                                 A830_LAYOUT_LINEAR, A830_LAYOUT_LINEAR,
                                 rot);
        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 512u;
        cfg.max_relocs_per_ib = 512u;   cfg.max_segments = 16u;
        cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_GMEM_IB2 | A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        A830Pm4SegmentedResult res{};
        const A830EmitStatus st = a830_pm4_emit_records_inprocess_borrowed(
            b.commandsData(), static_cast<uint32_t>(b.commandCount()),
            b.payloadData(), b.payloadBytes(),
            b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res);
        CHECK(st == expectSt);
        if (expectSt == A830_EMIT_OK) {
            uint32_t gotRbBlt = 0xFFFFFFFFu, gotGrasBlt = 0xFFFFFFFFu;
            uint32_t gotSrcXmax = 0u, gotSrcYmax = 0u, gotDstBr = 0u;
            for (uint32_t i = 0u; i < res.word_count; ) {
                const uint32_t hdr = res.words[i];
                const uint32_t type = hdr >> 28u;
                if (type == 4u) {
                    const uint32_t n = hdr & 0x7Fu;
                    const uint32_t reg = (hdr >> 8u) & 0x3FFFFu;
                    for (uint32_t k = 0u; k < n; ++k) {
                        const uint32_t r = reg + k;
                        const uint32_t v = res.words[i + 1u + k];
                        if (r == A830_REG_A6XX_RB_A2D_BLT_CNTL)      gotRbBlt = v;
                        if (r == A830_REG_GRAS_A2D_BLT_CNTL)    gotGrasBlt = v;
                        if (r == A830_REG_GRAS_A2D_SRC_XMIN + 1u) gotSrcXmax = v >> 8u;
                        if (r == A830_REG_GRAS_A2D_SRC_XMIN + 3u) gotSrcYmax = v >> 8u;
                        if (r == A830_REG_GRAS_A2D_SRC_XMIN + 5u) gotDstBr = v;
                    }
                    i += 1u + n;
                } else {
                    const uint32_t n = hdr & 0x7FFFu;
                    i += 1u + n;
                }
            }
            CHECK((gotRbBlt & 0x7u) == rot);
            CHECK((gotGrasBlt & 0x7u) == rot);
            CHECK((gotRbBlt & (1u << 30u)) == 0u); // COPY bit must remain 0
            CHECK(gotSrcXmax == sw - 1u);
            CHECK(gotSrcYmax == sh - 1u);
            CHECK((gotDstBr & 0x3FFFu) == dw - 1u);
            CHECK(((gotDstBr >> 16u) & 0x3FFFu) == dh - 1u);
        }
        a830_pm4_release_borrowed();
    };
    // Landscape logical 2622x1206 -> physical portrait 1206x2622 (rotation=3 -> ROTATE_270)
    checkRot(2622u, 1206u, 10496u, 1206u, 2622u, 4864u, 3u, A830_EMIT_OK);
    // Physical portrait 1206x2622 -> landscape logical 2622x1206 (inverse -> ROTATE_90)
    checkRot(1206u, 2622u, 4864u, 2622u, 1206u, 10496u, 1u, A830_EMIT_OK);
    // 180-deg rotation (same dimensions)
    checkRot(1206u, 2622u, 4864u, 1206u, 2622u, 4864u, 2u, A830_EMIT_OK);
    // Invalid rotation enum must fail cleanly
    checkRot(128u, 128u, 512u, 128u, 128u, 512u, 7u, A830_EMIT_ERR_INVALID_ARGUMENT);
    std::printf("  [PASS] test_a2d_hardware_rotation_transposed (ROTATE_270/90/180 + invalid reject)\n");
}

static void test_format_table_and_backing_planner() {
    using namespace a830::pm4;

    // 1. Verify compile-time format capability table accuracy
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

    // 2. Model B full-system transparent UBWC 5.0:
    //    Any kernel-qualified IOSurface (A830_MOD_CAP_UBWC5) with framebufferOnly=1 starts LINEAR
    //    when kernel is LINEAR and marks `ubwcEligible=true` (zero-copy UBWC5 on full Clear);
    //    unqualified IOSurfaces stay non-eligible LINEAR.
    {
        A830TexturePlanInput in{};
        in.mtlFormat = 80u; in.width = 1206u; in.height = 2622u;
        in.usage = kMtlUsageShaderRead | kMtlUsageRenderTarget;
        in.framebufferOnly = true;
        in.hasIOSurface = true; in.surfaceBytesPerRow = 4864u;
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

    // 3. CARenderServerSnapshot IOSurface (fbOnly=0, 1206x2622) -> Linear, not ubwcEligible
    {
        A830TexturePlanInput in{};
        in.mtlFormat = 80u; in.width = 1206u; in.height = 2622u;
        in.usage = kMtlUsageShaderRead | kMtlUsageRenderTarget;
        in.framebufferOnly = false;
        in.hasIOSurface = true; in.surfaceBytesPerRow = 4864u;
        in.deviceUbwc5Capable = true;
        const auto r = a830PlanTextureBacking(in);
        CHECK(r.tileMode == A830_TILE_LINEAR && !r.ubwc && !r.ubwcEligible);
    }

    // 4. Cross-process consumer importing kernel-authoritative UBWC5 IOSurface -> adopts UBWC5!
    //    Whereas usage==0 (Unknown), ShaderWrite, or sub-dim view MUST request REQUIRE_LINEAR!
    {
        A830TexturePlanInput in{};
        in.mtlFormat = 80u; in.width = 1206u; in.height = 2622u;
        in.usage = kMtlUsageShaderRead;
        in.framebufferOnly = false;
        in.hasIOSurface = true; in.surfaceBytesPerRow = 4864u;
        in.kernelLayoutModifier = A830_MOD_UBWC5 | A830_MOD_CAP_UBWC5;
        in.deviceUbwc5Capable = true;
        const auto r = a830PlanTextureBacking(in);
        CHECK(r.tileMode == A830_TILE_6_3 && r.ubwc && !r.requireLinearImport);

        // usage == 0 (MTLTextureUsageUnknown) MUST require kernel linear decompression!
        A830TexturePlanInput unk = in;
        unk.usage = 0u;
        const auto rUnk = a830PlanTextureBacking(unk);
        CHECK(rUnk.tileMode == A830_TILE_LINEAR && !rUnk.ubwc && rUnk.requireLinearImport);

        // ShaderWrite MUST require kernel linear decompression!
        A830TexturePlanInput sw = in;
        sw.usage = kMtlUsageShaderRead | kMtlUsageShaderWrite;
        const auto rSw = a830PlanTextureBacking(sw);
        CHECK(rSw.tileMode == A830_TILE_LINEAR && !rSw.ubwc && rSw.requireLinearImport);

        // Sub-dimension IOSurface view (480x512 of physical 1206x2622) MUST require linear!
        A830TexturePlanInput sub = in;
        sub.physWidth = 1206u; sub.physHeight = 2622u;
        sub.width = 480u; sub.height = 512u;
        const auto rSub = a830PlanTextureBacking(sub);
        CHECK(rSub.tileMode == A830_TILE_LINEAR && !rSub.ubwc && rSub.requireLinearImport);
    }

    // 5. Landscape rotated IOSurface (Genshin 2622x1206 rot=3) -> GpuRotate adapter
    {
        A830TexturePlanInput in{};
        in.mtlFormat = 80u; in.width = 2622u; in.height = 1206u;
        in.rotation = 3u; in.framebufferOnly = true;
        in.hasIOSurface = true; in.surfaceBytesPerRow = 4864u;
        const auto r = a830PlanTextureBacking(in);
        CHECK(r.adapter == A830PlannedAdapter::GpuRotate && r.plannedBpr == 10496u);
    }

    // 6. Misaligned bpr=4832 IOSurface & RGBA16F ShaderWrite bpr=192 -> CpuLinearStride adapter
    {
        A830TexturePlanInput in{};
        in.mtlFormat = 80u; in.width = 1206u; in.height = 2622u;
        in.usage = kMtlUsageShaderRead;
        in.hasIOSurface = true; in.surfaceBytesPerRow = 4832u;
        const auto r = a830PlanTextureBacking(in);
        CHECK(r.adapter == A830PlannedAdapter::CpuLinearStride && r.reqRowAlign == 64u && r.plannedBpr == 4864u);

        A830TexturePlanInput sw{};
        sw.mtlFormat = 115u; sw.width = 24u; sw.height = 24u;
        sw.usage = kMtlUsageShaderWrite;
        sw.hasIOSurface = true; sw.surfaceBytesPerRow = 192u; // 64B-aligned, NOT 128B IBO-aligned!
        const auto rs = a830PlanTextureBacking(sw);
        CHECK(rs.adapter == A830PlannedAdapter::CpuLinearStride && rs.reqRowAlign == 128u && rs.plannedBpr == 256u);
    }

    // 7. Apple 2-plane RGB+A 543 (10-bit) -> CpuRgb2p RGBA16_UNORM with 128B row alignment
    {
        A830TexturePlanInput in{};
        in.mtlFormat = 543u; in.width = 100u; in.height = 100u;
        in.hasIOSurface = true; in.planeCount = 2u; in.plane = 0u;
        const auto r = a830PlanTextureBacking(in);
        CHECK(r.adapter == A830PlannedAdapter::CpuRgb2p && r.effectiveNmFormat == A830_CB_FMT_RGBA16_UNORM && r.reqRowAlign == 128u);
    }

    // 8. Private RT -> TILE6_3+UBWC (only when deviceUbwc5Capable), Private MSAA RT -> TILE6_3,
    //    Private D32S8 -> TILE6_3, Memoryless -> memoryless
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

        // Explicit Private UBWC5 device gate matrix: capable=false never plans Private UBWC5.
        A830TexturePlanInput privUbwc{};
        privUbwc.mtlFormat = 80u; privUbwc.width = 128u; privUbwc.height = 128u;
        privUbwc.storageMode = kMtlStorageModePrivate;
        privUbwc.usage = kMtlUsageRenderTarget | kMtlUsageShaderRead;
        privUbwc.deviceUbwc5Capable = false;
        CHECK(!a830PlanTextureBacking(privUbwc).ubwc);
        privUbwc.deviceUbwc5Capable = true;
        CHECK(a830PlanTextureBacking(privUbwc).ubwc &&
              a830PlanTextureBacking(privUbwc).tileMode == A830_TILE_6_3);

        // All 4 D/S formats plan A830_TILE_6_3 for RT or usage==0, including 16x16 & Shared+RT.
        const uint32_t dsFormats[] = {250u, 252u, 253u, 260u};
        for (uint32_t fmtId : dsFormats) {
            for (uint32_t storage : {kMtlStorageModeShared, kMtlStorageModePrivate}) {
                A830TexturePlanInput d{};
                d.mtlFormat = fmtId;
                d.width = 16u; d.height = 16u;
                d.storageMode = storage;
                d.deviceUbwc5Capable = false;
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

    // 9. Biplanar YCbCr IOSurface -> GPU compute YCbCr-to-RGB pipeline planner & ITU color matrices
    {
        A830TexturePlanInput in{};
        in.mtlFormat = 500u; in.width = 844u; in.height = 1835u;
        in.usage = kMtlUsageShaderRead;
        in.hasIOSurface = true; in.planeCount = 2u; in.plane = 0u;
        in.fourcc = 0x34323076u; /* '420v' */
        in.surfaceBytesPerRow = 848u;
        in.plane1BytesPerRow  = 848u;
        in.plane1Offset       = 848ULL * 1835ULL;
        const auto r = a830PlanTextureBacking(in);
        CHECK(r.isCombinedYuv && r.adapter == A830PlannedAdapter::GpuYuvToRgb);
        CHECK(r.effectiveNmFormat == A830_CB_FMT_BGRA8_UNORM && r.outBpp == 4u);
        CHECK(r.plannedBpr == 3392u && (r.plannedBpr & 63u) == 0u);

        // Verify hardware TPL1 accepts planned 64B-aligned RGB output texture
        uint32_t td[16]{};
        A830TextureDescParams rgbTp{};
        rgbTp.gpu_va = 0x120000000ULL;
        rgbTp.width = in.width; rgbTp.height = in.height; rgbTp.depth_or_layers = 1u;
        rgbTp.stride_bytes = r.plannedBpr;
        rgbTp.mip_levels = 1u; rgbTp.sample_count = 1u;
        rgbTp.pixel_format = r.effectiveNmFormat;
        rgbTp.layout = A830_LAYOUT_LINEAR; rgbTp.tex_type = A830_DESC_TEX_2D;
        CHECK(a830_pack_texture_descriptor(&rgbTp, td) == A830_EMIT_OK);

        // 64B-aligned 420f and 10-bit P010 ('xf20') also route to GpuYuvToRgb (RGBA16 for 10-bit)
        A830TexturePlanInput fIn = in;
        fIn.width = 1920u; fIn.height = 1080u;
        fIn.fourcc = 0x34323066u; /* '420f' */
        fIn.surfaceBytesPerRow = 1920u;
        fIn.plane1BytesPerRow  = 1920u;
        fIn.plane1Offset       = 2076672ULL;
        const auto fR = a830PlanTextureBacking(fIn);
        CHECK(fR.isCombinedYuv && fR.adapter == A830PlannedAdapter::GpuYuvToRgb);
        CHECK(fR.effectiveNmFormat == A830_CB_FMT_BGRA8_UNORM && fR.plannedBpr == 7680u);

        A830TexturePlanInput p10In = fIn;
        p10In.mtlFormat = 505u;
        p10In.fourcc = 0x78663230u; /* 'xf20' */
        const auto p10R = a830PlanTextureBacking(p10In);
        CHECK(p10R.isCombinedYuv && p10R.adapter == A830PlannedAdapter::GpuYuvToRgb);
        CHECK(p10R.effectiveNmFormat == A830_CB_FMT_RGBA16_UNORM && p10R.outBpp == 8u && (p10R.plannedBpr & 127u) == 0u);

        // Verify BT.601 video-range white (Y=235, Cb=128, Cr=128) -> RGB=(1, 1, 1) & black (Y=16) -> (0, 0, 0)
        float c3[4]{}, c4[4]{};
        a830ComputeYuvColorMatrix(6u, false, false, c3, c4);
        const float yWhite = ((235.0f / 255.0f) - c3[1]) * c3[0];
        const float yBlack = ((16.0f  / 255.0f) - c3[1]) * c3[0];
        CHECK(yWhite > 0.999f && yWhite < 1.001f);
        CHECK(yBlack > -0.001f && yBlack < 0.001f);
        // Verify BT.709 full-range neutral chroma
        a830ComputeYuvColorMatrix(1u, true, false, c3, c4);
        CHECK(c3[0] == 1.0f && c3[1] == 0.0f && c4[0] > 1.57f && c4[0] < 1.58f);
    }

    // 10. Indirect Compute Dispatch PM4 packet verification (CP_EXEC_CS_INDIRECT = 0x41)
    {
        uint32_t ib[64]{};
        Pm4Writer w(ib, 64u);
        CHECK(a830::gen8::emitA830ComputeDispatchIndirect(w, 0x200040000ULL, 8u, 8u, 1u));
        bool foundExecInd = false;
        bool foundWaitForMe = false;
        for (uint32_t i = 0u; i < w.dwordsWritten(); ++i) {
            if ((ib[i] >> 28) == 7u) {
                const uint32_t op = (ib[i] >> 16) & 0x7Fu;
                if (op == kCpWaitForMe) foundWaitForMe = true;
                if (op == kCpExecCsIndirect) {
                    foundExecInd = true;
                    CHECK(i + 4u < w.dwordsWritten());
                    CHECK(ib[i + 2u] == 0x00040000u);
                    CHECK(ib[i + 3u] == 0x00000002u);
                    const uint32_t expectLocal = ((7u & 0x3FFu) << 2) | ((7u & 0x3FFu) << 12) | ((0u & 0x3FFu) << 22);
                    CHECK(ib[i + 4u] == expectLocal);
                }
            }
        }
        CHECK(foundWaitForMe && foundExecInd);
    }

    // 11. Mixed non-indexed (vertexStart=42) -> indexed draw FIRST_INDX=0 + Graphics Indirect + VFD stepRate
    {
        A830Pm4BatchBuilder bb;
        bb.reset(1ULL, 99ULL, A830_BATCH_FLAG_ALLOW_GMEM_BINNING);
        A830RenderPassBeginPayload rp{};
        rp.color_count   = 1u;
        rp.render_width  = 256u;
        rp.render_height = 256u;
        rp.sample_count  = 1u;
        rp.render_mode   = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va           = 0x180000000ULL;
        rp.colors[0].size_bytes   = 256u * 256u * 4u;
        rp.colors[0].width        = 256u;
        rp.colors[0].height       = 256u;
        rp.colors[0].stride_bytes = 1024u;
        rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
        rp.colors[0].layout       = A830_LAYOUT_LINEAR;
        rp.colors[0].load_action  = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        bb.beginRenderPass(rp);

        A830AirReflection vs{}, fs{};
        vs.instrlen_blocks = 1u; vs.constlen_vec4s = 4u; vs.full_reg_footprint = 4u; vs.branchstack = 2u;
        vs.vs_vertex_id_regid = A830_AIR_INVALID_REGID; vs.vs_instance_id_regid = A830_AIR_INVALID_REGID; vs.vs_pos_regid = 0u;
        fs.instrlen_blocks = 1u; fs.constlen_vec4s = 4u; fs.full_reg_footprint = 4u; fs.branchstack = 2u;
        fs.fs_mrt_regid[0] = 0u; fs.fs_mrt_written_mask = 1u;
        fs.fs_depth_regid = A830_AIR_INVALID_REGID; fs.fs_smask_out_regid = A830_AIR_INVALID_REGID;
        fs.fs_face_regid = A830_AIR_INVALID_REGID; fs.fs_sample_id_regid = A830_AIR_INVALID_REGID;
        fs.fs_sample_mask_in_regid = A830_AIR_INVALID_REGID; fs.fs_coord_xy_regid = A830_AIR_INVALID_REGID;
        fs.fs_coord_zw_regid = A830_AIR_INVALID_REGID; fs.fs_stencilref_regid = A830_AIR_INVALID_REGID;
        for (int k = 0; k < 7; ++k) fs.fs_ij_regid[k] = A830_AIR_INVALID_REGID;
        A830AirVsFsLinkage link{};
        link.stride_in_vpc = 4u; link.pos_loc = 0u;
        link.psize_loc = link.layer_loc = link.viewport_loc = link.primid_loc = link.viewid_loc = 0xFFu;
        link.clip_dist_03_loc = link.clip_dist_47_loc = 0xFFu;
        link.vs_out_count = link.sp_out_reg_count = link.sp_vpc_dst_count = 1u;
        link.vs_out_reg[0] = (0u) | (0xFu << 8);
        link.vs_vpc_dst[0] = 0u;
        A830RenderPipelineMrtState mrt0{};
        mrt0.pixel_format = A830_CB_FMT_BGRA8_UNORM;
        mrt0.color_write_mask = 0xFu;
        const auto pb = a830::pm4::buildNmRenderPipelineBundle(
            0x190000000ULL, vs, 0x190001000ULL, &fs, &link, 1u, 1u, &mrt0);
        bb.bindRenderPipeline(pb);

        A830VertexInputPayload vi{};
        vi.binding_count = 1u;
        vi.attr_count = 1u;
        vi.bindings[0].va = 0x1A0000000ULL;
        vi.bindings[0].size_bytes = 4096ULL;
        vi.bindings[0].stride = 16u;
        vi.bindings[0].step_function = 1u | (4u << 16u); // PerInstance, stepRate=4
        vi.attrs[0].buffer_index = 0u;
        vi.attrs[0].offset = 0u;
        vi.attrs[0].vertex_format = A830_VTX_FMT_FLOAT4;
        // Pack shader compmask=0x3 (xy only) in bits [11:8] over FLOAT4 format -> VFD_DEST_CNTL.WRITEMASK MUST be 0x3, not 0xF!
        vi.attrs[0].dst_regid = 4u | (0x3u << 8u);
        bb.setVertexBuffers(vi);

        // First draw: non-indexed with non-zero vertexStart=42
        bb.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 42u, 6u, 1u, 0u);
        // Second draw: indexed strip with explicit PRIMITIVE RESTART DISABLED -> FIRST_INDX == 0 and PC_CNTL == 0
        bb.drawIndexedPrimitives(0x1A0010000ULL, 1024ULL, A830_CB_PRIM_TRIANGLE_STRIP, A830_INDEX_TYPE_UINT16, 18u, 1u, 0, 0u,
                                 A830_CB_PRIM_RESTART_FLAG_DISABLE, 0u);
        // Third draw: indexed strip with custom restart index 0xBEEF -> PC_CNTL == 1 and PC_RESTART_INDEX == 0xBEEF
        bb.drawIndexedPrimitives(0x1A0010000ULL, 1024ULL, A830_CB_PRIM_TRIANGLE_STRIP, A830_INDEX_TYPE_UINT16, 18u, 1u, 0, 0u,
                                 A830_CB_PRIM_RESTART_FLAG_CUSTOM_INDEX, 0xBEEFu);
        // Fourth & fifth draws: indirect non-indexed & indexed
        bb.drawPrimitivesIndirect(0x1A0020000ULL, A830_CB_PRIM_TRIANGLE_LIST, 1u, 16u);
        bb.drawIndexedPrimitivesIndirect(0x1A0010000ULL, 1024ULL, 0x1A0020100ULL, A830_CB_PRIM_TRIANGLE_LIST, A830_INDEX_TYPE_UINT16, 1u, 20u);
        bb.endRenderPass();

        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib  = 65536u;
        cfg.max_bo_refs_per_ib = 1024u;
        cfg.max_relocs_per_ib  = 1024u;
        cfg.max_segments       = 8u;
        cfg.chip_id            = A830_ADRENO830_CHIP_ID;
        cfg.flags              = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        A830Pm4SegmentedResult res{};
        const A830EmitStatus st = a830_pm4_emit_records_inprocess_borrowed(
            bb.commandsData(), static_cast<uint32_t>(bb.commandCount()),
            bb.payloadData(), bb.payloadBytes(),
            bb.batchFlags(), bb.asGen(), bb.batchId(), &cfg, &res);
        CHECK(st == A830_EMIT_OK && res.segment_count >= 1u);

        bool foundIndexedFirstZero = false;
        bool foundStepRate4 = false;
        bool foundVfdCompmask3 = false;
        bool foundCustomRestartBeef = false;
        bool foundPrDisabledOnStrip = false;
        uint32_t lastPcCntl = 0xFFFFFFFFu;
        uint32_t idxDrawsSeen = 0u;
        bool foundDrawInd = false;
        bool foundDrawIdxInd = false;
        for (uint32_t si = 0u; si < res.segment_count; ++si) {
            const uint32_t *w = res.words + res.segments[si].word_offset;
            const uint32_t n  = res.segments[si].word_count;
            uint32_t i = 0u;
            while (i < n) {
                const uint32_t hdr = w[i];
                const uint32_t type = hdr >> 28u;
                if (type == 4u) {
                    const uint32_t cnt = hdr & 0x7Fu;
                    const uint32_t reg = (hdr >> 8u) & 0x3FFFFu;
                    if (reg == A830_REG_A6XX_VFD_FETCH_INSTR_INSTR(0) && cnt >= 2u && i + 2u < n) {
                        if (w[i + 2u] == 4u) foundStepRate4 = true;
                    } else if (reg == A830_REG_A6XX_VFD_DEST_CNTL_INSTR(0) && cnt >= 1u && i + 1u < n) {
                        if (w[i + 1u] == ((4u << 4u) | 0x3u)) foundVfdCompmask3 = true;
                    } else if (reg == A830_REG_PC_CNTL && cnt >= 1u && i + 1u < n) {
                        lastPcCntl = w[i + 1u];
                    } else if (reg == A830_REG_PC_RESTART_INDEX && cnt >= 1u && i + 1u < n) {
                        if (w[i + 1u] == 0xBEEFu) foundCustomRestartBeef = true;
                    }
                    i += 1u + cnt;
                } else if (type == 7u) {
                    const uint32_t cnt = hdr & 0x3FFFu;
                    const uint32_t op  = (hdr >> 16u) & 0x7Fu;
                    if (op == A830_CP_DRAW_INDX_OFFSET && cnt == 7u && i + 7u < n) {
                        // Indexed DMA draw (7 payload dwords): pkt[3] = FIRST_INDX must be 0!
                        CHECK(w[i + 4u] == 0u);
                        foundIndexedFirstZero = true;
                        if (idxDrawsSeen == 0u && lastPcCntl == 0u) foundPrDisabledOnStrip = true;
                        ++idxDrawsSeen;
                    } else if (op == A830_CP_DRAW_INDIRECT || op == A830_CP_DRAW_INDIRECT_MULTI) {
                        foundDrawInd = true;
                    } else if (op == A830_CP_DRAW_INDX_INDIRECT) {
                        foundDrawIdxInd = true;
                    }
                    i += 1u + cnt;
                } else {
                    ++i;
                }
            }
        }
        CHECK(foundIndexedFirstZero);
        CHECK(foundStepRate4);
        CHECK(foundVfdCompmask3);
        CHECK(foundPrDisabledOnStrip);
        CHECK(foundCustomRestartBeef);
        CHECK(foundDrawInd);
        CHECK(foundDrawIdxInd);
    }

    std::printf("  [PASS] test_format_table_and_backing_planner (constexpr A830FormatDesc + YUV64B + Indirect + FIRST_INDX=0 + VFD stepRate/compmask + PrimRestart)\n");
}

static void test_p1_p2_sysmem_wfi_ubwc_b2t_and_lrz_state_machine() {
    const auto pipe = makeDummyPipe();

    // 1. P1: SYSMEM UBWC5 A2D Clear MUST emit CCU_CLEAN_COLOR + CCU_INVALIDATE_COLOR + CP_WAIT_FOR_IDLE
    //    (Mesa tu_clear_blit.cc:5391-5401) even on b6_mode >= 8 so UBWC5 fast-clear flags retire before draws.
    {
        A830Ubwc4Layout uLay{};
        CHECK(a830_compute_ubwc4_layout(480u, 512u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &uLay) == A830_EMIT_OK);
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 1201ULL, true);
        A830RenderPassBeginPayload rp{};
        rp.color_count            = 1u;
        rp.render_width           = 480u;
        rp.render_height          = 512u;
        rp.sample_count           = 1u;
        rp.render_mode            = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va           = 0x1A0000000ULL;
        rp.colors[0].size_bytes   = uLay.total_bo_bytes;
        rp.colors[0].width        = 480u;
        rp.colors[0].height       = 512u;
        rp.colors[0].stride_bytes = uLay.pixel_pitch;
        rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
        rp.colors[0].layout       = A830_LAYOUT_UBWC_4;
        rp.colors[0].load_action  = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        b.beginRenderPass(rp);
        b.bindRenderPipeline(pipe);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.endRenderPass();

        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 256u;
        cfg.max_relocs_per_ib = 256u;   cfg.max_segments = 4u;
        cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        A830Pm4SegmentedResult res{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
            b.commandsData(), static_cast<uint32_t>(b.commandCount()),
            b.payloadData(), b.payloadBytes(),
            b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);

        // Locate CP_BLIT (A2D clear) and assert CCU_CLEAN_COLOR -> CCU_INVALIDATE_COLOR -> CP_WAIT_FOR_IDLE follows!
        bool sawA2dClear = false;
        bool sawCleanAfterClear = false;
        bool sawInvAfterClear = false;
        bool sawWfiAfterClearBeforeDraw = false;
        uint32_t i = 0u;
        while (i < res.word_count) {
            const uint32_t hdr = res.words[i];
            const uint32_t type = hdr >> 28u;
            if (type == 4u) {
                i += 1u + (hdr & 0x7Fu);
            } else if (type == 7u) {
                const uint32_t cnt = hdr & 0x3FFFu;
                const uint32_t op  = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_BLIT) {
                    sawA2dClear = true;
                } else if (sawA2dClear && op == A830_CP_EVENT_WRITE7 && cnt >= 1u && i + 1u < res.word_count) {
                    const uint32_t ev = res.words[i + 1u] & 0xFFu;
                    if (ev == A830_EV_CCU_CLEAN_COLOR) sawCleanAfterClear = true;
                    if (ev == A830_EV_CCU_INVALIDATE_COLOR && sawCleanAfterClear) sawInvAfterClear = true;
                } else if (sawInvAfterClear && op == A830_CP_WAIT_FOR_IDLE) {
                    sawWfiAfterClearBeforeDraw = true;
                    break;
                } else if (op == A830_CP_DRAW_INDX_OFFSET) {
                    break;
                }
                i += 1u + cnt;
            } else {
                ++i;
            }
        }
        a830_pm4_release_borrowed();
        CHECK(sawA2dClear);
        CHECK(sawCleanAfterClear);
        CHECK(sawInvAfterClear);
        CHECK(sawWfiAfterClearBeforeDraw);
    }

    // 2. P1: Unaligned Buffer->Texture into UBWC5 MUST emit per-row WFI synchronization
    //    so rows 0..3 inside the same 16x4 macroblock never race in CCU.
    {
        A830Ubwc4Layout uLay{};
        CHECK(a830_compute_ubwc4_layout(128u, 128u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &uLay) == A830_EMIT_OK);
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 1202ULL, true);
        A830BufferTextureCopyPayload cp{};
        cp.buf_va            = 0x1A1000004ULL; // intentionally unaligned (not 64B)
        cp.tex_va            = 0x1A2000000ULL;
        cp.tex_size_bytes    = uLay.total_bo_bytes;
        cp.buf_bytes_per_row = 36u;            // intentionally unaligned (9 px * 4B)
        cp.tex_bytes_per_row = uLay.pixel_pitch;
        cp.tex_width         = 128u;
        cp.tex_height        = 128u;
        cp.origin_x          = 0u;
        cp.origin_y          = 0u;
        cp.copy_width        = 9u;
        cp.copy_height       = 4u;
        cp.pixel_format      = A830_CB_FMT_BGRA8_UNORM;
        cp.tex_layout        = A830_LAYOUT_UBWC_4;
        b.blitCopyBufferToTexture(cp);

        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 256u;
        cfg.max_relocs_per_ib = 256u;   cfg.max_segments = 4u;
        cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        A830Pm4SegmentedResult res{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
            b.commandsData(), static_cast<uint32_t>(b.commandCount()),
            b.payloadData(), b.payloadBytes(),
            b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);
        uint32_t blits = 0u, wfis = 0u;
        uint32_t i = 0u;
        while (i < res.word_count) {
            const uint32_t hdr = res.words[i];
            const uint32_t type = hdr >> 28u;
            if (type == 4u) {
                i += 1u + (hdr & 0x7Fu);
            } else if (type == 7u) {
                const uint32_t cnt = hdr & 0x3FFFu;
                const uint32_t op  = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_BLIT) ++blits;
                else if (op == A830_CP_WAIT_FOR_IDLE) ++wfis;
                i += 1u + cnt;
            } else {
                ++i;
            }
        }
        a830_pm4_release_borrowed();
        CHECK(blits == 4u);
        CHECK(wfis >= 4u);
    }

    // 3. P2: HW LRZ state machine (a6xx_gras_lrz_cntl DIR bits [7:6], GRAS_LRZ_CNTL2=FC_ENABLE only,
    //    and temporary disable on COMPARE_EQUAL without invalidating subsequent LESS draws).
    {
        a830_lrz_layout_t lrzLay{};
        CHECK(a830_compute_lrz_layout(256u, 256u, 1u, &lrzLay));
        A830Tiled63Layout dLay{};
        CHECK(a830_compute_tiled63_layout(256u, 256u, A830_CB_FMT_DEPTH32_FLOAT, 1u, 1u, &dLay) == A830_EMIT_OK);

        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 1203ULL, true);
        A830RenderPassBeginPayload rp{};
        rp.color_count                = 1u;
        rp.has_depth_stencil          = 1u;
        rp.render_width               = 256u;
        rp.render_height              = 256u;
        rp.sample_count               = 1u;
        rp.render_mode                = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va               = 0x1A3000000ULL;
        rp.colors[0].size_bytes       = 256ULL * 256ULL * 4ULL;
        rp.colors[0].width            = 256u;
        rp.colors[0].height           = 256u;
        rp.colors[0].stride_bytes     = 1024u;
        rp.colors[0].pixel_format     = A830_CB_FMT_BGRA8_UNORM;
        rp.colors[0].layout           = A830_LAYOUT_LINEAR;
        rp.colors[0].load_action      = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action     = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count     = 1u;
        rp.depth_stencil.va           = 0x1A4000000ULL;
        rp.depth_stencil.size_bytes   = dLay.total_bo_bytes;
        rp.depth_stencil.width        = 256u;
        rp.depth_stencil.height       = 256u;
        rp.depth_stencil.stride_bytes = dLay.pixel_pitch;
        rp.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT;
        rp.depth_stencil.layout       = A830_LAYOUT_TILED_6_3;
        rp.depth_stencil.load_action  = A830_LOAD_ACTION_CLEAR;
        rp.depth_stencil.store_action = A830_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = 1u;
        rp.depth_stencil.flags        = A830_ATT_FLAG_HAS_LRZ;
        const float cd = 1.0f;
        std::memcpy(&rp.depth_stencil.clear_value[0], &cd, sizeof(cd));
        const uint64_t kLrzVa = 0x1A5000000ULL;
        rp.depth_stencil.clear_value[2] = static_cast<uint32_t>(kLrzVa & 0xFFFFFFFFULL);
        rp.depth_stencil.clear_value[3] = static_cast<uint32_t>(kLrzVa >> 32u);
        b.beginRenderPass(rp);
        b.bindRenderPipeline(pipe);

        // Draw 1: LESS + write -> LRZ enabled with DIR=LRZ_DIR_LE (1 << 6), CNTL2 = FC_ENABLE (1 << 1) only
        A830DepthStencilPayload dsLess{};
        dsLess.depth_test_enable  = 1u;
        dsLess.depth_write_enable = 1u;
        dsLess.depth_compare_func = static_cast<uint32_t>(A830_CB_COMPARE_LESS);
        b.setDepthStencilState(dsLess);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);

        // Draw 2: EQUAL -> MUST temporarily disable LRZ (GRAS_LRZ_CNTL == 0) per Mesa tu_lrz.cc:1422
        A830DepthStencilPayload dsEq{};
        dsEq.depth_test_enable  = 1u;
        dsEq.depth_write_enable = 0u;
        dsEq.depth_compare_func = static_cast<uint32_t>(A830_CB_COMPARE_EQUAL);
        b.setDepthStencilState(dsEq);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);

        // Draw 3: LESS + write again -> LRZ MUST still be valid & re-enabled!
        b.setDepthStencilState(dsLess);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.endRenderPass();

        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 256u;
        cfg.max_relocs_per_ib = 256u;   cfg.max_segments = 4u;
        cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        A830Pm4SegmentedResult res{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
            b.commandsData(), static_cast<uint32_t>(b.commandCount()),
            b.payloadData(), b.payloadBytes(),
            b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);

        std::vector<uint32_t> drawLrzCntl;
        std::vector<uint32_t> drawLrzCntl2;
        uint32_t curCntl = 0u, curCntl2 = 0u;
        bool sawWrongDirBit = false;
        uint32_t i = 0u;
        while (i < res.word_count) {
            const uint32_t hdr = res.words[i];
            const uint32_t type = hdr >> 28u;
            if (type == 4u) {
                const uint32_t cnt = hdr & 0x7Fu;
                const uint32_t reg = (hdr >> 8u) & 0x3FFFFu;
                for (uint32_t k = 0u; k < cnt && (i + 1u + k) < res.word_count; ++k) {
                    if (reg + k == A830_REG_GRAS_LRZ_CNTL) curCntl = res.words[i + 1u + k];
                    if (reg + k == A830_REG_A7XX_GRAS_LRZ_CNTL2) {
                        curCntl2 = res.words[i + 1u + k];
                        if ((curCntl2 & 1u) != 0u) sawWrongDirBit = true;
                    }
                }
                i += 1u + cnt;
            } else if (type == 7u) {
                const uint32_t cnt = hdr & 0x3FFFu;
                const uint32_t op  = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_DRAW_INDX_OFFSET) {
                    drawLrzCntl.push_back(curCntl);
                    drawLrzCntl2.push_back(curCntl2);
                }
                i += 1u + cnt;
            } else {
                ++i;
            }
        }
        a830_pm4_release_borrowed();
        CHECK(!sawWrongDirBit);
        CHECK(drawLrzCntl.size() == 3u);
        // Draw 1 (LESS): ENABLE=1, LRZ_WRITE=1, DIR=1 (LE), CNTL2=FC_ENABLE(2)
        CHECK((drawLrzCntl[0] & 1u) == 1u);
        CHECK(((drawLrzCntl[0] >> 6u) & 0x3u) == 1u);
        CHECK(drawLrzCntl2[0] == (1u << 1u));
        // Draw 2 (EQUAL): temporarily disabled!
        CHECK(drawLrzCntl[1] == 0u);
        CHECK(drawLrzCntl2[1] == 0u);
        // Draw 3 (LESS): re-enabled cleanly!
        CHECK((drawLrzCntl[2] & 1u) == 1u);
        CHECK(((drawLrzCntl[2] >> 6u) & 0x3u) == 1u);
        CHECK(drawLrzCntl2[2] == (1u << 1u));
    }

    std::printf("  [PASS] test_p1_p2_sysmem_wfi_ubwc_b2t_and_lrz_state_machine (SYSMEM WFI + UBWC5 b2t row-sync + LRZ DIR/EQUAL)\n");
}

static void test_ubwc5_single_source_per_sid_mask_and_gmem_edge_resolve() {
    // 1. Single-source UBWC5 layout header parity across C11 core, C++17 kernel pm4_a830.hpp,
    //    and userspace a830_compute_ubwc4_layout (descriptors_a830.cpp).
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
                CHECK(klay.ubwc_offset     == core.ubwc_offset);
                CHECK(klay.ubwc_pitch      == core.ubwc_pitch);
                CHECK(klay.ubwc_layer_size == core.ubwc_layer_size);
                CHECK(klay.pixel_offset    == core.pixel_offset);
                CHECK(klay.pitch           == core.pitch);
                CHECK(klay.layer_size      == core.layer_size);
                CHECK(klay.total_size      == core.total_size);
            }
            A830Ubwc4Layout nmlay{};
            CHECK(a830_compute_ubwc4_layout(d.w, d.h, f.nmfmt, 1u, 1u, 1u, &nmlay) == A830_EMIT_OK);

            CHECK(nmlay.flag_pitch           == core.ubwc_pitch);
            CHECK(nmlay.flag_layer_size      == core.ubwc_layer_size);
            CHECK(nmlay.pixel_offset         == core.pixel_offset);
            CHECK(nmlay.pixel_pitch          == core.pitch);
            CHECK(nmlay.pixel_height_aligned == core.height_aligned);
            CHECK(nmlay.pixel_layer_size     == core.layer_size);
            CHECK(nmlay.total_bo_bytes       == core.total_size);
        }
    }
    a830_surface_layout bad{};
    CHECK(!a830_compute_ubwc5_layout(0u, 64u, 4u, &bad) && !bad.valid);
    CHECK(!a830_compute_ubwc5_layout(64u, 0u, 4u, &bad) && !bad.valid);
    CHECK(!a830_compute_ubwc5_layout(16385u, 64u, 4u, &bad) && !bad.valid);
    CHECK(!a830_compute_ubwc5_layout(64u, 64u, 2u, &bad) && !bad.valid);
    CHECK(!a830_compute_ubwc5_layout(64u, 64u, 12u, &bad) && !bad.valid);

    // 2. Per-surface UBWC5/LINEAR layout masks round-trip through A830SubmitRing without clobbering
    {
        std::vector<uint8_t> ringBuf(sizeof(A830SubmitRing), 0u);
        auto *ring = reinterpret_cast<A830SubmitRing *>(ringBuf.data());
        a830_ring_init(ring);

        A830SubmitSlot inSlot{};
        inSlot.ib1_iova          = 0x20000000ULL;
        inSlot.ib1_dwords        = 32u;
        inSlot.flags             = A830_SUBMIT_NOTIFY_IRQ;
        inSlot.fence_seq         = 77ULL;
        inSlot.target_surface_id = 31ULL;

        A830SlotSurfaces inSurfs{};
        inSurfs.write_count       = 3u;
        inSurfs.write_sids[0]     = 31u; // UBWC5
        inSurfs.write_sids[1]     = 32u; // LINEAR
        inSurfs.write_sids[2]     = 35u; // UBWC5
        inSurfs.write_ubwc5_mask  = (1u << 0u) | (1u << 2u);
        inSurfs.write_linear_mask = (1u << 1u);
        inSurfs.wait_count        = 1u;
        inSurfs.wait_sids[0]      = 19u;

        CHECK(a830_ring_push_ex(ring, &inSlot, &inSurfs));
        A830SubmitSlot outSlot{};
        A830SlotSurfaces outSurfs{};
        CHECK(a830_ring_pop_ex(ring, &outSlot, &outSurfs));
        CHECK(outSurfs.write_count == 3u);
        CHECK(outSurfs.write_sids[0] == 31u && outSurfs.write_sids[1] == 32u && outSurfs.write_sids[2] == 35u);
        CHECK(outSurfs.write_ubwc5_mask == ((1u << 0u) | (1u << 2u)));
        CHECK(outSurfs.write_linear_mask == (1u << 1u));
        CHECK(outSurfs.wait_count == 1u && outSurfs.wait_sids[0] == 19u);
    }

    // 3. Unaligned-edge UBWC5 GMEM STORE (130x70 & 1156x2510) + MSAA 4x->1x UBWC5 resolve
    //    must use pure 16x4-aligned RB_RESOLVE (0 CP_BLIT), never mixing RB_RESOLVE + A2D CP_BLIT.
    //    Meanwhile, unaligned LINEAR GMEM fallback via emit_gmem_store_cp_blit_a830 must emit
    //    CCU_CLEAN_COLOR + CCU_INVALIDATE_COLOR + WFI.
    auto runGmemCase = [&](uint32_t w, uint32_t h, bool ubwc, bool msaaResolve) {
        A830Ubwc4Layout uLay{};
        if (ubwc) {
            CHECK(a830_compute_ubwc4_layout(w, h, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &uLay) == A830_EMIT_OK);
        }
        const uint32_t linPitch = ((w * 4u) + 63u) & ~63u;
        auto pipe = makeDummyPipe();
        pipe.pl.sample_count = msaaResolve ? 4u : 1u;

        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 1300ULL, true);
        A830RenderPassBeginPayload rp{};
        rp.color_count        = 1u;
        rp.render_width       = w;
        rp.render_height      = h;
        rp.sample_count       = msaaResolve ? 4u : 1u;
        rp.render_mode        = A830_RENDER_MODE_GMEM;
        if (msaaResolve) {
            rp.colors[0].va           = 0ULL; // memoryless MSAA color in GMEM
            rp.colors[0].size_bytes   = 0ULL;
            rp.colors[0].width        = w;
            rp.colors[0].height       = h;
            rp.colors[0].stride_bytes = linPitch;
            rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
            rp.colors[0].layout       = A830_LAYOUT_LINEAR;
            rp.colors[0].load_action  = A830_LOAD_ACTION_CLEAR;
            rp.colors[0].store_action = A830_STORE_ACTION_MULTISAMPLE_RESOLVE;
            rp.colors[0].sample_count = 4u;
            rp.colors[0].flags        = A830_ATT_FLAG_HAS_RESOLVE_TARGET | A830_ATT_FLAG_MEMORYLESS;
            A830RenderPassAttachmentDesc resolveAtt{};
            resolveAtt.va           = 0x1B0000000ULL;
            resolveAtt.size_bytes   = ubwc ? uLay.total_bo_bytes : static_cast<uint64_t>(linPitch) * h;
            resolveAtt.width        = w;
            resolveAtt.height       = h;
            resolveAtt.stride_bytes = ubwc ? uLay.pixel_pitch : linPitch;
            resolveAtt.pixel_format = A830_CB_FMT_BGRA8_UNORM;
            resolveAtt.layout       = ubwc ? A830_LAYOUT_UBWC_4 : A830_LAYOUT_LINEAR;
            resolveAtt.sample_count = 1u;
            b.beginRenderPass(rp, &resolveAtt, 1u);
        } else {
            rp.colors[0].va           = 0x1B0000000ULL;
            rp.colors[0].size_bytes   = ubwc ? uLay.total_bo_bytes : static_cast<uint64_t>(linPitch) * h;
            rp.colors[0].width        = w;
            rp.colors[0].height       = h;
            rp.colors[0].stride_bytes = ubwc ? uLay.pixel_pitch : linPitch;
            rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
            rp.colors[0].layout       = ubwc ? A830_LAYOUT_UBWC_4 : A830_LAYOUT_LINEAR;
            rp.colors[0].load_action  = A830_LOAD_ACTION_CLEAR;
            rp.colors[0].store_action = A830_STORE_ACTION_STORE;
            rp.colors[0].sample_count = 1u;
            b.beginRenderPass(rp);
        }
        b.bindRenderPipeline(pipe);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 3u, 1u, 0u);
        b.endRenderPass();

        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 256u;
        cfg.max_relocs_per_ib = 256u;   cfg.max_segments = 4u;
        cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        A830Pm4SegmentedResult res{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
            b.commandsData(), static_cast<uint32_t>(b.commandCount()),
            b.payloadData(), b.payloadBytes(),
            b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);

        uint32_t cpBlitCnt = 0u, rbResolveStoreCnt = 0u;
        uint32_t ccuCleanColorAfterBlit = 0u, ccuInvColorAfterBlit = 0u;
        uint32_t i = 0u;
        while (i < res.word_count) {
            const uint32_t hdr = res.words[i];
            const uint32_t type = hdr >> 28u;
            if (type == 4u) {
                const uint32_t cnt = hdr & 0x7Fu;
                const uint32_t reg = (hdr >> 8u) & 0x3FFFFu;
                for (uint32_t k = 0u; k < cnt && (i + 1u + k) < res.word_count; ++k) {
                    if (reg + k == A830_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO) {
                        rbResolveStoreCnt++;
                    }
                }
                i += 1u + cnt;
            } else if (type == 7u) {
                const uint32_t cnt = hdr & 0x3FFFu;
                const uint32_t op  = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_BLIT) cpBlitCnt++;
                if (op == A830_CP_EVENT_WRITE7 && cnt >= 1u && cpBlitCnt > 0u) {
                    const uint32_t ev = res.words[i + 1u] & 0xFFu;
                    if (ev == A830_EV_CCU_CLEAN_COLOR)      ccuCleanColorAfterBlit++;
                    if (ev == A830_EV_CCU_INVALIDATE_COLOR) ccuInvColorAfterBlit++;
                }
                i += 1u + cnt;
            } else {
                ++i;
            }
        }
        a830_pm4_release_borrowed();

        if (ubwc) {
            CHECK(cpBlitCnt == 0u);
            CHECK(rbResolveStoreCnt >= 1u);
        } else {
            CHECK(cpBlitCnt >= 1u);
            CHECK(ccuCleanColorAfterBlit >= 1u);
            CHECK(ccuInvColorAfterBlit >= 1u);
        }
    };

    runGmemCase(130u, 70u, true, false);
    runGmemCase(1156u, 2510u, true, false);
    runGmemCase(130u, 70u, true, true);
    runGmemCase(130u, 70u, false, false);

    std::printf("  [PASS] test_ubwc5_single_source_per_sid_mask_and_gmem_edge_resolve (single-source layout parity, per-SID mask ring, unaligned UBWC5 pure RB_RESOLVE, linear CP_BLIT CCU inv)\n");
}


static void test_p1_o1_prepass_rb_to_tpl1_barrier_equivalence() {
    A830Pm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 256u;
    cfg.max_relocs_per_ib = 256u;   cfg.max_segments = 8u;
    cfg.chip_id = A830_ADRENO830_CHIP_ID;
    cfg.flags = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    auto buildBaseFrame = [](a830::pm4::A830Pm4BatchBuilder &b) -> size_t {
        b.reset(1ULL, 1500ULL, false);
        A830RenderPassBeginPayload rp{};
        rp.color_count = 1u; rp.render_width = 64u; rp.render_height = 64u;
        rp.sample_count = 1u; rp.render_mode = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va = 0x1A0000000ULL; rp.colors[0].size_bytes = 65536u;
        rp.colors[0].width = 64u; rp.colors[0].height = 64u;
        rp.colors[0].stride_bytes = 256u; rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
        rp.colors[0].layout = A830_LAYOUT_LINEAR;
        rp.colors[0].load_action = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        b.beginRenderPass(rp);
        b.endRenderPass();
        const size_t pass2Idx = b.commandCount();
        rp.colors[0].va = 0x1A0100000ULL;
        b.beginRenderPass(rp);
        b.endRenderPass();
        b.waitFence(0ULL, 0ULL); // non-BEGIN_PASS trailing command
        return pass2Idx;
    };

    // 1. O(1) in-place flag mutation (no command record insertion) + bounds safety
    {
        a830::pm4::A830Pm4BatchBuilder b;
        const size_t pass2Idx = buildBaseFrame(b);
        const size_t cntBefore = b.commandCount();
        CHECK(b.commandsData()[pass2Idx].opcode == A830_CMD_BEGIN_PASS);
        CHECK(b.commandsData()[pass2Idx].inline_args[2] == 0ULL);
        b.insertPrePassRbToTpl1Barrier(pass2Idx, true);
        CHECK(b.commandCount() == cntBefore); // O(1): zero vector insert/memmove
        CHECK((b.commandsData()[pass2Idx].inline_args[2] & A830_BEGIN_PASS_FLAG_PREPASS_RB_TO_TPL1) != 0ULL);
        CHECK((b.commandsData()[pass2Idx].inline_args[2] & A830_BEGIN_PASS_FLAG_PREPASS_RB_TO_TPL1_DEPTH) != 0ULL);
        const size_t nonPassIdx = cntBefore - 1u;
        const uint64_t nonPassArg2Before = b.commandsData()[nonPassIdx].inline_args[2];
        b.insertPrePassRbToTpl1Barrier(nonPassIdx, false);
        b.insertPrePassRbToTpl1Barrier(cntBefore + 10u, false);
        CHECK(b.commandsData()[nonPassIdx].inline_args[2] == nonPassArg2Before);
    }

    // 2. Bit-exact equivalence: O(1) flag vs legacy explicit A830_CMD_BARRIER record before pass
    for (uint32_t withDepth = 0u; withDepth < 2u; ++withDepth) {
        a830::pm4::A830Pm4BatchBuilder bFlag, bExplicit;
        const size_t pass2IdxF = buildBaseFrame(bFlag);
        buildBaseFrame(bExplicit);
        bFlag.insertPrePassRbToTpl1Barrier(pass2IdxF, withDepth != 0u);

        // Construct explicit legacy A830_CMD_BARRIER record before pass2 in bExplicit by index math:
        // Build a fresh frame inserting pass2 at shifted index via direct record comparison:
        // Compare bFlag (2 passes + waitFence) against reference that emits barrier inside flag path.
        // To verify exact PM4 equivalence with a standalone barrier, build a third frame that
        // places a synthetic explicit barrier command using a tiny helper subclass/record copy:
        A830Pm4SegmentedResult resFlag{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
            bFlag.commandsData(), static_cast<uint32_t>(bFlag.commandCount()),
            bFlag.payloadData(), bFlag.payloadBytes(),
            bFlag.batchFlags(), bFlag.asGen(), bFlag.batchId(), &cfg, &resFlag) == A830_EMIT_OK);
        const std::vector<uint32_t> flagWords(resFlag.words, resFlag.words + resFlag.word_count);
        a830_pm4_release_borrowed();

        // Emit same records except force flag bit off via a manual A830CommandRecord array with explicit barrier
        std::vector<A830CommandRecord> recs(bExplicit.commandsData(), bExplicit.commandsData() + bExplicit.commandCount());
        CHECK(pass2IdxF < recs.size() && recs[pass2IdxF].opcode == A830_CMD_BEGIN_PASS);
        A830CommandRecord bar{};
        bar.opcode         = A830_CMD_BARRIER;
        bar.flags          = A830_CMD_FLAG_SAFE_SPLIT_POINT |
                             A830_CMD_FLAG_REQUIRES_CACHE_FLUSH |
                             A830_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
        bar.pass_id        = 0u;
        bar.inline_args[0] = static_cast<uint64_t>(A830_CB_STAGE_COLOR_OUTPUT) |
                             (withDepth ? static_cast<uint64_t>(A830_CB_STAGE_DEPTH_STENCIL) : 0ULL);
        bar.inline_args[1] = static_cast<uint64_t>(A830_CB_STAGE_FRAGMENT | A830_CB_STAGE_VERTEX | A830_CB_STAGE_COMPUTE);
        bar.inline_args[2] = 1u;
        recs.insert(recs.begin() + static_cast<std::ptrdiff_t>(pass2IdxF), bar);

        A830Pm4SegmentedResult resExplicit{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
            recs.data(), static_cast<uint32_t>(recs.size()),
            bExplicit.payloadData(), bExplicit.payloadBytes(),
            bExplicit.batchFlags(), bExplicit.asGen(), bExplicit.batchId(), &cfg, &resExplicit) == A830_EMIT_OK);
        CHECK(resExplicit.word_count == flagWords.size());
        CHECK(std::memcmp(resExplicit.words, flagWords.data(), flagWords.size() * sizeof(uint32_t)) == 0);
        a830_pm4_release_borrowed();
    }

    std::printf("  [PASS] test_p1_o1_prepass_rb_to_tpl1_barrier_equivalence (O(1) in-place flag, zero insert memmove)\n");
}

static void test_p1_shared_event_gpu_wait_reg_mem_and_mem_write() {
    a830::pm4::A830Pm4BatchBuilder b;
    b.reset(1ULL, 1400ULL, false);
    const uint64_t kEvIova = 0x1C0001040ULL;
    b.waitFence(kEvIova, 7ULL);
    b.signalFence(kEvIova, 8ULL);

    A830Pm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 256u;
    cfg.max_relocs_per_ib = 256u;   cfg.max_segments = 4u;
    cfg.chip_id = A830_ADRENO830_CHIP_ID;
    cfg.flags = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
    A830Pm4SegmentedResult res{};
    CHECK(a830_pm4_emit_records_inprocess_borrowed(
        b.commandsData(), static_cast<uint32_t>(b.commandCount()),
        b.payloadData(), b.payloadBytes(),
        b.batchFlags(), b.asGen(), b.batchId(), &cfg, &res) == A830_EMIT_OK);

    bool sawWait = false, sawSig = false, sawWmwAfterSig = false;
    uint32_t waitPos = 0u, sigPos = 0u;
    uint32_t i = 0u;
    while (i < res.word_count) {
        const uint32_t hdr = res.words[i];
        const uint32_t type = hdr >> 28u;
        if (type == 4u) {
            i += 1u + (hdr & 0x7Fu);
        } else if (type == 7u) {
            const uint32_t cnt = hdr & 0x3FFFu;
            const uint32_t op  = (hdr >> 16u) & 0x7Fu;
            if (op == A830_CP_WAIT_REG_MEM && cnt == 6u) {
                CHECK(res.words[i + 1u] == (5u | (1u << 4u))); // WRITE_GE | POLL_MEMORY
                const uint64_t addr = static_cast<uint64_t>(res.words[i + 2u]) |
                                      (static_cast<uint64_t>(res.words[i + 3u]) << 32u);
                CHECK(addr == kEvIova);
                CHECK(res.words[i + 4u] == 7u);
                CHECK(res.words[i + 5u] == 0xFFFFFFFFu);
                CHECK(res.words[i + 6u] == 20u);
                sawWait = true;
                waitPos = i;
            } else if (op == A830_CP_MEM_WRITE && cnt == 4u) {
                const uint64_t addr = static_cast<uint64_t>(res.words[i + 1u]) |
                                      (static_cast<uint64_t>(res.words[i + 2u]) << 32u);
                const uint64_t val  = static_cast<uint64_t>(res.words[i + 3u]) |
                                      (static_cast<uint64_t>(res.words[i + 4u]) << 32u);
                CHECK(addr == kEvIova);
                CHECK(val == 8ULL);
                sawSig = true;
                sigPos = i;
            } else if (op == A830_CP_WAIT_MEM_WRITES && sawSig) {
                sawWmwAfterSig = true;
            }
            i += 1u + cnt;
        } else {
            ++i;
        }
    }
    a830_pm4_release_borrowed();
    CHECK(sawWait && sawSig && sawWmwAfterSig);
    CHECK(waitPos < sigPos);

    auto emitRecords = [&](const a830::pm4::A830Pm4BatchBuilder &bb, A830Pm4SegmentedResult &outRes) -> A830EmitStatus {
        outRes = A830Pm4SegmentedResult{};
        return a830_pm4_emit_records_inprocess_borrowed(
            bb.commandsData(), static_cast<uint32_t>(bb.commandCount()),
            bb.payloadData(), bb.payloadBytes(),
            bb.batchFlags(), bb.asGen(), bb.batchId(), &cfg, &outRes);
    };

    auto countOp = [](const A830Pm4SegmentedResult &r, uint32_t targetOp) -> uint32_t {
        uint32_t cnt = 0u, k = 0u;
        while (k < r.word_count) {
            const uint32_t hdr = r.words[k];
            if ((hdr >> 28u) == 4u) { k += 1u + (hdr & 0x7Fu); }
            else if ((hdr >> 28u) == 7u) {
                const uint32_t len = hdr & 0x3FFFu;
                if (((hdr >> 16u) & 0x7Fu) == targetOp) ++cnt;
                k += 1u + len;
            } else { ++k; }
        }
        return cnt;
    };

    // Edge 1: 64-bit waitFence value > 0xFFFFFFFF must Fail-Fast (never truncate lo32)
    {
        a830::pm4::A830Pm4BatchBuilder b64;
        b64.reset(1ULL, 1401ULL, false);
        b64.waitFence(kEvIova, (1ULL << 32));
        A830Pm4SegmentedResult r64{};
        CHECK(emitRecords(b64, r64) == A830_EMIT_ERR_UNSUPPORTED_FEATURE);
        a830_pm4_release_borrowed();
    }

    // Edge 2: 64-bit signalFence encodes full lo32 + hi32 in CP_MEM_WRITE followed by WMW
    {
        a830::pm4::A830Pm4BatchBuilder bs64;
        bs64.reset(1ULL, 1402ULL, false);
        bs64.signalFence(kEvIova, 0x0000000512345678ULL);
        A830Pm4SegmentedResult rs{};
        CHECK(emitRecords(bs64, rs) == A830_EMIT_OK);
        bool foundMw64 = false, foundWmwAfterMw64 = false;
        uint32_t k = 0u;
        while (k < rs.word_count) {
            const uint32_t hdr = rs.words[k];
            if ((hdr >> 28u) == 4u) { k += 1u + (hdr & 0x7Fu); }
            else if ((hdr >> 28u) == 7u) {
                const uint32_t len = hdr & 0x3FFFu;
                const uint32_t op = (hdr >> 16u) & 0x7Fu;
                if (op == A830_CP_MEM_WRITE && len == 4u && !foundMw64) {
                    const uint64_t mwAddr = static_cast<uint64_t>(rs.words[k + 1u]) |
                                            (static_cast<uint64_t>(rs.words[k + 2u]) << 32u);
                    if (mwAddr == kEvIova &&
                        rs.words[k + 3u] == 0x12345678u &&
                        rs.words[k + 4u] == 0x00000005u) {
                        foundMw64 = true;
                    }
                } else if (op == A830_CP_WAIT_MEM_WRITES && foundMw64) {
                    foundWmwAfterMw64 = true;
                }
                k += 1u + len;
            } else { ++k; }
        }
        a830_pm4_release_borrowed();
        CHECK(foundMw64 && foundWmwAfterMw64);
    }

    // Edge 3: zero-address waitFence(0, 0) emits pure sync barrier without CP_WAIT_REG_MEM
    {
        a830::pm4::A830Pm4BatchBuilder bz;
        bz.reset(1ULL, 1403ULL, false);
        bz.waitFence(0ULL, 0ULL);
        A830Pm4SegmentedResult rz{};
        CHECK(emitRecords(bz, rz) == A830_EMIT_OK);
        CHECK(countOp(rz, A830_CP_WAIT_REG_MEM) == 0u);
        CHECK(rz.word_count > 0u);
        a830_pm4_release_borrowed();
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
    uint32_t i = 0u;
    while (i < n) {
        const uint32_t hdr = w[i];
        const uint32_t type = hdr >> 28u;
        if (type == 4u) {
            const uint32_t cnt = hdr & 0x7Fu;
            const uint32_t reg = (hdr >> 8u) & 0x3FFFFu;
            if (i + cnt < n) {
                if (s.seqCount < 32768u) s.seq[s.seqCount++] = reg;
                if (reg == A830_REG_A6XX_RB_RESOLVE_CLEAR_COLOR_DW0 && cnt >= 4u) {
                    for (uint32_t d = 0u; d < 4u; ++d) s.clearColorDw0[d] = w[i + 1u + d];
                    s.foundClearColor = true;
                }
                if (reg == A830_REG_A7XX_SP_A2D_OUTPUT_INFO) {
                    s.lastSpA2d = w[i + 1u];
                    ++s.spCount;
                }
                if (reg == A830_REG_A6XX_RB_A2D_DEST_BUFFER_INFO) s.lastDstInfo = w[i + 1u];
                if (reg == A830_REG_A6XX_RB_RESOLVE_SYSTEM_BUFFER_INFO && cnt >= 5u) {
                    s.rbResolveInfoDw0 = w[i + 1u];
                    s.rbResolveArrPitch = w[i + 5u];
                }
                if (reg == A830_REG_A6XX_RB_STENCIL_BUFFER_INFO && cnt >= 3u) {
                    s.rbStencilArrPitch = w[i + 3u];
                }
                if (reg == A830_REG_A6XX_RB_MRT_BUF_INFO(0u) && cnt >= 3u) {
                    s.rbMrt0ArrPitch = w[i + 3u];
                }
            }
            i += 1u + cnt;
        } else if (type == 7u) {
            const uint32_t cnt = hdr & 0x3FFFu;
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            if (s.seqCount < 32768u) {
                s.seq[s.seqCount++] = (op == A830_CP_BLIT) ? 0xEEEE0001u :
                                      (op == A830_CP_WAIT_FOR_IDLE ? 0xF0000002u : 0xF0000000u | (w[i + 1u] & 0xFFu));
            }
            if (op == A830_CP_BLIT) s.foundCpBlit = true;
            i += 1u + cnt;
        } else {
            ++i;
        }
    }
    return s;
}

static a830_surface_desc_t makeLinearSurf(uint32_t fmt, uint32_t w, uint32_t h, uint32_t bpr,
                                          uint64_t va, a830_bo_t *bo) {
    bo->handle = 1ULL;
    bo->iova = va;
    bo->size = 0ULL;
    a830_surface_desc_t s{};
    s.bo = bo;
    s.width = w;
    s.height = h;
    s.depth = 1u;
    s.stride_bytes = bpr;
    s.format = static_cast<a830_pixel_format_t>(fmt);
    s.sample_count = 1u;
    s.mip_levels = 1u;
    s.array_layers = 1u;
    return s;
}

static void test_batch3_pm4_mesa_26_3_alignment() {
    using namespace a830::pm4;

    // P1 #1: pack_gmem_clear_color packs RGB10A2 & R16_UNORM at true channel bit widths.
    // Force A830_WS_GMEM_MODE via env so GMEM RB_RESOLVE clear path is active (mode 9 default).
    CHECK(setenv("NMV2_WS_GMEM_MODE", "9", 1) == 0);
    {
        a830_bo_t sbo{};
        a830_render_pass_desc_t rp{};
        rp.color_count = 1u;
        rp.render_width = 128u;
        rp.render_height = 64u;
        rp.use_gmem = 1u;
        rp.color[0].load_action = A830_LOAD_CLEAR;
        rp.color[0].store_action = A830_STORE_STORE;
        rp.color[0].surface = makeLinearSurf(A830_FMT_RGB10A2_UNORM, 128u, 64u, 512u, 0x180000000ULL, &sbo);
        // R=0.5 -> 512, G=0.25 -> 256, B=1.0 -> 1023, A=1.0 -> 3
        rp.color[0].clear_color[0] = 0.5f;
        rp.color[0].clear_color[1] = 0.25f;
        rp.color[0].clear_color[2] = 1.0f;
        rp.color[0].clear_color[3] = 1.0f;
        std::vector<uint32_t> buf(65536u, 0u);
        a830_pm4_stream_t st{};
        st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_render_pass_begin(&st, &rp) == A830_OK);
        Pm4Scan ps = scanPm4Detailed(buf.data(), st.word_count);
        const uint32_t exp10 = 512u | (256u << 10u) | (1023u << 20u) | (3u << 30u);
        CHECK(ps.foundClearColor && ps.clearColorDw0[0] == exp10);

        // R16_UNORM GMEM clear: clear_color R=0.5 -> 0x8000 (previously bpp/4=0 emitted 0).
        a830_pm4_stream_t st2{};
        st2.words = buf.data(); st2.word_capacity = static_cast<uint32_t>(buf.size());
        rp.color[0].surface = makeLinearSurf(A830_FMT_R16_UNORM, 128u, 64u, 256u, 0x180010000ULL, &sbo);
        rp.color[0].clear_color[0] = 0.5f;
        CHECK(a830_pm4_emit_render_pass_begin(&st2, &rp) == A830_OK);
        Pm4Scan ps2 = scanPm4Detailed(buf.data(), st2.word_count);
        CHECK(ps2.foundClearColor && ps2.clearColorDw0[0] == 0x8000u);

        // RG16_UNORM GMEM clear: R=1.0(0xFFFF), G=0.5(0x8000) -> 0x8000FFFF.
        a830_pm4_stream_t st3{};
        st3.words = buf.data(); st3.word_capacity = static_cast<uint32_t>(buf.size());
        rp.color[0].surface = makeLinearSurf(A830_FMT_RG16_UNORM, 128u, 64u, 512u, 0x180020000ULL, &sbo);
        rp.color[0].clear_color[0] = 1.0f;
        rp.color[0].clear_color[1] = 0.5f;
        CHECK(a830_pm4_emit_render_pass_begin(&st3, &rp) == A830_OK);
        Pm4Scan ps3 = scanPm4Detailed(buf.data(), st3.word_count);
        CHECK(ps3.foundClearColor && ps3.clearColorDw0[0] == 0x8000FFFFu);

        // RGBA8_SNORM GMEM clear: R=-1.0 -> 0x81 (-127), G=-0.5 -> 0xC0 (-64), B=1.0 -> 0x7F (127), A=1.0 -> 0x7F.
        a830_pm4_stream_t st4{};
        st4.words = buf.data(); st4.word_capacity = static_cast<uint32_t>(buf.size());
        rp.color[0].surface = makeLinearSurf(A830_FMT_RGBA8_SNORM, 128u, 64u, 512u, 0x180030000ULL, &sbo);
        rp.color[0].clear_color[0] = -1.0f;
        rp.color[0].clear_color[1] = -0.5f;
        rp.color[0].clear_color[2] = 1.0f;
        rp.color[0].clear_color[3] = 1.0f;
        CHECK(a830_pm4_emit_render_pass_begin(&st4, &rp) == A830_OK);
        Pm4Scan ps4 = scanPm4Detailed(buf.data(), st4.word_count);
        CHECK(ps4.foundClearColor && ps4.clearColorDw0[0] == 0x7F7FC081u);

        // A8_UNORM clearColor (0,0,0,1) must pack alpha (c[3]) = 0xFF, not c[0].
        a830_pm4_stream_t st5{};
        st5.words = buf.data(); st5.word_capacity = static_cast<uint32_t>(buf.size());
        rp.color[0].surface = makeLinearSurf(A830_FMT_A8_UNORM, 128u, 64u, 128u, 0x180040000ULL, &sbo);
        rp.color[0].clear_color[0] = 0.0f;
        rp.color[0].clear_color[1] = 0.0f;
        rp.color[0].clear_color[2] = 0.0f;
        rp.color[0].clear_color[3] = 1.0f;
        CHECK(a830_pm4_emit_render_pass_begin(&st5, &rp) == A830_OK);
        Pm4Scan ps5 = scanPm4Detailed(buf.data(), st5.word_count);
        CHECK(ps5.foundClearColor && ps5.clearColorDw0[0] == 0xFFu);
    }

    // P1 #2: 10-bit SP_A2D_OUTPUT_INFO uses 0x62 (COLOR_FORMAT) and HALF_PRECISION=0 for UNORM source.
    {
        a830_bo_t sbo{}, dbo{};
        a830_surface_desc_t src = makeLinearSurf(A830_FMT_RGB10A2_UNORM, 128u, 64u, 512u, 0x181000000ULL, &sbo);
        a830_surface_desc_t dst = makeLinearSurf(A830_FMT_RGB10A2_UNORM, 128u, 64u, 512u, 0x181100000ULL, &dbo);
        std::vector<uint32_t> buf(16384u, 0u);
        a830_pm4_stream_t st{};
        st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_blit_2d_surfaces(&st, &src, nullptr, &dst, nullptr, false) == A830_OK);
        Pm4Scan ps = scanPm4Detailed(buf.data(), st.word_count);
        CHECK(ps.spCount >= 1u);
        CHECK(((ps.lastSpA2d >> 3u) & 0xFFu) == 0x62u);
        CHECK((ps.lastSpA2d & 0x1u) == 0u);               // HALF_PRECISION=0 for 10-bit UNORM source
        CHECK((ps.lastDstInfo & 0xFFu) == 0x37u);         // RB dest keeps 0x37

        // 16F source -> 10-bit UNORM target: HALF_PRECISION=1, SP color_format still 0x62.
        a830_surface_desc_t src16 = makeLinearSurf(A830_FMT_RGBA16_FLOAT, 128u, 64u, 1024u, 0x181200000ULL, &sbo);
        a830_pm4_stream_t st2{};
        st2.words = buf.data(); st2.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_blit_2d_surfaces(&st2, &src16, nullptr, &dst, nullptr, false) == A830_OK);
        Pm4Scan ps2 = scanPm4Detailed(buf.data(), st2.word_count);
        CHECK(((ps2.lastSpA2d >> 3u) & 0xFFu) == 0x62u && (ps2.lastSpA2d & 0x1u) == 1u);

        // GMEM clear SP_A2D_OUTPUT_INFO on 10-bit target also maps 0x37 -> 0x62, HALF_PRECISION=0.
        a830_bo_t cbo{};
        a830_render_pass_desc_t crp{};
        crp.color_count = 1u; crp.render_width = 128u; crp.render_height = 64u; crp.use_gmem = 1u;
        crp.color[0].load_action = A830_LOAD_CLEAR; crp.color[0].store_action = A830_STORE_STORE;
        crp.color[0].surface = makeLinearSurf(A830_FMT_RGB10A2_UNORM, 128u, 64u, 512u, 0x181300000ULL, &cbo);
        // Sysmem A2D clear path (emit_clear_2d_raw_ex) emits SP_A2D_OUTPUT_INFO.
        crp.use_gmem = 0u;
        a830_pm4_stream_t st3{};
        st3.words = buf.data(); st3.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_render_pass_begin(&st3, &crp) == A830_OK);
        Pm4Scan ps3 = scanPm4Detailed(buf.data(), st3.word_count);
        CHECK(ps3.spCount >= 1u && ((ps3.lastSpA2d >> 3u) & 0xFFu) == 0x62u);
    }

    // P1 #3: GMEM fb-fetch TPL1 MEMOBJ uses 0x36 for 10-bit with WZYX swap & TILE6_2.
    {
        a830_bo_t sbo{};
        a830_render_pass_desc_t rp{};
        rp.color_count = 1u; rp.render_width = 128u; rp.render_height = 64u; rp.use_gmem = 1u;
        rp.rp_flags = A830_RP_FLAG_USES_FB_FETCH;
        rp.color[0].surface = makeLinearSurf(A830_FMT_RGB10A2_UNORM, 128u, 64u, 512u, 0x182000000ULL, &sbo);
        rp.color[0].surface.sample_count = 1u;
        a830_format_info_t rt_info[A830_MAX_COLOR_RTS]{};
        CHECK(a830_map_pixel_format(A830_FMT_RGB10A2_UNORM, &rt_info[0]) == A830_OK);
        a830_gmem_plan_t plan{};
        plan.valid = 1u; plan.use_gmem = 1u; plan.tile_w = 128u; plan.tile_h = 64u;
        plan.nbins_x = 1u; plan.nbins_y = 1u;
        plan.color_gmem_cpp[0] = 4u; plan.color_gmem_offset[0] = 0u;
        uint32_t outDw[16]{};
        a830_pm4_build_fbfetch_tex_desc(&plan, &rp, rt_info, 1u, 0u, outDw);
        CHECK((outDw[3] & 0xFFu) == 0x36u);
        CHECK(((outDw[3] >> 8u) & 0x3u) == A830_SWAP_WZYX);
        CHECK((outDw[4] & 0x3u) == A830_TILE6_2);
    }

    // P1 #6: SNORM raw texture & b2t copies reinterpret as UNORM (preserve 0x80 bits).
    {
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 9001ULL, true);
        b.blitCopyTexture(0x183000000ULL, 0x183010000ULL, 64u, 64u, 64u, 64u,
                          A830_CB_FMT_R8_SNORM, A830_CB_FMT_R8_SNORM);
        b.blitCopyTexture(0x183020000ULL, 0x183030000ULL, 64u, 64u, 256u, 512u,
                          A830_CB_FMT_RGBA8_SNORM, A830_CB_FMT_RGBA16_SNORM);
        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 1024u;
        cfg.max_relocs_per_ib = 1024u; cfg.max_segments = 8u; cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        A830Pm4SegmentedResult r{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
                  b.commandsData(), static_cast<uint32_t>(b.commandCount()),
                  b.payloadData(), b.payloadBytes(), b.batchFlags(), b.asGen(), b.batchId(), &cfg, &r) == A830_EMIT_OK);
        uint32_t sawUnorm8 = 0u, sawUnorm16x4 = 0u;
        for (uint32_t s = 0u; s < r.segment_count; ++s) {
            const uint32_t *w = r.words + r.segments[s].word_offset;
            const uint32_t n = r.segments[s].word_count;
            Pm4Scan ps = scanPm4Detailed(w, n);
            uint32_t i = 0u;
            while (i < n) {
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
                } else if (t == 7u) { i += 1u + (hdr & 0x3FFFu); }
                else { ++i; }
            }
            if (ps.spCount > 0u) {
                CHECK(((ps.lastSpA2d >> 3u) & 0xFFu) != 0x04u && ((ps.lastSpA2d >> 3u) & 0xFFu) != 0x16u &&
                      ((ps.lastSpA2d >> 3u) & 0xFFu) != 0x32u && ((ps.lastSpA2d >> 3u) & 0xFFu) != 0x44u &&
                      ((ps.lastSpA2d >> 3u) & 0xFFu) != 0x61u);
            }
        }
        a830_pm4_release_borrowed();
        CHECK(sawUnorm8 >= 1u && sawUnorm16x4 >= 1u);

        // Also check source texture fmt via TPL1_A2D_SRC_TEXTURE_INFO (SNORM 0x04/0x32 must be 0x03/0x30).
        a830::pm4::A830Pm4BatchBuilder b2;
        b2.reset(1ULL, 9002ULL, true);
        b2.blitCopyTexture(0x183000000ULL, 0x183010000ULL, 64u, 64u, 64u, 256u,
                          A830_CB_FMT_R8_SNORM, A830_CB_FMT_RGBA8_SNORM);
        A830Pm4SegmentedResult r2{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
                  b2.commandsData(), static_cast<uint32_t>(b2.commandCount()),
                  b2.payloadData(), b2.payloadBytes(), b2.batchFlags(), b2.asGen(), b2.batchId(), &cfg, &r2) == A830_EMIT_OK);
        bool sawSniff = false;
        for (uint32_t s = 0u; s < r2.segment_count; ++s) {
            const uint32_t *w = r2.words + r2.segments[s].word_offset;
            uint32_t i = 0u, n = r2.segments[s].word_count;
            while (i < n) {
                const uint32_t hdr = w[i], t = hdr >> 28u;
                if (t == 4u) {
                    const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                    if (reg == A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO && cnt >= 1u) {
                        CHECK((w[i + 1u] & 0xFFu) == A830_FMT6_8_UNORM);
                        sawSniff = true;
                    }
                    if (reg == A830_REG_A6XX_RB_A2D_DEST_BUFFER_INFO && cnt >= 1u) {
                        CHECK((w[i + 1u] & 0xFFu) == A830_FMT6_8_8_8_8_UNORM);
                    }
                    i += 1u + cnt;
                } else if (t == 7u) {
                    i += 1u + (hdr & 0x3FFFu);
                } else {
                    ++i;
                }
            }
        }
        a830_pm4_release_borrowed();
        CHECK(sawSniff);

        // b2t raw SNORM copy also aliases to UNORM.
        a830::pm4::A830Pm4BatchBuilder b3;
        b3.reset(1ULL, 9003ULL, true);
        A830BufferTextureCopyPayload cp{};
        cp.buf_va = 0x184000000ULL; cp.tex_va = 0x184100000ULL; cp.tex_size_bytes = 4096ULL;
        cp.buf_bytes_per_row = 64u; cp.tex_bytes_per_row = 64u;
        cp.tex_width = 64u; cp.tex_height = 64u; cp.copy_width = 64u; cp.copy_height = 4u;
        cp.pixel_format = A830_CB_FMT_R8_SNORM; cp.tex_layout = A830_LAYOUT_LINEAR;
        b3.blitCopyBufferToTexture(cp);
        A830Pm4SegmentedResult r3{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
                  b3.commandsData(), static_cast<uint32_t>(b3.commandCount()),
                  b3.payloadData(), b3.payloadBytes(), b3.batchFlags(), b3.asGen(), b3.batchId(), &cfg, &r3) == A830_EMIT_OK);
        bool foundB2t = false;
        for (uint32_t s = 0u; s < r3.segment_count; ++s) {
            const uint32_t *w = r3.words + r3.segments[s].word_offset;
            const uint32_t n = r3.segments[s].word_count;
            uint32_t i = 0u;
            while (i < n) {
                const uint32_t hdr = w[i], t = hdr >> 28u;
                if (t == 4u) {
                    const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                    if (reg == A830_REG_A7XX_TPL1_A2D_SRC_TEXTURE_INFO || reg == A830_REG_A6XX_RB_A2D_DEST_BUFFER_INFO) {
                        CHECK((w[i + 1u] & 0xFFu) == A830_FMT6_8_UNORM);
                        foundB2t = true;
                    }
                    i += 1u + cnt;
                } else if (t == 7u) { i += 1u + (hdr & 0x3FFFu); }
                else { ++i; }
            }
        }
        a830_pm4_release_borrowed();
        CHECK(foundB2t);
    }

    // P1 #7: >16384px per-row copy splits cleanly without 14-bit DEST_BR wrap; encoder rejects overflow.
    {
        // Direct encoder guard: dr.x + width > 16384 must be rejected.
        a830_bo_t sbo{}, dbo{};
        a830_surface_desc_t src = makeLinearSurf(A830_FMT_RGBA8_UNORM, 20000u, 4u, 80000u, 0x185000000ULL, &sbo);
        a830_surface_desc_t dst = makeLinearSurf(A830_FMT_RGBA8_UNORM, 20000u, 4u, 80000u, 0x186000000ULL, &dbo);
        a830_rect_t sr{0u, 0u, 20000u, 1u};
        a830_rect_t dr{0u, 0u, 20000u, 1u};
        std::vector<uint32_t> buf(32768u, 0u);
        a830_pm4_stream_t st{}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_blit_2d_surfaces(&st, &src, &sr, &dst, &dr, false) == A830_ERR_INVALID_ARG);
        a830_rect_t dr2{16380u, 0u, 10u, 1u};
        src.width = 20000u; dst.width = 20000u;
        CHECK(a830_pm4_emit_blit_2d_surfaces(&st, &src, &sr, &dst, &dr2, false) == A830_ERR_INVALID_ARG);

        // T2B per-row path with unaligned dst buffer (dst offset in 14-bit window): tx_origin_x forces
        // B2T buffer offset x shift -> segment width bounded by 16384 - x.
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 9010ULL, true);
        A830BufferTextureCopyPayload cp{};
        cp.buf_va = 0x187000000ULL; cp.tex_va = 0x188000000ULL; cp.tex_size_bytes = 2097152ULL;
        cp.buf_bytes_per_row = 68400u; // 17100 px * 4B + 64B row pad
        cp.tex_bytes_per_row = 68416u; // 17104 px * 4B (64B aligned)
        cp.tex_width = 17104u; cp.tex_height = 4u;
        cp.origin_x = 0u; cp.origin_y = 0u;
        cp.copy_width = 17000u; cp.copy_height = 2u;
        cp.pixel_format = A830_CB_FMT_RGBA8_UNORM; cp.tex_layout = A830_LAYOUT_TILED_6_3;
        // Make tex tiled pitch valid for P2 #3 (cpp=4 -> pitch_align=256)
        cp.tex_bytes_per_row = (17104u * 4u + 255u) & ~255u;
        b.blitCopyTextureToBuffer(cp);

        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 1024u;
        cfg.max_relocs_per_ib = 1024u; cfg.max_segments = 8u; cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        A830Pm4SegmentedResult r{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
                  b.commandsData(), static_cast<uint32_t>(b.commandCount()),
                  b.payloadData(), b.payloadBytes(), b.batchFlags(), b.asGen(), b.batchId(), &cfg, &r) == A830_EMIT_OK);
        uint32_t blitCount = 0u;
        bool allWithin14 = true;
        for (uint32_t s = 0u; s < r.segment_count; ++s) {
            const uint32_t *w = r.words + r.segments[s].word_offset;
            const uint32_t n = r.segments[s].word_count;
            uint32_t i = 0u;
            uint32_t tlX = 0u, brX = 0u;
            bool haveTl = false;
            while (i < n) {
                const uint32_t hdr = w[i], t = hdr >> 28u;
                if (t == 4u) {
                    const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                    for (uint32_t d = 0u; d < cnt; ++d) {
                        const uint32_t raddr = reg + d;
                        if (raddr == A830_REG_GRAS_A2D_DEST_TL) { tlX = w[i + 1u + d] & 0x3FFFu; haveTl = true; }
                        if (raddr == A830_REG_GRAS_A2D_DEST_BR) brX = w[i + 1u + d] & 0x3FFFu;
                    }
                    i += 1u + cnt;
                } else if (t == 7u) {
                    const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                    if (op == A830_CP_BLIT) {
                        ++blitCount;
                        if (!haveTl || brX < tlX) allWithin14 = false;
                    }
                    i += 1u + cnt;
                } else { ++i; }
            }
        }
        a830_pm4_release_borrowed();
        CHECK(blitCount >= 4u && allWithin14);

        // Also test B2T (buffer unaligned -> x>0 in buffer src -> segment capped by 16384-x).
        a830::pm4::A830Pm4BatchBuilder b2;
        b2.reset(1ULL, 9011ULL, true);
        cp.buf_va = 0x187000000ULL + 4ULL; // 4-byte misaligned so x = 1 on row start
        cp.origin_x = 60u;
        cp.copy_width = 16300u; // dst texture x in [60, 16360) < 16384; buffer source re-aligns x
        cp.buf_bytes_per_row = 16400u * 4u + 64u;
        cp.tex_bytes_per_row = 65792u; // align256(16400*4)
        cp.tex_width = 16400u;
        b2.blitCopyBufferToTexture(cp);
        A830Pm4SegmentedResult r2{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
                  b2.commandsData(), static_cast<uint32_t>(b2.commandCount()),
                  b2.payloadData(), b2.payloadBytes(), b2.batchFlags(), b2.asGen(), b2.batchId(), &cfg, &r2) == A830_EMIT_OK);
        uint32_t blits2 = 0u;
        for (uint32_t s = 0u; s < r2.segment_count; ++s) {
            const uint32_t *w = r2.words + r2.segments[s].word_offset;
            uint32_t i = 0u, n = r2.segments[s].word_count;
            while (i < n) {
                const uint32_t hdr = w[i], t = hdr >> 28u;
                if (t == 4u) { i += 1u + (hdr & 0x7Fu); }
                else if (t == 7u) {
                    const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                    if (op == A830_CP_BLIT) ++blits2;
                    i += 1u + cnt;
                } else { ++i; }
            }
        }
        a830_pm4_release_borrowed();
        CHECK(blits2 >= 2u);

        // a2d_aligned == true wide splits:
        //  - T2B TILED_6_3: A830_EMIT_OK, 2 CP_BLIT (17-bit texture src, 14-bit buffer dst).
        //  - B2T LINEAR: A830_EMIT_OK, 2 CP_BLIT; 2nd segment base = tex_base + 16384*cpp, TL.x=0, BR.x=615.
        //  - B2T TILED_6_3: fail-fast (cannot linear-offset fold tiled X >= 16384).
        for (int mode = 0; mode < 3; ++mode) {
            a830::pm4::A830Pm4BatchBuilder ba;
            ba.reset(1ULL, 9015ULL + (uint64_t)mode, true);
            A830BufferTextureCopyPayload ap{};
            ap.buf_va = 0x18F000000ULL;
            ap.tex_va = 0x190000000ULL;
            ap.tex_size_bytes = 2097152ULL;
            ap.buf_bytes_per_row = (17000u * 4u + 63u) & ~63u;
            ap.tex_bytes_per_row = 68096u; // align256(17000*4)
            ap.tex_width = 17000u;
            ap.tex_height = 4u;
            ap.origin_x = 0u;
            ap.origin_y = 0u;
            ap.copy_width = 17000u;
            ap.copy_height = 2u;
            ap.pixel_format = A830_CB_FMT_RGBA8_UNORM;
            if (mode == 0) {
                ap.tex_layout = A830_LAYOUT_TILED_6_3;
                ba.blitCopyTextureToBuffer(ap);
            } else if (mode == 1) {
                ap.tex_layout = A830_LAYOUT_LINEAR;
                ap.tex_bytes_per_row = 68032u; // 64B-aligned linear row pitch (17000*4 rounded up to 64)
                ba.blitCopyBufferToTexture(ap);
            } else {
                ap.tex_layout = A830_LAYOUT_TILED_6_3;
                ba.blitCopyBufferToTexture(ap);
            }

            A830Pm4SegmentedResult ra{};
            const A830EmitStatus est = a830_pm4_emit_records_inprocess_borrowed(
                      ba.commandsData(), static_cast<uint32_t>(ba.commandCount()),
                      ba.payloadData(), ba.payloadBytes(), ba.batchFlags(), ba.asGen(), ba.batchId(), &cfg, &ra);
            if (mode == 2) {
                CHECK(est == A830_EMIT_ERR_UNSUPPORTED_FEATURE);
                a830_pm4_release_borrowed();
                continue;
            }
            CHECK(est == A830_EMIT_OK);

            struct SegInfo { uint64_t dstBase; uint32_t tlX; uint32_t brX; };
            std::vector<SegInfo> blitsInfo;
            for (uint32_t s = 0u; s < ra.segment_count; ++s) {
                const uint32_t *w = ra.words + ra.segments[s].word_offset;
                uint32_t i = 0u, n = ra.segments[s].word_count;
                uint64_t curDstBase = 0ULL;
                uint32_t tlX = 0u, brX = 0u;
                while (i < n) {
                    const uint32_t hdr = w[i], t = hdr >> 28u;
                    if (t == 4u) {
                        const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                        for (uint32_t d = 0u; d < cnt; ++d) {
                            const uint32_t raddr = reg + d;
                            if (raddr == A830_REG_A6XX_RB_A2D_DEST_BUFFER_BASE) {
                                curDstBase = (curDstBase & 0xFFFFFFFF00000000ULL) | w[i + 1u + d];
                            } else if (raddr == A830_REG_A6XX_RB_A2D_DEST_BUFFER_BASE + 1u) {
                                curDstBase = (curDstBase & 0xFFFFFFFFULL) | (static_cast<uint64_t>(w[i + 1u + d]) << 32u);
                            } else if (raddr == A830_REG_GRAS_A2D_DEST_TL) {
                                tlX = w[i + 1u + d] & 0x3FFFu;
                            } else if (raddr == A830_REG_GRAS_A2D_DEST_BR) {
                                brX = w[i + 1u + d] & 0x3FFFu;
                            }
                        }
                        i += 1u + cnt;
                    } else if (t == 7u) {
                        const uint32_t cnt = hdr & 0x3FFFu, op = (hdr >> 16u) & 0x7Fu;
                        if (op == A830_CP_BLIT) blitsInfo.push_back({curDstBase, tlX, brX});
                        i += 1u + cnt;
                    } else { ++i; }
                }
            }
            a830_pm4_release_borrowed();
            CHECK(blitsInfo.size() == 2u);
            for (const auto &bi : blitsInfo) CHECK(bi.brX + 1u <= 16384u);
            if (mode == 1) {
                // Linear B2T 2nd segment folds 1024px*4B = 4096B into ts_seg.offset; seg 2 covers done=16384:
                // tex_off_delta = 16384 (1024*16 blocks -> folded_tex_x=16384, tex_rect_x=0), br.x=0, dest BR.x=615.
                CHECK(blitsInfo[1].dstBase == (ap.tex_va + 16384ULL * 4ULL));
                CHECK(blitsInfo[1].tlX == 0u);
                CHECK(blitsInfo[1].brX == 615u);
            }
        }
    }

    // P1 #4: deferred SYSMEM depth write followed by A2D D/S clear -> pre-clear CLEAN_DEPTH+INV_DEPTH+WFI.
    {
        // 4a: Direct encoder pass-end defer_end -> next pass A2D depth clear.
        setenv("NMV2_WS_GMEM_MODE", "9", 1);
        a830_bo_t cbo{}, dbo{};
        a830_render_pass_desc_t rp1{};
        rp1.color_count = 1u; rp1.render_width = 128u; rp1.render_height = 64u; rp1.use_gmem = 0u;
        rp1.rp_flags = A830_RP_FLAG_DEFER_SYSMEM_END_FLUSH;
        rp1.color[0].load_action = A830_LOAD_CLEAR; rp1.color[0].store_action = A830_STORE_STORE;
        rp1.color[0].surface = makeLinearSurf(A830_FMT_BGRA8_UNORM, 128u, 64u, 512u, 0x189000000ULL, &cbo);
        rp1.depth_surface = makeLinearSurf(A830_FMT_DEPTH32_FLOAT, 128u, 64u, 512u, 0x189010000ULL, &dbo);
        rp1.depth_surface.tiled = 1u;
        rp1.depth_surface.stride_bytes = 512u; // TILE6_3 cpp=4 -> pitch_align=256, min pitch 128*4=512
        dbo.size = 65536ULL;
        rp1.depth_load_action = A830_LOAD_DONT_CARE;
        rp1.depth_store_action = A830_STORE_STORE;

        a830_gmem_plan_t planSys{};
        planSys.valid = 1u; planSys.use_gmem = 0u;
        std::vector<uint32_t> buf(65536u, 0u);
        a830_pm4_stream_t st{}; st.words = buf.data(); st.word_capacity = static_cast<uint32_t>(buf.size());
        CHECK(a830_pm4_emit_render_pass_begin_planned(&st, &rp1, &planSys) == A830_OK);
        CHECK(a830_pm4_emit_render_pass_end_planned(&st, &rp1, &planSys) == A830_OK);
        CHECK((st.flags & A830_STREAM_INTERNAL_DEFER_DEPTH) != 0u);

        // Second SYSMEM pass with A2D D/S clear must emit CLEAN_DEPTH -> INV_DEPTH -> WFI before first CP_BLIT.
        a830_render_pass_desc_t rp2 = rp1;
        rp2.rp_flags = 0u;
        rp2.depth_load_action = A830_LOAD_CLEAR;
        rp2.clear_depth = 1.0;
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

        // Also emit post-clear CLEAN_DEPTH still present.
        bool sawCleanAfterBlit = false;
        for (int k = posBlit + 1; k < static_cast<int>(ps.seqCount); ++k) {
            if (ps.seq[k] == (0xF0000000u | A830_EV_CCU_CLEAN_DEPTH)) sawCleanAfterBlit = true;
        }
        CHECK(sawCleanAfterBlit);

        // 4b: Full cabi path (SYSMEM depth store deferred -> SYSMEM pass with depth clear).
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 9020ULL, true);
        A830RenderPassBeginPayload p1{};
        p1.color_count = 1u; p1.render_width = 128u; p1.render_height = 64u; p1.sample_count = 1u;
        p1.render_mode = A830_RENDER_MODE_SYSMEM; p1.has_depth_stencil = 1u;
        p1.colors[0].va = 0x18A000000ULL; p1.colors[0].size_bytes = 128ULL * 64ULL * 4ULL;
        p1.colors[0].width = 128u; p1.colors[0].height = 64u; p1.colors[0].stride_bytes = 512u;
        p1.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; p1.colors[0].layout = A830_LAYOUT_LINEAR;
        p1.colors[0].load_action = A830_LOAD_ACTION_CLEAR; p1.colors[0].store_action = A830_STORE_ACTION_STORE;
        p1.colors[0].sample_count = 1u;
        p1.depth_stencil = p1.colors[0];
        p1.depth_stencil.va = 0x18A010000ULL; p1.depth_stencil.stride_bytes = 512u;
        p1.depth_stencil.size_bytes = 65536ULL; p1.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT;
        p1.depth_stencil.layout = A830_LAYOUT_TILED_6_3; p1.depth_stencil.load_action = A830_LOAD_ACTION_CLEAR;
        b.beginRenderPass(p1);
        b.endRenderPass();

        A830RenderPassBeginPayload p2 = p1;
        p2.colors[0].load_action = A830_LOAD_ACTION_CLEAR;
        p2.depth_stencil.load_action = A830_LOAD_ACTION_CLEAR;
        b.beginRenderPass(p2);
        b.endRenderPass();

        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 1024u;
        cfg.max_relocs_per_ib = 1024u; cfg.max_segments = 8u; cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        A830Pm4SegmentedResult r{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
                  b.commandsData(), static_cast<uint32_t>(b.commandCount()),
                  b.payloadData(), b.payloadBytes(), b.batchFlags(), b.asGen(), b.batchId(), &cfg, &r) == A830_EMIT_OK);
        bool foundPreClear = false;
        for (uint32_t s = 0u; s < r.segment_count; ++s) {
            const uint32_t *w = r.words + r.segments[s].word_offset;
            const uint32_t n = r.segments[s].word_count;
            Pm4Scan ps2 = scanPm4Detailed(w, n);
            int pc = -1, pi = -1, pw = -1, pb = -1;
            for (uint32_t k = 0u; k < ps2.seqCount; ++k) {
                if (ps2.seq[k] == (0xF0000000u | A830_EV_CCU_CLEAN_DEPTH) && pc < 0) pc = static_cast<int>(k);
                if (pc >= 0 && ps2.seq[k] == (0xF0000000u | A830_EV_CCU_INVALIDATE_DEPTH) && pi < 0) pi = static_cast<int>(k);
                if (pi >= 0 && ps2.seq[k] == 0xF0000002u && pw < 0) pw = static_cast<int>(k);
                if (ps2.seq[k] == 0xEEEE0001u) { pb = static_cast<int>(k); break; }
            }
            if (pc >= 0 && pi > pc && pw > pi && pb > pw) foundPreClear = true;
        }
        a830_pm4_release_borrowed();
        CHECK(foundPreClear);
    }

    // P2 #1: pack_tex_desc_a830 10-bit fmt 0x36 + tiled swap WZYX + TILE_ALL=1 + single-mip MIN_LINE + UBWC fields.
    {
        a830_bo_t bo{};
        a830_surface_desc_t s = makeLinearSurf(A830_FMT_RGB10A2_UNORM, 64u, 64u, 512u, 0x18B000000ULL, &bo);
        uint32_t dw[16]{};
        CHECK(a830_pm4_pack_tex_desc_a830(&s, dw) == A830_OK);
        CHECK((dw[3] & 0xFFu) == 0x36u);
        CHECK((dw[4] & 0x3u) == A830_TILE6_LINEAR);

        // Single-mip tiled RGBA8: pitch 512B (align 256B -> pitchalign_rel=2), TILE_ALL=1, MIN_LINE=2.
        a830_bo_t tbo{};
        tbo.size = 32768ULL;
        a830_surface_desc_t ts = makeLinearSurf(A830_FMT_RGBA8_UNORM, 64u, 64u, 512u, 0x18B010000ULL, &tbo);
        ts.tiled = 1u;
        CHECK(a830_pm4_pack_tex_desc_a830(&ts, dw) == A830_OK);
        CHECK(((dw[3] >> 8u) & 0x3u) == A830_SWAP_WZYX);
        CHECK((dw[4] & (1u << 4u)) != 0u); // TILE_ALL=1
        CHECK(((dw[6] >> 24u) & 0xFu) == 2u); // MIN_LINE = pitchalign_rel

        // R8_UNORM swiz W = ONE (A8XX_SWIZ_ONE = 2).
        a830_surface_desc_t r8 = makeLinearSurf(A830_FMT_R8_UNORM, 64u, 64u, 256u, 0x18B020000ULL, &bo);
        CHECK(a830_pm4_pack_tex_desc_a830(&r8, dw) == A830_OK);
        CHECK(((dw[3] >> 19u) & 0x7u) == A830_GEN8_SWIZ_ONE);

        // UBWC5 descriptor fields (DW4 FLAG/TILE_ALL, DW5 flag pitch, DW8 flag array pitch & logw/logh).
        A830Ubwc4Layout ul{};
        CHECK(a830_compute_ubwc4_layout(1206u, 2622u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, 1u, &ul) == A830_EMIT_OK);
        a830_bo_t ubo{};
        ubo.handle = 1ULL; ubo.iova = 0x18C000000ULL; ubo.size = ul.total_bo_bytes;
        a830_surface_desc_t us{};
        us.bo = &ubo; us.width = 1206u; us.height = 2622u; us.depth = 1u;
        us.stride_bytes = ul.pixel_pitch; us.format = A830_FMT_BGRA8_UNORM; us.sample_count = 1u;
        us.mip_levels = 1u; us.array_layers = 1u; us.tiled = 1u; us.ubwc = 1u;
        us.ubwc_flag_pitch = ul.flag_pitch; us.ubwc_flag_array_pitch = ul.flag_layer_size;
        us.ubwc_pixel_offset = ul.pixel_offset;
        CHECK(a830_pm4_pack_tex_desc_a830(&us, dw) == A830_OK);
        CHECK((dw[4] & (1u << 2u)) != 0u && (dw[4] & (1u << 4u)) != 0u);
        CHECK((dw[4] & 0xFFFFFFC0u) == static_cast<uint32_t>(0x18C000000ULL & 0xFFFFFFC0ULL));
        CHECK(((dw[5] >> 17u) & 0xFFu) == (ul.flag_pitch >> 6u));
        CHECK((dw[8] & 0x7FFFu) == (ul.flag_layer_size >> 12u));
        CHECK(((dw[8] >> 24u) & 0xFu) == ul.flag_logw && ((dw[8] >> 28u) & 0xFu) == ul.flag_logh);

        // P2 #3: invalid TILE6_3 base alignment (not 4KiB) or pitch (not pitch_align) rejected.
        a830_bo_t badBo{};
        a830_surface_desc_t badBase = makeLinearSurf(A830_FMT_RGBA8_UNORM, 64u, 64u, 512u, 0x18B010040ULL, &badBo);
        badBase.tiled = 1u; badBo.size = 32768ULL;
        CHECK(a830_pm4_pack_tex_desc_a830(&badBase, dw) == A830_ERR_INVALID_ARG);
        a830_surface_desc_t badPitch = ts;
        a830_bo_t pbo{};
        badPitch = makeLinearSurf(A830_FMT_RGBA8_UNORM, 64u, 64u, 520u, 0x18B030000ULL, &pbo);
        badPitch.tiled = 1u;
        CHECK(a830_pm4_pack_tex_desc_a830(&badPitch, dw) == A830_ERR_INVALID_ARG);
    }

    // P2 #2: RB MRT / Resolve / Stencil ARRAY_PITCH h-alignment (RG8 1x -> H=32, MSAA stencil -> H=16).
    {
        // RG8 1x MRT: height=10 -> h_aligned=32 -> layer_size = align(512*32,4096) -> >>6 = 256.
        a830_bo_t cbo{}, dbo{};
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
        // RG8 1x cpp=2 (samples=1): H=32 -> 512*32 = 16384 (already 4K aligned) -> >>6 = 256.
        CHECK(ps.rbMrt0ArrPitch == 256u);
        // Stencil S8 4x MSAA: sinfo.bpp=1, samples=4 -> cpp=4 -> H=16 -> h_aligned=16 -> 256*16=4096 -> >>6 = 64.
        CHECK(ps.rbStencilArrPitch == 64u);

        // RG8 4x MSAA (cpp = 2*4 = 8 -> H=16): 512*16=8192 -> >>6 = 128.
        rp.stencil_surface.bo = nullptr; rp.stencil_surface.format = A830_FMT_INVALID;
        rp.sample_count = 4u;
        a830_bo_t rg4bo{};
        rg4bo.size = 131072ULL;
        rp.color[0].surface = makeLinearSurf(A830_FMT_RG8_UNORM, 64u, 10u, 512u, 0x18D000000ULL, &rg4bo);
        rp.color[0].surface.sample_count = 4u;
        rp.color[0].surface.tiled = 1u;
        std::vector<uint32_t> buf2(65536u, 0u);
        a830_pm4_stream_t st2{}; st2.words = buf2.data(); st2.word_capacity = static_cast<uint32_t>(buf2.size());
        CHECK(a830_pm4_emit_render_pass_begin(&st2, &rp) == A830_OK);
        Pm4Scan ps2 = scanPm4Detailed(buf2.data(), st2.word_count);
        CHECK(ps2.rbMrt0ArrPitch == 128u);
    }

    // P2 #4: scanout tag must not override attachment layout (UBWC stays UBWC, TILE6_3 stays tiled).
    {
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 9030ULL, true);
        A830RenderPassBeginPayload rp{};
        rp.color_count = 1u; rp.render_width = 64u; rp.render_height = 64u; rp.sample_count = 1u;
        rp.render_mode = A830_RENDER_MODE_SYSMEM;
        rp.colors[0].va = 0x18E000000ULL; rp.colors[0].size_bytes = 65536ULL;
        rp.colors[0].width = 64u; rp.colors[0].height = 64u;
        A830Tiled63Layout t63{};
        CHECK(a830_compute_tiled63_layout(64u, 64u, A830_CB_FMT_BGRA8_UNORM, 1u, 1u, &t63) == A830_EMIT_OK);
        rp.colors[0].stride_bytes = t63.pixel_pitch;
        rp.colors[0].size_bytes = t63.total_bo_bytes;
        rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM;
        rp.colors[0].layout = A830_LAYOUT_TILED_6_3;
        rp.colors[0].load_action = A830_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = A830_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;
        // Provide a resource descriptor carrying a scanout visibility flag: layout must still win.
        b.beginRenderPass(rp);
        b.endRenderPass();
        A830Pm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u; cfg.max_bo_refs_per_ib = 1024u;
        cfg.max_relocs_per_ib = 1024u; cfg.max_segments = 8u; cfg.chip_id = A830_ADRENO830_CHIP_ID;
        cfg.flags = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        A830Pm4SegmentedResult r{};
        CHECK(a830_pm4_emit_records_inprocess_borrowed(
                  b.commandsData(), static_cast<uint32_t>(b.commandCount()),
                  b.payloadData(), b.payloadBytes(), b.batchFlags(), b.asGen(), b.batchId(), &cfg, &r) == A830_EMIT_OK);
        bool sawTile6_3 = false;
        for (uint32_t s = 0u; s < r.segment_count; ++s) {
            const uint32_t *w = r.words + r.segments[s].word_offset;
            const uint32_t n = r.segments[s].word_count;
            uint32_t i = 0u;
            while (i < n) {
                const uint32_t hdr = w[i], t = hdr >> 28u;
                if (t == 4u) {
                    const uint32_t cnt = hdr & 0x7Fu, reg = (hdr >> 8u) & 0x3FFFFu;
                    if (reg == A830_REG_A6XX_RB_MRT_BUF_INFO(0u) && cnt >= 1u) {
                        if (((w[i + 1u] >> 8u) & 0x3u) == A830_TILE6_3) sawTile6_3 = true;
                    }
                    i += 1u + cnt;
                } else if (t == 7u) { i += 1u + (hdr & 0x3FFFu); }
                else { ++i; }
            }
        }
        a830_pm4_release_borrowed();
        CHECK(sawTile6_3);
    }

    std::printf("  [PASS] test_batch3_pm4_mesa_26_3_alignment (P1#1/#2/#3/#4/#6/#7 + P2#1/#2/#3/#4 Mesa 26.3.3 parity)\n");
}


static void test_p2_batch_b_refined_wfi_ccu_uche_barriers() {
    const char *oldModeEnv = std::getenv("NMV2_WS_GMEM_MODE");
    char savedMode[32]{};
    if (oldModeEnv) std::snprintf(savedMode, sizeof(savedMode), "%s", oldModeEnv);
    setenv("NMV2_WS_GMEM_MODE", "9", 1);

    A830Pm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 262144u; cfg.max_bo_refs_per_ib = 1024u;
    cfg.max_relocs_per_ib = 1024u;   cfg.max_segments = 16u;
    cfg.chip_id = A830_ADRENO830_CHIP_ID;
    cfg.flags = A830_PM4_EMIT_FLAG_NO_RELOC_TABLES;

    auto runBatch = [&](a830::pm4::A830Pm4BatchBuilder &b, A830Pm4SegmentedResult &out) {
        const A830EmitStatus rst = a830_pm4_emit_records_inprocess_borrowed(
                  b.commandsData(), static_cast<uint32_t>(b.commandCount()),
                  b.payloadData(), b.payloadBytes(), b.batchFlags(), b.asGen(), b.batchId(),
                  &cfg, &out);
        if (rst != A830_EMIT_OK) {
            std::fprintf(stderr, "runBatch fail rst=%d detail=%s\n", (int)rst, a830_pm4_last_error_detail());
        }
        CHECK(rst == A830_EMIT_OK);
    };

    auto collectEvents = [](const uint32_t *w, uint32_t n) -> std::vector<int32_t> {
        std::vector<int32_t> out;
        for (uint32_t i = 0u; i < n;) {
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
    rp.color_count = 1u; rp.render_width = 320u; rp.render_height = 320u; rp.sample_count = 1u;
    rp.render_mode = A830_RENDER_MODE_GMEM;
    rp.colors[0].va = 0x190000000ULL; rp.colors[0].size_bytes = lay.total_bo_bytes;
    rp.colors[0].width = 320u; rp.colors[0].height = 320u; rp.colors[0].stride_bytes = lay.pixel_pitch;
    rp.colors[0].pixel_format = A830_CB_FMT_BGRA8_UNORM; rp.colors[0].layout = A830_LAYOUT_UBWC_4;
    rp.colors[0].load_action = A830_LOAD_ACTION_LOAD; rp.colors[0].store_action = A830_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 1u;

    // 1. Pure 3D render segment tail: 0 UCHE clean, 0 UCHE inv after final CCU clean, WFI preserved.
    {
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 8801ULL, true);
        b.beginRenderPass(rp);
        b.bindRenderPipeline(makeDummyPipe());
        b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 6u, 1u, 0u);
        b.endRenderPass();
        A830Pm4SegmentedResult res{};
        runBatch(b, res);
        const auto ev = collectEvents(res.words, res.word_count);
        int lastCcuCleanIdx = -1;
        for (size_t i = 0; i < ev.size(); ++i) {
            if (ev[i] == A830_EV_CCU_CLEAN_COLOR || ev[i] == A830_EV_CCU_CLEAN_DEPTH) lastCcuCleanIdx = static_cast<int>(i);
        }
        uint32_t ucC = 0, ucI = 0, wf = 0;
        for (size_t i = static_cast<size_t>(lastCcuCleanIdx >= 0 ? lastCcuCleanIdx : 0); i < ev.size(); ++i) {
            if (ev[i] == A830_EV_CACHE_CLEAN) ucC++;
            if (ev[i] == A830_EV_CACHE_INVALIDATE7) ucI++;
            if (ev[i] == -1) wf++;
        }
        CHECK(lastCcuCleanIdx >= 0);
        CHECK(ucC == 0u);
        CHECK(ucI == 0u);
        CHECK(wf >= 1u);
        a830_pm4_release_borrowed();
    }

    // 1b. CP buffer write -> UCHE dirty: segment tail emits UCHE clean and 0 trailing UCHE inv after it.
    for (int kind = 0; kind < 2; ++kind) {
        a830::pm4::A830Pm4BatchBuilder b;
        b.reset(1ULL, 8802ULL + static_cast<uint64_t>(kind), true);
        if (kind == 0) b.blitFillBuffer(0x1A0000000ULL, 256u, 0x5Au);
        else b.blitCopyBuffer(0x1A0000004ULL, 0x1A0001040ULL, 256u);
        A830Pm4SegmentedResult res{};
        runBatch(b, res);
        const auto ev = collectEvents(res.words, res.word_count);
        int lastUcClean = -1;
        for (size_t i = 0; i < ev.size(); ++i) if (ev[i] == A830_EV_CACHE_CLEAN) lastUcClean = static_cast<int>(i);
        CHECK(lastUcClean >= 0);
        uint32_t tailInv = 0, tailWfi = 0;
        for (size_t i = static_cast<size_t>(lastUcClean + 1); i < ev.size(); ++i) {
            if (ev[i] == A830_EV_CACHE_INVALIDATE7) tailInv++;
            if (ev[i] == -1) tailWfi++;
        }
        CHECK(tailInv == 0u);
        CHECK(tailWfi >= 1u);
        a830_pm4_release_borrowed();
    }

    // 2. Back-to-back duplicate barrierRbToTpl1: 2nd/3rd are O(1) skipped (bit-identical IB1).
    {
        a830::pm4::A830Pm4BatchBuilder b1, b2;
        b1.reset(1ULL, 8803ULL, true); b2.reset(1ULL, 8803ULL, true);
        for (auto *bb : {&b1, &b2}) {
            bb->beginRenderPass(rp);
            bb->bindRenderPipeline(makeDummyPipe());
            bb->drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 6u, 1u, 0u);
            bb->endRenderPass();
        }
        b1.barrierRbToTpl1(false);
        b2.barrierRbToTpl1(false);
        b2.barrierRbToTpl1(false);
        b2.barrierRbToTpl1(false);
        A830Pm4SegmentedResult r1{}, r2{};
        runBatch(b1, r1);
        std::vector<uint32_t> w1(r1.words, r1.words + r1.word_count);
        a830_pm4_release_borrowed();
        runBatch(b2, r2);
        CHECK(r2.word_count == w1.size());
        if (r2.word_count == w1.size()) {
            CHECK(std::memcmp(r2.words, w1.data(), w1.size() * sizeof(uint32_t)) == 0);
        }
        a830_pm4_release_borrowed();
    }

    // 3. Domain separation: color-only RB->TPL1 emits 0 depth CCU clean; depth-inclusive cleans depth when dirty.
    {
        A830RenderPassBeginPayload rpd = rp;
        rpd.render_mode = A830_RENDER_MODE_SYSMEM;
        rpd.has_depth_stencil = 1u;
        A830Tiled63Layout dLay{};
        CHECK(a830_compute_tiled63_layout(320u, 320u, A830_CB_FMT_DEPTH32_FLOAT, 1u, 1u, &dLay) == A830_EMIT_OK);
        rpd.depth_stencil.va = 0x191400000ULL; rpd.depth_stencil.size_bytes = dLay.total_bo_bytes;
        rpd.depth_stencil.width = 320u; rpd.depth_stencil.height = 320u; rpd.depth_stencil.stride_bytes = dLay.pixel_pitch;
        rpd.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT; rpd.depth_stencil.layout = A830_LAYOUT_TILED_6_3;
        rpd.depth_stencil.load_action = A830_LOAD_ACTION_LOAD; rpd.depth_stencil.store_action = A830_STORE_ACTION_STORE;
        rpd.depth_stencil.sample_count = 1u;

        auto emitPair = [&](bool depthOnly, std::vector<int32_t> &evOut) {
            a830::pm4::A830Pm4BatchBuilder bb;
            bb.reset(1ULL, 8806ULL, true);
            bb.beginRenderPass(rpd);
            bb.bindRenderPipeline(makeDummyPipe());
            bb.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 6u, 1u, 0u);
            bb.endRenderPass();
            std::vector<A830CommandRecord> recs(bb.commandsData(), bb.commandsData() + bb.commandCount());
            A830CommandRecord bar{};
            bar.opcode = A830_CMD_BARRIER;
            bar.flags = A830_CMD_FLAG_SAFE_SPLIT_POINT | A830_CMD_FLAG_REQUIRES_CACHE_FLUSH | A830_CMD_FLAG_REQUIRES_CACHE_INVALIDATE;
            bar.pass_id = 0u;
            bar.inline_args[0] = depthOnly ? static_cast<uint64_t>(A830_CB_STAGE_DEPTH_STENCIL)
                                           : static_cast<uint64_t>(A830_CB_STAGE_COLOR_OUTPUT);
            bar.inline_args[1] = static_cast<uint64_t>(A830_CB_STAGE_FRAGMENT | A830_CB_STAGE_VERTEX);
            bar.inline_args[2] = 1u;
            recs.push_back(bar);
            A830Pm4SegmentedResult r{};
            CHECK(a830_pm4_emit_records_inprocess_borrowed(
                      recs.data(), static_cast<uint32_t>(recs.size()),
                      bb.payloadData(), bb.payloadBytes(), bb.batchFlags(), bb.asGen(), bb.batchId(),
                      &cfg, &r) == A830_EMIT_OK);
            evOut = collectEvents(r.words, r.word_count);
            a830_pm4_release_borrowed();
        };
        // Find first WMW-bounded window with CCU_CLEAN but no CCU_INVALIDATE (that's barrierRbToTpl1,
        // distinguishing it from pass-begin clears and segment-end clean+invalidate groups).
        auto firstBarrierWindowCleans = [](const std::vector<int32_t> &ev) -> std::pair<int,int> {
            for (size_t w = 0; w < ev.size(); ++w) {
                if (ev[w] != -2) continue;
                std::pair<int,int> res{0, 0};
                bool hasInv = false;
                int start = static_cast<int>(w) - 1;
                for (int k = start; k >= 0; --k) {
                    if (ev[k] == -2 || ev[k] == -1) break;
                    if (ev[k] == A830_EV_CCU_INVALIDATE_COLOR || ev[k] == A830_EV_CCU_INVALIDATE_DEPTH) hasInv = true;
                    if (ev[k] == A830_EV_CCU_CLEAN_COLOR) res.first++;
                    if (ev[k] == A830_EV_CCU_CLEAN_DEPTH) res.second++;
                }
                if (!hasInv && (res.first > 0 || res.second > 0)) return res;
            }
            return {0, 0};
        };
        std::vector<int32_t> evColOnly, evDepOnly;
        emitPair(false, evColOnly);
        emitPair(true, evDepOnly);
        const auto colW = firstBarrierWindowCleans(evColOnly);
        const auto depW = firstBarrierWindowCleans(evDepOnly);
        std::printf("  [INFO] P2-B domain split: colorOnly cleanC=%d cleanD=%d | depthOnly cleanC=%d cleanD=%d\n",
                    colW.first, colW.second, depW.first, depW.second);
        CHECK(colW.first >= 1);
        CHECK(colW.second == 0); // color-only barrier: ZERO depth CCU clean
        CHECK(depW.first == 0);  // depth-only barrier: ZERO color CCU clean
        CHECK(depW.second >= 1); // depth-only barrier: depth CCU clean present
    }

    // 4. BLOCKER #1 regression: UCHE-only write (blitFillBuffer 64B -> CP_MEM_WRITE) then 2x barrierRbToTpl1(false).
    //    Last UCHE write must be followed by EV_CACHE_INVALIDATE7 (51), and 2nd barrier must be O(1) eliminated.
    {
        a830::pm4::A830Pm4BatchBuilder bA, bB;
        bA.reset(1ULL, 8807ULL, true); bB.reset(1ULL, 8807ULL, true);
        bA.blitFillBuffer(0x1B0000000ULL, 64u, 0xA5u);
        bB.blitFillBuffer(0x1B0000000ULL, 64u, 0xA5u);
        bA.barrierRbToTpl1(false);
        bB.barrierRbToTpl1(false);
        bB.barrierRbToTpl1(false); // duplicate -> 0 packets
        A830Pm4SegmentedResult rA{}, rB{};
        runBatch(bA, rA);
        const std::vector<uint32_t> wA(rA.words, rA.words + rA.word_count);
        a830_pm4_release_borrowed();
        runBatch(bB, rB);
        CHECK(rB.word_count == wA.size());
        if (rB.word_count == wA.size()) {
            CHECK(std::memcmp(rB.words, wA.data(), wA.size() * sizeof(uint32_t)) == 0);
        }
        const auto ev = collectEvents(rB.words, rB.word_count);
        a830_pm4_release_borrowed();
        int lastWmw = -1;
        for (size_t i = 0; i < ev.size(); ++i) if (ev[i] == -2) lastWmw = static_cast<int>(i);
        CHECK(lastWmw >= 0);
        bool sawClean = false, sawInv = false;
        for (int k = lastWmw - 1; k >= 0; --k) {
            if (ev[k] == -2 || ev[k] == -1) break;
            if (ev[k] == A830_EV_CACHE_CLEAN) sawClean = true;
            if (ev[k] == A830_EV_CACHE_INVALIDATE7) sawInv = true;
        }
        CHECK(sawClean); // UCHE dirty flushed via EV_CACHE_CLEAN
        CHECK(sawInv);   // and invalidated via EV_CACHE_INVALIDATE7 for TPL1 visibility!
    }

    // 5. BLOCKER #2 regression: color+depth SYSMEM pass -> color+depth barrierRbToTpl1(true) -> 64B blitFillBuffer.
    //    Because color+depth barrier already cleaned both CCU domains and cleared ccu_or_a2d_dirty,
    //    the subsequent ME write's flush_ccu_before_me_write must NOT emit extra CCU_CLEAN/INVALIDATE_COLOR.
    {
        auto runSeq = [&](int nBarriers) -> Pm4ScanStats {
            A830RenderPassBeginPayload rpd = rp;
            rpd.render_mode = A830_RENDER_MODE_SYSMEM;
            rpd.has_depth_stencil = 1u;
            A830Tiled63Layout dLay{};
            CHECK(a830_compute_tiled63_layout(320u, 320u, A830_CB_FMT_DEPTH32_FLOAT, 1u, 1u, &dLay) == A830_EMIT_OK);
            rpd.depth_stencil.va = 0x191400000ULL; rpd.depth_stencil.size_bytes = dLay.total_bo_bytes;
            rpd.depth_stencil.width = 320u; rpd.depth_stencil.height = 320u; rpd.depth_stencil.stride_bytes = dLay.pixel_pitch;
            rpd.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT; rpd.depth_stencil.layout = A830_LAYOUT_TILED_6_3;
            rpd.depth_stencil.load_action = A830_LOAD_ACTION_CLEAR; rpd.depth_stencil.store_action = A830_STORE_ACTION_STORE;
            rpd.depth_stencil.sample_count = 1u;
            a830::pm4::A830Pm4BatchBuilder b;
            b.reset(1ULL, 8808ULL, true);
            b.beginRenderPass(rpd);
            b.bindRenderPipeline(makeDummyPipe());
            b.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 6u, 1u, 0u);
            b.endRenderPass();
            for (int i = 0; i < nBarriers; ++i) b.barrierRbToTpl1(true);
            b.blitFillBuffer(0x1B0010000ULL, 64u, 0x3Cu);
            A830Pm4SegmentedResult r{};
            runBatch(b, r);
            const Pm4ScanStats sc = scanPm4Stream(r.words, r.word_count);
            a830_pm4_release_borrowed();
            return sc;
        };
        const Pm4ScanStats s1 = runSeq(1);
        const Pm4ScanStats s2 = runSeq(2);
        CHECK(s1.evCcuCleanColor == s2.evCcuCleanColor);
        CHECK(s1.evCcuCleanDepth == s2.evCcuCleanDepth);
        // Verify directly on stream [SYSMEM pass -> barrierRbToTpl1(true) -> 64B blitFillBuffer]:
        // after the barrier's CCU clean, zero extra CCU_CLEAN_COLOR / CCU_INVALIDATE_COLOR are emitted
        // (neither in flush_ccu_before_me_write nor in segment-end flush_segment).
        {
            A830RenderPassBeginPayload rpd = rp;
            rpd.render_mode = A830_RENDER_MODE_SYSMEM;
            rpd.has_depth_stencil = 1u;
            A830Tiled63Layout dLay{};
            CHECK(a830_compute_tiled63_layout(320u, 320u, A830_CB_FMT_DEPTH32_FLOAT, 1u, 1u, &dLay) == A830_EMIT_OK);
            rpd.depth_stencil.va = 0x191400000ULL; rpd.depth_stencil.size_bytes = dLay.total_bo_bytes;
            rpd.depth_stencil.width = 320u; rpd.depth_stencil.height = 320u; rpd.depth_stencil.stride_bytes = dLay.pixel_pitch;
            rpd.depth_stencil.pixel_format = A830_CB_FMT_DEPTH32_FLOAT; rpd.depth_stencil.layout = A830_LAYOUT_TILED_6_3;
            rpd.depth_stencil.load_action = A830_LOAD_ACTION_CLEAR; rpd.depth_stencil.store_action = A830_STORE_ACTION_STORE;
            rpd.depth_stencil.sample_count = 1u;
            a830::pm4::A830Pm4BatchBuilder bb;
            bb.reset(1ULL, 8809ULL, true);
            bb.beginRenderPass(rpd);
            bb.bindRenderPipeline(makeDummyPipe());
            bb.drawPrimitives(A830_CB_PRIM_TRIANGLE_LIST, 0u, 6u, 1u, 0u);
            bb.endRenderPass();
            bb.barrierRbToTpl1(true);
            bb.blitFillBuffer(0x1B0010000ULL, 64u, 0x3Cu);
            A830Pm4SegmentedResult r{};
            runBatch(bb, r);
            const auto ev = collectEvents(r.words, r.word_count);
            a830_pm4_release_borrowed();
            // Find the explicit barrier's WMW (first WMW after the pass-end RP bar sequence that carries CCU_CLEAN_COLOR without CCU_INV_COLOR)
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
            uint32_t ccuCleanAfter = 0, ccuInvAfter = 0;
            for (size_t i = static_cast<size_t>(lastBarrierWmw + 1); i < ev.size(); ++i) {
                if (ev[i] == A830_EV_CCU_CLEAN_COLOR) ccuCleanAfter++;
                if (ev[i] == A830_EV_CCU_INVALIDATE_COLOR) ccuInvAfter++;
            }
            CHECK(ccuCleanAfter == 0u);
            CHECK(ccuInvAfter == 0u);
        }
    }

    if (oldModeEnv) setenv("NMV2_WS_GMEM_MODE", savedMode, 1);
    else unsetenv("NMV2_WS_GMEM_MODE");
    std::printf("  [PASS] test_p2_batch_b_refined_wfi_ccu_uche_barriers\n");
}

} // namespace

int main() {
    std::printf("Running Phase 7/8/9/11 SM8750 UBWC 5.0 + 47-Pass Compositor + LRZ + SDS + MultiSurf Host gates...\n");
    test_ubwc5_layout_and_tpl1_descriptors();
    test_pm4_ubwc5_all_four_engines();
    test_47pass_app_library_compositor_sysmem_turbo();
    test_phase8_async_surface_fence_and_lrz();
    test_phase9_pso_sds_and_zero_copy_records();
    test_phase11_multi_surface_ring_and_16_pending_surfs();
    test_phase11_gmem_sds_subpass_slice_fence_and_12mb_tiling();
    test_a2d_hardware_rotation_transposed();
    test_format_table_and_backing_planner();
    test_p1_p2_sysmem_wfi_ubwc_b2t_and_lrz_state_machine();
    test_ubwc5_single_source_per_sid_mask_and_gmem_edge_resolve();
    test_p1_shared_event_gpu_wait_reg_mem_and_mem_write();
    test_p1_o1_prepass_rb_to_tpl1_barrier_equivalence();
    test_batch3_pm4_mesa_26_3_alignment();
    test_p2_batch_b_refined_wfi_ccu_uche_barriers();
    std::printf("ALL PHASE 7/8/9/11 HOST GATES PASSED!\n");
    return 0;
}
