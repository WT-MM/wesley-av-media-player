# SPDX-License-Identifier: LGPL-2.1-or-later
# WMV3 video decoder unit test. The decoder itself is built into
# libwam-wmcodecs (../CMakeLists.txt); WAM's MIT code only dlopens it.
enable_language(C)

if(BUILD_TESTING)
  add_executable(wam_wmv3_test wmv3_test.c wmv3_dsp.c)
  set_target_properties(wam_wmv3_test PROPERTIES C_STANDARD 11)
  add_test(NAME wmv3_decoder COMMAND wam_wmv3_test)
  # Bug properties X-01/X-02 (docs/bug-properties.md). Always sanitized: X-02's
  # out-of-bounds and negative-index rule is enforced by ASan/UBSan.
  # The sanitizer flags are GCC/Clang spellings; elsewhere the test is skipped.
  if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    add_executable(wam_wmv3_property_test wmv3_property_test.c wmv3_dsp.c)
    set_target_properties(wam_wmv3_property_test PROPERTIES C_STANDARD 11)
    target_compile_options(wam_wmv3_property_test PRIVATE
      -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(wam_wmv3_property_test PRIVATE -fsanitize=address,undefined)
    add_test(NAME bug_properties_wmv3 COMMAND wam_wmv3_property_test)
  endif()
endif()
