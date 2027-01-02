// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/UI/Screens.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>

#include <fmt/format.h>

#include "Dolphin3DS/UI/Theme.h"

namespace Dolphin3DS::UI
{
namespace
{
constexpr int MARGIN = 12;
constexpr int RADIUS = 8;
constexpr int FOOTER_HEIGHT = 28;
constexpr Rect FOOTER{0, SCREEN_HEIGHT - FOOTER_HEIGHT, BOTTOM_WIDTH, FOOTER_HEIGHT};

// --- Buttons and their names ---

constexpr int BUTTON_HEIGHT = 16;
constexpr int BUTTON_GAP = 5;  // between a button and its name

int GetButtonWidth(std::string_view button)
{
  return std::max(GetTextWidth(button, Font::Small) + 10, BUTTON_HEIGHT);
}

int GetButtonNameWidth(const ButtonName& name)
{
  return GetButtonWidth(name.button) + BUTTON_GAP + GetTextWidth(name.name, Font::Small);
}

void DrawButton(Canvas& canvas, int x, int center_y, std::string_view button)
{
  const Rect rect{x, center_y - BUTTON_HEIGHT / 2, GetButtonWidth(button), BUTTON_HEIGHT};
  canvas.FillRoundedRect(rect, BUTTON_HEIGHT / 2, Theme::TEXT);
  canvas.DrawTextIn(rect, button, Font::Small, Theme::BACKGROUND, Align::Center);
}

void DrawButtonName(Canvas& canvas, int x, int center_y, const ButtonName& name, Color color)
{
  DrawButton(canvas, x, center_y, name.button);
  canvas.DrawTextIn({x + GetButtonWidth(name.button) + BUTTON_GAP, center_y, 0, 0}, name.name,
                    Font::Small, color);
}

// Where the names of buttons are in the bottom line: spread over its whole width. A button without
// a name is left out, and the others stay where they are.
template <typename F>
void ForEachFooterButton(std::span<const ButtonName> names, F f)
{
  int free = FOOTER.width - 2 * MARGIN;
  for (const ButtonName& name : names)
    free -= GetButtonNameWidth(name);
  int x = FOOTER.x + MARGIN;
  for (size_t i = 0; i < names.size(); ++i)
  {
    if (!names[i].name.empty())
      f(i, x);
    x += GetButtonNameWidth(names[i]);
    if (names.size() > 1)
      x += free / static_cast<int>(names.size() - 1);
  }
}

void DrawFooter(Canvas& canvas, std::span<const ButtonName> names)
{
  canvas.FillRect(FOOTER, Theme::PANEL);
  ForEachFooterButton(names, [&](size_t i, int x) {
    DrawButtonName(canvas, x, FOOTER.CenterY(), names[i], Theme::TEXT);
  });
}

struct ListButtonName
{
  ButtonName name;
  ListButton button;
};
constexpr std::array GAME_LIST_BUTTONS{
    ListButtonName{{"A", "Start"}, ListButton::Start},
    ListButtonName{{"X", "Settings"}, ListButton::Settings},
    ListButtonName{{"START", "Exit"}, ListButton::Exit},
};
constexpr std::array NO_GAMES_BUTTONS{
    ListButtonName{{"Y", "Look again"}, ListButton::LookAgain},
    ListButtonName{{"X", "Settings"}, ListButton::Settings},
    ListButtonName{{"START", "Exit"}, ListButton::Exit},
};
std::array<ListButtonName, 2> GetSettingsButtons(const Setting& selected)
{
  return {ListButtonName{{"A", selected.action}, ListButton::Change},
          ListButtonName{{"B", "Back"}, ListButton::Back}};
}

template <size_t N>
std::array<ButtonName, N> GetNames(const std::array<ListButtonName, N>& buttons)
{
  std::array<ButtonName, N> names;
  std::ranges::transform(buttons, names.begin(), &ListButtonName::name);
  return names;
}

std::optional<size_t> FindFooterButton(std::span<const ButtonName> names, int x, int y)
{
  if (!FOOTER.Contains(x, y))
    return std::nullopt;
  std::optional<size_t> result;
  ForEachFooterButton(names, [&](size_t i, int button_x) {
    if (x >= button_x - MARGIN && x < button_x + GetButtonNameWidth(names[i]) + MARGIN)
      result = i;
  });
  return result;
}

template <size_t N>
std::optional<ListButton> FindListButton(const std::array<ListButtonName, N>& buttons, int x, int y)
{
  const std::optional<size_t> index = FindFooterButton(GetNames(buttons), x, y);
  return index ? std::optional(buttons[*index].button) : std::nullopt;
}

// --- Parts of the screens ---

Rect GetBounds(const Canvas& canvas)
{
  return {0, 0, canvas.GetWidth(), canvas.GetHeight()};
}

// The top screen's background, and its first line.
void DrawSea(Canvas& canvas, std::string_view title, std::string_view note)
{
  canvas.FillGradient(GetBounds(canvas), Theme::SKY, Theme::SEA);
  for (int x = 0; x < canvas.GetWidth(); ++x)
  {
    const auto draw_wave = [&](float middle, float height, float speed, float start) {
      canvas.FillColumn(x, middle + height * std::sin(x * speed + start), canvas.GetHeight(),
                        Theme::WAVE.Fade(22));
    };
    draw_wave(180, 9, 0.0157f, 0.4f);
    draw_wave(197, 7, 0.0204f, 2.9f);
    draw_wave(214, 5, 0.0251f, 5.1f);
  }

  constexpr int CENTER_Y = 19;
  canvas.DrawLogo(29, CENTER_Y, LogoSize::Small, Theme::WHITE);
  canvas.DrawTextIn({51, CENTER_Y, 0, 0}, title, Font::Strong, Theme::WHITE);
  canvas.DrawTextIn({canvas.GetWidth() - MARGIN, CENTER_Y, 0, 0}, note, Font::Body,
                    Theme::WHITE.Fade(85), Align::Right);
}

void DrawScrollBar(Canvas& canvas, const ScrollList& list)
{
  const std::optional<ScrollList::Handle> handle = list.GetHandle();
  if (!handle)
    return;
  constexpr int WIDTH = 3;
  const Rect& area = list.GetArea();
  canvas.FillRoundedRect({area.Right() - WIDTH - 2,
                          area.y + static_cast<int>(handle->position * area.height), WIDTH,
                          static_cast<int>(handle->length * area.height)},
                         WIDTH / 2, Theme::PANEL_BRIGHT);
}

// Calls a function for each row that can be seen, with the rectangle for what's in it.
template <typename F>
void DrawRows(Canvas& canvas, const ScrollList& list, F draw_row)
{
  canvas.SetClip(list.GetArea());
  for (size_t i = list.GetFirstVisible(); i < list.GetVisibleEnd(); ++i)
  {
    const Rect card = list.GetRow(i).Shrink(8, 2);
    const bool is_selected = i == list.GetSelected();
    if (is_selected)
    {
      canvas.FillRoundedRect(card, RADIUS, Theme::ACCENT.Fade(25));
      canvas.DrawRoundedFrame(card, RADIUS, 1, Theme::ACCENT);
    }
    draw_row(i, card, is_selected);
  }
  canvas.ResetClip();
  DrawScrollBar(canvas, list);
}

std::string_view GetPlatformName(std::string_view platform)
{
  if (platform == "GC")
    return "GameCube";
  if (platform == "DOL")
    return "Homebrew";
  if (platform == "?")
    return "Can't be read";
  return platform;
}

// "GameCube  •  USA  •  1.3 GB"
std::string Join(std::initializer_list<std::string_view> parts)
{
  std::string text;
  for (const std::string_view part : parts)
  {
    if (part.empty())
      continue;
    if (!text.empty())
      text += "  •  ";
    text += part;
  }
  return text;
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

// A game's own picture, or the name of its console if it has none.
void DrawBanner(Canvas& canvas, const Rect& rect, int radius, const Image& banner,
                std::string_view platform, Font font, Color background)
{
  canvas.FillRoundedRect(rect, radius, background);
  if (!banner.IsEmpty())
    canvas.DrawImage(rect, radius, banner);
  else
    canvas.DrawTextIn(rect, platform, font, Theme::WHITE.Fade(70), Align::Center);
}
}  // namespace

std::optional<ListButton> FindGameListButton(int x, int y)
{
  return FindListButton(GAME_LIST_BUTTONS, x, y);
}

std::optional<ListButton> FindNoGamesButton(int x, int y)
{
  return FindListButton(NO_GAMES_BUTTONS, x, y);
}

std::optional<ListButton> FindSettingsButton(const Setting& selected, int x, int y)
{
  return FindListButton(GetSettingsButtons(selected), x, y);
}

void DrawGamePage(Canvas& canvas, const GameList::Entry& game, std::string_view note)
{
  DrawSea(canvas, "Dolphin3DS", note);

  // GameCube banners have 96x32 pixels, and those of Wii games 192x64.
  constexpr Rect BANNER{(TOP_WIDTH - 240) / 2, 46, 240, 80};
  canvas.FillRoundedRect({BANNER.x - 3, BANNER.y - 3, BANNER.width + 6, BANNER.height + 6},
                         RADIUS + 3, Theme::WHITE.Fade(22));
  DrawBanner(canvas, BANNER, RADIUS, game.banner, GetPlatformName(game.platform), Font::Title,
             Theme::WHITE.Fade(12));

  const int center = canvas.GetWidth() / 2;
  const int max_width = canvas.GetWidth() - 4 * MARGIN;
  int maker_y = 177;
  if (GetTextWidth(game.title, Font::Title) <= max_width)
  {
    canvas.DrawText(center, 157, game.title, Font::Title, Theme::WHITE, Align::Center);
  }
  else
  {
    constexpr int MAX_LINES = 2;
    const int height = MAX_LINES * GetLineHeight(Font::Strong);
    canvas.DrawParagraph({center - max_width / 2, 130, max_width, height}, game.title, Font::Strong,
                         Theme::WHITE, Align::Center);
    maker_y = 183;
  }
  canvas.DrawText(center, maker_y, Shorten(game.maker, Font::Body, max_width), Font::Body,
                  Theme::WHITE.Fade(85), Align::Center);
  canvas.DrawText(center, 211,
                  Join({game.banner.IsEmpty() ? "" : GetPlatformName(game.platform), game.country,
                        DescribeSize(game.size)}),
                  Font::Body, Theme::WHITE, Align::Center);
  if (game.minutes_played > 0)
  {
    canvas.DrawText(center, 228, fmt::format("Played for {}", DescribeTime(game.minutes_played)),
                    Font::Small, Theme::WHITE.Fade(75), Align::Center);
  }
}

void DrawWelcome(Canvas& canvas, std::string_view note)
{
  DrawSea(canvas, "", note);
  canvas.DrawLogo(canvas.GetWidth() / 2, 96, LogoSize::Large, Theme::WHITE);
  canvas.DrawText(canvas.GetWidth() / 2, 168, "Dolphin3DS", Font::Title, Theme::WHITE,
                  Align::Center);
  canvas.DrawText(canvas.GetWidth() / 2, 187, "GameCube and Wii games on the New 3DS", Font::Body,
                  Theme::WHITE.Fade(85), Align::Center);
}

void DrawGameList(Canvas& canvas, std::span<const GameList::Entry> games, const ScrollList& list)
{
  canvas.FillRect(GetBounds(canvas), Theme::BACKGROUND);
  DrawRows(canvas, list, [&](size_t i, const Rect& card, bool is_selected) {
    const GameList::Entry& game = games[i];
    const Rect banner{card.x + 6, card.CenterY() - SMALL_BANNER_HEIGHT / 2, SMALL_BANNER_WIDTH,
                      SMALL_BANNER_HEIGHT};
    DrawBanner(canvas, banner, 4, game.small_banner, GetPlatformName(game.platform), Font::Small,
               Theme::PANEL_BRIGHT);
    const int x = banner.Right() + 10;
    const int max_width = card.Right() - x - 10;
    canvas.DrawText(x, card.CenterY() - 2, Shorten(game.title, Font::Strong, max_width),
                    Font::Strong, Theme::TEXT);
    const std::string description =
        Join({game.small_banner.IsEmpty() ? "" : GetPlatformName(game.platform), game.country,
              DescribeSize(game.size)});
    canvas.DrawText(x, card.CenterY() + 13, Shorten(description, Font::Small, max_width),
                    Font::Small, is_selected ? Theme::TEXT.Fade(80) : Theme::TEXT_SOFT);
  });
  DrawFooter(canvas, GetNames(GAME_LIST_BUTTONS));
}

void DrawNoGames(Canvas& canvas, std::string_view folder)
{
  DrawMessage(canvas, {.icon = Icon::Folder,
                       .color = Theme::ACCENT,
                       .title = "No games yet",
                       .text = "Copy GameCube and Wii games to this folder on the SD card:",
                       .details = folder});
  DrawFooter(canvas, GetNames(NO_GAMES_BUTTONS));
}

void DrawSettingPage(Canvas& canvas, const Setting& setting)
{
  DrawSea(canvas, "Settings", {});

  Rect area{2 * MARGIN, 44, canvas.GetWidth() - 4 * MARGIN, canvas.GetHeight() - 44 - MARGIN};
  canvas.DrawText(area.x, area.y + 18, setting.name, Font::Title, Theme::WHITE);
  area.y += 28;
  area.height -= 28;
  const int height =
      canvas.DrawParagraph(area, setting.description, Font::Body, Theme::WHITE.Fade(90)) + 10;
  area.y += height;
  area.height -= height;

  for (size_t i = 0; i < setting.choices.size(); ++i)
  {
    constexpr int ROW_HEIGHT = 32;
    const bool is_current = i == setting.current;
    const Rect row{area.x, area.y + static_cast<int>(i) * ROW_HEIGHT, area.width, ROW_HEIGHT - 3};
    canvas.FillRoundedRect(row, 6, is_current ? Theme::WHITE : Theme::WHITE.Fade(12));
    const Color color = is_current ? Theme::SEA : Theme::WHITE;
    canvas.DrawTextIn({row.x + 10, row.y, 0, row.height}, setting.choices[i].name, Font::Strong,
                      color);
    canvas.DrawTextIn({row.x, row.y, row.width - 10, row.height}, setting.choices[i].description,
                      Font::Small, color.Fade(85), Align::Right);
  }
}

void DrawSettings(Canvas& canvas, std::span<const Setting> settings, const ScrollList& list)
{
  canvas.FillRect(GetBounds(canvas), Theme::BACKGROUND);
  DrawRows(canvas, list, [&](size_t i, const Rect& card, bool is_selected) {
    const Setting& setting = settings[i];
    canvas.DrawIcon(card.x + 20, card.CenterY(), setting.icon, IconSize::Small,
                    is_selected ? Theme::ACCENT : Theme::TEXT_SOFT);
    canvas.DrawTextIn({card.x + 40, card.y, 0, card.height}, setting.name, Font::Strong,
                      Theme::TEXT);
    if (!setting.choices.empty())
    {
      canvas.DrawTextIn({card.x, card.y, card.width - 14, card.height},
                        setting.choices[setting.current].name, Font::Body,
                        is_selected ? Theme::ACCENT : Theme::TEXT_SOFT, Align::Right);
    }
  });
  DrawFooter(canvas, GetNames(GetSettingsButtons(settings[list.GetSelected()])));
}

// --- While a game runs ---

namespace
{
void DrawCard(Canvas& canvas, const Rect& rect)
{
  canvas.FillRoundedRect(rect, RADIUS, Theme::PANEL);
}

// The speed of the last minute, as a line.
void DrawHistory(Canvas& canvas, const Rect& rect, std::span<const u8> speeds)
{
  constexpr float MAX_SPEED = 100;
  const auto get_y = [&](float speed) {
    return rect.Bottom() - 1.5f - std::min(speed, MAX_SPEED) / MAX_SPEED * (rect.height - 3);
  };
  canvas.FillRect({rect.x, rect.Bottom() - 1, rect.width, 1}, Theme::PANEL_BRIGHT);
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
    canvas.FillColumn(x, y, rect.Bottom() - 1, Theme::ACCENT.Fade(14));
    canvas.FillColumn(x, top, static_cast<int>(std::ceil(bottom)), Theme::ACCENT.Fade(75));
    last_y = y;
  }
  canvas.FillCircle(rect.Right() - 2, static_cast<int>(std::lround(last_y)), 3, Theme::ACCENT);
}

struct BoostText
{
  std::string_view state;
  Color color;
  std::string text;
};

BoostText DescribeBoost(const GameStatus& status)
{
  switch (status.boost)
  {
  case Boost::Off:
    return {"Off", Theme::TEXT_SOFT, "Tap HOME to make the game faster."};
  case Boost::Watching:
    return {"Learning", Theme::WARNING, "The game stands still for some seconds."};
  case Boost::On:
    return {"On", Theme::GOOD,
            fmt::format("{}% less work in frames that you don't see.", status.boost_percent)};
  case Boost::NothingFound:
    return {"On", Theme::GOOD, "Nothing to leave out in this scene."};
  case Boost::Failed:
    return {"Off", Theme::BAD, "It doesn't work with this game."};
  case Boost::NeedsJit:
    return {"Off", Theme::TEXT_SOFT, "Only works with the JIT (see Settings)."};
  }
  return {};
}

// What the buttons are in Wii games, with the places of their names.
struct ButtonPlace
{
  int x;
  int line;
  ButtonName name;
};
constexpr std::array WII_BUTTONS{
    ButtonPlace{12, 0, {"X", "1"}},           ButtonPlace{12, 1, {"Y", "2"}},
    ButtonPlace{54, 0, {"START", "+"}},       ButtonPlace{54, 1, {"SELECT", "–"}},
    ButtonPlace{128, 0, {"L", "Z"}},          ButtonPlace{128, 1, {"R", "C"}},
    ButtonPlace{172, 0, {"ZR", "HOME"}},      ButtonPlace{172, 1, {"C-Stick", "Shake"}},
    ButtonPlace{12, 2, {"Touch", "Pointer"}}, ButtonPlace{128, 2, {"Circle Pad", "Nunchuk"}},
};

void DrawHeader(Canvas& canvas, const GameStatus& status)
{
  constexpr Rect HEADER{MARGIN, 0, BOTTOM_WIDTH - 2 * MARGIN, 34};
  const std::string_view platform = GetPlatformName(status.platform);
  const int platform_width = GetTextWidth(platform, Font::Small);
  canvas.DrawTextIn(HEADER, platform, Font::Small, Theme::TEXT_SOFT, Align::Right);
  canvas.DrawTextIn(HEADER,
                    Shorten(status.title, Font::Strong, HEADER.width - platform_width - MARGIN),
                    Font::Strong, Theme::TEXT);
}

void DrawGameButtons(Canvas& canvas, const GameStatus& status)
{
  const std::array buttons{ButtonName{"HOME", "Boost on or off"},
                           ButtonName{status.can_hold_home ? "Hold HOME" : "HOME twice", "Stop"}};
  DrawFooter(canvas, buttons);
}
}  // namespace

void DrawGameStatus(Canvas& canvas, const GameStatus& status)
{
  canvas.FillRect(GetBounds(canvas), Theme::BACKGROUND);
  DrawHeader(canvas, status);

  // Speed
  constexpr Rect SPEED{8, 34, 174, 106};
  DrawCard(canvas, SPEED);
  canvas.DrawText(SPEED.x + 12, SPEED.y + 18, "Speed", Font::Small, Theme::TEXT_SOFT);
  if (status.speed)
  {
    canvas.DrawText(SPEED.Right() - 12, SPEED.y + 18,
                    fmt::format("{} FPS", status.frames_per_second), Font::Small, Theme::TEXT_SOFT,
                    Align::Right);
  }
  if (!status.activity.empty())
  {
    canvas.DrawTextIn({SPEED.x + 12, SPEED.y + 22, 0, 50}, status.activity, Font::Title,
                      Theme::TEXT);
  }
  else
  {
    canvas.DrawText(SPEED.x + 11, SPEED.y + 69,
                    status.speed ? fmt::format("{}%", *status.speed) : "–", Font::Number,
                    Theme::TEXT);
  }
  DrawHistory(canvas, {SPEED.x + 12, SPEED.y + 77, SPEED.width - 24, 20}, status.speed_history);

  // Boost
  constexpr Rect BOOST{190, 34, 122, 106};
  const BoostText boost = DescribeBoost(status);
  DrawCard(canvas, BOOST);
  canvas.DrawText(BOOST.x + 12, BOOST.y + 18, "Boost", Font::Small, Theme::TEXT_SOFT);
  canvas.DrawIcon(BOOST.Right() - 18, BOOST.y + 14, Icon::Boost, IconSize::Small, boost.color);
  canvas.DrawTextIn({BOOST.x + 12, BOOST.y + 41, 0, 0}, boost.state, Font::Title, Theme::TEXT);
  canvas.DrawParagraph({BOOST.x + 12, BOOST.y + 58, BOOST.width - 18, 44}, boost.text, Font::Small,
                       Theme::TEXT_SOFT);

  // Controls, or what has gone wrong
  constexpr Rect LOWER{8, 146, BOTTOM_WIDTH - 16, 60};
  DrawCard(canvas, LOWER);
  if (!status.warning.empty())
  {
    canvas.DrawIcon(LOWER.x + 20, LOWER.y + 17, Icon::Warning, IconSize::Small, Theme::WARNING);
    canvas.DrawParagraph({LOWER.x + 36, LOWER.y + 9, LOWER.width - 48, LOWER.height - 12},
                         status.warning, Font::Small, Theme::TEXT);
  }
  else if (status.platform == "Wii")
  {
    for (const ButtonPlace& place : WII_BUTTONS)
      DrawButtonName(canvas, LOWER.x + place.x, LOWER.y + 12 + place.line * 18, place.name,
                     Theme::TEXT);
  }
  else
  {
    canvas.DrawTextIn({LOWER.x + 12, LOWER.y + 18, 0, 0},
                      "All buttons are where you'd expect them.", Font::Small, Theme::TEXT);
    DrawButtonName(canvas, LOWER.x + 12, LOWER.y + 41, {"ZL", "Z"}, Theme::TEXT);
    DrawButtonName(canvas, LOWER.x + 60, LOWER.y + 41, {"ZR", "Z"}, Theme::TEXT);
    DrawButtonName(canvas, LOWER.x + 108, LOWER.y + 41, {"Circle Pad", "Control Stick"},
                   Theme::TEXT);
  }
  DrawGameButtons(canvas, status);
}

void DrawGameDetails(Canvas& canvas, const GameStatus& status, std::span<const std::string> numbers,
                     std::span<const LogLine> log)
{
  canvas.FillRect(GetBounds(canvas), Theme::BACKGROUND);
  DrawHeader(canvas, status);

  const int line_height = GetLineHeight(Font::Small) - 1;
  const Rect card{8, 34, BOTTOM_WIDTH - 16,
                  (static_cast<int>(numbers.size()) + 1) * line_height + 9};
  DrawCard(canvas, card);
  const BoostText boost = DescribeBoost(status);
  std::string summary =
      !status.activity.empty() ? status.activity :
      status.speed ? fmt::format("Speed {}%, {} FPS", *status.speed, status.frames_per_second) :
                     "";
  int y = card.y + 13;
  canvas.DrawText(card.x + 8, y, summary, Font::Small, Theme::TEXT);
  canvas.DrawText(card.Right() - 8, y,
                  status.boost == Boost::On ? fmt::format("Boost: {}%", status.boost_percent) :
                                              fmt::format("Boost: {}", boost.state),
                  Font::Small, boost.color, Align::Right);
  for (const std::string& line : numbers)
  {
    y += line_height;
    canvas.DrawText(card.x + 8, y, line, Font::Small, Theme::TEXT_SOFT);
  }

  // The log, from the bottom up as far as there's room.
  const Rect area{MARGIN, card.Bottom() + 4, BOTTOM_WIDTH - 2 * MARGIN,
                  FOOTER.y - 2 - (card.Bottom() + 4)};
  canvas.SetClip(area);
  int bottom = area.Bottom();
  for (size_t i = log.size(); i > 0 && bottom > area.y; --i)
  {
    const LogLine& line = log[i - 1];
    const Color color = line.kind == LogLine::Kind::Error   ? Theme::BAD :
                        line.kind == LogLine::Kind::Warning ? Theme::WARNING :
                                                              Theme::TEXT_SOFT;
    bottom -= GetParagraphHeight(line.text, Font::Small, area.width);
    if (bottom < area.y && i != log.size())
      break;
    canvas.DrawParagraph({area.x, bottom, area.width, canvas.GetHeight()}, line.text, Font::Small,
                         color);
  }
  canvas.ResetClip();
  DrawGameButtons(canvas, status);
}

// --- Messages ---

void DrawMessage(Canvas& canvas, const Message& message)
{
  canvas.FillRect(GetBounds(canvas), Theme::BACKGROUND);
  const Rect area = GetBounds(canvas).Shrink(2 * MARGIN, 0);
  const auto draw_text = [&](int y, int height) {
    canvas.DrawParagraph({area.x, y, area.width, height}, message.text, Font::Body,
                         Theme::TEXT_SOFT, Align::Center);
  };
  if (message.details.empty())
  {
    canvas.DrawIcon(area.CenterX(), 72, message.icon, IconSize::Large, message.color);
    canvas.DrawText(area.CenterX(), 110, message.title, Font::Title, Theme::TEXT, Align::Center);
    draw_text(120, 80);
  }
  else
  {
    // The details can need a lot of room, so the icon is beside the title, and everything starts
    // further up the more there is.
    constexpr int HEADER_HEIGHT = 33;
    constexpr int ICON_WIDTH = 32;
    constexpr int SPACE = 8;
    const int text_height = std::min(GetParagraphHeight(message.text, Font::Body, area.width), 110);
    Rect card{SPACE, 0, canvas.GetWidth() - 2 * SPACE, 0};
    card.height =
        GetParagraphHeight(message.details, Font::Small, card.Shrink(10, SPACE).width) + 2 * SPACE;
    const int height = HEADER_HEIGHT + text_height + SPACE + card.height;
    int y = std::max((FOOTER.y - height) * 2 / 5, SPACE);

    const int x = area.CenterX() - (GetTextWidth(message.title, Font::Title) + ICON_WIDTH) / 2;
    canvas.DrawIcon(x + ICON_WIDTH / 2 - 5, y + 16, message.icon, IconSize::Large, message.color);
    canvas.DrawText(x + ICON_WIDTH, y + 23, message.title, Font::Title, Theme::TEXT);
    y += HEADER_HEIGHT;
    draw_text(y, text_height);
    card.y = y + text_height + SPACE;
    card.height = std::min(card.height, FOOTER.y - SPACE - card.y);
    DrawCard(canvas, card);
    canvas.DrawParagraph(card.Shrink(10, SPACE), message.details, Font::Small, Theme::TEXT);
  }
  if (!message.buttons.empty())
    DrawFooter(canvas, message.buttons);
}

void DrawBusyMessage(Canvas& canvas, const Message& message, u64 time_ms)
{
  DrawMessage(canvas, message);

  constexpr int WIDTH = 160;
  constexpr int HEIGHT = 6;
  constexpr int PART_WIDTH = 48;
  constexpr int ROUND_TIME_MS = 1600;
  // (There are no buttons here.)
  const Rect bar{(canvas.GetWidth() - WIDTH) / 2, FOOTER.CenterY() - HEIGHT / 2, WIDTH, HEIGHT};
  canvas.FillRoundedRect(bar, HEIGHT / 2, Theme::PANEL_BRIGHT);
  const int position = static_cast<int>(time_ms % ROUND_TIME_MS);
  canvas.SetClip(bar);
  canvas.FillRoundedRect({bar.x - PART_WIDTH + (WIDTH + PART_WIDTH) * position / ROUND_TIME_MS,
                          bar.y, PART_WIDTH, HEIGHT},
                         HEIGHT / 2, Theme::ACCENT);
  canvas.ResetClip();
}

std::optional<size_t> FindMessageButton(const Message& message, int x, int y)
{
  return FindFooterButton(message.buttons, x, y);
}
}  // namespace Dolphin3DS::UI
