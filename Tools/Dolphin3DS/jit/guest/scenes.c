// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Another small game for the test of what can be left out while a frame isn't shown. In frames.c,
// all frames are alike. This one has scenes with different objects, whose functions are only called
// through pointers, and some of their code is loaded into the place of another scene's. So
// something that was right in one scene may be wrong in the next one:
//
// - Most objects only draw, but one of them does something that the game needs.
// - So does the loaded code, but only in the second scene.
// - A function draws a text for the menu. In the second scene, the game calls it as well, and uses
//   its result.
//
// Functions called Draw... and Keep... are like those in frames.c. What the others are changes with
// the scenes.
#include "threads.inc"

#include "graphics.inc"

enum
{
  NUM_SCENES = 3,
  FRAMES = 100  // of each scene
};

typedef struct Object
{
  s32 x;
  // What the loaded code of the second scene writes to.
  s32* result;
  s32 speed;
  u32 color;
  void (*update)(struct Object*);
  void (*draw)(struct Object*);
} Object;

static Object objects[20];
static u32 num_objects;
static u32 scene;
static u32 frame;
static s32 alarm_position, loaded_result;
static s32 last_alarm, last_loaded_result;
static u32 text_ends;

// --- Loaded code ---

// It draws 40 points and doesn't say what they look like. The code doesn't care where it is.
#define POINTS(color)                                                                              \
  "  lis 4,0xCC01\n"                                                                               \
  "  li 5,0xB8\n"                                                                                  \
  "  stb 5,-0x8000(4)\n"                                                                           \
  "  li 5,40\n"                                                                                    \
  "  sth 5,-0x8000(4)\n"                                                                           \
  "  mtctr 5\n"                                                                                    \
  "  lwz 5,0(3)\n"                                                                                 \
  "1:\n"                                                                                           \
  "  stw 5,-0x8000(4)\n"                                                                           \
  "  stw 5,-0x8000(4)\n"                                                                           \
  "  addi 5,5,3\n"                                                                                 \
  "  stw 5,-0x8000(4)\n"                                                                           \
  "  li 6," #color "\n"                                                                            \
  "  stw 6,-0x8000(4)\n"                                                                           \
  "  bdnz 1b\n"
extern u32 only_points[], points_and_result[], end_of_code[];
__asm__(".text\n"
        ".balign 32\n"
        "only_points:\n"  //
        POINTS(1)         //
        "  blr\n"
        ".balign 32\n"
        "points_and_result:\n"  //
        POINTS(2)               //
        "  lwz 5,0(3)\n"
        "  lwz 6,4(3)\n"
        "  stw 5,0(6)\n"
        "  blr\n"
        ".balign 32\n"
        "end_of_code:\n");

static u32 loaded_code[32] __attribute__((aligned(32)));
NOINLINE void LoadCode(const u32* start, const u32* end)
{
  for (u32 i = 0; start + i < end; ++i)
    loaded_code[i] = start[i];
  for (u32 i = 0; i < 32; i += 8)
    __asm__ volatile("dcbst 0,%0\n sync\n icbi 0,%0\n" : : "r"(&loaded_code[i]) : "memory");
  __asm__ volatile("sync\n isync\n");
}

// --- Objects ---

NOINLINE void Move(Object* o)
{
  o->x += o->speed;
  if (o->x < -1000 || o->x > 1000)
    o->speed = -o->speed;
}
NOINLINE void Jump(Object* o)
{
  o->x = o->x * 3 / 4 + (frame & 7) * o->speed;
}

static inline void SendCorners(const Object* o, u32 count, float size)
{
  UseFormat(COLORED);
  Begin(QUADS, COLORED, count);
  for (u32 i = 0; i < count; ++i)
  {
    SendVector(o->x + (i & 3) * size, (i >> 2) * size, size);
    PIPE.u32 = o->color + i;
  }
}
NOINLINE void DrawBox(Object* o)
{
  SendCorners(o, 48, 2.0f);
}
NOINLINE void DrawTree(Object* o)
{
  SendCorners(o, 32, 4.0f);
  SendCorners(o, 16, 5.0f);
}
NOINLINE void DrawRing(Object* o)
{
  SendCorners(o, 64, 1.0f);
}
// The game looks at this in every frame.
NOINLINE void KeepAlarm(Object* o)
{
  SendCorners(o, 16, 8.0f);
  alarm_position = o->x;
}

NOINLINE void UpdateObjects(void)
{
  for (u32 i = 0; i < num_objects; ++i)
    objects[i].update(&objects[i]);
  last_alarm = alarm_position * 3;
  last_loaded_result = loaded_result * 5;
}
NOINLINE void ShowObjects(void)
{
  UseFormat(COLORED);
  SendFormats();
  for (u32 i = 0; i < num_objects; ++i)
    objects[i].draw(&objects[i]);
}

// --- Texts ---

// Returns where the next one may begin.
NOINLINE s32 ShowText(const char* text, s32 x)
{
  UseFormat(TEXTURED);
  for (; *text; ++text, x += 16)
  {
    Begin(QUADS, TEXTURED, 4);
    for (int i = 0; i < 4; ++i)
    {
      SendShorts(x + (i & 1) * 16, (i >> 1) * 16, 0);
      PIPE.s16 = *text * 16;
      PIPE.s16 = i;
    }
  }
  return x;
}
NOINLINE void DrawMenu(void)
{
  s32 x = ShowText("POINTS ", 10);
  x = ShowText("AND LIVES ", x);
  ShowText("AND A LONGER TEXT", x);
}
NOINLINE void KeepTitle(void)
{
  text_ends = text_ends * 3 + ShowText("TITLE", frame & 0xFF);
}

// --- Scenes ---

static void AddObjects(u32 count, void (*update)(Object*), void (*draw)(Object*))
{
  for (; count != 0; --count)
  {
    const u32 i = num_objects++;
    objects[i] = (Object){.x = i * 37 - 300,
                          .result = &loaded_result,
                          .speed = i * 3 % 16 + 1,
                          .color = i * 0x01020400,
                          .update = update,
                          .draw = draw};
  }
}
static u32 results;
NOINLINE void StartScene(void)
{
  // Skipping some frames at the start of a scene has no influence on these.
  results = results * 31 + last_alarm;
  results = results * 31 + last_loaded_result;
  alarm_position = loaded_result = 0;

  num_objects = 0;
  void (*const draw_loaded)(Object*) = (void (*)(Object*))loaded_code;
  if (scene == 1)
  {
    LoadCode(points_and_result, end_of_code);
    AddObjects(6, Move, DrawRing);
    AddObjects(1, Move, KeepAlarm);
    AddObjects(6, Jump, DrawRing);
    AddObjects(2, Move, draw_loaded);
  }
  else
  {
    LoadCode(only_points, points_and_result);
    AddObjects(8, Move, DrawBox);
    AddObjects(4, Jump, DrawTree);
    AddObjects(4, Move, draw_loaded);
  }
}

// --- Sound ---

static Thread sound_thread;
static u8 sound_stack[0x4000] __attribute__((aligned(32)));
static u32 samples[2];
NOINLINE void MixVoice(u32 value)
{
  samples[0] += value;
}
NOINLINE void MixEcho(u32 value)
{
  samples[1] = samples[1] / 2 + value;
}
// This calls functions through pointers while the other thread draws.
static void (*const mixers[2])(u32) = {MixVoice, MixEcho};
static u32 MakeSound(void* argument)
{
  for (;;)
  {
    SleepThread(&retrace);
    for (u32 i = 0; i < 8; ++i)
      mixers[i & 1](i);
  }
  return 0;
}

// Some libraries for sound switch interrupts on again while they handle one, and call functions
// through pointers. That often happens in the middle of a function that draws, but it doesn't have
// to do with it. This begins so late that nothing about it is known.
static u32 num_streamed;
NOINLINE void StreamSound(void)
{
  ++num_streamed;
}
static void (*volatile stream_sound)(void) = StreamSound;

static BOOL OnInterrupt(void)
{
  if (interrupts % 4 == 0)
    WakeupThread(&retrace);
  if (scene == NUM_SCENES - 1 && frame > FRAMES / 2)
  {
    OSEnableInterrupts();
    stream_sound();
    OSDisableInterrupts();
  }
  return 0;
}

// --- Start ---

static u32 checksum;
NOINLINE void CheckGame(void)
{
  for (u32 i = 0; i < num_objects; ++i)
    checksum = (checksum ^ objects[i].x) * 0x01000193;
  checksum = (checksum ^ text_ends) * 0x01000193;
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

  for (scene = 0; scene < NUM_SCENES; ++scene)
  {
    StartScene();
    for (frame = 0; frame < FRAMES; ++frame)
    {
      UpdateObjects();
      SendBP(0x71000000 | scene);  // for the test
      SetColor(0, frame * 0x01010101);
      ShowObjects();
      DrawMenu();
      if (scene == 1)
        KeepTitle();
      ShowPicture(0x01000000 + (frame & 1) * 0x100000, 1);
      SleepThread(&retrace);
      CheckGame();
    }
  }
  StartScene();

  OSDisableInterrupts();
  printf("results %08x, checksum %08x\n", results, checksum);
  return 0;
}
