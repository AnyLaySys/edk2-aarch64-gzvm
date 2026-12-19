/** @file
  SimpleFbDxe: UEFI Graphics Output Protocol driver for the device tree
  "simple-framebuffer" node.

  crosvm's DroidVM screen ("simplefb") hands the guest a pre-allocated linear
  framebuffer and describes it in the FDT:

    framebuffer@50000000 {
      compatible = "simple-framebuffer";
      reg = <0x0 0x50000000 0x0 0x...>;
      width = <1280>;
      height = <720>;
      stride = <5120>;
      format = "a8r8g8b8";
    };

  There is no fw_cfg/ramfb device in that VM, so QemuRamfbDxe and VirtioGpuDxe
  cannot provide a GOP.  This driver publishes the framebuffer as GOP so the
  UEFI console and Windows' Basic Display driver work.

  Portions are derived from the BSD-2-Clause-Patent SimpleFbDxe by the DuoWoA
  and AlohaWoA authors (as shipped in DroidVM's edk2-gunyah GunyahPkg); the
  FDT parsing and format/stride handling here are adapted to ArmVirtPkg.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/FrameBufferBltLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Protocol/Cpu.h>
#include <Protocol/FdtClient.h>
#include <Protocol/GraphicsOutput.h>

typedef struct {
  VENDOR_DEVICE_PATH      DisplayDevicePath;
  EFI_DEVICE_PATH_PROTOCOL EndDevicePath;
} SIMPLEFB_DEVICE_PATH;

STATIC SIMPLEFB_DEVICE_PATH  mSimpleFbDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      {
        (UINT8)(sizeof (VENDOR_DEVICE_PATH)),
        (UINT8)((sizeof (VENDOR_DEVICE_PATH)) >> 8)
      }
    },
    EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    {
      (UINT8)(sizeof (EFI_DEVICE_PATH_PROTOCOL)),
      0
    }
  }
};

STATIC FRAME_BUFFER_CONFIGURE              *mFrameBufferBltLibConfigure;
STATIC UINTN                               mFrameBufferBltLibConfigureSize;
STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL        mSimpleFbGop;
STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE   mSimpleFbGopMode;
STATIC EFI_GRAPHICS_OUTPUT_MODE_INFORMATION mSimpleFbModeInfo;

STATIC
EFI_STATUS
EFIAPI
SimpleFbQueryMode (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL          *This,
  IN  UINT32                                ModeNumber,
  OUT UINTN                                 *SizeOfInfo,
  OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION  **Info
  )
{
  EFI_STATUS  Status;

  if ((This == NULL) || (SizeOfInfo == NULL) || (Info == NULL) ||
      (This->Mode == NULL) || (This->Mode->Info == NULL))
  {
    return EFI_INVALID_PARAMETER;
  }

  if (ModeNumber != 0) {
    return EFI_INVALID_PARAMETER;
  }

  Status = gBS->AllocatePool (
                  EfiBootServicesData,
                  sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION),
                  (VOID **)Info
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  CopyMem (*Info, This->Mode->Info, sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION));
  *SizeOfInfo = sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SimpleFbSetMode (
  IN  EFI_GRAPHICS_OUTPUT_PROTOCOL  *This,
  IN  UINT32                        ModeNumber
  )
{
  if (ModeNumber != 0) {
    return EFI_UNSUPPORTED;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
SimpleFbBlt (
  IN     EFI_GRAPHICS_OUTPUT_PROTOCOL       *This,
  IN     EFI_GRAPHICS_OUTPUT_BLT_PIXEL      *BltBuffer OPTIONAL,
  IN     EFI_GRAPHICS_OUTPUT_BLT_OPERATION  BltOperation,
  IN     UINTN                              SourceX,
  IN     UINTN                              SourceY,
  IN     UINTN                              DestinationX,
  IN     UINTN                              DestinationY,
  IN     UINTN                              Width,
  IN     UINTN                              Height,
  IN     UINTN                              Delta OPTIONAL
  )
{
  RETURN_STATUS  Status;
  EFI_TPL        Tpl;

  if (mFrameBufferBltLibConfigure == NULL) {
    return EFI_NOT_READY;
  }

  //
  // Raise to TPL_NOTIFY so a timer/cursor event cannot interleave with the
  // framebuffer update.
  //
  Tpl    = gBS->RaiseTPL (TPL_NOTIFY);
  Status = FrameBufferBlt (
             mFrameBufferBltLibConfigure,
             BltBuffer,
             BltOperation,
             SourceX,
             SourceY,
             DestinationX,
             DestinationY,
             Width,
             Height,
             Delta
             );
  gBS->RestoreTPL (Tpl);

  return RETURN_ERROR (Status) ? EFI_INVALID_PARAMETER : EFI_SUCCESS;
}

STATIC
EFI_STATUS
SimpleFbReadU32Prop (
  IN  FDT_CLIENT_PROTOCOL  *FdtClient,
  IN  INT32                Node,
  IN  CONST CHAR8          *Name,
  OUT UINT32               *Value
  )
{
  CONST VOID  *Prop;
  UINT32      Size;
  EFI_STATUS  Status;

  Status = FdtClient->GetNodeProperty (FdtClient, Node, Name, &Prop, &Size);
  if (EFI_ERROR (Status) || (Prop == NULL) || (Size < sizeof (UINT32))) {
    return EFI_NOT_FOUND;
  }

  *Value = SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)Prop));
  return EFI_SUCCESS;
}

STATIC
BOOLEAN
SimpleFbPropEqualsString (
  IN CONST VOID   *Prop,
  IN UINT32       PropSize,
  IN CONST CHAR8  *String
  )
{
  UINTN  Len;

  if ((Prop == NULL) || (String == NULL)) {
    return FALSE;
  }

  Len = AsciiStrLen (String);
  if (PropSize < (Len + 1)) {
    return FALSE;
  }

  return (BOOLEAN)((AsciiStrnCmp ((CONST CHAR8 *)Prop, String, Len) == 0) &&
                   (((CONST CHAR8 *)Prop)[Len] == '\0'));
}

/**
  Configure the CPU MMU attributes for the framebuffer and make sure it is
  mapped.  The framebuffer can live outside the RAM block (crosvm's fixed
  0x50000000 window) or be carved out of reserved memory.
**/
STATIC
EFI_STATUS
SimpleFbMapMemory (
  IN  EFI_PHYSICAL_ADDRESS  FrameBufferBase,
  IN  UINTN                 FrameBufferSize
  )
{
  EFI_CPU_ARCH_PROTOCOL  *CpuArch;
  EFI_PHYSICAL_ADDRESS   AlignedBase;
  UINT64                 AlignedSize;
  EFI_STATUS             Status;

  Status = gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&CpuArch);
  if (EFI_ERROR (Status) || (CpuArch == NULL)) {
    DEBUG ((DEBUG_ERROR, "%a: CPU Arch protocol not available\n", __func__));
    return Status;
  }

  AlignedBase = FrameBufferBase & ~((EFI_PHYSICAL_ADDRESS)EFI_PAGE_SIZE - 1);
  AlignedSize = ALIGN_VALUE (FrameBufferBase + FrameBufferSize, EFI_PAGE_SIZE) -
                AlignedBase;

  //
  // A write-through framebuffer avoids stale cached scanout on the host side
  // (the host maps the same memory as a linear dmabuf).  It is non-executable.
  //
  Status = CpuArch->SetMemoryAttributes (
                      CpuArch,
                      AlignedBase,
                      AlignedSize,
                      EFI_MEMORY_WT | EFI_MEMORY_XP
                      );
  if (EFI_ERROR (Status)) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: cannot map framebuffer 0x%Lx+0x%Lx: %r\n",
      __func__,
      (UINT64)AlignedBase,
      AlignedSize,
      Status
      ));
  }

  return Status;
}

EFI_STATUS
EFIAPI
SimpleFbDxeInitialize (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                  Status;
  EFI_HANDLE                  Handle;
  FDT_CLIENT_PROTOCOL         *FdtClient;
  INT32                       Node;
  CONST VOID                  *Prop;
  UINT32                      PropSize;
  UINT64                      FrameBufferAddress;
  UINT64                      RegionSize;
  UINT32                      Width;
  UINT32                      Height;
  UINT32                      Stride;
  UINTN                       BytesPerPixel;
  UINTN                       PixelsPerScanLine;
  UINTN                       FrameBufferSize;

  Status = gBS->LocateProtocol (&gFdtClientProtocolGuid, NULL, (VOID **)&FdtClient);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "%a: FDT client not available: %r\n", __func__, Status));
    return Status;
  }

  Status = FdtClient->FindCompatibleNode (FdtClient, "simple-framebuffer", &Node);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_INFO, "%a: no simple-framebuffer DT node\n", __func__));
    return EFI_SUCCESS;
  }

  //
  // Honour "status" if present; disabled nodes are not ours to publish.
  //
  Status = FdtClient->GetNodeProperty (FdtClient, Node, "status", &Prop, &PropSize);
  if (!EFI_ERROR (Status) && (Prop != NULL)) {
    if (!SimpleFbPropEqualsString (Prop, PropSize, "okay") &&
        !SimpleFbPropEqualsString (Prop, PropSize, "ok"))
    {
      DEBUG ((DEBUG_INFO, "%a: simple-framebuffer is disabled\n", __func__));
      return EFI_SUCCESS;
    }
  }

  //
  // reg = <base size>.  crosvm uses 2 address cells and 2 size cells; accept
  // the 1/1 layout too.
  //
  Status = FdtClient->GetNodeProperty (FdtClient, Node, "reg", &Prop, &PropSize);
  if (EFI_ERROR (Status) || (Prop == NULL)) {
    DEBUG ((DEBUG_ERROR, "%a: simple-framebuffer has no reg\n", __func__));
    return EFI_DEVICE_ERROR;
  }

  if (PropSize >= 2 * sizeof (UINT64)) {
    FrameBufferAddress = SwapBytes64 (ReadUnaligned64 ((CONST UINT64 *)Prop));
    RegionSize         = SwapBytes64 (ReadUnaligned64 ((CONST UINT64 *)Prop + 1));
  } else if (PropSize >= 2 * sizeof (UINT32)) {
    FrameBufferAddress = SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)Prop));
    RegionSize         = SwapBytes32 (ReadUnaligned32 ((CONST UINT32 *)Prop + 1));
  } else {
    DEBUG ((DEBUG_ERROR, "%a: simple-framebuffer reg is malformed\n", __func__));
    return EFI_DEVICE_ERROR;
  }

  if ((FrameBufferAddress == 0) ||
      (FrameBufferAddress > MAX_UINTN))
  {
    DEBUG ((DEBUG_ERROR, "%a: invalid framebuffer address 0x%Lx\n", __func__, FrameBufferAddress));
    return EFI_DEVICE_ERROR;
  }

  Status = SimpleFbReadU32Prop (FdtClient, Node, "width", &Width);
  if (EFI_ERROR (Status) || (Width == 0)) {
    DEBUG ((DEBUG_ERROR, "%a: simple-framebuffer has no width\n", __func__));
    return EFI_DEVICE_ERROR;
  }

  Status = SimpleFbReadU32Prop (FdtClient, Node, "height", &Height);
  if (EFI_ERROR (Status) || (Height == 0)) {
    DEBUG ((DEBUG_ERROR, "%a: simple-framebuffer has no height\n", __func__));
    return EFI_DEVICE_ERROR;
  }

  Stride = 0;
  SimpleFbReadU32Prop (FdtClient, Node, "stride", &Stride);

  ZeroMem (&mSimpleFbModeInfo, sizeof (mSimpleFbModeInfo));

  //
  // Format strings follow the Linux simple-framebuffer binding.  crosvm
  // defaults to a8r8g8b8, which on little-endian is B,G,R,A in memory and
  // therefore PixelBlueGreenRedReserved8BitPerColor.
  //
  BytesPerPixel                = 4;
  mSimpleFbModeInfo.PixelFormat = PixelBlueGreenRedReserved8BitPerColor;

  Prop = NULL;
  PropSize = 0;
  Status = FdtClient->GetNodeProperty (FdtClient, Node, "format", &Prop, &PropSize);
  if (!EFI_ERROR (Status) && (Prop != NULL)) {
    if (SimpleFbPropEqualsString (Prop, PropSize, "a8r8g8b8") ||
        SimpleFbPropEqualsString (Prop, PropSize, "x8r8g8b8"))
    {
      BytesPerPixel                 = 4;
      mSimpleFbModeInfo.PixelFormat = PixelBlueGreenRedReserved8BitPerColor;
    } else if (SimpleFbPropEqualsString (Prop, PropSize, "a8b8g8r8") ||
               SimpleFbPropEqualsString (Prop, PropSize, "x8b8g8r8"))
    {
      BytesPerPixel                 = 4;
      mSimpleFbModeInfo.PixelFormat = PixelRedGreenBlueReserved8BitPerColor;
    } else if (SimpleFbPropEqualsString (Prop, PropSize, "r5g6b5")) {
      BytesPerPixel                                   = 2;
      mSimpleFbModeInfo.PixelFormat                   = PixelBitMask;
      mSimpleFbModeInfo.PixelInformation.RedMask      = 0xF800;
      mSimpleFbModeInfo.PixelInformation.GreenMask    = 0x07E0;
      mSimpleFbModeInfo.PixelInformation.BlueMask     = 0x001F;
      mSimpleFbModeInfo.PixelInformation.ReservedMask = 0;
    } else if (SimpleFbPropEqualsString (Prop, PropSize, "r8g8b8")) {
      DEBUG ((DEBUG_ERROR, "%a: 24bpp r8g8b8 simplefb is not supported by GOP\n", __func__));
      return EFI_UNSUPPORTED;
    } else {
      DEBUG ((
        DEBUG_WARN,
        "%a: unknown simplefb format, assuming a8r8g8b8\n",
        __func__
        ));
    }
  }

  if (Stride == 0) {
    Stride = Width * (UINT32)BytesPerPixel;
  }

  //
  // 'stride' is the row pitch in bytes.  A stale/zero/too-small or unaligned
  // pitch would shear the image; fall back to the packed layout instead.
  //
  if ((Stride < Width * (UINT32)BytesPerPixel) ||
      ((Stride % BytesPerPixel) != 0))
  {
    DEBUG ((
      DEBUG_WARN,
      "%a: unusable stride %u for %ux%u, using packed\n",
      __func__,
      Stride,
      Width,
      Height
      ));
    Stride = Width * (UINT32)BytesPerPixel;
  }

  PixelsPerScanLine = Stride / BytesPerPixel;
  FrameBufferSize   = (UINTN)Stride * Height;

  if ((RegionSize != 0) && (FrameBufferSize > RegionSize)) {
    DEBUG ((
      DEBUG_ERROR,
      "%a: framebuffer needs 0x%lx bytes but reg reserves only 0x%Lx\n",
      __func__,
      (UINT64)FrameBufferSize,
      RegionSize
      ));
    return EFI_DEVICE_ERROR;
  }

  mSimpleFbModeInfo.Version              = 0;
  mSimpleFbModeInfo.HorizontalResolution = Width;
  mSimpleFbModeInfo.VerticalResolution   = Height;
  mSimpleFbModeInfo.PixelsPerScanLine    = (UINT32)PixelsPerScanLine;

  Status = SimpleFbMapMemory ((EFI_PHYSICAL_ADDRESS)FrameBufferAddress, FrameBufferSize);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  ZeroMem ((VOID *)(UINTN)FrameBufferAddress, FrameBufferSize);

  mFrameBufferBltLibConfigureSize = 0;
  Status = FrameBufferBltConfigure (
             (VOID *)(UINTN)FrameBufferAddress,
             &mSimpleFbModeInfo,
             NULL,
             &mFrameBufferBltLibConfigureSize
             );
  if (Status != RETURN_BUFFER_TOO_SMALL) {
    DEBUG ((DEBUG_ERROR, "%a: FrameBufferBltConfigure size query: %r\n", __func__, Status));
    return EFI_DEVICE_ERROR;
  }

  mFrameBufferBltLibConfigure = AllocatePool (mFrameBufferBltLibConfigureSize);
  if (mFrameBufferBltLibConfigure == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Status = FrameBufferBltConfigure (
             (VOID *)(UINTN)FrameBufferAddress,
             &mSimpleFbModeInfo,
             mFrameBufferBltLibConfigure,
             &mFrameBufferBltLibConfigureSize
             );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "%a: FrameBufferBltConfigure: %r\n", __func__, Status));
    return EFI_DEVICE_ERROR;
  }

  mSimpleFbGopMode.MaxMode         = 1;
  mSimpleFbGopMode.Mode            = 0;
  mSimpleFbGopMode.Info            = &mSimpleFbModeInfo;
  mSimpleFbGopMode.SizeOfInfo      = sizeof (EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  mSimpleFbGopMode.FrameBufferBase = (EFI_PHYSICAL_ADDRESS)FrameBufferAddress;
  mSimpleFbGopMode.FrameBufferSize = FrameBufferSize;

  mSimpleFbGop.QueryMode = SimpleFbQueryMode;
  mSimpleFbGop.SetMode   = SimpleFbSetMode;
  mSimpleFbGop.Blt       = SimpleFbBlt;
  mSimpleFbGop.Mode      = &mSimpleFbGopMode;

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  &mSimpleFbDevicePath,
                  &gEfiGraphicsOutputProtocolGuid,
                  &mSimpleFbGop,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "%a: InstallMultipleProtocolInterfaces: %r\n", __func__, Status));
    return Status;
  }

  DEBUG ((
    DEBUG_INFO,
    "%a: simplefb GOP %ux%u stride %u format %d @ 0x%Lx\n",
    __func__,
    Width,
    Height,
    Stride,
    mSimpleFbModeInfo.PixelFormat,
    FrameBufferAddress
    ));

  return EFI_SUCCESS;
}
