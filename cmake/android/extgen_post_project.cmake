# Android post-project hook: code_gen source discovery, includes, defines, link libraries

file(GLOB SRC_CORE CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/code_gen/core/*.cpp
)
file(GLOB SRC_COMMON CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/code_gen/*.cpp
)
file(GLOB_RECURSE SRC_ANDROID CONFIGURE_DEPENDS
  ${CMAKE_CURRENT_SOURCE_DIR}/code_gen/android/*.[cS]
  ${CMAKE_CURRENT_SOURCE_DIR}/code_gen/android/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/code_gen/native/*.[cS]
  ${CMAKE_CURRENT_SOURCE_DIR}/code_gen/native/*.cpp
)

target_sources(${PROJECT_NAME} PRIVATE ${SRC_CORE} ${SRC_COMMON} ${SRC_ANDROID})
target_include_directories(${PROJECT_NAME} PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/code_gen
  ${CMAKE_CURRENT_SOURCE_DIR}/code_gen/core
  ${CMAKE_CURRENT_SOURCE_DIR}/code_gen/android
)
target_compile_definitions(${PROJECT_NAME} PRIVATE OS_ANDROID EXTGEN_HAS_JNI=1)

# Keep PT_LOAD segments compatible with 16 KB devices on every NDK revision.
target_link_options(${PROJECT_NAME} PRIVATE -Wl,-z,max-page-size=16384)

# Release single-library build: give every function/data item its own section so
# the linker's --gc-sections can drop the parts of the UV/JNI/GLES glue and of
# the statically linked FFmpeg objects that the extension never reaches.
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  target_compile_options(${PROJECT_NAME} PRIVATE -ffunction-sections -fdata-sections)
endif()

find_library(_log_lib log)
find_library(_android_lib android)
# GPU presentation backend: the extension renders into the GameMaker runner's
# GLES surface from the game/GL thread, so the GLES2 and EGL system libraries are
# needed directly (see src/native/gpu/IVideo_gles.cpp).
find_library(_gles_lib GLESv2)
find_library(_egl_lib EGL)
if(NOT _gles_lib OR NOT _egl_lib)
  message(FATAL_ERROR "Android GLES2/EGL libraries not found in the NDK sysroot")
endif()
target_link_libraries(${PROJECT_NAME} PRIVATE ${_log_lib} ${_android_lib} ${_gles_lib} ${_egl_lib})

message(STATUS "Android ABI=${CMAKE_ANDROID_ARCH_ABI}, STL=c++_static")
