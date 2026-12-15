add_library(timetransle_unity_adapter STATIC src/unity_adapter.cpp)
add_library(TimeTransle::UnityAdapter ALIAS timetransle_unity_adapter)
target_include_directories(timetransle_unity_adapter PUBLIC include)
target_link_libraries(timetransle_unity_adapter PUBLIC TimeTransle::Shared)
timetransle_set_project_warnings(timetransle_unity_adapter)

add_library(timetransle_hook SHARED
  src/dll_main.cpp
  src/hook_runtime.cpp
  src/savestate_hooks.cpp
  src/d3d11_bc7_decode.cpp
)
target_include_directories(timetransle_hook PRIVATE "${PROJECT_SOURCE_DIR}/third_party/bcdec")
target_link_libraries(timetransle_hook PRIVATE TimeTransle::UnityAdapter minhook winmm advapi32)
if(CMAKE_SIZEOF_VOID_P EQUAL 4)
  target_compile_options(timetransle_hook PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/Oy->)
  target_sources(timetransle_hook PRIVATE exports_x86.def)
  set_target_properties(timetransle_hook PROPERTIES OUTPUT_NAME TimeTransleHook32)
else()
  set_target_properties(timetransle_hook PROPERTIES OUTPUT_NAME TimeTransleHook64)
endif()
timetransle_set_project_warnings(timetransle_hook)
