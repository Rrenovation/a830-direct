#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/host-tests"
mkdir -p "$OUT"

echo "==> [1/16] Pure C11 check (abi/a830_ring_abi.h + compiler/mesa-ir3/a830_ir3_backend.h)"
clang -std=c11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/compiler/mesa-ir3" \
  "$ROOT/tests/test_abi_c11.c" \
  -o "$OUT/test_abi_c11"
"$OUT/test_abi_c11"

echo "==> [2/16] C++20 M1 ABI + SMMU suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/smmu" \
  "$ROOT/tests/test_m1_abi_and_smmu.cpp" \
  -o "$OUT/test_m1_abi_and_smmu"
"$OUT/test_m1_abi_and_smmu"

echo "==> [3/16] C++20 M1 Dispatch + SurfaceFence + Recovery suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/smmu" \
  -I"$ROOT/kernel/dispatch" \
  "$ROOT/tests/test_m1_dispatch.cpp" \
  -o "$OUT/test_m1_dispatch"
"$OUT/test_m1_dispatch"

echo "==> [4/16] C++20 M2 Gen8 PM4 + GMEM + UBWC5 + Epoch suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/metal/runtime" \
  "$ROOT/tests/test_m2_pm4_and_epoch.cpp" \
  -o "$OUT/test_m2_pm4_and_epoch"
"$OUT/test_m2_pm4_and_epoch"

echo "==> [5/16] C++20 M2 Inline Render/Compute Encoders + E2E Ring suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/smmu" \
  -I"$ROOT/kernel/dispatch" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/metal/runtime" \
  "$ROOT/tests/test_m2_inline_encoder.cpp" \
  -o "$OUT/test_m2_inline_encoder"
"$OUT/test_m2_inline_encoder"

echo "==> [6/16] C++20 M2 Sandbox-Safe PSO Baker Cache suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -pthread \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/compiler/pso-baker" \
  "$ROOT/tests/test_m2_pso_baker.cpp" \
  -o "$OUT/test_m2_pso_baker"
"$OUT/test_m2_pso_baker"

echo "==> [7/16] C++20 M2 Zero-libLLVM AIR Frontend + Baker Bridge suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -pthread \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/compiler/pso-baker" \
  -I"$ROOT/compiler/air2nir" \
  "$ROOT/tests/test_m2_air_frontend.cpp" \
  -o "$OUT/test_m2_air_frontend"
"$OUT/test_m2_air_frontend"

echo "==> [8/16] C++20 M2 Pure Static Mesa ir3 Backend Interface suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -pthread \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/compiler/pso-baker" \
  -I"$ROOT/compiler/air2nir" \
  -I"$ROOT/compiler/mesa-ir3" \
  "$ROOT/tests/test_m2_ir3_backend.cpp" \
  -o "$OUT/test_m2_ir3_backend"
"$OUT/test_m2_ir3_backend"

echo "==> [9/16] C++20 M3 UBWC 5.0 Scanout & K90 x=603 Seam suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -pthread \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/kernel/scanout" \
  "$ROOT/tests/test_m3_scanout_ubwc5.cpp" \
  -o "$OUT/test_m3_scanout_ubwc5"
"$OUT/test_m3_scanout_ubwc5"

echo "==> [10/16] C++20 M3 K90 UBWC 5.0 Seam Probe & CLI suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/kernel/scanout" \
  -I"$ROOT/bench" \
  "$ROOT/tests/test_m3_ubwc5_seam_probe.cpp" \
  -o "$OUT/test_m3_ubwc5_seam_probe"
"$OUT/test_m3_ubwc5_seam_probe"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/kernel/scanout" \
  -I"$ROOT/bench" \
  "$ROOT/bench/ubwc5_seam_probe.cpp" \
  -o "$OUT/ubwc5_seam_probe"
"$OUT/ubwc5_seam_probe"

echo "==> [11/16] C++20 SM8750 kernel/hw Bridge suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/kernel/smmu" \
  -I"$ROOT/kernel/dispatch" \
  -I"$ROOT/kernel/scanout" \
  -I"$ROOT/kernel/hw" \
  "$ROOT/tests/test_hw_bridge.cpp" \
  -o "$OUT/test_hw_bridge"
"$OUT/test_hw_bridge"

echo "==> [12/16] C++20 XNU 8-Method KernelService Full-Stack suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/metal/runtime" \
  -I"$ROOT/kernel/smmu" \
  -I"$ROOT/kernel/dispatch" \
  -I"$ROOT/kernel/scanout" \
  -I"$ROOT/kernel/hw" \
  -I"$ROOT/kernel/xnu" \
  "$ROOT/tests/test_xnu_service.cpp" \
  -o "$OUT/test_xnu_service"
"$OUT/test_xnu_service"

echo "==> [13/16] C++20 M1/M4 sop-sub Hardware Latency Probe (ASan + UBSan) + iOS Probe syntax check"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/smmu" \
  -I"$ROOT/kernel/dispatch" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/metal/runtime" \
  -I"$ROOT/bench" \
  "$ROOT/bench/sop_latency_probe.cpp" \
  -o "$OUT/sop_latency_probe"
"$OUT/sop_latency_probe"
clang++ -std=c++20 -Wall -Wextra -Werror -fsyntax-only \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/bench" \
  "$ROOT/bench/sop_latency_probe_ios.cpp"
clang++ -std=c++20 -Wall -Wextra -Werror -fsyntax-only \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/kernel/scanout" \
  -I"$ROOT/bench" \
  "$ROOT/bench/ubwc5_dpu_probe_ios.cpp"
clang++ -std=c++20 -Wall -Wextra -Werror -fsyntax-only \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/metal/runtime" \
  -I"$ROOT/compiler/mesa-ir3" \
  "$ROOT/bench/compute_ir3_probe_ios.cpp"

echo "==> [14/16] C++20 M2 CPU Recording Microbenchmark (-O3)"
clang++ -std=c++20 -Wall -Wextra -Werror -O3 \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/smmu" \
  -I"$ROOT/kernel/dispatch" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/metal/runtime" \
  "$ROOT/bench/draw_overhead_bench.cpp" \
  -o "$OUT/draw_overhead_bench"
"$OUT/draw_overhead_bench"

echo "==> [15/17] XNU iokitcpp C++17 (-fno-exceptions -fno-rtti) Header Compat check"
clang++ -std=gnu++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -O2 \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/kernel/smmu" \
  -I"$ROOT/kernel/dispatch" \
  -I"$ROOT/kernel/scanout" \
  -I"$ROOT/kernel/hw" \
  -I"$ROOT/kernel/xnu" \
  "$ROOT/tests/test_xnu_kernel_cpp17_compat.cpp" \
  -o "$OUT/test_xnu_kernel_cpp17_compat"
"$OUT/test_xnu_kernel_cpp17_compat"

echo "==> [16/18] C++20 M2 Full Zero-libLLVM AIR Bitcode + Gen8 A830v2 PM4 suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/compiler/pso-baker" \
  -I"$ROOT/compiler/air2nir" \
  "$ROOT/tests/test_m2_air_bitcode_and_gen8.cpp" \
  -o "$OUT/test_m2_air_bitcode_and_gen8"
"$OUT/test_m2_air_bitcode_and_gen8"

echo "==> [17/19] C++20 A830 Linear Mipmap fdl_pitch Hardware Contract suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4/nm_pm4/include" \
  -I"$ROOT/metal/pm4/nm_pm4/schema/include" \
  -I"$ROOT/metal/pm4/nm_pm4/vendor_nmv2/include" \
  "$ROOT/metal/pm4/nm_pm4/src/descriptors_a830.cpp" \
  "$ROOT/tests/test_a830_mip_layout.cpp" \
  -o "$OUT/test_a830_mip_layout"
"$OUT/test_a830_mip_layout"

echo "==> [18/19] C++20 Phase 7 SM8750 UBWC 5.0 + 47-Pass SYSMEM Turbo Compositor suite (ASan + UBSan)"
clang -std=c11 -O2 -fsanitize=address,undefined -DNDEBUG -Wall -Wextra -Wno-unused-parameter \
  -I"$ROOT/metal/pm4/nm_pm4/vendor_nmv2/include" \
  -I"$ROOT/metal/pm4/nm_pm4/stage_c/include" \
  -c "$ROOT/metal/pm4/nm_pm4/vendor_nmv2/src/nmv2_pm4_encoder.c" -o "$OUT/nmv2_pm4_encoder_asan.o"
clang -std=c11 -O2 -fsanitize=address,undefined -DNDEBUG -Wall -Wextra -Wno-unused-parameter \
  -I"$ROOT/metal/pm4/nm_pm4/vendor_nmv2/include" \
  -I"$ROOT/metal/pm4/nm_pm4/stage_c/include" \
  -c "$ROOT/metal/pm4/nm_pm4/vendor_nmv2/src/nmv2_owned_tex_pool.c" -o "$OUT/nmv2_owned_tex_pool_asan.o"
clang++ -std=c++20 -O2 -fsanitize=address,undefined -DNM_V2_HOST_TEST=1 -Wall -Wextra -Wno-unused-parameter -Werror \
  -I"$ROOT/abi" -I"$ROOT/metal/pm4" -I"$ROOT/compiler/air2nir/nm_air/include" \
  -I"$ROOT/metal/pm4/nm_pm4/schema/include" -I"$ROOT/metal/pm4/nm_pm4/include" \
  -I"$ROOT/metal/pm4/nm_pm4/include/pm4_a830_compat" \
  -I"$ROOT/metal/pm4/nm_pm4/vendor_nmv2/include" -I"$ROOT/metal/pm4/nm_pm4/stage_c/include" \
  "$OUT/nmv2_pm4_encoder_asan.o" "$OUT/nmv2_owned_tex_pool_asan.o" \
  "$ROOT/metal/pm4/nm_pm4/src/descriptors_a830.cpp" \
  "$ROOT/metal/pm4/nm_pm4/src/gmem_a830.cpp" \
  "$ROOT/metal/pm4/nm_pm4/src/pm4_a830_cabi.cpp" \
  "$ROOT/tests/test_a830_v59_ubwc5_and_compositor.cpp" \
  -lm -lpthread \
  -o "$OUT/test_a830_v59_ubwc5_and_compositor"
"$OUT/test_a830_v59_ubwc5_and_compositor"

echo "==> [19/21] C++20 Function Constant Values & Diag Sanitization suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/compiler/air2nir/nm_air/include" \
  -I"$ROOT/metal/bundle" \
  "$ROOT/tests/test_a830_func_constants.cpp" \
  -o "$OUT/test_a830_func_constants"
"$OUT/test_a830_func_constants"

echo "==> [20/23] C++20 MPSKernelDAG Stitch Script Parser suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/metal/bundle" \
  "$ROOT/tests/test_a830_mps_dag.cpp" \
  -o "$OUT/test_a830_mps_dag"
"$OUT/test_a830_mps_dag"

echo "==> [21/23] C++17 X1EMetalPackCache Seatbelt Flat-Pack & Concurrency suite (ASan + UBSan)"
clang++ -std=c++17 -O2 -fsanitize=address,undefined -fno-omit-frame-pointer -pthread \
  -I"$ROOT/metal/runtime" \
  "$ROOT/tests/test_x1e_metal_pack_cache.cpp" \
  -o "$OUT/test_x1e_metal_pack_cache"
"$OUT/test_x1e_metal_pack_cache"

echo "==> [22/23] C++17 X1EAirCompilerPool Lock-Striped Pool & Teardown suite (ASan + UBSan)"
clang++ -std=c++17 -O2 -fsanitize=address,undefined -fno-omit-frame-pointer -pthread \
  -I"$ROOT/metal/runtime" \
  "$ROOT/tests/test_x1e_air_compiler_pool.cpp" \
  -o "$OUT/test_x1e_air_compiler_pool"
"$OUT/test_x1e_air_compiler_pool"

if [[ -d "/root/K90/refs/hackios-xnu-kernel-redmi-k90-annibale/xnu" ]]; then
  echo "==> [23/23] K90 XNU 7-Patch Dry-Run, Apply, Idempotency & Revert check"
  TMP_XNU="$(mktemp -d)"
  trap 'rm -rf "$TMP_XNU"' EXIT
  cp -R /root/K90/refs/hackios-xnu-kernel-redmi-k90-annibale/xnu "$TMP_XNU/xnu"
  cp -R /root/K90/refs/hackios-xnu-kernel-redmi-k90-annibale/xnu26 "$TMP_XNU/xnu26"
  git -C "$TMP_XNU" init -q
  "$ROOT/scripts/apply-k90-xnu-debug-patch.sh" --check "$TMP_XNU"
  "$ROOT/scripts/apply-k90-xnu-debug-patch.sh" "$TMP_XNU"
  "$ROOT/scripts/apply-k90-xnu-debug-patch.sh" "$TMP_XNU"
  "$ROOT/scripts/apply-k90-xnu-debug-patch.sh" --revert "$TMP_XNU"
fi
