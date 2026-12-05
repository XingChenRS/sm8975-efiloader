/**
 * @file PmicWdog.c
 * Optional Qualcomm PMIC PON hardware watchdog disable (validated against
 * vendor PmicDxe PE executable sections) and standard UEFI BootOrder /
 * BootNext self-maintenance.
 */

#include "PmicWdog.h"

#include <Guid/GlobalVariable.h>
#include <IndustryStandard/PeImage.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/LoadedImage.h>

#if defined(ENABLE_PMIC_WDOG_DISABLE) && (ENABLE_PMIC_WDOG_DISABLE == 1)

/* Qualcomm EFI_QCOM_PMIC_PWRON_PROTOCOL_GUID */
STATIC CONST EFI_GUID mQcomPmicPwrOnProtocolGuid = {
  0x81d1675c, 0x86f6, 0x48df,
  { 0xbd, 0x95, 0x9a, 0x6e, 0x4f, 0x09, 0x25, 0xc3 }
};

typedef struct {
  UINT64  Revision;
  UINT64  Functions[18];
} QCOM_PMIC_PWRON_RAW;

typedef EFI_STATUS (EFIAPI *PMIC_WDOG_ENABLE_FN)(UINT32 PmicIndex, UINT8 Enable);

#define PON_FUNC_ENABLE  15   /* +0x80 */
#define PON_FUNC_PET     16   /* +0x88 */
#define PON_FUNC_STATUS  17   /* +0x90 */

STATIC
BOOLEAN
IsExecAddressInImage (
  IN EFI_PHYSICAL_ADDRESS  ImageBase,
  IN EFI_PHYSICAL_ADDRESS  Address
  )
{
  EFI_IMAGE_DOS_HEADER      *Dos;
  EFI_IMAGE_NT_HEADERS64    *Nt;
  EFI_IMAGE_SECTION_HEADER  *Sec;
  UINTN                     Idx;

  if ((Address & 0x3ULL) != 0) {
    return FALSE;
  }

  Dos = (EFI_IMAGE_DOS_HEADER *)(UINTN)ImageBase;
  if (Dos->e_magic != EFI_IMAGE_DOS_SIGNATURE) {
    return FALSE;
  }

  Nt = (EFI_IMAGE_NT_HEADERS64 *)((UINT8 *)Dos + Dos->e_lfanew);
  if (Nt->Signature != EFI_IMAGE_NT_SIGNATURE) {
    return FALSE;
  }

  Sec = (EFI_IMAGE_SECTION_HEADER *)(
          (UINT8 *)&Nt->OptionalHeader + Nt->FileHeader.SizeOfOptionalHeader
          );
  for (Idx = 0; Idx < Nt->FileHeader.NumberOfSections; Idx++) {
    UINT64  Start;
    UINT64  Size;

    if ((Sec[Idx].Characteristics & EFI_IMAGE_SCN_MEM_EXECUTE) == 0) {
      continue;
    }
    Start = ImageBase + Sec[Idx].VirtualAddress;
    Size  = Sec[Idx].Misc.VirtualSize;
    if (Size == 0) {
      Size = Sec[Idx].SizeOfRawData;
    }
    if (Address >= Start && Address < Start + Size) {
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
EFI_STATUS
FindOwningImageBase (
  IN  EFI_PHYSICAL_ADDRESS  Address,
  OUT EFI_PHYSICAL_ADDRESS  *ImageBase
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                 *Handles = NULL;
  UINTN                      Count = 0;
  UINTN                      Idx;
  EFI_LOADED_IMAGE_PROTOCOL  *Li;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiLoadedImageProtocolGuid,
                                    NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || Handles == NULL) {
    return Status;
  }

  Status = EFI_NOT_FOUND;
  for (Idx = 0; Idx < Count; Idx++) {
    Li = NULL;
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[Idx],
                                         &gEfiLoadedImageProtocolGuid,
                                         (VOID **)&Li)) &&
        Li != NULL) {
      EFI_PHYSICAL_ADDRESS  Base = (EFI_PHYSICAL_ADDRESS)(UINTN)Li->ImageBase;
      if (Address >= Base && Address < Base + Li->ImageSize) {
        *ImageBase = Base;
        Status = EFI_SUCCESS;
        break;
      }
    }
  }

  FreePool (Handles);
  return Status;
}

EFI_STATUS
SfbDisablePmicWatchdog (
  VOID
  )
{
  QCOM_PMIC_PWRON_RAW   *Proto = NULL;
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  ImageBase = 0;
  UINT64                EnableFn;
  UINT64                PetFn;
  UINT64                StatusFn;

  Status = gBS->LocateProtocol ((EFI_GUID *)&mQcomPmicPwrOnProtocolGuid, NULL,
                                (VOID **)&Proto);
  if (EFI_ERROR (Status) || Proto == NULL) {
    DEBUG ((EFI_D_INFO, "PmicWdog: PON protocol absent (%r)\n", Status));
    return Status;
  }

  EnableFn = Proto->Functions[PON_FUNC_ENABLE];
  PetFn    = Proto->Functions[PON_FUNC_PET];
  StatusFn = Proto->Functions[PON_FUNC_STATUS];

  if (EnableFn == 0 || PetFn == 0 || StatusFn == 0 ||
      ((EnableFn | PetFn | StatusFn) & 0x3ULL) != 0) {
    DEBUG ((EFI_D_WARN, "PmicWdog: private wdog entries unavailable\n"));
    return EFI_UNSUPPORTED;
  }

  Status = FindOwningImageBase ((EFI_PHYSICAL_ADDRESS)(UINTN)Proto, &ImageBase);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_WARN, "PmicWdog: PmicDxe image not found (%r)\n", Status));
    return Status;
  }

  if (!IsExecAddressInImage (ImageBase, EnableFn) ||
      !IsExecAddressInImage (ImageBase, PetFn) ||
      !IsExecAddressInImage (ImageBase, StatusFn)) {
    DEBUG ((EFI_D_WARN, "PmicWdog: wdog pointers outside PmicDxe .text\n"));
    return EFI_UNSUPPORTED;
  }

  Status = ((PMIC_WDOG_ENABLE_FN)(UINTN)EnableFn)(0, 0);
  DEBUG ((EFI_D_INFO, "PmicWdog: disable -> %r\n", Status));
  return Status;
}

#else

EFI_STATUS
SfbDisablePmicWatchdog (
  VOID
  )
{
  return EFI_SUCCESS;
}

#endif /* ENABLE_PMIC_WDOG_DISABLE */

#if defined(ENABLE_NVRAM_PERSIST) && (ENABLE_NVRAM_PERSIST == 1)

#define DEFAULT_BOOT_INDEX       0x7777U
#define SELF_LOADER_FILE_PATH    L"\\EFI\\Boot\\BootMenu.efi"
#define NV_BOOT_VAR_ATTRS        (EFI_VARIABLE_NON_VOLATILE | \
                                  EFI_VARIABLE_BOOTSERVICE_ACCESS | \
                                  EFI_VARIABLE_RUNTIME_ACCESS)

STATIC
BOOLEAN
StriEq16 (
  IN CONST CHAR16  *A,
  IN CONST CHAR16  *B
  )
{
  while (*A != L'\0' && *B != L'\0') {
    CHAR16  Ca = *A;
    CHAR16  Cb = *B;
    if (Ca >= L'a' && Ca <= L'z') {
      Ca = (CHAR16)(Ca - (L'a' - L'A'));
    }
    if (Cb >= L'a' && Cb <= L'z') {
      Cb = (CHAR16)(Cb - (L'a' - L'A'));
    }
    if (Ca != Cb) {
      return FALSE;
    }
    A++;
    B++;
  }
  return (*A == L'\0' && *B == L'\0');
}

STATIC
EFI_STATUS
ReadGlobalVar (
  IN  CONST CHAR16  *Name,
  OUT VOID          **Data,
  OUT UINTN         *DataSize
  )
{
  EFI_STATUS  Status;
  UINTN       Size = 0;
  VOID        *Buf;

  *Data = NULL;
  *DataSize = 0;

  Status = gRT->GetVariable ((CHAR16 *)Name, &gEfiGlobalVariableGuid, NULL, &Size, NULL);
  if (Status != EFI_BUFFER_TOO_SMALL || Size == 0 || Size > 0x10000) {
    return Status;
  }

  Buf = AllocatePool (Size);
  if (Buf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = gRT->GetVariable ((CHAR16 *)Name, &gEfiGlobalVariableGuid, NULL, &Size, Buf);
  if (EFI_ERROR (Status)) {
    FreePool (Buf);
    return Status;
  }

  *Data = Buf;
  *DataSize = Size;
  return EFI_SUCCESS;
}

STATIC
BOOLEAN
BootOptionMatchesSelf (
  IN CONST UINT8               *Opt,
  IN UINTN                     OptSize,
  IN EFI_DEVICE_PATH_PROTOCOL  *SelfDp,
  IN UINTN                     SelfDpSize
  )
{
  UINT16  FpLen;
  UINTN   Off;
  UINTN   FpEnd;
  UINTN   Pos;

  if (Opt == NULL || OptSize < 8) {
    return FALSE;
  }

  FpLen = (UINT16)(Opt[4] | ((UINT16)Opt[5] << 8));
  Off = 6;
  while (Off + 2 <= OptSize) {
    if (Opt[Off] == 0 && Opt[Off + 1] == 0) {
      Off += 2;
      break;
    }
    Off += 2;
  }

  if (Off + FpLen > OptSize || FpLen < 4) {
    return FALSE;
  }

  if (SelfDp != NULL && SelfDpSize == FpLen &&
      CompareMem (Opt + Off, SelfDp, FpLen) == 0) {
    return TRUE;
  }

  FpEnd = Off + FpLen;
  Pos = Off;
  while (Pos + 4 <= FpEnd) {
    UINT8   Type    = Opt[Pos];
    UINT8   SubType = Opt[Pos + 1];
    UINT16  NodeLen = (UINT16)(Opt[Pos + 2] | ((UINT16)Opt[Pos + 3] << 8));

    if (NodeLen < 4 || Pos + NodeLen > FpEnd) {
      break;
    }
    if (Type == END_DEVICE_PATH_TYPE && SubType == END_ENTIRE_DEVICE_PATH_SUBTYPE) {
      break;
    }
    if (Type == MEDIA_DEVICE_PATH && SubType == MEDIA_FILEPATH_DP && NodeLen >= 6) {
      UINTN   CharCount = (NodeLen - 4) / sizeof (CHAR16);
      CHAR16  PathBuf[128];
      UINTN   CopyChars = (CharCount < ARRAY_SIZE (PathBuf) - 1) ? CharCount : (ARRAY_SIZE (PathBuf) - 1);

      CopyMem (PathBuf, Opt + Pos + 4, CopyChars * sizeof (CHAR16));
      PathBuf[CopyChars] = L'\0';
      if (StriEq16 (PathBuf, SELF_LOADER_FILE_PATH)) {
        return TRUE;
      }
    }
    Pos += NodeLen;
  }

  return FALSE;
}

STATIC
EFI_STATUS
CreateDefaultBootOption (
  IN UINT16  BootIndex
  )
{
  STATIC CONST CHAR16  Desc[] = L"BootMenu";
  STATIC CONST CHAR16  Path[] = SELF_LOADER_FILE_PATH;
  UINTN                PathBytes = sizeof (Path);
  UINT16               NodeLen   = (UINT16)(4 + PathBytes);
  UINT16               DpLen     = (UINT16)(NodeLen + 4);
  UINTN                TotalLen  = 4 + 2 + sizeof (Desc) + DpLen;
  UINT8                *Buf;
  UINTN                Pos = 0;
  CHAR16               VarName[16];
  EFI_STATUS           Status;

  Buf = AllocateZeroPool (TotalLen);
  if (Buf == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  /* Attributes = LOAD_OPTION_ACTIVE (0x00000001) */
  Buf[Pos++] = 0x01;
  Buf[Pos++] = 0x00;
  Buf[Pos++] = 0x00;
  Buf[Pos++] = 0x00;

  /* FilePathListLength */
  Buf[Pos++] = (UINT8)(DpLen & 0xFF);
  Buf[Pos++] = (UINT8)((DpLen >> 8) & 0xFF);

  /* Description */
  CopyMem (Buf + Pos, Desc, sizeof (Desc));
  Pos += sizeof (Desc);

  /* Short-form MEDIA_FILEPATH_DP node */
  Buf[Pos++] = MEDIA_DEVICE_PATH;
  Buf[Pos++] = MEDIA_FILEPATH_DP;
  Buf[Pos++] = (UINT8)(NodeLen & 0xFF);
  Buf[Pos++] = (UINT8)((NodeLen >> 8) & 0xFF);
  CopyMem (Buf + Pos, Path, PathBytes);
  Pos += PathBytes;

  /* END_ENTIRE_DEVICE_PATH */
  Buf[Pos++] = END_DEVICE_PATH_TYPE;
  Buf[Pos++] = END_ENTIRE_DEVICE_PATH_SUBTYPE;
  Buf[Pos++] = 0x04;
  Buf[Pos++] = 0x00;

  UnicodeSPrint (VarName, sizeof (VarName), L"Boot%04X", (UINT32)BootIndex);
  Status = gRT->SetVariable (VarName, &gEfiGlobalVariableGuid,
                             NV_BOOT_VAR_ATTRS, TotalLen, Buf);
  FreePool (Buf);
  return Status;
}

EFI_STATUS
SfbPersistEnsureBootEntry (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS                 Status;
  EFI_LOADED_IMAGE_PROTOCOL  *Li = NULL;
  EFI_DEVICE_PATH_PROTOCOL   *SelfDp = NULL;
  UINTN                      SelfDpSize = 0;
  UINT16                     *Order = NULL;
  UINTN                      OrderSize = 0;
  UINTN                      OrderCount = 0;
  UINT16                     BootIndex = 0;
  BOOLEAN                    Found = FALSE;
  UINTN                      Idx;
  CHAR16                     VarName[16];
  VOID                       *OptData = NULL;
  UINTN                      OptSize = 0;

  if (!EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid,
                                       (VOID **)&Li)) &&
      Li != NULL && Li->FilePath != NULL) {
    SelfDp = Li->FilePath;
    SelfDpSize = GetDevicePathSize (SelfDp);
  }

  /* 1. Read existing BootOrder and search for a matching Boot#### entry. */
  if (!EFI_ERROR (ReadGlobalVar (L"BootOrder", (VOID **)&Order, &OrderSize)) &&
      Order != NULL && (OrderSize & 1U) == 0) {
    OrderCount = OrderSize / sizeof (UINT16);
    for (Idx = 0; Idx < OrderCount; Idx++) {
      UnicodeSPrint (VarName, sizeof (VarName), L"Boot%04X", (UINT32)Order[Idx]);
      if (!EFI_ERROR (ReadGlobalVar (VarName, &OptData, &OptSize))) {
        if (BootOptionMatchesSelf ((CONST UINT8 *)OptData, OptSize, SelfDp, SelfDpSize)) {
          BootIndex = Order[Idx];
          Found = TRUE;
        }
        FreePool (OptData);
        OptData = NULL;
        if (Found) {
          break;
        }
      }
    }
  }

  /* 2. Check Boot7777 directly if not yet in BootOrder. */
  if (!Found) {
    UnicodeSPrint (VarName, sizeof (VarName), L"Boot%04X", DEFAULT_BOOT_INDEX);
    if (!EFI_ERROR (ReadGlobalVar (VarName, &OptData, &OptSize))) {
      if (BootOptionMatchesSelf ((CONST UINT8 *)OptData, OptSize, SelfDp, SelfDpSize)) {
        BootIndex = (UINT16)DEFAULT_BOOT_INDEX;
        Found = TRUE;
      }
      FreePool (OptData);
      OptData = NULL;
    }
  }

  /* 3. Recreate Boot7777 if firmware/OTA removed it. */
  if (!Found) {
    Status = CreateDefaultBootOption ((UINT16)DEFAULT_BOOT_INDEX);
    if (EFI_ERROR (Status)) {
      DEBUG ((EFI_D_WARN, "BootOrder: create Boot7777 failed (%r)\n", Status));
      if (Order != NULL) {
        FreePool (Order);
      }
      return Status;
    }
    BootIndex = (UINT16)DEFAULT_BOOT_INDEX;
  }

  /* 4. Ensure BootIndex is first in BootOrder (only write when reordered). */
  {
    BOOLEAN  NeedOrderWrite = (OrderCount == 0 || Order[0] != BootIndex);
    for (Idx = 1; Idx < OrderCount && !NeedOrderWrite; Idx++) {
      if (Order[Idx] == BootIndex) {
        NeedOrderWrite = TRUE;
      }
    }

    if (NeedOrderWrite) {
      UINT16  *NewOrder = AllocatePool ((OrderCount + 1) * sizeof (UINT16));
      if (NewOrder != NULL) {
        UINTN  OutCount = 0;
        NewOrder[OutCount++] = BootIndex;
        for (Idx = 0; Idx < OrderCount; Idx++) {
          if (Order[Idx] != BootIndex) {
            NewOrder[OutCount++] = Order[Idx];
          }
        }
        Status = gRT->SetVariable (L"BootOrder", &gEfiGlobalVariableGuid,
                                   NV_BOOT_VAR_ATTRS,
                                   OutCount * sizeof (UINT16), NewOrder);
        if (EFI_ERROR (Status)) {
          DEBUG ((EFI_D_WARN, "BootOrder: update failed (%r)\n", Status));
        }
        FreePool (NewOrder);
      }
    }
  }

  if (Order != NULL) {
    FreePool (Order);
  }

  /* 5. Set BootNext = BootIndex so next boot takes precedence even if OEM
   *    PlatformBootManager re-prepends OS Loader App to BootOrder[0]. */
  Status = gRT->SetVariable (L"BootNext", &gEfiGlobalVariableGuid,
                             NV_BOOT_VAR_ATTRS, sizeof (BootIndex), &BootIndex);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_WARN, "BootNext: set Boot%04X failed (%r)\n",
            (UINT32)BootIndex, Status));
  }

  return Status;
}

#else

EFI_STATUS
SfbPersistEnsureBootEntry (
  IN EFI_HANDLE  ImageHandle
  )
{
  (VOID)ImageHandle;
  return EFI_SUCCESS;
}

#endif /* ENABLE_NVRAM_PERSIST */
