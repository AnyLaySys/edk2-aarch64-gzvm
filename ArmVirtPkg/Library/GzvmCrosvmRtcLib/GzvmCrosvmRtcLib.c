/** @file
  Seed the guest clock from the crosvm PL030 once, before ExitBootServices.
  Keep runtime calls independent of identity mappings and never set host time.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/IoLib.h>
#include <Library/RealTimeClockLib.h>
#include <Library/TimeBaseLib.h>
#include <Library/TimerLib.h>

#define PL030_DR  0x2000

STATIC UINT64  mCounter;
STATIC UINT64  mFrequency;
STATIC INT64   mEpoch;

STATIC
INT64
ZoneSeconds (
  IN CONST EFI_TIME  *Time
  )
{
  INT64  Offset;

  Offset = (Time->TimeZone == EFI_UNSPECIFIED_TIMEZONE) ? 0 :
           (INT64)Time->TimeZone * SEC_PER_MIN;
  if ((Time->Daylight & EFI_TIME_IN_DAYLIGHT) != 0) {
    Offset += SEC_PER_HOUR;
  }

  return Offset;
}

EFI_STATUS
EFIAPI
LibRtcInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  mFrequency = GetPerformanceCounterProperties (NULL, NULL);
  mEpoch     = MmioRead32 (PL030_DR);
  mCounter   = GetPerformanceCounter ();
  if ((mFrequency == 0) || (mEpoch == 0) || (mEpoch == MAX_UINT32)) {
    return EFI_DEVICE_ERROR;
  }

  // Windows expects the platform clock in local wall time by default.
  mEpoch += (INT64)GZVM_RTC_MINUTES * SEC_PER_MIN;

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
LibGetTime (
  OUT EFI_TIME               *Time,
  OUT EFI_TIME_CAPABILITIES  *Capabilities OPTIONAL
  )
{
  INT64   Seconds;
  UINT64  Delta;

  if (Time == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (mFrequency == 0) {
    return EFI_DEVICE_ERROR;
  }

  Delta   = GetPerformanceCounter () - mCounter;
  Seconds = mEpoch + (INT64)DivU64x64Remainder (Delta, mFrequency, NULL) + ZoneSeconds (Time);
  if (Seconds < 0) {
    return EFI_DEVICE_ERROR;
  }

  EpochToEfiTime ((UINTN)Seconds, Time);
  Time->Nanosecond = 0;
  if (Capabilities != NULL) {
    Capabilities->Resolution = 1;
    Capabilities->Accuracy   = 0;
    Capabilities->SetsToZero = TRUE;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
LibSetTime (
  IN EFI_TIME  *Time
  )
{
  if ((Time == NULL) || !IsTimeValid (Time) || (Time->Year < 1970)) {
    return EFI_INVALID_PARAMETER;
  }

  mEpoch   = (INT64)EfiTimeToEpoch (Time) - ZoneSeconds (Time);
  mCounter = GetPerformanceCounter ();
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
LibGetWakeupTime (
  OUT BOOLEAN   *Enabled,
  OUT BOOLEAN   *Pending,
  OUT EFI_TIME  *Time
  )
{
  return EFI_UNSUPPORTED;
}

EFI_STATUS
EFIAPI
LibSetWakeupTime (
  IN BOOLEAN   Enabled,
  IN EFI_TIME  *Time
  )
{
  return EFI_UNSUPPORTED;
}
