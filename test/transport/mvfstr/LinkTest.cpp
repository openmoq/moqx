/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */

// mvfstr_link: the crate's Rust staticlib (the moqx_mvfstr IMPORTED target) links into a
// C++ executable, and moqx_mvfstr_version() returns the ABI revision of the header this test was
// compiled against.

#include "moqx_mvfstr.h"

#include <cstdio>

int main() {
  const uint32_t version = moqx_mvfstr_version();
  if (version != MOQX_MVFSTR_ABI_VERSION) {
    std::fprintf(
        stderr,
        "FAIL: moqx_mvfstr_version() returned %u, the header's MOQX_MVFSTR_ABI_VERSION is %u\n",
        version,
        MOQX_MVFSTR_ABI_VERSION
    );
    return 1;
  }
  std::printf("PASS: moqx_mvfstr_version() = %u\n", version);
  return 0;
}
