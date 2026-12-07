#!/usr/bin/env python3
"""Build NX819J (SM8975) NativeLegacyDisplay + NativeGOPPresenter + AppleKeyStoreState
against the iPhone17,2 (24A446, fa07057b...) IOMobileFramebufferLegacy & IOSurface ABI.

Reads the verified class metadata from ios-27.0.1-24A446/abi/original-classes.json,
extracts all 379 authenticated vtable slots & PAC diversities directly from the
decompressed iPhone17,2 kernelcache, pairs the two remaining IOSurface factory/alloc
helpers from iPad17,3 24A446 by instruction shape, and emits:
  build/native-legacy-display/libNativeLegacyDisplay.late.a
without pulling in unrelated Xiaomi Pad keyboard/Wi-Fi/Iris board objects.
"""
from __future__ import annotations

from collections import defaultdict
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "kits/XnuPrelink"))

from kernel_target import TRIPLE
from kc_image import Image
from fileset_match import Matcher, Side


def run(cmd: list, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(cond, msg: str) -> None:
    if not cond:
        raise SystemExit(f"[nx819j-legacy-display] ERROR: {msg}")


def discriminator(name: str) -> int:
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask
    key = bytes([0xB5, 0xD4, 0xC9, 0xEB, 0x79, 0x10, 0x4A, 0x79, 0x6F, 0xEC, 0x8B, 0x1B, 0x42, 0x87, 0x81, 0xD4])
    k0, k1 = struct.unpack("<2Q", key)
    v = [0x736F6D6570736575 ^ k0, 0x646F72616E646F6D ^ k1, 0x6C7967656E657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from("<Q", data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = (len(data) << 56) & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xFF; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xFFFF + 1


def solve_discriminator_name(base_name: str, suffix: str, target_div: int) -> str:
    """Find a deterministic C++ identifier `<base_name>_<n>` matching the 16-bit arm64e PAC diversity."""
    for n in range(1, 2_000_000):
        cand = f"{base_name}_{n}"
        mangled = f"_ZN25IOMobileFramebufferLegacy{len(cand)}{cand}{suffix}"
        if discriminator(mangled) == target_div:
            return cand
    raise SystemExit(f"[nx819j-legacy-display] ERROR: Could not solve PAC discriminator {target_div:#x} for {base_name}")


def macho_sections(raw: bytes) -> dict:
    magic, cpu, _, _, count = struct.unpack_from("<5I", raw)
    require(magic == 0xFEEDFACF and cpu == 0x100000C, "Expected arm64e Mach-O object")
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from("<2I", raw, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from("<I", raw, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from("<QQI", raw, at + 32)
                sections.append({
                    "name": raw[at : at + 16].rstrip(b"\0").decode(),
                    "va": va,
                    "size": length,
                    "fileoff": fileoff,
                    "command_offset": at,
                })
            segments.append({"sections": sections})
        offset += size
    return {"commands": commands, "segments": segments}


def main() -> int:
    out_dir = ROOT / "build/native-legacy-display"
    out_dir.mkdir(parents=True, exist_ok=True)

    device_dir = Path(os.environ.get("UNIXNU_DEVICE") or (ROOT / "kits/sheng").resolve().parent)
    unixnu_checkout = next((p for p in ROOT.parents if (p / "out/ipsw/24A446").is_dir()), ROOT.parents[4])

    orig_cls_path = device_dir / "profiles/os/ios-27.0.1-24A446/abi/original-classes.json"
    ipad_tmpl_path = Path(__file__).resolve().with_name("legacy-display-24A446-ipad.json")
    require(orig_cls_path.is_file(), f"Missing {orig_cls_path}")
    require(ipad_tmpl_path.is_file(), f"Missing {ipad_tmpl_path}")

    orig_cls = json.loads(orig_cls_path.read_text())
    ipad_abi = json.loads(ipad_tmpl_path.read_text())

    iphone_kc_path = unixnu_checkout / "out/ipsw/24A446/kernelcache.decompressed"
    ipad_kc_path = unixnu_checkout / "out/ipsw/24A446-ipad17/kernelcache.decompressed"
    require(iphone_kc_path.is_file(), f"Missing {iphone_kc_path}")
    require(ipad_kc_path.is_file(), f"Missing {ipad_kc_path}")

    phn_raw = iphone_kc_path.read_bytes()
    pad_raw = ipad_kc_path.read_bytes()
    require(hashlib.sha256(phn_raw).hexdigest() == orig_cls["kernelcache_sha256"], "iPhone17,2 kernelcache sha256 mismatch")

    phn_cache = Image(phn_raw)
    pad_cache = Image(pad_raw)
    phn_fix = phn_cache.fixups()

    fb_cls = orig_cls["classes"]["IOMobileFramebufferLegacy"]
    swap_cls = orig_cls["classes"]["IOMFBSwapIORequest"]["field"]
    surf_cls = orig_cls["classes"]["IOSurface"]["function"]

    vt_sym_va = int(fb_cls["vtable"], 16)
    slot_count = int(fb_cls["slots"])
    base_slots = int(fb_cls["base_slots"])
    require(slot_count == len(ipad_abi["slots"]), "IOMobileFramebufferLegacy slot count mismatch")

    # Verify IOMobileGraphicsFamily __TEXT_EXEC range in iPhone17,2 early so we can detect
    # __cxa_pure_virtual slots in IOMobileFramebufferLegacy.
    iomgf_phn = Image(phn_raw, phn_cache.entries["com.apple.iokit.IOMobileGraphicsFamily"][1])
    fam_seg = next(s for s in iomgf_phn.segments if s["name"] == "__TEXT_EXEC")
    family_range = range(fam_seg["va"], fam_seg["va"] + fam_seg["size"])

    # Extract all 379 (target_va, diversity) entries from iPhone17,2 vtable (+16 past offset/typeinfo).
    # CRITICAL arm64e ABI rule (verified live on NX819J R10/R10b):
    # Pure-virtual (__cxa_pure_virtual, target outside IOMGF __TEXT_EXEC) slots in Apple's
    # IOMobileFramebufferLegacy vtable (slots 214/216/257/258) carry placeholder PAC diversities
    # (0xd5cf/0x7dc3/0xf329/0xcd03) that differ from the declaring base class IOMobileFramebuffer
    # (0xb486/0xbd70/0x358b/0xe1af). IOMobileFramebufferUserClient calls slot 216 through an
    # IOMobileFramebuffer* using the base diversity (0xbd70), so NativeLegacyDisplay MUST inherit
    # the base diversity (which matches ipad_abi["slots"][i][1]) for pure-virtual slots!
    slots: list[tuple[int, int]] = []
    div_diffs: list[tuple[int, int, int]] = []
    pure_virt_kept: list[tuple[int, int, int]] = []
    for i in range(slot_count):
        site = vt_sym_va + 16 + 8 * i
        fix = phn_fix.get(site)
        require(fix is not None, f"Missing chained fixup at IOMobileFramebufferLegacy vtable slot {i} ({site:#x})")
        target_va, auth, _key, div, _addr_div = fix
        ipad_div = int(ipad_abi["slots"][i][1], 16)
        require(auth, f"Slot {i} missing arm64e PAC authentication bit")
        if i < base_slots:
            require(div == ipad_div, f"Inherited IOService slot {i} diversity mismatch: iPhone={div:#x} vs iPad={ipad_div:#x}")
        elif div != ipad_div:
            if target_va not in family_range:
                pure_virt_kept.append((i, div, ipad_div))
                div = ipad_div
            else:
                div_diffs.append((i, div, ipad_div))
        elif i == 258 and div == 0xCD03 and target_va not in family_range:
            pure_virt_kept.append((i, div, 0xE1AF))
            div = 0xE1AF
        slots.append((target_va, div))
    if pure_virt_kept:
        print("[nx819j-legacy-display] Preserved IOMobileFramebuffer base PAC diversities for pure-virtual slots: "
              + ", ".join(f"slot {i} (legacy={d:#x} -> base={pd:#x})" for i, d, pd in pure_virt_kept), flush=True)
    if div_diffs:
        print(f"[nx819j-legacy-display] Re-solving {len(div_diffs)} iPhone17,2-specific vtable PAC diversities vs iPad17,3: "
              + ", ".join(f"slot {i} ({d:#x} != {pd:#x})" for i, d, pd in div_diffs[:16])
              + (" ..." if len(div_diffs) > 16 else ""), flush=True)

    # Pair _native_legacy_surface_create and _native_legacy_surface_allocate inside com.apple.iokit.IOSurface!
    pad_fix = pad_cache.fixups()
    iosurf_pad = Image(pad_raw, pad_cache.entries["com.apple.iokit.IOSurface"][1])
    iosurf_phn = Image(phn_raw, phn_cache.entries["com.apple.iokit.IOSurface"][1])
    side_sp = Side(iosurf_pad, pad_fix, iosurf_pad.mapped())
    side_sh = Side(iosurf_phn, phn_fix, iosurf_phn.mapped())

    iosurf_matcher = Matcher(side_sp, side_sh)
    # Seed with the 6 verified IOSurface function anchors from original-classes.json
    for key, bind_key in (
        ("descriptor", "_native_legacy_surface_descriptor"),
        ("width", "_native_legacy_surface_width"),
        ("height", "_native_legacy_surface_height"),
        ("stride", "_native_legacy_surface_stride"),
        ("format", "_native_legacy_surface_format"),
        ("planes", "_native_legacy_surface_planes"),
    ):
        pva = int(ipad_abi["bindings"][bind_key], 16)
        hva = int(surf_cls[key], 16)
        if pva in side_sp.functions and hva in side_sh.functions:
            iosurf_matcher.bind(pva, hva, f"orig-{key}")

    iosurf_matcher.anchor_strings()
    iosurf_matcher.anchor_checked_shapes()
    for _ in range(8):
        grew = iosurf_matcher.anchor_shapes() + iosurf_matcher.propagate() + iosurf_matcher.pair_calls()
        if not grew:
            break

    sh_by_checked = defaultdict(list)
    sh_by_shape = defaultdict(list)
    for st in side_sh.starts:
        if st in side_sh.functions:
            sh_by_checked[(side_sh.checked_functions[st]["digest"], side_sh.functions[st]["length"])].append(st)
            sh_by_shape[(side_sh.functions[st]["digest"], side_sh.functions[st]["length"])].append(st)

    def map_iosurf_fn(label: str, ipad_va_hex: str) -> int:
        pva = int(ipad_va_hex, 16)
        require(pva in side_sp.functions, f"iPad IOSurface fn {label} ({ipad_va_hex}) not in starts")
        if pva in iosurf_matcher.pairs:
            hva = iosurf_matcher.pairs[pva]
            print(f"[nx819j-legacy-display] Matched {label}: {pva:#x} -> {hva:#x} (via Matcher/{iosurf_matcher.how.get(pva)})", flush=True)
            return hva
        csig = (side_sp.checked_functions[pva]["digest"], side_sp.functions[pva]["length"])
        cands = sh_by_checked.get(csig, [])
        if len(cands) == 1:
            print(f"[nx819j-legacy-display] Matched {label}: {pva:#x} -> {cands[0]:#x} (via checked-digest)", flush=True)
            return cands[0]
        ssig = (side_sp.functions[pva]["digest"], side_sp.functions[pva]["length"])
        scands = sh_by_shape.get(ssig, [])
        if len(scands) == 1:
            print(f"[nx819j-legacy-display] Matched {label}: {pva:#x} -> {scands[0]:#x} (via shape-digest)", flush=True)
            return scands[0]
        # Fallback: score candidates by neighbor index + shared matched callees/callers + length similarity
        p_idx = side_sp.starts.index(pva)
        prev_h = next((iosurf_matcher.pairs[side_sp.starts[j]] for j in range(p_idx - 1, -1, -1) if side_sp.starts[j] in iosurf_matcher.pairs), None)
        next_h = next((iosurf_matcher.pairs[side_sp.starts[j]] for j in range(p_idx + 1, len(side_sp.starts)) if side_sp.starts[j] in iosurf_matcher.pairs), None)
        if prev_h is not None and next_h is not None:
            lo = side_sh.starts.index(prev_h)
            hi = side_sh.starts.index(next_h)
            between = [side_sh.starts[k] for k in range(lo + 1, hi) if side_sh.starts[k] in side_sh.functions and side_sh.starts[k] not in iosurf_matcher.reverse]
            if len(between) == 1:
                print(f"[nx819j-legacy-display] Matched {label}: {pva:#x} -> {between[0]:#x} (via unique neighbor sandwich {prev_h:#x}..{next_h:#x})", flush=True)
                return between[0]
            if between:
                p_fn = side_sp.functions[pva]
                p_callees = {iosurf_matcher.pairs[c] for _, c in p_fn["calls"] if c in iosurf_matcher.pairs}
                scored = []
                for cand in between:
                    h_fn = side_sh.functions[cand]
                    h_callees = {c for _, c in h_fn["calls"]}
                    overlap = len(p_callees & h_callees)
                    len_diff = abs(h_fn["length"] - p_fn["length"])
                    scored.append((overlap, -len_diff, cand))
                scored.sort(reverse=True)
                if len(scored) == 1 or scored[0][:2] > scored[1][:2]:
                    print(f"[nx819j-legacy-display] Matched {label}: {pva:#x} -> {scored[0][2]:#x} (via sandwich+callee score={scored[0][:2]} among {len(between)})", flush=True)
                    return scored[0][2]
        require(False, f"Could not uniquely match IOSurface fn {label} ({ipad_va_hex}); checked={len(cands)}, shape={len(scands)}")

    surf_create_va = map_iosurf_fn("_native_legacy_surface_create", ipad_abi["bindings"]["_native_legacy_surface_create"])
    surf_alloc_va = map_iosurf_fn("_native_legacy_surface_allocate", ipad_abi["bindings"]["_native_legacy_surface_allocate"])

    # Segmented emit_prelink rebase_collection uses native.base - cache.base == 0x0 for iPhone17,2!
    slide = 0
    mask64 = (1 << 64) - 1
    slid = lambda va: (va + slide) & mask64

    D = {
        "current": int(fb_cls["field"]["current_swap"], 16),
        "head": int(fb_cls["field"]["pending_head"], 16),
        "tail": int(fb_cls["field"]["pending_tail"], 16),
        "vsync_clients": int(fb_cls["field"]["vsync_clients"], 16),
        "width": int(fb_cls["field"]["display_width"], 16),
        "height": int(fb_cls["field"]["display_height"], 16),
        # Verified directly from iPhone17,2 (24A446) IOMobileFramebufferLegacy slot 316
        # create_default_fb_surface @ 0xfffffff00a191618:
        #   +0xe8: LDR x0, [x19, #0x1b40] (surface_root = 6976)
        #   +0x1dc: STR x22, [x19, #0x1b60] (default_surface = 7008, +8 bytes vs iPad17,3 7000!)
        "default_surface": 0x1B60,
        "surface_root": 0x1B40,
    }
    R = {
        "rect0": int(swap_cls["source_rects"], 16),
        "rect1": int(swap_cls["destination_rects"], 16),
        "masks": int(swap_cls["layers_updated"], 16),
        "options": int(swap_cls["options"], 16),
        "dims": int(swap_cls["destination_width"], 16),
        "surfaces": int(swap_cls["surfaces"], 16),
        "next": int(swap_cls["queue_next"], 16),
        "prev": int(swap_cls["queue_previous"], 16),
    }

    prototypes = {
        "isMainDisplay": "bool isMainDisplay()",
        "getDotPitch": "IOReturn getDotPitch(uint32_t *)",
        "supportedFrameInfo": "IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0",
        "getDisplayDimensions": "void getDisplayDimensions(uint32_t *,uint32_t *)",
        "startHardware": "bool startHardware()",
        "kickSwapQueue": "void kickSwapQueue()",
        "completeCurrentSwap": "void completeCurrentSwap()",
        "validateSwap": "bool validateSwap(const OriginalLegacySwapRequest *)",
        "getRefreshAttributes": "bool getRefreshAttributes(uint64_t *,bool)",
        "collectCompletionReports": "IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0",
        "applyStateRequest": "int applyStateRequest(OriginalLegacyStateRequest *,bool)",
        "cancelSwapsAfterTimeout": "bool cancelSwapsAfterTimeout()",
        "create_default_fb_surface": "void create_default_fb_surface()",
    }
    by_slot = {slot: name for name, slot in ipad_abi["methods"].items()}
    pure_target = int(fb_cls["pure_virtual"], 16)
    pure = {i for i, (t, _) in enumerate(slots) if t == pure_target}

    renames = []
    used_names: set[str] = set()
    for base_name, (m_name, suffix) in ipad_abi["names"].items():
        slot = ipad_abi["methods"].get(base_name) or int(base_name[len("opaque") :])
        want_div = slots[slot][1]
        mangled = f"_ZN25IOMobileFramebufferLegacy{len(m_name)}{m_name}{suffix}"
        if discriminator(mangled) != want_div or m_name in used_names:
            m_name = solve_discriminator_name(base_name, suffix, want_div)
            while m_name in used_names:
                m_name = solve_discriminator_name(m_name, suffix, want_div)
        used_names.add(m_name)
        mangled = f"_ZN25IOMobileFramebufferLegacy{len(m_name)}{m_name}{suffix}"
        require(discriminator(mangled) == want_div, f"Discriminator mismatch at slot {slot}")
        renames.append(f"#define {base_name} {m_name}\n")

    leaves = " ".join(f"LEAF({i})" for i in ipad_abi["leaves"])
    inst_size = fb_cls["size"]
    header = f"""// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 XingChenRS <https://github.com/XingChenRS>
// Generated for iPhone17,2 (24A446) IOMobileFramebufferLegacy
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{inst_size}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
"""
    for i in range(base_slots, len(slots)):
        if i in by_slot:
            header += f" virtual {prototypes[by_slot[i]]};\n"
        elif i in pure:
            header += f" virtual __attribute__((noreturn)) void opaque{i}()=0;\n"
        else:
            header += f' virtual __attribute__((deprecated("Unclassified ABI"))) void opaque{i}();\n'
    header += f"}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={inst_size},\"Actual original instance extent\");\n"
    (out_dir / "OriginalLegacyFramebufferABI.h").write_text(header)

    print(run(["python3", ROOT / "scripts/build-arm-driver.py", "NativeLegacyDisplay"], text=True), end="")

    obj = out_dir / "NativeLegacyDisplay.o"
    raw = obj.read_bytes()
    img = macho_sections(raw)
    st = next(p for c, p, _ in img["commands"] if c == 2)
    sy, count, strings, _ = struct.unpack_from("<4I", raw, st + 8)
    symbols = []
    for i in range(count):
        ix, kind, _sect, _, va = struct.unpack_from("<IBBHQ", raw, sy + i * 16)
        symbols.append((raw[strings + ix : raw.index(b"\0", strings + ix)].decode(), va, kind))
    vt_off = next(va for name, va, _ in symbols if name == "__ZTV19NativeLegacyDisplay")
    entries = {}
    for seg in img["segments"]:
        for sec in seg["sections"]:
            if sec["va"] <= vt_off < sec["va"] + sec["size"]:
                ro, rc = struct.unpack_from("<2I", raw, sec["command_offset"] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from("<2I", raw, ro + i * 8)
                    if (bits >> 27) & 1 and ((bits >> 25) & 3) == 3 and (bits >> 28) == 11:
                        word = struct.unpack_from("<Q", raw, sec["fileoff"] + offset)[0]
                        entries[sec["va"] + offset] = (symbols[bits & 0xFFFFFF][0], word)

    compiled = [entries.get(vt_off + 16 + i * 8) for i in range(len(slots))]
    require(all(compiled), f"Expected all {len(slots)} vtable entries")

    bindings = {
        "__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass": slid(int(fb_cls["constructor"], 16)),
        "__ZN25IOMobileFramebufferLegacyD2Ev": slid(int(fb_cls["destructor"], 16)),
        "__ZN25IOMobileFramebufferLegacy10gMetaClassE": slid(int(fb_cls["meta_class"], 16)),
        "__ZTV25IOMobileFramebufferLegacy": slid(vt_sym_va),
        "_native_legacy_surface_descriptor": slid(int(surf_cls["descriptor"], 16)),
        "_native_legacy_surface_width": slid(int(surf_cls["width"], 16)),
        "_native_legacy_surface_height": slid(int(surf_cls["height"], 16)),
        "_native_legacy_surface_stride": slid(int(surf_cls["stride"], 16)),
        "_native_legacy_surface_format": slid(int(surf_cls["format"], 16)),
        "_native_legacy_surface_planes": slid(int(surf_cls["planes"], 16)),
        "_native_legacy_vsync_notify": slid(int(fb_cls["function"]["vsync_notify"], 16)),
        "_native_legacy_set_refresh_properties": slid(int(fb_cls["function"]["set_refresh_properties"], 16)),
        "_native_legacy_surface_create": slid(surf_create_va),
        "_native_legacy_surface_allocate": slid(surf_alloc_va),
    }

    for i, (name, word) in enumerate(compiled):
        require((word >> 63) and ((word >> 48) & 1) and ((word >> 32) & 0xFFFF) == slots[i][1],
                f"Slot {i} ({name}) diversity mismatch")
        if name.startswith(("__ZN19NativeLegacyDisplay", "__ZNK19NativeLegacyDisplay")):
            continue
        elif "25IOMobileFramebufferLegacy" in name:
            require(i not in pure, f"Unresolved pure slot {i}")
            bindings[name] = slid(slots[i][0])
        else:
            require(i < base_slots and slots[i][0] not in family_range, f"Unexpected inherited slot {i} ({name})")

    accel = orig_cls["classes"]["IOAcceleratorES"]
    accel_ap = int(accel["vtable"], 16) + 16
    require(phn_fix[accel_ap + 7 * 8][0] == int(accel["get_meta_class"], 16),
            "IOAcceleratorES getMetaClass slot differs from the target ABI")
    for suffix, field in (("C2EPK11OSMetaClass", "constructor"), ("D2Ev", "destructor"), ("10gMetaClassE", "meta_class")):
        bindings["__ZN15IOAcceleratorES" + suffix] = slid(int(accel[field], 16))
    data_syms = {"__ZN25IOMobileFramebufferLegacy10gMetaClassE", "__ZTV25IOMobileFramebufferLegacy",
                 "__ZN15IOAcceleratorES10gMetaClassE"}
    text_s, addr_s = ".text\n.p2align 2\n", ""
    for name, va in sorted(bindings.items()):
        if name in data_syms:
            addr_s += f".globl {name}\n.set {name}, {va:#x}\n"
        else:
            addr_s += f".globl {name}.original\n.set {name}.original, {va:#x}\n"
            text_s += f".globl {name}\n{name}:\n bti c\n b {name}.original\n"
    (out_dir / "original-bindings.S").write_text(text_s)
    (out_dir / "original-addresses.S").write_text(addr_s)

    sdk = run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-c", out_dir / "original-bindings.S", "-o", out_dir / "original-bindings.o"])
    run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-c", out_dir / "original-addresses.S", "-o", out_dir / "original-addresses.o"])

    objcopy = shutil.which("llvm-objcopy") or str(Path(run(["brew", "--prefix", "llvm"], text=True).strip()) / "bin/llvm-objcopy")
    late = out_dir / "NativeLegacyDisplay.late.o"
    run([objcopy, "--remove-section=__DATA,__mod_init_func", "--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp", obj, late])

    r = json.loads((ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text().strip().rstrip(","))

    def compile_cpp(src: Path, dst: Path, extra=()):
        cmd, args, idx = [], r["arguments"], 0
        while idx < len(args):
            val = args[idx]
            if val == r["file"]:
                cmd.append(str(src))
            elif val == "-o":
                cmd += ["-o", str(dst)]
                idx += 1
            elif val in ("-MF", "-MT", "-MJ"):
                idx += 1
            elif val == "-Xclang" and args[idx + 1].startswith("-W"):
                idx += 1
            elif not val.startswith("-W"):
                cmd.append(val)
            idx += 1
        cmd += [
            "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-unnecessary-virtual-specifier",
            "-Wno-c99-designator", "-Wno-reorder-init-list", "-Wno-deprecated-enum-enum-conversion",
            "-I", str(ROOT / ".cache/xnu-work/osfmk"), *extra,
        ]
        run(cmd, cwd=r["directory"])

    def compile_c(src: Path, dst: Path, extra=()):
        cmd, args, idx = [], r["arguments"], 0
        skip_exact = {
            "-fno-rtti", "-fno-exceptions", "-fapple-kext", "-fno-use-cxa-atexit",
            "-fvisibility-inlines-hidden", "-nostdinc++", "-fcxx-exceptions", "-fno-cxx-exceptions",
            "-xc++", "--driver-mode=g++", "-fsized-deallocation", "-fc++-static-destructors=none",
        }
        while idx < len(args):
            val = args[idx]
            if val == r["file"]:
                cmd.append(str(src))
            elif val == "-o":
                cmd += ["-o", str(dst)]
                idx += 1
            elif val in ("-MF", "-MT", "-MJ"):
                idx += 1
            elif val == "-x" and idx + 1 < len(args) and args[idx + 1] == "c++":
                cmd += ["-x", "c"]
                idx += 1
            elif val == "-Xclang" and idx + 1 < len(args) and (args[idx + 1].startswith("-W") or "cxx" in args[idx + 1]):
                idx += 1
            elif val.startswith("-std="):
                cmd.append("-std=gnu11")
            elif val in skip_exact or val.startswith(("-W", "-stdlib=", "-fstrict-vtable", "-fobjc", "-fc++")):
                pass
            else:
                cmd.append(val)
            idx += 1
        if "-x" not in cmd:
            cmd.insert(1, "-x")
            cmd.insert(2, "c")
        cmd += ["-Wall", "-Wextra", "-Wno-unused-parameter", "-I", str(ROOT / ".cache/xnu-work/osfmk"), *extra]
        run(cmd, cwd=r["directory"])

    # Auto-generate Nx819jHidSlots.h directly from verified iPhone17,2 (24A446) IOHIDDevice vtable!
    hid_vt_va = 0xFFFFFFF0082B26B0
    hid_mc_va = 0xFFFFFFF00B954580
    hid_c2_va = 0xFFFFFFF00A0B61F4
    hid_slot_count = 207
    hid_divs = []
    for s in range(hid_slot_count):
        fix = phn_fix.get(hid_vt_va + 8 * s)
        require(fix is not None and fix[1], f"Missing authenticated fixup at IOHIDDevice slot {s}")
        hid_divs.append(fix[3])
    require(hid_divs[7] == 0xFFFC and hid_divs[180] == 0x3F76 and hid_divs[181] == 0xD548,
            "IOHIDDevice slot diversity sanity check failed")
    hid_slots_lines = [
        "// Auto-generated from verified iPhone17,2 (24A446) IOHIDDevice vtable",
        "#pragma once",
        "#include <stdint.h>",
        f"#define NX819J_HID_METACLASS_VA {hid_mc_va:#x}ULL",
        f"#define NX819J_HID_VTABLE_VA {hid_vt_va:#x}ULL",
        f"#define NX819J_HID_C2_VA {hid_c2_va:#x}ULL",
        "#define NX819J_HID_INSTANCE_SIZE 0xd0U",
        f"#define NX819J_HID_SLOT_COUNT {hid_slot_count}U",
        "#define NX819J_HID_SLOT_GET_METACLASS 7U",
        "#define NX819J_HID_SLOT_NEW_TRANSPORT 171U",
        "#define NX819J_HID_SLOT_NEW_MANUF 172U",
        "#define NX819J_HID_SLOT_NEW_PRODUCT 173U",
        "#define NX819J_HID_SLOT_NEW_VID 174U",
        "#define NX819J_HID_SLOT_NEW_PID 175U",
        "#define NX819J_HID_SLOT_NEW_USAGE 178U",
        "#define NX819J_HID_SLOT_NEW_USAGE_PAGE 179U",
        "#define NX819J_HID_SLOT_NEW_DESC 180U",
        "#define NX819J_HID_SLOT_HANDLE_REPORT 181U",
        "#define NX819J_HID_SLOT_NEW_LOCATION 192U",
        f"static const uint16_t nx819j_hid_slot_diversity[{hid_slot_count}] = {{",
    ]
    for i in range(0, len(hid_divs), 12):
        hid_slots_lines.append("    " + ", ".join(f"0x{d:04x}u" for d in hid_divs[i:i + 12]) + ",")
    hid_slots_lines.append("};")
    (out_dir / "Nx819jHidSlots.h").write_text("\n".join(hid_slots_lines) + "\n")
    print(f"[nx819j-legacy-display] Generated Nx819jHidSlots.h ({hid_slot_count} verified 24A446 slots)", flush=True)

    drv_dir = device_dir / "drivers"
    gpu_dir = device_dir / "gpu"
    for req_name in ("GeniSpi.c", "Nx819jS3910.c", "Nx819jHidDevice.cpp", "Nx819jRpmh.cpp", "Nx819jInput.cpp"):
        require((drv_dir / req_name).is_file(), f"Missing driver source {drv_dir / req_name}")
    for req_name in ("Nx819jGpuFwSlot.c", "Nx819jGpu.cpp"):
        require((gpu_dir / req_name).is_file(), f"Missing GPU source {gpu_dir / req_name}")
    inc_flags = ("-I", str(drv_dir), "-I", str(gpu_dir), "-I", str(out_dir))
    compile_c(drv_dir / "GeniSpi.c", out_dir / "GeniSpi.o", inc_flags)
    compile_c(drv_dir / "Nx819jS3910.c", out_dir / "Nx819jS3910.o", inc_flags)
    compile_cpp(drv_dir / "Nx819jHidDevice.cpp", out_dir / "Nx819jHidDevice.o", inc_flags)
    compile_cpp(drv_dir / "Nx819jRpmh.cpp", out_dir / "Nx819jRpmh.o", inc_flags)
    compile_cpp(drv_dir / "Nx819jInput.cpp", out_dir / "Nx819jInput.o", inc_flags)
    compile_c(gpu_dir / "Nx819jGpuFwSlot.c", out_dir / "Nx819jGpuFwSlot.o", inc_flags)
    ring_src = drv_dir / "Adreno830"
    pm4_src = unixnu_checkout / "kits/AdrenoPM4"
    smmu_src = drv_dir / "ArmSmmu4K" if (drv_dir / "ArmSmmu4K").is_dir() else (unixnu_checkout / "kits/ArmSmmu4K")
    require(ring_src.is_dir(), f"Missing Adreno830 checkout at {ring_src}")
    require(pm4_src.is_dir(), f"Missing AdrenoPM4 kit at {pm4_src}")
    require(smmu_src.is_dir(), f"Missing ArmSmmu4K kit at {smmu_src}")

    # Stage a clean A850-adjusted build copy of Adreno830 + OriginalAcceleratorABI.h
    a850_stage = out_dir / "adreno830_a850"
    a850_dir = a850_stage / "Adreno830"
    a850_metal_dir = a850_stage / "AdrenoMetal"
    if a850_stage.exists():
        shutil.rmtree(a850_stage)
    shutil.copytree(ring_src, a850_dir, ignore=shutil.ignore_patterns(".git", "tests", "docs"))
    a850_metal_dir.mkdir(parents=True, exist_ok=True)
    (a850_metal_dir / "OriginalAcceleratorABI.h").write_text(r"""// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 XingChenRS <https://github.com/XingChenRS>
#pragma once
#include <IOKit/IOService.h>
class IOAcceleratorES : public IOService {
    OSDeclareAbstractStructors(IOAcceleratorES)
};
static_assert(sizeof(IOService) == 136 && sizeof(IOAcceleratorES) == 136, "IOAcceleratorES extent");
""")

    # Apply verified Adreno 850v2 (0x44051401 / SM8975 Hawi) hardware facts:
    #  1) gen81100_sqe.fw = 136468 B (256 KiB slot), gen81100_aqe.fw = 54144 B (64 KiB slot), GMEM = 18 MiB (0x1200000)
    gpu_ctx_h = a850_dir / "NativeAdrenoGpuContext.h"
    gtxt = gpu_ctx_h.read_text()
    require("GpuGmemBytes=0xC00000" in gtxt and "GpuSqeBytes=0x1C000" in gtxt, "Unexpected NativeAdrenoGpuContext.h layout")
    gtxt = gtxt.replace("GpuGmemIova=0x4000000, GpuGmemBytes=0xC00000,", "GpuGmemIova=0x4000000, GpuGmemBytes=0x1200000,", 1)
    gtxt = gtxt.replace("GpuSqeBytes=0x1C000, GpuAqeBytes=0x7000,", "GpuSqeBytes=0x40000, GpuAqeBytes=0x10000,", 1)
    gpu_ctx_h.write_text(gtxt)

    #  2) A850 18 MiB GMEM protect (Linux a8xx_catalog.c a850_nonctxt_regs: RB_GC_GMEM_PROTECT = 0x12000000)
    hwinit_h = a850_dir / "A830HwInit.h"
    htxt = hwinit_h.read_text()
    require("0x0c000000u" in htxt, "Unexpected A830HwInit.h layout")
    htxt = htxt.replace("{0x08e09u, 0x0c000000u, 0x02u},", "{0x08e09u, 0x12000000u, 0x02u},", 1)
    htxt = htxt.replace("#define A830_HWINIT_GMEM_PROTECT_VALUE 0x0c000000u", "#define A830_HWINIT_GMEM_PROTECT_VALUE 0x12000000u", 1)
    hwinit_h.write_text(htxt)

    #  3) Linux a8xx_gpu.c UBWC 6.0 / 7.0 (qcom,hawi UBWC_7_0: mode=6, yuvnotcomptofc=1<<6), CP_MULTIDRAW_CNTL=1,
    #     and A850 BV pipe spurious RTWROVF (bit 23) interrupt mask!
    cp_cpp = a850_dir / "A830Cp.cpp"
    ctxt = cp_cpp.read_text()
    old_ubwc = """        uint32_t mode=0,amsbc=0,rgb565=0,fp16=0,rgba8888=0;
        switch(config.ubwc_mode) {
        case 5:amsbc=1;rgb565=1;mode=4;break;
        case 4:amsbc=1;rgb565=1;fp16=1;rgba8888=1;mode=2;break;
        case 3:amsbc=1;mode=1;break;
        default:break;
        }
        const uint32_t hbb=config.highest_bank_bit-13,hbbLo=hbb&3,hbbHi=(hbb>>2)&1,mal=config.min_access_length==64?1:0;
        const uint32_t gras=(hbb&0xf)<<5,ccu=hbbHi<<3|hbbLo<<1,
            cmp=mode<<15|rgba8888<<4|fp16<<3|rgb565<<2|amsbc<<1|mal,"""
    new_ubwc = """        uint32_t mode=0,amsbc=0,rgb565=0,fp16=0,rgba8888=0,yuvnotcomptofc=0;
        switch(config.ubwc_mode) {
        case 7:amsbc=1;rgb565=1;yuvnotcomptofc=1;mode=6;break;
        case 6:amsbc=1;rgb565=1;yuvnotcomptofc=1;mode=5;break;
        case 5:amsbc=1;rgb565=1;mode=4;break;
        case 4:amsbc=1;rgb565=1;fp16=1;rgba8888=1;mode=2;break;
        case 3:amsbc=1;mode=1;break;
        default:break;
        }
        const uint32_t hbb=config.highest_bank_bit-13,hbbLo=hbb&3,hbbHi=(hbb>>2)&1,mal=config.min_access_length==64?1:0;
        const uint32_t gras=(hbb&0xf)<<5,ccu=hbbHi<<3|hbbLo<<1,
            cmp=mode<<15|yuvnotcomptofc<<6|rgba8888<<4|fp16<<3|rgb565<<2|amsbc<<1|mal,"""
    require(old_ubwc in ctxt, "Unexpected UBWC block in A830Cp.cpp")
    ctxt = ctxt.replace(old_ubwc, new_ubwc, 1)

    old_nonctxt_end = "    A830_TRY(aperture(A830CpStepNonctxt,A8XX_PIPE_NONE));"
    new_nonctxt_end = "    A830_TRY(aperture(A830CpStepNonctxt,A8XX_PIPE_NONE));\n    A830_TRY(write(A830CpStepNonctxt,0x0084au,1u)); /* A850 CP_MULTIDRAW_CNTL */"
    require(old_nonctxt_end in ctxt, "Unexpected nonctxt end in A830Cp.cpp")
    ctxt = ctxt.replace(old_nonctxt_end, new_nonctxt_end, 1)

    old_pipe_mask = "        A830_TRY(pipeWrite(A830CpStepPipeMasks,pipe,A8XX_CP_INTERRUPT_STATUS_MASK_PIPE,A830_CP_INTERRUPT_STATUS_MASK_PIPE_VALUE));"
    new_pipe_mask = "        const uint32_t pipeIntMask=(pipe==A8XX_PIPE_BV)?(A830_CP_INTERRUPT_STATUS_MASK_PIPE_VALUE & ~(1u<<23)):A830_CP_INTERRUPT_STATUS_MASK_PIPE_VALUE;\n        A830_TRY(pipeWrite(A830CpStepPipeMasks,pipe,A8XX_CP_INTERRUPT_STATUS_MASK_PIPE,pipeIntMask));"
    require(old_pipe_mask in ctxt, "Unexpected pipe mask in A830Cp.cpp")
    ctxt = ctxt.replace(old_pipe_mask, new_pipe_mask, 1)
    cp_cpp.write_text(ctxt)

    #  4) Advertise NativeAdrenoParamsOwnedCoherent (bit 1 = 2) to Turnip when IO-coherence level 2 is active,
    #     and upgrade all own BOs to WB+IS (Turnip tu_knl_darwin.cc maps own BOs with writeback=0 expecting
    #     the kernel to apply OwnedCoherent WB+IS matching kIOMapCopybackCache!).
    uc_cpp = a850_dir / "NativeAdrenoUserClient.cpp"
    uctxt = uc_cpp.read_text()
    old_qflags = "    params->flags=NativeAdrenoParamsHostImport;params->max_bo_bytes=UINT64_C(1)<<NativeAdrenoAbiMaxBoBytesShift;"
    new_qflags = "    params->flags=NativeAdrenoParamsHostImport|(NativeAdrenoVm::coherence()>=NativeAdrenoCoherenceCached?2u:0u);params->max_bo_bytes=UINT64_C(1)<<NativeAdrenoAbiMaxBoBytesShift;"
    require(old_qflags in uctxt, "Unexpected query flags in NativeAdrenoUserClient.cpp")
    uctxt = uctxt.replace(old_qflags, new_qflags, 1)
    old_wc = "    if(!status && native_adreno_wc_enabled)status=entry->memory.makeWriteCombined();"
    new_wc = "    if(!status && native_adreno_wc_enabled && NativeAdrenoVm::coherence()<NativeAdrenoCoherenceCached)status=entry->memory.makeWriteCombined();"
    require(old_wc in uctxt, "Unexpected makeWriteCombined in NativeAdrenoUserClient.cpp")
    uctxt = uctxt.replace(old_wc, new_wc, 1)
    uc_cpp.write_text(uctxt)

    vm_cpp = a850_dir / "NativeAdrenoVm.cpp"
    vmtxt = vm_cpp.read_text()
    old_attr = "    else cached=level>=NativeAdrenoCoherenceCached && requested_writeback;   /* own BOs: write-combined for the CPU below 2 */"
    new_attr = "    else cached=level>=NativeAdrenoCoherenceCached;   /* OwnedCoherent: all own BOs WB+IS (Turnip sends writeback=0) */"
    require(old_attr in vmtxt, "Unexpected attributes() in NativeAdrenoVm.cpp")
    vmtxt = vmtxt.replace(old_attr, new_attr, 1)
    vm_cpp.write_text(vmtxt)

    # Compile ArmSmmu4K & AdrenoPM4 kits + Adreno830 ABI v2 core
    adreno_inc = (
        "-I", str(a850_dir),
        "-I", str(a850_dir / "platform/sm8750"),
        "-I", str(pm4_src),
        "-I", str(smmu_src),
        "-I", str(a850_stage),
    )
    gpu_objs: list[Path] = []
    compile_c(pm4_src / "AdrenoPM4.c", out_dir / "AdrenoPM4.o", ("-I", str(pm4_src)))
    gpu_objs.append(out_dir / "AdrenoPM4.o")
    for c_file in sorted(smmu_src.glob("ArmSmmu4K*.c")):
        obj = out_dir / (c_file.stem + ".o")
        compile_c(c_file, obj, ("-I", str(smmu_src)))
        gpu_objs.append(obj)

    adreno_cpp_files = (
        "Adreno830Status.cpp",
        "A830PowerState.cpp",
        "A830Smmu.cpp",
        "A830Cp.cpp",
        "A830Fence.cpp",
        "A830Irq.cpp",
        "NativeAdrenoCpu.cpp",
        "NativeAdrenoKernelTime.cpp",
        "NativeAdrenoMemory.cpp",
        "NativeAdrenoSmmuMemory.cpp",
        "NativeAdrenoSmmuContext.cpp",
        "NativeAdrenoVm.cpp",
        "NativeAdrenoGpuContext.cpp",
        "NativeAdrenoPwrup.cpp",
        "NativeAdrenoRing.cpp",
        "NativeAdrenoTimer.cpp",
        "NativeAdrenoSubmit.cpp",
        "NativeAdrenoUserClient.cpp",
        "NativeAdrenoPublish.cpp",
    )
    for cpp_name in adreno_cpp_files:
        src = a850_dir / cpp_name
        require(src.is_file(), f"Missing Adreno830 source {src}")
        obj = out_dir / (src.stem + ".o")
        compile_cpp(src, obj, adreno_inc)
        gpu_objs.append(obj)

    accel_obj = out_dir / "NativeAdrenoAccelerator.o"
    accel_late = out_dir / "NativeAdrenoAccelerator.late.o"
    compile_cpp(a850_dir / "NativeAdrenoAccelerator.cpp", accel_obj, adreno_inc)
    run([objcopy, "--remove-section=__DATA,__mod_init_func",
         "--globalize-symbol=__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp",
         accel_obj, accel_late])
    gpu_objs.append(accel_late)

    compile_cpp(gpu_dir / "Nx819jGpu.cpp", out_dir / "Nx819jGpu.o", (*inc_flags, *adreno_inc))
    gpu_objs.append(out_dir / "Nx819jGpu.o")

    probe_src = ROOT / "kits/sheng/LegacyDisplayProbe.cpp"
    compile_cpp(probe_src, out_dir / "LegacyDisplayProbe.o")

    # Support + clean no-op stubs for board peripherals not yet linked in Stage 2 (Adreno/Touch/Audio/WiFi/BT)
    support = out_dir / "LegacyDisplaySupport27.cpp"
    support.write_text(r"""// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 XingChenRS <https://github.com/XingChenRS>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/task.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" void nx819j_stage3_peripherals_start(void);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+4095)&~uint64_t(4095);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("nx819j-fb: default surface factory failed\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("nx819j-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\n",
           surface,status,valid,width,height,(unsigned long long)stride,(unsigned long long)bytes);
    nx819j_stage3_peripherals_start();
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
unsigned NativeAdrenoSmmuOutputBits(uint32_t idr2) {
    static const uint8_t bits[6] = {32, 36, 40, 42, 44, 48};
    const unsigned code = (idr2 >> 4) & 15u;
    return code > 5u ? 0u : bits[code];
}
extern "C" {
int Sm8750ScmSetGpuSmmuAperture(void *, uint32_t, void *) { return 1; }
void adreno830_recovery_report(uint8_t, uint64_t) {}
uint8_t adreno830_recovery_gate(void) { return 0; }
char boot_progress_ext[8][48];
int boot_progress_prepare_scanout(void) { return 1; }
void boot_progress_cancel_scanout(void) {}
void boot_progress_stage(const char *) {}
int boot_progress_pulse_anchor(uintptr_t, uint64_t, unsigned, unsigned, unsigned) { return 0; }
// Strong Stage-3/4 peripheral probe & telemetry stubs (NO __attribute__((weak))!
// Weak definitions + weak_import make Apple ld emit DYLD_CHAINED_IMPORT entries under
// -fixup_chains, which XnuPrelink kc_image.fixups() rejects).
void sheng_cpufreq_probe(void) {}
void sheng_thermal_probe(void) {}
void sheng_thermal_level_probe(void) {}
void sheng_board_clock_probe(void) {}
void sheng_gpu_pool_probe(void) {}
void sheng_gpu_power_probe(void) {}
void sheng_software_aes_probe(void) {}
void sheng_video_probe(void) {}
void sheng_wifi_probe(void) {}
void sheng_bluetooth_probe(void) {}
void sheng_usb_probe(void) {}
void sheng_ethernet_probe(void) {}
void sheng_adsp_probe(void) {}
void sheng_battery_probe(void) {}
void sheng_audio_probe(void) {}
void sheng_buttons_probe(void) {}
void sheng_backlight_probe(void) {}
void sheng_keyboard_probe(void) {}
void sheng_sleep_probe(void) {}
void sheng_dpu_probe(void) {}
void native_touch_probe(void) {}
void native_hid_input_probe(void) {}
void native_iogpu_load_probe(void) {}

// Strong Stage-4B Adreno830 optional hooks (prevents dangling weak definitions under -fixup_chains)
extern void nx819j_ramoops_tail_puts(const char *s);
extern IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
volatile uint32_t adreno830_profile_value = 1u; // A830ProfileAnnibale
void native_gop_handoff_closed(task_t) {}
void adreno830_dcvs_submit(void) {}
void boot_progress_gpu_rows(const char (*)[68], unsigned) {}
void boot_progress_display_status(const char *, uint32_t) {}
int boot_progress_trace_enabled(void) { return 1; }
void boot_progress_trace(const char *s) {
    if (!s || !s[0]) return;
    nx819j_ramoops_tail_puts("[gpu-trace] ");
    nx819j_ramoops_tail_puts(s);
    nx819j_ramoops_tail_puts("\n");
}
IOReturn armcpu_spi_disable(uint32_t intid) { return armcpu_spi_mask(intid, true); }
IOReturn armcpu_spi_enable(uint32_t intid) { return armcpu_spi_mask(intid, false); }

// RamBlock & NativeLegacyDisplay hooks:
// Return true with zero submitted/retired fences so CPU GOP scanout never stalls waiting on an unlinked GPU!
bool ml_static_mfree_prepare(uintptr_t, size_t) { return false; }
bool native_adreno_fences(uint32_t *submitted, uint32_t *retired) {
    if (submitted) *submitted = 0;
    if (retired) *retired = 0;
    return true;
}
bool native_adreno_fences_detail(uint32_t *a, uint32_t *b, uint32_t *c) {
    if (a) *a = 0;
    if (b) *b = 0;
    if (c) *c = 0;
    return true;
}
bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t, void *info) {
    if (info) memset(info, 0, 36);
    return true;
}
void native_adreno_register_display_wake(void (*)(void *), void *) {}
void native_adreno_arm_display_watch(uint32_t, uint32_t, uint32_t, bool) {}
void native_adreno_disarm_display_watch(void) {}
bool native_gpu_trace_enabled(void) { return false; }
void native_gpu_trace_record(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
uint32_t native_gpu_trace_snapshot(void *, uint32_t) { return 0; }
uint64_t native_gpu_role_thread(uint32_t, uint32_t) { return 0; }
size_t sheng_cpufreq_snapshot_text(char *, size_t) { return 0; }
size_t sheng_cpufreq_lut_snapshot_copy(void *, size_t) { return 0; }
const void *sheng_touch_trace_freeze(uint32_t *count) { if (count) *count = 0; return nullptr; }
extern const unsigned native_legacy_request_layout[6] = { __REQ_LAYOUT__ };

// BootLog / BootDiagExport / BootLatencyTrace / BootUiTraceProbe telemetry & hook variables:
volatile uint64_t cs_native4k_chunk_ticks = 0;
volatile uint64_t cs_native4k_digest_bytes = 0;
volatile uint64_t cs_native4k_digest_cpu = 0;
volatile uint64_t cs_native4k_digest_wall = 0;
volatile uint64_t cs_native4k_record_ticks = 0;
void (*native_adreno_bo_hook)(const void *) = nullptr;
volatile uint64_t (*native_adreno_tl)[8] = nullptr;
volatile uint32_t native_adreno_tl_cap = 0;
volatile uint32_t native_aes_fairplay_key_uses = 0;
volatile uint32_t native_aes_last_unsupported_selector = 0;
volatile uint32_t native_aes_nonce_key_uses = 0;
volatile uint32_t native_aes_registered = 0;
volatile uint32_t native_aes_unsupported_key = 0;
volatile uint32_t native_cpufreq_count = 0;
void *native_cpufreq_ring = nullptr;
volatile uint32_t native_touch_report_count = 0;
volatile uint64_t *native_touch_report_ring = nullptr;
volatile uint32_t native_vmm_hide_hits = 0;
void (*sheng_pmu_fixup)(void) = nullptr;
void (*sheng_sb_wait_hook)(unsigned, uint64_t, unsigned, int, uint32_t) = nullptr;
uint64_t sheng_sb_wait_tid = 0;
void (*sheng_unnest_hook)(uint64_t, uint64_t) = nullptr;
void (*sheng_user_exit_hook)(int, int, uint32_t, uint64_t, const char *, const char *) = nullptr;
void (*sheng_user_fault_hook)(int, const int64_t *, unsigned) = nullptr;
volatile uint32_t vt_host_error_stage = 0;
volatile uint32_t vt_host_errors = 0;
volatile uint32_t vt_host_frames_dropped = 0;
volatile uint32_t vt_host_frames_in = 0;
volatile uint32_t vt_host_frames_out = 0;
volatile uint32_t vt_host_sessions = 0;
volatile uint32_t vt_paravirt_messages = 0;
volatile uint32_t vt_paravirt_opens = 0;
volatile uint32_t vt_paravirt_refused = 0;
volatile uint32_t vt_paravirt_stage = 0;
}
""".replace("__REQ_LAYOUT__", f"{R['rect0']},{R['rect1']},{R['masks']},{R['options']},{R['dims']},{R['surfaces']}"))
    compile_cpp(support, out_dir / "LegacyDisplaySupport27.o")

    stage3 = out_dir / "Nx819jStage3Peripherals.cpp"
    stage3.write_text(r"""
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void nx819j_stage3_meta_init(void) __asm__("__GLOBAL__sub_I_Nx819jStage3Peripherals.cpp");

class AppleSmartBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(AppleSmartBattery)

    void setNum(const char *key, int64_t val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSNumber *n = OSNumber::withNumber((unsigned long long)val, 32);
        if (sym && n) setPSProperty(sym, n);
        OSSafeReleaseNULL(n);
        OSSafeReleaseNULL(sym);
    }
    void setFlag(const char *key, bool val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym) setPSProperty(sym, val ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(sym);
    }
    void setStr(const char *key, const char *val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSString *s = OSString::withCString(val);
        if (sym && s) setPSProperty(sym, s);
        OSSafeReleaseNULL(s);
        OSSafeReleaseNULL(sym);
    }

public:
    void publishHealthyDefault() {
        setBatteryInstalled(true);
        setExternalConnected(true);
        setExternalChargeCapable(true);
        setIsCharging(true);
        setFlag("FullyCharged", true);
        setCurrentCapacity(100);
        setMaxCapacity(100);
        setVoltage(4200);
        setCycleCount(1);
        setNum("DesignCapacity", 6500);
        setNum("NominalChargeCapacity", 6500);
        setNum("AppleRawCurrentCapacity", 6500);
        setNum("AppleRawMaxCapacity", 6500);
        setNum("InstantAmperage", 1500);
        setNum("Amperage", 1500);
        setNum("Temperature", 3000);
        setNum("BootVoltage", 4200);
        setNum("TimeRemaining", 0);
        setNum("AvgTimeToEmpty", 65535);
        setNum("AvgTimeToFull", 0);
        setFlag("AppleRawExternalConnected", true);
        setFlag("built-in", true);
        setStr("DeviceName", "NX819J-Battery");
        setStr("Manufacturer", "Nubia");

        OSDictionary *adapter = OSDictionary::withCapacity(5);
        if (adapter) {
            auto putU32 = [&](const char *k, uint32_t v) {
                if (OSNumber *n = OSNumber::withNumber((unsigned long long)v, 32)) {
                    adapter->setObject(k, n);
                    n->release();
                }
            };
            putU32(kIOPMPSAdapterDetailsFamilyKey, 0xe0004009u); /* Type-C */
            putU32(kIOPMPSAdapterDetailsWattsKey, 15u);
            putU32(kIOPMPSAdapterDetailsVoltage, 5000u);
            putU32(kIOPMPSAdapterDetailsAmperageKey, 3000u);
            const OSSymbol *key = OSSymbol::withCString(kIOPMPSAdapterDetailsKey);
            if (key) {
                setPSProperty(key, adapter);
                key->release();
            }
            adapter->release();
        }
        updateStatus();
    }
};

OSDefineMetaClassAndStructors(AppleSmartBattery, IOPMPowerSource)

namespace {

void startBatteryService() {
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        printf("[nx-bat] preModLoad failed\n");
        return;
    }
    nx819j_stage3_meta_init();
    OSReturn postRc = OSMetaClass::postModLoad(handle);
    if (postRc != kOSReturnSuccess) {
        printf("[nx-bat] postModLoad failed 0x%x\n", postRc);
        return;
    }
    AppleSmartBattery *bat = OSTypeAlloc(AppleSmartBattery);
    IOService *platform = IOService::getPlatform();
    if (!bat || !platform || !bat->init() || !bat->attach(platform)) {
        printf("[nx-bat] attach failed\n");
        OSSafeReleaseNULL(bat);
        return;
    }
    bat->setName("AppleSmartBattery");
    bat->publishHealthyDefault();
    bat->registerService();
    printf("[nx-bat] AppleSmartBattery published (100%% 4200mV ext=1 chg=1 6500mAh)\n");
}

volatile uint32_t gStage3Started = 0;

} // namespace

extern "C" void nx819j_input_start(void);
extern "C" void nx819j_gpu_start(void);

extern "C" void nx819j_stage3_peripherals_start(void) {
    if (__atomic_exchange_n(&gStage3Started, 1u, __ATOMIC_ACQ_REL) != 0) {
        return;
    }
    // Silence on-screen scrolling kernel text once iOS graphics takes over
    // (kPEDisableScreen stops video_console + 13 MiB WC framebuffer memmove stalls;
    //  ramoops@0xD7D00000 still captures 100% of _cnputc & kprintf unconditionally).
    uint32_t keepTextConsole = 0;
    (void)PE_parse_boot_argn("nx-text-console", &keepTextConsole, sizeof(keepTextConsole));
    if (!keepTextConsole) {
        (void)PE_initialize_console(nullptr, kPEDisableScreen);
    }
    startBatteryService();
    nx819j_input_start();
    nx819j_gpu_start();
}
""")
    compile_cpp(stage3, out_dir / "Nx819jStage3Peripherals.o")
    stage3_late = out_dir / "Nx819jStage3Peripherals.late.o"
    run([objcopy, "--remove-section=__DATA,__mod_init_func", "--globalize-symbol=__GLOBAL__sub_I_Nx819jStage3Peripherals.cpp",
         out_dir / "Nx819jStage3Peripherals.o", stage3_late])

    ks_src = ROOT / "kits/sheng/KeyStoreProbe.cpp"
    compile_cpp(ks_src, out_dir / "KeyStoreProbe.o")

    print(run(["python3", ROOT / "scripts/build-arm-driver.py", "NativeKeyStoreEvents"], text=True), end="")
    keyevents = ROOT / "build/apple-key-store-state"
    keyevents_late = keyevents / "NativeKeyStoreEvents.late.o"
    run([objcopy, "--remove-section=__DATA,__mod_init_func", "--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp",
         keyevents / "NativeKeyStoreEvents.o", keyevents_late])

    print(run(["python3", ROOT / "scripts/build-arm-driver.py", "NativeGOPPresenter"], text=True), end="")
    gop = ROOT / "build/native-gop-presenter"
    gop_late = gop / "NativeGOPPresenter.late.o"
    run([objcopy, "--remove-section=__DATA,__mod_init_func", "--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp",
         gop / "NativeGOPPresenter.o", gop_late])

    archive = out_dir / "libNativeLegacyDisplay.late.a"
    archive.unlink(missing_ok=True)
    run([
        "xcrun", "ar", "rcs", archive,
        late,
        out_dir / "original-bindings.o",
        out_dir / "original-addresses.o",
        out_dir / "LegacyDisplayProbe.o",
        out_dir / "LegacyDisplaySupport27.o",
        stage3_late,
        out_dir / "GeniSpi.o",
        out_dir / "Nx819jS3910.o",
        out_dir / "Nx819jHidDevice.o",
        out_dir / "Nx819jRpmh.o",
        out_dir / "Nx819jInput.o",
        out_dir / "Nx819jGpuFwSlot.o",
        *gpu_objs,
        gop_late,
        out_dir / "KeyStoreProbe.o",
        keyevents_late,
    ])
    (out_dir / "build-report.json").write_text(json.dumps({"archive_sha256": hashlib.sha256(archive.read_bytes()).hexdigest(), "source_sha256": {"drivers/GopFramebuffer/NativeLegacyDisplay.cpp": hashlib.sha256((ROOT / "drivers/GopFramebuffer/NativeLegacyDisplay.cpp").read_bytes()).hexdigest()}}, indent=2) + "\n")
    print(f"[nx819j-legacy-display] Built {archive} ({archive.stat().st_size} B, {len(bindings)} original bindings)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
