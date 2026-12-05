/**
 * @file SfbHwDiag.h
 * Shared SM8975/Qcom UEFI hardware diagnostics, raw UFS LUN lookup, partition
 * table hot-refresh, and ramoops crash-log reader for Superfastboot and the
 * unified BootMenu UI.
 */

#ifndef __SFB_HW_DIAG_H__
#define __SFB_HW_DIAG_H__

#include <Uefi.h>
#include <Protocol/BlockIo.h>

/* RedMagic SM8975 (NX819J) reserved ramoops region from device tree
 * (/reserved-memory/ramoops@D7D00000, console-size = 0x200000). */
#define SFB_RAMOOPS_BASE_ADDR   0xD7D00000ULL
#define SFB_RAMOOPS_SIZE_BYTES  0x00200000ULL

/* Protective MBR (LBA 0) + Primary GPT Header (LBA 1) + GPT Entries (LBA 2..5)
 * on 4 KiB-sector UFS LUNs = 6 sectors = 24 KiB. */
#define SFB_GPT_PRIMARY_SECTORS 6ULL

/**
 * Locate the whole-disk (non-logical-partition) BlockIo protocol for a UFS LUN
 * by walking up from any enumerated partition handle in Ptable[Lun].
 */
EFI_STATUS
SfbDiagGetLunBlockIo (
  IN  UINT32                  Lun,
  OUT EFI_BLOCK_IO_PROTOCOL  **BlkIo,
  OUT EFI_HANDLE             *LunHandle OPTIONAL
  );

/**
 * Hot-refresh platform storage: signal gBlockIoRefreshGuid, reconnect whole
 * UFS LUN controllers so PartitionDxe / FAT / EXT4 pick up GPT modifications,
 * and re-run EnumeratePartitions() + UpdatePartitionEntries().
 */
EFI_STATUS
SfbDiagRefreshPartitions (
  VOID
  );

/**
 * Validate whether [BaseAddr, BaseAddr + Length) is covered by the live UEFI
 * memory map before performing a direct physical read.
 */
BOOLEAN
SfbDiagIsPhysRangeMapped (
  IN UINT64  BaseAddr,
  IN UINT64  Length
  );

/**
 * Safely read [Offset, Offset + Length) from the ramoops crash buffer at
 * SFB_RAMOOPS_BASE_ADDR. Returns EFI_NO_MAPPING if the range is not mapped in
 * the UEFI memory map.
 */
EFI_STATUS
SfbDiagReadRamoops (
  IN  UINT64  Offset,
  IN  UINTN   Length,
  OUT VOID    *Buffer,
  OUT UINTN   *OutBytes
  );

/**
 * Build a plain-ASCII SM8975 UEFI hardware diagnostic report covering:
 *   - CurrentEL, MIDR_EL1, MPIDR_EL1, CNTFRQ_EL0
 *   - ID_AA64MMFR0_EL1 (explicit 4K / 16K / 64K page granule decode)
 *   - ID_AA64PFR0_EL1, ID_AA64PFR1_EL1, ID_AA64ISAR1_EL1
 *   - GOP FrameBufferBase / Size / Resolution / Stride / PixelFormat
 *   - EFI_CONFIGURATION_TABLE entries (ACPI / SMBIOS / FDT detection)
 *   - UFS LUN geometry + GPT slot usage + unallocated tail space
 *   - TZ RAM partitions + UEFI GetMemoryMap summary
 *
 * Caller frees *OutAscii via FreePool().
 */
EFI_STATUS
SfbDiagBuildReport (
  OUT CHAR8  **OutAscii,
  OUT UINTN   *OutSize
  );

#endif /* __SFB_HW_DIAG_H__ */
