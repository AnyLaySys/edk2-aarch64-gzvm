// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Dynamic EL0 PMU / PMCCNTR_EL0 emulation stub for Windows ARM64 on GenieZone.
// Installed at KiSynchronousException(PKTRAP_FRAME x0, PKEXCEPTION_FRAME x1)
// in executable PE section padding (within +/-128 MiB).
//
// On MT6991 GenieZone, ID_AA64DFR0_EL1 exposes PMUVer=7 while EL0 reads of
// PMCCNTR_EL0 trap to EL1 (EC=0x18 or EC=0x00), killing smss.exe / wininit.exe
// with STATUS_ILLEGAL_INSTRUCTION (0xC000001D -> BugCheck 0xC000021A).
//
// Fast path (non-EL0 or EC != 0x00 && EC != 0x18): zero stack touch, replays
// PACIBSP and jumps directly to KiSynchronousException + 4.

.text
.balign 4
.global GzPmuTrapStubStart
.global GzPmuTrapPatchOrig
.global GzPmuTrapPatchReadU32
.global GzPmuTrapStubEnd

GzPmuTrapStubStart:
    ldp     w8, w9, [x0, #0x90]     // w8 = TrapFrame->Cpsr, w9 = TrapFrame->Esr
    tst     w8, #0xC                // Only intercept EL0 (UserMode)
    b.ne    .Lorig
    lsr     w10, w9, #26            // w10 = ESR.EC
    cbz     w10, .Lslow             // EC == 0x00 (Unknown / UNDEF)
    cmp     w10, #0x18              // EC == 0x18 (Trapped MSR/MRS/System)
    b.eq    .Lslow

.Lorig:
    .inst   0xD503237F              // pacibsp (replayed original first insn)
GzPmuTrapPatchOrig:
    nop                             // Patched -> B (KiSynchronousException + 4)

.Lslow:
    stp     x29, x30, [sp, #-48]!
    stp     x19, x20, [sp, #16]
    mov     x29, sp
    mov     x19, x0                 // x19 = TrapFrame
    mov     x20, x1                 // x20 = ExceptionFrame
    str     wzr, [sp, #36]          // local u32 insn

    // Safely fetch faulting EL0 instruction via KiReadUserU32(Pc, &insn, 0)
    ldr     x0, [x19, #0x148]       // TrapFrame->Pc
    add     x1, sp, #36             // &insn
    mov     w2, #0                  // UserMode (ldtr)
GzPmuTrapPatchReadU32:
    nop                             // Patched -> BL KiReadUserU32
    cbz     w0, .Lfallback          // Fault reading user instruction -> original handler

    ldr     w8, [sp, #36]           // w8 = faulting 32-bit EL0 instruction

    // 1. MRS Xt, PMCCNTR_EL0: (w8 & 0xFFFFFFE0) == 0xD53B9D00
    and     w9, w8, #0xFFFFFFE0
    movz    w10, #0x9D00
    movk    w10, #0xD53B, lsl #16
    cmp     w9, w10
    b.ne    .Lcheck_other_pmu
    mrs     x12, cntvct_el0
    lsl     x12, x12, #6            // Monotonic cycle-like counter
    b       .Lwrite_reg

.Lcheck_other_pmu:
    // 2. Other EL0 PMU reads: S3_3_C9_C12..C15_* (0xD53B9C00..FF) & PMEV* (0xD53BE800..FF)
    and     w9, w8, #0xFFFFFC00
    movz    w10, #0x9C00
    movk    w10, #0xD53B, lsl #16
    cmp     w9, w10
    b.eq    .Lret_zero
    and     w9, w8, #0xFFFFF800
    movz    w10, #0xE800
    movk    w10, #0xD53B, lsl #16
    cmp     w9, w10
    b.eq    .Lret_zero

    // 3. EL0 PMU writes: ignore cleanly and advance PC
    and     w9, w8, #0xFFFFFC00
    movz    w10, #0x9C00
    movk    w10, #0xD51B, lsl #16
    cmp     w9, w10
    b.eq    .Ladvance_pc
    and     w9, w8, #0xFFFFF800
    movz    w10, #0xE800
    movk    w10, #0xD51B, lsl #16
    cmp     w9, w10
    b.eq    .Ladvance_pc

.Lfallback:
    mov     x0, x19
    mov     x1, x20
    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp], #48
    b       .Lorig

.Lret_zero:
    mov     x12, #0

.Lwrite_reg:
    and     w11, w8, #0x1F          // Rt = insn & 0x1F
    cmp     w11, #31
    b.eq    .Ladvance_pc            // XZR -> discard
    cmp     w11, #18
    b.hi    .Lreg_hi
    add     x13, x19, #0xA0         // TrapFrame->X[0..18]
    str     x12, [x13, w11, uxtw #3]
    b       .Ladvance_pc

.Lreg_hi:
    cmp     w11, #28
    b.hi    .Lreg_fp_lr
    sub     w13, w11, #19           // ExceptionFrame->X[19..28]
    str     x12, [x20, w13, uxtw #3]
    b       .Ladvance_pc

.Lreg_fp_lr:
    cmp     w11, #29
    b.ne    .Lreg_lr
    str     x12, [x19, #0x140]      // TrapFrame->Fp (X29)
    b       .Ladvance_pc

.Lreg_lr:
    str     x12, [x19, #0x138]      // TrapFrame->Lr (X30)

.Ladvance_pc:
    ldr     x13, [x19, #0x148]      // TrapFrame->Pc += 4
    add     x13, x13, #4
    str     x13, [x19, #0x148]

    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp], #48
    ret
GzPmuTrapStubEnd:
