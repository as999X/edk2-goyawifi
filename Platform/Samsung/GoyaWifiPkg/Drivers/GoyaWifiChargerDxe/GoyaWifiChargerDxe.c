/** @file
  Summit SMB328 charger for the Galaxy Tab 3 Lite, set up the way Samsung's kernel does it.

  Buses (bit-banged I2C, open drain):
    SMB328 charger  address 0x34 on GPIO16 (SCL) / GPIO17 (SDA); CHG_EN = GPIO98, active low
    RT8973A MUIC    address 0x14 on GPIO49 (SCL) / GPIO50 (SDA): DEV1 says what is plugged in

  Currents per cable come from the stock SM-T110 kernel (3.4.5, sec_battery charging_current table,
  smb327_charger_function_control):
    dedicated charger (TA)   input 1000 mA, fast charge 1550 -> 1200 mA (the chip's maximum),
                             command register "AC + USB" bits (3 << 2)
    anything else            input 500 mA, fast charge 500 mA, command register AC bit (2 << 2)
    always                   float 4.32 V, termination 200 mA, FUNC_CTRL_A 0xDA, FUNC_CTRL_B 0x6E
  The MUIC can miss a cable that was plugged in before a cold start; like the 4.19 extcon driver,
  the BC1.2 detection is started again at the first poll.

  Temperature (88PM822 GPADC2 thermistor, as goyabatt): charging stops at 56 C or above and below
  1 C, and starts again under 46 C / from 4 C (the stock "LPM" thresholds). If the thermistor
  cannot be read, the slow (500 mA) profile is used.

  The state is kept in the "ChargerStatus" variable, rewritten at every poll (every 2 s):
    STATUS_C=0x.. IRQ_C=0x.. cable=ta|usb|cdp|none|? temp=<0.1 C or ?> in=<mA> fast=<mA> stop=<0|1>

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/Pm822Lib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Pxa988.h>

#define PIN_EN         98
#define MFPR_CHG_SCL   0x011C
#define MFPR_CHG_SDA   0x0120
#define MFPR_CHG_EN    0x0234
#define MFPR_MUIC_SCL  0x01A0
#define MFPR_MUIC_SDA  0x01A4

#define GPIO_GPDR_OFF  0x0C
#define GPIO_GPSR_OFF  0x18
#define GPIO_GPCR_OFF  0x24

#define SMB_ADDR  0x34

#define SMB_CHARGE_CURRENT  0x00
#define SMB_INPUT_LIMIT     0x01
#define SMB_FLOAT_VOLTAGE   0x02
#define SMB_FUNC_CTRL_A     0x03
#define SMB_FUNC_CTRL_B     0x04
#define SMB_FUNC_CTRL_C     0x05
#define SMB_OTG_LDO_CTRL    0x06
#define SMB_VARIOUS_FUNCS   0x07
#define SMB_IRQ_CLEAR       0x30
#define SMB_COMMAND         0x31
#define SMB_STATUS_C        0x36
#define SMB_IRQ_STATUS_C    0x37

#define CMD_ALLOW_WRITE     BIT7
#define CMD_CHARGE_DISABLE  BIT4
#define CMD_AC_MODE         BIT3
#define CMD_USB_MODE        BIT2

#define IRQ_C_WATCHDOG      BIT7

#define FLOAT_UV            4320000U

#define MUIC_ADDR           0x14
#define MUIC_CONTROL1       0x02
#define MUIC_DEV1           0x0A
#define CTRL1_CHGTYP        BIT5
#define CTRL1_USB_CHD_EN    BIT6
#define DEV1_SDP            BIT2
#define DEV1_CDP            BIT5
#define DEV1_DCP            BIT6

// 88PM822 GPADC (page 0x32)
#define PM_GPADC_PAGE       0x32
#define GP_MEAS_EN1         0x01
#define GP_MEAS_EN2         0x02
#define GP_MISC2            0x06
#define GP_BIAS             0x0D
#define GP_BIAS_ENA1        0x14
#define GP_GPADC2           0x58

#define TEMP_HIGH_STOP      560
#define TEMP_HIGH_RESUME    460
#define TEMP_LOW_STOP       10
#define TEMP_LOW_RESUME     40
#define TEMP_UNKNOWN        0x7FFFFFFF

typedef enum {
  CableUnknown,
  CableNone,
  CableUsb,
  CableCdp,
  CableTa
} CABLE;

STATIC CONST CHAR8  *mCableName[] = { "?", "none", "usb", "cdp", "ta" };

typedef struct {
  UINTN    Scl;
  UINTN    Sda;
} BUS;

STATIC CONST BUS  mChgBus  = { 16, 17 };
STATIC CONST BUS  mMuicBus = { 49, 50 };

STATIC EFI_EVENT  mTimer;
STATIC BOOLEAN    mConfigured;
STATIC BOOLEAN    mKicked;
STATIC BOOLEAN    mStopped;
STATIC UINTN      mInMa, mFastMa;
STATIC CABLE      mCable = CableUnknown;
STATIC UINT8      mBias;
STATIC CHAR8      mReport[200];

//
// ---- GPIO bit-bang I2C (open drain: low = drive 0, high = release to the pull-up) ----
//
STATIC
VOID
Gpio (
  IN UINTN    Pin,
  IN UINTN    RegOff,
  IN BOOLEAN  Set
  )
{
  UINTN  Reg = GPIO_BANK (Pin) + RegOff;

  if (Set) {
    MmioOr32 (Reg, 1U << (Pin % 32));
  } else {
    MmioAnd32 (Reg, ~(1U << (Pin % 32)));
  }
}

STATIC VOID SclLow (CONST BUS *B)  { Gpio (B->Scl, GPIO_GPCR_OFF, TRUE); Gpio (B->Scl, GPIO_GPDR_OFF, TRUE); }
STATIC VOID SclHigh (CONST BUS *B) { Gpio (B->Scl, GPIO_GPDR_OFF, FALSE); }
STATIC VOID SdaLow (CONST BUS *B)  { Gpio (B->Sda, GPIO_GPCR_OFF, TRUE); Gpio (B->Sda, GPIO_GPDR_OFF, TRUE); }
STATIC VOID SdaHigh (CONST BUS *B) { Gpio (B->Sda, GPIO_GPDR_OFF, FALSE); }

STATIC
BOOLEAN
SdaRead (
  IN CONST BUS  *B
  )
{
  return (MmioRead32 (GPIO_BANK (B->Sda) + GPIO_GPLR) & (1U << (B->Sda % 32))) != 0;
}

#define HALF_US  5

STATIC
VOID
I2cStart (
  IN CONST BUS  *B
  )
{
  SdaHigh (B);
  SclHigh (B);
  MicroSecondDelay (HALF_US);
  SdaLow (B);
  MicroSecondDelay (HALF_US);
  SclLow (B);
}

STATIC
VOID
I2cStop (
  IN CONST BUS  *B
  )
{
  SdaLow (B);
  MicroSecondDelay (HALF_US);
  SclHigh (B);
  MicroSecondDelay (HALF_US);
  SdaHigh (B);
  MicroSecondDelay (HALF_US);
}

// returns TRUE if the slave ACKed
STATIC
BOOLEAN
I2cWriteByte (
  IN CONST BUS  *B,
  IN UINT8      Byte
  )
{
  UINTN    Bit;
  BOOLEAN  Ack;

  for (Bit = 0; Bit < 8; Bit++) {
    if (Byte & 0x80) {
      SdaHigh (B);
    } else {
      SdaLow (B);
    }

    Byte <<= 1;
    MicroSecondDelay (HALF_US);
    SclHigh (B);
    MicroSecondDelay (HALF_US);
    SclLow (B);
  }

  SdaHigh (B);
  MicroSecondDelay (HALF_US);
  SclHigh (B);
  MicroSecondDelay (HALF_US);
  Ack = !SdaRead (B);
  SclLow (B);
  return Ack;
}

STATIC
UINT8
I2cReadByte (
  IN CONST BUS  *B
  )
{
  UINTN  Bit;
  UINT8  Byte = 0;

  SdaHigh (B);
  for (Bit = 0; Bit < 8; Bit++) {
    MicroSecondDelay (HALF_US);
    SclHigh (B);
    MicroSecondDelay (HALF_US);
    Byte = (UINT8)((Byte << 1) | (SdaRead (B) ? 1 : 0));
    SclLow (B);
  }

  SdaHigh (B);                                   // NAK: single-byte reads only
  MicroSecondDelay (HALF_US);
  SclHigh (B);
  MicroSecondDelay (HALF_US);
  SclLow (B);
  SdaHigh (B);
  return Byte;
}

STATIC
EFI_STATUS
BusWriteRaw (
  IN CONST BUS  *B,
  IN UINT8      Addr,
  IN UINT8      Reg,
  IN UINT8      Val
  )
{
  EFI_STATUS  Status = EFI_DEVICE_ERROR;

  I2cStart (B);
  if (I2cWriteByte (B, Addr << 1) && I2cWriteByte (B, Reg) && I2cWriteByte (B, Val)) {
    Status = EFI_SUCCESS;
  }

  I2cStop (B);
  return Status;
}

STATIC
EFI_STATUS
BusRead (
  IN  CONST BUS  *B,
  IN  UINT8      Addr,
  IN  UINT8      Reg,
  OUT UINT8      *Val
  )
{
  EFI_STATUS  Status = EFI_DEVICE_ERROR;

  I2cStart (B);
  if (I2cWriteByte (B, Addr << 1) && I2cWriteByte (B, Reg)) {
    I2cStart (B);                                // repeated start (SMBus read byte)
    if (I2cWriteByte (B, (Addr << 1) | 1)) {
      *Val   = I2cReadByte (B);
      Status = EFI_SUCCESS;
    }
  }

  I2cStop (B);
  return Status;
}

STATIC EFI_STATUS SmbRead (UINT8 Reg, UINT8 *Val)     { return BusRead (&mChgBus, SMB_ADDR, Reg, Val); }
STATIC EFI_STATUS SmbWriteRaw (UINT8 Reg, UINT8 Val)  { return BusWriteRaw (&mChgBus, SMB_ADDR, Reg, Val); }

// write + verify, like smb328_write()
STATIC
EFI_STATUS
SmbWrite (
  IN UINT8  Reg,
  IN UINT8  Val
  )
{
  UINT8       Rb;
  EFI_STATUS  Status;

  Status = SmbWriteRaw (Reg, Val);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = SmbRead (Reg, &Rb);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return (Rb == Val) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

// 500..1200 mA in 100 mA steps -> 0..7 (smb327_set_fast_charging_current / input limit)
STATIC
UINT8
CurrentCode (
  IN UINTN  Ma
  )
{
  if (Ma < 500) {
    return 0;
  }

  if (Ma > 1200) {
    return 7;
  }

  return (UINT8)((Ma - 500) / 100);
}

#define TRY(x)  do { Status = (x); if (EFI_ERROR (Status)) { Step = __LINE__; goto Close; } } while (0)

// smb327_charger_function_control() + smb327_set_charge_enable()
STATIC
EFI_STATUS
SmbConfigure (
  IN UINTN    InMa,
  IN UINTN    FastMa,
  IN BOOLEAN  Ta,
  IN BOOLEAN  Enable
  )
{
  EFI_STATUS  Status, CloseStatus;
  UINT8       Cmd, V, FloatCode;
  UINTN       Step = 0;

  FloatCode = (UINT8)((FLOAT_UV / 1000 - 3460) / 20);

  Status = SmbRead (SMB_COMMAND, &Cmd);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Cmd    = (UINT8)((Cmd | CMD_ALLOW_WRITE | CMD_CHARGE_DISABLE) & ~(CMD_AC_MODE | CMD_USB_MODE));
  Status = SmbWrite (SMB_COMMAND, Cmd);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  TRY (SmbWrite (SMB_FUNC_CTRL_C, 0x00));
  TRY (SmbWrite (SMB_FUNC_CTRL_B, 0x6E));
  TRY (SmbWrite (SMB_FUNC_CTRL_A, 0xDA));

  TRY (SmbRead (SMB_FLOAT_VOLTAGE, &V));
  TRY (SmbWrite (SMB_FLOAT_VOLTAGE, (UINT8)((V & ~0x7E) | (FloatCode << 1))));

  TRY (SmbRead (SMB_CHARGE_CURRENT, &V));                      // fast charge, 200 mA termination
  TRY (SmbWrite (SMB_CHARGE_CURRENT, (UINT8)((V & 0x18) | (CurrentCode (FastMa) << 5) | 0x07)));

  TRY (SmbRead (SMB_INPUT_LIMIT, &V));                         // input current limit
  TRY (SmbWrite (SMB_INPUT_LIMIT, (UINT8)((V & 0x18) | (CurrentCode (InMa) << 5))));

  TRY (SmbRead (SMB_VARIOUS_FUNCS, &V));
  TRY (SmbWrite (SMB_VARIOUS_FUNCS, (UINT8)((V & 0x1F) | 0xE0)));

  TRY (SmbRead (SMB_OTG_LDO_CTRL, &V));                        // bit 5 set = OTG boost: never here
  TRY (SmbWrite (SMB_OTG_LDO_CTRL, (UINT8)(V & ~BIT5)));

  Cmd |= Ta ? (CMD_AC_MODE | CMD_USB_MODE) : CMD_AC_MODE;

Close:
  CloseStatus = SmbWrite (SMB_COMMAND, (UINT8)(Cmd & ~CMD_ALLOW_WRITE));
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Charger: configure failed at line %u: %r\n", Step, Status));
    return Status;
  }

  if (EFI_ERROR (CloseStatus)) {
    return CloseStatus;
  }

  if (!Enable) {
    return EFI_SUCCESS;
  }

  Cmd = (UINT8)(Cmd & ~(CMD_ALLOW_WRITE | CMD_CHARGE_DISABLE));
  return SmbWrite (SMB_COMMAND, Cmd);
}

//
// ---- MUIC ----
//
STATIC
VOID
MuicKick (
  VOID
  )
{
  UINT8  C;

  // restart BC1.2 charger detection, as extcon-rt8973a does at boot
  if (EFI_ERROR (BusRead (&mMuicBus, MUIC_ADDR, MUIC_CONTROL1, &C))) {
    return;
  }

  BusWriteRaw (&mMuicBus, MUIC_ADDR, MUIC_CONTROL1, (UINT8)(C & ~(CTRL1_CHGTYP | CTRL1_USB_CHD_EN)));
  MicroSecondDelay (50);
  BusWriteRaw (&mMuicBus, MUIC_ADDR, MUIC_CONTROL1, (UINT8)(C | CTRL1_CHGTYP | CTRL1_USB_CHD_EN));
}

STATIC
CABLE
MuicCable (
  VOID
  )
{
  UINT8  Dev1;

  if (EFI_ERROR (BusRead (&mMuicBus, MUIC_ADDR, MUIC_DEV1, &Dev1))) {
    return CableUnknown;
  }

  if (Dev1 & DEV1_DCP) {
    return CableTa;
  }

  if (Dev1 & DEV1_CDP) {
    return CableCdp;
  }

  if (Dev1 & DEV1_SDP) {
    return CableUsb;
  }

  return CableNone;
}

//
// ---- battery temperature (88PM822 GPADC2, goyabatt's method) ----
//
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

  Old    = gBS->RaiseTPL (TPL_NOTIFY);           // the keypad reads the PMIC at TPL_NOTIFY
  Status = Pm822Read (Page, Reg, Val);
  gBS->RestoreTPL (Old);
  return !EFI_ERROR (Status);
}

STATIC
BOOLEAN
PmUpdate (
  IN UINT8  Page,
  IN UINT8  Reg,
  IN UINT8  Mask,
  IN UINT8  Val
  )
{
  EFI_TPL     Old;
  EFI_STATUS  Status;
  UINT8       V;

  Old    = gBS->RaiseTPL (TPL_NOTIFY);
  Status = Pm822Read (Page, Reg, &V);
  if (!EFI_ERROR (Status) && ((V & Mask) != Val)) {
    Status = Pm822Write (Page, Reg, (UINT8)((V & ~Mask) | Val));
  }

  gBS->RestoreTPL (Old);
  return !EFI_ERROR (Status);
}

// thermistor resistance (ohm) every 5 C from -25 C to +75 C
STATIC CONST UINT32  mNtc[] = {
  199440, 153835, 119858, 94275, 74819, 59883, 48314, 39277, 32160, 26513, 22000,
  18249,  15230,  12784,  10790, 9155,  7806,  6689,  5757,  4977,  4321
};

STATIC
INTN
ReadTemp (
  VOID
  )
{
  STATIC CONST UINT8  Biases[] = { 6, 12, 3, 2, 1 };
  INTN                I;
  UINTN               K, N = ARRAY_SIZE (mNtc);
  UINT8               Bias, B0, B1, Old = 0;
  UINT32              Raw, Mv, Ohm;

  for (I = -1; I < (INTN)ARRAY_SIZE (Biases); I++) {
    if ((I < 0) && (mBias == 0)) {
      continue;
    }

    Bias = (I < 0) ? mBias : Biases[I];
    if ((I >= 0) && (Bias == mBias)) {
      continue;
    }

    PmRead (PM_GPADC_PAGE, GP_BIAS, &Old);
    if (!PmUpdate (PM_GPADC_PAGE, GP_BIAS, 0x0F, Bias)) {
      return TEMP_UNKNOWN;
    }

    if ((Old & 0x0F) != Bias) {
      MicroSecondDelay (50000);
    }

    if (!PmRead (PM_GPADC_PAGE, GP_GPADC2, &B0) || !PmRead (PM_GPADC_PAGE, GP_GPADC2 + 1, &B1)) {
      return TEMP_UNKNOWN;
    }

    Raw = ((UINT32)B0 << 4) | (B1 & 0x0F);
    if ((Raw == 0xFFF) && (Bias == 1)) {
      mBias = Bias;
      return -250;
    }

    if ((Raw == 0) || (Raw == 0xFFF)) {
      continue;
    }

    Mv = (Raw * 700) >> 11;
    if ((Bias == 12) && (Mv <= 300)) {
      mBias = Bias;
      return 700;
    }

    if ((Bias == 1) && (Mv >= 1250)) {
      mBias = Bias;
      return -250;
    }

    if ((Mv <= 300) || (Mv >= 1250)) {
      continue;
    }

    Ohm = Mv * 1000 / (Bias * 5U + 1);
    if ((Ohm > mNtc[0]) || (Ohm < mNtc[N - 1])) {
      continue;
    }

    for (K = 1; K < N - 1 && Ohm < mNtc[K]; K++) {
    }

    mBias = Bias;
    return (-25 + 5 * (INTN)(K - 1)) * 10 + (INTN)((mNtc[K - 1] - Ohm) * 50 / (mNtc[K - 1] - mNtc[K]));
  }

  return TEMP_UNKNOWN;
}

STATIC
VOID
Report (
  IN UINT8  Stat,
  IN UINT8  Irq,
  IN INTN   Temp
  )
{
  CHAR8  T[16];

  if (Temp == TEMP_UNKNOWN) {
    AsciiStrCpyS (T, sizeof (T), "?");
  } else {
    AsciiSPrint (T, sizeof (T), "%d", Temp);
  }

  AsciiSPrint (
    mReport,
    sizeof (mReport),
    "STATUS_C=0x%02x IRQ_C=0x%02x cable=%a temp=%a in=%u fast=%u stop=%d",
    Stat,
    Irq,
    mCableName[mCable],
    T,
    mInMa,
    mFastMa,
    mStopped ? 1 : 0
    );
  gRT->SetVariable (
         L"ChargerStatus",
         &gPxa988TokenSpaceGuid,
         EFI_VARIABLE_BOOTSERVICE_ACCESS,
         AsciiStrLen (mReport) + 1,
         mReport
         );
}

STATIC
VOID
EFIAPI
OnTimer (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT8       Stat = 0, Irq = 0;
  EFI_STATUS  Status;
  CABLE       Cable;
  INTN        Temp;
  BOOLEAN     Stop, Ta;
  UINTN       InMa, FastMa;

  if (!mKicked) {
    mKicked = TRUE;
    MuicKick ();
    MicroSecondDelay (20000);
  }

  Cable = MuicCable ();
  Temp  = ReadTemp ();

  Stop = mStopped;
  if (Temp != TEMP_UNKNOWN) {
    if ((Temp >= TEMP_HIGH_STOP) || (Temp < TEMP_LOW_STOP)) {
      Stop = TRUE;
    } else if ((Temp <= TEMP_HIGH_RESUME) && (Temp >= TEMP_LOW_RESUME)) {
      Stop = FALSE;
    }
  }

  Ta     = (Cable == CableTa) && (Temp != TEMP_UNKNOWN);
  InMa   = Ta ? 1000 : 500;
  FastMa = Ta ? 1200 : 500;

  if ((Cable != mCable) || (Stop != mStopped) || (InMa != mInMa) || (FastMa != mFastMa)) {
    mConfigured = FALSE;
  }

  mCable   = Cable;
  mStopped = Stop;
  mInMa    = InMa;
  mFastMa  = FastMa;

  if (!mConfigured) {
    if ((mCable != CableNone) && (mCable != CableUnknown) && !mStopped) {
      SmbWriteRaw (SMB_IRQ_CLEAR, 0xFF);           // new session: clear latched faults
    }

    Status = SmbConfigure (InMa, FastMa, Ta, !Stop);
    if (EFI_ERROR (Status)) {
      Report (0xFF, 0xFF, Temp);
      return;
    }

    mConfigured = TRUE;
    DEBUG ((DEBUG_INFO, "Charger: cable %a, input %u mA, fast %u mA, %a\n", mCableName[mCable], InMa, FastMa, Stop ? "stopped" : "charging"));
  }

  Status = SmbRead (SMB_IRQ_STATUS_C, &Irq);
  if (!EFI_ERROR (Status) && ((Irq & IRQ_C_WATCHDOG) != 0)) {
    // the charger watchdog fired: clear it and program the charger again (as the vendor driver does)
    SmbWriteRaw (SMB_IRQ_CLEAR, 0xFF);
    mConfigured = FALSE;
  }

  Status = SmbRead (SMB_STATUS_C, &Stat);
  if (EFI_ERROR (Status)) {
    mConfigured = FALSE;
    Stat        = 0xFF;
  }

  Report (Stat, Irq, Temp);
}

EFI_STATUS
EFIAPI
ChargerInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  // GPIO block clock (normally already on)
  MmioOr32 (APBC_GPIO, APBC_APBCLK | APBC_FNCLK);

  // pins as GPIO (AF0): charger SCL/SDA with pull-ups, EN without; MUIC SCL/SDA as the 4.19 DT
  MmioAndThenOr32 (PXA988_MFPR_BASE + MFPR_CHG_SCL, ~(UINT32)(MFPR_PULL_MASK | MFPR_AF_MASK), MFPR_PULL_UP);
  MmioAndThenOr32 (PXA988_MFPR_BASE + MFPR_CHG_SDA, ~(UINT32)(MFPR_PULL_MASK | MFPR_AF_MASK), MFPR_PULL_UP);
  MmioAnd32 (PXA988_MFPR_BASE + MFPR_CHG_EN, ~(UINT32)(MFPR_PULL_MASK | MFPR_AF_MASK));
  MmioAnd32 (PXA988_MFPR_BASE + MFPR_MUIC_SCL, ~(UINT32)MFPR_AF_MASK);
  MmioAnd32 (PXA988_MFPR_BASE + MFPR_MUIC_SDA, ~(UINT32)MFPR_AF_MASK);

  SclHigh (&mChgBus);
  SdaHigh (&mChgBus);
  SclHigh (&mMuicBus);
  SdaHigh (&mMuicBus);

  // GPADC: state machine, VBAT and GPADC2 measurement, thermistor bias on (normally already set)
  PmUpdate (PM_GPADC_PAGE, GP_MISC2, 0x03, 0x03);
  PmUpdate (PM_GPADC_PAGE, GP_MEAS_EN1, 0x04, 0x04);
  PmUpdate (PM_GPADC_PAGE, GP_MEAS_EN2, 0x10, 0x10);
  PmUpdate (PM_GPADC_PAGE, GP_BIAS_ENA1, 0x44, 0x44);

  // CHG_EN is "active low" in the vendor DT: drive it low to enable.
  Gpio (PIN_EN, GPIO_GPCR_OFF, TRUE);
  Gpio (PIN_EN, GPIO_GPDR_OFF, TRUE);

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnTimer, NULL, &mTimer);
  if (!EFI_ERROR (Status)) {
    Status = gBS->SetTimer (mTimer, TimerPeriodic, 2 * 10000000ULL);       // every 2 s
  }

  return Status;
}
