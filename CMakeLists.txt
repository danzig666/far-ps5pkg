# Builds the GPL-2.0-or-later package-reading core (ps5pkg_core) and the ps5pkgx command-line tool.
# The Far Manager / 7-Zip plugin and ps5img are built with build.cmd (MSVC) instead.
#
# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.16)
project(ps5pkg_core CXX C)

option(PS5PKG_GPL2_ONLY "Leave out the LGPL-3 metadata name table (pkg_names.inc)" OFF)
option(PS5PKG_BUILD_TOOLS "Build the ps5pkgx command-line tool" ON)

add_library(ps5pkg_core STATIC
  src/common.cpp
  src/crypto.cpp
  src/filesource.cpp
  src/kraken.cpp
  src/naps.cpp
  src/pfs.cpp
  src/pkg.cpp
  third_party/miniz/miniz.c)
target_include_directories(ps5pkg_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src
                                       PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz)
target_compile_features(ps5pkg_core PUBLIC cxx_std_17)
set_target_properties(ps5pkg_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(PS5PKG_GPL2_ONLY)
  target_compile_definitions(ps5pkg_core PRIVATE PS5PKG_NO_ENTRY_NAMES)
endif()
if(WIN32)
  target_compile_definitions(ps5pkg_core PUBLIC UNICODE _UNICODE NOMINMAX)
  target_link_libraries(ps5pkg_core PUBLIC bcrypt)
else()
  message(FATAL_ERROR "ps5pkg_core needs Windows for now (crypto.cpp uses Windows CNG)")
endif()
find_package(Threads REQUIRED)
target_link_libraries(ps5pkg_core PUBLIC Threads::Threads)

if(PS5PKG_BUILD_TOOLS)
  add_executable(ps5pkgx tools/ps5pkgx.cpp)
  target_link_libraries(ps5pkgx PRIVATE ps5pkg_core)
  if(MINGW)
    target_link_options(ps5pkgx PRIVATE -municode -static)
  endif()
endif()
