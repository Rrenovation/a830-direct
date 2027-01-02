# Third-Party Notice — `nm_air` (Pure C++20 Apple AIR → Mesa NIR → Adreno Gen8 IR3)

This directory (`compiler/air2nir/nm_air/`) integrates the pure C++20 `air-to-nir`
and `air-to-nir-gen8` shader compiler frontend and Format-v3 atomic disk cache
from `UniXNU/NativeMetal` (via `mccding/Snapdragon8Elite-Hackintosh`,
`metal-v2/unixnu-nativemetal/cpp/air-to-nir` & `cpp/air-to-nir-gen8`).

- **License**: `SPDX-License-Identifier: BSD-2-Clause-Patent` (see [`LICENSE`](./LICENSE)).
- **Dependencies**: Pure C++20 + statically linked Mesa 26.3.3 `libnir.a` +
  `libfreedreno_ir3.a`. Zero `libLLVM`, zero Mesa Gallium, zero Vulkan/Turnip,
  zero Rust.
- **A830Direct Modifications**:
  - `src/A830AirDigest.hpp`: Uses Darwin `CommonCrypto` (`CC_SHA256`) on iOS `arm64e`
    and cleanly falls back to the built-in pure C++ SHA-256 on Linux hosts (zero
    OpenSSL dependency).
  - Compiled directly against `mesa-26.3.3` patched with
    `patches/mesa/0001-mesa-26.3.3-darwin-a830-gen8.patch`.
