/*
 * Source-level CBMC harness for the generated C kernel and the in-place
 * initializer.  The values, operation sequence, capacity, and loop unwind
 * bound are fixed.  The `MPMC_CBMC` verification profile models the platform
 * capability probe as true and the four atomic hooks as sequentially
 * consistent contracts; the production hook implementation is not exercised.
 * This is a bounded check of the exact shipped kernel source for that
 * schedule, not an unbounded queue theorem.
 */
#define MPMC_CBMC 1
#include "mpmc/detail/impl.h"

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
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
  const uint64_t v0 = 0x1111111111111111u;
  const uint64_t v1 = 0x2222222222222222u;
  uint64_t out = 0;
  uint64_t seq = 0;
  size_t bytes = MPMC_HEADER_BYTES + CAPACITY * MPMC_SLOT_BYTES;
  mpmc_queue *q = (mpmc_queue *)malloc(bytes);
  __CPROVER_assume(q != NULL);
  __CPROVER_assume(((uintptr_t)q & 127u) == 0);
  memset(q, 0xA5, bytes);

  int initialized = mpmc_init_in_place(q, CAPACITY, 100);
  assert(initialized);
  mpmc_publish_in_place(q);

  assert(mpmc_kernel_push(q, CAPACITY, CAPACITY - 1, 100, v0, &seq) == 0);
  assert(seq == 0);
  assert(mpmc_kernel_push(q, CAPACITY, CAPACITY - 1, 100, v1, &seq) == 0);
  assert(seq == 1);
  assert(mpmc_kernel_push(q, CAPACITY, CAPACITY - 1, 100, v0, &seq) == 1);

  assert(mpmc_kernel_pop(q, CAPACITY, CAPACITY - 1, 100, &out, &seq) == 0);
  assert(out == v0 && seq == 0);
  assert(mpmc_kernel_pop(q, CAPACITY, CAPACITY - 1, 100, &out, &seq) == 0);
  assert(out == v1 && seq == 1);
  assert(mpmc_kernel_pop(q, CAPACITY, CAPACITY - 1, 100, &out, &seq) == 2);
  free(q);
  return 0;
}
