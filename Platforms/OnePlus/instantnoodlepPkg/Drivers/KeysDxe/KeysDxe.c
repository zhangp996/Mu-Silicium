/** @file
  Minimal physical-key driver for the OnePlus 8 Pro (IN2020), with an on-screen
  self-diagnostic mode.

  Keys are read from the pm8150 PMIC through the SPMI PMIC arbiter and exposed
  as EFI_SIMPLE_TEXT_INPUT_PROTOCOL.  Nothing here depends on a vendor DXE
  driver.

  Register and bit-field sources (all public, all from this device's own data):

  * SPMI PMIC arbiter, version 7.  drivers/spmi/spmi-pmic-arb.c:
      core:   PMIC_ARB_VERSION 0x0000, PMIC_ARB_FEATURES 0x0004 (APID count,
              bits 10:0), APID->PPID map 0x2000 + 4*apid (v7), PPID bits 11:0,
              PPID = (sid << 8) | (addr >> 8).
      obsrvr: observer channel at 0x8000*ee + 0x20*apid, CMD 0x00,
              STATUS 0x08 (bit 0 DONE), WDATA0 0x10, RDATA0 0x18.
      command (fmt_cmd_v2): (opc << 27) | ((addr & 0xff) << 4) | (bc & 7),
              opc READ = 15, WRITE = 14.
      cnfg: APID owner table 4*apid, low 3 bits = EE.
    Block addresses from /soc/qcom,spmi@c440000 reg-names: core 0xc440000,
    obsrvr 0xe600000, cnfg 0xc40a000; qcom,ee = 0.

  * pm8150 GPIO.  drivers/pinctrl/qcom/pinctrl-spmi-gpio.c:
      The pm8150 gpio controller is pinctrl@c000 under qcom,pm8150@0 (SPMI
      slave 0; reg = 0xc000 0xa00 in the device tree), each pin 0x100 apart,
      so GPIO6 is 0xc500 and GPIO7 is 0xc600.  The live input level is
      PMIC_MPP_REG_RT_STS = 0x10, bit 0 (the modern driver reads RT_STS, not
      STATUS1 0x08).  Input setup: MODE_CTL 0x40 = 0 (digital input, normal),
      DIG_PULL_CTL 0x42 = 0 (30 uA pull-up), EN_CTL 0x46 = 0x80 (master enable).
    Keys: /soc/gpio_keys/vol_up  = <&pm8150_gpios 6 GPIO_ACTIVE_LOW>, code 0x73
          /soc/gpio_keys/vol_down= <&pm8150_gpios 7 GPIO_ACTIVE_LOW>, code 0x72
    (data/partitions/fdt.dtb), so a pressed key reads 0.

  * Power key.  drivers/input/misc/qpnp-power-on.c:
      QPNP_PON_RT_STS = base + 0x10, bit 0 = KPDPWR_N, bit 1 = RESIN_N, both
      active-low.  PON is qcom,power-on@800, so KPDPWR is at 0x810.

  Mapping: volume up -> SCAN_UP, volume down -> SCAN_DOWN, power -> Enter.
  Each key is read independently and failures only disable that key.

  Copyright (c) 2026, IN2020 firmware bring-up.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Protocol/SimpleTextIn.h>

#define SPMI_CORE_BASE    0x0C440000ULL
#define SPMI_OBS_BASE     0x0E600000ULL
#define SPMI_CNFG_BASE    0x0C40A000ULL
#define SPMI_EE           0

#define PMIC_ARB_VERSION      0x0000
#define PMIC_ARB_FEATURES     0x0004
#define PMIC_ARB_APID_MAP     0x2000
#define PMIC_ARB_APID_MASK    0x7FF
#define PMIC_ARB_PPID_SHIFT   8
#define PMIC_ARB_PPID_MASK    0xFFF
#define PMIC_ARB_OP_READ      15
#define PMIC_ARB_OP_WRITE     14
#define PMIC_ARB_CMD          0x00
#define PMIC_ARB_STATUS       0x08
#define PMIC_ARB_STATUS_DONE  BIT0
#define PMIC_ARB_WDATA0       0x10
#define PMIC_ARB_RDATA0       0x18
#define PMIC_ARB_OBS_OFFSET(Ee, Apid)  (0x8000u * (Ee) + 0x20u * (Apid))
#define PMIC_ARB_PPID(Sid, Addr)       (((UINT16)(Sid) << 8) | ((Addr) >> 8))

//
// pm8150 (SPMI slave 0): GPIO block 0xc000, PON 0x800.
//
#define PMIC_SID            0
#define GPIO6_RT_STS_ADDR   0xC510   // 0xc500 + PMIC_MPP_REG_RT_STS 0x10
#define GPIO7_RT_STS_ADDR   0xC610
#define GPIO6_STS1_ADDR     0xC508   // diagnostic only
#define GPIO7_STS1_ADDR     0xC608
#define GPIO6_BASE          0xC500
#define GPIO7_BASE          0xC600
#define GPIO_MODE_CTL       0x0040
#define GPIO_PULL_CTL       0x0042
#define GPIO_EN_CTL         0x0046
#define PON_RT_STS_ADDR     0x0810
#define PON_KPDPWR_BIT      BIT0
#define GPIO_IN_BIT         BIT0

#define KEY_SCAN_UP         0x01
#define KEY_SCAN_DOWN       0x02
#define UNICODE_ENTER       0x000D

#define KEY_QUEUE_SIZE      16
#define DIAG_TICKS          120      // 120 * 250 ms = 30 s

STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL  mSimpleTextIn;
STATIC EFI_EVENT                       mTimer;
STATIC EFI_EVENT                       mWaitForKey;
STATIC UINT16                          mApidGpio6;
STATIC UINT16                          mApidGpio7;
STATIC UINT16                          mApidPon;
STATIC UINT16                          mApid2Gpio6;
STATIC UINT16                          mApid2Gpio7;
STATIC UINT32                          mTmpMap;
STATIC UINT32                          mTmpOwner;
STATIC UINT32                          mMapGpio6;
STATIC UINT32                          mMapGpio7;
STATIC UINT32                          mMapPon;
STATIC UINT32                          mOwnerGpio6;
STATIC UINT32                          mOwnerGpio7;
STATIC UINT32                          mOwnerPon;
STATIC UINT32                          mArbVersion;
STATIC UINT32                          mApidCount;
STATIC UINT32                          mPollCount;
STATIC UINT32                          mErrorCount;
STATIC UINT32                          mTick;
STATIC BOOLEAN                         mReady;

STATIC UINT8  mModeBefore6;
STATIC UINT8  mModeAfter6;
STATIC UINT8  mPull6;
STATIC UINT8  mEn6;
STATIC UINT8  mModeBefore7;
STATIC UINT8  mModeAfter7;
STATIC UINT8  mPull7;
STATIC UINT8  mEn7;

STATIC EFI_INPUT_KEY  mQueue[KEY_QUEUE_SIZE];
STATIC UINTN          mQueueHead;
STATIC UINTN          mQueueTail;

STATIC BOOLEAN  mPrevVolUp;
STATIC BOOLEAN  mPrevVolDown;
STATIC BOOLEAN  mPrevPower;
STATIC UINT8    mLastGpio6;
STATIC UINT8    mLastGpio7;
STATIC UINT8    mLastPon;
STATIC UINT8    mLastGpio6Sts1;
STATIC UINT8    mLastGpio7Sts1;

STATIC CHAR16  mLine[160];

STATIC
VOID
DiagLine (
  IN CONST CHAR16  *Format,
  ...
  )
{
  VA_LIST  Marker;

  if ((gST == NULL) || (gST->ConOut == NULL)) {
    return;
  }

  VA_START (Marker, Format);
  UnicodeVSPrint (mLine, sizeof (mLine), Format, Marker);
  VA_END (Marker);
  gST->ConOut->OutputString (gST->ConOut, mLine);
}

STATIC
VOID
DiagPrint (
  VOID
  )
{
  if ((gST == NULL) || (gST->ConOut == NULL)) {
    return;
  }

  gST->ConOut->SetCursorPosition (gST->ConOut, 0, 0);
  DiagLine (L"KEYS-DIAG t=%d.%02ds poll=%d spmi_err=%d           \r\n",
            mTick / 4, (mTick % 4) * 25, mPollCount, mErrorCount);
  DiagLine (L"arb ver=%08x apid_count=%d core=%08x obs=%08x\r\n",
            mArbVersion, mApidCount, (UINT32)SPMI_CORE_BASE, (UINT32)SPMI_OBS_BASE);
  DiagLine (L"gpio6 ppid=%03x apid=%d map=%08x owner=%x\r\n",
            PMIC_ARB_PPID (PMIC_SID, GPIO6_RT_STS_ADDR),
            (INT32)((mApidGpio6 == 0xFFFF) ? -1 : mApidGpio6), mMapGpio6, mOwnerGpio6);
  DiagLine (L"gpio7 ppid=%03x apid=%d map=%08x owner=%x\r\n",
            PMIC_ARB_PPID (PMIC_SID, GPIO7_RT_STS_ADDR),
            (INT32)((mApidGpio7 == 0xFFFF) ? -1 : mApidGpio7), mMapGpio7, mOwnerGpio7);
  DiagLine (L"pon   ppid=%03x apid=%d map=%08x owner=%x\r\n",
            PMIC_ARB_PPID (PMIC_SID, PON_RT_STS_ADDR),
            (INT32)((mApidPon == 0xFFFF) ? -1 : mApidPon), mMapPon, mOwnerPon);
  DiagLine (L"sid2 gpio6 apid=%d gpio7 apid=%d (pm8150b; keys on sid0)\r\n",
            (INT32)((mApid2Gpio6 == 0xFFFF) ? -1 : mApid2Gpio6),
            (INT32)((mApid2Gpio7 == 0xFFFF) ? -1 : mApid2Gpio7));
  DiagLine (L"raw RTSTS g6=%02x g7=%02x pon=%02x  STS1 g6=%02x g7=%02x\r\n",
            mLastGpio6, mLastGpio7, mLastPon, mLastGpio6Sts1, mLastGpio7Sts1);
  DiagLine (L"parsed volup=%d voldn=%d power=%d\r\n",
            mPrevVolUp, mPrevVolDown, mPrevPower);
  DiagLine (L"ctrl g6 40=%02x->%02x 42=%02x 46=%02x | g7 40=%02x->%02x 42=%02x 46=%02x\r\n",
            mModeBefore6, mModeAfter6, mPull6, mEn6,
            mModeBefore7, mModeAfter7, mPull7, mEn7);
  DiagLine (L"press keys; values above should change              \r\n");
}

STATIC
UINT16
SpmiFindApid (
  IN  UINT8   Sid,
  IN  UINT16  Addr,
  OUT UINT32  *MapValue,
  OUT UINT32  *OwnerValue
  )
{
  UINT16  Index;
  UINT16  Wanted;
  UINT32  Map;
  UINT32  Owner;

  *MapValue   = 0;
  *OwnerValue = 0;
  Wanted      = PMIC_ARB_PPID (Sid, Addr);
  if (mApidCount == 0) {
    return 0xFFFF;
  }

  for (Index = 0; Index < mApidCount; Index++) {
    Map = MmioRead32 (SPMI_CORE_BASE + PMIC_ARB_APID_MAP + 4u * Index);
    if (((Map >> PMIC_ARB_PPID_SHIFT) & PMIC_ARB_PPID_MASK) != Wanted) {
      continue;
    }

    //
    // The observer read does not require the APID to be owned by our execution
    // environment: the mainline ppid_to_apid table keeps the first mapping when
    // no mapping for this EE exists, and the reference key driver also just
    // builds a PPID->APID table.  Take the first/any PPID match and record the
    // owner only for the diagnostic.  Requiring (owner & 7) == EE0 was wrong:
    // when the PMIC peripherals are owned by another EE the lookup returned
    // 0xFFFF and no key was ever read.
    //
    Owner       = MmioRead32 (SPMI_CNFG_BASE + 4u * Index);
    *MapValue   = Map;
    *OwnerValue = Owner;
    return Index;
  }

  return 0xFFFF;
}

STATIC
EFI_STATUS
SpmiCommand (
  IN  UINT16   Apid,
  IN  UINT16   Addr,
  IN  BOOLEAN  IsWrite,
  IN  UINT8    WriteValue,
  OUT UINT8    *ReadValue
  )
{
  UINTN   Offset;
  UINT32  Cmd;
  UINT32  Status;
  UINTN   Retry;
  UINT8   Data;

  Data = WriteValue;
  Offset = PMIC_ARB_OBS_OFFSET (SPMI_EE, Apid);
  if (Apid == 0xFFFF) {
    return EFI_DEVICE_ERROR;
  }

  if (IsWrite) {
    MmioWrite32 (SPMI_OBS_BASE + Offset + PMIC_ARB_WDATA0, Data);
    Cmd = ((UINT32)PMIC_ARB_OP_WRITE << 27) | ((UINT32)(Addr & 0xFF) << 4);
  } else {
    Cmd = ((UINT32)PMIC_ARB_OP_READ << 27) | ((UINT32)(Addr & 0xFF) << 4);
  }

  MmioWrite32 (SPMI_OBS_BASE + Offset + PMIC_ARB_CMD, Cmd);

  for (Retry = 0; Retry < 1000; Retry++) {
    Status = MmioRead32 (SPMI_OBS_BASE + Offset + PMIC_ARB_STATUS);
    if ((Status & PMIC_ARB_STATUS_DONE) != 0) {
      break;
    }
    gBS->Stall (1);
  }

  if (Retry == 1000) {
    mErrorCount++;
    return EFI_TIMEOUT;
  }

  if (ReadValue != NULL) {
    *ReadValue = (UINT8)MmioRead32 (SPMI_OBS_BASE + Offset + PMIC_ARB_RDATA0);
  }
  return EFI_SUCCESS;
}

STATIC
VOID
QueueKey (
  IN UINT16  ScanCode,
  IN CHAR16  UnicodeChar
  )
{
  UINTN  Next;

  Next = (mQueueHead + 1) % KEY_QUEUE_SIZE;
  if (Next == mQueueTail) {
    return;
  }

  ZeroMem (&mQueue[mQueueHead], sizeof (EFI_INPUT_KEY));
  mQueue[mQueueHead].ScanCode    = ScanCode;
  mQueue[mQueueHead].UnicodeChar = UnicodeChar;
  mQueueHead                     = Next;
  gBS->SignalEvent (mWaitForKey);
}

STATIC
VOID
EFIAPI
PollKeys (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT8    Gpio6;
  UINT8    Gpio7;
  UINT8    Pon;
  BOOLEAN  NewVolUp;
  BOOLEAN  NewVolDown;
  BOOLEAN  NewPower;

  if (!mReady) {
    return;
  }

  mPollCount++;

  if (!EFI_ERROR (SpmiCommand (mApidGpio6, GPIO6_RT_STS_ADDR, FALSE, 0, &Gpio6))) {
    mLastGpio6 = Gpio6;
    NewVolUp   = ((Gpio6 & GPIO_IN_BIT) == 0);
    if (NewVolUp && !mPrevVolUp) {
      QueueKey (KEY_SCAN_UP, 0);
    }
    mPrevVolUp = NewVolUp;
  }

  if (!EFI_ERROR (SpmiCommand (mApidGpio7, GPIO7_RT_STS_ADDR, FALSE, 0, &Gpio7))) {
    mLastGpio7 = Gpio7;
    NewVolDown = ((Gpio7 & GPIO_IN_BIT) == 0);
    if (NewVolDown && !mPrevVolDown) {
      QueueKey (KEY_SCAN_DOWN, 0);
    }
    mPrevVolDown = NewVolDown;
  }

  if (!EFI_ERROR (SpmiCommand (mApidPon, PON_RT_STS_ADDR, FALSE, 0, &Pon))) {
    mLastPon = Pon;
    NewPower = ((Pon & PON_KPDPWR_BIT) == 0);
    if (NewPower && !mPrevPower) {
      QueueKey (0, UNICODE_ENTER);
    }
    mPrevPower = NewPower;
  }

  (VOID)SpmiCommand (mApidGpio6, GPIO6_STS1_ADDR, FALSE, 0, &mLastGpio6Sts1);
  (VOID)SpmiCommand (mApidGpio7, GPIO7_STS1_ADDR, FALSE, 0, &mLastGpio7Sts1);

  if (mTick < DIAG_TICKS) {
    DiagPrint ();
  }
  mTick++;
}

STATIC
EFI_STATUS
EFIAPI
KeysReset (
  IN EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  IN BOOLEAN                         ExtendedVerification
  )
{
  mQueueHead = 0;
  mQueueTail = 0;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
KeysReadKeyStroke (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  OUT EFI_INPUT_KEY                   *Key
  )
{
  if (mQueueTail == mQueueHead) {
    return EFI_NOT_READY;
  }

  CopyMem (Key, &mQueue[mQueueTail], sizeof (EFI_INPUT_KEY));
  mQueueTail = (mQueueTail + 1) % KEY_QUEUE_SIZE;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
KeysEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  mSimpleTextIn.Reset         = KeysReset;
  mSimpleTextIn.ReadKeyStroke = KeysReadKeyStroke;

  Status = gBS->CreateEvent (0, 0, NULL, NULL, &mWaitForKey);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  mSimpleTextIn.WaitForKey = mWaitForKey;

  mArbVersion = MmioRead32 (SPMI_CORE_BASE + PMIC_ARB_VERSION);
  mApidCount  = MmioRead32 (SPMI_CORE_BASE + PMIC_ARB_FEATURES) & PMIC_ARB_APID_MASK;

  mApidGpio6 = SpmiFindApid (PMIC_SID, GPIO6_RT_STS_ADDR, &mMapGpio6, &mOwnerGpio6);
  mApidGpio7 = SpmiFindApid (PMIC_SID, GPIO7_RT_STS_ADDR, &mMapGpio7, &mOwnerGpio7);
  mApidPon   = SpmiFindApid (PMIC_SID, PON_RT_STS_ADDR, &mMapPon, &mOwnerPon);

  //
  // Diagnostic only: the same PPIDs on SPMI slave 2 (pm8150b).  The key pins
  // are under pm8150@0 in the device tree, but print this so a "sid=2" guess
  // can be ruled in or out from the screen.
  //
  mApid2Gpio6 = SpmiFindApid (2, GPIO6_RT_STS_ADDR, &mTmpMap, &mTmpOwner);
  mApid2Gpio7 = SpmiFindApid (2, GPIO7_RT_STS_ADDR, &mTmpMap, &mTmpOwner);

  //
  // Force the key pins to digital input with a 30 uA pull-up and enable them,
  // then read the control registers back for the diagnostic.  Values follow
  // the mainline pinctrl-spmi-gpio driver (digital input = 0, pull-up 30 uA =
  // 0, master enable = bit 7).
  //
  (VOID)SpmiCommand (mApidGpio6, GPIO6_BASE + GPIO_MODE_CTL, FALSE, 0, &mModeBefore6);
  (VOID)SpmiCommand (mApidGpio6, GPIO6_BASE + GPIO_MODE_CTL, TRUE, 0x00, NULL);
  (VOID)SpmiCommand (mApidGpio6, GPIO6_BASE + GPIO_MODE_CTL, FALSE, 0, &mModeAfter6);
  (VOID)SpmiCommand (mApidGpio6, GPIO6_BASE + GPIO_PULL_CTL, TRUE, 0x00, NULL);
  (VOID)SpmiCommand (mApidGpio6, GPIO6_BASE + GPIO_PULL_CTL, FALSE, 0, &mPull6);
  (VOID)SpmiCommand (mApidGpio6, GPIO6_BASE + GPIO_EN_CTL, TRUE, 0x80, NULL);
  (VOID)SpmiCommand (mApidGpio6, GPIO6_BASE + GPIO_EN_CTL, FALSE, 0, &mEn6);

  (VOID)SpmiCommand (mApidGpio7, GPIO7_BASE + GPIO_MODE_CTL, FALSE, 0, &mModeBefore7);
  (VOID)SpmiCommand (mApidGpio7, GPIO7_BASE + GPIO_MODE_CTL, TRUE, 0x00, NULL);
  (VOID)SpmiCommand (mApidGpio7, GPIO7_BASE + GPIO_MODE_CTL, FALSE, 0, &mModeAfter7);
  (VOID)SpmiCommand (mApidGpio7, GPIO7_BASE + GPIO_PULL_CTL, TRUE, 0x00, NULL);
  (VOID)SpmiCommand (mApidGpio7, GPIO7_BASE + GPIO_PULL_CTL, FALSE, 0, &mPull7);
  (VOID)SpmiCommand (mApidGpio7, GPIO7_BASE + GPIO_EN_CTL, TRUE, 0x80, NULL);
  (VOID)SpmiCommand (mApidGpio7, GPIO7_BASE + GPIO_EN_CTL, FALSE, 0, &mEn7);

  mReady = TRUE;

  Status = gBS->CreateEvent (EVT_TIMER, TPL_NOTIFY, PollKeys, NULL, &mTimer);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = gBS->SetTimer (mTimer, TimerPeriodic, 2500000); // 250 ms
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &gEfiSimpleTextInProtocolGuid,
                  &mSimpleTextIn,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "KEYS: install failed %r\n", Status));
  }

  return Status;
}
