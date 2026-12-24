// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A third small game for the test of what can be left out while a frame isn't shown. Many games
// draw a picture first, and prepare the next one after that. So what a function does isn't always
// for the frame that it's called in. And what draws a picture can't run if something is missing
// that should have been prepared for it.
//
// The names of the functions say what the test expects, like in frames.c:
//   Draw...         it draws the picture of this frame
//   PrepareThis...  it prepares something for that
//   PrepareNext...  it prepares something for the picture of the next frame
//   PrepareBoth...  it does so for both
//   Keep...         the game needs it, or it's for a later picture
//   Guarded...      it goes through something that others have prepared, so it mustn't run while
//                   that's missing. In the second scene, the game itself begins to call it.
#include "threads.inc"

#include "graphics.inc"

enum
{
  NUM_SCENES = 3,
  FRAMES = 100,  // of each scene
  NO_ADDRESS = 0x97654320,
  NUM_MODELS = 24,
  NUM_POINTS = 45
};

typedef struct Model
{
  Matrix matrix;  // where it is in the picture that's drawn next
  s32 x, y, speed;
  u32 color;
  // The last frame in which the game has found it in the list.
  u32 last_seen;
} Model;

static u32 scene;
static u32 frame;
static Model models[NUM_MODELS];
static u32 camera_x;

// --- The game itself ---

// The library of Metrowerks' compiler doesn't always begin with the same element when it sorts
// something. This decides which one it is, from -4 to 4. In games, r13 is for such variables. Here,
// nothing else uses it.
extern s32 NextPivot(void);
static s32 pivot_counter;
__asm__(".text\n"
        ".globl NextPivot\n"
        ".type NextPivot,@function\n"
        "NextPivot:\n"
        "  lwz 3,0(13)\n"
        "  addi 4,3,1\n"
        "  cmpwi 4,5\n"
        "  stw 4,0(13)\n"
        "  bltlr\n"
        "  li 4,-4\n"
        "  stw 4,0(13)\n"
        "  blr\n");

// The game uses this as well as what prepares the next picture.
NOINLINE void Sort(u32* values, s32 count)
{
  while (count > 1)
  {
    const u32 pivot = values[(count / 2 + 4 + NextPivot()) % count];
    s32 i = 0, j = count - 1;
    while (i <= j)
    {
      while (values[i] < pivot)
        ++i;
      while (values[j] > pivot)
        --j;
      if (i > j)
        break;
      const u32 value = values[i];
      values[i++] = values[j];
      values[j--] = value;
    }
    Sort(values, j + 1);
    values += i;
    count -= i;
  }
}

static u32 scores[16];
NOINLINE void KeepScores(void)
{
  for (u32 i = 0; i < 16; ++i)
    scores[i] = scores[i] * 7 / 8 + (models[i].x & 0xFFF) * 16 + i;
  Sort(scores, 16);
}

// Nintendo's library works in the locked cache and has the result copied to memory. That's only
// possible with whole lines, so the last one may end with something that others have left there.
#define LOCKED_CACHE ((float*)0xE0000000)
static inline void CopyFromLockedCache(void* to, const void* from, u32 num_lines)
{
  __asm__ volatile("mtspr 922,%0\n mtspr 923,%1\n sync\n"
                   :
                   : "r"(((u32)to & 0x3FFFFFE0) | num_lines >> 2),
                     "r"((u32)from | (num_lines & 3) << 2 | 2)
                   : "memory");
}
static float heights[(NUM_POINTS + 7) & ~7] __attribute__((aligned(32)));
NOINLINE void KeepHeights(void)
{
  for (u32 i = 0; i < NUM_POINTS; ++i)
    LOCKED_CACHE[i] = heights[i] * 0.75f + (models[i % NUM_MODELS].y & 0xFF);
  CopyFromLockedCache(heights, LOCKED_CACHE, sizeof heights / 32);
}

// Where the player's hand is, for the game and for the next picture.
static Matrix hand;
static s32 hand_x;
NOINLINE void KeepHand(void)
{
  Matrix arm;
  SetIdentity(&arm);
  arm.m[0][3] = models[0].x;
  arm.m[1][3] = models[0].y;
  SetIdentity(&hand);
  hand.m[0][3] = frame & 15;
  Multiply(&arm, &hand, &hand);
}

// --- Lists ---

// The models in the next picture, those that are far away first. There's a new list for each
// picture, and nobody can use the old one after that.
typedef struct Node
{
  struct Node* next;
  Model* model;
  u32 distance;
} Node;
static Node nodes[2][NUM_MODELS];
static Node* visible;

NOINLINE void ListVisible(void)
{
  Node* node = nodes[frame & 1];
  visible = 0;
  for (u32 i = 0; i < NUM_MODELS; ++i)
  {
    const u32 distance = (models[i].x + models[i].y) & 0x7FF;
    if (distance < 0x200)
      continue;
    node->model = &models[i];
    node->distance = distance;
    Node** place = &visible;
    while (*place && (*place)->distance > distance)
      place = &(*place)->next;
    node->next = *place;
    *place = node++;
  }
}
// With an old list, this ends up at NO_ADDRESS.
NOINLINE void GuardedForEach(void (*function)(Model*))
{
  for (Node* node = visible; node; node = node->next)
    function(node->model);
}
static void WipeOldList(void)
{
  u32* const words = (u32*)nodes[~frame & 1];
  for (u32 i = 0; i < sizeof nodes[0] / 4; ++i)
    words[i] = NO_ADDRESS;
}

NOINLINE void MarkAsSeen(Model* model)
{
  model->last_seen = scene * FRAMES + frame;
}

NOINLINE void UpdateGame(void)
{
  hand_x = hand_x * 3 / 4 + (s32)hand.m[0][3];
  for (u32 i = 0; i < NUM_MODELS; ++i)
  {
    Model* const m = &models[i];
    m->x += m->speed;
    m->y += (i & 7) + 1;
    if (m->x < -2000 || m->x > 2000)
      m->speed = -m->speed;
  }
  camera_x += 3;
  KeepHand();
  KeepScores();
  KeepHeights();
  // (In the first scene, this is only for drawing.)
  if (scene == 1)
    GuardedForEach(MarkAsSeen);
  WipeOldList();
}

// --- For this picture ---

static float sky[16];
static float waves[16];
NOINLINE void PrepareThisSky(void)
{
  for (u32 i = 0; i < 16; ++i)
    sky[i] = waves[i] * 0.5f + (camera_x + i * 8 & 0xFF);
}
NOINLINE void DrawSky(void)
{
  UseFormat(COLORED);
  Begin(STRIP, COLORED, 16);
  for (u32 i = 0; i < 16; ++i)
  {
    SendVector(i, sky[i], -100.0f);
    PIPE.u32 = 0x4080FF00 + i;
  }
}

// These are for the sky of the next picture, too.
NOINLINE void PrepareBothWaves(void)
{
  for (u32 i = 0; i < 16; ++i)
    waves[i] = (frame * (i + 3) & 0x3F) * 0.25f + (i ? waves[i - 1] * 0.5f : 0.0f);
}
static Matrix camera;
NOINLINE void PrepareBothCamera(void)
{
  Matrix turned;
  SetIdentity(&camera);
  SetIdentity(&turned);
  camera.m[0][3] = -(float)camera_x;
  turned.m[0][1] = (frame & 31) * 0.03125f;
  turned.m[1][0] = -turned.m[0][1];
  Multiply(&turned, &camera, &camera);
}
NOINLINE void DrawWater(void)
{
  LoadMatrix(&camera, 0);
  Begin(STRIP, COLORED, 32);
  for (u32 i = 0; i < 32; ++i)
  {
    SendVector(i, waves[i / 2], i & 1);
    PIPE.u32 = 0x0000FF80;
  }
}

// It works in the locked cache as well.
NOINLINE void DrawPoints(void)
{
  float* const points = LOCKED_CACHE;
  for (u32 i = 0; i < NUM_POINTS + 3; ++i)
    points[i] = i * 0.25f + (frame & 7);
  Begin(STRIP, COLORED, NUM_POINTS + 3);
  for (u32 i = 0; i < NUM_POINTS + 3; ++i)
  {
    SendVector(points[i], i, 0.0f);
    PIPE.u32 = 0xFFFFFFFF;
  }
}

// --- For the next picture ---

NOINLINE void PrepareNextMatrices(void)
{
  for (u32 i = 0; i < NUM_MODELS; ++i)
  {
    Matrix m;
    SetIdentity(&m);
    m.m[0][3] = models[i].x;
    m.m[1][3] = models[i].y;
    Multiply(&camera, &m, &models[i].matrix);
  }
}
NOINLINE void DrawModel(Model* model)
{
  LoadMatrix(&model->matrix, 0);
  Begin(QUADS, COLORED, 24);
  for (u32 i = 0; i < 24; ++i)
  {
    SendVector(i & 3, i >> 2, 1.0f);
    PIPE.u32 = model->color + i;
  }
}
NOINLINE void DrawModels(void)
{
  GuardedForEach(DrawModel);
}

static u32 order[NUM_MODELS];
NOINLINE void PrepareNextOrder(void)
{
  for (u32 i = 0; i < NUM_MODELS; ++i)
    order[i] = ((models[i].x ^ models[i].y) & 0xFFFF) << 8 | i;
  Sort(order, NUM_MODELS);
}
NOINLINE void DrawInOrder(void)
{
  Begin(TRIANGLES, COLORED, NUM_MODELS * 3);
  for (u32 i = 0; i < NUM_MODELS * 3; ++i)
  {
    const u32 model = order[i / 3] & 0xFF;
    SendVector(model, i % 3, 2.0f);
    PIPE.u32 = models[model].color;
  }
}

// Commands for the GPU. While it may still need the last ones, the next ones go to the other
// buffer.
static u32 commands[2][5 * 32];
static u32 num_commands[2];
static u32 current_buffer;
NOINLINE void PrepareNextCommands(void)
{
  current_buffer ^= 1;
  u32* to = commands[current_buffer];
  for (u32 i = 0; i < 32; ++i)
  {
    const float x = i * 0.5f + (frame & 63);
    *(float*)to++ = x;
    *(float*)to++ = x * 0.25f;
    *(float*)to++ = i;
    *to++ = 0x10203040 * (i & 7);
  }
  num_commands[current_buffer] = to - commands[current_buffer];
}
NOINLINE void DrawCommands(void)
{
  Begin(QUADS, COLORED, 32);
  for (u32 i = 0; i < num_commands[current_buffer]; ++i)
    PIPE.u32 = commands[current_buffer][i];
}

// This doesn't draw anything on its own.
static u32 colors[4];
NOINLINE void PrepareNextSettings(void)
{
  for (u32 i = 0; i < 4; ++i)
  {
    u32 color = 0;
    for (u32 j = 0; j < 16; ++j)
      color = (color << 8 | color >> 24) + (models[j].x * i + frame * 3 & 0x3F);
    colors[i] = color;
  }
}
NOINLINE void DrawSettings(void)
{
  for (u32 i = 1; i < 4; ++i)
    SetColor(i, colors[i]);
}

// --- What isn't only for the next picture ---

// In two steps, so nobody sees what the first one does before the picture after the next one.
static float first_step[32];
static float second_step[32];
NOINLINE void PrepareNextSecondStep(void)
{
  for (u32 i = 0; i < 32; ++i)
    second_step[i] = first_step[i] * 0.5f + first_step[31 - i];
}
NOINLINE void KeepFirstStep(void)
{
  for (u32 i = 0; i < 32; ++i)
    first_step[i] = (models[i % NUM_MODELS].x & 0xFF) + (frame & 3);
}
NOINLINE void DrawSteps(void)
{
  Begin(STRIP, COLORED, 32);
  for (u32 i = 0; i < 32; ++i)
  {
    SendVector(i, second_step[i], 3.0f);
    PIPE.u32 = 0x808080FF;
  }
}

// Where the hand was in the last frames.
static float trail[8][3];
static u32 trail_index;
NOINLINE void KeepTrail(void)
{
  for (u32 i = 0; i < 3; ++i)
    trail[trail_index][i] = hand.m[i][3];
  trail_index = (trail_index + 1) % 8;
}
NOINLINE void DrawTrail(void)
{
  Begin(STRIP, COLORED, 8);
  for (u32 i = 0; i < 8; ++i)
  {
    // (Not with SendVector(): where all three numbers are loaded first, Clang 18 only sends the
    // last.)
    const float* const position = trail[(trail_index + i) % 8];
    for (u32 j = 0; j < 3; ++j)
      PIPE.f32 = position[j];
    PIPE.u32 = 0xFF000000 | i;
  }
}

// It doesn't move in every frame.
static float flag[32];
NOINLINE void KeepFlag(void)
{
  for (u32 i = 0; i < 32; ++i)
    flag[i] = (frame + i * i & 31) * 0.125f;
}
NOINLINE void DrawFlag(void)
{
  Begin(STRIP, COLORED, 32);
  for (u32 i = 0; i < 32; ++i)
  {
    SendVector(i, flag[i], 4.0f);
    PIPE.u32 = 0x00FF00FF;
  }
}

// --- Scenes ---

NOINLINE void PreparePicture(void)
{
  PrepareNextMatrices();
  ListVisible();
  PrepareNextOrder();
  PrepareNextCommands();
  PrepareNextSettings();
  PrepareNextSecondStep();
  KeepFirstStep();
  KeepTrail();
  if (frame % 3 == 0)
    KeepFlag();
}
NOINLINE void DrawPicture(void)
{
  DrawSettings();
  LoadMatrix(&hand, 0);
  DrawSky();
  DrawPoints();
  DrawModels();
  DrawInOrder();
  DrawCommands();
  DrawSteps();
  DrawTrail();
  DrawFlag();
}

static u32 models_seen;
static void CreateModels(void)
{
  for (u32 i = 0; i < NUM_MODELS; ++i)
  {
    // When the game begins to look for something that wasn't for it before, this may be missing in
    // a frame. But that was long ago.
    models_seen = models_seen * 3 + (models[i].last_seen + 20 >= scene * FRAMES + frame);
    models[i].x = i * 173 % 4000 - 2000;
    models[i].y = i * 97 + scene * 50;
    models[i].speed = i * 5 % 32 - 16;
    models[i].color = i * 0x01020400 + scene;
  }
}

// The game loads something in the middle of a frame. If something is missing that was prepared
// before that, it's still missing after it.
NOINLINE void Load(u32 retraces)
{
  for (; retraces != 0; --retraces)
    SleepThread(&retrace);
  CreateModels();
}

// --- Interrupts ---

static Thread sound_thread;
static u8 sound_stack[0x4000] __attribute__((aligned(32)));
static u32 sound;
static u32 MakeSound(void* argument)
{
  for (;;)
  {
    SleepThread(&retrace);
    for (u32 i = 0; i < 200; ++i)
      sound = sound * 5 + i;
  }
  return 0;
}

static BOOL OnInterrupt(void)
{
  // Nintendo's handlers use a new context while they call others. Not all of it is set, so the
  // operating system also gets something that was on the stack before.
  Context* const old = (Context*)LOW(VIRTUAL_CONTEXT, u32);
  Context context;
  __asm__("" : "=m"(context));
  ClearContext(&context);
  SetCurrentContext(&context);
  if (interrupts % 4 == 0)
    WakeupThread(&retrace);
  ClearContext(&context);
  SetCurrentContext(old);
  return 0;
}

// --- Start ---

static u32 checksum;
static void AddToChecksum(u32 value)
{
  checksum = (checksum ^ value) * 0x01000193;
}
NOINLINE void CheckGame(void)
{
  for (u32 i = 0; i < NUM_MODELS; ++i)
    AddToChecksum(models[i].x ^ models[i].y << 16);
  for (u32 i = 0; i < 16; ++i)
    AddToChecksum(scores[i]);
  for (u32 i = 0; i < NUM_POINTS; ++i)
    AddToChecksum((s32)heights[i]);
  AddToChecksum(hand_x);
}

static Thread main_thread;

int main(void)
{
  StartThreads(&main_thread, (u32*)0x81700000, (u32*)0x816F0000);
  CreateThread(&sound_thread, MakeSound, 0, sound_stack + sizeof sound_stack, sizeof sound_stack,
               8);
  ResumeThread(&sound_thread);
  __asm__ volatile("mr 13,%0" : : "r"(&pivot_counter));
#ifndef NO_STATE_POINTER
  state = &graphics_state;
#endif

  CreateModels();
  PrepareBothWaves();
  PrepareBothCamera();
  PreparePicture();
  for (scene = 0; scene < NUM_SCENES; ++scene)
  {
    for (frame = 0; frame < FRAMES; ++frame)
    {
      SendBP(0x71000000 | scene);  // for the test
      SetColor(0, frame * 0x01010101);
      if (scene == 2 && frame >= 40 && frame < 44)
        Load(frame < 42 ? 12 : 130);
      PrepareThisSky();
      DrawPicture();
      UpdateGame();
      PrepareBothWaves();
      PrepareBothCamera();
      DrawWater();
      PreparePicture();
      ShowPicture(0x01000000 + (frame & 1) * 0x100000, 1);
      SleepThread(&retrace);
      CheckGame();
    }
    CreateModels();
  }

  OSDisableInterrupts();
  printf("models %08x, checksum %08x\n", models_seen, checksum);
  return 0;
}
