//! Signature-based PE32+ AArch64 locator for Qualcomm ABL `LinuxLoader.efi`
//! fake-relock reporting sites (post-unlock `patch-fake-relock`).
//!
//! Pure `core` (no `alloc`, no `uefi` dependency) so it can be shared across
//! OEM targets and tested directly on host against stock images.
//!
//! All three sites are located dynamically from PE executable sections using
//! string cross-references and ARM64 instruction decoding — zero fixed RVAs
//! and no hardcoded register numbers. Site 3 derives the Keymaster stack
//! offset from the boot-state store and assumes `IsUnlocked` immediately
//! precedes `BootState` (the layout used by the stock loader):
//! 1. `androidboot.vbmeta.device_state` selection (`CSEL` -> `MOV` `"locked"`).
//! 2. `androidboot.verifiedbootstate=` boot-state store (`STR Wt, [Xn, #off]` -> `STR WZR, [Xn, #off]`).
//! 3. Keymaster `SetBootState` unlock byte (`STRB Wt, [sp, #off]` -> `STRB WZR, [sp, #off]`).
//!
//! Every site must match strictly once across all executable PE sections and
//! recognize both stock and already-patched encodings; any miss, ambiguity, or
//! mixed partial state returns `Err(...)` so callers fail closed without writing.
//!
//! Statically validated against RedMagic 12 (SM8975) and Xiaomi 18 Pro Max
//! stock `LinuxLoader` images; OnePlus 16 does not match and fails closed.

const IMAGE_FILE_MACHINE_ARM64: u16 = 0xAA64;
const PE32_PLUS_MAGIC: u16 = 0x020B;
const IMAGE_SCN_MEM_EXECUTE: u32 = 0x2000_0000;
const MAX_EXEC_SECTIONS: usize = 8;

const STR_DEVICE_STATE: &[u8] = b"androidboot.vbmeta.device_state\0";
const STR_LOCKED: &[u8] = b"locked\0";
const STR_UNLOCKED: &[u8] = b"unlocked\0";
const STR_VERIFIED_BOOT_STATE: &[u8] = b" androidboot.verifiedbootstate=\0";
const STR_KEYMASTER: &[u8] = b" androidboot.keymaster=1\0";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ResolvedPatch {
    pub rva: usize,
    pub original: u32,
    pub replacement: u32,
    pub already_patched: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PlanStatus {
    /// All three sites are in stock form and ready to write.
    Ready,
    /// All three sites already carry the patched encodings (idempotent no-op).
    AlreadyPatched,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FakeRelockPlan {
    pub sites: [ResolvedPatch; 3],
    pub status: PlanStatus,
}

#[derive(Clone, Copy)]
struct ExecSection {
    start: usize,
    end: usize,
}

#[inline]
fn read_u16(img: &[u8], off: usize) -> Option<u16> {
    let bytes: [u8; 2] = img.get(off..off.checked_add(2)?)?.try_into().ok()?;
    Some(u16::from_le_bytes(bytes))
}

#[inline]
fn read_u32(img: &[u8], off: usize) -> Option<u32> {
    let bytes: [u8; 4] = img.get(off..off.checked_add(4)?)?.try_into().ok()?;
    Some(u32::from_le_bytes(bytes))
}

#[inline]
fn cstr_matches(img: &[u8], off: usize, needle: &[u8]) -> bool {
    off.checked_add(needle.len())
        .and_then(|end| img.get(off..end))
        .is_some_and(|slice| slice == needle)
}

fn parse_exec_sections(img: &[u8]) -> Result<([ExecSection; MAX_EXEC_SECTIONS], usize), &'static str> {
    if img.len() < 0x100 || &img[0..2] != b"MZ" {
        return Err("PE_INVALID");
    }
    let pe_off = read_u32(img, 0x3C).ok_or("PE_INVALID")? as usize;
    if pe_off.checked_add(24).is_none_or(|end| end > img.len())
        || &img[pe_off..pe_off + 4] != b"PE\0\0"
    {
        return Err("PE_INVALID");
    }
    let machine = read_u16(img, pe_off + 4).ok_or("PE_INVALID")?;
    let nsect = read_u16(img, pe_off + 6).ok_or("PE_INVALID")? as usize;
    let opt_sz = read_u16(img, pe_off + 20).ok_or("PE_INVALID")? as usize;
    if machine != IMAGE_FILE_MACHINE_ARM64 || opt_sz < 2 {
        return Err("PE_INVALID");
    }
    let opt_magic = read_u16(img, pe_off + 24).ok_or("PE_INVALID")?;
    if opt_magic != PE32_PLUS_MAGIC {
        return Err("PE_INVALID");
    }
    let sect_base = pe_off
        .checked_add(24)
        .and_then(|v| v.checked_add(opt_sz))
        .ok_or("PE_INVALID")?;
    let sect_table_end = nsect
        .checked_mul(40)
        .and_then(|sz| sect_base.checked_add(sz))
        .ok_or("PE_INVALID")?;
    if sect_table_end > img.len() {
        return Err("PE_INVALID");
    }

    let mut out = [ExecSection { start: 0, end: 0 }; MAX_EXEC_SECTIONS];
    let mut count = 0usize;
    for i in 0..nsect {
        let off = sect_base + i * 40;
        let vsz = read_u32(img, off + 8).ok_or("PE_INVALID")? as usize;
        let va = read_u32(img, off + 12).ok_or("PE_INVALID")? as usize;
        let rsz = read_u32(img, off + 16).ok_or("PE_INVALID")? as usize;
        let chars = read_u32(img, off + 36).ok_or("PE_INVALID")?;
        if (chars & IMAGE_SCN_MEM_EXECUTE) == 0 {
            continue;
        }
        let span = if vsz == 0 { rsz } else { vsz.min(rsz) };
        let end = va.checked_add(span).ok_or("PE_INVALID")?;
        if (va & 3) != 0 || end > img.len() || span < 16 {
            continue;
        }
        if count >= MAX_EXEC_SECTIONS {
            return Err("PE_TOO_MANY_EXEC");
        }
        out[count] = ExecSection {
            start: va,
            end: end & !3usize,
        };
        count += 1;
    }
    if count == 0 {
        return Err("PE_NO_TEXT");
    }
    Ok((out, count))
}

#[inline]
fn is_control_flow(w: u32) -> bool {
    (w & 0xFC00_0000) == 0x1400_0000 // B
        || (w & 0xFC00_0000) == 0x9400_0000 // BL
        || (w & 0xFF00_0010) == 0x5400_0000 // B.cond
        || (w & 0x7E00_0000) == 0x3400_0000 // CBZ / CBNZ
        || (w & 0x7E00_0000) == 0x3600_0000 // TBZ / TBNZ
        || (w & 0xFE00_0000) == 0xD600_0000 // BR / BLR / RET
        || w == 0xD503_233F // PACIASP (function entry)
}

#[inline]
fn is_store(w: u32) -> bool {
    // Unsigned-offset / unscaled / pre / post / register-offset STR/STRB/STRH/STUR (integer & FP)
    let is_single = (w & 0x3B00_0000) == 0x3900_0000 && ((w >> 22) & 0x3) == 0
        || (w & 0x3B20_0000) == 0x3800_0000 && ((w >> 22) & 0x3) == 0;
    // STP (integer & SIMD/FP): op0=x010, L=0 (bit 22 == 0)
    let is_pair = (w & 0x3A40_0000) == 0x2800_0000;
    is_single || is_pair
}

#[inline]
fn clobbers_gpr(w: u32, reg: u8) -> bool {
    if is_store(w) {
        return false;
    }
    // NOP / hints / barriers / MSR do not write GPRs (MRS has bit 21 set and does write Xt)
    if (w & 0xFFE0_0000) == 0xD500_0000 {
        return false;
    }
    if (w & 0x1F) as u8 == reg {
        return true;
    }
    // LDP (integer): op0=x010, V=0 (bit 26 == 0), L=1 (bit 22 == 1) writes Rt2 at bits [14:10]
    (w & 0x3E40_0000) == 0x2840_0000 && ((w >> 10) & 0x1F) as u8 == reg
}

/// Decode `ADR Xd, #imm` or `ADRP Xn, page` + `ADD Xd, Xn, #imm12` (allowing up
/// to 6 non-clobbering instructions scheduled between `ADRP` and `ADD`).
fn decode_pc_rel_addr(img: &[u8], sec_start: usize, pc: usize) -> Option<(u8, usize)> {
    let w = read_u32(img, pc)?;
    // ADR Xd, #imm
    if (w & 0x9F00_0000) == 0x1000_0000 {
        let rd = (w & 0x1F) as u8;
        if rd >= 31 {
            return None;
        }
        let immlo = ((w >> 29) & 0x3) as i64;
        let immhi = ((w >> 5) & 0x7_FFFF) as i64;
        let signed = (((immhi << 2) | immlo) << 43) >> 43;
        let tgt = pc.checked_add_signed(signed as isize)?;
        return (tgt < img.len()).then_some((rd, tgt));
    }
    // ADD Xd, Xn, #imm12 (sh = 0)
    if (w & 0xFFC0_0000) != 0x9100_0000 {
        return None;
    }
    let rd = (w & 0x1F) as u8;
    let rn = ((w >> 5) & 0x1F) as u8;
    if rd >= 31 || rn >= 31 {
        return None;
    }
    let add_imm = ((w >> 10) & 0xFFF) as usize;

    let mut back = 1usize;
    while back <= 6 {
        let Some(adrp_pc) = pc.checked_sub(back * 4) else {
            break;
        };
        if adrp_pc < sec_start {
            break;
        }
        let prev = read_u32(img, adrp_pc)?;
        if is_control_flow(prev) {
            break;
        }
        if (prev & 0x9F00_0000) == 0x9000_0000 && (prev & 0x1F) as u8 == rn {
            let immlo = ((prev >> 29) & 0x3) as i64;
            let immhi = ((prev >> 5) & 0x7_FFFF) as i64;
            let signed = (((immhi << 2) | immlo) << 43) >> 43;
            let page = (adrp_pc & !0xFFFusize).checked_add_signed((signed << 12) as isize)?;
            let tgt = page.checked_add(add_imm)?;
            return (tgt < img.len()).then_some((rd, tgt));
        }
        if clobbers_gpr(prev, rn) {
            break;
        }
        back += 1;
    }
    None
}

fn find_unique_str_xref(
    img: &[u8],
    secs: &[ExecSection],
    needle: &[u8],
    err_miss: &'static str,
    err_ambig: &'static str,
) -> Result<(ExecSection, usize), &'static str> {
    let mut found: Option<(ExecSection, usize)> = None;
    for &sec in secs {
        let mut pc = sec.start;
        while pc < sec.end {
            if let Some((_, tgt)) = decode_pc_rel_addr(img, sec.start, pc) {
                if cstr_matches(img, tgt, needle) {
                    if found.is_some() {
                        return Err(err_ambig);
                    }
                    found = Some((sec, pc));
                }
            }
            pc += 4;
        }
    }
    found.ok_or(err_miss)
}

#[inline]
fn is_zero_cmp(w: u32) -> bool {
    (w & 0xFFFF_FC1F) == 0x7100_001F // CMP Wn, #0
        || (w & 0xFFFF_FC1F) == 0xF100_001F // CMP Xn, #0
        || (w & 0xFFE0_FC1F) == 0x6A00_001F // TST Wn, Wm
        || (w & 0xFFE0_FC1F) == 0xEA00_001F // TST Xn, Xm
}

/// Site 1: `androidboot.vbmeta.device_state` -> force `"locked"` by rewriting
/// `CSEL Xd, Xlocked, Xunlocked, EQ/NE` into `MOV Xd, Xlocked`.
fn locate_device_state_site(
    img: &[u8],
    secs: &[ExecSection],
) -> Result<ResolvedPatch, &'static str> {
    let (sec, anchor_pc) = find_unique_str_xref(
        img,
        secs,
        STR_DEVICE_STATE,
        "SIG_DEVSTATE_STR",
        "SIG_DEVSTATE_AMBIG",
    )?;

    let win_start = anchor_pc.saturating_sub(64).max(sec.start);
    let win_end = anchor_pc.saturating_add(48).min(sec.end);
    let mut reg_locked: Option<u8> = None;
    let mut reg_unlocked: Option<u8> = None;

    let mut p = win_start;
    while p < win_end {
        if let Some((reg, tgt)) = decode_pc_rel_addr(img, sec.start, p) {
            if cstr_matches(img, tgt, STR_LOCKED) {
                if reg_locked.is_some_and(|prev| prev != reg) {
                    return Err("SIG_DEVSTATE_AMBIG");
                }
                reg_locked = Some(reg);
            } else if cstr_matches(img, tgt, STR_UNLOCKED) {
                if reg_unlocked.is_some_and(|prev| prev != reg) {
                    return Err("SIG_DEVSTATE_AMBIG");
                }
                reg_unlocked = Some(reg);
            }
        }
        p += 4;
    }

    let (Some(reg_l), Some(reg_u)) = (reg_locked, reg_unlocked) else {
        return Err("SIG_DEVSTATE_REGS");
    };
    if reg_l == reg_u {
        return Err("SIG_DEVSTATE_REGS");
    }

    let scan_start = anchor_pc.saturating_sub(24).max(sec.start);
    let scan_end = anchor_pc.saturating_add(48).min(sec.end);
    let mov_locked_prefix = 0xAA00_03E0u32 | ((reg_l as u32) << 16);

    let mut found: Option<ResolvedPatch> = None;
    let mut pc = scan_start;
    while pc < scan_end {
        let Some(w) = read_u32(img, pc) else {
            break;
        };
        let candidate = if (w & 0xFFE0_0C00) == 0x9A80_0000 {
            // Stock: CSEL Xd, Xn, Xm, EQ/NE selecting between locked and unlocked
            let rd = (w & 0x1F) as u8;
            let rn = ((w >> 5) & 0x1F) as u8;
            let cond = ((w >> 12) & 0xF) as u8;
            let rm = ((w >> 16) & 0x1F) as u8;
            let regs_match = (rn == reg_l && rm == reg_u) || (rn == reg_u && rm == reg_l);
            if rd < 31 && regs_match && cond <= 1 {
                Some(ResolvedPatch {
                    rva: pc,
                    original: w,
                    replacement: mov_locked_prefix | (rd as u32),
                    already_patched: false,
                })
            } else {
                None
            }
        } else if (w & 0xFFFF_FFE0) == mov_locked_prefix {
            // Already patched: MOV Xd, Xlocked between a zero-compare and a BL
            let rd = (w & 0x1F) as u8;
            let has_cmp_before = {
                let mut ok = false;
                for k in 1..=4usize {
                    let Some(q) = pc.checked_sub(k * 4) else {
                        break;
                    };
                    if q < sec.start {
                        break;
                    }
                    let Some(pw) = read_u32(img, q) else {
                        break;
                    };
                    if is_control_flow(pw) {
                        break;
                    }
                    if is_zero_cmp(pw) {
                        ok = true;
                        break;
                    }
                }
                ok
            };
            let has_bl_after = (1..=3usize).any(|k| {
                pc.checked_add(k * 4)
                    .filter(|&q| q < sec.end)
                    .and_then(|q| read_u32(img, q))
                    .is_some_and(|nw| (nw & 0xFC00_0000) == 0x9400_0000)
            });
            if rd < 31 && has_cmp_before && has_bl_after {
                Some(ResolvedPatch {
                    rva: pc,
                    original: w,
                    replacement: w,
                    already_patched: true,
                })
            } else {
                None
            }
        } else {
            None
        };

        if let Some(patch) = candidate {
            if found.is_some() {
                return Err("SIG_DEVSTATE_AMBIG");
            }
            found = Some(patch);
        }
        pc += 4;
    }

    found.ok_or("SIG_DEVSTATE_SITE")
}

/// Site 2: `androidboot.verifiedbootstate=` -> force `Info->BootState = GREEN (0)`
/// by rewriting `STR Wt, [Xn, #uimm12*4]` into `STR WZR, [Xn, #uimm12*4]`.
/// Also returns `(base_rn, state_imm12)` for cross-checking Site 3.
fn locate_boot_state_site(
    img: &[u8],
    secs: &[ExecSection],
) -> Result<(ResolvedPatch, u8, u32), &'static str> {
    let (sec, anchor_pc) = find_unique_str_xref(
        img,
        secs,
        STR_VERIFIED_BOOT_STATE,
        "SIG_VBS_STR",
        "SIG_VBS_AMBIG",
    )?;

    let back_start = anchor_pc.saturating_sub(96).max(sec.start);
    let fwd_end = anchor_pc.saturating_add(112).min(sec.end);
    let mut found: Option<(ResolvedPatch, u8, u32)> = None;

    let mut p = back_start;
    while p < anchor_pc {
        let Some(w) = read_u32(img, p) else {
            break;
        };
        // MOV Wr, #2 (YELLOW)
        if (w & 0xFFFF_FFE0) == 0x5280_0040 {
            let r = w & 0x1F;
            if r < 31 {
                // CSEL Wdst, WZR, Wr, EQ  or  CSEL Wdst, Wr, WZR, NE within +4..+12
                let mut csel_hit: Option<(usize, u32)> = None;
                for off in [4usize, 8, 12] {
                    let q = p + off;
                    if q >= anchor_pc {
                        break;
                    }
                    if let Some(wc) = read_u32(img, q) {
                        let dst = wc & 0x1F;
                        if dst < 31
                            && (wc == (0x1A80_03E0 | (r << 16) | dst)
                                || wc == (0x1A9F_1000 | (r << 5) | dst))
                        {
                            csel_hit = Some((q, dst));
                            break;
                        }
                    }
                }

                if let Some((csel_pc, dst)) = csel_hit {
                    let store_end = (csel_pc + 24).min(anchor_pc);
                    let mut s_pc = csel_pc + 4;
                    while s_pc < store_end {
                        let Some(ws) = read_u32(img, s_pc) else {
                            break;
                        };
                        // STR Wt, [Xn, #uimm12*4]
                        if (ws & 0xFFC0_0000) == 0xB900_0000 {
                            let rt = ws & 0x1F;
                            let rn = ((ws >> 5) & 0x1F) as u8;
                            let imm12 = (ws >> 10) & 0xFFF;
                            if rn < 31 && (rt == dst || rt == 31) {
                                // Cross-verify LDRSW / LDR of the exact same [Xn, #imm12*4]
                                // right after the verifiedbootstate= string reference.
                                let ldrsw_prefix = 0xB980_0000u32 | (imm12 << 10) | ((rn as u32) << 5);
                                let ldr_prefix = 0xB940_0000u32 | (imm12 << 10) | ((rn as u32) << 5);
                                let mut has_reload = false;
                                let mut k = anchor_pc + 4;
                                while k < fwd_end {
                                    if let Some(wk) = read_u32(img, k) {
                                        let masked = wk & 0xFFFF_FFE0;
                                        if masked == ldrsw_prefix || masked == ldr_prefix {
                                            has_reload = true;
                                            break;
                                        }
                                    }
                                    k += 4;
                                }
                                if has_reload {
                                    let patch = ResolvedPatch {
                                        rva: s_pc,
                                        original: ws,
                                        replacement: (ws & !0x1F) | 31,
                                        already_patched: rt == 31,
                                    };
                                    if found.is_some_and(|(prev, _, _)| prev.rva != patch.rva) {
                                        return Err("SIG_VBS_AMBIG");
                                    }
                                    found = Some((patch, rn, imm12));
                                    break;
                                }
                            }
                        }
                        s_pc += 4;
                    }
                }
            }
        }
        p += 4;
    }

    found.ok_or("SIG_VBS_SITE")
}

/// Site 3: Keymaster `SetBootState` unlock flag -> force `0` by rewriting
/// `STRB Wt, [sp, #sp_off]` into `STRB WZR, [sp, #sp_off]`, anchored to the
/// `androidboot.keymaster=1` block and the `[base_rn, #state_imm12*4]` field
/// discovered by Site 2.
fn locate_keymaster_unlock_site(
    img: &[u8],
    secs: &[ExecSection],
    base_rn: u8,
    state_imm12: u32,
) -> Result<ResolvedPatch, &'static str> {
    let (sec, anchor_pc) = find_unique_str_xref(
        img,
        secs,
        STR_KEYMASTER,
        "SIG_KM_STR",
        "SIG_KM_AMBIG",
    )?;

    let scan_end = anchor_pc.saturating_add(384).min(sec.end);
    let ldr_state_prefix = 0xB940_0000u32 | (state_imm12 << 10) | ((base_rn as u32) << 5);
    let mut found: Option<ResolvedPatch> = None;

    let mut p = anchor_pc;
    while p < scan_end {
        let Some(w) = read_u32(img, p) else {
            break;
        };
        if (w & 0xFFFF_FFE0) == ldr_state_prefix {
            let w_state = w & 0x1F;
            if w_state < 31 {
                let st_end = (p + 64).min(sec.end);
                let mut q = p + 4;
                while q < st_end {
                    let Some(wst) = read_u32(img, q) else {
                        break;
                    };
                    // KMSetBootParams layout: IsUnlocked (u8) at sp+off, BootState (u32) at sp+off+4
                    let sp_state_off = if (wst & 0xFFC0_03E0) == 0x2900_03E0
                        && (wst & 0x1F) == w_state
                    {
                        // STP w_state, w_keylen, [sp, #imm7*4]
                        let imm7 = (wst >> 15) & 0x7F;
                        if (1..64).contains(&imm7) {
                            Some((imm7 as usize) * 4)
                        } else {
                            None
                        }
                    } else if (wst & 0xFFC0_03FF) == (0xB900_03E0 | w_state) {
                        // STR w_state, [sp, #uimm12*4]
                        let uimm12 = (wst >> 10) & 0xFFF;
                        if (1..1024).contains(&uimm12) {
                            Some((uimm12 as usize) * 4)
                        } else {
                            None
                        }
                    } else {
                        None
                    };

                    if let Some(state_off) = sp_state_off {
                        let unlock_off = state_off - 4;
                        if unlock_off < 4096 {
                            let strb_prefix = 0x3900_03E0u32 | ((unlock_off as u32) << 10);
                            let strb_end = q.saturating_add(20).min(sec.end);
                            let mut r = p.saturating_sub(24).max(anchor_pc);
                            while r < strb_end {
                                if r != q {
                                    if let Some(wsb) = read_u32(img, r) {
                                        if (wsb & 0xFFFF_FFE0) == strb_prefix {
                                            let rt = wsb & 0x1F;
                                            let patch = ResolvedPatch {
                                                rva: r,
                                                original: wsb,
                                                replacement: (wsb & !0x1F) | 31,
                                                already_patched: rt == 31,
                                            };
                                            if found.is_some_and(|prev| prev.rva != patch.rva) {
                                                return Err("SIG_KM_AMBIG");
                                            }
                                            found = Some(patch);
                                        }
                                    }
                                }
                                r += 4;
                            }
                        }
                        break;
                    }
                    q += 4;
                }
            }
        }
        p += 4;
    }

    found.ok_or("SIG_KM_SITE")
}

/// Locate all three fake-relock sites in a loaded PE32+ AArch64 `LinuxLoader`
/// image and verify uniform state (all stock or all already-patched).
pub fn locate_fake_relock_plan(img: &[u8]) -> Result<FakeRelockPlan, &'static str> {
    let (secs_buf, nsecs) = parse_exec_sections(img)?;
    let secs = &secs_buf[..nsecs];

    let s1 = locate_device_state_site(img, secs)?;
    let (s2, base_rn, state_imm12) = locate_boot_state_site(img, secs)?;
    let s3 = locate_keymaster_unlock_site(img, secs, base_rn, state_imm12)?;

    if s1.rva == s2.rva || s1.rva == s3.rva || s2.rva == s3.rva {
        return Err("SIG_COLLISION");
    }

    let sites = [s1, s2, s3];
    let patched_cnt = sites.iter().filter(|s| s.already_patched).count();
    let status = match patched_cnt {
        0 => PlanStatus::Ready,
        3 => PlanStatus::AlreadyPatched,
        _ => return Err("PARTIAL"),
    };
    Ok(FakeRelockPlan { sites, status })
}
