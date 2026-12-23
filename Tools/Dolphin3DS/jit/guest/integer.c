// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "rt.h"
static uint32_t rnd = 12345;
static uint32_t R(void)
{
  rnd ^= rnd << 13;
  rnd ^= rnd >> 17;
  rnd ^= rnd << 5;
  return rnd;
}
static uint32_t rotl(uint32_t x, int n)
{
  return (x << n) | (x >> (32 - n));
}
// SHA-1
static void sha1(uint32_t h[5], const uint8_t* p)
{
  uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
  for (int i = 0; i < 16; i++)
    w[i] = p[i * 4] << 24 | p[i * 4 + 1] << 16 | p[i * 4 + 2] << 8 | p[i * 4 + 3];
  for (int i = 16; i < 80; i++)
    w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
  for (int i = 0; i < 80; i++)
  {
    uint32_t f, k;
    if (i < 20)
      f = (b & c) | (~b & d), k = 0x5A827999;
    else if (i < 40)
      f = b ^ c ^ d, k = 0x6ED9EBA1;
    else if (i < 60)
      f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
    else
      f = b ^ c ^ d, k = 0xCA62C1D6;
    uint32_t t = rotl(a, 5) + f + e + k + w[i];
    e = d;
    d = c;
    c = rotl(b, 30);
    b = a;
    a = t;
  }
  h[0] += a;
  h[1] += b;
  h[2] += c;
  h[3] += d;
  h[4] += e;
}
static uint32_t crctab[256];
static uint32_t crc(uint32_t c, const uint8_t* p, int n)
{
  c = ~c;
  while (n--)
    c = crctab[(c ^ *p++) & 255] ^ (c >> 8);
  return ~c;
}
static int cmpfn(const void* a, const void* b)
{
  int x = *(const int*)a, y = *(const int*)b;
  return x < y ? -1 : x > y;
}
static void sort(int* a, int l, int r, int (*cmp)(const void*, const void*))
{
  while (l < r)
  {
    int i = l, j = r, p = a[(l + r) / 2];
    while (i <= j)
    {
      while (cmp(&a[i], &p) < 0)
        i++;
      while (cmp(&a[j], &p) > 0)
        j--;
      if (i <= j)
      {
        int t = a[i];
        a[i] = a[j];
        a[j] = t;
        i++;
        j--;
      }
    }
    if (j - l < r - i)
    {
      sort(a, l, j, cmp);
      l = i;
    }
    else
    {
      sort(a, i, r, cmp);
      r = j;
    }
  }
}
static uint8_t buf[4096], out[8192], back[4096];
static int arr[600];
static uint64_t mix64(uint64_t x)
{
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ull;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebull;
  return x ^ (x >> 31);
}
static int lz(const uint8_t* s, int n, uint8_t* d)
{
  static int head[256];
  int o = 0, i = 0;
  for (int k = 0; k < 256; k++)
    head[k] = -1;
  while (i < n)
  {
    int h = (s[i] * 7 + (i + 1 < n ? s[i + 1] : 0) * 13) & 255, m = head[h], l = 0;
    head[h] = i;
    if (m >= 0 && i - m < 256)
      while (i + l < n && s[m + l] == s[i + l] && l < 255)
        l++;
    if (l > 3)
    {
      d[o++] = 1;
      d[o++] = i - m;
      d[o++] = l;
      i += l;
    }
    else
    {
      d[o++] = 0;
      d[o++] = s[i++];
    }
  }
  return o;
}
static int unlz(const uint8_t* s, int n, uint8_t* d)
{
  int o = 0, i = 0;
  while (i < n)
    if (s[i++])
    {
      int k = s[i++], l = s[i++];
      while (l--)
      {
        d[o] = d[o - k];
        o++;
      }
    }
    else
      d[o++] = s[i++];
  return o;
}
struct bits
{
  unsigned a : 3, b : 7, c : 1;
  signed d : 9;
  unsigned e : 12;
};
static int sw(int x)
{
  switch (x)
  {
  case 0:
    return 5;
  case 1:
    return x * 3;
  case 2:
    return 77;
  case 3:
    return x << 4;
  case 4:
    return -x;
  case 5:
    return 1 / (x - 4);
  case 6:
    return 9;
  case 7:
    return x ^ 0x55;
  case 8:
    return 123;
  case 9:
    return x % 4;
  default:
    return -1;
  }
}
static int ack(int m, int n)
{
  return m == 0 ? n + 1 : n == 0 ? ack(m - 1, 1) : ack(m - 1, ack(m, n - 1));
}
int main(void)
{
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  for (int i = 0; i < 256; i++)
  {
    uint32_t c = i;
    for (int k = 0; k < 8; k++)
      c = c & 1 ? 0xEDB88320 ^ (c >> 1) : c >> 1;
    crctab[i] = c;
  }
  for (int i = 0; i < 4096; i++)
    buf[i] = (R() % 5) ? "abcabcdabcde"[R() % 12] : R();
  for (int i = 0; i < 64; i++)
    sha1(h, buf + i * 64);
  printf("sha %08x %08x %08x %08x %08x\n", h[0], h[1], h[2], h[3], h[4]);
  printf("crc %08x\n", crc(0, buf, 4096));
  int n = lz(buf, 4096, out), m = unlz(out, n, back);
  printf("lz %d %d %d\n", n, m, memcmp(buf, back, 4096));
  for (int i = 0; i < 600; i++)
    arr[i] = R();
  sort(arr, 0, 599, cmpfn);
  int bad = 0;
  for (int i = 1; i < 600; i++)
    bad += arr[i - 1] > arr[i];
  printf("sort %d %d %d\n", bad, arr[0], arr[599]);
  uint64_t x = 1, acc = 0;
  for (int i = 0; i < 200; i++)
  {
    x = mix64(x + i);
    acc += x / (i + 3) + x % 1000003;
    acc = (acc << 7) | (acc >> 57);
    acc -= (int64_t)x >> (i & 63);
    acc ^= (uint64_t)((int64_t)x / -(i + 1));
  }
  printf("u64 %016llx\n", acc);
  struct bits b = {1, 2, 0, -3, 4};
  int s = 0;
  for (int i = 0; i < 100; i++)
  {
    b.a += i;
    b.b ^= b.a * 3;
    b.c = b.b >> 2;
    b.d -= i * 7;
    b.e += b.d;
    s += b.a + b.b + b.c + b.d + b.e;
  }
  printf("bits %d\n", s);
  for (int i = -2; i < 14; i++)
    s = s * 3 + sw(i);
  printf("switch %d ack %d\n", s, ack(2, 6));
  int d = 0;
  for (int i = 1; i < 300; i++)
  {
    int a = R(), c = (int)R() >> (i & 15);
    if (c)
      d += a / c, d ^= a % c;
    unsigned ua = a, uc = c | 1;
    d += ua / uc;
    d ^= ua % uc;
    d += (short)a * (signed char)c;
    d = rotl(d, i & 31);
  }
  printf("div %d\n", d);
  for (int i = 0; i < 64; i++)
  {
    uint32_t v = R();
    s += __builtin_clz(v | 1) + __builtin_bswap32(v) + (int8_t)v + (int16_t)(v >> 3);
    v = (v & 0x0FF0) | (s & 0xF00F);
    s ^= v;
  }
  printf("misc %d\n", s);
  return s ^ d;
}
