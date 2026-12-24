// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/LogFile.h"

#include <fstream>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Cores.h"
#include "Common/Event.h"
#include "Common/FileUtil.h"
#include "Common/Flag.h"
#include "Common/Logging/Log.h"
#include "Common/Logging/LogManager.h"

namespace Dolphin3DS::LogFile
{
namespace
{
constexpr size_t STACK_SIZE = 64 * 1024;
// Everything else on that core is more urgent.
constexpr int PRIORITY = 0x34;
// How much to keep until there's a file. It's normally only a few lines.
constexpr size_t MAX_EARLY_TEXT = 32 * 1024;

class LogListener final : public Common::Log::LogListener
{
public:
  explicit LogListener(std::string path) : m_path(std::move(path)) {}

  ~LogListener() override
  {
    if (!m_thread)
      return;
    m_is_ending.Set();
    m_changed.Set();
    threadJoin(m_thread, U64_MAX);
    threadFree(m_thread);
  }

  // The thread begins with that.
  void DeleteOldFile()
  {
    std::lock_guard lk(m_lock);
    StartThread();
  }

  void Open()
  {
    std::lock_guard lk(m_lock);
    StartThread();
    m_is_open.Set();
    m_changed.Set();
  }

  void Log(Common::Log::LogLevel level, const char* text) override
  {
    // If memory runs out here, this thread gets here again to report that. So it can't have the
    // lock while it allocates memory.
    std::list<std::string> message;
    message.emplace_back(text);
    {
      std::lock_guard lk(m_lock);
      if (!m_thread || !m_is_open.IsSet())
      {
        m_early_text_size += message.front().size();
        if (m_early_text_size > MAX_EARLY_TEXT)
          return;
      }
      m_messages.splice(m_messages.end(), message);
    }
    m_changed.Set();
    if (level == Common::Log::LogLevel::LERROR)
      Open();
  }

private:
  void StartThread()
  {
    if (m_thread)
      return;
    // (If there's no memory for it, the next error or game tries again.)
    m_thread = threadCreate([](void* listener) { static_cast<LogListener*>(listener)->Run(); },
                            this, STACK_SIZE, PRIORITY, Common::CTR::GetHelperCore(), false);
  }

  void Run()
  {
    // It's about an earlier session.
    File::Delete(m_path, File::IfAbsentBehavior::NoConsoleWarning);
    while (!m_is_open.IsSet())
    {
      if (m_is_ending.IsSet())
        return;
      m_changed.Wait();
    }

    // (If this doesn't work, there's no log.)
    File::CreateFullPath(m_path);
    std::ofstream file;
    File::OpenFStream(file, m_path, std::ios::out | std::ios::trunc);
    while (true)
    {
      const bool is_ending = m_is_ending.IsSet();
      std::list<std::string> messages;
      {
        std::lock_guard lk(m_lock);
        messages.swap(m_messages);
      }
      for (const std::string& message : messages)
        file << message;
      file << std::flush;
      if (is_ending)
        return;
      m_changed.Wait();
    }
  }

  const std::string m_path;
  std::mutex m_lock;
  // Those that aren't in the file yet.
  std::list<std::string> m_messages;
  size_t m_early_text_size = 0;
  Thread m_thread = nullptr;
  Common::Event m_changed;
  Common::Flag m_is_open;
  Common::Flag m_is_ending;
};

// Belongs to Dolphin's LogManager.
LogListener* s_listener = nullptr;
}  // namespace

void ListenToLog()
{
  auto* const log_manager = Common::Log::LogManager::GetInstance();
  for (int type = 0; type < static_cast<int>(Common::Log::LogType::NUMBER_OF_LOGS); ++type)
    log_manager->SetEnable(static_cast<Common::Log::LogType>(type), true);
  auto listener = std::make_unique<LogListener>(File::GetUserPath(F_MAINLOG_IDX));
  s_listener = listener.get();
  log_manager->RegisterListener(Common::Log::LogListener::FILE_LISTENER, std::move(listener));
  log_manager->EnableListener(Common::Log::LogListener::FILE_LISTENER, true);
}

void DeleteOldFile()
{
  s_listener->DeleteOldFile();
}

void Open()
{
  s_listener->Open();
}
}  // namespace Dolphin3DS::LogFile
