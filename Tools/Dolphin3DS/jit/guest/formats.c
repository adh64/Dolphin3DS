// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Loops with paired singles and singles, as games have them for their models. In the first calls,
// some operands are something unusual, such as NaNs, or doubles that no single has the value of.
// That may not make the calls after them any slower. The test says what's unusual, compares the
// results with the interpreter's, and checks how the JIT computes them.
#include "rt.h"

typedef uint32_t u32;

// The test's choice.
#define kind (*(volatile u32*)0x80002FF8)
// Not 0 from the calls on that count.
#define is_usual (*(volatile u32*)0x80002FF4)

enum
{
  NOTHING,
  NANS,            // in memory
  TINY_NUMBERS,    // in memory, that aren't 0 but too small for a normal single
  DOUBLES,         // in registers
  SELDOM_DOUBLES,  // also later, once in a while
  KINDS,
};

#define FUNCTION __attribute__((noinline))
#define PAIRED(code) ".machine push\n.machine gekko\n" code ".machine pop\n"

enum
{
  POINTS = 24,
  FIRST_CALLS = 1000,
  // The JIT may need as many again to find out that nothing's unusual any more.
  LATER_CALLS = 3000,
  USUAL_CALLS = 1000,
};

static float matrix[16];  // of two columns with four rows, and then two more
static float points[POINTS * 4];
static float moved[POINTS * 4];
static float sums[POINTS * 4];
static float lengths[POINTS];
static double integers[POINTS];

// The usual loop of a function for matrices and points, with the matrix in registers.
FUNCTION static void Transform(void)
{
  __asm__ volatile(PAIRED("psq_l 0,0(%0),0,0\n"
                          "psq_l 1,8(%0),0,0\n"
                          "psq_l 2,16(%0),0,0\n"
                          "psq_l 3,24(%0),0,0\n"
                          "psq_l 4,32(%0),0,0\n"
                          "psq_l 5,40(%0),0,0\n"
                          "psq_l 6,48(%0),0,0\n"
                          "psq_l 7,56(%0),0,0\n"
                          "mtctr %3\n"
                          "1:\n"
                          "psq_l 8,0(%1),0,0\n"
                          "psq_l 9,8(%1),0,0\n"
                          "ps_muls0 10,0,8\n"
                          "ps_muls0 11,1,8\n"
                          "ps_madds1 10,2,8,10\n"
                          "ps_madds1 11,3,8,11\n"
                          "ps_madds0 10,4,9,10\n"
                          "ps_madds0 11,5,9,11\n"
                          "ps_madds1 10,6,9,10\n"
                          "ps_madds1 11,7,9,11\n"
                          "psq_st 10,0(%2),0,0\n"
                          "psq_st 11,8(%2),0,0\n"
                          "addi %1,%1,16\n"
                          "addi %2,%2,16\n"
                          "bdnz 1b\n")
                   :
                   : "b"(matrix), "b"(points), "b"(moved), "r"(POINTS)
                   : "ctr", "memory", "fr0", "fr1", "fr2", "fr3", "fr4", "fr5", "fr6", "fr7", "fr8",
                     "fr9", "fr10", "fr11");
}

// Adds scaled points to others. What they're scaled by and moved by comes from the caller.
FUNCTION static void AddScaled(double scale, double offset)
{
  register double f1 __asm__("fr1") = scale;
  register double f2 __asm__("fr2") = offset;
  const float* in = moved;
  float* out = sums;
  __asm__ volatile(PAIRED("ps_merge00 2,2,2\n"
                          "mtctr %4\n"
                          "1:\n"
                          "psq_l 3,0(%0),0,0\n"
                          "psq_l 4,8(%0),0,0\n"
                          "psq_l 5,0(%1),0,0\n"
                          "ps_madds0 5,3,1,5\n"
                          "ps_muls0 6,4,1\n"
                          "ps_add 5,5,2\n"
                          "ps_sub 6,6,2\n"
                          "ps_neg 7,6\n"
                          "ps_sel 6,6,6,7\n"
                          "ps_merge10 5,5,5\n"
                          "ps_sum0 6,6,5,6\n"
                          "psq_st 5,0(%1),0,0\n"
                          "psq_st 6,8(%1),0,0\n"
                          "addi %0,%0,16\n"
                          "addi %1,%1,16\n"
                          "bdnz 1b\n")
                   : "+b"(in), "+b"(out), "+f"(f2)
                   : "f"(f1), "r"(POINTS)
                   : "ctr", "memory", "fr3", "fr4", "fr5", "fr6", "fr7");
}

// What a compiler makes of code without vectors, with constants in registers.
FUNCTION static void Measure(float scale, float limit)
{
  for (u32 i = 0; i < POINTS; ++i)
  {
    const float* p = &moved[i * 4];
    const float length = p[0] * p[0] + p[1] * p[1] + p[2] * p[2] * scale;
    lengths[i] = length > limit ? limit : length * scale + limit;
  }
}

// fctiwz puts its integers into NaNs. Until they're stored, they have to keep all of their bits,
// even if something else computes with the same register.
FUNCTION static void StoreIntegers(void)
{
  const float* in = points;
  double* out = integers;
  __asm__ volatile("lfs 3,0(%0)\n"
                   "fctiwz 3,3\n"
                   "mtctr %2\n"
                   "1:\n"
                   "lfsu 4,4(%0)\n"
                   "fadds 5,4,3\n"
                   "stfd 3,0(%1)\n"
                   "addi %1,%1,8\n"
                   "fctiwz 3,4\n"
                   "bdnz 1b\n"
                   : "+b"(in), "+b"(out)
                   : "r"(POINTS)
                   : "ctr", "memory", "fr3", "fr4", "fr5");
}

// (So that its operands can be doubles that nothing has rounded.)
static void (*volatile measure)(double, double) = (void (*)(double, double))Measure;

static void FillPoints(u32 seed, int is_unusual)
{
  union
  {
    u32 word;
    float number;
  } value;
  for (u32 i = 0; i < POINTS * 4; ++i)
  {
    seed = seed * 1664525 + 1013904223;
    points[i] = (float)(int)(seed >> 24) - 128.0f;
    if (!is_unusual || seed >> 16 & 3)
      continue;
    value.word = kind == NANS ? 0x7F800001 + (seed >> 9) : seed >> 10;
    points[i] = value.number;
  }
  for (u32 i = 0; i < 16; ++i)
    matrix[i] = (float)((int)(i * 7 % 5) - 2) * 0.5f;
  if (is_unusual && kind != DOUBLES)
    matrix[seed >> 20 & 15] = points[seed >> 12 & 63];
}

int main(void)
{
  if (kind >= KINDS)
    return 0;
  for (u32 call = 0; call < FIRST_CALLS + LATER_CALLS + USUAL_CALLS; ++call)
  {
    const int is_first = call < FIRST_CALLS;
    int is_unusual = kind != NOTHING && is_first && call % 3 != 0;
    if (kind == SELDOM_DOUBLES)
      is_unusual = call % 64 == 0;
    const int has_doubles = is_unusual && kind >= DOUBLES;
    if (call % 16 == 0 || is_unusual || call == FIRST_CALLS)
      FillPoints(call * 77, is_unusual && !has_doubles);
    Transform();
    const double third = 1.0 / 3.0;
    AddScaled(has_doubles ? third : 0.25, has_doubles ? 1.0 - third : 3.0);
    measure(has_doubles ? third : 0.5, has_doubles ? third * 1e-60 : 1000.0);
    StoreIntegers();
    if (is_unusual || call == FIRST_CALLS)
      memset(sums, 0, sizeof sums);
    if (call == FIRST_CALLS + LATER_CALLS)
      is_usual = 1;
  }
  u32 sum = 0;
  const u32* words = (const u32*)sums;
  for (u32 i = 0; i < POINTS * 4; ++i)
    sum = (sum << 5 | sum >> 27) ^ words[i];
  words = (const u32*)lengths;
  for (u32 i = 0; i < POINTS; ++i)
    sum = (sum << 5 | sum >> 27) ^ words[i];
  words = (const u32*)integers;
  for (u32 i = 0; i < POINTS * 2; ++i)
    sum = (sum << 5 | sum >> 27) ^ words[i];
  printf("%u\n", sum);
  return 0;
}
