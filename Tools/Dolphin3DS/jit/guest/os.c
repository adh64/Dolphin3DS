// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A small operating system in the style of the ones games link with, and threads that check their
// own data: preemptive priorities, mutexes, message queues, contexts and stacks in both RAM areas,
// lazily switched floating-point registers, heaps, arrays of objects, virtual calls and pointers to
// members.
#include <stdarg.h>
#include "os_layout.h"
#include "rt.h"
typedef uint32_t u32;
typedef int32_t s32;
typedef uint16_t u16;
typedef int16_t s16;
typedef uint8_t u8;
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
int OSSaveContext(Context*);
void OSLoadContext(Context*) __attribute__((noreturn));
void DecrementerEntry(int, Context*);
void SwitchFPUContext(int, Context*);
void DCZeroRange(void*, u32);
void DCFlushRange(void*, u32);
u32 InvokeMember(void*, u32, const void*);
void* SolidHeapAllocate(void*, u32, s32);
void CopyQuantized(const void* from, void* to, u32 pair_size);
void ConstructArray(void*, void (*)(void*, int), u32, u32);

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

static float interrupt_float = 1.5f;

void DecrementerCallback(int exception, Context* c)
{
  Context mine;
  ++scheduler_off;
  mine.state = mine.mode = 0;
  mine.srr1 = 0;
  SetCurrentContext(&mine);
  ++interrupts;
  if (interrupts % 3 == 0)
    interrupt_float = interrupt_float * 1.25f - 0.125f;
  if (interrupt_float > 100.0f)
    interrupt_float = 1.0f;
  if (interrupts % 5 == 0)
    WakeupThread(&retrace);
  ClearContext(&mine);
  SetCurrentContext(c);
  --scheduler_off;
  if (interrupts % 2)
    SelectThread(1);
  else
    Reschedule();
  OSLoadContext(c);
}

// --- Memory ---

// Solid heaps. The layout is what SolidHeapAllocate expects.
typedef struct Heap
{
  const void* vtable;
  u32 a[5];
  Mutex mutex;
  u32 b[15];
  u32 free, head;
  u32 begin, size;
} Heap;
_Static_assert(__builtin_offsetof(Heap, mutex) == 24 && __builtin_offsetof(Heap, free) == 108 &&
                   __builtin_offsetof(Heap, head) == 112,
               "assembly");
typedef struct
{
  void* (*allocate)(Heap*, u32, s32);
  u32 (*get_free)(Heap*);
} HeapTable;
static Heap* heaps[4];
static Heap* current_heap;
static u32 full;

void OnHeapFull(const char* f, ...)
{
  ++full;
}
static u32 GetFree(Heap* h)
{
  return h->free;
}
static const HeapTable solid_table = {(void*)SolidHeapAllocate, GetFree};

static void ResetHeap(Heap* h)
{
  h->head = h->begin;
  h->free = h->size;
}
static Heap* CreateHeap(u32 address, u32 size)
{
  Heap* h = (Heap*)address;
  memset(h, 0, sizeof *h);
  h->vtable = &solid_table;
  InitMutex(&h->mutex);
  h->begin = (address + sizeof *h + 31) & ~31;
  h->size = address + size - h->begin;
  ResetHeap(h);
  return h;
}

__attribute__((noinline)) void* Allocate(u32 size, s32 alignment, Heap* h)
{
  if (!h)
    h = current_heap;
  return ((const HeapTable*)h->vtable)->allocate(h, size, alignment);
}
__attribute__((noinline)) void* New(u32 size)
{
  return Allocate(size, 4, 0);
}
__attribute__((noinline)) void* NewAligned(u32 size, s32 alignment)
{
  return Allocate(size, alignment, 0);
}

__attribute__((noinline)) void ZeroMemory(void* p, u32 size)
{
  u32 a = (u32)p;
  if (!(a & 31) && !(size & 31))
  {
    DCZeroRange(p, size);
    return;
  }
  if (!(a & 3) && !(size & 15))
  {
    u32* w = p;
    for (u32 n = size >> 4; n; --n)
    {
      w[0] = 0;
      w[1] = 0;
      w[2] = 0;
      w[3] = 0;
      w += 4;
    }
    return;
  }
  u8* b = p;
  while (size--)
    *b++ = 0;
}

// --- What the threads do ---

static u32 Random(u32* s)
{
  *s = *s * 1664525 + 1013904223;
  return *s >> 7;
}

typedef struct Status
{
  u8 b[240];
} Status;
typedef struct
{
  Status* status;
  u32 count;
} ReadInfo;
typedef struct Object Object;
typedef struct
{
  u32 (*first)(Object*, u32);
  u32 (*second)(Object*, u32);
  void (*third)(Object*, float);
  u32 (*get)(const Object*);
} ObjectTable;
struct Object
{
  const ObjectTable* vtable;
  u32 a;
  Object* next;
  float f;
  ReadInfo* info;
  u32 b[3];
};

static u32 FirstA(Object* o, u32 x)
{
  return o->a += x;
}
static u32 FirstB(Object* o, u32 x)
{
  return o->a = o->a * 3 + x;
}
static u32 Second(Object* o, u32 x)
{
  return o->vtable->first(o, x ^ o->b[1]);
}
static void Third(Object* o, float f)
{
  o->f = o->f * 0.5f + f;
}
static u32 Get(const Object* o)
{
  return o->a ^ (u32)o->next;
}
static const ObjectTable table_a = {FirstA, Second, Third, Get},
                         table_b = {FirstB, Second, Third, Get};

static void ConstructInfo(ReadInfo* i, int whole)
{
  i->status = 0;
  i->count = 0;
  i->status = NewAligned(sizeof(Status) * 8, 32);
  ZeroMemory(i->status, sizeof(Status) * 8);
}
static void ConstructSmallInfo(ReadInfo* i, int whole)
{
  i->status = 0;
  i->count = 0;
  i->status = New(sizeof(Status) * 2 + 4);
  ZeroMemory(i->status, sizeof(Status) * 2 + 4);
}

typedef struct
{
  u32 id;
  Heap* heap;
  u32 seed;
  u32 rounds;
  MessageQueue* to;
  MessageQueue* from;
  u32 result;
} Work;

__attribute__((noinline)) u32 Variadic(u32 n, ...)
{
  va_list ap;
  va_start(ap, n);
  u32 sum = 0;
  while (n--)
  {
    sum = sum * 5 + va_arg(ap, u32);
    sum += (s32)va_arg(ap, double);
  }
  va_end(ap);
  return sum;
}

typedef struct
{
  u32 w[10];
} Words;
__attribute__((noinline)) void CopyAsDoubles(Words* d, const Words* s)
{
  for (int i = 0; i < 10; i += 2)
    asm volatile("lfd 0,0(%0); stfd 0,0(%1)" : : "b"(&s->w[i]), "b"(&d->w[i]) : "fr0", "memory");
}
__attribute__((noinline)) void CopyAsDoublesKept(Words* d, const Words* s)
{
  asm volatile("lfd 28,0(%0); lfd 29,8(%0); lfd 30,16(%0); lfd 31,24(%0); lfd 13,32(%0)\n"
               "stfd 28,0(%1); stfd 29,8(%1); stfd 30,16(%1); stfd 31,24(%1); stfd 13,32(%1)"
               :
               : "b"(s), "b"(d)
               : "fr28", "fr29", "fr30", "fr31", "fr13", "memory");
}

__attribute__((noinline)) u32 Recurse(u32 n, u32 x)
{
  if (!n)
    return x;
  u32 y = Recurse(n - 1, x * 7 + n);
  return y ^ (x >> 3) ^ n;
}

// Objects like a game makes at its start.
__attribute__((noinline)) void Construct(Work* w)
{
  static const struct
  {
    u32 offset;
    s32 table;
    u32 function;
  } first = {0, 0, 0}, second = {0, 4, 0}, direct = {0, -1, (u32)FirstA};
  u32 seed = w->seed;
  const u32 n = 1 + Random(&seed) % 4;
  Object* objects = Allocate(sizeof(Object) * n, 32, w->heap);
  for (u32 i = 0; i < n; ++i)
  {
    Object* o = &objects[i];
    o->vtable = &table_a;
    o->a = 7;
    o->next = 0;
    o->f = 0.25f;
    o->info = Allocate(sizeof(ReadInfo) * 4, 4, w->heap);
    ConstructArray(o->info,
                   (void (*)(void*, int))((i ^ w->id) & 1 ? ConstructInfo : ConstructSmallInfo),
                   sizeof(ReadInfo), 4);
    o->b[0] = o->b[1] = o->b[2] = i;
    if (i & 1)
      o->vtable = &table_b;
    if (i)
      objects[i - 1].next = o;
  }
  for (Object* o = objects; o; o = o->next)
  {
    for (int i = 0; i < 4; ++i)
    {
      const u32 size = ((o->b[0] ^ w->id) & 1 ? sizeof(Status) * 8 : sizeof(Status) * 2 + 4);
      if (!o->info[i].status)
      {
        Fail(2, i, (u32)o, (u32)o->info);
        continue;
      }
      const u32* p = (const u32*)o->info[i].status;
      for (u32 k = 0; k < size / 4; ++k)
        CHECK(3, p[k], 0);
      ((u32*)p)[0] = w->id;
    }
    u32 a = 7;
    float f = 0.25f;
    const u32 k = o->b[0];
    for (u32 i = 0; i < 6; ++i)
    {
      u32 got;
      switch (i % 5)
      {
      case 0:
        got = o->vtable->first(o, i);
        a = k & 1 ? a * 3 + i : a + i;
        break;
      case 1:
        got = o->vtable->second(o, i);
        a = k & 1 ? a * 3 + (i ^ k) : a + (i ^ k);
        break;
      case 2:
        got = InvokeMember(o, i, &first);
        a = k & 1 ? a * 3 + i : a + i;
        break;
      case 3:
        got = InvokeMember(o, i, &second);
        a = k & 1 ? a * 3 + (i ^ k) : a + (i ^ k);
        break;
      default:
        got = InvokeMember(o, i, &direct);
        a += i;
        break;
      }
      CHECK(4, got, a);
      o->vtable->third(o, i);
      f = f * 0.5f + i;
    }
    CHECK(5, o->vtable->get(o), a ^ (u32)o->next);
    CHECK(5, (s32)(o->f * 1024), (s32)(f * 1024));
  }
  w->seed = seed;
}

__attribute__((noinline)) void Pieces(Work* w)
{
  enum
  {
    N = 24
  };
  static const s32 alignments[] = {4, 32, 8, 16, 0, 4, 32, 64};
  u32* piece[N];
  u32 size[N];
  for (u32 i = 0; i < N; ++i)
  {
    size[i] = 1 + Random(&w->seed) % 40;
    const s32 alignment = alignments[Random(&w->seed) & 7];
    piece[i] = Allocate(size[i] * 4, alignment, w->heap);
    if (!piece[i])
    {
      Fail(6, i, size[i], w->id);
      return;
    }
    if (alignment > 4)
      CHECK(7, (u32)piece[i] & (alignment - 1), 0);
    for (u32 k = 0; k < size[i]; ++k)
      piece[i][k] = w->id << 24 | i << 16 | k;
  }
  for (u32 i = 0; i < N; ++i)
    for (u32 k = 0; k < size[i]; ++k)
      CHECK(8, piece[i][k], w->id << 24 | i << 16 | k);
}

__attribute__((noinline)) void Copies(Work* w)
{
  Words a, b, c, e;
  for (int i = 0; i < 10; ++i)
  {
    const u32 r = Random(&w->seed);
    switch (r & 7)
    {
    case 0:
      a.w[i] = 0x80000000 | (r & 0x7FFFFC);
      break;
    case 1:
      a.w[i] = 0x90000000 | (r & 0x7FFFFC);
      break;
    case 2:
      a.w[i] = r & 0xFF;
      break;
    case 3:
      a.w[i] = ~r;
      break;
    case 4:
      a.w[i] = 0;
      break;
    case 5:
      a.w[i] = 0x3F800000;
      break;
    default:
      a.w[i] = r << 8;
      break;
    }
  }
  CopyAsDoubles(&b, &a);
  CopyAsDoublesKept(&c, &b);
  e = c;
  for (int i = 0; i < 10; ++i)
    CHECK(9, e.w[i], a.w[i]);
}

__attribute__((noinline)) float Kernel(float x, float y, int n)
{
  float a = x, b = y, c = 0.5f, d = 1.25f;
  for (int i = 0; i < n; ++i)
  {
    a = a * c + d;
    b = b * d - a * c;
    c = c * 0.75f + 0.125f;
    if (b > 1000.0f)
      b *= 0.001f;
    if (b < -1000.0f)
      b *= -0.001f;
    d = d * 0.5f + 0.6f;
  }
  return a + b + c + d;
}

__attribute__((noinline)) void Floats(Work* w)
{
  const float x = (w->id + 1) * 0.375f, y = 3.0f - w->id;
  const float first = Kernel(x, y, 20);
  for (int i = 0; i < 6; ++i)
  {
    const float again = Kernel(x, y, 20);
    if (again != first)
    {
      union
      {
        float f;
        u32 u;
      } p = {first}, q = {again};
      Fail(11, p.u, q.u, w->id);
    }
  }
  // Quantized with this thread's own settings.
  const u32 gqr = (w->id & 1 ? 0x00040004u : 0x00070007u) | (w->id << 24) | (w->id << 8);
  asm volatile("mtspr 917,%0" : : "r"(gqr));
  if (w->id & 1)
  {
    u8 in[4] __attribute__((aligned(8))) = {(u8)(100 + w->id), 7, 99, 3},
             out[4] __attribute__((aligned(8)));
    for (int i = 0; i < 4; ++i)
    {
      CopyQuantized(in, out, 2);
      for (int k = 0; k < 4; ++k)
        CHECK(12, out[k], in[k]);
      if (i == 1)
        YieldThread();
    }
  }
  else
  {
    s16 in[4] __attribute__((aligned(8))) = {(s16)(100 + w->id), 7, 99, 3},
              out[4] __attribute__((aligned(8)));
    for (int i = 0; i < 4; ++i)
    {
      CopyQuantized(in, out, 4);
      for (int k = 0; k < 4; ++k)
        CHECK(12, (u16)out[k], (u16)in[k]);
      if (i == 1)
        YieldThread();
    }
  }
}

// Code that gets loaded: "li r3,x; addi r3,r3,y; blr" with new numbers each time.
static u32 modules[8][8] __attribute__((aligned(32)));
__attribute__((noinline)) void Load(Work* w)
{
  u32* m = modules[w->id & 7];
  const u32 x = Random(&w->seed) & 0x7FFF, y = Random(&w->seed) & 0x7FFF;
  m[0] = 0x38600000 | x;
  m[1] = 0x38630000 | y;
  m[2] = 0x4E800020;
  DCFlushRange(m, 32);
  asm volatile("icbi 0,%0; sync; isync" : : "r"(m));
  CHECK(13, ((u32(*)(void))m)(), x + y);
}

static u32 WorkThread(void* argument)
{
  Work* w = argument;
  for (u32 round = 0; round < w->rounds; ++round)
  {
    void* message;
    ReceiveMessage(w->from, &message, 1);
    CHECK(14, message, round * 4 + 1);
    Construct(w);
    Pieces(w);
    if ((w->id ^ round) & 1)
      Floats(w);
    Copies(w);
    Load(w);
    CHECK(15, Variadic(3, w->id, 2.0, round, 3.0, 5u, 4.0),
          ((w->id + 2) * 5 + round + 3) * 5 + 5 + 4);
    CHECK(16, Recurse(20 + w->id * 3, w->id), Recurse(20 + w->id * 3, w->id));
    if (round & 1)
      SleepThread(&retrace);
    Construct(w);
    CHECK(17, *current->stack_end, 0xDEADBABE);
    w->result += round + 1;
    SendMessage(w->to, (void*)(w->id << 8 | round), 1);
  }
  return 0;
}

enum
{
  THREADS = 6,
  ROUNDS = 3
};
static Thread main_thread;
static Thread mem1_threads[THREADS];
static Work work[THREADS];
static MessageQueue to_main, to_work[THREADS];
static void* to_main_array[4];
static void* to_work_array[THREADS][2];
static u32 main_stack_end;
extern u8 FatalException[];

int main(void)
{
  OSDisableInterrupts();
  for (int i = 0; i < 16; ++i)
    LOW(EXCEPTION_TABLE + i * 4, u32) = (u32)FatalException;
  LOW(EXCEPTION_TABLE + 7 * 4, u32) = (u32)SwitchFPUContext;
  LOW(EXCEPTION_TABLE + 8 * 4, u32) = (u32)DecrementerEntry;
  // This is a thread too from now on.
  Thread* me = &main_thread;
  memset(me, 0, sizeof *me);
  me->state = RUNNING;
  me->priority = me->base = 16;
  me->stack_end = &main_stack_end;
  LOW(CURRENT_THREAD, u32) = (u32)me;
  LOW(FPU_CONTEXT, u32) = 0;
  ClearContext(&me->context);
  SetCurrentContext(&me->context);
  OSEnableInterrupts();

  heaps[0] = CreateHeap(0x80800000, 0x80000);
  heaps[1] = CreateHeap(0x90100000, 0x80000);
  heaps[2] = CreateHeap(0x80900000, 0x80000);
  heaps[3] = CreateHeap(0x90200000, 0x80000);
  current_heap = heaps[1];
  InitMessageQueue(&to_main, to_main_array, 4);
  for (u32 i = 0; i < THREADS; ++i)
  {
    Work* w = &work[i];
    w->id = i + 1;
    w->heap = heaps[i & 1];
    w->seed = i * 7919 + 13;
    w->rounds = ROUNDS;
    InitMessageQueue(&to_work[i], to_work_array[i], 2);
    w->to = &to_main;
    w->from = &to_work[i];
    // Contexts and stacks in both kinds of RAM.
    Thread* t = i & 2 ? (Thread*)(0x90300000 + i * 0x1000) : &mem1_threads[i];
    void* stack = (void*)((i % 3 == 1 ? 0x90400000 : 0x80A00000) + (i + 1) * 0x4000);
    CreateThread(t, WorkThread, w, stack, 0x4000, 14 + i % 3);
    ResumeThread(t);
  }
  for (u32 round = 0; round < ROUNDS; ++round)
  {
    current_heap = heaps[round & 3];
    for (u32 i = 0; i < THREADS; ++i)
      SendMessage(&to_work[i], (void*)(round * 4 + 1), 1);
    u32 seen = 0;
    for (u32 i = 0; i < THREADS; ++i)
    {
      void* m;
      ReceiveMessage(&to_main, &m, 1);
      CHECK(18, (u32)m & 0xFF, round);
      seen |= 1u << ((u32)m >> 8);
    }
    CHECK(19, seen, 0x7E);
    for (int i = 0; i < 4; ++i)
    {
      CHECK(20, heaps[i]->mutex.count, 0);
      CHECK(21, heaps[i]->head + heaps[i]->free, heaps[i]->begin + heaps[i]->size);
      ResetHeap(heaps[i]);
    }
  }
  for (u32 i = 0; i < THREADS; ++i)
    CHECK(22, work[i].result, 6);
  OSDisableInterrupts();
  printf("%u failures, %u times a heap was full, %u interrupts\n", failures, full, interrupts);
  if (failures)
  {
    printf("first: kind %u, %08x %08x %u after %u interrupts;", failure_info[0], failure_info[1],
           failure_info[2], failure_info[3], failure_info[4]);
    for (int i = 0; i < 32; ++i)
      if (failure_kind[i])
        printf(" %d: %u", i, failure_kind[i]);
    printf("\n");
  }
  return failures;
}
