# Partial-link moq-fabric and its static picoquic into one object, then hide
# every symbol except the MoqPeeringRuntime ABI. The relay already links a
# different picoquic; the two copies share a process only if their symbols
# do not collide.
#
# -r resolves cross-archive references first. Localizing before that would
# leave those references undefined, and the final link could bind them to
# moxygen's picoquic. After -r, non-COMDAT hidden globals are made local.
# COMDAT group signatures (inline and template symbols, typeinfo) stay
# weak/global: objcopy --localize-hidden turns those into local symbols, the
# final link discards the groups, and relocations are left pointing at the
# discarded sections.
#
# Arguments after -- are the runtime object, then the static archives.
# -DMOQX_COMPILER, -DMOQX_NM, -DMOQX_OUTPUT, -DMOQX_APPLE, -DMOQX_OBJCOPY.
# -DMOQX_READELF is required when MOQX_APPLE is false.
cmake_minimum_required(VERSION 3.23)

# Make GLOBAL/WEAK/UNIQUE hidden symbols local, except symbols whose section
# is a COMDAT/group member or a legacy .gnu.linkonce section. Those signatures
# must stay global so the final link can merge them.
function(moqx_localize_non_group object)
  if(NOT MOQX_READELF)
    message(FATAL_ERROR "bundle-peering: MOQX_READELF is required")
  endif()
  if(NOT MOQX_OBJCOPY)
    message(FATAL_ERROR "bundle-peering: MOQX_OBJCOPY is required")
  endif()
  set(_dump "${object}.readelf")
  execute_process(
    COMMAND "${MOQX_READELF}" -W -S -s "${object}"
    OUTPUT_FILE "${_dump}"
    COMMAND_ERROR_IS_FATAL ANY
  )
  file(STRINGS "${_dump}" _lines)
  file(REMOVE "${_dump}")
  set(_groups "")
  set(_syms "")
  set(_in_sym FALSE)
  set(_sym_lines 0)
  set(_sample "")
  foreach(_line IN LISTS _lines)
    string(REPLACE "\r" "" _line "${_line}")
    if(_line MATCHES "Symbol table")
      set(_in_sym TRUE)
      continue()
    endif()
    if(NOT _in_sym)
      if(NOT _line MATCHES "\\[[ \t]*([0-9]+)\\][ \t]+([^ \t]*)")
        continue()
      endif()
      set(_idx "${CMAKE_MATCH_1}")
      set(_name "${CMAKE_MATCH_2}")
      if(_name MATCHES "linkonce")
        list(APPEND _groups "${_idx}")
        continue()
      endif()
      # readelf -W places Flg immediately before Link, Info, and Align.
      # Scan only that field: PROGBITS contains the letter G but is a type,
      # not the group flag.
      string(REGEX MATCHALL "[^ \t]+" _words "${_line}")
      list(LENGTH _words _nwords)
      if(_nwords GREATER 3)
        math(EXPR _flg_at "${_nwords} - 4")
        list(GET _words ${_flg_at} _flg)
        if(_flg MATCHES "G")
          list(APPEND _groups "${_idx}")
        endif()
      endif()
      continue()
    endif()
    if(_line MATCHES "^[ \t]*[0-9]+:")
      math(EXPR _sym_lines "${_sym_lines} + 1")
      if(_sample STREQUAL "")
        set(_sample "${_line}")
      endif()
    endif()
    if(NOT _line MATCHES
        "^[ \t]*[0-9]+:[ \t]+[0-9a-fA-F]+[ \t]+[0-9a-fA-Fx]+[ \t]+[^ \t]+[ \t]+(GLOBAL|WEAK|UNIQUE)[ \t]+(HIDDEN|INTERNAL)[ \t]+([0-9]+)[ \t]+([^ \t]+)[ \t]*$")
      continue()
    endif()
    set(_ndx "${CMAKE_MATCH_3}")
    set(_sym "${CMAKE_MATCH_4}")
    if(_ndx IN_LIST _groups)
      continue()
    endif()
    list(APPEND _syms "${_sym}")
  endforeach()
  if(_sym_lines EQUAL 0)
    message(FATAL_ERROR
      "bundle-peering: readelf reported no symbols for ${object}")
  endif()
  if(NOT _syms)
    message(FATAL_ERROR
      "bundle-peering: no non-group hidden symbols to localize in ${object}. Sample: ${_sample}")
  endif()
  list(REMOVE_DUPLICATES _syms)
  list(LENGTH _syms _nsyms)
  set(_list "${object}.localize")
  list(JOIN _syms "\n" _text)
  file(WRITE "${_list}" "${_text}\n")
  execute_process(
    COMMAND "${MOQX_OBJCOPY}" "--localize-symbols=${_list}" "${object}"
    COMMAND_ERROR_IS_FATAL ANY
  )
  message(STATUS "bundle-peering: localized ${_nsyms} hidden symbols")
endfunction()

set(_past FALSE)
set(_runtime "")
set(_archives "")
math(EXPR _last "${CMAKE_ARGC} - 1")
foreach(_i RANGE 0 ${_last})
  set(_arg "${CMAKE_ARGV${_i}}")
  if(NOT _past)
    if(_arg STREQUAL "--")
      set(_past TRUE)
    endif()
    continue()
  endif()
  if(_runtime STREQUAL "")
    set(_runtime "${_arg}")
  else()
    list(APPEND _archives "${_arg}")
  endif()
endforeach()

if(_runtime STREQUAL "" OR NOT _archives)
  message(FATAL_ERROR "bundle-peering: expected a runtime object and static archives")
endif()
if(NOT MOQX_COMPILER OR NOT MOQX_OUTPUT)
  message(FATAL_ERROR "bundle-peering: MOQX_COMPILER and MOQX_OUTPUT are required")
endif()

# readelf/objcopy column layout is locale-dependent.
set(ENV{LC_ALL} "C")

# -fno-lto keeps this relocatable object as native code when the rest of the
# link is -flto. Hidden symbols are localized in that native symbol table.
set(_cmd "${MOQX_COMPILER}" -r -nostdlib -fno-lto -o "${MOQX_OUTPUT}" "${_runtime}")
list(APPEND _cmd ${_archives})

if(MOQX_APPLE)
  if(NOT MOQX_NM)
    message(FATAL_ERROR "bundle-peering: MOQX_NM is required")
  endif()
  execute_process(
    COMMAND "${MOQX_NM}" -m "${_runtime}"
    OUTPUT_VARIABLE _nm
    COMMAND_ERROR_IS_FATAL ANY
  )
  string(REPLACE "\n" ";" _lines "${_nm}")
  set(_keep "")
  foreach(_line IN LISTS _lines)
    string(REPLACE "\r" "" _line "${_line}")
    # Mach-O nm -m prints "(undefined) external _sym", not " undefined ".
    if(_line MATCHES "\\(undefined\\)" OR _line MATCHES " undefined "
        OR _line MATCHES " private external " OR _line MATCHES " weak ")
      continue()
    endif()
    if(_line MATCHES " external ")
      string(REGEX MATCH "[^ ]+$" _sym "${_line}")
      list(APPEND _keep "${_sym}")
    endif()
  endforeach()
  if(NOT _keep)
    message(FATAL_ERROR "bundle-peering: no exported symbols in ${_runtime}")
  endif()
  set(_keep_file "${MOQX_OUTPUT}.exports")
  list(JOIN _keep "\n" _keep_text)
  file(WRITE "${_keep_file}" "${_keep_text}\n")
  list(APPEND _cmd "-Wl,-exported_symbols_list,${_keep_file}")
endif()

execute_process(COMMAND ${_cmd} COMMAND_ERROR_IS_FATAL ANY)

if(NOT MOQX_APPLE)
  moqx_localize_non_group("${MOQX_OUTPUT}")
endif()
