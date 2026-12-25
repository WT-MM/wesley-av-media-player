# SPDX-License-Identifier: LGPL-2.1-or-later
#
# LGPL-2.1-or-later WMA v2 and WMV3 decoders. Always a shared library: MIT
# targets may link it dynamically only, never statically.
enable_language(C)
add_library(wam_wmcodecs SHARED
  include/wam_wmcodecs.h
  src/wma_decoder.cpp
  src/wma_tables.h
  wmv3/wmv3dec.c
  wmv3/wmv3dec.h
  wmv3/wmv3_dsp.c
  wmv3/wmv3_dsp.h
  wmv3/wmv3_tables.h)
set_target_properties(wam_wmcodecs PROPERTIES
  OUTPUT_NAME wam-wmcodecs
  C_STANDARD 11
  C_VISIBILITY_PRESET hidden
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON)
target_include_directories(wam_wmcodecs PUBLIC include)
target_compile_features(wam_wmcodecs PRIVATE cxx_std_20)
target_compile_options(wam_wmcodecs PRIVATE -Wall -Wextra -O3)
target_compile_definitions(wam_wmcodecs PRIVATE
  "WMV3_API=__attribute__((visibility(\"default\")))")
target_link_libraries(wam_wmcodecs PRIVATE "-framework Accelerate")

if(BUILD_TESTING)
  # Includes wma_decoder.cpp. Always sanitized, like bug_properties_wmv3.
  add_executable(wam_wma_decoder_test src/wma_decoder_test.cpp)
  target_include_directories(wam_wma_decoder_test PRIVATE include)
  target_compile_features(wam_wma_decoder_test PRIVATE cxx_std_20)
  target_compile_options(wam_wma_decoder_test PRIVATE
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  target_link_options(wam_wma_decoder_test PRIVATE -fsanitize=address,undefined)
  target_link_libraries(wam_wma_decoder_test PRIVATE "-framework Accelerate")
  add_test(NAME wma_decoder_limits COMMAND wam_wma_decoder_test)
endif()
