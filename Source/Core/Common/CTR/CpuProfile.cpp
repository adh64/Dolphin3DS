// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/CpuProfile.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>

#include <fmt/format.h>

#include "Common/CTR/BackgroundLog.h"
#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/CacheTrial.h"
#include "Common/CTR/Cores.h"
#include "Common/Logging/Log.h"

namespace Common::CTR::CpuProfile
{
namespace
{
constexpr s64 INTERVAL_NS = 1'000'000;
constexpr size_t STACK_SIZE = 4096;
// Above every other thread of Dolphin's, so that it runs the moment its time has come.
constexpr int PRIORITY = 0x2E;

struct DetailSlot
{
  std::atomic<u32> activity{0};
  std::atomic<u32> detail{0};
  std::atomic<u32> samples{0};
};

// The numbers of the kernel's events, in the order of Event.
constexpr std::array<PerfCounterEvent, NUM_EVENTS> KERNEL_EVENTS = {
    PERFCOUNTEREVT_CORE_INST_EXECUTED,
    PERFCOUNTEREVT_CORE_INST_CACHE_MISS,
    PERFCOUNTEREVT_CORE_STALL_BY_LACK_OF_INST,
    PERFCOUNTEREVT_CORE_STALL_BY_DATA_HAZARD,
    PERFCOUNTEREVT_CORE_DATA_CACHE_READ_MISS,
    PERFCOUNTEREVT_CORE_DATA_CACHE_WRITE_MISS,
    PERFCOUNTEREVT_CORE_BRANCH_MISS_PREDICTED,
    PERFCOUNTEREVT_CORE_BRANCH_NOT_PREDICTED,
    PERFCOUNTEREVT_CORE_MAIN_TLB_MISS,
    PERFCOUNTEREVT_CORE_STALL_BY_LSU_FULL,
};
// How long each pair of events is counted at a time, in samples. The cycle counter has 32 bits and
// takes five seconds to overflow.
constexpr u32 COUNTER_INTERVAL = 100;

struct EventCount
{
  u64 events = 0;
  u64 cycles = 0;
};
// A core's counters. Only used on that core, apart from the counts.
struct Counters
{
  enum class State
  {
    Off,
    Unavailable,
    On,
  };
  const char* core_name;
  State state = State::Off;
  u32 events = 0;  // the first of the pair
  std::array<EventCount, NUM_EVENTS> counts{};
  // As this knows how fast the core is.
  CacheTrial trial{};
};
std::mutex s_counts_lock;
std::array<Counters, 2> s_counters{Counters{"game's core"}, Counters{"video core"}};

std::array<std::atomic<u32>, NUM_ACTIVITIES> s_samples;
std::array<std::atomic<u32>, MAX_VIDEO_PHASES> s_video_samples;
const std::atomic<u32>* s_video_phase = nullptr;
std::array<DetailSlot, 1024> s_details;
std::atomic<bool> s_running{false};
Thread s_thread = nullptr;

// Only the sampler thread changes the slots. A full table leaves out what it hasn't seen yet.
void CountDetail(u32 activity, u32 detail)
{
  const size_t hash = (detail ^ (detail >> 10) ^ (detail >> 21) ^ (activity << 7));
  constexpr size_t MAX_STEPS = 16;
  for (size_t step = 0; step < MAX_STEPS; ++step)
  {
    DetailSlot& slot = s_details[(hash + step) % s_details.size()];
    const u32 samples = slot.samples.load(std::memory_order_relaxed);
    if (samples == 0)
    {
      slot.activity.store(activity, std::memory_order_relaxed);
      slot.detail.store(detail, std::memory_order_relaxed);
    }
    else if (slot.activity.load(std::memory_order_relaxed) != activity ||
             slot.detail.load(std::memory_order_relaxed) != detail)
    {
      continue;
    }
    slot.samples.store(samples + 1, std::memory_order_release);
    return;
  }
}

void Count(std::atomic<u32>& samples)
{
  samples.store(samples.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

Result ControlCounter(PerfCounterOperation operation, u32 param1 = 0, u64 param2 = 0,
                      u64* out = nullptr)
{
  ctru_u64 value = 0;
  const Result result = svcControlPerformanceCounter(&value, operation, param1, param2);
  if (out)
    *out = value;
  return result;
}

// Lets this core count the next pair of events.
bool StartCounters(const Counters& counters)
{
  constexpr u32 COUNTERS = (1U << PERFCOUNTERREG_CORE_COUNT_REG_0) |
                           (1U << PERFCOUNTERREG_CORE_COUNT_REG_1) |
                           (1U << PERFCOUNTERREG_CORE_CYCLE_COUNTER);
  return R_SUCCEEDED(ControlCounter(PERFCOUNTEROP_SET_EVENT, PERFCOUNTERREG_CORE_COUNT_REG_0,
                                    KERNEL_EVENTS[counters.events])) &&
         R_SUCCEEDED(ControlCounter(PERFCOUNTEROP_SET_EVENT, PERFCOUNTERREG_CORE_COUNT_REG_1,
                                    KERNEL_EVENTS[counters.events + 1])) &&
         R_SUCCEEDED(ControlCounter(PERFCOUNTEROP_RESET, COUNTERS, COUNTERS));
}

// Also tells the trial, for which the first event has to be Instructions.
bool ReadCounters(Counters* counters)
{
  u64 first = 0, second = 0, cycles = 0;
  if (R_FAILED(ControlCounter(PERFCOUNTEROP_GET_VALUE, PERFCOUNTERREG_CORE_COUNT_REG_0, 0, &first)) ||
      R_FAILED(ControlCounter(PERFCOUNTEROP_GET_VALUE, PERFCOUNTERREG_CORE_COUNT_REG_1, 0, &second)) ||
      R_FAILED(ControlCounter(PERFCOUNTEROP_GET_VALUE, PERFCOUNTERREG_CORE_CYCLE_COUNTER, 0, &cycles)))
  {
    return false;
  }
  static_assert(KERNEL_EVENTS[0] == PERFCOUNTEREVT_CORE_INST_EXECUTED);
  const std::string result = counters->trial.OnInterval(first, cycles);
  if (!result.empty())
  {
    BackgroundLog::Write(Log::LogType::COMMON,
                         fmt::format("Caches of the {}: {}", counters->core_name, result));
  }
  std::lock_guard lk(s_counts_lock);
  EventCount* const counts = &counters->counts[counters->events];
  counts[0].events += first;
  counts[0].cycles += cycles;
  counts[1].events += second;
  counts[1].cycles += cycles;
  return true;
}

// Reads this core's counters, and goes on with the next pair of events.
void UpdateCounters(Counters* counters)
{
  static_assert(NUM_EVENTS % 2 == 0);
  bool ok = true;
  switch (counters->state)
  {
  case Counters::State::Unavailable:
    return;
  case Counters::State::Off:
    // This fails if they are on already, for another core. The calls below tell if they work.
    ControlCounter(PERFCOUNTEROP_ENABLE);
    counters->events = 0;
    break;
  case Counters::State::On:
    ok = ReadCounters(counters);
    counters->events = counters->trial.IsRunning() ? 0 : (counters->events + 2) % NUM_EVENTS;
    break;
  }
  ok = ok && StartCounters(*counters);
  counters->state = ok ? Counters::State::On : Counters::State::Unavailable;
}

void Sample(void*)
{
  u32 samples = 0;
  while (s_running.load(std::memory_order_relaxed))
  {
    svcSleepThread(INTERVAL_NS);
    if (++samples % COUNTER_INTERVAL == 0)
    {
      s_counters_due.store(true, std::memory_order_relaxed);
      UpdateCounters(&s_counters[static_cast<size_t>(Core::Video)]);
    }

    const u32 phase = s_video_phase->load(std::memory_order_relaxed);
    if (phase < MAX_VIDEO_PHASES)
      Count(s_video_samples[phase]);

    const volatile Mark& mark = *s_mark;
    const u32 activity = mark.activity;
    const u32 detail = mark.detail;
    if (activity >= NUM_ACTIVITIES)
      continue;
    Count(s_samples[activity]);
    if (activity != static_cast<u32>(Activity::Game))
      CountDetail(activity, detail);
  }
  s_counters[static_cast<size_t>(Core::Video)].trial.Stop();
}
}  // namespace

void Start(const std::atomic<u32>* video_phase)
{
  if (s_thread)
    return;
  {
    std::lock_guard lk(s_counts_lock);
    for (Counters& counters : s_counters)
      counters.counts.fill({});
  }
  s_video_phase = video_phase;
  for (auto& samples : s_samples)
    samples.store(0, std::memory_order_relaxed);
  for (auto& samples : s_video_samples)
    samples.store(0, std::memory_order_relaxed);
  for (DetailSlot& slot : s_details)
    slot.samples.store(0, std::memory_order_relaxed);
  s_running = true;
  // On the video thread's core, whose counters it reads.
  s_thread = threadCreate(Sample, nullptr, STACK_SIZE, PRIORITY, GetVideoCore(), false);
  if (!s_thread)
  {
    s_running = false;
    WARN_LOG_FMT(COMMON, "The profiler's thread didn't start");
  }
}

void Stop()
{
  if (!s_thread)
    return;
  s_running = false;
  threadJoin(s_thread, U64_MAX);
  threadFree(s_thread);
  s_thread = nullptr;
  // (The main thread and the emulated CPU's thread share a core.)
  s_counters[static_cast<size_t>(Core::EmulatedCpu)].trial.Stop();
}

void UpdateCounters()
{
  s_counters_due.store(false, std::memory_order_relaxed);
  UpdateCounters(&s_counters[static_cast<size_t>(Core::EmulatedCpu)]);
}

u64 GetTicks()
{
  return svcGetSystemTick();
}

std::array<float, NUM_EVENTS> GetEventRates(Core core)
{
  std::array<float, NUM_EVENTS> rates{};
  std::lock_guard lk(s_counts_lock);
  const Counters& counters = s_counters[static_cast<size_t>(core)];
  for (size_t i = 0; i < rates.size(); ++i)
  {
    const EventCount& count = counters.counts[i];
    rates[i] = count.cycles == 0 ? -1.0f : static_cast<float>(count.events) / count.cycles;
  }
  return rates;
}

std::string DescribeEvents(Core core)
{
  const auto rates = GetEventRates(core);
  const auto rate = [&rates](Event event) { return rates[static_cast<size_t>(event)] * 1000; };
  if (std::ranges::any_of(rates, [](float value) { return value < 0.0f; }))
    return "not counted";
  return fmt::format(
      "per 1000 cycles: {:.0f} instructions, {:.0f} cycles without instructions, {:.0f} cycles "
      "without data, {:.0f} cycles with loads and stores full; misses: {:.1f} instruction cache, "
      "{:.1f} data read, {:.1f} data write, {:.2f} TLB; branches: {:.1f} mispredicted, "
      "{:.1f} not predicted",
      rate(Event::Instructions), rate(Event::WaitingForInstructions), rate(Event::WaitingForData),
      rate(Event::LoadStoreFull), rate(Event::InstructionCacheMisses), rate(Event::DataReadMisses),
      rate(Event::DataWriteMisses), rate(Event::TlbMisses), rate(Event::MispredictedBranches),
      rate(Event::UnpredictedBranches));
}

std::array<u32, NUM_ACTIVITIES> GetSamples()
{
  std::array<u32, NUM_ACTIVITIES> samples{};
  for (size_t i = 0; i < samples.size(); ++i)
    samples[i] = s_samples[i].load(std::memory_order_relaxed);
  return samples;
}

std::array<u32, MAX_VIDEO_PHASES> GetVideoSamples()
{
  std::array<u32, MAX_VIDEO_PHASES> samples{};
  for (size_t i = 0; i < samples.size(); ++i)
    samples[i] = s_video_samples[i].load(std::memory_order_relaxed);
  return samples;
}

std::vector<Detail> GetDetails()
{
  std::vector<Detail> details;
  for (const DetailSlot& slot : s_details)
  {
    if (const u32 samples = slot.samples.load(std::memory_order_acquire))
    {
      details.push_back({static_cast<Activity>(slot.activity.load(std::memory_order_relaxed)),
                         slot.detail.load(std::memory_order_relaxed), samples});
    }
  }
  std::ranges::sort(details, std::ranges::greater{}, &Detail::samples);
  return details;
}
}  // namespace Common::CTR::CpuProfile
