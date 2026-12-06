add_library(timetransle_shared STATIC
  src/virtual_clock.cpp
  src/process_util.cpp
  src/injector_core.cpp
  src/log.cpp
)
add_library(TimeTransle::Shared ALIAS timetransle_shared)
target_include_directories(timetransle_shared PUBLIC include)
target_link_libraries(timetransle_shared PRIVATE dwmapi advapi32 psapi user32)
timetransle_set_project_warnings(timetransle_shared)
