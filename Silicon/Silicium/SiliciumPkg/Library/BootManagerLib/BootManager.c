/**
  Copyright (C) DuoWoA authors. All rights reserved.
  Copyright (C) Microsoft Corporation. All rights reserved.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/PcdLib.h>
#include <Protocol/FirmwareVolume2.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/GlobalVariable.h>
#include <Library/DebugLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/AcpiTableUpdateLib.h>
#include <Library/DeviceBootManagerLib.h>
#include <Library/PlatformBootManagerLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/DevicePathLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Library/SecureBootHandlerLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/MsBootOptionsLib.h>
#include <Library/BootGraphicsLib.h>
#include <Library/BootGraphics.h>
#include <Library/PrintLib.h>

#include <Configuration/BootDevices.h>

#include "BootManager.h"
#include "XnuLoader.h"

//
// Global Variables
//
STATIC UINTN XPos = 0;
STATIC UINTN YPos = 0;

//
// BDS Combo Message
//
STATIC CONST CHAR8 *ComboMessage = "[Volume Up] Boot Manager";

VOID
EFIAPI
PlatformBootManagerBeforeConsole ()
{
  // Signal End Of DXE
  EfiEventGroupSignal (&gEfiEndOfDxeEventGroupGuid);

  // Dispatch Deferred Images
  EfiBootManagerDispatchDeferredImages ();

  // The boot menu lists only real payloads: "Evergo Linux" (\linux\Image on
  // the UFS ESP) and "UniXNU" (UniXNUDxe, from the FV).  Do not register the
  // default boot options from MsBootOptionsLibRegisterDefaultBootOptions().

  // Register Console Variables
  EfiBootManagerUpdateConsoleVariable (ConIn,  (EFI_DEVICE_PATH_PROTOCOL *)&KeypadDevicePath,  NULL);
  EfiBootManagerUpdateConsoleVariable (ConOut, (EFI_DEVICE_PATH_PROTOCOL *)&DisplayDevicePath, NULL);
  EfiBootManagerUpdateConsoleVariable (ErrOut, (EFI_DEVICE_PATH_PROTOCOL *)&DisplayDevicePath, NULL);

  // Execute Secondary Before Console
  DeviceBootManagerBeforeConsole (NULL, NULL);
}

VOID
PostGopSetup (OUT EFI_GRAPHICS_OUTPUT_PROTOCOL **GopProtocol)
{
  EFI_STATUS                    Status;
  EFI_GRAPHICS_OUTPUT_PROTOCOL *LocalGopProtocol;

  // Verify Parameters
  if (GopProtocol == NULL) {
    return;
  }

  // Locate GOP Protocol
  Status = gBS->HandleProtocol (gST->ConsoleOutHandle, &gEfiGraphicsOutputProtocolGuid, (VOID *)&LocalGopProtocol);
  if (EFI_ERROR (Status) && Status != EFI_UNSUPPORTED) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Locate GOP Protocol from Handle! Status = %r\n", __FUNCTION__, Status));
    return;
  }

  // Check Status
  if (Status == EFI_UNSUPPORTED) {
    // Locate GOP Protocol
    Status = gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID *)&LocalGopProtocol);
    if (EFI_ERROR (Status)) {
      DEBUG ((EFI_D_ERROR, "%a: Failed to Locate GOP Protocol! Status = %r\n", __FUNCTION__, Status));
      return;
    }

    // Install GOP Protocol
    Status = gBS->InstallProtocolInterface (&gST->ConsoleOutHandle, &gEfiGraphicsOutputProtocolGuid, EFI_NATIVE_INTERFACE, LocalGopProtocol);
    if (EFI_ERROR (Status)) {
      DEBUG ((EFI_D_ERROR, "%a: Failed to Install GOP Protocol onto \"ConsoleOutHandle\"! Status = %r\n", __FUNCTION__, Status));
    }
  }

  // Pass GOP Protocol
  *GopProtocol = LocalGopProtocol;
}

//
// "Evergo Linux" boot option.
//
// The Linux kernel (EFI stub) sits on the UFS ESP at \linux\Image.  There is
// no loader in front of it, so publish it as a standard boot option
// (Boot#### with the volume + file device path, BootOrder first) before the
// UEFI boot menu starts.  The menu (BootManagerMenuApp) then lists
// "Evergo Linux" and "UniXNU" (registered by UniXNUDxe).
//
#define EVERGO_OPTION_ATTRIBUTES  (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)

STATIC CONST CHAR16  mEvergoLinuxPath[] = L"\\linux\\Image";
STATIC CONST CHAR16  mEvergoLinuxDesc[] = L"Evergo Linux";

STATIC
VOID *
EvergoGetBootVar (
  IN  CONST CHAR16  *Name,
  OUT UINTN         *Size
  )
{
  EFI_STATUS  Status;
  VOID        *Buf;
  UINTN       BufSize;

  *Size   = 0;
  BufSize = 0;
  Status  = gRT->GetVariable ((CHAR16 *)Name, &gEfiGlobalVariableGuid, NULL, &BufSize, NULL);
  if ((Status != EFI_BUFFER_TOO_SMALL) || (BufSize == 0)) {
    return NULL;
  }

  Buf = AllocatePool (BufSize);
  if (Buf == NULL) {
    return NULL;
  }

  Status = gRT->GetVariable ((CHAR16 *)Name, &gEfiGlobalVariableGuid, NULL, &BufSize, Buf);
  if (EFI_ERROR (Status)) {
    FreePool (Buf);
    return NULL;
  }

  *Size = BufSize;
  return Buf;
}

STATIC
BOOLEAN
EvergoVolumeHasLinux (
  IN EFI_HANDLE  Volume
  )
{
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;

  if (EFI_ERROR (gBS->HandleProtocol (Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs))) {
    return FALSE;
  }

  if (EFI_ERROR (Fs->OpenVolume (Fs, &Root))) {
    return FALSE;
  }

  File = NULL;
  if (EFI_ERROR (Root->Open (Root, &File, (CHAR16 *)mEvergoLinuxPath, EFI_FILE_MODE_READ, 0))) {
    Root->Close (Root);
    return FALSE;
  }

  File->Close (File);
  Root->Close (Root);
  return TRUE;
}

STATIC
VOID
EvergoRegisterLinuxBootOption (
  VOID
  )
{
  EFI_STATUS                 Status;
  EFI_HANDLE                *Handles;
  UINTN                      HandleCount;
  UINTN                      HandleIndex;
  EFI_DEVICE_PATH_PROTOCOL  *Path;
  UINT8                     *Option;
  UINTN                      OptionSize;
  UINTN                      PathSize;
  UINT8                     *P;
  UINT16                    *Order;
  UINTN                      OrderSize;
  UINT16                    *NewOrder;
  UINTN                      OrderIndex;
  UINTN                      Out;
  UINT16                     Number;
  UINT16                     Entry;
  VOID                      *Existing;
  UINTN                      ExistingSize;
  BOOLEAN                    Found;
  CHAR16                     Name[9];

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &HandleCount, &Handles))) {
    return;
  }

  for (HandleIndex = 0; HandleIndex < HandleCount; HandleIndex++) {
    if (!EvergoVolumeHasLinux (Handles[HandleIndex])) {
      continue;
    }

    Path = FileDevicePath (Handles[HandleIndex], (CHAR16 *)mEvergoLinuxPath);
    if (Path == NULL) {
      break;
    }

    PathSize   = GetDevicePathSize (Path);
    OptionSize = sizeof (UINT32) + sizeof (UINT16) + sizeof (mEvergoLinuxDesc) + PathSize;
    Option     = AllocateZeroPool (OptionSize);
    if (Option == NULL) {
      FreePool (Path);
      break;
    }

    P = Option;
    WriteUnaligned32 ((UINT32 *)P, LOAD_OPTION_ACTIVE);
    P += sizeof (UINT32);
    WriteUnaligned16 ((UINT16 *)P, (UINT16)PathSize);
    P += sizeof (UINT16);
    CopyMem (P, mEvergoLinuxDesc, sizeof (mEvergoLinuxDesc));
    P += sizeof (mEvergoLinuxDesc);
    CopyMem (P, Path, PathSize);
    FreePool (Path);

    Order     = EvergoGetBootVar (EFI_BOOT_ORDER_VARIABLE_NAME, &OrderSize);
    Found     = FALSE;
    Number    = 0;

    //
    // Reuse an identical Boot#### when there is one.
    //
    if (Order != NULL) {
      for (OrderIndex = 0; OrderIndex < OrderSize / sizeof (UINT16); OrderIndex++) {
        UnicodeSPrint (Name, sizeof (Name), L"Boot%04x", Order[OrderIndex]);
        Existing = EvergoGetBootVar (Name, &ExistingSize);
        if (Existing == NULL) {
          continue;
        }

        if ((ExistingSize == OptionSize) && (CompareMem (Existing, Option, OptionSize) == 0)) {
          Found  = TRUE;
          Number = Order[OrderIndex];
          FreePool (Existing);
          break;
        }

        FreePool (Existing);
      }
    }

    if (!Found) {
      for (Number = 0; Number < 0xFFFF; Number++) {
        UnicodeSPrint (Name, sizeof (Name), L"Boot%04x", Number);
        Existing = EvergoGetBootVar (Name, &ExistingSize);
        if (Existing == NULL) {
          break;
        }

        FreePool (Existing);
      }

      Status = gRT->SetVariable (Name, &gEfiGlobalVariableGuid, EVERGO_OPTION_ATTRIBUTES, OptionSize, Option);
      DEBUG ((DEBUG_ERROR, "evergo: write %s (%u bytes): %r\n", Name, (UINT32)OptionSize, Status));
    }

    FreePool (Option);

    //
    // BootOrder = the Linux option first, the remaining entries unchanged.
    //
    NewOrder = AllocatePool (OrderSize + sizeof (UINT16));
    if (NewOrder != NULL) {
      NewOrder[0] = Number;
      Out         = 1;
      for (OrderIndex = 0; OrderIndex < OrderSize / sizeof (UINT16); OrderIndex++) {
        Entry = Order[OrderIndex];
        if (Entry != Number) {
          NewOrder[Out++] = Entry;
        }
      }

      Status = gRT->SetVariable (EFI_BOOT_ORDER_VARIABLE_NAME, &gEfiGlobalVariableGuid, EVERGO_OPTION_ATTRIBUTES, Out * sizeof (UINT16), NewOrder);
      DEBUG ((DEBUG_ERROR, "evergo: Boot%04x first in BootOrder: %r\n", Number, Status));
      FreePool (NewOrder);
    }

    if (Order != NULL) {
      FreePool (Order);
    }

    break;
  }

  FreePool (Handles);
}

VOID
EFIAPI
PlatformBootManagerAfterConsole ()
{
  EFI_STATUS                    Status      = EFI_SUCCESS;
  EFI_GRAPHICS_OUTPUT_PROTOCOL *GopProtocol = NULL;

  // Post Setup GOP
  PostGopSetup (&GopProtocol);

  // Display Boot Logo
  Status = DisplayBootGraphic (BG_SYSTEM_LOGO);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Display Boot Logo! Status = %r\n", __FUNCTION__, Status));
  }

  // Register Key Callback
  Status = RegisterKeyCallback ((EFI_DEVICE_PATH_PROTOCOL *)&KeypadDevicePath);
  if (!EFI_ERROR (Status) && GopProtocol != NULL) {
    // Set Screen Resolution
    UINT32 ScreenWidth  = GopProtocol->Mode->Info->HorizontalResolution;
    UINT32 ScreenHeight = GopProtocol->Mode->Info->VerticalResolution;

    // Set Combo Message Position
    XPos = (ScreenWidth - AsciiStrLen (ComboMessage) * EFI_GLYPH_WIDTH) / 2;
    YPos = ScreenHeight * 48 / 50;
  }

  // Execute Secondary After Console
  DeviceBootManagerAfterConsole ();

  //
  // Connect storage so the UFS ESP (\linux\Image) is mounted, then publish
  // it as the "Evergo Linux" boot option (BootOrder first) before the UEFI
  // boot menu starts.
  //
  EfiBootManagerConnectAll ();
  EvergoRegisterLinuxBootOption ();

  //
  // Show the standard UEFI Boot Manager menu (BootManagerMenuApp) instead of
  // launching UniXNU directly.  The menu lists the Boot#### entries, i.e.
  // "Evergo Linux" (from the UFS ESP) and "UniXNU" (UniXNUDxe, from the FV);
  // selecting one runs EfiBootManagerBoot() and returns to the menu when the
  // payload comes back ("Return to firmware" in UniXNU).  Keys: Volume
  // Up/Down = move, short Power = Enter, long Power = ESC.
  //
  // The SEC-armed TOPRGU watchdog (31 s) is only kicked by the DXE/BDS step
  // code, so stop it before the menu can idle; CoreExitBootServices re-arms
  // a fresh 31 s window for the kernel handoff.
  //
  *(volatile UINT32 *)(UINTN)0x10007000ULL = 0x22000000U | 0x4U;
  asm volatile ("dsb sy" ::: "memory");
}

VOID
EFIAPI
PlatformBootManagerOnDemandConInConnect ()
{
  // Execute Secondary On Demand
  DeviceBootManagerOnDemandConInConnect ();
}

VOID
EFIAPI
PlatformBootManagerProcessBootCompletion (OUT EFI_BOOT_MANAGER_LOAD_OPTION *BootOption)
{
  return;
}

VOID
EFIAPI
PlatformBootManagerPriorityBoot (IN OUT UINT16 **BootNext)
{
  EFI_STATUS                   Status;
  EFI_BOOT_MANAGER_LOAD_OPTION LoadOption;
  BOOLEAN                      BootManagerFlag;

  // Unregister Key Callback
  UnregisterKeyCallback ();

  // Get Boot Manager Flag
  BootManagerFlag = EnterBootManager ();
  if (BootManagerFlag == FALSE) {
    return;
  }

  // Get Boot Manager Load Option
  Status = MsBootOptionsLibGetBootManagerMenu (&LoadOption, NULL);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to get Boot Manager Load Option! Status = %r", __FUNCTION__, Status));
    return;
  }

  // Execute Boot Manager Load Option
  EfiBootManagerBoot           (&LoadOption);
  EfiBootManagerFreeLoadOption (&LoadOption);
}

VOID
EFIAPI
PlatformBootManagerWaitCallback (IN UINT16 TimeoutRemain)
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL Color;

  // Verify Combo Message Position
  if (XPos == 0 && YPos == 0) {
    return;
  }

  // Get Timeout Time
  UINT16 Timeout = PcdGet16 (PcdPlatformBootTimeOut);

  // Check Remaining Timeout
  if (TimeoutRemain == Timeout || TimeoutRemain == 0) {
    // Set Draw Color
    UINT8 DrawColor = (TimeoutRemain == Timeout) ? 0xFF : 0x00;

    // Set GOP Draw Color
    Color.Red = Color.Green = Color.Blue = DrawColor;

    // Print Combo Message
    AsciiPrintXY (XPos, YPos, &Color, NULL, ComboMessage);
  }
}

VOID
EFIAPI
PlatformBootManagerUnableToBoot ()
{
  EFI_STATUS Status;

  // Execute Secondary Unable To Boot
  DeviceBootManagerUnableToBoot ();

  // Display No Boot OS Logo
  Status = DisplayBootGraphic (BG_NO_BOOT_OS);
  if (EFI_ERROR (Status)) {
    DEBUG ((EFI_D_ERROR, "%a: Failed to Display No Boot OS Logo! Status = %r\n", __FUNCTION__, Status));
    Print (L"No Operating System Found! Please make sure that an OS is Installed.\n");
  }

  // Wait 10s
  gBS->Stall (10000000);

  // Shutdown
  gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);

  // Do Cpu Dead Loop
  CpuDeadLoop ();
}

VOID
EFIAPI
PlatformBootManagerBdsEntry ()
{
  EFI_STATUS Status;

  // Setup Secure Boot
  Status = SetupSecureBoot ();
  ASSERT_EFI_ERROR (Status);

  // Update ACPI Tables
  UpdateAcpiTables ();

  // Execute Secondary BDS Entry
  DeviceBootManagerBdsEntry ();
}
