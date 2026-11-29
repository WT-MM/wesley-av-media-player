if(NOT APPLE)
  message(FATAL_ERROR "WAMKit requires macOS")
endif()
option(WAMKIT_ENABLE_TEST_SUPPORT "Enable private identity-gated quiet proof seams" OFF)
# Test support links the seam-enabled twins of the native libraries
# (cmake/TestSeams.cmake), which its identity-gated proof seams drive.
set(wamkit_native "")
if(WAMKIT_ENABLE_TEST_SUPPORT)
  set(wamkit_native "_test_seams")
endif()
add_library(wamkit_public_layer STATIC
  ../platform/macos/native_layer_video_output.mm ../platform/macos/native_layer_host_view.mm
  ../platform/macos/native_embedding_support.mm)
target_include_directories(wamkit_public_layer PRIVATE "${PROJECT_SOURCE_DIR}/src")
target_compile_options(wamkit_public_layer PRIVATE -fobjc-arc)
target_compile_definitions(wamkit_public_layer PRIVATE WAM_PUBLIC_PRESENTATION_API=1)
target_link_libraries(wamkit_public_layer PUBLIC wam_macos_native_video_core${wamkit_native}
  "-framework AppKit" "-framework AVFoundation" "-framework QuartzCore" "-framework CoreImage")
# wamnet: the std-only Rust crate behind the network reader (Content-Range
# parsing and the bounded block cache), linked statically. Its C symbols stay
# private: exports.txt admits none.
include("${PROJECT_SOURCE_DIR}/cmake/RustCrate.cmake")
wam_add_rust_crate(wamnet "${CMAKE_CURRENT_SOURCE_DIR}/rust/wamnet")

add_library(WAMKit SHARED wamkit.mm wamkit_http_reader.mm "${PROJECT_SOURCE_DIR}/packaging/quicklook/wam_thumbnail_frame.mm" include/WAMKit/WAMKit.h include/WAMKit/WAMKitObjC.h include/WAMKit/WAMCaption.h)
set_target_properties(WAMKit PROPERTIES FRAMEWORK TRUE FRAMEWORK_VERSION A
  MACOSX_FRAMEWORK_IDENTIFIER org.wam.WAMKit VERSION 1.1.0 SOVERSION 1
  PUBLIC_HEADER "include/WAMKit/WAMKit.h;include/WAMKit/WAMKitObjC.h;include/WAMKit/WAMCaption.h"
  CXX_VISIBILITY_PRESET hidden OBJCXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES
  INSTALL_NAME_DIR "@rpath" BUILD_WITH_INSTALL_NAME_DIR YES)
target_include_directories(WAMKit PRIVATE "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/packaging/quicklook" include)
# Frame capture reuses the QuickLook keyframe pipeline beside the real decoders.
set_source_files_properties("${PROJECT_SOURCE_DIR}/packaging/quicklook/wam_thumbnail_frame.mm" PROPERTIES
  COMPILE_DEFINITIONS WAM_THUMBNAIL_LINKS_NATIVE_DECODERS=1 COMPILE_OPTIONS "-fobjc-arc")
target_compile_options(WAMKit PRIVATE -fobjc-arc -Wall -Wextra)
target_link_libraries(WAMKit PRIVATE wam_rust_wamnet wam_macos_native_session_system${wamkit_native} wamkit_public_layer
  wam_caption_runtime "-framework AppKit" "-framework AVFoundation" "-framework CoreMedia" "-framework VideoToolbox" "-framework Foundation" "-framework Security")
target_link_options(WAMKit PRIVATE "LINKER:-u,_wam_caption_create_v1" "LINKER:-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/exports.txt")
set_property(TARGET WAMKit APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/exports.txt" "${PROJECT_SOURCE_DIR}/scripts/package_wamkit.py")
add_custom_command(TARGET WAMKit POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_BUNDLE_DIR:WAMKit>/Versions/A/Modules"
  COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/module.modulemap" "$<TARGET_BUNDLE_DIR:WAMKit>/Versions/A/Modules/module.modulemap")
install(TARGETS WAMKit FRAMEWORK DESTINATION Library/Frameworks COMPONENT WAMKit)

add_custom_command(TARGET WAMKit POST_BUILD
  COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/package_wamkit.py"
    --framework "$<TARGET_BUNDLE_DIR:WAMKit>" --source "${PROJECT_SOURCE_DIR}" --ffmpeg "${WAM_FFMPEG_LGPL_ROOT}")
if(BUILD_TESTING)
  add_executable(wamkit_http_reader_check "${PROJECT_SOURCE_DIR}/tests/wamkit_http_reader_test.mm" wamkit_http_reader.mm)
  target_include_directories(wamkit_http_reader_check PRIVATE "${PROJECT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_options(wamkit_http_reader_check PRIVATE -fobjc-arc)
  target_link_libraries(wamkit_http_reader_check PRIVATE wam_rust_wamnet "-framework Foundation" "-framework Security")
  add_test(NAME wamkit_http_reader COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/wamkit_http_reader_test.py"
    "$<TARGET_FILE:wamkit_http_reader_check>" "${WAMKIT_TEST_FIXTURE_DIR}/long.mkv")
  set_tests_properties(wamkit_http_reader PROPERTIES TIMEOUT 150 FIXTURES_REQUIRED wamkit_media)
  add_test(NAME wamkit_abi COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/wamkit_abi_test.py"
    "$<TARGET_FILE:WAMKit>" "${CMAKE_CURRENT_SOURCE_DIR}/exports.txt")
  add_test(NAME wamkit_headers COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/wamkit_header_test.py"
    "$<TARGET_BUNDLE_DIR:WAMKit>")
  set_tests_properties(wamkit_headers PROPERTIES ENVIRONMENT "WAM_TEST_SCRATCH=${PROJECT_BINARY_DIR}/wamkit-test-scratch")
  enable_language(OBJC)
  add_executable(wamkit_objc_check "${PROJECT_SOURCE_DIR}/tests/wamkit_objc_check.m")
  target_compile_options(wamkit_objc_check PRIVATE -fobjc-arc -Wall -Wextra)
  target_link_libraries(wamkit_objc_check PRIVATE WAMKit "-framework AppKit")
  add_test(NAME wamkit_objc COMMAND wamkit_objc_check)
  set_tests_properties(wamkit_objc PROPERTIES TIMEOUT 30)
endif()

if(WAMKIT_ENABLE_TEST_SUPPORT)
  target_compile_definitions(WAMKit PRIVATE WAMKIT_ENABLE_TEST_SUPPORT=1)
endif()
option(WAMKIT_BUILD_HOST "Build the non-Qt AppKit embedding example" ${APPLE})
if(WAMKIT_BUILD_HOST)
  add_subdirectory("${PROJECT_SOURCE_DIR}/examples/WAMKitHost" "${PROJECT_BINARY_DIR}/examples/WAMKitHost")
endif()

if(BUILD_TESTING AND WAMKIT_BUILD_HOST AND WAMKIT_ENABLE_TEST_SUPPORT)
  foreach(kind IN ITEMS mp4 mkv refusal api quarantine replace recovery)
    set(asset "${WAMKIT_TEST_FIXTURE_DIR}/av.${kind}")
    set(arguments --seek)
    if(kind STREQUAL "recovery")
      set(asset "${WAMKIT_TEST_FIXTURE_DIR}/av.mkv")
      set(arguments --seek --device-recovery)
    elseif(kind STREQUAL "refusal")
      set(asset "${WAMKIT_TEST_FIXTURE_DIR}/refused.m4a")
      set(arguments --refusal HeAacSbrDecoderDelayUnproven)
    elseif(kind STREQUAL "replace")
      set(asset "${WAMKIT_TEST_FIXTURE_DIR}/av.mp4")
      set(arguments --replace)
    elseif(kind STREQUAL "quarantine")
      set(asset "${WAMKIT_TEST_FIXTURE_DIR}/av.mp4")
      set(arguments --quarantine)
    elseif(kind STREQUAL "api")
      set(asset "${WAMKIT_TEST_FIXTURE_DIR}/av.mp4")
      set(arguments --api)
    endif()
    add_test(NAME wamkit_host_${kind} COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/wamkit_embedding_test.py"
      --host "$<TARGET_FILE:WAMKitHost>" --asset "${asset}"
      --output "${PROJECT_BINARY_DIR}/wamkit-test-scratch/ctest-host-${kind}" --unique ${arguments})
    set_tests_properties(wamkit_host_${kind} PROPERTIES RUN_SERIAL TRUE TIMEOUT 30 LABELS gui
      FIXTURES_REQUIRED wamkit_media)
  endforeach()
endif()

find_program(WAMKIT_SWIFT swift)
find_program(WAMKIT_XCODEBUILD xcodebuild)
if(WAMKIT_XCODEBUILD)
  execute_process(COMMAND "${WAMKIT_XCODEBUILD}" -version RESULT_VARIABLE WAMKIT_XCODE_STATUS OUTPUT_QUIET ERROR_QUIET)
endif()
if(WAMKIT_SWIFT AND WAMKIT_XCODEBUILD AND WAMKIT_XCODE_STATUS EQUAL 0 AND WAMKIT_BUILD_HOST AND CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "arm64")
  add_custom_target(WAMKitSwiftHost
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/build_wamkit_swift.py"
      --framework "$<TARGET_BUNDLE_DIR:WAMKit>" --build "${PROJECT_BINARY_DIR}"
      --stage-package "${PROJECT_BINARY_DIR}/wamkit-swift-package"
    DEPENDS WAMKit USES_TERMINAL)
  if(BUILD_TESTING)
    add_test(NAME wamkit_swift_build COMMAND "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/scripts/build_wamkit_swift.py"
      --framework "$<TARGET_BUNDLE_DIR:WAMKit>" --build "${PROJECT_BINARY_DIR}"
      --stage-package "${PROJECT_BINARY_DIR}/wamkit-swift-package")
    set_tests_properties(wamkit_swift_build PROPERTIES RUN_SERIAL TRUE TIMEOUT 300 FIXTURES_SETUP wamkit_swift)
    add_test(NAME wamkit_quickstart COMMAND "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/wamkit_quickstart_test.py"
      --source "${PROJECT_SOURCE_DIR}" --build "${PROJECT_BINARY_DIR}")
    set_tests_properties(wamkit_quickstart PROPERTIES RUN_SERIAL TRUE TIMEOUT 600 FIXTURES_REQUIRED wamkit_swift)
    add_test(NAME wamkit_distribution COMMAND "${Python3_EXECUTABLE}"
      "${PROJECT_SOURCE_DIR}/tests/wamkit_distribution_test.py"
      --source "${PROJECT_SOURCE_DIR}" --build "${PROJECT_BINARY_DIR}")
    set_tests_properties(wamkit_distribution PROPERTIES RUN_SERIAL TRUE TIMEOUT 600 FIXTURES_REQUIRED wamkit_swift)
    if(WAMKIT_ENABLE_TEST_SUPPORT)
      foreach(kind IN ITEMS mp4 mkv refusal)
        set(asset "${WAMKIT_TEST_FIXTURE_DIR}/av.${kind}")
        set(arguments --seek)
        if(kind STREQUAL "refusal")
          set(asset "${WAMKIT_TEST_FIXTURE_DIR}/refused.m4a")
          set(arguments --refusal HeAacSbrDecoderDelayUnproven)
        endif()
        add_test(NAME wamkit_swift_${kind} COMMAND "${Python3_EXECUTABLE}"
          "${PROJECT_SOURCE_DIR}/tests/wamkit_embedding_test.py"
          --host "${PROJECT_BINARY_DIR}/examples/WAMKitSwiftHost/WAMKitSwiftHost.app/Contents/MacOS/WAMKitSwiftHost"
          --asset "${asset}" --output "${PROJECT_BINARY_DIR}/wamkit-test-scratch/swift-${kind}" --unique ${arguments})
        set_tests_properties(wamkit_swift_${kind} PROPERTIES RUN_SERIAL TRUE TIMEOUT 30 FIXTURES_REQUIRED "wamkit_swift;wamkit_media" LABELS gui)
      endforeach()
      add_test(NAME wamkit_swift_check COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/wamkit_swift_check_test.py"
        --check "${PROJECT_BINARY_DIR}/swift-package/arm64-apple-macosx/release/WAMKitSwiftCheck"
        --media "${WAMKIT_TEST_FIXTURE_DIR}/av.mp4" --refused "${WAMKIT_TEST_FIXTURE_DIR}/refused.m4a" --tracks "${WAMKIT_TEST_FIXTURE_DIR}/tracks.mp4" "${WAMKIT_TEST_FIXTURE_DIR}/tracks.mkv"
        --output "${PROJECT_BINARY_DIR}/wamkit-test-scratch/swift-check")
      set_tests_properties(wamkit_swift_check PROPERTIES RUN_SERIAL TRUE TIMEOUT 240 FIXTURES_REQUIRED "wamkit_swift;wamkit_media" LABELS gui)
    endif()
  endif()
endif()

if(BUILD_TESTING)
  add_test(NAME wamkit_dogfooding COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/wamkit_dogfooding_test.py")
endif()
