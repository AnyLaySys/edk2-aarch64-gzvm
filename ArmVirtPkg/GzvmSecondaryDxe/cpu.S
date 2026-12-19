// SPDX-License-Identifier: BSD-2-Clause-Patent
// CPU_ON for this 8 vCPU guest only. x15 is the original PSCI conduit.
.text
    cmp x1, #7
    b.hi original
    cbz x1, original
    adrp x9, ctrl
    ldr x9, [x9,#0xf8]
    cbz x9, original
    ldr w10,[x9,#0xf4]
    cmp w10,#0x82b
    b.ne publish
    bic w10,w10,#0x20
    str w10,[x9,#0xf4]
publish:
    adrp x9, slots
    add x9,x9,#0x200
    add x9,x9,x1,lsl #6
    stp x3,x2,[x9]
    dc cvac,x9
    dsb sy
    mov x2,#0xfee00000
    add x2,x2,x1,lsl #12
    mov x3,xzr
original:
    br x15
