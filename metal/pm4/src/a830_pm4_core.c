/* SPDX-License-Identifier: MIT */
/*
 * a830_pm4_core.c — Core Adreno 830 (Gen8, 0x44050001) PM4 stream primitives,
 * env/mode caches, B6 barrier state, format/tiled geometry, descriptors,
 * and shared shader constant/texture emission.
 */

#include "a830_pm4_encoder_internal.h"

#include <time.h>

/* ========================================================================== */
/* B6-3a: five-state barrier coalescing + WindowServer GMEM live mode          */
/*                                                                            */
/* Upstream reference: air2ir3 IbWriter barrier_coalesce (see                 */
/* docs/handoff/r916-prep/w2-metal-v2/upstream-extract). States live in        */
/* a830_pm4_stream_t::barrier_state (additive tail field; zero-init =          */
/* baseline). Live mode 0..9, hot-switchable for device bisection:             */
/*   env A830_WS_GMEM_MODE (always live) > file                               */
/*   /Library/GPUBundles/a830_ws_gmem_mode (2s cache) > default 9.             */
/*   0..6 = baseline bytes (pre-B6-3a PM4); 7 = B3 state-aware barrier;        */
/*   8..9 = B3+B4 (single trailing WFI, resolve-clean skip, MRT dirty-mask,    */
/*   full begin-barrier skip). Mode is read per barrier site; the file cache   */
/*   is a benign race (worst case: one stale mode for <=2s).                   */
/* ========================================================================== */

#define A830_WS_GMEM_MODE_FILE "/Library/GPUBundles/nmv2_ws_gmem_mode"
#define A830_WS_GMEM_MODE_DEFAULT 9u
#define A830_WS_GMEM_MODE_CACHE_NS 2000000000ull /* 2s */


/* MAPS-B4 (supersedes fix15a 变更1): fix14's blanket per-blit `CP_WAIT_FOR_IDLE` cost 38 -> 112
 * Transient misses, so fix15a defaulted it off — which also dropped the trailing `EV_CCU_CLEAN_COLOR`
 * and let the next tile's `BLIT_EVENT_CLEAR` / depth `EV_CCU_RESOLVE` overwrite `gmem_offset = 0`
 * while an async `CP_BLIT` was still reading it, and let `gmem_pass_sysmem_teardown`'s
 * `CCU_INVALIDATE_COLOR` discard the last edge tile's unflushed Color CCU rows (blanks multi-tile
 * GMEM passes: Maps 173 multi-tile MSAA, Torchlight 3D). The clean+WFI is ALWAYS on now: this
 * function is only reached from `emit_gmem_store_cp_blit_a830` on non-16x4-aligned edge tiles
 * (full-screen 3200x2136 WindowServer/GB7 are 16x4-divisible and take `emit_rb_resolve_attachment`
 * instead — zero calls here, zero regression), and an explicit `A830_V2_POST_BLIT_WFI=0` remains
 * the escape hatch. Table is pure for the host unit test. */
bool a830_pm4_post_blit_wfi_from_env(const char *value) {
    return !(value != NULL && value[0] == '0');
}

static int g_postBlitWfi = -1; /* -1 = unresolved */

A830_PM4_INTERNAL bool a830_pm4i_post_blit_wfi_enabled(void) {
    if (g_postBlitWfi < 0) {
        g_postBlitWfi = a830_pm4_post_blit_wfi_from_env(getenv("NM_V2_POST_BLIT_WFI")) ? 1 : 0;
    }
    return g_postBlitWfi == 1;
}

static int g_concurrentResolve = -1;
A830_PM4_INTERNAL bool a830_pm4i_concurrent_resolve_enabled(void) {
    if (g_concurrentResolve < 0) {
        const char *e = getenv("NM_A830_GMEM_CONCURRENT_RESOLVE");
        g_concurrentResolve = !(e != NULL && e[0] == '0') ? 1 : 0;
    }
    return g_concurrentResolve == 1;
}

static int g_indirectMulti = -1;
A830_PM4_INTERNAL bool a830_pm4i_indirect_multi_enabled(void) {
    if (g_indirectMulti < 0) {
        const char *e = getenv("NM_A830_INDIRECT_MULTI");
        g_indirectMulti = !(e != NULL && e[0] == '0') ? 1 : 0;
    }
    return g_indirectMulti == 1;
}

static int g_pvtmem2x = -1;
A830_PM4_INTERNAL bool a830_pm4i_pvtmem_2x_enabled(void) {
    if (g_pvtmem2x < 0) {
        const char *e = getenv("NM_A830_PVTMEM_2X");
        g_pvtmem2x = !(e != NULL && e[0] == '0') ? 1 : 0;
    }
    return g_pvtmem2x == 1;
}

#if defined(A830_PM4_HOST_TEST)
void a830_pm4_test_reset_env_caches(void) {
    g_postBlitWfi = -1;
    g_concurrentResolve = -1;
    g_indirectMulti = -1;
    g_pvtmem2x = -1;
}
bool a830_pm4_test_post_blit_wfi_enabled(void) { return a830_pm4i_post_blit_wfi_enabled(); }
#endif


#if !(defined(__APPLE__) && !defined(A830_PM4_HOST_TEST))
static uint64_t a830_b6_monotonic_ns(void) {
    struct timespec ts;
#if defined(CLOCK_MONOTONIC)
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#else
    (void)ts;
    return 0;
#endif
}
#endif

static uint32_t a830_b6_mode_from_env(void) {
    static int s_cached = -2;
    int v = __atomic_load_n(&s_cached, __ATOMIC_RELAXED);
    if (v != -2) return (v >= 0) ? (uint32_t)v : 0xFFu;
    const char *env = getenv("NMV2_WS_GMEM_MODE");
    if (env != NULL && env[0] >= '0' && env[0] <= '9' && env[1] == '\0') {
        v = (int)(env[0] - '0');
    } else {
        v = -1;
    }
    __atomic_store_n(&s_cached, v, __ATOMIC_RELAXED);
    return (v >= 0) ? (uint32_t)v : 0xFFu;
}

static uint32_t a830_b6_mode_from_file(void) {
    FILE *f = fopen(A830_WS_GMEM_MODE_FILE, "r");
    if (f == NULL) return A830_WS_GMEM_MODE_DEFAULT;
    int c = fgetc(f);
    fclose(f);
    if (c >= '0' && c <= '9') return (uint32_t)(c - '0');
    return A830_WS_GMEM_MODE_DEFAULT;
}

uint32_t a830_pm4_ws_gmem_mode(void) {
    /* agy Non-Blocking (2026-12-16): atomic RELAXED access to the file-mode
     * cache — concurrent PM4 encoding on multiple threads must not race it
     * (the plain statics were a C11 data race; benign on 64-bit but UB). */
    uint32_t env_mode = a830_b6_mode_from_env();
    if (env_mode != 0xFFu) return env_mode; /* env override: always live */
#if defined(__APPLE__) && !defined(A830_PM4_HOST_TEST)
    static uint32_t s_ios_mode = 0xFFFFFFFFu;
    uint32_t m = __atomic_load_n(&s_ios_mode, __ATOMIC_RELAXED);
    if (m != 0xFFFFFFFFu) return m;
    m = a830_b6_mode_from_file();
    __atomic_store_n(&s_ios_mode, m, __ATOMIC_RELAXED);
    return m;
#else
    static uint64_t last_ns = 0;
    static uint32_t cached = A830_WS_GMEM_MODE_DEFAULT;
    uint64_t now = a830_b6_monotonic_ns();
    uint64_t last = __atomic_load_n(&last_ns, __ATOMIC_RELAXED);
    if (last != 0 && now != 0 && (now - last) < A830_WS_GMEM_MODE_CACHE_NS) {
        return __atomic_load_n(&cached, __ATOMIC_RELAXED);
    }
    uint32_t mode = a830_b6_mode_from_file();
    __atomic_store_n(&cached, mode, __ATOMIC_RELAXED);
    __atomic_store_n(&last_ns, now, __ATOMIC_RELAXED);
    return mode;
#endif
}


bool a830_pm4_barrier_rb_to_tpl1_satisfied(const a830_pm4_stream_t *stream) {
    if (stream == NULL) return false;
    uint32_t s = stream->barrier_state;
    return (s & A830_BARRIER_STATE_CCU_FLUSHED) != 0u &&
           (s & A830_BARRIER_STATE_UCHE_INVALIDATED) != 0u &&
           (s & A830_BARRIER_STATE_WFI_DONE) != 0u;
}

bool a830_pm4_barrier_pass_begin_satisfied(const a830_pm4_stream_t *stream,
                                           bool use_gmem) {
    if (stream == NULL) return false;
    uint32_t s = stream->barrier_state;
    bool ccu_coherent = (s & A830_BARRIER_STATE_CCU_FLUSHED) != 0u &&
                        (s & A830_BARRIER_STATE_CCU_INVALIDATED) != 0u &&
                        (s & A830_BARRIER_STATE_WFI_DONE) != 0u;
    bool region_ok = use_gmem ? ((s & A830_BARRIER_STATE_CCU_GMEM_REGION) != 0u)
                              : ((s & A830_BARRIER_STATE_CCU_GMEM_REGION) == 0u);
    return ccu_coherent && region_ok;
}

/* -------------------------------------------------------------------------- */
/* Internal Helpers                                                           */
/* -------------------------------------------------------------------------- */

static uint32_t pm4_odd_parity(uint32_t value) {
    uint32_t x = value;
    x ^= x >> 16;
    x ^= x >> 8;
    x ^= x >> 4;
    x ^= x >> 2;
    x ^= x >> 1;
    return (~x) & 1u;
}


static bool a830_tiled_is_r8g8_2comp(const a830_format_info_t *finfo);
static uint32_t a830_tiled_pitchalign_rel(const a830_surface_desc_t *surf,
                                          const a830_format_info_t *finfo);
static uint64_t a830_tiled_depth_per_layer_bytes(const a830_surface_desc_t *surf,
                                                 const a830_format_info_t *finfo);


A830_PM4_INTERNAL a830_status_t a830_pm4i_validate_surface(const a830_surface_desc_t *surf,
                                      a830_format_info_t *out_fmt) {
    if (!surf || !surf->bo || surf->bo->iova == 0u ||
        surf->width == 0u || surf->height == 0u || surf->stride_bytes == 0u) {
        return A830_ERR_INVALID_ARG;
    }
    if ((surf->stride_bytes % A830_SURFACE_PITCH_ALIGN) != 0u) {
        return A830_ERR_INVALID_ARG;
    }
    if (surf->ubwc != 0u) {
        if ((surface_iova(surf) & 0xFFFULL) != 0ULL ||
            surf->ubwc_pixel_offset == 0ULL ||
            (surf->ubwc_pixel_offset & 0xFFFULL) != 0ULL ||
            surf->ubwc_flag_pitch == 0u ||
            (surf->ubwc_flag_pitch & 63u) != 0u ||
            surf->ubwc_flag_array_pitch == 0u ||
            (surf->ubwc_flag_array_pitch & 0xFFFu) != 0u) {
            return A830_ERR_INVALID_ARG;
        }
    }
    a830_status_t st = a830_map_pixel_format(surf->format, out_fmt);
    if (st != A830_OK) {
        return st;
    }
    /* fix14 §1A.2 ②: block-compressed (ASTC) formats are addressed in 16-byte blocks, so the
     * minimum pitch is `ceil(width / block_width) * bytes_per_block`, never `width * 16`. */
    uint32_t block_w = 1u;
    uint32_t block_h = 1u;
    uint32_t block_bpb = out_fmt->bpp;
    if (a830_format_block_size(surf->format, &block_w, &block_h, &block_bpb) && block_w > 1u) {
        const uint64_t blocks_x = ((uint64_t)surf->width + (block_w - 1u)) / block_w;
        if (surf->stride_bytes < blocks_x * block_bpb) {
            return A830_ERR_INVALID_ARG;
        }
    } else if (surf->stride_bytes < surf->width * out_fmt->bpp) {
        return A830_ERR_INVALID_ARG;
    }
    /* fix14 R3 P0: for a block-compressed surface `stride_bytes` is ONE BLOCK ROW, so the surface end
     * is ceil(height / block_h) rows, not `height` pixel rows (multiplying by the texel height blew
     * the offset up 4..12x and rejected page-tight ASTC BOs as out of range). */
    uint64_t footprint_bytes = 0ULL;
    if (surf->tiled != 0u && block_w == 1u) {
        /* Mesa 26.3.3 fdl6_tile_alignment (fd6_layout.c:79-92): TILE6_3 requires 4KiB base,
         * pitch aligned to A = 1 << (pitchalign_rel + 6), height aligned to H (16 or 32),
         * each mip level plane aligned to 4KiB, plus all mip/layer/depth footprint. */
        if ((surface_iova(surf) & 0xFFFULL) != 0ULL) {
            return A830_ERR_INVALID_ARG;
        }
        const uint32_t samples = surf->sample_count ? surf->sample_count : 1u;
        const uint32_t cpp = out_fmt->bpp * samples;
        const uint32_t h_align = (cpp == 1u || (a830_tiled_is_r8g8_2comp(out_fmt) && samples == 1u)) ? 32u : 16u;
        const uint32_t pitch_align = 1u << (a830_tiled_pitchalign_rel(surf, out_fmt) + 6u);
        if ((surf->stride_bytes & (pitch_align - 1u)) != 0u) {
            return A830_ERR_INVALID_ARG;
        }
        const uint32_t mips = surf->mip_levels ? surf->mip_levels : 1u;
        uint64_t one_layer = 0ULL;
        for (uint32_t m = 0u; m < mips; ++m) {
            const uint32_t lw = (m < 32u && (surf->width >> m)) ? (surf->width >> m) : 1u;
            const uint32_t lh = (m < 32u && (surf->height >> m)) ? (surf->height >> m) : 1u;
            uint64_t raw_pitch = (uint64_t)lw * (uint64_t)cpp;
            if (m == 0u && surf->stride_bytes > raw_pitch) raw_pitch = surf->stride_bytes;
            const uint64_t pitch = (raw_pitch + pitch_align - 1ULL) & ~((uint64_t)pitch_align - 1ULL);
            uint64_t h_aligned = ((uint64_t)lh + h_align - 1ULL) & ~((uint64_t)h_align - 1ULL);
            if (m == 0u && surf->depth > 1u) h_aligned *= surf->depth;
            uint64_t lvl_bytes = pitch * h_aligned;
            lvl_bytes = (lvl_bytes + 4095ULL) & ~4095ULL;
            if (lvl_bytes < (pitch * h_aligned)) return A830_ERR_INVALID_ARG; /* overflow */
            if (one_layer + lvl_bytes < one_layer) return A830_ERR_INVALID_ARG;
            one_layer += lvl_bytes;
        }
        const uint64_t layers = (surf->array_layers > 1u) ? surf->array_layers : 1u;
        if (one_layer != 0ULL && layers > UINT64_MAX / one_layer) {
            return A830_ERR_INVALID_ARG;
        }
        footprint_bytes = one_layer * layers;
    } else {
        const uint64_t rows_y = (block_h > 1u)
            ? (((uint64_t)surf->height + (block_h - 1u)) / (uint64_t)block_h)
            : (uint64_t)surf->height;
        if (surf->stride_bytes != 0u && rows_y > UINT64_MAX / surf->stride_bytes) {
            return A830_ERR_INVALID_ARG;
        }
        footprint_bytes = (uint64_t)surf->stride_bytes * rows_y;
    }
    const uint64_t pix_off_base = surf->ubwc ? surf->ubwc_pixel_offset : 0ULL;
    if (surf->offset > UINT64_MAX - pix_off_base ||
        (surf->offset + pix_off_base) > UINT64_MAX - footprint_bytes) {
        return A830_ERR_INVALID_ARG;
    }
    const uint64_t pix_off = surf->offset + pix_off_base;
    uint64_t end_off = pix_off + footprint_bytes;
    if (end_off < surf->offset || (surf->bo->size != 0u && end_off > surf->bo->size)) {
        return A830_ERR_INVALID_ARG;
    }
    return A830_OK;
}


static enum a830_a6xx_tex_filter map_tex_filter(uint32_t f, bool *out_ok) {
    if (f == A830_FILTER_NEAREST) {
        *out_ok = true;
        return A830_TEX_NEAREST;
    }
    if (f == A830_FILTER_LINEAR) {
        *out_ok = true;
        return A830_TEX_LINEAR;
    }
    *out_ok = false;
    return A830_TEX_NEAREST;
}

static enum a830_a6xx_tex_clamp map_tex_clamp(uint32_t mode, bool *out_border, bool *out_ok) {
    *out_ok = true;
    switch (mode) {
    case A830_ADDR_CLAMP_TO_EDGE: return A830_TEX_CLAMP_TO_EDGE;
    case A830_ADDR_REPEAT:        return A830_TEX_REPEAT;
    case A830_ADDR_MIRROR_REPEAT: return A830_TEX_MIRROR_REPEAT;
    case A830_ADDR_CLAMP_TO_ZERO:
    case A830_ADDR_CLAMP_TO_OPAQUE_BLACK:
    case A830_ADDR_CLAMP_TO_OPAQUE_WHITE:
        /* Stage C C.2: every clamp-to-(border-color) variant maps to the
         * hardware CLAMP_TO_BORDER wrap; the specific fast-border color is
         * selected from samp->border_color in a830_pm4_pack_samp_desc_a830. */
        if (out_border) *out_border = true;
        return A830_TEX_CLAMP_TO_BORDER;
    default:
        *out_ok = false;
        return A830_TEX_CLAMP_TO_EDGE;
    }
}


static enum a830_a6xx_state_block stage_shader_block(uint32_t stage) {
    switch (stage) {
    case A830_STAGE_VERTEX:   return A830_SB6_VS_SHADER;
    case A830_STAGE_FRAGMENT: return A830_SB6_FS_SHADER;
    case A830_STAGE_COMPUTE:  return A830_SB6_CS_SHADER;
    default:                  return A830_SB6_VS_SHADER;
    }
}

static uint32_t stage_load_opcode(uint32_t stage) {
    if (stage == A830_STAGE_VERTEX) {
        return A830_CP_LOAD_STATE6_GEOM;
    }
    if (stage == A830_STAGE_COMPUTE) {
        return A830_CP_LOAD_STATE6;
    }
    return A830_CP_LOAD_STATE6_FRAG;
}

static enum a830_a6xx_state_block stage_tex_block(uint32_t stage) {
    switch (stage) {
    case A830_STAGE_VERTEX:   return A830_SB6_VS_TEX;
    case A830_STAGE_FRAGMENT: return A830_SB6_FS_TEX;
    case A830_STAGE_COMPUTE:  return A830_SB6_CS_TEX;
    default:                  return A830_SB6_FS_TEX;
    }
}

A830_PM4_INTERNAL a830_status_t a830_pm4i_emit_const_load_direct_bytes(a830_pm4_stream_t *stream,
                                                  uint32_t stage,
                                                  uint32_t dst_vec4,
                                                  uint32_t size_vec4,
                                                  const void *src_bytes,
                                                  uint32_t copy_bytes) {
    if (size_vec4 == 0u) {
        return A830_OK;
    }
    uint32_t payload_dwords = size_vec4 * 4u;
    if (payload_dwords > 1024u) {
        return A830_ERR_CAPACITY;
    }
    uint32_t total_payload = 3u + payload_dwords;
    uint32_t hdr = 0u;
    if (!a830_pm4_type7_header(stage_load_opcode(stage), total_payload, &hdr)) {
        return A830_ERR_INVALID_ARG;
    }
    a830_status_t st = stream_reserve(stream, 1u + total_payload);
    if (st != A830_OK) {
        return st;
    }
    uint32_t total_bytes = payload_dwords * 4u;
    uint32_t *out = &stream->words[stream->word_count];
    out[0] = hdr;
    out[1] = a830_gen8_load_state6_0(dst_vec4,
                                     A830_ST6_CONSTANTS,
                                     A830_SS6_DIRECT,
                                     stage_shader_block(stage),
                                     size_vec4);
    out[2] = 0u;
    out[3] = 0u;
    uint32_t *dst = &out[4];
    uint32_t copied = (src_bytes && copy_bytes > 0u)
                          ? ((copy_bytes < total_bytes) ? copy_bytes : total_bytes)
                          : 0u;
    if (copied > 0u) {
        memcpy(dst, src_bytes, (size_t)copied);
    }
    if (copied < total_bytes) {
        memset((uint8_t *)dst + copied, 0, (size_t)(total_bytes - copied));
    }
    stream->word_count += 1u + total_payload;
    stream->packet_count++;
    return A830_OK;
}


static a830_status_t emit_const_load_indirect(a830_pm4_stream_t *stream,
                                              uint32_t stage,
                                              uint32_t dst_vec4,
                                              uint32_t size_vec4,
                                              uint64_t src_iova) {
    if (size_vec4 == 0u || src_iova == 0u || (src_iova & 0xFu) != 0u) {
        return A830_ERR_INVALID_ARG;
    }
    uint32_t pkt[3] = {
        a830_gen8_load_state6_0(dst_vec4,
                                A830_ST6_CONSTANTS,
                                A830_SS6_INDIRECT,
                                stage_shader_block(stage),
                                size_vec4),
        (uint32_t)(src_iova & 0xFFFFFFFFu),
        (uint32_t)(src_iova >> 32)
    };
    return a830_pm4_emit_pkt7(stream, stage_load_opcode(stage), pkt, 3u);
}


static a830_status_t emit_stage_ubo_descs(a830_pm4_stream_t *stream,
                                          const a830_ir3_shader_t *shader,
                                          const a830_bound_buffer_t *buffers,
                                          uint32_t buffer_mask) {
    if (!shader || shader->uses_bindless || !buffers || buffer_mask == 0u) {
        return A830_OK;
    }

    uint32_t max_slots = (A830_MAX_STAGE_BUFFERS < 16u) ? A830_MAX_STAGE_BUFFERS : 16u;
    uint32_t num_ubos = 0u;
    for (uint32_t i = 0u; i < max_slots; i++) {
        if ((buffer_mask & (1u << i)) != 0u && buffers[i].iova != 0u) {
            num_ubos = i + 1u;
        }
    }
    if (num_ubos == 0u) {
        return A830_OK;
    }

    uint32_t pkt[3u + 16u * 2u];
    pkt[0] = a830_gen8_load_state6_0(0u, A830_ST6_UBO, A830_SS6_DIRECT,
                                     stage_shader_block(shader->stage), num_ubos);
    pkt[1] = 0u;
    pkt[2] = 0u;
    for (uint32_t i = 0u; i < num_ubos; i++) {
        if ((buffer_mask & (1u << i)) != 0u && buffers[i].iova != 0u) {
            uint64_t va = buffers[i].iova;
            uint64_t sz_bytes = buffers[i].size ? buffers[i].size : (uint64_t)buffers[i].inline_size;
            uint64_t sz_vec4 = sz_bytes ? ((sz_bytes + 15ULL) / 16ULL) : 1ULL;
            if (sz_vec4 > 0x7FFFULL) {
                sz_vec4 = 0x7FFFULL;
            }
            pkt[3u + i * 2u + 0u] = (uint32_t)(va & 0xFFFFFFFFu);
            pkt[3u + i * 2u + 1u] =
                ((uint32_t)(va >> 32) & 0x1FFFFu) | ((uint32_t)sz_vec4 << 17);
        } else {
            pkt[3u + i * 2u + 0u] = 0u;
            pkt[3u + i * 2u + 1u] = 0u;
        }
    }

    uint32_t opcode = (shader->stage == A830_STAGE_VERTEX)
                          ? A830_CP_LOAD_STATE6_GEOM
                          : A830_CP_LOAD_STATE6_FRAG;
    return a830_pm4_emit_pkt7(stream, opcode, pkt, 3u + num_ubos * 2u);
}

A830_PM4_INTERNAL a830_status_t a830_pm4i_emit_shader_const_ranges(a830_pm4_stream_t *stream,
                                              const a830_ir3_shader_t *shader,
                                              const a830_bound_buffer_t *buffers,
                                              uint32_t buffer_mask,
                                              const a830_draw_desc_t *draw,
                                              const a830_compute_dispatch_desc_t *disp) {
    if (!shader) {
        return A830_OK;
    }

    a830_status_t ubo_st = emit_stage_ubo_descs(stream, shader, buffers, buffer_mask);
    if (ubo_st != A830_OK) {
        return ubo_st;
    }

    if (shader->imm_values && shader->imm_words > 0u) {
        uint32_t vec4s = (shader->imm_words + 3u) / 4u;
        if (vec4s > 256u) {
            return A830_ERR_CAPACITY;
        }
        a830_status_t st = a830_pm4i_emit_const_load_direct_bytes(stream, shader->stage,
                                                        shader->imm_offset_vec4, vec4s,
                                                        shader->imm_values,
                                                        shader->imm_words * (uint32_t)sizeof(uint32_t));
        if (st != A830_OK) return st;
    }

    bool emitted_dp_from_ubo = false;
    for (uint32_t i = 0; i < shader->ubo_range_count && i < A830_MAX_UBO_RANGES; i++) {
        const a830_ir3_const_range_t *cr = &shader->ubo_ranges[i];
        if (cr->src_end_bytes <= cr->src_begin_bytes) {
            continue;
        }
        uint32_t range_bytes = cr->src_end_bytes - cr->src_begin_bytes;
        uint32_t vec4s = (range_bytes + 15u) / 16u;
        if (vec4s > 256u) {
            return A830_ERR_CAPACITY;
        }
        if (cr->binding == A830_UBO_BINDING_DRIVER_PARAMS) {
            const uint8_t *dp_bytes = NULL;
            uint32_t dp_total_bytes = 0u;
            uint32_t cs_dp[16];
            uint32_t vs_dp[40];
            if (disp) {
                fill_cs_driver_params(shader, disp, cs_dp);
                dp_bytes = (const uint8_t *)cs_dp;
                dp_total_bytes = (uint32_t)sizeof(cs_dp);
            } else if (draw) {
                fill_vs_driver_params(draw, vs_dp);
                dp_bytes = (const uint8_t *)vs_dp;
                dp_total_bytes = (uint32_t)sizeof(vs_dp);
            } else {
                return A830_ERR_INVALID_ARG;
            }

            const void *src_ptr = NULL;
            uint32_t copy_bytes = 0u;
            if (cr->src_begin_bytes < dp_total_bytes) {
                uint32_t end_b = (cr->src_end_bytes < dp_total_bytes)
                                     ? cr->src_end_bytes
                                     : dp_total_bytes;
                copy_bytes = end_b - cr->src_begin_bytes;
                src_ptr = dp_bytes + cr->src_begin_bytes;
            }
            a830_status_t st = a830_pm4i_emit_const_load_direct_bytes(stream, shader->stage,
                                                            cr->dst_vec4_offset, vec4s,
                                                            src_ptr, copy_bytes);
            if (st != A830_OK) return st;
            emitted_dp_from_ubo = true;
            continue;
        }
        if (cr->binding >= A830_MAX_STAGE_BUFFERS ||
            !(buffer_mask & (1u << cr->binding))) {
            return A830_ERR_INVALID_ARG;
        }

        const a830_bound_buffer_t *bb = &buffers[cr->binding];
        if (bb->inline_data && bb->inline_size > 0u) {
            const void *src_ptr = NULL;
            uint32_t copy_bytes = 0u;
            if (cr->src_begin_bytes < bb->inline_size) {
                copy_bytes = bb->inline_size - cr->src_begin_bytes;
                src_ptr = (const uint8_t *)bb->inline_data + cr->src_begin_bytes;
            }
            a830_status_t st = a830_pm4i_emit_const_load_direct_bytes(stream, shader->stage,
                                                            cr->dst_vec4_offset, vec4s,
                                                            src_ptr, copy_bytes);
            if (st != A830_OK) return st;
        } else if (bb->iova != 0u) {
            uint64_t src_va = bb->iova + (uint64_t)cr->src_begin_bytes;
            if ((src_va & 0xFu) != 0u) {
                return A830_ERR_INVALID_ARG;
            }
            a830_status_t st = emit_const_load_indirect(stream, shader->stage,
                                                        cr->dst_vec4_offset, vec4s, src_va);
            if (st != A830_OK) return st;
        } else {
            return A830_ERR_INVALID_ARG;
        }
    }

    if (shader->driver_params_words > 0u && draw) {
        if (!emitted_dp_from_ubo) {
            uint32_t dp_vec4s = (shader->driver_params_words + 3u) / 4u;
            if (dp_vec4s > 4u) {
                return A830_ERR_CAPACITY;
            }
            uint32_t dp[16];
            memset(dp, 0, sizeof(dp));
            dp[0] = draw->indexed ? (uint32_t)draw->base_vertex : draw->vertex_start;
            dp[1] = draw->base_instance;
            dp[2] = 0u; /* draw_id */
            dp[3] = draw->indexed ? 0xFFFFFFFFu : 0u;
            if (dp_vec4s >= 2u) {
                dp[4] = f32_bits((float)(draw->viewport.width * 0.5));
                dp[5] = f32_bits((float)(draw->viewport.height * 0.5));
                dp[6] = f32_bits((float)draw->viewport.origin_x);
                dp[7] = f32_bits((float)draw->viewport.origin_y);
            }
            a830_status_t st = emit_const_load_direct(stream, shader->stage,
                                                      shader->driver_params_vec4_offset,
                                                      dp_vec4s, dp);
            if (st != A830_OK) return st;
        }
    } else if (disp) {
        if (shader->driver_params_words > 0u) {
            if (!emitted_dp_from_ubo) {
                uint32_t dp_vec4s = (shader->driver_params_words + 3u) / 4u;
                if (dp_vec4s > 4u) {
                    return A830_ERR_CAPACITY;
                }
                uint32_t dp[16];
                fill_cs_driver_params(shader, disp, dp);
                a830_status_t st = emit_const_load_direct(stream, shader->stage,
                                                          shader->driver_params_vec4_offset,
                                                          dp_vec4s, dp);
                if (st != A830_OK) return st;
            }
        } else if (!emitted_dp_from_ubo) {
            if (shader->cs_const_num_workgroups_vec4 != 0u) {
                uint32_t nw[4] = {
                    disp->threadgroups[0], disp->threadgroups[1], disp->threadgroups[2], 3u
                };
                a830_status_t st = emit_const_load_direct(stream, shader->stage,
                                                          shader->cs_const_num_workgroups_vec4,
                                                          1u, nw);
                if (st != A830_OK) return st;
            }
            if (shader->cs_const_local_size_vec4 != 0u) {
                uint32_t ls[4] = {
                    disp->threads_per_tg[0], disp->threads_per_tg[1], disp->threads_per_tg[2], 0u
                };
                a830_status_t st = emit_const_load_direct(stream, shader->stage,
                                                          shader->cs_const_local_size_vec4,
                                                          1u, ls);
                if (st != A830_OK) return st;
            }
        }
    }

    return A830_OK;
}


bool a830_pm4_type4_header(uint32_t reg, uint32_t count, uint32_t *out_header) {
    if (!out_header || reg > 0x3FFFFu || count == 0u || count > 127u ||
        (count - 1u) > (0x3FFFFu - reg)) {
        return false;
    }
    *out_header = 0x40000000u |
                  count |
                  (pm4_odd_parity(count) << 7) |
                  (reg << 8) |
                  (pm4_odd_parity(reg) << 27);
    return true;
}

bool a830_pm4_type7_header(uint32_t opcode, uint32_t count, uint32_t *out_header) {
    if (!out_header || opcode > 127u || count > 0x3FFFu) {
        return false;
    }
    *out_header = 0x70000000u |
                  count |
                  (pm4_odd_parity(count) << 15) |
                  (opcode << 16) |
                  (pm4_odd_parity(opcode) << 23);
    return true;
}

bool a830_pm4_plan(const uint32_t *words, size_t word_count, a830_pm4_packet_info_t *out_info) {
    if (!words || word_count == 0u || !out_info) {
        return false;
    }
    uint32_t hdr = words[0];
    uint32_t pkt_type = hdr >> 28;
    uint32_t expected_hdr = 0u;

    memset(out_info, 0, sizeof(*out_info));
    if (pkt_type == 4u) {
        uint32_t count = hdr & 0x7Fu;
        uint32_t reg = (hdr >> 8) & 0x3FFFFu;
        if (!a830_pm4_type4_header(reg, count, &expected_hdr) || expected_hdr != hdr) {
            return false;
        }
        if ((size_t)count + 1u > word_count) {
            return false;
        }
        out_info->is_type7 = false;
        out_info->header = hdr;
        out_info->reg_or_opcode = reg;
        out_info->payload_words = count;
        out_info->total_words = count + 1u;
        return true;
    }
    if (pkt_type == 7u) {
        uint32_t count = hdr & 0x3FFFu;
        uint32_t opcode = (hdr >> 16) & 0x7Fu;
        if (!a830_pm4_type7_header(opcode, count, &expected_hdr) || expected_hdr != hdr) {
            return false;
        }
        if ((size_t)count + 1u > word_count) {
            return false;
        }
        out_info->is_type7 = true;
        out_info->header = hdr;
        out_info->reg_or_opcode = opcode;
        out_info->payload_words = count;
        out_info->total_words = count + 1u;
        return true;
    }
    return false;
}

/* fix14 §1A.2 ①: ASTC 2D block decoder. Returns the FMT6 encoding for `pixel_format` when it is
 * one of the 14 standard ASTC block sizes (sRGB 186..200 / LDR 204..218 / HDR 222..236), else
 * 0xFFFFFFFFu. `is_srgb` reports the sRGB view only. All ASTC blocks are 16 bytes. */
static uint32_t a830_astc_fmt6(uint32_t pixel_format, uint32_t *out_bw, uint32_t *out_bh,
                                    bool *out_is_srgb) {
    if (out_bw) *out_bw = 0u;
    if (out_bh) *out_bh = 0u;
    if (out_is_srgb) *out_is_srgb = false;
    uint32_t bw = 0u, bh = 0u;
    switch (pixel_format) {
    /* sRGB views (MTLPixelFormat 186..200) */
    case A830_FMT_ASTC_4X4_SRGB:   bw = 4u;  bh = 4u;  break;
    case A830_FMT_ASTC_5X4_SRGB:   bw = 5u;  bh = 4u;  break;
    case A830_FMT_ASTC_5X5_SRGB:   bw = 5u;  bh = 5u;  break;
    case A830_FMT_ASTC_6X5_SRGB:   bw = 6u;  bh = 5u;  break;
    case A830_FMT_ASTC_6X6_SRGB:   bw = 6u;  bh = 6u;  break;
    case A830_FMT_ASTC_8X5_SRGB:   bw = 8u;  bh = 5u;  break;
    case A830_FMT_ASTC_8X6_SRGB:   bw = 8u;  bh = 6u;  break;
    case A830_FMT_ASTC_8X8_SRGB:   bw = 8u;  bh = 8u;  break;
    case A830_FMT_ASTC_10X5_SRGB:  bw = 10u; bh = 5u;  break;
    case A830_FMT_ASTC_10X6_SRGB:  bw = 10u; bh = 6u;  break;
    case A830_FMT_ASTC_10X8_SRGB:  bw = 10u; bh = 8u;  break;
    case A830_FMT_ASTC_10X10_SRGB: bw = 10u; bh = 10u; break;
    case A830_FMT_ASTC_12X10_SRGB: bw = 12u; bh = 10u; break;
    case A830_FMT_ASTC_12X12_SRGB: bw = 12u; bh = 12u; break;
    /* LDR views (204..218) */
    case A830_FMT_ASTC_4X4_LDR:    bw = 4u;  bh = 4u;  break;
    case A830_FMT_ASTC_5X4_LDR:    bw = 5u;  bh = 4u;  break;
    case A830_FMT_ASTC_5X5_LDR:    bw = 5u;  bh = 5u;  break;
    case A830_FMT_ASTC_6X5_LDR:    bw = 6u;  bh = 5u;  break;
    case A830_FMT_ASTC_6X6_LDR:    bw = 6u;  bh = 6u;  break;
    case A830_FMT_ASTC_8X5_LDR:    bw = 8u;  bh = 5u;  break;
    case A830_FMT_ASTC_8X6_LDR:    bw = 8u;  bh = 6u;  break;
    case A830_FMT_ASTC_8X8_LDR:    bw = 8u;  bh = 8u;  break;
    case A830_FMT_ASTC_10X5_LDR:   bw = 10u; bh = 5u;  break;
    case A830_FMT_ASTC_10X6_LDR:   bw = 10u; bh = 6u;  break;
    case A830_FMT_ASTC_10X8_LDR:   bw = 10u; bh = 8u;  break;
    case A830_FMT_ASTC_10X10_LDR:  bw = 10u; bh = 10u; break;
    case A830_FMT_ASTC_12X10_LDR:  bw = 12u; bh = 10u; break;
    case A830_FMT_ASTC_12X12_LDR:  bw = 12u; bh = 12u; break;
    /* HDR views (222..236) */
    case A830_FMT_ASTC_4X4_HDR:    bw = 4u;  bh = 4u;  break;
    case A830_FMT_ASTC_5X4_HDR:    bw = 5u;  bh = 4u;  break;
    case A830_FMT_ASTC_5X5_HDR:    bw = 5u;  bh = 5u;  break;
    case A830_FMT_ASTC_6X5_HDR:    bw = 6u;  bh = 5u;  break;
    case A830_FMT_ASTC_6X6_HDR:    bw = 6u;  bh = 6u;  break;
    case A830_FMT_ASTC_8X5_HDR:    bw = 8u;  bh = 5u;  break;
    case A830_FMT_ASTC_8X6_HDR:    bw = 8u;  bh = 6u;  break;
    case A830_FMT_ASTC_8X8_HDR:    bw = 8u;  bh = 8u;  break;
    case A830_FMT_ASTC_10X5_HDR:   bw = 10u; bh = 5u;  break;
    case A830_FMT_ASTC_10X6_HDR:   bw = 10u; bh = 6u;  break;
    case A830_FMT_ASTC_10X8_HDR:   bw = 10u; bh = 8u;  break;
    case A830_FMT_ASTC_10X10_HDR:  bw = 10u; bh = 10u; break;
    case A830_FMT_ASTC_12X10_HDR:  bw = 12u; bh = 10u; break;
    case A830_FMT_ASTC_12X12_HDR:  bw = 12u; bh = 12u; break;
    default:
        return 0xFFFFFFFFu;
    }
    /* FMT6 encodes the block footprint only: sRGB / LDR / HDR share one value and select the
     * sRGB decode through the separate is_srgb bit (TEX_MEMOBJ_4), never a distinct fmt. */
    static const uint32_t kFmt6[14] = {
        A830_FMT6_ASTC_4x4,   A830_FMT6_ASTC_5x4,   A830_FMT6_ASTC_5x5,
        A830_FMT6_ASTC_6x5,   A830_FMT6_ASTC_6x6,   A830_FMT6_ASTC_8x5,
        A830_FMT6_ASTC_8x6,   A830_FMT6_ASTC_8x8,   A830_FMT6_ASTC_10x5,
        A830_FMT6_ASTC_10x6,  A830_FMT6_ASTC_10x8,  A830_FMT6_ASTC_10x10,
        A830_FMT6_ASTC_12x10, A830_FMT6_ASTC_12x12,
    };
    static const uint32_t kBw[14] = {4u, 5u, 5u, 6u, 6u, 8u, 8u, 8u, 10u, 10u, 10u, 10u, 12u, 12u};
    static const uint32_t kBh[14] = {4u, 4u, 5u, 5u, 6u, 5u, 6u, 8u, 5u,  6u,  8u,  10u, 10u, 12u};
    for (uint32_t i = 0u; i < 14u; ++i) {
        if (bw == kBw[i] && bh == kBh[i]) {
            if (out_bw) *out_bw = bw;
            if (out_bh) *out_bh = bh;
            if (out_is_srgb) *out_is_srgb = (pixel_format <= 200u);
            return kFmt6[i];
        }
    }
    return 0xFFFFFFFFu;
}

bool a830_format_block_size(uint32_t pixel_format, uint32_t *out_block_w,
                                 uint32_t *out_block_h, uint32_t *out_bytes_per_block) {
    uint32_t bw = 0u, bh = 0u;
    bool srgb = false;
    if (a830_astc_fmt6(pixel_format, &bw, &bh, &srgb) == 0xFFFFFFFFu) {
        if (out_block_w) *out_block_w = 1u;
        if (out_block_h) *out_block_h = 1u;
        if (out_bytes_per_block) *out_bytes_per_block = 0u;
        return false;
    }
    if (out_block_w) *out_block_w = bw;
    if (out_block_h) *out_block_h = bh;
    if (out_bytes_per_block) *out_bytes_per_block = 16u;
    return true;
}

a830_status_t a830_map_pixel_format(uint32_t pixel_format, a830_format_info_t *out_info) {
    if (!out_info) {
        return A830_ERR_INVALID_ARG;
    }
    memset(out_info, 0, sizeof(*out_info));

    switch (pixel_format) {
    case A830_FMT_A8_UNORM:
        out_info->fmt = A830_FMT6_A8_UNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_UNORM8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 1u;
        return A830_OK;

    case A830_FMT_R8_UNORM:
        out_info->fmt = A830_FMT6_8_UNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_UNORM8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 1u;
        return A830_OK;

    case A830_FMT_R8_SNORM:
        out_info->fmt = A830_FMT6_8_SNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_SNORM8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 1u;
        return A830_OK;

    case A830_FMT_R8_UINT:
        out_info->fmt = A830_FMT6_8_UINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 1u;
        return A830_OK;

    case A830_FMT_R8_SINT:
        out_info->fmt = A830_FMT6_8_SINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 1u;
        return A830_OK;

    case A830_FMT_R16_UNORM:
        out_info->fmt = A830_FMT6_16_UNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        return A830_OK;

    case A830_FMT_R16_SNORM:
        out_info->fmt = A830_FMT6_16_SNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        return A830_OK;

    case A830_FMT_R16_UINT:
        out_info->fmt = A830_FMT6_16_UINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 2u;
        return A830_OK;

    case A830_FMT_R16_SINT:
        out_info->fmt = A830_FMT6_16_SINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 2u;
        return A830_OK;

    case A830_FMT_R16_FLOAT:
        out_info->fmt = A830_FMT6_16_FLOAT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        out_info->is_float = true;
        return A830_OK;

    case A830_FMT_RG8_UNORM:
        out_info->fmt = A830_FMT6_8_8_UNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_UNORM8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        return A830_OK;

    case A830_FMT_B5G6R5_UNORM:
        out_info->fmt = A830_FMT6_5_6_5_UNORM;
        out_info->swap = A830_SWAP_WXYZ;
        out_info->r2d_ifmt = A830_R2D_UNORM8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        return A830_OK;

    case A830_FMT_A1BGR5_UNORM:
        out_info->fmt = A830_FMT6_1_5_5_5_UNORM;
        out_info->swap = A830_SWAP_WXYZ;
        out_info->r2d_ifmt = A830_R2D_UNORM8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        return A830_OK;

    case A830_FMT_ABGR4_UNORM:
        out_info->fmt = A830_FMT6_4_4_4_4_UNORM;
        out_info->swap = A830_SWAP_XYZW;
        out_info->r2d_ifmt = A830_R2D_UNORM8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        return A830_OK;

    case A830_FMT_BGR5A1_UNORM:
        out_info->fmt = A830_FMT6_5_5_5_1_UNORM;
        out_info->swap = A830_SWAP_WXYZ;
        out_info->r2d_ifmt = A830_R2D_UNORM8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        return A830_OK;

    case A830_FMT_RG8_SNORM:
        out_info->fmt = A830_FMT6_8_8_SNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_SNORM8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 2u;
        return A830_OK;

    case A830_FMT_RG8_UINT:
        out_info->fmt = A830_FMT6_8_8_UINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 2u;
        return A830_OK;

    case A830_FMT_RG8_SINT:
        out_info->fmt = A830_FMT6_8_8_SINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 2u;
        return A830_OK;

    case A830_FMT_R32_UINT:
        out_info->fmt = A830_FMT6_32_UINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_R32_SINT:
        out_info->fmt = A830_FMT6_32_SINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_R32_FLOAT:
        out_info->fmt = A830_FMT6_32_FLOAT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_float = true;
        return A830_OK;

    case A830_FMT_RG16_UNORM:
        out_info->fmt = A830_FMT6_16_16_UNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_RG16_SNORM:
        out_info->fmt = A830_FMT6_16_16_SNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_RG16_UINT:
        out_info->fmt = A830_FMT6_16_16_UINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_RG16_SINT:
        out_info->fmt = A830_FMT6_16_16_SINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_RG16_FLOAT:
        out_info->fmt = A830_FMT6_16_16_FLOAT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_float = true;
        return A830_OK;

    case A830_FMT_RGBA8_UNORM:
        out_info->fmt = A830_FMT6_8_8_8_8_UNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_UNORM8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_RGBA8_SRGB:
        out_info->fmt = A830_FMT6_8_8_8_8_UNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_UNORM8_SRGB;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_srgb = true;
        return A830_OK;

    case A830_FMT_RGBA8_SNORM:
        out_info->fmt = A830_FMT6_8_8_8_8_SNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_SNORM8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_RGBA8_UINT:
        out_info->fmt = A830_FMT6_8_8_8_8_UINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_RGBA8_SINT:
        out_info->fmt = A830_FMT6_8_8_8_8_SINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_BGRA8_UNORM:
        out_info->fmt = A830_FMT6_8_8_8_8_UNORM;
        out_info->swap = A830_SWAP_WXYZ;
        out_info->r2d_ifmt = A830_R2D_UNORM8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_BGRA8_SRGB:
        out_info->fmt = A830_FMT6_8_8_8_8_UNORM;
        out_info->swap = A830_SWAP_WXYZ;
        out_info->r2d_ifmt = A830_R2D_UNORM8_SRGB;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_srgb = true;
        return A830_OK;

    case A830_FMT_RGB10A2_UNORM:
        out_info->fmt = A830_FMT6_10_10_10_2_UNORM_DEST;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_RGB10A2_UINT:
        out_info->fmt = A830_FMT6_10_10_10_2_UINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_BGR10A2_UNORM:
        out_info->fmt = A830_FMT6_10_10_10_2_UNORM_DEST;
        out_info->swap = A830_SWAP_WXYZ;
        out_info->r2d_ifmt = A830_R2D_FLOAT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        return A830_OK;

    case A830_FMT_RG11B10_FLOAT:
        out_info->fmt = A830_FMT6_11_11_10_FLOAT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_float = true;
        return A830_OK;

    case A830_FMT_RG32_UINT:
        out_info->fmt = A830_FMT6_32_32_UINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 8u;
        return A830_OK;

    case A830_FMT_RG32_SINT:
        out_info->fmt = A830_FMT6_32_32_SINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 8u;
        return A830_OK;

    case A830_FMT_RG32_FLOAT:
        out_info->fmt = A830_FMT6_32_32_FLOAT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 8u;
        out_info->is_float = true;
        return A830_OK;

    case A830_FMT_RGBA16_UNORM:
        out_info->fmt = A830_FMT6_16_16_16_16_UNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 8u;
        return A830_OK;

    case A830_FMT_RGBA16_SNORM:
        out_info->fmt = A830_FMT6_16_16_16_16_SNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 8u;
        return A830_OK;

    case A830_FMT_RGBA16_UINT:
        out_info->fmt = A830_FMT6_16_16_16_16_UINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 8u;
        return A830_OK;

    case A830_FMT_RGBA16_SINT:
        out_info->fmt = A830_FMT6_16_16_16_16_SINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 8u;
        return A830_OK;

    case A830_FMT_RGBA16_FLOAT:
        out_info->fmt = A830_FMT6_16_16_16_16_FLOAT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 8u;
        out_info->is_float = true;
        return A830_OK;

    case A830_FMT_RGBA32_UINT:
        out_info->fmt = A830_FMT6_32_32_32_32_UINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 16u;
        return A830_OK;

    case A830_FMT_RGBA32_SINT:
        out_info->fmt = A830_FMT6_32_32_32_32_SINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_SINT;
        out_info->bpp = 16u;
        return A830_OK;

    case A830_FMT_RGBA32_FLOAT:
        out_info->fmt = A830_FMT6_32_32_32_32_FLOAT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 16u;
        out_info->is_float = true;
        return A830_OK;

    case A830_FMT_DEPTH32_FLOAT:
        out_info->fmt = A830_FMT6_32_FLOAT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_float = true;
        out_info->is_depth = true;
        return A830_OK;

    case A830_FMT_DEPTH16_UNORM:
        out_info->fmt = A830_FMT6_16_UNORM;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT16;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 2u;
        out_info->is_depth = true;
        return A830_OK;

    case A830_FMT_STENCIL8:
        out_info->fmt = A830_FMT6_8_UINT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_INT8;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_UINT;
        out_info->bpp = 1u;
        out_info->is_depth = true;
        return A830_OK;

    case A830_FMT_DEPTH32_STENCIL8:
        out_info->fmt = A830_FMT6_32_FLOAT;
        out_info->swap = A830_SWAP_WZYX;
        out_info->r2d_ifmt = A830_R2D_FLOAT32;
        out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
        out_info->bpp = 4u;
        out_info->is_float = true;
        out_info->is_depth = true;
        return A830_OK;

    default:
        break;
    }

    /* fix14 §1A.2 ①: ASTC 2D (14 block sizes x sRGB/LDR/HDR), 16 bytes per block. */
    {
        uint32_t astc_bw = 0u, astc_bh = 0u;
        bool astc_srgb = false;
        const uint32_t fmt6 = a830_astc_fmt6(pixel_format, &astc_bw, &astc_bh, &astc_srgb);
        if (fmt6 != 0xFFFFFFFFu) {
            out_info->fmt = (enum a830_a6xx_format)fmt6;
            out_info->swap = A830_SWAP_WZYX;
            out_info->r2d_ifmt = A830_R2D_UNORM8; /* A2D/TPL1 never samples ASTC; only 16B block copies */
            out_info->a2d_out_type = A830_OUTPUT_IFMT_2D_FLOAT;
            out_info->bpp = 16u; /* bytes per block, NOT per texel (see validate_surface) */
            out_info->is_srgb = astc_srgb;
            return A830_OK;
        }
    }
    return A830_ERR_UNSUPPORTED;
}

a830_status_t a830_pm4_init(a830_pm4_stream_t *stream,
                            uint32_t *words,
                            uint32_t word_capacity,
                            const a830_bo_t *bo,
                            uint64_t iova) {
    if (!stream || !words || word_capacity == 0u) {
        return A830_ERR_INVALID_ARG;
    }
    memset(stream, 0, sizeof(*stream));
    stream->words = words;
    stream->word_capacity = word_capacity;
    stream->bo = bo;
    stream->iova = (iova != 0u) ? iova : (bo ? bo->iova : 0u);
    return A830_OK;
}

a830_status_t a830_pm4_emit_pkt4(a830_pm4_stream_t *stream,
                                 uint32_t reg,
                                 const uint32_t *values,
                                 uint32_t count) {
    if (!values && count > 0u) {
        return A830_ERR_INVALID_ARG;
    }
    uint32_t hdr = 0u;
    if (!a830_pm4_type4_header(reg, count, &hdr)) {
        return A830_ERR_INVALID_ARG;
    }
    if (is_kmd_protected_a830_range(reg, count)) {
        return A830_ERR_UNSUPPORTED;
    }
    a830_status_t st = stream_reserve(stream, 1u + count);
    if (st != A830_OK) {
        return st;
    }
    stream->words[stream->word_count++] = hdr;
    memcpy(&stream->words[stream->word_count], values, (size_t)count * sizeof(uint32_t));
    stream->word_count += count;
    stream->packet_count++;
    return A830_OK;
}

a830_status_t a830_pm4_emit_reg(a830_pm4_stream_t *stream, uint32_t reg, uint32_t value) {
    uint32_t hdr = 0u;
    if (!a830_pm4_type4_header(reg, 1u, &hdr)) {
        return A830_ERR_INVALID_ARG;
    }
    if (is_kmd_protected_a830_range(reg, 1u)) {
        return A830_ERR_UNSUPPORTED;
    }
    a830_status_t st = stream_reserve(stream, 2u);
    if (st != A830_OK) {
        return st;
    }
    uint32_t *out = &stream->words[stream->word_count];
    out[0] = hdr;
    out[1] = value;
    stream->word_count += 2u;
    stream->packet_count++;
    return A830_OK;
}

a830_status_t a830_pm4_emit_reg64(a830_pm4_stream_t *stream, uint32_t reg_lo, uint64_t value) {
    uint32_t pair[2] = {
        (uint32_t)(value & 0xFFFFFFFFu),
        (uint32_t)(value >> 32)
    };
    return a830_pm4_emit_pkt4(stream, reg_lo, pair, 2u);
}

a830_status_t a830_pm4_emit_pkt7(a830_pm4_stream_t *stream,
                                 uint32_t opcode,
                                 const uint32_t *payload,
                                 uint32_t count) {
    if (count > 0u && !payload) {
        return A830_ERR_INVALID_ARG;
    }
    uint32_t hdr = 0u;
    if (!a830_pm4_type7_header(opcode, count, &hdr)) {
        return A830_ERR_INVALID_ARG;
    }
    a830_status_t st = stream_reserve(stream, 1u + count);
    if (st != A830_OK) {
        return st;
    }
    stream->words[stream->word_count++] = hdr;
    if (count > 0u) {
        memcpy(&stream->words[stream->word_count], payload, (size_t)count * sizeof(uint32_t));
        stream->word_count += count;
    }
    stream->packet_count++;
    return A830_OK;
}

a830_status_t a830_pm4_validate(const uint32_t *words,
                                uint32_t word_count,
                                uint32_t *out_packet_count) {
    if (!words || word_count == 0u) {
        return A830_ERR_INVALID_ARG;
    }
    uint32_t pos = 0u;
    uint32_t pkts = 0u;
    while (pos < word_count) {
        a830_pm4_packet_info_t info;
        if (!a830_pm4_plan(&words[pos], (size_t)(word_count - pos), &info)) {
            return A830_ERR_PARSE;
        }
        if (!info.is_type7) {
            if (is_kmd_protected_a830_range(info.reg_or_opcode, info.payload_words)) {
                return A830_ERR_UNSUPPORTED;
            }
        }
        pos += info.total_words;
        pkts++;
    }
    if (out_packet_count) {
        *out_packet_count = pkts;
    }
    return A830_OK;
}

/* -------------------------------------------------------------------------- */
/* High-Level A830 Encoders                                                   */
/* -------------------------------------------------------------------------- */

a830_status_t a830_pm4_emit_preamble_a830(a830_pm4_stream_t *stream,
                                          uint64_t border_color_iova,
                                          uint64_t tess_iova) {
    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 176u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;

    emit_thread_control_fast(&p, A830_CP_SET_THREAD_BOTH);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);

    /* UMD-safe static magic regs from freedreno_devices.py: a8xx_base_raw_magic_regs */
    for (uint32_t i = 0; i < 6u; i++) {
        emit_reg_fast(&p, A830_REG_GRAS_BIN_FOVEAT_XY_FDM(i), 0u);
    }
    uint32_t rb_zeros[7] = { 0u, 0u, 0u, 0u, 0u, 0u, 0u };
    emit_pkt4_fast(&p, A830_REG_A6XX_RB_UNKNOWN_8818, rb_zeros, 7u);
    emit_reg_fast(&p, A830_REG_A7XX_RB_LRZ_CNTL2, 0u);
    emit_reg_fast(&p, A830_REG_RB_RESOLVE_CNTL_5, 1u);

    uint32_t sp_ab[2] = { 0u, 0u };
    emit_pkt4_fast(&p, A830_REG_A7XX_SP_UNKNOWN_AB01, sp_ab, 2u);
    emit_reg_fast(&p, A830_REG_SP_UNKNOWN_AB23, 0u);

    uint32_t tpl1_rot[2] = { 4u, 0u }; /* TPL1_PS_ROTATION_CNTL=4, TPL1_PS_SWIZZLE_CNTL=0 */
    emit_pkt4_fast(&p, A830_REG_A6XX_TPL1_PS_ROTATION_CNTL, tpl1_rot, 2u);

    emit_reg_fast(&p, A830_REG_PC_UNKNOWN_980B, 0x00800280u);
    emit_reg_fast(&p, A830_REG_PC_MODE_CNTL, 0x00003F00u);

    /* tu6_init_hw core state (A8XX safe subset) */
    emit_reg_fast(&p, A830_REG_A6XX_SP_PERFCTR_SHADER_MASK, 0x3Fu);
    emit_reg_fast(&p, A830_REG_SP_GFX_USIZE, 0u);
    emit_reg_fast(&p, A830_REG_A6XX_SP_UNKNOWN_A9A8, 0u);
    emit_reg_fast(&p, A830_REG_A6XX_SP_MODE_CNTL, 0x1u | (A830_ISAMMODE_GL << 1));
    emit_reg_fast(&p, A830_REG_A6XX_VFD_MODE_CNTL, 0x3u);
    emit_reg_fast(&p, A830_REG_A6XX_RB_MODE_CNTL, 0x00000010u);
    emit_reg_fast(&p, A830_REG_GRAS_MODE_CNTL, 0x2u);

    emit_reg_fast(&p, A830_REG_VPC_REPLACE_MODE_CNTL, 0u);
    emit_reg_fast(&p, A830_REG_VPC_ROTATION_CNTL, 0u);
    emit_reg_fast(&p, A830_REG_VPC_SO_OVERRIDE, 1u);
    emit_reg_fast(&p, A830_REG_GRAS_SC_SCREEN_SCISSOR_CNTL, 0u);

    uint32_t tpl1_mode = A830_ISAMMODE_GL | (1u << 5) | (1u << 7) | (1u << 12);
    emit_reg_fast(&p, A830_REG_TPL1_MODE_CNTL, tpl1_mode);
    emit_reg_fast(&p, A830_REG_A7XX_SP_REG_PROG_ID_3, 0xFCu);
    emit_reg_fast(&p, A830_REG_A6XX_VFD_RENDER_MODE, 0u);
    emit_reg_fast(&p, A830_REG_A6XX_RB_ALPHA_TEST_CNTL, 0u);
    emit_reg_fast(&p, A830_REG_SP_ALPHA_TEST_CNTL, 0u);

    emit_reg64_fast(&p, A830_REG_A6XX_TPL1_GFX_BORDER_COLOR_BASE, border_color_iova);
    emit_reg64_fast(&p, A830_REG_A6XX_TPL1_CS_BORDER_COLOR_BASE, border_color_iova);

    if (tess_iova != 0u) {
        emit_reg_fast(&p, A830_REG_PC_HS_BUFFER_SIZE, 0x20000u);
        emit_reg_fast(&p, A830_REG_PC_TF_BUFFER_SIZE, 0x20000u);
        emit_reg64_fast(&p, A830_REG_PC_TESS_BASE, tess_iova);
    }

    emit_reg_fast(&p, A830_REG_GRAS_LRZ_CNTL, 0u);
    emit_reg_fast(&p, A830_REG_GRAS_LRZ_DEPTH_BUFFER_INFO, 0u);
    uint32_t depth_bounds[2] = { 0u, 0x3F800000u };
    emit_pkt4_fast(&p, A830_REG_A6XX_RB_DEPTH_BOUND_MIN, depth_bounds, 2u);
    emit_reg_fast(&p, A830_REG_SP_UPDATE_CNTL, A830_GEN8_SP_UPDATE_CNTL_ALL);

    emit_reg_fast(&p, A830_REG_A6XX_SP_PS_CNTL_0, 0u);
    emit_reg_fast(&p, A830_REG_A7XX_SP_VS_CONST_CONFIG, a830_gen8_sp_const_config(8u, 1u));

    emit_thread_control_fast(&p, A830_CP_SET_THREAD_BR);
    emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
    emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_COLOR);
    emit_event7_fast(&p, A830_EV_CCU_CLEAN_DEPTH);
    emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_DEPTH);
    emit_event7_fast(&p, A830_EV_CACHE_CLEAN);
    emit_event7_fast(&p, A830_EV_CACHE_INVALIDATE7);
    emit_ccu_cntl_fast(&p, stream, false);
    emit_vpc_gmem_carveout_fast(&p, stream, false);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);

    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

a830_status_t a830_pm4_emit_gmem_sysmem_barrier(a830_pm4_stream_t *stream,
                                                bool to_gmem,
                                                bool flush_color,
                                                bool flush_depth,
                                                bool flush_uche) {
    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 40u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;

    if (flush_color) {
        emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
        b6_on_ccu_clean(stream);
        emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_COLOR);
        b6_on_ccu_inv(stream);
    }
    if (flush_depth) {
        emit_event7_fast(&p, A830_EV_CCU_CLEAN_DEPTH);
        b6_on_ccu_clean(stream);
        emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_DEPTH);
        b6_on_ccu_inv(stream);
    }
    if (flush_uche) {
        emit_event7_fast(&p, A830_EV_CACHE_CLEAN);
        b6_on_uche_clean(stream);
        emit_event7_fast(&p, A830_EV_CACHE_INVALIDATE7);
        b6_on_uche_inv(stream);
    }
    emit_pkt7_0_fast(&p, A830_CP_WAIT_MEM_WRITES);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_ME);
    b6_on_wfi(stream);

    emit_ccu_cntl_fast(&p, stream, to_gmem);
    emit_vpc_gmem_carveout_fast(&p, stream, to_gmem);

    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

a830_status_t a830_pm4_emit_rb_to_tpl1_barrier(a830_pm4_stream_t *stream,
                                               bool clean_color,
                                               bool clean_depth,
                                               bool clean_uche,
                                               bool inv_uche) {
    if (!stream) return A830_ERR_INVALID_ARG;
    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 16u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;

    if (!clean_color && !clean_depth && !clean_uche && !inv_uche) {
        emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
        b6_on_wfi(stream);
        blk.p = p;
        a830_pm4_end_block(stream, &blk);
        return A830_OK;
    }
    if (clean_color) {
        emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
        b6_on_ccu_clean(stream);
    }
    if (clean_depth) {
        emit_event7_fast(&p, A830_EV_CCU_CLEAN_DEPTH);
        b6_on_ccu_clean(stream);
    }
    if (clean_uche) {
        emit_event7_fast(&p, A830_EV_CACHE_CLEAN);
        b6_on_uche_clean(stream);
    }
    if (inv_uche) {
        emit_event7_fast(&p, A830_EV_CACHE_INVALIDATE7);
        b6_on_uche_inv(stream);
    }
    emit_pkt7_0_fast(&p, A830_CP_WAIT_MEM_WRITES);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    b6_on_wfi(stream);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

a830_status_t a830_pm4_emit_ccu_depth_pre_clear_sync(a830_pm4_stream_t *stream) {
    if (!stream) return A830_ERR_INVALID_ARG;
    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 8u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    emit_event7_fast(&p, A830_EV_CCU_CLEAN_DEPTH);
    emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_DEPTH);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    b6_on_ccu_clean(stream);
    b6_on_ccu_inv(stream);
    b6_on_wfi(stream);
    stream->flags &= ~A830_STREAM_INTERNAL_DEFER_DEPTH;
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}

a830_status_t a830_pm4_emit_segment_end_clean(a830_pm4_stream_t *stream,
                                              bool clean_ccu_color,
                                              bool clean_ccu_depth,
                                              bool clean_uche) {
    if (!stream) return A830_ERR_INVALID_ARG;
    if (!clean_ccu_color && !clean_ccu_depth && !clean_uche) {
        return A830_OK;
    }
    pm4_block_t blk;
    a830_status_t st = a830_pm4_begin_block(stream, 16u, &blk);
    if (st != A830_OK) return st;
    uint32_t *p = blk.p;
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    if (clean_ccu_color) {
        emit_event7_fast(&p, A830_EV_CCU_CLEAN_COLOR);
        emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_COLOR);
    }
    if (clean_ccu_depth) {
        emit_event7_fast(&p, A830_EV_CCU_CLEAN_DEPTH);
        emit_event7_fast(&p, A830_EV_CCU_INVALIDATE_DEPTH);
    }
    if (clean_uche) {
        emit_event7_fast(&p, A830_EV_CACHE_CLEAN);
        b6_on_uche_clean(stream);
    }
    emit_pkt7_0_fast(&p, A830_CP_WAIT_MEM_WRITES);
    emit_pkt7_0_fast(&p, A830_CP_WAIT_FOR_IDLE);
    blk.p = p;
    a830_pm4_end_block(stream, &blk);
    return A830_OK;
}


static bool a830_tiled_is_r8g8_2comp(const a830_format_info_t *finfo) {
    if (!finfo || finfo->bpp != 2u) return false;
    return finfo->fmt == A830_FMT6_8_8_UNORM ||
           finfo->fmt == A830_FMT6_8_8_SNORM ||
           finfo->fmt == A830_FMT6_8_8_UINT ||
           finfo->fmt == A830_FMT6_8_8_SINT;
}

static uint32_t a830_tiled_pitchalign_rel(const a830_surface_desc_t *surf,
                                          const a830_format_info_t *finfo) {
    const uint32_t samples = surf->sample_count ? surf->sample_count : 1u;
    const uint32_t cpp = finfo->bpp * samples;
    if (cpp == 0u) return 0u;
    if ((a830_tiled_is_r8g8_2comp(finfo) && samples == 1u) || cpp == 1u) return 1u;
    if (cpp == 2u) return 2u;
    uint32_t shift = 0u;
    uint32_t tmp = cpp;
    while ((tmp & 1u) == 0u) { ++shift; tmp >>= 1u; }
    return shift;
}

static uint64_t a830_tiled_depth_per_layer_bytes(const a830_surface_desc_t *surf,
                                                  const a830_format_info_t *finfo) {
    const uint32_t samples = surf->sample_count ? surf->sample_count : 1u;
    const uint32_t cpp = finfo->bpp * samples;
    if (cpp == 0u) return 0ULL;
    const uint32_t pitchalign_rel = a830_tiled_pitchalign_rel(surf, finfo);
    const uint32_t height_align =
        (cpp == 1u || (a830_tiled_is_r8g8_2comp(finfo) && samples == 1u)) ? 32u : 16u;
    const uint64_t pitch_align = 1ULL << (pitchalign_rel + 6u);
    const uint32_t mips = surf->mip_levels ? surf->mip_levels : 1u;
    uint64_t sum = 0ULL;
    for (uint32_t m = 0u; m < mips; ++m) {
        const uint32_t lw = (m < 32u && (surf->width >> m)) ? (surf->width >> m) : 1u;
        const uint32_t lh = (m < 32u && (surf->height >> m)) ? (surf->height >> m) : 1u;
        const uint64_t raw_pitch = (uint64_t)lw * (uint64_t)cpp;
        const uint64_t pitch = (raw_pitch + pitch_align - 1ULL) & ~(pitch_align - 1ULL);
        const uint32_t h_aligned = ((lh + height_align - 1u) / height_align) * height_align;
        const uint64_t lvl = (pitch * (uint64_t)h_aligned + 4095ULL) & ~4095ULL;
        sum += lvl;
    }
    return (sum + 4095ULL) & ~4095ULL;
}

a830_status_t a830_pm4_pack_tex_desc_a830(const a830_surface_desc_t *surf,
                                           uint32_t out_dw[A830_TEX_DESC_DWORDS]) {
    if (!surf || !out_dw) {
        return A830_ERR_INVALID_ARG;
    }
    a830_format_info_t finfo;
    a830_status_t st = a830_pm4i_validate_surface(surf, &finfo);
    if (st != A830_OK) {
        return st;
    }
    uint64_t pixel_va = surface_pixel_iova(surf);
    uint64_t flag_va = surface_flag_iova(surf);
    if (((pixel_va | flag_va) & 0x3FULL) != 0u) {
        return A830_ERR_INVALID_ARG;
    }

    uint32_t depth = (surf->depth > 1u)
                         ? surf->depth
                         : ((surf->array_layers > 0u) ? surf->array_layers : 1u);
    enum a830_a6xx_tex_type tex_type = (surf->depth > 1u) ? A830_TEX_3D : A830_TEX_2D;
    enum a830_a6xx_tile_mode tile = surf->tiled ? A830_TILE6_3 : A830_TILE6_LINEAR;
    uint32_t miplvls_minus_1 = (surf->mip_levels > 1u) ? (surf->mip_levels - 1u) : 0u;
    uint32_t tex_line_bits = surf->stride_bytes * 8u;
    uint64_t layer_bytes = 0ULL;
    if (surf->mip_levels > 1u) {
        layer_bytes = a830_tiled_depth_per_layer_bytes(surf, &finfo);
    }
    if (layer_bytes == 0ULL) {
        layer_bytes = (uint64_t)surf->stride_bytes * (uint64_t)surf->height;
        if (tile == A830_TILE6_3) layer_bytes = (layer_bytes + 4095ULL) & ~4095ULL;
    }
    /* Mesa 26.3.3 fd6_layout.c:164-173 & freedreno_layout.h: TILE_ALL = 1 for all tiled levels
     * (including single-mip tiled textures — compute_tiled63_layout never falls back to linear). */
    const bool tile_all = (tile != A830_TILE6_LINEAR);
    /* Mesa fd6_view.cc:426: MIN_LINE_OFFSET = pitchalign_rel + 6 - 6 = pitchalign_rel for ALL tiled
     * levels (single-mip tiled included). Linear surfaces have pitchalign_rel = 0. */
    const uint32_t min_line_offset = (surf->tiled != 0u)
                                         ? a830_tiled_pitchalign_rel(surf, &finfo)
                                         : 0u;

    /* Mesa fdl/fd6_format_table.c:209-210 & fd6_format_table.c:393-405 fd6_texture_format/swap:
     * TPL1 texture sampling uses FMT6_10_10_10_2_UNORM (0x36), not RB-only _DEST (0x37);
     * tiled non-mutable sampling forces swap = WZYX(0). */
    const enum a830_a6xx_format tex_fmt =
        (finfo.fmt == A830_FMT6_10_10_10_2_UNORM_DEST) ? A830_FMT6_10_10_10_2_UNORM : finfo.fmt;
    const enum a830_a3xx_color_swap tex_swap =
        (tile != A830_TILE6_LINEAR) ? A830_SWAP_WZYX : finfo.swap;

    /* Mesa fdl6_format_swiz / fdl8_swiz (fd6_view.cc:31-125,144-152): non-alpha single-channel
     * (R*) and 2-channel (RG*) formats force A = ONE; A8_UNORM leaves default XYZW swiz. */
    enum a830_gen8_tex_swiz swiz_w = A830_GEN8_SWIZ_W;
    switch (tex_fmt) {
    case A830_FMT6_8_UNORM: case A830_FMT6_8_SNORM: case A830_FMT6_8_UINT: case A830_FMT6_8_SINT:
    case A830_FMT6_16_UNORM: case A830_FMT6_16_SNORM: case A830_FMT6_16_FLOAT:
    case A830_FMT6_16_UINT: case A830_FMT6_16_SINT:
    case A830_FMT6_32_FLOAT: case A830_FMT6_32_UINT: case A830_FMT6_32_SINT:
    case A830_FMT6_8_8_UNORM: case A830_FMT6_8_8_SNORM: case A830_FMT6_8_8_UINT: case A830_FMT6_8_8_SINT:
    case A830_FMT6_16_16_UNORM: case A830_FMT6_16_16_SNORM: case A830_FMT6_16_16_FLOAT:
    case A830_FMT6_16_16_UINT: case A830_FMT6_16_16_SINT:
    case A830_FMT6_32_32_FLOAT: case A830_FMT6_32_32_UINT: case A830_FMT6_32_32_SINT:
        swiz_w = A830_GEN8_SWIZ_ONE;
        break;
    default:
        break;
    }

    enum a830_a3xx_msaa_samples msaa = A830_MSAA_ONE;
    if (surf->sample_count == 2u) msaa = A830_MSAA_TWO;
    else if (surf->sample_count == 4u) msaa = A830_MSAA_FOUR;
    else if (surf->sample_count == 8u) msaa = A830_MSAA_EIGHT;
    else if (surf->sample_count > 1u) return A830_ERR_UNSUPPORTED;

    uint64_t ubwc_pixel_bytes = 0ULL;
    if (surf->ubwc) {
        /* UBWC pyramid/layer pixel size: level 0 padded by H-align, 4K aligned (pyramid if mips > 1). */
        if (surf->mip_levels > 1u) {
            ubwc_pixel_bytes = a830_tiled_depth_per_layer_bytes(surf, &finfo);
        }
        if (ubwc_pixel_bytes == 0ULL) {
            const uint32_t samples = surf->sample_count ? surf->sample_count : 1u;
            const uint64_t cpp = (uint64_t)finfo.bpp * samples;
            const uint32_t h_align = (cpp == 1u || (a830_tiled_is_r8g8_2comp(&finfo) && samples == 1u)) ? 32u : 16u;
            const uint64_t h_al = ((uint64_t)surf->height + h_align - 1ULL) & ~((uint64_t)h_align - 1ULL);
            ubwc_pixel_bytes = ((uint64_t)surf->stride_bytes * h_al + 4095ULL) & ~4095ULL;
        }
        if (ubwc_pixel_bytes > 0xFFFFFFFFULL) return A830_ERR_INVALID_ARG;
    }
    const uint64_t arr_bytes = surf->ubwc ? ubwc_pixel_bytes
                                          : ((depth > 1u || miplvls_minus_1 > 0u) ? layer_bytes : 0ULL);
    const uint32_t layer_bytes32 = (arr_bytes > 0xFFFFFFFFULL) ? UINT32_MAX : (uint32_t)arr_bytes;

    memset(out_dw, 0, sizeof(uint32_t) * A830_TEX_DESC_DWORDS);
    out_dw[0] = a830_gen8_tex_memobj_0(pixel_va);
    out_dw[1] = a830_gen8_tex_memobj_1(pixel_va, tex_type, depth);
    out_dw[2] = a830_gen8_tex_memobj_2(surf->width, surf->height, msaa);
    out_dw[3] = a830_gen8_tex_memobj_3(tex_fmt, tex_swap,
                                       A830_GEN8_SWIZ_X, A830_GEN8_SWIZ_Y,
                                       A830_GEN8_SWIZ_Z, swiz_w);
    out_dw[4] = a830_gen8_tex_memobj_4(tile, surf->ubwc ? 1u : 0u, 0u, tile_all ? 1u : 0u,
                                       finfo.is_srgb ? 1u : 0u, flag_va);
    out_dw[5] = surf->ubwc ? a830_gen8_tex_memobj_5(flag_va, surf->ubwc_flag_pitch, 0u, 0u) : 0u;
    out_dw[6] = a830_gen8_tex_memobj_6(tex_line_bits, min_line_offset, miplvls_minus_1);
    out_dw[7] = a830_gen8_tex_memobj_7(layer_bytes32, 0u, (tex_type == A830_TEX_3D) ? 4096u : 0u);
    if (surf->ubwc) {
        const uint32_t samples = surf->sample_count ? surf->sample_count : 1u;
        const uint32_t cpp = finfo.bpp * samples;
        const uint32_t bw = (cpp == 16u) ? 4u : (cpp == 8u ? 8u : 16u);
        const uint32_t bh = (cpp == 16u) ? 4u : ((cpp == 8u || cpp == 4u) ? 4u : 4u);
        const uint32_t blocks_w = (surf->width + bw - 1u) / bw;
        const uint32_t blocks_h = (surf->height + bh - 1u) / bh;
        uint32_t logw = 0u, logh = 0u;
        while ((1u << logw) < blocks_w && logw < 15u) ++logw;
        while ((1u << logh) < blocks_h && logh < 15u) ++logh;
        out_dw[8] = a830_gen8_tex_memobj_8(surf->ubwc_flag_array_pitch, logw, logh);
    }
    return A830_OK;
}

a830_status_t a830_pm4_pack_samp_desc_a830(const a830_sampler_desc_t *samp,
                                            uint32_t out_dw[A830_SAMP_DESC_DWORDS]) {
    if (!samp || !out_dw) {
        return A830_ERR_INVALID_ARG;
    }

    bool ok = false;
    enum a830_a6xx_tex_filter mag = map_tex_filter(samp->mag_filter, &ok);
    if (!ok) return A830_ERR_INVALID_ARG;
    enum a830_a6xx_tex_filter min = map_tex_filter(samp->min_filter, &ok);
    if (!ok) return A830_ERR_INVALID_ARG;

    bool needs_border = false;
    enum a830_a6xx_tex_clamp ws = map_tex_clamp(samp->s_addr, &needs_border, &ok);
    if (!ok) return A830_ERR_INVALID_ARG;
    enum a830_a6xx_tex_clamp wt = map_tex_clamp(samp->t_addr, &needs_border, &ok);
    if (!ok) return A830_ERR_INVALID_ARG;
    enum a830_a6xx_tex_clamp wr = map_tex_clamp(samp->r_addr, &needs_border, &ok);
    if (!ok) return A830_ERR_INVALID_ARG;

    if (samp->mip_filter > A830_MIP_FILTER_LINEAR) {
        return A830_ERR_INVALID_ARG;
    }
    enum a830_adreno_compare_func cmp = map_compare_func(samp->compare_func, &ok);
    if (!ok) return A830_ERR_INVALID_ARG;

    enum a830_a6xx_tex_aniso aniso = A830_TEX_ANISO_1;
    if (samp->max_anisotropy >= 16u) aniso = A830_TEX_ANISO_16;
    else if (samp->max_anisotropy >= 8u) aniso = A830_TEX_ANISO_8;
    else if (samp->max_anisotropy >= 4u) aniso = A830_TEX_ANISO_4;
    else if (samp->max_anisotropy >= 2u) aniso = A830_TEX_ANISO_2;

    if (aniso != A830_TEX_ANISO_1) {
        if (mag == A830_TEX_LINEAR) mag = A830_TEX_ANISO;
        if (min == A830_TEX_LINEAR) min = A830_TEX_ANISO;
    }

    uint32_t mip_linear = (samp->mip_filter == A830_MIP_FILTER_LINEAR) ? 1u : 0u;
    uint32_t mip_dis = (samp->mip_filter == A830_MIP_FILTER_NONE) ? 1u : 0u;
    uint32_t chroma_linear = (samp->mag_filter == A830_FILTER_LINEAR &&
                              samp->min_filter == A830_FILTER_LINEAR) ? 1u : 0u;
    /* Stage C C.2: prefer the explicit constexpr unnorm_coords field; fall back
     * to the legacy normalized_coords polarity for pre-C.2 API samplers. */
    uint32_t unnorm = (samp->unnorm_coords != 0u) ? 1u
                    : ((samp->normalized_coords == 0u) ? 1u : 0u);

    const float max_lod_cap = 4095.0f / 256.0f;
    float min_lod = samp->lod_min_clamp;
    float max_lod = samp->lod_max_clamp;
    if (unnorm) {
        min_lod = 0.0f;
        max_lod = 0.0f;
    } else if (mip_dis) {
        if (min_lod < 0.0f) min_lod = 0.0f;
        if (min_lod > 0.25f) min_lod = 0.25f;
        if (max_lod < 0.0f) max_lod = 0.0f;
        if (max_lod > 0.25f) max_lod = 0.25f;
    } else {
        if (min_lod < 0.0f) min_lod = 0.0f;
        if (min_lod > max_lod_cap) min_lod = max_lod_cap;
        if (max_lod < 0.0f) max_lod = 0.0f;
        if (max_lod > max_lod_cap) max_lod = max_lod_cap;
    }

    /* Stage C C.2 (AGX-RULING ruling point 1): lod_bias clamped to the 13-bit
     * signed 5.8 range [-16.0, 4095/256]; reduction_mode and the fast-border
     * color come from the descriptor instead of being hardcoded. */
    float lod_bias = samp->lod_bias;
    const float lod_bias_cap = 4095.0f / 256.0f;
    if (lod_bias < -16.0f) lod_bias = -16.0f;
    if (lod_bias > lod_bias_cap) lod_bias = lod_bias_cap;

    uint32_t red = samp->reduction_mode; /* 0=avg, 1=min, 2=max (decode rejects 3) */
    if (red > 2u) red = 0u;

    uint32_t fbc_en = 0u;
    uint32_t fbc_color = 0u;
    if (needs_border) {
        fbc_en = 1u;
        switch (samp->border_color) {
        case 1u:  fbc_color = A830_BORDER_COLOR_0_0_0_1; break; /* (0,0,0,1) */
        case 2u:  fbc_color = A830_BORDER_COLOR_1_1_1_1; break; /* (1,1,1,1) */
        default:  fbc_color = A830_BORDER_COLOR_0_0_0_0; break; /* (0,0,0,0) */
        }
    }

    out_dw[0] = a830_gen8_tex_samp_0(mip_linear, mip_dis, mag, min, ws, wt, wr, lod_bias, aniso);
    out_dw[1] = a830_gen8_tex_samp_1(max_lod, min_lod, (enum a830_a6xx_reduction_mode)red,
                                     cmp, chroma_linear, 0u, unnorm);
    out_dw[2] = a830_gen8_tex_samp_2(fbc_en, (enum a830_a6xx_fast_border_color)fbc_color, 0u);
    out_dw[3] = a830_gen8_tex_samp_3();
    return A830_OK;
}

A830_PM4_INTERNAL a830_status_t a830_pm4i_emit_stage_tex_samp(a830_pm4_stream_t *stream,
                                         uint32_t stage,
                                         const a830_bound_texture_t *textures,
                                         uint32_t tex_mask,
                                         const a830_sampler_desc_t *samplers,
                                         uint32_t samp_mask,
                                         uint64_t descriptor_bo_iova,
                                         void *descriptor_bo_cpu,
                                         uint32_t descriptor_bo_size,
                                         uint32_t *out_ntex,
                                         uint32_t *out_nsamp,
                                         uint32_t *out_used_bytes) {
    uint32_t ntex = 0u;
    uint32_t nsamp = 0u;
    for (uint32_t i = 0; i < A830_MAX_STAGE_TEXTURES; i++) {
        if (tex_mask & (1u << i)) ntex = i + 1u;
    }
    for (uint32_t i = 0; i < A830_MAX_STAGE_SAMPLERS; i++) {
        if (samp_mask & (1u << i)) nsamp = i + 1u;
    }
    if (out_ntex) *out_ntex = ntex;
    if (out_nsamp) *out_nsamp = nsamp;
    if (out_used_bytes) *out_used_bytes = 0u;

    if (ntex == 0u && nsamp == 0u) {
        return A830_OK;
    }

    uint32_t tex_dwords[A830_MAX_STAGE_TEXTURES * A830_TEX_DESC_DWORDS];
    uint32_t samp_dwords[A830_MAX_STAGE_SAMPLERS * A830_SAMP_DESC_DWORDS];

    for (uint32_t i = 0; i < ntex; i++) {
        uint32_t *slot = &tex_dwords[i * A830_TEX_DESC_DWORDS];
        if (tex_mask & (1u << i)) {
            a830_status_t st = a830_pm4_pack_tex_desc_a830(&textures[i].surface, slot);
            if (st != A830_OK) return st;
        } else {
            memset(slot, 0, A830_TEX_DESC_DWORDS * sizeof(uint32_t));
        }
    }

    a830_sampler_desc_t def_samp;
    memset(&def_samp, 0, sizeof(def_samp));
    def_samp.normalized_coords = 1u;
    def_samp.compare_func = A830_COMPARE_ALWAYS;

    for (uint32_t i = 0; i < nsamp; i++) {
        const a830_sampler_desc_t *src = (samp_mask & (1u << i)) ? &samplers[i] : &def_samp;
        a830_status_t st = a830_pm4_pack_samp_desc_a830(src,
                                                        &samp_dwords[i * A830_SAMP_DESC_DWORDS]);
        if (st != A830_OK) return st;
    }

    uint32_t tex_bytes = ntex * A830_TEX_DESC_DWORDS * 4u;
    uint32_t samp_bytes = nsamp * A830_SAMP_DESC_DWORDS * 4u;
    uint32_t total_bytes = tex_bytes + samp_bytes;

    uint32_t reg_samp_base = (stage == A830_STAGE_COMPUTE)
                                 ? A830_REG_A6XX_SP_CS_SAMPLER_BASE
                                 : A830_REG_A6XX_SP_PS_SAMPLER_BASE;
    uint32_t reg_tex_base  = (stage == A830_STAGE_COMPUTE)
                                 ? A830_REG_A6XX_SP_CS_TEXMEMOBJ_BASE
                                 : A830_REG_A6XX_SP_PS_TEXMEMOBJ_BASE;
    uint32_t reg_tsize     = (stage == A830_STAGE_COMPUTE)
                                 ? A830_REG_A6XX_SP_CS_TSIZE
                                 : A830_REG_A6XX_SP_PS_TSIZE;
    enum a830_a6xx_state_block sb = stage_tex_block(stage);
    uint32_t op = stage_load_opcode(stage);

    if (descriptor_bo_iova != 0u && descriptor_bo_cpu != NULL) {
        if ((descriptor_bo_iova & 0x3FULL) != 0u || descriptor_bo_size < total_bytes) {
            return A830_ERR_CAPACITY;
        }
        uint8_t *cpu = (uint8_t *)descriptor_bo_cpu;
        uint64_t tex_va = ntex ? descriptor_bo_iova : 0u;
        uint64_t samp_va = nsamp ? (descriptor_bo_iova + tex_bytes) : 0u;
        if (tex_bytes > 0u) memcpy(cpu, tex_dwords, tex_bytes);
        if (samp_bytes > 0u) memcpy(cpu + tex_bytes, samp_dwords, samp_bytes);
        if (out_used_bytes) *out_used_bytes = (total_bytes + 63u) & ~63u;

        a830_status_t st = a830_pm4_emit_reg64(stream, reg_samp_base, samp_va);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_reg64(stream, reg_tex_base, tex_va);
        if (st != A830_OK) return st;
        st = a830_pm4_emit_reg(stream, reg_tsize, ntex & 0xFFu);
        if (st != A830_OK) return st;

        if (nsamp > 0u) {
            uint32_t pkt[3] = {
                a830_gen8_load_state6_0(0u, A830_ST6_SHADER, A830_SS6_INDIRECT, sb, nsamp),
                (uint32_t)(samp_va & 0xFFFFFFFFu),
                (uint32_t)(samp_va >> 32)
            };
            st = a830_pm4_emit_pkt7(stream, op, pkt, 3u);
            if (st != A830_OK) return st;
        }
        if (ntex > 0u) {
            uint32_t pkt[3] = {
                a830_gen8_load_state6_0(0u, A830_ST6_CONSTANTS, A830_SS6_INDIRECT, sb, ntex),
                (uint32_t)(tex_va & 0xFFFFFFFFu),
                (uint32_t)(tex_va >> 32)
            };
            st = a830_pm4_emit_pkt7(stream, op, pkt, 3u);
            if (st != A830_OK) return st;
        }
        return A830_OK;
    }

    a830_status_t st = a830_pm4_emit_reg64(stream, reg_samp_base, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg64(stream, reg_tex_base, 0u);
    if (st != A830_OK) return st;
    st = a830_pm4_emit_reg(stream, reg_tsize, ntex & 0xFFu);
    if (st != A830_OK) return st;

    if (nsamp > 0u) {
        uint32_t samp_dw_count = nsamp * A830_SAMP_DESC_DWORDS;
        uint32_t pkt[3u + A830_MAX_STAGE_SAMPLERS * A830_SAMP_DESC_DWORDS];
        pkt[0] = a830_gen8_load_state6_0(0u, A830_ST6_SHADER, A830_SS6_DIRECT, sb, nsamp);
        pkt[1] = 0u;
        pkt[2] = 0u;
        memcpy(&pkt[3], samp_dwords, (size_t)samp_dw_count * sizeof(uint32_t));
        st = a830_pm4_emit_pkt7(stream, op, pkt, 3u + samp_dw_count);
        if (st != A830_OK) return st;
    }
    if (ntex > 0u) {
        uint32_t tex_dw_count = ntex * A830_TEX_DESC_DWORDS;
        uint32_t pkt[3u + A830_MAX_STAGE_TEXTURES * A830_TEX_DESC_DWORDS];
        pkt[0] = a830_gen8_load_state6_0(0u, A830_ST6_CONSTANTS, A830_SS6_DIRECT, sb, ntex);
        pkt[1] = 0u;
        pkt[2] = 0u;
        memcpy(&pkt[3], tex_dwords, (size_t)tex_dw_count * sizeof(uint32_t));
        st = a830_pm4_emit_pkt7(stream, op, pkt, 3u + tex_dw_count);
        if (st != A830_OK) return st;
    }
    return A830_OK;
}

