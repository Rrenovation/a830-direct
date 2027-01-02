#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# apply-k90-xnu-debug-patch.sh -- Idempotent injector / checker / reverter for
# A830Direct's 6 boot-arg gated debug patches onto a writable clone of
# `hackios-xnu-kernel-redmi-k90-annibale`.
#
# Usage:
#   ./scripts/apply-k90-xnu-debug-patch.sh [--check | --check-sync | --revert] <target-k90-xnu-repo>
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PACK="$ROOT/patches/xnu26-k90"
MODE="apply"

if [[ $# -lt 1 ]]; then
  echo "Usage: $0 [--check | --check-sync | --revert] <target-k90-xnu-repo>" >&2
  exit 1
fi

if [[ "$1" == "--check" ]]; then
  MODE="check"
  shift
elif [[ "$1" == "--check-sync" ]]; then
  MODE="check-sync"
  shift
elif [[ "$1" == "--revert" ]]; then
  MODE="revert"
  shift
fi

TARGET="$(cd "$1" && pwd)"

# Guardrail: refuse to ever touch the read-only reference clone!
if [[ "$TARGET" == *"/refs/"* ]]; then
  echo "ERROR: refusing to modify read-only reference clone: $TARGET" >&2
  exit 1
fi

if [[ ! -d "$TARGET/xnu/files" || ! -d "$TARGET/xnu26/patches" ]]; then
  echo "ERROR: $TARGET does not look like hackios-xnu-kernel-redmi-k90-annibale" >&2
  exit 1
fi

PATCHES=(
  "$PACK/patches/00-fix-mc-ce-neon-clobbers.patch"
  "$PACK/patches/01-a830-llcc-mair3.patch"
  "$PACK/patches/02-a830-direct-service.patch"
  "$PACK/patches/03-a830-split-ttbr.patch"
  "$PACK/patches/04-a830-dpu-ubwc5.patch"
  "$PACK/patches/05-a830-annibale-fastpath.patch"
  "$PACK/patches/06-a830-metal-plugin-switch.patch"
  "$PACK/patches/07-a830-iosurface-align64.patch"
  "$PACK/patches/08-a830-iosurface-ubwc5-coherency.patch"
  "$PACK/patches/09-a830-memory-pool-and-slot-fallback.patch"
  "$PACK/patches/10-a830-hwts-shared-vmobj.patch"
)

# Class A: Active XNU kernel headers synced to iokit/Kernel/a830/ and consumed
# directly or transitively by A830DirectService.cpp (zero STL, C++17 -fno-exceptions -fno-rtti).
ACTIVE_KERNEL_HEADERS=(
  "$ROOT/abi/a830_ring_abi.h"
  "$ROOT/abi/a830_surface_layout.h"
  "$ROOT/metal/pm4/include/a830_pm4/a830_hw_regs.h"
  "$ROOT/metal/pm4/pm4_a830.hpp"
  "$ROOT/metal/pm4/a830_gen8_regs.hpp"
  "$ROOT/kernel/smmu/a830_smmu_regs.hpp"
  "$ROOT/kernel/smmu/a830_tlb_batch.hpp"
  "$ROOT/kernel/dispatch/a830_surface_fence.hpp"
  "$ROOT/kernel/dispatch/a830_hwsched_queue.hpp"
  "$ROOT/kernel/dispatch/a830_dispatcher.hpp"
  "$ROOT/kernel/scanout/a830_scanout_ubwc5.hpp"
  "$ROOT/kernel/hw/a830_hw_bridge.hpp"
)

# Class B: Host reference model & header-compat headers (NOT included by A830DirectService.cpp).
MODEL_KERNEL_HEADERS=(
  "$ROOT/kernel/smmu/a830_pagetable.hpp"
  "$ROOT/kernel/xnu/a830_xnu_service.hpp"
  "$ROOT/kernel/xnu/a830_xnu_io_adapter.hpp"
)

KERNEL_HEADERS=("${ACTIVE_KERNEL_HEADERS[@]}" "${MODEL_KERNEL_HEADERS[@]}")

# Single-TU C++17 overlay modules included by A830DirectService.cpp.
OVERLAY_INC_FILES=(
  "$PACK/overlay/iokit/Kernel/a830/A830DirectSurfTracker.inc"
  "$PACK/overlay/iokit/Kernel/a830/A830DirectFeeder.inc"
  "$PACK/overlay/iokit/Kernel/a830/A830DirectDpuUbwc5.inc"
  "$PACK/overlay/iokit/Kernel/a830/A830DirectDecompress.inc"
  "$PACK/overlay/iokit/Kernel/a830/A830DirectBoTable.inc"
  "$PACK/overlay/iokit/Kernel/a830/A830DirectUserClient.inc"
)

if [[ "$MODE" == "check-sync" ]]; then
  echo "==> Checking SHA-256 sync of ${#KERNEL_HEADERS[@]} kernel headers + ${#OVERLAY_INC_FILES[@]} overlay .inc + A830DirectService.cpp against $TARGET"
  drift=0
  total=0
  check_pair() {
    local src="$1"
    local dst="$2"
    local label="$3"
    total=$((total + 1))
    if [[ ! -f "$dst" ]]; then
      echo "  [MISSING] $label ($dst)" >&2
      drift=$((drift + 1))
      return
    fi
    local sh dh
    sh="$(sha256sum "$src" | awk '{print $1}')"
    dh="$(sha256sum "$dst" | awk '{print $1}')"
    if [[ "$sh" != "$dh" ]]; then
      echo "  [DRIFT]   $label (src=$sh dst=$dh)" >&2
      drift=$((drift + 1))
    fi
  }
  for h in "${KERNEL_HEADERS[@]}"; do
    base="$(basename "$h")"
    check_pair "$h" "$TARGET/xnu/files/iokit/Kernel/a830/$base" "a830/$base"
  done
  for inc in "${OVERLAY_INC_FILES[@]}"; do
    base="$(basename "$inc")"
    check_pair "$inc" "$TARGET/xnu/files/iokit/Kernel/a830/$base" "a830/$base"
  done
  check_pair "$PACK/overlay/iokit/Kernel/A830DirectService.cpp" \
             "$TARGET/xnu/files/iokit/Kernel/A830DirectService.cpp" \
             "A830DirectService.cpp"
  if [[ "$drift" -ne 0 ]]; then
    echo "ERROR: $drift/$total files out of sync with $TARGET" >&2
    exit 1
  fi
  echo "OK: $total/$total files SHA-256 synced with $TARGET!"
  exit 0
fi

if [[ "$MODE" == "check" ]]; then
  echo "==> Dry-run checking all ${#PATCHES[@]} A830Direct debug patches against $TARGET"
  TMP_CHECK="$(mktemp -d)"
  trap 'rm -rf "$TMP_CHECK"' EXIT
  cp -R "$TARGET/xnu" "$TMP_CHECK/xnu"
  cp -R "$TARGET/xnu26" "$TMP_CHECK/xnu26"
  for p in "${PATCHES[@]}"; do
    echo "  [check] $(basename "$p")"
    git -C "$TMP_CHECK" apply --whitespace=nowarn "$p"
  done
  echo "OK: All ${#PATCHES[@]} patches apply cleanly with zero fuzz!"
  exit 0
fi

MARKER="$TARGET/.a830_debug_patches_applied"

if [[ "$MODE" == "revert" ]]; then
  echo "==> Reverting A830Direct debug patches from $TARGET"
  for (( idx=${#PATCHES[@]}-1; idx>=0; idx-- )); do
    p="${PATCHES[$idx]}"
    base="$(basename "$p")"
    if git -C "$TARGET" apply --reverse --check "$p" 2>/dev/null; then
      echo "  [revert] $base"
      git -C "$TARGET" apply --reverse "$p"
    elif [[ -f "$MARKER" ]] && grep -qxF "$base" "$MARKER"; then
      echo "ERROR: patch $base recorded in marker failed to reverse cleanly; refusing to report OK" >&2
      exit 1
    fi
  done
  rm -rf "$TARGET/xnu/files/iokit/Kernel/a830"
  rm -f  "$TARGET/xnu/files/iokit/Kernel/A830DirectService.cpp"
  rm -f  "$MARKER"
  echo "OK: Reverted cleanly."
  exit 0
fi

echo "==> Syncing A830Direct zero-STL kernel headers into $TARGET/xnu/files/iokit/Kernel/a830/"
rm -rf "$TARGET/xnu/files/iokit/Kernel/a830"
if [[ -d "$TARGET/xnu-src/xnu-12377.121.6/iokit/Kernel/a830" ]]; then
  rm -rf "$TARGET/xnu-src/xnu-12377.121.6/iokit/Kernel/a830"
fi
mkdir -p "$TARGET/xnu/files/iokit/Kernel/a830"
for h in "${KERNEL_HEADERS[@]}"; do
  cp -p "$h" "$TARGET/xnu/files/iokit/Kernel/a830/"
done
for inc in "${OVERLAY_INC_FILES[@]}"; do
  cp -p "$inc" "$TARGET/xnu/files/iokit/Kernel/a830/"
done
cp -p "$PACK/overlay/iokit/Kernel/A830DirectService.cpp" \
      "$TARGET/xnu/files/iokit/Kernel/A830DirectService.cpp"

if [[ -f "$MARKER" ]] && grep -qx "applied" "$MARKER"; then
  # Upgrade legacy marker written by the 5-patch (00..04) script.
  printf "%s\n" \
    "00-fix-mc-ce-neon-clobbers.patch" \
    "01-a830-llcc-mair3.patch" \
    "02-a830-direct-service.patch" \
    "03-a830-split-ttbr.patch" \
    "04-a830-dpu-ubwc5.patch" > "$MARKER"
fi

echo "==> Ensuring all ${#PATCHES[@]} boot-arg gated debug patches are applied to $TARGET"
APPLIED_NOW=0
for p in "${PATCHES[@]}"; do
  base="$(basename "$p")"
  if [[ -f "$MARKER" ]] && grep -qxF "$base" "$MARKER"; then
    echo "  [skip]  $base (recorded)"
  elif git -C "$TARGET" apply --reverse --check "$p" 2>/dev/null; then
    echo "  [skip]  $base (already applied)"
    printf "%s\n" "$base" >> "$MARKER"
  else
    echo "  [apply] $base"
    git -C "$TARGET" apply --whitespace=nowarn "$p"
    printf "%s\n" "$base" >> "$MARKER"
    APPLIED_NOW=$((APPLIED_NOW + 1))
  fi
done
if [[ "$APPLIED_NOW" -eq 0 ]]; then
  echo "==> All patches already applied (headers & A830DirectService.cpp refreshed cleanly)."
fi

echo "DONE: Run xnu26/build-macos.sh and test incrementally with XL_CMDLINE boot-args:"
echo "  Stage 1 (LLCC SCID 9):    a830_llcc=1"
echo "  Stage 2 (Direct Svc):     a830_llcc=1 a830_direct=1"
echo "  Stage 3 (Split TTBR):     a830_llcc=1 a830_direct=1 a830_split_ttbr=1"
echo "  Stage 4 (UBWC 5.0 DPU):   a830_llcc=1 a830_direct=1 a830_split_ttbr=1 a830_ubwc5=1"
echo "  Stage 5 (120Hz Fastpath): a830_llcc=1 a830_direct=1 a830_split_ttbr=1 a830_ubwc5=1 a830_fastpath=1 fb_pri=92"
