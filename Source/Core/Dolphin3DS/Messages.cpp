// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Messages.h"

#include <algorithm>
#include <array>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>

#include <fmt/format.h>

#include "Common/CTR/CTRInclude.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/Logging/LogManager.h"

namespace Dolphin3DS::Messages
{
namespace
{
using Kind = UI::LogLine::Kind;

// As many as fit on the screen, more or less.
constexpr size_t MAX_LINES = 8;
constexpr size_t MAX_ALERTS = 3;
constexpr size_t MAX_LENGTH = 160;
constexpr u64 PROBLEM_TIME_MS = 15'000;

// Errors of these types are about Dolphin on this 3DS. The others are about what a game does, which
// is rarely a problem: each Wii game causes some when it starts.
constexpr std::array<std::string_view, 4> PROBLEM_TYPES{"Audio", "COMMON", "JIT", "Video"};

struct Line
{
  Kind kind;
  std::string text;
  int count;  // how often it came in a row
};

// Recursive: when memory runs out in here, the same thread reports that.
std::recursive_mutex s_lock;
std::deque<Line> s_lines;
std::deque<std::string> s_alerts;
std::string s_problem;
u64 s_problem_time = 0;

void SetProblem(std::string_view text)
{
  std::lock_guard lk(s_lock);
  s_problem = text;
  s_problem_time = osGetTime();
}

void AddLine(Kind kind, std::string text)
{
  std::lock_guard lk(s_lock);
  if (!s_lines.empty() && s_lines.back().text == text)
  {
    ++s_lines.back().count;
    return;
  }
  if (s_lines.size() == MAX_LINES)
    s_lines.pop_front();
  s_lines.push_back({.kind = kind, .text = std::move(text), .count = 1});
}

class LogListener final : public Common::Log::LogListener
{
public:
  void Log(Common::Log::LogLevel level, const char* raw) override
  {
    // LogManager formats "MM:SS:mmm Source/File.cpp:123 E[TYPE]: message\n". Keep the type and
    // the message; leave anything else as it is.
    std::string_view text(raw);
    while (text.ends_with('\n') || text.ends_with('\r'))
      text.remove_suffix(1);
    std::string_view type;
    const size_t close = text.find("]: ");
    const size_t open = close == text.npos ? text.npos : text.rfind('[', close);
    if (open != text.npos)
    {
      type = text.substr(open + 1, close - open - 1);
      text.remove_prefix(close + 3);
    }
    // The game's own debug output, every file it opens, the buttons, the JIT's profile, what a
    // picture is made of, what happened when and which code only draws: plentiful, and only of use
    // in the log.
    if (type.starts_with("OSREPORT") || type == "FileMon" || text.starts_with("Input: ") ||
        text.starts_with("Profile: ") || text.starts_with("Picture: ") ||
        text.starts_with("Trace: ") || text.starts_with("Drawing code"))
    {
      return;
    }

    text = text.substr(0, MAX_LENGTH);
    if (level == Common::Log::LogLevel::LERROR && std::ranges::contains(PROBLEM_TYPES, type))
      SetProblem(text);
    AddLine(level == Common::Log::LogLevel::LERROR   ? Kind::Error :
            level == Common::Log::LogLevel::LWARNING ? Kind::Warning :
                                                       Kind::Note,
            type.empty() ? std::string(text) : fmt::format("{}: {}", type, text));
  }
};
}  // namespace

void ListenToLog()
{
  auto* const log_manager = Common::Log::LogManager::GetInstance();
  log_manager->RegisterListener(Common::Log::LogListener::CONSOLE_LISTENER,
                                std::make_unique<LogListener>());
  log_manager->EnableListener(Common::Log::LogListener::CONSOLE_LISTENER, true);
}

void AddAlert(std::string text)
{
  // (It's in the log, too, so there's a line for it already.)
  SetProblem(text);
  std::lock_guard lk(s_lock);
  if (s_alerts.size() == MAX_ALERTS)
    s_alerts.pop_front();
  s_alerts.push_back(std::move(text));
}

std::vector<UI::LogLine> GetLines()
{
  std::lock_guard lk(s_lock);
  std::vector<UI::LogLine> lines;
  lines.reserve(s_lines.size());
  for (const Line& line : s_lines)
  {
    lines.push_back({.kind = line.kind,
                     .text = line.count == 1 ?
                                 line.text :
                                 fmt::format("{} ({} times)", line.text, line.count)});
  }
  return lines;
}

std::string GetNewestProblem()
{
  std::lock_guard lk(s_lock);
  return osGetTime() - s_problem_time < PROBLEM_TIME_MS ? s_problem : std::string();
}

std::string GetAlerts()
{
  std::lock_guard lk(s_lock);
  std::string text;
  for (const std::string& alert : s_alerts)
  {
    text += alert;
    text += '\n';
  }
  return text;
}

void Clear()
{
  std::lock_guard lk(s_lock);
  s_lines.clear();
  s_alerts.clear();
  s_problem.clear();
  s_problem_time = 0;
}
}  // namespace Dolphin3DS::Messages
