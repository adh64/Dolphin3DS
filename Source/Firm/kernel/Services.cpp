// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Services.h"

#include <cstring>

#include "Crash.h"
#include "Files.h"
#include "Graphics.h"
#include "Input.h"
#include "Time.h"

namespace Firm
{
// A handle is the place in this table, and a count that tells old ones from new ones.
constexpr u32 MAX_HANDLES = 1024;
constexpr u32 COUNT_SHIFT = 15;
static Object* s_objects[MAX_HANDLES];
static u16 s_counts[MAX_HANDLES];
static u32 s_next_handle = 1;

constexpr u32 CURRENT_THREAD = 0xFFFF8000;
constexpr u32 CURRENT_PROCESS = 0xFFFF8001;
static Object s_process = {ObjectType::Process, {}, false, 1, nullptr, nullptr};

u32 CreateHandle(Object* object)
{
  SchedulerLock lock;
  for (u32 i = 0; i < MAX_HANDLES; ++i)
  {
    const u32 place = (s_next_handle + i) % MAX_HANDLES;
    if (place == 0 || s_objects[place])
      continue;
    s_next_handle = place + 1;
    s_objects[place] = object;
    s_counts[place] = s_counts[place] % 0x7FFF + 1;
    return static_cast<u32>(s_counts[place]) << COUNT_SHIFT | place;
  }
  Panic("Too many handles", 0);
}

// Needs the lock.
static u32 FindHandle(u32 handle)
{
  const u32 place = handle & ((1u << COUNT_SHIFT) - 1);
  if (place == 0 || place >= MAX_HANDLES || !s_objects[place] ||
      s_counts[place] != handle >> COUNT_SHIFT)
  {
    return 0;
  }
  return place;
}

// Files have to be closed by the ARM9 first, for which we may have to wait.
static void ReleaseObject(Object* object)
{
  {
    SchedulerLock lock;
    const bool has_work = object->references == 1 && object->type == ObjectType::Session &&
                          static_cast<Session*>(object)->on_close;
    if (!has_work)
    {
      Release(object);
      return;
    }
  }
  // Nobody else knows it any more.
  Session* const session = static_cast<Session*>(object);
  session->on_close(session);
  SchedulerLock lock;
  Release(object);
}

bool CloseHandle(u32 handle)
{
  Object* object;
  {
    SchedulerLock lock;
    const u32 place = FindHandle(handle);
    if (place == 0)
      return false;
    object = s_objects[place];
    s_objects[place] = nullptr;
  }
  ReleaseObject(object);
  return true;
}

ObjectReference::ObjectReference(u32 handle) : m_object(nullptr)
{
  SchedulerLock lock;
  if (handle == CURRENT_THREAD)
    m_object = GetCurrentThread();
  else if (handle == CURRENT_PROCESS)
    m_object = &s_process;
  else if (const u32 place = FindHandle(handle); place != 0)
    m_object = s_objects[place];
  if (m_object)
    Reference(m_object);
}

ObjectReference::~ObjectReference()
{
  if (m_object)
    ReleaseObject(m_object);
}

Session* CreateSession(ServiceHandler handler)
{
  Session* const session = CreateObject<Session>(ObjectType::Session);
  session->handler = handler;
  return session;
}

// The applet manager. There are no applets and there's no HOME Menu.
static void HandleApplets(Session*, u32* command)
{
  static Mutex* s_lock;
  switch (GetCommandId(command))
  {
  case 0x1:  // GetLockHandle
    if (!s_lock)
      s_lock = CreateObject<Mutex>(ObjectType::Mutex);
    {
      SchedulerLock lock;
      Reference(s_lock);
    }
    Answer(command, RESULT_OK, 5);
    command[2] = 0;
    command[3] = 0;
    command[4] = 0;
    command[5] = CreateHandle(s_lock);
    return;
  case 0x102:  // CheckNew3DS
  case 0x101:  // CheckNew3DSApp
    Answer(command, RESULT_OK, 2);
    command[2] = 1;
    return;
  default:
    Answer(command, RESULT_OK, 2);
    command[2] = 0;
    return;
  }
}

// ptm:*. The cores always run at their highest speed.
static void HandlePower(Session*, u32* command)
{
  Answer(command, RESULT_OK, 2);
  command[2] = GetCommandId(command) == 0x7 ? GetBatteryLevel() : 0;
}

// cfg:u
static void HandleSettings(Session*, u32* command)
{
  const u32 id = GetCommandId(command);
  const u32 size = command[1];
  const u32 block = command[2];
  const u32 out = command[4];
  Answer(command, RESULT_OK, 2);
  command[2] = 0;
  if (id == 0x1)  // GetConfigInfoBlk2
  {
    std::memset(reinterpret_cast<void*>(out), 0, size);
    constexpr u32 LANGUAGE = 0xA0002;
    if (block == LANGUAGE && size != 0)
      Register<u8>(out) = 1;  // English.
  }
  else if (id == 0x2)  // SecureInfoGetRegion
  {
    command[2] = 2;  // Europe.
  }
  else if (id == 0x5)  // GetSystemModel
  {
    command[2] = GetSystemModel();
  }
}

// ps:ps. Only used to start random number generators.
static void HandleSecurity(Session*, u32* command)
{
  if (GetCommandId(command) != 0xD)
  {
    Answer(command, RESULT_NOT_IMPLEMENTED);
    return;
  }
  const u32 size = command[1];
  u8* const out = reinterpret_cast<u8*>(command[3]);
  static u64 s_state = 0x9E3779B97F4A7C15;
  for (u32 i = 0; i < size; ++i)
  {
    s_state ^= GetTicks();
    s_state ^= s_state << 13;
    s_state ^= s_state >> 7;
    s_state ^= s_state << 17;
    out[i] = static_cast<u8>(s_state >> 24);
  }
  Answer(command, RESULT_OK);
}

struct Service
{
  char name[9];
  ServiceHandler handler;
};

static constexpr Service SERVICES[] = {
    {"fs:USER", HandleFileSystem}, {"gsp::Gpu", HandleGraphics}, {"hid:USER", HandleButtons},
    {"hid:SPVR", HandleButtons},   {"ir:rst", HandleRightStick}, {"APT:U", HandleApplets},
    {"APT:S", HandleApplets},      {"APT:A", HandleApplets},     {"ptm:u", HandlePower},
    {"ptm:sysm", HandlePower},     {"cfg:u", HandleSettings},    {"ps:ps", HandleSecurity},
};

void HandleServiceManager(Session*, u32* command)
{
  switch (GetCommandId(command))
  {
  case 0x1:  // RegisterClient
    Answer(command, RESULT_OK);
    return;
  case 0x2:  // EnableNotification
    Answer(command, RESULT_OK, 3);
    command[2] = 0;
    // There never is one.
    command[3] = CreateHandle(CreateObject<Semaphore>(ObjectType::Semaphore));
    return;
  case 0x5:  // GetServiceHandle
  {
    char name[9] = {};
    const u32 length = command[3];
    if (length <= 8)
      std::memcpy(name, &command[1], length);
    for (const Service& service : SERVICES)
    {
      if (std::strcmp(service.name, name) != 0)
        continue;
      Answer(command, RESULT_OK, 3);
      command[2] = 0;
      command[3] = CreateHandle(CreateSession(service.handler));
      return;
    }
    Answer(command, RESULT_NOT_FOUND);
    return;
  }
  default:
    Answer(command, RESULT_OK);
    return;
  }
}
}  // namespace Firm
