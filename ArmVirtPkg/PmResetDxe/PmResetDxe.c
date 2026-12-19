/** @file
  Advertise the crosvm/DroidVM PmReset controller in the ACPI FADT.

  crosvm (GenieZone/Gunyah) emulates a tiny reduced-hardware power/reset
  device at 0x5000:

    +0x00 SLEEP_CONTROL_REG  write with SLP_EN (bit 5) -> power off (S5)
    +0x04 SLEEP_STATUS_REG   reads as 0
    +0x08 RESET_REG          write 0x42 -> warm reset

  Windows-on-ARM is an ACPI-only guest and uses the FADT reset/S5 registers
  rather than PSCI for restart and shutdown, so the crosvm firmware variant
  sets PcdPmResetBase=0x5000 and this driver adds the FADT flags/registers at
  ReadyToBoot (after DynamicTablesPkg has installed FADT).

  The qemu-gzvm variant keeps PcdPmResetBase=0: GZVM has no PmReset device and
  its FADT must stay unchanged (PSCI only).

  The register layout and reset value match DroidVM's edk2-gunyah
  ArmFadtGenerator patch and crosvm devices/src/pmreset.rs.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <IndustryStandard/Acpi65.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>
#include <Protocol/AcpiSystemDescriptionTable.h>

#define PMRESET_SLEEP_CONTROL_OFFSET  0x00
#define PMRESET_SLEEP_STATUS_OFFSET   0x04
#define PMRESET_RESET_OFFSET          0x08
#define PMRESET_RESET_VALUE           0x42

STATIC EFI_EVENT  mReadyToBootEvent;

/**
  Patch the installed FADT so an ACPI-only guest can power off and reset
  through crosvm's PmReset device.
**/
STATIC
VOID
PatchFadt (
  VOID
  )
{
  EFI_ACPI_SDT_PROTOCOL                      *Sdt;
  EFI_ACPI_SDT_HEADER                        *Table;
  EFI_ACPI_TABLE_VERSION                     Version;
  EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE  *Fadt;
  EFI_STATUS                                 Status;
  UINTN                                      Index;
  UINTN                                      TableKey;
  UINT64                                     Base;

  Base = PcdGet64 (PcdPmResetBase);
  if (Base == 0) {
    return;
  }

  Status = gBS->LocateProtocol (&gEfiAcpiSdtProtocolGuid, NULL, (VOID **)&Sdt);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "%a: ACPI SDT protocol unavailable: %r\n", __func__, Status));
    return;
  }

  Fadt = NULL;
  for (Index = 0; !EFI_ERROR (Sdt->GetAcpiTable (Index, &Table, &Version, &TableKey)); Index++) {
    if (Table->Signature == EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE) {
      Fadt = (EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE *)Table;
      break;
    }
  }

  if (Fadt == NULL) {
    DEBUG ((DEBUG_WARN, "%a: FADT not found\n", __func__));
    return;
  }

  if (Fadt->Header.Length < sizeof (EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE)) {
    DEBUG ((
      DEBUG_WARN,
      "%a: FADT too short (0x%x) for reset/S5 registers\n",
      __func__,
      Fadt->Header.Length
      ));
    return;
  }

  if ((Fadt->Flags & EFI_ACPI_6_5_HW_REDUCED_ACPI) == 0) {
    DEBUG ((DEBUG_WARN, "%a: FADT is not hardware-reduced, not adding PmReset\n", __func__));
    return;
  }

  Fadt->Flags |= EFI_ACPI_6_5_RESET_REG_SUP;

  Fadt->SleepControlReg.AddressSpaceId    = EFI_ACPI_6_5_SYSTEM_MEMORY;
  Fadt->SleepControlReg.RegisterBitWidth  = 8;
  Fadt->SleepControlReg.RegisterBitOffset = 0;
  Fadt->SleepControlReg.AccessSize        = EFI_ACPI_6_5_BYTE;
  Fadt->SleepControlReg.Address           = Base + PMRESET_SLEEP_CONTROL_OFFSET;

  Fadt->SleepStatusReg.AddressSpaceId    = EFI_ACPI_6_5_SYSTEM_MEMORY;
  Fadt->SleepStatusReg.RegisterBitWidth  = 8;
  Fadt->SleepStatusReg.RegisterBitOffset = 0;
  Fadt->SleepStatusReg.AccessSize        = EFI_ACPI_6_5_BYTE;
  Fadt->SleepStatusReg.Address           = Base + PMRESET_SLEEP_STATUS_OFFSET;

  Fadt->ResetReg.AddressSpaceId    = EFI_ACPI_6_5_SYSTEM_MEMORY;
  Fadt->ResetReg.RegisterBitWidth  = 8;
  Fadt->ResetReg.RegisterBitOffset = 0;
  Fadt->ResetReg.AccessSize        = EFI_ACPI_6_5_BYTE;
  Fadt->ResetReg.Address           = Base + PMRESET_RESET_OFFSET;

  Fadt->ResetValue = PMRESET_RESET_VALUE;

  //
  // The table is installed in AcpiTableDxe's memory and referenced by the
  // XSDT, so updating the checksum in place makes the change visible to the
  // OS.  The XSDT checksum does not cover table contents.
  //
  Fadt->Header.Checksum = 0;
  Fadt->Header.Checksum = CalculateCheckSum8 ((UINT8 *)Fadt, Fadt->Header.Length);

  DEBUG ((
    DEBUG_INFO,
    "%a: FADT PmReset flags=0x%x sleep=0x%lx/0x%lx reset=0x%lx val=0x%x\n",
    __func__,
    Fadt->Flags,
    (UINT64)Fadt->SleepControlReg.Address,
    (UINT64)Fadt->SleepStatusReg.Address,
    (UINT64)Fadt->ResetReg.Address,
    Fadt->ResetValue
    ));
}

STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  gBS->CloseEvent (Event);
  PatchFadt ();
}

EFI_STATUS
EFIAPI
PmResetDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  if (PcdGet64 (PcdPmResetBase) == 0) {
    // qemu-gzvm: no PmReset device, keep the PSCI-only FADT.
    return EFI_SUCCESS;
  }

  return EfiCreateEventReadyToBootEx (
           TPL_CALLBACK,
           OnReadyToBoot,
           NULL,
           &mReadyToBootEvent
           );
}
