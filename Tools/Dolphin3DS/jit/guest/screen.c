// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A small program for a whole GameCube: it sets up the GPU and the video output itself, shows a
// triangle that turns and a texture that changes, and plays a tone. The test that starts the bare
// metal version (elf/boot.cpp) uses it, as that goes through all of Dolphin.
#define NO_STATE_POINTER

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef signed char s8;
typedef short s16;
typedef int s32;

#include "graphics.inc"

#define REG16(offset) (*(volatile u16*)(0xCC000000 + (offset)))
#define REG32(offset) (*(volatile u32*)(0xCC000000 + (offset)))

enum
{
  FIFO = 0x00800000,
  FIFO_SIZE = 0x40000,
  PICTURES = 0x00900000,
  PICTURE_SIZE = 640 * 480 * 2,
  SOUND = 0x00A00000,
  SOUND_SIZE = 0x1000,
  TEXTURE = 0x00A10000,
  TEXTURE_WIDTH = 128,
  TEXTURE_SIZE = TEXTURE_WIDTH * TEXTURE_WIDTH * 2,
  UNCACHED = 0xC0000000
};

u32 frames_shown;

static void SetPair(u32 offset, u32 value)
{
  REG16(offset) = value & 0xFFFF;
  REG16(offset + 2) = value >> 16;
}

static void SendXF(u32 address, u32 value)
{
  PIPE.u8 = 0x10;
  PIPE.u32 = address;
  PIPE.u32 = value;
}

static void StartFifo(void)
{
  REG32(0x300C) = FIFO;
  REG32(0x3010) = FIFO + FIFO_SIZE - 32;
  REG32(0x3014) = FIFO;
  REG16(2) = 0;
  SetPair(0x20, FIFO);
  SetPair(0x24, FIFO + FIFO_SIZE - 32);
  SetPair(0x28, FIFO_SIZE - 0x4000);
  SetPair(0x2C, FIFO_SIZE / 2);
  SetPair(0x30, 0);
  SetPair(0x34, FIFO);
  SetPair(0x38, FIFO);
  REG16(2) = 0x11;  // The GPU reads what the CPU writes.
}

static void SetUpGPU(void)
{
  SendCP(0x30, 0);
  SendXF(0x1018, 0);
  SendXF(0x1005, 0);
  SendXF(0x1008, 1);       // one color
  SendXF(0x1009, 1);
  SendXF(0x100E, 1);       // from the vertices, without light
  SendXF(0x1010, 1);
  SendXF(0x103F, 0);
  PIPE.u8 = 0x10;  // the viewport
  PIPE.u32 = 5 << 16 | 0x101A;
  SendVector(320, -240, 16777215);
  SendVector(662, 582, 16777215);
  PIPE.u8 = 0x10;  // from pixels to the screen
  PIPE.u32 = 6 << 16 | 0x1020;
  SendVector(2.0f / 640, -1, -2.0f / 480);
  SendVector(1, -1, 0);
  PIPE.u32 = 1;
  SendBP(0x00000010);
  SendBP(0x20000000 | 342 << 12 | 342);
  SendBP(0x21000000 | (342 + 639) << 12 | (342 + 479));
  SendBP(0x59000000 | 171 << 10 | 171);
  SendBP(0x40000000);
  SendBP(0x41000018);
  SendBP(0x43000000);
  SendBP(0x28000000);
  SendBP(0xC008FFFA);
  SendBP(0xC108FFD0);
  SendBP(0xF33F0000);
  SendBP(0xF6000004);
  SendBP(0xF700000E);
  SendBP(0x49000000);
  SendBP(0x4A000000 | 479 << 10 | 639);
  SendBP(0x4D000000 | 40);
  SendBP(0x4E000100);
  SendBP(0x4F000000);
  SendBP(0x50004080);
  SendBP(0x51FFFFFF);
}

static void SetUpTexture(void)
{
  SendXF(0x1040, 5 << 7);  // coordinates from the vertices, with matrix 60
  SendCP(0x30, 60 << 6);
  SendXF(0x1018, 60 << 6);
  SendBP(0x30000000 | (TEXTURE_WIDTH - 1));
  SendBP(0x31000000 | (TEXTURE_WIDTH - 1));
  SendBP(0x80000000);
  SendBP(0x84000000);
  SendBP(0x88000000 | 4 << 20 | (TEXTURE_WIDTH - 1) << 10 | (TEXTURE_WIDTH - 1));
  SendBP(0x8C000000 | 3 << 18 | 3 << 15);
  SendBP(0x90000000 | 3 << 18 | 3 << 15 | 0x4000);
  SendBP(0x94000000 | TEXTURE >> 5);
}

// The pixels' colors come from the vertices, or from the texture.
static void UseTexture(u32 on)
{
  UseFormat(on ? TEXTURED : COLORED);
  SendXF(0x1008, on ? 1 << 4 : 1);
  SendXF(0x103F, on);
  SendBP(0x00000010 | on);
  SendBP(0x28000000 | on << 6);
  SendBP(on ? 0xC008FFF8 : 0xC008FFFA);
}

// It's different all over in each picture.
static void DrawTexture(u32 frame)
{
  volatile u32* const texels = (volatile u32*)(UNCACHED | TEXTURE);
  for (u32 i = 0; i < TEXTURE_SIZE / 4; i += 32)
    texels[i] = (frame + i) * 0x01234567;
  SendBP(0x66001000);  // The GPU forgets its textures.
  SendBP(0x66001100);
  UseTexture(1);
  Begin(QUADS, TEXTURED, 4);
  for (int i = 0; i < 4; ++i)
  {
    const s32 right = i == 1 || i == 2, bottom = i >= 2;
    SendShorts(right * 100, bottom * 100, 0);
    PIPE.s16 = right * 256;  // in 256ths
    PIPE.s16 = bottom * 256;
  }
  UseTexture(0);
}

// Waits until the GPU has done all that.
static void Finish(void)
{
  REG16(0x100A) = 8 | 2;
  SendBP(0x45000002);
  for (int i = 0; i < 8; ++i)
    PIPE.u32 = 0;
  while ((REG32(0x3000) & 1 << 10) == 0)
  {
  }
}

static void StartSound(void)
{
  // (Without the cache, memory always gets whole words.)
  volatile u32* const samples = (volatile u32*)(UNCACHED | SOUND);
  for (int i = 0; i < SOUND_SIZE / 4; ++i)
    samples[i] = (i >> 5 & 1) != 0 ? 0x0FA00FA0 : 0xF060F060;
  REG16(0x5030) = SOUND >> 16;
  REG16(0x5032) = SOUND & 0xFFFF;
  REG16(0x5036) = 0x8000 | SOUND_SIZE / 32;
}

// How far it got, for whoever looks into the memory.
#define PROGRESS (*(volatile u32*)(UNCACHED | 0x2F20))

int main(void)
{
  PROGRESS = 0x53433031;
  StartFifo();
  SetUpGPU();
  Matrix m;
  SetIdentity(&m);
  LoadMatrix(&m, 0);
  LoadMatrix(&m, 60);
  SetUpTexture();
  UseTexture(0);
  StartSound();
  REG16(0x2048) = 40 << 8 | 80;
  REG16(0x2002) |= 1;

  float x = 200, y = 0;
  for (u32 frame = 0;; ++frame)
  {
    const u32 picture = PICTURES + (frame & 1) * 0xA0000;
    Begin(TRIANGLES, COLORED, 3);
    for (int i = 0; i < 3; ++i)
    {
      SendVector(320 + x, 240 + y, 0);
      PIPE.u32 = 0xFFu << (24 - i * 8) | 0xFF;
      const float old_x = x;
      x = x * -0.5f - y * 0.8660254f;
      y = old_x * 0.8660254f + y * -0.5f;
    }
    const float old_x = x;
    x = x * 0.9986295f - y * 0.0523360f;
    y = old_x * 0.0523360f + y * 0.9986295f;
    DrawTexture(frame);
    ShowPicture(picture, 1);
    PROGRESS = frame << 4 | 1;
    Finish();
    PROGRESS = frame << 4 | 2;
    REG32(0x201C) = 0x10000000 | picture >> 5;
    REG32(0x2024) = 0x10000000 | (picture + 1280) >> 5;
    while (REG16(0x202C) >= 200)
    {
    }
    while (REG16(0x202C) < 200)
    {
    }
    ++frames_shown;
  }
}
