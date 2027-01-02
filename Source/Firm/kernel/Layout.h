// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Where things are in memory. Also included by the assembler files, so there are only macros here.

#pragma once

// The AXI WRAM (512 KiB) belongs to the kernel and has the same virtual and physical addresses.
#define CONFIG_PAGE 0x1FF80000  // What the 3DS's system calls configuration memory.
#define SHARED_PAGE 0x1FF81000  // The time and the like, for the app.
#define PXI_PAGE 0x1FF82000     // Shared with the ARM9, never cached. Two pages.
#define PAGE_TABLE 0x1FF84000   // 16 KiB, never cached. The kernel is linked right behind it.
#define AXI_RAM_START 0x1FF80000
#define AXI_RAM_END 0x20000000
// The boot ROM's vectors jump to these, and core 1 waits for an address in the last of them.
#define BOOT_VECTORS 0x1FFFFFA0
#define CORE1_ENTRY 0x1FFFFFDC

#define FCRAM_START 0x20000000
#define FCRAM_SIZE 0x10000000
// The last part of the FCRAM belongs to the kernel, too, for what doesn't fit into the AXI WRAM.
#define FAR_RAM_START 0x2FFC0000
#define FAR_RAM_SIZE 0x40000
// 4 MiB that only the New 3DS has, next to the AXI WRAM. Its own system uses them for the camera
// that follows the player's eyes.
#define EXTRA_RAM_START 0x1F000000
#define EXTRA_RAM_SIZE 0x00400000
#define VRAM_START 0x18000000
#define VRAM_SIZE 0x00600000

// Where the .firm puts the app and its files (see make-firm.py). Both get copied from there.
#define APP_FILE 0x24000000
#define ROMFS_FILE 0x25800000

// The app's view.
#define APP_START 0x00100000
#define APP_HEAP_START 0x08000000
#define APP_HEAP_END 0x0E000000
#define APP_SHARED_START 0x10000000
#define APP_SHARED_END 0x10100000
#define APP_VRAM_START 0x1F000000
#define APP_LINEAR_START 0x30000000
#define APP_LINEAR_END 0x40000000
// From here on, the app can map its memory a second time.
#define APP_SECOND_START 0x80000000
#define APP_SECOND_END 0xC0000000
// The app's image: this plus its virtual address is its physical address, so that 1 MiB sections
// can map it.
#define APP_IMAGE_OFFSET 0x2E000000

// For the kernel, before the app starts.
#define MEASURED_RAM 0x70000000

#define VECTORS 0xFFFF0000

// The registers of the four cores' interrupt controller, timers and L2 cache.
#define MPCORE_REGISTERS 0x17E00000

#define KERNEL_STACK_SIZE 0x1000

// Offsets in Thread, checked in Scheduler.cpp.
#define THREAD_STACK_POINTER 16
#define THREAD_USER_REGISTERS 20
#define THREAD_TLS 28
#define THREAD_FPSCR 32
#define THREAD_FPU 40
