# Fuzz harnesses (docs/FUZZING.md): one libFuzzer executable per harness,
# wam_fuzz_<name>. Added from the top level only when WAM_BUILD_FUZZERS=ON,
# which needs a clang that ships libFuzzer; tests/fuzz/build.sh configures one.

set(WAM_FUZZ_TARGETS
  fragmented_mp4 flv_tags matroska mpegts matroska_subtitles mp4_subtitles ts_packet video_config
  audio_codecs captions text_subtitles pgs vobsub state_store chapters)
if(APPLE)
  # sidecar_subtitles and track_inventory drive the app's own Qt-side code.
  list(APPEND WAM_FUZZ_TARGETS quicklook wma wmv3 sidecar_subtitles track_inventory)
  find_package(Qt6 REQUIRED COMPONENTS Quick)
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

foreach(name IN LISTS WAM_FUZZ_TARGETS)
  wam_fuzz_source(source ${name})
  add_executable(wam_fuzz_${name} "${WAM_FUZZ_DIR}/fuzz_libfuzzer_main.cpp" "${source}")
  if(name STREQUAL "quicklook" OR name STREQUAL "track_inventory")
    wam_fuzz_link(wam_fuzz_${name} ON)
  else()
    wam_fuzz_link(wam_fuzz_${name} OFF)
  endif()
  target_link_options(wam_fuzz_${name} PRIVATE -fsanitize=fuzzer)
endforeach()

if(APPLE)
  set(qt "${PROJECT_SOURCE_DIR}/src/qt")
  target_sources(wam_fuzz_sidecar_subtitles PRIVATE
    "${qt}/subtitle_sources.cpp" "${qt}/subtitle_bitmap_provider.cpp"
    "${qt}/audio_tracks.cpp" "${qt}/media_info.cpp")
  # The harness includes audio_track_probe.mm: its readers are file-local.
  target_sources(wam_fuzz_track_inventory PRIVATE
    "${PROJECT_SOURCE_DIR}/src/platform/macos/avfoundation_media_support.mm"
    "${qt}/audio_tracks.cpp" "${qt}/media_info.cpp")
  target_link_libraries(wam_fuzz_track_inventory PRIVATE
    wam_avcodec_worker "${WAM_AVFOUNDATION_FRAMEWORK}")
  foreach(name sidecar_subtitles track_inventory)
    set_target_properties(wam_fuzz_${name} PROPERTIES AUTOMOC ON)
    target_link_libraries(wam_fuzz_${name} PRIVATE Qt6::Quick)
  endforeach()
endif()
