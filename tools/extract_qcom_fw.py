#!/usr/bin/env python3
"""
Offline Qualcomm firmware extractor for RedMagic SM8975 (NX819J) mainline Linux.

Extracts signed Qualcomm subsystem firmware directly from local EDL partition
backups (`images/modem_a.img`, `images/soccp_a.img`, `images/soccp_dtb_a.img`)
without touching the live device, and assembles split `.mdt` + `.bXX` ELF
images into monolithic `.mbn` files matching upstream Linux 7.4 `hawi-mtp.dts`:

  qcom/hawi/adsp.mbn        (from modem_a:/image/adsp.mdt + .bXX)
  qcom/hawi/adsp_dtb.mbn    (from modem_a:/image/adsp_dtb.mdt + .bXX)
  qcom/hawi/cdsp.mbn        (from modem_a:/image/cdsp.mdt + .bXX)
  qcom/hawi/cdsp_dtb.mbn    (from modem_a:/image/cdsp_dtb.mdt + .bXX)
  qcom/hawi/modem.mbn       (from modem_a:/image/modem.mdt + .bXX)
  qcom/hawi/modem_dtb.mbn   (from modem_a:/image/modem_dtb.mdt + .bXX)
  qcom/hawi/ipa_fws.mbn     (from modem_a:/image/ipa_fws.mdt + .bXX)
  qcom/hawi/soccp.mbn       (from images/soccp_a.img)
  qcom/hawi/soccp_dtb.mbn   (from images/soccp_dtb_a.img)
  qcom/hawi/fig/*           (Wi-Fi 7 17cb:1111 firmware & BDFs from modem_a:/image/fig/)

Usage:
  python tools/extract_qcom_fw.py --out dist/linux-firmware
  python tools/extract_qcom_fw.py --list-only
"""

from __future__ import annotations

import argparse
import hashlib
import struct
from pathlib import Path

PF_X = 1
PT_LOAD = 1
QCOM_MDT_TYPE_MASK = 7 << 24
QCOM_MDT_TYPE_HASH = 2 << 24


class FatImage:
    """Minimal read-only FAT12/FAT16 reader for Qualcomm modem_a.img & soccp_a.img."""

    def __init__(self, path: Path) -> None:
        self.data = path.read_bytes()
        self.bps = struct.unpack_from("<H", self.data, 11)[0]
        self.spc = self.data[13]
        self.rsvd = struct.unpack_from("<H", self.data, 14)[0]
        self.nfats = self.data[16]
        self.root_ents = struct.unpack_from("<H", self.data, 17)[0]
        tot16 = struct.unpack_from("<H", self.data, 19)[0]
        tot32 = struct.unpack_from("<I", self.data, 32)[0]
        self.tot_secs = tot16 if tot16 != 0 else tot32
        self.spf = struct.unpack_from("<H", self.data, 22)[0]
        self.fat_off = self.rsvd * self.bps
        self.root_off = (self.rsvd + self.nfats * self.spf) * self.bps
        root_secs = (self.root_ents * 32 + self.bps - 1) // self.bps
        self.data_off = self.root_off + root_secs * self.bps
        data_secs = self.tot_secs - (self.rsvd + self.nfats * self.spf + root_secs)
        self.total_clusters = data_secs // self.spc
        self.is_fat12 = self.total_clusters < 4085

    def _next_cluster(self, cl: int) -> int:
        if self.is_fat12:
            off = self.fat_off + (cl * 3) // 2
            val = struct.unpack_from("<H", self.data, off)[0]
            return (val & 0xFFF) if (cl % 2 == 0) else (val >> 4)
        return struct.unpack_from("<H", self.data, self.fat_off + cl * 2)[0]

    def _read_chain(self, start_cl: int, max_size: int | None = None) -> bytes:
        eoc = 0xFF8 if self.is_fat12 else 0xFFF8
        buf = bytearray()
        cl = start_cl
        seen = set()
        while 2 <= cl < eoc and cl not in seen:
            seen.add(cl)
            coff = self.data_off + (cl - 2) * self.spc * self.bps
            buf.extend(self.data[coff : coff + self.spc * self.bps])
            if max_size is not None and len(buf) >= max_size:
                return bytes(buf[:max_size])
            cl = self._next_cluster(cl)
        return bytes(buf[:max_size]) if max_size is not None else bytes(buf)

    def _parse_dir(self, buf: bytes) -> dict[str, tuple[bool, int, int]]:
        out: dict[str, tuple[bool, int, int]] = {}
        lfn: list[str] = []
        for i in range(len(buf) // 32):
            ent = buf[i * 32 : (i + 1) * 32]
            if not ent or ent[0] == 0:
                break
            if ent[0] == 0xE5:
                lfn.clear()
                continue
            if ent[11] == 0x0F:
                part = ent[1:11] + ent[14:26] + ent[28:32]
                lfn.insert(0, part.decode("utf-16le", "ignore").split("\x00")[0])
                continue
            short = ent[:8].decode("ascii", "ignore").strip()
            ext = ent[8:11].decode("ascii", "ignore").strip()
            sname = f"{short}.{ext}" if ext else short
            name = "".join(lfn) if lfn else sname
            lfn.clear()
            if name in (".", ".."):
                continue
            cl = struct.unpack_from("<H", ent, 26)[0]
            sz = struct.unpack_from("<I", ent, 28)[0]
            is_dir = bool(ent[11] & 0x10)
            out[name] = (is_dir, cl, sz)
        return out

    def list_dir(self, path: str) -> dict[str, tuple[bool, int, int]]:
        cur = self._parse_dir(self.data[self.root_off : self.root_off + self.root_ents * 32])
        for part in [p for p in path.strip("/").split("/") if p]:
            match = next((v for k, v in cur.items() if k.lower() == part.lower()), None)
            if match is None or not match[0]:
                raise FileNotFoundError(f"Directory not found in FAT image: {path}")
            cur = self._parse_dir(self._read_chain(match[1]))
        return cur

    def read_file(self, dir_entries: dict[str, tuple[bool, int, int]], filename: str) -> bytes:
        match = next((v for k, v in dir_entries.items() if k.lower() == filename.lower()), None)
        if match is None or match[0]:
            raise FileNotFoundError(f"File not found in FAT directory: {filename}")
        blob = self._read_chain(match[1], match[2])
        if len(blob) != match[2]:
            raise ValueError(f"Short read for {filename}: got {len(blob)}, expected {match[2]}")
        return blob


def merge_mdt_to_mbn(fat: FatImage, img_dir: dict[str, tuple[bool, int, int]], stem: str) -> bytes:
    """Assemble Qualcomm split ELF (.mdt + .b00/.b01/...) into a single .mbn file."""
    mdt = fat.read_file(img_dir, f"{stem}.mdt")
    if mdt[:4] != b"\x7fELF":
        raise ValueError(f"{stem}.mdt is not an ELF file")
    ei_class = mdt[4]
    if ei_class == 1:  # ELF32
        e_phoff = struct.unpack_from("<I", mdt, 28)[0]
        e_phentsize, e_phnum = struct.unpack_from("<HH", mdt, 42)
        phdrs = []
        for i in range(e_phnum):
            p_type, p_offset, _, _, p_filesz, _, p_flags, _ = struct.unpack_from(
                "<8I", mdt, e_phoff + i * e_phentsize
            )
            phdrs.append((i, p_type, p_offset, p_filesz, p_flags))
    elif ei_class == 2:  # ELF64
        e_phoff = struct.unpack_from("<Q", mdt, 32)[0]
        e_phentsize, e_phnum = struct.unpack_from("<HH", mdt, 54)
        phdrs = []
        for i in range(e_phnum):
            p_type, p_flags, p_offset, _, _, p_filesz, _, _ = struct.unpack_from(
                "<IIQQQQQQ", mdt, e_phoff + i * e_phentsize
            )
            phdrs.append((i, p_type, p_offset, p_filesz, p_flags))
    else:
        raise ValueError(f"Unsupported ELF class {ei_class} in {stem}.mdt")

    max_end = len(mdt)
    for _, _, p_offset, p_filesz, _ in phdrs:
        if p_filesz > 0:
            max_end = max(max_end, p_offset + p_filesz)

    out = bytearray(max_end)
    out[: len(mdt)] = mdt

    for idx, p_type, p_offset, p_filesz, p_flags in phdrs:
        if p_filesz == 0:
            continue
        seg_name = f"{stem}.b{idx:02d}"
        # Segment 0 (ELF header) and hash segment are often already embedded in .mdt,
        # but Qualcomm also ships .bXX files; prefer .bXX when present and size matches.
        if any(k.lower() == seg_name.lower() for k in img_dir):
            seg = fat.read_file(img_dir, seg_name)
            if len(seg) >= p_filesz:
                out[p_offset : p_offset + p_filesz] = seg[:p_filesz]
            else:
                out[p_offset : p_offset + len(seg)] = seg

    return bytes(out)


def trim_elf_partition(raw: bytes) -> bytes:
    """Trim trailing partition padding from a monolithic ELF partition image."""
    if raw[:4] != b"\x7fELF":
        return raw
    ei_class = raw[4]
    max_end = 0
    if ei_class == 1:
        e_phoff = struct.unpack_from("<I", raw, 28)[0]
        e_phentsize, e_phnum = struct.unpack_from("<HH", raw, 42)
        for i in range(e_phnum):
            _, p_offset, _, _, p_filesz, _, _, _ = struct.unpack_from(
                "<8I", raw, e_phoff + i * e_phentsize
            )
            max_end = max(max_end, p_offset + p_filesz)
    elif ei_class == 2:
        e_phoff = struct.unpack_from("<Q", raw, 32)[0]
        e_phentsize, e_phnum = struct.unpack_from("<HH", raw, 54)
        for i in range(e_phnum):
            _, _, p_offset, _, _, p_filesz, _, _ = struct.unpack_from(
                "<IIQQQQQQ", raw, e_phoff + i * e_phentsize
            )
            max_end = max(max_end, p_offset + p_filesz)
    return raw[:max_end] if 0 < max_end <= len(raw) else raw


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Extract SM8975/Hawi Linux remoteproc & Wi-Fi firmware offline from images/."
    )
    ap.add_argument("--images-dir", type=Path, default=Path("images"))
    ap.add_argument("--out", type=Path, default=Path("dist/linux-firmware"))
    ap.add_argument("--list-only", action="store_true", help="Verify sources without writing files")
    args = ap.parse_args()

    modem_img = args.images_dir / "modem_a.img"
    fat = FatImage(modem_img)
    img_dir = fat.list_dir("/image")
    fig_dir = fat.list_dir("/image/fig")

    mdt_stems = ["adsp", "adsp_dtb", "cdsp", "cdsp_dtb", "modem", "modem_dtb", "ipa_fws"]
    hawi_out = args.out / "qcom" / "hawi"
    fig_out = hawi_out / "fig"

    print("=== SM8975 (Hawi) Mainline Linux Firmware Extraction ===")
    for stem in mdt_stems:
        mbn = merge_mdt_to_mbn(fat, img_dir, stem)
        sha = hashlib.sha256(mbn).hexdigest()[:16]
        print(f"  [MDT->MBN] qcom/hawi/{stem}.mbn  ({len(mbn):10d} B)  sha256={sha}...")
        if not args.list_only:
            hawi_out.mkdir(parents=True, exist_ok=True)
            (hawi_out / f"{stem}.mbn").write_bytes(mbn)

    # Extract signed soccp.mbn & soccp_dtb.mbn from FAT12 images/soccp_a.img:/image/
    soccp_img = args.images_dir / "soccp_a.img"
    if soccp_img.exists():
        soccp_fat = FatImage(soccp_img)
        soccp_dir = soccp_fat.list_dir("/image")
        for fn in ("soccp.mbn", "soccp_dtb.mbn"):
            if any(k.lower() == fn for k in soccp_dir):
                blob = soccp_fat.read_file(soccp_dir, fn)
                if blob[:4] != b"\x7fELF":
                    raise ValueError(f"Unexpected non-ELF header in {fn}")
                sha = hashlib.sha256(blob).hexdigest()[:16]
                print(f"  [FAT->MBN] qcom/hawi/{fn:14s} ({len(blob):10d} B)  sha256={sha}...")
                if not args.list_only:
                    hawi_out.mkdir(parents=True, exist_ok=True)
                    (hawi_out / fn).write_bytes(blob)

    # Wi-Fi 7 Fig (17cb:1111) firmware & BDFs
    fig_count = 0
    fig_bytes = 0
    for fn, (is_dir, _, _) in sorted(fig_dir.items()):
        if is_dir:
            continue
        blob = fat.read_file(fig_dir, fn)
        fig_count += 1
        fig_bytes += len(blob)
        if not args.list_only:
            fig_out.mkdir(parents=True, exist_ok=True)
            (fig_out / fn).write_bytes(blob)
    print(f"  [WIFI FIG] qcom/hawi/fig/*        ({fig_count} files, {fig_bytes / (1024*1024):.2f} MiB)")

    if args.list_only:
        print("\n(--list-only: verified all sources, no files written)")
    else:
        print(f"\n[DONE] Firmware tree ready at: {hawi_out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
