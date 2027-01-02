#!/usr/bin/env python3

# Copyright 2027 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

"""Makes a GameCube disc from a program of ours, so that it starts the way games do.

make-disc.py GAME.elf APPLOADER.elf MEGABYTES DISC.iso

The program on the disc gets this many MB of other data, as games are much larger than ours."""

import random
import struct
import sys

SECTOR = 0x8000
MORE_DATA = 0x80400000


def read_segments(path):
    data = open(path, "rb").read()
    entry, offset = struct.unpack_from(">II", data, 24)
    size, count = struct.unpack_from(">HH", data, 42)
    segments = []
    for i in range(count):
        kind, start, address, _, file_size, memory_size = struct.unpack_from(
            ">6I", data, offset + i * size
        )
        if kind == 1 and memory_size != 0:
            segments.append((address, data[start : start + file_size], memory_size))
    return entry, segments


def align(value, alignment=32):
    return (value + alignment - 1) // alignment * alignment


def make_dol(elf, megabytes):
    entry, segments = read_segments(elf)
    generator = random.Random(1)
    sections = [(a, bytes(d) + bytes(m - len(d))) for a, d, m in segments]
    if megabytes:
        # (About half of it can be compressed.)
        more = b"".join(generator.randbytes(16) + bytes(16) for _ in range(megabytes << 15))
        sections.append((MORE_DATA, more))
    offsets, addresses, sizes = [0] * 18, [0] * 18, [0] * 18
    body = b""
    for i, (address, data) in enumerate(sections):
        data += bytes(align(len(data)) - len(data))
        offsets[i], addresses[i], sizes[i] = 0x100 + len(body), address, len(data)
        body += data
    bss = MORE_DATA + (megabytes << 20), 0x100000 if megabytes else 0
    header = struct.pack(">54I3I", *offsets, *addresses, *sizes, *bss, entry)
    return header + bytes(0x100 - len(header)) + body


def main():
    game, apploader, megabytes, out = sys.argv[1:]
    entry, segments = read_segments(apploader)
    start = min(a for a, _, _ in segments)
    end = max(a + m for a, _, m in segments)
    code = bytearray(align(end - start))
    for address, data, _ in segments:
        code[address - start : address - start + len(data)] = data

    dol = make_dol(game, int(megabytes))
    dol_offset = align(0x2460 + len(code), SECTOR)
    fst_offset = align(dol_offset + len(dol), SECTOR)
    names = b"data.bin\0"
    fst = struct.pack(">6I", 0x01000000, 0, 2, 0, fst_offset + SECTOR, 32) + names

    disc = bytearray(fst_offset + 2 * SECTOR)
    disc[0:6] = b"GDTE01"
    struct.pack_into(">I", disc, 0x1C, 0xC2339F3D)
    disc[0x20:0x20 + 11] = b"A test disc"
    struct.pack_into(">4I", disc, 0x420, dol_offset, fst_offset, len(fst), len(fst))
    struct.pack_into(">I", disc, 0x458, 1)
    disc[0x2440 : 0x2440 + 10] = b"2027/01/02"
    struct.pack_into(">3I", disc, 0x2450, entry, len(code), 0)
    disc[0x2460 : 0x2460 + len(code)] = code
    disc[dol_offset : dol_offset + len(dol)] = dol
    disc[fst_offset : fst_offset + len(fst)] = fst
    open(out, "wb").write(disc)


main()
