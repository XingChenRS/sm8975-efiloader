//! Target driver: xiaomi-madrid (Xiaomi 18 Pro Max / SM8975 Hawi).
//!
//! Resident UEFI Boot Service Driver that hooks `LoadImage` / `StartImage` to
//! apply signature-located `patch-fake-relock` edits to stock `LinuxLoader.efi`
//! after hardware unlock. Uses PE parsing and ARM64 instruction/string
//! signatures from `driver/src/fake_relock.rs` (zero hardcoded RVAs) and fails
//! closed without writing on any signature miss, ambiguity, or partial state.
//! Statically validated on RedMagic 12 (SM8975) and Xiaomi 18 Pro Max stock
//! `LinuxLoader` images.

#![no_main]
#![no_std]

extern crate alloc;

#[path = "../fake_relock.rs"]
mod fake_relock;

use alloc::format;
use core::arch::asm;
use core::ffi::c_void;
use core::ptr::NonNull;
use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use fake_relock::{FakeRelockPlan, PlanStatus, locate_fake_relock_plan};
use uefi::boot::{self, OpenProtocolAttributes, OpenProtocolParams, Tpl};
use uefi::prelude::*;
use uefi::proto::loaded_image::LoadedImage;
use uefi::proto::media::file::{File, FileAttribute, FileMode};
use uefi::proto::media::fs::SimpleFileSystem;
use uefi::{CStr16, Guid, Handle, Status, cstr16, guid};
use uefi_raw::Boolean;
use uefi_raw::protocol::device_path::DevicePathProtocol as RawDevicePath;
use uefi_raw::table::boot::BootServices as RawBootServices;

#[cfg(not(feature = "patch-fake-relock"))]
compile_error!("xiaomi-madrid requires patch-fake-relock");
#[cfg(feature = "patch-no-unlock")]
compile_error!("xiaomi-madrid cannot combine patch-no-unlock");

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
const LL_VARIANT_NAME: &str = "fake-relock-sig";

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
static PATCHED_BASE: AtomicUsize = AtomicUsize::new(0);
static PATCH_APPLIED: AtomicBool = AtomicBool::new(false);
static IN_HOOK: AtomicBool = AtomicBool::new(false);

fn find_bytes(haystack: &[u8], needle: &[u8]) -> Option<usize> {
    if needle.is_empty() || needle.len() > haystack.len() {
        return None;
    }
    haystack.windows(needle.len()).position(|w| w == needle)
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

/// Patch one 32-bit code word, clearing `EFI_MEMORY_RO` on its page for the
/// write and restoring the attribute afterwards.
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

struct PatchOutcome {
    code: &'static str,
    changed: u32,
    attrs: u64,
    rvas: [usize; 3],
}

impl PatchOutcome {
    const fn fail(code: &'static str) -> Self {
        Self {
            code,
            changed: 0,
            attrs: 0,
            rvas: [0; 3],
        }
    }
}

unsafe fn apply_loader_patches(
    bt: *mut RawBootServices,
    base: usize,
    size: usize,
) -> PatchOutcome {
    let view = unsafe { core::slice::from_raw_parts(base as *const u8, size) };
    let plan: FakeRelockPlan = match locate_fake_relock_plan(view) {
        Ok(p) => p,
        Err(e) => return PatchOutcome::fail(e),
    };
    let rvas = [plan.sites[0].rva, plan.sites[1].rva, plan.sites[2].rva];

    if plan.status == PlanStatus::AlreadyPatched {
        return PatchOutcome {
            code: "ALREADY",
            changed: 0,
            attrs: 0,
            rvas,
        };
    }

    let Some(proto) = (unsafe { locate_mem_attr(bt) }) else {
        return PatchOutcome::fail("NO_MEMATTR");
    };

    let mut applied: [(usize, u32, u32); 3] = [(0, 0, 0); 3];
    let mut applied_len = 0usize;
    let mut attrs_seen = 0u64;

    for site in plan.sites {
        match unsafe { patch_code_word(proto, base, size, site.rva, site.original, site.replacement) }
        {
            Ok((true, attrs)) => {
                applied[applied_len] = (site.rva, site.original, site.replacement);
                applied_len += 1;
                attrs_seen = attrs;
            }
            Ok((false, _)) => {}
            Err(e) => {
                // Roll back earlier writes so a write failure never leaves a partial patch.
                for &(rva, orig, repl) in applied[..applied_len].iter().rev() {
                    let _ = unsafe { patch_code_word(proto, base, size, rva, repl, orig) };
                }
                return PatchOutcome {
                    code: e,
                    changed: 0,
                    attrs: attrs_seen,
                    rvas,
                };
            }
        }
    }

    PatchOutcome {
        code: "OK",
        changed: applied_len as u32,
        attrs: attrs_seen,
        rvas,
    }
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
    let is_ll = if base == PATCHED_BASE.load(Ordering::Acquire) {
        true
    } else if (0x40000..=0x400000).contains(&size) {
        let view = unsafe { core::slice::from_raw_parts(base as *const u8, size) };
        find_bytes(view, b" androidboot.verifiedbootstate=").is_some()
            && find_bytes(view, b"androidboot.vbmeta.device_state").is_some()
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
    let outcome = if bt_addr != 0 {
        unsafe { apply_loader_patches(bt_addr as *mut RawBootServices, base, size) }
    } else {
        PatchOutcome::fail("NO_BT")
    };

    if outcome.code != "OK" && outcome.code != "ALREADY" {
        let line = format!(
            "[SKIP {stage}] base=0x{base:X} size=0x{size:X} code={}\n",
            outcome.code
        );
        log_to_qmcs(&line, false);
        return;
    }

    PATCH_APPLIED.store(true, Ordering::Release);
    PATCHED_BASE.store(base, Ordering::Release);

    if stage == "LOAD" {
        unsafe { restore_load_hook() };
    } else {
        unsafe { restore_all_hooks() };
    }

    let entry = format!(
        "[HIT {stage}] LinuxLoader base=0x{base:X} size=0x{size:X} code={} patched={} sites=0x{:X},0x{:X},0x{:X} variant={LL_VARIANT_NAME} code_attrs=0x{:X}\n",
        outcome.code,
        outcome.changed,
        outcome.rvas[0],
        outcome.rvas[1],
        outcome.rvas[2],
        outcome.attrs,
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
        let out_h = if status == Status::SUCCESS && !image_handle.is_null() {
            unsafe { *image_handle }
        } else {
            core::ptr::null_mut()
        };

        if !out_h.is_null() {
            if let Some((base, size, is_ll)) = inspect_image(out_h) {
                if is_ll {
                    apply_linuxloader_patch("LOAD", base, size);
                }
            }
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
        if let Some((base, size, is_ll)) = inspect_image(image_handle) {
            if is_ll {
                if !PATCH_APPLIED.load(Ordering::Acquire) {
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
