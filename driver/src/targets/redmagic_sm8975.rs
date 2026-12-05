#![no_main]
#![no_std]

extern crate alloc;

use alloc::format;
use alloc::vec;
use core::arch::asm;
use core::ffi::c_void;
use core::fmt::Write;
use core::ptr::NonNull;
use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use font8x8::{BASIC_FONTS, UnicodeFonts};
use uefi::boot::{self, OpenProtocolAttributes, OpenProtocolParams, Tpl};
use uefi::prelude::*;
use uefi::proto::console::gop::{BltOp, BltPixel, BltRegion, GraphicsOutput};
use uefi::proto::loaded_image::LoadedImage;
use uefi::proto::media::file::{File, FileAttribute, FileMode};
use uefi::proto::media::fs::SimpleFileSystem;
use uefi::{CStr16, Guid, Handle, Status, cstr16, guid, system};
use uefi_raw::Boolean;
use uefi_raw::protocol::device_path::DevicePathProtocol as RawDevicePath;
use uefi_raw::table::boot::BootServices as RawBootServices;

type LoadImageFn = unsafe extern "efiapi" fn(
    boot_policy: Boolean,
    parent_image_handle: *mut c_void,
    device_path: *const RawDevicePath,
    source_buffer: *const u8,
    source_size: usize,
    image_handle: *mut *mut c_void,
) -> Status;

type StartImageFn = unsafe extern "efiapi" fn(
    image_handle: *mut c_void,
    exit_data_size: *mut usize,
    exit_data: *mut *mut u16,
) -> Status;

const LOG_PATH: &CStr16 = cstr16!(r"\MEMPATCH.LOG");

// RVAs in the NX819J stock LinuxLoader. The original words are strict fingerprints:
// an image that does not match every one of them is never patched.
// Base set (always on): disables the QR second-level check and the relock branch, so a
// keymaster-TA RPMB unlock is not undone by the stock root check.
const LL_CODE_PATCHES: [(usize, u32, u32); 3] = [
    // QRCodeAuthenticationPassed -> always return 1.
    (0x34430, 0xD503_233F, 0x5280_0020), // paciasp               -> mov w0, #1
    (0x34434, 0xFC19_0FE8, 0xD65F_03C0), // str d8, [sp, #-0x70]! -> ret
    // Relock branch (SetUnlockValue(0,0)) -> never taken.
    (0x75B4, 0x3400_0268, 0xD503_201F), // cbz w8, 0x7600        -> nop
];

// Optional variant selected from target.json -> driver.patch_variants.
// All variant sites are pre-validated together with the base set: a foreign image is
// never partially patched.
#[cfg(all(feature = "patch-fake-relock", feature = "patch-no-unlock"))]
compile_error!("patch-fake-relock and patch-no-unlock are mutually exclusive");

#[cfg(feature = "patch-fake-relock")]
const LL_VARIANT_NAME: &str = "fake-relock";
#[cfg(feature = "patch-no-unlock")]
const LL_VARIANT_NAME: &str = "no-unlock";
#[cfg(not(any(feature = "patch-fake-relock", feature = "patch-no-unlock")))]
const LL_VARIANT_NAME: &str = "base";

// Config A: RPMB is really unlocked (is_unlocked/is_critical=1). Hide that from every
// reporting point while leaving the AVB allow-error behaviour untouched.
#[cfg(feature = "patch-fake-relock")]
const LL_VARIANT_PATCHES: &[(usize, u32, u32)] = &[
    // androidboot.vbmeta.device_state -> "locked".
    (0x22D68, 0x9A89_0142, 0xAA0A_03E2), // csel x2,x10,x9,eq      -> mov x2,x10
    // verifiedbootstate -> green and Keymaster Set Boot State state field -> 0.
    (0x150F8, 0xB904_3A68, 0xB904_3A7F), // str w8,[x19,#0x438]    -> str wzr,[x19,#0x438]
    // Keymaster "Set Boot State" unlock byte -> 0.
    (0x151E4, 0x3900_C3F5, 0x3900_C3FF), // strb w21,[sp,#0x30]    -> strb wzr,[sp,#0x30]
];

// Config B: RPMB stays locked; AVB is made to always succeed. sub_22164 is the
// common AvbSlotVerify wrapper called by both boot paths. Force its internal
// allow-verification-error bit so verification errors still populate slot data,
// and force its return value to OK so both locked and unlocked callers take the
// success path. No caller, qtvm or boot-state patches.
#[cfg(feature = "patch-no-unlock")]
const LL_VARIANT_PATCHES: &[(usize, u32, u32)] = &[
    (0x223AC, 0x1200_0359, 0x5280_0039), // and w25,w26,#1 -> mov w25,#1 (always allow)
    (0x2234C, 0x2A16_03E0, 0x5280_0000), // mov w0,w22     -> mov w0,#0 (AvbSlotVerify OK)
];

#[cfg(not(any(feature = "patch-fake-relock", feature = "patch-no-unlock")))]
const LL_VARIANT_PATCHES: &[(usize, u32, u32)] = &[];

fn all_code_patches() -> impl Iterator<Item = &'static (usize, u32, u32)> {
    LL_CODE_PATCHES.iter().chain(LL_VARIANT_PATCHES.iter())
}

// Stock "boot loader is unlocked" warning in .data (C string at 0x6B288, 219 bytes
// including the leading newlines). Replaced in memory and zero-padded to the same size.
const LL_WARN_RVA: usize = 0x6B288;
const LL_WARN_SIZE: usize = 219;
const LL_WARN_NEW: &[u8] =
    b"The boot loader is unlocked by mlxc&mako. provide support: nw team. qq grop:1046847685.";

// UEFI 2.10 EFI_MEMORY_ATTRIBUTE_PROTOCOL
const EFI_MEMORY_ATTRIBUTE_PROTOCOL_GUID: Guid = guid!("f4560cf6-40ec-4b4a-a192-bf1d57d0b189");
const EFI_MEMORY_RO: u64 = 0x0000_0000_0002_0000;

#[repr(C)]
struct EfiMemoryAttributeProtocol {
    get_memory_attributes: unsafe extern "efiapi" fn(
        this: *mut EfiMemoryAttributeProtocol,
        base_address: u64,
        length: u64,
        attributes: *mut u64,
    ) -> Status,
    set_memory_attributes: unsafe extern "efiapi" fn(
        this: *mut EfiMemoryAttributeProtocol,
        base_address: u64,
        length: u64,
        attributes: u64,
    ) -> Status,
    clear_memory_attributes: unsafe extern "efiapi" fn(
        this: *mut EfiMemoryAttributeProtocol,
        base_address: u64,
        length: u64,
        attributes: u64,
    ) -> Status,
}

static ORIG_LOAD_IMAGE: AtomicUsize = AtomicUsize::new(0);
static ORIG_START_IMAGE: AtomicUsize = AtomicUsize::new(0);
static BOOT_SERVICES_PTR: AtomicUsize = AtomicUsize::new(0);
static DRV_IMAGE_HANDLE: AtomicUsize = AtomicUsize::new(0);
static QMCS_DEV_HANDLE: AtomicUsize = AtomicUsize::new(0);
static LOAD_SEQ: AtomicUsize = AtomicUsize::new(0);
static START_SEQ: AtomicUsize = AtomicUsize::new(0);
static PATCHED_BASE: AtomicUsize = AtomicUsize::new(0);
static PATCH_APPLIED: AtomicBool = AtomicBool::new(false);
static IN_HOOK: AtomicBool = AtomicBool::new(false);

const BANNER_BG: BltPixel = BltPixel::new(10, 64, 32);
const BANNER_BAR: BltPixel = BltPixel::new(46, 204, 113);
const WHITE: BltPixel = BltPixel::new(248, 255, 250);
const YELLOW: BltPixel = BltPixel::new(255, 232, 128);

fn find_bytes(haystack: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() || needle.len() > haystack.len() {
        return None;
    }
    haystack.windows(needle.len()).position(|w| w == needle)
}

#[allow(dead_code)]
fn replace_all_same_len(buf: &mut [u8], needle: &[u8], replacement: &[u8]) -> usize {
    debug_assert_eq!(needle.len(), replacement.len());
    let mut count = 0;
    let mut pos = 0;
    while pos + needle.len() <= buf.len() {
        if let Some(rel) = find_bytes(&buf[pos..], needle) {
            let at = pos + rel;
            buf[at..at + needle.len()].copy_from_slice(replacement);
            count += 1;
            pos = at + needle.len();
        } else {
            break;
        }
    }
    count
}

#[inline(always)]
unsafe fn flush_icache_range(addr: usize, len: usize) {
    let start = addr & !63usize;
    let end = (addr + len + 63) & !63usize;
    let mut cur = start;
    while cur < end {
        unsafe {
            asm!("dc cvau, {0}", in(reg) cur, options(nostack, preserves_flags));
        }
        cur += 64;
    }
    unsafe {
        asm!(
            "dsb ish",
            "ic iallu",
            "dsb ish",
            "isb",
            options(nostack, preserves_flags)
        );
    }
}

unsafe fn update_bs_crc32(bt: *mut RawBootServices) {
    unsafe {
        (*bt).header.crc = 0;
        let mut crc: u32 = 0;
        let _ = ((*bt).calculate_crc32)(
            bt as *const c_void,
            (*bt).header.size as usize,
            &mut crc,
        );
        (*bt).header.crc = crc;
    }
}

unsafe fn restore_load_hook() {
    let bt_addr = BOOT_SERVICES_PTR.load(Ordering::Acquire);
    let orig_load = ORIG_LOAD_IMAGE.load(Ordering::Acquire);
    if bt_addr == 0 || orig_load == 0 {
        return;
    }
    let bt = bt_addr as *mut RawBootServices;
    unsafe {
        let tpl = ((*bt).raise_tpl)(Tpl::HIGH_LEVEL);
        (*bt).load_image = core::mem::transmute::<usize, LoadImageFn>(orig_load);
        update_bs_crc32(bt);
        ((*bt).restore_tpl)(tpl);
    }
}

unsafe fn restore_all_hooks() {
    let bt_addr = BOOT_SERVICES_PTR.load(Ordering::Acquire);
    let orig_load = ORIG_LOAD_IMAGE.load(Ordering::Acquire);
    let orig_start = ORIG_START_IMAGE.load(Ordering::Acquire);
    if bt_addr == 0 || orig_load == 0 || orig_start == 0 {
        return;
    }
    let bt = bt_addr as *mut RawBootServices;
    unsafe {
        let tpl = ((*bt).raise_tpl)(Tpl::HIGH_LEVEL);
        (*bt).load_image = core::mem::transmute::<usize, LoadImageFn>(orig_load);
        (*bt).start_image = core::mem::transmute::<usize, StartImageFn>(orig_start);
        update_bs_crc32(bt);
        ((*bt).restore_tpl)(tpl);
    }
}

/// Write/append ASCII bytes to `\MEMPATCH.LOG` on qmcs and immediately flush + close.
fn log_to_qmcs(text: &str, truncate: bool) {
    let Some(agent) = (unsafe { Handle::from_ptr(DRV_IMAGE_HANDLE.load(Ordering::Acquire) as *mut c_void) }) else {
        return;
    };
    let Some(dev) = (unsafe { Handle::from_ptr(QMCS_DEV_HANDLE.load(Ordering::Acquire) as *mut c_void) }) else {
        return;
    };

    let Ok(mut sfs) = (unsafe {
        boot::open_protocol::<SimpleFileSystem>(
            OpenProtocolParams {
                handle: dev,
                agent,
                controller: None,
            },
            OpenProtocolAttributes::GetProtocol,
        )
    }) else {
        return;
    };

    let Ok(mut root) = sfs.open_volume() else {
        return;
    };

    if truncate {
        if let Ok(existing) = root.open(LOG_PATH, FileMode::ReadWrite, FileAttribute::empty()) {
            let _ = existing.delete();
        }
    }

    let Ok(handle) = root.open(LOG_PATH, FileMode::CreateReadWrite, FileAttribute::empty()) else {
        return;
    };

    if let Some(mut reg) = handle.into_regular_file() {
        if !truncate {
            let _ = reg.set_position(u64::MAX);
        }
        let _ = reg.write(text.as_bytes());
        let _ = reg.flush();
    }
    let _ = root.flush();
}

fn draw_rect(gop: &mut GraphicsOutput, color: BltPixel, x: usize, y: usize, w: usize, h: usize) {
    if w > 0 && h > 0 {
        let _ = gop.blt(BltOp::VideoFill {
            color,
            dest: (x, y),
            dims: (w, h),
        });
    }
}

fn draw_text(
    gop: &mut GraphicsOutput,
    value: &str,
    center_x: usize,
    y: usize,
    scale: usize,
    fg: BltPixel,
    bg: BltPixel,
) {
    let width = value.len() * 8 * scale;
    let height = 8 * scale;
    if width == 0 || height == 0 {
        return;
    }
    let mut pixels = vec![bg; width * height];
    for (idx, ch) in value.chars().enumerate() {
        if let Some(glyph) = BASIC_FONTS.get(ch) {
            for (row, bits) in glyph.iter().enumerate() {
                for col in 0..8 {
                    if (bits >> col) & 1 == 0 {
                        continue;
                    }
                    let x = (idx * 8 + col) * scale;
                    for dy in 0..scale {
                        let start = (row * scale + dy) * width + x;
                        pixels[start..start + scale].fill(fg);
                    }
                }
            }
        }
    }
    let _ = gop.blt(BltOp::BufferToVideo {
        buffer: &pixels,
        src: BltRegion::Full,
        dest: (center_x.saturating_sub(width / 2), y),
        dims: (width, height),
    });
}

#[allow(dead_code)]
fn show_hit_banner(line1: &str, line2: &str, line3: &str) {
    system::with_stdout(|out| {
        let _ = write!(out, "\r\n{line1}\r\n{line2}\r\n{line3}\r\n");
    });

    let Some(agent) = (unsafe { Handle::from_ptr(DRV_IMAGE_HANDLE.load(Ordering::Acquire) as *mut c_void) }) else {
        return;
    };

    if let Ok(handle) = boot::get_handle_for_protocol::<GraphicsOutput>() {
        if let Ok(mut gop) = unsafe {
            boot::open_protocol::<GraphicsOutput>(
                OpenProtocolParams {
                    handle,
                    agent,
                    controller: None,
                },
                OpenProtocolAttributes::GetProtocol,
            )
        } {
            let (width, height) = gop.current_mode_info().resolution();
            if width >= 480 && height >= 480 {
                let band_h = (height / 4).clamp(180, 400);
                let top = height / 6;
                draw_rect(&mut gop, BANNER_BG, 0, top, width, band_h);
                draw_rect(&mut gop, BANNER_BAR, 0, top, width, 8);
                draw_rect(&mut gop, BANNER_BAR, 0, top + band_h - 8, width, 8);

                let s1 = (width / (line1.len().max(1) * 9)).clamp(1, 5);
                let s2 = (width / (line2.len().max(1) * 9)).clamp(1, 4);
                let s3 = (width / (line3.len().max(1) * 9)).clamp(1, 4);
                draw_text(&mut gop, line1, width / 2, top + 28, s1, WHITE, BANNER_BG);
                draw_text(&mut gop, line2, width / 2, top + 48 + 8 * s1, s2, YELLOW, BANNER_BG);
                draw_text(
                    &mut gop,
                    line3,
                    width / 2,
                    top + 68 + 8 * s1 + 8 * s2,
                    s3,
                    WHITE,
                    BANNER_BG,
                );
            }
        }
    }
}

#[allow(dead_code)]
fn find_writable_data_section(img: &[u8]) -> Option<(usize, usize)> {
    if img.len() < 0x100 || &img[0..2] != b"MZ" {
        return None;
    }
    let pe_off = u32::from_le_bytes(img[0x3c..0x40].try_into().ok()?) as usize;
    if pe_off + 24 > img.len() || &img[pe_off..pe_off + 4] != b"PE\0\0" {
        return None;
    }
    let nsect = u16::from_le_bytes(img[pe_off + 6..pe_off + 8].try_into().ok()?) as usize;
    let opt_sz = u16::from_le_bytes(img[pe_off + 20..pe_off + 22].try_into().ok()?) as usize;
    let sect_off = pe_off + 24 + opt_sz;
    for i in 0..nsect {
        let off = sect_off + i * 40;
        if off + 40 > img.len() {
            break;
        }
        let name = &img[off..off + 8];
        let vsz = u32::from_le_bytes(img[off + 8..off + 12].try_into().ok()?) as usize;
        let va = u32::from_le_bytes(img[off + 12..off + 16].try_into().ok()?) as usize;
        let chars = u32::from_le_bytes(img[off + 36..off + 40].try_into().ok()?);
        if (chars & 0x8000_0000) != 0
            && name.starts_with(b".data")
            && va.checked_add(vsz).is_some_and(|end| end <= img.len())
        {
            return Some((va, vsz));
        }
    }
    None
}

#[allow(dead_code)]
unsafe fn try_patch_text_ro(
    bt: *mut RawBootServices,
    img_base: usize,
    img_size: usize,
) -> (&'static str, u64) {
    let mut proto_ptr: *mut c_void = core::ptr::null_mut();
    let st = unsafe {
        ((*bt).locate_protocol)(
            &EFI_MEMORY_ATTRIBUTE_PROTOCOL_GUID,
            core::ptr::null_mut(),
            &mut proto_ptr,
        )
    };
    if st != Status::SUCCESS || proto_ptr.is_null() {
        return ("NO_MEMATTR", 0);
    }
    let proto = proto_ptr as *mut EfiMemoryAttributeProtocol;

    let slice = unsafe { core::slice::from_raw_parts(img_base as *const u8, img_size) };
    let needle = b"Fastboot: Initializing...";
    let replacement = b"MemPatch: Initializing...";
    let Some(off) = find_bytes(slice, needle) else {
        return ("SIG_MISS", 0);
    };

    let target_addr = img_base + off;
    let page_start = (target_addr & !0xFFFusize) as u64;
    let page_end = ((target_addr + needle.len() + 0xFFFusize) & !0xFFFusize) as u64;
    let page_len = page_end - page_start;

    let mut attrs: u64 = 0;
    let st_get = unsafe { ((*proto).get_memory_attributes)(proto, page_start, page_len, &mut attrs) };
    if st_get != Status::SUCCESS {
        return ("GET_ATTR_ERR", 0);
    }

    if (attrs & EFI_MEMORY_RO) != 0 {
        let st_clr = unsafe {
            ((*proto).clear_memory_attributes)(proto, page_start, page_len, EFI_MEMORY_RO)
        };
        if st_clr != Status::SUCCESS {
            return ("CLR_RO_ERR", attrs);
        }
    }

    unsafe {
        core::ptr::copy_nonoverlapping(
            replacement.as_ptr(),
            target_addr as *mut u8,
            replacement.len(),
        );
        flush_icache_range(target_addr, replacement.len());
    }

    let verified = unsafe {
        core::slice::from_raw_parts(target_addr as *const u8, replacement.len()) == replacement
    };

    if (attrs & EFI_MEMORY_RO) != 0 {
        let _ = unsafe {
            ((*proto).set_memory_attributes)(proto, page_start, page_len, EFI_MEMORY_RO)
        };
    }

    (if verified { "TEXT_OK" } else { "VERIFY_FAIL" }, attrs)
}

unsafe fn locate_mem_attr(bt: *mut RawBootServices) -> Option<*mut EfiMemoryAttributeProtocol> {
    let mut proto: *mut c_void = core::ptr::null_mut();
    let st = unsafe {
        ((*bt).locate_protocol)(
            &EFI_MEMORY_ATTRIBUTE_PROTOCOL_GUID,
            core::ptr::null_mut(),
            &mut proto,
        )
    };
    if st == Status::SUCCESS && !proto.is_null() {
        Some(proto as *mut EfiMemoryAttributeProtocol)
    } else {
        None
    }
}

/// Patch one 32-bit code word, clearing EFI_MEMORY_RO on its page for the write and
/// restoring the attribute afterwards. Returns Ok((changed, attrs)).
unsafe fn patch_code_word(
    proto: *mut EfiMemoryAttributeProtocol,
    base: usize,
    size: usize,
    rva: usize,
    expected: u32,
    replacement: u32,
) -> Result<(bool, u64), &'static str> {
    if rva.checked_add(4).is_none_or(|end| end > size) {
        return Err("RVA_OOB");
    }
    let addr = base + rva;
    let slot = addr as *mut u32;
    let cur = unsafe { core::ptr::read_volatile(slot) };
    if cur == replacement {
        return Ok((false, 0));
    }
    if cur != expected {
        return Err("FP_MISMATCH");
    }

    let page_start = (addr & !0xFFFusize) as u64;
    let page_end = ((addr + 4 + 0xFFFusize) & !0xFFFusize) as u64;
    let page_len = page_end - page_start;
    let mut attrs: u64 = 0;
    let st = unsafe { ((*proto).get_memory_attributes)(proto, page_start, page_len, &mut attrs) };
    if st != Status::SUCCESS {
        return Err("GET_ATTR");
    }
    let was_ro = (attrs & EFI_MEMORY_RO) != 0;
    if was_ro {
        let st = unsafe {
            ((*proto).clear_memory_attributes)(proto, page_start, page_len, EFI_MEMORY_RO)
        };
        if st != Status::SUCCESS {
            return Err("CLR_RO");
        }
    }

    unsafe { core::ptr::write_volatile(slot, replacement) };
    unsafe { flush_icache_range(addr, 4) };
    let ok = unsafe { core::ptr::read_volatile(slot) == replacement };

    if was_ro {
        let _ = unsafe {
            ((*proto).set_memory_attributes)(proto, page_start, page_len, EFI_MEMORY_RO)
        };
    }
    if !ok {
        return Err("VERIFY");
    }
    Ok((true, attrs))
}

unsafe fn apply_loader_patches(
    bt: *mut RawBootServices,
    base: usize,
    size: usize,
) -> (&'static str, u32, u64) {
    // Pre-validate every site first so a foreign image is never partially patched.
    let mut todo = 0usize;
    for &(rva, orig, new) in all_code_patches() {
        if rva.checked_add(4).is_none_or(|end| end > size) {
            return ("RVA_OOB", 0, 0);
        }
        let cur = unsafe { core::ptr::read_volatile((base + rva) as *const u32) };
        if cur == new {
            continue;
        }
        if cur != orig {
            return ("FP_MISMATCH", 0, 0);
        }
        todo += 1;
    }
    if todo == 0 {
        return ("ALREADY", 0, 0);
    }

    let Some(proto) = (unsafe { locate_mem_attr(bt) }) else {
        return ("NO_MEMATTR", 0, 0);
    };
    let mut changed = 0u32;
    let mut attrs_seen = 0u64;
    for &(rva, orig, new) in all_code_patches() {
        let cur = unsafe { core::ptr::read_volatile((base + rva) as *const u32) };
        if cur == new {
            continue;
        }
        match unsafe { patch_code_word(proto, base, size, rva, orig, new) } {
            Ok((true, attrs)) => {
                changed += 1;
                attrs_seen = attrs;
            }
            Ok((false, _)) => {}
            Err(e) => return (e, changed, attrs_seen),
        }
    }
    ("OK", changed, attrs_seen)
}

unsafe fn patch_unlock_warning(base: usize, size: usize) -> &'static str {
    if LL_WARN_RVA.checked_add(LL_WARN_SIZE).is_none_or(|end| end > size) {
        return "RVA_OOB";
    }
    let slot = (base + LL_WARN_RVA) as *mut u8;
    let cur = unsafe { core::slice::from_raw_parts(slot, LL_WARN_SIZE) };
    if cur[..LL_WARN_NEW.len()] == *LL_WARN_NEW
        && cur[LL_WARN_NEW.len()..].iter().all(|&b| b == 0)
    {
        return "ALREADY";
    }
    // Strict: only replace the stock unlocked-warning text.
    if !cur.starts_with(b"\n\nThe boot loader is unlocked") {
        return "FP_MISMATCH";
    }
    unsafe {
        core::ptr::copy_nonoverlapping(LL_WARN_NEW.as_ptr(), slot, LL_WARN_NEW.len());
        core::ptr::write_bytes(
            slot.add(LL_WARN_NEW.len()),
            0,
            LL_WARN_SIZE - LL_WARN_NEW.len(),
        );
    }
    "OK"
}

fn inspect_image(handle: *mut c_void) -> Option<(usize, usize, bool)> {
    let agent = unsafe { Handle::from_ptr(DRV_IMAGE_HANDLE.load(Ordering::Acquire) as *mut c_void) }?;
    let target = unsafe { Handle::from_ptr(handle) }?;
    let loaded = unsafe {
        boot::open_protocol::<LoadedImage>(
            OpenProtocolParams {
                handle: target,
                agent,
                controller: None,
            },
            OpenProtocolAttributes::GetProtocol,
        )
        .ok()?
    };
    let (base_ptr, size_u64) = loaded.info();
    let base = base_ptr as usize;
    let size = size_u64 as usize;
    if base == 0 || size < 0x1000 || size > 0x2000_0000 {
        return Some((base, size, false));
    }
    let is_ll = if base != 0 && base == PATCHED_BASE.load(Ordering::Acquire) {
        true
    } else if size >= 0x40000 && size <= 0x400000 {
        let view = unsafe { core::slice::from_raw_parts(base as *const u8, size) };
        find_bytes(view, b" androidboot.verifiedbootstate=").is_some()
            && (find_bytes(view, b"PRESS POWER KEY TO PAUSE BOOT").is_some()
                || find_bytes(view, b"The boot loader is unlocked").is_some()
                || find_bytes(view, b"[MEMPATCH OK] PAUSE BOOT     ").is_some())
    } else {
        false
    };
    Some((base, size, is_ll))
}

fn apply_linuxloader_patch(stage: &str, base: usize, size: usize) {
    if PATCH_APPLIED.load(Ordering::Acquire) {
        return;
    }

    let bt_addr = BOOT_SERVICES_PTR.load(Ordering::Acquire);
    let (code_res, code_changed, code_attrs) = if bt_addr != 0 {
        unsafe { apply_loader_patches(bt_addr as *mut RawBootServices, base, size) }
    } else {
        ("NO_BT", 0, 0)
    };

    // Only a verified stock image (or one that already carries our patches) is a hit.
    // A fingerprint mismatch leaves the hooks armed for the real LinuxLoader.
    if code_res != "OK" && code_res != "ALREADY" {
        let line = format!("[SKIP {stage}] base=0x{base:X} size=0x{size:X} code={code_res}\n");
        log_to_qmcs(&line, false);
        return;
    }

    PATCH_APPLIED.store(true, Ordering::Release);
    PATCHED_BASE.store(base, Ordering::Release);

    // At LOAD stage, unhook LoadImage immediately but keep StartImage armed so we also log
    // exact execution handoff to the patched LinuxLoader image.
    if stage == "LOAD" {
        unsafe { restore_load_hook() };
    } else {
        unsafe { restore_all_hooks() };
    }

    let warn_res = unsafe { patch_unlock_warning(base, size) };
    let entry = format!(
        "[HIT {stage}] LinuxLoader base=0x{base:X} size=0x{size:X} code={code_res} patched={code_changed} variant={LL_VARIANT_NAME} code_attrs=0x{code_attrs:X} warn={warn_res} qr=off relock=off\n"
    );
    log_to_qmcs(&entry, false);
}

unsafe extern "efiapi" fn hooked_load_image(
    boot_policy: Boolean,
    parent_image_handle: *mut c_void,
    device_path: *const RawDevicePath,
    source_buffer: *const u8,
    source_size: usize,
    image_handle: *mut *mut c_void,
) -> Status {
    let orig: LoadImageFn = unsafe { core::mem::transmute(ORIG_LOAD_IMAGE.load(Ordering::Acquire)) };
    let status = unsafe {
        orig(
            boot_policy,
            parent_image_handle,
            device_path,
            source_buffer,
            source_size,
            image_handle,
        )
    };

    if IN_HOOK
        .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
        .is_ok()
    {
        let seq = LOAD_SEQ.fetch_add(1, Ordering::Relaxed) + 1;
        let out_h = if status == Status::SUCCESS && !image_handle.is_null() {
            unsafe { *image_handle }
        } else {
            core::ptr::null_mut()
        };

        if !out_h.is_null() {
            if let Some((base, size, is_ll)) = inspect_image(out_h) {
                if seq <= 32 || is_ll {
                    let line = format!(
                        "[LOAD #{seq}] st={status:?} h=0x{:X} base=0x{base:X} size=0x{size:X} ll={is_ll}\n",
                        out_h as usize
                    );
                    log_to_qmcs(&line, false);
                }
                if is_ll {
                    apply_linuxloader_patch("LOAD", base, size);
                }
            }
        } else if seq <= 16 {
            let line = format!(
                "[LOAD #{seq}] st={status:?} src_sz=0x{source_size:X} dp=0x{:X}\n",
                device_path as usize
            );
            log_to_qmcs(&line, false);
        }
        IN_HOOK.store(false, Ordering::Release);
    }

    status
}

unsafe extern "efiapi" fn hooked_start_image(
    image_handle: *mut c_void,
    exit_data_size: *mut usize,
    exit_data: *mut *mut u16,
) -> Status {
    let orig: StartImageFn = unsafe { core::mem::transmute(ORIG_START_IMAGE.load(Ordering::Acquire)) };

    if IN_HOOK
        .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
        .is_ok()
    {
        let seq = START_SEQ.fetch_add(1, Ordering::Relaxed) + 1;
        if let Some((base, size, is_ll)) = inspect_image(image_handle) {
            let already_patched = PATCH_APPLIED.load(Ordering::Acquire);
            if seq <= 32 || is_ll {
                let line = format!(
                    "[START #{seq}] h=0x{:X} base=0x{base:X} size=0x{size:X} ll={is_ll} patched={already_patched}\n",
                    image_handle as usize
                );
                log_to_qmcs(&line, false);
            }
            if is_ll {
                if !already_patched {
                    apply_linuxloader_patch("START", base, size);
                } else {
                    unsafe { restore_all_hooks() };
                }
            }
        }
        IN_HOOK.store(false, Ordering::Release);
    }

    unsafe { orig(image_handle, exit_data_size, exit_data) }
}

#[entry]
fn main() -> Status {
    let _ = uefi::helpers::init();

    let Some(st_ptr) = uefi::table::system_table_raw() else {
        return Status::UNSUPPORTED;
    };
    let bt_ptr = unsafe { st_ptr.as_ref().boot_services };
    let Some(bt_nn) = NonNull::new(bt_ptr) else {
        return Status::UNSUPPORTED;
    };
    let bt = bt_nn.as_ptr();

    let drv_handle = boot::image_handle();
    DRV_IMAGE_HANDLE.store(drv_handle.as_ptr() as usize, Ordering::Release);
    BOOT_SERVICES_PTR.store(bt as usize, Ordering::Release);

    if let Ok(loaded) = unsafe {
        boot::open_protocol::<LoadedImage>(
            OpenProtocolParams {
                handle: drv_handle,
                agent: drv_handle,
                controller: None,
            },
            OpenProtocolAttributes::GetProtocol,
        )
    } {
        if let Some(dev) = loaded.device() {
            QMCS_DEV_HANDLE.store(dev.as_ptr() as usize, Ordering::Release);
        }
    }

    let orig_load: LoadImageFn;
    let orig_start: StartImageFn;
    unsafe {
        let tpl = ((*bt).raise_tpl)(Tpl::HIGH_LEVEL);
        orig_load = (*bt).load_image;
        orig_start = (*bt).start_image;
        ORIG_LOAD_IMAGE.store(orig_load as usize, Ordering::Release);
        ORIG_START_IMAGE.store(orig_start as usize, Ordering::Release);
        (*bt).load_image = hooked_load_image;
        (*bt).start_image = hooked_start_image;
        update_bs_crc32(bt);
        ((*bt).restore_tpl)(tpl);
    }

    let init_line = format!(
        "[INIT] MemPatchDrv armed: Load=0x{:X} Start=0x{:X} qmcs=0x{:X}\n",
        orig_load as usize,
        orig_start as usize,
        QMCS_DEV_HANDLE.load(Ordering::Acquire),
    );
    log_to_qmcs(&init_line, true);

    Status::SUCCESS
}
