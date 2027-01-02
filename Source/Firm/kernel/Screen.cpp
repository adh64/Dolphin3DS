// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Screen.h"

#include <cstdarg>
#include <cstring>

#include "Graphics.h"
#include "Lights.h"

#include "arm11/drivers/gx.h"
#include "arm11/font_6x10.h"

namespace Firm
{
// In the last 150 KiB of the video memory. The screen's own columns are our rows, from the bottom.
constexpr u32 WIDTH = 320;
constexpr u32 HEIGHT = 240;
constexpr u32 PIXELS = VRAM_START + VRAM_SIZE - WIDTH * HEIGHT * sizeof(u16);
constexpr u32 COLUMNS = WIDTH / FONT_WIDTH;
constexpr u32 ROWS = HEIGHT / FONT_HEIGHT;

static u32 s_column;
static u32 s_row;
static bool s_has_screen;
static char s_printed[0x1000];
static u32 s_printed_length;

bool InitScreen()
{
  Pdc& display = getGxRegs()->pdc1;
  s_has_screen = (display.cnt & PDC_CNT_EN) != 0;
  if (!s_has_screen)
    return false;
  TurnOnLightForCrash();
  ClearScreen();
  WaitForBorder(1);
  display.fb_a0 = PIXELS;
  display.fb_a1 = PIXELS;
  display.fb_stride = HEIGHT * sizeof(u16);
  display.fb_fmt = PDC_FB_DMA_INT(8u) | PDC_FB_BURST_24_32 | PDC_FB_OUT_A | PDC_FB_FMT(GX_BGR565);
  return true;
}

void ClearScreen()
{
  if (s_has_screen)
  {
    for (u32 i = 0; i < WIDTH * HEIGHT * sizeof(u16); i += sizeof(u32))
      Register(PIXELS + i) = 0;
  }
  s_column = 0;
  s_row = 0;
}

static void DrawCharacter(char character, u16 color)
{
  const u8* const glyph = &default_font[static_cast<u8>(character) * FONT_HEIGHT];
  for (u32 y = 0; y < FONT_HEIGHT; ++y)
  {
    for (u32 x = 0; x < FONT_WIDTH; ++x)
    {
      const u32 screen_x = s_column * FONT_WIDTH + x;
      const u32 screen_y = s_row * FONT_HEIGHT + y;
      const u32 offset = (screen_x * HEIGHT + HEIGHT - 1 - screen_y) * sizeof(u16);
      Register<u16>(PIXELS + offset) = (glyph[y] & 0x80 >> x) != 0 ? color : 0;
    }
  }
}

static void NextRow()
{
  s_column = 0;
  if (++s_row < ROWS)
    return;
  // Starts at the top again. What's there gets overwritten line by line.
  s_row = 0;
}

static void PutCharacter(char character, u16 color)
{
  if (s_printed_length < sizeof(s_printed) - 1)
    s_printed[s_printed_length++] = character;
  if (!s_has_screen)
    return;
  if (character == '\n')
  {
    for (; s_column < COLUMNS; ++s_column)
      DrawCharacter(' ', color);
    NextRow();
    return;
  }
  if (s_column == COLUMNS)
    NextRow();
  DrawCharacter(character, color);
  ++s_column;
}

u32 FormatList(char* out, u32 size, const char* format, std::va_list arguments)
{
  u32 length = 0;
  const auto put = [&](char character) {
    if (length + 1 < size)
      out[length++] = character;
  };
  const auto put_number = [&](u32 value) {
    char digits[10];
    u32 count = 0;
    do
    {
      digits[count++] = static_cast<char>('0' + value % 10);
      value /= 10;
    } while (value != 0);
    while (count != 0)
      put(digits[--count]);
  };
  for (; *format != '\0'; ++format)
  {
    if (*format != '%')
    {
      put(*format);
      continue;
    }
    switch (*++format)
    {
    case 's':
      for (const char* text = va_arg(arguments, const char*); text && *text != '\0'; ++text)
        put(*text);
      break;
    case 'c':
      put(static_cast<char>(va_arg(arguments, int)));
      break;
    case 'u':
      put_number(va_arg(arguments, u32));
      break;
    case 'd':
    {
      const s32 value = va_arg(arguments, s32);
      if (value < 0)
        put('-');
      put_number(value < 0 ? 0 - static_cast<u32>(value) : static_cast<u32>(value));
      break;
    }
    case 'x':
    {
      const u32 value = va_arg(arguments, u32);
      for (int shift = 28; shift >= 0; shift -= 4)
        put("0123456789ABCDEF"[value >> shift & 15]);
      break;
    }
    default:
      put(*format);
      break;
    }
  }
  if (size != 0)
    out[length] = '\0';
  return length;
}

u32 Format(char* out, u32 size, const char* format, ...)
{
  std::va_list arguments;
  va_start(arguments, format);
  const u32 length = FormatList(out, size, format, arguments);
  va_end(arguments);
  return length;
}

void Print(u16 color, const char* format, ...)
{
  char text[256];
  std::va_list arguments;
  va_start(arguments, format);
  FormatList(text, sizeof(text), format, arguments);
  va_end(arguments);
  for (const char* character = text; *character != '\0'; ++character)
    PutCharacter(*character, color);
}

const char* GetPrinted()
{
  return s_printed;
}
}  // namespace Firm
