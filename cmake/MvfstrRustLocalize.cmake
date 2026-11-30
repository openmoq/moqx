# Script (cmake -P): turns cargo's mvfstr archive into the one moqx links, whose only global
# definitions are the C ABI (moqx_mvfstr_*). A Rust staticlib exports every symbol of Rust's
# runtime, including compiler_builtins' weak cbrt, fma and __udivti3; linked as is, those resolve
# references from moqx, mvfst and folly ahead of libm and libgcc, and change what the other stacks
# run. A partial link takes the members the C ABI needs, exactly as a final link would, then every
# other definition is made local, so the crate binds to its own runtime and nothing else does.
# An instrumented build (MOQX_PGO=generate) also keeps the profile's file name and format version
# global (__llvm_profile_*): LLVM's profiler runtime reads them, and has weak defaults of its own.
# Rust's prebuilt std embeds LLVM bitcode in its objects (.llvmbc, .llvmcmd), which the partial link
# concatenates into one invalid stream; ar loads the LLVM linker plugin in bfd-plugins, and older
# ones read that section and abort, so the localized object drops it and the output is checked.
#
# Inputs (-D): INPUT (cargo's archive), OUTPUT, WORK_DIR, NM, LINKER (ld), OBJCOPY, AR, READELF.

foreach(_v INPUT OUTPUT WORK_DIR NM LINKER OBJCOPY AR READELF)
  if(NOT DEFINED ${_v} OR "${${_v}}" STREQUAL "")
    message(FATAL_ERROR "MvfstrRustLocalize: ${_v} is not set")
  endif()
endforeach()

execute_process(
  COMMAND "${NM}" -P --defined-only "${INPUT}"
  OUTPUT_VARIABLE _symbols
  ERROR_QUIET
  RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "MvfstrRustLocalize: ${NM} failed on ${INPUT}")
endif()
string(REGEX MATCHALL "(^|\n)moqx_mvfstr_[A-Za-z0-9_]* [TDBR]" _abi "${_symbols}")
set(_names "")
foreach(_entry IN LISTS _abi)
  string(REGEX REPLACE "^\n?([A-Za-z0-9_]+) .*" "\\1" _name "${_entry}")
  list(APPEND _names "${_name}")
endforeach()
list(REMOVE_DUPLICATES _names)
if(NOT _names)
  message(FATAL_ERROR "MvfstrRustLocalize: ${INPUT} defines no moqx_mvfstr_* symbol")
endif()
set(_roots "")
foreach(_name IN LISTS _names)
  list(APPEND _roots -u "${_name}")
endforeach()

file(MAKE_DIRECTORY "${WORK_DIR}")
set(_linked "${WORK_DIR}/moqx_mvfstr.o")
set(_local "${WORK_DIR}/moqx_mvfstr.local.o")
set(_archive "${WORK_DIR}/libmoqx_mvfstr.a")
file(REMOVE "${_linked}" "${_local}" "${_archive}")
execute_process(
  COMMAND "${LINKER}" -r ${_roots} -o "${_linked}" "${INPUT}"
  RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "MvfstrRustLocalize: partial link of ${INPUT} failed")
endif()
execute_process(
  COMMAND "${OBJCOPY}" --wildcard "--keep-global-symbol=moqx_mvfstr_*"
          "--keep-global-symbol=__llvm_profile_*" --remove-section=.llvmbc
          --remove-section=.llvmcmd "${_linked}" "${_local}"
  RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "MvfstrRustLocalize: localizing ${_linked} failed")
endif()
execute_process(COMMAND "${AR}" rcs "${_archive}" "${_local}" RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "MvfstrRustLocalize: archiving ${_local} failed")
endif()
execute_process(
  COMMAND "${READELF}" -S -W "${_archive}"
  OUTPUT_VARIABLE _sections
  RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "MvfstrRustLocalize: ${READELF} failed on ${_archive}")
endif()
if(_sections MATCHES "\\] \\.llvm(bc|cmd) ")
  message(FATAL_ERROR
    "MvfstrRustLocalize: ${_archive} carries embedded LLVM bitcode (a .llvmbc or .llvmcmd "
    "section), which an LLVM linker plugin loaded by ar would try to read")
endif()
file(RENAME "${_archive}" "${OUTPUT}")
file(REMOVE "${_linked}" "${_local}")
