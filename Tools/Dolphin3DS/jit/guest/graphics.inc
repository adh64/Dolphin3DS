// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A graphics library that works like Nintendo's, for the small games that test what can be left out
// while a frame isn't shown (Source/Core/Core/PowerPC/DrawCode).
#define NOINLINE __attribute__((noinline))

typedef union
{
  volatile u8 u8;
  volatile u16 u16;
  volatile s16 s16;
  volatile u32 u32;
  volatile float f32;
} GatherPipe;
#define PIPE (*(GatherPipe*)0xCC008000)

typedef struct
{
  float m[3][4];
} Matrix;

// Nintendo's library moves matrices in pairs of floats, also to the GPU. Not every assembler knows
// the instructions (56: psq_l, 60: psq_st).
#define PAIR(opcode, fpr, offset, base)                                                            \
  ".long " #opcode " << 26 | " #fpr " << 21 | " #base " << 16 | (" #offset ")\n"
#define MOVE_MATRIX(from, to, step)                                                                \
  do                                                                                               \
  {                                                                                                \
    register const Matrix* from_register __asm__("r3") = (from);                                   \
    register volatile void* to_register __asm__("r4") = (to);                                      \
    __asm__ volatile(PAIR(56, 0, 0, 3) PAIR(56, 1, 8, 3) PAIR(56, 2, 16, 3) PAIR(56, 3, 24, 3)     \
                         PAIR(56, 4, 32, 3) PAIR(56, 5, 40, 3) PAIR(60, 0, 0, 4)                   \
                             PAIR(60, 1, step, 4) PAIR(60, 2, 2 * step, 4)                         \
                                 PAIR(60, 3, 3 * step, 4) PAIR(60, 4, 4 * step, 4)                 \
                                     PAIR(60, 5, 5 * step, 4)                                      \
                     :                                                                             \
                     : "r"(from_register), "r"(to_register)                                        \
                     : "memory", "fr0", "fr1", "fr2", "fr3", "fr4", "fr5");                        \
  } while (0)

// What the library has set the GPU to, or is about to. The distances are like in the real one.
typedef struct
{
  u32 vcd_lo, vcd_hi, vat_a[8], vat_b[8], vat_c[8];
  u32 colors[4];
  u32 blend;
  u32 unused_1[92];
  u32 copy;  // the command that shows a picture
  u32 copy_address;
  u32 unused_2[258];
  u32 dirty;  // 1 << format, or 0x100 for the attributes
} GraphicsState;
_Static_assert(sizeof(GraphicsState) == 0x600, "");
static GraphicsState graphics_state;
#ifdef NO_STATE_POINTER
#define state (&graphics_state)
#else
static GraphicsState* volatile state;
#endif

enum Format
{
  COLORED,   // floating-point positions and a color
  TEXTURED,  // 16-bit positions and texture coordinates
};
enum Primitive
{
  QUADS = 0x80,
  TRIANGLES = 0x90,
  STRIP = 0x98,
};

static inline void SendBP(u32 value)
{
  PIPE.u8 = 0x61;
  PIPE.u32 = value;
}
static inline void SendCP(u32 address, u32 value)
{
  PIPE.u8 = 0x08;
  PIPE.u8 = address;
  PIPE.u32 = value;
}
static inline void SendVector(float x, float y, float z)
{
  PIPE.f32 = x;
  PIPE.f32 = y;
  PIPE.f32 = z;
}
static inline void SendShorts(s32 x, s32 y, s32 z)
{
  PIPE.s16 = x;
  PIPE.s16 = y;
  PIPE.s16 = z;
}

NOINLINE void SetAttributes(u32 lo, u32 hi)
{
  state->vcd_lo = lo;
  state->vcd_hi = hi;
  state->dirty |= 0x100;
}
NOINLINE void SetFormat(u32 format, u32 a, u32 b, u32 c)
{
  state->vat_a[format] = a;
  state->vat_b[format] = b;
  state->vat_c[format] = c;
  state->dirty |= 1 << format;
}
NOINLINE void SetColor(u32 index, u32 color)
{
  state->colors[index] = color;
  SendBP(0xE0000000 + (index << 25) + ((color & 0xFF) << 12) + (color >> 24));
  SendBP(0xE1000000 + (index << 25) + ((color >> 16 & 0xFF) << 12) + (color >> 8 & 0xFF));
}
NOINLINE void SetBlend(u32 mode)
{
  if (state->blend == mode)
    return;
  state->blend = mode;
  SendBP(0x41000000 | mode);
}
NOINLINE void LoadMatrix(const Matrix* m, u32 index)
{
  PIPE.u8 = 0x10;
  PIPE.u16 = 11;
  PIPE.u16 = index * 4;
  MOVE_MATRIX(m, &PIPE, 0);
}
NOINLINE void SendFormats(void)
{
  if (state->dirty & 0x100)
  {
    SendCP(0x50, state->vcd_lo);
    SendCP(0x60, state->vcd_hi);
  }
  for (u32 i = 0; i < 8; ++i)
  {
    if (!(state->dirty >> i & 1))
      continue;
    SendCP(0x70 + i, state->vat_a[i]);
    SendCP(0x80 + i, state->vat_b[i]);
    SendCP(0x90 + i, state->vat_c[i]);
  }
  state->dirty = 0;
}
NOINLINE void Begin(enum Primitive primitive, enum Format format, u32 count)
{
  if (state->dirty)
    SendFormats();
  PIPE.u8 = primitive | format;
  PIPE.u16 = count;
}
NOINLINE void CallDisplayList(const void* list, u32 size)
{
  if (state->dirty)
    SendFormats();
  PIPE.u8 = 0x40;
  PIPE.u32 = (u32)list & 0x3FFFFFFF;
  PIPE.u32 = size;
}
NOINLINE void UseFormat(enum Format format)
{
  if (format == COLORED)
  {
    SetAttributes(1 << 9 | 1 << 13, 0);
    SetFormat(COLORED, 1 | 4 << 1 | 1 << 13 | 5 << 14 | 1 << 30, 0x80000000, 0);
  }
  else
  {
    SetAttributes(1 << 9, 1);
    SetFormat(TEXTURED, 1 | 3 << 1 | 8 << 4 | 1 << 21 | 3 << 22 | 8 << 25 | 1 << 30, 0x80000000, 0);
  }
}
// Makes the GPU raise an interrupt when it gets there.
NOINLINE void SendSignal(u32 token)
{
  SendBP(0x48000000 | token);
  SendBP(0x47000000 | token);
}
NOINLINE void ShowPicture(u32 address, u32 clear)
{
  if (clear)
    SendBP(0x4F000000);
  state->copy_address = 0x4B000000 | address >> 5;
  SendBP(state->copy_address);
  state->copy = 0x52000000 | 0x4000 | 3 | clear << 11;
  SendBP(state->copy);
}

// --- Matrices ---

NOINLINE void SetIdentity(Matrix* m)
{
  for (int i = 0; i < 3; ++i)
  {
    for (int j = 0; j < 4; ++j)
      m->m[i][j] = i == j;
  }
}
NOINLINE void Multiply(const Matrix* a, const Matrix* b, Matrix* result)
{
  Matrix r;
  for (int i = 0; i < 3; ++i)
  {
    for (int j = 0; j < 4; ++j)
    {
      r.m[i][j] = a->m[i][0] * b->m[0][j] + a->m[i][1] * b->m[1][j] + a->m[i][2] * b->m[2][j];
      if (j == 3)
        r.m[i][j] += a->m[i][3];
    }
  }
  *result = r;
}

// The matrix stack belongs to the functions that draw.
static Matrix matrix_stack[8];
static Matrix* top_matrix = matrix_stack;
NOINLINE void PushMatrix(void)
{
  MOVE_MATRIX(top_matrix, top_matrix + 1, 8);
  ++top_matrix;
}
NOINLINE void PopMatrix(void)
{
  --top_matrix;
}
NOINLINE void Translate(float x, float y, float z)
{
  Matrix m;
  SetIdentity(&m);
  m.m[0][3] = x;
  m.m[1][3] = y;
  m.m[2][3] = z;
  Multiply(top_matrix, &m, top_matrix);
}
NOINLINE void Scale(float s)
{
  Matrix m;
  SetIdentity(&m);
  m.m[0][0] = m.m[1][1] = m.m[2][2] = s;
  Multiply(top_matrix, &m, top_matrix);
}
