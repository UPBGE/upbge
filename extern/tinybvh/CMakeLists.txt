# SPDX-FileCopyrightText: 2026 UPBGE Developers
#
# SPDX-License-Identifier: GPL-2.0-or-later

add_library(extern_tinybvh INTERFACE)
target_include_directories(extern_tinybvh SYSTEM INTERFACE ".")
add_library(bf::extern::tinybvh ALIAS extern_tinybvh)

# Enable AVX2/FMA for tinybvh to eliminate SIMD warnings.
# tinybvh checks __AVX2__/__FMA__ which are only defined when compiling with /arch:AVX2 (MSVC) or -mavx2 -mfma (Clang/GCC).
if(WIN32 AND MSVC AND NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  target_compile_options(extern_tinybvh INTERFACE "/arch:AVX2")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag(-mavx2 COMPILER_SUPPORTS_AVX2)
  check_cxx_compiler_flag(-mfma COMPILER_SUPPORTS_FMA)
  if(COMPILER_SUPPORTS_AVX2 AND COMPILER_SUPPORTS_FMA)
    target_compile_options(extern_tinybvh INTERFACE "-mavx2" "-mfma")
  endif()
endif()
