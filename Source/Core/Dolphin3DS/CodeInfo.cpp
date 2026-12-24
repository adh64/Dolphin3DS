// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/CodeInfo.h"

#include <cstdint>
#include <iterator>

#include <fmt/format.h>

#include "Common/CTR/CTRInclude.h"
#include "Common/Hash.h"

namespace Dolphin3DS::CodeInfo
{
namespace
{
MemInfo GetCode()
{
  MemInfo code{};
  PageInfo page{};
  svcQueryMemory(&code, &page, reinterpret_cast<uintptr_t>(&GetCode));
  return code;
}

// Whether the instruction before this address calls a function.
bool IsReturnAddress(const MemInfo& code, u32 address)
{
  if (address <= code.base_addr || address >= code.base_addr + code.size || address % 4 != 0)
    return false;
  const u32 instruction = *reinterpret_cast<const u32*>(uintptr_t{address - 4});
  const bool is_bl = (instruction & 0x0F000000) == 0x0B000000;
  const bool is_blx = (instruction & 0x0FFFFFF0) == 0x012FFF30;
  return is_bl || is_blx;
}
}  // namespace

u32 GetChecksum()
{
  static const u32 s_checksum = [] {
    const MemInfo code = GetCode();
    return Common::ComputeCRC32(reinterpret_cast<const u8*>(uintptr_t{code.base_addr}), code.size);
  }();
  return s_checksum;
}

std::string DescribeCalls(const u32* stack)
{
  // (Above the main thread's stack is the heap, so there's always something to read.)
  constexpr int MAX_WORDS = 512;
  constexpr int MAX_CALLS = 14;
  const MemInfo code = GetCode();
  std::string calls;
  int num_calls = 0;
  for (int i = 0; i < MAX_WORDS && num_calls < MAX_CALLS; ++i)
  {
    // The thread can go on at any time and change these.
    const u32 word = *const_cast<const volatile u32*>(stack + i);
    if (!IsReturnAddress(code, word))
      continue;
    fmt::format_to(std::back_inserter(calls), "{}{:x}", num_calls == 0 ? "" : " ", word);
    ++num_calls;
  }
  return calls;
}
}  // namespace Dolphin3DS::CodeInfo
