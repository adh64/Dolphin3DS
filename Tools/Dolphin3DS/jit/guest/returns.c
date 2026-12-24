// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Functions that return something in a register that no compiler would use for that. At first, they
// get called like any other function, and the JIT leaves out what nobody can expect from them. Then
// the first code runs that does expect it, and the JIT has to compile them again.
#include "rt.h"

typedef uint32_t u32;

enum
{
  // Often enough that it's compiled code, and hot.
  USUAL_CALLS = 200,
};

#define SAVE_LR                                                                                    \
  "  mflr 5\n"                                                                                     \
  "  stwu 1,-16(1)\n"                                                                              \
  "  stw 5,20(1)\n"
#define RETURN                                                                                     \
  "  lwz 5,20(1)\n"                                                                                \
  "  addi 1,1,16\n"                                                                                \
  "  mtlr 5\n"                                                                                     \
  "  blr\n"

// void SetDirectly_NAME(u32 value, float number), and another one just like it: each of them only
// gets its unusual caller once.
// u32 ReadDirectly_NAME(u32 value, float number)
// u32 ReadByPointer_NAME(u32 value, float number, void* function)
#define REGISTER(name, set, read)                                                                  \
  __asm__(".text\n"                                                                                \
          "SetDirectly_" #name ":\n" set "  blr\n"                                                 \
          "SetByPointer_" #name ":\n" set "  blr\n"                                                \
          "ReadDirectly_" #name ":\n" SAVE_LR "  bl SetDirectly_" #name "\n" read RETURN           \
          "ReadByPointer_" #name ":\n" SAVE_LR "  mtctr 4\n  bctrl\n" read RETURN);                \
  void SetDirectly_##name(u32 value, float number);                                                \
  void SetByPointer_##name(u32 value, float number);                                               \
  u32 ReadDirectly_##name(u32 value, float number);                                                \
  u32 ReadByPointer_##name(u32 value, float number, void* function);

#define GPR(n) REGISTER(r##n, "  mulli " #n ",3,7\n  xori " #n "," #n "," #n "\n", "  mr 3," #n "\n")
// (The JIT takes a mfcr for the start of a function that saves everything, and a stfs below the
// stack pointer, too.)
#define CR(n)                                                                                      \
  REGISTER(cr##n, "  cmpwi " #n ",3,700\n",                                                        \
           "  li 3,1\n  blt " #n ",1f\n  li 3,2\n  bgt " #n ",1f\n  li 3,3\n1:\n")
// (The second half of a register is the same as the first one after such an instruction. The
// interrupt handler in crt0.S doesn't keep those of f0, f1 and f13.)
#define FPR(n)                                                                                     \
  REGISTER(f##n, "  fadds " #n ",1,1\n", "  fmr 1," #n "\n  stfs 1,8(1)\n  lwz 3,8(1)\n")
#define SECOND_HALF(n)                                                                             \
  REGISTER(p##n, "  fmuls " #n ",1,1\n",                                                           \
           "  .long 0x102004E0+" #n "*0x10800\n" /* ps_merge11 1,n,n */                            \
           "  stfs 1,8(1)\n  lwz 3,8(1)\n")

#define ALL                                                                                        \
  X(r0) X(r5) X(r6) X(r7) X(r8) X(r9) X(r10) X(r11) X(r12) X(ctr) X(ca) X(cr0) X(cr5) X(cr6)       \
  X(cr7) X(f0) X(f2) X(f3) X(f4) X(f5) X(f6) X(f7) X(f8) X(f9) X(f10) X(f11) X(f12) X(f13) X(p2)   \
  X(p3) X(p6) X(p12)

// clang-format off
GPR(0) GPR(5) GPR(6) GPR(7) GPR(8) GPR(9) GPR(10) GPR(11) GPR(12)
REGISTER(ctr, "  mulli 5,3,3\n  mtctr 5\n", "  mfctr 3\n")
REGISTER(ca, "  addic 3,3,-700\n", "  li 4,5\n  addze 3,4\n")
CR(0) CR(5) CR(6) CR(7)
FPR(0) FPR(2) FPR(3) FPR(4) FPR(5) FPR(6) FPR(7) FPR(8) FPR(9) FPR(10) FPR(11) FPR(12) FPR(13)
SECOND_HALF(2) SECOND_HALF(3) SECOND_HALF(6) SECOND_HALF(12)
// clang-format on

typedef struct
{
  const char* name;
  void (*set_directly)(u32, float);
  void (*set_by_pointer)(u32, float);
  u32 (*read_directly)(u32, float);
  u32 (*read_by_pointer)(u32, float, void*);
} Register;

static const Register registers[] = {
#define X(name)                                                                                    \
  {#name, SetDirectly_##name, SetByPointer_##name, ReadDirectly_##name, ReadByPointer_##name},
    ALL
#undef X
};

enum
{
  NUM_REGISTERS = sizeof(registers) / sizeof(registers[0]),
};

// Has the JIT put its code for this function aside, to use it again if the function hasn't changed.
static void PutAside(void (*function)(u32, float))
{
  __asm__ volatile("dcbst 0,%0\n  sync\n  icbi 0,%0\n  sync\n  isync" : : "r"(function));
}

int main(void)
{
  for (u32 call = 0; call < USUAL_CALLS; ++call)
  {
    for (u32 i = 0; i < NUM_REGISTERS; ++i)
    {
      registers[i].set_directly(call, (float)call);
      registers[i].set_by_pointer(call, (float)call);
    }
  }

  u32 sum = 0;
  for (u32 i = 0; i < NUM_REGISTERS; ++i)
  {
    if (i % 2 != 0)
      PutAside(registers[i].set_directly);
    // (What's in the register from before is another number.)
    const u32 first = registers[i].read_directly(1000 + i, (float)(i + 3));
    const u32 second = registers[i].read_directly(i, (float)(i + 5));
    printf("%s %08x %08x\n", registers[i].name, first, second);
    sum = sum * 31 + first * 3 + second;
  }
  for (u32 i = 0; i < NUM_REGISTERS; ++i)
  {
    void* const function = (void*)registers[i].set_by_pointer;
    if (i % 2 != 0)
      PutAside(registers[i].set_by_pointer);
    const u32 first = registers[i].read_by_pointer(1001 + i, (float)(i + 7), function);
    const u32 second = registers[i].read_by_pointer(i + 1, (float)(i + 9), function);
    printf("%s %08x %08x\n", registers[i].name, first, second);
    sum = sum * 31 + first * 3 + second;
  }
  printf("returns %u\n", sum);
  return sum & 0xFF;
}
