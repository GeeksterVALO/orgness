find_package(Qt6 6.4 REQUIRED COMPONENTS Widgets Network)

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
  storage.cpp transport.cpp)
target_include_directories(orgness_desktop_core PUBLIC "${core}" "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(orgness_desktop_core PUBLIC Qt6::Network nlohmann_json::nlohmann_json)
if(MSVC)
  target_compile_options(orgness_desktop_core PUBLIC /utf-8 /permissive- /bigobj /Zc:__cplusplus)
  target_compile_definitions(orgness_desktop_core PUBLIC NOMINMAX _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(orgness_desktop_core PUBLIC -Wall -Wextra -Wpedantic)
endif()
target_compile_definitions(orgness_desktop_core PUBLIC QT_NO_KEYWORDS)

add_library(orgness_desktop_ui STATIC window.cpp panels.cpp actions.cpp sessions.cpp)
target_link_libraries(orgness_desktop_ui PUBLIC orgness_desktop_core Qt6::Widgets)
add_executable(orgness-gui WIN32 main.cpp)
target_link_libraries(orgness-gui PRIVATE orgness_desktop_ui)
install(TARGETS orgness-gui RUNTIME DESTINATION bin)

if(ORGNESS_BUILD_TESTS)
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
  set_tests_properties(desktop_agents desktop_window PROPERTIES TIMEOUT 30)
endif()
