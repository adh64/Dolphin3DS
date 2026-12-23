// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
static inline double fabs(double x)
{
  return x < 0 ? -x : x;
}
static inline float fabsf(float x)
{
  return x < 0 ? -x : x;
}
static inline double ldexp(double x, int e)
{
  while (e > 0)
    x *= 2, e--;
  while (e < 0)
    x *= 0.5, e++;
  return x;
}
static inline float ldexpf(float x, int e)
{
  return ldexp(x, e);
}
static inline double frexp(double x, int* e)
{
  *e = 0;
  if (x == 0)
    return x;
  while (fabs(x) >= 1)
    x *= 0.5, ++*e;
  while (fabs(x) < 0.5)
    x *= 2, --*e;
  return x;
}
