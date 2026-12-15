if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  return()
endif()

if(NOT DEFINED TIMETRANSLE_WEBVIEW2_ROOT)
  message(FATAL_ERROR "The x64 Controller requires the pinned WebView2 SDK.")
endif()

set(
  _timetransle_webview2_include
  "${TIMETRANSLE_WEBVIEW2_ROOT}/build/native/include"
)
set(
  _timetransle_webview2_loader
  "${TIMETRANSLE_WEBVIEW2_ROOT}/build/native/x64/WebView2LoaderStatic.lib"
)
if(NOT EXISTS "${_timetransle_webview2_loader}")
  message(FATAL_ERROR "The pinned x64 WebView2 loader library was not found.")
endif()

add_library(timetransle_webview2_loader STATIC IMPORTED)
set_target_properties(
  timetransle_webview2_loader
  PROPERTIES
    IMPORTED_LOCATION "${_timetransle_webview2_loader}"
    INTERFACE_INCLUDE_DIRECTORIES "${_timetransle_webview2_include}"
)

set(_dial_file "${PROJECT_SOURCE_DIR}/ui/src/components/ClockDial/dial.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_dial_file}")
file(READ "${_dial_file}" _dial_json)
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/dial_spec.hpp"
  CONTENT [=[
#pragma once
namespace timetransle::controller {
inline constexpr char dial_spec[] = R"dial(@_dial_json@)dial";
}
]=] @ONLY)

add_executable(
  timetransle_controller
  WIN32
    resources/timetransle.rc
    src/app_window.cpp
    src/startup_splash.cpp
    src/audio_sink.cpp
    src/hook_client.cpp
    src/settings_store.cpp
    src/shortcut_manager.cpp
    src/snapshot_engine.cpp
    src/software_launcher.cpp
    src/main.cpp
    src/process_icon.cpp
)
set_target_properties(
  timetransle_controller
  PROPERTIES
    OUTPUT_NAME "TimeTransleController"
)

target_link_libraries(
  timetransle_controller
  PRIVATE
    TimeTransle::Shared
    nlohmann_json::nlohmann_json
    timetransle_webview2_loader
    advapi32
    comdlg32
    d3d11
    d2d1
    dcomp
    dwmapi
    dxgi
    dxguid
    gdiplus
    ole32
    psapi
    shell32
    user32
)
target_compile_definitions(timetransle_controller PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(
  timetransle_controller
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
    "${PROJECT_SOURCE_DIR}/third_party/miniaudio"
)

timetransle_set_project_warnings(timetransle_controller)

set(_timetransle_ui_dist "${PROJECT_SOURCE_DIR}/ui/dist")
if(EXISTS "${_timetransle_ui_dist}/index.html")
  add_custom_target(timetransle_ui
    COMMAND
      "${CMAKE_COMMAND}" -E make_directory
      "$<TARGET_FILE_DIR:timetransle_controller>/resources/ui"
    COMMAND
      "${CMAKE_COMMAND}" -E copy_directory_if_different
      "${_timetransle_ui_dist}"
      "$<TARGET_FILE_DIR:timetransle_controller>/resources/ui"
    VERBATIM
  )
  add_dependencies(timetransle_controller timetransle_ui)
else()
  message(
    WARNING
    "ui/dist is missing; the Controller will build but report a native "
    "missing-resources error until 'npm run build' is run in ui/."
  )
endif()
