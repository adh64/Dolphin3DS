// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Graphics.h"

#include "Crash.h"
#include "Interrupts.h"
#include "Memory.h"
#include "Scheduler.h"
#include "Services.h"

#include "arm11/drivers/cfg11.h"
#include "arm11/drivers/gpu_regs.h"
#include "arm11/drivers/gx.h"
#include "arm11/drivers/interrupt.h"
#include "arm11/drivers/pdc_presets.h"
#include "arm11/drivers/pdn.h"

namespace Firm
{
// The numbers that programs know these events by.
enum GraphicsEvent : u32
{
  EVENT_FILL_0,
  EVENT_FILL_1,
  EVENT_VBLANK_TOP,
  EVENT_VBLANK_BOTTOM,
  EVENT_TRANSFER,
  EVENT_COMMAND_LIST,
  EVENT_DMA,
};
static_assert(IRQ_P3D - IRQ_PSC0 == EVENT_COMMAND_LIST);

// Registers that have no name in libn3ds.
constexpr u32 LCD_FILL_TOP = 0x10202204;
constexpr u32 LCD_FILL_BOTTOM = 0x10202A04;
constexpr u32 LCD_FILL_BLACK = 1u << 24;
// What service requests give as an address starts here.
constexpr u32 REGISTERS_START = 0x10000000;
constexpr u32 FIRST_REGISTER = 0x400000;
constexpr u32 LAST_REGISTER = 0x420000;

// What the app and this service share: for each thread of the app that uses the GPU (there's only
// one) a queue of events, what the screens should show, and a queue of commands for the GPU.
struct EventQueue
{
  u8 current;
  u8 count;
  u8 error;
  u8 unused;
  u32 missed[2];
  u8 events[0x34];
};
static_assert(sizeof(EventQueue) == 0x40);

struct ScreenInfo
{
  u32 active;
  u32 left;
  u32 right;
  u32 stride;
  u32 format;
  u32 select;
  u32 unused;
};

struct ScreenUpdate
{
  u8 next;
  u8 has_update;
  u16 unused;
  ScreenInfo info[2];
  u32 unused_2;
};
static_assert(sizeof(ScreenUpdate) == 0x40);

struct CommandQueue
{
  u32 header;  // Bits 0-7: the next command, 8-15: how many there are.
  u32 unused[7];
  u32 commands[15][8];
};
static_assert(sizeof(CommandQueue) == 0x200);

struct SharedPage
{
  EventQueue events[8];
  ScreenUpdate screens[2];
  u8 unused[0x580];
  CommandQueue commands;
  u8 unused_2[0x600];
};
static_assert(sizeof(SharedPage) == PAGE_SIZE);
static_assert(offsetof(SharedPage, screens) == 0x200);
static_assert(offsetof(SharedPage, commands) == 0x800);

alignas(PAGE_SIZE) static SharedPage s_shared;
static Object* s_event;
static volatile u32 s_frames;
static volatile u32 s_display_errors[2];

// What a screen should show from the next frame on, if the app doesn't say it in the shared page.
struct RequestedPicture
{
  volatile u32 is_new;
  ScreenInfo info;
};
static RequestedPicture s_requested[2];

// What the GPU still has to do. Programs hand over several commands at once and rely on the system
// to run them one after another: a picture may only be copied to a screen's memory once everything
// has been drawn.
constexpr u32 COMMAND_SIZE = 8;
constexpr u32 MAX_WAITING_COMMANDS = 32;
struct WaitingCommands
{
  u32 commands[MAX_WAITING_COMMANDS][COMMAND_SIZE];
  u32 first;
  u32 count;
  // One bit for each part of the GPU that is at work, by its interrupt.
  u32 running;
};
static WaitingCommands s_waiting;
static volatile u32 s_waiting_lock;

// For a few instructions. Nobody may ask the other cores for anything while having it.
class WaitingLock
{
public:
  WaitingLock() : m_interrupt_state(DisableInterrupts())
  {
    while (AtomicExchange(&s_waiting_lock, 1) != 0)
    {
    }
    MemoryBarrier();
  }
  ~WaitingLock()
  {
    MemoryBarrier();
    s_waiting_lock = 0;
    RestoreInterrupts(m_interrupt_state);
  }
  WaitingLock(const WaitingLock&) = delete;
  WaitingLock& operator=(const WaitingLock&) = delete;

private:
  u32 m_interrupt_state;
};

static constexpr u32 GetUnit(u32 interrupt)
{
  return 1u << (interrupt - IRQ_PSC0);
}

static void StartCommands();

// Interrupts for the frames only.
constexpr u32 DISPLAY_ON = PDC_CNT_OUT_EN | PDC_CNT_NO_IRQ_ERR | PDC_CNT_NO_IRQ_H | PDC_CNT_EN;

static Pdc& GetDisplay(u32 screen)
{
  return screen == 0 ? getGxRegs()->pdc0 : getGxRegs()->pdc1;
}

void WaitForBorder(u32 screen)
{
  const Pdc& display = GetDisplay(screen);
  const u32 end = g_pdcPresets[screen == 0 ? 0 : PDC_PRESET_IDX_BOT].v_border;
  // There may be no counter yet. This is more than a frame for sure.
  for (u32 i = 0; i < 2'000'000 && (display.v_count & 0xFFF) < end; ++i)
  {
  }
}

static void WaitForNextFrame()
{
  WaitForBorder(0);
  const Pdc& display = GetDisplay(0);
  for (u32 i = 0; i < 2'000'000 && (display.v_count & 0xFFF) >= 20; ++i)
  {
  }
}

struct DisplayState
{
  u32 addresses[4];
  u32 format;
  u32 stride;
  u32 next;
};

// In the middle of a frame, it might still be reading from memory. After that, the two displays can
// get each other's data.
static DisplayState StopDisplay(u32 screen)
{
  Pdc& display = GetDisplay(screen);
  const DisplayState state{{display.fb_a0, display.fb_a1, display.fb_b0, display.fb_b1},
                           display.fb_fmt,
                           display.fb_stride,
                           display.swap & PDC_SWAP_NEXT_MASK};
  WaitForBorder(screen);
  display.cnt = PDC_CNT_NO_IRQ_ALL;
  display.swap = PDC_SWAP_IRQ_ACK_ALL | PDC_SWAP_RST_FIFO;
  return state;
}

static void StartDisplay(u32 screen, const DisplayState& state)
{
  const PdcPreset& preset = g_pdcPresets[screen == 0 ? 0 : PDC_PRESET_IDX_BOT];
  Pdc& display = GetDisplay(screen);
  // From h_total to signal_pol.
  const volatile u32* const timings = &preset.h_total;
  volatile u32* const registers = &display.h_total;
  for (u32 i = 0; i < offsetof(PdcPreset, border_color) / sizeof(u32); ++i)
    registers[i] = timings[i];
  display.border_color = 0;
  display.pic_dim = preset.pic_dim;
  display.pic_border_h = preset.pic_border_h;
  display.pic_border_v = preset.pic_border_v;
  display.latch_pos = preset.latch_pos;
  display.fb_a0 = state.addresses[0];
  display.fb_a1 = state.addresses[1];
  display.fb_b0 = state.addresses[2];
  display.fb_b1 = state.addresses[3];
  display.fb_fmt = state.format;
  display.fb_stride = state.stride;
  display.color_lut_idx = 0;
  for (u32 i = 0; i < 256; ++i)
    display.color_lut_data = PDC_COLOR_RGB(1, 1, 1) * i;
  display.swap = PDC_SWAP_IRQ_ACK_ALL | state.next;
  display.cnt = DISPLAY_ON;
}

static void ResetGpu()
{
  Pdn* const pdn = getPdnRegs();
  pdn->gpu_cnt = PDN_GPU_CNT_CLK_EN;
  WaitCycles(100);
  pdn->gpu_cnt = PDN_GPU_CNT_CLK_EN | PDN_GPU_CNT_NORST_ALL;
  WaitCycles(100);

  GxRegs* const gx = getGxRegs();
  gx->gpu_clk = 0x70100;
  gx->psc_vram &= ~PSC_VRAM_BANK_DIS_ALL;
  gx->psc_fill0.cnt = 0;
  gx->psc_fill1.cnt = 0;
  gx->psc_dma_prio0 = 0x22221200;
  gx->psc_dma_prio1 = 0xFF2;
  gx->ppf.cnt = 0;
  gx->p3d[GPUREG_IRQ_ACK] = 0;
  gx->p3d[GPUREG_IRQ_CMP] = 0x12345678;
  gx->p3d[GPUREG_IRQ_MASK] = 0xFFFFFFF0;
  gx->p3d[GPUREG_IRQ_AUTOSTOP] = 1;
  gx->p3d[GPUREG_START_DRAW_FUNC0] = 1;

  // The first transfer after a reset is sometimes wrong, so here's one that doesn't matter.
  gx->ppf.in_addr = VRAM_START >> 3;
  gx->ppf.out_addr = (VRAM_START + 16) >> 3;
  gx->ppf.flags = PPF_TEXCOPY;
  gx->ppf.len = 16;
  gx->ppf.tc_indim = 0;
  gx->ppf.tc_outdim = 0;
  gx->ppf.cnt = PPF_EN;
  for (u32 i = 0; i < 100'000 && (gx->ppf.cnt & PPF_EN) != 0; ++i)
  {
  }
  gx->ppf.cnt = 0;
}

void InitGpu()
{
  getCfg11Regs()->gpuprot = 0;  // The GPU may use all of the memory.

  // Whatever has started this .firm has turned on the screens. They stay on, but black while
  // there's nothing for them.
  GxRegs* const gx = getGxRegs();
  const bool has_displays = (gx->pdc0.cnt & gx->pdc1.cnt & PDC_CNT_EN) != 0;
  if (!has_displays)
  {
    ResetGpu();
    return;
  }
  Register(LCD_FILL_TOP) = LCD_FILL_BLACK;
  Register(LCD_FILL_BOTTOM) = LCD_FILL_BLACK;
  const DisplayState top = StopDisplay(0);
  const DisplayState bottom = StopDisplay(1);
  ResetGpu();
  StartDisplay(0, top);
  StartDisplay(1, bottom);
  for (u32 i = 0; i < 4; ++i)
    WaitForNextFrame();
  Register(LCD_FILL_TOP) = 0;
  Register(LCD_FILL_BOTTOM) = 0;
}

static void PushEvent(u32 event)
{
  if (!s_event)
    return;
  EventQueue& queue = s_shared.events[0];
  volatile u32* const header = reinterpret_cast<volatile u32*>(&queue);
  while (true)
  {
    const u32 old = LoadExclusive(header);
    const u32 current = old & 0xFF;
    const u32 count = old >> 8 & 0xFF;
    // When nobody takes them out, the frames don't matter.
    const u32 limit = event == EVENT_VBLANK_TOP || event == EVENT_VBLANK_BOTTOM ? 0x20 : 0x34;
    if (count >= limit)
    {
      __asm__ volatile("clrex" : : : "memory");
      break;
    }
    // Only this core adds events, so nobody can see the place before the count changes.
    queue.events[(current + count) % 0x34] = static_cast<u8>(event);
    MemoryBarrier();
    if (StoreExclusive(header, old + 0x100) == 0)
      break;
  }
  Signal(s_event);
}

static void Show(u32 screen, const ScreenInfo& info)
{
  Pdc& display = GetDisplay(screen);
  const u32 left = GetPhysicalAddress(info.left);
  const u32 right = GetPhysicalAddress(info.right);
  if (left == 0 || HasCrashed())
    return;
  if (info.active == 0)
  {
    display.fb_a0 = left;
    display.fb_b0 = right != 0 ? right : left;
  }
  else
  {
    display.fb_a1 = left;
    display.fb_b1 = right != 0 ? right : left;
  }
  display.fb_stride = info.stride;
  // Programs for the 3DS's own system leave the upper half zero. That's what main memory needs, and
  // video memory, which is read in the largest pieces, works with pauses between them.
  const bool is_in_video_memory = left >= VRAM_START && left < VRAM_START + VRAM_SIZE;
  display.fb_fmt = (info.format & 0xFFFF) | (is_in_video_memory ? PDC_FB_DMA_INT(8u) : 0);
  display.swap = info.select & PDC_SWAP_NEXT_MASK;
}

static void OnFrame(u32 id)
{
  const u32 screen = id - IRQ_PDC0;
  Pdc& display = GetDisplay(screen);
  if ((display.swap & PDC_SWAP_IRQ_ACK_ERR) != 0)
    s_display_errors[screen] = s_display_errors[screen] + 1;
  display.swap = PDC_SWAP_IRQ_ACK_ALL | (display.swap & PDC_SWAP_NEXT_MASK);
  if (screen == 0)
    s_frames = s_frames + 1;

  RequestedPicture& requested = s_requested[screen];
  if (requested.is_new != 0)
  {
    MemoryBarrier();
    Show(screen, requested.info);
    requested.is_new = 0;
  }

  ScreenUpdate& update = s_shared.screens[screen];
  volatile u32* const header = reinterpret_cast<volatile u32*>(&update);
  const u32 value = *header;
  if ((value & 0xFF00) != 0)
  {
    MemoryBarrier();
    Show(screen, update.info[value & 1]);
    // Unless the app has changed it again.
    if (LoadExclusive(header) != value || StoreExclusive(header, value & ~0xFF00u) != 0)
      __asm__ volatile("clrex" : : : "memory");
  }
  PushEvent(EVENT_VBLANK_TOP + screen);
}

static void OnGpu(u32 id)
{
  GxRegs* const gx = getGxRegs();
  switch (id)
  {
  case IRQ_PSC0:
    gx->psc_fill0.cnt = 0;
    break;
  case IRQ_PSC1:
    gx->psc_fill1.cnt = 0;
    break;
  case IRQ_PPF:
    gx->ppf.cnt = 0;
    break;
  case IRQ_P3D:
    gx->p3d[GPUREG_IRQ_ACK] = 0;
    // It takes a moment to arrive. Until then, the same interrupt would come again.
    for (u32 i = 0; i < 10'000 && (gx->psc_irq_stat & IRQ_STAT_P3D) != 0; ++i)
    {
    }
    break;
  default:
    return;
  }
  {
    WaitingLock lock;
    // Without this, a program would take it for the end of its next command.
    if ((s_waiting.running & GetUnit(id)) == 0)
      return;
    s_waiting.running &= ~GetUnit(id);
  }
  PushEvent(id - IRQ_PSC0);
  StartCommands();
}

void StartGraphicsInterrupts()
{
  GxRegs* const gx = getGxRegs();
  const u32 core = GetCore();
  gx->pdc0.swap = PDC_SWAP_IRQ_ACK_ALL | (gx->pdc0.swap & PDC_SWAP_NEXT_MASK);
  gx->pdc1.swap = PDC_SWAP_IRQ_ACK_ALL | (gx->pdc1.swap & PDC_SWAP_NEXT_MASK);
  SetInterruptHandler(IRQ_PSC0, core, OnGpu);
  SetInterruptHandler(IRQ_PSC1, core, OnGpu);
  SetInterruptHandler(IRQ_PDC0, core, OnFrame);
  SetInterruptHandler(IRQ_PDC1, core, OnFrame);
  SetInterruptHandler(IRQ_PPF, core, OnGpu);
  SetInterruptHandler(IRQ_P3D, core, OnGpu);
}

u64 DescribeDisplay(u32 screen, u32 what)
{
  const Pdc& display = GetDisplay(screen);
  if (what == 0)
    return u64{display.fb_fmt} << 32 | display.fb_a0;
  return u64{display.swap} << 32 | s_display_errors[screen];
}

u32 GetFrameCount()
{
  return s_frames;
}

// Returns whether there's something to do.
static bool Fill(PscFill& unit, u32 start, u32 end, u32 value, u32 control)
{
  if (start == 0)
    return false;
  const u32 physical = GetPhysicalAddress(start);
  unit.s_addr = physical >> 3;
  unit.e_addr = (physical + end - start) >> 3;
  unit.val = value;
  unit.cnt = control | PSC_FILL_EN;
  return true;
}

// Returns which parts of the GPU are at work now.
static u32 StartCommand(const u32* command)
{
  GxRegs* const gx = getGxRegs();
  switch (command[0] & 0xFF)
  {
  case 1:  // Run a list of GPU commands
  {
    const u32 address = command[1];
    const u32 size = command[2];
    gx->p3d[GPUREG_IRQ_ACK] = 0;
    while ((gx->psc_irq_stat & IRQ_STAT_P3D) != 0)
    {
    }
    gx->p3d[GPUREG_CMDBUF_SIZE0] = size >> 3;
    gx->p3d[GPUREG_CMDBUF_ADDR0] = GetPhysicalAddress(address) >> 3;
    gx->p3d[GPUREG_CMDBUF_JUMP0] = 1;
    return GetUnit(IRQ_P3D);
  }
  case 2:  // Fill memory
  {
    const bool first = Fill(gx->psc_fill0, command[1], command[3], command[2], command[7] & 0xFFFF);
    const bool second = Fill(gx->psc_fill1, command[4], command[6], command[5], command[7] >> 16);
    return (first ? GetUnit(IRQ_PSC0) : 0) | (second ? GetUnit(IRQ_PSC1) : 0);
  }
  case 3:  // Copy a picture
    gx->ppf.in_addr = GetPhysicalAddress(command[1]) >> 3;
    gx->ppf.out_addr = GetPhysicalAddress(command[2]) >> 3;
    gx->ppf.dt_indim = command[3];
    gx->ppf.dt_outdim = command[4];
    gx->ppf.flags = command[5];
    gx->ppf.unk14 = 0;
    gx->ppf.cnt = PPF_EN;
    return GetUnit(IRQ_PPF);
  case 4:  // Copy a texture
    gx->ppf.in_addr = GetPhysicalAddress(command[1]) >> 3;
    gx->ppf.out_addr = GetPhysicalAddress(command[2]) >> 3;
    gx->ppf.len = command[3];
    gx->ppf.tc_indim = command[4];
    gx->ppf.tc_outdim = command[5];
    gx->ppf.flags = command[6];
    gx->ppf.cnt = PPF_EN;
    return GetUnit(IRQ_PPF);
  default:
    return 0;
  }
}

// Gives the GPU something new if it's done with everything before that.
static void StartCommands()
{
  WaitingLock lock;
  while (s_waiting.running == 0 && s_waiting.count != 0)
  {
    const u32* const command = s_waiting.commands[s_waiting.first];
    s_waiting.first = (s_waiting.first + 1) % MAX_WAITING_COMMANDS;
    --s_waiting.count;
    s_waiting.running = StartCommand(command);
  }
}

// Does what the CPU has to do for a command, which can take a while. The rest waits for the GPU.
static void TakeCommand(const u32* command)
{
  switch (command[0] & 0xFF)
  {
  case 0:  // Copy memory. Nobody uses it often enough for a DMA controller.
    __builtin_memcpy(reinterpret_cast<void*>(command[2]), reinterpret_cast<void*>(command[1]),
                     command[3]);
    CleanCaches(command[2], command[3]);
    PushEvent(EVENT_DMA);
    return;
  case 1:
    if (command[7] != 0)
      CleanCaches(command[1], command[2]);
    break;
  case 5:  // Write back caches
    for (u32 i = 0; i < 3; ++i)
    {
      if (command[1 + 2 * i] != 0)
        CleanAndInvalidateCaches(command[1 + 2 * i], command[2 + 2 * i]);
    }
    return;
  default:
    break;
  }
  WaitingLock lock;
  u32* const waiting =
      s_waiting.commands[(s_waiting.first + s_waiting.count) % MAX_WAITING_COMMANDS];
  for (u32 i = 0; i < COMMAND_SIZE; ++i)
    waiting[i] = command[i];
  ++s_waiting.count;
}

static void RunCommands()
{
  CommandQueue& queue = s_shared.commands;
  // What has no room stays in the program's queue until it asks the next time.
  while (s_waiting.count < MAX_WAITING_COMMANDS)
  {
    const u32 old = LoadExclusive(&queue.header);
    const u32 current = old & 0xFF;
    const u32 count = old >> 8 & 0xFF;
    if (count == 0)
    {
      __asm__ volatile("clrex" : : : "memory");
      break;
    }
    MemoryBarrier();
    u32 command[COMMAND_SIZE];
    for (u32 i = 0; i < COMMAND_SIZE; ++i)
      command[i] = queue.commands[current][i];
    const u32 next = (old & 0xFFFF0000) | (count - 1) << 8 | (current + 1) % 15;
    if (StoreExclusive(&queue.header, next) != 0)
      continue;
    TakeCommand(command);
  }
  StartCommands();
}

static bool AreRegisters(u32 offset, u32 size)
{
  return offset >= FIRST_REGISTER && offset < LAST_REGISTER && size <= 0x80 &&
         ((offset | size) & 3) == 0;
}

void HandleGraphics(Session*, u32* command)
{
  const u32 id = GetCommandId(command);
  const u32 offset = command[1];
  const u32 size = command[2];
  switch (id)
  {
  case 0x1:  // WriteHWRegs
  case 0x2:  // WriteHWRegsWithMask
  {
    const bool valid = AreRegisters(offset, size);
    const u32* const data = reinterpret_cast<const u32*>(command[4]);
    const u32* const mask = reinterpret_cast<const u32*>(command[6]);
    for (u32 i = 0; valid && i < size / 4; ++i)
    {
      volatile u32& out = Register(REGISTERS_START + offset + i * 4);
      if (id == 0x1)
        out = data[i];
      else
        out = (out & ~mask[i]) | (data[i] & mask[i]);
    }
    Answer(command, valid ? RESULT_OK : RESULT_INVALID_ARGUMENT);
    return;
  }
  case 0x4:  // ReadHWRegs
  {
    const bool valid = AreRegisters(offset, size);
    // (The address is among the thread's static buffers, right behind the command.)
    u32* const out = reinterpret_cast<u32*>(command[0x41]);
    for (u32 i = 0; valid && i < size / 4; ++i)
      out[i] = Register(REGISTERS_START + offset + i * 4);
    Answer(command, valid ? RESULT_OK : RESULT_INVALID_ARGUMENT);
    return;
  }
  case 0x5:  // SetBufferSwap
  {
    // Between two frames, as the display must not see another format in the middle of one.
    RequestedPicture& requested = s_requested[command[1] & 1];
    requested.is_new = 0;
    MemoryBarrier();
    __builtin_memcpy(&requested.info, &command[2], sizeof(requested.info));
    MemoryBarrier();
    requested.is_new = 1;
    Answer(command, RESULT_OK);
    return;
  }
  case 0x8:  // FlushDataCache
    CleanAndInvalidateCaches(command[1], command[2]);
    Answer(command, RESULT_OK);
    return;
  case 0x9:  // InvalidateDataCache
    InvalidateCaches(command[1], command[2]);
    Answer(command, RESULT_OK);
    return;
  case 0xB:  // SetLcdForceBlack
  {
    const u32 value = (command[1] & 0xFF) != 0 ? LCD_FILL_BLACK : 0;
    Register(LCD_FILL_TOP) = value;
    Register(LCD_FILL_BOTTOM) = value;
    Answer(command, RESULT_OK);
    return;
  }
  case 0xC:  // TriggerCmdReqQueue
    RunCommands();
    Answer(command, RESULT_OK);
    return;
  case 0x13:  // RegisterInterruptRelayQueue
  {
    {
      const ObjectReference event(command[3]);
      SchedulerLock lock;
      if (event && !s_event)
      {
        Reference(event.Get());
        s_event = event.Get();
      }
    }
    SharedMemory* const memory = CreateObject<SharedMemory>(ObjectType::SharedMemory);
    memory->physical_address = reinterpret_cast<u32>(&s_shared);
    memory->size = PAGE_SIZE;
    Answer(command, RESULT_OK, 4);
    command[2] = 0;  // The thread's number.
    command[3] = 0;
    command[4] = CreateHandle(memory);
    return;
  }
  case 0x18:  // ImportDisplayCaptureInfo
    Answer(command, RESULT_OK, 9);
    for (u32 i = 2; i < 10; ++i)
      command[i] = 0;
    return;
  default:  // AcquireRight, ReleaseRight, and what's for HOME Menu and the 3D slider's LED.
    Answer(command, RESULT_OK);
    return;
  }
}
}  // namespace Firm
