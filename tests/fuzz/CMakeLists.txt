# Fuzz harnesses. See docs/FUZZING.md.
#
# Included twice over, for two different products:
#   * from tests/CMakeLists.txt (BUILD_TESTING): wam_fuzz_replay, which the
#     fuzz_regression ctest runs over corpus/ with no fuzzer runtime;
#   * from the top level when WAM_BUILD_FUZZERS=ON: one libFuzzer executable
#     per harness, wam_fuzz_<name>. That needs a clang that ships libFuzzer;
#     tests/fuzz/build.sh configures one.

set(WAM_FUZZ_TARGETS
  matroska mpegts matroska_subtitles mp4_subtitles ts_packet video_config
  audio_codecs captions text_subtitles pgs vobsub state_store)
if(APPLE)
  list(APPEND WAM_FUZZ_TARGETS quicklook wma wmv3)
endif()

set(WAM_FUZZ_DIR "${CMAKE_CURRENT_LIST_DIR}")
if(APPLE)
  enable_language(OBJCXX)
endif()

function(wam_fuzz_source out name)
  if(EXISTS "${WAM_FUZZ_DIR}/fuzz_${name}.mm")
    set(${out} "${WAM_FUZZ_DIR}/fuzz_${name}.mm" PARENT_SCOPE)
  else()
    set(${out} "${WAM_FUZZ_DIR}/fuzz_${name}.cpp" PARENT_SCOPE)
  endif()
endfunction()

# Everything a harness can reach. The QuickLook harness compiles the appex's
# own source list (WamApp.cmake) rather than linking the native video archive,
# so it carries the appex's VP8/WMV3 "unavailable" configuration.
function(wam_fuzz_link target coremedia)
  target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/src" "${WAM_FUZZ_DIR}")
  target_compile_features(${target} PRIVATE cxx_std_20)
  if(NOT MSVC)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  target_link_libraries(${target} PRIVATE wam_native_core wam_app_core)
  if(APPLE AND coremedia)
    target_sources(${target} PRIVATE
      "${PROJECT_SOURCE_DIR}/src/platform/macos/core_media_carriage.mm"
      "${PROJECT_SOURCE_DIR}/src/platform/macos/matroska_sample_builder.mm"
      "${PROJECT_SOURCE_DIR}/src/platform/macos/mpegts_sample_builder.mm"
      "${PROJECT_SOURCE_DIR}/src/platform/macos/native_video_codec_capability.mm")
    target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
    target_link_libraries(${target} PRIVATE
      "${WAM_COREFOUNDATION_FRAMEWORK}" "${WAM_COREMEDIA_FRAMEWORK}"
      "${WAM_COREVIDEO_FRAMEWORK}" "${WAM_FOUNDATION_FRAMEWORK}"
      "${WAM_VIDEOTOOLBOX_FRAMEWORK}")
  endif()
  if(APPLE)
    target_include_directories(${target} PRIVATE
      "${PROJECT_SOURCE_DIR}/third_party/wam-wmcodecs/wmv3")
    # Linked dynamically, as the app does (third_party/wam-wmcodecs/NOTICE).
    target_link_libraries(${target} PRIVATE wam_wmcodecs)
    set_target_properties(${target} PROPERTIES
      BUILD_RPATH "${CMAKE_BINARY_DIR}/native-codecs")
  endif()
endfunction()

if(WAM_BUILD_FUZZERS)
  foreach(name IN LISTS WAM_FUZZ_TARGETS)
    wam_fuzz_source(source ${name})
    add_executable(wam_fuzz_${name} "${WAM_FUZZ_DIR}/fuzz_libfuzzer_main.cpp" "${source}")
    if(name STREQUAL "quicklook")
      wam_fuzz_link(wam_fuzz_${name} ON)
    else()
      wam_fuzz_link(wam_fuzz_${name} OFF)
    endif()
    target_link_options(wam_fuzz_${name} PRIVATE -fsanitize=fuzzer)
  endforeach()
else()
  set(sources)
  foreach(name IN LISTS WAM_FUZZ_TARGETS)
    wam_fuzz_source(source ${name})
    list(APPEND sources "${source}")
  endforeach()
  add_executable(wam_fuzz_replay "${WAM_FUZZ_DIR}/fuzz_replay_main.cpp" ${sources})
  wam_fuzz_link(wam_fuzz_replay ON)
  add_test(NAME fuzz_regression
    COMMAND wam_fuzz_replay "${WAM_FUZZ_DIR}/corpus" ${WAM_FUZZ_TARGETS})
  # Replay runs from the build tree: the path-only loaders stage their input
  # there as a per-process file.
  set_tests_properties(fuzz_regression PROPERTIES
    WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" TIMEOUT 300)

  # One test per fuzz finding, each embedding its minimized input.
  add_executable(wam_fuzz_findings_test "${WAM_FUZZ_DIR}/findings_test.cpp")
  target_link_libraries(wam_fuzz_findings_test PRIVATE wam_native_core)
  target_compile_features(wam_fuzz_findings_test PRIVATE cxx_std_20)
  set(findings mp4-stco-reserve mp4-cue-time-wrap mp4-stsc-quadratic)
  if(APPLE)
    target_link_libraries(wam_fuzz_findings_test PRIVATE wam_wmcodecs)
    set_target_properties(wam_fuzz_findings_test PROPERTIES
      BUILD_RPATH "${CMAKE_BINARY_DIR}/native-codecs")
    list(APPEND findings wma-bitrate-overflow)
  endif()
  foreach(finding IN LISTS findings)
    add_test(NAME fuzz_finding_${finding} COMMAND wam_fuzz_findings_test ${finding})
    set_tests_properties(fuzz_finding_${finding} PROPERTIES
      WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" TIMEOUT 60)
  endforeach()
endif()
