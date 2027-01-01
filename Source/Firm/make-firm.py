#!/usr/bin/env python3
# Copyright 2027 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

"""Puts the bare metal version together: make-firm.py ARM9.ELF ARM11.ELF DOLPHIN.ELF ROMFS OUT.FIRM

A .firm has up to four sections, each of which the program that starts it copies to an address:
the ARM9's program, the ARM11's, Dolphin itself, and the files that belong to it. The last two
addresses are in Source/Firm/kernel/Layout.h, and Loader.cpp there takes them from that place.
"""

import hashlib
import re
import struct
import sys
from pathlib import Path

PAGE = 0x200
HEADER_SIZE = 0x200
LOAD = 1
ROMFS_MAGIC = b"RMFS"
# The program that starts a .firm puts all of it here first, and must not overwrite it.
LOADED_AT = 0x20001000
HIGHEST = 0x27FFE000


def pad(data: bytes) -> bytes:
    return data + bytes(-len(data) % PAGE)


class Elf:
    def __init__(self, path: str):
        self.data = Path(path).read_bytes()
        if self.data[:5] != b"\x7fELF\x01":
            sys.exit(f"{path} isn't a 32-bit ELF file")
        self.entry, offset = struct.unpack_from("<II", self.data, 0x18)
        size, count = struct.unpack_from("<HH", self.data, 0x2A)
        # type, offset, address, physical address, size in the file, size in memory
        self.segments = [
            segment
            for i in range(count)
            if (segment := struct.unpack_from("<6I", self.data, offset + i * size))[0] == LOAD
        ]

    def image(self) -> tuple[int, bytes]:
        """The address and contents of the parts that are in the file, in one piece."""
        filled = [segment for segment in self.segments if segment[4] != 0]
        start = min(segment[2] for segment in filled)
        image = bytearray(max(segment[2] + segment[4] for segment in filled) - start)
        for _, offset, address, _, size, _ in filled:
            image[address - start : address - start + size] = self.data[offset : offset + size]
        return start, bytes(image)

    def without_symbols(self) -> bytes:
        """Everything up to the last thing that gets loaded."""
        return self.data[: max(segment[1] + segment[4] for segment in self.segments)]


def read_layout(name: str) -> int:
    text = (Path(__file__).parent / "kernel" / "Layout.h").read_text()
    return int(re.search(rf"#define {name} (0x[0-9A-F]+)", text).group(1), 16)


def main() -> None:
    if len(sys.argv) != 6:
        sys.exit(__doc__)
    arm9, arm11, dolphin = (Elf(path) for path in sys.argv[1:4])
    romfs = Path(sys.argv[4]).read_bytes()
    app_address, romfs_address = read_layout("APP_FILE"), read_layout("ROMFS_FILE")

    sections = [
        (*arm9.image(), 0),
        (*arm11.image(), 1),
        (app_address, dolphin.without_symbols(), 2),
        (romfs_address, pad(ROMFS_MAGIC + struct.pack("<I", len(romfs))) + romfs, 2),
    ]
    header = struct.pack("<4sIII", b"FIRM", 0, arm11.entry, arm9.entry)
    header += struct.pack("<I", 1) + bytes(0x2C)  # The 1 asks for the screens to be on.
    body = b""
    for address, data, copy_method in sections:
        data = pad(data)
        header += struct.pack(
            "<IIII", HEADER_SIZE + len(body), address, len(data), copy_method
        ) + hashlib.sha256(data).digest()
        body += data
        print(f"{address:08x}-{address + len(data):08x}")
    header += bytes(HEADER_SIZE - len(header))

    if app_address + len(pad(sections[2][1])) > romfs_address:
        sys.exit("Dolphin is too large")
    if romfs_address + len(pad(sections[3][1])) > HIGHEST:
        sys.exit("The files are too large")
    if LOADED_AT + HEADER_SIZE + len(body) > app_address:
        sys.exit("The .firm is too large")
    Path(sys.argv[5]).write_bytes(header + body)


if __name__ == "__main__":
    main()
