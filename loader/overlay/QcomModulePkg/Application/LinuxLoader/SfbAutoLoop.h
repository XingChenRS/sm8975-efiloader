/**
 * @file SfbAutoLoop.h
 * Host-driven EFI file push, remote EFI launch, and fail-safe auto-Superfastboot
 * entry for unattended SM8975 bring-up iteration.
 */

#ifndef __SFB_AUTO_LOOP_H__
#define __SFB_AUTO_LOOP_H__

#include <Uefi.h>

/**
 * Register custom Superfastboot OEM commands before FastbootInitialize():
 *   - oem boot-efi [\EFI\UniXNU\UniXNU.efi]
 *   - oem esp-write <\path\on\efi_esp>   (writes last fastboot stage buffer)
 *   - oem esp-rm <\path\on\efi_esp>
 *   - oem auto-sfb <on|off|status>
 */
VOID
SfbRegisterAutoLoopFastbootCmds (
  VOID
  );

/**
 * If the host issued `fastboot oem boot-efi`, consume and copy the requested
 * path into OutPath and return TRUE.
 */
BOOLEAN
SfbConsumePendingBootPath (
  OUT CHAR16  *OutPath,
  IN  UINTN   OutChars
  );

/**
 * Locate the efi_esp FAT volume handle (ensuring FAT/DiskIo stack is active).
 */
EFI_STATUS
SfbLocateEspVolume (
  OUT EFI_HANDLE  *OutVolume
  );

/**
 * Check if `efi_esp:\.auto_sfb` exists. If present, show a 2-second countdown
 * banner where pressing any physical key cancels and opens normal BootMenu.
 * Returns TRUE if Superfastboot should be entered automatically.
 */
BOOLEAN
SfbCheckAutoSuperfastboot (
  VOID
  );

#endif /* __SFB_AUTO_LOOP_H__ */
