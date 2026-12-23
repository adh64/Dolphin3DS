// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// (Part of harness.cpp.) What can be left out while nobody sees a frame, see
// Source/Core/Core/PowerPC/DrawCode.
//
// guest/frames.c is a small game. It runs in the interpreter, in the JIT, and in the JIT with
// frames that are skipped. It has to come to the same results each time, and all frames that are
// shown have to look the same. The names of its functions say which of them should be skipped.

using CallPath = DrawCode::CallRecord::Path;
using CallUse = DrawCode::CallRecord::Use;

struct Frame
{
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
        frame = {.is_skipped = std::exchange(skips_next, false)};
      }
      else if (reg == BPMEM_NEXT_FRAME)
        skips_next = value == u32(FrameSkip::NextFrame::Skip);
      else if (reg == BPMEM_PE_TOKEN_INT_ID)
        result.signals.push_back(value);
      else if (reg == 0x70)
        is_random = value != 0;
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

// What LogRecord() has written, after draw-code.py or the test have got it out of the log.
static bool ReadRecord(const std::vector<u8>& data, std::vector<CallPath>* paths,
                       std::vector<CallUse>* uses)
{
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
  const u32 num_paths = number(), num_uses = number();
  if (num_paths == 0 || num_paths > 0x10000 || num_uses > 0x10000)
    return false;
  CallPath path;
  for (u32 i = 0; i < num_paths; ++i)
  {
    path.function = difference(path.function / 4) * 4;
    path.parent = difference(path.parent);
    path.instructions = number();
    path.calls = number();
    path.thread = number();
    path.flags = number();
    path.side_effect = static_cast<DrawCode::CallRecord::SideEffect>(number());
    path.side_effect_pc = 0;
    if (path.side_effect != DrawCode::CallRecord::SideEffect::None)
      path.side_effect_pc = difference(path.function / 4) * 4;
    if (path.parent >= std::max(i, 1u))
      return false;
    path.depth = path.parent == 0 ? 0 : (*paths)[path.parent].depth + 1;
    paths->push_back(path);
  }
  CallUse use;
  for (u32 i = 0; i < num_uses; ++i)
  {
    use.from = difference(use.from);
    use.to = difference(use.to);
    use.also = difference(use.also);
    use.kind = static_cast<DrawCode::CallRecord::UseKind>(number());
    use.word = difference(use.word);
    if (std::max({use.from, use.to, use.also}) >= num_paths)
      return false;
    use.reader_pc = difference((*paths)[use.to].function / 4) * 4;
    uses->push_back(use);
  }
  return position == data.size();
}

static std::string g_log;
class TextListener final : public Common::Log::LogListener
{
public:
  void Log(Common::Log::LogLevel, const char* text) override { g_log += text; }
};

// The bytes that LogRecord() has compressed and written to the log.
static std::vector<u8> FindRecord()
{
  std::vector<u8> data;
  static constexpr std::string_view MARK = "Drawing code, data: ";
  for (size_t i = 0; (i = g_log.find(MARK, i)) != std::string::npos;)
  {
    u32 bits = 0, num_bits = 0;
    for (i += MARK.size(); i < g_log.size(); ++i)
    {
      const char c = g_log[i];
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

// Whether the right functions are skipped, and only those.
static std::string CheckFunctions(const std::map<u32, std::string>& names)
{
  std::vector<CallPath> paths;
  std::vector<CallUse> uses;
  if (!ReadRecord(FindRecord(), &paths, &uses))
    return "  can't read the record from the log\n";
  const std::string description = DrawCode::DrawFunctions(paths, uses).Describe(0);
  if (getenv("SHOW"))
    printf("%s\n", AddNames(description, names).c_str());

  std::string errors;
  std::set<u32> seen;
  for (size_t i = 0; i < description.size();)
  {
    const size_t end = std::min(description.find('\n', i + 1), description.size());
    const std::string line = description.substr(i + 1, end - i - 1);
    i = end;
    u32 depth, address;
    float total, self;
    u32 calls;
    char kind[16] = "";
    if (sscanf(line.c_str(), " %u %x %f%% %f%% %ux %15s", &depth, &address, &total, &self, &calls,
               kind) < 5)
    {
      return "  can't read this: " + line + "\n";
    }
    const auto name = names.find(address);
    if (name == names.end())
      continue;
    seen.insert(address);
    const bool is_skipped = !strcmp(kind, "skipped") || !strcmp(kind, "part");
    if (is_skipped ? name->second.starts_with("Keep") : name->second.starts_with("Draw"))
      errors += "  wrong:" + AddNames(line, names) + "\n";
  }
  for (const auto& [address, name] : names)
  {
    if ((name.starts_with("Draw") || name.starts_with("Keep")) && !seen.contains(address) &&
        name.find(".cold") == std::string::npos)
    {
      errors += "  never called: " + name + "\n";
    }
  }
  return errors;
}

static bool RunFrames(const char* path)
{
  enum Mode
  {
    INTERPRETER,
    JIT,
    SKIPPING,
    NUM_MODES,
  };
  struct Result
  {
    std::string text;
    GraphicsCommands commands;
    u64 ticks = 0;
  };
  std::array<Result, NUM_MODES> results;
  const std::map<u32, std::string> names = ReadFunctionNames(path);
  std::string errors;
  g_log.clear();
  for (int mode = 0; mode < NUM_MODES; ++mode)
  {
    HLE::g_test_hooks.clear();
    g_jit->ClearCache();
    memset(g_ram, 0, RAM_SIZE);
    InitGuest(0x0000A032);
    if (!LoadElf(path, &g_ppc->pc))
      return false;
    g_ppc->npc = g_ppc->pc;
    g_gather.clear();
    g_ppc->gpr[1] = 0x81700000;
    // After a few frames, unless LEARN=n says how many ticks to wait.
    const u64 start = g_system->GetCoreTiming().GetTicks();
    const char* const learn = getenv("LEARN");
    g_learn_at = mode != SKIPPING ? 0 :
                 learn            ? start + strtoul(learn, nullptr, 0) :
                                    start + results[JIT].ticks / 6;

    Result& result = results[mode];
    result.ticks = RunCore(mode != INTERPRETER);
    if (g_timeout)
      errors += "  timeout\n";
    result.text.assign((const char*)g_ram + 0x3000, ReadGuest32(0x80002FFC));
    std::vector<u8> data = g_gather;
    data.insert(data.end(), (u8*)g_ppc->gather_pipe_base_ptr, (u8*)g_ppc->gather_pipe_ptr);
    CPState state;
    result.commands = ReadCommands(data, state);
    if (result.commands.error)
      errors += std::string("  ") + result.commands.error + "\n";
    if (result.text != results[0].text)
      errors += "  another result: " + result.text;
    if (result.commands.signals != results[0].commands.signals)
      errors += "  the GPU's signals differ\n";
  }

  u32 num_skipped = 0;
  u64 num_draws = 0, num_all_draws = 0;
  const std::vector<Frame>& right = results[0].commands.frames;
  for (int mode = JIT; mode < NUM_MODES; ++mode)
  {
    const std::vector<Frame>& frames = results[mode].commands.frames;
    if (frames.size() != right.size() || right.empty())
    {
      errors += "  " + std::to_string(frames.size()) + " frames instead of " +
                std::to_string(right.size()) + "\n";
      continue;
    }
    for (size_t i = 0; i < frames.size(); ++i)
    {
      // Something may be missing in skipped frames, but nothing may be different.
      size_t position = 0;
      bool is_right = frames[i].is_skipped || frames[i].draws.size() == right[i].draws.size();
      for (const auto& draw : frames[i].draws)
      {
        while (frames[i].is_skipped && position < right[i].draws.size() &&
               right[i].draws[position].first != draw.first)
        {
          ++position;
        }
        is_right &= position < right[i].draws.size() &&
                    (frames[i].is_skipped || right[i].draws[position] == draw);
        ++position;
      }
      if (!is_right)
      {
        errors += "  frame " + std::to_string(i) + " is wrong, mode " + std::to_string(mode) +
                  ", " + std::to_string(frames[i].draws.size()) + " draws, right would be " +
                  std::to_string(right[i].draws.size()) + "\n";
      }
      if (frames[i].is_skipped)
      {
        ++num_skipped;
        num_draws += frames[i].draws.size();
        num_all_draws += right[i].draws.size();
      }
    }
  }
  if (DrawCode::Skipper::GetState() != DrawCode::State::Skipping)
    errors += "  nothing is skipped\n";
  else if (num_skipped < 10)
    errors += "  too few frames are skipped\n";
  errors += CheckFunctions(names);

  const size_t name_start = std::string_view(path).rfind('/') + 1;
  printf("%-28s %s %zu frames, %u skipped, with %.0f%% of their draws; %.1f%% of the code can be "
         "skipped, ticks %llu/%llu/%llu\n",
         path + name_start, errors.empty() ? "ok  " : "FAIL", right.size(), num_skipped,
         num_draws * 100.0 / std::max<u64>(num_all_draws, 1), DrawCode::Skipper::GetPercent(),
         (unsigned long long)results[0].ticks, (unsigned long long)results[1].ticks,
         (unsigned long long)results[2].ticks);
  if (const char* const file = getenv("LOG"))
  {
    if (FILE* const f = fopen(file, "w"))
    {
      fwrite(g_log.data(), 1, g_log.size(), f);
      fclose(f);
    }
  }
  if (!errors.empty())
  {
    // The log without the data.
    for (size_t i = 0; i < g_log.size();)
    {
      const size_t end = std::min(g_log.find('\n', i), g_log.size() - 1) + 1;
      if (const std::string line = g_log.substr(i, end - i);
          line.find("Drawing code, ") == std::string::npos)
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

  g_flush_gpu = [] { ReadCommands(g_gather, g_main_cp_state); };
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
  std::vector<CallPath> paths;
  std::vector<CallUse> uses;
  if (!ReadRecord(data, &paths, &uses))
  {
    printf("can't read %s\n", argv[1]);
    return 1;
  }
  const DrawCode::DrawFunctions functions(paths, uses);
  printf("%zu paths, %zu uses, %.1f%% can be skipped:\n", paths.size(), uses.size(),
         functions.GetPercent());
  for (const DrawCode::DrawFunctions::Function& function : functions.Get())
    printf(" %08x %.2f%%\n", function.address, function.percent);
  printf("%s\n", functions.Describe(argc > 2 ? atof(argv[2]) : 0.3f).c_str());
  return 0;
}
