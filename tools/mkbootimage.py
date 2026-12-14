#!/usr/bin/env python3
"""mkbootimage.py -- turn a linked kernel PE into the bootable floppy image.

Usage:
    mkbootimage.py --arch=x64|i386 --nasm=PATH --kernel=KERNEL.PE
                   --image=OUT.img --work=DIR [--root=REPO]

The CMake graph links the PE; this step owns the flat-binary conversion and
the two boot stages, because stage2 needs the entry address pe2bin reports for
that particular link and the kernel sector count that follows from it:

  1. pe2bin.py KERNEL.PE  -> work/kernel64.bin (or kernel.bin), prints ENTRY=.
  2. nasm stage1.asm      -> work/stage1.bin (one 512-byte sector).
  3. nasm stage2.asm with -DKERNEL_ENTRY and -DKERNEL_SECTORS
                          -> work/stage2_64.bin (or stage2.bin).
  4. mkimg.py             -> OUT.img (validates the sector math and layout).

All four outputs are declared to Ninja by CMake; the files land next to the
other per-arch intermediates so both ports can build in one tree.
"""

import argparse
import os
import re
import subprocess
import sys


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arch", choices=("x64", "i386"), required=True)
    parser.add_argument("--nasm", required=True)
    parser.add_argument("--kernel", required=True)
    parser.add_argument("--image", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--root",
                        default=os.path.dirname(os.path.dirname(
                            os.path.abspath(__file__))))
    return parser.parse_args()


def run(cmd, capture=False):
    print("+ " + " ".join(cmd), flush=True)
    if capture:
        return subprocess.run(cmd, capture_output=True, text=True)
    return subprocess.run(cmd)


def main():
    args = parse_args()
    # Both ports share the two stage sources: stage2 just gets a different
    # entry address and sector count from the PE pe2bin just flattened.
    boot_dir = os.path.join(args.root, "kernel", "arch", "x86", "boot")
    stage1_asm = os.path.join(boot_dir, "stage1.asm")
    stage2_asm = os.path.join(boot_dir, "stage2.asm")
    tools = os.path.join(args.root, "tools")

    names = (("kernel64.bin", "stage2_64.bin") if args.arch == "x64"
             else ("kernel.bin", "stage2.bin"))
    kernel_bin = os.path.join(args.work, names[0])
    stage1_bin = os.path.join(args.work, "stage1.bin")
    stage2_bin = os.path.join(args.work, names[1])

    converted = run([sys.executable, os.path.join(tools, "pe2bin.py"),
                     args.kernel, kernel_bin], capture=True)
    print(converted.stdout, end="")
    if converted.returncode != 0:
        print(converted.stderr, end="", file=sys.stderr)
        return 1
    match = re.search(r"^ENTRY=(0x[0-9A-Fa-f]+)\s*$", converted.stdout, re.M)
    if not match:
        print("mkbootimage: pe2bin.py did not report ENTRY=", file=sys.stderr)
        return 1
    entry = match.group(1)
    sectors = (os.path.getsize(kernel_bin) + 511) // 512
    print(f"mkbootimage: entry {entry}, kernel {sectors} sectors")

    for cmd in (
            [args.nasm, "-f", "bin", stage1_asm, "-o", stage1_bin],
            [args.nasm, "-f", "bin", f"-DKERNEL_ENTRY={entry}",
             f"-DKERNEL_SECTORS={sectors}", stage2_asm, "-o", stage2_bin],
            [sys.executable, os.path.join(tools, "mkimg.py"),
             stage1_bin, stage2_bin, kernel_bin, str(sectors), args.image,
             stage1_asm, stage2_asm]):
        result = run(cmd)
        if result.returncode != 0:
            return result.returncode
    print(f"mkbootimage: {args.image} ready")
    return 0


if __name__ == "__main__":
    sys.exit(main())
