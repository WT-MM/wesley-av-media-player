# wam_add_rust_crate(<name> <crate-dir>)
#
# Builds a std-only Rust crate (crate-type "staticlib") with cargo into the
# build tree and exposes it as the INTERFACE target `wam_rust_<name>`, which a
# C/C++ target links like any library. With BUILD_TESTING it also registers
# `<name>_rust` (cargo test) and `<name>_rust_lint` (cargo fmt --check and
# cargo clippy -D warnings). Builds are --offline: a crate takes no
# dependencies outside std. One helper for every crate in the tree, so the
# toolchain lookup, target directory and deployment floor are stated once.
#
# The toolchain is cargo on PATH or in ~/.cargo/bin; CI installs the version
# pinned as WAM_RUST_VERSION in packaging/pins.env.
include_guard(GLOBAL)

find_program(WAM_CARGO cargo HINTS "$ENV{HOME}/.cargo/bin" REQUIRED)

function(wam_add_rust_crate name crate_dir)
  get_filename_component(crate_dir "${crate_dir}" ABSOLUTE)
  set(target_dir "${PROJECT_BINARY_DIR}/cargo/${name}")
  set(library "${target_dir}/release/lib${name}.a")
  set(environment "${CMAKE_COMMAND}" -E env "CARGO_TARGET_DIR=${target_dir}")
  if(APPLE)
    list(APPEND environment "MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}")
  endif()
  set(manifest "${crate_dir}/Cargo.toml")
  file(GLOB_RECURSE sources CONFIGURE_DEPENDS "${crate_dir}/src/*.rs")
  add_custom_command(OUTPUT "${library}"
    COMMAND ${environment} "${WAM_CARGO}" build --release --offline --manifest-path "${manifest}"
    DEPENDS ${sources} "${manifest}"
    COMMENT "Building the ${name} Rust crate" VERBATIM)
  add_custom_target(wam_rust_${name}_build DEPENDS "${library}")
  add_library(wam_rust_${name} INTERFACE)
  add_dependencies(wam_rust_${name} wam_rust_${name}_build)
  target_link_libraries(wam_rust_${name} INTERFACE "${library}")
  if(BUILD_TESTING)
    add_test(NAME ${name}_rust COMMAND ${environment} "${WAM_CARGO}" test --offline --manifest-path "${manifest}")
    add_test(NAME ${name}_rust_lint COMMAND ${environment} sh -c
      "'${WAM_CARGO}' fmt --check --manifest-path '${manifest}' && '${WAM_CARGO}' clippy --offline --all-targets --manifest-path '${manifest}' -- -D warnings")
  endif()
endfunction()
