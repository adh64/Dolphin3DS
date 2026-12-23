# Stages Dolphin3DS.cia's RomFS: Dolphin's Data/Sys as /Sys.
# Dolphin3DS reads it in place from romfs:/Sys/ (see Common/FileUtil.cpp, Dolphin3DS/Storage.cpp).
#
# From CMake:      include(StageRomfs.cmake) then dolphin3ds_stage_romfs(<Data/Sys> <romfs dir>)
# As a script:     cmake -DSYS_DIR=<Data/Sys> -DOUT=<romfs dir> -P StageRomfs.cmake

function(dolphin3ds_stage_romfs sys_dir out_dir)
  file(REMOVE_RECURSE "${out_dir}")
  # Themes only hold the Qt UI's icons (~470 files).
  file(COPY "${sys_dir}/" DESTINATION "${out_dir}/Sys" PATTERN "Themes" EXCLUDE)
endfunction()

if(CMAKE_SCRIPT_MODE_FILE AND DEFINED SYS_DIR AND DEFINED OUT)
  dolphin3ds_stage_romfs("${SYS_DIR}" "${OUT}")
endif()
