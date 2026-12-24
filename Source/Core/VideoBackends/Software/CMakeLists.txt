add_library(videosoftware
  Clipper.cpp
  Clipper.h
  CopyRegion.h
  EfbCopy.cpp
  EfbCopy.h
  NativeVertexFormat.h
  Rasterizer.cpp
  Rasterizer.h
  SetupUnit.cpp
  SetupUnit.h
  SWmain.cpp
  SWBoundingBox.cpp
  SWBoundingBox.h
  SWEfbInterface.cpp
  SWEfbInterface.h
  SWGfx.cpp
  SWGfx.h
  SWOGLWindow.cpp
  SWOGLWindow.h
  SWTexture.cpp
  SWTexture.h
  SWVertexLoader.cpp
  SWVertexLoader.h
  Tev.cpp
  Tev.h
  TextureEncoder.cpp
  TextureEncoder.h
  TextureSampler.cpp
  TextureSampler.h
  TransformUnit.cpp
  TransformUnit.h
  VideoBackend.h
)

if(NINTENDO_3DS)
  # No OpenGL on the 3DS: frames go to the Dolphin3DS frontend instead.
  get_target_property(_sw_sources videosoftware SOURCES)
  list(REMOVE_ITEM _sw_sources SWOGLWindow.cpp)
  set_target_properties(videosoftware PROPERTIES SOURCES "${_sw_sources}")
  target_sources(videosoftware PRIVATE SWCTRPresent.h SWCTRWindow.cpp)
  # 3DS GPU renderer. make-shaders.sh assembles its vertex shaders (*.v.pica) into
  # CTRGPUShader.inc.
  target_sources(videosoftware PRIVATE
    CTRGPU.cpp
    CTRGPU.h
    CTRGPUCopies.cpp
    CTRGPUDraw.cpp
    CTRGPUKept.cpp
    CTRGPUInternal.h
    CTRGPUReport.cpp
    CTRGPUState.cpp
    CTRGPUTev.cpp
    CTRGPUTev.h
    CTRGPUTextures.cpp
    CTRGPUWatchdog.cpp
    CTRVertex.cpp
    CTRVertex.h
    CTRVertexCopy.cpp
    CTRVertexCopy.h
  )
  target_link_libraries(videosoftware PRIVATE citro3d ctru)
endif()

target_link_libraries(videosoftware
PUBLIC
  common
  videocommon
)

if(MSVC)
  # Add precompiled header
  target_link_libraries(videosoftware PRIVATE use_pch)
endif()
