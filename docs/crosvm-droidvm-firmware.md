# crosvm / DroidVM firmware variant (ArmVirtGzvm)

`edk2-aarch64-gzvm` builds two firmware images from the same `ArmVirtGzvm.dsc`:

| Variant | Build flag | FD / layout | Output |
| --- | --- | --- | --- |
| qemu-gzvm (default, unchanged) | none | FD base `0x0`, FV at `0x1000`, 3MB | `Build/ArmVirtGzvm-AArch64/<TARGET>_GCC5/FV/EDK2-AARCH64-GZVM.fd` |
| crosvm / DroidVM | `-D CROSVM_FIRMWARE=TRUE` | FD base `0x80000000`, Linux Image header at `0x0`, FV at `0x20000`, 4MB | `Build/ArmVirtGzvmCrosvm-AArch64/<TARGET>_GCC5/FV/EDK2-AARCH64-GZVM-CROSVM.fd` |

Build the crosvm variant with:

```sh
./make-crosvm.sh RELEASE
# or:
# build -a AARCH64 -t GCC5 -b RELEASE -p ArmVirtPkg/ArmVirtGzvm.dsc -D CROSVM_FIRMWARE=TRUE
```

The qemu-gzvm build (`./make.sh`) is unchanged; `PcdPmResetBase`, the FD base,
and the FDF remain different for the two variants.

## crosvm FD layout

DroidVM passes the firmware as crosvm's positional `KERNEL` argument, so crosvm
loads it with `kernel_loader::load_arm64_kernel`.  The 4MB image therefore starts
with a standard arm64 Linux Image header instead of a bare branch:

| Offset | Contents |
| --- | --- |
| `0x00` | `code0 = 0x10000001` (`adr x1, .`) |
| `0x04` | `code1 = 0x14007fff` (`b 0x20000`) |
| `0x08` | `text_offset = 0` |
| `0x10` | `image_size = 0x400000` |
| `0x38` | `magic = "ARM\x64"` (`42 4d 52 64` at `0x38` in the file) |
| `0x20000` | `FVMAIN_COMPACT` (FV header zero vector contains `b 0x8000` to PrePi at `0x28000`) |

`code1` encodes a branch from offset 4 to `0x20000`; DroidVM's daemon computes
`firmware_code_offset = 4 + 4*imm26 = 0x20000`, which satisfies its
`mbi_min_firmware_code_offset` check and lets it pass `--mbi-spis`.  The
`0x20000` header room is intentionally kept even though this firmware uses the
FDT pointer in `x0` directly and does not copy the tree there.

Because the FD now lives inside DRAM at the start of RAM, three shared pieces
of ArmVirtPkg are made layout-aware (they take the old path when the FD is
outside DRAM, so qemu-gzvm is unchanged):

* `ArmVirtPkg/Library/QemuVirtMemInfoLib/QemuVirtMemInfoLib.c` — maps the RAM
  region first, then overlays the FD as read-only, and maps the low MMIO range
  from `0` (the old code assumed an FD at address 0 and underflowed otherwise).
* `ArmVirtPkg/Library/ArmVirtMemoryInitPeiLib/ArmVirtMemoryInitPeiLib.c` —
  excludes the FD range from the system-memory resource HOBs so DXE cannot
  allocate over the running firmware image.
* `ArmVirtPkg/PrePi/ModuleEntryPoint.S` — when crosvm places the FDT at the end
  of RAM (`FdtPosition::End`), the PrePi stack/UEFI permanent-memory area is
  kept below the tree (top 8MB check) so the stack does not overwrite the FDT
  before `PlatformPeim` copies it.  QEMU/GZVM puts the DTB at the start of RAM,
  so the old path is used there.

## Devices adapted for crosvm

* **GIC MSI / MBI (`ArmGicMsiFrameParser.c`)** — crosvm GenieZone publishes both
  an `arm,gic-v2m-frame` child (GICv2m-style doorbell at `0x7000`, base SPI 64,
  count 64) and `mbi-ranges`/`mbi-alias` on the `arm,gic-v3` node.  The parser
  prefers the `arm,gic-v2m-frame` node and only falls back to
  `mbi-ranges`/`mbi-alias` (Gunyah, no v2m child) when no v2m frame exists, so
  exactly one MADT GIC MSI Frame is emitted.  qemu-gzvm's `arm,gic-v2m-frame`
  path (`0x08020000`, base SPI 80) is preserved.
* **SimpleFb GOP (`ArmVirtPkg/SimpleFbDxe`)** — parses the FDT
  `simple-framebuffer` node (`reg`, `width`, `height`, `stride`, `format`),
  maps the framebuffer write-through/non-executable, and publishes GOP.  It is
  a no-op when the node is absent (qemu-gzvm uses ramfb/virtio-gpu).  crosvm's
  `a8r8g8b8` (1280x720, stride 5120, at `0x50000000`) yields
  `PixelBlueGreenRedReserved8BitPerColor`, `PixelsPerScanLine = 1280`.
  `a8b8g8r8`/`x8r8g8b8`/`x8b8g8r8` and `r5g6b5` are also recognized.
* **SMBIOS (`ArmVirtPkg/SmbiosPlatformDxe`)** — in addition to its static
  tables and HOB/DTR-derived RAM/CPU data, reads `/chosen` properties
  `droidvm,smbios-processor-version`, `droidvm,smbios-product-name`, and
  `droidvm,smbios-manufacturer` when the VMM provides them.  Missing properties
  keep the built-in defaults.
* **fw_cfg** — crosvm does not enable `--enable-fw-cfg` by default.  There is no
  hard dependency: `QemuFwCfgMmioDxe` looks for `qemu,fw-cfg-mmio` in the FDT and
  returns with an unavailable interface when it is absent;
  `QemuFwCfgIsAvailable()` guards `QemuBootOrderLib`, `QemuKernelLoaderFsDxe`,
  `QemuRamfbDxe`, and the `QemuFwCfgParse*` callers.  crosvm boots to the Shell
  with no fw_cfg.
* **Serial** — the crosvm SBSA UART (`/pl011@6000`, compatible
  `arm,pl011`+`arm,sbsa-uart`, `stdout-path`) is discovered by
  `FdtPL011SerialPortLib` and produces SPCR Interface Type 3 (PL011) at
  `0x6000` (GSI 38).  DBG2 points at crosvm's first non-console serial port,
  `ns16550a` COM0 at `0x3F8` (Port SubType `0x12`); both are real crosvm
  devices.  Windows EMS/SAC uses the SBSA SPCR port; this is expected and not
  changed.
* **PmReset** — see below.

## PmReset / FADT (crosvm variant only)

crosvm exposes a reduced-hardware power/reset device at `0x5000`: S5
(`SLEEP_CONTROL_REG` at `0x5000`), `SLEEP_STATUS_REG` at `0x5004`, and
`RESET_REG` at `0x5008` with reset value `0x42`, matching
`devices/src/pmreset.rs`.  Windows-on-ARM is an ACPI-only guest and uses these
FADT registers for reboot/shutdown; `ARM_BOOT_ARCH` stays `0x3` (PSCI/HVC) for
CPU startup.

`ArmVirtPkg/PmResetDxe` patches the installed FADT at `ReadyToBoot` when
`gArmVirtTokenSpaceGuid.PcdPmResetBase` is non-zero:

* the crosvm variant sets `PcdPmResetBase = 0x5000`, producing
  `RESET_REG_SUP=1`, `RESET_REG=0x5008`, `RESET_VALUE=0x42`,
  `SLEEP_CONTROL_REG=0x5000`, `SLEEP_STATUS_REG=0x5004` (all SystemMemory,
  byte-wide);
* the qemu-gzvm variant leaves `PcdPmResetBase = 0`, so the driver returns
  without installing an event and the FADT keeps `RESET_REG_SUP=0` and no sleep
  registers.  qemu-gzvm has no PmReset device and uses PSCI only.

**crosvm requirement:** the crosvm/DroidVM variant depends on crosvm's PmReset
device being present for ACPI reboot and shutdown; the qemu-gzvm variant has no
PmReset and does not advertise one.

## ID register diagnostics (crosvm variant only)

crosvm's GenieZone backend writes masked `ID_AA64*` values to the boot vCPU
("wrote 16 masked ID registers to the boot vCPU"), but on this GenieZone build
the guest still reads the raw host values.  The crosvm variant therefore sets
`PcdCrosvmIdDiagnostics = TRUE` and `PrePi.c` prints the EL1 ID registers right
after the firmware banner (directly via `SerialPortWrite`, so it appears in
RELEASE builds too).  The qemu variant keeps the PCD `FALSE`.

Observed on 2026-12-19 (crosvm GenieZone, `/tmp/crosvm-id-diag.log`):

```text
ID_AA64PFR0_EL1=0x1201011023111111
ID_AA64PFR1_EL1=0x0000000000010021
ID_AA64DFR0_EL1=0x100F11F310305719
ID_AA64MMFR0_EL1=0x2100022200101122
MIDR_EL1=0x00000000410FD811
CTR_EL0=0x000000049444C004
```

The intended masked values were `PFR0=0x0001000000110011`, `PFR1=0x1`,
`DFR0=0x6`, `MMFR0=0x20000111ff000005`.  `DFR0` reports `PMUVer=7` rather than
0, so the guest firmware sees a PMU even though crosvm masked it: this GZ
firmware/hypervisor build appears to ignore the ID-register writes.  The same diagnostic run against the qemu-gzvm variant (temporary build with
`PcdCrosvmIdDiagnostics=TRUE`, not kept) also read the raw values, although
qemu logged that it was writing `PFR0=0x0001000000110011` / `DFR0=0x6`.
So this GZ build ignores or overwrites ID-register writes; it is not a crosvm
encoding/timing issue, and qemu-gzvm's PMU mask is equally ineffective here.
This is a Windows-on-ARM `PMCCNTR`/PMU risk that cannot be fixed in UEFI; it
needs a GZ fix or a Windows-side trap/workaround.  The diagnostic line can be
removed later without affecting functionality.

## Verification (2026-12-19)

crosvm GenieZone (`/dev/gzvm`), crosvm `run --hypervisor geniezone`, crosvm
variant FD, simplefb 1280x720:

* UEFI Shell reached; GOP handle reports `1280x720`, framebuffer `0x50000000`,
  `PixelBlueGreenRedReserved8BitPerColor`, `PixelsPerScanLine=1280`.
* MADT: `GICD` `0x3FFF0000`; `GIC MSI Frame` `0x7000`, Flags `0x1`, SPI Count 64,
  SPI Base `0x40`; `GICR` `0x3FFD0000`.
* SPCR: Interface Type 3 (PL011), Address `0x6000`, GSI `0x26`; DBG2: COM0
  `0x3F8` (16550, subtype `0x12`).
* FADT: `ARM_BOOT_ARCH=0x3`, `HW_REDUCED_ACPI=1`, `RESET_REG_SUP=1`,
  `RESET_REG=0x5008`, `RESET_VALUE=0x42`, `SLEEP_CONTROL_REG=0x5000`,
  `SLEEP_STATUS_REG=0x5004`.
* No fw_cfg device; boot and ACPI generation still work.
* ID diagnostics (PrePi): raw values printed as above; crosvm logged that it
  wrote 16 masked ID registers, but the guest did not observe the mask.

qemu-gzvm regression (`-M virt -accel gzvm -bios <qemu FD>` + ramfb):

* UEFI Shell reached; MADT GIC MSI Frame `0x08020000`, Flags `0x1`, SPI Count 6,
  SPI Base `0x50`; SPCR Interface Type 3 at `0x9000000`.
* FADT unchanged: `RESET_REG_SUP=0`, no sleep/reset registers.
* ramfb GOP still provided (`QemuRamfbDxe`); `SimpleFbDxe` is a no-op without a
  `simple-framebuffer` node.

## Build artifacts (2026-12-19, RELEASE)

The firmware embeds `__TIME__`, so every rebuild changes the SHA-256 even with
identical sources; the hashes below identify the builds used for the evidence
above and the ID-diagnostic run.

| Variant | Path | SHA-256 |
| --- | --- | --- |
| crosvm / DroidVM (with ID diagnostics) | `Build/ArmVirtGzvmCrosvm-AArch64/RELEASE_GCC5/FV/EDK2-AARCH64-GZVM-CROSVM.fd` | `c248d775d890b0787c91f5fd224aa7183b20128b6e8e6267f7f47e86d0e00d47` |
| qemu-gzvm | `Build/ArmVirtGzvm-AArch64/RELEASE_GCC5/FV/EDK2-AARCH64-GZVM.fd` | `1610e96f7f0ad1a13c90cd35957b4b814d0c02c7667a7af986b9b227bf9bf41e` |

`./make-crosvm.sh RELEASE` reproduces the crosvm build (same contents, new
timestamp).
