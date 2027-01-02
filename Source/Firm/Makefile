# Copyright 2027 Dolphin Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# Builds the two programs of the bare metal version: the ARM9's and the ARM11's. make-firm.py puts
# them together with Dolphin itself. Needs devkitARM.

DEVKITARM ?= /opt/devkitpro/devkitARM
BUILD ?= build
PREFIX := $(DEVKITARM)/bin/arm-none-eabi-
CC := $(PREFIX)gcc
CXX := $(PREFIX)g++

N3DS := ../../Externals/libn3ds
COMMON := -O2 -g -Wall -Wextra -ffunction-sections -fdata-sections -fno-math-errno -fno-common \
	-D__3DS__ -DNDEBUG -MMD -MP
N3DS_INCLUDES := -isystem $(N3DS)/include -isystem $(N3DS)/kernel/include \
	-isystem $(N3DS)/libraries

# The kernel never uses the FPU, so that its registers only change hands when threads do.
ARM11 := -march=armv6k -mtune=mpcore -marm -mfloat-abi=soft -mtp=soft -D__ARM11__ $(COMMON) \
	-Ikernel -I. $(N3DS_INCLUDES) -idirafter arm9 -fno-tree-loop-distribute-patterns
ARM11_CXX := $(ARM11) -std=c++20 -fno-exceptions -fno-rtti -fno-threadsafe-statics \
	-fno-use-cxa-atexit -Wno-invalid-offsetof
ARM9 := -march=armv5te -mtune=arm946e-s -marm -mthumb-interwork -mfloat-abi=soft -D__ARM9__ \
	$(COMMON) -Iarm9 -I. $(N3DS_INCLUDES) -isystem $(N3DS)/libraries/fatfs/source

ARM11_SOURCES := $(wildcard kernel/*.s) $(wildcard kernel/*.cpp) \
	$(addprefix $(N3DS)/source/arm11/drivers/,codec.c csnd.c gpio.c hw_cal.c i2c.c interrupt.c \
	mcu.c spi.c) $(N3DS)/source/memory.s
OWN_ARM9_SOURCES := $(wildcard arm9/*.c)
ARM9_SOURCES := $(OWN_ARM9_SOURCES) \
	$(addprefix $(N3DS)/source/arm9/,start.s drivers/cache.s drivers/exception.s \
	drivers/interrupt.c drivers/ndma.c drivers/timer.c) \
	$(addprefix $(N3DS)/source/,drivers/mmc/sdmmc.c drivers/tmio.c memory.s util.c) \
	$(addprefix $(N3DS)/libraries/fatfs/source/,ff.c ffunicode.c)

ARM11_OBJECTS := $(addprefix $(BUILD)/arm11/,$(addsuffix .o,$(notdir $(ARM11_SOURCES))))
ARM9_OBJECTS := $(addprefix $(BUILD)/arm9/,$(addsuffix .o,$(notdir $(ARM9_SOURCES))))

all: $(BUILD)/arm9.elf $(BUILD)/arm11.elf

# The compiler for each kind of source file. The libraries' warnings are not ours.
ARM11_s := $(CC) $(ARM11) -x assembler-with-cpp
ARM11_c := $(CC) $(ARM11) -std=gnu23 -w
ARM11_cpp := $(CXX) $(ARM11_CXX)
ARM9_s := $(CC) $(ARM9) -x assembler-with-cpp
ARM9_c := $(CC) $(ARM9) -std=gnu23
$(filter-out $(addprefix $(BUILD)/arm9/,$(addsuffix .o,$(notdir $(OWN_ARM9_SOURCES)))),$(ARM9_OBJECTS)): QUIET := -w

# $(1): arm9 or arm11, $(2): ARM9 or ARM11, $(3): the source file. Both have files of the same name.
define COMPILE
$(BUILD)/$(1)/$(notdir $(3)).o: $(3) | $(BUILD)/$(1)
	$$($(2)_$(subst .,,$(suffix $(3)))) $$(QUIET) -c $$< -o $$@
endef
$(foreach file,$(ARM11_SOURCES),$(eval $(call COMPILE,arm11,ARM11,$(file))))
$(foreach file,$(ARM9_SOURCES),$(eval $(call COMPILE,arm9,ARM9,$(file))))

$(BUILD)/arm11.elf: $(ARM11_OBJECTS) kernel/kernel.ld
	$(CXX) $(ARM11_CXX) -nostdlib -nostartfiles -T kernel/kernel.ld -Wl,--gc-sections \
		-Wl,-Map,$(BUILD)/arm11.map $(ARM11_OBJECTS) -lc -lgcc -o $@
$(BUILD)/arm9.elf: $(ARM9_OBJECTS) arm9/arm9.ld arm9/arm9.specs
	$(CC) $(ARM9) -nostartfiles -specs=arm9/arm9.specs -Wl,-Map,$(BUILD)/arm9.map \
		$(ARM9_OBJECTS) -o $@

$(BUILD)/arm11 $(BUILD)/arm9:
	mkdir -p $@

.PHONY: all

-include $(wildcard $(BUILD)/arm11/*.d $(BUILD)/arm9/*.d)
