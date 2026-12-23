// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Small functions that end the way compilers like it: with other instructions between those that
// get the return address back. The JIT follows such calls. Here, it often has to leave its code
// right there, as something isn't like before: where a pointer leads, or a format of numbers.
#include "rt.h"

typedef uint32_t u32;

enum
{
  ROUNDS = 100,
  CALLS = 50,
  LOCKED_CACHE = 0xE0000000,
  GQR_FLOATS = 0,
  GQR_BYTES = 0x00040004,
};

// r0 has the return address in between, and at the start something else that the interpreter gets to
// see (mtxer). So if the JIT forgets about r0, the function returns to that.
#define START                                                                                      \
  "  li 0,0\n"                                                                                     \
  "  mtxer 0\n"                                                                                    \
  "  mflr 0\n"                                                                                     \
  "  stwu 1,-16(1)\n"                                                                              \
  "  stw 0,20(1)\n"

__asm__(".text\n"
        // void StoreAtEnd(u32* pointer, u32 value)
        "StoreAtEnd:\n" START "  addi 4,4,1\n"
        "  lwz 0,20(1)\n"
        "  stw 4,0(3)\n"
        "  mtlr 0\n"
        "  addi 1,1,16\n"
        "  blr\n"
        // u32 LoadAtEnd(const u32* pointer)
        "LoadAtEnd:\n" START "  li 5,3\n"
        "  lwz 0,20(1)\n"
        "  addi 1,1,16\n"
        "  lwz 3,4(3)\n"
        "  add 3,3,5\n"
        "  mtlr 0\n"
        "  blr\n"
        // u32 CallAtEnd(const u32* pointer): the same with a call before
        "CallAtEnd:\n" START "  stw 31,12(1)\n"
        "  mr 31,3\n"
        "  bl LoadAtEnd\n"
        "  lwz 0,20(1)\n"
        "  lwz 4,0(31)\n"
        "  lwz 31,12(1)\n"
        "  add 3,3,4\n"
        "  mtlr 0\n"
        "  addi 1,1,16\n"
        "  blr\n"
        // void LoadPairAtEnd(const void* from, float* to): in GQR 5's format
        "LoadPairAtEnd:\n" START "  lwz 0,20(1)\n"
        "  .long 0xE0035000\n"  // psq_l 0,0(3),0,5
        "  addi 1,1,16\n"
        "  mtlr 0\n"
        "  stfs 0,0(4)\n"
        "  blr\n");

void StoreAtEnd(u32* pointer, u32 value);
u32 LoadAtEnd(const u32* pointer);
u32 CallAtEnd(const u32* pointer);
void LoadPairAtEnd(const void* from, float* to);

static u32 numbers[8] = {0x3F800000, 0x40000000, 3, 4, 5, 6, 7, 8};

// The same calls each time, so that this is compiled for what it usually gets.
__attribute__((noinline)) static u32 CallAll(u32* to, const u32* from, const u32* others, u32 count)
{
  u32 sum = 0;
  for (u32 call = 0; call < count; ++call)
  {
    StoreAtEnd(to, call);
    sum += LoadAtEnd(from);
    sum = (sum << 1 | sum >> 31) ^ CallAtEnd(others);
    float value;
    LoadPairAtEnd(numbers, &value);
    sum += (u32)(int)value;
  }
  return sum;
}

int main(void)
{
  u32* const cached = (u32*)LOCKED_CACHE;
  u32 sum = 0;
  for (u32 i = 0; i < 8; ++i)
    cached[i] = i * 100;

  for (u32 round = 0; round < ROUNDS; ++round)
  {
    // One thing is different in each of these rounds.
    const u32 kind = round % 16;
    const u32 format = kind == 12 ? GQR_BYTES : GQR_FLOATS;
    __asm__ volatile("mtspr 917,%0" : : "r"(format));
    sum = sum * 3 + CallAll(kind == 6 ? &cached[2] : &numbers[2], kind == 8 ? cached : numbers,
                            kind == 10 ? &cached[1] : &numbers[1], CALLS);
  }
  printf("calls %u %u %u\n", sum, numbers[2], cached[2]);
  return sum & 0xFF;
}
