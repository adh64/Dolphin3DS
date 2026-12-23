// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "rt.h"
struct node
{
  struct node *l, *r;
  int key;
  short pri;
  char tag;
  long long sum;
};
static struct node pool[800];
static int used;
static uint32_t seed = 99;
static uint32_t R(void)
{
  return seed = seed * 1664525 + 1013904223;
}
static struct node* rot(struct node* n, int right)
{
  struct node* c;
  if (right)
  {
    c = n->l;
    n->l = c->r;
    c->r = n;
  }
  else
  {
    c = n->r;
    n->r = c->l;
    c->l = n;
  }
  return c;
}
static struct node* ins(struct node* n, int key)
{
  if (!n)
  {
    n = &pool[used++];
    n->key = key;
    n->pri = R();
    n->tag = key;
    n->sum = key;
    return n;
  }
  n->sum += key;
  if (key < n->key)
  {
    n->l = ins(n->l, key);
    if (n->l->pri > n->pri)
      n = rot(n, 1);
  }
  else if (key > n->key)
  {
    n->r = ins(n->r, key);
    if (n->r->pri > n->pri)
      n = rot(n, 0);
  }
  return n;
}
static int walk(struct node* n, int d, int* h)
{
  if (!n)
    return d;
  *h = *h * 31 + n->key + n->tag;
  int a = walk(n->l, d + 1, h), b = walk(n->r, d + 1, h);
  return a > b ? a : b;
}
struct vt;
struct obj
{
  const struct vt* v;
  int a, b;
};
struct vt
{
  int (*f)(struct obj*, int);
  void (*g)(struct obj*);
};
static int f1(struct obj* o, int x)
{
  return o->a * x + o->b;
}
static int f2(struct obj* o, int x)
{
  return (o->a ^ x) - o->b;
}
static int f3(struct obj* o, int x)
{
  return x ? o->v->f(o, 0) + x : o->a;
}
static void g1(struct obj* o)
{
  o->a++;
}
static void g2(struct obj* o)
{
  o->b += o->a;
}
static void g3(struct obj* o)
{
  int t = o->a;
  o->a = o->b;
  o->b = t;
}
static const struct vt V[3] = {{f1, g1}, {f2, g2}, {f3, g3}};
typedef struct
{
  int a[12];
  short b[5];
  char c[7];
  double d;
} big;
static big mk(int x)
{
  big r;
  for (int i = 0; i < 12; i++)
    r.a[i] = x * i;
  for (int i = 0; i < 5; i++)
    r.b[i] = x + i;
  for (int i = 0; i < 7; i++)
    r.c[i] = x ^ i;
  r.d = x * 0.5;
  return r;
}
static int use(big p, big* q)
{
  int s = 0;
  for (int i = 0; i < 12; i++)
    s += p.a[i] - q->a[11 - i];
  for (int i = 0; i < 5; i++)
    s ^= p.b[i] * q->b[i];
  for (int i = 0; i < 7; i++)
    s += p.c[i];
  return s + (int)(p.d + q->d);
}
static int va(int n, ...)
{
  __builtin_va_list ap;
  __builtin_va_start(ap, n);
  int s = 0;
  double d = 0;
  while (n--)
  {
    if (n & 1)
      s += __builtin_va_arg(ap, int);
    else
      d += __builtin_va_arg(ap, double);
  }
  __builtin_va_end(ap);
  return s + (int)d;
}
static long jb[70];
extern int sj(long*);
extern void lj(long*, int);
__asm__(".globl sj\nsj: stw 1,0(3)\n mflr 0\n stw 0,4(3)\n mfcr 0\n stw 0,8(3)\n stmw 13,12(3)\n "
        "li 3,0\n blr\n.globl lj\nlj: lwz 1,0(3)\n lwz 0,4(3)\n mtlr 0\n lwz 0,8(3)\n mtcrf "
        "0x38,0\n lmw 13,12(3)\n mr. 3,4\n bnelr\n li 3,1\n blr\n");
static volatile int depth;
static void deep(int n)
{
  depth++;
  if (n == 0)
    lj(jb, 7);
  deep(n - 1);
  depth += 100;
}
static char text[600];
static int words(const char* s, int* longest)
{
  int n = 0, l = 0, m = 0;
  for (;; s++)
  {
    if ((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z'))
      l++;
    else
    {
      if (l)
        n++;
      if (l > m)
        m = l;
      l = 0;
      if (!*s)
        break;
    }
  }
  *longest = m;
  return n;
}
int main(void)
{
  struct node* root = 0;
  for (int i = 0; i < 700; i++)
    root = ins(root, (int)(R() >> 12));
  int h = 0;
  int d = walk(root, 0, &h);
  printf("tree %d %d %08x %lld\n", used, d, h, root->sum);
  struct obj o[9];
  for (int i = 0; i < 9; i++)
    o[i] = (struct obj){&V[i % 3], i, i * i};
  int s = 0;
  for (int k = 0; k < 40; k++)
    for (int i = 0; i < 9; i++)
    {
      s = s * 5 + o[i].v->f(&o[i], k);
      o[i].v->g(&o[i]);
    }
  printf("virt %08x\n", s);
  big x = mk(5), y = mk(-9);
  for (int i = 0; i < 20; i++)
  {
    s += use(x, &y);
    big t = x;
    x = y;
    y = t;
    y.a[i % 12] += s;
  }
  printf("big %08x\n", s);
  s += va(8, 1.5, 2, 3.5, 4, 5.5, 6, 7.5, 8) +
       va(12, 1.0, 2, 3.0, 4, 5.0, 6, 7.0, 8, 9.0, 10, 11.0, 12);
  printf("va %08x\n", s);
  int r = sj(jb);
  if (r == 0)
    deep(10);
  printf("jmp %d %d\n", r, depth);
  for (int i = 0; i < 599; i++)
  {
    uint32_t v = R() >> 16;
    text[i] = v % 7 ? 'a' + v % 26 : ' ';
  }
  int lg;
  int w = words(text, &lg);
  printf("words %d %d\n", w, lg);
  unsigned char* p = (unsigned char*)text;
  for (int i = 0; i + 8 < 590; i += 7)
  {
    uint32_t v;
    memcpy(&v, p + i, 4);
    v = v * 3 + i;
    memcpy(p + i + 1, &v, 4);
    uint16_t q = *(uint16_t*)(p + i);
    q ^= v;
    *(uint16_t*)(p + i + 3) = q;
    s += (signed char)p[i] + *(short*)(p + i + 1);
  }
  printf("bytes %08x\n", s);
  return s;
}
