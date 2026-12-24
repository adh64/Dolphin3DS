// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Plays the part of a game that talks to the Wii Remotes: it opens IOS' Bluetooth adapter, accepts
// connections, sets up channels, reads input and sends commands, with random pauses and mistakes.
// Prints what IOS answers, and when. Built once with the original files and once with the current
// ones, which leave out the updates in which nothing happens; both have to print the same.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#define private public
#include "Core/IOS/IOS.h"
#undef private
#include "Common/Swap.h"
#include "Core/ConfigManager.h"
#include "Core/CoreTiming.h"
#include "Core/HW/DSP.h"
#include "Core/HW/MMIO.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/ProcessorInterface.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/VideoInterface.h"
#include "Core/HW/WII_IPC.h"
#include "Core/HW/Wiimote.h"
#include "Core/HW/WiimoteCommon/WiimoteHid.h"
#include "Core/HW/WiimoteEmu/DesiredWiimoteState.h"
#include "Core/IOS/DI/DI.h"
#include "Core/IOS/Device.h"
#include "Core/IOS/ES/ES.h"
#include "Core/IOS/MIOS.h"
#include "Core/IOS/USB/Bluetooth/BTEmu.h"
#include "Core/IOS/USB/Bluetooth/hci.h"
#include "Core/IOS/USB/Bluetooth/l2cap.h"
#include "Core/Movie.h"
#include "Core/NetPlayProto.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/SysConf.h"
#include "Core/System.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "timing/test.h"

using Random = std::mt19937;
static u32 Range(Random& r, u32 low, u32 high)
{
  return low + r() % (high - low + 1);
}
static bool Chance(Random& r, u32 percent)
{
  return r() % 100 < percent;
}

static Core::System& s_system = Core::System::GetInstance();

template <typename... Args>
static void Print(const char* format, Args... args)
{
  printf("%12llu ", (unsigned long long)s_system.GetCoreTiming().GetTicks());
  printf(format, args...);
  putchar('\n');
}

// With SHOW=1: what the game does, too. (Not only what IOS does.)
static const bool s_show = getenv("SHOW") != nullptr;
#define SHOW(...)                                                                                  \
  do                                                                                               \
  {                                                                                                \
    if (s_show)                                                                                    \
      Print("  " __VA_ARGS__);                                                                     \
  } while (false)

static u32 Hash(const u8* data, size_t size)
{
  u32 hash = static_cast<u32>(size);
  for (size_t i = 0; i < size; ++i)
    hash = hash * 0x01000193 ^ data[i];
  return hash;
}

// ---- What the emulated IOS needs of the rest of Dolphin ----

static std::vector<u8> s_ram(0x02000000);

namespace Memory
{
static u8* Pointer(u32 address)
{
  return &s_ram[address & (s_ram.size() - 1)];
}
u8* MemoryManager::GetPointerForRange(u32 address, size_t) const
{
  return Pointer(address);
}
void MemoryManager::CopyFromEmu(void* data, u32 address, size_t size) const
{
  memcpy(data, Pointer(address), size);
}
void MemoryManager::CopyToEmu(u32 address, const void* data, size_t size)
{
  memcpy(Pointer(address), data, size);
}
void MemoryManager::Memset(u32 address, u8 value, size_t size)
{
  memset(Pointer(address), value, size);
}
std::string MemoryManager::GetString(u32 address, size_t size)
{
  const char* text = reinterpret_cast<const char*>(Pointer(address));
  return std::string(text, size == 0 ? strlen(text) : strnlen(text, size));
}
u8 MemoryManager::Read_U8(u32 address) const
{
  return *Pointer(address);
}
u16 MemoryManager::Read_U16(u32 address) const
{
  return Common::swap16(Pointer(address));
}
u32 MemoryManager::Read_U32(u32 address) const
{
  return Common::swap32(Pointer(address));
}
u64 MemoryManager::Read_U64(u32 address) const
{
  return Common::swap64(Pointer(address));
}
void MemoryManager::Write_U8(u8 value, u32 address)
{
  *Pointer(address) = value;
}
void MemoryManager::Write_U16(u16 value, u32 address)
{
  value = Common::swap16(value);
  memcpy(Pointer(address), &value, sizeof(value));
}
void MemoryManager::Write_U32(u32 value, u32 address)
{
  value = Common::swap32(value);
  memcpy(Pointer(address), &value, sizeof(value));
}
void MemoryManager::Write_U64(u64 value, u32 address)
{
  value = Common::swap64(value);
  memcpy(Pointer(address), &value, sizeof(value));
}
}  // namespace Memory

namespace Core
{
void DisplayMessage(std::string message, int)
{
  Print("message: %s", message.c_str());
}
State GetState(System&)
{
  return State::Running;
}
}  // namespace Core
u32 SConfig::GetSimulatedMemorySize() const
{
  return Memory::MEM1_SIZE_RETAIL;
}
void Host_UpdateDisasmDialog()
{
}
namespace NetPlay
{
bool IsNetPlayRunning()
{
  return false;
}
}  // namespace NetPlay
namespace Movie
{
bool MovieManager::PlayWiimote(int, WiimoteEmu::DesiredWiimoteState*)
{
  return false;
}
void MovieManager::CheckWiimoteStatus(int, const WiimoteEmu::DesiredWiimoteState&)
{
}
}  // namespace Movie

void ControllerInterface::SetCurrentInputChannel(ciface::InputChannel)
{
}
void ControllerInterface::UpdateInput()
{
}

SysConf::SysConf(std::shared_ptr<IOS::HLE::FS::FileSystem>)
{
}
SysConf::~SysConf() = default;
SysConf::Entry* SysConf::GetOrAddEntry(std::string_view key, Entry::Type type)
{
  static std::map<std::string, Entry> entries;
  return &entries.try_emplace(std::string(key), type, std::string(key)).first->second;
}
SysConf::Entry::Entry(Type type_, std::string name_) : type(type_), name(std::move(name_))
{
}
bool SysConf::Save()
{
  return true;
}

namespace IOS::HLE
{
void BackUpBTInfoSection(const SysConf*)
{
}
IOSC::IOSC(ConsoleType)
{
}
IOSC::~IOSC() = default;
IOSC::KeyEntry::KeyEntry() = default;
void ESDevice::InitializeEmulationState(CoreTiming::CoreTimingManager&)
{
}
void DIDevice::FinishDICommandCallback(Core::System&, u64, s64)
{
}
CoreTiming::EventType* DIDevice::s_finish_executing_di_command;
namespace MIOS
{
bool Load(Core::System&)
{
  return true;
}
}  // namespace MIOS
}  // namespace IOS::HLE

// These are for the tests of the video interface.
void Trace(const char*, u32, u32)
{
}
void AddBlock(u32)
{
}

// ---- The Wii Remotes ----

class TestRemote final : public WiimoteCommon::HIDWiimote
{
public:
  void EventLinked() override { Print("remote %u linked", m_index); }
  void EventUnlinked() override { Print("remote %u unlinked", m_index); }
  u8 GetWiimoteDeviceIndex() const override { return m_index; }
  void SetWiimoteDeviceIndex(u8 index) override { m_index = index; }

  void PrepareInput(WiimoteEmu::DesiredWiimoteState* state, SensorBarState) override
  {
    state->buttons.hex = 0;
  }
  void Update(const WiimoteEmu::DesiredWiimoteState&) override
  {
    ++m_updates;
    if (!m_acks.empty())
    {
      InterruptDataInputCallback(m_acks.front().data(), m_acks.front().size());
      m_acks.pop_front();
    }
    else if (Chance(m_random, m_report_percent))
    {
      const u8 report[] = {0x31,
                           static_cast<u8>(m_updates >> 8),
                           static_cast<u8>(m_updates),
                           static_cast<u8>(m_random()),
                           0,
                           0};
      InterruptDataInputCallback(report, sizeof(report));
    }
  }
  void InterruptDataOutput(const u8* data, u32 size) override
  {
    Print("remote %u gets %u bytes %08x", m_index, size, Hash(data, size));
    if (size > 1 && data[0] == 0x12)
      m_report_percent = data[1] % 101;
    const std::vector<u8> ack = {0x22, 0, 0, data[0], 0};
    // The real ones answer at once in some cases and with their next report in others.
    if (Chance(m_random, 30))
      InterruptDataInputCallback(ack.data(), ack.size());
    else
      m_acks.push_back(ack);
  }
  WiimoteCommon::ButtonData GetCurrentlyPressedButtons() override
  {
    WiimoteCommon::ButtonData buttons{};
    if (Chance(m_random, 2))
      buttons.a = 1;
    return buttons;
  }

  void Reset(u32 seed)
  {
    m_random.seed(seed);
    m_updates = 0;
    m_acks.clear();
    m_report_percent = Range(m_random, 0, 100);
  }

private:
  Random m_random;
  u8 m_index = 0;
  u32 m_updates = 0;
  u32 m_report_percent = 0;
  std::deque<std::vector<u8>> m_acks;
};

static std::array<TestRemote, 5> s_remotes;
static u32 s_remote_mask = 0;

namespace WiimoteCommon
{
HIDWiimote* GetHIDWiimoteSource(unsigned int index)
{
  return (s_remote_mask >> index & 1) != 0 ? &s_remotes[index] : nullptr;
}
}  // namespace WiimoteCommon

// ---- More devices ----

// IOS updates its devices once in this time, and gets to a request this time after it was sent.
constexpr u64 UPDATE_PERIOD = 729000000 / 1500, REQUEST_DELAY = 6000;

// Without updates, like most of them.
class PlainDevice final : public IOS::HLE::EmulationDevice
{
public:
  using EmulationDevice::EmulationDevice;
  std::optional<IOS::HLE::IPCReply> IOCtl(const IOS::HLE::IOCtlRequest&) override
  {
    return IOS::HLE::IPCReply{7};
  }
};

// Answers with one of its updates, and doesn't say when it needs the next one.
class UpdatedDevice final : public IOS::HLE::EmulationDevice
{
public:
  using EmulationDevice::EmulationDevice;
  std::optional<IOS::HLE::IPCReply> IOCtl(const IOS::HLE::IOCtlRequest& request) override
  {
    m_requests.push_back(request.address);
    return std::nullopt;
  }
  void Update() override
  {
    if (++m_updates % 3 != 0 || m_requests.empty())
      return;
    GetEmulationKernel().EnqueueIPCReply(IOS::HLE::Request{GetSystem(), m_requests.front()},
                                         m_updates);
    m_requests.pop_front();
  }

private:
  u32 m_updates = 0;
  std::deque<u32> m_requests;
};

// Answers with the first update from a certain time on, and knows when that is.
class TimedDevice final : public IOS::HLE::EmulationDevice
{
public:
  using EmulationDevice::EmulationDevice;
  std::optional<IOS::HLE::IPCReply> IOCtl(const IOS::HLE::IOCtlRequest& request) override
  {
    m_requests.emplace(GetUpdateTime() + request.request, request.address);
    return std::nullopt;
  }
  void Update() override
  {
    while (!m_requests.empty() && m_requests.begin()->first <= GetUpdateTime())
    {
      const IOS::HLE::Request request{GetSystem(), m_requests.begin()->second};
      GetEmulationKernel().EnqueueIPCReply(request, 5);
      m_requests.erase(m_requests.begin());
    }
  }
  u64 GetNextUpdateTime() const
  {
    return m_requests.empty() ? std::numeric_limits<u64>::max() : m_requests.begin()->first;
  }

private:
  // Updates often come a little late. This is when the last one should have come.
  u64 GetUpdateTime() const
  {
    return GetSystem().GetCoreTiming().GetTicks() / UPDATE_PERIOD * UPDATE_PERIOD;
  }

  std::multimap<u64, u32> m_requests;
};

// ---- The game ----

// The CPU only looks at events after some of its instructions, about this many cycles apart.
static u32 s_stop_distance;
static u64 GetNextStop(u64 time)
{
  // Now and then, IOS gets to a request at the very time of an update.
  const u64 next_update =
      (time + REQUEST_DELAY + UPDATE_PERIOD - 1) / UPDATE_PERIOD * UPDATE_PERIOD;
  for (u64 part = time / s_stop_distance;; ++part)
  {
    const u64 stop = part * s_stop_distance + (part * 0x9E3779B97F4A7C15 >> 32) % s_stop_distance;
    if (stop >= time)
      return std::min(stop, next_update - REQUEST_DELAY);
  }
}

constexpr u32 IPC_BASE = 0x0D000000;
constexpr u32 PPCMSG = IPC_BASE | 0x00, PPCCTRL = IPC_BASE | 0x04, ARMMSG = IPC_BASE | 0x08,
              PPC_IRQFLAG = IPC_BASE | 0x30, PPC_IRQMASK = IPC_BASE | 0x34;
constexpr u32 X1 = 0x01, Y2 = 0x02, Y1 = 0x04, X2 = 0x08, INTERRUPTS = 0x30;
constexpr u32 IPC_INTERRUPT = 0x40000000;

constexpr u32 FIRST_REQUEST = 0x01000000, REQUEST_SIZE = 0x1000;
constexpr u32 VECTORS = 0x40, PARAMETERS = 0x100, BUFFER = 0x200, BUFFER_SIZE = 0x400;

class Game
{
public:
  Game(MMIO::Mapping* mmio, u32 seed)
      : m_random(seed), m_mmio(*mmio), m_mistakes(Range(m_random, 0, 2) * 5),
        m_repost_delay(Chance(m_random, 50) ? 20000 : 3000000)
  {
    Write(PPC_IRQMASK, IPC_INTERRUPT);
    Write(PPCCTRL, INTERRUPTS);
    After(1000, [this] { Open("/dev/usb/oh1/57e/305"); });
    for (u32 i = Range(m_random, 0, 3); i != 0; --i)
      After(Range(m_random, 0, 300000000), [this] { Disturb(); });
  }

  // The next time at which the game does something.
  u64 GetNextTime() const { return m_actions.empty() ? ~u64(0) : m_actions.begin()->first; }
  void RunNextAction()
  {
    const auto action = std::move(m_actions.begin()->second);
    m_actions.erase(m_actions.begin());
    action();
  }

  void CheckInterrupt()
  {
    const bool is_set =
        (s_system.GetProcessorInterface().GetCause() & ProcessorInterface::INT_CAUSE_WII_IPC) != 0;
    if (!is_set || m_is_handler_planned)
      return;
    m_is_handler_planned = true;
    After(Range(m_random, 50, Chance(m_random, 5) ? 50000 : 1500), [this] { HandleInterrupt(); });
  }

private:
  enum class Kind
  {
    None,
    Open,
    Close,
    Command,
    Events,
    PacketsIn,
    PacketOut,
    Other,
    Forgotten,
  };

  u32 Read(u32 address) { return m_mmio.Read<u32>(s_system, address); }
  void Write(u32 address, u32 value) { m_mmio.Write<u32>(s_system, address, value); }

  void After(u64 ticks, std::function<void()> action)
  {
    m_actions.emplace(GetNextStop(s_system.GetCoreTiming().GetTicks() + ticks), std::move(action));
  }
  // Mostly soon, sometimes much later
  u64 Pause() { return Range(m_random, 100, Chance(m_random, 80) ? 30000 : 20000000); }

  // ---- Requests ----

  // Returns the request's address, or 0 if there is no more room.
  u32 NewRequest(Kind kind, u32 command, u32 fd)
  {
    for (u32 i = 0; i < m_requests.size(); ++i)
    {
      if (m_requests[i] != Kind::None)
        continue;
      m_requests[i] = kind;
      auto& memory = s_system.GetMemory();
      const u32 address = FIRST_REQUEST + i * REQUEST_SIZE;
      memory.Memset(address, 0, REQUEST_SIZE);
      memory.Write_U32(command, address);
      memory.Write_U32(fd, address + 8);
      return address;
    }
    return 0;
  }

  void Send(u32 address)
  {
    m_waiting.push_back(address);
    SendNext();
  }
  void SendNext()
  {
    if (!m_can_send || m_waiting.empty())
      return;
    m_can_send = false;
    SHOW("sends %08x", m_waiting.front());
    Write(PPCMSG, m_waiting.front());
    m_waiting.pop_front();
    Write(PPCCTRL, INTERRUPTS | X1);
  }

  void HandleInterrupt()
  {
    m_is_handler_planned = false;
    const u32 control = Read(PPCCTRL);
    SHOW("interrupt, control %02x", control);
    if ((control & Y1) != 0)
    {
      const u32 address = Read(ARMMSG);
      Write(PPCCTRL, INTERRUPTS | Y1);
      Write(PPC_IRQFLAG, IPC_INTERRUPT);
      HandleReply(address);
      Write(PPCCTRL, INTERRUPTS | X2);
    }
    if ((control & Y2) != 0)
    {
      Write(PPCCTRL, INTERRUPTS | Y2);
      Write(PPC_IRQFLAG, IPC_INTERRUPT);
      m_can_send = true;
      SendNext();
    }
    if ((control & (Y1 | Y2)) == 0)
      Write(PPC_IRQFLAG, IPC_INTERRUPT);
  }

  void Open(const char* path)
  {
    const u32 address = NewRequest(Kind::Open, IOS::HLE::IPC_CMD_OPEN, 0);
    if (address == 0)
      return;
    auto& memory = s_system.GetMemory();
    memory.CopyToEmu(address + PARAMETERS, path, strlen(path) + 1);
    memory.Write_U32(address + PARAMETERS, address + 0xC);
    Send(address);
  }

  void Close(u32 fd)
  {
    if (const u32 address = NewRequest(Kind::Close, IOS::HLE::IPC_CMD_CLOSE, fd))
      Send(address);
  }

  // Input parameters of 1 or 2 bytes, then one buffer
  void SendVectors(u32 address, u32 number, std::initializer_list<std::pair<u32, u32>> inputs,
                   u32 buffer_size)
  {
    auto& memory = s_system.GetMemory();
    u32 vector = address + VECTORS, parameter = address + PARAMETERS;
    memory.Write_U32(number, address + 0xC);
    memory.Write_U32(inputs.size(), address + 0x10);
    memory.Write_U32(1, address + 0x14);
    memory.Write_U32(vector, address + 0x18);
    for (const auto& [value, size] : inputs)
    {
      if (size == 1)
        memory.Write_U8(value, parameter);
      else
        memory.Write_U16(value, parameter);
      memory.Write_U32(parameter, vector);
      memory.Write_U32(size, vector + 4);
      vector += 8;
      parameter += 0x20;
    }
    memory.Write_U32(address + BUFFER, vector);
    memory.Write_U32(buffer_size, vector + 4);
    Send(address);
  }

  void SendCommand(u16 command, const std::vector<u8>& parameters)
  {
    const u32 address = NewRequest(Kind::Command, IOS::HLE::IPC_CMD_IOCTLV, m_fd);
    if (address == 0 || !m_is_open)
      return Forget(address);
    std::vector<u8> data = {static_cast<u8>(command), static_cast<u8>(command >> 8),
                            static_cast<u8>(parameters.size())};
    data.insert(data.end(), parameters.begin(), parameters.end());
    s_system.GetMemory().CopyToEmu(address + BUFFER, data.data(), data.size());
    const u32 size = static_cast<u32>(data.size());
    SendVectors(address, IOS::HLE::USB::IOCTLV_USBV0_CTRLMSG,
                {{0x20, 1}, {0, 1}, {0, 2}, {0, 2}, {Common::swap16(size), 2}, {0, 1}}, size);
  }

  // Buffers for events, and for packets of the Wii Remotes
  void PostBuffer(Kind kind)
  {
    const u32 address = NewRequest(kind, IOS::HLE::IPC_CMD_IOCTLV, m_fd);
    if (address == 0 || !m_is_open)
      return Forget(address);
    const bool is_events = kind == Kind::Events;
    SendVectors(address,
                is_events ? IOS::HLE::USB::IOCTLV_USBV0_INTRMSG :
                            IOS::HLE::USB::IOCTLV_USBV0_BLKMSG,
                {{is_events ? 0x81u : 0x82u, 1}, {BUFFER_SIZE, 2}}, BUFFER_SIZE);
  }
  void PostBufferLater(Kind kind)
  {
    const u32 delay = Range(m_random, 100, Chance(m_random, 90) ? 5000 : m_repost_delay);
    After(delay, [this, kind] { PostBuffer(kind); });
  }

  void SendPacket(u16 connection, u16 channel, const std::vector<u8>& data)
  {
    const u32 address = NewRequest(Kind::PacketOut, IOS::HLE::IPC_CMD_IOCTLV, m_fd);
    if (address == 0 || !m_is_open)
      return Forget(address);
    std::vector<u8> packet(8);
    const u16 size = static_cast<u16>(data.size());
    const u16 header[4] = {static_cast<u16>(HCI_MK_CON_HANDLE(connection, HCI_PACKET_START, 0)),
                           static_cast<u16>(size + 4), size, channel};
    memcpy(packet.data(), header, sizeof(header));
    packet.insert(packet.end(), data.begin(), data.end());
    s_system.GetMemory().CopyToEmu(address + BUFFER, packet.data(), packet.size());
    const u32 packet_size = static_cast<u32>(packet.size());
    SendVectors(address, IOS::HLE::USB::IOCTLV_USBV0_BLKMSG, {{0x02, 1}, {packet_size, 2}},
                packet_size);
  }
  void SendSignal(u16 connection, u8 code, u8 ident, const std::vector<u16>& words)
  {
    std::vector<u8> data = {code, ident, static_cast<u8>(words.size() * 2), 0};
    for (const u16 word : words)
    {
      data.push_back(static_cast<u8>(word));
      data.push_back(static_cast<u8>(word >> 8));
    }
    SendPacket(connection, L2CAP_SIGNAL_CID, data);
  }

  void Forget(u32 address)
  {
    if (address != 0)
      m_requests[(address - FIRST_REQUEST) / REQUEST_SIZE] = Kind::None;
  }

  // ---- Answers ----

  void HandleReply(u32 address)
  {
    auto& memory = s_system.GetMemory();
    const u32 index = (address - FIRST_REQUEST) / REQUEST_SIZE;
    if (index >= m_requests.size())
    {
      Print("reply for %08x", address);
      return;
    }
    const Kind kind = std::exchange(m_requests[index], Kind::None);
    const s32 result = static_cast<s32>(memory.Read_U32(address + 4));
    const u8* const data = memory.GetPointerForRange(address + BUFFER, BUFFER_SIZE);
    Print("reply %u for request %u: %d, %08x", static_cast<u32>(kind), index, result,
          Hash(data, BUFFER_SIZE));
    const std::vector<u8> buffer(data, data + BUFFER_SIZE);
    switch (kind)
    {
    case Kind::Open:
      if (result >= 0)
        HandleOpen(static_cast<u32>(result), memory.GetString(memory.Read_U32(address + 0xC)));
      break;
    case Kind::Events:
      HandleEvent(buffer);
      PostBufferLater(kind);
      break;
    case Kind::PacketsIn:
      HandlePacket(buffer);
      PostBufferLater(kind);
      break;
    default:
      break;
    }
  }

  void HandleOpen(u32 fd, const std::string& path)
  {
    if (path != "/dev/usb/oh1/57e/305")
    {
      // Used once or twice, and closed again
      for (u32 i = Range(m_random, 1, 2); i != 0; --i)
      {
        After(Pause(), [this, fd] {
          const u32 address = NewRequest(Kind::Other, IOS::HLE::IPC_CMD_IOCTL, fd);
          if (address == 0)
            return;
          const u32 time = Range(m_random, 0, 8) * UPDATE_PERIOD / 2 + Range(m_random, 0, 1);
          s_system.GetMemory().Write_U32(time, address + 0xC);
          Send(address);
        });
      }
      After(Range(m_random, 1000, 200000000), [this, fd] { Close(fd); });
      return;
    }

    m_fd = fd;
    m_is_open = true;
    m_channels.clear();
    PostBufferLater(Kind::Events);
    if (Chance(m_random, 80))
      PostBufferLater(Kind::PacketsIn);
    else
      After(Range(m_random, 1000, 400000000), [this] { PostBuffer(Kind::PacketsIn); });
    After(Pause(), [this] { SendCommand(HCI_CMD_RESET, {}); });
    u64 time = 50000;
    for (const u16 command : {HCI_CMD_READ_BUFFER_SIZE, HCI_CMD_READ_LOCAL_VER, HCI_CMD_READ_BDADDR,
                              HCI_CMD_READ_LOCAL_FEATURES, HCI_CMD_WRITE_PAGE_TIMEOUT,
                              HCI_CMD_WRITE_INQUIRY_MODE, HCI_CMD_WRITE_PAGE_SCAN_TYPE})
    {
      time += Pause();
      After(time, [this, command] { SendCommand(command, std::vector<u8>(8)); });
    }
    After(time + Pause(), [this] { SendCommand(HCI_CMD_WRITE_SCAN_ENABLE, {2}); });
  }

  void HandleEvent(const std::vector<u8>& event)
  {
    if (Chance(m_random, m_mistakes))
      return;
    const std::vector<u8> address(event.begin() + 2, event.begin() + 8);
    switch (event[0])
    {
    case HCI_EVENT_CON_REQ:
      After(Pause(), [this, address] {
        std::vector<u8> parameters = address;
        parameters.push_back(1);
        SendCommand(HCI_CMD_ACCEPT_CON, parameters);
      });
      break;
    case HCI_EVENT_CON_COMPL:
    {
      const u8 low = event[3], high = event[4];
      m_connection = low | high << 8;
      for (const u16 command :
           {HCI_CMD_READ_REMOTE_VER_INFO, HCI_CMD_READ_REMOTE_FEATURES, HCI_CMD_READ_CLOCK_OFFSET,
            HCI_CMD_CHANGE_CON_PACKET_TYPE, HCI_CMD_WRITE_LINK_POLICY_SETTINGS, HCI_CMD_AUTH_REQ,
            HCI_CMD_WRITE_LINK_SUPERVISION_TIMEOUT, HCI_CMD_SNIFF_MODE})
      {
        if (Chance(m_random, 60))
        {
          After(Pause(), [this, command, low, high] {
            SendCommand(command, {low, high, 0x18, 0xCC, 0x08, 0, 0x08, 0, 4, 0});
          });
        }
      }
      if (Chance(m_random, 30))
      {
        const u64 time = Pause();
        const bool at_once = Chance(m_random, 50);
        for (const u16 type : {L2CAP_PSM_SDP, L2CAP_PSM_HID_CNTL, L2CAP_PSM_HID_INTR})
          After(at_once ? time : Pause(), [this, type] { OpenChannel(type); });
      }
      break;
    }
    case HCI_EVENT_LINK_KEY_REQ:
      After(Pause(), [this, address] {
        std::vector<u8> parameters = address;
        parameters.resize(6 + 16, 0xA0);
        SendCommand(Chance(m_random, 70) ? HCI_CMD_LINK_KEY_REP : HCI_CMD_LINK_KEY_NEG_REP,
                    parameters);
      });
      break;
    }
  }

  // Mostly the Wii Remote opens the channels, but the game can do that, too.
  void OpenChannel(u16 type)
  {
    const u16 own = m_next_channel++;
    m_channels[own] = {m_connection, L2CAP_NULL_CID, type};
    SendSignal(m_connection, L2CAP_CONNECT_REQ, static_cast<u8>(own), {type, own});
  }

  void HandlePacket(const std::vector<u8>& packet)
  {
    u16 header[4];
    memcpy(header, packet.data(), sizeof(header));
    const u16 connection = HCI_CON_HANDLE(header[0]);
    if (header[3] != L2CAP_SIGNAL_CID || Chance(m_random, m_mistakes))
      return;
    const u8 code = packet[8], ident = packet[9];
    std::array<u16, 8> words;
    memcpy(words.data(), &packet[12], sizeof(words));
    switch (code)
    {
    case L2CAP_CONNECT_REQ:
    {
      // Input comes on the channel that the Wii Remote opens as the second one.
      const u16 own = m_next_channel++, other = words[1];
      m_channels[own] = {connection, other, words[0]};
      After(Pause(), [=, this] {
        SendSignal(connection, L2CAP_CONNECT_RSP, ident, {own, other, L2CAP_SUCCESS, 0});
      });
      // The Wii Remote's end of the channel is configured, too.
      After(100000 + Pause(), [=, this] {
        SendSignal(connection, L2CAP_CONFIG_REQ, ident, {other, 0, 0x0201, 640});
      });
      break;
    }
    case L2CAP_CONNECT_RSP:
    {
      const u16 other = words[0];
      const auto channel = m_channels.find(words[1]);
      if (channel == m_channels.end() || words[2] != L2CAP_SUCCESS)
        break;
      channel->second.remote_id = other;
      After(Pause(), [=, this] {
        SendSignal(connection, L2CAP_CONFIG_REQ, ident, {other, 0, 0x0201, 640});
      });
      break;
    }
    case L2CAP_CONFIG_REQ:
    {
      const auto channel = m_channels.find(words[0]);
      if (channel == m_channels.end())
        break;
      const u16 other = channel->second.remote_id;
      After(Pause(), [=, this] {
        SendSignal(connection, L2CAP_CONFIG_RSP, ident, {other, 0, L2CAP_SUCCESS});
        if (channel->second.type == L2CAP_PSM_HID_INTR)
          After(Pause(), [this] { SendReport(); });
      });
      break;
    }
    }
  }

  // A report for a Wii Remote, and then another one
  void SendReport()
  {
    const auto channel = std::ranges::find_if(m_channels, [](const auto& entry) {
      return entry.second.type == L2CAP_PSM_HID_INTR && entry.second.remote_id != L2CAP_NULL_CID;
    });
    if (!m_is_open || channel == m_channels.end())
      return;
    std::vector<u8> report(Range(m_random, 3, 20));
    std::ranges::generate(report, std::ref(m_random));
    report[0] = 0xA2;
    report[1] = Range(m_random, 0x10, 0x19);
    SendPacket(channel->second.connection, channel->second.remote_id, report);
    if (Chance(m_random, 95))
    {
      After(Range(m_random, 1000, Chance(m_random, 50) ? 300000 : 40000000),
            [this] { SendReport(); });
    }
  }

  // Something that doesn't happen all the time
  void Disturb()
  {
    switch (Range(m_random, 0, 7))
    {
    case 0:
      SendCommand(HCI_CMD_DISCONNECT,
                  {static_cast<u8>(m_connection), static_cast<u8>(m_connection >> 8), 0x13});
      m_channels.clear();
      break;
    case 1:
      SendCommand(HCI_CMD_WRITE_SCAN_ENABLE, {static_cast<u8>(Range(m_random, 0, 3))});
      break;
    case 2:
      if (std::exchange(m_is_open, false))
      {
        Close(m_fd);
        // There may never be an answer for the buffers now.
        std::ranges::replace(m_requests, Kind::Events, Kind::Forgotten);
        std::ranges::replace(m_requests, Kind::PacketsIn, Kind::Forgotten);
        After(Range(m_random, 1000, 100000000), [this] { Open("/dev/usb/oh1/57e/305"); });
      }
      break;
    case 3:
      SendCommand(HCI_CMD_RESET, {});
      break;
    case 4:
      Open("/dev/plain");
      break;
    case 5:
      Open("/dev/updated");
      break;
    case 6:
      Open("/dev/timed");
      break;
    case 7:
      SendCommand(HCI_CMD_INQUIRY, {0, 0, 0, 5, 0});
      break;
    }
    if (Chance(m_random, 80))
      After(Range(m_random, 1000, 200000000), [this] { Disturb(); });
  }

  struct Channel
  {
    u16 connection;
    u16 remote_id;
    u16 type;
  };

  Random m_random;
  MMIO::Mapping& m_mmio;
  std::multimap<u64, std::function<void()>> m_actions;
  std::array<Kind, 64> m_requests{};
  std::deque<u32> m_waiting;
  bool m_can_send = true;
  bool m_is_handler_planned = false;

  u32 m_mistakes;
  u32 m_repost_delay;
  bool m_is_open = false;
  u32 m_fd = 0;
  u16 m_connection = 0;
  u16 m_next_channel = 0x40;
  std::map<u16, Channel> m_channels;
};

int main(int argc, char** argv)
{
  const u32 seed = atoi(argv[1]), cases = atoi(argv[2]);
  const u32 first = getenv("CASE") ? atoi(getenv("CASE")) : 0;
  auto& core_timing = s_system.GetCoreTiming();
  auto& downcount = s_system.GetPPCState().downcount;
  u64 total_ticks = 0, advances = 0;
  s_system.SetIsWii(true);
  for (u32 c = first; c < cases; ++c)
  {
    printf("case %u\n", c);
    Random random(seed * 100000 + c);
    s_remote_mask = Chance(random, 70) ? 1 : random() % 32;
    for (TestRemote& remote : s_remotes)
      remote.Reset(random());
    s_stop_distance = Chance(random, 70) ? 64 : Chance(random, 50) ? 4096 : 65536;

    core_timing.Init();
    s_system.GetSystemTimers().PreInit();
    if (c == first)
      s_system.GetVideoInterface().Init();
    s_system.GetVideoInterface().Preset(true);
    s_system.GetProcessorInterface().Init();
    s_system.GetDSP().Init(true);
    s_system.GetWiiIPC().Init();
    IOS::HLE::Init(s_system);
    s_system.GetSystemTimers().Init();
    IOS::HLE::EmulationKernel& ios = *s_system.GetIOS();
    ios.AddDevice(std::make_unique<PlainDevice>(ios, "/dev/plain"));
    ios.AddDevice(std::make_unique<UpdatedDevice>(ios, "/dev/updated"));
    ios.AddDevice(std::make_unique<TimedDevice>(ios, "/dev/timed"));
    ios.AddDevice(std::make_unique<IOS::HLE::BluetoothEmuDevice>(ios, "/dev/usb/oh1/57e/305"));

    MMIO::Mapping mmio;
    s_system.GetWiiIPC().RegisterMMIO(&mmio, IPC_BASE);
    Game game(&mmio, random());

    core_timing.Advance();
    // In a few seconds, Wii Remotes that have lost their connection ask for a new one.
    const u64 end = 729000000ull * (Chance(random, 30) ? 5 : 1);
    while (core_timing.GetTicks() < end)
    {
      const u64 now = core_timing.GetTicks();
      const u64 slice_end = GetNextStop(now + std::max(downcount, 0));
      const u64 next = game.GetNextTime();
      if (next < slice_end)
      {
        downcount -= static_cast<int>(next - now);
        game.RunNextAction();
      }
      else
      {
        downcount -= static_cast<int>(slice_end - now);
        core_timing.Advance();
        ++advances;
      }
      game.CheckInterrupt();
    }
    total_ticks += core_timing.GetTicks();

    s_system.SetIOS(nullptr);
    s_system.GetSystemTimers().Shutdown();
    s_system.GetDSP().Shutdown();
    core_timing.Shutdown();
  }
  fprintf(stderr, "%u cases, %.0f slices per emulated second\n", cases - first,
          advances / (total_ticks / 729e6));
}
