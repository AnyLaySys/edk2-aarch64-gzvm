//
//  Copyright (c) 2011-2013, ARM Limited. All rights reserved.
//  Copyright (c) 2015-2016, Linaro Limited. All rights reserved.
//
//  SPDX-License-Identifier: BSD-2-Clause-Patent
//

#include <AsmMacroLib.h>

ASM_FUNC(_ModuleEntryPoint)
  // Install a safe exception table before entering any library code.
  adr   x9, _EarlyExceptionVectors
  msr   vbar_el1, x9
  isb

  // QEMU passes the DTB in x0. Keep the configured address as a fallback.
  cbnz  x0, 0f
  LDR_LIT(x0, PcdGet64 (PcdDeviceTreeInitialBaseAddress))

0:mov   x28, x0

  // The HOB list pointer is not valid until PrePiMain initializes it.
  msr   tpidr_el0, xzr

  bl    ArmEnableVFP

  // FindMemnode is C code and needs a temporary stack. DRAM starts at the
  // fixed GZVM virt-machine base; keep well clear of the DTB at its start.
  LDR_LIT(x10, PcdGet64 (PcdSystemMemoryBase))
  MOV32 (x11, 0x00800000)
  add   x10, x10, x11
  mov   sp, x10

  mov   x0, x28
  adr   x1, PcdGet64 (PcdSystemMemoryBase)
  adr   x2, PcdGet64 (PcdSystemMemorySize)
  bl    ASM_PFX(FindMemnode)
  cbz   x0, _NeverReturn

  // Publish the DTB address to the SEC/PrePi libraries.
  adr   x8, PcdGet64 (PcdDeviceTreeInitialBaseAddress)
  str   x28, [x8]

  bl    ASM_PFX(ArmReadMpidr)
  mov   x20, x0

_SetupStackPosition:
  LDR_LIT(x1, PcdGet64 (PcdSystemMemoryBase))
  LDR_LIT(x2, PcdGet64 (PcdSystemMemorySize))
  sub   x2, x2, #1
  add   x1, x1, x2

  //
  // crosvm loads the firmware as an arm64 Linux Image and places the device
  // tree at the *end* of RAM (FdtPosition::End), where PrePi's stack would
  // normally live.  Keep the stack (and the UEFI permanent-memory region that
  // ends with it) below the tree when the tree is within the top 8MB, so
  // PrePiMain does not overwrite the FDT before PlatformPeim copies it.
  // QEMU/GZVM places the DTB at the start of RAM, so this does not trigger
  // there.
  //
  MOV32 (x3, 0x00800000)
  sub   x3, x1, x3
  cmp   x28, x3
  b.lo  0f
  sub   x1, x28, #1
0:
  LDR_LIT(x2, PcdGet64 (PcdFdBaseAddress))
  MOV32 (w3, FixedPcdGet32 (PcdFdSize) - 1)
  add   x3, x3, x2

  MOV32 (x4, FixedPcdGet32 (PcdSystemMemoryUefiRegionSize))

  subs  x0, x1, x3
  b.mi  _SetupStack
  cmp   x0, x4
  b.ge  _SetupStack
  mov   x1, x2

_SetupStack:
  adds  x21, x1, #1
  b.cs  _SetupOverflowStack
  mov   x1, x21
  b     _GetBaseUefiMemory

_SetupOverflowStack:
  and   x1, x1, ~EFI_PAGE_MASK

_GetBaseUefiMemory:
  sub   x21, x1, x4
  mov   sp, x1

  MOV32 (x2, FixedPcdGet32 (PcdCPUCorePrimaryStackSize))
  sub   x22, x1, x2

  mov   x0, x20
  mov   x1, x21
  mov   x2, x22
  mov   x29, xzr
  bl    ASM_PFX(CEntryPoint)

_NeverReturn:
  wfe
  b     _NeverReturn

.macro EARLY_EXCEPTION_ENTRY
0:wfe
  b     0b
  .balign 128
.endm

.balign 2048
_EarlyExceptionVectors:
  .rept 16
  EARLY_EXCEPTION_ENTRY
  .endr
