/**
  Copyright (C) DuoWoA authors. All rights reserved.
  Copyright (C) Microsoft Corporation. All rights reserved.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/PcdLib.h>
#include <Protocol/FirmwareVolume2.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/GlobalVariable.h>
#include <Guid/Fdt.h>
#include <Library/DebugLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/AcpiTableUpdateLib.h>
#include <Library/DeviceBootManagerLib.h>
#include <Library/PlatformBootManagerLib.h>
#include <Library/UefiBootManagerLib.h>
#include <Library/DevicePathLib.h>
#include <Library/FdtLib.h>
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
STATIC CONST CHAR16  mEvergoDtbPath[]  = L"\\linux\\evergo.dtb";
#define EVERGO_DTB_MAX_SIZE  (1024U * 1024U)

//
// Application published in the firmware volume by EvergoAndroidBoot.inf.
// Its boot option switches the Android A/B slot to A and resets into LK.
//
STATIC CONST EFI_GUID  mEvergoAndroidBootFileGuid = {
  0x7D8C3E3A, 0x5F4B, 0x4C2D, { 0x9B, 0x3E, 0x17, 0xA1, 0x03, 0x66, 0x5F, 0x21 }
};
STATIC CONST CHAR16  mEvergoAndroidDesc[] = L"Android (Slot A)";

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

/*
 * The external mainline DTB is a static description of the board.  LK is the
 * only one that knows the trained DRAM size, the runtime reserved-memory
 * ranges and which panel module is populated, so merge those properties from
 * the firmware FDT into the external tree before handing it to the EFI stub.
 * The kernel can then use standard /memory, /reserved-memory and /chosen DT
 * parsing instead of walking LK's tree through a fixed physical address.
 */
#define EVERGO_DTB_WORK_SIZE  (512U * 1024U)

STATIC
INT32
EvergoFdtFindNodePrefix (
  IN CONST VOID   *Fdt,
  IN INT32        Parent,
  IN CONST CHAR8  *Prefix
  )
{
  INT32        Offset;
  INT32        NameLen;
  UINTN        PrefixLen;
  CONST CHAR8  *Name;

  PrefixLen = AsciiStrLen (Prefix);
  for (Offset = FdtFirstSubnode (Fdt, Parent); Offset >= 0;
       Offset = FdtNextSubnode (Fdt, Offset)) {
    Name = FdtGetName (Fdt, Offset, &NameLen);
    if (Name == NULL) {
      continue;
    }
    if ((AsciiStrnCmp (Name, Prefix, PrefixLen) == 0) &&
        ((Name[PrefixLen] == '\0') || (Name[PrefixLen] == '@'))) {
      return Offset;
    }
  }
  return -1;
}

STATIC
UINT64
EvergoFdtGetBe64 (
  IN CONST UINT8  *Ptr
  )
{
  return ((UINT64)SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)Ptr)) << 32) |
         SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)(Ptr + 4)));
}

STATIC
BOOLEAN
EvergoFdtContains (
  IN CONST UINT8  *Value,
  IN UINT32       Length,
  IN CONST CHAR8  *Needle
  )
{
  UINT32  Index;
  UINT32  NeedleLen;

  NeedleLen = (UINT32)AsciiStrLen (Needle);
  if (Length < NeedleLen) {
    return FALSE;
  }
  for (Index = 0; Index + NeedleLen <= Length; Index++) {
    if (CompareMem (Value + Index, Needle, NeedleLen) == 0) {
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
BOOLEAN
EvergoFdtReservedOverlaps (
  IN CONST VOID  *Fdt,
  IN INT32       ReservedOffset,
  IN UINT64      Base,
  IN UINT64      Size
  )
{
  INT32         Child;
  INT32         RegLen;
  CONST UINT8   *Reg;
  UINT64        ChildBase;
  UINT64        ChildSize;

  if ((Size == 0) || (Base + Size < Base)) {
    return TRUE;
  }
  for (Child = FdtFirstSubnode (Fdt, ReservedOffset); Child >= 0;
       Child = FdtNextSubnode (Fdt, Child)) {
    Reg = FdtGetProp (Fdt, Child, "reg", &RegLen);
    if ((Reg != NULL) && (RegLen == 16)) {
      ChildBase = EvergoFdtGetBe64 (Reg);
      ChildSize = EvergoFdtGetBe64 (Reg + 8);
      if ((ChildSize != 0) && (Base < ChildBase + ChildSize) &&
          (ChildBase < Base + Size)) {
        return TRUE;
      }
    }
  }
  return FALSE;
}

STATIC
VOID
EvergoMergeFirmwareDtb (
  IN OUT VOID  *Tree
  )
{
  EFI_STATUS            Status;
  VOID                  *FwFdt;
  INT32                 ExtMem;
  INT32                 ExtRm;
  INT32                 ExtChosen;
  INT32                 FwMem;
  INT32                 FwRm;
  INT32                 FwChosen;
  INT32                 Child;
  INT32                 NewNode;
  INT32                 PropOff;
  INT32                 Len;
  CONST UINT8           *Reg;
  CONST FDT_PROPERTY    *FdtProp;
  CONST CHAR8           *Lcm;
  UINT32                ReservedIndex;
  UINT32                ReservedAdded;
  UINT32                ReservedSkipped;
  UINT64                DramBase;
  UINT64                DramSize;
  UINT64                DramEnd;
  UINT64                Base;
  UINT64                Size;
  CHAR8                 Name[32];

  Status = EfiGetSystemConfigurationTable (&gFdtTableGuid, &FwFdt);
  if (EFI_ERROR (Status) || (FwFdt == NULL) || (FdtCheckHeader (FwFdt) != 0)) {
    DEBUG ((DEBUG_ERROR, "evergo: no valid firmware FDT to merge from\n"));
    return;
  }

  /* /memory: LK fixes up the DRAM size it trained for this unit. */
  DramEnd = 0;
  FwMem = EvergoFdtFindNodePrefix (FwFdt, 0, "memory");
  ExtMem = EvergoFdtFindNodePrefix (Tree, 0, "memory");
  if ((FwMem >= 0) && (ExtMem >= 0)) {
    Reg = FdtGetProp (FwFdt, FwMem, "reg", &Len);
    if ((Reg != NULL) && (Len == 16)) {
      DramBase = EvergoFdtGetBe64 (Reg);
      DramSize = EvergoFdtGetBe64 (Reg + 8);
      DramEnd = DramBase + DramSize;
      if (FdtSetProp (Tree, ExtMem, "reg", Reg, Len) == 0) {
        DEBUG ((
          DEBUG_ERROR,
          "evergo: /memory from LK: base=0x%lx size=%lu MiB\n",
          (UINTN)DramBase,
          (UINTN)(DramSize >> 20)
          ));
      } else {
        DEBUG ((DEBUG_ERROR, "evergo: failed to update external /memory\n"));
      }
    } else {
      DEBUG ((DEBUG_ERROR, "evergo: LK /memory reg unexpected length %d\n", Len));
    }
  } else {
    DEBUG ((DEBUG_ERROR, "evergo: /memory missing (fw=%d ext=%d)\n", FwMem, ExtMem));
  }

  /* /reserved-memory: copy LK's mblock-* ranges absent from the static table. */
  FwRm = FdtPathOffset (FwFdt, "/reserved-memory");
  ExtRm = FdtPathOffset (Tree, "/reserved-memory");
  ReservedIndex = 0;
  ReservedAdded = 0;
  ReservedSkipped = 0;
  if ((FwRm >= 0) && (ExtRm >= 0)) {
    for (Child = FdtFirstSubnode (FwFdt, FwRm); Child >= 0;
         Child = FdtNextSubnode (FwFdt, Child)) {
      ReservedIndex++;
      Reg = FdtGetProp (FwFdt, Child, "reg", &Len);
      if ((Reg == NULL) || (Len != 16)) {
        continue;
      }
      Base = EvergoFdtGetBe64 (Reg);
      Size = EvergoFdtGetBe64 (Reg + 8);
      if ((Base < 0x40000000ULL) || (Size == 0) || (Size > (512ULL << 20)) ||
          (Base + Size < Base) || ((DramEnd != 0) && (Base + Size > DramEnd)) ||
          EvergoFdtReservedOverlaps (Tree, ExtRm, Base, Size)) {
        ReservedSkipped++;
        continue;
      }

      AsciiSPrint (Name, sizeof (Name), "lk-mblock-%u", ReservedIndex);
      NewNode = FdtAddSubnode (Tree, ExtRm, Name);
      if (NewNode < 0) {
        DEBUG ((DEBUG_ERROR, "evergo: add node %a failed: %d\n", Name, NewNode));
        ReservedSkipped++;
        continue;
      }
      if (FdtSetProp (Tree, NewNode, "reg", Reg, Len) != 0) {
        DEBUG ((DEBUG_ERROR, "evergo: set %a reg failed\n", Name));
        ReservedSkipped++;
        continue;
      }
      FdtSetProp (Tree, NewNode, "no-map", NULL, 0);
      ReservedAdded++;
    }
    DEBUG ((
      DEBUG_ERROR,
      "evergo: merged %u LK reservations, skipped %u of %u\n",
      ReservedAdded,
      ReservedSkipped,
      ReservedIndex
      ));
  } else {
    DEBUG ((DEBUG_ERROR, "evergo: /reserved-memory missing (fw=%d ext=%d)\n", FwRm, ExtRm));
  }

  /* /chosen: recover the panel module name LK put into its atag,videolfb. */
  FwChosen = FdtPathOffset (FwFdt, "/chosen");
  Lcm = NULL;
  if (FwChosen >= 0) {
    for (PropOff = FdtFirstPropertyOffset (FwFdt, FwChosen); PropOff >= 0;
         PropOff = FdtNextPropertyOffset (FwFdt, PropOff)) {
      FdtProp = FdtGetPropertyByOffset (FwFdt, PropOff, &Len);
      if ((FdtProp == NULL) || (Len <= 0)) {
        continue;
      }
      if (EvergoFdtContains ((CONST UINT8 *)FdtProp->Data, (UINT32)Len, "k16a_42_02_0b")) {
        Lcm = "k16a_42_02_0b_vdo";
        break;
      }
      if (EvergoFdtContains ((CONST UINT8 *)FdtProp->Data, (UINT32)Len, "k16a_36_02_0a")) {
        Lcm = "k16a_36_02_0a_vdo";
        break;
      }
    }
  }
  if (Lcm != NULL) {
    ExtChosen = FdtPathOffset (Tree, "/chosen");
    if ((ExtChosen >= 0) &&
        (FdtSetProp (Tree, ExtChosen, "evergo,lcm", Lcm, (UINT32)AsciiStrLen (Lcm) + 1) == 0)) {
      DEBUG ((DEBUG_ERROR, "evergo: panel module from LK: %a\n", Lcm));
    } else {
      DEBUG ((DEBUG_ERROR, "evergo: failed to set /chosen/evergo,lcm\n"));
    }
  } else {
    DEBUG ((DEBUG_ERROR, "evergo: no known panel module in LK /chosen\n"));
  }
}

/*
 * Boot the Linux kernel with the mainline DTB from the ESP instead of the
 * vendor tree LK handed over.  BDS starts \linux\Image directly, so the
 * UniXNU dtb= option is not involved; installing the tree into the EFI DTB
 * configuration table makes the Linux EFI stub pick it up.  A missing or
 * invalid file leaves the firmware tree in place.
 */
STATIC
VOID
EvergoInstallExternalDtb (
  IN EFI_HANDLE  Volume
  )
{
  EFI_STATUS                       Status;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;
  UINT8                            *Buf;
  VOID                             *Tree;
  UINTN                            Size;
  UINTN                            Chunk;
  INT32                            FdtStatus;

  if (EFI_ERROR (gBS->HandleProtocol (Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs))) {
    return;
  }
  if (EFI_ERROR (Fs->OpenVolume (Fs, &Root))) {
    return;
  }
  if (EFI_ERROR (Root->Open (Root, &File, (CHAR16 *)mEvergoDtbPath, EFI_FILE_MODE_READ, 0))) {
    Root->Close (Root);
    return;
  }

  Buf = AllocatePool (EVERGO_DTB_MAX_SIZE);
  if (Buf == NULL) {
    File->Close (File);
    Root->Close (Root);
    return;
  }

  Size = 0;
  while (Size < EVERGO_DTB_MAX_SIZE) {
    Chunk = EVERGO_DTB_MAX_SIZE - Size;
    if (EFI_ERROR (File->Read (File, &Chunk, Buf + Size)) || (Chunk == 0)) {
      break;
    }
    Size += Chunk;
  }
  File->Close (File);
  Root->Close (Root);

  /* FDT magic 0xd00dfeed, big endian, plus the 40-byte header. */
  if ((Size < 40) || (Buf[0] != 0xd0) || (Buf[1] != 0x0d) ||
      (Buf[2] != 0xfe) || (Buf[3] != 0xed)) {
    DEBUG ((DEBUG_ERROR, "evergo: %s missing or not an FDT (%u bytes)\n", mEvergoDtbPath, (UINT32)Size));
    FreePool (Buf);
    return;
  }
  if (FdtCheckHeader (Buf) != 0) {
    DEBUG ((DEBUG_ERROR, "evergo: %s failed FDT header check (%u bytes)\n", mEvergoDtbPath, (UINT32)Size));
    FreePool (Buf);
    return;
  }

  Tree = AllocatePool (EVERGO_DTB_WORK_SIZE);
  if (Tree == NULL) {
    FreePool (Buf);
    return;
  }
  FdtStatus = FdtOpenInto (Buf, Tree, EVERGO_DTB_WORK_SIZE);
  if (FdtStatus != 0) {
    DEBUG ((DEBUG_ERROR, "evergo: FdtOpenInto failed: %d\n", FdtStatus));
    FreePool (Tree);
    Status = gBS->InstallConfigurationTable (&gFdtTableGuid, Buf);
    if (EFI_ERROR (Status)) {
      FreePool (Buf);
    }
    return;
  }
  FreePool (Buf);

  EvergoMergeFirmwareDtb (Tree);
  FdtStatus = FdtPack (Tree);
  if (FdtStatus != 0) {
    DEBUG ((DEBUG_ERROR, "evergo: FdtPack failed: %d\n", FdtStatus));
  }

  Status = gBS->InstallConfigurationTable (&gFdtTableGuid, Tree);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "evergo: install external DTB failed: %r\n", Status));
    FreePool (Tree);
    return;
  }
  DEBUG ((
    DEBUG_ERROR,
    "evergo: external DTB %u bytes installed (merged LK memory/reserved/lcm)\n",
    (UINT32)FdtTotalSize (Tree)
    ));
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

    EvergoInstallExternalDtb (Handles[HandleIndex]);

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

STATIC
EFI_DEVICE_PATH_PROTOCOL *
EvergoFindFvFile (
  IN CONST EFI_GUID  *FileGuid
  )
{
  EFI_HANDLE                         *Handles;
  UINTN                              HandleCount;
  UINTN                              Index;
  EFI_FIRMWARE_VOLUME2_PROTOCOL      *Fv;
  EFI_FV_FILETYPE                    Type;
  EFI_FV_FILE_ATTRIBUTES             Attributes;
  UINT32                             AuthStatus;
  UINTN                              Size;
  EFI_HANDLE                         FvHandle;
  MEDIA_FW_VOL_FILEPATH_DEVICE_PATH  Node;

  Handles      = NULL;
  HandleCount  = 0;
  FvHandle     = NULL;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiFirmwareVolume2ProtocolGuid, NULL, &HandleCount, &Handles))) {
    return NULL;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    Fv = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiFirmwareVolume2ProtocolGuid, (VOID **)&Fv)) || (Fv == NULL)) {
      continue;
    }
    if (!EFI_ERROR (Fv->ReadFile (Fv, (EFI_GUID *)FileGuid, NULL, &Size, &Type, &Attributes, &AuthStatus))) {
      FvHandle = Handles[Index];
      break;
    }
  }
  FreePool (Handles);

  if ((FvHandle == NULL) || (DevicePathFromHandle (FvHandle) == NULL)) {
    return NULL;
  }

  EfiInitializeFwVolDevicepathNode (&Node, (EFI_GUID *)FileGuid);
  return AppendDevicePathNode (DevicePathFromHandle (FvHandle), (EFI_DEVICE_PATH_PROTOCOL *)&Node);
}

STATIC
VOID
EvergoRegisterAndroidBootOption (
  VOID
  )
{
  EFI_STATUS                 Status;
  EFI_DEVICE_PATH_PROTOCOL  *Path;
  UINT8                     *Option;
  UINTN                     OptionSize;
  UINTN                     PathSize;
  UINT8                     *P;
  UINT16                    *Order;
  UINTN                     OrderSize;
  UINT16                    *NewOrder;
  UINTN                     OrderIndex;
  UINTN                     OrderCount;
  UINTN                     Out;
  UINT16                    Number;
  UINT16                    Entry;
  VOID                      *Existing;
  UINTN                     ExistingSize;
  BOOLEAN                   Found;
  CHAR16                    Name[9];

  Path = EvergoFindFvFile (&mEvergoAndroidBootFileGuid);
  if (Path == NULL) {
    DEBUG ((DEBUG_ERROR, "evergo: Android boot application not found in any FV\n"));
    return;
  }

  PathSize   = GetDevicePathSize (Path);
  OptionSize = sizeof (UINT32) + sizeof (UINT16) + sizeof (mEvergoAndroidDesc) + PathSize;
  Option     = AllocateZeroPool (OptionSize);
  if (Option == NULL) {
    FreePool (Path);
    return;
  }

  P = Option;
  WriteUnaligned32 ((UINT32 *)P, LOAD_OPTION_ACTIVE);
  P += sizeof (UINT32);
  WriteUnaligned16 ((UINT16 *)P, (UINT16)PathSize);
  P += sizeof (UINT16);
  CopyMem (P, mEvergoAndroidDesc, sizeof (mEvergoAndroidDesc));
  P += sizeof (mEvergoAndroidDesc);
  CopyMem (P, Path, PathSize);
  FreePool (Path);

  Order     = EvergoGetBootVar (EFI_BOOT_ORDER_VARIABLE_NAME, &OrderSize);
  Found     = FALSE;
  Number    = 0;
  OrderCount = OrderSize / sizeof (UINT16);

  if (Order != NULL) {
    for (OrderIndex = 0; OrderIndex < OrderCount; OrderIndex++) {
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
  // Keep the first entry (Evergo Linux) as the default and put Android next.
  //
  NewOrder = AllocatePool ((OrderCount + 1) * sizeof (UINT16));
  if (NewOrder != NULL) {
    Out = 0;
    if (OrderCount > 0) {
      NewOrder[Out++] = Order[0];
      if (Order[0] != Number) {
        NewOrder[Out++] = Number;
      }
      for (OrderIndex = 1; OrderIndex < OrderCount; OrderIndex++) {
        Entry = Order[OrderIndex];
        if (Entry != Number) {
          NewOrder[Out++] = Entry;
        }
      }
    } else {
      NewOrder[Out++] = Number;
    }

    Status = gRT->SetVariable (EFI_BOOT_ORDER_VARIABLE_NAME, &gEfiGlobalVariableGuid, EVERGO_OPTION_ATTRIBUTES, Out * sizeof (UINT16), NewOrder);
    DEBUG ((DEBUG_ERROR, "evergo: Boot%04x added to BootOrder: %r\n", Number, Status));
    FreePool (NewOrder);
  }

  if (Order != NULL) {
    FreePool (Order);
  }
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
  EvergoRegisterAndroidBootOption ();

  //
  // The standard UEFI Boot Manager menu (BootManagerMenuApp) is launched
  // unconditionally from PlatformBootManagerPriorityBoot() below, so the
  // user does not have to hold Volume Up during boot.  The menu lists the
  // Boot#### entries, i.e. "Evergo Linux" (from the UFS ESP),
  // "Android (Slot A)" and "UniXNU" (UniXNUDxe, from the FV); selecting
  // one runs EfiBootManagerBoot() and returns to the menu when the payload
  // comes back ("Return to firmware" in UniXNU).  Keys: Volume Up/Down =
  // move, short Power = Enter, long Power = ESC.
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

  // Unregister Key Callback
  UnregisterKeyCallback ();

  //
  // Evergo always shows the system selection menu on every boot.  There is
  // no Volume Up hotkey requirement: PcdPlatformBootTimeOut is 0, so BDS
  // reaches this function immediately after PlatformBootManagerAfterConsole().
  //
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
