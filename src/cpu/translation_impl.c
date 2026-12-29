#include "interpreter.h"
#include "translation.h"
#include <efi.h>
#include <efilib.h>

// Separate from g_MsrTraceCount so the MSR-write trace keeps its full budget:
// the idle `sc` raises thousands of identical 0xC00 entries per second and
// would otherwise consume the whole cap before the interesting rfi happens.
UINT32 g_ExcTraceCount = 0;
extern VOID PpcRecordMsrWrite (IN UINT32 Pc, IN UINT32 OldMsr, IN UINT32 NewMsr, IN UINT32 Kind);
extern VOID PpcC16EnterNkBank (IN UINT32 Vector);
extern VOID PpcC16ExitNkBank (IN UINT32 Srr0);

// ---------------------------------------------------------------------------
// Context initialization
// ---------------------------------------------------------------------------

EFI_STATUS
EFIAPI
PpcInitializeTranslationContext (
    VOID
    )
{
    ZeroMem(&g_PpcContext, sizeof(g_PpcContext));
    g_PpcContext.Msr = 0;
    g_PpcContext.Pc = 0;
    return EFI_SUCCESS;
}

// ---------------------------------------------------------------------------
// Register access (public API backed by the interpreter context)
// ---------------------------------------------------------------------------

EFI_STATUS
EFIAPI
PpcGetRegisterValue (
    IN  UINT8  RegisterNumber,
    OUT UINT32* Value
    )
{
    if (Value == NULL) {
        return EFI_INVALID_PARAMETER;
    }

    if (RegisterNumber < 32) {
        *Value = g_PpcContext.Gpr[RegisterNumber];
        return EFI_SUCCESS;
    }

    switch (RegisterNumber) {
        case PPC_REG_MSR:  *Value = g_PpcContext.Msr;  return EFI_SUCCESS;
        case PPC_REG_SRR0: *Value = g_PpcContext.Srr0; return EFI_SUCCESS;
        case PPC_REG_SRR1: *Value = g_PpcContext.Srr1; return EFI_SUCCESS;
        case PPC_REG_CTR:  *Value = g_PpcContext.Ctr;  return EFI_SUCCESS;
        case PPC_REG_LR:   *Value = g_PpcContext.Lr;   return EFI_SUCCESS;
        case PPC_REG_CR:   *Value = g_PpcContext.Cr;   return EFI_SUCCESS;
        case PPC_REG_XER:  *Value = g_PpcContext.Xer;  return EFI_SUCCESS;
        case PPC_REG_PC:   *Value = g_PpcContext.Pc;   return EFI_SUCCESS;
        case PPC_REG_FPSCR:*Value = g_PpcContext.Fpscr;return EFI_SUCCESS;
        default:           return EFI_INVALID_PARAMETER;
    }
}

EFI_STATUS
EFIAPI
PpcSetRegisterValue (
    IN UINT8  RegisterNumber,
    IN UINT32 Value
    )
{
    if (RegisterNumber < 32) {
        g_PpcContext.Gpr[RegisterNumber] = Value;
        return EFI_SUCCESS;
    }

    switch (RegisterNumber) {
        case PPC_REG_MSR:
            PpcRecordMsrWrite (g_PpcContext.Pc, g_PpcContext.Msr, Value, 4u);
            g_PpcContext.Msr = Value;
            return EFI_SUCCESS;
        case PPC_REG_SRR0: g_PpcContext.Srr0 = Value; return EFI_SUCCESS;
        case PPC_REG_SRR1: g_PpcContext.Srr1 = Value; return EFI_SUCCESS;
        case PPC_REG_CTR:  g_PpcContext.Ctr  = Value; return EFI_SUCCESS;
        case PPC_REG_LR:   g_PpcContext.Lr   = Value; return EFI_SUCCESS;
        case PPC_REG_CR:   g_PpcContext.Cr   = Value; return EFI_SUCCESS;
        case PPC_REG_XER:  g_PpcContext.Xer  = Value; return EFI_SUCCESS;
        case PPC_REG_PC:   g_PpcContext.Pc   = Value; return EFI_SUCCESS;
        case PPC_REG_FPSCR:g_PpcContext.Fpscr= Value; return EFI_SUCCESS;
        default:           return EFI_INVALID_PARAMETER;
    }
}

UINT32
PpcGetGprValue (
    IN UINT8 RegisterNumber
    )
{
    if (RegisterNumber < 32) {
        return g_PpcContext.Gpr[RegisterNumber];
    }
    return 0;
}

VOID
PpcSetGprValue (
    IN UINT8 RegisterNumber,
    IN UINT32 Value
    )
{
    if (RegisterNumber < 32) {
        g_PpcContext.Gpr[RegisterNumber] = Value;
    }
}

UINT64
PpcGetFprValue (
    IN UINT8 RegisterNumber
    )
{
    if (RegisterNumber < 32) {
        return g_PpcContext.Fpr[RegisterNumber];
    }
    return 0;
}

VOID
PpcSetFprValue (
    IN UINT8  RegisterNumber,
    IN UINT64 Value
    )
{
    if (RegisterNumber < 32) {
        g_PpcContext.Fpr[RegisterNumber] = Value;
    }
}

UINT32
PpcGetFpscrValue (
    VOID
    )
{
    return g_PpcContext.Fpscr;
}

VOID
PpcSetFpscrValue (
    IN UINT32 Value
    )
{
    g_PpcContext.Fpscr = Value;
}

// ---------------------------------------------------------------------------
// CPU self-test
// ---------------------------------------------------------------------------

static UINTN g_SelfTestPasses    = 0;
static UINTN g_SelfTestFailures  = 0;

static VOID
SelfTestCheck (
    IN BOOLEAN Ok,
    IN CHAR16* Name
    )
{
    if (Ok) {
        g_SelfTestPasses++;
        Print(L"  [PASS] %s\n", Name);
    } else {
        g_SelfTestFailures++;
        Print(L"  [FAIL] %s\n", Name);
    }
}

// 256-byte window mapped at guest addresses 0x10000..0x100FF for load/store tests
static UINT8 g_SelfTestMem[256];

static UINT8
SelfTestReadByte (
    IN UINT32 Address
    )
{
    if (Address >= 0x10000 && Address < 0x10100) {
        return g_SelfTestMem[Address - 0x10000];
    }
    return 0;
}

static VOID
SelfTestWriteByte (
    IN UINT32 Address,
    IN UINT8  Value
    )
{
    if (Address >= 0x10000 && Address < 0x10100) {
        g_SelfTestMem[Address - 0x10000] = Value;
    }
}

EFI_STATUS
EFIAPI
PpcRunSelfTest (
    VOID
    )
{
    UINT32   Next = 0;
    UINT32   RegVal = 0;
    EFI_STATUS Status;

    g_SelfTestPasses   = 0;
    g_SelfTestFailures = 0;

    Print(L"--- PowerPC CPU Self-Test ---\n");

    // Reset the CPU to a known state
    ZeroMem(&g_PpcContext, sizeof(g_PpcContext));

    // 1. addi r3, r0, 5
    Status = PpcExecuteInstruction(0x38600005, 0x1000, &Next);
    SelfTestCheck(Status == EFI_SUCCESS && PpcGetGprValue(3) == 5 && Next == 0x1004,
                  L"addi r3,r0,5 -> r3=5");

    // 2. addic r3, r3, -1 with r3=1 -> r3=0, XER[CA] set
    PpcSetGprValue(3, 1);
    g_PpcContext.Xer = 0;
    Status = PpcExecuteInstruction(0x3063FFFF, 0x1004, &Next);
    SelfTestCheck(Status == EFI_SUCCESS && PpcGetGprValue(3) == 0 &&
                  (g_PpcContext.Xer & PPC_XER_CA) != 0,
                  L"addic r3,r3,-1 -> r3=0, CA set");

    // 3. addic. r4, r3, 0 with r3=0 -> r4=0, CR0=EQ
    PpcSetGprValue(3, 0);
    Status = PpcExecuteInstruction(0x34830000, 0x1008, &Next);
    SelfTestCheck(Status == EFI_SUCCESS && PpcGetGprValue(4) == 0 &&
                  ((g_PpcContext.Cr >> 28) & 0xF) == PPC_CR_EQ,
                  L"addic. r4,r3,0 -> CR0=EQ");

    // 4. add r5, r3, r4 (r3=5, r4=3) -> r5=8
    PpcSetGprValue(3, 5);
    PpcSetGprValue(4, 3);
    Status = PpcExecuteInstruction(0x7CA32214, 0x100C, &Next);
    SelfTestCheck(Status == EFI_SUCCESS && PpcGetGprValue(5) == 8,
                  L"add r5,r3,r4 -> r5=8");

    // 5. subf r6, r4, r3 -> r6 = r3 - r4 = 2
    Status = PpcExecuteInstruction(0x7CC41850, 0x1010, &Next);
    SelfTestCheck(Status == EFI_SUCCESS && PpcGetGprValue(6) == 2,
                  L"subf r6,r4,r3 -> r6=2");

    // 6. ori r7, r0, 0xFF -> r7 = GPR0 | 0xFF = 0xFF
    PpcSetGprValue(0, 0);
    Status = PpcExecuteInstruction(0x600700FF, 0x1014, &Next);
    SelfTestCheck(Status == EFI_SUCCESS && PpcGetGprValue(7) == 0xFF,
                  L"ori r7,r0,0xFF -> r7=0xFF");

    // 7. cmp cr0, r3, r4 (r3=5 > r4=3) -> CR0=GT
    g_PpcContext.Xer = 0;
    Status = PpcExecuteInstruction(0x7C032000, 0x1018, &Next);
    SelfTestCheck(Status == EFI_SUCCESS && ((g_PpcContext.Cr >> 28) & 0xF) == PPC_CR_GT,
                  L"cmp r3,r4 (5>3) -> CR0=GT");

    // 8. cmp cr0, r3, r4 (r3=5 == r4=5) -> CR0=EQ
    PpcSetGprValue(4, 5);
    Status = PpcExecuteInstruction(0x7C032000, 0x101C, &Next);
    SelfTestCheck(Status == EFI_SUCCESS && ((g_PpcContext.Cr >> 28) & 0xF) == PPC_CR_EQ,
                  L"cmp r3,r4 (5==5) -> CR0=EQ");

    // 9. bc BO=16 (bdnz): CTR=2 -> taken, CTR becomes 1
    PpcSetRegisterValue(PPC_REG_CTR, 2);
    Status = PpcExecuteInstruction(0x42000008, 0x2000, &Next);
    PpcGetRegisterValue(PPC_REG_CTR, &RegVal);
    SelfTestCheck(Status == EFI_SUCCESS && Next == 0x2008 && RegVal == 1,
                  L"bc bdnz taken, CTR 2->1, next=+8");

    // 10. bc BO=16 again with CTR=1 -> not taken, CTR becomes 0
    Status = PpcExecuteInstruction(0x42000008, 0x2008, &Next);
    PpcGetRegisterValue(PPC_REG_CTR, &RegVal);
    SelfTestCheck(Status == EFI_SUCCESS && Next == 0x200C && RegVal == 0,
                  L"bc bdnz not taken, CTR 1->0, next=+4");

    // 11. bl +0 -> LR = 0x3004, next = 0x3000
    Status = PpcExecuteInstruction(0x48000001, 0x3000, &Next);
    PpcGetRegisterValue(PPC_REG_LR, &RegVal);
    SelfTestCheck(Status == EFI_SUCCESS && Next == 0x3000 && RegVal == 0x3004,
                  L"bl +0 -> LR=0x3004, next=current");

    // 12. rlwinm r8, r3, 1, 0, 31 (r3=1) -> r8=2
    PpcSetGprValue(3, 1);
    Status = PpcExecuteInstruction(0x5468083E, 0x3004, &Next);
    SelfTestCheck(Status == EFI_SUCCESS && PpcGetGprValue(8) == 2,
                  L"rlwinm r8,r3,1,0,31 -> r8=2");

    // 13. mtspr lr, r3 then mfspr r9, lr -> r9 = r3
    PpcSetGprValue(3, 0xDEADBEEF);
    Status = PpcExecuteInstruction(0x7C6803A6, 0x3008, &Next);
    SelfTestCheck(Status == EFI_SUCCESS, L"mtspr lr,r3");

    Status = PpcExecuteInstruction(0x7D2802A6, 0x300C, &Next);
    SelfTestCheck(Status == EFI_SUCCESS && PpcGetGprValue(9) == 0xDEADBEEF,
                  L"mfspr r9,lr -> r9=0xDEADBEEF");

    // 14. srawi r12, r10, 4 (r10=0x80000001) -> r12=0xF8000000, XER[CA] set
    PpcSetGprValue(10, 0x80000001);
    g_PpcContext.Xer = 0;
    Status = PpcExecuteInstruction(0x7D4C2670, 0x3010, &Next);
    SelfTestCheck(Status == EFI_SUCCESS && PpcGetGprValue(12) == 0xF8000000 &&
                  (g_PpcContext.Xer & PPC_XER_CA) != 0,
                  L"srawi r12,r10,4 -> 0xF8000000, CA set");

    // 15. Unsupported opcode must report EFI_UNSUPPORTED
    Status = PpcExecuteInstruction(0xE0000000, 0x3014, &Next);
    SelfTestCheck(Status == EFI_UNSUPPORTED,
                  L"unsupported opcode -> EFI_UNSUPPORTED");

    // 16. Load/store round-trip through the memory callbacks
    PpcSetMemoryAccess(SelfTestReadByte, SelfTestWriteByte);
    PpcSetGprValue(1, 0x10000);
    PpcSetGprValue(10, 0x12345678);
    Status = PpcExecuteInstruction(0x91410000, 0x3018, &Next);   // stw r10,0(r1)
    SelfTestCheck(Status == EFI_SUCCESS, L"stw r10,0(r1)");

    Status = PpcExecuteInstruction(0x81610000, 0x301C, &Next);   // lwz r11,0(r1)
    SelfTestCheck(Status == EFI_SUCCESS && PpcGetGprValue(11) == 0x12345678 &&
                  g_SelfTestMem[0] == 0x12 && g_SelfTestMem[1] == 0x34 &&
                  g_SelfTestMem[2] == 0x56 && g_SelfTestMem[3] == 0x78,
                  L"lwz r11,0(r1) -> 0x12345678 (big-endian)");

    // -------- Floating-point core --------

    // 17. FP-unavailable: an FP instruction with MSR[FP] clear raises the
    //     FP-unavailable exception instead of executing.
    g_PpcContext.Msr = 0;
    g_PpcContext.ExceptionPending = 0;
    PpcSetGprValue(1, 0x10000);
    Status = PpcExecuteInstruction(0xC8410000, 0x4000, &Next);   // lfd f2,0(r1)
    SelfTestCheck(Status == EFI_SUCCESS &&
                  g_PpcContext.ExceptionPending == PPC_EXCEPTION_FP_UNAVAILABLE,
                  L"lfd with MSR[FP]=0 -> FP unavailable");
    g_PpcContext.ExceptionPending = 0;

    // 18. lfd f2,0(r1) loads the double 1.5 stored at guest 0x10000.
    g_PpcContext.Msr = PPC_MSR_FP;
    ZeroMem(g_SelfTestMem, sizeof(g_SelfTestMem));
    PpcWriteGuestByte(0x10000, 0x3F);
    PpcWriteGuestByte(0x10001, 0xF8);
    PpcWriteGuestByte(0x10002, 0x00);
    PpcWriteGuestByte(0x10003, 0x00);
    PpcWriteGuestByte(0x10004, 0x00);
    PpcWriteGuestByte(0x10005, 0x00);
    PpcWriteGuestByte(0x10006, 0x00);
    PpcWriteGuestByte(0x10007, 0x00);
    Status = PpcExecuteInstruction(0xC8410000, 0x4004, &Next);
    SelfTestCheck(Status == EFI_SUCCESS &&
                  PpcGetFprValue(2) == 0x3FF8000000000000ULL,
                  L"lfd f2,0(r1) -> FPR2 = 1.5");

    // 19. stfd f2,8(r1) writes the value back big-endian.
    Status = PpcExecuteInstruction(0xD8410008, 0x4008, &Next);   // stfd f2,8(r1)
    SelfTestCheck(Status == EFI_SUCCESS &&
                  g_SelfTestMem[8] == 0x3F && g_SelfTestMem[9] == 0xF8 &&
                  g_SelfTestMem[10] == 0x00 && g_SelfTestMem[11] == 0x00 &&
                  g_SelfTestMem[12] == 0x00 && g_SelfTestMem[13] == 0x00 &&
                  g_SelfTestMem[14] == 0x00 && g_SelfTestMem[15] == 0x00,
                  L"stfd f2,8(r1) -> memory holds 1.5");

    // 20. fadd f3,f2,f2 -> 3.0 (0x4008000000000000)
    Status = PpcExecuteInstruction(0xFC62102A, 0x400C, &Next);
    SelfTestCheck(Status == EFI_SUCCESS &&
                  PpcGetFprValue(3) == 0x4008000000000000ULL,
                  L"fadd f3,f2,f2 -> 3.0");

    // 21. fcmpu cr7,f2,f3 (1.5 < 3.0) -> CR7 = LT, FPSCR[FPCC] = FL
    Status = PpcExecuteInstruction(0xFF821800, 0x4010, &Next);
    SelfTestCheck(Status == EFI_SUCCESS && PpcGetCrField(7) == PPC_CR_LT &&
                  (PpcGetFpscrValue() & PPC_FPSCR_FPCC) == PPC_FPSCR_FL,
                  L"fcmpu cr7,f2,f3 (1.5<3.0) -> CR7=LT");

    // 22. fctiwz f4,f2 -> FPR4 high word 0xFFF80000, low word 1
    Status = PpcExecuteInstruction(0xFC80101E, 0x4014, &Next);
    SelfTestCheck(Status == EFI_SUCCESS &&
                  PpcGetFprValue(4) == ((0xFFF80000ULL << 32) | 1ULL),
                  L"fctiwz f4,f2 -> 1 in low word");

    // 23. fneg f6,f2 -> -1.5 (0xBFF8000000000000)
    Status = PpcExecuteInstruction(0xFCC01050, 0x4018, &Next);
    SelfTestCheck(Status == EFI_SUCCESS &&
                  PpcGetFprValue(6) == 0xBFF8000000000000ULL,
                  L"fneg f6,f2 -> -1.5");

    // 24. fabs f7,f6 -> 1.5
    Status = PpcExecuteInstruction(0xFCE03210, 0x401C, &Next);
    SelfTestCheck(Status == EFI_SUCCESS &&
                  PpcGetFprValue(7) == 0x3FF8000000000000ULL,
                  L"fabs f7,f6 -> 1.5");

    // 25. fmr f8,f2 -> 1.5
    Status = PpcExecuteInstruction(0xFD001090, 0x4020, &Next);
    SelfTestCheck(Status == EFI_SUCCESS &&
                  PpcGetFprValue(8) == 0x3FF8000000000000ULL,
                  L"fmr f8,f2 -> 1.5");

    // 26. mffs f5 -> FPR5 high word equals FPSCR
    Status = PpcExecuteInstruction(0xFCA0048E, 0x4024, &Next);
    SelfTestCheck(Status == EFI_SUCCESS &&
                  (PpcGetFprValue(5) >> 32) == PpcGetFpscrValue(),
                  L"mffs f5 -> FPR5 high word = FPSCR");

    // 27. lfs f9,16(r1) loads the single 1.0 (0x3F800000) -> FPR9 = 1.0 double
    PpcWriteGuestByte(0x10010, 0x3F);
    PpcWriteGuestByte(0x10011, 0x80);
    PpcWriteGuestByte(0x10012, 0x00);
    PpcWriteGuestByte(0x10013, 0x00);
    Status = PpcExecuteInstruction(0xC1210010, 0x4028, &Next);   // lfs f9,16(r1)
    SelfTestCheck(Status == EFI_SUCCESS &&
                  PpcGetFprValue(9) == 0x3FF0000000000000ULL,
                  L"lfs f9,16(r1) -> FPR9 = 1.0");

    // 28. stfs f9,24(r1) stores the single 1.0 big-endian.
    Status = PpcExecuteInstruction(0xD1210018, 0x402C, &Next);   // stfs f9,24(r1)
    SelfTestCheck(Status == EFI_SUCCESS &&
                  g_SelfTestMem[24] == 0x3F && g_SelfTestMem[25] == 0x80 &&
                  g_SelfTestMem[26] == 0x00 && g_SelfTestMem[27] == 0x00,
                  L"stfs f9,24(r1) -> memory holds single 1.0");

    // 29. FPSCR accessor round-trip
    PpcSetFpscrValue(PPC_FPSCR_RN_ZERO | PPC_FPSCR_ZX);
    SelfTestCheck(PpcGetFpscrValue() == (PPC_FPSCR_RN_ZERO | PPC_FPSCR_ZX),
                  L"PpcSetFpscrValue/PpcGetFpscrValue round-trip");

    // 30. FPSCR via the register-file API
    PpcSetRegisterValue(PPC_REG_FPSCR, PPC_FPSCR_VXZDZ | PPC_FPSCR_RN_PLUS);
    PpcGetRegisterValue(PPC_REG_FPSCR, &RegVal);
    SelfTestCheck(RegVal == (PPC_FPSCR_VXZDZ | PPC_FPSCR_RN_PLUS),
                  L"FPSCR via PpcSet/GetRegisterValue");

    // 31. fmul f10,f2,f2 -> 2.25 (A-form: multiplier rides in the FRC field)
    g_PpcContext.Fpscr = 0;
    Status = PpcExecuteInstruction(0xFD4200B2, 0x4030, &Next);   // fmul f10,f2,f2
    SelfTestCheck(Status == EFI_SUCCESS &&
                  PpcGetFprValue(10) == 0x4002000000000000ULL,
                  L"fmul f10,f2,f2 -> 2.25");

    // 32. fmadd f11,f2,f2,f9 -> 1.5*1.5 + 1.0 = 3.25
    Status = PpcExecuteInstruction(0xFD62127A, 0x4034, &Next);   // fmadd f11,f2,f2,f9
    SelfTestCheck(Status == EFI_SUCCESS &&
                  PpcGetFprValue(11) == 0x400A000000000000ULL,
                  L"fmadd f11,f2,f2,f9 -> 3.25");

    // 33. mtfsfi 7,2 sets FPSCR[RN] = 10 (round toward +infinity)
    g_PpcContext.Fpscr = 0;
    Status = PpcExecuteInstruction(0xFF84010C, 0x4038, &Next);   // mtfsfi 7,2
    SelfTestCheck(Status == EFI_SUCCESS &&
                  (PpcGetFpscrValue() & PPC_FPSCR_RN) == PPC_FPSCR_RN_PLUS,
                  L"mtfsfi 7,2 -> FPSCR[RN] = round toward +inf");

    PpcSetMemoryAccess(NULL, NULL);

    {
        // SCC FIFO + interrupt-controller device self-test (host-side, no
        // guest state), folded into the aggregate CPU self-test counters.
        UINTN SccPassed = 0;
        UINTN SccFailed = 0;
        PpcRunSccDeviceSelfTest(&SccPassed, &SccFailed);
        g_SelfTestPasses   += SccPassed;
        g_SelfTestFailures += SccFailed;
    }

    Print(L"--- Self-test complete: %d passed, %d failed ---\n",
          g_SelfTestPasses, g_SelfTestFailures);

    return (g_SelfTestFailures == 0) ? EFI_SUCCESS : EFI_LOAD_ERROR;
}

// ---------------------------------------------------------------------------
// Legacy placeholder functions (kept for API compatibility)
// ---------------------------------------------------------------------------

EFI_STATUS
EFIAPI
PpcTranslateInstruction (
    IN  UINT32  PpcInstruction,
    OUT UINT64* X86Instruction
    )
{
    if (X86Instruction == NULL) {
        return EFI_INVALID_PARAMETER;
    }

    // Placeholder: no dynamic x86-64 translation is performed yet. The
    // interpreter executes PowerPC instructions directly instead.
    *X86Instruction = PpcInstruction;
    return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
PpcExecuteTranslatedBlock (
    IN  UINT32* InstructionBlock,
    IN  UINTN   BlockSize
    )
{
    UINTN Executed = 0;

    if (InstructionBlock == NULL) {
        return EFI_INVALID_PARAMETER;
    }

    // Execute the block instruction-by-instruction through the interpreter.
    return PpcExecuteBlock(InstructionBlock, BlockSize / sizeof(UINT32), &Executed);
}

// Exception deliveries per vector bucket (see interpreter.h). Only the totals
// matter for the stall hunt: they answer "did the guest ever receive the vector
// it is waiting for" without a print per delivery.
UINT32 g_VecCount[4];

// Read a 32-bit big-endian word from guest memory through the interpreter's
// active memory path (unmapped addresses read as zero).
static UINT32
PpcReadGuestWord (
    IN UINT32 Address
    )
{
    return ((UINT32)PpcReadGuestByte(Address)     << 24) |
           ((UINT32)PpcReadGuestByte(Address + 1) << 16) |
           ((UINT32)PpcReadGuestByte(Address + 2) << 8)  |
           ((UINT32)PpcReadGuestByte(Address + 3));
}

EFI_STATUS
EFIAPI
PpcHandleException (
    IN UINT32 ExceptionType,
    IN UINT32 ExceptionAddress
    )
{
    // Real 32-bit PowerPC exception semantics: the address of the faulting
    // instruction goes to SRR0, the MSR at exception time is saved to SRR1,
    // interrupts are disabled, and execution vectors to the exception handler.
    static UINT32 VecTblDumped = 0;
    UINT32 Vector;
    switch (ExceptionType) {
        case PPC_EXCEPTION_INTERRUPT:   Vector = PPC_EXCEPTION_VECTOR_INTERRUPT;   break;
        case PPC_EXCEPTION_TRAP:        Vector = PPC_EXCEPTION_VECTOR_TRAP;        break;
        case PPC_EXCEPTION_SYSTEM_CALL: Vector = PPC_EXCEPTION_VECTOR_SYSTEM_CALL; break;
        case PPC_EXCEPTION_FP_UNAVAILABLE: Vector = PPC_EXCEPTION_VECTOR_FP_UNAVAILABLE; break;
        case PPC_EXCEPTION_PROGRAM:     Vector = PPC_EXCEPTION_VECTOR_PROGRAM;     break;
        case PPC_EXCEPTION_DECREMENTER: Vector = PPC_EXCEPTION_VECTOR_DECREMENTER; break;
        default:
            Print(L"Unhandled PowerPC exception type: %d\n", ExceptionType);
            return EFI_UNSUPPORTED;
    }

    // For `sc` the interpreter already saved SRR0 = EA(sc) + 4 (real hardware
    // semantics); do not overwrite it with the sc's own address, or the
    // handler's rfi returns into the sc again and the guest loops forever.
    if (ExceptionType != PPC_EXCEPTION_SYSTEM_CALL) {
        g_PpcContext.Srr0 = ExceptionAddress;
    }
    // Real hardware saves MSR to SRR1, then ORs in the exception-cause bits.
    // For a trap (`twi`/`tw`, raised as PPC_EXCEPTION_TRAP) the PowerPC
    // Program-exception cause is SRR1[14] = 0x00020000 (these are the "Trap
    // type" bits 0x00020000..0x00080000 for trap/privileged/FP). DingusPPC
    // mirrors this: SRR1 = (MSR & 0x0000FF73) | Exc_Cause::TRAP where
    // Exc_Cause::TRAP = 1 << (31-14) = 0x00020000 (ppcexceptions.cpp:116,
    // ppcemu.h:342). The NanoKernel's `twi r31,k` KCall dispatcher relies on
    // this: handler 0x40B14700 does `mtcrf 0xff, r11` (r11 = SRR1) then
    // `bne cr3, fault` -- cr3.EQ == SRR1 bit 17, which is exactly the Trap
    // cause bit. Without it SRR1 = MSR = 0x0000D032 has cr3.EQ clear and the
    // ROM routes a valid emulator KCall (index 0) to the fault/exception path
    // instead of KCallTbl[0] = 0x40B13BF8 (the DR-emulator entry).
    //
    // `sc` is the one exception whose SRR1 the interpreter has already decided
    // (case 17 in interpreter.c), and re-deriving it here as `MSR` would undo
    // the nested-`sc` EE carry that keeps the NK idle sell alive: inside the
    // decrementer handler MSR is 0x00001000 (EE clear) while the enclosing
    // handler's SRR1 is 0x00009002 (EE set), and the soft-fn stub's `rfi` at
    // 0xBE10 restores whatever SRR1 holds. So for SYSTEM_CALL leave SRR1 alone.
    if (ExceptionType != PPC_EXCEPTION_SYSTEM_CALL) {
        g_PpcContext.Srr1 = g_PpcContext.Msr;
        if (ExceptionType == PPC_EXCEPTION_TRAP) {
            g_PpcContext.Srr1 |= 0x00020000u;  // SRR1[14]: program-exception "trap" cause
        }
        if (ExceptionType == PPC_EXCEPTION_INTERRUPT) {
            g_PpcContext.Srr1 |= 0x00010000u;  // SRR1[15]: external-interrupt cause
        }
    }
    PpcRecordMsrWrite (ExceptionAddress, g_PpcContext.Msr,
                       g_PpcContext.Msr & ~(PPC_MSR_EE | PPC_MSR_RI), 3u);
    g_PpcContext.Msr &= ~(PPC_MSR_EE | PPC_MSR_RI);

    if (ExceptionType == PPC_EXCEPTION_TRAP &&
        ExceptionAddress == 0x40B6E8C4u &&
        (PpcReadGuestWord(ExceptionAddress) & 0xFFFFu) == 1u &&
        (UINT32)g_PpcContext.Lr == 0x40B6D81Cu &&
        (UINT32)g_PpcContext.Gpr[24] == 0x007FC31Eu) {
        Print(L"TRAP1 entry r24=0x%08x r3=0x%08x r4=0x%08x r5=0x%08x r29=0x%08x lr=0x%08x\n",
              (UINTN)g_PpcContext.Gpr[24], (UINTN)g_PpcContext.Gpr[3],
              (UINTN)g_PpcContext.Gpr[4], (UINTN)g_PpcContext.Gpr[5],
              (UINTN)g_PpcContext.Gpr[29], (UINTN)g_PpcContext.Lr);
        g_PpcContext.Pc = g_PpcContext.Lr;
        g_PpcContext.Srr0 = g_PpcContext.Lr;
        g_PpcContext.Msr = g_PpcContext.Srr1;
        return EFI_SUCCESS;
    }

    if (ExceptionType == PPC_EXCEPTION_TRAP &&
        ExceptionAddress == 0x40B6E8C8u &&
        (PpcReadGuestWord(ExceptionAddress) & 0xFFFFu) == 2u) {
        Print(L"TRAP2 entry r24=0x%08x r29=0x%08x lr=0x%08x\n",
              (UINTN)g_PpcContext.Gpr[24], (UINTN)g_PpcContext.Gpr[29],
              (UINTN)g_PpcContext.Lr);
        g_PpcContext.Pc = g_PpcContext.Lr;
        g_PpcContext.Srr0 = g_PpcContext.Lr;
        g_PpcContext.Msr = g_PpcContext.Srr1;
        return EFI_SUCCESS;
    }

    // Exception-entry tracer for the NK idle-sell deadlock. Prints the vector,
    // the resulting SRR0/SRR1 pair, and the MSR that just got masked. SRR0/SRR1
    // are plain context fields, not Spr[] slots (see the mfspr/mtspr cases),
    // so they must be sampled directly. Counted separately from the MSR-write
    // trace so its budget survives: the idle `sc` raises thousands of identical
    // 0xC00 entries per second.
    if (g_MsrTraceArmed && g_ExcTraceCount < 6) {
        g_ExcTraceCount++;
        Print(L"  EXC[%u] vect=0x%x SRR0=0x%08x SRR1=0x%08x Msr=0x%08x\n",
              (UINT32)g_ExcTraceCount, Vector, g_PpcContext.Srr0,
              g_PpcContext.Srr1, g_PpcContext.Msr);
    }

    // On real hardware the low-memory vector area (0x100..0xFFF) holds small
    // stubs installed by the firmware before the Mac OS ROM boots. Each stub
    // saves the interrupted r1 and LR to SPRG1/SPRG2, loads the vector table
    // base from SPRG3 (the NK's KDP VecTbl), and branches to the entry for its
    // vector. In this emulator there is no Open Firmware, so the low-memory
    // vector slots are filled by the NK area creation with guard data and are
    // never installed -- dispatch through the VecTbl ourselves instead.
    //
    // VecTbl layout (NanoKernel Defines.s): the entry for vector N is at
    // (SPRG3 + (N >> 8) * 4); Program(0x700) -> +0x1C, External(0x500) -> +0x14.
    {
        UINT32 VecTblBase = g_PpcContext.Spr[275];   // SPRG3
        UINT32 Handler;
        PpcC16EnterNkBank(Vector);
        Handler = (VecTblBase != 0) ? PpcReadGuestWord(VecTblBase + ((Vector >> 8) * 4)) : 0;

        if (VecTblBase == 0x0000A360u && Vector == 0x500u && Handler == 0u) {
            Handler = 0x40B14880u;
        }

        if (VecTblBase != 0 && Handler != 0 &&
            Handler != 0x68F168F1u && Handler != 0xFFFFFFFFu) {
            // Dump the NK's vector table once to see which vector handlers are
            // installed (0x500 external interrupt, 0x900 decrementer, etc.).
            if (VecTblDumped == 0 && VecTblBase == 0xA360) {
                UINT32 V;
                VecTblDumped = 1;
                Print(L"VECTBL @0x%x:", VecTblBase);
                for (V = 0x100; V <= 0xF00; V += 0x100) {
                    Print(L" %x=0x%x", V, PpcReadGuestWord(VecTblBase + ((V >> 8) * 4)));
                }
                Print(L"\n");
            }
            // Perform the vector stub's register effects before entering the
            // handler: save the interrupted context, then let the handler
            // re-read it through the SPRGs (NanoKernel Exceptions.s
            // LoadInterruptRegisters: SPRG0 = KDP, SPRG1 = interrupted r1,
            // SPRG2 = interrupted LR). r0 is deliberately NOT touched: the
            // system-call handler reads it for the syscall number (`cmpwi
            // r0,-3` at 0x40B14AC0) and stores it to [ECB+0x104] for the
            // dispatch table index.
            //
            // The NanoKernel's InterruptSave (reached from the vector handlers
            // 0x40B14700 -> bl 0x40B13D40) finishes with
            //   lwz r7,-0x10(r1); lwz r1,-0x4(r1); bclr
            // using r1 == KDP, i.e. [KDP-0x10] and [KDP-0x4] = [0x9FF0] and
            // [0x9FFC].
            //
            // Those two words are NOT scratch space the emulator may own.
            // Disassembly shows 0x40B1FBF0 builds an ordinary NK stack frame off
            // KDP:
            //   0x40B1FBF0  mfspr r9,0x110        ; r9 = KDP
            //   0x40B1FBF4  stw   r16,-0x40(r9)    ; [0x9FC0] = saved LR
            //   0x40B1FBF8  stmw  r25,-0x3c(r9)    ; [0x9FE4..0x9FFC] = r25..r31
            // so [0x9FFC] is the top word of that live frame (saved r31) and
            // [0x9FF0] sits inside it.
            //
            // Overwriting [KDP-0x4] on every vector delivery therefore destroys a
            // saved register of whatever NK function was interrupted. That single
            // clobber is the root cause of the whole "debugger frame" saga:
            //   - the exception-return epilogue at 0x40B28828 begins
            //     `lwz r1,-4(r1)` and reloads f0..f31 from 0x800(r1) and the GPRs
            //     from `lmw`, so a clobbered [r1-4] pops a bogus back-chain;
            //   - the bad back-chain made the frame pointer land at 0x77E0,
            //     inside the console output ring at 0x77D8/0x77DC, so
            //     [r1-4] then read the ring's own live counters;
            //   - restoring from that frame loaded ring values into r28..r31 and
            //     CTR, which is the `BDRIFT` signature (all four == 0x40B14A20),
            //     and sent `blr` to PC=0.
            //
            // Keep the interrupted context in emulator-side storage instead of
            // guest RAM. SPRG1/SPRG2 still carry interrupted r1/LR per the real
            // LoadInterruptRegisters contract, and r1 = KDP is what the NK
            // expects on entry.
            g_PpcContext.Spr[273] = g_PpcContext.Gpr[1];   // SPRG1 = user r1
            g_PpcContext.Spr[274] = g_PpcContext.Lr;       // SPRG2 = user LR
            g_PpcContext.Gpr[1]   = g_PpcContext.Spr[272]; // r1 = KDP (SPRG0)
            g_PpcContext.Pc       = Handler;
            // Per-vector delivery counters plus a rate-limited trace. The 16550
            // path here is an emulated UART with a polling THRE wait, so a
            // ~130-char line per interrupt costs far more wall-clock than the
            // guest instructions it reports: printing every delivery throttled
            // the guest to a few thousand instructions per second and hid
            // everything the counters would have shown. Show the first few of
            // each vector (so a new vector is never invisible), then every
            // 4096th, and let the counters carry the totals.
            g_VecCount[Vector >> 12]++;
            if (g_VecCount[Vector >> 12] <= 4 ||
                (g_VecCount[Vector >> 12] & 0xFFF) == 0) {
                Print(L"VECDISP[%u] vector=0x%x VecTbl=0x%x offset=0x%x "
                      L"handler=0x%x SPRG1=0x%x SPRG2=0x%x SRR0=0x%x "
                      L"SRR1=0x%x DEC=0x%x\n",
                      (UINT32)g_VecCount[Vector >> 12], Vector, VecTblBase,
                      ((Vector >> 8) * 4), Handler,
                      g_PpcContext.Spr[273], g_PpcContext.Spr[274],
                      g_PpcContext.Srr0, g_PpcContext.Srr1,
                      g_PpcContext.Spr[22]);
            }
        } else {
            // No usable vector table / handler: keep the hardware PC behaviour
            // and execute whatever sits at the vector slot.
            PpcC16ExitNkBank(Vector);
            g_PpcContext.Pc = Vector;
            Print(L"PowerPC exception %d at 0x%x: SRR0=0x%x SRR1=0x%x PC=0x%x "
                  L"(VecTbl=0x%x handler=0x%x)\n",
                  ExceptionType, ExceptionAddress, g_PpcContext.Srr0,
                  g_PpcContext.Srr1, g_PpcContext.Pc, VecTblBase, Handler);
        }
    }

    return EFI_SUCCESS;
}
