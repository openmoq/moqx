# Single source of truth for the revisions moqx fetches via CPM. One pin per
# line — a bump is then a one-line diff.
#
# Shell consumers read pins through cmake, never by regexing this file:
#   cmake -DPIN=MOXYGEN_REV -P cmake/print-pin.cmake
#
# Override for local development without editing this file:
#   -DCPM_moxygen_SOURCE=/path/to/local/moxygen
#   -DCPM_catapult_SOURCE=/path/to/local/catapult
#
# The Meta stack (folly/fizz/wangle/mvfst/proxygen/picoquic) is NOT pinned here —
# moxygen owns those revisions in its build/deps/github_hashes/.

# Plain set(), not CACHE: this file must always win, so a pin bump takes effect
# on the next reconfigure of an existing build dir. A cached pin would silently
# shadow the file's value.
set(MOXYGEN_REPOSITORY "openmoq/moxygen")
set(MOXYGEN_REV "c67b7942616dfe77bda08b3892a5604c4f73895b")

set(CATAPULT_REPOSITORY "Quicr/catapult")
set(CATAPULT_REV "dd2066d316c920f94a91afe1b3ce930df1a9a4c6")

set(MOQ_FABRIC_REPOSITORY "quicr/moq-fabric")
set(MOQ_FABRIC_REV "267ad2a3cec61f2b824010138f8aedf2a22f2382")

# Release tags, not shas — these projects publish stable tagged releases.
set(YAMLCPP_VERSION "yaml-cpp-0.9.0")
set(REFLECTCPP_VERSION "v0.27.1")
