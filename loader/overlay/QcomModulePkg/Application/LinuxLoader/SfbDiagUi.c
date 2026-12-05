/**
 * @file SfbDiagUi.c
 * Interactive UEFI hardware diagnostics, ramoops crash-log viewer/dumper, and
 * storage hot-refresh menu for the unified SM8975 EFI Loader (FULL profile).
 */

#include "SfbDiagUi.h"
#include "SuperFbMenu.h"
#include "UiGop.h"

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/SfbHwDiag.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>

#define SFB_DIAG_MAX_LINES    512
#define SFB_DIAG_LINE_CHARS   128
#define SFB_HWDIAG_DUMP_PATH  L"\\HWDIAG.TXT"
#define SFB_RAMOOPS_TXT_PATH  L"\\RAMOOPS.TXT"
#define SFB_RAMOOPS_BIN_PATH  L"\\RAMOOPS.BIN"

STATIC
EFI_STATUS
WriteFileToOwnVolume (
  IN EFI_HANDLE    ImageHandle,
  IN CONST CHAR16  *Path,
  IN CONST VOID    *Data,
  IN UINTN         Size
  )
{
  EFI_STATUS                       Status;
  EFI_LOADED_IMAGE_PROTOCOL        *Li = NULL;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Sfs = NULL;
  EFI_FILE_PROTOCOL                *Root = NULL;
  EFI_FILE_PROTOCOL                *File = NULL;
  UINTN                            WriteSize;

  Status = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid,
                                (VOID **)&Li);
  if (EFI_ERROR (Status) || Li == NULL || Li->DeviceHandle == NULL) {
    return EFI_NOT_FOUND;
  }
  Status = gBS->HandleProtocol (Li->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid,
                                (VOID **)&Sfs);
  if (EFI_ERROR (Status) || Sfs == NULL) {
    return Status;
  }
  Status = Sfs->OpenVolume (Sfs, &Root);
  if (EFI_ERROR (Status) || Root == NULL) {
    return Status;
  }

  if (!EFI_ERROR (Root->Open (Root, &File, (CHAR16 *)Path,
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) &&
      File != NULL) {
    (VOID)File->Delete (File);
    File = NULL;
  }

  Status = Root->Open (Root, &File, (CHAR16 *)Path,
                       EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
                       0);
  if (!EFI_ERROR (Status) && File != NULL) {
    WriteSize = Size;
    Status = File->Write (File, &WriteSize, (VOID *)Data);
    if (!EFI_ERROR (Status)) {
      Status = File->Flush (File);
    }
    File->Close (File);
  }

  (VOID)Root->Flush (Root);
  Root->Close (Root);
  return Status;
}

STATIC
VOID
ShowAsciiBufferInViewer (
  IN CONST CHAR16  *Title,
  IN CONST CHAR16  *Subtitle,
  IN CONST UINT8   *Raw,
  IN UINTN         RawSize,
  IN BOOLEAN       KeepTailOnly
  )
{
  CHAR16        (*LineBufs)[SFB_DIAG_LINE_CHARS] = NULL;
  CONST CHAR16  **LinePtrs = NULL;
  UINTN         LineCount = 0;
  UINTN         Pos = 0;

  LineBufs = AllocateZeroPool (SFB_DIAG_MAX_LINES * sizeof (*LineBufs));
  LinePtrs = AllocateZeroPool (SFB_DIAG_MAX_LINES * sizeof (*LinePtrs));
  if (LineBufs == NULL || LinePtrs == NULL) {
    if (LineBufs != NULL) FreePool (LineBufs);
    if (LinePtrs != NULL) FreePool (LinePtrs);
    UiShowNotice (L"OUT OF MEMORY", NULL, EFI_OUT_OF_RESOURCES, TRUE);
    return;
  }

  while (Pos < RawSize) {
    CHAR16  Tmp[SFB_DIAG_LINE_CHARS];
    UINTN   Out = 0;

    while (Pos < RawSize && Raw[Pos] != '\n') {
      UINT8  C = Raw[Pos++];
      if (C == '\r' || C == 0) {
        continue;
      }
      if (C == '\t') {
        if (Out + 2 < SFB_DIAG_LINE_CHARS) {
          Tmp[Out++] = L' ';
          Tmp[Out++] = L' ';
        }
        continue;
      }
      if (C >= 0x20 && C <= 0x7E && Out + 1 < SFB_DIAG_LINE_CHARS) {
        Tmp[Out++] = (CHAR16)C;
      }
    }
    if (Pos < RawSize && Raw[Pos] == '\n') {
      Pos++;
    }
    Tmp[Out] = L'\0';
    if (Out == 0) {
      continue;
    }

    if (LineCount < SFB_DIAG_MAX_LINES) {
      StrCpyS (LineBufs[LineCount], SFB_DIAG_LINE_CHARS, Tmp);
      LinePtrs[LineCount] = LineBufs[LineCount];
      LineCount++;
    } else if (KeepTailOnly) {
      CopyMem (LineBufs[0], LineBufs[1],
               (SFB_DIAG_MAX_LINES - 1) * sizeof (*LineBufs));
      StrCpyS (LineBufs[SFB_DIAG_MAX_LINES - 1], SFB_DIAG_LINE_CHARS, Tmp);
    } else {
      break;
    }
  }

  if (LineCount == 0) {
    StrCpyS (LineBufs[0], SFB_DIAG_LINE_CHARS, L"(no printable ASCII text found)");
    LinePtrs[0] = LineBufs[0];
    LineCount   = 1;
  }

  UiShowTextViewer (Title, Subtitle, LinePtrs, LineCount);

  FreePool (LinePtrs);
  FreePool (LineBufs);
}

STATIC
VOID
RunHwDiagReport (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS  Status;
  EFI_STATUS  DumpStatus;
  CHAR8       *Report = NULL;
  UINTN       ReportSize = 0;
  CHAR16      Subtitle[128];

  SfbEnsurePartitionsEnumerated ();

  Status = SfbDiagBuildReport (&Report, &ReportSize);
  if (EFI_ERROR (Status) || Report == NULL || ReportSize == 0) {
    UiShowNotice (L"HW DIAG FAILED",
                  L"Failed to generate hardware diagnostic report.",
                  EFI_ERROR (Status) ? Status : EFI_DEVICE_ERROR, TRUE);
    return;
  }

  DumpStatus = WriteFileToOwnVolume (ImageHandle, SFB_HWDIAG_DUMP_PATH,
                                     Report, ReportSize);
  if (!EFI_ERROR (DumpStatus)) {
    UnicodeSPrint (Subtitle, sizeof (Subtitle),
                   L"Saved -> qmcs:%s (%u B)", SFB_HWDIAG_DUMP_PATH, (UINT32)ReportSize);
  } else {
    UnicodeSPrint (Subtitle, sizeof (Subtitle),
                   L"%u B (dump skipped: %r)", (UINT32)ReportSize, DumpStatus);
  }

  ShowAsciiBufferInViewer (L"SM8975 HARDWARE DIAGNOSTICS", Subtitle,
                           (CONST UINT8 *)Report, ReportSize, FALSE);
  FreePool (Report);
}

STATIC
VOID
RunRamoopsInspector (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS  Status;
  UINT8       *Buf = NULL;
  UINT8       *TextBuf = NULL;
  UINTN       Got = 0;
  UINTN       Idx;
  UINTN       TextLen = 0;
  UINTN       NonZeroCount = 0;
  EFI_STATUS  TxtStatus = EFI_NOT_STARTED;
  EFI_STATUS  BinStatus = EFI_NOT_STARTED;
  CHAR16      Subtitle[128];

  Buf = AllocatePool ((UINTN)SFB_RAMOOPS_SIZE_BYTES);
  if (Buf == NULL) {
    UiShowNotice (L"OUT OF MEMORY", NULL, EFI_OUT_OF_RESOURCES, TRUE);
    return;
  }

  Status = SfbDiagReadRamoops (0, (UINTN)SFB_RAMOOPS_SIZE_BYTES, Buf, &Got);
  if (EFI_ERROR (Status) || Got == 0) {
    FreePool (Buf);
    UiShowNotice (L"RAMOOPS UNAVAILABLE",
                  L"Physical region 0xD7D00000 (2 MiB) is not mapped in UEFI.",
                  EFI_ERROR (Status) ? Status : EFI_NOT_FOUND, TRUE);
    return;
  }

  /* Extract printable ASCII text stream from the 2 MiB ramoops ring buffer. */
  TextBuf = AllocatePool (Got);
  if (TextBuf != NULL) {
    for (Idx = 0; Idx < Got; Idx++) {
      UINT8  C = Buf[Idx];
      if (C != 0) {
        NonZeroCount++;
      }
      if ((C >= 0x20 && C <= 0x7E) || C == '\n' || C == '\r' || C == '\t') {
        TextBuf[TextLen++] = C;
      }
    }
  }

  BinStatus = WriteFileToOwnVolume (ImageHandle, SFB_RAMOOPS_BIN_PATH, Buf, Got);
  if (TextBuf != NULL && TextLen > 0) {
    /* Keep tail up to 256 KiB in \RAMOOPS.TXT to stay friendly to 30 MiB FAT12 qmcs */
    UINTN  SaveLen = (TextLen > (256 * 1024)) ? (256 * 1024) : TextLen;
    UINTN  SaveOff = TextLen - SaveLen;
    TxtStatus = WriteFileToOwnVolume (ImageHandle, SFB_RAMOOPS_TXT_PATH,
                                      TextBuf + SaveOff, SaveLen);
  }

  if (NonZeroCount == 0 || TextLen == 0) {
    UnicodeSPrint (Subtitle, sizeof (Subtitle),
                   L"0xD7D00000 is empty (cold boot). BIN=%r", BinStatus);
    UiShowNotice (L"RAMOOPS EMPTY", Subtitle, EFI_SUCCESS, TRUE);
  } else {
    UnicodeSPrint (Subtitle, sizeof (Subtitle),
                   L"0xD7D00000 (%u text B) TXT=%r BIN=%r",
                   (UINT32)TextLen, TxtStatus, BinStatus);
    ShowAsciiBufferInViewer (L"RAMOOPS CRASH LOG (0xD7D00000)", Subtitle,
                             TextBuf, TextLen, TRUE);
  }

  if (TextBuf != NULL) {
    FreePool (TextBuf);
  }
  FreePool (Buf);
}

VOID
SfbRunDiagMenu (
  IN EFI_HANDLE  ImageHandle
  )
{
  STATIC CONST UI_MENU_ITEM  Items[3] = {
    { L"[CPU]", L"Hardware & CPU/16K/GOP/MemMap Report" },
    { L"[LOG]", L"Ramoops Crash Log (0xD7D00000)" },
    { L"[REF]", L"Refresh UFS Partitions & Volumes" }
  };
  UINTN  Cursor = 0;

  while (TRUE) {
    INTN  Chosen = UiRunChoiceMenu (L"HARDWARE & DIAGNOSTICS",
                                    L"SM8975 bring-up tools (Linux / UniXNU / WoA)",
                                    Items, ARRAY_SIZE (Items), Cursor, TRUE);
    if (Chosen < 0) {
      return;
    }
    Cursor = (UINTN)Chosen;
    switch (Chosen) {
    case 0:
      RunHwDiagReport (ImageHandle);
      break;
    case 1:
      RunRamoopsInspector (ImageHandle);
      break;
    case 2:
      UiDrawStatusScreen (UiAccentCyan, L"REFRESHING STORAGE...",
                          L"Re-enumerating UFS GPT tables & volumes",
                          NULL, 0, L"PLEASE WAIT...");
      {
        EFI_STATUS  St = SfbRefreshAllStorage ();
        UiShowNotice (EFI_ERROR (St) ? L"REFRESH WARNING" : L"STORAGE REFRESHED",
                      L"UFS partition table and FAT/EXT4 volumes rescanned.",
                      St, TRUE);
      }
      break;
    default:
      break;
    }
  }
}
