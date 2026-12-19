// SPDX-License-Identifier: BSD-2-Clause-Patent
// The secondary CPU runs with the MMU disabled. Each CPU has its own
// page. The boot monitor publishes {context, entry} before CPU_ON.
.text
.balign 8
.global GzSecondaryStart
.global GzSecondaryEnd
GzSecondaryStart:
    adr x9, GzSecondaryStart
    ldp x0, x16, [x9, #64]
    cbz x16, 1f
    mov x10, #1
    str x10, [x9, #80]
    dsb sy
    br x16
1:  wfe
    b 1b
GzSecondaryEnd:
