# Standalone: cmake -S trials/app-core. Not part of the app's build. Today's
# controllers as an arm come from the app's own build: see today.cmake.
cmake_minimum_required(VERSION 3.24)
project(app_core_trial CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
add_compile_options(-Wall -Wextra)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(REPO ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(MESSAGES ${CMAKE_CURRENT_BINARY_DIR}/messages)

# messages.hpp for C++ and messages.blood for Blood, from one schema.
add_custom_command(OUTPUT ${MESSAGES}/messages.hpp ${MESSAGES}/messages.blood
  COMMAND ${CMAKE_COMMAND} -E make_directory ${MESSAGES}
  COMMAND Python3::Interpreter -I ${CMAKE_CURRENT_SOURCE_DIR}/schema.py ${MESSAGES}
  DEPENDS schema.py VERBATIM)

add_library(codec STATIC codec.cpp ${MESSAGES}/messages.hpp)
target_include_directories(codec PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${MESSAGES} ${REPO}/src)

add_library(judge STATIC arm.cpp step.cpp world.cpp walk.cpp tape.cpp examples.cpp ${REPO}/src/play_queue.cpp ../harness/harness.cpp)
target_link_libraries(judge PUBLIC codec ${CMAKE_DL_LIBS})
add_executable(check check.cpp)
target_link_libraries(check PRIVATE judge)
add_executable(explore explore.cpp)
target_link_libraries(explore PRIVATE judge)
add_executable(cost cost.cpp)
target_link_libraries(cost PRIVATE judge)

# A core in C++: -DCORE=<folder> with core.cpp and seam.cpp becomes core.dylib.
if(CORE)
  add_library(core SHARED ${CORE}/core.cpp ${CORE}/seam.cpp ${REPO}/src/play_queue.cpp)
  target_include_directories(core PRIVATE ${CORE})
  target_link_libraries(core PRIVATE codec)
  set_target_properties(core PROPERTIES PREFIX "" SUFFIX ".dylib")
endif()
