/**
 * @file SfbLogFs.c
 * Qualcomm logfs viewer & dumper for the unified SM8975 EFI Loader.
 */

#include "SfbLogFs.h"
#include "SuperFbMenu.h"
#include "UiGop.h"

#include <Guid/FileInfo.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>

#define SFB_LOGFS_MAX_DUMP_BYTES  (64 * 1024)
#define SFB_LOGFS_MAX_LINES       512
#define SFB_LOGFS_LINE_CHARS      128
#define SFB_LOGFS_DUMP_PATH       L"\\UEFILOG.DUMP"

STATIC CONST CHAR16 *CONST mLogCandidates[] = {
  L"\\UefiLog_last.txt",
  L"\\UefiLog0.txt",
  L"\\UefiLog1.txt"
};

STATIC
EFI_STATUS
WriteDumpToOwnVolume (
  IN EFI_HANDLE   ImageHandle,
  IN CONST UINT8  *Data,
  IN UINTN        Size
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

  if (!EFI_ERROR (Root->Open (Root, &File, SFB_LOGFS_DUMP_PATH,
                              EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0)) &&
      File != NULL) {
    (VOID)File->Delete (File);
    File = NULL;
  }

  Status = Root->Open (Root, &File, SFB_LOGFS_DUMP_PATH,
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
BOOLEAN
BufferHasPrintable (
  IN CONST UINT8  *Buf,
  IN UINTN        Len
  )
{
  UINTN  Idx;

  for (Idx = 0; Idx < Len; Idx++) {
    if (Buf[Idx] >= 0x20 && Buf[Idx] <= 0x7E) {
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
BOOLEAN
BufferHasNonZero (
  IN CONST UINT8  *Buf,
  IN UINTN        Len
  )
{
  UINTN  Idx;

  for (Idx = 0; Idx < Len; Idx++) {
    if (Buf[Idx] != 0) {
      return TRUE;
    }
  }
  return FALSE;
}

/* Qualcomm logfs preallocates 1-8 MiB files padded with trailing NUL bytes.
 * Binary-search the last non-NUL 4 KiB block so we read the real tail of text
 * instead of 64 KiB of trailing NULs. */
STATIC
UINT64
FindLogEffectiveEnd (
  IN EFI_FILE_PROTOCOL  *File,
  IN UINT64             FileSize
  )
{
  UINT8   Probe[4096];
  UINT64  Lo;
  UINT64  Hi;
  UINTN   ReadLen;

  if (FileSize <= SFB_LOGFS_MAX_DUMP_BYTES) {
    return FileSize;
  }

  /* Fast path: if the final 4 KiB already contains data, file is not NUL-padded */
  ReadLen = sizeof (Probe);
  if (!EFI_ERROR (File->SetPosition (File, FileSize - ReadLen)) &&
      !EFI_ERROR (File->Read (File, &ReadLen, Probe)) &&
      ReadLen > 0 &&
      BufferHasNonZero (Probe, ReadLen)) {
    return FileSize;
  }

  Lo = 0;
  Hi = FileSize;
  while (Hi > Lo + sizeof (Probe)) {
    UINT64  Mid = (Lo + ((Hi - Lo) / 2)) & ~((UINT64)sizeof (Probe) - 1);
    if (Mid <= Lo || Mid >= Hi) {
      break;
    }
    ReadLen = sizeof (Probe);
    if (EFI_ERROR (File->SetPosition (File, Mid)) ||
        EFI_ERROR (File->Read (File, &ReadLen, Probe))) {
      break;
    }
    if (ReadLen > 0 && BufferHasNonZero (Probe, ReadLen)) {
      Lo = Mid + ReadLen;
    } else {
      Hi = Mid;
    }
  }

  return (Hi > 0) ? Hi : FileSize;
}

STATIC
EFI_STATUS
ReadLogFileTail (
  IN  EFI_FILE_PROTOCOL  *Root,
  IN  CONST CHAR16       *FilePath,
  OUT UINT8              **OutBuf,
  OUT UINTN              *OutSize
  )
{
  EFI_STATUS         Status = EFI_NOT_FOUND;
  EFI_FILE_PROTOCOL  *File = NULL;
  EFI_FILE_INFO      *Info = NULL;
  UINTN              InfoSize = SIZE_OF_EFI_FILE_INFO + 256;
  UINT64             EffectiveEnd;
  UINTN              ReadSize;
  UINT8              *Buf;

  if (EFI_ERROR (Root->Open (Root, &File, (CHAR16 *)FilePath,
                             EFI_FILE_MODE_READ, 0)) || File == NULL) {
    return EFI_NOT_FOUND;
  }

  Info = AllocateZeroPool (InfoSize);
  if (Info != NULL &&
      !EFI_ERROR (File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info)) &&
      Info->FileSize > 0) {
    EffectiveEnd = FindLogEffectiveEnd (File, Info->FileSize);
    if (EffectiveEnd > SFB_LOGFS_MAX_DUMP_BYTES) {
      (VOID)File->SetPosition (File, EffectiveEnd - SFB_LOGFS_MAX_DUMP_BYTES);
      ReadSize = SFB_LOGFS_MAX_DUMP_BYTES;
    } else {
      (VOID)File->SetPosition (File, 0);
      ReadSize = (UINTN)EffectiveEnd;
    }

    if (ReadSize > 0) {
      Buf = AllocatePool (ReadSize + 1);
      if (Buf != NULL) {
        if (!EFI_ERROR (File->Read (File, &ReadSize, Buf)) && ReadSize > 0) {
          while (ReadSize > 0 && Buf[ReadSize - 1] == 0) {
            ReadSize--;
          }
          if (ReadSize > 0 && BufferHasPrintable (Buf, ReadSize)) {
            Buf[ReadSize] = '\0';
            *OutBuf  = Buf;
            *OutSize = ReadSize;
            Status   = EFI_SUCCESS;
          } else {
            FreePool (Buf);
          }
        } else {
          FreePool (Buf);
        }
      }
    }
  }

  if (Info != NULL) {
    FreePool (Info);
  }
  File->Close (File);
  return Status;
}

STATIC
BOOLEAN
IsLogTxtFileName (
  IN CONST CHAR16  *Name
  )
{
  UINTN  Len;

  if (Name == NULL) {
    return FALSE;
  }
  Len = StrLen (Name);
  if (Len < 8) {
    return FALSE;
  }
  /* Must end with .txt (case-insensitive) */
  if (Name[Len - 4] != L'.' ||
      (Name[Len - 3] != L't' && Name[Len - 3] != L'T') ||
      (Name[Len - 2] != L'x' && Name[Len - 2] != L'X') ||
      (Name[Len - 1] != L't' && Name[Len - 1] != L'T')) {
    return FALSE;
  }
  /* Match ULg*.txt (RedMagic/Qualcomm rolling logs) or UefiLog*.txt */
  if ((Name[0] == L'U' || Name[0] == L'u') &&
      (Name[1] == L'L' || Name[1] == L'l') &&
      (Name[2] == L'g' || Name[2] == L'G')) {
    return TRUE;
  }
  if (Len >= 11 &&
      (Name[0] == L'U' || Name[0] == L'u') &&
      (Name[1] == L'e' || Name[1] == L'E') &&
      (Name[2] == L'f' || Name[2] == L'F') &&
      (Name[3] == L'i' || Name[3] == L'I') &&
      (Name[4] == L'L' || Name[4] == L'l') &&
      (Name[5] == L'o' || Name[5] == L'O') &&
      (Name[6] == L'g' || Name[6] == L'G')) {
    return TRUE;
  }
  return FALSE;
}

STATIC
EFI_STATUS
FindLatestRollingLog (
  IN  EFI_FILE_PROTOCOL  *Root,
  OUT CHAR16             *OutPath,
  IN  UINTN              OutPathChars
  )
{
  EFI_STATUS     Status;
  EFI_FILE_INFO  *Info;
  UINTN          InfoSize = SIZE_OF_EFI_FILE_INFO + 256;
  UINTN          BufSize;
  UINTN          ResizeRetries = 0;
  CHAR16         BestName[64];

  BestName[0] = L'\0';
  OutPath[0]  = L'\0';

  Info = AllocateZeroPool (InfoSize);
  if (Info == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = Root->SetPosition (Root, 0);
  if (EFI_ERROR (Status)) {
    FreePool (Info);
    return Status;
  }

  while (TRUE) {
    BufSize = InfoSize;
    Status = Root->Read (Root, &BufSize, Info);
    if (Status == EFI_BUFFER_TOO_SMALL) {
      EFI_FILE_INFO  *Bigger;
      if (BufSize <= InfoSize || BufSize > 65536 || ResizeRetries >= 4) {
        break;
      }
      Bigger = AllocateZeroPool (BufSize);
      if (Bigger == NULL) {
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
      break;
    }
    if ((Info->Attribute & EFI_FILE_DIRECTORY) != 0 || Info->FileSize == 0) {
      continue;
    }
    if (IsLogTxtFileName (Info->FileName)) {
      if (BestName[0] == L'\0' || StrCmp (Info->FileName, BestName) > 0) {
        StrnCpyS (BestName, ARRAY_SIZE (BestName), Info->FileName,
                  ARRAY_SIZE (BestName) - 1);
      }
    }
  }

  FreePool (Info);
  if (BestName[0] == L'\0') {
    return EFI_NOT_FOUND;
  }

  UnicodeSPrint (OutPath, OutPathChars * sizeof (CHAR16), L"\\%s", BestName);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
ReadLogTail (
  IN  EFI_HANDLE  ImageHandle,
  OUT UINT8       **OutBuf,
  OUT UINTN       *OutSize,
  OUT CHAR16      *SourceName,
  IN  UINTN       SourceChars
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *Li = NULL;
  EFI_HANDLE                 OwnDev = NULL;
  EFI_HANDLE                 *Handles = NULL;
  UINTN                      Count = 0;
  UINTN                      Idx;
  UINTN                      Cand;
  CHAR16                     RollingPath[64];

  *OutBuf  = NULL;
  *OutSize = 0;
  SourceName[0] = L'\0';

  if (!EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid,
                                       (VOID **)&Li)) && Li != NULL) {
    OwnDev = Li->DeviceHandle;
  }

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid,
                                    NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || Handles == NULL) {
    return EFI_NOT_FOUND;
  }

  Status = EFI_NOT_FOUND;
  for (Idx = 0; Idx < Count; Idx++) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Sfs = NULL;
    EFI_FILE_PROTOCOL                *Root = NULL;

    if (Handles[Idx] == OwnDev) {
      continue;
    }
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Idx],
                                        &gEfiSimpleFileSystemProtocolGuid,
                                        (VOID **)&Sfs)) || Sfs == NULL) {
      continue;
    }
    if (EFI_ERROR (Sfs->OpenVolume (Sfs, &Root)) || Root == NULL) {
      continue;
    }

    for (Cand = 0; Cand < ARRAY_SIZE (mLogCandidates); Cand++) {
      if (!EFI_ERROR (ReadLogFileTail (Root, mLogCandidates[Cand], OutBuf, OutSize))) {
        StrnCpyS (SourceName, SourceChars, mLogCandidates[Cand], SourceChars - 1);
        Status = EFI_SUCCESS;
        break;
      }
    }

    if (EFI_ERROR (Status) &&
        !EFI_ERROR (FindLatestRollingLog (Root, RollingPath, ARRAY_SIZE (RollingPath)))) {
      if (!EFI_ERROR (ReadLogFileTail (Root, RollingPath, OutBuf, OutSize))) {
        StrnCpyS (SourceName, SourceChars, RollingPath, SourceChars - 1);
        Status = EFI_SUCCESS;
      }
    }

    Root->Close (Root);
    if (!EFI_ERROR (Status)) {
      break;
    }
  }

  FreePool (Handles);
  return Status;
}

VOID
SfbRunLogFsViewer (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS     Status;
  UINT8          *Raw = NULL;
  UINTN          RawSize = 0;
  CHAR16         SourceName[64];
  CHAR16         Subtitle[128];
  CHAR16         (*LineBufs)[SFB_LOGFS_LINE_CHARS] = NULL;
  CONST CHAR16   **LinePtrs = NULL;
  UINTN          LineCount = 0;
  UINTN          Pos = 0;
  EFI_STATUS     DumpStatus;

  Status = ReadLogTail (ImageHandle, &Raw, &RawSize, SourceName, ARRAY_SIZE (SourceName));
  if (EFI_ERROR (Status) || Raw == NULL || RawSize == 0) {
    /* Lazy bring-up in case logfs FAT volume was not yet connected by BDS */
    SfbEnsurePartitionsEnumerated ();
    (VOID)SfbStartFatStack ();
    Status = ReadLogTail (ImageHandle, &Raw, &RawSize, SourceName, ARRAY_SIZE (SourceName));
  }
  if (EFI_ERROR (Status) || Raw == NULL || RawSize == 0) {
    UiShowNotice (L"LOGFS UNAVAILABLE",
                  L"No UefiLog / ULg*.txt found on mounted volumes.",
                  EFI_ERROR (Status) ? Status : EFI_NOT_FOUND,
                  TRUE);
    return;
  }

  DumpStatus = WriteDumpToOwnVolume (ImageHandle, Raw, RawSize);
  if (!EFI_ERROR (DumpStatus)) {
    UnicodeSPrint (Subtitle, sizeof (Subtitle),
                   L"%s -> \\UEFILOG.DUMP (%u B)", SourceName, (UINT32)RawSize);
  } else {
    UnicodeSPrint (Subtitle, sizeof (Subtitle),
                   L"%s (%u B, dump skipped: %r)", SourceName, (UINT32)RawSize, DumpStatus);
  }

  LineBufs = AllocateZeroPool (SFB_LOGFS_MAX_LINES * sizeof (*LineBufs));
  LinePtrs = AllocateZeroPool (SFB_LOGFS_MAX_LINES * sizeof (*LinePtrs));
  if (LineBufs == NULL || LinePtrs == NULL) {
    if (LineBufs != NULL) FreePool (LineBufs);
    if (LinePtrs != NULL) FreePool (LinePtrs);
    FreePool (Raw);
    UiShowNotice (L"OUT OF MEMORY", NULL, EFI_OUT_OF_RESOURCES, TRUE);
    return;
  }

  /* Split ASCII text into printable lines (ring-buffer style keeping last N lines) */
  while (Pos < RawSize) {
    CHAR16  Tmp[SFB_LOGFS_LINE_CHARS];
    UINTN   Out = 0;

    while (Pos < RawSize && Raw[Pos] != '\n') {
      UINT8  C = Raw[Pos++];
      if (C == '\r') {
        continue;
      }
      if (C >= 0x20 && C <= 0x7E && Out + 1 < SFB_LOGFS_LINE_CHARS) {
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

    if (LineCount < SFB_LOGFS_MAX_LINES) {
      StrCpyS (LineBufs[LineCount], SFB_LOGFS_LINE_CHARS, Tmp);
      LinePtrs[LineCount] = LineBufs[LineCount];
      LineCount++;
    } else {
      /* Shift window to keep tail */
      CopyMem (LineBufs[0], LineBufs[1], (SFB_LOGFS_MAX_LINES - 1) * sizeof (*LineBufs));
      StrCpyS (LineBufs[SFB_LOGFS_MAX_LINES - 1], SFB_LOGFS_LINE_CHARS, Tmp);
    }
  }

  if (LineCount == 0) {
    StrCpyS (LineBufs[0], SFB_LOGFS_LINE_CHARS, L"(log file contains no printable ASCII lines)");
    LinePtrs[0] = LineBufs[0];
    LineCount   = 1;
  }

  UiShowTextViewer (L"UEFI LOGFS VIEWER", Subtitle, LinePtrs, LineCount);

  FreePool (LinePtrs);
  FreePool (LineBufs);
  FreePool (Raw);
}
