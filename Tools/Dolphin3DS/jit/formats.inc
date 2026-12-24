// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// (Part of harness.cpp.) Programs that compute with singles, some of which are something unusual at
// first (see guest/formats.c). Later, the JIT has to do that as fast as if nothing had happened,
// and may never leave it to the interpreter. The results have to be the same as the interpreter's.

namespace Formats
{
// See guest/formats.c.
constexpr u32 KIND = 0x80002FF8;
constexpr u32 IS_USUAL = 0x80002FF4;
constexpr u32 NOTHING_UNUSUAL = 0;
constexpr u32 SELDOM_DOUBLES = 4;

// A block goes back to one format when a time slice ends in it, and a second or more has passed.
// To see that in a short time, both the slices and that time are shorter at first. The JIT only
// looks at some of the slices: with a prime number, those don't always end at the same places.
constexpr u32 SHORT_PERIOD = 487;
constexpr u32 USUAL_PERIOD = 5000;
constexpr u64 SHORT_RETRY_TIME = 1 << 18;

static std::set<u32> s_interpreter_functions;
static u32 s_interpreted;  // instructions that a block left to the interpreter
static bool s_is_measuring;

static void OnCall(u32 target)
{
  s_interpreted += s_is_measuring && s_interpreter_functions.contains(target);
}

static void OnPoll()
{
  if (s_is_measuring || ReadGuest32(IS_USUAL) == 0)
    return;
  s_is_measuring = true;
  g_poll_period = USUAL_PERIOD;
  ResetStatistics();
  g_measured_since = g_system->GetCoreTiming().GetTicks();
}

static void FindInterpreterFunctions()
{
  for (const u32 opcode : {4u, 59u, 63u})
  {
    for (u32 sub_opcode = 0; sub_opcode < 1024; ++sub_opcode)
    {
      const u32 inst = opcode << 26 | sub_opcode << 1;
      const auto function = Interpreter::GetInterpreterOp(UGeckoInstruction{inst});
      s_interpreter_functions.insert(static_cast<u32>(reinterpret_cast<uintptr_t>(function)));
    }
  }
}

// Returns false if there's no such kind.
static bool Run(const char* path, u32 kind, bool use_jit, std::string* output)
{
  g_jit->ClearCache();
  HarnessAccess::Forget(*g_jit, kind, 0, 0);
  memset(g_ram, 0, RAM_SIZE);
  InitGuest(0x0000A032);
  u32 entry;
  if (!LoadElf(path, &entry))
    return false;
  WriteGuest32(KIND, kind);
  g_ppc->pc = g_ppc->npc = entry;
  g_ppc->gpr[1] = 0x81700000;
  g_max_ticks = g_system->GetCoreTiming().GetTicks() + 400'000'000;
  s_interpreted = 0;
  s_is_measuring = false;
  g_poll_period = SHORT_PERIOD;
  RunCore(use_jit);
  *output = g_timeout ? "STUCK" : reinterpret_cast<const char*>(g_ram + 0x3000);
  while (!output->empty() && output->back() == '\n')
    output->pop_back();
  return !output->empty();
}
}  // namespace Formats

static int FormatsMain(int argc, char** argv)
{
  using namespace Formats;
  FindInterpreterFunctions();
  g_sim.on_call = OnCall;
  HarnessAccess::RetryFormatsAfter(*g_jit, SHORT_RETRY_TIME);
  u32 runs = 0, failures = 0;
  for (int i = 1; i < argc; ++i)
  {
    double usual_cycles = 0;
    std::string expected, output;
    for (u32 kind = 0; Run(argv[i], kind, false, &expected); ++kind)
    {
      g_on_poll = OnPoll;
      Run(argv[i], kind, true, &output);
      g_on_poll = nullptr;
      const u64 ticks = g_system->GetCoreTiming().GetTicks() - std::exchange(g_measured_since, 0);
      const double cycles = static_cast<double>(g_sim.now) / static_cast<double>(ticks);
      if (kind == NOTHING_UNUSUAL)
        usual_cycles = cycles;
      const double most = usual_cycles * (kind == SELDOM_DOUBLES ? 3 : 1.1);
      const bool is_right = output == expected && s_interpreted == 0 && cycles <= most;
      ++runs;
      failures += !is_right;
      if (!is_right || getenv("SHOW"))
      {
        printf("%s, kind %u: %s, %.3f cycles per tick, %u instructions in the interpreter, "
               "result %.20s, interpreter's %.20s\n",
               argv[i], kind, is_right ? "ok" : "wrong", cycles, s_interpreted, output.c_str(),
               expected.c_str());
      }
    }
  }
  printf("formats: %u runs, %u failures\n", runs, failures);
  return failures != 0;
}
