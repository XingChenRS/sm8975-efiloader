#!/usr/bin/env python3
"""
Superfastboot read-back (fetch) & diagnostics helper for SM8975 EFI Loader.

Features:
  - Supports standard GPT partitions plus virtual Superfastboot targets:
      * hwdiag     : live UEFI CPU/MMFR0(16K)/GOP/ConfigTables/UFS/MemMap report
      * ramoops    : SM8975 reserved ramoops crash buffer at 0xD7D00000 (2 MiB)
      * gpt0..gpt7 : Primary MBR + GPT header + entries (first 6 sectors = 24 KiB)
      * lun0..lun7 : Raw whole UFS LUN (1:1 block read, read-only)
  - Automatically chunks reads larger than max-fetch-size (or --chunk) and
    stitches them into a single verified output file with SHA-256 digest.
  - Supports --diag-bundle to capture hwdiag + ramoops + gpt0..5 in one shot.

Usage examples:
  python tools/sfb_fetch.py hwdiag -o hwdiag.txt
  python tools/sfb_fetch.py ramoops -o ramoops.bin
  python tools/sfb_fetch.py gpt4 -o gpt_main4.bin
  python tools/sfb_fetch.py boot_a -o boot_a.img
  python tools/sfb_fetch.py lun4 --offset 0x0 --size 0x6000 -o lun4_head.bin
  python tools/sfb_fetch.py --diag-bundle dumps/diag_run1
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Optional


def run_fastboot(
    fastboot_bin: str,
    serial: Optional[str],
    args: list[str],
    capture: bool = True,
) -> subprocess.CompletedProcess[str]:
    cmd = [fastboot_bin]
    if serial:
        cmd.extend(["-s", serial])
    cmd.extend(args)
    return subprocess.run(
        cmd,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.PIPE if capture else None,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def getvar(fastboot_bin: str, serial: Optional[str], name: str) -> Optional[str]:
    proc = run_fastboot(fastboot_bin, serial, ["getvar", name])
    combined = (proc.stdout or "") + "\n" + (proc.stderr or "")
    # fastboot prints "<name>: <value>" on stderr
    pat = re.compile(rf"^{re.escape(name)}:\s*(.+?)\s*$", re.MULTILINE)
    m = pat.search(combined)
    if m:
        return m.group(1).strip()
    return None


def parse_int(val: str) -> int:
    return int(val.strip(), 0)


def fetch_whole(
    fastboot_bin: str,
    serial: Optional[str],
    target: str,
    out_path: Path,
) -> tuple[int, str]:
    """Use standard AOSP `fastboot fetch <target> <out_path>`.

    AOSP fastboot automatically queries `getvar:partition-size:<target>` and
    `getvar:max-fetch-size` and handles multi-chunk `fetch:<target>:<off>:<sz>`
    framing internally.
    """
    out_path.parent.mkdir(parents=True, exist_ok=True)
    t0 = time.monotonic()
    proc = run_fastboot(fastboot_bin, serial, ["fetch", target, str(out_path)])
    if proc.returncode != 0:
        msg = ((proc.stderr or "") + "\n" + (proc.stdout or "")).strip()
        raise RuntimeError(f"fastboot fetch {target} failed (rc={proc.returncode}):\n{msg}")

    dt = max(time.monotonic() - t0, 1e-6)
    h = hashlib.sha256()
    written = 0
    with out_path.open("rb") as f:
        while True:
            blk = f.read(1024 * 1024)
            if not blk:
                break
            h.update(blk)
            written += len(blk)
    sha = h.hexdigest()
    print(
        f"[OK] {target} -> {out_path} ({written} B, "
        f"{written/(1024*1024)/dt:.2f} MiB/s) sha256={sha}"
    )
    return written, sha


def fetch_target(
    fastboot_bin: str,
    serial: Optional[str],
    target: str,
    out_path: Path,
    offset: int = 0,
    size: Optional[int] = None,
    chunk_bytes: Optional[int] = None,
) -> tuple[int, str]:
    # Standard full-target fetch delegates chunking directly to AOSP fastboot
    if offset == 0 and size is None and chunk_bytes is None:
        return fetch_whole(fastboot_bin, serial, target, out_path)

    # Slice mode: fetch via `fastboot fetch <target>:0x<off>:0x<sz>` (requires
    # device getvar:partition-size support for explicit slice spec) or slice locally.
    total_target_size_str = getvar(fastboot_bin, serial, f"partition-size:{target}")
    max_fetch_str = getvar(fastboot_bin, serial, "max-fetch-size")
    max_fetch = parse_int(max_fetch_str) if max_fetch_str else (64 * 1024 * 1024)
    effective_chunk = max(4096, min(max_fetch, chunk_bytes or (128 * 1024 * 1024)) & ~0xFFF)

    if total_target_size_str is None:
        raise RuntimeError(f"Device did not report partition-size:{target}")
    total_avail = parse_int(total_target_size_str)
    if offset > total_avail:
        raise ValueError(f"Offset 0x{offset:x} exceeds {target} size 0x{total_avail:x}")
    if size is None:
        size = total_avail - offset
    if offset + size > total_avail:
        raise ValueError(
            f"Range 0x{offset:x}+0x{size:x} exceeds {target} size 0x{total_avail:x}"
        )

    # Probe whether firmware supports explicit slice getvar; otherwise fall back
    # to full fetch + local slice for small targets (<= 128 MiB).
    test_spec = f"{target}:0x{offset:x}:0x{min(size, effective_chunk):x}"
    if getvar(fastboot_bin, serial, f"partition-size:{test_spec}") is None:
        if total_avail <= 128 * 1024 * 1024:
            with tempfile.TemporaryDirectory(prefix="sfb_fetch_") as tmpdir:
                full_tmp = Path(tmpdir) / "full.bin"
                fetch_whole(fastboot_bin, serial, target, full_tmp)
                out_path.parent.mkdir(parents=True, exist_ok=True)
                with full_tmp.open("rb") as fin, out_path.open("wb") as fout:
                    fin.seek(offset)
                    rem = size
                    h = hashlib.sha256()
                    while rem > 0:
                        blk = fin.read(min(rem, 1024 * 1024))
                        if not blk:
                            break
                        fout.write(blk)
                        h.update(blk)
                        rem -= len(blk)
                sha = h.hexdigest()
                print(f"[OK] sliced {target}[0x{offset:x}:+0x{size:x}] -> {out_path} sha256={sha}")
                return size, sha
        raise RuntimeError(
            f"Slice fetch ({test_spec}) requires updated BootMenu.efi slice getvar support."
        )

    out_path.parent.mkdir(parents=True, exist_ok=True)
    t0 = time.monotonic()
    h = hashlib.sha256()
    written = 0
    with tempfile.TemporaryDirectory(prefix="sfb_fetch_") as tmpdir:
        tmp_chunk = Path(tmpdir) / "chunk.bin"
        with out_path.open("wb") as fout:
            cur = offset
            rem = size
            part_idx = 0
            while rem > 0:
                cur_sz = min(rem, effective_chunk)
                if tmp_chunk.exists():
                    tmp_chunk.unlink()
                spec = f"{target}:0x{cur:x}:0x{cur_sz:x}"
                proc = run_fastboot(fastboot_bin, serial, ["fetch", spec, str(tmp_chunk)])
                if proc.returncode != 0:
                    msg = ((proc.stderr or "") + "\n" + (proc.stdout or "")).strip()
                    raise RuntimeError(f"fastboot fetch {spec} failed:\n{msg}")
                with tmp_chunk.open("rb") as fin:
                    while True:
                        blk = fin.read(1024 * 1024)
                        if not blk:
                            break
                        fout.write(blk)
                        h.update(blk)
                cur += cur_sz
                rem -= cur_sz
                written += cur_sz
                part_idx += 1
                pct = (written * 100.0) / max(size, 1)
                print(
                    f"  [{part_idx}] {target}: {written / (1024*1024):.2f} / "
                    f"{size / (1024*1024):.2f} MiB ({pct:.1f}%)",
                    flush=True,
                )

    dt = max(time.monotonic() - t0, 1e-6)
    sha = h.hexdigest()
    print(
        f"[OK] {target} -> {out_path} ({written} B, "
        f"{written/(1024*1024)/dt:.2f} MiB/s) sha256={sha}"
    )
    return written, sha


def capture_diag_bundle(fastboot_bin: str, serial: Optional[str], out_dir: Path) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    print(f"=== Capturing SM8975 Superfastboot Diagnostic Bundle -> {out_dir} ===")

    fetch_target(fastboot_bin, serial, "hwdiag", out_dir / "hwdiag.txt")
    print("\n--- hwdiag.txt preview ---")
    txt = (out_dir / "hwdiag.txt").read_text(encoding="utf-8", errors="replace")
    print(txt)

    try:
        fetch_target(fastboot_bin, serial, "ramoops", out_dir / "ramoops.bin")
        raw = (out_dir / "ramoops.bin").read_bytes()
        printable = bytes(b for b in raw if (0x20 <= b <= 0x7E) or b in (9, 10, 13))
        (out_dir / "ramoops.txt").write_bytes(printable)
        print(f"  -> extracted {len(printable)} printable bytes into ramoops.txt")
    except Exception as exc:
        print(f"[WARN] ramoops fetch skipped: {exc}")

    for lun in range(6):
        try:
            fetch_target(fastboot_bin, serial, f"gpt{lun}", out_dir / f"gpt_main{lun}.bin")
        except Exception as exc:
            print(f"[WARN] gpt{lun} fetch skipped: {exc}")


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Read back partitions, raw LUNs, GPTs, ramoops, or hwdiag via Superfastboot."
    )
    ap.add_argument(
        "target",
        nargs="?",
        help="Target to fetch: <partition> | lun0..7 | gpt0..7 | ramoops | hwdiag",
    )
    ap.add_argument("-o", "--output", type=Path, help="Output file path")
    ap.add_argument("--offset", type=lambda s: int(s, 0), default=0, help="Byte offset (hex/dec)")
    ap.add_argument("--size", type=lambda s: int(s, 0), default=None, help="Byte size (hex/dec)")
    ap.add_argument(
        "--chunk",
        type=lambda s: int(s, 0),
        default=None,
        help="Max bytes per fastboot fetch chunk (default: min(max-fetch-size, 128 MiB))",
    )
    ap.add_argument("-s", "--serial", default=None, help="Fastboot device serial")
    ap.add_argument("--fastboot", default="fastboot", help="Path to fastboot binary")
    ap.add_argument(
        "--refresh",
        action="store_true",
        help="Send 'fastboot oem refresh' before fetching to reload updated GPTs",
    )
    ap.add_argument(
        "--diag-bundle",
        type=Path,
        default=None,
        help="Capture full diagnostic bundle (hwdiag + ramoops + gpt0..5) into directory",
    )

    args = ap.parse_args()

    if args.refresh:
        proc = run_fastboot(args.fastboot, args.serial, ["oem", "refresh"])
        if proc.returncode != 0:
            print((proc.stderr or proc.stdout or "").strip(), file=sys.stderr)
            return proc.returncode
        print("[OK] oem refresh completed")

    if args.diag_bundle is not None:
        capture_diag_bundle(args.fastboot, args.serial, args.diag_bundle)
        return 0

    if not args.target:
        ap.error("Specify a fetch target or --diag-bundle")

    out = args.output or Path(f"{args.target}.bin")
    fetch_target(
        args.fastboot,
        args.serial,
        args.target,
        out,
        offset=args.offset,
        size=args.size,
        chunk_bytes=args.chunk,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
