// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitCommon/JitCache.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <map>
#include <ranges>
#include <set>
#include <span>
#include <utility>

#include "Common/Align.h"
#include "Common/CommonTypes.h"
#include "Common/JitRegister.h"
#include "Core/Config/MainSettings.h"
#include "Core/Core.h"
#include "Core/Host.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitCommon/JitBase.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCSymbolDB.h"
#include "Core/PowerPC/PowerPC.h"

#ifdef _WIN32
#include <windows.h>
#endif

using namespace Gen;

bool JitBlock::OverlapsPhysicalRange(u32 address, u32 length) const
{
  return physical_addresses.overlaps(address, address + length);
}

void JitBlock::ProfileData::BeginProfiling(ProfileData* data)
{
  data->run_count += 1;
  data->time_start = Clock::now();
}

void JitBlock::ProfileData::EndProfiling(ProfileData* data, u32 downcount_amount)
{
  data->cycles_spent += downcount_amount;
  data->time_spent += Clock::now() - data->time_start;
}

JitBaseBlockCache::JitBaseBlockCache(JitBase& jit) : m_jit{jit}
{
}

JitBaseBlockCache::~JitBaseBlockCache() = default;

bool JitBaseBlockCache::Init()
{
  if (!valid_block.IsValid())
  {
    ERROR_LOG_FMT(DYNA_REC, "Failed to create valid_block");
    return false;
  }

  Common::JitRegister::Init(Config::Get(Config::MAIN_PERF_MAP_DIR));

  m_entry_points_ptr = nullptr;
#ifdef _ARCH_64
  if (Config::Get(Config::MAIN_LARGE_ENTRY_POINTS_MAP))
    m_entry_points_ptr = static_cast<u8**>(m_entry_points_arena.Create(FAST_BLOCK_MAP_SIZE));
#endif

  Clear();

  return true;
}

void JitBaseBlockCache::Shutdown()
{
  Common::JitRegister::Shutdown();

  m_entry_points_arena.Release();
}

// This clears the JIT cache. It's called from JitCache.cpp when the JIT cache
// is full and when saving and loading states.
void JitBaseBlockCache::Clear()
{
#if defined(_DEBUG) || defined(DEBUGFAST)
  Core::DisplayMessage("Clearing code cache.", 3000);
#endif
  m_jit.js.fifoWriteAddresses.Clear();
  m_jit.js.pairedQuantizeAddresses.Clear();
  m_jit.js.noSpeculativeConstantsAddresses.Clear();
  for (auto& e : block_map)
  {
    DestroyBlock(e.second);
  }
  block_map.clear();
#ifdef __3DS__
  m_kept_blocks.clear();
#endif
  links_to.clear();
  block_range_map.clear();

  valid_block.Clear();
  OnCodeChange(0, 0xFFFFFFFF);

  if (m_entry_points_ptr)
    m_entry_points_arena.Clear();
}

bool JitBaseBlockCache::Reset()
{
  Shutdown();
  return Init();
}

u8** JitBaseBlockCache::GetEntryPoints()
{
  return m_entry_points_ptr;
}

JitBlock** JitBaseBlockCache::GetFastBlockMapFallback()
{
  return m_fast_block_map_fallback.data();
}

void JitBaseBlockCache::RunOnBlocks(const Core::CPUThreadGuard&,
                                    const std::function<void(const JitBlock&)>& f) const
{
  for (const auto& e : block_map)
    f(e.second);
}

void JitBaseBlockCache::WipeBlockProfilingData(const Core::CPUThreadGuard&)
{
  for (const auto& kv : block_map)
  {
    if (JitBlock::ProfileData* const profile_data = kv.second.profile_data.get())
      *profile_data = {};
  }
  Host_JitProfileDataWiped();
}

JitBlock* JitBaseBlockCache::AllocateBlock(u32 em_address)
{
  const u32 physical_address = m_jit.m_mmu.JitCache_TranslateAddress(em_address).address;
  JitBlock& b = block_map.emplace(physical_address, m_jit.IsProfilingEnabled())->second;
  b.effectiveAddress = em_address;
  b.physicalAddress = physical_address;
  b.feature_flags = m_jit.m_ppc_state.feature_flags;
  b.linkData.clear();
  b.fast_block_map_index = 0;
  return &b;
}

#ifdef __3DS__
JitBlock* JitBaseBlockCache::AddBlock(JitBlock&& block)
{
  return &block_map.emplace(block.physicalAddress, std::move(block))->second;
}

bool JitBaseBlockCache::HasBlock(u32 physical_address, u32 em_address,
                                 CPUEmuFeatureFlags feature_flags) const
{
  const auto [begin, end] = block_map.equal_range(physical_address);
  return std::any_of(begin, end, [&](const auto& entry) {
    return entry.second.effectiveAddress == em_address &&
           entry.second.feature_flags == feature_flags;
  });
}
#endif

void JitBaseBlockCache::FinalizeBlock(JitBlock& block, bool block_link,
                                      const PPCAnalyst::CodeBlock& code_block,
                                      const PPCAnalyst::CodeBuffer& code_buffer)
{
  block.physical_addresses = code_block.m_physical_addresses;

  block.originalSize = code_block.m_num_instructions;
  if (m_jit.IsDebuggingEnabled())
  {
    // TODO C++23: Can do this all in one statement with `std::vector::assign_range`.
    const std::ranges::transform_view original_buffer_transform_view{
        std::span{code_buffer.data(), block.originalSize},
        [](const PPCAnalyst::CodeOp& op) { return std::make_pair(op.address, op.inst); }};
    block.original_buffer.assign(original_buffer_transform_view.begin(),
                                 original_buffer_transform_view.end());
  }

  RegisterBlock(block, block_link);
}

void JitBaseBlockCache::RegisterBlock(JitBlock& block, bool block_link)
{
  size_t index = FastLookupIndexForAddress(block.effectiveAddress, block.feature_flags);
  if (m_entry_points_ptr)
  {
    m_entry_points_arena.EnsureMemoryPageWritable(index * sizeof(u8*));
    m_entry_points_ptr[index] = block.normalEntry;
  }
  else
  {
    m_fast_block_map_fallback[index] = &block;
  }
  block.fast_block_map_index = index;

  for (auto [range_start, range_end] : block.physical_addresses)
  {
#ifdef __3DS__
    SetValidBlockRange(range_start, range_end);
#else
    valid_block.SetBits(range_start / VALID_BLOCK_CACHE_LINE_SIZE,
                        Common::DivideRoundingUp(range_end, VALID_BLOCK_CACHE_LINE_SIZE));
#endif

    for (u32 i = range_start & BLOCK_RANGE_MAP_MASK; i < range_end; i += BLOCK_RANGE_SIZE)
      block_range_map[i].insert(&block);
  }

  if (block_link)
  {
    for (const auto& e : block.linkData)
    {
      links_to[e.exitAddress].insert(&block);
    }

    LinkBlock(block);
  }

  const Common::Symbol* symbol = nullptr;
  if (Common::JitRegister::IsEnabled() &&
      (symbol = m_jit.m_ppc_symbol_db.GetSymbolFromAddr(block.effectiveAddress)) != nullptr)
  {
    Common::JitRegister::Register(block.normalEntry, block.near_end - block.normalEntry,
                                  "JIT_PPC_{}_{:08x}", symbol->function_name,
                                  block.physicalAddress);
  }
  else
  {
    Common::JitRegister::Register(block.normalEntry, block.near_end - block.normalEntry,
                                  "JIT_PPC_{:08x}", block.physicalAddress);
  }
}

JitBlock* JitBaseBlockCache::GetBlockFromStartAddress(u32 addr, CPUEmuFeatureFlags feature_flags)
{
  u32 translated_addr = addr;
  if (feature_flags & FEATURE_FLAG_MSR_IR)
  {
    auto translated = m_jit.m_mmu.JitCache_TranslateAddress(addr);
    if (!translated.valid)
    {
      return nullptr;
    }
    translated_addr = translated.address;
  }

  auto iter = block_map.equal_range(translated_addr);
  for (; iter.first != iter.second; iter.first++)
  {
    JitBlock& b = iter.first->second;
    if (b.effectiveAddress == addr && b.feature_flags == feature_flags)
      return &b;
  }

  return nullptr;
}

const u8* JitBaseBlockCache::Dispatch()
{
  const auto& ppc_state = m_jit.m_ppc_state;
  if (m_entry_points_ptr)
  {
    u8* entry_point =
        m_entry_points_ptr[FastLookupIndexForAddress(ppc_state.pc, ppc_state.feature_flags)];
    if (entry_point)
    {
      return entry_point;
    }
    else
    {
      JitBlock* block = MoveBlockIntoFastCache(ppc_state.pc, ppc_state.feature_flags);

      if (!block)
        return nullptr;

      return block->normalEntry;
    }
  }

  JitBlock* block =
      m_fast_block_map_fallback[FastLookupIndexForAddress(ppc_state.pc, ppc_state.feature_flags)];

  if (!block || block->effectiveAddress != ppc_state.pc ||
      block->feature_flags != ppc_state.feature_flags)
  {
    block = MoveBlockIntoFastCache(ppc_state.pc, ppc_state.feature_flags);
  }

  if (!block)
    return nullptr;

  return block->normalEntry;
}

void JitBaseBlockCache::InvalidateICacheLine(u32 address)
{
  const u32 cache_line_address = address & ~0x1f;
  const auto translated = m_jit.m_mmu.JitCache_TranslateAddress(cache_line_address);
  if (translated.valid)
    InvalidateICacheInternal(translated.address, cache_line_address, 32, false);
}

void JitBaseBlockCache::InvalidateICache(u32 initial_address, u32 initial_length, bool forced)
{
  u32 address = initial_address;
  u32 length = initial_length;
  while (length > 0)
  {
    const auto translated = m_jit.m_mmu.JitCache_TranslateAddress(address);

    const bool address_from_bat = translated.valid && translated.translated && translated.from_bat;
    const int shift = address_from_bat ? PowerPC::BAT_INDEX_SHIFT : PowerPC::HW_PAGE_INDEX_SHIFT;
    const u32 mask = ~((1u << shift) - 1u);
    const u32 first_address = address;
    const u32 last_address = address + (length - 1u);
    if ((first_address & mask) == (last_address & mask))
    {
      if (translated.valid)
        InvalidateICacheInternal(translated.address, address, length, forced);
      return;
    }

    const u32 end_of_page = (first_address + (1u << shift)) & mask;
    const u32 length_this_page = end_of_page - first_address;
    if (translated.valid)
      InvalidateICacheInternal(translated.address, address, length_this_page, forced);
    address = address + length_this_page;
    length = length - length_this_page;
  }
}

void JitBaseBlockCache::InvalidateICacheInternal(u32 physical_address, u32 address, u32 length,
                                                 bool forced)
{
  // Optimization for the case of invalidating a single cache line, which is used by the dcb*
  // instructions. If the valid_block bit for that cacheline is not set, we can safely skip
  // the remaining invalidation logic.
  bool destroy_block = true;
  if (length == 32 && (physical_address & 0x1fu) == 0)
  {
#ifdef __3DS__
    if (!TestValidBlockLine(physical_address))
      destroy_block = false;
    else
      ClearValidBlockLine(physical_address);
#else
    if (!valid_block.TestBit(physical_address / VALID_BLOCK_CACHE_LINE_SIZE))
      destroy_block = false;
    else
      valid_block.ClearBit(physical_address / VALID_BLOCK_CACHE_LINE_SIZE);
#endif
  }
  else if (length > 32)
  {
    // Even if we can't check the set for optimization, we still want to remove all fully covered
    // cache lines from the valid_block set so that later calls don't try to invalidate already
    // cleared regions.
    const u32 covered_block_start = (physical_address + 0x1f) / VALID_BLOCK_CACHE_LINE_SIZE;
    const u32 covered_block_end = (physical_address + length) / VALID_BLOCK_CACHE_LINE_SIZE;
#ifdef __3DS__
    ClearValidBlockLines(u64(covered_block_start) * VALID_BLOCK_CACHE_LINE_SIZE,
                         u64(covered_block_end) * VALID_BLOCK_CACHE_LINE_SIZE);
#else
    valid_block.ClearBits(covered_block_start, covered_block_end);
#endif
  }

  if (destroy_block)
  {
    // destroy JIT blocks
    ErasePhysicalRange(physical_address, length);
    OnCodeChange(address, length);

    // If the code was actually modified, we need to clear the relevant entries from the
    // FIFO write address cache, so we don't end up with FIFO checks in places they shouldn't
    // be (this can clobber flags, and thus break any optimization that relies on flags
    // being in the right place between instructions).
    if (!forced)
    {
      const size_t start_bit = address / sizeof(UGeckoInstruction);
      const size_t end_bit = (address + length) / sizeof(UGeckoInstruction);
      m_jit.js.fifoWriteAddresses.ClearBits(start_bit, end_bit);
      m_jit.js.pairedQuantizeAddresses.ClearBits(start_bit, end_bit);
      m_jit.js.noSpeculativeConstantsAddresses.ClearBits(start_bit, end_bit);
    }
  }
}

void JitBaseBlockCache::ErasePhysicalRange(u32 address, u32 length)
{
  // Iterate over all macro blocks which overlap the given range.
  auto start = block_range_map.lower_bound(address & BLOCK_RANGE_MAP_MASK);
  auto end = block_range_map.lower_bound(address + length);
  while (start != end)
  {
    // Iterate over all blocks in the macro block.
    auto iter = start->second.begin();
    while (iter != start->second.end())
    {
      JitBlock* block = *iter;
      if (block->OverlapsPhysicalRange(address, length))
      {
        // If the block overlaps, also remove all other occupied slots in the other macro blocks.
        // This will leak empty macro blocks, but they may be reused or cleared later on.
        for (auto [range_start, range_end] : block->physical_addresses)
        {
          DEBUG_ASSERT(range_start != range_end);
          for (u32 i = range_start & BLOCK_RANGE_MAP_MASK; i < range_end; i += BLOCK_RANGE_SIZE)
          {
            if (i != start->first)
              block_range_map[i].erase(block);
          }
        }

        // And remove the block.
        const auto block_map_iter = FindInMap(block_map, *block);
#ifdef __3DS__
        block->is_kept = KeepBlock(*block);
#endif
        DestroyBlock(*block);
#ifdef __3DS__
        if (block->is_kept)
          m_kept_blocks.insert(block_map.extract(block_map_iter));
        else
#endif
          block_map.erase(block_map_iter);
        iter = start->second.erase(iter);
      }
      else
      {
        iter++;
      }
    }

    // If the macro block is empty, drop it.
    if (start->second.empty())
      start = block_range_map.erase(start);
    else
      start++;
  }
}

JitBaseBlockCache::BlockMap::iterator JitBaseBlockCache::FindInMap(BlockMap& map,
                                                                   const JitBlock& block)
{
  const auto equal_range = map.equal_range(block.physicalAddress);
  const auto it = std::ranges::find(equal_range.first, equal_range.second, &block,
                                    [](const auto& kv) { return &kv.second; });
  return it != equal_range.second ? it : map.end();
}

void JitBaseBlockCache::EraseSingleBlock(const JitBlock& block)
{
  const auto block_map_iter = FindInMap(block_map, block);
  if (block_map_iter == block_map.end()) [[unlikely]]
    return;

  JitBlock& mutable_block = block_map_iter->second;

  for (auto [range_start, range_end] : mutable_block.physical_addresses)
  {
    for (u32 i = range_start & BLOCK_RANGE_MAP_MASK; i < range_end; i += BLOCK_RANGE_SIZE)
      block_range_map[i].erase(&mutable_block);
  }

  DestroyBlock(mutable_block);
  block_map.erase(block_map_iter);  // The original JitBlock reference is now dangling.
}

#ifdef __3DS__
void JitBaseBlockCache::SetAllAside()
{
  links_to.clear();
  block_range_map.clear();
  valid_block.Clear();
  while (!block_map.empty())
  {
    BlockMap::node_type node = block_map.extract(block_map.begin());
    JitBlock& block = node.mapped();
    block.is_kept = KeepBlock(block);
    DestroyBlock(block);
    if (block.is_kept)
      m_kept_blocks.insert(std::move(node));
  }
  OnCodeChange(0, 0xFFFFFFFF);
}

JitBlock* JitBaseBlockCache::FindKeptBlock(u32 em_address, CPUEmuFeatureFlags feature_flags,
                                           const std::function<bool(const JitBlock&)>& is_usable)
{
  if (m_kept_blocks.empty())
    return nullptr;
  u32 physical_address = em_address;
  if ((feature_flags & FEATURE_FLAG_MSR_IR) != 0)
  {
    const auto translated = m_jit.m_mmu.JitCache_TranslateAddress(em_address);
    if (!translated.valid)
      return nullptr;
    physical_address = translated.address;
  }

  const auto [begin, end] = m_kept_blocks.equal_range(physical_address);
  const auto it = std::find_if(begin, end, [&](auto& entry) {
    const JitBlock& block = entry.second;
    return block.effectiveAddress == em_address && block.feature_flags == feature_flags &&
           is_usable(block);
  });
  return it != end ? &it->second : nullptr;
}

void JitBaseBlockCache::ReviveBlock(JitBlock& block, bool block_link)
{
  block_map.insert(m_kept_blocks.extract(FindInMap(m_kept_blocks, block)));
  block.is_kept = false;
  for (JitBlock::LinkData& e : block.linkData)
  {
    WriteLinkBlock(e, nullptr);
    e.linkStatus = false;
  }
  RegisterBlock(block, block_link);
}

JitBlock& JitBaseBlockCache::AddKeptBlock(const JitBlockData& data)
{
  JitBlock& block = m_kept_blocks.emplace(data.physicalAddress, m_jit.IsProfilingEnabled())->second;
  static_cast<JitBlockData&>(block) = data;
  block.is_kept = true;
  return block;
}

void JitBaseBlockCache::EraseKeptBlock(const JitBlock& block)
{
  if (const auto it = FindInMap(m_kept_blocks, block); it != m_kept_blocks.end())
    m_kept_blocks.erase(it);
}

namespace
{
struct ValidBlockRegion
{
  u32 start;
  u32 end;
  u32 first_line;
};

constexpr u32 LINE_SIZE = 32;
constexpr std::array<ValidBlockRegion, 4> VALID_BLOCK_REGIONS{{
    // MEM1 (24 MiB) and its padding.
    {0x00000000, JitBaseBlockCache::VALID_BLOCK_MEM1_SIZE, 0},
    // MEM2 (64 MiB, Wii).
    {0x10000000, 0x10000000 + JitBaseBlockCache::VALID_BLOCK_MEM2_SIZE,
     JitBaseBlockCache::VALID_BLOCK_MEM1_SIZE / LINE_SIZE},
    // Fake VMEM, for games that need the MMU but run without it.
    {0x7E000000, 0x80000000, (0x02000000 + 0x04000000) / LINE_SIZE},
    // Locked L1 cache.
    {0xE0000000, 0xE0040000, (0x02000000 + 0x04000000 + 0x02000000) / LINE_SIZE},
}};
constexpr u32 SHARED_FIRST_LINE = (0x02000000 + 0x04000000 + 0x02000000 + 0x40000) / LINE_SIZE;
constexpr u32 SHARED_LINES = 2048;

const ValidBlockRegion* FindValidBlockRegion(u32 physical_address)
{
  for (const ValidBlockRegion& region : VALID_BLOCK_REGIONS)
  {
    if (physical_address >= region.start && physical_address < region.end)
      return &region;
  }
  return nullptr;
}

u32 ValidBlockLine(u32 physical_address)
{
  if (const ValidBlockRegion* region = FindValidBlockRegion(physical_address))
    return region->first_line + (physical_address - region->start) / LINE_SIZE;
  return SHARED_FIRST_LINE + (physical_address / LINE_SIZE) % SHARED_LINES;
}
}  // namespace

void JitBaseBlockCache::SetValidBlockRange(u32 start, u32 end)
{
  static_assert(VALID_BLOCK_CACHE_LINE_SIZE == LINE_SIZE);
  static_assert(VALID_BLOCK_LINES == SHARED_FIRST_LINE + SHARED_LINES);
  for (u64 address = start & ~(LINE_SIZE - 1); address < end; address += LINE_SIZE)
    valid_block.SetBit(ValidBlockLine(static_cast<u32>(address)));
}

void JitBaseBlockCache::WatchCode(u32 address, u32 length)
{
  if (const auto translated = m_jit.m_mmu.JitCache_TranslateAddress(address); translated.valid)
    SetValidBlockRange(translated.address, translated.address + length);
}

bool JitBaseBlockCache::TestValidBlockLine(u32 physical_address) const
{
  return valid_block.TestBit(ValidBlockLine(physical_address));
}

void JitBaseBlockCache::ClearValidBlockLine(u32 physical_address)
{
  // Shared bits stand for many addresses, so they stay set.
  if (FindValidBlockRegion(physical_address))
    valid_block.ClearBit(ValidBlockLine(physical_address));
}

void JitBaseBlockCache::ClearValidBlockLines(u64 start, u64 end)
{
  for (const ValidBlockRegion& region : VALID_BLOCK_REGIONS)
  {
    const u64 clipped_start = std::max<u64>(start, region.start);
    const u64 clipped_end = std::min<u64>(end, region.end);
    if (clipped_start >= clipped_end)
      continue;
    valid_block.ClearBits(region.first_line + (clipped_start - region.start) / LINE_SIZE,
                          region.first_line + (clipped_end - region.start) / LINE_SIZE);
  }
}
#endif

const u32* JitBaseBlockCache::GetBlockBitSet() const
{
  return valid_block.GetRawMemory();
}

void JitBaseBlockCache::WriteDestroyBlock(const JitBlock& block)
{
}

// Block linker
// Make sure to have as many blocks as possible compiled before calling this
// It's O(N), so it's fast :)
// Can be faster by doing a queue for blocks to link up, and only process those
// Should probably be done

std::vector<u32> JitBaseBlockCache::GetSources(u32 address) const
{
  std::vector<u32> sources;
  if (const auto it = links_to.find(address); it != links_to.end())
  {
    for (const JitBlock* const block : it->second)
      sources.push_back(block->effectiveAddress);
  }
  return sources;
}

void JitBaseBlockCache::LinkBlockExits(JitBlock& block)
{
  for (auto& e : block.linkData)
  {
    if (!e.linkStatus)
    {
      JitBlock* destinationBlock = GetBlockFromStartAddress(e.exitAddress, block.feature_flags);
      if (destinationBlock)
      {
        WriteLinkBlock(e, destinationBlock);
        e.linkStatus = true;
      }
    }
  }
}

void JitBaseBlockCache::LinkBlock(JitBlock& block)
{
  LinkBlockExits(block);
  const auto it = links_to.find(block.effectiveAddress);
  if (it == links_to.end())
    return;

  for (JitBlock* b2 : it->second)
  {
    if (block.feature_flags == b2->feature_flags)
      LinkBlockExits(*b2);
  }
}

void JitBaseBlockCache::UnlinkBlock(const JitBlock& block)
{
  // Unlink all exits of this block.
  for (auto& e : block.linkData)
  {
    WriteLinkBlock(e, nullptr);
  }

  // Unlink all exits of other blocks which points to this block
  const auto it = links_to.find(block.effectiveAddress);
  if (it == links_to.end())
    return;
  for (JitBlock* sourceBlock : it->second)
  {
    if (sourceBlock->feature_flags != block.feature_flags)
      continue;

    for (auto& e : sourceBlock->linkData)
    {
      if (e.exitAddress == block.effectiveAddress)
      {
        WriteLinkBlock(e, nullptr);
        e.linkStatus = false;
      }
    }
  }
}

void JitBaseBlockCache::DestroyBlock(JitBlock& block)
{
  if (m_entry_points_ptr)
  {
    if (m_entry_points_ptr[block.fast_block_map_index] == block.normalEntry)
    {
      m_entry_points_ptr[block.fast_block_map_index] = nullptr;
    }
  }
  else
  {
    if (m_fast_block_map_fallback[block.fast_block_map_index] == &block)
    {
      m_fast_block_map_fallback[block.fast_block_map_index] = nullptr;
    }
  }

  UnlinkBlock(block);

  // Delete linking addresses
  for (const auto& e : block.linkData)
  {
    auto it = links_to.find(e.exitAddress);
    if (it == links_to.end())
      continue;
    it->second.erase(&block);
    if (it->second.empty())
      links_to.erase(it);
  }

  // Raise an signal if we are going to call this block again
  WriteDestroyBlock(block);
}

JitBlock* JitBaseBlockCache::MoveBlockIntoFastCache(u32 addr, CPUEmuFeatureFlags feature_flags)
{
  JitBlock* block = GetBlockFromStartAddress(addr, feature_flags);

  if (!block)
    return nullptr;

  // Drop old fast block map entry
  if (m_entry_points_ptr)
  {
    if (m_entry_points_ptr[block->fast_block_map_index] == block->normalEntry)
    {
      m_entry_points_ptr[block->fast_block_map_index] = nullptr;
    }
  }
  else
  {
    if (m_fast_block_map_fallback[block->fast_block_map_index] == block)
    {
      m_fast_block_map_fallback[block->fast_block_map_index] = nullptr;
    }
  }

  // And create a new one
  size_t index = FastLookupIndexForAddress(addr, feature_flags);
  if (m_entry_points_ptr)
  {
    m_entry_points_arena.EnsureMemoryPageWritable(index * sizeof(u8*));
    m_entry_points_ptr[index] = block->normalEntry;
  }
  else
  {
    m_fast_block_map_fallback[index] = block;
  }
  block->fast_block_map_index = index;

  return block;
}

size_t JitBaseBlockCache::FastLookupIndexForAddress(u32 address, u32 feature_flags)
{
  if (m_entry_points_ptr)
  {
    return (static_cast<size_t>(feature_flags) << 30) | (address >> 2);
  }
  else
  {
#ifdef __3DS__
    // Blocks come here because they share a place in JitArm11's table: not in this one, too.
    return ((address >> 2) * 0x9E3779B1U >> 16) & FAST_BLOCK_MAP_FALLBACK_MASK;
#else
    return (address >> 2) & FAST_BLOCK_MAP_FALLBACK_MASK;
#endif
  }
}
