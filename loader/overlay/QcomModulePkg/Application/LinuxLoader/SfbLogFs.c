/**
 * @file SfbLogFs.c
 * Qualcomm logfs viewer & dumper for the unified SM8975 EFI Loader.
 */

#include "SfbLogFs.h"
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
EFI_STATUS
ReadLogTail (
  IN  EFI_HANDLE  ImageHandle,
  OUT UINT8       **OutBuf,
  OUT UINTN       *OutSize,
  OUT CHAR16      *SourceName,
  IN  UINTN       SourceChars
  )
{
  EFI_STATUS                       Status;
  EFI_LOADED_IMAGE_PROTOCOL        *Li = NULL;
  EFI_HANDLE                       OwnDev = NULL;
  EFI_HANDLE                       *Handles = NULL;
  UINTN                            Count = 0;
  UINTN                            Idx;
  UINTN                            Cand;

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
      EFI_FILE_PROTOCOL  *File = NULL;
      EFI_FILE_INFO      *Info = NULL;
      UINTN              InfoSize = SIZE_OF_EFI_FILE_INFO + 256;
      UINT64             FileSize;
      UINTN              ReadSize;
      UINT8              *Buf;

      if (EFI_ERROR (Root->Open (Root, &File, (CHAR16 *)mLogCandidates[Cand],
                                 EFI_FILE_MODE_READ, 0)) || File == NULL) {
        continue;
      }

      Info = AllocateZeroPool (InfoSize);
      if (Info != NULL &&
          !EFI_ERROR (File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info))) {
        FileSize = Info->FileSize;
        if (FileSize > SFB_LOGFS_MAX_DUMP_BYTES) {
          (VOID)File->SetPosition (File, FileSize - SFB_LOGFS_MAX_DUMP_BYTES);
          ReadSize = SFB_LOGFS_MAX_DUMP_BYTES;
        } else {
          ReadSize = (UINTN)FileSize;
        }

        if (ReadSize > 0) {
          Buf = AllocatePool (ReadSize + 1);
          if (Buf != NULL) {
            if (!EFI_ERROR (File->Read (File, &ReadSize, Buf)) && ReadSize > 0) {
              Buf[ReadSize] = '\0';
              *OutBuf  = Buf;
              *OutSize = ReadSize;
              StrnCpyS (SourceName, SourceChars, mLogCandidates[Cand], SourceChars - 1);
              Status = EFI_SUCCESS;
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
      if (!EFI_ERROR (Status)) {
        break;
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
    UiShowNotice (L"LOGFS UNAVAILABLE",
                  L"No \\UefiLog_last.txt found on mounted volumes.",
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
