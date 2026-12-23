// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/BackgroundLog.h"

#include <cstddef>
#include <deque>
#include <mutex>
#include <utility>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Cores.h"
#include "Common/Event.h"

namespace Common::CTR::BackgroundLog
{
namespace
{
constexpr size_t STACK_SIZE = 64 * 1024;
// Everything else on that core is more important.
constexpr int PRIORITY = 0x34;

struct Message
{
  Log::LogType type;
  std::string text;
};

Thread s_thread = nullptr;
std::mutex s_lock;
std::deque<Message> s_messages;
bool s_is_stopping = false;
Event s_changed;

void WriteNow(const Message& message)
{
  GENERIC_LOG_FMT(message.type, Log::LogLevel::LNOTICE, "{}", message.text);
}

void WriteMessages(void*)
{
  while (true)
  {
    Message message;
    {
      std::unique_lock lk(s_lock);
      if (s_messages.empty())
      {
        if (s_is_stopping)
          return;
        lk.unlock();
        s_changed.Wait();
        continue;
      }
      message = std::move(s_messages.front());
      s_messages.pop_front();
    }
    WriteNow(message);
  }
}
}  // namespace

void Start()
{
  if (s_thread)
    return;
  s_is_stopping = false;
  s_thread = threadCreate(WriteMessages, nullptr, STACK_SIZE, PRIORITY, GetHelperCore(), false);
  if (!s_thread)
    WARN_LOG_FMT(COMMON, "The thread that writes reports didn't start");
}

void Stop()
{
  if (!s_thread)
    return;
  {
    std::lock_guard lk(s_lock);
    s_is_stopping = true;
  }
  s_changed.Set();
  threadJoin(s_thread, U64_MAX);
  threadFree(s_thread);
  s_thread = nullptr;
}

void Write(Log::LogType type, std::string text)
{
  Message message{type, std::move(text)};
  if (!s_thread)
  {
    WriteNow(message);
    return;
  }
  {
    std::lock_guard lk(s_lock);
    s_messages.push_back(std::move(message));
  }
  s_changed.Set();
}
}  // namespace Common::CTR::BackgroundLog
