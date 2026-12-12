cmake_minimum_required(VERSION 3.20)
project(ClearStreamWX VERSION 0.5.0 LANGUAGES C CXX)

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_CODEC OFF CACHE BOOL "" FORCE)
set(BUILD_PKGCONFIG_FILES OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/third_party/openjpeg-2.5.3 openjpeg EXCLUDE_FROM_ALL)

set(BZ2_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/bzip2-1.0.8")
add_library(bz2_static STATIC
    "${BZ2_DIR}/blocksort.c" "${BZ2_DIR}/huffman.c" "${BZ2_DIR}/crctable.c"
    "${BZ2_DIR}/randtable.c" "${BZ2_DIR}/compress.c" "${BZ2_DIR}/decompress.c"
    "${BZ2_DIR}/bzlib.c")
target_include_directories(bz2_static PUBLIC "${BZ2_DIR}")
target_compile_definitions(bz2_static PRIVATE _CRT_SECURE_NO_WARNINGS)

set(AEC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libaec-1.1.3")
set(AEC_GEN_INC "${CMAKE_CURRENT_BINARY_DIR}/libaec_gen/include")
file(MAKE_DIRECTORY "${AEC_GEN_INC}")
set(PROJECT_VERSION_MAJOR 1)
set(PROJECT_VERSION_MINOR 1)
set(PROJECT_VERSION_PATCH 3)
set(HAVE_DECL___BUILTIN_CLZLL 0)
set(HAVE_BSR64 1)
set(HAVE_SNPRINTF 1)
configure_file("${AEC_DIR}/cmake/config.h.in" "${AEC_GEN_INC}/config.h")
configure_file("${AEC_DIR}/include/libaec.h.in" "${AEC_GEN_INC}/libaec.h")
add_library(aec_static STATIC
    "${AEC_DIR}/src/decode.c" "${AEC_DIR}/src/encode.c"
    "${AEC_DIR}/src/encode_accessors.c" "${AEC_DIR}/src/vector.c")
target_include_directories(aec_static PUBLIC "${AEC_GEN_INC}" "${AEC_DIR}/include" PRIVATE "${AEC_DIR}/src")

if(NOT DEFINED MSFS2024_SDK OR "${MSFS2024_SDK}" STREQUAL "")
    set(MSFS2024_SDK "$ENV{MSFS2024_SDK}")
endif()
set(SIMCONNECT_DIR "${MSFS2024_SDK}/SimConnect SDK")
if(NOT EXISTS "${SIMCONNECT_DIR}/include/SimConnect.h")
    message(FATAL_ERROR "SimConnect SDK not found at ${SIMCONNECT_DIR}; set MSFS2024_SDK env var or pass -DMSFS2024_SDK=...")
endif()

add_library(ClearStreamWX SHARED
    src/addon_main.cpp
    src/noaa_gfs.cpp
    src/dwd_icon.cpp)
target_include_directories(ClearStreamWX PRIVATE
    src
    "${SIMCONNECT_DIR}/include"
    third_party/reshade/include
    third_party/openjpeg-2.5.3/src/lib/openjp2
    ${CMAKE_CURRENT_BINARY_DIR}/openjpeg/src/lib/openjp2)
target_link_libraries(ClearStreamWX PRIVATE
    "${SIMCONNECT_DIR}/lib/static/SimConnect.lib"
    ws2_32 winhttp shlwapi shell32 ole32
    openjp2 bz2_static aec_static)
target_compile_features(ClearStreamWX PRIVATE cxx_std_20)
target_compile_definitions(ClearStreamWX PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE OPJ_STATIC)
target_compile_options(ClearStreamWX PRIVATE /W4 /permissive- /utf-8)
set_target_properties(ClearStreamWX PROPERTIES
    PREFIX ""
    SUFFIX ".addon64"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")

add_executable(ClearStreamWXApp WIN32
    src/app_main.cpp
    src/map_wx.cpp
    src/app.rc)
target_include_directories(ClearStreamWXApp PRIVATE
    src
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2/build/native/include"
    third_party/openjpeg-2.5.3/src/lib/openjp2
    ${CMAKE_CURRENT_BINARY_DIR}/openjpeg/src/lib/openjp2)
target_link_libraries(ClearStreamWXApp PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/webview2/build/native/x64/WebView2LoaderStatic.lib"
    openjp2 bz2_static aec_static
    comctl32 comdlg32 shell32 ole32 oleaut32 winhttp dwmapi shlwapi)
target_compile_features(ClearStreamWXApp PRIVATE cxx_std_20)
target_compile_definitions(ClearStreamWXApp PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE OPJ_STATIC)
target_compile_options(ClearStreamWXApp PRIVATE /W4 /permissive- /utf-8)
set_target_properties(ClearStreamWXApp PROPERTIES
    OUTPUT_NAME "ClearStreamWX"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
add_custom_command(TARGET ClearStreamWXApp POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/bin/ui"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/ui" "${CMAKE_BINARY_DIR}/bin/ui"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/third_party/maplibre/maplibre-gl.js" "${CMAKE_BINARY_DIR}/bin/ui/maplibre-gl.js"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_SOURCE_DIR}/third_party/maplibre/maplibre-gl.css" "${CMAKE_BINARY_DIR}/bin/ui/maplibre-gl.css")
