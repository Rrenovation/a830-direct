#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/host-tests"
mkdir -p "$OUT"

echo "==> [1/4] Pure C11 check (abi/a830_ring_abi.h)"
clang -std=c11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  "$ROOT/tests/test_abi_c11.c" \
  -o "$OUT/test_abi_c11"
"$OUT/test_abi_c11"

echo "==> [2/4] C++20 M1 ABI + SMMU suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/smmu" \
  "$ROOT/tests/test_m1_abi_and_smmu.cpp" \
  -o "$OUT/test_m1_abi_and_smmu"
"$OUT/test_m1_abi_and_smmu"

echo "==> [3/4] C++20 M1 Dispatch + SurfaceFence + Recovery suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/abi" \
  -I"$ROOT/kernel/smmu" \
  -I"$ROOT/kernel/dispatch" \
  "$ROOT/tests/test_m1_dispatch.cpp" \
  -o "$OUT/test_m1_dispatch"
"$OUT/test_m1_dispatch"

echo "==> [4/4] C++20 M2 Gen8 PM4 + GMEM + UBWC5 + Epoch suite (ASan + UBSan)"
clang++ -std=c++20 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -I"$ROOT/metal/pm4" \
  -I"$ROOT/metal/runtime" \
  "$ROOT/tests/test_m2_pm4_and_epoch.cpp" \
  -o "$OUT/test_m2_pm4_and_epoch"
"$OUT/test_m2_pm4_and_epoch"
