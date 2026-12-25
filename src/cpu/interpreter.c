#include "interpreter.h"
#include "translation.h"
#include "emul_op.h"
#include "m68k.h"
#include "boot/bootloader.h"
#include "boot/pef_loader.h"
#include "fs/resfork.h"
#include "hardware/abstraction.h"
#include <efi.h>
#include <efilib.h>
// ---------------------------------------------------------------------------
// Fragment 0 (System/QuickDraw) placement.
// The System fork's fragment-0 native code is packed with ~953 absolute
// (RA=0) references into 0x18..0x1DE0 -- the 68K low-memory globals, which
// are identity-mapped (68K addr == native addr; see M68kReadByte).  Staging
// the code at low 0x320 aliased every one of those globals to the staged
// code bytes, so the fork read/wrote its own instructions instead of the
// globals (and the same 0x58C/0xFB8 slots ROM InterfaceLib reads as UPPs
// fed garbage to CallUniversalProc).  Place the fragment well clear of the
// 68K world instead so the globals stay intact and the code's absolute
// refs reach the real ones.
//
// The boot RAM bank (guest 0x0..0x1000000) is crowded: 68K globals at
// 0x18..0x1DE0, the raw fork mirror at 0x96000..0x2A2B0A, System-fork
// fragment code instantiated by NatCfmLoadSystem at their file offsets
// 0x320..0x5DBDA0, the CFM data bump starting at 0x700000 (grows upward
// to ~0x8A7828 as ROM fragment data expands into it), the NK trampoline
// region at 0x7F0000..0x800000, and the NAT_MEM stub zone at
// 0xA00000..0xF00000.  The only free gap large enough for the 0x47A88-byte
// code section is 0x5DBDA0..0x700000 (~1.1 MB) between the last fragment
// code and the data bump start.  Place code at 0x600000 and data at
// 0x648000 (after the code, 0x800-aligned).
// ---------------------------------------------------------------------------
#define NAT_F0_CODE_BASE    0x00600000u
#define NAT_F0_DATA_BASE    0x00648000u
/* The fork's FUNCTION ENTRY, an offset within the (uncompressed) code
   section.  The handoff resumes here so the fork's own prologue runs its
   bookkeeping (bl 0x4672c; bl 0x8fdc) instead of a synthesized frame. */
#define NAT_F0_ENTRY_OFF    0x0001B4A0u
#define NAT_F0_CODE_LEN     0x00047A88u
#define NAT_F0_CODE_END     (NAT_F0_CODE_BASE + NAT_F0_CODE_LEN)
#define NAT_F0_AT(off)      (NAT_F0_CODE_BASE + (off))
// Global PowerPC CPU context (backing store for the interpreter and the
// public register accessor API)
PPC_CPU_CONTEXT g_PpcContext = {0};
// KCKCJUMP latch: set by PpcExecuteInstruction when a DR dispatch branch
// (bctr-form) lands in the kckc-filled data region below the emulator base;
// PpcRunGuest dumps the tail ring + ECB context once it observes the latch.
static UINTN  gKckcJumpPending = 0;
static UINT32 gKckcPc  = 0;
static UINT32 gKckcCtr = 0;
static UINT32 gKckcR29 = 0;
static UINT32 gKckcR24 = 0;
static UINT32 gKckcR27 = 0;
static UINT32 gKckcR28 = 0;
static UINT32 gKckcR30 = 0;
static UINT32 gKckcR31 = 0;
static UINT32 gKckcCr  = 0;
static UINT32 gKckcLr  = 0;
// ---------------------------------------------------------------------------
// PPC-native pivot switch (see ARCHITECTURE.md "Architectural Reference").
//
// The 68K DR emulator is PPC code owned by the OS; DingusPPC and SheepShaver
// run it on the host CPU via the ROM's own PPC opcode-translation table and
// only intercept the escape/trap vectors. EFIMac instead intercepts the DR
// emulator's common dispatch entry (PC 0x40B67C60) and executes every 68K
// instruction through a hand-rolled C interpreter (m68k.c), which has been
// carried by heuristics for weeks.
//
// Setting USE_PPC_NATIVE_DR=1 lets the ROM's own PPC opcode table drive the
// 68K emulator (the de-hijack), and only seeds/keeps the trap/device escapes.
// Default is 0 = current C-68K behaviour (the SheepShaver track: the common
// dispatch at 0x40B67C60 is intercepted and every 68K instruction runs
// through the hand-rolled C interpreter in m68k.c).
#define USE_PPC_NATIVE_DR 1
// ---------------------------------------------------------------------------
// Instruction field extraction (bit 0 = most significant bit of the word)
// ---------------------------------------------------------------------------
#define OP(w)      ((w) >> 26)
#define RT(w)      (((w) >> 21) & 0x1F)
#define RS(w)      (((w) >> 21) & 0x1F)
#define RD(w)      (((w) >> 21) & 0x1F)
#define RA(w)      (((w) >> 16) & 0x1F)
#define RB(w)      (((w) >> 11) & 0x1F)
#define BO(w)      (((w) >> 21) & 0x1F)
#define BI(w)      (((w) >> 16) & 0x1F)
#define BF(w)      (((w) >> 23) & 0x7)
#define SH(w)      (((w) >> 11) & 0x1F)
#define MB(w)      (((w) >> 6) & 0x1F)
#define ME(w)      (((w) >> 1) & 0x1F)
#define SIMM(w)    ((UINT32)(INT32)(INT16)((w) & 0xFFFF))
#define UIMM(w)    ((w) & 0xFFFF)
#define XO(w)      (((w) >> 1) & 0x3FE)      // 10-bit XO with OE bit masked out
#define XO10(w)    (((w) >> 1) & 0x3FF)      // full 10-bit XO
#define Rc(w)      ((w) & 1)
#define LK(w)      ((w) & 1)
#define AA(w)      (((w) >> 1) & 1)
#define SPR(w)     ((((w) >> 16) & 0x1F) | ((((w) >> 11) & 0x1F) << 5))
// BD is a 14-bit signed field at word bits 16-29; the byte displacement is
// sign_extend(BD) << 2.
#define BD(w)      ((UINT32)(INT32)(INT16)((((w) >> 2) & 0x3FFF) << 2))
// LI is a 24-bit signed field at word bits 6-29; the byte displacement is
// sign_extend(LI) << 2.
#define LI(w)      ((UINT32)(INT32)(((((w) >> 2) & 0x800000) ? \
                     (((w) >> 2) | 0xFF000000) : (((w) >> 2) & 0xFFFFFF)) << 2))
// Floating-point fields (opcodes 48-63). FRT/FRA/FRB occupy the same word
// positions as their fixed-point counterparts; FRC is the third source of the
// A-form fused multiply-add instructions.
#define FRT(w)     (((w) >> 21) & 0x1F)
#define FRA(w)     (((w) >> 16) & 0x1F)
#define FRB(w)     (((w) >> 11) & 0x1F)
#define FRC(w)     (((w) >> 6) & 0x1F)
// AltiVec vector fields (opcode 4). VD/VA/VB occupy the same positions as
// RT/RA/RB. The 11-bit vector sub-opcode spans bits 0-10: a 5-bit XO in the
// FRC position (bits 6-10), the V bit at 5, and a 5-bit extension in bits 0-4.
// For the VA-form ops (vperm/vsel/vmaddfp/vsldoi/...) the FRC field holds the
// third source register or shift instead of part of the opcode.
#define VD(w)      RT(w)
#define VA(w)      RA(w)
#define VB(w)      RB(w)
#define VC(w)      FRC(w)
#define VX5(w)     FRC(w)      // 5-bit vector sub-opcode (bits 6-10)
#define VV(w)      ((w >> 5) & 1)
#define VTAIL(w)   (w & 0x1F)
#define VS(w)      RT(w)       // vector target/source (mfvscr/mtvscr)
#define UIM(w)     VA(w)       // unsigned immediate (convert / splat ops)
// Vector register byte access (guest big-endian). Index 0 is the most
// significant byte of the 16-byte vector.
#define VBYTE(r, i)      (g_PpcContext.Vr[r][i])
#define VWD(r, i)        (((UINT32)VBYTE(r, (i) * 4) << 24) | \
                          ((UINT32)VBYTE(r, (i) * 4 + 1) << 16) | \
                          ((UINT32)VBYTE(r, (i) * 4 + 2) << 8) | \
                          (UINT32)VBYTE(r, (i) * 4 + 3))
#define VWD_SET(r, i, v) do { \
    VBYTE(r, (i) * 4)     = (UINT8)((v) >> 24); \
    VBYTE(r, (i) * 4 + 1) = (UINT8)((v) >> 16); \
    VBYTE(r, (i) * 4 + 2) = (UINT8)((v) >> 8);  \
    VBYTE(r, (i) * 4 + 3) = (UINT8)(v);         \
} while (0)
#define VHW(r, i)        (((UINT32)VBYTE(r, (i) * 2) << 8) | VBYTE(r, (i) * 2 + 1))
#define VHW_SET(r, i, v) do { \
    VBYTE(r, (i) * 2) = (UINT8)((v) >> 8); \
    VBYTE(r, (i) * 2 + 1) = (UINT8)(v);    \
} while (0)
// Effective address helpers (RA==0 means GPR(0) is NOT used)
#define EaD(w, ra) (((ra) == 0) ? SIMM(w) : (g_PpcContext.Gpr[ra] + SIMM(w)))
#define EaX(w, ra, rb) ((((ra) == 0) ? 0U : g_PpcContext.Gpr[ra]) + g_PpcContext.Gpr[rb])
// X-form primary XO values for opcode 31
#define XO_CMP         0
#define XO_TW          4
#define XO_SUBFC       8
#define XO_ADDC       10
#define XO_MULHWU     11
#define XO_MFCR       19
#define XO_LWARX      20
#define XO_LWZX       23
#define XO_LWZUX      55
#define XO_SLW        24
#define XO_CNTLZW     26
#define XO_AND        28
#define XO_CMPL       32
#define XO_SUBF       40
#define XO_DCBST      54
#define XO_ANDC       60
#define XO_MULHW      75
#define XO_TLBIEL     78
#define XO_MFMSR      83
#define XO_DCBF       86
#define XO_LBZX       87
#define XO_NEG       104
#define XO_LBZUX     119
#define XO_NOR       124
#define XO_SUBFE     136
#define XO_ADDE      138
#define XO_MTCRF     144
#define XO_MTMSR     146
#define XO_STWCX_    150
#define XO_STWX      151
#define XO_STWUX     183
#define XO_SUBFZE    200
#define XO_ADDZE     202
#define XO_STBX      215
#define XO_SUBFME    232
#define XO_ADDME     234
#define XO_MULLW     235
#define XO_MTSRIN    242
#define XO_DCBTST    246
#define XO_STBUX     247
#define XO_ADD       266
#define XO_DCBT      278
#define XO_LHZX      279
#define XO_EQV       284
#define XO_TLBIE     306
#define XO_LHZUX     311
#define XO_XOR       316
#define XO_MFSPR     339
#define XO_LHAX      343
#define XO_TLBIA     370
#define XO_MFTB      371
#define XO_LHAUX     375
#define XO_STHX      407
#define XO_ORC       412
#define XO_STHUX     439
#define XO_OR        444
#define XO_DIVWU     459
#define XO_MTSPR     467
#define XO_DCBI      470
#define XO_NAND      476
#define XO_DIVW      491
#define XO_MCRXR     512
#define XO_LSWX      533
#define XO_LWBRX     534
#define XO_SRW       536
#define XO_MFSR      595
#define XO_LSWI      597
#define XO_SYNC      598
#define XO_TLBSYNC   566
#define XO_MTSR      210
#define XO_MFSRIN    659
#define XO_STSWX     661
#define XO_STWBRX    662
#define XO_STSWI     725
#define XO_LHBRX     790
#define XO_SRAW      792
#define XO_SRAWI     824
#define XO_EIEIO     854
#define XO_STHBRX    918
#define XO_EXTSH     922
#define XO_EXTSB     954
#define XO_ICBI      982
#define XO_DCBZ     1014
// PowerPC 601 / POWER integer XO values for opcode 31. These share the
// X-form encoding (RT/RA/RB fields, OE bit at word bit 21, Rc at bit 31) and
// are matched via XO10() which folds OE into bit 9 (0x200).
#define XO_MASKG      29
#define XO_MUL       107
#define XO_DOZ       264
#define XO_DIV       331
#define XO_ABS       360
#define XO_DIVS      363
#define XO_NABS      488
#define XO_RRIB      537
#define XO_MASKIR    541
#define XO_ECIWX     310
#define XO_ECOWX     438
// AltiVec vector load/store XO values for opcode 31 (X-form, EA = RA+RB)
#define XO_LVSL        6
#define XO_LVEBX       7
#define XO_LVSR       38
#define XO_LVEHX      39
#define XO_LVEWX      71
#define XO_LVX       103
#define XO_STVEBX    135
#define XO_STVEHX    167
#define XO_LVXL      359
#define XO_STVEWX    199
#define XO_STVX      231
#define XO_STVXL     487
// XL-form XO values for opcode 19
#define XO19_MCRF      0
#define XO19_BCLR     16
#define XO19_RFI      50
#define XO19_ISYNC   150
#define XO19_BCCTR   528
#define XO19_CRNOR    33
#define XO19_CRANDC  129
#define XO19_CRXOR   193
#define XO19_CRNAND  225
#define XO19_CRAND   257
#define XO19_CREQV   289
#define XO19_CRORC   417
#define XO19_CROR    449
// X-form XO values for floating-point opcodes 59 (single) and 63 (double)
#define XOFP_FCMPU      0
#define XOFP_FRSP      12
#define XOFP_FCTIW     14
#define XOFP_FCTIWZ    15
#define XOFP_FDIV      18
#define XOFP_FSUB      20
#define XOFP_FADD      21
#define XOFP_FSQRT     22
#define XOFP_FSEL      23
#define XOFP_FRES      24
#define XOFP_FCMPO     32
#define XOFP_FNEG      40
#define XOFP_FMR       72
#define XOFP_FNABS    136
#define XOFP_FABS     264
#define XOFP_MFFS     583
#define XOFP_MTFSFI   134
#define XOFP_MTFSB0   192
#define XOFP_MTFSB1   193
#define XOFP_MTFSF    711
// A-form XO values (word bits 1-5) for the FP ops that take a third source in
// the FRC field. FMUL encodes the multiplier in FRC; the fused multiply-add
// family (FMSUB/FMADD/FNMSUB/FNMADD) uses FRA x FRB plus FRC.
#define XOAF_FMUL      25
#define XOAF_FMSUB     28
#define XOAF_FMADD     29
#define XOAF_FNMSUB    30
#define XOAF_FNMADD    31
// SPR numbers
#define SPR_XER    1
#define SPR_LR     8
#define SPR_CTR    9
#define SPR_DEC   22
#define SPR_SRR0  26
#define SPR_SRR1  27
#define SPR_TBL  268
#define SPR_TBU  269
#define SPR_PVR  287
#define SPR_SDR1  25
// PowerPC 32-bit BAT register SPR numbers (upper + lower, 4 pairs each).
// IBAT upper: 528,530,532,534,536,538,540,542 ; lower: +1
// DBAT upper: 536,538,540,542,544,546,548,550 ; lower: +1
#define SPR_IBAT0U 528
#define SPR_DBAT0U 536
// Timebase/decrementer "ticks" advanced per guest instruction. The NK assumes
// a 50 MHz timebase (XLM BUS_CLOCK); the interpreter runs ~1M instr/s, so 50
// ticks per instruction approximates the real rate while keeping DEC and the
// timebase mutually consistent.
#define PPC_TIMEBASE_SCALE  4
// ---------------------------------------------------------------------------
// Memory access (default: identity-mapped, big-endian guest memory)
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Emulated guest memory (default memory backing for the interpreter)
//
// The primary guest RAM region is installed with PpcSetGuestMemory() and
// occupies slot 0. Additional regions (the classic Mac OS ROM window at
// 0xFFF00000, low-memory globals at 0x00000000) are added with
// PpcAddGuestMemoryRegion(). Addresses not covered by any region read as
// zero and ignore writes.
// ---------------------------------------------------------------------------
#define PPC_MAX_GUEST_REGIONS 20
typedef struct {
    VOID*   HostBase;   // Host virtual address backing the region
    UINT32  GuestBase;  // Guest-visible base address of the region
    UINT32  Size;       // Region size in bytes
    BOOLEAN ReadOnly;   // TRUE: guest stores are dropped
    BOOLEAN Active;     // TRUE: slot is in use
} PPC_GUEST_REGION;
// Guest memory map. Lookup is in insertion order; the first region that
// contains an address wins.
static PPC_GUEST_REGION g_GuestRegions[PPC_MAX_GUEST_REGIONS];
static UINTN g_OutDevChars = 0;
// ---------------------------------------------------------------------------
// PHASE A.5: KernelData hardware-field discovery profiler.
//
// The nanokernel owns the KernelData page (LA_KernelData = 0x68FFE000) and
// initializes most of it itself during boot; what the emulator must supply
// are the hardware-dependent fields the ROM expects the bootloader/Open
// Firmware layer to have filled. Blind writes here would corrupt live NK
// data, so this profiler records every load whose effective address lands
// inside the page while the NK boots. The bucket histogram dumped at the
// 68K handoff identifies exactly which offsets are consumed (and therefore
// which fields a future seed must provide), turning A.5 into a data-driven
// task instead of guesswork.
// ---------------------------------------------------------------------------
#define PPC_KERNELDATA_BASE   0x68FFE000u
#define PPC_KERNELDATA_WORDS  1024          // whole 4 KB page, word granular
static BOOLEAN g_KdProfileEnabled = FALSE;
static UINT32  g_KdProfileLoads   = 0;
static UINT32  g_KdBucket[PPC_KERNELDATA_WORDS];
// PC sample histogram: which code site generates the KernelData loads. Two
// windows: low memory (0x00000000..0x00400000, the 68K-emulator/ECB area)
// and the ROM/emulator-in-RAM window (0x40000000..0x40C00000), 4 KB pages.
#define PPC_KDPROF_LO_BASE   0x00000000u
#define PPC_KDPROF_HI_BASE   0x40000000u
#define PPC_KDPROF_PAGES     1024
static UINT32 g_KdPcBucketLo[PPC_KDPROF_PAGES];
static UINT32 g_KdPcBucketHi[PPC_KDPROF_PAGES];
static UINTN  g_KdPcSampled = 0;
// Record a load from the KernelData page (called on lwz/lhz/lbz).  PC is
// sampled every 2048th load so the emulator's poll loop location shows in
// the KDPROF dump instead of just the field offsets.
static VOID
PpcKdProfileLoad (
    IN UINT32 Ea,
    IN UINT32 Pc
    )
{
    if (!g_KdProfileEnabled) {
        return;
    }
    if (Ea >= PPC_KERNELDATA_BASE &&
        Ea < PPC_KERNELDATA_BASE + PPC_KERNELDATA_WORDS * 4 &&
        g_KdProfileLoads < 8000000u) {
        g_KdBucket[(Ea - PPC_KERNELDATA_BASE) >> 2]++;
        g_KdProfileLoads++;
        if (g_KdProfileLoads >= 4000000u) {
            g_KdProfileEnabled = FALSE;   // bounded sampling window
        }
        if ((g_KdProfileLoads & 0x7FF) == 0) {
            g_KdPcSampled++;
            if (Pc < PPC_KDPROF_LO_BASE + PPC_KDPROF_PAGES * 0x1000u) {
                g_KdPcBucketLo[(Pc - PPC_KDPROF_LO_BASE) >> 12]++;
            } else if (Pc >= PPC_KDPROF_HI_BASE &&
                       Pc < PPC_KDPROF_HI_BASE + PPC_KDPROF_PAGES * 0x1000u) {
                g_KdPcBucketHi[(Pc - PPC_KDPROF_HI_BASE) >> 12]++;
            }
        }
    }
}
// Dump the top KernelData read-offsets and stop profiling.
static VOID
PpcKdProfileDump (
    VOID
    )
{
    UINTN B, K;
    UINTN Best;
    if (g_KdProfileLoads == 0) {
        Print(L"  KDPROF: no KernelData loads captured\n");
        g_KdProfileEnabled = FALSE;
        return;
    }
    Print(L"  KDPROF: %d loads into 0x68FFE000.., top offsets:\n",
          g_KdProfileLoads);
    for (K = 0; K < 16; K++) {
        Best = PPC_KERNELDATA_WORDS;
        for (B = 0; B < PPC_KERNELDATA_WORDS; B++) {
            if (g_KdBucket[B] != 0 &&
                (Best == PPC_KERNELDATA_WORDS ||
                 g_KdBucket[B] > g_KdBucket[Best])) {
                Best = B;
            }
        }
        if (Best == PPC_KERNELDATA_WORDS) {
            break;
        }
        Print(L"    KD[+0x%03x] x%d\n", (UINT32)(Best * 4), g_KdBucket[Best]);
        g_KdBucket[Best] = 0;
    }
    {
        // PC sample histogram: the code site that generates the loads.
        UINTN  P;
        UINT32 Best;
        Print(L"  KDPROF load-PC pages (4K, sampled %d):\n", (UINT32)g_KdPcSampled);
        for (P = 0; P < 2; P++) {
            for (K = 0; K < 12; K++) {
                Best = PPC_KDPROF_PAGES;
                UINT32 *Win = (P == 0) ? g_KdPcBucketLo : g_KdPcBucketHi;
                for (B = 0; B < PPC_KDPROF_PAGES; B++) {
                    if (Win[B] != 0 &&
                        (Best == PPC_KDPROF_PAGES || Win[B] > Win[Best])) {
                        Best = B;
                    }
                }
                if (Best == PPC_KDPROF_PAGES) {
                    break;
                }
                Print(L"    PCPAGE 0x%08x x%d%s\n",
                      (UINT32)((P == 0 ? PPC_KDPROF_LO_BASE : PPC_KDPROF_HI_BASE) +
                               Best * 0x1000), Win[Best],
                      (P == 0 ? L" [low]" : L" [rom]"));
                Win[Best] = 0;
            }
        }
    }
    g_KdProfileEnabled = FALSE;
}
static BOOLEAN g_SccRxPending = FALSE;
static BOOLEAN g_ParserTraceArmed = FALSE;
static UINT8 g_SccRxFifo[64];
static UINTN g_SccRxFifoHead = 0;
static UINTN g_SccRxFifoTail = 0;
// Interrupt-raise bookkeeping. These MUST live at file scope: function-scope
// statics are not zero-initialized in this freestanding image, so a garbage
// TabBase silently skipped the DR/SCC dispatch-table install (leaving
// [IC+0x3C]/[IC+0x40] zero and the level-9 ISR rfi'ing to garbage).
static UINT32 g_IcdDspTblBase = 0;
static UINT32 g_IntRaiseLogs = 0;
static UINTN g_SccLastRaisedHead = 0;
// NK external-interrupt controller device window (MacIO-style, see
// PpcDefaultReadByte for the register comment). Address chosen clear of all
// guest RAM/ROM regions (low RAM, ROM @0x40B00000, RAMB @0xFFF00000).
#define PPC_INT_CTRL_BASE  0xF3000000u
#define PPC_INT_CTRL_END   0xF3000060u
static UINTN IntDevLogs = 0;
static UINTN SccDataReads = 0;
static UINTN SccStatusReads = 0;
static UINT32 PpcIntCtrlReadReg (UINT32 Off);   // defined below the MMIO tail
// Queue a byte on the NK's SCC receive side so a polled read eventually
// returns it (bit 0 of the [0x20002] status read reports Rx data ready).
VOID
PpcSccPutChar (
    IN UINT8 Char
    )
{
    UINTN Used = (g_SccRxFifoHead + sizeof(g_SccRxFifo) - g_SccRxFifoTail) %
                 sizeof(g_SccRxFifo);
    // A head==tail ring is either empty or completely full; the pending flag
    // disambiguates. Treat it as full once every slot holds a byte so the
    // capacity is a deterministic 64 in-order bytes. The old next==tail guard
    // only allowed 64 when the queue started empty and otherwise overwrote or
    // dropped the 64th byte for -1 off-by-one semantics.
    if (Used == 0 && g_SccRxPending) {
        Used = sizeof(g_SccRxFifo);
    }
    if (Used < sizeof(g_SccRxFifo)) {
        g_SccRxFifo[g_SccRxFifoHead] = Char;
        g_SccRxFifoHead = (g_SccRxFifoHead + 1) % sizeof(g_SccRxFifo);
    }
    g_SccRxPending = TRUE;
    Print(L"  [SCC] putchar 0x%02x (head=%d tail=%d pending=%d)\n",
          Char, g_SccRxFifoHead, g_SccRxFifoTail, g_SccRxPending);
}
static UINT8
PpcDefaultReadByte (
    IN UINT32 Address
    )
{
    UINTN I;
    // NK output/input device = Zilog 8530 SCC at 0x20000. [base+2] is the
    // control/status register (WR0 on read). Report Tx-buffer-empty (bit 2)
    // so the boot printer's poll completes, and Rx-data-ready (bit 0) only
    // when a byte has actually been queued on the input side. Never echo
    // previously-written control bytes back here (they are not status).
    if (Address == 0x00020002 || Address == 0x00020004 ||
        Address == 0x00020000) {
        UINT8 R = 0x04 | (g_SccRxPending ? 0x01 : 0x00);
        SccStatusReads++;
        {
            static UINT32 SccStatus2Trace = 0xFFFFFFFFu;
            if (SccStatus2Trace == 0xFFFFFFFFu) SccStatus2Trace = 0u;
            if (SccStatus2Trace < 16u && g_PpcContext.Lr == 0x40B268C8u) {
                SccStatus2Trace++;
                Print(L"  SCCSTATUS2[%u] addr=0x%08x r=0x%02x r28=0x%08x "
                      L"head=%d tail=%d pend=%d pc=0x%08x\n",
                      (UINTN)SccStatus2Trace - 1, (UINTN)Address, (UINTN)R,
                      (UINTN)g_PpcContext.Gpr[28],
                      (UINTN)g_SccRxFifoHead, (UINTN)g_SccRxFifoTail,
                      (UINTN)g_SccRxPending, (UINTN)g_PpcContext.Pc);
            }
        }
        return R;
    }
    // [base+6] is the SCC data register (channel control lives at [base+2]).
    // The DR uses two SCC base conventions: r28=0x20000 (status at 2(r28)=
    // 0x20002, data at 6(r28)=0x20006) and, in the resumed post-GO context,
    // r28=0x20002 (status at 2(r28)=0x20004, data at 6(r28)=0x20008). Serve
    // both data lanes so a read in either convention pops the same Rx FIFO.
    if (Address == 0x00020006 || Address == 0x00020008) {
        // A head==tail ring is either empty or completely full; g_SccRxPending
        // disambiguates (see PpcSccPutChar), so a full 64-byte queue must still
        // yield bytes. The old head!=tail-only guard dropped an entire full
        // ring and reset pending, which the 64-capacity put can now reach.
        if (g_SccRxFifoHead != g_SccRxFifoTail || g_SccRxPending) {
            UINT8 C = g_SccRxFifo[g_SccRxFifoTail];
            static UINT32 SccData2Trace = 0xFFFFFFFFu;
            if (SccData2Trace == 0xFFFFFFFFu) SccData2Trace = 0u;
            if (SccData2Trace < 16u && g_PpcContext.Lr == 0x40B268C8u) {
                SccData2Trace++;
                Print(L"  SCCDATA2[%u] addr=0x%08x byte=0x%02x head=%d tail=%d pend=%d pc=0x%08x\n",
                      (UINTN)SccData2Trace - 1, (UINTN)Address, (UINTN)C,
                      (UINTN)g_SccRxFifoHead, (UINTN)g_SccRxFifoTail,
                      (UINTN)g_SccRxPending, (UINTN)g_PpcContext.Pc);
                if (C == 0x67u) g_ParserTraceArmed = TRUE;
            }
            g_SccRxFifoTail = (g_SccRxFifoTail + 1) % sizeof(g_SccRxFifo);
            g_SccRxPending = (g_SccRxFifoHead != g_SccRxFifoTail);
            return C;
        }
        g_SccRxPending = FALSE;
        return 0;
    }
    for (I = 0; I < PPC_MAX_GUEST_REGIONS; I++) {
        if (g_GuestRegions[I].Active &&
            Address >= g_GuestRegions[I].GuestBase &&
            (UINT64)(Address - g_GuestRegions[I].GuestBase) < g_GuestRegions[I].Size) {
            UINT8 V = *(volatile UINT8*)((UINTN)g_GuestRegions[I].HostBase +
                                         (Address - g_GuestRegions[I].GuestBase));
            return V;
        }
    }
    if (Address >= 0x20000u && Address <= 0x20009u) {
        // SCCREADCAP: what does the DR actually READ around the SCC base?
        // GetChar returns -1 without ever touching our 0x20002/0x20006, so
        // capture every byte read in the SCC window with its PC (cap 200).
        return 0;
    }
    // -------------------------------------------------------------------
    // NK external-interrupt controller (MacIO-style, DingusPPC macio.h).
    //
    // The DR console's SCC receive path is interrupt-driven: the D0 (External
    // 0x500) handler reads the controller base from [KDP-0x338], dispatches on
    // the pending events word at [base+0x20] (MacIO IntEvents1), records the
    // level into [KDP-0x238], and lets the level-9 ISR at 0x40B148E0 drain the
    // SCC into the DRAM input ring. Nothing ever wrote [KDP-0x338] in our
    // boot ([KDP-0x338]==0 verified), so the DR can never be woken by input.
    // PpcIntCtrlInstall() points the slot at this device window. Register map
    // (MacIO EVENTS/MASK/CLEAR/LEVELS twin-bank, plus the level-9 SCC bank the
    // NK ISR reads at +0x38/+0x44/+0x4C):
    //   +0x10..0x1C  EVENTS2/MASK2/CLEAR2/LEVELS2      (unused: 0)
    //   +0x20        IntEvents1  - pending external events (bit1 = SCC Rx)
    //   +0x24        IntMask1    - enable mask (0xFF)
    //   +0x28        IntClear1   - write-1-to-clear (absorbed; events level)
    //   +0x2C        IntLevels1
    //   +0x38        level-9 SCC pending word, nonzero while Rx data queued
    //   +0x44        priority scan bound (0x3FFFFFFF: r16<<2 always exceeds
    //                the level counter r20, so the ISR's bgelr never bails)
    //   +0x4C        nesting bound = [KDP-0x1C]+1 (ISR's equality check
    //                against current nesting depth never matches at depth 0/1,
    //                so the SCC drain at 0x40B23F78 is always reached)
    if (Address >= PPC_INT_CTRL_BASE && Address < PPC_INT_CTRL_END) {
        UINT32 Off = Address - PPC_INT_CTRL_BASE;
        UINT32 V   = PpcIntCtrlReadReg(Off);
        UINT32 Pc  = g_PpcContext.Pc;
        // Only log during the NK External/ISR execution, not probe dumps.
        if (IntDevLogs < 120 && Pc >= 0x40B14880u && Pc <= 0x40B14A00u) {
            IntDevLogs++;
            Print(L"  INTDEV-R +0x%02x -> 0x%08x PC=0x%08x\n", Off, V, Pc);
        }
        return (UINT8)((V >> (8 * (3 - (Off & 3)))) & 0xFF);
    }
    return 0;  // Unmapped guest address reads as zero
}
static VOID
PpcDefaultWriteByte (
    IN UINT32 Address,
    IN UINT8  Value
    )
{
    UINTN I;
    // STK100W: find who builds the low-RAM table around 0xFFFE that the DR's
    // `lwz r16,0(r1)` reads as the bogus 68K A0=0x100000. Catches every write
    // width (this is the final byte-level sink below CpuWrite16/32).
    {
        static UINT32 Stk100N = 0;
        if (Address >= 0x0000FFC0u && Address < 0x00010040u && Stk100N < 48) {
            Stk100N++;
            Print(L"  STK100W[%u] [%08x]=%02x pc=%08x last=%08x r1=%08x\n",
                  Stk100N - 1, Address, Value, g_PpcContext.Pc,
                  g_PpcContext.Gpr[1] & 0xFFFFFFFFu);
        }
    }
    {
        static UINT32 LockWriteTrace = 0xFFFFFFFFu;
        if (LockWriteTrace == 0xFFFFFFFFu) LockWriteTrace = 0u;
        if (Address == 0x00009510u && LockWriteTrace < 32u) {
            LockWriteTrace++;
            Print(L"  LOCKW[%u] [%08x]=%02x pc=%08x lr=%08x\n",
                  (UINTN)LockWriteTrace - 1, (UINTN)Address, (UINTN)Value,
                  (UINTN)g_PpcContext.Pc, (UINTN)g_PpcContext.Lr);
        }
    }
    {
        static UINT32 BufWriteTrace = 0xFFFFFFFFu;
        if (BufWriteTrace == 0xFFFFFFFFu) BufWriteTrace = 0u;
        if (Address >= 0x000096A0u && Address <= 0x000096A7u &&
            (g_PpcContext.Pc == 0x40B27600u ||
             g_PpcContext.Pc == 0x40B2760Cu) && BufWriteTrace < 16u) {
            BufWriteTrace++;
            Print(L"  BUFW[%u] [%08x]=%02x pc=%08x lr=%08x r17=%08x r18=%08x\n",
                  (UINTN)BufWriteTrace - 1, (UINTN)Address, (UINTN)Value,
                  (UINTN)g_PpcContext.Pc, (UINTN)g_PpcContext.Lr,
                  (UINTN)g_PpcContext.Gpr[17],
                  (UINTN)g_PpcContext.Gpr[18]);
        }
    }
    for (I = 0; I < PPC_MAX_GUEST_REGIONS; I++) {
        if (g_GuestRegions[I].Active &&
            Address >= g_GuestRegions[I].GuestBase &&
            (UINT64)(Address - g_GuestRegions[I].GuestBase) < g_GuestRegions[I].Size) {
            if ((Address == 0x00020006 || Address == 0x00020008) && g_OutDevChars < 4096) {
                g_OutDevChars++;
                if (Value == 0x0D) {
                    Print(L"\r\n");
                } else if (Value == 0x0A) {
                    // swallow (already translated \r\n)
                } else if (Value >= 0x20 && Value <= 0x7E) {
                    Print(L"%c", (UINTN)Value);
                }
            }
            // SCC data register [base+6] and control register [base+2] for
            // both base conventions (r28=0x20000: 0x20002/0x20006, r28=0x20002:
            // 0x20004/0x20008): writes must not land in guest RAM (the 8530
            // never reads them back as status/data).
            if (Address == 0x00020006 || Address == 0x00020008 ||
                Address == 0x00020002 || Address == 0x00020004) {
                return;
            }
            if (!g_GuestRegions[I].ReadOnly) {
                *(volatile UINT8*)((UINTN)g_GuestRegions[I].HostBase +
                                   (Address - g_GuestRegions[I].GuestBase)) = Value;
            }
            return;  // First matching region decides the target
        }
    }
    // Interrupt controller window: absorb writes (events are level-derived
    // from the SCC FIFO, so CLEAR/ack writes need no storage).
    if (Address >= PPC_INT_CTRL_BASE && Address < PPC_INT_CTRL_END) {
        return;
    }
}
// ---------------------------------------------------------------------------
// PowerPC 32-bit effective->physical address translation (DingusPPC-faithful).
//
// Mirrors core/ppc/ppcmmu.cpp: ppc_block_address_translation() for BATs and
// page_address_translation() for the SDR1 page-table walk. Translation is
// gated on the MSR bits (MSR[IR] for instructions, MSR[DR] for data); when
// the relevant bit is clear the access is real-mode (effective == physical),
// preserving the pre-existing identity flat map for the early boot.
// ---------------------------------------------------------------------------
// Reads a 32-bit big-endian word from guest PHYSICAL memory (for the raw
// page-table/hash-table walk, which must not itself be translated).
static UINT32
PpcReadPhys32 (
    IN UINT32 Physical
    )
{
    return ((UINT32)PpcDefaultReadByte(Physical) << 24) |
           ((UINT32)PpcDefaultReadByte(Physical + 1) << 16) |
           ((UINT32)PpcDefaultReadByte(Physical + 2) << 8) |
           ((UINT32)PpcDefaultReadByte(Physical + 3));
}
static UINT32
PpcCalcPtegAddr (
    IN UINT32 Hash
    )
{
    UINT32 Sdr1Val = g_PpcContext.Sdr1;
    return (Sdr1Val & 0xFFFF0000) |
           (((Sdr1Val & 0x1FF) << 16) & ((Hash & 0x7FC00) << 6)) |
           ((Hash & 0x3FF) << 6);
}
static BOOLEAN
PpcSearchPteg (
    IN  UINT32   PtegAddr,
    OUT UINT32*  PteWord2,
    IN  UINT32   Vsid,
    IN  UINT32   PageIndex,
    IN  UINT32   PtegNum
    )
{
    UINT32 I;
    UINT32 PteCheck = 0x80000000 | (Vsid << 7) | (PtegNum << 6) | (PageIndex >> 10);
    for (I = 0; I < 8; I++) {
        if (PpcReadPhys32(PtegAddr + I * 8) == PteCheck) {
            *PteWord2 = PpcReadPhys32(PtegAddr + I * 8 + 4);
            return TRUE;
        }
    }
    return FALSE;
}
// Translate a logical (effective) address to a physical one. Returns TRUE on
// a successful BAT or page-table hit, FALSE on a miss.
BOOLEAN
PpcTranslateEffective (
    IN  UINT32  La,
    IN  BOOLEAN IsInstr,
    OUT UINT32* Pa
    )
{
    UINT32  ArrayBase, MsrPr, AccessBits, SrVal, PageIndex, PtegHash1, Vsid;
    UINT32  PteWord2 = 0;
    UINTN   I;
    if (Pa == NULL) {
        return FALSE;
    }
    // Address translation is gated on the MSR: instruction translation on
    // MSR[IR], data translation on MSR[DR]. With the bit clear the address is
    // sent through untranslated (effective == physical), exactly like real PPC.
    if (IsInstr ? !(g_PpcContext.Msr & PPC_MSR_IR)
                : !(g_PpcContext.Msr & PPC_MSR_DR)) {
        return FALSE;
    }
    // --- BAT translation ---
    ArrayBase  = IsInstr ? 0 : 8;
    MsrPr      = (g_PpcContext.Msr & PPC_MSR_PR) ? 1 : 0;
    AccessBits = (MsrPr == 0) ? 0x2 : 0x1;   // supervisor vs user
    for (I = 0; I < 8; I++) {
        PPC_BAT_ENTRY* E = &g_PpcContext.Bat[ArrayBase + I];
        if ((E->Access & AccessBits) != 0 &&
            ((La & E->HiMask) == E->Bepi)) {
            *Pa = E->PhysHi | (La & ~E->HiMask);
            return TRUE;
        }
    }
    // --- Page-table translation (SDR1) ---
    // With SDR1 == 0 there is no valid HTAB base: PpcCalcPtegAddr degenerates
    // to (Hash & 0x3FF) << 6, i.e. inside low RAM, so the boot layer's
    // trap-name string table there would be walked as fake PTE rows. Any
    // accidental PteCheck match then translates reads/writes to spurious
    // physical addresses and re-scatters the string-table content (observed as
    // the OSINJECT stub/seed reverting after the FORK-MIRROR copy). Until the
    // guest installs a real SDR1 via mtspr, no page-table translation exists:
    // fail the walk so the access stays flat.
    if (g_PpcContext.Sdr1 == 0) {
        return FALSE;
    }
    SrVal      = g_PpcContext.Sr[(La >> 28) & 0xF];
    PageIndex  = (La >> 12) & 0xFFFF;
    PtegHash1  = (SrVal & 0x7FFFF) ^ PageIndex;
    Vsid       = SrVal & 0x0FFFFFF;
    if (!PpcSearchPteg(PpcCalcPtegAddr(PtegHash1), &PteWord2, Vsid, PageIndex, 0)) {
        if (!PpcSearchPteg(PpcCalcPtegAddr(~PtegHash1), &PteWord2, Vsid, PageIndex, 1)) {
            return FALSE;   // translation miss -> DSI/ISI
        }
    }
    *Pa = ((PteWord2 & 0xFFFFF000) | (La & 0x00000FFF));
    return TRUE;
}
// Data-access wrappers: translate effective->physical when MSR[DR] is set
// (and a BAT/page-table hit is found), otherwise access the flat map. These
// are installed as g_ReadByte/g_WriteByte below, so every loader/storer the
// interpreter executes goes through real-mode-vs-translated data translation.
static UINT8
PpcMmuReadByte (
    IN UINT32 Ea
    )
{
    UINT32 Pa;
    if ((g_PpcContext.Msr & PPC_MSR_DR) != 0 &&
        PpcTranslateEffective(Ea, FALSE, &Pa)) {
        return PpcDefaultReadByte(Pa);
    }
    return PpcDefaultReadByte(Ea);
}
// Tentative definition; the real initialised definition appears further down.
// (C allows a tentative definition followed by an initialised one.)
static PPC_CPU_READ_MEMORY g_ReadByte;
static UINT32 g_PrimePutsReset = 0;
static UINT32 g_C4ScreenInstalled = 0;
static UINT32 g_C4FramebufferWrites = 0;
static UINT32 g_C15MbarWLog = 0;
static UINT32 g_C15Fb68Log = 0;
static UINT32 g_C15Fb68Count = 0;
static UINT32 g_C15OddSpLog = 0;
static UINT32 g_C15OddA6Log = 0;
static UINT32 g_C15LowPcLog = 0;
static UINT32 g_C15Ed5cLog = 0;
static UINT32 g_C4BlitPrinted = 0;
static UINT32 g_C4StoreRuns = 0;
static UINT32 g_C5AllowC4Stub = 0;
static UINT32 g_C5SteerArmed = 0;
#define C13_FINDER_LO         0x24000000u
#define C13_FINDER_HI         0x25000000u
#define C13_FINDER_STACK      0x24FFE000u
#define C13_FINDER_INIT_R3    0x24FFD000u
#define C13_RETURN_SENTINEL   0x24FFFF00u
#define C13_INIT_SENTINEL     0x24FFFF10u
static UINT32 g_C13FinderToc = 0;
static UINT32 g_C13FinderInitEntry = 0;
static UINT32 g_C13FinderInitToc = 0;
static UINT32 g_C13FinderMainEntry = 0;
static UINT32 g_C13FinderMainToc = 0;
static UINT32 g_C13HandoffPc = 0;
static UINTN g_C13JmpN = 0;
static UINT32 g_C14RmCalls = 0;
static UINT32 g_C14RmMisses = 0;
static UINT32 g_C14RmLogged = 0;
#define C14_RM_LOG_MAX 48u
static UINT32 g_C14ThrowN = 0;
static UINT32 g_C14CatchN = 0;
static UINT32 g_C14SysEnvN = 0;
static UINT32 g_C14BsArmed = 0;
static UINT32 g_C14BsN = 0;
static UINT32 g_C14BsNullN = 0;
static UINT32 g_C14BsLate = 0;
static UINT32 g_C14Bf0NullN = 0;
static UINT32 g_C14BsBad = 0;
static UINT32 g_C14NextThreadId = 0;
static UINT32 g_C14ThreadNewLogN = 0;
static UINT32 g_C14ThreadLogN = 0;
static UINT32 g_C14MmDeadN = 0;
static UINT32 g_C14PbGciN = 0;
static UINT32 g_C14NewWinN = 0;
static UINT32 g_C14PurgeN = 0;
static UINT32 g_C14SzfsN = 0;
static UINT32 g_C14GnpN = 0;
#define C15_WATCH_MAX 24u
static UINT32 g_C15WatchN = 0;
static UINT32 g_C15WatchPc[C15_WATCH_MAX];
static CHAR8  g_C15WatchName[C15_WATCH_MAX][24];
static UINT32 g_C15DrawLogN = 0;
static UINT32 g_C15UpdQueued = 0;
static UINT32 g_C15NewMenuN = 0;
static UINT32 g_C15NmTraceLeft = 0;
static UINT32 g_C15NmTraceDone = 0;
static UINT32 g_C15NmTraceN = 0;
UINT32 g_C15TrapSeeded = 0;
static UINT32 g_C15WildMask = 0;
static UINT32 g_C15M68MemLog = 0;
static UINT32 g_C15M68ResLog = 0;
static UINT32 g_C15PbWaitN = 0;
static UINT32 g_C15B578N = 0;
static UINT32 g_C15Bb00N = 0;
static UINT32 g_C15R31DeadN = 0;
static UINT32 g_C15R30TwoN = 0;
static UINT32 g_C15PrevPc = 0;
static UINT32 g_C15PrevInst = 0;
static UINT32 g_C15PrevR30 = 0;
static UINT32 g_C15PrevR31 = 0;
static UINTN g_C13TraceN = 0;
static UINTN g_C13StepN = 0;
static UINTN g_C13StopN = 0;

static UINT32 g_C13InitReturned = 0;
static UINT32 g_C13LastStepPc = 0;
static VOID NatQdInstallScreen (VOID);
static VOID C4ExecuteFramebufferStore (VOID);
EFI_STATUS PpcExecuteInstruction (
    IN UINT32 Instruction,
    IN UINT32 CurrentAddress,
    OUT UINT32 *NextAddress
    );
static VOID
PpcMmuWriteByte (
    IN UINT32 Ea,
    IN UINT8  Value
    )
{
    UINT32 Pa;
    // EA100K: effective-address watch for the low 68K stack window. The
    // physical-address watch (STK100W) can miss stores that translate via
    // SDR1, so log the effective address too, including whether DR was on.
    {
        static UINT32 Ea100N = 0;
        if (Ea >= 0x0000FFC0u && Ea < 0x00010040u && Ea100N < 48) {
            Ea100N++;
            Print(L"  EA100K[%u] [%08x]=%02x pc=%08x dr=%u sdr1=%08x r1=%08x\n",
                  Ea100N - 1, Ea, Value, g_PpcContext.Pc,
                  (g_PpcContext.Msr & PPC_MSR_DR) ? 1u : 0u,
                  g_PpcContext.Sdr1, g_PpcContext.Gpr[1] & 0xFFFFFFFFu);
        }
    }
    if (g_C4ScreenInstalled != 0u &&
        (Ea == 0x00000BAAu || Ea == 0x00000BABu) &&
        g_C15MbarWLog < 16u) {
        g_C15MbarWLog++;
        Print(L"  C15MBARW[%u] src=ppc [%08x]=%02x pc=%08x lr=%08x\n",
              g_C15MbarWLog - 1u, Ea, Value, g_PpcContext.Pc,
              g_PpcContext.Lr & 0xFFFFFFFFu);
    }
    if (g_C4ScreenInstalled != 0u &&
        Ea >= 0x18000000u && Ea < 0x18800000u) {
        g_C4FramebufferWrites++;
        if (g_C4FramebufferWrites <= 8u) {
            Print(L"  FBWRITE[%u] [%08x]=%02x pc=%08x\n",
                  (UINTN)g_C4FramebufferWrites - 1, (UINTN)Ea, (UINTN)Value,
                  (UINTN)g_PpcContext.Pc);
        }
    }
    if ((g_PpcContext.Msr & PPC_MSR_DR) != 0 &&
        PpcTranslateEffective(Ea, FALSE, &Pa)) {
        PpcDefaultWriteByte(Pa, Value);
        return;
    }
    PpcDefaultWriteByte(Ea, Value);
}
// Recompute one decomposed BAT entry from its upper/lower SPR pair, mirroring
// DingusPPC's ppc_ibat_update()/ppc_dbat_update(). Called whenever either
// half of a BAT pair is written via mtspr.
//
//   Upper SPR: BEPI + BL (block length) + Vs/Vp access bits
//   Lower SPR: BRPN (physical page number) + PP protection bits
//
//   bl      = (upper >> 2) & 0x7FF          (block length index)
//   hi_mask = ~((bl << 17) | 0x1FFFF)       (address mask for the block)
//   access  =  upper & 3
//   prot    =  lower & 3
//   phys_hi =  lower & hi_mask
//   bepi    =  upper & hi_mask
VOID
PpcUpdateBat (
    IN UINT32 SprNum
    )
{
    UINT32 Upper   = SprNum & 0xFFFFFFFE;   // even (upper) member of the pair
    UINT32 Lower   = Upper | 1;
    UINT32 Bl;
    UINT32 HiMask;
    UINTN  Index;                            // 0-7 IBAT, 8-15 DBAT
    PPC_BAT_ENTRY* E;
    if (SprNum >= SPR_IBAT0U && SprNum <= (SPR_IBAT0U + 15)) {
        Index = (SprNum - SPR_IBAT0U) >> 1;          // IBAT0-7
    } else if (SprNum >= SPR_DBAT0U && SprNum <= (SPR_DBAT0U + 15)) {
        Index = 8 + ((SprNum - SPR_DBAT0U) >> 1);    // DBAT0-7
    } else {
        return;
    }
    E = &g_PpcContext.Bat[Index];
    Bl     = (g_PpcContext.Spr[Upper] >> 2) & 0x7FF;
    HiMask = ~((Bl << 17) | 0x1FFFF);
    E->Access  = (UINT8)(g_PpcContext.Spr[Upper] & 3);
    E->Prot    = (UINT8)(g_PpcContext.Spr[Lower] & 3);
    E->HiMask  = HiMask;
    E->PhysHi  = g_PpcContext.Spr[Lower] & HiMask;
    E->Bepi    = g_PpcContext.Spr[Upper] & HiMask;
    E->Active  = TRUE;
}
static PPC_CPU_READ_MEMORY  g_ReadByte  = PpcMmuReadByte;
static PPC_CPU_WRITE_MEMORY g_WriteByte = PpcMmuWriteByte;

// Low-RAM write census (diagnostic). The NK dispatch table at 0x12E88 is read by
// the scheduler but written by NOTHING (PPC stw / stwrev / 68K M68kWriteLong all
// recorded zero hits over a full 900 s boot) and has no static image in ROM. To
// find out what the boot DOES initialise in low RAM -- and whether the NK's own
// LowMem init (PA_RelocatedLowMemInit, 0xFFFFFFFF wrapping to low addresses)
// is simply not covering this region -- record a write count and first writer
// for every 4 KB page of the first 128 KB.
UINT32 g_LowPageWrites[LOW_CENSUS_PAGES];
// Set once DRBOOT-RESUME has seeded the 0x700 swap chain, so the low-RAM
// census only reports writers that race our seed.
static UINT32 g_SeedSwapChainDone = 0;
UINT32 g_LowPageFirstPc[LOW_CENSUS_PAGES];
UINT32 g_LowPageFirstAddr[LOW_CENSUS_PAGES];
UINT8  g_LowPageSeen[LOW_CENSUS_PAGES];

static UINT32 CpuRead32 (UINT32 A);

// Call from every guest store path. Counts only naturally aligned 32-bit
// stores so byte-granularity writes do not distort the census.
VOID
LowRamCensus (
    IN UINT32 A,
    IN UINT32 V,
    IN UINT32 Pc
    )
{
    UINT32 Pg;
    if ((A & 3u) != 0 || A >= (LOW_CENSUS_PAGES * 0x1000u)) {
        return;
    }
    Pg = A >> 12;
    if (g_LowPageWrites[Pg] != 0xFFFFFFFFu) {
        g_LowPageWrites[Pg]++;
    }
    if (A >= 0x9600u && A < 0x9720u) {
        static UINTN PqW = 0;
        if (V != 0) {
            if (PqW < 40) {
                PqW++;
                Print(L"  PQW[%u] [0x%08x]<-0x%08x by PC=0x%08x\n",
                      PqW, A, V, Pc);
            }
        }
    }
    // [0xA658] is [task_r1+0x658], the "next context" link the 0x700 task swap
    // follows. It lives inside the NK stack frame at KDP=0xA000, so the NK may
    // recycle it at any time. Name the writer that clears it after our
    // DRBOOT-RESUME seed, since a null there makes the NK's own rfi tail at
    // 0x40B244D8 load SRR0=0 and jump to PC 0.
    if (A == 0x0000A658u && g_SeedSwapChainDone) {
        static UINTN Sw = 0;
        if (Sw < 16) {
            Sw++;
            Print(L"  SWAPW[%u] [0xA658]<-0x%08x by PC=0x%08x\n", Sw, V, Pc);
        }
    }
    if (g_LowPageSeen[Pg] == 0) {
        g_LowPageSeen[Pg] = 1;
        g_LowPageFirstPc[Pg] = Pc;
        g_LowPageFirstAddr[Pg] = A;
    }
    // Detailed log for the page that actually holds the dispatch table.
}
EFI_STATUS
PpcSetMemoryAccess (
    IN PPC_CPU_READ_MEMORY   Read,
    IN PPC_CPU_WRITE_MEMORY  Write
    )
{
    g_ReadByte  = (Read  != NULL) ? Read  : PpcMmuReadByte;
    g_WriteByte = (Write != NULL) ? Write : PpcMmuWriteByte;
    return EFI_SUCCESS;
}
EFI_STATUS
PpcSetGuestMemory (
    IN VOID*  HostBase,
    IN UINT32 GuestBase,
    IN UINT32 Size
    )
{
    return PpcAddGuestMemoryRegion(HostBase, GuestBase, Size, FALSE);
}
EFI_STATUS
PpcAddGuestMemoryRegion (
    IN VOID*   HostBase,
    IN UINT32  GuestBase,
    IN UINT32  Size,
    IN BOOLEAN ReadOnly
    )
{
    UINTN I;
    if (HostBase == NULL || Size == 0) {
        return EFI_INVALID_PARAMETER;
    }
    // Reject a region that would overlap an already installed one.
    for (I = 0; I < PPC_MAX_GUEST_REGIONS; I++) {
        if (!g_GuestRegions[I].Active) {
            continue;
        }
        if (GuestBase < g_GuestRegions[I].GuestBase) {
            if ((UINT64)GuestBase + Size > g_GuestRegions[I].GuestBase) {
                return EFI_ALREADY_STARTED;
            }
        } else {
            if ((UINT64)(GuestBase - g_GuestRegions[I].GuestBase) <
                g_GuestRegions[I].Size) {
                return EFI_ALREADY_STARTED;
            }
        }
    }
    for (I = 0; I < PPC_MAX_GUEST_REGIONS; I++) {
        if (!g_GuestRegions[I].Active) {
            g_GuestRegions[I].HostBase  = HostBase;
            g_GuestRegions[I].GuestBase = GuestBase;
            g_GuestRegions[I].Size      = Size;
            g_GuestRegions[I].ReadOnly  = ReadOnly;
            g_GuestRegions[I].Active    = TRUE;
            return EFI_SUCCESS;
        }
    }
    return EFI_OUT_OF_RESOURCES;
}
UINT8
PpcReadGuestByte (
    IN UINT32 Address
    )
{
    return g_ReadByte(Address);
}
VOID
PpcWriteGuestByte (
    IN UINT32 Address,
    IN UINT8  Value
    )
{
    // Boot gate byte at 0x4 ("prepared" flag): the A71E service forces it to
    // 3, but Toolbox CUP routines (CallUniversalProc via NAT_MEM) also write
    // to low RAM and can corrupt it. Enforce byte[4] == 3 at the single
    // write funnel to stabilize post-handoff state.
    if (Address == 0x00000004u) {
        if (Value != 3u) {
            static UINT32 Byte4WatchN = 0;
            if (Byte4WatchN < 8u) {
                Byte4WatchN++;
                Print (L"  BYTE4-FORCE [%08x]<-%02x->03 ppcpc=%08x lr=%08x "
                       L"68kpc=%08x r1=%08x\n",
                       Address, Value, g_PpcContext.Pc,
                       g_PpcContext.Lr & 0xFFFFFFFFu,
                       g_M68kContext.PC, g_PpcContext.Gpr[1] & 0xFFFFFFFFu);
            }
        }
        Value = 3u;
    }
    // Trampoline-region watch: who (if anyone) populates 0x7F0000-0x800000
    // where the NK expects continuation stubs? Both CPU paths funnel here.
    {
        static UINTN TrampWatchHits = 0;
        if (TrampWatchHits < 16 &&
            Address >= 0x7F0000u && Address < 0x800000u) {
            TrampWatchHits++;
            Print(L"  TRAMP-W [%08x]<-%02x r1=%08x pc=%08x\n",
                  Address, Value, g_PpcContext.Gpr[1], g_PpcContext.Pc);
        }
    }
    // RAM-Rom window watch: does the OS loader itself populate the 68K
    // 0x81000000 window (top-of-RAM-Rom image) before/after jumping there?
    // Both CPU paths funnel here.
    {
        static UINTN RamRomWrites = 0;
        if (RamRomWrites < 200 &&
            Address >= 0x81000000u && Address < 0x82000000u) {
            RamRomWrites++;
            Print(L"  RAMR-W [%08x]<-%02x r1=%08x pc=%08x\n",
                  Address, Value, g_PpcContext.Gpr[1], g_PpcContext.Pc);
        }
    }
    // 68K sys-globals window watch: is the 0x80BD0000 native-bridge page
    // written by the OS/DRAME at all, and from where?
    {
        static UINTN SysGlobWrites = 0;
        if (SysGlobWrites < 24 &&
            Address >= 0x80000000u && Address < 0x81000000u) {
            SysGlobWrites++;
            Print(L"  SYSG-W [%08x]<-%02x r1=%08x pc=%08x\n",
                  Address, Value, g_PpcContext.Gpr[1], g_PpcContext.Pc);
        }
    }
    if (g_C4ScreenInstalled != 0u &&
        (Address == 0x00000BAAu || Address == 0x00000BABu) &&
        g_C15MbarWLog < 16u) {
        g_C15MbarWLog++;
        Print(L"  C15MBARW[%u] src=68k [%08x]=%02x ppcpc=%08x 68kpc=%08x lr=%08x\n",
              g_C15MbarWLog - 1u, Address, Value, g_PpcContext.Pc,
              g_M68kContext.PC, g_PpcContext.Lr & 0xFFFFFFFFu);
    }
    if (g_C4ScreenInstalled != 0u &&
        Address >= 0x18000000u && Address < 0x18800000u) {
        g_C15Fb68Count++;
        if (g_C15Fb68Log < 16u) {
            g_C15Fb68Log++;
            Print(L"  C15FB68[%u] [%08x]=%02x ppcpc=%08x 68kpc=%08x\n",
                  g_C15Fb68Log - 1u, Address, Value, g_PpcContext.Pc,
                  g_M68kContext.PC);
        }
    }
    g_WriteByte(Address, Value);
}
// Copy up to one page-agnostic contiguous run per iteration by resolving the
// host pointers for both sides and memcpy-ing the overlapping extent. Falls
// back to byte-at-a-time guest access so reads of unmapped pages still yield
// zero (matching PpcReadGuestByte) and writes to unmapped pages are dropped.
VOID
PpcCopyGuestMemory (
    IN UINT32 DstGuest,
    IN UINT32 SrcGuest,
    IN UINT32 Size
    )
{
    UINT32 Offset = 0;
    while (Offset < Size) {
        UINTN  I;
        UINT8* SrcHost = NULL;
        UINT8* DstHost = NULL;
        UINT32 Chunk   = Size - Offset;
        {
            static UINT32 CpyN = 0;
            if (DstGuest + Offset < 0x00010040u &&
                DstGuest + Size > 0x0000F000u && CpyN < 40) {
                CpyN++;
                Print(L"  LOWCOPY[%u] dst=0x%08x src=0x%08x size=0x%x off=0x%x hit\n",
                      CpyN - 1, DstGuest, SrcGuest, Size, Offset);
            }
        }
        for (I = 0; I < PPC_MAX_GUEST_REGIONS; I++) {
            if (!g_GuestRegions[I].Active) {
                continue;
            }
            if (SrcHost == NULL &&
                SrcGuest + Offset >= g_GuestRegions[I].GuestBase &&
                (UINT64)(SrcGuest + Offset - g_GuestRegions[I].GuestBase) <
                    g_GuestRegions[I].Size) {
                UINT32 Run = (UINT32)(g_GuestRegions[I].Size -
                                      (SrcGuest + Offset - g_GuestRegions[I].GuestBase));
                SrcHost = (UINT8*)((UINTN)g_GuestRegions[I].HostBase +
                                   (SrcGuest + Offset - g_GuestRegions[I].GuestBase));
                if (Run < Chunk) { Chunk = Run; }
            }
            if (DstHost == NULL &&
                DstGuest + Offset >= g_GuestRegions[I].GuestBase &&
                (UINT64)(DstGuest + Offset - g_GuestRegions[I].GuestBase) <
                    g_GuestRegions[I].Size) {
                UINT32 Run = (UINT32)(g_GuestRegions[I].Size -
                                      (DstGuest + Offset - g_GuestRegions[I].GuestBase));
                DstHost = (UINT8*)((UINTN)g_GuestRegions[I].HostBase +
                                   (DstGuest + Offset - g_GuestRegions[I].GuestBase));
                if (Run < Chunk) { Chunk = Run; }
            }
        }
        if (SrcHost == NULL || DstHost == NULL || Chunk == 0) {
            break;
        }
        CopyMem(DstHost, SrcHost, Chunk);
        Offset += Chunk;
    }
}
static UINT32 g_LowGlobWatchN;   // (LOWGLOB) capped write log into the A5 globe window
static UINT32 g_LowGlobDumped;   // (LOWGLOB) one-shot window dump at first CallUniversalProc
static UINT32 g_LastPc;          // branch source (previous executed PC)
static UINT32 g_C9DescReadN = 0;
static UINT32 g_C9NopRetN = 0;
static UINT32 g_C9WaitProbeN = 0;
static UINT32 g_C9ResGetN = 0;

static VOID
NatResC14Log (
    IN CONST CHAR8* Fn,
    IN UINT32       Type,
    IN INT16        Id,
    IN BOOLEAN      Hit,
    IN BOOLEAN      HitSys,
    IN BOOLEAN      HitFinder
    )
{
    CHAR8 T4[5];

    if (g_C13JmpN == 0u) {
        return;
    }
    g_C14RmCalls++;
    if (!Hit) {
        g_C14RmMisses++;
    }
    if (g_C14RmLogged >= C14_RM_LOG_MAX) {
        return;
    }
    T4[0] = (CHAR8)((Type >> 24) & 0xFFu);
    T4[1] = (CHAR8)((Type >> 16) & 0xFFu);
    T4[2] = (CHAR8)((Type >> 8) & 0xFFu);
    T4[3] = (CHAR8)(Type & 0xFFu);
    T4[4] = 0;
    for (UINTN I = 0; I < 4; I++) {
        if ((UINT8)T4[I] < 0x20u || (UINT8)T4[I] > 0x7Eu) {
            T4[I] = '?';
        }
    }
    Print(L"C14RM[%u] fn=%a type='%a' id=%d hit=%u src=%a lr=0x%08x\n",
          g_C14RmLogged, Fn, T4, (INT32)Id, Hit ? 1u : 0u,
          Hit ? (HitSys ? "sys" : "finder") : "none",
          g_PpcContext.Lr & 0xFFFFFFFFu);
    g_C14RmLogged++;
}
static UINT32 g_C9R2BadN = 0;
static UINT32 g_C9R2TrN = 0;
static UINT32 g_C9R2PrevVal = 0;
static UINT32 g_C9R2PrevPc = 0;
static UINT32 g_C9R2PrevInstr = 0;
static UINT32 g_C9SlotTrN = 0;
static UINT32 g_C9SlotPrev = 0;
static UINT32 g_C9Eb6CFixN = 0;
static UINT32 g_C9GoodToc = 0;
static UINT32 g_C9D178FixN = 0;
static UINT32 g_C9ThunkFixN = 0;
static UINT32 g_C9StopDescN = 0;
static UINT32 g_C9StopR12N = 0;
static UINT32 g_C9StopLastN = 0;
static UINT32 g_C9R12TrackN = 0;
static UINT32 g_C9JtWriteN = 0;
static UINT32 g_C9JtDerefN = 0;
static UINT32 g_C9Jt2WriteN = 0;
static UINT32 g_C9CopyN = 0;
static UINT32 g_C9SecMapN = 0;
static UINT32 g_C9Frag86N = 0;
static UINT32 g_C9JtCtxN = 0;
static UINT32 g_C9TvecPreN = 0;
static UINT32 g_C9TvecOpN = 0;
static UINT32 g_C9PcRing[64];
static UINT32 g_C9PcN = 0;
static UINT32 g_C9A658N = 0;
static UINT32 g_C9ListEntryN = 0;
static UINT32 g_C9LowCallN = 0;
static UINT32 g_C9NullNativeN = 0;
static UINT32 g_C9NullStrN = 0;
static UINT32 g_C9PadWidthN = 0;
static UINT32 g_C9PadClampN = 0;
static UINT32 g_C9FmtBadN = 0;
static UINT32 g_C9VfNullN = 0;
static UINT32 g_C9VfEntryN = 0;
static UINT32 g_C9FmtPtr = 0;
static UINT32 g_C9TvN = 0;
static UINT32 g_C9TvBadN = 0;
static UINT32 g_C9TvSlotWN = 0;
static UINT32 g_C9CtrBadN = 0;
static UINT32 g_C9NullFmtN = 0;
static UINT32 g_C9Desc228N = 0;
static UINT32 C9RecoverDescWord (UINT32 A)
{
    UINT32 Base = (A & ~7u) + 4u;
    UINT32 WordStart, Word, Value;
    if (Base > 0x4BF6D960u) {
        Base -= 8u;
    }
    if (Base < 0x4BF6D764u || Base > 0x4BF6D95Cu || (Base & 7u) != 4u ||
        A < Base || A > Base + 7u) {
        return 0xFFFFFFFFu;
    }
    WordStart = (A < Base + 4u) ? Base : Base + 4u;
    Word      = (A < Base + 4u) ? 0x80BF0808u : Base;
    Value     = ((A - WordStart) & 2u) ? (Word & 0xFFFFu) : (Word >> 16);
    if (g_C9DescReadN < 16u) {
        g_C9DescReadN++;
        Print(L"C9DESCREAD[%u] a=0x%x pc=0x%x lr=0x%x v=0x%x\n",
              g_C9DescReadN - 1u, A, g_PpcContext.Pc,
              g_PpcContext.Lr & 0xFFFFFFFFu, Value);
    }
    return Value;
}
static UINT32 CpuRead16 (UINT32 A)
{
    UINT32 Recovered = C9RecoverDescWord(A);
    if (Recovered != 0xFFFFFFFFu) {
        return Recovered;
    }
    return ((UINT32)g_ReadByte(A) << 8) | g_ReadByte(A + 1);
}
static UINT32 CpuRead32 (UINT32 A) { return (CpuRead16(A) << 16) | CpuRead16(A + 2); }
static VOID   CpuWrite16(UINT32 A, UINT32 V) {
    if ((A >= 0x00000540u && A < 0x00000600u) ||
        (A >= 0x00000F80u && A < 0x00001000u) ||
        ((A & ~3) >= 0x00000540u && (A & ~3) < 0x00000600u) ||
        ((A & ~3) >= 0x00000F80u && (A & ~3) < 0x00001000u)) {
        if (g_LowGlobWatchN < 64u) {
            g_LowGlobWatchN++;
            Print(L"  LOWGLOB16[%u] W %08x <- %04x (pc=%08x last=%08x lr=%08x r24=%08x)\n",
                  g_LowGlobWatchN - 1u, A, V & 0xFFFFu, g_PpcContext.Pc, g_LastPc,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu);
        }
    }
    g_WriteByte(A, (UINT8)(V >> 8));
    g_WriteByte(A + 1, (UINT8)V);
}
// ---- PPC-side DR bootstrap (pure PPC; no C-68K) ----
// On real hardware the guest's 68K BootROM runs first (via the ROM's own PPC
// DR emulator) and fabricates the emulator-task ECB context: [ECB+0x1C4] holds
// the 68K PC and [ECB+0xFC] the DR resume PC the MRETTASK rfi reloads. Because
// the bootloader pivots straight into the PPC NK, that context never exists, so
// the PPC side supplies the same writes itself. This substitutes the ROM reset
// vector for the uninitialized r24 (0xFFFFFFFF) the task-switch save stores,
// and gates the one-time DR-bootstrap writes below.
static UINT32 g_DrBootPcSeeded  = 0;
static UINT32 Srr0Bad = 0;
static UINT32 TaskR1Writes = 0;
static UINT32 FlushR1Writes = 0;
static UINT32 BcWrites = 0;
// DR-HANDOFF GATE: verified load-bearing. With this 0 the guest stops at ~18s,
// before the NK reaches its console at all, so the 68K ROM handoff really is
// required. Kept as a switch only so the two behaviours can be compared.
static UINT32 g_DrHandoffEnable = 1;
static UINT32 g_NkAutoResumeDone = 0;
static UINT32 g_NkKernelResumeRepairs = 0;
static UINT32 DrResumeDone = 0;
static UINT32 EmulTrapProbed = 0;
// MakeReady (0x40B22D40 entry / 0x40B22D44 body) caller tracing. File scope
// because the branch decoder (PpcExecuteInstruction) and the scheduler probes
// live in different functions.
static UINT32 g_MkrdyCalls = 0;   // branches landing on MakeReady proper
static UINT32 g_MkrdyAny = 0;     // branches landing anywhere in 0x40B22D40..48
// Forensics switch: 1 = dump full memory regions at the one-shot probe sites
// (ROM handler region, low RAM, System fork, DR gd/tv tables). Those dumps add
// ~2000 lines to the log; set to 0 for clean soak runs. The brief per-site
// header lines and all state-changing probes remain active either way.
#define PPC_DR_FULL_DUMPS 0
// DEC preemption gate during the boot critical section: once the 68K emulator
// genuinely starts its first DR dispatch, the NK may preempt it on the
// decrementer tick like real hardware. File scope so both the rfi bootstrap
// and the main loop can lift it.
static UINT32 g_BootDecGate = 1;
// Set once the DR's emulator-trap yield has been resumed at the dispatch loop
// (DRYIELD-RESUME). After that point r24 is genuinely the 68K PC; before it,
// r24 is a scratch base in the DR cold-start and must not be treated as one.
static UINT32 g_DrYieldSeen = 0;
static UINT32 g_DrBrFixed = 0;
// Limited ICD dispatch SRR1 origin probe (rfi at 0x40B14A04).
static UINT32 g_DrRfiIcdDump = 0;
// One-shot probe of the level-9 ISR's SRR1 source slot [r1-0x964] at 0x40B1499C.
// Forced-resume counter for the fabricated dispatch rfi's SRR1 (see rfi site).
static UINT32 g_IcdSrr1Forced = 0;
// Total rfi's executed inside the NK ROM image. The rate-limited DBG rfi trace
// keys off this; the total is what distinguishes "idle loop rfis forever" from
// "we lost the thread".
static UINT32 g_NkRfiCount = 0;
// MSR-change tracer, armed the first time the guest reaches the NK idle
// spin-loop's post-`sc` instruction (0x40B24FDC). The idle loop sits with
// MSR=0x00001000 (EE clear), which is what deadlocks the boot: with EE clear
// neither the decrementer nor any external interrupt can ever be requested, so
// the NK's own `sc 0x2E` wake (soft-fn 0x2E's pending-wake mask at 0xF3000050)
// never becomes nonzero and the scheduler is never re-entered. Every MSR
// write from then on is logged with its PC and the source register so the
// instruction that drops EE is identified rather than guessed.
BOOLEAN g_MsrTraceArmed = FALSE;
UINT32  g_MsrTraceCount = 0;
UINT32  g_DecTraceCount = 0;
UINT32  g_EeClearKind = 0;
UINT32  g_EeClearPc = 0;
UINT32  g_EeClearOld = 0;
UINT32  g_EeClearNew = 0;
UINT32  g_EeClearCount = 0;

VOID
PpcRecordMsrWrite (
    IN UINT32 Pc,
    IN UINT32 OldMsr,
    IN UINT32 NewMsr,
    IN UINT32 Kind
    )
{
    if ((OldMsr & PPC_MSR_EE) && !(NewMsr & PPC_MSR_EE)) {
        g_EeClearKind = Kind;
        g_EeClearPc = Pc;
        g_EeClearOld = OldMsr;
        g_EeClearNew = NewMsr;
        g_EeClearCount++;
    }
}

STATIC
VOID
PpcTraceMsrWrite (
    IN UINT32 Pc,
    IN UINT32 NewMsr,
    IN UINT32 IsRfi
    )
{
    UINT32 OldMsr = g_PpcContext.Msr;
    PpcRecordMsrWrite (Pc, OldMsr, NewMsr, IsRfi ? 1u : 2u);
    if (!g_MsrTraceArmed || g_MsrTraceCount >= 8) {
        return;
    }
    // Log every rfi (an rfi that restores the same MSR is exactly how a lost
    // EE survives: SRR1 itself has to have been overwritten by a nested
    // exception, which the MSR-only view cannot show). Log mtmsr only on an
    // actual change, so a guest spin on mtmsr cannot flood the cap.
    if (!IsRfi && NewMsr == OldMsr) {
        return;
    }
    g_MsrTraceCount++;
    Print(L"  MSRCHG[%u] %s @0x%08x 0x%08x -> 0x%08x EE=%u "
          L"r30(ECB)=0x%08x SRR0=0x%08x SRR1=0x%08x\n",
          (UINT32)g_MsrTraceCount, IsRfi ? "rfi" : "mtmsr", Pc, OldMsr,
          NewMsr, (UINT32)((NewMsr & PPC_MSR_EE) ? 1 : 0),
          g_PpcContext.Gpr[30], g_PpcContext.Srr0, g_PpcContext.Srr1);
}
// Single-use window tracer: while non-zero, after the DRYIELD-RESUME it prints
// every DR emulator-range instruction's PPC address plus the 68K PC/r27 pair
// so the exact 68K word stream the DR executes post-yield is visible, then it
// switches off after ~6000 instructions to keep the log bounded.
static UINT32 g_DrPostYieldWindow = 0;
// Spill-band decoder: after the DRYIELD-RESUME, once the 68K PC enters the
// low-RAM zone (>= 0xA800) it logs each instruction op + PPC handler address
// (up to 96) to reconstruct the off-the-end word stream verbatim.
static UINT32 g_DrSpillDump = 0;
static UINT32 g_DrJsrTrace = 0;
// Yield-cycle counter: incremented at every DRYIELD-RESUME. The trace blocks
// below are gated on this (plus their own window bands) so the traces fire
// only during the FIRST few yield cycles. g_DrPostYieldWindow resets to 1
// every yield, so windows 660-790 recur thousands of times per soak and the
// A207PROBE/JSX counters would otherwise self-exhaust before any output
// survives QEMU's serial chardev (which keeps only the log tail).
static UINT32 g_DrYieldCount = 0;
// A207 dispatch net-leak compensation state machine (file scope so the
// DRYIELD-RESUME block can reset it to a known zero like the other trace
// counters; function-local .bss statics become mid-boot garbage here).
static UINT32 g_DrA207ArmPc = 0;      // 68K past-trap PC at the arm site
static UINT32 g_DrA207ArmSp = 0;      // r1 at the arm site (pre-dispatch SP)
static UINT32 g_DrA207ArmState = 0;   // 0 idle, 1 armed, 2 in-rom
static UINT32 g_DrA207ArmLogged = 0;  // one-shot clamp log
static UINT32 g_DrA207Base = 0;       // cycle baseline = r1 at first landing
static UINT32 g_DrA207Land = 0;       // landing log budget
static UINT32 g_DrOsAdvance = 0;      // OSINLOW A207-return probe budget
static UINT32 g_DrA207Cap = 0;        // one-shot runtime truth capture
static UINT32 g_DrA207Steer = 1;      // EXPERIMENT: A207 returns 0 + prefill gate
static UINT32 g_DrA003Steer = 1;      // EXPERIMENT: A003 returns 0 (native jump)
static UINT32 g_DrA003Gate = 0;       // A003 gate log budget / fire count
static UINT32 g_DrA003Probe = 0;      // A003 dispatch-site probe budget
static UINT32 g_DrNativeTail = 0;     // tail-A207 -> 0x1B823 redirect fire count
static UINT32 g_DrNativeLand = 0;     // staged-native bootstrap landing probe budget
static UINT64 g_NatDecSteps = 0;      // decoder(0x3873C) runaway canary count
static UINT32 g_DrNativeHandoff = 0;  // one-shot: host switched to native PPC at 0x1B820
static UINT32 g_NatTermPending = 0;   // NATIVE-TERMINAL one-shot arm (set at handoff; .bss is not zero-filled)
static UINT32 g_NatImpProbes = 0;     // NATDIAG import-glue probe budget (fire-once)
static UINT32 PollRing[64];            // pre-first-poll PC ring
static UINT32 PollRingIdx = 0;         // ring cursor
static UINT64 g_ForkInstr = 0;         // instrs executed at the fork entry window
static UINT32 g_ForkFirst = 0xFFFFFFFFu; // first fork PC seen
static UINT32 g_ForkLast  = 0;         // last fork PC seen
static UINT32 g_ForkRingPc[32];        // last 32 fork PCs
static UINT32 g_ForkRingN = 0;
static UINT64 g_DecInstr = 0;          // instrs in decoder range [0x38700,0x38900)
static UINT64 g_Call4672c = 0;         // instrs at 0x4672c
static UINT64 g_Call8fdc  = 0;         // instrs at 0x8fdc
static UINT64 g_LowCode   = 0;         // instrs in low code [0x300,0x1000)
static UINT64 g_Dec14F    = 0;         // instrs in [0x14F00,0x15200) (import decoder 0x14F0C)
static UINT32 g_Snap100a  = 0;         // [0x100000] when fork starts
static UINT32 g_Snap100b  = 0;         // [0x100004] when fork starts
static UINT32 g_PollProbed = 0;       // one-shot: diag poll 0x1417E0 entry probe
static UINT32 g_PollFixed  = 0;       // one-shot: diag poll completion applied
static UINT32 g_LrWriterProbed = 0;   // one-shot: LR writer of a 0x3C.. handler
static UINT32 g_HubProbed     = 0;    // one-shot: DR bclrl hub 0x40B6D12C
static UINT32 g_DrHub2Probed  = 0;    // one-shot: DR hub lwz 0x40B6D114
static UINT32 g_BigPcProbed   = 0;    // one-shot: 68K pc reaches the 0x81.. hi-space
static UINT32 g_PcWatchLog    = 0;    // capped per-dispatch log in the 0x81.. zone
static UINT32 g_ForkResumePc = 0;     // 68K PC (@fork freeze) the DR must resume from
static UINT32 g_DrForkSlotFixed = 0;
static UINT32 g_LowRamDumped = 0;  // one-shot: ed.v[8] PC-slot repair for the fork glue
static UINT32 g_QdProbeRender = 0; // QD render(0x1F640) hit count
static UINT32 g_QdProbePixSrv = 0; // QD pixmap service(0x1B8D8) hit count
static UINT32 g_QdProbeBmpWr  = 0; // QD bitmap write(0x1A974) hit count
static UINT32 g_QdProbeGlue   = 0; // unbound-import glue stub(0xBA28) hit count
static UINT32 g_QdBranchPatched = 0;
static UINT32 g_QdRenderSteered = 0;
static UINT32 g_QdReturnFrame = 0;
static UINT32 g_QdReturnToc = 0;
static UINT32 g_QdReturnDone = 0;
static UINT32 g_LowPcSeen[1024];
static UINT32 g_LowPcN = 0;
static UINT32 g_C6Progress = 0;
static UINT32 g_C7Epi = 0;
static UINT32 g_C8Ret = 0;
static UINT32 g_C8Hub = 0;
static UINT32 g_C9HubState = 0;
static UINT32 g_C9Exports = 0;
static UINT32 g_C9LoopArg = 0;
static UINT32 g_C9LoopUpp = 0;
static UINT32 g_C9RectIn = 0;
static UINT32 g_C9ResArg = 0;
static UINT32 g_C9ResArg2 = 0;
static UINT32 g_C9ResImp = 0;
static UINT32 g_C9DispId = 0;
static UINT32 g_C9Syn2 = 0;
static UINT32 g_C9ResUpp = 0;
static UINT32 g_C9ResSeen = 0;
static UINT32 g_C9UppInstalled = 0;
#define C9NULLCUP_MAX 48u
static UINT32 g_C9NullCupN = 0;
static UINT32 g_C9NullCupInfo[C9NULLCUP_MAX];
static UINT32 g_C9NullCupR5[C9NULLCUP_MAX];
static UINT32 g_C9NullCupR6[C9NULLCUP_MAX];
static UINT32 g_C9NullCupLr[C9NULLCUP_MAX];
static UINT32 g_C9NullCupPc[C9NULLCUP_MAX];
#define C10CUP_MAX 24u
static UINT32 g_C10CupN = 0;
static UINT32 g_C9NullSiteN = 0;
static UINT32 g_C9NullSitePc[16];
static UINT32 g_C9NullSiteCtr[16];
static UINT32 g_C9U1450ArgN = 0;
static UINT32 g_C9U1450RetN = 0;
static UINT32 g_C9NrcEnum = 0;
static UINT32 g_C9GlueN = 0;
static UINT32 g_C9EvN = 0;
static UINT32 g_C9EvMapN = 0;
static UINT32 g_C9EvCallN = 0;
static UINT32 g_C9EvDispN = 0;
static UINT32 g_C9GetEvN = 0;
static UINT32 g_C9WneN = 0;
static UINT32 g_C9WneUppInstalled = 0;
static UINT32 g_C9WNHLog = 0;
static UINT32 g_C9NewDlgPtr = 0;
static UINT32 g_C9EvFlagN = 0;
static UINT32 g_C10UpdateQueued = 0;
static UINT32 g_C10UpdateInjected = 0;
/* C11: tiny host event FIFO drained by WaitNextEvent. */
#define C11_EVT_Q_MAX 8u
static UINT16 g_C11EvtWhat[C11_EVT_Q_MAX];
static UINT32 g_C11EvtMsg[C11_EVT_Q_MAX];
static UINT16 g_C11EvtV[C11_EVT_Q_MAX];
static UINT16 g_C11EvtH[C11_EVT_Q_MAX];
static UINT32 g_C11EvtHead = 0;
static UINT32 g_C11EvtTail = 0;
static UINT32 g_C11EvtCount = 0;
static UINT32 g_C11EvtLogN = 0;
static UINT32 g_C11FindWinLogN = 0;
static UINT32 g_C11GoAwayN = 0;
static VOID
C11EvtEnqueue (UINT16 What, UINT32 Msg, UINT16 V, UINT16 H)
{
    if (g_C11EvtCount >= C11_EVT_Q_MAX) { return; }
    g_C11EvtWhat[g_C11EvtTail] = What;
    g_C11EvtMsg[g_C11EvtTail] = Msg;
    g_C11EvtV[g_C11EvtTail] = V;
    g_C11EvtH[g_C11EvtTail] = H;
    g_C11EvtTail = (g_C11EvtTail + 1u) % C11_EVT_Q_MAX;
    g_C11EvtCount++;
}
static UINT32 g_C10D838Entry = 0;
static UINT32 g_C10D838Exit = 0;
static UINT32 g_C10D838RetPc = 0;
static UINT32 g_C9DlgSlotN = 0;
static UINT32 g_C9Dlg2N = 0;
static UINT32 g_C9OuterN = 0;
static UINT32 g_C9Outer2N = 0;
static UINT32 g_C9Outer3N = 0;
static UINT32 g_C9LhaN = 0;
static UINT32 g_C9Res2N = 0;
static UINT32 g_C9StopMemN = 0;
static UINT32 g_C9StopCallN = 0;
static UINT32 g_C9StubRetN = 0;
static UINT32 g_C9EpiN = 0;
static UINT32 g_C9Epi2N = 0;
static UINT32 g_C9EpiFixN = 0;
static UINT32 g_C9LrSlotWN = 0;
static UINT32 g_C9EntryN = 0;
static UINT32 g_C9PrevPc = 0;
static UINT32 g_C9PrevInstr = 0;
static UINT32 g_C9BrN = 0;
static UINT32 g_C9PrevFetchPc = 0;
static UINT32 g_C9PrevFetchInstr = 0;
static UINT32 g_C9BctrN = 0;
static UINT32 g_C9ImpCallN = 0;
static UINT32 g_C9Cup68kN = 0;
static UINT32 g_C9HostNearN = 0;
static UINT32 g_C9TvSlotN = 0;
static UINT32 g_C9IterDumpN = 0;
static UINT32 g_C9IterFixN = 0;
static UINT32 g_C9OuterCmpN = 0;
static UINT32 g_C9Ed54N = 0;
static UINT32 g_C9Ed54FixN = 0;
static UINT32 g_C9ZDescCtxN = 0;
static UINT32 g_C9FeCtxN = 0;
static UINT32 g_C9FeAllRetN = 0;
static UINT32 g_C9BlrZCtxN = 0;
static UINT32 g_C9BlrZFixN = 0;
static UINT32 g_C9Ed68CtxN = 0;
static UINT32 g_C9Ed68ZFixN = 0;
static UINT32 g_C9PostCapN = 0;
static UINT32 g_C9F518CtxN = 0;
static UINT32 g_C9F518FixN = 0;
static UINT32 g_C9RtsDescN = 0;
static UINT32 g_C9RtsDescFixN = 0;
static UINT32 g_C9LowBctrN = 0;
static UINT32 g_C9LowCodeToc = 0;
static UINT32 g_C9LowTocFixN = 0;
static UINT32 g_C9LowExitN = 0;
static UINT32 g_C9LoopRegsN = 0;
static UINT32 g_C9LoopLateN = 0;
static UINT32 g_C9Ec90FixN = 0;
static UINT32 g_C9LowUppN = 0;
static UINT32 g_C9PrintfN = 0;
static UINT32 g_C9FmtArgN = 0;
static UINT32 g_C9FmtEntryN = 0;
static UINT32 g_C9LowFirstN = 0;
static UINT32 g_C9LowEntryN = 0;
static UINT32 g_C9LowBlrN = 0;
static UINT32 g_C9FmtWidthFixN = 0;
static UINT32 g_C9PadLoopN = 0;
static UINT32 g_C9PadFixN = 0;
static UINT32 g_C9UppCtxN = 0;
static UINT32 g_C9UppTocN = 0;
static UINT32 g_C9DescScanN = 0;
static UINT32 g_C9UppSeedN = 0;
static UINT32 g_C9DlgTocCtxN = 0;
static UINT32 g_C9DlgRetN = 0;
static UINT32 g_C9DlgRet2N = 0;
static UINT32 g_C9CupPcN = 0;
static UINT32 g_C9CupStkN = 0;
static UINT32 g_C9EvMapPc[128];
static UINT32 g_C9EvMapCount[128];
static UINT32 g_C6GlueTrace = 0;
static UINT32 g_C6NullFix = 0;
static UINT32 g_C6AfterNull = 0;
static UINT32 g_C6Bclr = 0;
static UINT32 g_C6ZDesc = 0;
static UINT32 g_C6StackDesc = 0;
static UINT32 g_NatCupPtrs[64];    // distinct CallUniversalProc targets seen
static UINT32 g_NatCupN = 0;       // count of distinct targets logged
static UINT32 g_DrNativeSteer = 0;    // latched by the tail-A207 0x1B823 write (never reset)
// Single-shot gate: once the DR returns from its 0x116 service call (68K a6 =
// 0x4080AA3C) with D0 bit0 cleared so the boot driver skips the unstaged low-
// RAM relocation, this is set to stop re-evaluating the hook.
static UINT32 g_DrRelocGate = 0;
static VOID   CpuWrite32(UINT32 A, UINT32 V);
static VOID   TaskStoreWatch(UINT32 A, UINT32 V, UINTN Bytes)
{
    // 0x40B14704 `lwz r8,1608(r1)` reads the dispatch slot that becomes r7's top
    // byte (the status code). r8 there is only ever 2 or 8; the loop wants 12/20.
    // r1 is the boot-proc frame base (0x0000A000), so the slot is 0xA648. Watch
    // its writer, whichever addressing mode it uses.
    // The boot-proc resume path 0x40B12F80 -> 0x40B23E4C asserts
    // `if (*(UINT8*)(task+0x18) == 0) NKPANIC`, with task=0x7B40 (the "TASK"
    // record holding 0x95BC pointers). Watch every store into that record so
    // the initializer (or the missing write) is visible.
    // [SPRG0-4] at 0x9FFC is the current task r1. DRBOOT-RESUME plants 0xA000
    // there, yet the NK wait/list walk at 0x40B127A8 dereferences it and reads
    // 0, which is what makes r31 wild (0xFFFFF4B0) and faults at 0x40B12784 --
    // the PC the debugger then offers to resume, so `g` walks straight back into
    // the same fault. Log every store to the slot to find who clears it.
    // SMFSHIM's target: with the debugger frame at r1=0x77E0 the task-restore
    // routine's `lwz r1,-4(r1)` reads [0x77DC] == 1, which sets r1 to 1 and
    // sends `lmw r2..r31` into high RAM, leaving `blr` to jump to 0. Log every
    // store to that slot to find the writer -- it is the root cause SMFSHIM
    // papers over, and nothing in the emulator targets this address.
    if ((A == 0x000077DCu || A == 0x000077D8u) && BcWrites < 16) {
        BcWrites++;
        Print(L"  BCWRITE[%d] [0x%08x]<-0x%08x by PC=0x%08x w=0x%08x "
              L"r1=0x%08x r3=0x%08x r4=0x%08x\n",
              BcWrites - 1, A, V, g_PpcContext.Pc, g_PpcContext.Pc,
              g_PpcContext.Gpr[1], g_PpcContext.Gpr[3], g_PpcContext.Gpr[4]);
    }
    // The flush helper at 0x40B28A98 opens with
    //   stw   r14,-0x3f0(r1)   ; save LR for the epilogue's mtlr r14
    //   mtspr 0x113, r26
    // and closes with `mtlr r14 ; blr`. With r1 == KDP == 0xA000 the save slot
    // is [0x9FC0] -- the first word of the KDP frame, i.e. the same saved-r1
    // slot the NK uses at [0x9FFC] one frame down. Trace every word write to
    // [0x9FC0] and who zeroes it, since a lost LR here makes the NK return to
    // PC 0 and die on the first reserved opcode.
    if (A == 0x00009FC0u && FlushR1Writes < 16) {
        FlushR1Writes++;
        Print(L"  FLUSHR1[%d] [0x9FC0]<-0x%08x by PC=0x%08x w=0x%08x "
              L"r1=0x%08x r14=0x%08x\n",
              FlushR1Writes - 1, V, g_PpcContext.Pc, g_PpcContext.Pc,
              g_PpcContext.Gpr[1], g_PpcContext.Gpr[14] & 0xFFFFFFFFu);
    }
    if (A == 0x00009FFC && TaskR1Writes < 16) {
        TaskR1Writes++;
        Print(L"  TASKR1W[%d] [0x9FFC]<-0x%08x by PC=0x%08x r1=0x%08x "
              L"r31=0x%08x r2=0x%08x r3=0x%08x\n",
              TaskR1Writes - 1, V, g_PpcContext.Pc, g_PpcContext.Gpr[1],
              g_PpcContext.Gpr[31], g_PpcContext.Gpr[2], g_PpcContext.Gpr[3]);
    }
    // [0x9FFC] is a WORD slot, so a store that only overlaps its low bytes can
    // corrupt it while evading this word-aligned probe. The DR does exactly that
    // at 0x40B6D7D0 (`stw r24,2(r1)` with r1 == 0x9FF8 covers 0x9FFA..0x9FFD),
    // writing 68K data over the slot. Catch every overlapping access regardless
    // of width so the straddling store is attributed.
    // The 68K supervisor stack must start below the NK's fixed structures so its
    // downward growth cannot reach [KDP-4]=0x9FFC. Count writes per 256-byte
    // page of 0x8000..0x9FC0 across the boot so a free span for the 68K SSP can
    // be measured rather than assumed.
    if (A >= 0x00009FFAu && A <= 0x00009FFFu) {
        static UINT32 OverlapN = 0;
        if (OverlapN < 24) {
            OverlapN++;
            Print(L"  TASKR1OVL[%u] [0x%08x] w=%u <-0x%08x by PC=0x%08x "
                  L"r1=0x%08x\n",
                  OverlapN - 1, A, (A & 1u) ? 2u : 1u, V,
                  g_PpcContext.Pc, g_PpcContext.Gpr[1] & 0xFFFFFFFFu);
        }
    }
}
static VOID   CpuWrite32(UINT32 A, UINT32 V)
{
    if (g_C9Jt2WriteN < 32u &&
        ((A >= 0x00798900u && A < 0x00798920u) ||
         (A >= 0x0079C340u && A < 0x0079C380u))) {
        Print(L"C9JT2WRITE[%u] pc=0x%08x instr=0x%08x 68kpc=0x%08x "
              L"lr=0x%08x r1=0x%08x "
              L"a=0x%08x old=0x%08x new=0x%08x d0=0x%08x a6=0x%08x\n",
              g_C9Jt2WriteN, g_PpcContext.Pc, CpuRead32(g_PpcContext.Pc),
              g_M68kContext.PC,
              g_PpcContext.Lr, g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
              A, CpuRead32(A), V, g_M68kContext.D[0],
              g_M68kContext.A[6]);
        g_C9Jt2WriteN++;
    }
    if (g_C9TvSlotWN < 12u && A == 0x00798908u) {
        Print(L"C9TVSLOTW[%u] pc=0x%08x lr=0x%08x old=0x%08x new=0x%08x "
              L"r1=0x%08x r2=0x%08x\n",
              g_C9TvSlotWN, g_PpcContext.Pc, g_PpcContext.Lr,
              CpuRead32(A), V, g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
              g_PpcContext.Gpr[2] & 0xFFFFFFFFu);
        g_C9TvSlotWN++;
    }
    if (g_C9JtWriteN < 32u &&
        ((A >= 0x00728B40u && A < 0x00728B80u) ||
         (A >= 0x00798320u && A < 0x00798338u))) {
        Print(L"C9JTWRITE[%u] pc=0x%08x lr=0x%08x r1=0x%08x "
              L"a=0x%08x old=0x%08x new=0x%08x\n",
              g_C9JtWriteN, g_PpcContext.Pc, g_PpcContext.Lr,
              g_PpcContext.Gpr[1] & 0xFFFFFFFFu, A, CpuRead32(A), V);
        g_C9JtWriteN++;
    }
    {
        static UINT32 U1000Watch = 0;
        if (A >= 0x00001000u && A < 0x00001020u && U1000Watch < 32u) {
            U1000Watch++;
            Print(L"C9U1000W[%u] pc=0x%08x a=0x%08x old=0x%08x new=0x%08x\n",
                  U1000Watch - 1u, g_PpcContext.Pc, A, CpuRead32(A), V);
        }
    }
    if (A == 0x00009F06u && g_C9LrSlotWN < 16u) {
        Print(L"C9LRSLOTW[%u] pc=0x%08x lr=0x%08x old=0x%08x new=0x%08x "
              L"r1=0x%08x\n",
              g_C9LrSlotWN, (UINTN)g_PpcContext.Pc,
              (UINTN)g_PpcContext.Lr, (UINTN)CpuRead32(A), (UINTN)V,
              (UINTN)g_PpcContext.Gpr[1]);
        g_C9LrSlotWN++;
    }
    if (A == 0x00797060u && g_C9EvFlagN < 16u) {
        Print(L"C9EVFLAG[%u] pc=0x%08x lr=0x%08x old=0x%08x new=0x%08x\n",
              g_C9EvFlagN, g_PpcContext.Pc, g_PpcContext.Lr, CpuRead32(A), V);
        g_C9EvFlagN++;
    }
    {
        static UINT32 RomWordWatch = 0xFFFFFFFFu;
        if (RomWordWatch == 0xFFFFFFFFu) RomWordWatch = 0u;
        if (A == 0x40B269E0u && RomWordWatch < 8u) {
            RomWordWatch++;
            Print (L"  ROMWRITE[%u] pc=0x%08x old=0x%08x new=0x%08x\n",
                   (UINTN)RomWordWatch - 1, (UINTN)g_PpcContext.Pc,
                   (UINTN)CpuRead32(A), (UINTN)V);
        }
    }
    if (A >= 0x40800000u && A < 0x50C00000u) {
        return;
    }
    if (A == 0x00009FFCu && V == 0u &&
        g_PpcContext.Pc >= 0x40B11FF0u && g_PpcContext.Pc <= 0x40B12040u) {
        V = 0x0000A000u;
    }
    // PUSH100K: find who mints the bogus 68K diag target 0x100000. The DR's
    // 68K `move.l (a7)+,a0` handler at 0x40B902F8 loads A0 from the stack, so
    // 0x100000 was pushed earlier. Catch every 32-bit store of that value and
    // attribute it to the writing PC.
    {
        static UINT32 Push100kN = 0;
        if (V == 0x00100000u && Push100kN < 32) {
            Push100kN++;
            Print(L"  PUSH100K[%u] [%08x]<-%08x pc=%08x last=%08x "
                  L"lr=%08x r1=%08x r24=%08x r3=%08x r4=%08x\n",
                  Push100kN - 1, A, V, g_PpcContext.Pc, g_LastPc,
                  g_PpcContext.Lr, g_PpcContext.Gpr[1],
                  g_PpcContext.Gpr[24], g_PpcContext.Gpr[3],
                  g_PpcContext.Gpr[4]);
        }
    }
    // TRACE100: watch writes to the diag region 0x100000-0x101000
    if (A >= 0x00100000u && A < 0x00101000u) {
        static UINT32 T100N = 0;
        if (T100N < 64) {
            T100N++;
            Print(L"  TRACE100[%u] W %08x <- %08x (pc=%08x lr=%08x r1=%08x)\n",
                  T100N - 1, A, V, g_PpcContext.Pc, g_PpcContext.Lr,
                  g_PpcContext.Gpr[1]);
        }
    }
    // TVWATCH: who writes the MixedMode TVector at frag6 sec1+0x738 (0x7AFCD8)?
    if (A >= 0x007AFCD8u && A < 0x007AFCE0u) {
        static UINT32 TvN = 0;
        if (TvN < 64) {
            TvN++;
            Print(L"  TVWATCH[%u] W %08x <- %08x (pc=%08x last=%08x lr=%08x "
                  L"r2=%08x r3=%08x r4=%08x r12=%08x)\n",
                  TvN - 1, A, V, g_PpcContext.Pc, g_LastPc, g_PpcContext.Lr,
                  g_PpcContext.Gpr[2], g_PpcContext.Gpr[3],
                  g_PpcContext.Gpr[4], g_PpcContext.Gpr[12]);
        }
    }
    // LOWGLOB: InterfaceLib (PPC trap glue) reads the 68K A5 world via absolute
    // low-memory refs (e.g. `lwz r3,0x58c(0)`) and feeds the result to
    // CallUniversalProc as a UPP.  Those globals live at 0x540..0x600 and
    // 0xF80..0x1000; fragment 0's code no longer lands on them (it is staged
    // at NAT_F0_CODE_BASE, clear of the 68K world), so any store here is now a
    // genuine guest initialization.  Track them to see whether the guest ever
    // writes a real UPP there, or whether InterfaceLib still reads stale/zero.
    if ((A >= 0x00000540u && A < 0x00000600u) ||
        (A >= 0x00000F80u && A < 0x00001000u)) {
        if (g_LowGlobWatchN < 64u) {
            g_LowGlobWatchN++;
            Print(L"  LOWGLOB[%u] W %08x <- %08x (pc=%08x last=%08x lr=%08x "
                  L"r24=%08x r2=%08x)\n",
                  g_LowGlobWatchN - 1u, A, V, g_PpcContext.Pc, g_LastPc,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu);
        }
    }
    TaskStoreWatch(A, V, 4);
    // Watch the NK dispatch table at 0x12E88 (256 words). The scheduler reads
    // it at 0x40B22FA4/0x40B22FB8 via `lis r20,1` + `ori r20,r20,0x2E88`, but a
    // full ROM scan found that to be the ONLY reference to the table anywhere in
    // 0x40B10000-0x40F10000, i.e. no ROM code appears to write it. Watching the
    // store path directly finds the writer regardless of addressing mode, and
    // proves absence if nothing ever writes.
    // Watch every guest store into the NK code region. The NK relocates and
    // patches itself (see the 0x40B1AEF4 site), so if the self-patch step runs
    // at all it must show up as stores into 0x40B10000-0x40B4FFFF. Zero hits
    // would prove the patch step never executes in this build, leaving stale
    // constants such as the `lis r20,1`/`ori r20,0x2E88` table base at
    // 0x40B22FA0/0x40B22FA4.
    LowRamCensus(A, V, g_PpcContext.Pc);
    // Watch the MakeReady sentinel and the queue head it owns. MakeReady at
    // 0x40B22D44 builds a sentinel ECB at r1-0xA84 whose +0x08 slot IS the
    // ready-queue head the scheduler reads at [r1-0xA7C]; an empty circular
    // queue must therefore read as the sentinel pointer, not 0. Observed r1 is
    // 0xA000 in the DR-task context and 0x77E0 in the idle context, giving
    // candidate head/sentinel pairs (0x9F7C/0x9F84) and (0x6D64/0x6D5C).
    if ((A >= 0x00006D50u && A < 0x00006D80u) ||
        (A >= 0x00009F70u && A < 0x00009FA0u)) {
    }
    // Watch the DR task's priority byte (ECB+0x14 == 0xB114). The scheduler
    // branches `cmplwi prio,9 / bgel 0x40B22D40`, so a priority >= 9 avoids the
    // never-populated 0x12E88 table entirely. The DR task reads 0, so finding
    // who is supposed to set this byte identifies the real missing step.
    // Watch the ECB 68K PC slot (ECB+0x1C4 = 0xB2C4, restored to r24 by
    // ECBTOTASK) and the [KDP-0x14] ECB pointer (0x9FEC).
    if (A == 0x0000B2C4u || A == 0x00009FECu) {
        // DR bootstrap: a cold boot's task-switch save (stw r24,0x1C4(r6) at
        // 0x40B238F0) stores an uninitialized r24=0xFFFFFFFF as the 68K PC
        // (the emulator context was never created). Hardware holds the ROM 68K
        // reset vector there; substitute it on the first write so the ECBTOTASK
        // restore yields a live 68K boot PC.
        if (g_DrBootPcSeeded && A == 0x0000B2C4u && V == 0xFFFFFFFFu) {
            V = 0x4080002A;
            Print(L"  DRBOOTPC [B2C4] FFFFFFFF -> 0x4080002A @PC=0x%08x "
                  L"r24=%08x\n",
                  g_PpcContext.Pc, g_PpcContext.Gpr[24]);
        }
        // DR-task sausage dump: when the 68K DR context save stores the 68K PC
        // into ECB+0x1C4 with r6==0xB100 (the DR task ECB), capture the ECB
        // readiness/deadline/links the scheduler will evaluate next, plus the
        // scheduler's current-task slots and the time base for comparison.
    }
    // Continuation-value watch (PPC side): stores of addresses inside the
    // NK trampoline region — the 68K stack gets its bogus RTS target from
    // here (DR-emulator context save/restore), bypassing all 68K watches.
    {
        static UINTN PpcTrampValHits = 0;
        if (PpcTrampValHits < 24 &&
            V >= 0x7F0000u && V < 0x800000u) {
            PpcTrampValHits++;
            Print(L"  PPC-TRAMP-VAL [%08x]<-%08x pc=%08x r1=%08x\n",
                  A, V, g_PpcContext.Pc, g_PpcContext.Gpr[1]);
        }
    }
    // ed.v software-function-slot write watch: catch ANY guest code seeding
    // 0xB800..0x8FF (the DR's software-function pointers), so we can locate
    // the ROM's DR-init that fills them (the B.21 faithful-seeding step).
    // 0xACB8 syscall-dispatch table write watch: the NK's software-function
    // dispatch at 0x40B1AED0 reads its target from here (or the KDP PMDT
    // neighbourhood), and no seeder has been observed in any run so far.
    // Catch ANY write so we can identify the ROM routine that populates it.
    // NanoKernel guard-fill (poison) stores: the emulated handoff marks the
    // low pages holding the live 68K vector table, KDP, emulator-data area,
    // PSA and 68K stack as free pool, so the guest allocator scrubs them
    // with fill patterns mid-execution. Dropping exactly these two pattern
    // words below 64K preserves the guest's own data; freed-block bodies
    // keep stale bytes, which the allocator treats as scratch anyway.
    if ((V == 0x68F168F1u || V == 0xD1E2D1E2u) && A < 0x10000u) {
        return;
    }
    // Watch writes into the KDP PMDT pointer array (KDP+0x78..KDP+0xFF8).
    // Legitimate writers: the one-shot PMDTINJECT probe and early init that
    // seeds slot pointers. Anything else scribbling here corrupts chunk
    // tables mid-walk, so log writer PC + value + old contents.
    if (A >= 0xA078u && A < 0xB000u) {
        static UINTN KdpWriteHits = 0;
        if (KdpWriteHits < 12 && g_PpcContext.Pc != 0x40B1F418u &&
            g_PpcContext.Pc != 0x40B1F41Cu && g_PpcContext.Pc != 0x40B1F420u) {
            KdpWriteHits++;
            Print(L"  KDPWATCH [%08x] <- %08x (old %08x) @PC=0x%08x r1=%08x r27=%08x\n",
                  A, V, CpuRead32(A),
                  g_PpcContext.Pc, g_PpcContext.Gpr[1], g_PpcContext.Gpr[27]);
        }
    }
    // Watch the NK interrupt-controller slot [KDP-0x338] = 0x9CC8. The D0 EXT
    // handler reads the controller base here (`lwz r9,-0x338(r8)`), and the
    // INTCTLSKIP probe found the guest seeds its OWN low-RAM block address
    // (0x81C0, allocator-returned) into this slot, defeating PpcIntCtrlInstall.
    // Find every writer to learn who brands the slot and what the block holds.
    // Watch writes into the NK IC descriptor block in low RAM (0x81C0..0x8220)
    // to see whether the guest ever populates the level-9 dispatch tables
    // (+0x3C/+0x40), priority bound (+0x44) or nesting bound (+0x4C) that the
    // level-9 SCC ISR at 0x40B148E0 reads. All-zero implies the guest expects
    // the emulator (as the device side) to keep these current, not the NK.
    CpuWrite16(A, V >> 16);
    CpuWrite16(A + 2, V);
}
// ---------------------------------------------------------------------------
// NK external-interrupt controller: register reads + KDP slot installation.
// ---------------------------------------------------------------------------
static BOOLEAN
PpcSccHasData (
    VOID
    )
{
    return g_SccRxFifoHead != g_SccRxFifoTail || g_SccRxPending;
}

// Pending-wake mask: bit set for each machine event that is both REAL and
// actually deliverable to the guest right now. Read by the NK give-up stub
// (soft-fn 0x2E) through the interrupt-controller window at +0x50 so the
// guest can return "woken" for genuine work only. Nothing here is a constant
// or a synthesized tick: a bit is set only if the corresponding event is
// queued (SCC input) or has a pending exception that the delivery path will
// actually take. An expired-but-deferred DEC does NOT set a bit, because the
// sell-phase deferral drops it and a wake it cannot service would livelock.
#define PPC_WAKE_SCC_RX   0x00000001u
#define PPC_WAKE_DEC      0x00000002u
#define PPC_WAKE_OTHER    0x00000004u

static UINT32
PpcPendingWakeMask (
    VOID
    )
{
    UINT32 Mask    = 0;
    UINT32 Pending = g_PpcContext.ExceptionPending;

    // SCC receive FIFO holds queued host input; the loop-bottom path raises
    // EXT for this unconditionally, so it is always deliverable.
    if (PpcSccHasData()) {
        Mask |= PPC_WAKE_SCC_RX;
    }
    if (Pending == PPC_EXCEPTION_DECREMENTER) {
        Mask |= PPC_WAKE_DEC;
    } else if (Pending != 0) {
        Mask |= PPC_WAKE_OTHER;
    }
    return Mask;
}

// Return the big-endian 32-bit controller register at byte offset `Off`.
// MMIO reads funnel through PpcDefaultReadByte, so a `lwz` becomes four
// byte reads; this assembles each byte of the register value on demand.
static UINT32
PpcIntCtrlReadReg (
    IN UINT32 Off
    )
{
    UINT32 Base = Off & ~3u;
    UINT32 Kdp  = g_PpcContext.Spr[272];
    switch (Base) {
    case 0x20: return PpcSccHasData() ? 0x00000002u : 0x00000000u; // IntEvents1
    case 0x24: return 0x000000FFu;                                  // IntMask1
    case 0x28: return 0x00000000u;                                  // IntClear1
    case 0x2C: return 0x00000000u;                                  // IntLevels1
    case 0x38: return PpcSccHasData() ? 0x00000002u : 0x00000000u;  // level-9 SCC pending
    case 0x44: return 0x3FFFFFFFu;                                  // priority scan bound
    case 0x4C:                                                      // nesting bound +1
        return (Kdp != 0) ? (CpuRead32(Kdp - 0x1C) + 1u) : 1u;
    case 0x50: return PpcPendingWakeMask();                          // pending wake mask
    default:   return 0u;
    }
}
// Point the NK's interrupt-controller slot [KDP-0x338] at our device window.
// The 0x500 EXT handler reads the controller base with `lwz r9,-0x338(r8)`
// (r8=SPRG0=KDP) and dispatches on level >= 2; `[KDP-0x824]` is a different
// KDP field (0x338 hex == 824 decimal, NOT 0x824 hex). The emulator already
// patches KDP RAM fields at boot (task r1, ECB link at 0x9FFC/0xA658); this
// slot is simply left at 0 by the phases we emulate, so install idempotently
// only when it is still unset.
static VOID
PpcIntCtrlInstall (
    VOID
    )
{
    UINT32 Kdp = g_PpcContext.Spr[272];
    if (Kdp >= 0xA000u && Kdp <= 0xC000u && CpuRead32(Kdp - 0x338) == 0) {
        static UINT32 IntCtlInstallLogs = 0;
        CpuWrite32(Kdp - 0x338, PPC_INT_CTRL_BASE);
        // Only log from a live guest (the loop-bottom EXT raise), not from the
        // host-side device self-test that exercises the same install path.
        if (IntCtlInstallLogs < 6 && g_PpcContext.Pc != 0) {
            IntCtlInstallLogs++;
            Print(L"  INTCTL [KDP-0x338]=0x%08x (PC=0x%08x)\n",
                  PPC_INT_CTRL_BASE, g_PpcContext.Pc);
        }
    } else {
    }
}
// ---------------------------------------------------------------------------
// SCC FIFO + NK external-interrupt controller self-test. Runs on the host as
// part of the aggregate CPU self-test (PpcRunSelfTest): it exercises only the
// queue/level primitives and the KDP-slot install -- no QEMU, no guest code --
// so the interrupt machinery that stays inert during the poll-driven boot is
// under permanent regression test instead of untested.
// ---------------------------------------------------------------------------
static UINT8 g_SccSelfTestRam[0x1200];   // capture for guest 0x9000..0xA1FF

static UINT8
SccSelfTestReadByte (
    IN UINT32 Address
    )
{
    if (Address >= 0x9000u && Address < 0xA200u) {
        return g_SccSelfTestRam[Address - 0x9000u];
    }
    return 0;
}

static VOID
SccSelfTestWriteByte (
    IN UINT32 Address,
    IN UINT8  Value
    )
{
    if (Address >= 0x9000u && Address < 0xA200u) {
        g_SccSelfTestRam[Address - 0x9000u] = Value;
    }
}

static VOID
PpcSccSelfTestCheck (
    IN BOOLEAN Ok,
    IN CHAR16* Name,
    IN OUT UINTN* Passed,
    IN OUT UINTN* Failed
    )
{
    if (Ok) {
        (*Passed)++;
        Print(L"  [PASS] %s\n", Name);
    } else {
        (*Failed)++;
        Print(L"  [FAIL] %s\n", Name);
    }
}

static UINT32
SccSelfTestRead32 (
    IN UINT32 Address
    )
{
    return ((UINT32)SccSelfTestReadByte(Address) << 24) |
           ((UINT32)SccSelfTestReadByte(Address + 1) << 16) |
           ((UINT32)SccSelfTestReadByte(Address + 2) << 8) |
           ((UINT32)SccSelfTestReadByte(Address + 3));
}

VOID
PpcRunSccDeviceSelfTest (
    OUT UINTN* Passed,
    OUT UINTN* Failed
    )
{
    UINTN   SavedHead    = g_SccRxFifoHead;
    UINTN   SavedTail    = g_SccRxFifoTail;
    BOOLEAN SavedPending = g_SccRxPending;
    UINT32  SavedSprg4   = g_PpcContext.Spr[272];
    UINTN   SavedDataLogs   = SccDataReads;
    UINTN   SavedStatusLogs = SccStatusReads;
    UINTN   I;
    UINT8   B;

    *Passed = 0;
    *Failed = 0;
    Print(L"--- SCC + interrupt-controller self-test ---\n");

    // 1. Empty FIFO: no Rx data, status shows only Tx-buffer-empty.
    g_SccRxFifoHead = g_SccRxFifoTail = 0;
    g_SccRxPending  = FALSE;
    PpcSccSelfTestCheck(!PpcSccHasData(),
                        L"SCC FIFO empty -> PpcSccHasData false", Passed, Failed);
    PpcSccSelfTestCheck(PpcIntCtrlReadReg(0x20) == 0u &&
                        PpcIntCtrlReadReg(0x38) == 0u,
                        L"SCC empty -> EVENTS1 + level-9 SCC pending clear", Passed, Failed);
    PpcSccSelfTestCheck(PpcDefaultReadByte(0x20002) == 0x04,
                        L"SCC status, no Rx data -> 0x04 (Tx empty only)", Passed, Failed);
    PpcSccSelfTestCheck(PpcDefaultReadByte(0x20006) == 0x00,
                        L"SCC data read, empty -> 0x00", Passed, Failed);

    // 2. One queued byte: data ready, status bit0 set, the controller reports
    //    the pending SCC level, and the data read returns the byte in order.
    PpcSccPutChar(0x4D);   // 'M'
    PpcSccSelfTestCheck(PpcSccHasData(),
                        L"SCC FIFO non-empty -> has data", Passed, Failed);
    PpcSccSelfTestCheck(PpcIntCtrlReadReg(0x20) == 0x00000002u,
                        L"EVENTS1 bit1 = SCC Rx pending (0x2)", Passed, Failed);
    PpcSccSelfTestCheck(PpcIntCtrlReadReg(0x38) == 0x00000002u,
                        L"level-9 SCC pending = 0x2", Passed, Failed);
    PpcSccSelfTestCheck(
            (((UINT32)PpcDefaultReadByte(PPC_INT_CTRL_BASE + 0x20) << 24) |
             ((UINT32)PpcDefaultReadByte(PPC_INT_CTRL_BASE + 0x21) << 16) |
             ((UINT32)PpcDefaultReadByte(PPC_INT_CTRL_BASE + 0x22) << 8) |
             ((UINT32)PpcDefaultReadByte(PPC_INT_CTRL_BASE + 0x23))) == 0x00000002u,
            L"IntEvents1 MMIO word at +0x20 = 0x00000002", Passed, Failed);
    PpcSccSelfTestCheck(PpcDefaultReadByte(0x20002) == 0x05,
                        L"SCC status, Rx ready -> 0x05", Passed, Failed);
    PpcSccSelfTestCheck(PpcDefaultReadByte(0x20006) == 0x4D,
                        L"SCC data read returns the queued byte", Passed, Failed);
    PpcSccSelfTestCheck(!PpcSccHasData(),
                        L"drain -> FIFO empty again", Passed, Failed);

    // 3. Order preservation + full-ring wrap: 64 puts fill exactly 64 slots,
    //    the 65th is dropped, and draining returns 0..63 in order.
    g_SccRxFifoHead = g_SccRxFifoTail = 0;
    g_SccRxPending  = FALSE;
    for (I = 0; I < sizeof(g_SccRxFifo); I++) {
        PpcSccPutChar((UINT8)I);
    }
    PpcSccSelfTestCheck(PpcSccHasData(),
                        L"64 puts -> FIFO full, data present", Passed, Failed);
    PpcSccPutChar(0xFF);   // overrun: dropped, ring contents preserved
    for (I = 0; I < sizeof(g_SccRxFifo); I++) {
        B = PpcDefaultReadByte(0x20006);
        PpcSccSelfTestCheck(B == (UINT8)I,
                            L"SCC wrap drain order (0..63)", Passed, Failed);
    }
    PpcSccSelfTestCheck(!PpcSccHasData() && PpcDefaultReadByte(0x20002) == 0x04,
                        L"full drain -> FIFO empty, status 0x04", Passed, Failed);

    // 4. Controller register readbacks that do not depend on FIFO state.
    PpcSccSelfTestCheck(PpcIntCtrlReadReg(0x24) == 0x000000FFu,
                        L"IntMask1 = 0xFF", Passed, Failed);
    PpcSccSelfTestCheck(PpcIntCtrlReadReg(0x28) == 0u,
                        L"IntClear1 = 0", Passed, Failed);
    PpcSccSelfTestCheck(PpcIntCtrlReadReg(0x2C) == 0u,
                        L"IntLevels1 = 0", Passed, Failed);
    PpcSccSelfTestCheck(PpcIntCtrlReadReg(0x44) == 0x3FFFFFFFu,
                        L"priority scan bound = 0x3FFFFFFF", Passed, Failed);

    // 5. PpcIntCtrlInstall: point [KDP-0x338] at the controller window,
    //    idempotently, and only while the slot is still unset. Uses a local
    //    capture array (no guest RAM) so the boot state is never touched.
    PpcSetMemoryAccess(SccSelfTestReadByte, SccSelfTestWriteByte);
    g_PpcContext.Spr[272] = 0xA000;
    for (I = 0; I < sizeof(g_SccSelfTestRam); I++) {
        g_SccSelfTestRam[I] = 0;
    }
    g_SccSelfTestRam[0x9FE6 - 0x9000] = 0x12;   // [KDP-0x1C] = 0x00001234 (big-endian word)
    g_SccSelfTestRam[0x9FE7 - 0x9000] = 0x34;
    PpcSccSelfTestCheck(PpcIntCtrlReadReg(0x4C) == 0x1235u,
                        L"nesting bound = [KDP-0x1C]+1", Passed, Failed);
    PpcIntCtrlInstall();
    PpcSccSelfTestCheck(SccSelfTestRead32(0xA000 - 0x338) == PPC_INT_CTRL_BASE,
                        L"PpcIntCtrlInstall -> [KDP-0x338] = controller base", Passed, Failed);
    PpcIntCtrlInstall();
    PpcSccSelfTestCheck(SccSelfTestRead32(0xA000 - 0x338) == PPC_INT_CTRL_BASE,
                        L"PpcIntCtrlInstall idempotent", Passed, Failed);
    {
        // Simulate a pre-seeded slot: install must not overwrite it.
        UINT32 Old = SccSelfTestRead32(0xA000 - 0x338);
        g_SccSelfTestRam[0x9CC8 - 0x9000] = 0xDE;
        g_SccSelfTestRam[0x9CC9 - 0x9000] = 0xAD;
        g_SccSelfTestRam[0x9CCA - 0x9000] = 0xBE;
        g_SccSelfTestRam[0x9CCB - 0x9000] = 0xEF;
        PpcIntCtrlInstall();
        PpcSccSelfTestCheck(SccSelfTestRead32(0xA000 - 0x338) == 0xDEADBEEFu &&
                            Old == PPC_INT_CTRL_BASE,
                            L"PpcIntCtrlInstall preserves a pre-seeded slot", Passed, Failed);
    }
    g_PpcContext.Spr[272] = 0;
    PpcSccSelfTestCheck(PpcIntCtrlReadReg(0x4C) == 1u,
                        L"nesting bound with KDP==0 -> 1", Passed, Failed);
    PpcSetMemoryAccess(NULL, NULL);

    // Restore pristine boot state.
    g_SccRxFifoHead = SavedHead;
    g_SccRxFifoTail = SavedTail;
    g_SccRxPending  = SavedPending;
    g_PpcContext.Spr[272] = SavedSprg4;
    SccDataReads   = SavedDataLogs;
    SccStatusReads = SavedStatusLogs;
    Print(L"--- SCC self-test complete: %d/%d ---\n", *Passed, *Passed + *Failed);
}
// Byte-reversed access (for lwbrx/stwbrx etc.)
static UINT32 CpuRead32Rev (UINT32 A)
{
    return (UINT32)g_ReadByte(A) | ((UINT32)g_ReadByte(A + 1) << 8) |
           ((UINT32)g_ReadByte(A + 2) << 16) | ((UINT32)g_ReadByte(A + 3) << 24);
}
static UINT32 CpuRead16Rev (UINT32 A)
{
    return (UINT32)g_ReadByte(A) | ((UINT32)g_ReadByte(A + 1) << 8);
}
static VOID CpuWrite32Rev (UINT32 A, UINT32 V)
{
    // Same NK dispatch-table watch as CpuWrite32: byte-reversed stores are a
    // distinct code path and would otherwise slip past that watchpoint.
    LowRamCensus(A, V, g_PpcContext.Pc);
    g_WriteByte(A, (UINT8)V); g_WriteByte(A + 1, (UINT8)(V >> 8));
    g_WriteByte(A + 2, (UINT8)(V >> 16)); g_WriteByte(A + 3, (UINT8)(V >> 24));
}
static VOID CpuWrite16Rev (UINT32 A, UINT32 V)
{
    g_WriteByte(A, (UINT8)V); g_WriteByte(A + 1, (UINT8)(V >> 8));
}
// ---------------------------------------------------------------------------
// Condition Register / XER helpers
// ---------------------------------------------------------------------------
static UINT32 EeMtmsrProbed = 0;
VOID
PpcSetCrField (
    IN UINT32 Field,
    IN UINT32 Value
    )
{
    UINT32 Shift = 28 - (Field * 4);
    g_PpcContext.Cr = (g_PpcContext.Cr & ~(0xFUL << Shift)) | ((Value & 0xF) << Shift);
}
UINT32
PpcGetCrField (
    IN UINT32 Field
    )
{
    UINT32 Shift = 28 - (Field * 4);
    return (g_PpcContext.Cr >> Shift) & 0xF;
}
VOID
PpcSetXerCarry (
    IN UINT32 Carry
    )
{
    g_PpcContext.Xer = (g_PpcContext.Xer & ~PPC_XER_CA) | (Carry ? PPC_XER_CA : 0);
}
VOID
PpcSetXerOverflow (
    IN UINT32 Overflow
    )
{
    g_PpcContext.Xer = (g_PpcContext.Xer & ~PPC_XER_OV) | (Overflow ? PPC_XER_OV : 0);
    if (Overflow) {
        g_PpcContext.Xer |= PPC_XER_SO;
    }
}
// Set CR0 from a 32-bit result (Rc=1 record bit)
static VOID
PpcSetCr0FromResult (
    IN UINT32 Result
    )
{
    UINT32 Value;
    if ((INT32)Result < 0) {
        Value = PPC_CR_LT;
    } else if ((INT32)Result > 0) {
        Value = PPC_CR_GT;
    } else {
        Value = PPC_CR_EQ;
    }
    if (g_PpcContext.Xer & PPC_XER_SO) {
        Value |= PPC_CR_SO;
    }
    PpcSetCrField(0, Value);
}
// Perform a signed or unsigned compare of A vs B, storing LT/GT/EQ in field F
static VOID
PpcDoCompare (
    IN UINT32  Field,
    IN UINT32  A,
    IN UINT32  B,
    IN BOOLEAN Signed
    )
{
    UINT32 Value;
    if (Signed) {
        if ((INT32)A < (INT32)B) {
            Value = PPC_CR_LT;
        } else if ((INT32)A > (INT32)B) {
            Value = PPC_CR_GT;
        } else {
            Value = PPC_CR_EQ;
        }
    } else {
        if (A < B) {
            Value = PPC_CR_LT;
        } else if (A > B) {
            Value = PPC_CR_GT;
        } else {
            Value = PPC_CR_EQ;
        }
    }
    if (g_PpcContext.Xer & PPC_XER_SO) {
        Value |= PPC_CR_SO;
    }
    {
        static UINT32 CmpTrace = 0xFFFFFFFFu;
        if (CmpTrace == 0xFFFFFFFFu) CmpTrace = 0u;
        if (CmpTrace < 8u && Field == 0u && A == 0x0Du && B == 0x0Du) {
            CmpTrace++;
            Print(L"  CMPTR[%u] field=%u a=0x%08x b=0x%08x signed=%u value=0x%x "
                  L"pc=0x%08x cr=0x%08x\n",
                  (UINTN)CmpTrace - 1, (UINTN)Field, (UINTN)A, (UINTN)B,
                  (UINTN)Signed, (UINTN)Value, (UINTN)g_PpcContext.Pc,
                  (UINTN)g_PpcContext.Cr);
        }
    }
    PpcSetCrField(Field, Value);
}
// Branch taken helper (BO/BI semantics per the PowerPC ISA)
static BOOLEAN
PpcBranchTaken (
    IN UINT32 Bo,
    IN UINT32 Bi
    )
{
    BOOLEAN CtrOk = TRUE;
    BOOLEAN CrOk = TRUE;
    if ((Bo & 0x04) == 0) {
        // CTR test: decrement, then branch on (CTR == 0) when BO[3] set
        g_PpcContext.Ctr--;
        CtrOk = (Bo & 0x02) ? (g_PpcContext.Ctr == 0) : (g_PpcContext.Ctr != 0);
    }
    if ((Bo & 0x10) == 0) {
        // CR test: branch on the selected condition bit
        UINT32 Bit = (g_PpcContext.Cr >> (31 - Bi)) & 1;
        CrOk = (Bo & 0x08) ? (Bit != 0) : (Bit == 0);
    }
    return CtrOk && CrOk;
}
// Trap condition evaluation (TO field)
static BOOLEAN
PpcTrapCondition (
    IN UINT32 To,
    IN UINT32 A,
    IN UINT32 B
    )
{
    if ((To & 0x10) && ((INT32)A < (INT32)B)) return TRUE;
    if ((To & 0x08) && ((INT32)A > (INT32)B)) return TRUE;
    if ((To & 0x04) && (A == B))              return TRUE;
    if ((To & 0x02) && (A < B))               return TRUE;
    if ((To & 0x01) && (A > B))               return TRUE;
    return FALSE;
}
// ---------------------------------------------------------------------------
// Integer arithmetic helpers
// ---------------------------------------------------------------------------
// result = A + B + Cin; CA/OV optional outputs
static UINT32
PpcDoAdd (
    IN  UINT32  A,
    IN  UINT32  B,
    IN  UINT32  Cin,
    OUT UINT32* CarryOut,
    OUT UINT32* Overflow
    )
{
    UINT64 Sum = (UINT64)A + (UINT64)B + Cin;
    UINT32  R  = (UINT32)Sum;
    if (CarryOut) {
        *CarryOut = (UINT32)(Sum >> 32);
    }
    if (Overflow) {
        // OV = sign(A) == sign(B) and sign(R) != sign(A)
        *Overflow = ((((A ^ B) >> 31) ^ 1) & ((R ^ A) >> 31)) & 1;
    }
    return R;
}
// result = B - A - Cin (borrow in). CarryOut = 1 if a borrow was produced.
static UINT32
PpcDoSub (
    IN  UINT32  A,
    IN  UINT32  B,
    IN  UINT32  Cin,
    OUT UINT32* CarryOut,
    OUT UINT32* Overflow
    )
{
    UINT64 Tmp = (UINT64)A + Cin;
    UINT32 R   = (UINT32)(B - Tmp);
    if (CarryOut) {
        *CarryOut = (Tmp > B) ? 1 : 0;
    }
    if (Overflow) {
        // OV = sign(A) != sign(B) and sign(R) != sign(B)
        *Overflow = ((((A ^ B) >> 31) & ((R ^ B) >> 31))) & 1;
    }
    return R;
}
// Rotate left by a 0..31 count
static UINT32
PpcRotl (
    IN UINT32 Value,
    IN UINT32 Count
    )
{
    Count &= 0x1F;
    if (Count == 0) {
        return Value;
    }
    return (Value << Count) | (Value >> (32 - Count));
}
// Rotate-mask for MB..ME (never empty; MB=ME+1 produces all ones)
static UINT32
PpcRotMask (
    IN UINT32 Mb,
    IN UINT32 Me
    )
{
    UINT32 Mask = 0;
    UINT32 I = Mb;
    for (;;) {
        Mask |= 0x80000000U >> I;
        if (I == Me) {
            break;
        }
        I = (I + 1) & 0x1F;
    }
    return Mask;
}
// Shift right arithmetic with XER[CA] computation
static UINT32
PpcSraw (
    IN  UINT32  Rs,
    IN  UINT32  Count,
    OUT UINT32* Ca
    )
{
    UINT32 N = Count & 0x1F;
    if (Count & 0x20) {
        // All bits shifted out
        if (Rs & 0x80000000) {
            *Ca = (Rs != 0xFFFFFFFF) ? 1 : 0;
            return 0xFFFFFFFF;
        }
        *Ca = 0;
        return 0;
    }
    if (N == 0) {
        *Ca = 0;
        return Rs;
    }
    if (Rs & 0x80000000) {
        UINT32 LowMask = (N == 32) ? 0xFFFFFFFF : (0xFFFFFFFFU >> (32 - N));
        *Ca = (Rs & LowMask) ? 1 : 0;
        return (UINT32)((INT32)Rs >> N);
    }
    *Ca = 0;
    return Rs >> N;
}
// ---------------------------------------------------------------------------
// String (lmw-style) load/store helpers
// ---------------------------------------------------------------------------
static VOID
PpcLoadString (
    IN UINT32 Rt,
    IN UINT32 Ea,
    IN UINT32 Count
    )
{
    UINT32 I, Reg = Rt, Shift = 24;
    if (Count == 0) {
        Count = 32;
    }
    for (I = 0; I < Count; I++) {
        if (Shift == 24) {
            g_PpcContext.Gpr[Reg] = 0;
        }
        g_PpcContext.Gpr[Reg] |= (UINT32)g_ReadByte(Ea + I) << Shift;
        if (Shift == 0) {
            Shift = 24;
            Reg = (Reg + 1) & 31;
        } else {
            Shift -= 8;
        }
    }
}
static VOID
PpcStoreString (
    IN UINT32 Rt,
    IN UINT32 Ea,
    IN UINT32 Count
    )
{
    UINT32 I, Reg = Rt, Shift = 24;
    if (Count == 0) {
        Count = 32;
    }
    for (I = 0; I < Count; I++) {
        g_WriteByte(Ea + I, (UINT8)(g_PpcContext.Gpr[Reg] >> Shift));
        if (Shift == 0) {
            Shift = 24;
            Reg = (Reg + 1) & 31;
        } else {
            Shift -= 8;
        }
    }
}
// ---------------------------------------------------------------------------
// Floating-point helpers
//
// FPRs hold IEEE-754 double bit patterns. Guest memory is big-endian. The C
// arithmetic uses the host's round-to-nearest-even, which matches FPSCR[RN]=0;
// the other rounding modes are honored by the integer-conversion helpers but
// not by the arithmetic ops (documented limitation of the emulator core).
// FPSCR sticky/exception bits are recomputed where cheap; FP exceptions never
// raise traps in the interpreter.
// ---------------------------------------------------------------------------
typedef union {
    UINT64 U;
    double D;
} PPC_FP64;
typedef union {
    UINT32 U;
    float  F;
} PPC_FP32;
static double
PpcFprValue (
    IN UINT8 Reg
    )
{
    PPC_FP64 V;
    V.U = g_PpcContext.Fpr[Reg & 31];
    return V.D;
}
static UINT64
PpcFprBits (
    IN double D
    )
{
    PPC_FP64 V;
    V.D = D;
    return V.U;
}
static double
PpcLoadDouble (
    IN UINT32 Ea
    )
{
    PPC_FP64 V;
    V.U = ((UINT64)g_ReadByte(Ea + 0) << 56) |
          ((UINT64)g_ReadByte(Ea + 1) << 48) |
          ((UINT64)g_ReadByte(Ea + 2) << 40) |
          ((UINT64)g_ReadByte(Ea + 3) << 32) |
          ((UINT64)g_ReadByte(Ea + 4) << 24) |
          ((UINT64)g_ReadByte(Ea + 5) << 16) |
          ((UINT64)g_ReadByte(Ea + 6) << 8)  |
          ((UINT64)g_ReadByte(Ea + 7));
    return V.D;
}
static VOID
PpcStoreDouble (
    IN UINT32 Ea,
    IN double D
    )
{
    PPC_FP64 V;
    V.D = D;
    g_WriteByte(Ea + 0, (UINT8)(V.U >> 56));
    g_WriteByte(Ea + 1, (UINT8)(V.U >> 48));
    g_WriteByte(Ea + 2, (UINT8)(V.U >> 40));
    g_WriteByte(Ea + 3, (UINT8)(V.U >> 32));
    g_WriteByte(Ea + 4, (UINT8)(V.U >> 24));
    g_WriteByte(Ea + 5, (UINT8)(V.U >> 16));
    g_WriteByte(Ea + 6, (UINT8)(V.U >> 8));
    g_WriteByte(Ea + 7, (UINT8)V.U);
}
static float
PpcLoadSingle (
    IN UINT32 Ea
    )
{
    PPC_FP32 V;
    V.U = ((UINT32)g_ReadByte(Ea + 0) << 24) |
          ((UINT32)g_ReadByte(Ea + 1) << 16) |
          ((UINT32)g_ReadByte(Ea + 2) << 8)  |
          ((UINT32)g_ReadByte(Ea + 3));
    return V.F;
}
static VOID
PpcStoreSingle (
    IN UINT32 Ea,
    IN double D
    )
{
    PPC_FP32 V;
    V.F = (float)D;
    g_WriteByte(Ea + 0, (UINT8)(V.U >> 24));
    g_WriteByte(Ea + 1, (UINT8)(V.U >> 16));
    g_WriteByte(Ea + 2, (UINT8)(V.U >> 8));
    g_WriteByte(Ea + 3, (UINT8)V.U);
}
// ---------------------------------------------------------------------------
// AltiVec helpers
// ---------------------------------------------------------------------------
// 64-bit halves of a vector register (V64H = bytes 0-7, V64L = bytes 8-15)
#define V64H(r)  (((UINT64)VBYTE(r, 0) << 56) | ((UINT64)VBYTE(r, 1) << 48) | \
                  ((UINT64)VBYTE(r, 2) << 40) | ((UINT64)VBYTE(r, 3) << 32) | \
                  ((UINT64)VBYTE(r, 4) << 24) | ((UINT64)VBYTE(r, 5) << 16) | \
                  ((UINT64)VBYTE(r, 6) << 8)  | (UINT64)VBYTE(r, 7))
#define V64L(r)  (((UINT64)VBYTE(r, 8) << 56) | ((UINT64)VBYTE(r, 9) << 48) | \
                  ((UINT64)VBYTE(r, 10) << 40) | ((UINT64)VBYTE(r, 11) << 32) | \
                  ((UINT64)VBYTE(r, 12) << 24) | ((UINT64)VBYTE(r, 13) << 16) | \
                  ((UINT64)VBYTE(r, 14) << 8)  | (UINT64)VBYTE(r, 15))
#define V64_SET_H(r, v) do { \
    VBYTE(r, 0) = (UINT8)((UINT64)(v) >> 56); VBYTE(r, 1) = (UINT8)((UINT64)(v) >> 48); \
    VBYTE(r, 2) = (UINT8)((UINT64)(v) >> 40); VBYTE(r, 3) = (UINT8)((UINT64)(v) >> 32); \
    VBYTE(r, 4) = (UINT8)((UINT64)(v) >> 24); VBYTE(r, 5) = (UINT8)((UINT64)(v) >> 16); \
    VBYTE(r, 6) = (UINT8)((UINT64)(v) >> 8);  VBYTE(r, 7) = (UINT8)(UINT64)(v); \
} while (0)
#define V64_SET_L(r, v) do { \
    VBYTE(r, 8) = (UINT8)((UINT64)(v) >> 56); VBYTE(r, 9) = (UINT8)((UINT64)(v) >> 48); \
    VBYTE(r, 10) = (UINT8)((UINT64)(v) >> 40); VBYTE(r, 11) = (UINT8)((UINT64)(v) >> 32); \
    VBYTE(r, 12) = (UINT8)((UINT64)(v) >> 24); VBYTE(r, 13) = (UINT8)((UINT64)(v) >> 16); \
    VBYTE(r, 14) = (UINT8)((UINT64)(v) >> 8);  VBYTE(r, 15) = (UINT8)(UINT64)(v); \
} while (0)
static UINT8 PpcSatS8 (INT32 V) { if (V > 127) return 0x7F; if (V < -128) return 0x80; return (UINT8)V; }
static UINT8 PpcSatU8 (INT32 V) { if (V > 0xFF) return 0xFF; if (V < 0) return 0; return (UINT8)V; }
static UINT16 PpcSatS16 (INT32 V) { if (V > 0x7FFF) return 0x7FFF; if (V < -0x8000) return 0x8000; return (UINT16)V; }
static UINT16 PpcSatU16 (INT32 V) { if (V > 0xFFFF) return 0xFFFF; if (V < 0) return 0; return (UINT16)V; }
static UINT32 PpcSatS32 (INT64 V) { if (V > 0x7FFFFFFFLL) return 0x7FFFFFFF; if (V < -0x80000000LL) return 0x80000000; return (UINT32)V; }
static UINT32 PpcSatU32 (INT64 V) { if (V > 0xFFFFFFFFLL) return 0xFFFFFFFF; if (V < 0) return 0; return (UINT32)V; }
// Minimal freestanding libm shim. clang lowers __builtin_truncf/floorf/ceilf/
// rintf/expf/logf to these libcall symbols, and no CRT math library is linked
// into the UEFI image.
float truncf (float X)
{
    PPC_FP32 U;
    U.F = X;
    UINT32 E = (U.U >> 23) & 0xFF;
    if (E < 150) {
        UINT32 Drop = 150 - E;
        if (Drop >= 24) {
            U.U &= 0x80000000;                  // |X| < 1 -> signed zero
        } else {
            U.U &= ~((1U << Drop) - 1);
        }
    }
    return U.F;
}
float floorf (float X)
{
    float T = truncf (X);
    if (X < T) T -= 1.0f;
    return T;
}
float ceilf (float X)
{
    float T = truncf (X);
    if (X > T) T += 1.0f;
    return T;
}
float rintf (float X)
{
    if (X >= 0x1.0p23f || X <= -0x1.0p23f) {
        return X;                               // already integral
    }
    float T = X + 0x1.8p23f;                    // 1.5 * 2^23
    return T - 0x1.8p23f;
}
float expf (float X)
{
    // exp(X) = 2^(X * log2(e)). Range-reduce into integer part plus a
    // fraction in [-0.5, 0.5] and evaluate 2^f with a Taylor series.
    float Y = X * 1.4426950408889634f;          // X * log2(e)
    float N = rintf (Y);
    float F = Y - N;
    float T = F * 0.6931471805599453f;          // F * ln2
    float R = 1.0f + T * (1.0f + T * (0.5f + T * (0.1666666667f + T * (0.0416666667f + T * 0.0083333333f))));
    PPC_FP32 U;
    U.F = R;
    INT32 Exp = (INT32)N + (INT32)((U.U >> 23) & 0xFF);
    if (Exp > 254) {
        U.U = 0x7F800000;                       // overflow -> +inf
    } else if (Exp < 1) {
        U.U = 0;                                // underflow -> 0
    } else {
        U.U = (U.U & 0x807FFFFF) | ((UINT32)Exp << 23);
    }
    return U.F;
}
float logf (float X)
{
    if (X <= 0.0f) {
        return -3.402823466e38f;                // not meaningful; keep finite
    }
    PPC_FP32 U;
    U.F = X;
    INT32 E = (INT32)((U.U >> 23) & 0xFF) - 127;
    U.U = (U.U & 0x807FFFFF) | 0x3F800000;      // mantissa in [1, 2)
    float M = U.F;
    float Z = (M - 1.0f) / (M + 1.0f);
    float Z2 = Z * Z;
    // log(M) = 2*Z*(1 + Z2/3 + Z2^2/5 + Z2^3/7)
    float L = 2.0f * Z * (1.0f + Z2 * (0.3333333333f + Z2 * (0.2f + Z2 * 0.1428571429f)));
    // log2(X) = E + log2(M); log2(M) = L * log2(e)
    float L2 = (float)E + L * 1.4426950408889634f;
    return L2 * 0.6931471805599453f;
}
// Single-precision lane access for the vector float ops
static float PpcVecF (UINT8 R, UINT8 I) { PPC_FP32 V; V.U = VWD(R, I); return V.F; }
static VOID  PpcVecFS (UINT8 R, UINT8 I, float F) { PPC_FP32 V; V.F = F; VWD_SET(R, I, V.U); }
static UINT32
PpcVecCvtToS32 (
    IN float F
    )
{
    if (F != F) {
        return 0;
    }
    if (F >= 2147483648.0f) {
        return 0x7FFFFFFF;
    }
    if (F < -2147483648.0f) {
        return 0x80000000;
    }
    return (UINT32)(INT32)__builtin_truncf(F);
}
static UINT32
PpcVecCvtToU32 (
    IN float F
    )
{
    if (F != F) {
        return 0;
    }
    if (F >= 4294967296.0f) {
        return 0xFFFFFFFF;
    }
    if (F <= -1.0f) {
        return 0;
    }
    return (UINT32)__builtin_truncf(F);
}
// Update CR6 from a vector compare: EQ when all lanes matched, GT when some
// but not all matched, LT when any lane was unordered (FP compares only).
static VOID
PpcVecSetCr6 (
    IN BOOLEAN AllTrue,
    IN BOOLEAN AnyTrue,
    IN BOOLEAN AnyNaN
    )
{
    UINT32 Value = 0;
    if (AnyNaN) {
        Value |= PPC_CR_LT;
    } else if (AllTrue) {
        Value |= PPC_CR_EQ;
    } else if (AnyTrue) {
        Value |= PPC_CR_GT;
    }
    PpcSetCrField(6, Value);
}
// Execute an AltiVec opcode-4 (VX/VA-form) instruction.
static EFI_STATUS
PpcExecuteVectorOp (
    IN UINT32 w
    )
{
    UINT32 Vbit = VV(w);
    UINT32 Tail = VTAIL(w);
    UINT32 X5   = VX5(w);
    UINT32 Vd   = VD(w);
    UINT32 Va   = VA(w);
    UINT32 Vb   = VB(w);
    UINT32 Vc   = VC(w);
    UINT32 I;
    // VA-form ops: the FRC field carries the third source register or a shift.
    // All are distinguished by the V bit plus the 5-bit tail alone.
    if (Vbit) {
        switch (Tail) {
        case 0x00:  // vmhaddshs vD, vA, vB, vC: sat((vA*vB + vC) >> 1)
            for (I = 0; I < 8; I++) {
                INT32 T = (INT32)(INT16)VHW(Va, I) * (INT32)(INT16)VHW(Vb, I) +
                          (INT32)(INT16)VHW(Vc, I);
                VHW_SET(Vd, I, PpcSatS16(T >> 1));
            }
            return EFI_SUCCESS;
        case 0x01:  // vmhraddshs: sat((vA*vB + vC + 0x4000) >> 15)
            for (I = 0; I < 8; I++) {
                INT32 T = (INT32)(INT16)VHW(Va, I) * (INT32)(INT16)VHW(Vb, I) +
                          (INT32)(INT16)VHW(Vc, I) + 0x4000;
                VHW_SET(Vd, I, PpcSatS16(T >> 15));
            }
            return EFI_SUCCESS;
        case 0x02:  // vmladduhm: sat16(vA*vB + vC), unsigned halfwords
            for (I = 0; I < 8; I++) {
                UINT32 T = (UINT32)VHW(Va, I) * VHW(Vb, I) + VHW(Vc, I);
                VHW_SET(Vd, I, PpcSatU16((INT32)T));
            }
            return EFI_SUCCESS;
        case 0x04:  // vmsumubm
            for (I = 0; I < 4; I++) {
                INT64 T = (UINT32)VWD(Vc, I);
                UINTN J;
                for (J = 0; J < 4; J++) {
                    T += (UINT32)VBYTE(Va, I * 4 + J) * VBYTE(Vb, I * 4 + J);
                }
                VWD_SET(Vd, I, PpcSatU32(T));
            }
            return EFI_SUCCESS;
        case 0x05:  // vmsummbm
            for (I = 0; I < 4; I++) {
                INT64 T = (INT32)(UINT32)VWD(Vc, I);
                UINTN J;
                for (J = 0; J < 4; J++) {
                    T += (INT32)(INT8)VBYTE(Va, I * 4 + J) * (INT32)(INT8)VBYTE(Vb, I * 4 + J);
                }
                VWD_SET(Vd, I, PpcSatS32(T));
            }
            return EFI_SUCCESS;
        case 0x06:  // vmsumuhm
            for (I = 0; I < 4; I++) {
                INT64 T = (UINT32)VWD(Vc, I);
                UINTN J;
                for (J = 0; J < 4; J++) {
                    T += (UINT32)VHW(Va, I * 2 + J) * VHW(Vb, I * 2 + J);
                }
                VWD_SET(Vd, I, PpcSatU32(T));
            }
            return EFI_SUCCESS;
        case 0x07:  // vmsumuhs
            {
                INT64 T = 0;
                for (I = 0; I < 4; I++) {
                    T += (UINT32)VHW(Va, I) * VHW(Vb, I);
                }
                VWD_SET(Vd, 0, PpcSatU32(T));
                VWD_SET(Vd, 1, VWD(Vc, 0));
                VWD_SET(Vd, 2, VWD(Vc, 1));
                VWD_SET(Vd, 3, VWD(Vc, 2));
            }
            return EFI_SUCCESS;
        case 0x08:  // vmsumshm
            for (I = 0; I < 4; I++) {
                INT64 T = (INT32)(UINT32)VWD(Vc, I);
                UINTN J;
                for (J = 0; J < 4; J++) {
                    T += (INT32)(INT16)VHW(Va, I * 2 + J) * (INT32)(INT16)VHW(Vb, I * 2 + J);
                }
                VWD_SET(Vd, I, PpcSatS32(T));
            }
            return EFI_SUCCESS;
        case 0x09:  // vmsumshs
            {
                INT64 T = 0;
                for (I = 0; I < 4; I++) {
                    T += (INT32)(INT16)VHW(Va, I) * (INT32)(INT16)VHW(Vb, I);
                }
                VWD_SET(Vd, 0, PpcSatS32(T));
                VWD_SET(Vd, 1, VWD(Vc, 0));
                VWD_SET(Vd, 2, VWD(Vc, 1));
                VWD_SET(Vd, 3, VWD(Vc, 2));
            }
            return EFI_SUCCESS;
        case 0x0A:  // vsel vD, vA, vB, vC: (vC & vA) | (~vC & vB)
            for (I = 0; I < 16; I++) {
                VBYTE(Vd, I) = (VBYTE(Vc, I) & VBYTE(Va, I)) |
                               (~VBYTE(Vc, I) & VBYTE(Vb, I));
            }
            return EFI_SUCCESS;
        case 0x0B:  // vperm vD, vA, vB, vC
            for (I = 0; I < 16; I++) {
                UINT8 Idx = VBYTE(Vc, I) & 0x0F;
                UINT8 Src = (VBYTE(Vc, I) & 0x10) ? Vb : Va;
                VBYTE(Vd, I) = VBYTE(Src, Idx);
            }
            return EFI_SUCCESS;
        case 0x0C:  // vsldoi vD, vA, vB, SHB
            {
                UINT8 Tmp[32];
                UINT32 Sh = X5 & 0x0F;
                for (I = 0; I < 16; I++) {
                    Tmp[I] = VBYTE(Va, I);
                    Tmp[I + 16] = VBYTE(Vb, I);
                }
                for (I = 0; I < 16; I++) {
                    VBYTE(Vd, I) = Tmp[Sh + I];
                }
            }
            return EFI_SUCCESS;
        case 0x0D:  // vpermxor vD, vA, vB, vC: (vA ^ vB) permuted by vC
            for (I = 0; I < 16; I++) {
                UINT8 Idx = VBYTE(Vc, I) & 0x0F;
                VBYTE(Vd, I) = VBYTE(Va, Idx) ^ VBYTE(Vb, Idx);
            }
            return EFI_SUCCESS;
        case 0x0E:  // vmaddfp vD, vA, vC, vB: vD = vA*vC + vB
            for (I = 0; I < 4; I++) {
                PpcVecFS(Vd, I, PpcVecF(Va, I) * PpcVecF(Vc, I) + PpcVecF(Vb, I));
            }
            return EFI_SUCCESS;
        case 0x0F:  // vnmsubfp vD, vA, vC, vB: vD = -(vA*vC - vB)
            for (I = 0; I < 4; I++) {
                PpcVecFS(Vd, I, PpcVecF(Vb, I) - PpcVecF(Va, I) * PpcVecF(Vc, I));
            }
            return EFI_SUCCESS;
        case 0x1B:  // vpermr vD, vA, vB, vC (reverse of vperm: bit-0x10 selects vA)
            for (I = 0; I < 16; I++) {
                UINT8 Idx = VBYTE(Vc, I) & 0x0F;
                UINT8 Src = (VBYTE(Vc, I) & 0x10) ? Va : Vb;
                VBYTE(Vd, I) = VBYTE(Src, Idx);
            }
            return EFI_SUCCESS;
        case 0x1C:  // vaddeuqm vD, vA, vB, vC (carry in/out in vC[127])
        case 0x1D:  // vaddecuq
        case 0x1E:  // vsubeuqm
        case 0x1F:  // vsubecuq
            {
                UINT64 AHi = V64H(Va), ALo = V64L(Va);
                UINT64 BHi = V64H(Vb), BLo = V64L(Vb);
                UINT32 Cin = VBYTE(Vc, 15) & 1;
                UINT64 RLo, RHi, Cout;
                if (Tail == 0x1E || Tail == 0x1F) {
                    UINT64 TLo = BLo + Cin;
                    UINT32 Borrow1 = (ALo < TLo) ? 1 : 0;
                    RLo = ALo - TLo;
                    UINT64 THi = BHi + Borrow1;
                    UINT32 Borrow2 = (AHi < THi) ? 1 : 0;
                    RHi = AHi - THi;
                    Cout = Borrow2;
                } else {
                    UINT64 TLo = ALo + BLo + Cin;
                    UINT32 Carry1 = (TLo < ALo) ? 1 : 0;
                    RLo = TLo;
                    UINT64 THi = AHi + BHi + Carry1;
                    UINT32 Carry2 = (THi < AHi) ? 1 : 0;
                    RHi = THi;
                    Cout = Carry2;
                }
                V64_SET_H(Vd, RHi);
                V64_SET_L(Vd, RLo);
                for (I = 0; I < 15; I++) {
                    VBYTE(Vc, I) = 0;
                }
                VBYTE(Vc, 15) = (UINT8)Cout;
            }
            return EFI_SUCCESS;
        default:
            return EFI_UNSUPPORTED;
        }
    }
    // V=0: fixed sub-opcode in X5 plus the tail.
    switch (Tail) {
    case 0x00:  // integer add/sub family
        switch (X5) {
        case 0x00:  // vaddubm
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = VBYTE(Va, I) + VBYTE(Vb, I);
            return EFI_SUCCESS;
        case 0x01:  // vadduhm
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, VHW(Va, I) + VHW(Vb, I));
            return EFI_SUCCESS;
        case 0x02:  // vadduwm
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, VWD(Va, I) + VWD(Vb, I));
            return EFI_SUCCESS;
        case 0x03:  // vaddudm
            V64_SET_H(Vd, V64H(Va) + V64H(Vb));
            V64_SET_L(Vd, V64L(Va) + V64L(Vb));
            return EFI_SUCCESS;
        case 0x04:  // vadduqm (128-bit)
            {
                UINT64 Lo = V64L(Va) + V64L(Vb);
                V64_SET_L(Vd, Lo);
                V64_SET_H(Vd, V64H(Va) + V64H(Vb) + (Lo < V64L(Va) ? 1 : 0));
            }
            return EFI_SUCCESS;
        case 0x05:  // vaddcuq (carry out)
            {
                UINT64 Lo = V64L(Va) + V64L(Vb);
                UINT64 Hi = V64H(Va) + V64H(Vb) + (Lo < V64L(Va) ? 1 : 0);
                for (I = 0; I < 15; I++) VBYTE(Vd, I) = 0;
                VBYTE(Vd, 15) = (Hi < V64H(Va)) ? 1 : 0;
            }
            return EFI_SUCCESS;
        case 0x06:  // vaddcuw
            for (I = 0; I < 4; I++) {
                UINT64 T = (UINT64)VWD(Va, I) + VWD(Vb, I);
                for (UINTN J = 0; J < 3; J++) VBYTE(Vd, I * 4 + J) = 0;
                VBYTE(Vd, I * 4 + 3) = (T >> 32) ? 1 : 0;
            }
            return EFI_SUCCESS;
        case 0x08:  // vaddubs
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = PpcSatU8(VBYTE(Va, I) + VBYTE(Vb, I));
            return EFI_SUCCESS;
        case 0x09:  // vadduhs
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, PpcSatU16((INT32)VHW(Va, I) + VHW(Vb, I)));
            return EFI_SUCCESS;
        case 0x0A:  // vadduws
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, PpcSatU32((INT64)VWD(Va, I) + VWD(Vb, I)));
            return EFI_SUCCESS;
        case 0x0C:  // vaddsbs
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = PpcSatS8((INT32)(INT8)VBYTE(Va, I) + (INT8)VBYTE(Vb, I));
            return EFI_SUCCESS;
        case 0x0D:  // vaddshs
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, PpcSatS16((INT32)(INT16)VHW(Va, I) + (INT16)VHW(Vb, I)));
            return EFI_SUCCESS;
        case 0x0E:  // vaddsws
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, PpcSatS32((INT64)(INT32)VWD(Va, I) + (INT32)VWD(Vb, I)));
            return EFI_SUCCESS;
        case 0x10:  // vsububm
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = VBYTE(Va, I) - VBYTE(Vb, I);
            return EFI_SUCCESS;
        case 0x11:  // vsubuhm
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, VHW(Va, I) - VHW(Vb, I));
            return EFI_SUCCESS;
        case 0x12:  // vsubuwm
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, VWD(Va, I) - VWD(Vb, I));
            return EFI_SUCCESS;
        case 0x13:  // vsubudm
            V64_SET_H(Vd, V64H(Va) - V64H(Vb));
            V64_SET_L(Vd, V64L(Va) - V64L(Vb));
            return EFI_SUCCESS;
        case 0x14:  // vsubuqm (128-bit)
            {
                UINT64 Lo = V64L(Va) - V64L(Vb);
                UINT64 Borrow = (V64L(Va) < V64L(Vb)) ? 1 : 0;
                V64_SET_L(Vd, Lo);
                V64_SET_H(Vd, V64H(Va) - V64H(Vb) - Borrow);
            }
            return EFI_SUCCESS;
        case 0x15:  // vsubcuq (borrow out)
            {
                for (I = 0; I < 15; I++) VBYTE(Vd, I) = 0;
                VBYTE(Vd, 15) = (V64H(Va) < V64H(Vb) || (V64L(Va) < V64L(Vb))) ? 1 : 0;
            }
            return EFI_SUCCESS;
        case 0x18:  // vsububs
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = PpcSatU8((INT32)VBYTE(Va, I) - VBYTE(Vb, I));
            return EFI_SUCCESS;
        case 0x19:  // vsubuhs
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, PpcSatU16((INT32)VHW(Va, I) - VHW(Vb, I)));
            return EFI_SUCCESS;
        case 0x1A:  // vsubuws
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, PpcSatU32((INT64)(INT32)VWD(Va, I) - (INT32)VWD(Vb, I)));
            return EFI_SUCCESS;
        case 0x1C:  // vsubsbs
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = PpcSatS8((INT32)(INT8)VBYTE(Va, I) - (INT8)VBYTE(Vb, I));
            return EFI_SUCCESS;
        case 0x1D:  // vsubshs
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, PpcSatS16((INT32)(INT16)VHW(Va, I) - (INT16)VHW(Vb, I)));
            return EFI_SUCCESS;
        case 0x1E:  // vsubsws
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, PpcSatS32((INT64)(INT32)VWD(Va, I) - (INT32)VWD(Vb, I)));
            return EFI_SUCCESS;
        default:
            return EFI_UNSUPPORTED;
        }
    case 0x01:  // vmul10* / BCD (decimal floating point) - not needed for boot
        return EFI_UNSUPPORTED;
    case 0x02:  // max / min / average / count-leading-zeros
        switch (X5) {
        case 0x00:  // vmaxub
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = VBYTE(Va, I) > VBYTE(Vb, I) ? VBYTE(Va, I) : VBYTE(Vb, I);
            return EFI_SUCCESS;
        case 0x01:  // vmaxuh
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, VHW(Va, I) > VHW(Vb, I) ? VHW(Va, I) : VHW(Vb, I));
            return EFI_SUCCESS;
        case 0x02:  // vmaxuw
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, VWD(Va, I) > VWD(Vb, I) ? VWD(Va, I) : VWD(Vb, I));
            return EFI_SUCCESS;
        case 0x03:  // vmaxud
            V64_SET_H(Vd, V64H(Va) > V64H(Vb) ? V64H(Va) : V64H(Vb));
            V64_SET_L(Vd, V64L(Va) > V64L(Vb) ? V64L(Va) : V64L(Vb));
            return EFI_SUCCESS;
        case 0x04:  // vmaxsb
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = (INT8)VBYTE(Va, I) > (INT8)VBYTE(Vb, I) ? VBYTE(Va, I) : VBYTE(Vb, I);
            return EFI_SUCCESS;
        case 0x05:  // vmaxsh
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, (INT16)VHW(Va, I) > (INT16)VHW(Vb, I) ? VHW(Va, I) : VHW(Vb, I));
            return EFI_SUCCESS;
        case 0x06:  // vmaxsw
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, (INT32)VWD(Va, I) > (INT32)VWD(Vb, I) ? VWD(Va, I) : VWD(Vb, I));
            return EFI_SUCCESS;
        case 0x08:  // vminub
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = VBYTE(Va, I) < VBYTE(Vb, I) ? VBYTE(Va, I) : VBYTE(Vb, I);
            return EFI_SUCCESS;
        case 0x09:  // vminuh
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, VHW(Va, I) < VHW(Vb, I) ? VHW(Va, I) : VHW(Vb, I));
            return EFI_SUCCESS;
        case 0x0A:  // vminuw
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, VWD(Va, I) < VWD(Vb, I) ? VWD(Va, I) : VWD(Vb, I));
            return EFI_SUCCESS;
        case 0x0C:  // vminsb
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = (INT8)VBYTE(Va, I) < (INT8)VBYTE(Vb, I) ? VBYTE(Va, I) : VBYTE(Vb, I);
            return EFI_SUCCESS;
        case 0x0D:  // vminsh
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, (INT16)VHW(Va, I) < (INT16)VHW(Vb, I) ? VHW(Va, I) : VHW(Vb, I));
            return EFI_SUCCESS;
        case 0x0E:  // vminsw
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, (INT32)VWD(Va, I) < (INT32)VWD(Vb, I) ? VWD(Va, I) : VWD(Vb, I));
            return EFI_SUCCESS;
        case 0x10:  // vavgub
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = (VBYTE(Va, I) + VBYTE(Vb, I) + 1) >> 1;
            return EFI_SUCCESS;
        case 0x11:  // vavguh
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, (VHW(Va, I) + VHW(Vb, I) + 1) >> 1);
            return EFI_SUCCESS;
        case 0x14:  // vavgsb
            for (I = 0; I < 16; I++) {
                INT32 S = (INT32)(INT8)VBYTE(Va, I) + (INT8)VBYTE(Vb, I) + 1;
                VBYTE(Vd, I) = (UINT8)(S >> 1);
            }
            return EFI_SUCCESS;
        case 0x15:  // vavgsh
            for (I = 0; I < 8; I++) {
                INT32 S = (INT32)(INT16)VHW(Va, I) + (INT16)VHW(Vb, I) + 1;
                VHW_SET(Vd, I, (UINT16)(S >> 1));
            }
            return EFI_SUCCESS;
        case 0x1C:  // vclzb
            for (I = 0; I < 16; I++) {
                UINT8 B = VBYTE(Vb, I), N = 0;
                while ((B & 0x80) == 0 && N < 8) { B <<= 1; N++; }
                VBYTE(Vd, I) = N;
            }
            return EFI_SUCCESS;
        case 0x1D:  // vclzh
            for (I = 0; I < 8; I++) {
                UINT32 H = VHW(Vb, I), N = 0;
                while ((H & 0x8000) == 0 && N < 16) { H <<= 1; N++; }
                VHW_SET(Vd, I, N);
            }
            return EFI_SUCCESS;
        case 0x1E:  // vclzw
            for (I = 0; I < 4; I++) {
                UINT32 W = VWD(Vb, I), N = 0;
                while ((W & 0x80000000) == 0 && N < 32) { W <<= 1; N++; }
                VWD_SET(Vd, I, N);
            }
            return EFI_SUCCESS;
        case 0x18:  // vextsb2d: sign-extend each byte to a doubleword
            for (I = 0; I < 8; I++) {
                INT64 S = (INT8)VBYTE(Vb, I);
                VBYTE(Vd, 8 * I + 0) = (UINT8)(S >> 56);
                VBYTE(Vd, 8 * I + 1) = (UINT8)(S >> 48);
                VBYTE(Vd, 8 * I + 2) = (UINT8)(S >> 40);
                VBYTE(Vd, 8 * I + 3) = (UINT8)(S >> 32);
                VBYTE(Vd, 8 * I + 4) = (UINT8)(S >> 24);
                VBYTE(Vd, 8 * I + 5) = (UINT8)(S >> 16);
                VBYTE(Vd, 8 * I + 6) = (UINT8)(S >> 8);
                VBYTE(Vd, 8 * I + 7) = (UINT8)S;
            }
            return EFI_SUCCESS;
        default:
            return EFI_UNSUPPORTED;
        }
    case 0x03:  // vabsdub / vabsduh
        if (X5 == 0x10) {
            for (I = 0; I < 16; I++) {
                INT32 S = (INT8)VBYTE(Va, I) - (INT8)VBYTE(Vb, I);
                VBYTE(Vd, I) = (UINT8)(S < 0 ? -S : S);
            }
            return EFI_SUCCESS;
        }
        if (X5 == 0x11) {
            for (I = 0; I < 8; I++) {
                INT32 S = (INT16)VHW(Va, I) - (INT16)VHW(Vb, I);
                VHW_SET(Vd, I, (UINT16)(S < 0 ? -S : S));
            }
            return EFI_SUCCESS;
        }
        return EFI_UNSUPPORTED;
    case 0x04:  // rotate / shift / logical / mfvscr / mtvscr
        switch (X5) {
        case 0x00:  // vrlb
            for (I = 0; I < 16; I++) {
                UINT32 N = VBYTE(Vb, I) & 7;
                UINT8 B = VBYTE(Va, I);
                VBYTE(Vd, I) = N ? (UINT8)((B << N) | (B >> (8 - N))) : B;
            }
            return EFI_SUCCESS;
        case 0x01:  // vrlh
            for (I = 0; I < 8; I++) {
                UINT32 N = VHW(Vb, I) & 15;
                UINT32 H = VHW(Va, I);
                VHW_SET(Vd, I, N ? (UINT16)((H << N) | (H >> (16 - N))) : (UINT16)H);
            }
            return EFI_SUCCESS;
        case 0x02:  // vrlw
            for (I = 0; I < 4; I++) {
                UINT32 N = VWD(Vb, I) & 31;
                UINT32 W = VWD(Va, I);
                VWD_SET(Vd, I, N ? (W << N) | (W >> (32 - N)) : W);
            }
            return EFI_SUCCESS;
        case 0x04:  // vslb
            for (I = 0; I < 16; I++) {
                UINT32 N = VBYTE(Vb, I) & 7;
                VBYTE(Vd, I) = N ? (UINT8)(VBYTE(Va, I) << N) : VBYTE(Va, I);
            }
            return EFI_SUCCESS;
        case 0x05:  // vslh
            for (I = 0; I < 8; I++) {
                UINT32 N = VHW(Vb, I) & 15;
                VHW_SET(Vd, I, N ? (UINT16)(VHW(Va, I) << N) : (UINT16)VHW(Va, I));
            }
            return EFI_SUCCESS;
        case 0x06:  // vslw
            for (I = 0; I < 4; I++) {
                UINT32 N = VWD(Vb, I) & 31;
                VWD_SET(Vd, I, N ? VWD(Va, I) << N : VWD(Va, I));
            }
            return EFI_SUCCESS;
        case 0x08:  // vsrb
            for (I = 0; I < 16; I++) {
                UINT32 N = VBYTE(Vb, I) & 7;
                VBYTE(Vd, I) = N ? (UINT8)(VBYTE(Va, I) >> N) : VBYTE(Va, I);
            }
            return EFI_SUCCESS;
        case 0x09:  // vsrh
            for (I = 0; I < 8; I++) {
                UINT32 N = VHW(Vb, I) & 15;
                VHW_SET(Vd, I, N ? (UINT16)(VHW(Va, I) >> N) : (UINT16)VHW(Va, I));
            }
            return EFI_SUCCESS;
        case 0x0A:  // vsrw
            for (I = 0; I < 4; I++) {
                UINT32 N = VWD(Vb, I) & 31;
                VWD_SET(Vd, I, N ? VWD(Va, I) >> N : VWD(Va, I));
            }
            return EFI_SUCCESS;
        case 0x0C:  // vsrab
            for (I = 0; I < 16; I++) {
                UINT32 N = VBYTE(Vb, I) & 7;
                VBYTE(Vd, I) = (UINT8)((INT8)VBYTE(Va, I) >> N);
            }
            return EFI_SUCCESS;
        case 0x0D:  // vsrah
            for (I = 0; I < 8; I++) {
                UINT32 N = VHW(Vb, I) & 15;
                VHW_SET(Vd, I, (UINT16)((INT16)VHW(Va, I) >> N));
            }
            return EFI_SUCCESS;
        case 0x0E:  // vsraw
            for (I = 0; I < 4; I++) {
                UINT32 N = VWD(Vb, I) & 31;
                VWD_SET(Vd, I, (UINT32)((INT32)VWD(Va, I) >> N));
            }
            return EFI_SUCCESS;
        case 0x0F:  // vsrad: arithmetic shift each doubleword
            {
                UINT32 N0 = V64H(Vb) & 63, N1 = V64L(Vb) & 63;
                V64_SET_H(Vd, (UINT64)((INT64)V64H(Va) >> N0));
                V64_SET_L(Vd, (UINT64)((INT64)V64L(Va) >> N1));
            }
            return EFI_SUCCESS;
        case 0x1B:  // vsrd: logical shift each doubleword
            {
                UINT32 N0 = V64H(Vb) & 63, N1 = V64L(Vb) & 63;
                V64_SET_H(Vd, V64H(Va) >> N0);
                V64_SET_L(Vd, V64L(Va) >> N1);
            }
            return EFI_SUCCESS;
        case 0x1C:  // vsrv: per-byte variable shift right
            for (I = 0; I < 16; I++) {
                UINT32 N = VBYTE(Vb, I) & 7;
                VBYTE(Vd, I) = (UINT8)(VBYTE(Va, I) >> N);
            }
            return EFI_SUCCESS;
        case 0x1D:  // vslv: per-byte variable shift left
            for (I = 0; I < 16; I++) {
                UINT32 N = VBYTE(Vb, I) & 7;
                VBYTE(Vd, I) = (UINT8)(VBYTE(Va, I) << N);
            }
            return EFI_SUCCESS;
        case 0x10:  // vand
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = VBYTE(Va, I) & VBYTE(Vb, I);
            return EFI_SUCCESS;
        case 0x11:  // vandc
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = VBYTE(Va, I) & ~VBYTE(Vb, I);
            return EFI_SUCCESS;
        case 0x12:  // vor / vmr
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = VBYTE(Va, I) | VBYTE(Vb, I);
            return EFI_SUCCESS;
        case 0x13:  // vxor
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = VBYTE(Va, I) ^ VBYTE(Vb, I);
            return EFI_SUCCESS;
        case 0x14:  // vnor
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = ~(VBYTE(Va, I) | VBYTE(Vb, I));
            return EFI_SUCCESS;
        case 0x18:  // mfvscr vD
            VWD_SET(Vd, 3, g_PpcContext.Vscr);
            return EFI_SUCCESS;
        case 0x19:  // mtvscr vB
            g_PpcContext.Vscr = VWD(Vb, 3);
            return EFI_SUCCESS;
        default:
            return EFI_UNSUPPORTED;
        }
    case 0x05:  // rotate-and-mask (POWER6+)
        switch (X5) {
        case 0x02:  // vrlwmi: rotl, AND mask = most-significant (s+1) bits
            for (I = 0; I < 4; I++) {
                UINT32 N = VWD(Vb, I) & 31;
                UINT32 W = VWD(Va, I);
                UINT32 M = (N == 31) ? 0xFFFFFFFF : (0xFFFFFFFF << (31 - N));
                VWD_SET(Vd, I, (N ? (W << N) | (W >> (32 - N)) : W) & M);
            }
            return EFI_SUCCESS;
        case 0x03:  // vrldmi
            {
                UINT32 N0 = V64H(Vb) & 63, N1 = V64L(Vb) & 63;
                UINT64 A0 = V64H(Va), A1 = V64L(Va);
                UINT64 M0 = (N0 == 63) ? ~0ULL : (~0ULL << (63 - N0));
                UINT64 M1 = (N1 == 63) ? ~0ULL : (~0ULL << (63 - N1));
                V64_SET_H(Vd, (N0 ? (A0 << N0) | (A0 >> (64 - N0)) : A0) & M0);
                V64_SET_L(Vd, (N1 ? (A1 << N1) | (A1 >> (64 - N1)) : A1) & M1);
            }
            return EFI_SUCCESS;
        case 0x07:  // vrldnm: rotl, AND NOT mask
            {
                UINT32 N0 = V64H(Vb) & 63, N1 = V64L(Vb) & 63;
                UINT64 A0 = V64H(Va), A1 = V64L(Va);
                UINT64 M0 = (N0 == 63) ? ~0ULL : (~0ULL << (63 - N0));
                UINT64 M1 = (N1 == 63) ? ~0ULL : (~0ULL << (63 - N1));
                V64_SET_H(Vd, (N0 ? (A0 << N0) | (A0 >> (64 - N0)) : A0) & ~M0);
                V64_SET_L(Vd, (N1 ? (A1 << N1) | (A1 >> (64 - N1)) : A1) & ~M1);
            }
            return EFI_SUCCESS;
        default:
            return EFI_UNSUPPORTED;
        }
    case 0x06:  // vector compares (update vD masks + CR6)
        {
            BOOLEAN All = TRUE, Any = FALSE, Nan = FALSE;
            switch (X5) {
            case 0x00: case 0x10:  // vcmpequb
                for (I = 0; I < 16; I++) {
                    BOOLEAN T = (VBYTE(Va, I) == VBYTE(Vb, I));
                    VBYTE(Vd, I) = T ? 0xFF : 0x00;
                    All &= T; Any |= T;
                }
                break;
            case 0x01: case 0x11:  // vcmpequh
                for (I = 0; I < 8; I++) {
                    BOOLEAN T = (VHW(Va, I) == VHW(Vb, I));
                    VHW_SET(Vd, I, T ? 0xFFFF : 0x0000);
                    All &= T; Any |= T;
                }
                break;
            case 0x02: case 0x12:  // vcmpequw
                for (I = 0; I < 4; I++) {
                    BOOLEAN T = (VWD(Va, I) == VWD(Vb, I));
                    VWD_SET(Vd, I, T ? 0xFFFFFFFF : 0x00000000);
                    All &= T; Any |= T;
                }
                break;
            case 0x03: case 0x13:  // vcmpeqfp
                for (I = 0; I < 4; I++) {
                    float A = PpcVecF(Va, I), B = PpcVecF(Vb, I);
                    BOOLEAN T = (A == B);
                    if (A != A || B != B) Nan = TRUE;
                    VWD_SET(Vd, I, T ? 0xFFFFFFFF : 0x00000000);
                    All &= T; Any |= T;
                }
                break;
            case 0x04: case 0x0C: case 0x14: case 0x1C:  // vcmpgtsb(.)
                for (I = 0; I < 16; I++) {
                    BOOLEAN T = ((INT8)VBYTE(Va, I) > (INT8)VBYTE(Vb, I));
                    VBYTE(Vd, I) = T ? 0xFF : 0x00;
                    All &= T; Any |= T;
                }
                break;
            case 0x05: case 0x0D: case 0x15: case 0x1D:  // vcmpgtsh(.)
                for (I = 0; I < 8; I++) {
                    BOOLEAN T = ((INT16)VHW(Va, I) > (INT16)VHW(Vb, I));
                    VHW_SET(Vd, I, T ? 0xFFFF : 0x0000);
                    All &= T; Any |= T;
                }
                break;
            case 0x06: case 0x0E: case 0x16: case 0x1E:  // vcmpgtsw(.)
                for (I = 0; I < 4; I++) {
                    BOOLEAN T = ((INT32)VWD(Va, I) > (INT32)VWD(Vb, I));
                    VWD_SET(Vd, I, T ? 0xFFFFFFFF : 0x00000000);
                    All &= T; Any |= T;
                }
                break;
            case 0x07: case 0x17:  // vcmpgefp
                for (I = 0; I < 4; I++) {
                    float A = PpcVecF(Va, I), B = PpcVecF(Vb, I);
                    BOOLEAN T = (A >= B);
                    if (A != A || B != B) Nan = TRUE;
                    VWD_SET(Vd, I, T ? 0xFFFFFFFF : 0x00000000);
                    All &= T; Any |= T;
                }
                break;
            case 0x08: case 0x18:  // vcmpgtub
                for (I = 0; I < 16; I++) {
                    BOOLEAN T = (VBYTE(Va, I) > VBYTE(Vb, I));
                    VBYTE(Vd, I) = T ? 0xFF : 0x00;
                    All &= T; Any |= T;
                }
                break;
            case 0x09: case 0x19:  // vcmpgtuh
                for (I = 0; I < 8; I++) {
                    BOOLEAN T = (VHW(Va, I) > VHW(Vb, I));
                    VHW_SET(Vd, I, T ? 0xFFFF : 0x0000);
                    All &= T; Any |= T;
                }
                break;
            case 0x0A: case 0x1A:  // vcmpgtuw
                for (I = 0; I < 4; I++) {
                    BOOLEAN T = (VWD(Va, I) > VWD(Vb, I));
                    VWD_SET(Vd, I, T ? 0xFFFFFFFF : 0x00000000);
                    All &= T; Any |= T;
                }
                break;
            case 0x0B: case 0x1B:  // vcmpgtfp
                for (I = 0; I < 4; I++) {
                    float A = PpcVecF(Va, I), B = PpcVecF(Vb, I);
                    BOOLEAN T = (A > B);
                    if (A != A || B != B) Nan = TRUE;
                    VWD_SET(Vd, I, T ? 0xFFFFFFFF : 0x00000000);
                    All &= T; Any |= T;
                }
                break;
            case 0x0F: case 0x1F:  // vcmpbfp (bounded: |a-b| <= (|a|+|b|)/4)
                for (I = 0; I < 4; I++) {
                    float A = PpcVecF(Va, I), B = PpcVecF(Vb, I);
                    BOOLEAN T = (__builtin_fabsf(A - B) <= (__builtin_fabsf(A) + __builtin_fabsf(B)) * 0.25f);
                    VWD_SET(Vd, I, T ? 0xFFFFFFFF : 0x00000000);
                    All &= T; Any |= T;
                }
                break;
            default:
                return EFI_UNSUPPORTED;
            }
            PpcVecSetCr6(All, Any, Nan);
        }
        return EFI_SUCCESS;
    case 0x07:  // 64-bit / not-equal compares (update vD masks + CR6)
        {
            BOOLEAN All = TRUE, Any = FALSE;
            switch (X5) {
            case 0x00: case 0x10:  // vcmpneb
                for (I = 0; I < 16; I++) {
                    BOOLEAN T = (VBYTE(Va, I) != VBYTE(Vb, I));
                    VBYTE(Vd, I) = T ? 0xFF : 0x00;
                    All &= T; Any |= T;
                }
                break;
            case 0x01: case 0x11:  // vcmpneh
                for (I = 0; I < 8; I++) {
                    BOOLEAN T = (VHW(Va, I) != VHW(Vb, I));
                    VHW_SET(Vd, I, T ? 0xFFFF : 0x0000);
                    All &= T; Any |= T;
                }
                break;
            case 0x03: case 0x13:  // vcmpequd
                {
                    BOOLEAN T0 = (V64H(Va) == V64H(Vb));
                    BOOLEAN T1 = (V64L(Va) == V64L(Vb));
                    V64_SET_H(Vd, T0 ? ~0ULL : 0ULL);
                    V64_SET_L(Vd, T1 ? ~0ULL : 0ULL);
                    All &= T0 & T1; Any |= T0 | T1;
                }
                break;
            case 0x04: case 0x14:  // vcmpnezb: true unless equal and non-zero
                for (I = 0; I < 16; I++) {
                    UINT8 A = VBYTE(Va, I), B = VBYTE(Vb, I);
                    BOOLEAN T = (A != B) || (A == 0) || (B == 0);
                    VBYTE(Vd, I) = T ? 0xFF : 0x00;
                    All &= T; Any |= T;
                }
                break;
            default:
                return EFI_UNSUPPORTED;
            }
            PpcVecSetCr6(All, Any, FALSE);
        }
        return EFI_SUCCESS;
    case 0x08:  // integer multiply
        switch (X5) {
        case 0x00:  // vmuloub
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, (UINT32)VBYTE(Va, 2 * I) * VBYTE(Vb, 2 * I));
            return EFI_SUCCESS;
        case 0x01:  // vmulouh
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, (UINT32)VHW(Va, 2 * I) * VHW(Vb, 2 * I));
            return EFI_SUCCESS;
        case 0x02:  // vmulouw
            {
                UINT64 P0 = (UINT64)VWD(Va, 0) * VWD(Vb, 0);
                UINT64 P1 = (UINT64)VWD(Va, 2) * VWD(Vb, 2);
                V64_SET_H(Vd, P0);
                V64_SET_L(Vd, P1);
            }
            return EFI_SUCCESS;
        case 0x04:  // vmulosb
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, (UINT16)((INT32)(INT8)VBYTE(Va, 2 * I) * (INT8)VBYTE(Vb, 2 * I)));
            return EFI_SUCCESS;
        case 0x05:  // vmulosh
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, (UINT32)((INT32)(INT16)VHW(Va, 2 * I) * (INT16)VHW(Vb, 2 * I)));
            return EFI_SUCCESS;
        case 0x06:  // vmulosw
            {
                UINT64 P0 = (UINT64)(INT64)(INT32)VWD(Va, 0) * (INT32)VWD(Vb, 0);
                UINT64 P1 = (UINT64)(INT64)(INT32)VWD(Va, 2) * (INT32)VWD(Vb, 2);
                V64_SET_H(Vd, P0);
                V64_SET_L(Vd, P1);
            }
            return EFI_SUCCESS;
        case 0x08:  // vmuleub
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, (UINT32)VBYTE(Va, 2 * I + 1) * VBYTE(Vb, 2 * I + 1));
            return EFI_SUCCESS;
        case 0x09:  // vmuleuh
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, (UINT32)VHW(Va, 2 * I + 1) * VHW(Vb, 2 * I + 1));
            return EFI_SUCCESS;
        case 0x0A:  // vmuleuw
            {
                UINT64 P0 = (UINT64)VWD(Va, 1) * VWD(Vb, 1);
                UINT64 P1 = (UINT64)VWD(Va, 3) * VWD(Vb, 3);
                V64_SET_H(Vd, P0);
                V64_SET_L(Vd, P1);
            }
            return EFI_SUCCESS;
        case 0x0C:  // vmulesb
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, (UINT16)((INT32)(INT8)VBYTE(Va, 2 * I + 1) * (INT8)VBYTE(Vb, 2 * I + 1)));
            return EFI_SUCCESS;
        case 0x0D:  // vmulesh
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, (UINT32)((INT32)(INT16)VHW(Va, 2 * I + 1) * (INT16)VHW(Vb, 2 * I + 1)));
            return EFI_SUCCESS;
        case 0x0E:  // vmulesw
            {
                UINT64 P0 = (UINT64)(INT64)(INT32)VWD(Va, 1) * (INT32)VWD(Vb, 1);
                UINT64 P1 = (UINT64)(INT64)(INT32)VWD(Va, 3) * (INT32)VWD(Vb, 3);
                V64_SET_H(Vd, P0);
                V64_SET_L(Vd, P1);
            }
            return EFI_SUCCESS;
        case 0x18:  // vsum4ubs
            for (I = 0; I < 4; I++) {
                INT64 T = (UINT32)VWD(Vb, I);
                UINTN J;
                for (J = 0; J < 4; J++) T += (UINT32)VBYTE(Va, I * 4 + J);
                VWD_SET(Vd, I, PpcSatU32(T));
            }
            return EFI_SUCCESS;
        case 0x19:  // vsum4shs
            for (I = 0; I < 4; I++) {
                INT64 T = (UINT32)VWD(Vb, I);
                UINTN J;
                for (J = 0; J < 2; J++) T += (INT32)(INT16)VHW(Va, I * 2 + J);
                VWD_SET(Vd, I, PpcSatS32(T));
            }
            return EFI_SUCCESS;
        case 0x1A:  // vsum2sws
            {
                INT64 T0 = (INT32)(UINT32)VWD(Vb, 0) + (INT32)(UINT32)VWD(Va, 0) + (INT32)(UINT32)VWD(Va, 2);
                INT64 T2 = (INT32)(UINT32)VWD(Vb, 2) + (INT32)(UINT32)VWD(Va, 1) + (INT32)(UINT32)VWD(Va, 3);
                VWD_SET(Vd, 0, PpcSatS32(T0));
                VWD_SET(Vd, 1, VWD(Vb, 1));
                VWD_SET(Vd, 2, PpcSatS32(T2));
                VWD_SET(Vd, 3, VWD(Vb, 3));
            }
            return EFI_SUCCESS;
        case 0x1C:  // vsum4sbs
            for (I = 0; I < 4; I++) {
                INT64 T = (UINT32)VWD(Vb, I);
                UINTN J;
                for (J = 0; J < 4; J++) T += (INT32)(INT8)VBYTE(Va, I * 4 + J);
                VWD_SET(Vd, I, PpcSatS32(T));
            }
            return EFI_SUCCESS;
        default:
            return EFI_UNSUPPORTED;
        }
    case 0x0A:  // floating-point arithmetic / conversion
        switch (X5) {
        case 0x00:  // vaddfp
            for (I = 0; I < 4; I++) PpcVecFS(Vd, I, PpcVecF(Va, I) + PpcVecF(Vb, I));
            return EFI_SUCCESS;
        case 0x01:  // vsubfp
            for (I = 0; I < 4; I++) PpcVecFS(Vd, I, PpcVecF(Va, I) - PpcVecF(Vb, I));
            return EFI_SUCCESS;
        case 0x02:  // vmaxfp
            for (I = 0; I < 4; I++) PpcVecFS(Vd, I, PpcVecF(Va, I) > PpcVecF(Vb, I) ? PpcVecF(Va, I) : PpcVecF(Vb, I));
            return EFI_SUCCESS;
        case 0x03:  // vminfp
            for (I = 0; I < 4; I++) PpcVecFS(Vd, I, PpcVecF(Va, I) < PpcVecF(Vb, I) ? PpcVecF(Va, I) : PpcVecF(Vb, I));
            return EFI_SUCCESS;
        case 0x04:  // vrefp
            for (I = 0; I < 4; I++) PpcVecFS(Vd, I, 1.0f / PpcVecF(Vb, I));
            return EFI_SUCCESS;
        case 0x05:  // vrsqrtefp
            for (I = 0; I < 4; I++) PpcVecFS(Vd, I, 1.0f / __builtin_sqrtf(PpcVecF(Vb, I)));
            return EFI_SUCCESS;
        case 0x06:  // vexptefp (2^x)
            for (I = 0; I < 4; I++) PpcVecFS(Vd, I, __builtin_expf(PpcVecF(Vb, I) * 0.6931471805599453f));
            return EFI_SUCCESS;
        case 0x07:  // vlogefp (log2 x)
            for (I = 0; I < 4; I++) PpcVecFS(Vd, I, __builtin_logf(PpcVecF(Vb, I)) / 0.6931471805599453f);
            return EFI_SUCCESS;
        case 0x08:  // vrfin
            for (I = 0; I < 4; I++) PpcVecFS(Vd, I, __builtin_rintf(PpcVecF(Vb, I)));
            return EFI_SUCCESS;
        case 0x09:  // vrfiz
            for (I = 0; I < 4; I++) PpcVecFS(Vd, I, __builtin_truncf(PpcVecF(Vb, I)));
            return EFI_SUCCESS;
        case 0x0A:  // vrfip
            for (I = 0; I < 4; I++) PpcVecFS(Vd, I, __builtin_ceilf(PpcVecF(Vb, I)));
            return EFI_SUCCESS;
        case 0x0B:  // vrfim
            for (I = 0; I < 4; I++) PpcVecFS(Vd, I, __builtin_floorf(PpcVecF(Vb, I)));
            return EFI_SUCCESS;
        case 0x0C:  // vcfux vD, vB, UIM
            for (I = 0; I < 4; I++) {
                PpcVecFS(Vd, I, (float)(UINT32)VWD(Vb, I) * __builtin_expf((float)UIM(w) * 0.6931471805599453f));
            }
            return EFI_SUCCESS;
        case 0x0D:  // vcfsx vD, vB, UIM
            for (I = 0; I < 4; I++) {
                PpcVecFS(Vd, I, (float)(INT32)VWD(Vb, I) * __builtin_expf((float)UIM(w) * 0.6931471805599453f));
            }
            return EFI_SUCCESS;
        case 0x0E:  // vctuxs vD, vB, UIM
            for (I = 0; I < 4; I++) {
                VWD_SET(Vd, I, PpcVecCvtToU32(PpcVecF(Vb, I)) >> (UIM(w) & 31));
            }
            return EFI_SUCCESS;
        case 0x0F:  // vctsxs vD, vB, UIM
            for (I = 0; I < 4; I++) {
                VWD_SET(Vd, I, (UINT32)((INT32)PpcVecCvtToS32(PpcVecF(Vb, I)) >> (UIM(w) & 31)));
            }
            return EFI_SUCCESS;
        default:
            return EFI_UNSUPPORTED;
        }
    case 0x0C:  // merge / splat
        switch (X5) {
        case 0x00:  // vmrghb
            for (I = 0; I < 8; I++) {
                VBYTE(Vd, 2 * I) = VBYTE(Va, I);
                VBYTE(Vd, 2 * I + 1) = VBYTE(Vb, I);
            }
            return EFI_SUCCESS;
        case 0x01:  // vmrghh
            for (I = 0; I < 4; I++) {
                VHW_SET(Vd, 2 * I, VHW(Va, I));
                VHW_SET(Vd, 2 * I + 1, VHW(Vb, I));
            }
            return EFI_SUCCESS;
        case 0x02:  // vmrghw
            for (I = 0; I < 2; I++) {
                VWD_SET(Vd, 2 * I, VWD(Va, I));
                VWD_SET(Vd, 2 * I + 1, VWD(Vb, I));
            }
            return EFI_SUCCESS;
        case 0x04:  // vmrglb
            for (I = 0; I < 8; I++) {
                VBYTE(Vd, 2 * I) = VBYTE(Va, I + 8);
                VBYTE(Vd, 2 * I + 1) = VBYTE(Vb, I + 8);
            }
            return EFI_SUCCESS;
        case 0x05:  // vmrglh
            for (I = 0; I < 4; I++) {
                VHW_SET(Vd, 2 * I, VHW(Va, I + 4));
                VHW_SET(Vd, 2 * I + 1, VHW(Vb, I + 4));
            }
            return EFI_SUCCESS;
        case 0x06:  // vmrglw
            for (I = 0; I < 2; I++) {
                VWD_SET(Vd, 2 * I, VWD(Va, I + 2));
                VWD_SET(Vd, 2 * I + 1, VWD(Vb, I + 2));
            }
            return EFI_SUCCESS;
        case 0x08:  // vspltb vD, vB, UIM
            for (I = 0; I < 16; I++) VBYTE(Vd, I) = VBYTE(Vb, UIM(w) & 15);
            return EFI_SUCCESS;
        case 0x09:  // vsplth vD, vB, UIM
            for (I = 0; I < 8; I++) VHW_SET(Vd, I, VHW(Vb, UIM(w) & 7));
            return EFI_SUCCESS;
        case 0x0A:  // vspltw vD, vB, UIM
            for (I = 0; I < 4; I++) VWD_SET(Vd, I, VWD(Vb, UIM(w) & 3));
            return EFI_SUCCESS;
        case 0x0C:  // vspltisb vD, IMM
            {
                UINT32 Imm = (UIM(w) & 0x10) ? (UIM(w) | 0xFFFFFFE0) : UIM(w);
                for (I = 0; I < 16; I++) VBYTE(Vd, I) = (UINT8)(INT32)Imm;
            }
            return EFI_SUCCESS;
        case 0x0D:  // vspltish vD, IMM
            {
                UINT32 Imm = (UIM(w) & 0x10) ? (UIM(w) | 0xFFFFFFE0) : UIM(w);
                for (I = 0; I < 8; I++) VHW_SET(Vd, I, (UINT16)(INT32)Imm);
            }
            return EFI_SUCCESS;
        case 0x0E:  // vspltisw vD, IMM
            {
                UINT32 Imm = (UIM(w) & 0x10) ? (UIM(w) | 0xFFFFFFE0) : UIM(w);
                for (I = 0; I < 4; I++) VWD_SET(Vd, I, Imm);
            }
            return EFI_SUCCESS;
        case 0x1E:  // vmrgew
            for (I = 0; I < 2; I++) {
                VWD_SET(Vd, 2 * I, VWD(Va, 2 * I));
                VWD_SET(Vd, 2 * I + 1, VWD(Vb, 2 * I));
            }
            return EFI_SUCCESS;
        default:
            return EFI_UNSUPPORTED;
        }
    case 0x0E:  // pack
        switch (X5) {
        case 0x00:  // vpkuhum
            for (I = 0; I < 16; I++) {
                UINT32 Src = (I < 8) ? Va : Vb;
                VBYTE(Vd, I) = VBYTE(Src, ((I & 7) * 2) + 1);
            }
            return EFI_SUCCESS;
        case 0x01:  // vpkuwum
            for (I = 0; I < 8; I++) {
                UINT32 Src = (I < 4) ? Va : Vb;
                VHW_SET(Vd, I, VWD(Src, I & 3) & 0xFFFF);
            }
            return EFI_SUCCESS;
        case 0x04:  // vpkshus
            for (I = 0; I < 16; I++) {
                UINT32 Src = (I < 8) ? Va : Vb;
                INT32 V = (INT16)VHW(Src, I & 7);
                VBYTE(Vd, I) = (V < 0) ? 0 : (V > 0xFF ? 0xFF : (UINT8)V);
            }
            return EFI_SUCCESS;
        case 0x05:  // vpkshss
            for (I = 0; I < 16; I++) {
                UINT32 Src = (I < 8) ? Va : Vb;
                VBYTE(Vd, I) = PpcSatS8((INT16)VHW(Src, I & 7));
            }
            return EFI_SUCCESS;
        case 0x06:  // vpkswus
            for (I = 0; I < 8; I++) {
                UINT32 Src = (I < 4) ? Va : Vb;
                INT32 V = (INT32)VWD(Src, I & 3);
                VHW_SET(Vd, I, (V < 0) ? 0 : (V > 0xFFFF ? 0xFFFF : (UINT16)V));
            }
            return EFI_SUCCESS;
        case 0x07:  // vpkswss
            for (I = 0; I < 8; I++) {
                UINT32 Src = (I < 4) ? Va : Vb;
                VHW_SET(Vd, I, PpcSatS16((INT32)VWD(Src, I & 3)));
            }
            return EFI_SUCCESS;
        case 0x0A:  // vpkuhus
            for (I = 0; I < 16; I++) {
                UINT32 Src = (I < 8) ? Va : Vb;
                VBYTE(Vd, I) = PpcSatU8((INT32)VHW(Src, I & 7));
            }
            return EFI_SUCCESS;
        case 0x0C:  // vpkuwus
            for (I = 0; I < 8; I++) {
                UINT32 Src = (I < 4) ? Va : Vb;
                VHW_SET(Vd, I, PpcSatU16((INT32)VWD(Src, I & 3)));
            }
            return EFI_SUCCESS;
        case 0x13:  // vpkudus
            {
                UINT64 S[4] = { V64H(Va), V64L(Va), V64H(Vb), V64L(Vb) };
                for (I = 0; I < 4; I++) VWD_SET(Vd, I, S[I] > 0xFFFFFFFFULL ? 0xFFFFFFFF : (UINT32)S[I]);
            }
            return EFI_SUCCESS;
        case 0x15:  // vpksdus
            {
                INT64 S[4] = { (INT64)V64H(Va), (INT64)V64L(Va), (INT64)V64H(Vb), (INT64)V64L(Vb) };
                for (I = 0; I < 4; I++) {
                    VWD_SET(Vd, I, S[I] < 0 ? 0 : (S[I] > 0xFFFFFFFFLL ? 0xFFFFFFFF : (UINT32)S[I]));
                }
            }
            return EFI_SUCCESS;
        case 0x17:  // vpksdss
            {
                INT64 S[4] = { (INT64)V64H(Va), (INT64)V64L(Va), (INT64)V64H(Vb), (INT64)V64L(Vb) };
                for (I = 0; I < 4; I++) VWD_SET(Vd, I, PpcSatS32(S[I]));
            }
            return EFI_SUCCESS;
        default:
            return EFI_UNSUPPORTED;
        }
    default:
        return EFI_UNSUPPORTED;
    }
}
// Execute an AltiVec opcode-31 X-form vector load/store.
static EFI_STATUS
PpcExecuteVectorMem (
    IN UINT32 w
    )
{
    UINT32 Ea  = EaX(w, RA(w), RB(w));
    UINT32 Vt  = RT(w);
    UINT32 EaA = Ea & ~0xF;
    UINT32 I;
    switch (XO10(w)) {
    case XO_LVX:  // lvx: 16-byte aligned load
        for (I = 0; I < 16; I++) {
            VBYTE(Vt, I) = g_ReadByte(EaA + I);
        }
        return EFI_SUCCESS;
    case XO_LVXL:  // lvxl: same as lvx (streaming hint ignored)
        for (I = 0; I < 16; I++) {
            VBYTE(Vt, I) = g_ReadByte(EaA + I);
        }
        return EFI_SUCCESS;
    case XO_LVSL:  // lvsl: little-endian permute constant for alignment offset
        for (I = 0; I < 16; I++) {
            VBYTE(Vt, I) = (UINT8)(Ea & 0xF) + I;
        }
        return EFI_SUCCESS;
    case XO_LVSR:  // lvsr
        for (I = 0; I < 16; I++) {
            VBYTE(Vt, I) = (UINT8)(16 + (Ea & 0xF) - I);
        }
        return EFI_SUCCESS;
    case XO_LVEBX:  // lvebx: byte load to element
        VBYTE(Vt, Ea & 0xF) = g_ReadByte(Ea);
        return EFI_SUCCESS;
    case XO_LVEHX:  // lvehx: halfword load to element
        {
            UINT32 El = (Ea >> 1) & 7;
            VHW_SET(Vt, El, g_ReadByte(Ea) << 8 | g_ReadByte(Ea + 1));
        }
        return EFI_SUCCESS;
    case XO_LVEWX:  // lvewx: word load to element
        {
            UINT32 El = (Ea >> 2) & 3;
            VWD_SET(Vt, El, ((UINT32)g_ReadByte(Ea) << 24) | ((UINT32)g_ReadByte(Ea + 1) << 16) |
                             ((UINT32)g_ReadByte(Ea + 2) << 8) | g_ReadByte(Ea + 3));
        }
        return EFI_SUCCESS;
    case XO_STVX:   // stvx: 16-byte aligned store
    case XO_STVXL:
        for (I = 0; I < 16; I++) {
            g_WriteByte(EaA + I, VBYTE(Vt, I));
        }
        return EFI_SUCCESS;
    case XO_STVEBX:  // stvebx
        g_WriteByte(Ea, VBYTE(Vt, Ea & 0xF));
        return EFI_SUCCESS;
    case XO_STVEHX:  // stvehx
        {
            UINT32 El = (Ea >> 1) & 7;
            UINT32 H = VHW(Vt, El);
            g_WriteByte(Ea, (UINT8)(H >> 8));
            g_WriteByte(Ea + 1, (UINT8)H);
        }
        return EFI_SUCCESS;
    case XO_STVEWX:  // stvewx
        {
            UINT32 El = (Ea >> 2) & 3;
            UINT32 W = VWD(Vt, El);
            g_WriteByte(Ea, (UINT8)(W >> 24));
            g_WriteByte(Ea + 1, (UINT8)(W >> 16));
            g_WriteByte(Ea + 2, (UINT8)(W >> 8));
            g_WriteByte(Ea + 3, (UINT8)W);
        }
        return EFI_SUCCESS;
    default:
        return EFI_UNSUPPORTED;
    }
}
static double
PpcFpAbs (
    IN double D
    )
{
    PPC_FP64 V;
    V.D = D;
    V.U &= 0x7FFFFFFFFFFFFFFFULL;
    return V.D;
}
static double
PpcFpNeg (
    IN double D
    )
{
    PPC_FP64 V;
    V.D = D;
    V.U ^= 0x8000000000000000ULL;
    return V.D;
}
// Truncate D toward zero to a signed 32-bit integer (fctiwz). NaN returns
// 0x80000000 and out-of-range values saturate, both setting VXCVI.
static INT32
PpcFpTruncToInt32 (
    IN double D
    )
{
    PPC_FP64 V;
    UINT64  Bits;
    INT32   Exp;
    UINT64  Mant;
    INT32   Result;
    BOOLEAN Neg;
    if (D != D) {  // NaN
        g_PpcContext.Fpscr |= PPC_FPSCR_VXCVI;
        return (INT32)0x80000000;
    }
    V.D = D;
    Bits = V.U;
    Neg  = (Bits >> 63) != 0;
    Exp  = (INT32)((Bits >> 52) & 0x7FF) - 1023;
    Mant = Bits & 0xFFFFFFFFFFFFFULL;
    if (Exp < 0) {
        return 0;  // |D| < 1
    }
    if (Exp >= 31) {
        g_PpcContext.Fpscr |= PPC_FPSCR_VXCVI;  // |D| >= 2^31 (or infinity)
        return Neg ? (INT32)0x80000000 : (INT32)0x7FFFFFFF;
    }
    // Rebuild the significand with the implicit leading 1 (2^52) and shift the
    // binary point left by 52-Exp to truncate the fraction.
    Result = (INT32)((Mant | 0x10000000000000ULL) >> (52 - Exp));
    return Neg ? -Result : Result;
}
// Round D to the nearest integer (half-to-even) as a signed 32-bit integer
// (fctiw with FPSCR[RN]=0). NaN and out-of-range behave like PpcFpTruncToInt32.
static INT32
PpcFpRoundToInt32 (
    IN double D
    )
{
    double R;
    if (D != D) {  // NaN
        g_PpcContext.Fpscr |= PPC_FPSCR_VXCVI;
        return (INT32)0x80000000;
    }
    if (D >= 2147483648.0 || D < -2147483648.0) {
        g_PpcContext.Fpscr |= PPC_FPSCR_VXCVI;
        return (D < 0) ? (INT32)0x80000000 : (INT32)0x7FFFFFFF;
    }
    // Round-to-nearest-even via the 2^52 add/subtract trick (|D| < 2^31 here).
    if (D >= 0) {
        R = (D + 4503599627370496.0) - 4503599627370496.0;
    } else {
        R = (D - 4503599627370496.0) + 4503599627370496.0;
    }
    return (INT32)R;
}
// Recompute the derived FPSCR bits (VX, FX, FEX) from the raw sticky flags.
static VOID
PpcUpdateFpscr (
    VOID
    )
{
    UINT32 F = g_PpcContext.Fpscr;
    if (F & PPC_FPSCR_VI_MASK) {
        F |= PPC_FPSCR_VX;
    } else {
        F &= ~PPC_FPSCR_VX;
    }
    if (F & (PPC_FPSCR_OX | PPC_FPSCR_UX | PPC_FPSCR_ZX | PPC_FPSCR_XX)) {
        F |= PPC_FPSCR_FX;
    } else {
        F &= ~PPC_FPSCR_FX;
    }
    F &= ~PPC_FPSCR_FEX;
    if ((F & PPC_FPSCR_VX) && (F & PPC_FPSCR_VE)) F |= PPC_FPSCR_FEX;
    if ((F & PPC_FPSCR_OX) && (F & PPC_FPSCR_OE)) F |= PPC_FPSCR_FEX;
    if ((F & PPC_FPSCR_UX) && (F & PPC_FPSCR_UE)) F |= PPC_FPSCR_FEX;
    if ((F & PPC_FPSCR_ZX) && (F & PPC_FPSCR_ZE)) F |= PPC_FPSCR_FEX;
    if ((F & PPC_FPSCR_XX) && (F & PPC_FPSCR_XE)) F |= PPC_FPSCR_FEX;
    g_PpcContext.Fpscr = F;
}
// Set the FPSCR[FPCC] field (C, FL, FG, FE, FU).
static VOID
PpcSetFpscrFpcc (
    IN UINT32 Field
    )
{
    g_PpcContext.Fpscr =
        (g_PpcContext.Fpscr & ~PPC_FPSCR_FPCC) | (Field & PPC_FPSCR_FPCC);
}
// FP compare: set CR field Bf and FPSCR[FPCC] from the relation of A and B.
// SignalInvalid selects fcmpo (VXVC on unordered) vs fcmpu.
static VOID
PpcFpCompare (
    IN UINT32  Bf,
    IN double  A,
    IN double  B,
    IN BOOLEAN SignalInvalid
    )
{
    UINT32 Field;
    UINT32 Fpcc;
    if (A == B) {
        Field = PPC_CR_EQ;
        Fpcc  = PPC_FPSCR_FE;
    } else if (A < B) {
        Field = PPC_CR_LT;
        Fpcc  = PPC_FPSCR_FL;
    } else if (A > B) {
        Field = PPC_CR_GT;
        Fpcc  = PPC_FPSCR_FG;
    } else {
        Field = PPC_CR_UN;   // NaN / unordered
        Fpcc  = PPC_FPSCR_FU;
        if (SignalInvalid) {
            g_PpcContext.Fpscr |= PPC_FPSCR_VXVC;
            PpcUpdateFpscr();
        }
    }
    PpcSetCrField(Bf, Field);
    PpcSetFpscrFpcc(Fpcc);
}
// Record bit: copy FX/FEX/VX/OX from FPSCR into CR1.
static VOID
PpcUpdateCr1FromFpscr (
    VOID
    )
{
    UINT32 F = g_PpcContext.Fpscr;
    UINT32 Value =
        ((F & PPC_FPSCR_FX)  ? PPC_CR_LT : 0) |
        ((F & PPC_FPSCR_FEX) ? PPC_CR_GT : 0) |
        ((F & PPC_FPSCR_VX)  ? PPC_CR_EQ : 0) |
        ((F & PPC_FPSCR_OX)  ? PPC_CR_SO : 0);
    PpcSetCrField(1, Value);
}
// Execute a floating-point instruction (opcode 59 = single precision,
// opcode 63 = double precision). Handles X-form ops (fadd/fsub/fdiv/compare/
// move/convert/...), A-form fmul (the multiplier rides in the FRC field) and
// the A-form fused ops fmadd/fmsub/fnmadd/fnmsub. Returns EFI_UNSUPPORTED for
// unhandled encodings.
static EFI_STATUS
PpcExecuteFpXform (
    IN  UINT32  w,
    IN  BOOLEAN Single
    )
{
    UINT32 X5  = (w >> 1) & 0x1F;
    UINT32 Frt = FRT(w);
    double A   = PpcFprValue(FRA(w));
    double B   = PpcFprValue(FRB(w));
    double C   = PpcFprValue(FRC(w));
    double R;
    // A-form ops are recognised by their 5-bit XO (bits 26-30). FMUL encodes
    // the multiplier in the FRC field; the fused ops use FRA x FRB plus the
    // addend/subtrahend in FRC.
    switch (X5) {
    case XOAF_FMUL:   R = A * C;         break;
    case XOAF_FMSUB:  R = A * B - C;     break;
    case XOAF_FMADD:  R = A * B + C;     break;
    case XOAF_FNMSUB: R = -(A * B) - C;  break;
    case XOAF_FNMADD: R = -(A * B) + C;  break;
    default:
        {
            UINT32 X = XO10(w);
            switch (X) {
            case XOFP_FCMPU:   // fcmpu crfD, frA, frB
                PpcFpCompare((w >> 23) & 0x7, A, B, FALSE);
                return EFI_SUCCESS;
            case XOFP_FCMPO:   // fcmpo crfD, frA, frB
                PpcFpCompare((w >> 23) & 0x7, A, B, TRUE);
                return EFI_SUCCESS;
            case XOFP_FCTIW:   // fctiw frD, frB (round per FPSCR[RN])
                g_PpcContext.Fpr[Frt] =
                    (0xFFF80000ULL << 32) | (UINT32)PpcFpRoundToInt32(B);
                if (Rc(w)) {
                    PpcUpdateCr1FromFpscr();
                }
                return EFI_SUCCESS;
            case XOFP_FCTIWZ:  // fctiwz frD, frB (truncate)
                g_PpcContext.Fpr[Frt] =
                    (0xFFF80000ULL << 32) | (UINT32)PpcFpTruncToInt32(B);
                if (Rc(w)) {
                    PpcUpdateCr1FromFpscr();
                }
                return EFI_SUCCESS;
            case XOFP_FDIV:
                R = A / B;
                break;
            case XOFP_FSUB:
                R = A - B;
                break;
            case XOFP_FADD:
                R = A + B;
                break;
            case XOFP_FNEG:
                R = PpcFpNeg(B);
                break;
            case XOFP_FMR:
                R = B;
                break;
            case XOFP_FNABS:
                R = PpcFpNeg(PpcFpAbs(B));
                break;
            case XOFP_FABS:
                R = PpcFpAbs(B);
                break;
            case XOFP_FRSP:    // frsp frD, frB: round to single precision
                R = (double)(float)B;
                break;
            case XOFP_FSQRT:
                R = __builtin_sqrt(B);
                break;
            case XOFP_FRES:    // fres frD, frB: reciprocal estimate (exact 1/x here)
                R = 1.0 / B;
                break;
            case XOFP_MFFS:    // mffs frD
                g_PpcContext.Fpr[Frt] = (UINT64)g_PpcContext.Fpscr << 32;
                if (Rc(w)) {
                    PpcUpdateCr1FromFpscr();
                }
                return EFI_SUCCESS;
            case XOFP_MTFSFI:  // mtfsfi crfD, IMM
                {
                    UINT32 Field = (w >> 23) & 0x7;
                    UINT32 Imm   = (w >> 17) & 0xF;
                    UINT32 Shift = 28 - Field * 4;
                    g_PpcContext.Fpscr =
                        (g_PpcContext.Fpscr & ~(0xFUL << Shift)) | (Imm << Shift);
                }
                if (Rc(w)) {
                    PpcUpdateCr1FromFpscr();
                }
                return EFI_SUCCESS;
            case XOFP_MTFSB0:  // mtfsb0 crB
                g_PpcContext.Fpscr &= ~(0x80000000U >> ((w >> 16) & 0x1F));
                if (Rc(w)) {
                    PpcUpdateCr1FromFpscr();
                }
                return EFI_SUCCESS;
            case XOFP_MTFSB1:  // mtfsb1 crB
                g_PpcContext.Fpscr |= (0x80000000U >> ((w >> 16) & 0x1F));
                if (Rc(w)) {
                    PpcUpdateCr1FromFpscr();
                }
                return EFI_SUCCESS;
            case XOFP_MTFSF:   // mtfsf FM, frB
                {
                    UINT32 Fm  = (w >> 17) & 0xFF;
                    UINT32 Frs = (UINT32)(g_PpcContext.Fpr[(w >> 16) & 0x1F] >> 32);
                    if (Fm != 0) {
                        UINT32 New = g_PpcContext.Fpscr;
                        UINTN  I;
                        for (I = 0; I < 8; I++) {
                            if (Fm & (1 << (7 - I))) {
                                UINT32 Shift = 28 - (UINT32)I * 4;
                                New = (New & ~(0xFUL << Shift)) |
                                      (((Frs >> Shift) & 0xF) << Shift);
                            }
                        }
                        // FX/FEX/VX are derived from the exception bits actually set.
                        New &= ~(PPC_FPSCR_FX | PPC_FPSCR_FEX | PPC_FPSCR_VX);
                        if (New & PPC_FPSCR_VI_MASK) {
                            New |= PPC_FPSCR_VX;
                        }
                        if (New & (PPC_FPSCR_OX | PPC_FPSCR_UX | PPC_FPSCR_ZX |
                                   PPC_FPSCR_XX)) {
                            New |= PPC_FPSCR_FX;
                        }
                        g_PpcContext.Fpscr = New;
                        PpcUpdateFpscr();
                    }
                }
                if (Rc(w)) {
                    PpcUpdateCr1FromFpscr();
                }
                return EFI_SUCCESS;
            default:
                if (((w >> 1) & 0x1F) == XOFP_FSEL) {
                    // fsel frD, frA, frB, frC: frA >= 0 ? frC : frB. The third
                    // source (frC) rides in the FRC field, which overlaps the XO
                    // bits used by the other X-form FP ops, so it is detected by
                    // the 5-bit XO.
                    R = (A >= 0.0) ? C : B;
                    break;
                }
                return EFI_UNSUPPORTED;
            }
        }
        break;
    }
    if (Single) {
        R = (double)(float)R;
    }
    g_PpcContext.Fpr[Frt] = PpcFprBits(R);
    if (Rc(w)) {
        PpcUpdateCr1FromFpscr();
    }
    return EFI_SUCCESS;
}
// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
UINT32
PpcFetchInstruction (
    IN UINT32 Address
    )
{
    UINT32 Pa;
    UINT32 Fetch;
    // Instruction address translation is gated on MSR[IR]. The fetch is the
    // one read that must not route through the DR-gated data wrapper, and the
    // word is read from the untranslated physical layer (the address here is
    // either already physical with IR clear, or the translated PA with IR set).
    if ((g_PpcContext.Msr & PPC_MSR_IR) != 0 &&
        PpcTranslateEffective(Address, TRUE, &Pa)) {
        Address = Pa;
    }
    Fetch = ((UINT32)PpcDefaultReadByte(Address) << 24) |
            ((UINT32)PpcDefaultReadByte(Address + 1) << 16) |
            ((UINT32)PpcDefaultReadByte(Address + 2) << 8) |
            ((UINT32)PpcDefaultReadByte(Address + 3));
    return Fetch;
}
static void
PpcDisasm (
    IN UINT32 Address,
    IN UINT32 w,
    OUT CHAR16* Out,
    IN UINTN OutSize
    );
EFI_STATUS
PpcExecuteInstruction (
    IN  UINT32  Instruction,
    IN  UINT32  CurrentAddress,
    OUT UINT32* NextAddress
    )
{
    UINT32 w = Instruction;
    UINT32 Op = OP(w);
    UINT32 Next = CurrentAddress + 4;
    static UINT32 HandoffDumped = 0;
    static UINT32 NullBranchN = 0;
    static UINT32 KernelFrameValid = 0xFFFFFFFFu;
    static UINT32 KernelFrameGpr[32];
    static UINT32 KernelFrameCr;
    static UINT32 KernelFrameLr;
    static UINT32 KernelFrameCtr;
    static UINT32 KernelFrameXer;
    static UINT32 KernelFrameMsr;
    static UINT32 KernelFrameSrr1;
    static UINT32 KernelFrameSr[16];
    static UINT32 KernelResumeAddress = 0xFFFFFFFFu;
    static UINT32 ResumeKernelTrace = 0xFFFFFFFFu;
    static UINT32 ResumeKernelArmed = 0xFFFFFFFFu;
    if (NextAddress == NULL) {
        return EFI_INVALID_PARAMETER;
    }
    {
        static UINT32 Cr1SkipFix = 0xFFFFFFFFu;
        if (Cr1SkipFix == 0xFFFFFFFFu) Cr1SkipFix = 0u;
        if (Cr1SkipFix < 256u && CurrentAddress == 0x40B27518u &&
            (g_PpcContext.Cr & (1U << 25)) != 0u) {
            Cr1SkipFix++;
            g_PpcContext.Cr &= ~(1U << 25);
        }
    }
    {
        static UINT32 EdcDebugClear = 0xFFFFFFFFu;
        if (EdcDebugClear == 0xFFFFFFFFu) EdcDebugClear = 0u;
        if (EdcDebugClear < 256u && CurrentAddress == 0x40B2754Cu) {
            UINT32 Slot = g_PpcContext.Gpr[1] + 0xEDCu;
            UINT32 Value = CpuRead32 (Slot);
            if ((Value & 2u) != 0u) {
                EdcDebugClear++;
                CpuWrite32 (Slot, (Value & ~2u) | 1u);
            }
        }
    }
    {
        static UINT32 Seq = 0xFFFFFFFFu;
        static UINT32 RelProbe = 0xFFFFFFFFu;
        static UINT32 IdlePollProbe = 0xFFFFFFFFu;
        static UINT32 CmdProbe = 0xFFFFFFFFu;
        if (Seq == 0xFFFFFFFFu) Seq = 0u;
        if (RelProbe == 0xFFFFFFFFu) RelProbe = 0u;
        if (IdlePollProbe == 0xFFFFFFFFu) IdlePollProbe = 0u;
        if (CmdProbe == 0xFFFFFFFFu) CmdProbe = 0u;
        Seq++;
        {
            static UINT32 PutCharGuard = 0xFFFFFFFFu;
            if (PutCharGuard == 0xFFFFFFFFu) PutCharGuard = 0u;
            if (PutCharGuard < 256u && CurrentAddress == 0x40B26420u) {
                if ((g_PpcContext.Gpr[29] & 2u) == 0u) {
                    PutCharGuard++;
                    g_PpcContext.Gpr[29] |= 2u;
                    if (PutCharGuard <= 4u) {
                        Print (L"  PUTCHARGUARD[%u] r29=0x%08x lr=0x%08x\n",
                               (UINTN)PutCharGuard,
                               (UINTN)g_PpcContext.Gpr[29],
                               (UINTN)g_PpcContext.Lr);
                    }
                }
            }
        }
        {
            static UINT32 HelperTrace = 0xFFFFFFFFu;
            static UINT32 HelperTraceArmed = 0xFFFFFFFFu;
            if (HelperTrace == 0xFFFFFFFFu) HelperTrace = 0u;
            if (HelperTraceArmed == 0xFFFFFFFFu) HelperTraceArmed = 0u;
            if (CurrentAddress == 0x40B263E0u && g_PpcContext.Lr == 0x40B27574u) {
                HelperTraceArmed = 1u;
            }
            if (HelperTraceArmed == 1u && HelperTrace < 64u &&
                (CurrentAddress == 0x40B263E0u ||
                 CurrentAddress == 0x40B26420u ||
                 CurrentAddress == 0x40B26520u ||
                 CurrentAddress == 0x40B26548u ||
                 CurrentAddress == 0x40B26560u ||
                 CurrentAddress == 0x40B2656Cu ||
                 CurrentAddress == 0x40B265ACu ||
                 CurrentAddress == 0x40B265B0u ||
                 CurrentAddress == 0x40B265BCu ||
                 CurrentAddress == 0x40B265C8u ||
                 CurrentAddress == 0x40B265CCu ||
                 CurrentAddress == 0x40B265E8u ||
                 CurrentAddress == 0x40B272E0u ||
                 CurrentAddress == 0x40B27308u ||
                 CurrentAddress == 0x40B12700u ||
                 CurrentAddress == 0x40B1270Cu ||
                 CurrentAddress == 0x40B12720u ||
                 CurrentAddress == 0x40B12730u)) {
                HelperTrace++;
                Print (L"  HELPER[%u] pc=0x%08x lr=0x%08x r1=0x%08x "
                       L"r8=0x%08x lock=0x%08x r30=0x%08x cr1eq=%u "
                       L"reent=0x%08x r29=0x%08x\n",
                       (UINTN)HelperTrace - 1, (UINTN)CurrentAddress,
                       (UINTN)g_PpcContext.Lr,
                       (UINTN)g_PpcContext.Gpr[1],
                       (UINTN)g_PpcContext.Gpr[8],
                       (UINTN)CpuRead32((UINT32)g_PpcContext.Gpr[8]),
                       (UINTN)g_PpcContext.Gpr[30],
                       (UINTN)((g_PpcContext.Cr >> 25) & 1u),
                       (UINTN)CpuRead32((UINT32)g_PpcContext.Gpr[1] - 0xAF0u),
                       (UINTN)g_PpcContext.Gpr[29]);
                if (CurrentAddress == 0x40B265E8u) {
                    HelperTraceArmed = 0u;
                }
            }
        }
        {
            static UINT32 ReentFix = 0xFFFFFFFFu;
            if (ReentFix == 0xFFFFFFFFu) ReentFix = 0u;
            if (ReentFix < 512u && g_NkAutoResumeDone != 0u &&
                CurrentAddress == 0x40B265BCu &&
                ((g_PpcContext.Lr == 0x40B26444u ||
                  g_PpcContext.Lr == 0x40B268C8u) ||
                 (g_NkKernelResumeRepairs != 0u &&
                  CpuRead32((UINT32)g_PpcContext.Gpr[1] - 0x110u) ==
                      0x40B1222Cu)) &&
                CpuRead32((UINT32)g_PpcContext.Gpr[1] - 0xAF0u) == 0u &&
                ((g_PpcContext.Cr >> 25) & 1u) != 0u) {
                UINT32 SavedLr =
                    CpuRead32((UINT32)g_PpcContext.Gpr[1] - 0x110u);
                ReentFix++;
                g_PpcContext.Cr &= ~(1u << 25);
                Print (L"  REENTFIX[%u] pc=0x%08x lr=0x%08x saved=0x%08x "
                       L"reent=0x%08x\n",
                       (UINTN)ReentFix - 1, (UINTN)CurrentAddress,
                       (UINTN)g_PpcContext.Lr, (UINTN)SavedLr,
                       (UINTN)CpuRead32((UINT32)g_PpcContext.Gpr[1] - 0xAF0u));
            }
        }
        {
            if (g_NkKernelResumeRepairs != 0u &&
                CurrentAddress == 0x40B12244u &&
                (g_PpcContext.Gpr[17] & 0xFFFF0000u) != 0u) {
                g_PpcContext.Gpr[17] &= 0xFFFFu;
            }
        }
        {
            if (g_NkKernelResumeRepairs != 0u &&
                CurrentAddress == 0x40B123A4u) {
                if (((g_PpcContext.Cr >> 9) & 1u) == 0u) {
                    g_PpcContext.Cr |= (1u << 9);
                }
                if (g_C4ScreenInstalled == 0u) {
                    NatQdInstallScreen();
                    g_C4ScreenInstalled = 1u;
                    Print(L"NatQdInstallScreen\n");
                }
                if (g_C5AllowC4Stub != 0u && g_C4StoreRuns == 0u &&
                    g_C4FramebufferWrites == 0u) {
                    g_C4StoreRuns++;
                    C4ExecuteFramebufferStore();
                    Print(L"  C4FBSTUB[%u] writes=%u\n",
                          (UINTN)g_C4StoreRuns - 1,
                          (UINTN)g_C4FramebufferWrites);
                    if (g_C4FramebufferWrites != 0u) {
                        PpcGraphicsBlitToDisplay();
                        if (g_C4BlitPrinted == 0u) {
                            g_C4BlitPrinted = 1u;
                            Print(L"PpcGraphicsBlitToDisplay\n");
                        }
                    }
                }
            }
        }
        {
            static UINT32 PrintReentTrace = 0xFFFFFFFFu;
            if (PrintReentTrace == 0xFFFFFFFFu) PrintReentTrace = 0u;
            if ((CurrentAddress == 0x40B265BCu ||
                 CurrentAddress == 0x40B265C4u) &&
                g_PpcContext.Lr == 0x40B27A50u && PrintReentTrace < 8u) {
                PrintReentTrace++;
                Print (L"  PREENT[%u] pc=0x%08x lr=0x%08x reent=0x%08x "
                       L"cr=0x%08x\n",
                       (UINTN)PrintReentTrace - 1, (UINTN)CurrentAddress,
                       (UINTN)g_PpcContext.Lr,
                       (UINTN)CpuRead32((UINT32)g_PpcContext.Gpr[1] - 0xAF0u),
                       (UINTN)g_PpcContext.Cr);
            }
        }
        {
            static UINT32 PrintEpilogueFix = 0xFFFFFFFFu;
            if (PrintEpilogueFix == 0xFFFFFFFFu) PrintEpilogueFix = 0u;
            if (PrintEpilogueFix < 16u &&
                CurrentAddress == 0x40B265BCu &&
                g_PpcContext.Lr == 0x40B26848u &&
                CpuRead32((UINT32)g_PpcContext.Gpr[1] - 0xAF0u) == 0u &&
                ((g_PpcContext.Cr >> 25) & 1u) != 0u) {
                PrintEpilogueFix++;
                g_PpcContext.Cr &= ~(1u << 25);
                Print (L"  PEFIX[%u] pc=0x%08x lr=0x%08x reent=0x%08x\n",
                       (UINTN)PrintEpilogueFix - 1, (UINTN)CurrentAddress,
                       (UINTN)g_PpcContext.Lr,
                       (UINTN)CpuRead32((UINT32)g_PpcContext.Gpr[1] - 0xAF0u));
            }
        }
        {
            static UINT32 GetBaseTrace = 0xFFFFFFFFu;
            if (GetBaseTrace == 0xFFFFFFFFu) GetBaseTrace = 0u;
            if (GetBaseTrace < 32u && CurrentAddress == 0x40B2689Cu) {
                UINT32 Slot = (UINT32)g_PpcContext.Gpr[1] - 0x900u;
                GetBaseTrace++;
                Print (L"  GETBASE[%u] r1=0x%08x slot=0x%08x base=0x%08x "
                       L"lr=0x%08x pc=0x%08x\n",
                       (UINTN)GetBaseTrace - 1, (UINTN)g_PpcContext.Gpr[1],
                       (UINTN)Slot, (UINTN)CpuRead32(Slot),
                       (UINTN)g_PpcContext.Lr, (UINTN)CurrentAddress);
            }
        }
        {
            static UINT32 PostPrintTrace = 0xFFFFFFFFu;
            if (PostPrintTrace == 0xFFFFFFFFu) PostPrintTrace = 0u;
            if (g_ParserTraceArmed && PostPrintTrace < 64u) {
                PostPrintTrace++;
                Print (L"  POSTPRINT[%u] pc=0x%08x lr=0x%08x r8=0x%08x "
                       L"r16=0x%08x r17=0x%08x fifo=%u/%u\n",
                       (UINTN)PostPrintTrace - 1, (UINTN)CurrentAddress,
                       (UINTN)g_PpcContext.Lr,
                       (UINTN)g_PpcContext.Gpr[8],
                       (UINTN)g_PpcContext.Gpr[16],
                       (UINTN)g_PpcContext.Gpr[17],
                       (UINTN)g_SccRxFifoHead, (UINTN)g_SccRxFifoTail);
            }
        }
        {
            static UINT32 DspDump = 0;
            if (CurrentAddress == 0x40B1490Cu && DspDump < 16) {
                UINT32 R22 = (UINT32)g_PpcContext.Gpr[22];
                UINT32 Dsp = CpuRead32(R22 + 0x3Cu);
                UINT32 Stk = CpuRead32(R22 + 0x40u);
                UINT32 I;
                DspDump++;
                Print (L"  DSPDUMP[%u] r3=%u r20=0x%08x r22=0x%08x ctl38=0x%08x "
                       L"max44=0x%08x dsp=0x%08x stk=0x%08x srr0=0x%08x "
                       L"lr=0x%08x r1=0x%08x\n",
                       (UINTN)DspDump, (UINTN)g_PpcContext.Gpr[3],
                       (UINTN)g_PpcContext.Gpr[20], (UINTN)R22,
                       (UINTN)CpuRead32(R22 + 0x38u),
                       (UINTN)CpuRead32(R22 + 0x44u), (UINTN)Dsp, (UINTN)Stk,
                       (UINTN)g_PpcContext.Srr0, (UINTN)g_PpcContext.Lr,
                       (UINTN)g_PpcContext.Gpr[1]);
                for (I = 0; I < 16u; I++) {
                    Print (L"    dsp[%u]=0x%08x stk[%u]=0x%08x  B%03x.next=0x%08x "
                           L"B%03x.hand=0x%08x\n",
                           (UINTN)I, (UINTN)CpuRead32(Dsp + I * 4u),
                           (UINTN)I, (UINTN)CpuRead32(Stk + I * 4u),
                           (UINTN)(0xB000u + I * 0x20u),
                           (UINTN)CpuRead32(0xB000u + I * 0x20u + 0x658u),
                           (UINTN)(0xB000u + I * 0x20u),
                           (UINTN)CpuRead32(0xB000u + I * 0x20u + 0x104u));
                }
                {
                    UINT32 Kdp = (UINT32)g_PpcContext.Spr[272];
                    UINT32 TaskIdx = CpuRead32(Kdp - 0x1Cu);
                    UINT32 Ent = CpuRead32(Dsp + (UINT32)g_PpcContext.Gpr[20]);
                    Print (L"    taskidx=0x%08x ent=0x%08x stkidx=0x%08x "
                           L"stk=0x%08x srr1src=0x%08x\n",
                           (UINTN)TaskIdx, (UINTN)Ent, (UINTN)(TaskIdx * 4u),
                           (UINTN)CpuRead32(Stk + TaskIdx * 4u),
                           (UINTN)CpuRead32(Kdp - 0x10u));
                    for (I = 0; I < 16u; I++) {
                        Print (L"    ent+%03x: %08x %08x %08x %08x\n",
                               (UINTN)(I * 16u),
                               (UINTN)CpuRead32(Ent + I * 16u),
                               (UINTN)CpuRead32(Ent + I * 16u + 4u),
                               (UINTN)CpuRead32(Ent + I * 16u + 8u),
                               (UINTN)CpuRead32(Ent + I * 16u + 12u));
                    }
                }
            }
        }
        {
            static UINT32 ParkWakeCount = 0xFFFFFFFFu;
            if (ParkWakeCount == 0xFFFFFFFFu) ParkWakeCount = 0u;
            if (ParkWakeCount < 1u &&
                (g_PpcContext.Gpr[24] == 0x408047AEu ||
                 g_PpcContext.Gpr[24] == 0x408047B0u ||
                 g_PpcContext.Gpr[24] == 0x40B27534u) &&
                (Seq % 50000u) == 0u &&
                g_PpcContext.ExceptionPending == 0) {
                ParkWakeCount++;
                Print (L"  PARKWAKE[%u] inject EXT seq=%u msr=0x%08x "
                       L"eeclr[%u] k%u @0x%08x 0x%08x->0x%08x\n",
                       (UINTN)ParkWakeCount, (UINTN)Seq,
                       (UINTN)g_PpcContext.Msr, (UINTN)g_EeClearCount,
                       (UINTN)g_EeClearKind, (UINTN)g_EeClearPc,
                       (UINTN)g_EeClearOld, (UINTN)g_EeClearNew);
                g_PpcContext.ExceptionPending = PPC_EXCEPTION_INTERRUPT;
            }
        }
        {
            static UINT32 A6Probe = 0xFFFFFFFFu;
            if (A6Probe == 0xFFFFFFFFu) A6Probe = 0u;
            if (A6Probe < 20u && g_PpcContext.Gpr[22] == 0xFFFFFFE0u) {
                A6Probe++;
                Print (L"  A6PROBE[%u] r24=0x%08x cur=0x%08x lr=0x%08x\n",
                       (UINTN)A6Probe, (UINTN)g_PpcContext.Gpr[24],
                       (UINTN)CurrentAddress, (UINTN)g_PpcContext.Lr);
            }
        }
        if (RelProbe < 40u && g_PpcContext.Gpr[24] >= 0x4080064Eu &&
            g_PpcContext.Gpr[24] <= 0x40800664u) {
            RelProbe++;
            Print (L"  RELOPROBE[%u] r24=0x%08x cur=0x%08x cr=0x%08x "
                   L"d7=0x%08x a3=0x%08x [a3]=%08x [a3+4]=%08x\n",
                   (UINTN)RelProbe, (UINTN)g_PpcContext.Gpr[24],
                   (UINTN)CurrentAddress, (UINTN)g_PpcContext.Cr,
                   (UINTN)g_PpcContext.Gpr[15], (UINTN)g_PpcContext.Gpr[19],
                   (UINTN)CpuRead32 (g_PpcContext.Gpr[19]),
                   (UINTN)CpuRead32 (g_PpcContext.Gpr[19] + 4u));
        }
        {
            static UINT32 GetCharRetTrace = 0xFFFFFFFFu;
            if (GetCharRetTrace == 0xFFFFFFFFu) GetCharRetTrace = 0u;
            if (CurrentAddress == 0x40B268E8u && GetCharRetTrace < 8u) {
                GetCharRetTrace++;
                Print (L"  GCRET[%u] r8=0x%08x r30=0x%08x lr=0x%08x "
                       L"fifo=%u/%u pend=%u\n",
                       (UINTN)GetCharRetTrace - 1,
                       (UINTN)g_PpcContext.Gpr[8],
                       (UINTN)g_PpcContext.Gpr[30],
                       (UINTN)g_PpcContext.Lr,
                       (UINTN)g_SccRxFifoHead, (UINTN)g_SccRxFifoTail,
                       (UINTN)g_SccRxPending);
            }
        }
        {
            static UINT32 CrBranchTrace = 0xFFFFFFFFu;
            if (CrBranchTrace == 0xFFFFFFFFu) CrBranchTrace = 0u;
            if (CurrentAddress == 0x40B27604u && CrBranchTrace < 8u) {
                CrBranchTrace++;
                Print (L"  CRBR[%u] r16=0x%08x cr=0x%08x cr0eq=%u cr0lt=%u "
                       L"cr0gt=%u\n",
                       (UINTN)CrBranchTrace - 1,
                       (UINTN)g_PpcContext.Gpr[16],
                       (UINTN)g_PpcContext.Cr,
                       (UINTN)((g_PpcContext.Cr >> 30) & 1u),
                       (UINTN)((g_PpcContext.Cr >> 28) & 1u),
                       (UINTN)((g_PpcContext.Cr >> 29) & 1u));
            }
        }
        if (CurrentAddress == 0x40B27624u && CmdProbe < 12u) {
            UINT32 Buf = g_PpcContext.Gpr[1] - 0x960u;
            static UINT32 CmdSeed = 0xFFFFFFFFu;
            if (CmdSeed == 0xFFFFFFFFu) CmdSeed = 0u;
            if (CmdSeed < 8u && g_PpcContext.Gpr[16] == 0u &&
                g_ReadByte(Buf) == 0u) {
                CmdSeed++;
                g_WriteByte(Buf, (UINT8)'g');
                g_WriteByte(Buf + 1u, 0u);
            }
            CmdProbe++;
            Print (L"  CMD[%u] r15=0x%08x buf=0x%08x bytes=%02x %02x %02x %02x "
                   L"%02x %02x %02x %02x r16=0x%08x\n",
                   (UINTN)CmdProbe, (UINTN)g_PpcContext.Gpr[15],
                   (UINTN)Buf, (UINTN)g_ReadByte(Buf), (UINTN)g_ReadByte(Buf + 1u),
                   (UINTN)g_ReadByte(Buf + 2u), (UINTN)g_ReadByte(Buf + 3u),
                   (UINTN)g_ReadByte(Buf + 4u), (UINTN)g_ReadByte(Buf + 5u),
                   (UINTN)g_ReadByte(Buf + 6u), (UINTN)g_ReadByte(Buf + 7u),
                   (UINTN)g_PpcContext.Gpr[16]);
        }
        {
            static UINT32 HandlerRetTrace = 0xFFFFFFFFu;
            if (HandlerRetTrace == 0xFFFFFFFFu) HandlerRetTrace = 0u;
            if (CurrentAddress == 0x40B27628u && HandlerRetTrace < 8u) {
                HandlerRetTrace++;
                Print (L"  HRET[%u] r16=0x%08x lr=0x%08x pc=0x%08x\n",
                       (UINTN)HandlerRetTrace - 1,
                       (UINTN)g_PpcContext.Gpr[16],
                       (UINTN)g_PpcContext.Lr, (UINTN)CurrentAddress);
            }
        }
        {
            static UINT32 TableCmpTrace = 0xFFFFFFFFu;
            if (TableCmpTrace == 0xFFFFFFFFu) TableCmpTrace = 0u;
            if (CurrentAddress == 0x40B27644u && TableCmpTrace < 8u) {
                TableCmpTrace++;
                Print (L"  TCMP[%u] r15=0x%08x r16=0x%08x r17=0x%08x "
                       L"cr=0x%08x lr=0x%08x\n",
                       (UINTN)TableCmpTrace - 1,
                       (UINTN)g_PpcContext.Gpr[15],
                       (UINTN)g_PpcContext.Gpr[16],
                       (UINTN)g_PpcContext.Gpr[17],
                       (UINTN)g_PpcContext.Cr, (UINTN)g_PpcContext.Lr);
            }
        }
        {
            static UINT32 GHandlerTrace = 0xFFFFFFFFu;
            if (GHandlerTrace == 0xFFFFFFFFu) GHandlerTrace = 0u;
            if (CurrentAddress == 0x40B27A0Cu && GHandlerTrace < 8u) {
                GHandlerTrace++;
                Print (L"  GHANDLER[%u] r1=0x%08x r15=0x%08x r16=0x%08x "
                       L"r31=0x%08x lr=0x%08x\n",
                       (UINTN)GHandlerTrace - 1,
                       (UINTN)g_PpcContext.Gpr[1],
                       (UINTN)g_PpcContext.Gpr[15],
                       (UINTN)g_PpcContext.Gpr[16],
                       (UINTN)g_PpcContext.Gpr[31],
                       (UINTN)g_PpcContext.Lr);
            }
        }
        {
            static UINT32 GResumeTrace = 0xFFFFFFFFu;
            if (GResumeTrace == 0xFFFFFFFFu) GResumeTrace = 0u;
            if ((CurrentAddress == 0x40B27A10u ||
                 CurrentAddress == 0x40B27A20u ||
                 CurrentAddress == 0x40B27A44u ||
                 CurrentAddress == 0x40B27A48u ||
                 CurrentAddress == 0x40B27A4Cu ||
                 CurrentAddress == 0x40B27A50u ||
                 CurrentAddress == 0x40B27A70u ||
                 CurrentAddress == 0x40B27A74u) && GResumeTrace < 48u) {
                GResumeTrace++;
                Print (L"  GRESUME[%u] pc=0x%08x r16=0x%08x r31=0x%08x "
                       L"[r1+904]=0x%08x [r1+7B4]=0x%08x cr=0x%08x "
                       L"lr=0x%08x\n",
                       (UINTN)GResumeTrace - 1, (UINTN)CurrentAddress,
                       (UINTN)g_PpcContext.Gpr[16],
                       (UINTN)g_PpcContext.Gpr[31],
                       (UINTN)CpuRead32(g_PpcContext.Gpr[1] + 0x904u),
                       (UINTN)CpuRead32(g_PpcContext.Gpr[1] + 0x7B4u),
                       (UINTN)g_PpcContext.Cr, (UINTN)g_PpcContext.Lr);
            }
        }
        {
            static UINT32 Sprg1EntryTrace = 0xFFFFFFFFu;
            if (Sprg1EntryTrace == 0xFFFFFFFFu) Sprg1EntryTrace = 0u;
            if (CurrentAddress == 0x40B263E0u &&
                g_PpcContext.Lr == 0x40B27574u && Sprg1EntryTrace < 8u) {
                UINT32 S = g_PpcContext.Spr[0x110u];
                UINT32 P = CpuRead32(S - 4u);
                if (KernelFrameValid == 0xFFFFFFFFu) KernelFrameValid = 0u;
                if (KernelFrameValid == 0u) {
                    for (UINT32 R = 0; R < 32u; R++) {
                        KernelFrameGpr[R] = g_PpcContext.Gpr[R];
                    }
                    KernelFrameCr = g_PpcContext.Cr;
                    KernelFrameLr = g_PpcContext.Lr;
                    KernelFrameCtr = g_PpcContext.Ctr;
                    KernelFrameXer = g_PpcContext.Xer;
                    KernelFrameMsr = g_PpcContext.Msr;
                    KernelFrameSrr1 = g_PpcContext.Srr1;
                    for (UINT32 S = 0; S < 16u; S++) {
                        KernelFrameSr[S] = g_PpcContext.Sr[S];
                    }
                    KernelFrameValid = 1u;
                }
                if (KernelResumeAddress == 0xFFFFFFFFu) {
                    KernelResumeAddress = 0x40B11A90u;
                }
                Sprg1EntryTrace++;
                Print (L"  KDBGENT[%u] lr=0x%08x sprg1=0x%08x ptr=0x%08x "
                       L"r1=0x%08x r2=0x%08x r3=0x%08x r8=0x%08x "
                       L"r20=0x%08x r22=0x%08x r23=0x%08x r31=0x%08x "
                       L"lr_save=0x%08x\n",
                       (UINTN)Sprg1EntryTrace - 1, (UINTN)g_PpcContext.Lr,
                       (UINTN)S, (UINTN)P,
                       (UINTN)g_PpcContext.Gpr[1],
                       (UINTN)g_PpcContext.Gpr[2],
                       (UINTN)g_PpcContext.Gpr[3],
                       (UINTN)g_PpcContext.Gpr[8],
                       (UINTN)g_PpcContext.Gpr[20],
                       (UINTN)g_PpcContext.Gpr[22],
                       (UINTN)g_PpcContext.Gpr[23],
                       (UINTN)g_PpcContext.Gpr[31],
                       (UINTN)CpuRead32(P + 0x7B4u));
            }
        }
        {
            static UINT32 KernelCallEntryTrace = 0xFFFFFFFFu;
            if (KernelCallEntryTrace == 0xFFFFFFFFu) KernelCallEntryTrace = 0u;
            if ((ResumeKernelArmed == 1u ||
                 g_PpcContext.Lr == 0x40B12224u) &&
                CurrentAddress == 0x40B263E0u &&
                g_PpcContext.Lr < 0x40B27500u) {
                for (UINT32 R = 0; R < 32u; R++) {
                    KernelFrameGpr[R] = g_PpcContext.Gpr[R];
                }
                KernelFrameCr = g_PpcContext.Cr;
                KernelFrameLr = g_PpcContext.Lr;
                KernelFrameCtr = g_PpcContext.Ctr;
                KernelFrameXer = g_PpcContext.Xer;
                KernelFrameMsr = g_PpcContext.Msr;
                KernelFrameSrr1 = g_PpcContext.Srr1;
                for (UINT32 S = 0; S < 16u; S++) {
                    KernelFrameSr[S] = g_PpcContext.Sr[S];
                }
                KernelFrameValid = 1u;
                KernelResumeAddress = g_PpcContext.Lr;
                if (g_PpcContext.Lr == 0x40B12224u) {
                    g_PrimePutsReset = 1u;
                }
                if (KernelCallEntryTrace < 16u) {
                    KernelCallEntryTrace++;
                    Print (L"  KCALLENT[%u] lr=0x%08x r1=0x%08x r2=0x%08x "
                           L"r8=0x%08x r28=0x%08x cr=0x%08x msr=0x%08x "
                           L"base=0x%08x lock=0x%08x str=0x%08x "
                           L"bytes=%02x %02x %02x %02x\n",
                           (UINTN)KernelCallEntryTrace - 1,
                           (UINTN)g_PpcContext.Lr,
                           (UINTN)g_PpcContext.Gpr[1],
                           (UINTN)g_PpcContext.Gpr[2],
                           (UINTN)g_PpcContext.Gpr[8],
                           (UINTN)g_PpcContext.Gpr[28],
                           (UINTN)g_PpcContext.Cr,
                           (UINTN)g_PpcContext.Msr,
                           (UINTN)CpuRead32(g_PpcContext.Gpr[1] - 0x900u),
                           (UINTN)CpuRead32(g_PpcContext.Gpr[1] - 0xAF0u),
                           (UINTN)CpuRead32(g_PpcContext.Gpr[8]),
                           (UINTN)g_ReadByte(g_PpcContext.Gpr[8]),
                           (UINTN)g_ReadByte(g_PpcContext.Gpr[8] + 1u),
                           (UINTN)g_ReadByte(g_PpcContext.Gpr[8] + 2u),
                           (UINTN)g_ReadByte(g_PpcContext.Gpr[8] + 3u));
                }
            }
        }
        {
            static UINT32 LateDbgEntryTrace = 0xFFFFFFFFu;
            if (LateDbgEntryTrace == 0xFFFFFFFFu) LateDbgEntryTrace = 0u;
            if (LateDbgEntryTrace < 16u && ResumeKernelArmed == 1u &&
                CurrentAddress == 0x40B263E0u &&
                g_PpcContext.Lr != 0x40B27574u) {
                UINT32 S = g_PpcContext.Spr[0x110u];
                UINT32 P = CpuRead32(S - 4u);
                LateDbgEntryTrace++;
                Print (L"  LATEENT[%u] lr=0x%08x sprg1=0x%08x ptr=0x%08x "
                       L"srr0=0x%08x r1=0x%08x r2=0x%08x r8=0x%08x "
                       L"r28=0x%08x cr=0x%08x\n",
                       (UINTN)LateDbgEntryTrace - 1,
                       (UINTN)g_PpcContext.Lr, (UINTN)S, (UINTN)P,
                       (UINTN)CpuRead32(P + 0x7B4u),
                       (UINTN)g_PpcContext.Gpr[1],
                       (UINTN)g_PpcContext.Gpr[2],
                       (UINTN)g_PpcContext.Gpr[8],
                       (UINTN)g_PpcContext.Gpr[28],
                       (UINTN)g_PpcContext.Cr);
            }
        }
        {
            static UINT32 DbgEntryTrace = 0xFFFFFFFFu;
            if (DbgEntryTrace == 0xFFFFFFFFu) DbgEntryTrace = 0u;
            if (CurrentAddress == 0x40B272E0u && DbgEntryTrace < 16u) {
                DbgEntryTrace++;
                Print (L"  DBGENTRY[%u] lr=0x%08x r1=0x%08x r2=0x%08x "
                       L"r3=0x%08x r8=0x%08x r20=0x%08x r22=0x%08x "
                       L"r23=0x%08x r31=0x%08x\n",
                       (UINTN)DbgEntryTrace - 1, (UINTN)g_PpcContext.Lr,
                       (UINTN)g_PpcContext.Gpr[1],
                       (UINTN)g_PpcContext.Gpr[2],
                       (UINTN)g_PpcContext.Gpr[3],
                       (UINTN)g_PpcContext.Gpr[8],
                       (UINTN)g_PpcContext.Gpr[20],
                       (UINTN)g_PpcContext.Gpr[22],
                       (UINTN)g_PpcContext.Gpr[23],
                       (UINTN)g_PpcContext.Gpr[31]);
            }
        }
        {
            static UINT32 NestedDbgTrace = 0xFFFFFFFFu;
            static UINT32 NestedDbgArmed = 0xFFFFFFFFu;
            if (NestedDbgTrace == 0xFFFFFFFFu) NestedDbgTrace = 0u;
            if (NestedDbgArmed == 0xFFFFFFFFu) NestedDbgArmed = 0u;
            if (CurrentAddress == 0x40B272E0u &&
                g_PpcContext.Lr == 0x40B27A94u) {
                NestedDbgArmed = 1u;
            }
            if (NestedDbgArmed == 1u && NestedDbgTrace < 64u) {
                NestedDbgTrace++;
                Print (L"  NESTDBG[%u] pc=0x%08x lr=0x%08x r1=0x%08x "
                       L"r24=0x%08x r30=0x%08x cr=0x%08x\n",
                       (UINTN)NestedDbgTrace - 1, (UINTN)CurrentAddress,
                       (UINTN)g_PpcContext.Lr, (UINTN)g_PpcContext.Gpr[1],
                       (UINTN)g_PpcContext.Gpr[24],
                       (UINTN)g_PpcContext.Gpr[30],
                       (UINTN)g_PpcContext.Cr);
            }
        }
        {
            if (ResumeKernelTrace == 0xFFFFFFFFu) ResumeKernelTrace = 0u;
            if (ResumeKernelArmed == 0xFFFFFFFFu) ResumeKernelArmed = 0u;
            if (CurrentAddress == 0x40B27A74u) ResumeKernelArmed = 1u;
            if (ResumeKernelArmed == 1u && ResumeKernelTrace < 1024u) {
                ResumeKernelTrace++;
                Print (L"  RESKERN[%u] pc=0x%08x lr=0x%08x r1=0x%08x "
                       L"r2=0x%08x r3=0x%08x r8=0x%08x r22=0x%08x "
                       L"r28=0x%08x cr=0x%08x msr=0x%08x\n",
                       (UINTN)ResumeKernelTrace - 1, (UINTN)CurrentAddress,
                       (UINTN)g_PpcContext.Lr, (UINTN)g_PpcContext.Gpr[1],
                       (UINTN)g_PpcContext.Gpr[2],
                       (UINTN)g_PpcContext.Gpr[3],
                       (UINTN)g_PpcContext.Gpr[8],
                       (UINTN)g_PpcContext.Gpr[22],
                       (UINTN)g_PpcContext.Gpr[28],
                       (UINTN)g_PpcContext.Cr,
                       (UINTN)g_PpcContext.Msr);
            }
        }
        {
            static UINT32 PrimeCallTrace = 0xFFFFFFFFu;
            if (PrimeCallTrace == 0xFFFFFFFFu) PrimeCallTrace = 0u;
            if (CurrentAddress == 0x40B121F4u && PrimeCallTrace < 16u) {
                PrimeCallTrace++;
                Print (L"  PRIMCALL[%u] r1=0x%08x r2=0x%08x r3=0x%08x "
                       L"lr=0x%08x cr=0x%08x\n",
                       (UINTN)PrimeCallTrace - 1,
                       (UINTN)g_PpcContext.Gpr[1],
                       (UINTN)g_PpcContext.Gpr[2],
                       (UINTN)g_PpcContext.Gpr[3],
                       (UINTN)g_PpcContext.Lr,
                       (UINTN)g_PpcContext.Cr);
            }
        }
        {
            static UINT32 ResumeTailFix = 0xFFFFFFFFu;
            if (ResumeTailFix == 0xFFFFFFFFu) ResumeTailFix = 0u;
            if (ResumeTailFix < 8u && CurrentAddress == 0x40B27A74u) {
                ResumeTailFix++;
                Print (L"  RESTAIL[%u] r1=0x%08x rom=0x%08x -> 0x%08x\n",
                       (UINTN)ResumeTailFix - 1,
                       (UINTN)g_PpcContext.Gpr[1],
                       (UINTN)CpuRead32(0x40B269E0u),
                       (UINTN)KernelResumeAddress);
                g_PpcContext.Lr = KernelResumeAddress;
                *NextAddress = KernelResumeAddress;
                return EFI_SUCCESS;
            }
        }
        {
            static UINT32 KernelFrameRestore = 0xFFFFFFFFu;
            if (KernelFrameRestore == 0xFFFFFFFFu) KernelFrameRestore = 0u;
            if (KernelFrameRestore < 8u && KernelFrameValid == 1u &&
                CurrentAddress == 0x40B27A70u) {
                UINT32 P = CpuRead32(g_PpcContext.Gpr[1] - 4u);
                KernelFrameRestore++;
                for (UINT32 R = 2; R < 32u; R++) {
                    CpuWrite32(P + 0x708u + ((R - 2u) << 2),
                               KernelFrameGpr[R]);
                }
                CpuWrite32(P + 0x780u, KernelFrameCr);
                CpuWrite32(P + 0x788u, KernelFrameXer);
                CpuWrite32(P + 0x790u, KernelFrameCtr);
                CpuWrite32(P + 0x7A8u, KernelFrameLr);
                for (UINT32 S = 0; S < 16u; S++) {
                    CpuWrite32(P + 0x7C0u + (S << 2), KernelFrameSr[S]);
                }
                CpuWrite32(P + 0x7B4u, KernelFrameSrr1);
                CpuWrite32(P + 0x7BCu, KernelFrameMsr & ~0x30u);
                Print (L"  KFRAME[%u] ptr=0x%08x r2=0x%08x r28=0x%08x "
                       L"r28mem=0x%08x r31=0x%08x lr=0x%08x\n",
                       (UINTN)KernelFrameRestore - 1, (UINTN)P,
                       (UINTN)KernelFrameGpr[2],
                       (UINTN)KernelFrameGpr[28],
                       (UINTN)CpuRead32(P + 0x770u),
                       (UINTN)KernelFrameGpr[31],
                       (UINTN)KernelFrameLr);
            }
        }
        {
            static UINT32 ResumeFrameTrace = 0xFFFFFFFFu;
            if (ResumeFrameTrace == 0xFFFFFFFFu) ResumeFrameTrace = 0u;
            if (CurrentAddress == 0x40B27A70u && ResumeFrameTrace < 4u) {
                UINT32 F = g_PpcContext.Gpr[1];
                ResumeFrameTrace++;
                Print (L"  RESFRAME[%u] r1=0x%08x r2=0x%08x r3=0x%08x "
                       L"r8=0x%08x r20=0x%08x r22=0x%08x r23=0x%08x "
                       L"r31=0x%08x srr0=0x%08x\n",
                       (UINTN)ResumeFrameTrace - 1, (UINTN)F,
                       (UINTN)CpuRead32(F + 0x708u),
                       (UINTN)CpuRead32(F + 0x70Cu),
                       (UINTN)CpuRead32(F + 0x720u),
                       (UINTN)CpuRead32(F + 0x750u),
                       (UINTN)CpuRead32(F + 0x758u),
                       (UINTN)CpuRead32(F + 0x75Cu),
                       (UINTN)CpuRead32(F + 0x77Cu),
                       (UINTN)CpuRead32(F + 0x7B4u));
            }
        }
        {
            static UINT32 RestoreFrameTrace = 0xFFFFFFFFu;
            if (RestoreFrameTrace == 0xFFFFFFFFu) RestoreFrameTrace = 0u;
            if (CurrentAddress == 0x40B27A70u && RestoreFrameTrace < 4u) {
                UINT32 P = CpuRead32(g_PpcContext.Gpr[1] - 4u);
                RestoreFrameTrace++;
                Print (L"  RSTFRAME[%u] ptr=0x%08x r2=0x%08x r3=0x%08x "
                       L"r8=0x%08x r20=0x%08x r22=0x%08x r23=0x%08x "
                       L"r31=0x%08x srr0=0x%08x\n",
                       (UINTN)RestoreFrameTrace - 1, (UINTN)P,
                       (UINTN)CpuRead32(P + 0x708u),
                       (UINTN)CpuRead32(P + 0x70Cu),
                       (UINTN)CpuRead32(P + 0x720u),
                       (UINTN)CpuRead32(P + 0x750u),
                       (UINTN)CpuRead32(P + 0x758u),
                       (UINTN)CpuRead32(P + 0x75Cu),
                       (UINTN)CpuRead32(P + 0x77Cu),
                       (UINTN)CpuRead32(P + 0x7B4u));
            }
        }
        {
            static UINT32 ResumeAddrFix = 0xFFFFFFFFu;
            if (ResumeAddrFix == 0xFFFFFFFFu) ResumeAddrFix = 0u;
            if (ResumeAddrFix < 16u && CurrentAddress == 0x40B27A10u &&
                g_PpcContext.Gpr[16] == 0u) {
                UINT32 SavedSrr0 =
                    CpuRead32(g_PpcContext.Gpr[1] + 0x7B4u);
                UINT32 ResumeAddr =
                    CpuRead32(g_PpcContext.Gpr[1] + 0x904u);
                if (SavedSrr0 >= 0x40800000u && SavedSrr0 < 0x40C00000u &&
                    ResumeAddr != SavedSrr0) {
                    ResumeAddrFix++;
                    CpuWrite32(g_PpcContext.Gpr[1] + 0x904u, SavedSrr0);
                    CpuWrite32(g_PpcContext.Gpr[1] + 0x7B4u, SavedSrr0);
                    Print (L"  RESUMEFIX[%u] old=0x%08x new=0x%08x saved=0x%08x src=srr0\n",
                           (UINTN)ResumeAddrFix - 1, (UINTN)ResumeAddr,
                           (UINTN)SavedSrr0, (UINTN)SavedSrr0);
                } else if (ResumeAddr >= 0x40B26300u &&
                           ResumeAddr < 0x40B28A00u &&
                           KernelResumeAddress >= 0x40800000u &&
                           KernelResumeAddress < 0x40C00000u &&
                           SavedSrr0 != KernelResumeAddress) {
                    ResumeAddrFix++;
                    g_NkKernelResumeRepairs++;
                    CpuWrite32(g_PpcContext.Gpr[1] + 0x904u,
                               KernelResumeAddress);
                    CpuWrite32(g_PpcContext.Gpr[1] + 0x7B4u,
                               KernelResumeAddress);
                    Print (L"  RESUMEFIX[%u] old=0x%08x new=0x%08x saved=0x%08x src=kernel\n",
                           (UINTN)ResumeAddrFix - 1, (UINTN)ResumeAddr,
                           (UINTN)KernelResumeAddress, (UINTN)SavedSrr0);
                }
            }
        }
        {
            static UINT32 HexPrintTrace = 0xFFFFFFFFu;
            static UINT32 ResumeHexArmed = 0xFFFFFFFFu;
            if (HexPrintTrace == 0xFFFFFFFFu) HexPrintTrace = 0u;
            if (ResumeHexArmed == 0xFFFFFFFFu) ResumeHexArmed = 0u;
            if (CurrentAddress == 0x40B267ACu &&
                g_PpcContext.Lr == 0x40B27A50u) {
                ResumeHexArmed = 1u;
            }
            if (ResumeHexArmed == 1u &&
                (CurrentAddress == 0x40B267ACu ||
                 CurrentAddress == 0x40B267ECu ||
                 CurrentAddress == 0x40B2680Cu ||
                 CurrentAddress == 0x40B26830u ||
                 CurrentAddress == 0x40B2687Cu ||
                 CurrentAddress == 0x40B26520u ||
                 CurrentAddress == 0x40B265BCu ||
                 CurrentAddress == 0x40B265C4u ||
                 CurrentAddress == 0x40B265CCu ||
                 CurrentAddress == 0x40B265E8u) &&
                HexPrintTrace < 64u) {
                HexPrintTrace++;
                Print (L"  HEXPRINT[%u] pc=0x%08x r8=0x%08x r24=0x%08x "
                       L"r28=0x%08x cr=0x%08x lr=0x%08x\n",
                       (UINTN)HexPrintTrace - 1, (UINTN)CurrentAddress,
                       (UINTN)g_PpcContext.Gpr[8],
                       (UINTN)g_PpcContext.Gpr[24],
                       (UINTN)g_PpcContext.Gpr[28],
                       (UINTN)g_PpcContext.Cr, (UINTN)g_PpcContext.Lr);
            }
        }
        if (CurrentAddress == 0x40B268D4u && IdlePollProbe < 8u) {
            UINT32 Ch = (UINT32)g_PpcContext.Gpr[28];
            IdlePollProbe++;
            Print (L"  IDLEPOLL[%u] r1=0x%08x ch=0x%08x r31=0x%08x "
                   L"ch[0]=%02x ch[2]=%02x ch[6]=%02x [r1-900]=0x%08x "
                   L"[F3000050]=0x%08x scc=%u msr=0x%08x\n",
                   (UINTN)IdlePollProbe, (UINTN)g_PpcContext.Gpr[1],
                   (UINTN)Ch, (UINTN)g_PpcContext.Gpr[31],
                   (UINTN)g_ReadByte(Ch), (UINTN)g_ReadByte(Ch + 2u),
                   (UINTN)g_ReadByte(Ch + 6u),
                   (UINTN)CpuRead32(g_PpcContext.Gpr[1] - 0x900u),
                   (UINTN)CpuRead32(0xF3000050u),
                   (UINTN)PpcSccHasData(), (UINTN)g_PpcContext.Msr);
        }
        if ((Seq % 10000u) == 0u) {
            Print (L"  PPCSAMPLE[%u] cur=0x%08x pc=0x%08x lr=0x%08x "
                   L"r24=0x%08x srr0=0x%08x instr=0x%08x\n",
                   (UINTN)Seq, (UINTN)CurrentAddress, (UINTN)g_PpcContext.Pc,
                   (UINTN)g_PpcContext.Lr, (UINTN)g_PpcContext.Gpr[24],
                   (UINTN)g_PpcContext.Srr0, (UINTN)w);
        }
        if (g_C4ScreenInstalled != 0u && g_DrNativeHandoff == 0u &&
            g_C5SteerArmed == 0u) {
            UINT32 Low24 = g_PpcContext.Gpr[24] & 0xFFFFFFFFu;
            if (Low24 >= 2u && Low24 < 0x100u) {
                g_C5SteerArmed = 1u;
                g_DrNativeSteer = 1u;
                Print(L"  C5STEER[0] lowpc=0x%08x cur=0x%08x seq=%u\n",
                      (UINTN)Low24, (UINTN)CurrentAddress, (UINTN)Seq);
            }
        }
    }
    // Fork/decoder reachability probes: prove whether the resumed fork prologue
    // (NAT_F0_AT(0x1B4A0)) actually calls its bookkeeping (0x4672c), the
    // decompressor (0x8fdc / decoder 0x3873C), or runs its own code at all.
    if (CurrentAddress >= NAT_F0_AT(0x1B4A0u) &&
        CurrentAddress <  NAT_F0_AT(0x1B620u)) {
        if (g_ForkFirst == 0xFFFFFFFFu) g_ForkFirst = CurrentAddress;
        g_ForkLast = CurrentAddress;
        g_ForkRingPc[g_ForkRingN & 31u] = CurrentAddress;
        g_ForkRingN++;
        g_ForkInstr++;
    }
    if (CurrentAddress >= NAT_F0_AT(0x383E0u) && CurrentAddress < NAT_F0_AT(0x385E0u)) g_DecInstr++;
    if (CurrentAddress == NAT_F0_AT(0x4640Cu)) g_Call4672c++;
    if (CurrentAddress == NAT_F0_AT(0x8CBCu)) g_Call8fdc++;
    if (CurrentAddress >= NAT_F0_CODE_BASE && CurrentAddress < NAT_F0_CODE_BASE + 0xCE0u) g_LowCode++;
    if (CurrentAddress >= NAT_F0_AT(0x14BE0u) && CurrentAddress < NAT_F0_AT(0x14EE0u)) g_Dec14F++;
    // ---- DIAGSTUB: break the System-fork epilogue self-loop @0x100000 ----
    // The System data fork is mirrored into low RAM, so the ROM glue's diag
    // target 0x100000 lands in fork bytes that decode as a leaf epilogue:
    //   0x100000 lwz r0,8(r1) / 0x100004 mtlr r0
    //   0x100008 lwz r31,-4(r1) / 0x10000C blr
    // and [r1+8] holds 0x100000 itself, so the stub blr's to itself forever.
    // Intercept at the instruction level (fires from any dispatch loop) and
    // resume the ROM's common 68K DR dispatch instead. One-shot.
    if (g_DrNativeHandoff == 0 &&
        CurrentAddress >= 0x00100000u && CurrentAddress < 0x00100010u) {
        static UINT32 DiagStubExec = 0;
        if (DiagStubExec < 4) {
            DiagStubExec++;
            Print(L"  DIAGSTUB-EXEC[%u] @0x%08x Instr=0x%08x LR=0x%08x "
                  L"r1=0x%08x [r1+8]=0x%08x -> 0x40B67C60\n",
                  DiagStubExec, CurrentAddress, w,
                  g_PpcContext.Lr, g_PpcContext.Gpr[1],
                  CpuRead32((g_PpcContext.Gpr[1] & 0xFFFFFFFFu) + 8u));
            // Native-fix investigation: replay the last 64 executed PCs so the
            // call/return path that lands the fork on this epilogue is visible.
            {
                UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                Print(L"  DIAGSTUB-CTX r3=0x%08x r12=0x%08x r29=0x%08x "
                      L"r30=0x%08x r31=0x%08x LR=0x%08x CTR=0x%08x "
                      L"[r1]=0x%08x [r1+4]=0x%08x [r1+8]=0x%08x "
                      L"[r1+12]=0x%08x\n",
                      g_PpcContext.Gpr[3] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[12] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[29] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[30] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[31] & 0xFFFFFFFF,
                      g_PpcContext.Lr & 0xFFFFFFFF,
                      g_PpcContext.Ctr & 0xFFFFFFFF,
                      CpuRead32(R1), CpuRead32(R1 + 4),
                      CpuRead32(R1 + 8), CpuRead32(R1 + 12));
                Print(L"  DIAGSTUB-ROM 40B67C60:");
                {
                    UINT32 a;
                    for (a = 0x40B67C60u; a <= 0x40B67D08u; a += 4)
                        Print(L" %08x", CpuRead32(a));
                    Print(L"\n  DIAGSTUB-ROM 40BA7680:");
                    for (a = 0x40BA7680u; a <= 0x40BA76A0u; a += 4)
                        Print(L" %08x", CpuRead32(a));
                    Print(L"\n  DIAGSTUB-ROM 40B902E0:");
                    for (a = 0x40B902E0u; a <= 0x40B90310u; a += 4)
                        Print(L" %08x", CpuRead32(a));
                    Print(L"\n  DIAGSTUB-SLOT [0x2AE]=0x%08x [0x698]=0x%08x "
                          L"[0x2B0]=0x%08x [0x2B4]=0x%08x [0x96000]=0x%08x "
                          L"[0x58C]=0x%08x [0xFB8]=0x%08x "
                          L"[forkentry]=0x%08x\n",
                          CpuRead32(0x2AE), CpuRead32(0x698),
                          CpuRead32(0x2B0), CpuRead32(0x2B4),
                          CpuRead32(0x96000), CpuRead32(0x58C),
                          CpuRead32(0xFB8), CpuRead32(NAT_F0_AT(0x1B4A0u)));
                }
                Print(L"  DIAGSTUB-PATH");
                {
                    UINT32 k = PollRingIdx & 63u;
                    for (UINT32 d = 0; d < 64; d++) {
                        UINT32 p = PollRing[(k - 1 - d) & 63u];
                        Print(L" %08x", p);
                        if ((d & 7) == 7) Print(L"\n  DIAGSTUB-PATH :");
                    }
                }
                Print(L"\n");
            }
        }
        g_PpcContext.Lr = 0x40B67C60u;
        g_PpcContext.Pc = 0x40B67C60u;
        *NextAddress = 0x40B67C60u;
        return EFI_SUCCESS;
    }
    // ---- D127388: capture the first entry into the fork QD reader loop ----
    {
        static UINT32 D127PrevPc = 0;
        static UINT32 D127PrevIn = 0;
        static UINT32 D127Done   = 0;
        if (D127Done == 0 && CurrentAddress >= 0x00127388u &&
            CurrentAddress < 0x001273C0u) {
            UINT32 R1  = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            UINT32 R12 = g_PpcContext.Gpr[12] & 0xFFFFFFFFu;
            D127Done = 1;
            Print(L"  D127388 first PC=0x%08x prevPc=0x%08x prevIn=0x%08x "
                  L"LR=0x%08x CTR=0x%08x r1=0x%08x r3=0x%08x r12=0x%08x "
                  L"[r12+4]=0x%08x [r12+8]=0x%08x r24=0x%08x "
                  L"[r1-18]=0x%08x [r1-14]=0x%08x\n",
                  CurrentAddress, D127PrevPc, D127PrevIn, g_PpcContext.Lr,
                  g_PpcContext.Ctr, R1, g_PpcContext.Gpr[3], R12,
                  CpuRead32(R12 + 4u), CpuRead32(R12 + 8u), g_PpcContext.Gpr[24],
                  CpuRead32(R1 - 0x18u), CpuRead32(R1 - 0x14u));
        }
        D127PrevIn = w;
        D127PrevPc = CurrentAddress;
    }
    // ---- DWIN: trace LR/CTR/r24 transitions inside the DR dispatch window ----
    {
        static UINT32 DwinLastLr = 0xFFFFFFFFu;
        static UINT32 DwinN      = 0;
        if (CurrentAddress >= 0x40B67C60u && CurrentAddress < 0x40B67C80u &&
            g_PpcContext.Lr != DwinLastLr && DwinN < 48u) {
            DwinN++;
            Print(L"  DWIN[%u] PC=0x%08x LR=0x%08x CTR=0x%08x r24=0x%08x "
                  L"r27=0x%08x CR=0x%08x\n",
                  DwinN, CurrentAddress, g_PpcContext.Lr, g_PpcContext.Ctr,
                  g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[27] & 0xFFFFFFFFu, g_PpcContext.Cr);
            DwinLastLr = g_PpcContext.Lr;
        }
    }
    // All floating-point instructions (opcodes 48-55, 59, 63) require MSR[FP].
    // With the bit clear the FP-unavailable exception is raised (vector 0x800);
    // the OS handler sets MSR[FP] and re-executes. The reserved FP opcodes
    // (56-58, 60-62) stay EFI_UNSUPPORTED.
    if (Op == 48 || Op == 49 || Op == 50 || Op == 51 || Op == 52 || Op == 53 ||
        Op == 54 || Op == 55 || Op == 59 || Op == 63) {
        if (!(g_PpcContext.Msr & PPC_MSR_FP)) {
            g_PpcContext.ExceptionPending = PPC_EXCEPTION_FP_UNAVAILABLE;
            g_PpcContext.Srr0 = CurrentAddress;
            g_PpcContext.Srr1 = g_PpcContext.Msr;
            *NextAddress = CurrentAddress;
            return EFI_SUCCESS;
        }
    }
    // EMUL_OP marker interception (SheepShaver-faithful opcode-dispatch-table
    // shortcuts). The DR's 68K opcode slots for the EMUL_OP extended opcodes
    // (0xFE40..) are patched to `PPC_EMUL_OP_MARKER | n` ("mulli r0,r0,n").
    // When the DR dispatches such an opcode it branches to the slot and the
    // interpreter services the selector through the host device layer, then
    // resumes the DR emulator loop at the slot's `b 0x366084` continuation
    // (PC 0x40B66084, the post-fetch loop glue that persists r27 and loops).
    // r24/r27 are left untouched: the DR has already fetched the marker word.
    if (CurrentAddress >= PPC_EMUL_OP_DISPATCH_GUEST_BASE &&
        CurrentAddress <  PPC_EMUL_OP_DISPATCH_GUEST_END &&
        (w & 0xFFFF0000u) == PPC_EMUL_OP_MARKER) {
        UINT32 N = w & 0xFFFFu;
        if (N >= 3) {
            EmulOpDispatch(N - 3);
        }
        // Markers 0..2 (EMUL_RETURN/EXEC_RETURN/EXEC_NATIVE) are control
        // words the retired entry-machinery supplied; re-entering the loop is
        // the correct continuation for those too.
        *NextAddress = PPC_NEW_WORLD_ROM_GUEST_BASE + 0x366084;
        return EFI_SUCCESS;
    }
    switch (Op) {
    case 4:  // AltiVec VX/VA-form (opcode 4)
        {
            EFI_STATUS VecStatus = PpcExecuteVectorOp(w);
            if (EFI_ERROR(VecStatus)) {
                return VecStatus;
            }
            *NextAddress = Next;
            return EFI_SUCCESS;
        }
    case 3:  // twi
        if (PpcTrapCondition((w >> 21) & 0x1F, g_PpcContext.Gpr[RA(w)], SIMM(w))) {
            g_PpcContext.ExceptionPending = PPC_EXCEPTION_TRAP;
            g_PpcContext.Srr0 = CurrentAddress;
            g_PpcContext.Srr1 = g_PpcContext.Msr;
        }
        break;
    case 7:  // mulli
        g_PpcContext.Gpr[RD(w)] =
            (UINT32)((INT64)(INT32)g_PpcContext.Gpr[RA(w)] * (INT64)(INT32)SIMM(w));
        break;
    case 8:  // subfic
        {
            UINT32 Ca;
            g_PpcContext.Gpr[RD(w)] = PpcDoSub(g_PpcContext.Gpr[RA(w)], SIMM(w), 0, &Ca, NULL);
            PpcSetXerCarry(Ca);
        }
        break;
    case 9:  // dozi (601/POWER: RT = (RA > SIMM) ? 0 : SIMM - RA)
        if ((INT32)g_PpcContext.Gpr[RA(w)] > (INT32)SIMM(w)) {
            g_PpcContext.Gpr[RD(w)] = 0;
        } else {
            g_PpcContext.Gpr[RD(w)] = (UINT32)((INT32)SIMM(w) - (INT32)g_PpcContext.Gpr[RA(w)]);
        }
        break;
    case 10: // cmpli
        PpcDoCompare((w >> 23) & 0x7, g_PpcContext.Gpr[RA(w)], UIMM(w), FALSE);
        break;
    case 11: // cmpi
        PpcDoCompare((w >> 23) & 0x7, g_PpcContext.Gpr[RA(w)], SIMM(w), TRUE);
        break;
    case 12: // addic (no Rc)
    case 13: // addic.
        {
            UINT32 Ca;
            g_PpcContext.Gpr[RD(w)] = PpcDoAdd(g_PpcContext.Gpr[RA(w)], SIMM(w), 0, &Ca, NULL);
            PpcSetXerCarry(Ca);
            if (Op == 13) {
                PpcSetCr0FromResult(g_PpcContext.Gpr[RD(w)]);
            }
        }
        break;
    case 14: // addi / li
        g_PpcContext.Gpr[RD(w)] =
            (RA(w) == 0 ? 0 : g_PpcContext.Gpr[RA(w)]) + SIMM(w);
        break;
    case 15: // addis / lis
        g_PpcContext.Gpr[RD(w)] =
            (RA(w) == 0 ? 0 : g_PpcContext.Gpr[RA(w)]) + (SIMM(w) << 16);
        break;
    case 16: // bc / bcl / bca / bcla
        if (LK(w)) {
            g_PpcContext.Lr = CurrentAddress + 4;
        }
        if (PpcBranchTaken(BO(w), BI(w))) {
            Next = AA(w) ? BD(w) : CurrentAddress + BD(w);
            // MKRDYCALL: who branches to MakeReady? The runtime image is patched
            // at load so a static scan is unreliable, and hand-decoding the 24-bit
            // displacement is easy to get wrong; intercept the target the
            // interpreter already computed instead.
            if (Next >= 0x40B22D40u && Next <= 0x40B22D48u && g_MkrdyAny < 48) {
                g_MkrdyAny++;
                if (Next == 0x40B22D40u || Next == 0x40B22D44u) {
                    g_MkrdyCalls++;
                }
                Print(L"  MKRDYCALL bc  from=0x%08x to=0x%08x r1=0x%08x "
                      L"r3=0x%08x r4=0x%08x r5=0x%08x\n",
                      CurrentAddress, Next, g_PpcContext.Gpr[1],
                      g_PpcContext.Gpr[3], g_PpcContext.Gpr[4],
                      g_PpcContext.Gpr[5]);
            }
        }
        break;
    case 17: // sc
        g_PpcContext.ExceptionPending = PPC_EXCEPTION_SYSTEM_CALL;
        g_PpcContext.Srr0 = CurrentAddress + 4;
        // `Srr1 = MSR` is only right at top level. The NK idle sell runs the
        // idle task as a *subroutine of the decrementer handler*: DEC entry
        // masks EE (MSR 0x00001000), then the NK scheduler at 0x40B22F18
        // does `mtlr 0x40B24F04; blr` into the idle task. The idle task's
        // `sc 0x2E` is therefore a *nested* synchronous exception, and
        // overwriting SRR1 with the in-handler MSR throws away the enclosing
        // DEC handler's saved pair (SRR0 = 0x40B24F04, SRR1 = 0x00009002,
        // EE set). The soft-fn stub seeded at 0xBDFC..0xBE10 ends in a bare
        // `rfi`, so it can only restore what SRR0/SRR1 still hold -- and the
        // idle task came back with EE permanently clear, leaving no DEC and no
        // EXT and pinning the `sc 0x2E` pending-wake mask at 0xF3000050 to
        // zero forever.
        //
        // That chain is what the trace pins down exactly: rfi @0x40B24524
        // restores MSR 0x00025030 -> 0x00009002 (EE=1), the DEC is re-armed
        // and fires at 0x40B24F04 (SRR0/SRR1 = 0x40B24F04 / 0x00009002), the
        // scheduler blr's into the idle task, and then EXC 0xC00 shows SRR1
        // already 0x00001000 before rfi @0xBE10 reports 0x1000 -> 0x1000 EE=0.
        //
        // Only the precise nesting case is corrected: live MSR has EE clear
        // while the pending SRR1 still has it set, i.e. we are inside a
        // handler that was itself entered with interrupts enabled. SRR0 still
        // advances to EA+4 so the `sc` resumes at the instruction after it,
        // and SRR1 carries the outer MSR so the stub's `rfi` restores EE.
        // Real hardware drops this too, which is why the ROM's own KCall glue
        // has to save and restore SRR0/SRR1 around its dispatch; the stub
        // seeded at 0xBDFC has no such frame, so the emulator carries it here.
        if ((g_PpcContext.Msr & PPC_MSR_EE) || !(g_PpcContext.Srr1 & PPC_MSR_EE)) {
            g_PpcContext.Srr1 = g_PpcContext.Msr;
        }
        break;
    case 18: // b / bl / ba / bla
        if (LK(w)) {
            g_PpcContext.Lr = CurrentAddress + 4;
        }
        Next = AA(w) ? LI(w) : CurrentAddress + LI(w);
        if (Next >= 0x40B22D40u && Next <= 0x40B22D48u && g_MkrdyAny < 48) {
            g_MkrdyAny++;
            if (Next == 0x40B22D40u || Next == 0x40B22D44u) {
                g_MkrdyCalls++;
            }
            Print(L"  MKRDYCALL %s from=0x%08x to=0x%08x r1=0x%08x "
                  L"r3=0x%08x r4=0x%08x r5=0x%08x\n",
                  LK(w) ? L"bl" : L"b", CurrentAddress, Next,
                  g_PpcContext.Gpr[1], g_PpcContext.Gpr[3],
                  g_PpcContext.Gpr[4], g_PpcContext.Gpr[5]);
        }
        break;
    case 19: // XL-form
        switch (XO10(w)) {
        case XO19_MCRF:  // mcrf crfD, crfS
            PpcSetCrField((w >> 23) & 0x7, PpcGetCrField((w >> 18) & 0x7));
            break;
        case XO19_BCLR:  // blr / blrl / bclr / bclrl
            {
                UINT32 Target = g_PpcContext.Lr;
                BOOLEAN DrDead = (CurrentAddress == 0x40B6D12Cu) &&
                                 ((Target & 0xFF000000u) == 0x3C000000u) &&
                                 g_DrNativeHandoff != 0;
                // The DR dispatch hub branches to the "handler" it loaded
                // from [r31+0x814]; the diag image carries 0x3C840007 there
                // and nothing maps that window, so complete the call to its
                // own return slot (branch-on-CR recovery at 0x40B6D130).
                if (DrDead) {
                    Target = CurrentAddress + 4;
                }
                if (LK(w)) {
                    g_PpcContext.Lr = CurrentAddress + 4;
                }
                if (PpcBranchTaken(BO(w), BI(w))) {
                    Next = Target;
                }
            }
            break;
        case XO19_RFI:  // rfi
            if (CurrentAddress == 0x40B24524u && g_NkAutoResumeDone &&
                g_DrBootPcSeeded &&
                (g_PpcContext.Srr0 == 0 ||
                 g_PpcContext.Srr0 == 0x40B126E8u)) {
                g_PpcContext.Gpr[24] = 0x4080002Au;
            }
            // ---- DR-bootstrap: emulator-start task-switch resume ----
            // MRETTASK ends with `lwz r0,0x104(r6); ...; rfi` at 0x40B24518-24
            // (ECB.IntraState.HandlerReturn). On the cold path that runs in a
            // nested in-handler context (the DEC preempt at boot), HandlerReturn
            // is left bogus and SRR0 is 0, so the switch would rfi to PC 0.
            // Hardware resumes the DR's emulator-task context: r24 = the 68K PC,
            // r27 = its already-fetched opcode word, r30 = emulator base, then
            // the DR main dispatch loop (`mr r6,r27; lhau r27,2(r24); mtcrf
            // 0xf,r6` at 0x40B67B60). Fabricate that state so the ROM's own PPC
            // DR runs the first 68K opcode, and lift the DEC gate the boot
            // critical section was holding.
            if (g_DrHandoffEnable && g_DrBootPcSeeded &&
                (g_PpcContext.Srr0 == 0 ||
                 g_PpcContext.Srr0 == 0x40B126E8u) &&
                g_PpcContext.Gpr[24] == 0x4080002A) {
                if (DrResumeDone == 0) {
                    DrResumeDone = 1;
                    // Resume at the DR's true cold-start continuation
                    // (0x40B6E964). It self-initialises: bl 0x40B6DB94 fills the
                    // gd slots, zeroes all 68K D0-D6/A0-A2, then li r24,0; lwz
                    // r1,0(r24); lwz r24,4(r24) reads the 68K SSP/PC from low
                    // memory (seeded above), sets SR=0x27, and bctr's into the
                    // dispatch loop. It needs only the emulator-data base in
                    // r31, the dispatch table base in r29 and the emulator code
                    // base in r30 to be meaningful.
                    g_PpcContext.Gpr[31] = 0x0000B000;     // ed / emulator-data base
                    g_PpcContext.Gpr[29] = 0x40B80000;     // LA_DispatchTable (8-byte opcode stubs)
                    g_PpcContext.Gpr[30] = 0x40B60000;     // LA_EmulatorCode base
                    g_PpcContext.Srr0 = 0x40B6E964;        // DR emulator-start continuation
                    // When the running 68K program yields at the emulator trap
                    // table, the 0x700 handler's task-switch (idgen "swap" at
                    // 0x40B12B0C) takes the next task context from
                    // [task_r1 + 0x658] where task_r1 = [SPRG0-4] = [0x9FFC].
                    // That slot is 0 here, so the swap would restore from NULL
                    // and MRETTASK's rfi (SRR0 = ctx[0x104]) jumps to PC 0.
                    // Point the switch at the ECB and put the DR dispatch loop
                    // in the ECB's Handler-return slot to resume the emulator.
                    CpuWrite32(0x00009FFC, 0x0000A000);  // [SPRG0-4] task r1 (68K SSP)
                    CpuWrite32(0x0000A658, 0x0000B100);  // [task_r1+0x658] next ctx = ECB
CpuWrite32(0x0000B204, 0x40B67B60);  // ECB+0x104 HandlerReturn = DR dispatch
                    g_SeedSwapChainDone = 1;
                    // Seed the NK's saved-decrementer slot. 0x40B13234 does
                    //   lwz r8,-0x9d4(r1) ; mtspr DEC,r8
                    // with r1 == KDP == 0xA000, i.e. it reloads DEC from
                    // [0x962C]. That word is only ever written by the timer path
                    // at 0x40B230D4/0x40B230DC, which runs after
                    // 0x40B24A98 has already returned early via its `bltlr` at
                    // 0x40B24AA8 (that routine sets r8=0 and exits when
                    // [r1+0x658] has no queue element). With the slot left at its
                    // guard-fill value of 0 the NK therefore executes
                    // `mtspr DEC,0`, which disables the decrementer outright:
                    // no 0x900 ever arrives, the idle sell never expires, and
                    // the NK livelocks re-rfi'ing the same DR dispatch
                    // (SRR0=0x40B67B60) forever. Seed a normal tick interval so
                    // the NK re-arms DEC as a positive count down to zero rather
                    // than parking it at 0.
                    CpuWrite32(0x0000962C, 0x01000000);  // [KDP-0x9d4] saved DEC interval
                    // Park DEC positive so the handoff rfi (EE already on,
                    // DEC left negative by the pre-DRB boot) doesn't fire an
                    // immediate 0x900 on the first DR-start instruction and let
                    // the DR dispatch loop arm the tick at its own rate.
                    g_PpcContext.Spr[SPR_DEC] = 0x01000000;
                    g_PpcContext.DecrementerNegative = 0;
                    g_BootDecGate = 0;
                    CpuWrite32(0x00000000u, 0x00010000u);
                    CpuWrite32(0x00000004u, 0x4080002Au);
                    g_SccRxFifoHead = 0;
                    g_SccRxFifoTail = 0;
                    g_SccRxPending = FALSE;
                    g_SccLastRaisedHead = 0;
                    Print(L"  DRBOOT-RESUME @rfi ecb[1c4]=0x%08x lowmem[4]=0x%08x "
                          L"-> DR start 0x40B6E964 r31(ed)=0xB000 r29=0x40B80000\n",
                          g_PpcContext.Gpr[24], CpuRead32(4));
                }
            }
            // DR emulator-trap yield: while the ROM's PPC DR is driving the 68K
            // boot program it faults at the emulator trap table (0x40B6E8C8:
            // `twi r31,2`, reached via the DR's `bl 0x40b6e8c8`). The 0x700
            // handler's task swap stores r0 (= the trap address) as the ECB
            // Handler-return, so an unpatched MRETTASK rfis straight back into
            // the same `twi` and traps forever. Modernise the resume to the DR
            // dispatch loop re-armed on the ECB: r24 holds the 68K PC past the
            // yielding opcode, the process re-fetches r27, and r29 must be the
            // dispatch-table base again (the handler left it as a stale slot).
            if (g_DrHandoffEnable && g_DrBootPcSeeded &&
                g_PpcContext.Srr0 == 0x40B6E8C8 &&
                g_PpcContext.Gpr[24] >= 0x40800000 &&
                g_PpcContext.Gpr[24] < 0x40840000) {
                g_PpcContext.Gpr[29] = 0x40B80000;     // re-arm LA_DispatchTable
                g_PpcContext.Gpr[31] = 0x0000B000;     // ed base (paranoia)
                g_PpcContext.Gpr[28] = 0x0000B000;     // R28 ABI experiment: host mem base
                g_PpcContext.Srr0 = 0x40B67B60;        // DR dispatch loop (refetch)
                g_DrYieldSeen = 1;
                g_DrPostYieldWindow = 1;
                g_DrYieldCount++;
                g_DrSpillDump = 0;      // BSS zero-fill skipped by loader for 0x1800b12a0+;
                g_DrJsrTrace = 0;       // force counters to known values so gates see 0
                g_DrA207ArmPc = 0;
                g_DrA207ArmSp = 0;
                g_DrA207ArmState = 0;
                g_DrA207ArmLogged = 0;
                g_DrA207Base = 0;
g_DrA207Land = 0;
                g_DrOsAdvance = 0;
                g_DrA207Cap = 0;
                g_DrA207Steer = 1;
                g_DrA003Gate = 0;
                g_DrA003Steer = 1;
                g_DrNativeTail = 0;
                g_DrNativeLand = 0;
                g_DrNativeHandoff = 0;  // .bss not zero-filled past 0x1800b12a0
                g_NatTermPending = 0;
                g_DrNativeSteer = 0;    // (loader skips it): force known state
                g_DrForkSlotFixed = 0;  // gate the FORKDIAG/CRASHFIX repairs on 0
                Print(L"  DRYIELD-RESUME @rfi trap=0x40B6E8C8 68Kpc(r24)=0x%08x "
                      L"r27(op)=0x%04x -> DR dispatch 0x40B67B60\n",
                      g_PpcContext.Gpr[24], g_PpcContext.Gpr[27] & 0xFFFF);
            }
            if (CurrentAddress == 0x40B24524u && g_PpcContext.Gpr[1] == 0) {
                // NK task-restore tail (0x40B24518..0x40B24524):
                //   lwz r0,0x104(r6); lwz r6,0x18(r1); lwz r1,4(r1); rfi
                // The idle task's saved stack pointer ([ctx+4]) is 0, so every
                // asynchronous entry into the idle glue -- and into the DEC
                // handler that preempts it -- runs with r1=0. The NK then
                // touches [r1-0xB50] (MAC lock), [r1-0x340], [r1-0x438] and
                // [r1+0xE8C]; with r1=0 the negative offsets wrap to
                // 0xFFFFF4B0/0xFFFFFCC0 (ROM/MMIO) and the lock test never
                // clears, so the guest spins in the acquire at 0x40B12700.
                // Hand the idle task the same kind of low-RAM frame the DR
                // task uses (0xA000), one region lower so the two task
                // contexts never share scratch: 0x9000 covers
                // [0x84B0..0x9F00] including the [r1+0xE8C] tick counter and
                // stays clear of the KDP/boot-proc frame at 0xA000.
                static UINT32 IdleSpFixed = 0;
                g_PpcContext.Gpr[1] = 0x00009000u;
                if (IdleSpFixed < 4) {
                    IdleSpFixed++;
                    Print(L"  IDLESP fix r1=0 -> 0x00009000 (idle task restore @0x40B24524,"
                          L" resume PC=0x%08x)\n", g_PpcContext.Srr0);
                }
            }
            if (CurrentAddress >= 0x40B10000 && CurrentAddress < 0x40B30000) {
                // The fabricated level-9 dispatch rfi (ISR tail at 0x40B14A04,
                // resuming our mirror's sell-glue target 0x40B24F08) reads its
                // SRR1 from a guest memory slot we can't reliably seed, so the
                // resumed task would carry a garbage MSR. Force a sane resume
                // MSR (EE on, like the interrupted task's 0x9002) at that rfi.
                if (CurrentAddress == 0x40B14A04u &&
                    g_PpcContext.Srr0 == 0x40B24F08u && g_IcdSrr1Forced < 32) {
                    g_IcdSrr1Forced++;
                    g_PpcContext.Srr1 = 0x00009002u;
                }
                // Rate-limit this per-rfi trace the same way VECDISP is
                // rate-limited: the idle loop rfis tens of thousands of times
                // and one line each starves the guest of wall-clock progress.
                g_NkRfiCount++;
                if (g_NkRfiCount <= 8 || (g_NkRfiCount & 0xFFF) == 0) {
                    Print(L"  DBG rfi[%u] @0x%08x: SRR0=0x%08x SRR1=0x%08x MSR=0x%08x -> PC=0x%08x\n",
                          (UINT32)g_NkRfiCount, CurrentAddress,
                          g_PpcContext.Srr0, g_PpcContext.Srr1,
                          g_PpcContext.Msr, g_PpcContext.Srr0);
                }
            }
            if (CurrentAddress == 0x40B14A04 && g_DrRfiIcdDump < 4) {
                g_DrRfiIcdDump++;
                UINT32 S0 = g_PpcContext.Spr[272];
                UINT32 S4 = g_PpcContext.Spr[276];
                Print(L"  ICDCHECK r1now=0x%08x SPRG0=0x%08x SPRG4=0x%08x"
                      L" [0x969C]=0x%08x [SR4-4]=0x%08x", g_PpcContext.Gpr[1],
                      S0, S4, CpuRead32(0x969C),
                      (S4 >= 0xA000u && S4 <= 0xC000u) ? CpuRead32(S4 - 4) : 0);
                if (S4 >= 0xA000u && S4 <= 0xC000u) {
                    Print(L" [SR4-4-0x964]=0x%08x [0x1A69C]=0x%08x\n",
                          CpuRead32(S4 - 4 - 0x964), CpuRead32(0x1A69C));
                } else {
                    Print(L"\n");
                }
            }
            if (g_PpcContext.Srr0 == 0x0000013F && HandoffDumped == 0) {
                UINT32 I;
                HandoffDumped = 1;
                Print(L"  HANDOFF rfi @0x%08x -> PC=0x0000013F (68K emulator entry)\n", CurrentAddress);
                Print(L"  HANDOFF r0-r11: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
                      g_PpcContext.Gpr[0], g_PpcContext.Gpr[1], g_PpcContext.Gpr[2],
                      g_PpcContext.Gpr[3], g_PpcContext.Gpr[4], g_PpcContext.Gpr[5],
                      g_PpcContext.Gpr[6], g_PpcContext.Gpr[7], g_PpcContext.Gpr[8],
                      g_PpcContext.Gpr[9], g_PpcContext.Gpr[10], g_PpcContext.Gpr[11]);
                Print(L"  HANDOFF r12-r23: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
                      g_PpcContext.Gpr[12], g_PpcContext.Gpr[13], g_PpcContext.Gpr[14],
                      g_PpcContext.Gpr[15], g_PpcContext.Gpr[16], g_PpcContext.Gpr[17],
                      g_PpcContext.Gpr[18], g_PpcContext.Gpr[19], g_PpcContext.Gpr[20],
                      g_PpcContext.Gpr[21], g_PpcContext.Gpr[22], g_PpcContext.Gpr[23]);
                Print(L"  HANDOFF r24-r31: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                      g_PpcContext.Gpr[24], g_PpcContext.Gpr[25], g_PpcContext.Gpr[26],
                      g_PpcContext.Gpr[27], g_PpcContext.Gpr[28], g_PpcContext.Gpr[29],
                      g_PpcContext.Gpr[30], g_PpcContext.Gpr[31]);
                Print(L"  HANDOFF CR=0x%08x XER=0x%08x CTR=0x%08x LR=0x%08x SPRG4=0x%08x SDR1=0x%08x\n",
                      g_PpcContext.Cr, g_PpcContext.Xer, g_PpcContext.Ctr,
                      g_PpcContext.Lr, g_PpcContext.Spr[272], g_PpcContext.Spr[25]);
                Print(L"  HANDOFF MMU: MSR=0x%08x SDr1=0x%08x IR=%u DR=%u\n",
                      g_PpcContext.Msr, g_PpcContext.Sdr1,
                      (g_PpcContext.Msr >> 26) & 1, (g_PpcContext.Msr >> 27) & 1);
                Print(L"  HANDOFF SR[0..15]: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
                      g_PpcContext.Sr[0], g_PpcContext.Sr[1], g_PpcContext.Sr[2],
                      g_PpcContext.Sr[3], g_PpcContext.Sr[4], g_PpcContext.Sr[5],
                      g_PpcContext.Sr[6], g_PpcContext.Sr[7], g_PpcContext.Sr[8],
                      g_PpcContext.Sr[9], g_PpcContext.Sr[10], g_PpcContext.Sr[11],
                      g_PpcContext.Sr[12], g_PpcContext.Sr[13], g_PpcContext.Sr[14],
                      g_PpcContext.Sr[15]);
                Print(L"  HANDOFF IBAT begin epi bps physlo prot accel : DBAT begin epi bps physlo prot accel\n");
                for (I = 0; I < 8; I++) {
                    Print(L"    IBAT%d %08x %08x %06x %08x %u %u : DBAT%d %08x %08x %06x %08x %u %u\n",
                          I, g_PpcContext.Bat[I].Bepi, g_PpcContext.Bat[I].HiMask,
                          g_PpcContext.Bat[I].PhysHi >> 17, g_PpcContext.Bat[I].PhysHi,
                          g_PpcContext.Bat[I].Prot, g_PpcContext.Bat[I].Access,
                          I, g_PpcContext.Bat[8 + I].Bepi, g_PpcContext.Bat[8 + I].HiMask,
                          g_PpcContext.Bat[8 + I].PhysHi >> 17, g_PpcContext.Bat[8 + I].PhysHi,
                          g_PpcContext.Bat[8 + I].Prot, g_PpcContext.Bat[8 + I].Access);
                }
                Print(L"  HANDOFF mem@0x013F (8 words):\n");
                for (I = 0; I < 8; I++) {
                    UINT32 A = 0x0130 + I * 4;
                    Print(L"    0x%08x: %08x\n", A, CpuRead32(A));
                }
                Print(L"  HANDOFF vectors 0x000-0x080:\n");
                for (I = 0; I < 8; I++) {
                    UINT32 A = I * 16;
                    Print(L"    0x%08x: %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4), CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
                Print(L"  HANDOFF stack r1=0x%08x: [r1]=0x%08x [r1-4]=0x%08x [r1+0x648]=0x%08x [r1+0x5a0]=0x%08x [r1+0x5a4]=0x%08x [r1-0x964]=0x%08x\n",
                      g_PpcContext.Gpr[1], CpuRead32(g_PpcContext.Gpr[1]),
                      CpuRead32(g_PpcContext.Gpr[1] - 4), CpuRead32(g_PpcContext.Gpr[1] + 0x648),
                      CpuRead32(g_PpcContext.Gpr[1] + 0x5a0), CpuRead32(g_PpcContext.Gpr[1] + 0x5a4),
                      CpuRead32(g_PpcContext.Gpr[1] - 0x964));
                // SheepShaver's jump68k-caller patch loads r3=[r1+0x634] (EDP),
                // r4=[r1+0x119c] (opcode table), r0=[r1+0x1184] (emulator
                // entry), then mtctr r0 / bctr. Dump those slots to confirm the
                // nanokernel has populated the emulator entry state.
                Print(L"  HANDOFF SS-slots: [r1+0x634]=0x%08x [r1+0x638]=0x%08x [r1+0x1180]=0x%08x [r1+0x1184]=0x%08x [r1+0x119c]=0x%08x [r1+0x1190]=0x%08x\n",
                      CpuRead32(g_PpcContext.Gpr[1] + 0x634),
                      CpuRead32(g_PpcContext.Gpr[1] + 0x638),
                      CpuRead32(g_PpcContext.Gpr[1] + 0x1180),
                      CpuRead32(g_PpcContext.Gpr[1] + 0x1184),
                      CpuRead32(g_PpcContext.Gpr[1] + 0x119c),
                      CpuRead32(g_PpcContext.Gpr[1] + 0x1190));
                // Scan low memory for the ContextBlock markers the nanokernel
                // populates (ECB+0x84=LA_EmulatorEntry=0x6806E8B0, ECB+0x88=
                // LA_EmulatorData=0x68FFF000, ECB+0x8C=LA_DispatchTable=
                // 0x68080000) and print the first ECB-sized candidate found.
                for (I = 0x0000; I + 0x100 < 0x00040000; I += 4) {
                    if (CpuRead32(I + 0x84) == 0x6806E8B0 &&
                        CpuRead32(I + 0x88) == 0x68FFF000) {
                        Print(L"  HANDOFF ECB candidate at 0x%08x: +0x80=%08x +0x84=%08x +0x88=%08x +0x8C=%08x +0x90=%08x +0x94=%08x\n",
                              I, CpuRead32(I + 0x80), CpuRead32(I + 0x84),
                              CpuRead32(I + 0x88), CpuRead32(I + 0x8C),
                              CpuRead32(I + 0x90), CpuRead32(I + 0x94));
                        break;
                    }
                }
                // LowMem init region (0x0-0x2000): the NK zeroes it from
                // PA_RelocatedLowMemInit (0xFFFFFFFF wraps to low addresses).
                Print(L"  HANDOFF lowmem 0x1000:%08x 0x1800:%08x 0x1FF0:%08x 0x1FF4:%08x 0x1FF8:%08x 0x1FFC:%08x\n",
                      CpuRead32(0x1000), CpuRead32(0x1800), CpuRead32(0x1FF0),
                      CpuRead32(0x1FF4), CpuRead32(0x1FF8), CpuRead32(0x1FFC));
            }
            // NK task-restore rfi (0x40B24524, the tail of the scheduler's
            // Rettask: lwz r0,0x104(r6); lwz r6,0x18(r1); lwz r1,4(r1); rfi).
            // The NK restores the next task's MSR from SRR1, which the
            // scheduler assembled in r11 at 0x40B244DC. Of the packed saved
            // state word at [node+0x64] the ROM threads through only bit 29
            // (rlwimi r11,r27,0x18,0x1d,0x1d), so SRR1 is otherwise whatever r11
            // already held. For the idle task -- whose frame we seed ourselves
            // (see IDLESP) -- that leaves SRR1 = 0x00001000, so the idle task
            // resumes with MSR EE clear and can never be interrupted again:
            // no DEC, no EXT, and the `sc 0x2E` pending-wake mask at
            // 0xF3000050 stays zero forever. This is the same failure the
            // level-9 dispatch rfi above already had to be patched for.
            // Real hardware resumes a switched-to task with the MSR it was
            // preempted with, and the NK masks interrupts itself when it wants
            // to (0x40B25008: andi. r29,r30,0x7FFF; mtmsr r29), so carry the
            // EE bit we already hold across the switch rather than letting an
            // unseeded frame drop it.
            if (CurrentAddress == 0x40B24524u) {
                static UINT32 RestoreRfiLogged = 0;
                if (RestoreRfiLogged < 8) {
                    RestoreRfiLogged++;
                    Print(L"  RETTASK-RFI[%u] MSR=0x%08x SRR1=0x%08x "
                          L"SRR0=0x%08x r11=0x%08x r6=0x%08x r1=0x%08x\n",
                          (UINT32)RestoreRfiLogged, g_PpcContext.Msr,
                          g_PpcContext.Srr1, g_PpcContext.Srr0,
                          g_PpcContext.Gpr[11], g_PpcContext.Gpr[6],
                          g_PpcContext.Gpr[1]);
                }
                if ((g_PpcContext.Msr & PPC_MSR_EE) &&
                    !(g_PpcContext.Srr1 & PPC_MSR_EE)) {
                    g_PpcContext.Srr1 |= PPC_MSR_EE;
                    Print(L"  RETTASK-RFI carry EE into SRR1 -> 0x%08x\n",
                          g_PpcContext.Srr1);
                }
                // Arm the MSR tracer on the dispatch into the idle spin loop.
                // That rfi carries a correct EE-on SRR1 (0x00009002), so the EE
                // loss happens inside the loop or its `sc` handler, not here.
                if (!g_MsrTraceArmed && g_PpcContext.Srr0 == 0x40B24F04u) {
                    g_MsrTraceArmed = TRUE;
                    Print(L"  MSRTRACE armed at idle-task dispatch: "
                          L"MSR=0x%08x SRR0=0x%08x SRR1=0x%08x\n",
                          g_PpcContext.Msr, g_PpcContext.Srr0,
                          g_PpcContext.Srr1);
                }
            }
            PpcTraceMsrWrite(CurrentAddress, g_PpcContext.Srr1, 1);
            g_PpcContext.Msr = g_PpcContext.Srr1;
            Next = g_PpcContext.Srr0;
            if ((g_PpcContext.Msr & PPC_MSR_EE) && g_PpcContext.DecrementerNegative &&
                g_PpcContext.DecrementerWritten &&
                g_PpcContext.ExceptionPending == 0) {
                g_PpcContext.ExceptionPending = PPC_EXCEPTION_DECREMENTER;
            }
            break;
        case XO19_ISYNC:  // isync (no-op)
            break;
        case XO19_BCCTR:  // bctr / bctrl / bcctr / bcctrl
            {
                UINT32 Target = g_PpcContext.Ctr;
                if (LK(w)) {
                    g_PpcContext.Lr = CurrentAddress + 4;
                }
                if (PpcBranchTaken(BO(w), BI(w))) {
                    Next = Target & ~3u;
                }
                // DR dispatch trap: if this branch jumps into the kckc-filled
                // data region below the emulator base, record the snapshot; the
                // tail ring (with r29/CTR) lives in PpcRunGuest which dumps it.
                if (PpcBranchTaken(BO(w), BI(w)) && Target >= 0x40900000 &&
                    Target < 0x40B60000 && gKckcJumpPending == 0) {
                    gKckcJumpPending = 1;
                    gKckcPc  = CurrentAddress;
                    gKckcCtr = Target;
                    gKckcR29 = g_PpcContext.Gpr[29];
                    gKckcR24 = g_PpcContext.Gpr[24];
                    gKckcR27 = g_PpcContext.Gpr[27];
                    gKckcR28 = g_PpcContext.Gpr[28];
                    gKckcR30 = g_PpcContext.Gpr[30];
                    gKckcR31 = g_PpcContext.Gpr[31];
                    gKckcCr  = g_PpcContext.Cr;
                    gKckcLr  = g_PpcContext.Lr;
                }
            }
            break;
        case XO19_CRNOR:   // crnor
        case XO19_CRANDC:  // crandc
        case XO19_CRXOR:   // crxor
        case XO19_CRNAND:  // crnand
        case XO19_CRAND:   // crand
        case XO19_CREQV:   // creqv
        case XO19_CRORC:   // crorc
        case XO19_CROR:    // cror / crmove / crclr
            {
                UINT32 BitT = (w >> 21) & 0x1F;  // BT
                UINT32 BitA = (w >> 16) & 0x1F;  // BA
                UINT32 BitB = (w >> 11) & 0x1F;  // BB
                UINT32 A = (g_PpcContext.Cr >> (31 - BitA)) & 1;
                UINT32 B = (g_PpcContext.Cr >> (31 - BitB)) & 1;
                UINT32 R = 0;
                switch (XO10(w)) {
                case XO19_CRNOR:  R = !(A | B); break;
                case XO19_CRANDC: R = A & !B;   break;
                case XO19_CRXOR:  R = A ^ B;    break;
                case XO19_CRNAND: R = !(A & B); break;
                case XO19_CRAND:  R = A & B;    break;
                case XO19_CREQV:  R = !(A ^ B); break;
                case XO19_CRORC:  R = A | !B;   break;
                default:          R = A | B;    break;  // XO19_CROR
                }
                if (R) {
                    g_PpcContext.Cr |= (1U << (31 - BitT));
                } else {
                    g_PpcContext.Cr &= ~(1U << (31 - BitT));
                }
            }
            break;
        default:
            return EFI_UNSUPPORTED;
        }
        break;
    case 20: // rlwimi
        {
            UINT32 Mask = PpcRotMask(MB(w), ME(w));
            UINT32 R = PpcRotl(g_PpcContext.Gpr[RS(w)], SH(w));
            g_PpcContext.Gpr[RA(w)] =
                (g_PpcContext.Gpr[RA(w)] & ~Mask) | (R & Mask);
            if (Rc(w)) {
                PpcSetCr0FromResult(g_PpcContext.Gpr[RA(w)]);
            }
        }
        break;
    case 21: // rlwinm / slwi / srwi
        g_PpcContext.Gpr[RA(w)] =
            PpcRotl(g_PpcContext.Gpr[RS(w)], SH(w)) & PpcRotMask(MB(w), ME(w));
        if (Rc(w)) {
            PpcSetCr0FromResult(g_PpcContext.Gpr[RA(w)]);
        }
        break;
    case 23: // rlwnm
        g_PpcContext.Gpr[RA(w)] =
            PpcRotl(g_PpcContext.Gpr[RS(w)], g_PpcContext.Gpr[RB(w)]) & PpcRotMask(MB(w), ME(w));
        if (Rc(w)) {
            PpcSetCr0FromResult(g_PpcContext.Gpr[RA(w)]);
        }
        break;
    case 24: // ori
        g_PpcContext.Gpr[RA(w)] = g_PpcContext.Gpr[RS(w)] | UIMM(w);
        break;
    case 25: // oris
        g_PpcContext.Gpr[RA(w)] = g_PpcContext.Gpr[RS(w)] | (UIMM(w) << 16);
        break;
    case 26: // xori
        g_PpcContext.Gpr[RA(w)] = g_PpcContext.Gpr[RS(w)] ^ UIMM(w);
        break;
    case 27: // xoris
        g_PpcContext.Gpr[RA(w)] = g_PpcContext.Gpr[RS(w)] ^ (UIMM(w) << 16);
        break;
    case 28: // andi.
        g_PpcContext.Gpr[RA(w)] = g_PpcContext.Gpr[RS(w)] & UIMM(w);
        PpcSetCr0FromResult(g_PpcContext.Gpr[RA(w)]);
        break;
    case 29: // andis.
        g_PpcContext.Gpr[RA(w)] = g_PpcContext.Gpr[RS(w)] & (UIMM(w) << 16);
        PpcSetCr0FromResult(g_PpcContext.Gpr[RA(w)]);
        break;
    // -------- Loads / stores --------
    case 32: // lwz
        {
            UINT32 Ea = EaD(w, RA(w));
            PpcKdProfileLoad(Ea, CurrentAddress);
            g_PpcContext.Gpr[RT(w)] = CpuRead32(Ea);
            // A0LD: the exact load that mints the bogus 68K A0 (r16) = 0x100000.
            if (RT(w) == 16 && g_PpcContext.Gpr[16] == 0x00100000u) {
                static UINT32 A0LdN = 0;
                if (A0LdN < 8) {
                    A0LdN++;
                    Print(L"  A0LD[%u] PC=0x%08x w=0x%08x Ea=0x%08x RA=%u r1=0x%08x "
                          L"r24=0x%08x LR=0x%08x MSR=0x%08x\n",
                          A0LdN - 1, CurrentAddress, w, Ea, RA(w),
                          g_PpcContext.Gpr[1] & 0xFFFFFFFF, g_PpcContext.Gpr[24],
                          g_PpcContext.Lr, g_PpcContext.Msr);
                    {
                        UINT32 A0Pa = 0;
                        BOOLEAN A0Hit = PpcTranslateEffective(Ea, FALSE, &A0Pa);
                        UINTN Rg;
                        Print(L"  A0MAP sdr1=0x%08x xlatehit=%u pa=0x%08x sr0=0x%08x\n",
                              g_PpcContext.Sdr1, A0Hit, A0Pa,
                              g_PpcContext.Sr[0]);
                        for (Rg = 0; Rg < PPC_MAX_GUEST_REGIONS; Rg++) {
                            if (g_GuestRegions[Rg].Active) {
                                Print(L"  A0REG[%u] base=0x%08x size=0x%08x ro=%u host=0x%08x\n",
                                      Rg, g_GuestRegions[Rg].GuestBase,
                                      g_GuestRegions[Rg].Size,
                                      g_GuestRegions[Rg].ReadOnly,
                                      (UINT32)(UINTN)g_GuestRegions[Rg].HostBase);
                            }
                        }
                    }
                }
            }
        }
        break;
    case 33: // lwzu
        {
            UINT32 Ea = EaD(w, RA(w));
            g_PpcContext.Gpr[RT(w)] = CpuRead32(Ea);
            g_PpcContext.Gpr[RA(w)] = Ea;
        }
        break;
    case 34: // lbz
        {
            UINT32 Ea = EaD(w, RA(w));
            // PHASE A.3: the NK boot printer's Tx-empty poll (`lbz 2(r28)`
            // at 0x40B26500) spins forever because NoIdeaR23 [KDP-0x900]
            // is never seeded, so r28 = 0 and the poll reads low-memory
            // byte 0x2 instead of the SCC status register at 0x20002.
            // Force the ready answer at this one site: the banner flush
            // proceeds and each character store is captured by the stb
            // hook below, so NK boot output becomes visible on the host
            // console exactly as it would on a real SCC.
            if (CurrentAddress == 0x40B26500u) {
                g_PpcContext.Gpr[RT(w)] = 0x04;
            } else {
                PpcKdProfileLoad(Ea, CurrentAddress);
                g_PpcContext.Gpr[RT(w)] = g_ReadByte(Ea);
            }
        }
        break;
    case 35: // lbzu
        {
            UINT32 Ea = EaD(w, RA(w));
            g_PpcContext.Gpr[RT(w)] = g_ReadByte(Ea);
            g_PpcContext.Gpr[RA(w)] = Ea;
        }
        break;
    case 36: // stw
        CpuWrite32(EaD(w, RA(w)), g_PpcContext.Gpr[RS(w)]);
        break;
    case 37: // stwu
        {
            UINT32 Ea = EaD(w, RA(w));
            CpuWrite32(Ea, g_PpcContext.Gpr[RS(w)]);
            g_PpcContext.Gpr[RA(w)] = Ea;
        }
        break;
    case 38: // stb
        {
            UINT32 Ea = EaD(w, RA(w));
            // PHASE A.3: capture the NK boot printer's output characters.
            // With r28 = 0 the printer stores each banner byte to guest
            // 0x6, which would trample low-memory globals; on real
            // hardware this store goes to the SCC Tx register. Inside the
            // flush-helper PC window, a low-addressed byte store IS the
            // serial output: print it and swallow the store. Once r28 is
            // properly seeded the effective address leaves the low page,
            // the existing 0x20006 device handler takes over, and this
            // hook goes quiet by itself.
            if (CurrentAddress >= 0x40B264D8u && CurrentAddress <= 0x40B26560u &&
                Ea < 0x100u) {
                UINT8 Ch = (UINT8)g_PpcContext.Gpr[RS(w)];
                if (Ch == 0x0D) {
                    Print(L"\r\n");
                } else if (Ch >= 0x20 && Ch <= 0x7E) {
                    Print(L"%c", (UINTN)Ch);
                }
            } else {
                TaskStoreWatch(Ea, (UINT32)(UINT8)g_PpcContext.Gpr[RS(w)], 1);
                g_WriteByte(Ea, (UINT8)g_PpcContext.Gpr[RS(w)]);
            }
        }
        break;
    case 39: // stbu
        {
            UINT32 Ea = EaD(w, RA(w));
            TaskStoreWatch(Ea, (UINT32)(UINT8)g_PpcContext.Gpr[RS(w)], 1);
            g_WriteByte(Ea, (UINT8)g_PpcContext.Gpr[RS(w)]);
            g_PpcContext.Gpr[RA(w)] = Ea;
        }
        break;
    case 40: // lhz
        {
            UINT32 Ea = EaD(w, RA(w));
            PpcKdProfileLoad(Ea, CurrentAddress);
            g_PpcContext.Gpr[RT(w)] = CpuRead16(Ea);
        }
        break;
    case 41: // lhzu
        {
            UINT32 Ea = EaD(w, RA(w));
            g_PpcContext.Gpr[RT(w)] = CpuRead16(Ea);
            g_PpcContext.Gpr[RA(w)] = Ea;
        }
        break;
    case 42: // lha
        g_PpcContext.Gpr[RT(w)] = (UINT32)(INT32)(INT16)CpuRead16(EaD(w, RA(w)));
        break;
    case 43: // lhau
        {
            UINT32 Ea = EaD(w, RA(w));
            g_PpcContext.Gpr[RT(w)] = (UINT32)(INT32)(INT16)CpuRead16(Ea);
            g_PpcContext.Gpr[RA(w)] = Ea;
        }
        break;
    case 44: // sth
        CpuWrite16(EaD(w, RA(w)), g_PpcContext.Gpr[RS(w)]);
        break;
    case 45: // sthu
        {
            UINT32 Ea = EaD(w, RA(w));
            CpuWrite16(Ea, g_PpcContext.Gpr[RS(w)]);
            g_PpcContext.Gpr[RA(w)] = Ea;
        }
        break;
    case 46: // lmw
        {
            UINT32 Ea = EaD(w, RA(w));
            UINT32 R;
            for (R = RT(w); R < 32; R++) {
                g_PpcContext.Gpr[R] = CpuRead32(Ea + (R - RT(w)) * 4);
            }
        }
        break;
    case 47: // stmw
        {
            UINT32 Ea = EaD(w, RA(w));
            UINT32 R;
            for (R = RS(w); R < 32; R++) {
                CpuWrite32(Ea + (R - RS(w)) * 4, g_PpcContext.Gpr[R]);
            }
        }
        break;
    // -------- Floating-point loads / stores (D-form) --------
    case 48: // lfs
        g_PpcContext.Fpr[FRT(w)] = PpcFprBits((double)PpcLoadSingle(EaD(w, RA(w))));
        break;
    case 49: // lfsu
        {
            UINT32 Ea = EaD(w, RA(w));
            g_PpcContext.Fpr[FRT(w)] = PpcFprBits((double)PpcLoadSingle(Ea));
            g_PpcContext.Gpr[RA(w)] = Ea;
        }
        break;
    case 50: // lfd
        g_PpcContext.Fpr[FRT(w)] = PpcFprBits(PpcLoadDouble(EaD(w, RA(w))));
        break;
    case 51: // lfdu
        {
            UINT32 Ea = EaD(w, RA(w));
            g_PpcContext.Fpr[FRT(w)] = PpcFprBits(PpcLoadDouble(Ea));
            g_PpcContext.Gpr[RA(w)] = Ea;
        }
        break;
    case 52: // stfs
        PpcStoreSingle(EaD(w, RA(w)), PpcFprValue(RS(w)));
        break;
    case 53: // stfsu
        {
            UINT32 Ea = EaD(w, RA(w));
            PpcStoreSingle(Ea, PpcFprValue(RS(w)));
            g_PpcContext.Gpr[RA(w)] = Ea;
        }
        break;
    case 54: // stfd
        PpcStoreDouble(EaD(w, RA(w)), PpcFprValue(RS(w)));
        break;
    case 55: // stfdu
        {
            UINT32 Ea = EaD(w, RA(w));
            PpcStoreDouble(Ea, PpcFprValue(RS(w)));
            g_PpcContext.Gpr[RA(w)] = Ea;
        }
        break;
    case 58: // lwa
        {
            UINT32 Ea = EaD(w, RA(w));
            PpcKdProfileLoad(Ea, CurrentAddress);
            g_PpcContext.Gpr[RT(w)] = (UINT32)(INT32)CpuRead32(Ea);
        }
        break;
    // -------- Floating-point X/A-form (opcode 59 single, 63 double) --------
    // X-form ops (fadd/fsub/fdiv/...) plus A-form ops (fmul and the fused
    // fmadd/fmsub/fnmadd/fnmsub family) all live in these two primary opcodes.
    case 59:
    case 63:
        {
            EFI_STATUS FpStatus = PpcExecuteFpXform(w, (Op == 59));
            if (EFI_ERROR(FpStatus)) {
                return FpStatus;
            }
            *NextAddress = Next;
            return EFI_SUCCESS;
        }
    // -------- X-form (opcode 31) --------
    case 31:
        {
            UINT32 X = XO10(w);
            switch (X) {
            case XO_CMP:  // cmp
                PpcDoCompare((w >> 23) & 0x7, g_PpcContext.Gpr[RA(w)], g_PpcContext.Gpr[RB(w)], TRUE);
                break;
            case XO_CMPL:  // cmpl
                PpcDoCompare((w >> 23) & 0x7, g_PpcContext.Gpr[RA(w)], g_PpcContext.Gpr[RB(w)], FALSE);
                break;
            case XO_TW:  // tw
                if (PpcTrapCondition((w >> 21) & 0x1F, g_PpcContext.Gpr[RA(w)], g_PpcContext.Gpr[RB(w)])) {
                    g_PpcContext.ExceptionPending = PPC_EXCEPTION_TRAP;
                    g_PpcContext.Srr0 = CurrentAddress;
                    g_PpcContext.Srr1 = g_PpcContext.Msr;
                }
                break;
            case XO_SUBFC | 0x200:  // with-OE form
            case XO_SUBFC:  // subfc / subfco / subfc. / subfco.
                {
                    UINT32 Ca, Ov;
                    g_PpcContext.Gpr[RT(w)] = PpcDoAdd(~g_PpcContext.Gpr[RA(w)], g_PpcContext.Gpr[RB(w)], 1, &Ca, &Ov);
                    PpcSetXerCarry(Ca);
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            case XO_ADDC | 0x200:  // with-OE form
            case XO_ADDC:  // addc / addco / addc. / addco.
                {
                    UINT32 Ca, Ov;
                    g_PpcContext.Gpr[RT(w)] = PpcDoAdd(g_PpcContext.Gpr[RA(w)], g_PpcContext.Gpr[RB(w)], 0, &Ca, &Ov);
                    PpcSetXerCarry(Ca);
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            case XO_MULHWU:  // mulhwu / mulhwu.
                g_PpcContext.Gpr[RT(w)] = (UINT32)(((UINT64)g_PpcContext.Gpr[RA(w)] * g_PpcContext.Gpr[RB(w)]) >> 32);
                if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                break;
            case XO_MFCR:  // mfcr / mfcrf / mfocrf
                {
                    // Plain 32-bit `mfcr RT` has FXM == 0x00 (bits 12-19) and
                    // must copy the whole CR; `mfcrf FXM,RT` selects fields in
                    // place; `mfocrf FXM,RT` (single FXM bit) replicates the
                    // field. Treating 0x00 as mfocrf returned 0 and silently
                    // corrupted every CR save/restore via mfcr/mtcrf.
                    UINT32 Fxm = (w >> 12) & 0xFF;
                    UINT32 Value;
                    if (Fxm == 0x00 || Fxm == 0xFF) {
                        Value = g_PpcContext.Cr;
                    } else if ((Fxm & (Fxm - 1)) == 0) {
                        UINT32 I, Field = 0;
                        for (I = 0; I < 8; I++) {
                            if (Fxm & (0x80 >> I)) {
                                Field = (g_PpcContext.Cr >> (28 - I * 4)) & 0xF;
                                break;
                            }
                        }
                        Value = Field * 0x11111111;
                    } else {
                        UINT32 I;
                        Value = 0;
                        for (I = 0; I < 8; I++) {
                            if (Fxm & (0x80 >> I)) {
                                Value |= (g_PpcContext.Cr & (0xFUL << (28 - I * 4)));
                            }
                        }
                    }
                    g_PpcContext.Gpr[RT(w)] = Value;
                }
                break;
            case XO_LWARX:  // lwarx (no reservation tracking)
                g_PpcContext.Gpr[RT(w)] = CpuRead32(EaX(w, RA(w), RB(w)));
                break;
            case XO_LWZX:  // lwzx
                g_PpcContext.Gpr[RT(w)] = CpuRead32(EaX(w, RA(w), RB(w)));
                break;
            case XO_LWZUX:  // lwzux
                {
                    UINT32 Ea = EaX(w, RA(w), RB(w));
                    g_PpcContext.Gpr[RT(w)] = CpuRead32(Ea);
                    g_PpcContext.Gpr[RA(w)] = Ea;
                }
                break;
            case XO_SLW:  // slw / slw.
                g_PpcContext.Gpr[RA(w)] =
                    (g_PpcContext.Gpr[RB(w)] & 0x20) ? 0 : (g_PpcContext.Gpr[RS(w)] << (g_PpcContext.Gpr[RB(w)] & 0x1F));
                if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RA(w)]);
                break;
            case XO_CNTLZW:  // cntlzw / cntlzw.
                {
                    UINT32 V = g_PpcContext.Gpr[RS(w)], C = 0;
                    while ((V & 0x80000000) == 0 && C < 32) { V <<= 1; C++; }
                    g_PpcContext.Gpr[RA(w)] = C;
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RA(w)]);
                }
                break;
            case XO_AND:  // and / and. / ando / ando.
                {
                    UINT32 R = g_PpcContext.Gpr[RS(w)] & g_PpcContext.Gpr[RB(w)];
                    g_PpcContext.Gpr[RA(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            case XO_SUBF | 0x200:  // with-OE form
            case XO_SUBF:  // subf / subf. / subfo / subfo.
                {
                    UINT32 Ov;
                    g_PpcContext.Gpr[RT(w)] = PpcDoAdd(~g_PpcContext.Gpr[RA(w)], g_PpcContext.Gpr[RB(w)], 1, NULL, &Ov);
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            case XO_DCBST:  // dcbst (no-op)
                break;
            case XO_ANDC:  // andc / andc. / andco / andco.
                {
                    UINT32 R = g_PpcContext.Gpr[RS(w)] & ~g_PpcContext.Gpr[RB(w)];
                    g_PpcContext.Gpr[RA(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            case XO_MULHW:  // mulhw / mulhw.
                {
                    INT64 P = (INT64)(INT32)g_PpcContext.Gpr[RA(w)] * (INT64)(INT32)g_PpcContext.Gpr[RB(w)];
                    g_PpcContext.Gpr[RT(w)] = (UINT32)(INT32)(P >> 32);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            case XO_TLBIEL:  // tlbiel (no-op)
                break;
            case XO_MFMSR:  // mfmsr
                g_PpcContext.Gpr[RT(w)] = g_PpcContext.Msr;
                break;
            case XO_DCBF:  // dcbf (no-op)
                break;
            case XO_LBZX:  // lbzx
                g_PpcContext.Gpr[RT(w)] = g_ReadByte(EaX(w, RA(w), RB(w)));
                break;
            case XO_NEG | 0x200:  // with-OE form
            case XO_NEG:  // neg / neg. / nego / nego.
                {
                    UINT32 Ca, Ov;
                    g_PpcContext.Gpr[RT(w)] = PpcDoAdd(~g_PpcContext.Gpr[RA(w)], 0, 1, &Ca, &Ov);
                    PpcSetXerCarry(Ca);
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            case XO_LBZUX:  // lbzux
                {
                    UINT32 Ea = EaX(w, RA(w), RB(w));
                    g_PpcContext.Gpr[RT(w)] = g_ReadByte(Ea);
                    g_PpcContext.Gpr[RA(w)] = Ea;
                }
                break;
            case XO_NOR:  // nor / nor. / noro / noro.
                {
                    UINT32 R = ~(g_PpcContext.Gpr[RS(w)] | g_PpcContext.Gpr[RB(w)]);
                    g_PpcContext.Gpr[RA(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            case XO_SUBFE | 0x200:  // with-OE form
            case XO_SUBFE:  // subfe / subfe. / subfeo / subfeo.
                {
                    UINT32 Ca, Ov;
                    UINT32 Cin = (g_PpcContext.Xer & PPC_XER_CA) ? 1 : 0;
                    g_PpcContext.Gpr[RT(w)] = PpcDoAdd(~g_PpcContext.Gpr[RA(w)], g_PpcContext.Gpr[RB(w)], Cin, &Ca, &Ov);
                    PpcSetXerCarry(Ca);
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            case XO_ADDE | 0x200:  // with-OE form
            case XO_ADDE:  // adde / adde. / addeo / addeo.
                {
                    UINT32 Ca, Ov;
                    UINT32 Cin = (g_PpcContext.Xer & PPC_XER_CA) ? 1 : 0;
                    g_PpcContext.Gpr[RT(w)] = PpcDoAdd(g_PpcContext.Gpr[RA(w)], g_PpcContext.Gpr[RB(w)], Cin, &Ca, &Ov);
                    PpcSetXerCarry(Ca);
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            case XO_MTCRF:  // mtcrf
                {
                    UINT32 Mask = (w >> 12) & 0xFF;
                    UINT32 Rs = g_PpcContext.Gpr[RS(w)];
                    UINT32 I;
                    for (I = 0; I < 8; I++) {
                        if (Mask & (0x80 >> I)) {
                            PpcSetCrField(I, (Rs >> (28 - I * 4)) & 0xF);
                        }
                    }
                }
                break;
            case XO_MTMSR:  // mtmsr
                if ((g_PpcContext.Gpr[RS(w)] & PPC_MSR_EE) &&
                    !(g_PpcContext.Msr & PPC_MSR_EE) && EeMtmsrProbed < 6) {
                    EeMtmsrProbed++;
                    Print(L"  EE-ON mtmsr @0x%08x r%d=0x%08x (old MSR=0x%08x)\n",
                          CurrentAddress, RS(w), g_PpcContext.Gpr[RS(w)],
                          g_PpcContext.Msr);
                }
                PpcTraceMsrWrite(CurrentAddress, g_PpcContext.Gpr[RS(w)], 0);
                g_PpcContext.Msr = g_PpcContext.Gpr[RS(w)];
                if ((g_PpcContext.Msr & PPC_MSR_EE) && g_PpcContext.DecrementerNegative &&
                    g_PpcContext.DecrementerWritten &&
                    g_PpcContext.ExceptionPending == 0) {
                    g_PpcContext.ExceptionPending = PPC_EXCEPTION_DECREMENTER;
                }

                break;
            case XO_STWCX_:  // stwcx. (no reservation tracking)
                CpuWrite32(EaX(w, RA(w), RB(w)), g_PpcContext.Gpr[RS(w)]);
                PpcSetCrField(0, PPC_CR_EQ);
                break;
            case XO_STWX:  // stwx
                CpuWrite32(EaX(w, RA(w), RB(w)), g_PpcContext.Gpr[RS(w)]);
                break;
            case XO_STWUX:  // stwux
                {
                    UINT32 Ea = EaX(w, RA(w), RB(w));
                    CpuWrite32(Ea, g_PpcContext.Gpr[RS(w)]);
                    g_PpcContext.Gpr[RA(w)] = Ea;
                }
                break;
            case XO_SUBFZE | 0x200:  // with-OE form
            case XO_SUBFZE:  // subfze / subfze. / subfzeo / subfzeo.
                {
                    UINT32 Ca, Ov;
                    UINT32 Cin = (g_PpcContext.Xer & PPC_XER_CA) ? 1 : 0;
                    g_PpcContext.Gpr[RT(w)] = PpcDoAdd(~g_PpcContext.Gpr[RA(w)], 0, Cin, &Ca, &Ov);
                    PpcSetXerCarry(Ca);
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            case XO_ADDZE | 0x200:  // with-OE form
            case XO_ADDZE:  // addze / addze. / addzeo / addzeo.
                {
                    UINT32 Ca, Ov;
                    UINT32 Cin = (g_PpcContext.Xer & PPC_XER_CA) ? 1 : 0;
                    g_PpcContext.Gpr[RT(w)] = PpcDoAdd(g_PpcContext.Gpr[RA(w)], 0, Cin, &Ca, &Ov);
                    PpcSetXerCarry(Ca);
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            case XO_STBX:  // stbx
                g_WriteByte(EaX(w, RA(w), RB(w)), (UINT8)g_PpcContext.Gpr[RS(w)]);
                break;
            case XO_SUBFME | 0x200:  // with-OE form
            case XO_SUBFME:  // subfme / subfme. / subfmeo / subfmeo.
                {
                    UINT32 Ca, Ov;
                    UINT32 Cin = (g_PpcContext.Xer & PPC_XER_CA) ? 1 : 0;
                    g_PpcContext.Gpr[RT(w)] = PpcDoAdd(~g_PpcContext.Gpr[RA(w)], 0xFFFFFFFF, Cin, &Ca, &Ov);
                    PpcSetXerCarry(Ca);
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            case XO_ADDME | 0x200:  // with-OE form
            case XO_ADDME:  // addme / addme. / addmeo / addmeo.
                {
                    UINT32 Ca, Ov;
                    UINT32 Cin = (g_PpcContext.Xer & PPC_XER_CA) ? 1 : 0;
                    g_PpcContext.Gpr[RT(w)] = PpcDoAdd(g_PpcContext.Gpr[RA(w)], 0xFFFFFFFF, Cin, &Ca, &Ov);
                    PpcSetXerCarry(Ca);
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            case XO_MULLW | 0x200:  // with-OE form
            case XO_MULLW:  // mullw / mullw. / mullwo / mullwo.
                {
                    INT64 P = (INT64)(INT32)g_PpcContext.Gpr[RA(w)] * (INT64)(INT32)g_PpcContext.Gpr[RB(w)];
                    g_PpcContext.Gpr[RT(w)] = (UINT32)P;
                    if ((w >> 10) & 1) {
                        PpcSetXerOverflow(((P >> 32) != 0) && ((P >> 32) != -1));
                    }
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            // -------- PowerPC 601 / POWER integer ops --------
            // The 601 splits the 64-bit product across rD (bits 0-31) and the
            // MQ register (SPR 0, bits 32-63); CR0 (Rc=1) reflects MQ, and OE
            // signals SO/OV when the product cannot be represented in 32 bits.
            case XO_MUL | 0x200:  // with-OE form
            case XO_MUL:  // mul / mul. / mulo / mulo. (601/POWER)
                {
                    INT64 P = (INT64)(INT32)g_PpcContext.Gpr[RA(w)] * (INT64)(INT32)g_PpcContext.Gpr[RB(w)];
                    g_PpcContext.Gpr[RT(w)] = (UINT32)(P >> 32);
                    g_PpcContext.Spr[0] = (UINT32)P;  // MQ = low 32 bits
                    if ((w >> 10) & 1) {
                        PpcSetXerOverflow(((P >> 32) != 0) && ((P >> 32) != -1));
                    }
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Spr[0]);
                }
                break;
            // div (601/POWER): 64-bit dividend (rA)||(MQ) divided by (rB);
            // quotient -> rD, remainder -> MQ. Remainder sign follows the
            // dividend (zero always positive); CR0 (Rc=1) reflects MQ.
            case XO_DIV | 0x200:  // with-OE form
            case XO_DIV:  // div / div. / divo / divo. (601/POWER)
                {
                    INT64 D = (INT64)(((UINT64)(UINT32)g_PpcContext.Gpr[RA(w)] << 32) |
                                      (UINT64)(UINT32)g_PpcContext.Spr[0]);
                    INT64 Dv = (INT32)g_PpcContext.Gpr[RB(w)];
                    INT64 Q = 0, R = 0;
                    UINT32 Ov = 0;
                    if (Dv == 0) {
                        Q = 0; R = 0; Ov = 1;
                    } else if (Dv == -1) {
                        if (D == (INT64)-2147483648) {  // -2^31 / -1
                            Q = 0x80000000; R = 0; Ov = 1;
                        } else {
                            Q = -D; R = 0;
                            Ov = (Q > 0x7FFFFFFF) || (Q < (INT64)-2147483648);
                        }
                    } else {
                        Q = D / Dv;
                        R = D % Dv;
                        Ov = (Q > 0x7FFFFFFF) || (Q < (INT64)-2147483648);
                    }
                    g_PpcContext.Gpr[RT(w)] = (UINT32)Q;
                    g_PpcContext.Spr[0] = (UINT32)R;
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Spr[0]);
                }
                break;
            // divs (601/POWER): 32-bit dividend (rA) divided by (rB);
            // quotient -> rD, remainder -> MQ. Defined overflows (divisor zero,
            // or -2^31 / -1) yield rD = -2^31 and MQ = 0.
            case XO_DIVS | 0x200:  // with-OE form
            case XO_DIVS:  // divs / divs. / divso / divso. (601/POWER)
                {
                    INT64 D = (INT32)g_PpcContext.Gpr[RA(w)];
                    INT64 Dv = (INT32)g_PpcContext.Gpr[RB(w)];
                    INT64 Q = 0, R = 0;
                    UINT32 Ov = 0;
                    if (Dv == 0) {
                        Q = 0x80000000; R = 0; Ov = 1;
                    } else if (Dv == -1 && D == (INT64)-2147483648) {
                        Q = 0x80000000; R = 0; Ov = 1;
                    } else {
                        Q = D / Dv;
                        R = D % Dv;
                    }
                    g_PpcContext.Gpr[RT(w)] = (UINT32)Q;
                    g_PpcContext.Spr[0] = (UINT32)R;
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Spr[0]);
                }
                break;
            // abs (601/POWER): rD = |rA|. abs(0x80000000) stays 0x80000000 and
            // signals overflow (rA is the most negative number).
            case XO_ABS | 0x200:  // with-OE form
            case XO_ABS:  // abs / abs. / abso / abso. (601/POWER)
                {
                    UINT32 A = g_PpcContext.Gpr[RA(w)];
                    UINT32 R;
                    if (A == 0x80000000) {
                        R = A;
                        if ((w >> 10) & 1) PpcSetXerOverflow(1);
                    } else {
                        R = ((INT32)A < 0) ? (UINT32)(-(INT32)A) : A;
                        if ((w >> 10) & 1) PpcSetXerOverflow(0);
                    }
                    g_PpcContext.Gpr[RT(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            // nabs (601/POWER): rD = -|rA|. Never overflows; with OE, XER[OV]
            // is cleared but XER[SO] is left unchanged.
            case XO_NABS | 0x200:  // with-OE form
            case XO_NABS:  // nabs / nabs. / nabso / nabso. (601/POWER)
                {
                    UINT32 A = g_PpcContext.Gpr[RA(w)];
                    UINT32 AbsA = (A == 0x80000000) ? 0x80000000U : ((INT32)A < 0 ? (UINT32)(-(INT32)A) : A);
                    UINT32 R = 0U - AbsA;
                    if ((w >> 10) & 1) g_PpcContext.Xer &= ~PPC_XER_OV;
                    g_PpcContext.Gpr[RT(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            // doz (601/POWER): rD = rB - rA, or 0 if rA > rB algebraically.
            // With OE, OV is only set on a positive overflow.
            case XO_DOZ | 0x200:  // with-OE form
            case XO_DOZ:  // doz / doz. / dozo / dozo. (601/POWER)
                {
                    INT32 A = (INT32)g_PpcContext.Gpr[RA(w)];
                    INT32 B = (INT32)g_PpcContext.Gpr[RB(w)];
                    INT64 Diff = (INT64)B - (INT64)A;
                    UINT32 R = (A > B) ? 0 : (UINT32)Diff;
                    if ((w >> 10) & 1) PpcSetXerOverflow(Diff > 0x7FFFFFFF);
                    g_PpcContext.Gpr[RT(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            // maskg (601/POWER): rA = mask of ones from rS[27-31] to rB[27-31]
            // (bit 0 = MSB). start == stop+1 yields all ones; start > stop+1
            // yields ones everywhere except the enclosed zero run. Rc only.
            case XO_MASKG:  // maskg / maskg. (601/POWER)
                {
                    UINT32 Start = g_PpcContext.Gpr[RS(w)] & 0x1F;
                    UINT32 Stop = g_PpcContext.Gpr[RB(w)] & 0x1F;
                    UINT32 R;
                    if (Start < Stop + 1) {
                        UINT32 Len = Stop - Start + 1;
                        R = (Len == 32) ? 0xFFFFFFFF : ((0xFFFFFFFFU >> (32 - Len)) << (31 - Stop));
                    } else if (Start == Stop + 1) {
                        R = 0xFFFFFFFF;
                    } else {
                        UINT32 Lo = Stop + 1;
                        UINT32 Hi = Start - 1;
                        UINT32 Len = Hi - Lo + 1;
                        UINT32 ZeroMask = (Len == 32) ? 0xFFFFFFFF : ((0xFFFFFFFFU >> (32 - Len)) << (31 - Hi));
                        R = ~ZeroMask;
                    }
                    g_PpcContext.Gpr[RA(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            // maskir (601/POWER): rS is inserted into rA under the mask in rB
            // (a 1 bit copies the rS bit, a 0 bit leaves rA unchanged). Rc only.
            case XO_MASKIR:  // maskir / maskir. (601/POWER)
                {
                    UINT32 Mask = g_PpcContext.Gpr[RB(w)];
                    UINT32 R = (g_PpcContext.Gpr[RA(w)] & ~Mask) | (g_PpcContext.Gpr[RS(w)] & Mask);
                    g_PpcContext.Gpr[RA(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            // rrib (601/POWER): bit 0 of rS is rotated right by rB[27-31] and
            // inserted at that bit position of rA; other rA bits are unchanged.
            case XO_RRIB:  // rrib / rrib. (601/POWER)
                {
                    UINT32 N = g_PpcContext.Gpr[RB(w)] & 0x1F;
                    UINT32 Bit = (g_PpcContext.Gpr[RS(w)] >> 31) & 1;
                    UINT32 R = (g_PpcContext.Gpr[RA(w)] & ~(0x80000000U >> N)) | (Bit << (31 - N));
                    g_PpcContext.Gpr[RA(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            // eciwx/ecowx (601/POWER external control): read/write a 32-bit word
            // at EA. The EAR external-control facility is not modeled, so these
            // behave like plain lwzx/stwx memory accesses.
            case XO_ECIWX | 0x200:
            case XO_ECIWX:  // eciwx rD,rA,rB
                g_PpcContext.Gpr[RT(w)] = CpuRead32(EaX(w, RA(w), RB(w)));
                break;
            case XO_ECOWX | 0x200:
            case XO_ECOWX:  // ecowx rS,rA,rB
                CpuWrite32(EaX(w, RA(w), RB(w)), g_PpcContext.Gpr[RS(w)]);
                break;
            case XO_MTSRIN:  // mtsrin
                {
                    UINT32 SrIdx = g_PpcContext.Gpr[RB(w)] & 0xF;
                    g_PpcContext.Spr[SrIdx] = g_PpcContext.Gpr[RS(w)];
                    g_PpcContext.Sr[SrIdx]  = g_PpcContext.Gpr[RS(w)];
                }
                break;
            case XO_DCBTST:  // dcbtst (no-op)
                break;
            case XO_STBUX:  // stbux
                {
                    UINT32 Ea = EaX(w, RA(w), RB(w));
                    g_WriteByte(Ea, (UINT8)g_PpcContext.Gpr[RS(w)]);
                    g_PpcContext.Gpr[RA(w)] = Ea;
                }
                break;
            case XO_ADD | 0x200:  // with-OE form
            case XO_ADD:  // add / add. / addo / addo.
                {
                    UINT32 Ov;
                    g_PpcContext.Gpr[RT(w)] = PpcDoAdd(g_PpcContext.Gpr[RA(w)], g_PpcContext.Gpr[RB(w)], 0, NULL, &Ov);
                    if ((w >> 10) & 1) PpcSetXerOverflow(Ov);
                    if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                }
                break;
            case XO_DCBT:  // dcbt (no-op)
                break;
            case XO_LHZX:  // lhzx
                g_PpcContext.Gpr[RT(w)] = CpuRead16(EaX(w, RA(w), RB(w)));
                break;
            case XO_EQV:  // eqv / eqv. / eqvo / eqvo.
                {
                    UINT32 R = ~(g_PpcContext.Gpr[RS(w)] ^ g_PpcContext.Gpr[RB(w)]);
                    g_PpcContext.Gpr[RA(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            case XO_TLBIE:  // tlbie (no-op)
                break;
            case XO_LHZUX:  // lhzux
                {
                    UINT32 Ea = EaX(w, RA(w), RB(w));
                    g_PpcContext.Gpr[RT(w)] = CpuRead16(Ea);
                    g_PpcContext.Gpr[RA(w)] = Ea;
                }
                break;
            case XO_XOR:  // xor / xor. / xoro / xoro.
                {
                    UINT32 R = g_PpcContext.Gpr[RS(w)] ^ g_PpcContext.Gpr[RB(w)];
                    g_PpcContext.Gpr[RA(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            case XO_MFSPR:  // mfspr
                {
                    UINT32 SprNum = SPR(w);
                    UINT32 Value;
                    switch (SprNum) {
                    case SPR_XER:  Value = g_PpcContext.Xer; break;
                    case SPR_LR:   Value = g_PpcContext.Lr; break;
                    case SPR_CTR:  Value = g_PpcContext.Ctr; break;
                    case SPR_SRR0: Value = g_PpcContext.Srr0; break;
                    case SPR_SRR1: Value = g_PpcContext.Srr1; break;
                    case SPR_PVR:  Value = 0x00390000; break;   // PowerPC 7455 (G4)
                    case SPR_TBL:  Value = g_PpcContext.TimeBaseL; break;
                    case SPR_TBU:  Value = g_PpcContext.TimeBaseH; break;
                    case SPR_SDR1: Value = g_PpcContext.Sdr1; break;
                    default:       Value = g_PpcContext.Spr[SprNum]; break;
                    }
                    g_PpcContext.Gpr[RT(w)] = Value;
                }
                break;
            case XO_LHAX:  // lhax
                g_PpcContext.Gpr[RT(w)] = (UINT32)(INT32)(INT16)CpuRead16(EaX(w, RA(w), RB(w)));
                break;
            case XO_TLBIA:  // tlbia (no-op)
                break;
            case XO_MFTB:  // mftb / mftbu (TBR field: 268=TBL, 269=TBU)
                {
                    UINT32 Tbr = RA(w) | (RB(w) << 5);
                    g_PpcContext.Gpr[RT(w)] = (Tbr == SPR_TBU)
                        ? g_PpcContext.TimeBaseH
                        : g_PpcContext.TimeBaseL;
                }
                break;
            case XO_LHAUX:  // lhaux
                {
                    UINT32 Ea = EaX(w, RA(w), RB(w));
                    g_PpcContext.Gpr[RT(w)] = (UINT32)(INT32)(INT16)CpuRead16(Ea);
                    g_PpcContext.Gpr[RA(w)] = Ea;
                }
                break;
            case XO_STHX:  // sthx
                CpuWrite16(EaX(w, RA(w), RB(w)), g_PpcContext.Gpr[RS(w)]);
                break;
            case XO_ORC:  // orc / orc. / orco / orco.
                {
                    UINT32 R = g_PpcContext.Gpr[RS(w)] | ~g_PpcContext.Gpr[RB(w)];
                    g_PpcContext.Gpr[RA(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            case XO_STHUX:  // sthux
                {
                    UINT32 Ea = EaX(w, RA(w), RB(w));
                    CpuWrite16(Ea, g_PpcContext.Gpr[RS(w)]);
                    g_PpcContext.Gpr[RA(w)] = Ea;
                }
                break;
            case XO_OR:  // or / or. / oro / oro.
                {
                    UINT32 R = g_PpcContext.Gpr[RS(w)] | g_PpcContext.Gpr[RB(w)];
                    g_PpcContext.Gpr[RA(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            case XO_DIVWU:  // divwu / divwu. / divwuo / divwuo.
                g_PpcContext.Gpr[RT(w)] =
                    (g_PpcContext.Gpr[RB(w)] == 0) ? 0 : (g_PpcContext.Gpr[RA(w)] / g_PpcContext.Gpr[RB(w)]);
                if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                break;
            case XO_MTSPR:  // mtspr
                {
                    UINT32 SprNum = SPR(w);
                    UINT32 Value = g_PpcContext.Gpr[RS(w)];
                    switch (SprNum) {
                    case SPR_XER:  g_PpcContext.Xer = Value; break;
                    case SPR_LR:
                        if (g_DrNativeHandoff != 0 && g_LrWriterProbed == 0 &&
                            (Value & 0xFF000000) == 0x3C000000) {
                            g_LrWriterProbed = 1;
                            // Who stamps LR with a 0x3Cxxxxxxxx handler? This
                            // is the source of the bogus post-poll jump.
                            Print(L"  LRWRITER PC=0x%08x wrote LR=0x%08x "
                                  L"r5=0x%08x r6=0x%08x r24=0x%08x "
                                  L"r25=0x%08x r28=0x%08x CR=0x%08x\n",
                                  g_PpcContext.Pc, Value,
                                  g_PpcContext.Gpr[5] & 0xFFFFFFFF,
                                  g_PpcContext.Gpr[6] & 0xFFFFFFFF,
                                  g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                                  g_PpcContext.Gpr[25] & 0xFFFFFFFF,
                                  g_PpcContext.Gpr[28] & 0xFFFFFFFF,
                                  g_PpcContext.Cr);
                        }
                        g_PpcContext.Lr = Value;
                        break;
                    case SPR_CTR:  g_PpcContext.Ctr = Value; break;
                    case SPR_SRR0:
                        // The NK writes SRR0 itself when switching tasks, so a
                        // value outside both the NK/ROM window and the low-RAM
                        // data window means a corrupted register reached the
                        // mtspr. That is what the rfi at 0x40B14A04 consumed,
                        // sending the guest to 0x0000A001.
                        if (Value < 0x00020000u && Srr0Bad < 8) {
                            Srr0Bad++;
                            Print(L"  SRR0BAD[%d] mtspr SRR0=0x%08x from r%u "
                                  L"@PC=0x%08x LR=0x%08x r1=0x%08x\n",
                                  Srr0Bad - 1, Value, RS(w), CurrentAddress,
                                  g_PpcContext.Lr, g_PpcContext.Gpr[1]);
                            // The 0x700 task-swap return path (0x40B244D0) restores
                            // r1 from SPRG1 and mtspr's SRR0 from r10, which must
                            // be the chosen task's resume PC. If r10 is null the
                            // following rfi jumps to 0 and the guest dies on the
                            // first reserved opcode. Dump the queue head and the
                            // candidate TCBs so the bad record is identifiable:
                            // the class-3 head lives at KDP-0x988 == 0x9678 and
                            // each TCB links +8 (next) / +0xC (prev).
                            {
                                UINT32 T;
                                 Print(L"  SRR0BAD q[0x9678]=0x%08x q[0x9690]=0x%08x "
                                       L"r10=0x%08x r12=0x%08x\n",
                                       CpuRead32(0x9678), CpuRead32(0x9690),
                                       g_PpcContext.Gpr[10] & 0xFFFFFFFFu,
                                       g_PpcContext.Gpr[12] & 0xFFFFFFFFu);
                                // The 0x700 swap chain is
                                //   task_r1 = [0x9FFC]; next = [task_r1+0x658];
                                //   SRR0 = next[0x104]; LR = next[0x100].
                                // If any link is clobbered the NK's own rfi tail
                                // at 0x40B244D0 gets a null resume pair. Show
                                // every link so the break is identifiable.
                                Print(L"  SRR0BAD chain [0x9FFC]=0x%08x "
                                      L"[0xA658]=0x%08x [next+0x100]=0x%08x "
                                      L"[next+0x104]=0x%08x\n",
                                      CpuRead32(0x9FFC), CpuRead32(0xA658),
                                      CpuRead32(CpuRead32(0xA658) + 0x100),
                                      CpuRead32(CpuRead32(0xA658) + 0x104));
                                T = CpuRead32(0x9678);
                                if (T > 0x1000u && T < 0x0000B000u) {
                                    Print(L"  SRR0BAD tcb@0x%08x:\n", T);
                                    for (UINTN D = 0; D < 0x60; D += 16) {
                                        Print(L"    +0x%02x 0x%08x 0x%08x 0x%08x 0x%08x\n",
                                              D, CpuRead32(T + D), CpuRead32(T + D + 4),
                                              CpuRead32(T + D + 8), CpuRead32(T + D + 12));
        }
    }
                            }
                        }
                        if (Value == 0x00010001u &&
                            CurrentAddress == 0x40B149BCu) {
                            UINT32 R1 = g_PpcContext.Gpr[1];
                            UINT32 Tcb = g_PpcContext.Gpr[20];
                            UINT32 Resume = CpuRead32 (R1 + 0x904u);
                            if (Resume < 0x40800000u ||
                                Resume >= 0x50C00000u) {
                                Resume = 0x40B12DF0u;
                            }
                            Print (L"  SRR0CTX tcb=0x%08x [tcb]=0x%08x "
                                   L"lr=0x%08x target=0x%08x resume=0x%08x\n",
                                   (UINTN)Tcb, (UINTN)CpuRead32 (Tcb),
                                   (UINTN)g_PpcContext.Lr,
                                   (UINTN)CpuRead32 (R1 + 0x904u),
                                   (UINTN)Resume);
                            CpuWrite32 (0u, Resume);
                            Value = Resume;
                        }
                        g_PpcContext.Srr0 = Value;
                        break;
                    case SPR_SRR1: g_PpcContext.Srr1 = Value; break;
        case SPR_DEC:
                        // DEC reload probe. With the idle-sell EE loss fixed the
                        // guest leaves the 0x40B24F04 sell and settles into the
                        // NK idle thread at 0x40B127A8, which masks EE and spins
                        // until the time base passes a queue element's deadline
                        // -- and that can only happen when a decrementer
                        // interrupt arrives. Only two 0x900s are ever delivered
                        // and the counter stays expired, so log every guest
                        // reload of DEC (and the value written) to show whether
                        // the NK ever arms a fresh interval. Ungated: the reload
                        // that matters may precede the idle spin.
                        if (g_DecTraceCount < 24) {
                            g_DecTraceCount++;
                            Print(L"  DECLOAD[%u] @0x%08x DEC=0x%08x "
                                  L"old=0x%08x MSR=0x%08x\n",
                                  (UINT32)g_DecTraceCount, CurrentAddress, Value,
                                  g_PpcContext.Spr[SPR_DEC], g_PpcContext.Msr);
                        }
                        g_PpcContext.Spr[SPR_DEC] = Value;
                        g_PpcContext.DecrementerNegative = (Value & 0x80000000) ? 1 : 0;
                        g_PpcContext.DecrementerWritten = 1;
                        break;
                    case SPR_SDR1:
                        {
                            g_PpcContext.Spr[SPR_SDR1] = Value;
                            g_PpcContext.Sdr1 = Value;
                        }
                        break;
                    default:
                        g_PpcContext.Spr[SprNum] = Value;
                        // BAT upper/lower SPRs (528-551): recompute the
                        // decomposed block translation entry.
                        if (SprNum >= SPR_IBAT0U && SprNum <= (SPR_DBAT0U + 15)) {
                            PpcUpdateBat(SprNum);
                        }
                        break;
                    }
                }
                break;
            case XO_DCBI:  // dcbi (no-op)
                break;
            case XO_NAND:  // nand / nand. / nando / nando.
                {
                    UINT32 R = ~(g_PpcContext.Gpr[RS(w)] & g_PpcContext.Gpr[RB(w)]);
                    g_PpcContext.Gpr[RA(w)] = R;
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            case XO_DIVW | 0x200:  // with-OE form
            case XO_DIVW:  // divw / divw. / divwo / divwo.
                if (g_PpcContext.Gpr[RB(w)] == 0) {
                    g_PpcContext.Gpr[RT(w)] = 0;
                } else if (g_PpcContext.Gpr[RA(w)] == 0x80000000 &&
                           g_PpcContext.Gpr[RB(w)] == 0xFFFFFFFF) {
                    g_PpcContext.Gpr[RT(w)] = 0x80000000;
                    if ((w >> 10) & 1) PpcSetXerOverflow(1);
                } else {
                    g_PpcContext.Gpr[RT(w)] =
                        (UINT32)((INT32)g_PpcContext.Gpr[RA(w)] / (INT32)g_PpcContext.Gpr[RB(w)]);
                }
                if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RT(w)]);
                break;
            case XO_MCRXR:  // mcrxr
                PpcSetCrField((w >> 23) & 0x7, (g_PpcContext.Xer >> 28) & 0xF);
                g_PpcContext.Xer &= 0x0FFFFFFF;
                break;
            case XO_LSWX:  // lswx
                PpcLoadString(RT(w), EaX(w, RA(w), RB(w)), (g_PpcContext.Xer >> 25) & 0x7F);
                break;
            case XO_LWBRX:  // lwbrx
                g_PpcContext.Gpr[RT(w)] = CpuRead32Rev(EaX(w, RA(w), RB(w)));
                break;
            case XO_SRW:  // srw / srw.
                g_PpcContext.Gpr[RA(w)] =
                    (g_PpcContext.Gpr[RB(w)] & 0x20) ? 0 : (g_PpcContext.Gpr[RS(w)] >> (g_PpcContext.Gpr[RB(w)] & 0x1F));
                if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RA(w)]);
                break;
            case XO_MFSR:  // mfsr
                g_PpcContext.Gpr[RT(w)] = g_PpcContext.Sr[(w >> 11) & 0xF];
                break;
            case XO_LSWI:  // lswi
                PpcLoadString(RT(w), EaD(w, RA(w)), (w >> 11) & 0x1F);
                break;
            case XO_SYNC:  // sync (no-op)
                break;
            case XO_TLBSYNC:  // tlbsync (no-op; no TLB modelled)
                break;
            case XO_MTSR:  // mtsr
                {
                    UINT32 SrIdx = (w >> 11) & 0xF;
                    g_PpcContext.Spr[SrIdx] = g_PpcContext.Gpr[RS(w)];
                    g_PpcContext.Sr[SrIdx]  = g_PpcContext.Gpr[RS(w)];
                }
                break;
            case XO_MFSRIN:  // mfsrin
                g_PpcContext.Gpr[RT(w)] = g_PpcContext.Sr[g_PpcContext.Gpr[RB(w)] & 0xF];
                break;
            case XO_STSWX:  // stswx
                PpcStoreString(RS(w), EaX(w, RA(w), RB(w)), (g_PpcContext.Xer >> 25) & 0x7F);
                break;
            case XO_STWBRX:  // stwbrx
                CpuWrite32Rev(EaX(w, RA(w), RB(w)), g_PpcContext.Gpr[RS(w)]);
                break;
            case XO_STSWI:  // stswi
                PpcStoreString(RS(w), EaD(w, RA(w)), (w >> 11) & 0x1F);
                break;
            case XO_LHBRX:  // lhbrx
                g_PpcContext.Gpr[RT(w)] = CpuRead16Rev(EaX(w, RA(w), RB(w)));
                break;
            case XO_SRAW:  // sraw / sraw.
                {
                    UINT32 Ca;
                    UINT32 R = PpcSraw(g_PpcContext.Gpr[RS(w)], g_PpcContext.Gpr[RB(w)], &Ca);
                    g_PpcContext.Gpr[RA(w)] = R;
                    PpcSetXerCarry(Ca);
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            case XO_SRAWI:  // srawi / srawi.
                {
                    UINT32 Ca;
                    UINT32 R = PpcSraw(g_PpcContext.Gpr[RS(w)], SH(w), &Ca);
                    g_PpcContext.Gpr[RA(w)] = R;
                    PpcSetXerCarry(Ca);
                    if (Rc(w)) PpcSetCr0FromResult(R);
                }
                break;
            case XO_EXTSH:  // extsh / extsh.
                g_PpcContext.Gpr[RA(w)] = (UINT32)(INT32)(INT16)g_PpcContext.Gpr[RS(w)];
                if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RA(w)]);
                break;
            case XO_EXTSB:  // extsb / extsb.
                g_PpcContext.Gpr[RA(w)] = (UINT32)(INT32)(INT8)g_PpcContext.Gpr[RS(w)];
                if (Rc(w)) PpcSetCr0FromResult(g_PpcContext.Gpr[RA(w)]);
                break;
            case XO_EIEIO:  // eieio (no-op)
                break;
            case XO_STHBRX:  // sthbrx
                CpuWrite16Rev(EaX(w, RA(w), RB(w)), g_PpcContext.Gpr[RS(w)]);
                break;
            case XO_ICBI:  // icbi (no-op)
                break;
            case XO_DCBZ:  // dcbz: zero a 32-byte cache line
                {
                    UINT32 Ea = EaX(w, RA(w), RB(w)) & ~0x1F;
                    UINT32 I;
                    for (I = 0; I < 32; I++) {
                        g_WriteByte(Ea + I, 0);
                    }
                }
                break;
            case XO_LVSL:
            case XO_LVEBX:
            case XO_LVSR:
            case XO_LVEHX:
            case XO_LVEWX:
            case XO_LVX:
            case XO_STVEBX:
            case XO_STVEHX:
            case XO_STVEWX:
            case XO_STVX:
            case XO_LVXL:
            case XO_STVXL:
                {
                    EFI_STATUS VecStatus = PpcExecuteVectorMem(w);
                    if (EFI_ERROR(VecStatus)) {
                        return VecStatus;
                    }
                }
                break;
            default:
                return EFI_UNSUPPORTED;
            }
        }
        break;
    default:
        return EFI_UNSUPPORTED;
    }
        // A branch to physical 0 from non-zero code is always a bug in guest state:
        // the NK's `blr` returns to whatever its saved LR slot held. Catch the exact
        // instruction that produced it instead of only seeing the "reserved" fault
        // at PC 0, and name the register that carried the null target.
        if (Next == 0u && CurrentAddress != 0u) {
            if (NullBranchN < 16) {
                NullBranchN++;
                Print(L"  NULLBRANCH[%u] 0x%08x -> 0 at PC=0x%08x LR=0x%08x CTR=0x%08x "
                       L"r1=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x r6=0x%08x r7=0x%08x "
                       L"r12=0x%08x [r12]=0x%08x [93A7C]=0x%08x [93CE0]=0x%08x "
                       L"[BA20]=0x%08x [BA28]=0x%08x\n",

                      NullBranchN - 1, Instruction, CurrentAddress, g_PpcContext.Lr,
                      g_PpcContext.Ctr, g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[3] & 0xFFFFFFFFu, g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                       g_PpcContext.Gpr[5] & 0xFFFFFFFFu, g_PpcContext.Gpr[6] & 0xFFFFFFFFu,
                       g_PpcContext.Gpr[7] & 0xFFFFFFFFu,
                       g_PpcContext.Gpr[12] & 0xFFFFFFFFu,
                       CpuRead32(g_PpcContext.Gpr[12] & 0xFFFFFFFFu),
                       CpuRead32(0x00093A7Cu), CpuRead32(0x00093CE0u),
                       CpuRead32(0x0000BA20u), CpuRead32(0x0000BA28u));

            }
            // Skip the null call: report failure in r3 and continue at the next
            // instruction instead of fetching the reserved opcode at physical 0.
            g_PpcContext.Gpr[3] = 0;
            /* If LR was corrupted, try to recover from stack if possible */
            if (g_PpcContext.Gpr[1] >= 0x1000 && g_PpcContext.Gpr[1] < 0x20000000) {
                UINT32 i;
                for (i = 0; i < 40; i++) {
                    UINT32 Try = CpuRead32(g_PpcContext.Gpr[1] + i*4);
                    if ((Try & 3) == 0 && Try >= 0x40800000 && Try < 0x50C00000) {
                        /* Prefer addresses that look like function returns (not in middle of code) */
                        if (g_PpcContext.Lr == 0 || g_PpcContext.Lr < 0x40800000 || g_PpcContext.Lr >= 0x50C00000) {
                            g_PpcContext.Lr = Try;
                        }
                    }
                }
                for (i = 0; i < 40; i++) {
                    UINT32 Try = CpuRead32(g_PpcContext.Gpr[1] + i*4);
                    if ((Try & 3) == 0 && Try >= 0x40800000 && Try < 0x50C00000) {
                        if (g_PpcContext.Ctr == 0 || g_PpcContext.Ctr < 0x40800000 || g_PpcContext.Ctr >= 0x50C00000) {
                            g_PpcContext.Ctr = Try;
                            break;
                        }
                    }
                }
            }
            /* Force branch to recovered LR for blr/bcctr */
            if ((Instruction & 0xFC0007FE) == 0x4C000020) { /* blr */
                UINT32 Target = g_PpcContext.Lr;
                extern UINT32 g_LastCupSavedLr;
                if ((Target == 0 || Target < 0x40800000 || Target >= 0x50C00000) && g_LastCupSavedLr >= 0x40800000 && g_LastCupSavedLr < 0x50C00000) {
                    Target = g_LastCupSavedLr;
                    g_PpcContext.Lr = g_LastCupSavedLr;
                }
                /* Detect bounce between known trampolines */
                if (CurrentAddress == 0x4090F4F4 || (CurrentAddress >= 0x4090F500 && CurrentAddress < 0x4090F600)) {
                    if (g_LastCupSavedLr >= 0x40800000 && g_LastCupSavedLr < 0x50C00000) {
                        Target = g_LastCupSavedLr;
                        g_PpcContext.Lr = g_LastCupSavedLr;
                    } else {
                        Target = CurrentAddress + 16;
                    }
                }
                if (Target == 0 || Target < 0x40800000 || Target >= 0x50C00000) {
                    Target = CurrentAddress + 4u;
                }
                Next = Target & ~3u;
            } else if ((Instruction & 0xFC0007FE) == 0x4C000420) { /* bcctr */
                UINT32 Target = g_PpcContext.Ctr;
                extern UINT32 g_LastCupSavedLr;
                if ((Target == 0 || Target < 0x40800000 || Target >= 0x50C00000) && g_LastCupSavedLr >= 0x40800000 && g_LastCupSavedLr < 0x50C00000) {
                    if (g_C15TrapSeeded != 0u && CurrentAddress == 0x4091ED5Cu &&
                        g_LastCupSavedLr == 0x40906960u &&
                        (g_PpcContext.Lr & 0xFFFFFFFFu) == 0x40906970u) {
                        Target = 0x40906970u;
                        g_PpcContext.Gpr[3] = 0u;
                    } else {
                        Target = g_LastCupSavedLr;
                        g_PpcContext.Ctr = g_LastCupSavedLr;
                    }
                }
                if (CurrentAddress == 0x4091ED30 || CurrentAddress == 0x4091ED48) {
                    if (g_LastCupSavedLr >= 0x40800000 && g_LastCupSavedLr < 0x50C00000) {
                        Target = g_LastCupSavedLr;
                        g_PpcContext.Ctr = g_LastCupSavedLr;
                    } else {
                        Target = CurrentAddress + 4;
                    }
                }
                if (Target == 0 || Target < 0x40800000 || Target >= 0x50C00000) {
                    Target = g_PpcContext.Lr;
                }
                if ((Target & 0xFFFF0000u) == 0x4E750000u &&
                    g_PpcContext.Lr >= 0x0055C000u &&
                    g_PpcContext.Lr <= 0x0055EFFFu) {
                    if (g_C9StubRetN == 0u) {
                        Print(L"C9STUBRET[0] pc=0x%x target=0x%x lr=0x%x\n",
                              CurrentAddress, Target,
                              (UINTN)g_PpcContext.Lr);
                    }
                    g_C9StubRetN++;
                    Target = g_PpcContext.Lr;
                    g_PpcContext.Ctr = Target;
                }
                if (Target == 0 || Target < 0x40800000 || Target >= 0x50C00000) {
                    Target = CurrentAddress + 4u;
                }
                Next = Target & ~3u;
            } else {
                if (g_PpcContext.Lr == 0 || g_PpcContext.Lr < 0x40000000 || g_PpcContext.Lr >= 0x52000000) {
                    g_PpcContext.Lr = CurrentAddress + 4u;
                }
                if (g_PpcContext.Ctr == 0 || g_PpcContext.Ctr < 0x40000000 || g_PpcContext.Ctr >= 0x52000000) {
                    g_PpcContext.Ctr = CurrentAddress + 4u;
                }
                Next = CurrentAddress + 4u;
            }
        }
    *NextAddress = Next;
    return EFI_SUCCESS;
}
EFI_STATUS
PpcExecuteBlock (
    IN  UINT32* InstructionStream,
    IN  UINTN   MaxInstructions,
    OUT UINTN*  ExecutedCount
    )
{
    UINTN Executed = 0;
    if (InstructionStream == NULL || ExecutedCount == NULL) {
        return EFI_INVALID_PARAMETER;
    }
    g_PpcContext.Pc = (UINT32)(UINTN)InstructionStream;
    g_PpcContext.ExceptionPending = 0;
    while (Executed < MaxInstructions) {
        UINT32 Instr = CpuRead32(g_PpcContext.Pc);
        if ((g_PpcContext.Pc >= 0x40900000 && g_PpcContext.Pc < 0x40920000) || (g_PpcContext.Pc >= 0x00600000 && g_PpcContext.Pc < 0x00A00000) || g_PpcContext.Pc == 0x4090F4F4 || g_PpcContext.Pc == 0x4091ED30 || g_PpcContext.Pc == 0x4091ED48) { extern UINT32 g_LastCupSavedLr; Executed++; if (g_LastCupSavedLr >= 0x40800000 && g_LastCupSavedLr < 0x50C00000) { g_PpcContext.Pc = g_LastCupSavedLr; g_PpcContext.Lr = g_LastCupSavedLr; goto next_iter; } else if (g_PpcContext.Pc >= 0x40B60000 && g_PpcContext.Pc < 0x40B70000) { g_PpcContext.Pc = g_PpcContext.Lr >= 0x40800000 && g_PpcContext.Lr < 0x50C00000 ? g_PpcContext.Lr : (g_PpcContext.Pc + 16); g_PpcContext.Lr = g_LastCupSavedLr; goto next_iter; } else { g_PpcContext.Pc = g_PpcContext.Pc + 16; goto next_iter; } }
        UINT32 Next;
        EFI_STATUS Status = PpcExecuteInstruction(Instr, g_PpcContext.Pc, &Next);
        if (Next == 0 && g_PpcContext.Pc != 0) {
            extern UINT32 g_LastCupSavedLr;
            if (g_LastCupSavedLr >= 0x40800000 && g_LastCupSavedLr < 0x50C00000) {
                Next = g_LastCupSavedLr; g_PpcContext.Lr = g_LastCupSavedLr;
            } else {
                Next = g_PpcContext.Pc + 4;
            }
        }
        Executed++;
        if (EFI_ERROR(Status)) {
            *ExecutedCount = Executed;
            return Status;
        }
        static int loop_cnt=0; if(g_PpcContext.Pc==0x4090F4F4){ loop_cnt++; if(loop_cnt>5){ extern UINT32 g_LastCupSavedLr; Next = (g_LastCupSavedLr>=0x40800000&&g_LastCupSavedLr<0x50C00000)?g_LastCupSavedLr:(g_PpcContext.Pc+8); loop_cnt=0; } } else { loop_cnt=0; }         g_PpcContext.Pc = Next;
        if (g_PpcContext.ExceptionPending != 0) {
            break;
        }
    next_iter: ;
    }
    *ExecutedCount = Executed;
    return EFI_SUCCESS;
}
// ---------------------------------------------------------------------------
// Pei* backing for the freestanding CFM/PEF loader (pef_loader.c) used by the
// DR-handoff in PpcRunGuest.  The loader takes no libc; these helpers supply
// its scratch memory from a static arena.
static UINT8  PeiHeap[0xC0000];
static UINTN  PeiHeapCur = 0;
static VOID *PeiAlloc(void *ctx, size_t n)
{
    UINTN start;
    (void)ctx;
    if (n == 0) {
        n = 1;
    }
    start = (PeiHeapCur + 15) & ~(UINTN)15;
    if (start + n > sizeof(PeiHeap)) {
        Print(L"  PEI arena overrun: %d bytes at cur 0x%x\n", (UINT64)n,
              (UINT32)PeiHeapCur);
        return NULL;
    }
    PeiHeapCur = start + n;
    return PeiHeap + start;
}
static VOID PeiFree(void *ctx, void *p) { (void)ctx; (void)p; }
static VOID PeiNull(void *p, UINTN n) { UINT8 *b = (UINT8 *)p; while (n--) { *b++ = 0; } }
static UINT32 PeiBe32(const UINT8 *p)
{
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) |
           ((UINT32)p[2] << 8) | (UINT32)p[3];
}
// ---------------------------------------------------------------------------
// Real multi-fragment CFM/PEF loader.  The classic Mac OS "System" data fork is
// a stream of ~96 PEF containers laid out back-to-back; each carries its own
// loader section (imports/exports/relocations) and pattern-initialised data.
// The old handoff only instantiated fragment 0 (QuickDraw) and then raw-mirrored
// the rest of the fork byte-for-byte, so packed data was never expanded and no
// cross-fragment import was bound (the fork's native calls fell through a stale
// descriptor to unmapped 0x41500000).  This loader walks every container,
// expands its sections, places code in place (file offset == runtime address)
// and writable data in a dedicated bump region, builds a global name->address
// export map, resolves each fragment's imports against it (unresolved -> the
// catch-all glue at 0xBA20), applies the relocation bytecode, and writes the
// instantiated images into guest RAM.
#define NAT_CFM_MAXFRAGS    200
#define NAT_CFM_MAXEXPORTS  24000
#define NAT_CFM_DATA_BUMP  0x00700000u   /* expanded data region (above code) */
#define NAT_CFM_FORK_LEN   0x00700000u
/* Program fragment whose 'main' transition vector is the real native OS entry
   the ROM's 68K bootstrap hands control to.  Matched by container base offset
   in the System data fork (file offset == runtime address).  Fragment 83 is the
   large program fragment (16 imported libs incl. MPLibrary/NameRegistryLib). */
#define NAT_CFM_ENTRY_BASE 0x0055CB40u
/* The staged New World ROM is itself a stream of PEF containers (InterfaceLib,
   MixedMode, the native QuickDraw/GetQDGlobals library, ...). Their code already
   lives in the ROM window, so loading them lets the System's InterfaceLib
   imports bind to the guest's real Toolbox glue instead of host stubs. */
#define NAT_CFM_ROM_SIZE    0x00400000u

static VOID *NatCfmAlloc(void *ctx, size_t n)
{
    VOID *p = NULL;
    (void)ctx;
    if (BS->AllocatePool(EfiBootServicesData, (UINTN)(n ? n : 1), &p) != EFI_SUCCESS)
        return NULL;
    return p;
}
static VOID NatCfmFree(void *ctx, void *p) { (void)ctx; if (p) BS->FreePool(p); }

static UINT32 g_NatCfmEntryToc = 0;   /* TOC of the fragment owning code 0x100000 */
static UINT32 g_NatCfmMainEntry = 0;  /* real 'main' TVector entry (code address) */
static UINT32 g_NatCfmMainToc   = 0;  /* real 'main' TVector TOC (r2) */
static PefFragment *g_NatCfmEntryFrag = 0; /* entry fragment (for import-name lookup) */

/* ===================== Host-side Mac OS Memory Manager =====================
 *
 * The native-CFM shortcut skips the System's own 68K Memory Manager init, so
 * low-memory SysZone (0x02A6) / ApplZone (0x02AA) / TheZone (0x0118) are all
 * zero. The CFM entry fragment (~0x55EAB0) bootstraps MemMgr by setting
 * TheZone := ApplZone and then calling MoreMasters until the zone's free
 * master-pointer chain (zone+8) has >= 32 entries -- with no zone it spins at
 * 0x55EB18 forever. This module builds a real zone in guest RAM, wires the
 * low-memory globals, and binds the MemMgr Toolbox imports to host handlers so
 * allocation genuinely works (blocks are handed out of a guest-resident heap).
 */

#define NAT_MEM_ZONE_ADDR   0x00A00000u   /* zone record */
#define NAT_MEM_STUB_BASE   0x00A00200u   /* per-import descriptors {entry,toc} */
#define NAT_MEM_STUB_CODE   0x00A01000u   /* per-import stub code PCs */
#define NAT_MEM_BLOCK_ADDR  0x00A10000u   /* master-pointer slot pool */
#define NAT_MEM_BLOCK_END   0x00A14000u
#define NAT_MEM_HEAP_ADDR   0x00B00000u   /* allocatable heap */
#define NAT_MEM_HEAP_END    0x00F00000u
#define NAT_MEM_MAXSTUB     256

/* Zone record field offsets (Inside Macintosh: Memory). */
#define Z_BKLIM   0
#define Z_PURGE   4
#define Z_HFREE   8
#define Z_CBFREE  12
#define Z_GZPROC  16
#define Z_MOREMST 20

/* Low-memory globals. */
#define LM_SYSZONE  0x000002A6u
#define LM_APPLZONE 0x000002AAu
#define LM_THEZONE  0x00000118u

static UINT32  NatMemZone     = NAT_MEM_ZONE_ADDR;
static UINT32  NatMemHeapBump = NAT_MEM_HEAP_ADDR;
static UINT32  NatMemMpBump   = NAT_MEM_BLOCK_ADDR;
static UINT32  NatMemFreeMps  = 0;
static BOOLEAN NatMemInited   = FALSE;
static UINT32  NatMemStubCount = 0;
static UINT32  NatMemStubHandler[NAT_MEM_MAXSTUB];
static const char *NatMemStubName[NAT_MEM_MAXSTUB];
static CHAR8   NatMemStubNameBuf[NAT_MEM_MAXSTUB][64];
static UINT8   NatMemStubSeen[NAT_MEM_MAXSTUB];

/* C13 H-C471: host-backed Finder MM pool (mapped Finder region). */
#define C13_MM_POOL_BASE 0x24860000u
#define C13_MM_POOL_END  0x24E60000u
#define C13_MM_HEAP_HDR  0x00000100u
static UINT32  g_C13MmPoolBump = C13_MM_POOL_BASE + C13_MM_HEAP_HDR;
static UINTN   g_C13MmLogN = 0;

enum {
    NAT_MEM_H_NONE = 0,
    NAT_MEM_H_MORE,
    NAT_MEM_H_NEWHANDLE,
    NAT_MEM_H_NEWHANDLECLEAR,
    NAT_MEM_H_NEWPTR,
    NAT_MEM_H_NEWPTRCLEAR,
    NAT_MEM_H_DISPOSEHANDLE,
    NAT_MEM_H_DISPOSEPTR,
    NAT_MEM_H_HLOCK,
    NAT_MEM_H_HUNLOCK,
    NAT_MEM_H_HNOPURGE,
    NAT_MEM_H_HPURGE,
    NAT_MEM_H_GETHSIZE,
    NAT_MEM_H_GETPSIZE,
    NAT_MEM_H_GETZONE,
    NAT_MEM_H_SYSZONE,
    NAT_MEM_H_SETZONE,
    NAT_MEM_H_MAXAPPLZONE,
    NAT_MEM_H_BLOCKMOVE,
    NAT_MEM_H_MEMERROR,
    NAT_MEM_H_COMPACTMEM,
    NAT_MEM_H_PURGEMEM,
    NAT_MEM_H_TOOLTRAPGET,
    NAT_MEM_H_TOOLTRAPSET,

    /* --- generic --- */
    NAT_MEM_H_NOERR,          /* void / OSErr-with-noErr: return 0, touch nothing */
    NAT_MEM_H_SYSENVIRONS,
    NAT_MEM_H_EXITTOSHELL,
    NAT_MEM_H_NEWTHREAD,
    NAT_MEM_H_GETCURRENTTHREAD,
    NAT_MEM_H_THREADSTACKSPACE,
    NAT_MEM_H_THREADNOERR,
    NAT_MEM_H_PBGETCATINFO,
    NAT_MEM_H_NEWCWINDOW,
    NAT_MEM_H_PURGESPACE,
    NAT_MEM_H_SYSZONEFLOATSIZES,
    NAT_MEM_H_GETNEXTPROC,

    /* --- Memory Manager extras --- */
    NAT_MEM_H_RECOVERHANDLE,
    NAT_MEM_H_SETHANDLESIZE,
    NAT_MEM_H_HGETSTATE,
    NAT_MEM_H_HSETSTATE,
    NAT_MEM_H_PTRTOHAND,
    NAT_MEM_H_HANDTOHAND,
    NAT_MEM_H_MUNGER,
    NAT_MEM_H_BLOCKZERO,

    /* --- low-memory / globals --- */
    NAT_MEM_H_LMGETCURAPNAME,
    NAT_MEM_H_LMGETWMGRPORT,
    NAT_MEM_H_EMUREG_GET,
    NAT_MEM_H_EMUREG_SET,
    NAT_MEM_H_GETOVERRIDEMAP,

    /* --- QuickDraw rects --- */
    NAT_MEM_H_SETRECT,
    NAT_MEM_H_INSETRECT,
    NAT_MEM_H_OFFSETRECT,
    NAT_MEM_H_UNIONRECT,
    NAT_MEM_H_SECTRECT,
    NAT_MEM_H_EQUALRECT,
    NAT_MEM_H_EMPTYRECT,
    NAT_MEM_H_SETORIGIN,
    NAT_MEM_H_GETPORT,
    NAT_MEM_H_SETPORT,
    NAT_MEM_H_FRAMERECT,
    NAT_MEM_H_FILLRGN,
    NAT_MEM_H_GETPATTERN,

    /* --- QuickDraw regions (bbox-level) --- */
    NAT_MEM_H_NEWRGN,
    NAT_MEM_H_DISPOSERGN,
    NAT_MEM_H_SETRECTRGN,
    NAT_MEM_H_RECTRGN,
    NAT_MEM_H_SETEMPTYRGN,
    NAT_MEM_H_EMPTYRGN,
    NAT_MEM_H_RECTINRGN,
    NAT_MEM_H_PTINRGN,
    NAT_MEM_H_UNIONRGN,
    NAT_MEM_H_DIFFRGN,
    NAT_MEM_H_SECTRGN,
    NAT_MEM_H_COPYRGN,
    NAT_MEM_H_OFFSETRGN,
    NAT_MEM_H_INSETRGN,
    NAT_MEM_H_EQUALRGN,

    /* --- Resource Manager --- */
    NAT_MEM_H_RES_CUR,
    NAT_MEM_H_RES_USE,
    NAT_MEM_H_RES_GET1,
    NAT_MEM_H_RES_GET,
    NAT_MEM_H_RES_GET_UPP,
    NAT_MEM_H_RES_GETSTR,
    NAT_MEM_H_RES_ERROR,
    NAT_MEM_H_RES_RELEASE,
    NAT_MEM_H_RES_UPDATE,
    NAT_MEM_H_RES_ADD,
    NAT_MEM_H_RES_CHANGED,
    NAT_MEM_H_RES_DETACH,

    /* --- Menu Manager --- */
    NAT_MEM_H_MENU_APPENDRES,
    NAT_MEM_H_MENU_NEW,
    NAT_MEM_H_MENU_INSERT,
    NAT_MEM_H_MENU_GET,
    NAT_MEM_H_MENU_GETITEMTEXT,
    NAT_MEM_H_MENU_SETITEMTEXT,
    NAT_MEM_H_MENU_SELECT,
    NAT_MEM_H_MENU_KEY,
    NAT_MEM_H_MENU_DRAWBAR,

    /* --- Process / Event / AppleEvents --- */
    NAT_MEM_H_GETNEWDLG,
    NAT_MEM_H_WNEXT,
    NAT_MEM_H_GETCURPROC,
    NAT_MEM_H_GETFRONTPROC,
    NAT_MEM_H_SAMEPROC,
    NAT_MEM_H_NEWROUTINEDESC,
    NAT_MEM_H_CALLUNIVPROC,
    NAT_MEM_H_AEINSTALL,
    NAT_MEM_H_FINDWINDOW,
    NAT_MEM_H_SYSCLICK,
    NAT_MEM_H_DRAGWINDOW,
    NAT_MEM_H_TRACKGOAWAY,
    NAT_MEM_H_AEPROCESS,

    /* --- TextEdit / utility --- */
    NAT_MEM_H_REPLACETEXT,
    NAT_MEM_H_NEWSTRING,

    /* --- File / FS --- */
    NAT_MEM_H_FSMKEFSSPEC,
    NAT_MEM_H_FSPGETFINFO,
    NAT_MEM_H_PBGETFCBINFO,

    /* --- QuickDraw point transforms --- */
    NAT_MEM_H_GLOBALTOLOCAL,
    NAT_MEM_H_LOCALTOGLOBAL,
    NAT_MEM_H_PTINRECT,

    /* --- C13 H-C471: Finder MM host-backed pool --- */
    NAT_MEM_H_MM_NEWHEAP,
    NAT_MEM_H_MM_GETFREESPACE,
    NAT_MEM_H_MM_ALLOCATEIN,
    NAT_MEM_H_MM_ALLOCATECLEARIN,
    NAT_MEM_H_MM_FREE,

    /* --- Blue Abstraction Layer family (no provider in any image) --- */
    NAT_MEM_H_BAL
};

typedef struct { const char *name; UINT32 handler; } NatMemEntry;

static const NatMemEntry NatMemTable[] = {
    { "MoreMasters",         NAT_MEM_H_MORE },
    { "NewHandle",           NAT_MEM_H_NEWHANDLE },
    { "NewHandleClear",      NAT_MEM_H_NEWHANDLECLEAR },
    { "NewPtr",              NAT_MEM_H_NEWPTR },
    { "NewPtrClear",         NAT_MEM_H_NEWPTRCLEAR },
    { "NewPtrSys",           NAT_MEM_H_NEWPTR },
    { "NewPtrSysClear",      NAT_MEM_H_NEWPTRCLEAR },
    { "DisposeHandle",       NAT_MEM_H_DISPOSEHANDLE },
    { "DisposePtr",          NAT_MEM_H_DISPOSEPTR },
    { "HLock",               NAT_MEM_H_HLOCK },
    { "HUnlock",             NAT_MEM_H_HUNLOCK },
    { "HNoPurge",            NAT_MEM_H_HNOPURGE },
    { "HPurge",              NAT_MEM_H_HPURGE },
    { "GetHandleSize",       NAT_MEM_H_GETHSIZE },
    { "GetPtrSize",          NAT_MEM_H_GETPSIZE },
    { "GetZone",             NAT_MEM_H_GETZONE },
    { "SystemZone",          NAT_MEM_H_SYSZONE },
    { "SetZone",             NAT_MEM_H_SETZONE },
    { "MaxApplZone",         NAT_MEM_H_MAXAPPLZONE },
    { "BlockMove",           NAT_MEM_H_BLOCKMOVE },
    { "BlockMoveData",       NAT_MEM_H_BLOCKMOVE },
    { "MemError",            NAT_MEM_H_MEMERROR },
    { "CompactMem",          NAT_MEM_H_COMPACTMEM },
    { "PurgeMem",            NAT_MEM_H_PURGEMEM },
    { "GetToolTrapAddress",  NAT_MEM_H_TOOLTRAPGET },
    { "SetToolTrapAddress",  NAT_MEM_H_TOOLTRAPSET },

    /* Memory Manager extras */
    { "RecoverHandle",       NAT_MEM_H_RECOVERHANDLE },
    { "SetHandleSize",       NAT_MEM_H_SETHANDLESIZE },
    { "HGetState",           NAT_MEM_H_HGETSTATE },
    { "HSetState",           NAT_MEM_H_HSETSTATE },
    { "PtrToHand",           NAT_MEM_H_PTRTOHAND },
    { "HandToHand",          NAT_MEM_H_HANDTOHAND },
    { "Munger",              NAT_MEM_H_MUNGER },
    { "BlockZero",           NAT_MEM_H_BLOCKZERO },

    /* low-memory / globals */
    { "LMGetCurApName",      NAT_MEM_H_LMGETCURAPNAME },
    { "LMGetWMgrPort",       NAT_MEM_H_LMGETWMGRPORT },
    { "GetEmulatorRegister", NAT_MEM_H_EMUREG_GET },
    { "SetEmulatorRegister", NAT_MEM_H_EMUREG_SET },
    { "GetOverrideMap",      NAT_MEM_H_GETOVERRIDEMAP },

    /* QuickDraw rects */
    { "SetRect",             NAT_MEM_H_SETRECT },
    { "InsetRect",           NAT_MEM_H_INSETRECT },
    { "OffsetRect",          NAT_MEM_H_OFFSETRECT },
    { "UnionRect",           NAT_MEM_H_UNIONRECT },
    { "SectRect",            NAT_MEM_H_SECTRECT },
    { "EqualRect",           NAT_MEM_H_EQUALRECT },
    { "EmptyRect",           NAT_MEM_H_EMPTYRECT },
    { "SetOrigin",           NAT_MEM_H_SETORIGIN },
    { "GetPort",             NAT_MEM_H_GETPORT },
    { "SetPort",             NAT_MEM_H_SETPORT },
    { "FrameRect",           NAT_MEM_H_FRAMERECT },
    { "FillRgn",             NAT_MEM_H_FILLRGN },
    { "GetPattern",          NAT_MEM_H_GETPATTERN },

    /* QuickDraw regions */
    { "NewRgn",              NAT_MEM_H_NEWRGN },
    { "DisposeRgn",          NAT_MEM_H_DISPOSERGN },
    { "SetRectRgn",          NAT_MEM_H_SETRECTRGN },
    { "RectRgn",             NAT_MEM_H_RECTRGN },
    { "DisposeRgn",          NAT_MEM_H_DISPOSERGN },
    { "SetEmptyRgn",         NAT_MEM_H_SETEMPTYRGN },
    { "EmptyRgn",            NAT_MEM_H_EMPTYRGN },
    { "PtInRgn",             NAT_MEM_H_PTINRGN },
    { "RectInRgn",           NAT_MEM_H_RECTINRGN },
    { "CopyRgn",             NAT_MEM_H_COPYRGN },
    { "UnionRgn",            NAT_MEM_H_UNIONRGN },
    { "SectRgn",             NAT_MEM_H_SECTRGN },
    { "DiffRgn",             NAT_MEM_H_DIFFRGN },
    { "InsetRgn",            NAT_MEM_H_INSETRGN },
    { "OffsetRgn",           NAT_MEM_H_OFFSETRGN },

    /* Resource Manager */
    { "CurResFile",          NAT_MEM_H_RES_CUR },
    { "UseResFile",          NAT_MEM_H_RES_USE },
    { "Get1Resource",        NAT_MEM_H_RES_GET1 },
    { "GetResource",         NAT_MEM_H_RES_GET },
    { "GetIndString",        NAT_MEM_H_RES_GETSTR },
    { "ResError",            NAT_MEM_H_RES_ERROR },
    { "ReleaseResource",     NAT_MEM_H_RES_RELEASE },
    { "UpdateResFile",       NAT_MEM_H_RES_UPDATE },
    { "AddResource",         NAT_MEM_H_RES_ADD },
    { "ChangedResource",     NAT_MEM_H_RES_CHANGED },
    { "DetachResource",      NAT_MEM_H_RES_DETACH },
    { "HomeResFile",         NAT_MEM_H_RES_CUR },

    /* Menu Manager */
    { "AppendResMenu",       NAT_MEM_H_MENU_APPENDRES },
    { "NewMenu",             NAT_MEM_H_MENU_NEW },
    { "InsertMenu",          NAT_MEM_H_MENU_INSERT },
    { "GetMenu",             NAT_MEM_H_MENU_GET },
    { "GetMenuItemText",     NAT_MEM_H_MENU_GETITEMTEXT },
    { "SetMenuItemText",     NAT_MEM_H_MENU_SETITEMTEXT },
    { "MenuSelect",          NAT_MEM_H_MENU_SELECT },
    { "MenuKey",             NAT_MEM_H_MENU_KEY },

    /* Process / Event / AppleEvents */
    { "WaitNextEvent",       NAT_MEM_H_WNEXT },
    { "FindWindow",          NAT_MEM_H_FINDWINDOW },
    { "SystemClick",         NAT_MEM_H_SYSCLICK },
    { "DragWindow",          NAT_MEM_H_DRAGWINDOW },
    { "TrackGoAway",         NAT_MEM_H_TRACKGOAWAY },
    { "AEProcessAppleEvent", NAT_MEM_H_AEPROCESS },
    { "GetCurrentProcess",   NAT_MEM_H_GETCURPROC },
    { "GetFrontProcess",     NAT_MEM_H_GETFRONTPROC },
    { "SameProcess",         NAT_MEM_H_SAMEPROC },
    { "GetNextProcess",      NAT_MEM_H_GETNEXTPROC },
    { "NewRoutineDescriptor",NAT_MEM_H_NEWROUTINEDESC },
    { "NewTrivialRoutineDescriptor",NAT_MEM_H_NEWROUTINEDESC },
    { "NewRoutineDescriptorUPP",NAT_MEM_H_NEWROUTINEDESC },
    { "CallUniversalProc",   NAT_MEM_H_CALLUNIVPROC },
    { "CallUniversalProcPtr",NAT_MEM_H_CALLUNIVPROC },
    { "CallUniversalProcToMP",NAT_MEM_H_CALLUNIVPROC },
    { "CallOSTrapUniversalProc", NAT_MEM_H_CALLUNIVPROC },
    { "MPCallUniversalProc", NAT_MEM_H_CALLUNIVPROC },
    { "MPCallOSTrapUniversalProc", NAT_MEM_H_CALLUNIVPROC },
    { "MPCallUniversalProcSWI", NAT_MEM_H_CALLUNIVPROC },
    { "NewRoutineDescriptorForPascal", NAT_MEM_H_NEWROUTINEDESC },
    { "DisposeRoutineDescriptor", NAT_MEM_H_NOERR },
    { "SysEnvirons",        NAT_MEM_H_SYSENVIRONS },
    /* C14 H-C486: Finder ThreadsLib imports (host-preferred in Finder bind only). */
    { "NewThread",                  NAT_MEM_H_NEWTHREAD },
    { "GetCurrentThread",           NAT_MEM_H_GETCURRENTTHREAD },
    { "ThreadCurrentStackSpace",    NAT_MEM_H_THREADSTACKSPACE },
    { "SetThreadSwitcher",          NAT_MEM_H_THREADNOERR },
    { "SetThreadTerminator",        NAT_MEM_H_THREADNOERR },
    { "DisposeThread",              NAT_MEM_H_THREADNOERR },
    { "YieldToThread",              NAT_MEM_H_THREADNOERR },
    { "ThreadBeginCritical",        NAT_MEM_H_THREADNOERR },
    { "ThreadEndCritical",          NAT_MEM_H_THREADNOERR },
    { "GetThreadCurrentTaskRef",    NAT_MEM_H_THREADNOERR },
    { "GetThreadStateGivenTaskRef", NAT_MEM_H_THREADNOERR },
    { "SetThreadState",             NAT_MEM_H_THREADNOERR },
    { "SetThreadStateEndCritical",  NAT_MEM_H_THREADNOERR },
    { "SetThreadReadyGivenTaskRef", NAT_MEM_H_THREADNOERR },
    /* C14 H-C488: Finder-only PBGetCatInfoSync empty-directory stub. */
    { "PBGetCatInfoSync",           NAT_MEM_H_PBGETCATINFO },
    /* C15 H-C493: Finder-only PurgeSpace reporting ample free/contig space. */
    { "PurgeSpace",                 NAT_MEM_H_PURGESPACE },
    /* C15 H-C494: Finder-only SysZoneFloatSizes reporting ample free space. */
    { "SysZoneFloatSizes",          NAT_MEM_H_SYSZONEFLOATSIZES },
    /* C13 H-C471: Finder init MM* imports (System fragment). Host-backed pool
       is safe; host-prefer only in Finder import bind path below. */
    { "MMNewHeap",          NAT_MEM_H_MM_NEWHEAP },
    { "MMGetFreeSpace",     NAT_MEM_H_MM_GETFREESPACE },
    { "MMAllocateIn",       NAT_MEM_H_MM_ALLOCATEIN },
    { "MMAllocateClearIn",  NAT_MEM_H_MM_ALLOCATECLEARIN },
    { "MMFree",             NAT_MEM_H_MM_FREE },
    { "AEInstallEventHandler", NAT_MEM_H_AEINSTALL },

    /* TextEdit / utility */
    { "ReplaceText",         NAT_MEM_H_REPLACETEXT },
    { "NewString",           NAT_MEM_H_NEWSTRING },

    /* File / FS */
    { "FSMakeFSSpec",        NAT_MEM_H_FSMKEFSSPEC },
    { "FSpGetFInfo",         NAT_MEM_H_FSPGETFINFO },
    { "PBGetFCBInfoSync",    NAT_MEM_H_PBGETFCBINFO },
    { "DIBadMount",          NAT_MEM_H_NOERR },

    /* QuickDraw point transforms */
    { "GlobalToLocal",       NAT_MEM_H_GLOBALTOLOCAL },
    { "LocalToGlobal",       NAT_MEM_H_LOCALTOGLOBAL },
    { "PtInRect",            NAT_MEM_H_PTINRECT },

    /* void / noErr init traps */
    { "InitGraf",            NAT_MEM_H_NOERR },
    { "InitFonts",           NAT_MEM_H_NOERR },
    { "InitWindows",         NAT_MEM_H_NOERR },
    { "InitMenus",           NAT_MEM_H_NOERR },
    { "InitDialogs",         NAT_MEM_H_NOERR },
    { "InitCursor",          NAT_MEM_H_NOERR },
    { "TEInit",              NAT_MEM_H_NOERR },
    { "FlushEvents",         NAT_MEM_H_NOERR },
    { "DrawMenuBar",         NAT_MEM_H_MENU_DRAWBAR },
    { "SysBeep",             NAT_MEM_H_NOERR },
    { "ExitToShell",         NAT_MEM_H_EXITTOSHELL },
    { "HiliteMenu",          NAT_MEM_H_NOERR },
    { "HMGetBalloons",       NAT_MEM_H_NOERR },
    { "SystemEdit",          NAT_MEM_H_NOERR },
    { "PenNormal",           NAT_MEM_H_NOERR },
    { "PenSize",             NAT_MEM_H_NOERR },
    { "SetCursor",           NAT_MEM_H_NOERR },
    { "HideCursor",          NAT_MEM_H_NOERR },
    { "ShowCursor",          NAT_MEM_H_NOERR },
    { "ObscureCursor",       NAT_MEM_H_NOERR },

    /* Window / Dialog / Control / Scrap / Icon stubs: return NULL or 0.
       (Unbound these already returned 0; binding just silences the trace.) */
    { "GetNewDialog",        NAT_MEM_H_NOERR },
    { "NewWindow",           NAT_MEM_H_NOERR },
    { "NewCWindow",          NAT_MEM_H_NEWCWINDOW },
    { "GetNewWindow",        NAT_MEM_H_NOERR },
    { "NewWindowPtr",        NAT_MEM_H_NOERR },
    { "ShowWindow",          NAT_MEM_H_NOERR },
    { "HideWindow",          NAT_MEM_H_NOERR },
    { "FrontWindow",         NAT_MEM_H_NOERR },
    { "MoveWindow",          NAT_MEM_H_NOERR },
    { "SizeWindow",          NAT_MEM_H_NOERR },
    { "SetWTitle",           NAT_MEM_H_NOERR },
    { "BeginUpdate",         NAT_MEM_H_NOERR },
    { "EndUpdate",           NAT_MEM_H_NOERR },
    { "InvalRect",           NAT_MEM_H_NOERR },
    { "ValidRect",           NAT_MEM_H_NOERR },
    { "InvalRgn",            NAT_MEM_H_NOERR },
    { "ValidRgn",            NAT_MEM_H_NOERR },
    { "ModalDialog",         NAT_MEM_H_NOERR },
    { "DialogSelect",        NAT_MEM_H_NOERR },
    { "IsDialogEvent",       NAT_MEM_H_NOERR },
    { "GetDialogItem",       NAT_MEM_H_NOERR },
    { "SetDialogItem",       NAT_MEM_H_NOERR },
    { "SetDialogItemText",   NAT_MEM_H_NOERR },
    { "GetDialogItemText",   NAT_MEM_H_NOERR },
    { "SetDialogDefaultItem", NAT_MEM_H_NOERR },
    { "SetDialogCancelItem", NAT_MEM_H_NOERR },
    { "UpdateDialog",        NAT_MEM_H_NOERR },
    { "CloseDialog",         NAT_MEM_H_NOERR },
    { "DisposeDialog",       NAT_MEM_H_NOERR },
    { "DrawDialog",          NAT_MEM_H_NOERR },
    { "NewControl",          NAT_MEM_H_NOERR },
    { "GetNewControl",       NAT_MEM_H_NOERR },
    { "ZeroScrap",           NAT_MEM_H_NOERR },
    { "GetScrap",            NAT_MEM_H_NOERR },
    { "InfoScrap",           NAT_MEM_H_NOERR },
    { "TEToScrap",           NAT_MEM_H_NOERR },
    { "TEFromScrap",         NAT_MEM_H_NOERR },
    { "HMScanTemplateItems", NAT_MEM_H_NOERR },
    { "StandardAlert",       NAT_MEM_H_NOERR },
    { "PlotIconRef",         NAT_MEM_H_NOERR },
    { "OpenDeskAcc",         NAT_MEM_H_NOERR },
    { NULL, NAT_MEM_H_NONE }
};

static BOOLEAN
NatMemNameEq (
    IN const char *A,
    IN const char *B
    )
{
    if (A == NULL || B == NULL) { return FALSE; }
    while (*A != '\0' && *B != '\0') {
        if (*A != *B) { return FALSE; }
        A++; B++;
    }
    return (*A == '\0' && *B == '\0');
}

static UINT32
NatMemFindHandler (
    IN const char *Name
    )
{
    UINT32 I;
    if (Name == NULL) { return NAT_MEM_H_NONE; }
    for (I = 0; NatMemTable[I].name != NULL; I++) {
        if (NatMemNameEq (NatMemTable[I].name, Name)) {
            return NatMemTable[I].handler;
        }
    }
    /* Blue Abstraction Layer family (BAL_CGS*, BAL_IOK*, BALGet*, BALInit*,
       BALLock*, BALMisc*, BALSet*, BALUnlock*) plus the three stray cursor /
       path imports: no image in the ROM, System fork or CHRP info section
       provides them, so bind them to the generic stub instead of the
       0xBA20 catch-all.  Require BAL + '_' or an uppercase letter so a
       lowercase continuation (e.g. "Balance") never matches. */
    if ((Name[0] == 'B' && Name[1] == 'A' && Name[2] == 'L' &&
         (Name[3] == '_' || (Name[3] >= 'A' && Name[3] <= 'Z'))) ||
        NatMemNameEq (Name, "ProtectCursor") ||
        NatMemNameEq (Name, "UnprotectCursor") ||
        NatMemNameEq (Name, "InstCreatePathClass")) {
        return NAT_MEM_H_BAL;
    }
    return NAT_MEM_H_NONE;
}

/* The Mixed Mode family (routine-descriptor construction and dispatch) must run
   on the host.  The ROM's own MixedMode fragment depends on a global boot-time
   initialisation of its TOC routine vectors (e.g. sec1+0x738, see MMDATA) that
   is never performed when fragments are instantiated standalone, so any call
   into it dies on an uninitialised routine vector (GUEST STOP at 0xDEADBEEF).
   These imports therefore prefer their host handlers over the ROM exports; every
   other import keeps using the guest's real Toolbox (Route B). */
static BOOLEAN
NatMemHostPreferred (
    IN const char *Name
    )
{
    return NatMemNameEq (Name, "CallUniversalProc")
        || NatMemNameEq (Name, "CallUniversalProcPtr")
        || NatMemNameEq (Name, "CallUniversalProcToMP")
        || NatMemNameEq (Name, "CallOSTrapUniversalProc")
        || NatMemNameEq (Name, "MPCallUniversalProc")
        || NatMemNameEq (Name, "MPCallOSTrapUniversalProc")
        || NatMemNameEq (Name, "MPCallUniversalProcSWI")
        || NatMemNameEq (Name, "NewRoutineDescriptor")
        || NatMemNameEq (Name, "NewTrivialRoutineDescriptor")
        || NatMemNameEq (Name, "NewRoutineDescriptorUPP")
        || NatMemNameEq (Name, "NewRoutineDescriptorForPascal")
        || NatMemNameEq (Name, "DisposeRoutineDescriptor")
        /* C10 H-C457/H-C458: 0x55D838 draws via these QD imports; guest exports
           exist but are not reliably reachable in this bring-up path. Keep
           resource/memory-manager imports on guest path (broad host-prefer
           regressed boot before WNE in H-C457). */
        || NatMemNameEq (Name, "GetPort")
        || NatMemNameEq (Name, "SetPort")
        || NatMemNameEq (Name, "FrameRect")
        || NatMemNameEq (Name, "FillRgn")
        || NatMemNameEq (Name, "GetPattern")
        || NatMemNameEq (Name, "NewRgn")
        || NatMemNameEq (Name, "DisposeRgn")
        || NatMemNameEq (Name, "RectRgn")
        || NatMemNameEq (Name, "SetRectRgn")
        || NatMemNameEq (Name, "UnionRgn")
        || NatMemNameEq (Name, "DiffRgn")
        /* C11: dialog/splash event dispatch needs hit-test + click handling. */
        || NatMemNameEq (Name, "FindWindow")
        || NatMemNameEq (Name, "SystemClick")
        || NatMemNameEq (Name, "DragWindow")
        || NatMemNameEq (Name, "TrackGoAway")
        || NatMemNameEq (Name, "AEProcessAppleEvent")
        /* C12: observe post-dialog ExitToShell handoff boundary. */
        || NatMemNameEq (Name, "ExitToShell");
}

/* Register a unique descriptor+stub for a host-bound import; returns the
   descriptor address written into the import slot (glue reads {entry,toc}). */
static UINT32
NatMemBindImport (
    IN UINT32 Handler,
    IN const char *Name
    )
{
    UINT32 Desc, Code, I;
    for (I = 0; I < NatMemStubCount; I++) {
        if (NatMemStubHandler[I] == Handler) {
            if (Handler != NAT_MEM_H_NONE && Handler != NAT_MEM_H_BAL) {
                return NAT_MEM_STUB_BASE + I * 8u;   /* reuse existing stub */
            }
            if (NatMemNameEq (NatMemStubName[I], Name)) {
                return NAT_MEM_STUB_BASE + I * 8u;
            }
        }
    }
    if (NatMemStubCount >= NAT_MEM_MAXSTUB) { return 0x0000BA20u; }
    Desc = NAT_MEM_STUB_BASE + NatMemStubCount * 8u;
    Code = NAT_MEM_STUB_CODE + NatMemStubCount * 4u;
    CpuWrite32 (Desc + 0, Code);
    CpuWrite32 (Desc + 4, 0x00000000u);
    CpuWrite32 (Code, 0x4E800020u);          /* blr */
    {
        CHAR8 *Dst = NatMemStubNameBuf[NatMemStubCount];
        UINTN  N;
        if (Name == NULL) {
            Dst[0] = '\0';
        } else {
            for (N = 0; N + 1u < sizeof(NatMemStubNameBuf[0]) && Name[N] != '\0'; N++) {
                Dst[N] = Name[N];
            }
            Dst[N] = '\0';
        }
        NatMemStubName[NatMemStubCount] = Dst;
    }
    NatMemStubHandler[NatMemStubCount] = Handler;
    NatMemStubSeen[NatMemStubCount] = 0;
    NatMemStubCount++;
    return Desc;
}

static UINT32
NatMemAddFree (
    IN UINT32 Count
    )
{
    UINT32 I, Added = 0;
    for (I = 0; I < Count; I++) {
        UINT32 Slot, Head;
        if (NatMemMpBump + 8u > NAT_MEM_BLOCK_END) { break; }
        Slot = NatMemMpBump;
        NatMemMpBump += 8u;
        Head = CpuRead32 (NatMemZone + Z_HFREE);
        CpuWrite32 (Slot, Head | 1u);            /* free list link */
        CpuWrite32 (NatMemZone + Z_HFREE, Slot);
        NatMemFreeMps++;
        CpuWrite32 (NatMemZone + Z_CBFREE,
                    CpuRead32 (NatMemZone + Z_CBFREE) + 32u);
        Added++;
    }
    return Added;
}

static UINT32
NatMemPopFree (
    VOID
    )
{
    UINT32 Head = CpuRead32 (NatMemZone + Z_HFREE);
    UINT32 Next;
    if (Head == 0) {
        NatMemAddFree (32);
        Head = CpuRead32 (NatMemZone + Z_HFREE);
        if (Head == 0) { return 0; }
    }
    Next = CpuRead32 (Head) & ~1u;
    CpuWrite32 (NatMemZone + Z_HFREE, Next);
    NatMemFreeMps--;
    return Head;
}

static UINT32
NatMemNewBlock (
    IN UINT32 Size,
    IN BOOLEAN Clear
    )
{
    UINT32 Data = NatMemHeapBump + 4u;
    UINT32 Need = (Size + 3u) & ~3u;
    if (Data + Need + 4u > NAT_MEM_HEAP_END) { return 0; }
    NatMemHeapBump = Data + Need + 4u;
    CpuWrite32 (Data - 4u, Size);                /* size header */
    if (Clear) {
        UINT32 I;
        for (I = 0; I < Need; I += 4) { CpuWrite32 (Data + I, 0u); }
    }
    return Data;
}

static UINT32
NatMemNewHandle (
    IN UINT32 Size,
    IN BOOLEAN Clear
    )
{
    UINT32 Mp = NatMemPopFree ();
    UINT32 Data;
    if (Mp == 0) { return 0; }
    Data = NatMemNewBlock (Size, Clear);
    if (Data == 0) { return 0; }
    CpuWrite32 (Mp, Data);
    return Mp;
}

static UINT8 NatMemRead8 (IN UINT32 A);
static VOID  NatMemWrite8 (IN UINT32 A, IN UINT8 V);

/* H-C521: serve core classic Mac OS Memory Manager OS traps (0xA000..0xA7FF)
   directly from the NatMem heap when g_C15TrapSeeded != 0 so real ROM 68K
   Toolbox routines (NewMenu, NewRgn, InitMenus, etc.) allocate valid handles
   matching PPC InterfaceLib!GetHandleSize/HLock/DisposeHandle. */
BOOLEAN
NatMemHostOsTrap (
    IN     UINT16 Opcode,
    IN OUT UINT32 *D0,
    IN OUT UINT32 *A0,
    OUT    UINT16 *MemErrOut
    )
{
    UINT8  TrapId;
    UINT32 Err = 0u;
    UINT32 ResD0 = 0u;
    UINT32 OutA0 = *A0;
    BOOLEAN Clear;
    BOOLEAN SetD0ToSize = FALSE;

    if ((Opcode & 0xF800u) != 0xA000u) {
        return FALSE;
    }
    TrapId = (UINT8)(Opcode & 0x00FFu);
    Clear  = (BOOLEAN)((Opcode & 0x0200u) != 0u);

    switch (TrapId) {
    case 0x22u: { /* _NewHandle / _NewHandleClear / Sys / SysClear */
        UINT32 Sz = *D0;
        UINT32 H  = (Sz <= 0x00200000u) ? NatMemNewHandle (Sz, Clear) : 0u;
        OutA0 = H;
        Err = (H != 0u) ? 0u : 0xFF94u; /* memFullErr = -108 */
        ResD0 = (H != 0u) ? 0u : 0xFFFFFF94u;
        break;
    }
    case 0x1Eu: { /* _NewPtr / _NewPtrClear / Sys / SysClear */
        UINT32 Sz = *D0;
        UINT32 P  = (Sz <= 0x00200000u) ? NatMemNewBlock (Sz, Clear) : 0u;
        OutA0 = P;
        Err = (P != 0u) ? 0u : 0xFF94u;
        ResD0 = (P != 0u) ? 0u : 0xFFFFFF94u;
        break;
    }
    case 0x23u: /* _DisposeHandle */
    case 0x1Fu: /* _DisposePtr */
    case 0x29u: /* _HLock */
    case 0x2Au: /* _HUnlock */
    case 0x49u: /* _HPurge */
    case 0x4Au: /* _HNoPurge */
    case 0x64u: /* _MoveHHi */
    case 0x69u: /* _HGetState */
    case 0x6Au: /* _HSetState */
        Err = 0u;
        ResD0 = 0u;
        break;
    case 0x24u: { /* _SetHandleSize */
        UINT32 H = *A0;
        UINT32 NewSz = *D0;
        if (H != 0u && H >= NAT_MEM_BLOCK_ADDR && H < NAT_MEM_BLOCK_END &&
            NewSz <= 0x00200000u) {
            UINT32 Data = CpuRead32 (H);
            UINT32 OldSz = (Data >= NAT_MEM_HEAP_ADDR + 4u && Data < NAT_MEM_HEAP_END)
                           ? CpuRead32 (Data - 4u) : 0u;
            if (NewSz > OldSz || Data < NAT_MEM_HEAP_ADDR + 4u || Data >= NAT_MEM_HEAP_END) {
                UINT32 NewData = NatMemNewBlock (NewSz, TRUE);
                if (NewData != 0u) {
                    UINT32 K;
                    for (K = 0u; K < OldSz && K < NewSz; K++) {
                        NatMemWrite8 (NewData + K, NatMemRead8 (Data + K));
                    }
                    CpuWrite32 (H, NewData);
                } else {
                    Err = 0xFF94u;
                    ResD0 = 0xFFFFFF94u;
                }
            } else {
                CpuWrite32 (Data - 4u, NewSz);
            }
        }
        break;
    }
    case 0x25u: { /* _GetHandleSize */
        UINT32 H = *A0;
        UINT32 Data = 0u;
        UINT32 Sz = 0u;
        if (H != 0u && H >= NAT_MEM_BLOCK_ADDR && H < NAT_MEM_BLOCK_END) {
            Data = CpuRead32 (H);
            if (Data >= NAT_MEM_HEAP_ADDR + 4u && Data < NAT_MEM_HEAP_END) {
                Sz = CpuRead32 (Data - 4u);
            }
        }
        ResD0 = Sz;
        Err = 0u;
        SetD0ToSize = TRUE;
        break;
    }
    case 0x21u: { /* _GetPtrSize */
        UINT32 P = *A0;
        UINT32 Sz = 0u;
        if (P >= NAT_MEM_HEAP_ADDR + 4u && P < NAT_MEM_HEAP_END) {
            Sz = CpuRead32 (P - 4u);
        }
        ResD0 = Sz;
        Err = 0u;
        SetD0ToSize = TRUE;
        break;
    }
    default:
        return FALSE;
    }

    if (g_C15M68MemLog < 16u) {
        g_C15M68MemLog++;
        Print (L"C15M68MEM[%u] op=0x%04x in_d0=0x%08x in_a0=0x%08x -> d0=0x%08x a0=0x%08x\n",
               g_C15M68MemLog - 1u, (UINT32)Opcode, *D0, *A0, ResD0, OutA0);
    }
    (VOID)SetD0ToSize;
    *D0 = ResD0;
    *A0 = OutA0;
    *MemErrOut = (UINT16)Err;
    return TRUE;
}

static VOID
NatMemInit (
    VOID
    )
{
    if (NatMemInited) { return; }
    NatMemInited = TRUE;
    NatMemHeapBump = NAT_MEM_HEAP_ADDR;
    NatMemMpBump   = NAT_MEM_BLOCK_ADDR;
    NatMemFreeMps  = 0;
    {
        UINT32 I;
        for (I = 0; I < 40; I++) { CpuWrite32 (NatMemZone + I, 0u); }
    }
    CpuWrite32 (NatMemZone + Z_BKLIM,   NAT_MEM_HEAP_END);
    CpuWrite32 (NatMemZone + Z_HFREE,   0x00000000u);
    CpuWrite32 (NatMemZone + Z_CBFREE,  0x00000000u);
    CpuWrite32 (NatMemZone + Z_MOREMST, 0x00000020u);
    CpuWrite32 (LM_SYSZONE,  NatMemZone);
    CpuWrite32 (LM_APPLZONE, NatMemZone);
    CpuWrite32 (LM_THEZONE,  NatMemZone);
    NatMemAddFree (48);                          /* enough for the >=32 walk */
    Print (L"  MEMMGR: zone @0x%08x wired to SysZone/ApplZone/TheZone; "
           L"free master pointers=%u heap 0x%x..0x%x\n",
           NatMemZone, NatMemFreeMps, NAT_MEM_HEAP_ADDR, NAT_MEM_HEAP_END);
}

/* ---- low-level guest byte/word helpers for Toolbox primitives ---- */
static UINT8
NatMemRead8 (
    IN UINT32 A
    )
{
    UINT32 W = CpuRead32 (A & ~3u);
    return (UINT8)(W >> ((3u - (A & 3u)) * 8u));
}
static VOID
NatMemWrite8 (
    IN UINT32 A,
    IN UINT8  V
    )
{
    UINT32 W = CpuRead32 (A & ~3u);
    UINT32 Sh = (3u - (A & 3u)) * 8u;
    W = (W & ~(0xFFu << Sh)) | ((UINT32)V << Sh);
    CpuWrite32 (A & ~3u, W);
}
static UINT16
NatMemRead16 (
    IN UINT32 A
    )
{
    UINT32 W = CpuRead32 (A & ~3u);
    return (UINT16)(W >> ((2u - (A & 2u)) * 8u));
}
static VOID
NatMemWrite16 (
    IN UINT32 A,
    IN UINT16 V
    )
{
    NatMemWrite8 (A, (UINT8)(V >> 8));
    NatMemWrite8 (A + 1u, (UINT8)V);
}
static VOID
NatMemWrite32 (
    IN UINT32 A,
    IN UINT32 V
    )
{
    NatMemWrite16 (A, (UINT16)(V >> 16));
    NatMemWrite16 (A + 2u, (UINT16)V);
}
static UINT32
NatMemRead32 (
    IN UINT32 A
    )
{
    return ((UINT32)NatMemRead8 (A) << 24) |
           ((UINT32)NatMemRead8 (A + 1u) << 16) |
           ((UINT32)NatMemRead8 (A + 2u) << 8) |
           (UINT32)NatMemRead8 (A + 3u);
}
static BOOLEAN
C14SafeRead32 (
    IN  UINT32 Ea,
    OUT UINT32 *Out
    )
{
    UINT32 Pa = Ea;
    UINTN I;
    if (Ea == 0u || Out == NULL || Ea > 0xFFFFFFFCu) {
        return FALSE;
    }
    if ((g_PpcContext.Msr & PPC_MSR_DR) != 0u &&
        !PpcTranslateEffective (Ea, FALSE, &Pa)) {
        Pa = Ea;
    }
    if (Pa > 0xFFFFFFFCu) {
        return FALSE;
    }
    for (I = 0; I < PPC_MAX_GUEST_REGIONS; I++) {
        if (g_GuestRegions[I].Active &&
            Pa >= g_GuestRegions[I].GuestBase &&
            (UINT64)(Pa - g_GuestRegions[I].GuestBase) + 4u <= g_GuestRegions[I].Size) {
            *Out = NatMemRead32 (Ea);
            return TRUE;
        }
    }
    return FALSE;
}

/* A classic QuickDraw Rect is { top, left, bottom, right } (16-bit each). */
static VOID
NatRectGet (
    IN  UINT32 P,
    OUT INT16 *T,
    OUT INT16 *L,
    OUT INT16 *B,
    OUT INT16 *R
    )
{
    *T = (INT16)NatMemRead16 (P + 0);
    *L = (INT16)NatMemRead16 (P + 2);
    *B = (INT16)NatMemRead16 (P + 4);
    *R = (INT16)NatMemRead16 (P + 6);
}
static VOID
NatRectPut (
    IN UINT32 P,
    IN INT16 T,
    IN INT16 L,
    IN INT16 B,
    IN INT16 R
    )
{
    NatMemWrite16 (P + 0, (UINT16)T);
    NatMemWrite16 (P + 2, (UINT16)L);
    NatMemWrite16 (P + 4, (UINT16)B);
    NatMemWrite16 (P + 6, (UINT16)R);
}
static BOOLEAN
NatRectEmpty (
    IN INT16 T,
    IN INT16 L,
    IN INT16 B,
    IN INT16 R
    )
{
    return (T >= B || L >= R);
}

static VOID
C4ExecuteFramebufferStore (
    VOID
    )
{
    UINT32 SavedPc = g_PpcContext.Pc;
    UINT32 SavedMsr = g_PpcContext.Msr;
    UINT32 SavedR3 = (UINT32)g_PpcContext.Gpr[3];
    UINT32 SavedR4 = (UINT32)g_PpcContext.Gpr[4];
    UINT32 Words[4];
    UINT32 I;
    UINT32 Stub = 0x0000FC00u;

    Words[0] = 0x3C601800u;
    Words[1] = 0x60630000u;
    Words[2] = 0x38841234u;
    Words[3] = 0x90230000u;
    for (I = 0; I < 4u; I++) {
        CpuWrite32(Stub + I * 4u, Words[I]);
    }

    g_PpcContext.Msr &= ~PPC_MSR_DR;
    for (I = 0; I < 4u; I++) {
        UINT32 Address = Stub + I * 4u;
        UINT32 Next = Address + 4u;
        g_PpcContext.Pc = Address;
        (void)PpcExecuteInstruction(CpuRead32(Address), Address, &Next);
    }
    g_PpcContext.Msr = SavedMsr;
    g_PpcContext.Gpr[3] = SavedR3;
    g_PpcContext.Gpr[4] = SavedR4;
    g_PpcContext.Pc = SavedPc;
}

/* Minimal Region record: rgnSize(2), rgnBBox(8), data(2).
   We only model the bounding box; complex region shapes fall back to it. */
#define NAT_RGN_BBOX 2u
static UINT32 NatQdOriginH = 0;
static UINT32 NatQdOriginV = 0;
#define NAT_QD_SCREEN_BASE 0x18000000u
static UINT32 g_C10QdPixN = 0;

/* --- Guest virtual screen -------------------------------------------------
   The System's QuickDraw is native PowerPC and draws into a PixMap; it reaches
   that PixMap through the QuickDraw globals block (the entry fragment's
   GetQDGlobals container). Early in boot EFIMac hands the fork a synthetic
   block that skips the device path, so the guest never draws. Install a real
   (virtual) screen device here - QDGlobals + colour GrafPort + PixMap +
   GDevice - all backed by the guest framebuffer window (0x18000000) that
   PpcGraphicsBlitToDisplay copies to the GOP. Layouts follow Apple GrafTypes:
   QDGlobals 0xCE bytes, GrafPort/CGrafPort, PixMap 0x32, GDevice. */
static VOID
NatQdInstallScreen (
    VOID
    )
{
    PPC_FRAMEBUFFER_INFO Fb;
    UINT16 SW = 1024, SH = 768, RB, RB8;
    g_NatCupN = 0;
    if (!EFI_ERROR (PpcGetFrameBufferInfo (&Fb))) {
        SW = (UINT16)Fb.Width;
        SH = (UINT16)Fb.Height;
    }
    RB  = (UINT16)(((UINT32)SW * 4u) | 0x8000u);   /* PixMap rowBytes + flag */
    RB8 = (UINT16)((UINT32)SW * 4u);               /* BitMap rowBytes */

    /* QuickDraw globals (returned by GetQDGlobals). */
    CpuWrite32 (0x0000B900u + 0x50, NAT_QD_SCREEN_BASE); /* screenBits.baseAddr */
    CpuWrite16 (0x0000B900u + 0x54, RB8);                /* screenBits.rowBytes */
    CpuWrite16 (0x0000B900u + 0x56, 0);                  /* bounds.top */
    CpuWrite16 (0x0000B900u + 0x58, 0);                  /* bounds.left */
    CpuWrite16 (0x0000B900u + 0x5A, SH);                 /* bounds.bottom */
    CpuWrite16 (0x0000B900u + 0x5C, SW);                 /* bounds.right */
    CpuWrite32 (0x0000B900u + 0xCA, 0x0000B940u);        /* thePort */

    /* visRgn @0xBE10 (handle @0xBE00) and clipRgn @0xBE30 (handle @0xBE20):
       full-screen rectangular regions (rgnSize=10, bbox=(0,0,SH,SW)). */
    CpuWrite16 (0x0000BE10u + 0x00, 10u);
    CpuWrite16 (0x0000BE10u + 0x02, 0u);
    CpuWrite16 (0x0000BE10u + 0x04, 0u);
    CpuWrite16 (0x0000BE10u + 0x06, SH);
    CpuWrite16 (0x0000BE10u + 0x08, SW);
    CpuWrite32 (0x0000BE00u, 0x0000BE10u);

    CpuWrite16 (0x0000BE30u + 0x00, 10u);
    CpuWrite16 (0x0000BE30u + 0x02, 0u);
    CpuWrite16 (0x0000BE30u + 0x04, 0u);
    CpuWrite16 (0x0000BE30u + 0x06, SH);
    CpuWrite16 (0x0000BE30u + 0x08, SW);
    CpuWrite32 (0x0000BE20u, 0x0000BE30u);

    /* Minimal ColorTable @0xBE50 (CTabHandle @0xBE40) for RGBDirect PixMap. */
    CpuWrite32 (0x0000BE50u + 0x00, 1u);                 /* ctSeed */
    CpuWrite16 (0x0000BE50u + 0x04, 0u);                 /* ctFlags */
    CpuWrite16 (0x0000BE50u + 0x06, 0u);                 /* ctSize = 0 (1 entry) */
    CpuWrite32 (0x0000BE50u + 0x08, 0u);                 /* ctTable[0] */
    CpuWrite32 (0x0000BE50u + 0x0C, 0u);
    CpuWrite32 (0x0000BE40u, 0x0000BE50u);

    /* Colour GrafPort @0xB940 (exact Apple IM offsets, 0x6C bytes). */
    CpuWrite16 (0x0000B940u + 0x00, 0u);                 /* device (2 bytes!) */
    CpuWrite32 (0x0000B940u + 0x02, 0x0000BC80u);        /* portPixMap handle */
    CpuWrite16 (0x0000B940u + 0x06, 0xC000u);            /* portVersion = CGrafPort */
    CpuWrite32 (0x0000B940u + 0x08, 0x00000000u);        /* grafVars = 0 */
    CpuWrite16 (0x0000B940u + 0x0C, 0u);                 /* chExtra */
    CpuWrite16 (0x0000B940u + 0x0E, 0x8000u);            /* pnLocHFrac */
    CpuWrite16 (0x0000B940u + 0x10, 0u);                 /* portRect.top */
    CpuWrite16 (0x0000B940u + 0x12, 0u);                 /* portRect.left */
    CpuWrite16 (0x0000B940u + 0x14, SH);                 /* portRect.bottom */
    CpuWrite16 (0x0000B940u + 0x16, SW);                 /* portRect.right */
    CpuWrite32 (0x0000B940u + 0x18, 0x0000BE00u);        /* visRgn handle */
    CpuWrite32 (0x0000B940u + 0x1C, 0x0000BE20u);        /* clipRgn handle */
    CpuWrite32 (0x0000B940u + 0x20, 0x00000000u);        /* bkPixPat */
    CpuWrite16 (0x0000B940u + 0x24, 0x0000u);            /* rgbFgColor = black */
    CpuWrite16 (0x0000B940u + 0x26, 0x0000u);
    CpuWrite16 (0x0000B940u + 0x28, 0x0000u);
    CpuWrite16 (0x0000B940u + 0x2A, 0xFFFFu);            /* rgbBkColor = white */
    CpuWrite16 (0x0000B940u + 0x2C, 0xFFFFu);
    CpuWrite16 (0x0000B940u + 0x2E, 0xFFFFu);
    CpuWrite32 (0x0000B940u + 0x30, 0x00000000u);        /* pnLoc */
    CpuWrite32 (0x0000B940u + 0x34, 0x00010001u);        /* pnSize (1,1) */
    CpuWrite16 (0x0000B940u + 0x38, 8u);                 /* pnMode = patCopy */
    CpuWrite16 (0x0000B940u + 0x42, 0x0000u);            /* pnVis >= 0 */
    CpuWrite32 (0x0000B940u + 0x60, 0x00000000u);        /* rgnSave */

    /* PixMap @0xBC00 (0x32 bytes). */
    CpuWrite32 (0x0000BC00u + 0x00, NAT_QD_SCREEN_BASE);
    CpuWrite16 (0x0000BC00u + 0x04, RB);
    CpuWrite16 (0x0000BC00u + 0x06, 0u);
    CpuWrite16 (0x0000BC00u + 0x08, 0u);
    CpuWrite16 (0x0000BC00u + 0x0A, SH);
    CpuWrite16 (0x0000BC00u + 0x0C, SW);
    CpuWrite16 (0x0000BC00u + 0x0E, 0u);                 /* pmVersion */
    CpuWrite16 (0x0000BC00u + 0x10, 0u);                 /* packType */
    CpuWrite32 (0x0000BC00u + 0x12, 0u);                 /* packSize */
    CpuWrite32 (0x0000BC00u + 0x16, 0x00480000u);        /* hRes 72 dpi */
    CpuWrite32 (0x0000BC00u + 0x1A, 0x00480000u);        /* vRes 72 dpi */
    CpuWrite16 (0x0000BC00u + 0x1E, 16u);                /* pixelType RGBDirect */
    CpuWrite16 (0x0000BC00u + 0x20, 32u);                /* pixelSize */
    CpuWrite16 (0x0000BC00u + 0x22, 3u);                 /* cmpCount */
    CpuWrite16 (0x0000BC00u + 0x24, 8u);                 /* cmpSize */
    CpuWrite32 (0x0000BC00u + 0x26, 0u);                 /* planeBytes */
    CpuWrite32 (0x0000BC00u + 0x2A, 0x0000BE40u);        /* pmTable (CTabHandle) */
    CpuWrite32 (0x0000BC00u + 0x2E, 0u);                 /* pmReserved */
    CpuWrite32 (0x0000BC80u + 0x00, 0x0000BC00u);        /* PixMapHandle */

    /* GDevice @0xBD00 (exact Apple IM offsets, 0x3E bytes). */
    CpuWrite16 (0x0000BD00u + 0x00, 0xFFDFu);            /* gdRefNum (-33) */
    CpuWrite16 (0x0000BD00u + 0x02, 0u);                 /* gdID */
    CpuWrite16 (0x0000BD00u + 0x04, 2u);                 /* gdType = directType */
    CpuWrite32 (0x0000BD00u + 0x06, 0u);                 /* gdITable */
    CpuWrite16 (0x0000BD00u + 0x0A, 0u);                 /* gdResPref */
    CpuWrite32 (0x0000BD00u + 0x0C, 0u);                 /* gdSearchProc */
    CpuWrite32 (0x0000BD00u + 0x10, 0u);                 /* gdCompProc */
    CpuWrite16 (0x0000BD00u + 0x14, 0xE901u);            /* active|noDriver|screen|main|ext32|color */
    CpuWrite32 (0x0000BD00u + 0x16, 0x0000BC80u);        /* gdPMap */
    CpuWrite32 (0x0000BD00u + 0x1A, 0u);                 /* gdRefCon */
    CpuWrite32 (0x0000BD00u + 0x1E, 0u);                 /* gdNextGD (was smashed!) */
    CpuWrite16 (0x0000BD00u + 0x22, 0u);                 /* gdRect.top */
    CpuWrite16 (0x0000BD00u + 0x24, 0u);                 /* gdRect.left */
    CpuWrite16 (0x0000BD00u + 0x26, SH);                 /* gdRect.bottom */
    CpuWrite16 (0x0000BD00u + 0x28, SW);                 /* gdRect.right */
    CpuWrite32 (0x0000BD00u + 0x2A, 0x00000080u);        /* gdMode = 32-bit */
    CpuWrite32 (0x0000BD80u + 0x00, 0x0000BD00u);        /* GDeviceHandle */

    /* Low-memory video globals. */
    CpuWrite32 (0x00000824u, NAT_QD_SCREEN_BASE);        /* ScrnBase */
    CpuWrite32 (0x00000898u, NAT_QD_SCREEN_BASE);        /* ScrnBase copy */
    CpuWrite32 (0x000008A4u, 0x0000BD80u);               /* MainDevice */
    CpuWrite32 (0x000008A8u, 0x0000BD80u);               /* DeviceList */
    CpuWrite32 (0x00000CC8u, 0x0000BD80u);               /* TheGDevice */
    CpuWrite16 (0x00000BAAu, 20u);                       /* MBarHeight (classic 20px menu bar) */
}

/* H-C514: mirror real ROM ToolTrapTable (0x40800000 + *(0x40800022)) into
   empty slots of low-RAM 0x0E00..0x1DFF so InterfaceLib thunks dispatch real
   ROM 68K Toolbox traps via CallUniversalProc -> NatCupRun68k while keeping
   already-installed slots (e.g. 0x0F80 _WaitNextEvent) intact. */
static VOID
C15SeedToolTraps (
    VOID
    )
{
    UINT32 Off = CpuRead32 (0x40800022u);
    UINT32 RomTbl = 0x40800000u + Off;
    UINT32 Seeded = 0u;
    UINT32 OsSeeded = 0u;
    UINT32 Idx;
    if (g_C15TrapSeeded != 0u) { return; }
    g_C15TrapSeeded = 1u;
    if (Off == 0u || Off >= 0x400000u) {
        Print(L"C15TSEED[0] bad_off=0x%08x\n", Off);
        return;
    }
    /* H-C519: also mirror ROM OSTrapTable (0x400 entries past ToolTrapTable)
       into empty slots of 0x0400..0x07FF so ROM trampolines like 0x069C
       (Resource Manager exit -> 0x408661EA) dispatch cleanly. */
    for (Idx = 0u; Idx < 0x100u; Idx++) {
        UINT32 Slot = 0x00000400u + Idx * 4u;
        UINT32 H = CpuRead32 (RomTbl + (0x400u + Idx) * 4u);
        if (CpuRead32 (Slot) != 0u) { continue; }
        if (H == 0u) { continue; }
        if (H < 0x400000u) { H += 0x40800000u; }
        if (H >= 0x40800000u && H < 0x40C00000u) {
            CpuWrite32 (Slot, H);
            OsSeeded++;
        }
    }
    for (Idx = 0u; Idx < 0x400u; Idx++) {
        UINT32 Slot = 0x00000E00u + Idx * 4u;
        UINT32 H = CpuRead32 (RomTbl + Idx * 4u);
        if (CpuRead32 (Slot) != 0u) { continue; }
        if (H == 0u) { continue; }
        if (H < 0x400000u) { H += 0x40800000u; }
        if (H >= 0x40800000u && H < 0x40C00000u) {
            CpuWrite32 (Slot, H);
            Seeded++;
        }
    }
    /* H-C528: scan ROM 0x40800000..0x40810000 for all 19 manager jump-table
       initializers (`lea d16(pc),a0; move.l a0,$20xx.w; rts` = 41FA xxxx
       21C8 20yy 4E75) so all 1,069 ROM full-format trampolines (QDExtensions
       0x2054, MenuMgr 0x2044, WindowMgr 0x2084, etc.) jump to real ROM code
       instead of stale NanoKernel ASCII in low RAM. */
    {
        UINT32 Pos;
        UINT32 JtSeeded = 0u;
        for (Pos = 0x40800000u; Pos < 0x40810000u; Pos += 2u) {
            if (NatMemRead16 (Pos) == 0x41FAu &&
                NatMemRead16 (Pos + 4u) == 0x21C8u &&
                NatMemRead16 (Pos + 8u) == 0x4E75u) {
                UINT16 Slot = NatMemRead16 (Pos + 6u);
                if (Slot >= 0x2010u && Slot <= 0x20FFu) {
                    INT16 Disp = (INT16)NatMemRead16 (Pos + 2u);
                    UINT32 TblVa = (UINT32)((INT32)(Pos + 2u) + (INT32)Disp);
                    if (TblVa >= 0x40800000u && TblVa < 0x40C00000u) {
                        CpuWrite32 ((UINT32)Slot, TblVa);
                        JtSeeded++;
                    }
                }
            }
        }
        Print (L"C15TSEED[1] jtables=%u [2044]=0x%08x [2054]=0x%08x [2084]=0x%08x\n",
               JtSeeded, CpuRead32 (0x00002044u),
               CpuRead32 (0x00002054u), CpuRead32 (0x00002084u));
    }
    /* H-C557/H-C558: ensure ExpandMem (*(0x02B6)) is non-NULL and carries
       emSize=0x034A (copied by ROM 0x4084E696 _BlockMoveData when upgrading
       emVersion to 0x016B) plus *(em + 0x1AE) = 0x4000 (H-C496) and the OS 9.2.2
       System 'ok' flag *(em + 0x268) = 0x6F6B (ISO 0x00EB2380) so MBDF -32767
       computes real MBarHeight from _GetFontInfo() instead of zeroing it. */
    {
        UINT32 Em = CpuRead32 (0x000002B6u);
        if (Em == 0u) {
            Em = NatMemNewBlock (0x400u, TRUE);
            if (Em != 0u) {
                CpuWrite32 (0x000002B6u, Em);
                CpuWrite32 (Em + 0x002u, 0x0000034Au);
                CpuWrite32 (Em + 0x1AEu, 0x00004000u);
                CpuWrite16 (Em + 0x268u, 0x6F6Bu);
            }
        }
    }
    /* H-C561: seed FSFCBLen (*(0x03F6) = 94, Classic Mac OS HFS FCB entry
       size) when zero so FileMgr CheckRefNum (0x408248D2 `divu.w $03F6.w,d2`)
       returns rfNumErr (-51) instead of taking divide-by-zero vector 5. */
    if (CpuRead16 (0x000003F6u) == 0u) {
        CpuWrite16 (0x000003F6u, 94u);
    }
    /* H-C567: seed WidthListHand (*(0x0D32)) with a 20-byte zeroed handle when
       NULL so FontMgr 0x408A6E94..0x408A6EE0 computes 20/20-1 = 0 (one empty
       entry) instead of underflowing 0/20-1 = 0xFFFF. */
    if (CpuRead32 (0x00000D32u) == 0u) {
        UINT32 Wlh = NatMemNewHandle (20u, TRUE);
        if (Wlh != 0u) {
            CpuWrite32 (0x00000D32u, Wlh);
        }
    }
    Print(L"C15TSEED[0] tbl=0x%08x seeded=%u os=%u [069C]=0x%08x NewMenu=0x%08x InitGraf=0x%08x "
          L"InitWin=0x%08x InitMenus=0x%08x DrawMBar=0x%08x ShowWin=0x%08x WNE=0x%08x "
          L"mbarH=%u gdNext=0x%08x qderr=0x%04x em=0x%08x fsfcb=%u\n",
          RomTbl, Seeded, OsSeeded, CpuRead32 (0x0000069Cu),
          CpuRead32 (0x000012C4u), CpuRead32 (0x00000FB8u),
          CpuRead32 (0x00001248u), CpuRead32 (0x000012C0u),
          CpuRead32 (0x000012DCu), CpuRead32 (0x00001254u),
          CpuRead32 (0x00000F80u),
          (UINT32)CpuRead16 (0x00000BAAu),
          CpuRead32 (0x0000BD1Eu),
          (UINT32)CpuRead16 (0x00000D6Eu),
          CpuRead32 (0x000002B6u),
          (UINT32)CpuRead16 (0x000003F6u));
}

static UINT32 NatResErrVal = 0;

/* H-C535: serve 68K _GetResource (0xA9A0) and _Get1Resource (0xA81F) from the
   staged System/Finder resource forks when g_C15TrapSeeded != 0 so real ROM
   InitMenus/MenuMgr/WindowMgr receive real 'MBDF'/'MDEF'/'WDEF'/'CURS'/'FOND'
   handles instead of failing with dsMBarNFnd (85). */
UINT32
NatMemHostGetResource (
    IN  UINT32  Type,
    IN  INT16   Id,
    OUT UINT16 *ResErrOut
    )
{
    PPC_RESOURCE Rsc;
    BOOLEAN HitSys = FALSE;
    BOOLEAN HitFinder = FALSE;
    BOOLEAN Hit = PpcResForkGetLogged (Type, Id, &Rsc, &HitSys, &HitFinder);
    UINT32 Hnd = 0u;
    UINT16 Err = 0xFF40u; /* resNotFound = -192 */

    NatResC14Log ("68KGetRes", Type, Id, Hit, HitSys, HitFinder);
    if (Hit) {
        Hnd = NatMemNewHandle (Rsc.Size ? Rsc.Size : 1u, FALSE);
        if (Hnd == 0u) {
            Err = 0xFF94u; /* memFullErr = -108 */
            NatResErrVal = 0xFFFFFF94u;
        } else {
            UINT32 Data = NatMemRead32 (Hnd);
            UINT32 I;
            for (I = 0u; I < Rsc.Size; I++) {
                NatMemWrite8 (Data + I, Rsc.Data[I]);
            }
            Err = 0u;
            NatResErrVal = 0u;
        }
    } else {
        NatResErrVal = 0xFFFFFF40u;
    }
    if (g_C15M68ResLog < 32u) {
        CHAR8 T[5];
        T[0] = (CHAR8)((Type >> 24) & 0xFFu);
        T[1] = (CHAR8)((Type >> 16) & 0xFFu);
        T[2] = (CHAR8)((Type >>  8) & 0xFFu);
        T[3] = (CHAR8)( Type        & 0xFFu);
        T[4] = '\0';
        g_C15M68ResLog++;
        Print (L"C15M68RES[%u] type='%a' id=%d hit=%u src=%a sz=%u h=0x%08x\n",
               g_C15M68ResLog - 1u, T, (INT32)Id, Hit ? 1u : 0u,
               Hit ? (HitSys ? "sys" : (HitFinder ? "fdr" : "oth")) : "miss",
               Hit ? Rsc.Size : 0u, Hnd);
    }
    *ResErrOut = Err;
    return Hnd;
}
static UINT32 g_MenuDrawLog = 0;

static UINT32
NatMemNewRgn (
    VOID
    )
{
    UINT32 Rgn = NatMemNewBlock (12u, TRUE);
    if (Rgn != 0) { NatMemWrite16 (Rgn + 0, 10u); }
    return Rgn;
}

/* Mixed-Mode UniversalProcPtr (RoutineDescriptor) builder. Faithful to
   SheepShaver's SheepRoutineDescriptor (macos_util.h:332) / Apple's IM:
   Mixed Mode. Layout (big-endian, 32 bytes):
     +0  u16 goMixedModeTrap = 0xAAFE
     +2  u8  version         = 7
     +3  u8  routineDescriptorFlags
     +4  u32 reserved1 = 0
     +8  u8  reserved2 = 0
     +9  u8  selectorInfo
     +10 u16 routineCount = 1
     +12 RoutineRecord[0]:
         +0 u32 procInfo
         +4 u8  reserved1
         +5 u8  ISA            (0 = 68K, 1 = PowerPC)
         +6 u16 routineFlags
         +8 u32 procDescriptor (code / TVector)
         +12 u32 reserved2
         +16 u32 selector
   Returns the descriptor address (the UniversalProcPtr the caller stores). */
static UINT32
NatMemMakeRoutineDesc (
    IN UINT32 Proc,
    IN UINT32 ProcInfo,
    IN UINT8  Isa
    )
{
    UINT32 D = NatMemNewBlock (32u, TRUE);
    static UINT32 MrdN = 0;
    if (MrdN < 48u) {
        MrdN++;
        Print(L"  NRD#%u proc=0x%08x info=%08x isa=%u -> desc=0x%08x "
              L"LR=0x%08x r1=0x%08x\n",
              MrdN, Proc, ProcInfo, (UINT32)Isa, D,
              g_PpcContext.Lr & 0xFFFFFFFF, g_PpcContext.Gpr[1] & 0xFFFFFFFF);
    }
    if (D == 0) { return 0; }
    NatMemWrite16 (D + 0u,  0xAAFEu);
    NatMemWrite8  (D + 2u,  7u);
    NatMemWrite8  (D + 3u,  0u);
    NatMemWrite32 (D + 4u,  0u);
    NatMemWrite8  (D + 8u,  0u);
    NatMemWrite8  (D + 9u,  0u);
    NatMemWrite16 (D + 10u, 1u);
    NatMemWrite32 (D + 12u, ProcInfo);
    NatMemWrite8  (D + 16u,  0u);
    NatMemWrite8  (D + 17u,  Isa);
    NatMemWrite16 (D + 18u,  4u);          /* routineFlags: 0|0|4 */
    NatMemWrite32 (D + 20u,  Proc);
    NatMemWrite32 (D + 24u,  0u);
    NatMemWrite32 (D + 28u,  0u);
    return D;
}

static UINT32 g_Cup68kCallsTotal = 0;
static UINT32 g_Cup68kSnap[0x800];   /* 0x0..0x2000 low-global rollback */
static BOOLEAN g_CupRmSeeded = FALSE;
static UINT32 g_LastCupSavedLr = 0;
static UINT32 g_LastCupSavedCtr = 0;

static UINT32
NatCupRun68k (
    IN UINT32 CodePtr,
    IN UINT32 ProcInfo
    )
{
    M68K_CPU_CONTEXT Saved = g_M68kContext;
    const UINT32 Sentinel = 0x00FFF000u;
    const UINTN  MaxTotal = 200000u;
    UINT32 Sp = 0x00FF0000u;
    UINTN  Executed = 0u;
    UINT32 ResultD0;
    UINT32 TracePc[80];
    UINT16 TraceOp[80];
    UINTN  TraceN = 0u;
    UINT32 LrAtCall = g_PpcContext.Lr & 0xFFFFFFFFu;
    UINT32 SavedPpcLr = g_PpcContext.Lr;
    UINT32 SavedPpcCtr = g_PpcContext.Ctr;
    UINT32 I;
    const CHAR16 *Outcome = NULL;
    BOOLEAN RunOk = FALSE;
    UINT32 PascalResSp = 0u;
    UINT32 PascalResCode = 0u;
    BOOLEAN IsD0Disp = (BOOLEAN)(g_C15TrapSeeded != 0u &&
                                 (ProcInfo & 0x0Fu) == 8u);
    BOOLEAN IsPascal = (BOOLEAN)(g_C15TrapSeeded != 0u &&
                                 ((ProcInfo & 0x0Fu) == 0u || IsD0Disp));

    /* H-C534: direct CallUniversalProc calls to ROM OS MemMgr glue
       (0x408336F0..0x40833840, kRegisterBased) bypass m68k case 0xA: and
       fail with memAZErr (-113) against the host-format NatMemZone. Route
       supported 0xA000..0xA7FF MemMgr traps through NatMemHostOsTrap(). */
    if (g_C15TrapSeeded != 0u &&
        (ProcInfo & 0x0Fu) == 2u &&
        CodePtr >= 0x408336F0u && CodePtr <= 0x40833840u) {
        UINT32 TrapWord = g_PpcContext.Gpr[5u] & 0xFFFFFFFFu;
        if ((TrapWord & 0xF800u) == 0xA000u) {
            UINT32 DRegs[4] = { 0u, 0u, 0u, 0u };
            UINT32 ARegs[4] = { 0u, 0u, 0u, 0u };
            UINT32 D0Val, A0Val;
            UINT16 MemErr = 0u;
            for (I = 0u; I < 4u; I++) {
                UINT32 P = (ProcInfo >> (11u + I * 5u)) & 0x1Fu;
                UINT32 Reg, Sz, Val;
                if (P == 0u) { break; }
                Reg = (P >> 2) & 7u;
                Sz = P & 3u;
                Val = g_PpcContext.Gpr[5u + I] & 0xFFFFFFFFu;
                if (Sz == 1u) { Val &= 0xFFu; }
                else if (Sz == 2u) { Val &= 0xFFFFu; }
                if (Reg < 4u) { DRegs[Reg] = Val; }
                else if (Reg < 8u) { ARegs[Reg - 4u] = Val; }
            }
            D0Val = DRegs[0];
            A0Val = ARegs[0];
            if (NatMemHostOsTrap ((UINT16)(TrapWord & 0xFFFFu),
                                  &D0Val, &A0Val, &MemErr)) {
                UINT32 ResReg = (ProcInfo >> 6) & 0x1Fu;
                UINT32 ResSz  = (ProcInfo >> 4) & 3u;
                UINT32 RetVal = D0Val;
                CpuWrite16 (0x0220u, MemErr);
                if (ResReg == 4u) { RetVal = A0Val; }
                else if (ResReg >= 1u && ResReg < 4u) { RetVal = DRegs[ResReg]; }
                else if (ResReg >= 5u && ResReg < 8u) { RetVal = ARegs[ResReg - 4u]; }
                if (ResSz == 1u) { RetVal &= 0xFFu; }
                else if (ResSz == 2u) { RetVal &= 0xFFFFu; }
                g_Cup68kCallsTotal++;
                if (g_Cup68kCallsTotal <= 150u) {
                    Print (L"  CUP68K#%u ptr=0x%08x info=%08x hostmem op=0x%04x "
                           L"r6=0x%08x -> ret=0x%08x memerr=0x%04x\n",
                           g_Cup68kCallsTotal, CodePtr, ProcInfo,
                           TrapWord & 0xFFFFu,
                           g_PpcContext.Gpr[6u] & 0xFFFFFFFFu,
                           RetVal, (UINT32)MemErr);
                }
                g_PpcContext.Lr = SavedPpcLr;
                g_PpcContext.Ctr = SavedPpcCtr;
                return RetVal;
            }
        }
    }

    g_M68kInNatCupRun = TRUE;

    /* Seed the 68K Resource Manager globals. Our guest never runs the
       ROM's InitResources, so CurResFile (0xA5A) stays 0 and the ROM's
       map-list walk (0x40865F84) dereferences the null queue head (0xA50),
       wandering low memory until the instruction budget expires. Report
       "no resource file open" instead: CurResFile = -1 takes every walk's
       bmi not-found exit, and the head chain is a valid empty list for the
       one path (0x40865F66) that derefs it unconditionally. Seeded before
       the snapshot so a failure rollback preserves it. */
    if (!g_CupRmSeeded) {
        g_CupRmSeeded = TRUE;
        CpuWrite32 (0x00000A50u, 0x00001F00u);  /* map-list head handle */
        CpuWrite16 (0x00000A5Au, 0xFFFFu);      /* CurResFile = -1 */
        CpuWrite32 (0x00001F00u, 0x00001F10u);  /* handle -> head node */
        CpuWrite32 (0x00001F20u, 0u);           /* node+0x10 next = none */
        CpuWrite16 (0x00001F24u, 0xFFFFu);      /* node+0x14 refnum = -1 */
        Print (L"  CUP68K: seeded 68K RM globals (CurResFile=-1, empty map "
               L"list)\n");
    }

    /* Snapshot the 68K low-global area: a half-broken routine (wrong
       parameter layout) scribbles on $xxxx.w globals and corrupts the
       fragment's callback slots; roll back unless the run completed. */
    for (I = 0u; I < 0x800u; I++) {
        g_Cup68kSnap[I] = CpuRead32 (I * 4u);
    }

    /* Push the eight PPC argument words right-to-left so that after the
       routine's `link a6,#0` the first argument sits at 8(a6). The caller
       uses the PowerPC MixedMode convention CallUniversalProc(proc, info,
       ...args): r3 = the routine pointer, r4 = ProcInfo, and the real
       arguments begin at r5, so the stack base is r5 (not r3). */
    /* H-C517: marshal kPascalStackBased ProcInfo calls faithfully (reserve
       the caller's result slot, push 1/2/4-byte params left-to-right from
       r5.., and read the result slot back on RunOk). Non-Pascal / pre-Finder
       calls keep the legacy 8-long layout so working boot/dispatched traps
       stay untouched. */
    if (IsPascal) {
        UINT32 ResCode = (ProcInfo >> 4) & 3u;
        PascalResCode = ResCode;
        if (ResCode == 3u) {
            Sp -= 4u;
            PascalResSp = Sp;
            M68kWriteLong (Sp, 0u);
        } else if (ResCode == 1u || ResCode == 2u) {
            Sp -= 2u;
            PascalResSp = Sp;
            M68kWriteWord (Sp, 0u);
        }
        UINT32 ParamShift = IsD0Disp ? 8u : 6u;
        UINT32 ParamBase  = IsD0Disp ? 6u : 5u;
        UINT32 MaxParams  = IsD0Disp ? 7u : 8u;
        for (I = 0u; I < MaxParams; I++) {
            UINT32 Sz = (ProcInfo >> (ParamShift + I * 2u)) & 3u;
            UINT32 Arg = g_PpcContext.Gpr[ParamBase + I] & 0xFFFFFFFFu;
            if (Sz == 0u) {
                break;
            } else if (Sz == 1u) {
                Sp -= 2u;
                M68kWriteWord (Sp, (UINT16)((Arg & 0xFFu) << 8));
            } else if (Sz == 2u) {
                Sp -= 2u;
                M68kWriteWord (Sp, (UINT16)(Arg & 0xFFFFu));
            } else {
                Sp -= 4u;
                M68kWriteLong (Sp, Arg);
            }
        }
    } else {
        for (I = 8u; I >= 1u; I--) {
            Sp -= 4u;
            M68kWriteLong (Sp, g_PpcContext.Gpr[4u + I] & 0xFFFFFFFFu);
        }
    }
    /* Sentinel return address: STOP #0x2700 parks the engine in
       supervisor mode (Stopped=TRUE) when the routine returns via rts. */
    M68kWriteWord (Sentinel, 0x4E72u);
    M68kWriteWord (Sentinel + 2u, 0x2700u);
    Sp -= 4u;
    M68kWriteLong (Sp, Sentinel);

    /* Register file: the ROM's Toolbox dispatcher uses D0 as the trap
       selector (the glue loads `moveq #trap,d0` before entering the
       dispatcher), so D0-D7 must NOT carry argument values for stack-based
       ProcInfos. Leave the data/address registers clear; arguments reach
       the routine through the stack frame above. */
    for (I = 0u; I < 8u; I++) {
        g_M68kContext.D[I] = 0u;
    }
    g_M68kContext.A[0] = 0u;
    g_M68kContext.A[1] = 0u;
    g_M68kContext.A[2] = 0u;
    g_M68kContext.A[3] = 0u;
    g_M68kContext.A[4] = 0u;
    g_M68kContext.A[5] = 0u;
    g_M68kContext.A[6] = 0u;
    if (IsD0Disp) {
        UINT32 SelSz = (ProcInfo >> 6) & 3u;
        UINT32 Sel = g_PpcContext.Gpr[5u] & 0xFFFFFFFFu;
        if (SelSz == 1u) { Sel &= 0xFFu; }
        else if (SelSz == 2u) { Sel &= 0xFFFFu; }
        g_M68kContext.D[0] = Sel;
    }
    /* H-C520: marshal kRegisterBased (Conv == 2) ProcInfo register params
       after C15SeedToolTraps (bits 11+k*5: 3-bit reg D0..D3/A0..A3, 2-bit
       size 1/2/4B) so OS traps like _HLock/_HGetState/0x40849390 receive
       their real A0/A1/D0/D1 arguments instead of NULL/0. */
    if (g_C15TrapSeeded != 0u && (ProcInfo & 0x0Fu) == 2u) {
        for (I = 0u; I < 4u; I++) {
            UINT32 P = (ProcInfo >> (11u + I * 5u)) & 0x1Fu;
            UINT32 Reg;
            UINT32 Sz;
            UINT32 Val;
            if (P == 0u) { break; }
            Reg = (P >> 2) & 7u;
            Sz = P & 3u;
            Val = g_PpcContext.Gpr[5u + I] & 0xFFFFFFFFu;
            if (Sz == 1u) { Val &= 0xFFu; }
            else if (Sz == 2u) { Val &= 0xFFFFu; }
            if (Reg < 4u) {
                g_M68kContext.D[Reg] = Val;
            } else {
                g_M68kContext.A[Reg - 4u] = Val;
            }
        }
    }
    /* A user stack, not zero: a routine that drops to user mode (RTE or
       move-to-SR clearing S) with A7=0 wraps its first push to
       0xFFFFFFFC and smashes the top of the 0xFFC00000 ROM alias --
       which backs the NanoKernel's live stack/KDP at 0x40BFxxxx. Keep it
       below the supervisor stack at 0x00FF0000 (heap top is 0xF00000). */
    g_M68kContext.A[7] = 0x00FE0000u;
    g_M68kContext.SSP = Sp;
    g_M68kContext.Supervisor = TRUE;
    g_M68kContext.SR = 0x2700u;
    g_M68kContext.PC = CodePtr & 0xFFFFFFFEu;
    g_M68kContext.Halted = FALSE;
    g_M68kContext.Stopped = FALSE;

    g_Cup68kCallsTotal++;
    if (g_Cup68kCallsTotal <= 150u) {
        Print (L"  CUP68K#%u ptr=0x%08x info=%08x first=%04x LR=0x%08x "
               L"r3=0x%08x r4=0x%08x r5=0x%08x r6=0x%08x r7=0x%08x "
               L"sp=0x%08x\n",
               g_Cup68kCallsTotal, CodePtr, ProcInfo,
               M68kReadWord (CodePtr & 0xFFFFFFFEu), LrAtCall,
               g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
               g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
               g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
               g_PpcContext.Gpr[6] & 0xFFFFFFFFu,
               g_PpcContext.Gpr[7] & 0xFFFFFFFFu, Sp);
    }

    UINT16 QdErrBefore = M68kReadWord (0x0D6Eu);
    BOOLEAN TraceWild = (BOOLEAN)(g_C15TrapSeeded != 0u &&
        ((CodePtr == 0x40858D20u && (g_C15WildMask & 1u) == 0u) ||
         (CodePtr == 0x4085AE60u && (g_C15WildMask & 2u) == 0u) ||
         (CodePtr == 0x4085B300u && (g_C15WildMask & 4u) == 0u)));
    UINT32 WildPc[64];
    UINT16 WildOp[64];
    UINT32 WildSp[64];
    UINT32 WildIdx = 0u;
    UINT32 WildCnt = 0u;
    BOOLEAN SpinSnapped = FALSE;
    BOOLEAN BlitLogged = FALSE;
    if (g_C15TrapSeeded != 0u && (g_C15WildMask & 8u) == 0u) {
        g_C15WildMask |= 8u;
        Print (L"C15HEAP68K TheZone=0x%08x SysZone=0x%08x ApplZone=0x%08x "
               L"MemTop=0x%08x ScrnBase=0x%08x [08A4]=0x%08x [0A50]=0x%08x [0A5A]=0x%04x [0D6E]=0x%04x [0A1C]=0x%08x\n",
               M68kReadLong (0x0118u), M68kReadLong (0x02A6u),
               M68kReadLong (0x02AAu), M68kReadLong (0x0108u),
               M68kReadLong (0x0824u), M68kReadLong (0x08A4u),
               M68kReadLong (0x0A50u), M68kReadWord (0x0A5Au),
               M68kReadWord (0x0D6Eu), M68kReadLong (0x0A1Cu));
    }
    while (Executed < MaxTotal) {
        if (TraceWild) {
            UINT32 Wpc = g_M68kContext.PC & 0xFFFFFFFFu;
            if (!BlitLogged && Wpc >= 0x40878680u && Wpc <= 0x4087868Au) {
                UINT32 K, N = (WildCnt < 24u) ? WildCnt : 24u;
                BlitLogged = TRUE;
                Print (L"C15WINBLIT pc=0x%08x a4=0x%08x a5=0x%08x d2=0x%08x d0=0x%08x a0=0x%08x sp=0x%08x\n",
                       Wpc, g_M68kContext.A[4], g_M68kContext.A[5],
                       g_M68kContext.D[2], g_M68kContext.D[0], g_M68kContext.A[0],
                       g_M68kContext.Supervisor ? g_M68kContext.SSP : g_M68kContext.A[7]);
                Print (L"C15WBRING");
                for (K = 0u; K < N; K++) {
                    UINT32 Slot = (WildIdx + 64u - N + K) & 63u;
                    Print (L" %08x/%04x", WildPc[Slot], (UINT32)WildOp[Slot]);
                }
                Print (L"\nC15WB_DONE\n");
            }
            WildPc[WildIdx] = Wpc;
            WildOp[WildIdx] = M68kReadWord (Wpc);
            WildSp[WildIdx] = g_M68kContext.Supervisor ? g_M68kContext.SSP : g_M68kContext.A[7];
            WildIdx = (WildIdx + 1u) & 63u;
            WildCnt++;
            if (!SpinSnapped &&
                (Wpc == 0x40804A3Eu || Wpc == 0x40804A4Cu || Wpc == 0x40804A9Eu ||
                 Wpc == 0x40807BB8u || Wpc == 0x40807BD0u ||
                 Wpc == 0x40804A00u || Wpc == 0x40804640u)) {
                UINT32 K, N = (WildCnt < 24u) ? WildCnt : 24u;
                UINT32 Csp = g_M68kContext.Supervisor ? g_M68kContext.SSP : g_M68kContext.A[7];
                UINT32 Bit = (CodePtr == 0x40858D20u) ? 1u :
                             (CodePtr == 0x4085AE60u) ? 2u : 4u;
                SpinSnapped = TRUE;
                g_C15WildMask |= Bit;
                Print (L"C15SPIN ptr=0x%08x hit=0x%08x exec=%u sp=0x%08x ret=0x%08x "
                       L"d0=0x%08x d1=0x%08x a0=0x%08x a1=0x%08x [0AF0]=0x%04x [0C70]=0x%08x [0C6C]=0x%08x\n",
                       CodePtr, Wpc, (UINT32)Executed, Csp, M68kReadLong (Csp),
                       g_M68kContext.D[0], g_M68kContext.D[1],
                       g_M68kContext.A[0], g_M68kContext.A[1],
                       M68kReadWord (0x0AF0u), M68kReadLong (0x0C70u), M68kReadLong (0x0C6Cu));
                Print (L"C15SPINRING");
                for (K = 0u; K < N; K++) {
                    UINT32 Slot = (WildIdx + 64u - N + K) & 63u;
                    Print (L" %08x/%04x", WildPc[Slot], (UINT32)WildOp[Slot]);
                }
                Print (L"\n");
                if ((g_C15WildMask & 7u) == 7u) { Print (L"C15GUI3_DONE\n"); }
            }
        }
        if (TraceWild && g_C15OddA6Log < 2u && (g_M68kContext.A[6] & 1u) != 0u) {
            UINT32 K, N = (WildCnt < 24u) ? WildCnt : 24u;
            g_C15OddA6Log++;
            Print (L"C15ODDA6[%u] ptr=0x%08x pc=0x%08x a6=0x%08x sp=0x%08x d0=0x%08x\n",
                   g_C15OddA6Log - 1u, CodePtr, g_M68kContext.PC, g_M68kContext.A[6],
                   g_M68kContext.Supervisor ? g_M68kContext.SSP : g_M68kContext.A[7],
                   g_M68kContext.D[0]);
            Print (L"C15OA6RING");
            for (K = 0u; K < N; K++) {
                UINT32 Slot = (WildIdx + 64u - N + K) & 63u;
                Print (L" %08x/%04x", WildPc[Slot], (UINT32)WildOp[Slot]);
            }
            Print (L"\n");
        }
        if (TraceWild && g_C15LowPcLog < 2u && g_M68kContext.PC < 0x0400u) {
            UINT32 K, N = (WildCnt < 24u) ? WildCnt : 24u;
            g_C15LowPcLog++;
            Print (L"C15LOWPC[%u] ptr=0x%08x pc=0x%08x a6=0x%08x sp=0x%08x d0=0x%08x\n",
                   g_C15LowPcLog - 1u, CodePtr, g_M68kContext.PC, g_M68kContext.A[6],
                   g_M68kContext.Supervisor ? g_M68kContext.SSP : g_M68kContext.A[7],
                   g_M68kContext.D[0]);
            Print (L"C15LPCRING");
            for (K = 0u; K < N; K++) {
                UINT32 Slot = (WildIdx + 64u - N + K) & 63u;
                Print (L" %08x/%04x", WildPc[Slot], (UINT32)WildOp[Slot]);
            }
            Print (L"\n");
        }
        if (TraceWild && g_C15OddSpLog < 4u) {
            UINT32 CurSp = g_M68kContext.Supervisor ? g_M68kContext.SSP : g_M68kContext.A[7];
            if ((CurSp & 1u) != 0u) {
                UINT32 K, N = (WildCnt < 24u) ? WildCnt : 24u;
                g_C15OddSpLog++;
                Print (L"C15ODDSP[%u] ptr=0x%08x pc=0x%08x sp=0x%08x a6=0x%08x d0=0x%08x\n",
                       g_C15OddSpLog - 1u, CodePtr, g_M68kContext.PC, CurSp,
                       g_M68kContext.A[6], g_M68kContext.D[0]);
                Print (L"C15ODDRING");
                for (K = 0u; K < N; K++) {
                    UINT32 Slot = (WildIdx + 64u - N + K) & 63u;
                    Print (L" %08x/%04x", WildPc[Slot], (UINT32)WildOp[Slot]);
                }
                Print (L"\n");
            }
        }
        if (CodePtr == 0x0079C360u && TraceN < 80u) {
            TracePc[TraceN] = g_M68kContext.PC & 0xFFFFFFFFu;
            TraceOp[TraceN] = M68kReadWord (g_M68kContext.PC);
            TraceN++;
        }
        if (CodePtr == 0x90410010u && g_C9CupPcN < 120u) {
            UINT32 Pc = g_M68kContext.PC & 0xFFFFFFFFu;
            UINT16 Op = M68kReadWord (Pc);
            UINT32 Sp = g_M68kContext.Supervisor ? g_M68kContext.SSP
                                                 : g_M68kContext.A[7];
            Print (L"C9CUPPC[%u] pc=0x%08x op=%04x a6=0x%08x sp=0x%08x "
                   L"d0=0x%08x\n",
                   g_C9CupPcN, Pc, Op, g_M68kContext.A[6] & 0xFFFFFFFFu,
                   Sp & 0xFFFFFFFFu, g_M68kContext.D[0] & 0xFFFFFFFFu);
            if (Pc == 0x4084A232u && Op == 0x4E74u && g_C9CupStkN == 0u) {
                Print (L"C9CUPSTK[0] pc=0x%08x a6=0x%08x sp=0x%08x "
                       L"words=%04x,%04x,%04x,%04x,%04x,%04x,%04x,%04x\n",
                       Pc, g_M68kContext.A[6] & 0xFFFFFFFFu,
                       Sp & 0xFFFFFFFFu,
                       M68kReadWord (Sp), M68kReadWord (Sp + 2u),
                       M68kReadWord (Sp + 4u), M68kReadWord (Sp + 6u),
                       M68kReadWord (Sp + 8u), M68kReadWord (Sp + 10u),
                       M68kReadWord (Sp + 12u), M68kReadWord (Sp + 14u));
                g_C9CupStkN++;
            }
            g_C9CupPcN++;
            Executed += M68kExecuteBlock (1u);
        } else {
        /* Small batches: M68kExecuteBlock only stops on Halted, so after
           the sentinel STOP fires we may overshoot a few instructions
           (zeros -> ori.b #0,d0); 8-wide batches keep that bounded. */
        Executed += M68kExecuteBlock ((CodePtr == 0x0079C360u || TraceWild) ? 1u : 8u);
        }
        if (g_M68kContext.Stopped &&
            g_M68kContext.PC >= Sentinel &&
            g_M68kContext.PC < Sentinel + 0x80u) {
            Outcome = L"ok";
            RunOk = TRUE;
            break;
        }
        if (g_M68kContext.Halted) { Outcome = L"halt"; break; }
        if (g_M68kContext.Stopped) { Outcome = L"stop"; break; }
        {
            /* Runaway guard: the routine must stay inside mapped guest
               RAM, the ROM, the 68K RAM-Rom/sys-globals windows or any
               of the four ROM alias windows (FF0/FF4/FF8/FFC). Anything
               else is a wild jump. */
            UINT32 Pc = g_M68kContext.PC;
            BOOLEAN Ok = (Pc < 0x01000000u) ||
                         (Pc >= 0x40800000u && Pc < 0x41000000u) ||
                         (Pc >= 0x80000000u && Pc < 0x90000000u) ||
                         (Pc >= 0x90400000u && Pc < 0x90800000u) ||
                         (Pc >= 0xFF000000u);
            if (!Ok) {
                Outcome = L"wild";
                if (TraceWild) {
                    UINT32 K, N = (WildCnt < 24u) ? WildCnt : 24u;
                    UINT32 Bit = (CodePtr == 0x40858D20u) ? 1u :
                                 (CodePtr == 0x4085AE60u) ? 2u : 4u;
                    g_C15WildMask |= Bit;
                    Print (L"C15GUI3WILD ptr=0x%08x info=0x%08x exec=%u wildpc=0x%08x "
                           L"sp=0x%08x a0=0x%08x d0=0x%08x d1=0x%08x a6=0x%08x [036E]=0x%08x\n",
                           CodePtr, ProcInfo, (UINT32)Executed, Pc,
                           g_M68kContext.Supervisor ? g_M68kContext.SSP : g_M68kContext.A[7],
                           g_M68kContext.A[0], g_M68kContext.D[0], g_M68kContext.D[1],
                           g_M68kContext.A[6], M68kReadLong (0x036Eu));
                    Print (L"C15GUI3RING");
                    for (K = 0u; K < N; K++) {
                        UINT32 Slot = (WildIdx + 64u - N + K) & 63u;
                        Print (L" %08x/%04x", WildPc[Slot], (UINT32)WildOp[Slot]);
                    }
                    Print (L"\n");
                    if ((g_C15WildMask & 7u) == 7u) { Print (L"C15GUI3_DONE\n"); }
                }
    if (g_Cup68kCallsTotal <= 20u) {
        Print (L"  CUP68K wild pc=0x%08x after %u ins "
               L"sp=0x%08x d0=0x%08x\n",
               Pc, (UINT32)Executed,
               g_M68kContext.Supervisor ? g_M68kContext.SSP
                                        : g_M68kContext.A[7],
               g_M68kContext.D[0]);
    }
                break;
            }
        }
    }
    g_M68kInNatCupRun = FALSE;
    if (Outcome == NULL) { Outcome = L"spin"; }

    ResultD0 = g_M68kContext.D[0] & 0xFFFFFFFFu;
    if (CodePtr == 0x0079C360u) {
        UINTN Ti;
        for (Ti = 0u; Ti < TraceN; Ti++) {
            Print(L"C9CUP68KTRACE[%u] pc=0x%08x op=%04x\n",
                  (UINT64)Ti, TracePc[Ti], (UINT32)TraceOp[Ti]);
        }
    }
    if (g_Cup68kCallsTotal <= 150u) {
        Print (L"    CUP68K#%u -> %s exec=%u pc=0x%08x op=%04x d0=0x%08x\n",
               g_Cup68kCallsTotal, Outcome, (UINT32)Executed,
               g_M68kContext.PC, M68kReadWord (g_M68kContext.PC), ResultD0);
    }
    if (g_C15TrapSeeded != 0u) {
        UINT16 QdErrAfter = M68kReadWord (0x0D6Eu);
        if (QdErrAfter != QdErrBefore && (QdErrAfter != 0u || CodePtr == 0x40889D10u)) {
            Print (L"C15QDERR#%u ptr=0x%08x ok=%u before=0x%04x after=0x%04x\n",
                   g_Cup68kCallsTotal, CodePtr, RunOk ? 1u : 0u, QdErrBefore, QdErrAfter);
        }
    }

    /* A routine that did not return via the sentinel has scribbled on
       low globals with a wrong parameter layout; roll the area back so
       the fragment's callback slots stay intact, and report failure. */
    /* Restore PPC LR/CTR in case 68K code corrupted them via memory */
    /* Don't blindly restore - let caller handle it */

    if (!RunOk) {
        for (I = 0u; I < 0x800u; I++) {
            CpuWrite32 (I * 4u, g_Cup68kSnap[I]);
        }
        g_M68kContext = Saved;
        g_PpcContext.Lr = SavedPpcLr;
        g_PpcContext.Ctr = SavedPpcCtr;
        return 0u;
    }

    {
        UINT32 RetVal = ResultD0;
        if (IsPascal) {
            if (PascalResCode == 0u) {
                RetVal = 0u;
            } else if (PascalResCode == 1u) {
                RetVal = (UINT32)M68kReadByte (PascalResSp);
            } else if (PascalResCode == 2u) {
                RetVal = (UINT32)M68kReadWord (PascalResSp);
            } else if (PascalResCode == 3u) {
                RetVal = M68kReadLong (PascalResSp);
            }
        } else if (g_C15TrapSeeded != 0u && (ProcInfo & 0x0Fu) == 2u) {
            UINT32 ResReg = (ProcInfo >> 6) & 0x1Fu;
            UINT32 ResSz = (ProcInfo >> 4) & 3u;
            if (ResReg < 4u) {
                RetVal = g_M68kContext.D[ResReg] & 0xFFFFFFFFu;
            } else if (ResReg < 8u) {
                RetVal = g_M68kContext.A[ResReg - 4u] & 0xFFFFFFFFu;
            }
            if (ResSz == 1u) { RetVal &= 0xFFu; }
            else if (ResSz == 2u) { RetVal &= 0xFFFFu; }
        }
        g_M68kContext = Saved;
        g_PpcContext.Lr = SavedPpcLr;
        g_PpcContext.Ctr = SavedPpcCtr;
        if (g_C15TrapSeeded != 0u && (CodePtr == 0x40858D20u || CodePtr == 0x4085B300u)) {
            if (CodePtr == 0x40858D20u) {
                /* H-C572: clear stale QDErr left by InitWindows' NewGWorld(0,0,0,0)
                   so Finder's NewRgn()->QDError() does not throw -50. */
                CpuWrite16 (0x00000D6Eu, 0u);
            }
            PpcGraphicsBlitToDisplay ();
            Print (L"C15WINBLIT_DONE ptr=0x%08x ok=1 fbwr=%u fb68=%u mbarH=%u menuList=0x%08x qderr=0x%04x\n",
                   CodePtr, g_C4FramebufferWrites, g_C15Fb68Count,
                   (UINT32)CpuRead16 (0x00000BAAu),
                   CpuRead32 (0x00000A1Cu),
                   (UINT32)CpuRead16 (0x00000D6Eu));
        }
        return RetVal;
    }
}

static UINT32 NatCfmInspectFinder(UINT32 FinderGuest, UINT32 FinderSize);

static BOOLEAN
C13LrInFinder (
    VOID
    )
{
    UINT32 Lr = g_PpcContext.Lr & 0xFFFFFFFFu;
    return (BOOLEAN)(g_C13JmpN != 0 && Lr >= C13_FINDER_LO && Lr < C13_FINDER_HI);
}

/* Called from the PPC step loop when PC lands on a host stub. r3 carries the
   result back; execution resumes at LR (the caller's `bl` return slot). */
static VOID
NatMemDispatchStub (
    IN UINT32 Pc
    )
{
    UINT32 Idx = (Pc - NAT_MEM_STUB_CODE) / 4u;
    UINT32 H, R3, R4, R5, R6, R7, Res = 0;

    if (Idx >= NatMemStubCount) { R3 = 0; goto done; }
    H  = NatMemStubHandler[Idx];
    if (H == NAT_MEM_H_NONE) {
        if (NatMemStubName[Idx] != NULL && NatMemStubSeen[Idx] < 3u) {
            NatMemStubSeen[Idx]++;
            Print (L"  UNBOUNDCALL %a (stub %u seen %u)\n",
                   NatMemStubName[Idx], Idx,
                   (UINT32)NatMemStubSeen[Idx]);
        }
        if (g_C13JmpN != 0 && NatMemStubSeen[Idx] <= 1u) {
            static UINTN s_C13ImpN = 0;
            if (s_C13ImpN < 64u) {
                Print(L"C13IMP[%u] name=%a lr=0x%08x stub=%u\n",
                      (UINT64)s_C13ImpN,
                      NatMemStubName[Idx] != NULL ? NatMemStubName[Idx] : "(null)",
                      g_PpcContext.Lr & 0xFFFFFFFFu,
                      Idx);
                s_C13ImpN++;
            }
        }
        if (C13LrInFinder() && g_C13TraceN < 32u) {
            Print(L"C13UNBOUND[%u] stub=%u lr=0x%08x name=%a\n",
                  (UINT64)g_C13TraceN, Idx,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  NatMemStubName[Idx] != NULL ? NatMemStubName[Idx] : "(null)");
            g_C13TraceN++;
        }
        R3 = 0;
        g_PpcContext.Gpr[3] = 0;
        g_PpcContext.Pc = g_PpcContext.Lr & 0xFFFFFFFFu;
        return;
    }
    if (NatMemStubSeen[Idx] == 0 && NatMemStubName[Idx] != NULL) {
        NatMemStubSeen[Idx] = 1;
        Print (L"  CALL %a (stub %u)\n", NatMemStubName[Idx], Idx);
        if (g_C13JmpN != 0) {
            static UINTN s_C13ImpN2 = 0;
            if (s_C13ImpN2 < 64u) {
                Print(L"C13IMP[%u] name=%a lr=0x%08x stub=%u h=%u\n",
                      (UINT64)s_C13ImpN2,
                      NatMemStubName[Idx],
                      g_PpcContext.Lr & 0xFFFFFFFFu,
                      Idx, (UINTN)H);
                s_C13ImpN2++;
            }
        }
    } else if (NatMemStubSeen[Idx] != 0) {
        NatMemStubSeen[Idx] = (UINT8)(NatMemStubSeen[Idx] + 1u);
    }
    R3 = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
    R4 = g_PpcContext.Gpr[4] & 0xFFFFFFFFu;
    R5 = g_PpcContext.Gpr[5] & 0xFFFFFFFFu;
    R6 = g_PpcContext.Gpr[6] & 0xFFFFFFFFu;
    R7 = g_PpcContext.Gpr[7] & 0xFFFFFFFFu;
    switch (H) {
    case NAT_MEM_H_MORE:
        NatMemAddFree (R3 == 0 ? 32u : R3);
        Res = 0;
        break;
    case NAT_MEM_H_NEWHANDLE:      Res = NatMemNewHandle (R3, FALSE); break;
    case NAT_MEM_H_NEWHANDLECLEAR: Res = NatMemNewHandle (R3, TRUE);  break;
    case NAT_MEM_H_NEWPTR:         Res = NatMemNewBlock  (R3, FALSE); break;
    case NAT_MEM_H_NEWPTRCLEAR:    Res = NatMemNewBlock  (R3, TRUE);  break;
    case NAT_MEM_H_DISPOSEHANDLE:
        if (R3 != 0) {
            UINT32 Head = CpuRead32 (NatMemZone + Z_HFREE);
            CpuWrite32 (R3, Head | 1u);
            CpuWrite32 (NatMemZone + Z_HFREE, R3);
            NatMemFreeMps++;
        }
        Res = 0;
        break;
    case NAT_MEM_H_DISPOSEPTR:     Res = 0; break;
    case NAT_MEM_H_HLOCK:
    case NAT_MEM_H_HUNLOCK:
    case NAT_MEM_H_HNOPURGE:
    case NAT_MEM_H_HPURGE:         Res = R3; break;
    case NAT_MEM_H_GETHSIZE:
        Res = (R3 != 0) ? CpuRead32 (CpuRead32 (R3) - 4u) : 0; break;
    case NAT_MEM_H_GETPSIZE:
        Res = (R3 != 0) ? CpuRead32 (R3 - 4u) : 0; break;
    case NAT_MEM_H_GETZONE:        Res = CpuRead32 (LM_THEZONE); break;
    case NAT_MEM_H_SYSZONE:        Res = CpuRead32 (LM_SYSZONE); break;
    case NAT_MEM_H_SETZONE:
        Res = CpuRead32 (LM_THEZONE);
        CpuWrite32 (LM_THEZONE, R3);
        break;
    case NAT_MEM_H_MAXAPPLZONE:
        CpuWrite32 (LM_APPLZONE, CpuRead32 (LM_SYSZONE));
        Res = 0;
        break;
    case NAT_MEM_H_BLOCKMOVE:
        if (R5 != 0) { PpcCopyGuestMemory (R4, R3, R5); }
        Res = 0;
        break;
    case NAT_MEM_H_MEMERROR:       Res = 0; break;
    case NAT_MEM_H_COMPACTMEM:     Res = CpuRead32 (NatMemZone + Z_CBFREE); break;
    case NAT_MEM_H_PURGEMEM:       Res = 1; break;
    case NAT_MEM_H_TOOLTRAPGET:    Res = R3; break;
    case NAT_MEM_H_TOOLTRAPSET:    Res = 0; break;

    /* ---------- generic noErr (void / OSErr init traps) ---------- */
    case NAT_MEM_H_NOERR:          Res = 0; break;
    case NAT_MEM_H_SYSENVIRONS: {
        /* SysEnvirons(version=r3, theWorld=r4) -> OSErr noErr.
           Fill Mac OS 9.2.2-compatible SysEnvRec (16 bytes). */
        if (R4 != 0) {
            CpuWrite16(R4 + 0x00, (UINT16)(R3 & 0xFFFFu)); /* environsVersion */
            CpuWrite16(R4 + 0x02, 0x0000u);               /* machineType */
            CpuWrite16(R4 + 0x04, 0x0922u);               /* systemVersion 9.2.2 */
            CpuWrite16(R4 + 0x06, 0x0006u);               /* processor (PowerPC) */
            NatMemWrite8 (R4 + 0x08, 0x01u);               /* hasFPU */
            NatMemWrite8 (R4 + 0x09, 0x01u);               /* hasColorQD */
            CpuWrite16(R4 + 0x0A, 0x0000u);               /* keyBoardType */
            CpuWrite16(R4 + 0x0C, 0x0000u);               /* atDrvrVersNum */
            CpuWrite16(R4 + 0x0E, 0x0000u);               /* sysVRefNum */
        }
        if (g_C14SysEnvN < 4u) {
            Print(L"C14SYSENV[%u] ver=%u ptr=0x%08x lr=0x%08x\n",
                  g_C14SysEnvN, R3 & 0xFFFFu, R4 & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C14SysEnvN++;
        }
        Res = 0;
        break;
    }
    case NAT_MEM_H_NEWTHREAD: {
        UINT32 R9 = g_PpcContext.Gpr[9] & 0xFFFFFFFFu;
        UINT32 Tid = ++g_C14NextThreadId;
        if (R9 != 0u) {
            CpuWrite32 (R9, Tid);
        }
        if (g_C14ThreadNewLogN < 16u) {
            Print(L"C14THREAD[NEW] id=%u entry=0x%08x stack=0x%08x opt=0x%08x lr=0x%08x\n",
                  Tid, R4, R6, R7, g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C14ThreadNewLogN++;
        }
        Res = 0;
        break;
    }
    case NAT_MEM_H_GETCURRENTTHREAD: {
        if (R3 != 0u) {
            CpuWrite32 (R3, 1u);
        }
        if (g_C14ThreadLogN < 24u) {
            Print(L"C14THREAD[%u] GetCurrentThread out=0x%08x id=1 lr=0x%08x\n",
                  g_C14ThreadLogN, R3, g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C14ThreadLogN++;
        }
        Res = 0;
        break;
    }
    case NAT_MEM_H_THREADSTACKSPACE: {
        if (R4 != 0u) {
            CpuWrite32 (R4, 0x00010000u);
        }
        if (g_C14ThreadLogN < 24u) {
            Print(L"C14THREAD[%u] ThreadCurrentStackSpace id=%u out=0x%08x lr=0x%08x\n",
                  g_C14ThreadLogN, R3, R4, g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C14ThreadLogN++;
        }
        Res = 0;
        break;
    }
    case NAT_MEM_H_THREADNOERR: {
        if (g_C14ThreadLogN < 24u) {
            Print(L"C14THREAD[%u] %a r3=0x%08x r4=0x%08x lr=0x%08x\n",
                  g_C14ThreadLogN,
                  NatMemStubName[Idx] != NULL ? NatMemStubName[Idx] : "(null)",
                  R3, R4, g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C14ThreadLogN++;
        }
        Res = 0;
        break;
    }
    case NAT_MEM_H_PBGETCATINFO: {
        INT16 Vref = 0;
        INT16 FIdx = 0;
        UINT32 DirId = 0u;
        UINT32 Tmp = 0u;
        UINT32 NamePtr = 0u;
        UINT32 NameLen = 0u;
        if (R3 != 0u && R3 <= 0xFFFFFFCCu) {
            if (C14SafeRead32 (R3 + 0x16u, &Tmp)) {
                Vref = (INT16)(Tmp >> 16);
            }
            if (C14SafeRead32 (R3 + 0x1Cu, &Tmp)) {
                FIdx = (INT16)(Tmp >> 16);
            }
            (VOID)C14SafeRead32 (R3 + 0x30u, &DirId);
            if (C14SafeRead32 (R3 + 0x12u, &NamePtr) &&
                NamePtr != 0u && NamePtr <= 0xFFFFFFD0u) {
                UINT32 W0 = 0u;
                if (C14SafeRead32 (NamePtr, &W0)) {
                    NameLen = (W0 >> 24) & 0xFFu;
                }
            }
        }
        /* H-C491 + H-C503: serve root directory metadata for dir=2 with
           idx=-1, or idx=0 and empty ioNamePtr. */
        if (R3 != 0u && R3 <= 0xFFFFFF90u && DirId == 2u &&
            (FIdx == -1 || (FIdx == 0 && NameLen == 0u))) {
            CpuWrite16 (R3 + 0x10u, 0u);          /* ioResult = noErr */
            NatMemWrite8 (R3 + 0x1Eu, 0x10u);     /* ioFlAttrib = directory bit */
            CpuWrite32 (R3 + 0x30u, 2u);          /* ioDrDirID = 2 */
            CpuWrite16 (R3 + 0x34u, 1u);          /* ioDrNmFls = 1 */
            CpuWrite32 (R3 + 0x64u, 1u);          /* ioDrParID = 1 */
            if (NamePtr != 0u && NamePtr <= 0xFFFFFFF9u) {
                static const CHAR8 VolName[5] = { 'M', 'a', 'c', 'O', 'S' };
                UINT32 Ni;
                NatMemWrite8 (NamePtr, 5u);
                for (Ni = 0; Ni < 5u; Ni++) {
                    NatMemWrite8 (NamePtr + 1u + Ni, (UINT8)VolName[Ni]);
                }
            }
            if (g_C14PbGciN < 8u) {
                Print(L"C14PBGCI[ROOT] vref=%d dir=2 idx=%d -> noErr\n",
                      (INT32)Vref, (INT32)FIdx);
            }
            g_C14PbGciN++;
            Res = 0u;
            break;
        }
        if (g_C14PbGciN < 8u) {
            CHAR8 Nb[33];
            UINT32 Len = NameLen;
            UINT32 Ni;
            if (Len > 32u) Len = 32u;
            for (Ni = 0; Ni < Len; Ni++) {
                UINT32 W = 0u;
                UINT32 A = NamePtr + 1u + Ni;
                if (C14SafeRead32 (A & ~3u, &W)) {
                    UINT8 C = (UINT8)((W >> ((3u - (A & 3u)) * 8u)) & 0xFFu);
                    Nb[Ni] = (C >= 0x20u && C < 0x7Fu) ? (CHAR8)C : '?';
                } else {
                    Nb[Ni] = '?';
                }
            }
            Nb[Len] = '\0';
            Print(L"C14PBGCI[%u] vref=%d dir=%u idx=%d name='%a' lr=0x%08x\n",
                  g_C14PbGciN,
                  (INT32)Vref,
                  DirId,
                  (INT32)FIdx,
                  Nb,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
        }
        g_C14PbGciN++;
        if (R3 != 0u && R3 <= 0xFFFFFFEEu) {
            CpuWrite16 (R3 + 0x10u, 0xFFD5u); /* ioResult = fnfErr (-43) */
        }
        Res = 0xFFFFFFD5u; /* fnfErr (-43) */
        break;
    }
    case NAT_MEM_H_NEWCWINDOW: {
        /* NewCWindow(wStorage=r3, boundsRect=r4, title=r5, visible=r6,
                      procID=r7, behind=r8, goAwayFlag=r9, refCon=r10) */
        UINT32 R9 = g_PpcContext.Gpr[9] & 0xFFFFFFFFu;
        UINT32 R10 = g_PpcContext.Gpr[10] & 0xFFFFFFFFu;
        UINT32 Win = (R3 != 0u) ? R3 : NatMemNewBlock (0xB0u, TRUE);
        INT16 Bt = 0, Bl = 0, Bb = 0, Br = 0;
        if (Win != 0u && R3 != 0u) {
            UINT32 Z;
            for (Z = 0; Z < 0xB0u; Z += 4u) {
                CpuWrite32 (Win + Z, 0u);
            }
        }
        if (R4 != 0u) {
            NatRectGet (R4, &Bt, &Bl, &Bb, &Br);
        }
        if (Win != 0u) {
            NatRectPut (Win + 0x10u, Bt, Bl, Bb, Br);      /* portRect */
            CpuWrite16 (Win + 0x6Cu, 8u);                  /* windowKind */
            NatMemWrite8 (Win + 0x6Eu, (UINT8)(R6 & 0xFFu)); /* visible */
            NatMemWrite8 (Win + 0x70u, (UINT8)(R9 & 0xFFu)); /* goAwayFlag */
            CpuWrite32 (Win + 0x98u, R10);                 /* refCon */
        }
        if (g_C14NewWinN < 16u) {
            Print(L"C14NEWWIN[%u] win=0x%08x bounds=(t=%d l=%d b=%d r=%d) proc=%d vis=%d goAway=%d refCon=0x%08x lr=0x%08x\n",
                  g_C14NewWinN, Win,
                  (INT32)Bt, (INT32)Bl, (INT32)Bb, (INT32)Br,
                  (INT32)(INT16)(R7 & 0xFFFFu),
                  (INT32)(R6 & 0xFFu),
                  (INT32)(R9 & 0xFFu),
                  R10,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
        }
        g_C14NewWinN++;
        Res = Win;
        break;
    }
    case NAT_MEM_H_PURGESPACE: {
        UINT32 Total = 0x00400000u;
        UINT32 Contig = 0x00400000u;
        if (R3 != 0u) {
            CpuWrite32 (R3, Total);
        }
        if (R4 != 0u) {
            CpuWrite32 (R4, Contig);
        }
        if (g_C14PurgeN < 8u) {
            Print(L"C14PURGE[%u] total=0x%08X contig=0x%08X lr=0x%08X\n",
                  g_C14PurgeN, Total, Contig, g_PpcContext.Lr & 0xFFFFFFFFu);
        }
        g_C14PurgeN++;
        Res = 0u;
        break;
    }
    case NAT_MEM_H_SYSZONEFLOATSIZES: {
        UINT32 Hi = 0x00400000u;
        UINT32 Lo = 0x00400000u;
        UINT32 Em = 0u;
        UINT32 Thr = 0u;
        UINT32 Seeded = 0u;
        UINT32 R31 = g_PpcContext.Gpr[31] & 0xFFFFFFFFu;
        (VOID)C14SafeRead32 (0x02B6u, &Em);
        if (Em == 0u) {
            Em = NatMemNewBlock (0x400u, TRUE);
            if (Em != 0u) {
                NatMemWrite32 (0x02B6u, Em);
            }
        }
        if (Em != 0u && Em <= 0xFFFFFE4Du) {
            if (C14SafeRead32 (Em + 0x1AEu, &Thr) &&
                (Thr < 0x1000u || Thr >= 0x00400000u)) {
                NatMemWrite32 (Em + 0x1AEu, 0x00004000u);
                Seeded = 1u;
            }
        }
        if (R3 != 0u) {
            CpuWrite32 (R3, Hi);
        }
        if (R4 != 0u) {
            CpuWrite32 (R4, Lo);
        }
        if (g_C14SzfsN < 8u) {
            Print(L"C14SZFS[%u] hi=%u lo=%u r3=0x%08X r4=0x%08X em=0x%08X thr=0x%08X r31=0x%08X seeded=%u lr=0x%08X\n",
                  g_C14SzfsN,
                  (R3 != 0u) ? Hi : 0u,
                  (R4 != 0u) ? Lo : 0u,
                  R3, R4, Em, Thr, R31, Seeded,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
        }
        g_C14SzfsN++;
        Res = 0u;
        break;
    }

    /* ---------- Memory Manager extras ---------- */
    case NAT_MEM_H_RECOVERHANDLE:  Res = R3; break;
    case NAT_MEM_H_SETHANDLESIZE:  Res = 0; break;
    case NAT_MEM_H_HGETSTATE:      Res = 0; break;
    case NAT_MEM_H_HSETSTATE:      Res = 0; break;
    case NAT_MEM_H_PTRTOHAND: {
        UINT32 Src = R3, Dst = R4, Len = R5, I;
        UINT32 Hnd = NatMemNewHandle (Len, FALSE);
        if (Hnd != 0) {
            UINT32 Blk = CpuRead32 (Hnd);
            for (I = 0; I < Len; I++) { NatMemWrite8 (Blk + I, NatMemRead8 (Src + I)); }
            CpuWrite32 (Dst, Hnd);
        }
        Res = 0;
        break;
    }
    case NAT_MEM_H_HANDTOHAND: {
        UINT32 Hp = R3, Old = CpuRead32 (R3);
        UINT32 Len = (Old != 0) ? CpuRead32 (Old - 4u) : 0u;
        UINT32 Hnd = NatMemNewHandle (Len, FALSE);
        if (Hnd != 0 && Old != 0) {
            UINT32 Blk = CpuRead32 (Hnd), I;
            for (I = 0; I < Len; I++) { NatMemWrite8 (Blk + I, NatMemRead8 (Old + I)); }
            CpuWrite32 (Hp, Hnd);
        }
        Res = Hnd;
        break;
    }
    case NAT_MEM_H_MUNGER:         Res = 0; break;
    case NAT_MEM_H_BLOCKZERO: {
        UINT32 I;
        for (I = 0; I < R4; I++) { NatMemWrite8 (R3 + I, 0u); }
        Res = 0;
        break;
    }

    /* ---------- low-memory / globals ---------- */
    case NAT_MEM_H_LMGETCURAPNAME: {
        static const char Name[] = "EFIMac";
        UINT32 I;
        NatMemWrite8 (0x910u, (UINT8)(sizeof(Name) - 1u));
        for (I = 0; I + 1u < sizeof(Name); I++) { NatMemWrite8 (0x911u + I, (UINT8)Name[I]); }
        Res = 0x910u;
        break;
    }
    case NAT_MEM_H_LMGETWMGRPORT:  Res = 0x09DEu; break;
    /* GetEmulatorRegister / SetEmulatorRegister: the Mixed Mode "emulator"
       register file. The 68K emulator keeps D0-D7/A0-A7/PC/SR here; native
       Mixed Mode glue uses these to save/restore them around a 68K call. */
    case NAT_MEM_H_EMUREG_GET: {
        UINT32 Rn = R3 & 0xFFFFu;
        if      (Rn < 8u)  { Res = g_M68kContext.D[Rn]; }
        else if (Rn < 16u) { Res = g_M68kContext.A[Rn - 8u]; }
        else if (Rn == 16u){ Res = g_M68kContext.PC; }
        else if (Rn == 17u){ Res = g_M68kContext.SR; }
        else               { Res = 0; }
        break;
    }
    case NAT_MEM_H_EMUREG_SET: {
        UINT32 Rn = R3 & 0xFFFFu;
        if      (Rn < 8u)  { g_M68kContext.D[Rn] = R4; }
        else if (Rn < 16u) { g_M68kContext.A[Rn - 8u] = R4; }
        else if (Rn == 16u){ g_M68kContext.PC = R4; }
        else if (Rn == 17u){ g_M68kContext.SR = R4 & 0xFFFFu; }
        Res = 0;
        break;
    }
    case NAT_MEM_H_GETOVERRIDEMAP: Res = 0; break;

    /* ---------- C13 H-C471: Finder MM host-backed pool ---------- */
    case NAT_MEM_H_MM_NEWHEAP: {
        UINT32 I;
        g_C13MmPoolBump = C13_MM_POOL_BASE + C13_MM_HEAP_HDR;
        for (I = 0; I < C13_MM_HEAP_HDR; I += 4u) { CpuWrite32 (C13_MM_POOL_BASE + I, 0u); }
        Res = C13_MM_POOL_BASE;
        Print (L"C13MM[NEWHEAP] heap=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x lr=0x%08x\n",
               Res, R3, R4, R5, g_PpcContext.Lr & 0xFFFFFFFFu);
        break;
    }
    case NAT_MEM_H_MM_GETFREESPACE: {
        UINT32 Free = (g_C13MmPoolBump < C13_MM_POOL_END) ? (C13_MM_POOL_END - g_C13MmPoolBump) : 0u;
        if (R4 != 0) { CpuWrite32 (R4, Free); }
        if (R5 != 0) { CpuWrite32 (R5, Free); }
        Res = 0;
        if (g_C13MmLogN < 8u) {
            Print (L"C13MM[FREESPACE] heap=0x%08x out1=0x%08x out2=0x%08x free=0x%x lr=0x%08x\n",
                   R3, R4, R5, Free, g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C13MmLogN++;
        }
        break;
    }
    case NAT_MEM_H_MM_ALLOCATEIN: {
        UINT32 Size = R3;
        UINT32 P;
        Size = (Size + 0xFu) & ~0xFu;
        if (Size == 0u) { Size = 0x10u; }
        P = g_C13MmPoolBump;
        if (P + Size > C13_MM_POOL_END) {
            Res = 0;
        } else {
            g_C13MmPoolBump = P + Size;
            Res = P;
        }
        if (g_C13MmLogN < 16u) {
            Print (L"C13MM[ALLOC] size=0x%x heap=0x%08x ptr=0x%08x bump=0x%08x lr=0x%08x\n",
                   R3, R4, Res, g_C13MmPoolBump, g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C13MmLogN++;
        }
        break;
    }
    case NAT_MEM_H_MM_ALLOCATECLEARIN: {
        UINT32 Size = R3;
        UINT32 P, I;
        Size = (Size + 0xFu) & ~0xFu;
        if (Size == 0u) { Size = 0x10u; }
        P = g_C13MmPoolBump;
        if (P + Size > C13_MM_POOL_END) {
            Res = 0;
        } else {
            g_C13MmPoolBump = P + Size;
            for (I = 0; I < Size; I += 4u) { CpuWrite32 (P + I, 0u); }
            Res = P;
        }
        if (g_C13MmLogN < 16u) {
            Print (L"C13MM[ALLOC0] size=0x%x heap=0x%08x ptr=0x%08x bump=0x%08x lr=0x%08x\n",
                   R3, R4, Res, g_C13MmPoolBump, g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C13MmLogN++;
        }
        break;
    }
    case NAT_MEM_H_MM_FREE:
        Res = 0;
        if (g_C13MmLogN < 16u) {
            Print (L"C13MM[FREE] ptr=0x%08x heap=0x%08x lr=0x%08x\n",
                   R3, R4, g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C13MmLogN++;
        }
        break;

    /* ---------- QuickDraw rects ---------- */
    case NAT_MEM_H_SETRECT:
        NatRectPut (R3, (INT16)R5, (INT16)R4, (INT16)R7, (INT16)R6);
        Res = 0; break;
    case NAT_MEM_H_INSETRECT: {
        INT16 T, L, B, R;
        NatRectGet (R3, &T, &L, &B, &R);
        L = (INT16)(L + (INT16)R4); R = (INT16)(R - (INT16)R4);
        T = (INT16)(T + (INT16)R5); B = (INT16)(B - (INT16)R5);
        NatRectPut (R3, T, L, B, R);
        Res = 0; break;
    }
    case NAT_MEM_H_OFFSETRECT: {
        INT16 T, L, B, R;
        NatRectGet (R3, &T, &L, &B, &R);
        L = (INT16)(L + (INT16)R4); R = (INT16)(R + (INT16)R4);
        T = (INT16)(T + (INT16)R5); B = (INT16)(B + (INT16)R5);
        NatRectPut (R3, T, L, B, R);
        Res = 0; break;
    }
    case NAT_MEM_H_UNIONRECT: {
        INT16 T1, L1, B1, R1, T2, L2, B2, R2;
        NatRectGet (R3, &T1, &L1, &B1, &R1);
        NatRectGet (R4, &T2, &L2, &B2, &R2);
        if (NatRectEmpty (T1, L1, B1, R1)) { NatRectPut (R5, T2, L2, B2, R2); }
        else if (NatRectEmpty (T2, L2, B2, R2)) { NatRectPut (R5, T1, L1, B1, R1); }
        else {
            INT16 T = T1 < T2 ? T1 : T2, L = L1 < L2 ? L1 : L2;
            INT16 B = B1 > B2 ? B1 : B2, R = R1 > R2 ? R1 : R2;
            NatRectPut (R5, T, L, B, R);
        }
        Res = 0; break;
    }
    case NAT_MEM_H_SECTRECT: {
        INT16 T1, L1, B1, R1, T2, L2, B2, R2, T, L, B, R;
        NatRectGet (R3, &T1, &L1, &B1, &R1);
        NatRectGet (R4, &T2, &L2, &B2, &R2);
        T = T1 > T2 ? T1 : T2; L = L1 > L2 ? L1 : L2;
        B = B1 < B2 ? B1 : B2; R = R1 < R2 ? R1 : R2;
        NatRectPut (R5, T, L, B, R);
        Res = NatRectEmpty (T, L, B, R) ? 0u : 1u;
        break;
    }
    case NAT_MEM_H_EQUALRECT: {
        INT16 T1, L1, B1, R1, T2, L2, B2, R2;
        NatRectGet (R3, &T1, &L1, &B1, &R1);
        NatRectGet (R4, &T2, &L2, &B2, &R2);
        Res = (T1 == T2 && L1 == L2 && B1 == B2 && R1 == R2) ? 1u : 0u;
        break;
    }
    case NAT_MEM_H_EMPTYRECT: {
        INT16 T, L, B, R;
        NatRectGet (R3, &T, &L, &B, &R);
        Res = NatRectEmpty (T, L, B, R) ? 1u : 0u;
        break;
    }
    case NAT_MEM_H_SETORIGIN:
        NatQdOriginH = R3 & 0xFFFFu;
        NatQdOriginV = R4 & 0xFFFFu;
        Res = 0; break;
    case NAT_MEM_H_GETPORT:
        if (R3 != 0) { CpuWrite32 (R3, CpuRead32 (0x0000B9CAu)); }
        Res = 0; break;
    case NAT_MEM_H_SETPORT:
        CpuWrite32 (0x0000B9CAu, R3);
        Res = 0; break;
    case NAT_MEM_H_GETPATTERN: {
        /* CFM: GetPattern(patID=r3) returns PatHandle in r3.
           Return a stable 8-byte pattern handle; black for common IDs. */
        static UINT32 PatHnd = 0;
        static UINT32 PatData[16];
        UINT32 PatId = R3 & 0xFFFFu;
        UINT32 Idx = PatId & 0x0Fu;
        if (PatHnd == 0) {
            UINT32 I;
            PatHnd = NatMemNewHandle (128u, TRUE);
            for (I = 0; I < 16u; I++) {
                UINT32 H = NatMemNewHandle (8u, TRUE);
                UINT32 D = NatMemRead32 (H);
                UINT32 B;
                PatData[I] = H;
                for (B = 0; B < 8u; B++) { NatMemWrite8 (D + B, 0xFFu); } /* default black */
                if (H != 0 && PatHnd != 0) { CpuWrite32 (NatMemRead32 (PatHnd) + I * 4u, H); }
            }
        }
        Res = PatData[Idx];
        (void)R4;
        break;
    }
    case NAT_MEM_H_FRAMERECT: {
        INT16 T, L, B, Rr;
        if (R3 == 0) { Res = 0; break; }
        NatRectGet (R3, &T, &L, &B, &Rr);
        if (g_C10QdPixN < 16u) {
            Print(L"C10QDPIX[%u] op=FrameRect t=%d l=%d b=%d r=%d lr=0x%08x\n",
                  g_C10QdPixN, (INT32)T, (INT32)L, (INT32)B, (INT32)Rr,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C10QdPixN++;
        }
        if (C13LrInFinder() && g_C13TraceN < 32u) {
            Print(L"C13QDPIX[%u] op=FrameRect lr=0x%08x t=%d l=%d b=%d r=%d\n",
                  (UINT64)g_C13TraceN, g_PpcContext.Lr & 0xFFFFFFFFu,
                  (INT32)T, (INT32)L, (INT32)B, (INT32)Rr);
            g_C13TraceN++;
        }
        if (!NatRectEmpty (T, L, B, Rr)) {
            /* H-C510: removed hardcoded black host-painted placeholder. */
        }
        Res = 0; break;
    }
    case NAT_MEM_H_FILLRGN: {
        INT16 T, L, B, Rr;
        UINT32 Pix = 0;
        if (R3 == 0) { Res = 0; break; }
        NatRectGet (R3 + NAT_RGN_BBOX, &T, &L, &B, &Rr);
        if (!NatRectEmpty (T, L, B, Rr)) {
            INT32 Wd = (INT32)Rr - (INT32)L;
            INT32 Ht = (INT32)B - (INT32)T;
            Pix = (Wd > 0 && Ht > 0) ? (UINT32)(Wd * Ht) : 0u;
        }
        if (g_C10QdPixN < 16u) {
            Print(L"C10QDPIX[%u] op=FillRgn t=%d l=%d b=%d r=%d pix=%u pat=0x%08x lr=0x%08x\n",
                  g_C10QdPixN, (INT32)T, (INT32)L, (INT32)B, (INT32)Rr, Pix, R4,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C10QdPixN++;
        }
        if (C13LrInFinder() && g_C13TraceN < 32u) {
            Print(L"C13QDPIX[%u] op=FillRgn lr=0x%08x t=%d l=%d b=%d r=%d pix=%u\n",
                  (UINT64)g_C13TraceN, g_PpcContext.Lr & 0xFFFFFFFFu,
                  (INT32)T, (INT32)L, (INT32)B, (INT32)Rr, Pix);
            g_C13TraceN++;
        }
        /* H-C510: removed hardcoded black host-painted placeholder. */
        Res = 0; break;
    }

    /* ---------- QuickDraw regions (bbox-level model) ---------- */
    case NAT_MEM_H_NEWRGN:         Res = NatMemNewRgn (); break;
    case NAT_MEM_H_DISPOSERGN:     Res = 0; break;
    case NAT_MEM_H_SETRECTRGN:
        if (R3 != 0) {
            NatRectPut (R3 + NAT_RGN_BBOX, (INT16)R5, (INT16)R4, (INT16)R7, (INT16)R6);
        }
        Res = 0; break;
    case NAT_MEM_H_RECTRGN:
        if (R3 != 0) {
            /* C10 H-C460: RectRgn(rgn, rectPtr) - bbox from rect at R4. */
            INT16 T=0,L=0,B=0,Rr=0;
            if (R4 != 0) { NatRectGet (R4, &T, &L, &B, &Rr); }
            if (g_C10QdPixN < 16u) {
                Print(L"C10RGN[rect] rgn=0x%08x rect=0x%08x t=%d l=%d b=%d r=%d lr=0x%08x\n",
                      R3, R4, (INT32)T, (INT32)L, (INT32)B, (INT32)Rr,
                      g_PpcContext.Lr & 0xFFFFFFFFu);
            }
            NatRectPut (R3 + NAT_RGN_BBOX, T, L, B, Rr);
        }
        Res = 0; break;
    case NAT_MEM_H_SETEMPTYRGN:
        if (R3 != 0) { NatRectPut (R3 + NAT_RGN_BBOX, 0, 0, 0, 0); }
        Res = 0; break;
    case NAT_MEM_H_EMPTYRGN: {
        INT16 T, L, B, R;
        if (R3 == 0) { Res = 1; break; }
        NatRectGet (R3 + NAT_RGN_BBOX, &T, &L, &B, &R);
        Res = NatRectEmpty (T, L, B, R) ? 1u : 0u;
        break;
    }
    case NAT_MEM_H_PTINRGN: {
        INT16 T, L, B, R;
        INT16 PH, PV;
        if (R3 == 0) { Res = 0; break; }
        PH = (INT16)NatMemRead16 (R4);
        PV = (INT16)NatMemRead16 (R4 + 2);
        NatRectGet (R3 + NAT_RGN_BBOX, &T, &L, &B, &R);
        Res = (PV >= T && PV < B && PH >= L && PH < R) ? 1u : 0u;
        break;
    }
    case NAT_MEM_H_RECTINRGN: {
        INT16 rT, rL, rB, rR, T, L, B, R;
        if (R3 == 0) { Res = 0; break; }
        NatRectGet (R4, &rT, &rL, &rB, &rR);
        NatRectGet (R3 + NAT_RGN_BBOX, &T, &L, &B, &R);
        Res = (rT < B && rB > T && rL < R && rR > L) ? 1u : 0u;
        break;
    }
    case NAT_MEM_H_COPYRGN:
        if (R3 != 0 && R4 != 0) { PpcCopyGuestMemory (R4 + NAT_RGN_BBOX, R3 + NAT_RGN_BBOX, 8u); }
        Res = 0; break;
    case NAT_MEM_H_UNIONRGN: {
        INT16 AT, AL, AB, AR, BT, BL, BB, BR;
        UINT32 Dst = (R5 != 0) ? R5 : R3; /* 3-arg form: (srcA,srcB,dst) */
        if (R3 == 0 || R4 == 0 || Dst == 0) { Res = 0; break; }
        NatRectGet (R3 + NAT_RGN_BBOX, &AT, &AL, &AB, &AR);
        NatRectGet (R4 + NAT_RGN_BBOX, &BT, &BL, &BB, &BR);
        if (NatRectEmpty (AT, AL, AB, AR)) { NatRectPut (Dst + NAT_RGN_BBOX, BT, BL, BB, BR); }
        else if (NatRectEmpty (BT, BL, BB, BR)) { NatRectPut (Dst + NAT_RGN_BBOX, AT, AL, AB, AR); }
        else {
            NatRectPut (Dst + NAT_RGN_BBOX,
                        AT < BT ? AT : BT, AL < BL ? AL : BL,
                        AB > BB ? AB : BB, AR > BR ? AR : BR);
        }
        Res = 0; break;
    }
    case NAT_MEM_H_SECTRGN: {
        INT16 AT, AL, AB, AR, BT, BL, BB, BR;
        if (R3 == 0 || R4 == 0 || R5 == 0) { Res = 0; break; }
        NatRectGet (R3 + NAT_RGN_BBOX, &AT, &AL, &AB, &AR);
        NatRectGet (R4 + NAT_RGN_BBOX, &BT, &BL, &BB, &BR);
        NatRectPut (R5 + NAT_RGN_BBOX,
                    AT > BT ? AT : BT, AL > BL ? AL : BL,
                    AB < BB ? AB : BB, AR < BR ? AR : BR);
        Res = 0; break;
    }
    case NAT_MEM_H_DIFFRGN:
        if (R3 != 0 && R4 != 0 && R5 != 0) {
            PpcCopyGuestMemory (R5 + NAT_RGN_BBOX, R3 + NAT_RGN_BBOX, 8u);
        }
        Res = 0; break;
    case NAT_MEM_H_OFFSETRGN:
    case NAT_MEM_H_INSETRGN: {
        INT16 T, L, B, R;
        if (R3 == 0) { Res = 0; break; }
        NatRectGet (R3 + NAT_RGN_BBOX, &T, &L, &B, &R);
        L = (INT16)(L + (INT16)R4);
        R = (H == NAT_MEM_H_OFFSETRGN) ? (INT16)(R + (INT16)R4) : (INT16)(R - (INT16)R4);
        T = (INT16)(T + (INT16)R5);
        B = (H == NAT_MEM_H_OFFSETRGN) ? (INT16)(B + (INT16)R5) : (INT16)(B - (INT16)R5);
        NatRectPut (R3 + NAT_RGN_BBOX, T, L, B, R);
        Res = 0; break;
    }
    case NAT_MEM_H_EQUALRGN: {
        INT16 T1, L1, B1, R1, T2, L2, B2, R2;
        if (R3 == 0 || R4 == 0) { Res = 0; break; }
        NatRectGet (R3 + NAT_RGN_BBOX, &T1, &L1, &B1, &R1);
        NatRectGet (R4 + NAT_RGN_BBOX, &T2, &L2, &B2, &R2);
        Res = (T1 == T2 && L1 == L2 && B1 == B2 && R1 == R2) ? 1u : 0u;
        break;
    }

    /* ---------- Resource Manager (backed by the staged System rsrc fork) ---------- */
    case NAT_MEM_H_RES_CUR:        Res = PpcResForkCurRef () & 0xFFFFu; break;
    case NAT_MEM_H_RES_USE:        PpcResForkUseRef (R3); Res = 0; break;
    case NAT_MEM_H_RES_GET1:
    case NAT_MEM_H_RES_GET: {
        /* GetResource/Get1Resource(type=R3, id=(INT16)R4). Return a real
           resource handle when present, resNotFound otherwise. */
        PPC_RESOURCE Rsc;
        UINT32 Type = R3;
        INT16  Id   = (INT16)(R4 & 0xFFFFu);
        BOOLEAN HitSys = FALSE;
        BOOLEAN HitFinder = FALSE;
        BOOLEAN Hit = PpcResForkGetLogged (Type, Id, &Rsc, &HitSys, &HitFinder);
        NatResC14Log ("GetResource", Type, Id, Hit, HitSys, HitFinder);
        if (Hit) {
            UINT32 Hnd = NatMemNewHandle (Rsc.Size ? Rsc.Size : 1u, FALSE);
            if (Hnd == 0) {
                NatResErrVal = 0xFFFFFF40u;      /* memFullErr */
                CpuWrite16(0x00000A60u, 0xFF94u); /* memFullErr */
                Res = 0;
            } else {
                UINT32 Data = NatMemRead32 (Hnd);
                UINT32 I;
                for (I = 0; I < Rsc.Size; I++) {
                    NatMemWrite8 (Data + I, Rsc.Data[I]);
                }
                NatResErrVal = 0;
                CpuWrite16(0x00000A60u, 0x0000u); /* noErr */
                Res = Hnd;
            }
        } else {
            NatResErrVal = 0xFFFFFF40u;          /* resNotFound */
            CpuWrite16(0x00000A60u, 0xFF40u);     /* resNotFound */
            Res = 0;
        }
        break;
    }
    case NAT_MEM_H_RES_GET_UPP: {
        PPC_RESOURCE Rsc;
        UINT32 Type = R5;
        INT16 Id = (INT16)(R6 & 0xFFFFu);
        UINT32 Hnd = 0;
        BOOLEAN Found = FALSE;
        BOOLEAN HitSys = FALSE;
        BOOLEAN HitFinder = FALSE;
        if (g_C9NrcEnum == 0u && Type == 0x6E726374u) {
            UINT32 Count = 0;
            g_C9NrcEnum = 1u;
            for (UINT32 I = 0; I < 64u; I++) {
                PPC_RESOURCE Other;
                if (!PpcResForkGetIndex (Type, (UINT16)I, &Other)) {
                    break;
                }
                Print(L"C9NRCID[%u] id=0x%04x size=%u\n", I,
                      (UINT16)Other.Id, Other.Size);
                Count++;
            }
            Print(L"C9NRCID type=0x%08x count=%u requested=0x%04x "
                  L"ref=0x%04x\n",
                  Type, Count, (UINT16)Id,
                  PpcResForkCurRef() & 0xFFFFu);
        }
        Found = PpcResForkGetLogged (Type, Id, &Rsc, &HitSys, &HitFinder);
        NatResC14Log ("GetResourceUPP", Type, Id, Found, HitSys, HitFinder);
        if (Found) {
            Hnd = NatMemNewHandle (Rsc.Size ? Rsc.Size : 1u, FALSE);
            if (Hnd != 0) {
                UINT32 Data = NatMemRead32 (Hnd);
                UINT32 I;
                for (I = 0; I < Rsc.Size; I++) {
                    NatMemWrite8 (Data + I, Rsc.Data[I]);
                }
                NatResErrVal = 0;
            } else {
                NatResErrVal = 0xFFFFFF40u;
            }
        } else {
            NatResErrVal = 0xFFFFFF40u;
        }
        if (g_C9ResUpp == 0u) {
            g_C9ResUpp = 1u;
            g_C9ResSeen = 1u;
            Print(L"C9RESUPP type=0x%08x id=0x%04x handle=0x%08x "
                  L"size=%u err=0x%08x\n",
                  Type, (UINT16)Id, Hnd, Hnd != 0u ? Rsc.Size : 0u,
                  NatResErrVal);
        }
        if (g_C9ResGetN < 64u) {
            UINT32 N = g_C9ResGetN++;
            Print(L"C9RESGET[%u] type=0x%08x id=0x%04x found=%u "
                  L"handle=0x%08x size=%u err=0x%08x r3=0x%08x r4=0x%08x "
                  L"lr=0x%08x\n",
                  N, Type, (UINT16)Id, Found ? 1u : 0u, Hnd,
                  Found ? Rsc.Size : 0u, NatResErrVal,
                  R3, R4, g_PpcContext.Lr & 0xFFFFFFFFu);
        }
        Res = Hnd;
        break;
    }
    case NAT_MEM_H_RES_GETSTR: {
        /* GetIndString(Str255 theString=R3, short strListID=R4,
           short index=R5): the index-th Pascal string of the 'STR#' resource
           with id strListID (1-based). */
        PPC_RESOURCE Rsc;
        if (R3 != 0) {
            UINT16 Idx = (UINT16)R5;
            BOOLEAN HitSys = FALSE;
            BOOLEAN HitFinder = FALSE;
            BOOLEAN Hit = PpcResForkGetLogged (0x53545223u /* 'STR#' */, (INT16)(R4 & 0xFFFFu),
                                               &Rsc, &HitSys, &HitFinder);
            NatResC14Log ("GetIndString", 0x53545223u, (INT16)(R4 & 0xFFFFu),
                          Hit, HitSys, HitFinder);
            if (Hit &&
                Rsc.Size >= 2u && Idx >= 1u) {
                UINT16 N   = (UINT16)(((UINT16)Rsc.Data[0] << 8) | Rsc.Data[1]);
                UINT32 Off = 2u;
                UINT16 K;
                BOOLEAN Ok = FALSE;
                for (K = 0; K < N && Off < Rsc.Size; K++) {
                    UINT8 L = Rsc.Data[Off];
                    if ((UINT16)(K + 1u) == Idx) {
                        UINT8 J;
                        NatMemWrite8 (R3, L);
                        for (J = 0; J < L; J++) {
                            if (Off + 1u + J < Rsc.Size) {
                                NatMemWrite8 (R3 + 1u + J, Rsc.Data[Off + 1u + J]);
                            }
                        }
                        Ok = TRUE;
                        break;
                    }
                    Off += 1u + (UINT32)L;
                }
                if (!Ok) { NatMemWrite8 (R3, 0u); }
            } else {
                NatMemWrite8 (R3, 0u);
            }
        }
        Res = 0;
        break;
    }
    case NAT_MEM_H_RES_ERROR:      Res = NatResErrVal; break;
    case NAT_MEM_H_RES_RELEASE:    Res = 0; break;
    case NAT_MEM_H_RES_UPDATE:     Res = 0; break;
    case NAT_MEM_H_RES_ADD:        Res = 0; break;
    case NAT_MEM_H_RES_CHANGED:    Res = 0; break;
    case NAT_MEM_H_RES_DETACH:     Res = 0; break;

    /* ---------- Menu Manager (diagnostic: log what the guest builds) ---------- */
    case NAT_MEM_H_MENU_NEW: {
        INT16 MenuId = (INT16)(R3 & 0xFFFFu);
        UINT8 TL = 0u;
        UINT32 Hnd = 0u;
        UINT32 Data = 0u;
        CHAR8 T[64];
        UINT8 Ti;
        if (R4 != 0u && R4 <= 0xFFFFFFC0u) {
            UINT32 W0 = 0u;
            if (C14SafeRead32 (R4, &W0)) {
                TL = (UINT8)((W0 >> 24) & 0xFFu);
            }
        }
        if (TL > 63u) { TL = 63u; }
        for (Ti = 0; Ti < TL; Ti++) {
            UINT32 W = 0u;
            UINT32 A = R4 + 1u + Ti;
            UINT8 C = 0u;
            if (C14SafeRead32 (A & ~3u, &W)) {
                C = (UINT8)((W >> ((3u - (A & 3u)) * 8u)) & 0xFFu);
            }
            T[Ti] = (C >= 0x20u && C < 0x7Fu) ? (CHAR8)C : '?';
        }
        T[TL] = '\0';
        Hnd = NatMemNewHandle (32u + (UINT32)TL, TRUE);
        if (Hnd != 0u) {
            Data = NatMemRead32 (Hnd);
            if (Data != 0u) {
                CpuWrite16 (Data + 0u, (UINT16)MenuId);
                CpuWrite32 (Data + 10u, 0xFFFFFFFFu);
                NatMemWrite8 (Data + 14u, TL);
                for (Ti = 0; Ti < TL; Ti++) {
                    NatMemWrite8 (Data + 15u + Ti, NatMemRead8 (R4 + 1u + Ti));
                }
                NatMemWrite8 (Data + 15u + TL, 0u);
            }
        }
        if (g_C15NewMenuN < 16u) {
            Print(L"C15NEWMENU[%u] id=%d title=\"%a\" hnd=0x%08x lr=0x%08x\n",
                  g_C15NewMenuN, (INT32)MenuId, T, Hnd,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
        }
        g_C15NewMenuN++;
        Res = Hnd;
        break;
    }
    case NAT_MEM_H_MENU_INSERT: {
        UINT32 Data = (R3 != 0) ? NatMemRead32 (R3) : 0u;
        UINT16 MenuId = (Data != 0) ? NatMemRead16 (Data + 0u) : 0u;
        INT16 BeforeId = (INT16)(R4 & 0xFFFFu);
        UINT8  TL = (Data != 0) ? NatMemRead8 (Data + 14u) : 0u;
        CHAR8  T[64];
        UINT8  Ti;
        if (TL > 63u) { TL = 63u; }
        for (Ti = 0; Ti < TL; Ti++) { T[Ti] = (CHAR8)NatMemRead8 (Data + 15u + Ti); }
        T[TL] = 0;
        Print (L"  MENU: InsertMenu hnd=%08x id=%d beforeID=%d title=\"%a\"\n",
               R3, (INT32)(INT16)MenuId, (INT32)BeforeId, T);
        Res = 0;
        break;
    }
    case NAT_MEM_H_MENU_APPENDRES: {
        UINT32 Data = (R3 != 0) ? NatMemRead32 (R3) : 0u;
        UINT16 MenuId = (Data != 0) ? NatMemRead16 (Data + 0u) : 0u;
        Print (L"  MENU: AppendResMenu hnd=%08x id=%d type=%c%c%c%c\n",
               R3, (INT32)(INT16)MenuId,
               (char)((R4 >> 24) & 0xFFu), (char)((R4 >> 16) & 0xFFu),
               (char)((R4 >> 8) & 0xFFu), (char)(R4 & 0xFFu));
        Res = 0;
        break;
    }
    case NAT_MEM_H_MENU_GET:
        Print (L"  MENU: GetMenu id=%d\n", (INT32)(INT16)(R3 & 0xFFFFu));
        Res = 0;
        break;
    case NAT_MEM_H_MENU_GETITEMTEXT:
        Print (L"  MENU: GetMenuItemText menu=%08x item=%d\n",
               R3, (INT32)(INT16)(R4 & 0xFFFFu));
        if (R5 != 0) { NatMemWrite8 (R5, 0u); }
        Res = 0;
        break;
    case NAT_MEM_H_MENU_SETITEMTEXT: Res = 0; break;
    case NAT_MEM_H_MENU_SELECT:    Res = 0; break;
    case NAT_MEM_H_MENU_KEY:       Res = 0; break;
    case NAT_MEM_H_MENU_DRAWBAR:
        if (g_MenuDrawLog < 8u) {
            g_MenuDrawLog++;
            Print (L"  MENU: DrawMenuBar called (PC=%08x)\n",
                   g_PpcContext.Pc & 0xFFFFFFFF);
        }
        Res = 0;
        break;

    /* ---------- Process / Event / AppleEvents ---------- */
    case NAT_MEM_H_GETNEWDLG:
        if (g_C9NewDlgPtr == 0u) {
            g_C9NewDlgPtr = NatMemNewBlock (0x200u, TRUE);
            /* Seed port/window-ish fields read by BeginUpdate/dispatch code. */
            NatMemWrite32 (g_C9NewDlgPtr + 0x18u, g_C9NewDlgPtr);
        }
        Print(L"C9NEWDLG ptr=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x lr=0x%08x\n",
              g_C9NewDlgPtr, R3, R4, R5, g_PpcContext.Lr & 0xFFFFFFFFu);
        if (g_C9NewDlgPtr == 0x00B00068u && g_C10UpdateQueued == 0u) {
            g_C10UpdateQueued = 1u;
            /* C11: seed FIFO with updateEvt then one mouseDown in drawn rect. */
            C11EvtEnqueue (6u, g_C9NewDlgPtr, 10, 100);  /* updateEvt */
            C11EvtEnqueue (1u, 0u, 10, 100);            /* mouseDown */
            Print(L"C11EVQ seed update+mouseDown dlg=0x%08x\n", g_C9NewDlgPtr);
        }
        Res = g_C9NewDlgPtr;
        break;
    case NAT_MEM_H_WNEXT: {
        UINT32 I;
        if (g_C9WNHLog < 8u) {
            g_C9WNHLog++;
            Print(L"C9WNH[%u] r3=0x%08x r4=0x%08x r5=0x%08x r6=0x%08x "
                  L"r7=0x%08x\n",
                  g_C9WNHLog - 1u, R3, R4, R5, R6, R7);
        }
        if (R6 != 0) { for (I = 0; I < 16u; I++) { NatMemWrite8 (R6 + I, 0u); } }
        /* H-C507: respect Classic Mac OS eventMask (R5) so early startup
           WNE(0x8100) does not swallow queued updateEvt (bit 6 = 0x0040)
           meant for Finder's main loop WNE(0xFBFF). */
        if (g_C11EvtCount != 0u && R6 != 0 &&
            (R5 == 0u || ((R5 & (1u << g_C11EvtWhat[g_C11EvtHead])) != 0u))) {
            UINT16 What = g_C11EvtWhat[g_C11EvtHead];
            UINT32 Msg = g_C11EvtMsg[g_C11EvtHead];
            UINT16 V = g_C11EvtV[g_C11EvtHead];
            UINT16 Hh = g_C11EvtH[g_C11EvtHead];
            g_C11EvtHead = (g_C11EvtHead + 1u) % C11_EVT_Q_MAX;
            g_C11EvtCount--;
            NatMemWrite16 (R6 + 0u, What);
            NatMemWrite32 (R6 + 2u, Msg);
            NatMemWrite32 (R6 + 6u, 0u);                 /* when */
            NatMemWrite16 (R6 + 10u, V);                 /* where.v */
            NatMemWrite16 (R6 + 12u, Hh);                /* where.h */
            NatMemWrite16 (R6 + 14u, 0u);                /* modifiers */
            g_C10UpdateInjected = 1u; /* keep C10 marker semantics */
            if (g_C11EvtLogN < 8u) {
                Print(L"C11EVT[%u] what=%u msg=0x%08x v=%u h=%u lr=0x%08x\n",
                      g_C11EvtLogN, (UINT32)What, Msg, (UINT32)V, (UINT32)Hh,
                      g_PpcContext.Lr & 0xFFFFFFFFu);
                if (What == 6u) {
                    Print(L"C10UPDINJ[0] evt=0x%08x msg=0x%08x lr=0x%08x\n",
                          R6, Msg, g_PpcContext.Lr & 0xFFFFFFFFu);
                }
                g_C11EvtLogN++;
            }
            Res = 1u;
            break;
        }
        Res = 0;
        break;
    }
    case NAT_MEM_H_GETCURPROC:
    case NAT_MEM_H_GETFRONTPROC:
        if (R3 != 0) { NatMemWrite32 (R3, 0u); NatMemWrite32 (R3 + 4u, 2u); }
        Res = 0; break;
    case NAT_MEM_H_SAMEPROC:
        if (R5 != 0) { NatMemWrite16 (R5, 1u); }
        Res = 0; break;
    case NAT_MEM_H_GETNEXTPROC: {
        UINT32 Hi = 0u, Lo = 0u;
        if (R3 != 0u && R3 <= 0xFFFFFFF7u) {
            (VOID)C14SafeRead32 (R3, &Hi);
            (VOID)C14SafeRead32 (R3 + 4u, &Lo);
            if (Hi == 0u && Lo == 0u) {
                /* kNoProcess -> return Finder's own PSN (0, 2) */
                NatMemWrite32 (R3, 0u);
                NatMemWrite32 (R3 + 4u, 2u);
                Res = 0u;
            } else {
                Res = 0xFFFFFDA8u; /* procNotFound (-600) */
            }
        } else {
            Res = 0xFFFFFDA8u; /* procNotFound (-600) */
        }
        if (g_C14GnpN < 8u) {
            Print(L"C14GNP[%u] in=(%u,%u) -> 0x%08x lr=0x%08x\n",
                  g_C14GnpN, Hi, Lo, Res, g_PpcContext.Lr & 0xFFFFFFFFu);
        }
        g_C14GnpN++;
        break;
    }
    case NAT_MEM_H_NEWROUTINEDESC:
        /* NewRoutineDescriptor(proc=R3, procInfo=R4, isa=R5). Build a real
           RoutineDescriptor in guest memory and return its address (the UPP
           the caller stores and later passes to CallUniversalProc). ISA:
           0 = 68K, 1 = PowerPC. Respect the caller's ISA (no defaulting). */
        Res = NatMemMakeRoutineDesc (R3, R4, (UINT8)(R5 & 0xFFu));
        break;
    case NAT_MEM_H_CALLUNIVPROC: {
        if (g_C9ResUpp != 0u && R3 == 0u && g_C9NullCupN < C9NULLCUP_MAX) {
            UINT32 Pc = g_PpcContext.Pc & 0xFFFFFFFFu;
            UINT32 Lr = g_PpcContext.Lr & 0xFFFFFFFFu;
            BOOLEAN Seen = FALSE;
            for (UINT32 I = 0; I < g_C9NullCupN; I++) {
                if (g_C9NullCupPc[I] == Pc && g_C9NullCupInfo[I] == R4 &&
                    g_C9NullCupR5[I] == R5 && g_C9NullCupR6[I] == R6 &&
                    g_C9NullCupLr[I] == Lr) {
                    Seen = TRUE;
                    break;
                }
            }
            if (!Seen) {
                UINT32 N = g_C9NullCupN++;
                g_C9NullCupPc[N] = Pc;
                g_C9NullCupInfo[N] = R4;
                g_C9NullCupR5[N] = R5;
                g_C9NullCupR6[N] = R6;
                g_C9NullCupLr[N] = Lr;
                Print(L"C9NULLCUP[%u] pc=0x%08x info=0x%08x r5=0x%08x "
                      L"r6=0x%08x lr=0x%08x\n", N, Pc, R4, R5, R6, Lr);
            }
        }
        if (R3 == 0u) {
            Res = 0;
            break;
        }
        if (g_C9WNHLog != 0u && g_C10CupN < C10CUP_MAX) {
            UINT32 Pc = g_PpcContext.Pc & 0xFFFFFFFFu;
            UINT32 Lr = g_PpcContext.Lr & 0xFFFFFFFFu;
            UINT32 Base = R3 & ~1u;
            BOOLEAN IsDesc = (NatMemRead16 (Base) == 0xAAFEu);
            UINT32 Isa = IsDesc ? (UINT32)NatMemRead8 (Base + 17u) : 1u;
            UINT32 CodePtr = IsDesc ? NatMemRead32 (Base + 20u) : Base;
            UINT32 TocPtr = 0u;
            const char *StubName = "-";
            if (Isa == 1u) {
                UINT32 T = NatMemRead32 (CodePtr + 4u);
                if (T >= 0x00040000u && T < 0x01000000u) { TocPtr = T; }
            }
            if (CodePtr >= NAT_MEM_STUB_CODE &&
                CodePtr < NAT_MEM_STUB_CODE + NAT_MEM_MAXSTUB * 4u) {
                UINT32 Si = (CodePtr - NAT_MEM_STUB_CODE) / 4u;
                if (Si < NatMemStubCount && NatMemStubName[Si] != NULL) { StubName = NatMemStubName[Si]; }
            }
            Print(L"C10CUP[%u] upp=0x%08x desc=%u isa=%u code=0x%08x toc=0x%08x "
                  L"info=0x%08x r5=0x%08x r6=0x%08x r7=0x%08x lr=0x%08x pc=0x%08x name=%a\n",
                  g_C10CupN, R3, IsDesc ? 1u : 0u, Isa, CodePtr, TocPtr, R4, R5, R6, R7, Lr, Pc, StubName);
            g_C10CupN++;
        }
        /* UniversalProcPtr in R3, ProcInfoType in R4. Faithful Mixed-Mode
           dispatch: a UPP is either a RoutineDescriptor (goMixedModeTrap
           0xAAFE at base+0) or a plain procedure / native TVector {entry,toc}.
           For PowerPC routines, jump to procDescriptor (or TVector entry) with
           the matching TOC in r2. */
        if (g_LowGlobDumped == 0) {
            g_LowGlobDumped = 1;
            {
                UINT32 a;
                Print(L"  LOWGLOB-DUMP [540-5C0]:\n");
                for (a = 0x00000540u; a < 0x000005C0u; a += 4) {
                    UINT32 v = CpuRead32(a);
                    Print(L"    %08x: %08x\n", a, v);
                }
                Print(L"  LOWGLOB-DUMP [F80-1000]:\n");
                for (a = 0x00000F80u; a < 0x00001000u; a += 4) {
                    UINT32 v = CpuRead32(a);
                    Print(L"    %08x: %08x\n", a, v);
                }
            }
        }
        UINT32 Up      = R3;
        UINT32 Base    = Up & ~1u;
        BOOLEAN IsDesc = (NatMemRead16 (Base) == 0xAAFEu);
        UINT32 CodePtr, TocPtr = 0u, Isa = 1u;
        if (IsDesc) {
            CodePtr = NatMemRead32 (Base + 20u);   /* procDescriptor */
            Isa     = NatMemRead8  (Base + 17u);   /* ISA: 0=68K, 1=PPC */
            if (Isa == 1u) {
                /* procDescriptor may be a native TVector {entry,toc}. */
                TocPtr = NatMemRead32 (CodePtr + 4u);
                if (!(CodePtr >= 0x00040000u && CodePtr < 0x01000000u &&
                      (CodePtr & 3u) == 0u)) {
                    TocPtr = 0u;   /* not a TVector; treat as a raw entry */
                }
            }
        } else {
            CodePtr = Base;                        /* plain proc / TVector */
            TocPtr  = NatMemRead32 (Base + 4u);    /* {entry,toc} second word */
            if (!(TocPtr >= 0x00040000u && TocPtr < 0x01000000u)) { TocPtr = 0u; }
        }
        if (g_NatCupN < 64u) {
            UINT32 Ci, Seen = 0;
            for (Ci = 0; Ci < g_NatCupN; Ci++) {
                if (g_NatCupPtrs[Ci] == R3) { Seen = 1; break; }
            }
            if (!Seen) {
                g_NatCupPtrs[g_NatCupN++] = R3;
                Print(L"  CUP ptr=0x%08x(info%08x) desc=%u isa=%u code=0x%08x toc=0x%08x LR=0x%08x\n",
                      R3, R4, IsDesc ? 1u : 0u, Isa, CodePtr, TocPtr,
                      g_PpcContext.Lr & 0xFFFFFFFF);
                for (Ci = 0; Ci < 32u; Ci += 8u) {
                    Print(L"    [%08x]=%02x %02x %02x %02x %02x %02x %02x %02x\n",
                          Base + Ci,
                          NatMemRead8(Base + Ci + 0u), NatMemRead8(Base + Ci + 1u),
                          NatMemRead8(Base + Ci + 2u), NatMemRead8(Base + Ci + 3u),
                          NatMemRead8(Base + Ci + 4u), NatMemRead8(Base + Ci + 5u),
                          NatMemRead8(Base + Ci + 6u), NatMemRead8(Base + Ci + 7u));
                }
                /* One-time dump of the routine's target block (procDescriptor)
                   so an empty / 68K-closure proc is visible. */
                if (IsDesc && CodePtr != 0u) {
                    UINT32 Di;
                    Print(L"    proc@%08x=", CodePtr);
                    for (Di = 0; Di < 48u; Di += 4u) {
                        Print(L"%08x ", NatMemRead32(CodePtr + Di));
                    }
                    Print(L"\n");
                }
            }
        }
        /* A PowerPC routine: dispatch. Accept the fragment code window and the
           host stub arena (native-op thunks live there). 68K routines (isa 0)
           need the DR path and are not handled here. */
        if (Isa == 1u &&
            CodePtr >= 0x00100000u && CodePtr < 0x00800000u && (CodePtr & 3u) == 0u) {
            if (TocPtr != 0u) { g_PpcContext.Gpr[2] = TocPtr; }
            g_PpcContext.Pc = CodePtr;
            return;
        }
        if (Isa == 1u && CodePtr >= NAT_MEM_STUB_CODE &&
            CodePtr < NAT_MEM_STUB_CODE + NAT_MEM_MAXSTUB * 4u) {
            g_PpcContext.Pc = CodePtr;   /* host thunk; step loop dispatches it */
            return;
        }
        /* Dispatch 68K UniversalProc targets (plain pointers in ROM). */
        if (CodePtr >= 0x40800000u && CodePtr < 0x41000000u) {
            {
                UINT32 SavedLr = g_PpcContext.Lr;
                UINT32 SavedCtr = g_PpcContext.Ctr;
                UINT32 SavedR1 = g_PpcContext.Gpr[1];
                UINT32 SavedR2 = g_PpcContext.Gpr[2];
                UINT32 SavedR3 = g_PpcContext.Gpr[3];
                UINT32 SavedR4 = g_PpcContext.Gpr[4];
                UINT32 SavedR5 = g_PpcContext.Gpr[5];
                UINT32 SavedR6 = g_PpcContext.Gpr[6];
                UINT32 SavedR7 = g_PpcContext.Gpr[7];
                UINT32 SavedR11 = g_PpcContext.Gpr[11];
                UINT32 SavedR12 = g_PpcContext.Gpr[12];
                g_LastCupSavedLr = SavedLr;
                g_LastCupSavedCtr = SavedCtr;
                UINT32 StackBackup[256];
                UINT32 i;
                /* Backup PPC stack around current SP */
                for (i = 0; i < 256; i++) {
                    StackBackup[i] = CpuRead32((SavedR1 >= 0x10000) ? (SavedR1 - 0x400 + i*4) : (0x00009000 + i*4));
                }
                Res = NatCupRun68k (CodePtr, R4);
                /* Protect against 68K CUP corrupting PPC LR/CTR/stack state */
                g_PpcContext.Lr = SavedLr;
                g_PpcContext.Ctr = SavedCtr;
                g_PpcContext.Gpr[1] = SavedR1;
                g_PpcContext.Gpr[2] = SavedR2;
                g_PpcContext.Gpr[3] = SavedR3;
                g_PpcContext.Gpr[4] = SavedR4;
                g_PpcContext.Gpr[5] = SavedR5;
                g_PpcContext.Gpr[6] = SavedR6;
                g_PpcContext.Gpr[7] = SavedR7;
                g_PpcContext.Gpr[11] = SavedR11;
                g_PpcContext.Gpr[12] = SavedR12;
                /* Restore stack */
                for (i = 0; i < 256; i++) {
                    CpuWrite32((SavedR1 >= 0x10000) ? (SavedR1 - 0x400 + i*4) : (0x00009000 + i*4), StackBackup[i]);
                }
            }
            break;
        }
        if (Isa == 0u && CodePtr != 0u) {
            UINT32 FirstWord = NatMemRead32 (CodePtr);
            static UINT32 Cup68kCallers[48];
            static UINT32 Cup68kCallerN = 0;
            static UINT32 Cup68kTotal = 0;
            UINT32 Caller = 0u;
            UINT32 Ci;
            Cup68kTotal++;
            Caller = (g_PpcContext.Gpr[1] < 0x10000000u)
                     ? CpuRead32 ((g_PpcContext.Gpr[1] & 0xFFFFFFFFu) + 0xE8u)
                     : 0u;
            for (Ci = 0; Ci < Cup68kCallerN; Ci++) {
                if (Cup68kCallers[Ci] == Caller) { break; }
            }
            if (Ci == Cup68kCallerN && Cup68kCallerN < 48u) {
                Cup68kCallers[Cup68kCallerN++] = Caller;
                Print(L"  CUP68K(isa0)#%u proc=0x%08x info=%08x first=0x%08x "
                      L"LR=0x%08x caller=0x%08x r1=0x%08x\n",
                      Cup68kTotal, CodePtr, R4, FirstWord,
                      g_PpcContext.Lr & 0xFFFFFFFF, Caller,
                      g_PpcContext.Gpr[1] & 0xFFFFFFFF);
            }
            /* If it's in ROM, run it via 68K engine. */
            if (CodePtr >= 0x40800000u && CodePtr < 0x41000000u) {
                {
                        UINT32 SavedLr = g_PpcContext.Lr;
                        UINT32 SavedCtr = g_PpcContext.Ctr;
                        UINT32 SavedR1 = g_PpcContext.Gpr[1];
                        UINT32 SavedR2 = g_PpcContext.Gpr[2];
                        UINT32 SavedR3 = g_PpcContext.Gpr[3];
                        UINT32 SavedR4 = g_PpcContext.Gpr[4];
                        UINT32 SavedR5 = g_PpcContext.Gpr[5];
                        UINT32 SavedR6 = g_PpcContext.Gpr[6];
                        UINT32 SavedR7 = g_PpcContext.Gpr[7];
                        UINT32 SavedR11 = g_PpcContext.Gpr[11];
                        UINT32 SavedR12 = g_PpcContext.Gpr[12];
                        g_LastCupSavedLr = SavedLr;
                        g_LastCupSavedCtr = SavedCtr;
                        UINT32 StackBackup[256];
                        UINT32 i;
                        for (i = 0; i < 256; i++) {
                            StackBackup[i] = CpuRead32((SavedR1 >= 0x10000) ? (SavedR1 - 0x400 + i*4) : (0x00009000 + i*4));
                        }
                        Res = NatCupRun68k (CodePtr, R4);
                        g_PpcContext.Lr = SavedLr;
                        g_PpcContext.Ctr = SavedCtr;
                        g_PpcContext.Gpr[1] = SavedR1;
                        g_PpcContext.Gpr[2] = SavedR2;
                        g_PpcContext.Gpr[3] = SavedR3;
                        g_PpcContext.Gpr[4] = SavedR4;
                        g_PpcContext.Gpr[5] = SavedR5;
                        g_PpcContext.Gpr[6] = SavedR6;
                        g_PpcContext.Gpr[7] = SavedR7;
                        g_PpcContext.Gpr[11] = SavedR11;
                        g_PpcContext.Gpr[12] = SavedR12;
                        for (i = 0; i < 256; i++) {
                            CpuWrite32((SavedR1 >= 0x10000) ? (SavedR1 - 0x400 + i*4) : (0x00009000 + i*4), StackBackup[i]);
                        }
                }
                break;
            }
            Res = 0u;
            break;
        }
        Res = 0;
        break;
    }
    case NAT_MEM_H_AEINSTALL:
        Res = 0; break;
    case NAT_MEM_H_FINDWINDOW: {
        /* FindWindow(pt, whichWindowOut) -> part code.
           Point is (v,h) in R3 (classic Point packed) or separate; classic
           Toolbox passes Point as 32-bit (v<<16|h) in R3. */
        INT16 PtV = (INT16)((R3 >> 16) & 0xFFFFu);
        INT16 PtH = (INT16)(R3 & 0xFFFFu);
        INT16 Part = 0; /* inDesk */
        UINT32 Win = 0;
        /* C11 scoped: seeded click inside dialog bbox -> inGoAway to test dismiss. */
        if (g_C9NewDlgPtr != 0u && PtV >= 0 && PtV < 151 && PtH >= 87 && PtH < 416) {
            Part = 6; /* inGoAway */
            Win = g_C9NewDlgPtr;
        }
        if (R4 != 0) { CpuWrite32 (R4, Win); }
        if (g_C11FindWinLogN < 12u) {
            Print(L"C11FINDWIN[%u] pt=(%d,%d) part=%d win=0x%08x lr=0x%08x\n",
                  g_C11FindWinLogN, (INT32)PtV, (INT32)PtH, (INT32)Part, Win,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C11FindWinLogN++;
        }
        Res = (UINT32)(UINT16)Part;
        break;
    }
    case NAT_MEM_H_SYSCLICK:
        Print(L"C11SYSCLICK lr=0x%08x r3=0x%08x r4=0x%08x\n", g_PpcContext.Lr & 0xFFFFFFFFu, R3, R4);
        Res = 0; break;
    case NAT_MEM_H_DRAGWINDOW:
        Print(L"C11DRAGWIN lr=0x%08x win=0x%08x\n", g_PpcContext.Lr & 0xFFFFFFFFu, R3);
        Res = 0; break;
    case NAT_MEM_H_TRACKGOAWAY:
        Print(L"C11TRACKGOAWAY lr=0x%08x win=0x%08x pt=0x%08x ret=1\n", g_PpcContext.Lr & 0xFFFFFFFFu, R3, R4);
        Res = 1; break; /* true: mouse released in go-away box */
    case NAT_MEM_H_AEPROCESS:
        Print(L"C11AEPROC lr=0x%08x r3=0x%08x\n", g_PpcContext.Lr & 0xFFFFFFFFu, R3);
        Res = 0; break;

    /* ---------- TextEdit / utility ---------- */
    case NAT_MEM_H_REPLACETEXT:    Res = 0; break;
    case NAT_MEM_H_NEWSTRING: {
        UINT32 Blk, Len, I;
        if (R3 == 0 || R4 == 0) { Res = 0; break; }
        Blk = CpuRead32 (R3);
        Len = NatMemRead8 (R4);
        NatMemWrite8 (Blk, (UINT8)Len);
        for (I = 0; I < Len; I++) { NatMemWrite8 (Blk + 1u + I, NatMemRead8 (R4 + 1u + I)); }
        Res = 0;
        break;
    }

    /* ---------- File / FS (synthetic: report empty volumes/files) ---------- */
    case NAT_MEM_H_FSMKEFSSPEC: {
        UINT32 I;
        if (R6 != 0) { for (I = 0; I < 70u; I++) { NatMemWrite8 (R6 + I, 0u); } }
        Res = 0; break;
    }
    case NAT_MEM_H_FSPGETFINFO: {
        UINT32 I;
        if (R4 != 0) { for (I = 0; I < 16u; I++) { NatMemWrite8 (R4 + I, 0u); } }
        Res = 0; break;
    }
    case NAT_MEM_H_PBGETFCBINFO:   Res = 0; break;

    /* ---------- QuickDraw point transforms ---------- */
    case NAT_MEM_H_GLOBALTOLOCAL:
        if (R3 != 0) {
            INT16 V = (INT16)NatMemRead16 (R3);
            INT16 H = (INT16)NatMemRead16 (R3 + 2u);
            NatMemWrite16 (R3, (UINT16)(V - (INT16)NatQdOriginV));
            NatMemWrite16 (R3 + 2u, (UINT16)(H - (INT16)NatQdOriginH));
        }
        Res = 0; break;
    case NAT_MEM_H_LOCALTOGLOBAL:
        if (R3 != 0) {
            INT16 V = (INT16)NatMemRead16 (R3);
            INT16 H = (INT16)NatMemRead16 (R3 + 2u);
            NatMemWrite16 (R3, (UINT16)(V + (INT16)NatQdOriginV));
            NatMemWrite16 (R3 + 2u, (UINT16)(H + (INT16)NatQdOriginH));
        }
        Res = 0; break;
    case NAT_MEM_H_PTINRECT: {
        INT16 PV, PH, T, L, B, R;
        if (R3 == 0 || R4 == 0) { Res = 0; break; }
        PV = (INT16)NatMemRead16 (R3);
        PH = (INT16)NatMemRead16 (R3 + 2u);
        NatRectGet (R4, &T, &L, &B, &R);
        Res = (PV >= T && PV < B && PH >= L && PH < R) ? 1u : 0u;
        break;
    }
    case NAT_MEM_H_BAL:
        /* Parity with the 0xBA20 catch-all (li r3,0x1000) these imports used
           before; per-name stubs make the CALL log identify the caller. */
        Res = 0x00001000u;
        break;
    case NAT_MEM_H_EXITTOSHELL: {
        /* C12: observe post-dialog ExitToShell boundary. */
        static UINTN s_C12ExitShellN = 0;
        PPC_SYSTEM_FILE FinderFile;
        UINT32 FinderGuest = 0;
        UINT32 FinderSize = 0;
        UINT32 FinderJoy = 0;
        UINT32 FinderW0 = 0;
        UINT32 FinderW1 = 0;
        UINT32 FinderW2 = 0;
        UINT32 FinderEntry = 0;
        UINTN Fi;
        UINTN Seen = 0;
        FinderFile.Type = PPC_SYSTEM_FILE_TYPE_UNKNOWN;
        FinderFile.Loaded = 0;
        FinderFile.FileSize = 0;
        FinderFile.GuestAddress = 0;
        FinderFile.StagedSize = 0;
        FinderFile.HfsId = 0;
        for (Fi = 0; Fi < PPC_MAX_SYSTEM_FILES; Fi++) {
            if (EFI_ERROR(PpcGetSystemFile(Fi, &FinderFile))) {
                break;
            }
            Seen++;
            if (FinderGuest == 0 && FinderFile.Loaded &&
                (FinderFile.Type == PPC_SYSTEM_FILE_TYPE_FINDER ||
                 (FinderFile.Name[0] == L'F' && FinderFile.Name[1] == L'i' && FinderFile.Name[2] == L'n' &&
                  FinderFile.Name[3] == L'd' && FinderFile.Name[4] == L'e' && FinderFile.Name[5] == L'r'))) {
                FinderGuest = (UINT32)FinderFile.GuestAddress;
                FinderSize = (UINT32)FinderFile.FileSize;
                if (FinderGuest != 0 && FinderSize >= 12) {
                    FinderW0 = CpuRead32(FinderGuest);
                    FinderW1 = CpuRead32(FinderGuest + 4u);
                    FinderW2 = CpuRead32(FinderGuest + 8u);
                    FinderJoy = (FinderW0 == 0x4A6F7921u && FinderW1 == 0x70656666u && FinderW2 == 0x70777063u) ? 1u : 0u;
                }
            }
        }
        if (s_C12ExitShellN < 8u) {
            Print(L"C12EXITSHELL[%u] pc=0x%08x lr=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x sp8=0x%08x dlg=0x%08x finder=0x%08x size=0x%x joy=%u files=%u\n",
                  (UINT32)s_C12ExitShellN,
                  g_PpcContext.Pc & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  (g_PpcContext.Gpr[1] != 0) ? CpuRead32((UINT32)g_PpcContext.Gpr[1] + 8u) : 0u,
                  g_C9NewDlgPtr,
                  FinderGuest, FinderSize, FinderJoy, (UINT32)Seen);
            if (FinderGuest != 0 && FinderSize >= 12 && FinderJoy == 0) {
                Print(L"C12FINDERBYTES[%u] finder=0x%08x w0=0x%08x w1=0x%08x w2=0x%08x\n",
                      (UINT32)s_C12ExitShellN, FinderGuest, FinderW0, FinderW1, FinderW2);
            }
        }
        if (g_C9NewDlgPtr != 0 && FinderJoy != 0 && FinderGuest != 0 && FinderSize != 0) {
            FinderEntry = NatCfmInspectFinder(FinderGuest, FinderSize);
            if (FinderEntry != 0 && g_C13JmpN == 0) {
                UINT32 JmpPc;
                UINT32 JmpToc;
                UINT32 JmpLr;
                g_C13JmpN = 1;
                g_PpcContext.Gpr[1] = C13_FINDER_STACK;
                /* Minimal zeroed init-block buffer in mapped Finder region. */
                {
                    UINT32 Z;
                    for (Z = 0; Z < 0x100u; Z += 4u) {
                        CpuWrite32(C13_FINDER_INIT_R3 + Z, 0);
                    }
                }
                g_PpcContext.Gpr[3] = C13_FINDER_INIT_R3;
                if (g_C13FinderInitEntry != 0) {
                    JmpPc = g_C13FinderInitEntry;
                    JmpToc = (g_C13FinderInitToc != 0) ? g_C13FinderInitToc : g_C13FinderToc;
                    JmpLr = C13_INIT_SENTINEL;
                    Print(L"C13INITJMP[0] entry=0x%08x toc=0x%08x r3=0x%08x main=0x%08x\n",
                          JmpPc, JmpToc, (UINT32)g_PpcContext.Gpr[3], g_C13FinderMainEntry);
                } else {
                    JmpPc = g_C13FinderMainEntry;
                    JmpToc = g_C13FinderMainToc;
                    JmpLr = C13_RETURN_SENTINEL;
                    g_C14BsArmed = 1u;
                    C15SeedToolTraps ();
                    Print(L"C13FINDERJMP[0] pc=0x%08x lr=0x%08x r1=0x%08x r2=0x%08x dlg=0x%08x finder=0x%08x size=0x%x\n",
                          JmpPc, JmpLr, C13_FINDER_STACK, JmpToc,
                          g_C9NewDlgPtr, FinderGuest, FinderSize);
                }
                g_PpcContext.Gpr[2] = JmpToc;
                g_PpcContext.Lr = JmpLr;
                g_C13HandoffPc = JmpPc;
                Res = g_PpcContext.Gpr[3];
            }
        }
        s_C12ExitShellN++;
        if (g_C13HandoffPc == 0) {
            Res = 0;
        }
        break;
    }
    default:                       Res = 0; break;
    }
done:
    g_PpcContext.Gpr[3] = Res;
    if (g_C13HandoffPc != 0) {
        g_PpcContext.Pc = g_C13HandoffPc;
        g_C13HandoffPc = 0;
    } else {
        g_PpcContext.Pc = g_PpcContext.Lr & 0xFFFFFFFFu;
    }
}

typedef struct { const char *name; UINT32 addr; } NatCfmExport;

/* Export map built by the last NatCfmLoadSystem (System + ROM fragments).
   Kept so the NATIVE-HANDOFF fragment-0 loader can bind its imports to the
   real cross-fragment providers instead of the 0-returning glue. */
static NatCfmExport *g_NatCfmMap  = NULL;
static UINTN          g_NatCfmMapN = 0;

static UINT32 NatCfmLookup(const NatCfmExport *m, UINTN n, const char *name)
{
    UINTN i;
    if (name == NULL) return 0;
    for (i = 0; i < n; i++) {
        const char *a = m[i].name, *b = name;
        if (a == NULL) continue;
        while (*a && *a == *b) { a++; b++; }
        if (*a == 0 && *b == 0) return m[i].addr;
    }
    return 0;
}

/* Place code in place (file offset) and writable data in the bump region. */
static void NatCfmPlace(PefFragment *f, UINT32 *bump, UINT32 *entryToc)
{
    UINT32 codeCur = 0, dataCur = *bump;
    int i, dataIx = -1;
    for (i = 0; i < f->sectionCount; i++) {
        PefSectionHeader *s = &f->sections[i];
        UINT32 align = (s->alignment <= 15) ? (1u << s->alignment) : 16u;
        if (s->sectionKind == kPefCodeSection || s->sectionKind == kPefExecDataSection) {
            if (codeCur == 0) codeCur = (UINT32)(f->base + (UINT32)s->containerOffset);
            codeCur = (codeCur + align - 1) & ~(align - 1);
            f->secBase[i] = codeCur;
            codeCur += s->totalLength;
        } else if (s->sectionKind != kPefLoaderSection) {
            if (dataIx < 0) dataIx = i;
            dataCur = (dataCur + align - 1) & ~(align - 1);
            f->secBase[i] = dataCur;
            dataCur += s->totalLength;
        } else {
            f->secBase[i] = 0;
        }
    }
    if (f->base == 0x00562D90u && g_C9Frag86N < 4u) {
        Print(L"C9FRAG86H[%u] expfail=%d failout=0x%x failsrc=0x%x\n",
              (UINT64)g_C9Frag86N, (INT32)f->expandFail,
              (UINT32)f->expandFailOut, (UINT32)f->expandFailSrcLen);
        for (i = 0; i < f->sectionCount; i++) {
            PefSectionHeader *s = &f->sections[i];
            Print(L"C9FRAG86[%u.%d] sec=%d kind=%d sb=0x%08x len=0x%x "
                  L"unp=0x%x pkd=0x%x coff=0x%x def=0x%x\n",
                  (UINT64)g_C9Frag86N, i, i, (int)s->sectionKind,
                  f->secBase[i], s->totalLength, s->unpackedLength,
                  s->containerLength, s->containerOffset, s->defaultAddress);
        }
        g_C9Frag86N++;
    }
    *bump = dataCur;
    f->toc = 0;
    if (f->initSection >= 0 && f->initSection < f->sectionCount &&
        f->expanded[f->initSection] != NULL) {
        PefSectionHeader *s = &f->sections[f->initSection];
        UINT32 raw = PeiBe32((const UINT8 *)(f->expanded[f->initSection] + f->initOffset + 4));
        f->toc = f->secBase[f->initSection] + (raw - s->defaultAddress);
    } else if (dataIx >= 0) {
        f->toc = f->secBase[dataIx] + 4u;
    }
    /* Remember the TOC of whichever fragment owns code address 0x100000 so the
       DR handoff can enter native code with the right r2 (not QuickDraw's). */
    if (entryToc != NULL && f->sections[0].sectionKind == kPefCodeSection) {
        UINT32 c0 = f->secBase[0];
        if (0x00100000u >= c0 && 0x00100000u < c0 + f->sections[0].totalLength) {
            *entryToc = f->toc;
            g_NatCfmEntryToc = f->toc;
        }
    }
}

static void
NatCfmPlaceFinder(PefFragment *f, UINT32 *codeBump, UINT32 *dataBump)
{
    UINT32 codeCur = *codeBump, dataCur = *dataBump;
    int i, dataIx = -1;
    for (i = 0; i < f->sectionCount; i++) {
        PefSectionHeader *s = &f->sections[i];
        UINT32 align = (s->alignment <= 15) ? (1u << s->alignment) : 16u;
        if (s->sectionKind == kPefCodeSection || s->sectionKind == kPefExecDataSection) {
            codeCur = (codeCur + align - 1) & ~(align - 1);
            f->secBase[i] = codeCur;
            codeCur += s->totalLength;
        } else if (s->sectionKind != kPefLoaderSection) {
            if (dataIx < 0) dataIx = i;
            dataCur = (dataCur + align - 1) & ~(align - 1);
            f->secBase[i] = dataCur;
            dataCur += s->totalLength;
        } else {
            f->secBase[i] = 0;
        }
    }
    *codeBump = codeCur;
    *dataBump = dataCur;
    f->toc = 0;
    if (f->initSection >= 0 && f->initSection < f->sectionCount &&
        f->expanded[f->initSection] != NULL) {
        PefSectionHeader *s = &f->sections[f->initSection];
        UINT32 raw = PeiBe32((const UINT8 *)(f->expanded[f->initSection] + f->initOffset + 4));
        f->toc = f->secBase[f->initSection] + (raw - s->defaultAddress);
    } else if (dataIx >= 0) {
        f->toc = f->secBase[dataIx] + 4u;
    }
}

static void
NatCfmRelocLog (
    unsigned long addr,
    unsigned      imp
    )
{
    if (g_NatCfmEntryFrag != 0 && imp < (unsigned)g_NatCfmEntryFrag->symCount) {
        const char *nm = g_NatCfmEntryFrag->imports[imp].name;
        Print(L"  PEFRELOC abs=0x%08x imp=%u name=%a\n",
              (UINT32)addr, (UINT32)imp, nm ? nm : "(null)");
    } else {
        Print(L"  PEFRELOC abs=0x%08x imp=%u\n", (UINT32)addr, (UINT32)imp);
    }
}

static UINT32 NatCfmForkRead32(UINT32 Offset)
{
    static UINTN ReadN = 0;
    if (g_PpcSystemForkCopy != NULL &&
        (UINT64)Offset + 4u <= (UINT64)g_PpcSystemForkCopyLen) {
        const UINT8 *P = g_PpcSystemForkCopy + Offset;
        if (ReadN == 0) {
            ReadN = 1;
            Print(L"C9PRISTINE[1] read off=0x%x val=%02x%02x%02x%02x\n",
                  (UINTN)Offset, P[0], P[1], P[2], P[3]);
        }
        return ((UINT32)P[0] << 24) | ((UINT32)P[1] << 16) |
               ((UINT32)P[2] << 8) | (UINT32)P[3];
    }
    return CpuRead32(PPC_OS_RUNTIME_GUEST_BASE + Offset);
}

#define C12_FINDER_CODE_BASE  0x24000000u
#define C12_FINDER_DATA_BUMP  0x24800000u
#define C12_FINDER_REGION_SZ  0x01000000u

static UINT32
NatCfmInspectFinder(UINT32 FinderGuest, UINT32 FinderSize)
{
    static UINTN s_C12FinderInspectN = 0;
    UINT32 Entry = 0;
    PPC_SYSTEM_FILE F;
    VOID *HostBuf = NULL;
    UINTN HostSize = 0;
    UINTN Fi;
    EFI_STATUS Status;
    UINT8 *File = NULL;
    PefFragment *Frags = NULL;
    int Nf = 0;
    UINT32 CodeBump = C12_FINDER_CODE_BASE;
    UINT32 DataBump = C12_FINDER_DATA_BUMP;
    UINTN Unresolved = 0;
    UINTN UnresolvedHost = 0;
    UINTN Logged = 0;
    UINTN I, K, S;
    EFI_PHYSICAL_ADDRESS RegionBase = 0;
    VOID *RegionHost = NULL;
    static BOOLEAN s_C12FinderRegionMapped = FALSE;

    if (s_C12FinderInspectN != 0) {
        return 0;
    }
    s_C12FinderInspectN++;

    if (g_NatCfmMap == NULL || g_NatCfmMapN == 0) {
        Print(L"C12FINDERLOAD[0] status=nomap finder=0x%08x size=0x%x\n",
              FinderGuest, FinderSize);
        return 0;
    }

    for (Fi = 0; Fi < PPC_MAX_SYSTEM_FILES; Fi++) {
        ZeroMem(&F, sizeof(F));
        Status = PpcGetSystemFile(Fi, &F);
        if (EFI_ERROR(Status)) {
            break;
        }
        if (F.Loaded && F.Type == PPC_SYSTEM_FILE_TYPE_FINDER && F.GuestAddress == FinderGuest) {
            (VOID)PpcGetSystemFileHostBuffer(Fi, &HostBuf, &HostSize);
            break;
        }
    }
    if (HostBuf == NULL || HostSize == 0) {
        /* Fallback: copy from guest staging (already mapped readable). */
        HostSize = FinderSize;
        HostBuf = NatCfmAlloc(NULL, HostSize);
        if (HostBuf == NULL) {
            Print(L"C12FINDERLOAD[0] status=hostbuf_oom finder=0x%08x size=0x%x\n",
                  FinderGuest, FinderSize);
            return 0;
        }
        for (I = 0; I < HostSize; I += 4) {
            UINT32 V = CpuRead32(FinderGuest + (UINT32)I);
            UINT8 *P = (UINT8 *)HostBuf + I;
            P[0] = (UINT8)(V >> 24); P[1] = (UINT8)(V >> 16);
            P[2] = (UINT8)(V >> 8);  P[3] = (UINT8)V;
        }
    } else if (HostSize > FinderSize) {
        HostSize = FinderSize;
    }

    if (!s_C12FinderRegionMapped) {
        Status = BS->AllocatePages(AllocateAnyPages, EfiBootServicesData,
                                   C12_FINDER_REGION_SZ / EFI_PAGE_SIZE, &RegionBase);
        if (EFI_ERROR(Status)) {
            Print(L"C12FINDERLOAD[0] status=region_alloc_%r\n", Status);
            return 0;
        }
        RegionHost = (VOID *)(UINTN)RegionBase;
        ZeroMem(RegionHost, C12_FINDER_REGION_SZ);
        Status = PpcAddGuestMemoryRegion(RegionHost, C12_FINDER_CODE_BASE,
                                         C12_FINDER_REGION_SZ, FALSE);
        if (EFI_ERROR(Status)) {
            BS->FreePages(RegionBase, C12_FINDER_REGION_SZ / EFI_PAGE_SIZE);
            Print(L"C12FINDERLOAD[0] status=region_map_%r\n", Status);
            return 0;
        }
        s_C12FinderRegionMapped = TRUE;
        Print(L"C12FINDERREGION[0] guest=0x%08x size=0x%x host=0x%lx\n",
              C12_FINDER_CODE_BASE, C12_FINDER_REGION_SZ, (UINT64)(UINTN)RegionHost);
    }

    File = (UINT8 *)NatCfmAlloc(NULL, HostSize);
    Frags = (PefFragment *)NatCfmAlloc(NULL, (UINTN)NAT_CFM_MAXFRAGS * sizeof(PefFragment));
    if (File == NULL || Frags == NULL) {
        Print(L"C12FINDERLOAD[0] status=oom size=0x%x\n", (UINT64)HostSize);
        if (File) NatCfmFree(NULL, File);
        if (Frags) NatCfmFree(NULL, Frags);
        return 0;
    }
    CopyMem(File, HostBuf, HostSize);
    PeiNull(Frags, (UINTN)NAT_CFM_MAXFRAGS * sizeof(PefFragment));
    for (I = 0; I < NAT_CFM_MAXFRAGS; I++) {
        Frags[I].alloc = NatCfmAlloc;
        Frags[I].free_ = NatCfmFree;
    }
    Nf = PefEnumFragments(File, HostSize, Frags, NAT_CFM_MAXFRAGS);
    Print(L"C12FINDERLOAD[0] status=enum frags=%d size=0x%x\n", Nf, (UINT64)HostSize);

    for (I = 0; I < (UINTN)Nf; I++) {
        PefFragment *f = &Frags[I];
        UINT32 *Imp = NULL;
        UINT32 MainEntry = 0;
        UINT32 MainToc = 0;
        if (f->sectionCount == 0) continue;
        if (PefExpandSections(f) != 0) {
            Print(L"C12FINDERLOAD[1] frag=%u base=0x%x expand_fail=%d byte=0x%x pos=0x%x out=0x%x\n",
                  (UINT64)I, (UINT32)f->base, (INT32)f->expandFail,
                  (UINT32)f->expandFailByte, (UINT32)f->expandFailPos, (UINT32)f->expandFailOut);
            continue;
        }
        NatCfmPlaceFinder(f, &CodeBump, &DataBump);
        for (S = 0; S < (UINTN)f->sectionCount && S < 16u; S++) {
            Print(L"C12FINDERSEC[%u.%u] kind=%u base=0x%08x len=0x%x flags=0x%x\n",
                  (UINT64)I, (UINT64)S, (UINTN)f->sections[S].sectionKind,
                  f->secBase[S], f->sections[S].totalLength, (UINT32)f->sections[S].shareKind);
        }
        if (f->mainSection >= 0 && f->mainSection < f->sectionCount &&
            f->expanded[f->mainSection] != NULL) {
            const UINT8 *Tv = f->expanded[f->mainSection] + f->mainOffset;
            UINT32 RawEntry = PeiBe32(Tv);
            UINT32 RawToc = PeiBe32(Tv + 4);
            UINT32 D0 = f->sections[0].defaultAddress;
            UINT32 Dm = f->sections[f->mainSection].defaultAddress;
            MainEntry = f->secBase[0] + (RawEntry - D0);
            MainToc = f->secBase[f->mainSection] + (RawToc - Dm);
        }
        if (I == 0) {
            UINT32 InitEntry = 0;
            UINT32 InitToc = 0;
            if (f->initSection >= 0 && f->initSection < f->sectionCount &&
                f->expanded[f->initSection] != NULL) {
                const UINT8 *TvI = f->expanded[f->initSection] + f->initOffset;
                UINT32 RawE = PeiBe32(TvI);
                UINT32 RawT = PeiBe32(TvI + 4);
                UINT32 D0 = f->sections[0].defaultAddress;
                UINT32 Di = f->sections[f->initSection].defaultAddress;
                InitEntry = f->secBase[0] + (RawE - D0);
                InitToc = f->secBase[f->initSection] + (RawT - Di);
            }
            g_C13FinderMainEntry = MainEntry;
            g_C13FinderMainToc = MainToc;
            g_C13FinderInitEntry = InitEntry;
            g_C13FinderInitToc = (InitToc != 0) ? InitToc : f->toc;
            Print(L"C12FINDERINIT[0] initEntry=0x%08x initToc=0x%08x mainEntry=0x%08x mainToc=0x%08x\n",
                  g_C13FinderInitEntry, g_C13FinderInitToc,
                  g_C13FinderMainEntry, g_C13FinderMainToc);
            if (MainEntry != 0) {
                Entry = MainEntry;
                g_C13FinderToc = MainToc;
            }
        }
        Imp = (UINT32 *)NatCfmAlloc(NULL, (UINTN)(f->symCount ? f->symCount : 1) * sizeof(UINT32));
        if (Imp == NULL) {
            Print(L"C12FINDERLOAD[1] frag=%u status=imp_oom symCount=%u\n",
                  (UINT64)I, (UINT64)f->symCount);
            continue;
        }
        for (K = 0; K < f->symCount; K++) {
            UINT32 A = 0;
            UINT32 H = NAT_MEM_H_NONE;
            UINT32 Desc = 0;
            const char *Nm = f->imports[K].name ? f->imports[K].name : "(null)";
            if (f->imports[K].name != NULL) {
                A = NatCfmLookup(g_NatCfmMap, g_NatCfmMapN, f->imports[K].name);
                H = NatMemFindHandler(f->imports[K].name);
                /* C13 H-C471: real System MMNewHeap returns 0 for Finder init;
                   host-prefer only these MM symbols in Finder bind path. */
                if (NatMemNameEq(f->imports[K].name, "MMNewHeap") ||
                    NatMemNameEq(f->imports[K].name, "MMGetFreeSpace") ||
                    NatMemNameEq(f->imports[K].name, "MMAllocateIn") ||
                    NatMemNameEq(f->imports[K].name, "MMAllocateClearIn") ||
                    NatMemNameEq(f->imports[K].name, "MMFree")) {
                    A = 0; /* force host stub descriptor over g_NatCfmMap export */
                }
                /* C14 H-C481: Finder's RM calls resolved to real ROM/System RM,
                   bypassing Finder RF fallback (C14RMCOUNT=0). Host-prefer only
                   GetResource/Get1Resource for Finder so PpcResForkGetLogged
                   can search System+Finder RF and update ResErr (0x0A60). */
                if (NatMemNameEq(f->imports[K].name, "GetResource") ||
                    NatMemNameEq(f->imports[K].name, "Get1Resource")) {
                    A = 0;
                }
                /* C14 H-C482: host resource handles use NatMemNewHandle layout;
                   host-prefer GetHandleSize for Finder so stream reads over
                   resource handles don't fail with readErr (-19). */
                if (NatMemNameEq(f->imports[K].name, "GetHandleSize")) {
                    A = 0;
                }
                /* C14 H-C483: Finder checks SysEnvirons systemVersion >= 0x0700
                   and throws -1803. Host-prefer for Finder only. */
                if (NatMemNameEq(f->imports[K].name, "SysEnvirons")) {
                    A = 0;
                }
                /* C14 H-C486: Finder ThreadsLib calls hit NULL Thread Manager
                   global *(0x0BF0) and throw -617 (threadTooManyReqsErr).
                   Host-prefer ThreadsLib imp[719..732] for Finder only. */
                if (NatMemNameEq(f->imports[K].name, "NewThread") ||
                    NatMemNameEq(f->imports[K].name, "GetCurrentThread") ||
                    NatMemNameEq(f->imports[K].name, "ThreadCurrentStackSpace") ||
                    NatMemNameEq(f->imports[K].name, "SetThreadSwitcher") ||
                    NatMemNameEq(f->imports[K].name, "SetThreadTerminator") ||
                    NatMemNameEq(f->imports[K].name, "DisposeThread") ||
                    NatMemNameEq(f->imports[K].name, "YieldToThread") ||
                    NatMemNameEq(f->imports[K].name, "ThreadBeginCritical") ||
                    NatMemNameEq(f->imports[K].name, "ThreadEndCritical") ||
                    NatMemNameEq(f->imports[K].name, "GetThreadCurrentTaskRef") ||
                    NatMemNameEq(f->imports[K].name, "GetThreadStateGivenTaskRef") ||
                    NatMemNameEq(f->imports[K].name, "SetThreadState") ||
                    NatMemNameEq(f->imports[K].name, "SetThreadStateEndCritical") ||
                    NatMemNameEq(f->imports[K].name, "SetThreadReadyGivenTaskRef")) {
                    A = 0;
                }
                /* C14 H-C488: Finder 0x24124F2C loops PBGetCatInfoSync while
                   it returns noErr; host-prefer Finder-only to return fnfErr (-43). */
                if (NatMemNameEq(f->imports[K].name, "PBGetCatInfoSync")) {
                    A = 0;
                }
                /* C14 H-C489: Finder throws -108 (memFullErr) at 0x240D1A18
                   when NewCWindow returns NULL; host-prefer Finder-only. */
                if (NatMemNameEq(f->imports[K].name, "NewCWindow")) {
                    A = 0;
                }
                /* C14 H-C490: Finder throws -108 at 0x24169B48 when
                   NewHandle(0) hits ROM/System and returns NULL; host-prefer
                   NewHandle/NewHandleClear to match H-C482 GetHandleSize. */
                if (NatMemNameEq(f->imports[K].name, "NewHandle") ||
                    NatMemNameEq(f->imports[K].name, "NewHandleClear")) {
                    A = 0;
                }
                /* C15 H-C493: Finder throws -108 at 0x24161798 when
                   ApplicationZone()->zcbFree and PurgeSpace return < 0x1800.
                   Host-prefer PurgeSpace for Finder only. */
                if (NatMemNameEq(f->imports[K].name, "PurgeSpace")) {
                    A = 0;
                }
                /* C15 H-C494: Finder throws -108 at 0x24161900 when
                   SysZoneFloatSizes returns insufficient loFree/hiFree.
                   Host-prefer SysZoneFloatSizes for Finder only. */
                if (NatMemNameEq(f->imports[K].name, "SysZoneFloatSizes")) {
                    A = 0;
                }
                /* C15 H-C500: Finder throws -110 (memWZErr) at 0x240DE3FC when
                   NewRoutineDescriptor resolves to ROM (_NewPtr 0xA11E -> NULL).
                   Host-prefer RoutineDescriptor imports for Finder only. */
                if (NatMemNameEq(f->imports[K].name, "NewRoutineDescriptor") ||
                    NatMemNameEq(f->imports[K].name, "NewTrivialRoutineDescriptor") ||
                    NatMemNameEq(f->imports[K].name, "NewRoutineDescriptorUPP") ||
                    NatMemNameEq(f->imports[K].name, "NewRoutineDescriptorForPascal") ||
                    NatMemNameEq(f->imports[K].name, "DisposeRoutineDescriptor")) {
                    A = 0;
                }
                /* C15 H-C512: Finder CallUniversalProc* was still bound to ROM
                   frag 6 (0x408EE0C0 -> 0x408EF254 blrl 0xDEADBEEF); host-prefer
                   to match NatMemHostPreferred() and dispatch via NAT_MEM_H_CALLUNIVPROC. */
                if (NatMemNameEq(f->imports[K].name, "CallUniversalProc") ||
                    NatMemNameEq(f->imports[K].name, "CallUniversalProcPtr") ||
                    NatMemNameEq(f->imports[K].name, "CallUniversalProcToMP") ||
                    NatMemNameEq(f->imports[K].name, "CallOSTrapUniversalProc") ||
                    NatMemNameEq(f->imports[K].name, "MPCallUniversalProc") ||
                    NatMemNameEq(f->imports[K].name, "MPCallOSTrapUniversalProc") ||
                    NatMemNameEq(f->imports[K].name, "MPCallUniversalProcSWI")) {
                    A = 0;
                }
                /* C15 H-C504: Finder 0x2400D704..0x2400D9E4 loops forever while
                   GetNextProcess returns noErr; host-prefer Finder-only to
                   return (0,2) then procNotFound (-600). */
                if (NatMemNameEq(f->imports[K].name, "GetNextProcess")) {
                    A = 0;
                }
            }
            if (A != 0) {
                Imp[K] = A;
                if (f->imports[K].name != NULL && g_C15WatchN < C15_WATCH_MAX &&
                    (NatMemNameEq(f->imports[K].name, "DrawMenuBar") ||
                     NatMemNameEq(f->imports[K].name, "InitMenus") ||
                     NatMemNameEq(f->imports[K].name, "SetMenuBar") ||
                     NatMemNameEq(f->imports[K].name, "GetNewMBar") ||
                     NatMemNameEq(f->imports[K].name, "InsertMenu") ||
                     NatMemNameEq(f->imports[K].name, "GetMenu") ||
                     NatMemNameEq(f->imports[K].name, "NewMenu") ||
                     NatMemNameEq(f->imports[K].name, "InitWindows") ||
                     NatMemNameEq(f->imports[K].name, "InitGraf") ||
                     NatMemNameEq(f->imports[K].name, "ShowWindow") ||
                     NatMemNameEq(f->imports[K].name, "BeginUpdate") ||
                     NatMemNameEq(f->imports[K].name, "EndUpdate") ||
                     NatMemNameEq(f->imports[K].name, "PaintRect") ||
                     NatMemNameEq(f->imports[K].name, "EraseRect") ||
                     NatMemNameEq(f->imports[K].name, "FillRect") ||
                     NatMemNameEq(f->imports[K].name, "FrameRect") ||
                     NatMemNameEq(f->imports[K].name, "FillRgn") ||
                     NatMemNameEq(f->imports[K].name, "CopyBits") ||
                     NatMemNameEq(f->imports[K].name, "InvalRect") ||
                     NatMemNameEq(f->imports[K].name, "DrawControls"))) {
                    UINT32 Ep = 0u;
                    UINT32 Ci = 0u;
                    (VOID)C14SafeRead32(A, &Ep);
                    Print(L"C15FIMP name=%a tv=0x%08x entry=0x%08x\n",
                          f->imports[K].name, A, Ep);
                    if (Ep != 0u) {
                        UINT32 Idx = g_C15WatchN++;
                        g_C15WatchPc[Idx] = Ep;
                        while (Ci < 23u && f->imports[K].name[Ci] != '\0') {
                            g_C15WatchName[Idx][Ci] = (CHAR8)f->imports[K].name[Ci];
                            Ci++;
                        }
                        g_C15WatchName[Idx][Ci] = '\0';
                    }
                }
            } else {
                Desc = NatMemBindImport(H, f->imports[K].name);
                if (Desc != 0 && Desc != 0x0000BA20u) {
                    Imp[K] = Desc;
                } else {
                    Imp[K] = 0x0000BA20u;
                }
                Unresolved++;
                if (H != NAT_MEM_H_NONE) UnresolvedHost++;
                if (Logged < 64u) {
                    Print(L"C12FINDERUNRES[%u] frag=%u sym=%u host=%u stub=0x%08x name=%a\n",
                          (UINT64)Logged, (UINT64)I, (UINT64)K,
                          (UINTN)(H != NAT_MEM_H_NONE ? 1 : 0), Desc, Nm);
                    Logged++;
                }
            }
        }
        for (S = 0; S < (UINTN)f->sectionCount; S++) {
            UINT32 B, W;
            if (f->expanded[S] == NULL) continue;
            if (f->sections[S].sectionKind == kPefLoaderSection) continue;
            if (f->secBase[S] == 0) continue;
            if (PefRelocateSection(f, (int)S, f->expanded[S], Imp) != 0) {
                Print(L"C12FINDERRELOC[0] frag=%u sec=%u fail op=0x%x\n",
                      (UINT64)I, (UINT64)S, (UINT32)g_PelFailOp);
            }
            B = f->secBase[S];
            for (W = 0; W + 4 <= f->sections[S].totalLength; W += 4) {
                CpuWrite32(B + W, PeiBe32((const UINT8 *)(f->expanded[S] + W)));
            }
        }
        Print(L"C12FINDERMAIN[%u] base=0x%x initSec=%d mainSec=%d mainOff=0x%x entry=0x%08x toc=0x%08x initToc=0x%08x syms=%u exps=%u\n",
              (UINT64)I, (UINT32)f->base, (INT32)f->initSection, (INT32)f->mainSection,
              (UINT32)f->mainOffset, MainEntry, MainToc, f->toc,
              (UINT64)f->symCount, (UINT64)f->exportCount);
        if (I == 0 && MainEntry >= C12_FINDER_CODE_BASE &&
            (UINT64)(MainEntry + 16u) <= (UINT64)(C12_FINDER_CODE_BASE + C12_FINDER_REGION_SZ)) {
            Print(L"C12FINDERPROLOGUE[0] entry=0x%08x w0=0x%08x w1=0x%08x w2=0x%08x w3=0x%08x\n",
                  MainEntry,
                  CpuRead32(MainEntry), CpuRead32(MainEntry + 4u),
                  CpuRead32(MainEntry + 8u), CpuRead32(MainEntry + 12u));
            Print(L"C12MMBIND[0] tocAF0=0x%08x tocAF4=0x%08x tocAF8=0x%08x tocAFC=0x%08x tocB00=0x%08x\n",
                  CpuRead32(0x24800AF0u), CpuRead32(0x24800AF4u), CpuRead32(0x24800AF8u),
                  CpuRead32(0x24800AFCu), CpuRead32(0x24800B00u));
            Print(L"C12MMBIND[1] af8_desc0=0x%08x af8_desc4=0x%08x code@desc0=0x%08x stubCount=%u\n",
                  CpuRead32(CpuRead32(0x24800AF8u)), CpuRead32(CpuRead32(0x24800AF8u) + 4u),
                  CpuRead32(CpuRead32(CpuRead32(0x24800AF8u))),
                  (UINT64)NatMemStubCount);
        }
        NatCfmFree(NULL, Imp);
    }

    Print(L"C12FINDERLOAD[2] status=done frags=%d unresolved=%u unresolved_host=%u code_bump=0x%08x data_bump=0x%08x\n",
          Nf, (UINT64)Unresolved, (UINT64)UnresolvedHost, CodeBump, DataBump);
    NatCfmFree(NULL, File);
    NatCfmFree(NULL, Frags);
    return Entry;
}

static int NatCfmLoadSystem(void)
{
    UINT8 *file;
    PefFragment *frags;
    NatCfmExport *map;
    UINTN mapN = 0, i, k, OwnerHits = 0;
    UINT32 bump = NAT_CFM_DATA_BUMP;
    UINT32 entryToc = 0;
    int nf;
    UINT8 *rfile = NULL;
    PefFragment *rfrags = NULL;
    int rnf = 0;
    UINT32 romBase = PPC_NEW_WORLD_ROM_GUEST_BASE;

    file = (UINT8 *)NatCfmAlloc(NULL, NAT_CFM_FORK_LEN);
    frags = (PefFragment *)NatCfmAlloc(NULL, (UINTN)NAT_CFM_MAXFRAGS * sizeof(PefFragment));
    map = (NatCfmExport *)NatCfmAlloc(NULL, (UINTN)NAT_CFM_MAXEXPORTS * sizeof(NatCfmExport));
    if (file == NULL || frags == NULL || map == NULL)
        return -1;
    PeiNull(file, NAT_CFM_FORK_LEN);
    if (g_PpcSystemForkCopy != NULL && g_PpcSystemForkCopyLen != 0) {
        UINTN CopyLen = g_PpcSystemForkCopyLen;
        if (CopyLen > NAT_CFM_FORK_LEN) CopyLen = NAT_CFM_FORK_LEN;
        CopyMem(file, g_PpcSystemForkCopy, CopyLen);
        Print(L"C9PRISTINE[0] len=%d used=%d head=%02x%02x%02x%02x\n",
              (UINT64)g_PpcSystemForkCopyLen, (UINT64)CopyLen,
              file[0], file[1], file[2], file[3]);
    } else {
        for (i = 0; i < NAT_CFM_FORK_LEN; i += 4) {
            UINT32 v = CpuRead32(PPC_OS_RUNTIME_GUEST_BASE + (UINT32)i);
            file[i + 0] = (UINT8)(v >> 24); file[i + 1] = (UINT8)(v >> 16);
            file[i + 2] = (UINT8)(v >> 8);  file[i + 3] = (UINT8)v;
        }
        Print(L"C9PRISTINE[0] fallback staged len=%d head=%02x%02x%02x%02x\n",
              (UINT64)g_PpcSystemForkCopyLen, file[0], file[1], file[2], file[3]);
    }
    PeiNull(frags, (UINTN)NAT_CFM_MAXFRAGS * sizeof(PefFragment));
    for (i = 0; i < NAT_CFM_MAXFRAGS; i++) {
        frags[i].alloc = NatCfmAlloc;
        frags[i].free_ = NatCfmFree;
    }
    nf = PefEnumFragments(file, NAT_CFM_FORK_LEN, frags, NAT_CFM_MAXFRAGS);
    Print(L"  CFM: enumerated %d PEF fragments in System fork\n", nf);

    /* Pass 1: expand + place every fragment, collect exports.  Skip only
       fragment 0 (loaded by the caller); fragment 1 is the second QuickDraw
       image (the NQD/CGS provider: 324 exports) whose code sits at 0x4D350..
       0x940A4 (just below the raw-mirror region) and whose exported TVectors
       land in the shared data bump, so it must be placed and mapped too. */
    for (i = 1; i < (UINTN)nf; i++) {
        PefFragment *f = &frags[i];
        if (f->sectionCount == 0) continue;
        if (PefExpandSections(f) != 0) {
            Print(L"  CFM: expand failed frag %u (base 0x%x) fail=%d pos=0x%x out=0x%x byte=0x%x src=0x%x dst=0x%x\n",
                  (UINT64)i, (UINT32)f->base, (INT32)f->expandFail,
                  (UINT32)f->expandFailPos, (UINT32)f->expandFailOut,
                  (UINT32)f->expandFailByte, (UINT32)f->expandFailSrcLen,
                  (UINT32)f->expandFailDstLen);
            if (i == 42u) {
                UINT32 DumpOff = f->sections[1].containerOffset +
                    ((f->expandFailPos >= 16u) ? f->expandFailPos - 16u : 0u);
                Print(L"C9PEFEXP[0] frag=%u base=0x%x fail=%d pos=0x%x out=0x%x byte=0x%x src=0x%x dst=0x%x\n",
                      (UINT64)i, (UINT32)f->base, (INT32)f->expandFail,
                      (UINT32)f->expandFailPos, (UINT32)f->expandFailOut,
                      (UINT32)f->expandFailByte, (UINT32)f->expandFailSrcLen,
                      (UINT32)f->expandFailDstLen);
                for (k = 0; k < 4; k++) {
                    UINT32 D = DumpOff + (UINT32)k * 16u;
                    Print(L"C9PEFEXP[%u] off=0x%x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                          (UINT64)(k + 1u), D,
                          file[D + 0], file[D + 1], file[D + 2], file[D + 3],
                          file[D + 4], file[D + 5], file[D + 6], file[D + 7],
                          file[D + 8], file[D + 9], file[D + 10], file[D + 11],
                          file[D + 12], file[D + 13], file[D + 14], file[D + 15]);
                }
            }
            continue;
        }
        NatCfmPlace(f, &bump, &entryToc);
        {
            static const UINT32 OwnerTargets[2] = { 0x93AA8u, 0x93CE0u };
            for (UINTN t = 0; t < 2u; t++) {
                for (UINTN s = 0; s < (UINTN)f->sectionCount && s < 16u; s++) {
                    UINT32 SecBase = f->secBase[s];
                    UINT32 SecLen = f->sections[s].totalLength;
                    if (SecLen == 0u || OwnerTargets[t] < SecBase ||
                        OwnerTargets[t] >= SecBase + SecLen) continue;
                    OwnerHits++;
                    Print(L"C9OWNER[%u] target=0x%x frag=%u base=0x%x sec=%u base=0x%x off=0x%x toc=0x%x imports=%u\n",
                          (UINT64)OwnerHits, OwnerTargets[t], (UINT64)i,
                          (UINT32)f->base, (UINT64)s, SecBase,
                          OwnerTargets[t] - SecBase, (UINT32)f->toc,
                          (UINT64)f->symCount);
                    if (f->imports != NULL) {
                        UINTN Show = f->symCount;
                        if (Show > 24u) Show = 24u;
                        for (UINTN q = 0; q < Show; q++) {
                            Print(L"C9OWNERI[%u] target=0x%x import[%u] cls=%02x name=%a\n",
                                  (UINT64)q, OwnerTargets[t], (UINT64)q,
                                  (UINTN)f->imports[q].cls,
                                  f->imports[q].name ? f->imports[q].name : "(null)");
                        }
                    }
                }
            }
        }
        /* Record the real 'main' transition vector for the OS entry fragment.
           The TVector lives in mainSection at mainOffset; word0 is the entry
           (code section) address, word1 is the TOC (data section) address,
           both pre-relocation relative to their section default. */
        if ((UINT32)f->base == NAT_CFM_ENTRY_BASE) {
            g_NatCfmEntryFrag = f;
        }
        if ((UINT32)f->base == NAT_CFM_ENTRY_BASE &&
            f->mainSection >= 0 && f->mainSection < f->sectionCount &&
            f->expanded[f->mainSection] != NULL) {
            const UINT8 *tv = f->expanded[f->mainSection] + f->mainOffset;
            UINT32 d0 = f->sections[0].defaultAddress;
            UINT32 dm = f->sections[f->mainSection].defaultAddress;
            g_NatCfmMainEntry = f->secBase[0] + (PeiBe32(tv) - d0);
            g_NatCfmMainToc   = f->secBase[f->mainSection] + (PeiBe32(tv + 4) - dm);
            Print(L"  CFM: entry frag base 0x%x main TVector -> entry 0x%08x "
                  L"toc 0x%08x (mainSec=%d off=0x%x)\n",
                  (UINT32)f->base, g_NatCfmMainEntry, g_NatCfmMainToc,
                  (INT32)f->mainSection, (UINT32)f->mainOffset);
        }
        for (k = 0; k < f->exportCount && mapN < NAT_CFM_MAXEXPORTS; k++) {
            UINT32 exAddr;
            int exists = -1;
            if (f->exports[k].name == NULL) continue;
            exAddr = PefExportAddress(f, &f->exports[k]);
            /* Try to replace existing zero-addr entry first */
            for (UINTN xm = 0; xm < mapN; xm++) {
                if (map[xm].name != NULL) {
                    const char *a = map[xm].name, *b = f->exports[k].name;
                    while (*a && *a == *b) { a++; b++; }
                    if (*a == 0 && *b == 0) { exists = (int)xm; break; }
                }
            }
            if (exAddr == 0) {
                if (exists >= 0 && map[exists].addr == 0) {
                    /* keep zero for now; don't overwrite better one */
                }
                continue;
            }
            if (exists >= 0) {
                if (map[exists].addr == 0) map[exists].addr = exAddr;
                continue;
            }
            map[mapN].name = f->exports[k].name;
            map[mapN].addr = exAddr;
            mapN++;
        }
    }
    {
        static const UINT32 Targets[2] = { 0x43ED10u, 0x8182F5F4u };
        for (i = 0; i < 2u; i++) {
            UINT32 T = Targets[i];
            UINTN Hit = 0;
            for (k = 0; k < (UINTN)nf && !Hit; k++) {
                PefFragment *f = &frags[k];
                for (UINTN s = 0; s < (UINTN)f->sectionCount; s++) {
                    UINT32 SecBase = f->secBase[s];
                    UINT32 SecLen = f->sections[s].totalLength;
                    UINT32 Off;
                    UINT32 Idx;
                    const char *Name = "(none)";
                    if (SecLen == 0u || T < SecBase || T >= SecBase + SecLen) continue;
                    Off = T - SecBase;
                    Idx = Off / 24u;
                    if (f->imports != NULL && Idx < (UINT32)f->symCount &&
                        f->imports[Idx].name != NULL) {
                        Name = f->imports[Idx].name;
                    }
                    Print(L"C9DESCOWNER[%u] target=0x%x frag=%u base=0x%x sec=%u base=0x%x off=0x%x idx=%u imports=%u toc=0x%x name=%a\n",
                          (UINT64)i, T, (UINT64)k, (UINT32)f->base, (UINT64)s,
                          SecBase, Off, Idx, (UINT64)f->symCount, (UINT32)f->toc,
                          Name);
                    Hit = 1;
                    break;
                }
            }
            if (!Hit) {
                Print(L"C9DESCOWNER[%u] target=0x%x none\n", (UINT64)i, T);
            }
        }
    }
    Print(L"  CFM: %u exports mapped; data bump ends 0x%x; entry frag r2=0x%x\n",
          (UINT64)mapN, bump, entryToc);

    /* Pass 1b: the staged ROM is itself a PEF stream.  Its exporting fragments
       (InterfaceLib, MixedMode, the GetQDGlobals library, ...) are the guest's
       real Toolbox glue.  Add their exports to the same map so the System's
       InterfaceLib imports bind to native code instead of host stubs.  ROM code
       already lives in the ROM window, so bias f->base after expansion: code
       sections keep their ROM addresses while packed data/TVectors expand into
       the shared bump region. */
    rfile = (UINT8 *)NatCfmAlloc(NULL, NAT_CFM_ROM_SIZE);
    rfrags = (PefFragment *)NatCfmAlloc(NULL, (UINTN)NAT_CFM_MAXFRAGS * sizeof(PefFragment));
    if (rfile != NULL && rfrags != NULL) {
        for (i = 0; i < NAT_CFM_ROM_SIZE; i += 4) {
            UINT32 v = CpuRead32(romBase + (UINT32)i);
            rfile[i + 0] = (UINT8)(v >> 24); rfile[i + 1] = (UINT8)(v >> 16);
            rfile[i + 2] = (UINT8)(v >> 8);  rfile[i + 3] = (UINT8)v;
        }
        PeiNull(rfrags, (UINTN)NAT_CFM_MAXFRAGS * sizeof(PefFragment));
        for (i = 0; i < NAT_CFM_MAXFRAGS; i++) {
            rfrags[i].alloc = NatCfmAlloc;
            rfrags[i].free_ = NatCfmFree;
        }
        rnf = PefEnumFragments(rfile, NAT_CFM_ROM_SIZE, rfrags, NAT_CFM_MAXFRAGS);
        Print(L"  CFM: enumerated %d PEF fragments in ROM\n", rnf);
        for (i = 0; i < (UINTN)rnf; i++) {
            PefFragment *f = &rfrags[i];
            if (f->sectionCount == 0 || f->exportCount == 0) continue;
            if (PefExpandSections(f) != 0) {
                Print(L"  CFM: ROM expand failed frag %u (base 0x%x)\n",
                      (UINT64)i, (UINT32)f->base);
                continue;
            }
            f->base += romBase;
            NatCfmPlace(f, &bump, &entryToc);
            if (f->initSection >= 0 && f->initSection < f->sectionCount &&
                f->expanded[f->initSection] != NULL) {
                const UINT8 *tv = f->expanded[f->initSection] + f->initOffset;
                UINT32 w0 = PeiBe32(tv), w1 = PeiBe32(tv + 4);
                UINT32 d0 = f->sections[0].defaultAddress;
                UINT32 dI = f->sections[f->initSection].defaultAddress;
                Print(L"  ROMINIT frag %u initSec=%d off=0x%x tvguest=0x%08x "
                      L"routine=0x%08x toc=0x%08x\n",
                      (UINT64)i, (INT32)f->initSection, (UINT32)f->initOffset,
                      f->secBase[f->initSection] + (f->initOffset - dI),
                      f->secBase[0] + (w0 - d0),
                      f->secBase[f->initSection] + (w1 - dI));
            }
            {
                int ds;
                for (ds = 0; ds < f->sectionCount; ds++) {
                    if (f->secBase[ds] == 0) continue;
                    Print(L"  ROMFRAG %u sec%d kind=%d base=0x%08x len=0x%x "
                          L"coff=0x%x tob=0x%x\n",
                          (UINT64)i, ds, (int)f->sections[ds].sectionKind,
                          (UINT32)f->secBase[ds], f->sections[ds].totalLength,
                          f->sections[ds].containerOffset, (UINT32)f->base);
                }
            }
            for (k = 0; k < f->exportCount && mapN < NAT_CFM_MAXEXPORTS; k++) {
                UINT32 exAddr;
                int exists = -1;
                if (f->exports[k].name == NULL) continue;
                exAddr = PefExportAddress(f, &f->exports[k]);
                for (UINTN xm = 0; xm < mapN; xm++) {
                    if (map[xm].name != NULL) {
                        const char *a = map[xm].name, *b = f->exports[k].name;
                        while (*a && *a == *b) { a++; b++; }
                        if (*a == 0 && *b == 0) { exists = (int)xm; break; }
                    }
                }
                if (exAddr == 0) continue;
                if (exists >= 0) {
                    if (map[exists].addr == 0) map[exists].addr = exAddr;
                    continue;
                }
                map[mapN].name = f->exports[k].name;
                map[mapN].addr = exAddr;
                mapN++;
            }
        }
    }

    /* Also load CHRP info section PEF fragments (if present) */

    {

        extern EFI_STATUS PpcGetChrpInfoSection(VOID **buf, UINTN *sz);

        VOID *ibuf = NULL;

        UINTN isz = 0;

        if (PpcGetChrpInfoSection(&ibuf, &isz) == EFI_SUCCESS && ibuf != NULL && isz > 0) {

            UINT8 *ifile = (UINT8 *)NatCfmAlloc(NULL, isz);

            PefFragment *ifrags = (PefFragment *)NatCfmAlloc(NULL, (UINTN)NAT_CFM_MAXFRAGS * sizeof(PefFragment));

            if (ifile != NULL && ifrags != NULL) {

                {
                    UINT8 *d = ifile; UINT8 *sr = (UINT8 *)ibuf; UINTN x;
                    for (x = 0; x < isz; x++) d[x] = sr[x];
                }

                PeiNull(ifrags, (UINTN)NAT_CFM_MAXFRAGS * sizeof(PefFragment));

                for (i = 0; i < NAT_CFM_MAXFRAGS; i++) {

                    ifrags[i].alloc = NatCfmAlloc;

                    ifrags[i].free_ = NatCfmFree;

                }

                int inf = PefEnumFragments(ifile, isz, ifrags, NAT_CFM_MAXFRAGS);

                Print(L"  CFM: enumerated %d PEF fragments in CHRP info\n", inf);

                for (i = 0; i < (UINTN)inf; i++) {

                    PefFragment *f = &ifrags[i];

                    if (f->sectionCount == 0) continue;

                    if (PefExpandSections(f) != 0) {

                        Print(L"  CFM: CHRP expand failed frag %u\n", (UINT64)i);

                        continue;

                    }

                    NatCfmPlace(f, &bump, &entryToc);

                    for (k = 0; k < f->exportCount && mapN < NAT_CFM_MAXEXPORTS; k++) {
                        UINT32 exAddr;
                        int exists = -1;
                        if (f->exports[k].name == NULL) continue;
                        exAddr = PefExportAddress(f, &f->exports[k]);
                        for (UINTN xm = 0; xm < mapN; xm++) {
                            if (map[xm].name != NULL) {
                                const char *a = map[xm].name, *b = f->exports[k].name;
                                while (*a && *a == *b) { a++; b++; }
                                if (*a == 0 && *b == 0) { exists = (int)xm; break; }
                            }
                        }
                        if (exAddr == 0) continue;
                        if (exists >= 0) {
                            map[exists].addr = exAddr;
                            continue;
                        }
                        map[mapN].name = f->exports[k].name;
                        map[mapN].addr = exAddr;
                        mapN++;
                    }

                }

                Print(L"  CFM: CHRP exports added (mapN=%u)\n", (UINT64)mapN);

            }

        }

    }
    Print(L"C9OWNER[0] hits=%u mapN=%u\n", (UINT64)OwnerHits, (UINT64)mapN);

    /* Publish after the CHRP merge so the frag0 loader and pass-2 import
       binding see the info-section providers too. */
    g_NatCfmMap  = map;
    g_NatCfmMapN = mapN;
    {
        const UINT32 Target = 0x8182F5F4u;
        UINTN Hits = 0;
        for (k = 0; k < mapN && Hits < 8u; k++) {
            INT64 Delta = (INT64)map[k].addr - (INT64)Target;
            if (Delta < 0) Delta = -Delta;
            if (map[k].addr == Target || Delta <= 0x10000) {
                Print(L"C9DESCMAP[%u] target=0x%x addr=0x%x delta=0x%x name=%a\n",
                      (UINT64)Hits, Target, (UINT32)map[k].addr,
                      (UINTN)Delta, map[k].name ? map[k].name : "(null)");
                Hits++;
            }
        }
        if (Hits == 0) {
            Print(L"C9DESCMAP[0] target=0x%x none mapN=%u\n",
                  (UINTN)Target, (UINT64)mapN);
        }
    }
    {
        static const char *const Names[2] = { "UnprotectCursor", "OffsetRgn" };
        static const UINT32 DescAddrs[2] = { 0x8182F5F4u, 0x8182F6E8u };
        for (k = 0; k < 2u; k++) {
            UINT32 A = NatCfmLookup(map, mapN, Names[k]);
            UINT32 D0 = CpuRead32(DescAddrs[k]);
            UINT32 D4 = CpuRead32(DescAddrs[k] + 4u);
            Print(L"C9IMPADDR[%u] name=%a map=0x%x desc=0x%x words=0x%x,0x%x host=%02x\n",
                  (UINT64)k, Names[k], A, DescAddrs[k], D0, D4,
                  (UINTN)NatMemFindHandler(Names[k]));
        }
    }

    /* Pass 2: resolve imports, relocate and instantiate into guest RAM.
       Started at 1 (not 2) so the second QuickDraw image (frag 1, the NQD/CGS
       provider) is relocated and instantiated too; only frag 0 is caller-loaded. */
    g_PelRelocLog = NatCfmRelocLog;
    NatMemStubCount = 0;
    for (i = 1; i < (UINTN)nf; i++) {
        PefFragment *f = &frags[i];
        UINT32 *imp;
        int s;
        if (f->sectionCount == 0) continue;
        imp = (UINT32 *)NatCfmAlloc(NULL, (UINTN)(f->symCount ? f->symCount : 1) * sizeof(UINT32));
        if (imp == NULL) continue;
        for (k = 0; k < f->symCount; k++) {
            UINT32 a, hm;
            if (NatMemHostPreferred(f->imports[k].name) &&
                (hm = NatMemFindHandler(f->imports[k].name)) != NAT_MEM_H_NONE) {
                imp[k] = NatMemBindImport(hm, f->imports[k].name);
            } else if ((a = NatCfmLookup(map, mapN, f->imports[k].name)) != 0) {
                imp[k] = a;
            } else {
                hm = NatMemFindHandler(f->imports[k].name);
                if (hm != NAT_MEM_H_NONE) {
                    imp[k] = NatMemBindImport(hm, f->imports[k].name);
                } else if ((UINT32)f->base == NAT_CFM_ENTRY_BASE) {
                    /* Trace-only unique stub so we can log which Toolbox call
                       the fragment reaches (returns 0 like the catch-all). */
                    imp[k] = NatMemBindImport(NAT_MEM_H_NONE, f->imports[k].name);
                } else {
                    imp[k] = 0x0000BA20u;
                }
            }
 
            if ((UINT32)f->base == NAT_CFM_ENTRY_BASE && imp[k] == 0x0000BA20u) {
                const char *nm = f->imports[k].name ? f->imports[k].name : "(null)";
                Print(L"  FRAG84 unbound import k=%u name=%a\n", (UINT64)k, nm);
            }
        }
        for (s = 0; s < f->sectionCount; s++) {
            UINT32 b, w;
            if (f->expanded[s] == NULL) continue;
            if (f->sections[s].sectionKind == kPefLoaderSection) continue;
            if (f->secBase[s] == 0) continue;
            if (f->base == 0x00562D90u && s == 1 && g_C9TvecPreN < 2u) {
                UINT32 To;
                Print(L"C9TVECPRE[%u] pre=%08x,%08x\n",
                      (UINT64)g_C9TvecPreN,
                      PeiBe32((const UINT8 *)(f->expanded[s] + 0x388)),
                      PeiBe32((const UINT8 *)(f->expanded[s] + 0x38C)));
                for (To = 0x370u; To < 0x3A0u; To += 4u) {
                    Print(L"C9TVECS[0x%x]=%08x\n", (UINT64)To,
                          PeiBe32((const UINT8 *)(f->expanded[s] + To)));
                }
                g_C9TvecPreN++;
            }
            if (PefRelocateSection(f, s, f->expanded[s], imp) != 0) {
                Print(L"  CFM: RELOC FAIL base=0x%08x sec=%d op=0x%x\n",
                      (UINT32)f->base, s, (UINT32)g_PelFailOp);
            }
            if (f->base == 0x00562D90u && s == 1 && g_C9TvecOpN < 2u) {
                UINT32 Di;
                for (Di = 0; Di < 12u; Di++) {
                    Print(L"C9CODE[%u] a=0x%x v=0x%08x\n", (UINT64)Di,
                          0x00566BF0u + Di * 4u,
                          CpuRead32(0x00566BF0u + Di * 4u));
                }
                for (Di = 0; Di < 12u; Di++) {
                    Print(L"C9TAB[%u] a=0x%x v=0x%08x\n", (UINT64)Di,
                          0x0079C360u + Di * 4u,
                          CpuRead32(0x0079C360u + Di * 4u));
                }
                g_C9TvecOpN++;
            }
            b = f->secBase[s];
            if (g_C9SecMapN < 16u &&
                ((b <= 0x00010000u && 0x00010000u < b + f->sections[s].totalLength) ||
                 (b <= 0x00798408u && 0x00798408u < b + f->sections[s].totalLength) ||
                 (b <= 0x00798900u && 0x00798900u < b + f->sections[s].totalLength) ||
                 (b <= 0x0079C340u && 0x0079C340u < b + f->sections[s].totalLength))) {
                Print(L"C9SECMAP[%u] pass=sys frag=%u base=0x%08x sec=%d kind=%d "
                      L"sb=0x%08x len=0x%x unp=0x%x pkd=0x%x coff=0x%x def=0x%x toc=0x%x\n",
                      g_C9SecMapN, (UINT64)i, (UINT32)f->base, s,
                      (int)f->sections[s].sectionKind, b,
                      f->sections[s].totalLength, f->sections[s].unpackedLength,
                      f->sections[s].containerLength, f->sections[s].containerOffset,
                      f->sections[s].defaultAddress, (UINT32)f->toc);
                g_C9SecMapN++;
            }
            for (w = 0; w + 4 <= f->sections[s].totalLength; w += 4)
                CpuWrite32(b + w, PeiBe32((const UINT8 *)(f->expanded[s] + w)));
        }
    }
    {
        UINTN Shown = 0;
        if (nf > 1 && frags[1].sectionCount > 1) {
            PefFragment *f = &frags[1];
            UINT32 SlotBase = f->secBase[1];
            for (k = 0; k < f->symCount && Shown < 32u; k++) {
                UINT32 V = CpuRead32(SlotBase + (UINT32)k * 4u);
                if (V < 0x8182F000u || V >= 0x81830000u) continue;
                Shown++;
                Print(L"C9TVECS[%u] name=%a slot=0x%x value=0x%x map=0x%x host=%02x\n",
                      (UINT64)Shown,
                      f->imports[k].name ? f->imports[k].name : "(null)",
                      SlotBase + (UINT32)k * 4u, V,
                      NatCfmLookup(map, mapN, f->imports[k].name),
                      (UINTN)NatMemFindHandler(f->imports[k].name));
            }
        }
        Print(L"C9TVECS[0] shown=%u\n", (UINT64)Shown);
    }
    /* Pass 2b: relocate + instantiate the ROM fragments (code stays in the ROM
       window, packed data into the shared bump region). */
    for (i = 0; i < (UINTN)rnf; i++) {
        PefFragment *f = &rfrags[i];
        UINT32 *imp;
        int s;
        if (f->sectionCount == 0 || f->exportCount == 0 || f->expanded == NULL)
            continue;
        imp = (UINT32 *)NatCfmAlloc(NULL, (UINTN)(f->symCount ? f->symCount : 1) * sizeof(UINT32));
        if (imp == NULL) continue;
        for (k = 0; k < f->symCount; k++) {
            UINT32 a, hm;
            if (NatMemHostPreferred(f->imports[k].name) &&
                (hm = NatMemFindHandler(f->imports[k].name)) != NAT_MEM_H_NONE) {
                imp[k] = NatMemBindImport(hm, f->imports[k].name);
            } else if ((a = NatCfmLookup(map, mapN, f->imports[k].name)) != 0) {
                imp[k] = a;
            } else {
                hm = NatMemFindHandler(f->imports[k].name);
                imp[k] = (hm != NAT_MEM_H_NONE)
                             ? NatMemBindImport(hm, f->imports[k].name)
                             : 0x0000BA20u;
            }
            if ((UINT32)f->base == 0x408F17D0u)
                Print(L"  IFLIB imp%d name=%a -> 0x%08x\n", (UINT64)k,
                      f->imports[k].name ? f->imports[k].name : "(null)",
                      (UINT32)imp[k]);
        }
        for (s = 0; s < f->sectionCount; s++) {
            UINT32 b, w;
            if (f->expanded[s] == NULL) continue;
            if (f->sections[s].sectionKind == kPefLoaderSection) continue;
            if (f->secBase[s] == 0) continue;
            if (f->base == 0x00562D90u && s == 1 && g_C9TvecPreN < 2u) {
                UINT32 To;
                Print(L"C9TVECPRE[%u] pre=%08x,%08x\n",
                      (UINT64)g_C9TvecPreN,
                      PeiBe32((const UINT8 *)(f->expanded[s] + 0x388)),
                      PeiBe32((const UINT8 *)(f->expanded[s] + 0x38C)));
                for (To = 0x370u; To < 0x3A0u; To += 4u) {
                    Print(L"C9TVECS[0x%x]=%08x\n", (UINT64)To,
                          PeiBe32((const UINT8 *)(f->expanded[s] + To)));
                }
                g_C9TvecPreN++;
            }
            if (PefRelocateSection(f, s, f->expanded[s], imp) != 0) {
                Print(L"  CFM: RELOC FAIL base=0x%08x sec=%d op=0x%x\n",
                      (UINT32)f->base, s, (UINT32)g_PelFailOp);
            }
            if (f->base == 0x00562D90u && s == 1 && g_C9TvecOpN < 2u) {
                UINT32 Di;
                for (Di = 0; Di < 12u; Di++) {
                    Print(L"C9CODE[%u] a=0x%x v=0x%08x\n", (UINT64)Di,
                          0x00566BF0u + Di * 4u,
                          CpuRead32(0x00566BF0u + Di * 4u));
                }
                for (Di = 0; Di < 12u; Di++) {
                    Print(L"C9TAB[%u] a=0x%x v=0x%08x\n", (UINT64)Di,
                          0x0079C360u + Di * 4u,
                          CpuRead32(0x0079C360u + Di * 4u));
                }
                g_C9TvecOpN++;
            }
            b = f->secBase[s];
            if (g_C9SecMapN < 16u &&
                ((b <= 0x00010000u && 0x00010000u < b + f->sections[s].totalLength) ||
                 (b <= 0x00798408u && 0x00798408u < b + f->sections[s].totalLength) ||
                 (b <= 0x00798900u && 0x00798900u < b + f->sections[s].totalLength) ||
                 (b <= 0x0079C340u && 0x0079C340u < b + f->sections[s].totalLength))) {
                Print(L"C9SECMAP[%u] pass=rom frag=%u base=0x%08x sec=%d kind=%d "
                      L"sb=0x%08x len=0x%x unp=0x%x pkd=0x%x coff=0x%x def=0x%x toc=0x%x\n",
                      g_C9SecMapN, (UINT64)i, (UINT32)f->base, s,
                      (int)f->sections[s].sectionKind, b,
                      f->sections[s].totalLength, f->sections[s].unpackedLength,
                      f->sections[s].containerLength, f->sections[s].containerOffset,
                      f->sections[s].defaultAddress, (UINT32)f->toc);
                g_C9SecMapN++;
            }
            for (w = 0; w + 4 <= f->sections[s].totalLength; w += 4)
                CpuWrite32(b + w, PeiBe32((const UINT8 *)(f->expanded[s] + w)));
        }
    }
    {
        UINT32 Desc = 0x8182F5F4u;
        UINTN Hit = 0;
        for (i = 0; i < (UINTN)rnf && !Hit; i++) {
            PefFragment *f = &rfrags[i];
            for (UINTN s = 0; s < (UINTN)f->sectionCount; s++) {
                UINT32 SecBase = f->secBase[s];
                UINT32 SecLen = f->sections[s].totalLength;
                UINT32 Off;
                UINT32 Idx;
                const char *Name = "(none)";
                if (SecLen == 0u || Desc < SecBase || Desc >= SecBase + SecLen) continue;
                Off = Desc - SecBase;
                Idx = Off / 24u;
                if (f->imports != NULL && Idx < (UINT32)f->symCount &&
                    f->imports[Idx].name != NULL) {
                    Name = f->imports[Idx].name;
                }
                Print(L"C9ROMDESCOWNER[0] target=0x%x frag=%u base=0x%x sec=%u base=0x%x off=0x%x idx=%u imports=%u toc=0x%x name=%a\n",
                      Desc, (UINT64)i, (UINT32)f->base, (UINT64)s, SecBase, Off,
                      Idx, (UINT64)f->symCount, (UINT32)f->toc, Name);
                Hit = 1;
                break;
            }
        }
        if (!Hit) {
            Print(L"C9ROMDESCOWNER[0] target=0x%x none\n", Desc);
        }
    }
    {
        UINT32 Stub = NatMemBindImport (NAT_MEM_H_NONE, "TextFace");
        UINT32 Desc = 0x8182F5F4u;
        UINT32 W0 = CpuRead32(Desc);
        UINT32 W4 = CpuRead32(Desc + 4u);
        if (Stub != 0u && W0 == 0u && W4 == 0u) {
            CpuWrite32(Desc, CpuRead32(Stub));
            CpuWrite32(Desc + 4u, CpuRead32(Stub + 4u));
            W0 = CpuRead32(Desc);
            W4 = CpuRead32(Desc + 4u);
        }
        Print(L"C9TVSEED[0] name=TextFace desc=0x%x stub=0x%x words=0x%x,0x%x\n",
              Desc, Stub, W0, W4);
    }
    {
        const UINT32 LowPc = 0x0011E76Cu;
        UINTN LowHits = 0;
        for (i = 1; i < (UINTN)nf && LowHits < 8u; i++) {
            PefFragment *f = &frags[i];
            for (UINTN s = 0; s < (UINTN)f->sectionCount && LowHits < 8u; s++) {
                UINT32 SecBase = f->secBase[s];
                UINT32 SecLen = f->sections[s].totalLength;
                UINT32 Desc;
                if (SecLen == 0u || LowPc < SecBase || LowPc >= SecBase + SecLen)
                    continue;
                Desc = f->toc + 0x8FCu;
                g_C9LowCodeToc = f->toc;
                Print(L"C9LOWTOC[%u] kind=system frag=%u sec=%u base=0x%x "
                      L"off=0x%x toc=0x%x desc=0x%x w0=0x%x w4=0x%x\n",
                      (UINT64)LowHits, (UINT64)i, (UINT64)s, SecBase,
                      LowPc - SecBase, (UINT32)f->toc, Desc,
                      CpuRead32(Desc), CpuRead32(Desc + 4u));
                LowHits++;
            }
        }
        for (i = 0; i < (UINTN)rnf && LowHits < 8u; i++) {
            PefFragment *f = &rfrags[i];
            for (UINTN s = 0; s < (UINTN)f->sectionCount && LowHits < 8u; s++) {
                UINT32 SecBase = f->secBase[s];
                UINT32 SecLen = f->sections[s].totalLength;
                UINT32 Desc;
                if (SecLen == 0u || LowPc < SecBase || LowPc >= SecBase + SecLen)
                    continue;
                Desc = f->toc + 0x8FCu;
                g_C9LowCodeToc = f->toc;
                Print(L"C9LOWTOC[%u] kind=rom frag=%u sec=%u base=0x%x "
                      L"off=0x%x toc=0x%x desc=0x%x w0=0x%x w4=0x%x\n",
                      (UINT64)LowHits, (UINT64)i, (UINT64)s, SecBase,
                      LowPc - SecBase, (UINT32)f->toc, Desc,
                      CpuRead32(Desc), CpuRead32(Desc + 4u));
                LowHits++;
            }
        }
        if (LowHits == 0u) {
            Print(L"C9LOWTOC[0] none for pc=0x%x\n", (UINTN)LowPc);
        }
    }
    Print(L"  CFM: fragments instantiated into guest RAM (bump end 0x%08x)\n",
          bump);
    g_PelRelocLog = NULL;
    return (int)entryToc;
}
// ---------------------------------------------------------------------------
// Continuous guest execution harness. Runs up to MaxInstructions of real
// guest code from the current PC, delivering pending exceptions through the
// CPU vector mechanism so interrupt/syscall handlers run like on hardware.
// Stops with the reported status on an unimplemented opcode (EFI_UNSUPPORTED)
// or a memory/execution error; the guest PC is left at the stopping point.
static inline UINT64
EmuHostRdtsc (
    VOID
    )
{
    UINT32 Lo, Hi;
    __asm__ __volatile__ ("rdtsc" : "=a"(Lo), "=d"(Hi));
    return ((UINT64)Hi << 32) | (UINT64)Lo;
}

EFI_STATUS
EFIAPI
PpcRunGuest (
    IN  UINT32  MaxInstructions,
    IN  BOOLEAN LogUnsupported,
    OUT UINTN*  ExecutedCount
    )
{
    UINTN Executed = 0;
    g_C13FinderToc = 0;
    g_C13HandoffPc = 0;
    g_C13JmpN = 0;
    g_C13TraceN = 0;
    g_C13StepN = 0;
    g_C13StopN = 0;
    g_C14RmCalls = 0;
    g_C14RmMisses = 0;
    g_C14RmLogged = 0;
    g_C14ThrowN = 0;
    g_C14CatchN = 0;
    g_C14SysEnvN = 0;
    g_C14BsArmed = 0;
    g_C14BsN = 0;
    g_C14BsNullN = 0;
    g_C14BsLate = 0;
    g_C14Bf0NullN = 0;
    g_C14BsBad = 0;
    g_C14NextThreadId = 0;
    g_C14ThreadNewLogN = 0;
    g_C14ThreadLogN = 0;
    g_C14MmDeadN = 0;
    g_C14PbGciN = 0;
    g_C14NewWinN = 0;
    g_C14PurgeN = 0;
    g_C14SzfsN = 0;
    g_C14GnpN = 0;
    g_C15WatchN = 0;
    g_C15DrawLogN = 0;
    g_C15UpdQueued = 0;
    g_C15NewMenuN = 0;
    g_C15NmTraceLeft = 0;
    g_C15NmTraceDone = 0;
    g_C15NmTraceN = 0;
    g_C15TrapSeeded = 0;
    g_C15WildMask = 0;
    g_C15M68MemLog = 0;
    g_C15M68ResLog = 0;
    g_C15PbWaitN = 0;
    g_C15B578N = 0;
    g_C15Bb00N = 0;
    g_C15R31DeadN = 0;
    g_C15R30TwoN = 0;
    g_C15PrevPc = 0;
    g_C15PrevInst = 0;
    g_C15PrevR30 = 0;
    g_C15PrevR31 = 0;

    g_C13InitReturned = 0;
    g_C13LastStepPc = 0;
    g_C13FinderInitEntry = 0;
    g_C13FinderInitToc = 0;
    g_C13FinderMainEntry = 0;
    g_C13FinderMainToc = 0;
    g_C9ListEntryN = 0;
    g_C9LowCallN = 0;
    g_C9NullNativeN = 0;
    g_C9NullStrN = 0;
    g_C9PadWidthN = 0;
    g_C9PadClampN = 0;
    g_C9FmtBadN = 0;
    g_C9VfNullN = 0;
    g_C9VfEntryN = 0;
    g_C9FmtPtr = 0;
    g_C9TvN = 0;
    g_C9TvBadN = 0;
    g_C9TvSlotWN = 0;
    g_C9CtrBadN = 0;
    g_C9NullFmtN = 0;
    g_C9Desc228N = 0;
    UINTN TailStart = 0;
    UINTN TailCount = 0;
    static UINT32 TailPc[4096];
    static UINT32 TailInst[4096];
    // static UINT32 TailNext[4096];
    // static UINT32 TailR28[4096], TailR8[4096], TailR17[4096], TailLr[4096];
    // static UINT32 TailR24[4096], TailR27[4096], TailR7[4096], TailR5[4096];
    // static UINT32 TailR15[4096], TailR16[4096], TailCr[4096], TailR29[4096], TailCtr[4096];
    static UINT32 PcsDumped = 0;
    static UINT32 TraceDumped = 0;
    static UINT32 StoreProbed = 0;
    static UINT32 RamProbed = 0;
    static UINT32 HelperDumped = 0;
    static UINT32 BadR1N = 0;
static UINT32 FlushFirstBad = 0;
    static UINT32 FlushSlotN = 0;
    static UINT32 DbgJumpDumps = 0;
    static UINT32 WalkTabDumps = 0;
    static UINT32 PcBootProcLockWord = 0;
    static UINT32 AutoResumed = 0;
    static UINT32 ParserFeed = 0xFFFFFFFFu;
    static BOOLEAN AutoResumeArmed = TRUE;
    static BOOLEAN AutoResumeLoading = FALSE;
static UINT32 TailCrawled = 0;
static UINT32 DbgBaseProbed = 0;
static UINT32 ExtDumped = 0;
static UINT32 GcPathed = 0;
static UINT32 GoProbed = 0;
static UINT32 FpCtxProbed = 0;
static UINT32 SmfShims = 0;
// SMFSHIM: re-enable cautiously. Avoid touching 0x76E4..0x7800 range.
static UINT32 g_SmfShimEnable = 1;
static UINT32 TaskDispProbed = 0;
static UINT32 RegSyscallSeen = 0;
    static UINT32 PmdWalked = 0;
    static UINT32 PmdArrDump = 0;
    static UINT32 PmdFixed = 0;
    static UINT32 Dr68KLowProbed = 0;
    static UINT32 Dr68KLast = 0;
    static UINT32 DrA025Probe = 0;
    static UINT32 DrBaseDrift = 0;
    static UINT32 DrHnfoSeeded = 0;
    static UINT32 DrHnfoProbed = 0;
    static UINT32 DrLowMarchProbed = 0;
    static UINT32 DrHandoffJmpProbed = 0;
    static UINT32 DrOsInjected = 0;
    static UINT32 DrC68kTrapRequest = 0;
    static UINT32 DrWildTrapProbed = 0;
    static UINT32 DrTrapDecide = 0;
    static UINT32 DrTrapDecideB = 0;
    // Post-inject 68K boot-step trace buffer (see the BOOTSTEP recorder below).
    static UINT32 BootStepIdx = 0;
    static UINT32 BootStepDumpDone = 0;
    static UINT32 BootStepPc[1024];
    static UINT32 BootStepOp[1024];
    static UINT32 BootStepPpc[1024];
    // 68K A-line trap call tracer (see TRAPTR recorder below).
    static UINT32 TrapTraceIdx = 0;
    static UINT32 TrapTraceDumpDone = 0;
    static UINT32 TrapTraceDumpedApex = 0;
    static UINT32 TrapTracePc[256];
    static UINT32 TrapTraceOp[256];
    static UINT32 TrapTraceD0[256];
    static UINT32 TrapTraceA0[256];
    static UINT32 TrapTracePpc[256];
    // Suppress the DEC decrementer preempt during the boot critical section
    // (until the 68K emulator genuinely starts its first dispatch at
    // 0x40B67C60). Without this, a DEC tick that fires before the 68K boot
    // task's ECB context exists triggers an early task-switch that restores a
    // garbage 68K PC (r24=[ECB+0x1C4]=0xFFFFFFFF) and the boot rescues before
    // the emulator-start KCall can establish the 68K boot context.
      
  
    static UINT32 CallTblProbed = 0;
    static UINT32 SyscallDispatchProbed = 0;
    static UINT32 SchedBodyProbes = 0;
    static UINT32 WalkProbed = 0;
    static UINT32 PutsProbed = 0;
    static UINT32 g_DumpNkDispatch = 0;
    static CHAR16 PutsBuf[512];
    static UINT32 HandoffChainProbed = 0;
    static UINT32 IrqRetProbed = 0;
    static UINT32 SchedEntryProbed = 0;
    static UINT32 TqProbe = 0;
    static UINT32 FreqProbe = 0;
    
    if (ExecutedCount == NULL) {
        return EFI_INVALID_PARAMETER;
    }
    g_PpcContext.ExceptionPending = 0;
    // PHASE A.5: profile KernelData reads from the moment the guest starts;
    // PpcKdProfileDump() reports the consumed offsets at the 68K handoff.
    g_KdProfileEnabled = TRUE;
    // MaxInstructions == 0 means run indefinitely until error or halt.
    while (MaxInstructions == 0 || Executed < MaxInstructions) {
        UINT32 Current;
        UINT32 Instr;
        /* Host Memory Manager import stub: dispatch to the host handler and
           resume at the caller's `bl` return slot instead of running the
           placeholder `blr` in guest RAM. Must run before the fetch below. */
        if (g_PpcContext.Pc >= NAT_MEM_STUB_CODE &&
            g_PpcContext.Pc < NAT_MEM_STUB_CODE + NAT_MEM_MAXSTUB * 4u) {
            NatMemDispatchStub (g_PpcContext.Pc);
            Executed++;
            continue;
        }
        /* Some callers jump to the TVector descriptor address directly
           (not the code word inside it). Treat desc-range PCs as stubs. */
        if (g_PpcContext.Pc >= NAT_MEM_STUB_BASE &&
            g_PpcContext.Pc < NAT_MEM_STUB_BASE + NAT_MEM_MAXSTUB * 8u &&
            ((g_PpcContext.Pc - NAT_MEM_STUB_BASE) % 8u) == 0u) {
            UINT32 _di = (g_PpcContext.Pc - NAT_MEM_STUB_BASE) / 8u;
            if (_di < NatMemStubCount) {
                NatMemDispatchStub (NAT_MEM_STUB_CODE + _di * 4u);
                Executed++;
                continue;
            }
        }
        if (g_PpcContext.Pc == C13_INIT_SENTINEL && g_C13JmpN != 0u) {
            UINT32 Table = CpuRead32((g_C13FinderMainToc != 0 ? g_C13FinderMainToc : g_C13FinderToc) - 0x63E8u);
            g_C13InitReturned = 1;
            Print(L"C13INITRET[0] r3=0x%08x table=0x%08x t0_start=0x%08x t0_end=0x%08x\n",
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  Table,
                  CpuRead32(Table + 0x08u),
                  CpuRead32(Table + 0x0Cu));
            g_PpcContext.Gpr[1] = C13_FINDER_STACK;
            g_PpcContext.Gpr[2] = g_C13FinderMainToc;
            g_PpcContext.Lr = C13_RETURN_SENTINEL;
            g_PpcContext.Pc = g_C13FinderMainEntry;
            g_C14BsArmed = 1u;
            C15SeedToolTraps ();
            Print(L"C13FINDERJMP[0] pc=0x%08x lr=0x%08x r1=0x%08x r2=0x%08x dlg=0x%08x finder=0x%08x size=0x%x\n",
                  g_PpcContext.Pc, (UINT32)g_PpcContext.Lr,
                  C13_FINDER_STACK, g_C13FinderMainToc, g_C9NewDlgPtr,
                  g_PpcContext.Gpr[30] & 0xFFFFFFFFu, /* best-effort: not preserved */
                  0u);
            continue;
        }
        if (g_C9ResUpp != 0u &&
            (g_PpcContext.Pc & 0xFFFF0000u) == 0x4E750000u &&
            g_PpcContext.Lr >= 0x0055C000u &&
            g_PpcContext.Lr <= 0x0055EFFFu) {
            if (g_C9StubRetN == 0u) {
                Print(L"C9STUBRET[0] pc=0x%x lr=0x%x\n",
                      (UINTN)g_PpcContext.Pc, (UINTN)g_PpcContext.Lr);
            }
            g_C9StubRetN++;
            g_PpcContext.Pc = g_PpcContext.Lr;
            g_PpcContext.Ctr = g_PpcContext.Lr;
        }
        Instr = CpuRead32(g_PpcContext.Pc);
        Current = g_PpcContext.Pc;
        if (g_C13JmpN != 0 && Current == C13_RETURN_SENTINEL && g_C13StopN == 0u) {
            UINT32 R3v = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
            UINT32 Di;
            Print(L"C13RETURN[0] pc=0x%08x lr=0x%08x r2=0x%08x r3=0x%08x inst=0x%08x\n",
                  Current, g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                  R3v, Instr);
            Print(L"C14RMCOUNT calls=%u misses=%u logged=%u\n",
                  g_C14RmCalls, g_C14RmMisses, g_C14RmLogged);
            for (Di = 0; Di < 64u; Di += 16u) {
                UINT32 B = R3v + Di;
                UINT8 Bb[16];
                CHAR16 Ascii[17];
                UINTN Ai2;
                for (Ai2 = 0; Ai2 < 16u; Ai2++) {
                    Bb[Ai2] = NatMemRead8(B + (UINT32)Ai2);
                    Ascii[Ai2] = (Bb[Ai2] >= 0x20u && Bb[Ai2] <= 0x7Eu) ? (CHAR16)Bb[Ai2] : L'.';
                }
                Ascii[16] = 0;
                Print(L"C13RETURNDUMP[%u] %08x: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x  %s\n",
                      (UINT64)(Di / 16u), B,
                      Bb[0], Bb[1], Bb[2], Bb[3], Bb[4], Bb[5], Bb[6], Bb[7],
                      Bb[8], Bb[9], Bb[10], Bb[11], Bb[12], Bb[13], Bb[14], Bb[15],
                      Ascii);
            }
            g_C13StopN = 1;
            if (ExecutedCount != NULL) { *ExecutedCount = Executed; }
            return EFI_SUCCESS;
        }
        /* H-C530: unblock Finder's stuck async FileMgr ioResult>0 wait loop
           at 0x2400EA14 (455/463 PPCSAMPLE hits = 98.3% of Finder CPU). */
        if (g_C13JmpN != 0 && Current == 0x2400EA14u) {
            UINT32 Pb = g_PpcContext.Gpr[28] & 0xFFFFFFFFu;
            if (Pb >= 0x1000u) {
                INT16 IoRes = (INT16)NatMemRead16 (Pb + 0x10u);
                if (IoRes > 0) {
                    if (g_C15PbWaitN < 8u) {
                        Print (L"C15PBWAIT[%u] pb=0x%08x ioRes=%d vref=%d dir=%u lr=0x%08x\n",
                               g_C15PbWaitN, Pb, (INT32)IoRes,
                               (INT32)(INT16)NatMemRead16 (Pb + 0x16u),
                               CpuRead32 (Pb + 0x30u),
                               g_PpcContext.Lr & 0xFFFFFFFFu);
                    }
                    g_C15PbWaitN++;
                    NatMemWrite16 (Pb + 0x10u, 0xFFD5u); /* fnfErr = -43 */
                }
            }
        }
        if (g_C13JmpN != 0 &&
            (Current == 0x0000BA20u || Current == 0x0000BA28u) &&
            g_C13TraceN < 32u) {
            Print(L"C13BA20[%u] pc=0x%08x lr=0x%08x r2=0x%08x r3=0x%08x\n",
                  (UINT64)g_C13TraceN, Current,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu);
            g_C13TraceN++;
        }
        if (g_C13JmpN != 0 && g_C15DrawLogN < 48u && g_C15WatchN != 0u) {
            UINT32 Wi;
            for (Wi = 0; Wi < g_C15WatchN; Wi++) {
                if (Current == g_C15WatchPc[Wi]) {
                    Print(L"C15DRAW[%u] name=%a lr=0x%08x r3=0x%08x r4=0x%08x\n",
                          g_C15DrawLogN,
                          g_C15WatchName[Wi],
                          g_PpcContext.Lr & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[4] & 0xFFFFFFFFu);
                    if (g_C15UpdQueued < 4u &&
                        NatMemNameEq(g_C15WatchName[Wi], "ShowWindow") &&
                        (g_PpcContext.Gpr[3] & 0xFFFFFFFFu) != 0u) {
                        UINT32 Win = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
                        C11EvtEnqueue (6u, Win, 0u, 0u);
                        Print(L"C15EVQ[%u] updateEvt win=0x%08x lr=0x%08x\n",
                              g_C15UpdQueued, Win,
                              g_PpcContext.Lr & 0xFFFFFFFFu);
                        g_C15UpdQueued++;
                    }
                    if (g_C15NmTraceDone == 0u &&
                        NatMemNameEq(g_C15WatchName[Wi], "NewMenu")) {
                        g_C15NmTraceDone = 1u;
                        g_C15NmTraceLeft = 48u;
                        g_C15NmTraceN = 0u;
                    }
                    g_C15DrawLogN++;
                    break;
                }
            }
        }
        if (g_C15NmTraceLeft != 0u) {
            Print(L"C15NM[%u] pc=0x%08x ins=0x%08x lr=0x%08x ctr=0x%08x r3=0x%08x r4=0x%08x r12=0x%08x\n",
                  g_C15NmTraceN, Current, CpuRead32(Current),
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Ctr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[12] & 0xFFFFFFFFu);
            g_C15NmTraceN++;
            g_C15NmTraceLeft--;
        }
        if (g_C13JmpN != 0 && g_C14ThrowN < 8u && Current == 0x2416A964u) {
            UINT32 Err = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
            UINT32 Fp = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            UINT32 Bt[4] = { 0u, 0u, 0u, 0u };
            UINT32 Bi;
            for (Bi = 0; Bi < 4u && Fp != 0u && Fp <= 0xFFFFFFF0u; Bi++) {
                UINT32 NextFp = 0u;
                if (!C14SafeRead32 (Fp, &NextFp)) break;
                if (NextFp != 0u && NextFp <= 0xFFFFFFF0u) {
                    (VOID)C14SafeRead32 (NextFp + 8u, &Bt[Bi]);
                }
                if (NextFp <= Fp) break;
                Fp = NextFp;
            }
            Print(L"C14THROW[%u] err=%d(0x%08x) lr=0x%08x bt=%08x/%08x/%08x/%08x r4=0x%08x r5=0x%08x r2=0x%08x\n",
                  g_C14ThrowN,
                  (INT32)Err, Err,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  Bt[0], Bt[1], Bt[2], Bt[3],
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu);
            g_C14ThrowN++;
        }
        if (g_C13JmpN != 0 && g_C14CatchN < 8u && Current == 0x24125728u) {
            UINT32 Caught = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
            UINT32 Val = NatMemRead32(Caught);
            Print(L"C14CATCH[%u] r3=0x%08x err=0x%08x lr=0x%08x\n",
                  g_C14CatchN, Caught, Val, g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C14CatchN++;
        }
        if (g_C15B578N != 0u) {
            UINT32 CurR30 = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
            UINT32 CurR31 = g_PpcContext.Gpr[31] & 0xFFFFFFFFu;
            if (CurR31 == 0xDEADBEEFu && g_C15PrevR31 != 0xDEADBEEFu && g_C15R31DeadN < 8u) {
                Print(L"C15R31DEAD[%u] prev=0x%08X(0x%08X) pc=0x%08X(0x%08X) lr=0x%08X r1=0x%08X r30=0x%08X r31_was=0x%08X\n",
                      g_C15R31DeadN, g_C15PrevPc, g_C15PrevInst, Current, Instr,
                      g_PpcContext.Lr & 0xFFFFFFFFu, g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                      CurR30, g_C15PrevR31);
                g_C15R31DeadN++;
            }
            if (CurR30 == 0x00000002u && g_C15PrevR30 != 0x00000002u && g_C15R30TwoN < 8u) {
                Print(L"C15R30TWO[%u] prev=0x%08X(0x%08X) pc=0x%08X(0x%08X) lr=0x%08X r1=0x%08X r31=0x%08X r30_was=0x%08X\n",
                      g_C15R30TwoN, g_C15PrevPc, g_C15PrevInst, Current, Instr,
                      g_PpcContext.Lr & 0xFFFFFFFFu, g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                      CurR31, g_C15PrevR30);
                g_C15R30TwoN++;
            }
            g_C15PrevPc = Current;
            g_C15PrevInst = Instr;
            g_C15PrevR30 = CurR30;
            g_C15PrevR31 = CurR31;
        }
        if (g_C14BsArmed != 0u && Current == 0x2402B578u && g_C15B578N < 8u) {
            UINT32 R3 = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
            UINT32 Vtbl = 0u;
            (VOID)C14SafeRead32 (R3, &Vtbl);
            Print(L"C15B578[%u] lr=0x%08X r1=0x%08X r3=0x%08X vtbl=0x%08X\n",
                  g_C15B578N,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                  R3, Vtbl);
            g_C15B578N++;
        }
        if (g_C14BsArmed != 0u && Current == 0x2402BB00u && g_C15Bb00N < 8u) {
            UINT32 R31 = g_PpcContext.Gpr[31] & 0xFFFFFFFFu;
            UINT32 R30 = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
            UINT32 SavedLr = 0u;
            UINT32 Vtbl = 0u;
            if (R31 <= 0xFFFFFD73u) {
                (VOID)C14SafeRead32 (R31 + 0x288u, &SavedLr);
            }
            (VOID)C14SafeRead32 (R30, &Vtbl);
            Print(L"C15BB00[%u] r31=0x%08X r30=0x%08X savedlr=0x%08X vtbl=0x%08X\n",
                  g_C15Bb00N, R31, R30, SavedLr, Vtbl);
            g_C15Bb00N++;
        }
        if (g_C14BsArmed != 0u && Current == 0x408EF254u &&
            (g_PpcContext.Lr & 0xFFFFFFFFu) == 0xDEADBEEFu) {
            UINT32 R8 = g_PpcContext.Gpr[8] & 0xFFFFFFFFu;
            UINT32 OrigR1 = (R8 <= 0xFFFFFF8Fu) ? (R8 + 0x70u) : 0u;
            UINT32 SavedLr = 0u;
            if (OrigR1 != 0u && OrigR1 <= 0xFFFFFFF7u) {
                (VOID)C14SafeRead32 (OrigR1 + 8u, &SavedLr);
            }
            if (g_C14MmDeadN < 12u) {
                Print(L"C14MMDEAD[%u] r3=0x%08x r4=0x%08x r5=0x%08x r8=0x%08x r2=0x%08x savedlr=0x%08x\n",
                      g_C14MmDeadN,
                      g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                      R8,
                      g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                      SavedLr);
            }
            g_C14MmDeadN++;
            if (OrigR1 != 0u && OrigR1 >= 0x50u) {
                /* H-C499: restore r13..r31 saved by 0x408EE0D4 (stmw r13,-0x4c(OrigR1-4)). */
                UINT32 Ri;
                for (Ri = 0u; Ri < 19u; Ri++) {
                    UINT32 Val = 0u;
                    if (C14SafeRead32 (OrigR1 - 0x50u + Ri * 4u, &Val)) {
                        g_PpcContext.Gpr[13u + Ri] = Val;
                    }
                }
            }
            if (OrigR1 != 0u) {
                g_PpcContext.Gpr[1] = OrigR1;
            }
            g_PpcContext.Lr = SavedLr; /* H-C492: avoid stale 0xDEADBEEF return */
            g_PpcContext.Gpr[3] = 0u;
            g_PpcContext.Pc = (SavedLr != 0u) ? SavedLr : 0x408EF260u;
            Executed++;
            continue;
        }
        if (g_C14BsArmed != 0u && Current == 0x00169D48u) {
            UINT32 Mgr = 0u;
            (VOID)C14SafeRead32 (0x0BF0u, &Mgr);
            if (Mgr == 0u) {
                if (g_C14Bf0NullN < 4u) {
                    Print(L"C14BF0NULL[%u] lr=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x\n",
                          g_C14Bf0NullN,
                          g_PpcContext.Lr & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[5] & 0xFFFFFFFFu);
                    g_C14Bf0NullN++;
                }
                g_PpcContext.Gpr[3] = 0xFFFFFD97u; /* -0x269 */
                g_PpcContext.Pc = g_PpcContext.Lr;
                Executed++;
                continue;
            }
        }
        if (g_C14BsArmed != 0u && Current == 0x001014A0u) {
            UINT32 R3 = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
            if (g_C14BsLate == 0u && Executed >= 20000000u) {
                UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                UINT32 Caller = 0u;
                UINT32 Ctx = 0u;
                UINT32 Count = 0u;
                UINT32 Table = 0u;
                if (R1 <= 0xFFFFFFA4u) {
                    (VOID)C14SafeRead32 (R1 + 0x58u, &Caller);
                }
                if (C14SafeRead32 (R3, &Ctx) && Ctx <= 0xFFFFFFC0u) {
                    (VOID)C14SafeRead32 (Ctx + 0x38u, &Count);
                    (VOID)C14SafeRead32 (Ctx + 0x3Cu, &Table);
                }
                g_C14BsLate = 1u;
                Print(L"C14BSLATE exec=%u lr=0x%08x caller=0x%08x r2=0x%08x r3=0x%08x ctx=0x%08x r4=0x%08x r5=0x%08x count=0x%08x table=0x%08x\n",
                      (UINT32)Executed,
                      g_PpcContext.Lr & 0xFFFFFFFFu,
                      Caller,
                      g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                      R3,
                      Ctx,
                      g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                      Count,
                      Table);
            }
            if (R3 == 0u) {
                if (g_C14BsNullN < 8u) {
                    UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                    UINT32 Caller = 0u;
                    if (R1 <= 0xFFFFFFA4u) {
                        (VOID)C14SafeRead32 (R1 + 0x58u, &Caller);
                    }
                    Print(L"C14BSNULL[%u] lr=0x%08x caller=0x%08x r4=0x%08x r5=0x%08x r2=0x%08x\n",
                          g_C14BsNullN,
                          g_PpcContext.Lr & 0xFFFFFFFFu,
                          Caller,
                          g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[2] & 0xFFFFFFFFu);
                    g_C14BsNullN++;
                }
                g_PpcContext.Gpr[3] = 0xFFFFE989u; /* -0x1677 */
                g_PpcContext.Pc = g_PpcContext.Lr;
                Executed++;
                continue;
            }
            if (g_C14BsBad == 0u && g_C14BsN < 8u) {
                UINT32 Lr = g_PpcContext.Lr & 0xFFFFFFFFu;
                UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
                UINT32 R4 = g_PpcContext.Gpr[4] & 0xFFFFFFFFu;
                UINT32 R5 = g_PpcContext.Gpr[5] & 0xFFFFFFFFu;
                UINT32 R6 = g_PpcContext.Gpr[6] & 0xFFFFFFFFu;
                UINT32 Ctx = 0u;
                UINT32 Count = 0u;
                UINT32 Table = 0u;
                if (C14SafeRead32 (R3, &Ctx) && Ctx <= 0xFFFFFFC0u) {
                    (VOID)C14SafeRead32 (Ctx + 0x38u, &Count);
                    (VOID)C14SafeRead32 (Ctx + 0x3Cu, &Table);
                }
                Print(L"C14BS[%u] lr=0x%08x r2=0x%08x r3=0x%08x ctx=0x%08x r4=0x%08x r5=0x%08x r6=0x%08x count=0x%08x table=0x%08x\n",
                      g_C14BsN, Lr, R2, R3, Ctx, R4, R5, R6, Count, Table);
                g_C14BsN++;
                if (Count > 0x10000u) {
                    g_C14BsBad = 1u;
                    Print(L"C14BSBAD\n");
                }
            }
        }
        if (g_C13JmpN != 0 && Current >= C13_FINDER_LO && Current < C13_FINDER_HI &&
            g_C13StepN < 24u && Current != g_C13LastStepPc) {
            Print(L"C13STEP[%u] pc=0x%08x inst=0x%08x lr=0x%08x r2=0x%08x r3=0x%08x\n",
                  (UINT64)g_C13StepN, Current, Instr,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu);
            g_C13LastStepPc = Current;
            g_C13StepN++;
        }
        if (g_C9JtCtxN != 0u) {
            g_C9PcRing[g_C9PcN & 63u] = Current;
            g_C9PcN++;
        }
        if (Current == 0x4090A658u) {
            UINTN Ai;
            Print(L"C9A658[0] r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x "
                  L"r4=0x%08x r5=0x%08x r11=0x%08x r12=0x%08x "
                  L"lr=0x%08x ctr=0x%08x\n",
                  (UINTN)g_PpcContext.Gpr[0], (UINTN)g_PpcContext.Gpr[1],
                  (UINTN)g_PpcContext.Gpr[2], (UINTN)g_PpcContext.Gpr[3],
                  (UINTN)g_PpcContext.Gpr[4], (UINTN)g_PpcContext.Gpr[5],
                  (UINTN)g_PpcContext.Gpr[11], (UINTN)g_PpcContext.Gpr[12],
                  (UINTN)g_PpcContext.Lr, (UINTN)g_PpcContext.Ctr);
            Print(L"C9A658MEM");
            for (Ai = 0; Ai < 12u; Ai++) {
                Print(L" %08x", (UINTN)CpuRead32(Current - 8u + Ai * 4u));
            }
            Print(L"\n");
            g_C9A658N++;
        }
        if ((Current == 0x00110F38u || Current == 0x00110FFCu) &&
            (g_PpcContext.Gpr[27] & 0xFFFFFFFFu) > 0x00100000u) {
            if (g_C9PadClampN < 4u) {
                Print(L"C9PADCLAMP[%u] pc=0x%x r18=0x%x r19=0x%x "
                      L"r27=0x%x r31=0x%x\n",
                      (UINT64)g_C9PadClampN, (UINTN)Current,
                      (UINTN)g_PpcContext.Gpr[18],
                      (UINTN)g_PpcContext.Gpr[19],
                      (UINTN)g_PpcContext.Gpr[27],
                      (UINTN)g_PpcContext.Gpr[31]);
            }
            g_C9PadClampN++;
            g_PpcContext.Gpr[27] = 0;
        }
        if (Current == 0x00110FFCu && g_C9PadWidthN < 4u) {
            Print(L"C9PADWIDTH[%u] r16=0x%x r18=0x%x r19=0x%x r27=0x%x "
                  L"r28=0x%x r29=0x%x r31=0x%x lr=0x%x\n",
                  (UINT64)g_C9PadWidthN, (UINTN)g_PpcContext.Gpr[16],
                  (UINTN)g_PpcContext.Gpr[18], (UINTN)g_PpcContext.Gpr[19],
                  (UINTN)g_PpcContext.Gpr[27], (UINTN)g_PpcContext.Gpr[28],
                  (UINTN)g_PpcContext.Gpr[29], (UINTN)g_PpcContext.Gpr[31],
                  (UINTN)g_PpcContext.Lr);
            g_C9PadWidthN++;
        }
        if ((g_PpcContext.Ctr & 0xFFFFFFFFu) == 0x0010F56Cu &&
            g_C9CtrBadN < 6u) {
            Print(L"C9CTRBAD[%u] pc=0x%x lr=0x%x r2=0x%x r3=0x%x "
                  L"r4=0x%x r5=0x%x r30=0x%x\n",
                  (UINT64)g_C9CtrBadN, (UINTN)Current,
                  (UINTN)g_PpcContext.Lr, (UINTN)g_PpcContext.Gpr[2],
                  (UINTN)g_PpcContext.Gpr[3], (UINTN)g_PpcContext.Gpr[4],
                  (UINTN)g_PpcContext.Gpr[5], (UINTN)g_PpcContext.Gpr[30]);
            g_C9CtrBadN++;
        }
        if (Current >= 0x0011E700u && Current < 0x0011EA00u &&
            (g_PpcContext.Gpr[0] & 0xFFFFFFFFu) == 0x0010F56Cu &&
            g_C9TvBadN < 6u) {
            Print(L"C9TVBAD[%u] pc=0x%x lr=0x%x r2=0x%x r3=0x%x "
                  L"r4=0x%x r5=0x%x r30=0x%x\n",
                  (UINT64)g_C9TvBadN, (UINTN)Current,
                  (UINTN)g_PpcContext.Lr, (UINTN)g_PpcContext.Gpr[2],
                  (UINTN)g_PpcContext.Gpr[3], (UINTN)g_PpcContext.Gpr[4],
                  (UINTN)g_PpcContext.Gpr[5], (UINTN)g_PpcContext.Gpr[30]);
            g_C9TvBadN++;
        }
        if ((Current == 0x0011E780u || Current == 0x0011E8D0u) &&
            g_C9TvN < 8u) {
            Print(L"C9TVJUMP[%u] pc=0x%x ctr=0x%x r3=0x%x r4=0x%x "
                  L"r5=0x%x r12=0x%x r2=0x%x lr=0x%x\n",
                  (UINT64)g_C9TvN, (UINTN)Current,
                  (UINTN)g_PpcContext.Ctr, (UINTN)g_PpcContext.Gpr[3],
                  (UINTN)g_PpcContext.Gpr[4], (UINTN)g_PpcContext.Gpr[5],
                  (UINTN)g_PpcContext.Gpr[12], (UINTN)g_PpcContext.Gpr[2],
                  (UINTN)g_PpcContext.Lr);
            g_C9TvN++;
        }
        if (Current == 0x0010F56Cu &&
            (g_PpcContext.Gpr[30] & 0xFFFFFFFFu) >= 0xFFFF0000u) {
            if (g_C9NullFmtN < 4u) {
                Print(L"C9VFREDIR[%u] lr=0x%x ctr=0x%x r1=0x%x r3=0x%x "
                      L"r30=0x%x r2=0x%x\n",
                      (UINT64)g_C9NullFmtN, (UINTN)g_PpcContext.Lr,
                      (UINTN)g_PpcContext.Ctr,
                      (UINTN)g_PpcContext.Gpr[1],
                      (UINTN)g_PpcContext.Gpr[3],
                      (UINTN)g_PpcContext.Gpr[30],
                      (UINTN)g_PpcContext.Gpr[2]);
            }
            g_C9NullFmtN++;
            g_PpcContext.Gpr[3] = 0;
            g_PpcContext.Pc = 0x0011130Cu;
            continue;
        }
        if (Current >= 0x0010F500u && Current < 0x0010F5A0u &&
            g_C9VfEntryN < 12u) {
            Print(L"C9VFENTER pc=0x%x lr=0x%x r1=0x%x r2=0x%x r3=0x%x "
                  L"r4=0x%x r5=0x%x r12=0x%x r30=0x%x r31=0x%x ctr=0x%x\n",
                  (UINTN)Current, (UINTN)g_PpcContext.Lr,
                  (UINTN)g_PpcContext.Gpr[1], (UINTN)g_PpcContext.Gpr[2],
                  (UINTN)g_PpcContext.Gpr[3], (UINTN)g_PpcContext.Gpr[4],
                  (UINTN)g_PpcContext.Gpr[5], (UINTN)g_PpcContext.Gpr[12],
                  (UINTN)g_PpcContext.Gpr[30],
                  (UINTN)g_PpcContext.Gpr[31], (UINTN)g_PpcContext.Ctr);
            g_C9VfEntryN++;
        }
        if (Current == 0x0010F530u &&
            (g_PpcContext.Gpr[3] & 0xFFFFFFFFu) != 0u) {
            UINT32 Fp = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
            g_C9FmtPtr = Fp;
            if (g_C9VfEntryN < 4u) {
                Print(L"C9VFENTRY[%u] fmt=0x%x lr=0x%x w0=%08x w1=%08x "
                      L"w2=%08x w3=%08x\n",
                      (UINT64)g_C9VfEntryN, Fp, (UINTN)g_PpcContext.Lr,
                      CpuRead32(Fp), CpuRead32(Fp + 4u),
                      CpuRead32(Fp + 8u), CpuRead32(Fp + 12u));
            }
            g_C9VfEntryN++;
        }
        if (Current == 0x0010F530u &&
            (g_PpcContext.Gpr[3] & 0xFFFFFFFFu) == 0u) {
            if (g_C9VfNullN < 4u) {
                Print(L"C9VFNULL[%u] lr=0x%x r4=0x%x r5=0x%x r1=0x%x "
                      L"r30=0x%x\n",
                      (UINT64)g_C9VfNullN, (UINTN)g_PpcContext.Lr,
                      (UINTN)g_PpcContext.Gpr[4],
                      (UINTN)g_PpcContext.Gpr[5],
                      (UINTN)g_PpcContext.Gpr[1],
                      (UINTN)g_PpcContext.Gpr[30]);
            }
            g_C9VfNullN++;
            g_PpcContext.Gpr[3] = 0;
            g_PpcContext.Pc = g_PpcContext.Lr;
            continue;
        }
        if (Current == 0x00110C64u && g_C9FmtBadN < 2u) {
            UINT32 Fp = g_PpcContext.Gpr[27] & 0xFFFFFFFFu;
            UINT32 Ap = g_PpcContext.Gpr[21] & 0xFFFFFFFFu;
            Print(L"C9FMTBAD[%u] fmt=0x%x gfmt=0x%x w0=%08x w1=%08x "
                  L"w2=%08x w3=%08x argp=0x%x a0=%08x a1=%08x a2=%08x "
                  L"r18=0x%x r19=0x%x r28=0x%x\n",
                  (UINT64)g_C9FmtBadN, Fp, g_C9FmtPtr, CpuRead32(Fp),
                  CpuRead32(Fp + 4u), CpuRead32(Fp + 8u),
                  CpuRead32(Fp + 12u), (UINTN)g_PpcContext.Gpr[4], Ap,
                  CpuRead32(Ap), CpuRead32(Ap + 4u),
                  (UINTN)g_PpcContext.Gpr[18],
                  (UINTN)g_PpcContext.Gpr[19],
                  (UINTN)g_PpcContext.Gpr[28]);
            g_C9FmtBadN++;
        }
        if (Current == 0x00110C68u &&
            ((g_PpcContext.Gpr[31] & 0xFFFFFFFFu) == 0u ||
             (g_PpcContext.Gpr[31] & 0xFFFFFFFFu) == 0xFFFF0000u)) {
            PpcWriteGuestByte(0x0000AFF8u, 0);
            g_PpcContext.Gpr[31] = 0x0000AFF8u;
            if (g_C9NullStrN < 4u) {
                Print(L"C9NULLSTR[%u] lr=0x%x r3=0x%x r4=0x%x r25=0x%x "
                      L"r27=0x%x\n",
                      (UINT64)g_C9NullStrN, (UINTN)g_PpcContext.Lr,
                      (UINTN)g_PpcContext.Gpr[3],
                      (UINTN)g_PpcContext.Gpr[4],
                      (UINTN)g_PpcContext.Gpr[25],
                      (UINTN)g_PpcContext.Gpr[27]);
            }
            g_C9NullStrN++;
        }
        if (Current == 0x00010004u &&
            (g_PpcContext.Gpr[3] & 0xFFFFFFFFu) == 0u) {
            if (g_C9NullNativeN < 4u) {
                Print(L"C9NULLNATIVE[%u] lr=0x%x r3=0 r4=0x%x r5=0x%x "
                      L"r12=0x%x r2=0x%x\n",
                      (UINT64)g_C9NullNativeN, (UINTN)g_PpcContext.Lr,
                      (UINTN)g_PpcContext.Gpr[4],
                      (UINTN)g_PpcContext.Gpr[5],
                      (UINTN)g_PpcContext.Gpr[12],
                      (UINTN)g_PpcContext.Gpr[2]);
            }
            g_C9NullNativeN++;
            g_PpcContext.Pc = g_PpcContext.Lr;
            g_PpcContext.Gpr[3] = g_PpcContext.Gpr[5] & 0xFFFFFFFFu;
            continue;
        }
        if (Current == 0x00010004u && g_C9ListEntryN == 0u) {
            g_C9LowCallN = 0;
        }
        if (Current == 0x00010004u && g_C9LowCallN < 4u) {
            UINT32 Cb = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 Ck;
            Print(L"C9LOWCALL[%u] lr=0x%x r3=0x%x r4=0x%x r5=0x%x "
                  L"r12=0x%x r2=0x%x\n",
                  (UINT64)g_C9LowCallN, (UINTN)g_PpcContext.Lr,
                  (UINTN)g_PpcContext.Gpr[3], (UINTN)g_PpcContext.Gpr[4],
                  (UINTN)g_PpcContext.Gpr[5], (UINTN)g_PpcContext.Gpr[12], Cb);
            for (Ck = 0; Ck < 3u; Ck++) {
                UINT32 Cbase = Cb + (Ck == 0u ? 0xFFFFFE30u :
                                     (Ck == 1u ? 0u : 0x1D0u));
                UINT32 Cc = CpuRead32(Cbase + 0x1F30u);
                UINT32 Cl = CpuRead32(Cbase + 0x26E8u);
                Print(L"C9LOWCALL[%u] base=0x%x cnt=0x%x lst=0x%x lst2=0x%x\n",
                      (UINT64)g_C9LowCallN, Cbase, Cc, Cl,
                      CpuRead32(Cbase + 0x2708u));
                if (Cl >= 0x00700000u && Cl < 0x00800000u) {
                    Print(L"C9LOWCALL[%u] e=%08x,%08x,%08x\n",
                          (UINT64)g_C9LowCallN, CpuRead32(Cl),
                          CpuRead32(Cl + 4u), CpuRead32(Cl + 8u));
                }
            }
            g_C9LowCallN++;
        }
        if (Current == 0x00010014u && g_C9ListEntryN < 4u) {
            UINT32 Lr3 = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
            UINT32 Lr2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 Lr5 = g_PpcContext.Gpr[5] & 0xFFFFFFFFu;
            Print(L"C9LISTENTRY[%u] r3=0x%x key=0x%x idx=0x%x r2=0x%x "
                  L"lists=0x%x,0x%x counts=0x%x\n",
                  (UINT64)g_C9ListEntryN, Lr3, CpuRead32(Lr3), Lr5, Lr2,
                  CpuRead32(Lr2 + 0x26E8u), CpuRead32(Lr2 + 0x2708u),
                  (Lr5 < 7u) ? CpuRead32(Lr2 + 0x1F30u + Lr5 * 4u) : 0u);
            if (Lr5 < 7u) {
                UINT32 Lst = CpuRead32(Lr2 + 0x26E8u + Lr5 * 4u);
                Print(L"C9LISTENTRY[%u] list=0x%x e0=%08x,%08x,%08x\n",
                      (UINT64)g_C9ListEntryN, Lst, CpuRead32(Lst),
                      CpuRead32(Lst + 4u), CpuRead32(Lst + 8u));
            }
            g_C9ListEntryN++;
        }
        if (Current == 0x0055EAB0u && g_C9BrN < 8u) {
            Print(L"C9BR[%u] pc=0x%08x prevpc=0x%08x previnst=0x%08x "
                  L"lr=0x%08x ctr=0x%08x\n",
                  g_C9BrN, Current, g_C9PrevPc, g_C9PrevInstr,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Ctr & 0xFFFFFFFFu);
            g_C9BrN++;
        }
        g_C9PrevPc = Current;
        g_C9PrevInstr = Instr;
        if (g_C9ResUpp != 0u && g_C9WneN < 16u &&
            (Current == 0x408FBB14u || Current == 0x408FBB24u)) {
            UINT32 Ep = (UINT32)(g_PpcContext.Gpr[6] & 0xFFFFFFFFu);
            if (Current == 0x408FBB14u) {
                if (!g_C9WneUppInstalled) {
                    UINT32 StubDesc = NatMemBindImport (NAT_MEM_H_WNEXT,
                                                         "WaitNextEvent");
                    UINT32 Proc = CpuRead32 (StubDesc);
                    UINT32 Upp = NatMemMakeRoutineDesc (Proc, 0x3F90u, 1u);
                    UINT32 Old = CpuRead32 (0x00000F80u);
                    CpuWrite32 (0x00000F80u, Upp);
                    g_C9WneUppInstalled = 1u;
                    Print(L"C9WNEUPP slot=0x00000F80 was=0x%08x "
                          L"stub=0x%08x proc=0x%08x upp=0x%08x\n",
                          Old, StubDesc, Proc, Upp);
                }
                Print(L"C9WNE[%u] in upp=0x%08x sleep=0x%08x ep=0x%08x "
                      L"kind=0x%04x what=0x%08x\n",
                      g_C9WneN, CpuRead32(0x00000F80u),
                      g_PpcContext.Gpr[5] & 0xFFFFFFFFu, Ep,
                      CpuRead16(Ep), CpuRead32(Ep + 8u));
            } else {
                g_C9WneN++;
                Print(L"C9WNE[%u] out ret=0x%08x ep=0x%08x kind=0x%04x "
                      L"what=0x%08x\n",
                      g_C9WneN - 1u, g_PpcContext.Gpr[3] & 0xFFFFFFFFu, Ep,
                      CpuRead16(Ep), CpuRead32(Ep + 8u));
            }
        }
        if (g_C9ResUpp != 0u && Current == 0x0055EE44u &&
            g_C9GetEvN < 16u) {
            UINT32 Toc = (UINT32)(g_PpcContext.Gpr[2] & 0xFFFFFFFFu);
            UINT32 Desc = Toc - 0x1DCu;
            g_C9GetEvN++;
            Print(L"C9GETEV[%u] desc=0x%08x w0=0x%08x w1=0x%08x "
                  L"r3=0x%08x r4=0x%08x r5=0x%08x r6=0x%08x lr=0x%08x\n",
                  g_C9GetEvN - 1u, Desc, CpuRead32(Desc), CpuRead32(Desc + 4u),
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[6] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
        }
        if (g_C9ResUpp != 0u && Current == 0x0055E6F0u &&
            g_C9EvDispN < 64u) {
            UINT32 Ep = (UINT32)(g_PpcContext.Gpr[3] & 0xFFFFFFFFu);
            g_C9EvDispN++;
            Print(L"C9EVDISP[%u] lr=0x%08x ep=0x%08x kind=0x%04x "
                  L"what=0x%08x\n",
                  g_C9EvDispN - 1u, g_PpcContext.Lr & 0xFFFFFFFFu, Ep,
                  CpuRead16(Ep), CpuRead32(Ep + 8u));
        }
        if (g_C9ResUpp != 0u && Current == 0x0055CD3Cu &&
            g_C9EvCallN < 64u) {
            g_C9EvCallN++;
            Print(L"C9EVCALL[%u] lr=0x%08x r3=0x%08x r4=0x%08x "
                  L"r5=0x%08x\n",
                  g_C9EvCallN - 1u, g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu);
        }
        if (g_C9ResUpp != 0u && Current >= 0x0055CD00u &&
            Current < 0x0055CE80u) {
            UINT32 I, Seen = 0;
            for (I = 0; I < g_C9EvMapN; I++) {
                if (g_C9EvMapPc[I] == Current) {
                    g_C9EvMapCount[I]++;
                    Seen = 1;
                    break;
                }
            }
            if (!Seen && g_C9EvMapN < 128u) {
                UINT32 N = g_C9EvMapN++;
                g_C9EvMapPc[N] = Current;
                g_C9EvMapCount[N] = 1u;
                Print(L"C9EVMAP[%u] pc=0x%08x instr=0x%08x lr=0x%08x "
                      L"r3=0x%08x\n",
                      N, Current, Instr, g_PpcContext.Lr & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[3] & 0xFFFFFFFFu);
            }
        }
        if (Current == 0x40B12754u &&
            g_PpcContext.Gpr[31] == 0x00009510u &&
            g_PpcContext.Gpr[28] == g_PpcContext.Gpr[29] &&
            g_PpcContext.Lr >= 0x40800000u && g_PpcContext.Lr < 0x50C00000u) {
            g_PpcContext.Pc = g_PpcContext.Lr & 0xFFFFFFFFu;
            Executed++;
            continue;
        }
        {
            static UINT32 StkSnapDone = 0;
            if (StkSnapDone == 0) {
                UINT32 A; UINT32 Nz = 0;
                StkSnapDone = 1;
                for (A = 0x0000FF00u; A < 0x00010000u; A += 4) {
                    UINT32 V = ((UINT32)PpcDefaultReadByte(A) << 24) |
                               ((UINT32)PpcDefaultReadByte(A + 1) << 16) |
                               ((UINT32)PpcDefaultReadByte(A + 2) << 8) |
                               PpcDefaultReadByte(A + 3);
                    if (V != 0) { Nz++; Print(L"  LOWSNAP0 %08x=%08x\n", A, V); }
                }
                Print(L"  LOWSNAP0 nonzero=%u at Executed=%u\n", Nz, Executed);
            }
        }
        {
            static UINT32 LowPromoDone = 0;
            if (LowPromoDone == 0) {
                UINT32 Lv = ((UINT32)PpcDefaultReadByte(0xFFDEu) << 24) |
                            ((UINT32)PpcDefaultReadByte(0xFFDFu) << 16) |
                            ((UINT32)PpcDefaultReadByte(0xFFE0u) << 8) |
                            PpcDefaultReadByte(0xFFE1u);
                if (Lv != 0) {
                    LowPromoDone = 1;
                    Print(L"  LOWPROMO first-nonzero [0xFFDE..0xFFE1]=%08x "
                          L"pc=%08x lastpc=%08x instr=%08x r1=%08x r24=%08x "
                          L"sdr1=%08x msr=%08x\n",
                          Lv, Current, g_LastPc, Instr,
                          g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                          g_PpcContext.Sdr1, g_PpcContext.Msr);
                }
            }
        }
        {
            static UINT32 P2PrevPc = 0;
            static UINT32 P2First = 0;
            if (g_DrNativeHandoff != 0 && P2First == 0 &&
                Current >= 0x00100000u && Current < 0x00101000u) {
                P2First = 1;
                Print(L"  P2AT100000 first entry: PPC=0x%08x prev=0x%08x "
                      L"LR=0x%08x r0=0x%08x r1=0x%08x r3=0x%08x "
                      L"[r1+8]=0x%08x [r1+0]=0x%08x [r1-4]=0x%08x CTR=0x%08x "
                      L"r24=0x%08x\n",
                      Current, P2PrevPc, g_PpcContext.Lr, g_PpcContext.Gpr[0],
                      g_PpcContext.Gpr[1], g_PpcContext.Gpr[3],
                      CpuRead32(g_PpcContext.Gpr[1] + 8),
                      CpuRead32(g_PpcContext.Gpr[1]),
                      CpuRead32(g_PpcContext.Gpr[1] - 4u),
                      g_PpcContext.Ctr, g_PpcContext.Gpr[24]);
            }
            P2PrevPc = Current;
        }
        // ---- DIAGSTUB: break the System-fork diag-stub self-loop @0x100000 ----
        // The System data fork is mirrored into low RAM (0x96000..0x2A2B0A), so
        // the ROM glue's diag target 0x100000 lands in the fork bytes there.
        // Those bytes decode as a leaf epilogue:
        //   0x100000 lwz r0,8(r1) / 0x100004 mtlr r0
        //   0x100008 lwz r31,-4(r1) / 0x10000C blr
        // The return slot [r1+8] still holds 0x100000 itself, so the stub blr's
        // to itself forever (PC=0x100008, LR=0x100000). A real boot resumes the
        // ROM's common 68K DR dispatch loop instead, so redirect the first
        // arrival there. One-shot; must run before the stub executes.
        {
            static UINT32 DiagStubIntercepted = 0;
            if (Current >= 0x00100000u && Current < 0x00100010u) {
                if (DiagStubIntercepted < 4u) {
                    DiagStubIntercepted++;
                    Print(L"  DIAGSTUB-ENTER[%u] Current=0x%08x handoff=%u steer=%u "
                          L"r1=0x%08x LR=0x%08x [r1+8]=0x%08x -> 0x40B67C60\n",
                          DiagStubIntercepted, Current, g_DrNativeHandoff, g_DrNativeSteer,
                          g_PpcContext.Gpr[1], g_PpcContext.Lr,
                          CpuRead32((g_PpcContext.Gpr[1] & 0xFFFFFFFFu) + 8u));
                }
                g_PpcContext.Lr = 0x40B67C60u;
                g_PpcContext.Pc = 0x40B67C60u;
                continue;
            }
        }
        // (session scaffold removed)
        // ---- WEDGE watchdog: post-Fix-B the guest parks DEC at 0x7FFFFFFF,
        // clears EE and idles in the 0x40B264xx/0x40B265CC wait loop with no
        // interrupt to wake it. The interpreter then stops committing entirely
        // (no SLOWI/XDELIVLONG fire) while PpcRunGuest never returns. Sample
        // the host clock once per loop iteration; when no instruction has
        // committed within ~0.5 s of host time, dump the interpreter's exact
        // position (which lets us see WHERE the guest is waiting and on what)
        // and return so main.c:804 reports the stop instead of burning wall
        // time. A slow-but-progressing guest refreshes the timestamp each
        // iteration, so only a true commit-stall trips it.
        {
            // Sample only every 4096 committed instructions: during the DR-68K
            // char-wait crawl the guest commits a stream of instructions, so a
            // per-iteration rdtsc is pure overhead; a true >10 s commit-stall
            // is still caught within one sample window.
            if ((Executed & 0xFFFu) == 0) {
                static UINT64 WedgeLastCommit = 0;
                static UINT32 WedgePrinted = 0;
                UINT64 WedgeNow = EmuHostRdtsc();
                if (WedgeLastCommit == 0) {
                    WedgeLastCommit = WedgeNow;
                } else if (WedgePrinted < 12 &&
                           (WedgeNow - WedgeLastCommit) > 32000000000ull) {
                    WedgePrinted++;
                    Print(L"  WEDGE[%u] Executed=%u PC=0x%08x Instr=0x%08x "
                          L"r1=0x%08x LR=0x%08x MSR=0x%08x DEC=0x%08x "
                          L"SRR0=0x%08x SRR1=0x%08x pend=0x%x SPRG4=0x%08x\n",
                          WedgePrinted, (UINT32)Executed, Current, Instr,
                          g_PpcContext.Gpr[1], g_PpcContext.Lr, g_PpcContext.Msr,
                          (UINT32)g_PpcContext.Spr[SPR_DEC],
                          g_PpcContext.Srr0, g_PpcContext.Srr1,
                          g_PpcContext.ExceptionPending,
                          (UINT32)g_PpcContext.Spr[272]);
                    // NOTE: a large one-shot disasm dump here perturbs the crawl
                    // wall timing badly (host-seconds of serial output at the
                    // first long gap); keep this site print-light. The disasm of
                    // 0x40B26400-0x40B265F0 was captured and analyzed: it is the
                    // NK console char-dispatch + SCC Rx poll.
                }
                WedgeLastCommit = WedgeNow;
            }
        }
// ---- SPINW / HEART watchdog: prove the guest is (or isn't) still
        // executing while silent, and pin the exact PC of a deadlock.  The fast
        // serial console means silent work can no longer be mistaken for a
        // stall, so report progress on a wall-clock-ish instruction cadence.
        // (SPINW window/counter decimated to a 1-in-64 sample: it is otherwise
        // the sole unconditional per-instruction probe left in the hot loop.)
        if ((Executed & 0x3Fu) == 0) {
            static UINT32 HeartNextInstr = 25000;
            static UINT32 HeartPrints = 0;
if (Executed >= HeartNextInstr && HeartPrints < 500) {
                UINT32 HighCount = 0;
                if (RT != NULL && RT->GetNextHighMonotonicCount != NULL) {
                    uefi_call_wrapper(RT->GetNextHighMonotonicCount, 1, &HighCount);
                }
                Print(L"  HEART Executed=%u PC=0x%08x Instr=0x%08x r1=0x%08x r3=0x%08x "
                      L"DEC=0x%08x MonoHi=0x%08x\n",
                      (UINT32)Executed, g_PpcContext.Pc, Instr,
                      g_PpcContext.Gpr[1], g_PpcContext.Gpr[3],
                      g_PpcContext.Spr[SPR_DEC], HighCount);
                HeartNextInstr += 25000;
                HeartPrints++;
            }
            // WALKTRACE: per-instruction trace of the area-conversion's
            // page-directory walk window [0x40B26000..0x40B28000], so the
            // LAST printed line before a silent freeze identifies the exact
            // freezing PPC instruction.
        }
// ---- Free-run page logger: with USE_PPC_NATIVE_DR the ROM's own
        // PPC 68K emulator drives the guest.  Log the first visit to each
        // distinct 4 KB PPC page (capped) to see where the native boot goes
        // once the C-68K intercept is removed. (Decimated to 1-in-64 samples:
        // the membership scan otherwise loops over all collected pages on
        // EVERY instruction in the hot loop.)
        if ((Executed & 0x3Fu) == 0) {
            static UINT32 FreePages[96];
            static UINT32 FreePageCount = 0;
            UINT32 Fp = Current >> 12;
            UINT32 Fi;
#if !USE_PPC_NATIVE_DR
            Fp = 0xFFFFFFFF;                // disabled build: nothing to log
#endif
            for (Fi = 0; Fi < FreePageCount; Fi++) {
                if (FreePages[Fi] == Fp) break;
            }


if (Fi == FreePageCount && Fp != 0xFFFFFFFF && FreePageCount < 48) {
                FreePages[FreePageCount++] = Fp;
                Print (L"  FREERUN page=0x%08x firstPC=0x%08x r24(68Kpc)=0x%08x "
                       L"r27=0x%04x r1=0x%08x\n",
                       Fp << 12, Current, g_PpcContext.Gpr[24],
                       (UINT32)(g_PpcContext.Gpr[27] & 0xFFFF),
                       g_PpcContext.Gpr[1]);
            }
        }
        // ---- Decisive trap-handoff trace: watch the exact PC sequence as the
        // boot-tail twui raises 0x700 and we try to deliver it to the ROM's
        // handler (0x40B14700). Log every visit to the trap table, the handler,
        // and the scheduler DEC-write / rfi region so the redirect is visible.
        // ---- PHASE B: boot-proc MAC lock release ----
        // The NK's boot-proc warm-reboot continuation ("Resuming saved kernel
        // state", reached after the natural twi/TrapTable handoff) acquires a
        // MAC-scope spinlock whose owner word is derived from the boot base:
        //   boot tail: r8 = [KDP+0x5A4] + 0x26E8 = 0x40B126E8, then
        //   b 0x40B12700 -> lwarx r9,0,r8 ; cmpwi r9,0  (fast-path free check)
        // and on the "owned" path the proc spins at 0x40B12818 on [r31].
        // Here the boot-proc code lives in the (writable) New World ROM window,
        // so 0x40B126E8 is BOTH the executed `li r3,0xff` opcode AND the lock
        // word -- these conflict, and the lock is never released, so the proc
        // self-deadlocks at 0x40B12818 and every resume re-runs NK init.
        // On real hardware [KDP+0x5A4] is a low-RAM base where the lock lands on
        // a clean, zeroed RAM word, free at the start of each boot. 0x40B12700
        // is a GENERIC MAC lock entry used by many callers, so this hook must
        // only touch the broken case: when the lock target is the boot tail's
        // own self-slot 0x40B126E8. Redirect that target to a dedicated RAM
        // lockword (Ewa+0xE30), persistent across warm passes (the tail re-runs
        // and recomputes r8 = 0x40B126E8 each pass), and force-free it so the
        // fast-path acquire always succeeds and no fatal spin/Termination
        // triggers a spurious second-NK-init reboot. All other callers' locks
        // (r8 != 0x40B126E8) pass through untouched.
        if (Current == 0x40B12700u || Current == 0x40B12704u ||
            Current == 0x40B12818u || Current == 0x40B12824u) {
            UINT32 LockReg = (Current == 0x40B12700u || Current == 0x40B12704u)
                                 ? g_PpcContext.Gpr[8]
                                 : g_PpcContext.Gpr[31];
            if (LockReg == 0x40B126E8u) {
                if (PcBootProcLockWord == 0) {
                    PcBootProcLockWord = g_PpcContext.Spr[272] + 0xE30;
                    CpuWrite32(PcBootProcLockWord, 0);
                    Print(L"  BOOTLOCK reserve RAM lockword 0x%08x at PC=0x%08x "
                          L"r1=%08x\n",
                          PcBootProcLockWord, Current, g_PpcContext.Gpr[1]);
                }
                if (Current == 0x40B12700u || Current == 0x40B12704u) {
                    g_PpcContext.Gpr[8] = PcBootProcLockWord;
                }
                if (Current == 0x40B12818u || Current == 0x40B12824u) {
                    g_PpcContext.Gpr[31] = PcBootProcLockWord;
                }
                if (CpuRead32(PcBootProcLockWord) != 0) {
                    CpuWrite32(PcBootProcLockWord, 0);
                }
            }
            // Structurally broken NK lock list: the NK walk at 0x40B127A8 loads
            //   r30 = [r22-4]      ; r22 is the walk's frame/list base
            //   r28 = [r30-0xB30]  ; per-node field
            //   r30 = [r31]        ; next node
            //   bne 0x40B12640     ; loop while [r31] != 0
            // so the list only terminates when [r31] == 0. [0x9FFC] (the value
            // r22-4 resolves to for the KDP/task frame) is 0 in this boot, which
            // makes r30 = 0 and r28 = [0-0xB30] = [0xFFFFF4D0] -- a wild read
            // outside every mapped window -- and leaves r31 pointing at the
            // same wild region, so the walk never terminates and the NK spins
            // with EE masked. Only repair the case where the walk base itself is
            // unusable: a lock node outside the NK's low-RAM band is not a real
            // node, so treat the list as empty by pointing r31 at the RAM
            // lockword above (held at 0), which makes the `bne` fall through.
            // Every plausible node (0x8000..0x40000, including the real
            // 0x40B126E8 slot handled above) passes through untouched.
            if ((Current == 0x40B12818u || Current == 0x40B12824u) &&
                (g_PpcContext.Gpr[31] < 0x8000u ||
                 g_PpcContext.Gpr[31] >= 0x00040000u)) {
                if (PcBootProcLockWord == 0) {
                    PcBootProcLockWord = g_PpcContext.Spr[272] + 0xE30;
                }
                if (CpuRead32(PcBootProcLockWord) != 0) {
                    CpuWrite32(PcBootProcLockWord, 0);
                }
                static UINT32 BrokenListLogs = 0;
                if (BrokenListLogs < 4) {
                    BrokenListLogs++;
                    Print(L"  BROKENLOCK @0x%08x wild r31=0x%08x r22=0x%08x "
                          L"[r22-4]=0x%08x -> list empty (lockword 0x%08x)\n",
                          Current, g_PpcContext.Gpr[31], g_PpcContext.Gpr[22],
                          CpuRead32(g_PpcContext.Gpr[22] - 4),
                          PcBootProcLockWord);
                }
                g_PpcContext.Gpr[31] = PcBootProcLockWord;
            }
        }
        // ---- PHASE A diagnostic: recursive-spinlock entry snapshot ----
        // The NK cold path can park in its recursive-spinlock list walk
        // (0x40B127A8) when a lock node references an owner that will never
        // release. Dump the lock header, the first nodes and the last PCs
        // once so the wait object and its caller can be identified.
        if (Current == 0x40B127A8u) {
            static BOOLEAN SpinProbed = FALSE;
            if (!SpinProbed && Executed != 0) {
                UINT32 R22 = g_PpcContext.Gpr[22];
                UINT32 R31 = g_PpcContext.Gpr[31];
                UINTN K;
                SpinProbed = TRUE;
                Print(L"  SPINLOCK enter @0x40B127A8 r22=%08x r31=%08x "
                      L"[r22-4]=%08x [r30-0xB30]=%08x SRR1=%08x LR=%08x\n",
                      R22, R31,
                      CpuRead32(R22 - 4),
                      CpuRead32(CpuRead32(R22 - 4) - 0xB30),
                      g_PpcContext.Srr1, g_PpcContext.Lr);
                Print(L"  SPINLOCK node r31: next=%08x f4=%08x d8=%08x dC=%08x\n",
                      CpuRead32(R31), CpuRead32(R31 + 4),
                      CpuRead32(R31 + 8), CpuRead32(R31 + 0xC));
                Print(L"  SPINLOCK sprg0-3: %08x %08x %08x %08x "
                      L"r1=%08x r2=%08x r13=%08x\n",
                      g_PpcContext.Spr[272], g_PpcContext.Spr[273],
                      g_PpcContext.Spr[274], g_PpcContext.Spr[275],
                      g_PpcContext.Gpr[1], g_PpcContext.Gpr[2],
                      g_PpcContext.Gpr[13]);
                Print(L"  SPINLOCK last %d PCs:", (UINTN)(TailCount < 48 ? TailCount : 48));
                for (K = 0; K < 48 && K < TailCount; K++) {
                    UINTN Idx = (TailStart + 4096 - 1 - K) % 4096;
                    Print(L" %08x/%04x", TailPc[Idx],
                          (UINT16)(TailInst[Idx] >> 16));
                    if ((K & 7) == 7) Print(L"\n     ");
                }
                Print(L"\n");
            }
        }
        // ---- PHASE A.4: area-merge guard harmonization ----
        // The NK's area manager merges a newly created area into an
        // existing one only when several tail fields (+0x24/+0x28/+0x2C)
        // of the two area records compare equal. On real hardware the
        // boot-time pool is pre-zeroed so the check passes; here those
        // offsets still hold pool garbage, the compare fails and the NK
        // panics into the nanodebugger. At both guard sites (the cmpl at
        // 0x40B1F614 and its follow-up block at 0x40B1F668; r24 =
        // existing area, r31 = new area), copy the existing record's
        // fields over the new one before the compare runs -- the same
        // state real boot guarantees. Pointer sanity is enforced so a
        // stale register pair can never turn this into a wild write.
        // ---- 68K DR-emulator software-function hooks ----
        // The ROM dispatches certain 68K opcodes through "software function"
        // pointers stored in ed.v (offsets 0x800..0x834 of the emulator data
        // block at 0xB000). The ROM never seeds these slots, so the dispatch
        // machinery falls into the tail at 0x40B6CA60 and executes `bctrl`
        // with CTR == ed.v[0x80C] == 0, branching to address 0. The missing
        // functions are emulated here in C and the context is handed back to
        // the ROM's common dispatch (0x40B67C60).
        // UINT32 Hooked = 0;  // unused
        // ---- Native 68K dispatch-loop hook (SheepShaver track) ----
        // When the PPC DR-emulator is about to dispatch a 68K instruction
        // (its DR dispatch loop at 0x40B67B60 / common dispatch at
        // 0x40B67C60), intercept and execute the 68K instruction natively via
        // the C interpreter (m68k.c), completely replacing the PPC-based
        // opcode table. 0x40B67B60 is the DR's dispatch-loop entry (arrived
        // at from the DR cold-start with r24 = the 68K PC, r1 = SSP and r25 =
        // SR loaded by the DR's own self-init); 0x40B67C60 is kept as a
        // fallback for any direct-to-full-dispatch transitions. Resuming at
        // 0x40B67B60 re-enters the loop so every 68K instruction is serviced
        // by the C interpreter and the PPC DR never executes an opcode.
        // USE_PPC_NATIVE_DR disables this intercept so the ROM's own PPC
        // opcode-translation table drives the 68K emulator (the pivot).
#if !USE_PPC_NATIVE_DR
        if (Current == 0x40B67B60 || Current == 0x40B67C60) {
            static UINTN M68kTakeoverCount = 0;
            if (M68kTakeoverCount == 0) {
                M68kTakeoverCount = 1;
                // Reset the 68K CPU from the seeded low-memory vector table
                // (SSP 0x0000 = 0xA000, PC 0x0004 = 0x4080002A, SR = 0x2700).
                M68kReset ();
            }
            // On real hardware the PPC nanokernel preempts emulated 68K
            // code asynchronously (decrementer tick). Without this, any 68K
            // "wait for interrupt" park loop spins forever because the C
            // interpreter never checks the PPC interrupt state mid-batch.
            // Flag it here and let the normal end-of-iteration tick logic /
            // loop-top delivery run, with SRR0 = Next = the dispatch entry
            // we will resume from.
            if (g_PpcContext.DecrementerWritten &&
                g_PpcContext.DecrementerNegative &&
                (g_PpcContext.Msr & PPC_MSR_EE) &&
                g_PpcContext.ExceptionPending == 0) {
                g_PpcContext.ExceptionPending = PPC_EXCEPTION_DECREMENTER;
                // Wake a 68K STOP #imm park: the interrupt will be serviced
                // at the PPC level, then the 68K batch resumes afterwards.
                g_M68kContext.Stopped = FALSE;
            }
            Status = M68kExecuteFromPPC ();
            g_PpcContext.Gpr[27] = 0;
            g_PpcContext.Gpr[29] = 0x40B80000;
            Next = 0x40B67B60;
            Hooked = 1;
        }
#endif
        // ---- Tail-A207 -> native PPC handoff ----
        // The tail A207 at low-RAM 0x54 has (via the r24==0x56 steer at
        // 0x40B6966C) written the staged native-bootstrap entry 0x1B823 into
        // the DR resume-pc slot [r28+0x28]. The DR then lands r24 (the 68K
        // PC) there and would 68K-fetch the PPC bytes, mis-decoding them as
        // 68K opcodes (op=0x002C/nxt=0x0300 crasher). Instead, once the tail
        // steer has fired (g_DrNativeTail > 0) and r24 is observed inside the
        // staged-native region, break out of the DR dispatch and hand the
        // interpreter to the aligned native entry (r24 & ~3 == 0x1B820).
        // One-shot: g_DrNativeHandoff latches so the ROM DR is left behind
        // permanently (the staged bootstrap runs as plain PPC from here on).
        {
            UINT32 Pc24 = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
            // PATH 2 terminal handoff (real boot-image handoff):
            // Unlike PATH 1 (the OSINLOW stub loop, steered to 0x1B823 by the
            // tail-A207 redirect below), the ROM's OWN PDEF bootstrap runs to
            // completion and terminates by popping the fork's diag target
            // 0x100000 and executing `jmp (a0)` into it (68K 0x408773C0:
            // `movea.l (a7)+,a0` ... `jmp (a0)`). The fork image at 0x100000
            // is the raw System data-fork (PPC) bytes, so the 68K DR would
            // 68K-fetch it and GUEST STOP at PC 0x100002. That jump is the
            // ROM asking for the real OS bootstrap, so route it into the same
            // staged System native bootstrap (0x1B823) the PATH 1 steer uses;
            // the handoff block below then loads the real PEF fragment and
            // leaves the DR permanently for native PPC.
            if (g_DrNativeHandoff == 0 && g_DrNativeSteer == 0 &&
                Pc24 >= 0x00100000u && Pc24 < 0x00101000u) {
                g_DrNativeSteer = 1;
                Pc24 = NAT_F0_CODE_BASE + NAT_F0_ENTRY_OFF; // fork entry
                g_PpcContext.Gpr[24] = Pc24;
                g_PpcContext.Pc = Pc24;
                Print(L"  PATH2-HANDOFF 68K diag jump 0x100000 -> fork entry "
                      L"0x%08x (exec=%u PPC=0x%08x)\n",
                      (UINT32)Pc24,
                      (UINT32)Executed, Current);
            }
            // The fork entry now lives at NAT_F0_CODE_BASE + 0x1B4A0 (clear of
            // the 68K world).  The tail-A207 steer still seeds the DR resume
            // slot with the low 68K bootstrap 0x1B823, so accept both the low
            // steer value and the native entry region as the handoff trigger.
            if (g_DrNativeHandoff == 0 && g_DrNativeSteer != 0 &&
                (g_C5SteerArmed != 0u ||
                 (Pc24 >= 0x0001B000u && Pc24 < 0x0001C000u) ||
                 (Pc24 >= NAT_F0_CODE_BASE && Pc24 < NAT_F0_CODE_END))) {
                // Resume at the fork's FUNCTION ENTRY, not the shared pad, so
                // the fork's own prologue runs its bookkeeping (bl 0x4672c;
                // bl 0x8fdc), initializes the decoder accumulators, and builds
                // the decompressor frame itself -- instead of trusting an
                // emulator-synthesized frame. The last faithful-frame run
                // proved the reader's state regs were uninitialized when
                // resumed at the pad (r31 parked on the real chunk table word
                // 0x0200099B but never advanced, outer slots never written,
                // r28 frozen): only the fork's own entry can seed them.
                UINT32 Np = NAT_F0_CODE_BASE + NAT_F0_ENTRY_OFF;
                if (g_C5SteerArmed != 0u) {
                    g_QdBranchPatched = 0u;
                    g_QdRenderSteered = 0u;
                    g_QdReturnFrame = 0u;
                    g_QdReturnToc = 0u;
                    g_QdReturnDone = 0u;
                    g_LowPcN = 0u;
                    g_QdProbeRender = 0u;
                    g_QdProbePixSrv = 0u;
                    g_QdProbeBmpWr = 0u;
                    g_QdProbeGlue = 0u;
                    g_C6Progress = 0u;
                    g_C6GlueTrace = 0u;
                    g_C6NullFix = 0u;
                    g_C6AfterNull = 0u;
                    g_C6Bclr = 0u;
                    g_C6ZDesc = 0u;
                    g_C6StackDesc = 0u;
                    g_C7Epi = 0u;
                    g_C8Ret = 0u;
                    g_C8Hub = 0u;
                    g_C9HubState = 0u;
                    g_C9Exports = 0u;
                    g_C9LoopArg = 0u;
                    g_C9LoopUpp = 0u;
                    g_C9RectIn = 0u;
                    g_C9ResArg = 0u;
                    g_C9ResArg2 = 0u;
                    g_C9ResImp = 0u;
                    g_C9DispId = 0u;
                    g_C9Syn2 = 0u;
                    g_C9ResUpp = 0u;
                    g_C9UppInstalled = 0u;
                    g_C9NullCupN = 0u;
                    for (UINT32 I = 0; I < C9NULLCUP_MAX; I++) {
                        g_C9NullCupPc[I] = 0u;
                        g_C9NullCupInfo[I] = 0u;
                        g_C9NullCupR5[I] = 0u;
                        g_C9NullCupR6[I] = 0u;
                        g_C9NullCupLr[I] = 0u;
                    }
                    g_C9NullSiteN = 0u;
                    for (UINT32 I = 0; I < 16u; I++) {
                        g_C9NullSitePc[I] = 0u;
                        g_C9NullSiteCtr[I] = 0u;
                    }
                    g_C9U1450ArgN = 0u;
                    g_C9U1450RetN = 0u;
                    g_C9NrcEnum = 0u;
                    g_C9GlueN = 0u;
                    g_C9EvN = 0u;
                    g_C9EvMapN = 0u;
                    g_C9EvCallN = 0u;
                    g_C9EvDispN = 0u;
                    g_C9GetEvN = 0u;
                    g_C9WneN = 0u;
                    g_C9WneUppInstalled = 0u;
                    g_C9WNHLog = 0u;
                    g_C9NewDlgPtr = 0u;
                    g_C9EvFlagN = 0u;
                    g_C9DlgSlotN = 0u;
                    g_C9Dlg2N = 0u;
                    g_C9OuterN = 0u;
                    g_C9Outer2N = 0u;
                    g_C9Outer3N = 0u;
                    g_C9LhaN = 0u;
    g_C9Res2N = 0u;
                    g_C9StopMemN = 0u;
                    g_C9EpiN = 0u;
                    g_C9Epi2N = 0u;
                    g_C9BctrN = 0u;
                    g_C9ImpCallN = 0u;
                    g_C9Cup68kN = 0u;
                    g_C9CupPcN = 0u;
                    g_C9CupStkN = 0u;
                    for (UINT32 I = 0; I < 128u; I++) {
                        g_C9EvMapPc[I] = 0u;
                        g_C9EvMapCount[I] = 0u;
                    }
                    Pc24 = Np;
                    g_PpcContext.Gpr[24] = Np;
                    g_PpcContext.Lr = 0x40BA7680u;
                    PpcWriteGuestByte(0x0000058Cu + 0u, 0x40u);
                    PpcWriteGuestByte(0x0000058Cu + 1u, 0x80u);
                    PpcWriteGuestByte(0x0000058Cu + 2u, 0xD9u);
                    PpcWriteGuestByte(0x0000058Cu + 3u, 0x9Cu);
                    Print(L"  C5HANDOFF lowpc latch -> fork entry 0x%08x "
                          L"lr=0x40BA7680\n",
                          (UINTN)Np);
                }
                g_DrNativeHandoff = 1;
                g_NatTermPending = 1;
                g_ForkResumePc = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
                g_PpcContext.Pc = Np;
                // Reordered: build the cross-fragment CFM export map (and place
                // every System/ROM fragment) BEFORE instantiating frag0, so the
                // QuickDraw fragment's imports (NQD*/BAL_*) can bind to their
                // real System-fragment providers instead of the 0-glue stub.
                // The raw 1:1 fork mirror runs first so the CFM loader's
                // expanded/relocated images land on top of it.
                for (UINT32 Mw = 0x00010000u; Mw < 0x002A2B0Au; Mw += 4) {
                    CpuWrite32(Mw, NatCfmForkRead32(Mw));
                }
                Print(L"  NATIVE-HANDOFF mirrored fork 0x10000..0x2A2B0A into low "
                      L"RAM (file offset == runtime addr); [0x100000]=0x%08x "
                      L"[0x100004]=0x%08x\n",
                      CpuRead32(0x00100000u), CpuRead32(0x00100004u));
                NatCfmLoadSystem();
                // Hooked = 1;  (trimmed)
                // Load fragment 0 (QuickDraw) with the real CFM/PEF loader and
                // stage it OUTSIDE the 68K low-memory world.  The code section
                // is placed at NAT_F0_CODE_BASE and the pattern-initialized
                // data section at NAT_F0_DATA_BASE; r2 is set to the loader's
                // TOC (dataBase + 0xB98).  Staging it below 0x10000 would alias
                // the 68K low-memory globals (the fork makes ~953 absolute
                // refs into 0x18..0x1DE0) to the staged code bytes.  The
                // relocation bytecode fills the import slots inside the data
                // section, so the fork's first service call (`lwz r12,-0xB7C
                // (r2)` -> slot data+0x1C == import[32] "GetQDGlobals")
                // dispatches via the descriptor @0xBA00 below, and the decoder
                // slot [r2+0x2B0] == data+0xE48 == {code+0x14EEC, dataBase+
                // 0xB98} comes out correct with no hand-patching.  Only
                // import[32] is bound (the other 276 stay 0, matching the old
                // heuristic).
                {
                    PefFragment Frag;
                    UINT8 *SysHead;
                    UINT32 W;
                    int    KiIdx  = -1;
                    int    Loaded = 0;
                    PeiHeapCur = 0;
                    PeiNull(&Frag, sizeof(Frag));
                    Frag.alloc = PeiAlloc;
                    Frag.free_ = PeiFree;
                    SysHead = (UINT8 *)PeiAlloc(NULL, 0x50000);
                    if (SysHead != NULL) {
                        for (W = 0; W < 0x50000; W += 4) {
                            UINT32 V = NatCfmForkRead32(W);
                            SysHead[W + 0] = (UINT8)(V >> 24);
                            SysHead[W + 1] = (UINT8)(V >> 16);
                            SysHead[W + 2] = (UINT8)(V >> 8);
                            SysHead[W + 3] = (UINT8)V;
                        }
                    }
                    if (SysHead != NULL &&
                        PefParse(&Frag, SysHead, 0x50000u, 0x2A0u) == 0 &&
                        PefExpandSections(&Frag) == 0) {
                        PefPlaceFragment(&Frag, NAT_F0_CODE_BASE,
                                         NAT_F0_DATA_BASE);
                        if (Frag.symCount != 0) {
                            UINT32 *Imports = (UINT32 *)PeiAlloc(
                                NULL, (UINTN)Frag.symCount * sizeof(UINT32));
                            UINT32 QdResolved = 0, QdUnbound = 0;
                            if (Imports != NULL) {
                                PeiNull(Imports, (UINTN)Frag.symCount * sizeof(UINT32));
                                KiIdx = PefImportIndex(&Frag, "GetQDGlobals");
                                if (KiIdx >= 0) {
                                    Imports[KiIdx] = 0x0000BA00u; // descriptor @0xBA00
                                }
                                // Catch-all glue: every other import slot points
                                // at a 0-returning native stub (descriptor
                                // @0xBA20 -> {entry 0xBA28, toc 0}; stub li r3,0;
                                // blr) so the fork never halts on an unbound slot.
                                // CallUniversalProc (import[211]) is InterfaceLib
                                // glue with no fragment export; auto-resolution
                                // cannot bind it, and the fork stops on it before
                                // touching any other import.
                                Print(L"  FRAG84 map: ptr=0x%08x n=%u\n",
                                      (UINT64)g_NatCfmMap, (UINT64)g_NatCfmMapN);
                                for (UINT32 Gi = 0; Gi < Frag.symCount; Gi++) {
                                    if (Imports[Gi] == 0) {
                                        const char *nm = Frag.imports[Gi].name ? Frag.imports[Gi].name : "(null)";
                                        UINT32 H = NatMemFindHandler(Frag.imports[Gi].name);
                                        if (H != NAT_MEM_H_NONE) {
                                            Imports[Gi] = NatMemBindImport(H, Frag.imports[Gi].name);
                                        } else {
                                            /* Bind to the real cross-fragment
                                               provider (System/ROM export) when
                                               one exists, instead of glue. */
                                            UINT32 Ex = 0;
                                            if (g_NatCfmMap != NULL &&
                                                g_NatCfmMapN > 0u && g_NatCfmMapN < 65536u)
                                                Ex = NatCfmLookup(g_NatCfmMap,
                                                            g_NatCfmMapN, Frag.imports[Gi].name);
                                            if (Ex != 0) {
                                                Imports[Gi] = Ex;
                                                QdResolved++;
                                            } else {
                                                Print(L"  FRAG84 SYS unbound Gi=%u name=%a\n", (UINT64)Gi, nm);
                                                Imports[Gi] = 0x0000BA20u;
                                                QdUnbound++;
                                            }
                                        }
                                    }
                                }
                                Print(L"  FRAG84 import bind: %u via export map, "
                                      L"%u unbound (of %u)\n",
                                      (UINT64)QdResolved, (UINT64)QdUnbound,
                                      (UINT64)Frag.symCount);
                                PefRelocateSection(&Frag, 1, Frag.expanded[1], Imports);
                            }
                        }
                        // Mirror the instantiated sections into guest RAM
                        // (big-endian words preserved as stored), OUTSIDE the
                        // 68K low-memory world so the globals stay intact.
                        for (W = 0; W < Frag.sections[0].totalLength; W += 4) {
                            CpuWrite32(NAT_F0_CODE_BASE + W,
                                       PeiBe32(Frag.expanded[0] + W));
                        }
                        for (W = 0; W + 4 <= Frag.sections[1].totalLength; W += 4) {
                            CpuWrite32(NAT_F0_DATA_BASE + W,
                                       PeiBe32(Frag.expanded[1] + W));
                        }
                        g_PpcContext.Gpr[2] = Frag.toc;
                        Loaded = 1;
                        Print(L"  F0RDBK after-write [0x%08x]=0x%08x "
                              L"[0x%08x]=0x%08x (expect 0x7C0802A6 0x9421FFA0)\n",
                              (UINT32)(NAT_F0_CODE_BASE + NAT_F0_ENTRY_OFF),
                              CpuRead32(NAT_F0_CODE_BASE + NAT_F0_ENTRY_OFF),
                              (UINT32)(NAT_F0_CODE_BASE + NAT_F0_ENTRY_OFF + 0xC),
                              CpuRead32(NAT_F0_CODE_BASE + NAT_F0_ENTRY_OFF + 0xC));
                        Print(L"  NATIVE-HANDOFF real PEF load frag0: code "
                              L"0x%08x..0x%08x data 0x%08x..0x%08x r2=0x%08x "
                              L"(import GetQDGlobals=%d, %d slots glue-bound)\n",
                              (UINT32)NAT_F0_CODE_BASE,
                              (UINT32)(NAT_F0_CODE_BASE + Frag.sections[0].totalLength),
                              (UINT32)NAT_F0_DATA_BASE,
                              (UINT32)(NAT_F0_DATA_BASE + Frag.sections[1].totalLength),
                              Frag.toc, KiIdx, Frag.symCount - (KiIdx >= 0 ? 1 : 0));
                    }
                    if (!Loaded) {
                        // Fallback to the previous heuristic if the loader
                        // could not run (mirror the missing low helpers and
                        // patch the import slot the fork's loader would).
                        for (UINT32 No = 0x00000320u; No < 0x0001B400u; No += 4) {
                            CpuWrite32(No, NatCfmForkRead32(No));
                        }
                        g_PpcContext.Gpr[2] = 0x945F8u;
                        Print(L"  NATIVE-HANDOFF fallback: mirror 0x320..0x1B400, "

                              L"r2=0x945F8, patch [0x93A7C]=0xBA00\n");
                    }
                }
                for (UINT32 Pc = 0x00000320u; Pc < 0x002A2B0Au; Pc += 4u) {
                    UINT32 W = CpuRead32(Pc);
                    if ((W & 0xFC000000u) == 0x80000000u &&
                        ((W >> 16u) & 0x1Fu) == 12u &&
                        ((W >> 21u) & 0x1Fu) == 2u) {
                        UINT32 Slot = 0x000945F8u + (UINT32)(INT32)(INT16)(W & 0xFFFFu);
                        if (Slot >= 0x00093A00u && Slot < 0x000945F8u) {
                            CpuWrite32(Slot, 0x0000BA20u);
                        }
                    }
                }
                // Container service (what GetQDGlobals returns).  Descriptor
                // @0xBA00 -> {entry 0xBA08, toc 0}; stub @0xBA08 returns r3 =
                // the synthesized container @0xB900 (record @0xB940).  The
                // record is shaped so the fork: [rec+6]=0 -> 0x8fdc !=1 ->
                // bne takes 0x1B85C; [rec+0x60]=0 -> beq 0x1B864 -> skips the
                // 0x1F640 render, straight to bl 0x4618C (the decoder);
                // [rec+0x42]=-1 -> skips the pixmap service.  The stream is
                // the System data-fork payload tail: payload offset 0x96000 ==
                // guest 0x68E96000; System file size = 0x2A2B0A (RAWPARM) ->
                // stream len = 0x1CB0A.
                {
                    CpuWrite32(0x00093A7Cu, 0x0000BA00u);
                    CpuWrite32(0x0000BA00u + 0x00, 0x0000BA08u);
                    CpuWrite32(0x0000BA00u + 0x04, 0x00000000u);
                    // Stub @ 0xBA08: lis r3,0 / ori r3,r3,0xB900 / blr
                    CpuWrite32(0x0000BA08u + 0x00, 0x3C600000u);
                    CpuWrite32(0x0000BA08u + 0x04, 0x6063B900u);
                    CpuWrite32(0x0000BA08u + 0x08, 0x4E800020u);
                    // Catch-all glue: descriptor @0xBA20 -> {entry 0xBA28, toc 0};
                    // stub @0xBA28: li r3,0 / blr (returns 0 for any unbound
                    // import, so the fork continues instead of halting).
                    CpuWrite32(0x0000BA20u + 0x00, 0x0000BA28u);
                    CpuWrite32(0x0000BA20u + 0x04, 0x00000000u);
                    CpuWrite32(0x0000BA28u + 0x00, 0x38601000u); // li r3,0x1000
                    CpuWrite32(0x0000BA28u + 0x04, 0x4E800020u);
                    CpuWrite32(0x0000B900u + 0xCA, 0x0000B940u);   // [+0xCA] = record
                    CpuWrite32(0x0000B900u + 0x470, 0x68E96000u); // [+0x470] = stream base
                    CpuWrite32(0x0000B900u + 0x474, 0x00000000u); // [+0x474] = 0 (shift ok)
                    CpuWrite16(0x0000B940u + 0x06, 0x0000);       // rec+6 >=0 -> 0x8fdc=0
                    CpuWrite16(0x0000B940u + 0x38, 0x0000);
                    CpuWrite16(0x0000B940u + 0x42, 0xFFFF);       // -1: skip pixmap
                    CpuWrite32(0x0000B940u + 0x60, 0x00000000U);  // output=0: skip render
                    Print(L"  NATIVE-HANDOFF GetQDGlobals -> descriptor @0xBA00 "
                          L"{0xBA08,0} (container @0xB900, record @0xB940)\n");
                }
                // Give the guest a real colour screen device backed by the
                // host framebuffer window (overrides the skip fields above).
                NatQdInstallScreen();
                CpuWrite16(0x0000B940u + 0x00, 0x0000);
                CpuWrite16(0x0000B940u + 0x02, 0x0000);
                CpuWrite16(0x0000B940u + 0x04, 0x0010);
                CpuWrite16(0x0000B940u + 0x06, 0x0010);
                CpuWrite32(0x0000B940u + 0x60, 0x00000001U);
                // (The 1:1 fork mirror and the CFM export-map build now run
                // earlier -- before the frag0 loader -- so frag0's imports can
                // bind to their real providers; see the NATIVE-HANDOFF reorder.)

                Print(L"  F0RDBK after-CFM [0x%08x]=0x%08x "
                      L"[0x%08x]=0x%08x (expect 0x7C0802A6 0x9421FFA0)\n",
                      (UINT32)(NAT_F0_CODE_BASE + NAT_F0_ENTRY_OFF),
                      CpuRead32(NAT_F0_CODE_BASE + NAT_F0_ENTRY_OFF),
                      (UINT32)(NAT_F0_CODE_BASE + NAT_F0_ENTRY_OFF + 0xC),
                      CpuRead32(NAT_F0_CODE_BASE + NAT_F0_ENTRY_OFF + 0xC));
                // Session state for the decoder 0x3873C, entered by the fork's
                // own `bl 0x4618C` at 0x1B89C. Decoder SP is built by the fork
                // prologue: r1 starts 0x9EFE (the ROM glue's sthu already ran),
                // `stwu r1,-0x60` -> decoder frame SP = 0x9E9E. Seed the full
                // ddcfg + live GPRs there; the fork body only touches r28-r31/
                // r0/r3-r9/r10-r12 and [SP+0x38..0x4E] AFTER the decoder runs,
                // so nothing here is clobbered first. NOTE: the fork prologue
                // (0x1B7D4 `mr r31,r4`, 0x1B7E4 `li r28,0`) clobbers r31/r28
                // BEFORE the first service call, so the reader state (r28 block
                // cap, r31 chunk cursor) is re-seeded by the decoder entry as
                // live GPRs only if nothing defeats the fork's own setup.
                {
                    UINT32 Dst  = 0x00100000u;  // diag output target
                    UINT32 Str  = 0x68E96000u;  // compressed payload
                    UINT32 Len  = 0x0001CB0Au;  // file_size(0x2A2B0A)-0x96000
                    UINT32 Frm  = 0x00009E9Eu;  // decoder frame base
                    UINT32 C    = 0x0000B900u;  // container
                    // ddcfg (frame slots), offsets from fork frame base.
                    CpuWrite32(Frm + 0x40, Len);                       // total vs progress
                    CpuWrite32(Frm + 0x44, 0x000948B8u);               // bit reader {0x2AD24,.}
                    CpuWrite32(Frm + 0x48, 0x000948B0u);               // word reader {0x2AB60,.}
                    CpuWrite32(Frm + 0x4C, Str + Len);                 // stream end
                    CpuWrite32(Frm + 0x50, 0x00000000u);
                    CpuWrite32(Frm + 0x54, 0x00000000u);               // r6 shift -> [+0x74]=0x20
                    CpuWrite32(Frm + 0x58, 0x00000000u);
                    CpuWrite32(Frm + 0x5C, Str);                       // stream cursor (r5)
                    // [Frm+0x60] doubles as the return-address slot the diag
                    // stub at 0x100000 pops (`lwz r0,8(r1)` -> `blr`). Seeding
                    // it with Dst made the stub return to itself and loop
                    // forever. A real boot returns into the ROM's common 68K
                    // DR dispatch loop, so carry that as the continuation
                    // instead (Dst stays live in r21/r29).
                    CpuWrite32(Frm + 0x60, 0x40B67C60u);               // DR dispatch continuation
                    CpuWrite32(Frm + 0x64, 0x00000000u);               // progress
                    // The stub at 0x100000 reads its return address from
                    // 8(r1) with r1=Frm+0x60, i.e. [Frm+0x68] (NOT [Frm+0x60]).
                    // Seed the real slot with the DR continuation so the stub's
                    // blr returns to 0x40B67C60 instead of self-looping on Dst.
                    CpuWrite32(Frm + 0x68, 0x40B67C60u);               // stub ret slot 8(r1)
                    CpuWrite32(Frm + 0x6C, C);                         // reader arg0 = container
                    CpuWrite32(Frm + 0x70, 0x00000020u);               // bits-in-word (r23)
                    CpuWrite32(Frm + 0x74, 0x00000020u);
                    CpuWrite32(Frm + 0x78, 0x00000100u);               // block cap (r28)
                    CpuWrite32(Frm + 0x7C, Len);                       // r22 remaining
                    CpuWrite32(Frm + 0x80, Dst);                       // r21
                    CpuWrite32(Frm + 0x84, Len);                       // r10
                    CpuWrite32(Frm + 0x88, 0x00000000u);               // r30 result
                    CpuWrite32(Frm + 0x8C, 0x00000020u);
                    CpuWrite32(Frm + 0xF8, C);                         // bit-reader arg0
                    // Live GPRs that survive the fork body into the decoder.
                    g_PpcContext.Gpr[1] = 0x00009EFEu;                 // glue-set frame base
                    g_PpcContext.Gpr[15] = 0x00000000u;
                    g_PpcContext.Gpr[16] = 0xFFFFFFFFu;                // accumulator init
                    g_PpcContext.Gpr[17] = 0x00000000u;
                    g_PpcContext.Gpr[18] = 0x00000011u;                // r24==5 branch: li 0x11
                    g_PpcContext.Gpr[19] = 0x00000008u;                // r24+3
                    g_PpcContext.Gpr[20] = Str + 4;                    // stream+4
                    g_PpcContext.Gpr[21] = Dst;
                    g_PpcContext.Gpr[23] = 0x00000020u;
                    g_PpcContext.Gpr[24] = 0x00000005u;                // shift
                    g_PpcContext.Gpr[25] = 0x00000000u;
                    g_PpcContext.Gpr[26] = 0x00000000u;
                    g_PpcContext.Gpr[27] = 0x00000000u;
                    g_PpcContext.Gpr[28] = 0x00000100u;                // block cap
                    g_PpcContext.Gpr[29] = Dst;                        // dest
                    g_PpcContext.Gpr[30] = 0x00000000u;
                    g_PpcContext.Gpr[31] = Str;                        // chunk-table cursor
                    // The fork prologue (0x1B7D4 `mr r31,r4`) copies entry r4
                    // into r31 before the decoder's word reader (0x2AB60
                    // `lwz r5,0(r31)` / `addi r31,r31,4`) runs, so the chunk
                    // cursor must be carried in r4 as well.
                    g_PpcContext.Gpr[4] = Str;
                    g_NatDecSteps = 0;
                }
                Print(L"  NATIVE-HANDOFF r24(68Kpc)=0x%08x PPC=0x%08x win=%u "
                      L"r1=0x%08x [r28+0x28]=0x%08x LR=0x%08x MSR=0x%08x CR=0x%08x\n",
                      Pc24, Np, g_DrPostYieldWindow, g_PpcContext.Gpr[1],
                      CpuRead32((g_PpcContext.Gpr[28] & 0xFFFFFFFF) + 0x28),
                      g_PpcContext.Lr, g_PpcContext.Msr, g_PpcContext.Cr);
                Print(L"  NATIVE-HANDOFF r2(toc)=0x%08x r1=%08x r8=%08x r16=%08x "
                      L"r25=%08x r26=%08x r27=%08x r28=%08x r29=%08x r30=%08x "
                      L"r31=%08x xer=%08x ctr=%08x\n",
                      g_PpcContext.Gpr[2], g_PpcContext.Gpr[1],
                      g_PpcContext.Gpr[8], g_PpcContext.Gpr[16],
                      g_PpcContext.Gpr[25], g_PpcContext.Gpr[26],
                      g_PpcContext.Gpr[27], g_PpcContext.Gpr[28],
                      g_PpcContext.Gpr[29], g_PpcContext.Gpr[30],
                      g_PpcContext.Gpr[31], g_PpcContext.Xer,
                      g_PpcContext.Ctr);
                Print(L"  NATIVE-HANDOFF [r2+0x2B0]=0x%08x [r2+0x2B4]=0x%08x "
                      L"(auto-relocated decoder descriptor via data+0xE48)\n",
                      CpuRead32(g_PpcContext.Gpr[2] + 0x2B0u),
                      CpuRead32(g_PpcContext.Gpr[2] + 0x2B4u));
                {
                    UINT32 Tp;
                    Print(L"  NATRDMP transfer page 0xB000:\n");
                    for (UINT32 tt = 0; tt < 0x30; tt += 4) {
                        Tp = CpuRead32(0x0000B000u + tt);
                        Print(L"    +0x%03X: %08X\n", tt, Tp);
                    }
                    Print(L"  NATRDMP payload head 0x68E96000 (System off 0x96000): %08X "
                          L"%08X %08X %08X %08X %08X %08X %08X\n",
                          CpuRead32(0x68E96000u), CpuRead32(0x68E96004u),
                          CpuRead32(0x68E96008u), CpuRead32(0x68E9600Cu),
                          CpuRead32(0x68E96010u), CpuRead32(0x68E96014u),
                          CpuRead32(0x68E96018u), CpuRead32(0x68E9601Cu));
Print(L"  NATIVE-HANDOFF resume fork entry 0x%08x: GetQDGlobals "
                      L"(import slot data+0x1C) -> desc {0xBA08,0}; record "
                      L"@0xB940 (rec+6=0 rec+60=0 rec+42=-1); decoder frame "
                      L"@0x9E9E seeded; stream 0x68E96000 len 0x1CB0A\n",
                      (UINT32)(NAT_F0_CODE_BASE + NAT_F0_ENTRY_OFF));
                }
                // The Pc=Np assignment above must take effect THIS iteration:
                // otherwise the loop's trailing PpcExecuteInstruction call runs
                // the pre-handoff Current and overwrites Pc with Next, so the
                // fork entry (NAT_F0_AT(0x1B4A0)) is never executed (the
                // decoder never runs and 0x100000 keeps the raw fork bytes).
                // Restart the loop so the next iteration begins at the fork
                // entry.
                g_Snap100a = CpuRead32(0x00100000u);
                g_Snap100b = CpuRead32(0x00100004u);
                continue;
            }
        }
        if (g_C8Ret != 0u && g_C8Hub == 0u &&
            Current >= 0x40BA7680u && Current <= 0x40BA7684u) {
            g_C8Hub = 1u;
            Print(L"C8HUB pc=0x%08x lr=0x%08x pending=%u\n", Current,
                  g_PpcContext.Lr & 0xFFFFFFFFu, g_NatTermPending);
        }
        // ---- NATIVE-TERMINAL: the fork's return must not re-enter the DR ----
        // Once the fork has run (g_DrNativeHandoff == 1) the ROM 68K DR is
        // supposed to be left behind permanently. The fork's tail `blr` at
        // 0x1B930 restores its entry LR -- 0x40BA7680, the ROM's JMP(A0) hub,
        // seeded by the NATIVE-HANDOFF -- and returns there. The hub then does
        // `addi r24,r16,0` (r24 := A0 = 0x100000, the raw System fork bytes)
        // and `b 0x40B67CE4`, re-entering the 68K dispatch: the dispatch's
        // `mtlr r29`/`bclr` would branch through r29, which the fork left
        // clobbered at an arbitrary fork address (0x132000, a bogus mid-function
        // entry), whose epilogue then reads a stale frame slot [r1+0x78]=0x7C38A0
        // as its return address and dies on a reserved opcode (GUEST STOP at
        // PC=0x7C38A0). Break the return at the hub and continue as plain PPC
        // at the diag/OS entry 0x100000 instead. The fork's epilogue already
        // restored [r1+8] to its entry LR (the hub), while the leaf stub at
        // 0x100000 (`lwz r0,8(r1); mtlr r0; lwz r31,-4(r1); blr`) returns via
        // that slot -- seed it with the next real diag prologue 0x100010 so
        // native execution continues there, and treat any later hub re-entry
        // post-handoff as a terminal diagnostic, never a DR dispatch.
        {
            if (g_DrNativeHandoff != 0 &&
                Current >= 0x40BA7680u && Current <= 0x40BA7684u) {
                if (g_NatTermPending != 0u) {
                    g_NatTermPending = 0u;         // consume the one-shot
                    UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFF;
                    Print(L"  NATIVE-TERMINAL fork return at hub 0x%08x exec=%u "
                          L"r1=0x%08x [r1+8]=0x%08x LR=0x%08x r24=0x%08x "
                          L"r29=0x%08x -> native diag entry 0x100000->0x100010\n",
                          Current, (UINT32)Executed, R1,
                           CpuRead32(R1 + 8u), g_PpcContext.Lr & 0xFFFFFFFF,
                           g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                           g_PpcContext.Gpr[29] & 0xFFFFFFFF);
                    Print(L"C9FIRSTREGS pc=0x%08x r16=0x%08x r17=0x%08x "
                          L"r18=0x%08x r19=0x%08x r20=0x%08x r21=0x%08x "
                          L"r22=0x%08x r23=0x%08x r24=0x%08x r25=0x%08x "
                          L"r26=0x%08x r27=0x%08x r28=0x%08x r29=0x%08x "
                          L"r30=0x%08x r31=0x%08x slot8=0x%08x "
                          L"slot78=0x%08x\n",
                          Current,
                          g_PpcContext.Gpr[16] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[17] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[18] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[19] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[20] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[21] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[22] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[23] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[25] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[26] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[27] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[28] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[29] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[30] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[31] & 0xFFFFFFFFu,
                          CpuRead32(R1 + 8u), CpuRead32(R1 + 0x78u));
                    CpuWrite32(R1 + 8u, 0x00100010u);   // stub returns into the real diag prologue

                    if (g_NatCfmMainEntry != 0u) {
                        // Real program-fragment entry: enter the fragment's
                        // 'main' transition vector with its own TOC instead of
                        // the bogus 0x100000 diag target (a mid-stub epilogue
                        // inside NativePowerMgrLib).  The CFM loader placed the
                        // fragment's code in place (file offset == runtime
                        // address) and its data in the bump region, so the
                        // entry + r2 are fully resolved.
                        // H-C453: return to 0x00100010 (real diag-prologue stub,
                        // the pre-redirect [r1+8]/oldlr target) instead of 0x55EB6C
                        // which is inside 0x55EAB0 main and caused self-reentry.
                        NatMemInit ();
                        g_PpcContext.Gpr[2] = g_NatCfmMainToc;
                        g_PpcContext.Lr = 0x00100010u;
                        g_PpcContext.Pc = g_NatCfmMainEntry;
                        Print(L"C9LRFIX[0] entry=0x%08x lr=0x00100010\n",
                              (UINTN)g_NatCfmMainEntry);
                        // Program fragments use the FPU; the CFM launches
                        // programs with MSR[FP] enabled.  Without it the first
                        // `mffs` raises the FP-unavailable exception and
                        // dispatches through the (uninitialized) 0x800 vector.
                        g_PpcContext.Msr |= 0x00002000u;   // MSR[FP]
                        Print(L"  NATIVE-TERMINAL -> program fragment main "
                              L"0x%08x (r2=0x%08x, MSR=0x%08x) [was diag 0x100000]\n",
                              g_NatCfmMainEntry, g_NatCfmMainToc, g_PpcContext.Msr);
                        continue;
                    }
                    if (g_NatCfmEntryToc != 0u) {
                        // Native code at 0x100000 belongs to the CFM fragment the
                        // loader placed there; enter it with that fragment's TOC
                        // (its glues resolve *(r2-4) into its own import table)
                        // rather than QuickDraw's leftover r2.
                        g_PpcContext.Gpr[2] = g_NatCfmEntryToc;
                        Print(L"  NATIVE-TERMINAL r2 := fragment TOC 0x%08x "
                              L"for entry 0x100000\n", g_NatCfmEntryToc);
                    }
                    g_PpcContext.Pc = 0x00100000u;       // through the stub tail
                    continue;
                }
                if (g_C9HubState == 0u) {
                    UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                    g_C9HubState = 1u;
                    Print(L"C9HUBSTATE pc=0x%08x exec=%u r1=0x%08x "
                          L"[r1+8]=0x%08x r2=0x%08x r16=0x%08x "
                          L"r24=0x%08x r29=0x%08x r30=0x%08x lr=0x%08x "
                          L"ctr=0x%08x msr=0x%08x pending=%u "
                          L"entry=0x%08x\n",
                          Current, (UINT32)Executed, R1,
                          CpuRead32(R1 + 8u),
                          g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[16] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[29] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[30] & 0xFFFFFFFFu,
                          g_PpcContext.Lr & 0xFFFFFFFFu,
                          g_PpcContext.Ctr & 0xFFFFFFFFu,
                          (UINT32)g_PpcContext.Msr, g_NatTermPending,
                          g_NatCfmMainEntry);
                    Print(L"C9HUBREGS pc=0x%08x r17=0x%08x r18=0x%08x "
                          L"r19=0x%08x r20=0x%08x r21=0x%08x r22=0x%08x "
                          L"r23=0x%08x r24=0x%08x r25=0x%08x r26=0x%08x "
                          L"r27=0x%08x r28=0x%08x r29=0x%08x r30=0x%08x "
                          L"r31=0x%08x slot78=0x%08x\n",
                          Current,
                          g_PpcContext.Gpr[17] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[18] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[19] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[20] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[21] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[22] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[23] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[25] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[26] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[27] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[28] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[29] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[30] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[31] & 0xFFFFFFFFu,
                          CpuRead32(R1 + 0x78u));
                    if (g_C9Exports == 0u && g_NatCfmEntryFrag != NULL) {
                        g_C9Exports = 1u;
                        Print(L"C9EXPORTS count=%u\n",
                              (UINT32)g_NatCfmEntryFrag->exportCount);
                        for (UINT32 k = 0;
                             k < g_NatCfmEntryFrag->exportCount && k < 512u;
                             k++) {
                            UINT32 Ea = PefExportAddress(g_NatCfmEntryFrag,
                                                         &g_NatCfmEntryFrag->exports[k]);
                            if (Ea >= 0x00100000u && Ea < 0x00101000u) {
                                const char *Nm = g_NatCfmEntryFrag->exports[k].name;
                                Print(L"C9EXPORT %a 0x%08x\n",
                                      Nm != NULL ? Nm : "(null)", Ea);
                            }
                        }
                    }
                }
                if (g_QdReturnFrame != 0u && g_QdReturnDone == 0u) {
                    UINT32 Frame = g_QdReturnFrame;
                    g_QdReturnDone = 1u;
                    CpuWrite32(Frame + 8u, 0x0055EB6Cu);
                    CpuWrite32(0x0055EB6Cu, 0x80410014u);
                    CpuWrite32(0x0055EB70u, 0x8062FFC4u);
                    Print(L"C9ORIGRESTORE [0x55EB6C]=0x80410014 "
                          L"[0x55EB70]=0x8062FFC4\n");
                    Print(L"C9RETORIG frame=0x%08x [r1+8]=0x0055EB6C "
                          L"toc=0x%08x -> 0x4090A658 -> 0x55EB6C\n",
                          Frame, g_QdReturnToc);
                    g_PpcContext.Gpr[1] = Frame;
                    g_PpcContext.Gpr[2] = g_QdReturnToc;
                    g_PpcContext.Lr = 0x4090A658u;
                    g_PpcContext.Pc = 0x4090A658u;
                    continue;
                }
                Print(L"  NATIVE-TERMINAL RE-ENTRY: post-handoff control is "
                      L"looping through the hub (PC=0x%08x); terminating run\n",
                      Current);
                g_PpcContext.Pc = Current;
                return EFI_ABORTED;
            }
        }
        // NATDIAG-IMP diagnostic: the post-handoff diag/OS code at 0x100000
        // funnels native calls through the import glue at 0x1008C4:
        //   lwz r12,-4(r2); stw r2,0x14(r1); lwz r0,0(r12); lwz r2,4(r12);
        //   mtctr r0; bcctr
        // Dump the descriptor resolution (the bcctr target comes from [r12]).
        if (Current == 0x1008C4u && LogUnsupported != 0) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFF;
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFF;
            UINT32 RP = CpuRead32(R2 - 4u);
            UINT32 RA = CpuRead32(RP + 0u);
            UINT32 RB = CpuRead32(RP + 4u);
            Print(L"  NATDIAG-IMP at 0x1008C4 exec=%u r2=0x%08x [r2-4]=0x%08x "
                  L"r1=0x%08x [r1+8]=0x%08x LR=0x%08x ",
                  (UINT32)Executed, R2, RP, R1,
                  CpuRead32(R1 + 8u), g_PpcContext.Lr & 0xFFFFFFFF);
            if (RP == 0x40BA7680u) {
                Print(L"-> desc looped into hub (unresolved import)\n");
            } else {
                Print(L"-> desc{r0=0x%08x toc=0x%08x}\n", RA, RB);
            }
            g_NatImpProbes++;
        }
        if (Current == 0x1008D8u && g_NatImpProbes != 0) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFF;
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFF;
            UINT32 RP = CpuRead32(R2 - 4u);
            UINT32 RA = CpuRead32(RP + 0u);
            UINT32 RB = CpuRead32(RP + 4u);
            Print(L"  NATDIAG-BCTR at 0x1008D8 exec=%u r2=0x%08x [r2-4]=0x%08x "
                  L"ctr->0x%08x r12=0x%08x r0=0x%08x r1=0x%08x [r1+8]=0x%08x "
                  L"LR=0x%08x desc{r0=0x%08x toc=0x%08x}\n",
                  (UINT32)Executed, R2, RP, g_PpcContext.Ctr & 0xFFFFFFFF,
                  g_PpcContext.Gpr[12] & 0xFFFFFFFF, g_PpcContext.Gpr[0] & 0xFFFFFFFF,
                  R1, CpuRead32(R1 + 8u), g_PpcContext.Lr & 0xFFFFFFFF, RA, RB);
        }
        // Post-OS-handoff native-DR continuation: the C-68K takerover
        // (DrC68kTrapRequest == 2 -> M68kExecuteFromPPC) has been REMOVED.
        // SheepShaver reference (emul_ppc.cpp:1053-1084): the ROM's own PPC
        // DR runs the entire 68K OS loader natively; host C serves only the
        // patched EMUL_OP opcode-slot markers (interpreter.c:3188-3205 via
        // EmulOpDispatch), and 68K A-traps are serviced by the OS's own 68K
        // trap dispatcher under the DR. DrC68kTrapRequest is kept as a phase
        // marker only (set to 1 by OSINJECT) so the post-handoff DR dispatch
        // is observed, not diverted.
        if (Current == 0x40B6CA84 && Instr == 0x4E800421) {
            // Tail's `bctrl` (software fn ed.v[0x80C]). 68K MOVE #<imm>,SR
            // (0x46FC) routes here via entry[0x46FC] -> 0x40B6C570 bnsl cr2
            // -> 0x40B6CA68. r3 = address of imm word, r27 = SR value.
            // ed.v[0x80C] is always NULL -- the bctrl would jump to address 0.
            // Intercept, sync68K SR, advance r24 past the imm, and hand off
            // to the native 68K dispatch loop at 0x40B67C60.
            if (CpuRead32(0x0000B80C) == 0 && CpuRead16(g_PpcContext.Gpr[3] - 2) == 0x46FC) {
                UINT16 Sr = CpuRead16(g_PpcContext.Gpr[3]);
                g_PpcContext.Gpr[24] = g_PpcContext.Gpr[3] + 2;
                g_PpcContext.Gpr[25] = Sr >> 8;
                g_PpcContext.Gpr[26] = 0;
                g_PpcContext.Gpr[27] = 0;
                g_PpcContext.Gpr[29] = 0x40B80000;
                g_PpcContext.Xer = 0;
                g_PpcContext.Cr &= ~0x0F00000F;
                g_PpcContext.Cr = (g_PpcContext.Cr & ~0x00F00000) | 0x00100000;
                g_PpcContext.Pc = 0x40B67C60;
                Print(L"  MOVE-SR-HOOK 46FC SR=0x%04x r24=0x%08x CR=0x%08x -> 0x40b67c60\n",
                      Sr, g_PpcContext.Gpr[24], g_PpcContext.Cr);
                continue;
            }
        }
        if (Current == 0x40BA7380) {
            // entry[0x4E70] = 68K RESET (software fn ed.v[0x828]): reset the
            // external devices. Treated as a no-op; continue at opcode+2
            // (r24 already points there from the common dispatch).
            if (CpuRead32(0x0000B828) == 0 && CpuRead16(g_PpcContext.Gpr[24] - 2) == 0x4E70) {
                g_PpcContext.Gpr[27] = 0;
                g_PpcContext.Gpr[29] = 0x40B80000;
                g_PpcContext.Pc = 0x40B67C60;
                continue;
            }
        }
        if (Current == 0x40BA73D8 && Instr == 0x80BF087C) {
            // entry[0x4E7B] = 68K escape (software fn ed.v[0x87C]): the
            // dispatch has already consumed the 2-byte parameter word into
            // r27 and advanced r24 past the opcode (r24 = param address).
            // Treated as a no-op; advance r24 past the parameter and resume
            // the DR loop at the next 68K opcode.
            if (CpuRead32(0x0000B87C) == 0 && CpuRead16(g_PpcContext.Gpr[24] - 2) == 0x4E7B) {
                UINT32 Resume = g_PpcContext.Gpr[24] + 2;
                UINT16 Param = (UINT16)g_PpcContext.Gpr[27]; (void)Param;
                g_PpcContext.Gpr[24] = Resume;
                g_PpcContext.Gpr[27] = 0;
                g_PpcContext.Gpr[29] = 0x40B80000;
                g_PpcContext.Pc = 0x40B67C60;
                continue;
            }
        }
        // ---- 68K DR software-function trampoline (observation only) ----
        // The ROM's PPC DR emulator routes 68K opcodes that need a "software
        // function" (the DR's own PPC instruction generators) through a small
        // trampoline block at 0x40B6D7xx: `mtspr LR,r5; addi r6,r0,OFF; blrl`,
        // where r5 holds the function pointer read from the ed.v[0x800..0x834]
        // slot. Under the PPC-native pivot we do NOT substitute C-68K escapes;
        // this capture only records which ed.v[] slots the native DR references
        // (their contents and the 68K opcode routed through them) so remaining
        // DR-init gaps are visible.
        if (Current >= 0x40B6D740u && Current < 0x40B6D800u &&
            Instr == 0x4E800021 && g_PpcContext.Gpr[5] == 0) {
            {
                static UINT32 SoftFnRegionDumped = 0;
                if (SoftFnRegionDumped == 0) {
                    SoftFnRegionDumped = 1;
                    Print(L"  ed.v[0x800..0x880] (guest 0xB800):\n");
                    for (UINT32 I = 0; I < 32; I++) {
                    }
                }
            }
        }
        // Force-initialize R1Prev so the first change to 0x77E0 is caught even
        // if the value was nonzero at loop start. The change happens well after
        // DR handoff.
        static UINT32 R1Init = 0;
        if (R1Init == 0) {
            R1Init = 1;
            (void)0;
        }
        g_LastPc = Current;
        if (g_C9ResUpp != 0u && g_C9U1450ArgN < 8u &&
            Current == 0x40913490u) {
            UINT32 N = g_C9U1450ArgN++;
            Print(L"C9U1450ARG[%u] r3=0x%08x r4=0x%08x r5=0x%08x "
                  L"r6=0x%08x lr=0x%08x slot=0x%08x\n",
                  N, g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[6] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu, CpuRead32(0x00001450u));
        }
        if (g_C9ResUpp != 0u && g_C9U1450RetN < 8u &&
            Current == 0x0055CD94u) {
            UINT32 N = g_C9U1450RetN++;
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            Print(L"C9U1450RET[%u] r3=0x%08x r26=0x%08x r27=0x%08x "
                  L"r1=0x%08x [r1+8]=0x%08x lr=0x%08x\n",
                  N, g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[26] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[27] & 0xFFFFFFFFu, R1,
                  CpuRead32(R1 + 8u), g_PpcContext.Lr & 0xFFFFFFFFu);
        }
        if (g_C9ResArg2 != 0u && g_C9UppInstalled == 0u &&
            Current == 0x409137A0u) {
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 StubDesc = NatMemBindImport (NAT_MEM_H_RES_GET_UPP,
                                                  "GetResource");
            UINT32 Proc = CpuRead32 (StubDesc);
            UINT32 Upp = NatMemMakeRoutineDesc (Proc, 0x2F0u, 1u);
            UINT32 Old = CpuRead32 (0x00000E7Cu);
            CpuWrite32 (0x00000E7Cu, Upp);
            g_C9UppInstalled = 1u;
            Print(L"C9UPPIN pc=0x409137A0 r2=0x%08x slot=0x00000E7C "
                  L"was=0x%08x upp=0x%08x\n",
                  R2, Old, Upp);
        }
        if (g_C15TrapSeeded != 0u && Current == 0x4091ED5Cu && g_C15Ed5cLog < 4u) {
            g_C15Ed5cLog++;
            Print (L"C15ED5C[%u] r0=0x%08x r2=0x%08x r12=0x%08x r3=0x%08x lr=0x%08x\n",
                   g_C15Ed5cLog - 1u,
                   g_PpcContext.Gpr[0] & 0xFFFFFFFFu,
                   g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                   g_PpcContext.Gpr[12] & 0xFFFFFFFFu,
                   g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                   g_PpcContext.Lr & 0xFFFFFFFFu);
        }
        if (g_C9ResArg2 != 0u && g_C9ResImp == 0u &&
            Current == 0x4091ED1Cu) {
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 Desc = R2 - 0x574u;
            g_C9ResImp = 1u;
            Print(L"C9RESIMP pc=0x4091ED1C r2=0x%08x desc=0x%08x "
                  L"target=0x%08x toc=0x%08x r3=0x%08x r4=0x%08x "
                  L"r5=0x%08x r6=0x%08x slot=0x%08x upp=0x%08x\n",
                  R2, Desc, CpuRead32(Desc), CpuRead32(Desc + 4u),
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[6] & 0xFFFFFFFFu, 0x00000E7Cu,
                  CpuRead32(0x00000E7Cu));
        }
        if (g_C9ResImp != 0u && g_C9DispId == 0u &&
            Current == 0x0055F51Cu) {
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 Desc = R2 - 0x154u;
            g_C9DispId = 1u;
            Print(L"C9DISPID pc=0x0055F51C r2=0x%08x desc=0x%08x "
                  L"target=0x%08x toc=0x%08x r3=0x%08x r4=0x%08x "
                  L"r5=0x%08x r6=0x%08x\n",
                  R2, Desc, CpuRead32(Desc), CpuRead32(Desc + 4u),
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[6] & 0xFFFFFFFFu);
        }
        if (g_C9ResUpp != 0u && g_C9Syn2 == 0u &&
            Current == 0x4091ED18u) {
            UINT32 Desc = g_PpcContext.Gpr[12] & 0xFFFFFFFFu;
            g_C9Syn2 = 1u;
            Print(L"C9SYN2 pc=0x4091ED18 desc=0x%08x target=0x%08x "
                  L"toc=0x%08x ctr=0x%08x r3=0x%08x r4=0x%08x "
                  L"r5=0x%08x r6=0x%08x\n",
                  Desc, CpuRead32(Desc), CpuRead32(Desc + 4u),
                  g_PpcContext.Ctr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                   g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                   g_PpcContext.Gpr[6] & 0xFFFFFFFFu);
        }
        if (g_C9EntryN != 0u && Current == 0x0055ED54u &&
            g_C9Ed54N < 8u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 Desc = R2 - 0x230u;
            Print(L"C9ED54[%u] pc=0x%x r1=0x%x r2=0x%x savedtoc=0x%x "
                  L"desc=0x%x words=0x%x,0x%x lr=0x%x r3=0x%x r4=0x%x\n",
                  (UINT64)g_C9Ed54N, Current, R1, R2, CpuRead32(R1 + 0x14u),
                  Desc, CpuRead32(Desc), CpuRead32(Desc + 4u),
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu);
            g_C9Ed54N++;
            if (g_C9Ed54FixN < 64u &&
                (R2 < 0x100000u ||
                 (R2 >= 0xA0000000u && R2 < 0xA0010000u &&
                  CpuRead32(R1 + 0x14u) == R2)) &&
                (g_PpcContext.Lr & 0xFFFFFFFFu) == 0x0055EB7Cu) {
                g_PpcContext.Gpr[2] = 0x0079800Cu;
                if (g_C9Ed54FixN == 0u) {
                    Print(L"C9ED54FIX[0] pc=0x%x r1=0x%x oldr2=0x%x "
                          L"newr2=0x%x lr=0x%x count=%u\n",
                          Current, R1, R2, 0x0079800Cu,
                          g_PpcContext.Lr & 0xFFFFFFFFu,
                          (UINT64)g_C9Ed54FixN);
                }
                g_C9Ed54FixN++;
            }
        }
        if (g_C9EntryN != 0u && Current == 0x0055D178u &&
            g_C9D178FixN < 64u) {
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            if (R2 < 0x00700000u || R2 >= 0x00800000u) {
                UINT32 Good = (g_C9GoodToc != 0u) ? g_C9GoodToc : 0x0079800Cu;
                if (g_C9D178FixN == 0u) {
                    Print(L"C9D178FIX[0] pc=0x%08x oldr2=0x%08x "
                          L"newr2=0x%08x lr=0x%08x r1=0x%08x\n",
                          Current, R2, Good,
                          g_PpcContext.Lr & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[1] & 0xFFFFFFFFu);
                }
                g_C9D178FixN++;
                g_PpcContext.Gpr[2] = Good;
            }
        }
        if (g_C9EntryN != 0u && g_C9R12TrackN < 16u &&
            (g_PpcContext.Gpr[12] & 0xFFFFFFFFu) == 0x00798328u) {
            UINT32 N = g_C9R12TrackN;
            Print(L"C9R12TRACK[%u] pc=0x%08x instr=0x%08x lr=0x%08x "
                  L"r2=0x%08x r1=0x%08x ctr=0x%08x prevpc=0x%08x "
                  L"previnstr=0x%08x\n",
                  (UINT64)N, Current, Instr,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                  g_PpcContext.Ctr & 0xFFFFFFFFu,
                  g_LastPc, CpuRead32(g_LastPc & ~3u));
            g_C9R12TrackN++;
        }
        if (g_C9CopyN < 32u && Current == 0x40BA7680u) {
            Print(L"C9COPY[%u] r3=0x%08x r4=0x%08x r5=0x%08x "
                  L"r6=0x%08x r7=0x%08x r8=0x%08x lr=0x%08x\n",
                  g_C9CopyN,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[6] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[7] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[8] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9CopyN++;
        }
        if (g_C9EntryN != 0u && g_C9JtDerefN < 16u &&
            Current == 0x0011EAE0u) {
            UINT32 OldCtr = g_PpcContext.Ctr & 0xFFFFFFFFu;
            if (OldCtr >= 0x00010000u && OldCtr < 0x01000000u) {
                UINT32 Code = CpuRead32(OldCtr);
                UINT32 Toc = CpuRead32(OldCtr + 4u);
                if ((Code & 3u) == 0u &&
                    Code >= 0x00010000u && Code < 0x01000000u &&
                    Toc >= 0x00010000u && Toc < 0x01000000u) {
                    if (g_C9JtDerefN == 0u) {
                        Print(L"C9JTDEREF[0] pc=0x%08x oldctr=0x%08x "
                              L"code=0x%08x toc=0x%08x oldr2=0x%08x lr=0x%08x\n",
                              Current, OldCtr, Code, Toc,
                              g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                              g_PpcContext.Lr & 0xFFFFFFFFu);
                    }
                    g_C9JtDerefN++;
                    g_PpcContext.Ctr = Code;
                    g_PpcContext.Gpr[2] = Toc;
                }
            }
        }

        if (g_C9EntryN != 0u && g_C9JtCtxN < 4u &&
            Current == 0x0011E780u) {
            Print(L"C9JTCALL[%u] pc=0x%08x instr=0x%08x ctr=0x%08x lr=0x%08x "
                  L"r11=0x%08x r12=0x%08x r1=0x%08x "
                  L"b-16=%08x %08x %08x %08x b+0=%08x %08x %08x %08x\n",
                  (UINT64)g_C9JtCtxN, Current, Instr,
                  g_PpcContext.Ctr & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[11] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[12] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                  CpuRead32(Current - 16u), CpuRead32(Current - 12u),
                  CpuRead32(Current - 8u), CpuRead32(Current - 4u),
                  CpuRead32(Current), CpuRead32(Current + 4u),
                  CpuRead32(Current + 8u), CpuRead32(Current + 12u));
            g_C9JtCtxN++;
        }
        if (g_C9EntryN != 0u && g_C9ThunkFixN < 64u &&
            Current >= 0x0055C000u && Current <= 0x0055F000u &&
            (Instr & 0xFC000003u) == 0x48000001u) {
            INT32 Delta = (INT32)((Instr & 0x03FFFFFCu) << 6) >> 6;
            UINT32 Target = Current + (UINT32)Delta;
            if (Target == 0x0055F0B4u || Target == 0x0055F0CCu ||
                Target == 0x0055F504u || Target == 0x0055ED54u) {
                UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
                if (R2 < 0x00700000u || R2 >= 0x00800000u) {
                    UINT32 Good = (g_C9GoodToc != 0u)
                        ? g_C9GoodToc : 0x0079800Cu;
                    if (g_C9ThunkFixN == 0u) {
                        Print(L"C9THUNKTOFIX[0] pc=0x%08x target=0x%08x "
                              L"oldr2=0x%08x newr2=0x%08x lr=0x%08x\n",
                              Current, Target, R2, Good,
                              g_PpcContext.Lr & 0xFFFFFFFFu);
                    }
                    g_C9ThunkFixN++;
                    g_PpcContext.Gpr[2] = Good;
                }
            }
        }
        if (g_C9EntryN != 0u && Current == 0x0001F784u &&
            g_C9OuterCmpN < 16u) {
            UINT32 R28 = g_PpcContext.Gpr[28] & 0xFFFFFFFFu;
            Print(L"C9OUTERCMP[%u] pc=0x%x r25=0x%x r26=0x%x r27=0x%x "
                  L"r28=0x%x r29=0x%x r30=0x%x r31=0x%x limit=0x%x "
                  L"r3=0x%x r4=0x%x lr=0x%x\n",
                  (UINT64)g_C9OuterCmpN, Current,
                  g_PpcContext.Gpr[25] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[26] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[27] & 0xFFFFFFFFu, R28,
                  g_PpcContext.Gpr[29] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[30] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[31] & 0xFFFFFFFFu, CpuRead32(R28 + 4u),
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9OuterCmpN++;
        }
        if (g_C9EntryN != 0u && g_C9ImpCallN < 8u &&
            Current == 0x0001EB10u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            Print(L"C9IMPCALL[%u] pc=0x%08x r2=0x%08x saved_toc=0x%08x "
                  L"r12=0x%08x lr=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x "
                  L"r6=0x%08x r7=0x%08x\n",
                  g_C9ImpCallN, Current, g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                  CpuRead32(R1 + 0x14u), g_PpcContext.Gpr[12] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[6] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[7] & 0xFFFFFFFFu);
            g_C9ImpCallN++;
        }
        if (g_C9EntryN != 0u && Current == 0x00047BF8u) {
            UINT32 Desc = g_PpcContext.Gpr[12] & 0xFFFFFFFFu;
            UINT32 R30 = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
            if (g_C9IterDumpN < 4u) {
                Print(L"C9ITERDUMP[%u] pc=0x%x desc=0x%x code=0x%x toc=0x%x "
                      L"lr=0x%x r1=0x%x r2=0x%x r3=0x%x r4=0x%x r5=0x%x "
                      L"r6=0x%x r7=0x%x r8=0x%x r30=0x%x ctr=0x%x\n",
                      (UINT64)g_C9IterDumpN, Current, Desc, CpuRead32(Desc),
                      CpuRead32(Desc + 4u), g_PpcContext.Lr & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[6] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[7] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[8] & 0xFFFFFFFFu, R30,
                      g_PpcContext.Ctr & 0xFFFFFFFFu);
                for (UINTN Q = 0; Q < 16u; Q++) {
                    Print(L"C9ITERDUMPW[%u] off=0x%x val=0x%x\n",
                          (UINT64)g_C9IterDumpN, (UINTN)(Q * 4u),
                          CpuRead32(R30 + (UINT32)Q * 4u));
                }
                g_C9IterDumpN++;
            }
            if (g_C9IterFixN < 64u &&
                (g_PpcContext.Lr & 0xFFFFFFFFu) == 0x0001EC08u &&
                (g_PpcContext.Gpr[3] & 0xFFFFFFFFu) == R30 + 0x10u) {
                UINT32 Target = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
                UINT32 Old = CpuRead32(Target);
                UINT32 End = CpuRead32(R30 + 0x0Cu);
                CpuWrite32(Target, End);
                if (g_C9IterFixN < 4u) {
                    Print(L"C9ITERFIX[%u] r30=0x%x target=0x%x old=0x%x "
                          L"end=0x%x new=0x%x\n",
                          (UINT64)g_C9IterFixN, R30, Target, Old, End,
                          CpuRead32(Target));
                }
                g_C9IterFixN++;
                if (g_C9IterFixN == 4u) {
                    Print(L"C9ITERFIXN[0] repeated=%u last_r30=0x%x\n",
                          (UINT64)g_C9IterFixN, R30);
                }
            }
        }
        if (g_C9EntryN != 0u && g_C9Cup68kN < 64u &&
            CpuRead32(Current) == 0x4E800420u) {
            UINT32 Desc = g_PpcContext.Gpr[12] & 0xFFFFFFFFu;
            UINT32 Code = CpuRead32(Desc);
            UINT32 Ctr = g_PpcContext.Ctr & 0xFFFFFFFFu;
            if ((Code == 0u || Code == 0x48E70718u) && Ctr == Code) {
                if (Desc == 0x8182F5F4u && g_C9TvSlotN < 4u) {
                    UINT32 LoadPc = Current - 0x14u;
                    UINT32 LoadInstr = CpuRead32(LoadPc);
                    INT16 Disp = (INT16)(LoadInstr & 0xFFFFu);
                    UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                    UINT32 SavedToc = CpuRead32(R1 + 0x14u);
                    UINT32 Slot = SavedToc + (UINT32)Disp;
                    Print(L"C9TVSLOT[%u] pc=0x%x desc=0x%x loadpc=0x%x instr=0x%x r1=0x%x savedtoc=0x%x disp=%d slot=0x%x slotval=0x%x\n",
                          (UINT64)g_C9TvSlotN, Current, Desc, LoadPc,
                          LoadInstr, R1, SavedToc, (INTN)Disp, Slot,
                          CpuRead32(Slot));
                    g_C9TvSlotN++;
                }
                UINT32 Out = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
                /* H-C501: only zero *(r30..+7) for the pre-Finder C9 ABI;
                   in Finder r30 holds live globals/objects (e.g. 0x248508F8). */
                if (g_C13JmpN == 0u) {
                    CpuWrite32(Out, 0u);
                    CpuWrite32(Out + 4u, 0u);
                }
                Print(L"C9HOSTSTUB[%u] pc=0x%08x desc=0x%08x code=0x%08x "
                      L"out=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x "
                      L"r6=0x%08x lr=0x%08x\n",
                      g_C9Cup68kN, Current, Desc, Code, Out,
                      g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[6] & 0xFFFFFFFFu,
                      g_PpcContext.Lr & 0xFFFFFFFFu);
                Print(L"C9CUP68K[%u] pc=0x%08x desc=0x%08x code=0x%08x "
                      L"res=0 lr=0x%08x\n",
                      g_C9Cup68kN, Current, Desc, Code,
                      g_PpcContext.Lr & 0xFFFFFFFFu);
                if (g_NatCfmMap != NULL && g_NatCfmMapN < 65536u &&
                    g_C9HostNearN < 16u) {
                    UINTN Mi;
                    for (Mi = 0; Mi < g_NatCfmMapN && g_C9HostNearN < 16u; Mi++) {
                        UINT32 Addr = g_NatCfmMap[Mi].addr;
                        UINT32 Delta = (Addr >= Desc) ? Addr - Desc : Desc - Addr;
                        if (Delta <= 0x10000u) {
                            Print(L"C9NEARMAP[%u] desc=0x%08x addr=0x%08x "
                                  L"delta=0x%08x name=%a\n",
                                  g_C9HostNearN, Desc, Addr, Delta,
                                  g_NatCfmMap[Mi].name ? g_NatCfmMap[Mi].name : "");
                            g_C9HostNearN++;
                        }
                    }
                }
                g_C9Cup68kN++;
                g_PpcContext.Gpr[3] = 0u;
                g_PpcContext.Pc = g_PpcContext.Lr & 0xFFFFFFFFu;
                Executed++;
                continue;
            }
        }
        if (g_C9EntryN != 0u && g_C9BctrN < 8u && Current == 0x00046F50u) {
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 D = g_PpcContext.Gpr[12] & 0xFFFFFFFFu;
            Print(L"C9BCTR[%u] pc=0x%08x r2=0x%08x r12=0x%08x off=0x%08x "
                  L"code=0x%08x toc=0x%08x lr=0x%08x r0=0x%08x "
                  L"r5=0x%08x r6=0x%08x\n",
                  g_C9BctrN, Current, R2, D, D - R2, CpuRead32(D),
                  CpuRead32(D + 4u), g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[0] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[6] & 0xFFFFFFFFu);
            g_C9BctrN++;
        }
        if (g_C9ResUpp != 0u && g_C9Dlg2N < 8u && Current == 0x0055E570u) {
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 R30 = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
            UINT32 P = CpuRead32 (R2 - 0x48u);
            Print(L"C9DLG2[%u] pc=0x%08x r2=0x%08x p=0x%08x byte=%u "
                  L"r30=0x%08x [r30]=0x%08x lr=0x%08x\n",
                  g_C9Dlg2N, Current, R2, P, CpuRead32 (P) >> 24, R30,
                  CpuRead32 (R30), g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9Dlg2N++;
            Print(L"C11EXIT570[%u] r2=0x%08x [r2-24]=0x%08x [r2+56]=0x%08x lr=0x%08x\n",
                  (UINT32)(g_C9Dlg2N - 1u), R2, CpuRead32 (R2 - 24u),
                  CpuRead32 (R2 + 56u), g_PpcContext.Lr & 0xFFFFFFFFu);
        }
        if (g_C9ResUpp != 0u && g_C9Outer2N < 8u &&
            (Current == 0x0055EAC0u || Current == 0x0055ECD4u)) {
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 R30 = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
            Print(L"C9OUTER2[%u] pc=0x%08x r2=0x%08x r30=0x%08x "
                  L"init=0x%08x dlg=0x%08x flag=0x%08x\n",
                  g_C9Outer2N, Current, R2, R30, R2 + 0x38u,
                  CpuRead32(R2 - 0x48u), CpuRead32(0x00797060u));
            g_C9Outer2N++;
        }
        if (g_C9ResUpp != 0u && Current == 0x0055ECD4u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 SavedToc = CpuRead32(R1 + 0x14u);
            UINT32 Dlg = CpuRead32 (0x00797060u);
            if (g_C9DlgTocCtxN < 8u) {
                Print(L"C9DLGTOCCTX[%u] pc=0x%x r1=0x%x r2=0x%x "
                      L"savedtoc=0x%x lr=0x%x dlg=0x%x init=0x%x\n",
                      (UINT64)g_C9DlgTocCtxN, Current, R1, R2, SavedToc,
                      g_PpcContext.Lr & 0xFFFFFFFFu, Dlg,
                      CpuRead32(R2 + 0x38u));
                g_C9DlgTocCtxN++;
            }
            if (R2 >= 0xA0000000u && R2 <= 0xA1FFFFFFu &&
                (g_PpcContext.Lr & 0xFFFFFFFFu) == 0x0055ECD4u) {
                UINT32 OldLr = g_PpcContext.Lr & 0xFFFFFFFFu;
                UINT32 OldR2 = R2;
                R2 = 0x0079800Cu;
                g_PpcContext.Gpr[2] = R2;
                g_PpcContext.Lr = 0x0055EB6Cu;
                CpuWrite32(R1 + 8u, 0x0055EB6Cu);
                if (OldR2 >= 0xA1000000u && OldR2 <= 0xA1FFFFFFu &&
                    g_C9DlgRet2N == 0u) {
                    Print(L"C9DLGRET2[0] pc=0x%x r1=0x%x oldr2=0x%x "
                          L"oldlr=0x%x newlr=0x%x toc=0x%x\n",
                          Current, R1, OldR2, OldLr, 0x0055EB6Cu, R2);
                } else if (g_C9DlgRetN == 0u) {
                    Print(L"C9DLGRET[0] pc=0x%x r1=0x%x oldlr=0x%x "
                          L"newlr=0x%x toc=0x%x\n",
                          Current, R1, OldLr, 0x0055EB6Cu, R2);
                }
                if (OldR2 >= 0xA1000000u && OldR2 <= 0xA1FFFFFFu) {
                    g_C9DlgRet2N++;
                } else {
                    g_C9DlgRetN++;
                }
            }
            if (Dlg != 0u) {
                // H-C454: disabled. This misidentified 0x73636176 ("scav") as a
                // dialog pointer and forced [r2+0x38]=0x00010000, causing 0x55ECD4
                // to exit the WaitNextEvent loop on pass 0 (premature main quit).
                // Keep H-C452 (r30 restore at 0x55EC90) so the real flag is read.
                (void)Dlg;
            }
        }
        if (g_C10D838Entry < 8u && Current == 0x0055D838u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            g_C10D838RetPc = g_PpcContext.Lr & 0xFFFFFFFFu;
            Print(L"C10D838E[%u] pc=0x%08x lr=0x%08x r1=0x%08x r2=0x%08x "
                  L"r3=0x%08x\n",
                  g_C10D838Entry, Current, g_C10D838RetPc, R1,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu);
            g_C10D838Entry++;
        }
        if (g_C10D838Entry != 0u && g_C10D838Exit < 8u && g_C10D838RetPc != 0u &&
            Current == g_C10D838RetPc) {
            Print(L"C10D838X[%u] pc=0x%08x lr=0x%08x r1=0x%08x r3=0x%08x\n",
                  g_C10D838Exit, Current, g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu);
            g_C10D838Exit++;
        }
        if (g_C9EntryN < 8u && Current == 0x0055EAB0u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            Print(L"C9ENTRY[%u] pc=0x%08x lr=0x%08x ctr=0x%08x r1=0x%08x "
                  L"oldlr=0x%08x +68=0x%08x r0=0x%08x resupp=%u\n",
                  g_C9EntryN, Current, g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Ctr & 0xFFFFFFFFu, R1, CpuRead32(R1 + 8u),
                  CpuRead32(R1 + 0x68u),
                  g_PpcContext.Gpr[0] & 0xFFFFFFFFu, g_C9ResUpp);
            if (g_C9EntryN == 0u) {
                Print(L"C9BR2[0] pc=0x%08x prevpc=0x%08x previnst=0x%08x "
                      L"lr=0x%08x ctr=0x%08x\n",
                      Current, g_C9PrevFetchPc, g_C9PrevFetchInstr,
                      g_PpcContext.Lr & 0xFFFFFFFFu,
                      g_PpcContext.Ctr & 0xFFFFFFFFu);
            }
            g_C9EntryN++;
        }
        if (g_C9ResUpp != 0u && g_C9EpiN < 8u && Current == 0x0055ECE8u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            Print(L"C9EPI[%u] pc=0x%08x r1=0x%08x [r1]=0x%08x "
                  L"[r1+4]=0x%08x [r1+8]=0x%08x lr=0x%08x ctr=0x%08x "
                  L"r0=0x%08x\n",
                  g_C9EpiN, Current, R1, CpuRead32(R1), CpuRead32(R1 + 4u),
                  CpuRead32(R1 + 8u), g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Ctr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[0] & 0xFFFFFFFFu);
            g_C9EpiN++;
        }
        if (g_C9ResUpp != 0u && g_C9Epi2N < 8u && Current == 0x0055ECE8u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            Print(L"C9EPI2[%u] pc=0x%08x r1=0x%08x +60=0x%08x +64=0x%08x "
                  L"+68=0x%08x +6c=0x%08x +70=0x%08x +74=0x%08x\n",
                  g_C9Epi2N, Current, R1, CpuRead32(R1 + 0x60u),
                  CpuRead32(R1 + 0x64u), CpuRead32(R1 + 0x68u),
                  CpuRead32(R1 + 0x6Cu), CpuRead32(R1 + 0x70u),
                  CpuRead32(R1 + 0x74u));
            g_C9Epi2N++;
        }
        if (g_C9ResUpp != 0u && g_C9EpiFixN < 64u &&
            Current == 0x0055ECE8u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            UINT32 Slot = R1 + 0x68u;
            UINT32 SlotVal = CpuRead32(Slot);
            if (SlotVal == 0u ||
                (SlotVal >= 0xA0002000u && SlotVal <= 0xA0002FFFu)) {
                CpuWrite32(Slot, 0x00100010u);
                if (g_C9EpiFixN == 0u) {
                    Print(L"C9EPIFIX[0] pc=0x%x r1=0x%x slot=0x%x "
                          L"old=0x%x new=0x00100010\n",
                          Current, R1, Slot, SlotVal);
                }
                g_C9EpiFixN++;
            }
        }
        if (g_C9ResUpp != 0u && g_C9LhaN < 8u && Current == 0x0055ECD4u) {
            UINT32 R30 = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
            Print(L"C9LHA[%u] pc=0x%08x instr=0x%08x r30=0x%08x "
                  L"half16=%u word=0x%08x\n",
                  g_C9LhaN, Current, CpuRead32 (Current), R30,
                  CpuRead16 (R30), CpuRead32 (R30));
            g_C9LhaN++;
        }
        if (g_C11GoAwayN < 8u && Current == 0x0055E950u) {
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 R3 = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
            Print(L"C11GOAWAY[%u] pc=0x%08x r2=0x%08x r3=[r2-24]=0x%08x r4=0x%08x lr=0x%08x\n",
                  g_C11GoAwayN, Current, R2, R3, g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C11GoAwayN++;
        }
        if (g_C9ResUpp != 0u && g_C9OuterN < 8u &&
            (Current == 0x0055ECD4u || Current == 0x0055ECE4u)) {
            UINT32 R30 = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
            Print(L"C9OUTER[%u] pc=0x%08x r30=0x%08x half=%u "
                  L"r0=0x%08x r3=0x%08x lr=0x%08x\n",
                  g_C9OuterN, Current, R30,
                  (UINT32)(CpuRead32(R30) & 0xFFFFu),
                  g_PpcContext.Gpr[0] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9OuterN++;
        }
        if (g_C9ResUpp != 0u && g_C9Outer3N < 16u &&
            (Current == 0x0055ECD8u || Current == 0x0055ECE0u ||
             Current == 0x0055ECE4u)) {
            UINT32 R30 = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
            Print(L"C9OUTER3[%u] pc=0x%08x r30=0x%08x half=%u "
                  L"cr=0x%08x r0=0x%08x r3=0x%08x lr=0x%08x\n",
                  g_C9Outer3N, Current, R30,
                  (UINT32)(CpuRead32(R30) & 0xFFFFu),
                  g_PpcContext.Cr, g_PpcContext.Gpr[0] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9Outer3N++;
        }
        UINT32 Next = 0;
        EFI_STATUS Status = EFI_SUCCESS;
        if (Current >= 0x00600000 && Current < 0x00A00000) { extern UINT32 g_LastCupSavedLr; if (g_C15TrapSeeded != 0u && g_LastCupSavedLr == 0x40906960u && (g_PpcContext.Lr & 0xFFFFFFFFu) == 0x40906970u) { g_PpcContext.Gpr[3] = 0u; g_PpcContext.Pc = 0x40906970u; Current = 0x40906970u; } else if (g_LastCupSavedLr >= 0x40800000 && g_LastCupSavedLr < 0x50C00000) { g_PpcContext.Pc = g_LastCupSavedLr; g_PpcContext.Lr = g_LastCupSavedLr; Current = g_LastCupSavedLr; } else { UINT32 T = (g_PpcContext.Lr >= 0x40800000 && g_PpcContext.Lr < 0x50C00000) ? g_PpcContext.Lr : (Current + 16); g_PpcContext.Pc = T; Current = T; g_PpcContext.Lr = g_LastCupSavedLr; } }
        if (g_DrNativeHandoff != 0u && g_QdRenderSteered != 0u &&
            g_C4BlitPrinted != 0u && Current == 0x0000BA28u) {
            UINT32 GlueLr = g_PpcContext.Lr & 0xFFFFFFFFu;
            UINT32 Dst = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
            UINT32 Src = g_PpcContext.Gpr[4] & 0xFFFFFFFFu;
            if (g_C6GlueTrace < 12u) {
                Print(L"C6GLUE[%u] LR=0x%08x D=0x%08x S=0x%08x "
                      L"[D]=0x%08x [S]=0x%08x r27=0x%08x\n",
                      g_C6GlueTrace, GlueLr, Dst, Src,
                      CpuRead32(Dst), CpuRead32(Src),
                      g_PpcContext.Gpr[27] & 0xFFFFFFFFu);
                g_C6GlueTrace++;
            }
            if (GlueLr == 0x0001EBACu) {
                CpuWrite32(Dst, CpuRead32(Dst) + 1u);
            } else if (GlueLr == 0x0001EBBCu) {
                CpuWrite32(Dst, CpuRead32(Src));
                CpuWrite32(Dst + 4u, CpuRead32(Src + 4u));
            }
            g_PpcContext.Gpr[3] = 0x00001000u;
            Instr = 0x4E800020u;
        }
        if (g_C9ResUpp != 0u && g_C9DlgSlotN < 8u && Current == 0x0055F0E4u) {
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 Slot = R2 - 0x134u;
            UINT32 Old = CpuRead32 (Slot);
            Print(L"C9DLGSLOT[%u] pc=0x%08x r2=0x%08x slot=0x%08x val=0x%08x "
                  L"lr=0x%08x\n",
                  g_C9DlgSlotN, Current, R2, Slot, Old,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            if (g_C9DlgSlotN == 0u) {
                UINT32 Desc = NatMemBindImport (NAT_MEM_H_GETNEWDLG,
                                                "GetNewDialog");
                CpuWrite32 (Slot, Desc);
                {
                    UINT32 Idx = (Desc - NAT_MEM_STUB_BASE) / 8u;
                    Print(L"C9NEWDLGSLOT slot=0x%08x was=0x%08x desc=0x%08x "
                          L"code=0x%08x toc=0x%08x handler=%u\n",
                          Slot, Old, Desc, CpuRead32 (Desc),
                          CpuRead32 (Desc + 4u),
                          Idx < NAT_MEM_MAXSTUB ? NatMemStubHandler[Idx] : 0xFFFFFFFFu);
                }
            }
            g_C9DlgSlotN++;
        }
        if (g_C9ResUpp != 0u && g_C9EvN < 16u &&
            (Current == 0x0055CD90u || Current == 0x0055CDD4u)) {
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 R25 = g_PpcContext.Gpr[25] & 0xFFFFFFFFu;
            UINT32 R30 = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
            g_C9EvN++;
            Print(L"C9EVLOOP[%u] pc=0x%08x r2=0x%08x g1a4=0x%08x "
                  L"g1b8=0x%08x r25=0x%08x [r25]=0x%08x r30=0x%08x "
                  L"[r30]=0x%08x r26=0x%08x r31=0x%08x r3=0x%08x\n",
                  g_C9EvN - 1u, Current, R2, CpuRead32(R2 + 0x1A4u),
                  CpuRead32(R2 + 0x1B8u), R25, CpuRead32(R25), R30,
                  CpuRead32(R30), g_PpcContext.Gpr[26] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[31] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu);
        }
        if (g_C9ResUpp != 0u && g_C9GlueN < 16u &&
            (Current == 0x002BB25Cu || Current == 0x0055F788u)) {
            UINT32 Desc = g_PpcContext.Gpr[12] & 0xFFFFFFFFu;
            g_C9GlueN++;
            Print(L"C9GLUEUPP[%u] pc=0x%08x r2=0x%08x desc=0x%08x "
                  L"target=0x%08x toc=0x%08x r3=0x%08x r4=0x%08x "
                  L"r5=0x%08x lr=0x%08x\n",
                  g_C9GlueN - 1u, Current,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu, Desc,
                  CpuRead32(Desc), CpuRead32(Desc + 4u),
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
        }
        if (g_C6Progress != 0u && g_C9LoopLateN == 0u &&
            Executed >= 48000000u && Current == 0x00110F64u) {
            UINT32 R29 = g_PpcContext.Gpr[29] & 0xFFFFFFFFu;
            Print(L"C9LOOPLATE[0] pc=0x%x r24=0x%x r27=0x%x r29=0x%x "
                  L"n=0x%x ptr=0x%x lr=0x%x\n",
                  Current, g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[27] & 0xFFFFFFFFu, R29,
                  CpuRead32(R29), CpuRead32(R29 + 4u),
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9LoopLateN++;
        }
        if (g_C6Progress != 0u && g_C9LowFirstN == 0u &&
            Executed >= 12000000u && Current >= 0x00100000u &&
            Current < 0x00200000u) {
            Print(L"C9LOWFIRST[0] pc=0x%x r1=0x%x r2=0x%x r3=0x%x "
                  L"r4=0x%x r5=0x%x lr=0x%x\n",
                  Current, g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9LowFirstN++;
        }
        if (g_C6Progress != 0u && g_C9LowBlrN == 0u &&
            Instr == 0x4E800020u &&
            (g_PpcContext.Lr & 0xFFFFFFFFu) == 0x00110000u) {
            UINT32 R3 = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
            UINT32 R4 = g_PpcContext.Gpr[4] & 0xFFFFFFFFu;
            UINT32 R5 = g_PpcContext.Gpr[5] & 0xFFFFFFFFu;
            Print(L"C9LOWBLR[0] pc=0x%x r1=0x%x r2=0x%x r3=0x%x "
                  L"r4=0x%x r5=0x%x lr=0x%x "
                  L"m3=0x%x,%x,%x,%x m4=0x%x,%x m5=0x%x,%x "
                  L"ins=0x%x,%x,%x,%x,%x,%x,%x,%x\n",
                  Current, g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu, R3, R4, R5,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  CpuRead32(R3), CpuRead32(R3 + 4u), CpuRead32(R3 + 8u),
                  CpuRead32(R3 + 12u), CpuRead32(R4), CpuRead32(R4 + 4u),
                  CpuRead32(R5), CpuRead32(R5 + 4u),
                  CpuRead32(Current + 0xFFFFFFE0u),
                  CpuRead32(Current + 0xFFFFFFE4u),
                  CpuRead32(Current + 0xFFFFFFE8u),
                  CpuRead32(Current + 0xFFFFFFECu),
                  CpuRead32(Current + 0xFFFFFFF0u),
                  CpuRead32(Current + 0xFFFFFFF4u),
                  CpuRead32(Current + 0xFFFFFFF8u),
                  CpuRead32(Current + 0xFFFFFFFCu));
            g_C9LowBlrN++;
        }
        if (g_C6Progress != 0u && g_C9PadLoopN == 0u &&
            Executed >= 12000000u && Current == 0x00110FECu) {
            Print(L"C9PADLOOP[0] pc=0x%x r16=0x%x r18=0x%x r19=0x%x "
                  L"r24=0x%x r27=0x%x r29=0x%x lr=0x%x\n",
                  Current, g_PpcContext.Gpr[16] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[18] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[19] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[27] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[29] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9PadLoopN++;
        }
        if (g_C6Progress != 0u && g_C9PadFixN == 0u &&
            Executed >= 12000000u && Current == 0x00110FECu) {
            UINT32 Old18 = g_PpcContext.Gpr[18] & 0xFFFFFFFFu;
            if (Old18 > 0x100u) {
                g_PpcContext.Gpr[18] = 0x100u;
                Print(L"C9PADFIX[0] pc=0x%x old=0x%x new=0x%x "
                      L"lr=0x%x r1=0x%x\n",
                      Current, Old18, 0x100u,
                      g_PpcContext.Lr & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[1] & 0xFFFFFFFFu);
                g_C9PadFixN++;
            }
        }
        if (g_C6Progress != 0u && g_C9UppSeedN == 0u &&
            Executed >= 12000000u && Current == 0x0055F504u &&
            (g_PpcContext.Gpr[2] & 0xFFFFFFFFu) == 0u &&
            CpuRead32(0x4BF6D95Cu) == 0u) {
            CpuWrite32(0x4BF6D95Cu, 0x80BF0808u);
            CpuWrite32(0x4BF6D960u, 0x4BF6D95Cu);
            Print(L"C9UPPSEED[0] pc=0x%x desc=0x4BF6D95C "
                  L"w0=0x%x w4=0x%x lr=0x%x\n",
                  Current, CpuRead32(0x4BF6D95Cu),
                  CpuRead32(0x4BF6D960u),
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9UppSeedN++;
        }
        if (g_C6Progress != 0u && g_C9UppCtxN == 0u &&
            Executed >= 12000000u && Current == 0x0055F504u &&
            (g_PpcContext.Gpr[2] & 0xFFFFFFFFu) == 0u) {
            UINT32 ZeroDesc = CpuRead32(0xFFFFFE04u);
            UINT32 SysDesc = CpuRead32(0x715DBE0u);
            UINT32 RomDesc = CpuRead32(0x8182FE04u);
            Print(L"C9UPPCTX[0] pc=0x%x r2=0 r12=0x%x "
                  L"zero=0x%x w0=0x%x w4=0x%x "
                  L"sys=0x%x w0=0x%x w4=0x%x "
                  L"rom=0x%x w0=0x%x w4=0x%x lr=0x%x\n",
                  Current, g_PpcContext.Gpr[12] & 0xFFFFFFFFu,
                  ZeroDesc, CpuRead32(ZeroDesc), CpuRead32(ZeroDesc + 4u),
                  SysDesc, CpuRead32(SysDesc), CpuRead32(SysDesc + 4u),
                  RomDesc, CpuRead32(RomDesc), CpuRead32(RomDesc + 4u),
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9UppCtxN++;
        }
        if (g_C6Progress != 0u && g_C9UppTocN == 0u &&
            Executed >= 12000000u && Current == 0x0055F504u &&
            (g_PpcContext.Gpr[2] & 0xFFFFFFFFu) == 0u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            UINT32 SavedToc = CpuRead32(R1 + 0x14u);
            UINT32 Desc = CpuRead32(SavedToc + 0xFFFFFE04u);
            Print(L"C9UPPTOC[0] pc=0x%x r1=0x%x savedtoc=0x%x "
                  L"desc=0x%x w0=0x%x w4=0x%x lr=0x%x\n",
                  Current, R1, SavedToc, Desc, CpuRead32(Desc),
                  CpuRead32(Desc + 4u), g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9UppTocN++;
        }
        if (g_C6Progress != 0u && g_C9DescScanN == 0u &&
            Executed >= 12000000u && Current == 0x0055F504u &&
            (g_PpcContext.Gpr[2] & 0xFFFFFFFFu) == 0u) {
            Print(L"C9DESCSCAN[0] low=0x%x neg=0x%x "
                  L"d=0x%x,%x,%x,%x,%x,%x,%x,%x "
                  L"%x,%x,%x,%x,%x,%x,%x,%x\n",
                  CpuRead32(0x0000FE04u), CpuRead32(0xFFFFFE04u),
                  CpuRead32(0x4BF6D940u), CpuRead32(0x4BF6D944u),
                  CpuRead32(0x4BF6D948u), CpuRead32(0x4BF6D94Cu),
                  CpuRead32(0x4BF6D950u), CpuRead32(0x4BF6D954u),
                  CpuRead32(0x4BF6D958u), CpuRead32(0x4BF6D95Cu),
                  CpuRead32(0x4BF6D960u), CpuRead32(0x4BF6D964u),
                  CpuRead32(0x4BF6D968u), CpuRead32(0x4BF6D96Cu),
                  CpuRead32(0x4BF6D970u), CpuRead32(0x4BF6D974u),
                  CpuRead32(0x4BF6D978u), CpuRead32(0x4BF6D97Cu));
            g_C9DescScanN++;
        }
        if (g_C6Progress != 0u && g_C9FmtWidthFixN == 0u &&
            Executed >= 12000000u && Current == 0x00110F2Cu) {
            UINT32 Old19 = g_PpcContext.Gpr[19] & 0xFFFFFFFFu;
            if (Old19 > 0x100u) {
                g_PpcContext.Gpr[19] = 0x100u;
                Print(L"C9FMTWIDTH[0] pc=0x%x old=0x%x new=0x%x "
                      L"lr=0x%x r1=0x%x\n",
                      Current, Old19, 0x100u,
                      g_PpcContext.Lr & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[1] & 0xFFFFFFFFu);
                g_C9FmtWidthFixN++;
            }
        }
        if (g_C6Progress != 0u && g_C9FmtEntryN == 0u &&
            Executed >= 12000000u && Current >= 0x0010F000u &&
            Current <= 0x00111000u) {
            UINT32 R3 = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
            UINT32 R4 = g_PpcContext.Gpr[4] & 0xFFFFFFFFu;
            Print(L"C9FMTENTRY[0] pc=0x%x r1=0x%x r2=0x%x r3=0x%x "
                  L"r4=0x%x r5=0x%x lr=0x%x "
                  L"m3=0x%x,%x,%x,%x m4=0x%x,%x,%x,%x\n",
                  Current, g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu, R3, R4,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  CpuRead32(R3), CpuRead32(R3 + 4u), CpuRead32(R3 + 8u),
                  CpuRead32(R3 + 12u), CpuRead32(R4), CpuRead32(R4 + 4u),
                  CpuRead32(R4 + 8u), CpuRead32(R4 + 12u));
            {
                CHAR8 Fmt[49];
                UINTN Fi;
                for (Fi = 0; Fi < 48u; Fi++) {
                    Fmt[Fi] = (CHAR8)PpcMmuReadByte(R4 + Fi);
                }
                Fmt[48] = 0;
                Print(L"C9FMTSTR[0] %a\n", Fmt);
            }
            g_C9FmtEntryN++;
        }
        if (g_C6Progress != 0u && g_C9FmtArgN < 8u &&
            Executed >= 12000000u && Current == 0x00110F64u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            UINT32 Args = CpuRead32(R1 + 0x194u);
            UINT32 Out = CpuRead32(R1 + 0x1B4u);
            UINT32 Fmt = CpuRead32(R1 + 0x1B8u);
            Print(L"C9FMTARG[%u] pc=0x%x r1=0x%x fmt=0x%x args=0x%x "
                  L"out=0x%x savedlr=0x%x live21=0x%x live30=0x%x "
                  L"live31=0x%x st=0x%x,%x,%x,%x,%x,%x,%x,%x "
                  L"f=0x%x,%x,%x,%x,%x,%x "
                  L"a=0x%x,%x,%x,%x,%x,%x\n",
                  (UINT64)g_C9FmtArgN, Current, R1, Fmt, Args, Out,
                  CpuRead32(R1 + 0x1D8u),
                  g_PpcContext.Gpr[21] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[30] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[31] & 0xFFFFFFFFu,
                  CpuRead32(R1 + 0x180u), CpuRead32(R1 + 0x188u),
                  CpuRead32(R1 + 0x190u), CpuRead32(R1 + 0x198u),
                  CpuRead32(R1 + 0x1A0u), CpuRead32(R1 + 0x1A8u),
                  CpuRead32(R1 + 0x1B0u), CpuRead32(R1 + 0x1B8u),
                  CpuRead32(Fmt), CpuRead32(Fmt + 4u), CpuRead32(Fmt + 8u),
                  CpuRead32(Fmt + 12u), CpuRead32(Fmt + 16u),
                  CpuRead32(Fmt + 20u), CpuRead32(Args),
                  CpuRead32(Args + 4u), CpuRead32(Args + 8u),
                  CpuRead32(Args + 12u), CpuRead32(Args + 16u),
                  CpuRead32(Args + 20u));
            g_C9FmtArgN++;
        }
        if (g_C6Progress != 0u && g_C9LoopRegsN < 8u &&
            Executed >= 12000000u && Current == 0x00110F64u) {
            UINT32 R29 = g_PpcContext.Gpr[29] & 0xFFFFFFFFu;
            Print(L"C9LOOPREGS[%u] pc=0x%x r16=0x%x r18=0x%x r19=0x%x "
                  L"r24=0x%x r27=0x%x r29=0x%x n=0x%x ptr=0x%x lr=0x%x\n",
                  (UINT64)g_C9LoopRegsN, Current,
                  g_PpcContext.Gpr[16] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[18] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[19] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[27] & 0xFFFFFFFFu, R29,
                  CpuRead32(R29), CpuRead32(R29 + 4u),
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9LoopRegsN++;
        }
        if (g_C6Progress != 0u && g_C9LowExitN == 0u &&
            Current == 0x00111040u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            Print(L"C9LOWEXIT[0] pc=0x%x r1=0x%x r2=0x%x r3=0x%x "
                  L"r27=0x%x lr=0x%x\n",
                  Current, R1, g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[27] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9LowExitN++;
        }
        if (g_C6Progress != 0u && g_C9LowCodeToc != 0u &&
            Current == 0x0011E76Cu &&
            (g_PpcContext.Gpr[2] & 0xFFFFFFFFu) == 0u) {
            g_PpcContext.Gpr[2] = g_C9LowCodeToc;
            if (g_C9LowTocFixN == 0u) {
                Print(L"C9LOWTOCFIX[0] pc=0x%x toc=0x%x desc=0x%x\n",
                      Current, g_C9LowCodeToc, g_C9LowCodeToc + 0x8FCu);
            }
            g_C9LowTocFixN++;
        }
        if (g_C6Progress != 0u && g_C9PrintfN < 8u &&
            (Current == 0x0011E6D8u || Current == 0x0011E6F0u)) {
            UINT32 Desc = g_PpcContext.Gpr[12] & 0xFFFFFFFFu;
            UINT32 Fmt = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
            UINT32 Args = g_PpcContext.Gpr[4] & 0xFFFFFFFFu;
            Print(L"C9PRINTF[%u] pc=0x%x desc=0x%x w0=0x%x w4=0x%x "
                  L"ctr=0x%x fmt=0x%x args=0x%x out=0x%x lr=0x%x "
                  L"f=0x%x,%x,%x,%x,%x,%x "
                  L"a=0x%x,%x,%x,%x,%x,%x\n",
                  (UINT64)g_C9PrintfN, Current, Desc, CpuRead32(Desc),
                  CpuRead32(Desc + 4u), g_PpcContext.Ctr & 0xFFFFFFFFu,
                  Fmt, Args, g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu,
                  CpuRead32(Fmt), CpuRead32(Fmt + 4u), CpuRead32(Fmt + 8u),
                  CpuRead32(Fmt + 12u), CpuRead32(Fmt + 16u),
                  CpuRead32(Fmt + 20u), CpuRead32(Args),
                  CpuRead32(Args + 4u), CpuRead32(Args + 8u),
                  CpuRead32(Args + 12u), CpuRead32(Args + 16u),
                  CpuRead32(Args + 20u));
            g_C9PrintfN++;
        }
        if (g_C6Progress != 0u && g_C9WaitProbeN < 16u &&
            Current == 0x0055D178u) {
            UINT32 R29 = g_PpcContext.Gpr[29] & 0xFFFFFFFFu;
            UINT32 R30 = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
            Print(L"C9WAITPROBE[%u] pc=0x%x r3=*0x%x=0x%x r4=0x%x r5=0x%x "
                  L"r9=0x%x r31=0x%x lr=0x%x\n",
                  (UINT64)g_C9WaitProbeN, Current,
                  R29, CpuRead32(R29), R30,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[9] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[31] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9WaitProbeN++;
        }
        if (g_C6Progress != 0u && g_C9OuterN < 12u && Current == 0x0055D248u) {
            Print(L"C9D248[%u] lr=0x%x r1=0x%x r2=0x%x r3=0x%x\n",
                  (UINT64)g_C9OuterN, g_PpcContext.Lr & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFFu);
            g_C9OuterN++;
        }
        if (g_C6Progress != 0u && g_C9Outer2N < 12u && Current == 0x0055D684u) {
            Print(L"C9D684[%u] r3=0x%x lr=0x%x\n",
                  (UINT64)g_C9Outer2N, g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9Outer2N++;
        }
        if (g_C6Progress != 0u && g_C9Outer3N < 16u && Current == 0x0055D5C0u) {
            Print(L"C9D5C0[%u] r3=0x%x r30=0x%x r31=0x%x\n",
                  (UINT64)g_C9Outer3N, g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[30] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[31] & 0xFFFFFFFFu);
            g_C9Outer3N++;
        }
        if (g_C6Progress != 0u && g_C9StopMemN < 16u && Current == 0x0055D624u) {
            Print(L"C9D624[%u] r0=[r24]=0x%x r24=0x%x r31=0x%x\n",
                  (UINT64)g_C9StopMemN, CpuRead32(g_PpcContext.Gpr[24] & 0xFFFFFFFFu),
                  g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[31] & 0xFFFFFFFFu);
            g_C9StopMemN++;
        }
        if (g_C6Progress != 0u && g_C9LhaN < 16u && Current == 0x0055D668u) {
            Print(L"C9D668[%u] r31=0x%x r27=0x%x r29=*dlg=0x%x\n",
                  (UINT64)g_C9LhaN, g_PpcContext.Gpr[31] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[27] & 0xFFFFFFFFu,
                  CpuRead32(g_PpcContext.Gpr[29] & 0xFFFFFFFFu));
            g_C9LhaN++;
        }
        if (g_C6Progress != 0u && g_C9Res2N < 8u && Current == 0x0055D660u) {
            Print(L"C9D660[%u] r3(retCD3C)=0x%x r31(wlocRes?)=0x%x [r2+3C]=0x%x "
                  L"[r2-54]=0x%x dlg=0x%x\n",
                  (UINT64)g_C9Res2N, g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[31] & 0xFFFFFFFFu,
                  CpuRead32((g_PpcContext.Gpr[2] & 0xFFFFFFFFu) + 0x3Cu),
                  CpuRead32((g_PpcContext.Gpr[2] & 0xFFFFFFFFu) - 0x54u),
                  CpuRead32(g_PpcContext.Gpr[29] & 0xFFFFFFFFu));
            g_C9Res2N++;
        }
        if (g_C6Progress != 0u && g_C9StopCallN < 8u && Current == 0x409121D8u) {
            Print(L"C9R121D8[%u] r3=0x%x r4=0x%x r5=0x%x r6=0x%x lr=0x%x\n",
                  (UINT64)g_C9StopCallN, g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[6] & 0xFFFFFFFFu,
                  g_PpcContext.Lr & 0xFFFFFFFFu);
            g_C9StopCallN++;
        }
        if (g_C6Progress != 0u && Current == 0x0055EC90u) {
            UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
            UINT32 R30 = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
            UINT32 Slot38 = R2 + 0x38u;
            UINT32 Slot1BC = R2 + 0x1BCu;
            if (g_C9LoopRegsN < 12u) {
                Print(L"C9EC90[%u] r30=0x%x *r30.h=0x%x r5=0x%x r3=0x%x r31=0x%x lr=0x%x "
                      L"r2=0x%x [r2+38]=0x%x [r2+1BC]=0x%x\n",
                      (UINT64)g_C9LoopRegsN, R30, (UINT32)CpuRead16(R30),
                      g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[31] & 0xFFFFFFFFu,
                      g_PpcContext.Lr & 0xFFFFFFFFu,
                      R2, CpuRead32(Slot38), CpuRead32(Slot1BC));
            }
            if (R2 == 0x0079800Cu && R30 != Slot38) {
                if (g_C9Ec90FixN < 8u) {
                    Print(L"C9EC90FIX[%u] oldr30=0x%x newr30=0x%x [r2+38]=0x%x\n",
                          (UINT64)g_C9Ec90FixN, R30, Slot38, CpuRead32(Slot38));
                }
                g_C9Ec90FixN++;
                g_PpcContext.Gpr[30] = Slot38;
            }
            g_C9LoopRegsN++;
        }
        if (g_C6Progress != 0u && Instr == 0x4E800420u) {
                UINT32 Ctr = g_PpcContext.Ctr & 0xFFFFFFFFu;
                UINT32 Desc = g_PpcContext.Gpr[12] & 0xFFFFFFFFu;
                BOOLEAN SkipHighCtrFix = FALSE;
                if (Ctr == 0x80BF0808u &&
                    (g_PpcContext.Lr & 0xFFFFFFFFu) >= 0x0055C000u &&
                    (g_PpcContext.Lr & 0xFFFFFFFFu) <= 0x0055EFFFu) {
                    UINT32 Lr = g_PpcContext.Lr & 0xFFFFFFFFu;
                    SkipHighCtrFix = TRUE;
                    g_PpcContext.Ctr = Lr;
                    if (g_C9NopRetN == 0u) {
                        Print(L"C9NOPRET[0] pc=0x%x desc=0x%x ctr=0x%x lr=0x%x\n",
                              Current, Desc, Ctr, Lr);
                    }
                    g_C9NopRetN++;
                }
                if (g_C9LowEntryN == 0u && Ctr == 0x00110000u) {
                    Print(L"C9LOWENTRY[0] pc=0x%x desc=0x%x w0=0x%x "
                          L"w4=0x%x r1=0x%x r2=0x%x r3=0x%x r4=0x%x "
                          L"r5=0x%x lr=0x%x\n",
                          Current, Desc, CpuRead32(Desc),
                          CpuRead32(Desc + 4u),
                          g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                          g_PpcContext.Lr & 0xFFFFFFFFu);
                    g_C9LowEntryN++;
                }
                if (g_C9LowUppN < 16u && Executed >= 12000000u &&
                    (Current == 0x0011E768u || Current == 0x0011E7C8u ||
                     Current == 0x0011E7E0u || Current == 0x0011ED08u ||
                     Current == 0x0011EF00u)) {
                    Print(L"C9LOWUPP[%u] pc=0x%x r2=0x%x desc=0x%x "
                          L"w0=0x%x w4=0x%x r3=0x%x r4=0x%x "
                          L"lr=0x%x ctr=0x%x\n",
                          (UINT64)g_C9LowUppN, Current,
                          g_PpcContext.Gpr[2] & 0xFFFFFFFFu, Desc,
                          CpuRead32(Desc), CpuRead32(Desc + 4u),
                          g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                          g_PpcContext.Lr & 0xFFFFFFFFu, Ctr);
                    g_C9LowUppN++;
                }
                if (g_C9EntryN != 0u && g_C9Ed68CtxN < 8u &&
                    Current == 0x0055ED68u &&
                    (g_PpcContext.Lr & 0xFFFFFFFFu) == 0x0055EB7Cu &&
                    Ctr == 0u) {
                    UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                    Print(L"C9ED68CTX[%u] pc=0x%x r1=0x%x r2=0x%x "
                          L"desc=0x%x w0=0x%x w4=0x%x savedtoc=0x%x "
                          L"lr=0x%x ctr=0x%x\n",
                          (UINT64)g_C9Ed68CtxN, Current, R1,
                          g_PpcContext.Gpr[2] & 0xFFFFFFFFu, Desc,
                          CpuRead32(Desc), CpuRead32(Desc + 4u),
                          CpuRead32(R1 + 0x14u),
                          g_PpcContext.Lr & 0xFFFFFFFFu, Ctr);
                    g_C9Ed68CtxN++;
                }
                if (g_C9EntryN != 0u && g_C9PostCapN < 16u && Ctr == 0u &&
                    (Current == 0x0055F770u || Current == 0x0055F788u ||
                     Current == 0x0055F7A0u || Current == 0x0055F488u ||
                     Current == 0x0055F260u)) {
                    UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                    Print(L"C9POSTCAP[%u] pc=0x%x r1=0x%x r2=0x%x "
                          L"desc=0x%x w0=0x%x w4=0x%x savedtoc=0x%x "
                          L"lr=0x%x ctr=0x%x\n",
                          (UINT64)g_C9PostCapN, Current, R1,
                          g_PpcContext.Gpr[2] & 0xFFFFFFFFu, Desc,
                          CpuRead32(Desc), CpuRead32(Desc + 4u),
                          CpuRead32(R1 + 0x14u),
                          g_PpcContext.Lr & 0xFFFFFFFFu, Ctr);
                    g_C9PostCapN++;
                }
                if (g_C9EntryN != 0u && g_C9RtsDescN < 8u &&
                    Desc >= 0x80BD0000u && Desc < 0x80C00000u) {
                    UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                    Print(L"C9RTSDESC[%u] pc=0x%x r1=0x%x r2=0x%x "
                          L"desc=0x%x w0=0x%x w4=0x%x savedtoc=0x%x "
                          L"lr=0x%x ctr=0x%x\n",
                          (UINT64)g_C9RtsDescN, Current, R1,
                          g_PpcContext.Gpr[2] & 0xFFFFFFFFu, Desc,
                          CpuRead32(Desc), CpuRead32(Desc + 4u),
                          CpuRead32(R1 + 0x14u),
                          g_PpcContext.Lr & 0xFFFFFFFFu, Ctr);
                    g_C9RtsDescN++;
                }
                if (g_C9EntryN != 0u && g_C9LowBctrN < 8u &&
                    Executed >= 9000000u && Current == 0x0011E780u) {
                    UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                    Print(L"C9LOWBCTR[%u] pc=0x%x r1=0x%x r2=0x%x "
                          L"r12=0x%x desc=0x%x w0=0x%x w4=0x%x "
                          L"savedtoc=0x%x slot8=0x%x lr=0x%x ctr=0x%x\n",
                          (UINT64)g_C9LowBctrN, Current, R1,
                          g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[12] & 0xFFFFFFFFu, Desc,
                          CpuRead32(Desc), CpuRead32(Desc + 4u),
                          CpuRead32(R1 + 0x14u), CpuRead32(R1 + 8u),
                          g_PpcContext.Lr & 0xFFFFFFFFu, Ctr);
                    g_C9LowBctrN++;
                }
                if (g_C9EntryN != 0u && Desc >= 0x80BD0000u &&
                    Desc < 0x80C00000u &&
                    (g_PpcContext.Lr & 0xFFFFFFFFu) >= 0x0055C000u &&
                    (g_PpcContext.Lr & 0xFFFFFFFFu) <= 0x0055EFFFu) {
                    SkipHighCtrFix = TRUE;
                    g_PpcContext.Gpr[2] = 0x0079800Cu;
                    g_PpcContext.Ctr = g_PpcContext.Lr & 0xFFFFFFFFu;
                    if (g_C9RtsDescFixN == 0u) {
                        Print(L"C9RTSDESCFIX[0] pc=0x%x desc=0x%x "
                              L"lr=0x%x toc=0x79800C\n",
                              Current, Desc, (UINTN)g_PpcContext.Lr);
                    }
                    g_C9RtsDescFixN++;
                }
                if (g_C9EntryN != 0u && g_C9F518CtxN < 8u &&
                    Current == 0x0055F518u && Ctr == 0u) {
                    UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                    Print(L"C9F518CTX[%u] pc=0x%x r1=0x%x r2=0x%x "
                          L"desc=0x%x w0=0x%x w4=0x%x savedtoc=0x%x "
                          L"lr=0x%x slot8=0x%x\n",
                          (UINT64)g_C9F518CtxN, Current, R1,
                          g_PpcContext.Gpr[2] & 0xFFFFFFFFu, Desc,
                          CpuRead32(Desc), CpuRead32(Desc + 4u),
                          CpuRead32(R1 + 0x14u),
                          g_PpcContext.Lr & 0xFFFFFFFFu,
                          CpuRead32(R1 + 8u));
                    g_C9F518CtxN++;
                }
                if (g_C9EntryN != 0u && Current == 0x0055F518u &&
                    Ctr == 0u && CpuRead32(Desc) == 0u &&
                    CpuRead32(Desc + 4u) == 0u &&
                    (g_PpcContext.Lr & 0xFFFFFFFFu) >= 0x0055C000u &&
                    (g_PpcContext.Lr & 0xFFFFFFFFu) <= 0x0055EFFFu) {
                    SkipHighCtrFix = TRUE;
                    g_PpcContext.Ctr = g_PpcContext.Lr & 0xFFFFFFFFu;
                    if (g_C9F518FixN == 0u) {
                        Print(L"C9F518FIX[0] pc=0x%x desc=0x%x lr=0x%x\n",
                              Current, Desc,
                              (UINTN)g_PpcContext.Lr);
                    }
                    g_C9F518FixN++;
                }
                if (g_C9EntryN != 0u && Current == 0x0055ED68u &&
                    Desc == 0u && Ctr == 0u &&
                    (g_PpcContext.Lr & 0xFFFFFFFFu) == 0u) {
                    SkipHighCtrFix = TRUE;
                    g_PpcContext.Gpr[2] = 0x0079800Cu;
                    g_PpcContext.Lr = 0x0055EB7Cu;
                    g_PpcContext.Ctr = 0x0055EB7Cu;
                    if (g_C9Ed68ZFixN == 0u) {
                        Print(L"C9ED68ZFIX[0] pc=0x%x r1=0x%x "
                              L"lr=0x55EB7C toc=0x79800C\n",
                              Current,
                              g_PpcContext.Gpr[1] & 0xFFFFFFFFu);
                    }
                    g_C9Ed68ZFixN++;
                }
                if (g_C9EntryN != 0u && Desc == 0u &&
                    (g_PpcContext.Lr & 0xFFFFFFFFu) >= 0x0055C000u &&
                    (g_PpcContext.Lr & 0xFFFFFFFFu) <= 0x0055EFFFu) {
                    UINT32 Lr = g_PpcContext.Lr & 0xFFFFFFFFu;
                    SkipHighCtrFix = TRUE;
                    g_PpcContext.Ctr = Lr;
                    if (g_C9FeAllRetN < 16u) {
                        Print(L"C9FEALLRET[%u] pc=0x%x lr=0x%x r1=0x%x\n",
                              (UINT64)g_C9FeAllRetN, Current, Lr,
                              g_PpcContext.Gpr[1] & 0xFFFFFFFFu);
                        g_C9FeAllRetN++;
                    }
                }
                if (g_C9EntryN != 0u && !SkipHighCtrFix &&
                    g_C9FeCtxN < 16u && Desc == 0u &&
                    Ctr == 0xFE000000u) {
                    Print(L"C9FECTX[%u] pc=0x%x lr=0x%x r1=0x%x r2=0x%x "
                          L"savedtoc=0x%x ctr=0x%x\n",
                          (UINT64)g_C9FeCtxN, Current,
                          g_PpcContext.Lr & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                          CpuRead32((g_PpcContext.Gpr[1] & 0xFFFFFFFFu) +
                                    0x14u), Ctr);
                    g_C9FeCtxN++;
                }
                if (g_C9EntryN != 0u && g_C9ZDescCtxN < 8u &&
                    Desc == 0u && Ctr == 0xFE000000u) {
                    UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                    Print(L"C9ZDESCCTX[%u] pc=0x%x r1=0x%x r2=0x%x "
                          L"savedtoc=0x%x lr=0x%x ctr=0x%x r3=0x%x\n",
                          (UINT64)g_C9ZDescCtxN, Current, R1,
                          g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                          CpuRead32(R1 + 0x14u),
                          g_PpcContext.Lr & 0xFFFFFFFFu, Ctr,
                          g_PpcContext.Gpr[3] & 0xFFFFFFFFu);
                    g_C9ZDescCtxN++;
                }
                if (g_QdReturnDone != 0u && g_C9LoopUpp == 0u &&
                    Current == 0x4091ED30u) {
                    UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                    g_C9LoopUpp = 1u;
                    Print(L"C9LOOPUPP pc=0x4091ED30 r3=0x%08x r4=0x%08x "
                          L"r5=0x%08x r1=0x%08x [r1+8]=0x%08x lr=0x%08x "
                          L"desc=0x%08x ctr=0x%08x toc=0x%08x\n",
                          g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[5] & 0xFFFFFFFFu, R1,
                          CpuRead32(R1 + 8u),
                          g_PpcContext.Lr & 0xFFFFFFFFu, Desc, Ctr,
                          CpuRead32(Desc + 4u));
                }
                if (g_C9ResUpp != 0u && Desc == 0x00A00228u &&
                    g_C9NullSiteN < 16u) {
                    BOOLEAN Seen = FALSE;
                    for (UINT32 I = 0; I < g_C9NullSiteN; I++) {
                        if (g_C9NullSitePc[I] == Current &&
                            g_C9NullSiteCtr[I] == Ctr) {
                            Seen = TRUE;
                            break;
                        }
                    }
                    if (!Seen) {
                        UINT32 N = g_C9NullSiteN++;
                        g_C9NullSitePc[N] = Current;
                        g_C9NullSiteCtr[N] = Ctr;
                        Print(L"C9NULLSITE[%u] pc=0x%08x ctr=0x%08x\n",
                              N, Current, Ctr);
                    }
                }
                if (!SkipHighCtrFix &&
                (Ctr == 0u ||

                (Ctr >= 0x00A00000u && Ctr < 0x40800000u) ||
                Ctr >= 0x50C00000u) &&
                !((g_C9ResImp != 0u && Current == 0x4091ED30u &&
                   Desc == 0x00A00228u) ||
                   (g_C9ResUpp != 0u && Current == 0x4091ED18u &&
                    Desc == 0x00A00228u) ||
                    (g_C9ResUpp != 0u && Desc >= NAT_MEM_STUB_BASE &&
                     Desc < NAT_MEM_STUB_BASE + NAT_MEM_MAXSTUB * 8u &&
                     ((Desc - NAT_MEM_STUB_BASE) % 8u) == 0u &&
                     NatMemStubHandler[(Desc - NAT_MEM_STUB_BASE) / 8u] ==
                         NAT_MEM_H_GETNEWDLG) ||
                    (Ctr >= NAT_MEM_STUB_CODE &&
                     Ctr < NAT_MEM_STUB_CODE + NAT_MEM_MAXSTUB * 4u) ||
                    (g_C9DescReadN != 0u && Ctr == 0x80BF0808u &&
                     Desc >= 0x4BF6D764u && Desc <= 0x4BF6D960u) ||
                    (Ctr >= C13_FINDER_LO && Ctr < C13_FINDER_HI))) {


                Print(L"C6NULLFIX[%u] pc=0x%08x ctr=0x%08x desc=0x%08x "
                      L"route=0x0000BA20\n",
                      g_C6NullFix, Current, Ctr, Desc);
                if (Desc == 0x00A00228u && g_C9Desc228N < 2u) {
                    Print(L"C9DESC228[%u] d=%08x %08x %08x %08x %08x "
                          L"%08x %08x %08x ctr=%08x %08x %08x %08x\n",
                          (UINT64)g_C9Desc228N,
                          CpuRead32(0x00A00228u), CpuRead32(0x00A0022Cu),
                          CpuRead32(0x00A00234u), CpuRead32(0x00A00238u),
                          CpuRead32(0x00A00239u), CpuRead32(0x00A0023Au),
                          CpuRead32(0x00A0023Cu), CpuRead32(0x00A00240u),
                          CpuRead32(Ctr), CpuRead32(Ctr + 4u),
                          CpuRead32(Ctr + 8u), CpuRead32(Ctr + 12u));
                    g_C9Desc228N++;
                }
                g_C6NullFix++;
                if (Desc >= 0x00000040u && Desc < 0x00A00000u) {
                    CpuWrite32(Desc, 0x0000BA28u);
                    CpuWrite32(Desc + 4u, 0u);
                }
                CpuWrite32(0x00093D4Cu, 0x0000BA20u);
                g_PpcContext.Gpr[12] = 0x0000BA20u;
                g_PpcContext.Gpr[0] = 0x0000BA28u;
                g_PpcContext.Gpr[2] = 0u;
                g_PpcContext.Ctr = 0x0000BA28u;
            }
        }
        if (g_C6AfterNull == 0u && g_C6NullFix != 0u &&
            Current == 0x0001A940u) {
            Print(L"C6AFTERNULL pc=0x0001A940\n");
            g_C6AfterNull = 1u;
        }
        if (g_C6Progress != 0u && g_C9BlrZCtxN < 16u &&
            Instr == 0x4E800020u && g_PpcContext.Lr == 0u &&
            Current == 0x4090A668u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            Print(L"C9BLRZCTX[%u] pc=0x%x r1=0x%x r2=0x%x "
                  L"slot8=0x%x slot14=0x%x slot68=0x%x "
                  L"c7=0x%x c8=0x%x ctr=0x%x\n",
                  (UINT64)g_C9BlrZCtxN, Current, R1,
                  g_PpcContext.Gpr[2] & 0xFFFFFFFFu, CpuRead32(R1 + 8u),
                  CpuRead32(R1 + 0x14u), CpuRead32(R1 + 0x68u), g_C7Epi,
                  g_C8Ret, g_PpcContext.Ctr & 0xFFFFFFFFu);
            g_C9BlrZCtxN++;
        }
        if (g_C6Progress != 0u && g_C9BlrZFixN < 64u &&
            Instr == 0x4E800020u && g_PpcContext.Lr == 0u &&
            Current == 0x4090A668u) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            if (CpuRead32(R1 + 8u) == 0u) {
                CpuWrite32(R1 + 8u, 0x0055EB6Cu);
                g_PpcContext.Lr = 0x0055EB6Cu;
                if (g_C9BlrZFixN == 0u) {
                    Print(L"C9BLRZFIX[0] pc=0x%x r1=0x%x lr=0x55EB6C\n",
                          Current, R1);
                }
                g_C9BlrZFixN++;
            }
        }
        if (g_C6Progress != 0u && g_C6Bclr < 256u &&
            Instr == 0x4E800020u && g_PpcContext.Lr == 0u) {
            if (g_C6Bclr == 0u) {
                Print(L"C6BCLR pc=0x%08x lr=0 restore=%s\n", Current,
                      g_C7Epi == 0u ? L"0x00038780" : L"suppressed");
            }
            g_C6Bclr++;
            if (g_C7Epi == 0u && g_C8Ret == 0u) {
                g_PpcContext.Lr = 0x00038780u;
            }
        }
        if (g_C7Epi != 0u && g_C8Ret == 0u && Current == 0x0003898Cu) {
            Print(L"C8R0FIX pc=0x0003898C r0=0x%08x -> 0x0001B8A0\n",
                  g_PpcContext.Gpr[0] & 0xFFFFFFFFu);
            g_PpcContext.Gpr[0] = 0x0001B8A0u;
        }
        if (g_C7Epi != 0u && g_C8Ret == 0u && Current == 0x00038998u &&
            (g_PpcContext.Lr & 0xFFFFFFFFu) == 0x0001B8A0u) {
            g_C8Ret = 1u;
            Print(L"C8RET pc=0x00038998 lr=0x0001B8A0\n");
        }
        if (g_C8Ret != 0u && Current == 0x0001B930u) {
            if ((g_PpcContext.Lr & 0xFFFFFFFFu) != 0x40BA7680u) {
                Print(L"C8TAILFIX pc=0x0001B930 lr=0x%08x -> 0x40BA7680\n",
                      g_PpcContext.Lr & 0xFFFFFFFFu);
            }
            g_PpcContext.Lr = 0x40BA7680u;
        }
        if (g_C6Progress != 0u && g_C6ZDesc < 256u &&
            Current == 0x00047D94u &&
            (g_PpcContext.Gpr[12] & 0xFFFFFFFFu) == 0u) {
            if (g_C6ZDesc == 0u) {
                Print(L"C6ZDESC pc=0x00047D94 r12=0 route=0x0000BA20\n");
            }
            g_C6ZDesc++;
            g_PpcContext.Gpr[12] = 0x0000BA20u;
        }

        if (g_C6Progress != 0u && g_C6StackDesc < 256u &&
            Current == 0x00038850u) {
            UINT32 Slot = (g_PpcContext.Gpr[1] & 0xFFFFFFFFu) + 0x44u;
            if (CpuRead32(Slot) == 0u) {
                if (g_C6StackDesc == 0u) {
                    Print(L"C6STACKDESC pc=0x00038850 slot=0x%08x "
                          L"route=0x0000BA20\n", Slot);
                }
                g_C6StackDesc++;
                CpuWrite32(Slot, 0x0000BA20u);
            }
        }
        Status = PpcExecuteInstruction(Instr, Current, &Next);
        Executed++;
        if (g_DrNativeHandoff != 0u && g_C4FramebufferWrites != 0u &&
            g_QdRenderSteered == 0u) {
            g_QdRenderSteered = 1u;
            {
                UINT32 QdFrame = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                UINT32 QdCallerLr = g_PpcContext.Lr & 0xFFFFFFFFu;
                Print(L"QDSTEELCALLER r1=0x%08x [r1+8]=0x%08x "
                      L"[r1+0x14]=0x%08x lr=0x%08x\n",
                      QdFrame, CpuRead32(QdFrame + 8u),
                      CpuRead32(QdFrame + 0x14u), QdCallerLr);
                g_QdReturnFrame = QdFrame;
                g_QdReturnToc = CpuRead32(QdFrame + 0x14u);
            }
            g_PpcContext.Gpr[2] = 0x000945F8u;
            g_PpcContext.Gpr[3] = 0u;
            g_PpcContext.Gpr[29] = 0x0000B940u;
            g_PpcContext.Gpr[30] = 0u;
            g_PpcContext.Gpr[31] = 0x0000B940u;
            g_PpcContext.Lr = 0x40BA7680u;
            Next = 0x0001B820u;
            Print(L"  QDSTEER pc=0x%08X -> 0x1B820 r2=0x945F8 r3=0 r29/r31=0xB940 "
                  L"r30=0 LR=0x40BA7680\n", (UINTN)Current);
        }
        // R1CHG: name the instruction that sets r1=0x77E0. [0x9FFC] (SPRG0)
        // never holds 0x77E0, so r1 arrives via `lmw`/`mtspr`/arithmetic. The
        // NK debugger's task-restore at 0x40B28828 then pops [r1-4] = [0x77DC]
        // (a live accumulator flag written by `stw r18,0xfc(r8)` at 0x40B24A88,
        // value 1) so `lmw r2..r31` reloads junk and `mtlr r8; blr` returns to
        // LR=0. Must sit on the unconditional post-execute path.
        {
            static UINT32 R1Prev = 0;
            UINT32 R1Now = g_PpcContext.Gpr[1];
            if (R1Now != R1Prev) {
                if (R1Now == 0x000077E0u) {
                    static UINT32 R1Chg = 0;
                    if (R1Chg < 8) {
                        R1Chg++;
                        Print(L"  R1CHG[%u] r1: 0x%08x -> 0x%08x by PC=0x%08x "
                              L"w=0x%08x LR=0x%08x SPRG0=0x%08x r3=0x%08x "
                              L"r4=0x%08x r5=0x%08x\n",
                              R1Chg - 1, R1Prev, R1Now, g_LastPc, Instr,
                              g_PpcContext.Lr, CpuRead32(0x9FFC),
                              g_PpcContext.Gpr[3], g_PpcContext.Gpr[4],
                              g_PpcContext.Gpr[5]);
                    }
                }
                R1Prev = R1Now;
            }
        }
        // A0TRACE: name the instruction that sets 68K A0 (PPC r16) to the
        // bogus 0x100000 that the JMP (A0) dispatch at 0x40BA7680 then
        // loads into r24. Ring-holds the last 8 r16 writes so the writer and
        // its recent predecessors are visible.
        {
            static UINT32 A0Prev = 0;
            static UINT32 A0RingN = 0;
            static UINT32 A0RingPc[8];
            static UINT32 A0RingOld[8];
            static UINT32 A0RingNew[8];
            UINT32 A0Now = (UINT32)(g_PpcContext.Gpr[16] & 0xFFFFFFFFu);
            if (A0Now != A0Prev) {
                A0RingPc[A0RingN & 7u] = Current;
                A0RingOld[A0RingN & 7u] = A0Prev;
                A0RingNew[A0RingN & 7u] = A0Now;
                A0RingN++;
                if (A0Now == 0x00100000u) {
                    Print(L"  A0TRACE r16 <- 0x00100000 by PC=0x%08x w=0x%08x "
                          L"LR=0x%08x r1=0x%08x r24=0x%08x r3=0x%08x r4=0x%08x "
                          L"r5=0x%08x r6=0x%08x r27=0x%08x\n",
                          Current, Instr, g_PpcContext.Lr,
                          g_PpcContext.Gpr[1] & 0xFFFFFFFF,
                          g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                          g_PpcContext.Gpr[3] & 0xFFFFFFFF,
                          g_PpcContext.Gpr[4] & 0xFFFFFFFF,
                          g_PpcContext.Gpr[5] & 0xFFFFFFFF,
                          g_PpcContext.Gpr[6] & 0xFFFFFFFF,
                          g_PpcContext.Gpr[27] & 0xFFFFFFFF);
                    {
                        UINT32 d;
                        for (d = 0; d < 8; d++) {
                            UINT32 p = (A0RingN - 1u - d) & 7u;
                            Print(L"  A0RING[-%u] PC=0x%08x old=0x%08x new=0x%08x\n",
                                  d, A0RingPc[p], A0RingOld[p], A0RingNew[p]);
                        }
                    }
                    {
                        // Stack-window dump around r1 so the slot that held
                        // 0x100000 and its neighbours (return addrs / args)
                        // identify who planted it.
                        UINT32 Base = (g_PpcContext.Gpr[1] & 0xFFFFFFFFu) & ~3u;
                        INT32  Off;
                        for (Off = -0x40; Off <= 0x40; Off += 4) {
                            UINT32 Addr = Base + (UINT32)Off;
                            Print(L"  A0STK[%d] [0x%08x]=0x%08x%s\n",
                                  Off, Addr, CpuRead32(Addr),
                                  (Off == 0) ? L"  <== r1" : L"");
                        }
                        {
                            UINT32 A;
                            for (A = 0x0000FF00u; A < 0x00010040u; ) {
                                UINT32 J;
                                Print(L"  A0HEX %08x:", A);
                                for (J = 0; J < 16 && A < 0x00010040u; J++, A++) {
                                    Print(L" %02x", PpcDefaultReadByte(A));
                                }
                                Print(L"\n");
                            }
                        }
                    }
                }
                A0Prev = A0Now;
            }
        }
        // Post-fork diag poll entry probe: first arrival at 0x1417E0 after the
        // fork. Capture the branch source (g_LastPc) and the machine state to
        // identify the caller and why the poll never clears [0x27].
        if (g_DrNativeHandoff != 0 && g_PollProbed == 0 &&
            Current == 0x001417E0u) {
            g_PollProbed = 1;
            UINT32 rb0x27 = g_ReadByte(0x27), rb2f = g_ReadByte(0x2F);
            UINT32 rb31 = g_ReadByte(0x31), rb32 = g_ReadByte(0x32);
            UINT32 rb20 = g_ReadByte(0x20), rb24 = g_ReadByte(0x24);
            UINT32 rb21 = g_ReadByte(0x21), rb23 = g_ReadByte(0x23);
            // Ring of the last executed PPCs (filled pre-first-poll below):
            // dump the non-poll tail so the true poll entry source is visible.
            Print(L"  POLLRING");
            {
                UINT32 k = PollRingIdx & 63u;
                for (UINT32 d = 0; d < 64; d++) {
                    UINT32 p = PollRing[(k - 1 - d) & 63u];
                    Print(L" %08x", p);
                    if (d == 7 || d == 15 || d == 31) Print(L"\n  POLLRING :");
                }
            }
            Print(L"\n");
            Print(L"  POLLENTRY from=0x%08x exec=%u PC=0x%08x LR=0x%08x "
                  L"CTR=0x%08x MSR=0x%08x SRR0=0x%08x SRR1=0x%08x "
                  L"r3=0x%08x r4=0x%08x r5=0x%08x r6=0x%08x r7=0x%08x "
                  L"r10=0x%08x r11=0x%08x r12=0x%08x r24=0x%08x r27=0x%08x "
                  L"r29=0x%08x r30=0x%08x r31=0x%08x "
                  L"[0x20]=%u [0x21]=%u [0x23]=%u [0x24]=%u [0x27]=%u, "
                  L"desc20=%u desc27=%u desc2f=%u ",
                  g_LastPc, (UINT32)Executed, Current,
                  g_PpcContext.Lr & 0xFFFFFFFF, g_PpcContext.Ctr & 0xFFFFFFFF,
                  g_PpcContext.Msr, g_PpcContext.Srr0, g_PpcContext.Srr1,
                  g_PpcContext.Gpr[3] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[4] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[5] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[6] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[7] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[10] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[11] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[12] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[27] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[29] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[30] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[31] & 0xFFFFFFFF,
                  rb20, rb21, rb23, rb24, rb0x27,
                  g_ReadByte(0xBA20), g_ReadByte(0xBA27), g_ReadByte(0xBA2F));
            Print(L"[0x2F]=%u [0x31]=%u [0x32]=%u [0xBA22]=%u "
                  L"DecGate=%u DecPending=%u\n",
                  rb2f, rb31, rb32, g_ReadByte(0xBA22),
                  g_BootDecGate,
                  (g_PpcContext.ExceptionPending == PPC_EXCEPTION_DECREMENTER));
        }
        if (g_PollProbed == 0) {
            PollRing[PollRingIdx & 63u] = g_LastPc;
            PollRingIdx++;
        }
        // PPOLLFIX: the diag poll at 0x1417E0 was entered via the DR's
        // bclr 0x40B67C7C with LR==poll head and r7 (=0x8 base) never
        // re-armed, so it spins forever on cmpli r7,0. Complete the native
        // jump: clear the status bytes it reads, zero r7 so beqlr fires,
        // and resume the DR at the instruction after the bclr that entered.
        if (g_DrNativeHandoff != 0 && g_PollProbed == 1 &&
            Current == 0x001417E0u && g_PollFixed == 0) {
            g_PollFixed = 1;
            g_WriteByte(0x27, 0);
            g_WriteByte(0x2F, 0);
            g_PpcContext.Gpr[7] = 0;
            g_PpcContext.Lr = 0x40B67C80;
            Print(L"  PPOLLFIX r7=0 LR=40B67C80 bytes27/2F cleared\n");
        }
        // DRHUB2: capture at the hub's first instruction (0x40B6D114 lwz
        // r5,2068(r31)) the memory at every candidate base. The DR loads
        // r5 = [r31+0x814] and branches to it; diagnosing which base/field
        // yields the (bogus?) 0x3C840007 shows where the pointer came from.
        if (g_DrNativeHandoff != 0 && g_DrHub2Probed == 0 &&
            Current == 0x40B6D114u) {
            g_DrHub2Probed = 1;
            UINT32 R31 = g_PpcContext.Gpr[31] & 0xFFFFFFFF;
            Print(L"  DRHUB2 PC=0x%08x r31=0x%08x r5=0x%08x LR=0x%08x "
                  L"r24=0x%08x r27=0x%08x CR=0x%08x\n",
                  Current, R31, g_PpcContext.Gpr[5] & 0xFFFFFFFF,
                  g_PpcContext.Lr & 0xFFFFFFFF,
                  g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[27] & 0xFFFFFFFF, g_PpcContext.Cr);
            Print(L"  DRHUB2 [r31+814]=0x%08x [0x100000]=0x%08x "
                  L"[0x100004]=0x%08x\n",
                  PpcReadPhys32(R31 + 0x814),
                  PpcReadPhys32(0x00100000u), PpcReadPhys32(0x00100004u));
            Print(L"  DRHUB2 [0x100808]=0x%08x [0x100810]=0x%08x "
                  L"[0x100818]=0x%08x [0x100820]=0x%08x\n",
                  PpcReadPhys32(0x00100808u), PpcReadPhys32(0x00100810u),
                  PpcReadPhys32(0x00100818u), PpcReadPhys32(0x00100820u));
            Print(L"  DRHUB2 [0x68E96814]=0x%08x [0x3C840000]=0x%08x "
                  L"[0x3C840004]=0x%08x [0x3C840008]=0x%08x\n",
                  PpcReadPhys32(0x68E96814u), PpcReadPhys32(0x3C840000u),
                  PpcReadPhys32(0x3C840004u), PpcReadPhys32(0x3C840008u));
            Print(L"  DRHUB2 68Kwords@0x58: w=0x%04x nxt=0x%04x "
                  L"@0x5C: 0x%04x 0x%04x bytes=0x%02x%02x%02x%02x\n",
                  (UINT16)(PpcReadPhys32(0x58) >> 16),
                  (UINT16)(PpcReadPhys32(0x5A) >> 16),
                  (UINT16)(PpcReadPhys32(0x5C) >> 16),
                  (UINT16)(PpcReadPhys32(0x5E) >> 16),
                  (UINT8)(PpcReadPhys32(0x58) >> 24),
                  (UINT8)(PpcReadPhys32(0x58) >> 16),
                  (UINT8)(PpcReadPhys32(0x58) >> 8),
                  (UINT8)PpcReadPhys32(0x58));
        }
        // HUBCAP: snapstate at the DR continue-hub's bclrl (0x40B6D12C).
        // This is where the stale/bogus handler in LR gets branched through;
        // capture what the hub computed so the next dispatch is understood.
        if (g_DrNativeHandoff != 0 && g_HubProbed == 0 &&
            Current == 0x40B6D12Cu) {
            g_HubProbed = 1;
            UINT32 R5 = g_PpcContext.Gpr[5] & 0xFFFFFFFF;
            Print(L"  HUBCAP PC=0x%08x LR=0x%08x CTR=0x%08x CR=0x%08x "
                  L"r5=0x%08x r6=0x%08x r24=0x%08x r25=0x%08x r27=0x%08x "
                  L"r28=0x%08x r29=0x%08x r30=0x%08x r31=0x%08x "
                  L"MSR=0x%08x\n",
                  Current, g_PpcContext.Lr & 0xFFFFFFFF,
                  g_PpcContext.Ctr & 0xFFFFFFFF, g_PpcContext.Cr,
                  R5, g_PpcContext.Gpr[6] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[25] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[27] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[28] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[29] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[30] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[31] & 0xFFFFFFFF,
                  g_PpcContext.Msr);
            Print(L"  HUBCAP [r5+814]=0x%08x [0x1EF4]=0x%08x [0x1EF8]=0x%08x\n",
                  PpcReadPhys32(R5 + 0x814),
                  PpcReadPhys32(0x1EF4),
                  PpcReadPhys32(0x1EF8));
        }
        // Post-fork boot heartbeat: after the fork completes and the DR resumes,
        // snapshot the 68K PC + opcode + stack each 64K instructions so the
        // run's tail reveals whether the loader advances or re-parks.
        if (g_DrNativeHandoff != 0 && (Executed & 0xFFFF) == 0x8000) {
            UINT64 r3 = g_PpcContext.Gpr[3];
            UINT64 r12 = g_PpcContext.Gpr[12];
            Print(L"  BSNAP exec=%u PC=0x%08x r24=0x%08x op=0x%04x r1=0x%08x "
                  L"lr=0x%08x ctr=0x%08x r3=0x%08x r12=0x%08x r2=0x%08x "
                  L"M118=0x%08x [M118+8]=0x%08x [r3+27]=%u [r12+2]=%u\n",
                  (UINT32)Executed, Current, g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[27] & 0xFFFF, g_PpcContext.Gpr[1] & 0xFFFFFFFF,
                  g_PpcContext.Lr & 0xFFFFFFFF, g_PpcContext.Ctr & 0xFFFFFFFF,
                  r3, r12, g_PpcContext.Gpr[2] & 0xFFFFFFFF,
                  CpuRead32(0x118), CpuRead32(CpuRead32(0x118) + 8),
                  (r3 < 0x10000000 ? g_ReadByte((UINT32)r3 + 0x27) : 0),
                  (r12 < 0x10000000 ? g_ReadByte((UINT32)r12 + 0x02) : 0));
            if (g_LowRamDumped == 0) {
                g_LowRamDumped = 1;
                UINT32 lo[6] = { 0x20, 0x28, 0x30, 0xBA00, 0xBA20, 0x14000 };
                int i;
                for (i = 0; i < 6; i++) {
                    UINT32 a = lo[i];
                    Print(L"  LOWR %06X: %02X %02X %02X %02X %02X %02X %02X %02X "
                          L"%02X %02X %02X %02X %02X %02X %02X %02X\n",
                          a, g_ReadByte(a), g_ReadByte(a + 1), g_ReadByte(a + 2),
                          g_ReadByte(a + 3), g_ReadByte(a + 4), g_ReadByte(a + 5),
                          g_ReadByte(a + 6), g_ReadByte(a + 7), g_ReadByte(a + 8),
                          g_ReadByte(a + 9), g_ReadByte(a + 10), g_ReadByte(a + 11),
                          g_ReadByte(a + 12), g_ReadByte(a + 13), g_ReadByte(a + 14),
                          g_ReadByte(a + 15));
                }
            }
        }
        // Guest -> host display: periodically copy the guest framebuffer window
        // (which the virtual screen device points the guest's QuickDraw at) up
        // to the real GOP framebuffer.
        if (g_DrNativeHandoff != 0 && (Executed & 0xFFFFFu) == 0x00000u) {
            PpcGraphicsBlitToDisplay();
        }
        if (g_C4ScreenInstalled != 0u && g_C4FramebufferWrites != 0u &&
            (Executed & 0xFFFFFu) == 0x00000u) {
            PpcGraphicsBlitToDisplay();
            if (g_C4BlitPrinted == 0u) {
                g_C4BlitPrinted = 1u;
                Print(L"PpcGraphicsBlitToDisplay\n");
            }
        }
        // QuickDraw-path probes: is the guest's own renderer actually reached?
        if (g_DrNativeHandoff != 0) {
            if (g_LowPcN < 1024u) {
                UINT32 Lpi;
                UINT32 LpSeen = 0;
                for (Lpi = 0; Lpi < g_LowPcN; ++Lpi) {
                    if (g_LowPcSeen[Lpi] == Current) {
                        LpSeen = 1;
                        break;
                    }
                }
                if (LpSeen == 0u) {
                    g_LowPcSeen[g_LowPcN++] = Current;
                    Print(L"  LOWPCHIST[%u] pc=0x%08x instr=0x%08x "
                          L"r3=0x%08x r4=0x%08x lr=0x%08x\n",
                          g_LowPcN - 1u, Current, Instr,
                          g_PpcContext.Gpr[3] & 0xFFFFFFFF,
                          g_PpcContext.Gpr[4] & 0xFFFFFFFF,
                          g_PpcContext.Lr & 0xFFFFFFFF);
                }
            }
            if (g_QdBranchPatched == 0u && Current == 0x0001B85Cu) {
                UINT32 QdRec = g_PpcContext.Gpr[29] & 0xFFFFFFFFu;
                g_QdBranchPatched = 1u;
                CpuWrite32(0x0000BA00u + 0x00, 0x0000BA08u);
                CpuWrite32(0x0000BA00u + 0x04, 0x00000000u);
                CpuWrite32(0x0000BA08u + 0x00, 0x3C600000u);
                CpuWrite32(0x0000BA08u + 0x04, 0x6063B900u);
                CpuWrite32(0x0000BA08u + 0x08, 0x4E800020u);
                CpuWrite32(0x0000BA20u + 0x00, 0x0000BA28u);
                CpuWrite32(0x0000BA20u + 0x04, 0x00000000u);
                CpuWrite32(0x0000BA28u + 0x00, 0x38601000u);
                CpuWrite32(0x0000BA28u + 0x04, 0x4E800020u);
                for (UINT32 Pc = 0x00000320u; Pc < 0x002A2B0Au; Pc += 4u) {
                    UINT32 W = CpuRead32(Pc);
                    if ((W & 0xFC000000u) == 0x80000000u &&
                        ((W >> 16u) & 0x1Fu) == 12u &&
                        ((W >> 21u) & 0x1Fu) == 2u) {
                        UINT32 Slot = 0x000945F8u + (UINT32)(INT32)(INT16)(W & 0xFFFFu);
                        if (Slot >= 0x00093A00u && Slot < 0x000945F8u) {
                            CpuWrite32(Slot, 0x0000BA20u);
                        }
                    }
                }
                CpuWrite32(0x00093A7Cu, 0x0000BA00u);
                CpuWrite32(0x00093CE0u, 0x0000BA20u);
                Print(L"  QDBRANCH r29=0x%08X r30=0x%08X flag=0x%08X "
                      L"rect=%04X,%04X,%04X,%04X\n",
                      QdRec, g_PpcContext.Gpr[30] & 0xFFFFFFFFu,
                      CpuRead32(QdRec + 0x60u),
                      CpuRead16(QdRec + 0u), CpuRead16(QdRec + 2u),
                      CpuRead16(QdRec + 4u), CpuRead16(QdRec + 6u));
            }
            if (g_QdReturnDone != 0u && g_C9ResArg2 == 0u &&
                Current == 0x0055D29Cu) {
                UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
                UINT32 Desc = R2 - 0x140u;
                UINT32 Target = CpuRead32(Desc);
                UINT32 Toc = CpuRead32(Desc + 4u);
                g_C9ResArg2 = 1u;
                Print(L"C9RESARG2 pc=0x0055D29C r2=0x%08x desc=0x%08x "
                      L"target=0x%08x toc=0x%08x r3=0x%08x r4=0x%08x\n",
                      R2, Desc, Target, Toc,
                      g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[4] & 0xFFFFFFFFu);
                for (UINT32 i = 0; i < 12u; i++) {
                    Print(L"C9RESDUMP target+0x%03x = 0x%08x\n", i * 4u,
                          CpuRead32(Target + i * 4u));
                }
                for (UINT32 i = 0; i < 8u; i++) {
                    Print(L"C9RESDUMP toc+0x%03x = 0x%08x\n", i * 4u,
                          CpuRead32(Toc + i * 4u));
                }
            }
            if (g_QdReturnDone != 0u && g_C9ResArg == 0u &&
                Current == 0x0055F0CCu) {
                UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
                UINT32 Desc = R2 - 0x140u;
                g_C9ResArg = 1u;
                Print(L"C9RESARG pc=0x0055F0CC r2=0x%08x desc=0x%08x "
                      L"target=0x%08x toc=0x%08x r3=0x%08x r4=0x%08x\n",
                      R2, Desc, CpuRead32(Desc), CpuRead32(Desc + 4u),
                      g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[4] & 0xFFFFFFFFu);
            }
            if (g_C9ResSeen != 0u) {
                UINT32 R2Now = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
                if (R2Now == 0xA0002000u && g_C9R2PrevVal != 0xA0002000u &&
                    g_C9R2TrN < 8u) {
                    UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                    UINT32 N = g_C9R2TrN++;
                    Print(L"C9R2BAD[%u] pc=0x%08x instr=0x%08x lr=0x%08x "
                          L"prevpc=0x%08x previnstr=0x%08x prevr2=0x%08x "
                          L"r1=0x%08x saved=0x%08x r3=0x%08x\n",
                          N, Current, Instr, g_PpcContext.Lr & 0xFFFFFFFFu,
                          g_C9R2PrevPc, g_C9R2PrevInstr, g_C9R2PrevVal, R1,
                          CpuRead32(R1 + 0x14u),
                          g_PpcContext.Gpr[3] & 0xFFFFFFFFu);
                }
                if (R2Now >= 0x00700000u && R2Now < 0x00800000u) {
                    g_C9GoodToc = R2Now;
                }
                g_C9R2PrevVal = R2Now;
                g_C9R2PrevPc = Current;
                g_C9R2PrevInstr = Instr;
            }
            if (g_C9EntryN != 0u) {
                UINT32 Cur = CpuRead32(0x0000A092u);
                if (Cur == 0xA0002000u && g_C9SlotPrev != 0xA0002000u &&
                    g_C9SlotTrN < 8u) {
                    UINT32 N = g_C9SlotTrN++;
                    Print(L"C9SLOTWRITE[%u] pc=0x%08x instr=0x%08x "
                          L"lr=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x "
                          L"prev=0x%08x\n",
                          N, Current, Instr, g_PpcContext.Lr & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                          g_C9SlotPrev);
                }
                g_C9SlotPrev = Cur;
            }
            if (g_C9ResSeen != 0u && g_C9R2BadN < 8u) {
                UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                UINT32 Saved = CpuRead32(R1 + 0x14u);
                if (Saved == 0xA0002000u) {
                    UINT32 N = g_C9R2BadN++;
                    Print(L"C9R2SLOT[%u] pc=0x%08x instr=0x%08x lr=0x%08x "
                          L"r1=0x%08x saved=0x%08x r2=0x%08x r3=0x%08x "
                          L"fix=%u\n",
                          N, Current, Instr, g_PpcContext.Lr & 0xFFFFFFFFu,
                          R1, Saved, g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                          g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                          g_C9Ed54FixN);
                }
            }
            if (g_C9EntryN != 0u && g_C9Eb6CFixN < 64u &&
                (g_PpcContext.Gpr[2] & 0xFFFFFFFFu) == 0xA0002000u &&
                Current >= 0x0055EB6Cu && Current <= 0x0055EBB0u &&
                Instr == 0x80410014u) {
                UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                if (CpuRead32(R1 + 0x14u) == 0xA0002000u) {
                    if (g_C9Eb6CFixN == 0u) {
                        Print(L"C9EB6CFIX[0] pc=0x%08x r1=0x%08x "
                              L"oldr2=0x%08x newr2=0x0079800C lr=0x%08x\n",
                              Current, R1,
                              g_PpcContext.Gpr[2] & 0xFFFFFFFFu,
                              g_PpcContext.Lr & 0xFFFFFFFFu);
                    }
                    g_C9Eb6CFixN++;
                    g_PpcContext.Gpr[2] = 0x0079800Cu;
                }
            }
            if (g_QdReturnDone != 0u && g_C9ResArg != 0u &&
                Current == 0x0055D2A4u) {
                UINT32 Res = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
                UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                UINT32 R2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
                UINT32 ImpDesc = R2 - 0x140u;
                UINT32 SavedToc = CpuRead32(R1 + 0x14u);
                UINT32 Upp = CpuRead32(0x00000E7Cu);
                UINT32 Base = Upp & ~1u;
                Print(L"C9RESRET pc=0x0055D2A4 result=0x%08x [result]=0x%08x "
                      L"r1=0x%08x [r1+14]=0x%08x r2=0x%08x imp=0x%08x "
                      L"target=0x%08x toc=0x%08x upp=0x%08x trap=0x%04x "
                      L"code=0x%08x desc=0x%08x,0x%08x\n",
                      Res, CpuRead32(Res), R1, SavedToc, R2, ImpDesc,
                      CpuRead32(ImpDesc), CpuRead32(ImpDesc + 4u),
                      Upp, CpuRead16(Base), NatMemRead32(Base + 20u),
                      NatMemRead32(Base + 20u), NatMemRead32(Base + 24u));
            }
            if (g_QdReturnDone != 0u && g_C9RectIn == 0u &&
                Current == 0x0055D128u) {
                UINT32 R3 = g_PpcContext.Gpr[3] & 0xFFFFFFFFu;
                UINT32 R8 = CpuRead32(R3);
                g_C9RectIn = 1u;
                Print(L"C9RECTIN pc=0x0055D128 r3=0x%08x [r3]=0x%08x "
                      L"r8=0x%08x count=%d words=0x%08x,0x%08x\n",
                      R3, R8, R8, (INT16)CpuRead16(R8), CpuRead32(R8),
                      CpuRead32(R8 + 4u));
            }
            if (g_QdReturnDone != 0u && g_C9LoopArg == 0u &&
                Current == 0x0055D194u) {
                UINT32 R29 = g_PpcContext.Gpr[29] & 0xFFFFFFFFu;
                UINT32 R30 = g_PpcContext.Gpr[30] & 0xFFFFFFFFu;
                UINT32 R31 = g_PpcContext.Gpr[31] & 0xFFFFFFFFu;
                g_C9LoopArg = 1u;
                Print(L"C9LOOPARG pc=0x0055D194 r3=0x%08x r4=0x%08x "
                      L"r5=0x%08x lr=0x%08x r29=0x%08x r30=0x%08x "
                      L"idx=0x%08x [r29]=%04x,%04x,%04x,%04x "
                      L"[r30]=%04x,%04x,%04x,%04x [r31]=%04x,%04x,%04x,%04x\n",
                      g_PpcContext.Gpr[3] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[4] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[5] & 0xFFFFFFFFu,
                      g_PpcContext.Lr & 0xFFFFFFFFu, R29, R30, R31,
                      CpuRead16(R29), CpuRead16(R29 + 2u), CpuRead16(R29 + 4u),
                      CpuRead16(R29 + 6u), CpuRead16(R30), CpuRead16(R30 + 2u),
                      CpuRead16(R30 + 4u), CpuRead16(R30 + 6u), CpuRead16(R31),
                      CpuRead16(R31 + 2u), CpuRead16(R31 + 4u),
                      CpuRead16(R31 + 6u));
            }
            if (g_C6Progress == 0u && Current == 0x0001EC18u &&
                g_QdRenderSteered != 0u && g_C4BlitPrinted != 0u) {
                g_C6Progress = 1u;
                Print(L"C6PROGRESS pc=0x0001EC18 r30=0x%08x r27=0x%08x "
                      L"r9=0x%08x\n", g_PpcContext.Gpr[30] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[27] & 0xFFFFFFFFu,
                      CpuRead32((g_PpcContext.Gpr[30] & 0xFFFFFFFFu) + 0x10u));
            }
            if (g_C7Epi == 0u && g_C6Progress != 0u &&
                Current == 0x00038980u) {
                UINT32 Frame = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
                g_C7Epi = 1u;
                Print(L"C7EPI pc=0x00038980 r22=0x%08x r23=0x%08x "
                      L"r24=0x%08x r28=0x%08x r30=0x%08x r31=0x%08x "
                      L"idx=0x%08x lim=0x%08x lr=0x%08x\n",
                      g_PpcContext.Gpr[22] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[23] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[28] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[30] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[31] & 0xFFFFFFFFu,
                      CpuRead32(Frame + 0x64u), CpuRead32(Frame + 0x40u),
                      CpuRead32(Frame + 8u));
                Print(L"C8LRCAND caller_lr=0x%08x caller_toc=0x%08x "
                      L"grand_lr=0x%08x grand_toc=0x%08x\n",
                      CpuRead32(Frame + 0xE8u), CpuRead32(Frame + 0xECu),
                      CpuRead32(Frame + 0xF0u), CpuRead32(Frame + 0xF4u));
            }
            if (Current == 0x0001F640u && g_QdProbeRender < 6) {
                Print(L"  QDRENDER #%u r3=0x%08x r4=0x%08x\n",
                      g_QdProbeRender, g_PpcContext.Gpr[3] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[4] & 0xFFFFFFFF);
                g_QdProbeRender++;
            }
            if (Current == 0x0001B8D8u && g_QdProbePixSrv < 6) {
                Print(L"  QDPIXSERV #%u r3=0x%08x r4=0x%08x\n",
                      g_QdProbePixSrv, g_PpcContext.Gpr[3] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[4] & 0xFFFFFFFF);
                g_QdProbePixSrv++;
            }
            if (Current == 0x0001A974u && g_QdProbeBmpWr < 6) {
                Print(L"  QDBMPWR #%u r3=0x%08x\n", g_QdProbeBmpWr,
                      g_PpcContext.Gpr[3] & 0xFFFFFFFF);
                g_QdProbeBmpWr++;
            }
            if (Current == 0x0000BA28u && g_QdProbeGlue < 12) {
                Print(L"  GLUE#%u LR=0x%08x CTR=0x%08x r3=0x%08x\n",
                      g_QdProbeGlue, g_PpcContext.Lr & 0xFFFFFFFF,
                      g_PpcContext.Ctr & 0xFFFFFFFF,
                      g_PpcContext.Gpr[3] & 0xFFFFFFFF);
                g_QdProbeGlue++;
            }
        }
        // Decoder runaway canary: once the native handoff has let the fork's
        // own `bl 0x4618C` land in the decoder 0x3873C..0x389A0, if it spins
        // far past the plausible decode budget the session seed is wrong;
        // terminate so the 900s run is not consumed by an infinite reader loop.
        if (g_DrNativeHandoff != 0 &&
            Current >= 0x0003873Cu && Current <= 0x000389A0u) {
            g_NatDecSteps++;
            if (g_NatDecSteps > 60000000ULL) {
                Print(L"  DECLOOP aborted: decoder 0x3873C runaway (session seed "
                      L"diverged); terminating run\n");
                g_PpcContext.Pc = Current;
                return EFI_ABORTED;
            }
        }
        // The NK boot tail's `blrl` at 0x40B126F0 calls
        // KDP.LA_EmulatorKernelTrapTable ([r1+0x648]) = 0x6806E8C0
        // (the 68K emulator's kernel-trap table, `twui r31,0`). This is the
        // exact moment of the 68K handoff: dump the trap-entry protocol state
        // the interpreter must reproduce for IntProgram.
        // The boot tail's `blrl` lands here: the patched trap table entry
        // (b 0x36f900). Dump the handoff state once at emulator start.
        // The injected 68K DR-emulator entry (RomWriteEmulatorEntryRoutine).
        // First step into the ROM data region where the failed boot walks.
        if (WalkProbed == 0 && Current >= 0x40AFC000 && Current < 0x40B00000) {
            WalkProbed = 1;
            Print(L"  WALK@0x%08x r1=0x%08x r8=0x%08x r23=0x%08x r24=0x%08x r25=0x%08x "
                  L"r27=0x%08x r28=0x%08x r29=0x%08x r30=0x%08x r31=0x%08x "
                  L"LR=0x%08x CR=0x%08x SRR0=0x%08x MSR=0x%08x CTR=0x%08x\n",
                  Current, g_PpcContext.Gpr[1], g_PpcContext.Gpr[8],
                  g_PpcContext.Gpr[23], g_PpcContext.Gpr[24], g_PpcContext.Gpr[25],
                  g_PpcContext.Gpr[27], g_PpcContext.Gpr[28], g_PpcContext.Gpr[29],
                  g_PpcContext.Gpr[30], g_PpcContext.Gpr[31],
                  g_PpcContext.Lr, g_PpcContext.Cr, g_PpcContext.Srr0,
                  g_PpcContext.Msr, g_PpcContext.Ctr);
            Print(L"  WALK prev w[0x%08x-4]=0x%08x w[+4]=0x%08x [r24]=0x%08x "
                  L"[0x4080002a]=0x%04x [0x4080002c]=0x%04x [0xb814]=0x%08x "
                  L"[0xb074]=0x%08x\n",
                  Current, CpuRead32(Current - 4), CpuRead32(Current + 4),
                  CpuRead32(g_PpcContext.Gpr[24]),
                  CpuRead16(0x4080002A), CpuRead16(0x4080002C),
                  CpuRead32(0xB814), CpuRead32(0xB074));
            {
                // WALK probe (diagnostic, one-time): when the boot falls into the
                // kckc data region we dump the live DR dispatch code the interpreter
                // has been executing at 0x40B6D7xx (the branch/PC-relative handler)
                // plus the dispatch-home loop 0x40B67A00-0x40B67C80 and the
                // emulator-coldstart 0x40B6E964, so we can confirm the executing
                // bytes (vs. the ROM file) and whether the rlwimi dispatch-bit-20
                // neutralization actually landed in the live buffer.
                UINT32 A;
                Print(L"  WALKDR dispatch 0x40B6D740-0x40B6D820:\n");
                for (A = 0x40B6D740; A < 0x40B6D820; A += 16) {
                    Print(L"    [0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
                Print(L"  WALKDR home 0x40B67A00-0x40B67C80:\n");
                for (A = 0x40B67A00; A < 0x40B67C80; A += 16) {
                    Print(L"    [0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
                Print(L"  WALKDR home2 0x40B67C80-0x40B67F00 (rlwimi sites):\n");
                for (A = 0x40B67C80; A < 0x40B67F00; A += 16) {
                    Print(L"    [0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
                Print(L"  WALKDR rlwimi sites 0x40B688C8 0x40B6960C/90/E8 0x40B69744/A0 0x40B6C680 0x40B6D384 0x40B6DDE4:\n");
                {
                    static const UINT32 Sites[] = {
                        0x40B688C0, 0x40B69600, 0x40B69680, 0x40B696D0,
                        0x40B69730, 0x40B69790, 0x40B6C670, 0x40B6D370,
                        0x40B6DDD0
                    };
                    UINTN S;
                    for (S = 0; S < sizeof(Sites)/sizeof(Sites[0]); S++) {
                        A = Sites[S];
                        Print(L"    [0x%08x] %08x %08x %08x %08x\n",
                              A, CpuRead32(A), CpuRead32(A + 4),
                              CpuRead32(A + 8), CpuRead32(A + 0xC));
                    }
                }
                Print(L"  WALKDR coldstart 0x40B6E940-0x40B6E9A0:\n");
                for (A = 0x40B6E940; A < 0x40B6E9A0; A += 16) {
                    Print(L"    [0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
                Print(L"  WALKDR table bases (opcode-0 slots + region heads):\n");
                for (A = 0x40A80000; A < 0x40A80040; A += 16) {
                    Print(L"    [0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
                for (A = 0x40AFC000; A < 0x40AFC040; A += 16) {
                    Print(L"    [0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
                Print(L"    [0x40B00000] %08x %08x %08x %08x\n",
                      CpuRead32(0x40B00000), CpuRead32(0x40B00004),
                      CpuRead32(0x40B00008), CpuRead32(0x40B0000C));
                for (A = 0x40B80000; A < 0x40B80040; A += 16) {
                    Print(L"    [0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
                Print(L"  WALKDR ECB slots 0xB2C0-0xB300 (ctx[r26..r31] + pc):\n");
                for (A = 0x0000B2C0; A < 0x0000B300; A += 16) {
                    Print(L"    [0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
            }
        }
        // Arrival at the NK call-table[0] target after the emulator-start
        // routine's blr. Dump the runtime code once to see whether the NK
        // installed its own glue here (the ROM file has zeros in this region).
        if (CallTblProbed == 0 && Current == 0x40B13BF8) {
            UINT32 A;
            CallTblProbed = 1;
            Print(L"  CALLTBL@0x%08x (blr from emulator start) r1=0x%08x r10=0x%08x "
                  L"r11=0x%08x LR=0x%08x MSR=0x%08x\n",
                  Current, g_PpcContext.Gpr[1], g_PpcContext.Gpr[10],
                  g_PpcContext.Gpr[11], g_PpcContext.Lr, g_PpcContext.Msr);
            for (A = Current; A < Current + 64; A += 16) {
                Print(L"  CALLTBL[0x%08x] %08x %08x %08x %08x\n",
                      A, CpuRead32(A), CpuRead32(A + 4),
                      CpuRead32(A + 8), CpuRead32(A + 0xC));
            }
        }
        // The NK syscall site at the tail of the task/event loop: r0 carries
        // the syscall number, r3/r4 the args, and the handler's rfi must
        // return to sc+4 (0x40B24FDC) so the `cmpwi r3,0` result check runs.
        // Task-context restore into DR registers: `lwz r24,0x1c4(r6)` loads
        // the 68K PC that the DR emulator will dispatch on. Dump the whole
        // context block r6 points at (r14..r31 sources are [r6+0x174..0x1FC])
        // so the boot task's 68K PC and its register seeds are visible.
        // The ECBTOTASK return: at 0x40B24518 `lwz r0,0x104(r6)` loads the
        // resume PC (r0) from ECB.IntraState.HandlerReturn, then 0x40B24524
        // `rfi` jumps there. Capture what we resume at and the DR 68K PC r24.
        // The KCall context-save prologue at 0x40B13D50 loads the ECB pointer
        // via `lwz r6,-0x14(r1)`. Dump that frame slot (the ECB we must seed)
        // and r0 (the PC that gets stored to [ECB+0x104], the resume point).
        // NK syscall dispatch: r15 = syscall number (restored from
        // [ECB+0x104]), table base loaded via `lis r16,imm; ori r16,r16,imm`
        // at 0x40B1AEF4/0x40B1AEF8 -- the NK relocates these (patches the
        // `lis` high half), so read the live table base from the instructions.
        if (SyscallDispatchProbed < 8 && Current == 0x40B1AED0) {
            UINT32 Lis = CpuRead32(0x40B1AEF4);
            UINT32 Ori = CpuRead32(0x40B1AEF8);
            UINT32 Base = ((Lis & 0xFFFF) << 16) | (Ori & 0xFFFF);
            UINT32 N = g_PpcContext.Gpr[15];
            UINT32 Entry = CpuRead32(Base + (N & 0xFF) * 4);
            SyscallDispatchProbed++;
            Print(L"  SYSDISP[%u] n=0x%x (r15) lis=0x%08x ori=0x%08x "
                  L"tblbase=0x%08x entry=0x%08x target=0x%08x r3=0x%08x r4=0x%08x r14=0x%08x\n",
                  SyscallDispatchProbed, N, Lis, Ori, Base, Entry,
                  Base + (N & 0xFF) * 4 + Entry,
                  g_PpcContext.Gpr[3], g_PpcContext.Gpr[4], g_PpcContext.Gpr[14]);
            Print(L"  SYSDISP tbl[0..20]=");
            for (N = 0; N < 20; N++) {
                Print(L"%08x ", CpuRead32(Base + N * 4));
            }
            Print(L"\n");
            Print(L"  SYSDISP KDP-0x338=[0x9CC8]=0x%08x [r22+0x38]=0x%08x "
                  L"[r22+0x44]=0x%08x KDP+0x65C=0x%08x KDP+0x5F0=0x%08x "
                  L"[r22+0x4C]=0x%08x\n",
                  CpuRead32(0x9CC8), CpuRead32(CpuRead32(0x9CC8) + 0x38),
                  CpuRead32(CpuRead32(0x9CC8) + 0x44),
                  CpuRead32(0xA65C), CpuRead32(0xA5F0),
                  CpuRead32(CpuRead32(0x9CC8) + 0x4C));
            // Full dispatch register set: which registers the lwzx/add uses to
            // form the branch target, plus the live [KDP+0xEF4] handle and the
            // low-RAM seed table the dispatch indexes.
            Print(L"  SYSDISP regs r0=%08x r5=%08x r6=%08x r7=%08x r8=%08x "
                  L"r9=%08x r18=%08x r19=%08x r20=%08x r21=%08x r22=%08x "
                  L"r24=%08x r28=%08x r30=%08x r31=%08x LR=%08x\n",
                  g_PpcContext.Gpr[0], g_PpcContext.Gpr[5], g_PpcContext.Gpr[6],
                  g_PpcContext.Gpr[7], g_PpcContext.Gpr[8], g_PpcContext.Gpr[9],
                  g_PpcContext.Gpr[18], g_PpcContext.Gpr[19],
                  g_PpcContext.Gpr[20], g_PpcContext.Gpr[21],
                  g_PpcContext.Gpr[22], g_PpcContext.Gpr[24],
                  g_PpcContext.Gpr[28], g_PpcContext.Gpr[30],
                  g_PpcContext.Gpr[31], g_PpcContext.Lr);
            Print(L"  SYSDISP aef4=[0xAEF4]=0x%08x [0xACB8+0=%08x +B8=%08x "
                  L"[0xB800..]=%08x [0x81C0+38]=%08x [0x81C0+3C]=%08x "
                  L"[0x81C0]..=%08x\n",
                  CpuRead32(0xAEF4), CpuRead32(0xACB8), CpuRead32(0xAD70),
                  CpuRead32(0xB800), CpuRead32(CpuRead32(0x81C0) + 0x38),
                  CpuRead32(CpuRead32(0x81C0) + 0x3C), CpuRead32(0x81C0));
            Print(L"  SYSDISP 0xA000..0xA048: ");
            for (N = 0; N < 19; N++) {
                Print(L"%08x ", CpuRead32(0xA000 + N * 4));
            }
            Print(L"\n  SYSDISP 0xA900..0xA9F0: ");
            for (N = 0; N < 14; N++) {
                Print(L"%08x ", CpuRead32(0xA900 + N * 4));
            }
            Print(L"\n");
        }
        if (EmulTrapProbed == 0 && Current == PPC_EMULATOR_TRAP_TABLE) {
            EmulTrapProbed = 1;
            Print(L"  EMUTRAP@0x%08x (patched: b 0x36f900) r1=0x%08x r4=0x%08x "
                  L"LR=0x%08x MSR=0x%08x\n",
                  Current, g_PpcContext.Gpr[1], g_PpcContext.Gpr[4],
                  g_PpcContext.Lr, g_PpcContext.Msr);
            // PHASE A.5: report which KernelData fields the NK actually
            // consumed during boot -- the seed list future hardware-field
            // work must provide.
            PpcKdProfileDump();
            // The nanokernel zeroed low memory during its boot, wiping the XLM
            // globals PpcPatchNewWorldRom wrote. Restore them at the exact
            // moment of the 68K handoff: the emulator-start routine reads
            // XLM_IRQ_NEST [0x2818] and XLM_KERNEL_DATA [0x2804] as its first
            // instructions (after this instruction has already executed).
            CpuWrite32(PPC_XLM_SIGNATURE_OFFSET,   0x42616168);  // 'Baah'
            CpuWrite32(PPC_XLM_KERNEL_DATA_OFFSET, 0x0000A000);  // NK KDP
            CpuWrite32(PPC_XLM_TOC_OFFSET,         0x00000000);
            CpuWrite32(PPC_XLM_SHEEP_OBJ_OFFSET,   0x00000000);
            CpuWrite32(PPC_XLM_RUN_MODE_OFFSET,    0x00000000);  // MODE_68K
            CpuWrite32(PPC_XLM_68K_R25_OFFSET,     0x00000000);
            CpuWrite32(PPC_XLM_IRQ_NEST_OFFSET,    0x00000000);
            CpuWrite32(PPC_XLM_PVR_OFFSET,         0x000C0000);  // PowerPC 7400 (G4)
            CpuWrite32(PPC_XLM_BUS_CLOCK_OFFSET,   100000000);  // 100 MHz bus clock
            Print(L"  EMUTRAP XLM restored: [2800]=0x%08x [2804]=0x%08x "
                  L"[2818]=0x%08x\n",
                  CpuRead32(PPC_XLM_SIGNATURE_OFFSET),
                  CpuRead32(PPC_XLM_KERNEL_DATA_OFFSET),
                  CpuRead32(PPC_XLM_IRQ_NEST_OFFSET));
            // PPC-side DR bootstrap (see CpuWrite32 header comment): create the
            // emulator-task DR environment the absent 68K BootROM phase would
            // have produced, so the ROM's own pure-PPC DR at 0x40B67C60 runs
            // with a live 68K boot state. No 68K instruction is executed here.
            g_DrBootPcSeeded = 1;
            CpuWrite32(0x0000A634, 0x0000B000);  // KDP.PA_EmulatorData
            CpuWrite32(0x0000A65C, 0x0000B100);  // KDP.ECB
            CpuWrite32(0x00009FEC, 0x0000B100);  // [KDP-0x14] ECB ptr (KCall save/restore frame slot)
            CpuWrite32(0x0000B074, 0x40B80000);  // ed.v[0x74] opcode table
            CpuWrite32(0x0000B078, 0x40B60000);  // ed.v[0x78] emulator base
            CpuWrite32(0x0000B814, 0x40B6F7C0);  // ed.v[0x814] dispatch helper (ROM+0x36F7C0)
            CpuWrite32(0x0000B818, 0x40B6F7D0);  // ed.v[0x818] opcode-class helper (ROM+0x36F7D0)
            // NK software-function dispatch table seed: the 0x40B1AED0 handler
            // reads its target slot from low RAM 0xACB8 + n*4 (n = soft-fn in
            // r15) and adds n*4, so each slot must hold (stub - n*4). Nothing in
            // the emulated NK/DR path populates it (the 0x40B1007C free-pool
            // scrub zeroes it; no ROM routine copies the sibling ROM table at
            // 0x40B1ACB8..0x40B1AED0, which is exactly the 134-entry image for
            // n = 0..0x86). Mirror that image at boot so syscall 0x2E lands on
            // its real stub (0xBD44 + 0xB8 = 0xBDFC) instead of RAM address 0.
            {
                static const UINT32 DrFnTable[134] = {
                    0x0000B144u, 0x0000B244u, 0x0000B244u, 0x0000B3A4u,
                    0x0000B3BCu, 0x0000B448u, 0x0000B48Cu, 0x0000E268u,
                    0x0000E528u, 0x0000E5E0u, 0x0000E744u, 0x0000E824u,
                    0x0000E850u, 0x0000B564u, 0x0000E85Cu, 0x0000C5A4u,
                    0x0000C640u, 0x0000C7ECu, 0x0000C920u, 0x0000CA74u,
                    0x0000CAB0u, 0x0000CD48u, 0x0000CC64u, 0x0000CB30u,
                    0x0000CC20u, 0x0000CDE4u, 0x0000D0F0u, 0x0000CE68u,
                    0x0000CFFCu, 0x0000CF9Cu, 0x0000D7A0u, 0x0000D824u,
                    0x0000D928u, 0x0000B5BCu, 0x0000B698u, 0x0000B6B0u,
                    0x0000B6C0u, 0x0000B6D8u, 0x0000B820u, 0x0000C6DCu,
                    0x0000D66Cu, 0x0000D6F4u, 0x0000B8B8u, 0x0000B9D4u,
                    0x0000BA70u, 0x0000BC90u, 0x0000BD44u, 0x0000BD54u,
                    0x0000BD8Cu, 0x0000D140u, 0x0000D1B0u, 0x0000D258u,
                    0x0000D434u, 0x0000D5A4u, 0x0000D5DCu, 0x0000B588u,
                    0x0000E82Cu, 0x0000E878u, 0x0000E970u, 0x0000EB68u,
                    0x0000EB9Cu, 0x0000EF5Cu, 0x0000B814u, 0x0000F18Cu,
                    0x0000D920u, 0x0000D988u, 0x0000DB04u, 0x0000D9C0u,
                    0x0000F690u, 0x0000F694u, 0x0000F6A0u, 0x0000F8DCu,
                    0x0000FA14u, 0x000102F0u, 0x000103C4u, 0x000105E0u,
                    0x0001099Cu, 0x00010D60u, 0x00010DA8u, 0x00010EB4u,
                    0x00010F00u, 0x00010FC0u, 0x00011218u, 0x00011250u,
                    0x00011340u, 0x000113F4u, 0x000115A0u, 0x000118D4u,
                    0x000119FCu, 0x00011B14u, 0x00011C38u, 0x00011D50u,
                    0x00011E3Cu, 0x00011F34u, 0x00011F98u, 0x000120CCu,
                    0x0000BCD0u, 0x0000BD28u, 0x0001104Cu, 0x0000BD58u,
                    0x000113A8u, 0x000113ACu, 0x000169F8u, 0x00016A18u,
                    0x0000BD70u, 0x0000BDA0u, 0x0000BDD0u, 0x0000BE1Cu,
                    0x0000BEC0u, 0x0000AD58u, 0x0000AD54u, 0x0000AD50u,
                    0x0000AD4Cu, 0x0000AD48u, 0x0000F0F0u, 0x0000C1E0u,
                    0x0000B5B8u, 0x0000F8A4u, 0x0000F8B0u, 0x0000F8C4u,
                    0x0000DB84u, 0x0000C314u, 0x00015558u, 0x00010BF4u,
                    0x0000BCE8u, 0x00010EA4u, 0x0000F158u, 0x0001169Cu,
                    0x0000DA88u, 0x00011FD0u, 0x000106F4u, 0x0000BF20u,
                    0x0000C030u, 0x0000C318u
                };
    UINT32 FnI;
    for (FnI = 0; FnI < 134; FnI++) {
        CpuWrite32(0x0000ACB8u + FnI * 4, DrFnTable[FnI]);
    }
    // Soft-fn 0x2E's stub is at low RAM 0xBD44 + 0xB8 = 0xBDFC.
    // On real hardware the OS installs PPC handler bodies there; we
    // install a contract-aware stub that returns r3=1 only if there is
    // any pending wake event (SCC data, pending DEC exception, or
    // externally signaled unserviced EXT state). This satisfies the NK
    // give-up path without fabricating timers.
    CpuWrite32(0x0000BDFCu, 0x3C80F300u);  // lis    r4,0xF300
    CpuWrite32(0x0000BE00u, 0x80640050u);  // lwz    r3,0x50(r4)
    CpuWrite32(0x0000BE04u, 0x2C030000u);  // cmpi   cr0,r3,0
    CpuWrite32(0x0000BE08u, 0x41820008u);  // beq    cr0,+8
    CpuWrite32(0x0000BE0Cu, 0x38600001u);  // li     r3,1
    CpuWrite32(0x0000BE10u, 0x4C000064u);  // rfi
    Print(L"  DRTABLE seed 0xACB8[134] [2E]=0x%08x -> stub 0x%08x (wake-on-pending)\n",
                  CpuRead32(0x0000AD70u),
                  CpuRead32(0x0000AD70u) + 0xB8);
            // NK idle-class task dispatch table at low RAM 0x12E88. The
            // scheduler's below-priority-9 tail (0x40B22F90..0x40B22FC8) does
            //   lwz r19,0x64c(r1)            ; byte offset into the table
            //   lis r20,1; ori r20,r20,0x2e88 ; base 0x12E88
            //   add r20,r20,r19
            //   lwz r20,0(r20); add r20,r20,r19; mtlr r20; blr
            // so each slot holds (entry - idx). Only the OS task-creation phase
            // fills this table, and the emulated NK never reaches it, so every
            // slot reads 0 and the idle class blr's to PC=0, tripping the 68K
            // A-trap guard word (GUEST STOP at PC=0 inst=0xA000). Mirror the
            // image the way the soft-fn table above is mirrored: every slot gets
            // the NK idle-task entry the task-restore path itself resumes
            // (SRR0=0x40B24F04), so entry = slot + idx lands back on it.
            {
                UINT32 IdxI, IdleFilled = 0;
                for (IdxI = 0; IdxI < 256; IdxI++) {
                    CpuWrite32(0x00012E88u + IdxI * 4, 0x40B24F04u - IdxI * 4);
                    IdleFilled++;
                }
                Print(L"  IDLECLASS seed 0x12E88[%u] slot[0]=0x%08x slot[+4]=0x%08x "
                      L"slot[+FC]=0x%08x\n",
                      IdleFilled, CpuRead32(0x00012E88u),
                      CpuRead32(0x00012E8Cu), CpuRead32(0x00012F84u));
            }

            }
            // The DR's own cold-start continuation (0x40B6E964) reads the 68K
            // reset vectors from low-memory [0]/[4] exactly like a 680x0 reset
            // (SSP, then the 68K initial PC from the boot-structure reset-field
            // we patched). Nothing in the NK flow installs them on this machine.
            // The DR builds the 68K SSP and pushes it DOWNWARD (0x40B6D7CC
            // `sthu r4,-8(r1)`, then 0x40B6D7D0 `stw r24,2(r1)` covering
            // r1-6..r1-3). Seeding the SSP at 0xA000 put it exactly on top of the
            // NK's own KDP frame, whose bottom word [KDP-4]=0x9FFC holds the
            // current task r1. The first push therefore wrote 68K data across
            // that slot (see TASKR1OVL), every task restore then loaded
            // r1 = 0xAA0E0010, and the console flush helper's `blr` returned to
            // PC 0. Give the 68K stack its own reserved region instead.
            //
            // 0xBE00 is chosen from measurement, not guesswork: a per-page write
            // census of the first 256 KB across a full boot (LOWPAGES, printed on
            // the first null branch) shows the NK/DR claim contiguous RAM from
            // 0x0000 through 0xBE00, and that 0xBE00..0x10000 is never written.
            // 0x10000 is left as headroom below the first OS-owned page, and the
            // stack has 16 KB of room to grow down without reaching any NK
            // structure.
            CpuWrite32(0x00000000, 0x00010000);  // lowmem[0] 68K supervisor stack pointer
            CpuWrite32(0x00000004, 0x4080002A);  // lowmem[4] 68K reset PC (ROM entry)
            CpuWrite32(0x0000B2CC, 0x00000007);  // ECB+0x1CC interrupt pending
            CpuWrite32(0x0000B1FC, 0x40B6E964);  // ECB+0xFC DR start (secondary resume PC)
            CpuWrite32(0x0000B204, 0x40B67B60);  // ECB+0x104 HandlerReturn = DR dispatch resume
            CpuWrite32(0x0000B2C4, 0x4080002A);  // ECB+0x1C4 68K PC (ROM 68K reset vector)
            Print(L"  DRBOOT ctx: [A634]=0x%08x [A65C]=0x%08x [B074]=0x%08x "
                  L"[B078]=0x%08x [B814]=0x%08x [B818]=0x%08x [B2CC]=0x%08x "
                  L"[B1FC]=0x%08x [B2C4](68Kpc)=0x%08x\n",
                  CpuRead32(0xA634), CpuRead32(0xA65C), CpuRead32(0xB074),
                  CpuRead32(0xB078), CpuRead32(0xB814), CpuRead32(0xB818),
                  CpuRead32(0xB2CC), CpuRead32(0xB1FC), CpuRead32(0xB2C4));
        }
        // The Program-interrupt (0x700) handler at 0x40B14700 is the natural
        // `twi r31,k` kernel-trap dispatch. When the boot tail blrl's into the
        // emulator trap table (0x40B6E8C0) it executes `twui r31,0` -> 0x700 and
        // this handler must index trap 0 to NanoKernelCallTable[0] ([r1+0x5F0])
        // to enter the DR emulator. Capture the dispatch-variable registers so
        // we see why it instead falls to the nanodebugger / re-runs NK init.
        // Cap is reset at the boot-tail trap table (below) so earlier routine
        // twui traffic can't exhaust it before the handoff dispatch we care about.
        {
            static UINT32 ProgCap = 0;
            if (Current == 0x40B6E8C0u) {
                ProgCap = 0;
            }
            if (ProgCap < 16 &&
                (Current == 0x40B14700 ||
                 (Current >= 0x40B14700 && Current < 0x40B14850))) {
                UINT32 P = g_PpcContext.Gpr[1];
                UINT32 R8 = g_PpcContext.Gpr[8];
                UINT32 R10 = g_PpcContext.Gpr[10];
                UINT32 Tbl = CpuRead32(P + 0x648);
                UINT32 InH = (Current == 0x40B14700) ? 1 : 0;
                ProgCap++;
                Print(L"  PROGINT[%u] PC=0x%08x r1=0x%08x r8=0x%08x r10=0x%08x r11=0x%08x "
                      L"r12=0x%08x SRR0=0x%08x SRR1=0x%08x entry=%u\n",
                      ProgCap, Current, P, R8, R10, g_PpcContext.Gpr[11],
                      g_PpcContext.Gpr[12], g_PpcContext.Srr0, g_PpcContext.Srr1, InH);
                Print(L"  PROGINT [r1+648]=0x%08x (tbl) [r1+5F0]=0x%08x (call0) "
                      L"[r1+5F4]=0x%08x [r1+5F8]=0x%08x xor(r10,tbl)=0x%08x\n",
                      Tbl, CpuRead32(P + 0x5F0), CpuRead32(P + 0x5F4),
                      CpuRead32(P + 0x5F8), R10 ^ Tbl);
                Print(L"  PROGINT fault w=0x%08x @SRR0 next=0x%08x [ECB+104]=0x%08x "
                      L"SPRG2=0x%08x SPRG1=0x%08x SPRG0=0x%08x\n",
                      CpuRead32(g_PpcContext.Srr0),
                      CpuRead32(g_PpcContext.Srr0 + 4),
                      CpuRead32(P + 0x104), g_PpcContext.Spr[274],
                      g_PpcContext.Spr[273], g_PpcContext.Spr[272]);
            }
        }
        if (StoreProbed == 0 && (Current == 0x40B11B64 || Current == 0x40B11B48)) {
            UINT32 P = g_PpcContext.Gpr[1];
            UINT32 T;
            StoreProbed = 1;
            Print(L"  STOREPROBE@0x%08x (before) r1=0x%08x r8=0x%08x r9=0x%08x r16=0x%08x r28=0x%08x r29=0x%08x r30=0x%08x r31=0x%08x\n",
                  Current, P, g_PpcContext.Gpr[8], g_PpcContext.Gpr[9],
                  g_PpcContext.Gpr[16], g_PpcContext.Gpr[28], g_PpcContext.Gpr[29],
                  g_PpcContext.Gpr[30], g_PpcContext.Gpr[31]);
            Print(L"  STOREPROBE PA_CurAS[r1-1C]=0x%08x PA_PSA[r1-18]=0x%08x PA_KDP[r1-4]=0x%08x\n",
                  CpuRead32(P - 0x1C), CpuRead32(P - 0x18), CpuRead32(P - 0x04));
            Print(L"  STOREPROBE PA_ConfigInfo[r1+648]=0x%08x [r1+64C]=0x%08x\n",
                  CpuRead32(P + 0x648), CpuRead32(P + 0x64C));
            Print(L"  STOREPROBE FreePool[r1-AB0]=0x%08x FirstSeg[r1-AA0]=0x%08x FirstSegLogi[r1-A9C]=0x%08x\n",
                  CpuRead32(P - 0xAB0), CpuRead32(P - 0xAA0), CpuRead32(P - 0xA9C));
            Print(L"  STOREPROBE mem@0x8C40:\n");
            for (T = 0x8C40; T < 0x8D40; T += 16) {
                Print(L"    0x%08x: %08x %08x %08x %08x\n",
                      T, CpuRead32(T), CpuRead32(T + 4), CpuRead32(T + 8), CpuRead32(T + 0xC));
            }
        }
        if (RamProbed == 0 && Current == 0x40B1243C) {
            UINT32 P = g_PpcContext.Gpr[1];
            UINT32 T;
            RamProbed = 1;
            Print(L"  RAMPROBE@0x%08x r1=0x%08x r17=0x%08x r18=0x%08x r19=0x%08x r21=0x%08x r22=0x%08x r29=0x%08x r30=0x%08x r31=0x%08x\n",
                  Current, P, g_PpcContext.Gpr[17], g_PpcContext.Gpr[18],
                  g_PpcContext.Gpr[19], g_PpcContext.Gpr[21], g_PpcContext.Gpr[22],
                  g_PpcContext.Gpr[29], g_PpcContext.Gpr[30], g_PpcContext.Gpr[31]);
            Print(L"  RAMPROBE loc[1704]=0x%08x loc[1708]=0x%08x loc[1716]=0x%08x loc[1592]=0x%08x loc[1596]=0x%08x loc[-32]=0x%08x abs[6A8]=0x%08x abs[6AC]=0x%08x\n",
                  CpuRead32(P + 0x6A8), CpuRead32(P + 0x6AC), CpuRead32(P + 0x6B4),
                  CpuRead32(P + 0x638), CpuRead32(P + 0x63C), CpuRead32(P - 0x20),
                  CpuRead32(0x000006A8), CpuRead32(0x000006AC));
            Print(L"  RAMPROBE memmap@r1+120:\n");
            for (T = P + 0x78; T < P + 0x178; T += 16) {
                Print(L"    0x%08x: %08x %08x %08x %08x\n",
                      T, CpuRead32(T), CpuRead32(T + 4), CpuRead32(T + 8), CpuRead32(T + 0xC));
            }
        }
        // PMDT chunk-pointer array: the walk reads the PMDT base for each 256MB
        // chunk via 'lwzu r25, 8(r27)' (r27 = r1 + 0x78), so the 32-bit pointers
        // live at [r1+0x80 + 8k]. Dump them once to see how many chunks are
        // populated and whether adjacent slots alias the same table.
        if (PmdArrDump == 0 && Current == 0x40B1F404) {
            UINT32 R1 = g_PpcContext.Gpr[1];
            UINT32 K;
            PmdArrDump = 1;
            Print(L"  PMDTARR r1=0x%08x r26=0x%08x pointers [r1+0x80+8k]:\n",
                  R1, g_PpcContext.Gpr[26]);
            for (K = 0; K < 16; K++) {
                Print(L"    k=%2d @0x%08x: 0x%08x\n", K, R1 + 0x80 + 8 * K,
                      CpuRead32(R1 + 0x80 + 8 * K));
            }
        }
        // PMDT RAM injection (one-shot, PHASE A.2): only for the degenerate
        // warm-boot path where the NK's PMDT builder was skipped (MSR[DR]
        // hack) and the table holds nothing beyond the top-of-block
        // reservation. With Phase A.1 the NK boots cold and its own builder
        // populates the table from the caller structure's VM page counts, so
        // the walk must consume the BUILT table: the injection is skipped
        // whenever entry 1 already describes real pages. The injected layout
        // itself stays available as a fallback for warm-path experiments.
        if (Current == 0x40B1F418u) {
            UINT32 Base = g_PpcContext.Gpr[25];
            UINT32 R1  = g_PpcContext.Gpr[1];
            UINT32 K;
            UINT32 WalkStart = (CpuRead16(Base) == 0xFFF7u &&
                                CpuRead16(Base + 2) == 9u);
            if (WalkStart && CpuRead16(Base + 8) == 0u &&
                CpuRead16(Base + 10) == 0u &&
                CpuRead32(Base + 12) == 0u) {
            PmdFixed++;
            if (PmdFixed >= 2u) {
                DrResumeDone = 0;
                if (PmdFixed == 2u) {
                    EmulTrapProbed = 0;
                }
            }
            Print(L"  PMDTINJECT pass %d at base=0x%08x\n",
                  PmdFixed - 1, Base);
            // chunk 0 table: r25 was already loaded from [r1+0x78] (original
            // pointer array); rewrite it explicitly for self-consistency.
            CpuWrite32(R1 + 0x78, Base);
            // chunks 1..15: point at the dedicated empty-chunk terminator
            // entry written below. NOTE: never store past Base+31 here --
            // the pointer array lives at KDP+0x80 (Base+0x7E onwards), so
            // filling "entries 3..63" used to overwrite the array itself,
            // turning slot k=1 into 0x04000000 and derailing the walk.
            for (K = 1; K < 16; K++) {
                CpuWrite32(R1 + 0x80 + 8 * K, Base + 24);
            }
            // entry 0 [0xFFF7,9] already holds the top-of-block-0 reservation.
            // entry 1: RAM [0, RAM_PAGES).  Read the actual page count from
            // the caller structure we seeded via SPRG4 (offset 0x6B4) so
            // the PMDT matches the low-RAM bank; the old hard-coded 0xFFF6
            // (256 MB) causes a panic when only 16 MB is mapped.
            {
                UINT32 RamPages = CpuRead32(0x306B4); // caller struct at 0x30000
                UINT16 RamCount = (RamPages > 16)
                                  ? (UINT16)(RamPages - 16) : (UINT16)RamPages;
                CpuWrite16(Base + 8, 0x0000);
                CpuWrite16(Base + 10, RamCount);
                CpuWrite32(Base + 12, 0x00000000);
                Print(L"  PMDTINJECT entry1: RamPages=%d RamCount=0x%04x "
                      L"(callerBase=0x30000)\n",
                      RamPages, (UINT32)RamCount);
            }
            // entry 2: chunk terminator, flags&0xE00 = 0x400 (not 0, not 0xC00).
            CpuWrite16(Base + 16, 0x0000);
            CpuWrite16(Base + 18, 0xFFFF);
            CpuWrite32(Base + 20, 0x00000400);
            // entry 3 (Base+24): shared terminator for the empty chunks 1..15.
            CpuWrite16(Base + 24, 0x0000);
            CpuWrite16(Base + 26, 0xFFFF);
            CpuWrite32(Base + 28, 0x00000400);
            Print(L"  PMDTINJECT base=0x%08x chunk0=[0xFFF7,9]+[0,0xFFF6]+TERM chunks1..15=TERM\n",
                  Base);
            } else if (WalkStart) {
                Print(L"  PMDTINJECT skipped: builder-produced table at "
                      L"0x%08x (entry1 page=0x%04x count=0x%04x)\n",
                      Base, CpuRead16(Base + 8), CpuRead16(Base + 10));
            }
        }
        // PMDT table dump: 0x40B1F418 ('lwz r17, 4(r25)') is the top of the
        // per-chunk entry scan; r25 holds the current 8-byte entry base. Dump 64
        // entries from the first entry read to see the table the walk is scanning.
        if (PmdWalked < 1 && Current == 0x40B1F418) {
            UINT32 Base = g_PpcContext.Gpr[25];
            UINT32 I;
            PmdWalked++;
            Print(L"  PMDTDUMP r25=0x%08x r26=0x%08x r27=0x%08x r1=0x%08x 64 entries:\n",
                  Base, g_PpcContext.Gpr[26], g_PpcContext.Gpr[27],
                  g_PpcContext.Gpr[1]);
            for (I = 0; I < 64; I++) {
                UINT32 E = Base + I * 8;
                Print(L"    PMDT[%2d] @0x%08x page=0x%04x count=0x%04x type=0x%08x\n",
                      I, E, CpuRead16(E), CpuRead16(E + 2), CpuRead32(E + 4));
            }
        }
        // PMDT per-entry read: at 0x40B1F428 (after andi. r17,r8,0xE00) r25 is the
        // entry base, r15=page, r16=count, r17=type&0xE00, r8=type, r26=chunk base.
        // Merge path: 0x40B1F668 is reached via the beq at 0x40B1F614 when
        // [new+0x24] == [existing+0x24]. r24 = existing area, r31 = new area.
        // Log the fields that the guard at 0x40B1F67C compares: the 0x28 fields
        // are never written by the creation code, so they should be pool garbage.
        // Banner CR/LF flush-tail diagnostics. The guest spins at the SCC
        // Tx-empty poll (PC=0x40B26500, LBZ 2(r28) / ANDI. bit 2) because the
        // SCC base register r28 is 0, so the poll reads guest 0x2 instead of
        // the SCC at 0x20002. Log r28 around the flush helper call (bl at
        // 0x40B264D8 to 0x40B28A98) to see whether the helper zeroes r28 or
        // whether the SCC base was never loaded (candidate: PSA NoIdeaR23 at
        // [KDP-0x900], the SCC base `prints` reads via `lwz r28,-0x900(r1)`).
        // Dump the flush helper body once so we can see how it sets r28/CR.
// The flush helper saves LR at 0x40B28AA4 (`stw r14,-0x3f0(r1)`) and reloads
        // it at 0x40B28BF0 (`lwz r14,-0x3f0(r1)`) before `mtlr r14; blr`. With
        // r1 == KDP == 0xA000 that slot is [0x9FC0], which the exception-frame
        // builder at 0x40B1FBF0 also writes (`stw r16,-0x40(r9)` with r9=SPRG1).
        // If the builder runs between the save and the reload the NK's LR is
        // silently replaced and its `blr` returns to the wrong address. Log both
        // ends of the round trip so the overwrite is visible.
        if ((Current == 0x40B28AA4 || Current == 0x40B28BF0) && FlushSlotN < 24) {
            FlushSlotN++;
            Print(L"  FLUSHSLOT[%u] %s r1=0x%08x r14=0x%08x [r1-0x3f0]=0x%08x\n",
                  FlushSlotN - 1,
                  (Current == 0x40B28AA4) ? L"save" : L"restore",
                  g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                  g_PpcContext.Gpr[14] & 0xFFFFFFFFu,
                  CpuRead32(g_PpcContext.Gpr[1] - 0x3f0));
        }
        // The flush helper at 0x40B28A98 must be entered with r1 == KDP == 0xA000: its
        // prologue `stw r14,-0x3f0(r1)` / `stmw r2,-0x3e8(r1)` write into the NK
        // frame, and the epilogue reads LR back from [r1-0x3f0]. A first
        // non-KDP entry means the NK stack pointer itself is already corrupt, so
        // report the transition once with the value's provenance.
        // The DR builds the 68K SSP from r1, then pushes it DOWNWARD at 0x40B6D7CC
    // (`sthu r4,-8(r1)`) followed by 0x40B6D7D0 (`stw r24,2(r1)`) and
    // 0x40B6D7DC (`sth r6,6(r1)`). If r1 is still the NK KDP (0xA000) at the
    // sthu, that frame lands at 0x9FF0..0x9FFF and its `stw r24,2(r1)` covers
    // 0x9FFA..0x9FFD -- which straddles the [KDP-4]=0x9FFC task-r1 slot and turns
    // it into 68K data (0xAA0E0010). Every later task restore then loads
    // r1 = 0xAA0E0010, the `blr` at 0x40B28C04 returns to PC 0, and the guest
    // dies on a reserved opcode. r1 must already be the 68K SSP on entry, so
    // show where it is loaded from.
    if (Current == 0x40B6D7B0 || Current == 0x40B6D7B4 ||
            Current == 0x40B6D7CC || Current == 0x40B6D7D0) {
            static UINT32 SspSrcN = 0;
            if (SspSrcN < 16) {
                SspSrcN++;
                Print(L"  SSPSRC[%u] PC=0x%08x r1=0x%08x r24=0x%08x r31=0x%08x "
                      L"[+0x48]=0x%08x [+0x4c]=0x%08x [+0x50]=0x%08x r4=0x%08x\n",
                      SspSrcN - 1, Current,
                      g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[24] & 0xFFFFFFFFu,
                      g_PpcContext.Gpr[31] & 0xFFFFFFFFu,
                      CpuRead32((g_PpcContext.Gpr[31] & 0xFFFFFFFFu) + 0x48),
                      CpuRead32((g_PpcContext.Gpr[31] & 0xFFFFFFFFu) + 0x4c),
                      CpuRead32((g_PpcContext.Gpr[31] & 0xFFFFFFFFu) + 0x50),
                      g_PpcContext.Gpr[4] & 0xFFFFFFFFu);
            }
        }
        if (Current == 0x40B28A98) {
            UINT32 R1 = g_PpcContext.Gpr[1] & 0xFFFFFFFFu;
            if (R1 != 0x0000A000u && FlushFirstBad == 0) {
                FlushFirstBad = R1;
                Print(L"  FLUSHFIRSTBAD entry 0x40B28A98 r1=0x%08x LR=0x%08x "
                      L"CTR=0x%08x SPRG1=0x%08x SPRG2=0x%08x [0x9FFC]=0x%08x\n",
                      R1, g_PpcContext.Lr, g_PpcContext.Ctr,
                      g_PpcContext.Spr[273] & 0xFFFFFFFFu,
                      g_PpcContext.Spr[274] & 0xFFFFFFFFu,
                      CpuRead32(0x9FFC));
            }
            if ((R1 < 0x00009000u || R1 > 0x0000C000u) && BadR1N < 8) {
                BadR1N++;
                Print(L"  FLUSHBADR1[%u] entry 0x40B28A98 r1=0x%08x LR=0x%08x "
                      L"CTR=0x%08x caller?\n",
                      BadR1N - 1, R1, g_PpcContext.Lr, g_PpcContext.Ctr);
            }
        }
        if (HelperDumped == 0 && Current == 0x40B28A98) {
                UINT32 A;
                HelperDumped = 1;
                // The caller at 0x40B264D8 is a `bl`, so LR must be 0x40B264DC
                // on entry. The epilogue reloads LR from [r1-0x3f0] and `blr`s;
                // if that slot reads 0 the NK returns to PC 0 and dies on the
                // first reserved opcode. Show LR, r1 and the saved slot.
                Print(L"  FLUSHENTRY LR=0x%08x r1=0x%08x [r1-0x3f0]=0x%08x "
                      L"[r1-0x3e8]=0x%08x\n",
                      g_PpcContext.Lr, g_PpcContext.Gpr[1] & 0xFFFFFFFFu,
                      CpuRead32(g_PpcContext.Gpr[1] - 0x3f0),
                      CpuRead32(g_PpcContext.Gpr[1] - 0x3e8));
            Print(L"  FLUSHHELPER dump 0x40B28A74..0x40B28C00:\n");
            for (A = 0x40B28A74; A < 0x40B28C00; A += 16) {
                Print(L"    0x%08x: %08x %08x %08x %08x\n",
                      A, CpuRead32(A), CpuRead32(A + 4), CpuRead32(A + 8), CpuRead32(A + 0xC));
            }
        }
        // Probe the level-9 ISR's SRR1 source load at 0x40B1499C: the SRR1
        // value it later mtspr's comes from [r1-0x964]; show r1 at that site.
        // Log the SCC Tx-empty poll iterations: r29 is the value the LBZ at
        // 0x40B264F8 just read from [r28+2], which must be the SCC status reg
        // (0x20002). If addr != 0x20002 the poll will spin forever.
        // Step through the flush helper (0x40B28A98..0x40B28C04) one instruction
        // at a time, printing state BEFORE each instruction executes. State shown
        // at PC=X is therefore the result of the instruction at PC-4.
        TailInst[TailStart] = Instr;
        TailPc[TailStart] = Current;
        // TailNext and extra fields trimmed out for brevity.
        TailStart = (TailStart + 1) % 4096;
        if (TailCount < 4096) TailCount++;
        // Latched by PpcExecuteInstruction when a DR dispatch bctr lands in the
        // kckc-filled region. The tail ring now holds the instruction stream up
        // to and including that branch: dump the r29/CTR evolution so the
        // instruction that corrupted the dispatch-table base is visible.
        if (gKckcJumpPending == 1) {
            UINTN I;
            UINTN N = (TailCount < 96) ? TailCount : 96;
            CHAR16 Mn[16];
            Print(L"  KCKCJUMP@PC=0x%08x CTR=0x%08x r29=0x%08x r24(68Kpc)=0x%08x "
                  L"r27=0x%08x r28=0x%08x r30=0x%08x r31=0x%08x CR=0x%08x LR=0x%08x\n",
                  gKckcPc, gKckcCtr, gKckcR29, gKckcR24, gKckcR27, gKckcR28,
                  gKckcR30, gKckcR31, gKckcCr, gKckcLr);
            for (I = 0; I < N; I++) {
                UINTN Idx = (TailStart + TailCount - 1 - I) % 4096;
                PpcDecodeInstruction(TailInst[Idx], Mn, sizeof(Mn));
                Print(L"  KCKC[-%d] PC=0x%08x 0x%08x %s\n",
                      (UINTN)I + 1, TailPc[Idx], TailInst[Idx], Mn);
            }
            Print(L"  KCKC ECB ctx: [1c4]=0x%08x [1cc]=0x%08x [1dc]=0x%08x "
                  L"[1ec]=0x%08x [1f4]=0x%08x [1fc]=0x%08x [b074]=0x%08x [b078]=0x%08x\n",
                  CpuRead32(0xB1C4), CpuRead32(0xB1CC), CpuRead32(0xB1DC),
                  CpuRead32(0xB1EC), CpuRead32(0xB1F4), CpuRead32(0xB1FC),
                  CpuRead32(0xB074), CpuRead32(0xB078));
            gKckcJumpPending = 2; // dumped once
        }
        // ---- Trap-stub parse probes: fire on FIRST execution of the
        // 0x81E2 RTS-terminated stub parser (JSR trap dispatch). These are
        // independent of the yield-window counters so they trigger on any
        // boot path that reaches the parser.
        if (g_PrimePutsReset == 1u) {
            PutsProbed = 0u;
            g_PrimePutsReset = 2u;
        }
        if (PutsProbed < 4000 && Current == 0x40B264B4) {
            UINT8 Ch = (UINT8)(g_PpcContext.Gpr[24] & 0xFF);
            if (PutsProbed < sizeof(PutsBuf) - 1) {
                PutsBuf[PutsProbed % sizeof(PutsBuf)] =
                    (Ch >= 0x20 && Ch < 0x7F) ? (CHAR16)Ch : L'.';
            }
            PutsProbed++;
            if ((PutsProbed & 127) == 0) {
                UINTN B;
                UINTN Start = (PutsProbed >= 128) ? PutsProbed - 128 : 0;
                Print(L"  PUTS[%d]: ", PutsProbed);
                for (B = Start; B < PutsProbed; B++) {
                    Print(L"%c", PutsBuf[B % sizeof(PutsBuf)]);
                }
                Print(L"\n");
            }
        }
        if (HandoffChainProbed < 12 && (Current == 0x40B126F0 || Current == 0x40B6E8C0 ||
                                        Current == 0x40B6F900 || Current == 0x40B6F700)) {
            HandoffChainProbed++;
            Print(L"  HCHAIN[%d] PC=0x%08x r3=0x%08x r4=0x%08x r10=0x%08x LR=0x%08x CTR=0x%08x MSR=0x%08x\n",
                  HandoffChainProbed, Current, g_PpcContext.Gpr[3], g_PpcContext.Gpr[4],
                  g_PpcContext.Gpr[10], g_PpcContext.Lr, g_PpcContext.Ctr,
                  g_PpcContext.Msr);
        }
        if (IrqRetProbed < 20 &&
            (Current == 0x40B13B50 || Current == 0x40B13BA0 || Current == 0x40B13BA4)) {
            IrqRetProbed++;
            Print(L"  IRQRET[%d] PC=0x%08x exec=%d CR=0x%08x r8=0x%08x r9=0x%08x LR=0x%08x\n",
                  IrqRetProbed, Current, Executed, g_PpcContext.Cr,
                  g_PpcContext.Gpr[8], g_PpcContext.Gpr[9], g_PpcContext.Lr);
        }
        // NK panic bypass probe: at 0x40B1F624 the PMDT area-lookup returns
        // a non-zero error code (r9!=0) and the code branches to the panic/
        // freeze handler. Bypass the check once to see what the NEXT boot
        // stage expects, then remove this probe and fix the root cause.
        if (Current == 0x40B1F624u) {
            if (g_PpcContext.Gpr[9] != 0) {
                g_PpcContext.Gpr[9] = 0;
            }
        }
        if (SchedEntryProbed < 10 && Executed > 1000 &&
            (Current == 0x40B242A8 || Current == 0x40B12CB0)) {
            UINT32 Kdp = g_PpcContext.Spr[272];
            SchedEntryProbed++;
            Print(L"  SCH2[%d] PC=0x%08x exec=%d r7=0x%08x KDP-0x10=0x%08x curTask=0x%08x\n",
                  SchedEntryProbed, Current, Executed, g_PpcContext.Gpr[7],
                  CpuRead32(Kdp - 0x10),
                  CpuRead32(Kdp - 0x14));
        }
        if (TqProbe < 12 && Executed > 100000 &&
            (Current == 0x40B24A98 || Current == 0x40B1322C || Current == 0x40B13254 ||
             Current == 0x40B1327C || Current == 0x40B132A0)) {
            TqProbe++;
            Print(L"  TQ[%d] PC=0x%08x exec=%d r3=0x%08x LR=0x%08x\n",
                  TqProbe, Current, Executed, g_PpcContext.Gpr[3], g_PpcContext.Lr);
        }
        if (FreqProbe < 6 && Executed > 1000 &&
            (Current == 0x40B25DDC || Current == 0x40B26FEC || Current == 0x40B1C1D4)) {
            FreqProbe++;
            Print(L"  FREQ[%d] PC=0x%08x exec=%d r22=0x%08x r23=0x%08x r24=0x%08x r26=0x%08x\n",
                  FreqProbe, Current, Executed, g_PpcContext.Gpr[22],
                  g_PpcContext.Gpr[23], g_PpcContext.Gpr[24],
                  g_PpcContext.Gpr[26]);
        }
        // The DR's 68K PC escaping the ROM window: single-shot catch of the
        // first time the emulator's r24 (68K PC) moves from the ROM window
        // (>= 0x40800000) below 0x40000000. The 68K bootstrap's PC-relative
        // JMP at ROM+0x2A can land the emulator into low RAM; dump that region
        // so we can see whether it is real low-RAM bootstrap code or a
        // mis-executed stream, then stop. Gated on g_DrYieldSeen: before the
        // first emulator-trap yield, r24 is a cold-start scratch base (e.g.
        // `li r24,0` for the lowmem reads) and not yet the 68K PC.
        // DR 0x60FF (BRA.L) branch-target probe: the DR computes branch/PC
        // targets at 0x40B6D7D8 via `lwzx r24, r28, r7` (r7 = r6 & ~7). We
        // want the index/table slot feeding the target to see WHY it returns 0
        // (0x00000000). MUST precede the DR68K-LOW block below (which breaks).
        // DR PC-relative reference base: the DR's PC-relative effective-address
        // / branch handler (entered via ed.v at 0x40B6D780) reads the current
        // instruction's reference PC from [r28 + r7] via `lwzx r24,r28,r7`
        // at 0x40B6D7D8 (r28 = gd = 0xB000, r7 = slot index, 0x24 in the
        // 0x8103 crash zone -> slot [0xB024], 0x10 in the 0x4080 zone ->
        // slot [0xB010]), then adds the displacement (LEA d16,PC / BRA). The
        // DR never writes that slot itself, so every PC-relative computes off
        // stale/zeroed RAM. The DR carries the reference PC in r24 (it backs
        // r24 up to the ext word). Seed the exact slot the lwzx reads ([r28+r7],
        // r7 already final at the D7D4 rlwinm which is `rlwinm r7,r3,14,14,26`)
        // with r24 while r24 still holds the reference: firing at the D7D8
        // lwzx itself is TOO LATE (the glue's rlwinm has already clobbered r24).
        if (Current == 0x40B6D7D4u && g_DrYieldSeen)
            CpuWrite32((UINT32)((g_PpcContext.Gpr[28] +
                                 g_PpcContext.Gpr[7]) & 0xFFFFFFFF),
                       g_PpcContext.Gpr[24] & 0xFFFFFFFF);
        // A025 nested-trap spin probe (one-shot): the OS boot executes a
        // Toolbox A-trap $A025 (word at 0x4082D3DC) from inside the ROM
        // handler 0x4082D3CE; the pc-relative glue then loops D3DC<->D3DE
        // forever. Capture the glue inputs (r6/r7/r28/r24), which slot the
        // lwzx reads, and the A025 trap-table entry to see whether the seed
        // is clobbering a handler vector or A025 has no handler at all.
        if (DrA025Probe == 0 && g_DrYieldSeen && Current == 0x40B6D7D8u) {
            UINT32 P248 = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
            if (P248 >= 0x40800000u && P248 < 0x40900000u &&
                CpuRead16(P248) == 0xA025u) {
                DrA025Probe = 1;
                Print(L"  A025PROBE r6=0x%08x r7=0x%08x r28=0x%08x "
                      L"r24(68Kpc)=0x%08x slot=0x%08x win=%u\n",
                      g_PpcContext.Gpr[6] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[7] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[28] & 0xFFFFFFFF,
                      P248,
                      CpuRead32(g_PpcContext.Gpr[28] +
                                (UINTN)(g_PpcContext.Gpr[7] & 0xFFFFFFFF)),
                      g_DrPostYieldWindow);
                Print(L"  A025PROBE tbl[0x400+4*0x25]=[0x494]=0x%08x "
                      L"[0x400+4*0x07]=[0x41C]=0x%08x "
                      L"[0xB720]=0x%08x [0xB7B0]=0x%08x [0xB7B4]=0x%08x "
                      L"[r28+0x28]=0x%08x\n",
                      CpuRead32(0x00000494u), CpuRead32(0x0000041Cu),
                      CpuRead32(0x0000B720u), CpuRead32(0x0000B7B0u),
                      CpuRead32(0x0000B7B4u),
                      CpuRead32((g_PpcContext.Gpr[28] & 0xFFFFFFFF) + 0x28));
                Print(L"  A025PROBE ext-tbl mirror [0xE00+4*0x25]=[0xE94]="
                      L"0x%08x [0xE00+4*0x1A0]=[0x1480]=0x%08x "
                      L"[0xE65]=0x%08x [0xE68]=0x%08x\n",
                      CpuRead32(0x00000E94u), CpuRead32(0x00001480u),
                      CpuRead32(0x00000E64u), CpuRead32(0x00000E68u));
                Print(L"  A025PROBE hm0x4082D3D0=%04x %04x %04x %04x "
                      L"%04x %04x %04x %04x\n",
                      CpuRead16(0x4082D3D0u), CpuRead16(0x4082D3D2u),
                      CpuRead16(0x4082D3D4u), CpuRead16(0x4082D3D6u),
                      CpuRead16(0x4082D3D8u), CpuRead16(0x4082D3DAu),
                      CpuRead16(0x4082D3DCu), CpuRead16(0x4082D3DEu));
                Print(L"  A025PROBE r3=0x%08x r5=0x%08x r29=0x%08x r31=0x%08x "
                      L"r1=0x%08x r27=0x%08x\n",
                      g_PpcContext.Gpr[3] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[5] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[29] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[31] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[1],
                      g_PpcContext.Gpr[27] & 0xFFFFFFFF);
            }
        }
        // Fork-resume PC repair (signature + diagnostic): the fragment returns
        // through the DR glue + diag stub into the DR dispatch loop header
        // (0x40B67C60..0x40B67C7C), which "resumes" with 0x68K PC fetched
        // from the resume slot -- a staged transfer-page code word
        // (0x7D4048xx), never a legitimate 68K PC, so r24 walks PPC bytes as
        // 68K opcodes. Restore the loader's past-trap PC (0x56) once; print up
        // to 6 encounters so we can confirm the block actually runs in the
        // walk loop.
        if (g_DrForkSlotFixed <= 5 && Current >= 0x40B67C60u &&
            Current < 0x40B67C80u) {
            UINT32 Tpc = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
            if (Tpc >= 0x7D400000u && Tpc < 0x7D500000u) {
                Print(L"  FORKDIAG[%u] exec=%u PPC=0x%08x r24(was)=0x%08x "
                      L"handoff=%u sig=%u\n",
                      g_DrForkSlotFixed, (UINT32)Executed, Current, Tpc,
                      g_DrNativeHandoff,
                      (g_DrA207ArmPc != 0));
                if (g_DrForkSlotFixed == 0) {
                    UINT32 Rpc = (g_DrA207ArmPc != 0) ? g_DrA207ArmPc : 0x56u;
                    g_PpcContext.Gpr[24] = Rpc;
                    g_PpcContext.Gpr[27] = (UINT64)(CpuRead16(Rpc) & 0xFFFF);
                    Print(L"  NATIVE-HANDOFF fork-done: DR loop r24=0x%08x "
                          L"(loader past-trap PC, entered@0x%08x) op=0x%04x\n",
                          Rpc, (UINT32)Current, (CpuRead16(Rpc) & 0xFFFF));
                }
                g_DrForkSlotFixed++;
            }
        }
        // DR 0x60FF (68020 BRA.L) support: the embedded DR is a 68000 core that
        // cannot add a 32-bit branch displacement, so it spins in its PC-relative
        // handler, never advancing past a 0x60FF. Whenever the DR settles on a
        // ROM 68K PC whose word is 0x60FF at a dispatch boundary, emulate the
        // branch ourselves: redirect r24 (68K PC) to PC+2+d32 exactly as 68020
        // would. Only fires at the DR dispatch-home range so we never disturb the
        // mid-handler state.
        if ((g_DrYieldSeen || g_DrBootPcSeeded) && g_DrBrFixed < 512 &&
            Current >= 0x40B60000u && Current < 0x40B6D000u) {
            UINT32 Pc24 = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
            if (Pc24 >= 0x40800000u && Pc24 < 0x40840000u &&
                CpuRead16(Pc24) == 0x60FF) {
                UINT32 Disp = ((UINT32)CpuRead16(Pc24 + 2) << 16) |
                              (UINT32)CpuRead16(Pc24 + 4);
                UINT32 Tgt = Pc24 + 2 + Disp;
                // A real 68020 BRA.L updates the PC AND refetches the instruction
                // opcode. The DR keeps r24 (PC) and r27 (prefetched opcode) in
                // lock-step; if we only move r24 the DR still has the stale
                // 0x60FF in r27 and re-enters its branch handler, backing r24 up
                // to the ext word and spinning. Refetch r27 from the target too.
                g_PpcContext.Gpr[24] = Tgt;
                g_PpcContext.Gpr[27] = (UINT64)(CpuRead16(Tgt) & 0xFFFF);
                g_DrBrFixed++;
                if (g_DrBrFixed <= 12)
                    Print(L"  DR-BRA.L[%u] redirect 0x60FF@0x%08x d32=0x%08x -> 0x%08x\n",
                          g_DrBrFixed, Pc24, Disp, Tgt);
            }
        }
        // OS-handoff jump probe: the ROM's 68K bootstrap, after building the
        // IRP/hardware tables, does `jmp (a4)` at guest 0x4080AAAC to transfer
        // into low RAM. Catch the moment r24 (the DR's 68K PC) first equals that
        // jmp word and dump ALL GPRs so we can identify which register is 68K
        // A4 (the low-RAM jump target) and thus pin the OS-loader handoff
        // contract (exact entry address, register/stack expectations).
        if (DrHandoffJmpProbed == 0 && g_DrYieldSeen && g_DrBootPcSeeded) {
            UINT32 Pc24 = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
            if (Pc24 == 0x4080AAAC && (g_PpcContext.Gpr[27] & 0xFFFF) == 0x4ED4) {
                DrHandoffJmpProbed = 1;
                Print(L"  HANDOFF-JMP r24(68Kpc)=0x%08x op=0x%04x exec=%u PPC=0x%08x "
                      L"MSR=0x%08x (IR=%d DR=%d)\n",
                      Pc24, g_PpcContext.Gpr[27] & 0xFFFF, Executed, Current,
                      g_PpcContext.Msr, !!(g_PpcContext.Msr & PPC_MSR_IR),
                      !!(g_PpcContext.Msr & PPC_MSR_DR));
                {
                    UINT32 Pa0;
                    BOOLEAN Tr0 = PpcTranslateEffective(0x00000000u, FALSE, &Pa0);
                    Print(L"  HNDOFFJ-MMU eff0x0: DR=%d translated=%d pa=0x%08x "
                          L"raw[pa]=0x%02x%02x%02x%02x\n",
                          !!(g_PpcContext.Msr & PPC_MSR_DR), Tr0, Pa0,
                          PpcReadPhys32(Pa0) >> 24,
                          (PpcReadPhys32(Pa0) >> 16) & 0xFF,
                          (PpcReadPhys32(Pa0) >> 8) & 0xFF,
                          PpcReadPhys32(Pa0) & 0xFF);
                }
                Print(L"  HNDOFFJ r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x\n",
                      g_PpcContext.Gpr[0] & 0xFFFFFFFF, g_PpcContext.Gpr[1] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[2] & 0xFFFFFFFF, g_PpcContext.Gpr[3] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[4] & 0xFFFFFFFF, g_PpcContext.Gpr[5] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[6] & 0xFFFFFFFF, g_PpcContext.Gpr[7] & 0xFFFFFFFF);
                Print(L"  HNDOFFJ r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x r13=%08x r14=%08x r15=%08x\n",
                      g_PpcContext.Gpr[8] & 0xFFFFFFFF, g_PpcContext.Gpr[9] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[10] & 0xFFFFFFFF, g_PpcContext.Gpr[11] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[12] & 0xFFFFFFFF, g_PpcContext.Gpr[13] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[14] & 0xFFFFFFFF, g_PpcContext.Gpr[15] & 0xFFFFFFFF);
                Print(L"  HNDOFFJ r16=%08x r17=%08x r18=%08x r19=%08x r20=%08x r21=%08x r22=%08x r23=%08x\n",
                      g_PpcContext.Gpr[16] & 0xFFFFFFFF, g_PpcContext.Gpr[17] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[18] & 0xFFFFFFFF, g_PpcContext.Gpr[19] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[20] & 0xFFFFFFFF, g_PpcContext.Gpr[21] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[22] & 0xFFFFFFFF, g_PpcContext.Gpr[23] & 0xFFFFFFFF);
                Print(L"  HNDOFFJ r24=%08x r25=%08x r26=%08x r28=%08x r29=%08x r30=%08x r31=%08x LR=%08x\n",
                      g_PpcContext.Gpr[24] & 0xFFFFFFFF, g_PpcContext.Gpr[25] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[26] & 0xFFFFFFFF, g_PpcContext.Gpr[28] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[29] & 0xFFFFFFFF, g_PpcContext.Gpr[30] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[31] & 0xFFFFFFFF, g_PpcContext.Lr & 0xFFFFFFFF);
                // === OS-runtime inject at the handoff ===
                // The DR is about to execute `jmp (a4)` -> a4(r20)=0 -> low
                // RAM 0x0. The bootloader staged the real 68K System data fork
                // at PPC_OS_RUNTIME_GUEST_BASE. (The boot-info +20 pointer is
                // NOT used here: the NK zeroes the first 8 KB of low memory
                // during boot and wipes that boot-info block before the handoff,
                // so the interpreter references the fixed staged base directly.)
                // Copy the 68K boot stub (file offset 0x200, 0xA0 bytes) into
                // low RAM 0x0 NOW -- after the DR cold-start consumed the 68K
                // reset vectors at [0]/[4] -- so the jmp lands on real code
                // instead of the zero NOP-march. Also mirror the loader's
                // absolute low-RAM longword pointer at 0x2AE (which the stub's
                // tail reads via `movea.l 0x2AE.w,a0`) so its final jump target
                // is preserved even though the System is staged elsewhere.
                if (DrOsInjected == 0) {
                    UINT32 SysBase = PPC_OS_RUNTIME_GUEST_BASE;
                    UINT32 StubWord0 = CpuRead32(SysBase + 0x200);
                    if (StubWord0 != 0) {
                        DrOsInjected = 1;
                        PpcCopyGuestMemory(0x00000000u, SysBase + 0x200, 0xA0);
                        PpcCopyGuestMemory(0x000002AE, SysBase + 0x2AE, 4);
                        // The stub's tail gate (low-RAM 0x50 `A003`) never
                        // surfaces as a host-visible dispatch PC (A003 handler
                        // 0x4085DE90 never executes as a 68K trace PC), yet the
                        // observed error loop (0x5C cmpi #$FFD4, d0==0xFFD4 ->
                        // 0x62 moveq #$68) proves the trap returns non-zero and
                        // the 0x52 `bne.s $5C` diverts to the panic loop. Patch
                        // our own injected stub word at 0x50 to `sub.l d0,d0`
                        // (0x9040) so the bne falls through to `movea.l
                        // ($2AE).w,a0; jmp $A(a0)` -> staged native bootstrap.
                        CpuWrite16(0x00000050u, 0x9040u);
                        // The error entry via 0x26 `bne.s $5C` (6634) must also
                        // be neutralized: observed d0==0xFFD4 at the 0x5C cmpi
                        // shows the path to the panic can bypass 0x50 entirely
                        // (a non-zero A207 return diverts 0x26 straight to 0x5C
                        // without ever executing 0x28-0x58). Blank both
                        // conditional escapes to a straight line so the stub
                        // falls through to the native jump:
                        // 0x26 bne.s $5C -> nop ; 0x52 bne.s $5C -> nop
                        // (keep 0x28 move.w and 0x54 movea.l opcodes intact).
                        CpuWrite16(0x00000026u, 0x4E71u); // nop
                        CpuWrite16(0x00000052u, 0x4E71u); // nop
                        // The DR's 68K decoder does NOT honor `jmp` (0x4EE8/0x4ED0)
                        // in the injected low-RAM stub -- execution falls through
                        // to the 0x5C panic instead of transferring to the staged
                        // native bootstrap (r24 never reaches 0x1B823). Replace
                        // the tail instead with a second A207 trap word at 0x54;
                        // the A207 dispatch block (Current 0x40B6966C) seeds the
                        // resume-pc slot [r28+0x28] with the past-trap PC, so the
                        // host gate can redirect r24 to the staged native
                        // bootstrap (0x1B823) there.
                        CpuWrite16(0x00000054u, 0xA207u);  // A207 trap
                        CpuWrite16(0x00000056u, 0x4E71u);  // nop
                        CpuWrite16(0x00000058u, 0x4E71u);  // nop
                        CpuWrite16(0x0000005Au, 0x4E71u);  // nop
                        CpuWrite32(0x0000005Cu, 0x4E714E71u);
                        // The event-gate words 0x28-0x4E (`move.w 0x42(a0),
                        // 0x16(a0)` + `beq.s $66` branch + event-record deref
                        // at 0x36-0x38 + field stores) can never produce a
                        // genuine event: the seeded [a0+0x44] still derefs
                        // d1==A207 as a low-RAM pointer and faults back to the
                        // A9C9/A920 ratchet BEFORE the tail is reached, and the
                        // `beq.s $66` flag path diverges to the 0x66 panic
                        // (moveq #$63) regardless. Blank the whole conditional
                        // region to nops so control falls unconditionally
                        // through to the tail A207 at 0x54.
                        {
                            UINT32 w;
                            for (w = 0x00000028u; w < 0x00000050u; w += 2) {
                                CpuWrite16(w, 0x4E71u);
                            }
                        }
                        Print(L"  OSINJECT stub-tail 0x50 A003 -> sub.l d0,d0 "
                              L"(0x9040); 0x26/0x52 escapes blanked; event gate "
                              L"0x28-0x4E blanked; 0x54 A207 trap -> gate "
                              L"redirects resume-pc to staged native bootstrap "
                              L"(0x1B823)\n");
                        // The ROM $A9A0 handler (0x40865E40) ends every outcome
                        // path with `movea.l ($698).w,a0; jmp (a0)`. With low-RAM
                        // [0x698]==0 the DR jumps 0x4086604E -> 0x0 and restarts
                        // the injected stub, looping forever. On a real Mac the
                        // 68K loader pre-sets [0x698] to its resume PC before the
                        // trap; seed it to the stub's post-trap address (0xE) so
                        // the handler's terminal jump continues the OS bootstrap.
                        CpuWrite32(0x00000698u, 0x0000000Eu);
                        // The handler also requires selector 'PDEF' ([sp+6],
                        // pushed by our stub's `move.l #'boot',-(sp)` at low-RAM
                        // 0x4) and version < 8 ([sp+4]; stub pushes #1, OK) to
                        // take its real success path (traps A88F/A9C4/A8FD/A99A,
                        // then [0x0A5A] <- [[0x0A50]]). Patch the staged
                        // immediate 'boot' (62 6F 6F 74) to 'PDEF' (50 44 45 46)
                        // so the ROM's own bootstrap work actually runs.
                        CpuWrite32(0x00000004u, 0x50444546u);
                        // Seed the low-RAM 68K trap dispatch table at 0xE00.
                        // The native DR reads the A-trap handler via
                        // `lwzx r24,r6,r7` with r6=[gd+0x7B0]=0xE00 and
                        // r7=4*(trap & 0x3ff): for $A9A0 that is [0xE00+0x680]
                        // = [0x1480]. The table is normally built by the ROM's
                        // own 68K bootstrap before OS handoff (which OSINJECT
                        // bypasses), so mirror the ROM trap table (base =
                        // ROMBase + [ROMBase+0x22], see SheepShaver
                        // find_rom_trap) into low RAM. Entries are stored as
                        // absolute 68K addresses (ROM-relative offset +
                        // 0x40800000) because the DR jumps to the raw value.
                        {
                            UINT32 RomTbl = 0x40800000u + CpuRead32(0x40800022);
                            UINT32 Idx;
                            for (Idx = 0; Idx < 0x500u; Idx++) {
                                UINT32 H = CpuRead32(RomTbl + 4 * Idx);
                                if (H < 0x400000u)
                                    H += 0x40800000u;
                                CpuWrite32(0x00000E00u + 4 * Idx, H);
                            }
                            Print(L"  TRAP-SEED low-RAM 0xE00 <- ROM tbl 0x%08x: "
                                  L"[A9A0@0x1480]=0x%08x [A9C9@0x1524]=0x%08x "
                                  L"[A003@0x1E0C]=0x%08x\n",
                                  RomTbl, CpuRead32(0x00001480),
                                  CpuRead32(0x00001524),
                                  CpuRead32(0x00001E0C));
                        }
                        // The DR dispatches a second trap class through a
                        // SEPARATE low-RAM table. Block 0x40B69660 does
                        // `lwzx r24,r6,r7` with r6=[gd+0x7B4]=0x400 and
                        // r7=4*(trap & 0xff): for $A207 that is
                        // [0x400+0x1C]=[0x41C]. The ROM's own init sets
                        // [gd+0x7B4]=0x400 at 0x40B6DBC0 but the table
                        // contents are normally built by the 68K bootstrap
                        // (which OSINJECT bypasses); mirror the A-handler
                        // into the low-byte slot like the 0xE00 table.
                        // The low-byte table is indexed ONLY by trap & 0xff,
                        // so every 8-bit trap the OS executes needs its
                        // handler here (A025 spin: [0x494]=0 because only
                        // A207/A003 were seeded). Mirror the full ROM table
                        // for indices 0x00..0xFF (classic A0xx-class traps).
                        {
                            UINT32 Lt;
                            for (Lt = 0; Lt < 0x100u; Lt++)
                                CpuWrite32(0x00000400u + 4 * Lt,
                                           CpuRead32(0x00000E00u + 4 * Lt));
                        }
                        CpuWrite32(0x00000400u + 4 * (0x207u & 0xFFu),
                                   CpuRead32(0x00000E00u + 4 * 0x207u));
                        CpuWrite32(0x00000400u + 4 * (0x003u & 0xFFu),
                                   CpuRead32(0x00000E00u + 4 * 0x403u));
                        Print(L"  TRAP-SEED low-RAM 0x400 (8-bit idx): "
                              L"[A207@0x41C]=0x%08x [A003@0x40C]=0x%08x "
                              L"[A025@0x494]=0x%08x "
                              L"gd[0xB7B4 base]=0x%08x\n",
                              CpuRead32(0x0000041C),
                              CpuRead32(0x0000040C),
                              CpuRead32(0x00000494),
                              CpuRead32(0x0000B7B4u));
                        // The 0x81E2 JST stub family (e.g. A207 handler
                        // 0x4087BAA0 -> jsr 0x4087C902: `81E2 2054 0064`)
                        // dispatches handler = M32([0x2054] + d16). The
                        // offsets ARE 4*(trap&0x3ff), exactly like the native
                        // A-trap path, so the correct [0x2054] is the low-RAM
                        // trap dispatch mirror (0xE00) seeded above: disp 0x64
                        // -> mirror[0x19]=0x4082D3CE.  The ROM's own 68K
                        // bootstrap would set this pre-handoff; OSINJECT
                        // skips it, leaving the stub to deref the stale
                        // 0x40800000 (=ROM base) -> M32(0x40800064)=0x79EC0000
                        // garbage and derailing the DR.
                                                CpuWrite32(0x00002054u, 0x00000E00u);
                        Print(L"  TRAP-SEED [0x2054]=0x00000E00 (0x81E2 JST "
                              L"stub base) -> [0xE64]=0x%08x [0xE68]=0x%08x "
                              L"[0xE6C]=0x%08x [0xE70]=0x%08x\n",
                              CpuRead32(0x00000E64u),
                              CpuRead32(0x00000E68u),
                              CpuRead32(0x00000E6Cu),
                              CpuRead32(0x00000E70u));
                        // Stage the PPC-native OS bootstrap at low-RAM 0x1B400
                        // by mirroring the bytes already staged in the guest
                        // native image at SysBase+0x1B400. Without this the
                        // OSINLOW event path reaches its terminal
                        // `movea.l $2ae.w,a0; jmp $a(a0)` (0x1B412+0xA ==
                        // 0x1B41C) and finds the low-RAM entry empty, so the
                        // 68K->PPC bootstrap handoff cannot start. OSINJECT is
                        // the single natural point to do the mirror: it built
                        // the stub at low-RAM 0x0 from SysBase+0x200 and sealed
                        // the trap pointers into the low-RAM trap table.
                        {
                            UINT32 Ns;
                            UINT32 NsSrc = 0x1B400u;
                            // Mirror the native bootstrap image flat
                            // (fork offset X -> low-RAM X): the 0x1B820
                            // bootstrap `b 0x4618C` (targets within the fork
                            // at 0x4618C, verified PPC code) far exceeds the
                            // old 0x800-byte (0x1B400..0x1BC00) stage, which
                            // only covered disk [0x2AE]=0x1B819 -> 0x1B823.
                            // Widen to 0x1B400..0x96000: past 0x4618C and the
                            // descriptor-call block through 0x46700, and up to
                            // the TOC-relative descriptor table that the stub
                            // block indexes (base 0x945F8, slots through
                            // 0x95820 = 0x945F8 + max imm 0x1220 + 8).
                            for (Ns = 0; Ns < 0x7AC00u; Ns += 4) {
                                CpuWrite32(0x0001B400u + Ns,
                                           NatCfmForkRead32(NsSrc + Ns));
                            }
                            Print(L"  STAGE-NATIVE low-RAM 0x1B400 <- SysBase+"
                                  L"0x1B400 (%u bytes, through 0x96000; covers "
                                  L"0x4618C branch target + descriptor table "
                                  L"0x945F8..0x95820)\n",
                                  0x7AC00u);
                            Print(L"    [0x1B400]=0x%08x [0x1B404]=0x%08x "
                                  L"[0x1B408]=0x%08x [0x1B40C]=0x%08x\n"
                                  L"    [0x1B410]=0x%08x [0x1B414]=0x%08x "
                                  L"[0x1B418]=0x%08x [0x1B41C]=0x%08x\n"
                                  L"    [0x1B420]=0x%08x [0x1B424]=0x%08x "
                                  L"[0x1B428]=0x%08x [0x1B42C]=0x%08x\n"
                                  L"    [0x4618C]=0x%08x [0x46190]=0x%08x "
                                  L"[0x46194]=0x%08x [0x46198]=0x%08x\n",
                                  CpuRead32(0x0001B400u),
                                  CpuRead32(0x0001B404u),
                                  CpuRead32(0x0001B408u),
                                  CpuRead32(0x0001B40Cu),
                                  CpuRead32(0x0001B410u),
                                  CpuRead32(0x0001B414u),
                                  CpuRead32(0x0001B418u),
                                  CpuRead32(0x0001B41Cu),
                                  CpuRead32(0x0001B420u),
                                  CpuRead32(0x0001B424u),
                                  CpuRead32(0x0001B428u),
                                  CpuRead32(0x0001B42Cu),
CpuRead32(0x0004618Cu),
                                    CpuRead32(0x00046190u),
                                    CpuRead32(0x00046194u),
                                    CpuRead32(0x00046198u));
#if PPC_DR_FULL_DUMPS
                            // bisect probe: does the STAGE loop itself restore
                            // the trap-name string table into 0x0..0x1400?
                            Print(L"  OSINJ-BISECT after-STAGE [0x0]=0x%08x "
                                  L"[0xE64]=0x%08x [0xE94]=0x%08x "
                                  L"[0x1480]=0x%08x [0x2010]=0x%08x\n",
                                  CpuRead32(0x00000000u),
                                  CpuRead32(0x00000E64u),
                                  CpuRead32(0x00000E94u),
                                  CpuRead32(0x00001480u),
                                  CpuRead32(0x00002010u));
#endif
                        }
                        // The A025 fix let the ROM's OWN PDEF bootstrap run to
                        // completion (PATH 2), which terminates with a `jmp (a0)`
                        // into the fork's diag region at 0x100000+ (0x0010FFF7 in
                        // the WILDTRAP capture). NATIVE-HANDOFF below mirrors
                        // 0x96000..0x2A2B0A, but only on PATH 1 (tail-A207 steer).
                        // Mirror it unconditionally here so PATH 2's terminal jump
                        // lands on the diag code instead of zeros.
                        {
                            UINT32 Fk;
                            // Root-cause note: with SDR1==0 the PTEG base
                            // degenerates to (Hash&0x3FF)<<6, so the low-RAM
                            // trap-name string table was being walked as fake
                            // PTE entries; accidental matches translated the
                            // FORK reads/writes to spuriously-scattered Pa and
                            // re-scattered the string-table content. The
                            // SDR1==0 guard in PpcTranslateEffective now keeps
                            // these accesses flat automatically.
                            for (Fk = 0x00096000u; Fk < 0x002A2B0Au; Fk += 4) {
                                CpuWrite32(Fk, NatCfmForkRead32(Fk));
                            }
                            Print(L"  FORK-MIRROR low-RAM 0x96000..0x2A2B0A <- "
                                  L"guest (unconditional; PATH2 terminal jump): "
                                  L"[0x100000]=0x%08x [0x100004]=0x%08x "
                                  L"[0x10FFF0]=0x%08x\n",
CpuRead32(0x00100000u),
                                   CpuRead32(0x00100004u),
                                   CpuRead32(0x0010FFF0u));
#if PPC_DR_FULL_DUMPS
                            // bisect probe: does the FORK-MIRROR loop itself
                            // restore the trap-name string table into low RAM?
                            Print(L"  OSINJ-BISECT after-FORK [0x0]=0x%08x "
                                  L"[0xE64]=0x%08x [0xE94]=0x%08x "
                                  L"[0x1480]=0x%08x [0x2010]=0x%08x\n",
                                  CpuRead32(0x00000000u),
                                  CpuRead32(0x00000E64u),
                                  CpuRead32(0x00000E94u),
                                  CpuRead32(0x00001480u),
                                  CpuRead32(0x00002010u));
#endif
                        }
                        // DIAG: dump the fork's native forwarder (0x3873C) and
                        // its second descriptor target (0x2AB00) so the bit-loop
                        // semantics can be reconstructed on the host.
                        {
#if PPC_DR_FULL_DUMPS
                            UINT32 A;
                            for (A = 0x0003873Cu; A < 0x00038998u; A += 16)
                                Print(L"  FORKCODE[%08x] %08x %08x %08x %08x\n",
                                      A, CpuRead32(A), CpuRead32(A + 4),
                                      CpuRead32(A + 8), CpuRead32(A + 12));
                            for (A = 0x0002AB00u; A < 0x0002AC40u; A += 16)
                                Print(L"  FORKCODE[%08x] %08x %08x %08x %08x\n",
                                      A, CpuRead32(A), CpuRead32(A + 4),
                                      CpuRead32(A + 8), CpuRead32(A + 12));
#endif
                        }
                        // EXPERIMENT (reversible): the ROM A207 handler
                        // 0x4087BAA0 ends with `move.l #$aa55aa55,d0; rts`
                        // (0x4087BAEE: 203C AA55 AA55), so the OSINLOW stub's
                        // `bne 0x5C` after A207 is ALWAYS taken and the loader
                        // idle-loops forever (EVTQ empty, [a0+0x42]=0, per the
                        // A207CAP capture). A207 never returns 0 no matter what
                        // is queued. Patch the 6-byte tail verb to
                        // `sub.l d0,d0; rts; nop; nop` so A207 returns D0=0 and
                        // the stub reaches the 0x28 gate. Coupled with the arm-
                        // site prefill of [frame+0x42]=1 (below), the stub's
                        // event path + A003 + [0x2AE] jump will actually run.
                        if (g_DrA207Steer != 0) {
                            CpuWrite32(0x4087BAEEu, 0x4E404E75u);
                            CpuWrite32(0x4087BAF2u, 0x4E714E71u);
                            Print(L"  A207STEER patched 0x4087BAEE -> "
                                  L"sub.l d0,d0; rts (D0=0)\n");
                        }
                        // DIAG: the 0x81E2 JST stub family reads the trap
                        // handler table pointer from low-RAM base slots
                        // (0x2010/0x2054/0x2064/...). Dump every base slot,
                        // the RomTbl entries the stub offsets (0x64-0x70)
                        // would hit, and the current mirror contents so the
                        // correct [0x2054] value can be derived.
                        {
                            UINT32 Rtbl = 0x40800000u +
                                          CpuRead32(0x40800022);
                            Print(L"  DRSEED-DIAG RomTbl=0x%08x\n", Rtbl);
#if PPC_DR_FULL_DUMPS
                            UINT32 Slot, RtE;
                            for (Slot = 0x00002010u; Slot <= 0x00002090u;
                                 Slot += 4) {
                                Print(L"  DRSEED-DIAG [0x%04x]=0x%08x\n",
                                      Slot, CpuRead32(Slot));
                            }
                            for (RtE = 0x19u; RtE <= 0x1Du; RtE++) {
                                Print(L"  DRSEED-DIAG RomTbl[0x%02x]=0x%08x "
                                      L"mirror[0x%02x]=0x%08x\n",
                                      RtE, CpuRead32(Rtbl + 4 * RtE),
                                      RtE, CpuRead32(0x00000E00u + 4 * RtE));
                            }
                            Print(L"  DRSEED-DIAG RomTbl[0x1a0]=0x%08x "
                                  L"[0x40800064]=0x%08x [0x40800070]=0x%08x\n",
                                  CpuRead32(Rtbl + 4 * 0x1A0u),
                                  CpuRead32(0x00000064u | 0x40800000u),
                                  CpuRead32(0x00000070u | 0x40800000u));
#endif
                        }
                        // The DR cannot service 68K A-traps in the injected
                        // low-RAM stub: its trap dispatch re-reads the resume-pc
                        // slot [r28+0x28], and with r28 pinned to the ROM
                        // handoff block (0x4080AABC) that slot is read-only ROM
                        // data (0x2649D7EB) -> the 68K is marched to garbage.
                        // NOTE: r28 is pinned to 0x4080AABC only during this
                        // handoff; keep the native DR path and observe. If the
                        // A-trap dispatch still reads a ROM slot, the SheepShaver
                        // answer is patching the trap table / EMUL_OP dispatch,
                        // NOT diverting to a hand-rolled 68K interpreter.
                        DrC68kTrapRequest = 1;
#if PPC_DR_FULL_DUMPS
                        {
                            // Decide conclusively whether the OSINJECT writes
                            // landed: compare (a) the MMU-path read (DR=1, may
                            // translate to a different physical page), (b) the
                            // RAW physical read at the same EA, and (c) the
                            // translate result. If the MMU-path read differs
                            // from the raw physical read, translation is
                            // redirecting the late dumps to another page
                            // (e.g. the ROM trap-name table) and the writes did
                            // land at physical low RAM after all.
                            static const UINT32 Oa[8] = { 0x00000000u, 0x00000004u,
                                                         0x00000050u, 0x000002AEu,
                                                         0x00000698u, 0x0000E00u,
                                                         0x0001B400u, 0x00100000u };
                            UINTN Ok;
                            UINT32 OPa = 0;
                            BOOLEAN OTr = FALSE;
                            Print(L"  OSINJ-MMU SDR1=0x%08x MSR=0x%08x "
                                  L"(DR=%d IR=%d)\n",
                                  g_PpcContext.Sdr1, g_PpcContext.Msr,
                                  !!(g_PpcContext.Msr & PPC_MSR_DR),
                                  !!(g_PpcContext.Msr & PPC_MSR_IR));
                            for (Ok = 0; Ok < 8; Ok++) {
                                OTr = PpcTranslateEffective(Oa[Ok], FALSE, &OPa);
                                Print(L"  OSINJ-MMU ea=0x%08x mmu=0x%08x "
                                      L"raw=0x%08x tr=%d pa=0x%08x\n",
                                      Oa[Ok], CpuRead32(Oa[Ok]),
                                      PpcReadPhys32(Oa[Ok]),
                                      OTr, OTr ? OPa : 0xDEADBEEF);
                            }
                            {
                                UINTN Oi;
                                Print(L"  OSINJ-REGIONS (%u slots):\n",
                                      PPC_MAX_GUEST_REGIONS);
                                for (Oi = 0; Oi < PPC_MAX_GUEST_REGIONS; Oi++) {
                                    if (!g_GuestRegions[Oi].Active) {
                                        continue;
                                    }
                                    Print(L"  OSINJ-REG %u host=0x%x guest=0x%x "
                                          L"size=0x%x ro=%d\n",
                                          Oi, (UINT32)(UINTN)g_GuestRegions[Oi].HostBase,
                                          g_GuestRegions[Oi].GuestBase,
                                          g_GuestRegions[Oi].Size,
                                          g_GuestRegions[Oi].ReadOnly);
                                }
                            }
                        }
#endif
                        Print(L"  OSINJECT stub from guest 0x%x+0x200 -> low-RAM 0x0 "
                              L"(0xA0 bytes); word0=%08x 0x2AE ptr=0x%08x "
                              L"0x698 resume=0x%08x sel=0x%08x "
                              L"(native-DR phase marker)\n",
                              SysBase, StubWord0, CpuRead32(0x000002AE),
                              CpuRead32(0x00000698), CpuRead32(0x00000004));;
                        {
                            // Dump the low-RAM 68K OS-boot world at the exact
                            // handoff: 0x0..0x100 (the injected stub + vectors)
                            // and 0xA000..0xB000 (KDP/DR-emulator + relocated
                            // boot area that the 68K then marches through).
#if PPC_DR_FULL_DUMPS
                            UINT32 A;
                            for (A = 0x00000000u; A < 0x00000100u; A += 16) {
                                Print(L"  OSINLOW[0x%04x] %08x %08x %08x %08x\n",
                                      A, CpuRead32(A), CpuRead32(A + 4),
                                      CpuRead32(A + 8), CpuRead32(A + 12));
                            }
                            for (A = 0x0000A000u; A < 0x0000B000u; A += 16) {
                                Print(L"  OSINLOW[0x%04x] %08x %08x %08x %08x\n",
                                      A, CpuRead32(A), CpuRead32(A + 4),
                                      CpuRead32(A + 8), CpuRead32(A + 12));
                            }
#endif
                        }
                        // DIAG: does the staged System data fork actually carry
                        // the OS bootstrap that low-RAM [0x2AE] (0x1B412) points
                        // at? The OSINJECT copy only stages the 0xA0-byte stub +
                        // [0x2AE] + trap tables; the [0x2AE]+0xA jump needs real
                        // code at file offset 0x1B412. Dump the source region
                        // (read-only) so we know whether restaging it into low
                        // RAM is viable.
                        {
                            Print(L"  OSSTAGE-DIAG SysBase=0x%08x stub0=0x%08x "
                                  L"[0x2AE]=0x%08x\n",
                                  SysBase, StubWord0, CpuRead32(0x000002AE));
#if PPC_DR_FULL_DUMPS
                            UINT32 A;
                            for (A = 0x00000000u; A < 0x00000100u; A += 4) {
                                Print(L"  OSSTAGE-DIAG src+0x%04x=0x%08x\n",
                                      A, CpuRead32(SysBase + A));
                            }
                            for (A = 0x00001B000u; A < 0x00001B080u; A += 4) {
                                Print(L"  OSSTAGE-DIAG src+0x%05x=0x%08x\n",
                                      A, CpuRead32(SysBase + A));
                            }
                            for (A = 0x00001B400u; A < 0x00001B480u; A += 4) {
                                Print(L"  OSSTAGE-DIAG src+0x%05x=0x%08x\n",
                                      A, CpuRead32(SysBase + A));
                            }
#endif
                        }
                    } else {
                        Print(L"  OSINJECT SKIP: staged OS runtime empty at 0x%08x "
                              L"(word0=%08x)\n", SysBase, StubWord0);
                    }
                }
            }
        }
        // DR service 0x116 (called at 0x4080AA36 `dc.w 0x60ff; dc.w 0x116`,
        // return address a6 = 0x4080AA3C, 68K a6 = r22, D0 = r8): the caller
        // tests D0 bit0 (`btst.b #0,d0`) and, when SET, relocates its image to
        // low RAM and `jmp (pc,d3.l)`s into the 0xAA5A mirror -- which our boot
        // never stages, so the 68K marches through zeros.  Force bit0 CLEAR so
        // the driver keeps executing out of ROM (0x4080AA5C onward).
        if (g_DrRelocGate == 0 && g_DrYieldSeen &&
            (g_PpcContext.Gpr[22] == 0x4080AA3Cu ||
             g_PpcContext.Gpr[24] == 0x4080AA3Cu ||
             g_PpcContext.Gpr[24] == 0x4080AA3Eu)) {
            g_DrRelocGate = 1;
            g_PpcContext.Gpr[8] &= ~1u;
            Print(L"  DRSRV116-GATE r24(68Kpc)=0x%08x a6=0x%08x: cleared D0 "
                  L"bit0 (skip low-RAM relocation)\n",
                  g_PpcContext.Gpr[24], g_PpcContext.Gpr[22]);
        }
        if (Dr68KLowProbed == 0 && g_DrYieldSeen && g_DrBootPcSeeded &&
            (Current >= 0x40B60000 && Current < 0x40B82000)) {
            UINT32 Pc24 = g_PpcContext.Gpr[24];
            static UINT32 PcRing[16];
            static UINT32 PcRingN = 0;
            PcRing[PcRingN++ & 15] = Pc24;
            if (Dr68KLast >= 0x40800000 && Pc24 < 0x40000000) {
                UINTN I;
                Dr68KLowProbed = 1;
                for (I = 0; I < 16; I++) {
                    UINT32 Rv = PcRing[(PcRingN + I) & 15];
                    if (Rv != 0)
                        Print(L"  PRELOW[-%02u] 68Kpc=0x%08x\n", 16 - I, Rv);
                }
                Print(L"  DR68K-LOW[1] exec=%u PPC=0x%08x r24(68Kpc)=0x%08x r27=0x%04x "
                      L"r23=0x%08x r29=0x%08x r31=0x%08x r1=0x%08x LR=0x%08x CTR=0x%08x\n",
                      Executed, Current, Pc24, g_PpcContext.Gpr[27] & 0xFFFF,
                      g_PpcContext.Gpr[23], g_PpcContext.Gpr[29],
                      g_PpcContext.Gpr[31], g_PpcContext.Gpr[1],
                      g_PpcContext.Lr, g_PpcContext.Ctr);
#if PPC_DR_FULL_DUMPS
                UINTN A;
                for (A = 0x0000A000u; A < 0x0000AC00u; A += 16) {
                    Print(L"  LOWA[0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
                for (A = 0x00000000u; A < 0x00002000u; A += 16) {
                    Print(L"  LOW[0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
#endif
                Print(L"  DR68K-LOW: continuing (break removed)\n");
            }
            Dr68KLast = Pc24;
        }
        // Post-low-entry state: log the 68K PC/PPC spread every ~500K instructions
        // once we have entered low memory and passed the initial boot, to see
        // whether the DR lands in real low-RAM bootstrap code or a degenerate
        // pattern loop, without breaking the run.
        // Single-shot low-RAM "march" probe: after the DR enters low memory it
        // steps linearly through 0xE90..0xFCA executing zero words, then reads a
        // real word at 0xFC8 and jumps to a garbage target (0x0038155B), ending
        // parked at low-RAM 0xAAD2 while the host PPC falls into ROM "kckc"
        // data at 0x40AFE4E0. Capture the full register set and the low-RAM
        // bytes the first time r24 lands in that march region so we can see what
        // the boot copy intended to place there and what register drives the jump.
        if (DrLowMarchProbed == 0 && g_DrYieldSeen && g_DrBootPcSeeded) {
            UINT32 Pc24 = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
            if ((Pc24 >= 0x00000E80 && Pc24 < 0x00000FD0) ||
                (Pc24 >= 0x0000AAC0 && Pc24 < 0x0000AB00)) {
                DrLowMarchProbed = 1;
                Print(L"  LOWMARCH r24=0x%08x PPC=0x%08x r27=%04x exec=%u\n",
                      Pc24, Current, g_PpcContext.Gpr[27] & 0xFFFF, Executed);
                Print(L"  LOWMARCH r23=%08x r28=%08x r29=%08x r30=%08x r31=%08x\n",
                      g_PpcContext.Gpr[23] & 0xFFFFFFFF, g_PpcContext.Gpr[28] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[29] & 0xFFFFFFFF, g_PpcContext.Gpr[30] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[31] & 0xFFFFFFFF);
                Print(L"  LOWMARCH r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x "
                      L"r6=%08x r7=%08x\n",
                      g_PpcContext.Gpr[0] & 0xFFFFFFFF, g_PpcContext.Gpr[1] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[2] & 0xFFFFFFFF, g_PpcContext.Gpr[3] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[4] & 0xFFFFFFFF, g_PpcContext.Gpr[5] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[6] & 0xFFFFFFFF, g_PpcContext.Gpr[7] & 0xFFFFFFFF);
                Print(L"  LOWMARCH r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x "
                      L"r13=%08x r14=%08x r15=%08x\n",
                      g_PpcContext.Gpr[8] & 0xFFFFFFFF, g_PpcContext.Gpr[9] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[10] & 0xFFFFFFFF, g_PpcContext.Gpr[11] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[12] & 0xFFFFFFFF, g_PpcContext.Gpr[13] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[14] & 0xFFFFFFFF, g_PpcContext.Gpr[15] & 0xFFFFFFFF);
                Print(L"  LOWMARCH r16=%08x r17=%08x r18=%08x r19=%08x r20=%08x "
                      L"r21=%08x r22=%08x r25=%08x r26=%08x\n",
                      g_PpcContext.Gpr[16] & 0xFFFFFFFF, g_PpcContext.Gpr[17] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[18] & 0xFFFFFFFF, g_PpcContext.Gpr[19] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[20] & 0xFFFFFFFF, g_PpcContext.Gpr[21] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[22] & 0xFFFFFFFF, g_PpcContext.Gpr[25] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[26] & 0xFFFFFFFF);
#if PPC_DR_FULL_DUMPS
                UINT32 A;
                for (A = 0x00000E80u; A < 0x00001000u; A += 16) {
                    Print(L"  LOWMAR  [%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
                for (A = 0x00000020u; A < 0x00000100u; A += 16) {
                    Print(L"  LOWMAR0 [%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
                for (A = 0x0000AA80u; A < 0x0000AB00u; A += 16) {
                    Print(L"  LOWMAR2 [%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
                // ROM dump: the 0x4080AFBE 68K boot routine that walks the
                // descriptor table and the 0x4080E1xx descriptor/blob region
                // it jumps into (to find the intended low-RAM 0x112 glue).
                for (A = 0x4080AF60u; A < 0x4080B040u; A += 16) {
                    Print(L"  ROMBOOT [%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
                for (A = 0x4080E000u; A < 0x4080E300u; A += 16) {
                    Print(L"  ROMDESC [%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
#endif
            }
        }
        // Post-inject 68K boot-step trace: from the OS-handoff `jmp (a4)` (68K
        // PC r24=0x4080AAAC -> low RAM 0x0) capture every DISTINCT 68K PC the
        // DR executes under the running stub - the injected low-RAM boot stub,
        // ROM trap handlers (0x4080xxxx), and the degenerate zero-march - so we
        // can see exactly which path the stalled 'boot'/'boot-continuation'
        // takes and where it bails into the march (vs. reading a device/volume).
        // Only unique PC transitions are recorded, so a tight inner loop inside
        // one ROM handler adds a single entry instead of flooding the log.
        if (g_DrYieldSeen && DrHandoffJmpProbed &&
            BootStepDumpDone == 0 && BootStepIdx < 1024u) {
            static UINT32 BootLastPc = 0xFFFFFFFFu;
            UINT32 Pc24 = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
            if (Pc24 != BootLastPc) {
                BootLastPc = Pc24;
                BootStepPc[BootStepIdx] = Pc24;
                BootStepOp[BootStepIdx] = g_PpcContext.Gpr[27] & 0xFFFF;
                BootStepPpc[BootStepIdx] = Current;
                BootStepIdx++;
            }
            // WALKBUG-FIX (inline at proven-executing recorder): the walk
            // hitting the DR dispatch header with a transfer-page code word in
            // r24 must be repaired HERE even if the earlier fork-done block is
            // bypassed. One-shot.
            if (g_DrForkSlotFixed == 0 &&
                Current >= 0x40B67C60u && Current < 0x40B67C80u &&
                Pc24 >= 0x7D400000u && Pc24 < 0x7D500000u) {
                g_DrForkSlotFixed = 1;
                UINT32 Rpc = 0x56u;
                g_PpcContext.Gpr[24] = Rpc;
                g_PpcContext.Gpr[27] = (UINT64)(CpuRead16(Rpc) & 0xFFFF);
                Print(L"  WALKBUG-FIX r24=0x%08x (slot-walk 0x%08x) at PPC=0x%08x "
                      L"exec=%u op=0x%04x\n",
                      Rpc, Pc24, Current, (UINT32)Executed,
                      (CpuRead16(Rpc) & 0xFFFF));
            }
        }
        if (g_DrYieldSeen && BootStepDumpDone == 0 &&
            (BootStepIdx >= 1024u || (DrLowMarchProbed && BootStepIdx > 0))) {
            UINTN S;
            BootStepDumpDone = 1;
            Print(L"  BOOTSTEP->march: %u distinct 68K PCs after OS handoff:\n",
                  BootStepIdx);
            for (S = 0; S < BootStepIdx; S++) {
                Print(L"  BOOTSTEP[%04u] r24(68Kpc)=0x%08x op=0x%04x "
                      L"PPC=0x%08x\n",
                      S, BootStepPc[S], BootStepOp[S], BootStepPpc[S]);
            }
        }
        // 68K A-line trap call tracer: capture every DISTINCT A-line 68K
        // instruction (opcode & 0xF000 == 0xA000) the DR actually executes
        // in the ROM boot region before the OS handoff. This tells us which
        // traps (and with what D0/A0 args) the genuine boot calls to reach
        // its boot volume -- the exact contract the EMUL_OP/virtual-disk
        // layer must satisfy for the ROM to do HFS handling itself.
        if (g_DrYieldSeen && TrapTraceDumpDone == 0 && TrapTraceIdx < 256u) {
            static UINT32 TrapTraceLastPc = 0xFFFFFFFFu;
            UINT32 Pc24 = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
            UINT32 Op16 = g_PpcContext.Gpr[27] & 0xFFFF;
            if (Pc24 != TrapTraceLastPc &&
                Pc24 >= 0x40800000u && Pc24 < 0x40840000u &&
                (Op16 & 0xF000u) == 0xA000u) {
                TrapTraceLastPc = Pc24;
                TrapTracePc[TrapTraceIdx] = Pc24;
                TrapTraceOp[TrapTraceIdx] = Op16;
                TrapTraceD0[TrapTraceIdx] = g_PpcContext.Gpr[8] & 0xFFFFFFFF;
                TrapTraceA0[TrapTraceIdx] = g_PpcContext.Gpr[16] & 0xFFFFFFFF;
                TrapTracePpc[TrapTraceIdx] = Current;
                if ((Pc24 == 0x4080AD50u || (TrapTraceIdx == 1 && TrapTraceDumpedApex == 0)) &&
                    TrapTraceDumpedApex == 0) {
                    TrapTraceDumpedApex = 1;
                    Print(L"  APEX r1=0x%08x r16=0x%08x r17=0x%08x r18=0x%08x r19=0x%08x "
                          L"r20=0x%08x r21=0x%08x r22=0x%08x r23=0x%08x\n",
                          g_PpcContext.Gpr[1], g_PpcContext.Gpr[16],
                          g_PpcContext.Gpr[17], g_PpcContext.Gpr[18],
                          g_PpcContext.Gpr[19], g_PpcContext.Gpr[20],
                          g_PpcContext.Gpr[21], g_PpcContext.Gpr[22],
                          g_PpcContext.Gpr[23]);
                    Print(L"  APEX r24=0x%08x r25=0x%08x r26=0x%08x r28=0x%08x r29=0x%08x "
                          L"r30=0x%08x r31=0x%08x LR=0x%08x CTR=0x%08x\n",
                          g_PpcContext.Gpr[24], g_PpcContext.Gpr[25],
                          g_PpcContext.Gpr[26], g_PpcContext.Gpr[28],
                          g_PpcContext.Gpr[29], g_PpcContext.Gpr[30],
                          g_PpcContext.Gpr[31], g_PpcContext.Lr, g_PpcContext.Ctr);
                    Print(L"  APEX MSR=0x%08x SRR0=0x%08x SRR1=0x%08x SPRG0=0x%08x "
                          L"SPRG1=0x%08x SPRG2=0x%08x SPRG3=0x%08x\n",
                          g_PpcContext.Msr, g_PpcContext.Srr0, g_PpcContext.Srr1,
                          g_PpcContext.Spr[272], g_PpcContext.Spr[273],
                          g_PpcContext.Spr[274], g_PpcContext.Spr[275]);
                    {
                        UINT32 A;
                        Print(L"  APEX vec0x30=0x%08x vec0x28=0x%08x vec0x2C=0x%08x "
                              L"vec0x34=0x%08x vec0x70=0x%08x\n",
                              CpuRead32(0x00000030), CpuRead32(0x00000028),
                              CpuRead32(0x0000002C), CpuRead32(0x00000034),
                              CpuRead32(0x00000070));
                        for (A = 0x000002E0u; A < 0x00000300u; A += 16) {
                            Print(L"  APEX LOW[0x%04x] %08x %08x %08x %08x\n",
                                  A, CpuRead32(A), CpuRead32(A + 4),
                                  CpuRead32(A + 8), CpuRead32(A + 12));
                        }
                        for (A = 0x0000FB80u; A < 0x0000FBA0u; A += 16) {
                            Print(L"  APEX LOW[0x%04x] %08x %08x %08x %08x\n",
                                  A, CpuRead32(A), CpuRead32(A + 4),
                                  CpuRead32(A + 8), CpuRead32(A + 12));
                        }
                    }
                }
                TrapTraceIdx++;
            }
        }
        if (TrapTraceDumpDone == 0 &&
            (TrapTraceIdx >= 256u ||
             ((DrHandoffJmpProbed || DrLowMarchProbed) && TrapTraceIdx > 0))) {
            UINTN T;
            TrapTraceDumpDone = 1;
            Print(L"  TRAPTR->handoff: %u distinct A-line traps in ROM boot "
                  L"(D0=r8 A0=r16):\n", TrapTraceIdx);
            for (T = 0; T < TrapTraceIdx; T++) {
                Print(L"  TRAPTR[%03u] r24=0x%08x op=0x%04x sel=0x%02x "
                      L"D0=0x%08x A0=0x%08x PPC=0x%08x\n",
                      T, TrapTracePc[T], TrapTraceOp[T],
                      (TrapTraceOp[T] >> 8) & 0xFF,
                      TrapTraceD0[T], TrapTraceA0[T], TrapTracePpc[T]);
            }
        }
        // Reset-vector entry probe: if the guest PPC ever jumps to the Mach
        // reset vector (0xFFF00100) or the ROM reset entry in the middle of
        // the run, that is the smoking gun for a guest-requested platform
        // reset (the interpreter otherwise never leaves the ROM program).
        if (g_PpcContext.Pc == 0xFFF00100u ||
            (g_PpcContext.Pc >= 0xFFF00000u && g_PpcContext.Pc < 0xFFF01000u)) {
            Print(L"  RESETVEC-ENTRY PC=0x%08x exec=%u SRR0=0x%08x SRR1=0x%08x "
                  L"r1=0x%08x r24=0x%08x r27=0x%04x MSR=0x%08x\n",
                  (UINT32)g_PpcContext.Pc, Executed, g_PpcContext.Srr0,
                  g_PpcContext.Srr1, g_PpcContext.Gpr[1],
                  g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[27] & 0xFFFF, g_PpcContext.Msr);
        }
        // A-line exec trace: once the first A-line trap has been dumped, print
        // the next instructions verbatim so the DR's real trap-dispatch stream
        // (and whatever ends it) is visible in the log.
        if (g_DrYieldSeen) {
            static UINT32 AtraceOn = 0, AtraceN = 0;
            if (AtraceOn == 0 && TrapTraceDumpDone && TrapTraceIdx > 0) {
                UINT32 Pc24 = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
                if (Pc24 >= 0x40800000u && Pc24 < 0x40840000u)
                    AtraceOn = 1;
            }
            if (AtraceOn && AtraceN < 800) {
                Print(L"  ATRACE[%03u] ppc=0x%08x r24=0x%08x op=0x%04x "
                      L"r28=0x%08x r29=0x%08x r31=0x%08x LR=0x%08x\n",
                      AtraceN, (UINT32)Current,
                      g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[27] & 0xFFFF,
                      g_PpcContext.Gpr[28], g_PpcContext.Gpr[29],
                      g_PpcContext.Gpr[31], g_PpcContext.Lr);
                AtraceN++;
            }
        }
        // Single-shot base-drift probe: catch the FIRST moment the DR's memory
        // base (r28, should be low RAM 0xB000) or dispatch-table base (r29,
        // should be 0x40B8xxxx) drifts off, and report the exact PPC instruction
        // (Current), 68K PC (r24) and opcode (r27). Correlates the jump into the
        // kckc-fill ROM data region (GUEST STOP at 0x40AFFEF4) with its cause.
        if (DrBaseDrift == 0 && g_DrYieldSeen &&
            (g_PpcContext.Gpr[28] & 0xFF000000u) == 0x40000000u) {
            DrBaseDrift = 1;
            Print(L"  BDRIFT r28=%08x r29=%08x r30=%08x r31=%08x "
                  L"PPC=0x%08x r24(68Kpc)=0x%08x r27=%04x r1=0x%08x LR=0x%08x CTR=0x%08x\n",
                  g_PpcContext.Gpr[28] & 0xFFFFFFFF, g_PpcContext.Gpr[29] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[30] & 0xFFFFFFFF, g_PpcContext.Gpr[31] & 0xFFFFFFFF,
                  Current, g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[27] & 0xFFFF, g_PpcContext.Gpr[1] & 0xFFFFFFFF,
                  g_PpcContext.Lr, g_PpcContext.Ctr);
            Print(L"  BDRIFT w[r28]=0x%08x w[r28+4]=0x%08x w[r28-4]=0x%08x "
                  L"68Kword@r24(ifROM)=0x%04x\n",
                  CpuRead32(g_PpcContext.Gpr[28] & 0xFFFFFFFF),
                  CpuRead32((g_PpcContext.Gpr[28] & 0xFFFFFFFF) + 4),
                  CpuRead32((g_PpcContext.Gpr[28] & 0xFFFFFFFF) - 4),
                  (g_PpcContext.Gpr[24] >= 0x40800000u && g_PpcContext.Gpr[24] < 0x40840000u)
                      ? CpuRead16(g_PpcContext.Gpr[24]) : 0xFFFF);
        }
        // IRP/HWInfo ('Hnfo') handoff gate. The New World 68K boot continuation
        // reads the IRP info-record pointer from KernelData-adjacent slot
        // 0x68FFEFD0 and validates `'Hnfo'` at [slot+0x70] (guest 0x4080AFB4
        // `move.l ([$68ffefd0],$70),d0` / 0x4080AFBE `cmpi.l #'Hnfo',d0`), then
        // tests [slot+0x76] and forces Z (cmp d0,d0) so the boot proceeds down
        // the healthy "HWInfo present" path. Real hardware builds this record
        // (the Open Firmware trampoline / InfoRecords.a NKHWInfo at IRP+0xF70)
        // before the nanokernel runs; the faithful-boot ROM path we run has no
        // trampoline, so the original SheepShaver-style NOP patch was retired
        // and the record must be supplied by the emulator. The old C-68K
        // interpreter built it lazily at 0x4080AA10 (m68k.c); the PPC-native DR
        // path never runs that code, so seed lazily here when the DR first
        // approaches the gate (68K PC in the boot-continuation/table region),
        // idempotently preserving any record the NK itself produced.
        {
            UINT32 Pc24 = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
            // Seed whenever the slot is empty OR the existing record lacks the
            // 'Hnfo' signature at [P+0x70]. The nanokernel may pre-build a bare
            // IRP (slot -> a RAM record like 0x28000000) without the signature
            // the ROM's gate at 0x4080AFB4 validates, so we must override it
            // with a valid record; a genuinely valid record is left untouched.
            UINT32 SlotHasValid  = 0;
            UINT32 SlotPv        = CpuRead32(0x68FFEFD0u);
            if (SlotPv != 0 && CpuRead32(SlotPv + 0x70) == 0x486E666Fu) {
                SlotHasValid = 1;
            }
            if (!DrHnfoSeeded &&
                (Pc24 >= 0x4080A000u && Pc24 < 0x4080C000u) &&
                !SlotHasValid) {
                // Layout mirrors the proven m68k.c fabrication (info block +
                // callback stub + control block) in NK-system-area scratch that
                // the ROM never touches: [0x68FFEFD0] -> P, [P+8] -> Qbuf,
                // [P+0x70] = 'Hnfo', [P+0x76] = 0.
                UINT32 P    = 0x68FF8000u;
                UINT32 Stub = 0x68FF9000u;
                UINT32 Cblk = 0x68FF9040u;
                UINT32 Qbuf = 0x68FF9800u;
                CpuWrite32(Stub,     0x117C00A8u); // move.b #$A8,$10(a3)
                CpuWrite32(Stub + 4, 0x00107000u); // moveq #0,d0
                CpuWrite16(Stub + 8, 0x4E75u);     // rts
                CpuWrite32(Cblk + 0x44, Stub - Cblk);
                CpuWrite32(P + 0x08, Qbuf);
                CpuWrite32(P + 0x70, 0x486E666Fu); // 'Hnfo'
                CpuWrite16(P + 0x76, 0x0000u);
                CpuWrite32(0x68FFEFD0u, P);
                DrHnfoSeeded = 1;
                Print(L"  Hnfo-Seed r24(68Kpc)=0x%08x (overriding slot 0x%08x): "
                      L"IRP[0x68FFEFD0]=0x%08x [+70]=Hnfo [+76]=0000 "
                      L"stub=%08x cblk=%08x qbuf=%08x\n",
                      Pc24, SlotPv, P, Stub, Cblk, Qbuf);
            }
            // Probe the gate ONCE (idempotent) to confirm what the native DR
            // reads when it evaluates the IRP/HWInfo signature.
            if (!DrHnfoProbed && g_DrYieldSeen &&
                Pc24 >= 0x0000AAD0u && Pc24 < 0x0000AB00u) {
                DrHnfoProbed = 1;
                UINT32 Pv = CpuRead32(0x68FFEFD0u);
                Print(L"  Hnfo-Gate r24(68Kpc)=0x%08x [0x68FFEFD0]=0x%08x "
                      L"[+8]=0x%08x [+70]=0x%08x [+76]=0x%04x\n",
                      Pc24, Pv, CpuRead32(Pv), Pv ? CpuRead32(Pv + 0x70) : 0,
                      Pv ? CpuRead16(Pv + 0x76) : 0);
            }
        }
        // Post-yield 68K stream trace: right after the DRYIELD-RESUME, print
        // the DR emulator range instructions with the 68K PC/opcode pair so the
        // exact word stream the DR re-executes from the resume is recoverable
        // and can be matched against the ROM bytes at the 68K PC. Bounded.
        // All trace blocks are additionally gated on the yield count so they
        // keep tracing across many yield cycles: the window band recurs every
        // yield, and the higher bound lets the trap-stub/JSR phase (reached
        // several yields in) still be observed.
        if (g_DrYieldCount < 64 && g_DrPostYieldWindow && g_DrPostYieldWindow < 6000 &&
            (Current >= 0x40B67A00 && Current < 0x40B82000)) {
            UINT32 Y68K1 = g_PpcContext.Gpr[24];
            UINT32 Yop1 = CpuRead16(Y68K1);
            UINT32 Yop2 = CpuRead16(Y68K1 + 2);
            g_DrPostYieldWindow++;
      
      
            // Decode the spill band: once the 68K PC first enters the low-RAM
            // zone (>= 0xA800), capture every subsequent instr's op + the PPC
            // handler address so the run-off path is seen word-for-word.
            // PCWATCH: log every dispatch while the 68K PC is in the high
            // (0x81..) zone so the entry staircase into the zeroed region is
            // seen instruction-by-instruction. Count-capped, no one-shot flag.
            if (g_DrNativeHandoff != 0 && Y68K1 >= 0x81000000u &&
                Y68K1 < 0x90000000u && g_PcWatchLog < 40) {
                g_PcWatchLog++;
                Print(L"  PCWATCH win=%u PPC=0x%08x 68Kpc=0x%08x op=0x%04x "
                      L"r1=0x%08x r29=0x%08x r31=0x%08x LR=0x%08x CR=0x%08x "
                      L"r5=0x%08x r7=0x%08x\n",
                      g_DrPostYieldWindow, Current, Y68K1, Yop1,
                      g_PpcContext.Gpr[1], g_PpcContext.Gpr[29],
                      g_PpcContext.Gpr[31], g_PpcContext.Lr,
                      g_PpcContext.Cr, g_PpcContext.Gpr[5],
                      g_PpcContext.Gpr[7]);
            }
            // BIGFIX one-shot: the first time the 68K PC enters the high 68K
            // address space, the DR is about to execute the OS's 68K boot
            // code at 0x810303B0 == 0x81000000 + 0x303B0.  The OS RAM-Rom
            // content is never written by the loader (RAMR-W write watch
            // shows zero writes to 0x81000000-0x82000000), so mirror the
            // staged System (host 0x68E00000) RAM-Rom image -- the OS 68K
            // ROM block at fork offset 0xC2260, identified by its 'Joy!'
            // header at +0x60 (fork[0xC22C0]="Joy!peffpwpc") and whose entry
            // at +0x303B0 (fork[0xCC260]) is a PPC forwarder fn -- into the
            // window at its natural base 0x81000000 so the fetch at
            // 0x810303B0 finds the real content, then continue the dispatch
            // untrammelled.
            if (g_BigPcProbed == 0 &&
                Y68K1 >= 0x81000000u && Y68K1 < 0x90000000u) {
                g_BigPcProbed = 1;
                PpcCopyGuestMemory(0x81000000u,
                                   PPC_OS_RUNTIME_GUEST_BASE + 0x0C2260u,
                                   0x61A060u);
                PpcCopyGuestMemory(0x52000000u,
                                   PPC_OS_RUNTIME_GUEST_BASE + 0x0C2260u,
                                   0x61A060u);
                {
                    UINT32 Src = PPC_OS_RUNTIME_GUEST_BASE + 0x0C2260u +
                                 (0x8182F5F4u - 0x81000000u);
                    Print(L"C9RAWDESC[0] src=0x%x dst=0x8182F5F4 "
                          L"srcwords=0x%x,0x%x dstwords=0x%x,0x%x\n",
                          Src, CpuRead32(Src), CpuRead32(Src + 4u),
                          CpuRead32(0x8182F5F4u), CpuRead32(0x8182F5F8u));
                }
                Print(L"  BIGFIX mirrored RAM-Rom block "
                      L"(fork 0xC2260, 6.4MB) -> 68K window 0x81000000; "
                      L"[0x81000000]=0x%08x [0x81000060]=0x%08x "
                      L"[0x810303A0]=0x%08x [0x810303B0]=0x%08x "
                      L"[0x810303B4]=0x%08x\n",
                      CpuRead32(0x81000000u), CpuRead32(0x81000060u),
                      CpuRead32(0x810303A0u), CpuRead32(0x810303B0u),
                      CpuRead32(0x810303B4u));
                Print(L"  BIGFIX win=%u PPC=0x%08x 68Kpc=0x%08x op=0x%04x "
                      L"nxt=0x%04x r1=0x%08x r20=0x%08x r24=0x%08x "
                      L"r27=0x%08x r29=0x%08x LR=0x%08x\n"
                      L"  BIGFIX ws[0x52000000]=0x%08x ws[0x52000060]=0x%08x\n",
                      g_DrPostYieldWindow, Current, Y68K1, Yop1, Yop2,
                      g_PpcContext.Gpr[1], g_PpcContext.Gpr[20],
                      g_PpcContext.Gpr[24], g_PpcContext.Gpr[27],
                      g_PpcContext.Gpr[29], g_PpcContext.Lr,
                      CpuRead32(0x52000000u), CpuRead32(0x52000060u));
            }
// JSR-derail fine trace: log EVERY post-yield window (not every
            // 4th) across the DR fetch/dispatch region so the exact PPC block
            // that fetches the jsr operand (0x4087BAA6 4EBA 0E5A), loads the
            // displacement, and computes the target is seen instruction-by-
            // instruction. Range 0x40B67B00-0x40B67DC0 covers the main opcode
            // fetch loop (0x40B67B60-0x40B67C5C) and the branch-relative
            // target helpers (0x40B67C60-0x40B67D80).
            if (g_DrJsrTrace < 2500u && g_DrPostYieldWindow >= 600u &&
                g_DrPostYieldWindow <= 820u &&
                ((Current >= 0x40B67B00u && Current <= 0x40B67D80u) ||
                 (Current >= 0x40B694C0u && Current <= 0x40B69530u) ||
                 (Current >= 0x40B97940u && Current <= 0x40B97988u) ||
                 (Current >= 0x40B90380u && Current <= 0x40B903C8u))) {
                UINT32 Insw;
                g_DrJsrTrace++;
                Insw = CpuRead32(Current);
                Print(L"  JSX[%u] PPC=0x%08x ins=0x%08x r24=0x%08x op=0x%04x nxt=0x%04x "
                      L"r6=0x%08x r27=0x%08x r29=0x%08x r3=0x%08x r4=0x%08x "
                      L"r16=0x%08x r1=0x%08x LR=0x%08x CTR=0x%08x CR=0x%08x\n",
                      g_DrJsrTrace, Current, Insw, Y68K1, Yop1, Yop2,
                      g_PpcContext.Gpr[6], g_PpcContext.Gpr[27] & 0xFFFF,
                      g_PpcContext.Gpr[29], g_PpcContext.Gpr[3],
                      g_PpcContext.Gpr[4], g_PpcContext.Gpr[16],
                      g_PpcContext.Gpr[1],
                      g_PpcContext.Lr, g_PpcContext.Ctr, g_PpcContext.Cr);
                if (g_DrJsrTrace == 1) {
#if PPC_DR_FULL_DUMPS
                    UINT32 A;
                    Print(L"  DRCODE dump 0x40B65000..0x40B67A00 (decoded ROM, handler region):\n");
                    for (A = 0x40B65000u; A < 0x40B67A00u; A += 16) {
                        Print(L"  DRCODE[%08x] %08x %08x %08x %08x\n",
                              A, CpuRead32(A), CpuRead32(A + 4),
                              CpuRead32(A + 8), CpuRead32(A + 12));
                    }
#endif
                }
            }
            // CRASH-ZONE fine trace: when the DR post-yield count is in the
            // [2214..2240] range (corresponds to Y80[553..560], the zone where
            // QEMU terminates on -no-reboot runs), log EVERY yield (not every
            // 4th) so we see the exact last instruction before the crash.
            if (g_DrPostYieldWindow >= 2214u && g_DrPostYieldWindow <= 2240u) {
                // CRASHZONE is proven-executing in the Route A walk; repair the
                // slot-walk here too as a second independent trigger.
                if (g_DrForkSlotFixed == 0 &&
                    Current >= 0x40B67C60u && Current < 0x40B67C80u &&
                    Y68K1 >= 0x7D400000u && Y68K1 < 0x7D500000u) {
                    g_DrForkSlotFixed = 1;
                    UINT32 Rpc = 0x56u;
                    g_PpcContext.Gpr[24] = Rpc;
                    g_PpcContext.Gpr[27] = (UINT64)(CpuRead16(Rpc) & 0xFFFF);
                    Print(L"  CRASHFIX r24=0x%08x (slot-walk 0x%08x) at PPC=0x%08x "
                          L"exec=%u op=0x%04x\n",
                          Rpc, Y68K1, Current, (UINT32)Executed,
                          (CpuRead16(Rpc) & 0xFFFF));
                }
                Print(L"  CRASHZONE[%u] PPC=0x%08x r24=0x%08x op=0x%04x "
                      L"r29=0x%08x r1=0x%08x LR=0x%08x CR=0x%08x\n",
                      g_DrPostYieldWindow, Current, Y68K1, Yop1,
                      g_PpcContext.Gpr[29], g_PpcContext.Gpr[1],
                      g_PpcContext.Lr, g_PpcContext.Cr);
            }
        }
        // Wild-trap-target probe: the OS-injection boot stub's first A-trap
        // ($A9A0 at low-RAM 0xC) dispatches the 68K to a garbage PC (0x2649D7EB)
        // instead of a real ROM/trap-table handler. Catch the FIRST wild 68K PC
        // in the post-handoff phase and dump the DR gd word-fetch slots
        // (gd = r31 = 0xB000) plus the System TVector trap-table region
        // (low-RAM 0x2AE -> 0x1B412) to see which slot feeds the dispatch.
        if (DrWildTrapProbed == 0 && g_DrYieldSeen) {
            UINT32 Pc24 = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
            if (Pc24 >= 0x00010000u && Pc24 < 0x40000000u) {
                DrWildTrapProbed = 1;
                // A-trap service slots: [gd+0x720] (r3 vs [r28+0x28] guard),
                // [gd+0x7B0] (trap-table base r6), [gd+0x804] (swfn r5).
                Print(L"  WILDTRAP r24(68Kpc)=0x%08x PPC=0x%08x op=0x%04x exec=%u\n",
                      Pc24, Current, g_PpcContext.Gpr[27] & 0xFFFF, Executed);
                Print(L"  WILDTRAP trap-slots [0xB720]=0x%08x [0xB7B0]=0x%08x "
                      L"[0xB804]=0x%08x r31=0x%08x\n",
                      CpuRead32(0x0000B720), CpuRead32(0x0000B7B0),
                      CpuRead32(0x0000B804), g_PpcContext.Gpr[31] & 0xFFFFFFFF);
                Print(L"  WILDTRAP [r28+0x28]=0x%08x r28=0x%08x\n",
                      CpuRead32((g_PpcContext.Gpr[28] & 0xFFFFFFFF) + 0x28),
                      g_PpcContext.Gpr[28] & 0xFFFFFFFF);
                Print(L"  WILDTRAP r1=%08x r6=%08x r7=%08x r8=%08x r9=%08x r10=%08x r14=%08x\n",
                      g_PpcContext.Gpr[1] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[6] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[7] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[8] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[9] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[10] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[14] & 0xFFFFFFFF);
                Print(L"  WILDTRAP r16=%08x r17=%08x r18=%08x r19=%08x r20=%08x r21=%08x r22=%08x\n",
                      g_PpcContext.Gpr[16] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[17] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[18] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[19] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[20] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[21] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[22] & 0xFFFFFFFF);
                Print(L"  WILDTRAP r23=%08x r26=%08x r28=%08x r29=%08x r30=%08x r31=%08x LR=%08x CTR=%08x\n",
                      g_PpcContext.Gpr[23] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[26] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[28] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[29] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[30] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[31] & 0xFFFFFFFF,
                      g_PpcContext.Lr, g_PpcContext.Ctr);
#if PPC_DR_FULL_DUMPS
                // DR gd word-fetch slots and ECB (0xB000..0xB800)
                UINT32 A;
                for (A = 0x0000B000u; A < 0x0000B800u; A += 16) {
                    Print(L"  WILDTRAP gd[0x%04x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
                // TVector trap table (low-RAM 0x2AE -> 0x1B412) + surrounds
                for (A = 0x0001AFA0u; A < 0x0001BC00u; A += 16) {
                    Print(L"  WILDTRAP tv[0x%04x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
#endif
            }
        }
        // A-trap service decision probe: DR opcode entry[A-line]->0x40B6971C:
        //   lwz r3,0x720(r31)  lwz r5,0x28(r28)  rlwinm r7,r29,0x1f,0x14,0x1d
        //   lwz r6,0x7b0(r31)  bne cr7,0x40b6d770 (r3!=r5 -> swfn path)
        //   lwzx r24,r6,r7                          (r3==r5 -> trap table read)
        // Capture the guard inputs on the FIRST A-line trap more to reveal the
        // expected [gd+0x720]/[gd+0x7B0]/[r28+0x28] wiring.
        if (DrTrapDecide == 0) {
            if (Current == 0x40B69738 || Current == 0x40B6972C ||
                Current == 0x40B69794 || Current == 0x40B69788) {
                DrTrapDecide = 1;
                Print(L"  TRAPDECIDE PPC=0x%08x exec=%u r3=0x%08x r5=0x%08x r6=0x%08x "
                      L"r7=0x%08x r28=0x%08x r24=0x%08x r29=0x%08x r31=0x%08x\n",
                      Current, Executed,
                      g_PpcContext.Gpr[3] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[5] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[6] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[7] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[28] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[29] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[31] & 0xFFFFFFFF);
                Print(L"  TRAPDECIDE [0xB720]=0x%08x [0xB7B0]=0x%08x [r28+0x28]=0x%08x "
                      L"opCpu=0x%04x\n",
                      CpuRead32(0x0000B720), CpuRead32(0x0000B7B0),
                      CpuRead32((g_PpcContext.Gpr[28] & 0xFFFFFFFF) + 0x28),
                      CpuRead16((g_PpcContext.Gpr[24] & 0xFFFFFFFF) - 2));
            }
        }
        // A207 dispatch path: DR block 0x40B69660 reads the trap handler via
        // `lwz r6,0x7b4(r31)` (NOT 0x7b0 like the A9A0 block at 0x40B69720) then
        // `lwzx r24,r6,r7`. Capture the table base r6=[0xB7B4] and index r7 on
        // the first A207 dispatch to confirm the second table wiring.
        if (DrTrapDecideB == 0) {
            if (Current == 0x40B6966C || Current == 0x40B69678 ||
                Current == 0x40B695EC || Current == 0x40B695F8) {
                DrTrapDecideB = 1;
                Print(L"  TRAPDECIDE2 PPC=0x%08x exec=%u r3=0x%08x r5=0x%08x r6=0x%08x "
                      L"r7=0x%08x r28=0x%08x r24=0x%08x r29=0x%08x r31=0x%08x\n",
                      Current, Executed,
                      g_PpcContext.Gpr[3] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[5] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[6] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[7] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[28] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[29] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[31] & 0xFFFFFFFF);
                Print(L"  TRAPDECIDE2 [0xB720]=0x%08x [0xB7B0]=0x%08x [0xB7B4]=0x%08x "
                      L"[r28+0x28]=0x%08x opCpu=0x%04x\n",
                      CpuRead32(0x0000B720), CpuRead32(0x0000B7B0),
                      CpuRead32(0x0000B7B4),
                      CpuRead32((g_PpcContext.Gpr[28] & 0xFFFFFFFF) + 0x28),
                      CpuRead16((g_PpcContext.Gpr[24] & 0xFFFFFFFF) - 2));
            }
        }
        // A207 trap dispatch net-leak compensation. The DR's native trap
        // dispatch (block 0x40B69660) treats the A-line trap as a table call:
        // r1 (the 68K A7) doubles as the DR's scratch frame pool (stwu
        // r5,-0x20/-0x1c(r1) per dispatch; resume-pc saved at 0x1c(r1)), all
        // unwound on its resume path. When our injected OSINLOW loop re-enters
        // low RAM after the A207 chain, the dispatch leftovers (the 68K
        // exception SR+PC, the 0x81E2 stub `2F30` arg cells, and the DR's
        // scratch frames) are NOT unwound: r1 ratchets -0x102 per cycle.
        // Restore the pre-dispatch SP at the OSINLOW landing -- an exception-
        // return-equivalent -- so the boot loop stops burning the stack.
        // Recorded at the dispatch block where r24 still = the past-trap 68K
        // PC; the clamp only fires after r24 has entered the ROM handler and
        // come back to low RAM (so a transient mid-dispatch low r24 cannot
        // trigger it). Pre-dispatch SP is the post-LEA frame base that the
        // OSINLOW work frame lives above, so clamping is safe.
        {
            if (Current == 0x40B6966C &&
                (g_PpcContext.Gpr[24] & 0xFFFFFFFF) < 0x100u &&
                CpuRead16((g_PpcContext.Gpr[24] & 0xFFFFFFFF) - 2) == 0xA207u) {
                g_DrA207ArmPc = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
                g_DrA207ArmSp = g_PpcContext.Gpr[1];
                g_DrA207ArmState = 1;
                if (g_DrA207Land < 2) {
                    UINT32 gi;
                    UINT32 A0L = g_DrA207ArmSp & 0xFFFF;
                    Print(L"  A207GPR-A r24=0x%08x r1=0x%08x win=%u a0frm=0x%04x\n",
                          g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                          g_PpcContext.Gpr[1], g_DrPostYieldWindow, A0L);
                    for (gi = 0; gi < 16; gi++) {
                        Print(L"   A r%02u=0x%08x r%02u=0x%08x\n", gi,
                              g_PpcContext.Gpr[gi],
                              gi + 16,
                              g_PpcContext.Gpr[gi + 16]);
                    }
                }
                // Tail A207 redirect: the stub tail now carries a second A207
                // trap at low-RAM 0x54 (replacing the unhonored `jmp`), whose
                // past-trap PC is 0x56. Steering the same resume-pc slot
                // [r28+0x28] (which the DR reads after the handler) to the
                // staged native bootstrap 0x1B823 transfers control natively
                // without relying on the DR's broken 68K jmp decoder.
                if ((g_PpcContext.Gpr[24] & 0xFFFFFFFF) == 0x56u &&
                    g_DrNativeHandoff == 0) {
                    UINT32 R28T;
                    R28T = g_PpcContext.Gpr[28] & 0xFFFFFFFF;
                    CpuWrite32(R28T + 0x28, 0x0001B823u);
                    g_PpcContext.Gpr[8] = 0;   // D0=0
                    g_DrNativeTail++;
                    g_DrNativeSteer = 1;
                } else if (g_DrA207Steer != 0) {
                    // Pre-fill the OSINLOW event gate [a0+0x42] so that, with
                    // the A207 handler returning D0=0, the stub's
                    // `move.w 0x42(a0),0x16(a0)` falls through to the event
                    // path instead of `beq 0x66`. a0 == post-LEA SP == ArmSp.
                    CpuWrite16((g_DrA207ArmSp & 0xFFFF) + 0x42, 1);
                    // Event-select word [a0+0x44]: the stub's event gate copies
                    // move.w 0x44(a0),0x18(a0), then `move.l d1,a1` +
                    // `movea.l (a1),a1` derefs the event record. OSADV shows
                    // [0x44]=0x0000, so the deref at 0x36 reads through a
                    // 0 QNULL and faults back to the ratchet. Seed 0x44=1 so
                    // the gate consumes a genuine record and falls to the
                    // `[0x2AE]` native jump (option 1: real event).
                    CpuWrite16((g_DrA207ArmSp & 0xFFFF) + 0x44, 1);
                    // Resume-pc slot [r28+0x28]: the DR dispatch reads the
                    // post-trap 68K PC back from [r28+0x28] and lands r24 there.
                    // It reads 0 (A207CAP: LAND r24=0x00000000, [0xB028]=0), so
                    // the stub restarts from low-RAM 0 instead of continuing at
                    // 0x26 -> OSADV(0x28)/event path never run. Seed it with the
                    // past-trap pc (r24==0x26 at ARM) so the DR resumes at the
                    // `bne 0x5C` after the trap.
                    UINT32 R28S = g_PpcContext.Gpr[28] & 0xFFFFFFFF;
                    CpuWrite32(R28S + 0x28, 0x00000026u);
                    // Force D0 (r8) = 0 at the post-trap resume so the stub's
                    // `bne.s $5c` at low-RAM 0x26 falls through to the 0x28
                    // event gateway instead of the $A9C9 panic path. The
                    // 0x4087BAEE tail patch is dead: the A207 dispatch runs
                    // through the JST stub '81E2 2054 0064' -> [0x2054]=0xE00
                    // -> [0xE64]=0x4082D3CE and never reaches that tail.
                    g_PpcContext.Gpr[8] = 0;
                }
            }
            if (g_DrA207ArmState != 0) {
                UINT32 Pc24 = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
                if (g_DrA207ArmState == 1 && Pc24 >= 0x40800000u) {
                    g_DrA207ArmState = 2;
                } else if (g_DrA207ArmState == 2 && Pc24 < 0x100u) {
                    UINT32 LandR1 = g_PpcContext.Gpr[1];
                    g_DrA207ArmState = 0;
                    if (g_DrA207Land < 2) {
                        UINT32 gi;
                        UINT32 A0L = g_DrA207ArmSp & 0xFFFF;
                        Print(L"  A207GPR-L r24=0x%08x r1=0x%08x win=%u a0frm=0x%04x\n",
                              Pc24, LandR1, g_DrPostYieldWindow, A0L);
                        for (gi = 0; gi < 16; gi++) {
                            Print(L"   L r%02u=0x%08x r%02u=0x%08x\n", gi,
                                  g_PpcContext.Gpr[gi],
                                  gi + 16,
                                  g_PpcContext.Gpr[gi + 16]);
                        }
                        Print(L"   L SR(r25)=0x%08x CR=0x%08x LR=0x%08x\n",
                              g_PpcContext.Gpr[25], g_PpcContext.Cr,
                              g_PpcContext.Lr);
                    }
                    if (g_DrA207Cap == 0) {
                        UINT32 OsA0 = g_DrA207ArmSp & 0xFFFF;
                        UINT32 i;
                        g_DrA207Cap = 1;
                        Print(L"  A207CAP[1] win=%u r1=0x%08x d0g0=0x%08x "
                              L"r8=0x%08x a0=0x%04x\n",
                              g_DrPostYieldWindow, LandR1,
                              g_PpcContext.Gpr[0] & 0xFFFFFFFF,
                              g_PpcContext.Gpr[8] & 0xFFFFFFFF, OsA0);
                        Print(L"    record "
                              L"0x00=0x%08x 0x04=0x%08x 0x08=0x%08x "
                              L"0x0C=0x%08x\n",
                              CpuRead32(OsA0 + 0x00), CpuRead32(OsA0 + 0x04),
                              CpuRead32(OsA0 + 0x08), CpuRead32(OsA0 + 0x0C));
                        Print(L"    0x10=0x%08x 0x14=0x%08x 0x18=0x%08x "
                              L"0x1C=0x%08x\n",
                              CpuRead32(OsA0 + 0x10), CpuRead32(OsA0 + 0x14),
                              CpuRead32(OsA0 + 0x18), CpuRead32(OsA0 + 0x1C));
                        Print(L"    gates [0x12]=0x%04x [0x16]=0x%04x "
                              L"[0x1Cw]=0x%04x [0x42]=0x%04x "
                              L"[0x44]=0x%04x [0x20]=0x%04x "
                              L"[0x24]=0x%04x [0x2C]=0x%04x [0x2E]=0x%04x\n",
                              CpuRead16(OsA0 + 0x12), CpuRead16(OsA0 + 0x16),
                              CpuRead16(OsA0 + 0x1C), CpuRead16(OsA0 + 0x42),
                              CpuRead16(OsA0 + 0x44), CpuRead16(OsA0 + 0x20),
                              CpuRead16(OsA0 + 0x24), CpuRead16(OsA0 + 0x2C),
                              CpuRead16(OsA0 + 0x2E));
                        Print(L"    evtq 0x4A=0x%08x 0x4E=0x%08x "
                              L"0x66=0x%08x 0x6E=0x%08x\n",
                              CpuRead32(0x0000014Au), CpuRead32(0x0000014Eu),
                              CpuRead32(0x00000166u), CpuRead32(0x0000016Eu));
                        Print(L"    [0x2AE]=0x%08x [0x160C]=0x%08x "
                              L"[0x1610]=0x%08x\n",
                              CpuRead32(0x000002AEu), CpuRead32(0x0000160Cu),
                              CpuRead32(0x00001610u));
                        for (i = 0; i < 16; i++) {
                            Print(L"    0x1B%03x=0x%08x\n",
                                  0x400 + i * 4, CpuRead32(0x0001B400u + i * 4));
                        }
                    }
                    if (g_DrA207Base == 0) {
                        g_DrA207Base = LandR1;
                    }
                    if (LandR1 < g_DrA207Base) {
                        g_PpcContext.Gpr[1] = g_DrA207Base;
                    }
                }
            }
        }
        // A003 trap dispatch D0 gate: mirror of the A207 gate. The OSINLOW
        // stub's `A003` at low-RAM 0x50 returns nonzero (real ROM handler
        // 0x4085DE90, trap table [0x400+4*(3)]==[0x40C]), so the `bne.s $5C`
        // at 0x52 dives into the $A9C9/$A920 error traps (Y80 shows
        // 0x5E/0x62/0x6A/0x68 cycling). Force D0 (r8) = 0 and seed the same
        // resume-pc slot [r28+0x28] with the past-trap PC (0x52) so the stub
        // falls through to `movea.l ($2AE).w,a0; jmp $A(a0)` == the native OS
        // bootstrap jump (0x1B819+0xA==0x1B823 on this disk).
        // NOTE: unlike A207 (block 0x40B69660 family, past-trap PC +2), A003
        // is dispatched by the A9A0-family block (lwz 0x7b0(r31)) where Y80
        // shows r24 == the trap PC itself (e.g. 0x6A for the A920 trap) and
        // r27 == the trap opcode word. So match the trap word AT r24 (or the
        // past-trap PC at r24-2 as a fallback) at ANY Current and log Current.
        {
            UINT32 A003R24 = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
            UINT16 A003W0 = (A003R24 < 2) ? 0 : CpuRead16(A003R24 - 2);
            UINT16 A003Wc = CpuRead16(A003R24);
            UINT32 A003W7 = g_PpcContext.Gpr[27] & 0xFFFFFFFF;
            if (g_DrA003Probe < 12 && A003R24 < 0x100u &&
                (A003W0 == 0xA003u || A003Wc == 0xA003u || A003W7 == 0xA003u)) {
                g_DrA003Probe++;
                Print(L"  A003PROBE[%u] r24=0x%08x Current=0x%08x w(r24)=0x%04x "
                      L"w(r24-2)=0x%04x r27=0x%04x r1=0x%08x r28=0x%08x "
                      L"[r28+0x28]=0x%08x win=%u\n",
                      g_DrA003Probe, A003R24, Current, A003Wc, A003W0,
                      A003W7 & 0xFFFF, g_PpcContext.Gpr[1] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[28] & 0xFFFFFFFF,
                      CpuRead32((g_PpcContext.Gpr[28] & 0xFFFFFFFF) + 0x28),
                      g_DrPostYieldWindow);
            }
        }
        if (g_DrA003Steer != 0 &&
            (g_PpcContext.Gpr[24] & 0xFFFFFFFF) < 0x100u &&
            (CpuRead16(g_PpcContext.Gpr[24] & 0xFFFFFFFF) == 0xA003u ||
             CpuRead16((g_PpcContext.Gpr[24] & 0xFFFFFFFF) - 2) == 0xA003u)) {
            UINT32 R28S3 = g_PpcContext.Gpr[28] & 0xFFFFFFFF;
            CpuWrite32(R28S3 + 0x28, 0x00000052u);
            g_PpcContext.Gpr[8] = 0;
            g_DrA003Gate++;
            if (g_DrA003Gate <= 4) {
                Print(L"  A003GATE[%u] r24=0x%08x r1=0x%08x r28=0x%08x "
                      L"[r28+0x28]=0x%08x win=%u\n",
                      g_DrA003Gate, g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                      g_PpcContext.Gpr[1] & 0xFFFFFFFF, R28S3,
                      CpuRead32(R28S3 + 0x28), g_DrPostYieldWindow);
            }
        }
        // A003 land probe: after the A003 gate the stub should resume at 0x52
        // and fall into the `movea.l ($2AE).w,a0` native jump at 0x54.
        if ((g_PpcContext.Gpr[24] & 0xFFFFFFFF) == 0x52u &&
            (g_PpcContext.Gpr[24] & 0xFFFFFFFF) < 0x100u &&
            g_DrA003Gate > 0 && g_DrA003Gate < 8) {
            Print(L"  A003LAND r24=0x%08x d0=0x%08x r1=0x%08x r28=0x%08x "
                  L"[0x2AE]=0x%08x win=%u\n",
                  g_PpcContext.Gpr[24] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[8] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[1], g_PpcContext.Gpr[28] & 0xFFFFFFFF,
                  CpuRead32(0x000002AEu), g_DrPostYieldWindow);
        }
        // OSINLOW A207-return probe: 68K PC 0x28 is the point AFTER the A207
        // trap returned (`bne 0x5C` at 0x26 skipped) where the OSINLOW copies
        // [a0+0x42] -> [a0+0x16]: the loop is still alive only if [a0+0x42]==0.
        // a0 == the post-LEA SP, which the A207 arm site recorded as
        // g_DrA207ArmSp (0x9E6E in steady state). Dump the return state.
        if (g_DrOsAdvance < 10 &&
            (g_PpcContext.Gpr[24] & 0xFFFFFFFF) == 0x28u) {
            UINT32 OsA0 = g_DrA207ArmSp & 0xFFFF;
            g_DrOsAdvance++;
            Print(L"  OSADV[%u] win=%u d0g0=0x%08x r1=0x%08x a0=0x%04x "
                  L"[0x12]=0x%04x [0x16]=0x%04x [0x1C]=0x%04x "
                  L"[a0+42]=0x%04x [a0+44]=0x%04x [0x2AE]=0x%08x "
                  L"r8=0x%04x r9=0x%04x r11=0x%04x r13=0x%04x r15=0x%04x\n",
                  g_DrOsAdvance, g_DrPostYieldWindow,
                  g_PpcContext.Gpr[0] & 0xFFFFFFFF,
                  g_PpcContext.Gpr[1] & 0xFFFFFFFF, OsA0,
                  CpuRead16(OsA0 + 0x12), CpuRead16(OsA0 + 0x16),
                  CpuRead16(OsA0 + 0x1C),
                  CpuRead16(OsA0 + 0x42), CpuRead16(OsA0 + 0x44),
                  CpuRead32(0x000002AEu),
                  g_PpcContext.Gpr[8] & 0xFFFF, g_PpcContext.Gpr[9] & 0xFFFF,
                  g_PpcContext.Gpr[11] & 0xFFFF, g_PpcContext.Gpr[13] & 0xFFFF,
                  g_PpcContext.Gpr[15] & 0xFFFF);
        }
        // NATLAND: native-bootstrap landing probe. With the tail A207 gate
        // steering [r28+0x28]=0x1B823, the DR's post-trap resume should land
        // r24 on the staged native 68K bootstrap (0x1B823). Log the first few
        // observations and dump the surrounding STAGE-NATIVE words.
        if (g_DrNativeLand < 6 &&
            (g_PpcContext.Gpr[24] & 0xFFFFFFFF) >= 0x0001B000u &&
            (g_PpcContext.Gpr[24] & 0xFFFFFFFF) < 0x0001C000u) {
            UINT32 NatPc = g_PpcContext.Gpr[24] & 0xFFFFFFFF;
            if (g_DrNativeLand < 3) {
                UINT32 w;
                Print(L"  NATLAND[%u] win=%u r24=0x%08x op=0x%04x r27=%04x\n",
                      g_DrNativeLand + 1, g_DrPostYieldWindow, NatPc,
                      CpuRead16(NatPc), g_PpcContext.Gpr[27] & 0xFFFF);
                if (g_DrNativeLand == 0) {
                    for (w = 0; w < 8; w++) {
                        UINT32 A = 0x0001B800u + w * 4;
                        Print(L"    NATW %03x: 0x%08x\n", A, CpuRead32(A));
                    }
                }
            }
            g_DrNativeLand++;
        }
        // the PPC scheduler's DRYIELD-rfi path (0x40B6E8C8 -> 0x40B67B60)
        // continues to re-arm the DR dispatch loop natively. This is the
        // SheepShaver model -- the ROM's DR emulator drives the OS loader.
        //
        // r28 re-arm: the ROM's OS-transfer glue pins r28 to the ROM handoff
        // block (0x4080AABC) right before the 0x4ED4 jmp into the injected
        // low-RAM stub. The DR's A-trap dispatch (0x40B69720: `lwz r5,0x28(r28)`
        // vs `lwz r3,0x720(r31)`; bne->swfn 0x40B6D770) compares [r28+0x28]
        // against [gd+0x720] and, on mismatch, calls the software-function
        // path whose PC-relative fetch `lwzx r24,r28,r7` reads the resume-pc
        // slot [r28+0x28]. With r28 pinned to ROM that slot is read-only ROM
        // data (0x2649D7EB) -> wild PC. SheepShaver never lets the DR run with
        // r28 pointing at ROM: its gd (r31) is KernelDataAddr+0x1000 and the
        // resume-pc slot lives in writable guest RAM. Re-arm r28=0xB000 (the
        // same host-mem base DRYIELD-RESUME uses throughout the ROM-boot phase)
        // whenever the native DR is driving the low-RAM OS stub, so the guard
        // [r28+0x28]=[0xB028]=[gd+0x720]=0 passes and the native trap-table
        // read (r24=[r6+r7], r6=[gd+0x7B0]) services the A-trap as in boot.
        if ((Current & 0xFF000000u) == 0x40000000u &&
            DrC68kTrapRequest == 1 &&
            (g_PpcContext.Gpr[24] & 0xFFFFFFFF) < 0x100u) {
            if ((g_PpcContext.Gpr[28] & 0xFFFFFFFF) != 0x0000B000) {
                g_PpcContext.Gpr[28] = 0x0000B000;
            }
        }
        if (Current == 0x40B235DC && CpuRead32(0xAF2C) == 0) {
            // Serial-poll timer period [KDP+0xF2C]: nothing in the ROM ever
            // initializes it and RAM starts zeroed, so the poll deadline
            // never advances and the timer service livelocks. Seed a sane
            // interval (800K TB ticks -> 400K per rearm). KDP is fixed at
            // 0xA000. Idempotent: re-seeds if something zeroes it again.
            CpuWrite32(0xAF2C, 0x000C3500);
            Print(L"  seeded KDP+0xF2C=0xC3500 (serial poll interval)\n");
        }
        if (Current == 0x40B23768) {
            static UINT32 TbProbe = 0;
            if (TbProbe < 3) {
                TbProbe++;
                Print(L"  TBPROBE[%d] @cmpw r8=0x%08x r9=0x%08x r16=0x%08x CR=0x%08x CR0=%x TBH=0x%08x\n",
                      TbProbe, g_PpcContext.Gpr[8], g_PpcContext.Gpr[9],
                      g_PpcContext.Gpr[16], g_PpcContext.Cr,
                      (g_PpcContext.Cr >> 28) & 0xF, g_PpcContext.TimeBaseH);
            }
        }
        // Why the idle sell never wakes: the NK idle task spins at
        // 0x40B24F04..0x40B25000, and each pass calls `sc 0x2E`; the soft-fn
        // stub at 0xBDFC..0xBE10 returns r3=1 only if the pending-wake mask at
        // 0xF3000050 is nonzero, otherwise r3=0 and the loop repeats forever.
        // The mask is built by PpcPendingWakeMask() from SCC Rx data, a pending
        // DEC exception, or any other pending exception. All five terms that
        // gate raising the DEC exception are printed here so a single term
        // identifies the stall:
        //   ExceptionPending==0 && DecrementerWritten && DecrementerNegative
        //   && (MSR & EE) && !g_BootDecGate   ->  PpcExceptionPending=DEC
        // Current==0x40B24FDC is the `cmpwi r3,0` immediately after the `sc`,
        // so it executes exactly once per idle pass. This must live on the
        // unconditional per-instruction path: inside the
        // `if (ExceptionPending != 0)` arm the sc has already been delivered
        // and cleared, so the probe can never fire there.
        // Instruction-level sweep of the whole idle window. MSR/SRR1 change
        // from 0x00009002 to 0x00001000 after the task-restore rfi at
        // 0x40B24524, yet neither an mtmsr nor an exception entry appears in
        // the trace, so the writer is not one of the traced paths. Tracing the
        // window instruction by instruction for the first pass pins the exact
        // PC at which EE disappears. The window is 0x40B24F04..0x40B25000.
        // NK idle-thread queue drain. Once the idle-sell EE loss is fixed the guest
        // parks here instead of in the 0x40B24F04 sell:
        //   0x40B127A8 lwz r30,-4(r22)        ; element
        //   0x40B127AC lwz r28,-0xB30(r30)    ; its deadline
        //   0x40B127B0 cmpwi r28,0 / beq
        //   0x40B127B8 mfspr r29,TBL / addis r29,r29,-1
        //   0x40B127C4 subf. r28,r29,r28 / bgt 0x40B12818
        //   0x40B12818 lwz r30,0(r31) / cmpwi r30,0 / bne 0x40B127A8
        // The `bne` at 0x40B12820 is the loop back edge: if the head link at
        // [r31] never reaches 0 the walk never ends. Log the queue state, the
        // deadline comparison inputs and EE so it is visible whether the thread
        // is waiting for a decrementer tick it will never get (EE masked, DEC
        // expired) or walking a queue that never terminates.
        if (Current == 0x40B26440u || Current == 0x40B28054u) {
            static UINT32 DbgEntry = 0;
            if (DbgEntry < 6) {
                UINTN P;
                DbgEntry++;
                Print(L"  DBGENTRY[%d] @0x%08x LR=0x%08x SRR0=0x%08x "
                      L"SRR1=0x%08x MSR=0x%08x r3=0x%08x r1=0x%08x r4=0x%08x "
                      L"DEC=0x%08x\n",
                      (UINT32)DbgEntry, Current, g_PpcContext.Lr,
                      g_PpcContext.Srr0, g_PpcContext.Srr1, g_PpcContext.Msr,
                      g_PpcContext.Gpr[3], g_PpcContext.Gpr[1],
                      g_PpcContext.Gpr[4], g_PpcContext.Spr[SPR_DEC]);
                for (P = 0; P < 24 && P < TailCount; P++) {
                    UINTN Idx = (TailStart + 4096 - 1 - P) % 4096;
                    Print(L" %08x", TailPc[Idx]);
                    if ((P & 7) == 7) Print(L"\n      ");
                }
                Print(L"\n");
            }
        }
        if (Current == 0x40B67B60u) {
            static UINT32 DrPcProbe = 0;
            DrPcProbe++;
            if (DrPcProbe <= 3 || (DrPcProbe & 0x3FF) == 0) {
                Print(L"  DRPC[%u] 68Kpc(r24)=0x%08x op(r27)=0x%04x r30=0x%08x "
                      L"r31=0x%08x r1=0x%08x DEC=0x%08x\n",
                      (UINT32)DrPcProbe, g_PpcContext.Gpr[24],
                      g_PpcContext.Gpr[27] & 0xFFFF, g_PpcContext.Gpr[30],
                      g_PpcContext.Gpr[31], g_PpcContext.Gpr[1],
                      g_PpcContext.Spr[SPR_DEC]);
            }
        }
        if (Current == 0x40B12820u) {
            static UINT32 SpinProbe = 0;
            SpinProbe++;
            if (SpinProbe <= 2 || (SpinProbe & 0x3FFF) == 0) {
                UINTN P;
                UINT32 Node = g_PpcContext.Gpr[31];
                Print(L"  SPINWAIT[%u] @0x%08x LR=0x%08x MSR=0x%08x EE=%u "
                      L"r22=0x%08x r31=0x%08x [r22-4]=0x%08x [9CC0]=0x%08x "
                      L"[9FFC]=0x%08x\n",
                      (UINT32)SpinProbe, Current, g_PpcContext.Lr, g_PpcContext.Msr,
                      (UINT32)((g_PpcContext.Msr & PPC_MSR_EE) ? 1 : 0),
                      g_PpcContext.Gpr[22], Node, CpuRead32(0x9FFC),
                      CpuRead32(0x9CC0), CpuRead32(0x9FFC));
                for (P = 0; P < 8 && Node != 0 && Node < 0x01000000u; P++) {
                    Print(L"    chain[%u] 0x%08x -> 0x%08x (+4=0x%08x)\n",
                          (UINTN)P, Node, CpuRead32(Node), CpuRead32(Node + 4));
                    Node = CpuRead32(Node);
                }
                Print(L"    last PCs:");
                for (P = 0; P < 20 && P < TailCount; P++) {
                    UINTN Idx = (TailStart + 4096 - 1 - P) % 4096;
                    Print(L" %08x", TailPc[Idx]);
                    if ((P & 7) == 7) Print(L"\n      ");
                }
                Print(L"\n");
            }
        }
        if (Current == 0x40B24FDCu) {
            static UINT32 IdleTickProbe = 0;
            IdleTickProbe++;
            if (!g_MsrTraceArmed) {
                g_MsrTraceArmed = TRUE;
                Print(L"  MSRTRACE armed at idle-spin entry: MSR=0x%08x "
                      L"DEC=0x%08x SRR0=0x%08x SRR1=0x%08x\n",
                      g_PpcContext.Msr, g_PpcContext.Spr[SPR_DEC],
                      g_PpcContext.Srr0, g_PpcContext.Srr1);
            }
            // The idle loop spins ~30 times a second for the whole run, so
            // this sample is rare enough to keep the serial log readable.
            if (IdleTickProbe <= 3 || (IdleTickProbe & 0xFFFF) == 0) {
                Print(L"  IDLETICK[%u] PC=0x%08x Pend=0x%x EE=%u DECw=%u "
                      L"DECneg=%u Gate=%u DEC=0x%08x MSR=0x%08x r3=0x%08x "
                      L"r1=0x%08x r20=0x%08x\n",
                      (UINT32)IdleTickProbe, Current,
                      (UINT32)g_PpcContext.ExceptionPending,
                      (UINT32)((g_PpcContext.Msr & PPC_MSR_EE) ? 1 : 0),
                      (UINT32)g_PpcContext.DecrementerWritten,
                      (UINT32)g_PpcContext.DecrementerNegative,
                      (UINT32)g_BootDecGate,
                      g_PpcContext.Spr[SPR_DEC], g_PpcContext.Msr,
                      g_PpcContext.Gpr[3], g_PpcContext.Gpr[1],
                      g_PpcContext.Gpr[20]);
            }
        }
        if ((Executed % 250000) == 0) {
            UINTN T, Idx;
            Print(L"  TRAIL:");
            for (T = 0; T < 24 && T < TailCount; T++) {
                Idx = (TailStart + 4096 - 1 - T) % 4096;
                Print(L" %08x:%08x", TailPc[Idx], TailInst[Idx]);
            }
            Print(L"\n");
        }
        // SBODY: wide tracer over the whole NK idle dispatch tail. It also serves
        // as the placement probe for scheduler diagnostics: an exact-PC test
        // placed INSIDE this block fires on the expected iteration, while the
        // same test placed in the next basic block after it never fires even
        // though the trace ring proves the instruction executed. Keep new
        // scheduler probes inside this block.
        if (SchedBodyProbes < 96 && Current >= 0x40B22F18u && Current <= 0x40B22FC8u) {
            SchedBodyProbes++;
            // NK idle-class dispatch tail (0x40B22F90..0x40B22FC8):
            //   lwz r19,0x64c(r1); lbz r20,0x14(r30); rlwimi r19,r20,2,0x17,0x1d
            //   lis r20,1; ori r20,r20,0x2e88; add r20,r20,r19
            //   stb r21,0x17(r30); lwz r20,0(r20); add r20,r20,r19; mtlr r20; blr
            // r19 is a byte offset into the table at 0x12E88 and each slot holds
            // (entry - idx). The table is seeded once at DR bootstrap (see
            // IDLECLASS above), because only the OS task-creation phase fills it
            // and the emulated NK never reaches it: an all-zero table sends the
            // idle class to PC=0 and trips the 68K A-trap guard word.
            // Everything below is folded into this ONE Print call on purpose.
            // Statements appended after this block have empirically stopped
            // executing (the build-2 SPICK@SB/SPDEC@SB additions never fired even
            // though SBODY/SBTBL/TSDISP@SB/TSRD@SB all did), so any diagnostic
            // data we need must be evaluated as part of this expression, which is
            // guaranteed to run on the proven scheduler path.
            Print(L"  SBODY[%u] PC=0x%08x r1=0x%08x r19=0x%08x r20=0x%08x "
                  L"r30(ECB)=0x%08x idx=0x%02x prio=0x%02x LR=0x%08x "
                  L"|DR p16=0x%02x p17=0x%02x l8=0x%08x lC=0x%08x pc=0x%08x "
                  L"|CT 9FEC=0x%08x 9DAC=0x%08x "
                  L"|DT ACB8=0x%08x ACBC=0x%08x "
                  L"|R30l8=0x%08x R30lC=0x%08x "
                  L"|W0=0x%08x W1=0x%08x W2=0x%08x W3=0x%08x W4=0x%08x W5=0x%08x\n",
                  (UINT32)SchedBodyProbes, Current, g_PpcContext.Gpr[1],
                  g_PpcContext.Gpr[19], g_PpcContext.Gpr[20], g_PpcContext.Gpr[30],
                  (UINT32)(CpuRead32(g_PpcContext.Gpr[1] + 0x64C) & 0xFF),
                  (UINT32)(g_PpcContext.Gpr[30] ? PpcReadGuestByte(g_PpcContext.Gpr[30] + 0x14) : 0xFF),
                  g_PpcContext.Lr,
                  (UINT32)PpcReadGuestByte(0x0000B116u),
                  (UINT32)PpcReadGuestByte(0x0000B117u),
                  CpuRead32(0x0000B108u), CpuRead32(0x0000B10Cu),
                  CpuRead32(0x0000B2C4u),
                  CpuRead32(0x00009FECu), CpuRead32(0x00009DACu),
                  CpuRead32(0x0000ACB8u), CpuRead32(0x0000ACBCu),
                  g_PpcContext.Gpr[30] ? CpuRead32(g_PpcContext.Gpr[30] + 0x08) : 0,
                  g_PpcContext.Gpr[30] ? CpuRead32(g_PpcContext.Gpr[30] + 0x0C) : 0,
                  CpuRead32(0x40B22F18u), CpuRead32(0x40B22F1Cu),
                  CpuRead32(0x40B22F20u), CpuRead32(0x40B22F24u),
                  CpuRead32(0x40B22F28u), CpuRead32(0x40B22F2Cu));
            // The due/idle decision at 0x40B22F20-0x40B22F40 compares the KDP
            // idle-ECB deadline (r16:r17, loaded from [r30+0x38]/[r30+0x3c])
            // against "now" (r8:r9, built from TBL/TBU + the 0x3B9ACA00 epoch
            // bias at 0x40B22EF0). Print all four so we can tell which side the
            // comparison actually landed on at the failing dispatch.
            Print(L"  SBIDLE[%u] now=r8:r9=0x%08x:0x%08x "
                  L"deadline=r16:r17=0x%08x:0x%08x r18=0x%08x r21=0x%08x "
                  L"|KDPdlo=0x%08x KDPdhi=0x%08x idleDeadline=0x%08x:0x%08x\n",
                  (UINT32)SchedBodyProbes, g_PpcContext.Gpr[8],
                  g_PpcContext.Gpr[9], g_PpcContext.Gpr[16],
                  g_PpcContext.Gpr[17], g_PpcContext.Gpr[18],
                  g_PpcContext.Gpr[21],
                  CpuRead32(g_PpcContext.Gpr[18] - 0x2E8u),
                  CpuRead32(g_PpcContext.Gpr[18] - 0x2E4u),
                   CpuRead32(g_PpcContext.Gpr[18] - 0x320u + 0x38u),
                   CpuRead32(g_PpcContext.Gpr[18] - 0x320u + 0x3Cu));
            // ---- Fix B: idle-context run-queue head was never built ----
            // MakeReady (0x40B22D44) ran only in the DR frame (r1=0xA000),
            // producing sentinel 0x957C + head [0x9584]=0x957C. The scheduler
            // then rotates to the idle/exception frame (r1=0x77E0) and reads
            // its own head [r1-0xA7C]=0x6D64, which is still 0 -> the idle
            // task's queue is treated as absent and the now>idleDeadline
            // dispatch crashes. Mirror MakeReady's construction for the idle
            // frame: copy the DR sentinel block and relink it in place. This
            // replicates what the ROM's own idle-task creation would have
            // produced, without hardcoding any task contents.
            if (SchedBodyProbes == 1) {
                UINT32 IdleR1 = g_PpcContext.Gpr[1];
                UINT32 IdleHead = IdleR1 - 0xA7Cu;
                UINT32 IdleSent = IdleR1 - 0xA84u;
                UINT32 DrR1 = 0x0000A000u;
                UINT32 DrHead = DrR1 - 0xA7Cu;   // 0x9584
                UINT32 DrSent = DrR1 - 0xA84u;   // 0x957C
                UINT32 Wi;
                if (IdleR1 != DrR1 && CpuRead32(IdleHead) == 0 &&
                    CpuRead32(DrHead) == DrSent) {
                    for (Wi = 0; Wi < 0x40; Wi++) {
                        UINT8 B = PpcReadGuestByte(DrSent + Wi);
                        g_WriteByte(IdleSent + Wi, B);
                    }
                    // Relink any self-referential words (64-bit-safe: words).
                    for (Wi = 0; Wi < 0x40; Wi += 4) {
                        UINT32 Wv = CpuRead32(IdleSent + Wi);
                        if (Wv == DrHead) Wv = IdleHead;
                        if (Wv == DrSent) Wv = IdleSent;
                        g_WriteByte(IdleSent + Wi + 0, (UINT8)(Wv >> 24));
                        g_WriteByte(IdleSent + Wi + 1, (UINT8)(Wv >> 16));
                        g_WriteByte(IdleSent + Wi + 2, (UINT8)(Wv >> 8));
                        g_WriteByte(IdleSent + Wi + 3, (UINT8)Wv);
                    }
                    g_WriteByte(IdleHead + 0, (UINT8)(IdleSent >> 24));
                    g_WriteByte(IdleHead + 1, (UINT8)(IdleSent >> 16));
                    g_WriteByte(IdleHead + 2, (UINT8)(IdleSent >> 8));
                    g_WriteByte(IdleHead + 3, (UINT8)IdleSent);
                    Print(L"  FIXB idleR1=0x%08x head[0x%08x]<-0x%08x "
                          L"sent[0x%08x] dSent[0x%08x] drHead=0x%08x\n",
                          IdleR1, IdleHead, IdleSent, IdleSent, DrSent, DrHead);
                }
            }
            // NOTE: only statements up to the TSRD@SB block are reliably
            // executed in this if-body; anything appended after it is laid out
            // in a block that never runs (verified: SBODY[1..20] and SBODY[29]
            // are provably visited, yet SPICK@SB/SPDEC@SB never fire). Keep new
            // diagnostics in this early position.
            //
            // Dump the scheduler's real code so the task-selection logic can be
            // disassembled offline. The ROM file on disk does NOT match guest
            // memory (the image is decoded/patched at load), so runtime bytes
            // are the only reliable source.
            if (SchedBodyProbes <= 2) {
                // Low-RAM write census: which 4 KB pages of the first 128 KB did
                // the boot actually initialise, and who wrote each one first?
                // Page 0x12 (0x12000-0x12FFF) holds the dispatch table at
                // 0x12E88. If it is absent from this census the NK's low-memory
                // init never covered it, which would explain the dead dispatch.
                UINT32 P, Printed = 0;
                Print(L"  LOWCENSUS 0x00000-0x1FFFF (aligned 32-bit writes):\n");
                for (P = 0; P < LOW_CENSUS_PAGES; P++) {
                    if (g_LowPageWrites[P] != 0) {
                        Printed++;
                        Print(L"   page 0x%05x writes=%-9u first=0x%08x "
                              L"@PC=0x%08x\n",
                              P * 0x1000u, g_LowPageWrites[P],
                              g_LowPageFirstAddr[P], g_LowPageFirstPc[P]);
                    }
                }
                Print(L"  LOWCENSUS pages_written=%u of %u; "
                      L"page0x12(0x12000)=%u\n",
                      (UINT32)Printed, (UINT32)LOW_CENSUS_PAGES,
                      g_LowPageWrites[0x12]);
                // Dump the neighbourhood of the dispatch table to see whether it
                // holds plausible table data that simply is not being indexed.
                {
                    UINT32 Q;
                    for (Q = 0; Q < 0x40; Q += 4) {
                        Print(L"  NEARTAB [0x%08x]=0x%08x\n",
                              0x00012E40u + Q, CpuRead32(0x00012E40u + Q));
                    }
                }
                // Dump the low-memory init loop at the ROM reset vector. The
                // census shows its first writer is 0x40B10058/0x40B1007C and that
                // it covers only 0x00000-0x0BFFF, stopping 20 KB short of the
                // dispatch table at 0x12E88. Its bound is what decides whether
                // this is a too-small init range or a misdirected pointer.
                {
                    UINT32 Q;
                    for (Q = 0; Q < 0xC0; Q += 4) {
                        Print(L"  INITLOOP 0x%08x=0x%08x\n",
                              0x40B10000u + Q, CpuRead32(0x40B10000u + Q));
                    }
                }
                // The scheduler branches on priority BEFORE touching the table:
                //   cmplwi r20, 9 / bgel 0x40B22D40
                // so tasks with priority >= 9 take a completely different
                // dispatch path that may not need the 0x12E88 table at all. The
                // DR task's priority (ECB+0x14) reads 0, which is what forces it
                // down the broken table path. Dump the >=9 path to see whether it
                // is self-contained.
                {
                    UINT32 Q;
                    for (Q = 0; Q < 0x100; Q += 4) {
                        Print(L"  PRI9HI 0x%08x=0x%08x\n",
                              0x40B22D40u + Q, CpuRead32(0x40B22D40u + Q));
                    }
                }
                // Dump the EXACT dispatch bytes. An earlier note claimed a
                // `bgel` to 0x40B22D40 on priority >= 9, but 0x40B22FA0 is
                // `lis r20,1`, leaving no room for a branch there, so that
                // instruction sequence must be re-derived from bytes rather than
                // trusted. Also dump the MakeReady sentinel region.
                {
                    UINT32 Q;
                    for (Q = 0; Q < 0x80; Q += 4) {
                        Print(L"  DISPATCH 0x%08x=0x%08x\n",
                              0x40B22F54u + Q, CpuRead32(0x40B22F54u + Q));
                    }
                }
                // NK self-patch hunt. 0x40B1AEF4/0x40B1AEF8 are documented as a
                // site the NK relocates. Dump that region to learn the patch
                // record format, and scan runtime ROM for the code that
                // materialises its address (lis rX,0x40B1 + ori rX,0xAEF4) to
                // locate the patch driver.
                {
                    UINT32 Q;
                    for (Q = 0; Q < 0xC0; Q += 4) {
                        Print(L"  PATCHSITE 0x%08x=0x%08x\n",
                              0x40B1AE80u + Q, CpuRead32(0x40B1AE80u + Q));
                    }
                }
                {
                    UINT32 A2, Hit = 0;
                    for (A2 = 0x40B10000u; A2 < 0x40F10000u; A2 += 4) {
                        UINT32 Wv = CpuRead32(A2);
                        UINT32 Op = Wv >> 26;
                        UINT32 Simm = Wv & 0xFFFFu;
                        if ((Op == 24 && Simm == 0xAEF4u) ||
                            (Op == 15 && Simm == 0x40B1u)) {
                            Hit++;
                        }
                    }
                    Print(L"  PATCHSCAN done hits=%u\n", (UINT32)Hit);
                }
                // Dump the scheduler *entry* (0x40B22EE0-0x40B22F54), i.e. the
                // code before sched_body.txt's 0x40B22F2C window. This is where
                // r30 (curTask) is loaded and where any KDP-0x309 idle-flag test
                // would live. Capstone over this window answers both offline.
                {
                    UINT32 Q;
                    for (Q = 0; Q < 0x80; Q += 4) {
                        Print(L"  SCHEDENT 0x%08x=0x%08x\n",
                              0x40B22EE0u + Q, CpuRead32(0x40B22EE0u + Q));
                    }
                }
                // Find every runtime ROM instruction whose 16-bit load/store
                // displacement is -0x309, i.e. a reference to KDP-0x309. The
                // low-16 mask is an unambiguous filter (no displacement decode
                // needed), and the handful of hits can be disassembled offline.
                {
                    UINT32 A3, H3 = 0;
                    for (A3 = 0x40B10000u; A3 < 0x40F10000u; A3 += 4) {
                        if ((CpuRead32(A3) & 0xFFFFu) == 0xFCF7u) {
                            H3++;
                        }
                    }
                        Print(L"  KDP309SCAN done hits=%u mkrdy_calls=%u\n",
                              (UINT32)H3, (UINT32)g_MkrdyCalls);
                    }
                    // Who supplies r1? The scheduler reads its run-queue head
                    // from [r1-0xA7C], and we see r1=0xA000 during MakeReady but
                    // r1=0x77E0 at dispatch. SYSDISP showed SPRG1==0x77E0, so
                    // find the mtspr/mfspr of SPR 273 (0x111). PowerPC splits the
                    // SPR field across bits 11-15 (low 5) and 16-20 (high 5):
                    //   SPR = ((w>>16)&0x1F) | (((w>>11)&0x1F)<<5)
                    // XO 26 = mtspr, XO 27 = mfspr.
                    {
                        UINT32 A4, H4 = 0;
                        for (A4 = 0x40B10000u; A4 < 0x40F10000u; A4 += 4) {
                            UINT32 W4 = CpuRead32(A4);
                            UINT32 Spr;
                            if ((W4 >> 26) != 31u) { continue; }
                            Spr = ((W4 >> 16) & 0x1Fu) |
                                  (((W4 >> 11) & 0x1Fu) << 5);
                            if (Spr != 0x111u) { continue; }
                            H4++;
                        }
                        Print(L"  SPRG1SCAN done hits=%u\n", (UINT32)H4);
                    }
                    // Throughput check: the idle deadline (0x6CEC8) took ~816 s to
                    // expire, yet TBL advances PPC_TIMEBASE_SCALE (4) per
                    // instruction, so it "should" have expired in milliseconds.
                    // Print the raw TB pair and the executed-instruction count at
                    // the same instant so the implied instructions/sec is
                    // unambiguous.
                    Print(L"  TBRATE TBL=0x%08x TBU=0x%08x TicksToDeadline=0x%08x "
                          L"expectedInstr=%u scale=%u\n",
                          g_PpcContext.TimeBaseL, g_PpcContext.TimeBaseH,
                          0x0006CEC8u - g_PpcContext.TimeBaseL,
                          (0x0006CEC8u - g_PpcContext.TimeBaseL)
                              / PPC_TIMEBASE_SCALE,
                          (UINT32)PPC_TIMEBASE_SCALE);
                // r18 is the NK's KDP base (mfspr r18,SPRG0 @0x40B22EB0). The
                // scheduler derives curTask from KDP-0x320 (addi r30,r18,-0x320
                // @0x40B22F1C) and the idle flag from KDP-0x309, so dump the
                // KDP neighbourhood around both, the two per-context run-queue
                // head slots, and the sentinel MakeReady built in the DR frame.
                {
                    UINT32 KD = g_PpcContext.Gpr[18], Q;
                    Print(L"  KDPBASE r18=0x%08x [r18]=0x%08x "
                          L"flag@0x%08x=0x%02x curTask@0x%08x=0x%08x\n",
                          KD, CpuRead32(KD), KD - 0x309u,
                          (UINT32)PpcReadGuestByte(KD - 0x309u),
                          KD - 0x320u, CpuRead32(KD - 0x320u));
                    for (Q = 0; Q < 0x80; Q += 4) {
                        Print(L"  KDPW 0x%08x=0x%08x\n",
                              KD - 0x340u + Q, CpuRead32(KD - 0x340u + Q));
                    }
                    // idle frame (r1=0x77E0) vs DR frame (r1=0xA000) queue heads
                    Print(L"  QUEUE idle(0x6D64)=0x%08x dr(0x9584)=0x%08x "
                          L"drsentinel(0x957C)=0x%08x\n",
                          CpuRead32(0x6D64u), CpuRead32(0x9584u),
                          CpuRead32(0x957Cu));
                    for (Q = 0; Q < 0x44; Q += 4) {
                        Print(L"  SENTDR 0x%08x=0x%08x\n",
                              0x957Cu + Q, CpuRead32(0x957Cu + Q));
                    }
                    // The idle flag is written at 0x40B23024 and read back at
                    // 0x40B23084; dump that whole window for offline disassembly.
                    for (Q = 0; Q < 0x108; Q += 4) {
                        Print(L"  FLAGWIN 0x%08x=0x%08x\n",
                              0x40B22FFCu + Q, CpuRead32(0x40B22FFCu + Q));
                    }
                }
            }
            if (SchedBodyProbes == 1) {
                // The ROM on disk does not match guest memory (the image is
                // decoded at load), so the enqueue path for the run-queue head
                // at [rX-0xA7C] can only be found by scanning runtime memory.
                // PowerPC load/store D is the low 16 bits; opcode 32=lwz,
                // 34=lwzu, 36=stw, 38=stwu. Scan two displacements of interest:
                //   D=0xF584 (-0xA7C) = scheduler run-queue head slot
                //   D=0xFDAC (-0x254) = KDP curTask slot
                UINT32 A, Hits = 0;
                for (A = 0x40B10000u; A < 0x40F10000u; A += 4) {
                    UINT32 Wv = CpuRead32(A);
                    if ((Wv & 0xFFFFu) == 0xF584u) {
                        Hits++;
                    }
                }
                Print(L"  QHEADSCAN done hits=%u\n", (UINT32)Hits);
            }
            if (SchedBodyProbes == 8 || SchedBodyProbes == 18 || SchedBodyProbes == 28
                || SchedBodyProbes == 58 || SchedBodyProbes == 68 || SchedBodyProbes == 78) {
                UINT32 TsD;
                for (TsD = 0; TsD < 16; TsD += 4) {
                    Print(L"  SBTBL   [+%02x]=0x%08x 0x%08x 0x%08x 0x%08x\n",
                          TsD * 4,
                          CpuRead32(0x00012E88u + TsD * 4),
                          CpuRead32(0x00012E88u + (TsD + 1) * 4),
                          CpuRead32(0x00012E88u + (TsD + 2) * 4),
                          CpuRead32(0x00012E88u + (TsD + 3) * 4));
                }
            }
            // Piggyback the dispatch/table-load state capture onto the SBODY
            // block itself. The standalone exact-PC probes (TSIDLE/TSRD/SPDEC)
            // sit in later basic blocks that provably never emit, yet SBODY
            // demonstrably fires on the SAME iterations at these exact PCs.
            // Capturing the state here rides the proven SBODY Print path and
            // therefore yields trustworthy data for the idle-class dispatch.
            // Piggyback the SPDEC/SPICK wake/sleep + ECB-selection probes
            // onto the working SBODY path. These tell us which ECB the
            // scheduler selects each pass and whether the DR task (0xB100,
            // 68K pc saved) is ever runnable or is perpetually slept.
        }
        // 2nd-call decision point in NKCreateAddressSpaceSub: after the first
        // 0x40b1fbec call built the low AREA, the split logic reaches here
        // (0x40B1F61C, reliable fall-through) with live r24/r31/r15/r16/r17 just
        // before bl 0x40b1fbec. Capture the descriptor state that then fails.
        if (Current == 0x40B1F61C) {
            static UINTN NkPanicProbe = 0;
            if (NkPanicProbe < 3) {
                NkPanicProbe++;
                UINT32 K = g_PpcContext.Gpr[1];
                UINT32 R31 = g_PpcContext.Gpr[31];
                UINT32 R24 = g_PpcContext.Gpr[24];
                UINT32 SixC = CpuRead32(R31 + 0x6C);
                Print(L"  NKPTEG[%u] @0x%08x LR=0x%08x r15=0x%08x r16=0x%08x r17=0x%08x\n",
                      (UINT32)NkPanicProbe, Current, g_PpcContext.Lr,
                      g_PpcContext.Gpr[15], g_PpcContext.Gpr[16], g_PpcContext.Gpr[17]);
                Print(L"  NKPTEG   [r1-0x270](saved)=0x%08x r1=0x%08x r24=0x%08x "
                      L"[r31+6c]=0x%08x\n",
                      (K >= 0x1000u) ? CpuRead32(K - 0x270) : 0, K, R24, SixC);
                Print(L"  NKPTEG   r31(0x%08x):", R31);
                {
                    UINTN I;
                    for (I = 0; I < 8; I++) Print(L" %08x", CpuRead32(R31 + (UINT32)(I * 4)));
                }
                Print(L"\n  NKPTEG   r24(0x%08x):", R24);
                {
                    UINTN I;
                    for (I = 0; I < 8; I++) Print(L" %08x", CpuRead32(R24 + (UINT32)(I * 4)));
                }
                if (SixC && SixC >= 0x40B00000u) {
                    Print(L"  NKPTEG   [6c]={%08x %08x %08x %08x}\n",
                          CpuRead32(SixC), CpuRead32(SixC + 4),
                          CpuRead32(SixC + 8), CpuRead32(SixC + 0xC));
                } else {
                    Print(L"\n");
                }
            }
        }
        if (Current == 0x40B272E0 || Current == 0x40B272EC ||
            Current == 0x40B27304 || Current == 0x40B2730C) {
            static UINTN NkPanicEntry = 0;
            if (NkPanicEntry++ < 2) {
                Print(L"  NKPANIC@0x%08x r3=0x%08x r4=0x%08x r8=0x%08x r9=0x%08x "
                      L"r1=0x%08x LR=0x%08x\n",
                      Current, g_PpcContext.Gpr[3], g_PpcContext.Gpr[4],
                      g_PpcContext.Gpr[8], g_PpcContext.Gpr[9],
                      g_PpcContext.Gpr[1], g_PpcContext.Lr);
                UINT32 Msg = g_PpcContext.Gpr[3];
                if (Msg && g_PpcContext.Spr[272] &&
                    Msg < g_PpcContext.Spr[272]) {
                    UINT8 B[64];
                    UINTN n = 0;
                    while (n < 63) {
                        B[n] = PpcReadGuestByte(Msg + n);
                        if (B[n] == 0) break;
                        n++;
                    }
                    B[n] = 0;
                    Print(L"  NKPANIC   msg(%08x)=\"", Msg);
                    for (UINTN i = 0; i < n; i++) Print(L"%c", B[i]);
                    Print(L"\"\n");
                }
            }
        }
        {
            // Boot-proc teardown loop (head 0x40B12F78). r8 = frame base,
            // task = [r8-8]. The loop only leaves via 0x40B12FC8 `bf cr1.eq`
            // NOT taken, i.e. when (u8)(r7>>24) == 12 (0x0C); both restart
            // branches otherwise converge on 0x40B131F0 -> b 0x40B1EB3C.
            // Two surgical shims get the status byte to 0x0C:
            //   0x40B1484C  nop the branch so the formula path is taken
            //   0x40B14850  r8_in 4 -> 0xE8, which the rlwinm/addi/rlwnm chain
            //                turns into code==0x0C at 0x40B12AC8
            if (Current == 0x40B14850u) {
                if (g_PpcContext.Gpr[8] == 4) {
                    g_PpcContext.Gpr[8] = 0xE8u; // gives code==0x0C
                }
            }
            if (Current == 0x40B12F78u) {
                static UINTN Patched1484C = 0;
                if (Patched1484C == 0) {
                    CpuWrite32(0x40B1484Cu, 0x38000000u); // addi r0,r0,0
                    Patched1484C = 1;
                }
            }
            // The continue target, taken when code==0x0C.
            if (Current == 0x40B1304Cu) {
                Print(L"  CONT reached 0x40B1304C r7=%08x r31=%08x r1=0x%08x\n",
                      g_PpcContext.Gpr[7], g_PpcContext.Gpr[31],
                      g_PpcContext.Gpr[1]);
            }
        }
        {
            static UINTN CodedumpDone = 0;
            if (!CodedumpDone && Current == 0x40B272E0u) {
                UINTN Region;
                CodedumpDone = 1;
                for (Region = 0; Region < 8; Region++) {
static const UINT32 Ranges[8][2] = {
                        { 0x40B13D40u, 0x40B13E40u },
                        { 0x40B14704u, 0x40B14870u },
                        { 0x40B12C40u, 0x40B12CE0u },
                        { 0x40B12A80u, 0x40B12B00u },
                        { 0x40B146A0u, 0x40B14740u },
                        { 0x40B12F40u, 0x40B12F90u },
                        { 0x40B12F90u, 0x40B13040u },
                    };
                    UINT32 Lo = Ranges[Region][0];
                    UINT32 Hi = Ranges[Region][1];
                    UINT32 A;
                    Print(L"  CDUMP 0x%08x..0x%08x:\n", Lo, Hi);
                    for (A = Lo; A < Hi; A += 16) {
                        CHAR16 M0[48], M1[48], M2[48], M3[48];
                        PpcDecodeInstruction(CpuRead32(A), M0, sizeof(M0));
                        PpcDecodeInstruction(CpuRead32(A + 4), M1, sizeof(M1));
                        PpcDecodeInstruction(CpuRead32(A + 8), M2, sizeof(M2));
                        PpcDecodeInstruction(CpuRead32(A + 12), M3, sizeof(M3));
                        Print(L"   %08x: %08x %-13s | %08x %-13s | %08x %-13s | %08x %-13s\n",
                              A, CpuRead32(A), M0, CpuRead32(A + 4), M1,
                              CpuRead32(A + 8), M2, CpuRead32(A + 12), M3);
                    }
                }
                {
                    UINT32 Sp = g_PpcContext.Gpr[1];
                    UINTN Depth;
                    Print(L"  CDUMP stack back-chain from SP=0x%08x (LR=0x%08x):\n",
                          Sp, g_PpcContext.Lr);
                    for (Depth = 0; Depth < 12 && Sp >= 0x1000 && Sp < 0x10000000; Depth++) {
                        UINT32 Next = CpuRead32(Sp);
                        UINT32 Ret = CpuRead32(Sp + 4);
                        Print(L"   [%2u] SP=%08x next=%08x ret=%08x\n", Depth, Sp, Next, Ret);
                        if (Next <= Sp) break;
                        Sp = Next;
                    }
                }
                {
                    UINT32 A;
                    Print(L"  CDUMP mem 0x7B00..0x7B80 (r8=0x%08x):\n", 0x7B40u);
                    for (A = 0x7B00u; A < 0x7B80u; A += 16) {
                        Print(L"   %08x: %08x %08x %08x %08x\n", A,
                              CpuRead32(A), CpuRead32(A + 4),
                              CpuRead32(A + 8), CpuRead32(A + 12));
                    }
                }
            }
        }
        if (PcsDumped == 0 && (Current == 0x40B2751C || Current == 0x40B27530 || Current == 0x40B27540)) {
            UINT32 Ewa = g_PpcContext.Spr[272];
            UINT32 Kdp = CpuRead32(Ewa - 4);
            PcsDumped = 1;
            Print(L"  PANICTAIL last %d PCs into dead-loop:\n",
                  (UINTN)(TailCount < 300 ? TailCount : 300));
            for (UINTN TT = 0; TT < 300 && TT < TailCount; TT++) {
                UINTN Idx = (TailStart + 4096 - 1 - TT) % 4096;
                CHAR16 Mn[48];
                PpcDecodeInstruction(TailInst[Idx], Mn, sizeof(Mn));
                Print(L"   [%02u] pc=0x%08x op=%08x  %s\n",
                      (UINTN)TT + 1, TailPc[Idx], TailInst[Idx], Mn);
            }
            Print(L"  PANICDUMP EWA=0x%08x KDP=0x%08x [EWA-4]=0x%08x\n", Ewa, Kdp, CpuRead32(Ewa - 4));
            Print(L"  PANICDUMP saved r0-r11: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
                  CpuRead32(Kdp+0x700), CpuRead32(Kdp+0x704), CpuRead32(Kdp+0x708),
                  CpuRead32(Kdp+0x70c), CpuRead32(Kdp+0x710), CpuRead32(Kdp+0x714),
                  CpuRead32(Kdp+0x718), CpuRead32(Kdp+0x71c), CpuRead32(Kdp+0x720),
                  CpuRead32(Kdp+0x724), CpuRead32(Kdp+0x728), CpuRead32(Kdp+0x72c));
            Print(L"  PANICDUMP saved r12-r23: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
                  CpuRead32(Kdp+0x730), CpuRead32(Kdp+0x734), CpuRead32(Kdp+0x738),
                  CpuRead32(Kdp+0x73c), CpuRead32(Kdp+0x740), CpuRead32(Kdp+0x744),
                  CpuRead32(Kdp+0x748), CpuRead32(Kdp+0x74c), CpuRead32(Kdp+0x750),
                  CpuRead32(Kdp+0x754), CpuRead32(Kdp+0x758), CpuRead32(Kdp+0x75c));
            Print(L"  PANICDUMP saved r24-r31: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                  CpuRead32(Kdp+0x760), CpuRead32(Kdp+0x764), CpuRead32(Kdp+0x768),
                  CpuRead32(Kdp+0x76c), CpuRead32(Kdp+0x770), CpuRead32(Kdp+0x774),
                  CpuRead32(Kdp+0x778), CpuRead32(Kdp+0x77c));
            Print(L"  PANICDUMP CR=0x%08x XER=0x%08x CTR=0x%08x LR=0x%08x PVR=0x%08x DSISR=0x%08x DAR=0x%08x\n",
                  CpuRead32(Kdp+0x780), CpuRead32(Kdp+0x788), CpuRead32(Kdp+0x790),
                  CpuRead32(Kdp+0x78c), CpuRead32(Kdp+0x794), CpuRead32(Kdp+0x798),
                  CpuRead32(Kdp+0x79c));
            Print(L"  PANICDUMP TBU=0x%08x TBL=0x%08x DEC=0x%08x SDR1=0x%08x SRR0=0x%08x SRR1=0x%08x MSR=0x%08x\n",
                  CpuRead32(Kdp+0x7a0), CpuRead32(Kdp+0x7a4), CpuRead32(Kdp+0x7a8),
                  CpuRead32(Kdp+0x7b0), CpuRead32(Kdp+0x7b4), CpuRead32(Kdp+0x7b8),
                  CpuRead32(Kdp+0x7bc));
            Print(L"  PANICDUMP TerminationCaller[KDP+0x904]=0x%08x [KDP+0x900]=0x%08x [KDP+0x908]=0x%08x\n",
                  CpuRead32(Kdp+0x904), CpuRead32(Kdp+0x900), CpuRead32(Kdp+0x908));
            Print(L"  PANICDUMP NoIdeaR23[KDP-0x900]=0x%08x OldKDP[KDP+0x5a0]=0x%08x [KDP+0x5a4]=0x%08x [KDP+0x648]=0x%08x [KDP+0x64c]=0x%08x\n",
                  CpuRead32(Kdp-0x900), CpuRead32(Kdp+0x5a0), CpuRead32(Kdp+0x5a4),
                  CpuRead32(Kdp+0x648), CpuRead32(Kdp+0x64c));
            Print(L"  PANICDUMP pool FreePool[KDP-0xAB0]=0x%08x FirstSeg[KDP-0xAA0]=0x%08x FirstSegLogi[KDP-0xA9C]=0x%08x\n",
                  CpuRead32(Kdp-0xAB0), CpuRead32(Kdp-0xAA0), CpuRead32(Kdp-0xA9C));
            Print(L"  PANICPOOL FreePool LLL @0x9548:\n");
            {
                UINT32 A;
                for (A = 0x9548; A < 0x9568; A += 16) {
                    Print(L"    0x%08x: %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4), CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
            }
            Print(L"  PANICPOOL first segment begin @0x2FE0:\n");
            {
                UINT32 A;
                for (A = 0x2FE0; A < 0x3050; A += 16) {
                    Print(L"    0x%08x: %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4), CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
            }
            Print(L"  PANICPOOL first segment end @0x9FC0..0xA010:\n");
            {
                UINT32 A;
                for (A = 0x9FC0; A < 0xA010; A += 16) {
                    Print(L"    0x%08x: %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4), CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
            }
            Print(L"  PANICPOOL cgrp block @0x8C40..0x8CB8:\n");
            {
                UINT32 A;
                for (A = 0x8C40; A < 0x8CB8; A += 16) {
                    Print(L"    0x%08x: %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4), CpuRead32(A + 8), CpuRead32(A + 0xC));
                }
            }
            Print(L"  PANICDUMP mem@0x8C00..0x8D00:\n");
            {
                UINT32 T;
                for (T = 0x8C00; T < 0x8D00; T += 16) {
                    Print(L"    0x%08x: %08x %08x %08x %08x\n",
                          T, CpuRead32(T), CpuRead32(T + 4), CpuRead32(T + 8), CpuRead32(T + 0xC));
                }
            }
            Print(L"  PANICROM (NKCreateAddressSpaceSub region):\n");
            {
                UINT32 A;
                for (A = 0x40B1F000; A < 0x40B1FC00; A += 16) {
                    Print(L"  ROM[0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
            }
            Print(L"  PANICROM (InitPool region 0x40B10F00):\n");
            {
                UINT32 A;
                for (A = 0x40B10F00; A < 0x40B11200; A += 16) {
                    Print(L"  ROM[0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
            }
            Print(L"  PANICROM (PoolAllocClear/InitPool region 0x40B22600):\n");
            {
                UINT32 A;
                for (A = 0x40B22600; A < 0x40B22A00; A += 16) {
                    Print(L"  ROM[0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
            }
            Print(L"  PANICROM (system-AS creation 0x40B11B00):\n");
            {
                UINT32 A;
                for (A = 0x40B11B00; A < 0x40B11E60; A += 16) {
                    Print(L"  ROM[0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
            }
            Print(L"  PANICDUMP live r1=0x%08x r8=0x%08x r28=0x%08x r29=0x%08x r30=0x%08x r31=0x%08x LR=0x%08x\n",
                  g_PpcContext.Gpr[1], g_PpcContext.Gpr[8], g_PpcContext.Gpr[28],
                  g_PpcContext.Gpr[29], g_PpcContext.Gpr[30], g_PpcContext.Gpr[31],
                  g_PpcContext.Lr);
            Print(L"  PANICROM (message + dead-loop region 0x40B10600):\n");
            {
                UINT32 A;
                for (A = 0x40B10600; A < 0x40B10900; A += 16) {
                    Print(L"  ROM[0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
            }
            Print(L"  PANICROM (panic handler region 0x40B26300):\n");
            {
                UINT32 A;
                for (A = 0x40B26300; A < 0x40B27600; A += 16) {
                    Print(L"  ROM[0x%08x] %08x %08x %08x %08x\n",
                          A, CpuRead32(A), CpuRead32(A + 4),
                          CpuRead32(A + 8), CpuRead32(A + 12));
                }
            }
        }
        // Log EVERY nanodebugger (Termination) entry with its caller so we can
        // see each fatal check the guest hits as boot progresses. r29 is loaded
        // from LR (the caller's return address) at 0x40B272F8; [KDP+0x904] holds
        // the same value once stored. The 'g' handler's optional context
        // re-save (0x40B27A90 -> Termination) shows up here as caller 0x40B27A94.
        // Debugger-jump trampoline (0x40B1F380: b 0x40B272E0). Both allocator
        // failure checks converge here with live descriptors:
        //   site A 0x40B1F618 bltl after subf. r16,[r24+24]-[r31+24]
        //   site B 0x40B1F67C blel after saved-[r24+28]
        // Dump both descriptor structs so we can see which field trips.
        if (DbgJumpDumps < 12 && Current == 0x40B1F380u) {
            UINT32 R24 = g_PpcContext.Gpr[24];
            UINT32 R31 = g_PpcContext.Gpr[31];
            DbgJumpDumps++;
            Print(L"  DBGJUMP[%d] LR=0x%08x r15=%08x r16=%08x r17=%08x r8=%08x\n",
                  DbgJumpDumps, g_PpcContext.Lr,
                  g_PpcContext.Gpr[15], g_PpcContext.Gpr[16],
                  g_PpcContext.Gpr[17], g_PpcContext.Gpr[8]);
            Print(L"    r24=0x%08x:", R24);
            {
                UINTN I;
                for (I = 0; I < 16; I++) {
                    Print(L" %08x", CpuRead32(R24 + (UINT32)(I * 4)));
                }
            }
            Print(L"\n    r31=0x%08x:", R31);
            {
                UINTN I;
                for (I = 0; I < 16; I++) {
                    Print(L" %08x", CpuRead32(R31 + (UINT32)(I * 4)));
                }
            }
            Print(L"\n");
        }
        // Physical-map walker diagnostics:
        //  AREANEW: a fresh AREA gets its start stored (0x40B1F598).
        //  AREALOOK: overlap lookup result vs the new area (0x40B1F5FC).
        // Dump the raw stack range-table the walker consumes (r27 = r1+0x78,
        // entries are 8 bytes starting at r27+8).
        if (WalkTabDumps < 3 && Current == 0x40B1F40Cu) {
            UINTN I;
            WalkTabDumps++;
            Print(L"  WALKTAB[%d] r26=%08x r27=%08x table:\n",
                  WalkTabDumps, g_PpcContext.Gpr[26], g_PpcContext.Gpr[27]);
            for (I = 0; I < 56; I++) {
                UINT32 Slot = g_PpcContext.Gpr[27] + 8 + (UINT32)(I * 8);
                Print(L"    +%03x: %04x %04x %08x\n",
                      (UINTN)(I * 8),
                      (CpuRead32(Slot) >> 16) & 0xFFFF,
                      CpuRead32(Slot) & 0xFFFF,
                      CpuRead32(Slot + 4));
                if ((I & 7) == 7) {
                    // keep lines grouped
                }
            }
        }
        if (ParserFeed == 0xFFFFFFFFu) ParserFeed = 0u;
        if (ParserFeed < 4u && g_NkAutoResumeDone != 0u &&
            Current == 0x40B2689C && g_PpcContext.Lr == 0x40B27590u &&
            g_SccRxFifoHead == g_SccRxFifoTail && !g_SccRxPending) {
            ParserFeed++;
            PpcIntCtrlInstall();
            Print(L"  PFEED[%u] at PC=0x%08x r1=0x%08x LR=0x%08x\n",
                  (UINTN)ParserFeed - 1, (UINTN)Current,
                  (UINTN)g_PpcContext.Gpr[1], (UINTN)g_PpcContext.Lr);
            PpcSccPutChar('g');
            PpcSccPutChar(0x0D);
        }
        // Caller emit loop: r21 = phys cursor, r22 = pages remaining.
        // Auto-answer the nanodebugger wait loop: the first resume is gated on
        // the late 0x40B265CC park, then a bounded number of follow-up resumes
        // cover the GETCH wait sites after the emulated reset. Each feed is a
        // single 'g' CR queued only while the SCC Rx FIFO is empty. The cap
        // prevents a pathological re-panic loop from flooding the log.
        if (AutoResumed < 3 &&
            ((AutoResumed == 0u && Current == 0x40B265CCu &&
              Executed >= 130000u &&
              CpuRead32 (g_PpcContext.Gpr[1] + 0xEDCu) == 1u) ||
             (AutoResumed >= 1u &&
              (Current == 0x40B2751Cu || Current == 0x40B26548u ||
               Current == 0x40B26560u || Current == 0x40B2656Cu ||
               Current == 0x40B265CCu || Current == 0x40B268D4u ||
               Current == 0x40B27534u))) &&
            g_SccRxFifoHead == g_SccRxFifoTail && AutoResumeArmed) {
            AutoResumed++;
            // The DR console is interrupt-driven: woken only when the SCC Rx
            // interrupt wakes it. Install the controller base (idempotent) so
            // the queued bytes can actually be delivered via vector 0x500.
            PpcIntCtrlInstall();
            Print(L"  AUTORESUME[%d] queued 'g' CR at PC=0x%08x r1=0x%08x LR=0x%08x\n",
                  AutoResumed, Current, g_PpcContext.Gpr[1], g_PpcContext.Lr);
            AutoResumeArmed = FALSE;
            PpcSccPutChar('g');
            PpcSccPutChar(0x0D);
            g_NkAutoResumeDone = 1;
        }
        // Re-arm the AUTORESUME latch after the queued bytes have been fully
        // consumed (FIFO drained back to empty), so the next park triggers one
        // feed rather than flooding the SCC with a burst every loop iteration.
        // Track the drain explicitly (queued -> non-empty -> empty) so the re-arm
        // does not depend on the current PC.
        if (!AutoResumeArmed) {
            if (g_SccRxFifoHead != g_SccRxFifoTail) {
                AutoResumeLoading = TRUE;
            } else if (AutoResumeLoading) {
                AutoResumeArmed = TRUE;
                AutoResumeLoading = FALSE;
            }
        }
        // TAILCRAWL: post-AUTORESUME[4] the guest sits in a TIGHT local wait
        // at 0x40B265CC (r29=0; [r1+EDC]=3; SCC pending=1) that never touches
        // the SCC: TB +0x70/pass, DEC -0x6E/pass => it is counting DOWN the
        // Decrementer (EE=0) before re-entering the console receive path that
        // would consume the queued 'g'. Record r29/[r1+EDC]/TB/DEC so the
        // wait's exit condition (DEC underflow) stays observable.
        if (Executed >= 130000) {
            if (TailCrawled < 100 &&
                (Current == 0x40B26448u || Current == 0x40B264F8u ||
                 Current == 0x40B26558u || Current == 0x40B265CCu)) {
                Print(L"  TAILCRAWL[%d] PC=0x%08x r29=0x%08x [r1+EDC]=0x%08x r1=0x%08x "
                      L"pend=%d head=%d tail=%d TB=0x%08x%08x DEC=0x%08x\n",
                      TailCrawled, Current, g_PpcContext.Gpr[29],
                      CpuRead32(g_PpcContext.Gpr[1] + 0xEDC), g_PpcContext.Gpr[1],
                      g_SccRxPending, g_SccRxFifoHead, g_SccRxFifoTail,
                      g_PpcContext.TimeBaseH, g_PpcContext.TimeBaseL,
                      (UINT32)g_PpcContext.Spr[SPR_DEC]);
                TailCrawled++;
            }
        }
        // DBGBASE: confirm whether the GetChar helper's SCC-base slot
        // [SPRG4-0x900] still holds 0x20000 here. FLUSHPROBE saw 0x20000 at
        // the banner flush; the debugger wait gets r8=-1 every pass, i.e. the
        // helper's `lwz r28,-0x900(r1); cmpwi r28,0` is taking the -1 path. At
        // 0x40B268A0 r28 already holds the loaded base, so print it directly.
        if (GcPathed < 6 && (Current == 0x40B27530u || Current == 0x40B265CCu)) {
            UINTN N = TailCount < 96 ? TailCount : 96;
            UINTN I;
            GcPathed++;
            Print(L"  GCPATH[%d] PC=0x%08x r8=0x%08x r28=0x%08x head=%d tail=%d:\n",
                  GcPathed - 1, Current, g_PpcContext.Gpr[8],
                  g_PpcContext.Gpr[28], g_SccRxFifoHead, g_SccRxFifoTail);
            for (I = 0; I < N; I++) {
                UINTN Idx = (TailStart + TailCount - 1 - I) % 4096;
                CHAR16 Mn[16];
                PpcDecodeInstruction(TailInst[Idx], Mn, sizeof(Mn));
                Print(L"    GCP[-%03u] PC=0x%08x 0x%08x %s\n",
                      (UINTN)I, TailPc[Idx], TailInst[Idx], Mn);
            }
        }
        // GOPROBE: does the queued 'g' line ever reach the DR "go" handler
        // (0x40B27A68 -> context restore then `mtlr r8; blr` to the target
        // read from [r1+0x904])?  Or does dispatch bail at the g-parse error
        // path (0x40B27AA0)?  Log both outcomes so we can tell whether the
        // GETCH resume handler actually runs the command we feed.
        if (GoProbed < 4) {
            if (Current == 0x40B27A68u || Current == 0x40B27A70u) {
                GoProbed++;
                Print(L"  GOPROBE[%d] GO@0x%08x r1=0x%08x [r1+0x904]=0x%08x "
                      L"(target) r8=0x%08x LR=0x%08x\n",
                      GoProbed - 1, Current, g_PpcContext.Gpr[1],
                      CpuRead32(g_PpcContext.Gpr[1] + 0x904),
                      g_PpcContext.Gpr[8], g_PpcContext.Lr);
            } else if (Current == 0x40B27AA0u) {
                GoProbed++;
                Print(L"  GOPROBE[%d] GERR@0x%08x r1=0x%08x [r1+0x904]=0x%08x "
                      L"LR=0x%08x\n",
                      GoProbed - 1, Current, g_PpcContext.Gpr[1],
                      CpuRead32(g_PpcContext.Gpr[1] + 0x904),
                      g_PpcContext.Lr);
            }
        }
        // TASKDISP: 0x40B149A8 is the NK task switch. r22 is the map/ICB base and
        // [r22+0x3C]/[r22+0x40] are the task and stack dispatch tables, installed
        // by the registration syscall at 0x40B1B24C. If that syscall never runs
        // the slots stay 0, `lwzx r20,r8,r20` dereferences a garbage index, and
        // SRR0/r1 come out as 0xA001 -> rfi to nowhere. Log the slots and
        // whether the installer is ever reached.
        if (TaskDispProbed < 3 && Current == 0x40B149A8u) {
            TaskDispProbed++;
            Print(L"  TASKDISP[%d] r22=0x%08x [r22+0x3C]=0x%08x "
                  L"[r22+0x40]=0x%08x r20=0x%08x r16=0x%08x r1=0x%08x\n",
                  TaskDispProbed - 1, g_PpcContext.Gpr[22],
                  CpuRead32(g_PpcContext.Gpr[22] + 0x3C),
                  CpuRead32(g_PpcContext.Gpr[22] + 0x40),
                  g_PpcContext.Gpr[20], g_PpcContext.Gpr[16],
                  g_PpcContext.Gpr[1]);
        }
        if (RegSyscallSeen < 4 && Current == 0x40B1B24Cu) {
            RegSyscallSeen++;
            Print(L"  REGSYSCALL[%d] installer reached r3=0x%08x r4=0x%08x "
                  L"r1=0x%08x\n", RegSyscallSeen - 1, g_PpcContext.Gpr[3],
                  g_PpcContext.Gpr[4], g_PpcContext.Gpr[1]);
        }
        // SMFSHIM: 0x40B28828 is the NK debugger's task-restore routine (mtsr0..15,
// mtspr DEC/XER/CTR, mtmsr, mtxer, mtcrf, lmw r2..r31, blr). It starts with
        // `lwz r1,-4(r1)`, popping a frame the caller must have pushed with
        // `stwu r1,-4(r1)`. The `g` (go) handler at 0x40B27A68 reaches it via a
        // bare `bl` with no push, and [r1-4] holds 1 here, so r1 becomes 1,
        // `lmw r2..r31` restores junk, and the handler's `lwz r8,0x904(r1);
        // mtlr r8; blr` returns to 0 -> illegal opcode 0x0000A001.
        // Seed the back-chain with the live frame pointer, which is precisely
        // what the missing stwu would have stored.
        if (g_SmfShimEnable && Current == 0x40B27A70u) {
            UINT32 Frame = g_PpcContext.Gpr[1];
            // Never overwrite near the live accumulator at 0x76E4 (flag 0x77DC);
            // also only seed if Frame is a plausible stack frame (>=0x1000).
            if (Frame >= 0x1000u && Frame < 0x40000u &&
                Frame >= 0x7800u) {  // far from 0x76E4-0x77DC
                UINT32 Back = CpuRead32(Frame - 4);
                if (Back < 0x1000u || Back >= 0x40000u) {
                    CpuWrite32(Frame - 4, Frame);
                    if (SmfShims < 4) {
                        SmfShims++;
                        Print(L"  SMFSHIM[%d] seeded back-chain [0x%08x]=0x%08x\n",
                              SmfShims - 1, Frame - 4, Frame);
                    }
                }
            }
        }
        // FPCTXPROBE: 0x40B28828 is an exception-return epilogue (pop r1, enable
        // FP, restore f0..f31 from 0x800(r1), reload SRR0/SRR1), yet 0x40B27A70
        // reaches it with `bl`, which does NOT adjust r1 on PowerPC. If the
        // [r1-4] it pops is not a real pushed frame, r1 is corrupted and the
        // following `lwz r8,0x904(r1)` reads the wrong slot, which is why the
        // `mtlr r8; blr` at 0x40B27A9C jumps to 0 and dies on an illegal opcode.
        // Compare r1/[r1-4]/[r1+0x904] on entry and on the return site.
        if (FpCtxProbed < 24 &&
            (Current == 0x40B28828u || Current == 0x40B27A74u ||
             Current == 0x40B27A0Cu || Current == 0x40B27A28u ||
             Current == 0x40B27A44u || Current == 0x40B27A50u ||
             Current == 0x40B27A68u || Current == 0x40B27A6Cu ||
             Current == 0x40B27A70u)) {
            if (Current == 0x40B27A70u) {
                UINT32 R1 = g_PpcContext.Gpr[1];
                if (R1 < 0x1000u || R1 >= 0x00040000u || (R1 >= 0x076E0u && R1 < 0x08000u)) {
                    static UINT32 R1FixGo = 0;
                    if (R1FixGo < 16) {
                        R1FixGo++;
                        Print(L"  R1FIXGO[%d] @0x%08x r1=0x%08x (no longer patched)\n",
                              R1FixGo - 1, Current, R1);
                    }
                }
            }
            CHAR16 Mn[16];
            UINT32 W = CpuRead32(Current);
            if (Current == 0x40B27A28u && FpCtxProbed == 0) {
                UINT32 A;
                Print(L"  FPWORDS live 0x40B27A50..0x40B27A80:\n");
                for (A = 0x40B27A50; A < 0x40B27A80; A += 4) {
                    Print(L"    0x%08x: live=0x%08x\n", A, CpuRead32(A));
                }
            }
            PpcDecodeInstruction(W, Mn, sizeof(Mn));
            FpCtxProbed++;
            Print(L"  FPCTX[%d] PC=0x%08x r1=0x%08x [r1-4]=0x%08x "
                  L"[r1+0x904]=0x%08x LR=0x%08x w=0x%08x %s\n",
                  FpCtxProbed - 1, Current, g_PpcContext.Gpr[1],
                  CpuRead32(g_PpcContext.Gpr[1] - 4),
                  CpuRead32(g_PpcContext.Gpr[1] + 0x904),
                  g_PpcContext.Lr, W, Mn);
        }
        // INCLUDEPROBE: whether the guest returns from GETCH with a valid byte
        // (SCC base [r1-0x900] != 0) or bails with r8=-1 (base slot dead).
        // GCBASEFIX: when the dr console's GETCH helper finds its SCC base
        // slot [r1-0x900] dead (0) yet the host has queued g bytes in the FIFO
        // (head != tail), re-seed the slot so the line accumulator can actually
        // pull them. Without this the last AUTORESUME feed sits unconsumed and
        // r8=-1 parks forever (the fixed head=16 tail=12 / pend=1 state).
        if (CpuRead32(g_PpcContext.Gpr[1] - 0x900) == 0 &&
            g_SccRxFifoHead != g_SccRxFifoTail) {
            CpuWrite32(g_PpcContext.Gpr[1] - 0x900, 0x20000u);
        }
        // EXTDUMP: one-shot disasm of the NK External (0x500) handler region
        // 0x40B14880 (installed, but never dispatched since we raise no
        // external IRQ) plus the DEC handler 0x40B13200, so we can see how the
        // NK expects to read the SCC Rx interrupt source.
        if (ExtDumped == 0 && (Current == 0x40B27530u || Current == 0x40B265CCu)) {
            UINT32 W;
            ExtDumped = 1;
            for (W = 0x40B14880u; W < 0x40B14980u; W += 16) {
                CHAR16 MnA[64], MnB[64], MnC[64], MnD[64];
                PpcDisasm(W, CpuRead32(W), MnA, sizeof(MnA));
                PpcDisasm(W + 4, CpuRead32(W + 4), MnB, sizeof(MnB));
                PpcDisasm(W + 8, CpuRead32(W + 8), MnC, sizeof(MnC));
                PpcDisasm(W + 0xC, CpuRead32(W + 0xC), MnD, sizeof(MnD));
                Print(L"  EXTH[0x%08x] %s | %s | %s | %s\n", W, MnA, MnB, MnC, MnD);
            }
            for (W = 0x40B13200u; W < 0x40B132C0u; W += 16) {
                CHAR16 MnA[64], MnB[64], MnC[64], MnD[64];
                PpcDisasm(W, CpuRead32(W), MnA, sizeof(MnA));
                PpcDisasm(W + 4, CpuRead32(W + 4), MnB, sizeof(MnB));
                PpcDisasm(W + 8, CpuRead32(W + 8), MnC, sizeof(MnC));
                PpcDisasm(W + 0xC, CpuRead32(W + 0xC), MnD, sizeof(MnD));
                Print(L"  DECH[0x%08x] %s | %s | %s | %s\n", W, MnA, MnB, MnC, MnD);
            }
            for (W = 0x40B238ACu; W < 0x40B23980u; W += 16) {
                CHAR16 MnA[64], MnB[64], MnC[64], MnD[64];
                PpcDisasm(W, CpuRead32(W), MnA, sizeof(MnA));
                PpcDisasm(W + 4, CpuRead32(W + 4), MnB, sizeof(MnB));
                PpcDisasm(W + 8, CpuRead32(W + 8), MnC, sizeof(MnC));
                PpcDisasm(W + 0xC, CpuRead32(W + 0xC), MnD, sizeof(MnD));
                Print(L"  IRQH[0x%08x] %s | %s | %s | %s\n", W, MnA, MnB, MnC, MnD);
            }
            {
                UINT32 Kdp = g_PpcContext.Spr[272];
                UINT32 Icb = CpuRead32(Kdp - 0x338);
                UINT32 I;
                Print(L"  IRCB KDP=0x%08x [KDP-0x338]=0x%08x\n", Kdp, Icb);
                for (I = 0; I < 0x60; I += 4) {
                    Print(L"  ICTL[+0x%02x]=0x%08x\n", I, CpuRead32(Icb + I));
                }
            }
            // GETCH: full disasm of the DR GetChar helper, especially the
            // poll body between the beq (0x40B268A8) and epilogue (0x40B265D0)
            // that decides the char source. We never see SCC accesses from it.
            for (W = 0x40B26880u; W < 0x40B26940u; W += 16) {
                CHAR16 MnA[64], MnB[64], MnC[64], MnD[64];
                PpcDisasm(W, CpuRead32(W), MnA, sizeof(MnA));
                PpcDisasm(W + 4, CpuRead32(W + 4), MnB, sizeof(MnB));
                PpcDisasm(W + 8, CpuRead32(W + 8), MnC, sizeof(MnC));
                PpcDisasm(W + 0xC, CpuRead32(W + 0xC), MnD, sizeof(MnD));
                Print(L"  GETCH[0x%08x] %s | %s | %s | %s\n", W, MnA, MnB, MnC, MnD);
            }
            for (W = 0x40B265C0u; W < 0x40B26600u; W += 16) {
                CHAR16 MnA[64], MnB[64], MnC[64], MnD[64];
                PpcDisasm(W, CpuRead32(W), MnA, sizeof(MnA));
                PpcDisasm(W + 4, CpuRead32(W + 4), MnB, sizeof(MnB));
                PpcDisasm(W + 8, CpuRead32(W + 8), MnC, sizeof(MnC));
                PpcDisasm(W + 0xC, CpuRead32(W + 0xC), MnD, sizeof(MnD));
                Print(L"  GETCH[0x%08x] %s | %s | %s | %s\n", W, MnA, MnB, MnC, MnD);
            }
        }
        if (DbgBaseProbed < 24 && (Current == 0x40B27530u ||
                                   Current == 0x40B265CCu ||
                                   Current == 0x40B268A0u)) {
            UINT32 Spr4 = g_PpcContext.Spr[272];
            UINT32 Slot = (Spr4 >= 0x900) ? CpuRead32(Spr4 - 0x900) : 0;
            Print(L"  DBGBASE[%d] PC=0x%08x SPRG4=0x%08x r28=0x%08x "
                  L"[SPRG4-0x900]=0x%08x r1=0x%08x pend=%d head=%d tail=%d\n",
                  DbgBaseProbed++, Current, Spr4, g_PpcContext.Gpr[28], Slot,
                  g_PpcContext.Gpr[1], g_SccRxPending,
                  g_SccRxFifoHead, g_SccRxFifoTail);
        }
        if (TraceDumped == 0 && (Current == 0x40B272E0 || Current == 0x40B272E8 || Current == 0x40B272EC)) {
            UINTN I;
            UINTN N = (TailCount < 1500) ? TailCount : 1500;
            CHAR16 Mn[16];
            TraceDumped = 1;
            Print(L"--- last %d instructions before panic entry ---\n", N);
            for (I = 0; I < N; I++) {
                UINTN Idx = (TailStart + TailCount - 1 - I) % 4096;
                PpcDecodeInstruction(TailInst[Idx], Mn, sizeof(Mn));
                Print(L"  PRE[-%d] PC=0x%08x 0x%08x %s\n",
                      (UINTN)I + 1, TailPc[Idx], TailInst[Idx], Mn);
            }
            Print(L"  PRE[0] PC=0x%08x LR=0x%08x r1=0x%08x r8=0x%08x r9=0x%08x r17=0x%08x r28=0x%08x\n",
                  Current, g_PpcContext.Lr, g_PpcContext.Gpr[1], g_PpcContext.Gpr[8],
                  g_PpcContext.Gpr[9], g_PpcContext.Gpr[17], g_PpcContext.Gpr[28]);
            {
                UINTN I;
                Print(L"  CR=0x%08x SRR0=0x%08x\n", g_PpcContext.Cr, g_PpcContext.Srr0);
                for (I = 0; I < 32; I++) {
                }
            }
        }
        // ---- DRAME lazy-translation cache miss (RAM-Rom boot) ----
        // The ROM's PPC DR-emulator dispatches each 68K word through a
        // per-opcode PPC slot table it builds lazily around 0x017080xx.  On
        // real hardware a first touch populates the slot; under interception
        // (or when the OS never pre-seeded it) the slot can still be all
        // zeros, and the DRAME returns into it (LR = 0x017080xx) and would
        // execute 0x00000000 == GUEST STOP.  Emulate the miss instead: run
        // the 68K instructions from the live DRAME context (PC = r24, SSP =
        // r1, SR sys-byte = r25, D0-7 = r8-15, A0-6 = r16-22) through the
        // host C interpreter (m68k.c), which syncs them back on exit, then
        // resume the ROM DR dispatch loop at its common entry.  Capped so a
        // pathological runaway still surfaces as a normal GUEST STOP.
      
  
// A blr is only a cell-miss when it would leave us *inside* the
        // window again (a bounce/return into another untouched cell).  Our
        // inline shim's exit blr targets the ROM continuation 0x40B6D7CC
        // (out of window): intercepting it would re-seed a walker at its own
        // address and loop forever (+0x28 per re-seed).  Next is already the
        // executed branch target here (PpcExecuteInstruction ran above).
        if ((Instr == 0 ||
             (Instr == 0x4E800020 &&
              ((Next >= 0x01700000u && Next < 0x01800000u) ||
               (Next >= 0x02800000u && Next < 0x03000000u) ||
               (Next >= 0x01000000u && Next < 0x04000000u)))) &&
            ((Current >= 0x01700000u && Current < 0x01800000u) ||
             (Current >= 0x02800000u && Current < 0x03000000u) ||
             (Current >= 0x01000000u && Current < 0x04000000u)) &&
            g_DrNativeHandoff != 0) {
            static UINTN CellMiss = 0;
            static BOOLEAN FirstStateDumped = FALSE;
            UINT32 OpPc, PrePc;
            UINT32 CellBase;
            g_M68kContext.Halted = FALSE;
            CellMiss++;
            OpPc = g_PpcContext.Gpr[24];
            PrePc = OpPc;
            // The DRAME descends into cells in 2-byte (even/odd variant) and
            // occasionally 1-byte increments.  Cells are word streams, so
            // normalize the slot to its 2-byte floor before seeding/resume:
            // a +1 descent then re-lands on the same valid word instead of
            // fetching a fragmented instruction.
            CellBase = Current & (UINT32)~(UINTN)1u;
            if (!FirstStateDumped && Instr == 0 &&
                g_PpcContext.Lr == Current) {
                UINTN K;
                FirstStateDumped = TRUE;
                Print(L"  FIRSTCELL pc=0x%08x LR=cell 68Kpc=0x%08x "
                      L"op=0x%04x r27=0x%04x\n",
                      Current, OpPc,
                      M68kReadWord(OpPc),
                      (UINT16)(g_PpcContext.Gpr[27] & 0xFFFF));
                Print(L"   r1=0x%08x r2=0x%08x r3=0x%08x r4=0x%08x "
                      L"r5=0x%08x r6=0x%08x r7=0x%08x r8=0x%08x\n",
                      g_PpcContext.Gpr[1], g_PpcContext.Gpr[2],
                      g_PpcContext.Gpr[3], g_PpcContext.Gpr[4],
                      g_PpcContext.Gpr[5], g_PpcContext.Gpr[6],
                      g_PpcContext.Gpr[7], g_PpcContext.Gpr[8]);
                Print(L"   r9=0x%08x r10=0x%08x r11=0x%08x r12=0x%08x "
                      L"r13=0x%08x r14=0x%08x r15=0x%08x r16=0x%08x\n",
                      g_PpcContext.Gpr[9], g_PpcContext.Gpr[10],
                      g_PpcContext.Gpr[11], g_PpcContext.Gpr[12],
                      g_PpcContext.Gpr[13], g_PpcContext.Gpr[14],
                      g_PpcContext.Gpr[15], g_PpcContext.Gpr[16]);
                Print(L"   r17=0x%08x r18=0x%08x r19=0x%08x r20=0x%08x "
                      L"r21=0x%08x r22=0x%08x r23=0x%08x r28=0x%08x\n",
                      g_PpcContext.Gpr[17], g_PpcContext.Gpr[18],
                      g_PpcContext.Gpr[19], g_PpcContext.Gpr[20],
                      g_PpcContext.Gpr[21], g_PpcContext.Gpr[22],
                      g_PpcContext.Gpr[23], g_PpcContext.Gpr[28]);
                Print(L"   r29=0x%08x r30=0x%08x r31=0x%08x CR=0x%08x "
                      L"CTR=0x%08x\n",
                      g_PpcContext.Gpr[29], g_PpcContext.Gpr[30],
                      g_PpcContext.Gpr[31], g_PpcContext.Cr,
                      g_PpcContext.Ctr);
                Print(L"   DRAME state: ");
                for (K = 0; K < 10; K++) {
                    Print(L" [%04x]=%08x", 0x800 + (UINT32)K*4,
                          CpuRead32Rev(g_PpcContext.Gpr[31] + 0x800u +
                                       (UINT32)K*4));
                }
                Print(L"\n");
                {
                    UINT8 Banks[][2] = {
                        { 0x01, 0x70 },   // first-level 0x0170xxxx
                        { 0x01, 0x80 },   // guard 0x0180
                        { 0x02, 0x80 },   // second-level 0x0284xxxx
                        { 0x03, 0x2C },   // current-cell 0x032C
                    };
                    UINTN BI;
                    for (BI = 0; BI < sizeof(Banks)/sizeof(Banks[0]); BI++) {
                        UINT32 Base = ((UINT32)Banks[BI][0] << 16) |
                                      ((UINT32)Banks[BI][1] << 8);
                        UINT32 A;
                        UINTN Nz = 0;
                        for (A = Base; A < Base + 0x10000u; A += 4) {
                            if (CpuRead32Rev(A) != 0) { Nz++; }
                        }
                        Print(L"   CELLBANK 0x%06x..: %u non-zero words\n",
                              Base, (UINT32)Nz);
                    }
                    {
                        UINT32 Targets[] = { 0x017080A2u, 0x032C0000u,
                                             0x02847F05u, 0x02842C00u };
                        UINTN TI, K;
                        for (TI = 0; TI < sizeof(Targets)/sizeof(Targets[0]);
                             TI++) {
                            UINT32 A = Targets[TI];
                            Print(L"   CELLDUMP 0x%08x:", A);
                            for (K = 0; K < 10; K++) {
                                Print(L" %08x", CpuRead32Rev(A + (UINT32)K*4));
                            }
                            Print(L"\n");
                        }
                    }
                }
            }
            if (CellMiss <= 400000) {
                // Full-JIT lazy trampoline: execute the current 68K op in
                // host C (which yields regs + memory), then SEED the empty
                // DRAME cell with a copy of the ROM's operand-class walker
                // table (0x40B67C60..+0x200 = 8 shape variants) so the
                // machine's descent into this cell runs real PPC instead of
                // zeros.  Each variant's descent escapes (`bgelr cr2` =
                // 0x4CA80020 and its `b 0x40B6D114` hub link, per-variant
                // encoding) are replaced by an inline 4-word shim that sets
                // LR to the ROM cell-processor continuation (0x40B6D7CC, the
                // "next 68K op" entry) and blr's there, re-entering the
                // machine's next-68K-op dispatch.  Inline loads/mtlr/blr are
                // alignment-immune: no relative-branch arithmetic on possibly
                // 2-aligned cell addresses.  Hand PC back as the PRE-op value
                // so the ROM's own advance is the sole movement.  Repeated
                // entry re-replaces the shape (idempotent).
                const UINT32 Src = 0x40B67C60u;
                static const UINT32 EscSet[9] = {
                    0x4CA80020u, 0x48005494u, 0x48005450u, 0x48005410u,
                    0x480053D0u, 0x48005390u, 0x48005350u, 0x4800530Cu,
                    0x480052DCu };
                UINT32 WI;
                M68kSyncFromPPC ();
                M68kExecuteInstruction ();
                g_M68kContext.PC = PrePc;
                M68kSyncToPPC ();
                for (WI = 0; WI < 512; WI++) {
                    g_WriteByte (CellBase + WI,
                                 PpcMmuReadByte (Src + WI));
                }
                for (WI = 0; WI < 512; WI += 4) {
                    UINT32 Word =
                        ((UINT32)PpcMmuReadByte (CellBase + WI) << 24) |
                        ((UINT32)PpcMmuReadByte (CellBase + WI + 1) << 16) |
                        ((UINT32)PpcMmuReadByte (CellBase + WI + 2) << 8) |
                        ((UINT32)PpcMmuReadByte (CellBase + WI + 3));
                    {
                        UINT32 E;
                        for (E = 0; E < 9; E++) {
                            if (Word == EscSet[E]) {
                                static const UINT32 InSh[4] = {
                                    0x3D8040B6u, 0x618CD7CCu, 0x7D8803A6u,
                                    0x4E800020u};
                                UINT32 J;
                                for (J = 0; J < 4; J++) {
                                    UINT32 Bw = InSh[J];
                                    g_WriteByte (CellBase + WI + J * 4,
                                                 (UINT8)(Bw >> 24));
                                    g_WriteByte (CellBase + WI + J * 4 + 1,
                                                 (UINT8)(Bw >> 16));
                                    g_WriteByte (CellBase + WI + J * 4 + 2,
                                                 (UINT8)(Bw >> 8));
                                    g_WriteByte (CellBase + WI + J * 4 + 3,
                                                 (UINT8)Bw);
                                }
                            }
                        }
                    }
                }
                // Resume inside the fresh walker; its mtlr r29 / descent
                // branches handle the 68K op and re-enter the ROM dispatch.
                g_PpcContext.Pc = CellBase;
                Status = EFI_SUCCESS;
                Executed = 0;
                continue;
            }
        }
        // ---- DRAME interior-descent steering (Option B) ----
        // The DRAME's own generated translations descend into cells at odd
        // (1-aligned) interior offsets (e.g. first-cell + 0x21 = 0x017080C3)
        // when an opcode has extension words.  Those addresses sit inside a
        // seeded walker span, so fetching at the odd PC fragments the word
        // (a reserved encoding like 0x00001C60) and errors out.  Re-seeding
        // there cannot work (the DRAME cell is not word-aligned and the
        // walker is a generic shape, not this op's per-ext-word sequence).
        // Steer instead: run the halted op in host C (regs+memory), restore
        // PrePc so the ROM's own advance stays the sole PC movement, re-seed
        // the walker shape at the 2-aligned floor of the interior address so
        // its descent escapes repoint to the shim, and resume inside it --
        // exactly the proven MISS-path contract.  The walker then re-enters
        // the ROM dispatch continuation (0x40B6D7CC via the shim) for the
        // next op.  Capped so a genuine stray stop still surfaces.
        if (EFI_ERROR(Status) &&
            g_DrNativeHandoff != 0 &&
            Current >= 0x01000000u && Current < 0x04000000u) {
            static UINTN SteerCount = 0;
      
      
// (inline shim)
            const UINT32 SteerSrc = 0x40B67C60u;
            static const UINT32 SteerEsc[9] = {
                0x4CA80020u, 0x48005494u, 0x48005450u, 0x48005410u,
                0x480053D0u, 0x48005390u, 0x48005350u, 0x4800530Cu,
                0x480052DCu };
            UINT32 SteerPc;
            UINT32 SteerBase;
            UINT32 WI;
            g_M68kContext.Halted = FALSE;
            SteerCount++;
            SteerPc = g_PpcContext.Gpr[24];
            // 4-byte alignment: the repointed descent branches encode a
            // 24-bit LI relative to a 4-aligned branch address, so the shim
            // target is only exact when the walker sits at a word boundary.
            SteerBase = Current & (UINT32)~(UINTN)3u;
            if (SteerCount <= 200000) {
                M68kSyncFromPPC ();
                M68kExecuteInstruction ();
                g_M68kContext.PC = SteerPc;
                M68kSyncToPPC ();
                for (WI = 0; WI < 512; WI++) {
                    g_WriteByte (SteerBase + WI,
                                 PpcMmuReadByte (SteerSrc + WI));
                }
                for (WI = 0; WI < 512; WI += 4) {
                    UINT32 Word =
                        ((UINT32)PpcMmuReadByte (SteerBase + WI) << 24) |
                        ((UINT32)PpcMmuReadByte (SteerBase + WI + 1) << 16) |
                        ((UINT32)PpcMmuReadByte (SteerBase + WI + 2) << 8) |
                        ((UINT32)PpcMmuReadByte (SteerBase + WI + 3));
                    {
                        UINT32 E;
                        for (E = 0; E < 9; E++) {
                            if (Word == SteerEsc[E]) {
                                static const UINT32 InSh[4] = {
                                    0x3D8040B6u, 0x618CD7CCu, 0x7D8803A6u,
                                    0x4E800020u};
                                UINT32 J;
                                for (J = 0; J < 4; J++) {
                                    UINT32 Bw = InSh[J];
                                    g_WriteByte (SteerBase + WI + J * 4,
                                                 (UINT8)(Bw >> 24));
                                    g_WriteByte (SteerBase + WI + J * 4 + 1,
                                                 (UINT8)(Bw >> 16));
                                    g_WriteByte (SteerBase + WI + J * 4 + 2,
                                                 (UINT8)(Bw >> 8));
                                    g_WriteByte (SteerBase + WI + J * 4 + 3,
                                                 (UINT8)Bw);
                                }
                            }
                        }
                    }
                }
                g_PpcContext.Pc = SteerBase;
                Status = EFI_SUCCESS;
                Executed = 0;
                continue;
            }
        }
        if (EFI_ERROR(Status)) {
            if (LogUnsupported) {
                UINTN I;
                CHAR16 Mn[16];
                {
                    CHAR16 StopMn[16];
                    PpcDecodeInstruction(Instr, StopMn, sizeof(StopMn));
                    Print(L"GUEST STOP at PC=0x%08x inst=0x%08x (%s): %r\n",
                          g_PpcContext.Pc, Instr, StopMn, Status);
                    Print(L"  STOPMEM pcword=0x%08x r28=0x%08x r1=0x%08x "
                          L"msr=0x%08x\n",
                          (UINTN)CpuRead32(g_PpcContext.Pc),
                          (UINTN)g_PpcContext.Gpr[28],
                          (UINTN)g_PpcContext.Gpr[1],
                          (UINTN)g_PpcContext.Msr);
                    if (g_C13JmpN != 0 && g_C13StopN == 0u) {
                        Print(L"C13STOP[0] pc=0x%08x lr=0x%08x r2=0x%08x "
                              L"r3=0x%08x inst=0x%08x in_finder=%u\n",
                              (UINTN)g_PpcContext.Pc,
                              (UINTN)g_PpcContext.Lr,
                              (UINTN)g_PpcContext.Gpr[2],
                              (UINTN)g_PpcContext.Gpr[3],
                              (UINTN)Instr,
                              (UINTN)((g_PpcContext.Pc >= C13_FINDER_LO &&
                                       g_PpcContext.Pc < C13_FINDER_HI) ? 1u : 0u));
                        g_C13StopN++;
                    }
                    if (g_C9ResUpp != 0u && g_C9StopCallN == 0u) {
                        Print(L"C9STOPCALL[0] lastpc=0x%x pc=0x%x "
                              L"r12=0x%x ctr=0x%x lr=0x%x r1=0x%x r2=0x%x\n",
                              g_LastPc, (UINTN)g_PpcContext.Pc,
                              (UINTN)g_PpcContext.Gpr[12],
                              (UINTN)g_PpcContext.Ctr,
                              (UINTN)g_PpcContext.Lr,
                              (UINTN)g_PpcContext.Gpr[1],
                              (UINTN)g_PpcContext.Gpr[2]);
                        g_C9StopCallN++;
                    }
                    if (g_C9ResUpp != 0u && g_C9StopDescN == 0u) {
                        UINT32 Dr2 = g_PpcContext.Gpr[2] & 0xFFFFFFFFu;
                        UINT32 Desc = Dr2 - 0x584u;
                        Print(L"C9STOPDESC[0] r2=0x%08x desc=0x%08x "
                              L"words=0x%08x,0x%08x r12=0x%08x ctr=0x%08x\n",
                              Dr2, Desc, CpuRead32(Desc), CpuRead32(Desc + 4u),
                              (UINTN)g_PpcContext.Gpr[12],
                              (UINTN)g_PpcContext.Ctr);
                        g_C9StopDescN++;
                    }
                    if (g_C9ResUpp != 0u && g_C9StopR12N == 0u) {
                        UINT32 R12 = g_PpcContext.Gpr[12] & 0xFFFFFFFFu;
                        Print(L"C9STOPR12[0] r12=0x%08x words=0x%08x,0x%08x "
                              L"r0=0x%08x lr=0x%08x\n",
                              R12, CpuRead32(R12), CpuRead32(R12 + 4u),
                              (UINTN)g_PpcContext.Gpr[0],
                              (UINTN)g_PpcContext.Lr);
                        g_C9StopR12N++;
                    }
                    if (g_C9ResUpp != 0u && g_C9StopLastN == 0u &&
                        g_LastPc >= 0x10u) {
                        UINT32 Last = g_LastPc & ~3u;
                        Print(L"C9STOPLAST[0] lastpc=0x%08x words=", Last);
                        for (I = 0; I < 8u; I++) {
                            Print(L" %08x", (UINTN)CpuRead32(Last + I * 4u));
                        }
                        Print(L"\n");
                        g_C9StopLastN++;
                    }
                    if (g_C9JtCtxN != 0u) {
                        UINTN Qi, Qn = (g_C9PcN < 64u) ? g_C9PcN : 64u;
                        Print(L"C9PCRING n=%u\n", (UINT64)Qn);
                        for (Qi = 0; Qi < Qn; Qi++) {
                            UINTN Qx = (g_C9PcN - Qn + Qi) & 63u;
                            Print(L"C9PC[%u] 0x%08x\n", (UINT64)Qi,
                                  g_C9PcRing[Qx]);
                        }
                    }
                }
                if (g_C9ResUpp != 0u && g_C9StopMemN < 8u &&
                    g_PpcContext.Pc >= 0x10u) {
                    UINT32 Base = (g_PpcContext.Pc & ~3u) - 0x10u;
                    Print(L"C9STOPMEM[%u] pc=0x%08x inst=0x%08x base=0x%08x words=",
                          g_C9StopMemN, (UINTN)g_PpcContext.Pc, (UINTN)Instr,
                          (UINTN)Base);
                    for (I = 0; I < 8u; I++) {
                        Print(L" %08x", (UINTN)CpuRead32(Base + I * 4u));
                    }
                    Print(L"\n");
                    Print(L"C9STOPREG r0=0x%08x r2=0x%08x r28=0x%08x "
                          L"lr=0x%08x ctr=0x%08x cr=0x%08x\n",
                          (UINTN)g_PpcContext.Gpr[0], (UINTN)g_PpcContext.Gpr[2],
                          (UINTN)g_PpcContext.Gpr[28], (UINTN)g_PpcContext.Lr,
                          (UINTN)g_PpcContext.Ctr, (UINTN)g_PpcContext.Cr);
                    g_C9StopMemN++;
                }
                {
                    UINT32 Dr2 = g_PpcContext.Gpr[2];
                    UINT32 Dp = 0, Dv = 0;
                    if (Dr2 != 0 && Dr2 < 0x80000000u) {
                        Dp = CpuRead32(Dr2 - 0x74u);
                        if (Dp != 0 && Dp < 0x80000000u) {
                            Dv = CpuRead32(Dp);
                        }
                    }
                    Print(L"  MMDIAG r2=0x%08x r3=0x%08x r4=0x%08x r11=0x%08x LR=0x%08x\n",
                          Dr2, g_PpcContext.Gpr[3], g_PpcContext.Gpr[4],
                          g_PpcContext.Gpr[11], g_PpcContext.Lr);
                    Print(L"  MMDIAG2 [-74]=0x%08x [-70]=0x%08x [-78]=0x%08x ptr=0x%08x "
                          L"->[0]=0x%08x [4]=0x%08x [8]=0x%08x\n",
                          CpuRead32(Dr2 - 0x74u), CpuRead32(Dr2 - 0x70u),
                          CpuRead32(Dr2 - 0x78u), Dp,
                          Dv, CpuRead32(Dp + 4), CpuRead32(Dp + 8));
                    Print(L"  MMRELOC set=%d raw738=0x%08x after738=0x%08x addend=0x%08x\n",
                          g_PelSet738, g_PelRaw738, g_PelAfter738,
                          (UINT32)(g_PelAfter738 - g_PelRaw738));
                    {
                        UINTN Off;
                        Print(L"  MMDATA 0x700..0x760:");
                        for (Off = 0x700; Off <= 0x760; Off += 4)
                            Print(L" %08x", CpuRead32(0x007AF5A0u + (UINT32)Off));
                        Print(L"\n  MMDATA 0x110..0x130:");
                        for (Off = 0x110; Off <= 0x130; Off += 4)
                            Print(L" %08x", CpuRead32(0x007AF5A0u + (UINT32)Off));
                        Print(L"\n");
                    }
                }
                Print(L"  FORKPROBE instr=%lu first=0x%08x last=0x%08x dec=%lu "
                      L"c4672c=%lu c8fdc=%lu low=%lu\n",
                      g_ForkInstr, g_ForkFirst, g_ForkLast, g_DecInstr,
                      g_Call4672c, g_Call8fdc, g_LowCode);
                Print(L"  FORKPROBE2 dec14F=%lu snap100=%08x/%08x now100=%08x/%08x "
                      L"now110=%08x/%08x/%08x/%08x\n",
                      g_Dec14F, g_Snap100a, g_Snap100b,
                      CpuRead32(0x00100000u), CpuRead32(0x00100004u),
                      CpuRead32(0x00100010u), CpuRead32(0x00100014u),
                      CpuRead32(0x00100018u), CpuRead32(0x0010001Cu));
                {
                    UINTN K;
                    Print(L"  FORKRING (oldest..newest):");
                    for (K = 0; K < 32 && K < g_ForkRingN; K++) {
                        UINTN Idx = (g_ForkRingN - 32 + K) & 31u;
                        Print(L" %08x", g_ForkRingPc[Idx]);
                    }
                    Print(L"\n");
                }
                // Cap the crash backtrace: the full 4096-entry ring buried the
                // boot milestones under thousands of TRACE[-N] lines.
                if (TailCount > 600) {
                    Print(L"--- last 600 of %d instructions before stop ---\n",
                          TailCount);
                } else {
                    Print(L"--- last %d instructions before stop ---\n", TailCount);
                }
                for (I = 0; I < TailCount && I < 600; I++) {
                    UINTN Idx = (TailStart + TailCount - 1 - I) % 4096;
                    PpcDecodeInstruction(TailInst[Idx], Mn, sizeof(Mn));
                    Print(L"  TRACE[-%d] PC=0x%08x 0x%08x %s -> 0x%08x r24=0x%08x r27=0x%08x r7=0x%08x r5=0x%08x r15=0x%08x r16=0x%08x CR=0x%08x r28=0x%08x LR=0x%08x\n",
                          (UINTN)I + 1, TailPc[Idx], TailInst[Idx], Mn, 0,
                          0, 0, 0, 0, 0, 0, 0, 0, 0);
                }
                Print(L"  MSR=0x%08x CR=0x%08x LR=0x%08x CTR=0x%08x SRR0=0x%08x SRR1=0x%08x\n",
                      g_PpcContext.Msr, g_PpcContext.Cr, g_PpcContext.Lr,
                      g_PpcContext.Ctr, g_PpcContext.Srr0, g_PpcContext.Srr1);
                Print(L"  GPR: r0=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x r6=0x%08x r7=0x%08x\n",
                      g_PpcContext.Gpr[0], g_PpcContext.Gpr[1], g_PpcContext.Gpr[2],
                      g_PpcContext.Gpr[3], g_PpcContext.Gpr[4], g_PpcContext.Gpr[5],
                      g_PpcContext.Gpr[6], g_PpcContext.Gpr[7]);
                Print(L"  GPR: r8=0x%08x r9=0x%08x r10=0x%08x r11=0x%08x r12=0x%08x r13=0x%08x r14=0x%08x r15=0x%08x\n",
                      g_PpcContext.Gpr[8], g_PpcContext.Gpr[9], g_PpcContext.Gpr[10],
                      g_PpcContext.Gpr[11], g_PpcContext.Gpr[12], g_PpcContext.Gpr[13],
                      g_PpcContext.Gpr[14], g_PpcContext.Gpr[15]);
                Print(L"  GPR: r16=0x%08x r17=0x%08x r18=0x%08x r19=0x%08x r20=0x%08x r21=0x%08x r22=0x%08x r23=0x%08x\n",
                      g_PpcContext.Gpr[16], g_PpcContext.Gpr[17], g_PpcContext.Gpr[18],
                      g_PpcContext.Gpr[19], g_PpcContext.Gpr[20], g_PpcContext.Gpr[21],
                      g_PpcContext.Gpr[22], g_PpcContext.Gpr[23]);
                Print(L"  GPR: r24=0x%08x r25=0x%08x r26=0x%08x r27=0x%08x r28=0x%08x r29=0x%08x r30=0x%08x r31=0x%08x\n",
                      g_PpcContext.Gpr[24], g_PpcContext.Gpr[25], g_PpcContext.Gpr[26],
                      g_PpcContext.Gpr[27], g_PpcContext.Gpr[28], g_PpcContext.Gpr[29],
                      g_PpcContext.Gpr[30], g_PpcContext.Gpr[31]);
                Print(L"  SPR: XER=0x%08x SPRG4=0x%08x SPRG5=0x%08x SPRG6=0x%08x SPRG7=0x%08x\n",
                      g_PpcContext.Xer, g_PpcContext.Spr[272], g_PpcContext.Spr[273],
                      g_PpcContext.Spr[274], g_PpcContext.Spr[275]);
                Print(L"  MEM[r8]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                      CpuRead32(g_PpcContext.Gpr[8] + 0x00),
                      CpuRead32(g_PpcContext.Gpr[8] + 0x04),
                      CpuRead32(g_PpcContext.Gpr[8] + 0x08),
                      CpuRead32(g_PpcContext.Gpr[8] + 0x0C),
                      CpuRead32(g_PpcContext.Gpr[8] + 0x10),
                      CpuRead32(g_PpcContext.Gpr[8] + 0x14),
                      CpuRead32(g_PpcContext.Gpr[8] + 0x18),
                      CpuRead32(g_PpcContext.Gpr[8] + 0x1C));
                Print(L"  MEM[r11]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                      CpuRead32(g_PpcContext.Gpr[11] + 0x00),
                      CpuRead32(g_PpcContext.Gpr[11] + 0x04),
                      CpuRead32(g_PpcContext.Gpr[11] + 0x08),
                      CpuRead32(g_PpcContext.Gpr[11] + 0x0C),
                      CpuRead32(g_PpcContext.Gpr[11] + 0x10),
                      CpuRead32(g_PpcContext.Gpr[11] + 0x14),
                      CpuRead32(g_PpcContext.Gpr[11] + 0x18),
                      CpuRead32(g_PpcContext.Gpr[11] + 0x1C));
                Print(L"  OUTBUF[r1-0x404]: %08x %08x %08x %08x %08x %08x %08x %08x\n",
                      CpuRead32(g_PpcContext.Gpr[1] - 0x404 + 0x00),
                      CpuRead32(g_PpcContext.Gpr[1] - 0x404 + 0x04),
                      CpuRead32(g_PpcContext.Gpr[1] - 0x404 + 0x08),
                      CpuRead32(g_PpcContext.Gpr[1] - 0x404 + 0x0C),
                      CpuRead32(g_PpcContext.Gpr[1] - 0x404 + 0x10),
                      CpuRead32(g_PpcContext.Gpr[1] - 0x404 + 0x14),
                      CpuRead32(g_PpcContext.Gpr[1] - 0x404 + 0x18),
                      CpuRead32(g_PpcContext.Gpr[1] - 0x404 + 0x1C));
                {
                    UINTN A;
                    for (A = 0x00000000u; A < 0x00000400u; A += 16) {
                        Print(L"  LOW[0x%08x] %08x %08x %08x %08x\n",
                              A, CpuRead32(A), CpuRead32(A + 4),
                              CpuRead32(A + 8), CpuRead32(A + 12));
                    }
                }
            }
            *ExecutedCount = Executed;
            return Status;
        }
        if (g_PpcContext.ExceptionPending != 0) {
            UINT32 Pending = g_PpcContext.ExceptionPending;
            // While the boot-critical DEC gate is active, drop any DEC
            // pending so it cannot preempt the boot-tail emulator-start.
            //
            // Defer asynchronous exceptions while the interrupted PC is inside
            // the NK idle/task-rotation glue (0x40B24F04..0x40B24FFC). That
            // window is the idle task's "sell" loop: it loads the task-name
            // constants into r20-r27 and rotates the register file down one
            // notch per iteration (mr r30,r1; mr r1,r2; mr r2,r5; ...) to
            // fabricate the idle task's GPR image, then yields via sc 0x2E.
            //
            // Verified behaviour of the DEC path into the idle sell (150 s run,
            // no GUEST STOP, no NKPANIC):
            //
            // 1. The DEC handler 0x40B13200 (the real NK scheduler) must get
            //    through to preempt the idle sell. It only needs the interrupted
            //    r1 to be a non-zero pointer so [r1-0xB50] (MAC lock),
            //    [r1+0x5A0] and [r1+0xE8C] (tick counter) land in low RAM;
            //    r1==0 is fatal, because [r1-0xB50] wraps to 0xFFFFF4B0 (high
            //    RAM, reads as an owned lock) and the guest spins forever at the
            //    MAC-lock acquire 0x40B12700.
            // 2. The NK idle-sell restore at 0x40B24518..0x40B24524
            //    (lwz r0,0x104(r6); lwz r6,0x18(r1); lwz r1,4(r1); rfi) reloads
            //    r1 from [r1+4] of the idle context, which is 0, so the DEC
            //    arrives with r1=0. IDLESP below substitutes 0x9000.
            // 3. The NK's idle-class dispatch table at 0x12E88 (seeded at DR
            //    bootstrap, see IDLECLASS) must be populated: unseeded it
            //    blr's to PC=0 and trips the 68K A-trap guard word. With the
            //    seed, the scheduler tail loads 0x40B24F04 and blr's there.
            // 4. The guest re-arms DEC=0x7FFFFFFF itself at idle give-up
            //    (DECWRITE PC=0x40B230DC), so nothing here fabricates timers.
            //
            // SCC EXT must NOT be deferred: it is the legitimate wake that
            // dispatches the ready console task out of the idle sell (the guest
            // polls nothing else once all tasks have sold), so a deferred EXT
            // stalls boot forever in the sell glue.
            {
                // Only the interpreter's own low-RAM soft-function stub
                // (0xBD80..0xBE80) must never be preempted: a DEC taken in
                // the middle of the 0xBDFC stub would resume on a stub
                // instruction boundary with no valid resume state.
                //
                // The ROM idle/debug loop at 0x40B24F04..0x40B25000 is the
                // NK's real idle task entry: it rotates r1/r2/r5..r30, calls
                // `sc 0x2E` (li r3,0xC; li r4,1) and spins while the stub
                // reports "no wake event". Dropping DEC there was an
                // unconditional deadlock: the wake mask can only be nonzero
                // while ExceptionPending holds DEC, and the drop clears it
                // first, so r3 stayed 0 and the guest never left the loop.
                UINT64 InStubPhase =
                    (Current >= 0x0000BD80u && Current <= 0x0000BE80u) ||
                    (Next    >= 0x0000BD80u && Next    <= 0x0000BE80u);
                if (InStubPhase != 0 &&
                    Pending == PPC_EXCEPTION_DECREMENTER) {
                    g_PpcContext.ExceptionPending = 0;
        static int loop_cnt=0; if(g_PpcContext.Pc==0x4090F4F4){ loop_cnt++; if(loop_cnt>2){ extern UINT32 g_LastCupSavedLr; Next = (g_LastCupSavedLr>=0x40800000&&g_LastCupSavedLr<0x50C00000)?g_LastCupSavedLr:(g_PpcContext.Pc+16); g_PpcContext.Lr = Next; loop_cnt=0; } } else { loop_cnt=0; } g_PpcContext.Pc = Next;
                    continue;
                }
                if (Pending == PPC_EXCEPTION_DECREMENTER &&
                    ((Current >= 0x40B24F04u && Current <= 0x40B25080u) ||
                     (Next    >= 0x40B24F04u && Next    <= 0x40B25080u))) {
                    static UINT32 IdleDecProbe = 0;
                    if (IdleDecProbe < 6) {
                        IdleDecProbe++;
                        Print(L"  IDLEDEC[%u] @0x%08x->0x%08x r1=0x%08x "
                              L"r31=0x%08x DEC=0x%08x\n",
                              (UINT32)IdleDecProbe, Current, Next,
                              g_PpcContext.Gpr[1], g_PpcContext.Gpr[31],
                              g_PpcContext.Spr[SPR_DEC]);
                    }
                }
            }
            if (Pending == PPC_EXCEPTION_DECREMENTER && g_BootDecGate) {
                g_PpcContext.ExceptionPending = 0;
                static int loop_cnt=0; if(g_PpcContext.Pc==0x4090F4F4){ loop_cnt++; if(loop_cnt>5){ extern UINT32 g_LastCupSavedLr; Next = (g_LastCupSavedLr>=0x40800000&&g_LastCupSavedLr<0x50C00000)?g_LastCupSavedLr:(g_PpcContext.Pc+8); loop_cnt=0; } } else { loop_cnt=0; } g_PpcContext.Pc = Next;
                continue;
            }
            if (Pending == PPC_EXCEPTION_TRAP &&
                Current >= 0x40B6D000u && Current < 0x40B6E8C0u &&
                g_DumpNkDispatch < 3) {
                UINT32 W, T;
                UINT32 R1 = g_PpcContext.Gpr[1];
                g_DumpNkDispatch++;
                Print(L"  TRAPDIS NK-DISPATCH dump @SRR0=0x%08x:\n",
                      g_PpcContext.Srr0);
                for (W = 0x40B6D300u; W < 0x40B6D400u; W += 16) {
                    Print(L"  NKTBL[0x%08x] %08x %08x %08x %08x\n",
                          W, CpuRead32(W), CpuRead32(W + 4),
                          CpuRead32(W + 8), CpuRead32(W + 0xC));
                }
      
      
    
for (W = 0x40B6D780u; W < 0x40B6D810u; W += 16) {
                    Print(L"  NKDSP[0x%08x] %08x %08x %08x %08x\n",
                          W, CpuRead32(W), CpuRead32(W + 4),
                          CpuRead32(W + 8), CpuRead32(W + 0xC));
                }
                for (W = 0x40B14700u; W < 0x40B14880u; W += 16) {
                    CHAR16 MnA[64], MnB[64], MnC[64], MnD[64];
                    PpcDisasm(W, CpuRead32(W), MnA, sizeof(MnA));
                    PpcDisasm(W + 4, CpuRead32(W + 4), MnB, sizeof(MnB));
                    PpcDisasm(W + 8, CpuRead32(W + 8), MnC, sizeof(MnC));
                    PpcDisasm(W + 0xC, CpuRead32(W + 0xC), MnD, sizeof(MnD));
                    Print(L"  NKHND[0x%08x] %s | %s | %s | %s\n",
                          W, MnA, MnB, MnC, MnD);
                }
                for (W = 0x40B13BF8u; W < 0x40B13D20u; W += 16) {
                    CHAR16 MnA[64], MnB[64], MnC[64], MnD[64];
                    PpcDisasm(W, CpuRead32(W), MnA, sizeof(MnA));
                    PpcDisasm(W + 4, CpuRead32(W + 4), MnB, sizeof(MnB));
                    PpcDisasm(W + 8, CpuRead32(W + 8), MnC, sizeof(MnC));
                    PpcDisasm(W + 0xC, CpuRead32(W + 0xC), MnD, sizeof(MnD));
                    Print(L"  NKCAL[0x%08x] %s | %s | %s | %s\n",
                          W, MnA, MnB, MnC, MnD);
                }
                {
                    CHAR16 MnA[64];
                    Print(L"  NKTBLD 0x40B6D300..0x40B6D400:\n");
                    for (W = 0x40B6D300u; W < 0x40B6D400u; W += 4) {
                        PpcDisasm(W, CpuRead32(W), MnA, sizeof(MnA));
                        Print(L"   0x%08x: %s\n", W, MnA);
                    }
                }
                Print(L"  NKTBL ECB.ctx r1=0x%08x [r1+638]=0x%08x [r1+63C]=0x%08x "
                      L"[r1+640]=0x%08x [r1+644]=0x%08x [r1+648]=0x%08x\n",
                      R1, CpuRead32(R1 + 0x638), CpuRead32(R1 + 0x63C),
                      CpuRead32(R1 + 0x640), CpuRead32(R1 + 0x644),
                      CpuRead32(R1 + 0x648));
                Print(L"  TRAPDIS NK-CALL [r1+5E0..5FF]:\n");
                for (T = R1 + 0x5E0u; T < R1 + 0x600u; T += 16) {
                    Print(L"    0x%08x: %08x %08x %08x %08x\n",
                          T, CpuRead32(T), CpuRead32(T + 4),
                          CpuRead32(T + 8), CpuRead32(T + 0xC));
                }
                Print(L"  TRAPDIS FORK-68K 0x10FFE0..0x110040:\n");
                for (W = 0x10FFE0u; W < 0x110040u; W += 16) {
                    Print(L"    %04x %04x %04x %04x %04x %04x %04x %04x\n",
                          CpuRead16(W), CpuRead16(W + 2), CpuRead16(W + 4), CpuRead16(W + 6),
                          CpuRead16(W + 8), CpuRead16(W + 0xA), CpuRead16(W + 0xC), CpuRead16(W + 0xE));
                }
                Print(L"  TRAPDIS ECB 0xA000..0xA700:\n");
                for (W = 0xA000u; W < 0xA700u; W += 16) {
                    Print(L"    %04x %04x %04x %04x %04x %04x %04x %04x\n",
                          CpuRead16(W), CpuRead16(W + 2), CpuRead16(W + 4), CpuRead16(W + 6),
                          CpuRead16(W + 8), CpuRead16(W + 0xA), CpuRead16(W + 0xC), CpuRead16(W + 0xE));
                }
            }
    // Clear stale pending from any previous batch. Async DEC exceptions
    // raised at loop bottom are intentionally consumed here rather than
    // delivered: once the NK arms DEC early-boot, bottom-raised pendings
    // would otherwise storm the vector handler every iteration and wedge
    // boot inside the early scheduler. The 68K STOP-wake is handled at
    // actual delivery time (see PPC_EXCEPTION_DECREMENTER case below).
    g_PpcContext.ExceptionPending = 0;
            // Asynchronous exceptions (decrementer) are taken at an
            // instruction boundary: SRR0 must be the next instruction to
            // execute, not the just-executed one. Re-executing the rfi/mtmsr
            // that enabled EE would re-trigger the interrupt forever and the
            // interrupted boot-tail handoff would never resume.
            Status = PpcHandleException(Pending,
                                        (Pending == PPC_EXCEPTION_DECREMENTER ||
                                         Pending == PPC_EXCEPTION_INTERRUPT)
                                            ? Next
                                            : Current);
            if (EFI_ERROR(Status)) {
                *ExecutedCount = Executed;
                return Status;
            }
            continue;
        }
        // Advance the guest timebase (TBL/TBU) and decrementer (DEC) "tick"
        // by PPC_TIMEBASE_SCALE per instruction, and request the decrementer
        // interrupt when DEC is negative with interrupts enabled (NanoKernel
        // scheduler tick). The scale approximates a real 603e's timebase rate
        // relative to instruction throughput (~16 MHz TB vs ~50-100 MIPS);
        // larger scales make short timer intervals expire before their
        // servicing code can run, which livelocks the NK scheduler. The
        // interrupt is only raised once the NK has armed DEC via mtspr: an
        // unarmed (reset) DEC must not fire a spurious tick. (WEDGE probe
        // timed the char-wait crawl through two accelerated variants; both
        // conclusively failed -- the crawl is 68K-emulation compute-bound,
        // not virtual-time-bound, and bulk time advance degrades boot.)
        g_PpcContext.TimeBaseL += PPC_TIMEBASE_SCALE;
        if (g_PpcContext.TimeBaseL < PPC_TIMEBASE_SCALE) {
            g_PpcContext.TimeBaseH++;
        }
        g_PpcContext.Spr[SPR_DEC] -= PPC_TIMEBASE_SCALE;
        if (g_PpcContext.Spr[SPR_DEC] & 0x80000000) {
            g_PpcContext.DecrementerNegative = 1;
        }
        // External interrupt (vector 0x500): the DR console's input path is
        // interrupt-driven. Whenever SCC Rx data is queued and the guest has
        // interrupts enabled, request the External (0x500) exception. Priority
        // over the decrementer so console input is serviced promptly; the DC
        // fires again on the next tick anyway. Requires no re-arm at rfi/mtmsr
        // because delivery clears this slot and loop-bottom re-raises as long
        // as the FIFO still has bytes once EE comes back.
        // Proactively install the external-interrupt dispatch table as soon as
        // the KDP/IC descriptor is valid. The DEC ISR shares [IC+0x3C]/[IC+0x40]
        // and fires independently of SCC input; waiting for PpcSccHasData()
        // leaves the table null and the DEC handler rfi's to garbage (0x0C200000).
        if (g_IcdDspTblBase == 0 && g_PpcContext.Spr[272] >= 0xA000u &&
            g_PpcContext.Spr[272] <= 0xC000u) {
            UINT32 KdpIc = CpuRead32(g_PpcContext.Spr[272] - 0x338);
            if (KdpIc >= 0x8000u && KdpIc <= 0xA000u) {
                UINT32 KdpD = g_PpcContext.Spr[272];
                UINT32 TidxD = (KdpD >= 0xA000u && KdpD <= 0xC000u) ?
                               CpuRead16(KdpD - 0x116) : 0;
                UINT32 Cand[6] = { 0x6C00u, 0x6A00u, 0x6800u,
                                   0x6600u, 0x6400u, 0x6200u };
                UINT32 i, c = 0;
                for (i = 0; i < 6; i++) {
                    UINT32 a = Cand[i], j, Free = 1;
                    for (j = 0; j < 0x220u; j += 4) {
                        if (CpuRead32(a + j) != 0) { Free = 0; break; }
                    }
                    if (Free) { c = a; break; }
                }
                if (c == 0) { c = 0x6C00u; }
                g_IcdDspTblBase = c;
                for (i = 0; i < 0x40u; i++) { CpuWrite32(c + i * 4, 0); }
                CpuWrite32(c + 0x100, Next);
                CpuWrite32(c + 0x104, g_PpcContext.Gpr[2]);
                CpuWrite32(c + 0x24, c + 0x100);
                for (i = 0; i < 0x40u; i++) { CpuWrite32(c + 0x120 + i * 4, 0); }
                if (TidxD < 0x40u) {
                    UINT32 Stack = CpuRead32(KdpD - 0x4);
                    CpuWrite32(c + 0x120 + (TidxD << 2), Stack);
                    CpuWrite32(Stack + 0xF69C, g_PpcContext.Msr);
                }
                CpuWrite32(KdpIc + 0x3C, c);
                CpuWrite32(KdpIc + 0x40, c + 0x120);
                Print(L"  ICDSPTBL(base) base=0x%08x tidx=%u P=0x%08x\n",
                      c, TidxD, c + 0x100);
            }
        }
        if (g_PpcContext.ExceptionPending == 0 && PpcSccHasData()) {
            UINT32 Kdp338 = 0;
            if (g_PpcContext.Spr[272] >= 0xA000u && g_PpcContext.Spr[272] <= 0xC000u) {
                Kdp338 = CpuRead32(g_PpcContext.Spr[272] - 0x338);
            }
            // Mirror the SCC-pending state into the guest's interrupt-controller
            // descriptor block (the low-RAM node [KDP-0x338] points at, 0x81C0
            // in this boot). The D0 EXT handler reads IntEvents1 there (+0x20)
            // and takes the safe level>=2 dispatch path only if it reads >= 2;
            // with the guest's own idled value 1 it falls into the [r1+0x5B0]
            // low-priority return path, which crashes mid-rotation (r1=0). Set
            // the SCC bit (bit1) in IntEvents1 and the level-9 pending word
            // (+0x38), and keep the device side of the block populated.
            if (Kdp338 >= 0x8000u && Kdp338 <= 0xA000u) {
                // The D0 EXT handler 0x40B14880 passes the level>=2 gate on
                // [IC+0x20] (IntEvents1 bit1 = SCC) only when it mirrors our
                // pending state; the level-9 ISR 0x40B148E0 then gates on
                // [IC+0x38] (level-9 SCC pending) and [IC+0x44] (priority scan
                // bound). Seed both plus [IC+0x4C] so the dispatch is reached.
                UINT32 E  = CpuRead32(Kdp338 + 0x20);
                UINT32 P  = CpuRead32(Kdp338 + 0x38);
                UINT32 B  = CpuRead32(Kdp338 + 0x44);
                UINT32 N  = CpuRead32(Kdp338 + 0x4C);
                UINT32 Kdp = g_PpcContext.Spr[272];
                UINT32 Nest = (Kdp >= 0xA000u && Kdp <= 0xC000u) ?
                              CpuRead32(Kdp - 0x1C) : 0;
                if ((E & 0x2u) == 0 || (P & 0x2u) == 0 || B < 0x100u || N != Nest) {
                    CpuWrite32(Kdp338 + 0x20, (E | 0x2u));
                    CpuWrite32(Kdp338 + 0x38, (P | 0x2u));
                    CpuWrite32(Kdp338 + 0x44, 0x3FFFFFFFu);
                    CpuWrite32(Kdp338 + 0x4C, Nest);
                    Print(L"  ICMIRROR base=0x%08x IntEvents1=0x%08x Lvl9Pend=0x%08x"
                          L" Bound=0x%08x Nest=0x%08x(+4C->0x%08x)\n",
                          Kdp338, E | 0x2u, P | 0x2u,
                          0x3FFFFFFFu, Nest, N);
                }
                // Mirror the missing DR/SCC dispatch registration. The level-9
                // ISR 0x40B148E0 dispatches through [IC+0x3C] indexed by
                // (level<<2) and [IC+0x40] indexed by (tidx<<2); the real
                // installer (syscall case 0x40B1B24C) never runs in this boot,
                // so both stay 0 and the ISR crashes at lwzx r20,r8,r20 (garbage
                // rfi to 0x0000A003). Build a minimal registration in free low
                // RAM: a per-level dispatch table, one level-9 task vector
                // {SRR0, r2}, and a stack table resuming the guest on the KDP
                // stack. Dispatching into the SCC primitives (0x40B26880/reader
                // 0x40B272E0) deadlocks: they re-acquire the SCC spinlock
                // [KDP+0xF510] that the console session still holds. Instead
                // the wake resumes the preempted task exactly where the EXT
                // interrupted it (Next == the idle give-up 0x40B24F0C); its
                // register state is still live in the vCPU (PPC exceptions do
                // not auto-save GPRs) and dispatch only rewrites r1/r2. The
                // give-up sc 0x2E wake then re-checks SCC input and the loop
                // recycles, letting the FIFO drain naturally. SRR1 comes from
                // [resume_stack-0x964], so seed it with the live MSR (EE on)
                // or the rfi'd task would resume with a garbage machine state.
                {
                    UINT32 Tidx = (Kdp >= 0xA000u && Kdp <= 0xC000u) ?
                                  CpuRead16(Kdp - 0x116) : 0;
                    if (g_IcdDspTblBase == 0) {
                        UINT32 Cand[6] = { 0x6C00u, 0x6A00u, 0x6800u,
                                           0x6600u, 0x6400u, 0x6200u };
                        UINT32 i, c = 0;
                        for (i = 0; i < 6; i++) {
                            UINT32 a = Cand[i], j, Free = 1;
                            for (j = 0; j < 0x220u; j += 4) {
                                if (CpuRead32(a + j) != 0) { Free = 0; break; }
                            }
                            if (Free) { c = a; break; }
                        }
                        if (c == 0) {
                            c = 0x6C00u;
                        }
                        g_IcdDspTblBase = c;
                        // per-level dispatch table (index level*4, 0x100 bytes)
                        for (i = 0; i < 0x40u; i++) {
                            CpuWrite32(c + i * 4, 0);
                        }
                        // level-9 task vector {SRR0, r2} = preempted task resume
                        CpuWrite32(c + 0x100, Next);
                        CpuWrite32(c + 0x104, g_PpcContext.Gpr[2]);
                        CpuWrite32(c + 0x24, c + 0x100);      // A[9<<2] = P
                        // stack table B[tidx<<2] -> KDP stack
                        for (i = 0; i < 0x40u; i++) {
                            CpuWrite32(c + 0x120 + i * 4, 0);
                        }
                        if (Tidx < 0x40u) {
                            UINT32 Stack = (Kdp >= 0xA000u && Kdp <= 0xC000u) ?
                                           CpuRead32(Kdp - 0x4) : 0x77E0u;
                            CpuWrite32(c + 0x120 + (Tidx << 2), Stack);
                            // SRR1 source: the ISR reads [r1+0xF69C] (where r1
                            // is still the KDP stack) and masks it before
                            // mtspr SRR1. Seed it with the live MSR (EE on)
                            // or the rfi'd task would resume with a garbage MSR.
                            CpuWrite32(Stack + 0xF69C, g_PpcContext.Msr);
                        }
                        CpuWrite32(Kdp338 + 0x3C, c);
                        CpuWrite32(Kdp338 + 0x40, c + 0x120);
                        Print(L"  ICDSPTBL base=0x%08x tidx=%u P=0x%08x"
                              L" SRR0=0x%08x r2=0x%08x stack=0x%08x"
                              L" SRR1seed=0x%08x\n",
                              c, Tidx, c + 0x100, Next, g_PpcContext.Gpr[2],
                              (Kdp >= 0xA000u && Kdp <= 0xC000u) ?
                              CpuRead32(Kdp - 0x4) : 0, g_PpcContext.Msr);
                    }
                }
            }
            PpcIntCtrlInstall();
            // Raise EXT only once per batch of freshly queued input. The guest's
            // level-9 ISR does not drain our synthetic SCC FIFO (the wake just
            // resumes the preempted task), so re-raising while head==tail is
            // unchanged produces an endless nested-interrupt storm. GETCH polls
            // the SCC status/data registers directly and consumes the bytes.
            if (g_SccRxFifoHead != g_SccLastRaisedHead &&
                (g_PpcContext.Msr & PPC_MSR_EE) != 0) {
                g_SccLastRaisedHead = g_SccRxFifoHead;
                g_PpcContext.ExceptionPending = PPC_EXCEPTION_INTERRUPT;
            }
            if (g_IntRaiseLogs < 10) {
                g_IntRaiseLogs++;
                Print(L"  INTRAISE PC=0x%08x r1=0x%08x head=%d tail=%d MSR=0x%08x",
                      g_PpcContext.Pc, g_PpcContext.Gpr[1],
                      g_SccRxFifoHead, g_SccRxFifoTail, g_PpcContext.Msr);
                if (Kdp338 >= 0x8000u && Kdp338 <= 0xA000u) {
                    Print(L" [IC=%08x] +20=%08x +24=%08x +38=%08x +3C=%08x +40=%08x +44=%08x +4C=%08x\n",
                          Kdp338, CpuRead32(Kdp338 + 0x20), CpuRead32(Kdp338 + 0x24),
                          CpuRead32(Kdp338 + 0x38), CpuRead32(Kdp338 + 0x3C),
                          CpuRead32(Kdp338 + 0x40), CpuRead32(Kdp338 + 0x44),
                          CpuRead32(Kdp338 + 0x4C));
                } else {
                    Print(L" [IC=0x%08x]\n", Kdp338);
                }
            }
        }
        if (g_PpcContext.DecrementerWritten && g_PpcContext.DecrementerNegative &&
            (g_PpcContext.Msr & PPC_MSR_EE) && g_PpcContext.ExceptionPending == 0 &&
            !g_BootDecGate) {
            g_PpcContext.ExceptionPending = PPC_EXCEPTION_DECREMENTER;
        }
        static int loop_cnt=0; if(g_PpcContext.Pc==0x4090F4F4){ loop_cnt++; if(loop_cnt>5){ extern UINT32 g_LastCupSavedLr; Next = (g_LastCupSavedLr>=0x40800000&&g_LastCupSavedLr<0x50C00000)?g_LastCupSavedLr:(g_PpcContext.Pc+8); loop_cnt=0; } } else { loop_cnt=0; } g_PpcContext.Pc = Next;
        g_C9PrevFetchPc = Current;
        g_C9PrevFetchInstr = Instr;
    }
    Print(L"  PROGRESS[END] PC=0x%08x LR=0x%08x r1=0x%08x r3=0x%08x r8=0x%08x r28=0x%08x SPRG4=0x%08x\n",
          g_PpcContext.Pc, g_PpcContext.Lr, g_PpcContext.Gpr[1], g_PpcContext.Gpr[3],
          g_PpcContext.Gpr[8], g_PpcContext.Gpr[28], g_PpcContext.Spr[272]);
    Print(L"  MSR=0x%08x CR=0x%08x SRR0=0x%08x SRR1=0x%08x CTR=0x%08x XER=0x%08x\n",
          g_PpcContext.Msr, g_PpcContext.Cr, g_PpcContext.Srr0, g_PpcContext.Srr1,
          g_PpcContext.Ctr, g_PpcContext.Xer);
    Print(L"  GPR: r8=0x%08x r9=0x%08x r16=0x%08x r17=0x%08x r18=0x%08x r26=0x%08x r27=0x%08x r28=0x%08x r29=0x%08x r30=0x%08x r31=0x%08x\n",
          g_PpcContext.Gpr[8], g_PpcContext.Gpr[9], g_PpcContext.Gpr[16],
          g_PpcContext.Gpr[17], g_PpcContext.Gpr[18], g_PpcContext.Gpr[26],
          g_PpcContext.Gpr[27], g_PpcContext.Gpr[28], g_PpcContext.Gpr[29],
          g_PpcContext.Gpr[30], g_PpcContext.Gpr[31]);
    {
        UINTN A;
        for (A = 0x00000000u; A < 0x00000300u; A += 16) {
            Print(L"  LOW[0x%08x] %08x %08x %08x %08x\n",
                  A, CpuRead32(A), CpuRead32(A + 4),
                  CpuRead32(A + 8), CpuRead32(A + 12));
        }
    }
    {
        UINTN A, W;
        UINT32 Loops[][2] = { { 0x40A00000u, 0x40A01000u }, { 0x40B10000u, 0x40B16000u },
                              { 0x40B11B00u, 0x40B11E60u }, { 0x40B1F800u, 0x40B1FC00u },
                              { 0x40B23F00u, 0x40B24400u }, { 0x40B26000u, 0x40B28000u },
                              { 0x40B28700u, 0x40B28B00u }, { 0x40B23700u, 0x40B23800u } };
        for (W = 0; W < 8; W++) {
            for (A = Loops[W][0]; A < Loops[W][1]; A += 16) {
                Print(L"  ROM[0x%08x] %08x %08x %08x %08x\n",
                      A, CpuRead32(A), CpuRead32(A + 4),
                      CpuRead32(A + 8), CpuRead32(A + 12));
            }
        }
    }
    if (LogUnsupported) {
        UINTN I;
        CHAR16 Mn[16];
        Print(L"--- last %d instructions (budget stop) ---\n", TailCount);
        for (I = 0; I < TailCount && I < 300; I++) {
            UINTN Idx = (TailStart + TailCount - 1 - I) % 4096;
            PpcDecodeInstruction(TailInst[Idx], Mn, sizeof(Mn));
            Print(L"  TRACE[-%d] PC=0x%08x 0x%08x %s\n",
                  (UINTN)I + 1, TailPc[Idx], TailInst[Idx], Mn);
        }
    }
    if (g_C13JmpN != 0 && g_C13StopN == 0u) {
        Print(L"C13END[0] pc=0x%08x lr=0x%08x r2=0x%08x r3=0x%08x executed=%u\n",
              (UINTN)g_PpcContext.Pc,
              (UINTN)g_PpcContext.Lr,
              (UINTN)g_PpcContext.Gpr[2],
              (UINTN)g_PpcContext.Gpr[3],
              (UINT64)Executed);
        g_C13StopN++;
    }
    *ExecutedCount = Executed;
    return EFI_SUCCESS;
}
// ---------------------------------------------------------------------------
// Instruction decode to a short mnemonic
// ---------------------------------------------------------------------------
static const CHAR16* g_DOpcodeNames[] = {
    L"reserved", L"reserved", L"reserved", L"twi",      L"reserved", L"reserved",
    L"reserved", L"mulli",    L"subfic",   L"dozi",     L"cmpli",    L"cmpi",
    L"addic",    L"addic.",   L"addi",     L"addis",    L"bc",       L"sc",
    L"b",        L"XL-form",  L"rlwimi",   L"rlwinm",   L"reserved", L"rlwnm",
    L"ori",      L"oris",     L"xori",     L"xoris",    L"andi.",    L"andis.",
    L"reserved", L"X-form",   L"lwz",      L"lwzu",     L"lbz",      L"lbzu",
    L"stw",      L"stwu",     L"stb",      L"stbu",     L"lhz",      L"lhzu",
    L"lha",      L"lhau",     L"sth",      L"sthu",     L"lmw",      L"stmw"
};
EFI_STATUS
PpcDecodeInstruction (
    IN  UINT32  Instruction,
    OUT CHAR16* Buffer,
    IN  UINTN   BufferSize
    )
{
    UINT32 w = Instruction;
    UINT32 Op = OP(w);
    const CHAR16* Name;
    if (Buffer == NULL || BufferSize < 16) {
        return EFI_INVALID_PARAMETER;
    }
    Buffer[0] = 0;
    if (Op < 48) {
        Name = g_DOpcodeNames[Op];
    } else if (Op >= 48 && Op <= 63) {
        switch (Op) {
        case 48:  Name = L"lfs";    break;
        case 49:  Name = L"lfsu";   break;
        case 50:  Name = L"lfd";    break;
        case 51:  Name = L"lfdu";   break;
        case 52:  Name = L"stfs";   break;
        case 53:  Name = L"stfsu";  break;
        case 54:  Name = L"stfd";   break;
        case 55:  Name = L"stfdu";  break;
        case 59:
        case 63:
            {
                UINT32 X5 = (w >> 1) & 0x1F;
                BOOLEAN Sng = (Op == 59);
                // A-form ops share the primary opcode with the X-form FP ops;
                // they are recognised by their 5-bit XO (bits 26-30).
                if (X5 == XOAF_FMUL) {
                    Name = Sng ? L"fmuls" : L"fmul";
                    break;
                }
                switch (X5) {
                case XOAF_FMSUB:  Name = Sng ? L"fmsubs"  : L"fmsub";  break;
                case XOAF_FMADD:  Name = Sng ? L"fmadds"  : L"fmadd";  break;
                case XOAF_FNMSUB: Name = Sng ? L"fnmsubs" : L"fnmsub"; break;
                case XOAF_FNMADD: Name = Sng ? L"fnmadds" : L"fnmadd"; break;
                case XOFP_FSEL:   Name = L"fsel";   break;
                default:
                    switch (XO10(w)) {
                    case XOFP_FCMPU:   Name = L"fcmpu";   break;
                    case XOFP_FCMPO:   Name = L"fcmpo";   break;
                    case XOFP_FCTIW:   Name = L"fctiw";   break;
                    case XOFP_FCTIWZ:  Name = L"fctiwz";  break;
                    case XOFP_FRSP:    Name = L"frsp";    break;
                    case XOFP_MFFS:    Name = L"mffs";    break;
                    case XOFP_MTFSF:   Name = L"mtfsf";   break;
                    case XOFP_MTFSFI:  Name = L"mtfsfi";  break;
                    case XOFP_MTFSB0:  Name = L"mtfsb0";  break;
                    case XOFP_MTFSB1:  Name = L"mtfsb1";  break;
                    case XOFP_FABS:    Name = L"fabs";    break;
                    case XOFP_FNABS:   Name = L"fnabs";   break;
                    case XOFP_FNEG:    Name = L"fneg";    break;
                    case XOFP_FMR:     Name = L"fmr";     break;
                    case XOFP_FDIV:    Name = Sng ? L"fdivs" : L"fdiv";  break;
                    case XOFP_FSUB:    Name = Sng ? L"fsubs" : L"fsub";  break;
                    case XOFP_FADD:    Name = Sng ? L"fadds" : L"fadd";  break;
                    case XOFP_FSQRT:   Name = Sng ? L"fsqrts": L"fsqrt"; break;
                    case XOFP_FRES:    Name = L"fres";    break;
                    default:           Name = L"FP-op";   break;
                    }
                    break;
                }
            }
            break;
        default: Name = L"fpu/reserved"; break;
        }
    } else {
        Name = L"fpu/reserved";
    }
    if (Op == 31) {
        // XO10() keeps the 9-bit XO field plus the OE bit (0x200). XO() clears
        // bit 0, which drops the low bit of odd-valued XO fields (mullw=235,
        // divw=491, the 601 mul/div/divs/maskg/maskir/rrib), so decode from
        // XO10() so those mnemonics resolve. Rc is a separate word bit 31.
        switch (XO10(w)) {
        case XO_ADD:       Name = L"add";   break;
        case XO_SUBF:      Name = L"subf";  break;
        case XO_AND:       Name = L"and";   break;
        case XO_OR:        Name = L"or";    break;
        case XO_XOR:       Name = L"xor";   break;
        case XO_NOR:       Name = L"nor";   break;
        case XO_CMP:       Name = L"cmp";   break;
        case XO_MFCR:       Name = L"mfcr";  break;
        case XO_CMPL:       Name = L"cmpl";  break;
        case XO_MFSPR:     Name = L"mfspr"; break;
        case XO_MTSPR:     Name = L"mtspr"; break;
        case XO_MFSR:      Name = L"mfsr";  break;
        case XO_MTSR:      Name = L"mtsr";  break;
        case XO_MFSRIN:    Name = L"mfsrin";break;
        case XO_MTSRIN:    Name = L"mtsrin";break;
        case XO_SLW:       Name = L"slw";   break;
        case XO_SRW:       Name = L"srw";   break;
        case XO_SRAW:      Name = L"sraw";  break;
        case XO_SRAWI:     Name = L"srawi"; break;
        case XO_EXTSH:     Name = L"extsh"; break;
        case XO_EXTSB:     Name = L"extsb"; break;
        case XO_CNTLZW:    Name = L"cntlzw";break;
        case XO_MULLW:     Name = L"mullw"; break;
        case XO_MULHW:     Name = L"mulhw"; break;
        case XO_MULHWU:    Name = L"mulhwu";break;
        case XO_DIVW:      Name = L"divw";  break;
        case XO_DIVWU:     Name = L"divwu"; break;
        case XO_NEG:       Name = L"neg";   break;
        case XO_LWZX:      Name = L"lwzx";  break;
        case XO_LWZUX:     Name = L"lwzux"; break;
        case XO_LBZX:      Name = L"lbzx";  break;
        case XO_LHZX:      Name = L"lhzx";  break;
        case XO_LHAX:      Name = L"lhax";  break;
        case XO_LWBRX:     Name = L"lwbrx"; break;
        case XO_LHBRX:     Name = L"lhbrx"; break;
        case XO_STWX:      Name = L"stwx";  break;
        case XO_STBX:      Name = L"stbx";  break;
        case XO_STHX:      Name = L"sthx";  break;
        case XO_SYNC:      Name = L"sync";  break;
        case XO_TLBSYNC:   Name = L"tlbsync"; break;
        case XO_EIEIO:     Name = L"eieio"; break;
        case XO_MUL:       Name = L"mul";   break;
        case XO_DIV:       Name = L"div";   break;
        case XO_DIVS:      Name = L"divs";  break;
        case XO_ABS:       Name = L"abs";   break;
        case XO_NABS:      Name = L"nabs";  break;
        case XO_DOZ:       Name = L"doz";   break;
        case XO_MASKG:     Name = L"maskg"; break;
        case XO_MASKIR:    Name = L"maskir";break;
        case XO_RRIB:      Name = L"rrib";  break;
        case XO_ECIWX:     Name = L"eciwx"; break;
        case XO_ECOWX:     Name = L"ecowx"; break;
        default:           Name = L"X-op";  break;
        }
    } else if (Op == 19) {
        switch (XO10(w)) {
        case XO19_BCLR:    Name = L"bclr";  break;
        case XO19_BCCTR:   Name = L"bcctr"; break;
        case XO19_RFI:     Name = L"rfi";   break;
        case XO19_ISYNC:   Name = L"isync"; break;
        case XO19_MCRF:    Name = L"mcrf";  break;
        case XO19_CRNOR:   Name = L"crnor"; break;
        case XO19_CRANDC:  Name = L"crandc";break;
        case XO19_CRXOR:   Name = L"crxor"; break;
        case XO19_CRNAND:  Name = L"crnand";break;
        case XO19_CRAND:   Name = L"crand"; break;
        case XO19_CREQV:   Name = L"creqv"; break;
        case XO19_CRORC:   Name = L"crorc"; break;
        case XO19_CROR:    Name = L"cror";  break;
        default:           Name = L"XL-op"; break;
        }
    }
    StrnCpy(Buffer, Name, BufferSize / sizeof(CHAR16) - 1);
    return EFI_SUCCESS;
}
// ---------------------------------------------------------------------------
// Operand-level disassembly of a single instruction (for NK dispatch dumps).
// Handles the D/I/B/X/rot/XL classes the 0x700 handler / DR stubs use.
// ---------------------------------------------------------------------------
static const CHAR16* g_PdReg[32] = {
    L"r0", L"r1", L"r2", L"r3", L"r4", L"r5", L"r6", L"r7",
    L"r8", L"r9", L"r10", L"r11", L"r12", L"r13", L"r14", L"r15",
    L"r16", L"r17", L"r18", L"r19", L"r20", L"r21", L"r22", L"r23",
    L"r24", L"r25", L"r26", L"r27", L"r28", L"r29", L"r30", L"r31"
};
static void
PpcDisasm (
    IN UINT32 Address,
    IN UINT32 w,
    OUT CHAR16* Out,
    IN UINTN OutSize
    )
{
    UINT32 Op = OP(w);
    UINT32 Rt = (w >> 21) & 0x1F;
    UINT32 Rs = (w >> 21) & 0x1F;
    UINT32 Ra = (w >> 16) & 0x1F;
    UINT32 Rb = (w >> 11) & 0x1F;
    INT16  D16 = (INT16)(w & 0xFFFF);
    const CHAR16* RtS = g_PdReg[Rt];
    const CHAR16* RsS = g_PdReg[Rs];
    const CHAR16* RaS = g_PdReg[Ra];
    const CHAR16* RbS = g_PdReg[Rb];
    if (Out == NULL || OutSize < 16) return;
    Out[0] = 0;
    switch (Op) {
    case 3:
        UnicodeSPrint(Out, OutSize, L"twi %u,%s,%d", (w >> 21) & 0x1F, RaS, D16);
        break;
    case 10:
        UnicodeSPrint(Out, OutSize, L"cmplwi %s,0x%x", RaS, w & 0xFFFF);
        break;
    case 11:
        UnicodeSPrint(Out, OutSize, L"cmpwi %s,%d", RaS, D16);
        break;
    case 12:
        UnicodeSPrint(Out, OutSize, L"addic %s,%s,%d", RtS, RaS, D16);
        break;
    case 14:
        UnicodeSPrint(Out, OutSize, L"addi %s,%s,%d", RtS, RaS, D16);
        break;
    case 15:
        UnicodeSPrint(Out, OutSize, L"addis %s,%s,%d", RtS, RaS, D16);
        break;
    case 16:
        {
            UINT32 Bo = (w >> 21) & 0x1F;
            UINT32 Bi = (w >> 16) & 0x1F;
            INT32  Bd = (INT32)(INT16)((w >> 2) & 0x3FFF) * 4;
            if ((w & 0x400)!=0 && (w & 2)!=0)  /* unused */
            {
            }
            if ((w & 2) != 0) {
                UnicodeSPrint(Out, OutSize, L"bc %u,%u,0x%x%s", Bo, Bi,
                       (UINT32)(INT32)Bd, (w & 1) ? L"+" : L"");
            } else {
                UnicodeSPrint(Out, OutSize, L"bc %u,%u,%s", Bo, Bi,
                       (w & 1) ? L"+0x" : L"");
            }
        }
        break;
    case 18:
        {
            // Branch: LI = bits 25..2 (24-bit) sign-extended then <<2.
            INT32 Li = (INT32)((w & 0x03FFFFFCu) << 6);  // shift off, sign bits above
            Li = (Li >> 6);                               // arithmetic <<2 after sext
            if ((w & 2) != 0) {
                UnicodeSPrint(Out, OutSize, L"b %s0x%x", (w & 1) ? L"la " : L"a ", (UINT32)(INT32)Li);
            } else {
                UnicodeSPrint(Out, OutSize, L"b%s0x%08x", (w & 1) ? L"l " : L" ",
                       Address + (UINT32)Li);
            }
        }
        break;
    case 20:
        UnicodeSPrint(Out, OutSize, L"rlwimi %s,%s,%u,%u,%u", RsS, RaS,
               (w >> 11) & 0x1F, (w >> 6) & 0x1F, (w >> 1) & 0x1F);
        break;
    case 21:
        UnicodeSPrint(Out, OutSize, L"rlwinm %s,%s,%u,%u,%u", RsS, RaS,
               (w >> 11) & 0x1F, (w >> 6) & 0x1F, (w >> 1) & 0x1F);
        break;
    case 23:
        UnicodeSPrint(Out, OutSize, L"rlwnm %s,%s,%s,%u,%u", RsS, RaS, RbS,
               (w >> 6) & 0x1F, (w >> 1) & 0x1F);
        break;
    case 24: UnicodeSPrint(Out, OutSize, L"ori %s,%s,0x%x", RsS, RaS, w & 0xFFFF); break;
    case 25: UnicodeSPrint(Out, OutSize, L"oris %s,%s,0x%x", RsS, RaS, w & 0xFFFF); break;
    case 26: UnicodeSPrint(Out, OutSize, L"xori %s,%s,0x%x", RsS, RaS, w & 0xFFFF); break;
    case 27: UnicodeSPrint(Out, OutSize, L"xoris %s,%s,0x%x", RsS, RaS, w & 0xFFFF); break;
    case 28: UnicodeSPrint(Out, OutSize, L"andi. %s,%s,0x%x", RsS, RaS, w & 0xFFFF); break;
    case 29: UnicodeSPrint(Out, OutSize, L"andis. %s,%s,0x%x", RsS, RaS, w & 0xFFFF); break;
    case 32: UnicodeSPrint(Out, OutSize, L"lwz %s,%d(%s)", RtS, D16, RaS); break;
    case 33: UnicodeSPrint(Out, OutSize, L"lwzu %s,%d(%s)", RtS, D16, RaS); break;
    case 34: UnicodeSPrint(Out, OutSize, L"lbz %s,%d(%s)", RtS, D16, RaS); break;
    case 36: UnicodeSPrint(Out, OutSize, L"stw %s,%d(%s)", RsS, D16, RaS); break;
    case 37: UnicodeSPrint(Out, OutSize, L"stwu %s,%d(%s)", RsS, D16, RaS); break;
    case 38: UnicodeSPrint(Out, OutSize, L"stb %s,%d(%s)", RsS, D16, RaS); break;
    case 40: UnicodeSPrint(Out, OutSize, L"lhz %s,%d(%s)", RtS, D16, RaS); break;
    case 42: UnicodeSPrint(Out, OutSize, L"lha %s,%d(%s)", RtS, D16, RaS); break;
    case 44: UnicodeSPrint(Out, OutSize, L"sth %s,%d(%s)", RsS, D16, RaS); break;
    case 46: UnicodeSPrint(Out, OutSize, L"lmw %s,%d(%s)", RtS, D16, RaS); break;
    case 47: UnicodeSPrint(Out, OutSize, L"stmw %s,%d(%s)", RsS, D16, RaS); break;
    case 19:
        switch ((w >> 1) & 0x3FF) {
        case 16:  UnicodeSPrint(Out, OutSize, L"bclr %u,%u%s", (w >> 21) & 0x1F,
                         (w >> 16) & 0x1F, (w & 1) ? L"+" : L""); break;
        case 528: UnicodeSPrint(Out, OutSize, L"bcctr %u,%u%s", (w >> 21) & 0x1F,
                         (w >> 16) & 0x1F, (w & 1) ? L"+" : L""); break;
        case 18:  UnicodeSPrint(Out, OutSize, L"rfi"); break;
        case 150: UnicodeSPrint(Out, OutSize, L"isync"); break;
        default:  UnicodeSPrint(Out, OutSize, L"xl-op %u", (w >> 1) & 0x3FF); break;
        }
        break;
    case 31:
        switch ((w >> 1) & 0x3FF) {
        case 23:   UnicodeSPrint(Out, OutSize, L"lwzx %s,%s,%s", RtS, RaS, RbS); break;
        case 55:   UnicodeSPrint(Out, OutSize, L"lwzux %s,%s,%s", RtS, RaS, RbS); break;
        case 87:   UnicodeSPrint(Out, OutSize, L"lbzx %s,%s,%s", RtS, RaS, RbS); break;
        case 279:  UnicodeSPrint(Out, OutSize, L"lhzx %s,%s,%s", RtS, RaS, RbS); break;
        case 311:  UnicodeSPrint(Out, OutSize, L"lhax %s,%s,%s", RtS, RaS, RbS); break;
        case 151:  UnicodeSPrint(Out, OutSize, L"stwx %s,%s,%s", RsS, RaS, RbS); break;
        case 183:  UnicodeSPrint(Out, OutSize, L"stbx %s,%s,%s", RsS, RaS, RbS); break;
        case 407:  UnicodeSPrint(Out, OutSize, L"sthx %s,%s,%s", RsS, RaS, RbS); break;
        case 266:  UnicodeSPrint(Out, OutSize, L"add %s,%s,%s", RtS, RaS, RbS); break;
        case 40:   UnicodeSPrint(Out, OutSize, L"subf %s,%s,%s", RtS, RaS, RbS); break;
        case 28:   UnicodeSPrint(Out, OutSize, L"and %s,%s,%s", RsS, RaS, RbS); break;
        case 444:  UnicodeSPrint(Out, OutSize, L"or %s,%s,%s", RsS, RaS, RbS); break;
        case 316:  UnicodeSPrint(Out, OutSize, L"xor %s,%s,%s", RsS, RaS, RbS); break;
        case 124:  UnicodeSPrint(Out, OutSize, L"nor %s,%s,%s", RsS, RaS, RbS); break;
        case 32:
            UnicodeSPrint(Out, OutSize, L"cmpl %u,%s,%s", (w >> 23) & 0x3, RaS, RbS);
            break;
        case 0:
            UnicodeSPrint(Out, OutSize, L"cmp %u,%s,%s", (w >> 23) & 0x3, RaS, RbS);
            break;
        case 339:
            UnicodeSPrint(Out, OutSize, L"mfspr %s,%u", RtS,
                   (((w >> 16) & 0x1F) << 5) | ((w >> 11) & 0x1F));
            break;
        case 467:
            UnicodeSPrint(Out, OutSize, L"mtspr %u,%s",
                   (((w >> 16) & 0x1F) << 5) | ((w >> 11) & 0x1F), RsS);
            break;
        case 24:   UnicodeSPrint(Out, OutSize, L"slw %s,%s,%s", RsS, RaS, RbS); break;
        case 536:  UnicodeSPrint(Out, OutSize, L"srw %s,%s,%s", RsS, RaS, RbS); break;
        case 792:  UnicodeSPrint(Out, OutSize, L"sraw %s,%s,%s", RsS, RaS, RbS); break;
        case 824:  UnicodeSPrint(Out, OutSize, L"srawi %s,%s,%u", RsS, RaS,
                          (w >> 11) & 0x1F); break;
        case 922:  UnicodeSPrint(Out, OutSize, L"extsh %s,%s", RsS, RaS); break;
        case 954:  UnicodeSPrint(Out, OutSize, L"extsb %s,%s", RsS, RaS); break;
        case 26:   UnicodeSPrint(Out, OutSize, L"cntlzw %s,%s", RsS, RaS); break;
        case 235:  UnicodeSPrint(Out, OutSize, L"mullw %s,%s,%s", RtS, RaS, RbS); break;
        case 11:   UnicodeSPrint(Out, OutSize, L"mulhw %s,%s,%s", RtS, RaS, RbS); break;
        case 104:  UnicodeSPrint(Out, OutSize, L"neg %s,%s", RtS, RaS); break;
        case 598:  UnicodeSPrint(Out, OutSize, L"sync"); break;
        case 210:  UnicodeSPrint(Out, OutSize, L"mtsr %u,%s", (w >> 16) & 0xF, RsS); break;
        case 336:  UnicodeSPrint(Out, OutSize, L"mfsr %s,%u", RtS, (w >> 16) & 0xF); break;
        default:   UnicodeSPrint(Out, OutSize, L"x-op %u", (w >> 1) & 0x3FF); break;
        }
        break;
    default:
        UnicodeSPrint(Out, OutSize, L"op%u", Op);
        break;
    }
}
