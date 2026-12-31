/* SPDX-License-Identifier: MIT */
/* Pure C11 compilation & sanity check for abi/a830_ring_abi.h */
#include "a830_ring_abi.h"
#include "a830_surface_layout.h"
#include "a830_ir3_backend.h"
#include <assert.h>
#include <string.h>

int main(void) {
    struct a830_surface_layout ubwc;
    assert(a830_compute_ubwc5_layout(1206u, 2622u, 4u, &ubwc));
    assert(ubwc.valid && ubwc.tile_mode == A830_TILE_6_3 && ubwc.ubwc);
    assert(ubwc.ubwc_offset == 0u && ubwc.pixel_offset == ubwc.ubwc_layer_size);
    assert(ubwc.total_size == (uint64_t)ubwc.ubwc_layer_size + (uint64_t)ubwc.layer_size);

    struct A830SubmitRing ring;
    memset(&ring, 0, sizeof(ring));
    a830_ring_init(&ring);

    struct A830SubmitSlot s;
    memset(&s, 0, sizeof(s));
    s.ib1_iova   = 0x100000000ULL;
    s.ib1_dwords = 64u;
    s.fence_seq  = 1ULL;

    assert(a830_validate_submit_slot(&s, 0x100000000ULL, 0x8000000000ULL));
    assert(a830_ring_push(&ring, &s));

    struct A830SubmitSlot out;
    memset(&out, 0, sizeof(out));
    assert(a830_ring_pop(&ring, &out));
    assert(out.ib1_iova == s.ib1_iova && out.fence_seq == 1ULL);
    assert(!a830_ring_pop(&ring, &out));

    struct A830Ir3CompilerConfig ir3_cfg = a830_ir3_default_config();
    assert(a830_ir3_validate_config(&ir3_cfg));
    return 0;
}
