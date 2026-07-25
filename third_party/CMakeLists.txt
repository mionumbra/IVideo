cmake_minimum_required(VERSION 3.18)

add_library(ext_third_party INTERFACE)

set(IVIDEO_VENDOR_DIR "${CMAKE_SOURCE_DIR}/vendor" CACHE PATH "Path to vendored third-party SDKs")
set(IVIDEO_FFMPEG_VENDOR_DIR "${IVIDEO_VENDOR_DIR}/ffmpeg" CACHE PATH "Path to vendored FFmpeg SDKs")

if(WIN32)
  set(_IVIDEO_DEFAULT_FFMPEG_ROOT "${IVIDEO_FFMPEG_VENDOR_DIR}/windows-x64")
elseif(ANDROID)
  set(_IVIDEO_DEFAULT_FFMPEG_ROOT "${IVIDEO_FFMPEG_VENDOR_DIR}/android/${CMAKE_ANDROID_ARCH_ABI}")
elseif(APPLE)
  if(CMAKE_OSX_SYSROOT MATCHES "iphone")
    set(_IVIDEO_DEFAULT_FFMPEG_ROOT "${IVIDEO_FFMPEG_VENDOR_DIR}/ios")
  else()
    set(_IVIDEO_DEFAULT_FFMPEG_ROOT "${IVIDEO_FFMPEG_VENDOR_DIR}/macos")
  endif()
elseif(UNIX)
  set(_IVIDEO_DEFAULT_FFMPEG_ROOT "${IVIDEO_FFMPEG_VENDOR_DIR}/linux-x86_64")
else()
  set(_IVIDEO_DEFAULT_FFMPEG_ROOT "")
endif()

if(DEFINED ENV{FFMPEG_ROOT} AND NOT "$ENV{FFMPEG_ROOT}" STREQUAL "")
  set(_IVIDEO_DEFAULT_FFMPEG_ROOT "$ENV{FFMPEG_ROOT}")
endif()

set(FFMPEG_ROOT "${_IVIDEO_DEFAULT_FFMPEG_ROOT}" CACHE PATH "Path to the FFmpeg SDK root for the active target")
set(FFMPEG_INCLUDE_DIR "${FFMPEG_ROOT}/include" CACHE PATH "Path to FFmpeg headers")

target_include_directories(ext_third_party INTERFACE "${FFMPEG_INCLUDE_DIR}")
target_compile_definitions(ext_third_party INTERFACE HAVE_FFMPEG_BACKEND=1)

set(_EXT_TP_RUNTIME_DLLS "")

function(ivideo_import_ffmpeg_library target_name import_library runtime_library)
  add_library(${target_name} SHARED IMPORTED GLOBAL)
  set_target_properties(${target_name} PROPERTIES
    IMPORTED_IMPLIB "${import_library}"
    IMPORTED_LOCATION "${runtime_library}"
  )
  target_link_libraries(ext_third_party INTERFACE ${target_name})
endfunction()

if(WIN32)
  set(FFMPEG_LIBRARY_DIR "${FFMPEG_ROOT}/lib" CACHE PATH "Path to FFmpeg import libraries")
  set(FFMPEG_RUNTIME_DIR "${FFMPEG_ROOT}/bin" CACHE PATH "Path to FFmpeg runtime DLLs")

  set(FFMPEG_AVUTIL_LIB "${FFMPEG_LIBRARY_DIR}/avutil.lib" CACHE FILEPATH "FFmpeg avutil import library")
  set(FFMPEG_AVCODEC_LIB "${FFMPEG_LIBRARY_DIR}/avcodec.lib" CACHE FILEPATH "FFmpeg avcodec import library")
  set(FFMPEG_AVFORMAT_LIB "${FFMPEG_LIBRARY_DIR}/avformat.lib" CACHE FILEPATH "FFmpeg avformat import library")
  set(FFMPEG_SWSCALE_LIB "${FFMPEG_LIBRARY_DIR}/swscale.lib" CACHE FILEPATH "FFmpeg swscale import library")
  set(FFMPEG_SWRESAMPLE_LIB "${FFMPEG_LIBRARY_DIR}/swresample.lib" CACHE FILEPATH "FFmpeg swresample import library")

  set(FFMPEG_AVUTIL_DLL "${FFMPEG_RUNTIME_DIR}/avutil-60.dll" CACHE FILEPATH "FFmpeg avutil runtime DLL")
  set(FFMPEG_AVCODEC_DLL "${FFMPEG_RUNTIME_DIR}/avcodec-62.dll" CACHE FILEPATH "FFmpeg avcodec runtime DLL")
  set(FFMPEG_AVFORMAT_DLL "${FFMPEG_RUNTIME_DIR}/avformat-62.dll" CACHE FILEPATH "FFmpeg avformat runtime DLL")
  set(FFMPEG_SWSCALE_DLL "${FFMPEG_RUNTIME_DIR}/swscale-9.dll" CACHE FILEPATH "FFmpeg swscale runtime DLL")
  set(FFMPEG_SWRESAMPLE_DLL "${FFMPEG_RUNTIME_DIR}/swresample-6.dll" CACHE FILEPATH "FFmpeg swresample runtime DLL")

  foreach(path IN ITEMS
    "${FFMPEG_INCLUDE_DIR}"
    "${FFMPEG_AVUTIL_LIB}"
    "${FFMPEG_AVCODEC_LIB}"
    "${FFMPEG_AVFORMAT_LIB}"
    "${FFMPEG_SWSCALE_LIB}"
    "${FFMPEG_SWRESAMPLE_LIB}"
    "${FFMPEG_AVUTIL_DLL}"
    "${FFMPEG_AVCODEC_DLL}"
    "${FFMPEG_AVFORMAT_DLL}"
    "${FFMPEG_SWSCALE_DLL}"
    "${FFMPEG_SWRESAMPLE_DLL}")
    if(NOT EXISTS "${path}")
      message(FATAL_ERROR "Missing FFmpeg dependency: ${path}")
    endif()
  endforeach()

  ivideo_import_ffmpeg_library(ffmpeg_avutil "${FFMPEG_AVUTIL_LIB}" "${FFMPEG_AVUTIL_DLL}")
  ivideo_import_ffmpeg_library(ffmpeg_avcodec "${FFMPEG_AVCODEC_LIB}" "${FFMPEG_AVCODEC_DLL}")
  ivideo_import_ffmpeg_library(ffmpeg_avformat "${FFMPEG_AVFORMAT_LIB}" "${FFMPEG_AVFORMAT_DLL}")
  ivideo_import_ffmpeg_library(ffmpeg_swscale "${FFMPEG_SWSCALE_LIB}" "${FFMPEG_SWSCALE_DLL}")
  ivideo_import_ffmpeg_library(ffmpeg_swresample "${FFMPEG_SWRESAMPLE_LIB}" "${FFMPEG_SWRESAMPLE_DLL}")

  list(APPEND _EXT_TP_RUNTIME_DLLS
    "${FFMPEG_AVUTIL_DLL}"
    "${FFMPEG_AVCODEC_DLL}"
    "${FFMPEG_AVFORMAT_DLL}"
    "${FFMPEG_SWSCALE_DLL}"
    "${FFMPEG_SWRESAMPLE_DLL}"
  )
elseif(ANDROID)
  set(FFMPEG_ANDROID_LIBRARY_DIR "${FFMPEG_ROOT}/android/${CMAKE_ANDROID_ARCH_ABI}/lib" CACHE PATH "Path to Android FFmpeg shared libraries")
  if(EXISTS "${FFMPEG_ROOT}/lib")
    set(FFMPEG_ANDROID_LIBRARY_DIR "${FFMPEG_ROOT}/lib" CACHE PATH "Path to Android FFmpeg shared libraries" FORCE)
  endif()

  if(NOT EXISTS "${FFMPEG_INCLUDE_DIR}")
    message(FATAL_ERROR
      "Missing FFmpeg Android headers at ${FFMPEG_INCLUDE_DIR}. Expected vendored layout under ${IVIDEO_FFMPEG_VENDOR_DIR}/android/<abi> or set FFMPEG_ROOT.")
  endif()

  foreach(lib_name IN ITEMS avutil avcodec avformat swscale swresample)
    set(lib_path "${FFMPEG_ANDROID_LIBRARY_DIR}/lib${lib_name}.so")
    if(NOT EXISTS "${lib_path}")
      message(FATAL_ERROR
        "Missing FFmpeg Android library: ${lib_path}. Expected vendored layout under ${IVIDEO_FFMPEG_VENDOR_DIR}/android/${CMAKE_ANDROID_ARCH_ABI}/lib or set FFMPEG_ROOT.")
    endif()
    add_library(ffmpeg_${lib_name} SHARED IMPORTED GLOBAL)
    set_target_properties(ffmpeg_${lib_name} PROPERTIES IMPORTED_LOCATION "${lib_path}")
    target_link_libraries(ext_third_party INTERFACE ffmpeg_${lib_name})
    list(APPEND _EXT_TP_RUNTIME_DLLS "${lib_path}")
  endforeach()
elseif(APPLE)
  set(FFMPEG_APPLE_LIBRARY_DIR "${FFMPEG_ROOT}/lib" CACHE PATH "Path to Apple FFmpeg libraries")

  if(NOT EXISTS "${FFMPEG_INCLUDE_DIR}")
    if(CMAKE_OSX_SYSROOT MATCHES "iphone")
      message(FATAL_ERROR
        "Missing FFmpeg Apple headers at ${FFMPEG_INCLUDE_DIR}. Expected vendored layout under ${IVIDEO_FFMPEG_VENDOR_DIR}/ios or set FFMPEG_ROOT.")
    else()
      message(FATAL_ERROR
        "Missing FFmpeg Apple headers at ${FFMPEG_INCLUDE_DIR}. Expected vendored layout under ${IVIDEO_FFMPEG_VENDOR_DIR}/macos or set FFMPEG_ROOT.")
    endif()
  endif()

  foreach(lib_name IN ITEMS avutil avcodec avformat swscale swresample)
    set(lib_path "${FFMPEG_APPLE_LIBRARY_DIR}/lib${lib_name}.dylib")
    if(NOT EXISTS "${lib_path}")
      if(CMAKE_OSX_SYSROOT MATCHES "iphone")
        message(FATAL_ERROR
          "Missing FFmpeg Apple library: ${lib_path}. Expected vendored layout under ${IVIDEO_FFMPEG_VENDOR_DIR}/ios/lib or set FFMPEG_ROOT.")
      else()
        message(FATAL_ERROR
          "Missing FFmpeg Apple library: ${lib_path}. Expected vendored layout under ${IVIDEO_FFMPEG_VENDOR_DIR}/macos/lib or set FFMPEG_ROOT.")
      endif()
    endif()
    add_library(ffmpeg_${lib_name} SHARED IMPORTED GLOBAL)
    set_target_properties(ffmpeg_${lib_name} PROPERTIES IMPORTED_LOCATION "${lib_path}")
    target_link_libraries(ext_third_party INTERFACE ffmpeg_${lib_name})
  endforeach()
elseif(UNIX)
  set(FFMPEG_LINUX_LIBRARY_DIR "${FFMPEG_ROOT}/linux/lib" CACHE PATH "Path to Linux FFmpeg libraries")

  foreach(lib_name IN ITEMS avutil avcodec avformat swscale swresample)
    set(lib_path "${FFMPEG_LINUX_LIBRARY_DIR}/lib${lib_name}.so")
    if(NOT EXISTS "${lib_path}")
      message(FATAL_ERROR "Missing FFmpeg Linux library: ${lib_path}")
    endif()
    add_library(ffmpeg_${lib_name} SHARED IMPORTED GLOBAL)
    set_target_properties(ffmpeg_${lib_name} PROPERTIES IMPORTED_LOCATION "${lib_path}")
    target_link_libraries(ext_third_party INTERFACE ffmpeg_${lib_name})
    list(APPEND _EXT_TP_RUNTIME_DLLS "${lib_path}")
  endforeach()
endif()

set(EXT_TP_RUNTIME_DLLS "${_EXT_TP_RUNTIME_DLLS}" PARENT_SCOPE)
