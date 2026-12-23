// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Loops through tables and arrays of several sizes and shapes, for the JIT's prefetches: what they
// find must not depend on them, and each part's cycles are compared with and without (NOPLD=1).
#include "rt.h"
#ifndef PART
#define PART 0
#endif
struct entry
{
  uint32_t a, b, c, d, e, hash;
};  // 24 bytes, as in a resource archive
struct table
{
  struct entry* entries;
  uint32_t count;
};
struct object
{
  float pos[3], vel[3];
  uint32_t flags, next;
  float radius, pad[3];
};  // 48 bytes
static struct entry entries[6000];
static struct object objects[2000];
static uint32_t words[32768];
static uint16_t halves[8192];
static uint8_t bytes[16384];
static float vectors[6000][3], results[6000][3];

static int __attribute__((noinline)) find(volatile struct table* t, uint32_t hash)
{
  for (uint32_t i = 0; i < t->count; i++)
    if (t->entries[i].hash == hash)
      return i;
  return -1;
}
static int __attribute__((noinline)) find_last(const struct entry* e, int count, uint32_t hash)
{
  for (int i = count - 1; i >= 0; i--)
    if (e[i].hash == hash)
      return i;
  return -1;
}
static float __attribute__((noinline)) move(struct object* o, int count, float dt)
{
  float sum = 0;
  for (int i = 0; i < count; i++, o++)
  {
    if (o->flags & 1)
      continue;
    for (int k = 0; k < 3; k++)
      o->pos[k] += o->vel[k] * dt;
    sum += o->pos[0] * o->radius;
  }
  return sum;
}
static void __attribute__((noinline)) transform(float (*out)[3], float (*in)[3], const float m[12],
                                                int count)
{
  for (int i = 0; i < count; i++)
  {
    const float x = in[i][0], y = in[i][1], z = in[i][2];
    out[i][0] = m[0] * x + m[1] * y + m[2] * z + m[3];
    out[i][1] = m[4] * x + m[5] * y + m[6] * z + m[7];
    out[i][2] = m[8] * x + m[9] * y + m[10] * z + m[11];
  }
}
static uint32_t __attribute__((noinline)) sum_words(const uint32_t* p, int count, int step)
{
  uint32_t sum = 0;
  for (int i = 0; i < count; i += step)
    sum = (sum << 1 | sum >> 31) + p[i];
  return sum;
}
static uint32_t __attribute__((noinline)) sum_halves(const uint16_t* p, int count)
{
  uint32_t sum = 0;
  while (count--)
    sum = sum * 5 + *p++;
  return sum;
}
static int __attribute__((noinline)) length(const uint8_t* p)
{
  int n = 0;
  while (p[n])
    n++;
  return n;
}
static uint32_t __attribute__((noinline)) chain(const struct object* o, int count)
{
  uint32_t i = 0, sum = 0;
  while (count--)
  {
    sum ^= o[i].flags + i;
    i = o[i].next;
  }
  return sum;
}
int main(void)
{
  // (Each part only fills what it needs, as most of the time would go there otherwise.)
#if PART <= 3 || PART == 10
  for (int i = 0; i < 6000; i++)
    entries[i].hash = i * 2654435761u;
#endif
#if PART == 0 || PART == 4 || PART == 9
  for (int i = 0; i < 2000; i++)
  {
    for (int k = 0; k < 3; k++)
      objects[i].pos[k] = i - k * 700, objects[i].vel[k] = k * 0.5f - 1;
    objects[i].flags = i * 7 >> 2;
    objects[i].next = (i * 1201u + 7) % 2000;
    objects[i].radius = 1 + (i & 7);
  }
#endif
#if PART == 0 || PART == 6
  for (int i = 0; i < 32768; i++)
    words[i] = i * 77777u;
#endif
#if PART == 0 || PART == 7
  for (int i = 0; i < 8192; i++)
    halves[i] = i * 777u;
#endif
#if PART == 0 || PART == 8
  memset(bytes, 5, 16383);
#endif
#if PART == 0 || PART == 5
  for (int i = 0; i < 6000; i++)
    for (int k = 0; k < 3; k++)
      vectors[i][k] = i - k * 2000;
#endif
  const float m[12] = {0.5f, -0.25f, 1, 10, 0.75f, 2, -0.125f, -20, 1, 0.0625f, 0.5f, 30};

  uint32_t sum = 0;
#if PART == 0 || PART == 1
  volatile struct table t = {entries, 1000};
  for (int i = 0; i < 80; i++)
    sum = sum * 31 + find(&t, (i * 25u) * 2654435761u);
  printf("find %08x\n", sum);
#endif
#if PART == 0 || PART == 2
  volatile struct table big = {entries, 6000};
  for (int i = 0; i < 24; i++)
    sum = sum * 31 + find(&big, (i * 230u + 300) * 2654435761u);
  printf("big %08x\n", sum);
#endif
#if PART == 0 || PART == 3
  for (int i = 0; i < 40; i++)
    sum = sum * 31 + find_last(entries, 2000, (i * 48u) * 2654435761u);
  printf("last %08x\n", sum);
#endif
#if PART == 0 || PART == 4
  float f = 0;
  for (int i = 0; i < 12; i++)
    f += move(objects, 2000, 0.5f);
  printf("move %d\n", (int)f);
#endif
#if PART == 0 || PART == 5
  for (int i = 0; i < 4; i++)
    transform(results, vectors, m, 6000);
  printf("transform %d %d\n", (int)results[17][0], (int)results[5999][2]);
#endif
#if PART == 0 || PART == 6
  for (int i = 0; i < 8; i++)
    sum += sum_words(words, 32768, 1) + sum_words(words, 32768, 16);
  printf("words %08x\n", sum);
#endif
#if PART == 0 || PART == 7
  for (int i = 0; i < 20; i++)
    sum += sum_halves(halves, 8192);
  printf("halves %08x\n", sum);
#endif
#if PART == 0 || PART == 8
  for (int i = 0; i < 12; i++)
    sum += length(bytes + i);
  printf("length %08x\n", sum);
#endif
#if PART == 0 || PART == 9
  for (int i = 0; i < 12; i++)
    sum += chain(objects, 4000);
  printf("chain %08x\n", sum);
#endif
#if PART == 0 || PART == 10
  // A small table that stays in the L1 cache, where prefetches can only cost something.
  volatile struct table small = {entries, 200};
  for (int i = 0; i < 200; i++)
    sum = sum * 31 + find(&small, i * 2654435761u);
  printf("small %08x\n", sum);
#endif
  return 0;
}
