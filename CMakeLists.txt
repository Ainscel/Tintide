cmake_minimum_required(VERSION 3.26)
project(Tintide VERSION 1.3.2 LANGUAGES CXX)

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

# Release uses static CRT (/MT) for zero VC++ Redistributable dependency and
# self-contained TAP DLL injection; Debug keeps dynamic debug CRT (/MDd).
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:DebugDLL>")

find_program(TINTIDE_FXC_EXECUTABLE NAMES fxc REQUIRED)

set(TINTIDE_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${TINTIDE_GENERATED_DIR}/core")
file(MAKE_DIRECTORY "${TINTIDE_GENERATED_DIR}/app")
file(MAKE_DIRECTORY "${TINTIDE_GENERATED_DIR}/shaders")

configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/src/core/version.hpp.in"
  "${TINTIDE_GENERATED_DIR}/core/version.hpp"
  @ONLY
)
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/src/app/tintide.manifest.in"
  "${TINTIDE_GENERATED_DIR}/app/tintide.manifest"
  @ONLY
)
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/src/app/tintide.rc.in"
  "${TINTIDE_GENERATED_DIR}/app/tintide.rc"
  @ONLY
)

set(TINTIDE_RIVER_HLSL "${CMAKE_CURRENT_SOURCE_DIR}/shaders/river.hlsl")
set(TINTIDE_RIVER_VS_DXBC_HEADER "${TINTIDE_GENERATED_DIR}/shaders/river_vs_dxbc.h")
set(TINTIDE_RIVER_PS_DXBC_HEADER "${TINTIDE_GENERATED_DIR}/shaders/river_ps_dxbc.h")

add_custom_command(
  OUTPUT "${TINTIDE_RIVER_VS_DXBC_HEADER}"
  COMMAND "${TINTIDE_FXC_EXECUTABLE}" /nologo /T vs_5_0 /E VSMain /O3
          /Fh "${TINTIDE_RIVER_VS_DXBC_HEADER}" /Vn g_riverVsDxbc
          "${TINTIDE_RIVER_HLSL}"
  DEPENDS "${TINTIDE_RIVER_HLSL}"
  COMMENT "Precompiling river.hlsl VSMain (vs_5_0 /O3) to embedded DXBC"
  VERBATIM
)

add_custom_command(
  OUTPUT "${TINTIDE_RIVER_PS_DXBC_HEADER}"
  COMMAND "${TINTIDE_FXC_EXECUTABLE}" /nologo /T ps_5_0 /E PSMain /O3
          /Fh "${TINTIDE_RIVER_PS_DXBC_HEADER}" /Vn g_riverPsDxbc
          "${TINTIDE_RIVER_HLSL}"
  DEPENDS "${TINTIDE_RIVER_HLSL}"
  COMMENT "Precompiling river.hlsl PSMain (ps_5_0 /O3) to embedded DXBC"
  VERBATIM
)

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
  "${TINTIDE_GENERATED_DIR}"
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
# 2b. Pure C++20 config JSON codec (ZERO Windows/DX/WinRT dependencies)
# ---------------------------------------------------------------------------
add_library(tintide_config_codec STATIC
  src/core/config_codec.cpp
)
target_link_libraries(tintide_config_codec PUBLIC tintide_core_types)
tintide_apply_warnings(tintide_config_codec)

# ---------------------------------------------------------------------------
# 2c. Pure C++20 window classifier & velocity tracker (ZERO Windows headers)
# ---------------------------------------------------------------------------
add_library(tintide_window_classifier STATIC
  src/sensors/window_classifier.cpp
)
target_link_libraries(tintide_window_classifier PUBLIC tintide_core_types)
tintide_apply_warnings(tintide_window_classifier)

# ---------------------------------------------------------------------------
# 2d. Pure C++20 OKLab palette extractor & debouncer (ZERO Windows headers)
# ---------------------------------------------------------------------------
add_library(tintide_palette_extractor STATIC
  src/sensors/palette_extractor.cpp
)
target_link_libraries(tintide_palette_extractor PUBLIC tintide_core_types)
tintide_apply_warnings(tintide_palette_extractor)

# ---------------------------------------------------------------------------
# 2e. Pure C++20 GitHub Releases update logic (ZERO Windows headers)
# ---------------------------------------------------------------------------
add_library(tintide_update_logic STATIC
  src/core/update_logic.cpp
)
target_link_libraries(tintide_update_logic PUBLIC tintide_core_types)
tintide_apply_warnings(tintide_update_logic)

# ---------------------------------------------------------------------------
# 3. Host structured logger & Win32 RAII helpers
# ---------------------------------------------------------------------------
add_library(tintide_logger STATIC
  src/core/app_paths.cpp
  src/core/logger.cpp
)
target_link_libraries(tintide_logger
  PUBLIC tintide_core_types
  PRIVATE ole32.lib shell32.lib
)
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
# 5. Main host process: Tintide.exe (WIN32 GUI subsystem — zero console window)
# ---------------------------------------------------------------------------
add_executable(Tintide WIN32
  src/app/main.cpp
  src/app/config_store.cpp
  src/app/settings_ui.cpp
  src/app/startup_manager.cpp
  src/app/tap_bridge.cpp
  src/app/tray.cpp
  src/app/tray_menu.cpp
  src/app/updater.cpp
  src/core/file_watcher.cpp
  src/render/d3d_renderer.cpp
  src/render/frame_pacer.cpp
  src/render/shader_watcher.cpp
  src/sensors/color_sampler.cpp
  src/sensors/taskbar_tracker.cpp
  src/sensors/theme_sensor.cpp
  src/sensors/wallpaper_probe.cpp
  src/sensors/window_sensor.cpp
  "${TINTIDE_GENERATED_DIR}/app/tintide.manifest"
  "${TINTIDE_GENERATED_DIR}/app/tintide.rc"
  "${TINTIDE_RIVER_VS_DXBC_HEADER}"
  "${TINTIDE_RIVER_PS_DXBC_HEADER}"
)
target_link_libraries(Tintide PRIVATE
  tintide_sim
  tintide_config_codec
  tintide_window_classifier
  tintide_palette_extractor
  tintide_update_logic
  tintide_logger
  advapi32.lib
  bcrypt.lib
  d2d1.lib
  d3d11.lib
  d3dcompiler.lib
  dcomp.lib
  delayimp.lib
  dwmapi.lib
  dwrite.lib
  dxgi.lib
  gdi32.lib
  ole32.lib
  oleaut32.lib
  shell32.lib
  taskschd.lib
  user32.lib
  windowscodecs.lib
  windowsapp.lib
  winhttp.lib
  wtsapi32.lib
)
target_link_options(Tintide PRIVATE
  "/DELAYLOAD:d3dcompiler_47.dll"
)
target_compile_definitions(Tintide PRIVATE
  WIN32_LEAN_AND_MEAN
  NOMINMAX
  UNICODE
  _UNICODE
  $<$<CONFIG:Debug>:TINTIDE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}">
)
tintide_apply_warnings(Tintide)
add_dependencies(Tintide Tintide.TaskbarTap)

# ---------------------------------------------------------------------------
# 6. Pure C++20 unit tests (simulation + config codec)
# ---------------------------------------------------------------------------
enable_testing()

add_executable(sim_tests
  tests/sim_tests.cpp
)
target_link_libraries(sim_tests PRIVATE tintide_sim)
tintide_apply_warnings(sim_tests)

add_test(NAME sim_tests COMMAND sim_tests)

add_executable(config_tests
  tests/config_tests.cpp
)
target_link_libraries(config_tests PRIVATE tintide_config_codec)
tintide_apply_warnings(config_tests)

add_test(NAME config_tests COMMAND config_tests)

add_executable(sensor_tests
  tests/sensor_tests.cpp
)
target_link_libraries(sensor_tests PRIVATE
  tintide_window_classifier
  tintide_sim
)
tintide_apply_warnings(sensor_tests)

add_test(NAME sensor_tests COMMAND sensor_tests)

add_executable(pacer_tests
  tests/pacer_tests.cpp
  src/render/frame_pacer.cpp
)
target_link_libraries(pacer_tests PRIVATE
  tintide_logger
  dwmapi.lib
)
target_compile_definitions(pacer_tests PRIVATE
  WIN32_LEAN_AND_MEAN
  NOMINMAX
  UNICODE
  _UNICODE
)
tintide_apply_warnings(pacer_tests)

add_test(NAME pacer_tests COMMAND pacer_tests)

add_executable(palette_tests
  tests/palette_tests.cpp
)
target_link_libraries(palette_tests PRIVATE tintide_palette_extractor)
tintide_apply_warnings(palette_tests)

add_test(NAME palette_tests COMMAND palette_tests)

add_executable(recovery_tests
  tests/recovery_tests.cpp
)
target_link_libraries(recovery_tests PRIVATE tintide_core_types)
tintide_apply_warnings(recovery_tests)

add_test(NAME recovery_tests COMMAND recovery_tests)

add_executable(update_tests
  tests/update_tests.cpp
)
target_link_libraries(update_tests PRIVATE tintide_update_logic)
tintide_apply_warnings(update_tests)

add_test(NAME update_tests COMMAND update_tests)
