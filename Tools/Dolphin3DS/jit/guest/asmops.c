// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Instructions compilers rarely emit but games use: carries, overflow, CR logic, byte-reversed,
// update forms, string and multiple, cache ops, atomics, paired singles, quantized loads.
#include "rt.h"
static uint32_t data[256] __attribute__((aligned(32)));
static uint32_t seed = 5;
static uint32_t R(void)
{
  seed ^= seed << 13;
  seed ^= seed >> 17;
  return seed ^= seed << 5;
}
#define PSQ_L(d, off, ra, w, i)                                                                    \
  ".long " #d "*0x200000+" #ra "*0x10000+" #w "*0x8000+" #i "*0x1000+" #off "+0xE0000000\n"
int main(void)
{
  uint32_t s = 0;
  for (int i = 0; i < 256; i++)
    data[i] = R();
  for (int i = 0; i < 100; i++)
  {
    uint32_t a = R(), b = R(), c = R(), d = R(), x, y, z, cr;
    __asm__ volatile(
        "addc %0,%4,%5\n adde %1,%6,%7\n addze %2,%0\n subfc %0,%2,%5\n subfe %1,%1,%6\n addme "
        "%2,%2\n subfze %0,%0\n subfme %1,%1\n subfic %2,%2,77\n mfxer %3\n"
        : "=&r"(x), "=&r"(y), "=&r"(z), "=&r"(cr)
        : "r"(a), "r"(b), "r"(c), "r"(d)
        : "xer");
    s = s * 31 + x + y * 3 + z * 5 + cr;
    __asm__ volatile("addo. %0,%4,%5\n mfcr %3\n subfo. %1,%4,%5\n mullwo. %2,%4,%6\n nego %0,%0\n "
                     ".long 0x7D800400\n mfcr %1\n divwo. %2,%4,%7\n divwuo %0,%4,%7\n"
                     : "=&r"(x), "=&r"(y), "=&r"(z), "=&r"(cr)
                     : "r"(a), "r"(b), "r"(c), "r"(d | 1)
                     : "xer", "cr0", "cr3");
    s = s * 31 + x + y * 3 + z * 5 + cr;
    __asm__ volatile(
        "cmpw 0,%4,%5\n cmplw 1,%4,%5\n cmpwi 5,%6,100\n cmplwi 6,%7,0x8000\n crand 0,1,5\n cror "
        "2,20,26\n crxor 9,4,21\n crnand 10,6,24\n crnor 11,22,1\n creqv 12,5,5\n crandc 13,25,2\n "
        "crorc 14,9,10\n mcrf 7,3\n mfcr %0\n mtcrf 0x5a,%4\n mfcr %1\n"
        : "=&r"(x), "=&r"(y), "=&r"(z), "=&r"(cr)
        : "r"(a), "r"(b), "r"(c), "r"(d)
        : "cr0", "cr1", "cr2", "cr3", "cr4", "cr5", "cr6", "cr7");
    s = s * 31 + x + y * 3;
    __asm__ volatile(
        "slw %0,%4,%5\n srw %1,%4,%5\n sraw. %2,%4,%6\n srawi %3,%4,9\n adde %0,%0,%1\n xor "
        "%1,%1,%2\n add %3,%3,%1\n cntlzw %2,%7\n nand %1,%4,%5\n orc %0,%0,%1\n eqv %1,%0,%4\n "
        "nor %2,%2,%1\n rlwnm %3,%3,%5,5,20\n rlwimi %3,%4,7,12,23\n extsb. %0,%0\n"
        : "=&r"(x), "=&r"(y), "=&r"(z), "=&r"(cr)
        : "r"(a), "r"(b), "r"(c), "r"(d)
        : "xer", "cr0");
    s = s * 31 + x + y * 3 + z * 5 + cr;
    __asm__ volatile("mulhw %0,%4,%5\n mulhwu %1,%4,%5\n mulhw. %2,%6,%7\n mfcr %3\n"
                     : "=&r"(x), "=&r"(y), "=&r"(z), "=&r"(cr)
                     : "r"(a), "r"(b), "r"(c), "r"(d)
                     : "cr0");
    s = s * 31 + x + y * 3 + z * 5 + (cr >> 28);
  }
  uint32_t* p = data;
  for (int i = 0; i < 40; i++)
  {
    uint32_t x, y, z;
    uint32_t* q = p + i * 4;
    uint32_t off = 8;
    __asm__ volatile(
        "lwbrx %0,0,%3\n lhbrx %1,%3,%4\n stwbrx %1,%3,%4\n sthbrx %0,0,%3\n lwzu %2,12(%3)\n lhau "
        "%0,2(%3)\n lbzux %1,%3,%4\n stwux %0,%3,%4\n sthu %1,6(%3)\n stbu %0,-3(%3)\n"
        : "=&r"(x), "=&r"(y), "=&r"(z), "+b"(q), "+r"(off)::"memory");
    s = s * 31 + x + y * 3 + z * 5 + (q - p);
  }
  for (int i = 0; i < 20; i++)
  {
    uint32_t *q = data + 32 + i * 8, t, old;
    __asm__ volatile(
        "dcbt 0,%0\n dcbf 0,%0\n dcbst 0,%0\n sync\n eieio\n icbi 0,%0\n isync\n" ::"r"(q));
    if (i % 3 == 0)
      __asm__ volatile("dcbz 0,%0" ::"r"(q) : "memory");
    __asm__ volatile("1: lwarx %0,0,%2\n addi %1,%0,3\n stwcx. %1,0,%2\n bne- 1b\n"
                     : "=&r"(old), "=&r"(t)
                     : "r"(q)
                     : "cr0", "memory");
    s += old + t;
  }
  __asm__ volatile("stmw 20,0(%0)\n stw 30,60(%0)\n lwz 24,8(%0)\n stswi 24,%1,13\n lswi 26,%1,9\n "
                   "add 26,26,27\n add %2,%2,26\n add %2,%2,28\n" ::"b"(data + 200),
                   "b"(data + 220), "r"(s)
                   : "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "memory");
  for (int i = 0; i < 256; i++)
    s = s * 33 + data[i];
  printf("asm %08x\n", s);
  // paired singles
  static float in[16]
      __attribute__((aligned(32))) = {1.5f, -2.25f, 3.0f, 0.125f, 10.f, -7.f, 0.5f, 100.f,
                                      2.f,  4.f,    8.f,  16.f,   -1.f, -3.f, 5.f,  7.f};
  static float o[16];
  static int16_t q16[16];
  static uint8_t q8[16];
  uint32_t g;
  __asm__ volatile("lis %0,0x0807\n ori %0,%0,0x0807\n mtspr 914,%0\n lis %0,0x0404\n ori "
                   "%0,%0,0x0404\n mtspr 915,%0\n li %0,0\n mtspr 912,%0\n"
                   : "=&r"(g));
  register float* rin __asm__("r3") = in;
  register float* rout __asm__("r4") = o;
  register int16_t* r16 __asm__("r5") = q16;
  register uint8_t* r8 __asm__("r6") = q8;
  for (int k = 0; k < 10; k++)
  {
    rin = in;
    rout = o;
    r16 = q16;
    r8 = q8;
    __asm__ volatile(
        ".long 0xE0030000\n .long 0xE0230008\n .long 0xE0430010\n .long 0xE0630018\n"  // psq_l
                                                                                       // f0..f3
        ".long 0x10800828+0x2\n"     // ps_add f4,f0,f1
        ".long 0x10A000B2\n"         // ps_mul f5,f0,f2
        ".long 0x10C1187A+0\n"       // ps_madd f6,f1,f1,f3
        ".long 0x10E22C20\n"         // ps_merge00 f7,f2,f5
        ".long 0x11022C60\n"         // ps_merge01 f8,f2,f5
        ".long 0x11222CA0\n"         // ps_merge10 f9,f2,f5
        ".long 0x11422CE0\n"         // ps_merge11 f10,f2,f5
        ".long 0x11604050\n"         // ps_neg f11,f8
        ".long 0x11800094+0x1000\n"  // ps_sum0-ish
        ".long 0xF0840000\n .long 0xF0A40008\n .long 0xF0C40010\n .long 0xF0E40018\n .long "
        "0xF1040020\n .long 0xF1240028\n .long 0xF1440030\n"                           // psq_st
        ".long 0xF0052000\n .long 0xF0252004\n .long 0xF0463000\n .long 0xF0663002\n"  // quantized
                                                                                       // stores
                                                                                       // gqr2/gqr3
        ".long 0xE1A52000\n .long 0xE1C63000\n .long 0xF1A40038\n"  // quantized loads
        : "+r"(rin), "+r"(rout), "+r"(r16), "+r"(r8)::"fr0", "fr1", "fr2", "fr3", "fr4", "fr5",
          "fr6", "fr7", "fr8", "fr9", "fr10", "fr11", "fr12", "fr13", "fr14", "memory");
    for (int i = 0; i < 16; i++)
      in[i] = in[i] * 0.75f + o[i] * 0.01f;
  }
  uint32_t* oi = (uint32_t*)o;
  for (int i = 0; i < 16; i++)
    s = s * 33 + oi[i] + q16[i] + q8[i];
  printf("ps %08x %f %f %f\n", s, o[0], o[5], in[3]);
  return s;
}
