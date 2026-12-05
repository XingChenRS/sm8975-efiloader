/**
 * @file SuperFbBrowser.c
 * FAT/EXT4 volume directory browser and EFI application/driver launcher
 * rendered via the unified GOP UI (UiGop).
 */

#include "SuperFbMenu.h"
#include "UiGop.h"

#include <Guid/FileInfo.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/SfbMemFixup.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/Security.h>
#include <Protocol/Security2.h>

#define SFB_DIR_NAME_CHARS  128

typedef struct {
  CHAR16   Name[SFB_DIR_NAME_CHARS];
  BOOLEAN  IsDir;
  BOOLEAN  IsParent;
} SFB_DIR_ENTRY;

/* ---- Temporary SecurityArch / Security2Arch save & restore -------------- */

STATIC
EFI_STATUS
EFIAPI
SfbAllowSec1 (
  IN CONST EFI_SECURITY_ARCH_PROTOCOL  *This,
  IN UINT32                             AuthenticationStatus,
  IN CONST EFI_DEVICE_PATH_PROTOCOL    *File
  )
{
  (VOID)This;
  (VOID)AuthenticationStatus;
  (VOID)File;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SfbAllowSec2 (
  IN CONST EFI_SECURITY2_ARCH_PROTOCOL  *This,
  IN CONST EFI_DEVICE_PATH_PROTOCOL     *DevicePath,
  IN VOID                               *FileBuffer,
  IN UINTN                              FileSize,
  IN BOOLEAN                            BootPolicy
  )
{
  (VOID)This;
  (VOID)DevicePath;
  (VOID)FileBuffer;
  (VOID)FileSize;
  (VOID)BootPolicy;
  return EFI_SUCCESS;
}

/**
 * Load an EFI image from (Volume, FullPath) with a real DevicePath (required
 * by SM8975 CoreLoadImage), saving & restoring Security/Security2 hooks
 * immediately so zero pointers into our image survive after exit.
 */
STATIC
EFI_STATUS
SfbLoadImageFromVolume (
  IN  EFI_HANDLE    Volume,
  IN  CONST CHAR16  *FullPath,
  OUT EFI_HANDLE    *OutImageHandle
  )
{
  EFI_STATUS                             Status;
  EFI_DEVICE_PATH_PROTOCOL               *Dp;
  EFI_SECURITY_ARCH_PROTOCOL             *Sec1 = NULL;
  EFI_SECURITY2_ARCH_PROTOCOL            *Sec2 = NULL;
  EFI_SECURITY_FILE_AUTHENTICATION_STATE OrigSec1 = NULL;
  EFI_SECURITY2_FILE_AUTHENTICATION      OrigSec2 = NULL;

  *OutImageHandle = NULL;
  if (Volume == NULL || FullPath == NULL || FullPath[0] == L'\0') {
    return EFI_INVALID_PARAMETER;
  }

  Dp = FileDevicePath (Volume, FullPath);
  if (Dp == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiSecurityArchProtocolGuid, NULL,
                                       (VOID **)&Sec1)) && Sec1 != NULL) {
    OrigSec1 = Sec1->FileAuthenticationState;
    Sec1->FileAuthenticationState = SfbAllowSec1;
  }
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiSecurity2ArchProtocolGuid, NULL,
                                       (VOID **)&Sec2)) && Sec2 != NULL) {
    OrigSec2 = Sec2->FileAuthentication;
    Sec2->FileAuthentication = SfbAllowSec2;
  }

  Status = gBS->LoadImage (FALSE, gImageHandle, Dp, NULL, 0, OutImageHandle);

  /* Always restore original security handlers immediately */
  if (Sec2 != NULL && OrigSec2 != NULL) {
    Sec2->FileAuthentication = OrigSec2;
  }
  if (Sec1 != NULL && OrigSec1 != NULL) {
    Sec1->FileAuthenticationState = OrigSec1;
  }

  FreePool (Dp);
  return Status;
}

EFI_STATUS
SfbLoadDriverFile (
  IN EFI_HANDLE    Volume,
  IN CONST CHAR16  *FullPath
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  Handle = NULL;

  Status = SfbLoadImageFromVolume (Volume, FullPath, &Handle);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->StartImage (Handle, NULL, NULL);
  if (EFI_ERROR (Status)) {
    (VOID)gBS->UnloadImage (Handle);
  }
  return Status;
}

EFI_STATUS
SfbLaunchEfiFile (
  IN EFI_HANDLE    Volume,
  IN CONST CHAR16  *FullPath,
  IN CONST CHAR16  *DisplayName OPTIONAL
  )
{
  EFI_STATUS    Status;
  EFI_HANDLE    Handle = NULL;
  CHAR16        *ExitData = NULL;
  UINTN         ExitDataSize = 0;
  CONST CHAR16  *Lines[1];

  /* Ensure UEFI 2.10 memory attributes + TZ DDR map are active for EFI-stub
   * kernels and third-party UEFI payloads. */
  (VOID)SfbMemFixupInstall ();
  (VOID)SfbMemFixupLoadConfig ();

  Lines[0] = (DisplayName != NULL) ? DisplayName : FullPath;
  UiDrawStatusScreen (UiAccentCyan, L"BOOTING EFI IMAGE", FullPath,
                      Lines, 1, L"LOADING...");

  Status = SfbLoadImageFromVolume (Volume, FullPath, &Handle);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->StartImage (Handle, &ExitDataSize, &ExitData);
  (VOID)gBS->UnloadImage (Handle);
  if (ExitData != NULL) {
    FreePool (ExitData);
  }
  return Status;
}

/* ---- Path & directory helpers ------------------------------------------- */

STATIC
BOOLEAN
SfbIsRootPath (
  IN CONST CHAR16  *Path
  )
{
  return (BOOLEAN)(Path[0] == L'\\' && Path[1] == L'\0');
}

STATIC
VOID
SfbJoinPath (
  IN OUT CHAR16    *Path,
  IN UINTN         PathChars,
  IN CONST CHAR16  *Name
  )
{
  UINTN  CurLen;

  if (Path == NULL || Name == NULL || PathChars == 0) {
    return;
  }
  CurLen = StrLen (Path);
  if (CurLen + 1 >= PathChars) {
    return;
  }
  if (!SfbIsRootPath (Path)) {
    StrnCatS (Path, PathChars, L"\\", PathChars - CurLen - 1);
    CurLen = StrLen (Path);
    if (CurLen + 1 >= PathChars) {
      return;
    }
  }
  StrnCatS (Path, PathChars, Name, PathChars - CurLen - 1);
}

STATIC
VOID
SfbParentPath (
  IN OUT CHAR16  *Path
  )
{
  UINTN  Idx;

  if (SfbIsRootPath (Path)) {
    return;
  }
  for (Idx = StrLen (Path); Idx > 0; Idx--) {
    if (Path[Idx - 1] == L'\\') {
      break;
    }
  }
  if (Idx <= 1) {
    Path[0] = L'\\';
    Path[1] = L'\0';
  } else {
    Path[Idx - 1] = L'\0';
  }
}

STATIC
BOOLEAN
SfbIsEfiFile (
  IN CONST CHAR16  *Name
  )
{
  UINTN         Len = StrLen (Name);
  CONST CHAR16  *Ext;

  if (Len < 5) {
    return FALSE;
  }
  Ext = Name + Len - 4;
  return (BOOLEAN)(Ext[0] == L'.' &&
                   (Ext[1] == L'e' || Ext[1] == L'E') &&
                   (Ext[2] == L'f' || Ext[2] == L'F') &&
                   (Ext[3] == L'i' || Ext[3] == L'I'));
}

STATIC
INTN
SfbCompareDirEntries (
  IN CONST SFB_DIR_ENTRY  *A,
  IN CONST SFB_DIR_ENTRY  *B
  )
{
  UINTN  RankA = A->IsParent ? 0 : (A->IsDir ? 1 : 2);
  UINTN  RankB = B->IsParent ? 0 : (B->IsDir ? 1 : 2);

  if (RankA != RankB) {
    return (RankA < RankB) ? -1 : 1;
  }
  return StrCmp (A->Name, B->Name);
}

STATIC
VOID
SfbSortDirEntries (
  IN OUT SFB_DIR_ENTRY  *List,
  IN UINTN              Count
  )
{
  UINTN          Idx;
  UINTN          Probe;
  SFB_DIR_ENTRY  Pending;

  for (Idx = 1; Idx < Count; Idx++) {
    CopyMem (&Pending, &List[Idx], sizeof (Pending));
    for (Probe = Idx;
         Probe > 0 && SfbCompareDirEntries (&List[Probe - 1], &Pending) > 0;
         Probe--) {
      CopyMem (&List[Probe], &List[Probe - 1], sizeof (Pending));
    }
    CopyMem (&List[Probe], &Pending, sizeof (Pending));
  }
}

STATIC
EFI_STATUS
SfbReadDirectory (
  IN  EFI_FILE_PROTOCOL  *Dir,
  OUT SFB_DIR_ENTRY      *List,
  IN  UINTN              Max,
  OUT UINTN              *Count
  )
{
  EFI_STATUS     Status;
  EFI_FILE_INFO  *Info;
  UINTN          InfoSize;
  UINTN          BufSize;

  *Count = 0;
  if (Max == 0) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (&List[0], sizeof (List[0]));
  StrCpyS (List[0].Name, SFB_DIR_NAME_CHARS, L"..");
  List[0].IsDir    = TRUE;
  List[0].IsParent = TRUE;
  *Count = 1;

  InfoSize = sizeof (EFI_FILE_INFO) + SFB_DIR_NAME_CHARS * sizeof (CHAR16);
  Info = AllocateZeroPool (InfoSize);
  if (Info == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = Dir->SetPosition (Dir, 0);
  if (EFI_ERROR (Status)) {
    FreePool (Info);
    return Status;
  }

  {
    UINTN  ResizeRetries = 0;

    while (TRUE) {
      BufSize = InfoSize;
      Status = Dir->Read (Dir, &BufSize, Info);
      if (Status == EFI_BUFFER_TOO_SMALL) {
        EFI_FILE_INFO  *Bigger;
        if (BufSize <= InfoSize || BufSize > 65536 || ResizeRetries >= 4) {
          Status = EFI_DEVICE_ERROR;
          break;
        }
        Bigger = AllocateZeroPool (BufSize);
        if (Bigger == NULL) {
          Status = EFI_OUT_OF_RESOURCES;
          break;
        }
        FreePool (Info);
        Info     = Bigger;
        InfoSize = BufSize;
        ResizeRetries++;
        continue;
      }
      ResizeRetries = 0;
      if (EFI_ERROR (Status) || BufSize == 0) {
        if (BufSize == 0) {
          Status = EFI_SUCCESS;
        }
        break;
      }
      if (StrCmp (Info->FileName, L".") == 0 ||
          StrCmp (Info->FileName, L"..") == 0) {
        continue;
      }
      if (*Count >= Max) {
        Status = EFI_SUCCESS;
        break;
      }
      ZeroMem (&List[*Count], sizeof (List[*Count]));
      StrnCpyS (List[*Count].Name, SFB_DIR_NAME_CHARS, Info->FileName,
                SFB_DIR_NAME_CHARS - 1);
      List[*Count].IsDir = (BOOLEAN)((Info->Attribute & EFI_FILE_DIRECTORY) != 0);
      (*Count)++;
    }
  }

  FreePool (Info);
  if (!EFI_ERROR (Status) && *Count > 2) {
    SfbSortDirEntries (List, *Count);
  }
  return Status;
}

STATIC
EFI_STATUS
SfbOpenDirectory (
  IN  EFI_HANDLE          Volume,
  IN  CONST CHAR16        *Path,
  OUT EFI_FILE_PROTOCOL  **Root,
  OUT EFI_FILE_PROTOCOL  **Dir
  )
{
  EFI_STATUS  Status;

  *Root = NULL;
  *Dir  = NULL;
  Status = SfbOpenVolumeRoot (Volume, Root);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  if (SfbIsRootPath (Path)) {
    *Dir = *Root;
    return EFI_SUCCESS;
  }
  Status = (*Root)->Open (*Root, Dir, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (Status)) {
    (*Root)->Close (*Root);
    *Root = NULL;
    *Dir  = NULL;
  }
  return Status;
}

STATIC
VOID
SfbEfiFileAction (
  IN EFI_HANDLE    Volume,
  IN CONST CHAR16  *FullPath,
  IN CONST CHAR16  *Name
  )
{
  EFI_FILE_PROTOCOL  *Root = NULL;
  BOOLEAN            IsDriver = FALSE;
  UI_MENU_ITEM       Action[1];
  INTN               Chosen;
  EFI_STATUS         Status;

  if (!EFI_ERROR (SfbOpenVolumeRoot (Volume, &Root)) && Root != NULL) {
    IsDriver = SfbIsEfiDriverFile (Root, FullPath);
    Root->Close (Root);
  }

  Action[0].Tag   = IsDriver ? L"[DRV]" : L"[RUN]";
  Action[0].Label = IsDriver ? L"Load UEFI Driver" : L"Boot EFI Application";

  Chosen = UiRunChoiceMenu (
             IsDriver ? L"EFI DRIVER" : L"EFI APPLICATION",
             FullPath,
             Action,
             1,
             0,
             TRUE
             );
  if (Chosen != 0) {
    return;
  }

  if (IsDriver) {
    Status = SfbLoadDriverFile (Volume, FullPath);
    if (!EFI_ERROR (Status)) {
      SfbConnectAll ();
    }
    UiShowNotice (EFI_ERROR (Status) ? L"DRIVER LOAD FAILED" : L"DRIVER LOADED",
                  FullPath, Status, TRUE);
  } else {
    Status = SfbLaunchEfiFile (Volume, FullPath, Name);
    if (EFI_ERROR (Status)) {
      UiShowNotice (L"EFI LAUNCH FAILED", FullPath, Status, TRUE);
    }
  }
}

BOOLEAN
SfbBrowseVolume (
  IN EFI_HANDLE    Volume,
  IN CONST CHAR16  *VolumeLabel,
  IN CONST CHAR16  *BrowseRoot
  )
{
  CHAR16         Path[SFB_PATH_CHARS];
  SFB_DIR_ENTRY  *List;
  UI_MENU_ITEM   *Items;
  UINTN          Count = 0;
  UINTN          Cursor = 0;
  BOOLEAN        Reload = TRUE;

  List  = AllocateZeroPool (SFB_MAX_DIR_ENTRIES * sizeof (*List));
  Items = AllocateZeroPool (SFB_MAX_DIR_ENTRIES * sizeof (*Items));
  if (List == NULL || Items == NULL) {
    if (List != NULL) FreePool (List);
    if (Items != NULL) FreePool (Items);
    UiShowNotice (L"OUT OF MEMORY", NULL, EFI_OUT_OF_RESOURCES, TRUE);
    return FALSE;
  }

  StrCpyS (Path, SFB_PATH_CHARS, BrowseRoot);

  while (TRUE) {
    UINTN                Idx;
    INTN                 Chosen;
    CONST SFB_DIR_ENTRY  *Sel;
    CHAR16               FullPath[SFB_PATH_CHARS];

    if (Reload) {
      EFI_FILE_PROTOCOL  *Root = NULL;
      EFI_FILE_PROTOCOL  *Dir = NULL;
      EFI_STATUS         Status;

      Status = SfbOpenDirectory (Volume, Path, &Root, &Dir);
      if (!EFI_ERROR (Status)) {
        Status = SfbReadDirectory (Dir, List, SFB_MAX_DIR_ENTRIES, &Count);
        if (Dir != Root) {
          Dir->Close (Dir);
        }
        Root->Close (Root);
      }

      if (EFI_ERROR (Status)) {
        UiShowNotice (L"CANNOT READ DIRECTORY", Path, Status, TRUE);
        if (StrCmp (Path, BrowseRoot) == 0) {
          break;
        }
        SfbParentPath (Path);
        continue;
      }

      for (Idx = 0; Idx < Count; Idx++) {
        if (List[Idx].IsParent) {
          Items[Idx].Tag   = L"[<]";
          Items[Idx].Label = (StrCmp (Path, BrowseRoot) == 0)
                               ? L"..  (Back to Volumes)"
                               : L"..  (Parent Directory)";
        } else if (List[Idx].IsDir) {
          Items[Idx].Tag   = L"[D]";
          Items[Idx].Label = List[Idx].Name;
        } else if (SfbIsEfiFile (List[Idx].Name)) {
          Items[Idx].Tag   = L"[E]";
          Items[Idx].Label = List[Idx].Name;
        } else {
          Items[Idx].Tag   = L"   ";
          Items[Idx].Label = List[Idx].Name;
        }
      }

      Cursor = 0;
      Reload = FALSE;
    }

    Chosen = UiRunChoiceMenu (VolumeLabel, Path, Items, Count, Cursor, TRUE);
    if (Chosen < 0) {
      if (StrCmp (Path, BrowseRoot) == 0) {
        break;
      }
      SfbParentPath (Path);
      Reload = TRUE;
      continue;
    }
    if ((UINTN)Chosen >= Count) {
      break;
    }
    Cursor = (UINTN)Chosen;
    Sel = &List[Cursor];

    if (Sel->IsParent) {
      if (StrCmp (Path, BrowseRoot) == 0) {
        break;
      }
      SfbParentPath (Path);
      Reload = TRUE;
      continue;
    }
    if (Sel->IsDir) {
      SfbJoinPath (Path, SFB_PATH_CHARS, Sel->Name);
      Reload = TRUE;
      continue;
    }
    if (!SfbIsEfiFile (Sel->Name)) {
      UiShowNotice (L"NOT AN EFI IMAGE", Sel->Name, EFI_UNSUPPORTED, TRUE);
      continue;
    }

    StrCpyS (FullPath, SFB_PATH_CHARS, Path);
    SfbJoinPath (FullPath, SFB_PATH_CHARS, Sel->Name);
    SfbEfiFileAction (Volume, FullPath, Sel->Name);
    Reload = TRUE;
  }

  FreePool (Items);
  FreePool (List);
  return FALSE;
}
