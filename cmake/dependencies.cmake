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
set(MOXYGEN_REV "07117ee118e6d0c2cad8106b7e199c7d7f339944")

set(CATAPULT_REPOSITORY "Quicr/catapult")
set(CATAPULT_REV "dd2066d316c920f94a91afe1b3ce930df1a9a4c6")

# Release tags, not shas — these projects publish stable tagged releases.
set(YAMLCPP_VERSION "yaml-cpp-0.9.0")
set(REFLECTCPP_VERSION "v0.27.1")
set(MOQ_FABRIC_REPOSITORY "gmarzot/moq-fabric")
set(MOQ_FABRIC_REV "8d983330fdafc193b80929cab82e985e4a56ff1b")

# Not fetched via CPM: scripts/build-openssl.sh builds it for the optimized Linux
# release tarballs; other builds use the system's. The hash is the source
# tarball's. find_package(OpenSSL) owns the name OPENSSL_VERSION.
set(MOQX_OPENSSL_VERSION "3.5.10")
set(MOQX_OPENSSL_SHA256 "809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03")
