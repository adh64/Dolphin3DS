#!/usr/bin/env python3
# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

"""Disassembles the pieces of a game's code that a dolphin.log has.

The "Profile:" lines list the busiest blocks and functions of the game's code with their
instructions. Needs a version of binutils for PowerPC.
"""

import argparse
import os
import pathlib
import re
import subprocess
import tempfile

BLOCK = re.compile(r"^(function )?([0-9a-f]{8}) +([\d.]+)% \d+ instructions")
WORDS = re.compile(r"^ ([0-9a-f]{8}): ((?:[0-9a-f]{8} ?)+)$")
OBJDUMP = [
    os.environ.get("PPC_OBJDUMP", "powerpc-linux-gnu-objdump"),
    "--disassemble-all",
    "--target=binary",
    "--architecture=powerpc:750",
    "--disassembler-options=gekko,broadway",
    "--endian=big",
]


def read_logs(paths):
    """Returns the blocks and functions with their shares of the time, and all words of code by
    address."""
    blocks, words = {}, {}
    block = None
    for path in paths:
        for line in path.read_text(errors="replace").splitlines():
            if match := BLOCK.match(line):
                block = ("function" if match[1] else "block", int(match[2], 16))
                blocks.setdefault(block, (match[3], []))
            elif (match := WORDS.match(line)) and block is not None:
                # The log has physical addresses.
                address = int(match[1], 16) | 0x80000000
                code = match[2].split()
                blocks[block][1].append((address, address + 4 * len(code)))
                words.update({address + 4 * i: word for i, word in enumerate(code)})
    return blocks, words


def disassemble(words, start, end):
    with tempfile.NamedTemporaryFile() as file:
        file.write(b"".join(bytes.fromhex(words[address]) for address in range(start, end, 4)))
        file.flush()
        output = subprocess.run(
            [*OBJDUMP, f"--adjust-vma={start}", file.name],
            capture_output=True,
            check=True,
            text=True,
        ).stdout
    for line in output.splitlines():
        address, *columns = line.split("\t")
        if len(columns) >= 2:
            print(f"  {address.strip()} {columns[0].replace(' ', '')}  {' '.join(columns[1:])}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", nargs="+", type=pathlib.Path)
    parser.add_argument(
        "--block",
        action="append",
        type=lambda text: int(text, 16),
        help="only the block or function at this address (can be used several times)",
    )
    parser.add_argument(
        "--by-address",
        action="store_true",
        help="all code once in the order of its addresses, not block by block",
    )
    arguments = parser.parse_args()

    blocks, words = read_logs(arguments.log)
    if arguments.by_address:
        addresses = sorted(words)
        starts = [address for address in addresses if address - 4 not in words]
        ends = [address + 4 for address in addresses if address + 4 not in words]
        for start, end in zip(starts, ends):
            print(f"{start:08x} to {end:08x}")
            disassemble(words, start, end)
        return
    for (kind, address), (share, parts) in blocks.items():
        if arguments.block and address not in arguments.block:
            continue
        print(f"{kind} {address:08x}, {share}% of the time")
        for start, end in dict.fromkeys(parts):
            disassemble(words, start, end)


if __name__ == "__main__":
    main()
