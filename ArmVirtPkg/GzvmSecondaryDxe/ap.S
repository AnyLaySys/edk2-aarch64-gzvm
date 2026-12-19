// SPDX-License-Identifier: BSD-2-Clause-Patent
.text
    adr x9, .
    ldr x10,[x9,#64]
    ldp x0,x16,[x10]
    cbz x16,1f
    mov x10,#1
    str x10,[x9,#80]
    dsb sy
    br x16
1:  wfe
    b 1b
