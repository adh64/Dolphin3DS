// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/BackgroundFile.h"

#include <chrono>
#include <cstddef>
#include <utility>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Cores.h"
#include "Common/FileUtil.h"
#include "Common/IOFile.h"
#include "Common/MsgHandler.h"

namespace Common::CTR
{
namespace
{
constexpr size_t STACK_SIZE = 64 * 1024;
// Everything else on that core is more urgent.
constexpr int PRIORITY = 0x34;

constexpr std::chrono::milliseconds QUIET_TIME(300);
constexpr std::chrono::seconds MAX_DELAY(2);
}  // namespace

BackgroundFile::BackgroundFile(std::string path) : m_path(std::move(path))
{
}

BackgroundFile::~BackgroundFile()
{
  {
    std::lock_guard lk(m_lock);
    m_is_ending = true;
  }
  m_changed.Set();
  WaitForThread();
}

void BackgroundFile::Replace(std::vector<u8> contents)
{
  {
    std::lock_guard lk(m_lock);
    m_unwritten = std::move(contents);
    if (m_thread && !m_is_thread_done)
    {
      m_changed.Set();
      return;
    }
  }
  WaitForThread();
  m_is_thread_done = false;
  m_thread = threadCreate([](void* file) { static_cast<BackgroundFile*>(file)->Run(); }, this,
                          STACK_SIZE, PRIORITY, GetHelperCore(), false);
  // There may be no memory for it.
  if (!m_thread)
    WriteNow(std::exchange(m_unwritten, {}));
}

void BackgroundFile::WaitForThread()
{
  if (!m_thread)
    return;
  threadJoin(m_thread, U64_MAX);
  threadFree(m_thread);
  m_thread = nullptr;
}

void BackgroundFile::Run()
{
  using Clock = std::chrono::steady_clock;
  std::unique_lock lk(m_lock);
  while (!m_unwritten.empty())
  {
    const Clock::time_point latest_time = Clock::now() + MAX_DELAY;
    bool has_changed = true;
    while (has_changed && !m_is_ending && Clock::now() < latest_time)
    {
      lk.unlock();
      has_changed = m_changed.WaitFor(QUIET_TIME);
      lk.lock();
    }
    const std::vector<u8> contents = std::exchange(m_unwritten, {});
    lk.unlock();
    WriteNow(contents);
    lk.lock();
  }
  m_is_thread_done = true;
}

void BackgroundFile::WriteNow(const std::vector<u8>& contents) const
{
  const std::string temp_path = File::GetTempFilenameForAtomicWrite(m_path);
  {
    // This temporary file must be closed before it can be renamed.
    File::IOFile file{temp_path, "wb"};
    if (!file.WriteBytes(contents.data(), contents.size()))
    {
      PanicAlertFmt("{} can't be written", temp_path);
      return;
    }
  }
  if (!File::Rename(temp_path, m_path))
    PanicAlertFmt("{} can't be renamed", temp_path);
}
}  // namespace Common::CTR
