#!/usr/bin/env bash
# Assembles the vertex shaders for the 3DS's GPU (*.v.pica) into CTRGPUShader.inc. Run it after changing one of them.
# Needs picasso, which comes with devkitPro's 3ds-dev.
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")"
export PATH=${DEVKITPRO:-/opt/devkitpro}/tools/bin:$PATH

binary=$(mktemp)
trap 'rm -f "$binary"' EXIT
picasso -o "$binary" CTRGPU.v.pica CTRGPUDraw.v.pica CTRGPUShade.v.pica CTRGPUSkin.v.pica
od -An -v -tx1 -w16 "$binary" | sed 's/ \(..\)/0x\1, /g; s/ $//' > CTRGPUShader.inc
