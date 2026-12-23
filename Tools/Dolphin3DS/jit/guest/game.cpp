// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A program that behaves like a game engine: many small virtual functions, state machines, lists,
// name lookups, animation, collision and matrices, spread over a lot of code that runs once or a
// few times per frame.
extern "C" int printf(const char*, ...);
typedef unsigned int u32;
typedef signed int s32;
typedef unsigned short u16;
typedef signed short s16;
typedef unsigned char u8;
typedef float f32;
#define NOINLINE __attribute__((noinline))
void* operator new(__SIZE_TYPE__, void* p)
{
  return p;
}
void operator delete(void*)
{
}
void operator delete(void*, __SIZE_TYPE__)
{
}

static u8 s_heap[0x180000] __attribute__((aligned(32)));
static u32 s_heap_used;
NOINLINE void* Alloc(u32 size)
{
  void* p = s_heap + s_heap_used;
  s_heap_used += (size + 31) & ~31u;
  return p;
}
template <class T>
T* New()
{
  return new (Alloc(sizeof(T))) T();
}

static u32 s_seed = 0x12345;
NOINLINE u32 Rand()
{
  s_seed = s_seed * 1103515245u + 12345u;
  return s_seed >> 8;
}
NOINLINE f32 RandF(f32 lo, f32 hi)
{
  return lo + (hi - lo) * (f32)(s32)(Rand() & 0xFFFF) * (1.0f / 65536.0f);
}

struct Vec
{
  f32 x, y, z;
};
struct Mtx
{
  f32 m[3][4];
};

// --- Mathematics, as a library ---
NOINLINE void VecAdd(const Vec* a, const Vec* b, Vec* r)
{
  r->x = a->x + b->x;
  r->y = a->y + b->y;
  r->z = a->z + b->z;
}
NOINLINE void VecSub(const Vec* a, const Vec* b, Vec* r)
{
  r->x = a->x - b->x;
  r->y = a->y - b->y;
  r->z = a->z - b->z;
}
NOINLINE void VecScale(const Vec* a, Vec* r, f32 s)
{
  r->x = a->x * s;
  r->y = a->y * s;
  r->z = a->z * s;
}
NOINLINE f32 VecDot(const Vec* a, const Vec* b)
{
  return a->x * b->x + a->y * b->y + a->z * b->z;
}
NOINLINE void VecCross(const Vec* a, const Vec* b, Vec* r)
{
  f32 x = a->y * b->z - a->z * b->y, y = a->z * b->x - a->x * b->z, z = a->x * b->y - a->y * b->x;
  r->x = x;
  r->y = y;
  r->z = z;
}
NOINLINE f32 InvSqrt(f32 x)
{
  union
  {
    f32 f;
    s32 i;
  } u;
  u.f = x;
  u.i = 0x5F3759DF - (u.i >> 1);
  f32 y = u.f;
  y = y * (1.5f - 0.5f * x * y * y);
  y = y * (1.5f - 0.5f * x * y * y);
  return y;
}
NOINLINE bool VecNormalize(Vec* v)
{
  f32 d = VecDot(v, v);
  if (d < 0.0001f)
    return false;
  VecScale(v, v, InvSqrt(d));
  return true;
}
NOINLINE void MtxIdentity(Mtx* m)
{
  for (int i = 0; i < 3; i++)
    for (int j = 0; j < 4; j++)
      m->m[i][j] = i == j ? 1.0f : 0.0f;
}
NOINLINE void MtxConcat(const Mtx* a, const Mtx* b, Mtx* ab)
{
  Mtx tmp;
  Mtx* r = (ab == a || ab == b) ? &tmp : ab;
  for (int i = 0; i < 3; i++)
  {
    const f32 a0 = a->m[i][0], a1 = a->m[i][1], a2 = a->m[i][2];
    r->m[i][0] = a0 * b->m[0][0] + a1 * b->m[1][0] + a2 * b->m[2][0];
    r->m[i][1] = a0 * b->m[0][1] + a1 * b->m[1][1] + a2 * b->m[2][1];
    r->m[i][2] = a0 * b->m[0][2] + a1 * b->m[1][2] + a2 * b->m[2][2];
    r->m[i][3] = a0 * b->m[0][3] + a1 * b->m[1][3] + a2 * b->m[2][3] + a->m[i][3];
  }
  if (r != ab)
    *ab = tmp;
}
NOINLINE void MtxMultVec(const Mtx* m, const Vec* v, Vec* r)
{
  f32 x = v->x, y = v->y, z = v->z;
  r->x = m->m[0][0] * x + m->m[0][1] * y + m->m[0][2] * z + m->m[0][3];
  r->y = m->m[1][0] * x + m->m[1][1] * y + m->m[1][2] * z + m->m[1][3];
  r->z = m->m[2][0] * x + m->m[2][1] * y + m->m[2][2] * z + m->m[2][3];
}
static f32 s_sin[256 + 64];
static inline f32 Sin(s32 a)
{
  return s_sin[(a >> 8) & 255];
}
static inline f32 Cos(s32 a)
{
  return s_sin[((a >> 8) & 255) + 64];
}
NOINLINE void MtxTRS(Mtx* m, const Vec* t, s16 rx, s16 ry, s16 rz, const Vec* s)
{
  f32 sx = Sin(rx), cx = Cos(rx), sy = Sin(ry), cy = Cos(ry), sz = Sin(rz), cz = Cos(rz);
  m->m[0][0] = cy * cz * s->x;
  m->m[0][1] = (sx * sy * cz - cx * sz) * s->y;
  m->m[0][2] = (cx * sy * cz + sx * sz) * s->z;
  m->m[0][3] = t->x;
  m->m[1][0] = cy * sz * s->x;
  m->m[1][1] = (sx * sy * sz + cx * cz) * s->y;
  m->m[1][2] = (cx * sy * sz - sx * cz) * s->z;
  m->m[1][3] = t->y;
  m->m[2][0] = -sy * s->x;
  m->m[2][1] = sx * cy * s->y;
  m->m[2][2] = cx * cy * s->z;
  m->m[2][3] = t->z;
}
NOINLINE f32 Clamp(f32 v, f32 lo, f32 hi)
{
  if (v < lo)
    return lo;
  if (v > hi)
    return hi;
  return v;
}

// --- Names and parameters ---
NOINLINE int StrCmp(const char* a, const char* b)
{
  while (*a && *a == *b)
    a++, b++;
  return *(const u8*)a - *(const u8*)b;
}
NOINLINE u32 HashName(const char* s)
{
  u32 h = 0;
  for (; *s; s++)
    h = h * 31 + (u8)*s;
  return h;
}
struct ParamEntry
{
  u32 hash;
  u16 offset;
  u8 type;
  u8 shift;
};
struct ParamTable
{
  u32 count;
  const ParamEntry* entries;
  const u8* data;
};
NOINLINE s32 FindParam(const ParamTable* t, const char* name)
{
  u32 h = HashName(name);
  for (u32 i = 0; i < t->count; i++)
    if (t->entries[i].hash == h)
      return i;
  return -1;
}
NOINLINE bool GetParam(const ParamTable* t, const char* name, s32* out)
{
  s32 i = FindParam(t, name);
  if (i < 0)
    return false;
  const ParamEntry& e = t->entries[i];
  switch (e.type)
  {
  case 0:
    *out = *(const s32*)(t->data + e.offset);
    break;
  case 1:
    *out = *(const s16*)(t->data + e.offset);
    break;
  case 2:
    *out = *(const u8*)(t->data + e.offset) >> e.shift;
    break;
  default:
    return false;
  }
  return true;
}
static const char* const s_param_names[12] = {"Speed",      "TurnRate", "JumpPower", "Gravity",
                                              "Friction",   "Range",    "Interval",  "LifePoint",
                                              "AttackStep", "WaitStep", "ColorAnim", "ShadowSize"};

// --- Drawing: commands into a buffer ---
static u8 s_commands[0x8000] __attribute__((aligned(32)));
struct CommandWriter
{
  u8* p;
  u8* end;
  void U8(u32 v) { *p++ = v; }
  void U16(u32 v)
  {
    *(u16*)p = v;
    p += 2;
  }
  void U32(u32 v)
  {
    *(u32*)p = v;
    p += 4;
  }
  void F32(f32 v)
  {
    *(f32*)p = v;
    p += 4;
  }
};
static CommandWriter s_gx;
static u32 s_bp_cache[64];
NOINLINE void GXSetBP(u32 reg, u32 value)
{
  value &= 0xFFFFFF;
  if (s_bp_cache[reg & 63] == value)
    return;
  s_bp_cache[reg & 63] = value;
  s_gx.U8(0x61);
  s_gx.U32(reg << 24 | value);
}
NOINLINE void GXLoadPosMtx(const Mtx* m, u32 id)
{
  s_gx.U8(0x10);
  s_gx.U16(11);
  s_gx.U16(id * 12);
  for (int i = 0; i < 3; i++)
    for (int j = 0; j < 4; j++)
      s_gx.F32(m->m[i][j]);
}
NOINLINE void GXCallList(const void* list, u32 size)
{
  s_gx.U8(0x40);
  s_gx.U32((u32)list);
  s_gx.U32(size);
}
NOINLINE void GXCheckSpace()
{
  if (s_gx.p + 0x400 > s_gx.end)
    s_gx.p = s_commands;
}

// --- Lists ---
struct Node
{
  Node* next;
  Node* prev;
  void* object;
};
struct List
{
  Node* head;
  Node* tail;
  u32 count;
};
NOINLINE void ListAppend(List* l, Node* n)
{
  n->next = 0;
  n->prev = l->tail;
  if (l->tail)
    l->tail->next = n;
  else
    l->head = n;
  l->tail = n;
  l->count++;
}
NOINLINE void ListRemove(List* l, Node* n)
{
  if (n->prev)
    n->prev->next = n->next;
  else
    l->head = n->next;
  if (n->next)
    n->next->prev = n->prev;
  else
    l->tail = n->prev;
  l->count--;
}

// --- Collision ---
struct Triangle
{
  Vec normal;
  f32 d;
  Vec p[3];
  u32 attribute;
};
struct Ground
{
  Triangle tri[64];
  u16 cells[8][8][6];
};
static Ground* s_ground;
struct Hit
{
  const Triangle* tri;
  f32 distance;
  Vec position;
};
NOINLINE bool InsideTriangle(const Triangle* t, const Vec* p)
{
  for (int i = 0; i < 3; i++)
  {
    const Vec& a = t->p[i];
    const Vec& b = t->p[i == 2 ? 0 : i + 1];
    Vec e, d, c;
    VecSub(&b, &a, &e);
    VecSub(p, &a, &d);
    VecCross(&e, &d, &c);
    if (VecDot(&c, &t->normal) < -0.01f)
      return false;
  }
  return true;
}
NOINLINE bool CheckGround(const Vec* p, f32 radius, Hit* hit)
{
  s32 cx = (s32)(p->x * 0.01f) & 7, cz = (s32)(p->z * 0.01f) & 7;
  hit->tri = 0;
  hit->distance = 1.0e6f;
  const u16* cell = s_ground->cells[cx][cz];
  for (int i = 0; i < 6 && cell[i] != 0xFFFF; i++)
  {
    const Triangle* t = &s_ground->tri[cell[i]];
    f32 d = VecDot(&t->normal, p) - t->d;
    if (d > radius || d < -radius * 2.0f)
      continue;
    if (d >= hit->distance)
      continue;
    if (!InsideTriangle(t, p))
      continue;
    hit->tri = t;
    hit->distance = d;
    hit->position.x = p->x - t->normal.x * d;
    hit->position.y = p->y - t->normal.y * d;
    hit->position.z = p->z - t->normal.z * d;
  }
  return hit->tri != 0;
}

// --- Animation ---
struct Key
{
  f32 frame, value, in, out;
};
struct Track
{
  u16 count;
  u16 pad;
  const Key* keys;
};
NOINLINE f32 EvalTrack(const Track* t, f32 frame)
{
  if (t->count == 1)
    return t->keys[0].value;
  if (frame <= t->keys[0].frame)
    return t->keys[0].value;
  if (frame >= t->keys[t->count - 1].frame)
    return t->keys[t->count - 1].value;
  u32 lo = 0, hi = t->count - 1;
  while (hi - lo > 1)
  {
    u32 mid = (lo + hi) >> 1;
    if (t->keys[mid].frame <= frame)
      lo = mid;
    else
      hi = mid;
  }
  const Key& a = t->keys[lo];
  const Key& b = t->keys[lo + 1];
  f32 len = b.frame - a.frame, x = (frame - a.frame) / len, x2 = x * x, x3 = x2 * x;
  return a.value * (2.0f * x3 - 3.0f * x2 + 1.0f) + b.value * (3.0f * x2 - 2.0f * x3) +
         (a.out * (x3 - 2.0f * x2 + x) + b.in * (x3 - x2)) * len;
}

struct Joint
{
  s16 parent;
  s16 shape;
  Vec translation;
  s16 rx, ry, rz, pad;
};
struct AnimData
{
  u32 joints;
  const Joint* joint;
  const Track* tracks;
  f32 length;
};
struct ModelData
{
  u32 joints;
  const Joint* joint;
  u32 materials;
  const u32* material;
  const void* list;
  u32 list_size;
  f32 radius;
};

// --- Actors ---
class LiveActor;
class Nerve
{
public:
  virtual void execute(LiveActor*, s32 step) const = 0;
  virtual void executeOnEnd(LiveActor*) const {}
};
class Spine
{
public:
  LiveActor* mHost;
  const Nerve* mCurrent;
  const Nerve* mNext;
  s32 mStep;
  NOINLINE void setNerve(const Nerve* n)
  {
    if (mStep >= 0 && mCurrent)
      mCurrent->executeOnEnd(mHost);
    mNext = n;
    mStep = -1;
  }
  NOINLINE void update()
  {
    changeNerve();
    if (mCurrent)
      mCurrent->execute(mHost, mStep);
    mStep++;
    changeNerve();
  }
  NOINLINE void changeNerve()
  {
    if (!mNext)
      return;
    mCurrent = mNext;
    mNext = 0;
    mStep = 0;
  }
};
class NameObj
{
public:
  const char* mName;
  volatile u16 mFlags;
  s16 mExecutorIdx;
  Node mNode;
  NameObj() : mName(""), mFlags(0), mExecutorIdx(-1) {}
  virtual ~NameObj() {}
  virtual void init(const ParamTable*) {}
  virtual void movement() {}
  virtual void draw() const {}
  virtual void calcAnim() {}
  virtual void calcViewAndEntry() {}
};
class AnimPlayer
{
public:
  const AnimData* mAnim;
  f32 mFrame, mRate;
  u8 mLoop, mStopped;
  NOINLINE void start(const AnimData* a, f32 rate)
  {
    mAnim = a;
    mFrame = 0.0f;
    mRate = rate;
    mStopped = 0;
    mLoop = 1;
  }
  NOINLINE bool update()
  {
    if (!mAnim || mStopped)
      return false;
    mFrame += mRate;
    if (mFrame >= mAnim->length)
    {
      if (mLoop)
        mFrame -= mAnim->length;
      else
      {
        mFrame = mAnim->length;
        mStopped = 1;
      }
      return true;
    }
    return false;
  }
  NOINLINE f32 getFrame() const { return mFrame; }
};
static Mtx s_view;
static u32 s_frame, s_drawn, s_culled, s_attack_count, s_sound_count;
class Model
{
public:
  const ModelData* mData;
  AnimPlayer mPlayer;
  Mtx mBase;
  Mtx* mJointMtx;
  Vec mScale;
  u8 mVisible, mDirty;
  NOINLINE void calc()
  {
    const AnimData* anim = mPlayer.mAnim;
    for (u32 i = 0; i < mData->joints; i++)
    {
      const Joint& j = mData->joint[i];
      Vec t = j.translation;
      s16 rx = j.rx, ry = j.ry, rz = j.rz;
      Vec s = {1.0f, 1.0f, 1.0f};
      if (anim && i < anim->joints)
      {
        const Track* tr = &anim->tracks[i * 3];
        f32 f = mPlayer.getFrame();
        if (tr[0].count)
          rx += (s16)(s32)EvalTrack(&tr[0], f);
        if (tr[1].count)
          ry += (s16)(s32)EvalTrack(&tr[1], f);
        if (tr[2].count)
          t.y += EvalTrack(&tr[2], f);
      }
      Mtx local;
      MtxTRS(&local, &t, rx, ry, rz, &s);
      MtxConcat(j.parent < 0 ? &mBase : &mJointMtx[j.parent], &local, &mJointMtx[i]);
    }
  }
  NOINLINE bool isInView(const Vec* pos) const
  {
    Vec v;
    MtxMultVec(&s_view, pos, &v);
    if (v.z > -10.0f + mData->radius || v.z < -9000.0f)
      return false;
    f32 lim = -v.z * 0.8f + mData->radius;
    return v.x < lim && v.x > -lim && v.y < lim && v.y > -lim;
  }
  NOINLINE void draw() const
  {
    GXCheckSpace();
    for (u32 i = 0; i < mData->joints; i++)
    {
      Mtx m;
      MtxConcat(&s_view, &mJointMtx[i], &m);
      GXLoadPosMtx(&m, i);
    }
    for (u32 i = 0; i < mData->materials; i++)
    {
      const u32* mat = &mData->material[i * 8];
      for (int k = 0; k < 8; k++)
        GXSetBP(0x28 + k + (i & 1) * 8, mat[k]);
      GXCallList(mData->list, mData->list_size);
    }
  }
};
class ActorInfo
{
public:
  const char* mClass;
  ParamTable mParams;
};
class LiveActor : public NameObj
{
public:
  Vec mPosition, mRotation, mScale, mVelocity, mGravity, mFront;
  Model* mModel;
  Spine* mSpine;
  const ActorInfo* mInfo;
  Hit mHit;
  f32 mSpeed, mRange;
  s32 mTimer, mLife;
  u8 mDead, mClipped, mOnGround, mCalcAnim;
  LiveActor* mTarget;
  virtual void appear()
  {
    mDead = 0;
    mClipped = 0;
  }
  virtual void kill() { mDead = 1; }
  virtual void control() {}
  virtual void calcAndSetBaseMtx();
  virtual const Vec* getCenter() const { return &mPosition; }
  virtual bool receiveAttack(LiveActor* from, s32 power) { return false; }
  virtual f32 getRadius() const { return 40.0f; }
  void movement() override;
  void calcAnim() override;
  void calcViewAndEntry() override;
  void draw() const override;
  NOINLINE bool isDead() const { return mDead; }
  NOINLINE bool isClipped() const { return mClipped; }
  NOINLINE bool isNerve(const Nerve* n) const { return mSpine->mCurrent == n; }
  NOINLINE void setNerve(const Nerve* n) { mSpine->setNerve(n); }
  NOINLINE void updateBinder();
};
namespace MR
{
NOINLINE bool isFirstStep(s32 step)
{
  return step == 0;
}
NOINLINE bool isGreaterStep(s32 step, s32 n)
{
  return step > n;
}
NOINLINE bool isIntervalStep(s32 step, s32 n)
{
  return n > 0 && step % n == 0;
}
NOINLINE void startAnim(LiveActor* a, const AnimData* d, f32 rate)
{
  if (a->mModel->mPlayer.mAnim != d)
    a->mModel->mPlayer.start(d, rate);
}
NOINLINE bool isBinded(const LiveActor* a)
{
  return a->mOnGround;
}
NOINLINE void addVelocityToGravity(LiveActor* a, f32 s)
{
  a->mVelocity.x += a->mGravity.x * s;
  a->mVelocity.y += a->mGravity.y * s;
  a->mVelocity.z += a->mGravity.z * s;
}
NOINLINE void attenuateVelocity(LiveActor* a, f32 s)
{
  VecScale(&a->mVelocity, &a->mVelocity, s);
}
NOINLINE f32 calcDistance(const LiveActor* a, const LiveActor* b)
{
  Vec d;
  VecSub(a->getCenter(), b->getCenter(), &d);
  f32 q = VecDot(&d, &d);
  return q < 0.0001f ? 0.0f : q * InvSqrt(q);
}
NOINLINE bool isNear(const LiveActor* a, const LiveActor* b, f32 r)
{
  return calcDistance(a, b) < r;
}
NOINLINE void turnTo(LiveActor* a, const Vec* target, f32 rate)
{
  Vec d;
  VecSub(target, &a->mPosition, &d);
  d.y = 0.0f;
  if (!VecNormalize(&d))
    return;
  VecScale(&d, &d, rate);
  VecAdd(&a->mFront, &d, &a->mFront);
  if (!VecNormalize(&a->mFront))
  {
    a->mFront.x = 1.0f;
    a->mFront.y = 0.0f;
    a->mFront.z = 0.0f;
  }
}
NOINLINE void startSound(const LiveActor* a, u32 id)
{
  if (a->mClipped)
    return;
  s_sound_count += id;
}
}  // namespace MR
NOINLINE void LiveActor::updateBinder()
{
  mOnGround = 0;
  VecAdd(&mPosition, &mVelocity, &mPosition);
  if (CheckGround(&mPosition, getRadius(), &mHit))
  {
    f32 push = getRadius() - mHit.distance;
    Vec n;
    VecScale(&mHit.tri->normal, &n, push);
    VecAdd(&mPosition, &n, &mPosition);
    f32 into = VecDot(&mVelocity, &mHit.tri->normal);
    if (into < 0.0f)
    {
      VecScale(&mHit.tri->normal, &n, into);
      VecSub(&mVelocity, &n, &mVelocity);
    }
    mOnGround = mHit.tri->normal.y > 0.5f;
  }
}
void LiveActor::calcAndSetBaseMtx()
{
  Vec up = {0.0f, 1.0f, 0.0f}, side;
  VecCross(&up, &mFront, &side);
  Mtx& m = mModel->mBase;
  m.m[0][0] = side.x * mScale.x;
  m.m[1][0] = side.y * mScale.x;
  m.m[2][0] = side.z * mScale.x;
  m.m[0][1] = up.x * mScale.y;
  m.m[1][1] = up.y * mScale.y;
  m.m[2][1] = up.z * mScale.y;
  m.m[0][2] = mFront.x * mScale.z;
  m.m[1][2] = mFront.y * mScale.z;
  m.m[2][2] = mFront.z * mScale.z;
  m.m[0][3] = mPosition.x;
  m.m[1][3] = mPosition.y;
  m.m[2][3] = mPosition.z;
}
void LiveActor::movement()
{
  if (isDead())
    return;
  if (mModel)
    mModel->mPlayer.update();
  if (isClipped())
    return;
  if (mSpine)
    mSpine->update();
  if (isDead())
    return;
  control();
  updateBinder();
}
void LiveActor::calcAnim()
{
  if (mDead || mClipped || !mModel)
    return;
  calcAndSetBaseMtx();
  mModel->calc();
}
void LiveActor::calcViewAndEntry()
{
  if (mDead || !mModel)
    return;
  bool visible = mModel->isInView(getCenter());
  mModel->mVisible = visible;
  if (visible)
    s_drawn++;
  else
    s_culled++;
}
void LiveActor::draw() const
{
  if (mDead || mClipped || !mModel || !mModel->mVisible)
    return;
  mModel->draw();
}

static AnimData* s_anims[8];
static ModelData* s_models[8];
static LiveActor* s_player;

// Every instantiation is code of its own.
template <int N>
class ActorN : public LiveActor
{
public:
  s32 mWait, mStep, mInterval, mCounter[4];
  f32 mTurn, mGravityScale, mFriction, mJump;
  Vec mHome;
  struct Wait : Nerve
  {
    void execute(LiveActor* a, s32 step) const override { static_cast<ActorN*>(a)->exeWait(step); }
  };
  struct Walk : Nerve
  {
    void execute(LiveActor* a, s32 step) const override { static_cast<ActorN*>(a)->exeWalk(step); }
    void executeOnEnd(LiveActor* a) const override { static_cast<ActorN*>(a)->mCounter[1]++; }
  };
  struct Attack : Nerve
  {
    void execute(LiveActor* a, s32 step) const override
    {
      static_cast<ActorN*>(a)->exeAttack(step);
    }
  };
  static Wait sWait;
  static Walk sWalk;
  static Attack sAttack;
  void init(const ParamTable* t) override
  {
    s32 v;
    mSpeed = GetParam(t, s_param_names[N % 12], &v) ? v * 0.01f : 2.0f;
    mTurn = GetParam(t, "TurnRate", &v) ? v * 0.001f : 0.1f;
    mJump = GetParam(t, "JumpPower", &v) ? v * 0.1f : 10.0f;
    mGravityScale = GetParam(t, "Gravity", &v) ? v * 0.01f : 0.5f;
    mFriction = 0.9f;
    mRange = GetParam(t, "Range", &v) ? (f32)v : 300.0f;
    mInterval = GetParam(t, "Interval", &v) ? v : 30;
    mLife = GetParam(t, "LifePoint", &v) ? v : 3;
    mWait = 10 + N;
    mHome = mPosition;
    setNerve(&sWait);
  }
  NOINLINE void exeWait(s32 step)
  {
    if (MR::isFirstStep(step))
    {
      MR::startAnim(this, s_anims[N & 7], 1.0f + N * 0.01f);
      mCounter[0] = 0;
    }
    MR::attenuateVelocity(this, 0.8f);
    if (tryAttack())
      return;
    if constexpr (N % 3 == 0)
    {
      if (MR::isIntervalStep(step, mInterval))
        MR::startSound(this, N);
    }
    if constexpr (N % 4 == 1)
    {
      mCounter[2] = (mCounter[2] + N) & 1023;
      if (mCounter[2] < N && mOnGround)
        mVelocity.y += mJump;
    }
    if (MR::isGreaterStep(step, mWait))
      setNerve(&sWalk);
  }
  NOINLINE void exeWalk(s32 step)
  {
    if (MR::isFirstStep(step))
    {
      MR::startAnim(this, s_anims[(N + 3) & 7], 0.8f);
      mWait = 10 + (Rand() & 31);
    }
    if (tryAttack())
      return;
    if constexpr (N % 2 == 0)
    {
      if (MR::isNear(this, s_player, mRange * 2.0f))
        MR::turnTo(this, &s_player->mPosition, mTurn);
      else
        MR::turnTo(this, &mHome, mTurn * 0.5f);
    }
    else
    {
      Vec around = mHome;
      around.x += Sin(step * (200 + N)) * mRange;
      around.z += Cos(step * (200 + N)) * mRange;
      MR::turnTo(this, &around, mTurn);
    }
    if (mOnGround)
    {
      mVelocity.x += mFront.x * mSpeed * 0.1f;
      mVelocity.z += mFront.z * mSpeed * 0.1f;
    }
    MR::attenuateVelocity(this, mFriction);
    if (MR::isGreaterStep(step, 40 + N * 2))
      setNerve(&sWait);
  }
  NOINLINE void exeAttack(s32 step)
  {
    if (MR::isFirstStep(step))
      MR::startAnim(this, s_anims[(N + 5) & 7], 1.5f);
    if (step == 8 + N % 5)
    {
      s_attack_count++;
      if (mTarget && MR::isNear(this, mTarget, mRange))
        mTarget->receiveAttack(this, 1 + N % 3);
    }
    MR::attenuateVelocity(this, 0.95f);
    if (MR::isGreaterStep(step, 24))
      setNerve(N % 5 == 2 ? static_cast<const Nerve*>(&sWalk) : &sWait);
  }
  NOINLINE bool tryAttack()
  {
    if (mCounter[3] > 0)
    {
      mCounter[3]--;
      return false;
    }
    if (!mTarget || mTarget->isDead())
      return false;
    if (!MR::isNear(this, mTarget, mRange * 0.3f))
      return false;
    mCounter[3] = mInterval + N;
    setNerve(&sAttack);
    return true;
  }
  void control() override
  {
    MR::addVelocityToGravity(this, mGravityScale);
    if constexpr (N % 3 == 1)
    {
      mRotation.y = mRotation.y + 1.5f > 180.0f ? mRotation.y - 358.5f : mRotation.y + 1.5f;
      f32 s = 1.0f + 0.05f * Sin((s32)(mRotation.y * 180.0f));
      mScale.x = mScale.y = mScale.z = s;
    }
    if constexpr (N % 3 == 2)
    {
      if (mPosition.y < -500.0f)
      {
        mPosition = mHome;
        mVelocity.x = mVelocity.y = mVelocity.z = 0.0f;
        mCounter[0]++;
      }
    }
    mVelocity.x = Clamp(mVelocity.x, -20.0f, 20.0f);
    mVelocity.y = Clamp(mVelocity.y, -30.0f, 30.0f);
    mVelocity.z = Clamp(mVelocity.z, -20.0f, 20.0f);
    if constexpr (N % 5 == 3)
    {
      switch (mCounter[2] & 7)
      {
      case 0:
        mTimer += 3;
        break;
      case 1:
        mTimer ^= N;
        break;
      case 3:
        mTimer -= mLife;
        break;
      case 4:
        mTimer = mTimer * 5 + 1;
        break;
      case 6:
        mTimer >>= 1;
        break;
      default:
        mTimer++;
      }
      mCounter[2]++;
    }
  }
  bool receiveAttack(LiveActor* from, s32 power) override
  {
    if (mLife <= 0)
      return false;
    mLife -= power;
    Vec d;
    VecSub(&mPosition, &from->mPosition, &d);
    if (VecNormalize(&d))
    {
      VecScale(&d, &d, 8.0f);
      VecAdd(&mVelocity, &d, &mVelocity);
    }
    if (mLife <= 0)
    {
      mLife = 3 + N % 4;
      mPosition = mHome;
      setNerve(&sWait);
    }
    return true;
  }
  f32 getRadius() const override { return 30.0f + N; }
};
template <int N>
typename ActorN<N>::Wait ActorN<N>::sWait;
template <int N>
typename ActorN<N>::Walk ActorN<N>::sWalk;
template <int N>
typename ActorN<N>::Attack ActorN<N>::sAttack;

// --- Particles and tasks ---
struct Particle
{
  Vec p, v;
  s32 life;
  u32 color;
};
class ParticleSystem : public NameObj
{
public:
  Particle mP[96];
  u32 mCount;
  void movement() override
  {
    for (u32 i = 0; i < mCount;)
    {
      Particle& p = mP[i];
      if (--p.life <= 0)
      {
        p = mP[--mCount];
        continue;
      }
      p.v.y -= 0.3f;
      p.p.x += p.v.x;
      p.p.y += p.v.y;
      p.p.z += p.v.z;
      if (p.p.y < 0.0f && p.v.y < 0.0f)
      {
        p.p.y = 0.0f;
        p.v.y *= -0.5f;
      }
      i++;
    }
    while (mCount < 80)
    {
      Particle& p = mP[mCount++];
      p.p.x = p.p.y = p.p.z = 0.0f;
      p.v.x = RandF(-3.0f, 3.0f);
      p.v.y = RandF(2.0f, 8.0f);
      p.v.z = RandF(-3.0f, 3.0f);
      p.life = 20 + (Rand() & 63);
      p.color = Rand() | 0xFF000000;
    }
  }
  void draw() const override
  {
    GXCheckSpace();
    s_gx.U8(0xB8);
    s_gx.U16(mCount);
    for (u32 i = 0; i < mCount && i < 60; i++)
    {
      s_gx.F32(mP[i].p.x);
      s_gx.F32(mP[i].p.y);
      s_gx.F32(mP[i].p.z);
    }
  }
};
template <int K>
NOINLINE u32 Task(u32 x)
{
  // Bookkeeping of all kinds: flags, small searches, packed fields.
  static u32 table[16];
  static u8 state[32];
  u32 r = x;
  if (x & 1)
  {
    for (int i = 0; i < 16; i++)
      if (table[i] == (x & 0xFF))
      {
        r += i;
        break;
      }
  }
  else
    table[(x >> 4) & 15] = x & 0xFF;
  u8& s = state[(x >> 3) & 31];
  switch ((s + K) & 3)
  {
  case 0:
    s = x >> 24;
    break;
  case 1:
    s++;
    break;
  case 2:
    if (s > K)
      s -= K;
    else
      s = 255;
    break;
  case 3:
    s ^= 0x55;
    break;
  }
  r = (r << (K % 13 + 1) | r >> (31 - K % 13)) + s * K;
  if ((s16)r < 0)
    r ^= K * 0x1234567u;
  return r;
}
template <int K>
struct Tasks
{
  static u32 run(u32 x) { return Tasks<K - 1>::run(Task<K>(x)); }
};
template <>
struct Tasks<0>
{
  static u32 run(u32 x) { return x; }
};

// --- The game ---
static List s_actors;
static u32 s_actor_total;
static LiveActor* s_actor_table[128];
template <int N>
struct Maker
{
  static LiveActor* make(int n)
  {
    return n == N ? static_cast<LiveActor*>(New<ActorN<N>>()) : Maker<N - 1>::make(n);
  }
};
template <>
struct Maker<-1>
{
  static LiveActor* make(int) { return 0; }
};
constexpr int CLASSES = 40;

NOINLINE static void CreateData()
{
  for (int i = 0; i < 256 + 64; i++)
  {
    f32 a = i * (6.2831853f / 256.0f);
    while (a > 3.14159265f)
      a -= 6.2831853f;
    f32 a2 = a * a;
    s_sin[i] =
        a *
        (1.0f - a2 * (1.0f / 6 - a2 * (1.0f / 120 - a2 * (1.0f / 5040 - a2 * (1.0f / 362880)))));
  }
  s_ground = (Ground*)Alloc(sizeof(Ground));
  for (int i = 0; i < 64; i++)
  {
    Triangle& t = s_ground->tri[i];
    f32 x = (i & 7) * 100.0f, z = (i >> 3) * 100.0f;
    t.normal.x = RandF(-0.2f, 0.2f);
    t.normal.y = 1.0f;
    t.normal.z = RandF(-0.2f, 0.2f);
    VecNormalize(&t.normal);
    t.p[0] = {x - 60.0f, RandF(-10.0f, 10.0f), z - 60.0f};
    t.p[1] = {x + 30.0f, 0.0f, z + 260.0f};
    t.p[2] = {x + 260.0f, 0.0f, z - 30.0f};
    t.d = VecDot(&t.normal, &t.p[0]);
    t.attribute = i;
  }
  for (int x = 0; x < 8; x++)
    for (int z = 0; z < 8; z++)
      for (int i = 0; i < 6; i++)
        s_ground->cells[x][z][i] =
            i == 5 - (int)(Rand() & 1) ? 0xFFFF : (x + (i & 1) + ((z + (i >> 1)) & 7) * 8) & 63;
  for (int a = 0; a < 8; a++)
  {
    u32 joints = 3 + a % 4;
    Joint* j = (Joint*)Alloc(joints * sizeof(Joint));
    Track* tr = (Track*)Alloc(joints * 3 * sizeof(Track));
    for (u32 i = 0; i < joints; i++)
    {
      j[i].parent = (s16)i - 1 - (i > 2);
      if (i == 0)
        j[i].parent = -1;
      j[i].shape = i;
      j[i].translation = {RandF(-10, 10), RandF(0, 20), RandF(-10, 10)};
      j[i].rx = Rand();
      j[i].ry = Rand();
      j[i].rz = 0;
      for (int k = 0; k < 3; k++)
      {
        u32 n = k == 2 && (i & 1) ? 0 : 1 + (Rand() & 7);
        Key* key = (Key*)Alloc((n + 1) * sizeof(Key));
        f32 f = 0.0f;
        for (u32 q = 0; q < n; q++)
        {
          key[q] = {f, RandF(-2000.0f, 2000.0f), RandF(-10.0f, 10.0f), RandF(-10.0f, 10.0f)};
          f += 4.0f + (Rand() & 15);
        }
        tr[i * 3 + k].count = n;
        tr[i * 3 + k].keys = key;
      }
    }
    s_anims[a] = New<AnimData>();
    *s_anims[a] = {joints, j, tr, 60.0f + a * 5};
    u32 mats = 1 + a % 3;
    u32* m = (u32*)Alloc(mats * 32);
    for (u32 i = 0; i < mats * 8; i++)
      m[i] = Rand() & 3;
    s_models[a] = New<ModelData>();
    *s_models[a] = {joints, j, mats, m, m, 256, 30.0f};
  }
}
NOINLINE static void CreateActors()
{
  for (int i = 0; i < 72; i++)
  {
    int n = i < CLASSES ? i : Rand() % CLASSES;
    LiveActor* a = Maker<CLASSES - 1>::make(n);
    ActorInfo* info = New<ActorInfo>();
    ParamEntry* e = (ParamEntry*)Alloc(12 * sizeof(ParamEntry));
    s32* data = (s32*)Alloc(48);
    u32 count = 8 + (Rand() & 3);
    for (u32 k = 0; k < count; k++)
    {
      e[k].hash = HashName(s_param_names[(k * 5 + i) % 12]);
      e[k].offset = k * 4;
      e[k].type = 0;
      data[k] = 10 + (Rand() & 127);
    }
    info->mClass = "Actor";
    info->mParams = {count, e, (const u8*)data};
    a->mInfo = info;
    a->mPosition = {RandF(0, 800), RandF(20, 100), RandF(0, 800)};
    a->mScale = {1, 1, 1};
    a->mGravity = {0, -1, 0};
    a->mFront = {0, 0, 1};
    a->mVelocity = {0, 0, 0};
    a->mRotation = {0, RandF(-180, 180), 0};
    a->mTimer = i;
    Model* m = New<Model>();
    m->mData = s_models[n & 7];
    m->mJointMtx = (Mtx*)Alloc(m->mData->joints * sizeof(Mtx));
    m->mScale = {1, 1, 1};
    a->mModel = m;
    Spine* s = New<Spine>();
    s->mHost = a;
    s->mCurrent = 0;
    s->mNext = 0;
    s->mStep = -1;
    a->mSpine = s;
    a->init(&info->mParams);
    a->appear();
    a->mNode.object = static_cast<NameObj*>(a);
    ListAppend(&s_actors, &a->mNode);
    s_actor_table[s_actor_total++] = a;
  }
  s_player = s_actor_table[0];
  for (u32 i = 1; i < s_actor_total; i++)
    s_actor_table[i]->mTarget = s_actor_table[Rand() % s_actor_total];
  ParticleSystem* p = New<ParticleSystem>();
  p->mNode.object = static_cast<NameObj*>(p);
  ListAppend(&s_actors, &p->mNode);
}
NOINLINE static void ExecuteAll(void (NameObj::*f)())
{
  for (Node* n = s_actors.head; n;)
  {
    Node* next = n->next;
    (static_cast<NameObj*>(n->object)->*f)();
    n = next;
  }
}
NOINLINE static void DrawAll()
{
  for (Node* n = s_actors.head; n; n = n->next)
    static_cast<const NameObj*>(n->object)->draw();
}
NOINLINE static void UpdateClipping()
{
  for (u32 i = (s_frame & 3); i < s_actor_total; i += 4)
  {
    LiveActor* a = s_actor_table[i];
    Vec v;
    MtxMultVec(&s_view, a->getCenter(), &v);
    a->mClipped = v.z > 400.0f || v.z < -5000.0f;
  }
}
NOINLINE static void UpdateCamera()
{
  s32 a = s_frame * 180;
  Vec eye = {400.0f + Sin(a) * 900.0f, 500.0f, 400.0f + Cos(a) * 900.0f}, at = {400, 0, 400},
      up = {0, 1, 0}, z, x, y;
  VecSub(&eye, &at, &z);
  VecNormalize(&z);
  VecCross(&up, &z, &x);
  VecNormalize(&x);
  VecCross(&z, &x, &y);
  Mtx& m = s_view;
  m.m[0][0] = x.x;
  m.m[0][1] = x.y;
  m.m[0][2] = x.z;
  m.m[0][3] = -VecDot(&x, &eye);
  m.m[1][0] = y.x;
  m.m[1][1] = y.y;
  m.m[1][2] = y.z;
  m.m[1][3] = -VecDot(&y, &eye);
  m.m[2][0] = z.x;
  m.m[2][1] = z.y;
  m.m[2][2] = z.z;
  m.m[2][3] = -VecDot(&z, &eye);
}
extern "C" int main()
{
  CreateData();
  CreateActors();
  s_gx.p = s_commands;
  s_gx.end = s_commands + sizeof(s_commands);
  u32 task = 1;
  for (s_frame = 0; s_frame < 100000; s_frame++)
  {
    UpdateCamera();
    UpdateClipping();
    ExecuteAll(&NameObj::movement);
    ExecuteAll(&NameObj::calcAnim);
    ExecuteAll(&NameObj::calcViewAndEntry);
    DrawAll();
    task = Tasks<60>::run(task + s_frame);
    if ((s_frame & 31) == 31)
    {
      Node* n = s_actors.head;
      ListRemove(&s_actors, n);
      ListAppend(&s_actors, n);
    }
  }
  printf("%u %u %u %u\n", s_drawn, s_culled, s_attack_count, task);
  return 0;
}
