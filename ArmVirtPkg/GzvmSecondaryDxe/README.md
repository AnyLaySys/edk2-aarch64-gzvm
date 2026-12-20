# Experimental 4 GiB Windows guest

The default secondary firmware leaves CPU handoff to the external monitor.
This opt-in alternative targets only the local ARM64 26100.4349 guest, 4 GiB,
eight flat vCPUs numbered 0–7. Keep the original firmware and cold disk.

```sh
GZVM_SECONDARY=TRUE GZVM_RTC_MINUTES=480 GZVM_LPI=TRUE \
GZVM_WIN26100_PMU=/absolute/path/to/pmu.bin ./make-crosvm.sh RELEASE
```

Use the verified artifact from phone-console/build-pmu.sh at build time.
The generator checks its digest. Do not commit the binary or generated header.
Use the resulting FD as the positional kernel with the GenieZone crosvm build.
Use a separate test disk with Windows kernel debugging disabled. The firmware
does not edit BCD. Do not pair this variant with a KD controller.

The BeforeExitBootServices event checks the loader allocation. The exit event
checks the measured PE identity, instruction sites and unused ranges before
applying timer acknowledgement, PMU compatibility and CPU_ON context handoff
in guest RAM. See Win26100.h and generate.py for the version-specific layout.
A mismatch skips the changes and may leave this guest unable to boot. Stop the
test and return to the original pair. Other Windows builds, resume from sleep,
and other VMMs have not been validated.

The firmware publishes an AP acknowledgement at offset 80 within each AP page
for read-only observation. It does not depend on a response from the host.
An acknowledgement alone does not prove Windows completed its startup barrier.

GZVM_LPI is independent and defaults to FALSE. The V8 FFH standby descriptor
appeared under all eight CPUs on the test guest. CPU usage remained high.
Do not infer successful PSCI suspend or lower power use from the table.

### Optional idle hint

Add `GZVM_IDLE_HINT=TRUE` to the build above. This publishes a wrapping
32-bit sequence on each entry to PoIdle, at guest physical address
0x100e20220 + 64 * (MPIDR_EL1 & 7). These eight words are in unused
space in the CPU_ON slots. The instruction after PACIBSP is relocated
and replayed. This does not rewrite the guest timer or suppress WFI.

Use only with the measured guest and core layout above. The paired VMM
checks the idle stub before sampling. A sequence change reports an idle
entry since the last sample, not a guarantee that the CPU is still idle.
A bounded host wait can add latency to timer, input and IPI delivery.
Leave the option unset for the original image.

### Recovery environment and QEMU experiments

The local system reports 26100.4349 but the kernel file version is 26100.4343.
Its recovery WIM contains a different kernel, 26100.4187. The latter uses a
different PMU helper and deliberately skips the optional idle stub. Both
paths require a known PE identity, instruction checks and empty scratch space.
These checks cover compatibility only. They do not authenticate an image.

Booting the recovery entry on a disposable overlay reached the keyboard
picker on crosvm. This alone does not validate input or repair of a VirtIO disk.
Keep a backup and test the recovery WIM and storage driver separately.

For the QEMU lab build, set GZVM_WIN26100_PMU to the same verified local file
and run ./make.sh RELEASE. The FD remains based at zero with the QEMU PL031
clock and RAMFB. This enables the secondary handoff and distributor fix.
The serial marker only confirms firmware handoff. Windows startup is still
experimental. Leave the variable unset for the default QEMU build.
