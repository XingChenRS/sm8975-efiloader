/**
 * @file LinuxLoader.c
 * Unified single-image SM8975/Qcom EFI Loader (BootMenu.efi).
 *
 * Replaces the previous two-stage BootMenu.efi -> BDS.efi chain with a single
 * EDK2 UEFI application supporting two compile-time profiles:
 *
 *   - FULL profile (SFB_MINIMAL_BUILD == 0, default for development & rescue):
 *       Normal boot (no Vol-Down): silently arms resident \efisp\MemPatchDrv.efi
 *         and returns EFI_WARN_STALE_DATA to hand off to stock abl LinuxLoader.
 *       Vol-Down held: opens unified large-font GOP Rescue Menu (signature:
 *         "mistyluna&sd nw group") with:
 *           1. Superfastboot (SM8975 fastboot: getvar/flash/erase/fetch/boot)
 *           2. No Patch (Native Android fallback, clean teardown)
 *           3. USB Mass Storage (Export Partition / Export LUN)
 *           4. Volumes & EFI Browser (FAT + read-only EXT4 + SfbMemFixup)
 *           5. LogFS View & Dump (\UefiLog_last.txt -> \UEFILOG.DUMP)
 *           6. Power & Reboot (Normal / Fastboot / Recovery / EDL / Power Off)
 *
 *   - MINIMAL profile (SFB_MINIMAL_BUILD == 1, release-only, NOT for dev):
 *       Normal boot: arms resident \efisp\MemPatchDrv.efi -> EFI_WARN_STALE_DATA.
 *       Vol-Down held: minimal 2-item GOP menu (Superfastboot / No Patch).
 *       MSC, Volumes/Browser, Ext4, SfbMemFixup, LogFS, and Power submenu are
 *       completely excluded from compilation and linking.
 *
 * Optional compile-time flags:
 *   - ENABLE_PMIC_WDOG_DISABLE (0/1): Disable Qualcomm PMIC PON watchdog.
 *   - ENABLE_NVRAM_PERSIST     (0/1): Maintain standard UEFI BootOrder/BootNext.
 */

#include "AutoGen.h"
#include "LinuxLoaderLib.h"
#include "PmicWdog.h"
#include "UiGop.h"

#include <FastbootLib/FastbootMain.h>
#include <Guid/FileInfo.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PartitionTableUpdate.h>
#include <Library/PrintLib.h>
#include <Library/ShutdownServices.h>
#include <Library/StackCanary.h>
#include <Library/ThreadStack.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>

#if !defined(SFB_MINIMAL_BUILD) || (SFB_MINIMAL_BUILD == 0)
#include "SfbDiagUi.h"
#include "SfbAutoLoop.h"
#include "SfbLogFs.h"
#include "SuperFbMenu.h"
#include <Library/SfbHwDiag.h>
#include <Library/SfbMemFixup.h>
#endif

#define DEFAULT_STACK_CHK_GUARD   0xc0c0c0c0
#define VOL_DOWN_WINDOW_MS        1000
#define RESIDENT_DRIVER_PATH      L"\\efisp\\MemPatchDrv.efi"

/* Returning EFI_WARN_STALE_DATA tells Qualcomm BDS to continue to native abl
 * LinuxLoader rather than dropping into the firmware Boot Manager Menu. */
#define NATIVE_FALLBACK_STATUS    EFI_WARN_STALE_DATA

STATIC BOOLEAN  mPartitionsEnumerated = FALSE;

VOID
SfbEnsurePartitionsEnumerated (
  VOID
  )
{
  EFI_STATUS  Status;

  if (mPartitionsEnumerated) {
    return;
  }
  Status = EnumeratePartitions ();
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "EnumeratePartitions failed: %r\n", Status));
  } else {
    UpdatePartitionEntries ();
    mPartitionsEnumerated = TRUE;
  }
}

#if !defined(SFB_MINIMAL_BUILD) || (SFB_MINIMAL_BUILD == 0)
EFI_STATUS
SfbRefreshAllStorage (
  VOID
  )
{
  EFI_STATUS  Status;

  SfbEnsurePartitionsEnumerated ();
  Status = SfbDiagRefreshPartitions ();
  if (!EFI_ERROR (Status)) {
    mPartitionsEnumerated = TRUE;
  }
  SfbConnectAll ();
  return Status;
}
#endif

/**
 * Load and start the target resident driver (\efisp\MemPatchDrv.efi) from the
 * same FAT volume (qmcs) this loader was launched from, leaving it resident.
 * Uses FileDevicePath (with FromBuffer + FilePath fallback) to satisfy SM8975
 * CoreLoadImage non-NULL DevicePath requirements.
 */
STATIC
VOID
ArmResidentDriver (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS                       Status;
  EFI_LOADED_IMAGE_PROTOCOL        *Li = NULL;
  EFI_DEVICE_PATH_PROTOCOL         *Dp = NULL;
  EFI_HANDLE                       DrvHandle = NULL;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Sfs = NULL;
  EFI_FILE_PROTOCOL                *Root = NULL;
  EFI_FILE_PROTOCOL                *File = NULL;
  EFI_FILE_INFO                    *Info = NULL;
  UINTN                            InfoSize;
  VOID                             *Buf = NULL;
  UINTN                            ReadSize;

  Status = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid,
                                (VOID **)&Li);
  if (EFI_ERROR (Status) || Li == NULL || Li->DeviceHandle == NULL) {
    return;
  }

  Dp = FileDevicePath (Li->DeviceHandle, RESIDENT_DRIVER_PATH);
  if (Dp == NULL) {
    return;
  }

  Status = gBS->LoadImage (FALSE, ImageHandle, Dp, NULL, 0, &DrvHandle);
  if (EFI_ERROR (Status)) {
    /* Fallback: read file into buffer while keeping non-NULL DevicePath */
    if (!EFI_ERROR (gBS->HandleProtocol (Li->DeviceHandle,
                                         &gEfiSimpleFileSystemProtocolGuid,
                                         (VOID **)&Sfs)) &&
        Sfs != NULL &&
        !EFI_ERROR (Sfs->OpenVolume (Sfs, &Root)) && Root != NULL) {
      if (!EFI_ERROR (Root->Open (Root, &File, RESIDENT_DRIVER_PATH,
                                  EFI_FILE_MODE_READ, 0)) && File != NULL) {
        InfoSize = SIZE_OF_EFI_FILE_INFO + 256;
        Info = AllocateZeroPool (InfoSize);
        if (Info != NULL &&
            !EFI_ERROR (File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info)) &&
            Info->FileSize > 0 && Info->FileSize <= (4 * 1024 * 1024)) {
          ReadSize = (UINTN)Info->FileSize;
          Buf = AllocatePool (ReadSize);
          if (Buf != NULL && !EFI_ERROR (File->Read (File, &ReadSize, Buf))) {
            Status = gBS->LoadImage (FALSE, ImageHandle, Dp, Buf, ReadSize,
                                     &DrvHandle);
          }
          if (Buf != NULL) {
            FreePool (Buf);
          }
        }
        if (Info != NULL) {
          FreePool (Info);
        }
        File->Close (File);
      }
      Root->Close (Root);
    }
  }

  FreePool (Dp);

  if (!EFI_ERROR (Status) && DrvHandle != NULL) {
    /* Deliberately kept resident; do not unload on success. */
    Status = gBS->StartImage (DrvHandle, NULL, NULL);
    if (EFI_ERROR (Status)) {
      DEBUG ((EFI_D_ERROR, "Resident driver start failed: %r\n", Status));
      (VOID)gBS->UnloadImage (DrvHandle);
    }
  }
}

STATIC
VOID
RunSuperfastbootSession (
  VOID
  )
{
  EFI_STATUS    Status;
  CHAR16        ProdLine[64];
  CONST CHAR16  *Lines[4];

  UiDrawStatusScreen (UiAccentCyan, L"SUPERFASTBOOT",
                      L"Initializing UFS partition table...",
                      NULL, 0, L"PLEASE WAIT...");

  SfbEnsurePartitionsEnumerated ();

  UnicodeSPrint (ProdLine, sizeof (ProdLine),
                 L"Product: %a   USB Transport: Active", PRODUCT_NAME);
  Lines[0] = ProdLine;
#if defined(SFB_MINIMAL_BUILD) && (SFB_MINIMAL_BUILD == 1)
  Lines[1] = L"Cmds: getvar / flash / erase / fetch / boot / reboot";
  Lines[2] = L"Exit on-device: Power (Return to Boot Menu)";
#else
  Lines[1] = L"Fetch: <part>|lun0..5|gpt0..5|ramoops|hwdiag | Push: oem esp-write";
  Lines[2] = L"OEM: boot-efi | esp-write | esp-rm | auto-sfb | refresh | edl | exit";
#endif
  Lines[3] = L"Exit: Power (Return to Menu)  |  Host: fastboot oem exit";

  while (TRUE) {
    UiDrawStatusScreen (UiAccentGreen, L"SUPERFASTBOOT MODE",
                        L"WAITING FOR FASTBOOT HOST",
                        Lines, 4,
                        L"POWER: RETURN TO MENU   |   HOST: fastboot oem exit");

#if !defined(SFB_MINIMAL_BUILD) || (SFB_MINIMAL_BUILD == 0)
    SfbRegisterAutoLoopFastbootCmds ();
#endif
    Status = FastbootInitialize ();
    UiSettleAndDrainKeys (200);
    if (EFI_ERROR (Status)) {
      UiShowNotice (L"SUPERFASTBOOT FAILED",
                    L"FastbootInitialize returned an error.", Status, TRUE);
      break;
    }

#if !defined(SFB_MINIMAL_BUILD) || (SFB_MINIMAL_BUILD == 0)
    {
      CHAR16      BootPath[SFB_PATH_CHARS];
      EFI_HANDLE  EspVol = NULL;

      if (SfbConsumePendingBootPath (BootPath, ARRAY_SIZE (BootPath))) {
        Status = SfbLocateEspVolume (&EspVol);
        if (!EFI_ERROR (Status)) {
          Status = SfbLaunchEfiFile (EspVol, BootPath, L"PC Remote EFI Boot");
        }
        UiShowNotice (L"REMOTE EFI RETURNED",
                      BootPath, Status, FALSE);
        gBS->Stall (1500 * 1000);
        continue;
      }
    }
#endif
    break;
  }
}

#if !defined(SFB_MINIMAL_BUILD) || (SFB_MINIMAL_BUILD == 0)

STATIC
VOID
RunPowerRebootMenu (
  VOID
  )
{
  STATIC CONST UI_MENU_ITEM  Items[5] = {
    { L"[RST]", L"Restart Device (Normal)" },
    { L"[FB ]", L"Reboot to Stock Fastboot" },
    { L"[REC]", L"Reboot to Recovery" },
    { L"[EDL]", L"Reboot to EDL (9008)" },
    { L"[OFF]", L"Power Off" }
  };
  INTN  Chosen;

  Chosen = UiRunChoiceMenu (L"POWER & REBOOT",
                            L"Select Qualcomm reset reason",
                            Items, 5, 0, TRUE);
  switch (Chosen) {
  case 0:
    UiDrawStatusScreen (UiAccentCyan, L"RESTARTING...", NULL, NULL, 0, NULL);
    RebootDevice (NORMAL_MODE);
    break;
  case 1:
    UiDrawStatusScreen (UiAccentCyan, L"REBOOTING TO FASTBOOT...", NULL, NULL, 0, NULL);
    RebootDevice (FASTBOOT_MODE);
    break;
  case 2:
    UiDrawStatusScreen (UiAccentCyan, L"REBOOTING TO RECOVERY...", NULL, NULL, 0, NULL);
    RebootDevice (RECOVERY_MODE);
    break;
  case 3:
    UiDrawStatusScreen (UiAccentAmber, L"REBOOTING TO EDL (9008)...", NULL, NULL, 0, NULL);
    RebootDevice (EMERGENCY_DLOAD);
    break;
  case 4:
    UiDrawStatusScreen (UiAccentRed, L"POWERING OFF...", NULL, NULL, 0, NULL);
    ShutdownDevice ();
    break;
  default:
    break;
  }
}

#endif /* !SFB_MINIMAL_BUILD */

STATIC
VOID
RunUnifiedRescueMenu (
  IN EFI_HANDLE  ImageHandle
  )
{
  CHAR16  Subtitle[96];

  /* Absorb the Volume-Down hold that entered the rescue menu so it cannot
   * immediately move the cursor off row 0. */
  UiSettleAndDrainKeys (180);

#if defined(SFB_MINIMAL_BUILD) && (SFB_MINIMAL_BUILD == 1)
  STATIC CONST UI_MENU_ITEM  Items[2] = {
    { L"[FB ]", L"Superfastboot" },
    { L"[OS ]", L"No Patch (Native Android)" }
  };
  UINTN  Cursor = 0;

  UnicodeSPrint (Subtitle, sizeof (Subtitle),
                 L"PRODUCT: %a   [MINIMAL RELEASE]", PRODUCT_NAME);

  while (TRUE) {
    INTN  Chosen = UiRunChoiceMenu (L"SM8975 EFI LOADER", Subtitle,
                                    Items, ARRAY_SIZE (Items), Cursor, FALSE);
    if (Chosen < 0) {
      continue;
    }
    Cursor = (UINTN)Chosen;
    if (Chosen == 0) {
      RunSuperfastbootSession ();
    } else {
      return;
    }
  }
#else
  STATIC CONST UI_MENU_ITEM  Items[8] = {
    { L"[PAT]", L"Patched Boot Continue (Android)" },
    { L"[FB ]", L"Superfastboot" },
    { L"[MSC]", L"USB Mass Storage" },
    { L"[FS ]", L"Volumes & EFI Browser" },
    { L"[LOG]", L"LogFS View & Dump" },
    { L"[DBG]", L"Hardware & Ramoops Diag" },
    { L"[OS ]", L"No Patch (Native Android)" },
    { L"[PWR]", L"Power & Reboot" }
  };
  UINTN  Cursor = 0;

  UnicodeSPrint (Subtitle, sizeof (Subtitle),
                 L"PRODUCT: %a   [FULL MULTIBOOT-DEV]", PRODUCT_NAME);

  if (SfbCheckAutoSuperfastboot ()) {
    RunSuperfastbootSession ();
  }

  while (TRUE) {
    INTN  Chosen = UiRunChoiceMenu (L"SM8975 EFI LOADER", Subtitle,
                                    Items, ARRAY_SIZE (Items), Cursor, FALSE);
    if (Chosen < 0) {
      continue;
    }
    Cursor = (UINTN)Chosen;

    switch (Chosen) {
    case 0:
      /* Cleanly tear down lazy drivers/hooks, arm resident LinuxLoader patch
       * driver, and continue booting native Android with hook active. */
      SfbStopFatStack ();
      SfbMemFixupUninstall ();
      ArmResidentDriver (ImageHandle);
      return;
    case 1:
      RunSuperfastbootSession ();
      break;
    case 2:
      SfbRunMassStorageMenu ();
      break;
    case 3:
      SfbRunVolumesMenu ();
      break;
    case 4:
      SfbRunLogFsViewer (ImageHandle);
      break;
    case 5:
      SfbRunDiagMenu (ImageHandle);
      break;
    case 6:
      /* Cleanly remove any lazy-installed drivers/hooks and boot stock Android
       * without loading MemPatchDrv.efi. */
      SfbStopFatStack ();
      SfbMemFixupUninstall ();
      return;
    case 7:
      RunPowerRebootMenu ();
      break;
    default:
      break;
    }
  }
#endif
}

/* Volatile boot-session guard: prevents double execution within one boot when
 * BDS launches BootNext and then falls through to BootOrder[0] (same entry). */
STATIC CONST EFI_GUID mBootMenuSessionGuardGuid = {
  0x7c41a8e2, 0x3b19, 0x4d77,
  { 0x91, 0x2f, 0x60, 0x8a, 0x5c, 0x31, 0x4e, 0x77 }
};

EFI_STATUS
EFIAPI
__attribute__ ((no_sanitize ("safe-stack")))
LinuxLoaderEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  VOID        *GuardMarker = NULL;

  (VOID)SystemTable;

  if (!EFI_ERROR (gBS->LocateProtocol ((EFI_GUID *)&mBootMenuSessionGuardGuid,
                                       NULL, &GuardMarker))) {
    return NATIVE_FALLBACK_STATUS;
  }
  {
    EFI_HANDLE  GuardHandle = NULL;
    (VOID)gBS->InstallProtocolInterface (&GuardHandle,
                                         (EFI_GUID *)&mBootMenuSessionGuardGuid,
                                         EFI_NATIVE_INTERFACE,
                                         NULL);
  }

  DEBUG ((EFI_D_INFO, "Unified Loader Build: %a %a (product=%a)\n",
          __DATE__, __TIME__, PRODUCT_NAME));

  /* Disable UEFI boot watchdog; optionally disable hardware PMIC PON watchdog */
  (VOID)gBS->SetWatchdogTimer (0, 0x10000, 0, NULL);
  (VOID)SfbDisablePmicWatchdog ();
  (VOID)SfbPersistEnsureBootEntry (ImageHandle);

  Status = InitThreadUnsafeStack ();
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "InitThreadUnsafeStack failed: %r\n", Status));
    goto ExitFallback;
  }

#if defined(SFB_MINIMAL_BUILD) && (SFB_MINIMAL_BUILD == 1)
  /* MINIMAL profile: normal boot silently arms resident driver and falls back
   * to native Android; only holding Volume Down enters the 2-item menu. */
  if (!UiDetectVolDownSilent (VOL_DOWN_WINDOW_MS)) {
    ArmResidentDriver (ImageHandle);
    goto ExitFallback;
  }
#endif

  /* FULL (multiboot-dev) always opens BootMenu directly on normal boot so
   * multi-OS bring-up & debugging never require holding Volume Down. Choose
   * "Patched Boot Continue" in the menu to arm MemPatchDrv and boot Android. */
  RunUnifiedRescueMenu (ImageHandle);

ExitFallback:
  UiDrainKeys ();
  __stack_chk_guard = DEFAULT_STACK_CHK_GUARD;
  DeInitThreadUnsafeStack ();
  return NATIVE_FALLBACK_STATUS;
}
