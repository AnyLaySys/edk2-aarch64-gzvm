/** @file
*
*  Copyright (c) 2011-2014, ARM Limited. All rights reserved.
*  Copyright (c) 2014, Linaro Limited. All rights reserved.
*
*  SPDX-License-Identifier: BSD-2-Clause-Patent
*
**/

#include <PiPei.h>

#include <Library/ArmMmuLib.h>
#include <Library/ArmVirtMemInfoLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/CacheMaintenanceLib.h>

VOID
BuildMemoryTypeInformationHob (
  VOID
  );

VOID
InitMmu (
  VOID
  )
{
  ARM_MEMORY_REGION_DESCRIPTOR  *MemoryTable;
  VOID                          *TranslationTableBase;
  UINTN                         TranslationTableSize;
  RETURN_STATUS                 Status;

  // Get Virtual Memory Map from the Platform Library
  ArmVirtGetMemoryMap (&MemoryTable);

  // Note: Because we called PeiServicesInstallPeiMemory() before to call InitMmu() the MMU Page Table resides in
  //      DRAM (even at the top of DRAM as it is the first permanent memory allocation)
  Status = ArmConfigureMmu (MemoryTable, &TranslationTableBase, &TranslationTableSize);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Error: Failed to enable MMU\n"));
  }
}

STATIC
VOID
BuildSystemMemoryResourceHob (
  IN EFI_PHYSICAL_ADDRESS        BaseAddress,
  IN UINT64                      Length,
  IN EFI_RESOURCE_ATTRIBUTE_TYPE ResourceAttributes
  )
{
  UINT64  Top;

  if (Length == 0) {
    return;
  }

  Top = BaseAddress + Length;

  if (Top - 1 > MAX_ALLOC_ADDRESS) {
    BuildResourceDescriptorHob (
      EFI_RESOURCE_SYSTEM_MEMORY,
      ResourceAttributes,
      BaseAddress,
      (UINT64)MAX_ALLOC_ADDRESS - BaseAddress + 1
      );
    BuildResourceDescriptorHob (
      EFI_RESOURCE_SYSTEM_MEMORY,
      ResourceAttributes,
      (UINT64)MAX_ALLOC_ADDRESS + 1,
      Top - MAX_ALLOC_ADDRESS - 1
      );
  } else {
    BuildResourceDescriptorHob (
      EFI_RESOURCE_SYSTEM_MEMORY,
      ResourceAttributes,
      BaseAddress,
      Length
      );
  }
}

EFI_STATUS
EFIAPI
MemoryPeim (
  IN EFI_PHYSICAL_ADDRESS  UefiMemoryBase,
  IN UINT64                UefiMemorySize
  )
{
  EFI_RESOURCE_ATTRIBUTE_TYPE  ResourceAttributes;
  UINT64                       SystemMemoryBase;
  UINT64                       SystemMemoryTop;
  UINT64                       SystemMemorySize;
  UINT64                       FdBase;
  UINT64                       FdSize;
  UINT64                       FdTop;
  VOID                         *Hob;

  // Ensure PcdSystemMemorySize has been set
  ASSERT (PcdGet64 (PcdSystemMemorySize) != 0);

  SystemMemorySize = PcdGet64 (PcdSystemMemorySize);

  Hob = GetFirstGuidHob (&gArmVirtSystemMemorySizeGuid);
  if (Hob != NULL) {
    SystemMemorySize = *(UINT64 *)GET_GUID_HOB_DATA (Hob);
  }

  //
  // Now, the permanent memory has been installed, we can call AllocatePages()
  //
  ResourceAttributes = (
                        EFI_RESOURCE_ATTRIBUTE_PRESENT |
                        EFI_RESOURCE_ATTRIBUTE_INITIALIZED |
                        EFI_RESOURCE_ATTRIBUTE_WRITE_BACK_CACHEABLE |
                        EFI_RESOURCE_ATTRIBUTE_TESTED
                        );

  SystemMemoryBase = PcdGet64 (PcdSystemMemoryBase);
  SystemMemoryTop  = SystemMemoryBase + SystemMemorySize;
  FdBase           = PcdGet64 (PcdFdBaseAddress);
  FdSize           = FixedPcdGet32 (PcdFdSize);
  FdTop            = FdBase + FdSize;

  //
  // When the firmware image is loaded inside DRAM (the crosvm/DroidVM variant
  // boots the FD as an arm64 Linux Image at 0x80000000), the FD range is not
  // usable system memory.  Exclude it from the resource HOBs so DXE cannot
  // hand the running firmware image out to an allocator; QEMU/GZVM keeps the
  // FD at address 0 and takes the unchanged single-range path.
  //
  if ((FdSize != 0) &&
      (FdTop > FdBase) &&
      (FdBase >= SystemMemoryBase) &&
      (FdBase < SystemMemoryTop))
  {
    if (FdBase > SystemMemoryBase) {
      BuildSystemMemoryResourceHob (
        SystemMemoryBase,
        FdBase - SystemMemoryBase,
        ResourceAttributes
        );
    }

    if (FdTop < SystemMemoryTop) {
      BuildSystemMemoryResourceHob (
        FdTop,
        SystemMemoryTop - FdTop,
        ResourceAttributes
        );
    }
  } else {
    BuildSystemMemoryResourceHob (
      SystemMemoryBase,
      SystemMemorySize,
      ResourceAttributes
      );
  }

  // Build Memory Allocation Hob
  InitMmu ();

  if (FeaturePcdGet (PcdPrePiProduceMemoryTypeInformationHob)) {
    // Optional feature that helps prevent EFI memory map fragmentation.
    BuildMemoryTypeInformationHob ();
  }

  return EFI_SUCCESS;
}
