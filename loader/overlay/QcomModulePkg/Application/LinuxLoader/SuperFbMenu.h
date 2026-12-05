/**
 * @file SuperFbMenu.h
 * Shared declarations for the unified SM8975 EFI Loader (full profile modules:
 * FAT/EXT4 volume stack, USB Mass Storage, Volumes/EFI Browser).
 */

#ifndef __SUPER_FB_MENU_H__
#define __SUPER_FB_MENU_H__

#include <Uefi.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/SimpleFileSystem.h>

#define SFB_DESC_CHARS       48
#define SFB_PATH_CHARS       256
#define SFB_MAX_DIR_ENTRIES  128

/* ---- SuperFbFat.c: embedded DiskIo/EXT4 stack & volume helpers ---------- */

EFI_STATUS
SfbStartFatStack (
  VOID
  );

VOID
SfbStopFatStack (
  VOID
  );

VOID
SfbConnectAll (
  VOID
  );

EFI_STATUS
SfbLocateVolumes (
  OUT EFI_HANDLE  **Handles,
  OUT UINTN       *Count
  );

BOOLEAN
SfbIsFatVolume (
  IN EFI_HANDLE  Volume
  );

BOOLEAN
SfbIsExt4Volume (
  IN EFI_HANDLE  Volume
  );

EFI_STATUS
SfbOpenVolumeRoot (
  IN  EFI_HANDLE          Volume,
  OUT EFI_FILE_PROTOCOL  **Root
  );

BOOLEAN
SfbFileExists (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path
  );

EFI_STATUS
SfbReadFileBytes (
  IN  EFI_FILE_PROTOCOL  *Root,
  IN  CONST CHAR16       *Path,
  OUT VOID               *Buffer,
  IN  UINTN              MaxBytes,
  OUT UINTN              *BytesRead
  );

BOOLEAN
SfbIsEfiDriverFile (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *Path
  );

VOID
SfbGetVolumeLabel (
  IN  EFI_FILE_PROTOCOL  *Root,
  OUT CHAR16             *Out,
  IN  UINTN              OutChars
  );

/* ---- SuperFbBrowser.c: volume directory browser & EFI launcher ---------- */

BOOLEAN
SfbBrowseVolume (
  IN EFI_HANDLE    Volume,
  IN CONST CHAR16  *VolumeLabel,
  IN CONST CHAR16  *BrowseRoot
  );

EFI_STATUS
SfbLaunchEfiFile (
  IN EFI_HANDLE    Volume,
  IN CONST CHAR16  *FullPath,
  IN CONST CHAR16  *DisplayName OPTIONAL
  );

EFI_STATUS
SfbLoadDriverFile (
  IN EFI_HANDLE    Volume,
  IN CONST CHAR16  *FullPath
  );

/* ---- SuperFbAdvanced.c: USB Mass Storage & Volumes Browser -------------- */

VOID
SfbRunMassStorageMenu (
  VOID
  );

VOID
SfbRunVolumesMenu (
  VOID
  );

/* ---- Partition table lazy initializer & hot-refresh (LinuxLoader.c) ----- */

VOID
SfbEnsurePartitionsEnumerated (
  VOID
  );

EFI_STATUS
SfbRefreshAllStorage (
  VOID
  );

#endif /* __SUPER_FB_MENU_H__ */
