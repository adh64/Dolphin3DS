// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

namespace Dolphin3DS::Frontend
{
bool IsMenuOpen();
void RequestStop();
void SetStatusLine(const std::string& line);
}  // namespace Dolphin3DS::Frontend
