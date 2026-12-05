/**
 * @file UiGop.c
 * Unified GOP (Graphics Output Protocol) renderer and keypad input driver.
 * Signature: mistyluna&sd nw group
 */

#include "UiGop.h"
#include "UiFont8x8.h"

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextInEx.h>

/* Vendor keypad scan codes on Qualcomm/RedMagic/vivo handsets */
#ifndef SCAN_PAGE_UP
#define SCAN_PAGE_UP      0x0009
#endif
#ifndef SCAN_PAGE_DOWN
#define SCAN_PAGE_DOWN    0x000A
#endif
#ifndef SCAN_SUSPEND
#define SCAN_SUSPEND      0x0102
#endif
#define UI_SCAN_VOL_UP    0x0104
#define UI_SCAN_VOL_DOWN  0x0105

#define UI_POLL_MS        40
#define UI_MAX_LINE_CHARS 160

/* ---- Palette (BGRA layout in EFI_GRAPHICS_OUTPUT_BLT_PIXEL) ------------- */

STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL mColBg         = { 0x20, 0x11, 0x0B, 0x00 }; /* #0B1120 */
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL mColSurface    = { 0x33, 0x20, 0x16, 0x00 }; /* #162033 */
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL mColBorder     = { 0x4D, 0x34, 0x24, 0x00 }; /* #24344D */
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL mColSelected   = { 0xC7, 0x84, 0x02, 0x00 }; /* #0284C7 */
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL mColSelStrip   = { 0xF8, 0xBD, 0x38, 0x00 }; /* #38BDF8 */
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL mColCyan       = { 0xD8, 0xB4, 0x00, 0x00 }; /* #00B4D8 */
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL mColGreen      = { 0x80, 0xDE, 0x4A, 0x00 }; /* #4ADE80 */
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL mColAmber      = { 0x24, 0xBF, 0xFB, 0x00 }; /* #FBBF24 */
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL mColRed        = { 0x71, 0x71, 0xF8, 0x00 }; /* #F87171 */
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL mColWhite      = { 0xFC, 0xFA, 0xF8, 0x00 }; /* #F8FAFC */
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL mColMuted      = { 0xB8, 0xA3, 0x94, 0x00 }; /* #94A3B8 */

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL       *mGop     = NULL;
STATIC EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *mInputEx = NULL;
STATIC BOOLEAN                             mInputExChecked = FALSE;

/* ---- Utility math ------------------------------------------------------- */

STATIC
UINTN
UiClamp (
  IN UINTN  Val,
  IN UINTN  Lo,
  IN UINTN  Hi
  )
{
  if (Val < Lo) {
    return Lo;
  }
  if (Val > Hi) {
    return Hi;
  }
  return Val;
}

STATIC
EFI_GRAPHICS_OUTPUT_BLT_PIXEL
UiAccentColor (
  IN UI_ACCENT  Accent
  )
{
  switch (Accent) {
  case UiAccentGreen:
    return mColGreen;
  case UiAccentAmber:
    return mColAmber;
  case UiAccentRed:
    return mColRed;
  case UiAccentCyan:
  default:
    return mColCyan;
  }
}

/* ---- Input layer -------------------------------------------------------- */

STATIC
EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL *
UiGetInputEx (
  VOID
  )
{
  EFI_STATUS  Status;

  if (mInputExChecked) {
    return mInputEx;
  }
  mInputExChecked = TRUE;
  if (gST == NULL || gST->ConsoleInHandle == NULL) {
    return NULL;
  }
  Status = gBS->HandleProtocol (
                  gST->ConsoleInHandle,
                  &gEfiSimpleTextInputExProtocolGuid,
                  (VOID **)&mInputEx
                  );
  if (EFI_ERROR (Status)) {
    mInputEx = NULL;
  }
  return mInputEx;
}

STATIC
UI_KEY
UiClassifyKey (
  IN EFI_INPUT_KEY  Key
  )
{
  if (Key.ScanCode == SCAN_UP ||
      Key.ScanCode == SCAN_PAGE_UP ||
      Key.ScanCode == UI_SCAN_VOL_UP) {
    return UiKeyUp;
  }
  if (Key.ScanCode == SCAN_DOWN ||
      Key.ScanCode == SCAN_PAGE_DOWN ||
      Key.ScanCode == UI_SCAN_VOL_DOWN) {
    return UiKeyDown;
  }
  if (Key.ScanCode == SCAN_SUSPEND ||
      Key.UnicodeChar == CHAR_CARRIAGE_RETURN ||
      Key.UnicodeChar == CHAR_LINEFEED ||
      Key.UnicodeChar == L' ' ||
      Key.ScanCode != SCAN_NULL ||
      Key.UnicodeChar != CHAR_NULL) {
    return UiKeySelect;
  }
  return UiKeyNone;
}

UI_KEY
UiPollKey (
  VOID
  )
{
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *InputEx;
  EFI_KEY_DATA                        KeyData;
  EFI_INPUT_KEY                       Key;
  EFI_STATUS                          Status;

  InputEx = UiGetInputEx ();
  if (InputEx != NULL) {
    ZeroMem (&KeyData, sizeof (KeyData));
    Status = InputEx->ReadKeyStrokeEx (InputEx, &KeyData);
    if (!EFI_ERROR (Status)) {
      return UiClassifyKey (KeyData.Key);
    }
  }

  if (gST != NULL && gST->ConIn != NULL) {
    ZeroMem (&Key, sizeof (Key));
    Status = gST->ConIn->ReadKeyStroke (gST->ConIn, &Key);
    if (!EFI_ERROR (Status)) {
      return UiClassifyKey (Key);
    }
  }

  return UiKeyNone;
}

VOID
UiDrainKeys (
  VOID
  )
{
  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *InputEx;
  UINTN                              Guard = 0;

  InputEx = UiGetInputEx ();
  while (Guard < 64 && UiPollKey () != UiKeyNone) {
    Guard++;
  }
  if (InputEx != NULL) {
    (VOID)InputEx->Reset (InputEx, FALSE);
  }
  if (gST != NULL && gST->ConIn != NULL) {
    (VOID)gST->ConIn->Reset (gST->ConIn, FALSE);
  }
}

VOID
UiSettleAndDrainKeys (
  IN UINT32  SettleMs
  )
{
  UINT32  Elapsed = 0;
  UINT32  QuietMs = 0;
  UINT32  MaxMs;

  MaxMs = SettleMs + 300;
  UiDrainKeys ();

  while (Elapsed < MaxMs) {
    BOOLEAN  SawKey = FALSE;
    UINTN    Burst = 0;

    while (Burst < 16 && UiPollKey () != UiKeyNone) {
      SawKey = TRUE;
      Burst++;
    }
    if (SawKey) {
      QuietMs = 0;
    } else {
      QuietMs += 20;
    }
    if (Elapsed >= SettleMs && QuietMs >= 80) {
      break;
    }
    gBS->Stall (20 * 1000);
    Elapsed += 20;
  }

  UiDrainKeys ();
}

STATIC
VOID
UiWaitTick (
  IN EFI_EVENT  TimerEvent OPTIONAL,
  IN UINT32     Ms
  )
{
  UINTN  Idx;

  if (TimerEvent != NULL) {
    if (!EFI_ERROR (gBS->WaitForEvent (1, &TimerEvent, &Idx))) {
      return;
    }
  }
  gBS->Stall ((UINTN)Ms * 1000);
}

UI_KEY
UiWaitForKey (
  IN UINT32  TimeoutMs
  )
{
  EFI_EVENT  Timer = NULL;
  EFI_STATUS Status;
  UINT32     Elapsed = 0;
  UI_KEY     Key;

  Status = gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, NULL, NULL, &Timer);
  if (!EFI_ERROR (Status) && Timer != NULL) {
    Status = gBS->SetTimer (Timer, TimerPeriodic, (UINT64)UI_POLL_MS * 10000ULL);
    if (EFI_ERROR (Status)) {
      gBS->CloseEvent (Timer);
      Timer = NULL;
    }
  } else {
    Timer = NULL;
  }

  while (TRUE) {
    Key = UiPollKey ();
    if (Key != UiKeyNone) {
      break;
    }
    if (TimeoutMs != 0 && Elapsed >= TimeoutMs) {
      Key = UiKeyTimeout;
      break;
    }
    UiWaitTick (Timer, UI_POLL_MS);
    Elapsed += UI_POLL_MS;
  }

  if (Timer != NULL) {
    gBS->CloseEvent (Timer);
  }

  return Key;
}

BOOLEAN
UiDetectVolDownSilent (
  IN UINT32  TimeoutMs
  )
{
  EFI_EVENT  Timer = NULL;
  EFI_STATUS Status;
  UINT32     Elapsed = 0;
  BOOLEAN    Detected = FALSE;
  UI_KEY     Key;

  Status = gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, NULL, NULL, &Timer);
  if (!EFI_ERROR (Status) && Timer != NULL) {
    Status = gBS->SetTimer (Timer, TimerPeriodic, (UINT64)UI_POLL_MS * 10000ULL);
    if (EFI_ERROR (Status)) {
      gBS->CloseEvent (Timer);
      Timer = NULL;
    }
  } else {
    Timer = NULL;
  }

  while (Elapsed < TimeoutMs) {
    Key = UiPollKey ();
    if (Key == UiKeyDown) {
      Detected = TRUE;
      break;
    }
    UiWaitTick (Timer, UI_POLL_MS);
    Elapsed += UI_POLL_MS;
  }

  if (Timer != NULL) {
    gBS->CloseEvent (Timer);
  }

  return Detected;
}

/* ---- GOP low-level primitives ------------------------------------------- */

STATIC
EFI_GRAPHICS_OUTPUT_PROTOCOL *
UiGetGop (
  OUT UINTN  *Width,
  OUT UINTN  *Height
  )
{
  EFI_STATUS  Status;

  if (mGop == NULL) {
    Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL,
                                  (VOID **)&mGop);
    if (EFI_ERROR (Status)) {
      mGop = NULL;
    }
  }
  if (mGop == NULL || mGop->Mode == NULL || mGop->Mode->Info == NULL) {
    return NULL;
  }

  *Width  = (UINTN)mGop->Mode->Info->HorizontalResolution;
  *Height = (UINTN)mGop->Mode->Info->VerticalResolution;
  if (*Width < 320 || *Height < 320) {
    return NULL;
  }
  return mGop;
}

STATIC
VOID
UiFillRect (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Color,
  IN UINTN                          X,
  IN UINTN                          Y,
  IN UINTN                          W,
  IN UINTN                          H
  )
{
  if (W == 0 || H == 0) {
    return;
  }
  (VOID)Gop->Blt (
               Gop,
               &Color,
               EfiBltVideoFill,
               0,
               0,
               X,
               Y,
               W,
               H,
               0
               );
}

STATIC
VOID
UiDrawTextWide (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop,
  IN CONST CHAR16                  *Text,
  IN UINTN                          XPos,
  IN UINTN                          YPos,
  IN UINTN                          Scale,
  IN BOOLEAN                        Centered,
  IN UINTN                          MaxWidth,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Fg,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Bg
  )
{
  UINTN                          Len;
  UINTN                          MaxChars;
  UINTN                          DrawChars;
  UINTN                          ImgW;
  UINTN                          ImgH;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *Buf;
  UINTN                          Idx;
  UINTN                          Row;
  UINTN                          Col;
  UINTN                          Dy;
  UINTN                          Dx;
  UINTN                          DestX;

  if (Text == NULL || Scale == 0 || MaxWidth < 8 * Scale) {
    return;
  }

  Len = StrLen (Text);
  if (Len == 0) {
    return;
  }

  MaxChars  = MaxWidth / (8 * Scale);
  DrawChars = (Len > MaxChars) ? MaxChars : Len;
  ImgW      = DrawChars * 8 * Scale;
  ImgH      = 8 * Scale;

  Buf = AllocatePool (ImgW * ImgH * sizeof (*Buf));
  if (Buf == NULL) {
    return;
  }

  for (Idx = 0; Idx < ImgW * ImgH; Idx++) {
    Buf[Idx] = Bg;
  }

  for (Idx = 0; Idx < DrawChars; Idx++) {
    CHAR16       Ch = Text[Idx];
    CONST UINT8  *Glyph;

    if (Len > MaxChars && Idx + 3 >= DrawChars && DrawChars >= 4) {
      Ch = L'.';
    }
    if (Ch < UI_FONT_FIRST_CHAR || Ch > UI_FONT_LAST_CHAR) {
      Ch = L'?';
    }
    Glyph = gUiFont8x8[Ch - UI_FONT_FIRST_CHAR];

    for (Row = 0; Row < 8; Row++) {
      UINT8  Bits = Glyph[Row];
      if (Bits == 0) {
        continue;
      }
      for (Col = 0; Col < 8; Col++) {
        UINTN  BaseX;
        if (((Bits >> Col) & 1U) == 0) {
          continue;
        }
        BaseX = (Idx * 8 + Col) * Scale;
        for (Dy = 0; Dy < Scale; Dy++) {
          EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *Dst = &Buf[(Row * Scale + Dy) * ImgW + BaseX];
          for (Dx = 0; Dx < Scale; Dx++) {
            Dst[Dx] = Fg;
          }
        }
      }
    }
  }

  DestX = Centered ? ((XPos > ImgW / 2) ? (XPos - ImgW / 2) : 0) : XPos;

  (VOID)Gop->Blt (
               Gop,
               Buf,
               EfiBltBufferToVideo,
               0,
               0,
               DestX,
               YPos,
               ImgW,
               ImgH,
               ImgW * sizeof (*Buf)
               );
  FreePool (Buf);
}

/* ---- Common header / footer chrome -------------------------------------- */

STATIC
VOID
UiDrawChrome (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop,
  IN  UINTN                          W,
  IN  UINTN                          H,
  IN  UI_ACCENT                      Accent,
  IN  CONST CHAR16                  *Title,
  IN  CONST CHAR16                  *Subtitle OPTIONAL,
  IN  CONST CHAR16                  *FooterHint OPTIONAL,
  OUT UINTN                         *BodyTop,
  OUT UINTN                         *BodyBottom
  )
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  AccCol = UiAccentColor (Accent);
  UINTN                          MarginX = UiClamp (W / 18, 24, 80);
  UINTN                          BarH    = UiClamp (H / 160, 8, 16);
  UINTN                          TitleScale;
  UINTN                          SubScale;
  UINTN                          FootScale;
  UINTN                          SigScale;
  UINTN                          Y;
  UINTN                          FooterTop;
  UINTN                          TitleLen;

  UiFillRect (Gop, mColBg, 0, 0, W, H);
  UiFillRect (Gop, AccCol, 0, 0, W, BarH);

  /* Header */
  Y = BarH + UiClamp (H / 38, 24, 64);
  TitleLen = (Title != NULL && Title[0] != L'\0') ? StrLen (Title) : 1;
  TitleScale = UiClamp ((W - 2 * MarginX) / (TitleLen * 8), 3, 7);
  if (TitleScale > H / 360) {
    TitleScale = UiClamp (H / 360, 3, 6);
  }
  UiDrawTextWide (Gop, (Title != NULL) ? Title : L"SM8975 LOADER",
                  W / 2, Y, TitleScale, TRUE, W - 2 * MarginX, mColWhite, mColBg);
  Y += 8 * TitleScale + UiClamp (H / 90, 12, 26);

  if (Subtitle != NULL && Subtitle[0] != L'\0') {
    UINTN  SubLen = StrLen (Subtitle);
    SubScale = UiClamp ((W - 2 * MarginX) / (SubLen * 8), 2, 4);
    UiDrawTextWide (Gop, Subtitle, W / 2, Y, SubScale, TRUE,
                    W - 2 * MarginX, AccCol, mColBg);
    Y += 8 * SubScale + UiClamp (H / 80, 14, 28);
  }

  UiFillRect (Gop, mColBorder, MarginX, Y, W - 2 * MarginX, 2);
  *BodyTop = Y + UiClamp (H / 60, 16, 36);

  /* Footer (key hint + signature) */
  SigScale  = UiClamp (W / 440, 2, 3);
  FootScale = UiClamp (W / 400, 2, 3);
  FooterTop = H - (8 * SigScale) - (8 * FootScale) - UiClamp (H / 24, 48, 96);

  UiFillRect (Gop, mColBorder, MarginX, FooterTop, W - 2 * MarginX, 2);
  if (FooterHint != NULL && FooterHint[0] != L'\0') {
    UiDrawTextWide (Gop, FooterHint, W / 2,
                    FooterTop + UiClamp (H / 120, 10, 20),
                    FootScale, TRUE, W - 2 * MarginX, mColMuted, mColBg);
  }
  UiDrawTextWide (Gop, UI_SIGNATURE_WIDE, W / 2,
                  H - 8 * SigScale - UiClamp (H / 65, 16, 32),
                  SigScale, TRUE, W - 2 * MarginX, mColCyan, mColBg);

  *BodyBottom = FooterTop - UiClamp (H / 80, 14, 28);
}

/* ---- Public screen renderers -------------------------------------------- */

VOID
UiDrawMenuScreen (
  IN CONST CHAR16        *Title,
  IN CONST CHAR16        *Subtitle OPTIONAL,
  IN CONST UI_MENU_ITEM  *Items,
  IN UINTN                Count,
  IN UINTN                Selected,
  IN CONST CHAR16        *FooterHint OPTIONAL
  )
{
  UINTN                         W = 0;
  UINTN                         H = 0;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;
  UINTN                         BodyTop;
  UINTN                         BodyBottom;
  UINTN                         BodyH;
  UINTN                         MarginX;
  UINTN                         CardW;
  UINTN                         CardH;
  UINTN                         Gap;
  UINTN                         MaxVis;
  UINTN                         Start;
  UINTN                         End;
  UINTN                         VisCount;
  UINTN                         TotalH;
  UINTN                         TopY;
  UINTN                         Idx;
  UINTN                         TextScale;
  CHAR16                        RowBuf[UI_MAX_LINE_CHARS];

  Gop = UiGetGop (&W, &H);
  if (Gop == NULL) {
    /* ConOut fallback */
    gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_WHITE, EFI_BLACK));
    gST->ConOut->ClearScreen (gST->ConOut);
    Print (L"=== %s ===\r\n", (Title != NULL) ? Title : L"SM8975 LOADER");
    if (Subtitle != NULL) {
      Print (L"%s\r\n", Subtitle);
    }
    Print (L"\r\n");
    for (Idx = 0; Idx < Count; Idx++) {
      gST->ConOut->SetAttribute (
                     gST->ConOut,
                     (Idx == Selected) ? EFI_TEXT_ATTR (EFI_BLACK, EFI_LIGHTGRAY)
                                       : EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK)
                     );
      if (Items[Idx].Tag != NULL && Items[Idx].Tag[0] != L'\0') {
        Print (L"%s %s %s\r\n", (Idx == Selected) ? L">" : L" ",
               Items[Idx].Tag, Items[Idx].Label);
      } else {
        Print (L"%s %s\r\n", (Idx == Selected) ? L">" : L" ", Items[Idx].Label);
      }
    }
    gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_LIGHTGRAY, EFI_BLACK));
    Print (L"\r\n%s\r\n[%s]\r\n",
           (FooterHint != NULL) ? FooterHint : L"Vol+/-: Move  Power: Select",
           UI_SIGNATURE_WIDE);
    return;
  }

  UiDrawChrome (Gop, W, H, UiAccentCyan, Title, Subtitle,
                (FooterHint != NULL) ? FooterHint : L"VOL+/-: MOVE   POWER: SELECT",
                &BodyTop, &BodyBottom);

  if (Count == 0 || BodyBottom <= BodyTop + 60) {
    return;
  }

  BodyH   = BodyBottom - BodyTop;
  MarginX = UiClamp (W / 16, 28, 88);
  CardW   = W - 2 * MarginX;
  Gap     = UiClamp (H / 70, 14, 30);

  /* Adapt card height cleanly between compact lists (2-6 items) and long lists */
  if (Count <= 6) {
    CardH = UiClamp (BodyH / 8, 84, 152);
  } else {
    CardH = UiClamp (BodyH / 11, 64, 110);
  }

  MaxVis = (BodyH + Gap) / (CardH + Gap);
  if (MaxVis == 0) {
    MaxVis = 1;
  }
  if (Count > MaxVis && MaxVis > 1) {
    /* Leave room for scroll indicator */
    MaxVis--;
  }

  if (Count <= MaxVis) {
    Start = 0;
    End   = Count;
  } else if (Selected < MaxVis / 2) {
    Start = 0;
    End   = MaxVis;
  } else if (Selected + (MaxVis - MaxVis / 2) >= Count) {
    Start = Count - MaxVis;
    End   = Count;
  } else {
    Start = Selected - MaxVis / 2;
    End   = Start + MaxVis;
  }

  VisCount = End - Start;
  TotalH   = VisCount * CardH + ((VisCount > 1) ? (VisCount - 1) * Gap : 0);
  TopY     = (Count <= MaxVis && BodyH > TotalH) ? (BodyTop + (BodyH - TotalH) / 2) : BodyTop;
  TextScale = UiClamp (CardH / 24, 2, 4);

  for (Idx = Start; Idx < End; Idx++) {
    UINTN                          Y = TopY + (Idx - Start) * (CardH + Gap);
    BOOLEAN                        IsSel = (Idx == Selected);
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL  CardBg = IsSel ? mColSelected : mColSurface;
    UINTN                          PadX   = UiClamp (CardW / 24, 24, 48);

    /* Outer border + fill */
    UiFillRect (Gop, IsSel ? mColSelStrip : mColBorder, MarginX, Y, CardW, CardH);
    UiFillRect (Gop, CardBg, MarginX + 2, Y + 2, CardW - 4, CardH - 4);
    if (IsSel) {
      UiFillRect (Gop, mColSelStrip, MarginX + 2, Y + 2, 10, CardH - 4);
    }

    if (Items[Idx].Tag != NULL && Items[Idx].Tag[0] != L'\0') {
      UnicodeSPrint (RowBuf, sizeof (RowBuf), L"%s  %s", Items[Idx].Tag, Items[Idx].Label);
    } else {
      UnicodeSPrint (RowBuf, sizeof (RowBuf), L"%s", Items[Idx].Label);
    }

    UiDrawTextWide (
      Gop,
      RowBuf,
      MarginX + PadX,
      Y + (CardH - 8 * TextScale) / 2,
      TextScale,
      FALSE,
      CardW - PadX - 20,
      mColWhite,
      CardBg
      );
  }

  if (Count > MaxVis) {
    CHAR16  ScrollBuf[48];
    UINTN   IndScale = UiClamp (W / 440, 2, 3);
    UnicodeSPrint (ScrollBuf, sizeof (ScrollBuf), L"ITEM %u - %u OF %u",
                   (UINT32)(Start + 1), (UINT32)End, (UINT32)Count);
    UiDrawTextWide (Gop, ScrollBuf, W / 2,
                    BodyBottom - 8 * IndScale - 4,
                    IndScale, TRUE, CardW, mColMuted, mColBg);
  }
}

VOID
UiDrawStatusScreen (
  IN UI_ACCENT            Accent,
  IN CONST CHAR16        *Title,
  IN CONST CHAR16        *Subtitle OPTIONAL,
  IN CONST CHAR16 *CONST *Lines OPTIONAL,
  IN UINTN                LineCount,
  IN CONST CHAR16        *FooterHint OPTIONAL
  )
{
  UINTN                         W = 0;
  UINTN                         H = 0;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;
  UINTN                         BodyTop;
  UINTN                         BodyBottom;
  UINTN                         MarginX;
  UINTN                         BoxW;
  UINTN                         BoxH;
  UINTN                         BoxY;
  UINTN                         Scale;
  UINTN                         LineH;
  UINTN                         Idx;
  UINTN                         Y;

  Gop = UiGetGop (&W, &H);
  if (Gop == NULL) {
    gST->ConOut->SetAttribute (gST->ConOut, EFI_TEXT_ATTR (EFI_WHITE, EFI_BLACK));
    gST->ConOut->ClearScreen (gST->ConOut);
    Print (L"=== %s ===\r\n", (Title != NULL) ? Title : L"STATUS");
    if (Subtitle != NULL) {
      Print (L"%s\r\n\r\n", Subtitle);
    }
    for (Idx = 0; Idx < LineCount; Idx++) {
      if (Lines != NULL && Lines[Idx] != NULL) {
        Print (L"  %s\r\n", Lines[Idx]);
      }
    }
    Print (L"\r\n%s\r\n[%s]\r\n",
           (FooterHint != NULL) ? FooterHint : L"", UI_SIGNATURE_WIDE);
    return;
  }

  UiDrawChrome (Gop, W, H, Accent, Title, Subtitle, FooterHint,
                &BodyTop, &BodyBottom);

  MarginX = UiClamp (W / 16, 28, 88);
  BoxW    = W - 2 * MarginX;
  Scale   = UiClamp (W / 380, 2, 4);
  LineH   = 8 * Scale + UiClamp (H / 80, 14, 28);

  if (LineCount > 0 && Lines != NULL && BodyBottom > BodyTop + 80) {
    UINTN  PadY = UiClamp (H / 45, 24, 48);
    BoxH = LineCount * LineH + 2 * PadY;
    if (BoxH > BodyBottom - BodyTop) {
      BoxH = BodyBottom - BodyTop;
    }
    BoxY = BodyTop + ((BodyBottom - BodyTop) - BoxH) / 2;

    UiFillRect (Gop, mColBorder, MarginX, BoxY, BoxW, BoxH);
    UiFillRect (Gop, mColSurface, MarginX + 2, BoxY + 2, BoxW - 4, BoxH - 4);
    UiFillRect (Gop, UiAccentColor (Accent), MarginX + 2, BoxY + 2, 10, BoxH - 4);

    Y = BoxY + PadY;
    for (Idx = 0; Idx < LineCount; Idx++) {
      if (Y + 8 * Scale >= BoxY + BoxH - 12) {
        break;
      }
      if (Lines[Idx] != NULL && Lines[Idx][0] != L'\0') {
        UiDrawTextWide (Gop, Lines[Idx], MarginX + 36, Y, Scale, FALSE,
                        BoxW - 56, mColWhite, mColSurface);
      }
      Y += LineH;
    }
  }
}

VOID
UiShowNotice (
  IN CONST CHAR16  *Title,
  IN CONST CHAR16  *Detail OPTIONAL,
  IN EFI_STATUS     Status,
  IN BOOLEAN        WaitForKey
  )
{
  CHAR16        StatusLine[96];
  CONST CHAR16  *Lines[2];
  UINTN         Count = 0;

  if (Detail != NULL && Detail[0] != L'\0') {
    Lines[Count++] = Detail;
  }
  UnicodeSPrint (StatusLine, sizeof (StatusLine), L"Status: %r", Status);
  Lines[Count++] = StatusLine;

  UiDrawStatusScreen (
    EFI_ERROR (Status) ? UiAccentRed : UiAccentGreen,
    (Title != NULL) ? Title : L"NOTICE",
    NULL,
    Lines,
    Count,
    WaitForKey ? L"PRESS ANY KEY (VOL / POWER) TO CONTINUE" : L"PLEASE WAIT..."
    );

  if (WaitForKey) {
    UiSettleAndDrainKeys (220);
    while (UiWaitForKey (0) == UiKeyNone) {
    }
    UiSettleAndDrainKeys (200);
  } else {
    gBS->Stall (1500 * 1000);
  }
}

VOID
UiShowTextViewer (
  IN CONST CHAR16        *Title,
  IN CONST CHAR16        *Subtitle OPTIONAL,
  IN CONST CHAR16 *CONST *Lines,
  IN UINTN                LineCount
  )
{
  UINTN                         W = 0;
  UINTN                         H = 0;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop;
  UINTN                         BodyTop;
  UINTN                         BodyBottom;
  UINTN                         MarginX;
  UINTN                         Scale;
  UINTN                         LineH;
  UINTN                         VisLines;
  UINTN                         Offset;
  UINTN                         Idx;
  BOOLEAN                       FirstDraw = TRUE;
  UI_KEY                        Key;
  CHAR16                        Footer[96];

  Gop = UiGetGop (&W, &H);
  Scale = (Gop != NULL) ? UiClamp (W / 540, 2, 3) : 1;
  LineH = (Gop != NULL) ? (8 * Scale + 10) : 1;
  VisLines = 18;
  Offset = 0;

  UiDrainKeys ();

  while (TRUE) {
    Gop = UiGetGop (&W, &H);
    if (Gop != NULL) {
      UINTN  Y;
      MarginX = UiClamp (W / 28, 20, 48);
      if (FirstDraw) {
        /* Measure real BodyTop/BodyBottom once to snap Offset to the true tail */
        UiDrawChrome (Gop, W, H, UiAccentCyan, Title, Subtitle,
                      L"VOL+/-: SCROLL   POWER: BACK",
                      &BodyTop, &BodyBottom);
        VisLines = (BodyBottom > BodyTop) ? ((BodyBottom - BodyTop) / LineH) : 1;
        if (VisLines == 0) {
          VisLines = 1;
        }
        Offset = (LineCount > VisLines) ? (LineCount - VisLines) : 0;
        FirstDraw = FALSE;
      }
      if (Offset + VisLines > LineCount && LineCount > VisLines) {
        Offset = LineCount - VisLines;
      }

      UnicodeSPrint (Footer, sizeof (Footer),
                     L"VOL+/-: SCROLL (%u-%u/%u)   POWER: BACK",
                     (UINT32)(LineCount == 0 ? 0 : Offset + 1),
                     (UINT32)((Offset + VisLines < LineCount) ? (Offset + VisLines) : LineCount),
                     (UINT32)LineCount);
      UiDrawChrome (Gop, W, H, UiAccentCyan, Title, Subtitle, Footer,
                    &BodyTop, &BodyBottom);
      VisLines = (BodyBottom > BodyTop) ? ((BodyBottom - BodyTop) / LineH) : 1;
      if (VisLines == 0) {
        VisLines = 1;
      }

      Y = BodyTop;
      for (Idx = 0; Idx < VisLines && (Offset + Idx) < LineCount; Idx++) {
        UiDrawTextWide (Gop, Lines[Offset + Idx], MarginX, Y, Scale, FALSE,
                        W - 2 * MarginX, mColWhite, mColBg);
        Y += LineH;
      }
    } else {
      if (FirstDraw) {
        Offset = (LineCount > VisLines) ? (LineCount - VisLines) : 0;
        FirstDraw = FALSE;
      }
      UnicodeSPrint (Footer, sizeof (Footer),
                     L"VOL+/-: SCROLL (%u-%u/%u)   POWER: BACK",
                     (UINT32)(LineCount == 0 ? 0 : Offset + 1),
                     (UINT32)((Offset + VisLines < LineCount) ? (Offset + VisLines) : LineCount),
                     (UINT32)LineCount);
      gST->ConOut->ClearScreen (gST->ConOut);
      Print (L"=== %s ===\r\n", (Title != NULL) ? Title : L"VIEWER");
      if (Subtitle != NULL) {
        Print (L"%s\r\n\r\n", Subtitle);
      }
      for (Idx = 0; Idx < VisLines && (Offset + Idx) < LineCount; Idx++) {
        Print (L"%s\r\n", Lines[Offset + Idx]);
      }
      Print (L"\r\n%s\r\n", Footer);
    }

    Key = UiWaitForKey (0);
    if (Key == UiKeyUp) {
      UINTN  Step = (VisLines > 4) ? (VisLines / 2) : 1;
      Offset = (Offset > Step) ? (Offset - Step) : 0;
    } else if (Key == UiKeyDown) {
      UINTN  Step = (VisLines > 4) ? (VisLines / 2) : 1;
      if (LineCount > VisLines) {
        Offset = (Offset + Step + VisLines <= LineCount) ? (Offset + Step)
                                                         : (LineCount - VisLines);
      }
    } else if (Key == UiKeySelect) {
      UiSettleAndDrainKeys (200);
      return;
    }
  }
}

INTN
UiRunChoiceMenu (
  IN CONST CHAR16        *Title,
  IN CONST CHAR16        *Subtitle OPTIONAL,
  IN CONST UI_MENU_ITEM  *Items,
  IN UINTN                Count,
  IN UINTN                InitialCursor,
  IN BOOLEAN              WithBack
  )
{
  UI_MENU_ITEM  *AllItems;
  UINTN          Total = Count + (WithBack ? 1 : 0);
  UINTN          Cursor;
  UI_KEY         Key;

  if (Total == 0) {
    return -1;
  }

  AllItems = AllocateZeroPool (Total * sizeof (*AllItems));
  if (AllItems == NULL) {
    return -1;
  }

  if (Count > 0 && Items != NULL) {
    CopyMem (AllItems, Items, Count * sizeof (*AllItems));
  }
  if (WithBack) {
    AllItems[Count].Tag   = L"[<]";
    AllItems[Count].Label = L"Back";
  }

  Cursor = (InitialCursor < Total) ? InitialCursor : 0;
  UiDrainKeys ();

  while (TRUE) {
    UiDrawMenuScreen (Title, Subtitle, AllItems, Total, Cursor,
                      L"VOL+/-: MOVE   POWER: SELECT");
    Key = UiWaitForKey (0);
    if (Key == UiKeyUp) {
      Cursor = (Cursor == 0) ? (Total - 1) : (Cursor - 1);
    } else if (Key == UiKeyDown) {
      Cursor = (Cursor + 1 >= Total) ? 0 : (Cursor + 1);
    } else if (Key == UiKeySelect) {
      UiSettleAndDrainKeys (200);
      FreePool (AllItems);
      if (WithBack && Cursor == Count) {
        return -1;
      }
      return (INTN)Cursor;
    }
  }
}
