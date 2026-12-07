#!/usr/bin/env python3
"""
SM8975 (NX819J) LUN0 Userdata Shrink & 64 GiB iOS Partition Planner.

Shrinks stock LUN0 Slot 11 (`userdata`) by 64 GiB (leaving ~147.94 GiB for
Android 17) and allocates Slot 12 (`ios_userdata`, exact 64.00 GiB, 1 MiB
aligned) at the tail of LUN0 for UniXNU iOS 27 SHNGROOT (OS + SystemOS + Data).
All stock partitions 0..10 (`ssd`, `persist`, `misc`, `parameter`, `keystore`,
`frp`, `super`, `vbmeta_system_a/b`, `metadata`, `rawdump`) remain 100%
byte-for-byte untouched.

After flashing the updated LUN0 GPT, wipe `metadata` + format `userdata` once
(via Android Recovery -> Format Data or `fastboot -w`) so Android 17 rebuilds
its F2FS + ICE encrypted `/data` cleanly at the new 147.94 GiB size.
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

GUID_BASIC_DATA = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")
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
    name_field = name.encode("utf-16le").ljust(72, b"\x00")
    return (
        type_guid.bytes_le
        + unique_guid.bytes_le
        + struct.pack("<QQQ", start_lba, end_lba, attrs)
        + name_field
    )


def parse_gpt_header(buf: bytes) -> dict:
    hdr = buf[:GPT_HEADER_SIZE]
    (
        sig, rev, hsz, crc, rsvd, cur_lba, bak_lba, first_lba, last_lba,
        disk_guid, ent_lba, num_ents, ent_sz, ent_crc
    ) = struct.unpack("<8sIIIIQQQQ16sQIII", hdr)
    if sig != b"EFI PART":
        raise ValueError(f"Invalid GPT signature: {sig!r}")
    zeroed = bytearray(hdr)
    zeroed[16:20] = b"\x00\x00\x00\x00"
    if crc32_le(bytes(zeroed)) != crc:
        raise ValueError("GPT header CRC32 mismatch")
    return {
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
    struct.pack_into("<I", sec, 16, crc32_le(bytes(sec[:GPT_HEADER_SIZE])))
    return bytes(sec)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--main", type=Path, default=Path("images/gpt_main0.bin"))
    ap.add_argument("--backup", type=Path, default=Path("images/gpt_backup0.bin"))
    ap.add_argument("--ios-gib", type=int, default=64)
    ap.add_argument("--ios-name", type=str, default="ios_userdata")
    ap.add_argument("--out-dir", type=Path, default=Path("dist/lun0-ios64g"))
    ap.add_argument("--write-images-copy", action="store_true", default=True)
    args = ap.parse_args()

    main_raw = args.main.read_bytes()
    bak_raw = args.backup.read_bytes()
    assert len(main_raw) == 6 * SECTOR_SIZE
    assert len(bak_raw) == 5 * SECTOR_SIZE

    mbr_sec = main_raw[0:SECTOR_SIZE]
    pri_hdr_sec = main_raw[SECTOR_SIZE : 2 * SECTOR_SIZE]
    bak_hdr_sec = bak_raw[4 * SECTOR_SIZE : 5 * SECTOR_SIZE]

    pri = parse_gpt_header(pri_hdr_sec)
    bak = parse_gpt_header(bak_hdr_sec)
    assert pri["num_ents"] == 32 and pri["ent_sz"] == GPT_ENTRY_SIZE

    ent_sectors = (pri["num_ents"] * pri["ent_sz"]) // SECTOR_SIZE  # 1 sector (4096 B) on LUN0!
    pri_ents = bytearray(main_raw[2 * SECTOR_SIZE : (2 + ent_sectors) * SECTOR_SIZE])
    pri_pad = main_raw[(2 + ent_sectors) * SECTOR_SIZE : 6 * SECTOR_SIZE]
    assert crc32_le(bytes(pri_ents)) == pri["ent_crc"]

    bak_start_lba = bak["ent_lba"]  # 61025274
    bak_total_sectors = bak["cur_lba"] - bak_start_lba + 1  # 6 sectors (61025274..61025279)
    bak_pad_sectors = bak_total_sectors - ent_sectors - 1  # 4 zero-padding sectors

    # Verify Slot 11 is userdata and Slot 12..31 are free
    ud_off = 11 * GPT_ENTRY_SIZE
    ud_ent = bytes(pri_ents[ud_off : ud_off + GPT_ENTRY_SIZE])
    ud_type = uuid.UUID(bytes_le=ud_ent[0:16])
    ud_uniq = uuid.UUID(bytes_le=ud_ent[16:32])
    ud_slba, ud_elba, ud_attrs = struct.unpack_from("<QQQ", ud_ent, 32)
    ud_name = ud_ent[56:128].decode("utf-16le").rstrip("\x00")
    assert ud_name == "userdata", f"Expected Slot 11 to be userdata, got {ud_name!r}"
    for s in range(12, 32):
        assert pri_ents[s * GPT_ENTRY_SIZE : s * GPT_ENTRY_SIZE + 16] == b"\x00" * 16

    sectors_per_mib = (1024 * 1024) // SECTOR_SIZE  # 256
    ios_sectors = args.ios_gib * 1024 * sectors_per_mib  # 16,777,216 sectors for 64 GiB

    # Align end of ios_userdata to 1 MiB boundary leaving a clean tail guard before Backup GPT
    tail_end = ((pri["last_lba"] // sectors_per_mib) * sectors_per_mib) - 1  # 61025023
    ios_start = tail_end - ios_sectors + 1  # 44247808 (exact 1 MiB multiple!)
    new_ud_elba = ios_start - 1  # 44247807
    new_ud_sectors = new_ud_elba - ud_slba + 1  # 38,781,664 sectors (147.94 GiB)
    assert ios_start % sectors_per_mib == 0
    assert new_ud_sectors > 32 * 1024 * sectors_per_mib, "Too little space left for Android userdata!"

    new_ents = bytearray(pri_ents)
    # Update Slot 11 (userdata): preserve TypeGUID, UniqueGUID, Attrs, StartLBA; update EndLBA only!
    new_ents[ud_off : ud_off + GPT_ENTRY_SIZE] = pack_gpt_entry(
        ud_type, ud_uniq, ud_slba, new_ud_elba, ud_attrs, "userdata"
    )
    # Populate Slot 12 (ios_userdata)
    ios_uguid = uuid.uuid5(PROJECT_NS, f"sm8975-lun0-{args.ios_name}")
    new_ents[12 * GPT_ENTRY_SIZE : 13 * GPT_ENTRY_SIZE] = pack_gpt_entry(
        GUID_BASIC_DATA, ios_uguid, ios_start, tail_end, 0, args.ios_name
    )

    # Verify Slots 0..10 are 100% untouched byte-for-byte!
    assert new_ents[: 11 * GPT_ENTRY_SIZE] == pri_ents[: 11 * GPT_ENTRY_SIZE]

    new_ent_crc = crc32_le(bytes(new_ents))
    new_pri_hdr = rebuild_header(pri_hdr_sec, new_ent_crc)
    new_bak_hdr = rebuild_header(bak_hdr_sec, new_ent_crc)
    parse_gpt_header(new_pri_hdr)
    parse_gpt_header(new_bak_hdr)

    new_main = mbr_sec + new_pri_hdr + bytes(new_ents) + pri_pad
    new_bak_full6 = bytes(new_ents) + (b"\x00" * (bak_pad_sectors * SECTOR_SIZE)) + new_bak_hdr
    stock_bak_full6 = bytes(pri_ents) + (b"\x00" * (bak_pad_sectors * SECTOR_SIZE)) + bak_hdr_sec
    assert len(new_main) == 6 * SECTOR_SIZE
    assert len(new_bak_full6) == 6 * SECTOR_SIZE

    args.out_dir.mkdir(parents=True, exist_ok=True)
    out_main = args.out_dir / "gpt_main0_ios64g.bin"
    out_bak6 = args.out_dir / "gpt_backup0_ios64g_full6s.bin"
    out_stock_main = args.out_dir / "gpt_main0_stock.bin"
    out_stock_bak6 = args.out_dir / "gpt_backup0_stock_full6s.bin"
    out_gpt_xml = args.out_dir / "rawprogram0_ios64g_gpt_only.xml"
    out_restore_xml = args.out_dir / "rawprogram0_restore_stock_gpt_only.xml"

    out_main.write_bytes(new_main)
    out_bak6.write_bytes(new_bak_full6)
    out_stock_main.write_bytes(main_raw)
    out_stock_bak6.write_bytes(stock_bak_full6)

    out_gpt_xml.write_text(
        '<?xml version="1.0" ?>\n<data>\n'
        f'  <program filename="{out_main.name}" label="PrimaryGPT" physical_partition_number="0" start_sector="0" num_partition_sectors="6" SECTOR_SIZE_IN_BYTES="4096"/>\n'
        f'  <program filename="{out_bak6.name}" label="BackupGPT" physical_partition_number="0" start_sector="{bak_start_lba}" num_partition_sectors="{bak_total_sectors}" SECTOR_SIZE_IN_BYTES="4096"/>\n'
        '</data>\n',
        encoding="utf-8",
    )
    out_restore_xml.write_text(
        '<?xml version="1.0" ?>\n<data>\n'
        f'  <program filename="{out_stock_main.name}" label="PrimaryGPT" physical_partition_number="0" start_sector="0" num_partition_sectors="6" SECTOR_SIZE_IN_BYTES="4096"/>\n'
        f'  <program filename="{out_stock_bak6.name}" label="BackupGPT" physical_partition_number="0" start_sector="{bak_start_lba}" num_partition_sectors="{bak_total_sectors}" SECTOR_SIZE_IN_BYTES="4096"/>\n'
        '</data>\n',
        encoding="utf-8",
    )

    # Also copy into images/rawprogram0_ios64g.xml alongside images/rawprogram0.xml!
    if args.write_images_copy and Path("images/rawprogram0.xml").is_file():
        Path("images/gpt_main0_ios64g.bin").write_bytes(new_main)
        Path("images/gpt_backup0_ios64g_full6s.bin").write_bytes(new_bak_full6)
        raw_xml = Path("images/rawprogram0.xml").read_text(encoding="utf-8")
        mod_xml = (
            raw_xml
            .replace(
                f'label="userdata" physical_partition_number="0" start_sector="{ud_slba}" num_partition_sectors="{ud_elba - ud_slba + 1}"',
                f'label="userdata" physical_partition_number="0" start_sector="{ud_slba}" num_partition_sectors="{new_ud_sectors}"\n'
                f'<program filename="" label="{args.ios_name}" physical_partition_number="0" start_sector="{ios_start}" num_partition_sectors="{ios_sectors}" SECTOR_SIZE_IN_BYTES="4096"/>'
                # fix closing attributes on userdata line cleanly below
            )
        )
        # Clean line-by-line transform of images/rawprogram0.xml
        out_lines = []
        for line in raw_xml.splitlines():
            if 'label="userdata"' in line:
                out_lines.append(
                    f'<program filename="" label="userdata" physical_partition_number="0" start_sector="{ud_slba}" num_partition_sectors="{new_ud_sectors}" SECTOR_SIZE_IN_BYTES="4096"/>'
                )
                out_lines.append(
                    f'<program filename="" label="{args.ios_name}" physical_partition_number="0" start_sector="{ios_start}" num_partition_sectors="{ios_sectors}" SECTOR_SIZE_IN_BYTES="4096"/>'
                )
            elif 'label="PrimaryGPT"' in line:
                out_lines.append(
                    '<program filename="gpt_main0_ios64g.bin" label="PrimaryGPT" physical_partition_number="0" start_sector="0" num_partition_sectors="6" SECTOR_SIZE_IN_BYTES="4096"/>'
                )
            elif 'label="BackupGPT"' in line:
                out_lines.append(
                    f'<program filename="gpt_backup0_ios64g_full6s.bin" label="BackupGPT" physical_partition_number="0" start_sector="{bak_start_lba}" num_partition_sectors="{bak_total_sectors}" SECTOR_SIZE_IN_BYTES="4096"/>'
                )
            else:
                out_lines.append(line)
        Path("images/rawprogram0_ios64g.xml").write_text("\n".join(out_lines) + "\n", encoding="utf-8")

    print("=== LUN0 64 GiB iOS Partition Plan Verified OK ===")
    print(f"  [11] userdata     : LBA {ud_slba} .. {new_ud_elba} ({new_ud_sectors} secs = {new_ud_sectors * 4096 / 2**30:.2f} GiB)")
    print(f"  [12] {args.ios_name:12s} : LBA {ios_start} .. {tail_end} ({ios_sectors} secs = {ios_sectors * 4096 / 2**30:.2f} GiB)")
    print(f"  Primary/Backup CRC: 0x{new_ent_crc:08x} (Slots 0..10 100% preserved)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
