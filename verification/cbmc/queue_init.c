/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 */
/*
 * Source-level CBMC harness for the in-place initializer.  The capacity and
 * loop bound are fixed.  The `MPMC_CBMC` profile models the platform
 * capability probe as true; this is a bounded check of the exact shipped
 * initializer, not of every capacity.
 */
#define MPMC_CBMC 1
#include "mpmc/detail/impl.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp,
                 size_t newlen) {
  (void)name;
  (void)newp;
  (void)newlen;
  if (oldp != NULL && oldlenp != NULL && *oldlenp >= sizeof(int)) {
    *(int *)oldp = 1;
    *oldlenp = sizeof(int);
  }
  return 0;
}
#endif

#define CAPACITY 2

int main(void) {
  size_t bytes = MPMC_HEADER_BYTES + CAPACITY * MPMC_SLOT_BYTES;
  mpmc_queue *q = (mpmc_queue *)malloc(bytes);
  __CPROVER_assume(q != NULL);
  __CPROVER_assume(((uintptr_t)q & 127U) == 0);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(q, 0xA5, bytes);
  int initialized = mpmc_init_in_place(q, CAPACITY, 100);
  assert(initialized);
  assert(q->magic == 0);
  assert(q->version == MPMC_VERSION);
  assert(q->capacity == CAPACITY);
  assert(q->mask == CAPACITY - 1);
  assert(q->limit == 100);
  assert(q->slot_bytes == MPMC_SLOT_BYTES);
  assert(q->header_bytes == MPMC_HEADER_BYTES);
  assert(q->abi_tag == MPMC_ABI_TAG);
  assert(q->cell_bytes == sizeof(mpmc_cell));
  assert(q->write_index == 0);
  assert(q->read_index == 0);
  for (uint64_t j = 0; j < CAPACITY; ++j) {
    assert(mpmc_slots(q)[j].value.marker == (j << 1U));
    assert(mpmc_slots(q)[j].value.payload == 0);
  }
  free(q);
  return 0;
}
