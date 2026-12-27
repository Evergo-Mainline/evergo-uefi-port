#include <Library/UefiBootServicesTableLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/DebugLib.h>
#include <Library/TimerLib.h>
#include <Library/IoLib.h>

#include <Library/PmicWrapperImplLib.h>

#include <Protocol/MtkPmicWrapper.h>

typedef enum {
  WacsFsmIdle = 0,
  WacsFsmWfVldClr = 6,
} WACS_FSM_STATE;

STATIC EFI_MEMORY_REGION_DESCRIPTOR mPmicWrapperRegion;

STATIC
UINT32
PmicWrapperRead(
  IN  UINT16 Reg)
{
  return MmioRead32 (mPmicWrapperRegion.Address + gPlatformInfo.RegMap[Reg]);
}

STATIC
VOID
PmicWrapperWrite(
  IN  UINT16 Reg,
  IN  UINT32 Value)
{
  MmioWrite32 (mPmicWrapperRegion.Address + gPlatformInfo.RegMap[Reg], Value);
}

STATIC
WACS_FSM_STATE
WacsGetFsm ()
{
  UINT32 Value;

  // Read Data
  Value = PmicWrapperRead (PmicWrapperWacs2RData);

  // Get FSM State
  if (gPlatformInfo.ArbCapabilities) {
    Value = (Value >> 1) & 0x7;
  } else {
    Value = (Value >> 16) & 0x7;
  }

  return Value;
}

STATIC
BOOLEAN
WacsWaitFor (
  IN WACS_FSM_STATE Fsm)
{
  UINTN Count = 1000; // 1000 * 10us = 10ms

  // Wait until FSM reaches requested state, with a bounded timeout so a
  // misconfigured/busy wrapper can never hang boot or the keypad timer.
  while (WacsGetFsm () != Fsm)
  {
    if (Count-- == 0) {
      if (WacsGetFsm () == WacsFsmWfVldClr) {
        PmicWrapperWrite (PmicWrapperWacs2VldClr, 1);
      }
      return FALSE;
    }
    MicroSecondDelay (10);
  }
  return TRUE;
}

STATIC
BOOLEAN
WacsCommand (
  IN UINT32  Address,
  IN UINT32  Data,
  IN BOOLEAN IsWrite)
{
  UINT32 WacsCommand;

  // Wait until FSM reaches idle state
  if (!WacsWaitFor (WacsFsmIdle)) {
    return FALSE;
  }

  // Encode Address, data and write mode
  if (gPlatformInfo.ArbCapabilities) {
    WacsCommand = Address;
    if (IsWrite) {
      PmicWrapperWrite (PmicWrapperSwinf2WData31, Data);
      WacsCommand |= (1 << 29);
    }
  } else {
    WacsCommand = (IsWrite << 31) | ((Address >> 1) << 16) | Data;
  }

  // Write Command
  PmicWrapperWrite (PmicWrapperWacs2Cmd, WacsCommand);
  return TRUE;
}

STATIC
VOID
PmicWrapperImplRead (
  IN  UINT16  Address,
  OUT UINT16 *Value)
{
  UINT32 Result;

  // Send read transaction and wait until result become valid
  if (!WacsCommand (Address, 0, FALSE) || !WacsWaitFor (WacsFsmWfVldClr)) {
    *Value = 0xFFFF;
    return;
  }

  // Read data
  Result = PmicWrapperRead (gPlatformInfo.ArbCapabilities ? PmicWrapperSwinf2RData31 : PmicWrapperWacs2RData);
  PmicWrapperWrite (PmicWrapperWacs2VldClr, 1);

  *Value = (Result & 0xFFFF);
}

STATIC
VOID
PmicWrapperImplWrite (
  IN  UINT16 Address,
  OUT UINT16 Value)
{
  // Send write transaction
  (VOID)WacsCommand (Address, Value, TRUE);
}

STATIC MTK_PMIC_WRAPPER_PROTOCOL mPmicWrapper = {
  PmicWrapperImplRead,
  PmicWrapperImplWrite
};

EFI_STATUS
EFIAPI
InitPmicWrapper (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_STATUS Status;
  UINT32     InitState;

  // Locate PMIC Wrapper Memory Region (MT6833 pwrap @ 0x10026000)
  Status = LocateMemoryRegionByName ("PMIC Wrapper", &mPmicWrapperRegion);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "Failed to Locate PMIC Wrapper Memory Region! Status = %r\n", Status));
    return Status;
  }

  // Read init state of PMIC Wrapper. LK already brought the wrapper up
  // (it boots from the same UFS), so INIT_DONE/MUX_SEL reads non-zero; do not
  // fail hard if it does not, the WACS2 helpers have bounded timeouts.
  InitState = PmicWrapperRead (PmicWrapperInitDone2);
  DEBUG ((EFI_D_ERROR, "PMIC Wrapper init state 0x%x\n", InitState));
  if (InitState == 0) {
    DEBUG ((EFI_D_ERROR, "PMIC Wrapper not initialized by bootloader\n"));
  }

  // Register PMIC Wrapper Protocol
  Status = gBS->InstallMultipleProtocolInterfaces (&ImageHandle, &gMediaTekPmicWrapperProtocolGuid, &mPmicWrapper, NULL);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "Failed to Register PMIC Wrapper Protocol! Status = %r\n", Status));
    return Status;
  }

  return Status;
}