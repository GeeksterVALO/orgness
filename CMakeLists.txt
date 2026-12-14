cmake_minimum_required(VERSION 3.20)
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()

project(orgness
  VERSION 0.1.0
  LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(ORGNESS_BUILD_TESTS "Build tests for the selected applications" ON)
option(ORGNESS_BUILD_DESKTOP "Build the Qt desktop application" ${WIN32})
if(WIN32)
  set(_orgness_default_tui OFF)
else()
  set(_orgness_default_tui ON)
endif()
option(ORGNESS_BUILD_TUI "Build the Linux terminal application" ${_orgness_default_tui})
if(ORGNESS_BUILD_TESTS)
  enable_testing()
endif()
include(FetchContent)

# ── nlohmann_json ─────────────────────────────────────────────────────────────
if(ORGNESS_BUILD_DESKTOP)
  find_package(nlohmann_json 3.11 QUIET)
endif()
if(NOT TARGET nlohmann_json::nlohmann_json)
  set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
  set(JSON_Install OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz
    URL_HASH SHA256=42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa
  )
  FetchContent_MakeAvailable(nlohmann_json)
endif()

# ── spdlog ────────────────────────────────────────────────────────────────────
set(SPDLOG_USE_STD_FORMAT ON CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
  spdlog
  URL https://github.com/gabime/spdlog/archive/refs/tags/v1.17.0.tar.gz
  URL_HASH SHA256=d8862955c6d74e5846b3f580b1605d2428b11d97a410d86e2fb13e857cd3a744
)
FetchContent_MakeAvailable(spdlog)

if(UNIX AND NOT ORGNESS_BUILD_TUI)
  find_package(CURL 7.80 QUIET)
endif()
if(NOT TARGET CURL::libcurl)
  # ── libcurl ───────────────────────────────────────────────────────────────────
  set(_orgness_had_shared FALSE)
  if(DEFINED BUILD_SHARED_LIBS)
    set(_orgness_had_shared TRUE)
    set(_orgness_saved_shared "${BUILD_SHARED_LIBS}")
  endif()
  set(_orgness_had_testing FALSE)
  if(DEFINED BUILD_TESTING)
    set(_orgness_had_testing TRUE)
    set(_orgness_saved_testing "${BUILD_TESTING}")
  endif()

  set(BUILD_SHARED_LIBS OFF)
  set(BUILD_TESTING OFF)
  set(BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
  set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
  set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(BUILD_LIBCURL_DOCS OFF CACHE BOOL "" FORCE)
  set(BUILD_MISC_DOCS OFF CACHE BOOL "" FORCE)
  set(ENABLE_CURL_MANUAL OFF CACHE BOOL "" FORCE)
  set(CURL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
  set(CURL_ENABLE_EXPORT_TARGET OFF CACHE BOOL "" FORCE)
  set(HTTP_ONLY ON CACHE BOOL "" FORCE)
  if(WIN32)
    set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
    set(CURL_USE_SCHANNEL ON CACHE BOOL "" FORCE)
    set(CURL_USE_OPENSSL OFF CACHE BOOL "" FORCE)
  else()
    set(CURL_USE_OPENSSL ON CACHE BOOL "" FORCE)
  endif()

  FetchContent_Declare(
    curl
    URL https://github.com/curl/curl/releases/download/curl-8_24_0/curl-8.24.0.tar.xz
    URL_HASH SHA256=fc2186817a3966cc99567da5d7284bcd5ed0538d654a634f666ebeeeebe4b174
  )
  FetchContent_MakeAvailable(curl)

  if(_orgness_had_shared)
    set(BUILD_SHARED_LIBS "${_orgness_saved_shared}")
  else()
    unset(BUILD_SHARED_LIBS)
  endif()
  if(_orgness_had_testing)
    set(BUILD_TESTING "${_orgness_saved_testing}")
  else()
    unset(BUILD_TESTING)
  endif()
endif()

if(ORGNESS_BUILD_DESKTOP)
  add_subdirectory(desktop)
endif()
if(NOT ORGNESS_BUILD_TUI)
  return()
endif()

# ── FTXUI-kitty ───────────────────────────────────────────────────────────────
set(FTXUI_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_MODULES OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TESTS_FUZZER OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TERMINAL ON CACHE BOOL "" FORCE)
set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(FTXUI_QUIET ON CACHE BOOL "" FORCE)

FetchContent_Declare(
  ftxui_kitty
  GIT_REPOSITORY https://github.com/OlegShishlyannikov/FTXUI-kitty.git
  GIT_TAG main
  GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(ftxui_kitty)

# ── ftxui-org (pulls tree-sitter, tree-sitter-org, SDL3 via FetchContent) ─────
set(FTXUI_ORG_BUILD_MEDIA ON CACHE BOOL "" FORCE)

FetchContent_Declare(
  ftxui_org
  GIT_REPOSITORY https://github.com/OlegShishlyannikov/ftxui-org.git
  GIT_TAG main
  GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(ftxui_org)

# ── System C libraries ────────────────────────────────────────────────────────
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(LIBMAGIC REQUIRED IMPORTED_TARGET libmagic)
pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)

add_library(orgness_lib STATIC
  src/llm/anthropic_provider.cpp
  src/llm/attachments.cpp
  src/llm/bg_process.cpp
  src/llm/config.cpp
  src/llm/context.cpp
  src/llm/file_tools.cpp
  src/llm/global_config.cpp
  src/llm/global_cache.cpp
  src/llm/secret_posix.cpp
  src/llm/http_stream.cpp
  src/llm/instructions.cpp
  src/llm/mcp_client.cpp
  src/llm/openai_provider.cpp
  src/llm/org_tools.cpp
  src/llm/policy.cpp
  src/llm/runner.cpp
  src/llm/sandbox.cpp
  src/llm/sse.cpp
  src/llm/subagents.cpp
  src/llm/web_tools.cpp
  src/org/document.cpp
  src/org/save_posix.cpp
  src/org/parser.cpp
  src/org/schedule.cpp
  src/org/sparse_filter.cpp
  src/ui/i18n.cpp
  src/ui/session_manager.cpp
  src/ui/tree_state.cpp
  src/ui/viewer_app.cpp
  src/util/babel.cpp
  src/util/org_example.cpp
  src/util/checkpoints.cpp
  src/util/file_kind.cpp
  src/util/hooks.cpp
  src/util/log.cpp
)

target_include_directories(orgness_lib PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(orgness_lib PUBLIC
  ftxui-kitty::ftxui-kitty
  ftxui-kitty::term
  ftxui-org::ftxui-org
  ftxui-org::media
  PkgConfig::LIBMAGIC
  CURL::libcurl
  nlohmann_json::nlohmann_json
  spdlog::spdlog_header_only
  PkgConfig::SYSTEMD
  Threads::Threads
)
target_compile_definitions(orgness_lib PUBLIC
  SPDLOG_USE_STD_FORMAT
)
target_compile_options(orgness_lib PRIVATE
  -Wall -Wextra -Wpedantic
)

add_executable(orgness
  src/main.cpp
)
target_link_libraries(orgness PRIVATE orgness_lib)
target_compile_options(orgness PRIVATE
  -Wall -Wextra -Wpedantic
)

if(ORGNESS_BUILD_TESTS)
  enable_testing()

  set(CATCH_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
  set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    Catch2
    URL https://github.com/catchorg/Catch2/archive/refs/tags/v3.16.1.tar.gz
  )
  FetchContent_MakeAvailable(Catch2)
  list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
  include(Catch)

  add_executable(orgness_tests
    tests/test_org_parser.cpp
    tests/test_schedule.cpp
    tests/test_i18n.cpp
    tests/test_sparse_filter.cpp
    tests/test_tree_state.cpp
    tests/test_ftxui_org.cpp
    tests/test_ftxui_media.cpp
    tests/test_babel.cpp
    tests/test_file_kind.cpp
    tests/test_global_config.cpp
    tests/test_policy_sandbox.cpp
    tests/test_instructions.cpp
    tests/test_phase5.cpp
    tests/test_phase6.cpp
    tests/test_session_manager.cpp
    tests/test_llm_core.cpp
  )
  target_link_libraries(orgness_tests PRIVATE
    orgness_lib
    Catch2::Catch2WithMain
  )
  target_compile_definitions(orgness_tests PRIVATE
    ORGNESS_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
  )
  target_compile_options(orgness_tests PRIVATE
    -Wall -Wextra -Wpedantic
  )
  catch_discover_tests(orgness_tests)
endif()
