/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Single source of truth for Adreno 830v2 1-Pass Direct-to-IB render-pass
 * planning, sparse memoryless pruning, fb_fetch slab packing, draw_cs patching,
 * and IB1 CP_INDIRECT_BUFFER(draw_cs) stitching.
 */

#include "a830_pm4/render_pass_a830.h"

#include "a830_pm4/descriptors_a830.h"
#include "a830_pm4/gmem_a830.h"

#define A830_PM4_NO_ADRENO_ALIASES 1
#include "a830_pm4/a830_hw_regs.h"
#include "a830_pm4/pm4_a830_regs_ext.h"

#include <algorithm>
#include <cassert>
#include <cstring>

namespace {

static constexpr uint32_t kGmemPassBeginWords      = 256u;
static constexpr uint32_t kGmemTileBookendWords    = 384u;
static constexpr uint32_t kGmemPassEndReserveWords = 96u;
static constexpr uint32_t kIbPreambleAndTailGuard  = 256u;
static constexpr uint32_t kFlexMaxBins             = 32u;
static constexpr uint32_t kFlexMaxReplayDraws      = 2400u;
static constexpr uint32_t kFbBarrierSlotWords      = 8u;

static inline A830EmitStatus map_status(a830_status_t st) {
    switch (st) {
        case A830_OK:              return A830_EMIT_OK;
        case A830_ERR_CAPACITY:    return A830_EMIT_ERR_OUT_OF_CAPACITY;
        case A830_ERR_UNSUPPORTED: return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
        case A830_ERR_OOM:         return A830_EMIT_ERR_BOUNDS_OVERFLOW;
        case A830_ERR_INVALID_ARG:
        default:                   return A830_EMIT_ERR_INVALID_ARGUMENT;
    }
}

static bool is_linear_gmem_16x4_safe(const a830_surface_desc_t &s,
                                     uint32_t rp_samples,
                                     uint64_t declared_sz,
                                     bool needs_4row_pad) {
    if (!s.bo || s.bo->iova == 0ULL || s.tiled != 0u || s.width == 0u || s.height == 0u) {
        return true;
    }
    a830_format_info_t finfo{};
    if (a830_map_pixel_format(s.format, &finfo) != A830_OK || finfo.bpp == 0u) {
        return false;
    }
    const uint32_t sc = s.sample_count ? s.sample_count : rp_samples;
    const uint32_t cpp = finfo.bpp * (sc ? sc : 1u);
    const uint32_t req_stride = needs_4row_pad
        ? (((s.width + 15u) & ~15u) * cpp)
        : (s.width * cpp);
    if ((s.stride_bytes & 63u) != 0u || s.stride_bytes < req_stride) {
        return false;
    }
    const uint64_t eff_rows = needs_4row_pad
        ? ((static_cast<uint64_t>(s.height) + 3ULL) & ~3ULL)
        : static_cast<uint64_t>(s.height);
    const uint64_t req_bytes = static_cast<uint64_t>(s.stride_bytes) * eff_rows;
    if (declared_sz > 0ULL && declared_sz < req_bytes) {
        return false;
    }
    return true;
}

static void emit_sds_disable_all(a830_pm4_stream_t *s) {
    const uint32_t dis_ds[3] = { PM4_A830_CP_SET_DRAW_STATE_DISABLE_ALL, 0u, 0u };
    (void)a830_pm4_emit_pkt7(s, A830_CP_SET_DRAW_STATE, dis_ds, 3u);
}

static a830_status_t emit_cp_indirect_buffer(a830_pm4_stream_t *s, uint64_t iova, uint32_t words) {
    const uint32_t ib_pkt[3] = {
        static_cast<uint32_t>(iova & 0xFFFFFFFFULL),
        static_cast<uint32_t>(iova >> 32u),
        words,
    };
    return a830_pm4_emit_pkt7(s, A830_CP_INDIRECT_BUFFER, ib_pkt, 3u);
}

} // namespace

extern "C" {

A830EmitStatus a830_rp_build_and_plan(
    const A830RenderPassBeginPayload *in_rp_pl,
    const A830RenderPassAttachmentDesc *resolves,
    uint32_t resolve_count,
    const A830RenderPassAttachmentDesc *sep_stencil,
    const A830RpPassMeta *meta,
    uint32_t max_dwords_per_ib,
    A830RpPlanResult *out_plan) {
    if (in_rp_pl->render_width == 0u || in_rp_pl->render_height == 0u ||
        in_rp_pl->color_count > 8u) {
        return A830_EMIT_ERR_INVALID_ARGUMENT;
    }

    out_plan->rp_pl = *in_rp_pl;
    A830RenderPassBeginPayload &rp_pl = out_plan->rp_pl;
    std::memset(&out_plan->rp, 0, sizeof(out_plan->rp));

    a830_render_pass_desc_t &rp = out_plan->rp;
    rp.render_width  = rp_pl.render_width;
    rp.render_height = rp_pl.render_height;
    rp.sample_count  = rp_pl.sample_count ? rp_pl.sample_count : 1u;
    rp.use_gmem      = (rp_pl.render_mode == A830_RENDER_MODE_GMEM) ? 1u : 0u;
    rp.color_count   = std::min<uint32_t>(rp_pl.color_count, A830_MAX_COLOR_RTS);

    for (uint32_t i = 0u; i < rp.color_count; ++i) {
        a830_pixel_format_t chk_pf = A830_FMT_INVALID;
        if (rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE &&
            !a830_map_nm_to_pixel_format(rp_pl.colors[i].pixel_format, &chk_pf)) {
            return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
        }
        a830_populate_surface_from_att(&rp_pl.colors[i], rp.sample_count,
                                       &out_plan->cbo[i], &rp.color[i].surface);
        if (rp_pl.colors[i].layout == A830_LAYOUT_UBWC_4 &&
            rp.color[i].surface.bo != nullptr && rp.color[i].surface.ubwc == 0u) {
            return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
        }
        if ((rp_pl.colors[i].flags & A830_ATT_FLAG_MEMORYLESS) != 0u ||
            (rp.color[i].surface.bo == nullptr && rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE)) {
            rp.color_surface_flags[i] |= A830_SURFACE_FLAG_MEMORYLESS;
        }
        rp.color[i].load_action  = static_cast<a830_load_action_t>(rp_pl.colors[i].load_action);
        rp.color[i].store_action = static_cast<a830_store_action_t>(rp_pl.colors[i].store_action);
        for (uint32_t k = 0u; k < 4u; ++k) {
            std::memcpy(&rp.color[i].clear_color[k], &rp_pl.colors[i].clear_value[k], 4u);
        }
    }

    uint32_t resolve_idx = 0u;
    for (uint32_t i = 0u; i < rp.color_count; ++i) {
        if (rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE &&
            (rp_pl.colors[i].flags & A830_ATT_FLAG_HAS_RESOLVE_TARGET) != 0u) {
            if (!resolves || resolve_idx >= resolve_count) {
                return A830_EMIT_ERR_INVALID_ARGUMENT;
            }
            const A830RenderPassAttachmentDesc &rdesc = resolves[resolve_idx++];
            if (rdesc.pixel_format != A830_CB_FMT_NONE && rdesc.va != 0ULL) {
                a830_populate_surface_from_att(&rdesc, 1u,
                                               &out_plan->rbo[i], &rp.color_resolve[i]);
                if (rdesc.layout == A830_LAYOUT_UBWC_4 && rp.color_resolve[i].ubwc == 0u) {
                    return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
                }
                rp.rp_flags |= A830_RP_FLAG_HAS_RESOLVE;
            }
        }
    }

    const bool has_sep_stencil_desc =
        ((rp_pl.depth_stencil.flags & A830_ATT_FLAG_HAS_SEPARATE_STENCIL) != 0u) &&
        sep_stencil != nullptr &&
        sep_stencil->pixel_format != A830_CB_FMT_NONE &&
        (sep_stencil->va != 0ULL || (sep_stencil->flags & A830_ATT_FLAG_MEMORYLESS) != 0u);

    if (rp_pl.has_depth_stencil && rp_pl.depth_stencil.pixel_format != A830_CB_FMT_NONE) {
        if (rp_pl.depth_stencil.layout == A830_LAYOUT_UBWC_4) {
            return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
        }
        a830_pixel_format_t ds_chk_pf = A830_FMT_INVALID;
        if (!a830_map_nm_to_pixel_format(rp_pl.depth_stencil.pixel_format, &ds_chk_pf)) {
            return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
        }
        a830_populate_surface_from_att(&rp_pl.depth_stencil, rp.sample_count,
                                       &out_plan->dbo, &rp.depth_surface);
        rp.depth_load_action  = static_cast<a830_load_action_t>(rp_pl.depth_stencil.load_action);
        rp.depth_store_action = static_cast<a830_store_action_t>(rp_pl.depth_stencil.store_action);
        uint32_t dc = rp_pl.depth_stencil.clear_value[0];
        float df = 1.0f;
        std::memcpy(&df, &dc, 4u);
        rp.clear_depth = static_cast<double>(df);
        if ((rp_pl.depth_stencil.flags & A830_ATT_FLAG_HAS_LRZ) != 0u &&
            rp_pl.depth_stencil.pixel_format != A830_CB_FMT_STENCIL8) {
            const uint64_t lva =
                static_cast<uint64_t>(rp_pl.depth_stencil.clear_value[2]) |
                (static_cast<uint64_t>(rp_pl.depth_stencil.clear_value[3]) << 32u);
            if (lva != 0ULL && (lva & 0xFFULL) == 0ULL) {
                rp.lrz_va = lva;
            }
        }
        if (rp_pl.depth_stencil.pixel_format == A830_CB_FMT_STENCIL8) {
            out_plan->sbo = out_plan->dbo;
            rp.stencil_surface = rp.depth_surface;
            rp.stencil_surface.bo = (rp.depth_surface.bo != nullptr) ? &out_plan->sbo : nullptr;
            rp.depth_surface = {};
            if ((rp_pl.depth_stencil.flags & A830_ATT_FLAG_HAS_STENCIL_ACTIONS) != 0u) {
                rp.stencil_load_action = static_cast<a830_load_action_t>(
                    (rp_pl.depth_stencil.flags >> A830_ATT_FLAG_STENCIL_LOAD_SHIFT) & A830_ATT_FLAG_STENCIL_LOAD_MASK);
                rp.stencil_store_action = static_cast<a830_store_action_t>(
                    (rp_pl.depth_stencil.flags >> A830_ATT_FLAG_STENCIL_STORE_SHIFT) & A830_ATT_FLAG_STENCIL_STORE_MASK);
            } else {
                rp.stencil_load_action  = rp.depth_load_action;
                rp.stencil_store_action = rp.depth_store_action;
            }
            rp.clear_stencil = rp_pl.stencil_clear_value;
        } else if (has_sep_stencil_desc) {
            if (sep_stencil->layout == A830_LAYOUT_UBWC_4) {
                return A830_EMIT_ERR_UNSUPPORTED_FEATURE;
            }
            a830_populate_surface_from_att(sep_stencil, rp.sample_count,
                                           &out_plan->sbo, &rp.stencil_surface);
            rp.stencil_load_action  = static_cast<a830_load_action_t>(sep_stencil->load_action);
            rp.stencil_store_action = static_cast<a830_store_action_t>(sep_stencil->store_action);
            rp.clear_stencil = rp_pl.stencil_clear_value;
        }
    }

    if ((rp.depth_surface.bo == nullptr || (rp_pl.depth_stencil.flags & A830_ATT_FLAG_MEMORYLESS) != 0u) &&
        rp.depth_surface.format != A830_FMT_INVALID) {
        rp.depth_surface_flags |= A830_SURFACE_FLAG_MEMORYLESS;
    }
    if ((rp.stencil_surface.bo == nullptr ||
         (has_sep_stencil_desc
              ? ((sep_stencil->flags & A830_ATT_FLAG_MEMORYLESS) != 0u)
              : ((rp_pl.depth_stencil.flags & A830_ATT_FLAG_MEMORYLESS) != 0u))) &&
        rp.stencil_surface.format != A830_FMT_INVALID) {
        rp.stencil_surface_flags |= A830_SURFACE_FLAG_MEMORYLESS;
    }

    const bool pass_uses_fb_fetch = (meta->uses_fb_fetch != 0u);
    const bool pass_uses_blend    = (meta->uses_blend != 0u);
    const uint32_t pass_draws     = meta->pass_draws;
    if (pass_uses_fb_fetch) {
        rp.rp_flags |= A830_RP_FLAG_USES_FB_FETCH;
    }

    /* 6-condition sparse-slot pruning of unused memoryless color MRTs (in-place, indices kept). */
    const bool has_depth_stencil = rp_pl.has_depth_stencil &&
                                   rp_pl.depth_stencil.pixel_format != A830_CB_FMT_NONE;
    uint32_t active_color_slots = 0u;
    for (uint32_t i = 0u; i < rp.color_count; ++i) {
        if (rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE) ++active_color_slots;
    }
    for (uint32_t i = 0u; i < rp.color_count; ++i) {
        const bool is_memless = (rp.color_surface_flags[i] & A830_SURFACE_FLAG_MEMORYLESS) != 0u;
        const bool has_res = (rp_pl.colors[i].flags & A830_ATT_FLAG_HAS_RESOLVE_TARGET) != 0u ||
                             rp.color_resolve[i].bo != nullptr;
        if (is_memless &&
            rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE &&
            rp.color[i].store_action == A830_STORE_DONT_CARE &&
            !has_res &&
            (meta->fb_fetch_mask & (1u << i)) == 0u &&
            (meta->drawn_color_mask & (1u << i)) == 0u &&
            (has_depth_stencil || active_color_slots > 1u)) {
            rp_pl.colors[i] = A830RenderPassAttachmentDesc{};
            rp.color[i] = a830_color_attachment_desc_t{};
            rp.color_surface_flags[i] = 0u;
            out_plan->cbo[i] = a830_bo_t{};
            --active_color_slots;
        }
    }

    const uint64_t tile_replay_budget =
        (meta->cmd_words_upper ? meta->cmd_words_upper : (static_cast<uint64_t>(pass_draws) * 384ULL)) + 512ULL;

    bool pass_has_memoryless = false;
    for (uint32_t i = 0u; i < rp.color_count; ++i) {
        if (((rp.color_surface_flags[i] & A830_SURFACE_FLAG_MEMORYLESS) != 0u ||
             rp.color[i].surface.bo == nullptr) &&
            rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE) {
            pass_has_memoryless = true;
        }
    }
    if (has_depth_stencil &&
        ((rp.depth_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u ||
         (rp.stencil_surface_flags & A830_SURFACE_FLAG_MEMORYLESS) != 0u ||
         (rp.depth_surface.bo == nullptr && rp.stencil_surface.bo == nullptr))) {
        pass_has_memoryless = true;
    }

    const uint32_t max_samples = rp.sample_count ? rp.sample_count : 1u;
    const bool has_msaa_resolve = (rp.rp_flags & A830_RP_FLAG_HAS_RESOLVE) != 0u;
    bool any_clear = false;
    for (uint32_t i = 0u; i < rp.color_count; ++i) {
        if (rp_pl.colors[i].pixel_format != A830_CB_FMT_NONE &&
            rp.color[i].load_action == A830_LOAD_CLEAR) {
            any_clear = true;
            break;
        }
    }
    if (!any_clear && has_depth_stencil &&
        (rp.depth_load_action == A830_LOAD_CLEAR || rp.stencil_load_action == A830_LOAD_CLEAR)) {
        any_clear = true;
    }

    if (rp.use_gmem != 0u && !pass_has_memoryless && rp.sample_count <= 1u) {
        bool gmem_linear_safe = true;
        for (uint32_t i = 0u; i < rp.color_count && gmem_linear_safe; ++i) {
            const bool color_needs_4row = (rp.color[i].load_action == A830_LOAD_LOAD);
            if (!is_linear_gmem_16x4_safe(rp.color[i].surface, rp.sample_count,
                                          rp_pl.colors[i].size_bytes, color_needs_4row)) {
                gmem_linear_safe = false;
            }
        }
        if (gmem_linear_safe && rp.depth_surface.bo != nullptr) {
            if (!is_linear_gmem_16x4_safe(rp.depth_surface, rp.sample_count,
                                          rp_pl.depth_stencil.size_bytes, true)) {
                gmem_linear_safe = false;
            }
        }
        if (gmem_linear_safe && rp.stencil_surface.bo != nullptr) {
            const uint64_t sep_sz = has_sep_stencil_desc ? sep_stencil->size_bytes
                                                         : rp_pl.depth_stencil.size_bytes;
            if (!is_linear_gmem_16x4_safe(rp.stencil_surface, rp.sample_count, sep_sz, true)) {
                gmem_linear_safe = false;
            }
        }
        if (!gmem_linear_safe) {
            rp.use_gmem = 0u;
        }
    }

    if (rp_pl.render_mode != A830_RENDER_MODE_GMEM &&
        pass_uses_fb_fetch && !pass_has_memoryless && max_samples <= 1u) {
        rp.rp_flags &= ~A830_RP_FLAG_USES_FB_FETCH;
    }

    if (rp.use_gmem != 0u && !pass_has_memoryless) {
        if (pass_draws == 0u && !has_msaa_resolve) {
            rp.use_gmem = 0u;
        } else if (!(max_samples > 1u || has_depth_stencil)) {
            uint64_t target_bytes = 0ULL;
            bool any_load = false;
            bool all_color_linear = true;
            for (uint32_t i = 0u; i < rp.color_count; ++i) {
                if (rp_pl.colors[i].pixel_format == A830_CB_FMT_NONE) continue;
                if (rp.color[i].load_action == A830_LOAD_LOAD) any_load = true;
                if (rp_pl.colors[i].layout != A830_LAYOUT_LINEAR) all_color_linear = false;
                a830_format_info_t finfo{};
                if (a830_map_pixel_format(rp.color[i].surface.format, &finfo) == A830_OK && finfo.bpp > 0u) {
                    const uint64_t w = rp.color[i].surface.width ? rp.color[i].surface.width : rp.render_width;
                    const uint64_t h = rp.color[i].surface.height ? rp.color[i].surface.height : rp.render_height;
                    target_bytes += w * h * static_cast<uint64_t>(finfo.bpp);
                }
            }
            const uint64_t render_pixels =
                static_cast<uint64_t>(rp.render_width) * static_cast<uint64_t>(rp.render_height);
            const bool fbf_route_sysmem =
                pass_uses_fb_fetch && all_color_linear && (render_pixels >= 2000000ULL);
            const bool keep_gmem_for_fbf = pass_uses_fb_fetch && !fbf_route_sysmem;
            if (fbf_route_sysmem) {
                rp.use_gmem = 0u;
                rp.rp_flags &= ~A830_RP_FLAG_USES_FB_FETCH;
            } else if (!any_load) {
                const bool large_linear = all_color_linear && (target_bytes > (16ULL << 20));
                const bool keep_gmem = keep_gmem_for_fbf ||
                    (large_linear
                         ? (pass_draws >= 16u || (any_clear && pass_uses_blend && pass_draws >= 8u))
                         : (pass_draws >= 2u));
                if (!keep_gmem) rp.use_gmem = 0u;
            } else {
                const bool large_linear = all_color_linear && (target_bytes >= (4ULL << 20));
                const bool keep_gmem = keep_gmem_for_fbf ||
                    (large_linear
                         ? (pass_draws >= 24u)
                         : ((target_bytes >= (4ULL << 20) && pass_uses_blend && pass_draws >= 4u) ||
                            (target_bytes >= (4ULL << 20) && pass_draws >= 8u) ||
                            (pass_draws >= 16u)));
                if (!keep_gmem) rp.use_gmem = 0u;
            }
        }
    }

    if (rp.use_gmem != 0u) {
        const uint64_t single_tile_budget =
            static_cast<uint64_t>(kGmemPassBeginWords) +
            static_cast<uint64_t>(kGmemTileBookendWords) +
            tile_replay_budget +
            static_cast<uint64_t>(kGmemPassEndReserveWords);
        const uint64_t usable_ib_words =
            (max_dwords_per_ib > kIbPreambleAndTailGuard)
                ? static_cast<uint64_t>(max_dwords_per_ib - kIbPreambleAndTailGuard)
                : 0ULL;
        if (single_tile_budget > usable_ib_words &&
            !(pass_has_memoryless || rp.sample_count > 1u || has_msaa_resolve)) {
            rp.use_gmem = 0u;
        }
    }

    const a830_status_t pst = a830_pm4_plan_gmem_pass(&rp, &out_plan->gplan);
    if (pst != A830_OK) {
        return map_status(pst);
    }
    rp.use_gmem = out_plan->gplan.use_gmem ? 1u : 0u;

    if (out_plan->gplan.use_gmem && !pass_has_memoryless && max_samples == 1u) {
        const uint32_t total_bins = out_plan->gplan.nbins_x * out_plan->gplan.nbins_y;
        const bool bins_over = total_bins > kFlexMaxBins;
        const bool replay_over =
            (static_cast<uint64_t>(total_bins) * static_cast<uint64_t>(pass_draws)) >
            static_cast<uint64_t>(kFlexMaxReplayDraws);
        if (bins_over || replay_over) {
            out_plan->gplan.use_gmem = 0u;
            rp.use_gmem = 0u;
        }
    }

    const bool defer_sysmem = (out_plan->gplan.use_gmem == 0u);
    if (defer_sysmem) {
        rp.rp_flags |= A830_RP_FLAG_DEFER_SYSMEM_END_FLUSH;
    }

    uint32_t num_tiles = 1u;
    if (out_plan->gplan.use_gmem &&
        out_plan->gplan.active_bin_x1 > out_plan->gplan.active_bin_x0 &&
        out_plan->gplan.active_bin_y1 > out_plan->gplan.active_bin_y0) {
        num_tiles = (out_plan->gplan.active_bin_x1 - out_plan->gplan.active_bin_x0) *
                    (out_plan->gplan.active_bin_y1 - out_plan->gplan.active_bin_y0);
    }

    out_plan->use_gmem          = rp.use_gmem;
    out_plan->uses_fb_fetch     = pass_uses_fb_fetch ? 1u : 0u;
    out_plan->defer_sysmem_end  = defer_sysmem ? 1u : 0u;
    out_plan->msaa_sysmem_clear = (defer_sysmem && rp.sample_count > 1u && any_clear) ? 1u : 0u;
    out_plan->has_memoryless    = pass_has_memoryless ? 1u : 0u;
    out_plan->has_resolve       = has_msaa_resolve ? 1u : 0u;
    out_plan->reserved[0]       = 0u;
    out_plan->reserved[1]       = 0u;
    out_plan->num_tiles         = num_tiles;
    out_plan->est_ib1_dwords    = out_plan->use_gmem
        ? (512u + num_tiles * 256u)
        : (512u + 128u);
    return A830_EMIT_OK;
}

A830EmitStatus a830_rp_build_fbfetch_slab(
    const A830RpPlanResult *plan,
    uint32_t out_slab_dw[8 * 16],
    uint32_t *out_valid_mask) {
    uint32_t tex_desc[8][16]{};
    uint32_t valid_mask = 0u;
    const a830_render_pass_desc_t &rp = plan->rp;
    const A830RenderPassBeginPayload &rp_pl = plan->rp_pl;
    for (uint32_t rt = 0u; rt < rp.color_count && rt < 8u; ++rt) {
        if (plan->use_gmem != 0u) {
            const a830_status_t fst = a830_pm4_build_fbfetch_tex_desc_for_rp(
                &plan->gplan, &rp, rt, tex_desc[rt]);
            if (fst != A830_OK) return map_status(fst);
            valid_mask |= (1u << rt);
        } else {
            const auto &att = rp_pl.colors[rt];
            const uint64_t rt_va = (rp.color[rt].surface.bo ? rp.color[rt].surface.bo->iova : att.va) +
                                   rp.color[rt].surface.offset;
            if (att.pixel_format == A830_CB_FMT_NONE || rt_va == 0ULL) continue;
            A830TextureDescParams tp{};
            tp.gpu_va          = rt_va;
            tp.width           = att.width ? att.width : rp.render_width;
            tp.height          = att.height ? att.height : rp.render_height;
            tp.depth_or_layers = 1u;
            tp.stride_bytes    = rp.color[rt].surface.stride_bytes ? rp.color[rt].surface.stride_bytes : att.stride_bytes;
            tp.mip_levels      = 1u;
            tp.sample_count    = rp.sample_count;
            tp.pixel_format    = att.pixel_format;
            tp.layout          = att.layout;
            tp.tex_type        = (rp.sample_count > 1u) ? A830_DESC_TEX_2D_MS : A830_DESC_TEX_2D;
            const A830EmitStatus tst = a830_pack_texture_descriptor(&tp, tex_desc[rt]);
            if (tst != A830_EMIT_OK) return tst;
            valid_mask |= (1u << rt);
        }
    }
    if (valid_mask != 0u) {
        uint32_t fallback_rt = 0u;
        for (uint32_t frt = 0u; frt < 8u; ++frt) {
            if ((valid_mask & (1u << frt)) != 0u) {
                fallback_rt = frt;
                break;
            }
        }
        for (uint32_t rt = 0u; rt < 8u; ++rt) {
            if ((valid_mask & (1u << rt)) == 0u) {
                std::memcpy(tex_desc[rt], tex_desc[fallback_rt], sizeof(tex_desc[rt]));
            }
        }
        std::memcpy(out_slab_dw, &tex_desc[0][0], 8u * 16u * sizeof(uint32_t));
    } else {
        std::memset(out_slab_dw, 0, 8u * 16u * sizeof(uint32_t));
    }
    if (out_valid_mask) *out_valid_mask = valid_mask;
    return A830_EMIT_OK;
}

a830_status_t a830_rp_emit_patchable_fb_barrier_slot(
    a830_pm4_stream_t *draw_cs,
    uint32_t *out_word_off) {
    const uint32_t off = draw_cs->word_count;
    const uint32_t zeros[kFbBarrierSlotWords - 1u]{};
    const a830_status_t st = a830_pm4_emit_pkt7(draw_cs, A830_CP_NOP, zeros, kFbBarrierSlotWords - 1u);
    if (st == A830_OK && out_word_off) {
        *out_word_off = off;
    }
    return st;
}

void a830_rp_patch_draw_cs(
    uint32_t *draw_cs_words,
    uint32_t draw_cs_word_count,
    uint8_t use_gmem,
    const uint32_t *sc_cntl_patch_offs,
    uint32_t sc_cntl_patch_count,
    const A830MidPassBarrierPatch *bar_patches,
    uint32_t bar_patch_count) {
    const uint32_t patched_sc_cntl = a830_gen8_gras_sc_cntl(use_gmem ? 3u : 1u, 0u);
    for (uint32_t i = 0u; i < sc_cntl_patch_count; ++i) {
        const uint32_t sc_off = sc_cntl_patch_offs[i];
        if (sc_off != UINT32_MAX && sc_off < draw_cs_word_count) {
            draw_cs_words[sc_off] = patched_sc_cntl;
        }
    }

    const bool gmem = (use_gmem != 0u);
    for (uint32_t i = 0u; i < bar_patch_count; ++i) {
        const uint32_t off = bar_patches[i].word_off;
        if (off + kFbBarrierSlotWords > draw_cs_word_count) continue;
        a830_bo_t dummy_bo{};
        a830_pm4_stream_t tmp{};
        a830_pm4_init(&tmp, draw_cs_words + off, kFbBarrierSlotWords, &dummy_bo, 0ULL);
        const a830_status_t bst = a830_pm4_emit_fb_fetch_barrier(&tmp, gmem);
        (void)bst;
#ifdef A830_PM4_HOST_TEST
        assert(bst == A830_OK && tmp.word_count <= (kFbBarrierSlotWords - 1u));
#endif
        const uint32_t rem = kFbBarrierSlotWords - tmp.word_count;
        if (rem >= 1u) {
            uint32_t nop_hdr = 0u;
            (void)a830_pm4_type7_header(A830_CP_NOP, rem - 1u, &nop_hdr);
            draw_cs_words[off + tmp.word_count] = nop_hdr;
            for (uint32_t k = 1u; k < rem; ++k) {
                draw_cs_words[off + tmp.word_count + k] = 0u;
            }
        }
    }
}

static constexpr uint32_t kPrepassBarrierMaxWords = 88u; /* Steps 1..4: 24 + 24 + 16 + 24 */

static A830EmitStatus emit_prepass_barriers_into_stream(
    a830_pm4_stream_t *s,
    const A830DirectIb1Ops *ops,
    const A830RpPlanResult *plan,
    const A830RpPassMeta *meta) {
    const a830_render_pass_desc_t &rp = plan->rp;

    /* 1. Pre-pass RB->TPL1 barrier if requested by caller. */
    if (meta->has_prepass_rb_to_tpl1 != 0u) {
        const bool clean_c = (*ops->ccu_color_dirty != 0u);
        const bool clean_d = (meta->prepass_rb_to_tpl1_depth != 0u) && (*ops->ccu_depth_dirty != 0u);
        const bool clean_u = (*ops->uche_dirty != 0u);
        if (clean_c || clean_d || clean_u || (*ops->sysmem_end_deferred != 0u)) {
            const a830_status_t bst = a830_pm4_emit_rb_to_tpl1_barrier(
                s, clean_c, clean_d, clean_u, true);
            if (bst != A830_OK) return map_status(bst);
            if (clean_c) *ops->ccu_color_dirty = 0u;
            if (clean_d) {
                *ops->ccu_depth_dirty = 0u;
                s->flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
            }
            if (clean_u) *ops->uche_dirty = 0u;
            if (*ops->ccu_color_dirty == 0u && *ops->ccu_depth_dirty == 0u) {
                *ops->sysmem_end_deferred = 0u;
            }
        }
    }

    /* 2. Settle deferred SYSMEM end flush only when entering GMEM, fb_fetch, or compute mode. */
    if ((plan->use_gmem != 0u || plan->uses_fb_fetch != 0u || *ops->in_compute_mode != 0u) &&
        *ops->sysmem_end_deferred != 0u) {
        const bool clean_c = (*ops->ccu_color_dirty != 0u);
        const bool clean_d = (*ops->ccu_depth_dirty != 0u);
        const bool clean_u = (*ops->uche_dirty != 0u);
        const a830_status_t bst = a830_pm4_emit_rb_to_tpl1_barrier(
            s, clean_c, clean_d, clean_u, false);
        if (bst != A830_OK) return map_status(bst);
        *ops->ccu_color_dirty = 0u;
        *ops->ccu_depth_dirty = 0u;
        *ops->uche_dirty = 0u;
        *ops->sysmem_end_deferred = 0u;
        s->flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
    }

    /* 3. SYSMEM A2D D/S pre-clear sync whenever outstanding depth writes exist. */
    if (plan->use_gmem == 0u && *ops->ccu_depth_dirty != 0u) {
        const uint32_t next_ds_smp = rp.depth_surface.sample_count
            ? rp.depth_surface.sample_count
            : (rp.sample_count ? rp.sample_count : 1u);
        const bool a2d_d_clear = (rp.depth_surface.bo != nullptr) &&
                                 (rp.depth_load_action == A830_LOAD_CLEAR) && next_ds_smp <= 1u;
        const bool a2d_s_clear = (rp.stencil_surface.bo != nullptr) &&
                                 (rp.stencil_load_action == A830_LOAD_CLEAR) && next_ds_smp <= 1u;
        if (a2d_d_clear || a2d_s_clear) {
            const a830_status_t dst_sync = a830_pm4_emit_ccu_depth_pre_clear_sync(s);
            if (dst_sync != A830_OK) return map_status(dst_sync);
            *ops->ccu_depth_dirty = 0u;
            s->flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
        }
    }

    /* 4. Pre-pass sync for dirty UCHE or SYSMEM framebuffer fetch. */
    const bool need_prepass_sync =
        (*ops->uche_dirty != 0u) || (plan->use_gmem == 0u && plan->uses_fb_fetch != 0u);
    if (need_prepass_sync) {
        const bool clean_c = (*ops->ccu_color_dirty != 0u) ||
                             (plan->use_gmem == 0u && plan->uses_fb_fetch != 0u);
        const bool clean_d = (*ops->ccu_depth_dirty != 0u);
        const bool clean_u = (*ops->uche_dirty != 0u) || clean_c || clean_d;
        const a830_status_t bst = a830_pm4_emit_rb_to_tpl1_barrier(
            s, clean_c, clean_d, clean_u, true);
        if (bst != A830_OK) return map_status(bst);
        *ops->ccu_color_dirty = 0u;
        *ops->ccu_depth_dirty = 0u;
        *ops->uche_dirty = 0u;
        *ops->sysmem_end_deferred = 0u;
        s->flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
    }

    return A830_EMIT_OK;
}

A830EmitStatus a830_rp_stitch_ib1_with_draw_cs(
    const A830DirectIb1Ops *ops,
    const A830RpPlanResult *plan,
    const A830RpPassMeta *meta,
    uint64_t draw_cs_iova,
    uint32_t draw_cs_words,
    uint32_t max_dwords_per_ib) {
    const a830_render_pass_desc_t &rp = plan->rp;
    const a830_gmem_plan_t &gplan = plan->gplan;
    const bool has_draw_ib2 = (draw_cs_words > 0u && draw_cs_iova != 0ULL);

    /* Single SYSMEM path (with or without MSAA resolves): 1 ensure + 1 commit. */
    if (plan->use_gmem == 0u) {
        uint32_t clear_count = 0u;
        uint32_t msaa_res_count = 0u;
        const uint32_t eff_s = rp.sample_count ? rp.sample_count : 1u;
        for (uint32_t i = 0u; i < rp.color_count && i < A830_MAX_COLOR_RTS; ++i) {
            if (rp.color[i].surface.bo != nullptr && rp.color[i].load_action == A830_LOAD_CLEAR) {
                ++clear_count;
            }
            const a830_store_action_t sa = rp.color[i].store_action;
            if ((sa == A830_STORE_MULTISAMPLE_RESOLVE || sa == A830_STORE_STORE_AND_RESOLVE) &&
                rp.color[i].surface.bo != nullptr && rp.color_resolve[i].bo != nullptr) {
                const uint32_t smp = rp.color[i].surface.sample_count
                    ? rp.color[i].surface.sample_count : eff_s;
                if (smp > 1u || eff_s > 1u) {
                    ++msaa_res_count;
                }
            }
        }
        if (rp.depth_surface.bo != nullptr && rp.depth_load_action == A830_LOAD_CLEAR) {
            ++clear_count;
        }
        if (rp.stencil_surface.bo != nullptr && rp.stencil_load_action == A830_LOAD_CLEAR) {
            ++clear_count;
        }

        const uint32_t rp_beg_need = plan->msaa_sysmem_clear
            ? std::min<uint32_t>(max_dwords_per_ib, 32768u)
            : (304u + clear_count * 48u);
        const uint32_t ib2_need = has_draw_ib2 ? 16u : 0u;
        const uint32_t end_need_dw = std::max<uint32_t>(136u, 72u + msaa_res_count * 64u);
        const uint32_t sds_disable_need = (meta->used_sds != 0u) ? 24u : 0u;
        const uint32_t need_total =
            kPrepassBarrierMaxWords + rp_beg_need + ib2_need + end_need_dw + sds_disable_need;

        a830_pm4_stream_t *s = ops->ensure(ops->ctx, need_total);
        if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;

        const A830EmitStatus pre_st = emit_prepass_barriers_into_stream(s, ops, plan, meta);
        if (pre_st != A830_EMIT_OK) return pre_st;

        a830_status_t pst = a830_pm4_emit_render_pass_begin_planned(s, &rp, &gplan);
        if (pst != A830_OK) return map_status(pst);
        pst = a830_pm4_emit_reg(s, PM4_A830_REG_PC_POS_BUF_GMEM_SIZE, PM4_A830_SYSMEM_VPC_POS_BUF_SIZE);
        if (pst != A830_OK) return map_status(pst);
        if (has_draw_ib2) {
            pst = emit_cp_indirect_buffer(s, draw_cs_iova, draw_cs_words);
            if (pst != A830_OK) return map_status(pst);
        }
        pst = a830_pm4_emit_render_pass_end_planned(s, &rp, &gplan);
        if (pst != A830_OK) return map_status(pst);
        if (meta->used_sds != 0u) emit_sds_disable_all(s);
        ops->commit(ops->ctx);
    } else if (gplan.active_bin_x1 <= gplan.active_bin_x0 ||
               gplan.active_bin_y1 <= gplan.active_bin_y0) {
        a830_pm4_stream_t *s = ops->ensure(ops->ctx, kPrepassBarrierMaxWords + 512u);
        if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
        const A830EmitStatus pre_st = emit_prepass_barriers_into_stream(s, ops, plan, meta);
        if (pre_st != A830_EMIT_OK) return pre_st;
        a830_status_t pst = a830_pm4_emit_render_pass_begin_planned(s, &rp, &gplan);
        if (pst != A830_OK) return map_status(pst);
        pst = a830_pm4_emit_render_pass_end_planned(s, &rp, &gplan);
        if (pst != A830_OK) return map_status(pst);
        ops->commit(ops->ctx);
    } else {
        const uint32_t split_need =
            kGmemPassBeginWords + kGmemTileBookendWords + 16u + kGmemPassEndReserveWords + 24u;
        a830_pm4_stream_t *s = ops->ensure(ops->ctx, kPrepassBarrierMaxWords + split_need);
        if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
        const A830EmitStatus pre_st = emit_prepass_barriers_into_stream(s, ops, plan, meta);
        if (pre_st != A830_EMIT_OK) return pre_st;
        bool gmem_pass_open = false;
        for (uint32_t ty = gplan.active_bin_y0; ty < gplan.active_bin_y1; ++ty) {
            for (uint32_t tx = gplan.active_bin_x0; tx < gplan.active_bin_x1; ++tx) {
                const uint32_t need =
                    (gmem_pass_open ? 0u : kGmemPassBeginWords) +
                    kGmemTileBookendWords + 16u + kGmemPassEndReserveWords + 24u;
                const uint32_t avail = (s->word_capacity > s->word_count)
                    ? (s->word_capacity - s->word_count)
                    : 0u;
                if (avail < need) {
                    if (gmem_pass_open) {
                        const a830_status_t est = a830_pm4_emit_gmem_pass_end(s, &rp, &gplan);
                        if (est != A830_OK) return map_status(est);
                        if (meta->used_sds != 0u) emit_sds_disable_all(s);
                        ops->commit(ops->ctx);
                        gmem_pass_open = false;
                    }
                    s = ops->ensure(ops->ctx, split_need);
                    if (!s) return A830_EMIT_ERR_OUT_OF_CAPACITY;
                }
                if (!gmem_pass_open) {
                    const a830_status_t bst = a830_pm4_emit_gmem_pass_begin(s, &rp, &gplan);
                    if (bst != A830_OK) return map_status(bst);
                    gmem_pass_open = true;
                }
                a830_status_t tst = a830_pm4_emit_gmem_tile_begin_fast(s, &rp, &gplan, tx, ty);
                if (tst != A830_OK) return map_status(tst);
                if (has_draw_ib2) {
                    tst = emit_cp_indirect_buffer(s, draw_cs_iova, draw_cs_words);
                    if (tst != A830_OK) return map_status(tst);
                }
                tst = a830_pm4_emit_gmem_tile_end_fast(s, &rp, &gplan, tx, ty);
                if (tst != A830_OK) return map_status(tst);
            }
        }
        if (gmem_pass_open) {
            const a830_status_t est = a830_pm4_emit_gmem_pass_end(s, &rp, &gplan);
            if (est != A830_OK) return map_status(est);
            if (meta->used_sds != 0u) emit_sds_disable_all(s);
        }
        ops->commit(ops->ctx);
    }

    /* Update coherence state for subsequent passes/blits/dispatches. */
    *ops->in_compute_mode = 0u;
    if (plan->defer_sysmem_end != 0u) {
        if (rp.color_count > 0u) *ops->ccu_color_dirty = 1u;
        if (rp.depth_surface.bo != nullptr || rp.stencil_surface.bo != nullptr) {
            *ops->ccu_depth_dirty = 1u;
        }
        *ops->sysmem_end_deferred = 1u;
    } else {
        *ops->ccu_color_dirty = 0u;
        *ops->ccu_depth_dirty = 0u;
        *ops->uche_dirty = 0u;
        *ops->sysmem_end_deferred = 0u;
    }
    return A830_EMIT_OK;
}

} // extern "C"
