// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Puts the app that came with the .firm where it belongs.

#pragma once

#include "Cpu.h"

namespace Firm
{
// Returns where the app starts, or 0 if something is wrong with its file.
u32 LoadApp();
}  // namespace Firm
