#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# fetch-ci-kernel.sh -- Trigger or download the latest GitHub Actions macos-15
# compiled K90 XNU 12377 kernel (`mach.development.bcm2837`) onto Linux.
#
# Usage:
#   ./scripts/fetch-ci-kernel.sh                 # Download latest successful run
#   ./scripts/fetch-ci-kernel.sh --trigger       # Trigger a new cloud build & watch
#   ./scripts/fetch-ci-kernel.sh --run <RUN_ID>  # Download a specific run ID
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/ci-kernel"
WF="build-k90-xnu-macos.yml"
RUN_ID=""
TRIGGER=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --trigger) TRIGGER=1; shift ;;
    --run)     RUN_ID="$2"; shift 2 ;;
    *) echo "Usage: $0 [--trigger] [--run <RUN_ID>]" >&2; exit 1 ;;
  esac
done

command -v gh >/dev/null || { echo "ERROR: GitHub CLI (gh) not found" >&2; exit 1; }

if [[ "$TRIGGER" == "1" ]]; then
  echo "==> Triggering GitHub Actions workflow: $WF"
  gh workflow run "$WF"
  sleep 4
  RUN_ID="$(gh run list --workflow="$WF" --limit 1 --json databaseId --jq '.[0].databaseId')"
  echo "==> Watching run #$RUN_ID ..."
  gh run watch "$RUN_ID" --exit-status
fi

if [[ -z "$RUN_ID" ]]; then
  RUN_ID="$(gh run list --workflow="$WF" --status success --limit 1 --json databaseId --jq '.[0].databaseId')"
  if [[ -z "$RUN_ID" || "$RUN_ID" == "null" ]]; then
    echo "ERROR: No successful $WF run found. Trigger one with: $0 --trigger" >&2
    exit 1
  fi
fi

rm -rf "$OUT"
mkdir -p "$OUT"
echo "==> Downloading kernel artifact from run #$RUN_ID into $OUT"
gh run download "$RUN_ID" --dir "$OUT"

KERNEL="$(find "$OUT" -name 'mach.development.bcm2837' | head -n 1)"
if [[ -z "$KERNEL" ]]; then
  echo "ERROR: mach.development.bcm2837 not found in downloaded artifact" >&2
  exit 1
fi

KDIR="$(dirname "$KERNEL")"
if [[ -f "$KDIR/SHA256SUMS" ]]; then
  (cd "$KDIR" && sha256sum -c SHA256SUMS)
elif [[ -f "$KDIR/mach.development.bcm2837.sha256" ]]; then
  (cd "$KDIR" && sha256sum -c mach.development.bcm2837.sha256)
fi

# Verify thin 64-bit little-endian Mach-O magic (0xFEEDFACF)
python3 - "$KERNEL" <<'PY'
import struct, sys
data = open(sys.argv[1], "rb").read(4)
magic = struct.unpack("<I", data)[0]
if magic != 0xFEEDFACF:
    sys.exit(f"ERROR: unexpected Mach-O magic 0x{magic:08x}, expected 0xfeedfacf")
print(f"OK: verified 64-bit ARM64 Mach-O kernel ({sys.argv[1]})")
PY

echo ""
echo "Downloaded artifacts in $KDIR:"
ls -lh "$KDIR"
echo ""
echo "Ready for USB fastboot RAM boot via K90 xl:"
echo "  XL_CMDLINE=\"-v adreno_keep=1 a830_llcc=1 a830_direct=1\" ./xl run"
echo "Then run on K90 iOS 26 (push a830-sop-probe-arm64 or a830-sop-probe-arm64e):"
echo "  ./a830-sop-probe-arm64 --iters 1000 --sleep-test"
