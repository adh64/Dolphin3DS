// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/FlatRangeSet.h"
#include "Common/LazyMemoryRegionBitSet.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/PPCAnalyst.h"

class JitBase;

// offsetof is only conditionally supported for non-standard layout types,
// so this struct needs to have a standard layout.
struct JitBlockData
{
  // Memory range this code block takes up in near and far code caches.
  u8* near_begin;
  u8* near_end;
  u8* far_begin;
  u8* far_end;

  // The normal entry point for the block, returned by Dispatch().
  u8* normalEntry;

  // The features that this block was compiled with support for.
  CPUEmuFeatureFlags feature_flags;
  // The effective address (PC) for the beginning of the block.
  u32 effectiveAddress;
  // The physical address of the code represented by this block.
  // Various maps in the cache are indexed by this (block_map
  // and valid_block in particular). This is useful because of
  // of the way the instruction cache works on PowerPC.
  u32 physicalAddress;
  // The number of PPC instructions represented by this block. Mostly
  // useful for logging.
  u32 originalSize;
  // This tracks the position of this block within the fast block cache.
  // We only allow each block to have one map entry.
  size_t fast_block_map_index;

#ifdef __3DS__
  // JitArm11: the FPRs that the entry checks the format of, those of them that have to be doubles,
  // and where the code after the check starts.
  u32 checked_fprs = 0;
  u32 double_fprs = 0;
  // Those that instructions for singles compute with, if they have to be singles, and if not. The
  // exact ones are also used in other ways, and have to keep all of their bits.
  u32 single_operands = 0;
  u32 double_operands = 0;
  u32 exact_operands = 0;
  u8* checked_entry = nullptr;
  bool loops = false;

  // JitArm11: for using the block again (see JitArm11_KeptBlocks.cpp). The checksum is that of the
  // code at physical_addresses.
  bool is_hot = false;
  bool can_be_kept = false;
  bool is_kept = false;  // it isn't in use, and may never be again
  bool is_redirected = false;
  u8 unchecked_guests = 0;
  u16 assumptions = 0;
  u32 undefined_after_returns = 0;  // see JitArm11::GetUndefinedMask
  u64 code_checksum = 0;
#endif
};
static_assert(std::is_standard_layout_v<JitBlockData>, "JitBlockData must have a standard layout");

// A JitBlock is a block of compiled code which corresponds to the PowerPC
// code at a given address.
//
// The notion of the address of a block is a bit complicated because of the
// way address translation works, but basically it's the combination of an
// effective address, the address translation bits in MSR, and the physical
// address.
struct JitBlock : public JitBlockData
{
  // Software profiling data for JIT block.
  struct ProfileData
  {
    using Clock = std::chrono::steady_clock;

    static void BeginProfiling(ProfileData* data);
    static void EndProfiling(ProfileData* data, u32 downcount_amount);

    std::size_t run_count = 0;
    u64 cycles_spent = 0;
    Clock::duration time_spent = {};

  private:
    Clock::time_point time_start;
  };

  explicit JitBlock(bool profiling_enabled)
      : profile_data(profiling_enabled ? std::make_unique<ProfileData>() : nullptr)
  {
  }

  bool OverlapsPhysicalRange(u32 address, u32 length) const;

  // Information about exits to a known address from this block.
  // This is used to implement block linking.
  struct LinkData
  {
    u8* exitPtrs;  // to be able to rewrite the exit jump
#ifdef _M_ARM_64
    const u8* exitFarcode;
#endif
    u32 exitAddress;
    bool linkStatus;  // is it already linked?
    bool call;
#ifdef __3DS__
    // JitArm11: where the code after a call starts
    bool return_point;
    // JitArm11: the FPRs whose format is known after this exit, and those of them that are doubles
    u32 known_fprs;
    u32 double_fprs;
#endif
  };
  std::vector<LinkData> linkData;

#ifdef __3DS__
  // JitArm11: the calls in it, and what its entries were before other code took their place.
  std::vector<u32> calls;
  std::array<u32, 6> entry_code{};
#endif

  // This set stores all physical addresses of all occupied instructions.
  Common::FlatRangeSet<u32> physical_addresses;

  // This is only available when debugging is enabled. It is a trimmed-down copy of the
  // PPCAnalyst::CodeBuffer used to recompile this block, including repeat instructions.
  std::vector<std::pair<u32, UGeckoInstruction>> original_buffer;

  std::unique_ptr<ProfileData> profile_data;
};

typedef void (*CompiledCode)();

class JitBaseBlockCache
{
public:
  // The size of the fast map is determined like this:
  // ((4 GiB guest memory space) / (4-byte alignment) * sizeof(JitBlock*)) << (3 feature flag bits)
  static constexpr u64 FAST_BLOCK_MAP_SIZE = 0x10'0000'0000;
#ifdef __3DS__
  // (JitArm11 has its own table in front of this one.)
  static constexpr u32 FAST_BLOCK_MAP_FALLBACK_ELEMENTS = 0x4000;
#else
  static constexpr u32 FAST_BLOCK_MAP_FALLBACK_ELEMENTS = 0x10000;
#endif
  static constexpr u32 FAST_BLOCK_MAP_FALLBACK_MASK = FAST_BLOCK_MAP_FALLBACK_ELEMENTS - 1;

  explicit JitBaseBlockCache(JitBase& jit);
  virtual ~JitBaseBlockCache();

  [[nodiscard]] virtual bool Init();
  void Shutdown();
  void Clear();
  [[nodiscard]] bool Reset();

  // Code Cache
  u8** GetEntryPoints();
  JitBlock** GetFastBlockMapFallback();
  void RunOnBlocks(const Core::CPUThreadGuard& guard,
                   const std::function<void(const JitBlock&)>& f) const;
  void WipeBlockProfilingData(const Core::CPUThreadGuard& guard);
  std::size_t GetBlockCount() const { return block_map.size(); }

  JitBlock* AllocateBlock(u32 em_address);
#ifdef __3DS__
  // For a block that was compiled before it got its place here, with its addresses and feature
  // flags. FinalizeBlock() comes next.
  JitBlock* AddBlock(JitBlock&& block);
  bool HasBlock(u32 physical_address, u32 em_address, CPUEmuFeatureFlags feature_flags) const;
#endif
  void FinalizeBlock(JitBlock& block, bool block_link, const PPCAnalyst::CodeBlock& code_block,
                     const PPCAnalyst::CodeBuffer& code_buffer);

  // Look for the block in the slow but accurate way.
  // This function shall be used if FastLookupIndexForAddress() failed.
  // This might return nullptr if there is no such block.
  JitBlock* GetBlockFromStartAddress(u32 em_address, CPUEmuFeatureFlags feature_flags);

  // The start addresses of the blocks that can go on there directly.
  std::vector<u32> GetSources(u32 address) const;

  // Get the normal entry for the block associated with the current program
  // counter. This will JIT code if necessary. (This is the reference
  // implementation; high-performance JITs will want to use a custom
  // assembly version.)
  const u8* Dispatch();

  void InvalidateICache(u32 address, u32 length, bool forced);
  void InvalidateICacheLine(u32 address);
  void ErasePhysicalRange(u32 address, u32 length);
  void EraseSingleBlock(const JitBlock& block);

  const u32* GetBlockBitSet() const;
#ifdef __3DS__
  // OnCodeChange() is called as well when one of these lines is invalidated the next time, even if
  // there are no blocks with it.
  void WatchCode(u32 address, u32 length);

  // Like Clear(), but the blocks can be kept. So can those whose code gets invalidated.
  void SetAllAside();
  // Of the blocks that are kept, one for this address that is_usable accepts, or nullptr.
  JitBlock* FindKeptBlock(u32 em_address, CPUEmuFeatureFlags feature_flags,
                          const std::function<bool(const JitBlock&)>& is_usable);
  // Uses such a block again.
  void ReviveBlock(JitBlock& block, bool block_link);
  // Of an earlier session. The rest of the block is up to the caller.
  JitBlock& AddKeptBlock(const JitBlockData& data);
  void EraseKeptBlock(const JitBlock& block);
  void EraseKeptBlocks() { m_kept_blocks.clear(); }
  std::size_t GetKeptBlockCount() const { return m_kept_blocks.size(); }

  // The bit set begins with the lines of MEM1 and its padding. Those of MEM2 follow.
  static constexpr u32 VALID_BLOCK_MEM1_SIZE = 0x02000000;
  static constexpr u32 VALID_BLOCK_MEM2_SIZE = 0x04000000;
#endif

protected:
  virtual void DestroyBlock(JitBlock& block);
  // After code was invalidated that there may have been blocks with. This is an effective address.
  // Also after the cache was cleared, which ends every WatchCode().
  virtual void OnCodeChange(u32 address, u32 length) {}
#ifdef __3DS__
  // Whether a block that can't be used now is kept. Comes before DestroyBlock().
  virtual bool KeepBlock(JitBlock& block) { return false; }
#endif

  JitBase& m_jit;

private:
  virtual void WriteLinkBlock(const JitBlock::LinkData& source, const JitBlock* dest) = 0;
  virtual void WriteDestroyBlock(const JitBlock& block);

  // Makes the block known to all of the maps below.
  void RegisterBlock(JitBlock& block, bool block_link);
  void LinkBlockExits(JitBlock& block);
  void LinkBlock(JitBlock& block);
  void UnlinkBlock(const JitBlock& block);
  void InvalidateICacheInternal(u32 physical_address, u32 address, u32 length, bool forced);

  JitBlock* MoveBlockIntoFastCache(u32 em_address, CPUEmuFeatureFlags feature_flags);

  // Fast but risky block lookup based on fast_block_map.
  size_t FastLookupIndexForAddress(u32 address, u32 msr);

  // Usually a few blocks. All that's done with one block gets done at once, so if it's here
  // already, it's the last one.
  class BlockSet : public std::vector<JitBlock*>
  {
  public:
    using std::vector<JitBlock*>::erase;
    void insert(JitBlock* block)
    {
      if (empty() || back() != block)
        push_back(block);
    }
    void erase(const JitBlock* block)
    {
      if (const auto it = std::ranges::find(*this, block); it != end())
        erase(it);
    }
  };

  // links_to hold all exit points of all valid blocks in a reverse way.
  // It is used to query all blocks which links to an address.
  std::unordered_map<u32, BlockSet> links_to;  // destination_PC -> number

  // Map indexed by the physical address of the entry point.
  // This is used to query the block based on the current PC in a slow way.
#ifdef __3DS__
  // (With thousands of blocks, each step through a tree is likely to miss the CPU's cache.)
  using BlockMap = std::unordered_multimap<u32, JitBlock>;
#else
  using BlockMap = std::multimap<u32, JitBlock>;
#endif
  BlockMap block_map;  // start_addr -> block
  static BlockMap::iterator FindInMap(BlockMap& map, const JitBlock& block);
#ifdef __3DS__
  // Blocks that aren't in use, but may be again. They're in none of the other maps.
  BlockMap m_kept_blocks;
#endif

  // Range of overlapping code indexed by a masked physical address.
  // This is used for invalidation of memory regions. The range is grouped
  // in macro blocks of each 0x100 bytes.
  static constexpr u32 BLOCK_RANGE_SIZE = 0x100;
  static constexpr u32 BLOCK_RANGE_MAP_MASK = ~(BLOCK_RANGE_SIZE - 1);
  std::map<u32, BlockSet> block_range_map;

  // This bitset shows which cachelines overlap with any blocks.
  // It is used to provide a fast way to query if no icache invalidation is needed.
  static constexpr u32 VALID_BLOCK_CACHE_LINE_SIZE = 32;
#ifdef __3DS__
  // A bit for every cache line of the 4 GiB physical address space takes 16 MiB, which the 3DS
  // can't spare. Cache lines in the ranges that code runs from (MEM1, MEM2, fake VMEM, the
  // locked L1 cache) get their own bit, about 512 KiB in all. Any other address shares a small
  // pool of bits that are never cleared: sharing can cause an extra invalidation check, never a
  // missed one. See JitCache.cpp.
  static constexpr u32 VALID_BLOCK_LINES =
      (0x02000000 + 0x04000000 + 0x02000000 + 0x40000) / VALID_BLOCK_CACHE_LINE_SIZE + 2048;
  void SetValidBlockRange(u32 start, u32 end);
  bool TestValidBlockLine(u32 physical_address) const;
  void ClearValidBlockLine(u32 physical_address);
  void ClearValidBlockLines(u64 start, u64 end);
  Common::LazyMemoryRegionBitSet valid_block{VALID_BLOCK_LINES};
#else
  Common::LazyMemoryRegionBitSet valid_block{(1ULL << 32) / VALID_BLOCK_CACHE_LINE_SIZE};
#endif

  // This contains the entry points for each block.
  // It is used by the assembly dispatcher to quickly
  // know where to jump based on pc and msr bits.
  Common::LazyMemoryRegion m_entry_points_arena;
  u8** m_entry_points_ptr = nullptr;

  // An alternative for the above but without a shm segment
  // in case the shm memory region couldn't be allocated.
  std::array<JitBlock*, FAST_BLOCK_MAP_FALLBACK_ELEMENTS>
      m_fast_block_map_fallback{};  // start_addr & mask -> number
};
