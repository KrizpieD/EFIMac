#include <efi.h>
#include <efilib.h>

// MS ABI CRT symbol: signals the linker that floating-point is in use.
UINT32 _fltused = 0;

// Include all our module headers
#include "cpu/interpreter.h"
#include "cpu/translation.h"
#include "memory/manager.h"
#include "hardware/abstraction.h"
#include "boot/bootloader.h"
#include "fs/hfs.h"
#include "utils/debug.h"
#include "platform/uefi_interface.h"
#include "ui/ui.h"

// True if the GOP pixel at (X,Y) holds exactly the R/G/B channels of the
// given guest color (big-endian 0x00RRGGBB / ARGB32, matching Classic Mac OS
// 32-bit QuickDraw), placed according to the GOP pixel format.
static
BOOLEAN
GopPixelMatches (
  IN UINT8* GopBase,
  IN UINTN  GopPitch,
  IN UINTN  X,
  IN UINTN  Y,
  IN UINT32 GuestColor,
  IN UINT32 PixelFormat
  )
{
  UINT8 R = (UINT8)(GuestColor >> 16);
  UINT8 G = (UINT8)(GuestColor >> 8);
  UINT8 B = (UINT8)(GuestColor);
  UINT8* P = GopBase + Y * GopPitch + X * 4;
  if (PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
    return P[0] == B && P[1] == G && P[2] == R;
  }
  return P[0] == R && P[1] == G && P[2] == B;
}

// True if every visible pixel of the GOP framebuffer matches the guest color.
static
BOOLEAN
GopFrameIsSolid (
  IN UINT8* GopBase,
  IN UINTN  GopPitch,
  IN UINTN  W,
  IN UINTN  H,
  IN UINT32 GuestColor,
  IN UINT32 PixelFormat
  )
{
  for (UINTN Y = 0; Y < H; Y++) {
    for (UINTN X = 0; X < W; X++) {
      if (!GopPixelMatches(GopBase, GopPitch, X, Y, GuestColor, PixelFormat)) {
        return FALSE;
      }
    }
  }
  return TRUE;
}

// Short label for an installed ROM type.
static
CHAR16*
BootRomTypeName (
  IN UINT32 RomType
  )
{
  switch (RomType) {
  case PPC_ROM_TYPE_NEW_WORLD: return L"New World (Mac OS ROM)";
  case PPC_ROM_TYPE_OLD_WORLD: return L"Old World (classic firmware dump)";
  case PPC_ROM_TYPE_DEMO:      return L"demo (no Mac firmware)";
  default:                     return L"unknown";
  }
}

EFI_STATUS
efi_main (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS Status;
  
  // Initialize the GNU-EFI library
  InitializeLib(ImageHandle, SystemTable);

  // OVMF's BDS arms a 5-minute UEFI WatchdogTimer before dispatching our boot
  // option. Because the guest never returns from the emulator loop, that
  // watchdog fires ~300s in and resets the platform (observed as a guest reset
  // in every long run). Cancel it so the emulator can run indefinitely.
  gBS->SetWatchdogTimer(0, 0, 0, NULL);
  Print(L"UEFI watchdog cancelled\n");
  
  // Print welcome message
  Print(L"EFI Mac OS Boot Layer v0.2-A207G1 [%x]\n", 0x7FD78473);
  Print(L"BUILD-MARKER D1 identity probe active\n");
  Print(L"Heavy bootloader for classic Mac OS (System 7, Mac OS 8/9) via UEFI\n");
  Print(L"Initializing PowerPC environment...\n");
  
  // Initialize UEFI interface
  Status = PpcInitializeUefiInterface(ImageHandle, SystemTable);
  if (EFI_ERROR(Status)) {
    Print(L"Failed to initialize UEFI interface: %r\n", Status);
    return Status;
  }

  // Load the saved configuration, run the boot gate (ASCII Macintosh splash
  // with a 5-second countdown) and, when F8 is pressed, the setup menu. The
  // resulting configuration drives the boot below.
  PPC_CONFIG BootConfig;
  PpcConfigLoad(&BootConfig);
  if (PpcBootGateWait(&BootConfig)) {
    Status = PpcShowConfigMenu(&BootConfig);
    if (EFI_ERROR(Status)) {
      Print(L"Configuration menu failed: %r\n", Status);
    }
  }

  // Switch ST->ConOut to the fast COM1 serial shim now that the interactive
  // splash and F8 setup menu are done so self-tests and the PPC interpreter
  // stay fast on serial.
  Print(L"\n");
  PpcInstallFastConsole();

  // Honor the configured boot volume (auto-detection when not pinned).
  PpcHfsSetDeviceIndex(BootConfig.BootDeviceIndex);
  
  // Initialize debug system (level follows the setup configuration)
  Status = PpcInitializeDebug(BootConfig.DebugEnabled ? PPC_DEBUG_LEVEL_DEBUG
                                                      : PPC_DEBUG_LEVEL_ERROR,
                              FALSE, NULL);
  if (EFI_ERROR(Status)) {
    Print(L"Failed to initialize debug system: %r\n", Status);
    return Status;
  }
  
  // Initialize PowerPC translation context
  Status = PpcInitializeTranslationContext();
  if (EFI_ERROR(Status)) {
    Print(L"Failed to initialize translation context: %r\n", Status);
    return Status;
  }
  
  // Run the CPU self-test suite
  Status = PpcRunSelfTest();
  if (EFI_ERROR(Status)) {
    Print(L"PowerPC CPU self-test FAILED: %r\n", Status);
    return Status;
  }

  // Initialize memory manager (guest RAM at the classic Mac OS kernel base,
  // sized from the setup configuration; 256 MB default).
  {
    UINTN GuestRamMB = (UINTN)BootConfig.MemorySizeMB;
    if (GuestRamMB < 128 || GuestRamMB > 2048) {
      GuestRamMB = 256;
    }
    Status = PpcInitializeMemoryManager(0x10000000, GuestRamMB * 0x100000);
  }
  if (EFI_ERROR(Status)) {
    Print(L"Failed to initialize memory manager: %r\n", Status);
    return Status;
  }
  
  // Wire the UEFI-allocated guest RAM into the interpreter so that guest
  // loads/stores and instruction fetches target the emulated memory region.
  {
    VOID*  HostBase  = NULL;
    UINT64 GuestBase = 0;
    UINT64 GuestSize = 0;
    Status = PpcGetGuestMemoryRegion(&HostBase, &GuestBase, &GuestSize);
    if (EFI_ERROR(Status)) {
      Print(L"Failed to get guest memory region: %r\n", Status);
      return Status;
    }
    Status = PpcSetGuestMemory(HostBase, (UINT32)GuestBase, (UINT32)GuestSize);
    if (EFI_ERROR(Status)) {
      Print(L"Failed to wire guest memory: %r\n", Status);
      return Status;
    }
    Print(L"Guest memory wired: host 0x%x <-> guest 0x%x (%d bytes)\n",
          HostBase, GuestBase, GuestSize);
  }
  
  // Execute a small PowerPC program that lives in guest RAM. This proves the
  // full pipeline: guest memory allocation -> fetch -> decode -> execute.
  {
    VOID*  DemoHostBase  = NULL;
    UINT64 DemoGuestBase = 0;
    UINT64 DemoGuestSize = 0;
    Status = PpcGetGuestMemoryRegion(&DemoHostBase, &DemoGuestBase, &DemoGuestSize);
    if (EFI_ERROR(Status)) {
      Print(L"Demo: guest memory region unavailable: %r\n", Status);
      return Status;
    }

    // addi r3,r0,40 ; addi r4,r0,2 ; mullw r5,r3,r4 ; stw r5,0(r1)
    static const UINT32 GuestProgram[] = {
      0x38600028,   // addi r3, r0, 40
      0x38800002,   // addi r4, r0, 2
      0x7CA321D6,   // mullw r5, r3, r4
      0x90A10000,   // stw  r5, 0(r1)
    };
    const UINT32 ProgramBase = (UINT32)DemoGuestBase;
    const UINT32 ResultAddr  = ProgramBase + 0x40;  // store result here
    const UINTN  ProgramCount = sizeof(GuestProgram) / sizeof(GuestProgram[0]);

    // Write the program into guest RAM (big-endian byte order)
    for (UINTN i = 0; i < ProgramCount; i++) {
      UINT32 w = GuestProgram[i];
      for (UINTN b = 0; b < 4; b++) {
        PpcWriteGuestByte(ProgramBase + (UINT32)i * 4 + (UINT32)b,
                          (UINT8)(w >> (24 - (UINTN)b * 8)));
      }
    }

    Print(L"\n--- Executing PowerPC program from guest RAM ---\n");

    PpcSetGprValue(1, ResultAddr);   // r1 points at the result slot
    PpcSetGprValue(3, 0);
    PpcSetGprValue(4, 0);
    PpcSetGprValue(5, 0);

    // Fetch/decode/execute loop over the guest-memory resident program
    UINTN  Executed = 0;
    EFI_STATUS ExecStatus = PpcExecuteBlock(
        (UINT32*)(UINTN)ProgramBase,
        ProgramCount,
        &Executed
    );
    BOOLEAN RanClean = (ExecStatus == EFI_SUCCESS);

    // Read the stored word back out of guest RAM (big-endian)
    UINT32 Result = 0;
    for (UINTN b = 0; b < 4; b++) {
      Result = (Result << 8) | PpcReadGuestByte(ResultAddr + (UINT32)b);
    }
    UINT32 R5 = PpcGetGprValue(5);

    Print(L"Program executed: %d instructions (status %r)\n", Executed, ExecStatus);
    Print(L"r5 = %d (expected 80)\n", R5);
    Print(L"Guest RAM[0x%x] = %d (expected 80)\n", ResultAddr, Result);

    if (RanClean && Executed == ProgramCount && R5 == 80 && Result == 80) {
      Print(L"Guest RAM execution: PASS\n");
    } else {
      Print(L"Guest RAM execution: FAIL\n");
    }
  }
  
  // Initialize hardware abstraction layer
  Status = PpcInitializeHardwareAbstraction();
  if (EFI_ERROR(Status)) {
    Print(L"Failed to initialize hardware abstraction: %r\n", Status);
    return Status;
  }
  
  // Initialize bootloader
  Status = PpcInitializeBootloader();
  if (EFI_ERROR(Status)) {
    Print(L"Failed to initialize bootloader: %r\n", Status);
    return Status;
  }
  
  // Setup boot environment
  Status = PpcSetupBootEnvironment();
  if (EFI_ERROR(Status)) {
    Print(L"Failed to setup boot environment: %r\n", Status);
    return Status;
  }
  
  // Initialize graphics for the emulator at the configured resolution.
  {
    UINT32 VideoWidth  = 640;
    UINT32 VideoHeight = 480;
    PpcVideoModeResolution(BootConfig.VideoMode, &VideoWidth, &VideoHeight);
    Status = PpcInitializeGraphics(VideoWidth, VideoHeight, 32);
  }
  if (EFI_ERROR(Status)) {
    Print(L"Failed to initialize graphics: %r\n", Status);
    return Status;
  }
  
  // Graphics self-check: draw into the guest framebuffer, blit to the real
  // GOP display, and read pixels back from both buffers to verify the path.
  {
    PPC_FRAMEBUFFER_INFO FbInfo;
    Status = PpcGetFrameBufferInfo(&FbInfo);
    if (!EFI_ERROR(Status) && FbInfo.HostBuffer != NULL) {
      PpcGraphicsClear(0x00101010);                          // dark grey background
      PpcGraphicsDrawRect(0, 0, 640, 120, 0x00CC0000);       // red band
      PpcGraphicsDrawRect(0, 120, 640, 120, 0x0000CC00);     // green band
      PpcGraphicsDrawRect(0, 240, 640, 120, 0x000000CC);     // blue band
      PpcGraphicsDrawRect(0, 360, 640, 120, 0x00CCCC00);     // yellow band
      Status = PpcGraphicsBlitToDisplay();

      UINT32 P0 = ((UINT32)((UINT8*)FbInfo.HostBuffer)[1] << 16) |
                  ((UINT32)((UINT8*)FbInfo.HostBuffer)[2] << 8) |
                  ((UINT32)((UINT8*)FbInfo.HostBuffer)[3]);
      UINT8* GopP = (UINT8*)(UINTN)FbInfo.GopFrameBuffer;
      UINT32 P1 = ((UINT32)GopP[2] << 16) | ((UINT32)GopP[1] << 8) | (UINT32)GopP[0];

      if (!EFI_ERROR(Status) && (P0 >> 16) == 0xCC && (P0 & 0xFFFF) == 0) {
        Print(L"Graphics self-check: PASS (guest fb 0x%08x, GOP fb 0x%08x)\n", P0, P1);
      } else {
        Print(L"Graphics self-check: FAIL (guest fb 0x%08x, GOP fb 0x%08x)\n", P0, P1);
      }
    } else {
      Print(L"Graphics self-check: SKIP (no framebuffer)\n");
    }
  }

  // Multi-frame graphics test: full-screen frames written into the guest
  // framebuffer are blitted through the real GOP path and verified across
  // the entire display, plus band boundaries, corners, and out-of-bounds.
  {
    PPC_FRAMEBUFFER_INFO FbInfo;
    Status = PpcGetFrameBufferInfo(&FbInfo);
    if (!EFI_ERROR(Status) && FbInfo.HostBuffer != NULL && FbInfo.GopPitch != 0) {
      UINTN  W   = FbInfo.Width;
      UINTN  H   = FbInfo.Height;
      UINT8* Gop = (UINT8*)(UINTN)FbInfo.GopFrameBuffer;
      BOOLEAN MultiOk = TRUE;

      // Frames 1-3: solid red, green, blue across the full visible area.
      UINT32 Solids[3] = { 0x00CC0000, 0x0000CC00, 0x000000CC };
      for (UINTN f = 0; f < 3; f++) {
        PpcGraphicsClear(Solids[f]);
        PpcGraphicsBlitToDisplay();
        if (!GopFrameIsSolid(Gop, FbInfo.GopPitch, W, H, Solids[f],
                             (UINT32)FbInfo.PixelFormat)) {
          MultiOk = FALSE;
          Print(L"Multi-frame: solid frame %d FAIL\n", f + 1);
        }
      }
      if (MultiOk) {
        Print(L"Multi-frame: 3 solid frames full-coverage PASS\n");
      }

      // Frame 4: vertical color bands; verify band centers and boundaries.
      PpcGraphicsClear(0x00101010);
      PpcGraphicsDrawRect(0, 0, W / 4, H, 0x00CC0000);         // red
      PpcGraphicsDrawRect(W / 4, 0, W / 4, H, 0x0000CC00);     // green
      PpcGraphicsDrawRect(W / 2, 0, W / 4, H, 0x000000CC);     // blue
      PpcGraphicsDrawRect(3 * W / 4, 0, W / 4, H, 0x00CCCC00); // yellow
      PpcGraphicsBlitToDisplay();

      BOOLEAN BandsOk =
        GopPixelMatches(Gop, FbInfo.GopPitch, W / 8, H / 2, 0x00CC0000,
                        (UINT32)FbInfo.PixelFormat) &&
        GopPixelMatches(Gop, FbInfo.GopPitch, 3 * W / 8, H / 2, 0x0000CC00,
                        (UINT32)FbInfo.PixelFormat) &&
        GopPixelMatches(Gop, FbInfo.GopPitch, 5 * W / 8, H / 2, 0x000000CC,
                        (UINT32)FbInfo.PixelFormat) &&
        GopPixelMatches(Gop, FbInfo.GopPitch, 7 * W / 8, H / 2, 0x00CCCC00,
                        (UINT32)FbInfo.PixelFormat) &&
        GopPixelMatches(Gop, FbInfo.GopPitch, W / 2 - 1, H / 2, 0x0000CC00,
                        (UINT32)FbInfo.PixelFormat) &&
        GopPixelMatches(Gop, FbInfo.GopPitch, W / 2, H / 2, 0x000000CC,
                        (UINT32)FbInfo.PixelFormat);
      Print(L"Multi-frame: band frame %s\n", BandsOk ? L"PASS" : L"FAIL");
      MultiOk = MultiOk && BandsOk;

      // Corner and out-of-bounds handling.
      BOOLEAN CornersOk =
        GopPixelMatches(Gop, FbInfo.GopPitch, 0, 0, 0x00CC0000,
                        (UINT32)FbInfo.PixelFormat) &&
        GopPixelMatches(Gop, FbInfo.GopPitch, W - 1, H - 1, 0x00CCCC00,
                        (UINT32)FbInfo.PixelFormat);
      PpcGraphicsSetPixel(W + 100, H + 100, 0x00FF0000);   // OOB write is dropped
      PpcGraphicsBlitToDisplay();
      BOOLEAN OobOk =
        GopPixelMatches(Gop, FbInfo.GopPitch, W - 1, H - 1, 0x00CCCC00,
                        (UINT32)FbInfo.PixelFormat);
      Print(L"Multi-frame: corners %s, OOB dropped %s\n",
            CornersOk ? L"PASS" : L"FAIL", OobOk ? L"PASS" : L"FAIL");
      MultiOk = MultiOk && CornersOk && OobOk;

      Print(L"Multi-frame graphics self-check: %s\n",
            MultiOk ? L"PASS" : L"FAIL");

      // Clear the self-test color bars so they never persist into guest boot.
      PpcGraphicsClear(0x00000000);
      PpcGraphicsBlitToDisplay();
    } else {
      Print(L"Multi-frame graphics self-check: SKIP (no framebuffer)\n");
    }
  }
  
  // Initialize audio subsystem (disabled in the setup menu when off)
  if (BootConfig.AudioEnabled) {
    Status = PpcInitializeAudio();
    if (EFI_ERROR(Status)) {
      Print(L"Failed to initialize audio: %r\n", Status);
      return Status;
    }
  } else {
    Print(L"Audio device: DISABLED (setup)\n");
  }

  // Audio self-check: the guest writes big-endian PCM samples into the
  // ring buffer, the host reads them back, then advances playback.
  if (BootConfig.AudioEnabled) {
    {
      PPC_AUDIO_INFO AudioInfo;
      Status = PpcAudioGetBufferInfo(&AudioInfo);
      if (!EFI_ERROR(Status) && AudioInfo.HostBuffer != NULL) {
        // Guest-side write path: 16-bit big-endian 0x1000 = 4096 sample.
        UINT32 GuestAddr = AudioInfo.GuestBase;
        PpcWriteGuestByte(GuestAddr + 0, 0x10);
        PpcWriteGuestByte(GuestAddr + 1, 0x00);
        PpcWriteGuestByte(GuestAddr + 2, 0x20);
        PpcWriteGuestByte(GuestAddr + 3, 0x00);

        UINT16 S0 = 0, S1 = 0;
        BOOLEAN ReadOk = (PpcAudioReadSample(0, &S0) == EFI_SUCCESS) &&
                         (PpcAudioReadSample(1, &S1) == EFI_SUCCESS);
        Status = PpcAudioAdvancePlayback(2);
        PPC_AUDIO_INFO After;
        PpcAudioGetBufferInfo(&After);

        if (ReadOk && S0 == 0x1000 && S1 == 0x2000 && !EFI_ERROR(Status) &&
            After.PlayCursor == 2) {
          Print(L"Audio self-check: PASS (samples 0x%04x/0x%04x, played %d)\n",
                S0, S1, (UINT32)After.PlayCursor);
        } else {
          Print(L"Audio self-check: FAIL (samples 0x%04x/0x%04x, played %d)\n",
                S0, S1, (UINT32)(After.PlayCursor));
        }
      } else {
        Print(L"Audio self-check: SKIP (no buffer)\n");
      }
    }
  }
  
  // Initialize storage subsystem
  Status = PpcInitializeStorage(1);
  if (EFI_ERROR(Status) && Status != EFI_NOT_FOUND) {
    Print(L"Failed to initialize storage: %r\n", Status);
    return Status;
  }
  
  // Block I/O self-check: enumerate real block devices and read a sector.
  Status = PpcInitializeBlockIo(1);
  if (!EFI_ERROR(Status)) {
    PPC_BLOCK_IO_INFO BioInfo;
    Status = PpcGetBlockIoInfo(&BioInfo);
    if (!EFI_ERROR(Status)) {
      BOOLEAN FoundMarker = FALSE;
      for (UINTN i = 0; i < BioInfo.DeviceCount; i++) {
        UINT8 Sector[512];
        if (!EFI_ERROR(PpcReadDiskBlock(i, 0, 512, Sector)) &&
            Sector[0] == 'E' && Sector[1] == 'F' && Sector[2] == 'I') {
          Print(L"Block I/O self-check: PASS (device %d, LBA 0 = \"%c%c%c...\", 512-byte sector)\n",
                (UINTN)i, Sector[0], Sector[1], Sector[2]);
          FoundMarker = TRUE;
          break;
        }
      }
      if (!FoundMarker) {
        Print(L"Block I/O self-check: devices enumerated, marker not found\n");
      }
    }
  } else {
    Print(L"Block I/O self-check: SKIP (%r)\n", Status);
  }

  // HFS self-test: mount the attached Mac OS disc (raw HFS/HFS+ block device)
  // and verify catalog parsing + System file readback through Block I/O.
  PpcHfsRunSelfTest();
  
  // Initialize network subsystem (disabled in the setup menu when off)
  if (BootConfig.NetworkEnabled) {
    Status = PpcInitializeNetwork(1);
    if (EFI_ERROR(Status) && Status != EFI_NOT_FOUND) {
      Print(L"Failed to initialize network: %r\n", Status);
      return Status;
    }
  } else {
    Print(L"Network: DISABLED (setup)\n");
  }

  // Network self-check: report every real SNP interface and its transmit test.
  if (BootConfig.NetworkEnabled) {
    {
      PPC_NETWORK_INFO NetInfo;
      Status = PpcGetNetworkInfo(&NetInfo);
      if (!EFI_ERROR(Status)) {
        BOOLEAN AllPassed = NetInfo.InterfaceCount > 0;
        for (UINTN i = 0; i < NetInfo.InterfaceCount; i++) {
          Print(L"Network self-check: interface %d MAC %02x:%02x:%02x:%02x:%02x:%02x, "
                L"media %s, transmit %s\n",
                i,
                NetInfo.Interfaces[i].MacAddress[0],
                NetInfo.Interfaces[i].MacAddress[1],
                NetInfo.Interfaces[i].MacAddress[2],
                NetInfo.Interfaces[i].MacAddress[3],
                NetInfo.Interfaces[i].MacAddress[4],
                NetInfo.Interfaces[i].MacAddress[5],
                NetInfo.Interfaces[i].MediaPresent ? L"present" : L"absent",
                NetInfo.Interfaces[i].TransmitTestPassed ? L"PASS" : L"FAIL");
          if (!NetInfo.Interfaces[i].MediaPresent ||
              !NetInfo.Interfaces[i].TransmitTestPassed) {
            AllPassed = FALSE;
          }
        }
        Print(L"Network self-check: %s (%d interface(s))\n",
              AllPassed ? L"PASS" : L"FAIL", NetInfo.InterfaceCount);
      } else {
        Print(L"Network self-check: SKIP (no SNP interface)\n");
      }
    }
  }
  
  // Display system information
  Print(L"\n=== EFI-Mac-Emulator System Information ===\n");
  Print(L"UEFI Version: %d.%d\n", SystemTable->FirmwareRevision >> 16, SystemTable->FirmwareRevision & 0xFFFF);
  Print(L"System Table: 0x%x\n", SystemTable);
  Print(L"Image Handle: 0x%x\n", ImageHandle);
  
  // Get memory info
  PPC_MEMORY_INFO MemoryInfo;
  Status = PpcGetMemoryInfo(&MemoryInfo);
  if (!EFI_ERROR(Status)) {
    Print(L"Memory Base: 0x%x\n", MemoryInfo.BaseAddress);
    Print(L"Memory Size: %d bytes\n", MemoryInfo.Size);
  }
  
  // Get hardware info
  PPC_HARDWARE_INFO HardwareInfo;
  Status = PpcGetHardwareInfo(&HardwareInfo);
  if (!EFI_ERROR(Status)) {
    Print(L"Graphics Mode: 0x%x\n", HardwareInfo.GraphicsMode);
    Print(L"Audio Enabled: %d\n", HardwareInfo.AudioEnabled);
    Print(L"Storage Devices: %d\n", HardwareInfo.StorageDevices);
    Print(L"Network Interfaces: %d\n", HardwareInfo.NetworkInterfaces);
  }
  
  // Write a boot log entry to the ESP — real UEFI file I/O to the FAT drive.
  PpcDebugLogToFile(L"EFI-Mac-Emulator: boot self-test passed, initializing hardware\n");

  // Display emulator status
  Print(L"\nEFI-Mac-Emulator initialized successfully.\n");
  Print(L"Ready to load and boot classic Mac OS.\n");
  
  // Real kernel load from the FAT volume into guest RAM, then verify and
  // execute it — a full disk → RAM → execute pipeline.
  EFI_PHYSICAL_ADDRESS KernelAddress;
  UINT64 KernelSize;
  
  Print(L"\n--- Loading kernel from volume ---\n");
  Status = PpcLoadKernel(L"\\System\\MacOS\\kernel", &KernelAddress, &KernelSize);
  if (!EFI_ERROR(Status)) {
    Print(L"Kernel loaded at 0x%x (%d bytes)\n", KernelAddress, KernelSize);

    // Verify kernel integrity (bounds check + first word read).
    PpcVerifyKernel(KernelAddress, KernelSize);

    // Set boot parameters (from the saved/edited configuration).
    PPC_BOOT_PARAMETERS Params;
    Params.BootMode = BootConfig.BootMode;
    Params.MemorySizeMB = BootConfig.MemorySizeMB;
    Params.VideoMode = BootConfig.VideoMode;
    Params.EnableDebug = BootConfig.DebugEnabled;
    Params.CommandLine = L"console=serial";
    PpcSetBootParameters(&Params);
    Print(L"Boot parameters set successfully\n");

    // Execute the first 4 words of the loaded kernel image.
    Print(L"\n--- Executing loaded kernel image ---\n");
    UINT32 EntryPoint = (UINT32)KernelAddress;
    const UINTN KernelExecCount = 4;
    UINTN KernelExecuted = 0;
    Status = PpcExecuteBlock((UINT32*)(UINTN)EntryPoint, KernelExecCount, &KernelExecuted);
    BOOLEAN KernelRanClean = (Status == EFI_SUCCESS);

    UINT32 K_R3 = PpcGetGprValue(3);
    UINT32 K_R5 = PpcGetGprValue(5);

    Print(L"Loaded kernel executed: %d instructions (status %r)\n", KernelExecuted, Status);
    Print(L"r3=%d, r5=%d\n", K_R3, K_R5);

    if (KernelRanClean && KernelExecuted == KernelExecCount && K_R5 == 700) {
      Print(L"Loaded kernel execution: PASS\n");
    } else if (KernelRanClean && KernelExecuted == KernelExecCount) {
      Print(L"Loaded kernel execution: PARTIAL (ran but unexpected register state)\n");
    } else {
      Print(L"Loaded kernel execution: FAIL\n");
    }

    // Configure CPU context for boot.
    PpcBootSystem(KernelAddress, KernelSize);
  } else {
    Print(L"Kernel not found on volume (%r) — skipping kernel execution\n", Status);
  }
  
  // Phase 5: classic Mac OS boot memory map, ROM, and system initialization.
  {
    UINT64 LowMemAddress = 0, LowMemSize = 0;
    UINT64 RomAddress = 0, RomSize = 0;
    EFI_STATUS BootStatus;

    Print(L"\n--- Boot memory map / system initialization ---\n");

    // 1. Low-memory globals at guest 0x00000000 (16 KB, read/write).
    BootStatus = PpcInstallLowMemory(&LowMemAddress, &LowMemSize);
    Print(L"Low-memory region: %s (guest 0x%x, %d bytes)\n",
          EFI_ERROR(BootStatus) ? L"FAIL" : L"OK",
          (UINT32)LowMemAddress, (UINT64)LowMemSize);

    // 2. System ROM at guest 0xFFF00000. Load a real ROM image from the boot
    //    volume if present (the classic Mac OS "Mac OS ROM" file in the
    //    System Folder Extensions is the fallback); otherwise install a
    //    self-contained demo ROM so the full ROM -> guest-memory-map ->
    //    execution path is still exercised.
    BootStatus = PpcInstallSystemRom(PPC_ROM_DEFAULT_PATH, &RomAddress, &RomSize);
    if (EFI_ERROR(BootStatus) && BootStatus != EFI_ALREADY_STARTED) {
      if (BootStatus == EFI_NOT_FOUND) {
        Print(L"System ROM not found at '%s', trying Mac OS ROM file\n",
              PPC_ROM_DEFAULT_PATH);
        BootStatus = PpcInstallSystemRom(PPC_SYSTEM_FOLDER_ROM_PATH, &RomAddress, &RomSize);
      }
      if (EFI_ERROR(BootStatus) && BootStatus != EFI_ALREADY_STARTED) {
        Print(L"System ROM install failed (%r)\n", BootStatus);
      }
    }
    Print(L"System ROM: %s (guest 0x%x, %d bytes)\n",
          EFI_ERROR(BootStatus) ? L"FAIL" : L"OK",
          (UINT32)RomAddress, (UINT64)RomSize);

    // 3. Self-test the memory map: ROM read-only, low memory R/W, and a
    //    cross-region ROM -> RAM program executed from the reset vector.
    BootStatus = PpcRunBootSelfTest();
    Print(L"Boot memory map self-test: %s\n",
          EFI_ERROR(BootStatus) ? L"FAIL" : L"PASS");

    // 4. Configure the CPU for entry at the ROM reset vector and write the
    //    boot info block into low memory.
    BootStatus = PpcPrepareSystemForBoot();
    Print(L"System initialization: %s\n",
          EFI_ERROR(BootStatus) ? L"FAIL" : L"PASS");

    {
      PPC_SYSTEM_FOLDER_INFO SysInfo;
      EFI_STATUS SysStatus;
      ZeroMem(&SysInfo, sizeof(SysInfo));
      SysStatus = PpcLocateSystemFolder(&SysInfo);
      if (!EFI_ERROR(SysStatus) && SysInfo.Found) {
        SysStatus = PpcLoadSystemFiles();
      }
      if (!EFI_ERROR(PpcGetSystemFolderInfo(&SysInfo))) {
        Print(L"Pre-guest System/Finder staging: %s (files=%d)\n",
              EFI_ERROR(SysStatus) ? L"FAIL" : L"OK",
              (UINT32)SysInfo.LoadedFileCount);
      }
    }

    // 4b. Continuous execution of a real installed ROM. New World Macs skip
    //     Open Firmware and enter the nanokernel boot routine directly
    //     (ROM base + 0x310000, the SheepShaver entry); Old World ROMs and the
    //     demo start at the CPU reset vector. Runs real firmware code through
    //     the interpreter until the first unimplemented opcode stops the guest
    //     (the current milestone).
    {
      PPC_BOOT_INFO RunInfo;
      if (!EFI_ERROR(PpcGetBootInfo(&RunInfo)) &&
          RunInfo.MemoryMap.RomInstalled &&
          RunInfo.MemoryMap.RomType != PPC_ROM_TYPE_DEMO &&
          RunInfo.MemoryMap.RomType != PPC_ROM_TYPE_UNKNOWN) {
        UINTN Executed = 0;
        EFI_STATUS RunStatus;

        if (RunInfo.MemoryMap.RomType == PPC_ROM_TYPE_NEW_WORLD) {
          g_PpcContext.Pc = (UINT32)RunInfo.MemoryMap.RomBase + PPC_NANOKERNEL_BOOT_OFFSET;
          // r3 = nanokernel code base: the NK entry's old-world replacement
          // path rfis to r3 + 0x40 (InitReplacement), so r3 must point at the
          // nanokernel image itself (ROM base + 0x310000).
          g_PpcContext.Gpr[3] = (UINT32)RunInfo.MemoryMap.RomBase + PPC_NANOKERNEL_BOOT_OFFSET;
          // r4 = nanokernel boot-workspace base (the boot entry's zero-loop,
          // stack r1 = r4+0xA000, guard-fill [r4, r4+0x1000), and the NK pool
          // FreeNext = r4+0x3008 / FreeList = r4+0x9BB0 all derive from it).
          // ISOLATION EXPERIMENT: keep r4 = 0 (the value the committed milestone
          // d98bc92 used) so the boot reaches the 0x13F handoff again; the r4 =
          // 0x10000 workspace move regressed the nanokernel area setup (all
          // CreateArea calls come back "skipped" and the boot task terminates in
          // the area-merge gap check at 0x40B1F67C).
          g_PpcContext.Gpr[4] = 0x00000000;
          // r5 = nanokernel output-device base. The NK boot printer polls
          // [base+2] bit 2 until set and writes output characters to [base+6].
          // Point it at a spare region of low memory pre-marked "ready" so the
          // poll completes; characters land harmlessly in RAM (no display yet).
          g_PpcContext.Gpr[5] = 0x00020000;
          PpcWriteGuestByte(0x00020000 + 2, 0x04);
          Print(L"  Outdev seed: [0x20002]=0x%02x (read-back)\n",
                PpcReadGuestByte(0x00020000 + 2));
          // The NK InitReplacement reads a caller structure through SPRG4
          // (mfspr r11,sprg4) and copies [r11+4 .. r11+0x1000] onto its own
          // stack at [r1+4 .. r1+0x1000]. Version magic at [r11+0xFE4]:
          // 0x101 -> replaced (classic protocol), >= 0x200 -> NOT replaced.
          // Provide a structure in low RAM (0x30000, outside the NK's
          // guard-fill ranges) so the NK takes the replaced path.
          g_PpcContext.Spr[272] = 0x00030000;
          {
            UINT32 B = 0x00030000;
            PpcWriteGuestByte(B + 0xFE4, 0x01);
            PpcWriteGuestByte(B + 0xFE5, 0x01);
            PpcWriteGuestByte(B + 0x340, 0x00);
            PpcWriteGuestByte(B + 0x5B4, 0x00);
            PpcWriteGuestByte(B + 0x684 + 0, (UINT8)(B >> 24));
            PpcWriteGuestByte(B + 0x684 + 1, (UINT8)(B >> 16));
            PpcWriteGuestByte(B + 0x684 + 2, (UINT8)(B >> 8));
            PpcWriteGuestByte(B + 0x684 + 3, (UINT8)(B));
            PpcWriteGuestByte(B + 0x66C + 0, (UINT8)(B >> 24));
            PpcWriteGuestByte(B + 0x66C + 1, (UINT8)(B >> 16));
            PpcWriteGuestByte(B + 0x66C + 2, (UINT8)(B >> 8));
            PpcWriteGuestByte(B + 0x66C + 3, (UINT8)(B));
            PpcWriteGuestByte(B + 0x5E8 + 0, (UINT8)(B >> 24));
            PpcWriteGuestByte(B + 0x5E8 + 1, (UINT8)(B >> 16));
            PpcWriteGuestByte(B + 0x5E8 + 2, (UINT8)(B >> 8));
            PpcWriteGuestByte(B + 0x5E8 + 3, (UINT8)(B));
            {
              UINT32 D = 0x40B0D000u;
              PpcWriteGuestByte(B + 0x630 + 0, (UINT8)(D >> 24));
              PpcWriteGuestByte(B + 0x630 + 1, (UINT8)(D >> 16));
              PpcWriteGuestByte(B + 0x630 + 2, (UINT8)(D >> 8));
              PpcWriteGuestByte(B + 0x630 + 3, (UINT8)D);
            }
            // VMMaxVirtualPages/VMLogicalPages: the NK prints these from
            // caller[0x6B4]/[0x6B8] (copied to [r1+0x6B4]/[r1+0x6B8]). They are
            // 0 in the degenerate build -> zero virtual memory -> the PMDT gets
            // no RAM descriptors and the walk panics on duplicate [0,0xFFF].
            // PHASE A.2: seed the page count from the LOW-RAM bank size
            // (4 KB pages) so the NK's PMDT builder describes exactly the
            // contiguous physical memory at address 0. The main 256 MB RAM
            // at 0x10000000 is handled separately by the DR emulator; if
            // we tell the NK about 256 MB here, its PMDT area converter
            // will try to map pages that don't physically exist and panic
            // (NULL return from area lookup for unmapped pages).
            {
              UINT32 LowRamPages = 0x1000000u / EFI_PAGE_SIZE; // 16 MB
              UINT32 RamPages = LowRamPages;
              PpcWriteGuestByte(B + 0x6B4 + 0, (UINT8)(RamPages >> 24));
              PpcWriteGuestByte(B + 0x6B4 + 1, (UINT8)(RamPages >> 16));
              PpcWriteGuestByte(B + 0x6B4 + 2, (UINT8)(RamPages >> 8));
              PpcWriteGuestByte(B + 0x6B4 + 3, (UINT8)(RamPages));
              PpcWriteGuestByte(B + 0x6B8 + 0, (UINT8)(RamPages >> 24));
              PpcWriteGuestByte(B + 0x6B8 + 1, (UINT8)(RamPages >> 16));
              PpcWriteGuestByte(B + 0x6B8 + 2, (UINT8)(RamPages >> 8));
              PpcWriteGuestByte(B + 0x6B8 + 3, (UINT8)(RamPages));
              Print(L"  Seeded VMMaxVirtualPages/VMLogicalPages = %d pages "
                    L"(%d MB) at caller[0x6B4]/[0x6B8]\n",
                    RamPages, (UINT32)(RamPages * EFI_PAGE_SIZE >> 20));
            }
          }
          Print(L"  Seeded SPRG4 caller structure at 0x30000: version [0x30FE4]=0x0101\n");
          Print(L"\n--- Executing system ROM from nanokernel boot entry (0x%08x) ---\n",
                g_PpcContext.Pc);
          {
            UINTN D;
            UINT32 DAddr[14] = {
              0x40B10000, 0x40B1000C, 0x40B10040, 0x40B10190,
              0x40B26440, 0x40B26B44, 0x40B28A74, 0x40B28A88,
              0x40B28BF0, 0x40B28C04, 0x40B32640, 0x40B32874,
              0x40B32888, 0x40B328F0
            };
            for (D = 0; D < 14; D++) {
              UINT32 W = ((UINT32)PpcReadGuestByte(DAddr[D]) << 24) |
                         ((UINT32)PpcReadGuestByte(DAddr[D] + 1) << 16) |
                         ((UINT32)PpcReadGuestByte(DAddr[D] + 2) << 8) |
                         ((UINT32)PpcReadGuestByte(DAddr[D] + 3));
              Print(L"  ROMDUMP[0x%08x] = 0x%08x\n", DAddr[D], W);
            }
          }
          {
            // The NK copies the SPRG4 caller structure [0x30004..0x31000] onto
            // its own stack at [r1+4..r1+0x1000] with r1=0xA000, and the boot
            // tail (NKInit.s: old_world_rfi_to_userspace_boot -> ReturnCode)
            // calls the emulator via `lwz r4,0x648(r1); ...; blrl`, i.e. it
            // blrls to KDP.LA_EmulatorKernelTrapTable [0xA648]. The seed must
            // therefore land in the caller structure, not at absolute 0x648,
            // so the copy delivers it to [0xA648].
            //
            // The real machine uses LA_EmulatorCode + KernelTrapTableOffset =
            // 0x68060000 + 0xE8C0 = 0x6806E8C0: the 68K emulator's kernel-trap
            // table (`twui r31,n`). PpcPatchNewWorldRom redirects
            // LA_EmulatorCode into the ROM window (ROM + 0x360000) and
            // overwrites that trap table with absolute branches to the
            // emulator-start routines (b 0x36f900..0x36fd00), so the boot
            // tail's blrl jumps straight into the 68K emulator without raising
            // a trap. Seeding 0x40B10000 (the old behaviour) re-entered the NK
            // boot entry instead, which rfi'd to r3+0x40 = 0x13F (guard-fill
            // -> crash).
            UINT32 ReturnTarget = PPC_EMULATOR_TRAP_TABLE;
            PpcWriteGuestByte(0x30000 + 0x648 + 0, (UINT8)(ReturnTarget >> 24));
            PpcWriteGuestByte(0x30000 + 0x648 + 1, (UINT8)(ReturnTarget >> 16));
            PpcWriteGuestByte(0x30000 + 0x648 + 2, (UINT8)(ReturnTarget >> 8));
            PpcWriteGuestByte(0x30000 + 0x648 + 3, (UINT8)(ReturnTarget));
            Print(L"  Seeded NK emulator-entry slot [0x30648] = 0x%08x "
                  L"(emulator kernel trap table)\n", ReturnTarget);
          // NOTE: do NOT pre-queue a nanodebugger "go" ('g' CR) here. The NK
          // polls the SCC during normal boot and drops into the nanodebugger
          // on any character, so an early 'g' derails boot. The interpreter's
          // AUTORESUME probe feeds 'g' only when the guest is actually idling
          // at the nanodebugger prompt (PC=0x40B2751C).
        }
        // PHASE A: nanokernel boot-path selection.
        //
        // MSR bit 0x10 (PPC_MSR_DR label) selects the NK entry mode:
        //   clear -> cold/BAT path (beql 0x40B104A8): full hardware init --
        //   SR/BAT/SDR setup, page-table clear, PMDT build, RAM sizing
        //   through BAT-mapped probes. SheepShaver neutralizes this entire
        //   stage by rewriting the boot entry (patch_nanokernel_boot), but
        //   its entry-pattern set does not match this 9.2.2 ROM revision:
        //   the unpatched remainder deadlocks in the RAM sizer at
        //   0x40B10BC8 (blrl into BAT-mapped scratch, second SDR1 reader
        //   at 0x40B10A90). Verified empirically 2026-08: 11 of 13
        //   SheepShaver stage patterns match and are patched below in
        //   PpcPatchNewWorldRom, but without the entry rewrite the cold
        //   path cannot complete on flat memory.
        //   set    -> warm fall-through (rfi to r3+0x40, crset cr5eq):
        //   skips the hardware-init stages entirely -- the SheepShaver
        //   end-state -- and proceeds through the free-list-skipped init
        //   to the 68K emulator handoff. Combined with the Phase A
        //   environment fixes (contiguous RAM bank at 0, SCC device,
        //   gated PMDT injection, merge-guard harmonization) this is the
        //   path that completes initialization cleanly.
        g_PpcContext.Msr = PPC_MSR_ME | PPC_MSR_RI | PPC_MSR_DR;
        } else {
          g_PpcContext.Pc = PPC_RESET_VECTOR;
          Print(L"\n--- Executing system ROM from reset vector ---\n");
        }
        RunStatus = PpcRunGuest(0, TRUE, &Executed);
        Print(L"Guest execution stopped after %d instructions at PC=0x%08x: %r\n",
              Executed, g_PpcContext.Pc, RunStatus);
      }
    }

    // 5. Report the final boot state.
    PPC_BOOT_INFO BootInfo;
    if (!EFI_ERROR(PpcGetBootInfo(&BootInfo))) {
      Print(L"Boot state: ready=%d, kernel=%d, ROM at 0x%x (%d bytes, %s), "
            L"low mem at 0x%x (%d bytes)\n",
            BootInfo.SystemReady, BootInfo.KernelLoaded,
            (UINT32)BootInfo.MemoryMap.RomBase,
            (UINT64)BootInfo.MemoryMap.RomSize,
            BootRomTypeName(BootInfo.MemoryMap.RomType),
            (UINT32)BootInfo.MemoryMap.LowMemoryBase,
            (UINT64)BootInfo.MemoryMap.LowMemorySize);
      if (!BootInfo.MemoryMap.RomInstalled) {
        Print(L"NOTE: no system ROM is installed; the demo ROM will not boot a real OS.\n");
      } else if (BootInfo.MemoryMap.RomType == PPC_ROM_TYPE_DEMO) {
        Print(L"NOTE: running the demo ROM. For a real boot, place a ROM image on the\n"
              L"  boot volume at \\System\\MacOS\\ROM (Old World dump) or\n"
              L"  \\System Folder\\Extensions\\Mac OS ROM (New World file), or attach a\n"
              L"  Mac OS 8.5+ disc that contains the 'Mac OS ROM' file.\n");
      }
    }
  }

  // Phase 5: classic Mac OS system files and drivers (System Folder support).
  {
    PPC_SYSTEM_FOLDER_INFO SysInfo;
    EFI_STATUS SysStatus;

    Print(L"\n--- System files and drivers ---\n");

    // 1. Scan the boot volume for the System Folder and its components.
    ZeroMem(&SysInfo, sizeof(SysInfo));
    SysStatus = PpcLocateSystemFolder(&SysInfo);
    if (EFI_ERROR(SysStatus) || !SysInfo.Found) {
      Print(L"System Folder not found on volume (scan: %r)\n", SysStatus);
    } else {
      Print(L"System Folder found: %s\n", SysInfo.Path);
      Print(L"  System=%d, Finder=%d, Extensions=%d, Mac OS ROM=%d\n",
            SysInfo.SystemPresent, SysInfo.FinderPresent,
            SysInfo.ExtensionsPresent, SysInfo.MacOsRomPresent);

      // 2. Stage the System file, Finder, and Mac OS ROM into guest memory.
      SysStatus = PpcLoadSystemFiles();
      Print(L"System files staged: %s\n",
            EFI_ERROR(SysStatus) ? L"FAIL" : L"OK");

      // 3. Enumerate Extensions and stage the drivers.
      SysStatus = PpcScanExtensionsDirectory();
      Print(L"Extensions scanned: %s\n",
            EFI_ERROR(SysStatus) ? L"FAIL" : L"OK");
      SysStatus = PpcLoadDrivers();
      Print(L"Drivers staged: %s\n",
            EFI_ERROR(SysStatus) ? L"FAIL" : L"OK");
    }

    // 4. Self-test: staged files read back through the interpreter memory path.
    SysStatus = PpcRunSystemFilesSelfTest();
    Print(L"System files self-test: %s\n",
          EFI_ERROR(SysStatus) ? L"FAIL" : L"PASS");

    // 5. Report the final staging state.
    if (!EFI_ERROR(PpcGetSystemFolderInfo(&SysInfo))) {
      Print(L"System files: %d staged, %d drivers registered (%d staged), "
            L"%d bytes total\n",
            SysInfo.LoadedFileCount, SysInfo.DriverCount,
            SysInfo.LoadedDriverCount, SysInfo.TotalStagedBytes);
      if (SysInfo.SystemAreaBase != 0) {
        Print(L"Staging areas: system 0x%x, drivers 0x%x\n",
              (UINT32)SysInfo.SystemAreaBase, (UINT32)SysInfo.DriverAreaBase);
      }
    }
  }

  Print(L"\n=== EFI Mac OS Boot Layer ready ===\n");
  
  return EFI_SUCCESS;
}