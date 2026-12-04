//! Target skeleton: vivo-pd2606 resident UEFI Boot Service Driver.
//!
//! Build:
//!   cargo build --release --target aarch64-unknown-uefi --offline \
//!     --features target-vivo-pd2606 --bin vivo-pd2606
//!
//! Contract:
//! - Loaded from `qmcs:\efisp\MemPatchDrv.efi` by the unified BootMenu.efi on
//!   normal boot (when Volume Down is not held).
//! - Must return `Status::SUCCESS` to stay resident in Boot Services memory
//!   when the loader returns `EFI_WARN_STALE_DATA` to Qualcomm BDS.
//! - Must NOT write to RPMB or `persist`.
//! - Target-specific hooks / sub-profiles (e.g. Cargo features under
//!   `target-vivo-pd2606`) should be implemented inside this module.

#![no_main]
#![no_std]

extern crate alloc;

use uefi::prelude::*;

#[entry]
fn main() -> Status {
    let _ = uefi::helpers::init();

    // Placeholder target entry: returns SUCCESS without modifying runtime state.
    // Implement vivo-pd2606 specific initialization here when porting to device.
    Status::SUCCESS
}
