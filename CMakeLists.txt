cmake_minimum_required(VERSION 3.24)
project(lodestone VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(LODESTONE_BUILD_TESTS "Build unit tests" ON)
option(LODESTONE_BUILD_TOOLS "Build kill test and benchmarks" ON)
option(LODESTONE_BUILD_BASELINES "Build the D5 bench against hnswlib and FAISS (scripts/baselines-setup.sh first)" OFF)
set(LODESTONE_BASELINES_PREFIX "${CMAKE_SOURCE_DIR}/build/baselines" CACHE PATH "Where scripts/baselines-setup.sh put the baselines")
option(LODESTONE_BUILD_SERVER "Build the HTTP server (phase 4.1; fetches cpp-httplib and nlohmann/json)" ON)
option(LODESTONE_TEST_POINTS "Compile LODESTONE_TEST_POINT hooks (kill test 1.6c)" OFF)
set(LODESTONE_SANITIZER "" CACHE STRING "address | thread | undefined | empty")
set(LODESTONE_MUTANT "" CACHE STRING "Broken build for the mutation check: skip_fsync | ack_before_flush | publish_before_write")

add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion)

if(LODESTONE_SANITIZER STREQUAL "address")
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
elseif(LODESTONE_SANITIZER STREQUAL "thread")
  add_compile_options(-fsanitize=thread)
  add_link_options(-fsanitize=thread)
elseif(LODESTONE_SANITIZER STREQUAL "undefined")
  add_compile_options(-fsanitize=undefined -fno-sanitize-recover=all)
  add_link_options(-fsanitize=undefined)
elseif(NOT LODESTONE_SANITIZER STREQUAL "")
  message(FATAL_ERROR "Unknown LODESTONE_SANITIZER '${LODESTONE_SANITIZER}'")
endif()

add_library(lodestone
  src/crc32c.cc
  src/distance.cc
  src/format.cc
  src/io.cc
  src/store.cc
  src/wal.cc
  src/test_point.cc
)
target_include_directories(lodestone PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

if(LODESTONE_TEST_POINTS)
  target_compile_definitions(lodestone PUBLIC LODESTONE_TEST_POINTS)
endif()

if(LODESTONE_MUTANT STREQUAL "skip_fsync")
  target_compile_definitions(lodestone PUBLIC LODESTONE_MUTANT_SKIP_FSYNC)
  message(WARNING "MUTANT BUILD: fsync skipped. For the mutation check only.")
elseif(LODESTONE_MUTANT STREQUAL "ack_before_flush")
  target_compile_definitions(lodestone PUBLIC LODESTONE_MUTANT_ACK_BEFORE_FLUSH)
  message(WARNING "MUTANT BUILD: ack before flush. For the mutation check only.")
elseif(LODESTONE_MUTANT STREQUAL "publish_before_write")
  target_compile_definitions(lodestone PUBLIC LODESTONE_MUTANT_PUBLISH_BEFORE_WRITE)
  message(WARNING "MUTANT BUILD: slot published before its vector is written. For the D3 mutation check only.")
elseif(NOT LODESTONE_MUTANT STREQUAL "")
  message(FATAL_ERROR "Unknown LODESTONE_MUTANT '${LODESTONE_MUTANT}'")
endif()

if(LODESTONE_BUILD_SERVER)
  add_subdirectory(server)
endif()

if(LODESTONE_BUILD_TOOLS)
  add_subdirectory(tools)
endif()

if(LODESTONE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
