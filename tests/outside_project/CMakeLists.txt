# SPDX-License-Identifier: BSD-3-Clause
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
#
# A project that uses libverb-s3 as a subdirectory. The test outside_project builds it and runs its program.
cmake_minimum_required(VERSION 3.20)
project(outside_project LANGUAGES CXX)
enable_testing()

set(LIBRARY ${CMAKE_CURRENT_SOURCE_DIR}/../..)
add_subdirectory(${LIBRARY} libverb-s3)

# There must be nothing but the library: no tests that nobody asked for, and no target with another name that this
# project could want for itself.
get_property(targets DIRECTORY ${LIBRARY} PROPERTY BUILDSYSTEM_TARGETS)
get_property(tests DIRECTORY ${LIBRARY} PROPERTY TESTS)
if(NOT "${targets}" STREQUAL "libverb-s3" OR NOT "${tests}" STREQUAL "")
  message(FATAL_ERROR "libverb-s3 brought more than the library:\n  targets: ${targets}\n  tests: ${tests}")
endif()

# It has the name of the library's file. The command-line tool is called that, too.
add_executable(verb-s3 main.cc)
target_link_libraries(verb-s3 PRIVATE libverb-s3)
