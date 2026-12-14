include(FetchContent)
find_package(GTest 1.14 QUIET)
if(NOT GTest_FOUND)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/releases/download/v1.17.0/googletest-1.17.0.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP ON)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
endif()
include(GoogleTest)

add_executable(lodestone_tests
  crc32c_test.cc
  exact_index_test.cc
  recovery_test.cc
  store_test.cc
  concurrency_test.cc
  vector_table_test.cc
  hnsw_test.cc
  index_file_test.cc
)
target_link_libraries(lodestone_tests PRIVATE lodestone GTest::gtest_main)
target_include_directories(lodestone_tests PRIVATE ${CMAKE_SOURCE_DIR}/tools/common ${CMAKE_SOURCE_DIR}/src)
gtest_discover_tests(lodestone_tests DISCOVERY_TIMEOUT 30)

if(TARGET lodestone_http)
  add_executable(lodestone_server_tests server_test.cc)
  target_link_libraries(lodestone_server_tests PRIVATE lodestone_http GTest::gtest_main)
  gtest_discover_tests(lodestone_server_tests DISCOVERY_TIMEOUT 30)
endif()

find_package(Python3 COMPONENTS Interpreter QUIET)
if(TARGET lodestone_server AND Python3_FOUND)
  add_test(NAME PythonClient.EndToEnd
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/clients/python/test_client.py $<TARGET_FILE:lodestone_server>)
endif()
