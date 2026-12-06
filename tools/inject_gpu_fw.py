#!/usr/bin/env python3
"""Locally inject SM8975 Adreno 850v2 (gen81100_*) firmware blobs into kernel.macho.

Reads the 4 vendor binaries from --fw-dir (default: release/nx819j-gpu-fw/), verifies
their SHA-256 hashes against unixnu/nx819j/gpu/nx819j-gpu-firmware.json, locates the
NX819J_GPUFW_V1 slot inside kernel.macho, and writes a patched kernel image.
Zero vendor binaries are ever committed to git.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

MAGIC = b"NX819J_GPUFW_V1\x00"
HDR_FMT = "<16sIIIIIIIIIIII"
HDR_SIZE = struct.calcsize(HDR_FMT)  # 64 bytes
FLAG_VALID = 1


def align64(n: int) -> int:
    return (n + 63) & ~63


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("kernel", type=Path, help="Input kernel.macho")
    ap.add_argument("-o", "--output", type=Path, help="Output kernel path (default: overwrite input)")
    ap.add_argument("--fw-dir", type=Path, default=Path("release/nx819j-gpu-fw"))
    ap.add_argument("--manifest", type=Path, default=Path("unixnu/nx819j/gpu/nx819j-gpu-firmware.json"))
    args = ap.parse_args()

    manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
    blobs: dict[str, bytes] = {}
    for key, fname in (
        ("gmu", "gen81100_gmu.bin"),
        ("sqe", "gen81100_sqe.fw"),
        ("aqe", "gen81100_aqe.fw"),
        ("zap", "gen81100_zap.mbn"),
    ):
        p = args.fw_dir / fname
        if not p.is_file():
            raise SystemExit(f"Missing firmware file: {p}")
        data = p.read_bytes()
        expected = manifest["firmware"]["files"][fname]["sha256"]
        actual = hashlib.sha256(data).hexdigest()
        if actual != expected:
            raise SystemExit(f"SHA-256 mismatch for {fname}: got {actual}, want {expected}")
        blobs[key] = data

    kern = bytearray(args.kernel.read_bytes())
    hits = []
    pos = 0
    while True:
        idx = kern.find(MAGIC, pos)
        if idx < 0:
            break
        hits.append(idx)
        pos = idx + 16
    if len(hits) != 1:
        raise SystemExit(f"Expected 1 NX819J_GPUFW_V1 header in {args.kernel}, found {len(hits)}: {hits}")
    slot_off = hits[0]
    hdr = struct.unpack_from(HDR_FMT, kern, slot_off)
    capacity = hdr[1]

    payload = bytearray()
    offsets: dict[str, tuple[int, int]] = {}
    for key in ("gmu", "sqe", "aqe", "zap"):
        off = align64(len(payload))
        payload.extend(b"\x00" * (off - len(payload)))
        payload.extend(blobs[key])
        offsets[key] = (off, len(blobs[key]))

    if len(payload) > capacity:
        raise SystemExit(f"Firmware pack ({len(payload)} B) exceeds slot capacity ({capacity} B)")

    new_hdr = struct.pack(
        HDR_FMT,
        MAGIC,
        capacity,
        FLAG_VALID,
        offsets["gmu"][0], offsets["gmu"][1],
        offsets["sqe"][0], offsets["sqe"][1],
        offsets["aqe"][0], offsets["aqe"][1],
        offsets["zap"][0], offsets["zap"][1],
        0, 0,
    )
    kern[slot_off : slot_off + HDR_SIZE] = new_hdr
    kern[slot_off + HDR_SIZE : slot_off + HDR_SIZE + len(payload)] = payload

    out_path = args.output or args.kernel
    out_path.write_bytes(kern)
    print(f"[inject_gpu_fw] Injected {len(payload)}/{capacity} B into {out_path} @ 0x{slot_off:x}")
    for key, (o, l) in offsets.items():
        print(f"  {key:3s}: off=0x{o:05x} len={l}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
