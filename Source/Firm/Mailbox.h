// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/*
 * How the ARM11 asks the ARM9 for files on the SD card. Both see this at the same address and never
 * cache it. The ARM11 fills it in, counts `request` up and sends an interrupt. The ARM9 does the
 * work, sets `response` to the same number and sends one back.
 */

#pragma once

#include <stdint.h>

#define MAILBOX_ADDRESS 0x1FF82000
#define MAILBOX_SIZE 0x2000

/* The bytes that both processors show each other while they start. */
#define MAILBOX_ARM9_IS_HERE 0x22
#define MAILBOX_ARM11_IS_READY 0x33

#define MAILBOX_MAX_PATH 512
#define MAILBOX_MAX_PIECES 32
#define MAILBOX_MAX_ENTRIES 8
#define MAILBOX_MAX_NAME 262
#define MAILBOX_NO_FILE 0xFFFFFFFF

enum MailboxCommand
{
  /* Arguments and answers are in `value`. Each answer is an FRESULT in `result`. */
  MAILBOX_MOUNT,        /* */
  MAILBOX_OPEN,         /* path[0], 0: FA_* flags; answers 0: file */
  MAILBOX_READ,         /* 0: file, 1: offset, pieces; answers 0: bytes */
  MAILBOX_WRITE,        /* 0: file, 1: offset, pieces; answers 0: bytes */
  MAILBOX_GET_SIZE,     /* 0: file; answers 0: size */
  MAILBOX_SET_SIZE,     /* 0: file, 1: size */
  MAILBOX_FLUSH,        /* 0: file */
  MAILBOX_CLOSE,        /* 0: file */
  MAILBOX_OPEN_FOLDER,  /* path[0]; answers 0: folder */
  MAILBOX_READ_FOLDER,  /* 0: folder, 1: at most this many entries; answers 0: count, entries */
  MAILBOX_CLOSE_FOLDER, /* 0: folder */
  MAILBOX_GET_INFO,     /* path[0]; answers entries[0] */
  MAILBOX_MAKE_FOLDER,  /* path[0] */
  MAILBOX_DELETE,       /* path[0], a file or an empty folder */
  MAILBOX_RENAME,       /* path[0], path[1] */
  MAILBOX_GET_SPACE,    /* answers 0: free clusters, 1: all clusters, 2: sectors per cluster */
  MAILBOX_FLUSH_ALL,    /* Files that have changed: the card gets their sizes, too. */
  MAILBOX_STOP,         /* Writes everything that hasn't been written yet. */
};

typedef struct
{
  uint32_t size;
  uint32_t attributes; /* AM_* */
  uint32_t time;       /* FAT date in the upper half, time in the lower one. */
  uint16_t name[MAILBOX_MAX_NAME];
} MailboxEntry;

typedef struct
{
  uint32_t address; /* Physical. */
  uint32_t size;
} MailboxPiece;

typedef struct
{
  volatile uint32_t request;
  volatile uint32_t response;
  volatile uint32_t command;
  volatile uint32_t result;
  volatile uint32_t value[4];
  volatile uint32_t time; /* What new files get, like MailboxEntry::time. */
  volatile uint32_t piece_count;
  volatile uint32_t fault; /* Not 0 if the ARM9 had to stop: 1 + the kind of exception. */
  volatile uint32_t fault_registers[17];
  MailboxPiece pieces[MAILBOX_MAX_PIECES];
  /* The ends of a buffer that share their cache lines with something else. */
  uint8_t edges[2][32];
  uint16_t path[2][MAILBOX_MAX_PATH];
  MailboxEntry entries[MAILBOX_MAX_ENTRIES];
} Mailbox;

#ifdef __cplusplus
static_assert(sizeof(Mailbox) <= MAILBOX_SIZE);
#else
_Static_assert(sizeof(Mailbox) <= MAILBOX_SIZE, "The mailbox is too large");
#endif
