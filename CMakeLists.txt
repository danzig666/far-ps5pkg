# Builds the GPL-2.0-or-later package-reading core (ps5pkg_core) and the ps5pkgx command-line tool.
# The Far Manager / 7-Zip plugin is built with build.cmd (MSVC) instead; the ps5img command-line tool
# has its own repository (https://github.com/danzig666/ps5img).
#
# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.16)
project(ps5pkg_core CXX C)

option(PS5PKG_GPL2_ONLY "Leave out the LGPL-3 metadata name table (pkg_names.inc)" OFF)
option(PS5PKG_BUILD_TOOLS "Build the ps5pkgx command-line tool" ON)
# Extra compile options for ps5pkg_core only, e.g. to match a host program's exception model. ps5pkgx
# always gets its own copy of the core built with the default options.
set(PS5PKG_CORE_COMPILE_OPTIONS "" CACHE STRING "Extra compile options for the ps5pkg_core library")

if(NOT WIN32)
  message(FATAL_ERROR "ps5pkg_core needs Windows for now (crypto.cpp uses Windows CNG)")
endif()
find_package(Threads REQUIRED)

function(ps5pkg_add_core name)
  add_library(${name} STATIC
    src/common.cpp
    src/crypto.cpp
    src/exfat.cpp
    src/filesource.cpp
    src/image.cpp
    src/kraken.cpp
    src/naps.cpp
    src/pfs.cpp
    src/pkg.cpp
    src/ufs2.cpp
    third_party/miniz/miniz.c)
  target_include_directories(${name} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src
                                     PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/miniz)
  target_compile_features(${name} PUBLIC cxx_std_17)
  set_target_properties(${name} PROPERTIES POSITION_INDEPENDENT_CODE ON)
  if(PS5PKG_GPL2_ONLY)
    target_compile_definitions(${name} PRIVATE PS5PKG_NO_ENTRY_NAMES)
  endif()
  target_compile_definitions(${name} PUBLIC UNICODE _UNICODE NOMINMAX)
  target_link_libraries(${name} PUBLIC bcrypt Threads::Threads)
endfunction()

ps5pkg_add_core(ps5pkg_core)
if(PS5PKG_CORE_COMPILE_OPTIONS)
  target_compile_options(ps5pkg_core PRIVATE ${PS5PKG_CORE_COMPILE_OPTIONS})
endif()

if(PS5PKG_BUILD_TOOLS)
  ps5pkg_add_core(ps5pkg_core_tool)
  add_executable(ps5pkgx tools/ps5pkgx.cpp)
  target_link_libraries(ps5pkgx PRIVATE ps5pkg_core_tool)
  if(MINGW)
    target_link_options(ps5pkgx PRIVATE -municode -static)
  endif()
endif()
