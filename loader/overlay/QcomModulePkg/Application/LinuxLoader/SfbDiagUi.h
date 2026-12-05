/**
 * @file SfbDiagUi.h
 * Hardware diagnostics, CPU/MMFR0(16K)/GOP/MemMap viewer & dumper, ramoops
 * crash log inspector, and storage hot-refresh UI for BootMenu.efi (FULL).
 */

#ifndef __SFB_DIAG_UI_H__
#define __SFB_DIAG_UI_H__

#include <Uefi.h>

/**
 * Interactive Hardware & Ramoops diagnostics submenu:
 *   1. Hardware & CPU/GOP/MemMap Report  (view + dump \HWDIAG.TXT)
 *   2. Ramoops Crash Log (0xD7D00000)    (view + dump \RAMOOPS.TXT & .BIN)
 *   3. Refresh Partitions & Volumes      (hot-rescan UFS GPT + FAT/EXT4)
 */
VOID
SfbRunDiagMenu (
  IN EFI_HANDLE  ImageHandle
  );

#endif /* __SFB_DIAG_UI_H__ */
