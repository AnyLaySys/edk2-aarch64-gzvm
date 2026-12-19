/** @file

  Copyright (c) 2014-2017, Linaro Limited. All rights reserved.

  SPDX-License-Identifier: BSD-2-Clause-Patent

**/

#include <Uefi.h>
#include <Pi/PiMultiPhase.h>
#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>

// Number of Virtual Memory Map Descriptors
#define MAX_VIRTUAL_MEMORY_MAP_DESCRIPTORS  6

//
// mach-virt's core peripherals such as the UART, the GIC and the RTC are
// all mapped in the 'miscellaneous device I/O' region, which we just map
// in its entirety rather than device by device. Note that it does not
// cover any of the NOR flash banks or PCI resource windows.
//
#define MACH_VIRT_PERIPH_BASE  0x08000000
#define MACH_VIRT_PERIPH_SIZE  SIZE_128MB

/**
  Default library constructor that obtains the memory size from a PCD.

  @return  Always returns RETURN_SUCCESS

**/
RETURN_STATUS
EFIAPI
QemuVirtMemInfoLibConstructor (
  VOID
  )
{
  UINT64  Size;
  VOID    *Hob;

  Size = PcdGet64 (PcdSystemMemorySize);
  Hob  = BuildGuidDataHob (&gArmVirtSystemMemorySizeGuid, &Size, sizeof Size);
  ASSERT (Hob != NULL);

  return RETURN_SUCCESS;
}

/**
  Return the Virtual Memory Map of your platform

  This Virtual Memory Map is used by MemoryInitPei Module to initialize the MMU
  on your platform.

  @param[out]   VirtualMemoryMap    Array of ARM_MEMORY_REGION_DESCRIPTOR
                                    describing a Physical-to-Virtual Memory
                                    mapping. This array must be ended by a
                                    zero-filled entry. The allocated memory
                                    will not be freed.

**/
VOID
ArmVirtGetMemoryMap (
  OUT ARM_MEMORY_REGION_DESCRIPTOR  **VirtualMemoryMap
  )
{
  ARM_MEMORY_REGION_DESCRIPTOR  *VirtualMemoryTable;
  VOID                          *MemorySizeHob;
  UINT64                        RamBase;
  UINT64                        RamSize;
  UINT64                        FdBase;
  UINT64                        FdSize;
  BOOLEAN                       FdInsideRam;

  ASSERT (VirtualMemoryMap != NULL);

  MemorySizeHob = GetFirstGuidHob (&gArmVirtSystemMemorySizeGuid);
  ASSERT (MemorySizeHob != NULL);
  if (MemorySizeHob == NULL) {
    return;
  }

  RamBase = PcdGet64 (PcdSystemMemoryBase);
  RamSize = *(UINT64 *)GET_GUID_HOB_DATA (MemorySizeHob);
  FdBase  = PcdGet64 (PcdFdBaseAddress);
  FdSize  = FixedPcdGet32 (PcdFdSize);

  //
  // The qemu-gzvm firmware lives at address 0, outside DRAM, and the original
  // low-address mapping below assumes that.  The crosvm/DroidVM variant is
  // loaded as an arm64 Linux Image at the start of DRAM (0x80000000), so its
  // FD has to be carved out of the DRAM mapping instead: map RAM first, then
  // overlay the FD as read-only, and map the low MMIO space from 0.
  //
  FdInsideRam = (FdBase >= RamBase) &&
                (FdBase < (RamBase + RamSize)) &&
                (FdSize != 0) &&
                (FdBase <= (RamBase + RamSize) - FdSize);

  VirtualMemoryTable = AllocatePool (
                         sizeof (ARM_MEMORY_REGION_DESCRIPTOR) *
                         MAX_VIRTUAL_MEMORY_MAP_DESCRIPTORS
                         );

  if (VirtualMemoryTable == NULL) {
    DEBUG ((DEBUG_ERROR, "%a: Error: Failed AllocatePool()\n", __func__));
    return;
  }

  VirtualMemoryTable[0].PhysicalBase = PcdGet64 (PcdSystemMemoryBase);
  VirtualMemoryTable[0].VirtualBase  = VirtualMemoryTable[0].PhysicalBase;
  VirtualMemoryTable[0].Length       = *(UINT64 *)GET_GUID_HOB_DATA (MemorySizeHob);
  VirtualMemoryTable[0].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK;

  DEBUG ((
    DEBUG_INFO,
    "%a: Dumping System DRAM Memory Map:\n"
    "\tPhysicalBase: 0x%lX\n"
    "\tVirtualBase: 0x%lX\n"
    "\tLength: 0x%lX\n",
    __func__,
    VirtualMemoryTable[0].PhysicalBase,
    VirtualMemoryTable[0].VirtualBase,
    VirtualMemoryTable[0].Length
    ));

  // Memory mapped peripherals (UART, RTC, GIC, virtio-mmio, etc)
  VirtualMemoryTable[1].PhysicalBase = MACH_VIRT_PERIPH_BASE;
  VirtualMemoryTable[1].VirtualBase  = MACH_VIRT_PERIPH_BASE;
  VirtualMemoryTable[1].Length       = MACH_VIRT_PERIPH_SIZE;
  VirtualMemoryTable[1].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;

  // Map the fixed boot ROM as normal executable, read-only memory.  When the
  // FD is inside DRAM this entry is applied after the DRAM entry above and
  // splits it so the firmware image stays read-only.
  VirtualMemoryTable[2].PhysicalBase = FdBase;
  VirtualMemoryTable[2].VirtualBase  = VirtualMemoryTable[2].PhysicalBase;
  VirtualMemoryTable[2].Length       = FdSize;
  VirtualMemoryTable[2].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_WRITE_BACK_RO;

  // Low address space before the peripherals.  If the boot ROM is at address
  // 0 this starts after it; if the boot ROM is inside DRAM, the whole low
  // range is device-like (it contains the crosvm simplefb window at
  // 0x50000000, the GIC, UART, PCI ECAM/MMIO and other low MMIO).
  if (FdInsideRam) {
    VirtualMemoryTable[3].PhysicalBase = 0;
  } else {
    VirtualMemoryTable[3].PhysicalBase = FdBase + FdSize;
  }

  VirtualMemoryTable[3].VirtualBase = VirtualMemoryTable[3].PhysicalBase;
  VirtualMemoryTable[3].Length      = MACH_VIRT_PERIPH_BASE -
                                      VirtualMemoryTable[3].PhysicalBase;
  VirtualMemoryTable[3].Attributes  = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;

  // GZVM/PCI peripherals below RAM base but above MACH_VIRT_PERIPH.
  // Covers PCI MMIO 0x10000000+, PCI ECAM, flash, and other device regions.
  VirtualMemoryTable[4].PhysicalBase = MACH_VIRT_PERIPH_BASE + MACH_VIRT_PERIPH_SIZE;
  VirtualMemoryTable[4].VirtualBase  = VirtualMemoryTable[4].PhysicalBase;
  VirtualMemoryTable[4].Length       = PcdGet64 (PcdSystemMemoryBase) -
                                       (MACH_VIRT_PERIPH_BASE + MACH_VIRT_PERIPH_SIZE);
  VirtualMemoryTable[4].Attributes   = ARM_MEMORY_REGION_ATTRIBUTE_DEVICE;

  // End of Table
  ZeroMem (&VirtualMemoryTable[5], sizeof (ARM_MEMORY_REGION_DESCRIPTOR));

  *VirtualMemoryMap = VirtualMemoryTable;
}
