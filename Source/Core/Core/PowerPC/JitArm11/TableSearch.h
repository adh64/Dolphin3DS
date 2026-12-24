// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Looking for a key in a table, one entry after the other. (Super Mario Galaxy 2 does it hundreds
// of times for each picture, mostly in tables of more than a thousand entries.)
//
// Almost all of the time goes into waiting for the table: it's too large for the L1 cache. Here,
// several entries are on their way at the same time.

#pragma once

#include "Core/PowerPC/JitArm11/LoopJobs.h"

namespace LoopJobs
{
class Runner;
}
namespace PowerPC
{
struct PowerPCState;
}

class TableSearch
{
public:
  void SetUp(const LoopJobs::Runner& runner);

  // At the start of a round of the loop. Does all rounds that can be done now, but leaves the one
  // that finds the key to the usual code.
  LoopJobs::Work Prepare(PowerPC::PowerPCState& state, const LoopJobs::MemoryAreas& memory,
                         const LoopJobs::Cycles& cycles);

private:
  // Nothing is left for generated code.
  LoopJobs::JobList<1> m_jobs;
};
