// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "rt.h"
typedef float M[4][4];
static float fr(uint32_t* s)
{
  *s = *s * 1103515245 + 12345;
  return ((int)(*s >> 8) - 0x7FFFFF) * (1.0f / 0x100000);
}
static void mul(M a, M b, M r)
{
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++)
    {
      float t = 0;
      for (int k = 0; k < 4; k++)
        t += a[i][k] * b[k][j];
      r[i][j] = t;
    }
}
static double sine(double x)
{
  while (x > 3.141592653589793)
    x -= 6.283185307179586;
  while (x < -3.141592653589793)
    x += 6.283185307179586;
  double t = x, s = x;
  for (int i = 1; i < 12; i++)
  {
    t = -t * x * x / ((2 * i) * (2 * i + 1));
    s += t;
  }
  return s;
}
static double sq(double x)
{
  double r = x > 1 ? x : 1;
  for (int i = 0; i < 40; i++)
    r = 0.5 * (r + x / r);
  return r;
}
struct body
{
  double x, y, z, vx, vy, vz, m;
};
static struct body B[5];
static void step(double dt)
{
  for (int i = 0; i < 5; i++)
    for (int j = i + 1; j < 5; j++)
    {
      double dx = B[i].x - B[j].x, dy = B[i].y - B[j].y, dz = B[i].z - B[j].z;
      double d2 = dx * dx + dy * dy + dz * dz + 0.01, d = sq(d2), mag = dt / (d2 * d);
      B[i].vx -= dx * B[j].m * mag;
      B[i].vy -= dy * B[j].m * mag;
      B[i].vz -= dz * B[j].m * mag;
      B[j].vx += dx * B[i].m * mag;
      B[j].vy += dy * B[i].m * mag;
      B[j].vz += dz * B[i].m * mag;
    }
  for (int i = 0; i < 5; i++)
  {
    B[i].x += dt * B[i].vx;
    B[i].y += dt * B[i].vy;
    B[i].z += dt * B[i].vz;
  }
}
static float re[64], im[64];
static void fft(int n)
{
  for (int i = 1, j = 0; i < n; i++)
  {
    int bit = n >> 1;
    for (; j & bit; bit >>= 1)
      j ^= bit;
    j ^= bit;
    if (i < j)
    {
      float t = re[i];
      re[i] = re[j];
      re[j] = t;
      t = im[i];
      im[i] = im[j];
      im[j] = t;
    }
  }
  for (int len = 2; len <= n; len <<= 1)
    for (int i = 0; i < n; i += len)
      for (int k = 0; k < len / 2; k++)
      {
        double a = -6.283185307179586 * k / len;
        float c = sine(a + 1.5707963267948966), s = sine(a);
        float ur = re[i + k], ui = im[i + k],
              vr = re[i + k + len / 2] * c - im[i + k + len / 2] * s,
              vi = re[i + k + len / 2] * s + im[i + k + len / 2] * c;
        re[i + k] = ur + vr;
        im[i + k] = ui + vi;
        re[i + k + len / 2] = ur - vr;
        im[i + k + len / 2] = ui - vi;
      }
}
static int clampi(float f)
{
  int i = (int)f;
  return i < -100 ? -100 : i > 100 ? 100 : i;
}
static float fsel(float a, float b, float c)
{
  return a >= 0 ? b : c;
}
int main(void)
{
  uint32_t s = 7;
  M a, b, c;
  for (int i = 0; i < 16; i++)
    a[i / 4][i % 4] = fr(&s) * 0.1f, b[i / 4][i % 4] = fr(&s) * 0.1f;
  for (int i = 0; i < 20; i++)
  {
    mul(a, b, c);
    for (int k = 0; k < 16; k++)
      a[k / 4][k % 4] = c[k / 4][k % 4] * 0.3f + (k == i % 16);
  }
  for (int i = 0; i < 4; i++)
    printf("%f %f %f %f\n", a[i][0], a[i][1], a[i][2], a[i][3]);
  for (int i = 0; i < 5; i++)
    B[i] = (struct body){fr(&s), fr(&s), fr(&s), fr(&s) * 0.1, fr(&s) * 0.1, fr(&s) * 0.1, 1 + i};
  for (int i = 0; i < 30; i++)
    step(0.01);
  for (int i = 0; i < 5; i++)
    printf("%f %f %f\n", B[i].x, B[i].y, B[i].z);
  for (int i = 0; i < 64; i++)
    re[i] = fr(&s), im[i] = 0;
  fft(64);
  double e = 0;
  for (int i = 0; i < 64; i++)
    e += re[i] * re[i] + im[i] * im[i];
  printf("%f\n", e);
  int t = 0;
  for (int i = 0; i < 200; i++)
  {
    float f = fr(&s) * 40;
    t += clampi(f);
    t ^= (int)(f * 3.0);
    if (f < 0.5f && f > -20.f)
      t += 3;
    if (!(f >= 1.0f))
      t--;
    t += (int)fsel(f, f * 2, f * -3);
    float g = f;
    if (g != f)
      t += 999;
  }
  unsigned u = 0;
  for (int i = 0; i < 50; i++)
  {
    double d = (double)(int)(s * i) + (double)(unsigned)(s + i);
    u += (unsigned)(d * 0.25 + 1e6);
    float ff = (float)(int)(s ^ i);
    u ^= (unsigned)(int)(ff * 0.001f);
    s = s * 69069 + 1;
  }
  printf("%d %u\n", t, u);
  return t + u;
}
