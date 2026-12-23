// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/BottomScreen.h"

#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "Common/Logging/Log.h"
#include "Common/Logging/LogManager.h"

namespace Dolphin3DS::BottomScreen
{
namespace
{
constexpr int SCREEN_ROWS = 30;
// Rows are 1-based in libctru: the panel takes rows 1 to PANEL_ROWS, then a divider line.
constexpr int DIVIDER_ROW = PANEL_ROWS + 1;
constexpr int MESSAGES_FIRST_ROW = DIVIDER_ROW + 1;
constexpr size_t MAX_LOG_LINE = 3 * COLUMNS;

// Recursive: running out of memory while printing brings up the error screen on the same thread.
std::recursive_mutex s_lock;
PrintConsole* s_full = nullptr;
PrintConsole s_panel;
PrintConsole s_messages;
bool s_game_layout = false;
bool s_frozen = false;

std::string s_last_log_line;
unsigned s_log_repeats = 0;

PrintConsole* MessageConsole()
{
  return s_game_layout ? &s_messages : s_full;
}

void Write(PrintConsole* console, std::string_view text)
{
  consoleSelect(console);
  std::fwrite(text.data(), 1, text.size(), stdout);
  gfxFlushBuffers();
}

void FlushRepeatsLocked()
{
  if (s_log_repeats == 0)
    return;
  char line[48];
  std::snprintf(line, sizeof(line), "\x1b[90m  (repeated %u more times)\x1b[0m\n", s_log_repeats);
  s_log_repeats = 0;
  Write(MessageConsole(), line);
}

class ScreenLogListener final : public Common::Log::LogListener
{
public:
  void Log(Common::Log::LogLevel level, const char* raw) override
  {
    // LogManager formats "MM:SS:mmm Source/File.cpp:123 E[TYPE]: message\n". Keep the type and
    // the message; leave anything else as it is.
    std::string_view text(raw);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
      text.remove_suffix(1);
    std::string_view type;
    const size_t close = text.find("]: ");
    const size_t open = close == text.npos ? text.npos : text.rfind('[', close);
    if (open != text.npos && open >= 1)
    {
      type = text.substr(open + 1, close - open - 1);
      text.remove_prefix(close + 3);
    }
    // The game's own debug output, every file it opens, the JIT's profile, what a picture is made
    // of, what happened when and which code only draws: plentiful, and only of use in the log.
    if (type.starts_with("OSREPORT") || type == "FileMon" || text.starts_with("Profile: ") ||
        text.starts_with("Picture: ") || text.starts_with("Trace: ") ||
        text.starts_with("Drawing code"))
    {
      return;
    }

    std::lock_guard lk(s_lock);
    if (s_frozen || !s_full)
      return;

    std::string line;
    line.reserve(type.size() + text.size() + 16);
    if (!type.empty())
    {
      line.append(type);
      line.append(": ");
    }
    line.append(text.substr(0, MAX_LOG_LINE));
    if (line == s_last_log_line)
    {
      ++s_log_repeats;
      return;
    }
    FlushRepeatsLocked();
    s_last_log_line = line;

    const char* color = "\x1b[0m";
    if (level == Common::Log::LogLevel::LERROR)
      color = "\x1b[31m";
    else if (level == Common::Log::LogLevel::LWARNING)
      color = "\x1b[33m";
    Write(MessageConsole(), std::string(color) + line + "\x1b[0m\n");
  }
};
}  // namespace

void Initialize(PrintConsole* console)
{
  std::lock_guard lk(s_lock);
  s_full = console;
}

void InstallLogListener()
{
  auto* log_manager = Common::Log::LogManager::GetInstance();
  log_manager->RegisterListener(Common::Log::LogListener::CONSOLE_LISTENER,
                                std::make_unique<ScreenLogListener>());
  log_manager->EnableListener(Common::Log::LogListener::CONSOLE_LISTENER, true);
}

void Print(const std::string& text)
{
  std::lock_guard lk(s_lock);
  if (s_frozen || !s_full)
    return;
  FlushRepeatsLocked();
  Write(MessageConsole(), text);
}

void EnterGameLayout()
{
  std::lock_guard lk(s_lock);
  if (s_frozen || !s_full)
    return;
  s_log_repeats = 0;
  s_last_log_line.clear();

  consoleSelect(s_full);
  consoleClear();

  s_panel = *s_full;
  consoleSetWindow(&s_panel, 1, 1, COLUMNS, PANEL_ROWS);
  s_messages = *s_full;
  consoleSetWindow(&s_messages, 1, MESSAGES_FIRST_ROW, COLUMNS,
                   SCREEN_ROWS - MESSAGES_FIRST_ROW + 1);

  char divider[64];
  std::snprintf(divider, sizeof(divider), "\x1b[%d;1H\x1b[36m%s\x1b[0m", DIVIDER_ROW,
                std::string(COLUMNS, '-').c_str());
  Write(s_full, divider);
  s_game_layout = true;
}

void LeaveGameLayout()
{
  std::lock_guard lk(s_lock);
  if (s_frozen || !s_full)
    return;
  s_game_layout = false;
  s_log_repeats = 0;
  s_last_log_line.clear();
  consoleSelect(s_full);
  consoleClear();
  gfxFlushBuffers();
}

void SetPanelLine(int row, const std::string& text, const char* color)
{
  std::lock_guard lk(s_lock);
  if (s_frozen || !s_game_layout || row < 0 || row >= PANEL_ROWS)
    return;
  // Exactly one line: libctru only wraps when the next character arrives, so 40 fit.
  char line[COLUMNS + 48];
  std::snprintf(line, sizeof(line), "\x1b[%d;1H\x1b[2K%s%.*s\x1b[0m", row + 1, color ? color : "",
                COLUMNS, text.c_str());
  Write(&s_panel, line);
}

void ShowFinalScreen(const std::string& text)
{
  std::lock_guard lk(s_lock);
  if (s_frozen || !s_full)
    return;
  s_game_layout = false;
  consoleSelect(s_full);
  consoleClear();
  Write(s_full, text);
  s_frozen = true;
}
}  // namespace Dolphin3DS::BottomScreen
