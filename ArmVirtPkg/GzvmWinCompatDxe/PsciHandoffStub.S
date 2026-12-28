// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Dynamic PSCI CPU_ON context_id=0 handoff stubs for Windows ARM64 on GenieZone.
//
// MT6991 gz.img rejects HVC PSCI_CPU_ON (0xC4000003) with -2 whenever x3
// (context_id) is non-zero. These two tiny stubs bypass the restriction
// without touching ACPI FADT/MADT (so one unified FD boots both Linux & Windows):
//
//  1. GzPsciCpuOnStub (in ntoskrnl .text padding, replaces `BLR X15` at
//     HalpPsciStartProcessor): writes {context_id, entry_pa} into ntoskrnl's
//     own non-paged RW .data/CACHEALI padding slot via PC-relative ADRP+ADD,
//     flushes it to PoC (`dc cvac`), substitutes x2 = ApStubPa[cpu] and x3 = 0,
//     and tail-calls `BR X15`.
//
//  2. GzPsciApStub (in EfiReservedMemoryType, 4 KiB per vCPU, entered at EL1
//     with MMU off and x0 = 0): reads the physical address of its slot from
//     [page + 0x40], loads {x0 = real context_id, x16 = real Windows entry_pa},
//     writes a read-only ack at [page + 0x50], and jumps `BR X16`.

.text
.balign 8
.global GzPsciApStubStart
.global GzPsciApStubEnd
.global GzPsciCpuOnStubStart
.global GzPsciCpuOnPatchAdrp
.global GzPsciCpuOnPatchAdd
.global GzPsciCpuOnApBase
.global GzPsciCpuOnStubEnd

GzPsciApStubStart:
    adr     x9, GzPsciApStubStart
    ldr     x10, [x9, #0x40]        // x10 = PA of Slot[cpu] in ntoskrnl .data
    dsb     sy
    ldp     x0, x16, [x10]          // x0 = real context_id, x16 = real entry_pa
    cbz     x16, 1f
    mov     x11, #1
    str     x11, [x9, #0x50]        // read-only ack marker
    dsb     sy
    ic      iallu
    dsb     sy
    isb
    br      x16
1:
    wfe
    b       1b
GzPsciApStubEnd:

.balign 8
GzPsciCpuOnStubStart:
    // Entry: x0=0xC4000003, x1=MPIDR, x2=entry_pa, x3=context_id, x15=conduit
    and     x9, x1, #0xFF           // linear cpu index (Aff0)
    cbz     x9, .Lpsci_orig
    cmp     x9, #15
    b.hi    .Lpsci_orig
GzPsciCpuOnPatchAdrp:
    nop                             // Patched -> ADRP x10, <SlotTablePage>
GzPsciCpuOnPatchAdd:
    nop                             // Patched -> ADD  x10, x10, #<SlotTableOff>
    add     x10, x10, x9, lsl #6    // x10 = &Slot[idx] (64B stride)
    stp     x3, x2, [x10]           // Slot[idx] = { context_id, entry_pa }
    dc      cvac, x10               // Clean to PoC for MMU-off secondary CPU
    dsb     sy
    ldr     x2, GzPsciCpuOnApBase
    add     x2, x2, x9, lsl #12     // x2 = ApBasePa + idx * 4096
    mov     x3, xzr                 // context_id = 0
.Lpsci_orig:
    br      x15
.balign 8
GzPsciCpuOnApBase:
    .quad   0                       // Patched -> mPsciApBase
GzPsciCpuOnStubEnd:
