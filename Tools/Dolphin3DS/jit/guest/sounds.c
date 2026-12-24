// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Plays made-up sounds the way the libraries that games link with do it: a thread that interrupts
// wake up reads sequences of notes, another one starts and stops them. Both take sounds, tracks and
// channels from free lists and give them back. Objects are made in place, have virtual functions
// and are in lists that they can leave from the middle. Every object knows whether somebody has it,
// so that one that's given back twice, or given to two, is noticed at once.
#include "threads.inc"

// --- Lists ---

// The first word of a free object leads to the next one, in place of the function table.
typedef struct Pool
{
  struct Pool* next;
} Pool;

__attribute__((noinline)) u32 CreatePool(Pool* pool, void* buffer, u32 size, u32 object_size)
{
  int e = OSDisableInterrupts();
  u32 address = ((u32)buffer + 3) & ~3;
  object_size = (object_size + 3) & ~3;
  const u32 count = (size - (address - (u32)buffer)) / object_size;
  for (u32 i = 0; i < count; ++i)
  {
    Pool* const object = (Pool*)address;
    object->next = pool->next;
    pool->next = object;
    address += object_size;
  }
  OSRestoreInterrupts(e);
  return count;
}

// Ends with a failure if the list leads in a circle.
__attribute__((noinline)) int CountFree(const Pool* pool)
{
  int e = OSDisableInterrupts();
  int count = 0;
  for (const Pool* object = pool->next; object; object = object->next)
  {
    if (++count > 1000)
    {
      Fail(1, (u32)pool, (u32)object, (u32)object->next);
      break;
    }
  }
  OSRestoreInterrupts(e);
  return count;
}

__attribute__((noinline)) void* Take(Pool* pool)
{
  int e = OSDisableInterrupts();
  Pool* const object = pool->next;
  if (object)
    pool->next = object->next;
  OSRestoreInterrupts(e);
  return object;
}

__attribute__((noinline)) void Give(Pool* pool, void* pointer)
{
  int e = OSDisableInterrupts();
  Pool* const object = pointer;
  object->next = pool->next;
  pool->next = object;
  OSRestoreInterrupts(e);
}

typedef struct Link
{
  struct Link *next, *prev;
} Link;
typedef struct
{
  u32 size;
  Link end;
} List;

static void InitList(List* list)
{
  list->size = 0;
  list->end.next = list->end.prev = &list->end;
}
__attribute__((noinline)) void Insert(List* list, Link* before, Link* link)
{
  Link* const prev = before->prev;
  link->next = before;
  link->prev = prev;
  before->prev = link;
  prev->next = link;
  ++list->size;
}
__attribute__((noinline)) void Erase(List* list, Link* link)
{
  Link *const next = link->next, *const prev = link->prev;
  if (!next || !prev)
    Fail(2, (u32)list, (u32)link, (u32)next);
  next->prev = prev;
  prev->next = next;
  --list->size;
  link->next = link->prev = 0;
}
#define FROM_LINK(type, link, member) ((type*)((u8*)(link) - __builtin_offsetof(type, member)))

// --- Channels, tracks, players and sounds ---

enum
{
  IS_FREE = 0x46524545,
  IS_USED = 0x55534544
};
enum
{
  TRACKS_PER_PLAYER = 16,
  VARIABLES = 16
};

struct Track;
struct Player;
typedef struct Channel
{
  struct Channel* pool_link;
  u32 owner;
  Link link;
  void (*callback)(struct Channel*, struct Track*);
  struct Track* track;
  struct Channel* next;  // of the same track
  s32 length;
  float volume, pitch, envelope, decay;
  u8 key, velocity, is_released, priority;
} Channel;

typedef struct
{
  u32 padding[2];
  void (*destroy)(struct Track*, int);
  int (*parse)(struct Track*, BOOL);
} TrackTable;
typedef struct Track
{
  const TrackTable* table;
  u32 owner;
  u8 number;
  BOOL is_open;
  const u8 *start, *position;
  const u8* calls[3];
  u8 loops[3];
  u8 depth;
  BOOL condition, waits_for_notes, is_muted;
  s32 wait;
  u8 volume, pan, transpose, bend;
  float gain, sweep;
  s16 variables[VARIABLES];
  struct Player* player;
  Channel* channels;
} Track;

typedef struct Allocator
{
  const struct AllocatorTable* table;
  void* parser;
  Pool pool;
} Allocator;
typedef struct AllocatorTable
{
  u32 padding[2];
  void (*destroy)(Allocator*, int);
  Track* (*take)(Allocator*, struct Player*);
  void (*give)(Allocator*, Track*);
  int (*count)(Allocator*);
} AllocatorTable;

typedef struct Player
{
  Link on_dispose;
  Link on_update;
  u8 is_active, is_started, is_paused, is_finished, is_prepared;
  float tempo_ratio, ticks_left, volume;
  s32 tempo, voices, tick;
  Allocator* allocator;
  s16 variables[VARIABLES];
  Track* tracks[TRACKS_PER_PLAYER];
} Player;

typedef struct Sound Sound;
typedef struct
{
  u32 padding[2];
  void (*destroy)(Sound*, int);
  void (*shut_down)(Sound*);
  void (*update)(Sound*);
  Player* (*get_player)(Sound*);
} SoundTable;
struct Sound
{
  const SoundTable* table;
  u32 owner;
  Link link;
  struct Handle* handle;
  u32 id, priority;
  float fade, fade_target, fade_speed;
  s32 age, longest;
  Player player;
};
typedef struct Handle
{
  Sound* sound;
} Handle;

typedef struct SoundThread
{
  u32 pad[40];
  MessageQueue queue;
  void* messages[8];
  List updates;
  List disposals;
  Mutex mutex;
  u32 frames;
} SoundThread;

static SoundThread* sound_thread;
static Pool sound_pool, channel_pool;
static List channel_list;  // by priority
static List sound_list;
static Allocator allocator;
static s16 global_variables[VARIABLES];
static volatile u32 mixed;
static volatile u32 progress;  // of the main thread
static u32 finished, refused, stopped, notes;

__attribute__((noinline)) SoundThread* GetSoundThread(void)
{
  return sound_thread;
}
#define LOCK() OSLockMutex(&GetSoundThread()->mutex)
#define UNLOCK() OSUnlockMutex(&GetSoundThread()->mutex)

static void SetOwner(u32* owner, u32 from, u32 to, void* object)
{
  if (*owner != from)
    Fail(3, (u32)object, *owner, to);
  *owner = to;
}

// Channels

__attribute__((noinline)) void FreeChannel(Channel* channel)
{
  LOCK();
  Erase(&channel_list, &channel->link);
  SetOwner(&channel->owner, IS_USED, IS_FREE, channel);
  Give(&channel_pool, channel);
  UNLOCK();
}

__attribute__((noinline)) Channel* AllocateChannel(u32 priority, void (*callback)(Channel*, Track*),
                                                   Track* track)
{
  Channel* channel = Take(&channel_pool);
  if (!channel)
  {
    // The least important one makes room.
    Channel* const last = FROM_LINK(Channel, channel_list.end.next, link);
    if (last->priority > priority)
      return 0;
    if (last->callback)
      last->callback(last, last->track);
    FreeChannel(last);
    channel = Take(&channel_pool);
    if (!channel)
      Fail(4, priority, 0, 0);
  }
  SetOwner(&channel->owner, IS_FREE, IS_USED, channel);
  channel->pool_link = 0;
  channel->callback = callback;
  channel->track = track;
  channel->next = 0;
  channel->is_released = 0;
  channel->priority = priority;
  channel->envelope = 0.0f;
  Link* before = channel_list.end.next;
  while (before != &channel_list.end && FROM_LINK(Channel, before, link)->priority <= priority)
    before = before->next;
  Insert(&channel_list, before, &channel->link);
  return channel;
}

__attribute__((noinline)) void UpdateChannels(void)
{
  Link* next;
  for (Link* link = channel_list.end.next; link != &channel_list.end; link = next)
  {
    next = link->next;
    Channel* const channel = FROM_LINK(Channel, link, link);
    CHECK(5, channel->owner, IS_USED);
    if (channel->is_released)
      channel->envelope -= channel->decay;
    else
      channel->envelope += (1.0f - channel->envelope) * 0.25f;
    channel->pitch *= 1.0f + 0.001f * (float)(s8)(channel->key - 60);
    if (channel->pitch > 4.0f || channel->pitch < 0.25f)
      channel->pitch = 1.0f;
    if (channel->length > 0 && --channel->length == 0)
      channel->is_released = 1;
    mixed += (u32)(channel->volume * channel->envelope * 64.0f) + channel->velocity;
    if (channel->is_released && channel->envelope <= 0.0f)
    {
      if (channel->callback)
        channel->callback(channel, channel->track);
      FreeChannel(channel);
    }
  }
}

// Tracks

static void OnChannelEnd(Channel* channel, Track* track)
{
  Channel** link = &track->channels;
  while (*link != channel)
  {
    if (!*link)
    {
      Fail(6, (u32)channel, (u32)track, 0);
      return;
    }
    link = &(*link)->next;
  }
  *link = channel->next;
}

__attribute__((noinline)) void CloseTrack(Track* track)
{
  LOCK();
  for (Channel* channel = track->channels; channel; channel = channel->next)
  {
    channel->is_released = 1;
    channel->decay = 0.25f;
  }
  UNLOCK();
  LOCK();
  for (Channel* channel = track->channels; channel; channel = channel->next)
  {
    channel->callback = 0;
    channel->track = 0;
  }
  track->channels = 0;
  UNLOCK();
  track->is_open = 0;
}

static int Parse(Track* track, BOOL plays_notes);
static void DestroyTrack(Track* track, int deletes);
static const TrackTable base_track_table = {{0, 0}, DestroyTrack, 0};
static const TrackTable track_table = {{0, 0}, DestroyTrack, Parse};

static void DestroyTrack(Track* track, int deletes)
{
  track->table = &track_table;
  track->table = &base_track_table;
  CloseTrack(track);
}

static void ConstructTrack(Track* track)
{
  track->table = &base_track_table;
  track->is_open = 0;
  track->channels = 0;
  track->player = 0;
  for (u32 i = 0; i < VARIABLES; ++i)
    track->variables[i] = -1;
  track->depth = 0;
  track->condition = 1;
  track->waits_for_notes = 1;
  track->is_muted = 0;
  track->wait = 0;
  track->volume = 127;
  track->pan = 64;
  track->transpose = 0;
  track->bend = 0;
  track->gain = 1.0f;
  track->sweep = 0.0f;
  track->table = &track_table;
}

static Track* AllocatorTake(Allocator* a, Player* player)
{
  Track* const track = Take(&a->pool);
  if (!track)
    return 0;
  SetOwner(&track->owner, IS_FREE, IS_USED, track);
  ConstructTrack(track);
  track->player = player;
  return track;
}
static void AllocatorGive(Allocator* a, Track* track)
{
  if (!track)
    return;
  SetOwner(&track->owner, IS_USED, IS_FREE, track);
  track->table->destroy(track, -1);
  Give(&a->pool, track);
}
static int AllocatorCount(Allocator* a)
{
  return CountFree(&a->pool);
}
static const AllocatorTable allocator_table = {
    {0, 0}, 0, AllocatorTake, AllocatorGive, AllocatorCount};

// Players

__attribute__((noinline)) void RegisterPlayer(SoundThread* thread, Player* player)
{
  OSLockMutex(&thread->mutex);
  Insert(&thread->updates, &thread->updates.end, &player->on_update);
  OSUnlockMutex(&thread->mutex);
}
__attribute__((noinline)) void UnregisterPlayer(SoundThread* thread, Player* player)
{
  OSLockMutex(&thread->mutex);
  Erase(&thread->updates, &player->on_update);
  OSUnlockMutex(&thread->mutex);
}

static inline Track* GetTrack(Player* player, int number)
{
  if (number > TRACKS_PER_PLAYER - 1)
    return 0;
  return player->tracks[number];
}

static inline void ClosePlayerTrack(Player* player, int number)
{
  LOCK();
  Track* const track = GetTrack(player, number);
  if (!track)
  {
    UNLOCK();
    return;
  }
  CloseTrack(track);
  player->allocator->table->give(player->allocator, player->tracks[number]);
  player->tracks[number] = 0;
  UNLOCK();
}

static inline void FinishPlayer(Player* player)
{
  LOCK();
  if (player->is_started)
  {
    UnregisterPlayer(GetSoundThread(), player);
    player->is_started = 0;
  }
  if (player->is_active)
  {
    Erase(&GetSoundThread()->disposals, &player->on_dispose);
    player->is_active = 0;
  }
  for (int i = 0; i < TRACKS_PER_PLAYER; ++i)
    ClosePlayerTrack(player, i);
  UNLOCK();
}

__attribute__((noinline)) void StopPlayer(Player* player)
{
  LOCK();
  FinishPlayer(player);
  UNLOCK();
}

__attribute__((noinline)) void ResetPlayer(Player* player, int voices)
{
  player->is_paused = 0;
  player->is_finished = 0;
  player->is_prepared = 0;
  player->tempo = 120;
  player->tempo_ratio = 1.0f;
  player->ticks_left = 0.0f;
  player->volume = 1.0f;
  player->voices = voices;
  player->tick = 0;
  for (u32 i = 0; i < VARIABLES; ++i)
    player->variables[i] = -1;
}

// Returns 0, or 1 if there aren't enough tracks.
__attribute__((noinline)) int SetUpPlayer(Player* player, Allocator* a, u32 tracks, int voices)
{
  LOCK();
  FinishPlayer(player);
  ResetPlayer(player, voices);
  {
    int e = OSDisableInterrupts();
    int count = 0;
    for (u32 bits = tracks; bits != 0; bits >>= 1)
      if (bits & 1)
        ++count;
    if (count > a->table->count(a))
    {
      OSRestoreInterrupts(e);
      UNLOCK();
      return 1;
    }
    int number = 0;
    for (u32 bits = tracks; bits != 0; bits >>= 1, ++number)
    {
      if (!(bits & 1))
        continue;
      Track* const track = a->table->take(a, player);
      LOCK();
      if (number < TRACKS_PER_PLAYER)
      {
        player->tracks[number] = track;
        track->number = number;
      }
      UNLOCK();
    }
    OSRestoreInterrupts(e);
  }
  Insert(&GetSoundThread()->disposals, &GetSoundThread()->disposals.end, &player->on_dispose);
  player->allocator = a;
  player->is_active = 1;
  UNLOCK();
  return 0;
}

__attribute__((noinline)) void StartPlayer(Player* player, const u8* sequence)
{
  LOCK();
  Track* const track = GetTrack(player, 0);
  if (!track)
  {
    Fail(7, (u32)player, 0, 0);
  }
  else
  {
    track->start = track->position = sequence;
    track->is_open = 1;
    RegisterPlayer(GetSoundThread(), player);
    player->is_started = 1;
  }
  UNLOCK();
}

// --- Sequences ---

enum
{
  // Below 0x80: a key, a velocity and a length.
  WAIT = 0x80,
  OPEN_TRACK = 0x88,
  JUMP,
  CALL,
  RETURN = 0x90,
  LOOP_START,
  LOOP_END,
  VOLUME = 0xC0,
  PAN,
  TRANSPOSE = 0xC3,
  BEND,
  NOTE_WAIT = 0xC7,
  TEMPO = 0xE1,
  SET = 0xF0,
  ADD,
  RANDOM,
  IS_GREATER,  // The next command is only done if that's so.
  END = 0xFF
};

static u32 ReadNumber(const u8** p)
{
  u32 value = 0;
  u8 byte;
  do
  {
    byte = *(*p)++;
    value = value << 7 | (byte & 0x7F);
  } while (byte & 0x80);
  return value;
}
static u32 ReadOffset(const u8** p)
{
  const u32 offset = (*p)[0] << 8 | (*p)[1];
  *p += 2;
  return offset;
}
static s16* GetVariable(Track* track, u32 number)
{
  if (number < 16)
    return &track->player->variables[number];
  if (number < 32)
    return &global_variables[number - 16];
  return &track->variables[number & 15];
}

static u32 random_state = 0x12345678;
static u32 Random(u32* s)
{
  *s = *s * 1664525 + 1013904223;
  return *s >> 7;
}

__attribute__((noinline)) void PlayNote(Track* track, u32 key, u32 velocity, s32 length)
{
  Channel* const channel = AllocateChannel(20 + track->number * 4, OnChannelEnd, track);
  if (!channel)
    return;
  ++notes;
  channel->key = key + (s8)track->transpose;
  channel->velocity = velocity;
  channel->length = length > 0 ? length : 1;
  channel->volume = track->gain * (float)(track->volume * velocity) * (1.0f / (127.0f * 127.0f));
  channel->pitch = 1.0f + (float)(s8)track->bend * (1.0f / 128.0f);
  channel->decay = 0.125f;
  channel->next = track->channels;
  track->channels = channel;
}

// One command. Returns 1 at the track's end.
static int Parse(Track* track, BOOL plays_notes)
{
  const u8* p = track->position;
  const u32 command = *p++;
  const BOOL is_on = track->condition;
  track->condition = 1;
  int result = 0;
  if (command < 0x80)
  {
    const u32 velocity = *p++;
    const s32 length = ReadNumber(&p);
    if (is_on)
    {
      if (plays_notes && !track->is_muted)
        PlayNote(track, command, velocity, length);
      if (track->waits_for_notes)
        track->wait = length;
    }
    track->position = p;
    return 0;
  }
  switch (command)
  {
  case WAIT:
  {
    const s32 wait = ReadNumber(&p);
    if (is_on)
      track->wait = wait;
    break;
  }
  case OPEN_TRACK:
  {
    const u32 number = *p++;
    const u32 offset = ReadOffset(&p);
    Track* const other = GetTrack(track->player, number);
    if (is_on && other && other != track)
    {
      CloseTrack(other);
      other->start = other->position = track->start + offset;
      other->is_open = 1;
    }
    break;
  }
  case JUMP:
  {
    const u32 offset = ReadOffset(&p);
    if (is_on)
      p = track->start + offset;
    break;
  }
  case CALL:
  {
    const u32 offset = ReadOffset(&p);
    if (is_on && track->depth < 3)
    {
      track->calls[track->depth++] = p;
      p = track->start + offset;
    }
    break;
  }
  case RETURN:
    if (is_on && track->depth > 0)
      p = track->calls[--track->depth];
    break;
  case LOOP_START:
  {
    const u32 times = *p++;
    if (is_on && track->depth < 3)
    {
      track->calls[track->depth] = p;
      track->loops[track->depth++] = times;
    }
    break;
  }
  case LOOP_END:
    if (is_on && track->depth > 0)
    {
      if (--track->loops[track->depth - 1] != 0)
        p = track->calls[track->depth - 1];
      else
        --track->depth;
    }
    break;
  case VOLUME:
    track->volume = *p++;
    break;
  case PAN:
    track->pan = *p++;
    break;
  case TRANSPOSE:
    track->transpose = *p++;
    break;
  case BEND:
    track->bend = *p++;
    break;
  case NOTE_WAIT:
    track->waits_for_notes = *p++;
    break;
  case TEMPO:
    track->player->tempo = ReadOffset(&p);
    break;
  case SET:
  case ADD:
  case RANDOM:
  case IS_GREATER:
  {
    s16* const variable = GetVariable(track, *p++);
    const s16 value = ReadOffset(&p);
    if (!is_on)
      break;
    switch (command)
    {
    case SET:
      *variable = value;
      break;
    case ADD:
      *variable += value;
      break;
    case RANDOM:
      *variable = Random(&random_state) % (u32)(value + 1);
      break;
    default:
      track->condition = *variable > value;
      break;
    }
    break;
  }
  case END:
    result = 1;
    break;
  default:
    Fail(8, command, (u32)track->position, (u32)track->start);
    result = 1;
    break;
  }
  track->position = p;
  return result;
}

// Returns 1 if the track plays, 0 if it doesn't and -1 if it has ended.
__attribute__((noinline)) int ParseTick(Track* track, BOOL plays_notes)
{
  if (!track->is_open)
    return 1;
  if (track->wait > 0 && --track->wait > 0)
    return 0;
  if (track->position)
  {
    while (track->wait == 0)
    {
      if (track->table->parse(track, plays_notes))
        return -1;
    }
  }
  return 0;
}

static int ParsePlayerTick(Player* player, BOOL plays_notes)
{
  BOOL is_playing = 0;
  for (int i = 0; i < TRACKS_PER_PLAYER; ++i)
  {
    Track* const track = GetTrack(player, i);
    if (!track)
      continue;
    if (ParseTick(track, plays_notes) < 0)
      ClosePlayerTrack(player, i);
    if (track->is_open)
      is_playing = 1;
  }
  return is_playing ? 0 : 1;
}

__attribute__((noinline)) void UpdatePlayerTicks(Player* player, float milliseconds)
{
  float ticks = player->ticks_left +
                (float)player->tempo * player->tempo_ratio * (48.0f / 60000.0f) * milliseconds;
  while (ticks >= 1.0f)
  {
    ticks -= 1.0f;
    ++player->tick;
    if (ParsePlayerTick(player, 1))
    {
      FinishPlayer(player);
      player->is_finished = 1;
      return;
    }
  }
  player->ticks_left = ticks;
}

__attribute__((noinline)) void UpdatePlayer(Player* player)
{
  LOCK();
  if (!player->is_active || !player->is_started)
  {
    UNLOCK();
    return;
  }
  if (!player->is_paused)
    UpdatePlayerTicks(player, 30.0f);
  for (int i = 0; i < TRACKS_PER_PLAYER; ++i)
  {
    Track* const track = GetTrack(player, i);
    if (track)
      track->gain = player->volume;
  }
  UNLOCK();
}

// --- The sound thread ---

static u32 SoundThreadMain(void* argument)
{
  SoundThread* const thread = argument;
  for (;;)
  {
    void* message;
    ReceiveMessage(&thread->queue, &message, 1);
    if (message == (void*)2)
      return 0;
    OSLockMutex(&thread->mutex);
    ++thread->frames;
    Link* next;
    for (Link* link = thread->updates.end.next; link != &thread->updates.end; link = next)
    {
      next = link->next;
      UpdatePlayer(FROM_LINK(Player, link, on_update));
    }
    UpdateChannels();
    OSUnlockMutex(&thread->mutex);
  }
}

static Thread main_thread, player_thread;

// An echo for all of the sound, on the interrupts' own stack.
#define ECHO_SAMPLES 24
static u32 interrupt_stack[512];
static float echo_line[5 * ECHO_SAMPLES], echo_level = 0.25f;
static s32 echo_input[ECHO_SAMPLES];
static u32 echo_position, echo_frames;

__attribute__((noinline)) void AddEcho(s32* samples, float* line, float level)
{
  for (int i = 0; i < ECHO_SAMPLES; ++i)
  {
    const float sample = (float)samples[i] + line[i] * level;
    line[i] = sample;
    samples[i] = (s32)sample;
  }
}

__attribute__((noinline)) void OnAudioFrame(void)
{
  // Some programs run with so many interrupts that there would be no time for anything else.
  static u32 last_progress;
  if (main_thread.state == WAITING ? interrupts % 2 == 0 : progress != last_progress)
  {
    last_progress = progress;
    for (int i = 0; i < ECHO_SAMPLES; ++i)
      echo_input[i] = (s32)(echo_frames * 64 + i * 4);
    AddEcho(echo_input, echo_line + echo_position, echo_level);
    echo_position = (echo_position + ECHO_SAMPLES) % (5 * ECHO_SAMPLES);
    ++echo_frames;
    SendMessage(&sound_thread->queue, (void*)1, 0);
  }
}

static BOOL OnInterrupt(void)
{
  CallOnStack(OnAudioFrame, interrupt_stack + 512);
  if (interrupts % 7 == 0)
    WakeupThread(&retrace);
  return 0;
}

// --- Sounds ---

static void DestroySound(Sound* sound, int deletes);
static void ShutDown(Sound* sound);
static void UpdateSound(Sound* sound);
static Player* GetPlayer(Sound* sound)
{
  return &sound->player;
}
static const SoundTable sound_table = {{0, 0}, DestroySound, ShutDown, UpdateSound, GetPlayer};

static void ConstructPlayer(Player* player)
{
  player->on_dispose.next = player->on_dispose.prev = 0;
  player->on_update.next = player->on_update.prev = 0;
  player->is_active = 0;
  player->is_started = 0;
  player->allocator = 0;
  for (u32 i = 0; i < VARIABLES; ++i)
    player->variables[i] = -1;
  for (int i = 0; i < TRACKS_PER_PLAYER; ++i)
    player->tracks[i] = 0;
}

static void DestroySound(Sound* sound, int deletes)
{
  sound->table = &sound_table;
  StopPlayer(&sound->player);
}

__attribute__((noinline)) Sound* AllocateSound(u32 id, u32 priority)
{
  LOCK();
  Sound* const sound = Take(&sound_pool);
  if (sound)
  {
    SetOwner(&sound->owner, IS_FREE, IS_USED, sound);
    sound->table = &sound_table;
    sound->handle = 0;
    sound->id = id;
    sound->priority = priority;
    sound->fade = 1.0f;
    sound->fade_target = 1.0f;
    sound->fade_speed = 0.0f;
    sound->age = 0;
    ConstructPlayer(&sound->player);
    Insert(&sound_list, &sound_list.end, &sound->link);
  }
  UNLOCK();
  return sound;
}

static void ShutDown(Sound* sound)
{
  Player* const player = sound->table->get_player(sound);
  if (player->is_active)
    StopPlayer(player);
  if (sound->handle)
  {
    sound->handle->sound = 0;
    sound->handle = 0;
  }
  LOCK();
  Erase(&sound_list, &sound->link);
  SetOwner(&sound->owner, IS_USED, IS_FREE, sound);
  sound->table->destroy(sound, -1);
  Give(&sound_pool, sound);
  UNLOCK();
}

static void UpdateSound(Sound* sound)
{
  ++sound->age;
  sound->fade += (sound->fade_target - sound->fade) * sound->fade_speed;
  Player* const player = sound->table->get_player(sound);
  if (player->is_finished)
  {
    ++finished;
    sound->table->shut_down(sound);
    return;
  }
  if (sound->age > sound->longest || sound->fade < 0.01f)
  {
    ++stopped;
    sound->table->shut_down(sound);
    return;
  }
  LOCK();
  player->volume = sound->fade * 0.75f;
  UNLOCK();
}

// What a game knows about its sounds: which tracks they need, and the notes.
typedef struct
{
  u32 tracks;
  u32 voices;
  const u8* sequence;
  s32 longest;
} SoundInfo;

// clang-format off
static const u8 click[] = {60, 100, 2, END};
static const u8 decide[] = {VOLUME, 100, 60, 127, 6, 64, 127, 6, 67, 127, 12, END};
static const u8 chord[] = {OPEN_TRACK, 1, 0, 14, OPEN_TRACK, 2, 0, 20,  // 0
                           TEMPO, 0, 140, 48, 90, 24, 52, 90, 24, END,
                           55, 80, 12, 57, 80, 36, 59, 90};
static const u8 parts[] = {OPEN_TRACK, 1, 0, 15, OPEN_TRACK, 3, 0, 27, NOTE_WAIT, 0,  // 0
                           60, 90, 48, WAIT, 48,
                           LOOP_START, 4, 72, 60, 6, 74, 60, 6, LOOP_END, END, 0, 0,  // 15
                           CALL, 0, 34, CALL, 0, 34, END,                             // 27
                           40, 100, 12, 43, 100, 12, RETURN};                         // 34
static const u8 dice[] = {RANDOM, 33, 0, 9, SET, 2, 0, 3,                            // 0
                          50, 70, 3, IS_GREATER, 33, 0, 4, 62, 80, 9,                // 8
                          ADD, 2, 0xFF, 0xFF, IS_GREATER, 2, 0, 0, JUMP, 0, 8, END};  // 18
static const u8 endless[] = {BEND, 5, 45, 60, 4, 47, 60, 3, JUMP, 0, 2};
// clang-format on

static const SoundInfo sound_infos[] = {
    {0x0001, 1, click, 400}, {0x0001, 1, decide, 400}, {0x0007, 4, decide, 400},
    {0x000B, 6, parts, 600}, {0x0001, 2, dice, 400},   {0x0003, 2, endless, 9},
    {0x8001, 2, click, 400}, {0x0001, 1, endless, 3},  {0xFFFF, 8, click, 100},
};
enum
{
  SOUND_INFOS = sizeof(sound_infos) / sizeof(sound_infos[0])
};

__attribute__((noinline)) int StartSound(Handle* handle, u32 id)
{
  const SoundInfo* const info = &sound_infos[id];
  ++progress;
  if (handle->sound)
    handle->sound->table->shut_down(handle->sound);
  Sound* const sound = AllocateSound(id, 64);
  if (!sound)
  {
    ++refused;
    return 0;
  }
  sound->longest = info->longest;
  if (SetUpPlayer(sound->table->get_player(sound), &allocator, info->tracks, info->voices))
  {
    ++refused;
    sound->table->shut_down(sound);
    return 0;
  }
  sound->player.tempo_ratio = 1.0f + 0.125f * (float)(id & 3);
  handle->sound = sound;
  sound->handle = handle;
  ++progress;
  StartPlayer(&sound->player, info->sequence);
  return 1;
}

__attribute__((noinline)) void UpdateSounds(void)
{
  Link* next;
  for (Link* link = sound_list.end.next; link != &sound_list.end; link = next)
  {
    next = link->next;
    Sound* const sound = FROM_LINK(Sound, link, link);
    CHECK(9, sound->owner, IS_USED);
    ++progress;
    sound->table->update(sound);
  }
}

// Whether every object is either free or somebody's.
__attribute__((noinline)) void CheckLists(u32 sounds, u32 tracks, u32 channels)
{
  LOCK();
  CHECK(10, CountFree(&sound_pool) + sound_list.size, sounds);
  CHECK(11, CountFree(&channel_pool) + channel_list.size, channels);
  u32 used = 0;
  for (Link* link = sound_list.end.next; link != &sound_list.end; link = link->next)
  {
    Sound* const sound = FROM_LINK(Sound, link, link);
    for (int i = 0; i < TRACKS_PER_PLAYER; ++i)
    {
      Track* const track = sound->player.tracks[i];
      if (!track)
        continue;
      ++used;
      CHECK(12, track->owner, IS_USED);
      CHECK(13, track->player, &sound->player);
      CHECK(14, track->number, i);
    }
  }
  CHECK(15, allocator.table->count(&allocator) + used, tracks);
  UNLOCK();
}

static u32 CreateObjects(Pool* pool, u32 address, u32 object_size, u32 count, u32 owner_offset)
{
  const u32 created = CreatePool(pool, (void*)address, object_size * count + 3, object_size);
  for (const Pool* object = pool->next; object; object = object->next)
    *(u32*)((u32)object + owner_offset) = IS_FREE;
  CHECK(16, created, count);
  CHECK(17, CountFree(pool), count);
  return created;
}

static u32 main_stack_end;

int main(void)
{
  StartThreads(&main_thread, &main_stack_end, &main_stack_end);
  sound_thread = (SoundThread*)0x90080000;
  memset(sound_thread, 0, sizeof *sound_thread);
  InitMessageQueue(&sound_thread->queue, sound_thread->messages, 8);
  InitMutex(&sound_thread->mutex);
  InitList(&sound_thread->updates);
  InitList(&sound_thread->disposals);
  InitList(&channel_list);
  InitList(&sound_list);

  for (u32 round = 0; round < 3; ++round)
  {
    // In both kinds of RAM.
    const u32 base = round == 1 ? 0x80A00000 : 0x90100000 + round * 0x40000;
    sound_pool.next = channel_pool.next = 0;
    allocator.table = &allocator_table;
    allocator.pool.next = 0;
    const u32 sounds = CreateObjects(&sound_pool, base, sizeof(Sound), 6 + round,
                                     __builtin_offsetof(Sound, owner));
    const u32 tracks = CreateObjects(&allocator.pool, base + 0x8000, sizeof(Track), 21 + round * 16,
                                     __builtin_offsetof(Track, owner));
    const u32 channels = CreateObjects(&channel_pool, base + 0x20000, sizeof(Channel),
                                       12 + round * 9, __builtin_offsetof(Channel, owner));

    CreateThread(&player_thread, SoundThreadMain, sound_thread,
                 (void*)(round == 1 ? 0x90480000 : 0x80B80000), 0x4000, 4);
    ResumeThread(&player_thread);

    Handle handles[5];
    memset(handles, 0, sizeof handles);
    u32 seed = round * 977 + 5;
    for (u32 frame = 0; frame < 60; ++frame)
    {
      if (Random(&seed) % 3 == 0)
        StartSound(&handles[Random(&seed) % 5], Random(&seed) % SOUND_INFOS);
      if (Random(&seed) % 16 == 0)
      {
        Handle* const handle = &handles[Random(&seed) % 5];
        if (handle->sound)
        {
          handle->sound->fade_target = 0.0f;
          handle->sound->fade_speed = 0.5f;
        }
      }
      UpdateSounds();
      CheckLists(sounds, tracks, channels);
      if (frame % 4 == 3)
        SleepThread(&retrace);
    }
    for (u32 i = 0; i < 5; ++i)
    {
      if (handles[i].sound)
        handles[i].sound->table->shut_down(handles[i].sound);
    }
    CheckLists(sounds, tracks, channels);
    CHECK(18, sound_list.size, 0);
    CHECK(19, sound_thread->updates.size, 0);
    CHECK(20, sound_thread->disposals.size, 0);
    CHECK(21, sound_thread->mutex.count, 0);
    // (Its channels go on until they're silent.)
    while (channel_list.size)
      SleepThread(&retrace);
    CHECK(22, CountFree(&channel_pool), channels);
    SendMessage(&sound_thread->queue, (void*)2, 1);
    while (player_thread.state != MORIBUND)
      SleepThread(&retrace);
  }
  OSDisableInterrupts();
  printf("%u failures\n", failures);
  if (failures)
  {
    printf("first: kind %u, %08x %08x %08x after %u interrupts;", failure_info[0], failure_info[1],
           failure_info[2], failure_info[3], failure_info[4]);
    for (int i = 0; i < 32; ++i)
      if (failure_kind[i])
        printf(" %d: %u", i, failure_kind[i]);
    printf("\n");
  }
  if (finished + stopped + refused < 20 || notes < 50)
    printf("only %u finished, %u stopped, %u refused, %u notes\n", finished, stopped, refused,
           notes);
  return failures;
}
