// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// What the app's services have in common. A command is an array of words in the thread's local
// storage: a header, then the arguments. The answer replaces them: a header, the result, the rest.

#pragma once

#include "Scheduler.h"

namespace Firm
{
constexpr u32 RESULT_NOT_FOUND = 0xD88007FA;
constexpr u32 RESULT_INVALID_HANDLE = 0xD8E007F7;
constexpr u32 RESULT_INVALID_ADDRESS = 0xE0E01BF5;
constexpr u32 RESULT_OUT_OF_MEMORY = 0xD86007F3;
constexpr u32 RESULT_INVALID_ARGUMENT = 0xE0E01BEC;
constexpr u32 RESULT_NOT_IMPLEMENTED = 0xF8C007F4;

constexpr u32 GetCommandId(const u32* command)
{
  return command[0] >> 16;
}

inline void Answer(u32* command, u32 result, u32 words = 1)
{
  command[0] = (command[0] & 0xFFFF0000) | words << 6;
  command[1] = result;
}

// Handles. They hold a reference to their object.
u32 CreateHandle(Object* object);
bool CloseHandle(u32 handle);

// Keeps an object alive while somebody uses it.
class ObjectReference
{
public:
  ObjectReference(u32 handle);
  ~ObjectReference();
  ObjectReference(const ObjectReference&) = delete;
  ObjectReference& operator=(const ObjectReference&) = delete;

  Object* Get() const { return m_object; }
  explicit operator bool() const { return m_object != nullptr; }
  template <typename T>
  T* As(ObjectType type) const
  {
    return m_object && m_object->type == type ? static_cast<T*>(m_object) : nullptr;
  }

private:
  Object* m_object;
};

Session* CreateSession(ServiceHandler handler);

// "srv:", where the app gets all the others from.
void HandleServiceManager(Session* session, u32* command);
}  // namespace Firm
