// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Every load and store with an address from two registers, in every way that the two can be given:
// one of them is r0, or is the number 0 (which r0 stands for in the first place, but not in the
// second), or has a value that's known when the code is compiled. The compiler that games are made
// with likes to have an array's address in r0, and an index that begins with 0 in the first place.
// Then the stores that also change the register with the address, when what they store is a copy of
// that address: they have to store what it was before.
#include "rt.h"

// The array starts after 32 bytes, and its address is right before it.
#define ARRAY (indexed_data + 8)
uint32_t indexed_data[8 + 64] __attribute__((aligned(32)));
static uint32_t results[128] __attribute__((aligned(8)));

// r9 is the array's address and r10 an offset into it, 24. WAY(SETUP, A, B) is an access at A + B.
#define SET_ARRAY(r) "lis " r ",indexed_data+32@ha\n addi " r "," r ",indexed_data+32@l\n "
// clang-format off
#define WAYS(WAY)                                                                                  \
  /* The number 0. */                                                                              \
  WAY("mr 0,9\n ", "0", "0")                                                                       \
  WAY("mr 11,9\n ", "0", "11")                                                                     \
  /* A register that is 0. */                                                                      \
  WAY("li 12,0\n mr 0,9\n ", "12", "0")                                                            \
  WAY("li 12,0\n mr 11,9\n ", "12", "11")                                                          \
  WAY("li 0,0\n ", "9", "0")                                                                       \
  WAY("li 11,0\n ", "9", "11")                                                                     \
  /* One that's another number. */                                                                 \
  WAY("li 12,24\n mr 0,9\n ", "12", "0")                                                           \
  WAY("li 12,24\n mr 11,9\n ", "12", "11")                                                         \
  WAY("li 0,24\n ", "9", "0")                                                                      \
  WAY("li 11,24\n ", "9", "11")                                                                    \
  /* Nothing is known. */                                                                          \
  WAY("mr 0,9\n ", "10", "0")                                                                      \
  WAY("mr 0,10\n ", "9", "0")                                                                      \
  WAY("", "9", "10")                                                                               \
  WAY("", "10", "9")                                                                               \
  /* Only the array's address. */                                                                  \
  WAY(SET_ARRAY("12") "mr 0,10\n ", "12", "0")                                                     \
  WAY(SET_ARRAY("12"), "12", "10")                                                                 \
  WAY(SET_ARRAY("11") "mr 0,11\n ", "10", "0")                                                     \
  WAY(SET_ARRAY("11"), "10", "11")                                                                 \
  /* Everything is. */                                                                             \
  WAY(SET_ARRAY("12") "li 0,24\n ", "12", "0")                                                     \
  WAY(SET_ARRAY("12") "li 11,0\n ", "12", "11")                                                    \
  WAY(SET_ARRAY("12") "mr 0,12\n li 12,0\n ", "12", "0")                                           \
  WAY(SET_ARRAY("11") "mr 0,11\n ", "0", "0")                                                      \
  /* Several through the same registers, whose values change in between. */                        \
  WAY("li 12,0\n mr 0,9\n ", "12", "0")                                                            \
  WAY("addi 12,12,8\n ", "12", "0")                                                                \
  WAY("add 0,0,10\n ", "12", "0")                                                                  \
  WAY("li 12,0\n ", "12", "0")                                                                     \
  WAY("mr 0,10\n ", "9", "0")                                                                      \
  WAY("li 0,0\n ", "9", "0")                                                                       \
  WAY("lwz 0,-4(9)\n li 12,0\n ", "12", "0")                                                       \
  WAY("li 12,0\n ", "12", "0")                                                                     \
  WAY("li 0,24\n ", "9", "0")                                                                      \
  WAY("lwz 0,-4(9)\n ", "0", "0")

// A load's result goes to the next place in `results`, and a store gets a new value each time.
#define LOADED "\n stwu 5,4(8)\n "
#define LOADED_FLOAT "\n stfdu 1,8(8)\n "
#define STORED "\n addi 5,5,0x1235\n fadd 1,1,2\n "
#define LWZX(SETUP, A, B) SETUP "lwzx 5," A "," B LOADED
#define LBZX(SETUP, A, B) SETUP "lbzx 5," A "," B LOADED
#define LHZX(SETUP, A, B) SETUP "lhzx 5," A "," B LOADED
#define LHAX(SETUP, A, B) SETUP "lhax 5," A "," B LOADED
#define LWBRX(SETUP, A, B) SETUP "lwbrx 5," A "," B LOADED
#define LHBRX(SETUP, A, B) SETUP "lhbrx 5," A "," B LOADED
#define LWARX(SETUP, A, B) SETUP "lwarx 5," A "," B LOADED
#define LFSX(SETUP, A, B) SETUP "lfsx 1," A "," B LOADED_FLOAT
#define LFDX(SETUP, A, B) SETUP "lfdx 1," A "," B LOADED_FLOAT
#define STWX(SETUP, A, B) SETUP "stwx 5," A "," B STORED
#define STBX(SETUP, A, B) SETUP "stbx 5," A "," B STORED
#define STHX(SETUP, A, B) SETUP "sthx 5," A "," B STORED
#define STWBRX(SETUP, A, B) SETUP "stwbrx 5," A "," B STORED
#define STHBRX(SETUP, A, B) SETUP "sthbrx 5," A "," B STORED
#define STWCX(SETUP, A, B) SETUP "lwarx 6," A "," B "\n stwcx. 5," A "," B STORED
#define STFSX(SETUP, A, B) SETUP "stfsx 1," A "," B STORED
#define STFDX(SETUP, A, B) SETUP "stfdx 1," A "," B STORED
#define STFIWX(SETUP, A, B) SETUP "stfiwx 1," A "," B STORED
#define DCBZ(SETUP, A, B) SETUP "dcbz " A "," B STORED
// (Not every assembler knows these: psq_lx and psq_stx.)
#define PSQ_LX(SETUP, A, B) SETUP ".long 0x1020000C+(" A "<<16)+(" B "<<11)" LOADED_FLOAT
#define PSQ_STX(SETUP, A, B) SETUP ".long 0x1020000E+(" A "<<16)+(" B "<<11)" STORED
// clang-format on

#define TEST(NAME, WAY)                                                                            \
  __attribute__((noinline)) static void NAME(void)                                                 \
  {                                                                                                \
    static const double numbers[2] = {-1.5, 0.375};                                                \
    register uint32_t* out __asm__("r8") = results;                                                \
    register uint32_t value __asm__("r5") = 0x81828384;                                            \
    register uint32_t* array __asm__("r9") = ARRAY;                                                \
    register uint32_t offset __asm__("r10") = 24;                                                  \
    __asm__ volatile("lfd 1,0(%4)\n lfd 2,8(%4)\n " WAYS(WAY)                                      \
                     : "+r"(out), "+r"(value), "+r"(array), "+r"(offset)                           \
                     : "b"(numbers)                                                                \
                     : "r0", "r6", "r11", "r12", "fr1", "fr2", "cr0", "memory");                   \
  }

TEST(LoadWord, LWZX)
TEST(LoadByte, LBZX)
TEST(LoadHalf, LHZX)
TEST(LoadSignedHalf, LHAX)
TEST(LoadReversedWord, LWBRX)
TEST(LoadReversedHalf, LHBRX)
TEST(LoadReserved, LWARX)
TEST(LoadSingle, LFSX)
TEST(LoadDouble, LFDX)
TEST(LoadPair, PSQ_LX)
TEST(StoreWord, STWX)
TEST(StoreByte, STBX)
TEST(StoreHalf, STHX)
TEST(StoreReversedWord, STWBRX)
TEST(StoreReversedHalf, STHBRX)
TEST(StoreConditional, STWCX)
TEST(StoreSingle, STFSX)
TEST(StoreDouble, STFDX)
TEST(StoreInteger, STFIWX)
TEST(StorePair, PSQ_STX)
TEST(ClearLine, DCBZ)

// Each stores a copy of the address r11, at r11 + 16, which is then in r11.
// clang-format off
#define COPIES(STORE, STORE_INDEXED)                                                               \
  /* The copy isn't needed afterwards. */                                                          \
  "mr 11,9\n"                                                                                      \
  "mr 0,11\n " STORE " 0,16(11)\n li 0,0\n"                                                        \
  "mr 0,11\n " STORE_INDEXED " 0,11,12\n li 0,0\n"                                                 \
  "addi 0,11,1\n " STORE_INDEXED " 0,11,12\n li 0,0\n"                                             \
  /* It is. */                                                                                     \
  "mr 7,11\n " STORE " 7,16(11)\n stwu 7,4(8)\n"                                                   \
  "mr 7,11\n " STORE_INDEXED " 7,11,12\n stwu 7,4(8)\n"                                            \
  /* The address is the copy. */                                                                   \
  "mr 7,11\n mr 11,7\n " STORE_INDEXED " 7,11,12\n li 7,0\n"                                       \
  "mr 7,11\n mr 11,7\n " STORE " 7,16(11)\n li 7,0\n"                                              \
  /* The address itself, and the offset's copy. */                                                 \
  STORE " 11,16(11)\n " STORE_INDEXED " 11,11,12\n"                                                \
  "mr 7,12\n " STORE_INDEXED " 7,11,12\n li 7,0\n"                                                 \
  "mr 7,12\n " STORE_INDEXED " 7,11,7\n li 7,0\n"                                                  \
  "stwu 11,4(8)\n"
// clang-format on

#define COPIES_TEST(NAME, STORE)                                                                   \
  __attribute__((noinline)) static void NAME(void)                                                 \
  {                                                                                                \
    register uint32_t* out __asm__("r8") = results;                                                \
    register uint32_t* array __asm__("r9") = ARRAY;                                                \
    register uint32_t offset __asm__("r12") = 16;                                                  \
    __asm__ volatile(COPIES(STORE, STORE "x")                                                      \
                     : "+r"(out)                                                                   \
                     : "r"(array), "r"(offset)                                                     \
                     : "r0", "r7", "r11", "memory");                                               \
  }

COPIES_TEST(StoreCopiesOfAddress, "stwu")
COPIES_TEST(StoreHalvesOfAddress, "sthu")
COPIES_TEST(StoreBytesOfAddress, "stbu")

// Links elements of 16 bytes, two in each round. This is how that compiler does it.
__attribute__((noinline)) static uint32_t* Link(uint32_t* elements, uint32_t rounds, uint32_t size)
{
  uint32_t* head = 0;
  uint32_t* const place = (uint32_t*)&head;
  __asm__ volatile("mtctr %1\n"
                   "1: lwz 0,0(%3)\n stw 0,0(%0)\n mr 0,%0\n stw %0,0(%3)\n"
                   " stwux 0,%0,%2\n stw %0,0(%3)\n add %0,%0,%2\n bdnz+ 1b\n"
                   : "+b"(elements)
                   : "r"(rounds), "r"(size), "b"(place)
                   : "r0", "ctr", "memory");
  return head;
}

typedef struct
{
  uint32_t first;
  uint32_t* elements;
} Array;

// The loop that games have: it reads the array's address each time, into r0.
__attribute__((noinline)) static uint32_t Loop(const Array* array, uint32_t count)
{
  uint32_t sum = 0, index, offset, element;
  __asm__ volatile("li %1,0\n li %2,0\n"
                   "1: lwz 0,4(%4)\n lwzx %3,%2,0\n add %0,%0,%3\n rotlwi %0,%0,5\n stwx %0,%2,0\n"
                   " addi %1,%1,1\n addi %2,%2,8\n cmplw %1,%5\n blt+ 1b\n"
                   : "+r"(sum), "=&r"(index), "=&b"(offset), "=&r"(element)
                   : "b"(array), "r"(count)
                   : "r0", "cr0", "memory");
  return sum;
}

static uint32_t Hash(uint32_t s, const uint32_t* words, uint32_t count)
{
  for (uint32_t i = 0; i < count; ++i)
    s = s * 33 + words[i];
  return s;
}

int main(void)
{
  static void (*const tests[])(void) = {StoreCopiesOfAddress,
                                        StoreHalvesOfAddress,
                                        StoreBytesOfAddress,
                                        LoadWord,
                                        LoadByte,
                                        LoadHalf,
                                        LoadSignedHalf,
                                        LoadReversedWord,
                                        LoadReversedHalf,
                                        LoadReserved,
                                        LoadSingle,
                                        LoadDouble,
                                        LoadPair,
                                        StoreWord,
                                        StoreByte,
                                        StoreHalf,
                                        StoreReversedWord,
                                        StoreReversedHalf,
                                        StoreConditional,
                                        StoreSingle,
                                        StoreDouble,
                                        StoreInteger,
                                        StorePair,
                                        ClearLine};
  uint32_t s = 0;
  for (uint32_t round = 0; round < 24; ++round)
  {
    for (uint32_t t = 0; t < sizeof tests / sizeof *tests; ++t)
    {
      for (uint32_t i = 0; i < 64; ++i)
        ARRAY[i] = 0x3F800000 + (i * 0x00123457 ^ round << 13 ^ t << 9);
      ARRAY[-1] = (uint32_t)ARRAY;
      memset(results, 0, sizeof results);
      tests[t]();
      s = Hash(Hash(s, ARRAY, 16), results, 64);
      if (round == 0 || round == 23)
        printf("%d %08x\n", (int)t, s);
    }
    const Array array = {round, ARRAY};
    s = s * 33 + Loop(&array, 1 + round % 30);
    uint32_t elements = 0;
    for (const uint32_t* e = Link(ARRAY, 1 + round % 8, 16); e && elements < 100; ++elements)
      e = (const uint32_t*)e[0];
    if (elements != 2 * (1 + round % 8))
      printf("round %d: the list has %d elements\n", (int)round, (int)elements);
    s = Hash(s, ARRAY, 64);
  }
  printf("loops %08x\n", s);
  return 0;
}
