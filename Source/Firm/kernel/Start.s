@ Copyright 2027 Dolphin Emulator Project
@ SPDX-License-Identifier: GPL-3.0-or-later

@ The first code that each core runs, with the MMU and the caches off.

#include "Layout.h"

.syntax unified
.cpu mpcore
.fpu vfpv2
.arm

.section .start, "ax", %progbits

@ Core 0, from the program that loaded the .firm.
.global _start
.type _start, %function
_start:
  cpsid aif, #0x13
  bl PrepareCore
  ldr sp, =g_boot_stacks + KERNEL_STACK_SIZE
  @ Until there are page tables, an exception ends in an endless loop.
  ldr r0, =BOOT_VECTORS
  ldr r1, =0xEAFFFFFE
  mov r2, #6
1:
  str r1, [r0], #8
  subs r2, r2, #1
  bne 1b
  @ Clear what the file doesn't contain.
  ldr r0, =__bss_start
  ldr r1, =__bss_end
  mov r2, #0
2:
  cmp r0, r1
  strlo r2, [r0], #4
  blo 2b
  bl BootCore0
3:
  wfi
  b 3b

@ The other cores, once core 0 has woken them up.
.global SecondaryStart
.type SecondaryStart, %function
SecondaryStart:
  cpsid aif, #0x13
  bl PrepareCore
  mrc p15, 0, r0, c0, c0, 5
  and r0, r0, #3
  ldr sp, =g_boot_stacks + KERNEL_STACK_SIZE
  add sp, sp, r0, lsl #12
  bl BootOtherCore
4:
  wfi
  b 4b

@ Same values as the 3DS's own system, but without MMU, data cache, branch prediction, high vectors
@ and unaligned accesses for now. One bit stays different (14): a new line in the L1 caches doesn't
@ replace the oldest one of its four, but any of them. Games go through more code than fits into
@ the cache again and again. Then the oldest line is always the one that is needed next, and none
@ of them would stay until then.
PrepareCore:
  ldr r0, =0x51078
  mov r1, #0
  mcr p15, 0, r0, c1, c0, 0   @ Control register.
  mcr p15, 0, r1, c1, c0, 1   @ Auxiliary control register.
  mcr p15, 0, r1, c7, c7, 0   @ Invalidate both caches and the branch targets.
  mcr p15, 0, r1, c7, c10, 4  @ Data synchronization barrier.
  mcr p15, 0, r1, c7, c5, 4   @ Flush the prefetch buffer.
  clrex
  mov r0, #0xF00000           @ Full access to the FPU.
  mcr p15, 0, r0, c1, c0, 2
  mcr p15, 0, r1, c7, c5, 4
  mov r0, #0x40000000         @ FPU on, no exceptions.
  vmsr fpexc, r0
  mov r0, #0x3000000          @ Flush to zero, default NaN.
  vmsr fpscr, r0
  bx lr

@ void EnableMmu(u32 translation_table_base)
.global EnableMmu
.type EnableMmu, %function
EnableMmu:
  mov r1, #0
  mcr p15, 0, r0, c2, c0, 0   @ Translation table base 0.
  mcr p15, 0, r1, c2, c0, 2   @ Only that one.
  mov r0, #1
  mcr p15, 0, r0, c3, c0, 0   @ Domain 0: check permissions.
  mcr p15, 0, r1, c8, c7, 0   @ Invalidate the TLBs.
  mcr p15, 0, r1, c7, c7, 0   @ Invalidate the caches.
  mcr p15, 0, r1, c7, c10, 4
  mcr p15, 0, r1, c7, c5, 4
  @ Return stack, dynamic and static branch prediction, folding, coherency with the other cores.
  mrc p15, 0, r0, c1, c0, 1
  orr r0, r0, #0x2F
  mcr p15, 0, r0, c1, c0, 1
  @ MMU, caches, branch prediction, high vectors, unaligned accesses, ARMv6 page tables.
  mrc p15, 0, r0, c1, c0, 0
  ldr r2, =0xC03805
  orr r0, r0, r2
  mcr p15, 0, r1, c7, c5, 4
  mcr p15, 0, r0, c1, c0, 0
  mcr p15, 0, r1, c7, c10, 4
  mcr p15, 0, r1, c7, c5, 4
  bx lr

.pool

.section .bss.boot_stacks, "aw", %nobits
.balign 8
.global g_boot_stacks
g_boot_stacks:
  .space 4 * KERNEL_STACK_SIZE
