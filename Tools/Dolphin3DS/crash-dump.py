#!/usr/bin/env python3
# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

"""Shows what is in a crash dump of Luma3DS (luma/dumps/arm11/crash_dump_*.dmp on the SD card).

With the unstripped ELF of the same build, it also names the functions, and the words on the stack
that can be return addresses. Needs devkitARM for that.
"""

import argparse
import os
import pathlib
import struct
import subprocess

MAGIC = (0xDEADC0DE, 0xDEADCAFE)
REGISTERS = [f"r{i}" for i in range(13)] + [
    "sp",
    "lr",
    "pc",
    "cpsr",
    "dfsr",
    "ifsr",
    "far",
    "fpexc",
    "fpinst",
    "fpinst2",
]
EXCEPTIONS = ["FIQ", "undefined instruction", "prefetch abort", "data abort"]


class Symbols:
    def __init__(self, elf):
        self.elf = elf
        tools = pathlib.Path(os.environ.get("DEVKITARM", "/opt/devkitpro/devkitARM")) / "bin"
        self.addr2line = tools / "arm-none-eabi-addr2line"
        self.first, self.end = self.code_range(elf.read_bytes())

    @staticmethod
    def code_range(data):
        program_headers = struct.unpack_from("<I", data, 28)[0]
        header_size, num_headers = struct.unpack_from("<HH", data, 42)
        for i in range(num_headers):
            kind, _, address, _, _, size, flags, _ = struct.unpack_from(
                "<8I", data, program_headers + i * header_size
            )
            if kind == 1 and flags & 1:
                return address, address + size
        raise ValueError("no code in this file")

    def find(self, address):
        if not self.first <= address < self.end:
            return ""
        output = subprocess.run(
            [self.addr2line, "-f", "-C", "-s", "-e", self.elf, hex(address)],
            capture_output=True,
            check=True,
            text=True,
        ).stdout.splitlines()
        return " ".join(output[:2])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dump", type=pathlib.Path)
    parser.add_argument("elf", type=pathlib.Path, nargs="?", help="unstripped ELF of that build")
    parser.add_argument("--stack", action="store_true", help="show all of the stack")
    arguments = parser.parse_args()

    data = arguments.dump.read_bytes()
    header = struct.unpack_from("<IIHHHHIIIIII", data, 0)
    if header[:2] != MAGIC:
        raise SystemExit("This is no crash dump of Luma3DS.")
    minor, major, processor, core, kind, _, registers_size, code_size, stack_size, extra_size = (
        header[2:]
    )
    exception = EXCEPTIONS[kind] if kind < len(EXCEPTIONS) else f"exception {kind}"
    print(f"dump version {major}.{minor}: ARM{processor}, core {core}, {exception}")

    offset = 40
    registers = struct.unpack_from(f"<{registers_size // 4}I", data, offset)
    offset += registers_size + code_size
    stack = data[offset : offset + stack_size]
    extra = data[offset + stack_size : offset + stack_size + extra_size]
    if len(extra) >= 16:
        name = extra[:8].rstrip(b"\0").decode("ascii", "replace")
        print(f"process {name}, title {struct.unpack_from('<Q', extra, 8)[0]:016X}")

    symbols = Symbols(arguments.elf) if arguments.elf else None
    for name, value in zip(REGISTERS, registers):
        where = symbols.find(value) if symbols and name in ("lr", "pc") else ""
        print(f"{name:8}{value:08X}  {where}".rstrip())

    print("stack:")
    for i in range(0, len(stack) & ~3, 4):
        value = struct.unpack_from("<I", stack, i)[0]
        where = symbols.find(value) if symbols else ""
        if where or arguments.stack or not symbols:
            print(f"  sp+{i:03X}  {value:08X}  {where}".rstrip())


if __name__ == "__main__":
    main()
