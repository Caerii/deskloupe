cmake_minimum_required(VERSION 3.20)
project(deskloupe VERSION 0.2.0 LANGUAGES CXX)

if(NOT WIN32)
  message(FATAL_ERROR "DeskLoupe is Windows-only (DXGI Desktop Duplication, DirectComposition).")
endif()

option(DESKLOUPE_SHARED "Build the library as a DLL" OFF)
option(DESKLOUPE_BUILD_APP "Build the DeskLoupe tray app" ON)
option(DESKLOUPE_BUILD_TESTS "Build the unit tests" ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(MSVC)
  add_compile_options(/W4 /permissive- /utf-8)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
endif()

if(DESKLOUPE_SHARED)
  set(_kind SHARED)
else()
  set(_kind STATIC)
endif()

add_library(deskloupe ${_kind}
  src/engine.cpp
  src/gpu.cpp
  src/cursor.cpp
  src/capture.cpp
  src/selftest.cpp)
add_library(deskloupe::deskloupe ALIAS deskloupe)
target_include_directories(deskloupe PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:include>)
target_link_libraries(deskloupe PRIVATE d3d11 dxgi dcomp d3dcompiler magnification user32 gdi32 ole32 windowsapp)
# deskloupe.h is plain C; motion.hpp needs C++17 (std::clamp).
target_compile_features(deskloupe PUBLIC cxx_std_17)
if(DESKLOUPE_SHARED)
  target_compile_definitions(deskloupe PUBLIC DESKLOUPE_SHARED PRIVATE DESKLOUPE_BUILDING)
endif()

if(DESKLOUPE_BUILD_APP)
  add_executable(deskloupe_app WIN32 app/main.cpp app/focus.cpp app/deskloupe.rc)
  set_target_properties(deskloupe_app PROPERTIES OUTPUT_NAME DeskLoupe)
  target_link_libraries(deskloupe_app PRIVATE deskloupe shell32 user32 advapi32 ole32 oleaut32)
endif()

if(DESKLOUPE_BUILD_TESTS)
  enable_testing()
  add_executable(motion_test tests/motion_test.cpp)
  target_include_directories(motion_test PRIVATE include)
  add_test(NAME motion COMMAND motion_test)
endif()

include(GNUInstallDirs)
install(TARGETS deskloupe EXPORT deskloupeTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/deskloupe DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT deskloupeTargets NAMESPACE deskloupe:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/deskloupe)
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/deskloupeConfig.cmake
  "include(\${CMAKE_CURRENT_LIST_DIR}/deskloupeTargets.cmake)\n")
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/deskloupeConfig.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/deskloupe)
if(DESKLOUPE_BUILD_APP)
  install(TARGETS deskloupe_app RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
