/** @file
  Minimal physical-key driver for the OnePlus 8 Pro (IN2020).

  Reads the volume keys and the power key straight from the pm8150 PMIC through
  the SPMI PMIC arbiter and exposes them as EFI_SIMPLE_TEXT_INPUT_PROTOCOL, so
  the UniXNU menu can be driven without any vendor DXE driver.

  Register and bit-field sources (all public, all from this device's own data):

  * SPMI PMIC arbiter, version 7.  drivers/spmi/spmi-pmic-arb.c:
      - core:   PMIC_ARB_VERSION 0x0000, PMIC_ARB_FEATURES 0x0004 (APID count,
                bits 10:0), APID->PPID map at 0x2000 + 4*apid (v7), PPID in
                bits 11:0 of each entry, PPID = (sid << 8) | (addr >> 8).
      - obsrvr: per-APID observer channel at 0x8000*ee + 0x20*apid, with
                CMD 0x00, STATUS 0x08 (bit 0 = DONE), RDATA0 0x18.
      - command (fmt_cmd_v2): (opc << 27) | ((addr & 0xff) << 4) | (bc & 7),
                with opc = PMIC_ARB_OP_READ = 15 for a single-byte read.
      - APID owner table in the "cnfg" region: 4*apid, low 3 bits = owner EE.
    Block addresses come from /soc/qcom,spmi@c440000 in the device tree
    (data/partitions/fdt.dtb): core 0xc440000, obsrvr 0xe600000,
    cnfg 0xc40a000; qcom,ee is 0 (APPS).

  * pm8150 GPIO status.  drivers/pinctrl/qcom/pinctrl-spmi-gpio.c:
      QPNP_REG_STATUS1 = 0x08, bit 0 is the digital input level.  The PMIC
    GPIOs are consecutive SPMI peripherals 0x100 apart starting at 0xc000
    (the DT names the key pins "gpio6" and "gpio7" under pinctrl@c000), so
    GPIO6 is 0xc500 and GPIO7 is 0xc600.
    Keys: /soc/gpio_keys/vol_up  = <&pm8150_gpios 6 GPIO_ACTIVE_LOW>, code 0x73
          /soc/gpio_keys/vol_down= <&pm8150_gpios 7 GPIO_ACTIVE_LOW>, code 0x72
    (data/partitions/fdt.dtb), so a pressed key reads 0.

  * Power key.  drivers/input/misc/qpnp-power-on.c:
      QPNP_PON_RT_STS = base + 0x10, bit 0 = KPDPWR_N, bit 1 = RESIN_N, both
    active-low.  The PON peripheral is qcom,power-on@800 in the device tree,
    so KPDPWR lives at 0x810; pon_1 (kpdpwr) has linux,code 0x74 (KEY_POWER).

  Mapping to the UEFI input model (UEFI spec, EFI_INPUT_KEY): volume up ->
  KEY_SCAN_UP (0x01), volume down -> KEY_SCAN_DOWN (0x02), power -> Enter
  (UnicodeChar 0x0D).  Each key is read independently, so the power key still
  works if the volume GPIO reads are not usable.

  Copyright (c) 2026, IN2020 firmware bring-up.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Protocol/SimpleTextIn.h>

//
// SPMI PMIC arbiter (v7) blocks, from /soc/qcom,spmi@c440000 reg-names.
//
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
#define PMIC_ARB_CMD          0x00
#define PMIC_ARB_STATUS       0x08
#define PMIC_ARB_STATUS_DONE  BIT0
#define PMIC_ARB_RDATA0       0x18
#define PMIC_ARB_OBS_OFFSET(Ee, Apid)  (0x8000u * (Ee) + 0x20u * (Apid))
#define PMIC_ARB_PPID(Sid, Addr)       (((UINT16)(Sid) << 8) | ((Addr) >> 8))

//
// pm8150 registers used for the keys.
//
#define PMIC_SID            0
#define PON_RT_STS_ADDR     0x0810   // qcom,power-on@800 + QPNP_PON_RT_STS 0x10
#define PON_KPDPWR_BIT      BIT0     // active-low
#define GPIO6_STATUS_ADDR   0xC508   // 0xc500 + QPNP_REG_STATUS1 0x08
#define GPIO7_STATUS_ADDR   0xC608   // 0xc600 + QPNP_REG_STATUS1 0x08
#define GPIO_STATUS_IN_BIT  BIT0     // active-low: 0 while pressed

#define KEY_SCAN_UP         0x01
#define KEY_SCAN_DOWN       0x02
#define UNICODE_ENTER       0x000D

STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL  mSimpleTextIn;
STATIC EFI_EVENT                       mTimer;
STATIC EFI_EVENT                       mWaitForKey;
STATIC UINT16                          mApidGpio6;
STATIC UINT16                          mApidGpio7;
STATIC UINT16                          mApidPon;
STATIC BOOLEAN                         mReady;

#define KEY_QUEUE_SIZE  16
STATIC EFI_INPUT_KEY  mQueue[KEY_QUEUE_SIZE];
STATIC UINTN          mQueueHead;
STATIC UINTN          mQueueTail;

STATIC BOOLEAN  mPrevVolUp;
STATIC BOOLEAN  mPrevVolDown;
STATIC BOOLEAN  mPrevPower;

STATIC
UINT16
SpmiFindApid (
  IN UINT8   Sid,
  IN UINT16  Addr
  )
{
  UINT16  Index;
  UINT16  ApidCount;
  UINT16  PpidsWanted;
  UINT32  Features;
  UINT32  Map;
  UINT32  Owner;

  PpidsWanted = PMIC_ARB_PPID (Sid, Addr);
  Features    = MmioRead32 (SPMI_CORE_BASE + PMIC_ARB_FEATURES);
  ApidCount   = (UINT16)(Features & PMIC_ARB_APID_MASK);
  if (ApidCount == 0) {
    return 0xFFFF;
  }

  for (Index = 0; Index < ApidCount; Index++) {
    Map = MmioRead32 (SPMI_CORE_BASE + PMIC_ARB_APID_MAP + 4u * Index);
    if (((Map >> PMIC_ARB_PPID_SHIFT) & PMIC_ARB_PPID_MASK) != PpidsWanted) {
      continue;
    }

    Owner = MmioRead32 (SPMI_CNFG_BASE + 4u * Index);
    if ((Owner & 0x7) == SPMI_EE) {
      return Index;
    }
  }

  return 0xFFFF;
}

STATIC
EFI_STATUS
SpmiReadByte (
  IN  UINT16  Apid,
  IN  UINT16  Addr,
  OUT UINT8   *Value
  )
{
  UINTN   Offset;
  UINT32  Cmd;
  UINT32  Status;
  UINTN   Retry;

  if (Apid == 0xFFFF) {
    return EFI_DEVICE_ERROR;
  }

  Offset = PMIC_ARB_OBS_OFFSET (SPMI_EE, Apid);
  Cmd    = ((UINT32)PMIC_ARB_OP_READ << 27) | ((UINT32)(Addr & 0xFF) << 4);
  MmioWrite32 (SPMI_OBS_BASE + Offset + PMIC_ARB_CMD, Cmd);

  for (Retry = 0; Retry < 1000; Retry++) {
    Status = MmioRead32 (SPMI_OBS_BASE + Offset + PMIC_ARB_STATUS);
    if ((Status & PMIC_ARB_STATUS_DONE) != 0) {
      break;
    }
    gBS->Stall (1);
  }

  if (Retry == 1000) {
    return EFI_TIMEOUT;
  }

  *Value = (UINT8)MmioRead32 (SPMI_OBS_BASE + Offset + PMIC_ARB_RDATA0);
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
  BOOLEAN  VolUp;
  BOOLEAN  VolDown;
  BOOLEAN  Power;

  if (!mReady) {
    return;
  }

  //
  // Read each key independently: a failed GPIO read must not disable the
  // power key (the minimum the menu needs to select an entry).
  //
  if (!EFI_ERROR (SpmiReadByte (mApidGpio6, GPIO6_STATUS_ADDR, &Gpio6))) {
    VolUp = ((Gpio6 & GPIO_STATUS_IN_BIT) == 0);
    if (VolUp && !mPrevVolUp) {
      QueueKey (KEY_SCAN_UP, 0);
    }
    mPrevVolUp = VolUp;
  }

  if (!EFI_ERROR (SpmiReadByte (mApidGpio7, GPIO7_STATUS_ADDR, &Gpio7))) {
    VolDown = ((Gpio7 & GPIO_STATUS_IN_BIT) == 0);
    if (VolDown && !mPrevVolDown) {
      QueueKey (KEY_SCAN_DOWN, 0);
    }
    mPrevVolDown = VolDown;
  }

  if (!EFI_ERROR (SpmiReadByte (mApidPon, PON_RT_STS_ADDR, &Pon))) {
    Power = ((Pon & PON_KPDPWR_BIT) == 0);
    if (Power && !mPrevPower) {
      QueueKey (0, UNICODE_ENTER);
    }
    mPrevPower = Power;
  }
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
  UINT32      Version;

  mSimpleTextIn.Reset         = KeysReset;
  mSimpleTextIn.ReadKeyStroke = KeysReadKeyStroke;

  Status = gBS->CreateEvent (0, 0, NULL, NULL, &mWaitForKey);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  mSimpleTextIn.WaitForKey = mWaitForKey;

  Version = MmioRead32 (SPMI_CORE_BASE + PMIC_ARB_VERSION);
  DEBUG ((DEBUG_INFO, "KEYS: SPMI arbiter version %#x\n", Version));

  mApidGpio6 = SpmiFindApid (PMIC_SID, GPIO6_STATUS_ADDR);
  mApidGpio7 = SpmiFindApid (PMIC_SID, GPIO7_STATUS_ADDR);
  mApidPon   = SpmiFindApid (PMIC_SID, PON_RT_STS_ADDR);
  DEBUG ((
    DEBUG_INFO,
    "KEYS: apid gpio6=%d gpio7=%d pon=%d\n",
    mApidGpio6,
    mApidGpio7,
    mApidPon
    ));

  mReady = TRUE;

  Status = gBS->CreateEvent (EVT_TIMER, TPL_NOTIFY, PollKeys, NULL, &mTimer);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = gBS->SetTimer (mTimer, TimerPeriodic, 200000);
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
