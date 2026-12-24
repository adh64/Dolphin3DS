// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A small operating system in the style of the ones games link with: contexts, threads with
// priorities, mutexes and message queues. os.S has the rest of it.
#include <stdarg.h>
#include "os_layout.h"
#include "rt.h"
typedef uint32_t u32;
typedef int32_t s32;
typedef uint16_t u16;
typedef int16_t s16;
typedef uint8_t u8;
typedef int8_t s8;
typedef int BOOL;

typedef struct Context
{
  u32 gpr[32];
  u32 cr, lr, ctr, xer;
  double fpr[32];
  u32 fpscr_pad, fpscr;
  u32 srr0, srr1;
  u16 mode, state;
  u32 gqr[8];
  u32 psf_pad;
  double psf[32];
} Context;
_Static_assert(__builtin_offsetof(Context, srr0) == CTX_SRR0 &&
                   __builtin_offsetof(Context, state) == CTX_STATE &&
                   __builtin_offsetof(Context, gqr) == CTX_GQR &&
                   __builtin_offsetof(Context, psf) == CTX_PSF,
               "os_layout.h");

struct Thread;
typedef struct
{
  struct Thread *head, *tail;
} ThreadQueue;
typedef struct
{
  struct Thread *next, *prev;
} ThreadLink;
struct Mutex;
typedef struct
{
  struct Mutex *next, *prev;
} MutexLink;
typedef struct
{
  struct Mutex *head, *tail;
} MutexQueue;
typedef struct Mutex
{
  ThreadQueue queue;
  struct Thread* thread;
  s32 count;
  MutexLink link;
} Mutex;
typedef struct Thread
{
  Context context;
  u16 state, attr;
  s32 suspend, priority, base;
  void* val;
  ThreadQueue* queue;
  ThreadLink link;
  ThreadQueue join;
  Mutex* mutex;
  MutexQueue mutexes;
  ThreadLink active;
  u32 *stack_base, *stack_end;
} Thread;
typedef struct
{
  ThreadQueue send, receive;
  void** array;
  s32 count, first, used;
} MessageQueue;
enum
{
  READY = 1,
  RUNNING = 2,
  WAITING = 4,
  MORIBUND = 8
};

int OSDisableInterrupts(void);
int OSEnableInterrupts(void);
int OSRestoreInterrupts(int);
void CallOnStack(void (*function)(void), void* stack_end);
int OSSaveContext(Context*);
void OSLoadContext(Context*) __attribute__((noreturn));
void DecrementerEntry(int, Context*);
void SwitchFPUContext(int, Context*);
void SaveFPUContext(int, int, Context*);
void LoadFPUContext(int, Context*);

#define LOW(offset, type) (*(volatile type*)(0x80000000 + (offset)))
#define current ((Thread*)LOW(CURRENT_THREAD, u32))

static ThreadQueue run_queue[32];
static volatile u32 run_bits;
static volatile BOOL run_hint;
static volatile s32 scheduler_off;
static volatile u32 interrupts;
static ThreadQueue retrace;
static volatile u32 failures;
static u32 failure_kind[32];
static u32 failure_info[8];

__attribute__((noinline)) void Fail(u32 kind, u32 a, u32 b, u32 c)
{
  int e = OSDisableInterrupts();
  if (!failures)
  {
    failure_info[0] = kind;
    failure_info[1] = a;
    failure_info[2] = b;
    failure_info[3] = c;
    failure_info[4] = interrupts;
  }
  ++failures;
  ++failure_kind[kind];
  OSRestoreInterrupts(e);
}
#define CHECK(kind, x, y)                                                                          \
  do                                                                                               \
  {                                                                                                \
    u32 x_ = (u32)(x), y_ = (u32)(y);                                                              \
    if (x_ != y_)                                                                                  \
      Fail(kind, x_, y_, __LINE__);                                                                \
  } while (0)

void OnFatalException(int exception, Context* c)
{
  printf("exception %d at %08x lr %08x r1 %08x r3 %08x, %u interrupts\n", exception, c->srr0, c->lr,
         c->gpr[1], c->gpr[3], interrupts);
}

// --- Contexts and threads ---

static void SetCurrentContext(Context* c)
{
  LOW(VIRTUAL_CONTEXT, u32) = (u32)c;
  LOW(PHYSICAL_CONTEXT, u32) = (u32)c & 0x3FFFFFFF;
  u32 msr;
#ifdef SWITCHES_FPU_AT_ONCE
  // The other way: a thread gets its registers back in the middle of C code, long before it goes
  // on.
  asm volatile("mfmsr %0; ori %0,%0,0x2002; mtmsr %0; isync" : "=r"(msr));
  c->srr1 |= 0x2000;
  Context* const last = (Context*)LOW(FPU_CONTEXT, u32);
  if (last == c)
    return;
  if (last)
    SaveFPUContext(0, 0, last);
  LoadFPUContext(0, c);
  LOW(FPU_CONTEXT, u32) = (u32)c;
#else
  if ((Context*)LOW(FPU_CONTEXT, u32) == c)
  {
    c->srr1 |= 0x2000;
    asm volatile("mfmsr %0; ori %0,%0,2; mtmsr %0" : "=r"(msr));
  }
  else
  {
    c->srr1 &= ~0x2000;
    asm volatile("mfmsr %0; rlwinm %0,%0,0,19,17; ori %0,%0,2; mtmsr %0; isync" : "=r"(msr));
  }
#endif
}

static void ClearContext(Context* c)
{
  c->mode = 0;
  c->state = 0;
  if ((Context*)LOW(FPU_CONTEXT, u32) == c)
    LOW(FPU_CONTEXT, u32) = 0;
}

static void Enqueue(ThreadQueue* q, Thread* t)  // by priority
{
  Thread* next;
  for (next = q->head; next && next->priority <= t->priority; next = next->link.next)
    ;
  if (!next)
  {
    Thread* prev = q->tail;
    if (!prev)
      q->head = t;
    else
      prev->link.next = t;
    t->link.prev = prev;
    t->link.next = 0;
    q->tail = t;
  }
  else
  {
    Thread* prev = next->link.prev;
    next->link.prev = t;
    t->link.next = next;
    t->link.prev = prev;
    if (!prev)
      q->head = t;
    else
      prev->link.next = t;
  }
}

static void EnqueueTail(ThreadQueue* q, Thread* t)
{
  Thread* prev = q->tail;
  if (!prev)
    q->head = t;
  else
    prev->link.next = t;
  t->link.prev = prev;
  t->link.next = 0;
  q->tail = t;
}

static void Dequeue(ThreadQueue* q, Thread* t)
{
  Thread *next = t->link.next, *prev = t->link.prev;
  if (!next)
    q->tail = prev;
  else
    next->link.prev = prev;
  if (!prev)
    q->head = next;
  else
    prev->link.next = next;
}

static void SetRun(Thread* t)
{
  t->queue = &run_queue[t->priority];
  EnqueueTail(t->queue, t);
  run_bits |= 1u << (31 - t->priority);
  run_hint = 1;
}

static void UnsetRun(Thread* t)
{
  ThreadQueue* q = t->queue;
  Dequeue(q, t);
  if (!q->head)
    run_bits &= ~(1u << (31 - t->priority));
  t->queue = 0;
}

static s32 EffectivePriority(Thread* t)
{
  s32 p = t->base;
  for (Mutex* m = t->mutexes.head; m; m = m->link.next)
  {
    Thread* blocked = m->queue.head;
    if (blocked && blocked->priority < p)
      p = blocked->priority;
  }
  return p;
}

static Thread* SetEffectivePriority(Thread* t, s32 priority)
{
  switch (t->state)
  {
  case READY:
    UnsetRun(t);
    t->priority = priority;
    SetRun(t);
    break;
  case WAITING:
    Dequeue(t->queue, t);
    t->priority = priority;
    Enqueue(t->queue, t);
    if (t->mutex)
      return t->mutex->thread;
    break;
  case RUNNING:
    run_hint = 1;
    t->priority = priority;
    break;
  }
  return 0;
}

static void PromoteThread(Thread* t, s32 priority)
{
  do
  {
    if (t->suspend > 0 || t->priority <= priority)
      break;
    t = SetEffectivePriority(t, priority);
  } while (t);
}

static Context idle_context;
static volatile u32 idle_rounds;

__attribute__((noinline)) static Thread* SelectThread(BOOL yield)
{
  if (scheduler_off > 0)
    return 0;
  Context* c = (Context*)LOW(VIRTUAL_CONTEXT, u32);
  Thread* t = current;
  if (t && c != &t->context)
    return 0;
  if (t)
  {
    if (t->state == RUNNING)
    {
      if (!yield)
      {
        const s32 p = run_bits ? __builtin_clz(run_bits) : 32;
        if (t->priority <= p)
          return 0;
      }
      t->state = READY;
      SetRun(t);
    }
    if (!(t->context.state & STATE_EXC) && OSSaveContext(&t->context))
      return 0;
  }
  LOW(CURRENT_THREAD, u32) = 0;
  if (!run_bits)
  {
    SetCurrentContext(&idle_context);
    do
    {
      OSEnableInterrupts();
      while (!run_bits)
        ++idle_rounds;
      OSDisableInterrupts();
    } while (!run_bits);
    ClearContext(&idle_context);
  }
  run_hint = 0;
  const s32 p = __builtin_clz(run_bits);
  ThreadQueue* q = &run_queue[p];
  t = q->head;
  Dequeue(q, t);
  if (!q->head)
    run_bits &= ~(1u << (31 - p));
  t->queue = 0;
  t->state = RUNNING;
  LOW(CURRENT_THREAD, u32) = (u32)t;
  SetCurrentContext(&t->context);
  OSLoadContext(&t->context);
  return t;
}

static void Reschedule(void)
{
  if (run_hint)
    SelectThread(0);
}

static void SleepThread(ThreadQueue* q)
{
  int e = OSDisableInterrupts();
  Thread* t = current;
  t->state = WAITING;
  t->queue = q;
  Enqueue(q, t);
  run_hint = 1;
  Reschedule();
  OSRestoreInterrupts(e);
}

static void WakeupThread(ThreadQueue* q)
{
  int e = OSDisableInterrupts();
  Thread* t;
  while ((t = q->head))
  {
    Thread* next = t->link.next;
    if (!next)
      q->tail = 0;
    else
      next->link.prev = 0;
    q->head = next;
    t->state = READY;
    if (t->suspend <= 0)
      SetRun(t);
  }
  Reschedule();
  OSRestoreInterrupts(e);
}

static void YieldThread(void)
{
  int e = OSDisableInterrupts();
  SelectThread(1);
  OSRestoreInterrupts(e);
}

static void ExitThread(void)
{
  OSDisableInterrupts();
  Thread* t = current;
  ClearContext(&t->context);
  t->state = MORIBUND;
  WakeupThread(&t->join);
  run_hint = 1;
  Reschedule();
  for (;;)
    ;
}

static void CreateThread(Thread* t, u32 (*f)(void*), void* arg, void* stack, u32 size, s32 priority)
{
  memset(t, 0, sizeof *t);
  t->state = READY;
  t->suspend = 1;
  t->priority = t->base = priority;
  u32 sp = ((u32)stack & ~7) - 8;
  ((u32*)sp)[0] = 0;
  ((u32*)sp)[1] = 0;
  Context* c = &t->context;
  extern u8 _SDA_BASE_[], _SDA2_BASE_[];
  c->srr0 = (u32)f;
  c->gpr[1] = sp;
  c->srr1 = 0x9032;
  for (int i = 0; i < 8; ++i)
    c->gqr[i] = 0;
  c->gpr[2] = (u32)_SDA2_BASE_;
  c->gpr[13] = (u32)_SDA_BASE_;
  c->gpr[3] = (u32)arg;
  c->lr = (u32)ExitThread;
  t->stack_base = stack;
  t->stack_end = (u32*)((u32)stack - size);
  *t->stack_end = 0xDEADBABE;
}

static void ResumeThread(Thread* t)
{
  int e = OSDisableInterrupts();
  if (--t->suspend == 0)
  {
    t->priority = EffectivePriority(t);
    SetRun(t);
    Reschedule();
  }
  OSRestoreInterrupts(e);
}

// --- Mutexes and messages ---

static void InitMutex(Mutex* m)
{
  m->queue.head = m->queue.tail = 0;
  m->thread = 0;
  m->count = 0;
}

void OSLockMutex(Mutex* m)
{
  int e = OSDisableInterrupts();
  Thread* me = current;
  for (;;)
  {
    Thread* owner = m->thread;
    if (!owner)
    {
      m->thread = me;
      ++m->count;
      Mutex* prev = me->mutexes.tail;
      if (!prev)
        me->mutexes.head = m;
      else
        prev->link.next = m;
      m->link.prev = prev;
      m->link.next = 0;
      me->mutexes.tail = m;
      break;
    }
    if (owner == me)
    {
      ++m->count;
      break;
    }
    me->mutex = m;
    PromoteThread(m->thread, me->priority);
    SleepThread(&m->queue);
    me->mutex = 0;
  }
  OSRestoreInterrupts(e);
}

void OSUnlockMutex(Mutex* m)
{
  int e = OSDisableInterrupts();
  Thread* me = current;
  if (m->thread == me && --m->count == 0)
  {
    Mutex *next = m->link.next, *prev = m->link.prev;
    if (!next)
      me->mutexes.tail = prev;
    else
      next->link.prev = prev;
    if (!prev)
      me->mutexes.head = next;
    else
      prev->link.next = next;
    m->thread = 0;
    if (me->priority < me->base)
      me->priority = EffectivePriority(me);
    WakeupThread(&m->queue);
  }
  else if (m->thread != me)
    Fail(1, (u32)m->thread, (u32)me, (u32)m);
  OSRestoreInterrupts(e);
}

static void InitMessageQueue(MessageQueue* q, void** array, s32 count)
{
  memset(q, 0, sizeof *q);
  q->array = array;
  q->count = count;
}

static BOOL SendMessage(MessageQueue* q, void* message, BOOL wait)
{
  int e = OSDisableInterrupts();
  while (q->count <= q->used)
  {
    if (!wait)
    {
      OSRestoreInterrupts(e);
      return 0;
    }
    SleepThread(&q->send);
  }
  q->array[(q->first + q->used) % q->count] = message;
  ++q->used;
  WakeupThread(&q->receive);
  OSRestoreInterrupts(e);
  return 1;
}

static BOOL ReceiveMessage(MessageQueue* q, void** message, BOOL wait)
{
  int e = OSDisableInterrupts();
  while (!q->used)
  {
    if (!wait)
    {
      OSRestoreInterrupts(e);
      return 0;
    }
    SleepThread(&q->receive);
  }
  if (message)
    *message = q->array[q->first];
  q->first = (q->first + 1) % q->count;
  --q->used;
  WakeupThread(&q->send);
  OSRestoreInterrupts(e);
  return 1;
}

// --- Interrupts ---

// Each program has its own. Returns whether other threads with the same priority get their turn.
static BOOL OnInterrupt(void);

void DecrementerCallback(int exception, Context* c)
{
  Context mine;
  ++scheduler_off;
  mine.state = mine.mode = 0;
  mine.srr1 = 0;
  SetCurrentContext(&mine);
  ++interrupts;
  const BOOL yields = OnInterrupt();
  ClearContext(&mine);
  SetCurrentContext(c);
  --scheduler_off;
  if (yields)
    SelectThread(1);
  else
    Reschedule();
  OSLoadContext(c);
}

// --- Start ---

extern u8 FatalException[];

// The running program is a thread too from now on.
static void StartThreads(Thread* me, u32* stack_base, u32* stack_end)
{
  OSDisableInterrupts();
  for (int i = 0; i < 16; ++i)
    LOW(EXCEPTION_TABLE + i * 4, u32) = (u32)FatalException;
  LOW(EXCEPTION_TABLE + 7 * 4, u32) = (u32)SwitchFPUContext;
  LOW(EXCEPTION_TABLE + 8 * 4, u32) = (u32)DecrementerEntry;
  memset(me, 0, sizeof *me);
  me->state = RUNNING;
  me->priority = me->base = 16;
  me->stack_base = stack_base;
  me->stack_end = stack_end;
  LOW(CURRENT_THREAD, u32) = (u32)me;
  LOW(FPU_CONTEXT, u32) = 0;
  ClearContext(&me->context);
  SetCurrentContext(&me->context);
  OSEnableInterrupts();
}
