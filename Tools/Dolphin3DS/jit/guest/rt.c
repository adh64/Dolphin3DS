// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Tiny C runtime for the test programs.
#include "rt.h"
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#define OUT_LEN (*(volatile uint32_t*)0x80002FFC)
#define OUT_BUF ((volatile char*)0x80003000)
int putchar(int c)
{
  uint32_t n = OUT_LEN;
  if (n < 0xC000)
  {
    OUT_BUF[n] = c;
    OUT_LEN = n + 1;
  }
  return c;
}
int puts(const char* s)
{
  while (*s)
    putchar(*s++);
  putchar('\n');
  return 0;
}
void* memcpy(void* d, const void* s, size_t n)
{
  char* a = d;
  const char* b = s;
  while (n--)
    *a++ = *b++;
  return d;
}
void* memmove(void* d, const void* s, size_t n)
{
  char* a = d;
  const char* b = s;
  if (a < b)
    while (n--)
      *a++ = *b++;
  else
  {
    a += n;
    b += n;
    while (n--)
      *--a = *--b;
  }
  return d;
}
void* memset(void* d, int c, size_t n)
{
  char* a = d;
  while (n--)
    *a++ = c;
  return d;
}
int memcmp(const void* x, const void* y, size_t n)
{
  const unsigned char *a = x, *b = y;
  for (; n--; a++, b++)
    if (*a != *b)
      return *a - *b;
  return 0;
}
size_t strlen(const char* s)
{
  const char* p = s;
  while (*p)
    p++;
  return p - s;
}
int strcmp(const char* a, const char* b)
{
  while (*a && *a == *b)
    a++, b++;
  return *(unsigned char*)a - *(unsigned char*)b;
}
char* strcpy(char* d, const char* s)
{
  char* r = d;
  while ((*d++ = *s++))
    ;
  return r;
}
static void num(unsigned long long v, unsigned base, int width, int zero, int neg)
{
  char b[32];
  int n = 0;
  do
  {
    b[n++] = "0123456789abcdef"[v % base];
    v /= base;
  } while (v);
  if (neg)
    b[n++] = '-';
  while (n < width)
    b[n++] = zero ? '0' : ' ';
  while (n--)
    putchar(b[n]);
}
int printf(const char* f, ...)
{
  va_list ap;
  va_start(ap, f);
  for (; *f; f++)
  {
    if (*f != '%')
    {
      putchar(*f);
      continue;
    }
    int zero = 0, width = 0, l = 0;
    f++;
    if (*f == '0')
      zero = 1, f++;
    while (*f >= '0' && *f <= '9')
      width = width * 10 + *f++ - '0';
    while (*f == 'l')
      l++, f++;
    switch (*f)
    {
    case 'd':
    case 'i':
    {
      long long v = l > 1 ? va_arg(ap, long long) : va_arg(ap, int);
      num(v < 0 ? -(unsigned long long)v : v, 10, width, zero, v < 0);
      break;
    }
    case 'u':
      num(l > 1 ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned), 10, width, zero, 0);
      break;
    case 'X':
    case 'x':
      num(l > 1 ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned), 16, width, zero, 0);
      break;
    case 'c':
      putchar(va_arg(ap, int));
      break;
    case 's':
    {
      const char* s = va_arg(ap, const char*);
      int n = strlen(s);
      while (n++ < width)
        putchar(' ');
      while (*s)
        putchar(*s++);
      break;
    }
    case 'f':
    case 'g':
    {
      double v = va_arg(ap, double);
      if (v < 0)
        putchar('-'), v = -v;
      if (v > 4e18)
      {
        putchar('B');
        break;
      }
      unsigned long long i = v;
      num(i, 10, 0, 0, 0);
      putchar('.');
      num((unsigned long long)((v - i) * 1000000), 10, 6, 1, 0);
      break;
    }
    case '%':
      putchar('%');
      break;
    default:
      putchar('?');
    }
  }
  va_end(ap);
  return 0;
}
