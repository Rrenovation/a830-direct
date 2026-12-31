# Third-Party Notice — `nm_pm4` (Pure C/C++20 Adreno 830 Gen8 PM4 / GMEM / Descriptors Core)

This directory (`metal/pm4/`, headers in `include/a830_pm4/` and sources in `src/`) integrates the pure C11/C++20 `pm4-a830`
hardware PM4 encoder, 12 MiB GMEM tile planner, Gen8 descriptor packer
(including YCbCr 2-plane `500..502` and Errata #6 16-dw SSBOs), and POD command
batch schema headers from `UniXNU/NativeMetal` (via
`mccding/Snapdragon8Elite-Hackintosh`, `metal-v2/unixnu-nativemetal/cpp/pm4-a830`
& `schema/include/native_metal`).

- **License**: `SPDX-License-Identifier: BSD-2-Clause-Patent` (see [`LICENSE`](./LICENSE)).
- **Dependencies**: Pure C11 / C++20 only. **ZERO Rust** (`rust/metal-plan` and
  `rust/native-metal-v2-ffi` are completely excluded and replaced by
  `metal/pm4/a830_pm4_batch_builder.hpp`), **ZERO `a6xx`/`a7xx` register headers**,
  **ZERO Vulkan/Turnip**, **ZERO Mesa Gallium**, **ZERO `libLLVM`**.
- **Transport**: Generated Gen8 IB1/IB2 PM4 streams are submitted directly through
  `A830DirectService`'s zero-syscall lock-free SPSC ring (not `NativeAdrenoABI` ioctls).
- **P1 #1 Layout**: Headers flattened from `include/pm4_a830`, `schema/include/native_metal`,
  `vendor_nmv2/include`, `stage_c/include` into `metal/pm4/include/a830_pm4/`; sources moved to `metal/pm4/src/`.
