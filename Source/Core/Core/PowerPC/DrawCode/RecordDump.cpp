// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <mbedtls/base64.h>
#include <zlib.h>

#include "Common/CTR/BackgroundLog.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Core/PowerPC/DrawCode/CallRecord.h"
#include "Core/PowerPC/DrawCode/Skipper.h"

namespace DrawCode
{
namespace
{
// Small numbers take less room: 7 bits in each byte, and the highest one says whether there are
// more.
void AddNumber(std::vector<u8>* data, u32 value)
{
  for (; value >= 0x80; value >>= 7)
    data->push_back(static_cast<u8>(value | 0x80));
  data->push_back(static_cast<u8>(value));
}

// For numbers that can be negative as well.
void AddDifference(std::vector<u8>* data, u32 value, u32 other)
{
  const s32 difference = static_cast<s32>(value - other);
  AddNumber(data, static_cast<u32>(difference << 1 ^ difference >> 31));
}
}  // namespace

// Tools/Dolphin3DS/draw-code.py reads this.
void LogRecording(const CallRecord::Recording& recording)
{
  const std::span<const CallRecord::Path> paths = recording.paths;
  const std::span<const CallRecord::Use> uses = recording.uses;
  const std::span<const CallRecord::CallSite> call_sites = recording.call_sites;
  std::vector<u8> data;
  data.reserve(paths.size() * 14 + uses.size() * 14 + call_sites.size() * 5);
  // (The first version had no number, but it always had paths.)
  constexpr u32 VERSION = 2;
  AddNumber(&data, 0);
  AddNumber(&data, VERSION);
  AddNumber(&data, recording.num_frames);
  AddNumber(&data, recording.is_incomplete);
  AddNumber(&data, static_cast<u32>(paths.size()));
  AddNumber(&data, static_cast<u32>(uses.size()));
  CallRecord::Path last_path;
  for (const CallRecord::Path& path : paths)
  {
    AddDifference(&data, path.function / 4, last_path.function / 4);
    AddDifference(&data, path.parent, last_path.parent);
    AddNumber(&data, path.instructions);
    AddNumber(&data, path.calls);
    AddNumber(&data, path.thread);
    AddNumber(&data, path.flags);
    AddNumber(&data, path.frames);
    AddNumber(&data, path.drawn_frames);
    AddNumber(&data, static_cast<u32>(path.side_effect));
    if (path.side_effect != CallRecord::SideEffect::None)
      AddDifference(&data, path.side_effect_pc / 4, path.function / 4);
    last_path = path;
  }
  CallRecord::Use last_use;
  for (const CallRecord::Use& use : uses)
  {
    AddDifference(&data, use.from, last_use.from);
    AddDifference(&data, use.to, last_use.to);
    AddDifference(&data, use.also, last_use.also);
    AddNumber(&data, static_cast<u32>(use.kind) << 1 | (use.is_address ? 1 : 0));
    AddDifference(&data, use.word, last_use.word);
    AddDifference(&data, use.reader_pc / 4, paths[use.to].function / 4);
    last_use = use;
  }
  AddNumber(&data, static_cast<u32>(call_sites.size()));
  CallRecord::CallSite last_site;
  for (const CallRecord::CallSite& site : call_sites)
  {
    AddDifference(&data, site.return_address / 4, last_site.return_address / 4);
    AddDifference(&data, site.path, last_site.path);
    AddNumber(&data, site.through_pointer);
    last_site = site;
  }

  constexpr int LEVEL = 3;
  uLongf size = compressBound(static_cast<uLong>(data.size()));
  std::vector<u8> compressed(size);
  if (compress2(compressed.data(), &size, data.data(), static_cast<uLong>(data.size()), LEVEL) !=
      Z_OK)
  {
    return;
  }
  compressed.resize(size);

  constexpr size_t BYTES_PER_LINE = 2400;
  std::string line(BYTES_PER_LINE / 3 * 4 + 1, '\0');
  for (size_t i = 0; i < compressed.size(); i += BYTES_PER_LINE)
  {
    size_t length = 0;
    mbedtls_base64_encode(reinterpret_cast<u8*>(line.data()), line.size(), &length,
                          compressed.data() + i, std::min(BYTES_PER_LINE, compressed.size() - i));
    Common::CTR::BackgroundLog::Write(
        Common::Log::LogType::POWERPC,
        fmt::format("Drawing code, data: {}", std::string_view(line).substr(0, length)));
  }
}
}  // namespace DrawCode
