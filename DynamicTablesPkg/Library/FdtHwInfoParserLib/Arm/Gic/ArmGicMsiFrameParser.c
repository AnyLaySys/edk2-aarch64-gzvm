/** @file
  Arm Gic Msi frame Parser.

  Copyright (c) 2021, ARM Limited. All rights reserved.<BR>
  SPDX-License-Identifier: BSD-2-Clause-Patent

  @par Reference(s):
  - linux/Documentation/devicetree/bindings/interrupt-controller/arm,gic.yaml
  - linux/Documentation/devicetree/bindings/interrupt-controller/arm,gic-v3.yaml
**/

#include <IndustryStandard/Acpi65.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/FdtLib.h>
#include "CmObjectDescUtility.h"
#include "FdtHwInfoParser.h"
#include "Arm/Gic/ArmGicDispatcher.h"
#include "Arm/Gic/ArmGicMsiFrameParser.h"

/** List of "compatible" property values for Msi-frame nodes.

  Any other "compatible" value is not supported by this module.
*/
STATIC CONST COMPATIBILITY_STR  MsiFrameCompatibleStr[] = {
  { "arm,gic-v2m-frame" }
};

/** COMPATIBILITY_INFO structure for the MSI frame.
*/
STATIC CONST COMPATIBILITY_INFO  MsiFrameCompatibleInfo = {
  ARRAY_SIZE (MsiFrameCompatibleStr),
  MsiFrameCompatibleStr
};

/** Parse a Msi frame node.

  @param [in]  Fdt            Pointer to a Flattened Device Tree (Fdt).
  @param [in]  MsiFrameNode   Offset of a Msi frame node.
  @param [in]  MsiFrameId     Frame ID.
  @param [out] MsiFrameInfo   The CM_ARM_GIC_MSI_FRAME_INFO to populate.

  @retval EFI_SUCCESS             The function completed successfully.
  @retval EFI_ABORTED             An error occurred.
  @retval EFI_INVALID_PARAMETER   Invalid parameter.
**/
STATIC
EFI_STATUS
EFIAPI
MsiFrameNodeParser (
  IN  CONST VOID                 *Fdt,
  IN  INT32                      MsiFrameNode,
  IN  UINT32                     MsiFrameId,
  OUT CM_ARM_GIC_MSI_FRAME_INFO  *MsiFrameInfo
  )
{
  EFI_STATUS   Status;
  INT32        AddressCells;
  CONST UINT8  *Data;
  INT32        DataSize;

  if ((Fdt == NULL) ||
      (MsiFrameInfo == NULL))
  {
    ASSERT (0);
    return EFI_INVALID_PARAMETER;
  }

  Status = FdtGetParentAddressInfo (Fdt, MsiFrameNode, &AddressCells, NULL);
  if (EFI_ERROR (Status)) {
    ASSERT (0);
    return Status;
  }

  // Don't support more than 64 bits and less than 32 bits addresses.
  if ((AddressCells < 1)  ||
      (AddressCells > 2))
  {
    ASSERT (0);
    return EFI_ABORTED;
  }

  Data = FdtGetProp (Fdt, MsiFrameNode, "reg", &DataSize);
  if ((Data == NULL) || (DataSize < (INT32)(AddressCells * sizeof (UINT32)))) {
    // If error or not enough space.
    ASSERT (0);
    return EFI_ABORTED;
  }

  if (AddressCells == 2) {
    MsiFrameInfo->PhysicalBaseAddress = Fdt64ToCpu (*(UINT64 *)Data);
  } else {
    MsiFrameInfo->PhysicalBaseAddress = Fdt32ToCpu (*(UINT32 *)Data);
  }

  MsiFrameInfo->GicMsiFrameId = MsiFrameId;

  //
  // GICv2m frames advertise their SPI range through the MSI_TYPER register,
  // but also expose it as "arm,msi-base-spi"/"arm,msi-num-spis" in the FDT.
  // Publish those values explicitly in ACPI so an OS can use the frame
  // without knowing how to read the register first.  qemu-gzvm places this
  // frame under a GICv3 controller (the GZ hypervisor has no ITS), so these
  // properties are the only description Windows gets of the MSI frame.
  //
  {
    UINT32  SPIBase;
    UINT32  SPICount;

    SPIBase  = 0;
    SPICount = 0;

    Data = FdtGetProp (Fdt, MsiFrameNode, "arm,msi-base-spi", &DataSize);
    if ((Data != NULL) && (DataSize == sizeof (UINT32))) {
      SPIBase = Fdt32ToCpu (*(UINT32 *)Data);
    }

    Data = FdtGetProp (Fdt, MsiFrameNode, "arm,msi-num-spis", &DataSize);
    if ((Data != NULL) && (DataSize == sizeof (UINT32))) {
      SPICount = Fdt32ToCpu (*(UINT32 *)Data);
    }

    if ((SPIBase <= MAX_UINT16) && (SPICount <= MAX_UINT16)) {
      MsiFrameInfo->SPIBase  = (UINT16)SPIBase;
      MsiFrameInfo->SPICount = (UINT16)SPICount;
      if ((SPIBase != 0) && (SPICount != 0)) {
        MsiFrameInfo->Flags = EFI_ACPI_6_5_SPI_COUNT_BASE_SELECT;
      }
    }
  }

  return EFI_SUCCESS;
}

/** Parse a GIC MSI frame described by "mbi-ranges" / "mbi-alias".

  crosvm's GenieZone and Gunyah backends describe the message-based interrupt
  doorbell on the GICv3 node itself:

    mbi-ranges = <base INTID, count>;
    mbi-alias  = <doorbell base address>;

  This is the same GICv2m-style frame that arm,gic-v2m-frame describes, so it
  maps directly to a MADT GIC MSI Frame with SPI_COUNT_BASE_SELECT set (the
  INTIDs in mbi-ranges are absolute, e.g. 64..127).  The caller prefers a
  real arm,gic-v2m-frame node when one is present so a tree carrying both
  descriptions only produces one MADT structure.

  @param [in]  Fdt            Pointer to a Flattened Device Tree (Fdt).
  @param [in]  MbiNode        Offset of the node carrying the properties.
  @param [in]  MsiFrameId     Frame ID.
  @param [out] MsiFrameInfo   The CM_ARM_GIC_MSI_FRAME_INFO to populate.

  @retval EFI_SUCCESS             The function completed successfully.
  @retval EFI_NOT_FOUND           The node does not describe an MBI frame.
  @retval EFI_INVALID_PARAMETER   Invalid parameter.
**/
STATIC
EFI_STATUS
MbiFrameNodeParser (
  IN  CONST VOID                 *Fdt,
  IN  INT32                      MbiNode,
  IN  UINT32                     MsiFrameId,
  OUT CM_ARM_GIC_MSI_FRAME_INFO  *MsiFrameInfo
  )
{
  CONST UINT8  *Data;
  INT32        DataSize;
  UINT64       Base;
  UINT32       IntidBase;
  UINT32       IntidCount;

  if ((Fdt == NULL) ||
      (MsiFrameInfo == NULL))
  {
    ASSERT (0);
    return EFI_INVALID_PARAMETER;
  }

  Data = FdtGetProp (Fdt, MbiNode, "mbi-alias", &DataSize);
  if (Data == NULL) {
    return EFI_NOT_FOUND;
  }

  if (DataSize == sizeof (UINT64)) {
    Base = Fdt64ToCpu (ReadUnaligned64 (Data));
  } else if (DataSize == sizeof (UINT32)) {
    Base = Fdt32ToCpu (ReadUnaligned32 (Data));
  } else {
    return EFI_NOT_FOUND;
  }

  Data = FdtGetProp (Fdt, MbiNode, "mbi-ranges", &DataSize);
  if ((Data == NULL) || (DataSize < (INT32)(2 * sizeof (UINT32)))) {
    return EFI_NOT_FOUND;
  }

  IntidBase  = Fdt32ToCpu (ReadUnaligned32 (Data));
  IntidCount = Fdt32ToCpu (ReadUnaligned32 (Data + sizeof (UINT32)));

  if ((Base == 0) || (IntidCount == 0)) {
    return EFI_NOT_FOUND;
  }

  if ((IntidBase > MAX_UINT16) || (IntidCount > MAX_UINT16)) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: MBI range %u..%u does not fit a MADT GIC MSI Frame\n",
      __func__,
      IntidBase,
      IntidBase + IntidCount - 1
      ));
    return EFI_UNSUPPORTED;
  }

  ZeroMem (MsiFrameInfo, sizeof (*MsiFrameInfo));
  MsiFrameInfo->GicMsiFrameId       = MsiFrameId;
  MsiFrameInfo->PhysicalBaseAddress = Base;
  MsiFrameInfo->SPIBase             = (UINT16)IntidBase;
  MsiFrameInfo->SPICount            = (UINT16)IntidCount;
  MsiFrameInfo->Flags               = EFI_ACPI_6_5_SPI_COUNT_BASE_SELECT;

  return EFI_SUCCESS;
}

/** Add a CM_ARM_GIC_MSI_FRAME_INFO object for an MBI frame node.

  @param [in]  FdtParserHandle A handle to the parser instance.
  @param [in]  MbiNode         Node carrying mbi-ranges/mbi-alias.
  @param [in]  MsiFrameId      Frame ID.
  @param [out] MsiFrameInfo    Populated MSI frame information.

  @retval EFI_SUCCESS           The object was added.
  @retval EFI_NOT_FOUND         The node is not an MBI frame node.
  @retval other                 Error.
**/
STATIC
EFI_STATUS
AddMbiFrameNode (
  IN  CONST FDT_HW_INFO_PARSER_HANDLE  FdtParserHandle,
  IN        INT32                      MbiNode,
  IN        UINT32                     MsiFrameId,
  OUT       CM_ARM_GIC_MSI_FRAME_INFO  *MsiFrameInfo
  )
{
  EFI_STATUS  Status;

  Status = MbiFrameNodeParser (
             FdtParserHandle->Fdt,
             MbiNode,
             MsiFrameId,
             MsiFrameInfo
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return AddSingleCmObj (
           FdtParserHandle,
           CREATE_CM_ARM_OBJECT_ID (EArmObjGicMsiFrameInfo),
           MsiFrameInfo,
           sizeof (CM_ARM_GIC_MSI_FRAME_INFO),
           NULL
           );
}

/** Parse the GIC MBI frame described by mbi-ranges / mbi-alias.

  The properties are usually on the interrupt-controller node itself (which is
  the branch passed to ArmGicMsiFrameInfoParser), but also accept a descendant
  carrying the properties.

  @param [in]  FdtParserHandle A handle to the parser instance.
  @param [in]  FdtBranch       Interrupt-controller node.

  @retval EFI_SUCCESS             A frame was added.
  @retval EFI_NOT_FOUND           No MBI frame description found.
  @retval EFI_UNSUPPORTED         The range cannot be represented.
  @retval other                   Error.
**/
STATIC
EFI_STATUS
MbiFrameInfoParser (
  IN  CONST FDT_HW_INFO_PARSER_HANDLE  FdtParserHandle,
  IN        INT32                      FdtBranch
  )
{
  EFI_STATUS                 Status;
  INT32                      Node;
  UINT32                     Count;
  UINT32                     Index;
  UINT32                     MsiFrameId;
  CM_ARM_GIC_MSI_FRAME_INFO  MsiFrameInfo;
  VOID                       *Fdt;

  Fdt = FdtParserHandle->Fdt;

  //
  // crosvm puts the two properties directly on the GIC node, which is the
  // branch, so check it before searching descendants (the branch node itself
  // is skipped by FdtGetNextPropNodeInBranch).
  //
  ZeroMem (&MsiFrameInfo, sizeof (MsiFrameInfo));
  Status = AddMbiFrameNode (FdtParserHandle, FdtBranch, 0, &MsiFrameInfo);
  if (!EFI_ERROR (Status)) {
    return EFI_SUCCESS;
  }

  if (Status != EFI_NOT_FOUND) {
    return Status;
  }

  Status = FdtCountPropNodeInBranch (Fdt, FdtBranch, "mbi-ranges", &Count);
  if (EFI_ERROR (Status)) {
    ASSERT (Status == EFI_NOT_FOUND);
    return EFI_NOT_FOUND;
  }

  if (Count == 0) {
    return EFI_NOT_FOUND;
  }

  Node       = FdtBranch;
  MsiFrameId = 0;
  for (Index = 0; Index < Count; Index++) {
    Status = FdtGetNextPropNodeInBranch (
               Fdt,
               FdtBranch,
               "mbi-ranges",
               &Node
               );
    if (EFI_ERROR (Status)) {
      ASSERT (Status == EFI_NOT_FOUND);
      return EFI_NOT_FOUND;
    }

    ZeroMem (&MsiFrameInfo, sizeof (MsiFrameInfo));
    Status = AddMbiFrameNode (FdtParserHandle, Node, MsiFrameId, &MsiFrameInfo);
    if (Status == EFI_NOT_FOUND) {
      continue;
    }

    if (EFI_ERROR (Status)) {
      return Status;
    }

    MsiFrameId++;
  }

  return MsiFrameId > 0 ? EFI_SUCCESS : EFI_NOT_FOUND;
}

/** CM_ARM_GIC_MSI_FRAME_INFO parser function.

  The following structure is populated:
  typedef struct CmArmGicMsiFrameInfo {
    UINT32  GicMsiFrameId;                    // {Populated}
    UINT64  PhysicalBaseAddress;              // {Populated}
    UINT32  Flags;                            // {default = 0}
    UINT16  SPICount;
    UINT16  SPIBase;
  } CM_ARM_GIC_MSI_FRAME_INFO;

  A parser parses a Device Tree to populate a specific CmObj type. None,
  one or many CmObj can be created by the parser.
  The created CmObj are then handed to the parser's caller through the
  HW_INFO_ADD_OBJECT interface.
  This can also be a dispatcher. I.e. a function that not parsing a
  Device Tree but calling other parsers.

  @param [in]  FdtParserHandle A handle to the parser instance.
  @param [in]  FdtBranch       When searching for DT node name, restrict
                               the search to this Device Tree branch.

  @retval EFI_SUCCESS             The function completed successfully.
  @retval EFI_ABORTED             An error occurred.
  @retval EFI_INVALID_PARAMETER   Invalid parameter.
  @retval EFI_NOT_FOUND           Not found.
  @retval EFI_UNSUPPORTED         Unsupported.
**/
EFI_STATUS
EFIAPI
ArmGicMsiFrameInfoParser (
  IN  CONST FDT_HW_INFO_PARSER_HANDLE  FdtParserHandle,
  IN        INT32                      FdtBranch
  )
{
  EFI_STATUS  Status;
  INT32       MsiFrameNode;
  UINT32      MsiFrameNodeCount;

  UINT32                     Index;
  CM_ARM_GIC_MSI_FRAME_INFO  MsiFrameInfo;
  VOID                       *Fdt;

  if (FdtParserHandle == NULL) {
    ASSERT (0);
    return EFI_INVALID_PARAMETER;
  }

  Fdt = FdtParserHandle->Fdt;

  //
  // Count the arm,gic-v2m-frame nodes.  A GICv3 controller may also have an
  // ITS node carrying "msi-controller"; only the GICv2m frame belongs in the
  // MADT GIC MSI Frame structure, so search by compatible instead of by
  // "msi-controller".
  //
  Status = FdtCountCompatNodeInBranch (
             Fdt,
             FdtBranch,
             &MsiFrameCompatibleInfo,
             &MsiFrameNodeCount
             );
  if (EFI_ERROR (Status)) {
    ASSERT (0);
    return Status;
  }

  if (MsiFrameNodeCount == 0) {
    //
    // No arm,gic-v2m-frame child.  crosvm's Gunyah/GenieZone GICv3 node may
    // instead describe its MSI doorbell through mbi-ranges/mbi-alias; use
    // that as the fallback.  A tree carrying both descriptions only yields
    // the v2m frame, so the MADT never gets two entries for the same frame.
    //
    return MbiFrameInfoParser (FdtParserHandle, FdtBranch);
  }

  // Parse each arm,gic-v2m-frame node.
  MsiFrameNode = FdtBranch;
  for (Index = 0; Index < MsiFrameNodeCount; Index++) {
    ZeroMem (&MsiFrameInfo, sizeof (CM_ARM_GIC_MSI_FRAME_INFO));

    Status = FdtGetNextCompatNodeInBranch (
               Fdt,
               FdtBranch,
               &MsiFrameCompatibleInfo,
               &MsiFrameNode
               );
    if (EFI_ERROR (Status)) {
      ASSERT (0);
      if (Status == EFI_NOT_FOUND) {
        // Should have found the node.
        Status = EFI_ABORTED;
      }

      return Status;
    }

    // Parse the Msi information.
    Status = MsiFrameNodeParser (
               Fdt,
               MsiFrameNode,
               Index,
               &MsiFrameInfo
               );
    if (EFI_ERROR (Status)) {
      ASSERT (0);
      return Status;
    }

    // Add the CmObj to the Configuration Manager.
    Status = AddSingleCmObj (
               FdtParserHandle,
               CREATE_CM_ARM_OBJECT_ID (EArmObjGicMsiFrameInfo),
               &MsiFrameInfo,
               sizeof (CM_ARM_GIC_MSI_FRAME_INFO),
               NULL
               );
    if (EFI_ERROR (Status)) {
      ASSERT (0);
      return Status;
    }
  } // for

  return Status;
}
