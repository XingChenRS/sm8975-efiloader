/**
 * @file SfbAutoLoop.c
 * Host-driven EFI file push (`oem esp-write` / `oem esp-rm`), remote EFI boot
 * (`oem boot-efi`), and fail-safe auto-Superfastboot (`oem auto-sfb` +
 * `efi_esp:\.auto_sfb` marker with 2s physical-key cancel window).
 */

#include "SfbAutoLoop.h"
#include "SuperFbMenu.h"
#include "UiGop.h"

#include <FastbootLib/FastbootCmds.h>
#include <FastbootLib/FastbootMain.h>
#include <Guid/FileInfo.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/SimpleFileSystem.h>

#define SFB_AUTO_MARKER_PATH   L"\\.auto_sfb"
#define SFB_DEFAULT_BOOT_PATH  L"\\EFI\\UniXNU\\UniXNU.efi"
#define SFB_WRITE_CHUNK_BYTES  (1024U * 1024U)

STATIC BOOLEAN  mPendingBootValid = FALSE;
STATIC CHAR16   mPendingBootPath[SFB_PATH_CHARS];

STATIC
VOID
SfbWaitUsbTxComplete (
  VOID
  )
{
  USB_DEVICE_EVENT       Msg;
  USB_DEVICE_EVENT_DATA  Payload;
  UINTN                  PayloadSize;
  FastbootDeviceData     *FbData = GetFastbootDeviceData ();

  if (FbData == NULL || FbData->UsbDeviceProtocol == NULL) {
    return;
  }

  for (UINTN Guard = 0; Guard < 200000; Guard++) {
    FbData->UsbDeviceProtocol->HandleEvent (&Msg, &PayloadSize, &Payload);
    if (Msg == UsbDeviceEventTransferNotification) {
      if (USB_INDEX_TO_EP (Payload.TransferOutcome.EndpointIndex) == 1 &&
          USB_INDEX_TO_EPDIR (Payload.TransferOutcome.EndpointIndex) ==
              USB_ENDPOINT_DIRECTION_IN) {
        break;
      }
    }
  }
}

STATIC
CONST CHAR8 *
SfbSkipSpaces (
  IN CONST CHAR8  *Str
  )
{
  if (Str == NULL) {
    return "";
  }
  while (*Str == ' ' || *Str == '\t' || *Str == '\r' || *Str == '\n') {
    Str++;
  }
  return Str;
}

STATIC
BOOLEAN
SfbAsciiPathToUefi (
  IN  CONST CHAR8  *AsciiIn,
  OUT CHAR16       *WideOut,
  IN  UINTN        WideChars
  )
{
  CONST CHAR8  *P = SfbSkipSpaces (AsciiIn);
  UINTN        OutIdx = 0;

  if (WideOut == NULL || WideChars < 4 || *P == '\0') {
    return FALSE;
  }

  if (*P != '\\' && *P != '/') {
    WideOut[OutIdx++] = L'\\';
  }

  while (*P != '\0' && *P != '\r' && *P != '\n') {
    CHAR8  C = *P++;
    if (C == ' ' || C == '\t') {
      break;
    }
    if (C == '/') {
      C = '\\';
    }
    /* Reject parent-directory traversal */
    if (C == '.' && *P == '.') {
      return FALSE;
    }
    if (OutIdx + 1 >= WideChars) {
      return FALSE;
    }
    WideOut[OutIdx++] = (CHAR16)(UINT8)C;
  }

  while (OutIdx > 1 && WideOut[OutIdx - 1] == L'\\') {
    OutIdx--;
  }
  WideOut[OutIdx] = L'\0';
  return (BOOLEAN)(OutIdx >= 2);
}

STATIC
BOOLEAN
SfbWideNameEqI (
  IN CONST CHAR16  *A,
  IN CONST CHAR16  *B
  )
{
  if (A == NULL || B == NULL) {
    return FALSE;
  }
  while (*A != L'\0' && *B != L'\0') {
    CHAR16  CA = *A++;
    CHAR16  CB = *B++;
    if (CA >= L'A' && CA <= L'Z') {
      CA = (CHAR16)(CA - L'A' + L'a');
    }
    if (CB >= L'A' && CB <= L'Z') {
      CB = (CHAR16)(CB - L'A' + L'a');
    }
    if (CA != CB) {
      return FALSE;
    }
  }
  return (BOOLEAN)(*A == L'\0' && *B == L'\0');
}

EFI_STATUS
SfbLocateEspVolume (
  OUT EFI_HANDLE  *OutVolume
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles = NULL;
  UINTN       Count = 0;
  EFI_HANDLE  Fallback = NULL;

  if (OutVolume == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *OutVolume = NULL;

  SfbEnsurePartitionsEnumerated ();
  Status = SfbStartFatStack ();
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = SfbLocateVolumes (&Handles, &Count);
  if (EFI_ERROR (Status) || Handles == NULL || Count == 0) {
    return EFI_NOT_FOUND;
  }

  /* Pass 1: FAT volume labeled EFI_ESP or containing \EFI\UniXNU\UniXNU.efi */
  for (UINTN i = 0; i < Count; i++) {
    EFI_FILE_PROTOCOL  *Root = NULL;
    CHAR16             Label[64];

    if (!SfbIsFatVolume (Handles[i])) {
      continue;
    }
    if (EFI_ERROR (SfbOpenVolumeRoot (Handles[i], &Root)) || Root == NULL) {
      continue;
    }
    SfbGetVolumeLabel (Root, Label, ARRAY_SIZE (Label));
    if (SfbWideNameEqI (Label, L"EFI_ESP") ||
        SfbFileExists (Root, SFB_DEFAULT_BOOT_PATH)) {
      *OutVolume = Handles[i];
      Root->Close (Root);
      FreePool (Handles);
      return EFI_SUCCESS;
    }
    /* Skip qmcs (has \EFI\Boot\BootMenu.efi or label QMCS) when picking fallback */
    if (Fallback == NULL &&
        !SfbWideNameEqI (Label, L"QMCS") &&
        !SfbFileExists (Root, L"\\EFI\\Boot\\BootMenu.efi") &&
        SfbFileExists (Root, L"\\EFI")) {
      Fallback = Handles[i];
    }
    Root->Close (Root);
  }

  FreePool (Handles);
  if (Fallback != NULL) {
    *OutVolume = Fallback;
    return EFI_SUCCESS;
  }
  return EFI_NOT_FOUND;
}

STATIC
EFI_STATUS
SfbEnsureParentDirs (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR16       *FullPath
  )
{
  CHAR16  DirPath[SFB_PATH_CHARS];
  UINTN   Len = StrLen (FullPath);

  if (Len >= ARRAY_SIZE (DirPath)) {
    return EFI_INVALID_PARAMETER;
  }

  for (UINTN i = 1; i < Len; i++) {
    if (FullPath[i] == L'\\') {
      EFI_FILE_PROTOCOL  *Dir = NULL;
      EFI_STATUS         Status;

      CopyMem (DirPath, FullPath, i * sizeof (CHAR16));
      DirPath[i] = L'\0';
      Status = Root->Open (
                       Root,
                       &Dir,
                       DirPath,
                       EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                       EFI_FILE_DIRECTORY
                       );
      if (EFI_ERROR (Status)) {
        return Status;
      }
      Dir->Close (Dir);
    }
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SfbWriteEspFile (
  IN CONST CHAR16  *FullPath,
  IN CONST VOID    *Data,
  IN UINTN         Size
  )
{
  EFI_STATUS         Status;
  EFI_HANDLE         EspVol = NULL;
  EFI_FILE_PROTOCOL  *Root = NULL;
  EFI_FILE_PROTOCOL  *File = NULL;
  CONST UINT8        *Ptr = (CONST UINT8 *)Data;
  UINTN              Remaining = Size;

  Status = SfbLocateEspVolume (&EspVol);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = SfbOpenVolumeRoot (EspVol, &Root);
  if (EFI_ERROR (Status) || Root == NULL) {
    return EFI_ERROR (Status) ? Status : EFI_VOLUME_CORRUPTED;
  }

  Status = SfbEnsureParentDirs (Root, FullPath);
  if (EFI_ERROR (Status)) {
    Root->Close (Root);
    return Status;
  }

  /* Delete pre-existing file so shrinking overwrites leave zero stale bytes */
  if (!EFI_ERROR (Root->Open (Root, &File, (CHAR16 *)FullPath,
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) &&
      File != NULL) {
    (VOID)File->Delete (File);
    File = NULL;
  }

  Status = Root->Open (
                   Root,
                   &File,
                   (CHAR16 *)FullPath,
                   EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                   0
                   );
  if (EFI_ERROR (Status) || File == NULL) {
    Root->Close (Root);
    return EFI_ERROR (Status) ? Status : EFI_WRITE_PROTECTED;
  }

  while (Remaining > 0) {
    UINTN  Chunk = (Remaining > SFB_WRITE_CHUNK_BYTES)
                     ? SFB_WRITE_CHUNK_BYTES
                     : Remaining;
    UINTN  ToWrite = Chunk;

    Status = File->Write (File, &ToWrite, (VOID *)Ptr);
    if (EFI_ERROR (Status) || ToWrite != Chunk) {
      File->Close (File);
      Root->Close (Root);
      return EFI_ERROR (Status) ? Status : EFI_VOLUME_FULL;
    }
    Ptr += Chunk;
    Remaining -= Chunk;
  }

  (VOID)File->Flush (File);
  File->Close (File);
  (VOID)Root->Flush (Root);
  Root->Close (Root);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SfbDeleteEspFile (
  IN CONST CHAR16  *FullPath
  )
{
  EFI_STATUS         Status;
  EFI_HANDLE         EspVol = NULL;
  EFI_FILE_PROTOCOL  *Root = NULL;
  EFI_FILE_PROTOCOL  *File = NULL;

  Status = SfbLocateEspVolume (&EspVol);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = SfbOpenVolumeRoot (EspVol, &Root);
  if (EFI_ERROR (Status) || Root == NULL) {
    return EFI_ERROR (Status) ? Status : EFI_VOLUME_CORRUPTED;
  }

  Status = Root->Open (Root, &File, (CHAR16 *)FullPath,
                       EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
  if (EFI_ERROR (Status) || File == NULL) {
    Root->Close (Root);
    return Status;
  }

  Status = File->Delete (File);
  (VOID)Root->Flush (Root);
  Root->Close (Root);
  return Status;
}

/* ---- Superfastboot OEM Command Handlers --------------------------------- */

STATIC
VOID
CmdOemBootEfi (
  IN CONST CHAR8  *Arg,
  IN VOID         *Data,
  IN UINT32       Size
  )
{
  CHAR16             Target[SFB_PATH_CHARS];
  EFI_HANDLE         EspVol = NULL;
  EFI_FILE_PROTOCOL  *Root = NULL;
  CONST CHAR8        *Trimmed = SfbSkipSpaces (Arg);

  (VOID)Data;
  (VOID)Size;

  if (*Trimmed == '\0') {
    StrCpyS (Target, ARRAY_SIZE (Target), SFB_DEFAULT_BOOT_PATH);
  } else if (!SfbAsciiPathToUefi (Trimmed, Target, ARRAY_SIZE (Target))) {
    FastbootFail ("Invalid EFI path");
    return;
  }

  if (EFI_ERROR (SfbLocateEspVolume (&EspVol)) ||
      EFI_ERROR (SfbOpenVolumeRoot (EspVol, &Root)) ||
      Root == NULL) {
    FastbootFail ("efi_esp volume not found");
    return;
  }

  if (!SfbFileExists (Root, Target)) {
    Root->Close (Root);
    FastbootFail ("EFI file not found on efi_esp");
    return;
  }
  Root->Close (Root);

  StrCpyS (mPendingBootPath, ARRAY_SIZE (mPendingBootPath), Target);
  mPendingBootValid = TRUE;

  FastbootOkay ("");
  SfbWaitUsbTxComplete ();
  FastbootRequestExitToMenu ();
}

STATIC
VOID
CmdOemEspWrite (
  IN CONST CHAR8  *Arg,
  IN VOID         *Data,
  IN UINT32       Size
  )
{
  CHAR16      Target[SFB_PATH_CHARS];
  CHAR8       Msg[64];
  EFI_STATUS  Status;

  if (Data == NULL || Size == 0) {
    FastbootFail ("No staged data (run fastboot stage <file> first)");
    return;
  }

  if (!SfbAsciiPathToUefi (Arg, Target, ARRAY_SIZE (Target))) {
    FastbootFail ("Usage: fastboot oem esp-write <\\path\\on\\efi_esp>");
    return;
  }

  Status = SfbWriteEspFile (Target, Data, (UINTN)Size);
  if (EFI_ERROR (Status)) {
    AsciiSPrint (Msg, sizeof (Msg), "esp-write failed: %r", Status);
    FastbootFail (Msg);
    return;
  }

  AsciiSPrint (Msg, sizeof (Msg), "wrote %u bytes", Size);
  FastbootInfo (Msg);
  SfbWaitUsbTxComplete ();
  FastbootOkay ("");
}

STATIC
VOID
CmdOemEspRm (
  IN CONST CHAR8  *Arg,
  IN VOID         *Data,
  IN UINT32       Size
  )
{
  CHAR16      Target[SFB_PATH_CHARS];
  CHAR8       Msg[64];
  EFI_STATUS  Status;

  (VOID)Data;
  (VOID)Size;

  if (!SfbAsciiPathToUefi (Arg, Target, ARRAY_SIZE (Target))) {
    FastbootFail ("Usage: fastboot oem esp-rm <\\path\\on\\efi_esp>");
    return;
  }

  Status = SfbDeleteEspFile (Target);
  if (EFI_ERROR (Status)) {
    AsciiSPrint (Msg, sizeof (Msg), "esp-rm failed: %r", Status);
    FastbootFail (Msg);
    return;
  }
  FastbootOkay ("");
}

STATIC
VOID
CmdOemAutoSfb (
  IN CONST CHAR8  *Arg,
  IN VOID         *Data,
  IN UINT32       Size
  )
{
  CONST CHAR8  *Mode = SfbSkipSpaces (Arg);
  EFI_STATUS   Status;

  (VOID)Data;
  (VOID)Size;

  if (AsciiStrnCmp (Mode, "on", 2) == 0) {
    STATIC CONST CHAR8  Marker[] = "auto-sfb=1\n";
    Status = SfbWriteEspFile (SFB_AUTO_MARKER_PATH, Marker, sizeof (Marker) - 1);
    if (EFI_ERROR (Status)) {
      FastbootFail ("Failed to write efi_esp:\\.auto_sfb");
      return;
    }
    FastbootInfo ("auto-sfb: ON (boot will auto-enter Superfastboot after 2s)");
    SfbWaitUsbTxComplete ();
    FastbootOkay ("");
    return;
  }

  if (AsciiStrnCmp (Mode, "off", 3) == 0) {
    Status = SfbDeleteEspFile (SFB_AUTO_MARKER_PATH);
    if (EFI_ERROR (Status) && Status != EFI_NOT_FOUND) {
      FastbootFail ("Failed to remove efi_esp:\\.auto_sfb");
      return;
    }
    FastbootInfo ("auto-sfb: OFF");
    SfbWaitUsbTxComplete ();
    FastbootOkay ("");
    return;
  }

  /* status query */
  {
    EFI_HANDLE         EspVol = NULL;
    EFI_FILE_PROTOCOL  *Root = NULL;
    BOOLEAN            Active = FALSE;

    if (!EFI_ERROR (SfbLocateEspVolume (&EspVol)) &&
        !EFI_ERROR (SfbOpenVolumeRoot (EspVol, &Root)) &&
        Root != NULL) {
      Active = SfbFileExists (Root, SFB_AUTO_MARKER_PATH);
      Root->Close (Root);
    }
    FastbootInfo (Active ? "auto-sfb: ON" : "auto-sfb: OFF");
    SfbWaitUsbTxComplete ();
    FastbootOkay ("");
  }
}

VOID
SfbRegisterAutoLoopFastbootCmds (
  VOID
  )
{
  mPendingBootValid = FALSE;
  mPendingBootPath[0] = L'\0';
  FastbootRegister ("oem boot-efi", CmdOemBootEfi);
  FastbootRegister ("oem esp-write", CmdOemEspWrite);
  FastbootRegister ("oem esp-rm", CmdOemEspRm);
  FastbootRegister ("oem auto-sfb", CmdOemAutoSfb);
}

BOOLEAN
SfbConsumePendingBootPath (
  OUT CHAR16  *OutPath,
  IN  UINTN   OutChars
  )
{
  if (!mPendingBootValid || OutPath == NULL || OutChars == 0) {
    return FALSE;
  }
  StrCpyS (OutPath, OutChars, mPendingBootPath);
  mPendingBootValid = FALSE;
  mPendingBootPath[0] = L'\0';
  return TRUE;
}

BOOLEAN
SfbCheckAutoSuperfastboot (
  VOID
  )
{
  EFI_HANDLE         EspVol = NULL;
  EFI_FILE_PROTOCOL  *Root = NULL;
  BOOLEAN            HasMarker = FALSE;
  CONST CHAR16       *Lines[3];
  UI_KEY             Key;

  if (EFI_ERROR (SfbLocateEspVolume (&EspVol)) ||
      EFI_ERROR (SfbOpenVolumeRoot (EspVol, &Root)) ||
      Root == NULL) {
    return FALSE;
  }

  HasMarker = SfbFileExists (Root, SFB_AUTO_MARKER_PATH);
  Root->Close (Root);
  if (!HasMarker) {
    return FALSE;
  }

  UiDrainKeys ();
  Lines[0] = L"Marker found: efi_esp:\\.auto_sfb";
  Lines[1] = L"Entering Superfastboot automatically in 2 seconds...";
  Lines[2] = L"Press ANY KEY (Vol+ / Vol- / Power) to open BootMenu.";
  UiDrawStatusScreen (UiAccentAmber, L"AUTO-SUPERFASTBOOT",
                      L"UNATTENDED BRING-UP LOOP ACTIVE",
                      Lines, 3,
                      L"PRESS ANY KEY TO CANCEL   |   HOST: fastboot oem auto-sfb off");

  Key = UiWaitForKey (2000);
  if (Key == UiKeyTimeout) {
    return TRUE;
  }

  UiSettleAndDrainKeys (150);
  return FALSE;
}
