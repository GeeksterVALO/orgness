find_package(Qt6 6.4 REQUIRED COMPONENTS Widgets Network MultimediaWidgets)

# Share the TUI's two standalone math and Unicode translation units.
# Skip their terminal, SDL and grammar build trees in desktop-only builds.
FetchContent_Declare(desktop_org
  URL https://codeload.github.com/OlegShishlyannikov/ftxui-org/tar.gz/16cbb74d1de4fe8a4d6668ff6db1a1f2923bcf45
  URL_HASH SHA256=186dcd242def2f192a60156b38f57f699201d3faee7c50912308ea47d4791962
  SOURCE_SUBDIR src/desktop_math_only)
FetchContent_Declare(desktop_kitty
  URL https://codeload.github.com/OlegShishlyannikov/FTXUI-kitty/tar.gz/eb46e842c1e431e92d562fae826477c7036920b2
  URL_HASH SHA256=649d581d96ba02f4984b5d5a412c1849bf796a37e8a9f69feb124e78900f4c13
  SOURCE_SUBDIR src/desktop_math_only)
FetchContent_MakeAvailable(desktop_org desktop_kitty)
add_library(orgness_math STATIC
  ${desktop_org_SOURCE_DIR}/src/latex_unicode.cpp
  ${desktop_kitty_SOURCE_DIR}/src/ftxui-kitty/screen/string.cpp)
target_include_directories(orgness_math PUBLIC ${desktop_org_SOURCE_DIR}/include
  PRIVATE ${desktop_kitty_SOURCE_DIR}/include ${desktop_kitty_SOURCE_DIR}/src)
if(MSVC)
  target_compile_options(orgness_math PRIVATE /utf-8)
endif()

set(core "${PROJECT_SOURCE_DIR}/src")
add_library(orgness_desktop_core STATIC
  ${core}/org/parser.cpp
  ${core}/org/document.cpp
  ${core}/org/schedule.cpp
  ${core}/org/sparse_filter.cpp
  ${core}/ui/tree_state.cpp
  ${core}/util/org_example.cpp
  ${core}/llm/context.cpp
  ${core}/llm/config.cpp
  ${core}/llm/global_config.cpp
  ${core}/llm/openai_provider.cpp
  ${core}/llm/anthropic_provider.cpp
  ${core}/llm/sse.cpp
  ${core}/llm/attachments.cpp
  ${core}/llm/bg_process.cpp
  ${core}/llm/file_tools.cpp
  ${core}/llm/global_cache.cpp
  ${core}/llm/http_stream.cpp
  ${core}/llm/instructions.cpp
  ${core}/llm/mcp_client.cpp
  ${core}/llm/org_tools.cpp
  ${core}/llm/policy.cpp
  ${core}/llm/runner.cpp
  ${core}/llm/sandbox.cpp
  ${core}/llm/secret_posix.cpp
  ${core}/llm/subagents.cpp
  ${core}/llm/web_tools.cpp
  ${core}/ui/session_manager.cpp
  ${core}/util/babel.cpp
  ${core}/util/checkpoints.cpp
  ${core}/util/file_kind.cpp
  ${core}/util/hooks.cpp
  storage.cpp language.cpp desktop_support.cpp)
target_compile_definitions(orgness_desktop_core PRIVATE ORGNESS_QT_MIME SPDLOG_USE_STD_FORMAT)
target_link_libraries(orgness_desktop_core PRIVATE spdlog::spdlog_header_only CURL::libcurl)
if(WIN32)
  target_sources(orgness_desktop_core PRIVATE windows_process.cpp)
  target_link_libraries(orgness_desktop_core PRIVATE ws2_32)
  if(MSVC)
    target_link_options(orgness_desktop_core INTERFACE
      "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/utf8.manifest")
  endif()
endif()
target_include_directories(orgness_desktop_core PUBLIC "${core}" "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(orgness_desktop_core PUBLIC Qt6::Network nlohmann_json::nlohmann_json)
if(MSVC)
  target_compile_options(orgness_desktop_core PUBLIC /utf-8 /permissive- /bigobj /Zc:__cplusplus)
  target_compile_definitions(orgness_desktop_core PUBLIC NOMINMAX _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(orgness_desktop_core PUBLIC -Wall -Wextra -Wpedantic)
endif()
target_compile_definitions(orgness_desktop_core PUBLIC QT_NO_KEYWORDS)

add_library(orgness_desktop_ui STATIC window.cpp panels.cpp actions.cpp sessions.cpp
  activities.cpp runtime.cpp review.cpp calendar.cpp media.cpp editing.cpp commands.cpp blocks.cpp)
target_link_libraries(orgness_desktop_ui PUBLIC orgness_desktop_core Qt6::Widgets Qt6::MultimediaWidgets PRIVATE orgness_math)
add_executable(orgness-gui WIN32 main.cpp)
target_link_libraries(orgness-gui PRIVATE orgness_desktop_ui)
install(TARGETS orgness-gui RUNTIME DESTINATION bin)

if(ORGNESS_BUILD_TESTS)
  add_executable(engine_integration tests/engine.cpp)
  target_link_libraries(engine_integration PRIVATE orgness_desktop_core)
  add_test(NAME desktop_engine COMMAND engine_integration)
  set_tests_properties(desktop_engine PROPERTIES TIMEOUT 25)
  add_executable(document_integration tests/document.cpp)
  target_link_libraries(document_integration PRIVATE orgness_desktop_core)
  add_test(NAME desktop_document COMMAND document_integration)
  find_package(Qt6 6.4 REQUIRED COMPONENTS Test)
  add_executable(agent_integration tests/agents.cpp)
  target_link_libraries(agent_integration PRIVATE orgness_desktop_ui)
  add_test(NAME desktop_agents COMMAND agent_integration)
  add_executable(desktop_integration tests/gui.cpp)
  target_link_libraries(desktop_integration PRIVATE orgness_desktop_ui Qt6::Test)
  add_test(NAME desktop_window COMMAND desktop_integration -platform offscreen)
  add_executable(workbench_integration tests/workbench.cpp)
  target_link_libraries(workbench_integration PRIVATE orgness_desktop_ui Qt6::Test)
  add_test(NAME desktop_workbench COMMAND workbench_integration -platform offscreen)
  set_tests_properties(desktop_agents desktop_window desktop_workbench PROPERTIES TIMEOUT 30)
endif()
