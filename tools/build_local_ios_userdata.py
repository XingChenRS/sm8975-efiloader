#!/usr/bin/env python3
"""Local Windows SHNGROOT builder for NX819J 64 GiB `ios_userdata` partition.

Extracts & decrypts OS (043-69909-664.dmg.aea) and Cryptex1,SystemOS
(043-68526-711.dmg.aea) from local `images/iPhone17,2_27.0.1_24A446_Restore.ipsw`
using `ipsw.exe` (blacktop/ipsw), verifies exact raw APFS SHA-256 digests against
ios-27.0.1-24A446/profile.toml, attaches OS.vroot + SystemOS.vroot block hash
tables (computed locally or verified against CI vroot artifact), and writes
`dumps/ios_userdata_shngroot.img` ready for:
    fastboot flash ios_userdata dumps/ios_userdata_shngroot.img
"""
from __future__ import annotations

import argparse
import bz2
import hashlib
import json
import plistlib
import struct
import subprocess
import urllib.request
import zipfile
import zlib
from pathlib import Path

MIB = 1 << 20
CHUNK = 8 * MIB
OS_SHA256 = "4b8719fe44a2b80cba9e108ebcec91b6b8a03a3c3ffe353befce3b100f2e6f25"
SYSOS_SHA256 = "f6d10101770604271c332d27290a48558ceb34f041c4020aae07ee6ca80dbb1b"
IPSW_WIN_URL = "https://github.com/blacktop/ipsw/releases/download/v3.1.758/ipsw_3.1.758_windows_x86_64.zip"


def ensure_ipsw_exe(cache_dir: Path) -> Path:
    exe = cache_dir / "ipsw.exe"
    if exe.is_file():
        return exe
    cache_dir.mkdir(parents=True, exist_ok=True)
    zpath = cache_dir / "ipsw_win64.zip"
    print(f"[local-userdata] Downloading blacktop/ipsw Windows CLI -> {zpath}...")
    urllib.request.urlretrieve(IPSW_WIN_URL, zpath)
    with zipfile.ZipFile(zpath) as zf:
        zf.extract("ipsw.exe", cache_dir)
    zpath.unlink(missing_ok=True)
    return exe


class UdifReader:
    """Pure-Python reader for raw UDRW or UDIF koly .dmg images."""

    def __init__(self, path: Path):
        self.path = path
        self.chunks = None
        with path.open("rb") as f:
            f.seek(0, 2)
            length = f.tell()
            koly = b""
            if length >= 512:
                f.seek(length - 512)
                koly = f.read(512)
            if koly[:4] != b"koly":
                self.size = length
                return
            data_fork, = struct.unpack_from(">Q", koly, 0x18)
            plist_off, plist_len = struct.unpack_from(">QQ", koly, 0xD8)
            sectors, = struct.unpack_from(">Q", koly, 0x1EC)
            f.seek(plist_off)
            pl = plistlib.loads(f.read(plist_len))
        self.size = sectors * 512
        chunks = []
        for tbl in pl.get("resource-fork", {}).get("blkx", []):
            mish = tbl["Data"]
            first, = struct.unpack_from(">Q", mish, 8)
            base, = struct.unpack_from(">Q", mish, 0x18)
            cnt, = struct.unpack_from(">I", mish, 0xC8)
            for idx in range(cnt):
                kind, _, sec, ln, off, stored = struct.unpack_from(">IIQQQQ", mish, 0xCC + 40 * idx)
                if kind not in (0x7FFFFFFE, 0xFFFFFFFF):
                    chunks.append(((first + sec) * 512, ln * 512, kind, data_fork + base + off, stored))
        chunks.sort()
        self.chunks = chunks

    def blocks(self):
        with self.path.open("rb") as f:
            if self.chunks is None:
                while blk := f.read(CHUNK):
                    yield blk
                return
            for _start, length, kind, offset, stored in self.chunks:
                if kind in (0, 2):
                    yield bytes(length)
                else:
                    f.seek(offset)
                    data = f.read(stored)
                    if kind == 0x80000005:
                        data = zlib.decompress(data)
                    elif kind == 0x80000006:
                        data = bz2.decompress(data)
                    elif kind != 1:
                        raise RuntimeError(f"Unsupported UDIF chunk type {kind:#x}")
                    yield data


def align_mib(v: int) -> int:
    return (v + MIB - 1) & ~(MIB - 1)


def decrypt_aea_member(ipsw_zip: Path, member: str, work_dir: Path, ipsw_exe: Path) -> Path:
    aea_path = work_dir / Path(member).name
    dmg_path = aea_path.with_suffix("")
    if dmg_path.is_file() and dmg_path.stat().st_size > 100 * MIB:
        print(f"[local-userdata] Reusing decrypted {dmg_path.name} ({dmg_path.stat().st_size} B)")
        return dmg_path
    if not aea_path.is_file():
        print(f"[local-userdata] Extracting {member} from {ipsw_zip.name}...")
        with zipfile.ZipFile(ipsw_zip) as zf:
            with zf.open(member) as src, aea_path.open("wb") as dst:
                while buf := src.read(CHUNK):
                    dst.write(buf)
    print(f"[local-userdata] Decrypting {aea_path.name} via ipsw.exe fw aea...")
    subprocess.run([str(ipsw_exe), "fw", "aea", str(aea_path), "-o", str(work_dir)], check=True)
    if not dmg_path.is_file():
        raise RuntimeError(f"Expected decrypted output {dmg_path} not found")
    aea_path.unlink(missing_ok=True)
    return dmg_path


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--ipsw", type=Path, default=Path("images/iPhone17,2_27.0.1_24A446_Restore.ipsw"))
    ap.add_argument("--work-dir", type=Path, default=Path("dumps/ios27_stage2_work"))
    ap.add_argument("--vroot-dir", type=Path, default=None, help="Optional CI vroot-out dir to cross-verify hashes")
    ap.add_argument("--output", type=Path, default=Path("dumps/ios_userdata_shngroot.img"))
    args = ap.parse_args()

    args.work_dir.mkdir(parents=True, exist_ok=True)
    ipsw_exe = ensure_ipsw_exe(Path(".cache_tools/ipsw"))

    with zipfile.ZipFile(args.ipsw) as zf:
        bm = plistlib.loads(zf.read("BuildManifest.plist"))
        ident = next(
            b for b in bm["BuildIdentities"]
            if b.get("Info", {}).get("DeviceClass") == "d94ap"
            and b.get("Info", {}).get("RestoreBehavior") == "Erase"
        )
        os_member = ident["Manifest"]["OS"]["Info"]["Path"]
        sys_member = ident["Manifest"]["Cryptex1,SystemOS"]["Info"]["Path"]

    os_dmg = decrypt_aea_member(args.ipsw, os_member, args.work_dir, ipsw_exe)
    sys_dmg = decrypt_aea_member(args.ipsw, sys_member, args.work_dir, ipsw_exe)

    # Stream both raw disks into SHNGROOT image AND simultaneously compute .vroot 4K block SHA-256 tables!
    args.output.parent.mkdir(parents=True, exist_ok=True)
    cursor = MIB  # first 1 MiB reserved for 4096-byte SHNGROOT header + zero padding
    win_entries = []
    obj_entries = []

    with args.output.open("wb") as out_f:
        out_f.write(bytes(MIB))
        for name, dmg_file, expected_sha in (
            ("OS", os_dmg, OS_SHA256),
            ("SystemOS", sys_dmg, SYSOS_SHA256),
        ):
            reader = UdifReader(dmg_file)
            vroot_path = args.work_dir / f"{name}.vroot"
            print(f"[local-userdata] Writing window {name} ({reader.size / (1<<30):.2f} GiB) @ offset 0x{cursor:x}...")
            out_f.seek(cursor)
            img_hash = hashlib.sha256()
            rem = bytearray()
            written = 0
            with vroot_path.open("wb") as vf:
                for chunk in reader.blocks():
                    out_f.write(chunk)
                    img_hash.update(chunk)
                    written += len(chunk)
                    rem.extend(chunk)
                    full_4k = (len(rem) // 4096) * 4096
                    with memoryview(rem) as mv:
                        for pos in range(0, full_4k, 4096):
                            vf.write(hashlib.sha256(mv[pos : pos + 4096]).digest())
                    del rem[:full_4k]
                if rem:
                    vf.write(hashlib.sha256(bytes(rem)).digest())
            if written != reader.size:
                raise RuntimeError(f"{name}: wrote {written}, expected {reader.size}")
            if img_hash.hexdigest() != expected_sha:
                raise RuntimeError(f"{name} SHA-256 mismatch: {img_hash.hexdigest()} != {expected_sha}")
            pad = align_mib(written) - written
            if pad:
                out_f.write(bytes(pad))
            win_entries.append((name, cursor, written, img_hash.digest()))
            cursor += align_mib(written)

        # Append OS.vroot and SystemOS.vroot data objects (version 2 SHNGROOT, block_size=4096, flags=3)!
        for name in ("OS", "SystemOS"):
            obj_name = f"{name}.vroot"
            vroot_bytes = (args.work_dir / obj_name).read_bytes()
            if args.vroot_dir and (args.vroot_dir / name / "verification.json").is_file():
                ver = json.loads((args.vroot_dir / name / "verification.json").read_text())
                if hashlib.sha256(vroot_bytes).hexdigest() != ver["hash_table_sha256"]:
                    raise RuntimeError(f"{obj_name} hash table mismatch against CI verification.json!")
                print(f"[local-userdata] Verified {obj_name} 100% matches CI signed policy header!")
            out_f.seek(cursor)
            out_f.write(vroot_bytes)
            pad = align_mib(len(vroot_bytes)) - len(vroot_bytes)
            if pad:
                out_f.write(bytes(pad))
            obj_entries.append((obj_name, cursor, len(vroot_bytes), hashlib.sha256(vroot_bytes).digest()))
            cursor += align_mib(len(vroot_bytes))

        # Write 4096-byte SHNGROOT v2 manifest at offset 0!
        rows = [(e, 512, 1) for e in win_entries] + [(e, 4096, 3) for e in obj_entries]
        header = bytearray(4096)
        struct.pack_into("<8sIIQ", header, 0, b"SHNGROOT", 2, len(rows), cursor)
        for idx, ((rname, roff, rsz, rdig), blk, flg) in enumerate(rows):
            struct.pack_into("<32sQQII32s40s", header, 24 + 128 * idx, rname.encode(), roff, rsz, blk, flg, rdig, bytes(40))
        header[4064:4096] = hashlib.sha256(bytes(header[:4064])).digest()
        out_f.seek(0)
        out_f.write(header)

    print(f"[local-userdata] SUCCESS! Built {args.output} ({cursor / (1<<30):.2f} GiB = {cursor} bytes)")
    print(f"  Flash command: fastboot flash ios_userdata {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
