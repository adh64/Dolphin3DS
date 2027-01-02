# Dolphin3DS: New Nintendo 3DS homebrew frontend (devkitARM + libctru).
# Produces Dolphin3DS.cia (needs makerom on PATH; bannertool adds a HOME Menu banner).

add_executable(dolphin-3ds
  BusyScreen.cpp
  BusyScreen.h
  CardFolders.cpp
  CardFolders.h
  CodeInfo.cpp
  CodeInfo.h
  Display.cpp
  Display.h
  Fatal.cpp
  Fatal.h
  Frontend.h
  GameList.cpp
  GameList.h
  GameMenu.cpp
  GameScreen.cpp
  GameScreen.h
  LogFile.cpp
  LogFile.h
  GpuQueue.cpp
  HeapCensus.cpp
  HeapCTR.cpp
  Host.cpp
  Main3DS.cpp
  MbedtlsCTR.cpp
  MemoryMode.cpp
  MemoryMode.h
  Menu.cpp
  Menu.h
  Messages.cpp
  Messages.h
  Present.cpp
  Present.h
  Settings.cpp
  Settings.h
  Storage.cpp
  Storage.h
  ThreadHooks.cpp
  ThreadHooks.h
  TraceReport.cpp
  TraceReport.h
  UI/Canvas.cpp
  UI/Canvas.h
  UI/Screens.cpp
  UI/Screens.h
  UI/ScrollList.cpp
  UI/ScrollList.h
  UI/Theme.h
)

target_link_libraries(dolphin-3ds
PRIVATE
  core
  uicommon
  ctru
)

# newlib's pthread_create and libctru's threadCreate -> ThreadHooks.cpp (bigger stacks, other cores).
# malloc and friends -> HeapCensus.cpp (lists the biggest allocations when memory runs out).
target_link_options(dolphin-3ds PRIVATE
  -Wl,--wrap=__syscall_thread_create,--wrap=threadCreate
  -Wl,--wrap=malloc,--wrap=free,--wrap=calloc,--wrap=realloc,--wrap=memalign,--wrap=aligned_alloc
  -Wl,--gc-sections
  -Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/dolphin-3ds.map
)

set_target_properties(dolphin-3ds PROPERTIES OUTPUT_NAME Dolphin3DS)

# The fonts, icons, and logo of the app are a part of its program.
# (Tools/Dolphin3DS/ui/make-fonts.py makes the file.)
set(DOLPHIN3DS_UI_FONTS ${CMAKE_CURRENT_SOURCE_DIR}/resources/ui-fonts.bin)
set_source_files_properties(UI/Canvas.cpp PROPERTIES
  COMPILE_DEFINITIONS "DOLPHIN3DS_UI_FONTS=\"${DOLPHIN3DS_UI_FONTS}\""
  OBJECT_DEPENDS ${DOLPHIN3DS_UI_FONTS}
  # It draws every pixel of the screens, so it's built for speed.
  COMPILE_OPTIONS -O2
)

# Build code that isn't on the emulation hot path for size; the memory goes to emulated RAM.
foreach(_target dolphin-3ds uicommon inputcommon discio imgui implot fmt pugixml minizip-ng
                tinygltf mbedtls mbedx509 mbedcrypto sfml-network sfml-system enet glslang SPIRV
                FatFs cpp-optparse spng_static)
  if(TARGET ${_target})
    get_target_property(_aliased ${_target} ALIASED_TARGET)
    if(_aliased)
      set(_target ${_aliased})
    endif()
    set_property(TARGET ${_target} APPEND PROPERTY COMPILE_OPTIONS -Os)
  endif()
endforeach()

set(DOLPHIN3DS_SHORT_NAME "Dolphin")
set(DOLPHIN3DS_LONG_NAME "Dolphin3DS")
set(DOLPHIN3DS_AUTHOR "Adam Hussain")
set(DOLPHIN3DS_ICON "${CMAKE_CURRENT_SOURCE_DIR}/resources/icon.png")

ctr_generate_smdh(${CMAKE_CURRENT_BINARY_DIR}/Dolphin3DS.smdh
  NAME "${DOLPHIN3DS_SHORT_NAME}"
  DESCRIPTION "${DOLPHIN3DS_LONG_NAME}"
  AUTHOR "${DOLPHIN3DS_AUTHOR}"
  ICON "${DOLPHIN3DS_ICON}"
)
# The CIA's icon (makerom -icon).
add_custom_target(dolphin-3ds-smdh ALL DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/Dolphin3DS.smdh)

# Dolphin's Data/Sys goes in the CIA's RomFS; Dolphin reads it from romfs:/Sys/, so nothing is
# unpacked to the SD card. Staged at configure time: re-run CMake after changing Data/Sys.
set(DOLPHIN3DS_ROMFS ${CMAKE_CURRENT_BINARY_DIR}/romfs)
include(${CMAKE_CURRENT_SOURCE_DIR}/resources/StageRomfs.cmake)
dolphin3ds_stage_romfs(${CMAKE_SOURCE_DIR}/Data/Sys ${DOLPHIN3DS_ROMFS})

# The CIA installs as a real title whose exheader asks for the 178 MB mode. Dolphin3DS ships only
# as a CIA: a .3dsx can't request that mode.
find_program(MAKEROM_EXE makerom)
find_program(BANNERTOOL_EXE bannertool)
if(MAKEROM_EXE)
  set(_res ${CMAKE_CURRENT_SOURCE_DIR}/resources)
  set(_smdh ${CMAKE_CURRENT_BINARY_DIR}/Dolphin3DS.smdh)
  set(_banner_args)
  set(_banner_deps)
  if(BANNERTOOL_EXE)
    set(_bnr ${CMAKE_CURRENT_BINARY_DIR}/banner.bnr)
    add_custom_command(OUTPUT ${_bnr}
      COMMAND ${BANNERTOOL_EXE} makebanner -i ${_res}/banner.png -a ${_res}/banner.wav -o ${_bnr}
      DEPENDS ${_res}/banner.png ${_res}/banner.wav)
    set(_banner_args -banner ${_bnr})
    set(_banner_deps ${_bnr})
  else()
    message(STATUS "bannertool not found: the CIA will have no HOME Menu banner")
  endif()
  add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/Dolphin3DS.cia
    COMMAND ${MAKEROM_EXE} -f cia -o ${CMAKE_BINARY_DIR}/Dolphin3DS.cia -target t -exefslogo
            -elf $<TARGET_FILE:dolphin-3ds> -rsf ${_res}/Dolphin3DS.rsf
            -icon ${_smdh} ${_banner_args} -DAPP_ROMFS=${DOLPHIN3DS_ROMFS}
    DEPENDS dolphin-3ds ${_smdh} ${_banner_deps} ${_res}/Dolphin3DS.rsf)
  add_custom_target(dolphin-3ds-cia ALL DEPENDS ${CMAKE_BINARY_DIR}/Dolphin3DS.cia)
else()
  message(WARNING "makerom not found: only the ELF is built, and no CIA.")
endif()

# The bare metal version: the same program and RomFS with the small system in Source/Firm, which takes
# the place of the 3DS's own. The system has a Makefile of its own because its ARM9 part needs other
# compiler flags than everything else.
find_program(MKROMFS3DS_EXE mkromfs3ds)
find_program(PYTHON3_EXE python3)
if(MKROMFS3DS_EXE AND PYTHON3_EXE)
  set(_firm_source ${CMAKE_SOURCE_DIR}/Source/Firm)
  set(_firm_build ${CMAKE_CURRENT_BINARY_DIR}/firm)
  set(_firm_romfs ${CMAKE_CURRENT_BINARY_DIR}/romfs.bin)
  file(GLOB_RECURSE _firm_files CONFIGURE_DEPENDS ${_firm_source}/*)
  add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/Dolphin3DS.firm
    COMMAND make -C ${_firm_source} BUILD=${_firm_build} DEVKITARM=$ENV{DEVKITARM}
    COMMAND ${MKROMFS3DS_EXE} ${DOLPHIN3DS_ROMFS} ${_firm_romfs}
    COMMAND ${PYTHON3_EXE} ${_firm_source}/make-firm.py ${_firm_build}/arm9.elf
            ${_firm_build}/arm11.elf $<TARGET_FILE:dolphin-3ds> ${_firm_romfs}
            ${CMAKE_BINARY_DIR}/Dolphin3DS.firm
    DEPENDS dolphin-3ds ${_firm_files})
  add_custom_target(dolphin-3ds-firm ALL DEPENDS ${CMAKE_BINARY_DIR}/Dolphin3DS.firm)
else()
  message(STATUS "mkromfs3ds or python3 not found: the bare metal version isn't built.")
endif()
