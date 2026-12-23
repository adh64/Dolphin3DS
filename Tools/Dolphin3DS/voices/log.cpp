// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/Logging/Log.h"
namespace Common::Log
{
void GenericLogFmtImpl(LogLevel, LogType, const char*, int, fmt::string_view,
                       const fmt::format_args&)
{
}
}  // namespace Common::Log
