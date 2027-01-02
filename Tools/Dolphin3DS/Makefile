# Copyright 2026 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later

# Builds the test programs of Dolphin3DS, which run on a PC. README.md says what each of them checks
# and what has to be installed.
#
#   make -j8            all programs, into build-tests/bin of the repository
#   make -j8 gpu jit    only these
#
# To test another source tree, set SOURCE. To build in another folder, set OUT.

HERE := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
SOURCE ?= $(abspath $(HERE)/../..)
OUT ?= $(SOURCE)/build-tests
DEVKITPRO ?= /opt/devkitpro

# The commit with Dolphin as it was before the port. Some tests compare its code with today's.
ORIGINAL_REPOSITORY ?= $(abspath $(HERE)/../..)
ORIGINAL_COMMIT ?= 97769b81

# The 3DS libraries whose sources the GPU test is built with.
LIBCTRU ?= $(OUT)/libctru
LIBCTRU_VERSION := v2.7.0
CITRO3D ?= $(OUT)/citro3d
CITRO3D_VERSION := v1.7.1

CORE := $(SOURCE)/Source/Core
EXTERNALS := $(SOURCE)/Externals
ORIGINAL := $(OUT)/original

INCLUDES := -I$(HERE) -I$(CORE) \
  $(addprefix -I$(EXTERNALS)/, fmt/fmt/include picojson expr/include mbedtls/include \
    enet/enet/include SFML/SFML/include pugixml/pugixml/src minizip-ng/minizip-ng FatFs LZO \
    imgui/imgui implot/implot zlib-ng)
COMMON_FLAGS := -std=c++23 -O2 -g1 -w -fno-strict-aliasing -ffunction-sections -fdata-sections \
  -D_DEFAULT_SOURCE -D_GNU_SOURCE -DFMT_HEADER_ONLY -DDATA_DIR=\"/tmp/\" \
  -DSYS_DIRECTORY=\"$(SOURCE)/Data/Sys\" -DROMFS_DIRECTORY=\"$(SOURCE)/Data\" -DDEFAULT_ELF=\"$(SOURCE)/build-3ds/Binaries/Dolphin3DS.elf\"
# Most programs are 32-bit ones like the 3DS's, so that structures look the same and generated code can
# use the addresses of the PC. (Only the 64-bit compiler's folder has some of the kernel's headers.)
FLAGS_32 := $(COMMON_FLAGS) -m32 -msse2 -mfpmath=sse -D_ARCH_32=1 -D_M_GENERIC=1 \
  -idirafter /usr/include/x86_64-linux-gnu
FLAGS_64 := $(COMMON_FLAGS) -D_ARCH_64=1 -D_M_X86_64=1
LINK_32 := -m32 -no-pie

# With this in its flags, a program gets the code that is only there on a 3DS.
ON_3DS := -D__3DS__

comma := ,

PROGRAMS :=
all:

# $(call program,NAME,SOURCES,COMPILER FLAGS,LINKER FLAGS,MORE OBJECTS)
#
# The sources are given without .cpp. Their names start in Source/Core, or with ./ in this folder, with
# original/ in the Source/Core from before the port, and with patched/ in the folder of files that
# are changed for the test.
define program
objects-$(1) := $$(patsubst %,$$(OUT)/$(1)/%.o,$$(patsubst ./%,test/%,$(2)))
$$(OUT)/$(1)/test/%.o: $$(HERE)/%.cpp
	@mkdir -p $$(@D)
	$$(CXX) $(3) $$(INCLUDES) -MMD -MP -c $$< -o $$@
$$(OUT)/$(1)/original/%.o: $$(ORIGINAL)/%.cpp
	@mkdir -p $$(@D)
	$$(CXX) $(3) $$(INCLUDES) -MMD -MP -c $$< -o $$@
$$(OUT)/$(1)/patched/%.o: $$(OUT)/$(1)/patched/%.cpp
	$$(CXX) $(3) $$(INCLUDES) -MMD -MP -c $$< -o $$@
$$(OUT)/$(1)/%.o: $$(CORE)/%.cpp
	@mkdir -p $$(@D)
	$$(CXX) $(3) $$(INCLUDES) -MMD -MP -c $$< -o $$@
$$(OUT)/bin/$(1): $$(objects-$(1)) $(5)
	@mkdir -p $$(@D)
	$$(CXX) $(4) -o $$@ $$^ -Wl,--gc-sections -Wl,--unresolved-symbols=ignore-all -lpthread
$(1): $$(OUT)/bin/$(1)
PROGRAMS += $(1)
-include $$(objects-$(1):.o=.d)
endef

# Parts of Dolphin that several programs use.
COMMON := CommonFuncs Config/Config Config/ConfigInfo Config/Layer Debug/MemoryPatches \
  Debug/Watches FileUtil FloatUtils GekkoDisassembler GenericCPUDetect Hash IOFile IniFile \
  JitRegister LazyMemoryRegionBitSet Logging/ConsoleListenerNix Logging/LogManager MemArenaCTR MsgHandler StringUtil \
  SymbolDB Thread Timer
COMMON_OBJECTS := $(patsubst %,$(OUT)/common/%.o,$(COMMON))
$(OUT)/common/%.o: $(CORE)/Common/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(FLAGS_32) $(ON_3DS) $(INCLUDES) -MMD -MP -c $< -o $@
-include $(COMMON_OBJECTS:.o=.d)

VERTEX_LOADER := $(addprefix VideoCommon/, CPMemory VertexLoader VertexLoaderBase \
  VertexLoader_Color VertexLoader_Normal VertexLoader_Position VertexLoader_TextCoord)
CODE_EMITTER := $(addprefix Core/PowerPC/JitArm11/, Arm11Emitter Arm11Scheduler)

# ---- The JIT ----

JIT_PATCHED := $(OUT)/jit/patched
JIT_HEADERS := $(addprefix $(JIT_PATCHED)/Core/, PowerPC/JitArm11/JitArm11.h \
  PowerPC/JitArm11/SampleClock.h HW/SystemTimers.h PowerPC/Interpreter/Interpreter_FPUtils.h) \
  $(JIT_PATCHED)/Common/CTR/Worker.h
$(JIT_PATCHED)/%: $(CORE)/% $(HERE)/jit/patch.py
	@mkdir -p $(@D)
	python3 $(HERE)/jit/patch.py $< $@

JIT_CORE := $(addprefix Core/, CPUThreadConfigCallback Config/MainSettings \
    Debugger/BranchWatch Debugger/PPCDebugInterface HW/CPU HW/MMIO) \
  $(addprefix Core/PowerPC/, BadAccessLog BreakPoints ConditionRegister ExceptionHistory Expression \
    JitCommon/JitBase JitCommon/JitCache JitInterface PPCAnalyst PPCCache PPCSymbolDB PPCTables \
    PowerPC) \
  $(addprefix Core/PowerPC/DrawCode/, CallRecord CommandReader DrawFunctions FrameRecorder \
    FrameRecorder_Plain GameKnowledge RecordDump Skipper) \
  $(addprefix Core/PowerPC/Interpreter/Interpreter, _Branch _Integer _LoadStore \
    _LoadStorePaired _Paired _SystemRegisters _Tables) Core/PowerPC/Interpreter/Interpreter
# (JitArm11Memory.cpp is the part for the 3DS's memory. harness.cpp has its own, and its own list of
# known loops. And system.cpp has a clock that goes with the game.)
JIT_FILES := $(patsubst $(CORE)/%.cpp,%,$(filter-out %/JitArm11Memory.cpp %/KnownLoops.cpp, \
  $(wildcard $(CORE)/Core/PowerPC/JitArm11/*.cpp)))
$(eval $(call program,jit,$(JIT_CORE) $(JIT_FILES) $(VERTEX_LOADER) patched/Core/CoreTiming \
  patched/Core/HW/Memmap patched/Core/PowerPC/Interpreter/Interpreter_FloatingPoint \
  patched/Core/PowerPC/MMU ./jit/harness ./jit/system ./libraries/zlib, \
  -I$(JIT_PATCHED) $(FLAGS_32) $(ON_3DS) -D_FILE_OFFSET_BITS=64 -fno-exceptions,$(LINK_32), \
  $(filter-out %/Timer.o,$(COMMON_OBJECTS))))
$(objects-jit): | $(JIT_HEADERS)

# The PowerPC programs that it runs.
.PHONY: guest-programs
guest-programs:
	$(HERE)/jit/guest/build.sh $(OUT)/guest-programs

# ---- Video ----

$(eval $(call program,vertices,$(VERTEX_LOADER) $(CODE_EMITTER) \
  $(addprefix VideoBackends/Software/, CTRVertex CTRVertexCopy Clipper SetupUnit TransformUnit) \
  $(addprefix VideoCommon/, BPMemory IndexGenerator XFMemory) ./arm/armcode ./vertices/test_vertices, \
  -I$(HERE)/arm/include $(FLAGS_32) -fno-exceptions,$(LINK_32)))

LIBRARY_FLAGS := -m32 -msse2 -mfpmath=sse -O2 -g1 -w -D__3DS__ -I$(HERE)/libraries
LIBRARY_OBJECTS := $(patsubst %,$(OUT)/libctru-objects/%.o, gpu gx shaderProgram shbin) \
  $(patsubst %,$(OUT)/citro3d-objects/%.o, attribs base buffers drawArrays drawElements effect \
    framebuffer immediate renderqueue texenv texture uniforms)
$(LIBCTRU)/libctru/include/3ds.h:
	git clone --quiet --depth 1 --branch $(LIBCTRU_VERSION) https://github.com/devkitPro/libctru $(LIBCTRU)
$(CITRO3D)/include/citro3d.h:
	git clone --quiet --depth 1 --branch $(CITRO3D_VERSION) https://github.com/devkitPro/citro3d $(CITRO3D)
$(OUT)/libctru-objects/%.o: $(LIBCTRU)/libctru/include/3ds.h
	@mkdir -p $(@D)
	$(CC) $(LIBRARY_FLAGS) -I$(LIBCTRU)/libctru/include -c $(LIBCTRU)/libctru/source/gpu/$*.c -o $@
$(OUT)/citro3d-objects/%.o: $(CITRO3D)/include/citro3d.h $(LIBCTRU)/libctru/include/3ds.h
	@mkdir -p $(@D)
	$(CC) $(LIBRARY_FLAGS) -I$(CITRO3D)/include -I$(LIBCTRU)/libctru/include -c $(CITRO3D)/source/$*.c -o $@

$(eval $(call program,gpu,$(VERTEX_LOADER) $(CODE_EMITTER) Common/CTR/Assistant Core/HW/MemoryChanges \
  $(addprefix VideoBackends/Software/, CTRGPU CTRGPUDraw CTRGPUKept CTRGPUReport CTRGPUState CTRGPUTev \
    CTRGPUTextures CTRGPUWatchdog CTRVertex CTRVertexCopy Clipper SWBoundingBox SWEfbInterface SetupUnit \
    Tev TextureSampler TransformUnit) \
  $(addprefix VideoCommon/, BPFunctions BPMemory IndexGenerator PixelShaderManager \
    TextureDecoder_Common TextureDecoder_Generic XFMemory) \
  Dolphin3DS/GpuQueue ./arm/armcode ./gpu/pica ./gpu/test_gpu, \
  -I$(HERE)/gpu/include -I$(HERE)/arm/include -I$(HERE)/libraries $(FLAGS_32) -fno-exceptions \
    -I$(CITRO3D)/include \
    -I$(LIBCTRU)/libctru/include,$(LINK_32),$(LIBRARY_OBJECTS)))
$(objects-gpu): | $(CITRO3D)/include/citro3d.h $(LIBCTRU)/libctru/include/3ds.h

$(OUT)/copies/copy_formats.inc: $(CORE)/VideoBackends/Software/CTRGPUCopies.cpp
	@mkdir -p $(@D)
	sed -n '/^\/\/ Which part of an EFB pixel goes to the colour/,/^\/\/ An entry for a copy of/p' $< > $@
$(eval $(call program,copies,$(addprefix VideoCommon/, BPMemory TextureDecoder_Common \
  TextureDecoder_Generic) ./copies/test_copies, \
  $(FLAGS_32) -fno-exceptions -I$(OUT)/copies -idirafter $(LIBCTRU)/libctru/include,$(LINK_32)))
$(objects-copies): | $(OUT)/copies/copy_formats.inc $(LIBCTRU)/libctru/include/3ds.h

COMMAND_READER := $(VERTEX_LOADER) Core/HW/MemoryChanges $(addprefix VideoCommon/, BPMemory BPStructs \
  DirectCommands Fifo GeometryShaderManager OpcodeDecoding PixelShaderManager TMEM TextureDecoder_Common \
  VertexLoaderManager XFMemory XFStateManager XFStructs)
$(eval $(call program,commands,$(COMMAND_READER) ./commands/stubs \
  ./commands/test_commands,-I$(HERE)/commands/include $(FLAGS_32),$(LINK_32)))

$(eval $(call program,ahead,$(COMMAND_READER) $(addprefix VideoCommon/, AsyncRequests \
    CommandProcessor PixelEngine) \
  $(addprefix Core/, CPUThreadConfigCallback Config/GraphicsSettings Config/MainSettings CoreTiming \
    HW/GPFifo HW/MMIO HW/ProcessorInterface) \
  ./ahead/stubs ./ahead/test_ahead,$(FLAGS_32) $(ON_3DS),$(LINK_32), \
  $(filter-out %/MsgHandler.o %/LogManager.o,$(COMMON_OBJECTS))))

$(eval $(call program,frameskip,./frameskip/test_frameskip,$(FLAGS_64),))

# ---- Timed events, IOS and the FIFO, against the code from before the port ----

ORIGINAL_FILES := AudioCommon/Mixer.cpp AudioCommon/Mixer.h \
  $(addprefix Core/, CoreTiming.cpp CoreTiming.h DSP/DSPAccelerator.cpp \
    DSP/DSPAccelerator.h) \
  $(foreach name, AudioInterface DSP DVD/DVDInterface GPFifo ProcessorInterface SystemTimers \
      VideoInterface, Core/HW/$(name).cpp Core/HW/$(name).h) \
  Core/HW/DSPHLE/UCodes/AXVoice.h Core/IOS/Device.h Core/IOS/IOS.cpp Core/IOS/IOS.h \
  Core/IOS/Network/KD/NetKDRequest.h \
  $(foreach name, BTEmu WiimoteDevice, $(addprefix Core/IOS/USB/Bluetooth/$(name), .cpp .h)) \
  VideoCommon/CommandProcessor.cpp VideoCommon/CommandProcessor.h
# (This file has the list of them.)
$(ORIGINAL)/done: $(HERE)/original.patch $(HERE)/Makefile
	@mkdir -p $(sort $(dir $(addprefix $(ORIGINAL)/,$(ORIGINAL_FILES))))
	for file in $(ORIGINAL_FILES); do \
	  git -C $(ORIGINAL_REPOSITORY) show $(ORIGINAL_COMMIT):Source/Core/$$file > $(ORIGINAL)/$$file || exit 1; \
	done
	patch --quiet --directory=$(ORIGINAL) --strip=1 < $<
	touch $@
$(addprefix $(ORIGINAL)/,$(ORIGINAL_FILES)): $(ORIGINAL)/done ;

TIMING := $(addprefix Core/, CoreTiming HW/AudioInterface HW/DSP HW/ProcessorInterface \
  HW/SystemTimers HW/VideoInterface)
TIMING_REST := $(addprefix Core/, CPUThreadConfigCallback Config/GraphicsSettings \
  Config/MainSettings HW/MMIO) $(addprefix ./timing/, active_config stubs sysconf test_timing)
TIMING_DISC := Core/HW/DVD/DVDInterface
TIMING_PATCHED := $(OUT)/timing/patched
$(TIMING_PATCHED)/%: $(CORE)/% $(HERE)/jit/patch.py
	@mkdir -p $(@D)
	python3 $(HERE)/jit/patch.py $< $@
$(eval $(call program,timing,$(TIMING) $(TIMING_DISC) Core/HW/StreamADPCM $(TIMING_REST), \
  -I$(TIMING_PATCHED) $(FLAGS_32) $(ON_3DS) -DNEW_CODE,$(LINK_32),$(COMMON_OBJECTS)))
$(objects-timing): | $(TIMING_PATCHED)/Core/PowerPC/JitArm11/SampleClock.h
$(eval $(call program,timing-original,$(addprefix original/,$(TIMING) $(TIMING_DISC)) \
  Core/HW/StreamADPCM $(TIMING_REST),-I$(ORIGINAL) $(FLAGS_32) $(ON_3DS),$(LINK_32), \
  $(COMMON_OBJECTS)))
$(objects-timing-original): | $(ORIGINAL)/done

IOS := $(TIMING) $(addprefix Core/IOS/USB/Bluetooth/, BTEmu WiimoteDevice)
IOS_REST := $(filter-out ./timing/test_timing,$(TIMING_REST)) ./ios/kernel ./ios/test_ios \
  $(addprefix Core/, HW/WII_IPC IOS/Device IOS/USB/Common IOS/USB/USBV0 IOS/VersionInfo)
$(eval $(call program,ios,$(IOS) $(IOS_REST),$(FLAGS_32) $(ON_3DS) -DWITH_IOS, \
  $(LINK_32),$(COMMON_OBJECTS)))
$(eval $(call program,ios-original,$(addprefix original/,$(IOS)) $(IOS_REST), \
  -I$(ORIGINAL) $(FLAGS_32) $(ON_3DS) -DWITH_IOS,$(LINK_32),$(COMMON_OBJECTS)))
$(objects-ios-original): | $(ORIGINAL)/done

FIFO := Core/HW/GPFifo VideoCommon/CommandProcessor
FIFO_REST := Core/HW/MMIO Core/HW/ProcessorInterface ./fifo/stubs ./fifo/test_fifo
$(eval $(call program,fifo,$(FIFO) $(FIFO_REST), \
  $(FLAGS_32) $(ON_3DS) -DNEW_CODE -DLIMIT=GPFifo::GATHER_PIPE_BATCH_SIZE,$(LINK_32), \
  $(COMMON_OBJECTS)))
$(eval $(call program,fifo-original,$(addprefix original/,$(FIFO)) $(FIFO_REST), \
  -I$(ORIGINAL) $(FLAGS_32) $(ON_3DS) -DLIMIT=32,$(LINK_32),$(COMMON_OBJECTS)))
$(objects-fifo-original): | $(ORIGINAL)/done

# ---- Sound ----

$(eval $(call program,mixer,$(patsubst $(CORE)/%.cpp,%,$(wildcard $(CORE)/Core/HW/DSPHLE/UCodes/*.cpp)) \
  Common/IOFile Common/Timer Core/DSP/DSPAccelerator Core/HW/DSPHLE/DSPHLE \
  Core/HW/DSPHLE/MailHandler ./mixer/stubs ./mixer/test_mixer,$(FLAGS_64) $(ON_3DS) -fwrapv))

# Today's mixer for the sound output, and the one from before the port, as it is on a PC.
OUTPUT_FLAGS := $(FLAGS_32) $(ON_3DS)
OUTPUT_ORIGINAL := -I$(ORIGINAL) -DMixer=OriginalMixer -DFUNCTION=MakeOriginalSide
OUTPUT_OBJECTS := $(OUT)/output/original-mixer.o $(OUT)/output/original-side.o
$(OUT)/output/original-mixer.o: $(ORIGINAL)/AudioCommon/Mixer.cpp
	@mkdir -p $(@D)
	$(CXX) $(OUTPUT_ORIGINAL) $(OUTPUT_FLAGS) $(INCLUDES) -MMD -MP -c $< -o $@
$(OUT)/output/original-side.o: $(HERE)/output/side.cpp | $(ORIGINAL)/done
	@mkdir -p $(@D)
	$(CXX) $(OUTPUT_ORIGINAL) $(OUTPUT_FLAGS) $(INCLUDES) -MMD -MP -c $< -o $@
$(eval $(call program,output,AudioCommon/Mixer AudioCommon/TimeStretcher Core/Config/MainSettings \
  $(addprefix ./output/, side stubs test_output),$(OUTPUT_FLAGS) -DFUNCTION=MakeNewSide, \
  $(LINK_32),$(OUTPUT_OBJECTS) $(COMMON_OBJECTS)))
-include $(OUTPUT_OBJECTS:.o=.d)

# The code for one voice is compiled for the GameCube and for the Wii: as it was before the port, as it is
# now, and as it is now with the ARM11's instructions written out in arm_acle.h.
VOICE_FLAGS := -I$(HERE)/voices/include $(FLAGS_32) -fwrapv
$(OUT)/voices/original-gc.o: VOICE := -I$(ORIGINAL) -DDSP=OriginalDSP -DAX_GC -DFUNCTION=OriginalGC
$(OUT)/voices/original-wii.o: VOICE := -I$(ORIGINAL) -DDSP=OriginalDSP -DAX_WII -DFUNCTION=OriginalWii
$(OUT)/voices/original-accelerator.o: VOICE := -I$(ORIGINAL) -DDSP=OriginalDSP
$(OUT)/voices/%-gc.o: VOICE = -DNEW_CODE -DAX_GC -DFUNCTION=NewGC
$(OUT)/voices/%-wii.o: VOICE = -DNEW_CODE -DAX_WII -DFUNCTION=NewWii
ARM11_INSTRUCTIONS := -I$(HERE)/voices/include_arm -D__ARM_FEATURE_SIMD32 -D__ARM_FEATURE_DSP \
  -D__ARM_FEATURE_SAT
$(OUT)/voices/arm11-%.o: VOICE_FLAGS += $(ARM11_INSTRUCTIONS)
VOICE_OBJECTS := $(foreach code, original plain arm11,$(foreach part, gc wii accelerator, \
  $(OUT)/voices/$(code)-$(part).o))
$(filter %-gc.o %-wii.o,$(VOICE_OBJECTS)): $(HERE)/voices/voice.cpp | $(ORIGINAL)/done
	@mkdir -p $(@D)
	$(CXX) $(VOICE_FLAGS) $(VOICE) $(INCLUDES) -MMD -MP -c $< -o $@
$(OUT)/voices/original-accelerator.o: $(ORIGINAL)/Core/DSP/DSPAccelerator.cpp
	@mkdir -p $(@D)
	$(CXX) $(VOICE_FLAGS) $(VOICE) $(INCLUDES) -MMD -MP -c $< -o $@
$(OUT)/voices/plain-accelerator.o $(OUT)/voices/arm11-accelerator.o: $(CORE)/Core/DSP/DSPAccelerator.cpp
	@mkdir -p $(@D)
	$(CXX) $(VOICE_FLAGS) $(INCLUDES) -MMD -MP -c $< -o $@
$(eval $(call program,voices,./voices/log ./voices/test_voices,$$(VOICE_FLAGS),$(LINK_32), \
  $(filter $(OUT)/voices/original-% $(OUT)/voices/plain-%,$(VOICE_OBJECTS))))
$(eval $(call program,voices-arm11,./voices/log ./voices/test_voices,$$(VOICE_FLAGS),$(LINK_32), \
  $(filter $(OUT)/voices/original-% $(OUT)/voices/arm11-%,$(VOICE_OBJECTS))))
-include $(VOICE_OBJECTS:.o=.d)

# ---- The app's own screens ----

UI_FONTS := $(CORE)/Dolphin3DS/resources/ui-fonts.bin
$(eval $(call program,app, \
  $(addprefix Dolphin3DS/, BusyScreen CardFolders CodeInfo Display Fatal GameList GameMenu GameScreen \
    LogFile MemoryMode Menu Messages Present Settings Storage UI/Canvas UI/Screens UI/ScrollList) \
  $(addprefix DiscIO/, Blob DiscExtractor DiscUtils Enums FileBlob FileSystemGCWii Filesystem \
    SplitFileBlob Volume VolumeDisc VolumeGC VolumeWii WiiSaveBanner) \
  $(addprefix Core/, Config/GraphicsSettings Config/MainSettings IOS/ES/Formats TimePlayed) \
  $(addprefix Common/, ColorUtil DirectIOFile FileSearch NandPaths) \
  $(addprefix ./app/, console discs dolphin main3ds test_app) ./libraries/zlib, \
  -I$(HERE)/libraries $(FLAGS_32) $(ON_3DS) -fno-access-control -I$(LIBCTRU)/libctru/include \
    -include unistd.h $(addprefix -I$(EXTERNALS)/, bzip2/bzip2 liblzma/api zstd/zstd/lib) \
    -DDOLPHIN3DS_UI_FONTS=\"$(UI_FONTS)\",$(LINK_32),$(COMMON_OBJECTS)))
$(objects-app): | $(LIBCTRU)/libctru/include/3ds.h
$(OUT)/app/Dolphin3DS/UI/Canvas.o: $(UI_FONTS)

# ---- What the app remembers about the SD card's folders ----

$(eval $(call program,folders,Dolphin3DS/CardFolders ./folders/test_folders, \
  -I$(HERE)/libraries $(FLAGS_64),))

# ---- The bare metal version's SD card ----

ARM9 := $(SOURCE)/Source/Firm/arm9
FATFS := $(EXTERNALS)/libn3ds/libraries/fatfs/source
CARD_FLAGS := -I$(ARM9) -I$(FATFS)
CARD_OBJECTS := $(addprefix $(OUT)/card/c/,Disk.o FreeSpace.o ff.o ffunicode.o)
vpath %.c $(ARM9) $(FATFS)
$(CARD_OBJECTS): $(OUT)/card/c/%.o: %.c
	@mkdir -p $(@D)
	$(CC) -O2 -g1 -w $(CARD_FLAGS) -MMD -MP -c $< -o $@
-include $(CARD_OBJECTS:.o=.d)
$(eval $(call program,card,./card/test_card,$(CARD_FLAGS) $(FLAGS_64),,$(CARD_OBJECTS)))

# ---- Reading ahead from the disc image ----

# (The linker sends its calls of malloc() to the test.)
$(eval $(call program,disc,$(addprefix Core/HW/DVD/,DVDThread ReadAhead) DiscIO/Filesystem \
  ./disc/console ./disc/test_disc ./libraries/zlib,$(FLAGS_32) $(ON_3DS) -fno-access-control, \
  $(LINK_32) -Wl$(comma)--wrap=malloc -Wl$(comma)--wrap=free,$(COMMON_OBJECTS)))

# ---- The emulated Wii's file system ----

$(eval $(call program,nand, \
  $(addprefix Core/IOS/FS/, FileSystemCommon HostBackend/File HostBackend/FS) \
  $(addprefix Common/, CTR/BackgroundFile NandPaths) ./nand/test_nand, \
  -I$(HERE)/libraries $(FLAGS_32) $(ON_3DS) -fno-access-control -I$(LIBCTRU)/libctru/include \
    -include unistd.h,$(LINK_32),$(COMMON_OBJECTS)))
$(objects-nand): | $(LIBCTRU)/libctru/include/3ds.h

# ---- Programs that run functions of the finished 3DS build ----

$(eval $(call program,buttons,./elf/buttons,$(FLAGS_64),))
$(eval $(call program,start,./app/discs ./elf/start,$(FLAGS_64),))
$(eval $(call program,wii-remote,./elf/wii_remote,$(FLAGS_64),))
$(eval $(call program,control-cost,./elf/control_cost,$(FLAGS_64),))
$(eval $(call program,vertex-cost,./elf/vertex_cost,$(FLAGS_64),))
$(eval $(call program,boot,./elf/boot,$(FLAGS_64),))

.PHONY: all $(PROGRAMS)
all: $(PROGRAMS)
.DELETE_ON_ERROR:
