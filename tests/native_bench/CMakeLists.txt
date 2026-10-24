# Standalone native micro-benchmark for the IVideo v2 native core.
#
# Links IVideo_core + IVideo_ffmpeg_decoder directly (no GameMaker, no DLL,
# no video-ABI plumbing) and measures:
#   * software decode throughput (decode-only and decode+RGBA conversion)
#   * main-thread ivideo_update() cost in the CPU presentation path
#   * realtime playback: presented frames, update latency percentiles, CPU time
#   * open latency (decoder open -> first frame)
#   * seek latency (seek -> frame at/after target)
#
# Usage:
#   cmake -S tests/native_bench -B out/build/native_bench -G "Visual Studio 18 2026" -A x64
#   cmake --build out/build/native_bench --config Release --parallel
#   $env:PATH = "D:\Users\User\Documents\ffmpeg\bin;" + $env:PATH
#   out/build/native_bench/Release/native_bench.exe [mediaDir]
cmake_minimum_required(VERSION 3.20)
project(IVideoNativeBench LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(FFMPEG_ROOT "D:/Users/User/Documents/ffmpeg" CACHE PATH "FFmpeg 6 SDK root")

add_executable(native_bench
  bench.cpp
  "${REPO_ROOT}/src/native/IVideo_core.cpp"
  "${REPO_ROOT}/src/native/IVideo_ffmpeg_decoder.cpp"
)

target_include_directories(native_bench PRIVATE
  "${REPO_ROOT}/src"
  "${REPO_ROOT}/src/native"
  "${REPO_ROOT}/code_gen"
  "${REPO_ROOT}/code_gen/core"
  "${FFMPEG_ROOT}/include"
)

target_compile_definitions(native_bench PRIVATE
  OS_WINDOWS
  HAVE_FFMPEG_BACKEND=1
  _CRT_SECURE_NO_WARNINGS
  WIN32_LEAN_AND_MEAN
  NOMINMAX
)

if(MSVC)
  target_compile_options(native_bench PRIVATE /utf-8 /W4 /permissive- /O2)
endif()

target_link_directories(native_bench PRIVATE "${FFMPEG_ROOT}/lib")
target_link_libraries(native_bench PRIVATE
  avformat
  avcodec
  swscale
  swresample
  avutil
)
