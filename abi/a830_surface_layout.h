/* SPDX-License-Identifier: MIT */
/*
 * a830_surface_layout.h -- Single source of truth for SM8750 / Adreno 830v2
 * surface layout geometry, hardware tile mode, and cross-process modifiers.
 *
 * Shared verbatim across:
 *   - XNU kernel (`A830DirectService.cpp`, `a830_scanout_ubwc5.hpp`, `pm4_a830.hpp`)
 *   - Userspace Metal/PM4 (`descriptors_a830.cpp`, `A830DirectMetal.mm`)
 *   - Host C11 / C++17 (`-fno-exceptions -fno-rtti`) / C++20 regression suites
 *
 * Adreno 830 hardware layout model (aligned with Mesa Turnip `fdl_layout`):
 *   - Only TWO orthogonal layout attributes exist in hardware registers:
 *       1. `tile_mode`: `A830_TILE_LINEAR` (0) or `A830_TILE_6_3` (3)
 *       2. `ubwc`:      `false` (uncompressed) or `true` (SM8750 UBWC 5.0)
 *   - Memoryless attachments simply have no DRAM allocation (`bo.iova == 0`).
 *
 * SM8750 UBWC 5.0 contract (HBB=16, MAL=32B):
 *   - Flag metadata plane at `ubwc_offset = 0` (size 4 KiB aligned):
 *       * cpp=4  (BGRA8 / RGBA8 / RGB10A2 / BGR10A2): 16x4 block, 256B pitch align
 *       * cpp=8  (RGBA16F / RGBA16):                   8x4 block, 512B pitch align
 *       * cpp=16 (RGBA32F / RGBA32):                   4x4 block, 1024B pitch align
 *       * ubwc_pitch      = align_up(ceil(width / block_width), 64)
 *       * ubwc_h          = align_up(ceil(height / block_height), 16)
 *       * ubwc_layer_size = align_up(ubwc_pitch * ubwc_h, 4096)
 *   - Macrotiled TILE6_3 pixel plane immediately follows at `pixel_offset = ubwc_layer_size`:
 *       * pitch          = align_up(width * cpp, 64 * cpp)
 *       * height_aligned = align_up(height, 16)
 *       * layer_size     = align_up(pitch * height_aligned, 4096)
 */
#ifndef A830_SURFACE_LAYOUT_H
#define A830_SURFACE_LAYOUT_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define A830_SURFACE_MAX_DIM            16384u
#define A830_UBWC5_FLAG_PITCH_ALIGN     64u
#define A830_UBWC5_FLAG_HEIGHT_ALIGN    16u
#define A830_UBWC5_PIXEL_HEIGHT_ALIGN   16u
#define A830_SURFACE_PLANE_ALIGN        4096u
#define A830_SURFACE_MAX_PITCH          0x3FFFC0u
#define A830_UBWC5_MAX_FLAG_PITCH_FIELD 0xFFu
#define A830_UBWC5_MAX_FLAG_ARR_FIELD   0x3FFFFu

/* Canonical Adreno 830v2 hardware tile mode (matches A8XX RB/TPL1/A2D encoding). */
enum a830_tile_mode {
    A830_TILE_LINEAR = 0u,
    A830_TILE_6_3    = 3u,
};

/* Authoritative cross-process IOSurface format modifier.
 * Low 16 bits encode the active layout; high bits carry kernel capability flags. */
enum a830_format_modifier {
    A830_MOD_LINEAR    = 0u,          /* Uncompressed linear pixel layout */
    A830_MOD_UBWC5     = 1u,          /* SM8750 UBWC 5.0 compressed (active GPU/DPU layout) */
    A830_MOD_MASK      = 0xFFFFu,     /* Mask for active layout kind */
    A830_MOD_CAP_UBWC5 = (1u << 16),  /* Kernel MiniIOSurface objectively eligible for UBWC 5.0 */
};

static inline uint32_t a830_mod_kind(uint32_t modifier) {
    return modifier & A830_MOD_MASK;
}

static inline bool a830_mod_is_ubwc5(uint32_t modifier) {
    return (modifier & A830_MOD_MASK) == A830_MOD_UBWC5;
}

static inline bool a830_mod_cap_ubwc5(uint32_t modifier) {
    return (modifier & A830_MOD_CAP_UBWC5) != 0u;
}

/* Unified surface layout descriptor shared across Kernel, DPU, TPL1, RB, A2D & Metal. */
struct a830_surface_layout {
    uint32_t width;
    uint32_t height;
    uint32_t cpp;
    uint32_t tile_mode;       /* enum a830_tile_mode: A830_TILE_LINEAR(0) or A830_TILE_6_3(3) */
    bool     ubwc;            /* true = SM8750 UBWC 5.0 flag plane + TILE6_3 pixels */
    bool     valid;
    uint16_t _pad0;
    uint32_t pitch;           /* Pixel plane row stride in bytes */
    uint32_t height_aligned;  /* Pixel plane aligned height in rows */
    uint32_t layer_size;      /* Pixel plane size per slice in bytes */
    uint32_t pixel_offset;    /* Offset from BO base to pixel plane (0 if !ubwc, ubwc_layer_size if ubwc) */
    uint32_t ubwc_offset;     /* Flag metadata plane offset from BO base (always 0 when ubwc) */
    uint32_t ubwc_pitch;      /* Flag metadata plane row pitch in bytes (64B aligned; 0 if !ubwc) */
    uint32_t ubwc_layer_size; /* Flag metadata plane size per slice in bytes (4 KiB aligned; 0 if !ubwc) */
    uint32_t block_width;     /* UBWC5 block width (16/8/4) or 1 for uncompressed */
    uint32_t block_height;    /* UBWC5 block height (4) or 1 for uncompressed */
    uint32_t pitch_align_rel; /* ctz(cpp): 2->256B, 3->512B, 4->1024B */
    uint32_t blocks_w;        /* ceil(width / block_width) */
    uint32_t blocks_h;        /* ceil(height / block_height) */
    uint64_t total_size;      /* Total BO bytes required */
};

static inline uint32_t a830_layout_align_up_u32(uint32_t v, uint32_t align) {
    return (v + align - 1u) & ~(align - 1u);
}

static inline uint64_t a830_layout_align_up_u64(uint64_t v, uint64_t align) {
    return (v + align - 1ULL) & ~(align - 1ULL);
}

static inline uint32_t a830_layout_ceil_div_u32(uint32_t a, uint32_t b) {
    return (a + b - 1u) / b;
}

static inline void a830_surface_layout_clear(struct a830_surface_layout *out) {
    if (!out) return;
    out->width           = 0u;
    out->height          = 0u;
    out->cpp             = 0u;
    out->tile_mode       = A830_TILE_LINEAR;
    out->ubwc            = false;
    out->valid           = false;
    out->_pad0           = 0u;
    out->pitch           = 0u;
    out->height_aligned  = 0u;
    out->layer_size      = 0u;
    out->pixel_offset    = 0u;
    out->ubwc_offset     = 0u;
    out->ubwc_pitch      = 0u;
    out->ubwc_layer_size = 0u;
    out->block_width     = 1u;
    out->block_height    = 1u;
    out->pitch_align_rel = 0u;
    out->blocks_w        = 0u;
    out->blocks_h        = 0u;
    out->total_size      = 0ULL;
}

static inline bool a830_compute_linear_layout(uint32_t width,
                                              uint32_t height,
                                              uint32_t cpp,
                                              uint32_t pitch_bytes,
                                              struct a830_surface_layout *out) {
    if (!out) return false;
    a830_surface_layout_clear(out);
    if (width == 0u || height == 0u ||
        width > A830_SURFACE_MAX_DIM || height > A830_SURFACE_MAX_DIM) {
        return false;
    }
    const uint32_t min_pitch = (cpp > 0u)
        ? a830_layout_align_up_u32(width * cpp, 64u)
        : 64u;
    const uint32_t pitch = (pitch_bytes != 0u) ? pitch_bytes : min_pitch;
    const uint64_t layer_64 = (uint64_t)pitch * (uint64_t)height;
    if (layer_64 > UINT32_MAX) {
        return false;
    }
    out->width           = width;
    out->height          = height;
    out->cpp             = cpp;
    out->tile_mode       = A830_TILE_LINEAR;
    out->ubwc            = false;
    out->valid           = true;
    out->pitch           = pitch;
    out->height_aligned  = height;
    out->layer_size      = (uint32_t)layer_64;
    out->pixel_offset    = 0u;
    out->ubwc_offset     = 0u;
    out->ubwc_pitch      = 0u;
    out->ubwc_layer_size = 0u;
    out->block_width     = 1u;
    out->block_height    = 1u;
    out->blocks_w        = width;
    out->blocks_h        = height;
    out->total_size      = layer_64;
    return true;
}

static inline bool a830_compute_ubwc5_layout(uint32_t width,
                                             uint32_t height,
                                             uint32_t cpp,
                                             struct a830_surface_layout *out) {
    if (!out) return false;
    a830_surface_layout_clear(out);
    if (width == 0u || height == 0u ||
        width > A830_SURFACE_MAX_DIM || height > A830_SURFACE_MAX_DIM) {
        return false;
    }

    uint32_t bw = 0u;
    uint32_t bh = 4u;
    uint32_t pitch_rel = 0u;
    if (cpp == 4u) {
        bw = 16u;
        pitch_rel = 2u;
    } else if (cpp == 8u) {
        bw = 8u;
        pitch_rel = 3u;
    } else if (cpp == 16u) {
        bw = 4u;
        pitch_rel = 4u;
    } else {
        return false;
    }

    const uint32_t pitch_align = 1u << (pitch_rel + 6u);
    const uint64_t pixel_pitch_64 =
        a830_layout_align_up_u64((uint64_t)width * (uint64_t)cpp, (uint64_t)pitch_align);
    if (pixel_pitch_64 > (uint64_t)A830_SURFACE_MAX_PITCH) {
        return false;
    }
    const uint32_t pitch = (uint32_t)pixel_pitch_64;
    const uint32_t h_aligned =
        a830_layout_align_up_u32(height, A830_UBWC5_PIXEL_HEIGHT_ALIGN);
    const uint64_t layer_64 = a830_layout_align_up_u64(
        (uint64_t)pitch * (uint64_t)h_aligned,
        (uint64_t)A830_SURFACE_PLANE_ALIGN);
    if (layer_64 > UINT32_MAX) {
        return false;
    }

    const uint32_t blocks_w = a830_layout_ceil_div_u32(width, bw);
    const uint32_t blocks_h = a830_layout_ceil_div_u32(height, bh);
    const uint32_t flag_pitch =
        a830_layout_align_up_u32(blocks_w, A830_UBWC5_FLAG_PITCH_ALIGN);
    const uint32_t flag_h_aligned =
        a830_layout_align_up_u32(blocks_h, A830_UBWC5_FLAG_HEIGHT_ALIGN);
    if ((flag_pitch >> 6u) > A830_UBWC5_MAX_FLAG_PITCH_FIELD) {
        return false;
    }
    const uint64_t flag_layer_64 = a830_layout_align_up_u64(
        (uint64_t)flag_pitch * (uint64_t)flag_h_aligned,
        (uint64_t)A830_SURFACE_PLANE_ALIGN);
    if (flag_layer_64 > UINT32_MAX ||
        ((flag_layer_64 >> 7u) > (uint64_t)A830_UBWC5_MAX_FLAG_ARR_FIELD)) {
        return false;
    }

    out->width           = width;
    out->height          = height;
    out->cpp             = cpp;
    out->tile_mode       = A830_TILE_6_3;
    out->ubwc            = true;
    out->valid           = true;
    out->pitch           = pitch;
    out->height_aligned  = h_aligned;
    out->layer_size      = (uint32_t)layer_64;
    out->pixel_offset    = (uint32_t)flag_layer_64;
    out->ubwc_offset     = 0u;
    out->ubwc_pitch      = flag_pitch;
    out->ubwc_layer_size = (uint32_t)flag_layer_64;
    out->block_width     = bw;
    out->block_height    = bh;
    out->pitch_align_rel = pitch_rel;
    out->blocks_w        = blocks_w;
    out->blocks_h        = blocks_h;
    out->total_size      = flag_layer_64 + layer_64;
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* A830_SURFACE_LAYOUT_H */
