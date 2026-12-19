/** @file
*
*  Copyright (c) 2011-2023, Arm Limited. All rights reserved.
*
*  SPDX-License-Identifier: BSD-2-Clause-Patent
*
**/

#include <PiPei.h>
#include <Pi/PiBootMode.h>

#include <Library/PrePiLib.h>
#include <Library/PrintLib.h>
#include <Library/PrePiHobListPointerLib.h>
#include <Library/TimerLib.h>
#include <Library/PerformanceLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/PcdLib.h>

#include <Ppi/GuidedSectionExtraction.h>
#include <Ppi/ArmMpCoreInfo.h>

#include "PrePi.h"

VOID
PrePiMain (
  IN  UINTN   UefiMemoryBase,
  IN  UINTN   StacksBase,
  IN  UINT64  StartTimeStamp
  )
{
  EFI_HOB_HANDOFF_INFO_TABLE  *HobList;
  EFI_STATUS                  Status;
  CHAR8                       Buffer[100];
  UINTN                       CharCount;
  UINTN                       StacksSize;

  // Initialize the architecture specific bits
  ArchInitialize ();

  // Declare the PI/UEFI memory region
  HobList = HobConstructor (
              (VOID *)UefiMemoryBase,
              FixedPcdGet32 (PcdSystemMemoryUefiRegionSize),
              (VOID *)UefiMemoryBase,
              (VOID *)StacksBase // The top of the UEFI Memory is reserved for the stacks
              );
  PrePeiSetHobList (HobList);

  // SEC phase needs to run library constructors by hand.
  ProcessLibraryConstructorList ();

  // Initialize MMU and Memory HOBs (Resource Descriptor HOBs)
  Status = MemoryPeim (UefiMemoryBase, FixedPcdGet32 (PcdSystemMemoryUefiRegionSize));
  ASSERT_EFI_ERROR (Status);

  // Initialize the Serial Port
  SerialPortInitialize ();
  CharCount = AsciiSPrint (
                Buffer,
                sizeof (Buffer),
                "UEFI firmware (version %s built at %a on %a)\n\r",
                (CHAR16 *)PcdGetPtr (PcdFirmwareVersionString),
                __TIME__,
                __DATE__
                );
  SerialPortWrite ((UINT8 *)Buffer, CharCount);

  //
  // crosvm variant only: report the EL1 ID registers the firmware actually
  // sees.  crosvm on GenieZone writes masked ID_AA64* values to the boot vCPU,
  // but this GZ firmware instance may ignore those writes; comparing this line
  // with the intended mask shows whether the guest sees the masked values or
  // the raw host values (relevant to the Windows PMU/PMCCNTR risk).
  //
  if (FixedPcdGetBool (PcdCrosvmIdDiagnostics)) {
    UINT64  Pfr0;
    UINT64  Pfr1;
    UINT64  Dfr0;
    UINT64  Mmfr0;
    UINT64  Midr;
    UINT64  Ctr;
    CHAR8   IdBuffer[256];

    __asm__ volatile ("mrs %0, id_aa64pfr0_el1" : "=r" (Pfr0));
    __asm__ volatile ("mrs %0, id_aa64pfr1_el1" : "=r" (Pfr1));
    __asm__ volatile ("mrs %0, id_aa64dfr0_el1" : "=r" (Dfr0));
    __asm__ volatile ("mrs %0, id_aa64mmfr0_el1" : "=r" (Mmfr0));
    __asm__ volatile ("mrs %0, midr_el1" : "=r" (Midr));
    __asm__ volatile ("mrs %0, ctr_el0" : "=r" (Ctr));

    CharCount = AsciiSPrint (
                  IdBuffer,
                  sizeof (IdBuffer),
                  "ID_AA64PFR0_EL1=0x%016lx ID_AA64PFR1_EL1=0x%016lx ID_AA64DFR0_EL1=0x%016lx ID_AA64MMFR0_EL1=0x%016lx MIDR_EL1=0x%016lx CTR_EL0=0x%016lx\n",
                  Pfr0,
                  Pfr1,
                  Dfr0,
                  Mmfr0,
                  Midr,
                  Ctr
                  );
    SerialPortWrite ((UINT8 *)IdBuffer, CharCount);
  }

  // Create the Stacks HOB (reserve the memory for all stacks)
  StacksSize = PcdGet32 (PcdCPUCorePrimaryStackSize);
  BuildStackHob (StacksBase, StacksSize);

  // TODO: Call CpuPei as a library
  BuildCpuHob (ArmGetPhysicalAddressBits (), PcdGet8 (PcdPrePiCpuIoSize));

  // Set the Boot Mode
  SetBootMode (BOOT_WITH_FULL_CONFIGURATION);

  // Initialize Platform HOBs (CpuHob and FvHob)
  Status = PlatformPeim ();
  ASSERT_EFI_ERROR (Status);

  // Now, the HOB List has been initialized, we can register performance information
  PERF_START (NULL, "PEI", NULL, StartTimeStamp);

  // Assume the FV that contains the SEC (our code) also contains a compressed FV.
  Status = DecompressFirstFv ();
  ASSERT_EFI_ERROR (Status);

  // Load the DXE Core and transfer control to it
  Status = LoadDxeCoreFromFv (NULL, SIZE_128KB);
  ASSERT_EFI_ERROR (Status);
}

VOID
CEntryPoint (
  IN  UINTN  MpId,
  IN  UINTN  UefiMemoryBase,
  IN  UINTN  StacksBase
  )
{
  UINT64  StartTimeStamp;

  if (PerformanceMeasurementEnabled ()) {
    // We cannot call yet the PerformanceLib because the HOB List has not been initialized
    StartTimeStamp = GetPerformanceCounter ();
  } else {
    StartTimeStamp = 0;
  }

  // Data Cache enabled on Primary core when MMU is enabled.
  ArmDisableDataCache ();
  // Invalidate instruction cache
  ArmInvalidateInstructionCache ();
  // Enable Instruction Caches on all cores.
  ArmEnableInstructionCache ();

  PrePiMain (UefiMemoryBase, StacksBase, StartTimeStamp);

  // DXE Core should always load and never return
  ASSERT (FALSE);
}
