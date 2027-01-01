#!/usr/bin/env bash
# Builds Dolphin3DS.cia and Dolphin3DS.firm. README.md says what has to be installed for that.
#
# Usage: ./build-3ds.sh [build folder]
# The build folder is build-3ds if none is given. Set JOBS to change how many files are compiled at the same time.
set -euo pipefail

source_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
build_dir=${1:-$source_dir/build-3ds}
jobs=${JOBS:-$(nproc 2> /dev/null || sysctl -n hw.ncpu)}

export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
export DEVKITARM=${DEVKITARM:-$DEVKITPRO/devkitARM}
export PATH=$DEVKITPRO/tools/bin:$DEVKITARM/bin:$PATH

fail() {
  echo "$1" >&2
  exit 1
}

if [ ! -f "$DEVKITPRO/cmake/3DS.cmake" ]; then
  fail "devkitPro's 3ds-cmake isn't in $DEVKITPRO. See \"Building from source\" in README.md."
fi
if ! command -v cmake > /dev/null; then
  fail "CMake isn't installed."
fi
if ! command -v python3 > /dev/null; then
  fail "Python 3 isn't installed."
fi
if ! command -v makerom > /dev/null; then
  fail "makerom isn't on the PATH. It's at https://github.com/3DSGuy/Project_CTR/releases."
fi

cmake -S "$source_dir" -B "$build_dir" -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/3DS.cmake"
cmake --build "$build_dir" --target dolphin-3ds-cia dolphin-3ds-firm -j "$jobs"

echo
echo "Done: $build_dir/Dolphin3DS.cia and $build_dir/Dolphin3DS.firm"
