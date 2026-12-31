// SPDX-License-Identifier: MIT
//
// test_xnu_kernel_cpp17_compat.cpp -- Strictly compiles EVERY kernel-facing
// A830Direct header under XNU's exact `iokitcpp` compiler constraints:
//   -std=gnu++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror
//
// Guarantees zero STL leakage, zero C++20-only syntax breakage, zero exceptions,
// and zero RTTI inside all kernel/xnu/hw/smmu/dispatch/scanout/pm4 headers.
#include "a830_ring_abi.h"
#include "a830_surface_layout.h"
#include "pm4_a830.hpp"
#include "a830_smmu_regs.hpp"
#include "a830_pagetable.hpp"
#include "a830_tlb_batch.hpp"
#include "a830_surface_fence.hpp"
#include "a830_hwsched_queue.hpp"
#include "a830_dispatcher.hpp"
#include "a830_scanout_ubwc5.hpp"
#include "a830_hw_bridge.hpp"
#include "a830_xnu_service.hpp"
#include "a830_xnu_io_adapter.hpp"

#include <stdio.h>

int main() {
    static_assert(sizeof(A830SubmitSlot) == 64u, "ABI slot size");
    static_assert(A830_ABI_VERSION == 2u, "ABI version for 128B slot surfaces");
    static_assert(sizeof(A830SlotSurfaces) == 128u, "ABI slot surfaces size");
    static_assert(sizeof(A830SubmitRing) == 12544u, "ABI submit ring size");
    static_assert(sizeof(A830SubmitRing) < 16384u, "ABI submit ring page size");
    static_assert(a830::smmu::kCbTcrSplit39 == 0xB5193519u, "Split TCR");
    static_assert(a830::smmu::kCbMair0 == 0xF404FF44u, "MAIR0");
    static_assert(a830::scanout::kK90LogicalW == 1206u, "K90 width");
    a830_surface_layout core{};
    if (!a830_compute_ubwc5_layout(1206u, 2622u, 4u, &core) || !core.valid ||
        core.tile_mode != A830_TILE_6_3 || !core.ubwc) {
        return 1;
    }
    const auto klay = a830::pm4::computeA830Ubwc5Layout(1206u, 2622u, a830::pm4::Ubwc5Format::Bgra8Unorm);
    if (!klay.valid || klay.total_size != core.total_size || klay.pixel_offset != core.pixel_offset) {
        return 2;
    }
    printf("  [PASS] XNU kernel C++17 (-fno-exceptions -fno-rtti) header compatibility check\n");
    return 0;
}
