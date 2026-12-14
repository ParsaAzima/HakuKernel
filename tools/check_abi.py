#!/usr/bin/env python3
"""check_abi.py -- prove the C ABI headers and their NASM mirrors agree.

Usage:
    check_abi.py INCLUDE_DIR

Two pairs must stay in step, because one half of each pair is parsed by C and
the other by NASM at assembly time:

  include/haku/abi.h   vs  include/haku/abi.inc    (i386 syscalls)
  include/haku/abi64.h vs  include/haku/abi64.inc  (x86-64 syscalls)

The i386 pair must be equal; the x86-64 .inc carries extra NASM-only values
(clone flags, poll events), so only every HAKU64_* the C header defines has to
exist there with the same number. Exit status 1 means the build should stop.
"""

import os
import re
import sys


def read_definitions(path, pattern):
    values = {}
    with open(path, encoding="ascii") as source:
        for line in source:
            match = pattern.match(line)
            if match:
                values[match.group(1)] = int(match.group(2), 0)
    return values


def check_i386(include_dir):
    header = os.path.join(include_dir, "haku", "abi.h")
    nasm_include = os.path.join(include_dir, "haku", "abi.inc")
    c_pattern = re.compile(
        r"^\s*#define\s+(HAKU_\w+)\s+(0x[0-9A-Fa-f]+|\d+)u?\s*(?:/\*.*\*/)?\s*$")
    nasm_pattern = re.compile(
        r"^\s*%define\s+(HAKU_\w+)\s+(0x[0-9A-Fa-f]+|\d+)\s*(?:;.*)?\s*$")
    c_values = read_definitions(header, c_pattern)
    nasm_values = read_definitions(nasm_include, nasm_pattern)
    if not c_values or c_values != nasm_values:
        missing = sorted(set(c_values.items()) ^ set(nasm_values.items()))
        detail = ", ".join(f"{name}={value:#x}" for name, value in missing[:12])
        return f"abi.h and abi.inc are missing or out of sync: {detail}"
    return None


def check_x64(include_dir):
    header = os.path.join(include_dir, "haku", "abi64.h")
    nasm_include = os.path.join(include_dir, "haku", "abi64.inc")
    number = r"(-?(?:0x[0-9A-Fa-f]+|\d+))"
    c_pattern = re.compile(
        r"^\s*#define\s+(HAKU64_\w+)\s+" + number +
        r"u?\s*(?:/\*.*\*/)?\s*$")
    nasm_pattern = re.compile(
        r"^\s*%define\s+(HAKU64_\w+)\s+" + number + r"\s*(?:;.*)?\s*$")
    c_values = read_definitions(header, c_pattern)
    nasm_values = read_definitions(nasm_include, nasm_pattern)
    if not c_values:
        return "the x86-64 C ABI header defines no HAKU64_* constants"
    missing = sorted(name for name, value in c_values.items()
                     if nasm_values.get(name) != value)
    if missing:
        return "abi64.h and abi64.inc are out of sync: " + ", ".join(missing)
    return None


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: check_abi.py INCLUDE_DIR")
    include_dir = sys.argv[1]
    problems = [problem for problem in (check_i386(include_dir),
                                        check_x64(include_dir)) if problem]
    if problems:
        for problem in problems:
            print(f"check_abi: error: {problem}", file=sys.stderr)
        sys.exit(1)
    print("check_abi: C and NASM ABI headers agree")


if __name__ == "__main__":
    main()
