# Tests of the mvfstr stack (rust/moqx-mvfstr, cmake/MvfstrRust.cmake). Added from
# test/CMakeLists.txt only when MOQX_WITH_MVFSTR is on, so an option-off build registers none.
#
# What these tests read from cmake/MvfstrRust.cmake:
#   moqx_mvfstr         the IMPORTED staticlib target, without test code
#   MOQX_MVFSTR_HOST_PROBE   the target property that gives an executable linking
#                            moqx_mvfstr_transport the archive with the host's test probes
#   MOQX_MVFSTR_SOURCE       the mvfst checkout whose mvfstr crates replace the git source, for
#                            development; empty for a build from the git source
#   MOQX_MVFSTR_ROXYGEN_SOURCE  the Roxygen checkout that replaces Roxygen's git source; empty
#                               otherwise
#   MOQX_MVFSTR_CARGO_LOCK_FLAG  --locked without a source override, empty with one
#   MOQX_MVFSTR_CARGO_ARGS   every other cargo argument a source override needs (`--config ...`):
#                            empty without one; the same ones the cargo build target passes
#   CARGO                    the cargo executable (found here if MvfstrRust.cmake did not set it)
#   RUSTC                    the rustc cargo runs, whose profiler runtime a MOQX_PGO=generate
#                            build links
# and MOQX_MVFSTR_REFERENCE_LOCK, the mvfstr lock that the build target mvfstr_lock_sync compares
# the crate's lock with (when empty: the one in MOQX_MVFSTR_SOURCE, or without an override the one
# at the pinned commit, which the check finds through cargo metadata in the build's CARGO_HOME).

set(_crate "${PROJECT_SOURCE_DIR}/rust/moqx-mvfstr")

# C++ mirror of the C ABI record layouts: a layout drift fails this object's compile, which is part
# of the ordinary build.
add_library(mvfstr_abi_layout OBJECT AbiLayout.cpp)
target_include_directories(mvfstr_abi_layout PRIVATE "${_crate}/include")
target_link_libraries(mvfstr_abi_layout PRIVATE moqx_warnings)

# On the header side, a reordering of record fields that keeps sizes fails the ordinary build:
# every swap of two adjacent fields of a header record fails to compile as C and as C++.
set(_drift "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/abi_drift.py")
add_test(
  NAME mvfstr_abi_drift_header
  COMMAND
    ${_drift} header --header "${_crate}/include/moqx_mvfstr.h" --cxx "${CMAKE_CXX_COMPILER}"
    --cc "${CMAKE_C_COMPILER}" --work "${CMAKE_CURRENT_BINARY_DIR}/abi-drift-header"
)

# The staticlib links into a C++ executable and its version function answers.
add_executable(mvfstr_link LinkTest.cpp)
target_include_directories(mvfstr_link PRIVATE "${_crate}/include")
target_link_libraries(mvfstr_link PRIVATE moqx_mvfstr moqx_warnings)
add_test(NAME mvfstr_link COMMAND mvfstr_link)
set_tests_properties(mvfstr_abi_drift_header mvfstr_link PROPERTIES TIMEOUT ${MOQX_TEST_TIMEOUT})

# Cargo graph and lock checks. The ctest is the one that guards the build: the graph links a single
# Roxygen runtime. mvfstr_lock_sync, a build target that neither `all` nor ctest runs, checks that
# the crate's lock follows mvfstr's own: moqx may bump a dependency that mvfst has not, and the
# other way round. scripts/dev/bump-mvfstr.py, which moves the mvfst pin, writes a lock that keeps
# to it; the target is for checking a lock edited by hand.
if(NOT CARGO)
  find_program(MOQX_MVFSTR_TEST_CARGO cargo)
  set(_cargo "${MOQX_MVFSTR_TEST_CARGO}")
else()
  set(_cargo "${CARGO}")
endif()
set(MOQX_MVFSTR_REFERENCE_LOCK
    ""
    CACHE FILEPATH "mvfstr lock to check the crate's lock against (empty: default)"
)
# The default, the lock in MOQX_MVFSTR_SOURCE, is derived at every configure, so it follows a new
# MOQX_MVFSTR_SOURCE. Without either, the check finds the pinned commit's lock itself.
if(MOQX_MVFSTR_REFERENCE_LOCK)
  set(_reference_arg --reference "${MOQX_MVFSTR_REFERENCE_LOCK}")
elseif(MOQX_MVFSTR_SOURCE)
  set(_reference_arg --reference "${MOQX_MVFSTR_SOURCE}/mvfstr/Cargo.lock")
else()
  set(_reference_arg "")
endif()
set(_checks "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/cargo_checks.py")
set(_mvfst_arg "")
if(MOQX_MVFSTR_SOURCE)
  set(_mvfst_arg --mvfstr-source "${MOQX_MVFSTR_SOURCE}")
endif()
set(_roxygen_arg "")
if(MOQX_MVFSTR_ROXYGEN_SOURCE)
  set(_roxygen_arg --roxygen-path "${MOQX_MVFSTR_ROXYGEN_SOURCE}")
endif()
# The cargo arguments of the build's cargo commands.
set(_cargo_args ${MOQX_MVFSTR_CARGO_LOCK_FLAG} ${MOQX_MVFSTR_CARGO_ARGS})

add_test(
  NAME mvfstr_single_roxygen
  COMMAND
    ${_checks} single-roxygen --cargo "${_cargo}" --manifest "${_crate}/Cargo.toml" ${_mvfst_arg}
    ${_roxygen_arg} -- ${_cargo_args}
  WORKING_DIRECTORY "${_crate}"
)
# The Rust check pairs the mirror's fields with the header's by name, in order: a mirror reordered
# or renamed together with its const asserts passes cargo, so the pairing must catch it.
add_test(
  NAME mvfstr_abi_drift_rust_names
  COMMAND
    "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/abi_drift_names_test.py" --drift
    "${CMAKE_CURRENT_SOURCE_DIR}/abi_drift.py" --header "${_crate}/include/moqx_mvfstr.h"
    --crate "${_crate}" --work "${CMAKE_CURRENT_BINARY_DIR}/abi-drift-rust-names"
)
# In both modes the drift script leaves the caller's files in --work alone.
add_test(
  NAME mvfstr_abi_drift_work
  COMMAND
    "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/abi_drift_work_test.py" --drift
    "${CMAKE_CURRENT_SOURCE_DIR}/abi_drift.py" --header "${_crate}/include/moqx_mvfstr.h"
    --crate "${_crate}" --cxx "${CMAKE_CXX_COMPILER}" --cc "${CMAKE_C_COMPILER}" --work
    "${CMAKE_CURRENT_BINARY_DIR}/abi-drift-work"
)
set_tests_properties(
  mvfstr_single_roxygen mvfstr_abi_drift_rust_names mvfstr_abi_drift_work
  PROPERTIES TIMEOUT ${MOQX_TEST_TIMEOUT}
)
# On the Rust side, every swap of two adjacent fields of a record's mirror in src/ffi.rs fails the
# crate's cargo check. That takes about a minute of cargo checks in a target directory of its own,
# so it carries the ctest label mvfstr_timing, which a run on a shared machine can leave out
# (-LE mvfstr_timing).
add_test(
  NAME mvfstr_abi_drift_rust
  COMMAND
    ${_drift} rust --header "${_crate}/include/moqx_mvfstr.h" --crate "${_crate}" --cargo
    "${_cargo}" --work "${CMAKE_CURRENT_BINARY_DIR}/abi-drift-rust" --jobs ${MOQX_CARGO_JOBS} --
    ${_cargo_args}
  WORKING_DIRECTORY "${_crate}"
)
# The minute of cargo checks is past moqx's usual 30 s limit.
set_tests_properties(
  mvfstr_abi_drift_rust PROPERTIES RUN_SERIAL TRUE TIMEOUT 900 LABELS mvfstr_timing
)
# MOQX_LTO and MOQX_PGO reach the crate's cargo build: a small project that includes
# PgoFlags.cmake and this stack's CMake file configures each setting, with a stand-in cargo that
# records the environment and arguments the cargo target runs it with, and localizes the small
# archive it reports.
add_test(
  NAME mvfstr_pgo_cargo_env
  COMMAND
    "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/pgo_cargo_env_test.py" --cmake
    "${CMAKE_COMMAND}" --generator "${CMAKE_GENERATOR}" --make-program "${CMAKE_MAKE_PROGRAM}"
    --cxx "${CMAKE_CXX_COMPILER}" --source "${PROJECT_SOURCE_DIR}" --rustc "${RUSTC}" --ar
    "${CMAKE_AR}" --nm "${CMAKE_NM}" --work "${CMAKE_CURRENT_BINARY_DIR}/pgo-cargo-env"
)
set_tests_properties(mvfstr_pgo_cargo_env PROPERTIES TIMEOUT ${MOQX_TEST_TIMEOUT})
add_custom_target(
  mvfstr_lock_sync
  COMMAND ${_checks} roxygen-pin --lock "${_crate}/Cargo.lock" ${_roxygen_arg}
  COMMAND
    ${_checks} compare-lock --lock "${_crate}/Cargo.lock" --manifest "${_crate}/Cargo.toml"
    --cargo "${_cargo}" ${_reference_arg} ${_mvfst_arg} ${_roxygen_arg} -- ${_cargo_args}
  WORKING_DIRECTORY "${_crate}"
  COMMENT "Checking that the mvfstr crate's Cargo.lock follows mvfstr's"
  VERBATIM
)
# The crate's own tests, unit and integration, with the host probes, in the archives' cargo target
# directory. Their binaries build with the rest of the build, after the archives, so cargo test in
# the ctests finds them current and only runs them.
add_custom_target(
  mvfstr_cargo_tests ALL
  COMMAND
    "${_cargo}" test --no-run --release --features host-probe -j ${MOQX_CARGO_JOBS} --manifest-path
    "${_crate}/Cargo.toml" --target-dir "${MOQX_MVFSTR_CARGO_TARGET_DIR}" ${_cargo_args}
  WORKING_DIRECTORY "${_crate}"
  COMMENT "cargo test --no-run of the mvfstr crate"
  VERBATIM
)
add_dependencies(mvfstr_cargo_tests moqx_mvfstr_probe_cargo)
add_test(
  NAME mvfstr_cargo_test
  COMMAND
    "${_cargo}" test --release --features host-probe --manifest-path "${_crate}/Cargo.toml"
    --target-dir "${MOQX_MVFSTR_CARGO_TARGET_DIR}" ${_cargo_args}
  WORKING_DIRECTORY "${_crate}"
)
set_tests_properties(mvfstr_cargo_test PROPERTIES RUN_SERIAL TRUE TIMEOUT ${MOQX_TEST_TIMEOUT})
# The host's wall-clock test, which `cargo test` ignores: a wake from another thread must end the
# host's blocked epoll wait within 1 s. It carries the ctest label mvfstr_timing.
add_test(
  NAME mvfstr_cargo_host_timing_test
  COMMAND
    "${_cargo}" test --release --features host-probe --manifest-path "${_crate}/Cargo.toml"
    --target-dir "${MOQX_MVFSTR_CARGO_TARGET_DIR}" ${_cargo_args} --lib -- --ignored --exact
    host::local::tests::a_wake_from_another_thread_ends_the_blocked_epoll_wait_within_1s
  WORKING_DIRECTORY "${_crate}"
)
set_tests_properties(
  mvfstr_cargo_host_timing_test
  PROPERTIES RUN_SERIAL TRUE TIMEOUT ${MOQX_TEST_TIMEOUT} LABELS mvfstr_timing
)
# The integration tests' wall-clock test, which `cargo test` ignores: the release hold must batch
# connections within a real 1 ms hold. It carries the ctest label mvfstr_timing too.
add_test(
  NAME mvfstr_cargo_timing_test
  COMMAND
    "${_cargo}" test --release --features host-probe --manifest-path "${_crate}/Cargo.toml"
    --target-dir "${MOQX_MVFSTR_CARGO_TARGET_DIR}" ${_cargo_args} --test release_hold -- --ignored
    --exact a_release_hold_batches_paced_connections_due_together
  WORKING_DIRECTORY "${_crate}"
)
set_tests_properties(
  mvfstr_cargo_timing_test
  PROPERTIES RUN_SERIAL TRUE TIMEOUT ${MOQX_TEST_TIMEOUT} LABELS mvfstr_timing
)

# Symbol checks of the archives: cargo's carries no unprefixed SSL_/EVP_/CRYPTO_ symbol, which would
# clash with the OpenSSL that folly and fizz link, and does carry aws-lc's prefixed ones; the
# archives moqx and the tests link define nothing global outside the C ABI.
if(NOT CMAKE_NM)
  find_program(CMAKE_NM nm)
endif()
set(_symbols "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/symbols.py")
add_test(
  NAME mvfstr_symbols
  COMMAND ${_symbols} openssl --nm "${CMAKE_NM}" --archive "${MOQX_MVFSTR_CARGO_ARCHIVE}"
)
add_test(
  NAME mvfstr_exports
  COMMAND
    ${_symbols} exports --nm "${CMAKE_NM}" --archive "$<TARGET_FILE:moqx_mvfstr>"
    --cargo-archive "${MOQX_MVFSTR_CARGO_ARCHIVE}"
)
add_test(
  NAME mvfstr_probe_exports
  COMMAND
    ${_symbols} exports --nm "${CMAKE_NM}" --archive "$<TARGET_FILE:moqx_mvfstr_probes>"
    --cargo-archive "${MOQX_MVFSTR_PROBE_CARGO_ARCHIVE}"
)
# The moqx executable of a build with tests on carries no test probe: only the test executables
# link the probes.
add_test(
  NAME mvfstr_moqx_has_no_probes
  COMMAND ${_symbols} probes --nm "${CMAKE_NM}" --binary "$<TARGET_FILE:moqx>"
)
set_tests_properties(
  mvfstr_symbols mvfstr_exports mvfstr_probe_exports mvfstr_moqx_has_no_probes
  PROPERTIES TIMEOUT ${MOQX_TEST_TIMEOUT}
)

# EventBase host: gtest on a real folly::EventBase, with the crate's test-only host probes
# (HostProbe.h; the archive built with the cargo feature host-probe). The tests run one
# at a time: one measures timer lateness on a pinned core (MOQX_MVFSTR_TEST_CPU), one counts the
# process's threads, one wakes a million tasks from four threads.
add_executable(mvfstr_evb_host_test EvbHostTest.cpp)
target_include_directories(mvfstr_evb_host_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(
  mvfstr_evb_host_test
  PRIVATE moqx_mvfstr_transport Folly::folly_io_async_scoped_event_base_thread moqx_test_main
          moqx_warnings
)
set_target_properties(mvfstr_evb_host_test PROPERTIES MOQX_MVFSTR_HOST_PROBE ON)
# The p99 lateness test bounds wall-clock timer lateness, and the wake test bounds how long a wake
# from another thread takes to end the blocked epoll wait, so they carry the ctest label
# mvfstr_timing, which a run on a shared machine can leave out (-LE mvfstr_timing).
set(_evb_lateness MvfstrEvbHost.SleepUntilNeverFiresEarlyAndItsP99LatenessIsAtMost50us)
set(_evb_wake MvfstrEvbHost.WakeFromAnotherThreadEndsTheBlockedEpollWaitWithin1s)
set(_evb_props RUN_SERIAL TRUE TIMEOUT ${MOQX_TEST_TIMEOUT})
# The lateness test arms 100,000 timers of 300 us one after another, so it takes over 30 s.
gtest_discover_tests(
  mvfstr_evb_host_test
  TEST_FILTER ${_evb_lateness}
  TEST_LIST mvfstr_evb_host_lateness_tests
  PROPERTIES RUN_SERIAL TRUE TIMEOUT 600 LABELS mvfstr_timing
)
gtest_discover_tests(
  mvfstr_evb_host_test
  TEST_FILTER ${_evb_wake}
  TEST_LIST mvfstr_evb_host_timing_tests
  PROPERTIES ${_evb_props} LABELS mvfstr_timing
)
gtest_discover_tests(
  mvfstr_evb_host_test TEST_FILTER -${_evb_lateness}:${_evb_wake} PROPERTIES ${_evb_props}
)

# WebTransport contract and byte-event diff: each case runs on QuicWtSession over an mvfst loopback
# pair (the mvfst reference) and on MvfstrWtSession over mvfstr, with an mvfst client as the peer.
foreach(_wt_test IN ITEMS WtContractTest ByteEventDiffTest)
  string(REGEX REPLACE "([a-z])([A-Z])" "\\1_\\2" _wt_target "${_wt_test}")
  string(TOLOWER "mvfstr_${_wt_target}" _wt_target)
  add_executable(${_wt_target} ${_wt_test}.cpp)
  target_include_directories(${_wt_target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_definitions(${_wt_target} PRIVATE MOQX_TEST_DIR="${PROJECT_SOURCE_DIR}/test")
  target_link_libraries(
    ${_wt_target}
    PRIVATE moqx_mvfstr_transport
            moxygen::moxygen_moq_server
            proxygen::proxygen_hq_server
            moxygen::moxygen_moqclient
            proxygen::proxygen_http_webtransport_quic_wt_session
            mvfst::mvfst_server
            mvfst::mvfst_client
            moqx_test_main
            moqx_warnings
  )
  set_target_properties(${_wt_target} PROPERTIES MOQX_MVFSTR_HOST_PROBE ON)
  gtest_discover_tests(${_wt_target} PROPERTIES RUN_SERIAL TRUE TIMEOUT ${MOQX_TEST_TIMEOUT})
endforeach()

# The sharded server and the relay's mvfstr listener. The relay tests start moxygen's moqtest_server
# and moqperf_test_client from MOQBIN in the build's moqx-tools.env.
add_executable(mvfstr_server_test ServerTest.cpp)
target_compile_definitions(
  mvfstr_server_test PRIVATE MOQX_TEST_DIR="${PROJECT_SOURCE_DIR}/test"
                             MOQX_TOOLS_ENV="${CMAKE_BINARY_DIR}/moqx-tools.env"
)
target_link_libraries(
  mvfstr_server_test
  PRIVATE moqx_core
          moqx_mvfstr_transport
          moqx_config_loader
          moxygen::moxygen_moqclient
          moxygen::moxygen_events_moq_folly_executor_impl
          Folly::folly_subprocess
          Folly::folly_io_async_scoped_event_base_thread
          moqx_test_main
          moqx_warnings
)
set_target_properties(mvfstr_server_test PROPERTIES MOQX_MVFSTR_HOST_PROBE ON)
# The ramp opens 2,096 connections from 8 client threads, a load a shared machine can starve, and
# the stop bounds and the waiting peaks' harvest windows are wall-clock bounds, so they carry the
# ctest label mvfstr_timing too.
set(_server_timing_tests
    MvfstrRelayServerTest.Ramp2096ConnectionsIn704BatchesDropsNoInitials
    MvfstrShardedServerTest.StopWithLiveClientsReturnsWithinTheDrainBound
    MvfstrRelayServerTest.StopWith400LiveSessionsReturnsWithinTheDrainBound
    MvfstrRelayServerTest.TwoBusyListenersStopWellInsideMainsWatchdog
    MvfstrRelayServerTest.WaitingPeaksStartEachHarvestWindowAfresh
)
string(JOIN ":" _server_timing ${_server_timing_tests})
set(_server_props RUN_SERIAL TRUE TIMEOUT ${MOQX_TEST_TIMEOUT})
gtest_discover_tests(
  mvfstr_server_test
  TEST_FILTER ${_server_timing}
  TEST_LIST mvfstr_server_timing_tests
  PROPERTIES ${_server_props} LABELS mvfstr_timing
)
gtest_discover_tests(mvfstr_server_test TEST_FILTER -${_server_timing} PROPERTIES ${_server_props})
