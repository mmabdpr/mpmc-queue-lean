/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 */
/*
 * Source-level CBMC harness for the generated C kernel and the in-place
 * initializer.  The values, operation sequence, capacity, and loop unwind
 * bound are fixed.  The push state-switch loop needs five iterations for this
 * schedule (see tools/verify_cbmc.sh); the bound is bounded-model-checking
 * coverage, not an unbounded queue theorem.  The `MPMC_CBMC` verification
 * profile models the platform capability probe as true and the four atomic
 * hooks as sequentially consistent contracts; the production hook
 * implementation is not exercised.
 * This is a bounded check of the exact shipped kernel source for that
 * schedule, not an unbounded queue theorem.  The queue uses static aligned
 * storage and is initialized by the production initializer; non-zero-storage
 * initialization is covered separately by queue_init.c.
 */
#define MPMC_CBMC 1
#include "mpmc/detail/impl.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>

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

enum { CAPACITY = 2, LIMIT = 100 };

int main(void) {
  const uint64_t value0 = 0x1111111111111111U;
  const uint64_t value1 = 0x2222222222222222U;
  uint64_t out = 0;
  uint64_t seq = 0;
  static _Alignas(MPMC_SLOT_BYTES) unsigned char
      storage[MPMC_HEADER_BYTES + CAPACITY * MPMC_SLOT_BYTES];
  mpmc_queue *queue = (mpmc_queue *)storage;

  const mpmc_init_geometry geometry = {
      .capacity = CAPACITY,
      .mask = CAPACITY - 1,
      .limit = LIMIT,
  };
  int initialized = mpmc_init_in_place(queue, geometry);
  assert(initialized);
  mpmc_publish_in_place(queue);

  assert(mpmc_kernel_push(queue, CAPACITY, CAPACITY - 1, LIMIT, value0, &seq) ==
         0);
  assert(seq == 0);
  assert(mpmc_kernel_push(queue, CAPACITY, CAPACITY - 1, LIMIT, value1, &seq) ==
         0);
  assert(seq == 1);
  assert(mpmc_kernel_push(queue, CAPACITY, CAPACITY - 1, LIMIT, value0, &seq) ==
         1);

  assert(mpmc_kernel_pop(queue, CAPACITY, CAPACITY - 1, 100, &out, &seq) == 0);
  assert(out == value0 && seq == 0);
  assert(mpmc_kernel_pop(queue, CAPACITY, CAPACITY - 1, 100, &out, &seq) == 0);
  assert(out == value1 && seq == 1);
  assert(mpmc_kernel_pop(queue, CAPACITY, CAPACITY - 1, 100, &out, &seq) == 2);
  return 0;
}
