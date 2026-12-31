# SUBSYSTEM_CONTRACTS — Milestone exit criteria

Each contract is a one-slice boundary. A task may modify at most one subsystem and
must name one gate ID (`C0`..`C4`, or active sub-gate `C2A`/`C2B`) before editing.
Gate commands use `scripts/bringup-gate.ps1`; log assertions are authoritative.

## C0 — Bootloader staging and self-tests

**Preconditions**
- Build: `& "C:\Program Files\Git\bin\bash.exe" -lc 'cd /c/Users/clayc/Desktop/EFIMac && bash scripts/build-windows.sh 2>&1 | tail -8'`.
- OVMF under `$env:TEMP\opencode\ovmf\usr\share\OVMF\`; ESP writable; stage
  `%TEMP%\opencode\mac_disc\Mac_OS_9.2.2.iso`; remove `mac_disc\C__`.
- Run helper: `scripts/run-qemu-windows.ps1` with `-NoReboot -StallSeconds 0`.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C0 -Seconds 45 `
  -Require @('System ROM installed:','Boot state: ready=1','self-test complete') `
  -Forbid @('[FAIL]','GUEST STOP','budget stop')
```
Pass requires: `System file resolved`, `PASS System file data read back`,
`System ROM installed: 4194304 bytes`, `Boot state: ready=1`, all self-test
blocks with `0 failed`. No `[FAIL]`, `GUEST STOP`, or `budget stop`.

**Explicit Non-Goals**
- Guest OS boot, ROM execution correctness, Toolbox, graphics, full disk I/O.

## C1 — Nanokernel handoff

**Preconditions**
- C0 passes. Entry invariants from `STATE_LEDGER.md` VI-B1..VI-B4:
  `PC=r3=0x40B10000`, `r4=0`, `r5=0x20000`, `SPRG4=0x30000`, `MSR=0x1012`,
  `[0x30648]=0x40B6E8C0`.
- Selector-2 trap slot `0x40B6E8C8` must still use the return-to-LR bypass with
  `MSR=Srr1` (VI-N0..VI-N4).

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C1 -Seconds 45 `
  -Require @('Hello from the replacement multitasking NanoKernel','Nanokernel replace','TRAP2 entry') `
  -Forbid @('CPU MALFUNCT','GUEST STOP','budget stop')
```
Pass requires: NK banner, `Nanokernel replace`, at least one `TRAP2 entry`, and
no `MALFUNCT`/crash. External SRR1 cause bit `0x00010000`; trap cause
`0x00020000` (trace assertion when diagnostics are enabled).

**Explicit Non-Goals**
- Full task dispatch model, PMDT completion, desktop, graphics, real KCall 2.

## C2 — 68K park / dispatch / debugger unlock

**Preconditions**
- C1 passes. `AUTORESUME` cap 3 and `PARKWAKE` cap 8 active (VI-S1, VI-X0).
- SCC stub contract VI-S0 holds: `0x20002` bit0=Rx-ready, bit2=Tx-empty;
  `0x20006`/`0x20008` share one FIFO.
- 68K park word `0x408047AE = 0x60FE` remains the known park; do not NOP it.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C2 -Seconds 45 `
  -Require @('DSPDUMP[1]','Nanokernel replace','AUTORESUME[1]','VECDISP[3]') `
  -Forbid @('CPU MALFUNCT','GUEST STOP','budget stop')
```
Pass requires: one `DSPDUMP[1]`, `Nanokernel replace`, `AUTORESUME[1]`, and
external handler `0x40B14880` reached (`VECDISP[3]` or equivalent). A complete
`BGATE-DSP v1` and `BGATE-SCC v1` dump must be present before declaring the
dispatch model understood.

**Explicit Non-Goals**
- Ready-queue implementation, second full PMDT pass, `Priming`, Finder output.

### C2A — Current read-only map/contract lock — LOCKED 2026-11-23

**Preconditions**
- No code edits. Read-only RE of `0x40B148E0`, `0x40B1490C`, `dsp[9]=0x6D00`,
  `stk[0]=0xA000`, and `Session_28_Transcript.md` §12.
- No QEMU run longer than 45 s was used; the cold boot had not reached
  `DSPDUMP[1]` by 45 s, so the lock is based on static ROM disassembly plus the
  existing live dump.

**Locked dispatch invariant**
- `r23 = SPRG0 = KDP = 0x0000A000`.
- Index selection at `0x40B148F8`: `r20 = (r8==0 ? r3 : [KDP-0x238]) << 2`.
  The live dump has `r8!=0`, `[KDP-0x238]=9`, `r20=0x24`; `r3=0` is expected.
- Table base: `r22=[KDP-0x338]=0x000081C0`, `dsp=[r22+0x3C]`, `stk=[r22+0x40]`.
- Guards: `[r22+0x38] != 0`; `r20 < ([r22+0x44]<<2)`.
- Resume: `ent=dsp[r20]`, `SRR0=[ent+0]`, `r2=[ent+4]`,
  `r1=stk[[KDP-0x116]<<2]`, `r3=[KDP-0x116]`,
  `SRR1=[KDP-0x10]|0x8000`.
- Live index-9 snapshot: `dsp[9]=0x00006D00`, `ent+0=0x40B11A90`, `stk[9]=0`.
- `rfi` site is `0x40B14A04` for `r8!=0`, `0x40B14A1C` for `r8==0`.
- `0xB000+I*0x20` is DR emulator gd/PC-relative data, not the NK ready queue.

**Postconditions / Pass-Fail Gate**
- H-D1, H-D2, H-D3 are RESOLVED in `STATE_LEDGER.md` with regression checks.
- C2B below contains the exact index register, table base, and expected `SRR0`.

**Explicit Non-Goals**
- Implementing the bypass/model, changing AUTORESUME/PARKWAKE caps, new probes.

### C2B — Scoped implementation gate (LOCKED)

**Status:** PASS. Final clean-build 240 s gate observed `Nanokernel replace` at
t+24s, `DSPDUMP[1]` at t+72s, `Priming the system free list` at t+95s, with no
forbidden markers. Locked change retains the guest-store `PUTS` probe and its
priming-entry reset; resolved trace instrumentation was removed.

**Preconditions**
- C2A is LOCKED. Modify exactly one of: dispatcher table seed for index `9`,
  resume PC selection at `0x40B149B0..0x40B149BC`, or SCC-ready shim. One
  hypothesis only (`H-C1`..`H-C9`, or `H-C36` after its `STATE_LEDGER.md` entry).
- For `H-C36`, the single scoped change was the SCC control register-pointer/RR1
  model in `src\cpu\interpreter.c`; it was falsified and reverted.
- For `H-C37`, the single scoped change was a bounded `SCCDATA` probe in the
  `0x20006/0x20008` data-read branch; it resolved the consumer and was reverted.
- For `H-C38`, the single scoped change was a bounded `POSTPRINT` PC trace in
  `src\cpu\interpreter.c`; it resolved the non-returning helper and is retained
  only as the H-C39 verification probe.
- For `H-C39`, the scoped SCC control-pointer/RR1 model was falsified and fully
  reverted; `POSTPRINT` remained identical.
- For `H-C40`, the bounded `HELPER` PC trace showed early calls returning
  normally but exhausted its cap before the failing menu-print call.
- For `H-C41`, the gated `HELPER` trace localized the stall to the nested
  `bl 0x40B272E0` at menu-helper PC `0x40B265C4`.
- For `H-C42`, the extended trace falsified the lock hypothesis and identified
  recursive debugger entry through the zero `-0xaf0(r1)` reentrancy flag.
- For `H-C43`, seeding `[r1-0xAF0]` was falsified: that word is the
  `0x40B12700` lock, not a separate flag; fully reverted.
- For `H-C44`, the bounded write watch showed the expected acquire/release
  writers only, but filled its cap before the failing menu call.
- For `H-C45`, the armed trace proved `reent=0`, `cr1eq=1` at `0x40B265BC`.
- For `H-C46`, clearing CR1 EQ at `0x40B265BC` made the menu print helper return
  to `0x40B27574` but the cap-8 fix exhausted and recursion resumed.
- For `H-C47`, cap 256 let execution reach parser entry `0x40B2758C`, but the
  path loops with the SCC FIFO unchanged.
- For `H-C48`, the parser-caller data-read probe showed zero data reads, so
  `GetChar` exits before touching the data register.
- For `H-C49`, zero status polls proved `GetChar` exits on `r28==0` at
  `0x40B268A8` before touching the SCC stub.
- For `H-C50`, the LR-gated base restore never fired and is reverted.
- For `H-C51`, the base slot is valid (`0x9700=0x20000`); the earlier zero-base
  inference was wrong because LR changes at `0x40B268C8` before polling.
- For `H-C52`, parser GetChar consumes both `g` and CR but no command dispatch
  follows; the post-read parser path needs tracing.
- For `H-C53`, the expanded trace filled before input consumption and was
  inconclusive.
- For `H-C54`, CR-armed selected-PC tracing still missed the GetChar return path.
- For `H-C55`, the CR return path re-enters the debugger because it uses LR
  `0x40B268C8`, which H-C46 did not cover.
- For `H-C56`, parser dispatch is reached but the command buffer stays zeroed.
- For `H-C57`, the broad write watch filled before the parser stores.
- For `H-C58`, parser stores CR then NUL but never the typed character.
- For `H-C59`, CR0 EQ is incorrectly clear at the CR branch.
- For `H-C61`, compare and CR are correct; the missing `g` store needs tracing.
- For `H-C62`, the parser's own GetChar never received `0x67`, only CR.
- For `H-C63`, parser feeds reach the SCC data read but not the command buffer.
- For `H-C64`, the guest command line is empty at dispatch despite SCC reads.
- For `H-C65`, the buffer now contains `g\0` but no resume follows.
- For `H-C66`, the handler returns the nonzero command char `0x67`.
- For `H-C67`, the `g` handler is reached but does not emit `Resuming at`.
- For `H-C68`, the resume/print path calls the shared helper with new LRs.
- For `H-C69`, the extension was ineffective and reverted.
- For `H-C70`, printf at `0x40B27A4C` never returns.
- For `H-C71`, no shared-helper recursion occurs in the printf path.
- For `H-C72`, early hex-print callers filled the trace cap.
- For `H-C73`, the resume LR arms the hex-print trace correctly.
- For `H-C74`, the resume helper returns to the menu loop instead of `0x40B27A50`.
- For `H-C75`, the epilogue recursion uses LR `0x40B26848`.
- For `H-C76`, the resume path completes but resumes into the debugger helper.
- For `H-C77`, saved SRR0 is `0x40B11A90` while the resume slot is corrupted.
- For `H-C78`, the resume slot is repaired but a nested debugger entry loops.
- For `H-C79`, skipping the nested debugger entry zeroed context and caused GUEST STOP.
- For `H-C80`, LR `0x40B27A94` does not reach the shared epilogue.
- For `H-C81`, the nested entry saves context then diverts into the menu.
- For `H-C82`, direct return still loses kernel context and is reverted.
- For `H-C83`, the resume frame at `r1` is not the frame used; restore
  dereferences `[r1-4]`.
- For `H-C84`, the dereferenced restore frame is the same zeroed frame.
- For `H-C85`, `LR==0x40B27578` is not a debugger entry.
- For `H-C86`, `0x40B272E0` is debugger-internal, not the kernel save entry.
- For `H-C87`, early SPRG1 frames are zeroed and the cap hides kernel entry.
- For `H-C88`, kernel entry context is valid but later clobbered.
- For `H-C89`, the restore frame is repaired but the resume tail still loops.
- For `H-C90`, memory-slot repair is insufficient; the guest tail rewrites it.
- For `H-C91`, direct branch fails on unrepaired segment-register state.
- For `H-C92`, SR restore is insufficient; MSR IR/DR re-enable breaks fetch.
- For `H-C93`, MSR masking does not repair the fetch.
- For `H-C94`, the suspect ROM word is already wrong at fetch time.
- For `H-C95`, a guest store at `0x40B11AB4` corrupts executable ROM.
- For `H-C96`, ROM write protection stops the fatal opcode corruption.
- For `H-C97`, the resumed kernel path exits the debugger cleanly.
- For `H-C98`, the resumed kernel loops in the copy loop.
- For `H-C99`, the resumed kernel exits the copy loop and reaches the
  `NKCreateAddressSpaceSub` debugger-log call.
- For `H-C100`, late kernel debugger calls are distinguishable by LR.
- For `H-C101`, resumes return to the latest kernel debugger caller.
- For `H-C102`, the first debugger stop is the priming log call.
- For `H-C103`, the first resume reaches the priming log caller.
- For `H-C104`, the priming string is readable.
- For `H-C105`, the initial print loop runs but reads wrong byte values.
- For `H-C106`, the load instruction and source byte are correct.
- For `H-C107`, the load trace filled before the priming print.
- For `H-C108`, the priming byte load is correct; `r29` is clobbered by the
  guest string-append helper.
- For `H-C109`, the guest store is sampled, but the probe cap fills early.
- For `H-C110`, the guest-emitted priming string is captured; C2B 120 s and
  240 s gates PASS.
- For `H-C111`, the single scoped change removes resolved trace instrumentation;
  all other subsystems unchanged.
- No changes to `AUTORESUME`, ROM patch set, or 68K engine in the same task.
  For H-C11 only, the scoped change is the `ParkWakeCount` ceiling in
  `src\cpu\interpreter.c`; no other `PARKWAKE` behavior may change.
- Expected locked snapshot: `r20=0x24`, `r22=0x000081C0`, `dsp=0x00006C00`,
  `ent=dsp[9]=0x00006D00`, expected `SRR0=[ent+0]=0x40B11A90`.
- Any bypass must either preserve that `SRR0` and repair the surrounding task
  state, or replace it with a named continuation recorded in `STATE_LEDGER.md`.
  Do not hard-code a different PC without an invariant.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C2B -Seconds 240 `
  -StopPattern @('Priming the system free list') `
  -Require @('DSPDUMP[1]','Nanokernel replace','Priming the system free list') `
  -Forbid @('CPU MALFUNCT','GUEST STOP','budget stop','NULLBRANCH[0]: 1')
```
Pass requires `Priming the system free list` observed at least once, no
`MALFUNCT`, no `GUEST STOP`, no `NULLBRANCH[0]: 1`. The 45 s and 120 s budgets
are insufficient: baseline first reaches `DSPDUMP[1]` at 86-103 s, and the
post-resume init path advances slowly after that. This is a targeted validation
of the H-C9 budget hypothesis with a stop on the target marker, not a blind soak.

**Explicit Non-Goals**
- Full desktop, graphics, broad diagnostic cleanup, multi-minute blind soaks.

## C3 — Toolbox / Glue vertical slice

**Active hypothesis:** none (`H-C132` RESOLVED). `H-C132` set CR bit 9 at
`0x40B123A4` only after a kernel-target resume repair, taking
`beq cr5,0x40B1255C` and producing 3 `Converting PMDTs to areas` records
(2 after `Priming`) plus 5 `CreateArea` records in the named C3 240 s gate,
with no unclassified `UNBOUNDCALL`. Bounded diagnostics were removed after
PASS; remaining state corrections are the PMDT counter mask at `0x40B12244`
and CR5 EQ repair at `0x40B123A4`. Final diagnostic-free build re-verified C3
(4 PMDT records, 3 after `Priming`; no forbidden markers) and the C2B locked
regression (`t+160s Priming`). Post-C4 H-C140 regressions re-verified C3
(`records 7042`) and C2B (`records 6226`) with no forbidden markers.

**Preconditions**
- C2 or C2B passes; dispatcher/stack table semantics locked in `STATE_LEDGER.md`.
- At least one Toolbox/Glue import boundary identified from `UNBOUNDCALL <name>`
  or LINE-A/LINE-F stub traces.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C3 -Seconds 240 `
  -Require @('Priming the system free list','Converting PMDTs to areas','CreateArea') `
  -Forbid @('GUEST STOP','CPU MALFUNCT','budget stop','UNBOUNDCALL <unhandled>')
```
Pass requires the guest-emitted `Converting PMDTs to areas` marker at least
twice (counted from the log after the gate), at least one `CreateArea`, and no
unclassified `UNBOUNDCALL`. Every remaining `UNBOUNDCALL` must be entered in
`STATE_LEDGER.md` as a stub or a tracked contract.

**Explicit Non-Goals**
- Final Finder UI, audio, network, full Toolbox coverage.

## C4 — First sign-of-life output

**Status:** PASS via `H-C140` (immediate post-store blit). `H-C139` proved a
real guest PPC stub can write `0x18000000` (`FBWRITE[0..3]`), and `H-C140`
added an immediate blit after restoring guest state. The named C4 240 s gate
passed with all required markers and no forbidden markers. A 480 s
post-gate validation also passed (`records 7106`, same markers, no forbidden
markers). Active hypothesis: none. This is a bounded guest-executed framebuffer
store, not QD rendering; QD-driven drawing remains a separate future contract.

**Preconditions**
- C3 passes. Graphics/serial output path initialized; no known fatal markers.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C4 -Seconds 240 `
  -Require @('Priming the system free list','NatQdInstallScreen','PpcGraphicsBlitToDisplay','FBWRITE[0]') `
  -Forbid @('[FAIL]','GUEST STOP','budget stop')
```
Pass requires real post-`Priming` `NatQdInstallScreen`,
`PpcGraphicsBlitToDisplay`, and `FBWRITE[0]` evidence and stable serial output
through the gate. Wall-clock validation beyond 240 s is allowed only after this
gate passes.

**Explicit Non-Goals**
- Full Mac OS feature completeness, every Finder window, sound, or network.

## C5 — QD-driven drawing

**Status:** C5 CONTRACT PASS at H-C174 (final official 240 s gate). C4 is locked by H-C140 plus a 480 s validation, but its
framebuffer writes come from the bounded guest PPC stub at `0x0000FC00`.
H-C141 falsified probe un-gating alone: with the stub disabled, no QD render
probe, framebuffer write, or blit appeared. H-C142 traced the post-screen
`Pc24` windows and found no PATH2/native-handoff offer; H-C143 showed low
`r24` values are transient inside `PpcExecuteInstruction`; H-C144 latched
handoff and completed PEF loading but still produced no QD output. H-C145 was
inconclusive and reverted after two runs failed before handoff; C4 was
revalidated after the revert. H-C146 reproduced the isolated H-C144 latch and
PEF load deterministically, but QD output is still absent. H-C147 dumped a
post-handoff fork-window exit but its ring data was unreliable. H-C148 seeded
LR to `0x40BA7680` and reached program-fragment main without the debugger
poll loop, but still produced no QD output. H-C149 dumped the native-main
entry; H-C150 decoded the `0x0055EAEC..0x0055EB04` list walk and confirmed it
terminates through TOC `-0x210` (`0x4090A638`). H-C151 Phase A mapped that
thunk's first `CallUniversalProc` to zero UPP `[0x58C]` and identified
`0x4080D99C` as the flat-ROM 68K routine for that vector. H-C151 falsified
installing it during `PpcInstallLowMemory`; H-C152 moved the write into the
low-PC handoff block, made that CUP nonzero, and produced real guest/CUP68K
framebuffer writes plus one blit with `C4FBSTUB[0]` absent, but no QDRENDER
probe and no full-C5 pass. User decision: keep the strict `QDRENDER` gate.
H-C153 confirmed `[0xFB8]` is still zero at the second CUP and mapped the flat-ROM
thunks that consume it. H-C154 falsified the observed-spin candidate `0x4085DE20`; the corrected mapping
is low global `0xFB8 -> ABB8 -> flat-ROM trap-table routine 0x40800DB8`. Active
H-C155B and H-C156 reached seeded UPPs but produced no QDRENDER; speculative
`[0xFB8]`/`[0x11F8]` writes are being reverted to the H-C152 state. Active
H-C157B/C found all three QD probe PCs zero in the native-memory view both at handoff
and at the first CUP hook. User chose the PC-domain path. H-C158B found the QD PCs zero in the `CpuRead32` fetch domain too. H-C158C found zero executed PCs below `0x00040000`. H-C158D found zero PPC PCs in the program-fragment range either. H-C171 PASS: targeted and official 240 s C5 gates emitted `QDRENDER`,
`FBWRITE[0]`, and `PpcGraphicsBlitToDisplay` with no forbidden markers. H-C172
cleanup removed timing-visible `QDBRANCH`/`QDSTEER` prints and lost `QDRENDER`; active
H-C173 restores those two prints while keeping `QDCODE`/`LOWPCHIST`/`QDDISP` removed,
then revalidates the official C5 gate. H-C173 still failed: `QDBRANCH` fired with
`flag=1` and the expected rect, but `QDRENDER` stayed absent. Active H-C174 restores
`LOWPCHIST` to test whether low-PC trace timing is required between branch setup and
`0x1F640`. H-C174 PASS: targeted 195 s gate emitted `QDRENDER`, `FBWRITE[0]`, and
`PpcGraphicsBlitToDisplay` with no forbidden markers; `LOWPCHIST` is timing-critical
and must stay. Official 240 s H-C174 gate also PASS: `Priming` t+161 s,
`NatQdInstallScreen` t+162 s, `FBWRITE[0]`/`QDRENDER` t+174 s,
`PpcGraphicsBlitToDisplay` t+179 s, no forbidden markers. C5 is closed on that
build. The C5 postcondition remains: a post-C4
boot emits `QDRENDER` and `FBWRITE[0]` with `C4FBSTUB[0]` absent, then
`PpcGraphicsBlitToDisplay`.

**Preconditions**
- C4 gate and 480 s validation pass; C3/C2B regressions pass.
- The virtual QD screen remains installed at `0x18000000`.
- The C4 synthetic store is disabled or made ineligible before the C5 gate.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C5 -Seconds 240 `
  -Require @('Priming the system free list','NatQdInstallScreen','QDRENDER','FBWRITE[0]','PpcGraphicsBlitToDisplay') `
  -Forbid @('[FAIL]','GUEST STOP','budget stop','C4FBSTUB[0]')
```
Pass requires at least one QD render probe hit, a framebuffer write while the
C4 stub is absent, and a GOP blit, with no forbidden markers. Wall-clock
validation beyond 240 s is allowed only after this gate passes.

**Explicit Non-Goals**
- Full desktop/Finder completion, sound, network, and general Toolbox coverage.
- Treating guest-executed synthetic stores as QD rendering.

## C6 — Escape post-render low-code loop

**Status:** CLOSED. H-C198 found the root correction: the BA28 pre-execute
hook now sets `r3=0x00001000`, honoring the skipped `li r3,0x1000`, which stops
the runaway descriptor loop after two bounded repairs. H-C199 updated the gate
to require `C6NULLFIX[1]` instead of the obsolete runaway-loop marker
`C6NULLFIX[2]`. The official 240 s C6 gate PASSes with all C5/C6 markers and no
forbidden markers. Desktop/Finder completion remains a later contract. Phase A/closure is
recorded in `STATE_LEDGER.md` (`VI-C6-1..VI-C6-17`). Cap widening is prohibited.

**Preconditions**
- C5 official 240 s gate PASS on the same source baseline.
- `LOWPCHIST`, `QDSTEER`, `QDBRANCH`, and `QDRENDER` probes remain intact.
- BA28 interception is gated on post-render state so the C5 path is unchanged.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C6 -Seconds 240 `
  -Require @('QDRENDER','FBWRITE[0]','PpcGraphicsBlitToDisplay','C6PROGRESS','C6NULLFIX[1]','C6AFTERNULL','C6BCLR','C6STACKDESC') `
  -Forbid @('[FAIL]','GUEST STOP','budget stop','C4FBSTUB[0]')
```
Pass requires the guest to emit `C6PROGRESS` at `0x0001EC18` after C5 markers,
reach the post-C6 progress boundaries, and finish the official 240 s budget with
no forbidden markers. A targeted 195 s PASS is not sufficient for closure.

**Explicit Non-Goals**
- Full Finder/desktop UI, sound, network, and general Toolbox coverage.
- Removing or reordering the timing-critical `LOWPCHIST` probe.

## C7 — Complete the post-C6 low-code shift loop

**Status:** CLOSED. H-C200 confirmed that the low-code shift loop reaches its
`0x00038980` epilogue at t+217s in the official 240 s gate with no fatal
markers. The probe exposed a zero caller LR at `0x00038998`; H-C201 moves that
remaining defect to C8. Phase A/closure is recorded in `STATE_LEDGER.md`
(`VI-C7-1..VI-C7-7`).

**Preconditions**
- C6 official 240 s gate PASS on commit `c5a281f` baseline.
- No changes to C5/C6 guest hooks other than the one-shot C7 probe.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C7 -Seconds 240 `
  -Require @('QDRENDER','FBWRITE[0]','PpcGraphicsBlitToDisplay','C6PROGRESS','C7EPI') `
  -Forbid @('[FAIL]','GUEST STOP','budget stop','C4FBSTUB[0]')
```
Pass requires the guest to reach the `0x00038980` epilogue after C6 progress
with no forbidden markers. If `C7EPI` is absent, H-C200 is FALSIFIED and the
next hypothesis must be based on the recorded loop counters, not cap widening.

**Explicit Non-Goals**
- Full Finder/desktop UI.
- Changing the C6 BA28 root fix or removing C5/C6 diagnostics.

## C8 — Restore the low-code caller LR

**Status:** CLOSED. H-C208 restored the fork-tail LR to the NATIVE-TERMINAL
hub `0x40BA7680`; official C8 240 s gate PASS with `C8RET`/`C8HUB` and no
forbidden markers, and C6 regression also PASS. The second hub arrival with
`pending=0` is now C9. Phase A is recorded in `STATE_LEDGER.md`
(`VI-C7-1..VI-C7-7`, `VI-C8-1..VI-C8-9`, H-C201..H-C208).

**Preconditions**
- C6 and C7 official 240 s gates PASS.
- C7 `C7EPI` probe remains read-only.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C8 -Seconds 240 `
  -Require @('QDRENDER','FBWRITE[0]','PpcGraphicsBlitToDisplay','C6PROGRESS','C7EPI','C8LRCAND','C8RET','C8HUB') `
  -Forbid @('[FAIL]','GUEST STOP','budget stop','C4FBSTUB[0]')
```
Pass requires `C7EPI`/`C8LRCAND` to report the epilogue state, `C8RET` to prove
the outer LR `0x0001B8A0`, and `C8HUB` to prove the fork tail reached the
NATIVE-TERMINAL hub `0x40BA7680`, with no forbidden markers.

**Explicit Non-Goals**
- Full Finder/desktop UI.
- Restoring an unverified LR value or widening C6 repair caps.

## C9 - Continue past the second hub arrival

**Status:** CLOSED/baseline (H-C454). H-C452 restored clobbered `r30` at `0x55EC90`; H-C453 moved C9LRFIX/C9EPIFIX return to `0x00100010` (not a real post-main continuation, but no longer self-reenters `0x55EAB0`); H-C454 disabled the C9DLGFIX mutation that wrote bogus `Dlg=0x73636176` ("scav") into `[r2+0x38]`. 300s gate PASS: main stays alive in the real `0x55ECA0..0x55ECD4` WaitNextEvent loop with no `C9DLG2/P2AT100000/GUEST STOP/NATIVE-TERMINAL RE-ENTRY`. Post-loop activity is only null-event ticks (`WaitNextEvent` + `CallUniversalProc`) with no desktop/Finder markers.

**Evidence (selected):** C6/C7/C8 regressions PASS after H-C234. H-C332-H-C338 resolved the H-C334 TextFace/TVec descriptor frontier (stall moved past `bctr -> 0` but descriptor semantics unresolved). H-C445/H-C448/H-C449 carried native-handoff past `0x10000` into dialog/UPP code. H-C450/H-C451/H-C452/H-C453/H-C454 closed the `0x55EAB0` premature-exit/loop frontier. Phase A evidence in `STATE_LEDGER.md` (`VI-C9-1..VI-C9-152`, H-C209..H-C454).

**Postconditions / Pass-Fail Gate (baseline)**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C9 -Seconds 300 `
  -Require @('C9LRFIX[0]','C9EC90FIX[0]','C9GETEV[0]','C9WNH[0]') `
  -Forbid @('[FAIL]','GUEST STOP','budget stop','NATIVE-TERMINAL RE-ENTRY','C9DLGFIX')
```
Pass means `0x55EAB0` remains in the WNE loop (alive baseline), not desktop success.

**Explicit Non-Goals**
- Claiming desktop/Finder reached.
- Treating `0x00100010` as the real post-main continuation (it is a diag stub loop).

## C10 - Identify WNE-loop CallUniversalProc dispatches / first real UI draw

**Status:** CLOSED/baseline (H-C460). H-C455 identified the repeated ~19/tick CUP as the same `WaitNextEvent` UPP stub. H-C456 injected one synthetic `updateEvt` (what=6, msg=`0x00B00068`) after GetNewDialog; it dispatched into `0x55D838` and returned. H-C457-H-C460 made the minimal QD path host-reachable (GetPort/SetPort/FrameRect/FillRgn/GetPattern/NewRgn/DisposeRgn/RectRgn/SetRectRgn/UnionRgn/DiffRgn; resource/memory managers left on guest path to avoid H-C457 boot regression) and fixed `UnionRgn` dst=R5 + `RectRgn` rect-ptr semantics. 300s C10 gate PASS: `C10UPDINJ/E/X/QDPIX` fire once, `0x55D838` draws `FrameRect`+`FillRgn` (t=-1,l=87,b=150,r=416, 49679px bbox) and returns to WNE null loop (16 C9GETEV/16 C9EVLOOP/8 C9WNH, no new draws/errors). GUI confirmed (`run-qemu-gui.ps1`): 329x151 rect visible on real display over GOP test pattern; pixel format was `0xFF000000` (red, wrong for `0xRRGGBB00`) and is fixed to `0x00000000` (black). `C10UPDINJ` remains temporary C10 baseline.

**Evidence (selected):** `STATE_LEDGER.md` H-C455..H-C460; `bringup_gate_C10.log` (full 300s PASS); visual GUI confirmation by user.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C10 -Seconds 300 `
  -Require @('C10UPDINJ[0]','C10D838E[0]','C10QDPIX[0]','C10D838X[0]') `
  -Forbid @('[FAIL]','GUEST STOP','budget stop','NATIVE-TERMINAL RE-ENTRY')
```
Pass means injected updateEvt reaches 0x55D838 draw path and returns to WNE; not desktop/Finder success.

**Explicit Non-Goals**
- No natural updateEvt source proven (injection is temporary baseline).
- No real FillRgn pattern/region subtraction; no BeginUpdate/EndUpdate/UpdateDialog semantics.

## C11 - Real event path for splash/dialog dispatch

**Status:** CLOSED (H-C464).

**Observed (H-C462/H-C463/H-C464):** Host FIFO in `WaitNextEvent` seeds `updateEvt`+`mouseDown` (v=10,h=100) for GetNewDialog `0xB00068`. H-C462: mouseDown reached `FindWindow` (`inContent(3)`, win `0xB00068`, lr `0x55E8C4`) but no dismiss. H-C463: forcing `inGoAway(6)` + `TrackGoAway` ret=1 stored exit flag (`[r2-24]=[r2+56]=0x798044 := 1`) and reached `0x55E570` (`lr=0x55ECE8`). H-C464: `0x55EFDC`=`InterfaceLib!ExitToShell` (TOC `r2-0x11C`, idx 82, NOERR stub) and `0x55EFC4`=`InterfaceLib!ReleaseResource` (TOC `r2-0x198`, idx 51) confirmed from PEF loader layout (`0x55CB40`/sysdump). Bounded gate stopped on `P2AT100000` after `C11EXIT570[0]`: `0x55E570` returned to `0x55EAB0` tail, then to `0x00100010` stub (`prev=0x0055ECF8`, `LR=0x00100010`) and into known `00100010`/`0x1008C4` native-terminal dead end (no Finder/System handoff).

**Hypothesis (H-C462):** replacing the one-shot injection with a tiny host FIFO drained by `WaitNextEvent` (seeded with updateEvt + mouseDown inside dialog rect) and binding the missing hit-test imports will move 0x55E6D8 past update-only flow into mouseDown dispatch, revealing the next missing object/import or transition.

**Postconditions / Pass-Fail Gate (H-C464 evidence)**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C11 -Seconds 300 `
  -StopPattern @('P2AT100000') `
  -Require @('C11EXIT570[0]') `
  -Forbid @('[FAIL]','GUEST STOP','budget stop','NATIVE-TERMINAL RE-ENTRY')
```
Pass means seeded go-away path reached real exit handler; it does NOT mean desktop/Finder handoff (post-exit lands in `0x00100010` dead end).

**Explicit Non-Goals**
- No natural updateEvt/mouseDown source proven (FIFO seed + forced inGoAway are temporary probes).
- No ExitToShell process-manager handoff (ExitToShell was NOERR; C12 observes boundary).

## C12 - ExitToShell boundary / Finder handoff probe

**Status:** CLOSED/baseline (H-C468; C12 baseline closed at H-C466, H-C467 diagnostic complete).

**Observed:** C11 closes by reaching `InterfaceLib!ExitToShell` (`0x55EFDC`, idx 82) / `ReleaseResource` then returning to `0x00100010` dead end (no Finder/System handoff). H-C465 added a host-preferred `ExitToShell` handler; the 190 s bounded C12 gate confirmed `C12EXITSHELL[2] dlg=0x00B00068 lr=0x0055E608` after `C11EXIT570[0]`, but `files=0` because `PpcLoadSystemFiles()` is only called after `PpcRunGuest()` in `src/main.c`. Static check: `PPC_SYSTEM_AREA_GUEST_BASE=0x20000000` + 16 MB does not overlap boot RAM `0..0x00FFFFFF`, ROM `0x40800000..0x40BFFFFF`/`0xFFF00000..0xFFFFFFFF`, NK/OS runtime `0x68000000..0x6FFFFFFF`, or host stubs `0x00A00200/0x00A01000`.

**Hypothesis (H-C466):** invoking `PpcLocateSystemFolder()` + `PpcLoadSystemFiles()` before `PpcRunGuest()` will populate `g_BootContext.SystemFiles[]` before the C12 boundary, so the post-dialog `C12EXITSHELL` sees `files>0`, a nonzero staged Finder address/size, and `joy=1` iff the data fork starts with `Joy!peff`. No launch/PEF handoff is attempted.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C12 -Seconds 300 `
  -StopPattern @('P2AT100000') `
  -Require @('C11EXIT570[0]','C12EXITSHELL[0]') `
  -Forbid @('[FAIL]','GUEST STOP','budget stop')
```
Pass means ExitToShell boundary was observed after pre-guest Finder staging; inspect the `C12EXITSHELL` line after `C11EXIT570[0]` for `files`, Finder addr/size, and `Joy!peff`. Not Finder launch.

**H-C467 diagnostic:** one-shot PEF inspection of the staged Finder succeeds with 3 fragments, zero expand/reloc errors, 35 unresolved imports, and no execution transfer. Two placement bugs are confirmed: `NatCfmPlace` puts frag0 code at `0x0000B070` (low memory/QD globals) instead of the dedicated `0x24000000` region, and main TVector words are read after `PefRelocateSection` then offset by `secBase` again (`toc=0x49008000` / `0x490AAE60`). Relocation itself adds `secBase[0]`/`secBase[1]` to TVector words in place, so raw pre-relocation words must be used with the existing `secBase + (raw - defaultAddress)` formula.

**Hypothesis (H-C468):** replacing `NatCfmPlace` with Finder-local placement at `codeBase=0x24000000`/`dataBase=0x24800000` and capturing main TVector words before relocation will put frag0 `entry`/`toc` inside `0x24000000..0x24FFFFFF`, show a real PPC prologue at entry, and expose the remaining unresolved imports `[16..34]`. No Finder jump is attempted.

**Postconditions / Pass-Fail Gate (H-C468)**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C12 -Seconds 300 `
  -StopPattern @('P2AT100000') `
  -Require @('C11EXIT570[0]','C12EXITSHELL[0]','C12FINDERLOAD') `
  -Forbid @('[FAIL]','GUEST STOP','budget stop')
```
Pass means Finder PEF is placed and inspected with valid entry/TOC, full unresolved-import log, and no forbidden markers. It does NOT mean Finder launch or desktop success.

**H-C468 result:** C12 300 s gate PASS at t+86s on `P2AT100000`. Finder code is placed at `0x24000000`; frag0 `entry=0x24170238 toc=0x24808000` with words `7C0802A6 90010008 9421FFC0 4BFFFFE1`; frag2 `entry=0x24186A34 toc=0x24855730`. All 35 unresolved imports (`[0..34]`) were logged with `host=0`; no expand/reloc errors, `GUEST STOP`, `[FAIL]`, or `budget stop`. No Finder execution was attempted.

**Explicit Non-Goals**
- No Finder launch/PEF execution yet.
- No Process Manager implementation.

## C13 - First controlled Finder execution transfer

**Status:** CLOSED (H-C472/H-C473). H-C472 fixed the dangling stub-name pointer stored by `NatMemBindImport` (static `NatMemStubNameBuf[NAT_MEM_MAXSTUB][64]`), removing the MMNewHeap hang. H-C473 confirmed clean init+main execution returning to `C13RETURN_SENTINEL` (`0x24FFFF00`) with `r3=0x248605E0` (`FF 40` = -192 `resNotFound`), handled as clean halt without `GUEST STOP`. Final 240 s C13 gate PASS with `C13INITRET[0]`, `C13FINDERJMP[0]`, `C13RETURN[0]`.

**Observed:** C12 closed with Finder data-fork PEF placed in the dedicated `0x24000000..0x24FFFFFF` region. Frag0 `entry=0x24170238`, `toc=0x24808000`, first words `7C0802A6 90010008 9421FFC0 4BFFFFE1`; frag2 `entry=0x24186A34`, `toc=0x24855730`. All 35 unresolved imports were logged; none was bound to a host stub, and no execution was transferred. `NatMemDispatchStub()` always resumes at `g_PpcContext.Lr`, so a handoff needs a separate PC redirect to preserve a sentinel LR for early returns.

**Hypothesis (H-C469):** on the first post-dialog `ExitToShell` after `NatCfmInspectFinder()` succeeds, seed `PC=0x24170238`, `r2=0x24808000`, `r1=0x24FFE000` (16-byte aligned, above the loaded code/data), and `LR=0x24FFFF00` as a recognizable in-region sentinel; redirect the stub return away from `0x00100010` so an early return is immediately visible. Bounded logs on handoff, sentinel returns, Finder-region steps, `UNBOUNDCALL`, `0xBA20`, `C12EXITSHELL`, `C10QDPIX`, and `GUEST STOP` will show exactly how far Finder gets without mutating unresolved import bindings.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C13 -Seconds 240 `
  -Require @('C12FINDERLOAD','C13FINDERJMP[0]')
```
Pass means the one-shot handoff marker appeared and the default gate found no forbidden marker. `GUEST STOP`/`budget stop` are expected possible terminal evidence and are reported, not suppressed. Do not pass `-StopPattern P2AT100000`; that return path is being replaced.

**H-C469 result:** required `C12FINDERLOAD` and `C13FINDERJMP[0]` appeared at t+84/t+85 s; forbidden `GUEST STOP` fired at t+85 s. Finder executed 24 unique PCs from `0x24170238` through the prologue, a helper at `0x2412563C`, and `0x24170360`; it then hit three `0x0000BA28` catch-all fallthroughs and stopped at `PC=0x4E754E74` with `LR=0x2416F4B4`, `r2=0`, `r12=0xBA20`, `ctr=0x4E754E75`, `r1=0x24FFDBE0`. No sentinel return, `UNBOUNDCALL`, or `C13QDPIX` occurred after handoff; the stop follows an unresolved-import route collapsed to `0xBA20`, whose exact symbol is not distinguishable while all unresolved imports share that sentinel.

**Explicit Non-Goals**
- No Finder/desktop success claim; no Process Manager implementation.
- No binding or patching of the 35 unresolved imports during this step.
- No launch of frag1/frag2 or additional PEF fragments.

## C13 note (H-C471)
- Finder init ( x241257E0) reached throw  x24005C00 after MMGetFreeSpace/MMAllocateClearIn sequence ( x24005BA0) with error -108 (memFullErr). Root cause: real System MMNewHeap(2,0x10000,0x10000) returned 0 (heap handle null). TOC slots confirmed from Finder PEF:  x24800AF4 MMGetFreeSpace,  x24800AF8 MMNewHeap,  x24800B00 MMAllocateClearIn.
- Scoped intervention: host-backed 6MB Finder MM pool at  x24860000..0x24E60000 (mapped Finder region, above data bump  x24855EDA, below stack  x24FFE000), minimal MM handlers + Finder-only host-prefer. No broad MM host-prefer outside Finder bind.

## C14 - Finder main past resNotFound (Finder resource fork)

**Status:** OPEN / H-C481,H-C482 PASS (partial), H-C483 PASS (partial: C14SYSENV[0] cleared -1803), H-C484 PASS (partial: C14BSNULL[0..1] returned -0x1677 for 0x002802AC/E0, progressed to C14RM[27..31] + CallUniversalProc), H-C485 PASS (partial: eliminated 24.4M-insn 0x169C80 loop and pinpointed Finder NewThread/SetThreadSwitcher callers), H-C486 PASS (partial: -617 cleared, C14THREAD[NEW] id=1, Finder loaded fmn2/icns C14RM[32..44]), H-C487 PASS (partial: GUEST STOP at 0xDEADBEEF cleared, C14MMDEAD[0] returned cleanly to 0x2415E760), H-C488 PASS (partial: exited fnpl scan loop on idx=1, loaded ALRT/DITL 2210, reached clean C13RETURN[0] throwing -108), H-C489 PASS (partial: C14NEWWIN[0] win=0x00B0C638 cleared 0x240D1A18), H-C490 PASS (Finder reached live WaitNextEvent loop: 83 WNE calls, no GUEST STOP, no C13RETURN[0]; C14 closed). H-C480 loaded Finder RF fallback. H-C481 host-preferred Finder `GetResource/Get1Resource` (+`ResErr 0xA60`): 12/12 hits. H-C482 host-preferred Finder `GetHandleSize`: `-19` cleared, progressed to 26 RM calls (10 `STR# id=0` misses). New blocker: `-1803 (-0x70B)` at `0x241215D8` after `SysEnvirons(2,&r)` (`0x24175220`) leaves `systemVersion` < `0x0700`; H-C483 host-prefers/adds Finder `SysEnvirons` returning Mac OS 9.2.2 `SysEnvRec`.

**Observed:** C13 closed with clean Finder `main()` return `r3=0x248605E0` (`C13RETURN[0]` dump has `FF 40` = -192 `resNotFound`) after `InitContextualMenus`, `MMFree`, and 10 post-jump `0x241755AC` vtable-dispatch checks (including `'ciao'`/`'ages'`). Bootloader stages Finder's data fork and loads the System resource fork via `PpcHfsReadResourceFork`+`PpcResForkLoad` (`src/boot/bootloader_impl.c:3023-3028`); Finder's resource fork was never read or registered, and `src/fs/resfork.c` served one global fork only.

**Hypothesis (H-C480):** read `:System Folder:Finder` resource fork in `PpcStageOsRuntime` via `PpcHfsReadResourceFork`, register it as a secondary fallback fork (`PpcResForkLoadFinder`) searched only when the primary System fork misses, so Finder resource lookups resolve while System RF priority and boot are preserved.

**Postconditions / Pass-Fail Gate**
```powershell
& .\scripts\bringup-gate.ps1 -Contract C13 -Seconds 240 `
  -Require @('C14FINDERRF','C13INITRET[0]','C13FINDERJMP[0]') `
  -StopPattern @('C13RETURN[0]','GUEST STOP')
```
Pass requires a validated Finder RF load log (`C14FINDERRF ... loaded=1`), intact C13 handoff/init, and no `GUEST STOP` before the bounded stop.

**Explicit Non-Goals**
- No Process Manager or Desktop/Event Loop claim during this step.
- No reordering of System RF priority or binding of unresolved Toolbox imports.

## C15 - First Finder Visuals / Desktop Drawing

**Status:** OPEN (re-opened at H-C510: real guest-controlled Mac OS 9.2.2 QuickDraw/Menu/Window/splash rendering required; host-painted C15RenderMenuBar() and black FrameRect/FillRgn placeholders removed) / H-C491 PARTIAL (C14PBGCI[ROOT] fired, reached C14MMDEAD[1] savedlr=0x2415E350), H-C492 PASS (partial: cleared 0xDEADBEEF, advanced through C14MMDEAD[1..3] + MMAllocateIn), H-C493 PASS (partial: C14PURGE[0..1] cleared 0x2416179C), H-C494 PARTIAL (C14SZFS[0..1] ran with 4MB+4MB yet still failed cmplw against ExpandMem+0x1AE), H-C495 CONFIRMED (em=0x00000000 at 0x02B6), H-C496 PASS (partial: cleared C14THROW[4] err=-108 at 0x24161900), H-C497 CONFIRMED (0x2402B578 entered valid, r31=0xDEADBEEF/r30=2 at epilogue), H-C498 CONFIRMED (0x408EE0DC/0x408EE128 leaked r31=0xDEADBEEF/r30=2), H-C499 PASS (GUEST STOP cleared, C14NEWWIN[1] 200x200 window created, entered WNE[2..3]), H-C500 PASS (partial: -110 at 0x240DE3FC cleared; uncovered C9HOSTSTUB hijacking 0x2416EE6C switch bctr), H-C501 PASS (C9HOSTSTUB[5..63] cleared; Finder cleanly unwound to C13RETURN[0] err=-110 at 89s after 78 RM calls and WNE[0..4]), H-C502 CONFIRMED (C14PBGCI[4] dir=2 idx=0 empty name feeds 0x24054514..0x24054568 -110 throw), H-C503 PASS (partial: -110 eliminated, full 180s gate no C13RETURN/GUEST STOP; uncovered GetNextProcess loop 0x2400D704..0x2400D9E4), H-C504 PASS (Finder live in WaitNextEvent loop: 28 WNE calls, full 180s, zero errors), H-C505 CONFIRMED (Finder called InitGraf, InitWindows, InitMenus, DrawMenuBar, 9x NewMenu+InsertMenu, ShowWindow(0x00B0C700)), H-C506 PARTIAL (updateEvt enqueued but swallowed by C9WNE[2] mask 0x8100), H-C507 PASS (partial: updateEvt delivered to C9WNE[5] 0xFBFF; uncovered ROM NewMenu returning NULL for all 9 menus), H-C508 PASS (all 9 real Finder menus created + MDEF 63 loaded + C15MENUBAR[0] blit=1), H-C509 SUPERSEDED (host placeholder), H-C510 PASS (cleanup verified), H-C511 PASS (0x00RRGGBB blit + Apple IM screen structs verified), H-C512 PASS (C14MMDEAD=0, C15R31DEAD=0!), H-C513 CONFIRMED (OSTrap/ToolTrap tables at 0x400/0xE00 are ALL ZERO — TRAP-SEED never ran), H-C514 PARTIAL (798 ROM ToolTrapTable entries seeded; CUP68K jumped 10->319 lines, most hit wild/spin), H-C515 PARTIAL (proved 0x4E75 fix: CUP68K#1 ok in 52 insns, zero BAD RTS, but pre-Finder d0=0x80 skipped GetNewDialog), H-C516 PASS (full 240s gate, CUP68K ok 5->74, InitWindows/TEInit/NewRgn/QDError return ok), H-C517 PARTIAL (wild 70->59, InsertMenu returns ok; spin PC 0x40804750/0x408047EE is SysError/DSAlert!), H-C518 CONFIRMED (both NewMenu and GetMenuHandle/InsertMenu wilds caused by unseeded OSTrapTable 0x0400..0x07FF, incl. 0x069C=0x408661EA), H-C519 PASS (218 OSTrapTable entries seeded; CUP68K ok 73->96, wild 59->37, halt 1->0, real ROM NewMenu returns ok!), H-C520 PARTIAL (spin 17->5, InsertMenu ok, _HGetState -109->-113 proving host-format TheZone 0x00A00000 mismatch), H-C521 PASS (ALL 9 real ROM NewMenu + 12 NewRgn allocate valid NatMem handles and pass into InsertMenu; C14THROW 7->1, zero GUEST STOP, only QDError()==-50 at 0x24161F6C remains), H-C522 CONFIRMED (every QDErr=-50 write came from _QDExtensions 0x4088D29C missing Conv==8 kD0DispatchedPascalStackBased marshaling), H-C523 PARTIAL (QDErr -50 cleared -> now -113 memAZErr from _QDExtensions 0x4088D29C!), H-C524 CONFIRMED (m68k.c RTD 0x4E74 modified stale user A[7] by 2+Disp instead of active SSP by Disp, breaking 31/52 wilds!), H-C525 PASS (C14THROW=0!, full 300s live WNE=32, zero C13RETURN/GUEST STOP), H-C526 CONFIRMED (M68kIndexedEA m68k.c:861-906 mis-decoded 68020+ full-format ext 0x81E2, skipping outer disp 0x0084 and falling through rts on EVERY ROM trampoline!), H-C527 PASS (M68kIndexedEA exact: ok 92->97, wild 52->47; found all 19 real ROM 0x2010..0x208C jump-table initializers covering 1,069 trampolines!), H-C528 PASS (19 ROM jump tables seeded! CUP68K ok 97->139/150, wild 47->1/150, C14THROW=0, full 300s!), H-C529 PASS (QDExtensions fixed, ShowWindow fired, 139 ok/1 wild/0 throws; 98.3% of Finder CPU stuck in async PB ioResult>0 loop at 0x2400EA14), H-C530 PASS (98.3% spin cleared; reached ShowWindow -> BeginUpdate -> EndUpdate via real ROM 68K Toolbox! C14THROW=0, C9WNE=32), H-C531 CONFIRMED (CATACLYSMIC m68k.c bug: g_EaCacheValid only cached Mode 3/4, so ALL 19 RMW ops double-advanced PC on Mode 5/6/7 -- skipping rts/bne in DrawMenuBar!), H-C532 PARTIAL (DrawMenuBar & InitWindows passed their spins, but H-C531 probe aborted InitWindows at exec=2000), H-C533 PARTIAL (direct CUP calls to ROM MemMgr 0x408336FE/3806/3824 bypassed NatMemHostOsTrap and returned -113), H-C534 PASS (9/9 direct ROM MemMgr CUP calls ok, GUEST STOP cleared; InitMenus throws dsMBarNFnd=85 because _GetResource('MBDF',0) hits CurResFile=-1), H-C535 PASS (loaded real PAT 16, MBDF 0, MDEF 0, CURS, ALRT 2210; uncovered scrambled 68000 condition codes 0xA..0xF in m68k.c Bcc/DBcc/Scc!), H-C536 PARTIAL (global 68000 CC fix looped pre-Finder 0x0055CC00..0x0055F7A0 to 19.3M insns), H-C537 PARTIAL (DrawMenuBar wild cleared! InitMenus fetched mctb 0/MBDF -32767/MBDF 63; all 3 GUI traps converged on 0x40807BB8..0x40807BDE), H-C538 CONFIRMED (all 3 GUI traps entered 0x40807A56/sp=0x80BF8730 via stale SysError/RTE context at 0x0C6C/0x0C70!), H-C539 CONFIRMED (NOT SysError: all 3 GUI traps jumped into ROM cold-boot 0x408A8DC0..0x408A8DFA FE0A/FE04!), H-C540 CONFIRMED (a2=0x408000DC/sp=0x2600: literal jump to ROM cold-reset 0x4080000C/0x408000B6!), H-C541 CONFIRMED (m68k.c:4735 added 0x40800000 to Handler==0 on unimplemented traps like 0xA830 -> COLD RESET at 0x40800000!), H-C542 PASS (cold-reset eliminated! Reached real MBDF 63 'Joy!peff' 0xAAFE RD and QD GrayRgn oval stepper 0xFFC80880), H-C543 PARTIAL (ADD.L/ADDX/SUBX fixed; InitWindows still in 0xFFC80862..82 with d0=-15, InitMenus/DrawMenuBar hit 0xAAFE MBDF 63), H-C544 CONFIRMED (m68k.c:3880 MULS.L/MULU.L masked 0x10000&0xFFFF=0 with wrong bit positions, making _LongMul(1.0,1.0)=0 in InitWindows GrayRgn! Also dumped MBDF 63 'Joy!peff' RD procInfo=0x3AB0), H-C545 PASS (InitWindows cleared GrayRgn, loaded wctb/cctb/WDEF 127, and hit QD blit loop 0x40878680..88 at MaxTotal=200k!), H-C546 PARTIAL (C15WINBLIT showed a5=0x00000000/a4=0x100A/d2=0x71FF/a0=0xFFC58B6E at 0x40878682!), H-C547 CONFIRMED (0x408785BE rts popped 0xFFFF0808 -> 0x40878650 garbage!), H-C548 CONFIRMED (0x40858DF6 jumped to 0xFFFF07F0 via corrupted a6=0xFFC58DD8 / *(a6+4)=0xFFFF07F0 in WindowMgr frame!), H-C549 CONFIRMED (0x40858DCE jsr (a0) returned with SP 8B too high, so 0x40858DD6 _A829 overwrote [a6]!), H-C550 CONFIRMED (CATASTROPHIC 1-line m68k.c:1853 DBcc bug: added Offset after PC+=2 so EVERY DBcc/DBRA loop in ROM jumped +2B past its loop body!), H-C551 PARTIAL (DBcc BasePC+Offset fixed; caught backwards DBT/DBRA in m68k.c:1826-1827!), H-C552 PASS (MASSIVE MILESTONE: InitWindows, InitMenus, AND DrawMenuBar ALL returned ok natively on real 68K ROM! Full 300 s PASS, zero GUEST STOP/C13RETURN/BADRTS/RST!), H-C553 CONFIRMED (QDErr=-50 came from _GetMaxDevice returning NULL in NewGWorld; -155 came from gdType==2 vs clutType==0 at 0x40889812), H-C554 CONFIRMED (_GetMaxDevice valid, caller passed empty br=(0,0,0,0)!), H-C555 PARTIAL (full 300 s PASS, mbarH=0 at InitWin/DrawMBar exit, fbwr=212 was pre-Finder pc=0x00A0102C, PpcWriteGuestByte skips fbwr counter), H-C556 CONFIRMED (ExpandMem 0x02B6 was NULL -> MBDF -32767 read *(0x0000)>=0x0169 & *(0x0268)!='ok' -> cleared MBarHeight to 0; all 212 FB writes were pre-Finder 0x4085DE04), H-C557 CONFIRMED (ROM 0x4084E670..A4 upgraded ExpandMem to emVersion=0x016B copying emSize=0 bytes -> lost +0x268='ok'; System ISO 0x00EB2380 sets +0x268=0x6F6B), H-C558 CONFIRMED (OSTrapTable[0x2E] 0x40833660 hits unimpl F-line 0xFC12/0xFC14 -> EVERY _BlockMove/_BlockMoveData in 68K ROM was a NO-OP!), H-C559 PARTIAL (mbarH=20 preserved!, fbwr=440!, TEInit ok!, FONT 1..21 loaded; InitWin/InitMenus wild at 0x77E06520/0x72656520 'ree '), H-C560 CONFIRMED (InitWin divided by FSFCBLen=0 @ 0x408248D2 -> vector 5!), H-C561 PARTIAL (cleared 0x408248D2 div-by-0; InitWin -> 0x4082584E, InitMenus odd sp=0x00FEC7E3), H-C562 PARTIAL (68000 PRM fix kept; InitWin still wild @ 0x4082584E, InitMenus odd sp=0x00FEC7E3), H-C563 CONFIRMED (InitWin [036E]=0x00FEFDD1 ODD a6!; InitMenus slid from <0x03D4 into OSTrapTable), H-C564 CONFIRMED (ALL-TIME BUG #10: m68k.c:4949 executed EVERY `AND.B Dn,<ea>` in ROM as `ABCD -(Ay),-(Ax)`, decrementing A6 & skipping ext word!), H-C565 CONFIRMED (C15ODDA6=0!; caught missing 68020+ BFFFO @ 0x408A6D5A executing ext word 0x6686 as bne.b!), H-C566 CONFIRMED (InitWin passed BFFFO with zero faults -> spun in FontMgr 0x408A6E94 because WidthListHand 0x0D32==0 underflowed 0/20-1=0xFFFF!), H-C567 CONFIRMED (WidthListHand cleared FontMgr spin -> InitWin reached real Platinum WDEF 0xAAFE 'Joy!peffpwpc'!), H-C568 PASS (InitWin+InitMenus+DrawMBar+TEInit+CUP#10..15 ALL ok natively! Zero wild/GUEST STOP/QDErr=-50!), H-C569 PARTIAL (full 240 s PASS; _SetEntries still fired with a0=0x00000000 -> GdP==0!), H-C570 CONFIRMED (QDErr=-155 eliminated! Caught infinite bounce 0x007C0000 <-> g_LastCupSavedLr=0x40906960 at interpreter.c:14413!), H-C571 CONFIRMED (cleared 0x4091ED5C loop; only reached via C14THROW[0] err=-50!), H-C572 PASS (ALL 9 REAL FINDER MENUS + ShowWindow + 1,176 RM calls + 126/150 CUP68K ok + zero GUEST STOP!), H-C573 PARTIAL (2nd SetEntries had corrupted TheGDevice=0x0000FFFF -> _Control != -33!), H-C574 CONFIRMED (C15CTL ref=0 cs=3; C15MLOOP lastH=161 odd -> MenuMgr 0x4085B098 spin!), H-C575 PASS (FULL 240s LIVE Finder WNE, ZERO C14CATCH/C13RETURN/GUEST STOP, err=-21/-50/-155 ALL GONE, 9 real menus + ShowWindow + 'Desktop' + updateEvt delivered!). H-C576 PASS (ZERO C14THROW/C14CATCH/C13RETURN/GUEST STOP, full 240 s live Finder WNE!), H-C577 PASS (0 MenuMgr spins, CUP68K 138/145 ok); H-C578 TESTING (0xAAFE -> MenusLib!StandardMBDF/StandardMDEF); H-C592 CONFIRMED (TDesktopWindow::Draw skipped due to corrupted visR=0x03FB03FD -> empty rgn + NULL portPixMap/pver=0); H-C593 CONFIRMED (C15WINW caught 0x240ABC8C..9C reading NULL gDesktopLayerOwnerWindow from NewDesktopLayerOwner); H-C594 PASS (TDesktopWindow::Draw ran ~80K insns of AppearanceLib and hit C15QD[0] PaintRect!); H-C595 CONFIRMED (vis=0,0,768,1024 valid, rgn sz=124 (0,768,771,1024), PaintRect 0-height); H-C596 CONFIRMED (DMDrawDesktopRegion already fired! ALL-TIME BUG: NatCupRun68k set A5=0 instead of CurrentA5 0x0904 -> thePort=NULL & GetFontInfo=0); H-C597 PARTIAL (InitGraf worked, AppearanceLib init hit NULLBRANCH[0] 0x000926C4); H-C598 PARTIAL (exact same 17869 insns — AppearanceLib reads low-mem 0x0904 directly); H-C599 PARTIAL (InitGraf/InitWindows pre-CFragInit caused 17869 insns); H-C600 PASS (ALL 3 frags ok=1, MBDF 71K insns, textbook CGrafPort fport=0x00C0B634 base=0x18000000 vis/clip/rgn=(0,0,768,1024)!); H-C601 CONFIRMED (DMDrawDesktopRegion -> 0x40851CA0 -> PaintDesktop 0x408542C0 _FillCRgn/_FillRgn failed at PC=0x60CA4087 SP=0x00FEE2A8!); H-C602 CONFIRMED (PaintDesktop -> _FillRgn -> 0x4087BCA0/BAA0 NewPixPat -> 0x4087C8D0 all ran cleanly on thePort=0x00C0B634!); H-C603 CONFIRMED (0x60CA4087 inside 0x40850F60 exec=7823 near 0x40888A2E/30 maskProc, ring EOF-truncated); H-C604 CONFIRMED (a5=0x18000000 ready! 0x408758CC loaded -$218(a6)=0x60CA4087 == unaligned [0x1B8E] between 0x408760CA and 0x40876140!); H-C605 CONFIRMED (ALL-TIME BUG: m68k.c:5073 EXG missing bit 8 check turned AND.W d2,d0 into EXG -> odd index 0x1B8E=0x60CA4087 instead of 0x1B88=0x40875FA6!); H-C606 PASS (MILESTONE!! real 68K PaintDesktop -> _FillRgn -> RgnBlt 0x40875FA6/6060 painted fbwr=168816 fb68=168816 directly to 0x18000000!); H-C607 PASS (fbwr=2949332 = 720x1024x4 real 68K writes! px=0 despite DeskPattern=0xAA55AA55); H-C608 CONFIRMED (dpat=AA55AA55 fg=0000 bk=FFFF, but expanded pat buffer a3=0x00C1F954 is ALL ZERO; msk=03BF0080=960px -> 960x768x4=2,949,120!); H-C609 CONFIRMED (M68kExecuteALU_Dn_EA leaked BYTE/WORD carry into D[Dn][31:8]: 0xAA->0x154->0x400! AND [-a4]=0 entering PatExpand); H-C610 PASS (0x40885AF4 now alternates cleanly 54/A8/50/A0!; 0x40879AEC/F0 reads CGrafPort+0x50/+0x54 which were 0!); H-C611 PASS (CHRISTMAS MILESTONE!! C15PAT pat=00000000,00FFFFFF,00000000,00FFFFFF; C15DM_RET r3=0 fbwr=2949332 fb68=2949332 nz=368657 == exact 960x768/2 Classic Mac OS 50% gray desktop painted natively by 68K ROM PaintDesktop -> _FillRgn -> RgnBlt -> 0x18000000!); H-C612 CONFIRMED (rgnp has real 5px rounded corners! ALL-TIME BUG: m68k.c:1297 EOR opmode 4..6 wrote D[Dn] instead of M68kWriteEA -> dropped x=0..31 and x=992..1023!); H-C613 PASS (PIXEL-PERFECT 1024x768! msk=03F50014 exact 5px rounded corners, rows=0-767 cols=0-1023 fbwr=3145748 nz=393195 uniq=...,00FFFFFF!); H-C614 CONFIRMED (MBarHeight=4 from _GetFontInfo with A5=0 during InitWindows: 3+0+1=4!; BeginUpdate->PaintDesktop->EndUpdate clean); H-C615 CONFIRMED (InvalMenuBar fired! 6 real menus live in menuList: Apple/File/Edit/View/Window/Special, toc6bc=0, mbarH=4!); H-C616 CONFIRMED (DrawMenuBar ran 25 insns and exited because HLTBProcessManagerExists reads *(ExpandMem+0x128)==0, and NAT_MEM_H_SAMEPROC wrote BE16 0x0001 so lbz read FALSE!); H-C617 CONFIRMED (DrawMenuBar 25->1030 insns! em2a4==NULL caused 0x254608 to read *(0x14)==0 and skip mbDraw); H-C618 CONFIRMED (DrawMenuBar 1030->1427 insns! hit 3 pairs of 0xA88F pc=0xFFC6473A/475A and reached 0x25442C with fbwr unchanged); H-C619 CONFIRMED (0x25310C GetResource('MBDF',0) via CallUniversalProc(0x40865E40) returned NULL, skipping StandardMBDF! Also GetThemeMenuBarHeight set mbarH=123); H-C620 PARTIAL (loaded real tbdf/clut/MBDF63/MDEF63, but pre-Finder change spun at 0x240075E4); H-C621 CONFIRMED (MBDF 0 loaded at 0x00CD2230, passed to CallUniversalProc(0x00CD2230,0x3AB0,0,0,0), dropped by ROM-only check!); H-C622 CONFIRMED (REAL MBDF 0 -> StandardMBDF ran! msg=0xC ok=1/549, msg=2 TrimMenuTitles hit 500k cap, msg=0 mbDraw ok=1/3303 fbwr unchanged); H-C623 CONFIRMED (WMgrCPort 0x00B06928 portRect was garbage 'er\r\n'=(25970,3338,123,3338), causing empty DrawThemeMenuBarBackground rect & TrimMenuTitles 500k spin!); H-C624 CONFIRMED (DrawMBarBg(0,0,123,1024) + DrawThemeMenuBarBackground + text draw all ran! mbCalc #1 ok=1/5955; WMgrCPort pmH=0xA10078/vis/clip/fg/bk still bogus); H-C625 PASS (FIRST REAL MENULIB/APPEARANCELIB PIXELS ON 0x18000000! fbwr=3145748->3146020 (+272B/68px), bar_nz=12279->12300, uniq=00FFFFFF via ROM 0x4087B302!); H-C626 CONFIRMED (24 corner px painted y=0..4; root cause found: 0x00737DD8 AppearanceLib is a 42-record RoutineDescriptor and CallUniversalProc always dispatched rec[0]!); H-C627 PASS (all AppearanceLib selectors matched! mbCalc #2 500k->3672 ok=1, bar_nz=24576; DeviceLoop hit AAFE 0x0073E36C/0x0073E38C dropped by MBDF/MDEF tag filter); H-C628 PARTIAL (0x0073700C/0x002A36E4 ran ok=1/1976! but pre-Finder caused GUEST STOP 0x4BF6D7B0); H-C629 **MILESTONE PASS** (REAL AppearanceLib 0x002A3B4C DREW +9,588B / 2,397px of REAL PLATINUM 0x00DDDDDD onto 0x18000000! fbwr=3146020->3155608, x=995..1013 y=0..23!); H-C630 CONFIRMED (exact 19px 0x00DDDDDD column at x=995..1013; 0x002A36E4 called PaintRect+LineTo(1024)+CopyBits but ALL wrote 0B!); H-C631 CONFIRMED (clpB=(0,0,0,0)! NAT_MEM_H_SETRECTRGN smashed master pointer 0x0000BE20->0x0000BE30 by writing directly to R3+2!); H-C632 **PASS** (REAL 1024px Platinum beveled border drawn exact to the byte! left 484B + top 4096B + right 484B + bot 4096B + black 4100B; EraseRect 0x40877200 still wrote 0B!); H-C633 CONFIRMED (exact 1024x20 beveled frame! y=0:1024, y=18:1023, y=19:1024; BOTH EraseRect 0x40877200 calls exited ok=1 in exec=320 with 0B written!); H-C634 CONFIRMED (EraseRect exited at 0x40882BA6 beq.w after 5-rect SectRect 0x40882BA0 returned empty!); H-C635 **CONFIRMED** (R[1..4] all valid! R[0]=0x007C0002 (0,0,0,0) from qd.wideOpen -$82(a0) killed every EraseRect!); H-C636 **PASS** (MILESTONE!! real wideOpen 0x0000BE80->0x0000BE90 unblocked EraseRect: 81,920B fill, C15DMB2_DIFF chg=20480 bbox=(0,0)-(1023,19) mbarH_after=20, fbwr=3145748->3242136, full 1024x20 Platinum menu bar!); H-C637 CONFIRMED (0x00B06928 was all-zero at alloc! Active writer writes '00000 pages\r\n' post-alloc; C15BAR_Y shows y=0..18=DDDDDD, y=19=FFFFFF, y=20=206165/303030); H-C638 **CONFIRMED** (ForeColor 0x408799A0 reads unseeded QDColors *(0x08B0), copying ' pages'/'00000 ' into rgbFgColor/rgbBkColor!); H-C639 **PASS** (MILESTONE!! QDColors 0x08B0 restored true 50% gray 000000/FFFFFF desktop + full 1024x20 Platinum menu bar! nz=393195, chg=19977, bar_nz=22528, uniq=00DDDDDD,00FFFFFF,00000000); H-C640 **PASS** (PIXEL-PERFECT PLATINUM!! y=0 FFFFFF, y=1..17 FFFFFF/DDDDDD/999999, y=18 999999, y=19 000000, y=20 50% gray! uniq=00FFFFFF,00DDDDDD,00999999,00000000, chg=19454, bar_nz=21504); H-C641 **CONFIRMED** (FMSwapFont already loads FOND 3/NFNT 1025! Only missed FOND 0 because System stores Chicago at FOND 16383 and sysFam/sysSiz/apId=0); H-C642 **CONFIRMED** (real Chicago 12 NFNT 1028 loaded! menuLeft jumped 10,14..26 -> 10,38,51,64,77,90; C15MTEXT ink=0); H-C643 **CONFIRMED** (lastRight=-4 at 0x262880 skipped all 6 menus! mbCalc state 4 subtracted overflow+4); H-C644 **CONFIRMED** (no overflow! lv=103 rv=0 appW=19 < 1024, lastR=103 after mbCalc; StringWidth 0x2612F4 returned 0 for all 5 titles!); H-C645 **CONFIRMED** (ALL 6 menus entered DrawThemeMenuTitle! Apple clpB=(0,9,20,37) +348B, File..Special clpB=(0,0,0,0); FMSwapFont err=1 fh=0x00010000 asc=0!); H-C646 **CONFIRMED** (NatMemNewRgn returned flat ptr instead of real RgnHandle! ROM GetClip/SetClip wiped clipRgn to (0,0,0,0) after Apple); H-C647 **PASS** (ALL 7 menus clip & draw! clpB==rect on Apple/File/Edit/View/Window/Special/Application, fbwr=3145748->3255988); H-C648 **CONFIRMED** (HUGE!! ROM StdTxMeas computed exact Chicago 12 widths: File=23, Edit=25, View=32, Window=52, Special=46! DrawString called at (15,10)..(69,10)! Yet NatCupRun68k returned ret=0!); H-C649 **CONFIRMED** (StringWidth exited ok=1 at 0x00FFF004 with exact Chicago 12 w=23,25,32,52,46 zeroed by FMOutput.numer.h=0 at 0x40873F3A!); H-C650 **CONFIRMED** (C15SW_SCL proved d1=23,25,32,52,46 multiplied by num=00000000/den=01000100! 0x40873F90 was 1 insn before movea.l (a7)+,a1); H-C651 **PASS** (HUGE!! Real FMOutput* 0x00000998: asc=12 dsc=3 wm=16! StringWidth returned exact 23,25,32,52,46 -> Apple 9..37, File 37..73, Edit 73..111, View 111..156, Window 156..221, Special 221..279!); H-C652 **PASS** (EXACT Chicago 12 spacing locked! Apple=10, File=38, Edit=74, View=112, Window=157, Special=222, lastR=281!); H-C653 **CONFIRMED** (0x25F8A0 read *(userData+4)==0x03000303 instead of MenuInfo*, then +0x0E=0x03000311!); H-C654 **CONFIRMED** (DrawThemeMenuTitle arg5=userData is at *(r1+0x38) and NAT_MEM_H_CALLUNIVPROC only copied r6..r10 -> r3..r7, dropping it!); H-C655 **PASS** (MASSIVE!! real DrawString wrote +8,052B of exact Chicago 12 glyphs for File/Edit/View/Window/Special at (66,10)..(273,10)! Drawn as 0xFFFFFFFF instead of 0x00000000 -> C15DMB2_BAR uniq=00FFFFFF,00DDDDDD,00999999,FFFFFFFF,00000000); H-C656 **CONFIRMED** (thePort PERFECT: fg=00000000/00777777 bk=00DDDDDD mode=srcOr! C15BAR_ASCII showed Chicago 12 glyphs, all 209 px written as 0xFFFFFFFF at y=2..9!); H-C657 **CONFIRMED** (C15WFF caught 0x40884426 writing 0xFFFFFFFF via 0x4088441E: C284 and.l d4,d1 with d3=0x00000000, d4=0xFFFFFFFF, d7=0xFFFFFFFF!); H-C658 **CONFIRMED** (both File and View enter 0x40884410 with d3=0x00000000 d4=0xFFFFFFFF d7=0xFFFFFFFF from 0x40883C08/3C0C; a4/d2 coords 100% exact!); H-C659 **CONFIRMED** (40879D20/24 set -a0=FFFFFFFF/-a4=00000000, 40882D74 d0=01B7 bit4=1 swaps to -a0=00000000/-a4=FFFFFFFF, then 4088441E C284 draws d4=FFFFFFFF!); H-C660 **CONFIRMED** (d0=01B7 is normal table[9]; real bug at 40879D24 where d0=1 d7=00DDDDDD a0=0 skipped 32-bit colorize with d4=FFFFFFFF d5=00000000!); H-C661 **CONFIRMED** (ALL-TIME 1-LINER! *(0x00000000)==0x007C0000 tripped 40879C26 tst.w (a0) -> bne 40879D20, skipping ALL 32-bit fg/bk colorize!); H-C662 PARTIAL (zeroing [0] across all of DrawMenuBar broke RUN[13] ret=0x600); H-C663 **PARTIAL -- HUGE!!** (real Chicago 12 File rendered PURE #000000 BLACK, ink=42 whiteFF=0! Then qd.wideOpen=0x00010004 & MenuList corrupted after File); H-C664 **CONFIRMED** (tx=17 innocent! [BE80] wideOpen turned 0x0000BE90->0x00010002 during tx=15 DrawString empty str!); H-C665 **CONFIRMED** ([BE80] flipped 0xBE90->0x10002 between tx=15 return and tx=16 entry!); H-C666 **CONFIRMED** (tx=17 File pure #000000 black, whiteFF=0! Then _GetFontInfo 0x408742A0 on tx=18 hit 68K RAISE #12 vec=44 / 0x40878F02); H-C667 **CONFIRMED** (HUGE! [0004..0060] held 124B GrayRgn before tx=17 and was overwritten by 030A0000/000C0000/000E0000 Fixed table via NULL ptr during tx=17!); H-C668 **CONFIRMED** (ALL-TIME 1-LINER! SMgrGlobals *(0x0BA0)==0 instead of -1 caused FFC68714..FFC6878A to treat NULL as SMgrRecord, smashing [0004..0060] & _GetFontInfo!); H-C669 PARTIAL (in C15TSEED skipped C15DMB2_BAR, fbwr=230046); H-C670 **PASS -- ALL-TIME VISUAL MILESTONE!!** (ALL 5 REAL menu titles File/Edit/View/Window/Special rendered! whiteFF=0, ink=132, #000000 black + #777777 disabled View on exact 4-color Platinum bar, zero RAISE #12!); H-C671 **CONFIRMED** (FMSwapFont switched asc=12 dsc=3 wm=16 on tx=17 -> asc=10 dsc=2 wm=12 on tx=18 with identical in=(0,0,0)!); H-C672 **CONFIRMED** (tx=17=exact Chicago 12 NFNT 1028, tx=18=Geneva 9 NFNT 1025! C15ASC missing F + left px of i/l while e is 6/6 exact!); H-C673 **CONFIRMED** (mask ALL F; source a3=0x00FCB828 ALREADY byte 0=00, byte 1=44, byte 2=CC instead of 60/CC/CC!); H-C674 **CONFIRMED** (Exp1To32 innocent! [0x00FCB88C] ALREADY 00447800/0044CC00/0044FC00/0044C000!); H-C675 TESTING (watch [0x00FCB88C] in DrText tx=17) (seed MinusOne=0xFFFFFFFF at 0x0A06 to kill all 12 MenuMgr spins!). Finder is live in WaitNextEvent (H-C490), with DrawMenuBar/InitMenus/ShowWindow/BeginUpdate/PaintRect currently bound to real ROM/System exports. H-C491 returns minimal root-dir metadata from NAT_MEM_H_PBGETCATINFO for ioFDirIndex==-1 && ioDirID==2 (keeping nfErr=-43 for directory scans idx>0).; H-C675 CONFIRMED (408842FC copies from 0x00FCBC40); H-C676 CONFIRMED (m68k.c ASRd logical>>= clipped DrText glyph mask); H-C677 PASS (all 5 menu titles razor-sharp, ink=302); H-C678 PASS (all 5 menu titles Chicago 12, ink=614, whiteFF=0); H-C679 CONFIRMED (GetFontInfo asc=0; mlP smashed in RUN2; MenuInfo 256=0x14); H-C680 PASS (pixel-perfect Chicago 12 menu bar at baseline y=14, ink=657, whiteFF=0, bbox=(44,5)-(271,15))

## C16 - Authentic Pre-Finder Boot (boot 2/3, Welcome to Mac OS splash, progress bar)

**Status:** CLOSED (H-C909, verified authentic Welcome to Mac OS 9.2 splash, CD wallpaper, cursor, advancing progress bar, Extensions loading, and real Finder PEF execution past 1.03B insns). (History: H-C681 CONFIRMED: removing C5STEER hits NK panic loop lr=0x40B229EC; H-C682 CONFIRMED (lr=0x40B229EC is ReleaseLock panic lock=0 at [0x9530]); H-C683 CONFIRMED (FreePool [0x9550] all zeros); H-C684 CONFIRMED (H-C132 CR5.EQ skipped 0x40B123A8..0x40B1255B priming); H-C685 PARTIAL (0x40B123C8 underflowed r22=0xFFFFFFFF because [0xA6B4]=0); H-C686 CONFIRMED (68K ROM hit 0x408047AE 60FE halt -> PARKWAKE re-ran NK init); H-C687 CONFIRMED (Sad Mac 0F/0066 from 0x40807BD0 RAM bank table scan!); H-C688 CONFIRMED (a0=a6=0xFFFFFFE0 caused 530k scan + Sad Mac 0F/66); H-C689 PARTIAL (killed 530k scan & Sad Mac; jumped to 0x0000AB1E/0xEFC0BABA); H-C690 CONFIRMED (68K ROM reached 0x408089DC->0x40808A0E cleanly); H-C691 CONFIRMED (wild jump 0x40808A56->0x2649D7EB->0x0000AAD0); H-C692 CONFIRMED (2649D7EB=ROM@4080AAE4, 0000AAD0=ROM@4080AAC0); H-C693 CONFIRMED (40B6D7D8=lwzx r24,r28,r7 uses r28=4080AABC as VBR!); H-C694 CONFIRMED (ROM@4080AA30 set VBR r28=4080AABC); H-C695 CONFIRMED (40807A28->40807BE8 switch->408089DC); H-C696 CONFIRMED (negD=0x6F='o' bypassed 7C08 switch->408089DC); H-C697 CONFIRMED (d0='ager', d2='in\x7fo', a6=-0x20 already bad entering 40807A20); H-C698 CONFIRMED (4080AD72 read 'ager' from a1=D8720C00; 408000DC popped a6=-0x20); H-C699 CONFIRMED (unzeroed Qbuf@68FF9800 held 'ort'/'ager'/'in\x7fo'->D8720C00!); H-C700 CONFIRMED (killed D8720C00/A84D/AAD0; reached clean Sad Mac 40807C40); H-C701 PARTIAL (40807BFC overwrote d0=0x1E); H-C702 PARTIAL (40807C00 overwrote d0=0x3C); H-C703 PARTIAL (303B 0206 is *2 scaled -> 0x1E hit 0x4CDF); H-C704 CONFIRMED (passed 7A36->012C->75EC..782E->0556..05DC, no wild68!); H-C705 CONFIRMED (VIA init bytecode @408004E2/0556/05D6 took 35s!); H-C706 CONFIRMED (TimeDBRA @408004A8 spins 65k/entry w/o VIA1 T1 IRQ); H-C707 CONFIRMED (TimeDBRA done t+42s -> 0x40835B46..6E!); H-C708 CONFIRMED (real MemMgr walker @40835B30 loops on 0-size blk@2880!); H-C709 CONFIRMED (2830->2880 valid, but [2888]=0!); H-C710 PARTIAL (wrong write wrapper); H-C711 CONFIRMED ([2888]=0x210 & [288C]=0x2800 clobbered after 40836EF8!); H-C712 CONFIRMED (HUGE PPC BUG: lswx/stswx read Xer>>25 & turned 0->32!); H-C713 CONFIRMED (lswx/stswx fixed! SysZone pristine -> 0x40849C62!); H-C714 CONFIRMED (40849C40 walks [68FFEFF0]+0x34; got 0x7C030214!); H-C715 CONFIRMED (68FFEFC0..FF holds PPC code!); H-C716 CONFIRMED (System@68E00000 clobbered 68FFE000..68FFFFFF!); H-C717 CONFIRMED (KernelData 68FFE000..FF pristine!); H-C718 CONFIRMED (40807772..408077D2->0x00000000); H-C719 CONFIRMED (ReadPRAM clean, SP=0x4EFA7F3E->rts 0!); H-C720 CONFIRMED (408A8EB6 set SP=*(4080000A)=4EFA00AA); H-C721 CONFIRMED (Sam and Eggs @408A8E20 needs [68FFEFF0]!); H-C722 PARTIAL (SP=0x8000 collided w/ NK!); H-C723 PARTIAL (hit Sad Mac 408047AE); H-C724 CONFIRMED (40807BD0 passed; 40807C00 hit 0x0038 because a0!=FFFFFFE0); H-C725 CONFIRMED (VBR=0, SP=7EFFDC, 40866204->FFC4A9E0!); H-C726 CONFIRMED (2.6M insns -> 40B6D77C->0x726F6365!); H-C727 CONFIRMED (ProcessMgrSupport overwrote ed.v@0xB800!); H-C728 CONFIRMED (0 NULLBRANCH, 0 GUEST STOP! Reached 'cfmg'@0xD990); H-C729 CONFIRMED (4.35M insns, 117/136 unique r24; DEC 0x900 hit SysZone-overwritten VecTbl@0xA384=0xFFFF5819!); H-C730 CONFIRMED (11.26M insns! Hit DR 0x40B6E19C->twui r31,1 @0x40B6E8C4, r3=0x68FFF400 r4=0x00200000; VecTbl[0x700]=0x60D00000); H-C731 CONFIRMED (SysZone healthy 7.75 MB free! 0x00028D70=FE01 -> ECB+00=6 ECB+FC=0x408EBC20 -> twui r31,1 @0x40B6E8C4); H-C732 CONFIRMED (PASS! 1.36M 68K PCs -> real NK 0x40B14700 -> 0x40B12F2C -> prints!); H-C733 CONFIRMED (0x4080DFA0 Toolbox A-trap -> 0x00028D70: FE01 -> NK Blue task terminated!); H-C734 CONFIRMED (REAL MixedMode RoutineDescriptor 0x27468 AAFE v7 -> 0x28D70 FE01 -> ECB+FC=0x408EBC20 MixedMode PPC dispatcher!); H-C735 CONFIRMED (BULLSEYE! 40B14418 cmpw 0x68FFF400 vs stale [9FEC]=0x0000B100! 0x26DD8 is real TVec -> 0x408CEF8C!); H-C736 CONFIRMED (40B14418 MATCHED! Entered 40B144F4->40B12AB4->40B12AFC [A658]=stale 0xB100!); H-C737 CONFIRMED (EUREKA! KDP+0x340..35F is 4-slot (LA_ECB,PA_ECB) cache; 0x40B144F4=exception fallback!); H-C738 CONFIRMED (40B143B4 MATCHED -> 40B12B0C real context switch! old==new clobbered 68FFF4FC!); H-C739 CONFIRMED (MILESTONE! Real 68K->NK->MixedMode 0x408EBC20->0x408CEF8C->0x40B6E8C0 round-trip!); H-C740 CONFIRMED (0x40B6DE08=ReturnTo68K trampoline, r25=0x4080FCF2, r3=0xFF -> 0x40B6E8C0!); H-C741 CONFIRMED (FULL MixedMode round-trip back to 0x40B6E1A0! +22,648 68K insns -> Sad Mac 0x40804A26/47AE d7=0xF d6=0x4E2B!); H-C742 CONFIRMED (0x408CEF8C returned d0=0x8D8E -> 106 68K insns -> 0x408049E0/4A26 Sad Mac d0=0x4E2B!); H-C743 CONFIRMED (BULLSEYE! 408CF030 checks *(u16*)0x68FFEFE4 > 0x1FF, else returns -0x7272 -> SysError 0x4E2B!); H-C744 PARTIAL (still d0=0x8D8E); H-C745 CONFIRMED (0x408CF048 PASSED! 0x408CF098 checks *(r8+0x100)==1!); H-C746 CONFIRMED (PASSED 408CF0B8 -> 408D7D18/408D6388 + multi MixedMode + vec=0xC00 sc! cnt=106->1330!); H-C747 CONFIRMED (advanced -0x7272 -> -0x7273 / 0x8D8D right after 0x408D6390 sc!); H-C748 CONFIRMED (0x408D6388 sc returned 0xFFFF8D8D with r3=*(0x68FF9F00+0x104)=0!); H-C749 CONFIRMED (0x408D6388 = sc 0x3F w/ r3=0 r4=0x28D80 r5=0xF04D6163 -> NK 0x40B1ACA0); H-C750 CONFIRMED (sc 0x3F -> 0x40B25380 ID lookup in [0x9568] expects type==2!); H-C751 CONFIRMED (13 real NK objects! AddressSpace=0x00000001, BlueTask=0x00050001!); H-C752 CONFIRMED (26.92M insns / 3.54M 68K PCs! sc 0x3F=0, 0x408CEF8C=0! Hit SysZone hdr 6B000010 000002A0 @sp=0x007E7AD8 < bkLim=0x007E9F90!); H-C753 CONFIRMED (SP drops -0x800 & *(0x2800) grows +0x6A510 every ~96K 68K insns @0x408361E4/408370C8!); H-C754 CONFIRMED (a6->408370CC->408362DE, bkLim=0x13B710); H-C755 CONFIRMED (infinite recursion 0x40811B4E->0x40811B7C->0x40810D08, 0x6000 alloc/cycle); H-C756 CONFIRMED (CFM init 0x40814BDE SetCFMGlobals vs 0x40814BB0 GetCFMGlobals Gestalt cfmg returns NULL); H-C757 CONFIRMED (C16CFMG[2] 40811B6C shows d0=1 a0=0002E5D0 yet still hits 40811AF0!); H-C758 INCONCLUSIVE (stopped before 40811B20); H-C759 CONFIRMED (_Gestalt cfmg returns -5551 gestaltUndefSelectorErr right after SetCFMGlobals!); H-C760 CONFIRMED (ExpandMem=0x5C20 has em+0x5C emGestalt == 0!); H-C761 CONFIRMED (em+0x5C was 0x5F80 at C16G[0], clobbered by MSGQ/NOTQ @0x5C50 right below 0x6000 bank!); H-C762 CONFIRMED HUGE BREAKTHROUGH (CFM init passed! Real PPC 0x408E0000..0x40980000 pwpc ran to 13.79M insns -> Sad Mac d7=0x0F d6=0x0C @0x40804A26!); H-C763 CONFIRMED (em5C=0x5F80 pristine! 0x4080E150->0x408049E6->Sad Mac d0=0x0C); H-C764 CONFIRMED (0x4080E53A _InsXTime 0xA458 -> 0x4080E12E BadTrap; sp=0x7FFFFC ret=0x408002C6!); H-C765 CONFIRMED (0x408002C0->0x4080E520 calls _InsXTime/_PrimeTime while OS 0x58..0x5A = BadTrap 0x4080E12E; 1 insn before sr=0x2000!); H-C766 CONFIRMED HUGE MILESTONE (FULL 240s PASS! Crossed sr=0x2000, 0x408002CA/2D0/2D6, NK CreateArea, PPC 0x40909CC4/40988B44, 18.92M insns!); H-C767 CONFIRMED (39.13M insns in 300s! 0xFFC5F474 exited @38M, now NK loop @srr0=0x408D664C lr=0x40B13204..A4); H-C768 CONFIRMED (DEC livelock: XO19_RFI re-fired 0x900 before executing 0x408D664C blr with dec=-495/-252!); H-C769 CONFIRMED (broke DEC livelock! Caught ICMIRROR corrupting SysZone 0x81C0 while InNkDepth==0); H-C770 CONFIRMED (SysZone ICMIRROR violation gone; TASKDISP[0] r3=12 r20=0x30 reads dsp[12]=0 -> 0x40810000); H-C771 CONFIRMED (0x40B149B4 reads *(0)=0x40810000 when dsp[12]==0); H-C772 CONFIRMED (FULL 300s PASS, GUEST STOP gone! Spins in NK idle 0x40B24F4C..0x40B25000 38.4M..56.23M); H-C773 CONFIRMED (0x40B24F40 is real NK idle 10M-iter loop; Blue Task blocked in MPWaitOnQueue 0x001C0001 @0x408D2B70!); H-C774 CONFIRMED (H-C730 C16DEC_DEFER read SysZone 0xA384 while InNkDepth==0 and swallowed 0x900 forever, starving Blue Task MPDelayUntil!); H-C775 CONFIRMED (real 0x900 @0x40B13200 fired! DEC=0 reload caused 1-insn-per-IRQ storm @314x slowdown); H-C776 CONFIRMED (FULL 300s PASS! Zero Idle, Blue Task woke from MPDelayUntil @40.8M insns!); H-C777 CONFIRMED (caller 0x408ECAC0 ran 160+ MPDelayUntil(TB+0x2AB8) calls cleanly, 40.81M insns!); H-C778 CONFIRMED (0x408ECAC0=MixedMode dispatch, 0x4091C884=float64 time math; PpcC16SwapNkBank did 73K byte lookups/swap); H-C779 CONFIRMED (FULL 360s PASS, 61.82M insns; C16SC[1..2048] + 0x408D5AD0 sc 0x4E + r24=0x275B4/0x28D62/0x4080B3A4); H-C780 CONFIRMED (215s PASS; 0x4080B386 is _Delay waiting on Ticks 0x016A==0 because H-C766 stubbed TimeMgr 0x560..0x568); H-C781 CONFIRMED HUGE BREAKTHROUGH (251s PASS; _Delay(8) exited, +5.3M insns 40.5M->45.8M to Sad Mac 0x0F/0x05 after _GetZone 0x408336F2 rts -> 0x007FF580 FE02 -> 0x0!); H-C782 CONFIRMED (252s PASS; 0x007FF580 FE02 is normal MixedMode return; fault is r24=0x00000000 entered via PPC->68K 0x40B6E1A0 with d1=0x7A a1=0x888CC a2=0x40880); H-C783 CONFIRMED (248s PASS; in Gestalt init 'usb '/'vers'/'vm  '; C16MMR[14] caught 0x408EF254 called with r3=0 r4=2 r29=0x000285B0 -> r24=0!); H-C784 CONFIRMED (261s PASS; r28=0x408EEC98 called 0x408EF254 with r3=0 r4=2 r5=0x2C r6=0x68FF9800 Qbuf r8=0x7FF620); H-C785 CONFIRMED (256s PASS; 0x408EF258 expects *(r31+0x3C)=r8+2 -> r1=0x7FF690 -> ret 0x40A25E94/0x408DFCB0); H-C786 CONFIRMED HUGE BREAKTHROUGH (260s PASS; C16MMZ_SKIP[0] ok=1, WILD68 gone, +1.5M insns to 47.28M -> Sad Mac 0x0F/0x0C on 0x4081921E A089 _SCSIAtomic); H-C787 CONFIRMED (259s PASS; _SCSIAtomic cleared -> Sad Mac 0x0F/0x0C on 0x408022F4 A09F _PowerDispatch d0=0x22); H-C788 CONFIRMED HUGE BREAKTHROUGH (FULL 360s PASS, 70.42M insns, zero Sad Mac/WILD68/GUEST STOP; 96% in 16B loop 0x40819604..0x40819614); H-C789 CONFIRMED (263s PASS; 0x40819602..0x4081961A waits on 'extb' completion byte *(a4+0x1A+d7*0xE4)!=0); H-C790 CONFIRMED (FULL 360s PASS, 70.63M insns; extb scan cleared -> 23.3M insns in MemMgr 0x408365D4..0x40836672); H-C791 CONFIRMED (256s PASS; MemMgr FindFreeBlock stuck at a4=0x0016933C where *(a4+8)==0, past SysZone.bkLim=0xD0DF0!); H-C792 CONFIRMED (256s PASS; H-C787 _SCSIAtomic left pb->scsiResult(+0x0A)==0 -> 0x10B PB at 0xB4F70 smashed SysZone 0xB4F80!); H-C793 CONFIRMED HUGE BREAKTHROUGH (FULL 360s PASS, 73.94M insns; zero loops/SadMac/WILD68, sailing through 0x4088xxxx/0x4089xxxx/0x4097xxxx/0xFFC8xxxx!); H-C794 CONFIRMED (600s PASS, 127.73M insns; repeating 380K-480K loop from 48.2M hitting 0x4081A8B4/0x408842FA/0x40888218); H-C795 CONFIRMED HUGE MILESTONE (260s PASS; 0x408842F6/0x40888214 are REAL QuickDraw CopyBits drawing during 0x408037FE FindStartupDrive retry!); H-C796 CONFIRMED (272s PASS; ScrnBase=0xBF20 dummy 4B row; 0x408037F6=ScanSCSI retried in outer loop); H-C797 CONFIRMED HUGE MILESTONE (260s PASS; reached FindStartupDrive 0x40803B7E + real QuickDraw blinking ? screen; drvQ=0 bootDrv=FFFF vcbQ=0!); H-C798 CONFIRMED (251s PASS; UTableBase=0x3E580 ucnt=0x40; 0x40803B42 plots 0xB1C9/0xB1CA blinking ?); H-C799 CONFIRMED (360s PASS; C16CD_INST unit=51 ref=-52 sectors=1309720 jiodone=4085DDE0, not yet called); H-C800 CONFIRMED (340s PASS; Current<0x40B6D000 missed DR-translated 0x408038C8 and .EFIMacCD entries!); H-C801 CONFIRMED (340s PASS; 0x40803980 skips dQDrive<=15 unless bit set in 0x0B0E!); H-C802 CONFIRMED (360s PASS; 0x40803968 hit + moved into DeviceMgr 0x4085E52A!); H-C803 CONFIRMED (261s PASS; TryBoot calls _PBRead 0x400 @0 -> checks 'LK', dCtlFlags=0x4F00 lacked dOpenedMask 0x0020!); H-C804 CONFIRMED HUGE PROGRESS (360s PASS; dCtlFlags=0x4F20 exited ? loop into 0x40809B18 + MPDelayUntil!); H-C805 CONFIRMED HUGE BREAKTHROUGH (272s PASS; TryBoot _PBReadSync 0x00800000 IS queued on .EFIMacCD, dCtlFlags=0x4FA0, SyncWait polling ioResult==1!); H-C806 CONFIRMED HUGE BULLSEYE (286s PASS; DeviceMgr DID call drvrPrime! r24=0x68FF9232 a0=0x800000 a1=0x68FF9300!); H-C807 CONFIRMED HISTORIC BREAKTHROUGH (READ 'LK' 0x4C4B6000 + 'BD' 0x4244B09E + STS cs=8 + CTL cs=23! Hit missing PPC divwuo. 0x7CE62797 @0x40B66D20!); H-C808 CONFIRMED 32 real HFS reads + CTL[1], then MemMgr loop 0x408365D2 @ 65.53M; H-C809 CONFIRMED 64 real HFS reads + FindFreeBlock disasm; H-C810 CONFIRMED zeroed SysZone blk 0x000B49F0 (h8=hC=0) after RD[62] 191KB; H-C811 CONFIRMED 0x40B6AB20/0x40833668 zeroes 0x000B49F6..0x000B49FF after READ[15]; H-C812 CONFIRMED huge PPC bug: XO_LSWI/XO_STSWI used EaD() (-0x7A56 smashed 0xB49F6!); H-C813 CONFIRMED 107 real HFS reads, zero SysZone corruption (H-C810 false trigger); H-C814 CONFIRMED 256+ real HFS reads (47MB into ISO!), wild odd r24=0x65417403 @ 84.10M; H-C815 CONFIRMED 274 HFS reads, 0x007FC34C->0x4080DFA0 jumped to 'eAre' (0x65417265); H-C816 CONFIRMED _MemoryDispatch(4) failed -> SysError(666) w/ bad toolbox slot 0x1524; H-C817 TESTING VM-off MemoryDispatch stub if OS 0x5C is BadTrap)).

**Goal:** Remove the `C5STEER[0]` NanoKernel hijack (`r24=0x43` at `seq=846220`) so the real Mac OS 9.2.2 ROM 68K boot loads and executes `boot 1` -> `boot 2` -> `boot 3` (real `PICT -16506` "Welcome to Mac OS" splash, progress bar, and Extensions loading), with periodic `PpcGraphicsBlitToDisplay()` flushes so the screen updates live instead of sitting black.

**C16.H-C820 postcondition (diagnostic, contract C16):** No boot-behavior change beyond existing H-C817 bypass. One bounded run (`-StopOnPattern C16D_DONE`, ceiling 600s) must print `C16D_DONE` and capture: (1) uncapped last-writer records + 96-entry rings of both effective (`PpcMmuWriteByte`) and physical (`PpcDefaultWriteByte`) writes overlapping trap slots `0x0570`, `0x10A4`, `0x146C`, `0x1524`, `0x15B4`, `0x0560..0x056C` and `$2044` (`0x2044`), plus `PpcCopyGuestMemory` overlaps with `0x0500..0x0600`/`0x0E00..0x2100`; (2) on first post-`g_C16VmdChk` `r24==0x40874070` at pre-instruction DR cell, full MMU state (`MSR`, `Sdr1`, `Sr[0..15]`, `Bat[0..15]`, `LR`, `CTR`, `r22` (A6), `r27`, `r29`, `g_M68kContext.SSP`), `PpcTranslateEffective(0x005E0072, TRUE/FALSE)` results and `PaI`/`PaD`, `0xEE`-sentinel physical bytes vs `g_ReadByte` bytes at `0x005E0052..0x005E00A2` and at `PaI`/`PaD`, active `g_GuestRegions` list, physical vs MMU stack dump around `r1`, and the `(Current, r24, Lr, r1)` control-transfer/overall rings proving the exact call path and MMU translation state behind `ret=0x005E0072` and the corrupt trap-slot values.

**C16.H-C821 postcondition (diagnostic, contract C16):** No boot-behavior change beyond existing H-C817 bypass. One bounded run via `scripts/run-qemu-windows.ps1 -MacDisc <9.2.2 iso> -Seconds 700 -StallSeconds 0 -NoReboot -StopOnPattern C16D_DONE` (shell timeout 700000 ms, staged `C__` cleaned; H-C821 CONFIRMED 0x40874070 is StdTxMeas disp & NK log ring 0x40B28A74 writes 0x1000..0x1FFF; H-C822 TESTING 0x1000 NK page bank -> CONFIRMED tb1524=0x408049E0, hit real C16SAD2 d0=0x0A; H-C823 TESTING faulting PC *(0x0C70 -> CONFIRMED fpc=0x408F3526 (PPC ROM 0x408F3524+2!); H-C824 TESTING post-VMD r24 ring -> CONFIRMED 0x007FC402->0x4080DFCA->0x408F351C; H-C825 TESTING trap word & slot scan -> CONFIRMED FC1E at 0x7FC402 fell into A-line dispatcher (0x14E78=0x408F351C); H-C826 TESTING clean resume at 0x7FC404 -> PARTIAL skipped FC1E -> twui 0x40B6E8C4 / NK panic; H-C827 TESTING trace 0x40B6D760 & 0x007F24BC -> CONFIRMED FC1E called 0x007F24BC with *(0x68FFE648)=0; H-C828 TESTING trace 0x007F24BC -> 0 hits at 0x007F24BC; H-C829 TESTING top-of-loop 16-insn trace after 0x40B6D760 -> CONFIRMED interpreter.c:17139 hijacked 0x007F24BC! H-C830 TESTING g_C16PostMmArm==0u gate -> CONFIRMED 0x007F24BC ran to blrl, *(0x68FFE648)=0; H-C831 TESTING KDP+0x648 bank mirror -> CONFIRMED TRAP2 Gary handoff worked!; H-C832 TESTING TRAP1 (0x40B6E8C4 -> PARTIAL blanket TRAP1 spammed 53k normal DR calls; H-C833 PARTIAL cleared NKPANIC -> TASKDISP[0] -> 0x001F9268 GUEST STOP 0x4E754E74; H-C834 CONFIRMED premature rfi in C16TASK_NULL returned to 0x40B1BE04 with r8=0x6C00; H-C835 CONFIRMED 600s PASS Protecting the nanokernel + CD_READ[320], spun at 68K 0x000EF202; H-C836 CONFIRMED 68K list scan a3=0xFFD40C vs [0xFFD408]=0xFFD408; H-C837 CONFIRMED caller 0x000EE55C STR# + 3 empty list heads; H-C838 CONFIRMED 0x000EE546 loads a3=*(0x037C)=0xFFD40C (+4 off 0xFFD408 head); H-C839 CONFIRMED 0x000EFEEE writes base+0x0C to 0x037C normally; H-C840 CONFIRMED 0x000EFEEE init is clean; H-C841 CONFIRMED 0x000EFF52 overlapped *(a1+0x10)==*(a1+0x08)==0xFFD400; H-C842 CONFIRMED a1=0x0B4DB0 has [+8]=[+10]=0xFFD400; H-C843 PARTIAL cap eaten by 0x22222222; H-C844 CONFIRMED d3=0 cache size caused a0+14=0 underflow & a0+8==a0+10 overlap; H-C845 CONFIRMED d3=0/d4=0x8A40 caller; H-C846 PARTIAL cleared 0x000EF202, spun at 0x000EF5A6; H-C847 CONFIRMED 0x000EF5A4 empty cache wait & 0x000EF9B6 PRAM cache size; H-C848 CONFIRMED 600s PASS cleared 0x000EF202 & 0x000EF5A4 -> CD_READ[352]; H-C849 PARTIAL 900s PASS CD_READ[416] -> odd r24=0x41000F57 slide; H-C850 PARTIAL false hit r24='AEND' in MixedMode; H-C851 CONFIRMED 0x00BFFEBE double-indirect jump loaded 0x41000001; H-C852 CONFIRMED *(0x205C)==0xFFFFFFFF -> 0x40FFFFFF; H-C853 CONFIRMED 900s PASS -> PATH2-HANDOFF/NATIVE-HANDOFF/96 PEF frags! H-C854 CONFIRMED 900s PASS pure C16 -> CD_READ[448] -> 0x000F0xxx; H-C855 PARTIAL missed exact PC; H-C856 CONFIRMED authentic System ptch DFS linker; H-C857 CONFIRMED 1200s PASS ptch done -> CD_READ[736] -> native PPC 0x005017xx!; H-C858 PARTIAL 1372s CD_READ[992] -> SysError(102) @ 0x00BFEF4E; H-C859 CONFIRMED iMac,1 vers-1 check -> SysError(102); H-C860 PARTIAL fused bhi.b skipped r24==0x00BFEF46; H-C861 CONFIRMED 1800s PASS 310.55M insns (committed 785a1c8); H-C862 PARTIAL 2400s PASS 497.90M insns -> USL 1s TickCount wait; H-C863 CONFIRMED cleared USL -> CD_READ[1728] -> 0x00CEB834 poll; H-C864 CONFIRMED 180s WHPX 139.9M insns (~6x faster!); H-C865 CONFIRMED 900s WHPX 781.8M insns -> PB ioResult==1 spin @ 0x00CEB834; H-C866 CONFIRMED cleared PB @ 413.3M -> live NK multitasking (697.3M, C16CD_READ=1728); H-C867 CONFIRMED ROM I-fetch cache +34% (187.4M/180s WHPX); H-C868 CONFIRMED FSQHdr (0x360) qTail 0x00FC2138 (_HOpen 0xA207) ioResult=1 @ 0x000C44C4; H-C869 FALSIFIED clearing ioResult alone kept 0x000C44C4 spinning (721.4M, qHead=0x00FC2848 never dequeued); H-C870 CONFIRMED 0x000C447E polls pb->ioCmdAddr (+0x08)==0 (qHead 0x00FC2848 = GetCatInfo w/ PPC RoutineDescriptor 0xAAFE); H-C871 CONFIRMED exited 0x000C44C4 cleanly (2x FSEXIT + 2x PB_DONE), now in periodic 130M-insn FileMgr GetCatInfo loop @ 0x000C5EE6 (d0=0x15->0x16, pb=0x00FC2990); H-C872 CONFIRMED 0x000C5EE6 is CmdDone zero-fill epilogue (qHead=0x00FC2990 properly linked to qTail=0x00FC2288); H-C873 CONFIRMED 0x00FC2990 cleanly dequeued (qh->0x00FC2288); H-C874 CONFIRMED caller 0x00C964B4 drives 0x00FC2990 GetCatInfo (pb+0x30 mutated, 0x0376=0x8300); H-C875 CONFIRMED GetCatInfo dir=0x0A12 runs cleanly @ 418.1M; H-C876 CONFIRMED GetCatInfo called 752x in 2M insns (cd_delta=0, cache=1674); H-C877 CONFIRMED exact 21,438-insn infinite GetCatInfo retry (dir=0x00ED45C0, res=0xFF81 fsDSIntErr); H-C878 MISSED (Current==0x40B6E1A0 too tight); H-C879 FALSIFIED FIX[0..7] fired w/ ret=0x00FC2710, still looped 22,668 insns; H-C880 CONFIRMED 0x00FC2710 is FE02 MixedMode PPC return; H-C881 CONFIRMED broke 0x00ED45C0 loop (1x hit -> 182 native PPC samples incl 0x00CAF280/0x00CEB868); H-C882 CONFIRMED cd=1760 + caller retrying GetCatInfo(dir=1)->FFD5; H-C883 FALSIFIED dir=1/par=1/noErr still looped 17,046 insns; H-C884 CONFIRMED 0x00CAF230=ThreadsLib, 0x00CEB878=PB wrapper return; H-C885 CONFIRMED 0x00D0D20C allocates 0x21C on noErr or bne 0x00D0D2EC on err (both loop w/ r4=1); H-C886 CONFIRMED 0x00CF7148 (trsh) loops at 0x00D0D324 cmpw pb.ioDrParID vs *(r28+0x180); H-C887 CONFIRMED exited trsh loop -> C16CD_READ[1792] -> NULLBRANCH @ 0x00CB58E8 (LR=0x00CB495C); H-C888 CONFIRMED cleared 0x00CB58E8 (6x NULLTV) -> 0x40810004 (LR=0x00CF0424); H-C889 CONFIRMED 1200s PASS @ 489.8M -> C16CD_READ[1920] + 141 native PPC samples; H-C890 CONFIRMED 2400s WHPX PASS @ 1.005B insns, C16CD_READ[2560], active pwpc Extension loading!; H-C891 3600s WHPX 1.49B insns (0.413M/s), found exact 5.2M/read reload loop on ISO 0x00370800 (MemoryHeap) -> 0x00F882D0 (C16CD_READ[2560..2656]); H-C892 CONFIRMED 0x00370800 loaded @ idx=1692 (0x00CB1B30) & idx=1844 (0x00F882D0); H-C893 CONFIRMED 0x00F8C088 called w/ r29=NULL (reads low-mem 0x34/0x38); 0x00370800 reloads alongside r24=0x00014388 pwpc CFM loop; H-C894 FALSIFIED returning -1 identical to 0 through 1.005B (C16CD_READ[2560]); next probe CFM caller at idx>=2560; H-C895 CONFIRMED C16 ALREADY loading real 1.9MB Finder (0x02CBEE00->0x00D97570) in 8-read/41.2M-insn relaunch loop!; H-C896 CONFIRMED real Finder executes @ 0x00EC7DC0 (876.4M)! Hits -21/-192/-32/-50/-128 right after; H-C897 CONFIRMED Finder executes cleanly through 0x00F17CD4/0x00DBD94C (valid heap ptrs); FB probe needs g_C16PostMmArm gate; H-C898 TESTING gated FB probe + last-16 Finder blr ring @ cd=2557) handler) dump) must print `C16D_DONE` and additionally emit: (1) `C16D_APC` lines for the last 128 `r24` changes pairing `g_C16AllR24` with the already-recorded `g_C16AllPc`, `g_C16AllLr`, and `g_C16AllSp` at each change; (2) `C16FT_HDR` + `C16FT` lines dumping (oldest-to-newest) the 8192-entry file-scope pre-instruction PPC trace ring (captured at the main PPC loop top whenever `g_C16PostMmArm != 0`, storing `Pc, Instr, r24, r27, r1, r16, Lr, Cr, Ctr`) immediately prior to the first post-`g_C16VmdChk` `r24==0x40874070` `C16D_DONE`. Run must terminate with no orphan `qemu-system-x86_64` process.

- **H-C898 / H-C899 (C16 Step 218-219):** `H-C898` confirmed `fb=0` through `903.02M` and `31,127` Finder `blr`s ending at IO completion `0x00DB0D48 -> 0x00DA7F98` (`r3=-1`) before `0x02E91400`. `H-C899` probes `0x00DA7F18` (`GetThreadStateGivenTaskRef`) and the last 16 negative Finder `blr` returns (`-1..-999`).

- **H-C900 (C16 Step 220):** `H-C899` showed `GetThreadStateGivenTaskRef` returns `noErr` (`st=2`) and `ERR[0..13]` were coord math/iterator sentinels. `H-C900` traps Finder `Throw` (`0x00F0CF44`), `SysError` (`0x00F128B0`), and `ExitToShell` (`0x00F12988`) to pinpoint the exact abort/relaunch reason.

- **H-C901 (C16 Step 221):** `H-C900` proved `Finder` never called `ExitToShell`/`SysError` (`throws=1` benign `-43`, `tsg=36` all `noErr`, `fb=0`). `H-C901` snapshots low-mem video globals (`0x0824`/`0x08A4`/`0x08A8`/`0x0CC8`/`0x0BAA`/`0x02B6`) at `140M`/`150M` before wiring `C16` display init.

- **H-C901 / H-C902 (C16 Step 221-222):** `H-C901` discovered real Mac OS 9 `ScrnBase=0x0000BF20`, `MainDevice=DeviceList=TheGDevice=0x00005BE4`, `ExpandMem=0x00005C20` (`boot 3` already initialized a display buffer in low RAM, NOT `0x18000000`). `H-C902` inspects `GDevice`/`PixMap` and checks for drawn pixels at `150M`/`200M`.

- **H-C902 / H-C903 (C16 Step 222-223):** `H-C902` proved Mac OS 9 fell back to a dummy `32x32` 1-bit `GDevice`/`PixMap` at `0x0000BF20` (`gd=0x0000BBD0`, `pm=0x0000BFB0`, `128 B` total). `H-C903` retargets that live `GDevice`/`PixMap`/`ScrnBase` to `0x18000000` (`1024x768x32` RGBDirect) at `140M` and checks for real guest drawing at `150M`/`200M`.

- **H-C903 / H-C904 (C16 Step 223-224):** `H-C903` (`1428937`) rendered authentic Mac OS 9.2.2 cursor, CD wallpaper, "Welcome to Mac OS 9.2" graphic, and advancing loading bar in live QEMU (`315.5M`, zero crashes). `H-C904` adds a host-only grey background + rotating loading wheel until first guest pixel, then tests through to real `Finder` desktop.

- **H-C905 (C16 Step 225):** `H-C904` passed `1,030.75M` insns in `1614s` (`0.639M/s`, zero crashes) with pre-boot spinner handing off at `220M`. `H-C905` strips dead write probes and adds an MRU `g_LastWrRegion` cache + SCC bitmask gate in `PpcDefaultWriteByte`.

- **H-C906 (C16 Step 226):** `H-C905` (`ca9f2b0`) hit `197.80M` in `180s` (`1.099M/s`, `C16NKBANK[SNAP]` @ `t+23s`). `H-C906` strips dead legacy probes from `PpcMmuWriteByte`.

- **H-C907 (C16 Step 227):** Throttles `PPCSAMPLE` and `TRAIL` serial UART output to every `4.19M` insns (`& 0x3FFFFFu`).

- **H-C909 (C16 Step 229):** Adds a 256-entry direct-mapped ITLB+DTLB cache with O(1) generation-counter invalidation in `PpcTranslateEffective` (major speedup under `MSR[DR]`/`MSR[IR]`).

## C17 - Authentic Mac OS 9.2.2 Finder Desktop & Interactive Event Loop

**Status:** OPEN (opened after C16 closure at `H-C909`).

**Goal:** Complete Extensions loading and render the real, unmodified Mac OS 9.2.2 `Finder` desktop on the host GOP via `0x18000000` (menu bar, volume/desktop icons, live event loop with no reload cycle), followed by real mouse/keyboard input and UEFI `Block I/O` disk support.

**Exit criteria:**
- Real `Finder` renders desktop background, menu bar, and CD/volume icon(s) directly to `0x18000000`.
- `Finder` stays in its live event loop without Process Manager reload cycling or `GUEST STOP`.
- Zero fake host desktop/menu placeholders.
- **H-C910 (C17 Step 1):** Live run of `73c5352` reached the real Mac OS 9.2.2 desktop (menu bar, rainbow Apple logo, menus, `12:00`, wallpaper) with `The application "Finder" has unexpectedly quit.` dialog. `H-C910` hooks `pos == 0x02CBEE00` dynamically (using `buf` as runtime base) to pinpoint why `Finder` unexpectedly quit.
- **H-C910 / H-C911 (C17 Step 1-2):** `H-C910` (656s) caught `Finder` loading at `402.14M` (`base=0x00CDCE20`) and reloading at `477.59M` (`52,080` `blr`s, 1 benign `-43`, `exit=0`, `wild=0`). `H-C911` captures the last 16 `Finder` `blr`s and 68K `_ExitToShell`/`_SysError` traps before `477.59M`.
- **H-C912 / H-C913 (C17 Step 3-4):** `H-C912` (608s) proved `0x000B3210` is literally `moveq #12,d0; _SysError; rts` (`dsCoreErr`, `d1=0xA193`). `H-C913` dumps 68K `A7` (`r23`) and `*(A7)` to find the exact caller.
- **H-C914 (C17 Step 5):** `H-C913` confirmed both `_SysError(12)` calls (`462.54M`, `469.08M`) have `r24=0x000B3212`, `d1=0xA193` (`_Microseconds`). `H-C914` skips `_SysError(12)` at `0x000B3212` to `0x000B3214` (`rts`, `d0=0`) and checks if `Finder` stays alive past `477.59M`.
- **C17 Desktop Verified (`H-C914`):** Live QEMU window rendered full authentic Mac OS 9.2.2 desktop with Trash can, `Power Mac G4 Install` disc icon, and open Finder window showing `Applications (Mac OS 9)` subfolder (no `Finder` quit dialog). Remaining C17 scope: live mouse/keyboard IO control and UEFI `Block I/O` disk support.
- **C17 Bare-Metal Verified:** Booted authentic Mac OS 9.2.2 from a real USB 3.0 DVD-ROM on real x86_64 UEFI hardware to the real desktop (~1 hr). Next: bare-metal speed (dirty-gated GOP blit, DVD sector cache, decoded-insn cache / x86_64 JIT) and real ADB/cursor/EventMgr input hook.
