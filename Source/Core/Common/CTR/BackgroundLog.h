// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Nintendo 3DS: reports in the log. The SD card can take up to half a second for a long message, so
// a thread on another core writes them while the game goes on.

#pragma once

#include <string>

#include "Common/Logging/Log.h"

namespace Common::CTR::BackgroundLog
{
// Without the thread, Write() returns once the message is written.
void Start();
// Waits until everything is written.
void Stop();

// A message like those of NOTICE_LOG_FMT.
void Write(Log::LogType type, std::string text);
}  // namespace Common::CTR::BackgroundLog
