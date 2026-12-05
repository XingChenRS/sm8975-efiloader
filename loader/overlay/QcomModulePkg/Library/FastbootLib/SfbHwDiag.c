/**
 * @file SfbHwDiag.c
 * Shared SM8975/Qcom UEFI hardware diagnostics, raw UFS LUN BlockIo lookup,
 * partition hot-refresh, and ramoops crash-log reader.
 */

#include <Library/SfbHwDiag.h>

CONST CHAR8 *gSfbHwDiagModuleTag = "SfbHwDiag";

#if !defined(SFB_MINIMAL_BUILD) || (SFB_MINIMAL_BUILD == 0)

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
#include <Protocol/EFIRamPartition.h>
#include <Protocol/GraphicsOutput.h>
#include <Uefi/UefiGpt.h>

#define SFB_DIAG_BUF_CAP  (64 * 1024)

/* Well-known EFI_CONFIGURATION_TABLE GUIDs (spelled inline to avoid extra
 * package dependencies in FastbootLib). */
STATIC CONST EFI_GUID mGuidAcpi20 = {
  0x8868e871, 0xe4f1, 0x11d3, { 0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 }
};
STATIC CONST EFI_GUID mGuidAcpi10 = {
  0xeb9d2d30, 0x2d88, 0x11d3, { 0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d }
};
STATIC CONST EFI_GUID mGuidSmbios = {
  0xeb9d2d31, 0x2d88, 0x11d3, { 0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d }
};
STATIC CONST EFI_GUID mGuidSmbios3 = {
  0xf2fd1544, 0x9794, 0x4a2c, { 0x99, 0x2e, 0xe5, 0xbb, 0xcf, 0x20, 0xe3, 0x94 }
};
STATIC CONST EFI_GUID mGuidFdt = {
  0xb1b621d5, 0xf19c, 0x41a5, { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 }
};
STATIC CONST EFI_GUID mGuidMemAttrTable = {
  0xdcfa911d, 0x26eb, 0x469f, { 0xa2, 0x20, 0x38, 0xb7, 0xdc, 0x46, 0x12, 0x20 }
};
STATIC CONST EFI_GUID mGuidRtPropsTable = {
  0xeb66918a, 0x7eef, 0x402a, { 0x84, 0x2e, 0x93, 0x1d, 0x21, 0xc3, 0x8a, 0xe9 }
};

typedef struct {
  CHAR8  *Buf;
  UINTN   Len;
  UINTN   Cap;
} SFB_STR_BUILDER;

STATIC
VOID
EFIAPI
SfbDiagDummyNotify (
  IN EFI_EVENT  Event,
  IN VOID      *Context
  )
{
  (VOID)Event;
  (VOID)Context;
}

STATIC
VOID
SfbAppendFmt (
  IN OUT SFB_STR_BUILDER  *Sb,
  IN     CONST CHAR8      *Fmt,
  ...
  )
{
  VA_LIST  Args;
  UINTN    Written;

  if (Sb == NULL || Sb->Buf == NULL || Sb->Len + 1 >= Sb->Cap) {
    return;
  }
  VA_START (Args, Fmt);
  Written = AsciiVSPrint (Sb->Buf + Sb->Len, Sb->Cap - Sb->Len, Fmt, Args);
  VA_END (Args);
  Sb->Len += Written;
  if (Sb->Len >= Sb->Cap) {
    Sb->Len = Sb->Cap - 1;
  }
  Sb->Buf[Sb->Len] = '\0';
}

/* ---- AArch64 System Register Readers ------------------------------------ */

#if defined(__aarch64__) || defined(MDE_CPU_AARCH64)
#define READ_SYSREG_U64(RegName, Var) \
  do { \
    UINT64 _v = 0; \
    __asm__ __volatile__ ("mrs %0, " RegName : "=r" (_v)); \
    (Var) = _v; \
  } while (0)
#else
#define READ_SYSREG_U64(RegName, Var) ((Var) = 0)
#endif

/* ---- Whole-LUN BlockIo Lookup & Partition Hot-Refresh ------------------- */

STATIC
EFI_STATUS
SfbDiagParentLunFromPart (
  IN  EFI_HANDLE              PartHandle,
  OUT EFI_BLOCK_IO_PROTOCOL  **BlkIo,
  OUT EFI_HANDLE             *LunHandle OPTIONAL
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
  if (LunHandle != NULL) {
    *LunHandle = NULL;
  }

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
  if (LunHandle != NULL) {
    *LunHandle = Parent;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
SfbDiagGetLunBlockIo (
  IN  UINT32                  Lun,
  OUT EFI_BLOCK_IO_PROTOCOL  **BlkIo,
  OUT EFI_HANDLE             *LunHandle OPTIONAL
  )
{
  UINT32  MaxLuns;
  UINTN   j;

  if (BlkIo == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *BlkIo = NULL;
  if (LunHandle != NULL) {
    *LunHandle = NULL;
  }

  MaxLuns = GetMaxLuns ();
  if (Lun >= MaxLuns || Lun >= MAX_LUNS) {
    return EFI_NOT_FOUND;
  }

  for (j = 0; j < Ptable[Lun].MaxHandles; j++) {
    if (Ptable[Lun].HandleInfoList[j].Handle != NULL &&
        !EFI_ERROR (SfbDiagParentLunFromPart (
                      Ptable[Lun].HandleInfoList[j].Handle, BlkIo, LunHandle))) {
      return EFI_SUCCESS;
    }
  }
  return EFI_NOT_FOUND;
}

EFI_STATUS
SfbDiagRefreshPartitions (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   RefreshEvt = NULL;
  EFI_HANDLE  LunHandles[MAX_LUNS];
  UINTN       LunHandleCount = 0;
  UINT32      Lun;
  UINT32      MaxLuns;
  UINTN       Idx;

  /* Collect existing whole-LUN handles before refreshing so PartitionDxe /
   * Fat / Ext4 can be cleanly disconnected and rebound to updated GPTs. */
  MaxLuns = GetMaxLuns ();
  if (MaxLuns > MAX_LUNS) {
    MaxLuns = MAX_LUNS;
  }
  for (Lun = 0; Lun < MaxLuns; Lun++) {
    EFI_BLOCK_IO_PROTOCOL  *BlkIo = NULL;
    EFI_HANDLE             Handle = NULL;
    if (!EFI_ERROR (SfbDiagGetLunBlockIo (Lun, &BlkIo, &Handle)) &&
        Handle != NULL) {
      LunHandles[LunHandleCount++] = Handle;
    }
  }

  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK,
                               SfbDiagDummyNotify, NULL,
                               &gBlockIoRefreshGuid, &RefreshEvt);
  if (!EFI_ERROR (Status) && RefreshEvt != NULL) {
    (VOID)gBS->SignalEvent (RefreshEvt);
    (VOID)gBS->CloseEvent (RefreshEvt);
  }

  for (Idx = 0; Idx < LunHandleCount; Idx++) {
    (VOID)gBS->DisconnectController (LunHandles[Idx], NULL, NULL);
    (VOID)gBS->ConnectController (LunHandles[Idx], NULL, NULL, TRUE);
  }

  Status = EnumeratePartitions ();
  if (!EFI_ERROR (Status)) {
    UpdatePartitionEntries ();
  }
  return Status;
}

/* ---- Safe Physical Memory / Ramoops Reader ------------------------------ */

BOOLEAN
SfbDiagIsPhysRangeMapped (
  IN UINT64  BaseAddr,
  IN UINT64  Length
  )
{
  EFI_STATUS             Status;
  UINTN                  MapSize = 0;
  UINTN                  MapKey = 0;
  UINTN                  DescSize = 0;
  UINT32                 DescVer = 0;
  EFI_MEMORY_DESCRIPTOR  *Map = NULL;
  UINT64                 Cur = BaseAddr;
  UINT64                 End;
  UINTN                  Pass;

  if (Length == 0 || BaseAddr + Length < BaseAddr) {
    return FALSE;
  }
  End = BaseAddr + Length;

  Status = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize, &DescVer);
  if (Status != EFI_BUFFER_TOO_SMALL || DescSize == 0) {
    return FALSE;
  }
  MapSize += DescSize * 8;
  Map = AllocatePool (MapSize);
  if (Map == NULL) {
    return FALSE;
  }

  Status = gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer);
  if (EFI_ERROR (Status)) {
    FreePool (Map);
    return FALSE;
  }

  /* Verify complete contiguous coverage across one or more descriptors. */
  for (Pass = 0; Pass < 64 && Cur < End; Pass++) {
    BOOLEAN  Advanced = FALSE;
    UINTN    Offset;
    for (Offset = 0; Offset + DescSize <= MapSize; Offset += DescSize) {
      EFI_MEMORY_DESCRIPTOR  *Desc = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + Offset);
      UINT64                 DStart = Desc->PhysicalStart;
      UINT64                 DEnd = DStart + (Desc->NumberOfPages * EFI_PAGE_SIZE);
      if (Desc->NumberOfPages == 0 || DEnd < DStart) {
        continue;
      }
      if (Cur >= DStart && Cur < DEnd) {
        Cur = (DEnd >= End) ? End : DEnd;
        Advanced = TRUE;
        break;
      }
    }
    if (!Advanced) {
      break;
    }
  }

  FreePool (Map);
  return (BOOLEAN)(Cur >= End);
}

EFI_STATUS
SfbDiagReadRamoops (
  IN  UINT64  Offset,
  IN  UINTN   Length,
  OUT VOID    *Buffer,
  OUT UINTN   *OutBytes
  )
{
  UINT64  Avail;
  UINTN   ToCopy;

  if (Buffer == NULL || OutBytes == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *OutBytes = 0;

  if (Offset >= SFB_RAMOOPS_SIZE_BYTES) {
    return EFI_INVALID_PARAMETER;
  }
  Avail = SFB_RAMOOPS_SIZE_BYTES - Offset;
  ToCopy = (Length == 0 || (UINT64)Length > Avail) ? (UINTN)Avail : Length;
  if (ToCopy == 0) {
    return EFI_SUCCESS;
  }

  if (!SfbDiagIsPhysRangeMapped (SFB_RAMOOPS_BASE_ADDR + Offset, (UINT64)ToCopy)) {
    return EFI_NO_MAPPING;
  }

  CopyMem (Buffer, (CONST VOID *)(UINTN)(SFB_RAMOOPS_BASE_ADDR + Offset), ToCopy);
  *OutBytes = ToCopy;
  return EFI_SUCCESS;
}

/* ---- Hardware Diagnostic Report Builder --------------------------------- */

STATIC
CONST CHAR8 *
DecodePaRange (
  IN UINTN  Field
  )
{
  switch (Field) {
  case 0x0: return "32-bit (4 GiB)";
  case 0x1: return "36-bit (64 GiB)";
  case 0x2: return "40-bit (1 TiB)";
  case 0x3: return "42-bit (4 TiB)";
  case 0x4: return "44-bit (16 TiB)";
  case 0x5: return "48-bit (256 TiB)";
  case 0x6: return "52-bit (4 PiB)";
  case 0x7: return "56-bit (64 PiB)";
  default:  return "Unknown";
  }
}

STATIC
CONST CHAR8 *
DecodePixelFormat (
  IN EFI_GRAPHICS_PIXEL_FORMAT  Fmt
  )
{
  switch (Fmt) {
  case PixelRedGreenBlueReserved8BitPerColor: return "RGBA8888 (RGBR)";
  case PixelBlueGreenRedReserved8BitPerColor: return "BGRA8888 (BGRR)";
  case PixelBitMask:                          return "BitMask";
  case PixelBltOnly:                          return "BltOnly";
  default:                                    return "Unknown";
  }
}

STATIC
CONST CHAR8 *
ConfigTableName (
  IN CONST EFI_GUID  *Guid
  )
{
  if (CompareGuid (Guid, &mGuidAcpi20))       return "ACPI_2.0";
  if (CompareGuid (Guid, &mGuidAcpi10))       return "ACPI_1.0";
  if (CompareGuid (Guid, &mGuidSmbios))       return "SMBIOS";
  if (CompareGuid (Guid, &mGuidSmbios3))      return "SMBIOS_3.0";
  if (CompareGuid (Guid, &mGuidFdt))          return "FDT_DeviceTree";
  if (CompareGuid (Guid, &mGuidMemAttrTable)) return "MemoryAttributesTable";
  if (CompareGuid (Guid, &mGuidRtPropsTable)) return "RT_PropertiesTable";
  return "Vendor/Other";
}

STATIC
VOID
AppendCpuSection (
  IN OUT SFB_STR_BUILDER  *Sb
  )
{
  UINT64  CurEl = 0;
  UINT64  Midr = 0;
  UINT64  Mpidr = 0;
  UINT64  Cntfrq = 0;
  UINT64  Mmfr0 = 0;
  UINT64  Pfr0 = 0;
  UINT64  Pfr1 = 0;
  UINT64  Isar1 = 0;
  UINT64  Isar2 = 0;
  UINT64  Sctlr = 0;
  UINTN   TGran4;
  UINTN   TGran16;
  UINTN   TGran64;
  UINTN   PaRange;
  UINTN   Apa3;
  UINTN   Gpa3;

  READ_SYSREG_U64 ("CurrentEL", CurEl);
  READ_SYSREG_U64 ("midr_el1", Midr);
  READ_SYSREG_U64 ("mpidr_el1", Mpidr);
  READ_SYSREG_U64 ("cntfrq_el0", Cntfrq);
  READ_SYSREG_U64 ("id_aa64mmfr0_el1", Mmfr0);
  READ_SYSREG_U64 ("id_aa64pfr0_el1", Pfr0);
  READ_SYSREG_U64 ("id_aa64pfr1_el1", Pfr1);
  READ_SYSREG_U64 ("id_aa64isar1_el1", Isar1);
  READ_SYSREG_U64 ("s3_0_c0_c6_2", Isar2); /* ID_AA64ISAR2_EL1 */
  READ_SYSREG_U64 ("sctlr_el1", Sctlr);

  PaRange = (UINTN)(Mmfr0 & 0xFU);
  TGran64 = (UINTN)((Mmfr0 >> 24) & 0xFU);
  TGran16 = (UINTN)((Mmfr0 >> 20) & 0xFU);
  TGran4  = (UINTN)((Mmfr0 >> 28) & 0xFU);
  Gpa3    = (UINTN)((Isar2 >> 8) & 0xFU);
  Apa3    = (UINTN)((Isar2 >> 12) & 0xFU);

  SfbAppendFmt (Sb, "=== [1] AARCH64 CPU & MMU CAPABILITIES ===\n");
  SfbAppendFmt (Sb, "CurrentEL        : EL%u (raw=0x%Lx)\n",
                (UINT32)((CurEl >> 2) & 0x3U), CurEl);
  SfbAppendFmt (Sb, "MIDR_EL1         : 0x%016Lx (Impl=0x%02x Var=0x%x Part=0x%03x Rev=0x%x)\n",
                Midr,
                (UINT32)((Midr >> 24) & 0xFFU),
                (UINT32)((Midr >> 20) & 0xFU),
                (UINT32)((Midr >> 4) & 0xFFFU),
                (UINT32)(Midr & 0xFU));
  SfbAppendFmt (Sb, "MPIDR_EL1        : 0x%016Lx\n", Mpidr);
  SfbAppendFmt (Sb, "CNTFRQ_EL0       : %Lu Hz (%Lu.%03Lu MHz)\n",
                Cntfrq, Cntfrq / 1000000ULL, (Cntfrq % 1000000ULL) / 1000ULL);
  SfbAppendFmt (Sb, "ID_AA64MMFR0_EL1 : 0x%016Lx\n", Mmfr0);
  SfbAppendFmt (Sb, "  PARange        : 0x%x (%a)\n", (UINT32)PaRange, DecodePaRange (PaRange));
  SfbAppendFmt (Sb, "  4KB  (TGran4)  : 0x%x (%a)\n", (UINT32)TGran4,
                (TGran4 == 0x0 || TGran4 == 0x1) ? "SUPPORTED" : "NOT SUPPORTED");
  SfbAppendFmt (Sb, "  16KB (TGran16) : 0x%x (%a)\n", (UINT32)TGran16,
                (TGran16 == 0x1 || TGran16 == 0x2) ? "SUPPORTED" : "NOT SUPPORTED");
  SfbAppendFmt (Sb, "  64KB (TGran64) : 0x%x (%a)\n", (UINT32)TGran64,
                (TGran64 == 0x0) ? "SUPPORTED" : "NOT SUPPORTED");
  SfbAppendFmt (Sb, "ID_AA64PFR0_EL1  : 0x%016Lx (EL2=%u EL3=%u GIC=%u SVE=%u)\n",
                Pfr0,
                (UINT32)((Pfr0 >> 8) & 0xFU),
                (UINT32)((Pfr0 >> 12) & 0xFU),
                (UINT32)((Pfr0 >> 24) & 0xFU),
                (UINT32)((Pfr0 >> 32) & 0xFU));
  SfbAppendFmt (Sb, "ID_AA64PFR1_EL1  : 0x%016Lx (BTI=%u MTE=%u SME=%u)\n",
                Pfr1,
                (UINT32)(Pfr1 & 0xFU),
                (UINT32)((Pfr1 >> 8) & 0xFU),
                (UINT32)((Pfr1 >> 24) & 0xFU));
  SfbAppendFmt (Sb, "ID_AA64ISAR1_EL1 : 0x%016Lx (APA=%u API=%u GPA=%u GPI=%u)\n",
                Isar1,
                (UINT32)((Isar1 >> 4) & 0xFU),
                (UINT32)((Isar1 >> 8) & 0xFU),
                (UINT32)((Isar1 >> 24) & 0xFU),
                (UINT32)((Isar1 >> 28) & 0xFU));
  SfbAppendFmt (Sb, "ID_AA64ISAR2_EL1 : 0x%016Lx (APA3=%u GPA3=%u -> QARMA3 PAC: %a)\n",
                Isar2,
                (UINT32)Apa3,
                (UINT32)Gpa3,
                (Apa3 != 0 && Gpa3 != 0) ? "SUPPORTED" : "NO");
  SfbAppendFmt (Sb, "SCTLR_EL1        : 0x%016Lx (EnIA=%u EnIB=%u EnDA=%u EnDB=%u)\n\n",
                Sctlr,
                (UINT32)((Sctlr >> 31) & 1U),
                (UINT32)((Sctlr >> 30) & 1U),
                (UINT32)((Sctlr >> 27) & 1U),
                (UINT32)((Sctlr >> 13) & 1U));
}

STATIC
VOID
AppendGopSection (
  IN OUT SFB_STR_BUILDER  *Sb
  )
{
  EFI_STATUS                    Status;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop = NULL;

  SfbAppendFmt (Sb, "=== [2] UEFI GOP FRAMEBUFFER ===\n");
  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&Gop);
  if (EFI_ERROR (Status) || Gop == NULL || Gop->Mode == NULL || Gop->Mode->Info == NULL) {
    SfbAppendFmt (Sb, "GOP Status       : Unavailable (%r)\n\n", Status);
    return;
  }

  SfbAppendFmt (Sb, "FrameBufferBase  : 0x%016Lx\n", (UINT64)Gop->Mode->FrameBufferBase);
  SfbAppendFmt (Sb, "FrameBufferSize  : 0x%Lx (%Lu KiB)\n",
                (UINT64)Gop->Mode->FrameBufferSize,
                (UINT64)Gop->Mode->FrameBufferSize / 1024ULL);
  SfbAppendFmt (Sb, "Resolution       : %u x %u (Mode %u / %u)\n",
                Gop->Mode->Info->HorizontalResolution,
                Gop->Mode->Info->VerticalResolution,
                Gop->Mode->Mode,
                Gop->Mode->MaxMode);
  SfbAppendFmt (Sb, "PixelsPerScanLine: %u (Stride=%u bytes @ 32bpp)\n",
                Gop->Mode->Info->PixelsPerScanLine,
                Gop->Mode->Info->PixelsPerScanLine * 4U);
  SfbAppendFmt (Sb, "PixelFormat      : %u (%a)\n\n",
                (UINT32)Gop->Mode->Info->PixelFormat,
                DecodePixelFormat (Gop->Mode->Info->PixelFormat));
}

STATIC
VOID
AppendConfigTablesSection (
  IN OUT SFB_STR_BUILDER  *Sb
  )
{
  UINTN    Idx;
  BOOLEAN  HasAcpi = FALSE;
  BOOLEAN  HasSmbios = FALSE;
  BOOLEAN  HasFdt = FALSE;

  SfbAppendFmt (Sb, "=== [3] EFI CONFIGURATION TABLES (%u entries) ===\n",
                (UINT32)gST->NumberOfTableEntries);
  for (Idx = 0; Idx < gST->NumberOfTableEntries; Idx++) {
    CONST EFI_CONFIGURATION_TABLE  *Tbl = &gST->ConfigurationTable[Idx];
    CONST CHAR8                    *Name = ConfigTableName (&Tbl->VendorGuid);

    if (CompareGuid (&Tbl->VendorGuid, &mGuidAcpi20) ||
        CompareGuid (&Tbl->VendorGuid, &mGuidAcpi10)) {
      HasAcpi = TRUE;
    }
    if (CompareGuid (&Tbl->VendorGuid, &mGuidSmbios) ||
        CompareGuid (&Tbl->VendorGuid, &mGuidSmbios3)) {
      HasSmbios = TRUE;
    }
    if (CompareGuid (&Tbl->VendorGuid, &mGuidFdt)) {
      HasFdt = TRUE;
    }
    SfbAppendFmt (Sb, "  [%02u] %g  @ 0x%016Lx  (%a)\n",
                  (UINT32)Idx, &Tbl->VendorGuid,
                  (UINT64)(UINTN)Tbl->VendorTable, Name);
  }
  SfbAppendFmt (Sb, "Summary          : ACPI=%a  SMBIOS=%a  FDT=%a\n\n",
                HasAcpi ? "YES" : "NO",
                HasSmbios ? "YES" : "NO",
                HasFdt ? "YES" : "NO");
}

STATIC
VOID
AppendUfsSection (
  IN OUT SFB_STR_BUILDER  *Sb
  )
{
  UINT32  Lun;
  UINT32  MaxLuns = GetMaxLuns ();

  if (MaxLuns > MAX_LUNS) {
    MaxLuns = MAX_LUNS;
  }

  SfbAppendFmt (Sb, "=== [4] UFS LUN GEOMETRY & GPT FREE SPACE ===\n");
  for (Lun = 0; Lun < MaxLuns; Lun++) {
    EFI_BLOCK_IO_PROTOCOL  *BlkIo = NULL;
    UINT64                 BlockSize;
    UINT64                 TotalBlocks;
    UINT64                 TotalMiB;
    UINT8                  *GptBuf;
    UINTN                  GptBytes;
    EFI_STATUS             Status;

    if (EFI_ERROR (SfbDiagGetLunBlockIo (Lun, &BlkIo, NULL)) ||
        BlkIo == NULL || BlkIo->Media == NULL) {
      continue;
    }

    BlockSize   = BlkIo->Media->BlockSize;
    TotalBlocks = BlkIo->Media->LastBlock + 1ULL;
    TotalMiB    = (TotalBlocks * BlockSize) / (1024ULL * 1024ULL);

    SfbAppendFmt (Sb, "LUN%u: %Lu sectors x %Lu B = %Lu MiB",
                  Lun, TotalBlocks, BlockSize, TotalMiB);

    GptBytes = (UINTN)(SFB_GPT_PRIMARY_SECTORS * BlockSize);
    GptBuf = AllocateZeroPool (GptBytes);
    if (GptBuf != NULL) {
      Status = BlkIo->ReadBlocks (BlkIo, BlkIo->Media->MediaId, 0, GptBytes, GptBuf);
      if (!EFI_ERROR (Status) && GptBytes >= (UINTN)(2 * BlockSize)) {
        EFI_PARTITION_TABLE_HEADER  *Hdr = (EFI_PARTITION_TABLE_HEADER *)(GptBuf + BlockSize);
        if (Hdr->Header.Signature == EFI_PTAB_HEADER_ID &&
            Hdr->SizeOfPartitionEntry >= sizeof (EFI_PARTITION_ENTRY) &&
            Hdr->NumberOfPartitionEntries > 0) {
          UINT32  EntIdx;
          UINT32  UsedSlots = 0;
          UINT64  MaxUsedLba = Hdr->FirstUsableLBA;
          UINTN   EntOffBase = (UINTN)(Hdr->PartitionEntryLBA * BlockSize);
          UINTN   EntSize = Hdr->SizeOfPartitionEntry;

          for (EntIdx = 0; EntIdx < Hdr->NumberOfPartitionEntries; EntIdx++) {
            UINTN                Off = EntOffBase + (UINTN)EntIdx * EntSize;
            EFI_PARTITION_ENTRY  *Ent;
            if (Off + sizeof (EFI_PARTITION_ENTRY) > GptBytes) {
              break;
            }
            Ent = (EFI_PARTITION_ENTRY *)(GptBuf + Off);
            if (!IsZeroGuid (&Ent->PartitionTypeGUID)) {
              UsedSlots++;
              if (Ent->EndingLBA > MaxUsedLba) {
                MaxUsedLba = Ent->EndingLBA;
              }
            }
          }

          if (Hdr->LastUsableLBA > MaxUsedLba) {
            UINT64  FreeSectors = Hdr->LastUsableLBA - MaxUsedLba;
            UINT64  FreeMiB = (FreeSectors * BlockSize) / (1024ULL * 1024ULL);
            SfbAppendFmt (Sb, " | GPT %u/%u | TailFree: LBA %Lu..%Lu (%Lu MiB)",
                          UsedSlots, Hdr->NumberOfPartitionEntries,
                          MaxUsedLba + 1ULL, Hdr->LastUsableLBA, FreeMiB);
          } else {
            SfbAppendFmt (Sb, " | GPT %u/%u | TailFree: 0 MiB",
                          UsedSlots, Hdr->NumberOfPartitionEntries);
          }
        }
      }
      FreePool (GptBuf);
    }
    SfbAppendFmt (Sb, "\n");
  }
  SfbAppendFmt (Sb, "\n");
}

STATIC
VOID
AppendMemorySection (
  IN OUT SFB_STR_BUILDER  *Sb
  )
{
  EFI_STATUS                  Status;
  EFI_RAMPARTITION_PROTOCOL   *RamPart = NULL;
  UINT32                      NumParts = 0;
  RamPartitionEntry           *Parts = NULL;
  UINTN                       Idx;
  UINTN                       MapSize = 0;
  UINTN                       MapKey = 0;
  UINTN                       DescSize = 0;
  UINT32                      DescVer = 0;
  EFI_MEMORY_DESCRIPTOR       *Map = NULL;
  UINT64                      ConvPages = 0;
  UINT64                      RsvdPages = 0;
  UINT64                      RtPages = 0;
  UINTN                       DescCount = 0;

  SfbAppendFmt (Sb, "=== [5] TZ RAM PARTITIONS & UEFI MEMORY MAP ===\n");
  SfbAppendFmt (Sb, "Ramoops @ 0x%08Lx (size 0x%Lx): %a\n",
                SFB_RAMOOPS_BASE_ADDR, SFB_RAMOOPS_SIZE_BYTES,
                SfbDiagIsPhysRangeMapped (SFB_RAMOOPS_BASE_ADDR, SFB_RAMOOPS_SIZE_BYTES)
                  ? "MAPPED" : "NOT MAPPED");

  Status = gBS->LocateProtocol (&gEfiRamPartitionProtocolGuid, NULL, (VOID **)&RamPart);
  if (!EFI_ERROR (Status) && RamPart != NULL && RamPart->GetRamPartitions != NULL) {
    Status = RamPart->GetRamPartitions (RamPart, NULL, &NumParts);
    if (Status == EFI_BUFFER_TOO_SMALL && NumParts > 0 && NumParts <= 64) {
      Parts = AllocateZeroPool (NumParts * sizeof (*Parts));
      if (Parts != NULL) {
        if (!EFI_ERROR (RamPart->GetRamPartitions (RamPart, Parts, &NumParts))) {
          SfbAppendFmt (Sb, "TZ RAM Partitions (%u):\n", NumParts);
          for (Idx = 0; Idx < NumParts; Idx++) {
            SfbAppendFmt (Sb, "  TZ[%02u] Base=0x%012Lx  Len=0x%010Lx (%Lu MiB)\n",
                          (UINT32)Idx, Parts[Idx].Base, Parts[Idx].AvailableLength,
                          Parts[Idx].AvailableLength / (1024ULL * 1024ULL));
          }
        }
        FreePool (Parts);
      }
    }
  }

  Status = gBS->GetMemoryMap (&MapSize, NULL, &MapKey, &DescSize, &DescVer);
  if (Status == EFI_BUFFER_TOO_SMALL && DescSize > 0) {
    MapSize += DescSize * 8;
    Map = AllocatePool (MapSize);
    if (Map != NULL) {
      if (!EFI_ERROR (gBS->GetMemoryMap (&MapSize, Map, &MapKey, &DescSize, &DescVer))) {
        UINTN  Offset;
        SfbAppendFmt (Sb, "UEFI Conventional Memory Regions:\n");
        for (Offset = 0; Offset + DescSize <= MapSize; Offset += DescSize) {
          EFI_MEMORY_DESCRIPTOR  *D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + Offset);
          DescCount++;
          if (D->Type == EfiConventionalMemory) {
            ConvPages += D->NumberOfPages;
            SfbAppendFmt (Sb, "  CONV 0x%012Lx .. 0x%012Lx (%Lu MiB, attr=0x%Lx)\n",
                          D->PhysicalStart,
                          D->PhysicalStart + D->NumberOfPages * EFI_PAGE_SIZE,
                          (D->NumberOfPages * EFI_PAGE_SIZE) / (1024ULL * 1024ULL),
                          D->Attribute);
          } else if (D->Type == EfiReservedMemoryType) {
            RsvdPages += D->NumberOfPages;
          } else if (D->Type == EfiRuntimeServicesCode ||
                     D->Type == EfiRuntimeServicesData) {
            RtPages += D->NumberOfPages;
          }
        }
        SfbAppendFmt (Sb, "MemMap Totals    : Descs=%u  Conv=%Lu MiB  Rsvd=%Lu MiB  Runtime=%Lu KiB\n",
                      (UINT32)DescCount,
                      (ConvPages * EFI_PAGE_SIZE) / (1024ULL * 1024ULL),
                      (RsvdPages * EFI_PAGE_SIZE) / (1024ULL * 1024ULL),
                      (RtPages * EFI_PAGE_SIZE) / 1024ULL);
      }
      FreePool (Map);
    }
  }
}

EFI_STATUS
SfbDiagBuildReport (
  OUT CHAR8  **OutAscii,
  OUT UINTN   *OutSize
  )
{
  SFB_STR_BUILDER  Sb;

  if (OutAscii == NULL || OutSize == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  *OutAscii = NULL;
  *OutSize  = 0;

  Sb.Buf = AllocateZeroPool (SFB_DIAG_BUF_CAP);
  if (Sb.Buf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }
  Sb.Len = 0;
  Sb.Cap = SFB_DIAG_BUF_CAP;

  SfbAppendFmt (&Sb, "SM8975 UEFI Hardware Diagnostic Report (mistyluna&sd nw group)\n");
  SfbAppendFmt (&Sb, "Build            : %a %a\n\n", __DATE__, __TIME__);

  AppendCpuSection (&Sb);
  AppendGopSection (&Sb);
  AppendConfigTablesSection (&Sb);
  AppendUfsSection (&Sb);
  AppendMemorySection (&Sb);

  *OutAscii = Sb.Buf;
  *OutSize  = Sb.Len;
  return EFI_SUCCESS;
}

#endif /* !SFB_MINIMAL_BUILD */
