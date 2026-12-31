/** @file
  Boot Manager application: select Android slot A and reset through LK.

  Android bootloader_control v1 lives at misc + 2048.  This validates the
  structure and CRC exactly like the reference Camellia menu, sets the active
  slot to A, raises A's priority to 15 (lowering B from 15 to 14 only to break
  a tie), clears the stale BCB command in misc so LK takes the normal boot
  path, writes the block back, verifies it, and resets the board.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/BlockIo.h>

#define EVERGO_SLOT_CONTROL_OFFSET  0x800U
#define EVERGO_SLOT_CONTROL_SIZE    32U
#define EVERGO_BCB_SIZE             0x800U
#define EVERGO_IO_SIZE              4096U
#define EVERGO_MISC_SIZE            (512U * 1024U)
#define EVERGO_GPT_BUF_SIZE         (64U * 1024U)

STATIC
UINT32
EvergoCrc32 (
  IN CONST UINT8  *Data,
  IN UINTN        Length
  )
{
  UINT32  Crc;
  UINTN   Index;
  UINTN   Bit;

  Crc = 0xFFFFFFFFU;
  for (Index = 0; Index < Length; Index++) {
    Crc ^= Data[Index];
    for (Bit = 0; Bit < 8; Bit++) {
      Crc = (Crc >> 1) ^ ((Crc & 1) ? 0xEDB88320U : 0U);
    }
  }
  return ~Crc;
}

STATIC
UINT32
EvergoReadLe32 (
  IN CONST UINT8  *Data
  )
{
  return (UINT32)Data[0] |
         ((UINT32)Data[1] << 8) |
         ((UINT32)Data[2] << 16) |
         ((UINT32)Data[3] << 24);
}

STATIC
VOID
EvergoWriteLe32 (
  OUT UINT8   *Data,
  IN  UINT32  Value
  )
{
  Data[0] = (UINT8)Value;
  Data[1] = (UINT8)(Value >> 8);
  Data[2] = (UINT8)(Value >> 16);
  Data[3] = (UINT8)(Value >> 24);
}

STATIC
UINT64
EvergoReadLe64 (
  IN CONST UINT8  *Data
  )
{
  UINT64  Value;
  UINTN   Index;

  Value = 0;
  for (Index = 0; Index < 8; Index++) {
    Value |= (UINT64)Data[Index] << (Index * 8);
  }
  return Value;
}

STATIC
BOOLEAN
EvergoIsSlotControl (
  IN CONST UINT8  *Slot
  )
{
  return (((CompareMem (Slot, "_a\0\0", 4) == 0) ||
           (CompareMem (Slot, "_b\0\0", 4) == 0)) &&
          (CompareMem (Slot + 4, "BCAB", 4) == 0) &&
          (Slot[8] == 1) &&
          ((Slot[9] & 0x07) == 2));
}

STATIC
EFI_STATUS
EvergoFindMiscPartition (
  OUT EFI_BLOCK_IO_PROTOCOL  **BlockIoOut,
  OUT EFI_LBA                *StartLbaOut
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             *Handles;
  UINTN                  HandleCount;
  UINTN                  Index;
  UINTN                  EntryIndex;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  EFI_BLOCK_IO_PROTOCOL  *FoundBlockIo;
  EFI_BLOCK_IO_MEDIA     *Media;
  UINT8                  *Buf;
  UINTN                  Pages;
  UINT32                 DiskCount;
  UINT32                 GptCount;
  UINT32                 MiscCount;
  UINT64                 EntryLba;
  UINT64                 StartLba;
  UINT64                 EndLba;
  UINT64                 PartBytes;
  UINT32                 EntryCount;
  UINT32                 EntrySize;
  UINT64                 EntryBytes;
  UINT64                 ReadBytes;
  UINT8                  *Entry;
  CHAR16                 *Name;
  STATIC CONST UINT8     ZeroGuid[16] = { 0 };

  if ((BlockIoOut == NULL) || (StartLbaOut == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  *BlockIoOut   = NULL;
  *StartLbaOut  = 0;
  FoundBlockIo  = NULL;
  Handles       = NULL;
  HandleCount   = 0;
  DiskCount     = 0;
  GptCount      = 0;
  MiscCount     = 0;
  StartLba      = 0;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiBlockIoProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    Print (L"BlockIo locate failed: %r\n", Status);
    return Status;
  }

  Pages = EFI_SIZE_TO_PAGES (EVERGO_GPT_BUF_SIZE);
  Buf   = AllocateAlignedPages (Pages, EVERGO_IO_SIZE);
  if (Buf == NULL) {
    FreePool (Handles);
    return EFI_OUT_OF_RESOURCES;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    BlockIo = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo)) ||
        (BlockIo == NULL) || (BlockIo->Media == NULL) ||
        !BlockIo->Media->MediaPresent || BlockIo->Media->LogicalPartition) {
      continue;
    }

    DiskCount++;
    Media = BlockIo->Media;
    if ((Media->BlockSize == 0) || ((EVERGO_IO_SIZE % Media->BlockSize) != 0) ||
        (Media->IoAlign > EVERGO_IO_SIZE) || (Media->LastBlock < 2)) {
      continue;
    }

    /* Look for the primary GPT header at LBA 1 of each whole disk. */
    if (EFI_ERROR (BlockIo->ReadBlocks (BlockIo, Media->MediaId, 1, EVERGO_IO_SIZE, Buf)) ||
        (CompareMem (Buf, "EFI PART", 8) != 0)) {
      continue;
    }
    GptCount++;

    EntryLba   = EvergoReadLe64 (Buf + 72);
    EntryCount = EvergoReadLe32 (Buf + 80);
    EntrySize  = EvergoReadLe32 (Buf + 84);
    if ((EntryLba == 0) || (EntryLba > Media->LastBlock) ||
        (EntryCount == 0) || (EntryCount > 1024) ||
        (EntrySize < 128) || (EntrySize > 512)) {
      continue;
    }

    EntryBytes = (UINT64)EntryCount * (UINT64)EntrySize;
    if (EntryBytes > EVERGO_GPT_BUF_SIZE) {
      continue;
    }
    ReadBytes = ((EntryBytes + Media->BlockSize - 1) / Media->BlockSize) * Media->BlockSize;
    if ((ReadBytes == 0) || (ReadBytes > EVERGO_GPT_BUF_SIZE)) {
      continue;
    }
    if (EFI_ERROR (BlockIo->ReadBlocks (BlockIo, Media->MediaId, EntryLba, (UINTN)ReadBytes, Buf))) {
      continue;
    }

    for (EntryIndex = 0; EntryIndex < EntryCount; EntryIndex++) {
      Entry = Buf + EntryIndex * EntrySize;
      if (CompareMem (Entry, ZeroGuid, sizeof (ZeroGuid)) == 0) {
        continue;
      }

      Name = (CHAR16 *)(Entry + 56);
      if ((Name[0] != L'm') || (Name[1] != L'i') || (Name[2] != L's') ||
          (Name[3] != L'c') || (Name[4] != 0)) {
        continue;
      }

      StartLba = EvergoReadLe64 (Entry + 32);
      EndLba   = EvergoReadLe64 (Entry + 40);
      if ((EndLba < StartLba) || (EndLba > Media->LastBlock)) {
        continue;
      }
      PartBytes = (EndLba - StartLba + 1) * (UINT64)Media->BlockSize;
      if (PartBytes != EVERGO_MISC_SIZE) {
        continue;
      }

      MiscCount++;
      if (FoundBlockIo != NULL) {
        Print (L"Multiple misc partitions found.\n");
        FreeAlignedPages (Buf, Pages);
        FreePool (Handles);
        return EFI_SECURITY_VIOLATION;
      }
      FoundBlockIo = BlockIo;
      *StartLbaOut = (EFI_LBA)StartLba;
    }
  }

  FreeAlignedPages (Buf, Pages);
  FreePool (Handles);

  if (FoundBlockIo == NULL) {
    Print (
      L"blockio=%u disks=%u gpt=%u misc=%u\n",
      (UINT32)HandleCount,
      DiskCount,
      GptCount,
      MiscCount
      );
    Print (L"misc partition not found: %r\n", EFI_NOT_FOUND);
    return EFI_NOT_FOUND;
  }

  *BlockIoOut = FoundBlockIo;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EvergoSelectSlotA (
  IN EFI_BLOCK_IO_PROTOCOL  *BlockIo,
  IN EFI_LBA                StartLba
  )
{
  EFI_STATUS           Status;
  EFI_BLOCK_IO_MEDIA   *Media;
  UINT8                *Block;
  UINT8                *Original;
  UINT8                *Verify;
  UINT8                *Slot;
  UINTN                Pages;
  UINT32               StoredCrc;
  UINT32               NewCrc;

  Media = BlockIo->Media;
  if ((Media == NULL) || !Media->MediaPresent || Media->ReadOnly ||
      (Media->BlockSize == 0) || ((EVERGO_IO_SIZE % Media->BlockSize) != 0) ||
      (Media->IoAlign > EVERGO_IO_SIZE) || (StartLba > Media->LastBlock) ||
      (StartLba + (EVERGO_IO_SIZE / Media->BlockSize) - 1 > Media->LastBlock)) {
    return EFI_MEDIA_CHANGED;
  }

  Pages = EFI_SIZE_TO_PAGES (EVERGO_IO_SIZE);
  Block    = AllocateAlignedPages (Pages, EVERGO_IO_SIZE);
  Original = AllocateAlignedPages (Pages, EVERGO_IO_SIZE);
  Verify   = AllocateAlignedPages (Pages, EVERGO_IO_SIZE);
  if ((Block == NULL) || (Original == NULL) || (Verify == NULL)) {
    Status = EFI_OUT_OF_RESOURCES;
    goto Exit;
  }

  Status = BlockIo->ReadBlocks (BlockIo, Media->MediaId, StartLba, EVERGO_IO_SIZE, Block);
  if (EFI_ERROR (Status)) {
    Print (L"Failed to read misc partition: %r\n", Status);
    goto Exit;
  }

  Slot = Block + EVERGO_SLOT_CONTROL_OFFSET;
  if (!EvergoIsSlotControl (Slot)) {
    Print (L"Android slot metadata is invalid (magic/version/slot count).\n");
    Status = EFI_VOLUME_CORRUPTED;
    goto Exit;
  }

  StoredCrc = EvergoReadLe32 (Slot + 28);
  if (EvergoCrc32 (Slot, 28) != StoredCrc) {
    Print (L"Android slot metadata CRC32 mismatch.\n");
    Status = EFI_CRC_ERROR;
    goto Exit;
  }

  if (((Slot[12] & 0x0F) == 0) || ((Slot[12] & 0xF0) == 0) ||
      ((Slot[13] & 0x01) != 0)) {
    Print (L"Android slot A is not bootable (priority/retries/verity).\n");
    Status = EFI_NOT_FOUND;
    goto Exit;
  }

  CopyMem (Original, Block, EVERGO_IO_SIZE);

  /* Drop the stale misc BCB command (misc[0..2047]); keep slot metadata. */
  ZeroMem (Block, EVERGO_BCB_SIZE);

  Slot    = Block + EVERGO_SLOT_CONTROL_OFFSET;
  Slot[1] = 'a';
  Slot[12] = (UINT8)((Slot[12] & 0xF0) | 15);
  if ((Slot[14] & 0x0F) == 15) {
    Slot[14] = (UINT8)((Slot[14] & 0xF0) | 14);
  }
  NewCrc = EvergoCrc32 (Slot, 28);
  EvergoWriteLe32 (Slot + 28, NewCrc);

  Status = BlockIo->WriteBlocks (BlockIo, Media->MediaId, StartLba, EVERGO_IO_SIZE, Block);
  if (EFI_ERROR (Status)) {
    Print (L"Failed to write Android slot metadata: %r\n", Status);
    goto Exit;
  }

  Status = BlockIo->FlushBlocks (BlockIo);
  if (EFI_ERROR (Status)) {
    Print (L"Failed to flush Android slot metadata: %r\n", Status);
    goto Exit;
  }

  Status = BlockIo->ReadBlocks (BlockIo, Media->MediaId, StartLba, EVERGO_IO_SIZE, Verify);
  if (EFI_ERROR (Status) || (CompareMem (Verify, Block, EVERGO_IO_SIZE) != 0)) {
    Print (L"Android slot metadata read-back verification failed; rolling back.\n");
    if (!EFI_ERROR (BlockIo->WriteBlocks (BlockIo, Media->MediaId, StartLba, EVERGO_IO_SIZE, Original)) &&
        !EFI_ERROR (BlockIo->ReadBlocks (BlockIo, Media->MediaId, StartLba, EVERGO_IO_SIZE, Verify)) &&
        (CompareMem (Verify, Original, EVERGO_IO_SIZE) == 0)) {
      Print (L"misc restored to original contents.\n");
    } else {
      Print (L"misc rollback failed; do not reset.\n");
    }
    Status = EFI_DEVICE_ERROR;
    goto Exit;
  }

  Print (L"Android slot metadata updated: active=a, A priority=15.\n");
  Status = EFI_SUCCESS;

Exit:
  if (Block != NULL) {
    FreeAlignedPages (Block, Pages);
  }
  if (Original != NULL) {
    FreeAlignedPages (Original, Pages);
  }
  if (Verify != NULL) {
    FreeAlignedPages (Verify, Pages);
  }
  return Status;
}

EFI_STATUS
EFIAPI
EvergoAndroidBootEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                Status;
  EFI_BLOCK_IO_PROTOCOL     *MiscBlockIo;
  EFI_LBA                   MiscStartLba;

  (void)ImageHandle;
  (void)SystemTable;

  Print (L"Switching Android boot slot to A...\n");

  Status = EvergoFindMiscPartition (&MiscBlockIo, &MiscStartLba);
  if (EFI_ERROR (Status)) {
    gBS->Stall (5000000);
    return Status;
  }

  Status = EvergoSelectSlotA (MiscBlockIo, MiscStartLba);
  if (EFI_ERROR (Status)) {
    Print (L"Selecting Android slot A failed: %r\n", Status);
    gBS->Stall (5000000);
    return Status;
  }

  Print (L"Resetting into LK to boot Android from slot A...\n");
  gBS->Stall (500000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  CpuDeadLoop ();
  return EFI_SUCCESS;
}
