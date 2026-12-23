// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the FIFO, the command processor, the pixel engine, the command reader and CoreTiming need of
// the rest of Dolphin, for the threaded test.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>

#include "Common/CommonTypes.h"

#define private public
#include "Core/HW/SystemTimers.h"
#undef private

#include "Common/CTR/BackgroundLog.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Core/AchievementManager.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/DolphinAnalytics.h"
#include "Core/FifoPlayer/FifoPlayer.h"
#include "Core/FifoPlayer/FifoRecorder.h"
#include "Core/HW/DVD/DVDThread.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/ProcessorInterface.h"
#include "Core/HW/VideoInterface.h"
#include "Core/Host.h"
#include "Core/PowerPC/JitInterface.h"
#include "Core/PowerPC/PowerPC.h"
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
#include "VideoCommon/Fifo.h"
#include "VideoCommon/FramebufferManager.h"
#include "VideoCommon/GeometryShaderManager.h"
#include "VideoCommon/NativeVertexFormat.h"
#include "VideoCommon/PerfQueryBase.h"
#include "VideoCommon/PerformanceMetrics.h"
#include "VideoCommon/PixelEngine.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/Present.h"
#include "VideoCommon/RenderState.h"
#include "VideoCommon/Statistics.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/VertexManagerBase.h"
#include "VideoCommon/VertexShaderManager.h"
#include "VideoCommon/VideoBackendBase.h"
#include "VideoCommon/VideoConfig.h"
#include "VideoCommon/VideoEvents.h"
#include "VideoCommon/XFStateManager.h"
#include "test.h"

template <typename T>
static T& Storage()
{
  alignas(64) static unsigned char storage[sizeof(T)];
  return *reinterpret_cast<T*>(storage);
}

namespace Core
{
struct System::Impl
{
  explicit Impl(System& system)
      : m_core_timing(system), m_processor_interface(system), m_command_processor(system),
        m_gp_fifo(system), m_pixel_engine(system), m_fifo(system)
  {
  }
  VideoEvents m_video_events;
  CoreTiming::CoreTimingManager m_core_timing;
  ProcessorInterface::ProcessorInterfaceManager m_processor_interface;
  CommandProcessor::CommandProcessorManager m_command_processor;
  GPFifo::GPFifoManager m_gp_fifo;
  PixelEngine::PixelEngineManager m_pixel_engine;
  Fifo::FifoManager m_fifo;
};
System::System() : m_impl{std::make_unique<Impl>(*this)}
{
}
System::~System() = default;
void System::Initialize()
{
  m_separate_cpu_and_gpu_threads = true;
  GetSystemTimers().m_cpu_core_clock = 486000000;
}
CoreTiming::CoreTimingManager& System::GetCoreTiming() const
{
  return m_impl->m_core_timing;
}
ProcessorInterface::ProcessorInterfaceManager& System::GetProcessorInterface() const
{
  return m_impl->m_processor_interface;
}
CommandProcessor::CommandProcessorManager& System::GetCommandProcessor() const
{
  return m_impl->m_command_processor;
}
GPFifo::GPFifoManager& System::GetGPFifo() const
{
  return m_impl->m_gp_fifo;
}
PixelEngine::PixelEngineManager& System::GetPixelEngine() const
{
  return m_impl->m_pixel_engine;
}
Fifo::FifoManager& System::GetFifo() const
{
  return m_impl->m_fifo;
}
VideoEvents& System::GetVideoEvents() const
{
  return m_impl->m_video_events;
}
SystemTimers::SystemTimersManager& System::GetSystemTimers() const
{
  return Storage<SystemTimers::SystemTimersManager>();
}
PowerPC::PowerPCManager& System::GetPowerPC() const
{
  return Storage<PowerPC::PowerPCManager>();
}
PowerPC::PowerPCState& System::GetPPCState() const
{
  return GetPowerPC().GetPPCState();
}
Memory::MemoryManager& System::GetMemory() const
{
  return Storage<Memory::MemoryManager>();
}
JitInterface& System::GetJitInterface() const
{
  return Storage<JitInterface>();
}
DVD::DVDThread& System::GetDVDThread() const
{
  return Storage<DVD::DVDThread>();
}
FifoPlayer& System::GetFifoPlayer() const
{
  return Storage<FifoPlayer>();
}
FifoRecorder& System::GetFifoRecorder() const
{
  return Storage<FifoRecorder>();
}
PerformanceMetrics& System::GetPerfMetrics() const
{
  return Storage<PerformanceMetrics>();
}
PixelShaderManager& System::GetPixelShaderManager() const
{
  return Storage<PixelShaderManager>();
}
VertexShaderManager& System::GetVertexShaderManager() const
{
  return Storage<VertexShaderManager>();
}
GeometryShaderManager& System::GetGeometryShaderManager() const
{
  return Storage<GeometryShaderManager>();
}
XFStateManager& System::GetXFStateManager() const
{
  return Storage<XFStateManager>();
}
VideoInterface::VideoInterfaceManager& System::GetVideoInterface() const
{
  return Storage<VideoInterface::VideoInterfaceManager>();
}

static thread_local bool s_is_cpu_thread = false;
void DeclareAsCPUThread()
{
  s_is_cpu_thread = true;
}
void UndeclareAsCPUThread()
{
  s_is_cpu_thread = false;
}
bool IsCPUThread()
{
  return s_is_cpu_thread;
}
bool IsGPUThread()
{
  return !s_is_cpu_thread;
}
bool WantsDeterminism()
{
  return false;
}
bool GetIsThrottlerTempDisabled()
{
  return true;
}
void FrameUpdateOnCPUThread()
{
}
CPUThreadGuard::CPUThreadGuard(Core::System& system) : m_system(system), m_was_cpu_thread(true)
{
}
CPUThreadGuard::~CPUThreadGuard() = default;
}  // namespace Core

u8 g_ram[RAM_SIZE];
std::atomic<u32> g_alerts{0};
namespace Memory
{
void MemoryManager::CopyToEmu(u32 address, const void* data, size_t size)
{
  if (address >= RAM_SIZE || size > RAM_SIZE - address)
  {
    printf("write outside of RAM: %x %zx\n", address, size);
    abort();
  }
  memcpy(g_ram + address, data, size);
}
void MemoryManager::CopyFromEmu(void* data, u32 address, size_t size) const
{
  if (address >= RAM_SIZE || size > RAM_SIZE - address)
  {
    printf("read outside of RAM: %x %zx\n", address, size);
    abort();
  }
  memcpy(data, g_ram + address, size);
}
u8* MemoryManager::GetPointerForRange(u32 address, size_t size) const
{
  address &= 0x3FFFFFFF;
  if (address >= RAM_SIZE || size > RAM_SIZE - address)
  {
    printf("pointer outside of RAM: %x %zx\n", address, size);
    ++g_alerts;
    return nullptr;
  }
  return g_ram + address;
}
}  // namespace Memory
namespace PowerPC
{
void PowerPCManager::CheckExternalExceptions()
{
}
CPUCore DefaultCPUCore()
{
  return CPUCore::Interpreter;
}
}  // namespace PowerPC
void JitInterface::CompileExceptionCheck(ExceptionType)
{
}
namespace DVD
{
void DVDThread::WaitForLateRead()
{
}
}  // namespace DVD
void Host_YieldToUI()
{
}
void PerformanceMetrics::CountThrottleSleep(DT)
{
}
void PerformanceMetrics::CountPerformanceMarker(s64, u32)
{
}
void PerformanceMetrics::AdjustClockSpeed(s64, u32, u32)
{
}
VideoBackendBase* g_video_backend = nullptr;
std::string VideoBackendBase::GetDefaultBackendConfigName()
{
  return "";
}

// ---- What the command reader calls ----

Statistics g_stats;
BackendInfo g_backend_info;
VideoConfig g_Config;
VideoConfig g_ActiveConfig;
std::unique_ptr<VertexManagerBase> g_vertex_manager;
std::unique_ptr<TextureCacheBase> g_texture_cache;
std::unique_ptr<FramebufferManager> g_framebuffer_manager;
std::unique_ptr<BoundingBox> g_bounding_box;
std::unique_ptr<VideoCommon::Presenter> g_presenter;
bool PerfQueryBase::ShouldEmulate()
{
  return false;
}
std::unique_ptr<PerfQueryBase> g_perf_query;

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
TextureCacheBase::ResolveFramebufferCopyData(const FramebufferCopyRawData& raw)
{
  FramebufferCopyResolvedData result{};
  result.source_data = raw;
  return result;
}
void TextureCacheBase::CopyRenderTargetToTexture(FramebufferCopyResolvedData& copy)
{
  OnEfbCopy(copy.source_data.dest_address);
}
void BoundingBox::Enable(PixelShaderManager&)
{
}
void BoundingBox::Disable(PixelShaderManager&)
{
}
void BoundingBox::Set(u32, u16)
{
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
                 PixelFormat, u32, u32, u32)
{
  return true;
}
void OnPixelFormatChange(FramebufferManager*, PixelFormat, DepthFormat)
{
}
}  // namespace BPFunctions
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
void GenericLogFmtImpl(LogLevel level, LogType, const char*, int, fmt::string_view format,
                       const fmt::format_args& args)
{
  static const bool print = getenv("LOG") != nullptr;
  if (print)
    printf("log: %s\n", fmt::vformat(format, args).c_str());
}
}  // namespace Log
void CTR::BackgroundLog::Write(Log::LogType, std::string text)
{
  NOTICE_LOG_FMT(VIDEO, "{}", text);
}
bool MsgAlertFmtImpl(bool, MsgType, Log::LogType, const char*, int, fmt::string_view format,
                     const fmt::format_args& args)
{
  if (g_alerts.fetch_add(1) < 5)
    printf("alert: %s\n", fmt::vformat(format, args).c_str());
  return true;
}
void* AllocateMemoryPages(size_t size)
{
  return calloc(1, size);
}
bool FreeMemoryPages(void* p, size_t)
{
  free(p);
  return true;
}
}  // namespace Common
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

#include "AudioCommon/AudioCommon.h"
#include "Common/Version.h"
#include "Core/Config/DefaultLocale.h"
namespace Config
{
DiscIO::Region GetDefaultRegion()
{
  return {};
}
}  // namespace Config
namespace Common
{
const std::string& GetScmUpdateTrackStr()
{
  static std::string s;
  return s;
}
}  // namespace Common
namespace DiscIO
{
bool IsNTSC(Region region)
{
  return region != Region::PAL;
}
}  // namespace DiscIO
namespace AudioCommon
{
std::string GetDefaultSoundBackend()
{
  return "";
}
DPL2Quality GetDefaultDPL2Quality()
{
  return {};
}
}  // namespace AudioCommon
namespace
{
alignas(16) unsigned char s_sconfig[sizeof(SConfig)];
}
SConfig* SConfig::m_Instance = reinterpret_cast<SConfig*>(s_sconfig);

// ---- Never called here, or nothing to do ----

#include "Common/FPURoundMode.h"
#include "Core/HW/DVD/DVDInterface.h"
#include "Core/IOS/IOS.h"
#include "Core/IOS/STM/STM.h"
#include "VideoCommon/GraphicsModSystem/Config/GraphicsMod.h"
#include "VideoCommon/GraphicsModSystem/Config/GraphicsModGroup.h"
namespace Common::FPU
{
void LoadDefaultSIMDState()
{
}
void LoadSIMDState()
{
}
void SaveSIMDState()
{
}
}  // namespace Common::FPU
namespace Core
{
Common::EventHook AddOnStateChangedCallback(StateChangedCallbackFunc)
{
  return {};
}
DVD::DVDInterface& System::GetDVDInterface() const
{
  return Storage<DVD::DVDInterface>();
}
IOS::HLE::EmulationKernel* System::GetIOS() const
{
  return nullptr;
}
}  // namespace Core
namespace DVD
{
void DVDInterface::ResetDrive(bool)
{
}
}  // namespace DVD
FramebufferManager::~FramebufferManager() = default;
GraphicsModGroupConfig::~GraphicsModGroupConfig() = default;
namespace IOS::HLE
{
std::shared_ptr<Device> EmulationKernel::GetDeviceByName(std::string_view)
{
  return {};
}
void STMEventHookDevice::PowerButton() const
{
}
void STMEventHookDevice::ResetButton() const
{
}
}  // namespace IOS::HLE
namespace PowerPC
{
void UpdatePerformanceMonitor(u32, u32, u32, PowerPCState&)
{
}
}  // namespace PowerPC
u32 SystemTimers::SystemTimersManager::GetTicksPerSecond() const
{
  return m_cpu_core_clock;
}
void VertexManagerBase::AddIndices(OpcodeDecoder::Primitive, u32)
{
  abort();
}
bool VertexManagerBase::AreAllVerticesCulled(VertexLoaderBase*, OpcodeDecoder::Primitive, const u8*,
                                             u32)
{
  abort();
}
DataReader VertexManagerBase::DisableCullAll(u32)
{
  abort();
}
void VertexManagerBase::FlushData(u32, u32)
{
  abort();
}
u16 VideoBackendBase::Video_GetBoundingBox(int)
{
  return 0;
}
u32 VideoBackendBase::Video_GetQueryResult(PerfQueryType)
{
  return 0;
}
void VideoCommon::Presenter::ImmediateSwap(u32, u32, u32, u32)
{
}
void VideoInterface::VideoInterfaceManager::FakeVIUpdate(u32, u32, u32, u32)
{
}
namespace Common
{
std::string GetStringT(const char* string)
{
  return string;
}
}  // namespace Common
