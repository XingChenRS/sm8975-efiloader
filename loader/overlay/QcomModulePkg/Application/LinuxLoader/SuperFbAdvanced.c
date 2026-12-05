/**
 * @file SuperFbAdvanced.c
 * USB Mass Storage export (single partition behind RAM fake-GPT or whole UFS
 * LUN) and flat FAT/EXT4 volume browser (own boot volume prioritized first),
 * rendered through UiGop.
 */

#include "SuperFbMenu.h"
#include "SuperFbSynthDisk.h"
#include "SuperFbUsbMsd.h"
#include "UiGop.h"

#include <Guid/Gpt.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PartitionTableUpdate.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/LoadedImage.h>
#include <Uefi/UefiGpt.h>

#define SFB_ADV_ROW_CHARS   80
#define SFB_ADV_MAX_LUNS    MAX_LUNS
#define SFB_ADV_VOLS_MAX    128

/* Microsoft Basic Data Partition GUID (EBD0A0A2-B9E5-4433-87C0-68B6B72699C7).
 * Presenting FAT partitions (such as efi_esp / qmcs / logfs) behind this GUID
 * in the temporary RAM fake-GPT makes Windows auto-assign a drive letter on
 * attach for drag-and-drop convenience without ever altering the real on-disk
 * GPT TypeGUID. */
STATIC CONST EFI_GUID mSfbBasicDataTypeGuid = {
  0xebd0a0a2, 0xb9e5, 0x4433,
  { 0x87, 0xc0, 0x68, 0xb6, 0xb7, 0x26, 0x99, 0xc7 }
};

typedef struct {
  EFI_PARTITION_ENTRY    *Entry;
  EFI_BLOCK_IO_PROTOCOL  *BlkIo;
  UINT64                  Bytes;
  UINT32                  Lun;
} SFB_ADV_PARTITION;

typedef struct {
  EFI_BLOCK_IO_PROTOCOL  *BlkIo;
  UINT64                  Bytes;
  UINT32                  Lun;
} SFB_ADV_LUN;

typedef struct {
  EFI_HANDLE  Handle;
  BOOLEAN     IsOwn;
  BOOLEAN     IsFat;
  INTN        Lun;
  CHAR16      Label[SFB_ADV_ROW_CHARS];
} SFB_ADV_VOL_ITEM;

STATIC
VOID
SfbAdvFormatSize (
  IN  UINT64  Bytes,
  OUT CHAR16  *Out,
  IN  UINTN   OutChars
  )
{
  if (Bytes >= 1024ULL * 1024ULL * 1024ULL) {
    UINT64  Tenths = (Bytes * 10ULL) / (1024ULL * 1024ULL * 1024ULL);
    UnicodeSPrint (Out, OutChars * sizeof (CHAR16), L"%Lu.%Lu GiB",
                   Tenths / 10ULL, Tenths % 10ULL);
  } else if (Bytes >= 1024ULL * 1024ULL) {
    UnicodeSPrint (Out, OutChars * sizeof (CHAR16), L"%Lu MiB",
                   Bytes / (1024ULL * 1024ULL));
  } else if (Bytes >= 1024ULL) {
    UnicodeSPrint (Out, OutChars * sizeof (CHAR16), L"%Lu KiB", Bytes / 1024ULL);
  } else {
    UnicodeSPrint (Out, OutChars * sizeof (CHAR16), L"%Lu B", Bytes);
  }
}

STATIC
INTN
SfbAdvChooseRows (
  IN CONST CHAR16   *Title,
  IN CONST CHAR16   *Subtitle,
  IN CONST CHAR16   *Tag,
  IN CHAR16         (*Rows)[SFB_ADV_ROW_CHARS],
  IN UINTN          Count,
  IN UINTN          InitialCursor
  )
{
  UI_MENU_ITEM  *Items;
  UINTN          Idx;
  INTN           Chosen;

  if (Count == 0) {
    return -1;
  }
  Items = AllocateZeroPool (Count * sizeof (*Items));
  if (Items == NULL) {
    return -1;
  }
  for (Idx = 0; Idx < Count; Idx++) {
    Items[Idx].Tag   = Tag;
    Items[Idx].Label = Rows[Idx];
  }
  Chosen = UiRunChoiceMenu (Title, Subtitle, Items, Count, InitialCursor, TRUE);
  FreePool (Items);
  return Chosen;
}

STATIC
BOOLEAN
SfbAdvChooseMountMode (
  IN  CONST CHAR16  *TargetName,
  OUT BOOLEAN       *ReadOnly
  )
{
  STATIC CONST UI_MENU_ITEM  Modes[2] = {
    { L"[RO]", L"Read-Only  (Safe, recommended)" },
    { L"[RW]", L"Read-Write (Host can modify data)" }
  };
  CHAR16  Sub[96];
  INTN    Chosen;

  UnicodeSPrint (Sub, sizeof (Sub), L"Target: %s", TargetName);
  Chosen = UiRunChoiceMenu (L"MOUNT MODE", Sub, Modes, 2, 0, TRUE);
  if (Chosen < 0) {
    return FALSE;
  }
  *ReadOnly = (BOOLEAN)(Chosen == 0);
  return TRUE;
}

/* ---- UFS LUN & partition discovery (SM8975 compatible) ------------------ */

STATIC
EFI_STATUS
SfbAdvLunBlkIoFromPartition (
  IN  EFI_HANDLE              PartHandle,
  OUT EFI_BLOCK_IO_PROTOCOL  **BlkIo
  )
{
  EFI_STATUS                Status;
  EFI_DEVICE_PATH_PROTOCOL  *Dp = NULL;
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  EFI_DEVICE_PATH_PROTOCOL  *Last = NULL;
  EFI_DEVICE_PATH_PROTOCOL  *Trunc;
  EFI_DEVICE_PATH_PROTOCOL  *Remaining;
  EFI_HANDLE                Parent = NULL;
  EFI_BLOCK_IO_PROTOCOL     *ParentBlkIo = NULL;
  UINTN                     Len;

  *BlkIo = NULL;
  Status = gBS->HandleProtocol (PartHandle, &gEfiDevicePathProtocolGuid,
                                (VOID **)&Dp);
  if (EFI_ERROR (Status) || Dp == NULL) {
    return EFI_NOT_FOUND;
  }
  Node = Dp;
  while (!IsDevicePathEnd (Node)) {
    Last = Node;
    Node = NextDevicePathNode (Node);
  }
  if (Last == NULL || Last == Dp) {
    return EFI_NOT_FOUND;
  }

  Len = (UINTN)((UINT8 *)Last - (UINT8 *)Dp);
  Trunc = AllocatePool (Len + sizeof (EFI_DEVICE_PATH_PROTOCOL));
  if (Trunc == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  CopyMem (Trunc, Dp, Len);
  SetDevicePathEndNode ((UINT8 *)Trunc + Len);

  Remaining = Trunc;
  Status = gBS->LocateDevicePath (&gEfiBlockIoProtocolGuid, &Remaining, &Parent);
  FreePool (Trunc);
  if (EFI_ERROR (Status) || Parent == NULL) {
    return EFI_NOT_FOUND;
  }

  Status = gBS->HandleProtocol (Parent, &gEfiBlockIoProtocolGuid,
                                (VOID **)&ParentBlkIo);
  if (EFI_ERROR (Status) || ParentBlkIo == NULL || ParentBlkIo->Media == NULL ||
      ParentBlkIo->Media->LogicalPartition) {
    return EFI_NOT_FOUND;
  }
  *BlkIo = ParentBlkIo;
  return EFI_SUCCESS;
}

STATIC
UINTN
SfbAdvCollectLuns (
  OUT SFB_ADV_LUN  *Luns
  )
{
  UINTN   Count = 0;
  UINT32  Lun;
  UINT32  MaxLuns;
  UINTN   j;

  SfbEnsurePartitionsEnumerated ();
  MaxLuns = GetMaxLuns ();
  if (MaxLuns > SFB_ADV_MAX_LUNS) {
    MaxLuns = SFB_ADV_MAX_LUNS;
  }

  for (Lun = 0; Lun < MaxLuns; Lun++) {
    EFI_BLOCK_IO_PROTOCOL  *BlkIo = NULL;

    if (Ptable[Lun].MaxHandles == 0) {
      continue;
    }
    for (j = 0; j < Ptable[Lun].MaxHandles; j++) {
      if (Ptable[Lun].HandleInfoList[j].Handle != NULL &&
          !EFI_ERROR (SfbAdvLunBlkIoFromPartition (
                        Ptable[Lun].HandleInfoList[j].Handle, &BlkIo))) {
        break;
      }
      BlkIo = NULL;
    }
    if (BlkIo == NULL || BlkIo->Media == NULL) {
      continue;
    }
    Luns[Count].BlkIo = BlkIo;
    Luns[Count].Lun   = Lun;
    Luns[Count].Bytes = (BlkIo->Media->LastBlock + 1) * (UINT64)BlkIo->Media->BlockSize;
    Count++;
  }
  return Count;
}

STATIC
UINTN
SfbAdvCollectPartitions (
  IN  UINT32              Lun,
  OUT SFB_ADV_PARTITION  **Out
  )
{
  SFB_ADV_PARTITION    *Parts;
  UINTN                 Count = 0;
  UINTN                 j;
  EFI_PARTITION_ENTRY  *Entry;
  EFI_STATUS            Status;

  *Out = NULL;
  if (Ptable[Lun].MaxHandles == 0) {
    return 0;
  }
  Parts = AllocateZeroPool (Ptable[Lun].MaxHandles * sizeof (*Parts));
  if (Parts == NULL) {
    return 0;
  }

  for (j = 0; j < Ptable[Lun].MaxHandles; j++) {
    Entry = NULL;
    Status = GetHandlePartitionEntry (Ptable[Lun].HandleInfoList[j].Handle, &Entry);
    if (EFI_ERROR (Status) || Entry == NULL) {
      continue;
    }
    if (Ptable[Lun].HandleInfoList[j].BlkIo == NULL ||
        Ptable[Lun].HandleInfoList[j].BlkIo->Media == NULL ||
        Entry->EndingLBA < Entry->StartingLBA) {
      continue;
    }
    Parts[Count].Entry = Entry;
    Parts[Count].BlkIo = Ptable[Lun].HandleInfoList[j].BlkIo;
    Parts[Count].Lun   = Lun;
    Parts[Count].Bytes =
      (Entry->EndingLBA - Entry->StartingLBA + 1) *
      (UINT64)Ptable[Lun].HandleInfoList[j].BlkIo->Media->BlockSize;
    Count++;
  }

  if (Count == 0) {
    FreePool (Parts);
    return 0;
  }
  *Out = Parts;
  return Count;
}

/* ---- USB Mass Storage export flows -------------------------------------- */

STATIC
BOOLEAN
SfbAdvIsLikelyFatPartition (
  IN CONST SFB_ADV_PARTITION  *Part
  )
{
  UINT8       *Sec;
  UINTN       SecSz;
  EFI_STATUS  Status;
  BOOLEAN     IsFat = FALSE;

  if (Part == NULL || Part->BlkIo == NULL || Part->BlkIo->Media == NULL) {
    return FALSE;
  }
  /* Always present well-known FAT / ESP partitions as Basic Data to host OS */
  if (StrCmp (Part->Entry->PartitionName, L"efi_esp") == 0 ||
      StrCmp (Part->Entry->PartitionName, L"qmcs") == 0 ||
      StrCmp (Part->Entry->PartitionName, L"logfs") == 0) {
    return TRUE;
  }
  SecSz = Part->BlkIo->Media->BlockSize;
  if (SecSz < 512) {
    return FALSE;
  }
  Sec = AllocateAlignedPages (EFI_SIZE_TO_PAGES (SecSz),
                              Part->BlkIo->Media->IoAlign > 1
                                ? Part->BlkIo->Media->IoAlign : 8);
  if (Sec == NULL) {
    return FALSE;
  }
  Status = Part->BlkIo->ReadBlocks (Part->BlkIo, Part->BlkIo->Media->MediaId,
                                    0, SecSz, Sec);
  if (!EFI_ERROR (Status) && Sec[510] == 0x55 && Sec[511] == 0xAA) {
    UINT16  Fat16 = (UINT16)(Sec[22] | ((UINT16)Sec[23] << 8));
    UINT32  Fat32 = (UINT32)Sec[36] | ((UINT32)Sec[37] << 8) |
                    ((UINT32)Sec[38] << 16) | ((UINT32)Sec[39] << 24);
    if (Fat16 != 0 || Fat32 != 0) {
      IsFat = TRUE;
    }
  }
  FreeAlignedPages (Sec, EFI_SIZE_TO_PAGES (SecSz));
  return IsFat;
}

STATIC
VOID
SfbAdvExportPartitionWithMode (
  IN CONST SFB_ADV_PARTITION  *Part,
  IN BOOLEAN                   ReadOnly
  )
{
  SFB_SYNTH_DISK     *Disk = NULL;
  CONST EFI_GUID     *ExportGuid;
  CHAR16              Target[48];
  CHAR16              Detail[96];
  UINT64              Bytes;
  EFI_STATUS          Status;

  StrnCpyS (Target, ARRAY_SIZE (Target), Part->Entry->PartitionName,
            ARRAY_SIZE (Target) - 1);

  ExportGuid = SfbAdvIsLikelyFatPartition (Part)
                 ? &mSfbBasicDataTypeGuid
                 : &Part->Entry->PartitionTypeGUID;

  Bytes = (Part->BlkIo->Media->LastBlock + 1) * (UINT64)Part->BlkIo->Media->BlockSize;
  Status = SfbSynthDiskCreate (
             Part->BlkIo,
             0,
             Part->BlkIo->Media->LastBlock + 1,
             ExportGuid,
             Part->Entry->PartitionName,
             ReadOnly,
             &Disk
             );
  if (EFI_ERROR (Status)) {
    UiShowNotice (L"WRAP PARTITION FAILED", Target, Status, TRUE);
    return;
  }

  UnicodeSPrint (Detail, sizeof (Detail), L"Partition: %s (%a)", Target,
                 ReadOnly ? "read-only" : "read-write");
  Status = SfbUsbMsdExportBlkIo (&Disk->BlockIo, L"USB MASS STORAGE", Detail, Bytes);
  SfbSynthDiskDestroy (Disk);

  if (!ReadOnly) {
    UiDrawStatusScreen (UiAccentCyan, L"SYNCING STORAGE...",
                        L"Refreshing partition & volume caches after RW export",
                        NULL, 0, L"PLEASE WAIT...");
    (VOID)SfbRefreshAllStorage ();
  }

  if (EFI_ERROR (Status) && Status != EFI_ABORTED && Status != EFI_MEDIA_CHANGED) {
    UiShowNotice (L"USB MSC FAILED", Detail, Status, TRUE);
  }
}

STATIC
VOID
SfbAdvExportPartition (
  IN CONST SFB_ADV_PARTITION  *Part
  )
{
  BOOLEAN  ReadOnly = TRUE;
  CHAR16   Target[48];

  StrnCpyS (Target, ARRAY_SIZE (Target), Part->Entry->PartitionName,
            ARRAY_SIZE (Target) - 1);
  if (!SfbAdvChooseMountMode (Target, &ReadOnly)) {
    return;
  }
  SfbAdvExportPartitionWithMode (Part, ReadOnly);
}

STATIC
BOOLEAN
SfbAdvFindPartitionByName (
  IN  CONST CHAR16       *Name,
  OUT SFB_ADV_PARTITION  *OutPart
  )
{
  UINT32  Lun;
  UINT32  MaxLuns;

  SfbEnsurePartitionsEnumerated ();
  MaxLuns = GetMaxLuns ();
  if (MaxLuns > SFB_ADV_MAX_LUNS) {
    MaxLuns = SFB_ADV_MAX_LUNS;
  }

  for (Lun = 0; Lun < MaxLuns; Lun++) {
    SFB_ADV_PARTITION  *Parts = NULL;
    UINTN               Count = SfbAdvCollectPartitions (Lun, &Parts);
    UINTN               Idx;
    for (Idx = 0; Idx < Count; Idx++) {
      if (StrCmp (Parts[Idx].Entry->PartitionName, Name) == 0) {
        CopyMem (OutPart, &Parts[Idx], sizeof (*OutPart));
        FreePool (Parts);
        return TRUE;
      }
    }
    if (Parts != NULL) {
      FreePool (Parts);
    }
  }
  return FALSE;
}

STATIC
VOID
SfbAdvExportLun (
  IN CONST SFB_ADV_LUN  *Lun
  )
{
  BOOLEAN         ReadOnly = TRUE;
  SFB_SYNTH_DISK  *Disk = NULL;
  CHAR16          Target[48];
  CHAR16          Detail[96];
  EFI_STATUS      Status;

  UnicodeSPrint (Target, sizeof (Target), L"LUN %u", Lun->Lun);
  if (!SfbAdvChooseMountMode (Target, &ReadOnly)) {
    return;
  }

  Status = SfbPassDiskCreate (Lun->BlkIo, ReadOnly, &Disk);
  if (EFI_ERROR (Status)) {
    UiShowNotice (L"WRAP LUN FAILED", Target, Status, TRUE);
    return;
  }

  UnicodeSPrint (Detail, sizeof (Detail), L"Whole LUN %u (%a)", Lun->Lun,
                 ReadOnly ? "read-only" : "read-write");
  Status = SfbUsbMsdExportBlkIo (&Disk->BlockIo, L"USB MASS STORAGE", Detail, Lun->Bytes);
  SfbSynthDiskDestroy (Disk);

  if (!ReadOnly) {
    UiDrawStatusScreen (UiAccentCyan, L"SYNCING STORAGE...",
                        L"Re-reading UFS GPT & volumes after RW LUN export",
                        NULL, 0, L"PLEASE WAIT...");
    (VOID)SfbRefreshAllStorage ();
  }

  if (EFI_ERROR (Status) && Status != EFI_ABORTED && Status != EFI_MEDIA_CHANGED) {
    UiShowNotice (L"USB MSC FAILED", Detail, Status, TRUE);
  }
}

STATIC
VOID
SfbAdvExportPartitionFlow (
  VOID
  )
{
  SFB_ADV_LUN        Luns[SFB_ADV_MAX_LUNS];
  CHAR16             (*Rows)[SFB_ADV_ROW_CHARS];
  UINTN              LunCount;
  UINTN              Idx;
  UINTN              LunCursor = 0;
  INTN               Chosen;
  UINT32             Lun;
  SFB_ADV_PARTITION  *Parts;
  UINTN              PartCount;

  while (TRUE) {
    UINTN  PartCursor = 0;

    LunCount = SfbAdvCollectLuns (Luns);
    if (LunCount == 0) {
      UiShowNotice (L"NO UFS LUNS FOUND", NULL, EFI_NOT_FOUND, TRUE);
      return;
    }

    Rows = AllocateZeroPool (LunCount * sizeof (*Rows));
    if (Rows == NULL) {
      return;
    }
    for (Idx = 0; Idx < LunCount; Idx++) {
      CHAR16  SizeStr[24];
      SfbAdvFormatSize (Luns[Idx].Bytes, SizeStr, ARRAY_SIZE (SizeStr));
      UnicodeSPrint (Rows[Idx], sizeof (Rows[Idx]), L"LUN %u   (%s)",
                     Luns[Idx].Lun, SizeStr);
    }

    if (LunCursor >= LunCount) {
      LunCursor = 0;
    }
    Chosen = SfbAdvChooseRows (L"EXPORT PARTITION", L"Select UFS LUN",
                               L"[LUN]", Rows, LunCount, LunCursor);
    FreePool (Rows);
    if (Chosen < 0) {
      return;
    }
    LunCursor = (UINTN)Chosen;

    Lun = Luns[Chosen].Lun;
    while (TRUE) {
      CHAR16  Title[48];

      PartCount = SfbAdvCollectPartitions (Lun, &Parts);
      if (PartCount == 0 || Parts == NULL) {
        UiShowNotice (L"NO PARTITIONS ON LUN", NULL, EFI_NOT_FOUND, TRUE);
        break;
      }

      Rows = AllocateZeroPool (PartCount * sizeof (*Rows));
      if (Rows == NULL) {
        FreePool (Parts);
        return;
      }
      for (Idx = 0; Idx < PartCount; Idx++) {
        CHAR16  SizeStr[24];
        SfbAdvFormatSize (Parts[Idx].Bytes, SizeStr, ARRAY_SIZE (SizeStr));
        UnicodeSPrint (Rows[Idx], sizeof (Rows[Idx]), L"%s   (%s)",
                       Parts[Idx].Entry->PartitionName, SizeStr);
      }

      if (PartCursor >= PartCount) {
        PartCursor = 0;
      }
      UnicodeSPrint (Title, sizeof (Title), L"LUN %u PARTITIONS", Lun);
      Chosen = SfbAdvChooseRows (Title, L"Select partition to export over USB",
                                 L"[PTN]", Rows, PartCount, PartCursor);
      FreePool (Rows);
      if (Chosen < 0) {
        FreePool (Parts);
        break;
      }
      PartCursor = (UINTN)Chosen;

      SfbAdvExportPartition (&Parts[Chosen]);
      FreePool (Parts);
    }
  }
}

STATIC
VOID
SfbAdvExportLunFlow (
  VOID
  )
{
  SFB_ADV_LUN  Luns[SFB_ADV_MAX_LUNS];
  CHAR16       (*Rows)[SFB_ADV_ROW_CHARS];
  UINTN        LunCount;
  UINTN        Idx;
  UINTN        Cursor = 0;
  INTN         Chosen;

  while (TRUE) {
    LunCount = SfbAdvCollectLuns (Luns);
    if (LunCount == 0) {
      UiShowNotice (L"NO UFS LUNS FOUND", NULL, EFI_NOT_FOUND, TRUE);
      return;
    }
    Rows = AllocateZeroPool (LunCount * sizeof (*Rows));
    if (Rows == NULL) {
      return;
    }
    for (Idx = 0; Idx < LunCount; Idx++) {
      CHAR16  SizeStr[24];
      SfbAdvFormatSize (Luns[Idx].Bytes, SizeStr, ARRAY_SIZE (SizeStr));
      UnicodeSPrint (Rows[Idx], sizeof (Rows[Idx]), L"LUN %u   (%s)",
                     Luns[Idx].Lun, SizeStr);
    }

    if (Cursor >= LunCount) {
      Cursor = 0;
    }
    Chosen = SfbAdvChooseRows (L"EXPORT WHOLE LUN", L"Select LUN to export 1:1 over USB",
                               L"[LUN]", Rows, LunCount, Cursor);
    FreePool (Rows);
    if (Chosen < 0) {
      return;
    }
    Cursor = (UINTN)Chosen;
    SfbAdvExportLun (&Luns[Chosen]);
  }
}

VOID
SfbRunMassStorageMenu (
  VOID
  )
{
  STATIC CONST CHAR16 *CONST QuickNames[3] = { L"efi_esp", L"qmcs", L"alt_os" };
  STATIC CONST CHAR16 *CONST QuickTags[3]  = { L"[ESP]", L"[QMC]", L"[OS ]" };
  UI_MENU_ITEM               Items[6];
  CHAR16                     QuickLabels[3][SFB_ADV_ROW_CHARS];
  SFB_ADV_PARTITION          QuickParts[3];
  UINTN                      QuickMap[6];
  UINTN                      Count;
  UINTN                      Idx;
  UINTN                      Cursor = 0;
  INTN                       Chosen;

  while (TRUE) {
    Count = 0;
    for (Idx = 0; Idx < ARRAY_SIZE (QuickNames); Idx++) {
      if (SfbAdvFindPartitionByName (QuickNames[Idx], &QuickParts[Idx])) {
        CHAR16  SizeStr[24];
        SfbAdvFormatSize (QuickParts[Idx].Bytes, SizeStr, ARRAY_SIZE (SizeStr));
        UnicodeSPrint (QuickLabels[Idx], sizeof (QuickLabels[Idx]),
                       L"Quick RW: %s  (%s)", QuickNames[Idx], SizeStr);
        Items[Count].Tag   = QuickTags[Idx];
        Items[Count].Label = QuickLabels[Idx];
        QuickMap[Count]    = Idx;
        Count++;
      }
    }

    Items[Count].Tag   = L"[PTN]";
    Items[Count].Label = L"Export Any Partition (RO / RW)";
    QuickMap[Count]    = 100;
    Count++;

    Items[Count].Tag   = L"[LUN]";
    Items[Count].Label = L"Export Whole UFS LUN (RO / RW)";
    QuickMap[Count]    = 101;
    Count++;

    if (Cursor >= Count) {
      Cursor = 0;
    }
    Chosen = UiRunChoiceMenu (L"USB MASS STORAGE",
                              L"FAT/ESP exports auto-mount as drive letter on Windows",
                              Items, Count, Cursor, TRUE);
    if (Chosen < 0 || (UINTN)Chosen >= Count) {
      return;
    }
    Cursor = (UINTN)Chosen;

    if (QuickMap[Cursor] < ARRAY_SIZE (QuickNames)) {
      SfbAdvExportPartitionWithMode (&QuickParts[QuickMap[Cursor]], FALSE);
    } else if (QuickMap[Cursor] == 100) {
      SfbAdvExportPartitionFlow ();
    } else {
      SfbAdvExportLunFlow ();
    }
  }
}

/* ---- Grouped FAT / EXT4 Volume Browser ---------------------------------- */

STATIC
EFI_HANDLE
SfbAdvParentDiskHandle (
  IN EFI_HANDLE  Volume
  )
{
  EFI_STATUS                Status;
  EFI_DEVICE_PATH_PROTOCOL  *Dp = NULL;
  EFI_DEVICE_PATH_PROTOCOL  *Node;
  EFI_DEVICE_PATH_PROTOCOL  *Last = NULL;
  EFI_DEVICE_PATH_PROTOCOL  *Trunc;
  EFI_DEVICE_PATH_PROTOCOL  *Remaining;
  EFI_HANDLE                Parent = NULL;
  EFI_BLOCK_IO_PROTOCOL     *BlkIo = NULL;
  UINTN                     Len;

  Status = gBS->HandleProtocol (Volume, &gEfiDevicePathProtocolGuid, (VOID **)&Dp);
  if (EFI_ERROR (Status) || Dp == NULL) {
    return NULL;
  }
  Node = Dp;
  while (!IsDevicePathEnd (Node)) {
    Last = Node;
    Node = NextDevicePathNode (Node);
  }
  if (Last == NULL || Last == Dp) {
    return NULL;
  }

  Len = (UINTN)((UINT8 *)Last - (UINT8 *)Dp);
  Trunc = AllocatePool (Len + sizeof (EFI_DEVICE_PATH_PROTOCOL));
  if (Trunc == NULL) {
    return NULL;
  }
  CopyMem (Trunc, Dp, Len);
  SetDevicePathEndNode ((UINT8 *)Trunc + Len);

  Remaining = Trunc;
  Status = gBS->LocateDevicePath (&gEfiBlockIoProtocolGuid, &Remaining, &Parent);
  FreePool (Trunc);
  if (EFI_ERROR (Status) || Parent == NULL) {
    return NULL;
  }
  if (EFI_ERROR (gBS->HandleProtocol (Parent, &gEfiBlockIoProtocolGuid,
                                      (VOID **)&BlkIo)) ||
      BlkIo == NULL || BlkIo->Media == NULL || BlkIo->Media->LogicalPartition) {
    return NULL;
  }
  return Parent;
}

STATIC
INTN
SfbAdvLunOfDisk (
  IN EFI_HANDLE  Disk
  )
{
  UINT32  Lun;
  UINT32  MaxLuns = GetMaxLuns ();
  UINTN   j;

  for (Lun = 0; Lun < MaxLuns && Lun < MAX_LUNS; Lun++) {
    for (j = 0; j < Ptable[Lun].MaxHandles; j++) {
      if (Ptable[Lun].HandleInfoList[j].Handle == NULL) {
        continue;
      }
      if (SfbAdvParentDiskHandle (Ptable[Lun].HandleInfoList[j].Handle) == Disk) {
        return (INTN)Lun;
      }
    }
  }
  return -1;
}

STATIC
VOID
SfbAdvVolumeBaseName (
  IN  EFI_HANDLE  Volume,
  OUT CHAR16      *Out,
  IN  UINTN       OutChars
  )
{
  EFI_PARTITION_ENTRY  *PartEntry = NULL;
  EFI_FILE_PROTOCOL    *Root = NULL;
  CHAR16               FsLabel[SFB_DESC_CHARS];

  Out[0]     = L'\0';
  FsLabel[0] = L'\0';

  if (!EFI_ERROR (GetHandlePartitionEntry (Volume, &PartEntry)) &&
      PartEntry != NULL && PartEntry->PartitionName[0] != L'\0') {
    StrnCpyS (Out, OutChars, PartEntry->PartitionName, OutChars - 1);
    return;
  }

  if (!EFI_ERROR (SfbOpenVolumeRoot (Volume, &Root)) && Root != NULL) {
    SfbGetVolumeLabel (Root, FsLabel, ARRAY_SIZE (FsLabel));
    Root->Close (Root);
  }
  if (FsLabel[0] != L'\0') {
    StrnCpyS (Out, OutChars, FsLabel, OutChars - 1);
  } else {
    StrnCpyS (Out, OutChars, L"Volume", OutChars - 1);
  }
}

STATIC
INTN
SfbAdvCompareVolItems (
  IN CONST SFB_ADV_VOL_ITEM  *A,
  IN CONST SFB_ADV_VOL_ITEM  *B
  )
{
  UINTN  RankA = A->IsOwn ? 0 : (A->IsFat ? 1 : 2);
  UINTN  RankB = B->IsOwn ? 0 : (B->IsFat ? 1 : 2);

  if (RankA != RankB) {
    return (RankA < RankB) ? -1 : 1;
  }
  if (A->Lun != B->Lun) {
    if (A->Lun < 0) return 1;
    if (B->Lun < 0) return -1;
    return (A->Lun < B->Lun) ? -1 : 1;
  }
  return StrCmp (A->Label, B->Label);
}

STATIC
VOID
SfbAdvSortVolItems (
  IN OUT SFB_ADV_VOL_ITEM  *List,
  IN UINTN                 Count
  )
{
  UINTN             Idx;
  UINTN             Probe;
  SFB_ADV_VOL_ITEM  Pending;

  for (Idx = 1; Idx < Count; Idx++) {
    CopyMem (&Pending, &List[Idx], sizeof (Pending));
    for (Probe = Idx;
         Probe > 0 && SfbAdvCompareVolItems (&List[Probe - 1], &Pending) > 0;
         Probe--) {
      CopyMem (&List[Probe], &List[Probe - 1], sizeof (Pending));
    }
    CopyMem (&List[Probe], &Pending, sizeof (Pending));
  }
}

VOID
SfbRunVolumesMenu (
  VOID
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *Li = NULL;
  EFI_HANDLE                 OwnDev = NULL;
  EFI_HANDLE                 *AllFs = NULL;
  UINTN                      AllCount = 0;
  SFB_ADV_VOL_ITEM           *Vols = NULL;
  UI_MENU_ITEM               *MenuItems = NULL;
  UINTN                      VolCount;
  UINTN                      Idx;
  UINTN                      Cursor = 0;
  INTN                       ChosenVol;

  if (!EFI_ERROR (gBS->HandleProtocol (gImageHandle, &gEfiLoadedImageProtocolGuid,
                                       (VOID **)&Li)) && Li != NULL) {
    OwnDev = Li->DeviceHandle;
  }

  /* Lazy bring-up of partitions + DiskIo + Ext4Dxe */
  SfbEnsurePartitionsEnumerated ();
  (VOID)SfbStartFatStack ();

  Vols      = AllocateZeroPool (SFB_ADV_VOLS_MAX * sizeof (*Vols));
  MenuItems = AllocateZeroPool ((SFB_ADV_VOLS_MAX + 1) * sizeof (*MenuItems));
  if (Vols == NULL || MenuItems == NULL) {
    if (Vols != NULL) FreePool (Vols);
    if (MenuItems != NULL) FreePool (MenuItems);
    UiShowNotice (L"OUT OF MEMORY", NULL, EFI_OUT_OF_RESOURCES, TRUE);
    return;
  }

  while (TRUE) {
    VolCount = 0;
    AllFs    = NULL;
    AllCount = 0;

    Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid,
                                      NULL, &AllCount, &AllFs);
    if (EFI_ERROR (Status) || AllFs == NULL || AllCount == 0) {
      UiShowNotice (L"NO VOLUMES FOUND", NULL,
                    EFI_ERROR (Status) ? Status : EFI_NOT_FOUND, TRUE);
      break;
    }

    for (Idx = 0; Idx < AllCount && VolCount < SFB_ADV_VOLS_MAX; Idx++) {
      EFI_HANDLE  Parent;
      BOOLEAN     IsFat;
      BOOLEAN     IsExt4;
      BOOLEAN     IsOwn;
      INTN        Lun;
      CHAR16      BaseName[SFB_DESC_CHARS];

      IsFat  = SfbIsFatVolume (AllFs[Idx]);
      IsExt4 = !IsFat && SfbIsExt4Volume (AllFs[Idx]);
      if (!IsFat && !IsExt4) {
        continue;
      }

      IsOwn  = (BOOLEAN)(OwnDev != NULL && AllFs[Idx] == OwnDev);
      Parent = SfbAdvParentDiskHandle (AllFs[Idx]);
      Lun    = (Parent != NULL) ? SfbAdvLunOfDisk (Parent) : -1;
      SfbAdvVolumeBaseName (AllFs[Idx], BaseName, ARRAY_SIZE (BaseName));

      Vols[VolCount].Handle = AllFs[Idx];
      Vols[VolCount].IsOwn  = IsOwn;
      Vols[VolCount].IsFat  = IsFat;
      Vols[VolCount].Lun    = Lun;

      if (Lun >= 0) {
        UnicodeSPrint (Vols[VolCount].Label, sizeof (Vols[VolCount].Label),
                       L"%s  (LUN %d%s)",
                       BaseName, (INT32)Lun, IsOwn ? L", boot" : L"");
      } else {
        UnicodeSPrint (Vols[VolCount].Label, sizeof (Vols[VolCount].Label),
                       L"%s  (external%s)",
                       BaseName, IsOwn ? L", boot" : L"");
      }
      VolCount++;
    }
    FreePool (AllFs);

    if (VolCount == 0) {
      UiShowNotice (L"NO FAT/EXT4 VOLUMES", NULL, EFI_NOT_FOUND, TRUE);
      break;
    }

    SfbAdvSortVolItems (Vols, VolCount);

    for (Idx = 0; Idx < VolCount; Idx++) {
      if (Vols[Idx].IsOwn) {
        MenuItems[Idx].Tag = L"[BOOT]";
      } else if (Vols[Idx].IsFat) {
        MenuItems[Idx].Tag = L"[FAT ]";
      } else {
        MenuItems[Idx].Tag = L"[EXT4]";
      }
      MenuItems[Idx].Label = Vols[Idx].Label;
    }

    MenuItems[VolCount].Tag   = L"[REF]";
    MenuItems[VolCount].Label = L"Rescan Partitions, Volumes & USB Drives";

    if (Cursor > VolCount) {
      Cursor = 0;
    }
    ChosenVol = UiRunChoiceMenu (L"VOLUMES & EFI BROWSER",
                                 L"Select volume to browse files / launch .efi",
                                 MenuItems, VolCount + 1, Cursor, TRUE);
    if (ChosenVol < 0 || (UINTN)ChosenVol > VolCount) {
      break;
    }
    Cursor = (UINTN)ChosenVol;

    if (Cursor == VolCount) {
      UiDrawStatusScreen (UiAccentCyan, L"RESCANNING VOLUMES...",
                          L"Refreshing UFS GPT, FAT/EXT4 & USB Host storage",
                          NULL, 0, L"PLEASE WAIT...");
      (VOID)SfbRefreshAllStorage ();
      (VOID)SfbStartFatStack ();
      continue;
    }

    (VOID)SfbBrowseVolume (Vols[Cursor].Handle, Vols[Cursor].Label, L"\\");
  }

  FreePool (MenuItems);
  FreePool (Vols);
}
