/**
 * @file SuperFbAdvanced.c
 * USB Mass Storage export (single partition behind RAM fake-GPT or whole UFS
 * LUN) and grouped FAT/EXT4 volume browser, rendered through UiGop.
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
#include <Uefi/UefiGpt.h>

#define SFB_ADV_ROW_CHARS   80
#define SFB_ADV_MAX_LUNS    MAX_LUNS
#define SFB_ADV_GROUPS_MAX  16
#define SFB_ADV_VOLS_MAX    128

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
  EFI_HANDLE  Key;
  CHAR16      Title[SFB_ADV_ROW_CHARS];
} SFB_ADV_VOL_GROUP;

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
        Ptable[Lun].HandleInfoList[j].BlkIo->Media == NULL) {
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
VOID
SfbAdvExportPartition (
  IN CONST SFB_ADV_PARTITION  *Part
  )
{
  BOOLEAN         ReadOnly = TRUE;
  SFB_SYNTH_DISK  *Disk = NULL;
  CHAR16          Target[48];
  CHAR16          Detail[96];
  UINT64          Bytes;
  EFI_STATUS      Status;

  StrnCpyS (Target, ARRAY_SIZE (Target), Part->Entry->PartitionName,
            ARRAY_SIZE (Target) - 1);
  if (!SfbAdvChooseMountMode (Target, &ReadOnly)) {
    return;
  }

  Bytes = (Part->BlkIo->Media->LastBlock + 1) * (UINT64)Part->BlkIo->Media->BlockSize;
  Status = SfbSynthDiskCreate (
             Part->BlkIo,
             0,
             Part->BlkIo->Media->LastBlock + 1,
             &Part->Entry->PartitionTypeGUID,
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

  if (EFI_ERROR (Status) && Status != EFI_ABORTED && Status != EFI_MEDIA_CHANGED) {
    UiShowNotice (L"USB MSC FAILED", Detail, Status, TRUE);
  }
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
  INTN               Chosen;
  UINT32             Lun;
  SFB_ADV_PARTITION  *Parts;
  UINTN              PartCount;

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

    Chosen = SfbAdvChooseRows (L"EXPORT PARTITION", L"Select UFS LUN",
                               L"[LUN]", Rows, LunCount, 0);
    FreePool (Rows);
    if (Chosen < 0) {
      return;
    }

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

      UnicodeSPrint (Title, sizeof (Title), L"LUN %u PARTITIONS", Lun);
      Chosen = SfbAdvChooseRows (Title, L"Select partition to export over USB",
                                 L"[PTN]", Rows, PartCount, 0);
      FreePool (Rows);
      if (Chosen < 0) {
        FreePool (Parts);
        break;
      }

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

    Chosen = SfbAdvChooseRows (L"EXPORT WHOLE LUN", L"Select LUN to export 1:1 over USB",
                               L"[LUN]", Rows, LunCount, 0);
    FreePool (Rows);
    if (Chosen < 0) {
      return;
    }
    SfbAdvExportLun (&Luns[Chosen]);
  }
}

VOID
SfbRunMassStorageMenu (
  VOID
  )
{
  STATIC CONST UI_MENU_ITEM  Items[2] = {
    { L"[PTN]", L"Export a Partition" },
    { L"[LUN]", L"Export a Whole LUN" }
  };
  INTN  Chosen;

  while (TRUE) {
    Chosen = UiRunChoiceMenu (L"USB MASS STORAGE",
                              L"Expose UFS partition or LUN to host via USB",
                              Items, 2, 0, TRUE);
    if (Chosen < 0) {
      return;
    }
    if (Chosen == 0) {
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
      EFI_BLOCK_IO_PROTOCOL  *ParentBlkIo = NULL;
      if (Ptable[Lun].HandleInfoList[j].Handle == NULL) {
        continue;
      }
      if (SfbAdvParentDiskHandle (Ptable[Lun].HandleInfoList[j].Handle) == Disk) {
        return (INTN)Lun;
      }
      (VOID)ParentBlkIo;
    }
  }
  return -1;
}

STATIC
VOID
SfbAdvVolumeLabel (
  IN  EFI_HANDLE  Volume,
  OUT CHAR16      *Out,
  IN  UINTN       OutChars
  )
{
  EFI_PARTITION_ENTRY  *PartEntry = NULL;
  EFI_FILE_PROTOCOL    *Root = NULL;
  CHAR16               FsLabel[SFB_DESC_CHARS];
  CONST CHAR16         *FsKind;

  Out[0]     = L'\0';
  FsLabel[0] = L'\0';
  FsKind     = SfbIsExt4Volume (Volume) ? L"ext4" : L"FAT";

  if (!EFI_ERROR (GetHandlePartitionEntry (Volume, &PartEntry)) &&
      PartEntry != NULL && PartEntry->PartitionName[0] != L'\0') {
    UnicodeSPrint (Out, OutChars * sizeof (CHAR16), L"%s  (%s)",
                   PartEntry->PartitionName, FsKind);
    return;
  }

  if (!EFI_ERROR (SfbOpenVolumeRoot (Volume, &Root)) && Root != NULL) {
    SfbGetVolumeLabel (Root, FsLabel, ARRAY_SIZE (FsLabel));
    Root->Close (Root);
  }
  if (FsLabel[0] != L'\0') {
    UnicodeSPrint (Out, OutChars * sizeof (CHAR16), L"%s  (%s)", FsLabel, FsKind);
  } else {
    UnicodeSPrint (Out, OutChars * sizeof (CHAR16), L"Volume (%s)", FsKind);
  }
}

VOID
SfbRunVolumesMenu (
  VOID
  )
{
  EFI_STATUS         Status;
  EFI_HANDLE         *AllFs = NULL;
  UINTN              AllCount = 0;
  SFB_ADV_VOL_GROUP  Groups[SFB_ADV_GROUPS_MAX];
  EFI_HANDLE         Vols[SFB_ADV_VOLS_MAX];
  EFI_HANDLE         VolGroup[SFB_ADV_VOLS_MAX];
  CHAR16             (*Labels)[SFB_ADV_ROW_CHARS] = NULL;
  CHAR16             (*Rows)[SFB_ADV_ROW_CHARS] = NULL;
  UINTN              GroupCount;
  UINTN              VolCount;
  UINTN              Idx;
  UINTN              g;
  INTN               ChosenGrp;
  INTN               ChosenVol;

  /* Lazy bring-up of partitions + DiskIo + Ext4Dxe */
  SfbEnsurePartitionsEnumerated ();
  (VOID)SfbStartFatStack ();

  while (TRUE) {
    GroupCount = 0;
    VolCount   = 0;
    AllFs      = NULL;
    AllCount   = 0;

    Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid,
                                      NULL, &AllCount, &AllFs);
    if (EFI_ERROR (Status) || AllFs == NULL || AllCount == 0) {
      UiShowNotice (L"NO VOLUMES FOUND", NULL,
                    EFI_ERROR (Status) ? Status : EFI_NOT_FOUND, TRUE);
      return;
    }

    for (Idx = 0; Idx < AllCount && VolCount < SFB_ADV_VOLS_MAX; Idx++) {
      EFI_HANDLE  Parent;
      BOOLEAN     IsFat;
      BOOLEAN     IsExt4;
      BOOLEAN     Seen = FALSE;

      IsFat  = SfbIsFatVolume (AllFs[Idx]);
      IsExt4 = !IsFat && SfbIsExt4Volume (AllFs[Idx]);
      if (!IsFat && !IsExt4) {
        continue;
      }

      Parent = SfbAdvParentDiskHandle (AllFs[Idx]);
      if (Parent == NULL) {
        Parent = AllFs[Idx];
      }

      for (g = 0; g < GroupCount; g++) {
        if (Groups[g].Key == Parent) {
          Seen = TRUE;
          break;
        }
      }
      if (!Seen && GroupCount < SFB_ADV_GROUPS_MAX) {
        INTN  Lun = SfbAdvLunOfDisk (Parent);
        Groups[GroupCount].Key = Parent;
        if (Lun >= 0) {
          UnicodeSPrint (Groups[GroupCount].Title, sizeof (Groups[GroupCount].Title),
                         L"UFS LUN %d", (INT32)Lun);
        } else {
          UnicodeSPrint (Groups[GroupCount].Title, sizeof (Groups[GroupCount].Title),
                         L"External / Other Disk %u", (UINT32)GroupCount);
        }
        GroupCount++;
      }

      Vols[VolCount]     = AllFs[Idx];
      VolGroup[VolCount] = Parent;
      VolCount++;
    }
    FreePool (AllFs);

    if (VolCount == 0 || GroupCount == 0) {
      UiShowNotice (L"NO FAT/EXT4 VOLUMES", NULL, EFI_NOT_FOUND, TRUE);
      return;
    }

    Labels = AllocateZeroPool (VolCount * sizeof (*Labels));
    Rows   = AllocateZeroPool (GroupCount * sizeof (*Rows));
    if (Labels == NULL || Rows == NULL) {
      if (Labels != NULL) FreePool (Labels);
      if (Rows != NULL) FreePool (Rows);
      return;
    }
    for (Idx = 0; Idx < VolCount; Idx++) {
      SfbAdvVolumeLabel (Vols[Idx], Labels[Idx], SFB_ADV_ROW_CHARS);
    }
    for (Idx = 0; Idx < GroupCount; Idx++) {
      StrCpyS (Rows[Idx], SFB_ADV_ROW_CHARS, Groups[Idx].Title);
    }

    ChosenGrp = SfbAdvChooseRows (L"VOLUMES & EFI BROWSER",
                                  L"Select storage group (FAT & read-only EXT4)",
                                  L"[DISK]", Rows, GroupCount, 0);
    FreePool (Rows);
    if (ChosenGrp < 0) {
      FreePool (Labels);
      return;
    }

    while (TRUE) {
      UINTN       Count = 0;
      UINTN       Member = 0;
      EFI_HANDLE  TargetVol = NULL;
      CHAR16      TargetLabel[SFB_ADV_ROW_CHARS];

      for (Idx = 0; Idx < VolCount; Idx++) {
        if (VolGroup[Idx] == Groups[ChosenGrp].Key) {
          Count++;
        }
      }
      if (Count == 0) {
        break;
      }

      Rows = AllocateZeroPool (Count * sizeof (*Rows));
      if (Rows == NULL) {
        break;
      }
      for (Idx = 0; Idx < VolCount; Idx++) {
        if (VolGroup[Idx] == Groups[ChosenGrp].Key) {
          StrCpyS (Rows[Member++], SFB_ADV_ROW_CHARS, Labels[Idx]);
        }
      }

      ChosenVol = SfbAdvChooseRows (Groups[ChosenGrp].Title,
                                    L"Select volume to browse files / run .efi",
                                    L"[VOL]", Rows, Count, 0);
      FreePool (Rows);
      if (ChosenVol < 0) {
        break;
      }

      Member = 0;
      for (Idx = 0; Idx < VolCount; Idx++) {
        if (VolGroup[Idx] == Groups[ChosenGrp].Key) {
          if ((INTN)Member == ChosenVol) {
            TargetVol = Vols[Idx];
            StrCpyS (TargetLabel, ARRAY_SIZE (TargetLabel), Labels[Idx]);
            break;
          }
          Member++;
        }
      }
      if (TargetVol != NULL) {
        (VOID)SfbBrowseVolume (TargetVol, TargetLabel, L"\\");
      }
    }

    FreePool (Labels);
  }
}
