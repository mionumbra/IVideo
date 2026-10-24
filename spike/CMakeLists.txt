# Standalone Phase 1 probe for the IVideo Windows D3D11 GPU backend (spike only).
#
#   cmake -S spike -B spike/build -G "Visual Studio 18 2026" -A x64 -T v145
#   cmake --build spike/build --config Release
#
# FFMPEG_ROOT points at the local FFmpeg 6.x SDK (shared build with MSVC import
# libs). The probe copies the FFmpeg runtime DLLs next to the executable so it can
# be launched from any working directory.
cmake_minimum_required(VERSION 3.20)
project(ivideo_d3d11_probe LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(FFMPEG_ROOT "D:/Users/User/Documents/ffmpeg" CACHE PATH "FFmpeg 6.x SDK root (include/, lib/, bin/)")

if(NOT EXISTS "${FFMPEG_ROOT}/include/libavcodec/avcodec.h")
    message(FATAL_ERROR "FFMPEG_ROOT does not look like an FFmpeg SDK: ${FFMPEG_ROOT}")
endif()

add_executable(d3d11va_probe d3d11va_probe.cpp)

target_compile_definitions(d3d11va_probe PRIVATE
    _WIN32_WINNT=0x0A00)

target_include_directories(d3d11va_probe PRIVATE "${FFMPEG_ROOT}/include")
target_link_directories(d3d11va_probe PRIVATE "${FFMPEG_ROOT}/lib")

target_link_libraries(d3d11va_probe PRIVATE
    avformat
    avcodec
    avutil
    swscale
    swresample
    d3d11
    dxgi
    uuid)

if(MSVC)
    target_compile_options(d3d11va_probe PRIVATE /W3 /permissive- /EHsc /utf-8)
endif()

# Make the probe runnable directly from the build tree: FFmpeg DLLs next to the exe.
file(GLOB FFMPEG_DLLS "${FFMPEG_ROOT}/bin/*.dll")
if(FFMPEG_DLLS)
    add_custom_command(TARGET d3d11va_probe POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${FFMPEG_DLLS} "$<TARGET_FILE_DIR:d3d11va_probe>"
        COMMENT "Copying FFmpeg runtime DLLs next to d3d11va_probe.exe")
else()
    message(WARNING "No FFmpeg DLLs found in ${FFMPEG_ROOT}/bin; the probe will need them on PATH.")
endif()
