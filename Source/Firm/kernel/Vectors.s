@ Copyright 2027 Dolphin Emulator Project
@ SPDX-License-Identifier: GPL-3.0-or-later

@ How the cores get into the kernel and out again. Apps run in system mode, the kernel in supervisor
@ mode on the current thread's own kernel stack, also for interrupts. The kernel itself never uses
@ the FPU, so its registers only change hands when threads do.

#include "Layout.h"

.syntax unified
.cpu mpcore
.fpu vfpv2
.arm

.section .vectors, "ax", %progbits
.balign 0x1000
.global g_vectors
g_vectors:
  ldr pc, 1f
  ldr pc, 2f
  ldr pc, 3f
  ldr pc, 4f
  ldr pc, 5f
  ldr pc, 1f
  ldr pc, 6f
  ldr pc, 1f
1: .word ResetEntry
2: .word UndefinedEntry
3: .word SvcEntry
4: .word PrefetchAbortEntry
5: .word DataAbortEntry
6: .word IrqEntry
.balign 0x1000

.text

@ A Frame (see Scheduler.h) on the kernel stack: r0-r12, one unused word, pc, cpsr.
.global SvcEntry
.type SvcEntry, %function
SvcEntry:
  srsdb sp!, #0x13
  sub sp, sp, #4
  push {r0-r12}
  ldr r0, [lr, #-4]
  mrs r1, spsr
  tst r1, #0x20
  ldrhne r0, [lr, #-2]
  and r0, r0, #0xFF
  mov r1, sp
  cpsie i
  bl HandleSvc
.global ReturnToApp
ReturnToApp:
  cpsid i
  clrex
  pop {r0-r12}
  add sp, sp, #4
  rfeia sp!

.global IrqEntry
.type IrqEntry, %function
IrqEntry:
  sub lr, lr, #4
  srsdb sp!, #0x13
  cps #0x13
  push {r0-r3, r12, lr}
  and r1, sp, #4
  sub sp, sp, r1
  push {r1, lr}
  bl HandleInterrupt
  pop {r1, lr}
  add sp, sp, r1
  pop {r0-r3, r12, lr}
  clrex
  rfeia sp!

.macro FAULT name, type, offset
.global \name
.type \name, %function
\name:
  sub lr, lr, #\offset
  srsdb sp!, #0x13
  cpsid i, #0x13
  sub sp, sp, #4
  push {r0-r12}
  mov r0, #\type
  mov r1, sp
  mov r2, lr
  bl HandleFault
  b ReturnToApp
.endm

@ The numbers are those that the 3DS's system gives to an app's own exception handler.
FAULT PrefetchAbortEntry, 0, 4
FAULT DataAbortEntry, 1, 8
FAULT ResetEntry, 4, 0

UndefinedEntry:
  srsdb sp!, #0x13
  cpsid i, #0x13
  sub sp, sp, #4
  push {r0-r12}
  @ The address of the instruction itself: 2 bytes before in Thumb code, otherwise 4.
  ldr r0, [sp, #56]
  ldr r1, [sp, #60]
  tst r1, #0x20
  subne r0, r0, #2
  subeq r0, r0, #4
  str r0, [sp, #56]
  mov r0, #2
  mov r1, sp
  mov r2, lr
  bl HandleFault
  b ReturnToApp

@ void SwitchThreads(Thread* from, Thread* to)
.global SwitchThreads
.type SwitchThreads, %function
SwitchThreads:
  push {r4-r11, lr}
  str sp, [r0, #THREAD_STACK_POINTER]
  add r2, r0, #THREAD_USER_REGISTERS
  stmia r2, {sp, lr}^
  nop
  add r2, r0, #THREAD_FPU
  vmrs r3, fpscr
  vstmia r2, {d0-d15}
  str r3, [r0, #THREAD_FPSCR]
.global LoadThread
LoadThread:
  ldr r3, [r1, #THREAD_FPSCR]
  add r2, r1, #THREAD_FPU
  vldmia r2, {d0-d15}
  vmsr fpscr, r3
  add r2, r1, #THREAD_USER_REGISTERS
  ldmia r2, {sp, lr}^
  nop
  ldr r3, [r1, #THREAD_TLS]
  mcr p15, 0, r3, c13, c0, 3
  clrex
  ldr sp, [r1, #THREAD_STACK_POINTER]
  pop {r4-r11, pc}

@ void StartFirstThread(Thread* thread)
.global StartFirstThread
.type StartFirstThread, %function
StartFirstThread:
  mov r1, r0
  b LoadThread

@ Where a new app thread comes from SwitchThreads, with a Frame on its stack.
.global StartAppThread
.type StartAppThread, %function
StartAppThread:
  bl BeginThread
  b ReturnToApp

@ The same for a thread of the kernel: r4 is its function and r5 the argument.
.global StartKernelThread
.type StartKernelThread, %function
StartKernelThread:
  bl BeginThread
  cpsie i
  mov r0, r5
  blx r4
  b ExitThread

@ void GetAppStackAndLink(u32 out[2])
.global GetAppStackAndLink
.type GetAppStackAndLink, %function
GetAppStackAndLink:
  stmia r0, {sp, lr}^
  nop
  bx lr

@ void SetAppStackAndLink(const u32 in[2])
.global SetAppStackAndLink
.type SetAppStackAndLink, %function
SetAppStackAndLink:
  ldmia r0, {sp, lr}^
  nop
  bx lr

@ u32 ReadFpuException(u32 out[3]): fpexc, fpinst and fpinst2; takes the FPU out of that state.
.global ReadFpuException
.type ReadFpuException, %function
ReadFpuException:
  vmrs r1, fpexc
  vmrs r2, fpinst
  vmrs r3, fpinst2
  stmia r0, {r1-r3}
  mov r2, #0x40000000
  vmsr fpexc, r2
  mov r0, r1
  bx lr

@ void* memcpy(void* to, const void* from, size_t size)
.global memcpy
.type memcpy, %function
memcpy:
  push {r0, r4-r10, lr}
  orr r3, r0, r1
  tst r3, #3
  bne 3f
  subs r2, r2, #32
  blo 2f
1:
  pld [r1, #96]
  ldmia r1!, {r3-r10}
  subs r2, r2, #32
  stmia r0!, {r3-r10}
  bhs 1b
2:
  add r2, r2, #32
4:
  subs r2, r2, #4
  ldrhs r3, [r1], #4
  strhs r3, [r0], #4
  bhs 4b
  add r2, r2, #4
3:
  subs r2, r2, #1
  ldrbhs r3, [r1], #1
  strbhs r3, [r0], #1
  bhs 3b
  pop {r0, r4-r10, pc}

@ void* memset(void* to, int value, size_t size)
.global memset
.type memset, %function
memset:
  mov r12, r0
  and r1, r1, #0xFF
  orr r1, r1, r1, lsl #8
  orr r1, r1, r1, lsl #16
1:
  tst r12, #3
  beq 2f
  subs r2, r2, #1
  bxlo lr
  strb r1, [r12], #1
  b 1b
2:
  subs r2, r2, #4
  strhs r1, [r12], #4
  bhs 2b
  add r2, r2, #4
3:
  subs r2, r2, #1
  strbhs r1, [r12], #1
  bhs 3b
  bx lr
