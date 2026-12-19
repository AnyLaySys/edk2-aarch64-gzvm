#!/bin/bash
#
# Build the crosvm/DroidVM firmware variant of ArmVirtGzvm.
# Usage: ./make-crosvm.sh [DEBUG|RELEASE|NOOPT]
#
# The qemu-gzvm build is unchanged: ./make.sh still produces
# Build/ArmVirtGzvm-AArch64/.../EDK2-AARCH64-GZVM.fd (FD at 0, FV at 0x1000).
# This script builds with -D CROSVM_FIRMWARE=TRUE, which produces a 4MB FD
# based at 0x80000000 with an arm64 Linux Image header at offset 0 and the FV
# at offset 0x20000, named EDK2-AARCH64-GZVM-CROSVM.fd.
#

set -e

BUILD_TARGET="${1:-RELEASE}"

# Auto-detect toolchain prefix (same logic as make.sh).
if [ -n "$GCC5_AARCH64_PREFIX" ]; then
  TOOLCHAIN="$GCC5_AARCH64_PREFIX"
elif [ "$(uname -m)" = "aarch64" ] && ! command -v aarch64-linux-gnu-gcc &>/dev/null; then
  TOOLCHAIN=""
else
  TOOLCHAIN="aarch64-linux-gnu-"
fi

case "$BUILD_TARGET" in
  DEBUG|RELEASE|NOOPT) ;;
  *) echo "Usage: $0 [DEBUG|RELEASE|NOOPT]" >&2; exit 1 ;;
esac

unset WORKSPACE EDK_TOOLS_PATH CONF_PATH PACKAGES_PATH PYTHONPATH
export WORKSPACE="$PWD"
mkdir -p Conf
. edksetup.sh BaseTools

# Opt in for the experimental 4 GiB Windows guest only.
SECONDARY="${GZVM_SECONDARY:-FALSE}"
case "$SECONDARY" in TRUE|FALSE) ;; *) echo "Use GZVM_SECONDARY=TRUE or FALSE"; exit 1 ;; esac

# Board-specific PSCI standby for flat ACPI processor topologies.
LPI="${GZVM_LPI:-FALSE}"
case "$LPI" in TRUE|FALSE) ;; *) echo "Use GZVM_LPI=TRUE or FALSE"; exit 1 ;; esac

# crosvm PL030 exposes UTC. Set this only for a local-time guest RTC.
RTC_MINUTES="${GZVM_RTC_MINUTES:-0}"
if [[ ! "$RTC_MINUTES" =~ ^-?(0|[1-9][0-9]{0,2})$ ]] || (( RTC_MINUTES < -720 || RTC_MINUTES > 840 )); then
  echo "GZVM_RTC_MINUTES must be between -720 and 840" >&2
  exit 1
fi

WIN26100=FALSE
if [[ -n "${GZVM_WIN26100_PMU:-}" ]]; then
  [[ "$SECONDARY" == TRUE ]] || { echo "Win26100 requires GZVM_SECONDARY=TRUE" >&2; exit 1; }
  mkdir -p Build/GzvmCompat
  data=Build/GzvmCompat/Win26100Data.h
  python3 ArmVirtPkg/GzvmSecondaryDxe/generate.py "$GZVM_WIN26100_PMU" "$TOOLCHAIN" > "$data.tmp"
  mv "$data.tmp" "$data"
  WIN26100=TRUE
fi

GCC5_AARCH64_PREFIX="$TOOLCHAIN" build \
  -a AARCH64 \
  -t GCC5 \
  -b "$BUILD_TARGET" \
  -p ArmVirtPkg/ArmVirtGzvm.dsc \
  -D GZVM_WIN26100="$WIN26100" \
  -D CROSVM_FIRMWARE=TRUE -D GZVM_LPI="$LPI" -D GZVM_SECONDARY="$SECONDARY" -D GZVM_RTC_MINUTES="$RTC_MINUTES"

FD="Build/ArmVirtGzvmCrosvm-AArch64/${BUILD_TARGET}_GCC5/FV/EDK2-AARCH64-GZVM-CROSVM.fd"
if [ -f "$FD" ]; then
  ls -l "$FD"
  sha256sum "$FD"
else
  echo "error: $FD was not produced" >&2
  exit 1
fi
