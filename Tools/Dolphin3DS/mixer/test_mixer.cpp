// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A made-up game that makes sounds with Dolphin's DSP HLE, once with everything on one thread and
// twice with the work beside the emulated CPU: with the setting "in step", and without it. Memory,
// mails and interrupts must be the same after each frame. Without the setting, the game mustn't
// wait for the work until it has had some time.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "Common/Swap.h"
#include "Core/HW/DSPHLE/DSPHLE.h"
#include "Core/HW/DSPHLE/UCodes/AXStructs.h"
#include "Core/HW/DSPHLE/UCodes/UCodes.h"
#include "Core/System.h"
#include "test.h"

using DSP::HLE::DSPHLE;
static std::mt19937 rng,
    s_idle_rng;  // The second is for what depends on the time that things take.
static u32 R(u32 n)
{
  return n ? rng() % n : 0;
}
static bool P(int percent)
{
  return int(R(100)) < percent;
}
static std::vector<std::string> s_log;
template <typename... Args>
static void Log(const char* format, Args... args)
{
  char text[300];
  std::snprintf(text, sizeof(text), format, args...);
  s_log.push_back(text);
}

static void W16(u32 address, u16 v)
{
  v = Common::swap16(v);
  std::memcpy(g_ram + (address & 0x3FFFFFFF), &v, 2);
}
static void W32(u32 address, u32 v)
{
  v = Common::swap32(v);
  std::memcpy(g_ram + (address & 0x3FFFFFFF), &v, 4);
}
static u64 HashRam()
{
  u64 h = 1469598103934665603ull;
  for (size_t i = 0; i < 0x100000; i += 8)
  {
    u64 v;
    std::memcpy(&v, g_ram + i, 8);
    h = (h ^ v) * 1099511628211ull;
    h ^= h >> 29;
  }
  return h;
}

// Below 1 MB: what the DSP uses. Above: what the game works on meanwhile.
constexpr u32 BASE = 0x80000000, LIST = BASE + 0x1000, BUFFERS = BASE + 0x10000,
              VOICES = BASE + 0x40000, TABLES = BASE + 0xC0000;

struct Game
{
  DSPHLE* dsp;
  bool orderly;
  u32 mails_read = 0;
  s64 hold_until = 0;
  void Mail(u32 mail)
  {
    dsp->DSP_WriteMailBoxHigh(true, mail >> 16);
    dsp->DSP_WriteMailBoxLow(true, u16(mail));
  }
  bool MailWaiting() { return dsp->DSP_ReadMailBoxHigh(false) & 0x8000; }
  u32 ReadMail()
  {
    const u32 high = dsp->DSP_ReadMailBoxHigh(false);
    return high << 16 | dsp->DSP_ReadMailBoxLow(false);
  }
  void Work()  // The game's own.
  {
    for (int i = 0; i < 200; ++i)
      g_ram[0x100000 + s_idle_rng() % 0x100000]++;
  }
  // Until a mail is there, or a long time has passed.
  bool WaitForMail(const char* what)
  {
    for (int i = 0; i < 400; ++i)
    {
      if (MailWaiting())
        return true;
      if (s_idle_rng() % 5 == 0)
        Work();
      if (Now() + 25000 >= hold_until)
        g_hold_work = false;
      Advance(5000 + s_idle_rng() % 20000);
    }
    Log("%s: no mail", what);
    return false;
  }
  void ReadMails(const char* what, bool wait)
  {
    if (wait)
      WaitForMail(what);
    while (MailWaiting())
    {
      Log("%s: mail %08x", what, ReadMail());
      ++mails_read;
      Advance(100);
    }
  }
  void Reset() { dsp->DSP_WriteControlRegister(1 | (dsp->DSP_ReadControlRegister() & ~1)); }
  // The sounds' program makes room for another one, which brings it back when it's done. Then the
  // sounds' program has to say so by itself.
  void SwitchPrograms(u32 sounds_crc)
  {
    constexpr u32 NEW_PROGRAM = 0xCDD10001, RESUMED = 0xDCD10001;
    constexpr u32 GBA_CRC = 0xDD7E72D5, GBA_REQUEST = 0xABBA0000;
    constexpr u32 REQUEST = BASE + 0x100;
    const auto start = [&](u32 crc) {
      g_boot_crc = crc;
      Mail(NEW_PROGRAM);
      for (const u32 mail : {0u, 0u, 0u, BUFFERS, 0x1000u, 0u, 0x10u, 0u, 0u, 0u})
        Mail(mail);
    };
    start(GBA_CRC);
    if (!WaitForMail("GBA program"))
      return;  // A Zelda program that has got something unexpected before doesn't listen any more.
    ReadMails("GBA program", false);
    W32(REQUEST, rng());
    W32(REQUEST + 4, R(7));
    W32(REQUEST + 8, R(9) - 4);
    W32(REQUEST + 12, R(0x40000));
    W32(REQUEST + 16, REQUEST + 0x40);
    Mail(GBA_REQUEST);
    Mail(REQUEST);
    ReadMails("GBA key", true);
    start(sounds_crc);
    if (!WaitForMail("resumed") || ReadMail() != RESUMED)
    {
      std::printf("The sounds' program didn't say that it's back.\n");
      ++g_errors;
    }
    ReadMails("resumed", false);
  }
  // Before the last mail for some work: makes that take a while, and maybe too long.
  void HoldWork(int most_microseconds)
  {
    if (!orderly || !g_with_thread || g_in_step)
      return;
    hold_until = Now() + s64(486) * (s_idle_rng() % most_microseconds);
    g_hold_work = true;
  }

  u32 Buffer() { return BUFFERS + R(0x20) * 0x1000; }
  void RandomVoice(u32 address, u32 next, bool wii, u32 crc)
  {
    const size_t size = wii ? sizeof(DSP::HLE::AXPBWii) : sizeof(DSP::HLE::AXPB);
    std::vector<u8> bytes(size);
    for (auto& b : bytes)
      b = rng();
    const auto fill = [&](auto& pb) {
      pb.next_pb_hi = next >> 16;
      pb.next_pb_lo = u16(next);
      pb.src_type = P(60) ? 0 : R(3);
      pb.coef_select = R(4);
      pb.running = P(90);
      pb.is_stream = R(2);
      auto& a = pb.audio_addr;
      const int kind = R(3);
      a.looping = R(2);
      a.sample_format = kind == 0 ? 0 : kind == 1 ? 0xA : 0x19;
      u32 cur = 0x1000 + R(0x20000), end = cur + R(3000), loop = cur - R(500);
      if (kind == 0)
        for (u32* x : {&cur, &end, &loop})
          if ((*x & 15) < 2)
            *x += 2;
      a.cur_addr_hi = cur >> 16;
      a.cur_addr_lo = cur;
      a.end_addr_hi = end >> 16;
      a.end_addr_lo = end;
      a.loop_addr_hi = loop >> 16;
      a.loop_addr_lo = loop;
      pb.adpcm.pred_scale &= 0x7f;
      pb.adpcm_loop_info.pred_scale &= 0x7f;
      const u32 ratio = 0x2000 + R(0x20000);
      pb.src.ratio_hi = ratio >> 16;
      pb.src.ratio_lo = u16(ratio);
    };
    const auto cut = [&](size_t begin, size_t end) {
      bytes.erase(bytes.begin() + begin, bytes.begin() + end);
    };
    if (wii)
    {
      using namespace DSP::HLE;
      auto& pb = *reinterpret_cast<AXPBWii*>(bytes.data());
      fill(pb);
      for (auto& n : pb.updates.num_updates)
        n = P(15) ? R(4) : 0;
      const u32 updates = TABLES + 0x6000 + R(0x100) * 16;
      for (int i = 0; i < 20; ++i)
        W16(updates + i * 4, offsetof(AXPBWii, mixer) / 2 + R(18));
      pb.updates.data_hi = updates >> 16;
      pb.updates.data_lo = u16(updates);
      // The layout changed twice (AXWiiUCode::ReadPB).
      if (crc == 0xfa450138 || crc == 0xd9c4bf34 || crc == 0xadbc06bd)
        cut(offsetof(AXPBWii, hpf) + sizeof(PBHighPassFilter),
            offsetof(AXPBWii, biquad) + sizeof(PBBiquadFilter));
      if (crc != 0xfa450138)
        cut(offsetof(AXPBWii, updates), offsetof(AXPBWii, updates) + sizeof(PBUpdatesWii));
    }
    else
    {
      auto& pb = *reinterpret_cast<DSP::HLE::AXPB*>(bytes.data());
      fill(pb);
      for (auto& n : pb.updates.num_updates)
        n = P(15) ? R(4) : 0;
      const u32 updates = TABLES + 0x4000 + R(0x100) * 16;
      // They change volumes.
      for (int i = 0; i < 20; ++i)
        W16(updates + i * 4, offsetof(DSP::HLE::AXPB, mixer) / 2 + R(18));
      pb.updates.data_hi = updates >> 16;
      pb.updates.data_lo = u16(updates);
    }
    if (crc == 0x4e8a8b21)
      cut(offsetof(DSP::HLE::AXPB, lpf), offsetof(DSP::HLE::AXPB, loop_counter));
    for (size_t i = 0; i < bytes.size(); i += 2)
      W16(address + i, *reinterpret_cast<u16*>(&bytes[i]));
  }
  u32 RandomVoices(bool wii, u32 crc)
  {
    const int count = R(12);
    for (int i = 0; i < count; ++i)
      RandomVoice(VOICES + i * 0x400, i + 1 < count ? VOICES + (i + 1) * 0x400 : 0, wii, crc);
    return count ? VOICES : 0;
  }
  void RunAX(bool wii, u32 crc)
  {
    std::vector<u16> list;
    const auto address = [&](u32 a) {
      list.push_back(a >> 16);
      list.push_back(u16(a));
    };
    const bool old_wii = crc == 0xfa450138;
    list.push_back(0);
    address(Buffer());  // SETUP
    const u32 voices = RandomVoices(wii, crc);
    if (!wii)
    {
      list.push_back(2);
      address(voices);
      list.push_back(3);
      for (int i = R(5); i > 0; --i)
      {
        switch (R(6))
        {
        case 0:
          list.push_back(1);
          address(Buffer());
          for (int j = 0; j < 3; ++j)
            list.push_back(R(0x8000));
          break;
        case 1:
          list.push_back(4 + R(2));
          address(Buffer());
          address(Buffer());
          break;
        case 2:
          list.push_back(6);
          address(Buffer());
          break;
        case 3:
          if (crc == 0x4e8a8b21)
            break;
          list.push_back(0x12);
          list.push_back(R(0x8000));
          list.push_back(R(4));
          address(TABLES);
          break;
        case 4:
          list.push_back(0x13);
          for (int j = 0; j < 6; ++j)
            address(Buffer());
          break;
        case 5:
          list.push_back(0x10);
          address(Buffer());
          address(Buffer());
          break;
        }
      }
      if (P(20))  // MORE
      {
        const u32 next = LIST + 0x800;
        list.push_back(0xD);
        address(next);
        list.push_back(6);
        W16(next, 0xE);
        W32(next + 2, Buffer());
        W32(next + 6, Buffer());
        W16(next + 10, 0xF);
      }
      list.push_back(0xE);
      address(Buffer());
      address(Buffer());
      list.push_back(0xF);
    }
    else if (old_wii)
    {
      list.push_back(4);
      address(voices);
      list.push_back(5);
      list.push_back(6 + R(3));
      list.push_back(R(0x8000));
      address(Buffer());
      address(Buffer());
      list.push_back(0xC);
      address(Buffer());
      address(Buffer());
      list.push_back(0xE);
      for (int j = 0; j < 4; ++j)
        address(Buffer());
      list.push_back(0xF);
    }
    else
    {
      list.push_back(4);
      address(voices);
      list.push_back(5 + R(3));
      list.push_back(R(0x8000));
      address(Buffer());
      address(Buffer());
      list.push_back(0xB);
      if (crc != 0xd9c4bf34)  // That one always takes the full volume.
        list.push_back(R(0x8000));
      address(Buffer());
      address(Buffer());
      list.push_back(0xD);
      for (int j = 0; j < 4; ++j)
        address(Buffer());
      list.push_back(0xE);
    }
    for (size_t i = 0; i < list.size(); ++i)
      W16(LIST + i * 2, list[i]);
    Mail(0xBABE0000 | u32(list.size()));
    HoldWork(wii ? 2500 : 4500);
    Mail(LIST);
    Interfere();
  }

  bool m_was_reset = false;
  // What a game might do while the DSP is busy.
  void Interfere()
  {
    if (orderly || P(70))
      return;
    switch (R(4))
    {
    case 0:
      Work();
      break;
    case 1:
      dsp->PauseAndLock();
      dsp->UnpauseAndUnlock();
      break;
    case 2:
      Reset();
      m_was_reset = true;
      break;
    case 3:
      Advance(R(700000));
      break;
    }
  }

  // Zelda: the voices are at VOICES, 0x180 bytes each.
  u32 zelda_voices = 0;
  void RandomZeldaVoice(u32 address, bool tiny)
  {
    static const u16 sources[] = {0, 1, 3, 7, 10, 4, 11, 12, 5, 8, 9, 16, 33};
    static const u16 buffers[] = {0,      0x0D00, 0x0D60, 0x0F40, 0x0CA0, 0x0E80, 0x0EE0, 0x0C00,
                                  0x0C50, 0x0DC0, 0x0E20, 0x09A0, 0x0FA0, 0x0B00, 0x1234};
    u16 w[0xC0];
    for (auto& x : w)
      x = rng();
    w[0] = P(80);
    w[1] = P(5);
    w[2] = P(90) ? 0x400 + R(0x2000) : rng();
    w[4] = P(20);
    w[5] = P(5);
    w[6] = P(5);
    for (int c = 0; c < 6; ++c)
    {
      w[8 + c * 4] = buffers[R(15)];
      w[9 + c * 4] = R(0x8000);
      w[10 + c * 4] = R(0x8000);
    }
    w[0x28] &= 0x7F7F;
    w[0x2C] = P(40);
    w[0x30] &= 0xFFF;
    w[0x32] = R(17);
    w[0x34] = 0;
    w[0x35] = R(1000);
    const u32 aram = 0x1000 + R(0x40000) * 2, base = 0x1000 + R(0x8000) * 2,
              length = P(20) ? R(200) : R(100000), loop_start = R(1000);
    w[0x38] = aram >> 16;
    w[0x39] = aram;
    w[0x3A] = length >> 16;
    w[0x3B] = length;
    w[0x80] = sources[R(13)];
    w[0x81] = P(50);
    w[0x84] = P(40) ? 0x20 : 0;
    w[0x85] = P(10);
    w[0x88] = base >> 16;
    w[0x89] = base;
    w[0x8A] = loop_start >> 16;
    w[0x8B] = loop_start;
    w[0x8C] = base >> 16;
    w[0x8D] = base;
    w[0xA8] = P(30) ? R(0x8000) : 0;
    if (w[0x80] == 33)
    {
      w[0x8C] = 0x8000 | (TABLES >> 16 & 0xFF);
      w[0x8D] = R(0x8000);
      w[0x88] = w[0x8C];
      w[0x89] = w[0x8D];
      w[0x3A] = 0;
      w[0x3B] = R(3000);
      w[0x34] = 0;
      w[0x35] = R(100);
    }
    for (int i = 0; i < (tiny ? 0x80 : 0xC0); ++i)
      W16(address + i * 2, w[i]);
  }
  void SetUpZelda(u32 flags_no_aram, bool light)
  {
    zelda_voices = P(80) ? 0x40 : 1 + R(0x50);
    for (u32 i = 0; i < 0x50; ++i)
      RandomZeldaVoice(VOICES + i * 0x180, false);
    const u32 reverb = TABLES + 0x8000;
    for (int i = 0; i < 4; ++i)
    {
      const u32 a = reverb + i * 0x20;
      for (int j = 0; j < 16; ++j)
        W16(a + j * 2, R(0x4000));
      W16(a, P(80) ? 1 + R(3) : 0);
      W16(a + 2, 1 + R(20));
      W32(a + 4, BUFFERS + 0x20000 + i * 0x2000);
      W16(a + 8, 0x0D00);
      W16(a + 12, P(50) ? 0x0D60 : 0);
    }
    if (light)
    {
      Mail(0x81000000 | zelda_voices);
      Mail(VOICES);
      Mail(TABLES);
      Mail(TABLES + 0x1000);
      Mail(reverb);
    }
    else
    {
      Mail(5);
      Mail(0x81000000 | zelda_voices);
      Mail(VOICES);
      Mail(TABLES);
      Mail(TABLES + 0x1000);
      Mail(reverb);
      if (flags_no_aram)
      {
        Mail(2);
        Mail(0x8E000000);
        Mail(0x80000000 | TABLES);
      }
    }
    ReadMails("setup", true);
  }
  void RunZelda(bool per_frame, bool light, bool combined)
  {
    const u32 frames = 1 + R(7);
    if (P(30))
      RandomZeldaVoice(VOICES + R(0x50) * 0x180, false);
    if (!light)
      Mail(combined ? 5 : 3);
    Mail(0x82000000 | frames << 16 | R(0x2000));
    Mail(BUFFERS + R(16) * 0x800);
    Mail(BUFFERS + 0x8000 + R(16) * 0x800);
    if (combined)
    {
      Mail(0);
      Mail(0);
    }
    Interfere();
    if (m_was_reset)
      return;
    if (light)
    {
      ReadMails("start", true);
      if (P(50))
        Advance(R(100000));
      for (u32 frame = 0; frame < frames; ++frame)
      {
        const u32 before = g_interrupts;
        Mail(0);
        Interfere();
        if (m_was_reset)
          return;
        for (int i = 0; i < 500 && g_interrupts == before; ++i)
          Advance(20000);
        if (g_interrupts == before)
          Log("no interrupt");
        if (P(30))
          RandomZeldaVoice(VOICES + R(0x50) * 0x180, false);
      }
      return;
    }
    for (u32 frame = 0; frame < frames; ++frame)
    {
      if (per_frame)
      {
        Mail(0);
        Mail(rng());
        Mail(rng());
        Mail(0);
      }  // Two halves of the voices' flags.
      else
        for (u32 group = 0; group < std::max(1u, (zelda_voices + 15) / 16); ++group)
        {
          Mail(group << 16);
          Mail(group << 16 | (rng() & 0xFFFF));
          if (P(20))
            Work();
          if (P(10))
            Advance(R(300000));
        }
      Interfere();
      if (m_was_reset)
        return;
      if (P(30))
        Work();
      ReadMails("frame", true);
      if (frame + 1 == frames && !orderly)
        ReadMails("end", false);
      // The game may change its voices now.
      if (P(30))
        RandomZeldaVoice(VOICES + R(0x50) * 0x180, false);
    }
    for (int i = 0; i < 4; ++i)
    {
      Advance(200000);
      ReadMails("late", false);
    }
    Mail(0xCDD10003);
  }
};

static const u32 AX_CRCS[] = {0x3ad3b7ac, 0x4e8a8b21, 0x07f88145, 0xe2136399},
                 WII_CRCS[] = {0x347112ba, 0xfa450138, 0xadbc06bd, 0xd9c4bf34};
static const struct
{
  u32 crc;
  bool per_frame, light, combined, no_aram;
} ZELDA[] = {{0x86840740, 0, 0, 0, 0}, {0x56D36052, 1, 0, 0, 0}, {0x4BE6A5CB, 0, 1, 0, 0},
             {0xD643001F, 0, 0, 1, 1}, {0x6CA33A6D, 0, 0, 1, 0}, {0x42F64AC4, 0, 1, 0, 0}};

static std::vector<std::string> Run(u32 seed, bool with_thread, bool in_step, int frames,
                                    bool orderly)
{
  rng.seed(seed);
  s_idle_rng.seed(seed);
  s_log.clear();
  g_with_thread = with_thread;
  g_in_step = in_step;
  g_interrupts = 0;
  ResetTime();
  for (size_t i = 0; i < RAM_SIZE; i += 4)
  {
    const u32 v = rng();
    std::memcpy(g_ram + i, &v, 4);
  }
  for (size_t i = 0; i < ARAM_BYTES; i += 4)
  {
    const u32 v = rng();
    std::memcpy(g_aram + i, &v, 4);
  }
  const int kind = R(3);
  DSPHLE dsp(Core::System::GetInstance());
  dsp.Initialize(kind == 1 || (kind == 2 && P(50)), true);
  SetUpdatedDSP(&dsp);
  Game game{&dsp, orderly};
  dsp.DSP_WriteControlRegister(0);
  game.ReadMails("rom", true);
  const u32 which = R(kind == 2 ? 6 : 4);
  const u32 crc = kind == 0 ? AX_CRCS[which] : kind == 1 ? WII_CRCS[which] : ZELDA[which].crc;
  const auto boot = [&] {
    dsp.SetUCode(crc);
    game.ReadMails("boot", true);
    if (kind == 2)
    {
      if (!ZELDA[which].light)
        game.ReadMails("hello", false);
      game.SetUpZelda(ZELDA[which].no_aram, ZELDA[which].light);
    }
  };
  boot();
  for (int frame = 0; frame < frames; ++frame)
  {
    game.m_was_reset = false;
    if (kind == 2)
    {
      game.RunZelda(ZELDA[which].per_frame, ZELDA[which].light, ZELDA[which].combined);
      if (!game.m_was_reset && !ZELDA[which].light && P(10))
        game.SwitchPrograms(crc);
    }
    else
    {
      game.RunAX(kind == 1, kind == 1 ? WII_CRCS[which] : AX_CRCS[which]);
      if (!game.m_was_reset)
      {
        if (!orderly && P(20))
        {
          game.Mail(0xCDD10003);
          game.ReadMails("early", true);
        }  // Impatient.
        else
        {
          game.ReadMails("sound", true);
          if (P(10))
            game.SwitchPrograms(crc);
          else
            game.Mail(0xCDD10003);
        }
      }
    }
    if (game.m_was_reset)
    {
      game.ReadMails("reset", true);
      Advance(2000000);
      boot();
    }
    else if (!orderly && P(5) && !(kind == 2 && ZELDA[which].light))
    {
      // Another program for a while, the memory card's.
      if (kind == 2)
        game.Mail(3), game.Mail(0x82010000), game.Mail(BUFFERS), game.Mail(BUFFERS + 0x1000);
      Log("swap");
      dsp.SwapUCode(0x65d6cc6f);
      game.ReadMails("card", true);
      // The old one again, which gets replaced at once.
      dsp.SwapUCode(crc);
      dsp.SetUCode(crc);
      game.ReadMails("back", true);
      if (kind == 2)
      {
        game.ReadMails("hello", false);
        game.SetUpZelda(ZELDA[which].no_aram, ZELDA[which].light);
      }
    }
    Log("frame %d: memory %016llx", frame, (unsigned long long)HashRam());
    Advance(1000000);
  }
  if (P(50))
  {
    game.m_was_reset = false;
    if (kind == 2)
      game.RunZelda(ZELDA[which].per_frame, ZELDA[which].light, ZELDA[which].combined);
    else
      game.RunAX(kind == 1, kind == 1 ? WII_CRCS[which] : AX_CRCS[which]);
  }
  g_hold_work = false;
  SetUpdatedDSP(nullptr);
  dsp.Shutdown();
  Log("kind %d.%u: %u mails, %u interrupts", kind, which, game.mails_read,
      orderly ? g_interrupts : 0);
  return s_log;
}

static bool Compare(u32 seed, bool orderly, const char* name, const std::vector<std::string>& one,
                    const std::vector<std::string>& two)
{
  size_t i = 0;
  while (i < one.size() && i < two.size() && one[i] == two[i])
    ++i;
  const bool different = i < one.size() || i < two.size();
  if (different)
  {
    std::printf("seed %u (%s) differs at line %zu:\n  one thread:  %s\n  %s: %s\n", seed,
                orderly ? "orderly" : "wild", i, i < one.size() ? one[i].c_str() : "-", name,
                i < two.size() ? two[i].c_str() : "-");
  }
  if (std::getenv("SHOW"))
    for (size_t j = 0; j < std::max(one.size(), two.size()); ++j)
      std::printf("%3zu %-40s | %s\n", j, j < one.size() ? one[j].c_str() : "-",
                  j < two.size() ? two[j].c_str() : "-");
  return different;
}

int main(int argc, char** argv)
{
  g_cpu_thread = std::this_thread::get_id();
  const u32 first = argc > 1 ? std::atoi(argv[1]) : 1, count = argc > 2 ? std::atoi(argv[2]) : 20;
  const int frames = argc > 3 ? std::atoi(argv[3]) : 30;
  int different = 0;
  u64 mails = 0;
  for (u32 seed = first; seed < first + count; ++seed)
  {
    const bool orderly = seed & 1;
    const auto one = Run(seed, false, false, frames, orderly);
    const auto two = Run(seed, true, false, frames, orderly);
    const auto three = Run(seed, true, true, frames, orderly);
    mails += one.size();
    different += Compare(seed, orderly, "two threads", one, two);
    different += Compare(seed, orderly, "in step    ", one, three);
  }
  std::printf("%u games, %llu lines, %d differ, %u errors\n", count, (unsigned long long)mails,
              different, g_errors);
  return different || g_errors;
}
