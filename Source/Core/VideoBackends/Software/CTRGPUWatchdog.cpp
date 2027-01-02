// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The 3DS GPU hangs on some things that other GPUs just draw wrong, and nothing on the 3DS notices:
// programs and the system's GPU service (GSP) wait for the end of the command list forever. This
// describes in the log what the GPU was drawing, resets it, and gets everything going again.
// The HOME Menu uses the GPU, too, and then it also needs a new start.

#include "VideoBackends/Software/CTRGPUInternal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <utility>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include "Common/CTR/Supervisor.h"
#include "Common/Logging/Log.h"
#include "VideoBackends/Software/CTRGPU.h"

namespace SW::CTRGPU
{
namespace
{
// Lists take up to about a tenth of a second.
constexpr u64 TIMEOUT = SYSCLOCK_ARM11;
// There are events at least at the end of each picture on the screens. If they stay away for longer
// than this, something else has stopped the program.
constexpr u64 MAX_STEP = SYSCLOCK_ARM11 / 20;

// How often the GPU may get stuck in this time before it takes something else.
constexpr u32 MAX_HANGS = 3;
constexpr u64 HANG_PERIOD = u64(SYSCLOCK_ARM11) * 15;

constexpr u32 MAX_REPORTS = 2;

// Addresses for GSPGPU_ReadHWRegs() and GSPGPU_WriteHWRegs(). The GPU's internal registers are
// those that command lists write.
constexpr u32 STATUS = 0x400034;
constexpr u32 STATUS_DRAWING = 1u << 31;
constexpr u32 INTERNAL_REGISTERS = 0x401000;
constexpr u32 NUM_INTERNAL_REGISTERS = 0x300;

// The commands of the frame that the GPU has, which lie one after the other in memory, and how much
// of the vertex memory is for them.
std::array<std::span<ctru_u32>, MAX_PARTS + 1> s_parts;
u32 s_num_parts = 0;
u32 s_vertex_bytes = 0;
u32 s_num_indices = 0;

aptHookCookie s_hook;

u32 s_num_hangs = 0;
u64 s_first_hang = 0;
u32 s_num_reports = 0;

bool ReadRegisters(u32 address, std::span<ctru_u32> values)
{
  constexpr size_t MAX_WORDS = 0x80 / sizeof(ctru_u32);
  for (; !values.empty(); values = values.subspan(std::min(values.size(), MAX_WORDS)))
  {
    const size_t size = std::min(values.size(), MAX_WORDS) * sizeof(ctru_u32);
    if (R_FAILED(GSPGPU_ReadHWRegs(address, values.data(), ctru_u8(size))))
      return false;
    address += u32(size);
  }
  return true;
}

void WriteRegister(u32 address, ctru_u32 value)
{
  GSPGPU_WriteHWRegs(address, &value, sizeof(value));
}

void WriteInternalRegister(u32 number, ctru_u32 value)
{
  WriteRegister(INTERNAL_REGISTERS + number * sizeof(value), value);
}

bool IsDrawing()
{
  ctru_u32 status = 0;
  ReadRegisters(STATUS, {&status, 1});
  return (status & STATUS_DRAWING) != 0;
}

// The number of the part that the GPU is at. They are the first things in the queue.
u32 GetCurrentPart()
{
  const volatile gxCmdQueue_s& queue = __C3D_Context;
  return std::min<u32>(queue.lastEntry, s_num_parts - 1);
}

// ---- Report ----

std::string ToHex(std::span<const ctru_u32> words)
{
  return fmt::format("{:08x}", fmt::join(words, " "));
}

// Follows a command list as the GPU does.
class CommandReader
{
public:
  explicit CommandReader(std::span<const ctru_u32> list) : m_list(list) {}

  // Goes on until after the next draw. Returns false if there is none.
  bool ReadDraw()
  {
    m_begin = m_pos;
    while (m_pos + 2 <= m_list.size())
    {
      const u32 header = m_list[m_pos + 1];
      const u32 first = header & 0xFFFF;
      const u32 mask = (header >> 16) & 0xF;
      const u32 num_more = (header >> 20) & 0xFF;
      const bool consecutive = (header >> 31) != 0;
      if (m_pos + 2 + num_more > m_list.size())
        break;
      Write(first, m_list[m_pos], mask);
      for (u32 i = 1; i <= num_more; ++i)
        Write(consecutive ? first + i : first, m_list[m_pos + 1 + i], mask);
      // Commands are aligned to two words.
      m_pos += 2 + ((num_more + 1) & ~1u);
      if (first == GPUREG_DRAWARRAYS || first == GPUREG_DRAWELEMENTS)
        return true;
    }
    return false;
  }

  // The commands since the draw before.
  std::span<const ctru_u32> GetCommands() const { return m_list.subspan(m_begin, m_pos - m_begin); }
  std::span<const ctru_u32> GetRegisters() const { return m_registers; }

  std::string DescribeUniforms() const
  {
    std::string text;
    for (size_t i = 0; i < m_uniforms.size(); ++i)
    {
      const Uniform& row = m_uniforms[i];
      if (row.known)
        fmt::format_to(std::back_inserter(text), " c{}={:g}", i, fmt::join(row.values, ","));
    }
    return text;
  }

private:
  struct Uniform
  {
    std::array<float, 4> values{};
    bool known = false;
  };

  void Write(u32 number, u32 value, u32 mask)
  {
    if (number >= m_registers.size())
      return;
    u32 bits = 0;
    for (u32 i = 0; i < 4; ++i)
      bits |= (mask >> i & 1) * (0xFFu << (i * 8));
    m_registers[number] = (m_registers[number] & ~bits) | (value & bits);

    if (number == GPUREG_VSH_FLOATUNIFORM_CONFIG)
    {
      m_uniform = value & 0xFF;
      m_num_components = 0;
    }
    // Only constants of the shaders themselves aren't 32-bit numbers. Nothing changes those.
    else if (number >= GPUREG_VSH_FLOATUNIFORM_DATA && number < GPUREG_VSH_FLOATUNIFORM_DATA + 8 &&
             (m_registers[GPUREG_VSH_FLOATUNIFORM_CONFIG] >> 31) != 0 &&
             m_uniform < m_uniforms.size())
    {
      Uniform& row = m_uniforms[m_uniform];
      row.known = true;
      std::memcpy(&row.values[3 - m_num_components], &value, sizeof(value));
      if (++m_num_components == row.values.size())
      {
        ++m_uniform;
        m_num_components = 0;
      }
    }
  }

  std::span<const ctru_u32> m_list;
  size_t m_begin = 0;
  size_t m_pos = 0;
  std::array<ctru_u32, NUM_INTERNAL_REGISTERS> m_registers{};
  std::array<Uniform, 96> m_uniforms{};
  u32 m_uniform = 0;
  u32 m_num_components = 0;
};

// Whether two sets of registers are for the same draw.
bool IsSameDraw(std::span<const ctru_u32> a, std::span<const ctru_u32> b)
{
  return std::ranges::all_of(std::array{GPUREG_ATTRIBBUFFER0_OFFSET, GPUREG_INDEXBUFFER_CONFIG,
                                        GPUREG_NUMVERTICES, GPUREG_VERTEX_OFFSET},
                             [&](u32 number) { return a[number] == b[number]; });
}

void DescribeDraw(u32 number, const CommandReader& reader)
{
  constexpr size_t MAX_COMMANDS = 256;
  constexpr u32 MAX_INDICES = 48;
  constexpr u32 MAX_VERTICES = 32;

  const auto commands = reader.GetCommands();
  NOTICE_LOG_FMT(VIDEO, "GPU: draw {}: commands {}", number,
                 ToHex(commands.last(std::min(commands.size(), MAX_COMMANDS))));
  NOTICE_LOG_FMT(VIDEO, "GPU: draw {}: uniforms{}", number, reader.DescribeUniforms());

  const auto registers = reader.GetRegisters();
  const u32 offset = registers[GPUREG_ATTRIBBUFFER0_OFFSET];
  const u32 stride = (registers[GPUREG_ATTRIBBUFFER0_CONFIG2] >> 16) & 0xFF;
  const u32 count = registers[GPUREG_NUMVERTICES];
  const bool is_indexed = (commands[commands.size() - 1] & 0xFFFF) == GPUREG_DRAWELEMENTS;
  u32 first = registers[GPUREG_VERTEX_OFFSET];
  u32 last = first + count - 1;
  if (is_indexed)
  {
    const u32 index_offset = registers[GPUREG_INDEXBUFFER_CONFIG] & 0x0FFFFFFF;
    const u32 begin = (index_offset - g_draw_memory.vertex_size) / sizeof(u16);
    if (index_offset < g_draw_memory.vertex_size || count == 0 || begin + count > s_num_indices)
    {
      NOTICE_LOG_FMT(VIDEO, "GPU: draw {}: bad indices", number);
      return;
    }
    const std::span<const u16> indices(g_draw_memory.indices + begin, count);
    const auto [min, max] = std::ranges::minmax(indices);
    first = min;
    last = max;
    NOTICE_LOG_FMT(VIDEO, "GPU: draw {}: {} indices from {} to {}: {}", number, count, min, max,
                   fmt::join(indices.first(std::min(count, MAX_INDICES)), " "));
  }
  if (stride == 0 || offset + (last + 1) * stride > s_vertex_bytes)
  {
    NOTICE_LOG_FMT(VIDEO, "GPU: draw {}: bad vertices from {} to {}, {} bytes each at {:x}", number,
                   first, last, stride, offset);
    return;
  }
  const u32 num_words = std::min(last - first + 1, MAX_VERTICES) * stride / sizeof(ctru_u32);
  const auto* const words =
      reinterpret_cast<const ctru_u32*>(g_draw_memory.vertices + offset + first * stride);
  NOTICE_LOG_FMT(VIDEO, "GPU: draw {}: vertices from {} to {}, {} bytes each: {}", number, first,
                 last, stride, ToHex({words, num_words}));
}

void Report(u32 part)
{
  std::array<ctru_u32, 16> states{};
  ReadRegisters(STATUS, std::span(states).first(1));
  ReadRegisters(INTERNAL_REGISTERS + GPUREG_CMDBUF_SIZE0 * sizeof(ctru_u32),
                std::span(states).subspan(1, 6));
  // Everything until it got stuck. The GPU keeps its state from one part to the next.
  const std::span<const ctru_u32> list(s_parts.front().data(),
                                       s_parts[part].data() + s_parts[part].size());
  NOTICE_LOG_FMT(VIDEO,
                 "GPU: part {} of {}, {} words of commands until its end, {} bytes of vertices, {} "
                 "indices; status {}",
                 part + 1, s_num_parts, list.size(), s_vertex_bytes, s_num_indices,
                 ToHex(std::span(states).first(7)));

  // Where it is. (Should the registers not be readable, there's no such draw.)
  const auto registers = std::make_unique<std::array<ctru_u32, NUM_INTERNAL_REGISTERS>>();
  ReadRegisters(INTERNAL_REGISTERS, *registers);
  constexpr size_t PER_LINE = 32;
  for (size_t i = 0; i < registers->size(); i += PER_LINE)
  {
    NOTICE_LOG_FMT(VIDEO, "GPU: registers {:03x}: {}", i,
                   ToHex(std::span(*registers).subspan(i, PER_LINE)));
  }

  u32 num_draws = 0, current = 0;
  for (auto reader = std::make_unique<CommandReader>(list); reader->ReadDraw();)
  {
    ++num_draws;
    if (IsSameDraw(reader->GetRegisters(), *registers))
      current = num_draws;
  }
  NOTICE_LOG_FMT(VIDEO, "GPU: at draw {} of {}", current, num_draws);

  // It may be one or two draws ahead of the one that is to blame.
  const u32 end = current != 0 ? current : num_draws;
  const auto reader = std::make_unique<CommandReader>(list);
  for (u32 number = 1; number <= end && reader->ReadDraw(); ++number)
  {
    if (number + 3 > end)
      DescribeDraw(number, *reader);
  }
}

// ---- Restart ----

// The parts of the GPU that draw are off and forget everything while their bits are 0. Runs in
// supervisor mode.
__attribute__((noinline)) u32 ResetUnits(void* control_register)
{
  volatile u32* const control = static_cast<volatile u32*>(control_register);
  constexpr u32 GEOMETRY_AND_RASTERIZER = 0b1100;
  const auto wait = [] {
    for (u32 i = 0; i < 1000; ++i)
      asm volatile("nop");
  };
  *control = *control & ~GEOMETRY_AND_RASTERIZER;
  wait();
  *control = *control | GEOMETRY_AND_RASTERIZER;
  wait();
  return 0;
}

void Reset()
{
  if (!Common::CTR::HasSupervisor())
    return;
  Common::CTR::CallSupervisor<void>(&ResetUnits, Common::CTR::GetSupervisorPointer(0x10141200));
  // What GSP does after a reset: acknowledge interrupts, set up the one for the end of a list, and
  // get ready for new state.
  constexpr std::pair<u32, u32> REGISTERS[] = {
      {0x000, 0}, {0x020, 0x12345678},          {0x030, 0xFFFFFFF0},
      {0x034, 1}, {GPUREG_START_DRAW_FUNC0, 1},
  };
  for (const auto& [number, value] : REGISTERS)
    WriteInternalRegister(number, value);
}

// The parts from this one on have been made for a state that is gone, and the GPU could get stuck
// in them, too. This leaves only their ends.
void EmptyParts(u32 first)
{
  // A write to a register that just holds a number for the next draw.
  constexpr std::array<ctru_u32, 2> COMMAND = {0, GPUCMD_HEADER(0, 0xF, GPUREG_VERTEX_OFFSET)};
  for (const auto& part : std::span(s_parts).first(s_num_parts).subspan(first))
  {
    for (size_t i = 0; i < part.size(); ++i)
      part[i] = COMMAND[i % COMMAND.size()];
    GSPGPU_FlushDataCache(part.data(), part.size_bytes());
  }
}

// GSP doesn't take any more lists before it gets the interrupt for the end of the last one, and
// nobody else goes on before that. This gives it one.
void RunEmptyList()
{
  // The GPU is done with the first part of the frame, or won't get back to it.
  ctru_u32* const list = s_parts.front().data();
  constexpr std::array<ctru_u32, 4> COMMANDS = {
      0x12345678,
      GPUCMD_HEADER(0, 0xF, GPUREG_FINALIZE),
      0x12345678,
      GPUCMD_HEADER(0, 0xF, GPUREG_FINALIZE),
  };
  std::ranges::copy(COMMANDS, list);
  GSPGPU_FlushDataCache(list, sizeof(COMMANDS));
  WriteInternalRegister(GPUREG_CMDBUF_SIZE0, sizeof(COMMANDS) >> 3);
  WriteInternalRegister(GPUREG_CMDBUF_ADDR0, osConvertVirtToPhys(list) >> 3);
  WriteInternalRegister(GPUREG_CMDBUF_JUMP0, 1);
}

// ---- HOME Menu ----

std::atomic<bool> s_is_suspended{false};
std::atomic<u32> s_num_suspensions{0};
// At the start of the frame.
u32 s_frame_suspensions = 0;
std::atomic<bool> s_is_locked{false};

// On the main thread.
void OnAptEvent(APT_HookType type, void*)
{
  if (type == APTHOOK_ONSUSPEND)
  {
    s_num_suspensions.fetch_add(1);
    s_is_suspended.store(true);
    // Next, citro3d waits until the GPU has done everything, and then empties the queue. If
    // something new got into it between these two, libctru would stop the program.
    while (s_is_locked.load())
      svcSleepThread(100'000);
  }
  else if (type == APTHOOK_ONRESTORE)
  {
    s_is_suspended.store(false);
  }
}

// citro3d sends all of its state again after this. It has given the function for that to libctru in
// C3D_Init(), and the next one to add a hook gets the one before in its cookie.
void ForgetState()
{
  s_hook.callback(APTHOOK_ONRESTORE, s_hook.param);
}

// ---- Frames ----

// Returns false if it takes too long.
bool Wait()
{
  u64 waited = 0;
  u64 last = svcGetSystemTick();
  while (!IsGpuIdle())
  {
    gspWaitForAnyEvent();
    const u64 now = svcGetSystemTick();
    // While the HOME Menu is open, the GPU does nothing for us.
    if (aptIsActive() || aptShouldClose())
      waited += std::min(now - last, MAX_STEP);
    last = now;
    if (waited >= TIMEOUT)
      return false;
  }
  return true;
}

// Waits for the GPU, and gets it going again if it's stuck.
FrameStart WaitForGpu()
{
  if (Wait()) [[likely]]
    return FrameStart::Good;
  // The GPU belongs to the HOME Menu now, or it has got stuck before it had anything to do.
  if (aptShouldClose() || s_num_parts == 0)
    return FrameStart::Dead;

  ++g_num_gpu_resets;
  ERROR_LOG_FMT(VIDEO, "The 3DS GPU got stuck. Starting it again...");
  const bool is_drawing = IsDrawing();
  const u32 part = GetCurrentPart();
  if (s_num_reports < MAX_REPORTS)
  {
    ++s_num_reports;
    Report(part);
  }
  // If it isn't drawing, just the interrupt got lost.
  if (is_drawing)
  {
    EmptyParts(part + 1);
    Reset();
  }
  RunEmptyList();
  if (!Wait())
  {
    ERROR_LOG_FMT(VIDEO, "The 3DS GPU doesn't start again. Dolphin3DS goes on without it, very "
                         "slowly, until you start Dolphin3DS again.");
    return FrameStart::Dead;
  }
  ForgetState();
  NOTICE_LOG_FMT(VIDEO, "The 3DS GPU works again");
  RequestReport();

  const u64 now = svcGetSystemTick();
  if (s_num_hangs == 0 || now - s_first_hang > HANG_PERIOD)
  {
    s_num_hangs = 0;
    s_first_hang = now;
  }
  if (++s_num_hangs < MAX_HANGS)
    return FrameStart::Good;
  s_num_hangs = 0;
  return FrameStart::StuckOften;
}
}  // namespace

void StartWatchdog()
{
  s_num_parts = 0;
  s_num_hangs = 0;
  s_num_reports = 0;
  // libctru calls the newest hook first.
  aptHook(&s_hook, OnAptEvent, nullptr);
  // citro3d still knows what it has sent in the last game, but the HOME Menu may have been open
  // since then.
  ForgetState();
}

void StopWatchdog()
{
  aptUnhook(&s_hook);
}

void OnPartEnd(bool is_first)
{
  if (is_first)
    s_num_parts = 0;
  s_parts[s_num_parts++] = {gpuCmdBuf, gpuCmdBufOffset};
  s_vertex_bytes = g_draw_memory.vertex_pos;
  s_num_indices = g_draw_memory.index_pos;
}

bool TryLockGpu()
{
  s_is_locked.store(true);
  if (!s_is_suspended.load() && s_num_suspensions.load() == s_frame_suspensions)
    return true;
  UnlockGpu();
  return false;
}

void LockGpu()
{
  s_is_locked.store(true);
  while (s_is_suspended.load() && !aptShouldClose())
  {
    UnlockGpu();
    // The HOME Menu only opens when the GPU is done.
    WaitForGpu();
    svcSleepThread(10'000'000);
    s_is_locked.store(true);
  }
  if (s_num_suspensions.load() != s_frame_suspensions)
    EmptyParts(s_num_parts - 1);
}

void UnlockGpu()
{
  s_is_locked.store(false);
}

FrameStart BeginFrame(void (*while_idle)())
{
  const u32 suspensions = s_num_suspensions.load();
  if (std::exchange(s_frame_suspensions, suspensions) != suspensions)
    ForgetState();
  const FrameStart start = WaitForGpu();
  if (start != FrameStart::Dead)
  {
    while_idle();
    C3D_FrameBegin(0);
  }
  return start;
}

bool IsGpuIdle()
{
  // The thread that gets the GPU's interrupts changes this.
  const volatile gxCmdQueue_s& queue = __C3D_Context;
  return queue.lastEntry == queue.numEntries;
}
}  // namespace SW::CTRGPU
