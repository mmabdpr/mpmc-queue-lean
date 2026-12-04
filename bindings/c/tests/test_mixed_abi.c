/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 * The contents of this file are subject to the Common Public Attribution
 * License Version 1.0 (the "License"); you may not use this file except in
 * compliance with the License. You may obtain a copy of the License at
 * https://opensource.org/license/cpal-1-0.
 * The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
 * Abdollahpour. See LICENSE and NOTICE.
 */
/*
 * Cross-boundary ABI test: create a queue through one implementation path and
 * operate on it through the other.  The header-only and out-of-line paths
 * must agree on the opaque layout and on the four exported symbols.
 */
#ifdef MPMC_LINKED
#undef MPMC_LINKED
#endif
#include "mpmc.h"

#include <stdint.h>
#include <stdio.h>

/* Must match the definition in mixed_abi_inline.c. */
typedef struct mixed_inline_range {
  uint64_t base;
  uint64_t count;
} mixed_inline_range;

extern int mixed_inline_roundtrip(mpmc_queue *queue, mixed_inline_range range);

extern mpmc_queue *mixed_lib_create(uint64_t capacity);
extern void mixed_lib_destroy(mpmc_queue *queue);
extern bool mixed_lib_push(mpmc_queue *queue, uint64_t value);
extern bool mixed_lib_pop(mpmc_queue *queue, uint64_t *value);

int main(void) {
  /* Header-created storage, library operations, library destruction. */
  mpmc_queue *queue = mpmc_create(8);
  if (queue == NULL) {
    (void)fputs("mixed_abi: header create failed\n", stderr);
    return 1;
  }
  if (!mixed_lib_push(queue, 41)) {
    (void)fputs("mixed_abi: library push on header handle failed\n", stderr);
    mixed_lib_destroy(queue);
    return 2;
  }
  {
    uint64_t value = 0;
    if (!mixed_lib_pop(queue, &value) || value != 41) {
      (void)fputs("mixed_abi: library pop on header handle failed\n", stderr);
      mixed_lib_destroy(queue);
      return 3;
    }
  }
  mixed_lib_destroy(queue);

  /* Library-created storage, header-only operations, library destruction. */
  queue = mixed_lib_create(8);
  if (queue == NULL) {
    (void)fputs("mixed_abi: library create failed\n", stderr);
    return 4;
  }
  if (mixed_inline_roundtrip(
          queue, (mixed_inline_range){.base = 100, .count = 4}) != 0) {
    (void)fputs("mixed_abi: header operation on library handle failed\n",
                stderr);
    mixed_lib_destroy(queue);
    return 5;
  }
  mixed_lib_destroy(queue);

  puts("mixed_abi: ok");
  return 0;
}
