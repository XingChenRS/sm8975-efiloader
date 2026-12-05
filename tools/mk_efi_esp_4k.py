#!/usr/bin/env python3
"""
Generate a standards-compliant 4 KiB-sector FAT32 image for SM8975 UFS `efi_esp`
(512 MiB by default) and pack it as an Android Sparse image (.simg) so it can be
flashed in < 1 second via Superfastboot (`fastboot flash efi_esp efi_esp_4k.simg`),
completely bypassing Windows' 4K-sector FAT32 formatting limitations.

Pre-populates a clean multiboot directory skeleton:
  /EFI/
  /EFI/BOOT/
  /EFI/Linux/
  /EFI/UniXNU/
  /dtbs/
  /README.TXT

Usage:
  python tools/mk_efi_esp_4k.py --out dist/multiboot-gpt/efi_esp_4k.simg
  python tools/mk_efi_esp_4k.py --out dist/multiboot-gpt/efi_esp_4k.img --raw
"""

from __future__ import annotations

import argparse
import hashlib
import struct
from pathlib import Path

SECTOR_SIZE = 4096
SECTORS_PER_CLUSTER = 1  # 4 KiB cluster -> ~130k clusters on 512 MiB (valid FAT32)
RESERVED_SECTORS = 32
NUM_FATS = 2
BACKUP_BOOT_SECTOR = 6
FSINFO_SECTOR = 1

# Android Sparse Image constants
SPARSE_HEADER_MAGIC = 0xED26FF3A
CHUNK_TYPE_RAW = 0xCAC1
CHUNK_TYPE_DONT_CARE = 0xCAC3

ATTR_VOLUME_ID = 0x08
ATTR_DIRECTORY = 0x10
ATTR_ARCHIVE = 0x20

README_CONTENT = (
    b"SM8975 (NX819J) Multiboot EFI System Partition (4K-sector FAT32)\r\n"
    b"================================================================\r\n"
    b"Directory layout:\r\n"
    b"  \\EFI\\BOOT\\      - Generic EFI loaders (GRUB / systemd-boot)\r\n"
    b"  \\EFI\\Linux\\     - Mainline Linux 7.4+ EFI-stub Image & initramfs\r\n"
    b"  \\EFI\\UniXNU\\    - UniXNU.efi / DarwinBoot / XNU kernel.macho\r\n"
    b"  \\dtbs\\          - Device Tree blobs (hawi-redmagic-nx819j.dtb)\r\n"
)


def compute_fat32_geometry(total_sectors: int) -> tuple[int, int]:
    """Return (fat_sectors_each, total_data_clusters)."""
    fat_sz = 1
    while True:
        data_secs = total_sectors - RESERVED_SECTORS - NUM_FATS * fat_sz
        clusters = data_secs // SECTORS_PER_CLUSTER
        needed = ((clusters + 2) * 4 + SECTOR_SIZE - 1) // SECTOR_SIZE
        if needed == fat_sz:
            break
        fat_sz = needed
    if clusters < 65525:
        raise ValueError(
            f"Volume too small for FAT32 at 4K sectors: only {clusters} clusters (need >= 65525)"
        )
    return fat_sz, clusters


def format_83_name(name: str) -> bytes:
    if name in (".", ".."):
        return name.encode("ascii").ljust(11, b" ")
    if "." in name:
        stem, ext = name.split(".", 1)
    else:
        stem, ext = name, ""
    stem_u = stem.upper()
    ext_u = ext.upper()
    if len(stem_u) > 8 or len(ext_u) > 3:
        raise ValueError(f"Non-8.3 name not supported in minimal generator: {name!r}")
    return stem_u.encode("ascii").ljust(8, b" ") + ext_u.encode("ascii").ljust(3, b" ")


def make_dir_entry(name: str, attr: int, cluster: int, size: int) -> bytes:
    # Fixed deterministic DOS timestamp: 2026-12-05 12:00:00
    dos_time = (12 << 11) | (0 << 5) | 0
    dos_date = ((2026 - 1980) << 9) | (12 << 5) | 5
    return struct.pack(
        "<11sBBBHHHHHHHL",
        format_83_name(name),
        attr,
        0,  # NTRes
        0,  # CrtTimeTenth
        dos_time,
        dos_date,
        dos_date,
        (cluster >> 16) & 0xFFFF,
        dos_time,
        dos_date,
        cluster & 0xFFFF,
        size,
    )


def build_fat32_sectors(
    total_sectors: int, volume_label: str = "EFI_ESP"
) -> tuple[dict[int, bytes], int, int]:
    """Build only the non-zero 4 KiB sectors of the FAT32 filesystem."""
    fat_sz, total_clusters = compute_fat32_geometry(total_sectors)
    data_start_lba = RESERVED_SECTORS + NUM_FATS * fat_sz

    # Allocate clusters sequentially starting at cluster 2 (RootDir):
    #   2: / (root)
    #   3: /EFI
    #   4: /EFI/BOOT
    #   5: /EFI/LINUX
    #   6: /EFI/UNIXNU
    #   7: /DTBS
    #   8: /README.TXT
    cl_root = 2
    cl_efi = 3
    cl_boot = 4
    cl_linux = 5
    cl_unixnu = 6
    cl_dtbs = 7
    cl_readme = 8
    last_alloc_cl = cl_readme
    used_clusters = last_alloc_cl - 2 + 1
    free_clusters = total_clusters - used_clusters
    next_free_cl = last_alloc_cl + 1

    label_bytes = volume_label.upper().encode("ascii")[:11].ljust(11, b" ")
    vol_id = 0x534D8975  # "SM\x89\x75"

    # Sector 0: FAT32 BPB (4 KiB sector)
    bpb = bytearray(SECTOR_SIZE)
    bpb[0:3] = b"\xEB\x58\x90"
    bpb[3:11] = b"MSDOS5.0"
    struct.pack_into(
        "<HBHBHHBHHHLL",
        bpb,
        11,
        SECTOR_SIZE,  # BytsPerSec = 4096
        SECTORS_PER_CLUSTER,  # SecPerClus = 1
        RESERVED_SECTORS,  # RsvdSecCnt = 32
        NUM_FATS,  # NumFATs = 2
        0,  # RootEntCnt = 0 (FAT32)
        0,  # TotSec16 = 0
        0xF8,  # Media = fixed disk
        0,  # FATSz16 = 0
        63,  # SecPerTrk
        255,  # NumHeads
        0,  # HiddSec
        total_sectors,  # TotSec32
    )
    struct.pack_into(
        "<LHHLHH12sBBBL11s8s",
        bpb,
        36,
        fat_sz,  # FATSz32
        0,  # ExtFlags
        0,  # FSVer
        cl_root,  # RootClus = 2
        FSINFO_SECTOR,  # FSInfo = 1
        BACKUP_BOOT_SECTOR,  # BkBootSec = 6
        b"\x00" * 12,
        0x80,  # DrvNum
        0,  # Reserved1
        0x29,  # BootSig
        vol_id,  # VolID
        label_bytes,  # VolLab
        b"FAT32   ",  # FilSysType
    )
    bpb[510:512] = b"\x55\xAA"

    # Sector 1: FSInfo
    fsi = bytearray(SECTOR_SIZE)
    struct.pack_into("<I", fsi, 0, 0x41615252)  # LeadSig "RRaA"
    struct.pack_into("<I", fsi, 484, 0x61417272)  # StrucSig "rrAa"
    struct.pack_into("<I", fsi, 488, free_clusters)
    struct.pack_into("<I", fsi, 492, next_free_cl)
    struct.pack_into("<I", fsi, 508, 0xAA550000)  # TrailSig

    # FAT sector 0 (first 1024 cluster entries, covers clusters 0..8)
    fat0 = bytearray(SECTOR_SIZE)
    fat_entries = {
        0: 0x0FFFFFF8,
        1: 0x0FFFFFFF,
        cl_root: 0x0FFFFFFF,
        cl_efi: 0x0FFFFFFF,
        cl_boot: 0x0FFFFFFF,
        cl_linux: 0x0FFFFFFF,
        cl_unixnu: 0x0FFFFFFF,
        cl_dtbs: 0x0FFFFFFF,
        cl_readme: 0x0FFFFFFF,
    }
    for cl, val in fat_entries.items():
        struct.pack_into("<I", fat0, cl * 4, val)

    def make_dir_sector(entries: list[bytes]) -> bytes:
        sec = bytearray(SECTOR_SIZE)
        for i, ent in enumerate(entries):
            sec[i * 32 : (i + 1) * 32] = ent
        return bytes(sec)

    def make_subdir(self_cl: int, parent_cl: int, children: list[bytes]) -> bytes:
        # FAT32 spec: parent pointer to root directory uses cluster 0
        p_cl = 0 if parent_cl == cl_root else parent_cl
        return make_dir_sector(
            [
                make_dir_entry(".", ATTR_DIRECTORY, self_cl, 0),
                make_dir_entry("..", ATTR_DIRECTORY, p_cl, 0),
                *children,
            ]
        )

    root_sec = make_dir_sector(
        [
            make_dir_entry(volume_label[:8], ATTR_VOLUME_ID, 0, 0),
            make_dir_entry("EFI", ATTR_DIRECTORY, cl_efi, 0),
            make_dir_entry("DTBS", ATTR_DIRECTORY, cl_dtbs, 0),
            make_dir_entry("README.TXT", ATTR_ARCHIVE, cl_readme, len(README_CONTENT)),
        ]
    )
    efi_sec = make_subdir(
        cl_efi,
        cl_root,
        [
            make_dir_entry("BOOT", ATTR_DIRECTORY, cl_boot, 0),
            make_dir_entry("LINUX", ATTR_DIRECTORY, cl_linux, 0),
            make_dir_entry("UNIXNU", ATTR_DIRECTORY, cl_unixnu, 0),
        ],
    )
    boot_sec = make_subdir(cl_boot, cl_efi, [])
    linux_sec = make_subdir(cl_linux, cl_efi, [])
    unixnu_sec = make_subdir(cl_unixnu, cl_efi, [])
    dtbs_sec = make_subdir(cl_dtbs, cl_root, [])

    readme_sec = bytearray(SECTOR_SIZE)
    readme_sec[: len(README_CONTENT)] = README_CONTENT

    sectors: dict[int, bytes] = {
        0: bytes(bpb),
        FSINFO_SECTOR: bytes(fsi),
        BACKUP_BOOT_SECTOR: bytes(bpb),
        BACKUP_BOOT_SECTOR + 1: bytes(fsi),
        RESERVED_SECTORS: bytes(fat0),
        RESERVED_SECTORS + fat_sz: bytes(fat0),
        data_start_lba + (cl_root - 2): root_sec,
        data_start_lba + (cl_efi - 2): efi_sec,
        data_start_lba + (cl_boot - 2): boot_sec,
        data_start_lba + (cl_linux - 2): linux_sec,
        data_start_lba + (cl_unixnu - 2): unixnu_sec,
        data_start_lba + (cl_dtbs - 2): dtbs_sec,
        data_start_lba + (cl_readme - 2): bytes(readme_sec),
    }
    return sectors, fat_sz, total_clusters


def write_sparse_image(out_path: Path, total_sectors: int, non_zero_sectors: dict[int, bytes]) -> None:
    """Write an Android Sparse image (4 KiB block size) using RAW and DONT_CARE chunks."""
    # Group contiguous runs up to the highest written sector, then DONT_CARE to the end.
    # For safety on newly allocated partitions, explicitly emit zero-filled RAW for the
    # reserved + FAT + first data region (so stale garbage in FAT tables is impossible),
    # and DONT_CARE for the remaining data clusters (already verified all-zero on LUN4).
    max_raw_lba = max(non_zero_sectors.keys())
    raw_block_count = max_raw_lba + 1
    tail_skip_blocks = total_sectors - raw_block_count

    chunks: list[tuple[int, int, bytes]] = []
    raw_payload = bytearray(raw_block_count * SECTOR_SIZE)
    for lba, data in non_zero_sectors.items():
        raw_payload[lba * SECTOR_SIZE : (lba + 1) * SECTOR_SIZE] = data
    chunks.append((CHUNK_TYPE_RAW, raw_block_count, bytes(raw_payload)))
    if tail_skip_blocks > 0:
        chunks.append((CHUNK_TYPE_DONT_CARE, tail_skip_blocks, b""))

    # Sparse header (28 bytes)
    sparse_hdr = struct.pack(
        "<IHHHHIIII",
        SPARSE_HEADER_MAGIC,
        1,  # major_version
        0,  # minor_version
        28,  # file_hdr_sz
        12,  # chunk_hdr_sz
        SECTOR_SIZE,  # blk_sz = 4096
        total_sectors,  # total_blks
        len(chunks),  # total_chunks
        0,  # image_checksum (0 = unused)
    )

    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("wb") as f:
        f.write(sparse_hdr)
        for ctype, nblks, payload in chunks:
            chdr = struct.pack("<HHII", ctype, 0, nblks, 12 + len(payload))
            f.write(chdr)
            if payload:
                f.write(payload)


def verify_sparse_image(path: Path, expected_sectors: int) -> None:
    raw = path.read_bytes()
    magic, maj, minv, fhdr, chdr, blk_sz, tot_blks, tot_chunks, _ = struct.unpack_from(
        "<IHHHHIIII", raw, 0
    )
    assert magic == SPARSE_HEADER_MAGIC
    assert maj == 1 and minv == 0 and fhdr == 28 and chdr == 12
    assert blk_sz == SECTOR_SIZE and tot_blks == expected_sectors

    pos = fhdr
    covered = 0
    first_raw = b""
    for idx in range(tot_chunks):
        ctype, _, nblks, total_sz = struct.unpack_from("<HHII", raw, pos)
        payload = raw[pos + chdr : pos + total_sz]
        if ctype == CHUNK_TYPE_RAW:
            assert len(payload) == nblks * blk_sz
            if idx == 0:
                first_raw = payload
        elif ctype == CHUNK_TYPE_DONT_CARE:
            assert len(payload) == 0
        else:
            raise AssertionError(f"Unexpected chunk type 0x{ctype:x}")
        covered += nblks
        pos += total_sz
    assert pos == len(raw) and covered == expected_sectors

    # Verify BPB and FSInfo inside unpacked sector 0 & 1
    assert first_raw[510:512] == b"\x55\xAA"
    bps = struct.unpack_from("<H", first_raw, 11)[0]
    tot32 = struct.unpack_from("<I", first_raw, 32)[0]
    fatsz = struct.unpack_from("<I", first_raw, 36)[0]
    assert bps == SECTOR_SIZE and tot32 == expected_sectors
    assert first_raw[82:90] == b"FAT32   "
    assert struct.unpack_from("<I", first_raw, SECTOR_SIZE)[0] == 0x41615252
    # Verify FAT1 == FAT2
    f1 = first_raw[RESERVED_SECTORS * SECTOR_SIZE : (RESERVED_SECTORS + fatsz) * SECTOR_SIZE]
    f2 = first_raw[
        (RESERVED_SECTORS + fatsz) * SECTOR_SIZE : (RESERVED_SECTORS + 2 * fatsz) * SECTOR_SIZE
    ]
    assert f1 == f2


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Build a 4 KiB-sector FAT32 EFI System Partition image for SM8975 UFS."
    )
    ap.add_argument(
        "--size-mib",
        type=int,
        default=512,
        help="Partition size in MiB (must match efi_esp GPT size; default: 512)",
    )
    ap.add_argument("--label", default="EFI_ESP", help="FAT32 volume label (max 11 ASCII chars)")
    ap.add_argument(
        "--out",
        type=Path,
        default=Path("dist/multiboot-gpt/efi_esp_4k.simg"),
        help="Output path",
    )
    ap.add_argument(
        "--raw",
        action="store_true",
        help="Write full raw image instead of Android Sparse (.simg)",
    )
    args = ap.parse_args()

    total_bytes = args.size_mib * 1024 * 1024
    total_sectors = total_bytes // SECTOR_SIZE
    sectors, fat_sz, clusters = build_fat32_sectors(total_sectors, args.label)

    if args.raw:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        with args.out.open("wb") as f:
            f.truncate(total_bytes)
            for lba, data in sorted(sectors.items()):
                f.seek(lba * SECTOR_SIZE)
                f.write(data)
    else:
        write_sparse_image(args.out, total_sectors, sectors)
        verify_sparse_image(args.out, total_sectors)

    sha = hashlib.sha256(args.out.read_bytes()).hexdigest()
    print(
        f"[OK] Built 4K-sector FAT32 {args.out} ({args.out.stat().st_size} B on disk, "
        f"logical={args.size_mib} MiB, sectors={total_sectors}, fat_sz={fat_sz}, "
        f"clusters={clusters})"
    )
    print(f"     SHA-256: {sha}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
