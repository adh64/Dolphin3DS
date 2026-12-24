#!/bin/bash
# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

# Assembles the vertex shaders of the 3DS GPU renderer (*.v.pica) into CTRGPUShader.inc, which the
# build includes. Needed after each change of a shader. Takes picasso from devkitPro.

set -e

cd "$(dirname "$0")/../../Source/Core/VideoBackends/Software"

PICASSO=${PICASSO:-${DEVKITPRO:-/opt/devkitpro}/tools/bin/picasso}
BINARY=$(mktemp)
trap 'rm -f "$BINARY"' EXIT

# The order is that of ProgramIndex in CTRGPU.cpp.
"$PICASSO" -o "$BINARY" CTRGPU.v.pica CTRGPUDraw.v.pica CTRGPUShade.v.pica CTRGPUSkin.v.pica
python3 - "$BINARY" > CTRGPUShader.inc <<'PYTHON'
import sys

data = open(sys.argv[1], "rb").read()
for i in range(0, len(data), 16):
    print(", ".join(f"0x{byte:02x}" for byte in data[i : i + 16]) + ",")
PYTHON
