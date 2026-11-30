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
# Set for other CMake files:
#   CARGO, MOQX_MVFSTR_CRATE_DIR, MOQX_MVFSTR_CARGO_TARGET_DIR (cargo's target directory),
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

# cargo builds the crate into one target directory: once without test code, the archive moqx
# links, and, when tests are built, once more with the host-probe feature, the archive of the test
# executables that call the EventBase host's test probes (test/transport/mvfstr). cargo keeps both
# builds, so neither recompiles while its sources are unchanged, but each build puts its archive at
# the same path, so the step copies the archive cargo reports out to its own
# (MvfstrCargoBuild.cmake); the test build runs after the other, never beside it.
#
# Each step always runs: cargo's fingerprints decide what to rebuild, across the crate and its
# dependencies' sources alike. The copy is a byproduct written only when its content changed, so
# Ninja reruns the steps after it only then.
set(MOQX_MVFSTR_CARGO_TARGET_DIR "${CMAKE_BINARY_DIR}/cargo-target")
function(_moqx_mvfstr_cargo_build target archive comment)
  get_filename_component(_dir "${archive}" DIRECTORY)
  file(MAKE_DIRECTORY "${_dir}")
  add_custom_target(${target} ALL
    COMMAND "${CMAKE_COMMAND}" "-DARCHIVE=${archive}"
            -P "${PROJECT_SOURCE_DIR}/cmake/MvfstrCargoBuild.cmake" --
            "${CARGO}" build --release ${MOQX_MVFSTR_CARGO_LOCK_FLAG} -j ${MOQX_CARGO_JOBS}
            --manifest-path "${MOQX_MVFSTR_CRATE_DIR}/Cargo.toml"
            --target-dir "${MOQX_MVFSTR_CARGO_TARGET_DIR}"
            ${ARGN} ${MOQX_MVFSTR_CARGO_ARGS}
    WORKING_DIRECTORY "${MOQX_MVFSTR_CRATE_DIR}"
    BYPRODUCTS "${archive}"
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
                         "cargo build of the mvfstr stack")
set(MOQX_MVFSTR_ARCHIVE "${CMAKE_BINARY_DIR}/moqx-mvfstr/libmoqx_mvfstr.a")
_moqx_mvfstr_localize(moqx_mvfstr_archive "${MOQX_MVFSTR_CARGO_ARCHIVE}"
                      "${MOQX_MVFSTR_ARCHIVE}")
add_dependencies(moqx_mvfstr_archive moqx_mvfstr_cargo)

add_library(moqx_mvfstr STATIC IMPORTED)
set_target_properties(moqx_mvfstr PROPERTIES
  IMPORTED_LOCATION "${MOQX_MVFSTR_ARCHIVE}"
  INTERFACE_INCLUDE_DIRECTORIES "${MOQX_MVFSTR_CRATE_DIR}/include"
  INTERFACE_LINK_LIBRARIES "Threads::Threads;dl;m")
add_dependencies(moqx_mvfstr moqx_mvfstr_archive)

# What links the stack: the archive without test code, except in an executable whose
# MOQX_MVFSTR_HOST_PROBE property is on, which gets the one with the host's test probes.
set(MOQX_MVFSTR_LINK moqx_mvfstr)
if(MOQX_BUILD_TESTS)
  set(MOQX_MVFSTR_PROBE_CARGO_ARCHIVE
      "${CMAKE_BINARY_DIR}/moqx-mvfstr/cargo-probe/libmoqx_mvfstr.a")
  _moqx_mvfstr_cargo_build(moqx_mvfstr_probe_cargo "${MOQX_MVFSTR_PROBE_CARGO_ARCHIVE}"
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
    INTERFACE_LINK_LIBRARIES "Threads::Threads;dl;m")
  add_dependencies(moqx_mvfstr_probes moqx_mvfstr_probe_archive)
  set(MOQX_MVFSTR_LINK
      "$<IF:$<BOOL:$<TARGET_PROPERTY:MOQX_MVFSTR_HOST_PROBE>>,moqx_mvfstr_probes,moqx_mvfstr>")
endif()

message(STATUS "mvfstr stack: on, mvfstr crates from ${_moqx_mvfstr_from}")
