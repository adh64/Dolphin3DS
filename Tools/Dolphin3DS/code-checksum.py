#!/usr/bin/env python3
# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

"""Prints the checksum of a build's code, from its ELF or CIA file.

The first line of dolphin.log has the same number, which says what build a log is from.
"""

import pathlib
import struct
import sys
import zlib

PAGE = 0x1000
MEDIA_UNIT = 0x200

LOAD = 1
EXECUTABLE = 1


def checksum(code):
    """The program calculates it from whole pages of memory."""
    return zlib.crc32(code.ljust((len(code) + PAGE - 1) & -PAGE, b"\0"))


def read_elf(elf):
    program_headers = struct.unpack_from("<I", elf, 28)[0]
    header_size, num_headers = struct.unpack_from("<HH", elf, 42)
    for i in range(num_headers):
        kind, offset, _, _, file_size, memory_size, flags, _ = struct.unpack_from(
            "<8I", elf, program_headers + i * header_size
        )
        if kind == LOAD and flags & EXECUTABLE:
            return elf[offset : offset + file_size].ljust(memory_size, b"\0")
    raise ValueError("no code in this file")


def decompress(data):
    """The 3DS's way of storing a program: LZ77 from the end to the start."""
    sizes, growth = struct.unpack_from("<II", data, len(data) - 8)
    source = len(data) - (sizes >> 24)
    end = len(data) - (sizes & 0xFFFFFF)
    output = bytearray(data) + bytearray(growth)
    target = len(output)
    while source > end:
        source -= 1
        flags = data[source]
        for bit in range(7, -1, -1):
            if source <= end:
                break
            if flags >> bit & 1:
                source -= 2
                token = struct.unpack_from("<H", data, source)[0]
                distance = (token & 0xFFF) + 3
                for _ in range((token >> 12) + 3):
                    target -= 1
                    output[target] = output[target + distance]
            else:
                source -= 1
                target -= 1
                output[target] = data[source]
    return bytes(output)


def read_cia(cia):
    """Returns the code of the first content, which has to be unencrypted."""

    def align(size):
        return (size + 63) & -64

    header, _, _, certificates, ticket, metadata = struct.unpack_from("<IHHIII", cia)
    content = cia[align(header) + align(certificates) + align(ticket) + align(metadata) :]
    if content[0x100:0x104] != b"NCCH":
        raise ValueError("neither an ELF nor an unencrypted CIA file")
    is_compressed = content[0x20D] & 1
    code_size = struct.unpack_from("<I", content, 0x218)[0]
    file_system = struct.unpack_from("<I", content, 0x1A0)[0] * MEDIA_UNIT
    for i in range(10):
        name, offset, size = struct.unpack_from("<8sII", content, file_system + 16 * i)
        if name.rstrip(b"\0") == b".code":
            start = file_system + 0x200 + offset
            code = content[start : start + size]
            return (decompress(code) if is_compressed else code)[:code_size]
    raise ValueError("no code in this file")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit(f"usage: {sys.argv[0]} FILE...")
    for path in sys.argv[1:]:
        file = pathlib.Path(path).read_bytes()
        code = read_elf(file) if file.startswith(b"\x7fELF") else read_cia(file)
        print(f"{checksum(code):08x}  {path}")
