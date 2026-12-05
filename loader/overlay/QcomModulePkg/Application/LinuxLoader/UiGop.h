/**
 * @file UiGop.h
 * Unified GOP (Graphics Output Protocol) renderer and robust keypad input
 * layer for the SM8975 EFI Loader (mistyluna&sd nw group).
 *
 * Follows Qualcomm EDK2 conventions:
 * - Renders directly via EFI_GRAPHICS_OUTPUT_PROTOCOL Blt() with responsive
 *   8x8 bitmap font scaling so menus remain crisp on high-DPI mobile panels.
 * - Gracefully falls back to gST->ConOut text console if GOP is absent.
 * - Polls both EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL and gST->ConIn using UEFI
 *   Timer events so input never hangs on platforms where WaitForKey fails to
 *   signal, and treats RedMagic Power (ScanCode 0x102) & CR as Confirm.
 */

#ifndef __UI_GOP_H__
#define __UI_GOP_H__

#include <Uefi.h>

#define UI_SIGNATURE_ASCII    "mistyluna&sd nw group"
#define UI_SIGNATURE_WIDE     L"mistyluna&sd nw group"

typedef enum {
  UiKeyNone = 0,
  UiKeyUp,
  UiKeyDown,
  UiKeySelect,
  UiKeyTimeout
} UI_KEY;

typedef enum {
  UiAccentCyan = 0,
  UiAccentGreen,
  UiAccentAmber,
  UiAccentRed
} UI_ACCENT;

typedef struct {
  CONST CHAR16  *Tag;     /* Optional short badge, e.g. L"[FB]" or NULL */
  CONST CHAR16  *Label;   /* Primary item label */
} UI_MENU_ITEM;

/* ---- Input helpers ------------------------------------------------------ */

/**
 * Drain any queued keystrokes from both InputEx and ConIn.
 */
VOID
UiDrainKeys (
  VOID
  );

/**
 * Wait at least SettleMs while discarding trailing/bouncing keystrokes until
 * the keypad has been quiet, then reset both InputEx and ConIn queues.
 */
VOID
UiSettleAndDrainKeys (
  IN UINT32  SettleMs
  );

/**
 * Non-blocking single poll of keypad input. Returns UiKeyNone if idle.
 */
UI_KEY
UiPollKey (
  VOID
  );

/**
 * Wait for a key press using Timer-backed polling.
 * TimeoutMs == 0 waits indefinitely.
 */
UI_KEY
UiWaitForKey (
  IN UINT32  TimeoutMs
  );

/**
 * Silently poll for Volume Down during a boot window without touching GOP
 * or ConOut. Returns TRUE if Volume Down was detected.
 */
BOOLEAN
UiDetectVolDownSilent (
  IN UINT32  TimeoutMs
  );

/* ---- High-level GOP screens --------------------------------------------- */

/**
 * Draw a full-screen card menu with automatic scrolling window, header,
 * footer key hints, and bottom signature.
 */
VOID
UiDrawMenuScreen (
  IN CONST CHAR16        *Title,
  IN CONST CHAR16        *Subtitle OPTIONAL,
  IN CONST UI_MENU_ITEM  *Items,
  IN UINTN                Count,
  IN UINTN                Selected,
  IN CONST CHAR16        *FooterHint OPTIONAL
  );

/**
 * Draw a status / informational screen (e.g. Superfastboot Active, USB MSC
 * Active, Power Action, or modal notice).
 */
VOID
UiDrawStatusScreen (
  IN UI_ACCENT            Accent,
  IN CONST CHAR16        *Title,
  IN CONST CHAR16        *Subtitle OPTIONAL,
  IN CONST CHAR16 *CONST *Lines OPTIONAL,
  IN UINTN                LineCount,
  IN CONST CHAR16        *FooterHint OPTIONAL
  );

/**
 * Show a modal notice screen with an EFI_STATUS code and wait for confirm
 * (or stall if WaitForKey is FALSE).
 */
VOID
UiShowNotice (
  IN CONST CHAR16  *Title,
  IN CONST CHAR16  *Detail OPTIONAL,
  IN EFI_STATUS     Status,
  IN BOOLEAN        WaitForKey
  );

/**
 * Interactive scrollable text viewer (Vol+/Vol- scroll, Power to exit).
 */
VOID
UiShowTextViewer (
  IN CONST CHAR16        *Title,
  IN CONST CHAR16        *Subtitle OPTIONAL,
  IN CONST CHAR16 *CONST *Lines,
  IN UINTN                LineCount
  );

/**
 * Run a simple choice menu and return the chosen index, or -1 if the caller
 * included a trailing "Back" item (when WithBack == TRUE and Back is chosen).
 */
INTN
UiRunChoiceMenu (
  IN CONST CHAR16        *Title,
  IN CONST CHAR16        *Subtitle OPTIONAL,
  IN CONST UI_MENU_ITEM  *Items,
  IN UINTN                Count,
  IN UINTN                InitialCursor,
  IN BOOLEAN              WithBack
  );

#endif /* __UI_GOP_H__ */
