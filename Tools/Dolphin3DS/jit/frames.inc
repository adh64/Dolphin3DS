// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// (Part of harness.cpp.) What can be left out while nobody sees a frame, see
// Source/Core/Core/PowerPC/DrawCode.
//
// guest/frames.c, guest/scenes.c and guest/pictures.c are small games. They run in the interpreter,
// in the JIT, and in the JIT with frames that are skipped. They have to come to the same results
// each time, and all frames that are shown have to look the same. The names of their functions say
// which of them should be skipped.

using CallPath = DrawCode::CallRecord::Path;
using CallUse = DrawCode::CallRecord::Use;
using CallSite = DrawCode::CallRecord::CallSite;

struct Frame
{
  size_t start = 0;  // among all commands, in bytes
  u32 scene = 0;
  // The game has left out some of its drawing code.
  bool is_skipped = false;
  // For each draw: a checksum of its vertices, and another one with all settings too.
  std::vector<std::pair<u64, u64>> draws;
};

struct GraphicsCommands
{
  std::vector<Frame> frames;
  std::vector<u32> signals;
  const char* error = nullptr;
};

// The state is as the GPU has it after all of the commands.
static GraphicsCommands ReadCommands(const std::vector<u8>& data, CPState& state)
{
  memset((void*)&state, 0, sizeof state);
  GraphicsCommands result;
  std::map<u32, u32> settings;
  Frame frame;
  bool skips_next = false;
  bool is_random = false;
  const auto word = [&](size_t i) { return i + 4 <= data.size() ? Common::swap32(&data[i]) : 0; };
  const auto add = [](u64* checksum, u64 value) {
    *checksum = (*checksum ^ value) * 0x100000001B3;
  };
  for (size_t i = 0; i < data.size();)
  {
    const u8 command = data[i];
    size_t size = 1;
    if (command == 0x08)
    {
      size = 6;
      settings[0x20000 + data[i + 1]] = word(i + 2);
      state.LoadCPReg(data[i + 1], word(i + 2));
    }
    else if (command == 0x10)
    {
      const u32 count = (word(i + 1) >> 16) + 1, address = word(i + 1) & 0xFFFF;
      size = 5 + 4 * count;
      for (u32 k = 0; k < count; ++k)
        settings[address + k] = word(i + 5 + 4 * k);
    }
    else if (command == 0x61)
    {
      size = 5;
      const u32 reg = data[i + 1], value = word(i + 1) & 0xFFFFFF;
      if (reg == BPMEM_TRIGGER_EFB_COPY)
      {
        // Games send all matrices again for each frame.
        settings.erase(settings.begin(), settings.lower_bound(0x10000));
        result.frames.push_back(std::move(frame));
        frame = {.start = i + size, .is_skipped = std::exchange(skips_next, false)};
      }
      else if (reg == BPMEM_NEXT_FRAME)
        skips_next = value == u32(FrameSkip::NextFrame::Skip);
      else if (reg == BPMEM_PE_TOKEN_INT_ID)
        result.signals.push_back(value);
      else if (reg == 0x70)
        is_random = value != 0;
      else if (reg == 0x71)
        frame.scene = value;
      else
        settings[0x10000 + reg] = value;
    }
    else if (command == 0x40 || command >= 0x80)
    {
      size = 9;
      if (command != 0x40)
      {
        const VAT& format = state.vtx_attr[command & 7];
        size = 3 + (word(i + 1) >> 16) * VertexLoaderBase::GetVertexSize(state.vtx_desc, format);
      }
      u64 checksum = 0;
      for (size_t k = i; k < std::min(i + size, data.size()); ++k)
        add(&checksum, data[k]);
      u64 all = checksum;
      for (const auto& [setting, value] : settings)
        add(&all, u64{setting} << 32 | value);
      if (!is_random)
        frame.draws.emplace_back(checksum, all);
    }
    else if (command != 0)
    {
      result.error = "the commands make no sense";
      break;
    }
    if (i + size > data.size() && !result.error)
      result.error = "the last command isn't complete";
    i += size;
  }
  return result;
}

// The numbers in a program's symbol table are its functions' addresses.
static std::map<u32, std::string> ReadFunctionNames(const char* path)
{
  std::map<u32, std::string> names;
  FILE* const f = fopen(path, "rb");
  if (!f)
    return names;
  std::vector<u8> data;
  u8 part[65536];
  while (const size_t size = fread(part, 1, sizeof part, f))
    data.insert(data.end(), part, part + size);
  fclose(f);
  const auto at = [&](u32 offset) { return data.data() + offset; };
  const auto* const header = reinterpret_cast<const Elf32_Ehdr*>(at(0));
  const auto* const sections =
      reinterpret_cast<const Elf32_Shdr*>(at(Common::swap32(header->e_shoff)));
  for (u32 i = 0; i < Common::swap16(header->e_shnum); ++i)
  {
    if (Common::swap32(sections[i].sh_type) != SHT_SYMTAB)
      continue;
    const u8* const text =
        at(Common::swap32(sections[Common::swap32(sections[i].sh_link)].sh_offset));
    const auto* const symbols =
        reinterpret_cast<const Elf32_Sym*>(at(Common::swap32(sections[i].sh_offset)));
    for (u32 k = 0; k < Common::swap32(sections[i].sh_size) / sizeof(Elf32_Sym); ++k)
    {
      if (ELF32_ST_TYPE(symbols[k].st_info) == STT_FUNC)
      {
        names[Common::swap32(symbols[k].st_value)] =
            reinterpret_cast<const char*>(text) + Common::swap32(symbols[k].st_name);
      }
    }
  }
  return names;
}

// What LogRecording() has written, after draw-code.py or the test have got it out of the log.
struct Record
{
  u32 version = 1;
  u32 num_frames = DrawCode::CallRecord::MAX_FRAMES;
  bool is_incomplete = false;
  std::vector<CallPath> paths;
  std::vector<CallUse> uses;
  std::vector<CallSite> call_sites;

  DrawCode::DrawFunctions FindFunctions() const
  {
    const DrawCode::CallRecord::Recording recording{paths, uses, call_sites, num_frames,
                                                    is_incomplete};
    return {recording, !is_incomplete && num_frames == DrawCode::CallRecord::MAX_FRAMES,
            [](u32, u32) { return false; }};
  }
};
static std::optional<Record> ReadRecord(const std::vector<u8>& data)
{
  Record record;
  size_t position = 0;
  const auto number = [&] {
    u32 value = 0;
    for (u32 shift = 0; position < data.size(); shift += 7)
    {
      const u8 byte = data[position++];
      value |= u32(byte & 0x7F) << shift;
      if (!(byte & 0x80))
        break;
    }
    return value;
  };
  const auto difference = [&](u32 other) {
    const u32 value = number();
    return other + (value >> 1 ^ -(value & 1));
  };
  u32 num_paths = number();
  // (The first version began with this number, and there was always at least one.)
  if (num_paths == 0)
  {
    record.version = number();
    record.num_frames = number();
    record.is_incomplete = number() != 0;
    num_paths = number();
  }
  const u32 num_uses = number();
  if (num_paths == 0 || num_paths > 0x10000 || num_uses > 0x10000)
    return std::nullopt;
  CallPath path;
  for (u32 i = 0; i < num_paths; ++i)
  {
    path.function = difference(path.function / 4) * 4;
    path.parent = difference(path.parent);
    path.instructions = number();
    path.calls = number();
    path.thread = number();
    path.flags = number();
    // The first version didn't have the frames.
    if (record.version > 1)
    {
      path.frames = number();
      path.drawn_frames = number();
    }
    else
    {
      path.frames = path.calls >= 3 ? 7 : 1;
      path.drawn_frames = (path.flags & DrawCode::CallRecord::DRAWS) != 0 ? path.frames : 0;
    }
    path.side_effect = static_cast<DrawCode::CallRecord::SideEffect>(number());
    path.side_effect_pc = 0;
    if (path.side_effect != DrawCode::CallRecord::SideEffect::None)
      path.side_effect_pc = difference(path.function / 4) * 4;
    if (path.parent >= std::max(i, 1u))
      return std::nullopt;
    path.depth = path.parent == 0 ? 0 : record.paths[path.parent].depth + 1;
    record.paths.push_back(path);
  }
  CallUse use;
  for (u32 i = 0; i < num_uses; ++i)
  {
    use.from = difference(use.from);
    use.to = difference(use.to);
    use.also = difference(use.also);
    use.kind = static_cast<DrawCode::CallRecord::UseKind>(number());
    if (record.version > 1)
    {
      use.is_address = (u32(use.kind) & 1) != 0;
      use.kind = static_cast<DrawCode::CallRecord::UseKind>(u32(use.kind) >> 1);
    }
    use.word = difference(use.word);
    if (std::max({use.from, use.to, use.also}) >= num_paths)
      return std::nullopt;
    use.reader_pc = difference(record.paths[use.to].function / 4) * 4;
    record.uses.push_back(use);
  }
  if (position < data.size())
  {
    CallSite site;
    for (u32 count = number(); count != 0 && position < data.size(); --count)
    {
      site.return_address = difference(site.return_address / 4) * 4;
      site.path = difference(site.path);
      site.through_pointer = number() != 0;
      if (site.path >= num_paths)
        return std::nullopt;
      record.call_sites.push_back(site);
    }
  }
  if (position != data.size())
    return std::nullopt;
  return record;
}

class TextListener final : public Common::Log::LogListener
{
public:
  void Log(Common::Log::LogLevel, const char* text) override
  {
    if (g_log)
      *g_log += text;
  }
};

// The bytes that LogRecording() has compressed and written to this part of the log.
static std::vector<u8> FindRecord(std::string_view log)
{
  std::vector<u8> data;
  static constexpr std::string_view MARK = "Drawing code, data: ";
  for (size_t i = 0; (i = log.find(MARK, i)) != std::string_view::npos;)
  {
    u32 bits = 0, num_bits = 0;
    for (i += MARK.size(); i < log.size(); ++i)
    {
      const char c = log[i];
      const int digit = c >= 'A' && c <= 'Z' ? c - 'A' :
                        c >= 'a' && c <= 'z' ? c - 'a' + 26 :
                        c >= '0' && c <= '9' ? c - '0' + 52 :
                        c == '+'             ? 62 :
                        c == '/'             ? 63 :
                                               -1;
      if (digit < 0)
        break;
      bits = bits << 6 | digit;
      num_bits += 6;
      if (num_bits >= 8)
        data.push_back(u8(bits >> (num_bits -= 8)));
    }
  }
  // (From compress2() in system.cpp.)
  std::vector<u8> result;
  for (size_t i = 2; i + 5 <= data.size();)
  {
    const size_t size = data[i + 1] | data[i + 2] << 8;
    const bool is_last = data[i] != 0;
    i += 5;
    if (i + size > data.size())
      break;
    result.insert(result.end(), &data[i], &data[i] + size);
    i += size;
    if (is_last)
      break;
  }
  return result;
}

// Adds names to a description of functions.
static std::string AddNames(const std::string& text, const std::map<u32, std::string>& names)
{
  std::string result;
  for (size_t i = 0; i < text.size(); ++i)
  {
    result += text[i];
    const size_t start = text.find_last_not_of("0123456789abcdef", i) + 1;
    if (i + 1 - start != 8 || (i + 1 < text.size() && isxdigit(text[i + 1])))
      continue;
    const auto name = names.find(strtoul(text.substr(start, 8).c_str(), nullptr, 16));
    if (name != names.end())
      result += " " + name->second;
  }
  return result;
}

// What the names of functions say about them, and what the description may say then. Everything
// that one of the skipped functions calls is a part of it.
struct ExpectedKind
{
  std::string_view prefix;
  std::vector<std::string_view> kinds;
  bool Matches(std::string_view name) const { return name.starts_with(prefix); }
};
static const std::vector<ExpectedKind> EXPECTED_KINDS = {
    {"Draw", {"skipped", "part"}},
    {"PrepareThis", {"skipped (for this picture)", "part"}},
    {"PrepareNext", {"skipped (for the next picture)", "part"}},
    {"PrepareBoth", {"skipped (for both pictures)", "part"}},
    {"Keep", {"", "harmless", "draws", "sends"}},
};

// Whether it has found the right functions, and only those. Adds all that it has seen.
static std::string CheckRecord(std::string_view log, const std::map<u32, std::string>& names,
                               std::set<u32>* seen)
{
  const std::optional<Record> record = ReadRecord(FindRecord(log));
  if (!record)
    return "  can't read the record from the log\n";
  const std::string description = record->FindFunctions().Describe(0);
  if (getenv("SHOW"))
    printf("%s\n", AddNames(description, names).c_str());

  std::string errors;
  for (size_t i = 0; i < description.size();)
  {
    const size_t end = std::min(description.find('\n', i + 1), description.size());
    const std::string line = description.substr(i + 1, end - i - 1);
    i = end;
    u32 depth, address;
    float total, self;
    u32 calls;
    int kind_start = 0;
    if (sscanf(line.c_str(), " %u %x %f%% %f%% %ux%n", &depth, &address, &total, &self, &calls,
               &kind_start) != 5)
    {
      return "  can't read this: " + line + "\n";
    }
    const auto name = names.find(address);
    if (name == names.end())
      continue;
    seen->insert(address);
    std::string_view kind = std::string_view(line).substr(kind_start);
    kind = kind.substr(0, kind.find(':'));
    if (!kind.empty())
      kind.remove_prefix(1);  // the space
    for (const ExpectedKind& expected : EXPECTED_KINDS)
    {
      if (expected.Matches(name->second) && !std::ranges::contains(expected.kinds, kind))
        errors += "  wrong:" + AddNames(line, names) + "\n";
    }
  }
  return errors;
}

// The same for each time that it has learned something. And what mustn't run without something that
// others have prepared has to be found out as well.
static std::string CheckFunctions(const std::string& log, const std::map<u32, std::string>& names)
{
  std::string errors;
  std::set<u32> seen;
  static constexpr std::string_view MARK = "Boost: learning";
  for (size_t i = log.find(MARK); i != std::string::npos;)
  {
    const size_t next = log.find(MARK, i + 1);
    const std::string_view part = std::string_view(log).substr(i, next - i);
    // While the game loads something, there's nothing to learn.
    if (part.find("Boost: there are no frames") == std::string_view::npos)
      errors += CheckRecord(part, names, &seen);
    i = next;
  }
  for (const auto& [address, name] : names)
  {
    if (name.find(".cold") != std::string::npos)
      continue;
    if (!seen.contains(address) &&
        std::ranges::any_of(EXPECTED_KINDS, [&](const auto& kind) { return kind.Matches(name); }))
    {
      errors += "  never called: " + name + "\n";
    }
    char message[64];
    snprintf(message, sizeof message, "because %08x was called from somewhere else", address);
    if (name.starts_with("Guarded") && log.find(message) == std::string::npos)
      errors += "  never called from somewhere else: " + name + "\n";
  }
  return errors;
}

// In each scene, few draws may be left in frames that are skipped, at the latest after the time
// that it takes to learn something again. Adds the numbers to the text.
static std::string CheckScenes(const std::vector<Frame>& frames, const std::vector<Frame>& right,
                               bool learns, std::string* text)
{
  static constexpr double MAX_PERCENT = 25;
  static constexpr u32 LAST_FRAMES = 8;
  std::string errors;
  for (size_t end = frames.size(); end != 0;)
  {
    const u32 scene = frames[end - 1].scene;
    u32 count = 0;
    double percent = 0, last_percent = 0;
    for (; end != 0 && frames[end - 1].scene == scene; --end)
    {
      if (!frames[end - 1].is_skipped)
        continue;
      ++count;
      percent += frames[end - 1].draws.size() * 100.0 / right[end - 1].draws.size();
      if (count <= LAST_FRAMES)
        last_percent = percent / count;
    }
    if (count != 0)
      percent /= count;
    char part[64];
    snprintf(part, sizeof part, " %u/%.0f%%", count, percent);
    text->insert(0, part);
    if (count < LAST_FRAMES)
      errors += "only " + std::to_string(count) + " frames are skipped in scene ";
    else if ((learns ? last_percent : percent) > MAX_PERCENT)
      errors += "too much is still drawn in scene ";
    else
      continue;
    errors += std::to_string(scene) + "; ";
  }
  return errors;
}

// What the test does while the game runs, after how many frames, and where the game was in its
// commands then.
struct Action
{
  size_t frames;
  void (*run)();
  size_t position = 0;
};
static std::vector<Action> g_actions;
static size_t g_num_done = 0;
static size_t g_num_polls = 0;  // since the next action is due
static size_t g_num_searched_bytes = 0;

// The game reads something from an address that doesn't exist.
static void ReadNothing()
{
  constexpr u32 ADDRESS = 0x97654320;
  g_system->GetMMU().Read<u32>(ADDRESS);
}

static size_t CountCommandBytes()
{
  return g_gather.size() + (g_ppc->gather_pipe_ptr - g_ppc->gather_pipe_base_ptr);
}

static constexpr u32 FRAMES_PER_SECOND = 3;

static void OnFramePoll()
{
  // There's no video core that counts the frames. They end with these two commands, see
  // ShowPicture() in guest/graphics.inc.
  constexpr size_t SIZE = 10;
  for (; g_num_searched_bytes + SIZE <= g_gather.size(); ++g_num_searched_bytes)
  {
    const u8* const data = &g_gather[g_num_searched_bytes];
    if (data[0] == 0x61 && data[1] == BPMEM_EFB_ADDR && data[5] == 0x61 &&
        data[6] == BPMEM_TRIGGER_EFB_COPY)
    {
      ++FrameSkip::s_frames_drawn;
    }
  }
  // Each one comes a bit later in its frame than the one before.
  if (g_num_done == g_actions.size() || FrameSkip::s_frames_drawn < g_actions[g_num_done].frames ||
      g_num_polls++ < g_num_done)
  {
    return;
  }
  g_num_polls = 0;
  Action& action = g_actions[g_num_done++];
  action.position = CountCommandBytes();
  action.run();
}

// No frame may be skipped while it's off: from the first action on until the next one, and so on.
static std::string CheckActions(const std::vector<Frame>& frames)
{
  std::string errors;
  u32 num_frames = 0;
  for (size_t i = 0; i < g_num_done; i += 2)
  {
    const size_t end = i + 1 < g_num_done ? g_actions[i + 1].position : SIZE_MAX;
    // The next frame may have been decided already.
    bool is_first = true;
    for (const Frame& frame : frames)
    {
      if (frame.start <= g_actions[i].position || frame.start >= end ||
          std::exchange(is_first, false))
      {
        continue;
      }
      ++num_frames;
      if (frame.is_skipped)
        errors += "frame " + std::to_string(&frame - frames.data()) + " is skipped; ";
    }
  }
  if (num_frames == 0)
    errors += "there are no frames while it's off";
  return errors;
}

// If the game was frozen when it was stopped, less is skipped the next time.
static std::string CheckFrozenGame(const std::string& file, const std::string& knowledge,
                                   bool has_preparations)
{
  File::WriteStringToFile(file, knowledge);
  std::string errors;
  const auto run = [&](bool is_frozen, bool right_is_on, bool right_is_careful) {
    HarnessAccess::ResetSkipper(*g_jit);
    HarnessAccess::UpdateSkipper(*g_jit);
    DrawCode::Skipper::SetFrozen(is_frozen);
    HarnessAccess::ResetSkipper(*g_jit);
    std::string data;
    File::ReadFileToString(file, data);
    if (data.size() < 2 || data[0] != right_is_on || data[1] != right_is_careful)
      errors += "  frozen: it's wrong the next time\n";
  };
  run(false, true, false);
  run(true, has_preparations, has_preparations);
  if (has_preparations)
    run(true, false, true);
  return errors;
}

static bool RunFrames(const char* path)
{
  enum Mode
  {
    INTERPRETER,
    JIT,
    // After a few frames, it finds out what can be skipped.
    LEARNING,
    // It has done so before, and starts with what it knew at the end.
    KNOWING,
    // The same, but it's switched off and on again a few times.
    SWITCHING,
    // It was off at the end of that.
    OFF,
    // It's on again, but then the game uses addresses that don't exist. Any of the skipped
    // functions could be the reason, so it goes off. If there were some that prepare something,
    // it's more likely that it was one of those, so the others get another chance.
    FAILING,
    // It was on, but the file is from an older version. So it learns again after some time.
    UPDATED,
    NUM_MODES,
  };
  static constexpr const char* MODE_NAMES[NUM_MODES] = {
      "interpreter", "JIT", "learning", "knowing", "switching", "off", "failing", "updated"};
  struct Result
  {
    std::string text;
    GraphicsCommands commands;
    u64 ticks = 0;
    // For each scene, how many frames are skipped, and how much is still drawn in them.
    std::string skipped;
  };
  std::array<Result, NUM_MODES> results;
  const std::map<u32, std::string> names = ReadFunctionNames(path);
  const std::string folder = File::CreateTempDir();
  const std::string knowledge_file = folder + "/knowledge";
  std::string knowledge;
  std::string errors, log;
  g_log = &log;
  for (int mode = 0; mode < NUM_MODES; ++mode)
  {
    const auto add_error = [&](const std::string& error) {
      errors += std::string("  ") + MODE_NAMES[mode] + ": " + error + "\n";
    };
    HLE::g_test_hooks.clear();
    if (mode == SWITCHING)
    {
      File::ReadFileToString(knowledge_file, knowledge);
    }
    else if (mode == FAILING)
    {
      File::WriteStringToFile(knowledge_file, knowledge);
    }
    else if (mode == UPDATED)
    {
      // It takes a while until it learns something by itself.
      constexpr size_t MIN_FRAMES = 100;
      // Where the file has the version, after whether it's on and how well it works.
      constexpr size_t VERSION_POSITION = 8;
      if (results[JIT].commands.frames.size() < MIN_FRAMES || knowledge.size() <= VERSION_POSITION)
        break;
      std::string old_knowledge = knowledge;
      --old_knowledge[VERSION_POSITION];
      File::WriteStringToFile(knowledge_file, old_knowledge);
    }
    DrawCode::Skipper::SetFile(mode >= LEARNING ? knowledge_file : "");
    HarnessAccess::ResetSkipper(*g_jit);
    g_jit->ClearCache();
    memset(g_ram, 0, RAM_SIZE);
    InitGuest(0x0000A032);
    if (!LoadElf(path, &g_ppc->pc))
      return false;
    g_ppc->npc = g_ppc->pc;
    g_gather.clear();
    g_ppc->gpr[1] = 0x81700000;
    g_num_done = 0;
    g_num_polls = 0;
    g_num_searched_bytes = 0;
    g_actions.clear();
    const size_t log_start = log.size();
    const size_t num_frames = results[INTERPRETER].commands.frames.size();
    if (mode == LEARNING)
    {
      // LEARN=n says after how many percent of the frames.
      const char* const learn = getenv("LEARN");
      g_actions = {{num_frames * (learn ? atoi(learn) : 16) / 100, DrawCode::Skipper::Toggle}};
    }
    else if (mode == SWITCHING || mode == FAILING)
    {
      const size_t num_actions = mode == SWITCHING ? 5 : 2;
      for (size_t i = 1; i <= num_actions; ++i)
      {
        g_actions.push_back({num_frames * i / (num_actions + 1),
                             mode == SWITCHING ? DrawCode::Skipper::Toggle : ReadNothing});
      }
    }

    log += std::string("(") + MODE_NAMES[mode] + ")\n";
    FrameSkip::s_frames_drawn = 0;
    Result& result = results[mode];
    result.ticks = RunCore(mode != INTERPRETER);
    if (g_timeout)
      add_error("timeout");
    result.text.assign((const char*)g_ram + 0x3000, ReadGuest32(0x80002FFC));
    std::vector<u8> data = g_gather;
    data.insert(data.end(), (u8*)g_ppc->gather_pipe_base_ptr, (u8*)g_ppc->gather_pipe_ptr);
    CPState state;
    result.commands = ReadCommands(data, state);
    if (result.commands.error)
      add_error(result.commands.error);
    if (mode == INTERPRETER)
    {
      g_us_per_tick = result.commands.frames.size() * 1e6 / FRAMES_PER_SECOND / result.ticks;
      continue;
    }

    const Result& right = results[INTERPRETER];
    if (result.text != right.text)
      add_error("the result is " + result.text);
    if (result.commands.signals != right.commands.signals)
      add_error("the GPU's signals differ");
    const std::vector<Frame>& frames = result.commands.frames;
    const std::vector<Frame>& right_frames = right.commands.frames;
    if (frames.size() != right_frames.size() || right_frames.empty())
    {
      add_error(std::to_string(frames.size()) + " frames instead of " +
                std::to_string(right_frames.size()));
      continue;
    }
    for (size_t i = 0; i < frames.size(); ++i)
    {
      // Something may be missing in skipped frames, but nothing may be different.
      const Frame& frame = frames[i];
      const std::vector<std::pair<u64, u64>>& right_draws = right_frames[i].draws;
      size_t position = 0;
      std::string wrong;
      if (!frame.is_skipped && frame.draws.size() != right_draws.size())
        wrong = ", not all of it is there";
      for (size_t k = 0; k < frame.draws.size() && wrong.empty(); ++k, ++position)
      {
        const auto& draw = frame.draws[k];
        while (frame.is_skipped && position < right_draws.size() &&
               right_draws[position].first != draw.first)
        {
          ++position;
        }
        if (position >= right_draws.size() || right_draws[position].first != draw.first)
          wrong = ", draw " + std::to_string(k) + " has other vertices";
        else if (!frame.is_skipped && right_draws[position].second != draw.second)
          wrong = ", draw " + std::to_string(k) + " has other settings";
      }
      if (!wrong.empty())
      {
        add_error("frame " + std::to_string(i) + (frame.is_skipped ? " (skipped)" : "") +
                  " is wrong" + wrong + "; " + std::to_string(frame.draws.size()) + " of " +
                  std::to_string(right_draws.size()) + " draws");
      }
    }
    if (mode < LEARNING)
      continue;
    const bool is_on = mode == LEARNING || mode == KNOWING || mode == UPDATED;
    const DrawCode::State right_state = is_on           ? DrawCode::State::On :
                                        mode == FAILING ? DrawCode::State::Failed :
                                                          DrawCode::State::Off;
    if (DrawCode::Skipper::GetState() != right_state)
      add_error(is_on ? "nothing is skipped" : "it isn't off");
    if (std::ranges::any_of(frames, &Frame::is_skipped) != (mode != OFF))
      add_error(mode == OFF ? "frames are skipped" : "no frames are skipped");
    if (mode == FAILING)
    {
      // If only the first one was enough, the second one doesn't matter.
      if (log.find("only for drawing code from now on", log_start) != std::string::npos)
        g_actions.erase(g_actions.begin());
      g_num_done = 1;
    }
    if (mode == SWITCHING || mode == FAILING)
    {
      if (const std::string error = CheckActions(frames); !error.empty())
        add_error(error);
    }
    // (After an update, it depends on the length of the scenes when it learns them.)
    if (!is_on || mode == UPDATED)
      continue;
    if (const std::string error =
            CheckScenes(frames, right_frames, mode == LEARNING, &result.skipped);
        !error.empty())
    {
      add_error(error);
    }
  }
  const bool has_preparations = log.find("only for drawing code from now on") != std::string::npos;
  errors += CheckFrozenGame(knowledge_file, knowledge, has_preparations);
  g_log = nullptr;
  g_actions.clear();
  DrawCode::Skipper::SetFile("");
  File::DeleteDirRecursively(folder);
  errors += CheckFunctions(log, names);

  const size_t name_start = std::string_view(path).rfind('/') + 1;
  printf("%-28s %s %zu frames, ticks %llu/%llu", path + name_start,
         errors.empty() ? "ok  " : "FAIL", results[0].commands.frames.size(),
         (unsigned long long)results[INTERPRETER].ticks, (unsigned long long)results[JIT].ticks);
  printf(", skipped/with what's left:%s,%s\n", results[LEARNING].skipped.c_str(),
         results[KNOWING].skipped.c_str());
  if (const char* const file = getenv("LOG"))
    File::WriteStringToFile(file, log);
  if (!errors.empty())
  {
    // The log without the data.
    for (size_t i = 0; i < log.size();)
    {
      const size_t end = std::min(log.find('\n', i), log.size() - 1) + 1;
      if (const std::string line = log.substr(i, end - i);
          line.find("Drawing code, ") == std::string::npos && !line.starts_with(' '))
      {
        errors += "  log: " + line;
      }
      i = end;
    }
    fputs(errors.c_str(), stdout);
  }
  return errors.empty();
}

// jit frames ELF...
static int FramesMain(int argc, char** argv)
{
  using namespace Common::Log;
  LogManager::Init();
  LogManager* const log = LogManager::GetInstance();
  log->RegisterListener(LogListener::FILE_LISTENER, std::make_unique<TextListener>());
  log->EnableListener(LogListener::FILE_LISTENER, true);
  log->EnableListener(LogListener::CONSOLE_LISTENER, false);
  log->SetEnable(LogType::POWERPC, true);
  Config::SetCurrent(Config::Info<LogLevel>{{Config::System::Logger, "Options", "Verbosity"}, {}},
                     LogLevel::LWARNING);
  // (There's one about the addresses that don't exist.)
  Common::RegisterMsgAlertHandler(
      [](const char*, const char*, bool, Common::MsgType) { return true; });

  // A frame can be as long as a retrace or a few of them.
  g_ticks_per_second = 5'000'000;
  g_flush_gpu = [] { ReadCommands(g_gather, g_main_cp_state); };
  g_on_poll = OnFramePoll;
  FrameSkip::s_max_skip = 3;
  FrameSkip::s_max_picture_time_us = 1'000'000'000;
  if (g_irq_period == 0)
    g_irq_period = 20000;
  if (g_max_ticks == 0)
    g_max_ticks = 1'000'000'000;
  bool is_right = true;
  for (int i = 1; i < argc; ++i)
    is_right &= RunFrames(argv[i]);
  return !is_right;
}

// jit functions FILE [PERCENT]: what would be skipped, for a file from draw-code.py.
static int FunctionsMain(int argc, char** argv)
{
  std::vector<u8> data;
  if (FILE* const f = fopen(argv[1], "rb"))
  {
    for (int c; (c = fgetc(f)) != EOF;)
      data.push_back(u8(c));
    fclose(f);
  }
  const std::optional<Record> record = ReadRecord(data);
  if (!record)
  {
    printf("can't read %s\n", argv[1]);
    return 1;
  }
  const DrawCode::DrawFunctions functions = record->FindFunctions();
  const DrawCode::DrawFunctions::Percentages percentages = functions.GetPercentages();
  printf(
      "%zu paths, %zu uses, %zu places with calls; %.1f%% can be skipped, and %.1f%% that prepare "
      "something (this picture %.1f%%, next one %.1f%%, both %.1f%%)\n",
      record->paths.size(), record->uses.size(), record->call_sites.size(), percentages.drawing,
      percentages.GetPreparing(), percentages.preparing[1], percentages.preparing[2],
      percentages.preparing[3]);
  printf("%s\n", functions.Describe(argc > 2 ? atof(argv[2]) : 0.3f).c_str());
  return 0;
}
