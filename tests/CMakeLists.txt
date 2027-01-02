# Test binaries stay at the top of the build tree, where scripts and docs
# look for them.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")

# The tools that generate and inspect test media. Fixture generation needs GPL
# encoders, so this is a development FFmpeg, never the one a release ships
# (WAM_DEV_FFMPEG_EXECUTABLE, which the export tests exercise instead).
find_program(WAM_TEST_FFMPEG NAMES ffmpeg
  HINTS /opt/homebrew/bin /usr/local/bin /opt/local/bin)
find_program(WAM_TEST_FFPROBE NAMES ffprobe
  HINTS /opt/homebrew/bin /usr/local/bin /opt/local/bin)
if(NOT WAM_TEST_FFMPEG AND (APPLE OR WAM_BUILD_APP))
  message(FATAL_ERROR "The tests generate their media with FFmpeg; install it "
    "(brew install ffmpeg) or set WAM_TEST_FFMPEG")
endif()

# Generated media lives in the build tree, so parallel build trees never share
# or clobber one corpus.
set(WAMKIT_TEST_FIXTURE_DIR "${PROJECT_BINARY_DIR}/test-media/wamkit"
  CACHE PATH "Generated WAMKit test corpus")
if(APPLE)
  # Short A/V clips for the AVFoundation reader test and the WAMKit hosts.
  add_test(NAME wamkit_fixtures COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/scripts/generate_wamkit_fixtures.py"
    --ffmpeg "${WAM_TEST_FFMPEG}" --output "${WAMKIT_TEST_FIXTURE_DIR}")
  set_tests_properties(wamkit_fixtures PROPERTIES
    FIXTURES_SETUP wamkit_media TIMEOUT 60)
endif()

add_executable(wam_caption_test caption_service_test.cpp)
target_link_libraries(wam_caption_test PRIVATE wam_app_core_test_seams)
add_test(NAME caption_service COMMAND wam_caption_test)
add_executable(wam_cue_translation_test cue_translation_test.cpp)
target_link_libraries(wam_cue_translation_test PRIVATE wam_app_core)
add_test(NAME cue_translation COMMAND wam_cue_translation_test)
add_executable(wam_caption_backend_test caption_backend_test.cpp)
target_link_libraries(wam_caption_backend_test PRIVATE wam_caption_runtime)
target_include_directories(wam_caption_backend_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME caption_backend COMMAND wam_caption_backend_test)
if(NOT WAM_HAS_SPEECH_ANALYZER)
  add_test(NAME caption_sdk_absent COMMAND wam_caption_backend_test --expect-unavailable)
endif()
if(UNIX)
  add_executable(wam_caption_flow_test caption_flow_test.cpp)
  target_link_libraries(wam_caption_flow_test PRIVATE wam_app_core)
  add_test(NAME caption_flow COMMAND wam_caption_flow_test)
endif()
add_executable(wam_caption_proof caption_engine_proof.cpp)
target_link_libraries(wam_caption_proof PRIVATE wam_app_core)
if(TARGET wam_translation)
  add_executable(wam_apple_translation_test apple_translation_test.cpp)
  target_link_libraries(wam_apple_translation_test PRIVATE wam_app_core)
  add_dependencies(wam_apple_translation_test wam_translation)
  add_test(NAME apple_translation COMMAND wam_apple_translation_test "${WAM_TRANSLATION_LIBRARY}")
  set_tests_properties(apple_translation PROPERTIES TIMEOUT 60)
endif()
# By hand: tests/caption_language_proof.py.
add_executable(wam_caption_language_proof caption_language_proof.cpp)
target_link_libraries(wam_caption_language_proof PRIVATE wam_app_core wam_native_core)

if(NOT WAM_BUILD_APP)
  return()
endif()

if((WAM_ENABLE_AVCODEC_STAGE OR WAM_ENABLE_AVFORMAT_STAGE) AND NOT WAM_TEST_FFPROBE)
  message(FATAL_ERROR "The native FFmpeg stage tests need ffprobe; set WAM_TEST_FFPROBE")
endif()

# Source lists shared with the production targets are relative to the root.
list(TRANSFORM WAM_QUICKLOOK_FRAME_SOURCES PREPEND "${PROJECT_SOURCE_DIR}/")

if(APPLE AND WAM_ENABLE_MACOS_NATIVE_VIDEO)
  set(WAM_MACOS_NATIVE_VIDEO_METAL_MAPPER_SOURCES
    metal_frame_mapper.hpp
    metal_frame_mapper.mm)
  add_executable(wam_native_session_factory_test native_session_factory_test.mm)
  target_link_libraries(wam_native_session_factory_test PRIVATE wam_macos_native_session_system)
  add_test(NAME native_session_factory COMMAND wam_native_session_factory_test)
  add_executable(wam_macos_video_service_identity_test macos_video_service_identity_test.cpp)
  target_include_directories(wam_macos_video_service_identity_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_features(wam_macos_video_service_identity_test PRIVATE cxx_std_20)
  add_test(NAME macos_video_service_identity COMMAND wam_macos_video_service_identity_test)
  add_executable(wam_native_retirement_test native_retirement_test.mm)
  target_link_libraries(wam_native_retirement_test PRIVATE wam_macos_native_session_system)
  add_test(NAME native_retirement COMMAND wam_native_retirement_test)
  set_tests_properties(native_retirement PROPERTIES TIMEOUT 10)
  add_executable(wam_native_owner_embedding_test native_owner_embedding_test.mm)
  target_link_libraries(wam_native_owner_embedding_test PRIVATE wam_macos_native_session_system_test_seams)
  add_test(NAME native_owner_embedding COMMAND wam_native_owner_embedding_test)
  add_executable(wam_qt_native_presentation_test qt_native_presentation_test.mm
    ${PROJECT_SOURCE_DIR}/src/qt/macos/qt_native_presentation_adapter.mm)
  target_link_libraries(wam_qt_native_presentation_test PRIVATE
    wam_macos_native_session_system_test_seams
    wam_macos_native_layer_test_seams
    Qt6::Quick)
  add_test(NAME qt_native_presentation COMMAND wam_qt_native_presentation_test)
  set_tests_properties(qt_native_presentation PROPERTIES TIMEOUT 20
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
  add_executable(wam_native_layer_embedding_test native_layer_embedding_test.mm)
  target_compile_options(wam_native_layer_embedding_test PRIVATE -fobjc-arc)
  target_link_libraries(wam_native_layer_embedding_test PRIVATE wam_macos_native_layer)
  add_test(NAME native_layer_embedding COMMAND wam_native_layer_embedding_test)
endif()

if(APPLE AND WAM_BUILD_QUICKLOOK_APPEX)
  add_executable(wam_quicklook_thumbnail_frame_test
    quicklook_thumbnail_frame_test.mm
    ${WAM_QUICKLOOK_FRAME_SOURCES})
  set_target_properties(wam_quicklook_thumbnail_frame_test PROPERTIES
    LINKER_LANGUAGE OBJCXX
    AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
  target_include_directories(wam_quicklook_thumbnail_frame_test PRIVATE
    ${PROJECT_SOURCE_DIR}/src "${PROJECT_SOURCE_DIR}")
  target_compile_features(wam_quicklook_thumbnail_frame_test PRIVATE
    cxx_std_20)
  target_compile_options(wam_quicklook_thumbnail_frame_test PRIVATE
    "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>"
    -Wall -Wextra -Wpedantic)
  target_link_libraries(wam_quicklook_thumbnail_frame_test PRIVATE
    wam_native_core
    "${WAM_COREFOUNDATION_FRAMEWORK}"
    "${WAM_COREGRAPHICS_FRAMEWORK}"
    "${WAM_COREMEDIA_FRAMEWORK}"
    "${WAM_COREVIDEO_FRAMEWORK}"
    "${WAM_FOUNDATION_FRAMEWORK}"
    "${WAM_IMAGEIO_FRAMEWORK}"
    "${WAM_VIDEOTOOLBOX_FRAMEWORK}")
  # No media fixture in the tree is a Matroska or transport stream, so the
  # argument-free run is a contract check: a missing file must fail closed
  # with a reason rather than crashing, hanging, or handing back a frame.
  add_test(NAME macos_quicklook_thumbnail_frame
    COMMAND wam_quicklook_thumbnail_frame_test)
  set_tests_properties(macos_quicklook_thumbnail_frame PROPERTIES
    TIMEOUT 30)
endif()

if(APPLE)
  add_test(NAME macos_bundle_lazy_mpv_transaction
    COMMAND /bin/zsh
      "${PROJECT_SOURCE_DIR}/tests/bundle_macos_lazy_mpv_seed_test.zsh")
  set_tests_properties(macos_bundle_lazy_mpv_transaction PROPERTIES
    TIMEOUT 600)
  add_test(NAME macos_release_notarize_transaction
    COMMAND /bin/zsh
      "${PROJECT_SOURCE_DIR}/tests/release_macos_notarize_test.zsh")
  set_tests_properties(macos_release_notarize_transaction PROPERTIES
    TIMEOUT 90)
endif()
add_test(NAME msys2_pkgconfig_paths
  COMMAND ${CMAKE_COMMAND} -P
    ${PROJECT_SOURCE_DIR}/tests/cmake/msys2_pkgconfig_paths_test.cmake)

if(TARGET wam_native_core)
  add_executable(wam_native_exact_embedding_time_test native_exact_embedding_time_test.cpp)
  target_link_libraries(wam_native_exact_embedding_time_test PRIVATE wam_native_core)
  add_test(NAME native_exact_embedding_time COMMAND wam_native_exact_embedding_time_test)

  add_executable(wam_native_media_source_test
    native_media_source_test.cpp)
  target_link_libraries(
    wam_native_media_source_test PRIVATE wam_native_core)
  add_test(NAME native_media_source COMMAND wam_native_media_source_test)

  add_executable(wam_media_container_routing_test
    media_container_routing_test.cpp)
  target_link_libraries(
    wam_media_container_routing_test PRIVATE wam_native_core)
  add_test(NAME media_container_routing
    COMMAND wam_media_container_routing_test)

  add_executable(wam_matroska_walk_test
    matroska_walk_test.cpp)
  target_link_libraries(wam_matroska_walk_test PRIVATE wam_native_core)
  add_test(NAME matroska_walk COMMAND wam_matroska_walk_test)

  add_executable(wam_matroska_ebml_test
    matroska_ebml_test.cpp)
  target_link_libraries(wam_matroska_ebml_test PRIVATE wam_native_core)
  add_test(NAME matroska_ebml COMMAND wam_matroska_ebml_test)

  add_executable(wam_fragmented_mp4_test fragmented_mp4_test.cpp)
  target_link_libraries(wam_fragmented_mp4_test PRIVATE wam_native_core)
  add_test(NAME fragmented_mp4 COMMAND wam_fragmented_mp4_test)

  add_executable(wam_flv_tags_test flv_tags_test.cpp)
  target_link_libraries(wam_flv_tags_test PRIVATE wam_native_core)
  add_test(NAME flv_tags COMMAND wam_flv_tags_test)

  add_executable(wam_subtitle_text_test
    subtitle_text_test.cpp)
  target_link_libraries(wam_subtitle_text_test PRIVATE wam_native_core)
  add_test(NAME subtitle_text COMMAND wam_subtitle_text_test)

  add_executable(wam_embedded_captions_test
    embedded_captions_test.cpp)
  target_link_libraries(wam_embedded_captions_test PRIVATE wam_native_core)
  add_test(NAME embedded_captions COMMAND wam_embedded_captions_test)

  add_executable(wam_subtitle_bitmap_test
    subtitle_bitmap_test.cpp)
  target_link_libraries(wam_subtitle_bitmap_test PRIVATE wam_native_core)
  add_test(NAME subtitle_bitmap COMMAND wam_subtitle_bitmap_test)

  add_executable(wam_matroska_subtitles_test
    matroska_subtitles_test.cpp)
  target_link_libraries(wam_matroska_subtitles_test PRIVATE wam_native_core)
  add_test(NAME matroska_subtitles COMMAND wam_matroska_subtitles_test)

  add_executable(wam_chapters_test chapters_test.cpp)
  target_link_libraries(wam_chapters_test PRIVATE wam_native_core)
  add_test(NAME chapters COMMAND wam_chapters_test)

  add_executable(wam_mp4_subtitle_findings_test mp4_subtitle_findings_test.cpp)
  target_link_libraries(wam_mp4_subtitle_findings_test PRIVATE wam_native_core)
  add_test(NAME mp4_subtitle_findings COMMAND wam_mp4_subtitle_findings_test
    "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/mp4-subtitles")

  add_executable(wam_matroska_aac_test
    matroska_aac_test.cpp)
  target_link_libraries(wam_matroska_aac_test PRIVATE wam_native_core)
  add_test(NAME matroska_aac COMMAND wam_matroska_aac_test)

  add_executable(wam_matroska_opus_test
    matroska_opus_test.cpp)
  target_link_libraries(wam_matroska_opus_test PRIVATE wam_native_core)
  add_test(NAME matroska_opus COMMAND wam_matroska_opus_test)

  add_executable(wam_matroska_vorbis_test
    matroska_vorbis_test.cpp)
  target_link_libraries(wam_matroska_vorbis_test PRIVATE wam_native_core)
  add_test(NAME matroska_vorbis COMMAND wam_matroska_vorbis_test)

  add_executable(wam_matroska_ac3_test
    matroska_ac3_test.cpp)
  target_link_libraries(wam_matroska_ac3_test PRIVATE wam_native_core)
  add_test(NAME matroska_ac3 COMMAND wam_matroska_ac3_test)

  add_executable(wam_audio_downmix_test
    audio_downmix_test.cpp)
  target_link_libraries(wam_audio_downmix_test PRIVATE wam_native_core)
  add_test(NAME audio_downmix COMMAND wam_audio_downmix_test)

  add_executable(wam_adpcm_decoder_test adpcm_decoder_test.cpp)
  target_link_libraries(wam_adpcm_decoder_test PRIVATE wam_native_core)
  add_test(NAME adpcm_decoder COMMAND wam_adpcm_decoder_test)

  add_executable(wam_audio_codec_timing_test
    audio_codec_timing_test.cpp)
  target_link_libraries(wam_audio_codec_timing_test PRIVATE wam_native_core)
  add_test(NAME audio_codec_timing COMMAND wam_audio_codec_timing_test)

  add_executable(wam_native_audio_sample_rates_test
    native_audio_sample_rates_test.cpp
    ${PROJECT_SOURCE_DIR}/src/platform/macos/native_audio_sample_rates.hpp)
  target_link_libraries(wam_native_audio_sample_rates_test PRIVATE
    wam_native_core)
  add_test(NAME native_audio_sample_rates
    COMMAND wam_native_audio_sample_rates_test)

  add_executable(wam_native_coverage_admission_test
    native_coverage_admission_test.cpp)
  target_link_libraries(wam_native_coverage_admission_test PRIVATE wam_native_core)
  add_test(NAME native_coverage_admission COMMAND wam_native_coverage_admission_test)

  add_executable(wam_media_codec_facts_test
    media_codec_facts_test.cpp)
  target_link_libraries(wam_media_codec_facts_test PRIVATE wam_native_core)
  add_test(NAME media_codec_facts COMMAND wam_media_codec_facts_test)

  add_executable(wam_matroska_flac_test
    matroska_flac_test.cpp)
  target_link_libraries(wam_matroska_flac_test PRIVATE wam_native_core)
  add_test(NAME matroska_flac COMMAND wam_matroska_flac_test)

  add_executable(wam_matroska_mpeg_audio_test
    matroska_mpeg_audio_test.cpp)
  target_link_libraries(wam_matroska_mpeg_audio_test PRIVATE wam_native_core)
  add_test(NAME matroska_mpeg_audio COMMAND wam_matroska_mpeg_audio_test)

  add_executable(wam_matroska_demuxer_test
    matroska_demuxer_test.cpp)
  target_link_libraries(wam_matroska_demuxer_test PRIVATE wam_native_core)
  add_test(NAME matroska_demuxer COMMAND wam_matroska_demuxer_test)

  add_executable(wam_mpegts_demuxer_test
    mpegts_demuxer_test.cpp)
  target_link_libraries(wam_mpegts_demuxer_test PRIVATE wam_native_core)
  add_test(NAME mpegts_demuxer COMMAND wam_mpegts_demuxer_test)
  add_executable(wam_mpegts_units_test mpegts_units_test.cpp)
  target_link_libraries(wam_mpegts_units_test PRIVATE wam_native_core)
  add_test(NAME mpegts_units COMMAND wam_mpegts_units_test)
  add_executable(wam_damage_test damage_test.cpp)
  target_link_libraries(wam_damage_test PRIVATE wam_native_core)
  add_test(NAME damage COMMAND wam_damage_test)
  # Bug properties: each fixed bug restated as a rule over generated inputs
  # (docs/bug-properties.md). WAM_PROPERTY_SEED=<seed> replays one case.
  add_executable(wam_bug_properties_mpegts_test bug_properties_mpegts_test.cpp)
  target_link_libraries(wam_bug_properties_mpegts_test PRIVATE wam_native_core)
  add_test(NAME bug_properties_mpegts COMMAND wam_bug_properties_mpegts_test)
  # NEW-1 and NEW-2 (docs/bug-properties.md): seeks past the 33-bit timestamp
  # wrap. Found as open bugs, fixed by #52; now ordinary passing properties
  # under their original names.
  add_test(NAME bug_properties_mpegts_known_failures
    COMMAND wam_bug_properties_mpegts_test --known-failures)
  add_test(NAME bug_properties_mpegts_known_failure_audio
    COMMAND wam_bug_properties_mpegts_test --known-failure-audio)
  add_executable(wam_bug_properties_latm_test bug_properties_latm_test.cpp)
  target_link_libraries(wam_bug_properties_latm_test PRIVATE wam_native_core)
  add_test(NAME bug_properties_latm COMMAND wam_bug_properties_latm_test)
  add_executable(wam_bug_properties_time_test bug_properties_time_test.cpp)
  target_link_libraries(wam_bug_properties_time_test PRIVATE wam_native_core)
  add_test(NAME bug_properties_time COMMAND wam_bug_properties_time_test)
  add_executable(wam_bug_properties_codec_test bug_properties_codec_test.cpp)
  target_link_libraries(wam_bug_properties_codec_test PRIVATE wam_native_core)
  add_test(NAME bug_properties_codec COMMAND wam_bug_properties_codec_test)
  add_executable(wam_bug_properties_matroska_test
    bug_properties_matroska_test.cpp)
  target_link_libraries(wam_bug_properties_matroska_test PRIVATE wam_native_core)
  add_test(NAME bug_properties_matroska COMMAND wam_bug_properties_matroska_test)
  set(WAM_MPEGTS_FIXTURE_DIR "${PROJECT_BINARY_DIR}/mpegts-fixtures-v1")
  add_test(NAME mpegts_fixture_setup
    COMMAND "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/prepare_mpegts_fixtures.py"
      --root "${WAM_MPEGTS_FIXTURE_DIR}" --ffmpeg "${WAM_TEST_FFMPEG}")
  set_tests_properties(mpegts_fixture_setup PROPERTIES
    FIXTURES_SETUP mpegts_corpus TIMEOUT 120)
  add_test(NAME mpegts_demuxer_integration
    COMMAND wam_mpegts_demuxer_test --integration)
  set_tests_properties(mpegts_demuxer_integration PROPERTIES
    FIXTURES_REQUIRED mpegts_corpus
    ENVIRONMENT "WAM_MPEGTS_FIXTURES=${WAM_MPEGTS_FIXTURE_DIR}")

  # This optional benchmark uses POSIX-only fixture I/O.
  if(APPLE)
    # Not built by default and not a ctest test; run it by hand with
    # `cmake --build build --target wam_matroska_demuxer_bench` and
    # `build/wam_matroska_demuxer_bench --quick`.
    add_executable(wam_matroska_demuxer_bench EXCLUDE_FROM_ALL
      ${PROJECT_SOURCE_DIR}/benchmarks/matroska_demuxer_bench.cpp)
    target_link_libraries(wam_matroska_demuxer_bench PRIVATE wam_native_core)
    target_compile_features(wam_matroska_demuxer_bench PRIVATE cxx_std_20)
    target_compile_options(wam_matroska_demuxer_bench PRIVATE
      -Wall -Wextra -Wpedantic)
  endif()

  add_executable(wam_bug_properties_config_test bug_properties_config_test.cpp)
  target_link_libraries(wam_bug_properties_config_test PRIVATE wam_native_core)
  add_test(NAME bug_properties_config COMMAND wam_bug_properties_config_test)

  add_executable(wam_video_codec_configuration_test
    video_codec_configuration_test.cpp)
  target_link_libraries(
    wam_video_codec_configuration_test PRIVATE wam_native_core)
  add_test(NAME video_codec_configuration
    COMMAND wam_video_codec_configuration_test)

  add_executable(wam_native_playback_contract_test
    native_playback_contract_test.cpp)
  target_link_libraries(
    wam_native_playback_contract_test PRIVATE wam_native_core)
  add_test(NAME native_playback_contract
    COMMAND wam_native_playback_contract_test)

  add_executable(wam_native_media_dispatcher_test
    native_media_dispatcher_test.cpp)
  target_link_libraries(
    wam_native_media_dispatcher_test PRIVATE wam_native_core)
  add_test(NAME native_media_dispatcher
    COMMAND wam_native_media_dispatcher_test)
  add_executable(wam_bug_properties_dispatcher_test
    bug_properties_dispatcher_test.cpp)
  target_link_libraries(
    wam_bug_properties_dispatcher_test PRIVATE wam_native_core)
  add_test(NAME bug_properties_dispatcher
    COMMAND wam_bug_properties_dispatcher_test)

  add_executable(wam_playback_router_test
    playback_router_test.cpp)
  target_link_libraries(wam_playback_router_test PRIVATE wam_native_core)
  add_test(NAME playback_router COMMAND wam_playback_router_test)

  add_executable(wam_bug_properties_state_test bug_properties_state_test.cpp)
  target_link_libraries(wam_bug_properties_state_test PRIVATE
    wam_native_core_test_seams)
  add_test(NAME bug_properties_state COMMAND wam_bug_properties_state_test)

  add_executable(wam_native_media_clock_test native_media_clock_test.cpp)
  target_link_libraries(wam_native_media_clock_test PRIVATE
    wam_native_core_test_seams)
  add_test(NAME native_media_clock COMMAND wam_native_media_clock_test)

  add_executable(wam_native_pcm_ring_test
    native_pcm_ring_test.cpp)
  target_link_libraries(wam_native_pcm_ring_test PRIVATE wam_native_core_test_seams)
  add_test(NAME native_pcm_ring COMMAND wam_native_pcm_ring_test)

  # Implicit-invariant checks catalogued in docs/invariants.md: exhaustive
  # enumerations of small domains plus seeded property sweeps.
  foreach(WAM_INVARIANT_AREA IN ITEMS time ring bitreader router fuzz)
    add_executable(wam_invariants_${WAM_INVARIANT_AREA}_test
      invariants_${WAM_INVARIANT_AREA}_test.cpp)
    target_link_libraries(wam_invariants_${WAM_INVARIANT_AREA}_test PRIVATE
      wam_native_core_test_seams)
    target_compile_features(wam_invariants_${WAM_INVARIANT_AREA}_test PRIVATE
      cxx_std_20)
    target_compile_options(wam_invariants_${WAM_INVARIANT_AREA}_test PRIVATE
      -Wall -Wextra -Wpedantic)
    add_test(NAME invariants_${WAM_INVARIANT_AREA}
      COMMAND wam_invariants_${WAM_INVARIANT_AREA}_test)
  endforeach()

  add_executable(wam_invariants_counterexamples_test
    invariants_counterexamples_test.cpp)
  target_link_libraries(wam_invariants_counterexamples_test PRIVATE
    wam_native_core_test_seams)
  target_compile_features(wam_invariants_counterexamples_test PRIVATE
    cxx_std_20)
  target_compile_options(wam_invariants_counterexamples_test PRIVATE
    -Wall -Wextra -Wpedantic)
  # Counterexamples, all fixed (docs/invariants.md), kept as ordinary
  # regression tests.
  foreach(WAM_COUNTEREXAMPLE IN ITEMS
      vorbis-lacing-reads-past-span
      mp4-largesize-wrap-never-terminates
      matroska-subtitle-time-overflows
      cue-lookup-depends-on-hint
      cue-lookup-misses-covering-cue
      tx3g-spans-ignore-trimmed-prefix
      tx3g-style-cap-is-per-box
      running-clock-rate-fails-its-own-proof
      annexb-keeps-trailing-zeros
      pes-header-length-above-246-refused
      router-drops-ended-after-rate-change
      router-swallows-open-after-failed-stop)
    add_test(NAME invariants_counterexample_${WAM_COUNTEREXAMPLE}
      COMMAND wam_invariants_counterexamples_test ${WAM_COUNTEREXAMPLE})
  endforeach()

  # Machine-checked proofs, run only where z3 is already installed.
  find_program(WAM_Z3 z3)
  if(WAM_Z3)
    add_test(NAME invariants_proof_matroska_frames_no_overflow
      COMMAND ${WAM_Z3} -T:300
        ${CMAKE_CURRENT_SOURCE_DIR}/invariants_proofs/matroska_frames_no_overflow.smt2)
    set_tests_properties(invariants_proof_matroska_frames_no_overflow
      PROPERTIES PASS_REGULAR_EXPRESSION "^unsat")
  endif()

  add_executable(wam_native_audio_render_core_test
    native_audio_render_core_test.cpp)
  target_link_libraries(wam_native_audio_render_core_test PRIVATE
    wam_native_core_test_seams)
  add_test(NAME native_audio_render_core
    COMMAND wam_native_audio_render_core_test)
  add_executable(wam_bug_properties_render_test
    bug_properties_render_test.cpp)
  target_link_libraries(wam_bug_properties_render_test PRIVATE
    wam_native_core_test_seams)
  add_test(NAME bug_properties_render COMMAND wam_bug_properties_render_test)

  foreach(WAM_NATIVE_CORE_TEST_TARGET IN ITEMS
      wam_matroska_walk_test
      wam_matroska_aac_test
      wam_matroska_ebml_test
      wam_fragmented_mp4_test
      wam_flv_tags_test
      wam_subtitle_text_test
      wam_embedded_captions_test
      wam_subtitle_bitmap_test
      wam_matroska_subtitles_test
      wam_chapters_test
      wam_mp4_subtitle_findings_test
      wam_matroska_opus_test
      wam_matroska_vorbis_test
      wam_matroska_ac3_test
      wam_audio_downmix_test
      wam_audio_codec_timing_test
      wam_native_audio_sample_rates_test
      wam_media_codec_facts_test
      wam_matroska_flac_test
      wam_matroska_mpeg_audio_test
      wam_matroska_demuxer_test
      wam_mpegts_demuxer_test
      wam_mpegts_units_test
      wam_damage_test
      wam_video_codec_configuration_test
      wam_native_media_source_test
      wam_native_playback_contract_test
      wam_native_media_dispatcher_test
      wam_playback_router_test
      wam_native_media_clock_test
      wam_native_pcm_ring_test
      wam_native_audio_render_core_test
      wam_bug_properties_render_test)
    target_compile_features(${WAM_NATIVE_CORE_TEST_TARGET} PRIVATE
      cxx_std_20)
    target_compile_options(${WAM_NATIVE_CORE_TEST_TARGET} PRIVATE
      -Wall -Wextra -Wpedantic)
  endforeach()
  set_tests_properties(
    matroska_walk
    matroska_aac
    matroska_ebml
    fragmented_mp4
    flv_tags
    subtitle_text
    embedded_captions
    subtitle_bitmap
    matroska_subtitles
    matroska_opus
    matroska_vorbis
    matroska_ac3
    audio_downmix
    audio_codec_timing
    native_audio_sample_rates
    media_codec_facts
    matroska_flac
    matroska_mpeg_audio
    matroska_demuxer
    mpegts_demuxer
    mpegts_units
    video_codec_configuration
    native_media_source
    native_playback_contract
    native_media_dispatcher
    playback_router
    native_media_clock
    native_pcm_ring
    native_audio_render_core
    PROPERTIES TIMEOUT 10)
endif()

add_executable(wam_playback_policy_test playback_policy_test.cpp)
target_include_directories(wam_playback_policy_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME playback_policy COMMAND wam_playback_policy_test)

add_executable(wam_launch_rules_test launch_rules_test.cpp)
target_include_directories(wam_launch_rules_test PRIVATE ${PROJECT_SOURCE_DIR}/src/qt)
target_link_libraries(wam_launch_rules_test PRIVATE wam_app_test_seams)
add_test(NAME launch_rules COMMAND wam_launch_rules_test)

add_executable(wam_sidecar_subtitles_test sidecar_subtitles_test.cpp)
target_link_libraries(wam_sidecar_subtitles_test PRIVATE wam_app_test_seams)
add_test(NAME sidecar_subtitles COMMAND wam_sidecar_subtitles_test)

add_executable(wam_jobs_test jobs_test.cpp)
target_link_libraries(wam_jobs_test PRIVATE wam_app_core)
add_test(NAME jobs COMMAND wam_jobs_test)

if(APPLE)
  add_executable(wam_job_records_test job_records_test.cpp)
  target_link_libraries(wam_job_records_test PRIVATE wam_app_core)
  add_test(NAME job_records COMMAND wam_job_records_test)
endif()

# Bug properties for the application core (docs/bug-properties.md).
add_executable(wam_bug_properties_app_test bug_properties_app_test.cpp)
target_link_libraries(wam_bug_properties_app_test PRIVATE wam_app_core)
add_test(NAME bug_properties_app COMMAND wam_bug_properties_app_test)
add_executable(wam_bug_properties_qt_test bug_properties_qt_test.cpp)
target_link_libraries(wam_bug_properties_qt_test PRIVATE wam_app_test_seams)
if(APPLE)
  # The metrics formatter is compiled only into the macOS app.
  target_sources(wam_bug_properties_qt_test PRIVATE
    ${PROJECT_SOURCE_DIR}/src/qt/native_playback_metrics.cpp)
  target_compile_definitions(wam_bug_properties_qt_test PRIVATE
    WAM_BUG_PROPERTIES_METRICS=1)
endif()
add_test(NAME bug_properties_qt COMMAND wam_bug_properties_qt_test)

add_executable(wam_state_test state_store_test.cpp)
target_link_libraries(wam_state_test PRIVATE wam_app_core)
add_test(NAME state_store COMMAND wam_state_test)

# Implicit-invariant checks for the state store (docs/invariants.md S1..S5).
add_executable(wam_invariants_state_test invariants_state_test.cpp)
target_link_libraries(wam_invariants_state_test PRIVATE wam_app_core)
target_compile_options(wam_invariants_state_test PRIVATE
  -Wall -Wextra -Wpedantic)
add_test(NAME invariants_state
  COMMAND wam_invariants_state_test ${CMAKE_CURRENT_BINARY_DIR})
# Fixed state counterexamples (docs/invariants.md S1b, S5b), kept as ordinary
# regression tests.
foreach(WAM_STATE_COUNTEREXAMPLE IN ITEMS
    position-precision
    gate-exception-leaves-phantom-timer)
  add_test(NAME invariants_counterexample_state-${WAM_STATE_COUNTEREXAMPLE}
    COMMAND wam_invariants_state_test ${CMAKE_CURRENT_BINARY_DIR}
            ${WAM_STATE_COUNTEREXAMPLE})
endforeach()

# The pointer-scroll gesture model links no Qt at all: normalization, axis
# lock and the 100% detent are decided there and proved here without a GUI.
add_executable(wam_scroll_gesture_test scroll_gesture_test.cpp)
target_link_libraries(wam_scroll_gesture_test PRIVATE wam_app_core)
target_compile_options(wam_scroll_gesture_test PRIVATE
  -Wall -Wextra -Wpedantic)
add_test(NAME scroll_gesture COMMAND wam_scroll_gesture_test)

# Go to Time, the A-B loop and the subtitle delay clamp: pure arithmetic.
add_executable(wam_transport_math_test transport_math_test.cpp)
target_link_libraries(wam_transport_math_test PRIVATE wam_app_core)
target_compile_options(wam_transport_math_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME transport_math COMMAND wam_transport_math_test)

# The play queue and natural filename order, Qt-free (src/play_queue.hpp).
add_executable(wam_play_queue_test play_queue_test.cpp)
target_link_libraries(wam_play_queue_test PRIVATE wam_app_core)
target_compile_options(wam_play_queue_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME play_queue COMMAND wam_play_queue_test)

# Save Screenshot naming and its never-overwrite writer; Media Info rows.
add_executable(wam_screenshot_test screenshot_test.cpp)
target_link_libraries(wam_screenshot_test PRIVATE wam_app_test_seams)
add_test(NAME screenshot COMMAND wam_screenshot_test)
set_tests_properties(screenshot PROPERTIES WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
add_executable(wam_media_info_test media_info_test.cpp)
target_link_libraries(wam_media_info_test PRIVATE wam_app_test_seams)
add_test(NAME media_info COMMAND wam_media_info_test)
# The Audio menu's track labels (src/qt/audio_tracks.hpp).
add_executable(wam_audio_tracks_test audio_tracks_test.cpp)
target_link_libraries(wam_audio_tracks_test PRIVATE wam_app_test_seams)
add_test(NAME audio_tracks COMMAND wam_audio_tracks_test)
# The output device choice against the fake device list (src/qt/audio_output.hpp).
add_executable(wam_audio_output_test audio_output_test.cpp)
target_link_libraries(wam_audio_output_test PRIVATE wam_app_test_seams)
add_test(NAME audio_output COMMAND wam_audio_output_test)

# The play queue's Unicode-form dedupe and Open Recent's network-path rule.
add_executable(wam_queue_recent_test queue_recent_test.cpp)
target_link_libraries(wam_queue_recent_test PRIVATE wam_app_test_seams)
add_test(NAME queue_recent COMMAND wam_queue_recent_test)
set_tests_properties(queue_recent PROPERTIES WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")

# The app's sources once, with the Qt-side test seams (WAM_QT_TEST_SEAMS) and
# without the macOS native playback owner, which these controller and core
# tests replace with injected mpv and preview seams. The window manager needs
# the app's platform window chrome, which no test here drives.
list(TRANSFORM WAM_APP_SOURCES PREPEND "${PROJECT_SOURCE_DIR}/")
list(FILTER WAM_APP_SOURCES EXCLUDE REGEX "/window_manager\\.(cpp|hpp)$")
add_library(wam_app_test_seams STATIC EXCLUDE_FROM_ALL ${WAM_APP_SOURCES})
target_include_directories(wam_app_test_seams PUBLIC ${PROJECT_SOURCE_DIR}/src)
target_compile_definitions(wam_app_test_seams PUBLIC WAM_QT_TEST_SEAMS=1)
target_compile_options(wam_app_test_seams PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(wam_app_test_seams PUBLIC
  Qt6::Core
  Qt6::Gui
  Qt6::Qml
  Qt6::Quick
  Qt6::OpenGL
  Qt6::Network
  wam_app_core_test_seams
  wam_mpv_runtime_test_seams
  wam_native_core_test_seams
  wam_caption_runtime
  $<TARGET_NAME_IF_EXISTS:wam_caption_prompt>)
if(APPLE)
  target_compile_options(wam_app_test_seams PRIVATE
    "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
  target_link_libraries(wam_app_test_seams PUBLIC wam_macos_native_layer
    "${WAM_OPENGL_FRAMEWORK}" "${WAM_IOSURFACE_FRAMEWORK}")
endif()

add_executable(wam_queue_controller_test queue_controller_test.cpp)
target_link_libraries(wam_queue_controller_test PRIVATE
  wam_app_test_seams ${WAM_MPV_INTEGRATION_TEST_TARGET})
add_test(NAME queue_controller COMMAND wam_queue_controller_test)
set_tests_properties(queue_controller PROPERTIES WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")

if(APPLE)
  add_executable(wam_frame_pacer_test frame_pacer_test.cpp
    ${PROJECT_SOURCE_DIR}/src/qt/macos/frame_pacer.mm)
  target_include_directories(wam_frame_pacer_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_options(wam_frame_pacer_test PRIVATE
    "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
  target_link_libraries(wam_frame_pacer_test PRIVATE Qt6::Gui "${WAM_APPKIT_FRAMEWORK}"
    "-framework CoreVideo")
  add_test(NAME frame_pacer COMMAND wam_frame_pacer_test)
  set_tests_properties(frame_pacer PROPERTIES TIMEOUT 20
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()
add_executable(wam_player_controller_lazy_test player_controller_lazy_test.cpp)
target_link_libraries(wam_player_controller_lazy_test PRIVATE
  wam_app_test_seams ${WAM_MPV_INTEGRATION_TEST_TARGET})
add_test(NAME player_controller_lazy COMMAND wam_player_controller_lazy_test)
set_tests_properties(player_controller_lazy PROPERTIES TIMEOUT 60)
if(APPLE)
  find_package(Qt6 REQUIRED COMPONENTS GuiPrivate)
  add_executable(wam_app_text_test app_text_test.cpp)
  target_compile_definitions(wam_app_text_test PRIVATE
    WAM_QML_DIR="${PROJECT_SOURCE_DIR}/qml")
  target_link_libraries(wam_app_text_test PRIVATE Qt6::Quick Qt6::GuiPrivate)
  foreach(scale IN ITEMS 1 2)
    add_test(NAME app_text_${scale}x COMMAND wam_app_text_test)
    set_tests_properties(app_text_${scale}x PROPERTIES TIMEOUT 60
      ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_SCALE_FACTOR=${scale}")
  endforeach()
  add_executable(wam_mpv_surface_test mpv_surface_test.mm)
  target_compile_options(wam_mpv_surface_test PRIVATE -fobjc-arc)
  target_link_libraries(wam_mpv_surface_test PRIVATE
    wam_app_test_seams ${WAM_MPV_INTEGRATION_TEST_TARGET})
  add_test(NAME mpv_surface COMMAND wam_mpv_surface_test)
  set_tests_properties(mpv_surface PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
endif()
# Caption jobs through the controller, against fake tools. The executable has
# a directory of its own because it installs those fakes beside itself, where
# the tool search looks first.
if(UNIX)
  add_executable(wam_background_jobs_test background_jobs_test.cpp)
  set_target_properties(wam_background_jobs_test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/background_jobs")
  target_link_libraries(wam_background_jobs_test PRIVATE
    wam_app_test_seams ${WAM_MPV_INTEGRATION_TEST_TARGET})
  add_test(NAME background_jobs COMMAND wam_background_jobs_test)
  set_tests_properties(background_jobs PROPERTIES TIMEOUT 300
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

# Against a server of its own on this computer; nothing leaves it.
add_executable(wam_caption_model_download_test caption_model_download_test.cpp)
target_link_libraries(wam_caption_model_download_test PRIVATE
  wam_app_test_seams ${WAM_MPV_INTEGRATION_TEST_TARGET})
add_test(NAME caption_model_download COMMAND wam_caption_model_download_test)
set_tests_properties(caption_model_download PROPERTIES TIMEOUT 60)
if(APPLE)
  # The process has to end long before a lookup of 20 seconds does.
  add_library(wam_slow_lookup SHARED support/slow_lookup.cpp)
  add_dependencies(wam_caption_model_download_test wam_slow_lookup)
  foreach(lookup_case "--quit-during-lookup first" "--quit-during-lookup redirect" "--count-lookups")
    string(REPLACE " " ";" lookup_arguments "${lookup_case}")
    string(REGEX REPLACE "[^a-z]+" "_" lookup_name "${lookup_case}")
    add_test(NAME caption_model${lookup_name} COMMAND "${CMAKE_COMMAND}" -E env
      "WAM_TEST_LOOKUPS=${PROJECT_BINARY_DIR}/lookups${lookup_name}.log"
      "DYLD_INSERT_LIBRARIES=$<TARGET_FILE:wam_slow_lookup>"
      "$<TARGET_FILE:wam_caption_model_download_test>" ${lookup_arguments})
    set_tests_properties(caption_model${lookup_name} PROPERTIES TIMEOUT 12)
  endforeach()
endif()

add_executable(wam_bug_properties_controller_test
  bug_properties_controller_test.cpp)
target_link_libraries(wam_bug_properties_controller_test PRIVATE
  wam_app_test_seams ${WAM_MPV_INTEGRATION_TEST_TARGET})
add_test(NAME bug_properties_controller
  COMMAND wam_bug_properties_controller_test)
set_tests_properties(bug_properties_controller PROPERTIES TIMEOUT 30)

add_executable(wam_player_core_render_context_permission_test
  player_core_render_context_permission_test.cpp)
target_link_libraries(wam_player_core_render_context_permission_test PRIVATE
  wam_app_test_seams ${WAM_MPV_INTEGRATION_TEST_TARGET})
add_test(NAME player_core_render_context_permission
  COMMAND wam_player_core_render_context_permission_test)
set_tests_properties(player_core_render_context_permission PROPERTIES
  TIMEOUT 30 SKIP_RETURN_CODE 77)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set_tests_properties(player_controller_lazy player_core_render_context_permission
    bug_properties_controller PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()

add_executable(wam_render_lifecycle_test
  render_lifecycle_test.cpp
  ${PROJECT_SOURCE_DIR}/src/qt/render_lifecycle.hpp)
target_include_directories(wam_render_lifecycle_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME render_lifecycle COMMAND wam_render_lifecycle_test)

if(WAM_DEV_FFMPEG_EXECUTABLE AND WAM_TEST_FFPROBE)
  add_executable(wam_export_integration_test
    export_integration_test.cpp)
  target_link_libraries(wam_export_integration_test PRIVATE wam_app_core)
  if(APPLE)
    add_test(NAME export_presets COMMAND wam_export_integration_test
      "${WAM_DEV_FFMPEG_EXECUTABLE}" "${WAM_TEST_FFPROBE}" --all-presets)
  endif()
  add_test(NAME export_duration COMMAND wam_export_integration_test
    "${WAM_DEV_FFMPEG_EXECUTABLE}" "${WAM_TEST_FFPROBE}")
  if(APPLE)
    add_executable(wam_export_output_test export_output_test.cpp)
    target_link_libraries(wam_export_output_test PRIVATE
      wam_app_test_seams ${WAM_MPV_INTEGRATION_TEST_TARGET})
    foreach(export_case IN ITEMS cut_short copy_cut_short ends_early
                                 trim_markers next_file variable_rate
                                 audio_gap silence tracks chapters turned oversized
                                 cover_art surround programs stalled file_type
                                 failures copy_note gif_shape)
      add_test(NAME export_${export_case} COMMAND wam_export_output_test
        "${WAM_DEV_FFMPEG_EXECUTABLE}" "${WAM_TEST_FFPROBE}" ${export_case})
      set_tests_properties(export_${export_case} PROPERTIES TIMEOUT 300)
    endforeach()
  endif()
  if(UNIX)
    add_executable(wam_caption_extraction_test caption_extraction_test.cpp)
    target_link_libraries(wam_caption_extraction_test PRIVATE wam_app_core)
    add_test(NAME caption_extraction COMMAND wam_caption_extraction_test
      "${WAM_DEV_FFMPEG_EXECUTABLE}")
  endif()
endif()

if(APPLE)
  add_executable(wam_termination_signal_test termination_signal_test.cpp)
  target_include_directories(wam_termination_signal_test PRIVATE ${PROJECT_SOURCE_DIR}/src/qt)
  target_link_libraries(wam_termination_signal_test PRIVATE Qt6::Core)
  add_test(NAME macos_termination_signal COMMAND wam_termination_signal_test)
  set_tests_properties(macos_termination_signal PROPERTIES TIMEOUT 10)

  string(REPLACE "." "\\." WAM_MACOS_DEPLOYMENT_TARGET_REGEX
    "${CMAKE_OSX_DEPLOYMENT_TARGET}")
  add_test(NAME macos_deployment_target
    COMMAND /usr/bin/otool -l "$<TARGET_FILE:wam>")
  set_tests_properties(macos_deployment_target PROPERTIES
    PASS_REGULAR_EXPRESSION
      "minos ${WAM_MACOS_DEPLOYMENT_TARGET_REGEX}")

  if(TARGET wam_translation)
    add_test(NAME verify_runtime COMMAND sh "${PROJECT_SOURCE_DIR}/tests/verify_runtime_test.sh"
      "$<TARGET_BUNDLE_DIR:wam>" "${PROJECT_BINARY_DIR}/verify-runtime")
    set_tests_properties(verify_runtime PROPERTIES TIMEOUT 120
      ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
  endif()

  if(WAM_ENABLE_MACOS_NATIVE_VIDEO)
    # Tests that drive WAM_NATIVE_TEST_SEAMS link the *_test_seams twins
    # (cmake/TestSeams.cmake); the rest link the production libraries.
    add_executable(wam_avfoundation_media_source_test avfoundation_media_source_test.mm)
    target_link_libraries(wam_avfoundation_media_source_test PRIVATE wam_macos_native_backend_test_seams)
    set(offset_audio_fixture "${PROJECT_BINARY_DIR}/offset-audio.mp4")
    add_test(NAME avfoundation_offset_audio_fixture COMMAND "${WAM_TEST_FFMPEG}"
      -v error -y -f lavfi -i color=size=32x32:rate=25:duration=2
      -itsoffset 0.25 -f lavfi -i anullsrc=r=48000:cl=stereo:d=2
      -c:v libx264 -bf 0 -c:a aac "${offset_audio_fixture}")
    set_tests_properties(avfoundation_offset_audio_fixture PROPERTIES
      FIXTURES_SETUP avfoundation_offset_audio)
    # Every picture of clips whose sync samples do not all clear the decoder.
    set(seek_pixels "${PROJECT_BINARY_DIR}/seek-pixels")
    add_executable(wam_seek_pixels_test seek_pixels_test.mm)
    target_link_libraries(wam_seek_pixels_test PRIVATE wam_macos_native_backend_test_seams)
    add_test(NAME seek_pixels_fixtures COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/seek_pixels_fixtures.py" "${WAM_TEST_FFMPEG}" "${seek_pixels}")
    set_tests_properties(seek_pixels_fixtures PROPERTIES FIXTURES_SETUP seek_pixels TIMEOUT 120)
    add_test(NAME macos_seek_pixels COMMAND wam_seek_pixels_test
      "${seek_pixels}/h264-closed.mp4" "${seek_pixels}/h264-open.mp4"
      "${seek_pixels}/h264-no-idr.mp4" "${seek_pixels}/hevc-cra.mp4"
      "${seek_pixels}/hevc-bla.mp4" "${seek_pixels}/hevc-idr10.mp4"
      "${seek_pixels}/h264-open.mkv" "${seek_pixels}/h264-open.ts" "${seek_pixels}/h264-open.flv"
      "${seek_pixels}/h264-no-idr.ts" "${seek_pixels}/h264-broadcast.ts"
      "${seek_pixels}/hevc-cra.mkv" "${seek_pixels}/hevc-cra.ts")
    if(WAM_ENABLE_AVCODEC_STAGE)
      set(damaged_by_ffmpeg "${seek_pixels}/mpeg4-asp.mp4")
    endif()
    add_test(NAME macos_damaged_pixels COMMAND wam_seek_pixels_test --damaged ${damaged_by_ffmpeg}
      "${seek_pixels}/h264-closed.mp4" "${seek_pixels}/h264-open.mp4"
      "${seek_pixels}/h264-open.ts" "${seek_pixels}/two-channels.ts" "${seek_pixels}/hevc-cra.mp4"
      "${seek_pixels}/hevc-idr10.mp4" "${seek_pixels}/h264-open.mkv"
      "${seek_pixels}/vp8.webm" "${seek_pixels}/mpeg4.avi")
    set_tests_properties(macos_seek_pixels macos_damaged_pixels PROPERTIES
      FIXTURES_REQUIRED seek_pixels TIMEOUT 600)

    set(damaged_sound "${PROJECT_BINARY_DIR}/damaged-sound")
    add_executable(wam_damaged_sound_test damaged_sound_test.mm)
    target_link_libraries(wam_damaged_sound_test PRIVATE wam_macos_native_backend_test_seams)
    add_test(NAME damaged_sound_fixtures COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/damaged_sound_fixtures.py" "${WAM_TEST_FFMPEG}" "${damaged_sound}")
    set_tests_properties(damaged_sound_fixtures PROPERTIES FIXTURES_SETUP damaged_sound TIMEOUT 120)
    set(damaged_sounds aac.m4a aac.mkv mp3.mkv ac3.mkv eac3.mp4 opus.mkv flac.mkv pcm.mkv)
    if(WAM_ENABLE_AVCODEC_STAGE)
      list(APPEND damaged_sounds dts.mkv truehd.mkv)
    endif()
    list(TRANSFORM damaged_sounds PREPEND "${damaged_sound}/")
    add_test(NAME macos_damaged_sound COMMAND wam_damaged_sound_test ${damaged_sounds})
    set_tests_properties(macos_damaged_sound PROPERTIES
      FIXTURES_REQUIRED damaged_sound TIMEOUT 600)
    # Four seconds of picture over two of sound, for each reader.
    set(past_sound "${PROJECT_BINARY_DIR}/seek-past-sound")
    add_executable(wam_seek_past_sound_test seek_past_sound_test.mm)
    target_link_libraries(wam_seek_past_sound_test PRIVATE wam_macos_native_backend)
    set(past_sound_files)
    foreach(kind mp4 mkv ts flv)
      list(APPEND past_sound_files "${past_sound}.${kind}")
      add_test(NAME seek_past_sound_${kind} COMMAND "${WAM_TEST_FFMPEG}"
        -v error -y -f lavfi -i testsrc2=size=320x180:rate=30:duration=4
        -f lavfi -i sine=frequency=330:sample_rate=48000:duration=2
        -c:v libx264 -preset veryfast -g 30 -bf 2 -pix_fmt yuv420p
        -c:a aac -ac 2 "${past_sound}.${kind}")
      set_tests_properties(seek_past_sound_${kind} PROPERTIES FIXTURES_SETUP seek_past_sound)
    endforeach()
    add_test(NAME macos_seek_past_sound COMMAND wam_seek_past_sound_test ${past_sound_files})
    set_tests_properties(macos_seek_past_sound PROPERTIES FIXTURES_REQUIRED seek_past_sound TIMEOUT 60)
    # And eight seconds whose sound is missing from the third to the fifth.
    set(sound_gap_files)
    foreach(kind mp4 mkv ts)
      list(APPEND sound_gap_files "${past_sound}-gap.${kind}")
      add_test(NAME sound_gap_${kind} COMMAND "${WAM_TEST_FFMPEG}"
        -v error -y -f lavfi -i testsrc2=size=320x180:rate=30:duration=8
        -f lavfi -i sine=frequency=330:sample_rate=48000:duration=8
        -c:v libx264 -preset veryfast -g 30 -bf 2 -pix_fmt yuv420p
        -c:a aac -ac 2 -bsf:a "noise=drop=between(pts*tb\\,3\\,5)" "${past_sound}-gap.${kind}")
      set_tests_properties(sound_gap_${kind} PROPERTIES FIXTURES_SETUP sound_gap)
    endforeach()
    add_test(NAME macos_sound_gap COMMAND wam_seek_past_sound_test --gap ${sound_gap_files})
    set_tests_properties(macos_sound_gap PROPERTIES FIXTURES_REQUIRED sound_gap TIMEOUT 60)
    # Reordered pictures, a sync sample every second and edited AAC.
    set(seek_fixture "${PROJECT_BINARY_DIR}/seek-reordered.mp4")
    add_test(NAME seek_reordered_fixture COMMAND "${WAM_TEST_FFMPEG}"
      -v error -y -f lavfi -i testsrc2=size=320x180:rate=30:duration=4
      -f lavfi -i sine=frequency=330:sample_rate=48000:duration=4
      -c:v libx264 -preset veryfast -g 30 -bf 2 -pix_fmt yuv420p
      -c:a aac -ac 2 "${seek_fixture}")
    set_tests_properties(seek_reordered_fixture PROPERTIES FIXTURES_SETUP seek_reordered)
    # The same media behind an edit that begins inside a picture.
    set(seek_trimmed_fixture "${PROJECT_BINARY_DIR}/seek-trimmed.mp4")
    add_test(NAME seek_trimmed_fixture COMMAND "${WAM_TEST_FFMPEG}"
      -v error -y -ss 1.517 -i "${seek_fixture}" -c copy "${seek_trimmed_fixture}")
    set_tests_properties(seek_trimmed_fixture PROPERTIES DEPENDS seek_reordered_fixture
      FIXTURES_SETUP seek_reordered)
    add_test(NAME macos_avfoundation_seek
      COMMAND wam_avfoundation_media_source_test --seek "${seek_fixture}"
        "${seek_pixels}/h264-open.mp4" "${seek_trimmed_fixture}" "${offset_audio_fixture}")
    add_test(NAME macos_avfoundation_seek_audio_tail
      COMMAND wam_avfoundation_media_source_test --seek-audio-tail "${offset_audio_fixture}")
    set_tests_properties(macos_avfoundation_seek_audio_tail PROPERTIES
      FIXTURES_REQUIRED avfoundation_offset_audio TIMEOUT 15)
    add_executable(wam_aac_table_differential_test aac_table_differential_test.mm)
    target_link_libraries(wam_aac_table_differential_test PRIVATE wam_macos_native_backend)
    set(aac_gap_fixture "${PROJECT_BINARY_DIR}/aac-gap.mp4")
    set(aac_apple_fixture "${PROJECT_BINARY_DIR}/aac-apple.m4a")
    add_test(NAME aac_table_fixtures COMMAND "${WAM_TEST_FFMPEG}" -v error -y
      -f lavfi -i sine=sample_rate=48000:duration=6 -filter_complex "[0]asplit[a][b];[a]aselect=not(between(t\\,2\\,2.5))[gap]"
      -map "[gap]" -c:a aac "${aac_gap_fixture}" -map "[b]" -c:a aac_at "${aac_apple_fixture}")
    set_tests_properties(aac_table_fixtures PROPERTIES FIXTURES_SETUP aac_tables)
    add_test(NAME aac_table_differential COMMAND wam_aac_table_differential_test
      "${aac_gap_fixture}" "${aac_apple_fixture}" "${WAMKIT_TEST_FIXTURE_DIR}/av.mp4")
    set_tests_properties(aac_table_differential PROPERTIES
      FIXTURES_REQUIRED "aac_tables;wamkit_media" TIMEOUT 30)
    set(hidden_sound_fixture "${PROJECT_BINARY_DIR}/hidden-sound.mp4")
    set(hidden_then_aac_fixture "${PROJECT_BINARY_DIR}/hidden-then-aac.mp4")
    add_test(NAME avfoundation_hidden_sound_fixture COMMAND "${WAM_TEST_FFMPEG}"
      -v error -y -f lavfi -i color=size=32x32:rate=25:duration=2 -f lavfi -i anullsrc=r=48000:cl=stereo:d=2
      -c:v libx264 -bf 0 -c:a libmp3lame "${hidden_sound_fixture}"
      -map 0 -map 1 -map 1 -c:v libx264 -bf 0 -c:a:0 libmp3lame -c:a:1 aac "${hidden_then_aac_fixture}")
    set_tests_properties(avfoundation_hidden_sound_fixture PROPERTIES
      FIXTURES_SETUP avfoundation_hidden_sound)
    add_test(NAME macos_avfoundation_hidden_sound
      COMMAND wam_avfoundation_media_source_test --hidden-sound "${hidden_sound_fixture}" "${hidden_then_aac_fixture}")
    set_tests_properties(macos_avfoundation_hidden_sound PROPERTIES
      FIXTURES_REQUIRED avfoundation_hidden_sound TIMEOUT 15)
    add_test(NAME macos_avfoundation_reader_cancellation
      COMMAND wam_avfoundation_media_source_test --cancel-only
        "${WAMKIT_TEST_FIXTURE_DIR}/av.mp4")
    set_tests_properties(macos_avfoundation_reader_cancellation PROPERTIES
      TIMEOUT 15 FIXTURES_REQUIRED wamkit_media)
    add_test(NAME macos_avfoundation_media_source
      COMMAND wam_avfoundation_media_source_test)
    set_tests_properties(macos_avfoundation_media_source PROPERTIES
      TIMEOUT 30)

    add_executable(wam_avfoundation_preview_source_test avfoundation_preview_source_test.mm)
    target_link_libraries(wam_avfoundation_preview_source_test PRIVATE wam_macos_native_backend_test_seams)
    add_test(NAME macos_avfoundation_preview_source
      COMMAND wam_avfoundation_preview_source_test "${WAMKIT_TEST_FIXTURE_DIR}/av.mp4")
    set_tests_properties(macos_avfoundation_preview_source PROPERTIES
      TIMEOUT 30 FIXTURES_REQUIRED wamkit_media)

    add_executable(wam_native_apple_audio_probe native_apple_audio_probe.mm)
    target_link_libraries(wam_native_apple_audio_probe PRIVATE
      "${WAM_FOUNDATION_FRAMEWORK}" "${WAM_AUDIOTOOLBOX_FRAMEWORK}")

    add_executable(wam_native_apple_video_probe native_apple_video_probe.mm)
    target_link_libraries(wam_native_apple_video_probe PRIVATE
      wam_macos_native_backend "-framework ImageIO")

    add_executable(wam_native_coverage_source_probe
      native_coverage_source_probe.mm)
    target_link_libraries(wam_native_coverage_source_probe PRIVATE
      wam_macos_native_backend)

    add_executable(wam_native_coverage_audio_probe
      native_coverage_audio_probe.mm)
    target_link_libraries(wam_native_coverage_audio_probe PRIVATE
      wam_macos_native_backend)
    add_test(NAME ac3_decoder_lead_in
      COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/ac3_decoder_lead_in_proof.py"
        --probe "$<TARGET_FILE:wam_native_coverage_audio_probe>"
        --ffmpeg "${WAM_TEST_FFMPEG}")
    set_tests_properties(ac3_decoder_lead_in PROPERTIES TIMEOUT 240)
    add_test(NAME vorbis_variable_block
      COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/vorbis_variable_block_proof.py"
        --probe "$<TARGET_FILE:wam_native_coverage_audio_probe>"
        --ffmpeg "${WAM_TEST_FFMPEG}"
        --fixtures "${PROJECT_SOURCE_DIR}/tests/fixtures/vorbis")
    set_tests_properties(vorbis_variable_block PROPERTIES TIMEOUT 240)

    add_test(NAME native_coverage_wiring
      COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/native_coverage_wiring_test.py"
        --app "$<TARGET_FILE:wam>" --ffmpeg "${WAM_TEST_FFMPEG}")
    # Native menus need Cocoa; the harness itself guarantees parked,
    # muted, nonactivating windows even when the rest of ctest is offscreen.
    set_tests_properties(native_coverage_wiring PROPERTIES TIMEOUT 180
      ENVIRONMENT "QT_QPA_PLATFORM=cocoa")
    add_test(NAME macos_native_coverage_integration
      COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/native_coverage_integration.py"
        --audio "$<TARGET_FILE:wam_native_coverage_audio_probe>"
        --source "$<TARGET_FILE:wam_native_coverage_source_probe>"
        --ffmpeg "${WAM_TEST_FFMPEG}")
    set_tests_properties(macos_native_coverage_integration PROPERTIES TIMEOUT 90)
    add_test(NAME native_coverage_revert_anchors
      COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/native_coverage_revert.py" --check-anchors)
    add_test(NAME macos_native_phase0b_integration
      COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/native_phase0b_integration.py"
        --source "$<TARGET_FILE:wam_native_coverage_source_probe>"
        --video "$<TARGET_FILE:wam_native_apple_video_probe>"
        --ffmpeg "${WAM_TEST_FFMPEG}")
    set_tests_properties(macos_native_phase0b_integration PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77)

    add_executable(wam_native_audio_converter_test
      native_audio_converter_test.mm)
    target_link_libraries(wam_native_audio_converter_test PRIVATE
      wam_macos_native_backend_test_seams)
    add_test(NAME macos_native_audio_converter
      COMMAND wam_native_audio_converter_test)
    set_tests_properties(macos_native_audio_converter PROPERTIES
      TIMEOUT 20)

    add_executable(wam_native_audio_session_test native_audio_session_test.mm)
    target_link_libraries(wam_native_audio_session_test PRIVATE
      wam_macos_native_backend_test_seams)
    target_compile_options(wam_native_audio_session_test PRIVATE
      -Werror -Wconversion -Wsign-conversion -Wshadow -Wundef -Wcast-align
      -Wformat=2 -Wimplicit-fallthrough)
    add_test(NAME macos_native_audio_session
      COMMAND wam_native_audio_session_test)
    set_tests_properties(macos_native_audio_session PROPERTIES TIMEOUT 60)
    # A device format change overlapping a seek; WAMKit's host replays the
    # same notification through its device-recovery seam.
    add_test(NAME wamkit_device_recovery
      COMMAND wam_native_audio_session_test --device-recovery)
    set_tests_properties(wamkit_device_recovery PROPERTIES TIMEOUT 60)

    # New Opus behaviour lives alongside the frozen converter contract
    # rather than inside it.
    add_executable(wam_native_audio_converter_opus_test
      native_audio_converter_opus_test.mm)
    target_link_libraries(wam_native_audio_converter_opus_test PRIVATE
      wam_macos_native_backend)
    add_test(NAME macos_native_audio_converter_opus
      COMMAND wam_native_audio_converter_opus_test)
    set_tests_properties(macos_native_audio_converter_opus PROPERTIES
      TIMEOUT 20)

    add_executable(wam_native_audio_channel_map_test
      native_audio_channel_map_test.mm
      ${PROJECT_SOURCE_DIR}/src/platform/macos/native_audio_channel_map.hpp)
    target_include_directories(wam_native_audio_channel_map_test
      PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(wam_native_audio_channel_map_test PRIVATE
      wam_native_core
      "${WAM_COREFOUNDATION_FRAMEWORK}"
      "${WAM_FOUNDATION_FRAMEWORK}"
      "${WAM_AUDIOTOOLBOX_FRAMEWORK}"
      "${WAM_COREAUDIO_FRAMEWORK}")
    add_test(NAME macos_native_audio_channel_map
      COMMAND wam_native_audio_channel_map_test)
    set_tests_properties(macos_native_audio_channel_map PROPERTIES
      TIMEOUT 20)

    add_executable(wam_native_audio_stretch_stage_test
      native_audio_stretch_stage_test.mm)
    target_link_libraries(wam_native_audio_stretch_stage_test PRIVATE
      wam_macos_native_backend)
    add_test(NAME macos_native_audio_stretch_stage
      COMMAND wam_native_audio_stretch_stage_test)
    set_tests_properties(macos_native_audio_stretch_stage PROPERTIES
      TIMEOUT 60)

    add_executable(wam_native_audio_output_converter_test
      native_audio_output_converter_test.mm
      ${PROJECT_SOURCE_DIR}/src/platform/macos/native_audio_sample_rates.hpp)
    target_include_directories(wam_native_audio_output_converter_test
      PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(wam_native_audio_output_converter_test PRIVATE
      wam_native_core
      "${WAM_FOUNDATION_FRAMEWORK}"
      "${WAM_AUDIOTOOLBOX_FRAMEWORK}"
      "${WAM_COREAUDIO_FRAMEWORK}")
    add_test(NAME macos_native_audio_output_converter
      COMMAND wam_native_audio_output_converter_test)
    set_tests_properties(macos_native_audio_output_converter PROPERTIES
      TIMEOUT 120)

    add_executable(wam_native_audio_output_test native_audio_output_test.mm)
    target_link_libraries(wam_native_audio_output_test PRIVATE
      wam_macos_native_backend_test_seams)
    add_test(NAME macos_native_audio_output
      COMMAND wam_native_audio_output_test)
    set_tests_properties(macos_native_audio_output PROPERTIES TIMEOUT 30)

    add_executable(wam_native_surface_budget_test native_surface_budget_test.mm)
    target_link_libraries(wam_native_surface_budget_test PRIVATE
      wam_macos_native_video_core_test_seams)
    add_test(NAME macos_native_surface_budget
      COMMAND wam_native_surface_budget_test)
    set_tests_properties(macos_native_surface_budget PROPERTIES TIMEOUT 20)

    # The multi-window resource envelope: one cap, every derived bound.
    # Deliberately a separate target from the budget suite above so the
    # derived constants are checked from a translation unit that does not
    # derive them.
    add_executable(wam_native_concurrency_limits_test
      native_concurrency_limits_test.cpp
      ${PROJECT_SOURCE_DIR}/src/platform/macos/native_concurrency_limits.hpp
      ${PROJECT_SOURCE_DIR}/src/platform/macos/native_surface_budget.hpp)
    target_include_directories(wam_native_concurrency_limits_test
      PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(wam_native_concurrency_limits_test PRIVATE
      "${WAM_COREVIDEO_FRAMEWORK}")
    add_test(NAME macos_native_concurrency_limits
      COMMAND wam_native_concurrency_limits_test)
    set_tests_properties(macos_native_concurrency_limits
      PROPERTIES TIMEOUT 20)

    # The libvpx VP8 decode stage: bounded pool, I420 -> NV12 conversion,
    # stage lifecycle, and the once-per-open lane selection. Fixture-free --
    # the decode arm encodes its own VP8 stream with libvpx.
    if(WAM_ENABLE_SOFTWARE_VP8)
      add_executable(wam_software_vp8_test software_vp8_test.mm)
      target_link_libraries(wam_software_vp8_test PRIVATE
        wam_macos_native_video_core)
      target_compile_options(wam_software_vp8_test PRIVATE
        "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>"
        -Wall -Wextra -Wpedantic)
      set_target_properties(wam_software_vp8_test PROPERTIES
        LINKER_LANGUAGE OBJCXX)
      add_test(NAME macos_software_vp8 COMMAND wam_software_vp8_test)
      set_tests_properties(macos_software_vp8 PROPERTIES TIMEOUT 60)
    endif()

    add_executable(wam_native_video_consumer_test native_video_consumer_test.mm)
    target_link_libraries(wam_native_video_consumer_test PRIVATE wam_macos_native_backend_test_seams)
    add_test(NAME macos_native_video_consumer
      COMMAND wam_native_video_consumer_test)
    set_tests_properties(macos_native_video_consumer PROPERTIES TIMEOUT 30)

    # Layer-presentation contract gate. The presenter is headless by
    # construction -- createTracked(nullptr, ...) builds its own detached
    # AVSampleBufferDisplayLayer, which accepts and acknowledges enqueues
    # without ever joining a view hierarchy -- so it runs beside the other
    # fixture-free native gates rather than in the Qt window block.
    add_executable(wam_native_layer_video_output_test
      native_layer_video_output_test.mm)
    target_link_libraries(wam_native_layer_video_output_test PRIVATE
      wam_macos_native_layer_test_seams
      "${WAM_METAL_FRAMEWORK}")
    add_test(NAME macos_native_layer_video_output
      COMMAND wam_native_layer_video_output_test)
    # Again with the calls macOS 13 has.
    add_test(NAME macos_native_layer_video_output_macos13
      COMMAND wam_native_layer_video_output_test --macos13)
    # The pixels the layer shows, on both call paths (label gpu).
    add_test(NAME macos_native_layer_picture
      COMMAND wam_native_layer_video_output_test --picture)
    add_test(NAME macos_native_layer_picture_macos13
      COMMAND wam_native_layer_video_output_test --picture --macos13)
    set_tests_properties(macos_native_layer_video_output
      macos_native_layer_video_output_macos13 macos_native_layer_picture
      macos_native_layer_picture_macos13 PROPERTIES TIMEOUT 30)

    # The arbiter has no test-only class layout. Exercise the single
    # production implementation through the backend archive instead of
    # compiling a second copy into this executable.
    add_executable(wam_native_tracked_video_arbiter_test
      native_tracked_video_arbiter_test.mm)
    target_include_directories(
      wam_native_tracked_video_arbiter_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(wam_native_tracked_video_arbiter_test PRIVATE
      wam_macos_native_backend)
    add_test(NAME macos_native_tracked_video_arbiter
      COMMAND wam_native_tracked_video_arbiter_test)
    set_tests_properties(macos_native_tracked_video_arbiter PROPERTIES
      TIMEOUT 20)

    # The Matroska preview source's own contract.
    add_executable(wam_matroska_preview_source_test matroska_preview_source_test.mm)
    target_link_libraries(wam_matroska_preview_source_test PRIVATE wam_macos_native_backend)
    add_test(NAME macos_matroska_preview_source
      COMMAND wam_matroska_preview_source_test)
    set_tests_properties(macos_matroska_preview_source PROPERTIES
      TIMEOUT 20)

    # The two custom-container media sources and the MPEG-TS preview source,
    # driven over their neutral public surface against containers muxed at
    # test time.

    add_executable(wam_matroska_media_source_test matroska_media_source_test.mm)
    target_link_libraries(wam_matroska_media_source_test PRIVATE wam_macos_native_backend)
    add_test(NAME macos_matroska_media_source
      COMMAND wam_matroska_media_source_test "${WAM_TEST_FFMPEG}")
    set_tests_properties(macos_matroska_media_source PROPERTIES
      TIMEOUT 120
      SKIP_RETURN_CODE 77)

    # Bug properties over the backend's pure helpers (docs/bug-properties.md).
    add_executable(wam_bug_properties_platform_test
      bug_properties_platform_test.cpp)
    target_link_libraries(wam_bug_properties_platform_test PRIVATE
      wam_macos_native_backend)
    add_test(NAME bug_properties_platform
      COMMAND wam_bug_properties_platform_test)
    add_executable(wam_bug_properties_converter_test
      bug_properties_converter_test.mm)
    target_link_libraries(wam_bug_properties_converter_test PRIVATE
      wam_macos_native_backend_test_seams)
    add_test(NAME bug_properties_converter
      COMMAND wam_bug_properties_converter_test)
    # The shared custom-source core, driven through both instantiations over
    # files generated by the Matroska and MPEG-TS test muxers.
    add_executable(wam_bug_properties_source_core_test
      bug_properties_source_core_test.mm
      bug_properties_source_core_matroska.cpp
      bug_properties_source_core_mpegts.cpp)
    target_include_directories(wam_bug_properties_source_core_test PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(wam_bug_properties_source_core_test PRIVATE
      wam_macos_native_backend)
    add_test(NAME bug_properties_source_core
      COMMAND wam_bug_properties_source_core_test)
    set_tests_properties(bug_properties_source_core PROPERTIES TIMEOUT 60)

    # Bug properties over the session's stateful pieces, driven through the
    # fakes lifted into tests/support/ (ObjC++, test-seams backend).
    add_executable(wam_bug_properties_session_test
      bug_properties_session_test.mm bug_properties_session_audio_test.mm)
    target_link_libraries(wam_bug_properties_session_test PRIVATE
      wam_macos_native_backend_test_seams)
    add_test(NAME bug_properties_session
      COMMAND wam_bug_properties_session_test)
    set_tests_properties(bug_properties_session PROPERTIES TIMEOUT 600)
    # Owner bug properties: the owner rig (tests/support/owner_rig.hpp) over
    # the session rig's fake graph, and WAMKit's Engine compiled from
    # src/wamkit/wamkit.mm by the second source.
    add_executable(wam_bug_properties_owner_test
      bug_properties_owner_test.mm bug_properties_owner_wamkit_test.mm)
    target_include_directories(wam_bug_properties_owner_test PRIVATE
      ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/src/wamkit/include)
    target_link_libraries(wam_bug_properties_owner_test PRIVATE
      wam_macos_native_session_system_test_seams
      wam_macos_native_layer_test_seams)
    add_test(NAME bug_properties_owner COMMAND wam_bug_properties_owner_test)
    set_tests_properties(bug_properties_owner PROPERTIES TIMEOUT 60)

    add_executable(wam_mpegts_media_source_test mpegts_media_source_test.mm)
    target_link_libraries(wam_mpegts_media_source_test PRIVATE wam_macos_native_backend)
    add_test(NAME macos_mpegts_media_source
      COMMAND wam_mpegts_media_source_test "${WAM_MPEGTS_FIXTURE_DIR}")
    set_tests_properties(macos_mpegts_media_source PROPERTIES
      TIMEOUT 120
      FIXTURES_REQUIRED mpegts_corpus)

    add_executable(wam_mpegts_preview_source_test mpegts_preview_source_test.mm)
    target_link_libraries(wam_mpegts_preview_source_test PRIVATE wam_macos_native_backend)
    add_test(NAME macos_mpegts_preview_source
      COMMAND wam_mpegts_preview_source_test "${WAM_TEST_FFMPEG}")
    set_tests_properties(macos_mpegts_preview_source PROPERTIES
      TIMEOUT 120
      SKIP_RETURN_CODE 77)

    # The Traits seam of the shared custom-source core.
    add_executable(wam_native_custom_source_traits_test native_custom_source_traits_test.mm)
    target_link_libraries(wam_native_custom_source_traits_test PRIVATE wam_macos_native_backend)
    add_test(NAME macos_native_custom_source_traits
      COMMAND wam_native_custom_source_traits_test)
    set_tests_properties(macos_native_custom_source_traits PROPERTIES
      TIMEOUT 30)

    add_executable(wam_native_preview_frame_lane_test native_preview_frame_lane_test.mm)
    target_link_libraries(wam_native_preview_frame_lane_test PRIVATE wam_macos_native_backend_test_seams)
    add_test(NAME macos_native_preview_frame_lane
      COMMAND wam_native_preview_frame_lane_test)
    set_tests_properties(macos_native_preview_frame_lane PROPERTIES
      TIMEOUT 30)

    add_executable(wam_native_media_session_test native_media_session_test.mm)
    target_link_libraries(wam_native_media_session_test PRIVATE wam_macos_native_backend_test_seams)
    add_test(NAME macos_native_media_session
      COMMAND wam_native_media_session_test)
    add_test(NAME macos_mpegts_session_fallback
      COMMAND wam_native_media_session_test --mpegts-integration)
    set_tests_properties(macos_mpegts_session_fallback PROPERTIES
      FIXTURES_REQUIRED mpegts_corpus
      ENVIRONMENT "WAM_MPEGTS_FIXTURES=${WAM_MPEGTS_FIXTURE_DIR}")
    set_tests_properties(macos_native_media_session PROPERTIES TIMEOUT 30)

    # Pure route/retirement contract gate. It intentionally links the one
    # production backend archive for exact-position preflight instead of
    # compiling a second NativeMediaSession or NativePlaybackOwner.
    add_executable(wam_native_playback_owner_contract_test
      native_playback_owner_contract_test.cpp)
    target_include_directories(
      wam_native_playback_owner_contract_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(wam_native_playback_owner_contract_test PRIVATE
      wam_macos_native_backend)
    add_test(NAME macos_native_playback_owner_contract
      COMMAND wam_native_playback_owner_contract_test)
    set_tests_properties(macos_native_playback_owner_contract PROPERTIES
      TIMEOUT 10)

    add_executable(wam_native_open_preflight_test native_open_preflight_test.mm)
    target_include_directories(wam_native_open_preflight_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(wam_native_open_preflight_test PRIVATE
      wam_macos_native_session_system
      Qt6::Core)
    add_test(NAME macos_native_open_preflight
      COMMAND wam_native_open_preflight_test)
    set_tests_properties(macos_native_open_preflight PROPERTIES TIMEOUT 10)

    add_executable(wam_native_benchmark_telemetry_test
      native_benchmark_telemetry_test.cpp
      ${PROJECT_SOURCE_DIR}/src/qt/native_benchmark_telemetry.hpp
      ${PROJECT_SOURCE_DIR}/src/qt/native_benchmark_telemetry.cpp)
    target_include_directories(
      wam_native_benchmark_telemetry_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_compile_features(
      wam_native_benchmark_telemetry_test PRIVATE cxx_std_20)
    target_compile_options(
      wam_native_benchmark_telemetry_test PRIVATE
      -Wall -Wextra -Wpedantic)
    # The test compiles the telemetry source itself (it is not in a library),
    # so it arms the seam macro for its own copy.
    target_compile_definitions(wam_native_benchmark_telemetry_test PRIVATE
      WAM_NATIVE_TEST_SEAMS=1
      $<$<BOOL:${WAM_NATIVE_BENCHMARK_TELEMETRY}>:WAM_NATIVE_BENCHMARK_TELEMETRY=1>)
    add_test(NAME macos_native_benchmark_telemetry
      COMMAND wam_native_benchmark_telemetry_test)
    set_tests_properties(macos_native_benchmark_telemetry PROPERTIES
      TIMEOUT 10)

    foreach(WAM_HEADLESS_NATIVE_TEST_TARGET IN ITEMS
        wam_avfoundation_media_source_test
        wam_avfoundation_preview_source_test
        wam_matroska_preview_source_test
        wam_matroska_media_source_test
        wam_mpegts_media_source_test
        wam_mpegts_preview_source_test
        wam_native_custom_source_traits_test
        wam_native_audio_converter_test
        wam_native_audio_output_test
        wam_native_audio_session_test
        wam_native_audio_output_converter_test
        wam_native_audio_stretch_stage_test
        wam_native_surface_budget_test
        wam_native_video_consumer_test
        wam_native_layer_video_output_test
        wam_native_tracked_video_arbiter_test
        wam_native_preview_frame_lane_test
        wam_native_media_session_test
        wam_bug_properties_session_test
        wam_bug_properties_owner_test
        wam_native_playback_owner_contract_test
        wam_native_open_preflight_test)
      target_compile_features(${WAM_HEADLESS_NATIVE_TEST_TARGET} PRIVATE
        cxx_std_20)
      target_compile_options(${WAM_HEADLESS_NATIVE_TEST_TARGET} PRIVATE
        "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>"
        -Wall -Wextra -Wpedantic)
      set_target_properties(${WAM_HEADLESS_NATIVE_TEST_TARGET} PROPERTIES
        LINKER_LANGUAGE OBJCXX)
    endforeach()

    add_executable(wam_native_video_test
      native_video_presenter_test.mm
      ${WAM_MACOS_NATIVE_VIDEO_METAL_MAPPER_SOURCES})
    target_link_libraries(wam_native_video_test PRIVATE
      wam_macos_native_video_core_test_seams
      "${WAM_APPKIT_FRAMEWORK}"
      "${WAM_METAL_FRAMEWORK}"
      "${WAM_QUARTZCORE_FRAMEWORK}")
    target_compile_options(wam_native_video_test PRIVATE
      "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>"
      -Wall -Wextra -Wpedantic)
    set_target_properties(wam_native_video_test PROPERTIES
      LINKER_LANGUAGE OBJCXX)
    add_test(NAME macos_native_video COMMAND wam_native_video_test)
    set_tests_properties(macos_native_video PROPERTIES SKIP_RETURN_CODE 77)

    # The backend twin carries the video core twin plus core_media_carriage,
    # which builds the test's sample buffers.
    add_executable(wam_video_toolbox_decoder_test
      video_toolbox_decoder_test.mm
      ${WAM_MACOS_NATIVE_VIDEO_METAL_MAPPER_SOURCES})
    target_link_libraries(wam_video_toolbox_decoder_test PRIVATE
      wam_macos_native_backend_test_seams
      "${WAM_METAL_FRAMEWORK}"
      "${WAM_AVFOUNDATION_FRAMEWORK}")
    target_compile_options(wam_video_toolbox_decoder_test PRIVATE
      "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>"
      -Wall -Wextra -Wpedantic)
    set_target_properties(wam_video_toolbox_decoder_test PROPERTIES
      LINKER_LANGUAGE OBJCXX)
    add_test(NAME macos_video_toolbox_decoder_limits
      COMMAND wam_video_toolbox_decoder_test --limits-only)
    set_tests_properties(macos_video_toolbox_decoder_limits PROPERTIES
      TIMEOUT 10)
    add_test(NAME macos_video_toolbox_decoder_seek
      COMMAND wam_video_toolbox_decoder_test --seek "${seek_fixture}"
        "${seek_pixels}/h264-open.mp4")
    set_tests_properties(macos_avfoundation_seek macos_video_toolbox_decoder_seek
      PROPERTIES FIXTURES_REQUIRED "seek_reordered;seek_pixels;avfoundation_offset_audio" TIMEOUT 60)
    set(WAM_RESOLVED_NATIVE_VIDEO_TEST_FIXTURE
      "${WAM_NATIVE_VIDEO_TEST_FIXTURE}")
    set(WAM_RESOLVED_NATIVE_VIDEO_10BIT_TEST_FIXTURE
      "${WAM_NATIVE_VIDEO_10BIT_TEST_FIXTURE}")
    if(NOT WAM_RESOLVED_NATIVE_VIDEO_TEST_FIXTURE AND
        EXISTS "${PROJECT_SOURCE_DIR}/test-media/sample-h264.mp4")
      set(WAM_RESOLVED_NATIVE_VIDEO_TEST_FIXTURE
        "${PROJECT_SOURCE_DIR}/test-media/sample-h264.mp4")
    endif()

    if(WAM_REQUIRE_NATIVE_VIDEO_TEST_HARDWARE)
      if(NOT WAM_RESOLVED_NATIVE_VIDEO_TEST_FIXTURE OR
          NOT EXISTS "${WAM_RESOLVED_NATIVE_VIDEO_TEST_FIXTURE}")
        message(FATAL_ERROR
          "WAM_REQUIRE_NATIVE_VIDEO_TEST_HARDWARE requires an existing "
          "H.264 fixture")
      endif()
      if(NOT WAM_RESOLVED_NATIVE_VIDEO_10BIT_TEST_FIXTURE OR
          NOT EXISTS "${WAM_RESOLVED_NATIVE_VIDEO_10BIT_TEST_FIXTURE}")
        message(FATAL_ERROR
          "WAM_REQUIRE_NATIVE_VIDEO_TEST_HARDWARE requires an existing "
          "Main 10 HEVC fixture")
      endif()
    endif()

    set(WAM_NATIVE_HEADLESS_PERFORMANCE_FIXTURE
      "${PROJECT_SOURCE_DIR}/test-media/sample-h264.mp4")
    # Always compile the production-layout regression, including in clean
    # checkouts without media. Only its real-file execution needs the known
    # H.264/AAC fixture. Verdicts use identity, reuse, and bounded-ownership
    # facts; optional timings remain report-only.
    add_executable(wam_native_headless_performance_test
      native_headless_performance_test.mm)
    target_include_directories(
      wam_native_headless_performance_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_compile_features(
      wam_native_headless_performance_test PRIVATE cxx_std_20)
    target_compile_options(
      wam_native_headless_performance_test PRIVATE
      "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>"
      -Wall -Wextra -Wpedantic)
    target_link_libraries(wam_native_headless_performance_test PRIVATE
      wam_macos_native_backend)
    set_target_properties(
      wam_native_headless_performance_test PROPERTIES
      LINKER_LANGUAGE OBJCXX)
    if(EXISTS "${WAM_NATIVE_HEADLESS_PERFORMANCE_FIXTURE}")
      add_test(NAME macos_native_headless_performance
        COMMAND wam_native_headless_performance_test
          "${WAM_NATIVE_HEADLESS_PERFORMANCE_FIXTURE}")
      set_tests_properties(macos_native_headless_performance PROPERTIES
        TIMEOUT 30)
    endif()

    if(WAM_RESOLVED_NATIVE_VIDEO_TEST_FIXTURE AND
        EXISTS "${WAM_RESOLVED_NATIVE_VIDEO_TEST_FIXTURE}")
      set(WAM_VIDEO_TOOLBOX_DECODER_TEST_ARGUMENTS
        "${WAM_RESOLVED_NATIVE_VIDEO_TEST_FIXTURE}")
      if(WAM_RESOLVED_NATIVE_VIDEO_10BIT_TEST_FIXTURE AND
          EXISTS "${WAM_RESOLVED_NATIVE_VIDEO_10BIT_TEST_FIXTURE}")
        list(APPEND WAM_VIDEO_TOOLBOX_DECODER_TEST_ARGUMENTS
          "${WAM_RESOLVED_NATIVE_VIDEO_10BIT_TEST_FIXTURE}")
      else()
        message(WARNING
          "Native VideoToolbox decoder test will run without real P010 "
          "decode coverage; set WAM_NATIVE_VIDEO_10BIT_TEST_FIXTURE to "
          "enable it")
      endif()
      if(WAM_REQUIRE_NATIVE_VIDEO_TEST_HARDWARE)
        list(APPEND WAM_VIDEO_TOOLBOX_DECODER_TEST_ARGUMENTS
          "--require-hardware")
      endif()
      add_test(NAME macos_video_toolbox_decoder
        COMMAND wam_video_toolbox_decoder_test
          ${WAM_VIDEO_TOOLBOX_DECODER_TEST_ARGUMENTS})
      set_tests_properties(macos_video_toolbox_decoder PROPERTIES
        TIMEOUT 30)
    else()
      message(WARNING
        "Fixture-backed native video tests were not registered; set "
        "WAM_NATIVE_VIDEO_TEST_FIXTURE to enable them")
    endif()
  endif()
endif()

add_executable(wam_software_audio_packet_test software_audio_packet_test.cpp)
target_include_directories(wam_software_audio_packet_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME software_audio_packet COMMAND wam_software_audio_packet_test)

add_executable(wam_software_color_qualification_test software_color_qualification_test.cpp)
target_include_directories(wam_software_color_qualification_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME software_color_qualification COMMAND wam_software_color_qualification_test)

add_executable(wam_native_late_frame_trace_test native_late_frame_trace_test.cpp)
target_include_directories(wam_native_late_frame_trace_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
add_test(NAME native_late_frame_trace COMMAND wam_native_late_frame_trace_test)
if(WAM_NATIVE_BENCHMARK_TELEMETRY)
  target_compile_definitions(wam_native_late_frame_trace_test PRIVATE
    WAM_NATIVE_BENCHMARK_TELEMETRY=1)
endif()
if(WAM_NATIVE_BENCHMARK_TELEMETRY AND TARGET wam_native_video_consumer_test)
  set_tests_properties(macos_native_video_consumer PROPERTIES
    ENVIRONMENT "WAM_NATIVE_BENCHMARK_TELEMETRY=1")
endif()

add_executable(wam_mpv_frame_counters_test mpv_frame_counters_test.cpp)
target_include_directories(wam_mpv_frame_counters_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(wam_mpv_frame_counters_test PRIVATE wam_mpv_headers)
add_test(NAME mpv_frame_counters COMMAND wam_mpv_frame_counters_test)

# Qt Quick Tests load the real components from qml/. Search only the Qt this
# build links: another qmltestrunner on PATH may be a different Qt major.
find_program(WAM_QMLTESTRUNNER qmltestrunner
  HINTS "${QT6_INSTALL_PREFIX}/${QT6_INSTALL_BINS}" NO_DEFAULT_PATH)
if(WAM_QMLTESTRUNNER)
  foreach(qml_case IN ITEMS scrubber title_reveal_caret bug_properties_scrubber floating_controls panel_keys)
    add_test(NAME qml_${qml_case} COMMAND "${WAM_QMLTESTRUNNER}"
      -input "${PROJECT_SOURCE_DIR}/tests/tst_${qml_case}.qml")
    # Basic is the style main.cpp pins.
    set_tests_properties(qml_${qml_case} PROPERTIES TIMEOUT 60
      ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_CONTROLS_STYLE=Basic")
  endforeach()
endif()

# The benchmark and ASR bake-off harnesses' own unit tests (fake tools, no
# media, no app launch).
if(APPLE)
  foreach(suite IN ITEMS benchmarks/test_validate_corpus
      benchmarks/macos/test_collect benchmarks/macos/test_report_matrix
      benchmarks/macos/test_run_matrix benchmarks/macos/test_run_suite
      benchmarks/macos/test_summarize tools/asr-bench/test_bench)
    get_filename_component(suite_dir "${suite}" DIRECTORY)
    get_filename_component(suite_module "${suite}" NAME)
    string(REGEX REPLACE "[/-]" "_" suite_name "${suite_dir}_${suite_module}")
    add_test(NAME ${suite_name}
      COMMAND "${Python3_EXECUTABLE}" -B -m unittest ${suite_module}
      WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/${suite_dir}")
    set_tests_properties(${suite_name} PROPERTIES TIMEOUT 120)
  endforeach()
endif()

if(APPLE)
  # The fallback loader's bundle checks -- path, permissions, post-load vnode
  # identity, API version, missing symbols, and a preloaded image with the same
  # install name -- against five fake libmpv builds, each named exactly as the
  # bundled fallback.
  set(wam_fake_mpv_paths "")
  foreach(variant_and_definition IN ITEMS
      valid:WAM_FAKE_MPV_NEWER_MINOR
      missing:WAM_FAKE_MPV_OMIT_WAIT_EVENT
      wrong-major:WAM_FAKE_MPV_WRONG_MAJOR
      old-minor:WAM_FAKE_MPV_OLD_MINOR
      collision:WAM_FAKE_MPV_COLLISION)
    string(REPLACE ":" ";" variant_and_definition "${variant_and_definition}")
    list(POP_FRONT variant_and_definition variant)
    set(fake wam_fake_mpv_${variant})
    add_library(${fake} SHARED fakes/mpv_runtime/fake_mpv.cpp)
    target_compile_definitions(${fake} PRIVATE ${variant_and_definition}=1)
    target_link_libraries(${fake} PRIVATE wam_mpv_headers)
    set_target_properties(${fake} PROPERTIES
      PREFIX "" SUFFIX "" OUTPUT_NAME ${WAM_MPV_FALLBACK_DYLIB} AUTOMOC OFF
      LIBRARY_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/fake-mpv/${variant}"
      CXX_VISIBILITY_PRESET hidden
      INSTALL_NAME_DIR "@rpath" BUILD_WITH_INSTALL_NAME_DIR ON)
    list(APPEND wam_fake_mpv_paths "$<TARGET_FILE:${fake}>")
  endforeach()
  add_executable(wam_mpv_runtime_test mpv_runtime_test.cpp)
  target_link_libraries(wam_mpv_runtime_test PRIVATE wam_mpv_runtime_test_seams wam_pins)
  add_test(NAME mpv_runtime COMMAND wam_mpv_runtime_test ${wam_fake_mpv_paths})
  set_tests_properties(mpv_runtime PROPERTIES TIMEOUT 60)
  # The macOS runtime resolves libmpv only at run time: neither it nor this
  # test may import an mpv symbol.
  add_test(NAME mpv_runtime_no_libmpv_import COMMAND /bin/sh -c
    "symbols=$(/usr/bin/nm -u \"$0\") && ! printf '%s\\n' \"$symbols\" | grep -qE '(^|[[:space:]])_mpv_'"
    "$<TARGET_FILE:wam_mpv_runtime_test>")
else()
  # Non-Apple builds link libmpv directly through the linked runtime factory.
  add_executable(wam_mpv_runtime_linked_test mpv_runtime_linked_test.cpp)
  target_link_libraries(wam_mpv_runtime_linked_test PRIVATE wam_mpv_runtime)
  add_test(NAME mpv_runtime_linked COMMAND wam_mpv_runtime_linked_test)
endif()

if(APPLE AND (WAM_ENABLE_AVCODEC_STAGE OR WAM_ENABLE_AVFORMAT_STAGE))
  add_executable(wam_ffmpeg_coexistence_test ffmpeg_coexistence_test.cpp)
  target_link_libraries(wam_ffmpeg_coexistence_test PRIVATE
    wam_avcodec_worker_test_seams wam_mpv_runtime_test_seams)
  add_test(NAME ffmpeg_coexistence COMMAND wam_ffmpeg_coexistence_test "$<TARGET_FILE:wam_fake_mpv_valid>")

  # Our WMA v2 decoder against FFmpeg's on ffmpeg-encoded files.
  add_executable(wam_wma2_decoder_test wma2_decoder_test.cpp)
  target_include_directories(wam_wma2_decoder_test PRIVATE "${WAM_FFMPEG_LGPL_ROOT}/include")
  target_link_libraries(wam_wma2_decoder_test PRIVATE wam_wmcodecs
    "${WAM_FFMPEG_LGPL_ROOT}/lib/libavformat-wamnative.dylib"
    "${WAM_FFMPEG_LGPL_ROOT}/lib/libavcodec-wamnative.dylib"
    "${WAM_FFMPEG_LGPL_ROOT}/lib/libavutil-wamnative.dylib")
  set_target_properties(wam_wma2_decoder_test PROPERTIES BUILD_RPATH "${WAM_FFMPEG_LGPL_ROOT}/lib")
  file(MAKE_DIRECTORY "${PROJECT_BINARY_DIR}/wma2-fixtures")
  add_test(NAME wma2_decoder COMMAND wam_wma2_decoder_test
    --ffmpeg "${WAM_TEST_FFMPEG}" --scratch "${PROJECT_BINARY_DIR}/wma2-fixtures")
  add_test(NAME wma2_decoder_differential COMMAND wam_wma2_decoder_test --fuzz 100)
  set_tests_properties(wma2_decoder wma2_decoder_differential PROPERTIES TIMEOUT 120)
endif()

if(APPLE)
  add_executable(wam_native_late_frame_json_test
    native_late_frame_json_test.cpp ${PROJECT_SOURCE_DIR}/src/qt/native_playback_metrics.cpp)
  target_include_directories(wam_native_late_frame_json_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_definitions(wam_native_late_frame_json_test PRIVATE WAM_NATIVE_BENCHMARK_TELEMETRY=1)
  add_test(NAME native_late_frame_json
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/native_late_frame_json_test.py"
      "$<TARGET_FILE:wam_native_late_frame_json_test>")
endif()

if(APPLE AND WAM_ENABLE_MACOS_NATIVE_VIDEO)
  add_executable(wam_native_phase2g_video_test native_phase2g_video_test.mm)
  target_link_libraries(wam_native_phase2g_video_test PRIVATE wam_macos_native_backend)
  target_compile_options(wam_native_phase2g_video_test PRIVATE -fobjc-arc -Wno-deprecated-declarations)
  foreach(case IN ITEMS 444-601 444-709 hlg-h264-ambient)
    add_test(NAME native_phase2g_${case} COMMAND wam_native_phase2g_video_test
      "${PROJECT_SOURCE_DIR}/tests/fixtures/native-phase2g/${case}.mp4")
  endforeach()
endif()

if(APPLE AND WAM_ENABLE_MACOS_NATIVE_VIDEO)
  add_executable(wam_native_process_registry_exit_test native_process_registry_exit_test.mm)
  target_link_libraries(wam_native_process_registry_exit_test PRIVATE wam_macos_native_backend)
  target_compile_options(wam_native_process_registry_exit_test PRIVATE -fobjc-arc)
  foreach(registry IN ITEMS audio video)
    add_test(NAME native_process_registry_${registry}_exit COMMAND wam_native_process_registry_exit_test ${registry})
  endforeach()
endif()

if(APPLE AND WAM_ENABLE_MACOS_NATIVE_VIDEO)
  add_executable(wam_native_rational_display_test native_rational_display_test.mm)
  target_compile_options(wam_native_rational_display_test PRIVATE -fobjc-arc -UNDEBUG)
  target_link_libraries(wam_native_rational_display_test PRIVATE wam_macos_native_layer wam_native_core)
  add_test(NAME native_rational_display COMMAND wam_native_rational_display_test)
endif()

if(APPLE AND WAM_ENABLE_MACOS_NATIVE_VIDEO AND WAM_NATIVE_BENCHMARK_TELEMETRY)
# Quiet UI regressions use only generated, silent media and the in-process
# window seam; run serially so probes do not compete for native admission.
  foreach(ui_case refusal midfail damaged cutoff soundgap pending multiopen resume failed rapid skip replay volume mute subtitles transport rate truncated menu metrics gapseek badscript hdr fill chrome interfacecost mpvpace fonts idle playlisttitle chapters gototime abloop loops atend atendlengths pastsound cutfilm subdelay replace_resume replace_audio m2ts_audio same_source_subdrop external_subtitle_memory late_cc_memory subdrop openseek playseek jobclose jobquit jobcrash translate panelsubtitles)
    add_test(NAME ui_${ui_case}
      COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/ui_regression_test.py"
        --app "$<TARGET_FILE:wam>" --ffmpeg "${WAM_TEST_FFMPEG}" --case "${ui_case}"
        --output "${PROJECT_BINARY_DIR}/ui-evidence/${ui_case}")
    # The harness bounds every launch (and samples a hung one), so a hang
    # fails there with evidence well before this backstop.
    set_tests_properties(ui_${ui_case} PROPERTIES TIMEOUT 240 RUN_SERIAL TRUE LABELS gui)
  endforeach()
endif()

# Play queue: folder auto-advance across routes, repeat, next/previous/Up Next
# and multi-file drops (src/qt/play_queue_controller.hpp).
if(APPLE AND WAM_ENABLE_MACOS_NATIVE_VIDEO AND WAM_NATIVE_BENCHMARK_TELEMETRY)
  foreach(ui_case queue repeat queuenav queuefinder queuefolderreplace queuerecalltoggle nowplaying nowplayingfailed float recent queuepanel queueremember queuequit subappearance rotate rotationmemory bitmaptransform pinch stagekeys quickedit)
    add_test(NAME ui_${ui_case}
      COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/ui_regression_test.py"
        --app "$<TARGET_FILE:wam>" --ffmpeg "${WAM_TEST_FFMPEG}" --case "${ui_case}"
        --output "${PROJECT_BINARY_DIR}/ui-evidence/${ui_case}")
    set_tests_properties(ui_${ui_case} PROPERTIES TIMEOUT 240 RUN_SERIAL TRUE LABELS gui)
  endforeach()
endif()

# Save/Copy Screenshot and Media Info on both routes (src/qt/screenshot.hpp,
# src/qt/media_info.hpp).
if(APPLE AND WAM_ENABLE_MACOS_NATIVE_VIDEO AND WAM_NATIVE_BENCHMARK_TELEMETRY)
  foreach(ui_case screenshot mediainfo shotformats macos13 subdropmulti)
    add_test(NAME ui_${ui_case}
      COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/ui_regression_test.py"
        --app "$<TARGET_FILE:wam>" --ffmpeg "${WAM_TEST_FFMPEG}" --case "${ui_case}"
        --output "${PROJECT_BINARY_DIR}/ui-evidence/${ui_case}")
    set_tests_properties(ui_${ui_case} PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE LABELS gui)
  endforeach()
endif()

# The Audio menu on both routes: track switching (a native re-open with a
# track preference), per-file memory, audio delay and the output device.
if(APPLE AND WAM_ENABLE_MACOS_NATIVE_VIDEO AND WAM_NATIVE_BENCHMARK_TELEMETRY)
  foreach(ui_case audiotracks righttrack trackmatrix filememory audiodelay outputdevice)
    add_test(NAME ui_${ui_case}
      COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/ui_regression_test.py"
        --app "$<TARGET_FILE:wam>" --ffmpeg "${WAM_TEST_FFMPEG}" --case "${ui_case}"
        --output "${PROJECT_BINARY_DIR}/ui-evidence/${ui_case}")
    set_tests_properties(ui_${ui_case} PROPERTIES TIMEOUT 400 RUN_SERIAL TRUE LABELS gui)
  endforeach()
endif()

if(APPLE AND WAM_ENABLE_MACOS_NATIVE_VIDEO AND WAM_NATIVE_BENCHMARK_TELEMETRY)
  # The accessibility tree through Qt's own QAccessible interfaces (no
  # Accessibility grant needed), and chrome contrast on the window's captured
  # scene over white and black pictures. docs/ACCESSIBILITY.md.
  foreach(a11y_case tree contrast captions windows narrow error speech transcript panels)
    add_test(NAME accessibility_${a11y_case}
      COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/accessibility_test.py"
        --app "$<TARGET_FILE:wam>" --ffmpeg "${WAM_TEST_FFMPEG}" --case "${a11y_case}"
        --output "${PROJECT_BINARY_DIR}/ui-evidence/accessibility_${a11y_case}")
    set_tests_properties(accessibility_${a11y_case} PROPERTIES TIMEOUT 240 RUN_SERIAL TRUE LABELS gui)
  endforeach()
endif()

if(APPLE AND WAM_ENABLE_MACOS_NATIVE_VIDEO AND WAM_NATIVE_BENCHMARK_TELEMETRY)
  add_test(NAME macos_video_service_lifetime
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/video_service_lifetime_test.py"
      "$<TARGET_BUNDLE_DIR:wam>" --ffmpeg "${WAM_TEST_FFMPEG}")
  set_tests_properties(macos_video_service_lifetime PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
  add_test(NAME macos_startup_launch
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/startup_launch_test.py"
      "$<TARGET_BUNDLE_DIR:wam>" --ffmpeg "${WAM_TEST_FFMPEG}")
  set_tests_properties(macos_startup_launch PROPERTIES TIMEOUT 180 RUN_SERIAL TRUE LABELS gui)
endif()

if(APPLE AND WAM_ENABLE_MACOS_NATIVE_VIDEO)
  # Diagnostic, not a CTest: its window mode intentionally reproduces an OS leak.
  add_executable(wam_video_service_os_probe EXCLUDE_FROM_ALL video_service_os_probe.mm)
  target_compile_features(wam_video_service_os_probe PRIVATE cxx_std_20)
  target_compile_options(wam_video_service_os_probe PRIVATE -fobjc-arc -Wno-deprecated-declarations)
  target_link_libraries(wam_video_service_os_probe PRIVATE
    "${WAM_APPKIT_FRAMEWORK}" "${WAM_AVFOUNDATION_FRAMEWORK}"
    "${WAM_VIDEOTOOLBOX_FRAMEWORK}" "${WAM_COREMEDIA_FRAMEWORK}" "${WAM_COREVIDEO_FRAMEWORK}"
    "${WAM_OPENGL_FRAMEWORK}")
endif()

if(WAM_ENABLE_AVCODEC_STAGE)
  get_property(wam_tests_before_avcodec DIRECTORY PROPERTY TESTS)
  add_executable(wam_avcodec_worker_order_test avcodec_worker_order_test.cpp)
  target_link_libraries(wam_avcodec_worker_order_test PRIVATE wam_avcodec_worker_test_seams)
  foreach(operation IN ITEMS close eos queued_audio)
    add_test(NAME avcodec_order_${operation} COMMAND wam_avcodec_worker_order_test
      ${operation} "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2/dts.audio-packets")
    set_tests_properties(avcodec_order_${operation} PROPERTIES TIMEOUT 30)
  endforeach()
  set_tests_properties(avcodec_order_eos avcodec_order_queued_audio
    PROPERTIES FIXTURES_REQUIRED avcodec_media)
  add_executable(wam_avcodec_admission_queue_test avcodec_admission_queue_test.cpp)
  target_link_libraries(wam_avcodec_admission_queue_test PRIVATE wam_avcodec_worker)
  add_test(NAME avcodec_admission_queue COMMAND wam_avcodec_admission_queue_test)
  set_tests_properties(avcodec_admission_queue PROPERTIES TIMEOUT 30)
  add_executable(wam_avcodec_worker_test avcodec_worker_test.cpp)
  target_link_libraries(wam_avcodec_worker_test PRIVATE wam_avcodec_worker)
  foreach(specimen IN ITEMS hi10p h264422 asp)
    if(specimen STREQUAL "asp")
      set(codec mpeg4)
    else()
      set(codec h264)
    endif()
    add_test(NAME avcodec_worker_${specimen} COMMAND wam_avcodec_worker_test
      "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2/${specimen}.packets" "${codec}")
    set_tests_properties(avcodec_worker_${specimen} PROPERTIES TIMEOUT 30)
  endforeach()

  add_executable(wam_software_avcodec_video_test software_avcodec_video_test.mm)
  target_link_libraries(wam_software_avcodec_video_test PRIVATE wam_macos_native_video_core)
  foreach(specimen IN ITEMS hi10p h264422 asp vp9 vp9p2)
    add_test(NAME software_avcodec_video_${specimen} COMMAND wam_software_avcodec_video_test
      "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2/${specimen}.packets" "${specimen}")
    set_tests_properties(software_avcodec_video_${specimen} PROPERTIES TIMEOUT 30)
  endforeach()

  add_test(NAME avcodec_fixtures COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/native_avcodec_fixtures.py"
    --output "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2"
    --ffmpeg "${WAM_TEST_FFMPEG}" --ffprobe "${WAM_TEST_FFPROBE}")
  set_tests_properties(avcodec_fixtures PROPERTIES
    FIXTURES_SETUP avcodec_media RUN_SERIAL TRUE RESOURCE_LOCK avcodec_fixture_generation TIMEOUT 120)
  add_test(NAME avcodec_packaging_audit COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/native_avcodec_packaging_audit_test.py")
  add_test(NAME avcodec_fixture_transaction COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/native_avcodec_fixture_transaction_test.py")
  set_tests_properties(avcodec_worker_hi10p avcodec_worker_h264422 avcodec_worker_asp
    software_avcodec_video_hi10p software_avcodec_video_h264422 software_avcodec_video_asp
    software_avcodec_video_vp9 software_avcodec_video_vp9p2
    PROPERTIES FIXTURES_REQUIRED avcodec_media)
  add_executable(wam_software_avcodec_audio_test software_avcodec_audio_test.cpp)
  target_link_libraries(wam_software_avcodec_audio_test PRIVATE
    wam_avcodec_worker_test_seams wam_native_core_test_seams)
  foreach(specimen IN ITEMS dts truehd mlp)
    add_test(NAME software_avcodec_audio_${specimen} COMMAND wam_software_avcodec_audio_test
      "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2/${specimen}.audio-packets"
      "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2/${specimen}.f32" "${specimen}")
    set_tests_properties(software_avcodec_audio_${specimen} PROPERTIES FIXTURES_REQUIRED avcodec_media TIMEOUT 30)
  endforeach()

  add_executable(wam_avcodec_runtime_test avcodec_runtime_test.cpp)
  target_link_libraries(wam_avcodec_runtime_test PRIVATE wam_avcodec_worker)
  add_test(NAME avcodec_runtime COMMAND wam_avcodec_runtime_test)
  add_test(NAME avcodec_runtime_relocation COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/avcodec_runtime_relocation.py"
    --binary "$<TARGET_FILE:wam_avcodec_runtime_test>"
    --libraries "${PROJECT_BINARY_DIR}/native-codecs")

  add_library(wam_avcodec_instrumented STATIC
    ${PROJECT_SOURCE_DIR}/src/media/avcodec/decode_worker.cpp ${PROJECT_SOURCE_DIR}/src/media/avcodec/runtime.cpp)
  target_include_directories(wam_avcodec_instrumented PUBLIC ${PROJECT_SOURCE_DIR}/src)
  target_compile_features(wam_avcodec_instrumented PUBLIC cxx_std_20)
  target_compile_definitions(wam_avcodec_instrumented PRIVATE WAM_AVCODEC_ALLOCATION_PROBE=1)
  target_link_libraries(wam_avcodec_instrumented PUBLIC wam_ffmpeg_lgpl wam_pins)
  add_library(wam_avcodec_probe_hooks SHARED avcodec_allocation_probe.cpp)
  target_include_directories(wam_avcodec_probe_hooks PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_definitions(wam_avcodec_probe_hooks PRIVATE WAM_AVCODEC_ALLOCATION_PROBE=1)
  target_link_libraries(wam_avcodec_instrumented PUBLIC wam_avcodec_probe_hooks)
  add_executable(wam_avcodec_allocation_test avcodec_worker_test.cpp)
  target_compile_definitions(wam_avcodec_allocation_test PRIVATE WAM_AVCODEC_ALLOCATION_PROBE=1)
  target_link_libraries(wam_avcodec_allocation_test PRIVATE wam_avcodec_instrumented)
  # The allocation-probe build is instrumented code, not a seam: it keeps a
  # private copy of the audio backend compiled with the probe.
  add_executable(wam_avcodec_audio_allocation_test software_avcodec_audio_test.cpp
    ${PROJECT_SOURCE_DIR}/src/platform/macos/software_avcodec_audio_backend.cpp)
  target_compile_definitions(wam_avcodec_audio_allocation_test PRIVATE
    WAM_AVCODEC_ALLOCATION_PROBE=1 WAM_NATIVE_TEST_SEAMS=1)
  target_link_libraries(wam_avcodec_audio_allocation_test PRIVATE
    wam_avcodec_instrumented wam_native_core_test_seams)

  foreach(specimen IN ITEMS dts51 truehd51)
    add_test(NAME software_avcodec_audio_${specimen} COMMAND wam_software_avcodec_audio_test
      "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2/${specimen}.audio-packets"
      "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2/${specimen}.f32" "${specimen}" 6
      "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2/${specimen}.stereo.f32")
    set_tests_properties(software_avcodec_audio_${specimen} PROPERTIES FIXTURES_REQUIRED avcodec_media TIMEOUT 30)
  endforeach()

  add_executable(wam_avcodec_video_allocation_test software_avcodec_video_test.mm)
  target_link_libraries(wam_avcodec_video_allocation_test PRIVATE
    wam_avcodec_instrumented wam_macos_native_video_core)
  add_test(NAME avcodec_allocation_attribution COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/avcodec_allocation_attribution_test.py"
    "$<TARGET_FILE:wam_avcodec_video_allocation_test>"
    "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2/asp.packets" asp)
  set_tests_properties(avcodec_allocation_attribution PROPERTIES FIXTURES_REQUIRED avcodec_media TIMEOUT 45)

  add_executable(wam_avcodec_worker_budget_test avcodec_worker_budget_test.cpp)
  target_link_libraries(wam_avcodec_worker_budget_test PRIVATE wam_avcodec_worker)
  add_test(NAME avcodec_worker_budget COMMAND wam_avcodec_worker_budget_test)

  add_executable(wam_software_avcodec_surface_contention_test
    software_avcodec_surface_contention_test.mm)
  target_link_libraries(wam_software_avcodec_surface_contention_test PRIVATE
    wam_macos_native_video_core_test_seams)
  add_test(NAME software_avcodec_surface_contention
    COMMAND wam_software_avcodec_surface_contention_test
      "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2/asp.packets")
  set_tests_properties(software_avcodec_surface_contention PROPERTIES
    FIXTURES_REQUIRED avcodec_media TIMEOUT 30)

  add_test(NAME software_audio_production COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/software_audio_production_proof.py"
    --probe "$<TARGET_FILE:wam_native_coverage_audio_probe>"
    --fixtures "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2"
    --ffmpeg "${WAM_TEST_FFMPEG}"
    --output "${PROJECT_BINARY_DIR}/software-audio-production.json")
  set_tests_properties(software_audio_production PROPERTIES FIXTURES_REQUIRED avcodec_media TIMEOUT 120)

  add_executable(wam_software_decoder_reservation_test software_decoder_reservation_test.cpp)
  target_link_libraries(wam_software_decoder_reservation_test PRIVATE wam_avcodec_worker)
  add_test(NAME software_decoder_reservation COMMAND wam_software_decoder_reservation_test)
  set_tests_properties(software_decoder_reservation PROPERTIES TIMEOUT 30)

  add_test(NAME ffmpeg_reservation_allocator COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/ffmpeg_reservation_proof.py")
  add_test(NAME ffmpeg_reservation_unload COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/ffmpeg_reservation_loader_proof.py")
  get_property(wam_avcodec_tests DIRECTORY PROPERTY TESTS)
  list(REMOVE_ITEM wam_avcodec_tests ${wam_tests_before_avcodec})
  set_property(TEST ${wam_avcodec_tests} APPEND PROPERTY LABELS avcodec)
endif()

if(WAM_ENABLE_AVFORMAT_STAGE)
  add_executable(wam_libavformat_source_test libavformat_source_test.mm)
  target_link_libraries(wam_libavformat_source_test PRIVATE wam_macos_native_backend)
  add_test(NAME libavformat_mpeg4_full_range COMMAND wam_libavformat_source_test
    "${PROJECT_SOURCE_DIR}/tests/fixtures/software-color/asp-full.mkv"
    "ready")
  set(WAM_AVFORMAT_FIXTURES "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase3"
    CACHE PATH "Generated libavformat test corpus")
  set(WAM_MIXED_FIXTURES "${PROJECT_BINARY_DIR}/test-media/native-coverage/phase2e"
    CACHE PATH "Generated mixed-container test corpus")
  add_test(NAME libavformat_fixtures COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/libavformat_fixtures.py" --root "${WAM_AVFORMAT_FIXTURES}"
    --ffmpeg "${WAM_TEST_FFMPEG}")
  set_tests_properties(libavformat_fixtures PROPERTIES FIXTURES_SETUP avformat_media TIMEOUT 120)
  foreach(specimen IN ITEMS fragmented.mp4 boundary.mp4 mid-moof.mp4 mid-mdat.mp4 asp.avi)
    add_test(NAME libavformat_source_${specimen} COMMAND wam_libavformat_source_test
      "${WAM_AVFORMAT_FIXTURES}/${specimen}" ready)
    set_tests_properties(libavformat_source_${specimen} PROPERTIES FIXTURES_REQUIRED avformat_media TIMEOUT 30)
  endforeach()
  add_test(NAME libavformat_missing_init COMMAND wam_libavformat_source_test
    "${WAM_AVFORMAT_FIXTURES}/missing-init.mp4"
    "this recording is incomplete: its initialization metadata is missing")
  set_tests_properties(libavformat_missing_init PROPERTIES FIXTURES_REQUIRED avformat_media TIMEOUT 30)

  add_executable(wam_libavformat_differential_test libavformat_differential_test.cpp)
  target_link_libraries(wam_libavformat_differential_test PRIVATE wam_avcodec_worker wam_native_core)
  foreach(container IN ITEMS mkv ts)
    add_test(NAME libavformat_differential_${container} COMMAND wam_libavformat_differential_test
      "${WAM_AVFORMAT_FIXTURES}/oracle.${container}" "${container}")
    set_tests_properties(libavformat_differential_${container} PROPERTIES FIXTURES_REQUIRED avformat_media TIMEOUT 30)
  endforeach()

  add_executable(wam_libavformat_contract_test libavformat_contract_test.cpp)
  target_link_libraries(wam_libavformat_contract_test PRIVATE wam_avcodec_worker)
  add_test(NAME libavformat_contract COMMAND wam_libavformat_contract_test)

  add_test(NAME libavformat_avi_missing_pts COMMAND wam_libavformat_source_test
    "${WAM_AVFORMAT_FIXTURES}/reordered-asp.avi" "LibavformatExactVideoTimelineUnavailable")
  add_test(NAME libavformat_late_timeline_refusal COMMAND wam_libavformat_source_test
    "${WAM_MIXED_FIXTURES}/already-running.flv"
    "LibavformatTimelineStartsLate: neither picture nor sound in the first half second")
  add_test(NAME libavformat_late_picture_only COMMAND wam_libavformat_source_test
    "${WAM_MIXED_FIXTURES}/late-picture-only.flv" ready routed)
  # Its WMA v2 audio is admitted; its WMV2 video is not.
  add_test(NAME libavformat_asf_wmv2_refusal COMMAND wam_libavformat_source_test
    "${WAM_AVFORMAT_FIXTURES}/legacy.asf" "LibavformatVideoCodecNotAdmitted")
  add_test(NAME libavformat_routed_avi COMMAND wam_libavformat_source_test
    "${WAM_AVFORMAT_FIXTURES}/asp.avi" ready routed)
  set_tests_properties(libavformat_avi_missing_pts
    libavformat_asf_wmv2_refusal libavformat_routed_avi PROPERTIES FIXTURES_REQUIRED avformat_media TIMEOUT 30)

  add_test(NAME libavformat_opus_audio_exact COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/libavformat_audio_proof.py"
    --probe "$<TARGET_FILE:wam_native_coverage_audio_probe>"
    --asset "${WAM_AVFORMAT_FIXTURES}/opus.ogg" --ffmpeg "${WAM_TEST_FFMPEG}"
    --output "${PROJECT_BINARY_DIR}/libavformat-audio-proof.json")
  set_tests_properties(libavformat_opus_audio_exact PROPERTIES FIXTURES_REQUIRED avformat_media TIMEOUT 60)

  add_test(NAME libavformat_wma_timing_exact COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/libavformat_wma_timing_proof.py"
    --probe "$<TARGET_FILE:wam_native_coverage_audio_probe>" --ffmpeg "${WAM_TEST_FFMPEG}")
  set_tests_properties(libavformat_wma_timing_exact PROPERTIES TIMEOUT 240)

  add_test(NAME libavformat_routed_header_stripping COMMAND wam_libavformat_source_test
    "${WAM_AVFORMAT_FIXTURES}/header-stripped.mkv" ready routed)
  set_tests_properties(libavformat_routed_header_stripping PROPERTIES FIXTURES_REQUIRED avformat_media TIMEOUT 30)

  add_library(wam_libavformat_allocation_hooks SHARED avcodec_allocation_probe.cpp)
  target_include_directories(wam_libavformat_allocation_hooks PRIVATE ${PROJECT_SOURCE_DIR}/src)
  target_compile_definitions(wam_libavformat_allocation_hooks PRIVATE WAM_AVCODEC_ALLOCATION_PROBE=1)
  add_executable(wam_libavformat_allocation_test libavformat_allocation_test.mm)
  target_compile_definitions(wam_libavformat_allocation_test PRIVATE WAM_AVCODEC_ALLOCATION_PROBE=1)
  target_link_libraries(wam_libavformat_allocation_test PRIVATE
    wam_macos_native_backend wam_libavformat_allocation_hooks)
  add_test(NAME libavformat_vorbis_refusal COMMAND wam_libavformat_source_test
    "${WAM_AVFORMAT_FIXTURES}/vorbis.ogg" "LibavformatAudioTimingUnproven: vorbis")
  add_test(NAME libavformat_program_stream_refusal COMMAND wam_libavformat_source_test
    "${WAM_AVFORMAT_FIXTURES}/program.vob" "LibavformatAudioTimingUnproven: unmapped codec")
  set_tests_properties(libavformat_vorbis_refusal libavformat_program_stream_refusal
    PROPERTIES FIXTURES_REQUIRED avformat_media TIMEOUT 30)

  add_executable(wam_libavformat_preview_decode_test libavformat_preview_decode_test.mm)
  target_link_libraries(wam_libavformat_preview_decode_test PRIVATE wam_macos_native_backend)

  # The WMV3 stage's backend contract on hand-assembled packets, and WMV3 in
  # ASF on the libavformat route (ffmpeg remuxes those packets; no WMV3
  # encoder exists). The stage dlopens libwam-wmcodecs from native-codecs.
  add_executable(wam_software_wmv3_test software_wmv3_test.mm)
  target_link_libraries(wam_software_wmv3_test PRIVATE wam_macos_native_backend)
  add_dependencies(wam_software_wmv3_test wam_wmcodecs)
  file(MAKE_DIRECTORY "${PROJECT_BINARY_DIR}/wmv3-fixtures")
  add_test(NAME macos_software_wmv3 COMMAND wam_software_wmv3_test
    "${WAM_TEST_FFMPEG}" "${PROJECT_BINARY_DIR}/wmv3-fixtures")
  set_tests_properties(macos_software_wmv3 PROPERTIES TIMEOUT 60)

  set(WAM_AVFORMAT_PREVIEW_SPECIMENS fragmented.mp4)
  if(WAM_ENABLE_AVCODEC_STAGE)
    list(APPEND WAM_AVFORMAT_PREVIEW_SPECIMENS asp.avi)
  endif()
  foreach(specimen IN LISTS WAM_AVFORMAT_PREVIEW_SPECIMENS)
    add_test(NAME libavformat_preview_decode_${specimen} COMMAND wam_libavformat_preview_decode_test
      "${WAM_AVFORMAT_FIXTURES}/${specimen}")
    set_tests_properties(libavformat_preview_decode_${specimen} PROPERTIES
      FIXTURES_REQUIRED avformat_media TIMEOUT 30)
  endforeach()

  foreach(specimen IN ITEMS mid-moof.mp4 mid-mdat.mp4)
    add_test(NAME libavformat_routed_recovery_${specimen} COMMAND wam_libavformat_source_test
      "${WAM_AVFORMAT_FIXTURES}/${specimen}" ready routed)
    set_tests_properties(libavformat_routed_recovery_${specimen} PROPERTIES
      FIXTURES_REQUIRED avformat_media TIMEOUT 30)
  endforeach()

  add_executable(wam_libavformat_mixed_audio_probe native_coverage_audio_probe.mm)
  target_compile_definitions(wam_libavformat_mixed_audio_probe PRIVATE
    WAM_AUDIO_PROBE_LIBAVFORMAT_ONLY=1)
  target_link_libraries(wam_libavformat_mixed_audio_probe PRIVATE wam_macos_native_backend)

  add_executable(wam_libavformat_mixed_decode_test libavformat_mixed_decode_test.mm)
  target_link_libraries(wam_libavformat_mixed_decode_test PRIVATE wam_macos_native_backend)

  add_executable(wam_libavformat_mixed_source_test libavformat_mixed_source_test.mm)
  target_link_libraries(wam_libavformat_mixed_source_test PRIVATE wam_macos_native_backend)
  add_test(NAME libavformat_mixed_fixtures COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/libavformat_mixed_fixtures.py" --root "${WAM_MIXED_FIXTURES}" --ffmpeg "${WAM_TEST_FFMPEG}")
  set_tests_properties(libavformat_mixed_fixtures PROPERTIES FIXTURES_SETUP mixed_media TIMEOUT 60)
  add_test(NAME libavformat_mixed_exact COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/libavformat_mixed_proof.py"
    --video-probe "$<TARGET_FILE:wam_libavformat_mixed_decode_test>"
    --audio-probe "$<TARGET_FILE:wam_libavformat_mixed_audio_probe>"
    --ffmpeg "${WAM_TEST_FFMPEG}" --ffprobe "${WAM_TEST_FFPROBE}"
    --output "${PROJECT_BINARY_DIR}/mixed-proof.json" --equal-endpoints
    --asset "${WAM_MIXED_FIXTURES}/mixed-fragmented.mp4" --asset "${WAM_MIXED_FIXTURES}/mixed.flv"
    --asset "${WAM_MIXED_FIXTURES}/mixed-opus.mkv" --asset "${WAM_MIXED_FIXTURES}/hev1-chapters.mp4")
  set_tests_properties(libavformat_mixed_exact PROPERTIES FIXTURES_REQUIRED mixed_media TIMEOUT 120)
  set_tests_properties(libavformat_late_timeline_refusal libavformat_late_picture_only PROPERTIES
    FIXTURES_REQUIRED mixed_media TIMEOUT 30)
  add_test(NAME late_start_exact COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/late_start_proof.py" --root "${PROJECT_BINARY_DIR}/late-start"
    --probe "$<TARGET_FILE:wam_native_coverage_audio_probe>"
    --ffmpeg "${WAM_TEST_FFMPEG}" --ffprobe "${WAM_TEST_FFPROBE}")
  set_tests_properties(late_start_exact PROPERTIES TIMEOUT 180)
  add_test(NAME libavformat_late_flv_exact COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/libavformat_mixed_proof.py"
    --video-probe "$<TARGET_FILE:wam_libavformat_mixed_decode_test>"
    --audio-probe "$<TARGET_FILE:wam_libavformat_mixed_audio_probe>"
    --ffmpeg "${WAM_TEST_FFMPEG}" --ffprobe "${WAM_TEST_FFPROBE}"
    --output "${PROJECT_BINARY_DIR}/late-flv-proof.json"
    --asset "${WAM_MIXED_FIXTURES}/late.flv" --asset "${WAM_MIXED_FIXTURES}/positive-aac.flv")
  set_tests_properties(libavformat_late_flv_exact PROPERTIES FIXTURES_REQUIRED mixed_media TIMEOUT 120)
  add_test(NAME libavformat_flv_audio_exact COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/libavformat_mixed_proof.py"
    --video-probe "$<TARGET_FILE:wam_libavformat_mixed_decode_test>"
    --audio-probe "$<TARGET_FILE:wam_libavformat_mixed_audio_probe>"
    --ffmpeg "${WAM_TEST_FFMPEG}" --ffprobe "${WAM_TEST_FFPROBE}"
    --output "${PROJECT_BINARY_DIR}/phase3-flv-proof.json" --asset "${WAM_AVFORMAT_FIXTURES}/h264-aac.flv")
  set_tests_properties(libavformat_flv_audio_exact PROPERTIES FIXTURES_REQUIRED avformat_media TIMEOUT 30)
  add_test(NAME libavformat_mixed_routed COMMAND wam_libavformat_mixed_source_test "${WAM_MIXED_FIXTURES}/mixed-fragmented.mp4")
  add_test(NAME libavformat_mixed_reads COMMAND wam_libavformat_mixed_source_test "${WAM_MIXED_FIXTURES}/dense-fragmented.mp4" reads)
  add_test(NAME libavformat_flv_open COMMAND wam_libavformat_mixed_source_test "${WAM_MIXED_FIXTURES}/dense.flv" flv-open)
  add_test(NAME libavformat_opus_mode_refusal COMMAND wam_libavformat_source_test "${WAM_MIXED_FIXTURES}/mixed-hybrid.mkv" "LibavformatOpusModeUnqualified")
  add_test(NAME libavformat_hev1_chapters_routed COMMAND wam_libavformat_mixed_source_test "${WAM_MIXED_FIXTURES}/hev1-chapters.mp4" 75 142)
  add_test(NAME libavformat_matroska_chapters_refusal COMMAND wam_libavformat_source_test "${WAM_MIXED_FIXTURES}/chapters.mkv" "LibavformatPresentationMetadataUnsupported")
  set_tests_properties(libavformat_mixed_routed libavformat_flv_open libavformat_mixed_reads libavformat_opus_mode_refusal libavformat_hev1_chapters_routed
    libavformat_matroska_chapters_refusal PROPERTIES FIXTURES_REQUIRED mixed_media TIMEOUT 30)

  # The reader of fragment tables against libavformat, packet by packet.
  add_executable(wam_fragmented_mp4_differential_test fragmented_mp4_differential_test.cpp)
  target_link_libraries(wam_fragmented_mp4_differential_test PRIVATE wam_avcodec_worker)
  set(WAM_FRAGMENTED_FIXTURES "${PROJECT_BINARY_DIR}/test-media/fragmented-mp4")
  add_test(NAME fragmented_mp4_fixtures COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/fragmented_mp4_fixtures.py" --root "${WAM_FRAGMENTED_FIXTURES}"
    --ffmpeg "${WAM_TEST_FFMPEG}")
  set_tests_properties(fragmented_mp4_fixtures PROPERTIES FIXTURES_SETUP fragmented_mp4 TIMEOUT 120)
  foreach(specimen plain.mp4 moof-base.mp4 moof-base-one-track-a-moof.mp4 b-frames.mp4 negative-offsets.mp4
      cmaf.mp4 dash.mp4 faststart.mp4 half-second.mp4 tenth-second.mp4 one-moof.mp4 open-gop.mp4 late-moov.mp4
      late-audio.mp4 cd-rate.mp4 surround.mp4 hevc.mp4 mpeg4.mp4 sound-only.m4a picture-only.mp4
      cut-in-moof.mp4 cut-in-mdat.mp4 whole-moov-first.mp4 whole-implicit-offset.mp4
      whole-encrypted.mp4 whole-no-durations.mp4 whole-opus.mp4 whole-no-tfdt.mp4)
    set(expected tables)
    if(specimen MATCHES "^whole-")
      set(expected whole)
    endif()
    add_test(NAME fragmented_mp4_${specimen} COMMAND wam_fragmented_mp4_differential_test
      "${WAM_FRAGMENTED_FIXTURES}/${specimen}" ${expected})
    set_tests_properties(fragmented_mp4_${specimen} PROPERTIES FIXTURES_REQUIRED fragmented_mp4 TIMEOUT 30)
  endforeach()
  set(WAM_FLV_FIXTURES "${PROJECT_BINARY_DIR}/test-media/flv")
  add_test(NAME flv_fixtures COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/flv_fixtures.py"
    --root "${WAM_FLV_FIXTURES}" --ffmpeg "${WAM_TEST_FFMPEG}")
  set_tests_properties(flv_fixtures PROPERTIES FIXTURES_SETUP flv TIMEOUT 120)
  foreach(specimen plain b-frames cd-rate ntsc picture-only sound-only keyframe-index no-duration open-gop
      whole-hevc whole-h263 whole-mp3 whole-cut)
    set(expected tables)
    if(specimen MATCHES "^whole-")
      set(expected whole)
    endif()
    add_test(NAME flv_${specimen} COMMAND wam_fragmented_mp4_differential_test
      "${WAM_FLV_FIXTURES}/${specimen}.flv" ${expected})
    set_tests_properties(flv_${specimen} PROPERTIES FIXTURES_REQUIRED flv TIMEOUT 30)
  endforeach()
  add_test(NAME flv_damaged COMMAND wam_fragmented_mp4_differential_test "${WAM_FLV_FIXTURES}/b-frames.flv" damaged 200)
  set_tests_properties(flv_damaged PROPERTIES FIXTURES_REQUIRED flv TIMEOUT 60)
  add_test(NAME fragmented_mp4_open_reads COMMAND wam_libavformat_mixed_source_test
    "${WAM_FRAGMENTED_FIXTURES}/tenth-second.mp4" open-reads 38)
  set_tests_properties(fragmented_mp4_open_reads PROPERTIES FIXTURES_REQUIRED fragmented_mp4 TIMEOUT 30)
  foreach(specimen plain.mp4 negative-offsets.mp4 half-second.mp4)
    add_test(NAME fragmented_mp4_damaged_${specimen} COMMAND wam_fragmented_mp4_differential_test
      "${WAM_FRAGMENTED_FIXTURES}/${specimen}" damaged 60)
    set_tests_properties(fragmented_mp4_damaged_${specimen} PROPERTIES FIXTURES_REQUIRED fragmented_mp4 TIMEOUT 60)
  endforeach()

  add_executable(wam_libavformat_aac_oracle libavformat_aac_oracle.mm)
  target_compile_options(wam_libavformat_aac_oracle PRIVATE -fobjc-arc)
  target_compile_features(wam_libavformat_aac_oracle PRIVATE cxx_std_20)
  target_link_libraries(wam_libavformat_aac_oracle PRIVATE
    "-framework AVFoundation" "-framework Foundation" "-framework CoreMedia")
  add_test(NAME libavformat_aac_timing COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/libavformat_aac_timing_proof.py"
    --probe "$<TARGET_FILE:wam_libavformat_mixed_audio_probe>"
    --routed-probe "$<TARGET_FILE:wam_native_coverage_audio_probe>"
    --oracle "$<TARGET_FILE:wam_libavformat_aac_oracle>"
    --ffmpeg "${WAM_TEST_FFMPEG}"
    --scratch "${PROJECT_BINARY_DIR}"
    --output "${PROJECT_BINARY_DIR}/libavformat-aac-timing.json")
  set_tests_properties(libavformat_aac_timing PROPERTIES TIMEOUT 180)
  add_test(NAME libavformat_seek_preroll COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/libavformat_seek_preroll_proof.py"
    --routed-probe "$<TARGET_FILE:wam_native_coverage_audio_probe>"
    --direct-probe "$<TARGET_FILE:wam_libavformat_mixed_audio_probe>"
    --ffmpeg "${WAM_TEST_FFMPEG}" --scratch "${PROJECT_BINARY_DIR}")
  set_tests_properties(libavformat_seek_preroll PROPERTIES TIMEOUT 180)
endif()

# Labels name what a test needs from its environment, so each runner can
# exclude what it cannot provide (for example `ctest -LE 'gui|gpu'`):
#   gui            launches WAM.app with windows (also the ui_* cases)
#   gpu            needs a real GPU, which hosted VMs do not have
#   hardware       needs hardware video decoding
#   fixtures-local needs media supplied at configure time
#   avcodec        exercises the default-off libavcodec stage (labelled above)
foreach(label_and_tests IN ITEMS
    "gui;native_coverage_wiring;macos_video_service_lifetime"
    "gpu;player_core_render_context_permission;macos_native_layer_picture;macos_native_layer_picture_macos13;mpv_surface"
    "hardware;macos_video_toolbox_decoder;macos_native_headless_performance;macos_native_phase0b_integration"
    "fixtures-local;macos_video_toolbox_decoder;macos_native_headless_performance")
  list(POP_FRONT label_and_tests label)
  foreach(test IN LISTS label_and_tests)
    if(TEST ${test})
      set_property(TEST ${test} APPEND PROPERTY LABELS ${label})
    else()
      # Some tests register only on some platforms or with local fixtures,
      # but every name here must still be one this file registers: a
      # renamed test must not silently lose its label.
      file(READ "${CMAKE_CURRENT_LIST_FILE}" wam_tests_list_file)
      string(FIND "${wam_tests_list_file}" "add_test(NAME ${test}\n" at_newline)
      string(FIND "${wam_tests_list_file}" "add_test(NAME ${test} " at_space)
      if(at_newline EQUAL -1 AND at_space EQUAL -1)
        message(FATAL_ERROR "Test label table names unknown test '${test}'")
      endif()
    endif()
  endforeach()
endforeach()

# A seek issued right after play()/pause() commits the requested run state.
add_executable(wam_native_play_seek_test native_play_seek_test.cpp)
target_link_libraries(wam_native_play_seek_test PRIVATE wam_app_test_seams)
add_test(NAME native_play_seek COMMAND "${Python3_EXECUTABLE}"
  "${CMAKE_CURRENT_SOURCE_DIR}/native_play_seek_watchdog.py" $<TARGET_FILE:wam_native_play_seek_test>)
set_tests_properties(native_play_seek PROPERTIES TIMEOUT 90)
