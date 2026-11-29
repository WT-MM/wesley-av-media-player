# The timeline editor's Rust core (src/editor/rust, crate wam-editor-core),
# built by cargo into the build tree and linked as a static library.
#
# A plain custom command is enough: one crate, no Rust dependencies, one
# static library out. It honours the CMake build type, the macOS deployment
# target and a single-architecture CMAKE_OSX_ARCHITECTURES.
find_program(WAM_CARGO cargo HINTS "$ENV{CARGO_HOME}/bin" "$ENV{HOME}/.cargo/bin"
  DOC "cargo, for the timeline editor's Rust core")
if(NOT WAM_CARGO)
  message(FATAL_ERROR
    "cargo was not found. WAM's timeline editor has a Rust core "
    "(src/editor/rust); install Rust from https://rustup.rs (or set "
    "WAM_CARGO to a cargo executable) and re-run CMake.")
endif()

set(WAM_EDITOR_RUST_DIR "${PROJECT_SOURCE_DIR}/src/editor/rust")
set(WAM_EDITOR_RUST_TARGET_DIR "${PROJECT_BINARY_DIR}/rust")
set(wam_rust_triple "")
if(APPLE)
  list(LENGTH CMAKE_OSX_ARCHITECTURES wam_arch_count)
  if(wam_arch_count GREATER 1)
    message(FATAL_ERROR "The editor's Rust core builds one architecture at a "
      "time; CMAKE_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES} would need a lipo step.")
  elseif(CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
    set(wam_rust_triple aarch64-apple-darwin)
  elseif(CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64")
    set(wam_rust_triple x86_64-apple-darwin)
  endif()
endif()
if(CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo|MinSizeRel)$" OR NOT CMAKE_BUILD_TYPE)
  set(wam_rust_profile release)
  set(wam_rust_profile_flag --release)
else()
  set(wam_rust_profile debug)
  set(wam_rust_profile_flag "")
endif()
set(wam_rust_out "${WAM_EDITOR_RUST_TARGET_DIR}")
set(wam_rust_target_flag "")
if(wam_rust_triple)
  string(APPEND wam_rust_out "/${wam_rust_triple}")
  set(wam_rust_target_flag --target ${wam_rust_triple})
endif()
set(WAM_EDITOR_RUST_LIBRARY
  "${wam_rust_out}/${wam_rust_profile}/${CMAKE_STATIC_LIBRARY_PREFIX}wam_editor_core${CMAKE_STATIC_LIBRARY_SUFFIX}")
file(GLOB wam_rust_sources CONFIGURE_DEPENDS "${WAM_EDITOR_RUST_DIR}/src/*.rs")
set(wam_rust_env "CARGO_TARGET_DIR=${WAM_EDITOR_RUST_TARGET_DIR}")
if(APPLE AND CMAKE_OSX_DEPLOYMENT_TARGET)
  list(APPEND wam_rust_env "MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif()
add_custom_command(
  OUTPUT "${WAM_EDITOR_RUST_LIBRARY}"
  COMMAND ${CMAKE_COMMAND} -E env ${wam_rust_env}
    "${WAM_CARGO}" build --locked --quiet ${wam_rust_profile_flag} ${wam_rust_target_flag}
    --manifest-path "${WAM_EDITOR_RUST_DIR}/Cargo.toml"
  DEPENDS ${wam_rust_sources} "${WAM_EDITOR_RUST_DIR}/Cargo.toml" "${WAM_EDITOR_RUST_DIR}/Cargo.lock"
  COMMENT "Building the editor's Rust core"
  VERBATIM)
add_custom_target(wam_editor_core_cargo DEPENDS "${WAM_EDITOR_RUST_LIBRARY}")
add_library(wam_editor_core_rust STATIC IMPORTED GLOBAL)
set_target_properties(wam_editor_core_rust PROPERTIES
  IMPORTED_LOCATION "${WAM_EDITOR_RUST_LIBRARY}"
  INTERFACE_INCLUDE_DIRECTORIES "${WAM_EDITOR_RUST_DIR}/include")
add_dependencies(wam_editor_core_rust wam_editor_core_cargo)
if(WIN32)
  # What a Rust staticlib needs from the system on Windows.
  set_property(TARGET wam_editor_core_rust PROPERTY INTERFACE_LINK_LIBRARIES
    ws2_32 userenv ntdll bcrypt)
endif()

if(BUILD_TESTING)
  # clippy and rustfmt are rustup components; a distribution cargo (MSYS2's)
  # may not carry them, and then only the tests are registered.
  set(wam_rust_checks test)
  foreach(tool IN ITEMS clippy fmt)
    execute_process(COMMAND "${WAM_CARGO}" ${tool} --version
      RESULT_VARIABLE wam_tool_result OUTPUT_QUIET ERROR_QUIET)
    if(wam_tool_result EQUAL 0)
      list(APPEND wam_rust_checks ${tool})
    endif()
  endforeach()
  foreach(check IN LISTS wam_rust_checks)
    set(manifest --manifest-path "${WAM_EDITOR_RUST_DIR}/Cargo.toml")
    if(check STREQUAL "test")
      set(args test ${manifest} --locked --quiet)
    elseif(check STREQUAL "clippy")
      set(args clippy ${manifest} --locked --quiet --all-targets -- -D warnings)
    else()
      set(args fmt ${manifest} --check)
    endif()
    add_test(NAME editor_core_rust_${check}
      COMMAND ${CMAKE_COMMAND} -E env ${wam_rust_env} "${WAM_CARGO}" ${args})
    set_tests_properties(editor_core_rust_${check} PROPERTIES TIMEOUT 300)
  endforeach()
endif()
