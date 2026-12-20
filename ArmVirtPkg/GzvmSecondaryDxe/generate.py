# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Prepare the opt-in Windows 26100.4349 compatibility data, outside the source tree."""
import os
import hashlib
import struct
import subprocess
import sys
import tempfile
from pathlib import Path


def branch(src, dst):
    delta = dst - src
    if delta % 4 or not -(1 << 27) <= delta < (1 << 27):
        raise ValueError("invalid Arm64 branch")
    return 0x14000000 | ((delta >> 2) & 0x3ffffff)


def array(name, data):
    print("STATIC CONST UINT32 " + name + "[] = {")
    for i in range(0, len(data), 16):
        words = struct.iter_unpack("<I", data[i:i+16])
        print("  " + ", ".join("0x%08x" % w for w, in words) + ",")
    print("};")


def assemble(name, prefix):
    source = Path(__file__).resolve().with_name(name + ".S")
    with tempfile.TemporaryDirectory() as temp:
        def run(tool, *args):
            subprocess.run([prefix + tool, *args], cwd=temp, check=True)
        run("as", source, "-o", "entry.o")
        obj = "entry.o"
        if name == "idle":
            obj = "idle.elf"
            run("ld", "-e", "0x665e00", "--defsym=slots=0xe20000",
                "-Ttext=0x665e00", "entry.o", "-o", obj)
        elif name == "cpu":
            obj = "entry.elf"
            run("ld", "-e", "0x665d80", "--defsym=ctrl=0xc10000",
                "--defsym=slots=0xe20000", "-Ttext=0x665d80", "entry.o", "-o", obj)
        run("objcopy", "-O", "binary", "-j", ".text", obj, "entry.bin")
        return Path(temp, "entry.bin").read_bytes()


def generate(path, prefix):
    # Use the existing local U-AVF artifact. Never fetch or redistribute it.
    pmu = bytearray(Path(path).read_bytes())
    if hashlib.sha256(pmu).hexdigest() != "9db1194e6e461b436a7ed2ff579483555ec5b92848e58c7702f6ec202a252e7a":
        raise ValueError("expected the verified 244-byte xnj PMU artifact")
    struct.pack_into("<I", pmu, 0x48, branch(0x665c88, 0x61b0d0) | 0x80000000)
    struct.pack_into("<I", pmu, 0xf0, branch(0x665d30, 0x2b9264))
    print("#define BR_RE_HELPER", hex(branch(0x665c88, 0x61afa0) | 0x80000000))
    array("Pmu", pmu)
    array("Cpu", assemble("cpu", prefix))
    if os.getenv("GZVM_IDLE_HINT") == "TRUE":
        idle = assemble("idle", prefix)
        array("Idle", idle + struct.pack("<I", branch(0x665e00 + len(idle), 0x510c28)))
        print("#define BR_IDLE", hex(branch(0x510c24, 0x665e00)))
    array("Ap", assemble("ap", prefix))
    # Mirror phone-console/timer-ack.S. Keep ENABLE, clear IMASK if enabled.
    array("Ack", struct.pack("<6I", 0xd53be330, 0x36000090, 0x927efa10,
                             0xd51be330, 0xd5033fdf, branch(0x665c14, 0x2133d0)))
    print("#define BR_TIMER", hex(branch(0x213428, 0x665c00)))
    print("#define BR_PMU", hex(branch(0x2b9260, 0x665c40)))
    print("#define BR_CPU", hex(branch(0x4a3dfc, 0x665d80) | 0x80000000))


if __name__ == "__main__":
    generate(*sys.argv[1:])
