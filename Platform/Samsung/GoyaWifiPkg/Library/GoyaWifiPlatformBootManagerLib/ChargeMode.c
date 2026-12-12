/** @file
  Charging screen (Android "LPM" charging) for the Galaxy Tab 3 Lite.

  When S-Boot starts the tablet only because a charger was plugged in, it puts
  lpcharge=1 / androidboot.mode=charger / lpm_boot=1 on the command line it
  passes in r2 (Header/FdHeader.S keeps it, Include/GoyaAtags.h reads it).
  Then the firmware does not boot the OS. It shows the Android 4 charging
  battery the way AOSP's "charger" does (the fill climbs from the current level
  to full, 750 ms a step, three rounds, then the screen goes dark), while
  GoyaWifiChargerDxe charges (1.2 A from a wall charger, like Samsung's kernel):

    * short press of Power  - picture on again
    * hold Power 1.5 s      - leave the charging screen and boot normally
    * charger unplugged     - power off (only once a charger has been seen)

  Pictures: \tabwiz\charger.bin on any FAT volume (the TabWizDE installer
  makes it from res/images/charger/battery_*.png of the user's own firmware).
  Without it the same battery shape is drawn here.

  The level shown comes from the battery voltage (88PM822 GPADC, open-circuit
  curve of goyabatt) corrected for the charge current, scaled like Samsung's
  capacity_max 970 (97 % reads 100 %). While charging it never goes down and
  rises at most 1 % per reading (every 10 s).

  Between ticks the processor waits in WFI (gBS->WaitForEvent), so the screen
  costs little of the charge current.

  Drawn for portrait use (the panel is 1024x600 landscape; the top of the
  picture is the panel's left edge, as with a 90 degree turn).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/Pm822Lib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/FileInfo.h>
#include <Pxa988.h>
#include <GoyaAtags.h>

#include "PlatformBm.h"

#define GPIO_GPSR_OFF  0x18
#define GPIO_GPCR_OFF  0x24

//
// Backlight enable (vx5b3d "backlight-enable-gpios", LED_BACK_LIGHT_RST): high = on
//
#define BL_GPIO        12

//
// 88PM822
//
#define PM800_STATUS_EXT   (BIT1 | BIT2 | BIT4)    // EXTON, CHG, VBUS
#define PM_GPADC_PAGE      0x32
#define GP_VBAT_AVG        0xA0

#define TICK_MS            50
#define FRAME_MS           750
#define ROUNDS             3
#define LONG_PRESS_MS      1500
#define UNPLUG_MS          3000
#define LEVEL_EVERY_MS     10000

// ---------------------------------------------------------------------------

STATIC
VOID
Backlight (
  IN BOOLEAN  On
  )
{
  // the pin is already a GPIO output driven high by S-Boot; only its level changes
  MmioOr32 (GPIO_BANK (BL_GPIO) + GPIO_GPDR, 1U << (BL_GPIO % 32));
  MmioWrite32 (GPIO_BANK (BL_GPIO) + (On ? GPIO_GPSR_OFF : GPIO_GPCR_OFF), 1U << (BL_GPIO % 32));
}

STATIC
BOOLEAN
PmRead (
  IN  UINT8  Page,
  IN  UINT8  Reg,
  OUT UINT8  *Val
  )
{
  EFI_TPL     Old;
  EFI_STATUS  Status;

  Old    = gBS->RaiseTPL (TPL_NOTIFY);
  Status = Pm822Read (Page, Reg, Val);
  gBS->RestoreTPL (Old);
  return !EFI_ERROR (Status);
}

STATIC
BOOLEAN
PowerKeyDown (
  VOID
  )
{
  UINT8  Sts = 0;

  return PmRead (PM822_I2C_ADDR, PM800_STATUS_1, &Sts) && ((Sts & PM800_ONKEY_STS) != 0);
}

// ---------------------------------------------------------------------------
// Charger state, as GoyaWifiChargerDxe reports it in "ChargerStatus"
// ---------------------------------------------------------------------------

typedef struct {
  BOOLEAN    Present;      // a charger is connected
  BOOLEAN    Charging;     // the SMB328 is charging (pre / fast / taper)
  BOOLEAN    Taper;        // constant-voltage end phase
  BOOLEAN    Full;         // terminated
  BOOLEAN    Stopped;      // too hot / too cold
  UINTN      FastMa;
} CHG_STATE;

STATIC
UINTN
HexOrDec (
  IN CONST CHAR8  *P,
  IN BOOLEAN      Hex
  )
{
  UINTN  V = 0;

  for ( ; ; P++) {
    if ((*P >= '0') && (*P <= '9')) {
      V = V * (Hex ? 16 : 10) + (UINTN)(*P - '0');
    } else if (Hex && (*P >= 'a') && (*P <= 'f')) {
      V = V * 16 + (UINTN)(*P - 'a' + 10);
    } else {
      return V;
    }
  }
}

STATIC
VOID
ReadChargerState (
  OUT CHG_STATE  *S
  )
{
  CHAR8  Buf[200];
  UINTN  Size = sizeof (Buf) - 1;
  CHAR8  *P;
  UINTN  StatC;
  UINT8  Sts = 0;

  ZeroMem (S, sizeof (*S));

  if (!EFI_ERROR (gRT->GetVariable (L"ChargerStatus", &gPxa988TokenSpaceGuid, NULL, &Size, Buf))) {
    Buf[Size] = '\0';
    P         = AsciiStrStr (Buf, "STATUS_C=0x");
    if (P != NULL) {
      StatC = HexOrDec (P + 11, TRUE);
      if (StatC != 0xFF) {
        S->Charging = ((StatC >> 1) & 3) != 0;
        S->Taper    = ((StatC >> 1) & 3) == 3;
        S->Full     = (((StatC >> 6) & 3) != 0) && !S->Charging;
      }
    }

    if ((AsciiStrStr (Buf, "cable=ta") != NULL) || (AsciiStrStr (Buf, "cable=usb") != NULL) ||
        (AsciiStrStr (Buf, "cable=cdp") != NULL))
    {
      S->Present = TRUE;
    }

    S->Stopped = AsciiStrStr (Buf, "stop=1") != NULL;
    P          = AsciiStrStr (Buf, "fast=");
    S->FastMa  = (P != NULL) ? HexOrDec (P + 5, FALSE) : 500;
  }

  if (PmRead (PM822_I2C_ADDR, PM800_STATUS_1, &Sts) && ((Sts & PM800_STATUS_EXT) != 0)) {
    S->Present = TRUE;
  }

  if (S->Charging) {
    S->Present = TRUE;
  }
}

// ---------------------------------------------------------------------------
// Battery level
// ---------------------------------------------------------------------------

// open-circuit voltage (mV) at 0, 2, 5, 10 ... 100 %  (goyabatt / vendor 88PM822 curve)
STATIC CONST UINT16  mOcvPct[] = { 0, 2, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55, 60, 65, 70, 75, 80, 85, 90, 95, 100 };
STATIC CONST UINT16  mOcvMv[]  = {
  3373, 3545, 3670, 3694, 3719, 3742, 3759, 3778, 3794, 3809, 3828,
  3850, 3877, 3916, 3967, 4010, 4056, 4104, 4156, 4210, 4267, 4320
};

STATIC
INTN
ReadVbatMv (
  VOID
  )
{
  INTN   V[7], T;
  UINTN  I, J, N = 0;
  UINT8  B0, B1;
  UINTN  Raw;

  for (I = 0; I < ARRAY_SIZE (V); I++) {
    if (PmRead (PM_GPADC_PAGE, GP_VBAT_AVG, &B0) && PmRead (PM_GPADC_PAGE, GP_VBAT_AVG + 1, &B1)) {
      Raw = ((UINTN)B0 << 4) | (B1 & 0x0F);
      if ((Raw != 0) && (Raw != 0xFFF)) {
        V[N++] = (INTN)((Raw * 5600 + 2048) >> 12);
      }
    }

    MicroSecondDelay (30000);
  }

  if (N == 0) {
    return -1;
  }

  for (I = 1; I < N; I++) {                      // median
    for (J = I; J > 0 && V[J - 1] > V[J]; J--) {
      T = V[J]; V[J] = V[J - 1]; V[J - 1] = T;
    }
  }

  return V[N / 2];
}

// -1 = unknown
STATIC
INTN
RawPercent (
  IN CONST CHG_STATE  *S
  )
{
  INTN   Mv, Pct;
  UINTN  I, N = ARRAY_SIZE (mOcvMv);

  Mv = ReadVbatMv ();
  if (Mv < 0) {
    return -1;
  }

  // the charge current lifts the terminal voltage above the open-circuit one (~0.12 ohm)
  if (S->Charging) {
    Mv -= S->Taper ? 25 : (INTN)(S->FastMa * 12 / 100);
  }

  if (Mv <= mOcvMv[0]) {
    Pct = 0;
  } else if (Mv >= mOcvMv[N - 1]) {
    Pct = 100;
  } else {
    for (I = 1; I < N - 1 && Mv >= mOcvMv[I]; I++) {
    }

    Pct = mOcvPct[I - 1] + (Mv - mOcvMv[I - 1]) * (mOcvPct[I] - mOcvPct[I - 1]) / (mOcvMv[I] - mOcvMv[I - 1]);
  }

  Pct = Pct * 1000 / 970;                         // Samsung: capacity_max 970
  return Pct > 100 ? 100 : Pct;
}

// ---------------------------------------------------------------------------
// Pictures
// ---------------------------------------------------------------------------

#define PIC_LEVELS   6
#define PIC_CHARGE   6
#define PIC_FAIL     7
#define PIC_COUNT    8
#define PIC_W        120
#define PIC_H        186

typedef struct {
  UINT32    W, H;
  UINT32    *Px;            // 0x00RRGGBB
} PIC;

STATIC PIC  mPic[PIC_COUNT];

// fill top row of battery_0..5 (AOSP 4.x charger pictures: white battery, black inside)
STATIC CONST UINT16  mLevelTop[PIC_LEVELS] = { 180, 151, 108, 63, 31, 24 };

STATIC
VOID
MakeBuiltIn (
  IN UINTN  Id
  )
{
  PIC     *P = &mPic[Id];
  UINTN   X, Y, Top;
  UINT32  Pix;

  P->W  = PIC_W;
  P->H  = PIC_H;
  P->Px = AllocateZeroPool (PIC_W * PIC_H * 4);
  if (P->Px == NULL) {
    return;
  }

  Top = (Id < PIC_LEVELS) ? mLevelTop[Id] : 180;
  for (Y = 0; Y < PIC_H; Y++) {
    for (X = 0; X < PIC_W; X++) {
      BOOLEAN  W;

      if (Y < 18) {
        W = (X >= 33) && (X <= 86);                         // terminal
      } else if (Y < 24) {
        W = TRUE;                                           // top of the case
      } else {
        W = (X < 6) || (X >= 114) || (Y >= Top);            // sides, fill, bottom
      }

      Pix = W ? 0xFFFFFF : 0;
      if ((Id == PIC_CHARGE) && (Y >= 60) && (Y < 160)) {   // lightning bolt
        INTN  Cx = 60 + (INTN)(80 - (INTN)Y) / 3;
        INTN  Dx = (INTN)X - Cx;
        if ((Y < 112) ? (Dx >= -6 && Dx <= 10) : (Dx >= -10 - (INTN)(Y - 112) / 6 && Dx <= 6 + 12 - (INTN)(Y - 112) / 3 && Dx >= -16)) {
          Pix = 0xFFFFFF;
        }
      }

      if ((Id == PIC_FAIL) && (Y >= 70) && (Y < 140)) {     // a cross
        INTN  A = (INTN)X - 60, B = (INTN)Y - 105;
        if (((A - B) >= -6 && (A - B) <= 6) || ((A + B) >= -6 && (A + B) <= 6)) {
          if (A >= -30 && A <= 30) {
            Pix = 0xFFFFFF;
          }
        }
      }

      P->Px[Y * PIC_W + X] = Pix;
    }
  }
}

// \tabwiz\charger.bin: "TWCHG1\0\0", UINT32 count, then per picture UINT32 id, w, h + w*h BGRA
STATIC
VOID
LoadPictures (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles = NULL;
  UINTN                            Count = 0, I, Size, Off, N, K;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root, *File;
  EFI_FILE_INFO                    *Info;
  UINT8                            *Buf = NULL;
  UINTN                            InfoSize;
  UINT32                           *Hdr;

  EfiBootManagerConnectAll ();
  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  for (I = 0; !EFI_ERROR (Status) && I < Count && Buf == NULL; I++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) ||
        EFI_ERROR (Fs->OpenVolume (Fs, &Root)))
    {
      continue;
    }

    if (!EFI_ERROR (Root->Open (Root, &File, L"\\tabwiz\\charger.bin", EFI_FILE_MODE_READ, 0))) {
      InfoSize = SIZE_OF_EFI_FILE_INFO + 256;
      Info     = AllocatePool (InfoSize);
      if ((Info != NULL) && !EFI_ERROR (File->GetInfo (File, &gEfiFileInfoGuid, &InfoSize, Info)) &&
          (Info->FileSize >= 12) && (Info->FileSize < SIZE_16MB))
      {
        Size = (UINTN)Info->FileSize;
        Buf  = AllocatePool (Size);
        if ((Buf != NULL) && (EFI_ERROR (File->Read (File, &Size, Buf)) || (Size != Info->FileSize))) {
          FreePool (Buf);
          Buf = NULL;
        }
      }

      if (Info != NULL) {
        FreePool (Info);
      }

      File->Close (File);
    }

    Root->Close (Root);
  }

  if (Handles != NULL) {
    FreePool (Handles);
  }

  if ((Buf != NULL) && (CompareMem (Buf, "TWCHG1\0\0", 8) == 0)) {
    N   = *(UINT32 *)(Buf + 8);
    Off = 12;
    for (K = 0; K < N && Off + 12 <= Size; K++) {
      Hdr = (UINT32 *)(Buf + Off);
      Off += 12;
      if ((Hdr[1] == 0) || (Hdr[2] == 0) || (Hdr[1] > 600) || (Hdr[2] > 1024) || (Off + Hdr[1] * Hdr[2] * 4 > Size)) {
        break;
      }

      if ((Hdr[0] < PIC_COUNT) && (mPic[Hdr[0]].Px == NULL)) {
        mPic[Hdr[0]].W  = Hdr[1];
        mPic[Hdr[0]].H  = Hdr[2];
        mPic[Hdr[0]].Px = AllocateCopyPool (Hdr[1] * Hdr[2] * 4, Buf + Off);
      }

      Off += Hdr[1] * Hdr[2] * 4;
    }

    DEBUG ((DEBUG_INFO, "ChargeMode: %u pictures from \\tabwiz\\charger.bin\n", K));
  }

  if (Buf != NULL) {
    FreePool (Buf);
  }

  for (K = 0; K < PIC_COUNT; K++) {
    if (mPic[K].Px == NULL) {
      MakeBuiltIn (K);
    }
  }
}

// ---------------------------------------------------------------------------
// Drawing, in portrait coordinates (600 x 1024): logical (x, y) -> panel (y, 599 - x)
// ---------------------------------------------------------------------------

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL   *mGop;
STATIC UINTN                          mPw, mPh;     // panel size
STATIC EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *mLine;       // one panel-sized buffer

STATIC
VOID
Fill (
  IN INTN    X,
  IN INTN    Y,
  IN INTN    W,
  IN INTN    H,
  IN UINT32  Rgb
  )
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Px;
  INTN                           Bx, By, Bw, Bh;

  if ((W <= 0) || (H <= 0)) {
    return;
  }

  Px.Blue     = (UINT8)Rgb;
  Px.Green    = (UINT8)(Rgb >> 8);
  Px.Red      = (UINT8)(Rgb >> 16);
  Px.Reserved = 0;

  Bx = Y;
  By = (INTN)mPh - X - W;
  Bw = H;
  Bh = W;
  if (Bx < 0) { Bw += Bx; Bx = 0; }
  if (By < 0) { Bh += By; By = 0; }
  if (Bx + Bw > (INTN)mPw) { Bw = (INTN)mPw - Bx; }
  if (By + Bh > (INTN)mPh) { Bh = (INTN)mPh - By; }
  if ((Bw <= 0) || (Bh <= 0)) {
    return;
  }

  mGop->Blt (mGop, &Px, EfiBltVideoFill, 0, 0, (UINTN)Bx, (UINTN)By, (UINTN)Bw, (UINTN)Bh, 0);
}

// picture P at portrait (X, Y), each pixel Scale x Scale
STATIC
VOID
DrawPic (
  IN CONST PIC  *P,
  IN INTN       X,
  IN INTN       Y,
  IN UINTN      Scale
  )
{
  INTN    Bx, By, Bw, Bh, Px, Py, Lx, Ly;
  UINT32  C;

  if ((P->Px == NULL) || (mLine == NULL)) {
    return;
  }

  Bx = Y;
  Bw = (INTN)(P->H * Scale);
  Bh = (INTN)(P->W * Scale);
  By = (INTN)mPh - X - Bh;
  if ((Bx < 0) || (By < 0) || (Bx + Bw > (INTN)mPw) || (By + Bh > (INTN)mPh)) {
    return;
  }

  for (Py = 0; Py < Bh; Py++) {
    for (Px = 0; Px < Bw; Px++) {
      Ly = Px;                                       // portrait row inside the picture
      Lx = Bh - 1 - Py;                              // portrait column inside the picture
      C  = P->Px[(UINTN)(Ly / (INTN)Scale) * P->W + (UINTN)(Lx / (INTN)Scale)];
      mLine[Py * Bw + Px].Blue     = (UINT8)C;
      mLine[Py * Bw + Px].Green    = (UINT8)(C >> 8);
      mLine[Py * Bw + Px].Red      = (UINT8)(C >> 16);
      mLine[Py * Bw + Px].Reserved = 0;
    }
  }

  mGop->Blt (mGop, mLine, EfiBltBufferToVideo, 0, 0, (UINTN)Bx, (UINTN)By, (UINTN)Bw, (UINTN)Bh, 0);
}

// seven segments: a b c d e f g
STATIC CONST UINT8  mSeg[10] = { 0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F };

STATIC
VOID
Digit (
  IN INTN    X,
  IN INTN    Y,
  IN INTN    W,
  IN INTN    H,
  IN INTN    T,
  IN UINTN   D,
  IN UINT32  Rgb
  )
{
  UINT8  M  = mSeg[D % 10];
  INTN   Hh = H / 2;

  if (M & 0x01) { Fill (X, Y, W, T, Rgb); }
  if (M & 0x02) { Fill (X + W - T, Y, T, Hh + T / 2, Rgb); }
  if (M & 0x04) { Fill (X + W - T, Y + Hh - T / 2, T, H - Hh + T / 2, Rgb); }
  if (M & 0x08) { Fill (X, Y + H - T, W, T, Rgb); }
  if (M & 0x10) { Fill (X, Y + Hh - T / 2, T, H - Hh + T / 2, Rgb); }
  if (M & 0x20) { Fill (X, Y, T, Hh + T / 2, Rgb); }
  if (M & 0x40) { Fill (X, Y + Hh - T / 2, W, T, Rgb); }
}

STATIC
VOID
Percent (
  IN INTN    Cx,
  IN INTN    Y,
  IN INTN    Pct,
  IN UINT32  Rgb
  )
{
  CONST INTN  W = 24, H = 42, T = 6, Gap = 10;
  UINTN       Digits[3], N = 0, I;
  INTN        Total, X, V = Pct;

  do {
    Digits[N++] = (UINTN)(V % 10);
    V          /= 10;
  } while (V > 0 && N < 3);

  Total = (INTN)N * (W + Gap) + 32;
  X     = Cx - Total / 2;
  for (I = N; I > 0; I--) {
    Digit (X, Y, W, H, T, Digits[I - 1], Rgb);
    X += W + Gap;
  }

  Fill (X, Y, 9, 9, Rgb);                        // '%'
  Fill (X + 23, Y + H - 9, 9, 9, Rgb);
  for (I = 0; I < 7; I++) {
    Fill (X + 26 - (INTN)I * 4, Y + (INTN)I * 6, 6, 6, Rgb);
  }
}

STATIC UINTN  mLineCap;                           // pixels in mLine

STATIC
UINTN
ScaleOf (
  IN CONST PIC  *P
  )
{
  return ((P->W * 2 <= 560) && (P->H * 2 <= 760)) ? 2 : 1;
}

STATIC
VOID
DrawScreen (
  IN UINTN  PicId,
  IN INTN   Pct
  )
{
  CONST PIC  *P = &mPic[PicId];
  UINTN      Sc = ScaleOf (P);
  INTN       X  = 300 - (INTN)(P->W * Sc) / 2;
  INTN       Y  = 512 - (INTN)(P->H * Sc) / 2 - 30;

  Fill (0, 0, (INTN)mPh, (INTN)mPw, 0);
  if (P->W * P->H * Sc * Sc <= mLineCap) {
    DrawPic (P, X, Y, Sc);
  }

  if (Pct >= 0) {
    Percent (300, Y + (INTN)(P->H * Sc) + 40, Pct, 0xFFFFFF);
  }
}

// first picture of the animation for a level (AOSP: 0, 20, 40, 60, 80, full)
STATIC
UINTN
StartFrame (
  IN INTN  Pct
  )
{
  STATIC CONST INTN  Min[PIC_LEVELS] = { 0, 20, 40, 60, 80, 100 };
  UINTN              I, F = 0;

  for (I = 0; I < PIC_LEVELS; I++) {
    if (Pct >= Min[I]) {
      F = I;
    }
  }

  return F;
}

// ---------------------------------------------------------------------------

STATIC
VOID
DrainKeys (
  VOID
  )
{
  EFI_INPUT_KEY  Key;
  UINTN          I;

  for (I = 0; I < 64; I++) {
    if (EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
      break;
    }
  }
}

/**
  Called first in PlatformBootManagerAfterConsole. Returns when the OS should
  boot; powers the tablet off when the charger is removed.
**/
VOID
GoyaChargeMode (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   Tick;
  UINTN       Index;
  CHG_STATE   S;
  BOOLEAN     ScreenOn = TRUE, SeenPresent, KeyWasDown = FALSE;
  UINTN       Now = 0, KeyDownAt = 0, AbsentSince = 0, NextPoll = 0, NextLevel = LEVEL_EVERY_MS;
  UINTN       Frame, NextFrame = 0, Rounds = 0, Shown = (UINTN)-1;
  INTN        Pct, Raw;

  if (!GoyaSbootChargerStart ()) {
    return;
  }

  Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&mGop);
  if (EFI_ERROR (Status)) {
    return;
  }

  mPw = mGop->Mode->Info->HorizontalResolution;
  mPh = mGop->Mode->Info->VerticalResolution;

  // Power held at this moment = the user is starting the tablet: boot normally.
  if (PowerKeyDown ()) {
    return;
  }

  DEBUG ((DEBUG_INFO, "ChargeMode: S-Boot started us for charging\n"));
  Fill (0, 0, (INTN)mPh, (INTN)mPw, 0);
  Backlight (TRUE);

  LoadPictures ();
  for (Index = 0; Index < PIC_COUNT; Index++) {
    UINTN  Need = mPic[Index].W * mPic[Index].H * ScaleOf (&mPic[Index]) * ScaleOf (&mPic[Index]);
    if (Need > mLineCap) {
      mLineCap = Need;
    }
  }

  mLine = AllocatePool (mLineCap * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL));
  if (mLine == NULL) {
    mLineCap = 0;
  }

  Status = gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, NULL, NULL, &Tick);
  if (EFI_ERROR (Status)) {
    return;
  }

  gBS->SetTimer (Tick, TimerPeriodic, TICK_MS * 10000ULL);

  ReadChargerState (&S);
  SeenPresent = S.Present;
  Pct         = RawPercent (&S);
  Frame       = StartFrame (Pct);

  for ( ; ; ) {
    // ---- picture ----
    if (ScreenOn && (Now >= NextFrame)) {
      UINTN  Pic;

      if (S.Stopped) {
        Pic = PIC_FAIL;
      } else if (Pct < 0) {
        Pic = PIC_CHARGE;
      } else if (S.Full || (Pct >= 100)) {
        Pic = PIC_LEVELS - 1;
      } else {
        Pic = Frame;
      }

      if (Pic != Shown) {
        DrawScreen (Pic, (S.Full ? 100 : Pct));
        Shown = Pic;
      }

      NextFrame = Now + FRAME_MS;
      if (Frame + 1 < PIC_LEVELS) {
        Frame++;
      } else {
        Frame = StartFrame (Pct);
        if (++Rounds >= ROUNDS) {                 // three rounds, then dark (AOSP)
          ScreenOn = FALSE;
          Backlight (FALSE);
        }
      }
    }

    gBS->WaitForEvent (1, &Tick, &Index);         // WFI until the next tick
    Now += TICK_MS;

    // ---- power key ----
    if (PowerKeyDown ()) {
      if (!KeyWasDown) {
        KeyWasDown = TRUE;
        KeyDownAt  = Now;
      } else if (Now - KeyDownAt >= LONG_PRESS_MS) {
        // boot: black screen with the light on, wait for release, forget the key presses
        Fill (0, 0, (INTN)mPh, (INTN)mPw, 0);
        Backlight (TRUE);
        while (PowerKeyDown ()) {
          gBS->WaitForEvent (1, &Tick, &Index);
        }

        gBS->CloseEvent (Tick);
        DrainKeys ();
        return;
      }
    } else if (KeyWasDown) {
      KeyWasDown = FALSE;                         // short press: picture on again
      DrainKeys ();
      if (!ScreenOn) {
        ScreenOn  = TRUE;
        Rounds    = 0;
        Frame     = StartFrame (Pct);
        Shown     = (UINTN)-1;
        NextFrame = Now;
        Backlight (TRUE);
      }
    }

    // ---- charger ----
    if (Now >= NextPoll) {
      NextPoll = Now + 1000;
      ReadChargerState (&S);
      if (S.Present) {
        SeenPresent = TRUE;
        AbsentSince = Now;
      } else if (SeenPresent && (Now - AbsentSince >= UNPLUG_MS)) {
        DEBUG ((DEBUG_INFO, "ChargeMode: charger removed, powering off\n"));
        Backlight (FALSE);
        gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
      }
    }

    // ---- level: never down while charging, at most +1 per reading ----
    if (Now >= NextLevel) {
      NextLevel = Now + LEVEL_EVERY_MS;
      Raw       = RawPercent (&S);
      if (S.Full) {
        Pct = 100;
      } else if (Raw >= 0) {
        if (Pct < 0) {
          Pct = Raw;
        } else if (Raw > Pct) {
          Pct++;
        } else if (!S.Charging && !S.Present && (Raw < Pct)) {
          Pct--;
        }
      }

      if (Pct > 100) {
        Pct = 100;
      }

      Shown = (UINTN)-1;                          // redraw the number with the next frame
    }
  }
}
