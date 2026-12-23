// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>

#include "Common/CommonTypes.h"

// Memory for generated code.

namespace Common::CTR
{
// Makes whole pages of the application's memory executable as well (Luma3DS allows that), and
// checks that code in there runs, and that rewritten code runs in its new form. The memory at begin
// holds nothing afterwards. Returns false if that doesn't work.
bool MakeExecutable(u8* begin, size_t size);

// Makes code written to [begin, end) visible to instruction fetches on the current core. The others
// may go on with what was there before.
void FlushCode(const void* begin, const void* end);
// The same for single patched instructions (one per entry, each inside one 32-byte line).
void FlushCodeLines(u8* const* lines, size_t count);

// Calls generated code.
template <typename Result, typename... Args>
Result CallCode(const void* code, Args... args)
{
  return reinterpret_cast<Result (*)(Args...)>(const_cast<void*>(code))(args...);
}
}  // namespace Common::CTR
