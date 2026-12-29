#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# build-mesa-ir3-ios.sh -- Pure static compiler-only build of Mesa freedreno ir3
# (`libfreedreno_ir3.a` + `libnir.a` + `libmesa_util.a` + `libir3encode.a` +
#  `libir3decode.a` + `libfreedreno_common.a`) for A830Direct.
#
# Design invariants (AGENTS.md):
#   - ZERO Mesa Gallium (`-Dgallium-drivers=`)
#   - ZERO Vulkan / Turnip (`-Dvulkan-drivers=`)
#   - ZERO OpenGL / GLES / EGL / GLX
#   - ZERO libLLVM (`-Dllvm=disabled`)
#   - ZERO dynamic library dependencies beyond iOS libSystem + libz
#
# Usage:
#   ./scripts/build-mesa-ir3-ios.sh --target ios-arm64e --out build/mesa-ir3-ios-arm64e
#   ./scripts/build-mesa-ir3-ios.sh --target host       --out build/mesa-ir3-host
set -euo pipefail

MESA_REPO="${MESA_REPO:-https://gitlab.freedesktop.org/mesa/mesa.git}"
MESA_REF="${MESA_REF:-mesa-26.3.3}"
TARGET="ios-arm64e"
OUT_DIR=""
WORK_DIR=""
IOS_MIN_VER="${IOS_MIN_VER:-17.0}"

while [ $# -gt 0 ]; do
  case "$1" in
    --target)    TARGET="$2"; shift 2 ;;
    --out)       OUT_DIR="$2"; shift 2 ;;
    --work)      WORK_DIR="$2"; shift 2 ;;
    --mesa-ref)  MESA_REF="$2"; shift 2 ;;
    --mesa-repo) MESA_REPO="$2"; shift 2 ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

if [ -z "$OUT_DIR" ]; then
  OUT_DIR="$(pwd)/build/mesa-ir3-${TARGET}"
fi
if [ -z "$WORK_DIR" ]; then
  WORK_DIR="$(pwd)/build/mesa-work-${TARGET}"
fi

mkdir -p "$OUT_DIR" "$WORK_DIR"
OUT_DIR="$(cd "$OUT_DIR" && pwd)"
WORK_DIR="$(cd "$WORK_DIR" && pwd)"
MESA_SRC="${MESA_SRC:-$WORK_DIR/mesa-src}"
MESA_BUILD="$WORK_DIR/build"

echo "[a830-ir3] target=${TARGET} mesa_ref=${MESA_REF}"
echo "[a830-ir3] work=${WORK_DIR} out=${OUT_DIR}"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
MESA_PATCH_DIR="${MESA_PATCH_DIR:-$REPO_ROOT/patches/mesa}"

if [ ! -d "$MESA_SRC/.git" ]; then
  echo "[a830-ir3] cloning Mesa ${MESA_REF} (shallow)..."
  git clone --depth 1 --branch "$MESA_REF" "$MESA_REPO" "$MESA_SRC"
else
  echo "[a830-ir3] reusing Mesa source at $MESA_SRC ($(git -C "$MESA_SRC" rev-parse --short HEAD))"
fi

# Apply A830Direct Darwin + Adreno 830v2 Gen8 errata patches idempotently.
if [ -d "$MESA_PATCH_DIR" ]; then
  for p in "$MESA_PATCH_DIR"/*.patch; do
    [ -f "$p" ] || continue
    if git -C "$MESA_SRC" apply --reverse --check "$p" >/dev/null 2>&1; then
      echo "[a830-ir3] patch already applied: $(basename "$p")"
    else
      echo "[a830-ir3] applying patch: $(basename "$p")"
      git -C "$MESA_SRC" apply "$p"
    fi
  done
fi

COMMON_MESON_ARGS=(
  -Dplatforms=
  -Dgallium-drivers=
  -Dvulkan-drivers=
  -Dtools=freedreno
  -Dglx=disabled
  -Degl=disabled
  -Dopengl=false
  -Dgles1=disabled
  -Dgles2=disabled
  -Dllvm=disabled
  -Dshared-llvm=disabled
  -Dlibunwind=disabled
  -Dzstd=disabled
  -Dxmlconfig=disabled
  -Dexpat=disabled
  -Dshader-cache=disabled
  -Dperfetto=false
  -Dvalgrind=disabled
  -Dbuild-tests=false
  -Ddefault_library=static
  -Dbuildtype=release
  -Db_ndebug=if-release
)

EXTRA_MESON_ARGS=()

if [ "$TARGET" = "ios-arm64e" ] || [ "$TARGET" = "ios-arm64" ]; then
  ARCH="${TARGET#ios-}"
  HOST_OS="$(uname -s)"
  if [ "$HOST_OS" = "Darwin" ]; then
    IOS_SDK="${IOS_SDK:-$(xcrun --sdk iphoneos --show-sdk-path)}"
    IOS_CC="${IOS_CC:-$(xcrun --sdk iphoneos --find clang)}"
    IOS_CXX="${IOS_CXX:-$(xcrun --sdk iphoneos --find clang++)}"
    IOS_AR="${IOS_AR:-$(xcrun --sdk iphoneos --find ar)}"
    IOS_STRIP="${IOS_STRIP:-$(xcrun --sdk iphoneos --find strip)}"
    IOS_TRIPLE_FLAGS="'-arch', '${ARCH}', '-isysroot', '${IOS_SDK}', '-mios-version-min=${IOS_MIN_VER}'"
    IOS_LINK_EXTRA=""
  else
    TOOLCHAIN="${UNIXNU_TOOLCHAIN:-/opt/unixnu-linux}"
    IOS_SDK="${IOS_SDK:-$TOOLCHAIN/SDKs/iPhoneOS.sdk}"
    IOS_CC="${IOS_CC:-$TOOLCHAIN/llvm/bin/clang}"
    IOS_CXX="${IOS_CXX:-$TOOLCHAIN/llvm/bin/clang++}"
    IOS_AR="${IOS_AR:-$(command -v llvm-ar 2>/dev/null || echo "$TOOLCHAIN/CommandLineTools/usr/bin/ar")}"
    IOS_STRIP="${IOS_STRIP:-$TOOLCHAIN/CommandLineTools/usr/bin/strip}"
    IOS_LLD="${DARWIN_LLD:-$(command -v ld64.lld-24 2>/dev/null || ([ -x "$TOOLCHAIN/bin/ld64.lld-24" ] && echo "$TOOLCHAIN/bin/ld64.lld-24") || command -v ld64.lld-23 2>/dev/null || command -v ld64.lld 2>/dev/null || true)}"
    if [ ! -d "$IOS_SDK/System/Library/Frameworks" ]; then
      echo "ERROR: Missing iPhoneOS SDK at IOS_SDK=$IOS_SDK" >&2
      exit 1
    fi
    if [ -z "$IOS_LLD" ] || [ ! -x "$IOS_LLD" ]; then
      echo "ERROR: Missing arm64e-capable ld64.lld (install lld-22 or set DARWIN_LLD)" >&2
      exit 1
    fi
    IOS_TRIPLE_FLAGS="'-target', '${ARCH}-apple-ios${IOS_MIN_VER}', '-isysroot', '${IOS_SDK}'"
    IOS_LINK_EXTRA=", '-fuse-ld=lld', '--ld-path=${IOS_LLD}'"

    # /opt/unixnu-linux/llvm/bin/clang has default triple 'unknown', so Meson's
    # initial preprocessor probe needs a wrapper that always injects -target.
    WRAP_CC="$WORK_DIR/ios-${ARCH}-cc"
    WRAP_CXX="$WORK_DIR/ios-${ARCH}-cxx"
    cat > "$WRAP_CC" <<WEOF
#!/bin/sh
case " \$* " in
  *" -c "*|*" -S "*|*" -E "*|*" -fsyntax-only "*|*" -M "*|*" -MM "*|*" --version "*|*" -dumpmachine "*|*" -dumpversion "*|*" -print-"*)
    exec '${IOS_CC}' -target '${ARCH}-apple-ios${IOS_MIN_VER}' -isysroot '${IOS_SDK}' "\$@" ;;
  *)
    exec '${IOS_CC}' -target '${ARCH}-apple-ios${IOS_MIN_VER}' -isysroot '${IOS_SDK}' -fuse-ld=lld --ld-path='${IOS_LLD}' "\$@" ;;
esac
WEOF
    cat > "$WRAP_CXX" <<WEOF
#!/bin/sh
case " \$* " in
  *" -c "*|*" -S "*|*" -E "*|*" -fsyntax-only "*|*" -M "*|*" -MM "*|*" --version "*|*" -dumpmachine "*|*" -dumpversion "*|*" -print-"*)
    exec '${IOS_CXX}' -target '${ARCH}-apple-ios${IOS_MIN_VER}' -isysroot '${IOS_SDK}' "\$@" ;;
  *)
    exec '${IOS_CXX}' -target '${ARCH}-apple-ios${IOS_MIN_VER}' -isysroot '${IOS_SDK}' -fuse-ld=lld --ld-path='${IOS_LLD}' "\$@" ;;
esac
WEOF
    chmod +x "$WRAP_CC" "$WRAP_CXX"
    IOS_CC="$WRAP_CC"
    IOS_CXX="$WRAP_CXX"
  fi
  echo "[a830-ir3] iPhoneOS SDK: $IOS_SDK (host=$HOST_OS arch=$ARCH min=$IOS_MIN_VER)"

  # Synthetic zlib.pc pointing strictly at Apple iPhoneOS SDK libz so pkg-config
  # never leaks host libraries into the iOS cross-build.
  PC_DIR="$WORK_DIR/ios-pkgconfig"
  mkdir -p "$PC_DIR"
  cat > "$PC_DIR/zlib.pc" <<EOF
prefix=${IOS_SDK}/usr
includedir=${IOS_SDK}/usr/include
libdir=${IOS_SDK}/usr/lib

Name: zlib
Description: Apple iPhoneOS SDK zlib
Version: 1.2.12
Libs: -lz
Cflags:
EOF

  CROSS_FILE="$WORK_DIR/ios-${ARCH}.cross"
  cat > "$CROSS_FILE" <<EOF
[binaries]
c = '${IOS_CC}'
cpp = '${IOS_CXX}'
objc = '${IOS_CC}'
objcpp = '${IOS_CXX}'
ar = '${IOS_AR}'
strip = '${IOS_STRIP}'
pkgconfig = 'pkg-config'

[built-in options]
c_args = [${IOS_TRIPLE_FLAGS}, '-fPIC', '-Wno-deprecated-declarations']
cpp_args = [${IOS_TRIPLE_FLAGS}, '-fPIC', '-Wno-deprecated-declarations']
objc_args = [${IOS_TRIPLE_FLAGS}, '-fPIC', '-Wno-deprecated-declarations']
objcpp_args = [${IOS_TRIPLE_FLAGS}, '-fPIC', '-Wno-deprecated-declarations']
c_link_args = [${IOS_TRIPLE_FLAGS}${IOS_LINK_EXTRA}]
cpp_link_args = [${IOS_TRIPLE_FLAGS}${IOS_LINK_EXTRA}]
objc_link_args = [${IOS_TRIPLE_FLAGS}${IOS_LINK_EXTRA}]
objcpp_link_args = [${IOS_TRIPLE_FLAGS}${IOS_LINK_EXTRA}]

[properties]
sys_root = '${IOS_SDK}'
pkg_config_libdir = '${PC_DIR}'
needs_exe_wrapper = true

[host_machine]
system = 'darwin'
cpu_family = 'aarch64'
cpu = '${ARCH}'
endian = 'little'
EOF

  EXTRA_MESON_ARGS+=(--cross-file "$CROSS_FILE")
  export PKG_CONFIG_LIBDIR="$PC_DIR"
  export PKG_CONFIG_PATH="$PC_DIR"
elif [ "$TARGET" = "host" ]; then
  EXTRA_MESON_ARGS+=(
    -Dc_args="-fPIC -Wno-deprecated-declarations"
    -Dcpp_args="-fPIC -Wno-deprecated-declarations"
  )
else
  echo "Unsupported --target: $TARGET (expected ios-arm64e, ios-arm64, or host)" >&2
  exit 2
fi

if [ ! -f "$MESA_BUILD/build.ninja" ]; then
  echo "[a830-ir3] running meson setup..."
  meson setup "$MESA_BUILD" "$MESA_SRC" "${COMMON_MESON_ARGS[@]}" "${EXTRA_MESON_ARGS[@]}"
else
  echo "[a830-ir3] reusing existing Meson build dir $MESA_BUILD"
fi

# Discover the EXACT transitive static library targets for pure compiler-only ir3 + nir + util
# via `meson introspect --targets` (NEVER pulls Gallium, Vulkan, DRM, or LLVM).
TARGETS_FILE="$WORK_DIR/ir3_ninja_targets.txt"
python3 - "$MESA_BUILD" "$TARGETS_FILE" <<'PY'
import json, os, subprocess, sys

build_dir = os.path.abspath(sys.argv[1])
out_path = sys.argv[2]

targets = json.loads(subprocess.check_output(["meson", "introspect", "--targets", build_dir], text=True))

by_id = {t["id"]: t for t in targets}
by_name = {}
for t in targets:
    by_name.setdefault(t["name"], []).append(t)

# Seed roots: pure freedreno_ir3 + nir + mesa_util static libraries
roots = [
    "freedreno_ir3",
    "ir3encode",
    "ir3decode",
    "freedreno_common",
    "nir",
    "compiler",
    "mesa_util",
    "mesa_util_c11",
    "isaspec",
]

forbidden_fragments = ("gallium", "vulkan", "turnip", "llvm", "glapi", "mesa_classic", "dri", "egl", "glx")

selected = {}
queue = []

for r in roots:
    for t in by_name.get(r, []):
        if t["type"] == "static library":
            queue.append(t["id"])

# Also scan target_sources / filename relationships for transitive static archives
# Meson doesn't expose raw link_with IDs directly in --targets, so also grab small
# util/compiler/freedreno static helper libraries (blake3, nir_opt_algebraic*, format, etc.)
helper_prefixes = (
    "src/util/",
    "src/c11/",
    "src/compiler/",
    "src/freedreno/common/",
    "src/freedreno/isa/",
    "src/freedreno/ir3/",
    "src/freedreno/registers/",
)
skip_names = {
    "xmlconfig",
    "mesa_util_clflush",
    "mesa_util_clflushopt",
    "mesa_util_simd",
    "freedreno_ir2",
    "freedreno_fdl",
    "freedreno_perfcntrs",
    "freedreno_drm",
    "freedreno_rnn",
    "glsl",
    "glsl_standalone",
    "spirv",
    "vtn",
    "clc",
}

for t in targets:
    if t["type"] != "static library":
        continue
    name = t["name"]
    if name in skip_names or "test" in name or "xmlconfig" in name:
        continue
    if any(f in name.lower() for f in forbidden_fragments):
        continue
    rels = [os.path.relpath(fn, build_dir) for fn in t.get("filename", [])]
    if any(rel.startswith(helper_prefixes) for rel in rels):
        # Skip GLSL/SPIR-V/CLC subdirs inside src/compiler
        if any(rel.startswith(("src/compiler/glsl/", "src/compiler/spirv/", "src/compiler/clc/", "src/compiler/ptc/")) for rel in rels):
            continue
        selected[t["id"]] = rels[0]

# Ensure all mandatory roots are present
for req in ("freedreno_ir3", "ir3encode", "ir3decode", "freedreno_common", "nir", "compiler", "mesa_util"):
    if not any(by_id[tid]["name"] == req for tid in selected):
        raise SystemExit(f"ERROR: mandatory Mesa static library '{req}' not found in Meson targets!")

ordered = sorted(set(selected.values()))
with open(out_path, "w") as f:
    for rel in ordered:
        f.write(rel + "\n")

print("[a830-ir3] selected static targets:")
for rel in ordered:
    print("  -", rel)
PY

NINJA_TARGETS=()
while IFS= read -r line; do
  [ -n "$line" ] && NINJA_TARGETS+=("$line")
done < "$TARGETS_FILE"

echo "[a830-ir3] building ${#NINJA_TARGETS[@]} pure compiler static libraries with ninja..."
ninja -C "$MESA_BUILD" "${NINJA_TARGETS[@]}"

mkdir -p "$OUT_DIR/lib" "$OUT_DIR/include"

ABS_LIBS=()
for rel in "${NINJA_TARGETS[@]}"; do
  ABS_LIBS+=("$MESA_BUILD/$rel")
done

MERGED_LIB="$OUT_DIR/lib/liba830_ir3_static.a"
if [ "$(uname -s)" = "Darwin" ]; then
  echo "[a830-ir3] merging static archives with xcrun libtool -static -> $MERGED_LIB"
  xcrun libtool -static -o "$MERGED_LIB" "${ABS_LIBS[@]}"
elif [[ "$TARGET" == ios-* ]] && command -v llvm-ar >/dev/null 2>&1; then
  echo "[a830-ir3] merging Mach-O static archives with llvm-ar --format=darwin -> $MERGED_LIB"
  rm -f "$MERGED_LIB"
  MRI="$WORK_DIR/merge.mri"
  {
    echo "CREATE $MERGED_LIB"
    for lib in "${ABS_LIBS[@]}"; do
      echo "ADDLIB $lib"
    done
    echo "SAVE"
    echo "END"
  } > "$MRI"
  llvm-ar --format=darwin -M < "$MRI"
else
  echo "[a830-ir3] merging static archives with ar MRI -> $MERGED_LIB"
  rm -f "$MERGED_LIB"
  MRI="$WORK_DIR/merge.mri"
  {
    echo "CREATE $MERGED_LIB"
    for lib in "${ABS_LIBS[@]}"; do
      echo "ADDLIB $lib"
    done
    echo "SAVE"
    echo "END"
  } > "$MRI"
  ar -M < "$MRI"
  ranlib "$MERGED_LIB"
fi

# Strict zero-Gallium / zero-Vulkan / zero-LLVM audit
echo "[a830-ir3] auditing $MERGED_LIB for forbidden Gallium/Vulkan/LLVM objects..."
AR_LIST_TOOL="ar"
if [[ "$TARGET" == ios-* ]] && command -v llvm-ar >/dev/null 2>&1; then
  AR_LIST_TOOL="llvm-ar"
fi
BAD_OBJS="$("$AR_LIST_TOOL" -t "$MERGED_LIB" | grep -iE "gallium|pipe_context|fd6_|turnip|tu_|vulkan|llvm" || true)"
if [ -n "$BAD_OBJS" ]; then
  echo "ERROR: forbidden objects leaked into $MERGED_LIB:" >&2
  echo "$BAD_OBJS" >&2
  exit 1
fi
echo "[a830-ir3] PASS: 0 Gallium / 0 Vulkan / 0 LLVM objects in $MERGED_LIB ($(du -h "$MERGED_LIB" | awk '{print $1}'))"

# Export minimal source + generated headers needed by compiler/mesa-ir3/a830_ir3_mesa_bridge.c
# and compiler/air2nir/ (keeping Mesa include directory structure intact).
python3 - "$MESA_SRC" "$MESA_BUILD" "$OUT_DIR/include" <<'PY'
import os, shutil, sys

src_root, build_root, dst_inc = sys.argv[1:4]

def copy_headers(base_dir, subdirs, dst_base):
    for sub in subdirs:
        sdir = os.path.join(base_dir, sub)
        if not os.path.isdir(sdir):
            continue
        for root, _, files in os.walk(sdir):
            rel_root = os.path.relpath(root, base_dir)
            for fn in files:
                if fn.endswith((".h", ".hpp", ".def", ".inc")):
                    src_f = os.path.join(root, fn)
                    dst_f = os.path.join(dst_base, rel_root, fn)
                    os.makedirs(os.path.dirname(dst_f), exist_ok=True)
                    shutil.copy2(src_f, dst_f)

src_subdirs = [
    "include",
    "src/c11",
    "src/util",
    "src/compiler",
    "src/freedreno/common",
    "src/freedreno/isa",
    "src/freedreno/ir3",
    "src/freedreno/registers",
]
build_subdirs = [
    "src/util",
    "src/compiler",
    "src/freedreno/common",
    "src/freedreno/isa",
    "src/freedreno/ir3",
    "src/freedreno/registers",
]
copy_headers(src_root, src_subdirs, dst_inc)
copy_headers(build_root, build_subdirs, dst_inc)
# Also copy top-level generated headers like git_sha1.h / config headers if present
for fn in os.listdir(os.path.join(build_root, "src")):
    if fn.endswith(".h"):
        dst_f = os.path.join(dst_inc, "src", fn)
        os.makedirs(os.path.dirname(dst_f), exist_ok=True)
        shutil.copy2(os.path.join(build_root, "src", fn), dst_f)
print("[a830-ir3] exported Mesa compiler headers to", dst_inc)
PY

cat > "$OUT_DIR/mesa_ir3_cflags.txt" <<EOF
-DHAVE_FUNC_ATTRIBUTE_PACKED=1
-DHAVE_FUNC_ATTRIBUTE_UNUSED=1
-DNDEBUG
-I${OUT_DIR}/include/include
-I${OUT_DIR}/include/src
-I${OUT_DIR}/include/src/util
-I${OUT_DIR}/include/src/compiler
-I${OUT_DIR}/include/src/compiler/nir
-I${OUT_DIR}/include/src/freedreno
-I${OUT_DIR}/include/src/freedreno/common
-I${OUT_DIR}/include/src/freedreno/ir3
-I${OUT_DIR}/include/src/freedreno/isa
-I${OUT_DIR}/include/src/freedreno/registers
-I${OUT_DIR}/include/src/freedreno/registers/adreno
EOF

{
  echo "target=${TARGET}"
  echo "mesa_ref=${MESA_REF}"
  echo "mesa_sha=$(git -C "$MESA_SRC" rev-parse HEAD)"
  echo "archive=${MERGED_LIB}"
  ls -lh "$MERGED_LIB"
} > "$OUT_DIR/BUILD_INFO.txt"

cat "$OUT_DIR/BUILD_INFO.txt"
