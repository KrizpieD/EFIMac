#ifndef __PPC_BOOTLOADER_H__
#define __PPC_BOOTLOADER_H__

#include <efi.h>

// Boot modes
#define PPC_BOOT_MODE_NORMAL    0
#define PPC_BOOT_MODE_RECOVERY  1
#define PPC_BOOT_MODE_DIAGNOSTIC 2

// Boot parameters structure
typedef struct {
    UINT32 BootMode;
    UINT32 MemorySizeMB;
    UINT32 VideoMode;
    BOOLEAN EnableDebug;
    CHAR16* CommandLine;
} PPC_BOOT_PARAMETERS;

// Classic Mac OS PPC boot memory map (guest-visible addresses)
#define PPC_ROM_GUEST_BASE      0xFFF00000  // ROM window (classic PPC Macs)
#define PPC_ROM_MAX_SIZE        0x00400000  // 4 MB ROM window
#define PPC_ROM_DEFAULT_PATH    L"\\System\\MacOS\\ROM"
#define PPC_RESET_VECTOR        (PPC_ROM_GUEST_BASE + 0x100)
#define PPC_NANOKERNEL_BOOT_OFFSET 0x310000  // New World nanokernel boot entry (SheepShaver)
// The 68K emulator's kernel-trap table, as patched by PpcPatchNewWorldRom:
// LA_EmulatorCode is redirected from the baked 0x68060000 (RAM) to the ROM
// window at ROM base + 0x360000, so LA_EmulatorCode + KernelTrapTableOffset
// (0xE8C0) = ROM base + 0x36E8C0 = 0x40B6E8C0. The nanokernel's boot tail
// blrls to this address; the original `twui r31,0` dispatch table there is
// patched to `b 0x36f900` (the emulator-start routine), so no trap fires.
#define PPC_NEW_WORLD_ROM_LA_EMULCODE_BASE (PPC_NEW_WORLD_ROM_GUEST_BASE + 0x360000)
#define PPC_NEW_WORLD_ROM_KERNEL_TRAP_TABLE_OFFSET 0xE8C0
#define PPC_EMULATOR_TRAP_TABLE (PPC_NEW_WORLD_ROM_LA_EMULCODE_BASE + PPC_NEW_WORLD_ROM_KERNEL_TRAP_TABLE_OFFSET)

// SheepShaver-faithful 68K emulator activation (New World ROM only).
// PpcPatchNewWorldRom writes:
//  - the ROM boot structure (ROM + 0x30d000): LA_InfoRecord/LA_KernelData/
//    LA_EmulatorData = 0x68ffe000/0x68fff000, LA_DispatchTable = ROM + 0x380000,
//    LA_EmulatorCode = ROM + 0x360000, physical RAM base = 0, 68K reset vector
//    = ROM + 0x2a;
//  - the kernel-trap table (ROM + 0x36E8C0, the `twui r31,n` table) as
//    absolute branches to the emulator-entry routines at ROM + 0x36F900..0x36FD00;
//  - those entry routines (SheepShaver's emulator-start/MixedMode/Reset/FC1E/
//    FE0A/FE0F fragments, 27 words each), with the emulator-start fragment's
//    final `blr` redirected to the injected 68K DR-emulator entry routine
//    (ROM + 0x36f700, SheepShaver's execute_68k contract: full 68K context +
//    first opcode dispatch) and the ed.v[0x814] dispatch helper (ROM + 0x36f7c0);
//  - the 68K opcode dispatch table (ROM + 0x380000, one 8-byte entry per 16-bit
//    opcode): slots for the EMUL_OP extended opcodes (0xFE40..0xFE40+OP_MAX+2)
//    at ROM + 0x3FF200 become `POWERPC_EMUL_OP | n` markers ("mulli r0,r0,n")
//    followed by `b 0x366084` (re-enter the DR emulator loop). The interpreter
//    intercepts those markers (see PpcEmulatorDispatchOp in interpreter.c).
#define PPC_NEW_WORLD_ROM_BOOT_STRUCT_OFFSET     0x30D000
#define PPC_NEW_WORLD_ROM_TRAP_TABLE_OFFSET      0x36E8C0
#define PPC_NEW_WORLD_ROM_EMUL_START_OFFSET      0x36F900
#define PPC_NEW_WORLD_ROM_DISPATCH_TABLE_OFFSET  0x380000
#define PPC_NEW_WORLD_ROM_EMUL_OP_ENTRY_OFFSET   0x3FF200  // (0xFE40 << 3)
#define PPC_NEW_WORLD_ROM_EMUL_OP_END_OFFSET     0x3FF400
#define PPC_EMUL_OP_MARKER                       0x18000000  // mulli r0,r0,n (n = marker)
#define PPC_EMUL_OP_DISPATCH_GUEST_BASE (PPC_NEW_WORLD_ROM_GUEST_BASE + PPC_NEW_WORLD_ROM_EMUL_OP_ENTRY_OFFSET)
#define PPC_EMUL_OP_DISPATCH_GUEST_END  (PPC_NEW_WORLD_ROM_GUEST_BASE + PPC_NEW_WORLD_ROM_EMUL_OP_END_OFFSET)

// XLM ("eXtra Low Memory") globals written by the bootloader and consumed by the
// 68K emulator entry routines (SheepShaver's xlowmem.h layout). They live above
// the 0x0-0x2000 low-memory region the nanokernel zeroes during boot.
#define PPC_XLM_SIGNATURE_OFFSET   0x2800  // 'Baah'
#define PPC_XLM_KERNEL_DATA_OFFSET 0x2804  // r1 the emulator switches to
#define PPC_XLM_TOC_OFFSET         0x2808
#define PPC_XLM_SHEEP_OBJ_OFFSET   0x280C
#define PPC_XLM_RUN_MODE_OFFSET    0x2810  // MODE_68K=0, MODE_NATIVE=1, MODE_EMUL_OP=2
#define PPC_XLM_68K_R25_OFFSET     0x2814  // native 68K PC slot
#define PPC_XLM_IRQ_NEST_OFFSET    0x2818
#define PPC_XLM_PVR_OFFSET         0x281C
#define PPC_XLM_BUS_CLOCK_OFFSET   0x2820

// OP_* selectors for the EMUL_OP markers (SheepShaver's emul_op.h order). The
// marker n in `mulli r0,r0,n` maps to EmulOp(selector) = n - 3 for n >= 3.
enum {
    PPC_OP_BREAK = 0,
    PPC_OP_XPRAM1, PPC_OP_XPRAM2, PPC_OP_XPRAM3,
    PPC_OP_NVRAM1, PPC_OP_NVRAM2, PPC_OP_NVRAM3,
    PPC_OP_FIX_MEMTOP, PPC_OP_FIX_MEMSIZE, PPC_OP_FIX_BOOTSTACK,
    PPC_OP_SONY_OPEN, PPC_OP_SONY_PRIME, PPC_OP_SONY_CONTROL, PPC_OP_SONY_STATUS,
    PPC_OP_DISK_OPEN, PPC_OP_DISK_PRIME, PPC_OP_DISK_CONTROL, PPC_OP_DISK_STATUS,
    PPC_OP_CDROM_OPEN, PPC_OP_CDROM_PRIME, PPC_OP_CDROM_CONTROL, PPC_OP_CDROM_STATUS,
    PPC_OP_AUDIO_DISPATCH,
    PPC_OP_SOUNDIN_OPEN, PPC_OP_SOUNDIN_PRIME, PPC_OP_SOUNDIN_CONTROL,
    PPC_OP_SOUNDIN_STATUS, PPC_OP_SOUNDIN_CLOSE,
    PPC_OP_ADBOP,
    PPC_OP_INSTIME, PPC_OP_RMVTIME, PPC_OP_PRIMETIME, PPC_OP_MICROSECONDS,
    PPC_OP_ZERO_SCRAP, PPC_OP_PUT_SCRAP, PPC_OP_GET_SCRAP,
    PPC_OP_DEBUG_STR, PPC_OP_INSTALL_DRIVERS, PPC_OP_NAME_REGISTRY,
    PPC_OP_RESET, PPC_OP_IRQ,
    PPC_OP_SCSI_DISPATCH, PPC_OP_SCSI_ATOMIC,
    PPC_OP_CHECK_SYSV, PPC_OP_NTRB_17_PATCH, PPC_OP_NTRB_17_PATCH2,
    PPC_OP_NTRB_17_PATCH3, PPC_OP_NTRB_17_PATCH4, PPC_OP_CHECKLOAD,
    PPC_OP_EXTFS_COMM, PPC_OP_EXTFS_HFS,
    PPC_OP_IDLE_TIME, PPC_OP_IDLE_TIME_2,
    PPC_OP_MAX
};
#define PPC_GUEST_STEP_BUDGET   150000000   // Continuous-run instruction budget
#define PPC_LOW_MEM_GUEST_BASE  0x00000000  // Low-memory globals
#define PPC_LOW_MEM_SIZE        0x00040000  // 256 KB (covers the nanokernel's fixed stack/context at 0xA000-0x1A000)

// PHASE A: contiguous boot RAM bank at guest physical 0. Classic PPC Macs
// map system RAM from physical 0; the nanokernel places its boot workspace,
// kernel data page, EWA, private stacks (~0x7Exxxx) and spinlock structures
// there. One bank backs the whole window instead of the former 256 KB
// low-memory region plus a hand-carved stack hole at [0x600000,0x800000).
#define PPC_BOOT_RAM_BANK_GUEST_BASE  0x00000000
#define PPC_BOOT_RAM_BANK_SIZE        0x01000000  // 16 MB

// Classic Mac OS PPC kernel/system area. The nanokernel hard-codes its kernel
// stack/heap in the 0x68F0xxxx range (e.g. addis/ori 0x68F168F1 at the boot
// entry and in the first-task setup), which is the standard 0x68000000 system
// area on every New World Mac. The emulator has no MMU/BAT translation, so the
// logical area is backed directly with guest RAM.
#define PPC_NK_SYSTEM_AREA_GUEST_BASE 0x68000000
#define PPC_NK_SYSTEM_AREA_SIZE       0x08000000  // 128 MB

// New World "Mac OS ROM" images are 4 MB but boot from offset 0x310000. A 4 MB
// window at PPC_ROM_GUEST_BASE (the top of the 32-bit space) can only address
// offsets < 1 MB, so New World ROMs are mapped lower, at SheepShaver's
// ROM_BASE (0x40800000); ROM base + 0x310000 = 0x40B10000 is the boot entry.
#define PPC_NEW_WORLD_ROM_GUEST_BASE 0x40800000

// Which kind of system ROM is installed. Old World is a classic PowerPC
// firmware dump (System 7 through early Mac OS 8); New World is the
// "Mac OS ROM" file (Mac OS 8.5 and later, CHRP-style <CHRP-BOOT> header);
// DEMO is the self-contained fallback image with no Mac firmware.
#define PPC_ROM_TYPE_UNKNOWN    0
#define PPC_ROM_TYPE_OLD_WORLD  1
#define PPC_ROM_TYPE_NEW_WORLD  2
#define PPC_ROM_TYPE_DEMO       3

// Low-memory global offsets (emulator-defined boot info block)
#define PPC_LOW_MEM_MAGIC_OFFSET    0x0000
#define PPC_LOW_MEM_BOOTINFO_OFFSET 0x0100
// Boot-info block fields at PPC_LOW_MEM_BOOTINFO_OFFSET. Field 0..4 = RAM
// base/size, ROM base/size, ROM type (see PpcPrepareSystemForBoot). Field +20
// carries the guest base of the staged 68K OS bootstrap file so the DR handoff
// (which jumps to low-RAM 0x0) can relocate the real 68K boot stub there.
#define PPC_LOW_MEM_BOOTINFO_OSRUNTIME_OFFSET  20

// Guest area where the classic Mac OS 68K bootstrap file (the "System" data
// fork) is staged during boot prep, ready for the DR handoff to relocate its
// 68K boot stub into low RAM. Backed by the mapped nanokernel system area
// (0x68000000-0x70000000), well clear of the NK's own 0x68F0-0x68FF usage.
#define PPC_OS_RUNTIME_GUEST_BASE  0x69000000
#define PPC_OS_RUNTIME_MAX_SIZE    0x01000000  // 16 MB (fits the 7 MB System)

extern UINT8 *g_PpcSystemForkCopy;
extern UINTN  g_PpcSystemForkCopyLen;

// System Folder layout on the boot volume (classic Mac OS)
#define PPC_SYSTEM_FOLDER_PATH      L"\\System Folder"
#define PPC_SYSTEM_FILE_PATH        L"\\System Folder\\System"
#define PPC_FINDER_FILE_PATH        L"\\System Folder\\Finder"
#define PPC_EXTENSIONS_DIR_PATH     L"\\System Folder\\Extensions"
#define PPC_SYSTEM_FOLDER_ROM_PATH  L"\\System Folder\\Extensions\\Mac OS ROM"

// HFS volume paths (Mac-style ':' separators) used when the System Folder is
// read from an attached Mac OS disc through the in-emulator HFS reader instead
// of the FAT boot volume.
#define PPC_HFS_SYSTEM_FOLDER_PATH  L"System Folder"
#define PPC_HFS_SYSTEM_FILE_PATH    L"System Folder:System"
#define PPC_HFS_FINDER_FILE_PATH    L"System Folder:Finder"
#define PPC_HFS_ROM_FILE_PATH       L"System Folder:Extensions:Mac OS ROM"

// Guest staging areas for system files and drivers
#define PPC_SYSTEM_AREA_GUEST_BASE  0x20000000  // System + Finder + Mac OS ROM
#define PPC_SYSTEM_AREA_SIZE        0x01000000  // 16 MB
#define PPC_DRIVER_AREA_GUEST_BASE  0x21000000  // Extensions (drivers)
#define PPC_DRIVER_AREA_SIZE        0x02000000  // 32 MB

// Limits for the system file / driver registry
#define PPC_SYSTEM_FOLDER_PATH_MAX  256
#define PPC_SYSTEM_FILE_NAME_MAX    64
#define PPC_SYSTEM_FILE_PATH_MAX    260
#define PPC_MAX_SYSTEM_FILES        6
#define PPC_MAX_DRIVERS             64

// Types of classic Mac OS system files
typedef enum {
    PPC_SYSTEM_FILE_TYPE_UNKNOWN = 0,
    PPC_SYSTEM_FILE_TYPE_SYSTEM,   // System file
    PPC_SYSTEM_FILE_TYPE_FINDER,   // Finder
    PPC_SYSTEM_FILE_TYPE_ROM,      // Mac OS ROM file
    PPC_SYSTEM_FILE_TYPE_DRIVER    // extension in the Extensions folder
} PPC_SYSTEM_FILE_TYPE;

// A staged system file or driver
typedef struct {
    PPC_SYSTEM_FILE_TYPE Type;
    BOOLEAN Loaded;
    CHAR16  Name[PPC_SYSTEM_FILE_NAME_MAX];
    CHAR16  Path[PPC_SYSTEM_FILE_PATH_MAX];
    UINT64  FileSize;      // size on disk
    UINT64  GuestAddress;  // guest address where staged (0 if not loaded)
    UINT64  StagedSize;    // bytes staged into guest memory
    UINT32  HfsId;         // catalog ID when sourced from the HFS reader (0 otherwise)
} PPC_SYSTEM_FILE;

// Aggregate report of the System Folder scan / staging results
typedef struct {
    BOOLEAN Found;
    CHAR16  Path[PPC_SYSTEM_FOLDER_PATH_MAX];
    BOOLEAN SystemPresent;
    BOOLEAN FinderPresent;
    BOOLEAN ExtensionsPresent;
    BOOLEAN MacOsRomPresent;
    UINTN   FileCount;
    UINTN   LoadedFileCount;
    UINTN   DriverCount;
    UINTN   LoadedDriverCount;
    UINT64  TotalStagedBytes;
    UINT64  SystemAreaBase;
    UINT64  DriverAreaBase;
} PPC_SYSTEM_FOLDER_INFO;

// Guest memory map as installed for a classic Mac OS boot
typedef struct {
    BOOLEAN RomInstalled;
    UINT64  RomBase;
    UINT64  RomSize;
    UINT32  RomType;           // PPC_ROM_TYPE_* (OLD_WORLD / NEW_WORLD / DEMO)
    BOOLEAN LowMemoryInstalled;
    UINT64  LowMemoryBase;
    UINT64  LowMemorySize;
    BOOLEAN Ready;
} PPC_GUEST_MEMORY_MAP;

// Boot information structure
typedef struct {
    BOOLEAN IsInitialized;
    EFI_PHYSICAL_ADDRESS KernelAddress;
    UINT64 KernelSize;
    BOOLEAN KernelLoaded;
    BOOLEAN SystemReady;
    PPC_GUEST_MEMORY_MAP MemoryMap;
    PPC_SYSTEM_FOLDER_INFO SystemFolder;
} PPC_BOOT_INFO;

/**
  Initialize PowerPC bootloader
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcInitializeBootloader (
    VOID
    );

/**
  Load kernel image into memory
  @param[in]  ImagePath      Path to the kernel image
  @param[out] KernelAddress  Pointer to store kernel load address
  @param[out] KernelSize     Pointer to store kernel size
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcLoadKernel (
    IN  CHAR16* ImagePath,
    OUT EFI_PHYSICAL_ADDRESS* KernelAddress,
    OUT UINT64* KernelSize
    );

/**
  Boot the PowerPC system
  @param[in] KernelAddress Address of kernel to boot
  @param[in] KernelSize    Size of kernel to boot
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcBootSystem (
    IN EFI_PHYSICAL_ADDRESS KernelAddress,
    IN UINT64               KernelSize
    );

/**
  Load a boot image into memory
  @param[in]  ImagePath   Path to the boot image
  @param[out] ImageBuffer Pointer to store image buffer address
  @param[out] ImageSize   Pointer to store image size
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcLoadBootImage (
    IN  CHAR16* ImagePath,
    OUT VOID**  ImageBuffer,
    OUT UINT64* ImageSize
    );

/**
  Set boot parameters for system boot
  @param[in] Parameters Boot parameters to set
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcSetBootParameters (
    IN PPC_BOOT_PARAMETERS* Parameters
    );

/**
  Get current boot information
  @param[out] BootInfo Pointer to structure to fill with boot info
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcGetBootInfo (
    OUT PPC_BOOT_INFO* BootInfo
    );

/**
  Set up the boot environment for the PowerPC system
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcSetupBootEnvironment (
    VOID
    );

/**
  Verify a loaded kernel image: bounds check against guest RAM and
  read the first word to confirm the data was read correctly.
  @param[in] KernelAddress Address of the loaded kernel
  @param[in] KernelSize    Size of the loaded kernel
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcVerifyKernel (
    IN  EFI_PHYSICAL_ADDRESS KernelAddress,
    IN  UINT64               KernelSize
    );

/**
  Load a system ROM image into memory
  @param[in]  RomPath    Path to the ROM image
  @param[out] RomBuffer  Pointer to store ROM buffer address
  @param[out] RomSize    Pointer to store ROM size
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcLoadSystemRom (
    IN  CHAR16* RomPath,
    OUT VOID**  RomBuffer,
    OUT UINT64* RomSize
    );

/**
  Load a system ROM image from the boot volume and map it into guest memory
  at PPC_ROM_GUEST_BASE as a read-only region.
  @param[in]  RomPath     Path to the ROM image on the boot volume
  @param[out] RomAddress  Guest address of the installed ROM (may be NULL)
  @param[out] RomSize     Installed ROM size in bytes (may be NULL)
  @retval EFI_SUCCESS          ROM installed
  @retval EFI_NOT_FOUND        ROM file not present on the volume
  @retval EFI_ALREADY_STARTED  A ROM is already installed
**/
EFI_STATUS
EFIAPI
PpcInstallSystemRom (
    IN  CHAR16* RomPath,
    OUT UINT64* RomAddress,
    OUT UINT64* RomSize
    );

/**
  Install a self-contained demo ROM at PPC_ROM_GUEST_BASE (read-only). The
  demo ROM contains a small reset-vector program that reads the ROM magic
  word and stores its successor into guest RAM.
  @param[out] RomAddress  Guest address of the installed ROM (may be NULL)
  @param[out] RomSize     Installed ROM size in bytes (may be NULL)
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcInstallDemoRom (
    OUT UINT64* RomAddress,
    OUT UINT64* RomSize
    );

/**
  Install the classic Mac OS low-memory globals region at guest 0x00000000
  (16 KB, read/write) as a dedicated region below the kernel base.
  @param[out] LowMemAddress  Guest address of the region (may be NULL)
  @param[out] LowMemSize     Region size in bytes (may be NULL)
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcInstallLowMemory (
    OUT UINT64* LowMemAddress,
    OUT UINT64* LowMemSize
    );

/**
  Install the classic Mac OS kernel/system area region at guest 0x68000000
  (128 MB, read/write). The nanokernel keeps its kernel stack and heap in
  this range (fixed 0x68F0xxxx addresses) on all New World Macs; back it
  directly since the emulator does not implement segment/BAT translation.
  @retval EFI_ALREADY_STARTED  Region already installed
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcInstallNkSystemArea (
    VOID
    );

/**
  Run the boot memory map / system initialization self-test: low-memory
  read/write, ROM read-only enforcement, and a cross-region ROM -> RAM
  program executed from the reset vector.
  @retval EFI_SUCCESS       All checks passed
  @retval EFI_LOAD_ERROR    One or more checks failed
**/
EFI_STATUS
EFIAPI
PpcRunBootSelfTest (
    VOID
    );

/**
  Stage the classic Mac OS 68K System data fork into guest RAM (the OS-runtime
  area at PPC_OS_RUNTIME_GUEST_BASE) and record its guest base in the boot-info
  block. The DR handoff later relocates the 68K boot stub from this file to
  low-RAM 0x0. No-op if already staged or if no HFS volume is mounted.
  @retval EFI_SUCCESS       OS runtime staged (or already staged)
  @retval EFI_NOT_FOUND     No "System" file on the mounted volume
  @retval EFI_STATUS        Other errors from the HFS read / guest write
**/
EFI_STATUS
EFIAPI
PpcStageOsRuntime (
    VOID
    );

/**
  Get the preserved CHRP info section of a decoded New World "Mac OS ROM"
  file.  The info section (appended after the LZSS parcels) carries PEF
  fragments such as the QuickDraw cursor library that are not part of the
  decompressed ROM image itself.
  @param[out] Buffer Info section bytes (NULL if none was preserved)
  @param[out] Size   Info section length in bytes
  @retval EFI_SUCCESS   Valid buffer returned (possibly zero length)
  @retval EFI_NOT_FOUND No info section was preserved
**/
EFI_STATUS
EFIAPI
PpcGetChrpInfoSection (
    OUT VOID**  Buffer,
    OUT UINTN*  Size
    );

EFI_STATUS
EFIAPI
PpcStageSystemFiles (
    VOID
    );

/**
  Prepare the system for boot: ensure the guest memory map is installed,
  reset the CPU to the ROM reset vector with a boot-ready MSR, and write
  the emulator boot info block into low memory.
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcPrepareSystemForBoot (
    VOID
    );

/**
  Scan the boot volume for a classic Mac OS System Folder and record the
  presence of System, Finder, Extensions, and Mac OS ROM.
  @param[out] Info  Folder scan report (may be NULL)
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcLocateSystemFolder (
    OUT PPC_SYSTEM_FOLDER_INFO* Info
    );

/**
  Stage the System file, Finder, and Mac OS ROM file from the System Folder
  into the guest system staging area.
  @retval EFI_SUCCESS       Files staged
  @retval EFI_NOT_FOUND     No System Folder / no stageable files
  @retval EFI_ALREADY_STARTED  Files already staged
**/
EFI_STATUS
EFIAPI
PpcLoadSystemFiles (
    VOID
    );

/**
  Enumerate the Extensions folder and register each file as a driver.
  @retval EFI_SUCCESS
  @retval EFI_NOT_FOUND     No Extensions folder
**/
EFI_STATUS
EFIAPI
PpcScanExtensionsDirectory (
    VOID
    );

/**
  Stage every registered driver into the guest driver staging area.
  @retval EFI_SUCCESS       At least one driver staged
  @retval EFI_NOT_FOUND     No drivers registered
**/
EFI_STATUS
EFIAPI
PpcLoadDrivers (
    VOID
    );

/**
  Get the current System Folder scan / staging report.
  @param[out] Info  Report structure to fill
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcGetSystemFolderInfo (
    OUT PPC_SYSTEM_FOLDER_INFO* Info
    );

/**
  Get a single staged system file entry.
  @param[in]  Index  Entry index
  @param[out] File   Entry structure to fill
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcGetSystemFile (
    IN  UINTN Index,
    OUT PPC_SYSTEM_FILE* File
    );

EFI_STATUS
EFIAPI
PpcGetSystemFileHostBuffer (
    IN  UINTN  Index,
    OUT VOID** HostBuffer,
    OUT UINTN* Size
    );

/**
  Get a single registered driver entry.
  @param[in]  Index  Driver index
  @param[out] Driver Driver structure to fill
  @retval EFI_STATUS
**/
EFI_STATUS
EFIAPI
PpcGetDriver (
    IN  UINTN Index,
    OUT PPC_SYSTEM_FILE* Driver
    );

/**
  Run the system files & drivers self-test: staged files read back through the
  interpreter memory path, low-memory boot info intact, registry consistent.
  @retval EFI_SUCCESS       All checks passed
  @retval EFI_LOAD_ERROR    One or more checks failed
**/
EFI_STATUS
EFIAPI
PpcRunSystemFilesSelfTest (
    VOID
    );

#endif // __PPC_BOOTLOADER_H__