#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# build-metal-linux.sh -- Full local Linux cross-build of A830Direct Metal stack:
#   1. Pure static Mesa 26.3.3 freedreno ir3 + nir (Host Linux + iOS arm64e)
#      with Darwin CTR_COUNT=0 + Adreno 830v2 Gen8 errata patches applied
#   2. Host Linux real Adreno 830v2 static ir3 smoke test
#   3. iOS arm64e binaries & native Metal plugin bundle:
#        - a830-ir3-smoke-arm64e
#        - a830-compute-probe-arm64e
#        - A830DirectMetal.bundle/A830DirectMetal
#        - a830-metal-bundle-probe-arm64e
#   4. 4 KiB ad-hoc Mach-O signing (`scripts/sign_macho_4k.py`) +
#      GPU-002 mechanical hard gates (0 forbidden dylibs, 0 @try/@catch, CTR_COUNT=0).
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$REPO_ROOT"

TOOLCHAIN="${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}"
IOS_SDK="${IOS_SDK:-$TOOLCHAIN/SDKs/iPhoneOS.sdk}"
IOS_MIN_VER="${IOS_MIN_VER:-16.5}"
IOS_CC="${IOS_CC:-$TOOLCHAIN/llvm/bin/clang}"
IOS_CXX="${IOS_CXX:-$TOOLCHAIN/llvm/bin/clang++}"
DARWIN_LLD="${DARWIN_LLD:-$(command -v ld64.lld-24 2>/dev/null || ([ -x "$TOOLCHAIN/bin/ld64.lld-24" ] && echo "$TOOLCHAIN/bin/ld64.lld-24") || command -v ld64.lld-23 2>/dev/null || command -v ld64.lld 2>/dev/null || true)}"
OTOOL="${OTOOL:-$TOOLCHAIN/CommandLineTools/usr/bin/otool}"
SIGN="${SIGN:-$REPO_ROOT/scripts/sign_macho_4k.py}"
MESA_REF="${MESA_REF:-mesa-26.3.3}"
OUT_DIR="${OUT_DIR:-$REPO_ROOT/dist-m2-metal-linux}"
JOBS="${JOBS:-$(nproc)}"

SKIP_HOST=0
CLEAN_MESA=0
CLEAN_AIR=0
while [ $# -gt 0 ]; do
  case "$1" in
    --skip-host)  SKIP_HOST=1; shift ;;
    --clean-mesa) CLEAN_MESA=1; shift ;;
    --clean-air)  CLEAN_AIR=1; shift ;;
    --out)        OUT_DIR="$2"; shift 2 ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

[ -x "$IOS_CC" ] || { echo "ERROR: Missing IOS_CC=$IOS_CC" >&2; exit 1; }
[ -x "$IOS_CXX" ] || { echo "ERROR: Missing IOS_CXX=$IOS_CXX" >&2; exit 1; }
[ -x "$DARWIN_LLD" ] || { echo "ERROR: Missing DARWIN_LLD (install lld-22)" >&2; exit 1; }
[ -d "$IOS_SDK/System/Library/Frameworks" ] || { echo "ERROR: Missing IOS_SDK=$IOS_SDK" >&2; exit 1; }
[ -f "$SIGN" ] || { echo "ERROR: Missing SIGN=$SIGN" >&2; exit 1; }

export MESA_SRC="${MESA_SRC:-$REPO_ROOT/build/mesa-src-shared}"
export IOS_SDK IOS_MIN_VER DARWIN_LLD

if [ "$CLEAN_MESA" = 1 ]; then
  rm -rf "$REPO_ROOT/build/mesa-ir3-host" "$REPO_ROOT/build/mesa-work-host" \
         "$REPO_ROOT/build/mesa-ir3-ios-arm64e" "$REPO_ROOT/build/mesa-work-ios-arm64e" \
         "$REPO_ROOT/build/a830-air-host" "$REPO_ROOT/build/a830-air-ios-arm64e"
fi
if [ "$CLEAN_AIR" = 1 ]; then
  rm -rf "$REPO_ROOT/build/a830-air-host" "$REPO_ROOT/build/a830-air-ios-arm64e"
fi

A830_AIR_DIR="$REPO_ROOT/compiler/air_to_nir"
A830_AIR_UNITS=(
  air_cache.cpp
  air_metadata.cpp
  air_to_nir_cabi.cpp
  air_to_nir_cf.cpp
  air_to_nir_core.cpp
  air_to_nir_inst_inline.cpp
  air_to_nir_intrinsics.cpp
  air_to_nir_mem.cpp
  air_to_nir_prepass.cpp
  air_to_nir_tex.cpp
  bitcode_reader.cpp
  ir3_pipeline.cpp
  mtlb_parser.cpp
)

build_a830_air_archive() {
  local mode="$1"      # host | ios
  local cxx="$2"
  local ar="$3"
  local cflags_file="$4"
  local out_dir="$5"
  shift 5
  local extra_flags=("$@")

  local archive="$out_dir/liba830_air_static.a"
  mkdir -p "$out_dir"
  local need_rebuild=0
  if [ ! -f "$archive" ]; then
    need_rebuild=1
  else
    for u in "${A830_AIR_UNITS[@]}"; do
      if [ "$A830_AIR_DIR/src/$u" -nt "$archive" ]; then need_rebuild=1; break; fi
    done
    if [ "$A830_AIR_DIR/gen8/src/air_to_nir_gen8_errata.cpp" -nt "$archive" ] || \
       [ "$A830_AIR_DIR/src/A830AirDigest.hpp" -nt "$archive" ] || \
       [ "$A830_AIR_DIR/src/a830_ir3_opt.inc" -nt "$archive" ] || \
       [ "$A830_AIR_DIR/src/air_to_nir_internal.hpp" -nt "$archive" ] || \
       [ "$A830_AIR_DIR/include/air_to_nir/air_to_nir.hpp" -nt "$archive" ]; then
      need_rebuild=1
    fi
  fi

  if [ "$need_rebuild" = 0 ]; then
    echo "    Reusing cached ${archive#$REPO_ROOT/}"
    return 0
  fi

  echo "    Compiling pure C++20 Gen8 a830_air (${mode}, JOBS=${JOBS})..."
  local mesa_flags=()
  local tok
  while IFS= read -r tok || [ -n "$tok" ]; do
    [ -n "$tok" ] || continue
    case "$tok" in
      -I?*) mesa_flags+=(-isystem "${tok#-I}") ;;
      *)    mesa_flags+=("$tok") ;;
    esac
  done < "$cflags_file"
  local pids=()
  local objs=()
  for u in "${A830_AIR_UNITS[@]}"; do
    local obj="$out_dir/${u%.cpp}.o"
    objs+=("$obj")
    "$cxx" "${extra_flags[@]}" -std=c++20 -O2 -fPIC \
      -Wall -Wextra -Wno-unused-parameter -Werror \
      -DA830_AIR_HAS_MESA=1 -DNDEBUG -DBUILDING_MESA -DMESA_SYSTEM_HAS_KMS_DRM=0 \
      -DHAVE_FUNC_ATTRIBUTE_PACKED=1 -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0 \
      -DHAVE_PTHREAD=1 -DHAVE_TIMESPEC_GET=1 -DHAVE_STRUCT_TIMESPEC=1 \
      -I"$A830_AIR_DIR/include" -I"$A830_AIR_DIR/src" -I"$A830_AIR_DIR/gen8/include" \
      "${mesa_flags[@]}" \
      -c "$A830_AIR_DIR/src/$u" -o "$obj" &
    pids+=("$!")
  done
  local errata_obj="$out_dir/air_to_nir_gen8_errata.o"
  objs+=("$errata_obj")
  "$cxx" "${extra_flags[@]}" -std=c++20 -O2 -fPIC -DNDEBUG \
    -I"$A830_AIR_DIR/gen8/include" \
    -c "$A830_AIR_DIR/gen8/src/air_to_nir_gen8_errata.cpp" -o "$errata_obj" &
  pids+=("$!")

  local rc=0
  for p in "${pids[@]}"; do
    wait "$p" || rc=1
  done
  [ "$rc" = 0 ] || { echo "ERROR: a830_air ${mode} compilation failed!" >&2; exit 1; }

  rm -f "$archive"
  "$ar" rcs "$archive" "${objs[@]}"
  ls -lh "$archive"
}

A830_PM4_DIR="$REPO_ROOT/metal/pm4"

build_nm_pm4_archive() {
  local mode="$1"      # host | ios
  local cc="$2"
  local cxx="$3"
  local ar="$4"
  local out_dir="$5"
  shift 5
  local extra_flags=("$@")

  local archive="$out_dir/liba830_pm4_static.a"
  local cabi_archive="$out_dir/liba830_pm4_cabi_host.a"
  mkdir -p "$out_dir"
  local need_rebuild=0
  if [ ! -f "$archive" ]; then
    need_rebuild=1
  elif "$ar" t "$archive" 2>/dev/null | grep -qxE 'pm4_a830_cabi\.o|gmem_a830\.o'; then
    need_rebuild=1
  else
    for src in \
      "$REPO_ROOT/abi/a830_surface_layout.h" \
      "$A830_PM4_DIR/include/a830_pm4/a830_contract.h" \
      "$A830_PM4_DIR/include/a830_pm4/a830_hw_regs.h" \
      "$A830_PM4_DIR/include/a830_pm4/a830_mtl_bridge.hpp" \
      "$A830_PM4_DIR/include/a830_pm4/a830_emit_dump.h" \
      "$A830_PM4_DIR/include/a830_pm4/pso_sds_a830.h" \
      "$A830_PM4_DIR/include/a830_pm4/a830_blit_ops.h" \
      "$A830_PM4_DIR/include/a830_pm4/render_pass_a830.h" \
      "$A830_PM4_DIR/src/a830_pm4_encoder_internal.h" \
      "$A830_PM4_DIR/src/a830_pm4_core.c" \
      "$A830_PM4_DIR/src/a830_pm4_a2d.c" \
      "$A830_PM4_DIR/src/a830_pm4_gmem.c" \
      "$A830_PM4_DIR/src/a830_pm4_3d.c" \
      "$A830_PM4_DIR/src/a830_pm4_compute.c" \
      "$A830_PM4_DIR/include/a830_pm4/layout_a830.h" \
      "$A830_PM4_DIR/src/descriptors_a830.cpp" \
      "$A830_PM4_DIR/src/pso_sds_a830.cpp" \
      "$A830_PM4_DIR/src/a830_blit_ops.cpp" \
      "$A830_PM4_DIR/src/render_pass_a830.cpp"; do
      if [ "$src" -nt "$archive" ]; then need_rebuild=1; break; fi
    done
  fi
  if [ "$mode" = "ios" ]; then
    rm -f "$out_dir/pm4_a830_cabi.o" "$cabi_archive"
  fi

  local need_cabi_rebuild=0
  if [ "$mode" = "host" ]; then
    if [ ! -f "$cabi_archive" ] || [ "$need_rebuild" = 1 ]; then
      need_cabi_rebuild=1
    else
      for src in \
        "$A830_PM4_DIR/include/a830_pm4/pm4_a830_cabi.h" \
        "$A830_PM4_DIR/a830_pm4_batch_builder.hpp" \
        "$A830_PM4_DIR/include/a830_pm4/a830_typed_batch.hpp" \
        "$A830_PM4_DIR/src/pm4_a830_cabi.cpp"; do
        if [ "$src" -nt "$cabi_archive" ]; then need_cabi_rebuild=1; break; fi
      done
    fi
  fi

  local c_flags=("${extra_flags[@]}" -std=c11 -O3 -fPIC -DNDEBUG -Wall -Wextra -Wno-unused-parameter
    -I"$A830_PM4_DIR/include")
  local cxx_flags=("${extra_flags[@]}" -std=c++20 -O3 -fPIC -DNDEBUG -Wall -Wextra -Wno-unused-parameter
    -I"$REPO_ROOT/abi" -I"$A830_PM4_DIR/include")

  if [ "$need_rebuild" = 0 ]; then
    echo "    Reusing cached ${archive#$REPO_ROOT/}"
  else
    echo "    Compiling pure C/C++20 Gen8 pm4-a830 (${mode}, ZERO Rust, NO pm4_a830_cabi)..."
    local pids=()
    "$cc"  "${c_flags[@]}"   -c "$A830_PM4_DIR/src/a830_pm4_core.c"    -o "$out_dir/a830_pm4_core.o" & pids+=("$!")
    "$cc"  "${c_flags[@]}"   -c "$A830_PM4_DIR/src/a830_pm4_a2d.c"     -o "$out_dir/a830_pm4_a2d.o" & pids+=("$!")
    "$cc"  "${c_flags[@]}"   -c "$A830_PM4_DIR/src/a830_pm4_gmem.c"    -o "$out_dir/a830_pm4_gmem.o" & pids+=("$!")
    "$cc"  "${c_flags[@]}"   -c "$A830_PM4_DIR/src/a830_pm4_3d.c"      -o "$out_dir/a830_pm4_3d.o" & pids+=("$!")
    "$cc"  "${c_flags[@]}"   -c "$A830_PM4_DIR/src/a830_pm4_compute.c" -o "$out_dir/a830_pm4_compute.o" & pids+=("$!")
    "$cxx" "${cxx_flags[@]}" -c "$A830_PM4_DIR/src/descriptors_a830.cpp"             -o "$out_dir/descriptors_a830.o" & pids+=("$!")
    "$cxx" "${cxx_flags[@]}" -c "$A830_PM4_DIR/src/pso_sds_a830.cpp"                 -o "$out_dir/pso_sds_a830.o" & pids+=("$!")
    "$cxx" "${cxx_flags[@]}" -c "$A830_PM4_DIR/src/a830_blit_ops.cpp"                -o "$out_dir/a830_blit_ops.o" & pids+=("$!")
    "$cxx" "${cxx_flags[@]}" -c "$A830_PM4_DIR/src/render_pass_a830.cpp"             -o "$out_dir/render_pass_a830.o" & pids+=("$!")

    local rc=0
    for p in "${pids[@]}"; do wait "$p" || rc=1; done
    [ "$rc" = 0 ] || { echo "ERROR: a830_pm4 ${mode} compilation failed!" >&2; exit 1; }

    rm -f "$out_dir/gmem_a830.o" "$archive"
    "$ar" rcs "$archive" \
      "$out_dir/a830_pm4_core.o" "$out_dir/a830_pm4_a2d.o" \
      "$out_dir/a830_pm4_gmem.o" "$out_dir/a830_pm4_3d.o" \
      "$out_dir/a830_pm4_compute.o" \
      "$out_dir/descriptors_a830.o" \
      "$out_dir/pso_sds_a830.o" "$out_dir/a830_blit_ops.o" \
      "$out_dir/render_pass_a830.o"
    ls -lh "$archive"
  fi

  if [ "$mode" = "host" ]; then
    if [ "$need_cabi_rebuild" = 0 ]; then
      echo "    Reusing cached ${cabi_archive#$REPO_ROOT/}"
    else
      echo "    Compiling host-only pm4_a830_cabi -> liba830_pm4_cabi_host.a..."
      "$cxx" "${cxx_flags[@]}" -c "$A830_PM4_DIR/src/pm4_a830_cabi.cpp" -o "$out_dir/pm4_a830_cabi.o"
      rm -f "$cabi_archive"
      "$ar" rcs "$cabi_archive" "$out_dir/pm4_a830_cabi.o"
      ls -lh "$cabi_archive"
    fi
  fi
}

echo "==> [1/5] Ensuring pure static Mesa ${MESA_REF} ir3 + nir archives..."
if [ "$SKIP_HOST" = 0 ] && [ ! -f "$REPO_ROOT/build/mesa-ir3-host/lib/liba830_ir3_static.a" ]; then
  "$REPO_ROOT/scripts/build-mesa-ir3-ios.sh" --target host --mesa-ref "$MESA_REF" --out "$REPO_ROOT/build/mesa-ir3-host"
fi
if [ ! -f "$REPO_ROOT/build/mesa-ir3-ios-arm64e/lib/liba830_ir3_static.a" ]; then
  "$REPO_ROOT/scripts/build-mesa-ir3-ios.sh" --target ios-arm64e --mesa-ref "$MESA_REF" --out "$REPO_ROOT/build/mesa-ir3-ios-arm64e"
else
  echo "    Reusing cached build/mesa-ir3-ios-arm64e/lib/liba830_ir3_static.a"
fi

mkdir -p "$OUT_DIR"

if [ "$SKIP_HOST" = 0 ]; then
  echo "==> [2/5] Building & running Host Linux Adreno 830v2 static ir3 + Gen8 a830_air + pm4-a830 tests..."
  build_a830_air_archive host clang++ llvm-ar \
    "$REPO_ROOT/build/mesa-ir3-host/mesa_ir3_cflags.txt" \
    "$REPO_ROOT/build/a830-air-host"
  build_nm_pm4_archive host clang clang++ llvm-ar \
    "$REPO_ROOT/build/a830-pm4-host" -DA830_PM4_HOST_TEST

  HOST_CFLAGS="$(tr '\n' ' ' < "$REPO_ROOT/build/mesa-ir3-host/mesa_ir3_cflags.txt")"
  clang -std=gnu11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers -Werror \
    -Icompiler/mesa-ir3 $HOST_CFLAGS \
    -c compiler/mesa-ir3/a830_ir3_mesa_bridge.c -o "$OUT_DIR/a830_ir3_mesa_bridge_host.o"
  clang -std=c11 -O2 -Wall -Wextra -Werror \
    -Icompiler/mesa-ir3 \
    -c compiler/mesa-ir3/a830_ir3_smoke_tool.c -o "$OUT_DIR/a830_ir3_smoke_tool_host.o"
  clang++ -std=c++20 -O2 -Wall -Wextra -Werror \
    -Iabi -Imetal/pm4 -I"$A830_AIR_DIR/include" -I"$A830_AIR_DIR/gen8/include" \
    -c tests/test_air_compiler_gen8.cpp -o "$OUT_DIR/test_air_compiler_gen8_host.o"
  clang++ -std=c++20 -O2 -Wall -Wextra -Werror \
    -Iabi -Imetal/pm4 -Imetal/bridge -I"$A830_AIR_DIR/include" \
    -I"$A830_PM4_DIR/include" \
    -c tests/test_pm4_encoder_a830.cpp -o "$OUT_DIR/test_pm4_encoder_a830_host.o"
  clang++ -std=c++20 -O2 -Wall -Wextra -Werror \
    -Iabi -Imetal/pm4 -Imetal/bridge -I"$A830_AIR_DIR/include" \
    -I"$A830_PM4_DIR/include" \
    -c tests/test_pm4_ubwc5_compositor.cpp -o "$OUT_DIR/test_pm4_ubwc5_compositor_host.o"
  clang++ -std=c++20 -O2 -Wall -Wextra -Werror \
    -Iabi -Imetal/pm4 -I"$A830_PM4_DIR/include" \
    -c tools/a830-emit-replay/replay_emit_dump.cpp -o "$OUT_DIR/replay_emit_dump_host.o"
  clang++ -std=c++20 -O2 -Wall -Wextra -Werror \
    -I"$A830_AIR_DIR/include" \
    -c tools/a830-air-stats/main.cpp -o "$OUT_DIR/a830_air_stats_host.o"

  clang++ -O2 -fuse-ld=lld \
    "$OUT_DIR/a830_ir3_mesa_bridge_host.o" \
    "$OUT_DIR/a830_ir3_smoke_tool_host.o" \
    "$REPO_ROOT/build/mesa-ir3-host/lib/liba830_ir3_static.a" \
    -lz -lm -lpthread \
    -o "$OUT_DIR/a830-ir3-smoke-host"
  clang++ -O2 -fuse-ld=lld \
    "$OUT_DIR/test_air_compiler_gen8_host.o" \
    "$REPO_ROOT/build/a830-air-host/liba830_air_static.a" \
    "$REPO_ROOT/build/mesa-ir3-host/lib/liba830_ir3_static.a" \
    -lz -lm -lpthread \
    -o "$OUT_DIR/test-air-compiler-gen8-host"
  clang++ -O2 -fuse-ld=lld \
    "$OUT_DIR/test_pm4_encoder_a830_host.o" \
    "$REPO_ROOT/build/a830-pm4-host/liba830_pm4_cabi_host.a" \
    "$REPO_ROOT/build/a830-pm4-host/liba830_pm4_static.a" \
    -lm -lpthread \
    -o "$OUT_DIR/test-pm4-encoder-a830-host"
  clang++ -O2 -fuse-ld=lld \
    "$OUT_DIR/test_pm4_ubwc5_compositor_host.o" \
    "$REPO_ROOT/build/a830-pm4-host/liba830_pm4_cabi_host.a" \
    "$REPO_ROOT/build/a830-pm4-host/liba830_pm4_static.a" \
    -lm -lpthread \
    -o "$OUT_DIR/test-pm4-ubwc5-compositor-host"
  clang++ -O2 -fuse-ld=lld \
    "$OUT_DIR/replay_emit_dump_host.o" \
    "$REPO_ROOT/build/a830-pm4-host/liba830_pm4_cabi_host.a" \
    "$REPO_ROOT/build/a830-pm4-host/liba830_pm4_static.a" \
    -lm -lpthread \
    -o "$OUT_DIR/a830-emit-replay-host"
  clang++ -O2 -fuse-ld=lld \
    "$OUT_DIR/a830_air_stats_host.o" \
    "$REPO_ROOT/build/a830-air-host/liba830_air_static.a" \
    "$REPO_ROOT/build/mesa-ir3-host/lib/liba830_ir3_static.a" \
    -lz -lm -lpthread \
    -o "$OUT_DIR/a830-air-stats-host"
  rm -f "$OUT_DIR"/*_host.o

  "$OUT_DIR/a830-ir3-smoke-host" | tee "$OUT_DIR/a830-smoke-disasm.txt"
  "$OUT_DIR/test-air-compiler-gen8-host"
  "$OUT_DIR/test-pm4-encoder-a830-host"
  "$OUT_DIR/test-pm4-ubwc5-compositor-host"
else
  echo "==> [2/5] Skipping Host Linux build (--skip-host)"
fi

echo "==> [3/5] Cross-compiling iOS arm64e probes & A830DirectMetal.bundle on Linux..."
IOS_CFLAGS="$(tr '\n' ' ' < "$REPO_ROOT/build/mesa-ir3-ios-arm64e/mesa_ir3_cflags.txt")"
IOS_BASE_FLAGS=(-target "arm64e-apple-ios${IOS_MIN_VER}" -isysroot "$IOS_SDK")
IOS_LINK_FLAGS=("${IOS_BASE_FLAGS[@]}" -fuse-ld=lld "--ld-path=$DARWIN_LLD")

build_a830_air_archive ios "$IOS_CXX" llvm-ar \
  "$REPO_ROOT/build/mesa-ir3-ios-arm64e/mesa_ir3_cflags.txt" \
  "$REPO_ROOT/build/a830-air-ios-arm64e" \
  "${IOS_BASE_FLAGS[@]}"
build_nm_pm4_archive ios "$IOS_CC" "$IOS_CXX" llvm-ar \
  "$REPO_ROOT/build/a830-pm4-ios-arm64e" \
  "${IOS_BASE_FLAGS[@]}"

"$IOS_CC" "${IOS_BASE_FLAGS[@]}" \
  -std=gnu11 -O2 -fPIC -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers -Werror \
  -Icompiler/mesa-ir3 $IOS_CFLAGS \
  -c compiler/mesa-ir3/a830_ir3_mesa_bridge.c -o "$OUT_DIR/a830_ir3_mesa_bridge_ios.o"
# 1) Standalone static ir3 smoke tool (arm64e)
"$IOS_CC" "${IOS_BASE_FLAGS[@]}" \
  -std=c11 -O2 -Wall -Wextra -Werror \
  -Icompiler/mesa-ir3 \
  -c compiler/mesa-ir3/a830_ir3_smoke_tool.c -o "$OUT_DIR/a830_ir3_smoke_tool_ios.o"
"$IOS_CXX" "${IOS_LINK_FLAGS[@]}" \
  "$OUT_DIR/a830_ir3_mesa_bridge_ios.o" \
  "$OUT_DIR/a830_ir3_smoke_tool_ios.o" \
  "$REPO_ROOT/build/mesa-ir3-ios-arm64e/lib/liba830_ir3_static.a" \
  -lz -lm \
  -o "$OUT_DIR/a830-ir3-smoke-arm64e"

# 2) On-device K90 silicon Compute probe (A830DirectService + static ir3 + A8XX CP_EXEC_CS)
"$IOS_CXX" "${IOS_BASE_FLAGS[@]}" \
  -std=c++20 -O2 -Wall -Wextra -Werror \
  -Iabi -Imetal/pm4 -Imetal/runtime -Icompiler/mesa-ir3 \
  -c bench/compute_ir3_probe_ios.cpp -o "$OUT_DIR/compute_ir3_probe_ios.o"
"$IOS_CXX" "${IOS_LINK_FLAGS[@]}" \
  "$OUT_DIR/a830_ir3_mesa_bridge_ios.o" \
  "$OUT_DIR/compute_ir3_probe_ios.o" \
  "$REPO_ROOT/build/mesa-ir3-ios-arm64e/lib/liba830_ir3_static.a" \
  -framework CoreFoundation -lz -lm \
  -o "$OUT_DIR/a830-compute-probe-arm64e"

# 3) Native iOS 26 arm64e Metal Plugin Bundle: A830DirectMetal.bundle
mkdir -p "$OUT_DIR/A830DirectMetal.bundle"
cp metal/bundle/Info.plist "$OUT_DIR/A830DirectMetal.bundle/Info.plist"
BUNDLE_OBJ_DIR="$OUT_DIR/bundle_obj"
rm -rf "$BUNDLE_OBJ_DIR"
mkdir -p "$BUNDLE_OBJ_DIR"
BUNDLE_SOURCES=(
  A830MetalDiagnostics.mm
  A830MetalSupport.mm
  A830MetalResources.mm
  A830TextureBacking.mm
  A830MetalTexture.mm
  A830MetalCommandQueue.mm
  A830MetalCommandBuffer.mm
  A830MetalComputeEncoder.mm
  A830MetalBlitEncoder.mm
  A830MetalRenderEncoder.mm
  A830MetalFunctionSpecialization.mm
  A830MetalStitching.mm
  A830MetalPipelines.mm
  A830MetalDevice.mm
)
BUNDLE_OBJS=()
BUNDLE_PIDS=()
for SRC_NAME in "${BUNDLE_SOURCES[@]}"; do
  OBJ_PATH="$BUNDLE_OBJ_DIR/${SRC_NAME%.mm}.o"
  BUNDLE_OBJS+=("$OBJ_PATH")
  "$IOS_CXX" "${IOS_BASE_FLAGS[@]}" \
    -x objective-c++ -fobjc-arc -std=c++20 -O3 -fPIC -Wall -Wextra -Wno-unused-parameter -Werror \
    -Iabi -Imetal/pm4 -Imetal/bridge -Imetal/runtime -Icompiler/mesa-ir3 \
    -I"$A830_AIR_DIR/include" -I"$A830_AIR_DIR/gen8/include" \
    -I"$A830_PM4_DIR/include" \
    -c "metal/bundle/$SRC_NAME" -o "$OBJ_PATH" &
  BUNDLE_PIDS+=("$!")
done
BUNDLE_RC=0
for PID in "${BUNDLE_PIDS[@]}"; do
  wait "$PID" || BUNDLE_RC=1
done
if [ "$BUNDLE_RC" -ne 0 ]; then
  echo "ERROR: A830DirectMetal bundle .mm compilation failed!" >&2
  rm -rf "$BUNDLE_OBJ_DIR"
  exit 1
fi
"$IOS_CXX" "${IOS_LINK_FLAGS[@]}" \
  -bundle -fobjc-arc \
  "${BUNDLE_OBJS[@]}" \
  "$OUT_DIR/a830_ir3_mesa_bridge_ios.o" \
  "$REPO_ROOT/build/a830-air-ios-arm64e/liba830_air_static.a" \
  "$REPO_ROOT/build/a830-pm4-ios-arm64e/liba830_pm4_static.a" \
  "$REPO_ROOT/build/mesa-ir3-ios-arm64e/lib/liba830_ir3_static.a" \
  -framework Foundation -framework CoreFoundation -framework Metal -framework IOSurface \
  -lz -lm \
  -Wl,-U,_OBJC_CLASS_\$__MTLObjectWithLabel -Wl,-U,_OBJC_METACLASS_\$__MTLObjectWithLabel \
  -Wl,-U,_OBJC_CLASS_\$__MTLDevice -Wl,-U,_OBJC_METACLASS_\$__MTLDevice \
  -Wl,-U,_OBJC_CLASS_\$__MTLResource -Wl,-U,_OBJC_METACLASS_\$__MTLResource \
  -Wl,-U,_OBJC_CLASS_\$__MTLCommandQueue -Wl,-U,_OBJC_METACLASS_\$__MTLCommandQueue \
  -Wl,-U,_OBJC_CLASS_\$__MTLCommandBuffer -Wl,-U,_OBJC_METACLASS_\$__MTLCommandBuffer \
  -Wl,-U,_OBJC_CLASS_\$__MTLCommandEncoder -Wl,-U,_OBJC_METACLASS_\$__MTLCommandEncoder \
  -Wl,-U,_OBJC_CLASS_\$__MTLComputePipelineState -Wl,-U,_OBJC_METACLASS_\$__MTLComputePipelineState \
  -Wl,-U,_OBJC_CLASS_\$__MTLRenderPipelineState -Wl,-U,_OBJC_METACLASS_\$__MTLRenderPipelineState \
  -Wl,-U,_OBJC_CLASS_\$__MTLSamplerState -Wl,-U,_OBJC_METACLASS_\$__MTLSamplerState \
  -Wl,-U,_OBJC_CLASS_\$__MTLDepthStencilState -Wl,-U,_OBJC_METACLASS_\$__MTLDepthStencilState \
  -o "$OUT_DIR/A830DirectMetal.bundle/A830DirectMetal"

# 4) On-device Metal Bundle Verification Probe (arm64e)
"$IOS_CXX" "${IOS_BASE_FLAGS[@]}" \
  -x objective-c++ -fobjc-arc -std=c++20 -O2 -Wall -Wextra -Werror \
  -c bench/metal_bundle_probe_ios.mm -o "$OUT_DIR/metal_bundle_probe_ios.o"
"$IOS_CXX" "${IOS_LINK_FLAGS[@]}" \
  -fobjc-arc \
  "$OUT_DIR/metal_bundle_probe_ios.o" \
  -framework Foundation -framework CoreFoundation -framework Metal -framework IOSurface \
  -o "$OUT_DIR/a830-metal-bundle-probe-arm64e"

# 5) Phase 4 Real Apple QuartzCore 120Hz A/B Probe (arm64e)
"$IOS_CXX" "${IOS_BASE_FLAGS[@]}" \
  -x objective-c++ -fobjc-arc -std=c++20 -O2 -Wall -Wextra -Werror \
  -c bench/quartzcore_120hz_probe_ios.mm -o "$OUT_DIR/quartzcore_120hz_probe_ios.o"
"$IOS_CXX" "${IOS_LINK_FLAGS[@]}" \
  -fobjc-arc \
  "$OUT_DIR/quartzcore_120hz_probe_ios.o" \
  -framework Foundation -framework CoreFoundation -framework CoreGraphics -framework QuartzCore -framework Metal -framework IOSurface \
  -o "$OUT_DIR/a830-quartzcore-120hz-probe-arm64e"

# 6) Phase 7 Deterministic 23-Test Pixel + UBWC5 + 47-Pass Compositor Regression Gate (arm64e)
"$IOS_CXX" "${IOS_BASE_FLAGS[@]}" \
  -x objective-c++ -fobjc-arc -std=c++20 -O2 -Wall -Wextra -Werror \
  -c bench/a830_pixel_regression_ios.mm -o "$OUT_DIR/a830_pixel_regression_ios.o"
"$IOS_CXX" "${IOS_LINK_FLAGS[@]}" \
  -fobjc-arc \
  "$OUT_DIR/a830_pixel_regression_ios.o" \
  -framework Foundation -framework CoreFoundation -framework Metal -framework IOSurface \
  -o "$OUT_DIR/a830-pixel-regression-arm64e"

# 7) Buttonless Remote USB Live Scanout Screenshot Tool (UBWC5 GPU A2D + Linear fb_snapshot, arm64e)
"$IOS_CXX" "${IOS_BASE_FLAGS[@]}" \
  -x objective-c++ -fobjc-arc -std=c++20 -O2 -Wall -Wextra -Werror \
  -c tools/a830-screenshot/a830_screenshot_ios.mm -o "$OUT_DIR/a830_screenshot_ios.o"
"$IOS_CXX" "${IOS_LINK_FLAGS[@]}" \
  -fobjc-arc \
  "$OUT_DIR/a830_screenshot_ios.o" \
  -framework Foundation -framework CoreFoundation -framework Metal -framework IOSurface -lz \
  -o "$OUT_DIR/a830-screenshot-arm64e"

# 8) Ported NativeMetal_SM8750 7-scenario GPU correctness & latency benchmark (arm64e)
"$IOS_CXX" "${IOS_BASE_FLAGS[@]}" \
  -x objective-c++ -fobjc-arc -std=c++20 -O2 -Wall -Wextra -Werror \
  -c tools/a830-gpubench/a830_gpubench.mm -o "$OUT_DIR/a830_gpubench_ios.o"
"$IOS_CXX" "${IOS_LINK_FLAGS[@]}" \
  -fobjc-arc \
  "$OUT_DIR/a830_gpubench_ios.o" \
  -framework Foundation -framework CoreFoundation -framework Metal -framework IOSurface \
  -o "$OUT_DIR/a830-gpubench-arm64e"

rm -f "$OUT_DIR"/*.o
rm -rf "$OUT_DIR/bundle_obj"

echo "==> [4/5] Applying 4 KiB ad-hoc Mach-O code signatures & GPU-002 hard gates..."
if grep -rnE "@try|@catch|@finally" metal/ bench/*.mm tools/ compiler/; then
  echo "ERROR: Forbidden ObjC exception construct (@try/@catch/@finally) detected!" >&2
  exit 1
fi

for BIN in \
  "$OUT_DIR/a830-ir3-smoke-arm64e" \
  "$OUT_DIR/a830-compute-probe-arm64e" \
  "$OUT_DIR/A830DirectMetal.bundle/A830DirectMetal" \
  "$OUT_DIR/a830-metal-bundle-probe-arm64e" \
  "$OUT_DIR/a830-quartzcore-120hz-probe-arm64e" \
  "$OUT_DIR/a830-pixel-regression-arm64e" \
  "$OUT_DIR/a830-screenshot-arm64e" \
  "$OUT_DIR/a830-gpubench-arm64e"; do
  if [ "$BIN" = "$OUT_DIR/A830DirectMetal.bundle/A830DirectMetal" ]; then
    chmod 0755 "$OUT_DIR/A830DirectMetal.bundle" "$BIN"
    chmod 0644 "$OUT_DIR/A830DirectMetal.bundle/Info.plist"
    python3 "$SIGN" --cdhash --identifier "com.a830direct.metal" \
      --info-plist "$OUT_DIR/A830DirectMetal.bundle/Info.plist" "$BIN"
    chmod 0755 "$BIN"
    python3 "$SIGN" --verify --info-plist "$OUT_DIR/A830DirectMetal.bundle/Info.plist" "$BIN"
    if CAPI_HITS="$(llvm-nm "$BIN" 2>/dev/null | grep -E 'a830_pm4_emit_(typed_batch|records|fence_direct)' || true)"; [ -n "$CAPI_HITS" ]; then
      echo "ERROR: Forbidden legacy CABI emitter symbol(s) found in $BIN:" >&2
      echo "$CAPI_HITS" >&2
      exit 1
    fi
    if llvm-ar t "$REPO_ROOT/build/a830-pm4-ios-arm64e/liba830_pm4_static.a" | grep -qx 'pm4_a830_cabi.o'; then
      echo "ERROR: pm4_a830_cabi.o must not be present in production liba830_pm4_static.a!" >&2
      exit 1
    fi
    echo "    [PASS] A830DirectMetal: 0 legacy a830_pm4_emit_(typed_batch|records|fence_direct) symbols"
  else
    chmod 0755 "$BIN"
    python3 "$SIGN" --cdhash --identifier "$(basename "$BIN")" "$BIN"
    chmod 0755 "$BIN"
    python3 "$SIGN" --verify "$BIN"
  fi
  file "$BIN"
  "$OTOOL" -L "$BIN"
  if "$OTOOL" -L "$BIN" | grep -iE "llvm|gallium|vulkan|annibaleair"; then
    echo "ERROR: Forbidden dynamic dependency detected in $BIN!" >&2
    exit 1
  fi
  if ! DISASM="$(llvm-objdump -d "$BIN")"; then
    echo "ERROR: llvm-objdump failed on $BIN (CTR_COUNT gate cannot run)!" >&2
    exit 1
  fi
  if CTR_HITS="$(grep -i "ctr_el0" <<< "$DISASM" || true)"; [ -n "$CTR_HITS" ]; then
    echo "ERROR: Forbidden EL0 ctr_el0 instruction in $BIN:" >&2
    echo "$CTR_HITS" >&2
    exit 1
  fi
done

echo "==> [5/5] Summary:"
ls -lh "$REPO_ROOT/build/a830-pm4-ios-arm64e/liba830_pm4_static.a"
stat -c '    liba830_pm4_static.a (ios-arm64e): %s bytes' "$REPO_ROOT/build/a830-pm4-ios-arm64e/liba830_pm4_static.a"
ls -lh "$OUT_DIR" "$OUT_DIR/A830DirectMetal.bundle"
echo "PASS: Full local Linux M2 arm64e build & hard gates (0 forbidden dylibs, 0 @try, 0 legacy CABI syms, CTR_COUNT=0)!"
