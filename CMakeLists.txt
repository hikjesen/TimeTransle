cmake_minimum_required(VERSION 3.28)

project(
  TimeTransle
  VERSION 0.3.0
  DESCRIPTION "Local time virtualization for user-selected Windows desktop applications"
  LANGUAGES C CXX
)

if(NOT WIN32)
  message(FATAL_ERROR "TimeTransle supports Windows only.")
endif()

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

option(
  TIMETRANSLE_FETCH_DEPENDENCIES
  "Fetch pinned third-party dependencies"
  OFF
)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(CTest)
include(CompilerWarnings)
include(Dependencies)

timetransle_fetch_dependencies()

add_subdirectory(src/shared)
add_subdirectory(src/hook)

if(CMAKE_SIZEOF_VOID_P EQUAL 4)
  add_subdirectory(src/injector32)
endif()

if(CMAKE_SIZEOF_VOID_P EQUAL 8)
  add_subdirectory(src/controller)
endif()

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
