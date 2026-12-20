// SPDX-License-Identifier: BSD-2-Clause-Patent
// Publish a per-CPU idle sequence in the spare half of each handoff slot.
// Only the flat eight-processor guest uses this layout.
.text
    mrs x9, mpidr_el1
    and x9, x9, #7
    adrp x10, slots
    add x10, x10, #0x220
    add x10, x10, x9, lsl #6
    ldr w11, [x10]
    add w11, w11, #1
    str w11, [x10]
    stp x19, x20, [sp, #-64]!
