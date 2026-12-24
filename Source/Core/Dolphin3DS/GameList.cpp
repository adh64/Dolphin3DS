// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/GameList.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/Align.h"
#include "Common/ChunkFile.h"
#include "Common/CommonTypes.h"
#include "Common/FileSearch.h"
#include "Common/FileUtil.h"
#include "Common/Hash.h"
#include "Common/StringUtil.h"
#include "Core/TimePlayed.h"
#include "DiscIO/Blob.h"
#include "DiscIO/Enums.h"
#include "DiscIO/Volume.h"
#include "DiscIO/WiiSaveBanner.h"
#include "Dolphin3DS/Storage.h"
#include "Dolphin3DS/UI/Screens.h"

namespace Dolphin3DS::GameList
{
namespace
{
// The cache file: this, then the games.
struct Header
{
  static constexpr u32 MAGIC = 0x31534C47;  // Another one if anything about the file changes.
  u32 magic;
  u32 checksum;  // of the games
};

std::string GetCachePath()
{
  return File::GetUserPath(D_CACHE_IDX) + "GameList.bin";
}

void DoState(PointerWrap& p, std::vector<Entry>& games)
{
  u32 num_games = static_cast<u32>(games.size());
  p.Do(num_games);
  games.resize(num_games);
  for (Entry& game : games)
  {
    p.Do(game.path);
    p.Do(game.size);
    p.Do(game.title);
    p.Do(game.maker);
    p.Do(game.country);
    p.Do(game.game_id);
    p.Do(game.platform);
    p.Do(game.banner.width);
    p.Do(game.banner.height);
    p.Do(game.banner.pixels);
  }
}

std::map<std::string, Entry> LoadCache()
{
  std::string file;
  Header header;
  if (!File::ReadFileToString(GetCachePath(), file) || file.size() < sizeof(header))
    return {};
  std::memcpy(&header, file.data(), sizeof(header));
  if (header.magic != Header::MAGIC ||
      header.checksum != Common::ComputeCRC32(std::string_view(file).substr(sizeof(header))))
  {
    return {};
  }

  std::vector<Entry> games;
  u8* data = reinterpret_cast<u8*>(file.data()) + sizeof(header);
  PointerWrap p(&data, file.size() - sizeof(header), PointerWrap::Mode::Read);
  DoState(p, games);
  std::map<std::string, Entry> cache;
  for (Entry& game : games)
    cache.emplace(game.path, std::move(game));
  return cache;
}

void SaveCache(std::vector<Entry>& games)
{
  u8* end = nullptr;
  PointerWrap measure(&end, 0, PointerWrap::Mode::Measure);
  DoState(measure, games);

  std::string file(sizeof(Header) + reinterpret_cast<uintptr_t>(end), '\0');
  u8* data = reinterpret_cast<u8*>(file.data()) + sizeof(Header);
  PointerWrap p(&data, file.size() - sizeof(Header), PointerWrap::Mode::Write);
  DoState(p, games);
  const Header header{.magic = Header::MAGIC,
                      .checksum =
                          Common::ComputeCRC32(std::string_view(file).substr(sizeof(Header)))};
  std::memcpy(file.data(), &header, sizeof(header));
  File::WriteStringToFile(GetCachePath(), file);
  // Earlier builds had this one.
  File::Delete(File::GetUserPath(D_CACHE_IDX) + "GameList.txt",
               File::IfAbsentBehavior::NoConsoleWarning);
}

std::string GetEnglish(const std::map<DiscIO::Language, std::string>& texts)
{
  if (const auto english = texts.find(DiscIO::Language::English); english != texts.end())
    return english->second;
  return texts.empty() ? std::string() : texts.begin()->second;
}

// A disc's title, banner and so on take about twenty small reads, and the SD card about a hundredth
// of a second for each. Most of them are close to each other.
class ReadAheadReader final : public DiscIO::BlobReader
{
public:
  explicit ReadAheadReader(std::unique_ptr<DiscIO::BlobReader> reader)
      : m_reader(std::move(reader)), m_data_size(m_reader->GetDataSize())
  {
  }

  DiscIO::BlobType GetBlobType() const override { return m_reader->GetBlobType(); }
  std::unique_ptr<DiscIO::BlobReader> CopyReader() const override
  {
    return std::make_unique<ReadAheadReader>(m_reader->CopyReader());
  }
  u64 GetRawSize() const override { return m_reader->GetRawSize(); }
  u64 GetDataSize() const override { return m_data_size; }
  DiscIO::DataSizeType GetDataSizeType() const override { return m_reader->GetDataSizeType(); }
  u64 GetBlockSize() const override { return m_reader->GetBlockSize(); }
  bool HasFastRandomAccessInBlock() const override
  {
    return m_reader->HasFastRandomAccessInBlock();
  }
  std::string GetCompressionMethod() const override { return m_reader->GetCompressionMethod(); }
  std::optional<int> GetCompressionLevel() const override
  {
    return m_reader->GetCompressionLevel();
  }
  bool SupportsReadWiiDecrypted(u64 offset, u64 size, u64 partition_data_offset) const override
  {
    return m_reader->SupportsReadWiiDecrypted(offset, size, partition_data_offset);
  }
  bool ReadWiiDecrypted(u64 offset, u64 size, u8* out, u64 partition_data_offset) override
  {
    return m_reader->ReadWiiDecrypted(offset, size, out, partition_data_offset);
  }

  bool Read(u64 offset, u64 size, u8* out) override
  {
    const u64 start = Common::AlignDown(offset, PIECE_SIZE);
    if (offset + size > std::min(start + PIECE_SIZE, m_data_size))
      return m_reader->Read(offset, size, out);

    auto piece = std::ranges::find(m_pieces, start, &Piece::start);
    if (piece == m_pieces.end())
    {
      std::vector<u8> data(std::min(PIECE_SIZE, m_data_size - start));
      if (!m_reader->Read(start, data.size(), data.data()))
        return m_reader->Read(offset, size, out);
      piece = m_pieces.begin() + m_next_piece;
      *piece = {.start = start, .data = std::move(data)};
      m_next_piece = (m_next_piece + 1) % m_pieces.size();
    }
    std::memcpy(out, piece->data.data() + (offset - start), size);
    return true;
  }

private:
  struct Piece
  {
    u64 start = UINT64_MAX;
    std::vector<u8> data;
  };

  static constexpr u64 PIECE_SIZE = 16 * 1024;

  const std::unique_ptr<DiscIO::BlobReader> m_reader;
  const u64 m_data_size;
  std::array<Piece, 4> m_pieces;
  size_t m_next_piece = 0;
};

Entry ReadGame(const std::string& path, u64 size)
{
  Entry game{.path = path, .size = size};
  std::string extension;
  SplitPath(path, nullptr, &game.title, &extension);
  Common::ToLower(&extension);
  if (extension == ".dol" || extension == ".elf")
  {
    game.platform = "DOL";
    return game;
  }

  std::unique_ptr<DiscIO::Volume> volume;
  if (std::unique_ptr<DiscIO::BlobReader> reader = DiscIO::CreateBlobReader(path))
    volume = DiscIO::CreateVolume(std::make_unique<ReadAheadReader>(std::move(reader)));
  if (!volume)
  {
    game.platform = "?";
    return game;
  }
  game.game_id = volume->GetGameID();
  game.platform = volume->GetVolumeType() == DiscIO::Platform::GameCubeDisc ? "GC" : "Wii";
  for (const std::string& title : {GetEnglish(volume->GetLongNames()), volume->GetInternalName()})
  {
    if (title.empty())
      continue;
    game.title = title;
    break;
  }
  game.maker = GetEnglish(volume->GetLongMakers());
  if (game.maker.empty())
    game.maker = DiscIO::GetCompanyFromID(volume->GetMakerID());
  if (const DiscIO::Country country = volume->GetCountry(); country != DiscIO::Country::Unknown)
    game.country = DiscIO::GetName(country, false);
  u32 width, height;
  game.banner.pixels = volume->GetBanner(&width, &height);
  game.banner.width = static_cast<int>(width);
  game.banner.height = static_cast<int>(height);
  return game;
}

// The names on the discs are often shortened, or all upper case. Dolphin comes with a list of
// better ones, with lines like "GSNE8P = Sonic Adventure 2: Battle".
void ImproveTitles(std::vector<Entry>& games)
{
  std::string titles;
  if (!Storage::MountBundledFiles() ||
      !File::ReadFileToString(File::GetSysDirectory() + "wiitdb-en.txt", titles))
  {
    return;
  }
  for (Entry& game : games)
  {
    if (game.game_id.empty())
      continue;
    const std::string key = '\n' + game.game_id + " = ";
    const size_t line = titles.find(key);
    if (line == titles.npos)
      continue;
    const size_t title = line + key.size();
    game.title =
        StripWhitespace(std::string_view(titles).substr(title, titles.find('\n', title) - title));
  }
}

// A Wii game's banner is in its save data, which it doesn't have before it has saved once.
bool FindWiiBanner(Entry* game)
{
  if (game->platform != "Wii" || !game->banner.IsEmpty() || game->game_id.size() < 4)
    return false;
  // The title ID of a game on a disc: 00010000, then the first four letters of its game ID.
  u64 title_id = 0x00010000;
  for (size_t i = 0; i < 4; ++i)
    title_id = title_id << 8 | static_cast<u8>(game->game_id[i]);
  const DiscIO::WiiSaveBanner banner(title_id);
  if (!banner.IsValid())
    return false;
  u32 width, height;
  game->banner.pixels = banner.GetBanner(&width, &height);
  game->banner.width = static_cast<int>(width);
  game->banner.height = static_cast<int>(height);
  return !game->banner.IsEmpty();
}
}  // namespace

std::vector<Entry> Scan(const std::string& directory,
                        const std::function<void(const std::string&)>& on_reading)
{
  static constexpr std::array<std::string_view, 10> EXTENSIONS{
      ".iso", ".gcm", ".ciso", ".gcz", ".rvz", ".wia", ".tgc", ".dol", ".elf", ".wbfs"};
  std::map<std::string, Entry> cache = LoadCache();
  const size_t cache_size = cache.size();

  std::vector<Entry> games;
  std::vector<Entry> new_games;
  for (const std::string& path : Common::DoFileSearch(directory, EXTENSIONS, true))
  {
    const u64 size = File::GetSize(path);
    const auto cached = cache.find(path);
    if (cached != cache.end() && cached->second.size == size && cached->second.platform != "?")
    {
      games.push_back(std::move(cached->second));
      continue;
    }
    on_reading(PathToFileName(path));
    new_games.push_back(ReadGame(path, size));
  }

  bool has_changed = !new_games.empty() || games.size() != cache_size;
  if (!new_games.empty())
    ImproveTitles(new_games);
  std::ranges::move(new_games, std::back_inserter(games));
  for (Entry& game : games)
    has_changed |= FindWiiBanner(&game);
  std::ranges::sort(games, Common::CaseInsensitiveLess{}, &Entry::title);
  if (has_changed)
    SaveCache(games);

  const TimePlayed time_played;
  for (Entry& game : games)
  {
    if (!game.banner.IsEmpty())
      game.small_banner = UI::Scale(game.banner, UI::SMALL_BANNER_WIDTH, UI::SMALL_BANNER_HEIGHT);
    if (!game.game_id.empty())
    {
      game.minutes_played = static_cast<int>(
          std::chrono::floor<std::chrono::minutes>(time_played.GetTimePlayed(game.game_id))
              .count());
    }
  }
  return games;
}
}  // namespace Dolphin3DS::GameList
