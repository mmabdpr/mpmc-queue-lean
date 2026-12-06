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

enum { CAPACITY = 2, LIMIT = 100, INIT_FILL_BYTE = 0xA5 };

int main(void) {
  size_t bytes = MPMC_HEADER_BYTES + CAPACITY * MPMC_SLOT_BYTES;
  mpmc_queue *queue = (mpmc_queue *)malloc(bytes);
  __CPROVER_assume(queue != NULL);
  __CPROVER_assume(((uintptr_t)queue & 127U) == 0);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(queue, INIT_FILL_BYTE, bytes);
  const mpmc_init_geometry geometry = {
      .capacity = CAPACITY,
      .mask = CAPACITY - 1,
      .limit = LIMIT,
  };
  int initialized = mpmc_init_in_place(queue, geometry);
  assert(initialized);
  assert(queue->magic == 0);
  assert(queue->version == MPMC_VERSION);
  assert(queue->capacity == CAPACITY);
  assert(queue->mask == CAPACITY - 1);
  assert(queue->limit == LIMIT);
  assert(queue->slot_bytes == MPMC_SLOT_BYTES);
  assert(queue->header_bytes == MPMC_HEADER_BYTES);
  assert(queue->abi_tag == MPMC_ABI_TAG);
  assert(queue->cell_bytes == sizeof(mpmc_cell));
  assert(queue->write_index == 0);
  assert(queue->read_index == 0);
  for (uint64_t j = 0; j < CAPACITY; ++j) {
    assert(mpmc_slots(queue)[j].value.marker == (j << 1U));
    assert(mpmc_slots(queue)[j].value.payload == 0);
  }
  free(queue);
  return 0;
}
