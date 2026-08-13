# ADR-0001: GZVM EDK2 Firmware Architecture

**Status:** Accepted  
**Date:** 2026-06-15  
**Context:** GZVM is a Type-1 hypervisor on AArch64.

## Decision

1. **PrePi (SEC phase)** executes in place from a fixed boot ROM at address
   0x0. The firmware volume begins at 0x1000, matching the standard QEMU ARM
   virt firmware layout without requiring a writable pflash device.

2. **DTB is the source of truth** for system topology (memory, GIC, timer, UART,
   PCI, etc.). ACPI is disabled (PcdForceNoAcpi=TRUE) but DynamicTablesPkg can
   still generate tables for Windows use cases.

3. **The DTB is placed at the start of DRAM** (0x80000000) and passed in x0.
   PrePi discovers the configured RAM size from it before initializing
   permanent memory. No firmware self-relocation or image-base register is
   required.

4. **No SMM/SPM** — GZVM uses a simpler trap-and-emulate model. Variable
   storage is in-RAM (EmuVariableFvb) or optionally via uefi-vars-sysbus
   for persistent storage with QEMU_PV_VARS.

## Consequences

- System RAM discovery from DTB is performed by PrePi (FindMemnode) and the
  PEI constructor (QemuVirtMemInfoPeiLibConstructor).
- The FD and DRAM no longer overlap, so the normal EDK2 non-overlap invariant
  applies again.
