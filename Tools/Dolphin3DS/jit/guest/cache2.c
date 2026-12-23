// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Cache instructions: flushing data, and code that changes with nothing but dcbf (Dolphin's JIT
// takes that as a hint), or with dcbf/dcbst and icbi as it should be done.
#include "rt.h"
static void out(unsigned x)
{
  printf("%08x\n", x);
}
typedef unsigned int u32;
static u32 data[4096] __attribute__((aligned(32)));
static u32 code[64] __attribute__((aligned(32)));

static __attribute__((noinline)) void DCFlushRange(void* p, u32 bytes)
{
  u32 n = (bytes + ((u32)p & 31) + 31) >> 5;
  __asm__ volatile("mtctr %1\n1: dcbf 0,%0\naddi %0,%0,32\nbdnz 1b\nsync"
                   : "+b"(p)
                   : "r"(n)
                   : "ctr", "memory");
}
static __attribute__((noinline)) void DCStoreRange(void* p, u32 bytes)
{
  u32 n = (bytes + ((u32)p & 31) + 31) >> 5;
  __asm__ volatile("mtctr %1\n1: dcbst 0,%0\naddi %0,%0,32\nbdnz 1b\nsync"
                   : "+b"(p)
                   : "r"(n)
                   : "ctr", "memory");
}
static __attribute__((noinline)) void DCInvalidateRange(void* p, u32 bytes)
{
  u32 n = (bytes + ((u32)p & 31) + 31) >> 5;
  __asm__ volatile("mtctr %1\n1: dcbi 0,%0\naddi %0,%0,32\nbdnz 1b"
                   : "+b"(p)
                   : "r"(n)
                   : "ctr", "memory");
}
static __attribute__((noinline)) void ICInvalidateRange(void* p, u32 bytes)
{
  u32 n = (bytes + ((u32)p & 31) + 31) >> 5;
  __asm__ volatile("mtctr %1\n1: icbi 0,%0\naddi %0,%0,32\nbdnz 1b\nsync\nisync"
                   : "+b"(p)
                   : "r"(n)
                   : "ctr", "memory");
}
typedef u32 (*Function)(u32);
static __attribute__((noinline)) void Write(u32 add, u32 lines)
{
  // addi r3,r3,add (several times); blr
  u32 i;
  for (i = 0; i < lines * 8 - 1; ++i)
    code[i] = 0x38630000 | (add + i & 0xFFFF);
  code[i] = 0x4E800020;
}
int main(void)
{
  u32 i, sum = 0, hid0;
  // Without the instruction cache, only the JIT can still have the old code.
  __asm__ volatile("mfspr %0,1008\n rlwinm %0,%0,0,17,15\n mtspr 1008,%0\n isync" : "=r"(hid0));
  for (i = 0; i < 4096; ++i)
    data[i] = i * 7;
  DCFlushRange(data, sizeof(data));
  DCStoreRange(data, sizeof(data));
  DCInvalidateRange(data + 128, 256);
  for (i = 0; i < 4096; ++i)
    sum += data[i];
  out(sum);
  for (i = 0; i < 40; ++i)
  {
    u32 k;
    const u32 lines = 1 + i % 5;
    Write(i * 11, lines);
    if (i % 3 == 0)
    {
      DCFlushRange(code, lines * 32);
    }
    else if (i % 3 == 1)
    {
      DCFlushRange(code, lines * 32);
    }
    else
    {
      DCFlushRange(code, lines * 32);
      DCInvalidateRange(data, 64);
    }
    for (k = 0; k < 5; ++k)
    {
      sum = ((Function)code)(sum) * 3 + k;
      out(sum);
    }
  }
  return 0;
}
