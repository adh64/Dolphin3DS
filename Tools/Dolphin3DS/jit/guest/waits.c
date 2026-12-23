// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Loops that wait until an interrupt handler has counted on, in the ways that games do, and some
// that look alike but do something meanwhile. The test says which one to run, and checks how much
// of the time was skipped.
#include "rt.h"

typedef uint32_t u32;
typedef int32_t s32;

// The startup code's interrupt handler counts here.
#define interrupts (*(volatile u32*)0x80001898)
// The test's choice.
#define kind (*(volatile u32*)0x80002FF8)

#define FUNCTION __attribute__((noinline))

static volatile u32 last_picture, pictures_to_wait = 1;
static volatile u32 is_waiting = 1;
static volatile u32 rounds;

FUNCTION static u32 GetCount(void)
{
  return interrupts;
}
FUNCTION static u32 GetTarget(void)
{
  return last_picture + pictures_to_wait;
}
// Has more than one way through it.
FUNCTION static u32 GetState(void)
{
  if (interrupts - last_picture >= 2)
    return 0;
  return is_waiting ? 2 : 1;
}
FUNCTION static u32 GetDifference(u32 a, u32 b)
{
  return a - b;
}

// What's loaded is compared right away.
FUNCTION static void WaitInPlace(void)
{
  const u32 before = interrupts;
  while (interrupts == before)
    ;
}

// A round starts with a call. What it returns is used in the middle of the round.
FUNCTION static void WaitWithCall(void)
{
  while (GetCount() <= last_picture + (pictures_to_wait - 1))
    ;
  last_picture = GetCount();
}

FUNCTION static void WaitWithCalls(void)
{
  while (GetCount() < GetTarget())
    ;
  last_picture = GetCount();
}

FUNCTION static void WaitForState(void)
{
  while (GetState() != 0)
    ;
  last_picture = GetCount();
}

// The function gets what was loaded.
FUNCTION static void WaitWithArguments(void)
{
  const u32 before = interrupts;
  while (GetDifference(interrupts, before) < 2)
    ;
}

// --- These may not be skipped ---

FUNCTION static void CountRounds(void)
{
  const u32 before = GetCount();
  u32 count = 0;
  while (GetCount() == before)
    ++count;
  rounds += count;
}

// The function's result depends on how often it was called.
FUNCTION static u32 Next(u32 value)
{
  return value * 5 + 1;
}
FUNCTION static void CountWithCalls(void)
{
  const u32 before = GetCount();
  u32 value = 0, count = 0;
  do
  {
    value = Next(value);
    if ((value & 0xFF) == 0)
      ++count;
  } while (GetCount() == before);
  rounds += count * 256;
}

// Goes on after a while, even if nothing has happened.
FUNCTION static void WaitWithLimit(void)
{
  const u32 before = GetCount();
  s32 left = 100000;
  while (GetCount() == before && --left > 0)
    ;
  rounds += 100000 - left;
}

typedef struct
{
  void (*wait)(void);
  u32 is_skippable;
} Wait;
static const Wait waits[] = {
    {WaitInPlace, 1},       {WaitWithCall, 1}, {WaitWithCalls, 1},  {WaitForState, 1},
    {WaitWithArguments, 1}, {CountRounds, 0},  {CountWithCalls, 0}, {WaitWithLimit, 0},
};

int main(void)
{
  if (kind >= sizeof waits / sizeof waits[0])
    return 0;
  const Wait* wait = &waits[kind];
  last_picture = interrupts;
  for (u32 i = 0; i < 200; ++i)
    wait->wait();
  printf("%u\n", wait->is_skippable);
  return 0;
}
