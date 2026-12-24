// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The rest of Dolphin that the command code calls. What the game (or the screen) would notice is
// recorded.
#include "test.h"

#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Common/Timer.h"
#include "Core/DolphinAnalytics.h"
#include "Core/FifoPlayer/FifoPlayer.h"
#include "Core/FifoPlayer/FifoRecorder.h"
#include "Core/HW/VideoInterface.h"
#include "Core/System.h"
#include "VideoCommon/AbstractFramebuffer.h"
#include "VideoCommon/AbstractGfx.h"
#include "VideoCommon/AbstractPipeline.h"
#include "VideoCommon/AbstractShader.h"
#include "VideoCommon/AbstractStagingTexture.h"
#include "VideoCommon/AbstractTexture.h"
#include "VideoCommon/AsyncShaderCompiler.h"
#include "VideoCommon/BPFunctions.h"
#include "VideoCommon/BoundingBox.h"
#include "VideoCommon/CommandProcessor.h"
#include "VideoCommon/FramebufferManager.h"
#include "VideoCommon/GeometryShaderManager.h"
#include "VideoCommon/NativeVertexFormat.h"
#include "VideoCommon/PerfQueryBase.h"
#include "VideoCommon/PixelEngine.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/RenderState.h"
#include "VideoCommon/Statistics.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VertexShaderManager.h"
#include "VideoCommon/VideoConfig.h"

Statistics g_stats;
BackendInfo g_backend_info;
VideoConfig g_Config;
VideoConfig g_ActiveConfig;
std::unique_ptr<VertexManagerBase> g_vertex_manager;
std::unique_ptr<TextureCacheBase> g_texture_cache;
std::unique_ptr<FramebufferManager> g_framebuffer_manager;
std::unique_ptr<BoundingBox> g_bounding_box;
std::unique_ptr<VideoCommon::Presenter> g_presenter;

namespace
{
class TestQuery : public PerfQueryBase
{
public:
  void ResetQuery() override { Record({EVENT_RESET_QUERY}); }
};
}  // namespace
bool PerfQueryBase::ShouldEmulate()
{
  return true;
}
std::unique_ptr<PerfQueryBase> g_perf_query = std::make_unique<TestQuery>();

void VertexManagerBase::Flush()
{
}
void TextureCacheBase::FlushEFBCopies()
{
}
void TextureCacheBase::FlushStaleBinds()
{
}
void FramebufferManager::InvalidatePeekCache(bool)
{
}
void FramebufferManager::RefreshPeekCache()
{
}
FramebufferCopyResolvedData
TextureCacheBase::ResolveFramebufferCopyData(const FramebufferCopyRawData&)
{
  return {};
}
void TextureCacheBase::CopyRenderTargetToTexture(FramebufferCopyResolvedData&)
{
  Record({EVENT_COPY});
}
void BoundingBox::Enable(PixelShaderManager&)
{
}
void BoundingBox::Disable(PixelShaderManager&)
{
}
void BoundingBox::Set(u32 index, u16 value)
{
  Record({EVENT_BBOX, index, u32(value)});
}
void PixelEngine::PixelEngineManager::SetFinish(int cycles, u32)
{
  Record({EVENT_FINISH, EventTime(cycles)});
}
void PixelEngine::PixelEngineManager::OnCommandsRead()
{
}
void PixelEngine::PixelEngineManager::ForgetEarlyFinish()
{
}
void PixelEngine::PixelEngineManager::SetToken(u16 token, bool interrupt, int cycles, u32)
{
  Record({EVENT_TOKEN, token, interrupt, EventTime(cycles)});
}
namespace BPFunctions
{
void FlushPipeline()
{
}
void SetGenerationMode()
{
}
void SetScissorAndViewport(FramebufferManager*, ScissorPos, ScissorPos, ScissorOffset, Viewport)
{
}
void SetDepthMode()
{
}
void SetBlendMode()
{
}
bool ClearScreen(FramebufferManager*, const MathUtil::Rectangle<int>&, bool, bool, bool,
                 PixelFormat, u32 ar, u32 gb, u32 z)
{
  Record({EVENT_CLEAR, ar, gb, z});
  return true;
}
void OnPixelFormatChange(FramebufferManager*, PixelFormat format, DepthFormat depth)
{
  Record({EVENT_FORMAT, u32(format), u32(depth)});
}
}  // namespace BPFunctions
void CommandProcessor::CommandProcessorManager::HandleUnknownOpcode(u8 opcode, const u8*, bool)
{
  Record({EVENT_UNKNOWN, opcode});
}
void FifoRecorder::UseMemory(u32, u32, MemoryUpdate::Type, bool)
{
}
void FifoRecorder::WriteGPCommand(const u8*, u32)
{
}
bool FifoPlayer::IsRunningWithFakeVideoInterfaceUpdates() const
{
  return false;
}
DolphinAnalytics& DolphinAnalytics::Instance()
{
  return *reinterpret_cast<DolphinAnalytics*>(1);
}
void DolphinAnalytics::ReportGameQuirk(GameQuirk)
{
}
namespace Common
{
namespace Log
{
void GenericLogFmtImpl(LogLevel, LogType, const char*, int, fmt::string_view,
                       const fmt::format_args&)
{
}
}  // namespace Log
bool MsgAlertFmtImpl(bool, MsgType, Log::LogType, const char*, int, fmt::string_view format,
                     const fmt::format_args&)
{
  // Random state doesn't match between CP and XF, and the new reader doesn't set up shader
  // constants.
  const std::string_view text(format.data(), format.size());
  if (text.find("Mismatched") == text.npos && text.find("Invalid ztex format") == text.npos)
  {
    if (std::getenv("SHOW_ALERTS"))
      printf("alert: %.*s\n", int(format.size()), format.data());
    Record({EVENT_ALERT});
  }
  return true;
}
}  // namespace Common
u64 Common::Timer::NowUs()
{
  return 0;
}
void Statistics::SwapDL()
{
}
void BlendingState::Generate(const BPMemory&)
{
}

// Only makes vertex formats.
AbstractGfx::AbstractGfx()
{
}
void AbstractGfx::BeginUtilityDrawing()
{
}
void AbstractGfx::EndUtilityDrawing()
{
}
void AbstractGfx::SetFramebuffer(AbstractFramebuffer*)
{
}
void AbstractGfx::SetAndDiscardFramebuffer(AbstractFramebuffer*)
{
}
void AbstractGfx::SetAndClearFramebuffer(AbstractFramebuffer*, const ClearColor&, float)
{
}
void AbstractGfx::ClearRegion(const MathUtil::Rectangle<int>&, bool, bool, bool, u32, u32)
{
}
void AbstractGfx::ScaleTexture(AbstractFramebuffer*, const MathUtil::Rectangle<int>&,
                               const AbstractTexture*, const MathUtil::Rectangle<int>&)
{
}
std::unique_ptr<VideoCommon::AsyncShaderCompiler> AbstractGfx::CreateAsyncShaderCompiler()
{
  return {};
}
void AbstractGfx::OnConfigChanged(u32)
{
}
namespace
{
class TestGfx final : public AbstractGfx
{
public:
  bool IsHeadless() const override { return true; }
  std::unique_ptr<AbstractTexture> CreateTexture(const TextureConfig&, std::string_view) override
  {
    return {};
  }
  std::unique_ptr<AbstractStagingTexture> CreateStagingTexture(StagingTextureType,
                                                               const TextureConfig&) override
  {
    return {};
  }
  std::unique_ptr<AbstractFramebuffer> CreateFramebuffer(AbstractTexture*, AbstractTexture*,
                                                         std::vector<AbstractTexture*>) override
  {
    return {};
  }
  std::unique_ptr<AbstractShader> CreateShaderFromSource(ShaderStage, std::string_view,
                                                         VideoCommon::ShaderIncluder*,
                                                         std::string_view) override
  {
    return {};
  }
  std::unique_ptr<AbstractShader> CreateShaderFromBinary(ShaderStage, const void*, size_t,
                                                         std::string_view) override
  {
    return {};
  }
  std::unique_ptr<NativeVertexFormat>
  CreateNativeVertexFormat(const PortableVertexDeclaration& d) override
  {
    return std::make_unique<NativeVertexFormat>(d);
  }
  std::unique_ptr<AbstractPipeline> CreatePipeline(const AbstractPipelineConfig&, const void*,
                                                   size_t) override
  {
    return {};
  }
  SurfaceInfo GetSurfaceInfo() const override { return {}; }
};
}  // namespace
std::unique_ptr<AbstractGfx> g_gfx = std::make_unique<TestGfx>();
