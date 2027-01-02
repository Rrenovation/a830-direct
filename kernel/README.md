# `kernel/` Header Taxonomy & Sync Boundaries

All headers in this directory are zero-STL, exception-free, RTTI-free (`-fno-exceptions -fno-rtti`) C++17 headers targeting SM8750 / Adreno 830v2 (`0x44050001`).

## A. Active XNU Sync Headers (`ACTIVE_KERNEL_HEADERS`, 12 headers + service)

Synced into `xnu/files/iokit/Kernel/a830/` by [apply-k90-xnu-debug-patch.sh](../scripts/apply-k90-xnu-debug-patch.sh) and included directly or transitively by `A830DirectService.cpp`:

- `abi/a830_ring_abi.h` — Shared userspace/kernel ring, ioctl, and `A830StatPage` ABI (pure C11).
- `abi/a830_surface_layout.h` — Single-source SM8750 UBWC 5.0 and linear layout math (pure C11).
- `metal/pm4/include/a830_pm4/a830_hw_regs.h` — Single-source Gen8 PM4 opcodes, event IDs, register offsets, and `PM4_A830_*` helpers (pure C11).
- `metal/pm4/pm4_a830.hpp` — Inline PM4 writer and Gen8 hardware constants.
- `metal/pm4/a830_gen8_regs.hpp` — Gen8 compute/A2D/UBWC 5.0 inline emitters.
- `kernel/smmu/a830_smmu_regs.hpp` — SMMU register definitions and HFI constants.
- `kernel/smmu/a830_tlb_batch.hpp` — Batched SMMU TLB invalidation helpers.
- `kernel/dispatch/a830_surface_fence.hpp` — Lock-free cross-slot surface fence tracker.
- `kernel/dispatch/a830_hwsched_queue.hpp` — Hardware scheduling ring queue primitives.
- `kernel/dispatch/a830_dispatcher.hpp` — Priority dispatcher and doorbell coalescing.
- `kernel/scanout/a830_scanout_ubwc5.hpp` — DPU 12.0 dual-pipe UBWC 5.0 scanout planner & sidecar table.
- `kernel/hw/a830_hw_bridge.hpp` — SM8750 GPU/SMMU/DPU MMIO hardware bridge (including `Sm8750DpuUbwc5Hw::{restoreLinearAfterUbwc5,quiesceUbwc5}`).
- `patches/xnu26-k90/overlay/iokit/Kernel/A830DirectService.cpp` — Live XNU `IOService` driver entry point.

## B. Host Reference Model Headers (`MODEL_KERNEL_HEADERS`, 3 headers)

Kept in sync in `KERNEL_HEADERS` for `--check-sync` parity and C++17 header-compatibility tests, **not** included by `A830DirectService.cpp`:

- `kernel/smmu/a830_pagetable.hpp` — Host reference 2 MiB/4 KiB page-table model.
- `kernel/xnu/a830_xnu_service.hpp` — Host mock of the 8-method `KernelService` interface.
- `kernel/xnu/a830_xnu_io_adapter.hpp` — Host adapter binding mock service, pagetable, and IO helpers.

## C. Pure Userspace Headers (`metal/runtime/`, 7 headers)

Never synced to XNU and never allowed to depend on `metal/pm4/` or `kernel/xnu/`:

- `metal/runtime/A830AirCompilerPool.hpp`
- `metal/runtime/A830MetalPackCache.hpp`
- `metal/runtime/a830_func_constants.hpp`
- `metal/runtime/a830_iokit_loader.hpp`
- `metal/runtime/a830_mps_dag.hpp`
- `metal/runtime/epoch_pool.hpp`
- `metal/runtime/ib_arena.hpp`

## Dependency & Sync Rules

- Never hand-edit `k90-xnu/xnu/files/iokit/Kernel/a830/`; refresh via `apply-k90-xnu-debug-patch.sh` and verify zero drift with `--check-sync`.
- Class A headers must stay pure C11/C++17 with zero STL, zero exceptions, zero RTTI, and zero redundant `== nullptr` checks on guaranteed-live pointers.
- `metal/pm4/pm4_a830.hpp` and `metal/pm4/a830_gen8_regs.hpp` locate `a830_hw_regs.h` via `__has_include` so both the repo tree and flat `iokit/Kernel/a830/` compile directly.
