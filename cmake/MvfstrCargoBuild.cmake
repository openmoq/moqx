# Script (cmake -P): one cargo build of the mvfstr crate, and a copy of the static library it
# produced. cargo's archive sits under a target triple when the environment or a cargo config sets
# one (CARGO_BUILD_TARGET, build.target), so the script takes its path from cargo's artifact
# messages rather than assuming one. Diagnostics still go to stderr as cargo renders them; the copy
# is written only when its content changed.
#
#   cmake -DARCHIVE=<copy> [-DEXTRA_RUSTFLAGS=<flags>]
#         [-DPROFILER_RUNTIME=<archive> -DAR=<ar> -DTARGET_DIR=<dir>]
#         -P MvfstrCargoBuild.cmake -- <cargo> <args>
#
# EXTRA_RUSTFLAGS (a list) goes to cargo in CARGO_ENCODED_RUSTFLAGS, so a flag keeps its spaces,
# after the environment's flags: those of CARGO_ENCODED_RUSTFLAGS when it is set, which cargo then
# reads instead of RUSTFLAGS, else RUSTFLAGS split as cargo splits it. Either variable makes cargo
# ignore the rustflags of cargo config files, CARGO_BUILD_RUSTFLAGS and
# CARGO_TARGET_<triple>_RUSTFLAGS, so with EXTRA_RUSTFLAGS other rustc flags come from RUSTFLAGS or
# CARGO_ENCODED_RUSTFLAGS only.
#
# PROFILER_RUNTIME (an instrumented build) is the archive of LLVM's profiler runtime the build
# links, which rustc leaves out of a staticlib: the InstrProfiling objects of the profiler_builtins
# rlib of the rustc cargo ran (RUSTC in the environment, asked in the directory cargo ran in), for
# the target cargo built for. cargo's archive names that target: it sits in <TARGET_DIR>/release
# for the host and in <TARGET_DIR>/<triple>/release for a target from the environment or a cargo
# config. The rlib's GCDAProfiling.o, LLVM's gcov writer, stays out: its __gcov_dump would stand in
# for libgcov's and write none of GCC's counters. Like the copy, the runtime archive is written
# only when its content changed.

if(NOT DEFINED ARCHIVE OR "${ARCHIVE}" STREQUAL "")
  message(FATAL_ERROR "MvfstrCargoBuild: ARCHIVE is not set")
endif()

set(_command "")
set(_after_separator FALSE)
math(EXPR _last "${CMAKE_ARGC} - 1")
foreach(_i RANGE ${_last})
  if(_after_separator)
    list(APPEND _command "${CMAKE_ARGV${_i}}")
  elseif(CMAKE_ARGV${_i} STREQUAL "--")
    set(_after_separator TRUE)
  endif()
endforeach()
if(NOT _command)
  message(FATAL_ERROR "MvfstrCargoBuild: no cargo command after --")
endif()

if(DEFINED EXTRA_RUSTFLAGS AND NOT "${EXTRA_RUSTFLAGS}" STREQUAL "")
  string(ASCII 31 _separator)
  if(DEFINED ENV{CARGO_ENCODED_RUSTFLAGS})
    set(_flags "$ENV{CARGO_ENCODED_RUSTFLAGS}")
  else()
    # cargo splits RUSTFLAGS at spaces and trims the pieces.
    string(STRIP "$ENV{RUSTFLAGS}" _flags)
    string(REGEX REPLACE "[ \t\r\n]* [ \t\r\n]*" "${_separator}" _flags "${_flags}")
  endif()
  string(REPLACE ";" "${_separator}" _extra "${EXTRA_RUSTFLAGS}")
  if(NOT _flags STREQUAL "")
    string(PREPEND _extra "${_flags}${_separator}")
  endif()
  set(ENV{CARGO_ENCODED_RUSTFLAGS} "${_extra}")
endif()

execute_process(
  COMMAND ${_command} --message-format=json-render-diagnostics
  OUTPUT_VARIABLE _messages
  RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "MvfstrCargoBuild: cargo build exited ${_rc}")
endif()

string(REGEX MATCHALL "\"[^\"]*/libmoqx_mvfstr\\.a\"" _archives "${_messages}")
list(REMOVE_DUPLICATES _archives)
list(LENGTH _archives _count)
if(NOT _count EQUAL 1)
  message(FATAL_ERROR
    "MvfstrCargoBuild: cargo reported ${_count} libmoqx_mvfstr.a artifacts, expected 1: ${_archives}")
endif()
string(REGEX REPLACE "^\"(.*)\"$" "\\1" _archive "${_archives}")
file(COPY_FILE "${_archive}" "${ARCHIVE}" ONLY_IF_DIFFERENT)

if(DEFINED PROFILER_RUNTIME AND NOT "${PROFILER_RUNTIME}" STREQUAL "")
  get_filename_component(_built_for "${_archive}" DIRECTORY)
  get_filename_component(_built_for "${_built_for}" DIRECTORY)
  file(REAL_PATH "${_built_for}" _built_for)
  file(REAL_PATH "${TARGET_DIR}" _target_dir)
  set(_target "")
  set(_for "the host")
  if(NOT _built_for STREQUAL _target_dir)
    get_filename_component(_for "${_built_for}" NAME)
    set(_target --target "${_for}")
  endif()
  set(_rustc rustc)
  if(NOT "$ENV{RUSTC}" STREQUAL "")
    set(_rustc "$ENV{RUSTC}")
  endif()
  execute_process(COMMAND "${_rustc}" --print target-libdir ${_target}
                  OUTPUT_VARIABLE _libdir OUTPUT_STRIP_TRAILING_WHITESPACE)
  file(GLOB _rlib "${_libdir}/libprofiler_builtins-*.rlib")
  list(LENGTH _rlib _count)
  if(NOT _count EQUAL 1)
    message(FATAL_ERROR
      "MvfstrCargoBuild: ${_rustc} has no single libprofiler_builtins-*.rlib in its target libdir "
      "for ${_for} ('${_libdir}'), so there is no profiler runtime to link.")
  endif()
  set(_work "${PROFILER_RUNTIME}.work")
  file(REMOVE_RECURSE "${_work}")
  file(MAKE_DIRECTORY "${_work}/members")
  execute_process(COMMAND "${AR}" x "${_rlib}" WORKING_DIRECTORY "${_work}/members"
                  RESULT_VARIABLE _rc)
  file(GLOB _objects "${_work}/members/*InstrProfiling*.o")
  if(_rc EQUAL 0 AND _objects)
    # D: no timestamps, so an unchanged runtime makes an identical archive.
    execute_process(COMMAND "${AR}" crsD "${_work}/runtime.a" ${_objects} RESULT_VARIABLE _rc)
  endif()
  if(NOT _rc EQUAL 0 OR NOT _objects)
    message(FATAL_ERROR
      "MvfstrCargoBuild: could not make the profiler runtime archive from ${_rlib}")
  endif()
  file(COPY_FILE "${_work}/runtime.a" "${PROFILER_RUNTIME}" ONLY_IF_DIFFERENT)
  file(REMOVE_RECURSE "${_work}")
endif()
