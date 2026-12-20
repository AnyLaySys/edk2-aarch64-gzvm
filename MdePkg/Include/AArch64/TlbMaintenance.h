/** @file
  Select the scope of EL1 translation maintenance for assembly routines.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#pragma once

// A virtual CPU may migrate between the page table store, TLBI and
// subsequent instruction fetch. Order the store and invalidate on all
// PEs in the inner shareable domain when requested by the platform.
#ifdef ARM_TLBI_INNER_SHAREABLE
#define ARM_TLBI_VAAE1    vaae1is
#define ARM_TLBI_VMALLE1  vmalle1is
#define ARM_TLBI_DSB      ish
#define ARM_TLBI_DSB_ST   ishst
#else
#define ARM_TLBI_VAAE1    vaae1
#define ARM_TLBI_VMALLE1  vmalle1
#define ARM_TLBI_DSB      nsh
#define ARM_TLBI_DSB_ST   nshst
#endif
