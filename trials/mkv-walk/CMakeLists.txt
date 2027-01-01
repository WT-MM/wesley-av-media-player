# Standalone: cmake -S trials/mkv-walk. Not part of the app's build.
cmake_minimum_required(VERSION 3.24)
project(mkv_walk_trial CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(REPO ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(HARNESS ${CMAKE_CURRENT_SOURCE_DIR}/../harness)
add_compile_options(-Wall -Wextra -Wpedantic)
include_directories(${REPO}/src ${CMAKE_CURRENT_SOURCE_DIR})
set(PARSER ${REPO}/src/media/matroska_ebml.cpp ${REPO}/src/media/byte_source.cpp)

# One implementation: <name>.dylib, and <name>.counting.dylib for its copies.
function(implementation name)
  add_library(${name} SHARED ${ARGN})
  add_library(${name}.counting SHARED ${ARGN} ${HARNESS}/large_copies.cpp)
  target_compile_options(${name}.counting PRIVATE -fno-builtin-memcpy -fno-builtin-memmove)
  set_target_properties(${name} ${name}.counting PROPERTIES PREFIX "" SUFFIX ".dylib")
endfunction()

implementation(control today.cpp ${PARSER})
implementation(oracle today.cpp ${PARSER})
target_compile_definitions(oracle PRIVATE MKW_ORACLE)
implementation(noop noop.cpp)

# ARMS is "<name>:<file>,<file>;...", with absolute paths.
foreach(arm IN LISTS ARMS)
  string(REGEX MATCH "^([^:]+):(.+)$" matched "${arm}")
  string(REPLACE "," ";" files "${CMAKE_MATCH_2}")
  implementation(${CMAKE_MATCH_1} ${files})
  target_compile_options(${CMAKE_MATCH_1} PRIVATE -Werror)
endforeach()

add_executable(check check.cpp ${HARNESS}/harness.cpp ${PARSER})
# The app's own functions, for the rows that show what the app pays today.
file(GLOB APP_MEDIA ${REPO}/src/media/*.cpp ${REPO}/src/media/codec/*.cpp)
list(FILTER APP_MEDIA EXCLUDE REGEX "libavformat_cursor")
add_library(app_media STATIC ${APP_MEDIA})
add_executable(bench bench.cpp ${HARNESS}/harness.cpp)
target_link_libraries(bench PRIVATE app_media)
add_executable(judge judge.cpp ${HARNESS}/harness.cpp)

if(FUZZ)
  add_executable(fuzz fuzz.cpp ${HARNESS}/harness.cpp ${PARSER})
  target_link_options(fuzz PRIVATE -fsanitize=fuzzer)
endif()
