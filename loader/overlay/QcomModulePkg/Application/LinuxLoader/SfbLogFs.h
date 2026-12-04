/**
 * @file SfbLogFs.h
 * Locate Qualcomm logfs (\UefiLog_last.txt / \UefiLog0.txt / \UefiLog1.txt),
 * dump up to 64 KiB tail to qmcs:\UEFILOG.DUMP, and show it in the large-font
 * GOP scrollable viewer.
 */

#ifndef __SFB_LOGFS_H__
#define __SFB_LOGFS_H__

#include <Uefi.h>

VOID
SfbRunLogFsViewer (
  IN EFI_HANDLE  ImageHandle
  );

#endif /* __SFB_LOGFS_H__ */
