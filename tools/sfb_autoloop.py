#!/usr/bin/env python3
"""Host-side automation driver for SM8975 Superfastboot (Plan B + Plan C).

Requires BootMenu.efi built with SfbAutoLoop.c (`oem boot-efi`, `oem esp-write`,
`oem esp-rm`, `oem auto-sfb`).

Examples:
  python tools/sfb_autoloop.py push-file dist/unixnu-esp-ready-stage2/EFI/UniXNU/unixnu.toml \\EFI\\UniXNU\\unixnu.toml
  python tools/sfb_autoloop.py push-dir dist/unixnu-esp-ready-stage2/EFI/UniXNU \\EFI\\UniXNU
  python tools/sfb_autoloop.py auto-sfb on
  python tools/sfb_autoloop.py boot
  python tools/sfb_autoloop.py wait-ramoops -o dumps/auto_ramoops.txt --timeout 180
"""
from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import time
from pathlib import Path


def find_fastboot(explicit: str | None) -> str:
    if explicit:
        return explicit
    fb = shutil.which("fastboot")
    if fb:
        return fb
    raise SystemExit("fastboot executable not found in PATH")


def run_fb(fb: str, serial: str | None, args: list[str], timeout: int = 120) -> subprocess.CompletedProcess:
    cmd = [fb]
    if serial:
        cmd += ["-s", serial]
    cmd += args
    print("+", " ".join(cmd), flush=True)
    return subprocess.run(cmd, check=True, timeout=timeout)


def push_file(fb: str, serial: str | None, local: Path, remote: str) -> None:
    if not local.is_file():
        raise SystemExit(f"Local file not found: {local}")
    norm = remote.replace("/", "\\")
    if not norm.startswith("\\"):
        norm = "\\" + norm
    run_fb(fb, serial, ["stage", str(local)], timeout=180)
    run_fb(fb, serial, ["oem", "esp-write", norm], timeout=180)


def push_dir(fb: str, serial: str | None, local_dir: Path, remote_root: str) -> None:
    if not local_dir.is_dir():
        raise SystemExit(f"Local directory not found: {local_dir}")
    root = remote_root.replace("/", "\\").rstrip("\\")
    if not root.startswith("\\"):
        root = "\\" + root
    files = sorted(p for p in local_dir.rglob("*") if p.is_file())
    if not files:
        raise SystemExit(f"No files under {local_dir}")
    for idx, f in enumerate(files, 1):
        rel = str(f.relative_to(local_dir)).replace("/", "\\")
        remote = f"{root}\\{rel}"
        print(f"[{idx}/{len(files)}] {f} ({f.stat().st_size} B) -> efi_esp:{remote}", flush=True)
        push_file(fb, serial, f, remote)


def wait_for_fastboot(fb: str, serial: str | None, timeout: int, min_wait: int = 8) -> bool:
    if min_wait > 0:
        print(f"[autoloop] Waiting {min_wait}s for target to leave Superfastboot & boot...", flush=True)
        time.sleep(min_wait)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        res = subprocess.run([fb, "devices"], capture_output=True, text=True, timeout=10)
        lines = [l.strip() for l in res.stdout.splitlines() if l.strip()]
        matched = [l for l in lines if (serial is None or serial in l) and "fastboot" in l]
        if matched:
            print(f"[autoloop] Superfastboot online: {matched[0]}", flush=True)
            time.sleep(1.5)
            return True
        time.sleep(2.0)
    return False


def fetch_ramoops(out_txt: Path, serial: str | None) -> None:
    out_bin = out_txt.with_suffix(".bin")
    cmd = [sys.executable, str(Path(__file__).with_name("sfb_fetch.py")), "ramoops", "-o", str(out_bin)]
    if serial:
        cmd += ["-s", serial]
    subprocess.run(cmd, check=True)
    raw = out_bin.read_bytes().rstrip(b"\x00")
    txt = raw.decode("utf-8", errors="replace").replace("\x00", "")
    out_txt.write_text(txt, encoding="utf-8")
    print(f"[autoloop] Saved ramoops text -> {out_txt} ({len(raw)} B, {len(txt.splitlines())} lines)")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("-s", "--serial", default=None)
    ap.add_argument("--fastboot", default=None)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_pf = sub.add_parser("push-file")
    p_pf.add_argument("local", type=Path)
    p_pf.add_argument("remote")

    p_pd = sub.add_parser("push-dir")
    p_pd.add_argument("local_dir", type=Path)
    p_pd.add_argument("remote_root", default="\\EFI\\UniXNU", nargs="?")

    p_rm = sub.add_parser("rm")
    p_rm.add_argument("remote")

    p_as = sub.add_parser("auto-sfb")
    p_as.add_argument("mode", choices=["on", "off", "status"])

    p_bt = sub.add_parser("boot")
    p_bt.add_argument("remote", nargs="?", default="\\EFI\\UniXNU\\UniXNU.efi")

    p_wr = sub.add_parser("wait-ramoops")
    p_wr.add_argument("-o", "--output", type=Path, required=True)
    p_wr.add_argument("--timeout", type=int, default=180)
    p_wr.add_argument("--min-wait", type=int, default=8)

    args = ap.parse_args()
    fb = find_fastboot(args.fastboot)

    if args.cmd == "push-file":
        push_file(fb, args.serial, args.local, args.remote)
    elif args.cmd == "push-dir":
        push_dir(fb, args.serial, args.local_dir, args.remote_root)
    elif args.cmd == "rm":
        norm = args.remote.replace("/", "\\")
        if not norm.startswith("\\"):
            norm = "\\" + norm
        run_fb(fb, args.serial, ["oem", "esp-rm", norm])
    elif args.cmd == "auto-sfb":
        run_fb(fb, args.serial, ["oem", "auto-sfb", args.mode])
    elif args.cmd == "boot":
        norm = args.remote.replace("/", "\\")
        if not norm.startswith("\\"):
            norm = "\\" + norm
        run_fb(fb, args.serial, ["oem", "boot-efi", norm])
    elif args.cmd == "wait-ramoops":
        if not wait_for_fastboot(fb, args.serial, args.timeout, args.min_wait):
            print("[autoloop] Timed out waiting for Superfastboot (target may have reached milestone cleanly!)")
            return 2
        fetch_ramoops(args.output, args.serial)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
