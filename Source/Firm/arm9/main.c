// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The ARM9 does nothing but reading and writing files on the SD card for the ARM11. There's no
// code for the 3DS's internal memory in this program.

#include <string.h>

#include "arm.h"
#include "arm9/drivers/interrupt.h"
#include "arm9/drivers/ndma.h"
#include "arm9/drivers/timer.h"
#include "drivers/cache.h"
#include "drivers/pxi.h"
#include "drivers/tmio.h"
#include "ff.h"

#include "../Mailbox.h"

#include "Card.h"

#define MAX_FILES 64
#define MAX_FOLDERS 32

// Finding a place in a file means following its chain of clusters from the start. For files that
// games are read from, a map of the chain makes that quick. It's only worth it after some seeks.
#define MAX_MAPS 3
#define MAP_WORDS 4096
#define MIN_MAPPED_SIZE (16u << 20)
#define SEEKS_BEFORE_MAP 24

typedef struct
{
  FIL file;
  bool in_use;
  bool read_only;
  bool tried_map;
  bool has_changed;
  u32 seeks;
} File;

static FATFS s_file_system;
static File s_files[MAX_FILES];
static DIR s_folders[MAX_FOLDERS];
static bool s_folder_in_use[MAX_FOLDERS];
static DWORD s_maps[MAX_MAPS][MAP_WORDS];
static File* s_map_owners[MAX_MAPS];

static Mailbox* const s_mailbox = (Mailbox*)MAILBOX_ADDRESS;

static void SendInterrupt(void)
{
  getPxiRegs()->sync_irq = PXI_SYNC_IRQ_IRQ_EN | PXI_SYNC_IRQ_IRQ;
}

// The interrupt only has to end the waiting.
static void OnRequest(u32 id)
{
  (void)id;
}

void __systemInit(void)
{
  IRQ_init();
  __setCpsr_c(__getCpsr() & ~PSR_I);
  TIMER_init();
  NDMA_init();
  TMIO_init();

  // The AXI WRAM with the mailbox isn't cached, unlike in libn3ds's own settings.
  flushDCache();
  const u32 cached = 0x8A;
  __asm__ volatile("mcr p15, 0, %0, c2, c0, 0" : : "r"(cached));
  __asm__ volatile("mcr p15, 0, %0, c3, c0, 0" : : "r"(cached));

  Pxi* const pxi = getPxiRegs();
  pxi->cnt = PXI_CNT_FLUSH_SEND | PXI_CNT_FIFO_ERROR;
  pxi->sync = PXI_SYNC_IRQ_EN;
  IRQ_registerIsr(IRQ_PXI_SYNC, OnRequest);
  pxi->sync_sent = MAILBOX_ARM9_IS_HERE;
  while (pxi->sync_recvd != MAILBOX_ARM11_IS_READY)
  {
  }
}

void __systemDeinit(void)
{
}

// From exception.s.
__attribute__((noreturn)) void guruMeditation(const u8 type, const u32* registers)
{
  for (u32 i = 0; i < 17; ++i)
    s_mailbox->fault_registers[i] = registers[i];
  s_mailbox->fault = 1 + type;
  SendInterrupt();
  while (true)
  {
  }
}

__attribute__((noreturn)) void panic(void)
{
  s_mailbox->fault_registers[15] = (u32)__builtin_return_address(0);
  s_mailbox->fault = 100;
  SendInterrupt();
  while (true)
  {
  }
}

// FatFs asks for this when it writes something.
DWORD get_fattime(void)
{
  return s_mailbox->time;
}

static File* GetFile(u32 number)
{
  return number < MAX_FILES && s_files[number].in_use ? &s_files[number] : NULL;
}

static FRESULT Open(void)
{
  const BYTE mode = (BYTE)s_mailbox->value[0];
  s_mailbox->value[0] = MAILBOX_NO_FILE;
  for (u32 i = 0; i < MAX_FILES; ++i)
  {
    File* const file = &s_files[i];
    if (file->in_use)
      continue;
    const FRESULT result = f_open(&file->file, s_mailbox->path[0], mode);
    if (result != FR_OK)
      return result;
    file->in_use = true;
    file->read_only = (mode & FA_WRITE) == 0;
    file->tried_map = false;
    file->seeks = 0;
    s_mailbox->value[0] = i;
    return FR_OK;
  }
  return FR_TOO_MANY_OPEN_FILES;
}

static void MakeMap(File* file)
{
  file->tried_map = true;
  for (u32 i = 0; i < MAX_MAPS; ++i)
  {
    if (s_map_owners[i])
      continue;
    s_maps[i][0] = MAP_WORDS;
    file->file.cltbl = s_maps[i];
    if (f_lseek(&file->file, CREATE_LINKMAP) == FR_OK)
      s_map_owners[i] = file;
    else
      file->file.cltbl = NULL;
    return;
  }
}

static FRESULT Close(File* file)
{
  for (u32 i = 0; i < MAX_MAPS; ++i)
  {
    if (s_map_owners[i] == file)
      s_map_owners[i] = NULL;
  }
  file->in_use = false;
  return f_close(&file->file);
}

static FRESULT Seek(File* file, u32 offset)
{
  if (f_tell(&file->file) == offset)
    return FR_OK;
  if (file->read_only && !file->tried_map && f_size(&file->file) >= MIN_MAPPED_SIZE &&
      ++file->seeks >= SEEKS_BEFORE_MAP)
  {
    MakeMap(file);
  }
  return f_lseek(&file->file, offset);
}

static FRESULT ReadOrWrite(File* file, bool write)
{
  const u32 offset = s_mailbox->value[1];
  const u32 count = s_mailbox->piece_count;
  u32 total = 0;
  s_mailbox->value[0] = 0;
  // Reading starts at the end at most. f_lseek would make a file that's open for writing larger.
  if (!write && offset >= f_size(&file->file))
    return FR_OK;
  FRESULT result = Seek(file, offset);
  for (u32 i = 0; i < count && result == FR_OK; ++i)
  {
    void* const data = (void*)s_mailbox->pieces[i].address;
    const u32 size = s_mailbox->pieces[i].size;
    UINT done = 0;
    if (write)
      result = f_write(&file->file, data, size, &done);
    else
      result = f_read(&file->file, data, size, &done);
    total += done;
    if (done != size)
      break;
  }
  s_mailbox->value[0] = total;
  return result;
}

static FRESULT SetSize(File* file, u32 size)
{
  const FRESULT result = f_lseek(&file->file, size);
  if (result != FR_OK)
    return result;
  if (f_tell(&file->file) != size)
    return FR_DENIED;  // The card is full.
  return f_truncate(&file->file);
}

static void CopyInfo(MailboxEntry* entry, const FILINFO* info)
{
  entry->size = (u32)info->fsize;
  entry->attributes = info->fattrib;
  entry->time = (u32)info->fdate << 16 | info->ftime;
  u32 i = 0;
  for (; i < MAILBOX_MAX_NAME - 1 && info->fname[i] != 0; ++i)
    entry->name[i] = info->fname[i];
  entry->name[i] = 0;
}

static FRESULT OpenFolder(void)
{
  for (u32 i = 0; i < MAX_FOLDERS; ++i)
  {
    if (s_folder_in_use[i])
      continue;
    const FRESULT result = f_opendir(&s_folders[i], s_mailbox->path[0]);
    s_folder_in_use[i] = result == FR_OK;
    s_mailbox->value[0] = i;
    return result;
  }
  return FR_TOO_MANY_OPEN_FILES;
}

static FRESULT ReadFolder(u32 folder)
{
  u32 wanted = s_mailbox->value[1];
  if (wanted > MAILBOX_MAX_ENTRIES)
    wanted = MAILBOX_MAX_ENTRIES;
  s_mailbox->value[0] = 0;
  if (folder >= MAX_FOLDERS || !s_folder_in_use[folder])
    return FR_INVALID_OBJECT;
  static FILINFO s_info;
  for (u32 count = 0; count < wanted; ++count)
  {
    const FRESULT result = f_readdir(&s_folders[folder], &s_info);
    if (result != FR_OK)
      return result;
    if (s_info.fname[0] == 0)
      break;
    CopyInfo(&s_mailbox->entries[count], &s_info);
    s_mailbox->value[0] = count + 1;
  }
  return FR_OK;
}

static FRESULT GetInfo(void)
{
  static FILINFO s_info;
  const FRESULT result = f_stat(s_mailbox->path[0], &s_info);
  if (result == FR_OK)
    CopyInfo(&s_mailbox->entries[0], &s_info);
  return result;
}

static FRESULT GetSpace(void)
{
  DWORD free_clusters = 0;
  FATFS* file_system = NULL;
  const FRESULT result = f_getfree(u"/", &free_clusters, &file_system);
  if (result != FR_OK)
    return result;
  s_mailbox->value[0] = free_clusters;
  s_mailbox->value[1] = file_system->n_fatent - 2;
  s_mailbox->value[2] = file_system->csize;
  return FR_OK;
}

static FRESULT Run(u32 command)
{
  switch (command)
  {
  case MAILBOX_MOUNT:
  {
    const FRESULT result = f_mount(&s_file_system, u"", 1);
    if (result == FR_OK)
      StartLookingForSpace(&s_file_system);
    return result;
  }
  case MAILBOX_OPEN:
    return Open();
  case MAILBOX_OPEN_FOLDER:
    return OpenFolder();
  case MAILBOX_READ_FOLDER:
    return ReadFolder(s_mailbox->value[0]);
  case MAILBOX_CLOSE_FOLDER:
    if (s_mailbox->value[0] >= MAX_FOLDERS || !s_folder_in_use[s_mailbox->value[0]])
      return FR_INVALID_OBJECT;
    s_folder_in_use[s_mailbox->value[0]] = false;
    return f_closedir(&s_folders[s_mailbox->value[0]]);
  case MAILBOX_GET_INFO:
    return GetInfo();
  case MAILBOX_MAKE_FOLDER:
    return f_mkdir(s_mailbox->path[0]);
  case MAILBOX_DELETE:
    return f_unlink(s_mailbox->path[0]);
  case MAILBOX_RENAME:
    return f_rename(s_mailbox->path[0], s_mailbox->path[1]);
  case MAILBOX_GET_SPACE:
    return GetSpace();
  case MAILBOX_FLUSH_ALL:
  {
    FRESULT result = FR_OK;
    for (u32 i = 0; i < MAX_FILES; ++i)
    {
      if (!s_files[i].in_use || !s_files[i].has_changed)
        continue;
      s_files[i].has_changed = false;
      const FRESULT file_result = f_sync(&s_files[i].file);
      if (file_result != FR_OK)
        result = file_result;
    }
    return result;
  }
  case MAILBOX_STOP:
    for (u32 i = 0; i < MAX_FILES; ++i)
    {
      if (s_files[i].in_use)
        Close(&s_files[i]);
    }
    return f_unmount(u"");
  default:
    break;
  }

  // The others need an open file.
  File* const file = GetFile(s_mailbox->value[0]);
  if (!file)
    return FR_INVALID_OBJECT;
  switch (command)
  {
  case MAILBOX_READ:
    return ReadOrWrite(file, false);
  case MAILBOX_WRITE:
    file->has_changed = true;
    return ReadOrWrite(file, true);
  case MAILBOX_GET_SIZE:
    s_mailbox->value[0] = (u32)f_size(&file->file);
    return FR_OK;
  case MAILBOX_SET_SIZE:
    file->has_changed = true;
    return SetSize(file, s_mailbox->value[1]);
  case MAILBOX_FLUSH:
    file->has_changed = false;
    return f_sync(&file->file);
  case MAILBOX_CLOSE:
    return Close(file);
  default:
    return FR_INVALID_PARAMETER;
  }
}

int main(void)
{
  u32 last = s_mailbox->request;
  while (true)
  {
    if (s_mailbox->request == last && LookForSpace())
      continue;
    // An interrupt that comes between the check and the waiting still ends the waiting.
    const u32 state = enterCriticalSection();
    if (s_mailbox->request == last)
      __wfi();
    leaveCriticalSection(state);
    if (s_mailbox->request == last)
      continue;
    last = s_mailbox->request;
    s_mailbox->result = Run(s_mailbox->command);
    s_mailbox->response = last;
    SendInterrupt();
  }
}
