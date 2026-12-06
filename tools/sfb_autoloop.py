#!/usr/bin/env python3
"""Host-side automation driver for SM8975 Superfastboot (Plan B + Plan C v2).

Requires BootMenu.efi built with SfbAutoLoop.c (`oem boot-efi`, `oem esp-write`,
`oem esp-rm`, `oem auto-sfb`).

Examples:
  python tools/sfb_autoloop.py push-file dist/unixnu-esp-ready-stage3/EFI/UniXNU/unixnu.toml \\EFI\\UniXNU\\unixnu.toml
  python tools/sfb_autoloop.py push-dir dist/unixnu-esp-ready-stage3/EFI/UniXNU \\EFI\\UniXNU
  python tools/sfb_autoloop.py auto-sfb on
  python tools/sfb_autoloop.py boot
  python tools/sfb_autoloop.py soak-boot dist/unixnu-esp-ready-stage3/EFI/UniXNU/unixnu.toml --soak 45 -o dumps/soak_ramoops.txt
  python tools/sfb_autoloop.py wait-ramoops -o dumps/auto_ramoops.txt --timeout 180
  python tools/sfb_autoloop.py analyze dumps/auto_ramoops.txt
"""
from __future__ import annotations

import argparse
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

TAIL_OFFSET = 0x001C0000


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


def decode_ramoops_bytes(raw: bytes) -> tuple[str, int, int]:
    """Decode both primary sequential log (0..0x1c0000) and persistent tail ledger (0x1c0000..0x200000)."""
    if len(raw) > TAIL_OFFSET:
        prim_raw = raw[:TAIL_OFFSET].rstrip(b"\x00")
        tail_raw = raw[TAIL_OFFSET:].rstrip(b"\x00")
    else:
        prim_raw = raw.rstrip(b"\x00")
        tail_raw = b""
    prim = prim_raw.decode("utf-8", errors="replace").replace("\x00", "")
    tail = tail_raw.decode("utf-8", errors="replace").replace("\x00", "")
    if tail:
        full = prim.rstrip("\n") + "\n\n" + tail.lstrip("\n")
    else:
        full = prim
    return full, len(prim_raw), len(tail_raw)


def analyze_ramoops_text(txt: str) -> None:
    lines = txt.splitlines()
    fb_us: list[int] = []
    panics: list[str] = []
    tags: list[str] = []
    exits: list[str] = []
    ram_lines: list[str] = []
    for l in lines:
        m = re.search(r"sheng-fb:\s*copy\s+\d+:\s+\d+\s+bytes\s+in\s+(\d+)\s+us", l)
        if m:
            fb_us.append(int(m.group(1)))
        if any(k in l for k in ("=== XNU PANIC ===", "panic(", "PAC failure", "Unexpected exception")):
            panics.append(l[:180])
        if any(k in l for k in ("[nx-hw]", "[nx-bat]", "[nx-hid]", "[nx-touch]", "[nx-gpu]", "[nx-wdog]", "[nx-exc]", "[nx-hb]", "[nx-soak]", "[nx-reboot]", "[nx-ufs]")):
            tags.append(l[:180])
        if "nx819j-exit:" in l:
            exits.append(l[:180])
        if "vm_page_bootstrap:" in l:
            ram_lines.append(l[:180])

    print("\n================ NX819J RAMOOPS SUMMARY ================")
    print(f"Total lines: {len(lines)}")
    for r in ram_lines[:3]:
        print(f"  RAM: {r}")
    if fb_us:
        print(f"  GOP scanout ({len(fb_us)} copies): min={min(fb_us)} us, median={int(statistics.median(fb_us))} us, max={max(fb_us)} us")
    if panics:
        print(f"  PANICS ({len(panics)}):")
        for p in panics[:10]:
            print(f"    ! {p}")
    else:
        print("  PANICS: 0")
    print(f"  Telemetry lines ({len(tags)}):")
    for t in tags[:40]:
        print(f"    {t}")
    if len(tags) > 40:
        print(f"    ... ({len(tags) - 40} more; last 10):")
        for t in tags[-10:]:
            print(f"    {t}")
    if exits:
        print(f"  Tracked userspace exits ({len(exits)}, showing last 10):")
        for e in exits[-10:]:
            print(f"    {e}")
    print("========================================================\n")


def fetch_ramoops(out_txt: Path, serial: str | None) -> None:
    out_bin = out_txt.with_suffix(".bin")
    cmd = [sys.executable, str(Path(__file__).with_name("sfb_fetch.py")), "ramoops", "-o", str(out_bin)]
    if serial:
        cmd += ["-s", serial]
    subprocess.run(cmd, check=True)
    raw = out_bin.read_bytes()
    txt, prim_len, tail_len = decode_ramoops_bytes(raw)
    out_txt.write_text(txt, encoding="utf-8")
    print(f"[autoloop] Saved ramoops -> {out_txt} (primary={prim_len} B, tail={tail_len} B, {len(txt.splitlines())} lines)")
    analyze_ramoops_text(txt)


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

    p_an = sub.add_parser("analyze")
    p_an.add_argument("path", type=Path)

    p_sb = sub.add_parser("soak-boot", help="Temporarily inject nx-soak=<sec> for lossless PSCI warm-reset capture, then restore clean unixnu.toml")
    p_sb.add_argument("toml", type=Path)
    p_sb.add_argument("--soak", type=int, default=45)
    p_sb.add_argument("-o", "--output", type=Path, required=True)
    p_sb.add_argument("--timeout", type=int, default=240)

    args = ap.parse_args()
    if args.cmd == "analyze":
        raw = args.path.read_bytes()
        if args.path.suffix == ".bin":
            txt, _, _ = decode_ramoops_bytes(raw)
        else:
            txt = raw.decode("utf-8", errors="replace")
        analyze_ramoops_text(txt)
        return 0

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
    elif args.cmd == "soak-boot":
        orig = args.toml.read_text(encoding="utf-8")
        if "nx-soak=" in orig:
            soak_toml = re.sub(r"nx-soak=\d+", f"nx-soak={args.soak}", orig)
        else:
            soak_toml = orig.replace("nx-panic-reboot=", f"nx-soak={args.soak} nx-panic-reboot=", 1)
        if "timeout = " in soak_toml:
            soak_toml = re.sub(r"timeout\s*=\s*\d+", "timeout = 0", soak_toml)
        with tempfile.NamedTemporaryFile("w", suffix=".toml", delete=False, encoding="utf-8", newline="\n") as tf:
            tf.write(soak_toml)
            tmp_path = Path(tf.name)
        try:
            push_file(fb, args.serial, tmp_path, "\\EFI\\UniXNU\\unixnu.toml")
            run_fb(fb, args.serial, ["oem", "auto-sfb", "on"])
            run_fb(fb, args.serial, ["oem", "boot-efi", "\\EFI\\UniXNU\\UniXNU.efi"])
            if not wait_for_fastboot(fb, args.serial, args.timeout, min_wait=12):
                print("[autoloop] Soak capture timed out waiting for Superfastboot!")
                return 2
            fetch_ramoops(args.output, args.serial)
            # Restore clean non-soak unixnu.toml immediately!
            push_file(fb, args.serial, args.toml, "\\EFI\\UniXNU\\unixnu.toml")
            print("[autoloop] Restored clean unixnu.toml (nx-soak removed).")
        finally:
            tmp_path.unlink(missing_ok=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
