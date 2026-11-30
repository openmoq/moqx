# Script (cmake -P): one cargo build of the mvfstr crate, and a copy of the static library it
# produced. cargo's archive sits under a target triple when the environment or a cargo config sets
# one (CARGO_BUILD_TARGET, build.target), so the script takes its path from cargo's artifact
# messages rather than assuming one. Diagnostics still go to stderr as cargo renders them; the copy
# is written only when its content changed.
#
#   cmake -DARCHIVE=<copy> -P MvfstrCargoBuild.cmake -- <cargo> build <arguments...>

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
