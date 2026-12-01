# wam_add_rust_crate(<name> <crate-dir>)
#
# Builds a Rust crate (crate-type "staticlib", library name <name>)
# with cargo into the build tree and exposes it as the INTERFACE target
# `wam_rust_<name>`, which a C/C++ target links like any library. With
# BUILD_TESTING it also registers `<name>_rust` (cargo test) and
# `<name>_rust_lint` (cargo fmt --check and cargo clippy -D warnings, when the
# toolchain has those components). Builds are --offline (and --locked when the
# crate has a Cargo.lock). Crates with external dependencies supply a
# checked-in vendor directory and Cargo source replacement. One
# helper for every crate in the tree -- the editor core (src/editor/rust) and
# WAMKit's (feat/wamkit-buildout) -- so the toolchain lookup, target
# directory, profile, architecture and deployment floor are stated once.
#
# The toolchain is cargo on PATH, in $CARGO_HOME/bin or ~/.cargo/bin; CI
# installs the version pinned as WAM_RUST_VERSION in packaging/pins.env
# (MSYS2's UCRT64 rust on Windows, whose GNU target links with that gcc).
include_guard(GLOBAL)

find_program(WAM_CARGO cargo HINTS "$ENV{CARGO_HOME}/bin" "$ENV{HOME}/.cargo/bin"
  DOC "cargo, for the std-only Rust crates (cmake/RustCrate.cmake)")
if(NOT WAM_CARGO)
  message(FATAL_ERROR
    "cargo was not found. WAM builds std-only Rust crates (the timeline "
    "editor's core, WAMKit's); install Rust ${WAM_RUST_VERSION} from "
    "https://rustup.rs (or set WAM_CARGO) and re-run CMake.")
endif()

# Release unless the build is explicitly a debug one.
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
  set(WAM_RUST_PROFILE debug)
  set(WAM_RUST_PROFILE_FLAG "")
else()
  set(WAM_RUST_PROFILE release)
  set(WAM_RUST_PROFILE_FLAG --release)
endif()
# One architecture at a time; a universal build would need a lipo step.
set(WAM_RUST_TRIPLE "")
if(APPLE)
  list(LENGTH CMAKE_OSX_ARCHITECTURES wam_rust_arch_count)
  if(wam_rust_arch_count GREATER 1)
    message(FATAL_ERROR "Rust crates build one architecture at a time; "
      "CMAKE_OSX_ARCHITECTURES=${CMAKE_OSX_ARCHITECTURES} would need a lipo step.")
  elseif(CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
    set(WAM_RUST_TRIPLE aarch64-apple-darwin)
  elseif(CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64")
    set(WAM_RUST_TRIPLE x86_64-apple-darwin)
  endif()
endif()
# Lint components are rustup's; a distribution cargo may lack them.
set(WAM_RUST_LINT ON)
foreach(wam_rust_tool IN ITEMS clippy fmt)
  execute_process(COMMAND "${WAM_CARGO}" ${wam_rust_tool} --version
    RESULT_VARIABLE wam_rust_tool_result OUTPUT_QUIET ERROR_QUIET)
  if(NOT wam_rust_tool_result EQUAL 0)
    set(WAM_RUST_LINT OFF)
  endif()
endforeach()

function(wam_add_rust_crate name crate_dir)
  get_filename_component(crate_dir "${crate_dir}" ABSOLUTE)
  set(target_dir "${PROJECT_BINARY_DIR}/cargo/${name}")
  set(out_dir "${target_dir}")
  set(target_flag "")
  if(WAM_RUST_TRIPLE)
    string(APPEND out_dir "/${WAM_RUST_TRIPLE}")
    set(target_flag --target ${WAM_RUST_TRIPLE})
  endif()
  set(library "${out_dir}/${WAM_RUST_PROFILE}/${CMAKE_STATIC_LIBRARY_PREFIX}${name}${CMAKE_STATIC_LIBRARY_SUFFIX}")
  set(environment "${CMAKE_COMMAND}" -E env "CARGO_TARGET_DIR=${target_dir}")
  if(APPLE AND CMAKE_OSX_DEPLOYMENT_TARGET)
    list(APPEND environment "MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}")
  endif()
  set(manifest "${crate_dir}/Cargo.toml")
  set(flags --offline)
  set(depends ${manifest})
  if(EXISTS "${crate_dir}/.cargo/config.toml")
    list(APPEND depends "${crate_dir}/.cargo/config.toml")
  endif()
  if(EXISTS "${crate_dir}/Cargo.lock")
    list(APPEND flags --locked)
    list(APPEND depends "${crate_dir}/Cargo.lock")
  endif()
  file(GLOB_RECURSE sources CONFIGURE_DEPENDS "${crate_dir}/src/*.rs")
  add_custom_command(OUTPUT "${library}"
    COMMAND ${environment} "${WAM_CARGO}" build --quiet ${flags} ${WAM_RUST_PROFILE_FLAG} ${target_flag}
      --manifest-path "${manifest}"
    DEPENDS ${sources} ${depends}
    WORKING_DIRECTORY "${crate_dir}"
    COMMENT "Building the ${name} Rust crate" VERBATIM)
  add_custom_target(wam_rust_${name}_build DEPENDS "${library}")
  add_library(wam_rust_${name} INTERFACE)
  add_dependencies(wam_rust_${name} wam_rust_${name}_build)
  target_link_libraries(wam_rust_${name} INTERFACE "${library}")
  if(WIN32)
    # What a Rust staticlib needs from the system on Windows.
    target_link_libraries(wam_rust_${name} INTERFACE ws2_32 userenv ntdll bcrypt)
  endif()
  if(EXISTS "${crate_dir}/include")
    target_include_directories(wam_rust_${name} INTERFACE "${crate_dir}/include")
  endif()
  if(BUILD_TESTING)
    add_test(NAME ${name}_rust COMMAND ${environment} "${WAM_CARGO}" test --quiet ${flags} --manifest-path "${manifest}")
    set_tests_properties(${name}_rust PROPERTIES TIMEOUT 600 WORKING_DIRECTORY "${crate_dir}")
    if(WAM_RUST_LINT)
      string(JOIN " " shell_flags ${flags})
      add_test(NAME ${name}_rust_lint COMMAND ${environment} sh -c
        "'${WAM_CARGO}' fmt --check --manifest-path '${manifest}' && '${WAM_CARGO}' clippy --quiet ${shell_flags} --all-targets --manifest-path '${manifest}' -- -D warnings")
      set_tests_properties(${name}_rust_lint PROPERTIES TIMEOUT 600 WORKING_DIRECTORY "${crate_dir}")
    endif()
  endif()
endfunction()
