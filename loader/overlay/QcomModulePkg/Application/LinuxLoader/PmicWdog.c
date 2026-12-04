/**
 * @file PmicWdog.c
 * Optional Qualcomm PMIC PON hardware watchdog disable (validated against
 * vendor PmicDxe PE executable sections) and NVRAM persistence hook slot.
 */

#include "PmicWdog.h"

#include <IndustryStandard/PeImage.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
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

EFI_STATUS
SfbPersistEnsureBootEntry (
  IN EFI_HANDLE  ImageHandle
  )
{
  (VOID)ImageHandle;
#if defined(ENABLE_NVRAM_PERSIST) && (ENABLE_NVRAM_PERSIST == 1)
  /* Reserved for Phase 2 (RPMB/NVRAM BootOrder & BootNext persistence). */
  DEBUG ((EFI_D_INFO, "Persist: ENABLE_NVRAM_PERSIST hook invoked\n"));
#endif
  return EFI_SUCCESS;
}
