# The mvfstr QUIC stack: the Rust staticlib in rust/moqx-mvfstr, built by cargo, as the IMPORTED
# target moqx_mvfstr, and with tests on also as moqx_mvfstr_probes, the same crate with
# the EventBase host's test probes, which only test executables link. With MOQX_WITH_MVFSTR off
# this file defines the option and nothing else, so the target and source list is the stock one
# and cargo is not needed. With it on, configure stops on systems other than Linux, where the
# stack does not build.
#
# The crate takes mvfstr by git from the mvfst repository at the commit its Cargo.toml pins, and
# the committed Cargo.lock is that resolution, so a build from the git sources runs every cargo
# command on the crate with --locked. A source override (MOQX_MVFSTR_SOURCE or
# MOQX_MVFSTR_ROXYGEN_SOURCE) replaces the git crates with a checkout's through `--config patch...`
# arguments and drops --locked; it resolves into a copy of the committed lock in the build tree
# (resolver.lockfile-path, honoured from cargo 1.97 on, which an override therefore needs), so the
# committed lock stays as it is.
#
# Cache variables (option on):
#   MOQX_MVFSTR_SOURCE          optional, for development: an mvfst checkout whose mvfstr crates
#                               (mvfstr/crates/<name>) replace the pinned git ones. Empty by
#                               default (the pinned git source).
#   MOQX_MVFSTR_ROXYGEN_SOURCE  optional: a Roxygen checkout at the locked commit that replaces
#                               Roxygen's git source, to build against a Roxygen checkout (cargo
#                               still reads Roxygen's git source while it resolves). Empty by
#                               default.
#   MOQX_CARGO_JOBS             cargo -j (default: the environment's CARGO_BUILD_JOBS, else its
#                               CMAKE_BUILD_PARALLEL_LEVEL, else 8).
# MOQX_LTO and MOQX_PGO (cmake/PgoFlags.cmake) apply to the crate too: see "LTO and PGO" below.
# Set for other CMake files:
#   CARGO, RUSTC (the rustc cargo runs; PGO builds pass it to cargo), MOQX_MVFSTR_CRATE_DIR,
#   MOQX_MVFSTR_CARGO_TARGET_DIR (cargo's target directory),
#   MOQX_MVFSTR_CARGO_ARCHIVE (cargo's archive, without test code),
#   MOQX_MVFSTR_ARCHIVE (the archive moqx links: cargo's with only the C ABI global, see
#   MvfstrRustLocalize.cmake), with tests on MOQX_MVFSTR_PROBE_CARGO_ARCHIVE and
#   MOQX_MVFSTR_PROBE_ARCHIVE (the same two with the test probes),
#   MOQX_MVFSTR_LINK, what a library links for the stack (moqx_mvfstr, or
#   moqx_mvfstr_probes in an executable whose MOQX_MVFSTR_HOST_PROBE property is on),
#   MOQX_MVFSTR_CARGO_LOCK_FLAG, the lock flag every cargo command on the crate takes (--locked
#   without a source override, empty with one), and MOQX_MVFSTR_CARGO_ARGS, the other arguments a
#   source override adds to each (the `--config patch...` arguments and the lock copy's
#   resolver.lockfile-path; empty without one).

option(MOQX_WITH_MVFSTR "Build the mvfstr QUIC stack (quic_stack: mvfstr); needs cargo" OFF)
if(NOT MOQX_WITH_MVFSTR)
  return()
endif()
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR
    "MOQX_WITH_MVFSTR=ON on ${CMAKE_SYSTEM_NAME}: the mvfstr stack builds on Linux only.")
endif()

set(MOQX_MVFSTR_SOURCE "" CACHE PATH
    "Optional mvfst checkout whose mvfstr crates replace the pinned git ones (empty: git source)")
set(MOQX_MVFSTR_ROXYGEN_SOURCE "" CACHE PATH
    "Roxygen checkout at the locked commit replacing Roxygen's git source (empty: fetch it)")
# The environment's job cap (CARGO_BUILD_JOBS, else CMAKE_BUILD_PARALLEL_LEVEL) when there is one,
# else 8.
if(DEFINED ENV{CARGO_BUILD_JOBS} AND NOT "$ENV{CARGO_BUILD_JOBS}" STREQUAL "")
  set(_moqx_cargo_jobs "$ENV{CARGO_BUILD_JOBS}")
elseif(DEFINED ENV{CMAKE_BUILD_PARALLEL_LEVEL} AND NOT "$ENV{CMAKE_BUILD_PARALLEL_LEVEL}" STREQUAL "")
  set(_moqx_cargo_jobs "$ENV{CMAKE_BUILD_PARALLEL_LEVEL}")
else()
  set(_moqx_cargo_jobs 8)
endif()
set(MOQX_CARGO_JOBS "${_moqx_cargo_jobs}" CACHE STRING "Parallel jobs of the mvfstr crate's cargo build")

find_program(CARGO cargo REQUIRED)
# The rustc cargo runs: the environment's RUSTC, else its CARGO_BUILD_RUSTC, as cargo reads them,
# else the one beside cargo.
set(_moqx_rustc rustc)
foreach(_var RUSTC CARGO_BUILD_RUSTC)
  if(NOT "$ENV{${_var}}" STREQUAL "")
    set(_moqx_rustc "$ENV{${_var}}")
    break()
  endif()
endforeach()
get_filename_component(_moqx_cargo_dir "${CARGO}" DIRECTORY)
find_program(RUSTC "${_moqx_rustc}" HINTS "${_moqx_cargo_dir}")
find_package(Threads REQUIRED)
foreach(_tool CMAKE_NM CMAKE_LINKER CMAKE_OBJCOPY CMAKE_AR CMAKE_READELF)
  if(NOT ${_tool})
    message(FATAL_ERROR "MOQX_WITH_MVFSTR=ON needs ${_tool} (binutils) to localize the mvfstr archive")
  endif()
endforeach()

# The git URL and rev of the crate's mvfstr dependencies, for the status line and the patch keys
# (cargo applies a patch only under the exact URL the dependency names).
set(MOQX_MVFSTR_CRATE_DIR "${PROJECT_SOURCE_DIR}/rust/moqx-mvfstr")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${MOQX_MVFSTR_CRATE_DIR}/Cargo.toml")
file(STRINGS "${MOQX_MVFSTR_CRATE_DIR}/Cargo.toml" _moqx_mvfstr_dep REGEX "^mvfstr_driver = ")
if(NOT _moqx_mvfstr_dep MATCHES "git = \"([^\"]+)\"")
  message(FATAL_ERROR "${MOQX_MVFSTR_CRATE_DIR}/Cargo.toml names no git source for mvfstr_driver")
endif()
set(_moqx_mvfstr_git "${CMAKE_MATCH_1}")
if(NOT _moqx_mvfstr_dep MATCHES "rev = \"([^\"]+)\"")
  message(FATAL_ERROR "${MOQX_MVFSTR_CRATE_DIR}/Cargo.toml names no rev for mvfstr_driver")
endif()
set(_moqx_mvfstr_rev "${CMAKE_MATCH_1}")

# A TOML basic string of `value`, for the `--config` arguments.
function(_moqx_toml_string out value)
  string(REPLACE "\\" "\\\\" value "${value}")
  string(REPLACE "\"" "\\\"" value "${value}")
  set(${out} "\"${value}\"" PARENT_SCOPE)
endfunction()

set(MOQX_MVFSTR_CARGO_LOCK_FLAG --locked)
set(MOQX_MVFSTR_CARGO_ARGS "")
set(_moqx_mvfstr_from "${_moqx_mvfstr_git} at ${_moqx_mvfstr_rev}")
if(MOQX_MVFSTR_SOURCE OR MOQX_MVFSTR_ROXYGEN_SOURCE)
  # Older cargo ignores resolver.lockfile-path and would write the overridden resolution into the
  # committed lock. Asked in the crate's directory, where the build runs cargo, so a toolchain
  # override there applies.
  execute_process(COMMAND "${CARGO}" --version OUTPUT_VARIABLE _moqx_cargo_version
                  WORKING_DIRECTORY "${MOQX_MVFSTR_CRATE_DIR}"
                  ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
  set(_moqx_cargo_release 0)
  if(_moqx_cargo_version MATCHES "^cargo ([0-9]+\\.[0-9]+\\.[0-9]+)")
    set(_moqx_cargo_release "${CMAKE_MATCH_1}")
  endif()
  if(_moqx_cargo_release VERSION_LESS 1.97)
    message(FATAL_ERROR
      "MOQX_MVFSTR_SOURCE and MOQX_MVFSTR_ROXYGEN_SOURCE need cargo 1.97 or newer, which resolves "
      "into the build tree's copy of Cargo.lock (resolver.lockfile-path); ${CARGO} is "
      "'${_moqx_cargo_version}'.")
  endif()
  set(MOQX_MVFSTR_CARGO_LOCK_FLAG "")
  if(MOQX_MVFSTR_SOURCE)
    file(REAL_PATH "${MOQX_MVFSTR_SOURCE}" _moqx_mvfst)
    foreach(_crate driver io proto tls)
      set(_dir "${_moqx_mvfst}/mvfstr/crates/${_crate}")
      if(NOT EXISTS "${_dir}/Cargo.toml")
        message(FATAL_ERROR
          "MOQX_MVFSTR_SOURCE=${MOQX_MVFSTR_SOURCE} has no mvfstr crate at ${_dir}")
      endif()
      _moqx_toml_string(_path "${_dir}")
      list(APPEND MOQX_MVFSTR_CARGO_ARGS --config
           "patch.\"${_moqx_mvfstr_git}\".mvfstr_${_crate}.path=${_path}")
    endforeach()
    set(_moqx_mvfstr_from "${_moqx_mvfst} (MOQX_MVFSTR_SOURCE)")
  endif()
  if(MOQX_MVFSTR_ROXYGEN_SOURCE)
    file(REAL_PATH "${MOQX_MVFSTR_ROXYGEN_SOURCE}" _moqx_roxygen)
    foreach(_crate runtime bufqueue)
      set(_dir "${_moqx_roxygen}/${_crate}")
      if(NOT EXISTS "${_dir}/Cargo.toml")
        message(FATAL_ERROR
          "MOQX_MVFSTR_ROXYGEN_SOURCE=${MOQX_MVFSTR_ROXYGEN_SOURCE} has no crate at ${_dir}")
      endif()
      _moqx_toml_string(_path "${_dir}")
      list(APPEND MOQX_MVFSTR_CARGO_ARGS --config
           "patch.\"https://github.com/facebookincubator/roxygen.git\".ferroxygen_${_crate}.path=${_path}")
    endforeach()
  endif()
  # Each configure seeds the copy from the committed lock again.
  set(_moqx_lock_copy "${CMAKE_BINARY_DIR}/moqx-mvfstr/Cargo.lock")
  configure_file("${MOQX_MVFSTR_CRATE_DIR}/Cargo.lock" "${_moqx_lock_copy}" COPYONLY)
  _moqx_toml_string(_path "${_moqx_lock_copy}")
  list(APPEND MOQX_MVFSTR_CARGO_ARGS --config "resolver.lockfile-path=${_path}")
endif()

# LTO and PGO. MOQX_LTO overrides the crate's release profile with fat LTO in one codegen unit, so
# LLVM optimizes the crate graph, standard library included, as one module. cargo runs LTO only on
# a target whose crate types all allow it, which the crate's rlib (for its integration tests) does
# not, so with MOQX_LTO the build asks cargo for the staticlib alone. GCC reads no LLVM bitcode:
# nothing is optimized across the C++ and Rust code. MOQX_PGO adds profile flags for every crate
# after the environment's rustflags (MvfstrCargoBuild.cmake): the generate pass writes LLVM raw
# profiles under <MOQX_PGO_DIR>/rust, scripts/pgo/train.sh merges them into mvfstr.profdata there,
# and the use pass reads that. A profile matches code split into the same units, so both passes
# take the same MOQX_LTO, as for the C++ code. Both passes run cargo with RUSTC set to the rustc
# found above, which outranks a build.rustc in a cargo config file and any RUSTC of the build's
# environment, so the compiler is the one train.sh takes llvm-profdata from, and the one whose
# profiler runtime the generate pass links.
set(_moqx_mvfstr_cargo_env "")
set(_moqx_mvfstr_cargo_command build)
if(MOQX_LTO)
  list(APPEND _moqx_mvfstr_cargo_env CARGO_PROFILE_RELEASE_LTO=fat
       CARGO_PROFILE_RELEASE_CODEGEN_UNITS=1)
  set(_moqx_mvfstr_cargo_command rustc --lib --crate-type staticlib)
endif()
if(NOT MOQX_PGO STREQUAL "off")
  if(NOT RUSTC)
    message(FATAL_ERROR "MOQX_PGO=${MOQX_PGO} with the mvfstr stack needs rustc")
  endif()
  list(APPEND _moqx_mvfstr_cargo_env "RUSTC=${RUSTC}")
endif()
if(_moqx_mvfstr_cargo_env)
  list(PREPEND _moqx_mvfstr_cargo_env "${CMAKE_COMMAND}" -E env)
endif()
set(_moqx_mvfstr_rustflags "")
set(_moqx_mvfstr_runtime "")
set(_moqx_mvfstr_interface Threads::Threads dl m)
if(MOQX_PGO STREQUAL "generate")
  # Counters update atomically, as the C++ code's do (-fprofile-update=atomic): the stack's worker
  # threads share hot functions.
  set(_moqx_mvfstr_rustflags "-Cprofile-generate=${MOQX_PGO_DIR}/rust"
      -Cllvm-args=-instrprof-atomic-counter-update-all)
  # rustc leaves its profiler runtime out of a staticlib, so moqx links the toolchain's own, which
  # the cargo step makes from the rustc it ran, for the target it built for
  # (MvfstrCargoBuild.cmake). Forcing __llvm_profile_runtime in pulls the member that writes the
  # profile at exit, and with it the writer that src/main.cpp calls.
  set(_moqx_mvfstr_runtime
      "${CMAKE_BINARY_DIR}/moqx-mvfstr/profiler-runtime/libmoqx_mvfstr_profiler_runtime.a")
  list(APPEND _moqx_mvfstr_interface -Wl,--undefined=__llvm_profile_runtime
       "${_moqx_mvfstr_runtime}")
elseif(MOQX_PGO STREQUAL "use")
  set(_moqx_rust_profile "${MOQX_PGO_DIR}/rust/mvfstr.profdata")
  if(NOT EXISTS "${_moqx_rust_profile}")
    message(FATAL_ERROR
      "MOQX_PGO=use with the mvfstr stack needs the Rust profile ${_moqx_rust_profile}, which "
      "scripts/pgo/train.sh merges from the generate pass's raw profiles with llvm-profdata.")
  endif()
  # LLVM marks code the training never ran cold; -pgso=false keeps it from being optimized for
  # size, as -fprofile-partial-training keeps such C++ code at -O3 (the cold mark stays).
  set(_moqx_mvfstr_rustflags "-Cprofile-use=${_moqx_rust_profile}" -Cllvm-args=-pgso=false)
endif()
# The flags reach MvfstrCargoBuild.cmake as one list argument.
string(REPLACE ";" "$<SEMICOLON>" _moqx_mvfstr_rustflags "${_moqx_mvfstr_rustflags}")

# cargo builds the crate into one target directory: once without test code, the archive moqx
# links, and, when tests are built, once more with the host-probe feature, the archive of the test
# executables that call the EventBase host's test probes (test/transport/mvfstr). cargo keeps both
# builds, so neither recompiles while its sources are unchanged, but each build puts its archive at
# the same path, so the step copies the archive cargo reports out to its own
# (MvfstrCargoBuild.cmake); the test build runs after the other, never beside it. In a generate
# build the first step also makes the profiler runtime archive.
#
# Each step always runs: cargo's fingerprints decide what to rebuild, across the crate and its
# dependencies' sources alike. The copies are byproducts written only when their content changed,
# so Ninja reruns the steps after them only then.
set(MOQX_MVFSTR_CARGO_TARGET_DIR "${CMAKE_BINARY_DIR}/cargo-target")
function(_moqx_mvfstr_cargo_build target archive runtime comment)
  get_filename_component(_dir "${archive}" DIRECTORY)
  file(MAKE_DIRECTORY "${_dir}")
  set(_runtime_args "")
  if(runtime)
    set(_runtime_args "-DPROFILER_RUNTIME=${runtime}" "-DAR=${CMAKE_AR}"
        "-DTARGET_DIR=${MOQX_MVFSTR_CARGO_TARGET_DIR}")
  endif()
  add_custom_target(${target} ALL
    COMMAND ${_moqx_mvfstr_cargo_env} "${CMAKE_COMMAND}" "-DARCHIVE=${archive}"
            "-DEXTRA_RUSTFLAGS=${_moqx_mvfstr_rustflags}" ${_runtime_args}
            -P "${PROJECT_SOURCE_DIR}/cmake/MvfstrCargoBuild.cmake" --
            "${CARGO}" ${_moqx_mvfstr_cargo_command} --release ${MOQX_MVFSTR_CARGO_LOCK_FLAG}
            -j ${MOQX_CARGO_JOBS}
            --manifest-path "${MOQX_MVFSTR_CRATE_DIR}/Cargo.toml"
            --target-dir "${MOQX_MVFSTR_CARGO_TARGET_DIR}"
            ${ARGN} ${MOQX_MVFSTR_CARGO_ARGS}
    WORKING_DIRECTORY "${MOQX_MVFSTR_CRATE_DIR}"
    BYPRODUCTS "${archive}" ${runtime}
    COMMENT "${comment}"
    VERBATIM)
endfunction()

# The archive that links: only the C ABI stays global (MvfstrRustLocalize.cmake).
function(_moqx_mvfstr_localize target input output)
  get_filename_component(_dir "${output}" DIRECTORY)
  add_custom_command(
    OUTPUT "${output}"
    COMMAND "${CMAKE_COMMAND}" "-DINPUT=${input}" "-DOUTPUT=${output}" "-DWORK_DIR=${_dir}/work"
            "-DNM=${CMAKE_NM}" "-DLINKER=${CMAKE_LINKER}" "-DOBJCOPY=${CMAKE_OBJCOPY}"
            "-DAR=${CMAKE_AR}" "-DREADELF=${CMAKE_READELF}"
            -P "${PROJECT_SOURCE_DIR}/cmake/MvfstrRustLocalize.cmake"
    DEPENDS "${input}" "${PROJECT_SOURCE_DIR}/cmake/MvfstrRustLocalize.cmake"
    COMMENT "Localizing the non-ABI symbols of ${input}"
    VERBATIM)
  add_custom_target(${target} DEPENDS "${output}")
endfunction()

set(MOQX_MVFSTR_CARGO_ARCHIVE "${CMAKE_BINARY_DIR}/moqx-mvfstr/cargo/libmoqx_mvfstr.a")
_moqx_mvfstr_cargo_build(moqx_mvfstr_cargo "${MOQX_MVFSTR_CARGO_ARCHIVE}"
                         "${_moqx_mvfstr_runtime}" "cargo build of the mvfstr stack")
set(MOQX_MVFSTR_ARCHIVE "${CMAKE_BINARY_DIR}/moqx-mvfstr/libmoqx_mvfstr.a")
_moqx_mvfstr_localize(moqx_mvfstr_archive "${MOQX_MVFSTR_CARGO_ARCHIVE}"
                      "${MOQX_MVFSTR_ARCHIVE}")
add_dependencies(moqx_mvfstr_archive moqx_mvfstr_cargo)

add_library(moqx_mvfstr STATIC IMPORTED)
set_target_properties(moqx_mvfstr PROPERTIES
  IMPORTED_LOCATION "${MOQX_MVFSTR_ARCHIVE}"
  INTERFACE_INCLUDE_DIRECTORIES "${MOQX_MVFSTR_CRATE_DIR}/include"
  INTERFACE_LINK_LIBRARIES "${_moqx_mvfstr_interface}")
add_dependencies(moqx_mvfstr moqx_mvfstr_archive)

# What links the stack: the archive without test code, except in an executable whose
# MOQX_MVFSTR_HOST_PROBE property is on, which gets the one with the host's test probes.
set(MOQX_MVFSTR_LINK moqx_mvfstr)
if(MOQX_BUILD_TESTS)
  set(MOQX_MVFSTR_PROBE_CARGO_ARCHIVE
      "${CMAKE_BINARY_DIR}/moqx-mvfstr/cargo-probe/libmoqx_mvfstr.a")
  _moqx_mvfstr_cargo_build(moqx_mvfstr_probe_cargo "${MOQX_MVFSTR_PROBE_CARGO_ARCHIVE}" ""
                           "cargo build of the mvfstr stack with its test probes"
                           --features host-probe)
  add_dependencies(moqx_mvfstr_probe_cargo moqx_mvfstr_cargo)
  set(MOQX_MVFSTR_PROBE_ARCHIVE "${CMAKE_BINARY_DIR}/moqx-mvfstr/probe/libmoqx_mvfstr.a")
  _moqx_mvfstr_localize(moqx_mvfstr_probe_archive "${MOQX_MVFSTR_PROBE_CARGO_ARCHIVE}"
                        "${MOQX_MVFSTR_PROBE_ARCHIVE}")
  add_dependencies(moqx_mvfstr_probe_archive moqx_mvfstr_probe_cargo)

  add_library(moqx_mvfstr_probes STATIC IMPORTED)
  set_target_properties(moqx_mvfstr_probes PROPERTIES
    IMPORTED_LOCATION "${MOQX_MVFSTR_PROBE_ARCHIVE}"
    INTERFACE_INCLUDE_DIRECTORIES "${MOQX_MVFSTR_CRATE_DIR}/include"
    INTERFACE_LINK_LIBRARIES "${_moqx_mvfstr_interface}")
  add_dependencies(moqx_mvfstr_probes moqx_mvfstr_probe_archive)
  set(MOQX_MVFSTR_LINK
      "$<IF:$<BOOL:$<TARGET_PROPERTY:MOQX_MVFSTR_HOST_PROBE>>,moqx_mvfstr_probes,moqx_mvfstr>")
endif()

message(STATUS "mvfstr stack: on, mvfstr crates from ${_moqx_mvfstr_from}")
