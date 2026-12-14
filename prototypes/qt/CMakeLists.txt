cmake_minimum_required(VERSION 3.20)
project(orgness_preview LANGUAGES CXX)

find_package(Qt6 6.4 REQUIRED COMPONENTS Widgets)

add_library(preview_ui STATIC session.cpp widgets.cpp workspace.cpp outline.cpp thread.cpp map.cpp)
target_compile_features(preview_ui PUBLIC cxx_std_20)
target_link_libraries(preview_ui PUBLIC Qt6::Widgets)

add_executable(orgness-preview main.cpp)
target_link_libraries(orgness-preview PRIVATE preview_ui)

include(CTest)
if(BUILD_TESTING)
  find_package(Qt6 6.4 REQUIRED COMPONENTS Test)
  add_executable(preview_tests integration.cpp)
  target_link_libraries(preview_tests PRIVATE preview_ui Qt6::Test)
  add_test(NAME preview_navigation COMMAND preview_tests)
  set_tests_properties(preview_navigation PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  foreach(target preview_ui orgness-preview preview_tests)
    if(TARGET ${target})
      target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
  endforeach()
endif()
