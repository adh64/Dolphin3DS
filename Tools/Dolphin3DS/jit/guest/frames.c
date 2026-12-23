// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A small game: for each frame, it moves its objects, draws them with a library like Nintendo's,
// shows the picture and waits for the next one, while another thread makes the sound. For the test
// of what can be left out while a frame isn't shown (Source/Core/Core/PowerPC/DrawCode).
//
// The names of the functions that send something to draw say what the test expects:
//   Draw...  nobody would miss it
//   Keep...  the game needs something that it does besides drawing
#include "threads.inc"

#define NOINLINE __attribute__((noinline))
enum
{
  FRAMES = 40
};

// --- The graphics library ---

typedef union
{
  volatile u8 u8;
  volatile u16 u16;
  volatile s16 s16;
  volatile u32 u32;
  volatile float f32;
} GatherPipe;
#define PIPE (*(GatherPipe*)0xCC008000)

typedef struct
{
  float m[3][4];
} Matrix;

// Nintendo's library moves matrices in pairs of floats, also to the GPU. Not every assembler knows
// the instructions (56: psq_l, 60: psq_st).
#define PAIR(opcode, fpr, offset, base)                                                            \
  ".long " #opcode " << 26 | " #fpr " << 21 | " #base " << 16 | (" #offset ")\n"
#define MOVE_MATRIX(from, to, step)                                                                \
  do                                                                                               \
  {                                                                                                \
    register const Matrix* from_register __asm__("r3") = (from);                                   \
    register volatile void* to_register __asm__("r4") = (to);                                      \
    __asm__ volatile(PAIR(56, 0, 0, 3) PAIR(56, 1, 8, 3) PAIR(56, 2, 16, 3) PAIR(56, 3, 24, 3)     \
                         PAIR(56, 4, 32, 3) PAIR(56, 5, 40, 3) PAIR(60, 0, 0, 4)                   \
                             PAIR(60, 1, step, 4) PAIR(60, 2, 2 * step, 4)                         \
                                 PAIR(60, 3, 3 * step, 4) PAIR(60, 4, 4 * step, 4)                 \
                                     PAIR(60, 5, 5 * step, 4)                                      \
                     :                                                                             \
                     : "r"(from_register), "r"(to_register)                                        \
                     : "memory", "fr0", "fr1", "fr2", "fr3", "fr4", "fr5");                        \
  } while (0)

// What the library has set the GPU to, or is about to. The distances are like in the real one.
typedef struct
{
  u32 vcd_lo, vcd_hi, vat_a[8], vat_b[8], vat_c[8];
  u32 colors[4];
  u32 blend;
  u32 unused_1[92];
  u32 copy;  // the command that shows a picture
  u32 copy_address;
  u32 unused_2[258];
  u32 dirty;  // 1 << format, or 0x100 for the attributes
} GraphicsState;
_Static_assert(sizeof(GraphicsState) == 0x600, "");
static GraphicsState graphics_state;
#ifdef NO_STATE_POINTER
#define state (&graphics_state)
#else
static GraphicsState* volatile state;
#endif

enum Format
{
  COLORED,   // floating-point positions and a color
  TEXTURED,  // 16-bit positions and texture coordinates
};
enum Primitive
{
  QUADS = 0x80,
  TRIANGLES = 0x90,
  STRIP = 0x98,
};

static inline void SendBP(u32 value)
{
  PIPE.u8 = 0x61;
  PIPE.u32 = value;
}
static inline void SendCP(u32 address, u32 value)
{
  PIPE.u8 = 0x08;
  PIPE.u8 = address;
  PIPE.u32 = value;
}
static inline void SendVector(float x, float y, float z)
{
  PIPE.f32 = x;
  PIPE.f32 = y;
  PIPE.f32 = z;
}
static inline void SendShorts(s32 x, s32 y, s32 z)
{
  PIPE.s16 = x;
  PIPE.s16 = y;
  PIPE.s16 = z;
}

NOINLINE void SetAttributes(u32 lo, u32 hi)
{
  state->vcd_lo = lo;
  state->vcd_hi = hi;
  state->dirty |= 0x100;
}
NOINLINE void SetFormat(u32 format, u32 a, u32 b, u32 c)
{
  state->vat_a[format] = a;
  state->vat_b[format] = b;
  state->vat_c[format] = c;
  state->dirty |= 1 << format;
}
NOINLINE void SetColor(u32 index, u32 color)
{
  state->colors[index] = color;
  SendBP(0xE0000000 + (index << 25) + ((color & 0xFF) << 12) + (color >> 24));
  SendBP(0xE1000000 + (index << 25) + ((color >> 16 & 0xFF) << 12) + (color >> 8 & 0xFF));
}
NOINLINE void SetBlend(u32 mode)
{
  if (state->blend == mode)
    return;
  state->blend = mode;
  SendBP(0x41000000 | mode);
}
NOINLINE void LoadMatrix(const Matrix* m, u32 index)
{
  PIPE.u8 = 0x10;
  PIPE.u16 = 11;
  PIPE.u16 = index * 4;
  MOVE_MATRIX(m, &PIPE, 0);
}
NOINLINE void SendFormats(void)
{
  if (state->dirty & 0x100)
  {
    SendCP(0x50, state->vcd_lo);
    SendCP(0x60, state->vcd_hi);
  }
  for (u32 i = 0; i < 8; ++i)
  {
    if (!(state->dirty >> i & 1))
      continue;
    SendCP(0x70 + i, state->vat_a[i]);
    SendCP(0x80 + i, state->vat_b[i]);
    SendCP(0x90 + i, state->vat_c[i]);
  }
  state->dirty = 0;
}
NOINLINE void Begin(enum Primitive primitive, enum Format format, u32 count)
{
  if (state->dirty)
    SendFormats();
  PIPE.u8 = primitive | format;
  PIPE.u16 = count;
}
NOINLINE void CallDisplayList(const void* list, u32 size)
{
  if (state->dirty)
    SendFormats();
  PIPE.u8 = 0x40;
  PIPE.u32 = (u32)list & 0x3FFFFFFF;
  PIPE.u32 = size;
}
NOINLINE void UseFormat(enum Format format)
{
  if (format == COLORED)
  {
    SetAttributes(1 << 9 | 1 << 13, 0);
    SetFormat(COLORED, 1 | 4 << 1 | 1 << 13 | 5 << 14 | 1 << 30, 0x80000000, 0);
  }
  else
  {
    SetAttributes(1 << 9, 1);
    SetFormat(TEXTURED, 1 | 3 << 1 | 8 << 4 | 1 << 21 | 3 << 22 | 8 << 25 | 1 << 30, 0x80000000, 0);
  }
}
// Makes the GPU raise an interrupt when it gets there.
NOINLINE void SendSignal(u32 token)
{
  SendBP(0x48000000 | token);
  SendBP(0x47000000 | token);
}
NOINLINE void ShowPicture(u32 address, u32 clear)
{
  if (clear)
    SendBP(0x4F000000);
  state->copy_address = 0x4B000000 | address >> 5;
  SendBP(state->copy_address);
  state->copy = 0x52000000 | 0x4000 | 3 | clear << 11;
  SendBP(state->copy);
}

// --- Matrices ---

NOINLINE void SetIdentity(Matrix* m)
{
  for (int i = 0; i < 3; ++i)
  {
    for (int j = 0; j < 4; ++j)
      m->m[i][j] = i == j;
  }
}
NOINLINE void Multiply(const Matrix* a, const Matrix* b, Matrix* result)
{
  Matrix r;
  for (int i = 0; i < 3; ++i)
  {
    for (int j = 0; j < 4; ++j)
    {
      r.m[i][j] = a->m[i][0] * b->m[0][j] + a->m[i][1] * b->m[1][j] + a->m[i][2] * b->m[2][j];
      if (j == 3)
        r.m[i][j] += a->m[i][3];
    }
  }
  *result = r;
}

// The matrix stack belongs to the functions that draw.
static Matrix matrix_stack[8];
static Matrix* top_matrix = matrix_stack;
NOINLINE void PushMatrix(void)
{
  MOVE_MATRIX(top_matrix, top_matrix + 1, 8);
  ++top_matrix;
}
NOINLINE void PopMatrix(void)
{
  --top_matrix;
}
NOINLINE void Translate(float x, float y, float z)
{
  Matrix m;
  SetIdentity(&m);
  m.m[0][3] = x;
  m.m[1][3] = y;
  m.m[2][3] = z;
  Multiply(top_matrix, &m, top_matrix);
}
NOINLINE void Scale(float s)
{
  Matrix m;
  SetIdentity(&m);
  m.m[0][0] = m.m[1][1] = m.m[2][2] = s;
  Multiply(top_matrix, &m, top_matrix);
}

// --- The game ---

// Drawing uses these numbers as well as the game itself.
static u32 random_seed = 12345;
NOINLINE s32 Random(void)
{
  random_seed = random_seed * 1103515245 + 12345;
  return random_seed >> 16 & 0x7FFF;
}
// But what the test compares comes from this one.
static u32 game_seed = 54321;
NOINLINE s32 GameRandom(void)
{
  game_seed = game_seed * 1664525 + 1013904223;
  return game_seed >> 16 & 0x7FFF;
}

// (All in 1/256.)
typedef struct
{
  s32 x, y, z;
} Position;

typedef struct Object
{
  const struct ObjectType* type;
  Position position, speed;
  u32 color;
  s32 health;
  u32 timer;
  u32 is_hit;
  // Set by functions that draw.
  s32 screen_x, screen_y;
  u32 has_shadow;
  struct Object* next;
} Object;
typedef struct ObjectType
{
  void (*update)(Object*);
  void (*draw)(const Object*);
} ObjectType;

static Object objects[24];
static Object* first_object;
static Object* player;
static Position camera;
static u32 score;
static u32 frame;
static s32 target;
static u32 seen_targets;
static u32 num_visible;
static u32 clouds[16];

NOINLINE void MoveObject(Object* o)
{
  o->position.x += o->speed.x;
  o->position.y += o->speed.y;
  o->position.z += o->speed.z;
  o->speed.y -= 24;
  if (o->position.y < 0)
  {
    o->position.y = -o->position.y;
    o->speed.y = -o->speed.y * 7 / 8;
  }
  if (o->position.x < -0x8000 || o->position.x > 0x8000)
    o->speed.x = -o->speed.x;
  if (o->position.z < -0x8000 || o->position.z > 0x8000)
    o->speed.z = -o->speed.z;
}
NOINLINE u32 GetDistance(const Position* a, const Position* b)
{
  const s32 x = (a->x - b->x) >> 8, y = (a->y - b->y) >> 8, z = (a->z - b->z) >> 8;
  return x * x + y * y + z * z;
}
NOINLINE void HitOthers(Object* o)
{
  for (Object* other = first_object; other; other = other->next)
  {
    if (other == o || GetDistance(&o->position, &other->position) > 600)
      continue;
    const s32 speed = o->speed.x;
    o->speed.x = other->speed.x;
    other->speed.x = speed;
    other->is_hit = 1;
    score += 10;
  }
}
NOINLINE void UpdateBall(Object* o)
{
  o->is_hit = 0;
  MoveObject(o);
  HitOthers(o);
}
NOINLINE void UpdateBox(Object* o)
{
  if (++o->timer % 16 == 0)
  {
    o->speed.x = (GameRandom() & 0x1FF) - 0x100;
    o->speed.z = (GameRandom() & 0x1FF) - 0x100;
  }
  o->health -= o->is_hit;
  o->is_hit = 0;
  MoveObject(o);
}
NOINLINE void UpdateClouds(void)
{
  for (int i = 0; i < 16; ++i)
    clouds[i] = clouds[i] * 7 / 8 + Random();
}
NOINLINE void UpdateCamera(void)
{
  camera.x += (player->position.x - camera.x) / 8;
  camera.y += (player->position.y + 0x800 - camera.y) / 8;
  camera.z += (player->position.z + 0x4000 - camera.z) / 8;
}
// A part of the game that is loaded while it runs, in the place of another one.
static u32 loaded_code[8] __attribute__((aligned(32)));
NOINLINE u32 LoadAndRun(u32 value)
{
  loaded_code[0] = 0x38600000 | (value & 0x7FFF);  // li r3, value
  loaded_code[1] = 0x4E800020;                     // blr
  __asm__ volatile("dcbst 0,%0\n sync\n icbi 0,%0\n sync\n isync\n"
                   :
                   : "r"(loaded_code)
                   : "memory");
  return ((u32(*)(void))loaded_code)();
}

NOINLINE void UpdateGame(void)
{
  score += LoadAndRun(frame * 5) & 3;
  for (Object* o = first_object; o; o = o->next)
    o->type->update(o);
  UpdateClouds();
  UpdateCamera();
  // The object that was in the middle of the last picture.
  for (int i = 0; i < 4; ++i)
  {
    if (objects[i].screen_x / 64 == 0)
      target = i;
  }
  seen_targets = seen_targets * 5 + target;
}

// --- Drawing ---

static inline float ToFloat(s32 value)
{
  return value * (1.0f / 256);
}

// Most of the sky is always the same.
static u8 sky_list[0x400] __attribute__((aligned(32)));
static u32 sky_size;
static void CreateSky(void)
{
  u8* p = sky_list;
  *p++ = STRIP | TEXTURED;
  *p++ = 0;
  *p++ = 90;
  for (int i = 0; i < 90; ++i)
  {
    const s16 vertex[5] = {(i - 45) * 256, (i & 1) * 8192, -32000, i * 64, (i & 1) * 256};
    memcpy(p, vertex, sizeof vertex);
    p += sizeof vertex;
  }
  while ((p - sky_list) & 31)
    *p++ = 0;
  sky_size = p - sky_list;
}
NOINLINE void DrawSky(void)
{
  static float heights[40];  // only for this function
  PushMatrix();
  Scale(4.0f);
  LoadMatrix(top_matrix, 0);
  PopMatrix();
  SetBlend(0x4A);
  UseFormat(TEXTURED);
  CallDisplayList(sky_list, sky_size);
  for (int i = 0; i < 40; ++i)
    heights[i] = (i * i & 63) * 0.25f + (i ? heights[i - 1] * 0.5f : 0.0f);
  UseFormat(COLORED);
  Begin(STRIP, COLORED, 40);
  for (int i = 0; i < 40; ++i)
  {
    SendVector(i * 0.5f, heights[i], -100.0f);
    PIPE.u32 = 0x4080FF00 + i;
  }
}
NOINLINE void DrawSphere(const Matrix* m, u32 color, u32 rings)
{
  LoadMatrix(m, 0);
  UseFormat(COLORED);
  for (u32 ring = 0; ring < rings; ++ring)
  {
    Begin(STRIP, COLORED, 18);
    for (int i = 0; i < 18; ++i)
    {
      const float x = (i & 7) * 0.125f, y = (ring + (i & 1)) * 0.25f;
      const float light = x * m->m[0][0] + y * m->m[1][1] + 0.25f;
      SendVector(x, y, 1.0f - x * y);
      PIPE.u32 = color + ((u32)(light * 31.0f) << 8);
    }
  }
}
NOINLINE void DrawBall(const Object* o)
{
  PushMatrix();
  Translate(ToFloat(o->position.x), ToFloat(o->position.y), ToFloat(o->position.z));
  if (o->has_shadow)
    Scale(1.5f);
  DrawSphere(top_matrix, o->color, 3);
  PopMatrix();
}
NOINLINE void DrawBox(const Object* o)
{
  const int e = OSDisableInterrupts();
  PushMatrix();
  Translate(ToFloat(o->position.x), ToFloat(o->position.y), ToFloat(o->position.z));
  LoadMatrix(top_matrix, 3);
  PopMatrix();
  OSRestoreInterrupts(e);
  UseFormat(TEXTURED);
  Begin(QUADS, TEXTURED, 24);
  for (int i = 0; i < 24; ++i)
  {
    SendShorts((i & 1) << 8, (i >> 1 & 1) << 8, (i >> 2) << 6);
    PIPE.s16 = (i & 1) << 8;
    PIPE.s16 = (i & 2) << 7;
  }
}
// The object remembers that it has one, but only for the functions that draw it.
NOINLINE void DrawShadow(Object* o)
{
  o->has_shadow = o->position.y < 0x1000;
  if (!o->has_shadow)
    return;
  UseFormat(COLORED);
  Begin(TRIANGLES, COLORED, 24);
  for (int i = 0; i < 24; ++i)
  {
    SendVector(ToFloat(o->position.x) + (i % 3), 0.0f, ToFloat(o->position.z) + (i / 3));
    PIPE.u32 = 0x00000080;
  }
}
static const ObjectType ball_type = {UpdateBall, DrawBall};
static const ObjectType box_type = {UpdateBox, DrawBox};

NOINLINE void DrawObjects(void)
{
  for (Object* o = first_object; o; o = o->next)
    DrawShadow(o);
  for (Object* o = first_object; o; o = o->next)
    o->type->draw(o);
}

// The text cursor moves while a line is drawn.
static s32 cursor_x, cursor_y;
NOINLINE void SetCursor(s32 x, s32 y)
{
  cursor_x = x;
  cursor_y = y;
}
NOINLINE void DrawCharacter(char c)
{
  Begin(QUADS, TEXTURED, 4);
  for (int i = 0; i < 4; ++i)
  {
    SendShorts(cursor_x + (i & 1) * 16, cursor_y + (i >> 1) * 16, 0);
    PIPE.s16 = c * 16;
    PIPE.s16 = i;
  }
  cursor_x += 16;
}
NOINLINE void DrawText(const char* text)
{
  UseFormat(TEXTURED);
  for (; *text; ++text)
    DrawCharacter(*text);
}
NOINLINE void DrawNumbers(void)
{
  char text[16];
  SetCursor(16, 16);
  DrawText("SCORE");
  u32 value = score;
  for (int i = 0; i < 8; ++i, value /= 10)
    text[7 - i] = '0' + value % 10;
  text[8] = 0;
  DrawText(text);
  SetCursor(16, 400);
  DrawText("FRAME");
}

// The game makes a list of what it wants to have drawn, and starts over for each frame.
typedef struct
{
  const Object* object;
  s32 depth;
} QueueEntry;
static QueueEntry queue[64];
static u32 queue_size;
NOINLINE void StartQueue(void)
{
  queue_size = 0;
}
NOINLINE void AddToQueue(const Object* o)
{
  s32 depth = o->position.z - camera.z;
  u32 i = queue_size++;
  for (; i > 0 && queue[i - 1].depth > depth; --i)
    queue[i] = queue[i - 1];
  queue[i] = (QueueEntry){o, depth};
}
NOINLINE void DrawQueue(void)
{
  for (u32 i = 0; i < queue_size; ++i)
  {
    PushMatrix();
    Translate(ToFloat(queue[i].object->position.x), 0.0f, ToFloat(queue[i].depth));
    DrawSphere(top_matrix, 0x20202000 + i, 1);
    PopMatrix();
  }
}

NOINLINE void DrawParticles(void)
{
  SendBP(0x70000001);  // for the test: the numbers here aren't always the same
  UseFormat(COLORED);
  Begin(TRIANGLES, COLORED, 90);
  for (int i = 0; i < 90; ++i)
  {
    SendVector(ToFloat(Random()), ToFloat(Random()), i * 0.1f);
    PIPE.u32 = 0xFFFFFF00 | Random();
  }
  SendBP(0x70000000);
}

// The number on the screen runs after the real one, and that happens here.
static u32 shown_score;
NOINLINE void KeepScoreBar(void)
{
  shown_score += (score - shown_score + 7) / 8;
  UseFormat(COLORED);
  Begin(STRIP, COLORED, 32);
  for (int i = 0; i < 32; ++i)
  {
    SendVector(i, i & 1, ToFloat(shown_score));
    PIPE.u32 = 0xFF000000 | shown_score;
  }
}
// The game wants to know later where the object is on the screen.
NOINLINE void KeepMarker(Object* o)
{
  o->screen_x = (o->position.x - camera.x) / 16;
  o->screen_y = (o->position.y - camera.y) / 16;
  UseFormat(COLORED);
  Begin(QUADS, COLORED, 16);
  for (int i = 0; i < 16; ++i)
  {
    SendVector(o->screen_x + (i & 3), o->screen_y + (i >> 2), 0.0f);
    PIPE.u32 = 0xFFFF00FF;
  }
}
// The game counts how many there were.
NOINLINE u32 KeepVisible(const Object* o)
{
  if (GetDistance(&o->position, &camera) > 20000)
    return 0;
  UseFormat(TEXTURED);
  Begin(QUADS, TEXTURED, 16);
  for (int i = 0; i < 16; ++i)
  {
    SendShorts(o->position.x, o->position.y, o->position.z);
    PIPE.u32 = 0;
  }
  return 1;
}
// The GPU says when it's there.
NOINLINE void KeepSignal(void)
{
  UseFormat(COLORED);
  Begin(QUADS, COLORED, 32);
  for (int i = 0; i < 32; ++i)
  {
    SendVector(i, i & 1, 0.0f);
    PIPE.u32 = 0x12345678;
  }
  SendSignal(frame);
}
// This list isn't emptied by anyone else.
static u32 messages[64];
static u32 num_messages;
NOINLINE void KeepMessages(void)
{
  UseFormat(COLORED);
  for (; num_messages != 0; --num_messages)
  {
    Begin(QUADS, COLORED, 8);
    for (int i = 0; i < 8; ++i)
    {
      SendVector(i, i & 1, messages[num_messages - 1]);
      PIPE.u32 = 0xABCDEF00;
    }
  }
}
// This one doesn't say what its vertices look like: it needs the function before it.
NOINLINE void KeepFormat(void)
{
  UseFormat(COLORED);
  Begin(QUADS, COLORED, 24);
  for (int i = 0; i < 24; ++i)
  {
    SendVector(i, i & 1, 1.0f);
    PIPE.u32 = 0x00FF00FF;
  }
}
NOINLINE void KeepAfterFormat(void)
{
  Begin(STRIP, COLORED, 24);
  for (int i = 0; i < 24; ++i)
  {
    SendVector(i, i & 1, 2.0f);
    PIPE.u32 = 0x0000FFFF;
  }
  num_visible += frame;
}

NOINLINE void KeepScene(void)
{
  DrawSky();
  DrawObjects();
  for (int i = 0; i < 4; ++i)
    KeepMarker(&objects[i]);
  for (int i = 4; i < 16; ++i)
    num_visible += KeepVisible(&objects[i]);
  DrawQueue();
  DrawParticles();
  KeepMessages();
  KeepSignal();
  KeepScoreBar();
  KeepFormat();
  KeepAfterFormat();
  DrawNumbers();
}

// --- Sound ---

static Thread sound_thread;
static u8 sound_stack[0x4000] __attribute__((aligned(32)));
static float samples[128];
static u32 num_mixed;
static u32 MakeSound(void* argument)
{
  for (;;)
  {
    SleepThread(&retrace);
    float x = 0.5f;
    for (int i = 0; i < 128; ++i)
    {
      x = x * 0.75f + samples[i] * 0.25f + 0.125f;
      samples[i] = x;
    }
    ++num_mixed;
  }
  return 0;
}

static BOOL OnInterrupt(void)
{
  if (interrupts % 4 == 0)
    WakeupThread(&retrace);
  return 0;
}

// --- Start ---

static void CreateObjects(void)
{
  for (int i = 23; i >= 0; --i)
  {
    Object* o = &objects[i];
    o->type = i % 3 ? &ball_type : &box_type;
    o->position = (Position){GameRandom() - 0x4000, GameRandom() & 0x1FFF, GameRandom() - 0x4000};
    o->speed = (Position){(GameRandom() & 0x3FF) - 0x200, 0, (GameRandom() & 0x3FF) - 0x200};
    o->color = GameRandom() << 8;
    o->health = 100;
    o->next = first_object;
    first_object = o;
  }
  player = first_object;
}

static u32 checksum;
static void AddToChecksum(u32 value)
{
  checksum = (checksum ^ value) * 0x01000193;
}
NOINLINE void CheckGame(void)
{
  for (Object* o = first_object; o; o = o->next)
  {
    AddToChecksum(o->position.x);
    AddToChecksum(o->position.y);
    AddToChecksum(o->position.z);
    AddToChecksum(o->health);
    AddToChecksum(o->screen_x);
  }
  AddToChecksum(score);
  AddToChecksum(shown_score);
  AddToChecksum(num_visible);
  AddToChecksum(seen_targets);
  AddToChecksum(num_messages);
}

static Thread main_thread;

int main(void)
{
  StartThreads(&main_thread, (u32*)0x81700000, (u32*)0x816F0000);
  CreateThread(&sound_thread, MakeSound, 0, sound_stack + sizeof sound_stack, sizeof sound_stack,
               8);
  ResumeThread(&sound_thread);
#ifndef NO_STATE_POINTER
  state = &graphics_state;
#endif
  CreateObjects();
  CreateSky();
  SetIdentity(matrix_stack);

  for (frame = 0; frame < FRAMES; ++frame)
  {
    UpdateGame();
    StartQueue();
    for (Object* o = first_object; o; o = o->next)
      AddToQueue(o);
    if (frame % 3 == 0)
    {
      messages[num_messages++] = score;
      messages[num_messages++] = frame;
    }
    SetColor(0, frame * 0x01010101);
    KeepScene();
    ShowPicture(0x01000000 + (frame & 1) * 0x100000, 1);
    SleepThread(&retrace);
    CheckGame();
  }

  OSDisableInterrupts();
  printf("score %u, %u visible, %u targets, checksum %08x\n", score, num_visible, seen_targets,
         checksum);
  return 0;
}
