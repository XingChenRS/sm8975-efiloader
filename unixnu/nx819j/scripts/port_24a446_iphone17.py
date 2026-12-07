#!/usr/bin/env python3
"""Deterministically port XnuPrelink's full 24A446 kext-facing symbol, data,
and AMFI stack-shift bindings from iPad17,3 (38e6d9fa...) to iPhone17,2
(fa07057b...).

When --native-dev and --native-ref are supplied (post-compile pass), runs
XnuPrelink's full match_images() on iPad17,3 first and transfers EVERY
resolved kext-facing function & data binding across all 253 shared kexts
to iPhone17,2 — eliminating heuristic reference_order gaps in Sandbox, AMFI,
and APFS!
"""
from __future__ import annotations

import argparse
from collections import Counter, defaultdict
import hashlib
import json
import plistlib
import shutil
import struct
import subprocess
import sys
import zipfile
from pathlib import Path

IPAD_IPSW_URL = (
    "https://updates.cdn-apple.com/2026FallFCS/"
    "6074e110-d48d-40c2-b0e8-b611520941a3/"
    "iPad17,1,iPad17,2,iPad17,3,iPad17,4_27.0.1_24A446_Restore.ipsw"
)
IPAD_KC_SHA256 = "38e6d9fa5f789b8228f4617ef4c6d2a3fd8ab564abdc9b62920f1db53fc1780a"
IPHONE_KC_SHA256 = "fa07057bf34f33af1ec26681ad0c87c13e5aaa548a300740eddb0e92876e5f95"


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def ensure_ipad_kc(unixnu_root: Path, cache_path: Path) -> bytes:
    if cache_path.is_file():
        raw = cache_path.read_bytes()
        if sha256_bytes(raw) == IPAD_KC_SHA256:
            print(f"[port-24A446] Using cached iPad17,3 kernelcache ({len(raw)} B)")
            return raw
    sys.path.insert(0, str(unixnu_root / "scripts"))
    from unixnu import ipsw as u_ipsw

    print("[port-24A446] Fetching iPad17,3 24A446 KernelCache via HTTP Range...")
    cache_path.parent.mkdir(parents=True, exist_ok=True)
    with u_ipsw.RangeFile(IPAD_IPSW_URL) as rf:
        with zipfile.ZipFile(rf) as zf:
            manifest = plistlib.loads(zf.read("BuildManifest.plist"))
            ident = next(
                b for b in manifest["BuildIdentities"]
                if b.get("Info", {}).get("DeviceClass") == "j820ap"
                and b.get("Info", {}).get("RestoreBehavior") == "Erase"
            )
            kc_member = ident["Manifest"]["KernelCache"]["Info"]["Path"]
            im4p_raw = zf.read(kc_member)

    payload = u_ipsw.im4p_payload(im4p_raw)
    packed = cache_path.with_suffix(".lzfse")
    decoded = cache_path.with_suffix(".fat")
    packed.write_bytes(payload)
    subprocess.run(
        ["/usr/bin/compression_tool", "-decode", "-a", "lzfse", "-i", str(packed), "-o", str(decoded)],
        check=True,
    )
    fat = decoded.read_bytes()
    packed.unlink(missing_ok=True)
    decoded.unlink(missing_ok=True)
    if fat[:4] == b"\xca\xfe\xba\xbe":
        count = struct.unpack(">I", fat[4:8])[0]
        slices = [struct.unpack(">5I", fat[8 + 20 * i : 28 + 20 * i]) for i in range(count)]
        arm64 = [s for s in slices if s[0] == 0x0100000C]
        _, _, off, sz, _ = arm64[0]
        fat = fat[off : off + sz]
    digest = sha256_bytes(fat)
    if digest != IPAD_KC_SHA256:
        raise RuntimeError(f"Unexpected iPad17,3 kernelcache sha256: {digest}")
    cache_path.write_bytes(fat)
    print(f"[port-24A446] Extracted & verified iPad17,3 kernelcache ({len(fat)} B)")
    return fat


def got_stubs_of_entry(entry_img, fixups: dict) -> dict[int, tuple[int, int]]:
    from kc_image import scan

    stubs = {}
    for seg in entry_img.segments:
        if seg["name"] != "__TEXT_EXEC" or not seg["filesize"]:
            continue
        blob = entry_img.read(seg["va"], seg["filesize"])
        for off in range(0, len(blob) - 11, 4):
            w0, w1, w2 = struct.unpack_from("<3I", blob, off)
            va = seg["va"] + off
            if (w0 & 0x9F000000) != 0x90000000:
                continue
            if off + 16 <= len(blob):
                w3 = struct.unpack_from("<I", blob, off + 12)[0]
                if (w1 & 0xFF800000) == 0x91000000 and (w2 & 0xFFC00000) == 0xF9400000 and (w3 & 0xFEFFF800) == 0xD61F0800:
                    _, refs, _ = scan(blob[off : off + 16], va)
                    if len(refs) == 1 and refs[0][1] in fixups:
                        slot = refs[0][1]
                        stubs[va] = (slot, fixups[slot][0])
                        continue
            if (w1 & 0xFFC00000) == 0xF9400000 and (w2 & 0xFFFFFC1F) == 0xD61F0000:
                _, refs, _ = scan(blob[off : off + 12], va)
                if len(refs) == 1 and refs[0][1] in fixups:
                    slot = refs[0][1]
                    stubs[va] = (slot, fixups[slot][0])
    return stubs


def port_fixture(
    ipad_raw: bytes,
    iphone_raw: bytes,
    ipad_fixture: dict,
    xnuprelink_dir: Path,
    native_dev_raw: bytes | None = None,
    native_ref_raw: bytes | None = None,
) -> dict:
    sys.path.insert(0, str(xnuprelink_dir))
    from kc_image import Image
    from fileset_match import Matcher, Side, match_images

    pad_cache = Image(ipad_raw)
    phn_cache = Image(iphone_raw)
    pad_fix = pad_cache.fixups()
    phn_fix = phn_cache.fixups()

    pad_kern = Image(ipad_raw, pad_cache.entries["com.apple.kernel"][1])
    phn_kern = Image(iphone_raw, phn_cache.entries["com.apple.kernel"][1])
    pad_side = Side(pad_kern, pad_fix, pad_kern.mapped())
    phn_side = Side(phn_kern, phn_fix, phn_kern.mapped())

    matcher = Matcher(pad_side, phn_side)
    matcher.anchor_strings()
    matcher.anchor_checked_shapes()

    fn_votes: dict[int, Counter] = defaultdict(Counter)
    data_votes: dict[int, Counter] = defaultdict(Counter)
    site_votes: dict[int, Counter] = defaultdict(Counter)

    shared_kexts = sorted(set(pad_cache.entries) & set(phn_cache.entries) - {"com.apple.kernel"})
    for bid in shared_kexts:
        kp_img = Image(ipad_raw, pad_cache.entries[bid][1])
        kh_img = Image(iphone_raw, phn_cache.entries[bid][1])
        kp_side = Side(kp_img, {}, kp_img.mapped())
        kh_side = Side(kh_img, {}, kh_img.mapped())
        kp_stubs = got_stubs_of_entry(kp_img, pad_fix)
        kh_stubs = got_stubs_of_entry(kh_img, phn_fix)

        by_key_p = defaultdict(list)
        by_key_h = defaultdict(list)
        for st in kp_side.starts:
            if st in kp_side.functions:
                cf = kp_side.checked_functions[st]
                by_key_p[(cf["digest"], kp_side.functions[st]["length"])].append(st)
        for st in kh_side.starts:
            if st in kh_side.functions:
                cf = kh_side.checked_functions[st]
                by_key_h[(cf["digest"], kh_side.functions[st]["length"])].append(st)

        paired_kf = []
        for key, plist in by_key_p.items():
            hlist = by_key_h.get(key)
            if hlist and len(plist) == len(hlist):
                paired_kf.extend(zip(plist, hlist))

        for fp, fh in paired_kf:
            fnp, fnh = kp_side.functions[fp], kh_side.functions[fh]
            if fnp["digest"] != fnh["digest"] or fnp["length"] != fnh["length"]:
                continue
            calls_h = dict(fnh["calls"])
            for off, cal_p in fnp["calls"]:
                cal_h = calls_h.get(off)
                if cal_h is not None and cal_p in kp_stubs and cal_h in kh_stubs:
                    slot_p, tgt_p = kp_stubs[cal_p]
                    slot_h, tgt_h = kh_stubs[cal_h]
                    site_votes[slot_p][slot_h] += 5
                    if pad_side.in_exec(tgt_p) and phn_side.in_exec(tgt_h):
                        fn_votes[tgt_p][tgt_h] += 5
            refs_h = dict(fnh["refs"])
            for off, ref_p in fnp["refs"]:
                ref_h = refs_h.get(off)
                if ref_h is not None and ref_p in pad_fix and ref_h in phn_fix:
                    site_votes[ref_p][ref_h] += 5
                    tp, th = pad_fix[ref_p][0], phn_fix[ref_h][0]
                    if pad_side.in_exec(tp) and phn_side.in_exec(th):
                        fn_votes[tp][th] += 5
                    elif pad_side.in_mapped(tp) and not pad_side.in_exec(tp) and phn_side.in_mapped(th) and not phn_side.in_exec(th):
                        data_votes[tp][th] += 5

    fn_got_best: dict[int, int] = {}
    for tp, cnt in fn_votes.items():
        best, n = cnt.most_common(1)[0]
        if n >= 5 and n * 4 >= sum(cnt.values()) * 3:
            fn_got_best[tp] = best
            if tp in pad_side.functions and best in phn_side.functions:
                matcher.bind(tp, best, "kext-got")

    data_known: dict[int, tuple[int, str]] = {}
    for td, cnt in data_votes.items():
        best, n = cnt.most_common(1)[0]
        if n >= 5 and n * 4 >= sum(cnt.values()) * 3:
            data_known[td] = (best, "kext-got")

    all_pad_data = {
        fix[0] for fix in pad_fix.values()
        if pad_side.in_mapped(fix[0]) and not pad_side.in_exec(fix[0])
    } | {int(d["original"], 16) for d in ipad_fixture.get("data", [])}

    data_known_prev = -1
    for _round in range(12):
        grew = matcher.anchor_shapes() + matcher.propagate()
        matcher.pair_data(data_known)
        grew += matcher.pair_metaclass_getters(data_known) + matcher.pair_metaclass_vtables(data_known) + matcher.pair_vtable_users(data_known)
        grew += matcher.pair_vtables(data_known) + matcher.anchor_vtables(data_known)
        grew += matcher.pair_calls() + matcher.pair_data_users(data_known)
        grew += matcher.pair_sysctl_variables(all_pad_data, data_known)
        grew += matcher.pair_data_fields(all_pad_data, data_known)
        grew += matcher.pair_data_by_users(all_pad_data, data_known)

        for fp, fh in list(matcher.pairs.items()):
            fnp, fnh = pad_side.functions.get(fp), phn_side.functions.get(fh)
            if not fnp or not fnh or fnp["digest"] != fnh["digest"] or fnp["length"] != fnh["length"]:
                continue
            ch_map = dict(fnh["calls"])
            for off, cp_t in fnp["calls"]:
                ch_t = ch_map.get(off)
                if ch_t and cp_t in pad_side.functions and ch_t in phn_side.functions:
                    if pad_side.checked_functions[cp_t]["digest"] == phn_side.checked_functions[ch_t]["digest"]:
                        grew += matcher.bind(cp_t, ch_t, "exact-call-off")
            rh_map = dict(fnh["refs"])
            for off, rp_t in fnp["refs"]:
                rh_t = rh_map.get(off)
                if rh_t is None:
                    continue
                if rp_t in pad_fix and rh_t in phn_fix:
                    tp2, th2 = pad_fix[rp_t][0], phn_fix[rh_t][0]
                    if tp2 in all_pad_data and tp2 not in data_known and phn_side.in_mapped(th2) and not phn_side.in_exec(th2):
                        data_known[tp2] = (th2, "exact-got-off")
                        grew += 1
                elif rp_t in all_pad_data and rp_t not in data_known and phn_side.in_mapped(rh_t) and not phn_side.in_exec(rh_t):
                    data_known[rp_t] = (rh_t, "exact-ref-off")
                    grew += 1

        pad_idx_of = {a: i for i, a in enumerate(pad_side.starts)}
        phn_idx_of = {a: i for i, a in enumerate(phn_side.starts)}
        matched_pad = sorted(a for a in matcher.pairs if a in pad_idx_of and matcher.pairs[a] in phn_idx_of)
        for left_p, right_p in zip(matched_pad, matched_pad[1:]):
            li_p, ri_p = pad_idx_of[left_p], pad_idx_of[right_p]
            li_h, ri_h = phn_idx_of[matcher.pairs[left_p]], phn_idx_of[matcher.pairs[right_p]]
            if not (1 < ri_p - li_p <= 64 and 1 < ri_h - li_h <= 64):
                continue
            win_p = [a for a in pad_side.starts[li_p + 1 : ri_p] if a in pad_side.functions and a not in matcher.pairs]
            win_h = [a for a in phn_side.starts[li_h + 1 : ri_h] if a in phn_side.functions and a not in matcher.reverse]
            if len(win_p) == len(win_h) and win_p and all(
                pad_side.checked_functions[a]["digest"] == phn_side.checked_functions[b]["digest"]
                and pad_side.functions[a]["length"] == phn_side.functions[b]["length"]
                for a, b in zip(win_p, win_h)
            ):
                for a, b in zip(win_p, win_h):
                    grew += matcher.bind(a, b, "window-1to1")
            else:
                h_by_sig = defaultdict(list)
                for b in win_h:
                    h_by_sig[(phn_side.checked_functions[b]["digest"], phn_side.functions[b]["length"])].append(b)
                for a in win_p:
                    sig = (pad_side.checked_functions[a]["digest"], pad_side.functions[a]["length"])
                    if len(h_by_sig.get(sig, ())) == 1:
                        grew += matcher.bind(a, h_by_sig[sig][0], "window-unique")

        if grew == 0 and len(data_known) == data_known_prev:
            break
        data_known_prev = len(data_known)

    print(f"[port-24A446] Total kernel pairs: {len(matcher.pairs)} functions, {len(data_known)} data")

    out_functions = []
    seen_orig_fn = set()
    seen_sym_fn = set()

    def add_fn(phn_orig: int | None, sym: str, ev: str) -> bool:
        if phn_orig is None or phn_orig not in phn_side.functions:
            return False
        if phn_orig in seen_orig_fn or sym in seen_sym_fn or ".cold." in sym:
            return False
        fn_info = phn_side.functions[phn_orig]
        sz = fn_info["end"] - phn_orig
        raw_bytes = phn_side.image.read(phn_orig, sz)
        out_functions.append({
            "original": hex(phn_orig),
            "original_size": sz,
            "original_sha256": sha256_bytes(raw_bytes),
            "native_symbol": sym,
            "evidence": ev,
        })
        seen_orig_fn.add(phn_orig)
        seen_sym_fn.add(sym)
        return True

    for entry in ipad_fixture.get("functions", []):
        pad_orig = int(entry["original"], 16)
        phn_orig = fn_got_best.get(pad_orig) or matcher.pairs.get(pad_orig)
        add_fn(phn_orig, entry["native_symbol"], f"Ported from iPad17,3 {entry['original']}. " + entry["evidence"])

    out_data = []
    seen_orig_data = set()
    for entry in ipad_fixture.get("data", []):
        pad_orig = int(entry["original"], 16)
        hit = data_known.get(pad_orig)
        if hit is not None and hit[0] not in seen_orig_data:
            item = {
                "original": hex(hit[0]),
                "native_symbol": entry["native_symbol"],
                "evidence": f"Ported from iPad17,3 {entry['original']} ({hit[1]}). " + entry["evidence"],
            }
            if "addend" in entry:
                item["addend"] = entry["addend"]
            out_data.append(item)
            seen_orig_data.add(hit[0])

    # Full post-compile kext-facing transfer from iPad17,3 match_images()!
    if native_dev_raw is not None:
        print("[port-24A446] Running full iPad17,3 match_images() to transfer ALL kext-facing symbols & data...")
        native_img = Image(native_dev_raw)
        native_side = Side(native_img, native_img.fixups(), native_img.mapped())
        unique_data_syms = defaultdict(list)
        for addr, syms in native_side.symbol_names.items():
            for s in syms:
                unique_data_syms[s].append(addr)
        unique_sym_addr = {s: addrs[0] for s, addrs in unique_data_syms.items() if len(addrs) == 1}
        addr_to_unique_sym = {addr: s for s, addr in unique_sym_addr.items()}

        ipad_map = match_images(ipad_raw, native_dev_raw, "com.apple.kernel", 40, native_ref_raw)
        pad_kern_ranges = pad_kern.mapped()
        in_pad_kern = lambda a: any(b <= a < e for b, e in pad_kern_ranges)
        pad_kext_targets = {fix[0] for site, fix in pad_fix.items() if in_pad_kern(fix[0]) and not in_pad_kern(site)}

        extra_fn = 0
        for hex_pad, rec in ipad_map.get("functions", {}).items():
            pad_va = int(hex_pad, 16)
            if pad_va not in pad_kext_targets or rec.get("addend", 0) != 0:
                continue
            nat_va = int(rec["native"], 16)
            cand_syms = [
                s for s in native_side.symbol_names.get(nat_va, ())
                if native_side.named_functions.get(s) == nat_va
            ]
            if not cand_syms:
                continue
            phn_va = fn_got_best.get(pad_va) or matcher.pairs.get(pad_va)
            if add_fn(phn_va, sorted(cand_syms)[0], f"Transferred kext-facing function from iPad17,3 24A446 {hex_pad} ({rec.get('how')})"):
                extra_fn += 1

        extra_data = 0
        for hex_pad, rec in ipad_map.get("data", {}).items():
            pad_va = int(hex_pad, 16)
            if pad_va not in pad_kext_targets:
                continue
            hit = data_known.get(pad_va)
            if hit is None or hit[0] in seen_orig_data:
                continue
            nat_va = int(rec["native"], 16)
            sym = addr_to_unique_sym.get(nat_va)
            addend = 0
            if sym is None and nat_va >= 16 and (nat_va - 16) in addr_to_unique_sym:
                sym = addr_to_unique_sym[nat_va - 16]
                addend = 16
            if sym is None:
                continue
            item = {
                "original": hex(hit[0]),
                "native_symbol": sym,
                "evidence": f"Transferred kext-facing data from iPad17,3 24A446 {hex_pad} ({rec.get('how')} / {hit[1]})",
            }
            if addend:
                item["addend"] = addend
            out_data.append(item)
            seen_orig_data.add(hit[0])
            extra_data += 1

        print(f"[port-24A446] Added +{extra_fn} kext-facing functions and +{extra_data} kext-facing data from full iPad17,3 map!")

    out_sites = []
    for entry in ipad_fixture.get("sites", []):
        pad_site = int(entry["site"], 16)
        cnt = site_votes.get(pad_site)
        if cnt:
            best_site, _ = cnt.most_common(1)[0]
            item = {
                "site": hex(best_site),
                "native_symbol": entry["native_symbol"],
                "evidence": f"Ported from iPad17,3 site {entry['site']}. " + entry["evidence"],
            }
            if "addend" in entry:
                item["addend"] = entry["addend"]
            out_sites.append(item)

    print(f"[port-24A446] FINAL FIXTURE: functions={len(out_functions)}, data={len(out_data)}, sites={len(out_sites)}")
    return {
        "inputs": {
            "kernelcache_sha256": IPHONE_KC_SHA256,
            "entry": "com.apple.kernel",
        },
        "functions": out_functions,
        "data": out_data,
        "sites": out_sites,
    }


def augment_iphone_got_anchors(result: dict, iphone_kc_path: Path, xnuprelink_dir: Path) -> None:
    """Resolve verified iPhone17,2 GOT slots directly from kernelcache.decompressed (e.g. _thread_tid)."""
    if not iphone_kc_path.is_file():
        return
    if str(xnuprelink_dir) not in sys.path:
        sys.path.insert(0, str(xnuprelink_dir))
    from kc_image import Image
    from fileset_match import Side

    iphone_raw = iphone_kc_path.read_bytes()
    kc = Image(iphone_raw)
    fixups = kc.fixups()
    existing_fns = {e["native_symbol"]: e["original"] for e in result.get("functions", [])}
    existing_origs = {int(e["original"], 16): e["native_symbol"] for e in result.get("functions", [])}
    sb_va = fixups.get(0xFFFFFFF0083C23C0, (0, 0))[0]
    apfs_va = fixups.get(0xFFFFFFF0083D63F8, (0, 0))[0]
    iosurf_va = fixups.get(0xFFFFFFF0083216D0, (0, 0))[0]
    print(
        f"[port-24A446] GOT check: Sandbox(0x83c23c0)={sb_va:#x} APFS(0x83d63f8)={apfs_va:#x} "
        f"IOSurface(0x83216d0)={iosurf_va:#x}",
        flush=True,
    )
    if sb_va and "_thread_tid" not in existing_fns and sb_va not in existing_origs:
        if apfs_va and apfs_va != sb_va:
            raise RuntimeError(f"Sandbox/APFS _thread_tid GOT mismatch: {sb_va:#x} vs {apfs_va:#x}")
        phn_kern = Image(iphone_raw, kc.entries["com.apple.kernel"][1])
        phn_side = Side(phn_kern, fixups, phn_kern.mapped())
        fn_info = phn_side.functions.get(sb_va)
        entry = {
            "original": hex(sb_va),
            "native_symbol": "_thread_tid",
            "evidence": (
                "Verified identical target across Sandbox GOT 0xfffffff0083c23c0 "
                "(between _task_is_privileged & _ubc_is_mapped_writable, formatted as %0llx) "
                "and APFS GOT 0xfffffff0083d63f8 (between _thread_terminate & _throttle_info_reset_window)."
            ),
        }
        if fn_info is not None:
            sz = fn_info["end"] - sb_va
            entry["original_size"] = sz
            entry["original_sha256"] = sha256_bytes(phn_side.image.read(sb_va, sz))
        result["functions"].append(entry)
        print(
            f"[port-24A446] Augmented _thread_tid -> {sb_va:#x} "
            f"(size={entry.get('original_size')}, sha={str(entry.get('original_sha256', ''))[:12]})",
            flush=True,
        )
    elif sb_va in existing_origs:
        print(f"[port-24A446] Note: {sb_va:#x} already mapped to {existing_origs[sb_va]}", flush=True)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--unixnu-root", type=Path, required=True)
    ap.add_argument("--out-root", type=Path, required=True)
    ap.add_argument("--native-dev", type=Path, default=None)
    ap.add_argument("--native-ref", type=Path, default=None)
    ap.add_argument("--artifact-copy", type=Path, default=None)
    args = ap.parse_args()

    unixnu_root = args.unixnu_root.resolve()
    out_root = args.out_root.resolve()
    bundled_json = Path(__file__).resolve().parents[1] / "fixtures/fileset-24A446-iphone17-symbols.json"

    tree_fix_dir = out_root / "tree/kits/XnuPrelink/fixtures"
    ipad_fix_path = tree_fix_dir / "fileset-24A446-symbols.json"
    if not ipad_fix_path.is_file():
        found = [p for p in [unixnu_root / "kits/XnuPrelink/fixtures/fileset-24A446-symbols.json", *sorted((unixnu_root / "out/feeds").glob("XnuPrelink-*/fixtures/fileset-24A446-symbols.json"))] if p.is_file()]
        if not found:
            raise RuntimeError("Could not locate XnuPrelink fixtures/fileset-24A446-symbols.json")
        ipad_fix_path = found[0]

    xnuprelink_dir = ipad_fix_path.parent.parent
    ipad_fixture = json.loads(ipad_fix_path.read_text())
    iphone_kc_path = unixnu_root / "out/ipsw/24A446/kernelcache.decompressed"

    if args.native_dev is None and bundled_json.is_file():
        print(f"[port-24A446] Pre-installing bundled seed fixture {bundled_json}")
        result = json.loads(bundled_json.read_text())
    else:
        iphone_raw = iphone_kc_path.read_bytes()
        ipad_raw = ensure_ipad_kc(
            unixnu_root, unixnu_root / "out/ipsw/24A446-ipad17/kernelcache.decompressed"
        )
        nat_dev = args.native_dev.read_bytes() if (args.native_dev and args.native_dev.is_file()) else None
        nat_ref = args.native_ref.read_bytes() if (args.native_ref and args.native_ref.is_file()) else None
        result = port_fixture(ipad_raw, iphone_raw, ipad_fixture, xnuprelink_dir, nat_dev, nat_ref)

    augment_iphone_got_anchors(result, iphone_kc_path, xnuprelink_dir)

    targets = []
    if tree_fix_dir.is_dir():
        targets.append(tree_fix_dir / "fileset-24A446-iphone17-symbols.json")
    for feed_fix in [unixnu_root / "kits/XnuPrelink/fixtures", *(unixnu_root / "out/feeds").glob("XnuPrelink-*/fixtures")]:
        if feed_fix.is_dir():
            targets.append(feed_fix / "fileset-24A446-iphone17-symbols.json")
    for t in targets:
        t.write_text(json.dumps(result, indent=2) + "\n")
        print(f"[port-24A446] Installed ({len(result['functions'])} fn, {len(result['data'])} data) -> {t}")

    stale_map = out_root / "kernel/kernel.macho.map.json"
    if stale_map.is_file():
        stale_map.unlink()

    if args.artifact_copy:
        args.artifact_copy.parent.mkdir(parents=True, exist_ok=True)
        args.artifact_copy.write_text(json.dumps(result, indent=2) + "\n")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
