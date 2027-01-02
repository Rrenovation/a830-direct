#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/host-tests"
mkdir -p "$OUT"

echo "==> [1/22] Pure C11 check (abi/a830_ring_abi.h + compiler/mesa-ir3/a830_ir3_backend.h)"
clang -std=c11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/compiler/mesa-ir3" \
  "$ROOT/tests/test_abi_c11.c" \
  -o "$OUT/test_abi_c11"
"$OUT/test_abi_c11"

echo "==> [2/22] C++20 M1 ABI + SMMU suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/smmu" \
  "$ROOT/tests/test_abi_smmu.cpp" \
  -o "$OUT/test_abi_smmu"
"$OUT/test_abi_smmu"

echo "==> [3/22] C++20 M1 Dispatch + SurfaceFence + Recovery suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/smmu" \
  -I"$ROOT/kernel/dispatch" \
  "$ROOT/tests/test_kernel_dispatch.cpp" \
  -o "$OUT/test_kernel_dispatch"
"$OUT/test_kernel_dispatch"

echo "==> [4/22] C++20 M2 Gen8 PM4 + GMEM + UBWC5 + Epoch suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/metal/runtime" \
  "$ROOT/tests/test_pm4_epoch.cpp" \
  -o "$OUT/test_pm4_epoch"
"$OUT/test_pm4_epoch"

echo "==> [5/22] C++20 M2 Inline Render/Compute Encoders + E2E Ring suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/smmu" \
  -I"$ROOT/kernel/dispatch" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/metal/runtime" \
  -I"$ROOT/bench" \
  "$ROOT/tests/test_runtime_inline_encoder.cpp" \
  -o "$OUT/test_runtime_inline_encoder"
"$OUT/test_runtime_inline_encoder"

echo "==> [6/22] C++20 M3 UBWC 5.0 Scanout & K90 x=603 Seam suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined -pthread \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/scanout" \
  "$ROOT/tests/test_scanout_ubwc5.cpp" \
  -o "$OUT/test_scanout_ubwc5"
"$OUT/test_scanout_ubwc5"

echo "==> [7/22] C++20 M3 K90 UBWC 5.0 Seam Probe & CLI suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/scanout" \
  -I"$ROOT/bench" \
  "$ROOT/tests/test_scanout_seam_probe.cpp" \
  -o "$OUT/test_scanout_seam_probe"
"$OUT/test_scanout_seam_probe"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/scanout" \
  -I"$ROOT/bench" \
  "$ROOT/bench/ubwc5_seam_probe.cpp" \
  -o "$OUT/ubwc5_seam_probe"
"$OUT/ubwc5_seam_probe"

echo "==> [8/22] C++20 SM8750 kernel/hw Bridge suite (ASan + UBSan)"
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

echo "==> [9/22] C++20 XNU 8-Method KernelService Full-Stack suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/metal/runtime" \
  -I"$ROOT/bench" \
  -I"$ROOT/kernel/smmu" \
  -I"$ROOT/kernel/dispatch" \
  -I"$ROOT/kernel/scanout" \
  -I"$ROOT/kernel/hw" \
  -I"$ROOT/kernel/xnu" \
  "$ROOT/tests/test_xnu_service.cpp" \
  -o "$OUT/test_xnu_service"
"$OUT/test_xnu_service"

echo "==> [10/22] C++20 M1/M4 sop-sub Hardware Latency Probe (ASan + UBSan) + iOS Probe syntax check"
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

echo "==> [11/22] C++20 M2 CPU Recording Microbenchmark (-O3)"
clang++ -std=c++20 -Wall -Wextra -Werror -O3 \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/smmu" \
  -I"$ROOT/kernel/dispatch" \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/metal/runtime" \
  -I"$ROOT/bench" \
  "$ROOT/bench/draw_overhead_bench.cpp" \
  -o "$OUT/draw_overhead_bench"
"$OUT/draw_overhead_bench"

echo "==> [12/22] XNU iokitcpp C++17 (-fno-exceptions -fno-rtti) Header Compat check"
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

echo "==> [13/22] C++20 Gen8 A830v2 Compute & A2D Hardware PM4 suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/metal/pm4" \
  "$ROOT/tests/test_air_bitcode_gen8.cpp" \
  -o "$OUT/test_air_bitcode_gen8"
"$OUT/test_air_bitcode_gen8"

echo "==> [14/22] C++20 A830 Linear Mipmap fdl_pitch Hardware Contract suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" -I"$ROOT/metal/pm4/include" \
  "$ROOT/metal/pm4/src/descriptors_a830.cpp" \
  "$ROOT/tests/test_a830_mip_layout.cpp" \
  -o "$OUT/test_a830_mip_layout"
"$OUT/test_a830_mip_layout"

echo "==> [15/22] C++20 Phase 7 SM8750 UBWC 5.0 + 47-Pass SYSMEM Turbo Compositor suite (ASan + UBSan)"
PM4_ENC_OBJS=()
for mod in core a2d gmem 3d compute; do
  clang -std=c11 -O2 -fsanitize=address,undefined -DNDEBUG -Wall -Wextra -Wno-unused-parameter -Werror \
    -I"$ROOT/metal/pm4/include" \
    -c "$ROOT/metal/pm4/src/a830_pm4_${mod}.c" -o "$OUT/a830_pm4_${mod}_asan.o"
  PM4_ENC_OBJS+=("$OUT/a830_pm4_${mod}_asan.o")
done
clang++ -std=c++20 -O2 -fsanitize=address,undefined -DA830_PM4_HOST_TEST=1 -Wall -Wextra -Wno-unused-parameter -Werror \
  -I"$ROOT/abi" -I"$ROOT/metal/pm4" -I"$ROOT/metal/pm4/include" -I"$ROOT/metal/bridge" -I"$ROOT/compiler/air_to_nir/include" \
  "${PM4_ENC_OBJS[@]}" \
  "$ROOT/metal/pm4/src/descriptors_a830.cpp" \
  "$ROOT/metal/pm4/src/gmem_a830.cpp" \
  "$ROOT/metal/pm4/src/pso_sds_a830.cpp" \
  "$ROOT/metal/pm4/src/a830_blit_ops.cpp" \
  "$ROOT/metal/pm4/src/render_pass_a830.cpp" \
  "$ROOT/metal/pm4/src/pm4_a830_cabi.cpp" \
  "$ROOT/tests/test_pm4_ubwc5_compositor.cpp" \
  -lm -lpthread \
  -o "$OUT/test_pm4_ubwc5_compositor"
"$OUT/test_pm4_ubwc5_compositor"

echo "==> [16/22] C++20 Function Constant Values & Diag Sanitization suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/compiler/air_to_nir/include" \
  -I"$ROOT/metal/runtime" \
  "$ROOT/tests/test_a830_func_constants.cpp" \
  -o "$OUT/test_a830_func_constants"
"$OUT/test_a830_func_constants"

echo "==> [17/22] C++20 MPSKernelDAG Stitch Script Parser suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/metal/runtime" \
  "$ROOT/tests/test_a830_mps_dag.cpp" \
  -o "$OUT/test_a830_mps_dag"
"$OUT/test_a830_mps_dag"

echo "==> [18/22] C++17 A830MetalPackCache Seatbelt Flat-Pack & Concurrency suite (ASan + UBSan)"
clang++ -std=c++17 -O2 -fsanitize=address,undefined -fno-omit-frame-pointer -pthread \
  -I"$ROOT/metal/runtime" \
  "$ROOT/tests/test_runtime_metal_pack_cache.cpp" \
  -o "$OUT/test_runtime_metal_pack_cache"
"$OUT/test_runtime_metal_pack_cache"

echo "==> [19/22] C++17 A830AirCompilerPool Lock-Striped Pool & Teardown suite (ASan + UBSan)"
clang++ -std=c++17 -O2 -fsanitize=address,undefined -fno-omit-frame-pointer -pthread \
  -I"$ROOT/metal/runtime" \
  "$ROOT/tests/test_runtime_air_compiler_pool.cpp" \
  -o "$OUT/test_runtime_air_compiler_pool"
"$OUT/test_runtime_air_compiler_pool"

echo "==> [20/22] C++20 Offline Emit Replay (A830CB02 / A830IB01 / A830TX01) smoke check (ASan + UBSan)"
clang++ -std=c++20 -O2 -fsanitize=address,undefined -Wall -Wextra -Wno-unused-parameter -Werror \
  -I"$ROOT/abi" -I"$ROOT/metal/pm4" -I"$ROOT/metal/pm4/include" \
  "${PM4_ENC_OBJS[@]}" \
  "$ROOT/metal/pm4/src/descriptors_a830.cpp" \
  "$ROOT/metal/pm4/src/gmem_a830.cpp" \
  "$ROOT/metal/pm4/src/pso_sds_a830.cpp" \
  "$ROOT/metal/pm4/src/a830_blit_ops.cpp" \
  "$ROOT/metal/pm4/src/render_pass_a830.cpp" \
  "$ROOT/metal/pm4/src/pm4_a830_cabi.cpp" \
  "$ROOT/tools/a830-emit-replay/replay_emit_dump.cpp" \
  -lm -lpthread \
  -o "$OUT/a830-emit-replay-host"
python3 - "$OUT/a830-emit-replay-host" "$OUT" <<'PY'
import os, struct, subprocess, sys
tool, outdir = sys.argv[1], sys.argv[2]

# Synthetic bad A830CB02: ci=0 valid timestamp, ci=1 unaligned timestamp (0x87000004)
rec0 = struct.pack("<HHIIIIIQQQQQ", 31, 0, 0, 0, 0, 0, 0, 0x87000000, 0, 0, 0, 0)
rec1 = struct.pack("<HHIIIIIQQQQQ", 31, 0, 0, 0, 0, 0, 0, 0x87000004, 0, 0, 0, 0)
assert len(rec0) == 64
cb_hdr = struct.pack("<8siIIIIIIIIIQ", b"A830CB02", -10, 65536, 512, 512, 16, 0, 2, 0, 128, 0, 77)
assert len(cb_hdr) == 56
cb_path = os.path.join(outdir, "bad_cb02.bin")
with open(cb_path, "wb") as f:
    f.write(cb_hdr + rec0 + rec1)

p_cb = subprocess.run([tool, cb_path], capture_output=True, text=True)
assert p_cb.returncode == 1, p_cb.stdout + p_cb.stderr
assert "format=A830CB02" in p_cb.stdout and "host_status=-10" in p_cb.stdout and "ts align" in p_cb.stdout and "ci=1 op=31" in p_cb.stdout, p_cb.stdout
print("  [PASS] replay bad A830CB02 ->", p_cb.stdout.strip())

# Synthetic bad A830TX01: unaligned gpu_va=0x10000003 for linear BGRA8 (80) 2D texture
tx_params = struct.pack("<QQIIIIIIIIHHIII", 0x10000003, 0, 64, 64, 1, 256, 0, 0, 1, 1, 80, 0, 1, 0, 0)
assert len(tx_params) == 64
tx_blob = struct.pack("<8s", b"A830TX01") + tx_params + struct.pack("<IIiI", 80, 0, -10, 0)
assert len(tx_blob) == 88
tx_path = os.path.join(outdir, "bad_tx01.bin")
with open(tx_path, "wb") as f:
    f.write(tx_blob)

p_tx = subprocess.run([tool, tx_path], capture_output=True, text=True)
assert p_tx.returncode == 1, p_tx.stdout + p_tx.stderr
assert "format=A830TX01" in p_tx.stdout and "host_status=-10" in p_tx.stdout, p_tx.stdout
print("  [PASS] replay bad A830TX01 ->", p_tx.stdout.strip())

# Synthetic bad A830IB01: 1-dword invalid PM4 packet header (0xDEADBEEF)
ib_hdr = struct.pack("<8siIIIIIIIQQQ", b"A830IB01", -10, 0x1, 1, 0, 1, 2, 5, 16384, 99, 0x80000000, 0)
assert len(ib_hdr) == 64
ib_path = os.path.join(outdir, "bad_ib01.bin")
with open(ib_path, "wb") as f:
    f.write(ib_hdr + struct.pack("<I", 0xDEADBEEF))

p_ib = subprocess.run([tool, ib_path], capture_output=True, text=True)
assert p_ib.returncode == 1, p_ib.stdout + p_ib.stderr
assert "format=A830IB01" in p_ib.stdout and "device_status=-10" in p_ib.stdout and "host_validate=3" in p_ib.stdout, p_ib.stdout
print("  [PASS] replay bad A830IB01 ->", p_ib.stdout.strip())
PY
if [[ -d "/root/K90/refs/hackios-xnu-kernel-redmi-k90-annibale/xnu" ]]; then
  echo "==> [21/22] K90 XNU 10-Patch Dry-Run, Apply, Idempotency & Revert check"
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

echo "==> [22/22] C++20 Stage 3a Direct 1-Pass (NO pm4_a830_cabi.cpp) suite (ASan + UBSan)"
clang++ -std=c++20 -O2 -fsanitize=address,undefined -DA830_PM4_HOST_TEST=1 -Wall -Wextra -Wno-unused-parameter -Werror \
  -I"$ROOT/abi" -I"$ROOT/metal/pm4" -I"$ROOT/metal/pm4/include" \
  "${PM4_ENC_OBJS[@]}" \
  "$ROOT/metal/pm4/src/descriptors_a830.cpp" \
  "$ROOT/metal/pm4/src/gmem_a830.cpp" \
  "$ROOT/metal/pm4/src/pso_sds_a830.cpp" \
  "$ROOT/metal/pm4/src/a830_blit_ops.cpp" \
  "$ROOT/metal/pm4/src/render_pass_a830.cpp" \
  "$ROOT/tests/test_a830_direct_1pass.cpp" \
  -lm -lpthread \
  -o "$OUT/test_a830_direct_1pass"
"$OUT/test_a830_direct_1pass"
