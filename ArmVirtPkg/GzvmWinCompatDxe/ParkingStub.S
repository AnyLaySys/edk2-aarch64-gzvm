// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// ACPI Parking Protocol v1 secondary CPU parking stub for GenieZone (GZVM).
// Entered at EL1 with MMU disabled, DAIF masked, context_id = 0.
// Per-CPU parameter block resides at +0x100 from GzParkingStubStart:
//   +0x100: UINT64 MailboxPa
//   +0x108: UINT64 GicrRdBase
//   +0x110: UINT32 AcpiProcessorUid

.text
.balign 8
.global GzParkingStubStart
.global GzParkingStubEnd
.global GzPsciCpuOnHvc

GzParkingStubStart:
    msr     daifset, #0xf
    adr     x19, GzParkingStubStart
    ldr     x20, [x19, #0x100]      // x20 = MailboxPa
    ldr     x21, [x19, #0x108]      // x21 = GicrRdBase (RD_base)
    ldr     w22, [x19, #0x110]      // w22 = AcpiProcessorUid

    // Wake this core's GICv3 Redistributor if GicrRdBase != 0
    cbz     x21, 2f
    ldr     w9, [x21, #0x14]        // GICR_WAKER
    bic     w9, w9, #0x2            // Clear ProcessorSleep
    str     w9, [x21, #0x14]
1:
    ldr     w9, [x21, #0x14]
    tbnz    w9, #2, 1b              // Wait until ChildrenAsleep == 0

    // Enable Group 1 NS SGIs 0..15 in SGI_base (RD_base + 0x10000)
    add     x23, x21, #0x10000
    mov     w9, #0xffffffff
    str     w9, [x23, #0x80]        // GICR_IGROUPR0
    mov     w9, #0x0000ffff
    str     w9, [x23, #0x100]       // GICR_ISENABLER0
    dsb     sy

2:
    // Enable GICv3 system register interface (ICC_SRE_EL1, ICC_PMR_EL1, ICC_IGRPEN1_EL1)
    mrs     x9, S3_0_C12_C12_5      // ICC_SRE_EL1
    orr     x9, x9, #1
    msr     S3_0_C12_C12_5, x9
    isb
    mov     x9, #0xff
    msr     S3_0_C4_C6_0, x9        // ICC_PMR_EL1
    mov     x9, #1
    msr     S3_0_C12_C12_7, x9      // ICC_IGRPEN1_EL1
    isb

3:
    // Check mailbox before sleeping (handles wake already posted)
    dc      ivac, x20
    dsb     sy
    ldr     w10, [x20, #0]          // ProcessorId
    ldr     x11, [x20, #8]          // JumpAddress
    cmp     w10, w22
    b.ne    4f
    cbnz    x11, 5f

4:
    wfi
    mrs     x12, S3_0_C12_C12_0     // ICC_IAR1_EL1
    cmp     x12, #1020
    b.hs    3b
    msr     S3_0_C12_C12_1, x12     // ICC_EOIR1_EL1
    isb
    b       3b

5:
    // Acknowledge release: clear JumpAddress, flush caches, pass x0 = MailboxPa
    str     xzr, [x20, #8]
    dc      civac, x20
    dsb     sy
    ic      iallu
    dsb     sy
    isb
    mov     x0, x20
    br      x11
GzParkingStubEnd:

// INT64 GzPsciCpuOnHvc (UINT64 Mpidr, UINT64 EntryPa, UINT64 ContextId)
GzPsciCpuOnHvc:
    mov     x3, x2
    mov     x2, x1
    mov     x1, x0
    movz    x0, #0x0003
    movk    x0, #0xc400, lsl #16    // PSCI_CPU_ON_64 = 0xC4000003
    hvc     #0
    ret
