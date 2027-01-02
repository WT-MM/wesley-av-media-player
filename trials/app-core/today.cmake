# today.dylib: the controllers of this tree behind app_core.h. Built by the
# app's own build, which is told of it from outside and not changed:
#   cmake -S <repo> -B <dir> ... -DCMAKE_PROJECT_INCLUDE=<repo>/trials/app-core/today.cmake
#   ninja -C <dir> today
if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  return()
endif()
if(NOT TARGET wam_app_test_seams)
  cmake_language(EVAL CODE "cmake_language(DEFER CALL include [[${CMAKE_CURRENT_LIST_FILE}]])")
  return()
endif()
set(here ${CMAKE_CURRENT_LIST_DIR})
set(messages ${CMAKE_BINARY_DIR}/app-core-messages)
file(MAKE_DIRECTORY ${messages})
execute_process(COMMAND python3 -I ${here}/schema.py ${messages} OUTPUT_QUIET COMMAND_ERROR_IS_FATAL ANY)
add_library(today SHARED EXCLUDE_FROM_ALL ${here}/today.cpp ${here}/codec.cpp)
target_include_directories(today PRIVATE ${here} ${messages})
target_link_libraries(today PRIVATE wam_app_test_seams ${WAM_MPV_INTEGRATION_TEST_TARGET})
set_target_properties(today PROPERTIES PREFIX "" SUFFIX ".dylib" CXX_VISIBILITY_PRESET default)
