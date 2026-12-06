cmake_minimum_required(VERSION 3.24)
project(acoustic_dsp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)

get_filename_component(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../.." ABSOLUTE)
set(EFFETUNE_DSP_DIR "${REPO_ROOT}/third_party/effetune/dsp")

if(NOT EXISTS "${EFFETUNE_DSP_DIR}/CMakeLists.txt")
  message(FATAL_ERROR "Missing third_party/effetune/dsp. Run git clone Frieve-A/effetune first.")
endif()

add_compile_options("$<$<CONFIG:Debug>:-O2>")

if(ANDROID_ABI STREQUAL "arm64-v8a")
  set(ET_SIMD ON CACHE BOOL "" FORCE)
else()
  set(ET_SIMD OFF CACHE BOOL "" FORCE)
endif()

add_subdirectory("${EFFETUNE_DSP_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/effetune_dsp")

find_package(oboe REQUIRED CONFIG)

add_library(
  acoustic_dsp SHARED
  OboeDspEngine.cpp
  acoustic_dsp_jni.cpp
)

target_include_directories(
  acoustic_dsp PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${EFFETUNE_DSP_DIR}/include"
)

target_link_libraries(
  acoustic_dsp PRIVATE
  effetune_dsp_core
  oboe::oboe
  android
  log
)

target_compile_options(acoustic_dsp PRIVATE -Wall -Wextra -Werror)
target_link_options(acoustic_dsp PRIVATE "-Wl,-z,max-page-size=16384")
