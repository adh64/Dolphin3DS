// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/UI/Screens.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

#include <fmt/format.h>

#include "Dolphin3DS/UI/Theme.h"

namespace Dolphin3DS::UI
{
namespace
{
constexpr int HEADER_HEIGHT = 24;
constexpr int MARGIN = 24;
constexpr int RADIUS = 4;
constexpr int TEXT_LINE = 14;
constexpr int BIG_LINE = 26;
constexpr Rect FOOTER{0, 208, BOTTOM_WIDTH, 26};

constexpr std::string_view APP_NAME = "Dolphin3DS";
constexpr std::string_view APP_DESCRIPTION = "GameCube and Wii emulator for the New 3DS";

// --- Parts of the screens ---

void Clear(Canvas& canvas)
{
  canvas.FillRect({0, 0, canvas.GetWidth(), canvas.GetHeight()}, Theme::BACKGROUND);
}

// Starts a page with the line at its top.
void DrawHeader(Canvas& canvas, std::string_view title, std::string_view note)
{
  Clear(canvas);
  const int width = canvas.GetWidth();
  canvas.FillRect({0, 0, width, HEADER_HEIGHT}, Theme::PANEL);
  canvas.FillRect({0, HEADER_HEIGHT, width, 1}, Theme::ACCENT);
  const Rect line{8, 0, width - 16, HEADER_HEIGHT};
  canvas.DrawTextIn(line, title, Font::Text, Theme::ACCENT);
  canvas.DrawTextIn(line, note, Font::Text, Theme::DIM, Align::Right);
}

void DrawPanel(Canvas& canvas, const Rect& rect)
{
  canvas.FillRoundedRect(rect, RADIUS, Theme::PANEL);
}

void DrawFooter(Canvas& canvas, std::span<const Button> buttons)
{
  for (const Button& button : buttons)
  {
    const Rect rect{button.x, FOOTER.y, button.width, FOOTER.height};
    DrawPanel(canvas, rect);
    canvas.DrawTextIn(rect, button.text, Font::Text, Theme::TEXT, Align::Center);
  }
}

// A text of any length between the margins, in one color. Returns where it ends.
int DrawText(Canvas& canvas, int y, std::string_view text, Font font, Color color)
{
  const Rect rect{MARGIN, y, canvas.GetWidth() - 2 * MARGIN, canvas.GetHeight() - y};
  return y + canvas.DrawParagraph(rect, text, font, color);
}

void DrawScrollBar(Canvas& canvas, const ScrollList& list)
{
  const std::optional<ScrollList::Handle> handle = list.GetHandle();
  if (!handle)
    return;
  const Rect& area = list.GetArea();
  const Rect bar{area.Right() - 5, area.y, 3, area.height};
  canvas.FillRect(bar, Theme::PANEL);
  canvas.FillRect({bar.x, bar.y + static_cast<int>(handle->position * bar.height), bar.width,
                   std::max(static_cast<int>(handle->length * bar.height), 6)},
                  Theme::ACCENT);
}

// Draws the page, and calls a function for what's in each row that can be seen.
template <typename F>
void DrawList(Canvas& canvas, const ListPage& page, const ScrollList& list, F draw_row)
{
  DrawHeader(canvas, page.title, page.note);
  canvas.SetClip(list.GetArea());
  for (size_t i = list.GetFirstVisible(); i < list.GetVisibleEnd(); ++i)
  {
    const Rect row = list.GetRow(i);
    const Rect card{row.x + 6, row.y + 1, 304, row.height - 3};
    canvas.FillRoundedRect(card, RADIUS, i == list.GetSelected() ? Theme::SELECTED : Theme::PANEL);
    draw_row(i, card);
  }
  canvas.ResetClip();
  DrawScrollBar(canvas, list);
  DrawFooter(canvas, page.buttons);
}

std::string_view GetPlatformName(std::string_view platform)
{
  if (platform == "GC")
    return "GameCube";
  if (platform == "DOL")
    return "Homebrew";
  return platform;
}

bool CanBeRead(const GameList::Entry& game)
{
  return game.platform != "?";
}

std::string DescribeSize(u64 size)
{
  constexpr double MB = 1024 * 1024;
  if (size < MB)
    return fmt::format("{} KB", (size + 1023) / 1024);
  if (size >= 1000 * MB)
    return fmt::format("{:.1f} GB", size / (1024 * MB));
  return fmt::format("{:.{}f} MB", size / MB, size < 10 * MB ? 1 : 0);
}

std::string DescribeTime(int minutes)
{
  if (minutes < 60)
    return fmt::format("{} min", minutes);
  return fmt::format("{} h {} min", minutes / 60, minutes % 60);
}
}  // namespace

std::optional<size_t> FindButton(std::span<const Button> buttons, int x, int y)
{
  if (y < FOOTER.y - 2)
    return std::nullopt;
  const auto button =
      std::ranges::find_if(buttons, [x](const Button& b) { return x >= b.x && x < b.x + b.width; });
  return button != buttons.end() ? std::optional(button - buttons.begin()) : std::nullopt;
}

// --- Before a game starts ---

void DrawGamePage(Canvas& canvas, const GameList::Entry& game, std::string_view path)
{
  DrawHeader(canvas, APP_NAME, APP_DESCRIPTION);

  // GameCube banners have 96x32 pixels, and those of Wii games 192x64.
  constexpr Rect BANNER{MARGIN, 36, 192, 64};
  if (!game.banner.IsEmpty())
  {
    canvas.DrawImage(BANNER, 0, game.banner);
  }
  else
  {
    DrawPanel(canvas, BANNER);
    canvas.DrawTextIn(BANNER, GetPlatformName(game.platform), Font::Big, Theme::ACCENT,
                      Align::Center);
  }

  const Rect name{MARGIN, 108, canvas.GetWidth() - 2 * MARGIN, 2 * BIG_LINE};
  const bool is_big = GetParagraphHeight(game.title, Font::Big, name.width) <= name.height;
  int y = name.y + 4 +
          canvas.DrawParagraph(name, game.title, is_big ? Font::Big : Font::Text, Theme::TEXT);
  const auto draw_line = [&](std::string_view text) {
    canvas.DrawParagraph({MARGIN, y, name.width, TEXT_LINE}, text, Font::Text, Theme::DIM);
    y += TEXT_LINE;
  };
  if (CanBeRead(game))
  {
    if (!game.maker.empty())
      draw_line(Shorten(game.maker, Font::Text, name.width));
    std::string about(GetPlatformName(game.platform));
    for (const std::string& part : {game.country, DescribeSize(game.size)})
    {
      if (!part.empty())
        about += ", " + part;
    }
    draw_line(about);
    if (game.minutes_played > 0)
      draw_line(fmt::format("Played for {}", DescribeTime(game.minutes_played)));
  }
  else
  {
    DrawText(canvas, y,
             "Dolphin does not know the format of this file, or a part of it is missing.",
             Font::Text, Theme::WARNING);
  }
  canvas.DrawParagraph({MARGIN, 218, name.width, TEXT_LINE}, Shorten(path, Font::Text, name.width),
                       Font::Text, Theme::DIM);
}

void DrawNoGamesPage(Canvas& canvas, std::string_view folder)
{
  DrawHeader(canvas, APP_NAME, APP_DESCRIPTION);
  DrawText(canvas, 48, "No games found", Font::Big, Theme::TEXT);
  DrawText(canvas, 86, "Dump your own games and copy them to the SD card:", Font::Text, Theme::DIM);
  constexpr int INDENT = 24;
  int y = 114;
  for (const std::string_view file : {"My game.iso", "Another game.rvz"})
  {
    canvas.DrawText(canvas.DrawText(MARGIN + INDENT, y + 11, folder, Font::Text, Theme::ACCENT),
                    y + 11, file, Font::Text, Theme::ACCENT);
    y += TEXT_LINE;
  }
  DrawText(canvas, 156,
           "ISO, GCM, RVZ, WIA, GCZ, CISO and WBFS files work, and homebrew in DOL and ELF files. "
           "They can be in folders, too.",
           Font::Text, Theme::DIM);
}

void DrawWelcome(Canvas& canvas)
{
  DrawHeader(canvas, APP_NAME, APP_DESCRIPTION);
}

void DrawLoading(Canvas& canvas, std::string_view name)
{
  Clear(canvas);
  DrawText(canvas, 70, "Loading ...", Font::Big, Theme::ACCENT);
  DrawText(canvas, 106, name, Font::Text, Theme::TEXT);
}

void DrawGameList(Canvas& canvas, const ListPage& page, std::span<const GameList::Entry> games,
                  const ScrollList& list)
{
  DrawList(canvas, page, list, [&](size_t i, const Rect& card) {
    const GameList::Entry& game = games[i];
    const int x = card.x + 10;
    const int width = card.width - 20;
    const bool can_be_read = CanBeRead(game);
    canvas.DrawParagraph({x, card.y + 2, width, TEXT_LINE}, Shorten(game.title, Font::Text, width),
                         Font::Text, can_be_read ? Theme::TEXT : Theme::DIM);
    canvas.DrawParagraph({x, card.y + 15, width, TEXT_LINE},
                         can_be_read ? GetPlatformName(game.platform) : "Cannot be read",
                         Font::Text, can_be_read ? Theme::DIM : Theme::WARNING);
  });
  if (games.empty())
  {
    canvas.DrawTextIn({MARGIN, LIST_AREA.y, 0, LIST_AREA.height},
                      "The top screen tells where to put them.", Font::Text, Theme::DIM);
  }
}

void DrawRows(Canvas& canvas, const ListPage& page, std::span<const Row> rows,
              const ScrollList& list)
{
  DrawList(canvas, page, list, [&](size_t i, const Rect& card) {
    const Rect line{card.x + 10, card.y, card.width - 22, card.height};
    canvas.DrawTextIn(line, rows[i].name, Font::Text, Theme::TEXT);
    canvas.DrawTextIn(line, rows[i].value, Font::Text, Theme::ACCENT, Align::Right);
  });
}

void DrawSettingPage(Canvas& canvas, std::string_view name, std::string_view description,
                     std::string_view note)
{
  DrawHeader(canvas, "Settings", note);
  DrawText(canvas, 52, name, Font::Big, Theme::TEXT);
  DrawText(canvas, 92, description, Font::Text, Theme::DIM);
}

// --- While a game runs ---

std::string_view GetBoostName(Boost boost)
{
  switch (boost)
  {
  case Boost::Off:
  case Boost::NeedsJit:
    return "off";
  case Boost::Watching:
    return "learning";
  case Boost::On:
  case Boost::NothingFound:
    return "on";
  case Boost::Failed:
    return "not here";
  }
  return {};
}

std::string DescribeBoost(Boost boost, int percent)
{
  switch (boost)
  {
  case Boost::Off:
    return "HOME opens the menu, where you can switch it on.";
  case Boost::Watching:
    return "The game stands still for some seconds.";
  case Boost::On:
    return fmt::format("{}% less work for pictures that are left out.", percent);
  case Boost::NothingFound:
    return "There is nothing to leave out in this scene.";
  case Boost::Failed:
    return "It does not work with this game.";
  case Boost::NeedsJit:
    return "It needs the translation of PowerPC code.";
  }
  return {};
}

namespace
{
// The speed of the last minute, as a line.
void DrawHistory(Canvas& canvas, const Rect& rect, std::span<const u8> speeds)
{
  constexpr float MAX_SPEED = 100;
  const auto get_y = [&](float speed) {
    return rect.Bottom() - 1.5f - std::min(speed, MAX_SPEED) / MAX_SPEED * (rect.height - 3);
  };
  canvas.FillRect({rect.x, rect.Bottom() - 1, rect.width, 1}, Theme::SELECTED);
  if (speeds.size() < 2)
    return;

  // The newest one is always at the right.
  const float step = static_cast<float>(rect.width - 1) / (SPEED_HISTORY_SIZE - 1);
  const float start = rect.Right() - 1 - step * (speeds.size() - 1);
  float last_y = get_y(speeds[0]);
  for (int x = static_cast<int>(std::ceil(start)); x < rect.Right(); ++x)
  {
    const float place = std::clamp((x - start) / step, 0.0f, speeds.size() - 1.0f);
    const size_t index = std::min(static_cast<size_t>(place), speeds.size() - 2);
    const float y = get_y(std::lerp(static_cast<float>(speeds[index]),
                                    static_cast<float>(speeds[index + 1]), place - index));
    // Down to where the last column was, so that steep parts of the line have no gaps.
    const float top = std::min(y, last_y) - 0.75f;
    const float bottom = std::max(y, last_y) + 0.75f;
    canvas.FillColumn(x, top, static_cast<int>(std::ceil(bottom)), Theme::ACCENT);
    last_y = y;
  }
}

// What a button of the 3DS is in the game.
using ButtonUse = std::pair<std::string_view, std::string_view>;

void DrawButtonUses(Canvas& canvas, int x, int y, std::span<const ButtonUse> uses)
{
  constexpr int LETTER = 6;
  for (const auto& [button, use] : uses)
  {
    x = canvas.DrawText(x, y, button, Font::Text, Theme::ACCENT) + LETTER;
    x = canvas.DrawText(x, y, use, Font::Text, Theme::TEXT) + 2 * LETTER;
  }
}

void DrawControls(Canvas& canvas, const Rect& rect, std::string_view platform)
{
  const int x = rect.x + 10;
  int y = rect.y + 16;
  const auto draw_line = [&](std::initializer_list<ButtonUse> uses) {
    DrawButtonUses(canvas, x, y, {uses.begin(), uses.size()});
    y += TEXT_LINE + 2;
  };
  if (platform == "Wii")
  {
    draw_line({{"X", "1"}, {"Y", "2"}, {"START", "+"}, {"SELECT", "-"}, {"ZR", "HOME"}});
    draw_line({{"L", "Z"}, {"R", "C"}, {"Touch", "pointer"}, {"C-Stick", "shake"}});
    draw_line({{"Circle Pad", "Nunchuk"}});
  }
  else
  {
    canvas.DrawText(x, y, "All buttons are where you expect them.", Font::Text, Theme::TEXT);
    y += TEXT_LINE + 2;
    draw_line({{"ZL", "Z"}, {"ZR", "Z"}, {"Circle Pad", "Control Stick"}});
  }
}

void DrawGameHeader(Canvas& canvas, const GameStatus& status)
{
  const std::string_view platform = GetPlatformName(status.platform);
  const int width = canvas.GetWidth() - 32 - GetTextWidth(platform, Font::Text);
  DrawHeader(canvas, Shorten(status.title, Font::Text, width), platform);
}

// What's on the screen instead if the game isn't running. Returns false if it is.
bool DrawActivity(Canvas& canvas, const GameStatus& status)
{
  if (status.activity.empty())
    return false;
  Clear(canvas);
  DrawText(canvas, 70, status.activity, Font::Big, Theme::ACCENT);
  DrawText(canvas, 106, status.activity_text, Font::Text, Theme::DIM);
  return true;
}
}  // namespace

void DrawGameStatus(Canvas& canvas, const GameStatus& status)
{
  if (DrawActivity(canvas, status))
    return;
  DrawGameHeader(canvas, status);

  constexpr Rect SPEED{6, 31, 186, 104};
  DrawPanel(canvas, SPEED);
  const Rect speed_line{SPEED.x + 10, SPEED.y + 4, SPEED.width - 20, 16};
  canvas.DrawTextIn(speed_line, "Speed", Font::Text, Theme::DIM);
  if (status.speed)
  {
    canvas.DrawTextIn(speed_line, fmt::format("{} FPS", status.frames_per_second), Font::Text,
                      Theme::DIM, Align::Right);
    canvas.DrawTextIn({SPEED.x + 10, SPEED.y + 22, 0, 50}, fmt::format("{}%", *status.speed),
                      Font::Number, Theme::TEXT);
  }
  DrawHistory(canvas, {SPEED.x + 10, SPEED.y + 76, SPEED.width - 20, 20}, status.speed_history);

  constexpr Rect BOOST{198, 31, 116, 104};
  DrawPanel(canvas, BOOST);
  const Rect boost_line{BOOST.x + 10, BOOST.y + 4, BOOST.width - 20, 16};
  canvas.DrawTextIn(boost_line, "Boost", Font::Text, Theme::DIM);
  canvas.DrawTextIn(boost_line, GetBoostName(status.boost), Font::Text, Theme::ACCENT,
                    Align::Right);
  canvas.DrawParagraph({BOOST.x + 10, BOOST.y + 26, BOOST.width - 18, BOOST.height - 28},
                       DescribeBoost(status.boost, status.boost_percent), Font::Text, Theme::TEXT);

  // Controls, or what has gone wrong
  constexpr Rect LOWER{6, 140, 308, 64};
  DrawPanel(canvas, LOWER);
  if (!status.warning.empty())
  {
    canvas.DrawParagraph({LOWER.x + 10, LOWER.y + 4, LOWER.width - 20, LOWER.height - 6},
                         status.warning, Font::Text, Theme::WARNING);
  }
  else
  {
    DrawControls(canvas, LOWER, status.platform);
  }
  canvas.DrawTextIn(FOOTER, "HOME opens the menu.", Font::Text, Theme::DIM, Align::Center);
}

void DrawGameDetails(Canvas& canvas, const GameStatus& status, std::span<const std::string> numbers,
                     std::span<const LogLine> log)
{
  if (DrawActivity(canvas, status))
    return;
  DrawGameHeader(canvas, status);

  constexpr int LINE = 12;
  const Rect card{6, 29, 308, (static_cast<int>(numbers.size()) + 1) * LINE + 6};
  DrawPanel(canvas, card);
  Rect line{card.x + 6, card.y + 3, card.width - 12, LINE};
  if (status.speed)
  {
    canvas.DrawTextIn(line,
                      fmt::format("Speed {}%, {} FPS", *status.speed, status.frames_per_second),
                      Font::Text, Theme::TEXT);
  }
  canvas.DrawTextIn(line,
                    status.boost == Boost::On ? fmt::format("Boost on, {}%", status.boost_percent) :
                                                fmt::format("Boost {}", GetBoostName(status.boost)),
                    Font::Text, Theme::ACCENT, Align::Right);
  for (const std::string& number : numbers)
  {
    line.y += LINE;
    canvas.DrawTextIn(line, Shorten(number, Font::Text, line.width), Font::Text, Theme::DIM);
  }

  // The log, from the bottom up as far as there's room.
  const Rect area{card.x + 6, card.Bottom() + 3, card.width - 12,
                  SCREEN_HEIGHT - 3 - (card.Bottom() + 3)};
  canvas.SetClip(area);
  int bottom = area.Bottom();
  for (size_t i = log.size(); i > 0 && bottom > area.y; --i)
  {
    const LogLine& entry = log[i - 1];
    bottom -= GetParagraphHeight(entry.text, Font::Text, area.width);
    if (bottom < area.y && i != log.size())
      break;
    canvas.DrawParagraph({area.x, bottom, area.width, canvas.GetHeight()}, entry.text, Font::Text,
                         entry.kind == LogLine::Kind::Note ? Theme::DIM : Theme::WARNING);
  }
  canvas.ResetClip();
}

// --- Messages ---

void DrawMessage(Canvas& canvas, const Message& message)
{
  Clear(canvas);
  const int width = canvas.GetWidth() - 2 * MARGIN;
  const int height = GetParagraphHeight(message.text, Font::Text, width) +
                     GetParagraphHeight(message.details, Font::Text, width);
  // A long one starts further up.
  const int y =
      DrawText(canvas, height > 7 * TEXT_LINE ? 8 : 60, message.title, Font::Big, Theme::WARNING);
  const int end = DrawText(canvas, y + 8, message.text, Font::Text, Theme::TEXT);
  canvas.SetClip({0, 0, canvas.GetWidth(), canvas.GetWidth() == TOP_WIDTH ? 240 : FOOTER.y});
  DrawText(canvas, end + 6, message.details, Font::Text, Theme::DIM);
  canvas.ResetClip();
}

void DrawButtons(Canvas& canvas, std::span<const Button> buttons, std::string_view hint)
{
  Clear(canvas);
  DrawText(canvas, 100, hint, Font::Text, Theme::DIM);
  DrawFooter(canvas, buttons);
}

void DrawButtonsBelow(Canvas& canvas, std::span<const Button> buttons)
{
  DrawFooter(canvas, buttons);
}

void DrawBusyMessage(Canvas& canvas, const Message& message, u64 time_ms)
{
  Clear(canvas);
  const int y =
      DrawText(canvas, message.details.empty() ? 70 : 8, message.title, Font::Big, Theme::ACCENT);
  const int end = DrawText(canvas, y + 10, message.text, Font::Text, Theme::DIM);
  canvas.SetClip({0, 0, canvas.GetWidth(), FOOTER.y});
  DrawText(canvas, end + 6, message.details, Font::Text, Theme::DIM);

  constexpr int HEIGHT = 3;
  constexpr int PART_WIDTH = 64;
  constexpr int ROUND_TIME_MS = 1600;
  const Rect bar{MARGIN, FOOTER.CenterY(), canvas.GetWidth() - 2 * MARGIN, HEIGHT};
  canvas.SetClip(bar);
  canvas.FillRect(bar, Theme::PANEL);
  const int position = static_cast<int>(time_ms % ROUND_TIME_MS);
  canvas.FillRect({bar.x - PART_WIDTH + (bar.width + PART_WIDTH) * position / ROUND_TIME_MS, bar.y,
                   PART_WIDTH, HEIGHT},
                  Theme::ACCENT);
  canvas.ResetClip();
}
}  // namespace Dolphin3DS::UI
