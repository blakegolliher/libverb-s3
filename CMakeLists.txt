# SPDX-License-Identifier: BSD-3-Clause
# Copyright (C) 2026 Blake Golliher (github.com/blakegolliher)
cmake_minimum_required(VERSION 3.20)
project(libverb-s3 VERSION 0.1.0 LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -g1")
set(CMAKE_POSITION_INDEPENDENT_CODE ON) # So that it can become a part of a shared library.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON) # For scripts/lint.sh.

# For all code of this project. -Wnull-dereference is not here, because GCC 13 finds something in its own library.
set(WARNINGS -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wold-style-cast -Wcast-qual -Wshadow -Wformat=2
  -Wimplicit-fallthrough)

find_package(Threads REQUIRED)
find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
# Only the headers. The libraries are loaded at run time, see src/verbs_loader.cc.
find_path(VERBS_INCLUDE infiniband/mlx5dv.h REQUIRED)

# The library. It has no interface that stays the same yet, so nothing gets installed.
add_library(verb-s3 STATIC
  src/answer.cc
  src/arrival.cc
  src/buffer.cc
  src/cancel.cc
  src/control_request.cc
  src/endpoint.cc
  src/engine.cc
  src/file.cc
  src/io_pool.cc
  src/listing.cc
  src/memory_limits.cc
  src/multipart.cc
  src/nic.cc
  src/numa.cc
  src/plan.cc
  src/program_buffer.cc
  src/protocol.cc
  src/range.cc
  src/rdma.cc
  src/rdma_device.cc
  src/request_log.cc
  src/response_parser.cc
  src/route.cc
  src/run_state.cc
  src/run_stats.cc
  src/s3_config.cc
  src/s3_connection.cc
  src/s3_message.cc
  src/s3_operations.cc
  src/s3_url.cc
  src/session.cc
  src/signing.cc
  src/slot_buffer.cc
  src/util.cc
  src/verbs_loader.cc
  src/wire_request.cc
  src/worker.cc
  src/xml.cc)
target_compile_options(verb-s3 PRIVATE ${WARNINGS})
target_include_directories(verb-s3 PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_include_directories(verb-s3 SYSTEM PUBLIC ${VERBS_INCLUDE})
target_link_libraries(verb-s3 PUBLIC CURL::libcurl OpenSSL::Crypto Threads::Threads ${CMAKE_DL_LIBS})

enable_testing()

# Every header must compile alone. The second list is what needs no connection: the planning, the settings and RDMA. It
# has to do without libcurl, so that those can be tested, and read, without the network.
file(GLOB HEADERS CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/*.h)
set(HEADERS_WITHOUT_CURL buffer endpoint file listing memory_limits nic numa plan program_buffer protocol rdma route
  run_stats s3_config s3_url session signing util xml)
foreach(name ${HEADERS_WITHOUT_CURL})
  if(NOT EXISTS ${CMAKE_SOURCE_DIR}/src/${name}.h)
    message(FATAL_ERROR "HEADERS_WITHOUT_CURL names ${name}, but there is no src/${name}.h.")
  endif()
endforeach()
set(HEADER_CHECKS)
foreach(header ${HEADERS})
  get_filename_component(name ${header} NAME_WE)
  set(check "#include \"${name}.h\"\n#include \"${name}.h\"  // must not matter\n")
  if(name IN_LIST HEADERS_WITHOUT_CURL)
    string(APPEND check "#ifdef LIBCURL_VERSION_NUM\n#error \"${name}.h includes libcurl\"\n#endif\n")
  endif()
  file(CONFIGURE OUTPUT header_checks/${name}.cc CONTENT "${check}" @ONLY)
  list(APPEND HEADER_CHECKS ${CMAKE_BINARY_DIR}/header_checks/${name}.cc)
endforeach()
add_library(header_checks OBJECT ${HEADER_CHECKS})
target_compile_options(header_checks PRIVATE ${WARNINGS})
target_link_libraries(header_checks PRIVATE verb-s3)

# Offline tests with a fake store and a fake NIC.
add_library(test_support STATIC tests/support/fake_home.cc tests/support/fake_nic.cc tests/support/fake_store.cc
  tests/support/fake_system.cc tests/support/locked_memory.cc tests/support/privileges.cc
  tests/support/temporary_directory.cc tests/support/testing.cc tests/support/testing_main.cc)
target_compile_options(test_support PRIVATE ${WARNINGS})
target_include_directories(test_support PUBLIC ${CMAKE_SOURCE_DIR}/tests)
target_link_libraries(test_support PUBLIC verb-s3)
set(TESTS
  arrival_test
  cancel_test
  engine_failure_test
  engine_lifecycle_test
  engine_test
  file_test
  memory_limits_test
  plan_test
  program_buffer_test
  protocol_test
  range_test
  rdma_test
  request_log_test
  route_test
  s3_config_test
  s3_operations_test
  s3_test
  session_test
  signing_test
  slot_time_test
  util_test
  xml_test)
# No test can be forgotten here, and none can get lost unnoticed.
file(GLOB TEST_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/*_test.cc)
list(TRANSFORM TEST_FILES REPLACE "^.*/([^/]+)\\.cc$" "\\1")
if(NOT TESTS STREQUAL TEST_FILES)
  message(FATAL_ERROR "The list of tests isn't what is in tests/:\n  ${TESTS}\n  ${TEST_FILES}")
endif()
foreach(t ${TESTS})
  add_executable(${t} tests/${t}.cc)
  target_compile_options(${t} PRIVATE ${WARNINGS})
  target_link_libraries(${t} PRIVATE test_support)
  add_test(NAME ${t} COMMAND ${t})
  # 77 is kSkippedExitCode of tests/support/testing.h.
  set_tests_properties(${t} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
endforeach()

# Stand-ins for the two RDMA libraries. They have the same file names, and rdma_test finds them first.
add_library(fake_ibverbs SHARED tests/support/fake_ibverbs.cc)
add_library(fake_mlx5 SHARED tests/support/fake_mlx5.cc)
set_target_properties(fake_ibverbs PROPERTIES OUTPUT_NAME ibverbs)
set_target_properties(fake_mlx5 PROPERTIES OUTPUT_NAME mlx5)
foreach(library fake_ibverbs fake_mlx5)
  set_target_properties(${library} PROPERTIES SOVERSION 1 LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/fake_libraries)
  target_compile_options(${library} PRIVATE ${WARNINGS})
  target_include_directories(${library} PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/tests)
  target_include_directories(${library} SYSTEM PRIVATE ${VERBS_INCLUDE})
endforeach()
target_link_libraries(fake_mlx5 PRIVATE fake_ibverbs)
target_link_libraries(rdma_test PRIVATE fake_mlx5 fake_ibverbs)

# They measure short times.
set_tests_properties(cancel_test engine_lifecycle_test route_test slot_time_test PROPERTIES RUN_SERIAL ON)

# It has its own versions of some functions of the library, for example to open fake NICs. They come first and win.
target_link_options(session_test PRIVATE LINKER:--allow-multiple-definition)

# Lets calls to the system and to libcurl fail, see tests/support/failures.h.
target_sources(engine_failure_test PRIVATE tests/support/failures.cc)
foreach(f mmap munmap curl_multi_init curl_multi_cleanup curl_easy_init curl_easy_cleanup curl_easy_setopt
  curl_slist_append curl_multi_add_handle curl_multi_remove_handle curl_multi_perform curl_multi_poll
  curl_multi_wakeup
  # Starts a std::thread.
  _ZNSt6thread15_M_start_threadESt10unique_ptrINS_6_StateESt14default_deleteIS1_EEPFvvE)
  target_link_options(engine_failure_test PRIVATE LINKER:--wrap=${f})
endforeach()
set_tests_properties(engine_failure_test PROPERTIES TIMEOUT 300)
