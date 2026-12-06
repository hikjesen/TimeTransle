if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  return()
endif()

add_executable(timetransle_injector32 src/main.cpp)
set_target_properties(
  timetransle_injector32
  PROPERTIES
    OUTPUT_NAME "TimeTransleInjector32"
)
target_link_libraries(timetransle_injector32 PRIVATE TimeTransle::Shared)
timetransle_set_project_warnings(timetransle_injector32)
