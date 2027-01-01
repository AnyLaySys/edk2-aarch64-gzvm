/** @file
  Differentiated System Description Table Fields (DSDT)

  Copyright (c) 2021 - 2022, ARM Ltd. All rights reserved.<BR>
    SPDX-License-Identifier: BSD-2-Clause-Patent

**/

DefinitionBlock ("DsdtTable.aml", "DSDT", 2, "ARMLTD", "ARM-KVMT", 1) {
  Scope (_SB) {
#ifdef GZVM_CPPC
    // System-wide capabilities, independent of the PCI host bridge _OSC.
    Method (_OSC, 4, Serialized) {
      If (SizeOf (Arg3) < 4) {
        Return (Buffer (4) { 0x02 })
      }
      CreateDWordField (Arg3, Zero, STAT)
      If (Arg0 != ToUUID ("0811B06E-4A27-44F9-8D60-3CBBC22E7B48")) {
        STAT |= 0x04
      } ElseIf (Arg1 != One) {
        STAT |= 0x08
      } ElseIf ((Arg2 != 2) || (SizeOf (Arg3) < 8)) {
        STAT |= 0x02
      } Else {
        CreateDWordField (Arg3, 4, SUPP)
        // CPPC, CPPC v2, flexible CPPC register address spaces.
        Local0 = SUPP & 0x4060
        If (Local0 != SUPP) {
          STAT |= 0x10
          SUPP = Local0
        }
      }
      Return (Arg3)
    }
#endif
  } // Scope (_SB)
}
