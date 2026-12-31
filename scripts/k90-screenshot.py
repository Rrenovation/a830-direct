#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Buttonless remote USB screenshot for REDMI K90 (iOS 26 / A830Direct).

Works transparently under BOTH UBWC 5.0 live scanout (`a830_ubwc5=1`) and
linear scanout (`a830_ubwc5=0`), and over BOTH USB transports:
  - Resident xnuloader Fastboot USB (`rsh.py` + `fetch.py` outbox DMA transfer)
  - Native USB usbmux (`annibale-remoted` K90M exec + pull)

Usage:
  k90-screenshot.py [out.png]           Capture live screen to PNG (default: /tmp/k90_screen.png)
  k90-screenshot.py --raw out.raw       Capture linear .raw + .raw.json sidecar (shotraw.py compatible)
  k90-screenshot.py --info              Query active scanout surface ID, geometry, and UBWC5 state
  k90-screenshot.py --sid 12 out.png    Capture a specific IOSurface ID via GPU A2D readback
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import sys
import time

DEFAULT_K90AUTO_CANDIDATES = (
    os.environ.get("K90AUTO_DIR"),
    "/root/K90/build-linux-xnu/hackios-redmi-k90-annibale/tools/k90auto",
    "/root/K90/work/release/hackios-k90-v0.3.15/tools/k90auto",
)

DEVICE_BIN = "/annibale/bin/a830-screenshot"


def find_k90auto_dir() -> Path:
    for cand in DEFAULT_K90AUTO_CANDIDATES:
        if not cand:
            continue
        p = Path(cand)
        if (p / "rsh.py").is_file() and (p / "fetch.py").is_file():
            return p
    raise SystemExit(
        "ERROR: Cannot locate k90auto (rsh.py + fetch.py). Set K90AUTO_DIR env var."
    )


def run_rsh(k90auto: Path, round_dir: str, *cmd: str, timeout: int = 45) -> subprocess.CompletedProcess[str]:
    argv = [sys.executable, str(k90auto / "rsh.py"), round_dir, *cmd]
    return subprocess.run(argv, capture_output=True, text=True, timeout=timeout)


def run_fetch(k90auto: Path, round_dir: str, remote_path: str, local_path: Path, timeout: int = 60) -> None:
    argv = [sys.executable, str(k90auto / "fetch.py"), round_dir, remote_path, str(local_path)]
    res = subprocess.run(argv, capture_output=True, text=True, timeout=timeout)
    if res.returncode != 0 or not local_path.is_file() or local_path.stat().st_size == 0:
        detail = (res.stdout + "\n" + res.stderr).strip()
        raise SystemExit(f"ERROR: fetch failed for {remote_path}: {detail}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Buttonless remote USB screenshot for K90 (UBWC5 + Linear)")
    ap.add_argument("output", nargs="?", default="/tmp/k90_screen.png",
                    help="Local output path (.png, or .raw when --raw is set)")
    ap.add_argument("--raw", action="store_true",
                    help="Save linear .raw + .raw.json sidecar instead of PNG")
    ap.add_argument("--info", action="store_true",
                    help="Only print active scanout surface info without transferring pixels")
    ap.add_argument("--sid", type=int, default=0,
                    help="Optional explicit IOSurface ID to capture")
    ap.add_argument("--round-dir", default="-",
                    help="k90auto round directory (default '-' for direct live device)")
    ap.add_argument("--keep-remote", action="store_true",
                    help="Do not delete temporary file on device after pull")
    args = ap.parse_args()

    k90auto = find_k90auto_dir()

    if args.info:
        res = run_rsh(k90auto, args.round_dir, DEVICE_BIN, "--info")
        if res.stdout:
            print(res.stdout.strip())
        if res.returncode != 0:
            if res.stderr:
                print(res.stderr.strip(), file=sys.stderr)
            return res.returncode
        return 0

    out_path = Path(args.output).resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)

    tag = f"{os.getpid()}_{int(time.time() * 1000) % 1000000}"
    ext = "raw" if args.raw else "png"
    remote_path = f"/tmp/a830_shot_{tag}.{ext}"
    remote_json = f"{remote_path}.json"

    cmd = [DEVICE_BIN]
    if args.sid > 0:
        cmd += ["--sid", str(args.sid)]
    if args.raw:
        cmd += ["--raw", remote_path]
    else:
        cmd += ["--png", remote_path]

    t0 = time.monotonic()
    res = run_rsh(k90auto, args.round_dir, *cmd, timeout=45)
    out_text = (res.stdout or "").strip()
    if res.returncode != 0:
        err_text = (res.stderr or "").strip()
        raise SystemExit(f"ERROR: remote {DEVICE_BIN} failed (rc={res.returncode}): {out_text} {err_text}".strip())

    try:
        run_fetch(k90auto, args.round_dir, remote_path, out_path, timeout=90)
        if args.raw:
            json_out = Path(f"{out_path}.json")
            run_fetch(k90auto, args.round_dir, remote_json, json_out, timeout=30)
    finally:
        if not args.keep_remote:
            rm_args = ["/bin/rm", "-f", remote_path] + ([remote_json] if args.raw else [])
            try:
                run_rsh(k90auto, args.round_dir, *rm_args, timeout=15)
            except Exception:
                pass

    dt = time.monotonic() - t0
    sz = out_path.stat().st_size
    if out_text:
        for line in out_text.splitlines():
            if "a830-screenshot:" in line:
                print(line.strip())
    print(f"saved {out_path} ({sz} bytes, {dt:.2f}s)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
