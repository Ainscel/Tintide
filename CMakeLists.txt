cmake_minimum_required(VERSION 3.26)
project(Tintide VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Place all runtime artifacts in build/<preset>/bin so Tintide.exe and
# Tintide.TaskbarTap.dll stay side-by-side and share a single ACL folder.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

if(NOT MSVC)
  message(FATAL_ERROR "Tintide targets Windows 11 with MSVC (C++20).")
endif()

function(tintide_apply_warnings target_name)
  target_compile_options(${target_name} PRIVATE
    /std:c++20
    /W4
    /permissive-
    /utf-8
    /Zc:__cplusplus
    /EHsc
  )
endfunction()

# ---------------------------------------------------------------------------
# 1. Pure C++20 data contract headers (ZERO Windows/DX/WinRT dependencies)
# ---------------------------------------------------------------------------
add_library(tintide_core_types INTERFACE)
target_include_directories(tintide_core_types INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

# ---------------------------------------------------------------------------
# 2. Pure C++20 simulation static library (HARD BOUNDARY: no windows.h)
# ---------------------------------------------------------------------------
add_library(tintide_sim STATIC
  src/sim/tide_sim.cpp
  src/sim/pigment_sim.cpp
)
target_link_libraries(tintide_sim PUBLIC tintide_core_types)
tintide_apply_warnings(tintide_sim)

# ---------------------------------------------------------------------------
# 3. Host structured logger & Win32 RAII helpers
# ---------------------------------------------------------------------------
add_library(tintide_logger STATIC
  src/core/logger.cpp
)
target_link_libraries(tintide_logger PUBLIC tintide_core_types)
target_compile_definitions(tintide_logger PRIVATE
  WIN32_LEAN_AND_MEAN
  NOMINMAX
  UNICODE
  _UNICODE
)
tintide_apply_warnings(tintide_logger)

# ---------------------------------------------------------------------------
# 4. Ultra-thin XAML Diagnostics TAP DLL injected into explorer.exe
# ---------------------------------------------------------------------------
add_library(Tintide.TaskbarTap SHARED
  src/tap/dllmain.cpp
  src/tap/tap_logger.cpp
  src/tap/visual_tree_tap.cpp
  src/tap/watchdog.cpp
  src/tap/Tintide.TaskbarTap.def
)
set_target_properties(Tintide.TaskbarTap PROPERTIES
  OUTPUT_NAME "Tintide.TaskbarTap"
  PREFIX ""
)
target_include_directories(Tintide.TaskbarTap PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_definitions(Tintide.TaskbarTap PRIVATE
  WIN32_LEAN_AND_MEAN
  NOMINMAX
  UNICODE
  _UNICODE
)
target_link_libraries(Tintide.TaskbarTap PRIVATE
  windowsapp.lib
  ole32.lib
  oleaut32.lib
  runtimeobject.lib
)
tintide_apply_warnings(Tintide.TaskbarTap)

# ---------------------------------------------------------------------------
# 5. Main host process: Tintide.exe
# ---------------------------------------------------------------------------
add_executable(Tintide
  src/app/main.cpp
  src/app/tap_bridge.cpp
  src/render/d3d_renderer.cpp
  src/app/tintide.manifest
)
target_link_libraries(Tintide PRIVATE
  tintide_sim
  tintide_logger
  advapi32.lib
  d3d11.lib
  d3dcompiler.lib
  dcomp.lib
  dwmapi.lib
  dxgi.lib
  ole32.lib
  oleaut32.lib
  shell32.lib
  user32.lib
)
target_compile_definitions(Tintide PRIVATE
  WIN32_LEAN_AND_MEAN
  NOMINMAX
  UNICODE
  _UNICODE
  TINTIDE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)
tintide_apply_warnings(Tintide)
add_dependencies(Tintide Tintide.TaskbarTap)

# ---------------------------------------------------------------------------
# 6. Pure C++20 simulation unit tests
# ---------------------------------------------------------------------------
enable_testing()

add_executable(sim_tests
  tests/sim_tests.cpp
)
target_link_libraries(sim_tests PRIVATE tintide_sim)
tintide_apply_warnings(sim_tests)

add_test(NAME sim_tests COMMAND sim_tests)
