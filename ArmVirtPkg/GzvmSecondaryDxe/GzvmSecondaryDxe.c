/** @file
  Reserve an opt-in, guest-owned PSCI handoff region for GenieZone.
  The secondary enters with X0=0 and recovers its real X0 before
  transferring control. No dependency on an OS-specific entry address.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/UefiBootServicesTableLib.h>

#define HANDOFF_BASE   0xFEE00000ULL
#define HANDOFF_PAGES  8

extern CONST UINT8  GzSecondaryStart[];
extern CONST UINT8  GzSecondaryEnd[];

#ifdef GZVM_WIN26100
#include "Win26100.h"
#endif

EFI_STATUS
EFIAPI
ReserveSecondaryPages (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_PHYSICAL_ADDRESS  Base;
  EFI_STATUS            Status;
  UINTN                 Index;
  UINTN                 Length;
  UINT8                 *Pages;

#ifdef GZVM_WIN26100
  EFI_EVENT             BeforeEvent;
  EFI_EVENT             ExitEvent;
#endif

  Base   = HANDOFF_BASE;
  Length = (UINTN)GzSecondaryEnd - (UINTN)GzSecondaryStart;
  if ((Length == 0) || (Length > 64)) {
    return EFI_BAD_BUFFER_SIZE;
  }

  Status = gBS->AllocatePages (AllocateAddress, EfiACPIMemoryNVS, HANDOFF_PAGES, &Base);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Pages = (UINT8 *)(UINTN)Base;
  ZeroMem (Pages, EFI_PAGES_TO_SIZE (HANDOFF_PAGES));
  for (Index = 1; Index < HANDOFF_PAGES; Index++) {
    CopyMem (Pages + EFI_PAGES_TO_SIZE (Index), GzSecondaryStart, Length);
  }

  CopyMem (Pages, "GZPSCI01", 8);
  WriteBackInvalidateDataCacheRange (Pages, EFI_PAGES_TO_SIZE (HANDOFF_PAGES));
  InvalidateInstructionCacheRange (Pages, EFI_PAGES_TO_SIZE (HANDOFF_PAGES));
#ifdef GZVM_WIN26100
  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, Before, NULL,
                  &gEfiEventBeforeExitBootServicesGuid, &BeforeEvent);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, Compat, NULL,
                  &gEfiEventExitBootServicesGuid, &ExitEvent);
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (BeforeEvent);
  }
#endif
  return Status;
}
