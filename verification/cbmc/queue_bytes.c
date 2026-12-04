/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 */
#include "mpmc/detail/impl.h"
#include <assert.h>
#include <stdint.h>

int main(void) {
  /*
   * CBMC models an uninitialized local as a nondeterministic input, so this
   * harness explores every capacity.  The analyzer necessarily reports the
   * first read as uninitialized; that is the intended CBMC input model.
   */
  // NOLINTNEXTLINE(cppcoreguidelines-init-variables): CBMC input model; an initializer would remove the explored input space
  uint64_t cap;
  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage): CBMC input model.
  size_t bytes = mpmc_queue_bytes(cap);
  if (cap < 2 || cap > MPMC_MAX_CAPACITY || (cap & (cap - 1)) != 0) {
    assert(bytes == 0);
  } else {
    assert(bytes == (size_t)MPMC_HEADER_BYTES + (size_t)cap * MPMC_SLOT_BYTES);
    assert(bytes >= (size_t)MPMC_HEADER_BYTES);
    assert(bytes <= SIZE_MAX);
  }
  return 0;
}
