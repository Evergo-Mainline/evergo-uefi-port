// SPDX-License-Identifier: BSD-2-Clause-Patent
/** @file
  MediaTek MT6833 UFS host controller platform glue for evergo.

  LK leaves the UFS controller and the link up after loading the boot image.
  This driver hands the controller to the generic UfsPassThruDxe driver:

    - stop the inherited HCE and wait for the old request lists to go idle;
    - pulse the UFS device reset through the MTK UFS SMC (MTK_SIP_UFS_CONTROL);
    - reset the UFS block through the INFRA reset registers;
    - re-arm the reference clock (REG_UFS_REFCLK_CTRL, 0x144);
    - apply the vendor UniPro pre-link attributes and disable scrambling;
    - after DME_LINKSTARTUP succeeded, disable the local TX LCC.

  The register sequence is shared with the Camellia MT6833 port
  (Mu-Camellia-ref/overlay/Platforms/Xiaomi/camelliaPkg/Drivers/MtkUfsHcDxe).

  Progress is recorded in the Evergo TRC ring so a failed bring-up can be
  decoded from the trace page at 0xB0300000.
  The watchdog is kicked on every MMIO access: the UfsPassThru wait loops poll
  these registers, so long timeouts cannot trip the 31 s TOPRGU reset.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/ArmSmcLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/EvergoTrace.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/UfsHostController.h>
#include <Protocol/UfsHostControllerPlatform.h>

#define HCI_BASE                  0x11270000U
#define HCI_SIZE                  0x2300U
#define INFRA_BASE                0x10001000U
#define TOPRGU_BASE               0x10007000U
#define MAX_DMA                   64

#define MTK_SIP_UFS_CONTROL       0xC2000276ULL
#define UFS_SIP_DEVICE_RESET      2ULL
#define UFS_SIP_REF_CLK_NOTIFY    8ULL

//
// TRC stage numbers (0x0500 + id).
//
#define UFS_TRC_BIND              1
#define UFS_TRC_PRE_HCE           2
#define UFS_TRC_HCE_IDLE          3
#define UFS_TRC_RESET             4
#define UFS_TRC_REFCLK            5
#define UFS_TRC_UNIPRO            6
#define UFS_TRC_SCRAMBLE          7
#define UFS_TRC_LINK_READY        8
#define UFS_TRC_PRELINK           9
#define UFS_TRC_POST_LINK         10
#define UFS_TRC_POST_HCE          11
#define UFS_TRC_HS                12

//
// UniPro attributes for the HS-G3 Rate B single-lane link that LK already
// validates on evergo.  The generic UEFI UFS driver only starts the link in
// its reset (PWM-G1) mode, which makes the 64 MiB Image read take minutes;
// switching the already trained link back to HS-G3 makes the same read fast.
//
#define UFS_PA_ACTIVETXDATALANES  0x1560U
#define UFS_PA_TXGEAR             0x1568U
#define UFS_PA_TXTERMINATION      0x1569U
#define UFS_PA_HSSERIES           0x156AU
#define UFS_PA_PWRMODE            0x1571U
#define UFS_PA_ACTIVERXDATALANES  0x1580U
#define UFS_PA_RXGEAR             0x1583U
#define UFS_PA_RXTERMINATION      0x1584U
#define UFS_PA_PWRMODEUSERDATA0   0x15B0U
#define UFS_PA_PWRMODEUSERDATA1   0x15B1U
#define UFS_PA_PWRMODEUSERDATA2   0x15B2U
#define UFS_PA_PWRMODEUSERDATA3   0x15B3U
#define UFS_PA_PWRMODEUSERDATA4   0x15B4U
#define UFS_PA_PWRMODEUSERDATA5   0x15B5U
#define UFS_DME_LOCALFC0TIMEOUT   0xD041U
#define UFS_DME_LOCALTC0TIMEOUT   0xD042U
#define UFS_DME_LOCALAFC0TIMEOUT  0xD043U
#define UFS_HS_GEAR3              3U
#define UFS_HS_RATE_B             2U
#define UFS_PA_FAST_MODE          1U

#define UFS_HC_IS_UIC_POWER_MODE  BIT4
#define UFS_HC_HCS_UPMCRS_MASK    0x00000700U
#define UFS_HC_HCS_UPMCRS_SHIFT   8U
#define UFS_PM_PWR_LOCAL          1U

#define UFS_TRC(Id, Phase, Status, A0, A1, A2, A3) \
  TRC (0x0500ULL + (Id), (Phase), (Status), (A0), (A1), (A2), (A3))

typedef struct {
  EFI_PHYSICAL_ADDRESS  Address;
  UINTN                 Pages;
  UINT64                OldAttributes;
} DMA_BUFFER;

typedef struct {
  VOID                                *Host;
  VOID                                *Bounce;
  UINTN                               Bytes;
  UINTN                               Pages;
  EDKII_UFS_HOST_CONTROLLER_OPERATION Operation;
  BOOLEAN                             Cached;
} DMA_MAPPING;

STATIC EDKII_UFS_HOST_CONTROLLER_PROTOCOL  mHc;
STATIC EDKII_UFS_HC_PLATFORM_PROTOCOL      mPlatform;
STATIC DMA_BUFFER                          mBuffers[MAX_DMA];
STATIC UINTN                               mPreLinkRuns;
STATIC BOOLEAN                             mDeviceResetAttempted;
STATIC UINT64                              mResetAssert;
STATIC UINT64                              mResetRelease;
STATIC UINT32                              mHsStep;
STATIC UINT32                              mHsLastUic;
STATIC UINT32                              mHsBefore;
STATIC UINT32                              mHsAfter;
STATIC UINT32                              mHsHcs;
STATIC UINT32                              mHsIs;

STATIC CONST EFI_GUID  mEvergoUfsHsGuid = {
  0x7D8C3E3A, 0x5F4B, 0x4C2D, { 0x9B, 0x3E, 0x17, 0xA1, 0x03, 0x66, 0x5F, 0x21 }
};

#pragma pack(1)
STATIC struct {
  VENDOR_DEVICE_PATH          Vendor;
  EFI_DEVICE_PATH_PROTOCOL    End;
} mDevicePath = {
  {{HARDWARE_DEVICE_PATH, HW_VENDOR_DP, {sizeof (VENDOR_DEVICE_PATH), 0}},
   {0x7e2a4c34, 0x8b5d, 0x4f16, {0x9a, 0x73, 0x2c, 0x4e, 0x6d, 0x1f, 0x8b, 0x07}}},
  {END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, {sizeof (EFI_DEVICE_PATH_PROTOCOL), 0}}
};
#pragma pack()

STATIC
VOID
WatchdogKick (
  VOID
  )
{
  *(volatile UINT32 *)(UINTN)(TOPRGU_BASE + 8) = 0x1971;
}

STATIC EFI_STATUS EFIAPI
GetBar (
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  UINTN                               *Bar
  )
{
  if (Bar == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  *Bar = HCI_BASE;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
AllocateDma (
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  EFI_ALLOCATE_TYPE                   Type,
  EFI_MEMORY_TYPE                     MemoryType,
  UINTN                               Pages,
  VOID                                **Host,
  UINT64                              Attributes
  )
{
  EFI_PHYSICAL_ADDRESS         Address;
  EFI_GCD_MEMORY_SPACE_DESCRIPTOR Desc;
  EFI_STATUS                   Status;
  UINTN                        Index;

  if ((Host == NULL) || (Pages == 0) || (Pages > MAX_UINT32 / EFI_PAGE_SIZE) ||
      ((MemoryType != EfiBootServicesData) && (MemoryType != EfiRuntimeServicesData)))
  {
    return EFI_INVALID_PARAMETER;
  }

  *Host = NULL;
  if (Attributes != 0) {
    return EFI_UNSUPPORTED;
  }

  for (Index = 0; Index < MAX_DMA; Index++) {
    if (mBuffers[Index].Pages == 0) {
      break;
    }
  }

  if (Index == MAX_DMA) {
    return EFI_OUT_OF_RESOURCES;
  }

  Address = MAX_UINT32;
  Status  = gBS->AllocatePages (AllocateMaxAddress, MemoryType, Pages, &Address);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gDS->GetMemorySpaceDescriptor (Address, &Desc);
  if (EFI_ERROR (Status)) {
    gBS->FreePages (Address, Pages);
    return Status;
  }

  //
  // Clean while the original WB translation still exists. On Arm, WC maps
  // Normal NonCacheable; UC would map Device and fault on packed UPIU fields.
  //
  WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)Address, EFI_PAGES_TO_SIZE (Pages));
  Status = gDS->SetMemorySpaceAttributes (
                 Address,
                 EFI_PAGES_TO_SIZE (Pages),
                 (Desc.Attributes & ~EFI_CACHE_ATTRIBUTE_MASK) | EFI_MEMORY_WC
                 );
  if (EFI_ERROR (Status)) {
    gBS->FreePages (Address, Pages);
    return Status;
  }

  mBuffers[Index].Address       = Address;
  mBuffers[Index].Pages         = Pages;
  mBuffers[Index].OldAttributes = Desc.Attributes;
  *Host                         = (VOID *)(UINTN)Address;
  ZeroMem (*Host, EFI_PAGES_TO_SIZE (Pages));
  MemoryFence ();
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
FreeDma (
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  UINTN                               Pages,
  VOID                                *Host
  )
{
  UINTN      Index;
  EFI_STATUS Status;

  for (Index = 0; Index < MAX_DMA; Index++) {
    if ((Pages != 0) && (mBuffers[Index].Pages == Pages) &&
        (mBuffers[Index].Address == (UINTN)Host))
    {
      MemoryFence ();
      Status = gDS->SetMemorySpaceAttributes (
                     (UINTN)Host,
                     EFI_PAGES_TO_SIZE (Pages),
                     mBuffers[Index].OldAttributes
                     );
      if (EFI_ERROR (Status)) {
        return Status;
      }

      Status = gBS->FreePages ((UINTN)Host, Pages);
      if (!EFI_ERROR (Status)) {
        ZeroMem (&mBuffers[Index], sizeof (mBuffers[Index]));
      }

      return Status;
    }
  }

  return EFI_INVALID_PARAMETER;
}

STATIC EFI_STATUS EFIAPI
MapDma (
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  EDKII_UFS_HOST_CONTROLLER_OPERATION Operation,
  VOID                                *Host,
  UINTN                               *Bytes,
  EFI_PHYSICAL_ADDRESS                *Device,
  VOID                                **Mapping
  )
{
  UINTN       Index;
  UINTN       Base;
  UINTN       Length;
  DMA_MAPPING *Map;
  EFI_STATUS  Status;

  if ((Host == NULL) || (Bytes == NULL) || (*Bytes == 0) ||
      (Device == NULL) || (Mapping == NULL) ||
      ((UINT32)Operation >= EdkiiUfsHcOperationMaximum) ||
      (*Bytes - 1 > MAX_UINTN - (UINTN)Host))
  {
    return EFI_INVALID_PARAMETER;
  }

  *Mapping = NULL;
  if (Operation == EdkiiUfsHcOperationBusMasterCommonBuffer) {
    for (Index = 0; Index < MAX_DMA; Index++) {
      Base   = (UINTN)mBuffers[Index].Address;
      Length = EFI_PAGES_TO_SIZE (mBuffers[Index].Pages);
      if ((Length != 0) && ((UINTN)Host >= Base) &&
          ((UINTN)Host - Base < Length) && (*Bytes <= Length - ((UINTN)Host - Base)))
      {
        *Device = (UINTN)Host;
        MemoryFence ();
        return EFI_SUCCESS;
      }
    }

    return EFI_UNSUPPORTED;
  }

  //
  // Use a write-back cached page-aligned bounce buffer and perform explicit
  // cache maintenance around the DMA.  The old Normal-NC bounce made the CPU
  // side copy/zero uncached at roughly 1 MB/s; cached pages with clean/
  // invalidate are fast and still avoid cache-line sharing because the
  // allocation is whole-page aligned and private to this mapping.
  //
  if (*Bytes > MAX_UINT32 - EFI_PAGE_MASK) {
    return EFI_BAD_BUFFER_SIZE;
  }

  Map = AllocateZeroPool (sizeof (*Map));
  if (Map == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Map->Pages  = EFI_SIZE_TO_PAGES (*Bytes);
  Map->Cached = TRUE;
  {
    EFI_PHYSICAL_ADDRESS Bounce;

    Bounce = MAX_UINT32;
    Status = gBS->AllocatePages (AllocateMaxAddress, EfiBootServicesData, Map->Pages, &Bounce);
    if (EFI_ERROR (Status)) {
      FreePool (Map);
      return Status;
    }
    Map->Bounce = (VOID *)(UINTN)Bounce;
  }

  Map->Host      = Host;
  Map->Bytes     = *Bytes;
  Map->Operation = Operation;
  if (Operation == EdkiiUfsHcOperationBusMasterRead) {
    CopyMem (Map->Bounce, Host, *Bytes);
    WriteBackDataCacheRange (Map->Bounce, *Bytes);
  } else {
    // The device will write this buffer; make sure no stale dirty CPU line
    // can be evicted over the device's data while the DMA is in flight.
    WriteBackInvalidateDataCacheRange (Map->Bounce, *Bytes);
  }

  MemoryFence ();
  *Device  = (UINTN)Map->Bounce;
  *Mapping = Map;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
UnmapDma (
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This,
  VOID                                *Mapping
  )
{
  DMA_MAPPING *Map;
  EFI_STATUS  Status;

  if (Mapping == NULL) {
    return EFI_SUCCESS;
  }

  Map = Mapping;
  MemoryFence ();
  if (Map->Operation == EdkiiUfsHcOperationBusMasterWrite) {
    InvalidateDataCacheRange (Map->Bounce, Map->Bytes);
    MemoryFence ();
    CopyMem (Map->Host, Map->Bounce, Map->Bytes);
  }

  if (Map->Cached) {
    Status = gBS->FreePages ((UINTN)Map->Bounce, Map->Pages);
  } else {
    Status = FreeDma (This, Map->Pages, Map->Bounce);
  }
  if (!EFI_ERROR (Status)) {
    FreePool (Map);
  }

  return Status;
}

STATIC EFI_STATUS EFIAPI
FlushDma (
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL  *This
  )
{
  //
  // All bus-visible allocations are NC. Never write back stale descriptors
  // after completion; the controller's results already reside in memory.
  //
  MemoryFence ();
  return EFI_SUCCESS;
}

STATIC BOOLEAN
ValidMmio (
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH Width,
  UINT64                                 Offset,
  UINTN                                  Count,
  VOID                                   *Buffer
  )
{
  //
  // UFSHCI registers are 32-bit. Validate before arithmetic or touching MMIO.
  //
  return (Buffer != NULL) && (Width == EfiUfsHcWidthUint32) &&
         ((Offset & 3) == 0) && (Offset < HCI_SIZE) &&
         (Count <= (HCI_SIZE - Offset) / sizeof (UINT32));
}

STATIC EFI_STATUS EFIAPI
ReadHc (
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL       *This,
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH Width,
  UINT64                                   Offset,
  UINTN                                    Count,
  VOID                                     *Buffer
  )
{
  UINTN  Index;
  UINT32 Value;

  if (!ValidMmio (Width, Offset, Count, Buffer)) {
    return EFI_INVALID_PARAMETER;
  }

  WatchdogKick ();
  for (Index = 0; Index < Count; Index++, Offset += 4) {
    Value = MmioRead32 (HCI_BASE + (UINTN)Offset);
    CopyMem ((UINT8 *)Buffer + Index * 4, &Value, 4);
  }

  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
WriteHc (
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL       *This,
  EDKII_UFS_HOST_CONTROLLER_PROTOCOL_WIDTH Width,
  UINT64                                   Offset,
  UINTN                                    Count,
  VOID                                     *Buffer
  )
{
  UINTN  Index;
  UINT32 Value;

  if (!ValidMmio (Width, Offset, Count, Buffer)) {
    return EFI_INVALID_PARAMETER;
  }

  WatchdogKick ();
  for (Index = 0; Index < Count; Index++, Offset += 4) {
    CopyMem (&Value, (UINT8 *)Buffer + Index * 4, 4);
    if (Offset == 0x58) {
      // Order descriptor/data writes before ringing the doorbell.
      MemoryFence ();
    }

    MmioWrite32 (HCI_BASE + (UINTN)Offset, Value);
  }

  return EFI_SUCCESS;
}

STATIC UINT64
ResetDevice (
  UINTN Level
  )
{
  ARM_SMC_ARGS Args;

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = MTK_SIP_UFS_CONTROL;
  Args.Arg1 = UFS_SIP_DEVICE_RESET;
  Args.Arg2 = Level;
  ArmCallSmc (&Args);
  return Args.Arg0;
}

STATIC UINT64
NotifyRefClockOn (
  VOID
  )
{
  ARM_SMC_ARGS Args;

  ZeroMem (&Args, sizeof (Args));
  Args.Arg0 = MTK_SIP_UFS_CONTROL;
  Args.Arg1 = UFS_SIP_REF_CLK_NOTIFY;
  Args.Arg2 = 1; // on
  Args.Arg3 = 0; // PRE_CHANGE
  ArmCallSmc (&Args);
  return Args.Arg0;
}

STATIC EFI_STATUS
WaitRefClock (
  OUT UINT32  *Value
  )
{
  UINTN  Retry;
  UINT32 V;

  for (Retry = 0; Retry <= 30; Retry++) {
    V = MmioRead32 (HCI_BASE + 0x144);
    if ((V & ~3U) != 0) {
      *Value = V;
      return EFI_UNSUPPORTED;
    }

    if (V == 3) {
      *Value = V;
      return EFI_SUCCESS;
    }

    if (Retry != 30) {
      MicroSecondDelay (100);
    }
  }

  *Value = MmioRead32 (HCI_BASE + 0x144);
  return EFI_TIMEOUT;
}

STATIC EFI_STATUS
EnsureRefClock (
  OUT UINT32  *BeforeOut,
  OUT UINT32  *AfterOut,
  OUT UINT64  *SmcOut
  )
{
  UINT32     Value;
  UINT32     After;
  UINTN      Retry;
  UINT64     Smc;
  EFI_STATUS Status;

  Smc       = MAX_UINT64;
  Value     = MmioRead32 (HCI_BASE + 0x144);
  *BeforeOut = Value;
  *AfterOut  = Value;

  if ((Value & ~3U) != 0) {
    *SmcOut = Smc;
    return EFI_UNSUPPORTED;
  }

  if (Value == 3) {
    // Already requested and acknowledged: preserve.
    *SmcOut = Smc;
    return EFI_SUCCESS;
  }

  if (Value == 1) {
    // An inherited request is not permission to invent a new off/on cycle.
    Status = WaitRefClock (&After);
    *AfterOut = After;
    *SmcOut   = Smc;
    if (!EFI_ERROR (Status)) {
      MicroSecondDelay (32);
    }

    return Status;
  }

  if (Value == 2) {
    // Wait for the release to complete (0) or someone else's ack (3).
    for (Retry = 0; Retry <= 30; Retry++) {
      After = MmioRead32 (HCI_BASE + 0x144);
      if ((After & ~3U) != 0) {
        *AfterOut = After;
        *SmcOut   = Smc;
        return EFI_UNSUPPORTED;
      }

      if (After == 3) {
        *AfterOut = After;
        *SmcOut   = Smc;
        MicroSecondDelay (32);
        return EFI_SUCCESS;
      }

      if (After == 0) {
        break;
      }

      if (Retry != 30) {
        MicroSecondDelay (100);
      }
    }

    if (Retry > 30) {
      *AfterOut = After;
      *SmcOut   = Smc;
      return EFI_TIMEOUT;
    }
  }

  // Only confirmed 0/0 reaches the known MTK clock-enable sequence.
  Smc = NotifyRefClockOn ();
  *SmcOut = Smc;
  if (Smc != 0) {
    *AfterOut = MmioRead32 (HCI_BASE + 0x144);
    return EFI_DEVICE_ERROR;
  }

  MmioWrite32 (HCI_BASE + 0x144, 1);
  Status = WaitRefClock (&After);
  *AfterOut = After;
  if (!EFI_ERROR (Status)) {
    MicroSecondDelay (32);
  }

  return Status;
}

//
// Execute one local DME GET (Opcode 1) or SET (Opcode 2) for attribute Attr.
// A completed DME rejection (nonzero Arg2 low byte) is reported as
// EFI_DEVICE_ERROR; transport failures keep their own status.
//
STATIC EFI_STATUS
UicDme (
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN  UINT32                         Opcode,
  IN  UINT32                         Attr,
  IN  UINT32                         Arg3,
  OUT UINT32                         *Arg2Out,
  OUT UINT32                         *Arg3Out OPTIONAL
  )
{
  EDKII_UIC_COMMAND Command;
  EFI_STATUS        Status;

  if ((Interface == NULL) || (Interface->UfsExecUicCommand == NULL) ||
      (Arg2Out == NULL) || ((Opcode != 1) && (Opcode != 2)) ||
      (Attr > 0xFFFF))
  {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (&Command, sizeof (Command));
  Command.Opcode = Opcode;
  Command.Arg1   = Attr << 16;
  Command.Arg3   = Arg3;
  Status         = Interface->UfsExecUicCommand (Interface, &Command);
  mHsLastUic     = Command.Arg2;

  *Arg2Out = Command.Arg2;
  if (Arg3Out != NULL) {
    *Arg3Out = Command.Arg3;
  }

  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((Command.Arg2 & 0xFF) != 0) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC EFI_STATUS
UfsDmeSet (
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN UINT32                         Attr,
  IN UINT32                         Value
  )
{
  UINT32 Arg2;

  return UicDme (Interface, 2, Attr, Value, &Arg2, NULL);
}

STATIC EFI_STATUS
UfsHsDmeSet (
  IN EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  IN UINT32                         Attr,
  IN UINT32                         Value
  )
{
  mHsStep++;
  return UfsDmeSet (Interface, Attr, Value);
}

//
// Switch the UniPro link from the reset PWM-G1 mode to HS-G3 Rate B, one
// lane.  This mirrors the power-mode sequence used by the MediaTek Linux UFS
// driver and the values already reported by LK for this board.
//
STATIC EFI_STATUS
UfsSwitchToHsGear3 (
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  OUT UINT32                         *BeforeMode,
  OUT UINT32                         *AfterMode
  )
{
  EFI_STATUS Status;
  UINT32     Arg2;
  UINTN      Index;
  UINT32     Is;

  mHsStep    = 0;
  mHsLastUic = MAX_UINT32;
  mHsBefore  = MAX_UINT32;
  mHsAfter   = MAX_UINT32;
  mHsHcs     = MAX_UINT32;
  mHsIs      = MAX_UINT32;
  *BeforeMode = MAX_UINT32;
  *AfterMode  = MAX_UINT32;

  Status = UicDme (Interface, 1, UFS_PA_PWRMODE, 0, &Arg2, BeforeMode);
  mHsBefore = *BeforeMode;
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = UfsHsDmeSet (Interface, UFS_PA_RXGEAR, UFS_HS_GEAR3);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_PA_ACTIVERXDATALANES, 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_PA_RXTERMINATION, 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_PA_TXGEAR, UFS_HS_GEAR3);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_PA_ACTIVETXDATALANES, 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_PA_TXTERMINATION, 1);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_PA_HSSERIES, UFS_HS_RATE_B);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  //
  // PA_TXHSADAPTTYPE (0x15D4) is an HS-G4+ UniPro attribute and is rejected
  // with DME result 1 on this controller, so do not set it for HS-G3.
  //

  //
  // Use the default UniPro timeout values, matching the MediaTek Linux
  // driver and generic UFS core.
  //
  Status = UfsHsDmeSet (Interface, UFS_PA_PWRMODEUSERDATA0, 0x1FFFU);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_PA_PWRMODEUSERDATA1, 0xFFFFU);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_PA_PWRMODEUSERDATA2, 0x7FFFU);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_PA_PWRMODEUSERDATA3, 0x1FFFU);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_PA_PWRMODEUSERDATA4, 0xFFFFU);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_PA_PWRMODEUSERDATA5, 0x7FFFU);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_DME_LOCALFC0TIMEOUT, 0x1FFFU);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_DME_LOCALTC0TIMEOUT, 0xFFFFU);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = UfsHsDmeSet (Interface, UFS_DME_LOCALAFC0TIMEOUT, 0x7FFFU);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  //
  // Clear the power-mode-change status latch, then request FAST/FAST (0x11).
  // UfsExecUicCommands waits for UCCS, but the power mode change itself is
  // reported separately through IS.UIC_POWER_MODE and HCS.UPMCRS.
  //
  MmioWrite32 (HCI_BASE + 0x20, UFS_HC_IS_UIC_POWER_MODE);
  MemoryFence ();
  Status = UfsHsDmeSet (
             Interface,
             UFS_PA_PWRMODE,
             (UFS_PA_FAST_MODE << 4) | UFS_PA_FAST_MODE
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Is = 0;
  for (Index = 0; Index < 5000; Index++) {
    Is = MmioRead32 (HCI_BASE + 0x20);
    if ((Is & UFS_HC_IS_UIC_POWER_MODE) != 0) {
      break;
    }
    MicroSecondDelay (100);
  }

  mHsIs  = Is;
  mHsHcs = MmioRead32 (HCI_BASE + 0x30);
  if ((Is & UFS_HC_IS_UIC_POWER_MODE) == 0) {
    return EFI_TIMEOUT;
  }

  //
  // Acknowledge the power-mode-change latch (W1C) before issuing any further
  // UIC command.
  //
  MmioWrite32 (HCI_BASE + 0x20, UFS_HC_IS_UIC_POWER_MODE);
  MemoryFence ();

  if (((mHsHcs & UFS_HC_HCS_UPMCRS_MASK) >> UFS_HC_HCS_UPMCRS_SHIFT) != UFS_PM_PWR_LOCAL) {
    return EFI_DEVICE_ERROR;
  }

  mHsStep++;
  Status = UicDme (Interface, 1, UFS_PA_PWRMODE, 0, &Arg2, AfterMode);
  mHsAfter = *AfterMode;
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((*AfterMode & 0xFFU) != ((UFS_PA_FAST_MODE << 4) | UFS_PA_FAST_MODE)) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC EFI_STATUS
PrepareUniPro (
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  OUT UINT32                         *PowerDownOut,
  OUT UINT32                         *DeepStallBeforeOut,
  OUT UINT32                         *DeepStallAfterOut
  )
{
  EFI_STATUS Status;
  UINT32     Value;
  UINT32     Arg2;

  Value = 0;
  Status = UicDme (Interface, 1, 0xD0A8, 0, &Arg2, &Value);
  *PowerDownOut = Value;
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // Clear VENDOR_UNIPROPOWERDOWNCONTROL only when the local DME reports the
  // documented power-down state.
  if (Value == 1) {
    Status = UicDme (Interface, 2, 0xD0A8, 0, &Arg2, NULL);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  Value  = 0;
  Status = UicDme (Interface, 1, 0xD0A6, 0, &Arg2, &Value);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  // GET must succeed before this read/modify/write. Preserve every bit
  // except deep-stall bit 6; never substitute zero after a failed GET.
  *DeepStallBeforeOut = Value;
  Value              &= ~BIT6;
  *DeepStallAfterOut  = Value;
  return UicDme (Interface, 2, 0xD0A6, Value, &Arg2, NULL);
}

// Vendor kernel defaults scrambling off: query first, preserve an existing
// zero, and verify the resulting local attribute.
STATIC EFI_STATUS
EnsureScrambling (
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  OUT UINT32                         *BeforeOut,
  OUT UINT32                         *AfterOut
  )
{
  EFI_STATUS Status;
  UINT32     Value;
  UINT32     Arg2;

  Value  = 0;
  Status = UicDme (Interface, 1, 0x1585, 0, &Arg2, &Value);
  *BeforeOut = Value;
  *AfterOut  = Value;
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Value > 1) {
    return EFI_UNSUPPORTED;
  }

  if (Value == 1) {
    Status = UicDme (Interface, 2, 0x1585, 0, &Arg2, NULL);
    if (EFI_ERROR (Status)) {
      return Status;
    }
  }

  Value  = 0;
  Status = UicDme (Interface, 1, 0x1585, 0, &Arg2, &Value);
  *AfterOut = Value;
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (Value != 0) {
    return EFI_DEVICE_ERROR;
  }

  return EFI_SUCCESS;
}

STATIC EFI_STATUS
DisableLocalTxLcc (
  IN  EDKII_UFS_HC_DRIVER_INTERFACE  *Interface,
  OUT UINT32                         *Arg2Out
  )
{
  EDKII_UIC_COMMAND Command;
  EFI_STATUS        Status;

  *Arg2Out = MAX_UINT32;
  if ((Interface == NULL) || (Interface->UfsExecUicCommand == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (&Command, sizeof (Command));
  Command.Opcode = 2;         // Local DME_SET.
  Command.Arg1   = 0x155E0000U; // PA_LOCALTXLCCENABLE, selector zero.
  Status         = Interface->UfsExecUicCommand (Interface, &Command);
  if (EFI_ERROR (Status) && ((Command.Arg2 & 0xFF) == 0)) {
    return Status;
  }

  // Like the release kernel, tolerate a completed DME rejection of this
  // optional setting and preserve its result for the trace.
  *Arg2Out = Command.Arg2;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS
WaitForIdleRequests (
  OUT UINT32  *TrDbrOut,
  OUT UINT32  *TmDbrOut
  )
{
  UINTN  Retry;
  UINT32 Hce;
  UINT32 TrDbr;
  UINT32 TmDbr;

  Hce   = MmioRead32 (HCI_BASE + 0x34);
  TrDbr = MmioRead32 (HCI_BASE + 0x58);
  TmDbr = MmioRead32 (HCI_BASE + 0x78);
  *TrDbrOut = TrDbr;
  *TmDbrOut = TmDbr;
  if ((Hce & BIT0) == 0) {
    return EFI_SUCCESS;
  }

  // Observe both doorbells without clearing them or changing either list.
  for (Retry = 0; (TrDbr | TmDbr) != 0; Retry++) {
    if (Retry == 1000) {
      return EFI_TIMEOUT;
    }

    MicroSecondDelay (100);
    TrDbr = MmioRead32 (HCI_BASE + 0x58);
    TmDbr = MmioRead32 (HCI_BASE + 0x78);
  }

  *TrDbrOut = TrDbr;
  *TmDbrOut = TmDbr;
  return EFI_SUCCESS;
}

STATIC EFI_STATUS
PrepareHceEnable (
  VOID
  )
{
  EFI_STATUS Status;
  UINT32     Hce;
  UINT32     Hcs;
  UINT32     Is;
  UINT32     RefClk;
  UINT32     TrDbr;
  UINT32     TmDbr;
  UINTN      Retry;
  UINT64     Assert;
  UINT64     Release;

  Hce    = MmioRead32 (HCI_BASE + 0x34);
  Hcs    = MmioRead32 (HCI_BASE + 0x30);
  Is     = MmioRead32 (HCI_BASE + 0x20);
  RefClk = MmioRead32 (HCI_BASE + 0x144);
  UFS_TRC (UFS_TRC_PRE_HCE, TRC_ENTER, EFI_SUCCESS, Hce, Hcs, Is, RefClk);

  Status = WaitForIdleRequests (&TrDbr, &TmDbr);
  if (EFI_ERROR (Status)) {
    UFS_TRC (UFS_TRC_HCE_IDLE, TRC_ERROR, Status, TrDbr, TmDbr, 0, 0);
    return Status;
  }

  MmioWrite32 (HCI_BASE + 0x24, 0);
  MmioWrite32 (HCI_BASE + 0x34, 0);
  for (Retry = 0; (MmioRead32 (HCI_BASE + 0x34) & BIT0) != 0; Retry++) {
    if (Retry == 1000) {
      UFS_TRC (UFS_TRC_HCE_IDLE, TRC_ERROR, EFI_TIMEOUT, TrDbr, TmDbr, MmioRead32 (HCI_BASE + 0x34), 0);
      return EFI_TIMEOUT;
    }

    MicroSecondDelay (100);
  }

  UFS_TRC (UFS_TRC_HCE_IDLE, TRC_EXIT, EFI_SUCCESS, TrDbr, TmDbr, MmioRead32 (HCI_BASE + 0x34), MmioRead32 (HCI_BASE + 0x30));

  //
  // Reset the device on the first attempt and again before the third link
  // attempt. The SMC error is recorded but not fatal on evergo: LK hands over
  // a live link, so the HCE/INFRA/link-startup sequence can still recover.
  //
  Assert  = MAX_UINT64;
  Release = MAX_UINT64;
  if (!mDeviceResetAttempted || (mPreLinkRuns == 2)) {
    mDeviceResetAttempted = TRUE;
    Assert  = ResetDevice (0);
    MicroSecondDelay (15);
    Release = ResetDevice (1);
    MicroSecondDelay (15000);
  }

  mResetAssert  = Assert;
  mResetRelease = Release;
  UFS_TRC (
    UFS_TRC_RESET,
    ((Assert != 0) || (Release != 0)) ? TRC_ERROR : TRC_EXIT,
    ((Assert != 0) || (Release != 0)) ? EFI_DEVICE_ERROR : EFI_SUCCESS,
    Assert,
    Release,
    mPreLinkRuns,
    0
    );

  //
  // MTK INFRA reset W1S/W1C. Pulse the UFS reset; keep M-PHY and crypto
  // untouched. On retries also toggle the extra bit the vendor driver uses.
  //
  MmioWrite32 (INFRA_BASE + 0x130, BIT15);
  if (mPreLinkRuns != 0) {
    MmioWrite32 (INFRA_BASE + 0x140, BIT7);
  }

  MicroSecondDelay (100);
  if (mPreLinkRuns != 0) {
    MmioWrite32 (INFRA_BASE + 0x144, BIT7);
  }

  MmioWrite32 (INFRA_BASE + 0x134, BIT15);
  MicroSecondDelay (100);

  MmioWrite32 (HCI_BASE + 0x24, 0);
  MmioWrite32 (HCI_BASE + 0x18, 0); // Keep autonomous Hibern8 disabled.
  return EFI_SUCCESS;
}

STATIC EFI_STATUS EFIAPI
PlatformCallback (
  IN EFI_HANDLE                           Controller,
  IN EDKII_UFS_HC_PLATFORM_CALLBACK_PHASE Phase,
  IN VOID                                 *Data
  )
{
  EFI_STATUS Status;
  UINT32     Before;
  UINT32     After;
  UINT32     Extra;
  UINT64     Smc;

  if ((Data == NULL) && (Phase != EdkiiUfsHcLinkReady)) {
    return EFI_INVALID_PARAMETER;
  }

  switch (Phase) {
    case EdkiiUfsHcPreHce:
      return PrepareHceEnable ();

    case EdkiiUfsHcPostHce:
      UFS_TRC (
        UFS_TRC_POST_HCE,
        TRC_EXIT,
        EFI_SUCCESS,
        MmioRead32 (HCI_BASE + 0x34),
        MmioRead32 (HCI_BASE + 0x30),
        MmioRead32 (HCI_BASE + 0x20),
        0
        );
      return EFI_SUCCESS;

    case EdkiiUfsHcPreLinkStartup:
      Before = MmioRead32 (HCI_BASE + 0x20);
      After  = MmioRead32 (HCI_BASE + 0x30);
      UFS_TRC (UFS_TRC_PRELINK, TRC_ENTER, EFI_SUCCESS, Before, After, mPreLinkRuns, MmioRead32 (HCI_BASE + 0x144));

      Status = EnsureRefClock (&Before, &After, &Smc);
      UFS_TRC (
        UFS_TRC_REFCLK,
        EFI_ERROR (Status) ? TRC_ERROR : TRC_EXIT,
        Status,
        Before,
        After,
        Smc,
        mPreLinkRuns
        );
      if (EFI_ERROR (Status)) {
        return Status;
      }

      if (mPreLinkRuns >= 3) {
        return EFI_OUT_OF_RESOURCES;
      }

      mPreLinkRuns++;
      Status = PrepareUniPro ((EDKII_UFS_HC_DRIVER_INTERFACE *)Data, &Before, &After, &Extra);
      UFS_TRC (
        UFS_TRC_UNIPRO,
        EFI_ERROR (Status) ? TRC_ERROR : TRC_EXIT,
        Status,
        Before,
        After,
        Extra,
        mPreLinkRuns - 1
        );
      if (EFI_ERROR (Status)) {
        return Status;
      }

      Status = EnsureScrambling ((EDKII_UFS_HC_DRIVER_INTERFACE *)Data, &Before, &After);
      UFS_TRC (
        UFS_TRC_SCRAMBLE,
        EFI_ERROR (Status) ? TRC_ERROR : TRC_EXIT,
        Status,
        Before,
        After,
        0,
        0
        );
      return Status;

    case EdkiiUfsHcLinkReady:
      Status = DisableLocalTxLcc ((EDKII_UFS_HC_DRIVER_INTERFACE *)Data, &Extra);
      UFS_TRC (
        UFS_TRC_LINK_READY,
        EFI_ERROR (Status) ? TRC_ERROR : TRC_EXIT,
        Status,
        Extra,
        MmioRead32 (HCI_BASE + 0x30),
        0,
        0
        );
      return Status;

    case EdkiiUfsHcPostLinkStartup:
      Before = MAX_UINT32;
      After  = MAX_UINT32;
      Status = UfsSwitchToHsGear3 ((EDKII_UFS_HC_DRIVER_INTERFACE *)Data, &Before, &After);
      UFS_TRC (
        UFS_TRC_HS,
        EFI_ERROR (Status) ? TRC_ERROR : TRC_EXIT,
        Status,
        Before,
        After,
        mHsHcs,
        mHsStep
        );
      UFS_TRC (
        UFS_TRC_POST_LINK,
        EFI_ERROR (Status) ? TRC_ERROR : TRC_EXIT,
        Status,
        MmioRead32 (HCI_BASE + 0x30),
        MmioRead32 (HCI_BASE + 0x20),
        0,
        0
        );
      {
        UINT64 Info[10];

        Info[0] = (UINT64)Status;
        Info[1] = mHsStep;
        Info[2] = mHsLastUic;
        Info[3] = mHsBefore;
        Info[4] = mHsAfter;
        Info[5] = mHsHcs;
        Info[6] = MmioRead32 (HCI_BASE + 0x20);
        Info[7] = MmioRead32 (HCI_BASE + 0x30);
        Info[8] = ((mHsHcs & UFS_HC_HCS_UPMCRS_MASK) >> UFS_HC_HCS_UPMCRS_SHIFT);
        Info[9] = mHsIs;
        gST->RuntimeServices->SetVariable (
                                  L"EvergoUfsHs",
                                  (EFI_GUID *)&mEvergoUfsHsGuid,
                                  EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS | EFI_VARIABLE_NON_VOLATILE,
                                  sizeof (Info),
                                  Info
                                  );
      }
      //
      // Keep booting even if the optional speed switch is rejected; the link
      // stays in its previously trained mode and the ESP can still be read.
      //
      return EFI_SUCCESS;

    default:
      return EFI_INVALID_PARAMETER;
  }
}

STATIC EFI_STATUS EFIAPI
BeginControllerBinding (
  IN EFI_HANDLE            Controller,
  IN OUT EDKII_UFS_HC_INFO *HcInfo
  )
{
  if (HcInfo == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  mPreLinkRuns          = 0;
  mDeviceResetAttempted = FALSE;
  mResetAssert          = EFI_NOT_STARTED;
  mResetRelease         = EFI_NOT_STARTED;
  UFS_TRC (
    UFS_TRC_BIND,
    TRC_ENTER,
    EFI_SUCCESS,
    HcInfo->Capabilities,
    HcInfo->Version,
    0,
    0
    );
  return EFI_SUCCESS;
}

EFI_STATUS EFIAPI
MtkUfsHcInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HANDLE Handle;

  mHc.GetUfsHcMmioBar = GetBar;
  mHc.AllocateBuffer   = AllocateDma;
  mHc.FreeBuffer       = FreeDma;
  mHc.Map              = MapDma;
  mHc.Unmap            = UnmapDma;
  mHc.Flush            = FlushDma;
  mHc.Read             = ReadHc;
  mHc.Write            = WriteHc;

  mPlatform.Version        = EDKII_UFS_HC_PLATFORM_PROTOCOL_VERSION;
  mPlatform.OverrideHcInfo = BeginControllerBinding;
  mPlatform.Callback       = PlatformCallback;
  mPlatform.NotifyLinkReady = TRUE;
  mPlatform.RefClkFreq     = EdkiiUfsCardRefClkFreqObsolete;

  mPreLinkRuns          = 0;
  mDeviceResetAttempted = FALSE;
  mResetAssert          = EFI_NOT_STARTED;
  mResetRelease         = EFI_NOT_STARTED;

  Handle = NULL;
  return gBS->InstallMultipleProtocolInterfaces (
                &Handle,
                &gEdkiiUfsHostControllerProtocolGuid,
                &mHc,
                &gEdkiiUfsHcPlatformProtocolGuid,
                &mPlatform,
                &gEfiDevicePathProtocolGuid,
                &mDevicePath,
                NULL
                );
}
