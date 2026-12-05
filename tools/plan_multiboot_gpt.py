#!/usr/bin/env python3
"""
Lossless SM8975 (NX819J) LUN4 Tail-Region Multiboot GPT Planner & Validator.

Creates a verified multiboot GPT for UFS LUN4 strictly inside the unallocated
tail region (LBA 934297..1572857, ~2494 MiB) using the 3 free GPT entry slots
(125..127), leaving all 125 existing Android partitions (slots 0..124) 100%
byte-for-byte untouched.

WARNING:
  NEVER use `fastboot flash partition:4` to apply a lossless GPT!
  Qualcomm ABL's WriteGpt() calls ErasePartition() on the entire LUN first.
  Apply ONLY via:
    - EDL rawprogram4_multiboot_gpt_only.xml (writes only LBA 0..5 & tail 5 sectors), OR
    - UEFI USB Mass Storage (Export Whole LUN 4 RW) + host sgdisk/dd of GPT sectors only.

Usage:
  python tools/plan_multiboot_gpt.py --verify
  python tools/plan_multiboot_gpt.py --out-dir dist/multiboot-gpt --layout dual
  python tools/plan_multiboot_gpt.py --out-dir dist/multiboot-gpt --layout split --esp-mib 512 --linux-mib 1024
"""

from __future__ import annotations

import argparse
import hashlib
import struct
import uuid
import zlib
from pathlib import Path

SECTOR_SIZE = 4096
GPT_HEADER_SIZE = 92
GPT_ENTRY_SIZE = 128

# Standard GPT Partition Type GUIDs
# IMPORTANT: On SM8975 (Hawi), stock `android_esp_a` (LUN4 slot 50) uses the
# standard EFI System Partition GUID (C12A7328-F81F-11D2-BA4B-00A0C93EC93B) as
# the unique PIL lookup key for ABL_IMAGE (OSLoaderApp -> ProcessPil).
# Creating a second partition with C12A7328-... on LUN4 breaks OSLoaderApp!
# Therefore `efi_esp` MUST use Microsoft Basic Data (EBD0A0A2-...) instead:
# UEFI FatDxe, BootMenu.efi, GRUB, Linux, UniXNU, and Windows all mount FAT32
# on Basic Data seamlessly without colliding with `android_esp_a`.
GUID_FORBIDDEN_ANDROID_ESP = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
GUID_LINUX_FS = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4")
GUID_BASIC_DATA = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")

# Deterministic Unique Partition GUIDs (UUIDv5 under fixed project namespace)
PROJECT_NS = uuid.UUID("7c41a8e2-3b19-4d77-912f-608a5c314e77")


def crc32_le(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def pack_gpt_entry(
    type_guid: uuid.UUID,
    unique_guid: uuid.UUID,
    start_lba: int,
    end_lba: int,
    attrs: int,
    name: str,
) -> bytes:
    name_utf16 = name.encode("utf-16le")
    if len(name_utf16) > 72:
        raise ValueError(f"Partition name too long for GPT: {name!r}")
    name_field = name_utf16.ljust(72, b"\x00")
    return (
        type_guid.bytes_le
        + unique_guid.bytes_le
        + struct.pack("<QQQ", start_lba, end_lba, attrs)
        + name_field
    )


def parse_gpt_header(buf: bytes) -> dict:
    hdr = buf[:GPT_HEADER_SIZE]
    (
        sig,
        rev,
        hsz,
        crc,
        rsvd,
        cur_lba,
        bak_lba,
        first_lba,
        last_lba,
        disk_guid,
        ent_lba,
        num_ents,
        ent_sz,
        ent_crc,
    ) = struct.unpack("<8sIIIIQQQQ16sQIII", hdr)
    if sig != b"EFI PART":
        raise ValueError(f"Invalid GPT signature: {sig!r}")
    # Verify header CRC32
    zeroed = bytearray(hdr)
    zeroed[16:20] = b"\x00\x00\x00\x00"
    calc_crc = crc32_le(bytes(zeroed))
    if calc_crc != crc:
        raise ValueError(f"GPT header CRC mismatch: stored=0x{crc:08x}, calc=0x{calc_crc:08x}")
    return {
        "sig": sig,
        "rev": rev,
        "hsz": hsz,
        "crc": crc,
        "cur_lba": cur_lba,
        "bak_lba": bak_lba,
        "first_lba": first_lba,
        "last_lba": last_lba,
        "disk_guid": uuid.UUID(bytes_le=disk_guid),
        "ent_lba": ent_lba,
        "num_ents": num_ents,
        "ent_sz": ent_sz,
        "ent_crc": ent_crc,
    }


def rebuild_header(orig_sector: bytes, new_ent_crc: int) -> bytes:
    sec = bytearray(orig_sector)
    struct.pack_into("<I", sec, 88, new_ent_crc)
    sec[16:20] = b"\x00\x00\x00\x00"
    new_hdr_crc = crc32_le(bytes(sec[:GPT_HEADER_SIZE]))
    struct.pack_into("<I", sec, 16, new_hdr_crc)
    return bytes(sec)


def align_up(val: int, align: int) -> int:
    return ((val + align - 1) // align) * align


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Generate & verify lossless LUN4 tail-region multiboot GPT for SM8975."
    )
    ap.add_argument("--main", type=Path, default=Path("images/gpt_main4.bin"))
    ap.add_argument("--backup", type=Path, default=Path("images/gpt_backup4.bin"))
    ap.add_argument(
        "--layout",
        choices=["dual", "split"],
        default="dual",
        help="dual: efi_esp (512M) + alt_os (rest, 1 slot free); "
        "split: efi_esp + linux_root + unixnu_os (uses all 3 free slots)",
    )
    ap.add_argument("--esp-mib", type=int, default=512, help="Size of efi_esp in MiB (default: 512)")
    ap.add_argument(
        "--linux-mib",
        type=int,
        default=1024,
        help="Size of linux_root in MiB when --layout=split (default: 1024)",
    )
    ap.add_argument(
        "--out-dir",
        type=Path,
        default=Path("dist/multiboot-gpt"),
        help="Output directory for generated GPT binaries and EDL XMLs",
    )
    ap.add_argument(
        "--verify",
        action="store_true",
        help="Dry-run plan & verify without writing output files",
    )
    args = ap.parse_args()

    main_raw = args.main.read_bytes()
    bak_raw = args.backup.read_bytes()
    if len(main_raw) != 6 * SECTOR_SIZE:
        raise SystemExit(f"Expected 24576-byte gpt_main4.bin, got {len(main_raw)}")
    if len(bak_raw) != 5 * SECTOR_SIZE:
        raise SystemExit(f"Expected 20480-byte gpt_backup4.bin, got {len(bak_raw)}")

    mbr_sec = main_raw[0:SECTOR_SIZE]
    pri_hdr_sec = main_raw[SECTOR_SIZE : 2 * SECTOR_SIZE]
    pri_ents = bytearray(main_raw[2 * SECTOR_SIZE : 6 * SECTOR_SIZE])
    bak_hdr_sec = bak_raw[4 * SECTOR_SIZE : 5 * SECTOR_SIZE]

    pri = parse_gpt_header(pri_hdr_sec)
    bak = parse_gpt_header(bak_hdr_sec)

    assert pri["num_ents"] == 128 and pri["ent_sz"] == GPT_ENTRY_SIZE
    assert crc32_le(bytes(pri_ents)) == pri["ent_crc"], "Stock primary entry CRC mismatch!"
    assert pri["ent_crc"] == bak["ent_crc"], "Stock primary and backup header entry CRC mismatch!"

    # Verify exact backup geometry on LUN4:
    # ent_lba..ent_lba+3 (4 sectors) + padding sectors (if any) + cur_lba (1 sector).
    ent_sectors = (pri["num_ents"] * pri["ent_sz"]) // SECTOR_SIZE
    bak_start_lba = bak["ent_lba"]
    bak_total_sectors = bak["cur_lba"] - bak_start_lba + 1
    bak_pad_sectors = bak_total_sectors - ent_sectors - 1
    assert bak_pad_sectors >= 0, f"Invalid backup GPT layout: {bak}"
    # Confirm bak_raw (5-sector tail dump) matches tail of pri_ents
    tail_offset_sectors = (bak["cur_lba"] - 4) - bak_start_lba
    if 0 <= tail_offset_sectors < ent_sectors:
        overlap_sectors = min(ent_sectors - tail_offset_sectors, 4)
        assert (
            bak_raw[: overlap_sectors * SECTOR_SIZE]
            == pri_ents[
                tail_offset_sectors * SECTOR_SIZE : (tail_offset_sectors + overlap_sectors) * SECTOR_SIZE
            ]
        ), "Backup dump overlapping sectors do not match primary entry array!"

    # Inspect existing 128 slots
    used_slots = []
    free_slots = []
    max_used_lba = pri["first_lba"] - 1
    for i in range(pri["num_ents"]):
        ent = pri_ents[i * GPT_ENTRY_SIZE : (i + 1) * GPT_ENTRY_SIZE]
        if ent[:16] == b"\x00" * 16:
            free_slots.append(i)
        else:
            slba, elba, _ = struct.unpack_from("<QQQ", ent, 32)
            name = ent[56:128].decode("utf-16le", "ignore").rstrip("\x00")
            used_slots.append((i, name, slba, elba))
            if elba > max_used_lba:
                max_used_lba = elba

    print(f"Stock LUN4 GPT verified OK (Disk GUID: {pri['disk_guid']})")
    print(f"  Used slots   : {len(used_slots)} / {pri['num_ents']} (free slots: {free_slots})")
    print(f"  Last used LBA: {max_used_lba} ({used_slots[-1][1]})")
    print(
        f"  Unalloc tail : LBA {max_used_lba + 1}..{pri['last_lba']} "
        f"({(pri['last_lba'] - max_used_lba) * SECTOR_SIZE / (1024*1024):.2f} MiB)"
    )

    # Align new region start to 1 MiB boundary (256 x 4 KiB sectors), AND
    # reserve a 1 MiB safety guard band at the tail before Backup GPT so we
    # stay strictly inside the device-verified all-zero zone (LBA 934400..1572607)
    # and never touch LBA 1572855..1572857 (which holds 115 bytes of residual
    # Qualcomm/Android GPT slot attribute bytes observed on live NX819J).
    sectors_per_mib = (1024 * 1024) // SECTOR_SIZE
    tail_start = align_up(max_used_lba + 1, sectors_per_mib)
    tail_end = ((pri["last_lba"] // sectors_per_mib) * sectors_per_mib) - 1
    if tail_end > pri["last_lba"] - 64:
        tail_end -= sectors_per_mib
    avail_sectors = tail_end - tail_start + 1
    print(
        f"  Safe zero-verified alloc zone: LBA {tail_start}..{tail_end} "
        f"({avail_sectors * SECTOR_SIZE / (1024*1024):.2f} MiB; "
        f"tail guard LBA {tail_end + 1}..{pri['last_lba']} untouched)"
    )

    esp_sectors = args.esp_mib * sectors_per_mib
    planned: list[tuple[str, uuid.UUID, int, int]] = []

    if args.layout == "dual":
        if len(free_slots) < 2:
            raise SystemExit("Need at least 2 free GPT slots for dual layout")
        esp_start = tail_start
        esp_end = esp_start + esp_sectors - 1
        os_start = esp_end + 1
        os_end = tail_end
        if os_start >= os_end:
            raise SystemExit("--esp-mib leaves no space for alt_os")
        planned = [
            ("efi_esp", GUID_BASIC_DATA, esp_start, esp_end),
            ("alt_os", GUID_LINUX_FS, os_start, os_end),
        ]
    else:
        if len(free_slots) < 3:
            raise SystemExit("Need 3 free GPT slots for split layout")
        linux_sectors = args.linux_mib * sectors_per_mib
        esp_start = tail_start
        esp_end = esp_start + esp_sectors - 1
        lin_start = esp_end + 1
        lin_end = lin_start + linux_sectors - 1
        xnu_start = lin_end + 1
        xnu_end = tail_end
        if xnu_start >= xnu_end:
            raise SystemExit("--esp-mib + --linux-mib leaves no space for unixnu_os")
        planned = [
            ("efi_esp", GUID_BASIC_DATA, esp_start, esp_end),
            ("linux_root", GUID_LINUX_FS, lin_start, lin_end),
            ("unixnu_os", GUID_BASIC_DATA, xnu_start, xnu_end),
        ]

    # Safety assertion: never collide with any existing stock PartitionTypeGUID
    # (especially android_esp_a's C12A7328-... used by OSLoaderApp PIL lookup!)
    stock_type_guids = {
        uuid.UUID(bytes_le=bytes(pri_ents[s * GPT_ENTRY_SIZE : s * GPT_ENTRY_SIZE + 16]))
        for s, _, _, _ in used_slots
    }
    for name, tguid, _, _ in planned:
        assert tguid != GUID_FORBIDDEN_ANDROID_ESP, (
            f"SAFETY VIOLATION: {name} must not use C12A7328-... (collides with android_esp_a PIL!)"
        )
        assert tguid not in stock_type_guids, (
            f"SAFETY VIOLATION: {name} TypeGUID {tguid} collides with an existing stock LUN4 partition!"
        )

    # Build new entry array strictly in the free slots
    new_ents = bytearray(pri_ents)
    print(f"\nPlanned lossless tail partitions (layout={args.layout}, 1 MiB aligned from LBA {tail_start}):")
    for idx, (name, tguid, slba, elba) in enumerate(planned):
        slot = free_slots[idx]
        uguid = uuid.uuid5(PROJECT_NS, f"sm8975-lun4-{name}")
        entry_bytes = pack_gpt_entry(tguid, uguid, slba, elba, 0, name)
        new_ents[slot * GPT_ENTRY_SIZE : (slot + 1) * GPT_ENTRY_SIZE] = entry_bytes
        sz_mib = (elba - slba + 1) * SECTOR_SIZE / (1024 * 1024)
        print(
            f"  Slot {slot:3d}: {name:12s} LBA {slba:7d}..{elba:7d} "
            f"({elba - slba + 1:7d} secs = {sz_mib:7.2f} MiB)  GUID={uguid}"
        )

    # Safety assertion: every single original Android partition slot is 100% identical
    for slot, name, slba, elba in used_slots:
        off = slot * GPT_ENTRY_SIZE
        assert new_ents[off : off + GPT_ENTRY_SIZE] == pri_ents[off : off + GPT_ENTRY_SIZE], (
            f"SAFETY VIOLATION: stock slot {slot} ({name}) was modified!"
        )

    # Verify zero overlap with any stock partition or outside usable range
    for name, _, slba, elba in planned:
        assert slba > max_used_lba, f"{name} overlaps stock partitions!"
        assert elba <= pri["last_lba"], f"{name} exceeds LastUsableLBA!"

    new_ent_crc = crc32_le(bytes(new_ents))
    new_pri_hdr = rebuild_header(pri_hdr_sec, new_ent_crc)
    new_bak_hdr = rebuild_header(bak_hdr_sec, new_ent_crc)

    # Re-parse both new headers to verify CRC32 integrity
    v_pri = parse_gpt_header(new_pri_hdr)
    v_bak = parse_gpt_header(new_bak_hdr)
    assert v_pri["ent_crc"] == new_ent_crc and v_bak["ent_crc"] == new_ent_crc
    assert v_pri["bak_lba"] == pri["bak_lba"] and v_bak["cur_lba"] == bak["cur_lba"]

    new_main = mbr_sec + new_pri_hdr + bytes(new_ents)
    new_bak_full = bytes(new_ents) + (b"\x00" * (bak_pad_sectors * SECTOR_SIZE)) + new_bak_hdr
    stock_bak_full = bytes(pri_ents) + (b"\x00" * (bak_pad_sectors * SECTOR_SIZE)) + bak_hdr_sec
    assert len(new_main) == 6 * SECTOR_SIZE
    assert len(new_bak_full) == bak_total_sectors * SECTOR_SIZE

    print("\n[VERIFY OK] All 125 stock Android GPT entries are byte-for-byte preserved.")
    print(f"[VERIFY OK] Primary & Backup GPT CRC32 valid (entry_crc=0x{new_ent_crc:08x}).")
    print(
        f"[VERIFY OK] Backup GPT span: LBA {bak_start_lba}..{bak['cur_lba']} "
        f"({bak_total_sectors} sectors = {len(new_bak_full)} B; "
        f"entries={ent_sectors}s + pad={bak_pad_sectors}s + hdr=1s)"
    )

    if args.verify:
        print("\n(--verify mode: no files written)")
        return 0

    args.out_dir.mkdir(parents=True, exist_ok=True)
    out_main = args.out_dir / f"gpt_main4_multiboot_{args.layout}.bin"
    out_bak = args.out_dir / f"gpt_backup4_multiboot_{args.layout}_full{bak_total_sectors}s.bin"
    out_stock_main = args.out_dir / "gpt_main4_stock.bin"
    out_stock_bak = args.out_dir / f"gpt_backup4_stock_full{bak_total_sectors}s.bin"
    out_xml = args.out_dir / f"rawprogram4_multiboot_{args.layout}_gpt_only.xml"
    out_restore_xml = args.out_dir / "rawprogram4_restore_stock_gpt_only.xml"

    out_main.write_bytes(new_main)
    out_bak.write_bytes(new_bak_full)
    out_stock_main.write_bytes(main_raw)
    out_stock_bak.write_bytes(stock_bak_full)

    xml_tpl = (
        '<?xml version="1.0" ?>\n'
        "<data>\n"
        f'  <program filename="{out_main.name}" label="PrimaryGPT" '
        f'physical_partition_number="4" start_sector="0" num_partition_sectors="6" '
        f'SECTOR_SIZE_IN_BYTES="4096"/>\n'
        f'  <program filename="{out_bak.name}" label="BackupGPT" '
        f'physical_partition_number="4" start_sector="{bak_start_lba}" '
        f'num_partition_sectors="{bak_total_sectors}" '
        f'SECTOR_SIZE_IN_BYTES="4096"/>\n'
        "</data>\n"
    )
    out_xml.write_text(xml_tpl, encoding="utf-8")

    restore_xml = (
        '<?xml version="1.0" ?>\n'
        "<data>\n"
        f'  <program filename="{out_stock_main.name}" label="PrimaryGPT" '
        f'physical_partition_number="4" start_sector="0" num_partition_sectors="6" '
        f'SECTOR_SIZE_IN_BYTES="4096"/>\n'
        f'  <program filename="{out_stock_bak.name}" label="BackupGPT" '
        f'physical_partition_number="4" start_sector="{bak_start_lba}" '
        f'num_partition_sectors="{bak_total_sectors}" '
        f'SECTOR_SIZE_IN_BYTES="4096"/>\n'
        "</data>\n"
    )
    out_restore_xml.write_text(restore_xml, encoding="utf-8")

    print(f"\nGenerated lossless GPT artifacts in {args.out_dir}:")
    for p in (out_main, out_bak, out_stock_main, out_stock_bak, out_xml, out_restore_xml):
        sha = hashlib.sha256(p.read_bytes()).hexdigest()
        print(f"  {p.name:48s} {p.stat().st_size:6d} B  sha256={sha[:16]}...")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
