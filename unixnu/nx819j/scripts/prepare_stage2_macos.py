#!/usr/bin/env python3
"""Stage-2 macOS CI preparation for SM8975 (NX819J) iOS 27 (iPhone17,2 24A446):
  1. Clones ShengUfs & UniXNU-sheng runtime glue and applies SM8975 hardware fixes:
       - apps_smmu @ 0x02e00000 (size 0x100000) instead of SM8550 0x15000000 (0xd0000)
       - gcc-hawi.c UFS clock offsets
       - pure polling mode (masks UFSHCI IRQ on GICv3.1 ESPI 329)
       - LUN0 partition target "ios_userdata" (LBA 44247808..61025023)
  2. Decrypts OS & SystemOS from IPSW, generates/reuses cached RSA-3072 owner key,
     computes VerifiedRoot headers + .vroot SHA-256 block tables.
  3. Builds/reuses cached 42 GiB APFS Data seed (data-skip-setup.dbr, Setup skipped,
     auto-dim disabled), extracts its exact APFS VolumeUUID into XNU_OWNER_DATA_VOLUME_UUID,
     and bundles unchanged Apple IPSW trustcaches (owner-trust.bundle).
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def run(cmd: list, **kwargs):
    print("+", " ".join(str(x) for x in cmd), flush=True)
    return subprocess.run([str(x) for x in cmd], check=True, **kwargs)


def patch_sheng_ufs_dir(ufs_dir: Path) -> None:
    if not ufs_dir.is_dir():
        return
    # 1. GccUfs.h: SM8975 (gcc-hawi.c) UFS clock branch offsets
    gcc_h = ufs_dir / "GccUfs.h"
    if gcc_h.is_file():
        txt = gcc_h.read_text()
        repls = [
            ("#define GCC_UFS_PHY_AHB_ENABLE        0x77024", "#define GCC_UFS_PHY_AHB_ENABLE        0x77028"),
            ("#define GCC_UFS_PHY_TX_SYMBOL0_ENABLE 0x77028", "#define GCC_UFS_PHY_TX_SYMBOL0_ENABLE 0x7702c"),
            ("#define GCC_UFS_PHY_RX_SYMBOL0_ENABLE 0x7702c", "#define GCC_UFS_PHY_RX_SYMBOL0_ENABLE 0x77030"),
            ("#define GCC_UFS_PHY_UNIPRO_CORE_ENABLE 0x77068", "#define GCC_UFS_PHY_UNIPRO_CORE_ENABLE 0x7706c"),
            ("#define GCC_UFS_PHY_ICE_CORE_ENABLE   0x77074", "#define GCC_UFS_PHY_ICE_CORE_ENABLE   0x7707c"),
            ("#define GCC_UFS_PHY_PHY_AUX_ENABLE    0x770b0", "#define GCC_UFS_PHY_PHY_AUX_ENABLE    0x770bc"),
            ("#define GCC_UFS_PHY_RX_SYMBOL1_ENABLE 0x770cc", "#define GCC_UFS_PHY_RX_SYMBOL1_ENABLE 0x770d8"),
            ("#define GCC_AGGRE_UFS_PHY_AXI_ENABLE  0x770e4", "#define GCC_AGGRE_UFS_PHY_AXI_ENABLE  0x770f0"),
        ]
        for a, b in repls:
            txt = txt.replace(a, b)
        gcc_h.write_text(txt)

    # 2. SmmuTakeover.h: SM8975 apps_smmu has 128 global pages + 128 context banks = 0x100000
    smmu_h = ufs_dir / "SmmuTakeover.h"
    if smmu_h.is_file():
        smmu_h.write_text(smmu_h.read_text().replace("0xd0000", "0x100000"))

    # 3. RootLayout.h: bind strictly to Slot 12 "ios_userdata" (never touch Android "userdata"!)
    rl_h = ufs_dir / "RootLayout.h"
    if rl_h.is_file():
        rl_h.write_text(
            rl_h.read_text().replace(
                'static const char wanted[] = "userdata";',
                'static const char wanted[] = "ios_userdata";',
            )
        )

    # 4. NativeUfs.cpp: apps_smmu @ 0x02e00000 (size 0x100000) & pure polling mode (skip SPI 265 attach on ESPI 329)
    nufs_cpp = ufs_dir / "NativeUfs.cpp"
    if nufs_cpp.is_file():
        txt = nufs_cpp.read_text()
        txt = txt.replace("0x15000000ULL", "0x02e00000ULL").replace("0xd0000", "0x100000")
        txt = txt.replace(
            "static void hostEnableInterrupt (void)\n{",
            "static void hostEnableInterrupt (void)\n{\n  /* SM8975 uses GICv3.1 ESPI 329; keep UFSHCI in pure polling mode! */\n  return;",
        )
        nufs_cpp.write_text(txt)
    print(f"[stage2] Patched ShengUfs for SM8975 -> {ufs_dir}")


class ChunkStream(io.RawIOBase):
    """Stream adapter over userdata.disk_blocks(dmg, size) for VerifiedRoot manifest.make()."""

    def __init__(self, gen):
        self._gen = iter(gen)
        self._buf = memoryview(b"")
        self._pos = 0

    def readable(self) -> bool:
        return True

    def readinto(self, b) -> int:
        out = memoryview(b)
        written = 0
        while written < len(out):
            if self._pos >= len(self._buf):
                try:
                    nxt = next(self._gen)
                except StopIteration:
                    break
                self._buf = memoryview(nxt)
                self._pos = 0
            take = min(len(out) - written, len(self._buf) - self._pos)
            out[written : written + take] = self._buf[self._pos : self._pos + take]
            self._pos += take
            written += take
        return written


def read_dbr_apfs_uuid(unixnu_root: Path, dbr_path: Path) -> str:
    sys.path.insert(0, str(unixnu_root / "drivers/DarwinBoot/Test"))
    import packed_ramdisk

    blob = dbr_path.read_bytes()
    logical, extents = packed_ramdisk.regions(blob)
    with tempfile.TemporaryDirectory(prefix="dbr-uuid-") as td:
        raw_img = Path(td) / "seed.raw"
        with raw_img.open("wb") as f:
            f.truncate(logical)
            for off, data in extents:
                f.seek(off)
                f.write(data)
        att = plistlib.loads(
            subprocess.check_output(
                ["hdiutil", "attach", "-imagekey", "diskimage-class=CRawDiskImage", "-nomount", "-readonly", "-plist", str(raw_img)]
            )
        )
        dev = att["system-entities"][0]["dev-entry"]
        disk_root = re.match(r"(/dev/diskd+)", dev).group(1)
        try:
            apfs_info = plistlib.loads(
                subprocess.check_output(["diskutil", "apfs", "list", "-plist", disk_root])
            )
            for cont in apfs_info.get("Containers", []):
                for vol in cont.get("Volumes", []):
                    if vol.get("Name") == "Data" or vol.get("APFSVolumeUUID"):
                        return str(vol["APFSVolumeUUID"]).upper()
            raise RuntimeError(f"Could not find APFSVolumeUUID in {apfs_info}")
        finally:
            subprocess.run(["hdiutil", "detach", disk_root], capture_output=True)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--unixnu-root", type=Path, required=True)
    ap.add_argument("--device-dir", type=Path, required=True)
    ap.add_argument("--out-root", type=Path, required=True)
    ap.add_argument("--vroot-export", type=Path, required=True)
    ap.add_argument("--os-profile", default="ios-27.0.1-24A446")
    args = ap.parse_args()

    unixnu_root = args.unixnu_root.resolve()
    device_dir = args.device_dir.resolve()
    out_root = args.out_root.resolve()
    vroot_export = args.vroot_export.resolve()
    vroot_export.mkdir(parents=True, exist_ok=True)

    stage2_cache = unixnu_root / "out/nx819j-stage2"
    stage2_cache.mkdir(parents=True, exist_ok=True)

    # 1. Fetch UniXNU-sheng reference glue & ShengUfs driver
    sheng_tmp = Path("/tmp/unixnu-sheng-ref")
    if not sheng_tmp.is_dir():
        run(["git", "clone", "--depth", "1", "https://github.com/UniXNU/UniXNU-sheng.git", sheng_tmp])

    pkg_dst = device_dir / "package"
    pkg_dst.mkdir(parents=True, exist_ok=True)
    for f in (sheng_tmp / "package").iterdir():
        if f.is_file():
            txt_bytes = f.read_bytes()
            if f.name == "SourceStorage.cpp":
                txt_bytes = txt_bytes.replace(b'"userdata"', b'"ios_userdata"')
            (pkg_dst / f.name).write_bytes(txt_bytes)

    # Also copy sheng's legacy-display-24A446.json template for method names/diversities
    scripts_dst = device_dir / "scripts"
    scripts_dst.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(
        sheng_tmp / "scripts/legacy-display-24A446.json",
        scripts_dst / "legacy-display-24A446-ipad.json",
    )

    ufs_dst = device_dir / "drivers/ShengUfs"
    if not (ufs_dst / "NativeUfs.cpp").is_file():
        ufs_dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.rmtree(ufs_dst, ignore_errors=True)
        run(["git", "clone", "--depth", "1", "https://github.com/UniXNU/ShengUfs.git", ufs_dst])

    patch_sheng_ufs_dir(ufs_dst)
    patch_sheng_ufs_dir(out_root / "tree/drivers/ShengUfs")
    patch_sheng_ufs_dir(unixnu_root / "drivers/ShengUfs")
    for feed_ufs in (unixnu_root / "out/feeds").glob("ShengUfs-*"):
        patch_sheng_ufs_dir(feed_ufs)

    # Also copy device/package into out_root/tree/kits/nx819j and kits/sheng so device_source() finds everything!
    for kit_name in ("nx819j", "sheng"):
        kit_dir = out_root / "tree/kits" / kit_name
        if kit_dir.is_symlink():
            kit_dir.unlink()
        kit_dir.mkdir(parents=True, exist_ok=True)
        for f in pkg_dst.iterdir():
            if f.is_file():
                shutil.copyfile(f, kit_dir / f.name)
    # Sync updated device scripts into out_root/tree/scripts/
    for sf in scripts_dst.glob("*.py"):
        dst_sf = out_root / "tree/scripts" / sf.name
        if dst_sf.is_symlink():
            dst_sf.unlink()
        shutil.copyfile(sf, dst_sf)
    if (scripts_dst / "legacy-display-24A446-ipad.json").is_file():
        shutil.copyfile(
            scripts_dst / "legacy-display-24A446-ipad.json",
            out_root / "tree/scripts/legacy-display-24A446-ipad.json",
        )

    # 2. Load UniXNU context & IPSW helper
    sys.path.insert(0, str(unixnu_root / "scripts"))
    from unixnu import cli as u_cli, ipsw as u_ipsw, userdata as u_userdata

    top = u_cli.parser()
    parsed = top.parse_args(["status", "--os", args.os_profile, "-D", str(device_dir)])
    from unixnu.config import Context
    ctx = Context(unixnu_root, parsed)
    source = u_ipsw.Ipsw(ctx)

    # 3. RSA-3072 Owner Keypair + VerifiedRoot policies + .vroot block hash tables!
    priv_key = stage2_cache / "owner-vroot-rsa3072.pem"
    pub_key = stage2_cache / "owner-vroot-rsa3072.pub.pem"
    if not priv_key.is_file() or not pub_key.is_file():
        run(["openssl", "genrsa", "-f4", "-out", priv_key, "3072"])
        run(["openssl", "rsa", "-in", priv_key, "-pubout", "-out", pub_key])

    vroot_tool_dir = out_root / "tree/kits/VerifiedRoot/tools"
    if not vroot_tool_dir.is_dir():
        found_vr = [p for p in [unixnu_root / "kits/VerifiedRoot/tools", *sorted((unixnu_root / "out/feeds").glob("VerifiedRoot-*/tools"))] if p.is_dir()]
        vroot_tool_dir = found_vr[0]
    sys.path.insert(0, str(vroot_tool_dir))
    import manifest as vr_manifest

    vroot_cache = stage2_cache / "verified-root-24A446"
    tree_vroot = out_root / "tree/build/verified-root-24A446"
    os_dmg_cached = None

    for win_name, comp_name, uuid_key, sha_key in (
        ("OS", "OS", "os_volume_uuid", "os_image_sha256"),
        ("SystemOS", "Cryptex1,SystemOS", "systemos_volume_uuid", "systemos_image_sha256"),
    ):
        vol_uuid = ctx.board["root"][uuid_key]
        expected_sha = ctx.board["root"][sha_key]
        w_cache = vroot_cache / win_name
        hdr_file = w_cache / "manifest.header.bin"
        ver_file = w_cache / "verification.json"
        hsh_file = w_cache / "hashes.bin"
        key_file = w_cache / "trusted-key.bin"

        valid_cached = False
        if hdr_file.is_file() and ver_file.is_file() and hsh_file.is_file() and key_file.is_file():
            rec = json.loads(ver_file.read_text())
            if rec.get("image_sha256") == expected_sha and rec.get("volume_uuid") == vol_uuid.upper():
                print(f"[stage2] Reusing cached VerifiedRoot policy + hashes for {win_name}")
                valid_cached = True

        if not valid_cached:
            print(f"[stage2] Computing VerifiedRoot policy & block hashes for {win_name} ({comp_name})...")
            dmg_path = source.disk_image(comp_name)
            if win_name == "OS":
                os_dmg_cached = dmg_path
            raw_sz = u_userdata.image_size(dmg_path)
            w_cache.mkdir(parents=True, exist_ok=True)
            stream = ChunkStream(u_userdata.disk_blocks(dmg_path, raw_sz))
            m_rec = vr_manifest.make(stream, raw_sz, priv_key, pub_key, vol_uuid, 1, w_cache)
            if m_rec["image_sha256"] != expected_sha:
                raise RuntimeError(f"{win_name} sha256 mismatch: got {m_rec['image_sha256']}, expected {expected_sha}")
            full_manifest = (w_cache / "manifest.bin").read_bytes()
            hdr_file.write_bytes(full_manifest[:544])
            (w_cache / "manifest.bin").unlink(missing_ok=True)  # keep cache compact; header + hashes.bin suffice!
            ver_record = {
                "image_bytes": m_rec["image_bytes"],
                "blocks_verified": m_rec["block_count"],
                "image_sha256": m_rec["image_sha256"],
                "volume_uuid": m_rec["volume_uuid"],
                "generation": m_rec["generation"],
                "trusted_key_sha256": m_rec["trusted_key_sha256"],
                "hash_table_sha256": m_rec["hash_table_sha256"],
                "real_c_signature_and_block_verification": True,
                "original_image_modified": False,
            }
            ver_file.write_text(json.dumps(ver_record, indent=2) + "\n")

        # Install header + key + verification into tree/build/verified-root-24A446/<win_name>
        dst_w = tree_vroot / win_name
        dst_w.mkdir(parents=True, exist_ok=True)
        for fn in ("manifest.header.bin", "trusted-key.bin", "verification.json"):
            shutil.copyfile(w_cache / fn, dst_w / fn)

        # Export .vroot + metadata for local Windows SHNGROOT assembly!
        exp_w = vroot_export / win_name
        exp_w.mkdir(parents=True, exist_ok=True)
        for fn in ("manifest.header.bin", "trusted-key.bin", "verification.json"):
            shutil.copyfile(w_cache / fn, exp_w / fn)
        shutil.copyfile(hsh_file, vroot_export / f"{win_name}.vroot")

    # 4. Generate/reuse cached 42 GiB APFS Data seed (data-skip-setup.dbr) & read its APFS VolumeUUID!
    seed_skip = stage2_cache / "data-skip-setup-42g.dbr"
    seed_meta = stage2_cache / "data-skip-setup-42g.json"
    if not seed_skip.is_file() or not seed_meta.is_file():
        print("[stage2] Creating first-install 42 GiB APFS Data seed (skip-setup + no-auto-dim)...")
        if os_dmg_cached is None:
            os_dmg_cached = source.disk_image("OS")
        with tempfile.TemporaryDirectory(prefix="os-mnt-") as td:
            mnt = Path(td) / "os"
            mnt.mkdir()
            att = plistlib.loads(
                subprocess.check_output(
                    ["hdiutil", "attach", "-readonly", "-nobrowse", "-mountpoint", str(mnt), "-plist", str(os_dmg_cached)]
                )
            )
            dev = att["system-entities"][0]["dev-entry"]
            base_dbr = Path(td) / "data-base.dbr"
            try:
                run(["python3", unixnu_root / "scripts/make-data-seed.py", mnt, base_dbr, "--gib", "42", "--build", "24A446", "--skip-setup"])
            finally:
                subprocess.run(["hdiutil", "detach", dev], capture_output=True)
            seed_skip.unlink(missing_ok=True)
            run(["python3", unixnu_root / "scripts/seed-data-skip-setup.py", base_dbr, seed_skip, "--no-auto-dim", "--build=24A446"])
        data_uuid = read_dbr_apfs_uuid(unixnu_root, seed_skip)
        seed_meta.write_text(json.dumps({"data_volume_uuid": data_uuid, "sha256": hashlib.sha256(seed_skip.read_bytes()).hexdigest()}, indent=2) + "\n")
    else:
        data_uuid = json.loads(seed_meta.read_text())["data_volume_uuid"]

    print(f"[stage2] Persistent Data seed ready: UUID={data_uuid} ({seed_skip.stat().st_size} B)")
    shutil.copyfile(seed_skip, out_root / "data-skip-setup.dbr")
    shutil.copyfile(seed_meta, vroot_export / "data-seed-info.json")

    # Inject exact XNU_OWNER_DATA_VOLUME_UUID into both device defconfig and resolved $OUT_ROOT/config!
    for cfg_file in (device_dir / "configs/nx819j_ios27_defconfig", out_root / "config"):
        if cfg_file.is_file():
            txt = cfg_file.read_text()
            line = f'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="{data_uuid}"'
            if "CONFIG_XNU_OWNER_DATA_VOLUME_UUID=" in txt:
                txt = re.sub(r'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="[^"]*"', line, txt)
            else:
                txt = txt.rstrip() + "\n" + line + "\n"
            cfg_file.write_text(txt)

    # 5. Bundle unchanged Apple IPSW trustcaches into owner-trust.bundle!
    tc_files = []
    for comp in ("StaticTrustCache", "Cryptex1,SystemTrustCache", "Cryptex1,AppTrustCache"):
        try:
            p = source.extract(comp)
            tc_files.append(p)
        except Exception:
            pass
    if not tc_files:
        raise RuntimeError("No TrustCache components extracted from IPSW!")
    trust_out = out_root / "owner-trust.bundle"
    run(["python3", unixnu_root / "scripts/bundle-ipsw-trust.py", trust_out, *tc_files])
    print(f"[stage2] Bundled {len(tc_files)} trust caches -> {trust_out} ({trust_out.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
