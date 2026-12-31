/** @file
  Dynamic Windows ARM64 compatibility DXE driver for MT6991 GenieZone (GZVM).

  1. Dynamic SGI broadcast (IRM=1) trampoline at ExitBootServices():
     - Scans EfiLoaderCode / EfiLoaderData for a PE32+ ARM64 native kernel
       image exporting "ntoskrnl.exe" (zero hardcoded offsets; no-op on Linux).
     - Locates all executable-section `MSR ICC_SGI1R_EL1, Xt` instructions
       (`(insn & 0xFFFFFFE0U) == 0xD518CBA0U`, excluding XZR).
     - Emits a leaf-safe, LR-preserving 72-byte AArch64 trampoline per hit
       site into zero-filled executable section padding within +/-128 MiB
       and replaces the instruction with `B <trampoline>`.
     - Fast path (IRM == 0) executes original MSR + B back with zero stack use.
     - Broadcast path (IRM == 1) replaces IRM=1 with IRM=0 and TargetList =
       (AllOnlineMask & ~(1 << MPIDR.Aff0)), preserving INTID, X30, and NZCV.

  2. Optional ACPI Parking Protocol v1 (-DGZVM_PARKING):
     - Clears FADT ARM_BOOT_ARCH PSCI bits and publishes per-CPU 4 KiB
       EfiReservedMemoryType mailbox pages in MADT GICC entries.
     - Brings secondary vCPUs online via HVC PSCI_CPU_ON(..., context_id=0)
       at ExitBootServices() into the EL1 GICv3 parking stub.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Guid/EventGroup.h>
#include <IndustryStandard/Acpi65.h>
#include <IndustryStandard/PeImage.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/SerialPortLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/AcpiSystemDescriptionTable.h>
#include <Protocol/AcpiTable.h>
#include <Library/QemuFwCfgLib.h>

#define MAX_GZVM_CPUS         16
#define MAX_LOADER_REGIONS    64
#define MAX_SGI_HITS          32
#define MAX_TIMER_HITS        16
#define TRAMPOLINE_INSNS      18
#define TRAMPOLINE_BYTES      (TRAMPOLINE_INSNS * 4)
#define TIMER_TRAMP_INSNS     10
#define TIMER_TRAMP_BYTES     (TIMER_TRAMP_INSNS * 4)

#define INSN_MSR_SGI1R_MASK   0xFFFFFFE0U
#define INSN_MSR_SGI1R_VAL    0xD518CBA0U  /* MSR ICC_SGI1R_EL1, Xt (S3_0_C12_C11_5) */
#define INSN_MSR_CVAL_MASK    0xFFFFFFE0U
#define INSN_MSR_CVAL_VAL     0xD51BE340U  /* MSR CNTV_CVAL_EL0, Xt (S3_3_C14_C3_2) */
#define INSN_MOVZ_FFE8_MASK   0x7FFFFFE0U
#define INSN_MOVZ_FFE8_VAL    0x529FFD00U  /* MOVZ Xd/Wd, #0xFFE8 (GICD_PIDR2 offset) */
#define INSN_TBNZ_BIT10_MASK  0xFFF80000U
#define INSN_TBNZ_BIT10_VAL   0x37500000U  /* TBNZ Wt, #10, rel14 (GICD_TYPER.SecurityExtn) */

#define PARKING_CFG_OFFSET    0x100
#define GICR_STRIDE           0x20000ULL

typedef struct {
  UINT64  Start;
  UINT64  End;
} LOADER_REGION;

typedef struct {
  UINT64  Mpidr;
  UINT32  AcpiUid;
  UINT64  MailboxPa;
  UINT64  StubPa;
} CPU_PARK_INFO;

extern CONST UINT8  GzParkingStubStart[];
extern CONST UINT8  GzParkingStubEnd[];
extern CONST UINT8  GzPmuTrapStubStart[];
extern CONST UINT8  GzPmuTrapPatchOrig[];
extern CONST UINT8  GzPmuTrapPatchReadU32[];
extern CONST UINT8  GzPmuTrapStubEnd[];
extern CONST UINT8  GzPsciApStubStart[];
extern CONST UINT8  GzPsciApStubEnd[];
extern CONST UINT8  GzPsciCpuOnStubStart[];
extern CONST UINT8  GzPsciCpuOnPatchAdrp[];
extern CONST UINT8  GzPsciCpuOnPatchAdd[];
extern CONST UINT8  GzPsciCpuOnApBase[];
extern CONST UINT8  GzPsciCpuOnStubEnd[];

INT64
EFIAPI
GzPsciCpuOnHvc (
  IN UINT64  Mpidr,
  IN UINT64  EntryPa,
  IN UINT64  ContextId
  );

STATIC UINT8          mMemMapBuf[65536];
STATIC LOADER_REGION  mLoaderRegions[MAX_LOADER_REGIONS];
STATIC UINTN          mLoaderRegionCount;

STATIC UINT32         mCpuCount = 0;
STATIC UINT16         mOnlineMask = 0x00FF;
STATIC UINT64         mGicdBase = 0;
STATIC UINT64         mGicrBase = 0;
STATIC BOOLEAN        mNeedGicdSecExtnFix = FALSE;
STATIC EFI_PHYSICAL_ADDRESS  mPsciApBase = 0;
STATIC CPU_PARK_INFO  mCpus[MAX_GZVM_CPUS];
STATIC BOOLEAN        mParkingArmed = FALSE;

STATIC
VOID
SerialSay (
  IN CONST CHAR8  *Text
  )
{
  SerialPortWrite ((UINT8 *)Text, AsciiStrLen (Text));
}

STATIC
VOID
SerialHex64 (
  IN UINT64  Val
  )
{
  STATIC CONST CHAR8  Hex[] = "0123456789abcdef";
  CHAR8               Buf[18];
  INTN                i;

  Buf[0] = '0';
  Buf[1] = 'x';
  for (i = 0; i < 16; i++) {
    Buf[2 + i] = Hex[(Val >> ((15 - i) * 4)) & 0xF];
  }

  SerialPortWrite ((UINT8 *)Buf, 18);
}

STATIC
VOID
SerialDec (
  IN UINT64  Val
  )
{
  CHAR8  Buf[24];
  UINTN  Len = 0;
  CHAR8  Tmp[24];
  UINTN  i;

  if (Val == 0) {
    SerialSay ("0");
    return;
  }

  while (Val > 0 && Len < sizeof (Tmp)) {
    Tmp[Len++] = (CHAR8)('0' + (Val % 10));
    Val       /= 10;
  }

  for (i = 0; i < Len; i++) {
    Buf[i] = Tmp[Len - 1 - i];
  }

  SerialPortWrite ((UINT8 *)Buf, Len);
}

STATIC
BOOLEAN
AsciiStrCaseEq (
  IN CONST CHAR8  *A,
  IN CONST CHAR8  *B,
  IN UINTN        MaxLen
  )
{
  UINTN  i;

  for (i = 0; i < MaxLen; i++) {
    CHAR8  Ca = A[i];
    CHAR8  Cb = B[i];
    if (Ca >= 'A' && Ca <= 'Z') {
      Ca = (CHAR8)(Ca - 'A' + 'a');
    }

    if (Cb >= 'A' && Cb <= 'Z') {
      Cb = (CHAR8)(Cb - 'A' + 'a');
    }

    if (Ca != Cb) {
      return FALSE;
    }

    if (Ca == '\0') {
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
BOOLEAN
EncodeArm64Branch (
  IN  UINT64  SrcAddr,
  IN  UINT64  DstAddr,
  OUT UINT32  *OutInsn
  )
{
  INT64  Delta = (INT64)(DstAddr - SrcAddr);

  if (((Delta & 3) != 0) || (Delta < -(1LL << 27)) || (Delta >= (1LL << 27))) {
    return FALSE;
  }

  *OutInsn = 0x14000000U | (UINT32)(((UINT64)Delta >> 2) & 0x03FFFFFFU);
  return TRUE;
}

STATIC
BOOLEAN
EncodeArm64BranchLink (
  IN  UINT64  SrcAddr,
  IN  UINT64  DstAddr,
  OUT UINT32  *OutInsn
  )
{
  UINT32  Br;

  if (!EncodeArm64Branch (SrcAddr, DstAddr, &Br)) {
    return FALSE;
  }

  *OutInsn = Br | 0x80000000U;
  return TRUE;
}

STATIC
VOID
UpdateAcpiChecksum (
  IN OUT EFI_ACPI_DESCRIPTION_HEADER  *Hdr
  )
{
  Hdr->Checksum = 0;
  Hdr->Checksum = CalculateCheckSum8 ((CONST UINT8 *)Hdr, Hdr->Length);
}

// The GZVM configuration manager builds MADT from DT and does not
// forward QEMU's ACPI tables. Only describe the measured MT6991 layout.
typedef EFI_ACPI_6_5_PPTT_STRUCTURE_CACHE      GZ_CACHE;
typedef EFI_ACPI_6_5_PPTT_STRUCTURE_PROCESSOR  GZ_PROCESSOR;

typedef struct {
  GZ_PROCESSOR  Cpu;
  UINT32        Private[2];
  GZ_CACHE      Data;
  GZ_CACHE      Instruction;
  GZ_CACHE      L2;
} GZ_CORE;

typedef struct {
  EFI_ACPI_DESCRIPTION_HEADER  Header;
  GZ_PROCESSOR                 Package;
  UINT32                       Shared;
  GZ_CACHE                     L3;
  GZ_CORE                      Core[8];
} GZ_PPTT;

STATIC
VOID
InitCache (
  OUT GZ_CACHE  *Cache,
  IN  UINT32    Size,
  IN  UINT8     Ways,
  IN  UINT8     Type,
  IN  UINT32    Next,
  IN  UINT32    Id
  )
{
  Cache->Type                     = EFI_ACPI_6_5_PPTT_TYPE_CACHE;
  Cache->Length                   = sizeof (*Cache);
  Cache->Flags.SizePropertyValid  = 1;
  Cache->Flags.NumberOfSetsValid  = 1;
  Cache->Flags.AssociativityValid = 1;
  Cache->Flags.CacheTypeValid     = 1;
  Cache->Flags.LineSizeValid      = 1;
  Cache->Flags.CacheIdValid       = 1;
  Cache->NextLevelOfCache         = Next;
  Cache->Size                     = Size;
  Cache->NumberOfSets             = Size / (Ways * 64);
  Cache->Associativity            = Ways;
  Cache->Attributes.CacheType     = Type;
  Cache->LineSize                 = 64;
  Cache->CacheId                  = Id;
}

STATIC
VOID
InstallMt6991Topology (
  IN EFI_ACPI_DESCRIPTION_HEADER  *Madt
  )
{
  EFI_ACPI_TABLE_PROTOCOL  *Acpi;
  FIRMWARE_CONFIG_ITEM     Item;
  UINTN                    Size;
  UINTN                    Key;
  UINTN                    Index;
  CHAR8                    Model[6];
  GZ_PPTT                  Table;
  EFI_STATUS               Status;

  if ((mCpuCount == 0) || (mCpuCount > ARRAY_SIZE (Table.Core)) ||
      EFI_ERROR (QemuFwCfgFindFile ("opt/als/soc", &Item, &Size)) ||
      (Size != sizeof (Model))) {
    return;
  }

  QemuFwCfgSelectItem (Item);
  QemuFwCfgReadBytes (Size, Model);
  if ((CompareMem (Model, "MT6991", Size) != 0) ||
      EFI_ERROR (gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&Acpi))) {
    return;
  }

  ZeroMem (&Table, sizeof (Table));
  CopyMem (&Table.Header, Madt, sizeof (Table.Header));
  Table.Header.Signature  = EFI_ACPI_6_5_PROCESSOR_PROPERTIES_TOPOLOGY_TABLE_STRUCTURE_SIGNATURE;
  Table.Header.Revision   = EFI_ACPI_6_5_PROCESSOR_PROPERTIES_TOPOLOGY_TABLE_REVISION;
  Table.Header.Length     = OFFSET_OF (GZ_PPTT, Core) + mCpuCount * sizeof (GZ_CORE);
  Table.Header.OemTableId = SIGNATURE_64 ('A','L','S','P','P','T','T',' ');
  Table.Package.Length = sizeof (GZ_PROCESSOR) + sizeof (UINT32);
  Table.Package.Flags.PhysicalPackage = 1;
  Table.Package.NumberOfPrivateResources = 1;
  Table.Shared = OFFSET_OF (GZ_PPTT, L3);
  InitCache (&Table.L3, 12 * SIZE_1MB, 12, EFI_ACPI_6_5_CACHE_ATTRIBUTES_CACHE_TYPE_UNIFIED, 0, 1);

  for (Index = 0; Index < mCpuCount; Index++) {
    GZ_CORE  *Core = &Table.Core[Index];
    UINT32   Base  = OFFSET_OF (GZ_PPTT, Core) + Index * sizeof (*Core);
    UINT32   L2    = Base + OFFSET_OF (GZ_CORE, L2);
    UINT32   Id    = 2 + Index * 3;

    // Cache geometry follows initial vCPU placement, not MADT enumeration order.
    if (mCpus[Index].AcpiUid != Index) {
      return;
    }

    Core->Cpu.Length = sizeof (GZ_PROCESSOR) + sizeof (Core->Private);
    Core->Cpu.Flags.AcpiProcessorIdValid = 1;
    Core->Cpu.Flags.NodeIsALeaf = 1;
    Core->Cpu.Parent = OFFSET_OF (GZ_PPTT, Package);
    Core->Cpu.AcpiProcessorId = mCpus[Index].AcpiUid;
    Core->Cpu.NumberOfPrivateResources = 2;
    Core->Private[0] = Base + OFFSET_OF (GZ_CORE, Data);
    Core->Private[1] = Base + OFFSET_OF (GZ_CORE, Instruction);
    InitCache (&Core->Data, SIZE_64KB, 4, EFI_ACPI_6_5_CACHE_ATTRIBUTES_CACHE_TYPE_DATA, L2, Id);
    InitCache (&Core->Instruction, SIZE_64KB, 4, EFI_ACPI_6_5_CACHE_ATTRIBUTES_CACHE_TYPE_INSTRUCTION, L2, Id + 1);
    // ACPI 6.5 section 5.2.30.2: private lists end at the boundary
    // of a processor node. Only the package may reference shared L3.
    InitCache (&Core->L2, (Index < 4) ? SIZE_512KB : ((Index < 7) ? SIZE_1MB : SIZE_2MB),
               8, EFI_ACPI_6_5_CACHE_ATTRIBUTES_CACHE_TYPE_UNIFIED, 0, Id + 2);
  }

  UpdateAcpiChecksum (&Table.Header);
  Status = Acpi->InstallAcpiTable (Acpi, &Table, Table.Header.Length, &Key);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "GZVM: PPTT install failed: %r\n", Status));
  }
}

/**
  Inspect MADT (and optionally configure ACPI Parking Protocol v1 in FADT/MADT).
**/
STATIC
VOID
EFIAPI
OnReadyToBoot (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  EFI_ACPI_SDT_PROTOCOL                                *Sdt;
  EFI_ACPI_SDT_HEADER                                  *Table;
  EFI_ACPI_TABLE_VERSION                               Version;
#ifdef GZVM_PARKING
  EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE            *Fadt = NULL;
#endif
  EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER  *Madt = NULL;
  EFI_STATUS                                           Status;
  UINTN                                                Index;
  UINTN                                                TableKey;
  UINT8                                                *Ptr;
  UINT8                                                *End;

  BOOLEAN  NeedPptt = TRUE;

  gBS->CloseEvent (Event);

  Status = gBS->LocateProtocol (&gEfiAcpiSdtProtocolGuid, NULL, (VOID **)&Sdt);
  if (EFI_ERROR (Status)) {
    return;
  }

  for (Index = 0; !EFI_ERROR (Sdt->GetAcpiTable (Index, &Table, &Version, &TableKey)); Index++) {
#ifdef GZVM_PARKING
    if (Table->Signature == EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE) {
      Fadt = (EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE *)Table;
    } else
#endif
    if (Table->Signature == EFI_ACPI_6_5_PROCESSOR_PROPERTIES_TOPOLOGY_TABLE_STRUCTURE_SIGNATURE) {
      NeedPptt = FALSE;
    }
    if (Table->Signature == EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE) {
      Madt = (EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER *)Table;
    }
  }

  if (Madt == NULL || Madt->Header.Length < sizeof (*Madt)) {
    return;
  }

  mCpuCount = 0;
  mGicdBase = 0;
  mGicrBase = 0;
  mNeedGicdSecExtnFix = FALSE;
  Ptr       = (UINT8 *)(Madt + 1);
  End       = (UINT8 *)Madt + Madt->Header.Length;

  while (Ptr + 2 <= End) {
    UINT8  Type = Ptr[0];
    UINT8  Len  = Ptr[1];
    if (Len < 2 || Ptr + Len > End) {
      break;
    }

    if (Type == EFI_ACPI_6_5_GIC &&
        Len >= sizeof (EFI_ACPI_6_5_GIC_STRUCTURE) &&
        mCpuCount < MAX_GZVM_CPUS)
    {
      EFI_ACPI_6_5_GIC_STRUCTURE  *Gicc = (EFI_ACPI_6_5_GIC_STRUCTURE *)Ptr;
      mCpus[mCpuCount].Mpidr   = Gicc->MPIDR;
      mCpus[mCpuCount].AcpiUid = Gicc->AcpiProcessorUid;
      mCpuCount++;
    } else if (Type == EFI_ACPI_6_5_GICD &&
               Len >= sizeof (EFI_ACPI_6_5_GIC_DISTRIBUTOR_STRUCTURE) &&
               mGicdBase == 0)
    {
      EFI_ACPI_6_5_GIC_DISTRIBUTOR_STRUCTURE  *Gicd =
        (EFI_ACPI_6_5_GIC_DISTRIBUTOR_STRUCTURE *)Ptr;
      mGicdBase = Gicd->PhysicalBaseAddress;
    } else if (Type == EFI_ACPI_6_5_GICR &&
               Len >= sizeof (EFI_ACPI_6_5_GICR_STRUCTURE) &&
               mGicrBase == 0)
    {
      EFI_ACPI_6_5_GICR_STRUCTURE  *Gicr = (EFI_ACPI_6_5_GICR_STRUCTURE *)Ptr;
      mGicrBase = Gicr->DiscoveryRangeBaseAddress;
    }

    Ptr += Len;
  }

  if (mCpuCount >= 1 && mCpuCount <= MAX_GZVM_CPUS) {
    mOnlineMask = (UINT16)((1U << mCpuCount) - 1U);
  }

  UINT32  GicdCtlr  = 0;
  UINT32  GicdTyper = 0;
  if (mGicdBase != 0) {
    GicdCtlr  = *(volatile UINT32 *)(UINTN)(mGicdBase + 0x00);
    GicdTyper = *(volatile UINT32 *)(UINTN)(mGicdBase + 0x04);
    // ARM GICv3 requires GICD_CTLR.DS (bit 6) == 1 whenever GICD_TYPER.SecurityExtn (bit 10) == 0.
    // MT6991 GenieZone reports SecurityExtn=0 with DS=0, causing Win11 26300 HAL bugcheck 0x5C.
    if (((GicdTyper & (1U << 10)) == 0) && ((GicdCtlr & (1U << 6)) == 0)) {
      mNeedGicdSecExtnFix = TRUE;
    }
  }

  SerialSay ("GZVM-WIN: MADT cpus=");
  SerialDec (mCpuCount);
  SerialSay (" mask=");
  SerialHex64 (mOnlineMask);
  SerialSay (" gicd=");
  SerialHex64 (mGicdBase);
  SerialSay (" ctlr=");
  SerialHex64 (GicdCtlr);
  SerialSay (" typer=");
  SerialHex64 (GicdTyper);
  SerialSay (" dsfix=");
  SerialDec (mNeedGicdSecExtnFix ? 1 : 0);
  SerialSay ("\r\n");

#ifdef GZVM_PARKING
  if (Fadt == NULL || mCpuCount < 2) {
    return;
  }

  UINTN  StubLen = (UINTN)(GzParkingStubEnd - GzParkingStubStart);
  if (StubLen == 0 || StubLen > PARKING_CFG_OFFSET) {
    SerialSay ("GZVM-WIN: parking stub too large\r\n");
    return;
  }

  for (Index = 0; Index < mCpuCount; Index++) {
    EFI_PHYSICAL_ADDRESS  MbPa   = 0;
    EFI_PHYSICAL_ADDRESS  StubPa = 0;

    Status = gBS->AllocatePages (AllocateAnyPages, EfiReservedMemoryType, 1, &MbPa);
    if (EFI_ERROR (Status)) {
      return;
    }

    ZeroMem ((VOID *)(UINTN)MbPa, EFI_PAGE_SIZE);
    *(volatile UINT32 *)(UINTN)MbPa       = 0xFFFFFFFFU;
    *(volatile UINT64 *)(UINTN)(MbPa + 8) = 0ULL;
    WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)MbPa, EFI_PAGE_SIZE);
    mCpus[Index].MailboxPa = MbPa;

    if (Index > 0) {
      Status = gBS->AllocatePages (AllocateAnyPages, EfiReservedMemoryType, 1, &StubPa);
      if (EFI_ERROR (Status)) {
        return;
      }

      ZeroMem ((VOID *)(UINTN)StubPa, EFI_PAGE_SIZE);
      CopyMem ((VOID *)(UINTN)StubPa, GzParkingStubStart, StubLen);
      *(UINT64 *)(UINTN)(StubPa + PARKING_CFG_OFFSET + 0x00) = MbPa;
      *(UINT64 *)(UINTN)(StubPa + PARKING_CFG_OFFSET + 0x08) =
        mGicrBase ? (mGicrBase + (UINT64)Index * GICR_STRIDE) : 0ULL;
      *(UINT32 *)(UINTN)(StubPa + PARKING_CFG_OFFSET + 0x10) = mCpus[Index].AcpiUid;
      WriteBackInvalidateDataCacheRange ((VOID *)(UINTN)StubPa, EFI_PAGE_SIZE);
      InvalidateInstructionCacheRange ((VOID *)(UINTN)StubPa, EFI_PAGE_SIZE);
      mCpus[Index].StubPa = StubPa;
    }
  }

  // Patch MADT GICC entries to advertise ACPI Parking Protocol v1
  UINTN  CpuIdx = 0;
  Ptr = (UINT8 *)(Madt + 1);
  while (Ptr + 2 <= End && CpuIdx < mCpuCount) {
    UINT8  Type = Ptr[0];
    UINT8  Len  = Ptr[1];
    if (Len < 2 || Ptr + Len > End) {
      break;
    }

    if (Type == EFI_ACPI_6_5_GIC && Len >= sizeof (EFI_ACPI_6_5_GIC_STRUCTURE)) {
      EFI_ACPI_6_5_GIC_STRUCTURE  *Gicc = (EFI_ACPI_6_5_GIC_STRUCTURE *)Ptr;
      Gicc->ParkingProtocolVersion = 1;
      Gicc->ParkedAddress          = mCpus[CpuIdx].MailboxPa;
      CpuIdx++;
    }

    Ptr += Len;
  }

  UpdateAcpiChecksum (&Madt->Header);

  // Clear PSCI_COMPLIANT (bit 0) and PSCI_USE_HVC (bit 1) in FADT ARM_BOOT_ARCH
  Fadt->ArmBootArch &= (UINT16)~(EFI_ACPI_6_5_ARM_PSCI_COMPLIANT | EFI_ACPI_6_5_ARM_PSCI_USE_HVC);
  UpdateAcpiChecksum (&Fadt->Header);

  mParkingArmed = TRUE;
  SerialSay ("GZVM-WIN: ACPI Parking Protocol v1 armed for ");
  SerialDec (mCpuCount);
  SerialSay (" CPUs\r\n");
#else
  // Allocate contiguous per-CPU EfiReservedMemoryType pages for dynamic
  // PSCI CPU_ON context_id=0 AP handoff (untouched on Linux guests).
  if (mCpuCount >= 2 && mCpuCount <= MAX_GZVM_CPUS) {
    EFI_PHYSICAL_ADDRESS  ApBase = 0;
    Status = gBS->AllocatePages (
                    AllocateAnyPages,
                    EfiReservedMemoryType,
                    mCpuCount,
                    &ApBase
                    );
    if (!EFI_ERROR (Status)) {
      ZeroMem ((VOID *)(UINTN)ApBase, EFI_PAGES_TO_SIZE (mCpuCount));
      mPsciApBase = ApBase;
      SerialSay ("GZVM-WIN: PSCI AP handoff pages=");
      SerialDec (mCpuCount);
      SerialSay (" base=");
      SerialHex64 (mPsciApBase);
      SerialSay ("\r\n");
    }
  }
#endif
  if (NeedPptt && (Ptr == End)) {
    InstallMt6991Topology (&Madt->Header);
  }
}

/**
  Snapshot EfiLoaderCode / EfiLoaderData physical ranges just before
  ExitBootServices() invalidates boot services memory map queries.
**/
STATIC
VOID
EFIAPI
OnBeforeExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINTN                  Size = sizeof (mMemMapBuf);
  UINTN                  MapKey;
  UINTN                  DescSize;
  UINT32                 DescVer;
  UINTN                  Off;
  EFI_STATUS             Status;
  EFI_MEMORY_DESCRIPTOR  *Desc;

  mLoaderRegionCount = 0;
  Status             = gBS->GetMemoryMap (
                              &Size,
                              (EFI_MEMORY_DESCRIPTOR *)mMemMapBuf,
                              &MapKey,
                              &DescSize,
                              &DescVer
                              );
  if (EFI_ERROR (Status) || DescSize < sizeof (*Desc)) {
    return;
  }

  for (Off = 0; Off + DescSize <= Size; Off += DescSize) {
    Desc = (EFI_MEMORY_DESCRIPTOR *)(mMemMapBuf + Off);
    if ((Desc->Type != EfiLoaderCode) && (Desc->Type != EfiLoaderData)) {
      continue;
    }

    UINT64  Start = Desc->PhysicalStart;
    UINT64  Bytes = EFI_PAGES_TO_SIZE (Desc->NumberOfPages);
    if (Bytes < 0x100000ULL || Start > MAX_UINT64 - Bytes) {
      continue;
    }

    UINT64  End = Start + Bytes;
    // Merge adjacent loader regions so a PE image spanning adjacent descriptors stays whole
    if (mLoaderRegionCount > 0 &&
        mLoaderRegions[mLoaderRegionCount - 1].End == Start)
    {
      mLoaderRegions[mLoaderRegionCount - 1].End = End;
    } else if (mLoaderRegionCount < MAX_LOADER_REGIONS) {
      mLoaderRegions[mLoaderRegionCount].Start = Start;
      mLoaderRegions[mLoaderRegionCount].End   = End;
      mLoaderRegionCount++;
    }
  }
}

/**
  Check whether Base points to a loaded PE32+ ARM64 Windows ntoskrnl.exe image.
**/
STATIC
BOOLEAN
IsNtoskrnlPeImage (
  IN  UINT8                            *Base,
  IN  UINT64                           MaxBytes,
  OUT EFI_IMAGE_NT_HEADERS64           **OutNtHdr,
  OUT EFI_IMAGE_SECTION_HEADER         **OutSections,
  OUT UINT16                           *OutNumSections
  )
{
  if (MaxBytes < 0x400000ULL) {
    return FALSE;
  }

  EFI_IMAGE_DOS_HEADER  *Dos = (EFI_IMAGE_DOS_HEADER *)Base;
  if (Dos->e_magic != EFI_IMAGE_DOS_SIGNATURE) {
    return FALSE;
  }

  if (Dos->e_lfanew < sizeof (*Dos) || (UINT64)Dos->e_lfanew > 0x1000ULL) {
    return FALSE;
  }

  EFI_IMAGE_NT_HEADERS64  *Nt = (EFI_IMAGE_NT_HEADERS64 *)(Base + Dos->e_lfanew);
  if (Nt->Signature != EFI_IMAGE_NT_SIGNATURE ||
      Nt->FileHeader.Machine != IMAGE_FILE_MACHINE_ARM64 ||
      Nt->OptionalHeader.Magic != EFI_IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
      Nt->OptionalHeader.Subsystem != EFI_IMAGE_SUBSYSTEM_NATIVE)
  {
    return FALSE;
  }

  UINT32  ImgSize = Nt->OptionalHeader.SizeOfImage;
  if (ImgSize < 0x400000U || (UINT64)ImgSize > MaxBytes) {
    return FALSE;
  }

  UINT16  NumSec = Nt->FileHeader.NumberOfSections;
  if (NumSec == 0 || NumSec > 64) {
    return FALSE;
  }

  UINT64  SecOff = (UINT64)Dos->e_lfanew +
                   OFFSET_OF (EFI_IMAGE_NT_HEADERS64, OptionalHeader) +
                   Nt->FileHeader.SizeOfOptionalHeader;
  if (SecOff + (UINT64)NumSec * sizeof (EFI_IMAGE_SECTION_HEADER) > ImgSize) {
    return FALSE;
  }

  // Verify Export Directory DLL name == "ntoskrnl.exe"
  if (Nt->OptionalHeader.NumberOfRvaAndSizes <= EFI_IMAGE_DIRECTORY_ENTRY_EXPORT) {
    return FALSE;
  }

  UINT32  ExpRva  = Nt->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
  UINT32  ExpSize = Nt->OptionalHeader.DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_EXPORT].Size;
  if (ExpRva == 0 || ExpSize < sizeof (EFI_IMAGE_EXPORT_DIRECTORY) ||
      (UINT64)ExpRva + sizeof (EFI_IMAGE_EXPORT_DIRECTORY) > ImgSize)
  {
    return FALSE;
  }

  EFI_IMAGE_EXPORT_DIRECTORY  *Exp = (EFI_IMAGE_EXPORT_DIRECTORY *)(Base + ExpRva);
  if (Exp->Name == 0 || (UINT64)Exp->Name + 16 > ImgSize) {
    return FALSE;
  }

  if (!AsciiStrCaseEq ((CONST CHAR8 *)(Base + Exp->Name), "ntoskrnl.exe", 16)) {
    return FALSE;
  }

  *OutNtHdr       = Nt;
  *OutSections    = (EFI_IMAGE_SECTION_HEADER *)(Base + SecOff);
  *OutNumSections = NumSec;
  return TRUE;
}

/**
  Find contiguous zero-filled padding at the end of an executable PE section.
**/
STATIC
BOOLEAN
FindExecSectionPadding (
  IN  UINT8                     *ImgBase,
  IN  UINT32                    ImgSize,
  IN  EFI_IMAGE_SECTION_HEADER  *Sections,
  IN  UINT16                    NumSections,
  IN  UINT32                    NeedBytes,
  OUT UINT32                    *OutPadRva,
  OUT UINT32                    *OutPadSize
  )
{
  UINT16  s;

  for (s = 0; s < NumSections; s++) {
    UINT32  Chars = Sections[s].Characteristics;
    if ((Chars & EFI_IMAGE_SCN_MEM_EXECUTE) == 0 ||
        (Chars & EFI_IMAGE_SCN_MEM_DISCARDABLE) != 0)
    {
      continue;
    }

    UINT32  VAddr = Sections[s].VirtualAddress;
    UINT32  VSize = Sections[s].Misc.VirtualSize;
    UINT32  AlignedEnd = (VSize + 0xFFFU) & ~0xFFFU;
    if (VAddr >= ImgSize || AlignedEnd <= VSize || VAddr + AlignedEnd > ImgSize) {
      continue;
    }

    // Start 16-byte aligned past VirtualSize inside the last 4 KiB page
    UINT32  StartOff = (VSize + 15U) & ~15U;
    if (StartOff + NeedBytes > AlignedEnd) {
      continue;
    }

    UINT32  Avail = AlignedEnd - StartOff;
    BOOLEAN Clean = TRUE;
    UINT32  k;
    for (k = 0; k < NeedBytes; k += 4) {
      if (*(volatile UINT32 *)(ImgBase + VAddr + StartOff + k) != 0) {
        Clean = FALSE;
        break;
      }
    }

    if (Clean) {
      *OutPadRva  = VAddr + StartOff;
      *OutPadSize = Avail;
      return TRUE;
    }
  }

  return FALSE;
}

/**
  Find contiguous zero-filled padding at the end of a permanent writable
  non-paged PE section (.data or CACHEALI — avoids ALMOSTRO / CFGRO).
**/
STATIC
BOOLEAN
FindRwDataSectionPadding (
  IN  UINT8                     *ImgBase,
  IN  UINT32                    ImgSize,
  IN  EFI_IMAGE_SECTION_HEADER  *Sections,
  IN  UINT16                    NumSections,
  IN  UINT32                    NeedBytes,
  OUT UINT32                    *OutPadRva
  )
{
  UINT16  s;

  for (s = 0; s < NumSections; s++) {
    UINT32  Chars = Sections[s].Characteristics;
    if ((Chars & EFI_IMAGE_SCN_MEM_WRITE) == 0 ||
        (Chars & EFI_IMAGE_SCN_MEM_NOT_PAGED) == 0 ||
        (Chars & EFI_IMAGE_SCN_MEM_DISCARDABLE) != 0)
    {
      continue;
    }

    // Only accept permanently writable sections (.data or CACHEALI)
    BOOLEAN  IsData     = (CompareMem (Sections[s].Name, ".data\0\0\0", 6) == 0);
    BOOLEAN  IsCacheAli = (CompareMem (Sections[s].Name, "CACHEALI", 8) == 0);
    if (!IsData && !IsCacheAli) {
      continue;
    }

    UINT32  VAddr      = Sections[s].VirtualAddress;
    UINT32  VSize      = Sections[s].Misc.VirtualSize;
    UINT32  AlignedEnd = (VSize + 0xFFFU) & ~0xFFFU;
    if (VAddr >= ImgSize || AlignedEnd <= VSize || VAddr + AlignedEnd > ImgSize) {
      continue;
    }

    UINT32  StartOff = (VSize + 63U) & ~63U;
    if (StartOff + NeedBytes > AlignedEnd) {
      continue;
    }

    BOOLEAN  Clean = TRUE;
    for (UINT32 k = 0; k < NeedBytes; k += 4) {
      if (*(volatile UINT32 *)(ImgBase + VAddr + StartOff + k) != 0) {
        Clean = FALSE;
        break;
      }
    }

    if (Clean) {
      *OutPadRva = VAddr + StartOff;
      return TRUE;
    }
  }

  return FALSE;
}

STATIC
VOID
PatchNtoskrnlSgiBroadcast (
  IN UINT8                     *ImgBase,
  IN EFI_IMAGE_NT_HEADERS64    *NtHdr,
  IN EFI_IMAGE_SECTION_HEADER  *Sections,
  IN UINT16                    NumSections
  )
{
  UINT32  ImgSize = NtHdr->OptionalHeader.SizeOfImage;
  UINT32  HitRvas[MAX_SGI_HITS];
  UINT8   HitRegs[MAX_SGI_HITS];
  UINTN   HitCount = 0;
  UINT32  TimerRvas[MAX_TIMER_HITS];
  UINT8   TimerRegs[MAX_TIMER_HITS];
  UINTN   TimerCount = 0;
  UINT32  GicdFixRva = 0;
  UINT32  GicdFixDst = 0;
  UINT32  ReadU32Rva = 0;
  UINT32  SyncExcRva = 0;
  UINT32  PsciCallRva = 0;
  UINT16  s;
  UINTN   i;

  for (s = 0; s < NumSections; s++) {
    if ((Sections[s].Characteristics & EFI_IMAGE_SCN_MEM_EXECUTE) == 0) {
      continue;
    }

    UINT32  VAddr = Sections[s].VirtualAddress;
    UINT32  ScanLen = Sections[s].Misc.VirtualSize;
    if (ScanLen == 0 || VAddr >= ImgSize) {
      continue;
    }

    if ((UINT64)VAddr + ScanLen > ImgSize) {
      ScanLen = ImgSize - VAddr;
    }

    ScanLen &= ~3U;
    for (UINT32 Off = 0; Off < ScanLen; Off += 4) {
      UINT32  Insn = *(volatile UINT32 *)(ImgBase + VAddr + Off);
      if ((Insn & INSN_MSR_SGI1R_MASK) == INSN_MSR_SGI1R_VAL) {
        UINT8  Reg = (UINT8)(Insn & 0x1FU);
        if (Reg == 31) {
          continue;  // XZR never has IRM=1
        }

        if (HitCount < MAX_SGI_HITS) {
          HitRvas[HitCount] = VAddr + Off;
          HitRegs[HitCount] = Reg;
          HitCount++;
        }
      } else if ((Insn & INSN_MSR_CVAL_MASK) == INSN_MSR_CVAL_VAL) {
        UINT8  Reg = (UINT8)(Insn & 0x1FU);
        if (TimerCount < MAX_TIMER_HITS) {
          TimerRvas[TimerCount] = VAddr + Off;
          TimerRegs[TimerCount] = Reg;
          TimerCount++;
        }
      } else if (mNeedGicdSecExtnFix && GicdFixRva == 0 &&
                 (Insn & INSN_MOVZ_FFE8_MASK) == INSN_MOVZ_FFE8_VAL)
      {
        // Locate HalpGicCheckDistributor: MOV #0xFFE8 (GICD_PIDR2) followed
        // within 10 insns by TBNZ Wt, #10 (GICD_TYPER.SecurityExtn check).
        for (UINT32 k = 4; k <= 40 && Off + k < ScanLen; k += 4) {
          UINT32  Next = *(volatile UINT32 *)(ImgBase + VAddr + Off + k);
          if ((Next & INSN_TBNZ_BIT10_MASK) == INSN_TBNZ_BIT10_VAL) {
            INT32  Imm14 = (INT32)((Next >> 5) & 0x3FFFU);
            if ((Imm14 & 0x2000) != 0) {
              Imm14 -= 0x4000;
            }

            GicdFixRva = VAddr + Off + k;
            GicdFixDst = (UINT32)((INT64)GicdFixRva + (INT64)Imm14 * 4);
            break;
          }
        }
      } else if (ReadU32Rva == 0 && Insn == 0xD2800023U && Off + 24 < ScanLen) {
        // Locate KiReadUserU32: mov x3, #1; mov x4, #0x12ac; ...; ldtr w0, [x0]
        if (*(volatile UINT32 *)(ImgBase + VAddr + Off + 4) == 0xD2825584U &&
            *(volatile UINT32 *)(ImgBase + VAddr + Off + 24) == 0xB8400800U)
        {
          ReadU32Rva = VAddr + Off;
        }
      } else if (SyncExcRva == 0 && Insn == 0xA9BA53F3U && Off + 36 <= ScanLen) {
        // Locate KiSynchronousException via KiExceptionDispatch caller:
        // stp x19, x20, [sp, #-96]! ... add x29, sp, #0x50; mov x1, sp; bl target
        if (*(volatile UINT32 *)(ImgBase + VAddr + Off + 24) == 0x910143FDU &&
            *(volatile UINT32 *)(ImgBase + VAddr + Off + 28) == 0x910003E1U)
        {
          UINT32  BlInsn = *(volatile UINT32 *)(ImgBase + VAddr + Off + 32);
          if ((BlInsn & 0xFC000000U) == 0x94000000U) {
            INT32  Imm26 = (INT32)(BlInsn & 0x03FFFFFFU);
            if ((Imm26 & 0x02000000) != 0) {
              Imm26 -= 0x04000000;
            }

            INT64  Target = (INT64)(VAddr + Off + 32) + (INT64)Imm26 * 4;
            if (Target >= 0 && (UINT64)Target + 160 <= ImgSize) {
              UINT32   TgtRva   = (UINT32)Target;
              BOOLEAN  HasPac   = (*(volatile UINT32 *)(ImgBase + TgtRva) == 0xD503237FU);
              BOOLEAN  HasLsr26 = FALSE;
              BOOLEAN  HasCmp15 = FALSE;
              for (UINT32 k = 4; k < 160; k += 4) {
                UINT32  W = *(volatile UINT32 *)(ImgBase + TgtRva + k);
                if ((W & 0xFFFFFC00U) == 0x531A7C00U) {
                  HasLsr26 = TRUE;
                }

                if ((W & 0xFFFFFC1FU) == 0x7100541FU) {
                  HasCmp15 = TRUE;
                }
              }

              if (HasPac && HasLsr26 && HasCmp15) {
                SyncExcRva = TgtRva;
              }
            }
          }
        }
      } else if (PsciCallRva == 0 && mPsciApBase != 0 &&
                 (Insn & 0xFF00001FU) == 0x18000000U)
      {
        // Locate HalpPsciStartProcessor: LDR W0, literal(0xC4000003) followed
        // within 16 instructions by BLR X15 (0xD63F01E0).
        INT32  Imm19 = (INT32)((Insn >> 5) & 0x7FFFFU);
        if ((Imm19 & 0x40000) != 0) {
          Imm19 -= 0x80000;
        }

        INT64  LitRva = (INT64)(VAddr + Off) + (INT64)Imm19 * 4;
        if (LitRva >= 0 && (UINT64)LitRva + 4 <= ImgSize &&
            *(volatile UINT32 *)(ImgBase + LitRva) == 0xC4000003U)
        {
          for (UINT32 k = 4; k <= 64 && Off + k < ScanLen; k += 4) {
            if (*(volatile UINT32 *)(ImgBase + VAddr + Off + k) == 0xD63F01E0U) {
              PsciCallRva = VAddr + Off + k;
              break;
            }
          }
        }
      }
    }
  }

  UINT32   PmuStubLen  = (UINT32)(GzPmuTrapStubEnd - GzPmuTrapStubStart);
  BOOLEAN  DoPmuTrap   = (SyncExcRva != 0 && ReadU32Rva != 0 && PmuStubLen > 0);
  UINT32   PsciStubLen = (UINT32)(GzPsciCpuOnStubEnd - GzPsciCpuOnStubStart);
  UINT32   PsciApLen   = (UINT32)(GzPsciApStubEnd - GzPsciApStubStart);
  UINT32   PsciSlotRva = 0;
  BOOLEAN  DoPsci      = FALSE;
  if (PsciCallRva != 0 && mPsciApBase != 0 && mCpuCount >= 2 &&
      PsciStubLen > 0 && PsciApLen > 0 && PsciApLen <= 0x40)
  {
    if (FindRwDataSectionPadding (ImgBase, ImgSize, Sections, NumSections,
                                  mCpuCount * 64U, &PsciSlotRva))
    {
      DoPsci = TRUE;
    }
  }

  SerialSay ("GZVM-WIN: ntoskrnl base=");
  SerialHex64 ((UINTN)ImgBase);
  SerialSay (" size=");
  SerialHex64 (ImgSize);
  SerialSay (" SGI=");
  SerialDec (HitCount);
  SerialSay (" CVAL=");
  SerialDec (TimerCount);
  SerialSay (" DSFIX=");
  SerialHex64 (GicdFixRva);
  SerialSay (" PMU=");
  SerialHex64 (SyncExcRva);
  SerialSay ("/");
  SerialHex64 (ReadU32Rva);
  SerialSay (" PSCI=");
  SerialHex64 (PsciCallRva);
  SerialSay ("/");
  SerialHex64 (PsciSlotRva);
  SerialSay ("\r\n");

  if (HitCount == 0 && TimerCount == 0 && GicdFixRva == 0 && !DoPmuTrap && !DoPsci) {
    return;
  }

  UINT32  NeedBytes = (UINT32)(HitCount * TRAMPOLINE_BYTES +
                               TimerCount * TIMER_TRAMP_BYTES +
                               (DoPmuTrap ? ((PmuStubLen + 15U) & ~15U) : 0U) +
                               (DoPsci ? (((PsciStubLen + 15U) & ~15U) + 8U) : 0U));
  UINT32  PadRva    = 0;
  UINT32  PadSize   = 0;
  if (!FindExecSectionPadding (ImgBase, ImgSize, Sections, NumSections,
                               NeedBytes, &PadRva, &PadSize))
  {
    SerialSay ("GZVM-WIN: no clean exec section padding for trampolines\r\n");
    return;
  }

  SerialSay ("GZVM-WIN: pad RVA=");
  SerialHex64 (PadRva);
  SerialSay (" avail=");
  SerialDec (PadSize);
  SerialSay (" mask=");
  SerialHex64 (mOnlineMask);
  SerialSay ("\r\n");

#ifdef GZVM_SGI_DRY_RUN
  for (i = 0; i < HitCount; i++) {
    SerialSay ("GZVM-WIN: [DRY-RUN] SGI RVA=");
    SerialHex64 (HitRvas[i]);
    SerialSay (" reg=X");
    SerialDec (HitRegs[i]);
    SerialSay ("\r\n");
  }
  for (i = 0; i < TimerCount; i++) {
    SerialSay ("GZVM-WIN: [DRY-RUN] CVAL RVA=");
    SerialHex64 (TimerRvas[i]);
    SerialSay (" reg=X");
    SerialDec (TimerRegs[i]);
    SerialSay ("\r\n");
  }
  return;
#endif

  UINT32  CurRva  = PadRva;
  UINTN   Patched = 0;
  for (i = 0; i < HitCount; i++) {
    UINT32  SiteRva  = HitRvas[i];
    UINT8   Reg      = HitRegs[i];
    UINT32  TrampRva = CurRva;
    UINT32  BrToTramp;
    UINT32  BrFastRet;
    UINT32  BrSlowRet;

    CurRva += TRAMPOLINE_BYTES;

    if (!EncodeArm64Branch (SiteRva, TrampRva, &BrToTramp) ||
        !EncodeArm64Branch (TrampRva + 8, SiteRva + 4, &BrFastRet) ||
        !EncodeArm64Branch (TrampRva + 68, SiteRva + 4, &BrSlowRet))
    {
      SerialSay ("GZVM-WIN: branch out of range for SGI RVA=");
      SerialHex64 (SiteRva);
      SerialSay ("\r\n");
      continue;
    }

    UINT32  *T = (UINT32 *)(ImgBase + TrampRva);
    // Fast path (IRM == 0): execute original MSR and jump back, zero stack touch
    T[0]  = 0xB7400060U | (UINT32)Reg;                             // TBNZ X<Reg>, #40, +12
    T[1]  = INSN_MSR_SGI1R_VAL | (UINT32)Reg;                      // MSR ICC_SGI1R_EL1, X<Reg>
    T[2]  = BrFastRet;                                             // B <Site+4>
    // Broadcast path (IRM == 1): split into IRM=0 | TargetList (other online CPUs)
    T[3]  = 0xA9BF2BE9U;                                           // STP X9, X10, [SP, #-16]!
    T[4]  = 0xA9BF33EBU;                                           // STP X11, X12, [SP, #-16]!
    T[5]  = 0x92680C0CU | ((UINT32)Reg << 5);                      // AND X12, X<Reg>, #0x0F000000
    T[6]  = 0xD53800A9U;                                           // MRS X9, MPIDR_EL1
    T[7]  = 0x92401D29U;                                           // AND X9, X9, #0xFF
    T[8]  = 0xD280002AU;                                           // MOV X10, #1
    T[9]  = 0x9AC9214AU;                                           // LSL X10, X10, X9
    T[10] = 0xD280000BU | (((UINT32)mOnlineMask & 0xFFFFU) << 5);  // MOV X11, #<AllOnlineMask>
    T[11] = 0x8A2A016BU;                                           // BIC X11, X11, X10
    T[12] = 0xAA0B018CU;                                           // ORR X12, X12, X11
    T[13] = 0xD518CBACU;                                           // MSR ICC_SGI1R_EL1, X12
    T[14] = 0xD5033FDFU;                                           // ISB
    T[15] = 0xA8C133EBU;                                           // LDP X11, X12, [SP], #16
    T[16] = 0xA8C12BE9U;                                           // LDP X9, X10, [SP], #16
    T[17] = BrSlowRet;                                             // B <Site+4>

    // Clean trampoline D-cache before publishing branch at SiteRva
    WriteBackInvalidateDataCacheRange (T, TRAMPOLINE_BYTES);
    *(volatile UINT32 *)(ImgBase + SiteRva) = BrToTramp;
    WriteBackInvalidateDataCacheRange (ImgBase + SiteRva, 4);
    Patched++;

    SerialSay ("GZVM-WIN: patched SGI RVA=");
    SerialHex64 (SiteRva);
    SerialSay (" X");
    SerialDec (Reg);
    SerialSay (" -> ");
    SerialHex64 (TrampRva);
    SerialSay ("\r\n");
  }

  // Patch MSR CNTV_CVAL_EL0, Xt: GenieZone sets CNTV_CTL_EL0.IMASK=1 on virtual
  // timer IRQ injection; Windows HAL only updates CNTV_CVAL_EL0 without clearing
  // IMASK, permanently silencing future timer interrupts.
  UINTN  TimerPatched = 0;
  for (i = 0; i < TimerCount; i++) {
    UINT32  SiteRva  = TimerRvas[i];
    UINT8   Reg      = TimerRegs[i];
    UINT32  TrampRva = CurRva;
    UINT32  BrToTramp;
    UINT32  BrRet;

    CurRva += TIMER_TRAMP_BYTES;

    if (!EncodeArm64Branch (SiteRva, TrampRva, &BrToTramp) ||
        !EncodeArm64Branch (TrampRva + 36, SiteRva + 4, &BrRet))
    {
      SerialSay ("GZVM-WIN: branch out of range for CVAL RVA=");
      SerialHex64 (SiteRva);
      SerialSay ("\r\n");
      continue;
    }

    UINT32  *T = (UINT32 *)(ImgBase + TrampRva);
    T[0] = INSN_MSR_CVAL_VAL | (UINT32)Reg;  // MSR CNTV_CVAL_EL0, X<Reg>
    T[1] = 0xA9BF2BE9U;                      // STP X9, X10, [SP, #-16]!
    T[2] = 0xD53BE329U;                      // MRS X9, CNTV_CTL_EL0
    T[3] = 0x36000089U;                      // TBZ W9, #0, +16 (skip if !ENABLE)
    T[4] = 0x36080069U;                      // TBZ W9, #1, +12 (skip if !IMASK)
    T[5] = 0x927EF929U;                      // BIC X9, X9, #2  (clear IMASK)
    T[6] = 0xD51BE329U;                      // MSR CNTV_CTL_EL0, X9
    T[7] = 0xD5033FDFU;                      // ISB
    T[8] = 0xA8C12BE9U;                      // LDP X9, X10, [SP], #16
    T[9] = BrRet;                            // B <Site+4>

    WriteBackInvalidateDataCacheRange (T, TIMER_TRAMP_BYTES);
    *(volatile UINT32 *)(ImgBase + SiteRva) = BrToTramp;
    WriteBackInvalidateDataCacheRange (ImgBase + SiteRva, 4);
    TimerPatched++;

    SerialSay ("GZVM-WIN: patched CVAL RVA=");
    SerialHex64 (SiteRva);
    SerialSay (" X");
    SerialDec (Reg);
    SerialSay (" -> ");
    SerialHex64 (TrampRva);
    SerialSay ("\r\n");
  }

  if (GicdFixRva != 0) {
    UINT32  BrSkip;
    if (EncodeArm64Branch (GicdFixRva, GicdFixDst, &BrSkip)) {
      *(volatile UINT32 *)(ImgBase + GicdFixRva) = BrSkip;
      WriteBackInvalidateDataCacheRange (ImgBase + GicdFixRva, 4);
      SerialSay ("GZVM-WIN: patched GICD SecurityExtn RVA=");
      SerialHex64 (GicdFixRva);
      SerialSay (" -> ");
      SerialHex64 (GicdFixDst);
      SerialSay ("\r\n");
    }
  }

  BOOLEAN  PmuPatched = FALSE;
  if (DoPmuTrap) {
    UINT32  PmuRva      = CurRva;
    UINT32  OffOrig     = (UINT32)(GzPmuTrapPatchOrig - GzPmuTrapStubStart);
    UINT32  OffReadU32  = (UINT32)(GzPmuTrapPatchReadU32 - GzPmuTrapStubStart);
    UINT32  BrToPmu;
    UINT32  BrToOrig;
    UINT32  BlReadU32;

    CurRva += ((PmuStubLen + 15U) & ~15U);

    if (EncodeArm64Branch (SyncExcRva, PmuRva, &BrToPmu) &&
        EncodeArm64Branch (PmuRva + OffOrig, SyncExcRva + 4, &BrToOrig) &&
        EncodeArm64BranchLink (PmuRva + OffReadU32, ReadU32Rva, &BlReadU32))
    {
      CopyMem (ImgBase + PmuRva, GzPmuTrapStubStart, PmuStubLen);
      *(volatile UINT32 *)(ImgBase + PmuRva + OffOrig)    = BrToOrig;
      *(volatile UINT32 *)(ImgBase + PmuRva + OffReadU32) = BlReadU32;
      WriteBackInvalidateDataCacheRange (ImgBase + PmuRva, PmuStubLen);
      *(volatile UINT32 *)(ImgBase + SyncExcRva) = BrToPmu;
      WriteBackInvalidateDataCacheRange (ImgBase + SyncExcRva, 4);
      PmuPatched = TRUE;

      SerialSay ("GZVM-WIN: patched PMU trap RVA=");
      SerialHex64 (SyncExcRva);
      SerialSay (" -> ");
      SerialHex64 (PmuRva);
      SerialSay (" len=");
      SerialDec (PmuStubLen);
      SerialSay ("\r\n");
    }
  }

  BOOLEAN  PsciPatched = FALSE;
  if (DoPsci) {
    UINT32  PsciRva  = (CurRva + 7U) & ~7U;
    UINT32  OffAdrp  = (UINT32)(GzPsciCpuOnPatchAdrp - GzPsciCpuOnStubStart);
    UINT32  OffAdd   = (UINT32)(GzPsciCpuOnPatchAdd - GzPsciCpuOnStubStart);
    UINT32  OffBase  = (UINT32)(GzPsciCpuOnApBase - GzPsciCpuOnStubStart);
    UINT32  BlToPsci;

    CurRva = PsciRva + ((PsciStubLen + 15U) & ~15U);

    if (EncodeArm64BranchLink (PsciCallRva, PsciRva, &BlToPsci)) {
      UINT64  AdrpRva   = (UINT64)PsciRva + OffAdrp;
      INT64   PageDelta = ((INT64)(PsciSlotRva & ~0xFFFU) - (INT64)(AdrpRva & ~0xFFFULL)) >> 12;
      UINT32  ImmLo     = (UINT32)(PageDelta & 3);
      UINT32  ImmHi     = (UINT32)((PageDelta >> 2) & 0x7FFFF);
      UINT32  AdrpInsn  = 0x9000000AU | (ImmLo << 29) | (ImmHi << 5);
      UINT32  AddInsn   = 0x9100014AU | ((PsciSlotRva & 0xFFFU) << 10);

      // Populate per-CPU AP stub pages with physical slot addresses
      for (UINT32 c = 1; c < mCpuCount; c++) {
        UINT8  *ApPage = (UINT8 *)(UINTN)(mPsciApBase + EFI_PAGES_TO_SIZE (c));
        CopyMem (ApPage, GzPsciApStubStart, PsciApLen);
        *(UINT64 *)(ApPage + 0x40) = (UINT64)(UINTN)ImgBase + PsciSlotRva + (UINT64)c * 64ULL;
        *(UINT64 *)(ApPage + 0x50) = 0ULL;
        WriteBackInvalidateDataCacheRange (ApPage, EFI_PAGE_SIZE);
        InvalidateInstructionCacheRange (ApPage, EFI_PAGE_SIZE);
      }

      CopyMem (ImgBase + PsciRva, GzPsciCpuOnStubStart, PsciStubLen);
      *(volatile UINT32 *)(ImgBase + PsciRva + OffAdrp) = AdrpInsn;
      *(volatile UINT32 *)(ImgBase + PsciRva + OffAdd)  = AddInsn;
      *(volatile UINT64 *)(ImgBase + PsciRva + OffBase) = mPsciApBase;
      WriteBackInvalidateDataCacheRange (ImgBase + PsciRva, PsciStubLen);

      *(volatile UINT32 *)(ImgBase + PsciCallRva) = BlToPsci;
      WriteBackInvalidateDataCacheRange (ImgBase + PsciCallRva, 4);
      PsciPatched = TRUE;

      SerialSay ("GZVM-WIN: patched PSCI CPU_ON RVA=");
      SerialHex64 (PsciCallRva);
      SerialSay (" -> ");
      SerialHex64 (PsciRva);
      SerialSay (" slots=");
      SerialHex64 (PsciSlotRva);
      SerialSay ("\r\n");
    }
  }

  if (Patched > 0 || TimerPatched > 0 || GicdFixRva != 0 || PmuPatched || PsciPatched) {
    InvalidateInstructionCacheRange (ImgBase, ImgSize);
    SerialSay ("GZVM-WIN: trampolines active SGI=");
    SerialDec (Patched);
    SerialSay (" CVAL=");
    SerialDec (TimerPatched);
    SerialSay (" DSFIX=");
    SerialDec (GicdFixRva != 0 ? 1 : 0);
    SerialSay (" PMU=");
    SerialDec (PmuPatched ? 1 : 0);
    SerialSay (" PSCI=");
    SerialDec (PsciPatched ? 1 : 0);
    SerialSay ("\r\n");
  }
}

STATIC
VOID
EFIAPI
OnExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINTN  r;

  // 1. Scan EfiLoaderCode / EfiLoaderData for ntoskrnl.exe and patch IRM=1 SGIs
  for (r = 0; r < mLoaderRegionCount; r++) {
    UINT64  Addr = mLoaderRegions[r].Start;
    UINT64  End  = mLoaderRegions[r].End;

    // PE images loaded by winload.efi are 4 KiB page-aligned
    for (; Addr + 0x400000ULL <= End; Addr += EFI_PAGE_SIZE) {
      UINT8                     *Ptr = (UINT8 *)(UINTN)Addr;
      if (Ptr[0] != 'M' || Ptr[1] != 'Z') {
        continue;
      }

      EFI_IMAGE_NT_HEADERS64    *NtHdr = NULL;
      EFI_IMAGE_SECTION_HEADER  *Secs  = NULL;
      UINT16                    NumSec = 0;
      if (IsNtoskrnlPeImage (Ptr, End - Addr, &NtHdr, &Secs, &NumSec)) {
        PatchNtoskrnlSgiBroadcast (Ptr, NtHdr, Secs, NumSec);
        Addr += (NtHdr->OptionalHeader.SizeOfImage & ~0xFFFULL);
      }
    }
  }

  // 2. If ACPI Parking Protocol v1 was armed, bring up secondary CPUs with context_id=0
  if (mParkingArmed) {
    for (UINT32 c = 1; c < mCpuCount; c++) {
      if (mCpus[c].StubPa != 0) {
        INT64  Rc = GzPsciCpuOnHvc (mCpus[c].Mpidr, mCpus[c].StubPa, 0);
        if (Rc != 0) {
          SerialSay ("GZVM-WIN: PSCI_CPU_ON failed cpu=");
          SerialDec (c);
          SerialSay (" rc=");
          SerialHex64 ((UINT64)Rc);
          SerialSay ("\r\n");
        }
      }
    }
  }
}

EFI_STATUS
EFIAPI
GzvmWinCompatEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  EFI_EVENT   ReadyEvent;
  EFI_EVENT   BeforeEvent;
  EFI_EVENT   ExitEvent;

  Status = EfiCreateEventReadyToBootEx (
             TPL_CALLBACK,
             OnReadyToBoot,
             NULL,
             &ReadyEvent
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  OnBeforeExitBootServices,
                  NULL,
                  &gEfiEventBeforeExitBootServicesGuid,
                  &BeforeEvent
                  );
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (ReadyEvent);
    return Status;
  }

  Status = gBS->CreateEventEx (
                  EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  OnExitBootServices,
                  NULL,
                  &gEfiEventExitBootServicesGuid,
                  &ExitEvent
                  );
  if (EFI_ERROR (Status)) {
    gBS->CloseEvent (BeforeEvent);
    gBS->CloseEvent (ReadyEvent);
  }

  return Status;
}
