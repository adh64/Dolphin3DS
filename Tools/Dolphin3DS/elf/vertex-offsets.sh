#!/usr/bin/env bash

# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

# Prints what vertex-cost has to know of the 3DS build's VertexConverter: its size and where some of
# its members are.
#
# Usage: env $(./vertex-offsets.sh [BUILD_FOLDER]) ../../../build-tests/bin/vertex-cost
#
# The build folder is that of build-3ds.sh if none is given.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
build=${1:-$here/../../../build-3ds}
flags=$build/Source/Core/VideoBackends/Software/CMakeFiles/videosoftware.dir/flags.make
compiler=${DEVKITARM:-/opt/devkitpro/devkitARM}/bin/arm-none-eabi-g++

if [ ! -f "$flags" ]; then
  echo "There's no build in $build. Run build-3ds.sh first." >&2
  exit 1
fi
setting() {
  sed -n "s/^$1 = //p" "$flags"
}
eval "arguments=($(setting CXX_DEFINES) $(setting CXX_INCLUDES) $(setting CXX_FLAGS))"

# The numbers end up in the assembly code.
"$compiler" "${arguments[@]}" -w -S -o - -x c++ - <<'CODE' | sed -n 's/^.*@ offsets: //p' | tr -d '#'
#include <array>
#include <chrono>
#include <functional>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include <fmt/format.h>

#define private public
#include "VideoBackends/Software/CTRVertex.h"

using SW::CTRGPU::VertexConverter;

void Print()
{
  asm volatile("@ offsets: SIZE=%0 SHADE=%1 MEMEND=%2"
               :
               : "i"(sizeof(VertexConverter)),
                 "i"(__builtin_offsetof(VertexConverter, m_shader_can_shade)),
                 "i"(__builtin_offsetof(VertexConverter, m_memory_end)));
}
CODE
