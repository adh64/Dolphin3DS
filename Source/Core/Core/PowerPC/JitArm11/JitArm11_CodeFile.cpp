// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The compiled code of each game on the SD card, so that it doesn't have to be compiled again in
// every session.
//
// When a game ends, all blocks that could be used again go into a file. They're there when it
// starts the next time, as if the game had only loaded other code meanwhile: so the program gets
// the ones that are right for its code (see JitArm11_KeptBlocks.cpp).
//
// All addresses in the generated code are the same in each session of the same build. So the blocks
// have to be where they were, and nothing in them has to change.
//
// While the game runs, the file has another name. It only gets the right one back if the game ends
// and hasn't gone wrong before. So if there ever is something wrong with the code, it's gone in the
// next session.
//
// Writing the file takes a few seconds, so another thread does that while the user goes on. Nobody
// else needs the memory of the code until the next game.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "Common/Align.h"
#include "Common/CTR/CTRMemory.h"
#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/IOFile.h"
#include "Common/Logging/Log.h"
#include "Common/Thread.h"
#include "Common/Timer.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Memory.h"
#include "Core/PowerPC/MMU.h"

namespace
{
// Otherwise, the file from the last session is still good enough.
constexpr u32 MIN_NEW_BLOCKS = 200;
constexpr u32 MIN_NEW_PERCENT = 5;
// Has to be free after the blocks are loaded. Each of them takes about this much, besides its code.
constexpr size_t MIN_FREE_MEMORY = 12 * 1024 * 1024;
constexpr size_t MEMORY_PER_BLOCK = 350;
// The 3DS's file system gets other memory for reading and writing code, as nobody says that it
// takes executable memory.
constexpr size_t BUFFER_SIZE = 256 * 1024;
// For so much code at once, FlushCode() goes through its lines, as it does for a new block.
constexpr std::ptrdiff_t FLUSH_SIZE = 32 * 1024;

std::string GetNameInUse(const std::string& path)
{
  return path + ".tmp";
}

template <typename T>
void Append(std::vector<u8>* data, const T* values, size_t count)
{
  static_assert(std::is_trivially_copyable_v<T>);
  const u8* const bytes = reinterpret_cast<const u8*>(values);
  data->insert(data->end(), bytes, bytes + count * sizeof(T));
}

template <typename T>
void Take(std::span<const u8>* data, T* values, size_t count)
{
  static_assert(std::is_trivially_copyable_v<T>);
  std::memcpy(values, data->data(), count * sizeof(T));
  *data = data->subspan(count * sizeof(T));
}

template <typename T>
void Take(std::span<const u8>* data, std::vector<T>* values, size_t count)
{
  values->resize(count);
  Take(data, values->data(), count);
}

bool ReadCodeBytes(File::IOFile* file, std::span<u8> code)
{
  std::vector<u8> buffer(std::min(BUFFER_SIZE, code.size()));
  while (!code.empty())
  {
    const size_t size = std::min(BUFFER_SIZE, code.size());
    if (!file->ReadBytes(buffer.data(), size))
      return false;
    std::copy_n(buffer.begin(), size, code.begin());
    code = code.subspan(size);
  }
  return true;
}

// Writes a file, and waits for that at the end of the program.
struct Writer
{
  ~Writer() { Wait(); }
  void Wait()
  {
    if (thread.joinable())
      thread.join();
  }
  std::thread thread;
};
Writer s_writer;

bool WriteCodeBytes(File::IOFile* file, std::span<const u8> code)
{
  std::vector<u8> buffer(std::min(BUFFER_SIZE, code.size()));
  while (!code.empty())
  {
    const size_t size = std::min(BUFFER_SIZE, code.size());
    std::copy_n(code.begin(), size, buffer.begin());
    if (!file->WriteBytes(buffer.data(), size))
      return false;
    code = code.subspan(size);
  }
  return true;
}
}  // namespace

// The file begins with this. After it come the records, which are the Assumptions, what is known
// about returns, and the blocks; and then the code of the blocks.
struct JitArm11::CodeFileHeader
{
  u32 checksum = 0;  // of all that comes after it
  // The code is only right for sessions with the same values.
  struct Session
  {
    static constexpr u32 MAGIC = 0x3154494A;  // "JIT1"
    u32 magic = MAGIC;
    u32 build = 0;
    u32 region = 0;
    u32 region_size = 0;
    u32 routines_checksum = 0;
    u32 settings = 0;
    bool operator==(const Session&) const = default;
  };
  Session session;
  u32 num_assumptions = 0;
  u32 num_returns = 0;
  u32 num_blocks = 0;
  u32 records_size = 0;
  u32 code_size = 0;
  LiveSet live_after_return;
  CodeRing usual_code;
  CodeRing hot_code;
};

struct JitArm11::SavedReturn
{
  u32 address;
  LiveSet live;
};

struct JitArm11::CodeToSave
{
  CodeFileHeader header;
  std::vector<u8> records;
  std::span<const u8> code;
};

// Is followed by the arrays.
struct JitArm11::SavedBlock
{
  JitBlockData data;
  u32 num_links;
  u32 num_calls;
  u32 num_ranges;
};

std::string JitArm11::s_code_file;
u32 JitArm11::s_build = 0;

JitArm11::CodeFileHeader JitArm11::MakeCodeFileHeader() const
{
  u32 settings = 0;
  const auto add_setting = [&settings](bool value) { settings = settings << 1 | (value ? 1 : 0); };
  for (const auto& [member, config_info] : JIT_SETTINGS)
    add_setting(this->*member);
  add_setting(jo.enableBlocklink);
  add_setting(m_follows_convention);
  add_setting(m_catches_aborts);
  add_setting(m_has_pairs);
  static_assert(std::tuple_size_v<decltype(JIT_SETTINGS)> + 4 <= 32);

  CodeFileHeader header;
  header.session = {.build = s_build,
                    .region = static_cast<u32>(reinterpret_cast<uintptr_t>(m_full_region)),
                    .region_size = static_cast<u32>(m_full_region_size),
                    .routines_checksum = m_routines_checksum,
                    .settings = settings};
  return header;
}

// --- Before the game starts ---

void JitArm11::LoadCode()
{
  if (s_code_file.empty() || m_is_compatible || !File::Exists(s_code_file))
    return;
  const u64 start_time = Common::Timer::NowMs();
  if (!File::Rename(s_code_file, GetNameInUse(s_code_file)))
  {
    WARN_LOG_FMT(DYNA_REC, "JitArm11: can't rename {}", s_code_file);
    return;
  }
  // (It isn't the game's.)
  ClearCache();

  CodeFileHeader header;
  std::vector<u8> records;
  if (!ReadCode(&header, &records))
    return;

  std::span<const u8> rest = records;
  Take(&rest, &m_known_assumptions, header.num_assumptions);
  m_assumptions_changed = true;
  // What the code after calls uses, as far as these blocks know about it.
  m_live_after_return = header.live_after_return;
  m_more_after_return.clear();
  for (u32 i = 0; i < header.num_returns; ++i)
  {
    SavedReturn saved;
    Take(&rest, &saved, 1);
    m_more_after_return.emplace(saved.address, saved.live);
  }

  std::vector<JitBlock*> blocks;
  blocks.reserve(header.num_blocks);
  for (u32 i = 0; i < header.num_blocks; ++i)
  {
    SavedBlock saved;
    Take(&rest, &saved, 1);
    JitBlock& block = m_block_cache.AddKeptBlock(saved.data);
    Take(&rest, &block.linkData, saved.num_links);
    Take(&rest, &block.calls, saved.num_calls);
    for (u32 k = 0; k < saved.num_ranges; ++k)
    {
      std::array<u32, 2> range;
      Take(&rest, range.data(), range.size());
      block.physical_addresses.insert(range[0], range[1]);
    }
    m_runs[GetRunsIndex(block.effectiveAddress)].has_kept_block = true;
    blocks.push_back(&block);
  }

  const u8* const packed_code = m_usual_code.begin;
  m_usual_code = header.usual_code;
  m_hot_code = header.hot_code;
  PlaceCode(blocks, packed_code + header.code_size);
  m_num_loaded_blocks = header.num_blocks;
  NOTICE_LOG_FMT(DYNA_REC, "JitArm11: {} blocks from the last session, {} KiB of code, in {} ms",
                 blocks.size(), header.code_size / 1024, Common::Timer::NowMs() - start_time);
}

// The code goes to the start of the rings, in one piece.
bool JitArm11::ReadCode(CodeFileHeader* header, std::vector<u8>* records)
{
  File::IOFile file(GetNameInUse(s_code_file), "rb");
  if (!file.ReadArray(header, 1) || header->session != MakeCodeFileHeader().session ||
      header->code_size > m_full_region_size ||
      file.GetSize() != u64{sizeof(CodeFileHeader)} + header->records_size + header->code_size)
  {
    NOTICE_LOG_FMT(DYNA_REC, "JitArm11: the code in {} is from another build or other settings",
                   s_code_file);
    return false;
  }
  m_has_code_file = true;
  if (Common::CTR::GetFreeAppMemory() <
      header->records_size + header->num_blocks * MEMORY_PER_BLOCK + MIN_FREE_MEMORY)
  {
    NOTICE_LOG_FMT(DYNA_REC, "JitArm11: no memory for the {} blocks in {}", header->num_blocks,
                   s_code_file);
    return false;
  }
  records->resize(header->records_size);
  const std::span<u8> code(m_usual_code.begin, header->code_size);
  if (!file.ReadBytes(records->data(), records->size()) || !ReadCodeBytes(&file, code) ||
      GetFileChecksum(*header, *records, code) != header->checksum)
  {
    WARN_LOG_FMT(DYNA_REC, "JitArm11: {} is damaged", s_code_file);
    m_has_code_file = false;
    return false;
  }
  return true;
}

u32 JitArm11::GetFileChecksum(const CodeFileHeader& header, std::span<const u8> records,
                              std::span<const u8> code)
{
  constexpr size_t START = sizeof(header.checksum);
  u32 checksum =
      Common::ComputeCRC32(reinterpret_cast<const u8*>(&header) + START, sizeof(header) - START);
  checksum = Common::UpdateCRC32(checksum, records.data(), records.size());
  return Common::UpdateCRC32(checksum, code.data(), code.size());
}

// Moves the blocks' code to where it belongs. Now it's in one piece, in the same order.
void JitArm11::PlaceCode(std::span<JitBlock* const> blocks, const u8* packed_end)
{
  // None of them goes to where one of those before it still is.
  for (size_t i = blocks.size(); i-- > 0;)
  {
    u8* const code = blocks[i]->near_begin + sizeof(BlockHeader);
    const size_t size = static_cast<size_t>(blocks[i]->near_end - code);
    packed_end -= size;
    std::memmove(code, packed_end, size);
  }

  // The space between them was for blocks that weren't worth saving.
  auto next_block = blocks.begin();
  for (const CodeRing* const ring : {&m_usual_code, &m_hot_code})
  {
    for (const auto& [part_begin, part_end] : ring->GetUsedParts())
    {
      for (u8* begin = part_begin; begin != part_end;)
      {
        BlockHeader header{nullptr, part_end};
        if (next_block != blocks.end() && (*next_block)->near_begin < part_end)
        {
          header.next = (*next_block)->near_begin;
          if (header.next == begin)
          {
            header.block = *next_block++;
            const size_t size = static_cast<size_t>(header.block->near_end - begin);
            header.next = std::min(begin + Common::AlignUp(size, sizeof(BlockHeader)), part_end);
          }
        }
        *GetHeader(begin) = header;
        begin = header.next;
      }
      for (u8* begin = part_begin; begin != part_end;)
      {
        u8* const end = begin + std::min(FLUSH_SIZE, part_end - begin);
        FlushCode(begin, end);
        begin = end;
      }
    }
  }
  ASSERT(next_block == blocks.end());
}

// --- After it has ended ---

void JitArm11::SaveCode()
{
  if (s_code_file.empty() || m_is_compatible)
    return;
  const u32 min_new_blocks = std::max(MIN_NEW_BLOCKS, m_num_loaded_blocks * MIN_NEW_PERCENT / 100);
  const bool is_worth_it = m_num_new_blocks >= min_new_blocks;
  if (!m_has_code_file && !is_worth_it)
    return;

  std::string temporary_file = GetNameInUse(s_code_file);
  if (m_mmu.HasBadAccesses())
  {
    NOTICE_LOG_FMT(DYNA_REC, "JitArm11: the compiled code isn't kept, as the game has gone wrong");
    File::Delete(temporary_file, File::IfAbsentBehavior::NoConsoleWarning);
    return;
  }
  if (!is_worth_it)
  {
    if (!File::Rename(temporary_file, s_code_file))
      WARN_LOG_FMT(DYNA_REC, "JitArm11: can't rename {}", temporary_file);
    return;
  }

  CodeToSave code;
  if (!CollectCode(&code))
  {
    WARN_LOG_FMT(DYNA_REC, "JitArm11: no memory for saving the compiled code");
    File::Delete(temporary_file, File::IfAbsentBehavior::NoConsoleWarning);
    return;
  }
  WaitForCodeFile();
  s_writer.thread = std::thread([code = std::move(code), temporary_file = std::move(temporary_file),
                                 path = s_code_file]() mutable {
    Common::SetCurrentThreadName("Compiled code");
    if (!WriteCode(&code, temporary_file))
    {
      WARN_LOG_FMT(DYNA_REC, "JitArm11: can't write {}", temporary_file);
      File::Delete(temporary_file, File::IfAbsentBehavior::NoConsoleWarning);
    }
    else if (!File::Rename(temporary_file, path))
    {
      WARN_LOG_FMT(DYNA_REC, "JitArm11: can't rename {}", temporary_file);
    }
  });
}

void JitArm11::WaitForCodeFile()
{
  s_writer.Wait();
}

std::vector<JitBlock*> JitArm11::FindBlocksToSave() const
{
  std::vector<JitBlock*> blocks;
  ForEachHeader([&blocks](const BlockHeader* header) {
    if (header->block && header->block->can_be_kept)
      blocks.push_back(header->block);
  });
  return blocks;
}

// None of the code can be used after this.
bool JitArm11::CollectCode(CodeToSave* result)
{
  const std::vector<JitBlock*> blocks = FindBlocksToSave();

  CodeFileHeader& header = result->header;
  header = MakeCodeFileHeader();
  header.live_after_return = m_live_after_return;
  header.usual_code = m_usual_code;
  header.hot_code = m_hot_code;
  header.num_assumptions = static_cast<u32>(m_known_assumptions.size());
  header.num_returns = static_cast<u32>(m_more_after_return.size());
  header.num_blocks = static_cast<u32>(blocks.size());

  size_t records_size = m_known_assumptions.size() * sizeof(Assumptions) +
                        m_more_after_return.size() * sizeof(SavedReturn);
  for (const JitBlock* const block : blocks)
  {
    records_size += sizeof(SavedBlock) + block->linkData.size() * sizeof(JitBlock::LinkData) +
                    (block->calls.size() + 2 * GetNumRanges(*block)) * sizeof(u32);
  }
  if (Common::CTR::GetFreeAppMemory() < records_size + MIN_FREE_MEMORY / 4)
    return false;

  std::vector<u8>& records = result->records;
  records.reserve(records_size);
  Append(&records, m_known_assumptions.data(), m_known_assumptions.size());
  for (const auto& [address, live] : m_more_after_return)
  {
    const SavedReturn saved{address, live};
    Append(&records, &saved, 1);
  }
  u8* const code = m_usual_code.begin;
  u8* code_end = code;
  for (JitBlock* const block : blocks)
  {
    RestoreEntries(block);
    const SavedBlock saved{*block, static_cast<u32>(block->linkData.size()),
                           static_cast<u32>(block->calls.size()), GetNumRanges(*block)};
    Append(&records, &saved, 1);
    Append(&records, block->linkData.data(), block->linkData.size());
    Append(&records, block->calls.data(), block->calls.size());
    for (const auto& [begin, end] : block->physical_addresses)
    {
      const std::array<u32, 2> range{begin, end};
      Append(&records, range.data(), range.size());
    }

    const u8* const block_code = block->near_begin + sizeof(BlockHeader);
    const size_t size = static_cast<size_t>(block->near_end - block_code);
    std::memmove(code_end, block_code, size);
    code_end += size;
  }
  header.records_size = static_cast<u32>(records.size());
  header.code_size = static_cast<u32>(code_end - code);
  result->code = {code, header.code_size};
  return true;
}

// This runs on another thread.
bool JitArm11::WriteCode(CodeToSave* data, const std::string& path)
{
  const u64 start_time = Common::Timer::NowMs();
  CodeFileHeader& header = data->header;
  header.checksum = GetFileChecksum(header, data->records, data->code);

  File::CreateFullPath(path);
  File::IOFile file(path, "wb");
  if (!file.WriteArray(&header, 1) ||
      !file.WriteBytes(data->records.data(), data->records.size()) ||
      !WriteCodeBytes(&file, data->code) || !file.Close())
  {
    return false;
  }
  NOTICE_LOG_FMT(DYNA_REC, "JitArm11: {} blocks saved, {} KiB of code, in {} ms", header.num_blocks,
                 header.code_size / 1024, Common::Timer::NowMs() - start_time);
  return true;
}
