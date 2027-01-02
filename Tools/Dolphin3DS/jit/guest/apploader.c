// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What a disc has in front of its game: this tells the console which parts of the disc go where, and
// takes care of the caches. make-disc.py puts it on a disc.

typedef unsigned int u32;
typedef unsigned char u8;
typedef void (*Report)(const char* format, ...);

#define LINE_SIZE 32
#define DOL_OFFSET (*(volatile u32*)0x80000420)
#define NUM_SECTIONS 18

typedef struct
{
  u32 offsets[NUM_SECTIONS];
  u32 addresses[NUM_SECTIONS];
  u32 sizes[NUM_SECTIONS];
  u32 bss_address;
  u32 bss_size;
  u32 entry;
  u32 padding[7];
} DolHeader;

static DolHeader s_dol __attribute__((aligned(32)));
static u32 s_disc_header[8] __attribute__((aligned(32)));
static u32 s_step;
static u32 s_last_address;
static u32 s_last_size;

#define FOR_EACH_LINE(INSTRUCTION, address, size)                                                  \
  for (u32 line = (address) & ~(LINE_SIZE - 1); line < (address) + (size); line += LINE_SIZE)      \
  __asm__ volatile(INSTRUCTION " 0, %0" : : "r"(line) : "memory")

static void Init(Report report)
{
  report("A disc made for a test\n");
  s_step = 0;
  s_last_size = 0;
}

static int Ask(void* address, u32 size, u32 offset, u32** to, u32* length, u32* from)
{
  FOR_EACH_LINE("dcbi", (u32)address, size);
  __asm__ volatile("sync");
  *to = address;
  *length = size;
  *from = offset;
  s_last_address = (u32)address;
  s_last_size = size;
  return 1;
}

static int Main(u32** to, u32* length, u32* from)
{
  FOR_EACH_LINE("dcbst", s_last_address, s_last_size);
  __asm__ volatile("sync");
  FOR_EACH_LINE("icbi", s_last_address, s_last_size);
  __asm__ volatile("sync; isync");

  const u32 step = s_step++;
  if (step == 0)
    return Ask(s_disc_header, sizeof(s_disc_header), 0x420, to, length, from);
  if (step == 1)
    return Ask(&s_dol, sizeof(s_dol), s_disc_header[0], to, length, from);
  for (u32 i = step - 2; i < NUM_SECTIONS; ++i)
  {
    s_step = i + 3;
    if (s_dol.sizes[i] != 0)
    {
      return Ask((void*)s_dol.addresses[i], s_dol.sizes[i], s_disc_header[0] + s_dol.offsets[i],
                 to, length, from);
    }
  }
  s_step = NUM_SECTIONS + 3;
  for (u32 i = 0; i < s_dol.bss_size; i += 4)
    *(volatile u32*)(s_dol.bss_address + i) = 0;
  s_dol.bss_size = 0;
  return 0;
}

static u32 Close(void)
{
  return s_dol.entry;
}

__attribute__((section(".init"))) void _start(u32* init, u32* main, u32* close)
{
  *init = (u32)Init;
  *main = (u32)Main;
  *close = (u32)Close;
}
