#!/usr/bin/env python3
# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

"""Shows what Boost saw in a game, from a dolphin.log.

The first few times that Boost watches a game, it writes "Drawing code, data:" lines with everything
that it has seen to the log. This looks for the functions that can be skipped again, with the source
code as it is now, and lists them in a tree of all calls. Build the tests first (make jit).
"""

import argparse
import base64
import pathlib
import re
import subprocess
import tempfile
import zlib

DATA = re.compile(r"Drawing code, data: ([0-9A-Za-z+/=]+)$")
PROGRAM = pathlib.Path(__file__).resolve().parents[2] / "build-tests/bin/jit"


def read_log(path):
    """Returns the recordings, in the order of the log."""
    recordings = []
    stream = None
    for line in path.read_text(errors="replace").splitlines():
        if not (match := DATA.search(line)):
            continue
        if stream is None:
            stream = zlib.decompressobj()
            recordings.append(b"")
        recordings[-1] += stream.decompress(base64.b64decode(match[1]))
        if stream.eof:
            stream = None
    if stream is not None:
        print("The last recording isn't complete.")
        recordings.pop()
    return recordings


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=pathlib.Path)
    parser.add_argument(
        "--percent",
        type=float,
        default=0.5,
        help="only list calls with at least this share of the code that ran (default: %(default)s)",
    )
    parser.add_argument("--save", type=pathlib.Path, help="also write the recordings to this folder")
    arguments = parser.parse_args()

    with tempfile.TemporaryDirectory() as temporary:
        folder = arguments.save or pathlib.Path(temporary)
        folder.mkdir(parents=True, exist_ok=True)
        for number, recording in enumerate(read_log(arguments.log), 1):
            path = folder / f"recording-{number}.bin"
            path.write_bytes(recording)
            print(f"Recording {number}:", flush=True)
            subprocess.run([PROGRAM, "functions", path, str(arguments.percent)], check=False)


if __name__ == "__main__":
    main()
