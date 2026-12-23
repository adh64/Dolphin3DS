// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// PC test: only the parts that the command code uses.
#pragma once
#include "Core/HW/Memmap.h"
class FifoPlayer;
class FifoRecorder;
class GeometryShaderManager;
class PixelShaderManager;
class VertexShaderManager;
class XFStateManager;
struct VideoEvents;
namespace CommandProcessor
{
class CommandProcessorManager;
}
namespace CoreTiming
{
class CoreTimingManager;
}
namespace Fifo
{
class FifoManager;
}
namespace PixelEngine
{
class PixelEngineManager;
}
namespace SystemTimers
{
class SystemTimersManager;
}
namespace VideoInterface
{
class VideoInterfaceManager;
}
namespace Core
{
class System
{
public:
  static System& GetInstance();
  Memory::MemoryManager& GetMemory() { return m_memory; }
#define PART(type, name)                                                                           \
  type& Get##name() { return *m_##name; }                                                          \
  type* m_##name = nullptr;
  PART(FifoPlayer, FifoPlayer)
  PART(FifoRecorder, FifoRecorder)
  PART(GeometryShaderManager, GeometryShaderManager)
  PART(PixelShaderManager, PixelShaderManager)
  PART(VertexShaderManager, VertexShaderManager)
  PART(XFStateManager, XFStateManager)
  PART(VideoEvents, VideoEvents)
  PART(CommandProcessor::CommandProcessorManager, CommandProcessor)
  PART(CoreTiming::CoreTimingManager, CoreTiming)
  PART(Fifo::FifoManager, Fifo)
  PART(PixelEngine::PixelEngineManager, PixelEngine)
  PART(SystemTimers::SystemTimersManager, SystemTimers)
  PART(VideoInterface::VideoInterfaceManager, VideoInterface)
  bool IsWii() const { return m_is_wii; }
  bool IsDualCoreMode() const { return true; }
  bool m_is_wii = false;
  Memory::MemoryManager m_memory;
};
}  // namespace Core
