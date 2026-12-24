// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Nintendo 3DS: a file that's always replaced as a whole. A thread on another core does that once
// nothing has changed for a moment, as each time takes the SD card about a tenth of a second.

#pragma once

#include <mutex>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/Event.h"

struct Thread_tag;

namespace Common::CTR
{
class BackgroundFile final
{
public:
  explicit BackgroundFile(std::string path);
  // Returns when everything is written.
  ~BackgroundFile();
  BackgroundFile(const BackgroundFile&) = delete;
  BackgroundFile(BackgroundFile&&) = delete;
  BackgroundFile& operator=(const BackgroundFile&) = delete;
  BackgroundFile& operator=(BackgroundFile&&) = delete;

  // What hasn't been written yet is never written then. `contents` can't be empty.
  void Replace(std::vector<u8> contents);

private:
  void Run();
  void WriteNow(const std::vector<u8>& contents) const;
  void WaitForThread();

  const std::string m_path;
  std::mutex m_lock;
  // Empty if everything is written.
  std::vector<u8> m_unwritten;
  bool m_is_ending = false;
  Event m_changed;
  // It only exists while there's something to write, because of its stack.
  Thread_tag* m_thread = nullptr;
  bool m_is_thread_done = false;
};
}  // namespace Common::CTR
