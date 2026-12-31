#include <Library/MemoryMapLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>

/*
 * evergo (Redmi Note 11 5G, MT6833P) memory map for the *cold-boot* UEFI path:
 *   LK loads boot.img kernel = BootShim + evergo.fd at 0x40080000,
 *   ramdisk (our FAT image with loader.efi + boot.xnup) at 0x51100000,
 *   DTB at 0x47C80000.
 *
 * Provenance per region is in EVERGO-BOOT-ARCHITECTURE-REVIEW.md §4.
 * "[DT]" = evergo's own reserved-memory / FDT; "[LK]" = stock boot.img geometry;
 * "[camellia]" = same-SoC MT6833 UEFI reference, not yet verified on evergo.
 *
 * The hot-jump-only regions of the camellia/lancelot templates (0x9C000000
 * scanout, 0xA4000000 FB handoff, XNU fixed window) are intentionally removed:
 * the cold-boot path carries its payload in the boot.img ramdisk.
 *
 * CAUTION: 0x98000000 is NOT free.  LK reserves it as md_mem_usage (md1img is
 * loaded at 0x98000000) and programs EMI MPU region 10 over 0x98000000..0x9A51FFFF
 * (plus region 16 over 0x9B000000..0x9B14FFFF).  Writes from the AP to a
 * protected window are silently dropped and reads return zero.  If these
 * windows were missing from this table the 64 MiB linux/Image buffer would
 * land at 0x9605C018..0x9A090000, half inside the MPU window: the first half
 * reads back fine while the second half reads back zeros once evicted from the
 * D-cache.  Keep them reserved.
 */
STATIC
EFI_MEMORY_REGION_DESCRIPTOR
gMemoryDescriptor[] = {
  // Name, Address, Length, HobOption, ResourceType, ResourceAttribute, MemoryType, ArmAttribute

  // ---- UEFI / boot chain ----
  // HOT-JUMP layout: the FD is copied to 0xB0000000 and the stack PCD is
  // 0xB0200000 (both inside the DTB no-map slot uefi-fd@B0000000). The MMU tables
  // built from this table MUST cover the real stack, or the first stack
  // access after ArmConfigureMmu faults.
  // NOTE: these regions MUST NOT overlap. ValidateMemoryMap() sorts by
  // base address and calls CpuDeadLoop() on any adjacent overlap, which is a
  // silent hang because the UART is disabled. The FD is 2 MiB and ends exactly
  // where the stack begins.
  {"UEFI Stack",         0xB0200000, 0x00040000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
  {"Evergo Trace",        0xB0300000, 0x00010000, AddMem, Reserv, SYS_MEM_CAP, BsData, WRITE_BACK},// TRC1 ring; inside the 4 MiB FD reservation, proven writable from both sides
  {"UEFI FD",            0xB0000000, 0x00200000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},   // 2 MiB FD; stack at 0xB0200000 inside the 4 MiB DTB no-map slot
  // The DXE heap is ALSO the HOB list / page-table / allocation arena
  // (Sec.c: HobConstructor(heap, heap+size); ArmConfigureMmu allocates the
  // translation tables from it). It previously sat at 0x40280000, i.e. inside
  // the running kernel's System RAM (Kernel code 0x40080000-0x41f7ffff,
  // Kernel data 0x42790000-0x4329afff on 2026-11-05) - live kernel memory.
  // It now lives inside the EXISTING no-map DTB reservation
  // xnup-payload@B5400000 (reg = 0xb5400000 + 0x4000000), which Linux already
  // keeps out of System RAM, so no boot-image change is required. Only the
  // 16 MiB TAIL of that window is used, so the first 48 MiB
  // [0xb5400000,0xb8400000) stays free for the XNU payload image that
  // CamelliaUniXNULoaderDxe expects to publish at 0xA4000780 with
  // RAM_PARTITION_LBA=2048 (payload partition = Base + 1 MiB).
  // Budget: 55 FFS images 3.6 MiB + decompressed FVMAIN 3.16 MiB + DxeCore
  // + pools/stacks/page tables < 9 MiB, so 16 MiB has room but not much slack.
  // Change this only together with preflight_testd.sh and the stage1
  // cache-maintenance range.
  // XNUP payload window (XnuLoader.h: XNU_PAYLOAD_BASE). Reserved (not SYS_MEM)
  // so DXE never allocates inside it: the container and the beacon mirror
  // at 0xB6BE0000 must survive until the loader reads them.
  // BootShim copies the
  // container here before the jump, so UEFI must be able to READ it: without
  // this entry the first access in XnuLoaderPayloadPresent() takes a
  // translation fault and the boot dies silently right after AfterConsole.
  {"XNUP Payload",       0xB5400000, 0x01800000, AddMem, Reserv,  SYS_MEM_CAP, BsData, WRITE_BACK},
  // Trace copy C: FB handoff page immediately AFTER the DTB pointer slot
  // 0xA40007F8; the handoff magic (0xA4000000) and the published DTB stay
  // untouched, the records live at 0xA4000800..0xA4001000 inside the same
  // AddDev MmIO page.
  {"FB Handoff",         0xA4000000, 0x00100000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"DXE Heap",           0xB6C00000, 0x02800000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},
  {"Boot DTB",           0x47C80000, 0x00080000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [LK] tags/dtb 0x47C80000; evergo.dtb is 285925 bytes, so 0x30000 was too small (FdtGetProp walked into unmapped tail)
  {"Boot Ramdisk",       0x51100000, 0x05000000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [LK] ramdisk 0x51100000, 80 MiB FAT ESP (unixnu.toml + 66 MiB linux/Image)
  // Linux EFI stub kernel is a 66 MiB PE32+ image: LoadImage needs the whole file
  // buffer (~66 MiB) plus the image pages (~66 MiB) at once. The DXE heap alone
  // (40 MiB) cannot hold that, so expose a 256 MiB free-DRAM window that sits
  // between the end of the ramdisk (0x56100000) and AP MD SMEM (0x6C000000) and
  // is System RAM on this board. It becomes EfiLoaderCode/Data for the kernel.
  {"Linux Image RAM",    0x58000000, 0x10000000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv, WRITE_BACK},

  // ---- evergo reserved memory from its own DTB / /proc/cmdline ----
  {"AEE Debug Kinfo",    0x48080000, 0x00010000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-17
  {"pstore / ramoops",   0x48090000, 0x000E0000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-18 + cmdline
  {"minirdump",          0x48170000, 0x00010000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-19
  {"ATF Reserved",       0x48C00000, 0x00200000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-7
  {"AP MD C SMEM",       0x6C000000, 0x02960000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-31
  {"TEE Reserved",       0x70000000, 0x05B00000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-14
  {"SPM Reserved",       0x77FF0000, 0x00010000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-21
  {"AP MD NC SMEM",      0x7A000000, 0x001B0000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-30
  // LK mblock-30 ap_md_c_smem is 0x78000000 + 0x1560000; EMI MPU region 24
  // covers 0x78000000..0x7955FFFF.  The tail is already inside "LK Framebuffer"
  // below, so only the uncovered head (up to 0x78170000) is added here.
  {"AP MD C SMEM head",  0x78000000, 0x00170000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [LK] mblock-30 head; EMI MPU region 24
  {"LK Framebuffer",     0x78170000, 0x01BE0000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_THROUGH},// [DT /chosen atag,videolfb cell[3]] evergo LK fb base, vram 0x1be0000
  {"Android Framebuffer",0x7C610000, 0x01DF0000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_THROUGH},// [DT mblock-20]
  {"TEE REE",            0x7E400000, 0x00C00000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-13
  {"TEE SecMem",         0x7F000000, 0x00400000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-10
  {"GZ Log",             0x7F400000, 0x00041000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-5
  {"MCUPM Reserved",     0x7F500000, 0x00100000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-15
  {"GZ",                 0x7F600000, 0x00800000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-4
  {"SSPM Reserved",      0x7FEB0000, 0x00100000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-11
  {"log_store",          0x7FFBF000, 0x00040000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-6
  {"EMI MBIST",          0x7FFFF000, 0x00001000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-3
  {"DRDI Memory",        0x9A090000, 0x00480000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-28 (inside EMI MPU region 10)
  // LK md_mem_usage windows: md1img is loaded at 0x98000000 and LK programs
  // EMI MPU region 10 over 0x98000000..0x9A51FFFF and region 16 over
  // 0x9B000000..0x9B14FFFF.  AP writes there are dropped (reads return 0).
  {"MD Mem Usage 0",     0x98000000, 0x02090000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [LK] md_mem_usage; EMI MPU region 10 head
  {"MD Mem Usage 0 tail",0x9A510000, 0x00010000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [LK] mblock-24 md_mem_usage; EMI MPU region 10 tail
  {"MD Mem Usage 1",     0x9B000000, 0x00150000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [LK] mblock-25 md_mem_usage; EMI MPU region 16
  {"MD Mem Usage",       0x9C000000, 0x079B0000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-26 (EMI MPU regions 15/14)
  // FrameBufferSerialPortLib reads the handoff magic at 0xA4000000 on every
  // DEBUG print. It MUST be mapped, or the first SerialPortWrite after
  // ArmConfigureMmu faults on an unmapped address and hangs (0xA4000000 is
  // Linux System RAM, so an unmatched stale-magic read is harmless and ignored).
  {"MD Mem Usage 2",     0xB3BD0000, 0x01730000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-28
  {"SCP Reserved",       0xB9400000, 0x00400000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-22
  {"TEE Log",            0xBFC00000, 0x00020000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-12
  {"PICACHU",            0xBFD00000, 0x00080000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-16
  {"ATF Log",            0xBFE00000, 0x00040000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-9
  {"CCCI Tag Mem",       0xBFF70000, 0x00010000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-23
  {"ATF Ramdump",        0xBFF80000, 0x00080000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-8
  {"DPM Reserved",       0xFFE60000, 0x00190000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK},   // [DT] mblock-32

  // ---- High DDR (System RAM above 4 GiB) ----
  // LK reports 8 GiB of DRAM starting at 0x40000000, so 0x100000000..0x23fffffff
  // is ordinary RAM (the panel/GPU/modem scanout buffers can live there too).
  // Keep it mapped in the UEFI page tables, but publish it as EfiLoaderData
  // rather than EfiReservedMemoryType: GCD marks the allocation HOB range as
  // allocated so DXE never hands it out, while the Linux EFI memory map treats
  // EFI_LOADER_DATA with WB capabilities as usable System RAM.
  {"High DDR RAM",       0x100000000, 0x140000000, AddMem, SYS_MEM, SYS_MEM_CAP, LdData, WRITE_THROUGH},

  // ---- Register Regions ----
  {"GIC Distributor",    0x0C000000, 0x00040000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"GIC Redistributors", 0x0C040000, 0x00200000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Top Ck Gen",         0x10000000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Infra Cfg AO",       0x10001000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Pinctrl",            0x10005000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"SPM Control",        0x10006000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"WatchDog Timer",     0x10007000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"AP Mixed",           0x1000C000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"AP Mixed 2",         0x1000D000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Keypad",             0x10010000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"PMIC Wrapper",       0x10026000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"EMI",                0x10219000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"USB2 PHY",           0x11CC0000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"MUSB MAC",           0x11200000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"UFSHCI",             0x11270000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"UFS M-PHY",          0x11FA0000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"MFG Configuration",  0x13000000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Mali Registers",     0x13040000, 0x00004000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"DISP Config",        0x14000000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"DISP OVL0",          0x14005000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"DISP OVL0 2L",       0x14006000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"DISP RDMA0",         0x14007000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"DSI0",               0x14013000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE}
};

VOID
GetMemoryMap (
  OUT EFI_MEMORY_REGION_DESCRIPTOR **MemoryDescriptor,
  OUT UINT8                         *MemoryDescriptorCount
)
{
  *MemoryDescriptor      = gMemoryDescriptor;
  *MemoryDescriptorCount = ARRAY_SIZE (gMemoryDescriptor);
}
