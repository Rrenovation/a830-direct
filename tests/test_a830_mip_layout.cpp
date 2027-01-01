#include <cassert>
#include <cstdint>
#include <cstdio>

#include "a830_pm4/descriptors_a830.h"
#include "a830_pm4/layout_a830.h"

int main() {
    std::printf("Running A830 linear mipmap fdl_pitch hardware contract tests...\n");

    // Case 1: Exact K90 backboardd 352x1328 BGRA8 3-mip texture with 256B-aligned pitch0=1536.
    // Hardware TPL1 computes pitch(l) = align(u_minify(pitch0, l), 64):
    //   lvl 0: 1536 * 1328 = 0x1f2000
    //   lvl 1:  768 *  664 = 0x07c800  (NOT 704 * 664 = 0x72200!)
    //   lvl 2:  384 *  332 = 0x01f200
    //   total: 0x28da00
    NmA830LinearMipLayout ml{};
    assert(nm_a830_compute_linear_mip_layout_ex(
               352u, 1328u, NM_FMT_BGRA8_UNORM, 3u, 1u, 1536u, &ml) == NM_EMIT_OK);
    assert(ml.level_pitch[0] == 1536u);
    assert(ml.level_pitch[1] == 768u);
    assert(ml.level_pitch[2] == 384u);
    assert(ml.level_offset[0] == 0x000000u);
    assert(ml.level_offset[1] == 0x1f2000u);
    assert(ml.level_offset[2] == 0x26e800u);
    assert(ml.total_bo_bytes == 0x28da00ULL);

    // Case 2: Odd-64B default pitch0 (width0=33, BGRA8 -> pitch0=192):
    //   lvl 0: 192
    //   lvl 1: align(192 >> 1, 64) = align(96, 64) = 128 (NOT align(16*4, 64) = 64!)
    //   lvl 2: align(192 >> 2, 64) = align(48, 64) = 64
    NmA830LinearMipLayout ml2{};
    assert(nm_a830_compute_linear_mip_layout_ex(
               33u, 33u, NM_FMT_BGRA8_UNORM, 3u, 1u, 0u, &ml2) == NM_EMIT_OK);
    assert(ml2.level_pitch[0] == 192u);
    assert(ml2.level_pitch[1] == 128u);
    assert(ml2.level_pitch[2] == 64u);

    // Case 3: Packed descriptor DW7 array_pitch matches total mip chain for 352x1328x3.
    NmA830TextureDescParams tp{};
    tp.gpu_va = 0x139b2b000ULL;
    tp.width = 352u;
    tp.height = 1328u;
    tp.depth_or_layers = 1u;
    tp.stride_bytes = 1536u;
    tp.mip_levels = 3u;
    tp.sample_count = 1u;
    tp.pixel_format = NM_FMT_BGRA8_UNORM;
    tp.layout = NM_LAYOUT_LINEAR;
    tp.tex_type = NM_A740_TEX_2D;
    uint32_t dw[16]{};
    assert(nm_a830_pack_texture_descriptor(&tp, dw) == NM_EMIT_OK);
    assert((dw[7] & 0x7FFFFFu) == (0x28da00u >> 12));

    // Case 4: Offscreen TILE6_3 layout + descriptor packing for App Library blur formats (BGRA8 & RGBA16F)
    NmA830Tiled63Layout t63_bgra{};
    assert(nm_a830_compute_tiled63_layout(603u, 1311u, NM_FMT_BGRA8_UNORM, 1u, 1u, &t63_bgra) == NM_EMIT_OK);
    assert((t63_bgra.pixel_pitch % t63_bgra.pitch_align_bytes) == 0u);
    assert((t63_bgra.layer_size & 4095u) == 0u);
    NmA830TextureDescParams tp63{};
    tp63.gpu_va = 0x140000000ULL;
    tp63.width = 603u;
    tp63.height = 1311u;
    tp63.depth_or_layers = 1u;
    tp63.stride_bytes = t63_bgra.pixel_pitch;
    tp63.array_pitch_bytes = t63_bgra.layer_size;
    tp63.mip_levels = 1u;
    tp63.sample_count = 1u;
    tp63.pixel_format = NM_FMT_BGRA8_UNORM;
    tp63.layout = NM_LAYOUT_TILED_6_3;
    tp63.tex_type = NM_A740_TEX_2D;
    uint32_t dw63[16]{};
    assert(nm_a830_pack_texture_descriptor(&tp63, dw63) == NM_EMIT_OK);
    assert((dw63[4] & 0x3u) == 3u);        // TILE6_3
    assert(((dw63[4] >> 4) & 0x1u) == 1u); // TILE_ALL=1
    assert(((dw63[3] >> 8) & 0x3u) == 0u); // WZYX swap on TILE6_3

    NmA830Tiled63Layout t63_f16{};
    assert(nm_a830_compute_tiled63_layout(603u, 1311u, NM_FMT_RGBA16_FLOAT, 1u, 1u, &t63_f16) == NM_EMIT_OK);
    assert((t63_f16.pixel_pitch % t63_f16.pitch_align_bytes) == 0u);
    assert((t63_f16.layer_size & 4095u) == 0u);

    // Case 5: Mesa fd6_layout.c:280-288 last linear mip nby aligned up to 4 rows (odd last level heights).
    //   13x5 BGRA8 3 levels:
    //     lvl 0: h=5,  nby=5 (NOT last level -> exact), pitch=64 -> size=320,  off=0
    //     lvl 1: h=2,  nby=2 (NOT last level -> exact), pitch=64 -> size=128,  off=320
    //     lvl 2: h=1,  nby=(1+3)&~3=4 (last level -> 4-row align), pitch=64 -> size=256, off=448
    NmA830LinearMipLayout ml5{};
    assert(nm_a830_compute_linear_mip_layout_ex(
               13u, 5u, NM_FMT_BGRA8_UNORM, 3u, 1u, 0u, &ml5) == NM_EMIT_OK);
    assert(ml5.level_pitch[0] == 64u && ml5.level_pitch[1] == 64u && ml5.level_pitch[2] == 64u);
    assert(ml5.level_size[0] == 64u * 5u);
    assert(ml5.level_offset[0] == 0u);
    assert(ml5.level_size[1] == 64u * 2u);
    assert(ml5.level_offset[1] == 64u * 5u);
    assert(ml5.level_size[2] == 64u * 4u);
    assert(ml5.level_offset[2] == 64u * 7u);
    assert(ml5.total_bo_bytes == 64u * 11u);

    //   13x5 single level (lvl 0 is also last level -> nby aligned to 4): h=5 -> nby=8
    NmA830LinearMipLayout ml5s{};
    assert(nm_a830_compute_linear_mip_layout_ex(
               13u, 5u, NM_FMT_BGRA8_UNORM, 1u, 1u, 0u, &ml5s) == NM_EMIT_OK);
    assert(ml5s.level_offset[0] == 0u && ml5s.level_pitch[0] == 64u);
    assert(ml5s.level_size[0] == 64u * 8u && ml5s.total_bo_bytes == 64u * 8u);

    //   Full mip chain 603x1311 BGRA8 (11 levels):
    //     verify pitch(lvl) formula unchanged for every level and exact nby for levels 0..9, 4-row align at level 10.
    NmA830LinearMipLayout mlFull{};
    assert(nm_a830_compute_linear_mip_layout_ex(
               603u, 1311u, NM_FMT_BGRA8_UNORM, 11u, 1u, 0u, &mlFull) == NM_EMIT_OK);
    uint64_t expectedOff = 0ULL;
    uint32_t expW = 603u, expH = 1311u;
    for (uint32_t l = 0u; l < 11u; ++l) {
        uint32_t expPitch = (l < 64u) ? (2432u >> l) : 0u;
        if (expPitch == 0u) expPitch = 1u;
        expPitch = (expPitch + 63u) & ~63u;
        assert(mlFull.level_pitch[l] == expPitch);
        uint32_t expNby = expH;
        if (l == 10u) expNby = (expNby + 3u) & ~3u; // 1311>>10 = 1 -> 4
        else assert((mlFull.level_size[l] / expPitch) == expNby); // earlier levels exact nby
        assert(mlFull.level_offset[l] == expectedOff);
        assert(mlFull.level_size[l] == static_cast<uint64_t>(expPitch) * expNby);
        expectedOff += static_cast<uint64_t>(expPitch) * expNby;
        if (expW > 1u) expW >>= 1u;
        expH = expH ? (expH >> 1u) : 1u;
    }
    assert(mlFull.total_bo_bytes == expectedOff);

    std::printf("  [PASS] test_a830_mip_layout (352x1328x3 total=0x%llx, 33x33x3 p1=%u, TILE6_3 bgra=%uB f16=%uB)\n",
                static_cast<unsigned long long>(ml.total_bo_bytes), ml2.level_pitch[1],
                t63_bgra.layer_size, t63_f16.layer_size);
    return 0;
}
