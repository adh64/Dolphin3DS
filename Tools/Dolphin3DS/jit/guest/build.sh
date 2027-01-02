#!/usr/bin/env bash

# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

# Builds the PowerPC programs that the JIT's test runs, each with several compilers and settings.
#
# Usage: build.sh OUTPUT_FOLDER [NUMBER_OF_RANDOM_PROGRAMS]
#
# Needs PowerPC versions of GCC and binutils, Clang, and Csmith for the random programs. On Ubuntu:
#   apt install gcc-powerpc-linux-gnu clang csmith libcsmith-dev
set -euo pipefail

guest=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
mkdir -p "$1"
out=$(cd "$1" && pwd)
random_programs=${2:-400}
jobs=${JOBS:-$(nproc)}
export guest out

# Some systems only have GCC with its version in the name.
export PPC_LD=${PPC_LD:-powerpc-linux-gnu-ld}
export PPC_GCC=${PPC_GCC:-powerpc-linux-gnu-gcc}
if ! command -v "$PPC_GCC" > /dev/null; then
  PPC_GCC=$(compgen -c powerpc-linux-gnu-gcc- | grep -E -- '-gcc-[0-9]+$' | sort -V | tail -n 1)
fi

common=(-ffreestanding -fno-stack-protector -fno-pic -fno-builtin -fno-asynchronous-unwind-tables -w
  "-I$guest" "-I$guest/include")
export GCC_FLAGS="-mcpu=750 -mhard-float -mno-altivec -mlong-double-64 -no-pie -nostdlib -msdata=none -G0 ${common[*]}"
export CLANG_FLAGS="--target=powerpc-unknown-none-elf -mcpu=750 ${common[*]}"

# build NAME SOURCE STARTUP COMPILER [FLAGS...]
build() {
  local name=$1 source=$2 startup=$3 compiler=$4 runtime_compiler objects=$out/objects/$1
  shift 4
  mkdir -p "$(dirname "$objects")" "$(dirname "$out/$name")"
  case $compiler in
    gcc) compiler="$PPC_GCC $GCC_FLAGS" ;;
    clang) compiler="clang $CLANG_FLAGS" ;;
  esac
  runtime_compiler=$compiler
  if [ "${source##*.}" = cpp ]; then
    compiler="clang++ $CLANG_FLAGS -std=c++20 -fno-exceptions -fno-rtti -fno-threadsafe-statics"
  fi
  # shellcheck disable=SC2086
  $compiler "$@" -c "$source" -o "$objects.o" &&
    $runtime_compiler "$@" -c "$guest/rt.c" -o "$objects.rt.o" &&
    "$PPC_GCC" -mcpu=750 -Wa,-mgekko "-I$guest" -c "$guest/$startup.S" -o "$objects.start.o" &&
    "$PPC_LD" --no-warn-rwx-segments -z noexecstack -T "$guest/link.ld" -nostdlib -static -o "$out/$name.elf" \
      "$objects.start.o" "$objects.o" "$objects.rt.o" "$("$PPC_GCC" -print-libgcc-file-name)"
}

# A random C program. The seed says which compiler it gets.
random() {
  local seed=$1 source=$out/objects/random/$1.c options=(--no-packed-struct --max-funcs 6)
  local compilers=("gcc -O1" "gcc -O2" "gcc -Os -mmultiple" "gcc -O3 -mmultiple -mupdate" "clang -O1"
    "clang -O2" "clang -Os" "gcc -O0")
  mkdir -p "$out/objects/random"
  if ((seed % 3 == 0)); then
    options+=(--float)
  fi
  # (Some seeds take forever, or give a program that doesn't compile without a C library. Csmith also
  # writes a file with the sizes of its types into the current folder.)
  timeout 20 csmith --seed "$seed" "${options[@]}" -o "$source" > /dev/null 2>&1 || return 0
  sed -i 's/#include "csmith.h"/#include "csmith_rt.h"/' "$source"
  # shellcheck disable=SC2086
  build "random/random-$seed" "$source" crt0 ${compilers[seed % 8]} -I/usr/include/csmith \
    > /dev/null 2>&1 || true
}
# A disc image whose own program loads the game from it, as with real games.
disc() {
  local name=$1 game=$2
  mkdir -p "$out/objects/$(dirname "$name")" "$(dirname "$out/$name")"
  "$PPC_GCC" -mcpu=750 -msoft-float -no-pie -nostdlib -static -O2 -msdata=none -G0 -ffreestanding \
    -fno-pic -fno-builtin -fno-stack-protector -fno-asynchronous-unwind-tables \
    -Wl,--section-start=.init=0x81200000,-Ttext=0x81200040,-e,_start,-N \
    -Wl,--build-id=none,-z,noexecstack,--no-warn-rwx-segments \
    "$guest/apploader.c" -o "$out/objects/$name.elf" &&
    python3 "$guest/make-disc.py" "$out/$game.elf" "$out/objects/$name.elf" 4 "$out/$name.iso"
}
export -f build random disc

cd "$out"
{
  for program in asmops cache cache2 calls fp indexed integer returns structs; do
    for settings in "gcc -O0" "gcc -O1" "gcc -O2" "gcc -Os -mmultiple" "gcc -O3 -mmultiple -mupdate" \
      "clang -O1" "clang -O2" "clang -O3"; do
      echo "build programs/$program-${settings// /} $guest/$program.c crt0 $settings"
    done
  done
  for settings in "gcc -O0" "gcc -O1" "gcc -O2" "gcc -Os -mmultiple" "gcc -O3 -mmultiple -mupdate" \
    "gcc -O2 -DSWITCHES_FPU_AT_ONCE" "clang -O1" "clang -O2" "clang -O2 -DSWITCHES_FPU_AT_ONCE"; do
    echo "build os/os-${settings// /} $guest/os.c os $settings"
  done
  for settings in "gcc -O0" "gcc -O1" "gcc -O2" "gcc -Os -mmultiple" "gcc -O3 -mmultiple -mupdate" \
    "clang -O1" "clang -O2"; do
    echo "build os/sounds-${settings// /} $guest/sounds.c os $settings"
  done
  for level in O1 O2 Os; do
    echo "build game/game-$level $guest/game.cpp crt0 clang -$level"
  done
  # (The compiler that games are made with doesn't turn calls into jumps.)
  for program in frames scenes pictures; do
    for settings in "gcc -O0" "gcc -O1" "gcc -O2" "gcc -Os" "gcc -Os -mmultiple" \
      "gcc -O2 -DNO_STATE_POINTER" "clang -O1" "clang -O2"; do
      echo "build frames/$program-${settings// /} $guest/$program.c os $settings -fno-optimize-sibling-calls"
    done
  done
  for settings in "gcc -O1" "gcc -O2" "gcc -Os" "clang -O1" "clang -O2" "clang -Os"; do
    echo "build waits/waits-${settings// /} $guest/waits.c crt0 $settings"
  done
  # (Clang doesn't know the assembly language for paired singles.)
  for settings in "gcc -O1" "gcc -O2" "gcc -Os"; do
    echo "build formats/formats-${settings// /} $guest/formats.c crt0 $settings"
  done
  for name in wii_reverb gamecube_reverb gamecube_crosstalk table_search; do
    echo "build loops/$name $guest/$name.S crt0 gcc -Wa,-mregnames,-mgekko"
  done
  echo "build screen/screen $guest/screen.c crt0 gcc -O2"
  echo "build tables/tables-gcc $guest/tables.c crt0 gcc -O2"
  for part in 1 2 3 4 5 6 7 8 9 10; do
    echo "build tables/tables-$part $guest/tables.c crt0 clang -O2 -DPART=$part"
  done
  for ((seed = 1; seed <= random_programs; seed++)); do
    echo "random $seed"
  done
} | xargs -P "$jobs" -d '\n' -I{} bash -c '{} || echo "failed: {}"'

disc screen/disc screen/screen

find "$out" -name "*.elf" | sed "s#^$out/##;s#/.*##" | sort | uniq -c
