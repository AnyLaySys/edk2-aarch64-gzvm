// SPDX-License-Identifier: BSD-2-Clause-Patent
// Local compatibility experiment for the test guest only, 26100.4349.
// No disk writes. Only accept the measured contiguous 4 GiB guest layout.
#include <Guid/EventGroup.h>
#include <Library/SerialPortLib.h>
#include <Win26100Data.h>
#define SAY(x) SerialPortWrite ((UINT8 *)(x), sizeof(x)-1)
#define RD(o) (*(volatile UINT32 *)(UINTN)(0x100000000ULL+(o)))
STATIC UINT64 Map[8192];
STATIC BOOLEAN Found;
STATIC_ASSERT (sizeof (Ap) <= 64, "AP entry overlaps its pointer");
STATIC_ASSERT (sizeof (Ack) <= 64, "Timer overlaps PMU");
STATIC_ASSERT (sizeof (Pmu) <= 0x140, "PMU overlaps CPU_ON");
STATIC_ASSERT (sizeof (Cpu) <= 0x80, "CPU_ON exceeds padding");
STATIC VOID EFIAPI
Before (EFI_EVENT Event, VOID *Context)
{
  UINTN Size = sizeof Map, Key, Step, Off;
  UINT32 Version;
  EFI_MEMORY_DESCRIPTOR *Desc;
  EFI_STATUS Status;

  Found = FALSE;
  Status = gBS->GetMemoryMap (&Size, (EFI_MEMORY_DESCRIPTOR *)Map, &Key, &Step, &Version);
  if (EFI_ERROR (Status) || Step < sizeof (*Desc)) {
    SAY ("GZ4 map error\r\n");
    return;
  }

  for (Off = 0; Off + Step <= Size; Off += Step) {
    Desc = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + Off);
    if (Desc->PhysicalStart <= 0x100000000ULL &&
        Desc->PhysicalStart + EFI_PAGES_TO_SIZE (Desc->NumberOfPages) >= 0x100e20400ULL &&
        (Desc->Type == EfiLoaderData || Desc->Type == EfiLoaderCode)) {
      Found = TRUE;
      break;
    }
  }
  if (!Found) {
    SAY ("GZ4 no contiguous loader region\r\n");
  }
}

STATIC VOID EFIAPI
Compat (EFI_EVENT Event, VOID *Context)
{
  UINT8 *Nt = (UINT8 *)(UINTN)0x100000000ULL;
  UINT8 *Base = (UINT8 *)(UINTN)HANDOFF_BASE;
  UINTN I;
  BOOLEAN Recovery;
  UINTN Helper;
  if (!Found || (RD(0)&0xffff)!=0x5a4d || RD(296)!=0x4550 ||
      RD(300)!=0x0022aa64 || RD(376)!=0x124a000 ||
      RD(380)!=0x800) {
    SAY ("GZ4 unknown guest\r\n");
    return;
  }
  // WinRE 26100.4187 has a different PMU helper and no validated idle site.
  Recovery = RD(304)==0x7df11427 && RD(384)==0xaedd2f;
  if (!Recovery && (RD(304)!=0xebe96425 || RD(384)!=0xaf2b2a)) {
    SAY ("GZ4 unknown kernel version\r\n");
    return;
  }
  Helper = Recovery ? 0x61afa0 : 0x61b0d0;
  if (RD(0x213424)!=0xd51be34a || RD(0x213428)!=0x17ffffea ||
      RD(0x2133d0)!=0xa8c27bfd || RD(0x2133d4)!=0xa8c153f3 ||
      RD(0x2b9260)!=0xd503237f || RD(0x2b9264)!=0xa9bb53f3 ||
      RD(Helper)!=0xd2800023 || RD(Helper+4)!=0xd2825584 ||
      RD(0x4a3dfc)!=0xd63f01e0 || RD(0x4a3e50)!=0xc4000003 ||
      RD(0x47da28)!=0xb940f509 || RD(0x47da2c)!=0x362800c9) {
    SAY ("GZ4 incompatible layout\r\n");
    return;
  }
  for (I=0; I<0x200; I+=4) {
    if (RD(0x665c00+I) || RD(0xe20200+I)) {
      SAY ("GZ4 occupied\r\n");
      return;
    }
  }
#ifdef BR_IDLE
  STATIC_ASSERT (sizeof (Idle) <= 0x200, "Idle exceeds padding");
  if (!Recovery) {
    if (RD(0x510c24)!=0xa9bc53f3 || RD(0x510c28)!=0xa9015bf5) {
      SAY ("GZ4 unknown idle routine\r\n");
      return;
    }
    for (I=0; I<sizeof Idle; I+=4) {
      if (RD(0x665e00+I)) {
        SAY ("GZ4 idle padding occupied\r\n");
        return;
      }
    }
    CopyMem (Nt+0x665e00, Idle, sizeof Idle);
    RD(0x510c24)=BR_IDLE;
  }
#endif
  for (I=1; I<HANDOFF_PAGES; I++) {
    UINT8 *Page = Base + EFI_PAGES_TO_SIZE (I);
    CopyMem (Page, Ap, sizeof Ap);
    *(UINT64 *)(Page+64) = (UINTN)Nt + 0xe20200 + I*64;
  }
  WriteBackInvalidateDataCacheRange (Base, EFI_PAGES_TO_SIZE (HANDOFF_PAGES));
  InvalidateInstructionCacheRange (Base, EFI_PAGES_TO_SIZE (HANDOFF_PAGES));
  CopyMem (Nt+0x665c00, Ack, sizeof Ack);
  CopyMem (Nt+0x665c40, Pmu, sizeof Pmu);
  if (Recovery) {
    RD(0x665c88)=BR_RE_HELPER;
    SAY ("GZ4 WinRE 26100.4187 ready\r\n");
  }
  CopyMem (Nt+0x665d80, Cpu, sizeof Cpu);
  RD(0x213428)=BR_TIMER;
  RD(0x2b9260)=BR_PMU;
  RD(0x4a3dfc)=BR_CPU;
  WriteBackInvalidateDataCacheRange (Nt+0x200000, 0x466000);
  InvalidateInstructionCacheRange (Nt+0x200000, 0x466000);
  if (!Recovery) {
    SAY ("GZ4 guest 26100.4349 ready\r\n");
  }
}
