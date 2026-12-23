// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Dolphin3DS: writes what happened in the last frames into dolphin.log.

#pragma once

#include <cstddef>
#include <string_view>
#include <vector>

#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/FrameTrace.h"

namespace Dolphin3DS::TraceReport
{
// The last things that happened, up to max_entries of them, the oldest first.
std::vector<FrameTrace::Entry> Take(size_t max_entries);

void Log(const std::vector<FrameTrace::Entry>& trace);

std::string_view GetName(FrameSkip::CpuWait reason);
}  // namespace Dolphin3DS::TraceReport
