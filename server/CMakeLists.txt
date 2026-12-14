# Phase 4.1: HTTP/1.1 + JSON server (ADR-019). Networking and JSON libraries are
# dependencies of this directory only, never of the `lodestone` library (ADR-001).
include(FetchContent)
FetchContent_Declare(httplib
  GIT_REPOSITORY https://github.com/yhirose/cpp-httplib
  GIT_TAG 1f59c57662156cc07bd7638b68534d90b430dff1  # v0.70.0
  GIT_SHALLOW FALSE)
FetchContent_Declare(nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
  URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
  DOWNLOAD_EXTRACT_TIMESTAMP ON)
set(HTTPLIB_USE_OPENSSL_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
set(HTTPLIB_USE_ZLIB_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
set(HTTPLIB_USE_BROTLI_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
set(HTTPLIB_USE_ZSTD_IF_AVAILABLE OFF CACHE BOOL "" FORCE)
set(HTTPLIB_COMPILE OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(httplib nlohmann_json)

find_package(Threads REQUIRED)
add_library(lodestone_http http_api.cc)
target_include_directories(lodestone_http PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# Third-party headers are SYSTEM so our -Wconversion etc. do not fire inside them.
get_target_property(_httplib_inc httplib::httplib INTERFACE_INCLUDE_DIRECTORIES)
get_target_property(_json_inc nlohmann_json::nlohmann_json INTERFACE_INCLUDE_DIRECTORIES)
target_include_directories(lodestone_http SYSTEM PUBLIC ${_httplib_inc} ${_json_inc})
target_link_libraries(lodestone_http PUBLIC lodestone Threads::Threads)

add_executable(lodestone_server main.cc)
target_link_libraries(lodestone_server PRIVATE lodestone_http)
