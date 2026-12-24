// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Common/CommonTypes.h"

// Draws Dolphin3DS's own screens with the CPU: shapes with smooth edges, text, icons and pictures.
// It doesn't need a 3DS, so Tools/Dolphin3DS/ui can draw the same screens on a PC. And apart from
// Shorten() and Scale(), it doesn't allocate memory, so the error screen works when there's none
// left.
namespace Dolphin3DS::UI
{
struct Color
{
  u8 red;
  u8 green;
  u8 blue;
  u8 alpha = 255;

  // percent: 0 (can't be seen) to 100
  constexpr Color Fade(int percent) const
  {
    return {red, green, blue, static_cast<u8>(alpha * percent / 100)};
  }
};

struct Rect
{
  int x;
  int y;
  int width;
  int height;

  constexpr int Right() const { return x + width; }
  constexpr int Bottom() const { return y + height; }
  constexpr int CenterX() const { return x + width / 2; }
  constexpr int CenterY() const { return y + height / 2; }
  constexpr bool Contains(int px, int py) const
  {
    return px >= x && px < Right() && py >= y && py < Bottom();
  }
  constexpr Rect Shrink(int horizontal, int vertical) const
  {
    return {x + horizontal, y + vertical, width - 2 * horizontal, height - 2 * vertical};
  }
};

// The order in resources/ui-fonts.bin, which Tools/Dolphin3DS/ui/make-fonts.py makes.
enum class Font
{
  Small,   // 11 pixels
  Body,    // 13
  Strong,  // 14, semibold
  Title,   // 20, semibold
  Number,  // 56, semibold: only digits, % and –
};

enum class Icon
{
  Settings,
  Boost,
  Gamepad,
  Disc,
  Cpu,
  Monitor,
  Columns,
  Gauge,
  Info,
  Warning,
  Check,
  Back,
  Forward,
  Clock,
  Folder,
  Reset,
  Wait,
  Save,
};

enum class IconSize
{
  Small,  // 16 pixels
  Large,  // 24
};

enum class LogoSize
{
  Small,  // 30 pixels wide
  Large,  // 140
};

enum class Align
{
  Left,
  Center,
  Right,
};

struct Image
{
  int width = 0;
  int height = 0;
  std::vector<u32> pixels;  // ARGB, one row after the other

  bool IsEmpty() const { return pixels.empty(); }
};

// The same picture in another size.
Image Scale(const Image& image, int width, int height);

int GetTextWidth(std::string_view text, Font font);
int GetLineHeight(Font font);
// Of a text with as many lines as it needs.
int GetParagraphHeight(std::string_view text, Font font, int width);
// Cuts the end off with "…" if the text is too wide.
std::string Shorten(std::string_view text, Font font, int max_width);

class Canvas
{
public:
  // RGB565 pixels in the order of the 3DS's screens: one column after the other, each from the
  // bottom up.
  Canvas(u16* pixels, int width, int height);

  int GetWidth() const { return m_width; }
  int GetHeight() const { return m_height; }

  // Nothing is drawn outside of this.
  void SetClip(const Rect& rect);
  void ResetClip() { SetClip({0, 0, m_width, m_height}); }

  void FillRect(const Rect& rect, Color color);
  void FillGradient(const Rect& rect, Color top, Color bottom);
  void FillRoundedRect(const Rect& rect, int radius, Color color);
  void DrawRoundedFrame(const Rect& rect, int radius, int thickness, Color color);
  void FillCircle(int center_x, int center_y, int radius, Color color);
  // One column of pixels from `top`, which can be between two pixels, to `bottom`.
  void FillColumn(int x, float top, int bottom, Color color);

  // Scales the picture to the rectangle. That's a lot faster if it already has the right size.
  void DrawImage(const Rect& rect, int radius, const Image& image);

  // `y` is the baseline. Returns where the text ends.
  int DrawText(int x, int y, std::string_view text, Font font, Color color,
               Align align = Align::Left);
  // One line in the vertical middle of a rectangle.
  void DrawTextIn(const Rect& rect, std::string_view text, Font font, Color color,
                  Align align = Align::Left);
  // Starts new lines between words where that's needed, and at each '\n'. Draws only what fits, and
  // returns the height of that.
  int DrawParagraph(const Rect& rect, std::string_view text, Font font, Color color,
                    Align align = Align::Left);

  void DrawIcon(int center_x, int center_y, Icon icon, IconSize size, Color color);
  void DrawLogo(int center_x, int center_y, LogoSize size, Color color);

private:
  struct Glyph;

  u16* GetPixel(int x, int y) const { return m_pixels + x * m_height + (m_height - 1 - y); }
  void BlendPixel(int x, int y, Color color, float coverage);
  void DrawGlyph(const Glyph& glyph, int x, int y, Color color);
  void DrawPicture(size_t font, u32 code, int center_x, int center_y, Color color);

  friend struct FontFile;

  u16* m_pixels;
  int m_width;
  int m_height;
  Rect m_clip;
};
}  // namespace Dolphin3DS::UI
