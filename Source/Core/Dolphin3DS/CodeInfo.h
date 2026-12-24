// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "Common/CommonTypes.h"

// About the app's own code, for reports about problems.
namespace Dolphin3DS::CodeInfo
{
// Tells builds apart. Tools/Dolphin3DS/code-checksum.py gets the same number from an .elf file. The
// first call goes through all of the code, which takes a moment.
u32 GetChecksum();

// Where the functions whose data is on a stack were called from, the innermost first. `stack` is
// where the search begins. arm-none-eabi-addr2line finds out what's at these addresses. (Some of
// them can be left over from earlier calls.)
std::string DescribeCalls(const u32* stack);
}  // namespace Dolphin3DS::CodeInfo
