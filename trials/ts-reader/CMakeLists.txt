# Standalone: cmake -S trials/ts-reader. Not part of the app's build.
cmake_minimum_required(VERSION 3.24)
project(ts_reader_trial C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(REPO ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(HARNESS ${CMAKE_CURRENT_SOURCE_DIR}/../harness)
add_compile_options(-Wall -Wextra -Wpedantic)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)

# <name>.dylib: the demuxer of the tree at <root>, behind seam.hpp.
function(implementation name adapter root)
  file(GLOB media ${root}/src/media/*.cpp ${root}/src/media/codec/*.cpp)
  list(FILTER media EXCLUDE REGEX "libavformat_cursor")
  add_library(${name}_media STATIC ${media})
  target_include_directories(${name}_media PUBLIC ${root}/src)
  add_library(${name} SHARED ${adapter})
  target_link_libraries(${name} PRIVATE ${name}_media)
  target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  set_target_properties(${name} PROPERTIES PREFIX "" SUFFIX ".dylib")
endfunction()

# TODAY is a tree with the code before this branch.
implementation(today ${CMAKE_CURRENT_SOURCE_DIR}/today.cpp ${TODAY})
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/shipped.cpp)
  implementation(shipped ${CMAKE_CURRENT_SOURCE_DIR}/shipped.cpp ${REPO})
endif()

add_executable(check check.cpp ${HARNESS}/harness.cpp)
target_link_libraries(check PRIVATE today_media)

# FFmpeg, for a second opinion on what the work costs.
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil)
add_executable(bench bench.cpp ${HARNESS}/harness.cpp)
target_link_libraries(bench PRIVATE today_media PkgConfig::FFMPEG)
add_executable(slow slow.cpp ${HARNESS}/harness.cpp)
target_link_libraries(slow PRIVATE today_media)

# With Clang, its libFuzzer, and -fsanitize=... in the flags: see run.sh.
if(FUZZ)
  add_executable(fuzz fuzz.cpp ${REPO}/src/media/mpegts_units.cpp ${REPO}/src/media/mpegts_packet.cpp
    ${REPO}/src/media/codec/aac.cpp ${REPO}/src/media/byte_source.cpp)
  target_include_directories(fuzz PRIVATE ${REPO}/src)
  target_link_options(fuzz PRIVATE -fsanitize=fuzzer)
endif()
