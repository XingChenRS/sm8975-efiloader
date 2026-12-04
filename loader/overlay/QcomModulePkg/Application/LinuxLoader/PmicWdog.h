/**
 * @file PmicWdog.h
 * Optional Qualcomm PMIC PON hardware watchdog disable & NVRAM persistence
 * hook slots for SM8975/Qcom targets.
 *
 * Compile-time flags:
 * - ENABLE_PMIC_WDOG_DISABLE (0 or 1): Disable hardware PMIC PON watchdog on
 *   targets (e.g. vivo-pd2606) where prolonged menu/fastboot sessions trip a
 *   hardware reset. Safe read-only PE validation before invoking protocol fn.
 * - ENABLE_NVRAM_PERSIST (0 or 1): Reserved slot for next-phase RPMB/NVRAM
 *   BootOrder/BootNext persistence. Disabled (0) until persistence phase.
 */

#ifndef __PMIC_WDOG_H__
#define __PMIC_WDOG_H__

#include <Uefi.h>

/**
 * Disable Qualcomm PMIC PON hardware watchdog if ENABLE_PMIC_WDOG_DISABLE==1.
 * No-op returning EFI_SUCCESS when compiled out.
 */
EFI_STATUS
SfbDisablePmicWatchdog (
  VOID
  );

/**
 * Reserved persistence hook: ensure Boot#### / BootNext points to this loader.
 * No-op returning EFI_SUCCESS when ENABLE_NVRAM_PERSIST==0.
 */
EFI_STATUS
SfbPersistEnsureBootEntry (
  IN EFI_HANDLE  ImageHandle
  );

#endif /* __PMIC_WDOG_H__ */
