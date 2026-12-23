// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What Mixer.cpp and MainSettings.cpp need of the rest of Dolphin, for the test of the sound
// output.
#include <string>

#include "AudioCommon/AudioCommon.h"
#include "AudioCommon/SurroundDecoder.h"
#include "AudioCommon/WaveFile.h"
#include "Common/Version.h"
#include "Core/Config/DefaultLocale.h"
#include "Core/Core.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "DiscIO/Enums.h"
#include "VideoCommon/VideoBackendBase.h"

Core::State g_state = Core::State::Running;

namespace Core
{
struct System::Impl
{
};
System::System() = default;
System::~System() = default;

State GetState(System&)
{
  return g_state;
}
}  // namespace Core

class DPL2FSDecoder
{
};

namespace AudioCommon
{
SurroundDecoder::SurroundDecoder(u32, u32)
{
}
SurroundDecoder::~SurroundDecoder() = default;

std::string GetDefaultSoundBackend()
{
  return {};
}

DPL2Quality GetDefaultDPL2Quality()
{
  return {};
}
}  // namespace AudioCommon

WaveFileWriter::WaveFileWriter() = default;
WaveFileWriter::~WaveFileWriter() = default;

const std::string& Common::GetScmUpdateTrackStr()
{
  static const std::string s_track;
  return s_track;
}

DiscIO::Region Config::GetDefaultRegion()
{
  return {};
}

PowerPC::CPUCore PowerPC::DefaultCPUCore()
{
  return CPUCore::Interpreter;
}

std::string VideoBackendBase::GetDefaultBackendConfigName()
{
  return {};
}
