// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Files.h"

#include <algorithm>
#include <cstring>

#include "../Mailbox.h"

#include "Clock.h"
#include "Crash.h"
#include "Interrupts.h"
#include "Memory.h"
#include "Scheduler.h"
#include "Screen.h"
#include "Services.h"
#include "Time.h"

#include "arm11/drivers/interrupt.h"
#include "drivers/pxi.h"

namespace Firm
{
static_assert(MAILBOX_ADDRESS == PXI_PAGE && MAILBOX_ADDRESS + MAILBOX_SIZE == PAGE_TABLE);

// FatFs's own numbers.
enum FatResult : u32
{
  FAT_OK = 0,
  FAT_NO_FILE = 4,
  FAT_NO_PATH = 5,
  FAT_INVALID_NAME = 6,
  FAT_DENIED = 7,
  FAT_EXISTS = 8,
  FAT_INVALID_OBJECT = 9,
};
constexpr u32 FAT_READ = 0x01;
constexpr u32 FAT_WRITE = 0x02;
constexpr u32 FAT_CREATE_NEW = 0x04;
constexpr u32 FAT_CREATE_ALWAYS = 0x08;
constexpr u32 FAT_OPEN_ALWAYS = 0x10;
constexpr u32 FAT_READ_ONLY = 0x01;
constexpr u32 FAT_HIDDEN = 0x02;
constexpr u32 FAT_FOLDER = 0x10;
constexpr u32 FAT_ARCHIVE = 0x20;

// The 3DS's results, which libctru turns into errno.
constexpr u32 FS_EXISTS = 0xC82044BE;
constexpr u32 FS_NO_SPACE = 0xC86044D2;
constexpr u32 FS_NOT_FOUND = 0xC8804478;
constexpr u32 FS_INVALID_PATH = 0xE0E046BE;
constexpr u32 FS_PATH_TOO_LONG = 0xE0E046BF;
constexpr u32 FS_ERROR = 0xC8A04000;

constexpr u32 OPEN_READ = 1;
constexpr u32 OPEN_WRITE = 2;
constexpr u32 OPEN_CREATE = 4;

constexpr u32 PATH_ASCII = 3;
constexpr u32 PATH_UTF16 = 4;

constexpr u32 ARCHIVE_ROMFS = 3;

// The largest part of a file that one request moves.
constexpr u32 MAX_REQUEST = 0x80000;
// Sectors only go straight to an address that's a multiple of 4. Others go through this.
constexpr u32 BOUNCE_SIZE = 0x10000;

static Mailbox* const s_mailbox = reinterpret_cast<Mailbox*>(MAILBOX_ADDRESS);
static Mutex* s_mutex;
static Object* s_answer;
static u32 s_bounce_buffer;  // Linear memory of the kernel's own.
static u32 s_romfs_address;
static u32 s_romfs_size;
static bool s_stopped;
static bool s_has_changes;

void ConnectToArm9()
{
  Pxi* const pxi = getPxiRegs();
  pxi->cnt = PXI_CNT_FLUSH_SEND | PXI_CNT_FIFO_ERROR;
  pxi->sync = 0;
  for (u32 i = 0; i < MAILBOX_SIZE; i += sizeof(u32))
    Register(MAILBOX_ADDRESS + i) = 0;
  SyncBarrier();
  while (pxi->sync_recvd != MAILBOX_ARM9_IS_HERE)
  {
  }
  pxi->sync_sent = MAILBOX_ARM11_IS_READY;
}

static void OnAnswer(u32)
{
  if (s_mailbox->fault != 0)
    Panic("The ARM9 stopped (pc below)", s_mailbox->fault_registers[15]);
  Signal(s_answer);
}

// Needs the mutex.
static u32 Ask(MailboxCommand command)
{
  if (s_stopped)
    return FAT_INVALID_OBJECT;
  const u32 request = s_mailbox->request + 1;
  s_mailbox->time = GetFatTime();
  s_mailbox->command = command;
  SyncBarrier();
  s_mailbox->request = request;
  SyncBarrier();
  getPxiRegs()->sync_irq = PXI_SYNC_IRQ_IRQ_EN | PXI_SYNC_IRQ_IRQ;
  while (s_mailbox->response != request)
    WaitFor(s_answer);
  return s_mailbox->result;
}

class MailboxLock
{
public:
  MailboxLock() { WaitFor(s_mutex); }
  ~MailboxLock() { ReleaseMutex(s_mutex); }
};

// A file's size is only written when it's closed or flushed. Somebody who turns the 3DS off would
// lose everything that a file got since then, such as the log of a game that has frozen.
constexpr u64 TIME_BETWEEN_FLUSHES = TICKS_PER_SECOND;
constexpr int FLUSH_PRIORITY = 0x36;

static void FlushNowAndThen(void*)
{
  while (true)
  {
    SleepUntil(GetTicks() + TIME_BETWEEN_FLUSHES);
    if (!s_has_changes)
      continue;
    MailboxLock lock;
    s_has_changes = false;
    Ask(MAILBOX_FLUSH_ALL);
  }
}

bool MountCard()
{
  s_mutex = CreateObject<Mutex>(ObjectType::Mutex);
  s_answer = CreateEvent(EventType::OneShot);
  const u32 physical = AllocatePhysical(BOUNCE_SIZE, PAGE_SIZE, true);
  s_bounce_buffer = physical - FCRAM_START + APP_LINEAR_START;
  Map(s_bounce_buffer, physical, BOUNCE_SIZE, PERMISSION_READ | PERMISSION_WRITE);
  SetInterruptHandler(IRQ_PXI_SYNC, GetCore(), OnAnswer);
  getPxiRegs()->sync_irq = PXI_SYNC_IRQ_IRQ_EN;
  MailboxLock lock;
  if (Ask(MAILBOX_MOUNT) != FAT_OK)
    return false;
  CreateKernelThread("files", FlushNowAndThen, nullptr, FLUSH_PRIORITY, 3);
  StartWatching(3);
  return true;
}

void CloseAllFiles()
{
  MailboxLock lock;
  Ask(MAILBOX_STOP);
  s_stopped = true;
}

static u32 GetResult(u32 fat_result)
{
  switch (fat_result)
  {
  case FAT_OK:
    return RESULT_OK;
  case FAT_NO_FILE:
  case FAT_NO_PATH:
    return FS_NOT_FOUND;
  case FAT_INVALID_NAME:
    return FS_INVALID_PATH;
  case FAT_EXISTS:
    return FS_EXISTS;
  default:
    return FS_ERROR | fat_result;
  }
}

// From the app's path to the mailbox. The sizes include the 0 at the end.
static u32 CopyPath(u32 index, u32 type, u32 size, u32 address)
{
  u16* const out = s_mailbox->path[index];
  const u32 characters = type == PATH_UTF16 ? size / 2 : size;
  if (type != PATH_ASCII && type != PATH_UTF16)
    return FS_INVALID_PATH;
  if (characters > MAILBOX_MAX_PATH)
    return FS_PATH_TOO_LONG;
  u32 length = 0;
  for (; length < characters; ++length)
  {
    const u16 character = type == PATH_UTF16 ? reinterpret_cast<const u16*>(address)[length] :
                                               reinterpret_cast<const u8*>(address)[length];
    if (character == 0)
      break;
    out[length] = character;
  }
  if (length == MAILBOX_MAX_PATH)
    return FS_PATH_TOO_LONG;
  out[length] = 0;
  // FatFs takes a slash at the end for an empty name.
  while (length > 1 && out[length - 1] == '/')
    out[--length] = 0;
  return RESULT_OK;
}

// Makes the list of physical pieces for the next part of a transfer. Returns its size.
static u32 CollectPieces(u32 address, u32 size, bool write)
{
  u32 count = 0;
  u32 done = 0;
  const auto add = [&](u32 physical, u32 length) {
    if (count != 0 &&
        s_mailbox->pieces[count - 1].address + s_mailbox->pieces[count - 1].size == physical)
    {
      s_mailbox->pieces[count - 1].size += length;
    }
    else
    {
      s_mailbox->pieces[count].address = physical;
      s_mailbox->pieces[count].size = length;
      ++count;
    }
    done += length;
  };
  // Parts of cache lines at the ends would get lost when the lines are thrown away.
  const u32 head = std::min(size, (0 - address) % LINE_SIZE);
  if (!write && head != 0)
    add(reinterpret_cast<u32>(s_mailbox->edges[0]), head);
  while (done < size && done < MAX_REQUEST && count < MAILBOX_MAX_PIECES - 1)
  {
    const u32 left = size - done;
    if (!write && left < LINE_SIZE)
    {
      add(reinterpret_cast<u32>(s_mailbox->edges[1]), left);
      break;
    }
    const u32 in_page = PAGE_SIZE - (address + done) % PAGE_SIZE;
    const u32 length = std::min(in_page, write ? left : AlignDown(left, LINE_SIZE));
    add(GetPhysicalAddress(address + done), length);
  }
  s_mailbox->piece_count = count;
  return done;
}

// What ReadOrWrite got for the ends goes to where it belongs. `done` is what really was there.
static void CopyEdges(u32 address, u32 size, u32 done)
{
  const u32 head = std::min(size, (0 - address) % LINE_SIZE);
  std::memcpy(reinterpret_cast<void*>(address), s_mailbox->edges[0], std::min(head, done));
  const u32 tail_start = head + AlignDown(size - head, LINE_SIZE);
  if (done > tail_start)
  {
    std::memcpy(reinterpret_cast<void*>(address + tail_start), s_mailbox->edges[1],
                done - tail_start);
  }
}

// Needs the mutex. Returns an FRESULT.
static u32 TransferDirectly(u32 file, u32 offset, u32 address, u32 size, bool write, u32* total)
{
  *total = 0;
  while (*total < size)
  {
    const u32 to = address + *total;
    const u32 length = CollectPieces(to, size - *total, write);
    if (write)
      CleanCaches(to, length);
    else
      CleanAndInvalidateCaches(to, length);
    s_mailbox->value[0] = file;
    s_mailbox->value[1] = offset + *total;
    const u32 result = Ask(write ? MAILBOX_WRITE : MAILBOX_READ);
    const u32 done = s_mailbox->value[0];
    if (!write)
    {
      // The L2 cache may have read ahead into it.
      CleanAndInvalidateCaches(to, length);
      CopyEdges(to, length, done);
    }
    *total += done;
    if (result != FAT_OK || done != length)
      return result;
  }
  return FAT_OK;
}

static u32 Transfer(u32 file, u32 offset, u32 address, u32 size, bool write, u32* total)
{
  MailboxLock lock;
  s_has_changes |= write;
  // Short ones don't contain whole sectors, and the ARM9 copies them byte by byte anyway.
  if (size < 0x200 || (address - offset) % 4 == 0)
    return TransferDirectly(file, offset, address, size, write, total);

  *total = 0;
  while (*total < size)
  {
    const u32 shift = (offset + *total) % 4;
    const u32 length = std::min(size - *total, BOUNCE_SIZE - shift);
    const u32 buffer = s_bounce_buffer + shift;
    void* const data = reinterpret_cast<void*>(address + *total);
    if (write)
      std::memcpy(reinterpret_cast<void*>(buffer), data, length);
    u32 done;
    const u32 result = TransferDirectly(file, offset + *total, buffer, length, write, &done);
    if (!write)
      std::memcpy(data, reinterpret_cast<void*>(buffer), done);
    *total += done;
    if (result != FAT_OK || done != length)
      return result;
  }
  return FAT_OK;
}

// An open file. The session's data: its number on the ARM9's side.
static void CloseFile(Session* session)
{
  MailboxLock lock;
  s_mailbox->value[0] = session->data[0];
  Ask(MAILBOX_CLOSE);
}

static void HandleFile(Session* session, u32* command)
{
  const u32 file = session->data[0];
  switch (GetCommandId(command))
  {
  case 0x802:  // Read
  {
    u32 total = 0;
    const u32 result = command[2] != 0 ?
                           FAT_OK :
                           Transfer(file, command[1], command[5], command[3], false, &total);
    Answer(command, GetResult(result), 2);
    command[2] = total;
    return;
  }
  case 0x803:  // Write
  {
    u32 total = 0;
    const u32 size = command[3];
    const bool flush = (command[4] & 0xFF) != 0;
    u32 result = GetResult(Transfer(file, command[1], command[6], size, true, &total));
    if (result == RESULT_OK && total != size)
      result = FS_NO_SPACE;
    if (result == RESULT_OK && flush)
    {
      MailboxLock lock;
      s_mailbox->value[0] = file;
      result = GetResult(Ask(MAILBOX_FLUSH));
    }
    Answer(command, result, 2);
    command[2] = total;
    return;
  }
  case 0x804:  // GetSize
  {
    MailboxLock lock;
    s_mailbox->value[0] = file;
    Answer(command, GetResult(Ask(MAILBOX_GET_SIZE)), 3);
    command[2] = s_mailbox->value[0];
    command[3] = 0;
    return;
  }
  case 0x805:  // SetSize
  {
    MailboxLock lock;
    s_mailbox->value[0] = file;
    s_mailbox->value[1] = command[1];
    const u32 result = Ask(MAILBOX_SET_SIZE);
    Answer(command, result == FAT_DENIED ? FS_NO_SPACE : GetResult(result));
    return;
  }
  case 0x808:  // Close. The session does it when its handle gets closed, which comes next.
    Answer(command, RESULT_OK);
    return;
  case 0x809:  // Flush
  {
    MailboxLock lock;
    s_mailbox->value[0] = file;
    Answer(command, GetResult(Ask(MAILBOX_FLUSH)));
    return;
  }
  default:
    Answer(command, RESULT_NOT_IMPLEMENTED);
    return;
  }
}

// The app's own files, which are part of the .firm. They are in memory all the time.
static void HandleRomFs(Session*, u32* command)
{
  switch (GetCommandId(command))
  {
  case 0x802:  // Read
  {
    const u32 offset = command[1];
    u32 size = 0;
    if (command[2] == 0 && offset < s_romfs_size)
      size = std::min(command[3], s_romfs_size - offset);
    std::memcpy(reinterpret_cast<void*>(command[5]),
                reinterpret_cast<const void*>(s_romfs_address + offset), size);
    Answer(command, RESULT_OK, 2);
    command[2] = size;
    return;
  }
  case 0x804:  // GetSize
    Answer(command, RESULT_OK, 3);
    command[2] = s_romfs_size;
    command[3] = 0;
    return;
  case 0x808:  // Close
    Answer(command, RESULT_OK);
    return;
  default:
    Answer(command, RESULT_NOT_IMPLEMENTED);
    return;
  }
}

void SetRomFs(u32 physical_address, u32 size)
{
  s_romfs_address = physical_address - FCRAM_START + APP_LINEAR_START;
  s_romfs_size = size;
}

static u32 OpenFile(u32 type, u32 size, u32 path, u32 flags, u32* handle)
{
  u32 number;
  {
    MailboxLock lock;
    const u32 path_result = CopyPath(0, type, size, path);
    if (path_result != RESULT_OK)
      return path_result;
    u32 mode = 0;
    if ((flags & OPEN_READ) != 0)
      mode |= FAT_READ;
    if ((flags & OPEN_WRITE) != 0)
      mode |= FAT_WRITE;
    if ((flags & OPEN_CREATE) != 0)
      mode |= FAT_OPEN_ALWAYS;
    s_mailbox->value[0] = mode;
    const u32 result = Ask(MAILBOX_OPEN);
    if (result != FAT_OK)
      return GetResult(result);
    number = s_mailbox->value[0];
  }
  Session* const session = CreateSession(HandleFile);
  session->data[0] = number;
  session->on_close = CloseFile;
  *handle = CreateHandle(session);
  return RESULT_OK;
}

static u32 CreateFile(const u32* command)
{
  MailboxLock lock;
  const u32 path_result = CopyPath(0, command[4], command[5], command[10]);
  if (path_result != RESULT_OK)
    return path_result;
  s_mailbox->value[0] = FAT_WRITE | FAT_CREATE_NEW;
  u32 result = Ask(MAILBOX_OPEN);
  if (result != FAT_OK)
    return GetResult(result);
  const u32 file = s_mailbox->value[0];
  const u32 size = command[7];
  if (size != 0)
  {
    s_mailbox->value[1] = size;
    result = Ask(MAILBOX_SET_SIZE);
  }
  s_mailbox->value[0] = file;
  const u32 close_result = Ask(MAILBOX_CLOSE);
  if (result != FAT_OK)
    return FS_NO_SPACE;
  return GetResult(close_result);
}

static u32 RunOnPath(MailboxCommand what, u32 type, u32 size, u32 path)
{
  MailboxLock lock;
  const u32 result = CopyPath(0, type, size, path);
  return result != RESULT_OK ? result : GetResult(Ask(what));
}

static u32 Rename(const u32* command)
{
  MailboxLock lock;
  u32 result = CopyPath(0, command[4], command[5], command[11]);
  if (result == RESULT_OK)
    result = CopyPath(1, command[8], command[9], command[13]);
  return result != RESULT_OK ? result : GetResult(Ask(MAILBOX_RENAME));
}

// Deletes what's in the folder that path[0] names, then the folder. Needs the mutex.
static u32 DeleteFolderWithFiles()
{
  const u32 start_length = [] {
    u32 length = 0;
    while (s_mailbox->path[0][length] != 0)
      ++length;
    return length;
  }();
  u32 length = start_length;
  while (true)
  {
    // Always looks at the first entry of the folder, until there's none.
    u32 result = Ask(MAILBOX_OPEN_FOLDER);
    if (result != FAT_OK)
      return result;
    const u32 folder = s_mailbox->value[0];
    s_mailbox->value[1] = 1;
    result = Ask(MAILBOX_READ_FOLDER);
    const u32 count = s_mailbox->value[0];
    s_mailbox->value[0] = folder;
    Ask(MAILBOX_CLOSE_FOLDER);
    if (result != FAT_OK)
      return result;
    u16* const path = s_mailbox->path[0];
    if (count == 0)
    {
      result = Ask(MAILBOX_DELETE);
      if (result != FAT_OK || length == start_length)
        return result;
      while (path[--length] != '/')
      {
      }
      path[length] = 0;
      continue;
    }
    const MailboxEntry& entry = s_mailbox->entries[0];
    const u32 folder_length = length;
    path[length++] = '/';
    for (u32 i = 0; entry.name[i] != 0 && length < MAILBOX_MAX_PATH - 1; ++i)
      path[length++] = entry.name[i];
    path[length] = 0;
    if ((entry.attributes & FAT_FOLDER) != 0)
      continue;
    result = Ask(MAILBOX_DELETE);
    if (result != FAT_OK)
      return result;
    length = folder_length;
    path[length] = 0;
  }
}

static void CloseFolder(Session* session)
{
  MailboxLock lock;
  s_mailbox->value[0] = session->data[0];
  Ask(MAILBOX_CLOSE_FOLDER);
}

// FS_DirectoryEntry
struct DirectoryEntry
{
  u16 name[0x106];
  char short_name[10];
  char short_extension[4];
  u8 valid;
  u8 reserved;
  u32 attributes;
  u64 size;
};
static_assert(sizeof(DirectoryEntry) == 0x228);

static void HandleFolder(Session* session, u32* command)
{
  switch (GetCommandId(command))
  {
  case 0x801:  // Read
  {
    const u32 wanted = command[1];
    DirectoryEntry* const out = reinterpret_cast<DirectoryEntry*>(command[3]);
    u32 count = 0;
    u32 result = FAT_OK;
    MailboxLock lock;
    while (count < wanted)
    {
      s_mailbox->value[0] = session->data[0];
      s_mailbox->value[1] = wanted - count;
      result = Ask(MAILBOX_READ_FOLDER);
      const u32 found = s_mailbox->value[0];
      if (result != FAT_OK || found == 0)
        break;
      for (u32 i = 0; i < found; ++i)
      {
        const MailboxEntry& from = s_mailbox->entries[i];
        DirectoryEntry& to = out[count++];
        std::memset(&to, 0, sizeof(to));
        std::memcpy(to.name, from.name, sizeof(from.name));
        to.valid = 1;
        to.attributes = ((from.attributes & FAT_FOLDER) != 0 ? 1u : 0) |
                        ((from.attributes & FAT_HIDDEN) != 0 ? 1u << 8 : 0) |
                        ((from.attributes & FAT_ARCHIVE) != 0 ? 1u << 16 : 0) |
                        ((from.attributes & FAT_READ_ONLY) != 0 ? 1u << 24 : 0);
        to.size = from.size;
      }
    }
    Answer(command, GetResult(result), 2);
    command[2] = count;
    return;
  }
  case 0x802:  // Close
    Answer(command, RESULT_OK);
    return;
  default:
    Answer(command, RESULT_NOT_IMPLEMENTED);
    return;
  }
}

static u32 OpenFolder(const u32* command, u32* handle)
{
  u32 number;
  {
    MailboxLock lock;
    u32 result = CopyPath(0, command[3], command[4], command[6]);
    if (result != RESULT_OK)
      return result;
    result = Ask(MAILBOX_OPEN_FOLDER);
    if (result != FAT_OK)
      return GetResult(result);
    number = s_mailbox->value[0];
  }
  Session* const session = CreateSession(HandleFolder);
  session->data[0] = number;
  session->on_close = CloseFolder;
  *handle = CreateHandle(session);
  return RESULT_OK;
}

// Milliseconds since 2000, from when a file was last changed.
static u32 GetTimestamp(const u32* command, u64* out)
{
  MailboxLock lock;
  const u32 result = CopyPath(0, PATH_UTF16, command[4], command[7]);
  if (result != RESULT_OK)
    return result;
  const u32 fat_result = Ask(MAILBOX_GET_INFO);
  if (fat_result == FAT_OK)
    *out = GetMillisecondsFromFatTime(s_mailbox->entries[0].time);
  return GetResult(fat_result);
}

void HandleFileSystem(Session*, u32* command)
{
  u32 handle = 0;
  switch (GetCommandId(command))
  {
  case 0x801:  // Initialize
  case 0x861:  // InitializeWithSdkVersion
  case 0x862:  // SetPriority
  case 0x80E:  // CloseArchive
    Answer(command, RESULT_OK);
    return;
  case 0x802:  // OpenFile
  {
    const u32 result = OpenFile(command[4], command[5], command[9], command[6], &handle);
    Answer(command, result, 3);
    command[2] = 0;
    command[3] = handle;
    return;
  }
  case 0x803:  // OpenFileDirectly
  {
    u32 result = RESULT_OK;
    if (command[2] == ARCHIVE_ROMFS)
      handle = CreateHandle(CreateSession(HandleRomFs));
    else
      result = OpenFile(command[5], command[6], command[12], command[7], &handle);
    Answer(command, result, 3);
    command[2] = 0;
    command[3] = handle;
    return;
  }
  case 0x804:  // DeleteFile
  case 0x806:  // DeleteDirectory
    Answer(command, RunOnPath(MAILBOX_DELETE, command[4], command[5], command[7]));
    return;
  case 0x805:  // RenameFile
  case 0x80A:  // RenameDirectory
    Answer(command, Rename(command));
    return;
  case 0x807:  // DeleteDirectoryRecursively
  {
    MailboxLock lock;
    u32 result = CopyPath(0, command[4], command[5], command[7]);
    if (result == RESULT_OK)
      result = GetResult(DeleteFolderWithFiles());
    Answer(command, result);
    return;
  }
  case 0x808:  // CreateFile
    Answer(command, CreateFile(command));
    return;
  case 0x809:  // CreateDirectory
    Answer(command, RunOnPath(MAILBOX_MAKE_FOLDER, command[4], command[5], command[8]));
    return;
  case 0x80B:  // OpenDirectory
  {
    const u32 result = OpenFolder(command, &handle);
    Answer(command, result, 3);
    command[2] = 0;
    command[3] = handle;
    return;
  }
  case 0x80C:  // OpenArchive
    Answer(command, RESULT_OK, 3);
    command[2] = 1;
    command[3] = 0;
    return;
  case 0x80D:  // ControlArchive
  {
    u32 result = RESULT_OK;
    if (command[3] == 1)
      result = GetTimestamp(command, reinterpret_cast<u64*>(command[9]));
    Answer(command, result);
    return;
  }
  case 0x812:  // GetFreeBytes
  case 0x814:  // GetSdmcArchiveResource
  {
    const bool bytes = GetCommandId(command) == 0x812;
    MailboxLock lock;
    const u32 result = GetResult(Ask(MAILBOX_GET_SPACE));
    const u32 cluster_size = s_mailbox->value[2] * 512;
    Answer(command, result, bytes ? 3 : 5);
    if (bytes)
    {
      const u64 free = static_cast<u64>(s_mailbox->value[0]) * cluster_size;
      command[2] = static_cast<u32>(free);
      command[3] = static_cast<u32>(free >> 32);
      return;
    }
    command[2] = 512;
    command[3] = cluster_size;
    command[4] = s_mailbox->value[1];
    command[5] = s_mailbox->value[0];
    return;
  }
  case 0x817:  // IsSdmcDetected
  case 0x818:  // IsSdmcWritable
    Answer(command, RESULT_OK, 2);
    command[2] = 1;
    return;
  default:
    Answer(command, RESULT_NOT_IMPLEMENTED);
    return;
  }
}

bool WriteWholeFile(const char* path, const void* data, u32 size)
{
  if (!s_mutex)
    return false;
  u32 file;
  {
    MailboxLock lock;
    if (CopyPath(0, PATH_ASCII, MAILBOX_MAX_PATH, reinterpret_cast<u32>(path)) != RESULT_OK)
      return false;
    s_mailbox->value[0] = FAT_WRITE | FAT_CREATE_ALWAYS;
    if (Ask(MAILBOX_OPEN) != FAT_OK)
      return false;
    file = s_mailbox->value[0];
  }
  u32 total;
  const u32 result = Transfer(file, 0, reinterpret_cast<u32>(data), size, true, &total);
  MailboxLock lock;
  s_mailbox->value[0] = file;
  return Ask(MAILBOX_CLOSE) == FAT_OK && result == FAT_OK && total == size;
}
}  // namespace Firm
