// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Takes the place of libctru's queue for the GPU (gxqueue.c), which citro3d and the renderer use.
//
// libctru hands over up to three commands at once, as the 3DS's system runs them one after another.
// In the .firm, there's no such system: they would all start right away, and a picture would get
// copied to the screen while the GPU still draws it. So there, each one waits for the end of the
// one before.

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Firm.h"
#include "Common/CommonTypes.h"

namespace
{
gxCmdQueue_s* s_queue = nullptr;
// Whether commands start as soon as they're in the queue, and whether the GPU has any right now.
bool s_is_active = false;
volatile bool s_is_running = false;
bool s_should_stop = false;
LightLock s_lock = 1;  // Not locked.

class Lock
{
public:
  Lock() { LightLock_Lock(&s_lock); }
  ~Lock() { LightLock_Unlock(&s_lock); }
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;
};

void Submit()
{
  if (s_should_stop)
    return;
  const int max_at_once = Common::CTR::Firm::IsBareMetal() ? 1 : 3;
  while (s_queue->curEntry < s_queue->numEntries &&
         s_queue->curEntry - s_queue->lastEntry < max_at_once)
  {
    gspSubmitGxCommand(s_queue->entries[s_queue->curEntry++].data);
  }
}
}  // namespace

extern "C" {
// libctru's thread for the GPU's interrupts calls this.
void gxCmdQueueInterrupt(GSPGPU_Event event)
{
  // (A fill of two areas counts when the first one is done.)
  if (!s_is_running || event == GSPGPU_EVENT_PSC1 || event == GSPGPU_EVENT_VBlank0 ||
      event == GSPGPU_EVENT_VBlank1)
  {
    return;
  }
  gxCmdQueue_s* finished = nullptr;
  {
    Lock lock;
    ++s_queue->lastEntry;
    if (s_should_stop)
    {
      s_queue = nullptr;
      s_is_active = false;
      s_is_running = false;
      s_should_stop = false;
    }
    else if (s_queue->lastEntry < s_queue->numEntries)
    {
      Submit();
    }
    else
    {
      finished = s_queue;
      s_is_running = false;
    }
  }
  if (finished && finished->callback)
    finished->callback(finished);
}

void gxCmdQueueClear(gxCmdQueue_s* queue)
{
  if (queue == s_queue && s_is_running)
    svcBreak(USERBREAK_PANIC);
  queue->numEntries = 0;
  queue->curEntry = 0;
  queue->lastEntry = 0;
}

void gxCmdQueueAdd(gxCmdQueue_s* queue, const gxCmdEntry_s* entry)
{
  if (queue->numEntries == queue->maxEntries)
    svcBreak(USERBREAK_PANIC);
  queue->entries[queue->numEntries] = *entry;
  Lock lock;
  ++queue->numEntries;
  if (queue == s_queue && s_is_active && !s_is_running)
  {
    s_is_running = true;
    Submit();
  }
}

void gxCmdQueueRun(gxCmdQueue_s* queue)
{
  if (s_is_running)
    return;
  Lock lock;
  s_queue = queue;
  s_is_active = true;
  if (queue->lastEntry < queue->numEntries)
  {
    s_is_running = true;
    Submit();
  }
}

void gxCmdQueueStop(gxCmdQueue_s* queue)
{
  Lock lock;
  if (!s_queue)
    return;
  if (s_is_running)
  {
    s_should_stop = true;
    return;
  }
  s_queue = nullptr;
  s_is_active = false;
}

bool gxCmdQueueWait(gxCmdQueue_s* queue, s64 timeout)
{
  const u64 start = svcGetSystemTick();
  while (s_is_running)
  {
    if (timeout >= 0 && svcGetSystemTick() - start >= static_cast<u64>(timeout))
      return false;
    gspWaitForAnyEvent();
  }
  return true;
}
}
