// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/UI/Canvas.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <span>

// DOLPHIN3DS_UI_FONTS is the path of resources/ui-fonts.bin.
__asm__(".section .rodata.dolphin3ds_ui_fonts, \"a\"\n"
        ".balign 4\n"
        ".global dolphin3ds_ui_fonts\n"
        "dolphin3ds_ui_fonts:\n"
        ".incbin \"" DOLPHIN3DS_UI_FONTS "\"\n"
        ".previous\n");
extern "C" const u8 dolphin3ds_ui_fonts[];

namespace Dolphin3DS::UI
{
struct Canvas::Glyph
{
  u32 offset;   // of the picture
  u16 code;     // a character, or a number from Icon or LogoSize
  u16 advance;  // to the next one, in 1/64 pixels
  s8 left;
  s8 top;  // above the baseline
  u8 width;
  u8 height;
};

// What make-fonts.py writes: this, then the fonts, all glyphs, and their pictures.
struct FontFile
{
  using Glyph = Canvas::Glyph;

  struct FontEntry
  {
    u16 line_height;
    u16 ascent;
    u16 cap_height;
    u16 first_glyph;
    u16 num_glyphs;
    u16 unused;
  };

  u32 magic;
  u16 num_fonts;
  u16 num_glyphs;

  static const FontFile& Get() { return *reinterpret_cast<const FontFile*>(dolphin3ds_ui_fonts); }
  const FontEntry* GetFonts() const { return reinterpret_cast<const FontEntry*>(this + 1); }
  const Glyph* GetGlyphs() const { return reinterpret_cast<const Glyph*>(GetFonts() + num_fonts); }
  const u8* GetPictures() const { return reinterpret_cast<const u8*>(GetGlyphs() + num_glyphs); }

  std::span<const Glyph> GetGlyphs(size_t font) const
  {
    const FontEntry& entry = GetFonts()[font];
    return {GetGlyphs() + entry.first_glyph, entry.num_glyphs};
  }

  static const Glyph* Find(std::span<const Glyph> glyphs, u32 code)
  {
    const auto glyph = std::ranges::lower_bound(glyphs, code, {}, &Glyph::code);
    return glyph != glyphs.end() && glyph->code == code ? &*glyph : nullptr;
  }
};

namespace
{
constexpr size_t FIRST_ICONS = 5;
constexpr size_t FIRST_LOGOS = 7;
constexpr int WHOLE = 32;  // The weight of a color that hides what's below it.

// A color with some room between its parts, to work on all of them at once.
constexpr u32 SPREAD_MASK = 0x07E0F81F;

constexpr u32 Spread(u32 pixel)
{
  return (pixel | pixel << 16) & SPREAD_MASK;
}

constexpr u16 ToRGB565(u32 red, u32 green, u32 blue)
{
  return static_cast<u16>((red >> 3) << 11 | (green >> 2) << 5 | blue >> 3);
}

constexpr u16 ToRGB565(Color color)
{
  return ToRGB565(color.red, color.green, color.blue);
}

constexpr u32 GetWeight(Color color)
{
  return (color.alpha * WHOLE + 127) / 255;
}

u16 Mix(u16 below, u32 spread_color, u32 weight)
{
  const u32 spread = Spread(below);
  const u32 mixed = (spread + ((spread_color - spread) * weight >> 5)) & SPREAD_MASK;
  return static_cast<u16>(mixed | mixed >> 16);
}

// How much of a pixel is inside of a rounded corner. x and y count from the corner's tip.
float GetCornerCoverage(int x, int y, int radius)
{
  const float dx = radius - x - 0.5f;
  const float dy = radius - y - 0.5f;
  return std::clamp(radius + 0.5f - std::sqrt(dx * dx + dy * dy), 0.0f, 1.0f);
}

// Of a rectangle whose left top corner is at 0, 0.
float GetRoundedRectCoverage(int x, int y, int width, int height, int radius)
{
  if (x < 0 || y < 0 || x >= width || y >= height)
    return 0.0f;
  x = std::min(x, width - 1 - x);
  y = std::min(y, height - 1 - y);
  return x < radius && y < radius ? GetCornerCoverage(x, y, radius) : 1.0f;
}

// One pixel of a picture that's scaled to another size, as ARGB.
u32 GetScaledPixel(const Image& image, int x, int y, int width, int height)
{
  // Of how many places the color is the average, in each direction.
  const int samples = image.width > width ? 2 : 1;
  std::array<float, 4> sum{};  // blue, green, red, alpha
  for (int i = 0; i < samples * samples; ++i)
  {
    const auto get_place = [samples](int position, int sample, int size, int image_size) {
      const float place = (position + (sample + 0.5f) / samples) * image_size / size - 0.5f;
      return std::clamp(place, 0.0f, image_size - 1.0f);
    };
    const float image_x = get_place(x, i % samples, width, image.width);
    const float image_y = get_place(y, i / samples, height, image.height);
    const int left = static_cast<int>(image_x);
    const int top = static_cast<int>(image_y);
    for (int corner = 0; corner < 4; ++corner)
    {
      const bool is_right = (corner & 1) != 0;
      const bool is_lower = (corner & 2) != 0;
      const float weight = (is_right ? image_x - left : 1.0f - (image_x - left)) *
                           (is_lower ? image_y - top : 1.0f - (image_y - top));
      if (weight == 0.0f)
        continue;
      const u32 pixel = image.pixels[(top + is_lower) * image.width + left + is_right];
      const float alpha = weight * (pixel >> 24);
      for (int part = 0; part < 3; ++part)
        sum[part] += alpha * ((pixel >> part * 8) & 0xFF);
      sum[3] += alpha;
    }
  }
  if (sum[3] == 0.0f)
    return 0;
  const auto get_part = [&sum](int part) { return static_cast<u32>(sum[part] / sum[3] + 0.5f); };
  return static_cast<u32>(sum[3] / (samples * samples) + 0.5f) << 24 | get_part(2) << 16 |
         get_part(1) << 8 | get_part(0);
}

// Takes the next character off a UTF-8 text.
u32 TakeCharacter(std::string_view* text)
{
  const u8 first = (*text)[0];
  const size_t length = first < 0xC0 ? 1 : first < 0xE0 ? 2 : first < 0xF0 ? 3 : 4;
  u32 code = length == 1 ? first : first & (0x7F >> length);
  for (size_t i = 1; i < std::min(length, text->size()); ++i)
    code = code << 6 | ((*text)[i] & 0x3F);
  text->remove_prefix(std::min(length, text->size()));
  return code;
}

const FontFile::FontEntry& GetFont(Font font)
{
  return FontFile::Get().GetFonts()[static_cast<size_t>(font)];
}

// In 1/64 pixels.
int GetExactWidth(std::string_view text, Font font)
{
  const auto glyphs = FontFile::Get().GetGlyphs(static_cast<size_t>(font));
  int width = 0;
  while (!text.empty())
  {
    const u32 code = TakeCharacter(&text);
    const auto* glyph = FontFile::Find(glyphs, code);
    if (!glyph)
      glyph = FontFile::Find(glyphs, '?');
    if (glyph)
      width += glyph->advance;
  }
  return width;
}

// The longest beginning of a text that fits.
std::string_view GetBeginning(std::string_view text, Font font, int max_width)
{
  std::string_view rest = text;
  int width = 0;
  while (!rest.empty())
  {
    std::string_view next = rest;
    TakeCharacter(&next);
    width += GetExactWidth(rest.substr(0, rest.size() - next.size()), font);
    if (width > max_width * 64)
      break;
    rest = next;
  }
  return text.substr(0, text.size() - rest.size());
}

// Takes the next line off a text.
std::string_view TakeLine(std::string_view* text, Font font, int max_width)
{
  std::string_view line = text->substr(0, text->find('\n'));
  size_t taken = std::min(line.size() + 1, text->size());
  const std::string_view beginning = GetBeginning(line, font, max_width);
  if (beginning.size() < line.size())
  {
    // Up to the last space that still fits, or right behind it. A word that's too long gets cut.
    const size_t space = line.substr(0, beginning.size() + 1).rfind(' ');
    const bool has_space = space != line.npos && space != 0;
    line = has_space ? line.substr(0, space) : beginning;
    taken = has_space ? space + 1 : std::max<size_t>(beginning.size(), 1);
  }
  text->remove_prefix(taken);
  return line;
}
}  // namespace

int GetTextWidth(std::string_view text, Font font)
{
  return (GetExactWidth(text, font) + 63) / 64;
}

int GetLineHeight(Font font)
{
  return GetFont(font).line_height;
}

int GetParagraphHeight(std::string_view text, Font font, int width)
{
  int height = 0;
  while (!text.empty())
  {
    TakeLine(&text, font, width);
    height += GetLineHeight(font);
  }
  return height;
}

std::string Shorten(std::string_view text, Font font, int max_width)
{
  constexpr std::string_view ELLIPSIS = "…";
  if (GetTextWidth(text, font) <= max_width)
    return std::string(text);
  text = GetBeginning(text, font, max_width - GetTextWidth(ELLIPSIS, font));
  while (text.ends_with(' '))
    text.remove_suffix(1);
  return std::string(text).append(ELLIPSIS);
}

Image Scale(const Image& image, int width, int height)
{
  Image result{.width = width, .height = height};
  if (image.IsEmpty())
    return result;
  result.pixels.reserve(width * height);
  for (int y = 0; y < height; ++y)
  {
    for (int x = 0; x < width; ++x)
      result.pixels.push_back(GetScaledPixel(image, x, y, width, height));
  }
  return result;
}

Canvas::Canvas(u16* pixels, int width, int height)
    : m_pixels(pixels), m_width(width), m_height(height), m_clip{0, 0, width, height}
{
}

void Canvas::SetClip(const Rect& rect)
{
  const int x = std::max(rect.x, 0);
  const int y = std::max(rect.y, 0);
  m_clip = {x, y, std::max(std::min(rect.Right(), m_width) - x, 0),
            std::max(std::min(rect.Bottom(), m_height) - y, 0)};
}

void Canvas::BlendPixel(int x, int y, Color color, float coverage)
{
  if (!m_clip.Contains(x, y))
    return;
  u16* const pixel = GetPixel(x, y);
  *pixel = Mix(*pixel, Spread(ToRGB565(color)),
               static_cast<u32>(coverage * color.alpha * (WHOLE / 255.0f) + 0.5f));
}

void Canvas::FillRect(const Rect& rect, Color color)
{
  const int left = std::max(rect.x, m_clip.x);
  const int right = std::min(rect.Right(), m_clip.Right());
  const int top = std::max(rect.y, m_clip.y);
  const int bottom = std::min(rect.Bottom(), m_clip.Bottom());
  if (top >= bottom)
    return;

  const u16 pixel = ToRGB565(color);
  const u32 spread = Spread(pixel);
  const u32 weight = GetWeight(color);
  for (int x = left; x < right; ++x)
  {
    u16* const column = GetPixel(x, bottom - 1);
    if (weight == WHOLE)
      std::fill_n(column, bottom - top, pixel);
    else
      std::transform(column, column + (bottom - top), column,
                     [=](u16 below) { return Mix(below, spread, weight); });
  }
}

void Canvas::FillGradient(const Rect& rect, Color top, Color bottom)
{
  // RGB565 has too few shades for a smooth gradient, so neighboring pixels take turns.
  static constexpr u8 ORDER[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
  for (int y = std::max(rect.y, m_clip.y); y < std::min(rect.Bottom(), m_clip.Bottom()); ++y)
  {
    const int position = y - rect.y;
    const int last = std::max(rect.height - 1, 1);
    const auto get_shade = [&](int from, int to) { return from + (to - from) * position / last; };
    const int red = get_shade(top.red, bottom.red);
    const int green = get_shade(top.green, bottom.green);
    const int blue = get_shade(top.blue, bottom.blue);
    std::array<u16, 4> pixels;
    for (int i = 0; i < 4; ++i)
    {
      const int order = ORDER[y & 3][i];
      pixels[i] = ToRGB565(std::min(red + order / 2, 255), std::min(green + order / 4, 255),
                           std::min(blue + order / 2, 255));
    }
    for (int x = std::max(rect.x, m_clip.x); x < std::min(rect.Right(), m_clip.Right()); ++x)
      *GetPixel(x, y) = pixels[x & 3];
  }
}

void Canvas::FillRoundedRect(const Rect& rect, int radius, Color color)
{
  radius = std::min({radius, rect.width / 2, rect.height / 2});
  FillRect(rect.Shrink(radius, 0), color);
  FillRect({rect.x, rect.y + radius, radius, rect.height - 2 * radius}, color);
  FillRect({rect.Right() - radius, rect.y + radius, radius, rect.height - 2 * radius}, color);
  for (int x = 0; x < radius; ++x)
  {
    for (int y = 0; y < radius; ++y)
    {
      const float coverage = GetCornerCoverage(x, y, radius);
      if (coverage == 0.0f)
        continue;
      BlendPixel(rect.x + x, rect.y + y, color, coverage);
      BlendPixel(rect.x + x, rect.Bottom() - 1 - y, color, coverage);
      BlendPixel(rect.Right() - 1 - x, rect.y + y, color, coverage);
      BlendPixel(rect.Right() - 1 - x, rect.Bottom() - 1 - y, color, coverage);
    }
  }
}

void Canvas::DrawRoundedFrame(const Rect& rect, int radius, int thickness, Color color)
{
  radius = std::min({radius, rect.width / 2, rect.height / 2});
  FillRect({rect.x + radius, rect.y, rect.width - 2 * radius, thickness}, color);
  FillRect({rect.x + radius, rect.Bottom() - thickness, rect.width - 2 * radius, thickness}, color);
  FillRect({rect.x, rect.y + radius, thickness, rect.height - 2 * radius}, color);
  FillRect({rect.Right() - thickness, rect.y + radius, thickness, rect.height - 2 * radius}, color);
  for (int x = 0; x < radius; ++x)
  {
    for (int y = 0; y < radius; ++y)
    {
      const float inside = x < thickness || y < thickness ?
                               0.0f :
                               GetCornerCoverage(x - thickness, y - thickness, radius - thickness);
      const float coverage = GetCornerCoverage(x, y, radius) - inside;
      if (coverage <= 0.0f)
        continue;
      BlendPixel(rect.x + x, rect.y + y, color, coverage);
      BlendPixel(rect.x + x, rect.Bottom() - 1 - y, color, coverage);
      BlendPixel(rect.Right() - 1 - x, rect.y + y, color, coverage);
      BlendPixel(rect.Right() - 1 - x, rect.Bottom() - 1 - y, color, coverage);
    }
  }
}

void Canvas::FillCircle(int center_x, int center_y, int radius, Color color)
{
  FillRoundedRect({center_x - radius, center_y - radius, 2 * radius, 2 * radius}, radius, color);
}

void Canvas::FillColumn(int x, float top, int bottom, Color color)
{
  const int first = static_cast<int>(std::floor(top));
  BlendPixel(x, first, color, first + 1 - top);
  FillRect({x, first + 1, 1, bottom - first - 1}, color);
}

void Canvas::DrawImage(const Rect& rect, int radius, const Image& image)
{
  if (image.IsEmpty() || rect.width <= 0 || rect.height <= 0)
    return;
  const bool has_right_size = image.width == rect.width && image.height == rect.height;
  for (int x = std::max(rect.x, m_clip.x); x < std::min(rect.Right(), m_clip.Right()); ++x)
  {
    for (int y = std::max(rect.y, m_clip.y); y < std::min(rect.Bottom(), m_clip.Bottom()); ++y)
    {
      const int image_x = x - rect.x;
      const int image_y = y - rect.y;
      const float coverage =
          GetRoundedRectCoverage(image_x, image_y, rect.width, rect.height, radius);
      if (coverage == 0.0f)
        continue;
      const u32 pixel = has_right_size ?
                            image.pixels[image_y * image.width + image_x] :
                            GetScaledPixel(image, image_x, image_y, rect.width, rect.height);
      BlendPixel(x, y,
                 {static_cast<u8>(pixel >> 16), static_cast<u8>(pixel >> 8), static_cast<u8>(pixel),
                  static_cast<u8>(pixel >> 24)},
                 coverage);
    }
  }
}

void Canvas::DrawGlyph(const Glyph& glyph, int x, int y, Color color)
{
  const u32 spread = Spread(ToRGB565(color));
  std::array<u8, 16> weights;
  for (size_t i = 0; i < weights.size(); ++i)
    weights[i] = static_cast<u8>((i * GetWeight(color) + 7) / 15);

  const int bytes_per_column = (glyph.height + 1) / 2;
  const u8* column = FontFile::Get().GetPictures() + glyph.offset;
  const int bottom = y - glyph.top + glyph.height - 1;
  // Of the column's pixels, which count from the bottom.
  const int first = std::max(bottom - (m_clip.Bottom() - 1), 0);
  const int end = std::min<int>(bottom - m_clip.y + 1, glyph.height);
  for (int i = 0; i < glyph.width; ++i, column += bytes_per_column)
  {
    const int pixel_x = x + glyph.left + i;
    if (pixel_x < m_clip.x || pixel_x >= m_clip.Right())
      continue;
    for (int j = first; j < end; ++j)
    {
      const u32 weight = weights[(column[j / 2] >> (j % 2 * 4)) & 0xF];
      if (weight == 0)
        continue;
      u16* const pixel = GetPixel(pixel_x, bottom - j);
      *pixel = Mix(*pixel, spread, weight);
    }
  }
}

int Canvas::DrawText(int x, int y, std::string_view text, Font font, Color color, Align align)
{
  if (align != Align::Left)
  {
    const int width = GetTextWidth(text, font);
    x -= align == Align::Center ? width / 2 : width;
  }
  const auto glyphs = FontFile::Get().GetGlyphs(static_cast<size_t>(font));
  int position = x * 64;
  while (!text.empty())
  {
    const u32 code = TakeCharacter(&text);
    const Glyph* glyph = FontFile::Find(glyphs, code);
    if (!glyph)
      glyph = FontFile::Find(glyphs, '?');
    if (!glyph)
      continue;
    DrawGlyph(*glyph, (position + 32) >> 6, y, color);
    position += glyph->advance;
  }
  return (position + 63) >> 6;
}

void Canvas::DrawTextIn(const Rect& rect, std::string_view text, Font font, Color color,
                        Align align)
{
  const int x = align == Align::Left   ? rect.x :
                align == Align::Center ? rect.CenterX() :
                                         rect.Right();
  DrawText(x, rect.y + (rect.height + GetFont(font).cap_height) / 2, text, font, color, align);
}

int Canvas::DrawParagraph(const Rect& rect, std::string_view text, Font font, Color color,
                          Align align)
{
  const FontFile::FontEntry& entry = GetFont(font);
  const int x = align == Align::Left   ? rect.x :
                align == Align::Center ? rect.CenterX() :
                                         rect.Right();
  int y = rect.y;
  while (!text.empty() && y + entry.line_height <= rect.Bottom())
  {
    DrawText(x, y + entry.ascent, TakeLine(&text, font, rect.width), font, color, align);
    y += entry.line_height;
  }
  return y - rect.y;
}

void Canvas::DrawPicture(size_t font, u32 code, int center_x, int center_y, Color color)
{
  const FontFile& file = FontFile::Get();
  if (const Glyph* const glyph = FontFile::Find(file.GetGlyphs(font), code))
  {
    DrawGlyph(*glyph, center_x - glyph->left - glyph->width / 2,
              center_y + glyph->top - glyph->height / 2, color);
  }
}

void Canvas::DrawIcon(int center_x, int center_y, Icon icon, IconSize size, Color color)
{
  DrawPicture(FIRST_ICONS + static_cast<size_t>(size), static_cast<u32>(icon), center_x, center_y,
              color);
}

void Canvas::DrawLogo(int center_x, int center_y, LogoSize size, Color color)
{
  DrawPicture(FIRST_LOGOS, static_cast<u32>(size), center_x, center_y, color);
}
}  // namespace Dolphin3DS::UI
