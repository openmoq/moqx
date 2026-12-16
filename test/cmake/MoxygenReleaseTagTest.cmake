# Checks moqx_moxygen_pick_release_tag. Run with cmake -P.
cmake_minimum_required(VERSION 3.23)

include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/MoxygenRelease.cmake")

function(expect_tag EXPECTED)
  moqx_moxygen_pick_release_tag(_got ${ARGN})
  if(NOT _got STREQUAL "${EXPECTED}")
    message(FATAL_ERROR "tags '${ARGN}': expected '${EXPECTED}', got '${_got}'")
  endif()
endfunction()

expect_tag("v0.4.0" snapshot-0123456789ab v0.4.0)
expect_tag("snapshot-0123456789ab" snapshot-0123456789ab)
# A label that sorts first must not win: its -latest pointer has no assets.
expect_tag("snapshot-0123456789ab" snapshot-2026-demo-latest snapshot-0123456789ab)
expect_tag("" snapshot-latest)
expect_tag("")
