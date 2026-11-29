# Standalone research build: cmake -S research/wsc -B <build> -G Ninja [-DWSC_SANITIZE=ON]
# Not part of the top-level WAM build.
cmake_minimum_required(VERSION 3.20)
project(wsc CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(WSC_SANITIZE "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
add_compile_options(-Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion)
if(WSC_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)
add_library(wsc STATIC src/wsc.cpp)
target_include_directories(wsc PUBLIC include)
target_link_libraries(wsc PUBLIC Threads::Threads)

add_executable(wsc_cli tools/wsc_cli.cpp)
set_target_properties(wsc_cli PROPERTIES OUTPUT_NAME wsc)
target_link_libraries(wsc_cli PRIVATE wsc)

add_executable(wsc_test tests/wsc_test.cpp)
target_link_libraries(wsc_test PRIVATE wsc)

enable_testing()
add_test(NAME wsc_test COMMAND wsc_test)
